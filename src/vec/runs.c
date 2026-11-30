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

#include "vec/runs.h"
#include "vec/esum.h"
#include "vec/fill.h"
#include "vec/bits.h"
#include "vec/gen.h"
#include "vec/vdict.h"
#include "vec/packed.h"
#include "vec/vec.h"
#include "core/types.h"
#include "mem/heap.h"
#include "ops/ops.h"
#include "ops/idxop.h"     /* ray_i128_to_f64 */
#include "table/domain.h"
#include "table/sym.h"
#include "lang/format.h"   /* ray_type_name */
#include "lang/eval.h"     /* ray_min_fn, ray_max_fn */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef __int128 i128;

typedef uint16_t vr_u16_t __attribute__((aligned(1), may_alias));
typedef uint32_t vr_u32_t __attribute__((aligned(1), may_alias));
typedef uint64_t vr_u64_t __attribute__((aligned(1), may_alias));

bool ray_runs_type_ok(int8_t t) {
    return t == RAY_U8 || t == RAY_I16 || t == RAY_I32 || t == RAY_I64 || t == RAY_DATE ||
           t == RAY_TIME || t == RAY_TIMESTAMP || t == RAY_F32 || t == RAY_F64 || t == RAY_SYM;
}

static bool vr_int_type(int8_t t) {
    return t == RAY_U8 || t == RAY_I16 || t == RAY_I32 || t == RAY_I64 ||
           t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP;
}

/* Value k as element bits (zero-extended). */
static inline uint64_t vr_bits(const uint8_t* vals, uint8_t esz, int64_t k) {
    uint64_t x = 0;
    memcpy(&x, vals + (size_t)k * esz, esz);
    return x;
}

/* An integer element (bits) as int64, signed. */
static inline int64_t vr_ival(int8_t t, uint64_t b) {
    switch (ray_runs_esz(t)) {
    case 1:  return (int64_t)(uint8_t)b;
    case 2:  return (int64_t)(int16_t)(uint16_t)b;
    case 4:  return (int64_t)(int32_t)(uint32_t)b;
    default: return (int64_t)b;
    }
}

static inline double vr_fval(int8_t t, uint64_t b) {
    if (t == RAY_F32) { uint32_t x = (uint32_t)b; float f; memcpy(&f, &x, 4); return f; }
    double d; memcpy(&d, &b, 8); return d;
}

static bool vr_is_null_bits(int8_t t, uint64_t b) {
    switch (t) {
    case RAY_U8:  return false;
    case RAY_I16: return (int16_t)(uint16_t)b == NULL_I16;
    case RAY_I32: case RAY_DATE: case RAY_TIME: return (int32_t)(uint32_t)b == NULL_I32;
    case RAY_F32: case RAY_F64: { double d = vr_fval(t, b); return d != d; }
    case RAY_SYM: return b == 0;
    default:      return (int64_t)b == NULL_I64;
    }
}

/* The type's null as element bits (zero-extended). */
static uint64_t vr_null_bits(int8_t t) {
    switch (t) {
    case RAY_I16:  return (uint16_t)NULL_I16;
    case RAY_I32: case RAY_DATE: case RAY_TIME: return (uint32_t)NULL_I32;
    case RAY_F32:  { float f = NULL_F32; uint32_t b; memcpy(&b, &f, 4); return b; }
    case RAY_F64:  { double f = NULL_F64; uint64_t b; memcpy(&b, &f, 8); return b; }
    case RAY_SYM: case RAY_U8: return 0;
    default:       return (uint64_t)NULL_I64;
    }
}

ray_t* ray_runs_new(int8_t type, int64_t nr, int64_t n) {
    if (nr < 0 || nr > RAY_RUNS_NMASK || n < 0) return ray_error("oom", NULL);
    size_t bytes = ray_runs_bytes(type, nr);
    ray_t* v = ray_alloc(bytes);
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
    ray_hdr_clear_ext(v);
    if (bytes) memset(v->data + (size_t)nr * 8, 0, bytes - (size_t)nr * 8);   /* the values' pad */
    v->type = type;
    v->attrs = 0;
    v->enc = RAY_VENC_RUNS;
    v->len = n;
    v->enc_a = nr;
    return v;
}

/* Order of two non-equal values a < b in the type's order (a null first, a
 * SYM by its string through dom). */
static bool vr_less(int8_t t, uint64_t a, uint64_t b, struct ray_sym_domain_s* dom) {
    if (t == RAY_SYM) {
        if (a == 0) return b != 0;
        if (b == 0) return false;
        ray_t* sa = dom ? ray_sym_domain_str(dom, (int64_t)a) : ray_sym_str((int64_t)a);
        ray_t* sb = dom ? ray_sym_domain_str(dom, (int64_t)b) : ray_sym_str((int64_t)b);
        if (!sa || !sb) return false;
        size_t la = ray_str_len(sa), lb = ray_str_len(sb), m = la < lb ? la : lb;
        int c = m ? memcmp(ray_str_ptr(sa), ray_str_ptr(sb), m) : 0;
        return c ? c < 0 : la < lb;
    }
    if (t == RAY_F32 || t == RAY_F64) {
        double x = vr_fval(t, a), y = vr_fval(t, b);
        if (x != x) return y == y;
        if (y != y) return false;
        return x < y;
    }
    return vr_ival(t, a) < vr_ival(t, b);
}

static void vr_seal(ray_t* v, int asc_hint);
void ray_runs_seal(ray_t* v) { vr_seal(v, -1); }

/* asc_hint: -1 find the order flag from the values (a SYM's strings), else
 * it is given (a slice or an ascending gather of an ascending vector
 * ascends; of another one it is left unproven: no string compares). */
