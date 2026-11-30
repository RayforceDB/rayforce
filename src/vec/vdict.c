/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.

 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:

 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.

 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

/* Dict: codes into a sorted dictionary — construction, the rows readers ask
 * for, the decode ray_data pins, and the in-place consumers that are not the
 * shared lane kernels (vec/packed.c).  Layout: vec/vdict.h. */

#include "vec/esum.h"
#include "vec/vdict.h"
#include "vec/packed.h"
#include "vec/fill.h"
#include "vec/bits.h"
#include "vec/vec.h"
#include "vec/str.h"
#include "core/types.h"
#include "core/pool.h"
#include "mem/heap.h"
#include "ops/ops.h"
#include "ops/idxop.h"     /* ray_i128_to_f64 */
#include "table/sym.h"
#include "table/domain.h"   /* ray_sym_domain_retain */
#include "lang/format.h"   /* ray_type_name */
#include "lang/eval.h"     /* ray_min_fn, ray_max_fn */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

typedef __int128 i128;

/* Element stores through possibly unaligned pointers (a wire buffer, a
 * column file block). */
typedef uint16_t vd_u16_t __attribute__((aligned(1), may_alias));
typedef uint32_t vd_u32_t __attribute__((aligned(1), may_alias));
typedef uint64_t vd_u64_t __attribute__((aligned(1), may_alias));

/* ---- Types ---- */

bool ray_vdict_type_ok(int8_t t) {
    return t == RAY_F32 || t == RAY_F64 || t == RAY_I16 || t == RAY_I32 || t == RAY_I64 ||
           t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP || t == RAY_SYM || t == RAY_STR;
}

static bool vd_int_type(int8_t t) {
    return t == RAY_I16 || t == RAY_I32 || t == RAY_I64 ||
           t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP;
}

static uint8_t vd_esz(int8_t t) { return t == RAY_SYM ? 8 : t == RAY_STR ? (uint8_t)sizeof(ray_str_t) : ray_elem_size(t); }

/* A STR Dict's rows are the dictionary's descriptors: the vector carries
 * the dictionary's pool in ctx (one reference), so a reader that resolves
 * descriptors against its vector's pool reads the right bytes. */
static void vd_adopt_pool(ray_t* v, ray_t* dict) {
    if (v->type != RAY_STR) return;
    v->str_pool = dict->str_pool;
    if (v->str_pool && !RAY_IS_ERR(v->str_pool)) ray_retain(v->str_pool);
}

/* The dictionary's rows, then `extra` zeroed rows (the type's null; a STR's
 * ""), as a plain vector (a SYM's cells of its domain, a STR's over its
 * pool). */
static ray_t* vd_dict_rows(ray_t* v, int64_t extra) {
    int64_t m = ray_vdict_n(v);
    int8_t t = v->type;
    uint8_t esz = vd_esz(t);
    ray_t* p = t == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, m + extra) : ray_vec_new(t, m + extra);
    if (!p || RAY_IS_ERR(p)) return p;
    p->len = m + extra;
    if (t == RAY_SYM) ray_sym_vec_adopt_domain(p, v->enc_dict);
    vd_adopt_pool(p, v->enc_dict);
    if (m) memcpy(p->data, v->enc_dict->data, (size_t)m * esz);
    if (extra) {
        if (t == RAY_STR) memset(p->data + (size_t)m * esz, 0, (size_t)extra * esz);
        else {
            uint64_t nb = 0;
            switch (t) {
            case RAY_I16: nb = (uint16_t)NULL_I16; break;
            case RAY_I32: case RAY_DATE: case RAY_TIME: nb = (uint32_t)NULL_I32; break;
            case RAY_F32: { float f = NULL_F32; uint32_t b; memcpy(&b, &f, 4); nb = b; break; }
            case RAY_F64: { double f = NULL_F64; memcpy(&nb, &f, 8); break; }
            case RAY_SYM: nb = 0; break;
            default: nb = (uint64_t)NULL_I64; break;
            }
            for (int64_t k = 0; k < extra; k++) memcpy(p->data + (size_t)(m + k) * esz, &nb, esz);
            p->attrs |= RAY_ATTR_HAS_NULLS;
        }
    }
    return p;
}

uint8_t ray_vdict_width(int8_t t, int64_t ndict) {
    if (!ray_vdict_type_ok(t) || ndict < 0) return 0;
    uint8_t esz = vd_esz(t);
    for (uint8_t cw = 1; cw <= 4; cw = (uint8_t)(cw * 2)) {
        if (cw >= esz) return 0;
        if ((uint64_t)ndict <= (uint64_t)ray_vdict_null_code(cw)) return cw;   /* the all-ones code is null */
    }
    return 0;
}

/* The type's null as element bits (zero-extended). */
static uint64_t vd_null_bits(int8_t t) {
    switch (t) {
    case RAY_I16:  return (uint16_t)NULL_I16;
    case RAY_I32: case RAY_DATE: case RAY_TIME: return (uint32_t)NULL_I32;
    case RAY_F32:  { float f = NULL_F32; uint32_t b; memcpy(&b, &f, 4); return b; }
    case RAY_F64:  { double f = NULL_F64; uint64_t b; memcpy(&b, &f, 8); return b; }
    case RAY_SYM:  return 0;
    default:       return (uint64_t)NULL_I64;
    }
}

static uint8_t cw_code(uint8_t cw) { return cw == 1 ? 0 : cw == 2 ? 1 : 2; }

/* ---- Construction ---- */

static void vd_set_stats(ray_t* v) {
    ray_t* d = v->enc_dict;
    int64_t m = d->len;
    v->stat_lo = v->stat_hi = 0;
    if (m == 0 || v->type == RAY_SYM || v->type == RAY_STR) return;
    const void* p = (const void*)d->data;
    switch (v->type) {
    case RAY_F64: v->stat_flo = ((const double*)p)[0]; v->stat_fhi = ((const double*)p)[m - 1]; break;
    case RAY_F32: v->stat_flo = ((const float*)p)[0];  v->stat_fhi = ((const float*)p)[m - 1]; break;
    case RAY_I16: v->stat_lo = ((const int16_t*)p)[0]; v->stat_hi = ((const int16_t*)p)[m - 1]; break;
    case RAY_I32: case RAY_DATE: case RAY_TIME:
        v->stat_lo = ((const int32_t*)p)[0]; v->stat_hi = ((const int32_t*)p)[m - 1]; break;
    default: v->stat_lo = ((const int64_t*)p)[0]; v->stat_hi = ((const int64_t*)p)[m - 1]; break;
    }
}

ray_t* ray_vdict_new(int8_t type, uint8_t cw, ray_t* dict, int64_t n) {
    if (n < 0 || (uint64_t)n > SIZE_MAX / 4) return ray_error("oom", NULL);
    ray_t* v = ray_alloc((size_t)n * cw);
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
    ray_hdr_clear_ext(v);
    v->type  = type;
    v->attrs = 0;
    v->enc   = (uint8_t)(RAY_VENC_DICT | cw_code(cw));
    v->len   = n;
    ray_retain(dict);
    v->enc_dict = dict;
    if (type == RAY_SYM) {                           /* rows are cells of the dictionary's domain */
        v->sym_domain = ray_sym_vec_domain(dict);
        ray_sym_domain_retain(v->sym_domain);
    }
    vd_adopt_pool(v, dict);                          /* a STR's: the dictionary's pool */
    vd_set_stats(v);
    return v;
}

ray_t* ray_vdict_like(ray_t* v, int64_t n) {
    ray_t* o = ray_vdict_new(v->type, ray_vdict_cw(v), v->enc_dict, n);
    if (!o || RAY_IS_ERR(o)) return o;
    o->attrs = (uint8_t)(v->attrs & RAY_ATTR_HAS_NULLS);
    return o;
}

/* ---- Build ---- */

/* Row i of rows as its 64-bit key: integers sign-extended, floats and SYM
 * as their bits. */
static inline uint64_t vd_key(int8_t t, uint8_t esz, const uint8_t* rows, int64_t i) {
    switch (esz) {
    case 2: { int16_t x; memcpy(&x, rows + i * 2, 2); return (uint64_t)(int64_t)x; }
    case 4: {
        if (t == RAY_F32) { uint32_t x; memcpy(&x, rows + i * 4, 4); return x; }
        int32_t x; memcpy(&x, rows + i * 4, 4); return (uint64_t)(int64_t)x;
    }
    default: { uint64_t x; memcpy(&x, rows + i * 8, 8); return x; }
    }
}

/* The key of the type's null (a float: any NaN). */
static inline bool vd_key_null(int8_t t, uint64_t k, uint64_t nullk) {
    if (t == RAY_F64) { double d; memcpy(&d, &k, 8); return d != d; }
    if (t == RAY_F32) { uint32_t b = (uint32_t)k; float f; memcpy(&f, &b, 4); return f != f; }
    return k == nullk;
}

/* The null key as vd_key gives it. */
static uint64_t vd_null_key(int8_t t) {
    uint64_t b = vd_null_bits(t);
    switch (t) {
    case RAY_I16: return (uint64_t)(int64_t)(int16_t)b;
    case RAY_I32: case RAY_DATE: case RAY_TIME: return (uint64_t)(int64_t)(int32_t)b;
    default: return b;
    }
}

