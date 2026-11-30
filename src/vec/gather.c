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

/* Gather: the rows of a source at positions — construction (the policy
 * and the narrowest form), the rows readers ask for, the decode ray_data
 * pins.  Layout: vec/gather.h. */

#include "vec/gather.h"
#include "vec/fill.h"
#include "vec/bits.h"
#include "vec/vec.h"
#include "vec/str.h"
#include "core/types.h"
#include "core/pool.h"
#include "mem/heap.h"
#include "table/sym.h"
#include "table/domain.h"   /* ray_sym_domain_retain */
#include "lang/format.h"    /* ray_type_name */
#include "ops/ops.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Element stores through possibly unaligned pointers (a wire buffer, a
 * column file block). */
typedef uint16_t gt_u16_t __attribute__((aligned(1), may_alias));
typedef uint32_t gt_u32_t __attribute__((aligned(1), may_alias));
typedef uint64_t gt_u64_t __attribute__((aligned(1), may_alias));

#define GT_CHUNK 1024   /* positions read per step, on the stack */

/* ---- Types and policy ---- */

bool ray_gather_type_ok(int8_t t) {
    return t == RAY_F32 || t == RAY_F64 || t == RAY_I16 || t == RAY_I32 || t == RAY_I64 ||
           t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP || t == RAY_SYM || t == RAY_STR;
}

static uint8_t gt_esz(int8_t t) { return t == RAY_SYM ? 8 : t == RAY_STR ? (uint8_t)sizeof(ray_str_t) : ray_elem_size(t); }

/* A STR source's pool: its own, a View's parent's (a Dict's is its
 * dictionary's, already in its ctx). */
static ray_t* gt_str_pool(ray_t* src) {
    ray_t* owner = ray_is_view(src) ? src->slice_parent : src;
    return owner->str_pool && !RAY_IS_ERR(owner->str_pool) ? owner->str_pool : NULL;
}

/* Bytes a row of src occupies where it lives: lanes / codes, a Codes
 * width, the element; 0 for a row computed from the header. */
static uint8_t gt_row_bytes(ray_t* src) {
    if (ray_is_lanes(src)) return ray_packed_lw(src);
    if (ray_is_vdictb(src) || ray_is_runs(src)) return 1;   /* sub-byte codes / runs: a compaction keeps them smaller */
    if (ray_is_gen(src)) return 0;
    if (ray_is_gather(src)) return gt_row_bytes(src->enc_src);
    if (src->type == RAY_SYM) return (uint8_t)RAY_SYM_ELEM(ray_sym_w(src));
    return ray_elem_size(src->type);
}

bool ray_gather_want(ray_t* src, int64_t n) {
    if (!src || RAY_IS_ERR(src) || !ray_gather_type_ok(src->type)) return false;
    if (n < RAY_GATHER_MIN_ROWS) return false;
    ray_t* base = ray_is_gather(src) ? src->enc_src : src;
    if (n < base->len / RAY_GATHER_KEEP_RATIO) return false;   /* compact: do not pin a big source */
    if (ray_is_const(base)) return true;                       /* a Const out */
    uint8_t rb = gt_row_bytes(base);
    return rb == 0 || rb >= 2;                                  /* a 1-byte row copies cheaper */
}

/* ---- Positions ---- */

int64_t ray_gather_pos_at(ray_t* pos, int64_t i) {
    if (ray_is_range(pos)) return ray_range_at(pos, i);
    if (ray_is_packed(pos)) return ray_packed_is_null(pos, i) ? NULL_I64 : ray_packed_at(pos, i);
    if (ray_is_fill(pos)) { int64_t x = 0; ray_fill_rows(pos, i, 1, &x); return x; }
    return ((const int64_t*)ray_data(pos))[i];
}

/* Positions [start, start + n) (n <= GT_CHUNK): in place for a resident
 * vector, generated into buf otherwise. */
static const int64_t* gt_pos_rows(ray_t* pos, int64_t start, int64_t n, int64_t* buf) {
    if (ray_is_fill(pos)) { ray_fill_rows(pos, start, n, buf); return buf; }
    return (const int64_t*)ray_data(pos) + start;
}