static void vr_seal(ray_t* v, int asc_hint) {
    int8_t t = v->type;
    int64_t nr = ray_runs_n(v);
    uint8_t esz = ray_runs_esz(t);
    const uint8_t* vals = ray_runs_vals(v);
    const int64_t* ends = ray_runs_ends(v);
    struct ray_sym_domain_s* dom = t == RAY_SYM ? ray_sym_vec_domain(v) : NULL;
    if (dom == ray_sym_runtime_domain()) dom = NULL;
    bool nulls = false, asc = true, any = false, ints = vr_int_type(t), sok = ints;
    int64_t lo = 0, hi = 0, sum = 0;
    double flo = 0, fhi = 0;
    for (int64_t k = 0; k < nr; k++) {
        uint64_t b = vr_bits(vals, esz, k);
        int64_t cnt = ends[k] - (k ? ends[k - 1] : 0);
        if (asc_hint < 0 && k && asc && !vr_less(t, vr_bits(vals, esz, k - 1), b, dom)) asc = false;
        if (vr_is_null_bits(t, b)) { nulls = true; continue; }
        if (ints) {
            int64_t x = vr_ival(t, b), p;
            if (!any || x < lo) lo = x;
            if (!any || x > hi) hi = x;
            if (__builtin_mul_overflow(x, cnt, &p)) sok = false;
            else ray_esum_add(&sum, &sok, p);
        } else if (t != RAY_SYM) {
            double x = vr_fval(t, b);
            if (!any || x < flo) flo = x;
            if (!any || x > fhi) fhi = x;
        }
        any = true;
    }
    v->attrs = (uint8_t)((v->attrs & ~RAY_ATTR_HAS_NULLS) | (nulls ? RAY_ATTR_HAS_NULLS : 0));
    if (asc_hint >= 0) asc = asc_hint == 1;
    v->enc_a = nr | (asc ? RAY_RUNS_ASC : 0);
    v->op_b = 0;
    if (ints) { v->stat_lo = lo; v->stat_hi = hi; if (any) ray_enc_sum_set(v, sum, sok); }
    else if (t == RAY_SYM) v->stat_lo = v->stat_hi = 0;
    else { v->stat_flo = flo; v->stat_fhi = fhi; }
}

int64_t ray_runs_count(int8_t t, const void* rows_v, int64_t n, int64_t max) {
    const uint8_t* rows = (const uint8_t*)rows_v;
    uint8_t esz = ray_runs_esz(t);
    if (n <= 0) return 0;
    int64_t nr = 1;
    #define VR_COUNT(T) do { const T* r = (const T*)(const void*)rows;               \
        for (int64_t i = 1; i < n; i++) if (r[i] != r[i - 1] && ++nr > max) return nr; } while (0)
    switch (esz) {
    case 1:  VR_COUNT(uint8_t);  break;
    case 2:  VR_COUNT(vr_u16_t); break;
    case 4:  VR_COUNT(vr_u32_t); break;
    default: VR_COUNT(vr_u64_t); break;
    }
    #undef VR_COUNT
    return nr;
}

ray_t* ray_runs_build(int8_t t, const void* rows_v, int64_t n, int64_t max_runs,
                      struct ray_sym_domain_s* dom) {
    if (!ray_runs_type_ok(t) || n <= 0) return NULL;
    int64_t nr = ray_runs_count(t, rows_v, n, max_runs);
    if (nr > max_runs) return NULL;
    ray_t* v = ray_runs_new(t, nr, n);
    if (!v || RAY_IS_ERR(v)) return v;
    if (t == RAY_SYM) {
        v->sym_domain = dom ? dom : ray_sym_runtime_domain();
        if (dom) ray_sym_domain_retain(dom);
    }
    const uint8_t* rows = (const uint8_t*)rows_v;
    uint8_t esz = ray_runs_esz(t);
    int64_t* ends = (int64_t*)(void*)v->data;
    uint8_t* vals = v->data + (size_t)nr * 8;
    int64_t k = 0;
    memcpy(vals, rows, esz);
    for (int64_t i = 1; i < n; i++)
        if (memcmp(rows + (size_t)i * esz, rows + (size_t)(i - 1) * esz, esz) != 0) {
            ends[k++] = i;
            memcpy(vals + (size_t)k * esz, rows + (size_t)i * esz, esz);
        }
    ends[k] = n;
    ray_runs_seal(v);
    return v;
}

/* Runs over n rows of byte width w at p (the run boundaries only). */
static int64_t vr_count_w(const uint8_t* p, uint8_t w, int64_t n, int64_t max) {
    if (n <= 0) return 0;
    int64_t nr = 1;
    #define VR_CW(T) do { const T* r = (const T*)(const void*)p;                       \
        for (int64_t i = 1; i < n; i++) if (r[i] != r[i - 1] && ++nr > max) return nr; } while (0)
    switch (w) {
    case 1:  VR_CW(uint8_t);  break;
    case 2:  VR_CW(vr_u16_t); break;
    case 4:  VR_CW(vr_u32_t); break;
    default: VR_CW(vr_u64_t); break;
    }
    #undef VR_CW
    return nr;
}

ray_t* ray_runs_of(ray_t* v, int64_t max_runs, int asc_hint) {
    int8_t t = v->type;
    int64_t n = v->len;
    if (!ray_runs_type_ok(t) || n < 2 || max_runs < 1) return NULL;
    bool dict = ray_is_vdict(v);
    if (!dict && (v->enc & RAY_VENC_NONRESIDENT)) return NULL;
    uint8_t w = dict ? ray_vdict_cw(v) : t == RAY_SYM ? (uint8_t)(1u << ray_sym_w(v)) : ray_runs_esz(t);
    const uint8_t* p = dict ? v->data : (const uint8_t*)ray_data(v);
    if (!p) return NULL;
    int64_t nr = vr_count_w(p, w, n, max_runs);
    if (nr > max_runs) return NULL;
    ray_t* o = ray_runs_new(t, nr, n);
    if (!o || RAY_IS_ERR(o)) return o;
    if (t == RAY_SYM) {
        o->sym_domain = ray_sym_vec_domain(dict ? v->enc_dict : v);
        ray_sym_domain_retain(o->sym_domain);
    }
    uint8_t esz = ray_runs_esz(t);
    int64_t* ends = (int64_t*)(void*)o->data;
    uint8_t* vals = o->data + (size_t)nr * 8;
    int64_t k = 0;
    int64_t m = dict ? ray_vdict_n(v) : 0;
    uint64_t nb = vr_null_bits(t);                    /* the type's null for the null code */
    /* the run starts, found typed (no per-row memcmp), then each run's value */
    int64_t* st = ends;                                /* the starts first, shifted into ends below */
    {
        int64_t q = 0;
        st[q++] = 0;
        #define VR_ST(T) do { const T* r = (const T*)(const void*)p;                       \
            for (int64_t i = 1; i < n; i++) if (r[i] != r[i - 1]) st[q++] = i; } while (0)
        switch (w) {
        case 1:  VR_ST(uint8_t);  break;
        case 2:  VR_ST(vr_u16_t); break;
        case 4:  VR_ST(vr_u32_t); break;
        default: VR_ST(vr_u64_t); break;
        }
        #undef VR_ST
    }
    for (int64_t kk = 0; kk < nr; kk++) {
        int64_t i = st[kk];
        if (kk) ends[kk - 1] = i;                    /* (st[kk] read before ends[kk - 1] overwrites st[kk - 1]) */
        uint64_t x;
        if (dict) {
            uint32_t c = ray_vdict_code(v, i);
            if ((int64_t)c >= m) x = nb;
            else { x = 0; memcpy(&x, v->enc_dict->data + (size_t)c * esz, esz); }
        } else if (t == RAY_SYM) x = (uint64_t)ray_read_sym(p, i, RAY_SYM, ray_sym_w(v));
        else { x = 0; memcpy(&x, p + (size_t)i * w, w); }
        memcpy(vals + (size_t)k * esz, &x, esz);
        k++;
    }
    ends[k - 1] = n;
    o->attrs = (uint8_t)(v->attrs & RAY_ATTR_SORTED);
    vr_seal(o, asc_hint);
    return o;
}