/* Open addressing over 64-bit keys; `empty` (never a key) marks a free slot. */
typedef struct { uint64_t* key; uint32_t* code; uint64_t mask; int64_t n; uint64_t empty; } vd_set_t;

static bool vd_set_init(vd_set_t* s, int64_t want, uint64_t empty) {
    uint64_t cap = 64;
    while (cap < (uint64_t)want * 2) cap <<= 1;
    s->key = (uint64_t*)ray_alloc_raw(cap * 8);
    s->code = (uint32_t*)ray_alloc_raw(cap * 4);
    if (!s->key || !s->code) { ray_free_raw(s->key); ray_free_raw(s->code); s->key = NULL; s->code = NULL; return false; }
    for (uint64_t i = 0; i < cap; i++) s->key[i] = empty;
    s->mask = cap - 1;
    s->n = 0;
    s->empty = empty;
    return true;
}
static void vd_set_free(vd_set_t* s) { ray_free_raw(s->key); ray_free_raw(s->code); s->key = NULL; s->code = NULL; }

static inline uint64_t vd_hash(uint64_t k) { k ^= k >> 33; k *= 0xff51afd7ed558ccdull; k ^= k >> 33; return k; }

/* The slot of key k (inserted when absent). */
static inline uint64_t vd_set_slot(vd_set_t* s, uint64_t k) {
    uint64_t h = vd_hash(k) & s->mask;
    for (;;) {
        uint64_t x = s->key[h];
        if (x == k) return h;
        if (x == s->empty) { s->key[h] = k; s->n++; return h; }
        h = (h + 1) & s->mask;
    }
}

static bool vd_set_grow(vd_set_t* s) {
    vd_set_t g;
    if (!vd_set_init(&g, (int64_t)(s->mask + 1), s->empty)) return false;
    for (uint64_t i = 0; i <= s->mask; i++) if (s->key[i] != s->empty) (void)vd_set_slot(&g, s->key[i]);
    vd_set_free(s);
    *s = g;
    return true;
}

typedef struct { uint64_t k; const char* p; size_t l; } vd_sym_ent_t;

static int vd_cmp_i64(const void* a, const void* b) {
    int64_t x = *(const int64_t*)a, y = *(const int64_t*)b;
    return (x > y) - (x < y);
}
static int vd_cmp_f64bits(const void* a, const void* b) {
    double x, y;
    memcpy(&x, a, 8); memcpy(&y, b, 8);
    return (x > y) - (x < y);
}
static int vd_cmp_f32bits(const void* a, const void* b) {
    uint32_t xb = (uint32_t)*(const uint64_t*)a, yb = (uint32_t)*(const uint64_t*)b;
    float x, y;
    memcpy(&x, &xb, 4); memcpy(&y, &yb, 4);
    return (x > y) - (x < y);
}
/* Symbols by their bytes, a prefix first (the order `<` and `asc` give). */
static int vd_cmp_sym(const void* a, const void* b) {
    const vd_sym_ent_t* l = (const vd_sym_ent_t*)a;
    const vd_sym_ent_t* r = (const vd_sym_ent_t*)b;
    size_t n = l->l < r->l ? l->l : r->l;
    int c = n ? memcmp(l->p, r->p, n) : 0;
    return c ? c : (l->l > r->l) - (l->l < r->l);
}

/* keys[0..m) (vd_key form) sorted ascending in the type's order; false when
 * two keys compare equal (a float's two zeros) or a symbol is unknown. */
static bool vd_sort_keys(int8_t t, uint64_t* keys, int64_t m) {
    if (m < 2) return true;
    if (t == RAY_SYM) {
        vd_sym_ent_t* e = (vd_sym_ent_t*)ray_alloc_raw((size_t)m * sizeof(*e));
        if (!e) return false;
        for (int64_t i = 0; i < m; i++) {
            ray_t* s = ray_sym_str((int64_t)keys[i]);
            if (!s) { ray_free_raw(e); return false; }
            e[i] = (vd_sym_ent_t){ keys[i], ray_str_ptr(s), ray_str_len(s) };
        }
        qsort(e, (size_t)m, sizeof(*e), vd_cmp_sym);
        bool ok = true;
        for (int64_t i = 0; i < m; i++) {
            keys[i] = e[i].k;
            if (i && vd_cmp_sym(&e[i - 1], &e[i]) == 0) ok = false;
        }
        ray_free_raw(e);
        return ok;
    }
    int (*cmp)(const void*, const void*) = t == RAY_F64 ? vd_cmp_f64bits : t == RAY_F32 ? vd_cmp_f32bits : vd_cmp_i64;
    qsort(keys, (size_t)m, 8, cmp);
    for (int64_t i = 1; i < m; i++) if (cmp(&keys[i - 1], &keys[i]) == 0) return false;
    return true;
}

/* The dictionary vector of sorted keys. */
static ray_t* vd_dict_of_keys(int8_t t, const uint64_t* keys, int64_t m) {
    ray_t* d = t == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, m) : ray_vec_new(t, m);
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
    d->len = m;
    uint8_t esz = vd_esz(t);
    for (int64_t i = 0; i < m; i++) {
        uint64_t k = keys[i];
        switch (esz) {
        case 2: { uint16_t x = (uint16_t)k; memcpy(d->data + i * 2, &x, 2); break; }
        case 4: { uint32_t x = (uint32_t)k; memcpy(d->data + i * 4, &x, 4); break; }
        default: memcpy(d->data + i * 8, &k, 8); break;
        }
    }
    return d;
}

ray_t* ray_vdict_build(int8_t t, const void* rows_v, int64_t n, int64_t max_dict) {
    if (!ray_vdict_type_ok(t) || n < 0) return NULL;
    const uint8_t* rows = (const uint8_t*)rows_v;
    uint8_t esz = vd_esz(t);
    uint64_t nullk = vd_null_key(t);
    uint64_t canon = vd_null_bits(t);
    /* an empty slot: a key no row gives (the null key, never inserted; F32
     * keys are 32-bit, so all-ones) */
    uint64_t empty = t == RAY_F32 ? UINT64_MAX : t == RAY_SYM ? 0 : nullk;
    if (max_dict > (int64_t)ray_vdict_null_code(4)) max_dict = (int64_t)ray_vdict_null_code(4);
    vd_set_t s;
    if (!vd_set_init(&s, n < 1024 ? (n > 0 ? n : 1) : 1024, empty)) return ray_error("oom", NULL);
    bool nulls = false;
    for (int64_t i = 0; i < n; i++) {
        uint64_t k = vd_key(t, esz, rows, i);
        if (vd_key_null(t, k, nullk)) {
            if ((t == RAY_F64 || t == RAY_F32) && k != canon) { vd_set_free(&s); return NULL; }   /* a NaN that is not the null */
            nulls = true;
            continue;
        }
        (void)vd_set_slot(&s, k);
        if (s.n > max_dict) { vd_set_free(&s); return NULL; }
        if ((uint64_t)s.n * 2 > s.mask && !vd_set_grow(&s)) { vd_set_free(&s); return ray_error("oom", NULL); }
    }
    int64_t m = s.n;
    uint8_t cw = ray_vdict_width(t, m);
    if (!cw) { vd_set_free(&s); return NULL; }
    uint64_t* keys = (uint64_t*)ray_alloc_raw((size_t)(m ? m : 1) * 8);
    if (!keys) { vd_set_free(&s); return ray_error("oom", NULL); }
    int64_t at = 0;
    for (uint64_t i = 0; i <= s.mask; i++) if (s.key[i] != empty) keys[at++] = s.key[i];
    if (!vd_sort_keys(t, keys, m)) { ray_free_raw(keys); vd_set_free(&s); return NULL; }
    for (int64_t r = 0; r < m; r++) s.code[vd_set_slot(&s, keys[r])] = (uint32_t)r;
    ray_t* dict = vd_dict_of_keys(t, keys, m);
    ray_free_raw(keys);
    if (!dict || RAY_IS_ERR(dict)) { vd_set_free(&s); return dict; }
    ray_t* o = ray_vdict_new(t, cw, dict, n);
    ray_release(dict);
    if (!o || RAY_IS_ERR(o)) { vd_set_free(&s); return o; }
    uint32_t nc = ray_vdict_null_code(cw);
    bool ints = vd_int_type(t), sok = ints;
    int64_t sum = 0;
    for (int64_t i = 0; i < n; i++) {
        uint64_t k = vd_key(t, esz, rows, i);
        bool isn = vd_key_null(t, k, nullk);
        if (ints && !isn) ray_esum_add(&sum, &sok, (int64_t)k);
        uint32_t c = isn ? nc : s.code[vd_set_slot(&s, k)];
        switch (cw) {
        case 1:  ((uint8_t*)o->data)[i] = (uint8_t)c; break;
        case 2:  ((uint16_t*)(void*)o->data)[i] = (uint16_t)c; break;
        default: ((uint32_t*)(void*)o->data)[i] = c; break;
        }
    }
    vd_set_free(&s);
    if (nulls) o->attrs |= RAY_ATTR_HAS_NULLS;
    ray_enc_sum_set(o, sum, sok);                    /* the exact total, free in the code pass */
    return o;
}

