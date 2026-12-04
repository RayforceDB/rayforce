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

/* Packed: an integer vector as narrow unsigned lanes over a base — the
 * lanes readers ask for, the decode ray_data pins, and the in-place
 * consumers.  Layout: vec/packed.h. */

#include "vec/esum.h"
#include "vec/packed.h"
#include "vec/gen.h"
#include "vec/bits.h"
#include "vec/vdict.h"
#include "vec/vec.h"
#include "core/types.h"
#include "mem/heap.h"
#include "ops/ops.h"
#include "ops/idxop.h"     /* ray_i128_to_f64: the integer mean every path uses */
#include "core/pool.h"
#include "lang/format.h"   /* ray_type_name */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef __int128 i128;

/* Element stores through possibly unaligned pointers (a wire buffer, a
 * column file block): the compiler still vectorizes them. */
typedef int16_t pk_u16_t __attribute__((aligned(1), may_alias));
typedef int32_t pk_u32_t __attribute__((aligned(1), may_alias));
typedef int64_t pk_u64_t __attribute__((aligned(1), may_alias));

/* ---- Types ---- */

bool ray_packed_type_ok(int8_t t) {
    return t == RAY_I16 || t == RAY_I32 || t == RAY_I64 ||
           t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP;
}

/* The type's non-null values: [lo, hi]. */
static void pk_bounds(int8_t t, int64_t* lo, int64_t* hi) {
    switch (ray_elem_size(t)) {
    case 2:  *lo = INT16_MIN + 1;  *hi = INT16_MAX; break;
    case 4:  *lo = INT32_MIN + 1;  *hi = INT32_MAX; break;
    default: *lo = INT64_MIN + 1;  *hi = INT64_MAX; break;
    }
}

static bool pk_int_type(int8_t t) {
    return t == RAY_U8 || t == RAY_I16 || t == RAY_I32 || t == RAY_I64;
}

static uint8_t lw_code(uint8_t lw) { return lw == 1 ? 0 : lw == 2 ? 1 : 2; }

uint8_t ray_packed_width(int8_t type, int64_t lo, int64_t hi) {
    if (!ray_packed_type_ok(type)) return 0;
    if (hi < lo) hi = lo;
    uint64_t span = (uint64_t)hi - (uint64_t)lo;       /* hi >= lo: exact */
    uint8_t esz = ray_elem_size(type);
    for (uint8_t lw = 1; lw <= 4; lw = (uint8_t)(lw * 2)) {
        if (lw >= esz) return 0;
        if (span <= (uint64_t)ray_packed_null_lane(lw) - 1u) return lw;
    }
    return 0;
}

/* ---- Construction ---- */

ray_t* ray_packed_new(int8_t type, uint8_t lw, int64_t base, int64_t n) {
    if (n < 0 || (uint64_t)n > SIZE_MAX / 4) return ray_error("oom", NULL);
    ray_t* v = ray_alloc((size_t)n * lw);
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
    ray_hdr_clear_ext(v);
    v->type  = type;
    v->attrs = 0;
    v->enc   = (uint8_t)(RAY_VENC_PACKED | lw_code(lw));
    v->len   = n;
    v->enc_b = base;
    v->stat_lo = v->stat_hi = base;
    return v;
}

void ray_packed_set_stats(ray_t* v, int64_t lo, int64_t hi, bool nulls) {
    v->stat_lo = lo;
    v->stat_hi = hi;
    v->attrs = (uint8_t)((v->attrs & ~RAY_ATTR_HAS_NULLS) | (nulls ? RAY_ATTR_HAS_NULLS : 0));
}

/* A Packed header like v's (type, lane width, base, stats, null hint) for n
 * rows, lanes not written; for a Dict v (vec/vdict.h: its codes are lanes)
 * a Dict over v's dictionary. */
static ray_t* pk_like(ray_t* v, int64_t n) {
    if (ray_is_vdict(v)) return ray_vdict_like(v, n);
    ray_t* o = ray_packed_new(v->type, ray_packed_lw(v), ray_packed_base(v), n);
    if (!o || RAY_IS_ERR(o)) return o;
    ray_packed_set_stats(o, v->stat_lo, v->stat_hi, (v->attrs & RAY_ATTR_HAS_NULLS) != 0);
    return o;
}

/* ---- Producers ---- */

#define PK_NARROW(L) do {                                                       \
        L* d = (L*)dst;                                                         \
        for (int64_t i = 0; i < n; i++) d[i] = (L)((uint64_t)src[i] - (uint64_t)base); \
    } while (0)

void ray_packed_narrow(void* dst, uint8_t lw, const int64_t* src, int64_t n, int64_t base) {
    switch (lw) {
    case 1:  PK_NARROW(uint8_t);  break;
    case 2:  PK_NARROW(uint16_t); break;
    case 4:  PK_NARROW(uint32_t); break;
    default: if (n) memcpy(dst, src, (size_t)n * 8); break;
    }
}
#undef PK_NARROW

ray_t* ray_packed_from_i64(int8_t type, const int64_t* src, int64_t n, int64_t lo, int64_t hi) {
    uint8_t lw = n > 0 ? ray_packed_width(type, lo, hi) : 0;
    if (!lw) return NULL;
    ray_t* o = ray_packed_new(type, lw, lo, n);
    if (!o || RAY_IS_ERR(o)) return o;
    ray_packed_narrow(o->data, lw, src, n, lo);
    ray_packed_set_stats(o, lo, hi, false);
    return o;
}

ray_t* ray_packed_positions(int64_t n, int64_t len) {
    uint8_t lw = len > 0 ? ray_packed_width(RAY_I64, 0, len - 1) : 0;
    if (!lw) return NULL;
    ray_t* o = ray_packed_new(RAY_I64, lw, 0, n);
    if (o && !RAY_IS_ERR(o)) ray_packed_set_stats(o, 0, len - 1, false);
    return o;
}

/* ---- Rows ---- */

#define PK_FILL(L, T, NV) do {                                                  \
        const L* s = (const L*)(const void*)v->data + start;                    \
        T* o = (T*)out;                                                         \
        const L nl = (L)~(L)0;                                                  \
        for (int64_t i = 0; i < n; i++) {                                       \
            L x = s[i];                                                         \
            o[i] = x == nl ? (T)(NV) : (T)(b + (uint64_t)x);                    \
        }                                                                       \
    } while (0)

void ray_packed_fill(ray_t* v, int64_t start, int64_t n, void* out) {
    if (n <= 0) return;
    const uint64_t b = (uint64_t)ray_packed_base(v);
    uint8_t esz = ray_elem_size(v->type);
    switch ((v->enc & 3u) * 4 + (esz == 2 ? 0 : esz == 4 ? 1 : 2)) {
    case 0:  PK_FILL(uint8_t,  pk_u16_t, NULL_I16); return;
    case 1:  PK_FILL(uint8_t,  pk_u32_t, NULL_I32); return;
    case 2:  PK_FILL(uint8_t,  pk_u64_t, NULL_I64); return;
    case 5:  PK_FILL(uint16_t, pk_u32_t, NULL_I32); return;
    case 6:  PK_FILL(uint16_t, pk_u64_t, NULL_I64); return;
    case 10: PK_FILL(uint32_t, pk_u64_t, NULL_I64); return;
    default: return;                                  /* lanes are narrower than the type */
    }
}
#undef PK_FILL

/* An atom of `type` holding the integer x. */
static ray_t* pk_int_atom(int8_t t, int64_t x) {
    switch (t) {
    case RAY_I16:       return ray_i16((int16_t)x);
    case RAY_I32:       return ray_i32((int32_t)x);
    case RAY_DATE:      return ray_date((int32_t)x);
    case RAY_TIME:      return ray_time(x);
    case RAY_TIMESTAMP: return ray_timestamp(x);
    default:            return ray_i64(x);
    }
}

ray_t* ray_packed_atom(ray_t* v, int64_t i) {
    if (ray_packed_is_null(v, i)) return ray_typed_null(-v->type);
    return pk_int_atom(v->type, ray_packed_at(v, i));
}

ray_t* ray_packed_decode(ray_t* v) {
    int64_t n = v->len;
    ray_t* d = ray_vec_new(v->type, n);
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
    d->len = n;
    ray_packed_fill(v, 0, n, d->data);
    d->attrs |= v->attrs & (RAY_ATTR_HAS_NULLS | RAY_ATTR_SORTED);
    return d;
}

/* The pool's share of ray_packed_decode_par: rows [start, end) widened. */
typedef struct { ray_t* v; ray_t* d; } pk_dec_ctx_t;
static void pk_dec_task(void* vc, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    pk_dec_ctx_t* c = (pk_dec_ctx_t*)vc;
    uint8_t esz = ray_elem_size(c->v->type);
    ray_packed_fill(c->v, start, end - start, (char*)c->d->data + (size_t)start * esz);
}