ray_t* ray_runs_encode(ray_t* x) {
    if (!ray_runs_type_ok(x->type)) return NULL;
    if (x->len == 0) return NULL;
    if (ray_is_runs(x)) return ray_runs_slice(x, 0, x->len);
    ray_t* tmp = NULL;
    ray_t* p = x;
    if (x->type == RAY_SYM && (ray_is_fill(x) || ray_sym_w(x) != RAY_SYM_W64)) {
        /* cells of its domain at 8 bytes */
        tmp = ray_sym_vec_new(RAY_SYM_W64, x->len);
        if (!tmp || RAY_IS_ERR(tmp)) return tmp ? tmp : ray_error("oom", NULL);
        tmp->len = x->len;
        ray_sym_vec_adopt_domain(tmp, ray_is_dict_any(x) ? x->enc_dict : x);
        if (ray_is_fill(x)) ray_fill_rows(x, 0, x->len, tmp->data);
        else {
            const void* d = ray_data(x);
            if (!d) { ray_release(tmp); return ray_error("oom", NULL); }
            for (int64_t i = 0; i < x->len; i++)
                ((int64_t*)(void*)tmp->data)[i] = ray_read_sym(d, i, RAY_SYM, ray_sym_w(x));
        }
        p = tmp;
    } else if (ray_is_fill(x)) {
        tmp = ray_fill_decode(x);
        if (!tmp || RAY_IS_ERR(tmp)) return tmp;
        p = tmp;
    }
    const void* d = ray_data(p);
    ray_t* o = NULL;
    if (!d) o = ray_error("oom", NULL);
    else {
        struct ray_sym_domain_s* dom = p->type == RAY_SYM ? ray_sym_vec_domain(p) : NULL;
        o = ray_runs_build(p->type, d, p->len, INT64_MAX,
                           dom == ray_sym_runtime_domain() ? NULL : dom);
    }
    if (tmp) ray_release(tmp);
    return o;
}

/* ---- Rows ---- */

void ray_runs_fill(ray_t* v, int64_t start, int64_t n, void* out) {
    if (n <= 0) return;
    uint8_t esz = ray_runs_esz(v->type);
    const int64_t* ends = ray_runs_ends(v);
    const uint8_t* vals = ray_runs_vals(v);
    int64_t k = ray_runs_find(v, start), i = start, e = start + n;
    #define VR_FILL(T) do { T* o = (T*)out - start;                                    \
        while (i < e) { int64_t z = ends[k] < e ? ends[k] : e; T x; memcpy(&x, vals + (size_t)k * sizeof(T), sizeof(T)); \
                        for (; i < z; i++) o[i] = x;                   \
                        k++; } } while (0)
    switch (esz) {
    case 1:  VR_FILL(uint8_t);  break;
    case 2:  VR_FILL(vr_u16_t); break;
    case 4:  VR_FILL(vr_u32_t); break;
    default: VR_FILL(vr_u64_t); break;
    }
    #undef VR_FILL
}

static ray_t* vr_atom_of(int8_t t, uint64_t b) {
    switch (t) {
    case RAY_U8:        return ray_u8((uint8_t)b);
    case RAY_I16:       return ray_i16((int16_t)(uint16_t)b);
    case RAY_I32:       return ray_i32((int32_t)(uint32_t)b);
    case RAY_DATE:      return ray_date((int32_t)(uint32_t)b);
    case RAY_TIME:      return ray_time((int32_t)(uint32_t)b);
    case RAY_F32:       return ray_f32((float)vr_fval(t, b));
    case RAY_F64:       return ray_f64(vr_fval(t, b));
    case RAY_I64:       return ray_i64((int64_t)b);
    case RAY_TIMESTAMP: return ray_timestamp((int64_t)b);
    default:            return ray_error("type", NULL);
    }
}

ray_t* ray_runs_atom(ray_t* v, int64_t i) {
    int8_t t = v->type;
    uint64_t b = vr_bits(ray_runs_vals(v), ray_runs_esz(t), ray_runs_find(v, i));
    if (vr_is_null_bits(t, b)) return ray_typed_null(-t);
    if (t == RAY_SYM) {
        struct ray_sym_domain_s* dom = ray_sym_vec_domain(v);
        if (dom == ray_sym_runtime_domain()) return ray_sym((int64_t)b);
        ray_t* s = ray_sym_domain_str(dom, (int64_t)b);
        return ray_sym(s ? ray_sym_intern(ray_str_ptr(s), ray_str_len(s)) : 0);
    }
    return vr_atom_of(t, b);
}

bool ray_runs_is_null(ray_t* v, int64_t i) {
    if (!(v->attrs & RAY_ATTR_HAS_NULLS)) return false;
    return vr_is_null_bits(v->type, vr_bits(ray_runs_vals(v), ray_runs_esz(v->type), ray_runs_find(v, i)));
}

int64_t ray_runs_sym_cell(ray_t* v, int64_t i) {
    return (int64_t)vr_bits(ray_runs_vals(v), 8, ray_runs_find(v, i));
}

static ray_t* vr_plain_new(ray_t* v, int64_t n) {
    ray_t* d = v->type == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, n) : ray_vec_new(v->type, n);
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
    d->len = n;
    if (v->type == RAY_SYM) ray_sym_vec_adopt_domain(d, v);
    return d;
}

ray_t* ray_runs_decode(ray_t* v) {
    ray_t* d = vr_plain_new(v, v->len);
    if (!d || RAY_IS_ERR(d)) return d;
    ray_runs_fill(v, 0, v->len, d->data);
    d->attrs |= v->attrs & (RAY_ATTR_HAS_NULLS | RAY_ATTR_SORTED);
    return d;
}

ray_t* ray_runs_values(ray_t* v) {
    int64_t nr = ray_runs_n(v);
    ray_t* d = vr_plain_new(v, nr);
    if (!d || RAY_IS_ERR(d)) return d;
    if (nr) memcpy(d->data, ray_runs_vals(v), (size_t)nr * ray_runs_esz(v->type));
    d->attrs |= v->attrs & RAY_ATTR_HAS_NULLS;
    return d;
}