/* ---- STR ----
 * The distinct strings of a plain STR vector (by their bytes: a hash of
 * them, each new one compared with the first row that held its hash's
 * slot), sorted by bytes into a dictionary STR vector of its own pool; the
 * codes are the ranks, an empty string (STR's null) the null code.  NULL
 * past max_dict distinct strings. */
typedef struct { const char* p; uint32_t l; uint32_t k; } vd_sent_t;
static int vd_cmp_sent(const void* a, const void* b) {
    const vd_sent_t* x = (const vd_sent_t*)a;
    const vd_sent_t* y = (const vd_sent_t*)b;
    uint32_t m = x->l < y->l ? x->l : y->l;
    int c = m ? memcmp(x->p, y->p, m) : 0;
    return c ? c : (x->l > y->l) - (x->l < y->l);
}

static ray_t* vd_build_str(ray_t* x, int64_t max_dict) {
    int64_t n = x->len;
    const ray_t* owner = ray_is_view(x) ? x->slice_parent : x;
    int64_t base = ray_is_view(x) ? x->slice_offset : 0;
    const ray_str_t* d = n ? (const ray_str_t*)ray_data((ray_t*)owner) + base : NULL;
    if (n && !d) return ray_error("oom", NULL);
    const char* pool = owner->str_pool ? (const char*)ray_data(owner->str_pool) : NULL;
    if (max_dict > (int64_t)ray_vdict_null_code(4) - 1) max_dict = (int64_t)ray_vdict_null_code(4) - 1;
    uint64_t cap = 64;
    while (cap < (uint64_t)(n < max_dict ? n : max_dict) * 2) cap <<= 1;
    uint32_t* slot = (uint32_t*)ray_calloc_raw((size_t)cap * 4);   /* distinct index + 1 */
    uint32_t* rowk = (uint32_t*)ray_alloc_raw((size_t)(n ? n : 1) * 4);   /* row -> distinct index */
    int64_t dcap = 1024, nd = 0;
    int64_t* first = (int64_t*)ray_alloc_raw((size_t)dcap * 8);
    ray_t* err = NULL;
    if (!slot || !rowk || !first) err = ray_error("oom", NULL);
    bool nulls = false;
    for (int64_t i = 0; !err && i < n; i++) {
        if (d[i].len == 0) { nulls = true; rowk[i] = UINT32_MAX; continue; }   /* "" is STR's null */
        uint64_t mask = cap - 1, h = ray_str_t_hash(&d[i], pool) & mask;
        for (;;) {
            uint32_t s1 = slot[h];
            if (!s1) {
                if (nd == max_dict) goto none;
                if (nd == dcap) {
                    int64_t* nf = (int64_t*)ray_alloc_raw((size_t)dcap * 16);
                    if (!nf) { err = ray_error("oom", NULL); break; }
                    memcpy(nf, first, (size_t)nd * 8);
                    ray_free_raw(first);
                    first = nf; dcap *= 2;
                }
                first[nd] = i;
                slot[h] = (uint32_t)(++nd);
                rowk[i] = (uint32_t)(nd - 1);
                if ((uint64_t)nd * 2 > cap) {        /* grow: the slots placed again */
                    uint64_t nc = cap * 2;
                    uint32_t* ns = (uint32_t*)ray_calloc_raw((size_t)nc * 4);
                    if (!ns) { err = ray_error("oom", NULL); break; }
                    for (int64_t k = 0; k < nd; k++) {
                        uint64_t q = ray_str_t_hash(&d[first[k]], pool) & (nc - 1);
                        while (ns[q]) q = (q + 1) & (nc - 1);
                        ns[q] = (uint32_t)(k + 1);
                    }
                    ray_free_raw(slot);
                    slot = ns; cap = nc;
                }
                break;
            }
            if (ray_str_t_eq(&d[first[s1 - 1]], pool, &d[i], pool)) { rowk[i] = s1 - 1; break; }
            h = (h + 1) & mask;
        }
    }
    ray_free_raw(slot); slot = NULL;
    ray_t* o = NULL;
    if (!err) {
        uint8_t cw = ray_vdict_width(RAY_STR, nd);
        vd_sent_t* e = (vd_sent_t*)ray_alloc_raw((size_t)(nd ? nd : 1) * sizeof(*e));
        uint32_t* rank = (uint32_t*)ray_alloc_raw((size_t)(nd ? nd : 1) * 4);
        ray_t* dict = cw && e && rank ? ray_vec_new(RAY_STR, nd) : NULL;
        if (!cw) err = NULL;                         /* no width holds them: none */
        else if (!e || !rank || !dict || RAY_IS_ERR(dict)) err = dict && RAY_IS_ERR(dict) ? dict : ray_error("oom", NULL);
        else {
            for (int64_t k = 0; k < nd; k++) {
                const ray_str_t* r = &d[first[k]];
                e[k] = (vd_sent_t){ ray_str_t_ptr(r, pool), r->len, (uint32_t)k };
            }
            qsort(e, (size_t)nd, sizeof(*e), vd_cmp_sent);
            for (int64_t k = 0; k < nd && !err; k++) {
                rank[e[k].k] = (uint32_t)k;
                dict = ray_str_vec_append_take(dict, e[k].p, e[k].l);
                if (!dict || RAY_IS_ERR(dict)) { err = dict ? dict : ray_error("oom", NULL); dict = NULL; }
            }
            if (!err) {
                o = ray_vdict_new(RAY_STR, cw, dict, n);
                if (o && RAY_IS_ERR(o)) { err = o; o = NULL; }
                uint32_t nc = ray_vdict_null_code(cw);
                if (o && nulls) o->attrs |= RAY_ATTR_HAS_NULLS;
                for (int64_t i = 0; o && i < n; i++) {
                    uint32_t c = rowk[i] == UINT32_MAX ? nc : rank[rowk[i]];
                    switch (cw) {
                    case 1:  ((uint8_t*)o->data)[i] = (uint8_t)c; break;
                    case 2:  ((uint16_t*)(void*)o->data)[i] = (uint16_t)c; break;
                    default: ((uint32_t*)(void*)o->data)[i] = c; break;
                    }
                }
            }
        }
        if (dict && !RAY_IS_ERR(dict)) ray_release(dict);
        ray_free_raw(e); ray_free_raw(rank);
    }
    ray_free_raw(rowk); ray_free_raw(first);
    return err ? err : o;
none:
    ray_free_raw(slot); ray_free_raw(rowk); ray_free_raw(first);
    return NULL;
}

ray_t* ray_vdict_build_str(ray_t* x, int64_t max_dict) {
    if (!x || x->type != RAY_STR) return NULL;
    ray_t* tmp = NULL;
    if (ray_is_fill(x)) { tmp = ray_fill_decode(x); if (!tmp || RAY_IS_ERR(tmp)) return tmp; }
    ray_t* o = vd_build_str(tmp ? tmp : x, max_dict);
    if (tmp) ray_release(tmp);
    return o;
}

ray_t* ray_vdict_encode(ray_t* x) {
    if (!ray_vdict_type_ok(x->type)) return NULL;
    if (ray_is_vdict(x)) return ray_packed_slice(x, 0, x->len);   /* a copy, as for any input */
    ray_t* tmp = NULL;
    if (ray_is_fill(x)) {                             /* a Range / Const / Packed: its rows, once */
        tmp = ray_fill_decode(x);
        if (RAY_IS_ERR(tmp)) return tmp;
    }
    ray_t* p = tmp ? tmp : x;
    if (p->type == RAY_STR) {                        /* the bytes' dictionary */
        ray_t* o = vd_build_str(p, INT64_MAX);
        if (tmp) ray_release(tmp);
        return o;
    }
    const void* d = ray_data(p);
    ray_t* o = NULL;
    if (!d && p->len) o = ray_error("oom", NULL);
    else if (p->type == RAY_SYM && (ray_sym_w(p) != RAY_SYM_W64 || ray_sym_vec_domain(p) != ray_sym_runtime_domain())) {
        /* the dictionary holds runtime ids: a narrow or file-domain SYM's rows as ids first */
        ray_t* w = ray_sym_vec_new(RAY_SYM_W64, p->len);
        if (!w || RAY_IS_ERR(w)) o = w ? w : ray_error("oom", NULL);
        else {
            w->len = p->len;
            for (int64_t i = 0; i < p->len; i++) ((int64_t*)(void*)w->data)[i] = ray_vec_get_sym_id(p, i);
            o = ray_vdict_build(RAY_SYM, w->data, w->len, INT64_MAX);
            ray_release(w);
        }
    } else o = ray_vdict_build(p->type, d, p->len, INT64_MAX);
    if (tmp) ray_release(tmp);
    return o;
}

/* ---- Rows ---- */

#define VD_FILL(C, T) do {                                                      \
        const C* s = (const C*)(const void*)v->data + start;                    \
        const T* dv = (const T*)(const void*)v->enc_dict->data;                 \
        T* o = (T*)out;                                                         \
        const C nl = (C)~(C)0;                                                  \
        const T nv = (T)nb;                                                     \
        for (int64_t i = 0; i < n; i++) { C x = s[i]; o[i] = x == nl ? nv : dv[x]; } \
    } while (0)