ray_t* ray_gather_positions(const int64_t* idx, int64_t n, int64_t src_len) {
    (void)src_len;
    if (n <= 0) {
        ray_t* e = ray_vec_new(RAY_I64, 0);
        return e ? e : ray_error("oom", NULL);
    }
    int64_t lo = INT64_MAX, hi = -1;
    bool run = true, nul = false;
    int64_t step = n > 1 ? idx[1] - idx[0] : 1;
    for (int64_t i = 0; i < n; i++) {
        int64_t x = idx[i];
        if (x < 0) { nul = true; continue; }       /* a null position: a null row */
        lo = x < lo ? x : lo;
        hi = x > hi ? x : hi;
        if (i) run &= x - idx[i - 1] == step;
    }
    if (run && !nul) {
        ray_t* r = ray_range_try(RAY_I64, idx[0], step, n);
        if (r) return r;
    }
    if (hi < 0) lo = hi = 0;                         /* every position null */
    uint8_t lw = ray_packed_width(RAY_I64, lo, hi);
    ray_t* p;
    if (lw) {
        p = ray_packed_new(RAY_I64, lw, lo, n);
        if (!p || RAY_IS_ERR(p)) return p ? p : ray_error("oom", NULL);
        if (!nul) ray_packed_narrow(p->data, lw, idx, n, lo);
        else {
            uint32_t nl = ray_packed_null_lane(lw);
            for (int64_t i = 0; i < n; i++) {
                uint32_t x = idx[i] < 0 ? nl : (uint32_t)(idx[i] - lo);
                if (lw == 1) p->data[i] = (uint8_t)x;
                else if (lw == 2) ((uint16_t*)(void*)p->data)[i] = (uint16_t)x;
                else ((uint32_t*)(void*)p->data)[i] = x;
            }
        }
        ray_packed_set_stats(p, lo, hi, nul);
        return p;
    }
    p = ray_vec_new(RAY_I64, n);
    if (!p || RAY_IS_ERR(p)) return p ? p : ray_error("oom", NULL);
    p->len = n;
    for (int64_t i = 0; i < n; i++) ((int64_t*)(void*)p->data)[i] = idx[i] < 0 ? NULL_I64 : idx[i];
    if (nul) p->attrs |= RAY_ATTR_HAS_NULLS;
    return p;
}

/* ---- Rows ---- */

/* The type's null as element bits (zero-extended). */
static uint64_t gt_null_bits(int8_t t) {
    switch (t) {
    case RAY_I16:  return (uint16_t)NULL_I16;
    case RAY_I32: case RAY_DATE: case RAY_TIME: return (uint32_t)NULL_I32;
    case RAY_F32:  { float f = NULL_F32; uint32_t b; memcpy(&b, &f, 4); return b; }
    case RAY_F64:  { double f = NULL_F64; uint64_t b; memcpy(&b, &f, 8); return b; }
    case RAY_SYM:  return 0;
    default:       return (uint64_t)NULL_I64;
    }
}

static inline void gt_put(void* out, int64_t i, uint8_t esz, uint64_t x) {
    switch (esz) {
    case 1:  ((uint8_t*)out)[i] = (uint8_t)x; break;
    case 2:  ((gt_u16_t*)out)[i] = (uint16_t)x; break;
    case 4:  ((gt_u32_t*)out)[i] = (uint32_t)x; break;
    case 16: memset((char*)out + (size_t)i * 16, 0, 16); break;   /* a STR's null: "" */
    default: ((gt_u64_t*)out)[i] = x; break;
    }
}

#define GT_LANES(L) do {                                                        \
        const L* s = (const L*)(const void*)src->data;                          \
        const L nl = (L)~(L)0;                                                  \
        if (dict) {                                                             \
            const uint8_t* dv = src->enc_dict->data;                            \
            for (int64_t i = 0; i < n; i++) {                                   \
                L x = s[idx[i]];                                                \
                if (x == nl) gt_put(out, i, esz, nb);                           \
                else memcpy((char*)out + (size_t)i * esz, dv + (size_t)x * esz, esz); \
            }                                                                   \
        } else {                                                                \
            for (int64_t i = 0; i < n; i++) {                                   \
                L x = s[idx[i]];                                                \
                gt_put(out, i, esz, x == nl ? nb : b + (uint64_t)x);            \
            }                                                                   \
        }                                                                       \
    } while (0)

#define GT_PLAIN(T, O) do {                                                     \
        const T* s = (const T*)(const void*)d;                                  \
        O* o = (O*)out;                                                         \
        for (int64_t i = 0; i < n; i++) o[i] = s[idx[i]];                       \
    } while (0)

#define GT_SYM(C) do {                                                          \
        const C* s = (const C*)(const void*)d;                                  \
        gt_u64_t* o = (gt_u64_t*)out;                                           \
        for (int64_t i = 0; i < n; i++) o[i] = (uint64_t)s[idx[i]];             \
    } while (0)