/* An nr-run vector like v (type, domain), no rows. */
static ray_t* vr_like(ray_t* v, int64_t nr, int64_t n) {
    ray_t* o = ray_runs_new(v->type, nr, n);
    if (!o || RAY_IS_ERR(o)) return o;
    if (v->type == RAY_SYM) { o->sym_domain = ray_sym_vec_domain(v); ray_sym_domain_retain(o->sym_domain); }
    return o;
}

ray_t* ray_runs_slice(ray_t* v, int64_t off, int64_t len) {
    if (len <= 0) return vr_like(v, 0, 0);
    int64_t k0 = ray_runs_find(v, off), k1 = ray_runs_find(v, off + len - 1);
    int64_t nr = k1 - k0 + 1;
    ray_t* o = vr_like(v, nr, len);
    if (!o || RAY_IS_ERR(o)) return o;
    uint8_t esz = ray_runs_esz(v->type);
    const int64_t* e = ray_runs_ends(v);
    int64_t* oe = (int64_t*)(void*)o->data;
    for (int64_t k = 0; k < nr; k++) oe[k] = (e[k0 + k] < off + len ? e[k0 + k] : off + len) - off;
    memcpy(o->data + (size_t)nr * 8, ray_runs_vals(v) + (size_t)k0 * esz, (size_t)nr * esz);
    o->attrs = (uint8_t)(v->attrs & RAY_ATTR_SORTED);
    vr_seal(o, ray_runs_asc(v) ? 1 : 0);   /* rows in order: a subset of ascending runs ascends */
    return o;
}

typedef struct { int64_t cell; const char* p; size_t l; } vr_sym_ent_t;
static int vr_cmp_sym(const void* a, const void* b) {
    const vr_sym_ent_t* l = (const vr_sym_ent_t*)a;
    const vr_sym_ent_t* r = (const vr_sym_ent_t*)b;
    size_t n = l->l < r->l ? l->l : r->l;
    int c = n ? memcmp(l->p, r->p, n) : 0;
    if (c) return c;
    if (l->l != r->l) return (l->l > r->l) - (l->l < r->l);
    return (l->cell > r->cell) - (l->cell < r->cell);
}

static int vr_cmp_cell(const void* a, const void* b) {
    int64_t x = ((const vr_sym_ent_t*)a)->cell, y = ((const vr_sym_ent_t*)b)->cell;
    return (x > y) - (x < y);
}

/* Each run's code into a Dict of v's distinct run values (sorted; a
 * SYM's by string, cells of v's domain): the dictionary into *dict_out, the
 * code width (1 / 2 / 4) into *cw_out, per run code[k] (a null run the
 * null code).  false when the type holds no Dict or the values would not
 * fit one; an owned error in *err on oom. */
static bool vr_run_codes(ray_t* v, uint32_t* code, ray_t** dict_out, uint8_t* cw_out, ray_t** err) {
    int8_t t = v->type;
    int64_t nr = ray_runs_n(v);
    uint8_t cw = 0;
    *err = NULL;
    if (!ray_vdict_type_ok(t) || nr == 0) return false;
    const uint8_t* vals = ray_runs_vals(v);
    ray_t* dict = NULL;
    if (ray_runs_asc(v)) {                            /* the values already sorted and distinct: codes are run numbers */
        uint8_t esz = ray_runs_esz(t);
        int64_t z = vr_is_null_bits(t, vr_bits(vals, esz, 0)) ? 1 : 0;   /* a null leads */
        int64_t m = nr - z;
        cw = ray_vdict_width(t, m);
        if (!cw) return false;
        dict = t == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, m) : ray_vec_new(t, m);
        if (!dict || RAY_IS_ERR(dict)) { *err = dict ? dict : ray_error("oom", NULL); return false; }
        dict->len = m;
        if (t == RAY_SYM) ray_sym_vec_adopt_domain(dict, v);
        if (m) memcpy(dict->data, vals + (size_t)z * esz, (size_t)m * esz);
        uint32_t nc = ray_vdict_null_code(cw);
        for (int64_t k = 0; k < nr; k++) code[k] = k < z ? nc : (uint32_t)(k - z);
        *dict_out = dict;
        *cw_out = cw;
        return true;
    }
    if (t == RAY_SYM) {
        /* the distinct cells by string, through the vector's domain */
        struct ray_sym_domain_s* dom = ray_sym_vec_domain(v);
        vr_sym_ent_t* e = (vr_sym_ent_t*)ray_alloc_raw((size_t)nr * sizeof(*e));
        if (!e) { *err = ray_error("oom", NULL); return false; }
        int64_t ne = 0;
        bool ok = true;
        for (int64_t k = 0; k < nr; k++) {
            int64_t c = (int64_t)vr_bits(vals, 8, k);
            if (c == 0) continue;                    /* the null: the null code */
            ray_t* str = ray_sym_domain_str(dom, c);
            if (!str) { ok = false; break; }
            e[ne++] = (vr_sym_ent_t){ c, ray_str_ptr(str), ray_str_len(str) };
        }
        if (ok) qsort(e, (size_t)ne, sizeof(*e), vr_cmp_sym);
        int64_t m = 0;
        for (int64_t j = 0; ok && j < ne; j++) if (!j || e[j].cell != e[j - 1].cell) e[m++] = e[j];
        cw = ok ? ray_vdict_width(RAY_SYM, m) : 0;
        if (cw) {
            dict = ray_sym_vec_new(RAY_SYM_W64, m);
            if (dict && !RAY_IS_ERR(dict)) {
                dict->len = m;
                ray_sym_vec_adopt_domain(dict, v);
                for (int64_t j = 0; j < m; j++) ((int64_t*)(void*)dict->data)[j] = e[j].cell;
                /* each run's code: the cells by value, searched */
                for (int64_t j = 0; j < m; j++) e[j].l = (size_t)j;   /* the code, kept with its cell */
                qsort(e, (size_t)m, sizeof(*e), vr_cmp_cell);
                uint32_t nc = ray_vdict_null_code(cw);
                for (int64_t k = 0; k < nr; k++) {
                    int64_t c = (int64_t)vr_bits(vals, 8, k);
                    code[k] = nc;
                    if (c == 0) continue;
                    int64_t lo = 0, hi = m - 1;
                    while (lo <= hi) {
                        int64_t mid = (lo + hi) >> 1;
                        if (e[mid].cell == c) { code[k] = (uint32_t)e[mid].l; break; }
                        if (e[mid].cell < c) lo = mid + 1; else hi = mid - 1;
                    }
                }
            }
        }
        ray_free_raw(e);
        if (dict && RAY_IS_ERR(dict)) { *err = dict; return false; }
        if (!dict) return false;
    } else {
        ray_t* d = ray_vdict_build(t, vals, nr, 65535);   /* the run values: sorted, one code each */
        if (!d) return false;
        if (RAY_IS_ERR(d)) { *err = d; return false; }
        cw = ray_vdict_cw(d);
        for (int64_t k = 0; k < nr; k++) code[k] = ray_vdict_code(d, k);
        dict = d->enc_dict;
        ray_retain(dict);
        ray_release(d);
    }
    *dict_out = dict;
    *cw_out = cw;
    return true;
}