static void vdb_fill(ray_t* v, int64_t start, int64_t n, void* out);

void ray_vdict_fill(ray_t* v, int64_t start, int64_t n, void* out) {
    if (n <= 0) return;
    if (RAY_VENC_KIND(v->enc) == RAY_VENC_DICTB) { vdb_fill(v, start, n, out); return; }
    if (v->type == RAY_STR) {                        /* the dictionary's descriptors (its pool is v's) */
        const ray_str_t* dv = (const ray_str_t*)(const void*)v->enc_dict->data;
        uint32_t m = (uint32_t)ray_vdict_n(v);
        ray_str_t* o = (ray_str_t*)out;
        for (int64_t i = 0; i < n; i++) {
            uint32_t c = ray_vdict_code(v, start + i);
            if (c < m) memcpy(&o[i], &dv[c], sizeof(ray_str_t));
            else memset(&o[i], 0, sizeof(ray_str_t));
        }
        return;
    }
    uint64_t nb = vd_null_bits(v->type);
    uint8_t esz = vd_esz(v->type);
    switch ((v->enc & 3u) * 4 + (esz == 2 ? 0 : esz == 4 ? 1 : 2)) {
    case 0:  VD_FILL(uint8_t,  vd_u16_t); return;
    case 1:  VD_FILL(uint8_t,  vd_u32_t); return;
    case 2:  VD_FILL(uint8_t,  vd_u64_t); return;
    case 5:  VD_FILL(uint16_t, vd_u32_t); return;
    case 6:  VD_FILL(uint16_t, vd_u64_t); return;
    case 10: VD_FILL(uint32_t, vd_u64_t); return;
    default: return;                                  /* codes are narrower than the type */
    }
}
#undef VD_FILL

static ray_t* vd_atom_of(int8_t type, const void* p) {
    switch (type) {
    case RAY_I16:       { int16_t x; memcpy(&x, p, 2); return ray_i16(x); }
    case RAY_I32:       { int32_t x; memcpy(&x, p, 4); return ray_i32(x); }
    case RAY_DATE:      { int32_t x; memcpy(&x, p, 4); return ray_date(x); }
    case RAY_TIME:      { int32_t x; memcpy(&x, p, 4); return ray_time(x); }
    case RAY_F32:       { float x;   memcpy(&x, p, 4); return ray_f32(x); }
    case RAY_F64:       { double x;  memcpy(&x, p, 8); return ray_f64(x); }
    case RAY_I64:       { int64_t x; memcpy(&x, p, 8); return ray_i64(x); }
    case RAY_TIMESTAMP: { int64_t x; memcpy(&x, p, 8); return ray_timestamp(x); }
    case RAY_SYM:       { int64_t x; memcpy(&x, p, 8); return ray_sym(x); }
    default:            return ray_error("type", NULL);
    }
}

ray_t* ray_vdict_atom(ray_t* v, int64_t i) {
    uint32_t c = ray_dict_code_any(v, i);
    if (v->type == RAY_STR) {
        size_t l = 0;
        const char* p = c < (uint32_t)ray_vdict_n(v) ? ray_str_vec_get(v->enc_dict, c, &l) : "";
        return ray_str(p ? p : "", l);
    }
    if (c >= (uint32_t)ray_vdict_n(v)) return ray_typed_null(-v->type);
    uint8_t esz = vd_esz(v->type);
    const uint8_t* p = v->enc_dict->data + (size_t)c * esz;
    if (v->type == RAY_SYM && ray_sym_vec_domain(v) != ray_sym_runtime_domain()) {
        int64_t pos;                                 /* a cell of a file's domain: its runtime id */
        memcpy(&pos, p, 8);
        ray_t* s = ray_sym_domain_str(ray_sym_vec_domain(v), pos);
        return ray_sym(s ? ray_sym_intern(ray_str_ptr(s), ray_str_len(s)) : 0);
    }
    return vd_atom_of(v->type, p);
}

ray_t* ray_vdict_decode(ray_t* v) {
    int64_t n = v->len;
    ray_t* d = v->type == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, n) : ray_vec_new(v->type, n);
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
    d->len = n;
    if (v->type == RAY_SYM) ray_sym_vec_adopt_domain(d, v->enc_dict);   /* cells of its domain */
    vd_adopt_pool(d, v->enc_dict);                   /* a STR's descriptors over the dictionary's pool */
    ray_vdict_fill(v, 0, n, d->data);
    d->attrs |= v->attrs & (RAY_ATTR_HAS_NULLS | RAY_ATTR_SORTED);
    return d;
}

ray_t* ray_vdict_pin(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (d) return d;
    ray_t* m = ray_vdict_decode(v);
    if (!m || RAY_IS_ERR(m)) return m ? m : ray_error("oom", NULL);
    return ray_side_pin(v, m);                       /* takes m's reference */
}

void* ray_vdict_data(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (RAY_LIKELY(d != NULL)) return (void*)d->data;
    if (v->len == 0) return (void*)v->data;          /* nothing to decode */
    d = ray_vdict_pin(v);
    if (RAY_IS_ERR(d)) { ray_error_free(d); return NULL; }   /* the message stays in ray_error_msg */
    return (void*)d->data;
}

/* A SYM Dict's rows as a plain vector at the width its domain's cells need
 * (a file's: its count's width, as a plain loaded column; the runtime
 * table's: 8 bytes). */
static ray_t* vd_sym_decode_narrow(ray_t* v) {
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(v);
    uint8_t w = dom == ray_sym_runtime_domain() ? RAY_SYM_W64 : ray_sym_dict_width(ray_sym_domain_count(dom));
    if (w == RAY_SYM_W64) return ray_vdict_decode(v);
    int64_t n = v->len;
    ray_t* d = ray_sym_vec_new(w, n);
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
    d->len = n;
    ray_sym_vec_adopt_domain(d, v->enc_dict);
    const int64_t* dv = (const int64_t*)(const void*)v->enc_dict->data;
    uint32_t m = (uint32_t)ray_vdict_n(v);
    for (int64_t i = 0; i < n; i++) {
        uint32_t c = ray_dict_code_any(v, i);
        ray_write_sym(d->data, i, (uint64_t)(c >= m ? 0 : dv[c]), RAY_SYM, w);
    }
    d->attrs |= v->attrs & RAY_ATTR_HAS_NULLS;
    return d;
}

ray_t* ray_vdict_cow(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    ray_t* c;
    if (d && v->type != RAY_SYM) c = ray_alloc_copy(d);
    else {
        ray_enc_decode_note(v->enc);                 /* a write decodes too */
        c = v->type == RAY_SYM ? vd_sym_decode_narrow(v) : ray_vdict_decode(v);
    }
    if (!c || RAY_IS_ERR(c)) return c ? c : ray_error("oom", NULL);
    ray_release(v);
    return c;
}

void ray_vdict_check_pin(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (!d || RAY_IS_ERR(d)) return;
    uint8_t esz = vd_esz(v->type);
    uint8_t buf[RAY_MORSEL_ELEMS * sizeof(ray_str_t)];   /* the widest row: a STR descriptor */
    for (int64_t s = 0; s < v->len; s += RAY_MORSEL_ELEMS) {
        int64_t m = v->len - s < RAY_MORSEL_ELEMS ? v->len - s : RAY_MORSEL_ELEMS;
        ray_vdict_fill(v, s, m, buf);
        if (d->len != v->len || memcmp(buf, (const char*)d->data + s * esz, (size_t)m * esz) != 0) {
            fprintf(stderr, "ray_vdict_check_pin: a dict %s vector's pinned decode was written "
                            "(a writer skipped ray_cow)\n", ray_type_name(v->type));
            abort();
        }
    }
}

ray_t* ray_vdict_concat(ray_t* a, ray_t* b) {
    if (!ray_is_vdict(a) || !ray_is_vdict(b) || a->type != b->type || a->enc_dict != b->enc_dict ||
        a->enc != b->enc) return NULL;
    int64_t n = a->len + b->len;
    if (n < a->len) return NULL;
    ray_t* o = ray_vdict_like(a, n);
    if (!o || RAY_IS_ERR(o)) return o;
    uint8_t cw = ray_vdict_cw(a);
    if (a->len) memcpy(o->data, a->data, (size_t)a->len * cw);
    if (b->len) memcpy(o->data + (size_t)a->len * cw, b->data, (size_t)b->len * cw);
    o->attrs |= b->attrs & RAY_ATTR_HAS_NULLS;
    return o;
}

/* ---- Reductions ---- */

/* Count of each code (cnt[0..ndict)) and of the null code. */
#define VD_COUNTS(C) do {                                                       \
        const C* s = (const C*)(const void*)v->data;                            \
        const C nl = (C)~(C)0;                                                  \
        for (int64_t i = 0; i < n; i++) { C x = s[i]; if (x == nl) nulls++; else cnt[x]++; } \
    } while (0)

/* The smallest (largest) code used: max of code + 1 wraps the null code to
 * 0; false when every row is null. */