ray_t* ray_packed_decode_par(ray_t* v) {
    ray_t* pin = ray_side_decoded(v);                /* already decoded: share it */
    if (pin && !RAY_IS_ERR(pin)) { ray_retain(pin); return pin; }
    ray_pool_t* pool = ray_pool_get();
    if (!ray_pool_par_dispatch_ok(pool, v->len, RAY_PARALLEL_THRESHOLD)) return ray_packed_decode(v);
    ray_t* d = ray_vec_new(v->type, v->len);
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
    d->len = v->len;
    pk_dec_ctx_t c = { v, d };
    ray_pool_dispatch(pool, pk_dec_task, &c, v->len);
    d->attrs |= v->attrs & (RAY_ATTR_HAS_NULLS | RAY_ATTR_SORTED);
    return d;
}

ray_t* ray_packed_pin(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (d) return d;
    ray_t* m = ray_packed_decode(v);
    if (!m || RAY_IS_ERR(m)) return m ? m : ray_error("oom", NULL);
    return ray_side_pin(v, m);                       /* takes m's reference */
}

void* ray_packed_data(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (RAY_LIKELY(d != NULL)) return (void*)d->data;
    if (v->len == 0) return (void*)v->data;          /* nothing to decode */
    d = ray_packed_pin(v);
    if (RAY_IS_ERR(d)) { ray_error_free(d); return NULL; }   /* the message stays in ray_error_msg */
    return (void*)d->data;
}

ray_t* ray_packed_cow(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    ray_t* c;
    if (d) c = ray_alloc_copy(d);
    else {
        ray_enc_decode_note(v->enc);                 /* a write decodes too */
        c = ray_packed_decode(v);
    }
    if (!c || RAY_IS_ERR(c)) return c ? c : ray_error("oom", NULL);
    ray_release(v);
    return c;
}

void ray_packed_check_pin(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (!d || RAY_IS_ERR(d)) return;
    uint8_t esz = ray_elem_size(v->type);
    uint8_t buf[RAY_MORSEL_ELEMS * 8];
    for (int64_t s = 0; s < v->len; s += RAY_MORSEL_ELEMS) {
        int64_t m = v->len - s < RAY_MORSEL_ELEMS ? v->len - s : RAY_MORSEL_ELEMS;
        ray_packed_fill(v, s, m, buf);
        if (d->len != v->len || memcmp(buf, (const char*)d->data + s * esz, (size_t)m * esz) != 0) {
            fprintf(stderr, "ray_packed_check_pin: a packed %s vector's pinned decode was written "
                            "(a writer skipped ray_cow)\n", ray_type_name(v->type));
            abort();
        }
    }
}

/* ---- Encode (.sys.encode) ---- */

ray_t* ray_packed_encode(ray_t* x) {
    if (!ray_packed_type_ok(x->type)) return NULL;
    int64_t n = x->len;
    if (ray_is_packed(x)) return ray_packed_slice(x, 0, n);   /* a copy, as for any input */
    ray_t* tmp = NULL;
    if (ray_is_gen(x)) {                             /* a Range / Const: its rows, once */
        tmp = ray_gen_decode(x);
        if (RAY_IS_ERR(tmp)) return tmp;
    }
    ray_t* p = tmp ? tmp : x;
    const void* d = ray_data(p);
    if (!d && n) { if (tmp) ray_release(tmp); return ray_error("oom", NULL); }
    uint8_t esz = ray_elem_size(x->type);
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    bool nulls = false;
    #define PK_ROW(i) (esz == 2 ? (int64_t)((const int16_t*)d)[i] : esz == 4 ? (int64_t)((const int32_t*)d)[i] : ((const int64_t*)d)[i])
    int64_t nullv = esz == 2 ? NULL_I16 : esz == 4 ? NULL_I32 : NULL_I64;
    for (int64_t i = 0; i < n; i++) {
        int64_t r = PK_ROW(i);
        if (r == nullv) { nulls = true; continue; }
        if (r < lo) lo = r;
        if (r > hi) hi = r;
    }
    if (lo > hi) lo = hi = 0;                        /* no non-null row */
    uint8_t lw = ray_packed_width(x->type, lo, hi);
    ray_t* o = lw ? ray_packed_new(x->type, lw, lo, n) : NULL;
    if (o && !RAY_IS_ERR(o)) {
        uint32_t nl = ray_packed_null_lane(lw);
        for (int64_t i = 0; i < n; i++) {
            int64_t r = PK_ROW(i);
            uint32_t lane = r == nullv ? nl : (uint32_t)((uint64_t)r - (uint64_t)lo);
            switch (lw) {
            case 1:  ((uint8_t*)o->data)[i]  = (uint8_t)lane; break;
            case 2:  ((uint16_t*)o->data)[i] = (uint16_t)lane; break;
            default: ((uint32_t*)o->data)[i] = lane; break;
            }
        }
        ray_packed_set_stats(o, lo, hi, nulls);
    }
    #undef PK_ROW
    if (tmp) ray_release(tmp);
    return o;
}

/* ---- Shape ops ---- */

ray_t* ray_packed_slice(ray_t* v, int64_t off, int64_t len) {
    ray_t* o = pk_like(v, len);
    if (!o || RAY_IS_ERR(o)) return o;
    uint8_t lw = ray_packed_lw(v);
    if (len) memcpy(o->data, v->data + (size_t)off * lw, (size_t)len * lw);
    return o;
}

#define PK_REV(L) do {                                                          \
        const L* s = (const L*)(const void*)v->data; L* d = (L*)(void*)o->data; \
        for (int64_t i = 0; i < n; i++) d[i] = s[n - 1 - i];                    \
    } while (0)

ray_t* ray_packed_reverse(ray_t* v) {
    int64_t n = v->len;
    ray_t* o = pk_like(v, n);
    if (!o || RAY_IS_ERR(o)) return o;
    switch (ray_packed_lw(v)) {
    case 1:  PK_REV(uint8_t);  break;
    case 2:  PK_REV(uint16_t); break;
    default: PK_REV(uint32_t); break;
    }
    return o;
}
#undef PK_REV

ray_t* ray_packed_take(ray_t* v, int64_t n) {
    int64_t len = v->len, abs_n = n < 0 ? -n : n;
    if (abs_n <= len) return ray_packed_slice(v, n >= 0 ? 0 : len - abs_n, abs_n);
    if (len == 0) return NULL;                       /* nothing to tile: the caller's rule */
    ray_t* o = pk_like(v, abs_n);
    if (!o || RAY_IS_ERR(o)) return o;
    uint8_t lw = ray_packed_lw(v);
    int64_t first = n >= 0 ? 0 : (len - abs_n % len) % len;   /* the source row of output row 0 */
    for (int64_t i = 0; i < abs_n; ) {
        int64_t si = (first + i) % len, m = len - si;
        if (m > abs_n - i) m = abs_n - i;
        memcpy(o->data + (size_t)i * lw, v->data + (size_t)si * lw, (size_t)m * lw);
        i += m;
    }
    return o;
}

#define PK_GATHER(L) do {                                                       \
        const L* s = (const L*)(const void*)v->data; L* d = (L*)(void*)o->data; \
        if (!checked) { for (int64_t i = 0; i < n; i++) d[i] = s[idx[i]]; }     \
        else {                                                                  \
            const L nl = (L)~(L)0;                                              \
            for (int64_t i = 0; i < n; i++) {                                   \
                int64_t r = idx[i];                                             \
                bool ok = (uint64_t)r < (uint64_t)len;                          \
                d[i] = ok ? s[r] : nl;                                          \
                bad |= !ok;                                                     \
            }                                                                   \
        }                                                                       \
    } while (0)

ray_t* ray_packed_gather(ray_t* v, const int64_t* idx, int64_t n, bool checked) {
    ray_t* o = pk_like(v, n);
    if (!o || RAY_IS_ERR(o)) return o;
    int64_t len = v->len;
    bool bad = false;
    switch (ray_packed_lw(v)) {
    case 1:  PK_GATHER(uint8_t);  break;
    case 2:  PK_GATHER(uint16_t); break;
    default: PK_GATHER(uint32_t); break;
    }
    if (bad) o->attrs |= RAY_ATTR_HAS_NULLS;
    return o;
}
#undef PK_GATHER

/* Lanes of v rebased by `shift` (new lane = lane + shift, the null lane kept)
 * into o's lanes from row `at`. */
static void pk_rebase_into(ray_t* o, int64_t at, ray_t* v, int64_t shift) {
    uint8_t ow = ray_packed_lw(o), vw = ray_packed_lw(v);
    int64_t n = v->len;
    if (ow == vw && shift == 0) { memcpy(o->data + (size_t)at * ow, v->data, (size_t)n * ow); return; }
    uint32_t vnl = ray_packed_null_lane(vw), onl = ray_packed_null_lane(ow);
    for (int64_t i = 0; i < n; i++) {
        uint32_t l = ray_packed_lane(v, i);
        uint32_t r = l == vnl ? onl : (uint32_t)((int64_t)l + shift);
        switch (ow) {
        case 1:  ((uint8_t*)o->data)[at + i]  = (uint8_t)r; break;
        case 2:  ((uint16_t*)o->data)[at + i] = (uint16_t)r; break;
        default: ((uint32_t*)o->data)[at + i] = r; break;
        }
    }
}