/* Rows idx[0..n) of src (each in range; src never a Gather) as esz-byte
 * elements into out, read through src's encoding. */
static void gt_rows_raw(ray_t* src, const int64_t* idx, int64_t n, void* out, uint8_t esz) {
    if (n <= 0) return;
    if (ray_is_range(src)) {
        uint64_t st = (uint64_t)ray_range_start(src), sp = (uint64_t)ray_range_step(src);
        for (int64_t i = 0; i < n; i++) gt_put(out, i, esz, st + (uint64_t)idx[i] * sp);
        return;
    }
    if (ray_is_const(src)) {
        for (int64_t i = 0; i < n; i++) memcpy((char*)out + (size_t)i * esz, &src->enc_a, esz);
        return;
    }
    if (ray_is_delta(src)) {                         /* a Delta: each row's block, branch-free */
        const ray_delta_blk_t* dir = ray_delta_dir(src);
        const uint8_t* lanes = ray_delta_lanes(src);
        int64_t sk = ray_delta_skip(src);
        if (esz == 8) {                              /* INT64_MIN is the 8-byte null */
            for (int64_t i = 0; i < n; i++) {
                int64_t x = ray_delta_row(dir, lanes, idx[i] + sk);
                memcpy((char*)out + (size_t)i * 8, &x, 8);
            }
            return;
        }
        uint64_t nb = gt_null_bits(src->type);
        for (int64_t i = 0; i < n; i++) {
            int64_t x = ray_delta_row(dir, lanes, idx[i] + sk);
            gt_put(out, i, esz, x == INT64_MIN ? nb : (uint64_t)x);
        }
        return;
    }
    if (ray_is_lanes(src)) {
        bool dict = ray_is_vdict(src);
        uint64_t nb = gt_null_bits(src->type);
        uint64_t b = dict ? 0 : (uint64_t)ray_packed_base(src);
        switch (src->enc & 3u) {
        case 0:  GT_LANES(uint8_t);  break;
        case 1:  GT_LANES(uint16_t); break;
        default: GT_LANES(uint32_t); break;
        }
        return;
    }
    const void* d = ray_data(src);   /* resident (plain, View, Codes) or a Stored source's pinned decode */
    if (!d) { memset(out, 0, (size_t)n * esz); return; }
    if (src->type == RAY_SYM) {
        switch (ray_sym_w(src)) {
        case RAY_SYM_W8:  GT_SYM(uint8_t);  break;
        case RAY_SYM_W16: GT_SYM(uint16_t); break;
        case RAY_SYM_W32: GT_SYM(uint32_t); break;
        default:          GT_SYM(uint64_t); break;
        }
        return;
    }
    switch (esz) {
    case 1:  GT_PLAIN(uint8_t, uint8_t);   break;
    case 2:  GT_PLAIN(uint16_t, gt_u16_t); break;
    case 4:  GT_PLAIN(uint32_t, gt_u32_t); break;
    case 8:  GT_PLAIN(uint64_t, gt_u64_t); break;
    default:                                         /* a STR's descriptors (over the source's pool) */
        for (int64_t i = 0; i < n; i++)
            memcpy((char*)out + (size_t)i * esz, (const char*)d + (size_t)idx[i] * esz, esz);
        break;
    }
}
#undef GT_LANES
#undef GT_PLAIN
#undef GT_SYM

/* Whether any of p[0..n) is negative (a null position). */
static inline bool gt_any_null(const int64_t* p, int64_t n) {
    uint64_t m = 0;
    for (int64_t i = 0; i < n; i++) m |= (uint64_t)p[i];
    return (int64_t)m < 0;
}

/* p[0..n) (n <= GT_CHUNK) with each null position read as row 0, into
 * buf; the null rows are the negative entries of p. */
static inline const int64_t* gt_sanitize(const int64_t* p, int64_t n, int64_t* buf) {
    for (int64_t i = 0; i < n; i++) buf[i] = p[i] < 0 ? 0 : p[i];
    return buf;
}

/* gt_rows_raw for positions that may be null (negative: a null row), in
 * steps of GT_CHUNK. */