static inline void vr_put_code(ray_t* o, uint8_t cw, int64_t i, uint32_t c) {
    if (cw == 1) o->data[i] = (uint8_t)c;
    else if (cw == 2) ((uint16_t*)(void*)o->data)[i] = (uint16_t)c;
    else ((uint32_t*)(void*)o->data)[i] = c;
}

ray_t* ray_runs_dict(ray_t* v) {
    int64_t nr = ray_runs_n(v), n = v->len;
    uint32_t* code = (uint32_t*)ray_alloc_raw((size_t)(nr ? nr : 1) * 4);
    if (!code) return ray_error("oom", NULL);
    ray_t* dict = NULL;
    ray_t* err = NULL;
    uint8_t cw = 0;
    if (!vr_run_codes(v, code, &dict, &cw, &err) || cw > 2) {
        ray_free_raw(code);
        if (dict) ray_release(dict);
        return err;
    }
    ray_t* o = ray_vdict_new(v->type, cw, dict, n);
    ray_release(dict);
    if (!o || RAY_IS_ERR(o)) { ray_free_raw(code); return o; }
    const int64_t* e = ray_runs_ends(v);
    for (int64_t k = 0; k < nr; k++) {
        int64_t s0 = k ? e[k - 1] : 0;
        if (cw == 1) memset(o->data + s0, (int)code[k], (size_t)(e[k] - s0));
        else { uint16_t* d = (uint16_t*)(void*)o->data; for (int64_t i = s0; i < e[k]; i++) d[i] = (uint16_t)code[k]; }
    }
    ray_free_raw(code);
    o->attrs = (uint8_t)(v->attrs & (RAY_ATTR_HAS_NULLS | RAY_ATTR_SORTED));
    ray_enc_sum_set(o, (int64_t)v->op_b, v->op_b != 0);
    return o;
}

/* The run of row p from a cursor k (rows usually come near the last). */
static inline int64_t vr_seek(const ray_t* v, const int64_t* e, int64_t nr, int64_t k, int64_t p) {
    if (p < e[k] && (k == 0 || p >= e[k - 1])) return k;
    if (k + 1 < nr && p >= e[k] && p < e[k + 1]) return k + 1;
    (void)nr;
    return ray_runs_find(v, p);
}

ray_t* ray_runs_gather_any(ray_t* v, const int64_t* idx, int64_t n) {
    int64_t nr = ray_runs_n(v);
    const int64_t* e = ray_runs_ends(v);
    bool nulls = false;
    for (int64_t i = 0; i < n && !nulls; i++) nulls = idx[i] < 0;
    uint32_t* code = (uint32_t*)ray_alloc_raw((size_t)(nr ? nr : 1) * 4);
    if (!code) return ray_error("oom", NULL);
    ray_t* dict = NULL;
    ray_t* err = NULL;
    uint8_t cw = 0;
    if (vr_run_codes(v, code, &dict, &cw, &err)) {   /* Dict codes over the run values */
        ray_t* o = ray_vdict_new(v->type, cw, dict, n);
        ray_release(dict);
        if (!o || RAY_IS_ERR(o)) { ray_free_raw(code); return o; }
        uint32_t nc = ray_vdict_null_code(cw);
        int64_t k = 0;
        for (int64_t i = 0; i < n; i++) {
            int64_t p = idx[i];
            if (p < 0) { vr_put_code(o, cw, i, nc); continue; }
            k = vr_seek(v, e, nr, k, p);
            vr_put_code(o, cw, i, code[k]);
        }
        ray_free_raw(code);
        o->attrs = (uint8_t)((v->attrs & RAY_ATTR_HAS_NULLS) | (nulls ? RAY_ATTR_HAS_NULLS : 0));
        return o;
    }
    ray_free_raw(code);
    if (err) return err;
    /* the rows plain, a null position the type's null */
    uint8_t esz = ray_runs_esz(v->type);
    const uint8_t* vals = ray_runs_vals(v);
    ray_t* d = vr_plain_new(v, n);
    if (!d || RAY_IS_ERR(d)) return d;
    uint64_t nb = vr_null_bits(v->type);
    int64_t k = 0;
    for (int64_t i = 0; i < n; i++) {
        int64_t p = idx[i];
        if (p < 0) { memcpy(d->data + (size_t)i * esz, &nb, esz); continue; }
        k = vr_seek(v, e, nr, k, p);
        memcpy(d->data + (size_t)i * esz, vals + (size_t)k * esz, esz);
    }
    d->attrs |= (uint8_t)((v->attrs & RAY_ATTR_HAS_NULLS) | (nulls ? RAY_ATTR_HAS_NULLS : 0));
    return d;
}

ray_t* ray_runs_gather(ray_t* v, const int64_t* idx, int64_t n) {
    int8_t t = v->type;
    uint8_t esz = ray_runs_esz(t);
    const int64_t* e = ray_runs_ends(v);
    const uint8_t* vals = ray_runs_vals(v);
    int64_t nr = ray_runs_n(v);
    bool asc = true;
    for (int64_t i = 1; i < n && asc; i++) asc = idx[i] >= idx[i - 1];
    if (!asc) return ray_runs_gather_any(v, idx, n);   /* scattered: Dict codes over the run values */
    if (n == 0) return vr_like(v, 0, 0);
    /* ascending: for each source run touched, the rows of idx inside it
     * found by a search over idx (a run per source run, at most nr) */
    int64_t k = ray_runs_find(v, idx[0]), cap = nr - k;
    if (cap > n) cap = n;
    ray_t* o = vr_like(v, cap, n);
    if (!o || RAY_IS_ERR(o)) return o;
    int64_t* oe = (int64_t*)(void*)o->data;
    uint8_t* ov = o->data + (size_t)cap * 8;
    int64_t r = 0, i = 0;
    while (i < n) {
        /* rows [i, j) of idx lie in run k: the first j with idx[j] >= e[k] */
        int64_t lo = i, hi = n, ek = e[k];
        if (idx[n - 1] < ek) lo = n;
        else {
            int64_t step = 1;                        /* galloping: runs are usually short in idx */
            while (lo + step < n && idx[lo + step] < ek) { lo += step; step <<= 1; }
            hi = lo + step < n ? lo + step : n;
            while (lo < hi) { int64_t mid = (lo + hi) >> 1; if (idx[mid] < ek) lo = mid + 1; else hi = mid; }
        }
        int64_t j = lo;
        if (r && memcmp(ov + (size_t)(r - 1) * esz, vals + (size_t)k * esz, esz) == 0) oe[r - 1] = j;
        else { oe[r] = j; memcpy(ov + (size_t)r * esz, vals + (size_t)k * esz, esz); r++; }
        i = j;
        if (i < n) k = (k + 1 < nr && idx[i] < e[k + 1]) ? k + 1 : ray_runs_find(v, idx[i]);
    }
    if (r < cap) {                                   /* fewer runs: the values follow the ends */
        memmove(o->data + (size_t)r * 8, ov, (size_t)r * esz);
        size_t vb = (size_t)r * esz, pad = ((vb + 7) & ~(size_t)7) - vb;
        if (pad) memset(o->data + (size_t)r * 8 + vb, 0, pad);
        o->enc_a = r;
    }
    vr_seal(o, ray_runs_asc(v) ? 1 : 0);   /* rows in order: a subset of ascending runs ascends */
    return o;
}