ray_t* ray_packed_concat(ray_t* a, ray_t* b) {
    if (a->type != b->type || !ray_is_packed(a) || !ray_is_packed(b)) return NULL;
    int64_t n = a->len + b->len;
    if (n < a->len) return NULL;
    int64_t lo = a->stat_lo < b->stat_lo ? a->stat_lo : b->stat_lo;
    int64_t hi = a->stat_hi > b->stat_hi ? a->stat_hi : b->stat_hi;
    if (a->len == 0) { lo = b->stat_lo; hi = b->stat_hi; }
    else if (b->len == 0) { lo = a->stat_lo; hi = a->stat_hi; }
    uint8_t lw = ray_packed_width(a->type, lo, hi);
    if (!lw) return NULL;
    /* keep a's base when it still works: a's lanes are copied as they are */
    int64_t base = lo;
    if (lw == ray_packed_lw(a) && ray_packed_base(a) <= lo &&
        (uint64_t)hi - (uint64_t)ray_packed_base(a) <= (uint64_t)ray_packed_null_lane(lw) - 1u)
        base = ray_packed_base(a);
    ray_t* o = ray_packed_new(a->type, lw, base, n);
    if (!o || RAY_IS_ERR(o)) return o;
    pk_rebase_into(o, 0, a, ray_packed_base(a) - base);
    pk_rebase_into(o, a->len, b, ray_packed_base(b) - base);
    ray_packed_set_stats(o, lo, hi, ((a->attrs | b->attrs) & RAY_ATTR_HAS_NULLS) != 0);
    return o;
}

ray_t* ray_packed_concat_plain(ray_t* a, ray_t* b) {
    if (a->type != b->type) return NULL;
    bool pa = ray_is_packed(a);
    ray_t* pk = pa ? a : b;
    ray_t* pl = pa ? b : a;
    if (!ray_is_packed(pk) || pl->enc != RAY_VENC_PLAIN || pl->len > pk->len) return NULL;
    int64_t n = a->len + b->len, m = pl->len;
    if (n < a->len) return NULL;
    uint8_t esz = ray_elem_size(pl->type);
    const void* d = (const void*)pl->data;
    int64_t nullv = esz == 2 ? NULL_I16 : esz == 4 ? NULL_I32 : NULL_I64;
    #define PK_PROW(i) (esz == 2 ? (int64_t)((const int16_t*)d)[i] : esz == 4 ? (int64_t)((const int32_t*)d)[i] : ((const int64_t*)d)[i])
    /* the plain side's bounds: it is read here, then written as lanes */
    int64_t lo = pk->len ? pk->stat_lo : INT64_MAX, hi = pk->len ? pk->stat_hi : INT64_MIN;
    bool nulls = (pk->attrs & RAY_ATTR_HAS_NULLS) != 0;
    for (int64_t i = 0; i < m; i++) {
        int64_t r = PK_PROW(i);
        if (r == nullv) { nulls = true; continue; }
        if (r < lo) lo = r;
        if (r > hi) hi = r;
    }
    if (lo > hi) lo = hi = ray_packed_base(pk);
    uint8_t lw = ray_packed_width(pk->type, lo, hi);
    if (!lw) return NULL;
    ray_t* o = ray_packed_new(pk->type, lw, lo, n);
    if (!o || RAY_IS_ERR(o)) return o;
    int64_t at_pk = pa ? 0 : m, at_pl = pa ? pk->len : 0;
    pk_rebase_into(o, at_pk, pk, ray_packed_base(pk) - lo);
    uint32_t nl = ray_packed_null_lane(lw);
    for (int64_t i = 0; i < m; i++) {
        int64_t r = PK_PROW(i);
        uint32_t lane = r == nullv ? nl : (uint32_t)((uint64_t)r - (uint64_t)lo);
        switch (lw) {
        case 1:  ((uint8_t*)o->data)[at_pl + i] = (uint8_t)lane; break;
        case 2:  ((uint16_t*)(void*)o->data)[at_pl + i] = (uint16_t)lane; break;
        default: ((uint32_t*)(void*)o->data)[at_pl + i] = lane; break;
        }
    }
    #undef PK_PROW
    ray_packed_set_stats(o, lo, hi, nulls);
    return o;
}

ray_t* ray_packed_cast(ray_t* v, int8_t type) {
    if (!pk_int_type(v->type) || !pk_int_type(type) || !ray_packed_type_ok(type)) return NULL;
    if (ray_packed_lw(v) >= ray_elem_size(type)) return NULL;
    int64_t lo, hi;
    pk_bounds(type, &lo, &hi);
    if (ray_packed_base(v) < lo || v->stat_hi > hi) return NULL;
    ray_t* o = ray_packed_slice(v, 0, v->len);
    if (o && !RAY_IS_ERR(o)) o->type = type;
    return o;
}

/* ---- Reductions ---- */

/* Sum of the non-null lanes (128-bit) and their count. */
#define PK_SUMS(L) do {                                                         \
        const L* s = (const L*)(const void*)v->data;                            \
        const L nl = (L)~(L)0;                                                  \
        for (int64_t b0 = 0; b0 < n; b0 += 65536) {                             \
            int64_t e = n - b0 < 65536 ? n : b0 + 65536;                        \
            uint64_t sum = 0, nn = 0;                                           \
            for (int64_t i = b0; i < e; i++) { L x = s[i]; sum += x; nn += x == nl; } \
            tot += (unsigned __int128)(sum - nn * (uint64_t)nl);                \
            nulls += (int64_t)nn;                                               \
        }                                                                       \
    } while (0)

static void pk_sum_lanes(ray_t* v, unsigned __int128* sum, int64_t* cnt) {
    int64_t n = v->len, nulls = 0;
    unsigned __int128 tot = 0;
    switch (ray_packed_lw(v)) {
    case 1:  PK_SUMS(uint8_t);  break;
    case 2:  PK_SUMS(uint16_t); break;
    default: PK_SUMS(uint32_t); break;
    }
    *sum = tot;
    *cnt = n - nulls;
}
#undef PK_SUMS

/* min / max lane over the non-null rows: max of lane + 1 wraps the null lane
 * to 0; false when every row is null. */
#define PK_MINMAX(L) do {                                                       \
        const L* s = (const L*)(const void*)v->data;                            \
        L m = is_max ? 0 : (L)~(L)0;                                            \
        if (is_max) {                                                    \
            for (int64_t i = 0; i < n; i++) { L x = (L)(s[i] + 1); m = x > m ? x : m; } \
            if (m == 0) return false;                                       \
            *lane = (uint32_t)(L)(m - 1);                                    \
        } else {                                                           \
            for (int64_t i = 0; i < n; i++) { L x = s[i]; m = x < m ? x : m; } \
            if (m == (L)~(L)0) return false;                               \
            *lane = m;                                                     \
        }                                                                  \
    } while (0)

static bool pk_minmax_lane(ray_t* v, bool is_max, uint32_t* lane) {
    int64_t n = v->len;
    switch (ray_packed_lw(v)) {
    case 1:  PK_MINMAX(uint8_t);  break;
    case 2:  PK_MINMAX(uint16_t); break;
    default: PK_MINMAX(uint32_t); break;
    }
    return true;
}
#undef PK_MINMAX

ray_t* ray_packed_reduce(uint16_t op, ray_t* v) {
    int64_t n = v->len;
    int8_t t = v->type;
    if (op == OP_FIRST || op == OP_LAST) {
        if (n == 0) return NULL;
        return ray_packed_atom(v, op == OP_FIRST ? 0 : n - 1);
    }
    if (n == 0) return NULL;                         /* the reductions' own empty rules */
    if (op == OP_MIN || op == OP_MAX) {
        uint32_t l;
        if (!pk_minmax_lane(v, op == OP_MAX, &l)) return ray_typed_null(-t);
        return pk_int_atom(t, (int64_t)((uint64_t)ray_packed_base(v) + l));
    }
    if (op != OP_SUM && op != OP_AVG) return NULL;
    if (op == OP_SUM && (t == RAY_DATE || t == RAY_TIMESTAMP)) return NULL;   /* sum's type error */
    { int64_t es; if (ray_enc_sum(v, &es)) { ray_t* r = ray_enc_sum_reduce(op, v, es); if (r) return r; } }   /* the header's sum */
    unsigned __int128 sl;
    int64_t cnt;
    pk_sum_lanes(v, &sl, &cnt);
    i128 s = (i128)sl + (i128)ray_packed_base(v) * cnt;   /* |s| < 2^63 * 2^63 */
    if (op == OP_SUM) {
        int64_t w = (int64_t)(uint64_t)(unsigned __int128)s;   /* the wrapped total */
        return t == RAY_TIME ? ray_time(w) : ray_i64(w);
    }
    if (cnt == 0) return ray_typed_null(-RAY_F64);
    unsigned __int128 u = (unsigned __int128)s;
    return ray_f64(ray_i128_to_f64((int64_t)(uint64_t)(u >> 64), (uint64_t)u) / (double)cnt);
}