static void gt_rows_at(ray_t* src, const int64_t* idx, int64_t n, void* out, uint8_t esz) {
    for (int64_t s = 0; s < n; s += GT_CHUNK) {
        int64_t m = n - s < GT_CHUNK ? n - s : GT_CHUNK;
        const int64_t* p = idx + s;
        char* o = (char*)out + (size_t)s * esz;
        if (RAY_LIKELY(!gt_any_null(p, m))) { gt_rows_raw(src, p, m, o, esz); continue; }
        int64_t buf[GT_CHUNK];
        gt_rows_raw(src, gt_sanitize(p, m, buf), m, o, esz);
        uint64_t nb = gt_null_bits(src->type);
        for (int64_t i = 0; i < m; i++) if (p[i] < 0) gt_put(o, i, esz, nb);
    }
}

void ray_gather_fill(ray_t* v, int64_t start, int64_t n, void* out) {
    ray_t* src = v->enc_src;
    ray_t* pos = v->enc_pos;
    uint8_t esz = gt_esz(v->type);
    int64_t buf[GT_CHUNK];
    for (int64_t s = 0; s < n; s += GT_CHUNK) {
        int64_t m = n - s < GT_CHUNK ? n - s : GT_CHUNK;
        gt_rows_at(src, gt_pos_rows(pos, start + s, m, buf), m, (char*)out + (size_t)s * esz, esz);
    }
}

bool ray_gather_is_null(ray_t* v, int64_t i) {
    if (!(v->attrs & RAY_ATTR_HAS_NULLS)) return false;
    ray_t* src = v->enc_src;
    int64_t p = ray_gather_pos_at(v->enc_pos, i);
    if (p < 0) return true;                          /* a null position */
    return ray_is_fill(src) ? ray_fill_is_null(src, p) : ray_vec_is_null(src, p);
}

int64_t ray_gather_sym_cell(ray_t* v, int64_t i) {
    uint64_t c = 0;
    ray_gather_fill(v, i, 1, &c);
    return (int64_t)c;
}

ray_t* ray_gather_atom(ray_t* v, int64_t i) {
    ray_t* src = v->enc_src;
    int64_t p = ray_gather_pos_at(v->enc_pos, i);
    if (p < 0) return ray_typed_null(-v->type);      /* a null position */
    if (ray_is_fill(src)) return ray_fill_atom(src, p);
    if (v->type == RAY_STR) {
        size_t l = 0;
        const char* sp = ray_str_vec_get(src, p, &l);
        return ray_str(sp ? sp : "", sp ? l : 0);
    }
    if (ray_vec_is_null(src, p)) return ray_typed_null(-v->type);
    uint8_t e[8];
    gt_rows_at(src, &p, 1, e, gt_esz(v->type));
    switch (v->type) {
    case RAY_I16:       { int16_t x; memcpy(&x, e, 2); return ray_i16(x); }
    case RAY_I32:       { int32_t x; memcpy(&x, e, 4); return ray_i32(x); }
    case RAY_DATE:      { int32_t x; memcpy(&x, e, 4); return ray_date(x); }
    case RAY_TIME:      { int32_t x; memcpy(&x, e, 4); return ray_time(x); }
    case RAY_F32:       { float x;   memcpy(&x, e, 4); return ray_f32(x); }
    case RAY_F64:       { double x;  memcpy(&x, e, 8); return ray_f64(x); }
    case RAY_I64:       { int64_t x; memcpy(&x, e, 8); return ray_i64(x); }
    case RAY_TIMESTAMP: { int64_t x; memcpy(&x, e, 8); return ray_timestamp(x); }
    case RAY_SYM: {
        int64_t pos;
        memcpy(&pos, e, 8);
        if (ray_sym_vec_domain(v) == ray_sym_runtime_domain()) return ray_sym(pos);
        ray_t* s = ray_sym_domain_str(ray_sym_vec_domain(v), pos);   /* a cell of a file's domain: its runtime id */
        return ray_sym(s ? ray_sym_intern(ray_str_ptr(s), ray_str_len(s)) : 0);
    }
    default: return ray_error("type", NULL);
    }
}

/* ---- Construction ---- */

static ray_t* gt_header(ray_t* src, ray_t* pos) {
    ray_t* v = ray_alloc(0);
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
    ray_hdr_clear_ext(v);
    v->type  = src->type;
    v->attrs = (uint8_t)((src->attrs | pos->attrs) & RAY_ATTR_HAS_NULLS);   /* a null position is a null row */
    v->enc   = RAY_VENC_GATHER;
    v->len   = pos->len;
    ray_retain(src);
    ray_retain(pos);
    v->enc_src = src;
    v->enc_pos = pos;
    if (src->type == RAY_SYM) {                      /* rows are cells of the source's domain */
        v->sym_domain = ray_sym_vec_domain(src);
        ray_sym_domain_retain(v->sym_domain);
    } else if (src->type == RAY_STR) {               /* rows are descriptors over the source's pool */
        v->str_pool = gt_str_pool(src);
        if (v->str_pool) ray_retain(v->str_pool);
    }
    return v;
}