/* Ascending Packed positions (the verified marker): for each source run
 * touched, the first position past its end found by galloping over the
 * lanes, so the cost follows the runs touched, not the rows. */
static ray_t* vr_gather_sorted_packed(ray_t* v, ray_t* pos) {
    int64_t n = pos->len, nr = ray_runs_n(v);
    uint8_t esz = ray_runs_esz(v->type);
    const int64_t* e = ray_runs_ends(v);
    const uint8_t* vals = ray_runs_vals(v);
    #define VR_PAT(i) ray_packed_at(pos, (i))
    int64_t k = ray_runs_find(v, VR_PAT(0)), cap = nr - k;
    if (cap > n) cap = n;
    ray_t* o = vr_like(v, cap, n);
    if (!o || RAY_IS_ERR(o)) return o;
    int64_t* oe = (int64_t*)(void*)o->data;
    uint8_t* ov = o->data + (size_t)cap * 8;
    int64_t r = 0, i = 0, plast = VR_PAT(n - 1);
    while (i < n) {
        int64_t lo = i, hi, ek = e[k];
        if (plast < ek) lo = n;
        else {
            int64_t step = 1;
            while (lo + step < n && VR_PAT(lo + step) < ek) { lo += step; step <<= 1; }
            hi = lo + step < n ? lo + step : n;
            while (lo < hi) { int64_t mid = (lo + hi) >> 1; if (VR_PAT(mid) < ek) lo = mid + 1; else hi = mid; }
        }
        if (r && memcmp(ov + (size_t)(r - 1) * esz, vals + (size_t)k * esz, esz) == 0) oe[r - 1] = lo;
        else { oe[r] = lo; memcpy(ov + (size_t)r * esz, vals + (size_t)k * esz, esz); r++; }
        i = lo;
        if (i < n) { int64_t p = VR_PAT(i); k = (k + 1 < nr && p < e[k + 1]) ? k + 1 : ray_runs_find(v, p); }
    }
    #undef VR_PAT
    if (r < cap) {
        memmove(o->data + (size_t)r * 8, ov, (size_t)r * esz);
        size_t vb = (size_t)r * esz, pad = ((vb + 7) & ~(size_t)7) - vb;
        if (pad) memset(o->data + (size_t)r * 8 + vb, 0, pad);
        o->enc_a = r;
    }
    vr_seal(o, ray_runs_asc(v) ? 1 : 0);   /* rows in order: a subset of ascending runs ascends */
    return o;
}

ray_t* ray_runs_gather_pos(ray_t* v, ray_t* pos) {
    int64_t n = pos->len, nr = ray_runs_n(v);
    if (n == 0) return vr_like(v, 0, 0);
    if (ray_is_range(pos) && ray_range_step(pos) == 1)   /* one window */
        return ray_runs_slice(v, ray_range_start(pos), n);
    if (!ray_is_fill(pos)) return ray_runs_gather(v, (const int64_t*)ray_data(pos), n);
    if (ray_is_packed(pos) && (pos->attrs & RAY_ATTR_SORTED) && !(pos->attrs & RAY_ATTR_HAS_NULLS))
        return vr_gather_sorted_packed(v, pos);
    /* positions generated a chunk at a time, one pass with a run cursor;
     * a position below the last sends the rest to the any-order gather */
    uint8_t esz = ray_runs_esz(v->type);
    const int64_t* e = ray_runs_ends(v);
    const uint8_t* vals = ray_runs_vals(v);
    int64_t buf[1024];
    ray_fill_rows(pos, 0, 1, buf);
    int64_t k = ray_runs_find(v, buf[0]), cap = nr - k;
    if (cap > n) cap = n;
    ray_t* o = vr_like(v, cap, n);
    if (!o || RAY_IS_ERR(o)) return o;
    int64_t* oe = (int64_t*)(void*)o->data;
    uint8_t* ov = o->data + (size_t)cap * 8;
    int64_t r = 1, last = buf[0], ek = e[k];
    memcpy(ov, vals + (size_t)k * esz, esz);
    for (int64_t s0 = 0; s0 < n; s0 += 1024) {
        int64_t m = n - s0 < 1024 ? n - s0 : 1024;
        ray_fill_rows(pos, s0, m, buf);
        for (int64_t i = 0; i < m; i++) {
            int64_t p = buf[i];
            if (RAY_LIKELY(p < ek && p >= last)) { last = p; continue; }
            if (p < last) {                          /* not ascending: the any-order gather */
                ray_release(o);
                ray_t* pd = ray_fill_decode(pos);
                if (!pd || RAY_IS_ERR(pd)) return pd ? pd : ray_error("oom", NULL);
                ray_t* g = ray_runs_gather_any(v, (const int64_t*)ray_data(pd), n);
                ray_release(pd);
                return g;
            }
            last = p;
            k = (k + 1 < nr && p < e[k + 1]) ? k + 1 : ray_runs_find(v, p);
            ek = e[k];
            if (memcmp(ov + (size_t)(r - 1) * esz, vals + (size_t)k * esz, esz) == 0) continue;
            oe[r - 1] = s0 + i;
            memcpy(ov + (size_t)r * esz, vals + (size_t)k * esz, esz);
            r++;
        }
    }
    oe[r - 1] = n;
    if (r < cap) {
        memmove(o->data + (size_t)r * 8, ov, (size_t)r * esz);
        size_t vb = (size_t)r * esz, pad = ((vb + 7) & ~(size_t)7) - vb;
        if (pad) memset(o->data + (size_t)r * 8 + vb, 0, pad);
        o->enc_a = r;
    }
    vr_seal(o, ray_runs_asc(v) ? 1 : 0);   /* rows in order: a subset of ascending runs ascends */
    return o;
}