ray_t* ray_enc_sum_reduce(uint16_t op, ray_t* v, int64_t s) {
    int8_t t = v->type;
    if (op == OP_SUM) {
        if (t == RAY_DATE || t == RAY_TIMESTAMP) return NULL;   /* sum's type error */
        return t == RAY_TIME ? ray_time(s) : ray_i64(s);
    }
    if (op != OP_AVG || v->len <= 0 || (v->attrs & RAY_ATTR_HAS_NULLS)) return NULL;
    return ray_f64(ray_i128_to_f64(s < 0 ? -1 : 0, (uint64_t)s) / (double)v->len);
}

/* ---- Sorts and distinct ---- */

/* Sort key of a lane: ascending puts the null lane first (lane + 1 wraps it
 * to 0), descending last (the complement of that). */
#define PK_KEY(L, x, desc) ((desc) ? (L)~(L)((x) + 1) : (L)((x) + 1))

/* The stable positions of the rows in key order, as elements of type P
 * (o's lanes when o is Packed positions). */
#define PK_IDX_SCATTER(L, P) do {                                               \
        P* d = (P*)(void*)o->data;                                              \
        for (int64_t i = 0; i < n; i++) d[cnt[PK_KEY(L, s[i], desc)]++] = (P)i; \
    } while (0)

/* Counting sort over 1 / 2-byte lanes: the histogram of keys, then either
 * the lanes in key order or the stable positions. */
#define PK_COUNT_SORT(L) do {                                                   \
        const L* s = (const L*)(const void*)v->data;                            \
        size_t nb = (size_t)1 << (8 * sizeof(L));                               \
        int64_t* cnt = (int64_t*)ray_calloc_raw(nb * sizeof(int64_t));          \
        if (!cnt) { ray_release(o); return ray_error("oom", NULL); }            \
        for (int64_t i = 0; i < n; i++) cnt[PK_KEY(L, s[i], desc)]++;           \
        if (!idx) {                                                             \
            L* d = (L*)(void*)o->data;                                          \
            int64_t at = 0;                                                     \
            for (size_t k = 0; k < nb; k++) {                                   \
                L lane = desc ? (L)((L)~(L)k - 1) : (L)(k - 1);                 \
                for (int64_t j = 0; j < cnt[k]; j++) d[at++] = lane;            \
            }                                                                   \
        } else {                                                                \
            int64_t at = 0;                                                     \
            for (size_t k = 0; k < nb; k++) { int64_t c = cnt[k]; cnt[k] = at; at += c; } \
            switch (ray_is_packed(o) ? ray_packed_lw(o) : 8) {                  \
            case 1:  PK_IDX_SCATTER(L, uint8_t);  break;                        \
            case 2:  PK_IDX_SCATTER(L, uint16_t); break;                        \
            case 4:  PK_IDX_SCATTER(L, uint32_t); break;                        \
            default: PK_IDX_SCATTER(L, int64_t);  break;                        \
            }                                                                   \
        }                                                                       \
        ray_free_raw(cnt);                                                      \
    } while (0)

/* Two stable 16-bit radix passes over 4-byte lanes' keys (and positions). */
static ray_t* pk_radix32(ray_t* v, ray_t* o, bool desc, bool idx) {
    int64_t n = v->len;
    const uint32_t* s = (const uint32_t*)(const void*)v->data;
    uint32_t* k0 = (uint32_t*)ray_alloc_raw((size_t)n * 4);
    uint32_t* k1 = (uint32_t*)ray_alloc_raw((size_t)n * 4);
    int64_t*  p0 = idx ? (int64_t*)ray_alloc_raw((size_t)n * 8) : NULL;
    /* the first pass's positions: o's payload when it holds 8-byte
     * positions, a scratch when o is Packed positions */
    int64_t*  p1s = idx && ray_is_packed(o) ? (int64_t*)ray_alloc_raw((size_t)n * 8) : NULL;
    int64_t*  p1 = idx ? (p1s ? p1s : (int64_t*)(void*)o->data) : NULL;
    int64_t*  cnt = (int64_t*)ray_alloc_raw(65536 * sizeof(int64_t));
    if (!k0 || !k1 || !cnt || (idx && (!p0 || !p1))) {
        ray_free_raw(k0); ray_free_raw(k1); ray_free_raw(p0); ray_free_raw(p1s); ray_free_raw(cnt);
        ray_release(o);
        return ray_error("oom", NULL);
    }
    for (int64_t i = 0; i < n; i++) k0[i] = PK_KEY(uint32_t, s[i], desc);
    if (idx) for (int64_t i = 0; i < n; i++) p0[i] = i;
    /* pass 1: low half into k1 / (p0 -> out), pass 2: high half back */
    for (int pass = 0; pass < 2; pass++) {
        uint32_t* ks = pass ? k1 : k0;
        uint32_t* kd = pass ? k0 : k1;
        int64_t* ps = pass ? p1 : p0;
        int64_t* pd = pass ? p0 : p1;
        int sh = pass * 16;
        memset(cnt, 0, 65536 * sizeof(int64_t));
        for (int64_t i = 0; i < n; i++) cnt[(ks[i] >> sh) & 0xFFFF]++;
        int64_t at = 0;
        for (int k = 0; k < 65536; k++) { int64_t c = cnt[k]; cnt[k] = at; at += c; }
        for (int64_t i = 0; i < n; i++) {
            int64_t j = cnt[(ks[i] >> sh) & 0xFFFF]++;
            kd[j] = ks[i];
            if (idx) pd[j] = ps[i];
        }
    }
    if (idx) ray_packed_narrow(o->data, ray_is_packed(o) ? ray_packed_lw(o) : 8, p0, n, 0);   /* the second pass landed in p0 */
    else {
        uint32_t* d = (uint32_t*)(void*)o->data;
        for (int64_t i = 0; i < n; i++)
            d[i] = desc ? (uint32_t)(~k0[i] - 1u) : k0[i] - 1u;
    }
    ray_free_raw(k0); ray_free_raw(k1); ray_free_raw(p0); ray_free_raw(p1s); ray_free_raw(cnt);
    return o;
}

/* Small vectors: (key << 32 | row) sorted, ties in row order. */
static int pk_u64_cmp(const void* a, const void* b) {
    uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return x < y ? -1 : x > y;
}

static ray_t* pk_small_sort(ray_t* v, ray_t* o, bool desc, bool idx) {
    int64_t n = v->len;
    uint64_t* t = (uint64_t*)ray_alloc_raw((size_t)n * 8);
    if (!t) { ray_release(o); return ray_error("oom", NULL); }
    uint8_t lw = ray_packed_lw(v);
    for (int64_t i = 0; i < n; i++) {
        uint32_t x = ray_packed_lane(v, i);
        uint32_t k = lw == 1 ? PK_KEY(uint8_t, x, desc) : lw == 2 ? PK_KEY(uint16_t, x, desc) : PK_KEY(uint32_t, x, desc);
        t[i] = (uint64_t)k << 32 | (uint64_t)i;
    }
    qsort(t, (size_t)n, 8, pk_u64_cmp);
    for (int64_t i = 0; i < n; i++) {
        int64_t r = (int64_t)(uint32_t)t[i];
        if (idx) ray_packed_narrow(o->data + (size_t)i * (ray_is_packed(o) ? ray_packed_lw(o) : 8),
                                   ray_is_packed(o) ? ray_packed_lw(o) : 8, &r, 1, 0);
        else switch (lw) {
            case 1:  ((uint8_t*)o->data)[i]  = ((const uint8_t*)v->data)[r]; break;
            case 2:  ((uint16_t*)o->data)[i] = ((const uint16_t*)(const void*)v->data)[r]; break;
            default: ((uint32_t*)o->data)[i] = ((const uint32_t*)(const void*)v->data)[r]; break;
        }
    }
    ray_free_raw(t);
    return o;
}

/* Below this many rows a comparison sort beats clearing the histogram. */
#define PK_SMALL_SORT 2048

static ray_t* pk_sort(ray_t* v, bool desc, bool idx, bool enc) {
    int64_t n = v->len;
    ray_t* o = idx && enc ? ray_packed_positions(n, n) : NULL;
    if (o && RAY_IS_ERR(o)) return o;
    if (idx && !o) {
        o = ray_vec_new(RAY_I64, n);
        if (!o || RAY_IS_ERR(o)) return o ? o : ray_error("oom", NULL);
        o->len = n;
    } else if (!idx) {
        o = pk_like(v, n);
        if (!o || RAY_IS_ERR(o)) return o;
    }
    if (n == 0) return o;
    uint8_t lw = ray_packed_lw(v);
    if (n < PK_SMALL_SORT && (lw > 1 || n < 64)) return pk_small_sort(v, o, desc, idx);
    switch (lw) {
    case 1:  PK_COUNT_SORT(uint8_t);  return o;
    case 2:  PK_COUNT_SORT(uint16_t); return o;
    default: return pk_radix32(v, o, desc, idx);
    }
}
#undef PK_COUNT_SORT

ray_t* ray_packed_sort(ray_t* v, bool desc)     { return pk_sort(v, desc, false, false); }
ray_t* ray_packed_sort_idx(ray_t* v, bool desc) { return pk_sort(v, desc, true, false); }
ray_t* ray_packed_sort_idx_enc(ray_t* v, bool desc) { return pk_sort(v, desc, true, true); }