#define VD_MINMAX(C) do {                                                       \
        const C* s = (const C*)(const void*)v->data;                            \
        C m = is_max ? 0 : (C)~(C)0;                                            \
        if (is_max) {                                                    \
            for (int64_t i = 0; i < n; i++) { C x = (C)(s[i] + 1); m = x > m ? x : m; } \
            if (m == 0) return false;                                       \
            *code = (uint32_t)(C)(m - 1);                                    \
        } else {                                                           \
            for (int64_t i = 0; i < n; i++) { C x = s[i]; m = x < m ? x : m; } \
            if (m == (C)~(C)0) return false;                               \
            *code = m;                                                     \
        }                                                                  \
    } while (0)

static bool vd_minmax_code(ray_t* v, bool is_max, uint32_t* code) {
    int64_t n = v->len;
    switch (ray_vdict_cw(v)) {
    case 1:  VD_MINMAX(uint8_t);  break;
    case 2:  VD_MINMAX(uint16_t); break;
    default: VD_MINMAX(uint32_t); break;
    }
    return true;
}
#undef VD_MINMAX

/* Dictionary entry k as int64 (integer types). */
static inline int64_t vd_int_at(ray_t* dict, int64_t k) {
    const void* p = (const void*)dict->data;
    switch (ray_elem_size(dict->type)) {
    case 2:  return ((const int16_t*)p)[k];
    case 4:  return ((const int32_t*)p)[k];
    default: return ((const int64_t*)p)[k];
    }
}

ray_t* ray_vdict_reduce(uint16_t op, ray_t* v) {
    int64_t n = v->len;
    int8_t t = v->type;
    if (n == 0) return NULL;                         /* the reductions' own empty rules */
    if (RAY_VENC_KIND(v->enc) == RAY_VENC_DICTB) {   /* the header's sum, else byte codes */
        int64_t es;
        if ((op == OP_SUM || op == OP_AVG) && vd_int_type(t) && ray_enc_sum(v, &es) &&
            !(op == OP_SUM && (t == RAY_DATE || t == RAY_TIMESTAMP))) {
            ray_t* r = ray_enc_sum_reduce(op, v, es);
            if (r) return r;
        }
        ray_t* w = ray_vdictb_widen(v);
        if (!w || RAY_IS_ERR(w)) return w;
        ray_t* r = ray_vdict_reduce(op, w);
        ray_release(w);
        return r;
    }
    if (op == OP_MIN || op == OP_MAX) {
        /* the plain reduction over one row (the extreme value, or a null)
         * gives the result exactly as the plain path types it */
        ray_t* one = t == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, 1) : ray_vec_new(t, 1);
        if (!one || RAY_IS_ERR(one)) return one ? one : ray_error("oom", NULL);
        one->len = 1;
        if (t == RAY_SYM) ray_sym_vec_adopt_domain(one, v->enc_dict);
        vd_adopt_pool(one, v->enc_dict);
        uint32_t c;
        uint8_t esz = vd_esz(t);
        if (vd_minmax_code(v, op == OP_MAX, &c)) memcpy(one->data, v->enc_dict->data + (size_t)c * esz, esz);
        else {
            uint64_t nb = vd_null_bits(t);
            memcpy(one->data, &nb, esz);
            one->attrs |= RAY_ATTR_HAS_NULLS;
        }
        ray_t* r = op == OP_MIN ? ray_min_fn(one) : ray_max_fn(one);
        ray_release(one);
        return r;
    }
    if (op != OP_SUM && op != OP_AVG) return NULL;
    if (!vd_int_type(t)) return NULL;                /* floats: decoded in row order (the plain sum's association) */
    if (op == OP_SUM && (t == RAY_DATE || t == RAY_TIMESTAMP)) return NULL;   /* sum's type error */
    { int64_t es; if (ray_enc_sum(v, &es)) { ray_t* r = ray_enc_sum_reduce(op, v, es); if (r) return r; } }   /* the header's sum */
    int64_t m = ray_vdict_n(v), nulls = 0;
    int64_t* cnt = (int64_t*)ray_calloc_raw((size_t)(m ? m : 1) * 8);
    if (!cnt) return ray_error("oom", NULL);
    switch (ray_vdict_cw(v)) {
    case 1:  VD_COUNTS(uint8_t);  break;
    case 2:  VD_COUNTS(uint16_t); break;
    default: VD_COUNTS(uint32_t); break;
    }
    i128 s = 0;
    for (int64_t k = 0; k < m; k++) s += (i128)cnt[k] * vd_int_at(v->enc_dict, k);
    ray_free_raw(cnt);
    int64_t nn = n - nulls;
    if (op == OP_SUM) {
        int64_t w = (int64_t)(uint64_t)(unsigned __int128)s;   /* the wrapped total */
        return t == RAY_TIME ? ray_time(w) : ray_i64(w);
    }
    if (nn == 0) return ray_typed_null(-RAY_F64);
    unsigned __int128 u = (unsigned __int128)s;
    return ray_f64(ray_i128_to_f64((int64_t)(uint64_t)(u >> 64), (uint64_t)u) / (double)nn);
}
#undef VD_COUNTS

/* ---- Per-code answers ---- */

typedef struct {
    ray_t*         v;
    const uint8_t* lut;      /* 1 / 2-byte codes: per code, the null code included */
    const uint8_t* ans;      /* 4-byte codes: per dictionary entry */
    uint8_t        nullres;
} vd_map_ctx_t;

static bool vd_map_fill(void* vc, int64_t start, int64_t rows, uint8_t* out) {
    vd_map_ctx_t* c = (vd_map_ctx_t*)vc;
    if (RAY_VENC_KIND(c->v->enc) == RAY_VENC_DICTB) {   /* sub-byte codes: a 16-entry table */
        const uint64_t* w = (const uint64_t*)(const void*)c->v->data;
        uint8_t b = ray_vdictb_bits(c->v);
        uint64_t mk = (1u << b) - 1u;
        for (int64_t i = 0; i < rows; i++) {
            uint64_t bit = (uint64_t)(start + i) * b;
            out[i] = c->lut[(w[bit >> 6] >> (bit & 63u)) & mk];
        }
        return true;
    }
    switch (ray_vdict_cw(c->v)) {
    case 1: {
        const uint8_t* s = c->v->data + start;
        for (int64_t i = 0; i < rows; i++) out[i] = c->lut[s[i]];
        break;
    }
    case 2: {
        const uint16_t* s = (const uint16_t*)(const void*)c->v->data + start;
        for (int64_t i = 0; i < rows; i++) out[i] = c->lut[s[i]];
        break;
    }
    default: {
        const uint32_t* s = (const uint32_t*)(const void*)c->v->data + start;
        for (int64_t i = 0; i < rows; i++) { uint32_t x = s[i]; out[i] = x == 0xFFFFFFFFu ? c->nullres : c->ans[x]; }
        break;
    }
    }
    return true;
}

ray_t* ray_vdict_map_bool(ray_t* v, ray_vdict_apply_fn apply, void* ctx, bool bits) {
    int64_t m = ray_vdict_n(v);
    /* the dictionary, then one null row (a STR's "") */
    ray_t* p = vd_dict_rows(v, 1);
    if (!p || RAY_IS_ERR(p)) { if (p) ray_error_free(p); return NULL; }
    ray_t* r = apply(ctx, p);
    ray_release(p);
    if (!r) return NULL;
    if (RAY_IS_ERR(r)) { ray_error_free(r); ray_error_clear(); return NULL; }
    ray_t* out = NULL;
    if (r->type != RAY_BOOL || r->len != m + 1) goto done;
    {
        uint8_t cw = RAY_VENC_KIND(v->enc) == RAY_VENC_DICTB ? 0 : ray_vdict_cw(v);
        size_t nl = cw == 4 ? 0 : cw == 0 ? 16 : (size_t)ray_vdict_null_code(cw) + 1;
        uint8_t* tab = (uint8_t*)ray_calloc_raw(cw == 4 ? (size_t)(m ? m : 1) : nl);
        if (!tab) goto done;
        for (int64_t k = 0; k < m; k++) tab[k] = (uint8_t)ray_bool_at(r, k);
        vd_map_ctx_t c = { .v = v, .nullres = (uint8_t)ray_bool_at(r, m) };
        if (cw == 4) c.ans = tab;
        else if (cw == 0) { if (m < 16) tab[m] = c.nullres; c.lut = tab; }   /* the null code is m */
        else { tab[nl - 1] = c.nullres; c.lut = tab; }
        if (bits) out = ray_bits_build(v->len, vd_map_fill, &c, true);
        else {
            out = ray_vec_new(RAY_BOOL, v->len);
            if (out && !RAY_IS_ERR(out)) {
                out->len = v->len;
                for (int64_t s = 0; s < v->len; s += 8192)
                    (void)vd_map_fill(&c, s, v->len - s < 8192 ? v->len - s : 8192, out->data + s);
            }
        }
        ray_free_raw(tab);
        if (out && RAY_IS_ERR(out)) { ray_error_free(out); out = NULL; }
    }
done:
    ray_release(r);
    return out;
}

/* ---- Distinct ---- */