ray_t* ray_runs_pin(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (d) return d;
    ray_t* m = ray_runs_decode(v);
    if (!m || RAY_IS_ERR(m)) return m ? m : ray_error("oom", NULL);
    return ray_side_pin(v, m);
}

void* ray_runs_data(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (RAY_LIKELY(d != NULL)) return (void*)d->data;
    if (v->len == 0) return (void*)v->data;
    d = ray_runs_pin(v);
    if (RAY_IS_ERR(d)) { ray_error_free(d); return NULL; }
    return (void*)d->data;
}

ray_t* ray_runs_cow(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    ray_t* c;
    if (d) c = ray_alloc_copy(d);
    else { ray_enc_decode_note(v->enc); c = ray_runs_decode(v); }
    if (!c || RAY_IS_ERR(c)) return c ? c : ray_error("oom", NULL);
    ray_release(v);
    return c;
}

void ray_runs_check_pin(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (!d || RAY_IS_ERR(d)) return;
    uint8_t esz = ray_runs_esz(v->type);
    uint8_t buf[RAY_MORSEL_ELEMS * 8];
    for (int64_t s = 0; s < v->len; s += RAY_MORSEL_ELEMS) {
        int64_t m = v->len - s < RAY_MORSEL_ELEMS ? v->len - s : RAY_MORSEL_ELEMS;
        ray_runs_fill(v, s, m, buf);
        if (d->len != v->len || memcmp(buf, (const char*)d->data + s * esz, (size_t)m * esz) != 0) {
            fprintf(stderr, "ray_runs_check_pin: a runs %s vector's pinned decode was written "
                            "(a writer skipped ray_cow)\n", ray_type_name(v->type));
            abort();
        }
    }
}

/* ---- Reductions ---- */

ray_t* ray_runs_reduce(uint16_t op, ray_t* v) {
    int64_t n = v->len, nr = ray_runs_n(v);
    int8_t t = v->type;
    if (n == 0) return NULL;
    if (op == OP_FIRST || op == OP_LAST) return ray_runs_atom(v, op == OP_FIRST ? 0 : n - 1);
    uint8_t esz = ray_runs_esz(t);
    const uint8_t* vals = ray_runs_vals(v);
    if (op == OP_MIN || op == OP_MAX) {
        /* the plain reduction over the run values gives the answer as typed */
        ray_t* p = ray_runs_values(v);
        if (!p || RAY_IS_ERR(p)) return p;
        ray_t* r = op == OP_MIN ? ray_min_fn(p) : ray_max_fn(p);
        ray_release(p);
        return r;
    }
    if (op != OP_SUM && op != OP_AVG) return NULL;
    if (!vr_int_type(t) || t == RAY_U8) return NULL;  /* floats: decoded in row order (the plain sum's association) */
    if (op == OP_SUM && (t == RAY_DATE || t == RAY_TIMESTAMP)) return NULL;
    { int64_t es; if (ray_enc_sum(v, &es)) { ray_t* r = ray_enc_sum_reduce(op, v, es); if (r) return r; } }
    const int64_t* e = ray_runs_ends(v);
    i128 s = 0;
    int64_t nn = 0;
    for (int64_t k = 0; k < nr; k++) {
        uint64_t b = vr_bits(vals, esz, k);
        if (vr_is_null_bits(t, b)) continue;
        int64_t c = e[k] - (k ? e[k - 1] : 0);
        s += (i128)vr_ival(t, b) * c;
        nn += c;
    }
    if (op == OP_SUM) {
        int64_t w = (int64_t)(uint64_t)(unsigned __int128)s;
        return t == RAY_TIME ? ray_time(w) : ray_i64(w);
    }
    if (nn == 0) return ray_typed_null(-RAY_F64);
    unsigned __int128 u = (unsigned __int128)s;
    return ray_f64(ray_i128_to_f64((int64_t)(uint64_t)(u >> 64), (uint64_t)u) / (double)nn);
}

/* ---- Per-run answers ---- */

/* Rows [s, e) of a zeroed Bits payload set. */
static void vr_set_bits(uint64_t* w, int64_t s, int64_t e) {
    if (s >= e) return;
    int64_t ws = s >> 6, we = (e - 1) >> 6;
    uint64_t ms = ~(uint64_t)0 << (s & 63), me = ~(uint64_t)0 >> (63 - ((e - 1) & 63));
    if (ws == we) { w[ws] |= ms & me; return; }
    w[ws] |= ms;
    for (int64_t i = ws + 1; i < we; i++) w[i] = ~(uint64_t)0;
    w[we] |= me;
}

ray_t* ray_runs_map_bool(ray_t* v, ray_runs_apply_fn apply, void* ctx, bool bits) {
    int64_t nr = ray_runs_n(v), n = v->len;
    ray_t* p = ray_runs_values(v);
    if (!p || RAY_IS_ERR(p)) { if (p) ray_error_free(p); return NULL; }
    ray_t* r = apply(ctx, p);
    ray_release(p);
    if (!r) return NULL;
    if (RAY_IS_ERR(r)) { ray_error_free(r); ray_error_clear(); return NULL; }
    ray_t* out = NULL;
    if (r->type != RAY_BOOL || r->len != nr) goto done;
    {
        const int64_t* e = ray_runs_ends(v);
        if (bits) {
            out = ray_bits_new(n);
            if (!out || RAY_IS_ERR(out)) { if (out) ray_error_free(out); out = NULL; goto done; }
            uint64_t* w = (uint64_t*)(void*)out->data;
            for (int64_t k = 0; k < nr; k++)
                if (ray_bool_at(r, k)) vr_set_bits(w, k ? e[k - 1] : 0, e[k]);
            ray_bits_finish(out);
        } else {
            out = ray_vec_new(RAY_BOOL, n);
            if (!out || RAY_IS_ERR(out)) { if (out) ray_error_free(out); out = NULL; goto done; }
            out->len = n;
            for (int64_t k = 0; k < nr; k++) {
                int64_t s = k ? e[k - 1] : 0;
                memset(out->data + s, ray_bool_at(r, k) ? 1 : 0, (size_t)(e[k] - s));
            }
        }
    }
done:
    ray_release(r);
    return out;
}