#define PK_DISTINCT(L) do {                                                     \
        const L* s = (const L*)(const void*)v->data;                            \
        size_t nb = (size_t)1 << (8 * sizeof(L));                               \
        uint8_t* seen = (uint8_t*)ray_calloc_raw(nb);                           \
        if (!seen) return ray_error("oom", NULL);                               \
        for (int64_t i = 0; i < n; i++) seen[s[i]] = 1;                         \
        int64_t m = 0;                                                          \
        for (size_t k = 0; k < nb; k++) m += seen[k];                           \
        o = pk_like(v, m);                                                      \
        if (o && !RAY_IS_ERR(o)) {                                              \
            L* d = (L*)(void*)o->data;                                          \
            int64_t at = 0;                                                     \
            const L nl = (L)~(L)0;                                              \
            if (seen[nl]) d[at++] = nl;                                         \
            for (size_t k = 0; k + 1 < nb; k++) if (seen[k]) d[at++] = (L)k;    \
            o->attrs = (uint8_t)((o->attrs & ~RAY_ATTR_HAS_NULLS) | (seen[nl] ? RAY_ATTR_HAS_NULLS : 0)); \
        }                                                                       \
        ray_free_raw(seen);                                                     \
    } while (0)

/* A map from 4-byte lanes to dense ids 0, 1, ... in first-seen order
 * (open addressing over the lanes themselves; the null lane, never a key
 * here, marks an empty slot). */
typedef struct { uint32_t* key; uint32_t* id; uint64_t mask; uint32_t n; } pk_lmap_t;

static bool pk_lmap_init(pk_lmap_t* m, int64_t want) {
    uint64_t cap = 16;
    while (cap < (uint64_t)want * 2) cap <<= 1;
    m->key = (uint32_t*)ray_alloc_raw(cap * 4);
    m->id = (uint32_t*)ray_alloc_raw(cap * 4);
    m->mask = cap - 1;
    m->n = 0;
    if (!m->key || !m->id) { ray_free_raw(m->key); ray_free_raw(m->id); m->key = m->id = NULL; return false; }
    memset(m->key, 0xFF, cap * 4);
    return true;
}
static void pk_lmap_free(pk_lmap_t* m) { ray_free_raw(m->key); ray_free_raw(m->id); m->key = m->id = NULL; }
/* The id of lane x (non-null), added when new (*fresh). */
static inline uint32_t pk_lmap_get(pk_lmap_t* m, uint32_t x, bool* fresh) {
    uint64_t h = ((uint64_t)x * 0x9E3779B97F4A7C15ull) >> 17;
    for (;;) {
        h &= m->mask;
        uint32_t k = m->key[h];
        if (k == x) { *fresh = false; return m->id[h]; }
        if (k == 0xFFFFFFFFu) { m->key[h] = x; m->id[h] = m->n; *fresh = true; return m->n++; }
        h++;
    }
}

/* Distinct over 4-byte lanes: a bitmap of the lanes present when the span
 * is small (ascending for free); NULL past it (the caller's parallel
 * kernel, over a plain copy made for the call). */
#define PK_BITMAP_SPAN ((int64_t)1 << 27)
static ray_t* pk_distinct32(ray_t* v) {
    int64_t n = v->len;
    const uint32_t* s = (const uint32_t*)(const void*)v->data;
    const uint32_t nl = 0xFFFFFFFFu;
    /* every non-null lane lies in [0, span] (a Dict's codes: below its size) */
    int64_t span = ray_is_vdict(v) ? ray_vdict_n(v) - 1 : v->stat_hi - ray_packed_base(v);
    bool null = false;
    ray_t* o = NULL;
    if (span < 0 || span >= PK_BITMAP_SPAN) return NULL;   /* the caller's parallel kernel */
    {
        int64_t nw = (span >> 6) + 1;
        uint64_t* bm = (uint64_t*)ray_calloc_raw((size_t)nw * 8);
        if (!bm) return ray_error("oom", NULL);
        for (int64_t i = 0; i < n; i++) {
            uint32_t x = s[i];
            if (x == nl) null = true;
            else bm[x >> 6] |= 1ull << (x & 63);
        }
        int64_t m = null;
        for (int64_t w = 0; w < nw; w++) m += __builtin_popcountll(bm[w]);
        o = pk_like(v, m);
        if (o && !RAY_IS_ERR(o)) {
            uint32_t* d = (uint32_t*)(void*)o->data;
            int64_t at = 0;
            if (null) d[at++] = nl;
            for (int64_t w = 0; w < nw; w++)
                for (uint64_t b = bm[w]; b; b &= b - 1) d[at++] = (uint32_t)(w * 64 + __builtin_ctzll(b));
        }
        ray_free_raw(bm);
    }
    if (o && !RAY_IS_ERR(o))
        o->attrs = (uint8_t)((o->attrs & ~RAY_ATTR_HAS_NULLS) | (null ? RAY_ATTR_HAS_NULLS : 0));
    return o;
}

ray_t* ray_packed_distinct(ray_t* v) {
    int64_t n = v->len;
    ray_t* o = NULL;
    switch (ray_packed_lw(v)) {
    case 1:  PK_DISTINCT(uint8_t);  return o;
    case 2:  PK_DISTINCT(uint16_t); return o;
    default: return pk_distinct32(v);
    }
}
#undef PK_DISTINCT

/* ---- Lane tests (Bits out) ---- */

/* Rows whose lane lies in [a, b] (a lane interval of non-null values; a > b
 * for none), negated when `neg`; a null row answers `nullres`. */
typedef struct {
    ray_t*   v;
    uint32_t a, span;           /* in-range: (lane - a) <= span, unsigned */
    bool     none, neg, nullres;
} pk_test_ctx_t;

#define PK_TEST(L) do {                                                         \
        const L* s = (const L*)(const void*)c->v->data + start;                 \
        const L nl = (L)~(L)0, a = (L)c->a, sp = (L)c->span;                    \
        const uint8_t ng = c->neg, nr = c->nullres;                             \
        if (c->none) { for (int64_t i = 0; i < rows; i++) out[i] = s[i] == nl ? nr : ng; } \
        else for (int64_t i = 0; i < rows; i++) {                               \
            L x = s[i];                                                         \
            uint8_t in = (uint8_t)((L)(x - a) <= sp) ^ ng;                      \
            out[i] = x == nl ? nr : in;                                         \
        }                                                                       \
    } while (0)

static bool pk_test_fill(void* vc, int64_t start, int64_t rows, uint8_t* out) {
    pk_test_ctx_t* c = (pk_test_ctx_t*)vc;
    switch (ray_packed_lw(c->v)) {
    case 1:  PK_TEST(uint8_t);  break;
    case 2:  PK_TEST(uint16_t); break;
    default: PK_TEST(uint32_t); break;
    }
    return true;
}
#undef PK_TEST

/* Bits of the rows whose value lies in [lo, hi] (non-null values, i128 so a
 * bound past the type is fine), negated when `neg`; null rows answer
 * `nullres`.  The stats decide a whole answer without a loop. */
static ray_t* pk_range_test(ray_t* v, i128 lo, i128 hi, bool neg, bool nullres) {
    int64_t n = v->len;
    i128 base = ray_packed_base(v);
    /* the stats against the interval */
    bool may_null = (v->attrs & RAY_ATTR_HAS_NULLS) != 0;
    if (lo > hi || hi < v->stat_lo || lo > v->stat_hi) {           /* no non-null row inside */
        if (!may_null || nullres == neg) return ray_bits_const(n, neg);
    } else if (lo <= v->stat_lo && hi >= v->stat_hi) {             /* every non-null row inside */
        if (!may_null || nullres == !neg) return ray_bits_const(n, !neg);
    }
    pk_test_ctx_t c = { .v = v, .neg = neg, .nullres = nullres };
    i128 nlm = (i128)ray_packed_null_lane(ray_packed_lw(v)) - 1;  /* the top value lane */
    i128 a = lo - base, b = hi - base;
    if (a < 0) a = 0;
    if (b > nlm) b = nlm;
    if (a > b) c.none = true;
    else { c.a = (uint32_t)a; c.span = (uint32_t)(b - a); }
    return ray_bits_build(n, pk_test_fill, &c, true);
}

/* An integer atom's value; false for a non-integer (or null, *isnull set). */
static bool pk_atom_i64(ray_t* x, int8_t vt, int64_t* out, bool* isnull) {
    if (!x || RAY_IS_ERR(x) || x->type >= 0) return false;
    int8_t at = (int8_t)-x->type;
    if (!(pk_int_type(at) && pk_int_type(vt)) && at != vt) return false;   /* integers, or v's own temporal */
    *isnull = at != RAY_U8 && RAY_ATOM_IS_NULL(x);
    switch (ray_elem_size(at)) {
    case 1:  *out = x->u8;  break;
    case 2:  *out = x->i16; break;
    case 4:  *out = x->i32; break;
    default: *out = x->i64; break;
    }
    return true;
}

/* v op c (op OP_EQ .. OP_GE), the plain kernels' answer: a null row is below
 * every value and equal to a null c. */