/* positions inner[outer[i]] for the rows of outer, as a positions vector */
static ray_t* gt_compose(ray_t* inner, ray_t* outer, int64_t src_len) {
    int64_t n = outer->len;
    int64_t* c = n ? (int64_t*)ray_alloc_raw((size_t)n * 8) : NULL;
    if (n && !c) return ray_error("oom", NULL);
    int64_t buf[GT_CHUNK];
    for (int64_t s = 0; s < n; s += GT_CHUNK) {
        int64_t m = n - s < GT_CHUNK ? n - s : GT_CHUNK;
        gt_rows_at(inner, gt_pos_rows(outer, s, m, buf), m, c + s, 8);
    }
    ray_t* p = ray_gather_positions(c, n, src_len);
    ray_free_raw(c);
    return p;
}

ray_t* ray_gather_new(ray_t* src, ray_t* pos) {
    if (!src || RAY_IS_ERR(src) || !pos || RAY_IS_ERR(pos)) return NULL;
    if (!ray_gather_type_ok(src->type) || pos->type != RAY_I64 || ray_is_gather(pos)) return NULL;
    int64_t n = pos->len;
    if (ray_is_gather(src)) {                        /* a Gather of a Gather: one level, positions composed */
        ray_t* c = gt_compose(src->enc_pos, pos, src->enc_src->len);
        if (!c || RAY_IS_ERR(c)) return c ? c : ray_error("oom", NULL);
        ray_t* r = ray_gather_new(src->enc_src, c);
        ray_release(c);
        return r;
    }
    if (ray_is_const(src) && !(pos->attrs & RAY_ATTR_HAS_NULLS))
        return ray_gen_slice(src, 0, n);             /* every row the one value */
    if (n == 0 || (ray_is_range(pos) && ray_range_step(pos) == 1))   /* one ascending run: a window */
        return ray_vec_slice(src, n ? ray_range_start(pos) : 0, n);
    return gt_header(src, pos);
}

ray_t* ray_gather_idx(ray_t* src, const int64_t* idx, int64_t n) {
    if (!src || RAY_IS_ERR(src) || !ray_gather_type_ok(src->type)) return NULL;
    ray_t* base = ray_is_gather(src) ? src->enc_src : src;
    ray_t* p = ray_gather_positions(idx, n, base->len);
    if (!p || RAY_IS_ERR(p)) return p ? p : ray_error("oom", NULL);
    ray_t* r = ray_gather_new(src, p);
    ray_release(p);
    return r;
}

/* ---- Decode ---- */

typedef struct { ray_t* v; ray_t* d; uint8_t esz; } gt_dec_ctx_t;
static void gt_dec_task(void* vc, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    gt_dec_ctx_t* c = (gt_dec_ctx_t*)vc;
    ray_gather_fill(c->v, start, end - start, (char*)c->d->data + (size_t)start * c->esz);
}

ray_t* ray_gather_decode(ray_t* v) {
    int64_t n = v->len;
    ray_t* d = v->type == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, n) : ray_vec_new(v->type, n);
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
    d->len = n;
    if (v->type == RAY_SYM) ray_sym_vec_adopt_domain(d, v);   /* cells of its domain */
    if (v->type == RAY_STR && v->str_pool) { d->str_pool = v->str_pool; ray_retain(d->str_pool); }
    gt_dec_ctx_t c = { v, d, gt_esz(v->type) };
    ray_pool_t* pool = ray_pool_get();
    if (ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD))
        ray_pool_dispatch(pool, gt_dec_task, &c, n);
    else
        gt_dec_task(&c, 0, 0, n);
    d->attrs |= v->attrs & RAY_ATTR_HAS_NULLS;
    return d;
}

ray_t* ray_gather_pin(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (d) return d;
    ray_t* m = ray_gather_decode(v);
    if (!m || RAY_IS_ERR(m)) return m ? m : ray_error("oom", NULL);
    return ray_side_pin(v, m);                       /* takes m's reference */
}

void* ray_gather_data(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (RAY_LIKELY(d != NULL)) return (void*)d->data;
    if (v->len == 0) return (void*)v->data;          /* nothing to decode */
    d = ray_gather_pin(v);
    if (RAY_IS_ERR(d)) { ray_error_free(d); return NULL; }   /* the message stays in ray_error_msg */
    return (void*)d->data;
}