ray_t* ray_vdict_distinct(ray_t* v) {
    if (v->type != RAY_SYM && v->type != RAY_STR) {
        ray_t* o = ray_packed_distinct(v);           /* the codes present, ascending */
        /* a float null has no place in the plain kernel's value order (it
         * compares equal to every value): that answer is the caller's */
        if (o && !RAY_IS_ERR(o) && (v->type == RAY_F64 || v->type == RAY_F32) &&
            (o->attrs & RAY_ATTR_HAS_NULLS)) { ray_release(o); return NULL; }
        return o;
    }
    /* SYM: first occurrence */
    int64_t n = v->len, m = ray_vdict_n(v);
    uint8_t cw = ray_vdict_cw(v);
    uint32_t nc = ray_vdict_null_code(cw);
    uint8_t* seen = (uint8_t*)ray_calloc_raw((size_t)m + 1);
    uint32_t* ord = (uint32_t*)ray_alloc_raw(((size_t)m + 1) * 4);
    if (!seen || !ord) { ray_free_raw(seen); ray_free_raw(ord); return ray_error("oom", NULL); }
    int64_t k = 0;
    for (int64_t i = 0; i < n && k <= m; i++) {
        uint32_t c = ray_vdict_code(v, i);
        uint32_t slot = c == nc ? (uint32_t)m : c;
        if (!seen[slot]) { seen[slot] = 1; ord[k++] = c; }
    }
    ray_t* o = ray_vdict_like(v, k);
    if (o && !RAY_IS_ERR(o)) {
        bool null = seen[m] != 0;
        for (int64_t j = 0; j < k; j++)
            switch (cw) {
            case 1:  ((uint8_t*)o->data)[j] = (uint8_t)ord[j]; break;
            case 2:  ((uint16_t*)(void*)o->data)[j] = (uint16_t)ord[j]; break;
            default: ((uint32_t*)(void*)o->data)[j] = ord[j]; break;
            }
        o->attrs = (uint8_t)((o->attrs & ~RAY_ATTR_HAS_NULLS) | (null ? RAY_ATTR_HAS_NULLS : 0));
    }
    ray_free_raw(seen); ray_free_raw(ord);
    return o;
}

/* ---- Parallel decode of any generated encoding (vec/fill.h) ---- */

typedef struct { ray_t* v; ray_t* d; uint8_t esz; uint8_t w; } fd_par_ctx_t;
static void fd_par_task(void* vc, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    fd_par_ctx_t* c = (fd_par_ctx_t*)vc;
    if (c->w == RAY_SYM_W64) { ray_fill_rows(c->v, start, end - start, (char*)c->d->data + (size_t)start * c->esz); return; }
    const int64_t* dv = (const int64_t*)(const void*)c->v->enc_dict->data;   /* a SYM Dict at a narrow width */
    uint32_t m = (uint32_t)ray_vdict_n(c->v);
    if (ray_is_vdict(c->v) && c->w == RAY_SYM_W16 && ray_vdict_cw(c->v) <= 2) {   /* the common case, typed */
        uint16_t* o = (uint16_t*)(void*)c->d->data;
        if (ray_vdict_cw(c->v) == 1) {
            const uint8_t* cs = c->v->data;
            for (int64_t i = start; i < end; i++) { uint32_t k = cs[i]; o[i] = (uint16_t)(k >= m ? 0 : dv[k]); }
        } else {
            const uint16_t* cs = (const uint16_t*)(const void*)c->v->data;
            for (int64_t i = start; i < end; i++) { uint32_t k = cs[i]; o[i] = (uint16_t)(k >= m ? 0 : dv[k]); }
        }
        return;
    }
    for (int64_t i = start; i < end; i++) {
        uint32_t k = ray_dict_code_any(c->v, i);
        ray_write_sym(c->d->data, i, (uint64_t)(k >= m ? 0 : dv[k]), RAY_SYM, c->w);
    }
}

ray_t* ray_fill_decode_par(ray_t* v) {
    if (RAY_UNLIKELY(ray_is_runs(v) && v->type == RAY_SYM && ray_sym_vec_domain(v) != ray_sym_runtime_domain())) {
        /* a file-domain SYM Runs: its cells at the domain's width, as a
         * plain loaded column (through Dict codes over the run values) */
        ray_t* d = ray_runs_dict(v);
        if (d && !RAY_IS_ERR(d)) { ray_t* r = ray_fill_decode_par(d); ray_release(d); return r; }
        if (d) ray_error_free(d);
    }
    ray_pool_t* pool = ray_pool_get();
    if (!ray_pool_par_dispatch_ok(pool, v->len, RAY_PARALLEL_THRESHOLD))
        return v->type == RAY_SYM && ray_is_dict_any(v) ? vd_sym_decode_narrow(v) : ray_fill_decode(v);
    int64_t n = v->len;
    /* a SYM Dict at the width its domain's cells need (a plain loaded
     * column's), every other row as the type's element */
    uint8_t w = RAY_SYM_W64;
    if (v->type == RAY_SYM && ray_is_dict_any(v) && ray_sym_vec_domain(v) != ray_sym_runtime_domain())
        w = ray_sym_dict_width(ray_sym_domain_count(ray_sym_vec_domain(v)));
    ray_t* d = v->type == RAY_SYM ? ray_sym_vec_new(w, n) : ray_vec_new(v->type, n);
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
    d->len = n;
    if (v->type == RAY_SYM) ray_sym_vec_adopt_domain(d, ray_is_dict_any(v) ? v->enc_dict : v);
    if (v->type == RAY_STR && v->str_pool && !RAY_IS_ERR(v->str_pool)) {   /* the rows' pool */
        d->str_pool = v->str_pool;
        ray_retain(d->str_pool);
    }
    fd_par_ctx_t c = { v, d, vd_esz(v->type), w };
    ray_pool_dispatch(pool, fd_par_task, &c, n);
    d->attrs |= v->attrs & (RAY_ATTR_HAS_NULLS | RAY_ATTR_SORTED);
    return d;
}

/* ---- if with an atom ---- */

typedef struct {
    const uint8_t* cond; ray_t* v; ray_t* o; const uint32_t* rm;
    uint32_t vnc, ac, onc, m; uint8_t want; _Atomic(int) nulls;
} vd_sel_ctx_t;

static void vd_sel_task(void* vc, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    vd_sel_ctx_t* c = (vd_sel_ctx_t*)vc;
    const uint8_t* cond = c->cond;
    const uint32_t* rm = c->rm;
    uint32_t vnc = c->vnc, ac = c->ac, onc = c->onc, mn = c->m + 1;
    uint8_t want = c->want;
    uint32_t nn = 0;
    #define VD_SEL(CI, CO) do { const CI* cs = (const CI*)(const void*)c->v->data; CO* os = (CO*)(void*)c->o->data; \
        for (int64_t i = start; i < end; i++) { uint32_t k = cs[i]; uint32_t vc2 = rm[k == vnc ? mn : k]; \
            uint32_t r = (uint8_t)(cond[i] != 0) == want ? vc2 : ac; nn |= r == onc; os[i] = (CO)r; } } while (0)
    switch (ray_vdict_cw(c->v) * 8 + ray_vdict_cw(c->o)) {
    case 9:  VD_SEL(uint8_t,  uint8_t);  break;
    case 10: VD_SEL(uint8_t,  uint16_t); break;
    case 12: VD_SEL(uint8_t,  uint32_t); break;
    case 18: VD_SEL(uint16_t, uint16_t); break;
    case 20: VD_SEL(uint16_t, uint32_t); break;
    default: VD_SEL(uint32_t, uint32_t); break;
    }
    #undef VD_SEL
    if (nn) atomic_store(&c->nulls, 1);
}