static ray_t* pk_cmp(ray_t* v, uint16_t op, int64_t c, bool cnull) {
    i128 lo, hi;
    bool neg = false, nullres;
    const i128 NEG = -((i128)1 << 100), POS = (i128)1 << 100;
    if (cnull) {
        /* non-null rows are above c; null rows equal it */
        switch (op) {
        case OP_EQ: lo = 1; hi = 0; nullres = true; break;
        case OP_NE: lo = 1; hi = 0; neg = true; nullres = false; break;
        case OP_LT: lo = 1; hi = 0; nullres = false; break;
        case OP_LE: lo = 1; hi = 0; nullres = true; break;
        case OP_GT: lo = NEG; hi = POS; nullres = false; break;
        default:    lo = NEG; hi = POS; nullres = true; break;    /* OP_GE */
        }
    } else {
        switch (op) {
        case OP_EQ: lo = c; hi = c; nullres = false; break;
        case OP_NE: lo = c; hi = c; neg = true; nullres = true; break;
        case OP_LT: lo = NEG; hi = (i128)c - 1; nullres = true; break;
        case OP_LE: lo = NEG; hi = c; nullres = true; break;
        case OP_GT: lo = (i128)c + 1; hi = POS; nullres = false; break;
        default:    lo = c; hi = POS; nullres = false; break;     /* OP_GE */
        }
    }
    return pk_range_test(v, lo, hi, neg, nullres);
}

ray_t* ray_packed_within(ray_t* v, ray_t* lo, ray_t* hi) {
    int64_t a, b;
    bool an = false, bn = false;
    if (!pk_atom_i64(lo, v->type, &a, &an) || !pk_atom_i64(hi, v->type, &b, &bn) || an || bn) return NULL;
    return pk_range_test(v, a, b, false, false);     /* a null row is in no range */
}

/* Membership of a lane in a small set (by lane): a table over 1 / 2-byte
 * lanes, a list scan over 4-byte ones. */
typedef struct {
    ray_t*          v;
    const uint8_t*  tab;        /* 1 / 2-byte lanes: per lane, the null lane included */
    const uint32_t* set;        /* 4-byte lanes: the members' lanes */
    int64_t         nset;
    uint8_t         nullres;
} pk_in_ctx_t;

static bool pk_in_fill(void* vc, int64_t start, int64_t rows, uint8_t* out) {
    pk_in_ctx_t* c = (pk_in_ctx_t*)vc;
    switch (ray_packed_lw(c->v)) {
    case 1: {
        const uint8_t* s = c->v->data + start;
        for (int64_t i = 0; i < rows; i++) out[i] = c->tab[s[i]];
        break;
    }
    case 2: {
        const uint16_t* s = (const uint16_t*)(const void*)c->v->data + start;
        for (int64_t i = 0; i < rows; i++) out[i] = c->tab[s[i]];
        break;
    }
    default: {
        const uint32_t* s = (const uint32_t*)(const void*)c->v->data + start;
        for (int64_t i = 0; i < rows; i++) {
            uint32_t x = s[i];
            uint8_t r = 0;
            for (int64_t k = 0; k < c->nset; k++) r |= x == c->set[k];
            out[i] = x == 0xFFFFFFFFu ? c->nullres : r;
        }
        break;
    }
    }
    return true;
}

/* Members of a 4-byte-lane list scanned per row at most this many. */
#define PK_IN_SCAN_MAX 16

static ray_t* pk_in_plain(ray_t* v, ray_t* list);

ray_t* ray_packed_in(ray_t* v, ray_t* list) {
    if (!list || RAY_IS_ERR(list) || !ray_is_vec(list)) return NULL;
    if (ray_is_fill(list)) {                         /* a small encoded list: its rows, once */
        if (list->len > 65536) return NULL;
        ray_t* p = ray_is_packed(list) ? ray_packed_decode(list) : ray_gen_decode(list);
        if (!p || RAY_IS_ERR(p)) return p;
        ray_t* r = pk_in_plain(v, p);
        ray_release(p);
        return r;
    }
    if (list->enc & RAY_VENC_NONRESIDENT) return NULL;
    return pk_in_plain(v, list);
}

static ray_t* pk_in_plain(ray_t* v, ray_t* list) {
    int8_t lt = list->type;
    if (!(pk_int_type(lt) && pk_int_type(v->type)) && lt != v->type) return NULL;
    int64_t m = list->len, n = v->len;
    uint8_t lw = ray_packed_lw(v);
    uint32_t nl = ray_packed_null_lane(lw);
    if (lw == 4 && m > PK_IN_SCAN_MAX) return NULL;
    const void* d = ray_data(list);
    pk_in_ctx_t c = { .v = v };
    size_t nb = lw == 4 ? 0 : (size_t)nl + 1;
    uint8_t* tab = nb ? (uint8_t*)ray_calloc_raw(nb) : NULL;
    uint32_t set[PK_IN_SCAN_MAX];
    if (nb && !tab) return ray_error("oom", NULL);
    uint8_t esz = ray_elem_size(lt);
    int64_t nullv = esz == 1 ? INT64_MIN : esz == 2 ? NULL_I16 : esz == 4 ? NULL_I32 : NULL_I64;
    i128 base = ray_packed_base(v);
    for (int64_t k = 0; k < m; k++) {
        int64_t x = esz == 1 ? ((const uint8_t*)d)[k] : esz == 2 ? ((const int16_t*)d)[k] :
                    esz == 4 ? ((const int32_t*)d)[k] : ((const int64_t*)d)[k];
        if (x == nullv) { c.nullres = 1; continue; }
        i128 l = (i128)x - base;
        if (l < 0 || l >= (i128)nl) continue;        /* no row holds it */
        if (tab) tab[(size_t)l] = 1;
        else set[c.nset++] = (uint32_t)l;
    }
    if (tab) tab[nl] = c.nullres;
    c.tab = tab;
    c.set = set;
    ray_t* r = ray_bits_build(n, pk_in_fill, &c, true);
    ray_free_raw(tab);
    return r;
}

/* ---- Element-wise ops ---- */

/* A plain vector of v's type holding rows lo, hi (and a null when v may hold
 * one): the sample `apply` answers. */
static ray_t* pk_sample(ray_t* v, bool with_null) {
    int64_t k = with_null ? 3 : 2;
    ray_t* s = ray_vec_new(v->type, k);
    if (!s || RAY_IS_ERR(s)) return s ? s : ray_error("oom", NULL);
    s->len = k;
    int64_t r[3] = { v->stat_lo, v->stat_hi, NULL_I64 };
    uint8_t esz = ray_elem_size(v->type);
    for (int64_t i = 0; i < k; i++) {
        int64_t x = r[i];
        if (i == 2) x = esz == 2 ? NULL_I16 : esz == 4 ? NULL_I32 : NULL_I64;
        switch (esz) {
        case 2:  ((int16_t*)(void*)s->data)[i] = (int16_t)x; break;
        case 4:  ((int32_t*)(void*)s->data)[i] = (int32_t)x; break;
        default: ((int64_t*)(void*)s->data)[i] = x; break;
        }
    }
    if (with_null) s->attrs |= RAY_ATTR_HAS_NULLS;
    return s;
}

/* Row i of a plain integer-family vector as int64; *isnull when null. */
static int64_t pk_row(ray_t* r, int64_t i, bool* isnull) {
    const void* d = ray_data(r);
    int64_t x;
    switch (ray_elem_size(r->type)) {
    case 2:  x = ((const int16_t*)d)[i]; *isnull = x == NULL_I16; break;
    case 4:  x = ((const int32_t*)d)[i]; *isnull = x == NULL_I32; break;
    default: x = ((const int64_t*)d)[i]; *isnull = x == NULL_I64; break;
    }
    return x;
}

static i128 pk_floordiv(i128 x, i128 k) { i128 q = x / k; return (x % k != 0 && (x < 0) != (k < 0)) ? q - 1 : q; }

static i128 pk_unop_val(int kind, i128 x, i128 k) {
    i128 q = pk_floordiv(x, k);
    switch (kind) {
    case RAY_PACKED_OP_DIV: return q;
    case RAY_PACKED_OP_MOD: return x - q * k;
    default:                return q * k;          /* RAY_PACKED_OP_XBAR */
    }
}

/* Element-wise results on large vectors only: below this the plain kernels
 * win over the sample. */
#define PK_SAMPLE_MIN_ROWS 1024