ray_t* ray_gather_cow(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    ray_t* c;
    if (d) c = ray_alloc_copy(d);
    else {
        ray_enc_decode_note(v->enc);                 /* a write decodes too */
        c = ray_gather_decode(v);
    }
    if (!c || RAY_IS_ERR(c)) return c ? c : ray_error("oom", NULL);
    ray_release(v);
    return c;
}

void ray_gather_check_pin(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (!d || RAY_IS_ERR(d)) return;
    uint8_t esz = gt_esz(v->type);
    uint8_t buf[RAY_MORSEL_ELEMS * 16];
    for (int64_t s = 0; s < v->len; s += RAY_MORSEL_ELEMS) {
        int64_t m = v->len - s < RAY_MORSEL_ELEMS ? v->len - s : RAY_MORSEL_ELEMS;
        ray_gather_fill(v, s, m, buf);
        if (d->len != v->len || memcmp(buf, (const char*)d->data + s * esz, (size_t)m * esz) != 0) {
            fprintf(stderr, "ray_gather_check_pin: a gather %s vector's pinned decode was written "
                            "(a writer skipped ray_cow)\n", ray_type_name(v->type));
            abort();
        }
    }
}

/* ---- Compaction ---- */

/* A short compacted r's null hint made exact, as the byte gathers leave
 * it (a long one keeps the conservative hint: no extra pass). */
static ray_t* gt_exact_nulls(ray_t* r) {
    if (r && !RAY_IS_ERR(r) && (r->attrs & RAY_ATTR_HAS_NULLS) && r->len < RAY_GATHER_MIN_ROWS &&
        r->type != RAY_SYM && !ray_vec_has_nulls(r))
        r->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;
    return r;
}

bool ray_gather_compact_ok(ray_t* src) {
    if (!src || RAY_IS_ERR(src) || !ray_is_vec(src) || ray_is_stored(src) || ray_is_gather(src)) return false;
    int8_t t = src->type;
    if (t == RAY_BOOL) return true;
    if (t == RAY_STR || t == RAY_LIST || t == RAY_GUID || t <= 0) return false;
    return ray_elem_size(t) > 0 || t == RAY_SYM;
}

typedef struct {
    ray_t* src; ray_t* pos; ray_t* out;
    uint8_t ow;      /* out bytes per row (lanes, codes, the SYM width, the element) */
    int kind;        /* 0 plain rows, 1 lanes, 2 computed (Range) */
} gt_cmp_ctx_t;

#define GT_COPY(T, S) do {                                                              const T* s = (const T*)(S);                                                     T* o = (T*)(void*)c->out->data + start + k;                                     for (int64_t i = 0; i < m; i++) o[i] = s[p[i]];                             } while (0)

static void gt_cmp_task(void* vc, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    gt_cmp_ctx_t* c = (gt_cmp_ctx_t*)vc;
    int64_t buf[GT_CHUNK];
    const void* sd = c->kind == 1 ? (const void*)c->src->data : c->kind == 0 ? ray_data(c->src) : NULL;
    for (int64_t k = 0; k < end - start; k += GT_CHUNK) {
        int64_t m = end - start - k < GT_CHUNK ? end - start - k : GT_CHUNK;
        const int64_t* p = gt_pos_rows(c->pos, start + k, m, buf);
        if (c->kind == 2) {
            gt_rows_at(c->src, p, m, (char*)c->out->data + (size_t)(start + k) * c->ow, c->ow);
            continue;
        }
        int64_t sbuf[GT_CHUNK];
        const int64_t* np = NULL;                    /* the null positions, when any */
        if (RAY_UNLIKELY(gt_any_null(p, m))) { np = p; p = gt_sanitize(p, m, sbuf); }
        switch (c->ow) {
        case 1:  GT_COPY(uint8_t,  sd); break;
        case 2:  GT_COPY(uint16_t, sd); break;
        case 4:  GT_COPY(uint32_t, sd); break;
        case 8:  GT_COPY(uint64_t, sd); break;
        default: for (int64_t i = 0; i < m; i++)
                     memcpy(c->out->data + (size_t)(start + k + i) * c->ow, (const char*)sd + (size_t)p[i] * c->ow, c->ow);
                 break;
        }
        if (RAY_UNLIKELY(np != NULL)) {             /* null rows: the null lane / code, the type's null */
            uint64_t nb = c->kind == 1 ? ~(uint64_t)0 : c->src->type == RAY_SYM ? 0 : gt_null_bits(c->src->type);
            char* o = (char*)c->out->data + (size_t)(start + k) * c->ow;
            for (int64_t i = 0; i < m; i++)
                if (np[i] < 0) gt_put(o, i, c->ow, nb);
        }
    }
}
#undef GT_COPY