ray_t* ray_vdict_select_atom(const uint8_t* cond, ray_t* v, ray_t* atom, bool v_on_true) {
    int8_t t = v->type;
    if (!ray_is_atom(atom) || atom->type != -t || !ray_vdict_type_ok(t) || t == RAY_STR) return NULL;
    int64_t m = ray_vdict_n(v), n = v->len;
    uint8_t esz = vd_esz(t);
    ray_t* p = t == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, m + 1) : ray_vec_new(t, m + 1);
    if (!p || RAY_IS_ERR(p)) return p;
    p->len = m + 1;
    if (t == RAY_SYM) {                              /* runtime ids, the atom's included */
        struct ray_sym_domain_s* dom = ray_sym_vec_domain(v);
        const int64_t* dv = (const int64_t*)(const void*)v->enc_dict->data;
        int64_t* pd = (int64_t*)(void*)p->data;
        for (int64_t k = 0; k < m; k++) {
            if (dom == ray_sym_runtime_domain()) pd[k] = dv[k];
            else {
                ray_t* s = ray_sym_domain_str(dom, dv[k]);
                pd[k] = s ? ray_sym_intern(ray_str_ptr(s), ray_str_len(s)) : 0;
            }
        }
        pd[m] = atom->i64;
    } else {
        if (m) memcpy(p->data, v->enc_dict->data, (size_t)m * esz);
        if (RAY_ATOM_IS_NULL(atom)) { uint64_t nb = vd_null_bits(t); memcpy(p->data + (size_t)m * esz, &nb, esz); }
        else {
            switch (esz) {
            case 2: memcpy(p->data + (size_t)m * 2, &atom->i16, 2); break;
            case 4:
                if (t == RAY_F32) { float f = (float)atom->f64; memcpy(p->data + (size_t)m * 4, &f, 4); }
                else memcpy(p->data + (size_t)m * 4, &atom->i32, 4);
                break;
            default: memcpy(p->data + (size_t)m * 8, &atom->i64, 8); break;
            }
        }
    }
    ray_t* d = ray_vdict_build(t, p->data, m + 1, (int64_t)ray_vdict_null_code(4) - 1);
    ray_release(p);
    if (!d || RAY_IS_ERR(d)) return d;
    uint8_t cw = ray_vdict_cw(d);
    if (cw < ray_vdict_cw(v)) cw = ray_vdict_cw(v);  /* never narrower than v's (keeps the rows' width) */
    if (cw != ray_vdict_cw(d) && cw >= esz) { ray_release(d); return NULL; }
    uint32_t onc = ray_vdict_null_code(cw), dnc = ray_vdict_null_code(ray_vdict_cw(d));
    uint32_t* rm = (uint32_t*)ray_alloc_raw(((size_t)m + 2) * 4);   /* [m + 1]: v's null */
    if (!rm) { ray_release(d); return ray_error("oom", NULL); }
    for (int64_t k = 0; k <= m; k++) { uint32_t c = ray_vdict_code(d, k); rm[k] = c == dnc ? onc : c; }
    ray_t* o = ray_vdict_new(t, cw, d->enc_dict, n);
    ray_release(d);
    if (!o || RAY_IS_ERR(o)) { ray_free_raw(rm); return o; }
    rm[m + 1] = onc;                                 /* v's null code maps here */
    vd_sel_ctx_t c = { .cond = cond, .v = v, .o = o, .rm = rm, .vnc = ray_vdict_null_code(ray_vdict_cw(v)),
                       .ac = rm[m], .onc = onc, .m = (uint32_t)m, .want = (uint8_t)(v_on_true ? 1 : 0) };
    atomic_init(&c.nulls, 0);
    ray_pool_t* pool = ray_pool_get();
    if (ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD)) ray_pool_dispatch(pool, vd_sel_task, &c, n);
    else vd_sel_task(&c, 0, 0, n);
    bool nulls = atomic_load(&c.nulls) != 0;
    ray_free_raw(rm);
    if (nulls) o->attrs |= RAY_ATTR_HAS_NULLS;
    return o;
}

/* ---- Element-wise ops through the dictionary ---- */

typedef struct { ray_t* v; ray_t* o; const uint32_t* rm; uint32_t vnc, mn; } vd_remap_ctx_t;

static void vd_remap_task(void* vc, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    vd_remap_ctx_t* c = (vd_remap_ctx_t*)vc;
    const uint32_t* rm = c->rm;
    uint32_t vnc = c->vnc, mn = c->mn;
    #define VD_RM(CI, CO) do { const CI* cs = (const CI*)(const void*)c->v->data; CO* os = (CO*)(void*)c->o->data; \
        for (int64_t i = start; i < end; i++) { uint32_t k = cs[i]; os[i] = (CO)rm[k == vnc ? mn : k]; } } while (0)
    switch (ray_vdict_cw(c->v) * 8 + ray_vdict_cw(c->o)) {
    case 9:  VD_RM(uint8_t,  uint8_t);  break;
    case 10: VD_RM(uint8_t,  uint16_t); break;
    case 12: VD_RM(uint8_t,  uint32_t); break;
    case 17: VD_RM(uint16_t, uint8_t);  break;
    case 18: VD_RM(uint16_t, uint16_t); break;
    case 20: VD_RM(uint16_t, uint32_t); break;
    case 33: VD_RM(uint32_t, uint8_t);  break;
    case 34: VD_RM(uint32_t, uint16_t); break;
    default: VD_RM(uint32_t, uint32_t); break;
    }
    #undef VD_RM
}

ray_t* ray_vdict_map(ray_t* v, ray_vdict_apply_fn apply, void* ctx) {
    if (RAY_VENC_KIND(v->enc) == RAY_VENC_DICTB) {   /* sub-byte codes: through byte codes */
        ray_t* w = ray_vdictb_widen(v);
        if (!w || RAY_IS_ERR(w)) { if (w) ray_error_free(w); return NULL; }
        ray_t* r = ray_vdict_map(w, apply, ctx);
        ray_release(w);
        return r;
    }
    int64_t m = ray_vdict_n(v);
    ray_t* p = vd_dict_rows(v, 1);
    if (!p || RAY_IS_ERR(p)) { if (p) ray_error_free(p); return NULL; }
    ray_t* r = apply(ctx, p);
    ray_release(p);
    if (!r) return NULL;
    if (RAY_IS_ERR(r)) { ray_error_free(r); ray_error_clear(); return NULL; }
    ray_t* out = NULL;
    int8_t rt = r->type;
    if (r->len != m + 1 || !ray_vdict_type_ok(rt) || (r->enc & RAY_VENC_NONRESIDENT) ||
        (rt == RAY_SYM && (ray_sym_w(r) != RAY_SYM_W64 || ray_sym_vec_domain(r) != ray_sym_runtime_domain())))
        goto done;
    {
        ray_t* d = rt == RAY_STR ? vd_build_str(r, (int64_t)ray_vdict_null_code(4) - 1)
                                 : ray_vdict_build(rt, r->data, m + 1, (int64_t)ray_vdict_null_code(4) - 1);
        if (!d || RAY_IS_ERR(d)) { if (d) ray_error_free(d); goto done; }
        uint8_t cw = ray_vdict_cw(d);
        uint32_t* rm = (uint32_t*)ray_alloc_raw(((size_t)m + 1) * 4);
        if (!rm) { ray_release(d); goto done; }
        for (int64_t k = 0; k <= m; k++) rm[k] = ray_vdict_code(d, k);
        out = ray_vdict_new(rt, cw, d->enc_dict, v->len);
        /* a null answer reaches a row: an entry's, or the null row's when v may hold a null */
        uint32_t dnc = ray_vdict_null_code(cw);
        bool nulls = (v->attrs & RAY_ATTR_HAS_NULLS) && rm[m] == dnc;
        for (int64_t k = 0; k < m && !nulls; k++) nulls = rm[k] == dnc;
        ray_release(d);
        if (!out || RAY_IS_ERR(out)) { if (out) ray_error_free(out); out = NULL; ray_free_raw(rm); goto done; }
        vd_remap_ctx_t c = { v, out, rm, ray_vdict_null_code(ray_vdict_cw(v)), (uint32_t)m };
        ray_pool_t* pool = ray_pool_get();
        if (ray_pool_par_dispatch_ok(pool, v->len, RAY_PARALLEL_THRESHOLD)) ray_pool_dispatch(pool, vd_remap_task, &c, v->len);
        else vd_remap_task(&c, 0, 0, v->len);
        ray_free_raw(rm);
        if (nulls) out->attrs |= RAY_ATTR_HAS_NULLS;
    }
done:
    ray_release(r);
    return out;
}

/* ---- Sub-byte codes (RAY_VENC_DICTB) ---- */

uint8_t ray_vdictb_width(int64_t ndict, bool nulls) {
    int64_t need = ndict + (nulls ? 1 : 0);
    if (ndict < 1) return 0;
    for (uint8_t b = 1; b <= 4; b = (uint8_t)(b * 2)) if (need <= ((int64_t)1 << b)) return b;
    return 0;
}

static uint8_t vdb_code(uint8_t b) { return b == 1 ? 0 : b == 2 ? 1 : 2; }

ray_t* ray_vdictb_new(int8_t type, uint8_t bits, ray_t* dict, int64_t n) {
    if (n < 0 || (uint64_t)n > SIZE_MAX / 8) return ray_error("oom", NULL);
    size_t bytes = ray_vdictb_bytes(n, bits);
    ray_t* v = ray_alloc(bytes);
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
    ray_hdr_clear_ext(v);
    if (bytes) memset(v->data, 0, bytes);
    v->type  = type;
    v->attrs = 0;
    v->enc   = (uint8_t)(RAY_VENC_DICTB | vdb_code(bits));
    v->len   = n;
    ray_retain(dict);
    v->enc_dict = dict;
    if (type == RAY_SYM) {
        v->sym_domain = ray_sym_vec_domain(dict);
        ray_sym_domain_retain(v->sym_domain);
    }
    vd_adopt_pool(v, dict);
    vd_set_stats(v);
    return v;
}

/* Code c written at row i of a zeroed sub-byte payload. */
static inline void vdb_put(uint64_t* w, uint8_t b, int64_t i, uint32_t c) {
    uint64_t bit = (uint64_t)i * b;
    w[bit >> 6] |= (uint64_t)c << (bit & 63u);
}