ray_t* ray_packed_binop(uint16_t opcode, int kind, ray_packed_apply2_fn apply, void* ctx,
                        ray_t* left, ray_t* right) {
    bool lp = !ray_is_atom(left) && ray_is_vec(left) && ray_is_packed(left);
    bool rp = !ray_is_atom(right) && ray_is_vec(right) && ray_is_packed(right);
    if (lp == rp) return NULL;
    ray_t* v = lp ? left : right;
    ray_t* a = lp ? right : left;
    if (!ray_is_atom(a)) return NULL;
    int64_t n = v->len;
    if (n == 0) return NULL;
    int64_t c;
    bool cnull = false;
    if (!pk_atom_i64(a, v->type, &c, &cnull)) return NULL;

    if (opcode >= OP_EQ && opcode <= OP_GE) {
        uint16_t op = opcode;
        if (!lp) op = op == OP_LT ? OP_GT : op == OP_LE ? OP_GE : op == OP_GT ? OP_LT : op == OP_GE ? OP_LE : op;
        ray_t* r = pk_cmp(v, op, c, cnull);
        if (r && RAY_IS_ERR(r)) { ray_error_free(r); r = NULL; }
        return r;
    }

    bool shift = opcode == OP_ADD || (opcode == OP_SUB && lp);
    bool unop = lp && kind != RAY_PACKED_OP_NONE && !cnull && c > 0;
    if ((!shift && !unop) || cnull || n < PK_SAMPLE_MIN_ROWS || !apply) return NULL;

    /* the element-wise op on the sample fixes the type and the values */
    bool may_null = (v->attrs & RAY_ATTR_HAS_NULLS) != 0;
    ray_t* s = pk_sample(v, may_null);
    if (!s || RAY_IS_ERR(s)) { if (s) ray_error_free(s); return NULL; }
    ray_t* res = apply(ctx, lp ? s : a, lp ? a : s);
    ray_release(s);
    if (!res) return NULL;
    if (RAY_IS_ERR(res)) { ray_error_free(res); ray_error_clear(); return NULL; }
    ray_t* out = NULL;
    int8_t t = res->type;
    if (!ray_is_vec(res) || (res->enc & RAY_VENC_NONRESIDENT) || res->len != (may_null ? 3 : 2) ||
        !ray_packed_type_ok(t) || ray_elem_size(t) <= ray_packed_lw(v))
        goto done;
    bool n0, n1, n2 = true;
    i128 r0 = pk_row(res, 0, &n0), r1 = pk_row(res, 1, &n1);
    if (may_null) (void)pk_row(res, 2, &n2);
    if (n0 || n1 || !n2) goto done;                  /* a null must stay null, a value a value */
    int64_t tlo, thi;
    pk_bounds(t, &tlo, &thi);
    i128 sg = opcode == OP_SUB ? -(i128)c : (i128)c;
    if (shift) {
        if (r0 != (i128)v->stat_lo + sg || r1 != (i128)v->stat_hi + sg) goto done;
        i128 nb = (i128)ray_packed_base(v) + sg;
        if (nb < tlo || nb > thi) goto done;
        out = ray_packed_slice(v, 0, n);
        if (out && !RAY_IS_ERR(out)) {
            out->type = t;
            out->enc_b = (int64_t)nb;
            ray_packed_set_stats(out, (int64_t)r0, (int64_t)r1, may_null);
        }
        goto done;
    }
    /* div / mod / xbar by c > 0 */
    if (r0 != pk_unop_val(kind, v->stat_lo, c) || r1 != pk_unop_val(kind, v->stat_hi, c)) goto done;
    i128 nlo = r0, nhi = r1;
    if (kind == RAY_PACKED_OP_MOD && !((i128)v->stat_hi - v->stat_lo < c && r0 <= r1)) { nlo = 0; nhi = (i128)c - 1; }
    if (nlo < tlo || nhi > thi) goto done;
    uint8_t ow = ray_packed_width(t, (int64_t)nlo, (int64_t)nhi);
    if (!ow) goto done;
    out = ray_packed_new(t, ow, (int64_t)nlo, n);
    if (!out || RAY_IS_ERR(out)) goto done;
    {
        uint8_t lw = ray_packed_lw(v);
        uint32_t inl = ray_packed_null_lane(lw), onl = ray_packed_null_lane(ow);
        i128 base = ray_packed_base(v);
        /* 1 / 2-byte lanes: one answer per lane value, then a table lookup */
        uint32_t* lut = NULL;
        if (lw <= 2 && n > 4 * (int64_t)inl) {
            lut = (uint32_t*)ray_alloc_raw(((size_t)inl + 1) * 4);
            if (lut) {
                for (uint32_t l = 0; l < inl; l++) lut[l] = (uint32_t)(pk_unop_val(kind, base + l, c) - nlo);
                lut[inl] = onl;
            }
        }
        for (int64_t i = 0; i < n; i++) {
            uint32_t l = ray_packed_lane(v, i);
            uint32_t r = lut ? lut[l] : l == inl ? onl : (uint32_t)(pk_unop_val(kind, base + l, c) - nlo);
            switch (ow) {
            case 1:  ((uint8_t*)out->data)[i]  = (uint8_t)r; break;
            case 2:  ((uint16_t*)out->data)[i] = (uint16_t)r; break;
            default: ((uint32_t*)out->data)[i] = r; break;
            }
        }
        ray_free_raw(lut);
        ray_packed_set_stats(out, (int64_t)nlo, (int64_t)nhi, may_null);
    }
done:
    ray_release(res);
    if (out && RAY_IS_ERR(out)) { ray_error_free(out); out = NULL; }
    return out;
}

/* (neg v) / (abs v): the rows' new bounds give the lanes; each lane is
 * rewritten in the producing loop (abs of non-negative rows is v's lanes
 * as they are). */
ray_t* ray_packed_negabs(ray_t* v, bool neg) {
    if (!pk_int_type(v->type)) return NULL;
    int64_t lo = v->stat_lo, hi = v->stat_hi, n = v->len;
    if (!neg && lo >= 0) return ray_packed_slice(v, 0, n);
    bool flip = neg || hi <= 0;                      /* every row negated */
    int64_t olo = flip ? -hi : 0, ohi = flip ? -lo : (-lo > hi ? -lo : hi);
    uint8_t ow = ray_packed_width(v->type, olo, ohi);
    if (!ow) return NULL;
    ray_t* o = ray_packed_new(v->type, ow, olo, n);
    if (!o || RAY_IS_ERR(o)) return o;
    uint32_t inl = ray_packed_null_lane(ray_packed_lw(v)), onl = ray_packed_null_lane(ow);
    int64_t b = ray_packed_base(v);
    for (int64_t i = 0; i < n; i++) {
        uint32_t l = ray_packed_lane(v, i);
        int64_t x = b + (int64_t)l;
        uint32_t r = l == inl ? onl : (uint32_t)(flip ? (uint64_t)(-x) - (uint64_t)olo : (uint64_t)(x < 0 ? -x : x));
        switch (ow) {
        case 1:  ((uint8_t*)o->data)[i]  = (uint8_t)r; break;
        case 2:  ((uint16_t*)(void*)o->data)[i] = (uint16_t)r; break;
        default: ((uint32_t*)(void*)o->data)[i] = r; break;
        }
    }
    ray_packed_set_stats(o, olo, ohi, (v->attrs & RAY_ATTR_HAS_NULLS) != 0);
    return o;
}

ray_t* ray_packed_deltas(ray_t* v, int8_t out_type) {
    int64_t n = v->len;
    if (!ray_packed_type_ok(out_type) || n == 0) return NULL;
    i128 span = (i128)v->stat_hi - v->stat_lo;
    int64_t tlo, thi;
    pk_bounds(out_type, &tlo, &thi);
    if (-span < tlo || span > thi) return NULL;
    uint8_t ow = ray_packed_width(out_type, (int64_t)-span, (int64_t)span);
    if (!ow) return NULL;
    ray_t* o = ray_packed_new(out_type, ow, (int64_t)-span, n);
    if (!o || RAY_IS_ERR(o)) return o;
    uint8_t lw = ray_packed_lw(v);
    uint32_t inl = ray_packed_null_lane(lw), onl = ray_packed_null_lane(ow);
    uint32_t prev = inl;                              /* row 0 has no predecessor: null */
    for (int64_t i = 0; i < n; i++) {
        uint32_t l = ray_packed_lane(v, i);
        uint32_t r = (l == inl || prev == inl) ? onl : (uint32_t)((int64_t)l - (int64_t)prev + (int64_t)span);
        switch (ow) {
        case 1:  ((uint8_t*)o->data)[i]  = (uint8_t)r; break;
        case 2:  ((uint16_t*)o->data)[i] = (uint16_t)r; break;
        default: ((uint32_t*)o->data)[i] = r; break;
        }
        prev = l;
    }
    ray_packed_set_stats(o, (int64_t)-span, (int64_t)span, true);
    return o;
}

/* ---- Group ---- */

/* (group v) over 1 / 2-byte lanes: a lane is its own slot (no hash), keys
 * in first-occurrence order as Packed, each group's rows ascending — with
 * `enc`, as Packed positions over the group's first row (the width from the
 * rows after it, the stats conservative: [first, n - 1]). */