typedef struct { ray_t* src; ray_t* pos; } gt_bits_ctx_t;
static bool gt_bits_fill(void* vc, int64_t start, int64_t rows, uint8_t* out) {
    gt_bits_ctx_t* c = (gt_bits_ctx_t*)vc;
    int64_t buf[GT_CHUNK];
    bool bits = ray_is_bits(c->src);
    const uint8_t* bytes = bits ? NULL : (const uint8_t*)ray_data(c->src);
    for (int64_t k = 0; k < rows; k += GT_CHUNK) {
        int64_t m = rows - k < GT_CHUNK ? rows - k : GT_CHUNK;
        const int64_t* p = gt_pos_rows(c->pos, start + k, m, buf);
        if (bits) for (int64_t i = 0; i < m; i++) out[k + i] = p[i] >= 0 && ray_bits_get(c->src, p[i]);
        else      for (int64_t i = 0; i < m; i++) out[k + i] = p[i] >= 0 && bytes[p[i]] != 0;
    }
    return true;
}

/* One run of a Delta's rows decoded into a plain payload, a range at a
 * time across the pool. */
typedef struct { ray_t* src; int64_t off; uint8_t* out; uint8_t esz; } gt_dlrun_ctx_t;
static void gt_dlrun_task(void* vc, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    gt_dlrun_ctx_t* c = (gt_dlrun_ctx_t*)vc;
    ray_delta_fill(c->src, c->off + start, end - start, c->out + (size_t)start * c->esz);
}

ray_t* ray_gather_compact(ray_t* src, ray_t* pos) {
    if (!ray_gather_compact_ok(src) || !pos || pos->type != RAY_I64) return NULL;
    int64_t n = pos->len;
    ray_pool_t* pool = ray_pool_get();
    bool par = ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD);
    if (src->type == RAY_BOOL) {                     /* Bits out, packed a block at a time */
        gt_bits_ctx_t bc = { src, pos };
        return ray_bits_build(n, gt_bits_fill, &bc, par);
    }
    if (ray_is_const(src) && !(pos->attrs & RAY_ATTR_HAS_NULLS)) return ray_gen_slice(src, 0, n);
    if (ray_is_delta(src) && ray_is_range(pos) && ray_range_step(pos) == 1 && n > 0) {
        /* one run of a Delta: its rows decoded in order (plain, as the
         * other compactions: a short-lived select result is read once or
         * twice, never worth a rebuild of its blocks) */
        ray_t* r = ray_vec_new(src->type, n);
        if (!r || RAY_IS_ERR(r)) return r ? r : ray_error("oom", NULL);
        r->len = n;
        gt_dlrun_ctx_t dc = { src, ray_range_start(pos), r->data, ray_elem_size(src->type) };
        if (par) ray_pool_dispatch(pool, gt_dlrun_task, &dc, n);
        else gt_dlrun_task(&dc, 0, 0, n);
        r->attrs |= (uint8_t)(src->attrs & RAY_ATTR_HAS_NULLS);
        return gt_exact_nulls(r);
    }
    if (ray_is_vdictb(src) || ray_is_runs(src)) {
        /* sub-byte codes / runs: kept by the encoding's own gather (Runs
         * for ascending positions); a null position reads a transient
         * decode's rows */
        if ((pos->attrs & RAY_ATTR_HAS_NULLS) && ray_is_runs(src)) {   /* Dict codes over the run values, null rows the null code */
            ray_t* pd = ray_is_fill(pos) ? ray_fill_decode(pos) : (ray_retain(pos), pos);
            if (!pd || RAY_IS_ERR(pd)) return pd ? pd : ray_error("oom", NULL);
            ray_t* r = ray_runs_gather_any(src, (const int64_t*)ray_data(pd), n);
            ray_release(pd);
            return r;
        }
        if (pos->attrs & RAY_ATTR_HAS_NULLS) {
            ray_t* d = ray_fill_decode_par(src);
            if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
            ray_t* r = ray_gather_compact(d, pos);
            ray_release(d);
            return r;
        }
        if (ray_is_runs(src)) return ray_runs_gather_pos(src, pos);
        if (ray_is_vdictb(src)) return ray_vdictb_gather_pos(src, pos);
        ray_t* pd = ray_is_fill(pos) ? ray_fill_decode(pos) : (ray_retain(pos), pos);
        if (!pd || RAY_IS_ERR(pd)) return pd ? pd : ray_error("oom", NULL);
        ray_t* r = ray_fill_gather(src, (const int64_t*)ray_data(pd), n);
        ray_release(pd);
        return r;
    }
    gt_cmp_ctx_t c = { .src = src, .pos = pos };
    if (ray_is_lanes(src)) {
        c.out = ray_is_vdict(src) ? ray_vdict_like(src, n) : ray_packed_new(src->type, ray_packed_lw(src), ray_packed_base(src), n);
        if (c.out && !RAY_IS_ERR(c.out) && ray_is_packed(src)) {
            c.out->stat_lo = src->stat_lo; c.out->stat_hi = src->stat_hi;   /* the source's bounds hold for its rows */
            c.out->attrs = (uint8_t)(src->attrs & RAY_ATTR_HAS_NULLS);
        }
        c.ow = ray_packed_lw(src);
        c.kind = 1;
    } else if (ray_is_gen(src) || ray_is_delta(src)) {   /* a Range's / Delta's rows computed, a Const's copied */
        c.out = ray_vec_new(src->type, n);
        c.ow = ray_elem_size(src->type);
        c.kind = 2;
    } else {
        uint8_t w = src->type == RAY_SYM ? ray_sym_w(src) : 0;
        c.out = src->type == RAY_SYM ? ray_sym_vec_new(w, n) : ray_vec_new(src->type, n);
        c.ow = ray_sym_elem_size(src->type, w);
        c.kind = 0;
    }
    if (!c.out || RAY_IS_ERR(c.out)) return c.out ? c.out : ray_error("oom", NULL);
    c.out->len = n;
    if (src->type == RAY_SYM) ray_sym_vec_adopt_domain(c.out, src);
    if (!ray_is_lanes(src)) c.out->attrs |= (uint8_t)(src->attrs & RAY_ATTR_HAS_NULLS);
    c.out->attrs |= (uint8_t)(pos->attrs & RAY_ATTR_HAS_NULLS);   /* a null position is a null row */
    if (c.kind == 0 && n && !ray_data(src)) { ray_release(c.out); return ray_error("oom", NULL); }
    if (par) ray_pool_dispatch(pool, gt_cmp_task, &c, n);
    else if (n) gt_cmp_task(&c, 0, 0, n);
    return gt_exact_nulls(c.out);
}