ray_t* ray_runs_map(ray_t* v, ray_runs_apply_fn apply, void* ctx) {
    int64_t nr = ray_runs_n(v), n = v->len;
    ray_t* p = ray_runs_values(v);
    if (!p || RAY_IS_ERR(p)) { if (p) ray_error_free(p); return NULL; }
    ray_t* r = apply(ctx, p);
    ray_release(p);
    if (!r) return NULL;
    if (RAY_IS_ERR(r)) { ray_error_free(r); ray_error_clear(); return NULL; }
    ray_t* out = NULL;
    int8_t rt = r->type;
    if (r->len != nr || !ray_runs_type_ok(rt) || (r->enc & RAY_VENC_NONRESIDENT) ||
        (rt == RAY_SYM && ray_sym_w(r) != RAY_SYM_W64)) goto done;
    {
        out = ray_runs_new(rt, nr, n);
        if (!out || RAY_IS_ERR(out)) { if (out) ray_error_free(out); out = NULL; goto done; }
        if (rt == RAY_SYM) {
            struct ray_sym_domain_s* dom = ray_sym_vec_domain(r);
            out->sym_domain = dom;
            if (dom != ray_sym_runtime_domain()) ray_sym_domain_retain(dom);
        }
        memcpy(out->data, ray_runs_ends(v), (size_t)nr * 8);
        memcpy(out->data + (size_t)nr * 8, r->data, (size_t)nr * ray_runs_esz(rt));
        ray_runs_seal(out);
    }
done:
    ray_release(r);
    return out;
}

/* ---- Distinct, group, sorts ---- */

ray_t* ray_runs_distinct(ray_t* v) {
    int8_t t = v->type;
    if ((t == RAY_F64 || t == RAY_F32) && (v->attrs & RAY_ATTR_HAS_NULLS)) return NULL;
    ray_t* p = ray_runs_values(v);
    if (!p || RAY_IS_ERR(p)) return p;
    if (ray_runs_asc(v)) return p;                   /* each value once, ascending (SYM: first occurrence too) */
    ray_t* r = ray_distinct_fn(p);
    ray_release(p);
    return r;
}

ray_t* ray_runs_group(ray_t* v) {
    int64_t nr = ray_runs_n(v), n = v->len;
    if (n == 0) return NULL;
    if (v->type == RAY_F32 || v->type == RAY_F64) return NULL;   /* float keys: the plain kernel's equality */
    uint8_t esz = ray_runs_esz(v->type);
    const uint8_t* vals = ray_runs_vals(v);
    const int64_t* e = ray_runs_ends(v);
    /* each run's group, groups in first-occurrence order: a map over the
     * run values (equal values in several runs are one group) */
    uint64_t cap = 16;
    while (cap < (uint64_t)nr * 2) cap <<= 1;
    int64_t* slot = (int64_t*)ray_alloc_raw(cap * 8);
    int64_t* gid = (int64_t*)ray_alloc_raw((size_t)nr * 8);
    int64_t* first = (int64_t*)ray_alloc_raw((size_t)nr * 8);   /* group -> its first run */
    int64_t* cnt = (int64_t*)ray_calloc_raw((size_t)nr * 8);     /* group -> rows */
    if (!slot || !gid || !first || !cnt) {
        ray_free_raw(slot); ray_free_raw(gid); ray_free_raw(first); ray_free_raw(cnt);
        return ray_error("oom", NULL);
    }
    for (uint64_t i = 0; i < cap; i++) slot[i] = -1;
    int64_t ng = 0;
    for (int64_t k = 0; k < nr; k++) {
        uint64_t b = vr_bits(vals, esz, k), h = (b * 0x9E3779B97F4A7C15ull) >> 17;
        for (;;) {
            h &= cap - 1;
            int64_t g = slot[h];
            if (g < 0) { slot[h] = ng; first[ng] = k; gid[k] = ng++; break; }
            if (vr_bits(vals, esz, first[g]) == b) { gid[k] = g; break; }
            h++;
        }
        cnt[gid[k]] += e[k] - (k ? e[k - 1] : 0);
    }
    ray_free_raw(slot);
    ray_t* keys = vr_like(v, 0, 0);
    ray_t* kp = vr_plain_new(v, ng);
    ray_release(keys);
    ray_t* vals_l = ray_list_new(ng);
    ray_t** rows = (ray_t**)ray_calloc_raw((size_t)(ng ? ng : 1) * sizeof(ray_t*));
    int64_t* at = (int64_t*)ray_calloc_raw((size_t)(ng ? ng : 1) * 8);
    bool ok = kp && !RAY_IS_ERR(kp) && vals_l && !RAY_IS_ERR(vals_l) && rows && at;
    for (int64_t g = 0; ok && g < ng; g++) {
        memcpy(kp->data + (size_t)g * esz, vals + (size_t)first[g] * esz, esz);
        int64_t k0 = first[g], s0 = k0 ? e[k0 - 1] : 0;
        if (cnt[g] == e[k0] - s0 && cnt[g] > 1) rows[g] = ray_range_try(RAY_I64, s0, 1, cnt[g]);   /* one run: a range */
        if (!rows[g]) {
            rows[g] = ray_vec_new(RAY_I64, cnt[g]);
            if (!rows[g] || RAY_IS_ERR(rows[g])) { rows[g] = NULL; ok = false; break; }
            rows[g]->len = cnt[g];
        }
    }
    for (int64_t k = 0; ok && k < nr; k++) {          /* the rows of groups over several runs */
        ray_t* r = rows[gid[k]];
        if (ray_is_range(r)) continue;
        int64_t* d = (int64_t*)(void*)r->data;
        for (int64_t i = k ? e[k - 1] : 0; i < e[k]; i++) d[at[gid[k]]++] = i;
    }
    for (int64_t g = 0; ok && g < ng; g++) vals_l = ray_list_append_take(vals_l, rows[g]);
    for (int64_t g = 0; g < ng && rows; g++) if (rows[g]) ray_release(rows[g]);
    ray_free_raw(rows); ray_free_raw(at); ray_free_raw(gid); ray_free_raw(first); ray_free_raw(cnt);
    if (!ok || !vals_l || RAY_IS_ERR(vals_l)) {
        if (kp && !RAY_IS_ERR(kp)) ray_release(kp);
        if (vals_l && !RAY_IS_ERR(vals_l)) ray_release(vals_l);
        return ray_error("oom", NULL);
    }
    kp->attrs |= v->attrs & RAY_ATTR_HAS_NULLS;
    return ray_dict_new(kp, vals_l);
}

ray_t* ray_runs_sort_idx(ray_t* v, bool desc) {
    if (!ray_runs_asc(v)) return NULL;
    int64_t n = v->len;
    if (!desc) return ray_range_try(RAY_I64, 0, 1, n);
    /* descending: the runs last to first, each run's rows ascending (stable) */
    ray_t* o = ray_vec_new(RAY_I64, n);
    if (!o || RAY_IS_ERR(o)) return o;
    o->len = n;
    int64_t* d = (int64_t*)(void*)o->data;
    const int64_t* e = ray_runs_ends(v);
    int64_t at = 0;
    for (int64_t k = ray_runs_n(v) - 1; k >= 0; k--)
        for (int64_t i = k ? e[k - 1] : 0; i < e[k]; i++) d[at++] = i;
    return o;
}