#define PK_GROUP(L) do {                                                        \
        const L* s = (const L*)(const void*)v->data;                            \
        for (int64_t i = 0; i < n; i++) {                                       \
            L x = s[i];                                                         \
            if (cnt[x]++ == 0) { ord[ng++] = x; first[x] = i; }                 \
        }                                                                       \
        keys = pk_like(v, ng);                                                  \
        if (!keys || RAY_IS_ERR(keys)) break;                                   \
        L* kd = (L*)(void*)keys->data;                                          \
        for (int64_t g = 0; g < ng; g++) kd[g] = (L)ord[g];                     \
        for (int64_t g = 0; g < ng; g++) {                                      \
            uint32_t x = ord[g];                                                \
            ray_t* r = enc ? ray_packed_positions(cnt[x], n - first[x]) : NULL; \
            if (r && !RAY_IS_ERR(r)) {                                          \
                r->enc_b = first[x];                                            \
                ray_packed_set_stats(r, first[x], n - 1, false);                \
            } else if (!r) {                                                    \
                r = ray_vec_new(RAY_I64, cnt[x]);                               \
                first[x] = 0;                                                   \
            }                                                                   \
            if (!r || RAY_IS_ERR(r)) { if (r) ray_error_free(r); ok = false; break; } \
            lw[x] = ray_is_packed(r) ? ray_packed_lw(r) : 8;                    \
            r->len = 0;                                                         \
            rows[x] = r;                                                        \
        }                                                                       \
        if (!ok) break;                                                         \
        for (int64_t i = 0; i < n; i++) {                                       \
            L x = s[i];                                                         \
            ray_t* r = rows[x];                                                 \
            int64_t p = i - first[x];                                           \
            switch (lw[x]) {                                                    \
            case 1:  ((uint8_t*)r->data)[r->len++] = (uint8_t)p; break;         \
            case 2:  ((uint16_t*)(void*)r->data)[r->len++] = (uint16_t)p; break; \
            case 4:  ((uint32_t*)(void*)r->data)[r->len++] = (uint32_t)p; break; \
            default: ((int64_t*)(void*)r->data)[r->len++] = p; break;           \
            }                                                                   \
        }                                                                       \
    } while (0)

/* (group v) over 4-byte lanes: each lane's group from a map over the lanes
 * themselves (pk_lmap), first-occurrence order; a group's rows as for the
 * narrower lanes. */
static ray_t* pk_group32(ray_t* v, bool enc) {
    int64_t n = v->len;
    const uint32_t* s = (const uint32_t*)(const void*)v->data;
    const uint32_t nl = 0xFFFFFFFFu;
    pk_lmap_t mp;
    if (!pk_lmap_init(&mp, n < (int64_t)1 << 20 ? n : (int64_t)1 << 20)) return ray_error("oom", NULL);
    int64_t cap = 1024, ng = 0, null_g = -1;
    int64_t* cnt = (int64_t*)ray_alloc_raw((size_t)cap * 8);
    int64_t* first = (int64_t*)ray_alloc_raw((size_t)cap * 8);
    uint32_t* lane = (uint32_t*)ray_alloc_raw((size_t)cap * 4);
    ray_t** rows = NULL;
    ray_t* keys = NULL;
    ray_t* out = NULL;
    bool ok = cnt && first && lane;
    for (int64_t i = 0; ok && i < n; i++) {
        uint32_t x = s[i];
        int64_t g;
        bool fresh = false;
        if (x == nl) { if (null_g < 0) { null_g = ng; fresh = true; } g = null_g; }
        else {
            if ((uint64_t)mp.n * 2 >= mp.mask) {
                pk_lmap_t gm;
                if (!pk_lmap_init(&gm, (int64_t)(mp.mask + 1))) { ok = false; break; }
                bool f;
                for (int64_t k = 0; k < ng; k++) if (k != null_g) pk_lmap_get(&gm, lane[k], &f);
                pk_lmap_free(&mp);
                mp = gm;
            }
            uint32_t id = pk_lmap_get(&mp, x, &fresh);
            g = fresh ? ng : -1;
            if (!fresh) {                          /* the map's ids skip the null group */
                g = id;
                if (null_g >= 0 && g >= null_g) g++;
            }
        }
        if (fresh) {
            if (ng == cap) {
                cap *= 2;
                int64_t* c2 = (int64_t*)ray_realloc_raw(cnt, (size_t)cap * 8);
                int64_t* f2 = c2 ? (int64_t*)ray_realloc_raw(first, (size_t)cap * 8) : NULL;
                uint32_t* l2 = f2 ? (uint32_t*)ray_realloc_raw(lane, (size_t)cap * 4) : NULL;
                if (c2) cnt = c2;
                if (f2) first = f2;
                if (l2) lane = l2;
                if (!c2 || !f2 || !l2) { ok = false; break; }
            }
            cnt[ng] = 0; first[ng] = i; lane[ng] = x;
            g = ng++;
        }
        cnt[g]++;
    }
    if (ok) {
        keys = pk_like(v, ng);
        rows = (ray_t**)ray_calloc_raw((size_t)(ng ? ng : 1) * sizeof(ray_t*));
        ok = keys && !RAY_IS_ERR(keys) && rows;
    }
    for (int64_t g = 0; ok && g < ng; g++) {
        ((uint32_t*)(void*)keys->data)[g] = lane[g];
        ray_t* r = enc ? ray_packed_positions(cnt[g], n - first[g]) : NULL;
        if (r && !RAY_IS_ERR(r)) { r->enc_b = first[g]; ray_packed_set_stats(r, first[g], n - 1, false); }
        else if (!r) { r = ray_vec_new(RAY_I64, cnt[g]); first[g] = 0; }
        if (!r || RAY_IS_ERR(r)) { if (r) ray_error_free(r); ok = false; break; }
        r->len = 0;
        rows[g] = r;
    }
    for (int64_t i = 0; ok && i < n; i++) {
        uint32_t x = s[i];
        int64_t g;
        if (x == nl) g = null_g;
        else {
            bool f;
            g = pk_lmap_get(&mp, x, &f);
            if (null_g >= 0 && g >= null_g) g++;
        }
        ray_t* r = rows[g];
        int64_t p = i - first[g];
        switch (ray_is_packed(r) ? ray_packed_lw(r) : 8) {
        case 1:  ((uint8_t*)r->data)[r->len++] = (uint8_t)p; break;
        case 2:  ((uint16_t*)(void*)r->data)[r->len++] = (uint16_t)p; break;
        case 4:  ((uint32_t*)(void*)r->data)[r->len++] = (uint32_t)p; break;
        default: ((int64_t*)(void*)r->data)[r->len++] = p; break;
        }
    }
    if (ok) {
        ray_t* vals = ray_list_new(ng);
        for (int64_t g = 0; g < ng && vals && !RAY_IS_ERR(vals); g++) vals = ray_list_append_take(vals, rows[g]);
        if (vals && !RAY_IS_ERR(vals)) { out = ray_dict_new(keys, vals); keys = NULL; }
        else out = vals ? vals : ray_error("oom", NULL);
    } else out = ray_error("oom", NULL);
    if (keys && !RAY_IS_ERR(keys)) ray_release(keys);
    if (rows) { for (int64_t g = 0; g < ng; g++) if (rows[g]) ray_release(rows[g]); ray_free_raw(rows); }
    pk_lmap_free(&mp);
    ray_free_raw(cnt); ray_free_raw(first); ray_free_raw(lane);
    return out;
}

ray_t* ray_packed_group(ray_t* v, bool enc) {
    uint8_t vlw = ray_packed_lw(v);
    int64_t n = v->len;
    if (n == 0) return NULL;
    if (vlw > 2) return pk_group32(v, enc);
    size_t nb = (size_t)1 << (8 * vlw);
    int64_t* cnt = (int64_t*)ray_calloc_raw(nb * sizeof(int64_t));
    int64_t* first = (int64_t*)ray_alloc_raw(nb * sizeof(int64_t));
    uint8_t* lw = (uint8_t*)ray_alloc_raw(nb);
    uint32_t* ord = (uint32_t*)ray_alloc_raw(nb * sizeof(uint32_t));
    ray_t** rows = (ray_t**)ray_calloc_raw(nb * sizeof(ray_t*));
    ray_t* keys = NULL;
    ray_t* out = NULL;
    int64_t ng = 0;
    bool ok = cnt && ord && rows && first && lw;
    if (ok) {
        if (vlw == 1) PK_GROUP(uint8_t);
        else          PK_GROUP(uint16_t);
    }
    if (ok && keys && !RAY_IS_ERR(keys)) {
        ray_t* vals = ray_list_new(ng);
        for (int64_t g = 0; g < ng && vals && !RAY_IS_ERR(vals); g++)
            vals = ray_list_append_take(vals, rows[ord[g]]);
        if (vals && !RAY_IS_ERR(vals)) { out = ray_dict_new(keys, vals); keys = NULL; }
        else out = vals ? vals : ray_error("oom", NULL);
    } else out = (keys && RAY_IS_ERR(keys)) ? keys : ray_error("oom", NULL);
    if (keys && !RAY_IS_ERR(keys)) ray_release(keys);
    if (rows) for (int64_t g = 0; g < ng; g++) if (rows[ord[g]]) ray_release(rows[ord[g]]);
    ray_free_raw(cnt); ray_free_raw(ord); ray_free_raw(rows); ray_free_raw(first); ray_free_raw(lw);
    return out;
}
#undef PK_GROUP

ray_t* ray_packed_first_last(ray_t* v, bool last, bool skip_nulls) {
    int64_t n = v->len;
    if (!skip_nulls || !(v->attrs & RAY_ATTR_HAS_NULLS)) return ray_packed_atom(v, last ? n - 1 : 0);
    for (int64_t k = 0; k < n; k++) {
        int64_t i = last ? n - 1 - k : k;
        if (!ray_packed_is_null(v, i)) return ray_packed_atom(v, i);
    }
    return ray_typed_null(-v->type);
}