/* ---- Shape ops ---- */

ray_t* ray_gather_gather(ray_t* v, const int64_t* idx, int64_t n) {
    if (ray_gather_want(v, n)) return ray_gather_idx(v, idx, n);
    return ray_gather_rows(v, idx, n);
}

ray_t* ray_gather_rows(ray_t* v, const int64_t* idx, int64_t n) {
    /* compacted: the rows themselves at the composed positions, read
     * across the pool, in the source's encoding where it keeps one
     * (Packed, Dict, Bits, Const, a narrow SYM width) */
    ray_t* src = v->enc_src;
    ray_t* p = ray_vec_new(RAY_I64, n);
    if (!p || RAY_IS_ERR(p)) return p ? p : ray_error("oom", NULL);
    p->len = n;
    gt_rows_at(v->enc_pos, idx, n, p->data, 8);      /* a null position stays null (negative) */
    if (n && gt_any_null((const int64_t*)(const void*)p->data, n)) p->attrs |= RAY_ATTR_HAS_NULLS;
    ray_t* r;
    if (ray_gather_compact_ok(src)) r = ray_gather_compact(src, p);
    else {                                           /* a Stored source: its pinned decode's rows */
        ray_t* t = gt_header(src, p);
        r = t && !RAY_IS_ERR(t) ? ray_gather_decode(t) : t;
        if (t && !RAY_IS_ERR(t)) ray_release(t);
        r = gt_exact_nulls(r);
    }
    ray_release(p);
    return r ? r : ray_error("oom", NULL);
}

ray_t* ray_gather_slice(ray_t* v, int64_t off, int64_t len) {
    ray_t* p = ray_vec_slice(v->enc_pos, off, len);
    if (!p || RAY_IS_ERR(p)) return p ? p : ray_error("oom", NULL);
    ray_t* r = ray_gather_new(v->enc_src, p);
    ray_release(p);
    return r ? r : ray_error("type", "gather slice");
}