ray_t* ray_vdictb_narrow(ray_t* v) {
    if (!ray_is_vdict(v)) return NULL;
    int64_t m = ray_vdict_n(v), n = v->len;
    bool nulls = (v->attrs & RAY_ATTR_HAS_NULLS) != 0;
    uint8_t b = ray_vdictb_width(m, nulls);
    if (!b) return NULL;
    ray_t* o = ray_vdictb_new(v->type, b, v->enc_dict, n);
    if (!o || RAY_IS_ERR(o)) return o;
    uint64_t* w = (uint64_t*)(void*)o->data;
    uint32_t um = (uint32_t)m;
    const uint8_t* s = v->data;                      /* m <= 16: one-byte codes */
    if (b == 1 && !nulls) {                          /* 64 rows a word */
        for (int64_t i = 0; i < n; i += 64) {
            int64_t e = n - i < 64 ? n - i : 64;
            uint64_t x = 0;
            for (int64_t j = 0; j < e; j++) x |= (uint64_t)(s[i + j] & 1u) << j;
            w[i >> 6] = x;
        }
    } else
        for (int64_t i = 0; i < n; i++) { uint32_t c = s[i]; vdb_put(w, b, i, c >= um ? um : c); }
    o->attrs = (uint8_t)(v->attrs & (RAY_ATTR_HAS_NULLS | RAY_ATTR_SORTED));
    o->enc_dict_pad = v->enc_dict_pad;               /* the sum stat, the same rows */
    return o;
}

ray_t* ray_vdictb_widen(ray_t* v) {
    int64_t n = v->len;
    ray_t* o = ray_vdict_new(v->type, 1, v->enc_dict, n);
    if (!o || RAY_IS_ERR(o)) return o;
    uint32_t m = (uint32_t)ray_vdict_n(v);
    uint8_t* d = o->data;
    const uint64_t* w = (const uint64_t*)(const void*)v->data;
    uint8_t b = ray_vdictb_bits(v);
    uint64_t mk = (1u << b) - 1u;
    for (int64_t i = 0; i < n; i++) {
        uint64_t bit = (uint64_t)i * b;
        uint32_t c = (uint32_t)((w[bit >> 6] >> (bit & 63u)) & mk);
        d[i] = c >= m ? 0xFFu : (uint8_t)c;
    }
    o->attrs = (uint8_t)(v->attrs & (RAY_ATTR_HAS_NULLS | RAY_ATTR_SORTED));
    return o;
}

/* Rows [start, start + n) as elements: a table of the dictionary's values
 * (the null code's the type's null), then one lookup a row. */
static void vdb_fill(ray_t* v, int64_t start, int64_t n, void* out) {
    if (v->type == RAY_STR) {
        const ray_str_t* dv = (const ray_str_t*)(const void*)v->enc_dict->data;
        uint32_t m = (uint32_t)ray_vdict_n(v);
        ray_str_t* o = (ray_str_t*)out;
        for (int64_t i = 0; i < n; i++) {
            uint32_t c = ray_vdictb_code(v, start + i);
            if (c < m) memcpy(&o[i], &dv[c], sizeof(ray_str_t));
            else memset(&o[i], 0, sizeof(ray_str_t));
        }
        return;
    }
    uint8_t esz = vd_esz(v->type), b = ray_vdictb_bits(v);
    int64_t m = ray_vdict_n(v);
    uint64_t tab[16];
    uint64_t nb = vd_null_bits(v->type);
    for (int k = 0; k < 16; k++) {
        tab[k] = nb;
        if (k < m) { uint64_t x = 0; memcpy(&x, v->enc_dict->data + (size_t)k * esz, esz); tab[k] = x; }
    }
    const uint64_t* w = (const uint64_t*)(const void*)v->data;
    uint64_t mk = (1u << b) - 1u;
    #define VDB_FILL(T) do { T* o = (T*)out;                                     \
        for (int64_t i = 0; i < n; i++) {                                       \
            uint64_t bit = (uint64_t)(start + i) * b;                           \
            o[i] = (T)tab[(w[bit >> 6] >> (bit & 63u)) & mk];                   \
        } } while (0)
    switch (esz) {
    case 2:  VDB_FILL(vd_u16_t); break;
    case 4:  VDB_FILL(vd_u32_t); break;
    default: VDB_FILL(vd_u64_t); break;
    }
    #undef VDB_FILL
}

typedef struct { ray_t* v; const int64_t* idx; uint64_t* w; uint8_t b; int64_t n; } vdb_g_ctx_t;
static void vdb_g_task(void* vc, uint32_t wid, int64_t ts, int64_t te) {
    (void)wid;
    vdb_g_ctx_t* c = (vdb_g_ctx_t*)vc;
    for (int64_t t = ts; t < te; t++) {              /* 16384 rows a task: whole words */
        int64_t a = t * 16384, z = a + 16384 < c->n ? a + 16384 : c->n;
        for (int64_t i = a; i < z; i++) vdb_put(c->w, c->b, i, ray_vdictb_code(c->v, c->idx[i]));
    }
}

ray_t* ray_vdictb_gather(ray_t* v, const int64_t* idx, int64_t n) {
    uint8_t b = ray_vdictb_bits(v);
    ray_t* o = ray_vdictb_new(v->type, b, v->enc_dict, n);
    if (!o || RAY_IS_ERR(o)) return o;
    vdb_g_ctx_t c = { v, idx, (uint64_t*)(void*)o->data, b, n };
    int64_t nt = (n + 16383) / 16384;
    ray_pool_t* pool = ray_pool_get();
    if (nt > 1 && ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD)) ray_pool_dispatch_n(pool, vdb_g_task, &c, (uint32_t)nt);
    else vdb_g_task(&c, 0, 0, nt);
    o->attrs = (uint8_t)(v->attrs & RAY_ATTR_HAS_NULLS);
    return o;
}

typedef struct { ray_t* v; ray_t* pos; uint64_t* w; uint8_t b; int64_t n; } vdb_gp_ctx_t;
#define VDB_GP_CHUNK 16384                           /* rows a task: whole words for any code width */
static void vdb_gp_task(void* vc, uint32_t wid, int64_t ts, int64_t te) {
    (void)wid;
    vdb_gp_ctx_t* c = (vdb_gp_ctx_t*)vc;
    int64_t buf[1024];
    for (int64_t t = ts; t < te; t++) {
        int64_t a = t * VDB_GP_CHUNK, z = a + VDB_GP_CHUNK < c->n ? a + VDB_GP_CHUNK : c->n;
        for (int64_t s0 = a; s0 < z; s0 += 1024) {
            int64_t m = z - s0 < 1024 ? z - s0 : 1024;
            ray_fill_rows(c->pos, s0, m, buf);
            for (int64_t i = 0; i < m; i++) vdb_put(c->w, c->b, s0 + i, ray_vdictb_code(c->v, buf[i]));
        }
    }
}

ray_t* ray_vdictb_gather_pos(ray_t* v, ray_t* pos) {
    int64_t n = pos->len;
    if (ray_is_range(pos) && ray_range_step(pos) == 1) return ray_vdictb_slice(v, ray_range_start(pos), n);
    if (!ray_is_fill(pos)) return ray_vdictb_gather(v, (const int64_t*)ray_data(pos), n);
    uint8_t b = ray_vdictb_bits(v);
    ray_t* o = ray_vdictb_new(v->type, b, v->enc_dict, n);
    if (!o || RAY_IS_ERR(o)) return o;
    vdb_gp_ctx_t c = { v, pos, (uint64_t*)(void*)o->data, b, n };
    int64_t nt = (n + VDB_GP_CHUNK - 1) / VDB_GP_CHUNK;
    ray_pool_t* pool = ray_pool_get();
    if (nt > 1 && ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD)) ray_pool_dispatch_n(pool, vdb_gp_task, &c, (uint32_t)nt);
    else vdb_gp_task(&c, 0, 0, nt);
    o->attrs = (uint8_t)(v->attrs & RAY_ATTR_HAS_NULLS);
    return o;
}

ray_t* ray_vdictb_slice(ray_t* v, int64_t off, int64_t len) {
    uint8_t b = ray_vdictb_bits(v);
    ray_t* o = ray_vdictb_new(v->type, b, v->enc_dict, len);
    if (!o || RAY_IS_ERR(o)) return o;
    uint64_t* w = (uint64_t*)(void*)o->data;
    if (((uint64_t)off * b & 63u) == 0) {             /* word-aligned: the words copied */
        size_t bytes = ray_vdictb_bytes(len, b);
        memcpy(w, (const uint8_t*)v->data + ((uint64_t)off * b >> 3), bytes);
        uint64_t tail = (uint64_t)len * b & 63u;      /* clear past the last row */
        if (tail && bytes) w[bytes / 8 - 1] &= ((uint64_t)1 << tail) - 1u;
    } else
        for (int64_t i = 0; i < len; i++) vdb_put(w, b, i, ray_vdictb_code(v, off + i));
    o->attrs = (uint8_t)(v->attrs & (RAY_ATTR_HAS_NULLS | RAY_ATTR_SORTED));
    return o;
}

int64_t ray_vdictb_sym_cell(ray_t* v, int64_t i) {
    uint32_t c = ray_vdictb_code(v, i);
    return c >= (uint32_t)ray_vdict_n(v) ? 0 : ((const int64_t*)(const void*)v->enc_dict->data)[c];
}
