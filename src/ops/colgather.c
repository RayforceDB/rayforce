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

#include "ops/colgather.h"
#include "ops/internal.h"     /* parted_sym_width */
#include "ops/rowsel.h"
#include "core/pool.h"         /* the parallel selection gather */
#include "table/domain.h"    /* ray_sym_domain_retain */
#include "table/sym.h"
#include "store/enc.h"         /* RAY_ENC_VEC */
#include "store/enccol.h"      /* ray_enc_cellbuf_t */
#include "vec/str.h"
#include "vec/vec.h"           /* ray_str_pool_reserve, ray_raw_is_null */
#include "core/block.h"         /* ray_block_size: the budget counts as head_put does */
#include <assert.h>
#include <stdatomic.h>
#include <string.h>

static _Atomic(uint64_t) g_par_gathers;   /* test hook: parallel selection and row-list gathers */
uint64_t ray_col_test_gather_par(void) { return atomic_load_explicit(&g_par_gathers, memory_order_relaxed); }

/* The result under construction: the output vector (len set, cells filled
 * by position) and, for STR, the pool built for it (a RAY_U8 block grown
 * as ray_str_vec_append grows one, attached at the finish).  A parallel
 * gather gives each task its own accumulator over the one shared output:
 * the task writes only its own output positions and its own pool, and
 * notes a null in `nulls` instead of the output's attrs, which only the
 * finish sets (after the join). */
/* A cap on the STR pool bytes one gather copies, shared by its tasks:
 * once spent, a copy fails (`limit`) and the gather is abandoned. */
typedef struct {
    _Atomic(int64_t) left;
} gather_budget_t;

typedef struct {
    ray_t*  out;
    ray_t*  pool;
    gather_budget_t* budget;   /* NULL: no cap */
    uint8_t ow;          /* SYM: the output's width class */
    bool    nulls;       /* a null was written: HAS_NULLS at the finish */
} gather_acc_t;

static ray_t* acc_open(gather_acc_t* a, const ray_col_src_t* src, int64_t n) {
    memset(a, 0, sizeof *a);
    if (src->type == RAY_LIST) return ray_error("nyi", "gather: LIST source");
    if (src->type == RAY_SYM)
        /* a parted source's own width is not authoritative (segments may
         * differ): the widest segment's, as agg_src_standin sizes it */
        a->ow = src->parted ? parted_sym_width(src->obj) : (uint8_t)(src->attrs & RAY_SYM_W_MASK);
    ray_t* v = src->type == RAY_SYM ? ray_sym_vec_new(a->ow, n > 0 ? n : 1) : ray_vec_new(src->type, n > 0 ? n : 1);
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
    v->len = n;
    a->out = v;
    return NULL;
}

/* The partial result, its pool and nothing else: the domain is retained
 * only at the finish. */
static void acc_abort(gather_acc_t* a) {
    if (a->out) ray_release(a->out);
    if (a->pool) ray_release(a->pool);
    a->out = a->pool = NULL;
}

/* Copy len bytes into the result's pool: their offset in *off.  The pool
 * is created and grown as ray_str_vec_append's (ray_str_pool_reserve);
 * `range` when it would cross UINT32_MAX, as for any STR pool. */
static ray_t* acc_pool_put(gather_acc_t* a, const char* p, uint32_t len, uint32_t* off) {
    if (a->budget &&
        atomic_fetch_sub_explicit(&a->budget->left, (int64_t)len, memory_order_relaxed) < (int64_t)len)
        return ray_error("limit", "gather: past its byte budget");
    int64_t at;
    ray_err_t pe = ray_str_pool_reserve(&a->pool, len, &at);
    if (pe == RAY_ERR_RANGE)
        return ray_error("range", "gather: STR pool exceeds %lld bytes", (long long)UINT32_MAX);
    if (pe != RAY_OK) return ray_error("oom", NULL);
    memcpy((char*)ray_data(a->pool) + at, p, len);
    a->pool->len = at + (int64_t)len;
    *off = (uint32_t)at;
    return NULL;
}

/* The type's null sentinel at output position pos, as ray_vec_set_null
 * writes it for the fixed-width types a view can carry nulls in; the
 * HAS_NULLS bit waits for the finish (a.nulls). */
static void acc_null(gather_acc_t* a, int64_t pos) {
    void* p = ray_data(a->out);
    switch (a->out->type) {
    case RAY_F64:                               ((double*)p)[pos]  = NULL_F64; break;
    case RAY_F32:                               ((float*)p)[pos]   = NULL_F32; break;
    case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:           ((int64_t*)p)[pos] = NULL_I64; break;
    case RAY_I32: case RAY_DATE: case RAY_TIME: ((int32_t*)p)[pos] = NULL_I32; break;
    case RAY_I16:                               ((int16_t*)p)[pos] = NULL_I16; break;
    case RAY_GUID:                              memset((uint8_t*)p + pos * 16, 0, 16); break;
    default: return;                            /* not nullable (BOOL, U8): as ray_vec_set_null */
    }
    a->nulls = true;
}

/* Elements [i, i + cnt) of view `v` to output positions [pos, pos + cnt),
 * as generation 0's gather leaves them: STR descriptors rebuilt over the
 * result's pool (as ray_str_vec_append builds them), SYM ids written as
 * logical values at the output width, nulls under the view's may_null as
 * ray_vec_set_null writes them (SYM and STR nulls are in-band and always
 * tested, as ray_vec_may_have_nulls has it). */
static ray_t* acc_put(gather_acc_t* a, const ray_col_range_t* v, int64_t i, int64_t pos, int64_t cnt) {
    ray_t* o = a->out;
    if (v->type == RAY_STR) {
        const ray_str_t* sv = (const ray_str_t*)v->data;
        ray_str_t* d = (ray_str_t*)ray_data(o);
        for (int64_t k = 0; k < cnt; k++) {
            const ray_str_t* s = &sv[i + k];
            ray_str_t e;
            memset(&e, 0, sizeof e);
            e.len = s->len;
            if (s->len == 0) {
                a->nulls = true;
            } else if (ray_str_is_inline(s)) {
                memcpy(e.data, s->data, s->len);
            } else {
                /* the view's pool lives until the next read: copy now */
                const char* p = v->str_pool + s->pool_off;
                uint32_t off = 0;   /* set by acc_pool_put on success; gcc -O1 cannot see it */
                ray_t* err = acc_pool_put(a, p, s->len, &off);
                if (err) return err;
                memcpy(e.prefix, p, 4);
                e.pool_off = off;
                /* a nonzero cached hash is the content hash (every builder
                 * and loader keeps it so, col.c / enccol.c): reused, else
                 * computed as ray_str_vec_append computes it */
                e.hash32 = s->hash32;
                e.hash32 = ray_str_t_hash32(&e, (const char*)ray_data(a->pool));
            }
            d[pos + k] = e;
        }
        return NULL;
    }
    if (v->type == RAY_SYM) {
        uint8_t vw = v->attrs & RAY_SYM_W_MASK;
        void* d = ray_data(o);
        if (vw == a->ow) {
            uint8_t esz = ray_sym_elem_size(RAY_SYM, v->attrs);
            memcpy((char*)d + (size_t)pos * esz, (const char*)v->data + (size_t)i * esz, (size_t)cnt * esz);
        }
        uint64_t lim = a->ow == RAY_SYM_W8 ? UINT8_MAX : a->ow == RAY_SYM_W16 ? UINT16_MAX
                     : a->ow == RAY_SYM_W32 ? UINT32_MAX : UINT64_MAX;
        for (int64_t k = 0; k < cnt; k++) {
            uint64_t id = (uint64_t)ray_read_sym(v->data, i + k, RAY_SYM, v->attrs);
            if (id == 0) a->nulls = true;
            if (vw == a->ow) continue;
            if (id > lim)    /* the width scan said every segment fits */
                return ray_error("corrupt", "gather: symbol id %llu above its width class", (unsigned long long)id);
            ray_write_sym(d, pos + k, id, RAY_SYM, o->attrs);
        }
        return NULL;
    }
    uint8_t esz = ray_sym_elem_size(v->type, v->attrs);
    memcpy((char*)ray_data(o) + (size_t)pos * esz, (const char*)v->data + (size_t)i * esz, (size_t)cnt * esz);
    if (v->may_null)
        for (int64_t k = 0; k < cnt; k++)
            if (ray_raw_is_null(v->type, v->attrs, v->data, i + k)) acc_null(a, pos + k);
    return NULL;
}

/* A partial vector: view elements base + li[q] (li16 or li64, whichever is
 * not NULL), q in [0, cnt), to output positions [pos, pos + cnt).  A
 * fixed-width view (SYM at the output's width included) is copied by one
 * width-specialised loop, then its nulls are rewritten as acc_put rewrites
 * them; STR and widened SYM go element by element through acc_put. */
#define ACC_LIST_COPY(IX) do {                                                                       \
        switch (esz) {                                                                               \
        case 1: for (int64_t q = 0; q < cnt; q++) d[q] = sd[(IX)]; break;                            \
        case 2: for (int64_t q = 0; q < cnt; q++) memcpy(d + q * 2, sd + (IX) * 2, 2); break;        \
        case 4: for (int64_t q = 0; q < cnt; q++) memcpy(d + q * 4, sd + (IX) * 4, 4); break;        \
        case 8: for (int64_t q = 0; q < cnt; q++) memcpy(d + q * 8, sd + (IX) * 8, 8); break;        \
        default: for (int64_t q = 0; q < cnt; q++) memcpy(d + q * esz, sd + (IX) * esz, esz); break; \
        }                                                                                            \
    } while (0)
static ray_t* acc_put_list(gather_acc_t* a, const ray_col_range_t* v, int64_t base, const uint16_t* li16,
                           const int64_t* li64, int64_t cnt, int64_t pos) {
    if (v->type == RAY_STR || (v->type == RAY_SYM && (v->attrs & RAY_SYM_W_MASK) != a->ow)) {
        for (int64_t q = 0; q < cnt; q++) {
            ray_t* err = acc_put(a, v, base + (li16 ? (int64_t)li16[q] : li64[q]), pos + q, 1);
            if (err) return err;
        }
        return NULL;
    }
    uint8_t esz = ray_sym_elem_size(v->type, v->attrs);
    const char* sd = (const char*)v->data;
    char* d = (char*)ray_data(a->out) + (size_t)pos * esz;
    if (li16) ACC_LIST_COPY(base + (int64_t)li16[q]);
    else      ACC_LIST_COPY(base + li64[q]);
    if (v->type == RAY_SYM) {
        for (int64_t q = 0; q < cnt && !a->nulls; q++)
            if (ray_read_sym(ray_data(a->out), pos + q, RAY_SYM, a->out->attrs) == 0) a->nulls = true;
    } else if (v->may_null) {
        for (int64_t q = 0; q < cnt; q++) {
            int64_t r = base + (li16 ? (int64_t)li16[q] : li64[q]);
            if (ray_raw_is_null(v->type, v->attrs, v->data, r)) acc_null(a, pos + q);
        }
    }
    return NULL;
}
#undef ACC_LIST_COPY

/* Point reads (open decision D2, per codec in Task 10b): a vector holding
 * few enough of the requested rows for its codec (the measured crossovers
 * at enccol.c's batched point reads: RAY_ENC_VEC / 32 FOR_BP, / 16 RLE,
 * CONST, DICT and any vector with a null bitmap, / 128 a RAW vector whose
 * chunk is not yet validated) serves them through
 * ray_col_src_gather_points (the body read once, then one lane unpacked,
 * one code looked up or one run found per row) instead of being decoded
 * whole; callers hand it at most RAY_COL_POINT_ROWS rows and it declines
 * past the codec's limit.  SYM ids come back as ids, bitmap nulls as
 * flags.  A declined read (DELTA_BP, a viewed RAW vector, a plain or
 * materialized source) leaves the vector to the cursor, which decodes it. */
#define GATHER_POINT_ROWS RAY_COL_POINT_ROWS

/* A vector of an encoded STR column holding at most this many of the rows
 * asked for is not decoded: each of those cells is read where the file has
 * it (ray_enccol_str_cell).  A decode of the vector expands every one of
 * its RAY_ENC_VEC strings to reach them. */
#define GATHER_STR_POINT_ROWS (RAY_ENC_VEC / 32)

/* One string into output position pos, as acc_put leaves a cell: inline,
 * or in the result's pool with its prefix and hash. */
static ray_t* acc_str(gather_acc_t* a, int64_t pos, const char* p, uint32_t len) {
    ray_str_t e;
    memset(&e, 0, sizeof e);
    e.len = len;
    if (len == 0) {
        a->nulls = true;
    } else if (len <= RAY_STR_INLINE_MAX) {
        memcpy(e.data, p, len);
    } else {
        uint32_t off = 0;
        ray_t* err = acc_pool_put(a, p, len, &off);
        if (err) return err;
        memcpy(e.prefix, p, 4);
        e.pool_off = off;
        e.hash32 = ray_str_t_hash32(&e, (const char*)ray_data(a->pool));
    }
    ((ray_str_t*)ray_data(a->out))[pos] = e;
    return NULL;
}

/* rows[0, n), all in one vector of an encoded STR source, read cell by cell
 * into the output positions at[0, n) (or base, base + 1, ... when at is
 * NULL).  *served false when the source declines (a plain or materialized
 * segment): nothing the caller cannot write again was written. */
static ray_t* gather_str_points(ray_col_src_t* src, const int64_t* rows, int64_t n, gather_acc_t* a,
                                const int64_t* at, int64_t base, bool* served) {
    uint8_t stack[512];
    ray_enc_cellbuf_t b = { .p = stack, .cap = sizeof stack, .heap = false };
    ray_t* err = NULL;
    *served = true;
    for (int64_t q = 0; q < n && !err && *served; q++) {
        const char* p; uint32_t len;
        int pr = ray_col_src_str_point(src, rows[q], &b, &p, &len, &err);
        if (pr == 0) *served = false;
        else if (pr > 0) err = acc_str(a, at ? at[q] : base + q, p, len);
    }
    if (b.heap) ray_free_raw(b.p);
    return err;
}

/* The source's values can be point-read: an encoded integer, temporal or
 * SYM column. */
static bool gather_point_src(const ray_col_src_t* src) {
    if (!ray_col_src_encoded(src)) return false;
    switch (src->type) {
    case RAY_I64: case RAY_I32: case RAY_I16: case RAY_U8: case RAY_BOOL:
    case RAY_DATE: case RAY_TIME: case RAY_TIMESPAN: case RAY_TIMESTAMP: case RAY_SYM: return true;
    default: return false;
    }
}

/* A point-served value at output position pos: a bitmap null as acc_null
 * writes it; a SYM id written at the output width (checked against it, as
 * acc_put checks a widened id), id 0 noted as the null it is. */
static inline ray_t* acc_point(gather_acc_t* a, int64_t pos, int64_t x, bool null) {
    if (null) { acc_null(a, pos); return NULL; }
    void* d = ray_data(a->out);
    if (a->out->type == RAY_SYM) {
        uint64_t lim = a->ow == RAY_SYM_W8 ? UINT8_MAX : a->ow == RAY_SYM_W16 ? UINT16_MAX
                     : a->ow == RAY_SYM_W32 ? UINT32_MAX : UINT64_MAX;
        if ((uint64_t)x > lim)
            return ray_error("corrupt", "gather: symbol id %llu above its width class", (unsigned long long)x);
        if (x == 0) a->nulls = true;
    }
    switch (ray_sym_elem_size(a->out->type, a->out->attrs)) {
    case 1:  ((uint8_t*)d)[pos]  = (uint8_t)x;  break;
    case 2:  ((int16_t*)d)[pos]  = (int16_t)x;  break;
    case 4:  ((int32_t*)d)[pos]  = (int32_t)x;  break;
    default: ((int64_t*)d)[pos]  = x;           break;
    }
    return NULL;
}

static ray_t* acc_finish(gather_acc_t* a, const ray_col_src_t* src, ray_t** out) {
    ray_t* o = a->out;
    if (a->pool) { o->str_pool = a->pool; a->pool = NULL; }   /* the result's own pool */
    if (a->nulls) o->attrs |= RAY_ATTR_HAS_NULLS;
    if (src->type == RAY_SYM && src->dom && src->dom != ray_sym_runtime_domain()) {
        ray_sym_domain_retain(src->dom);                     /* the agg_src_standin pattern */
        o->sym_domain = src->dom;
    }
    a->out = NULL;
    *out = o;
    return NULL;
}

/* Positions 0..n) ordered by ids[pos], stable (repeated ids keep their
 * input order): an LSD radix sort, 11-bit digits over the bits of
 * max_id.  Ids are checked to lie in [0, max_id] by the caller. */
#define GATHER_RADIX_BITS 11
static ray_t* gather_order(const int64_t* ids, int64_t n, int64_t max_id, int64_t** out) {
    int64_t* ord = (int64_t*)ray_alloc_raw((size_t)n * sizeof(int64_t));
    int64_t* tmp = (int64_t*)ray_alloc_raw((size_t)n * sizeof(int64_t));
    if (!ord || !tmp) { ray_free_raw(ord); ray_free_raw(tmp); return ray_error("oom", "gather order"); }
    for (int64_t k = 0; k < n; k++) ord[k] = k;
    int bits = 0;
    while (bits < 63 && ((uint64_t)max_id >> bits) != 0) bits++;
    int64_t cnt[1 << GATHER_RADIX_BITS];
    for (int sh = 0; sh < bits; sh += GATHER_RADIX_BITS) {
        memset(cnt, 0, sizeof cnt);
        for (int64_t k = 0; k < n; k++) cnt[((uint64_t)ids[k] >> sh) & ((1u << GATHER_RADIX_BITS) - 1)]++;
        int64_t sum = 0;
        for (int d = 0; d < (1 << GATHER_RADIX_BITS); d++) { int64_t c = cnt[d]; cnt[d] = sum; sum += c; }
        for (int64_t k = 0; k < n; k++) {
            int64_t p = ord[k];
            tmp[cnt[((uint64_t)ids[p] >> sh) & ((1u << GATHER_RADIX_BITS) - 1)]++] = p;
        }
        int64_t* sw = ord; ord = tmp; tmp = sw;
    }
    ray_free_raw(tmp);
    *out = ord;
    return NULL;
}

/* ray_col_gather_rows' work: decode-order positions [k0, k1) (ord NULL:
 * the ids in order, positions themselves) through one cursor. */
static ray_t* grows_range(ray_col_src_t* src, const int64_t* ids, const int64_t* ord, int64_t k0, int64_t k1,
                          gather_acc_t* a, ray_col_cursor_t* cur, bool point) {
    ray_t* err = NULL;
    const int64_t n = k1;
    for (int64_t k = k0; k < n && !err; ) {
        int64_t pos = ord ? ord[k] : k, r = ids[pos];
        int64_t vlo, vhi;
        if (src->type == RAY_STR && ray_col_src_vec_span(src, r, &vlo, &vhi)) {
            /* the ids inside r's vector: few are read cell by cell */
            int64_t j = k + 1;
            while (j < n && j - k <= GATHER_STR_POINT_ROWS && ids[ord ? ord[j] : j] < vhi &&
                   ids[ord ? ord[j] : j] >= vlo) j++;
            if (j - k <= GATHER_STR_POINT_ROWS) {
                int64_t rows[GATHER_STR_POINT_ROWS], at[GATHER_STR_POINT_ROWS];
                for (int64_t q = k; q < j; q++) { at[q - k] = ord ? ord[q] : q; rows[q - k] = ids[at[q - k]]; }
                bool served;
                // cppcheck-suppress uninitvar // rows and at are filled for [k, j) just above, and j > k
                if ((err = gather_str_points(src, rows, j - k, a, at, 0, &served)) != NULL) break;
                if (served) { k = j; continue; }       /* declined: the cursor reads the vector */
            }
        }
        if (point && ray_col_src_vec_span(src, r, &vlo, &vhi)) {
            /* the ids inside r's vector, in decode order: few are point-read */
            int64_t j = k + 1;
            while (j < n && j - k <= GATHER_POINT_ROWS && ids[ord ? ord[j] : j] < vhi) j++;
            if (j - k <= GATHER_POINT_ROWS) {
                int64_t rows[GATHER_POINT_ROWS], x[GATHER_POINT_ROWS];
                uint8_t nul[GATHER_POINT_ROWS];
                const int64_t* rp = ids + k;     /* in order: the ids themselves */
                if (ord) { for (int64_t q = k; q < j; q++) rows[q - k] = ids[ord[q]]; rp = rows; }
                // cppcheck-suppress uninitvar // rp is ids + k, or rows filled for [k, j) just above
                int pr = ray_col_src_gather_points(src, rp, j - k, x, nul, &err);
                if (pr < 0) break;
                if (pr > 0) {                    /* every row of the vector served */
                    for (int64_t q = k; q < j && !err; q++) err = acc_point(a, ord ? ord[q] : q, x[q - k], nul[q - k]);
                    k = j;
                    continue;
                }                                /* declined: the cursor reads the vector */
            }
        }
        const ray_col_range_t* v;
        if ((err = ray_col_cursor_at(cur, r, &v)) != NULL) break;
        int64_t end = v->start + v->n;
        if (!ord) {                              /* in order: the view's ids are one copy */
            int64_t j = k + 1;
            bool run = true;                     /* every step +1: one run, no repeats */
            for (; j < n && ids[j] < end; j++) run = run && ids[j] == ids[j - 1] + 1;
            err = run ? acc_put(a, v, ids[k] - v->start, k, j - k)
                      : acc_put_list(a, v, -v->start, NULL, ids + k, j - k, k);
            k = j;
            continue;
        }
        for (; k < n && !err; k++) {
            pos = ord[k];
            r = ids[pos];
            if (r >= end) break;
            err = acc_put(a, v, r - v->start, pos, 1);
        }
    }
    return err;
}

static ray_t* grows_par(ray_col_src_t* src, const int64_t* ids, int64_t n, ray_pool_t* pool, gather_acc_t* a, bool point);

/* An encoded gather's work follows the vectors its rows fall in, each read
 * through its codec, not the rows it keeps: a few thousand rows spread over
 * a table touch most of its vectors.  So the pool is used when the rows
 * reach RAY_PARALLEL_THRESHOLD, as for a plain gather, or when they fall in
 * at least GATHER_PAR_VECS vectors (RAY_MORSEL_ELEMS rows each), the vector
 * count that threshold stands for.  A STR column is gathered by vectors only
 * from the threshold, as before: each task grows its own string pool and the
 * pools are copied into one, so below it the pool would hold the gathered
 * strings about three times over, where a column of another type holds no
 * more than its tasks' decoded vectors. */
#define GATHER_PAR_VECS (RAY_PARALLEL_THRESHOLD / RAY_MORSEL_ELEMS)

/* Ascending ids fall in at least GATHER_PAR_VECS distinct vectors: counted
 * until it is reached. */
static bool grows_wide(const int64_t* ids, int64_t n) {
    int64_t vecs = 0, last = -1;
    for (int64_t k = 0; k < n; k++) {
        int64_t v = ids[k] / RAY_MORSEL_ELEMS;
        if (v != last && ++vecs >= GATHER_PAR_VECS) return true;
        last = v;
    }
    return false;
}

/* At least GATHER_PAR_VECS of the selection's segments hold a row: eight
 * flags per load, counted until it is reached. */
static bool gsel_wide(const uint8_t* flags, int64_t nseg) {
    int64_t vecs = 0, s = 0;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    for (; s + 8 <= nseg; s += 8) {
        uint64_t w;
        memcpy(&w, flags + s, 8);
        if (!w) continue;
        /* one bit per non-zero byte */
        w = (w | (w >> 4)) & 0x0f0f0f0f0f0f0f0fULL;
        w = (w | (w >> 2)) & 0x0303030303030303ULL;
        w = (w | (w >> 1)) & 0x0101010101010101ULL;
        if ((vecs += __builtin_popcountll(w)) >= GATHER_PAR_VECS) return true;
    }
#endif
    for (; s < nseg; s++)
        if (flags[s] != RAY_SEL_NONE && ++vecs >= GATHER_PAR_VECS) return true;
    return false;
}

ray_t* ray_col_gather_rows(ray_col_src_t* src, const int64_t* ids, int64_t n, ray_t** out) {
    *out = NULL;
    if (n < 0) return ray_error("range", "gather: %lld rows", (long long)n);
    bool sorted = true;
    for (int64_t k = 0; k < n; k++) {
        if (ids[k] < 0 || ids[k] >= src->len)
            return ray_error("range", "gather: row %lld of %lld", (long long)ids[k], (long long)src->len);
        if (k && ids[k] < ids[k - 1]) sorted = false;
    }
    gather_acc_t a;
    ray_t* err = acc_open(&a, src, n);
    if (err) return err;
    const bool point = gather_point_src(src);
    /* ascending ids, many of them: pool tasks over position ranges, each
     * with its own cursor, writing its own output positions */
    ray_pool_t* pool = ray_pool_get();
    if (sorted && (ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD) ||
                   (src->type != RAY_STR && ray_pool_par_dispatch_ok(pool, n, GATHER_PAR_VECS) &&
                    grows_wide(ids, n)))) {
        err = grows_par(src, ids, n, pool, &a, point);
        if (err) { acc_abort(&a); return err; }
        return acc_finish(&a, src, out);
    }
    /* the decode schedule: positions in id order, so the cursor keeps its
     * view while the ids stay inside it and each touched vector (segment
     * local for a parted source) is range-read once; each value still goes
     * to its own output position */
    int64_t* ord = NULL;
    if (!sorted && (err = gather_order(ids, n, src->len - 1, &ord)) != NULL) { acc_abort(&a); return err; }
    ray_col_fixed_t fixed;                       /* the decode vector on the stack (P2 17i) */
    ray_col_cursor_t cur;
    ray_col_cursor_init_lent(&cur, src, &fixed);
    err = grows_range(src, ids, ord, 0, n, &a, &cur, point);
    ray_col_cursor_free(&cur);
    ray_free_raw(ord);
    if (err) { acc_abort(&a); return err; }
    return acc_finish(&a, src, out);
}

/* ray_col_gather_sel's work: segments [s0, s1) of the selection, the
 * first written at output position pos, through one task's cursor. */
typedef struct {
    ray_col_src_t*  src;
    const uint8_t*  flags;    /* NULL: every segment ALL */
    const uint32_t* offs;
    const uint16_t* idx;
    bool            point;    /* gather_point_src: few-row segments are point-read */
    int64_t         end;      /* the last segment ends here: the source end, or a span's */
} gsel_in_t;

/* The first segment in [s, s1) whose flag is not RAY_SEL_NONE (0), else
 * s1: eight flags per load, so a sparse selection's long runs of empty
 * segments cost a load per eight (every column's gather walks them). */
_Static_assert(RAY_SEL_NONE == 0, "gsel_next skips empty segments as zero bytes");
static inline int64_t gsel_next(const uint8_t* flags, int64_t s, int64_t s1) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    for (; s + 8 <= s1; s += 8) {
        uint64_t w;
        memcpy(&w, flags + s, 8);
        if (w) return s + (__builtin_ctzll(w) >> 3);   /* little-endian: the lowest set byte */
    }
#endif
    while (s < s1 && flags[s] == RAY_SEL_NONE) s++;
    return s;
}

static ray_t* gsel_range(const gsel_in_t* in, gather_acc_t* a, ray_col_cursor_t* cur,
                         int64_t s0, int64_t s1, int64_t pos) {
    ray_col_src_t* src = in->src;
    ray_t* err = NULL;
    for (int64_t s = s0; s < s1 && !err; s++) {
        if (in->flags && (s = gsel_next(in->flags, s, s1)) >= s1) break;   /* the vectors are never read */
        uint8_t f = in->flags ? in->flags[s] : RAY_SEL_ALL;
        int64_t lo = s * RAY_MORSEL_ELEMS;
        int64_t hi = lo + RAY_MORSEL_ELEMS < in->end ? lo + RAY_MORSEL_ELEMS : in->end;
        if (f == RAY_SEL_ALL) {
            /* a segment may span two views (a parted segment boundary) */
            for (int64_t r = lo; r < hi && !err; ) {
                const ray_col_range_t* v;
                if ((err = ray_col_cursor_at(cur, r, &v)) != NULL) break;
                int64_t end = v->start + v->n < hi ? v->start + v->n : hi;
                err = acc_put(a, v, r - v->start, pos, end - r);
                pos += end - r;
                r = end;
            }
            continue;
        }
        uint32_t k0 = in->offs[s], k1 = in->offs[s + 1];
        for (uint32_t k = k0; k < k1; k++)
            if (in->idx[k] >= hi - lo)
                return ray_error("corrupt", "gather: selection row %lld past its segment", (long long)(lo + in->idx[k]));
        uint32_t k = k0;
        if (in->point && k1 - k0 <= GATHER_POINT_ROWS) {
            /* few rows: point reads of each vector they fall in (a parted
             * segment boundary may split them; the segment's rows bound
             * each vector's share), a declined vector left to the cursor */
            int64_t rows[GATHER_POINT_ROWS], x[GATHER_POINT_ROWS];
            uint8_t nul[GATHER_POINT_ROWS];
            while (k < k1 && !err) {
                int64_t vlo, vhi;
                if (!ray_col_src_vec_span(src, lo + in->idx[k], &vlo, &vhi)) break;
                uint32_t j = k;
                for (; j < k1 && lo + in->idx[j] < vhi; j++) rows[j - k] = lo + in->idx[j];
                int pr = ray_col_src_gather_points(src, rows, j - k, x, nul, &err);
                if (pr <= 0) break;
                for (uint32_t q = k; q < j && !err; q++) err = acc_point(a, pos++, x[q - k], nul[q - k]);
                k = j;
            }
            if (err) break;
        }
        while (k < k1 && !err) {
            int64_t vlo, vhi;
            if (src->type == RAY_STR && ray_col_src_vec_span(src, lo + in->idx[k], &vlo, &vhi)) {
                /* few rows of this vector: each cell read where it lies */
                uint32_t j = k + 1;
                while (j < k1 && j - k <= GATHER_STR_POINT_ROWS && lo + in->idx[j] < vhi) j++;
                if (j - k <= GATHER_STR_POINT_ROWS) {
                    int64_t rows[GATHER_STR_POINT_ROWS];
                    for (uint32_t q = k; q < j; q++) rows[q - k] = lo + in->idx[q];
                    bool served;
                    // cppcheck-suppress uninitvar // rows is filled for [k, j) just above, and j > k
                    if ((err = gather_str_points(src, rows, j - k, a, NULL, pos, &served)) != NULL) break;
                    if (served) { pos += j - k; k = j; continue; }   /* declined: the cursor reads the vector */
                }
            }
            const ray_col_range_t* v;
            if ((err = ray_col_cursor_at(cur, lo + in->idx[k], &v)) != NULL) break;
            int64_t end = v->start + v->n;
            uint32_t j = k + 1;
            /* a rowsel's indices ascend inside a segment (engine-built),
             * so a view's run never starts before the view */
            while (j < k1 && lo + in->idx[j] < end) { assert(in->idx[j] > in->idx[j - 1]); j++; }
            err = acc_put_list(a, v, lo - v->start, in->idx + k, NULL, j - k, pos);
            pos += j - k;
            k = j;
        }
    }
    return err;
}

/* The parallel form: task t gathers segments [t * spt, (t + 1) * spt) at
 * output position pos0[t] (the selection's own counts, summed before the
 * dispatch) into its own accumulator over the shared output; failures go
 * to the envelope keyed by the task's first row. */
typedef struct {
    gsel_in_t        in;
    int64_t          s_base;   /* task t starts at segment s_base + t * spt */
    int64_t          nseg, spt;
    const int64_t*   pos0;
    gather_acc_t*    acc;
    ray_scan_fail_t  fail;
} gsel_par_t;

static void gsel_task(void* ctxp, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    gsel_par_t* c = (gsel_par_t*)ctxp;
    for (int64_t t = start; t < end; t++) {
        int64_t s0 = c->s_base + t * c->spt, s1 = s0 + c->spt < c->nseg ? s0 + c->spt : c->nseg;
        int64_t key = s0 * RAY_MORSEL_ELEMS;
        if (ray_scan_fail_skip(&c->fail, key)) continue;
        ray_col_fixed_t fixed;                   /* the task's decode vector on its stack */
        ray_col_cursor_t cur;
        ray_col_cursor_init_lent(&cur, c->in.src, &fixed);
        ray_t* err = gsel_range(&c->in, &c->acc[t], &cur, s0, s1, c->pos0[t]);
        ray_col_cursor_free(&cur);
        if (err) ray_scan_fail_note(&c->fail, key, err);
    }
}

/* Task pools appended in task order (row order) into one pool: each task's
 * pooled descriptors (output positions [pos0[t], pos0[t + 1])) move by the
 * bytes before them.  `range` when the whole would pass UINT32_MAX. */
static ray_t* gsel_merge_pools(gather_acc_t* acc, int64_t ntask, const int64_t* pos0, gather_acc_t* a) {
    int64_t total = 0, first = -1, users = 0;
    for (int64_t t = 0; t < ntask; t++)
        if (acc[t].pool) { total += acc[t].pool->len; users++; if (first < 0) first = t; }
    if (!users) return NULL;
    /* one pool: adopted as is (nothing before it, nothing to move) */
    if (users == 1) { a->pool = acc[first].pool; acc[first].pool = NULL; return NULL; }
    int64_t at;
    ray_err_t pe = ray_str_pool_reserve(&a->pool, (size_t)total, &at);
    if (pe == RAY_ERR_RANGE)
        return ray_error("range", "gather: STR pool exceeds %lld bytes", (long long)UINT32_MAX);
    if (pe != RAY_OK) return ray_error("oom", NULL);
    ray_str_t* d = (ray_str_t*)ray_data(a->out);
    int64_t b = at;
    for (int64_t t = 0; t < ntask; t++) {
        if (!acc[t].pool) continue;
        memcpy((char*)ray_data(a->pool) + b, ray_data(acc[t].pool), (size_t)acc[t].pool->len);
        if (b)
            for (int64_t p = pos0[t]; p < pos0[t + 1]; p++)
                if (d[p].len && !ray_str_is_inline(&d[p])) d[p].pool_off += (uint32_t)b;
        b += acc[t].pool->len;
        ray_release(acc[t].pool);
        acc[t].pool = NULL;
    }
    a->pool->len = b;
    return NULL;
}

/* The parallel row-list gather (ascending ids): task t gathers positions
 * [n t / T, n (t + 1) / T) into its own accumulator over the shared
 * output, failures noted keyed by the task's first id, STR pools merged in
 * position order as the selection gather merges them. */
typedef struct {
    ray_col_src_t*   src;
    const int64_t*   ids;
    const int64_t*   pos0;     /* [tasks + 1] */
    gather_acc_t*    acc;
    bool             point;
    ray_scan_fail_t  fail;
} grows_par_t;

static void grows_task(void* ctxp, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    grows_par_t* c = (grows_par_t*)ctxp;
    for (int64_t t = start; t < end; t++) {
        int64_t k0 = c->pos0[t], k1 = c->pos0[t + 1];
        if (k0 >= k1) continue;
        int64_t key = c->ids[k0];
        if (ray_scan_fail_skip(&c->fail, key)) continue;
        ray_col_fixed_t fixed;                   /* the task's decode vector on its stack */
        ray_col_cursor_t cur;
        ray_col_cursor_init_lent(&cur, c->src, &fixed);
        ray_t* err = grows_range(c->src, c->ids, NULL, k0, k1, &c->acc[t], &cur, c->point);
        ray_col_cursor_free(&cur);
        if (err) ray_scan_fail_note(&c->fail, key, err);
    }
}

static ray_t* grows_par(ray_col_src_t* src, const int64_t* ids, int64_t n, ray_pool_t* pool, gather_acc_t* a, bool point) {
    int64_t ntask = (int64_t)ray_pool_total_workers(pool) * 4;
    if (ntask > (int64_t)RAY_POOL_INIT_TASKS) ntask = RAY_POOL_INIT_TASKS;
    int64_t* pos0 = (int64_t*)ray_alloc_raw((size_t)(ntask + 1) * sizeof(int64_t));
    gather_acc_t* acc = (gather_acc_t*)ray_calloc_raw((size_t)ntask * sizeof(gather_acc_t));
    if (!pos0 || !acc) { ray_free_raw(pos0); ray_free_raw(acc); return ray_error("oom", "gather tasks"); }
    for (int64_t t = 0; t <= ntask; t++) pos0[t] = n * t / ntask;
    grows_par_t c = { .src = src, .ids = ids, .pos0 = pos0, .acc = acc, .point = point };
    for (int64_t t = 0; t < ntask; t++) { acc[t].out = a->out; acc[t].ow = a->ow; }
    ray_scan_fail_init(&c.fail);
    atomic_fetch_add_explicit(&g_par_gathers, 1, memory_order_relaxed);
    ray_pool_dispatch_n(pool, grows_task, &c, (uint32_t)ntask);
    ray_t* err = ray_scan_fail_finish(&c.fail, pool);
    for (int64_t t = 0; t < ntask; t++) a->nulls |= acc[t].nulls;
    if (!err) err = gsel_merge_pools(acc, ntask, pos0, a);
    for (int64_t t = 0; t < ntask; t++) if (acc[t].pool) ray_release(acc[t].pool);
    ray_free_raw(pos0);
    ray_free_raw(acc);
    return err;
}

ray_t* ray_col_gather_sel(ray_col_src_t* src, ray_t* sel, ray_t** out) {
    *out = NULL;
    ray_rowsel_t* m = sel ? ray_rowsel_meta(sel) : NULL;
    if (m && m->nrows != src->len)
        return ray_error("length", "gather: selection of %lld rows over %lld", (long long)m->nrows, (long long)src->len);
    int64_t n = m ? m->total_pass : src->len;
    gather_acc_t a;
    ray_t* err = acc_open(&a, src, n);
    if (err) return err;
    int64_t nseg = m ? (int64_t)m->n_segs : (src->len + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS;
    gsel_in_t in = { .src = src, .flags = sel ? ray_rowsel_flags(sel) : NULL,
                     .offs = sel ? ray_rowsel_offsets(sel) : NULL, .idx = sel ? ray_rowsel_idx(sel) : NULL,
                     .point = gather_point_src(src), .end = src->len };
    /* the tasks: the pool's grain of segments each, at most the ring's
     * initial capacity of them; one runs here when the pool cannot help */
    ray_pool_t* pool = ray_pool_get();
    int64_t spt = RAY_DISPATCH_MORSELS;
    while ((nseg + spt - 1) / spt > (int64_t)RAY_POOL_INIT_TASKS) spt *= 2;
    bool par = ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD) ||
               (in.flags && src->type != RAY_STR && ray_pool_par_dispatch_ok(pool, n, GATHER_PAR_VECS) &&
                gsel_wide(in.flags, nseg));
    /* a selection below the threshold is sparse: its segments go in
     * runs, four tasks a worker, not one task per pool grain */
    if (par && n < RAY_PARALLEL_THRESHOLD)
        while ((nseg + spt - 1) / spt > (int64_t)ray_pool_total_workers(pool) * 4) spt *= 2;
    int64_t ntask = par ? (nseg + spt - 1) / spt : 1;
    if (ntask <= 1) { ntask = 1; spt = nseg; }
    /* each task's first output position, from the selection's counts:
     * checked against total_pass before anything is written */
    int64_t pos0_one[2];
    int64_t* pos0 = ntask > 1 ? (int64_t*)ray_alloc_raw((size_t)(ntask + 1) * sizeof(int64_t)) : pos0_one;
    gather_acc_t* acc = ntask > 1 ? (gather_acc_t*)ray_calloc_raw((size_t)ntask * sizeof(gather_acc_t)) : NULL;
    if (!pos0 || (ntask > 1 && !acc)) {
        if (pos0 != pos0_one) ray_free_raw(pos0);
        ray_free_raw(acc);
        acc_abort(&a);
        return ray_error("oom", "gather tasks");
    }
    int64_t cum = 0;
    /* task by task, the empty segments skipped eight at a time (a
     * division or a test per segment cost more than a sparse gather:
     * every column's gather walks every segment) */
    for (int64_t t = 0; t < ntask && !err; t++) {
        pos0[t] = cum;
        const int64_t s1 = (t + 1) * spt < nseg ? (t + 1) * spt : nseg;
        for (int64_t s = t * spt; s < s1 && !err; s++) {
            if (in.flags && (s = gsel_next(in.flags, s, s1)) >= s1) break;
            uint8_t f = in.flags ? in.flags[s] : RAY_SEL_ALL;
            int64_t lo = s * RAY_MORSEL_ELEMS;
            int64_t hi = lo + RAY_MORSEL_ELEMS < src->len ? lo + RAY_MORSEL_ELEMS : src->len;
            /* the rows this segment adds, checked before any is written */
            int64_t add = f == RAY_SEL_ALL ? hi - lo : (int64_t)in.offs[s + 1] - (int64_t)in.offs[s];
            if (add < 0 || add > n - cum)
                err = ray_error("corrupt", "gather: selection holds more rows than its %lld", (long long)n);
            else
                cum += add;
        }
    }
    pos0[ntask] = cum;
    if (!err && cum != n)
        err = ray_error("corrupt", "gather: selection holds %lld rows, says %lld", (long long)cum, (long long)n);
    if (!err && ntask == 1) {
        ray_col_fixed_t fixed;                   /* the decode vector on the stack (P2 17i) */
        ray_col_cursor_t cur;
        ray_col_cursor_init_lent(&cur, src, &fixed);
        err = gsel_range(&in, &a, &cur, 0, nseg, 0);
        ray_col_cursor_free(&cur);
    } else if (!err) {
        gsel_par_t c = { .in = in, .nseg = nseg, .spt = spt, .pos0 = pos0, .acc = acc };
        for (int64_t t = 0; t < ntask; t++) { acc[t].out = a.out; acc[t].ow = a.ow; }
        ray_scan_fail_init(&c.fail);
        atomic_fetch_add_explicit(&g_par_gathers, 1, memory_order_relaxed);
        ray_pool_dispatch_n(pool, gsel_task, &c, (uint32_t)ntask);
        err = ray_scan_fail_finish(&c.fail, pool);
        for (int64_t t = 0; t < ntask; t++) a.nulls |= acc[t].nulls;
        if (!err) err = gsel_merge_pools(acc, ntask, pos0, &a);
        for (int64_t t = 0; t < ntask; t++) if (acc[t].pool) ray_release(acc[t].pool);
    }
    if (pos0 != pos0_one) ray_free_raw(pos0);
    ray_free_raw(acc);
    if (err) { acc_abort(&a); return err; }
    return acc_finish(&a, src, out);
}

static ray_t* gather_span(ray_col_src_t* src, int64_t lo, int64_t hi, gather_budget_t* budget, ray_t** out) {
    *out = NULL;
    if (lo < 0 || hi < lo || hi > src->len || lo % RAY_MORSEL_ELEMS)
        return ray_error("range", "gather: rows [%lld, %lld) of %lld", (long long)lo, (long long)hi, (long long)src->len);
    const int64_t n = hi - lo;
    gather_acc_t a;
    ray_t* err = acc_open(&a, src, n);
    if (err) return err;
    a.budget = budget;
    /* the budget counts what ray_enccol_head_put will: the vector, then a
     * STR pool's header and texts, so a gather that finishes is kept */
    if (budget) {
        int64_t fixed = (int64_t)ray_block_size(a.out) + (src->type == RAY_STR ? 32 : 0);
        if (atomic_fetch_sub_explicit(&budget->left, fixed, memory_order_relaxed) < fixed) {
            acc_abort(&a);
            return ray_error("limit", "gather: past its byte budget");
        }
    }
    /* every row of every vector is read: no point reads */
    gsel_in_t in = { .src = src, .end = hi };
    const int64_t s_lo = lo / RAY_MORSEL_ELEMS, s_hi = (hi + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS;
    const int64_t nseg = s_hi - s_lo;
    ray_pool_t* pool = ray_pool_get();
    int64_t spt = RAY_DISPATCH_MORSELS;
    while ((nseg + spt - 1) / spt > (int64_t)RAY_POOL_INIT_TASKS) spt *= 2;
    int64_t ntask = ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD) ? (nseg + spt - 1) / spt : 1;
    if (ntask <= 1) {
        ray_col_fixed_t fixed;                   /* the decode vector on the stack */
        ray_col_cursor_t cur;
        ray_col_cursor_init_lent(&cur, src, &fixed);
        err = gsel_range(&in, &a, &cur, s_lo, s_hi, 0);
        ray_col_cursor_free(&cur);
    } else {
        /* task t: segments [s_lo + t * spt, + spt), at output position
         * their first row less lo */
        int64_t* pos0 = (int64_t*)ray_alloc_raw((size_t)(ntask + 1) * sizeof(int64_t));
        gather_acc_t* acc = (gather_acc_t*)ray_calloc_raw((size_t)ntask * sizeof(gather_acc_t));
        if (!pos0 || !acc) {
            ray_free_raw(pos0);
            ray_free_raw(acc);
            acc_abort(&a);
            return ray_error("oom", "gather tasks");
        }
        for (int64_t t = 0; t < ntask; t++) pos0[t] = (s_lo + t * spt) * RAY_MORSEL_ELEMS - lo;
        pos0[ntask] = n;
        gsel_par_t c = { .in = in, .s_base = s_lo, .nseg = s_hi, .spt = spt, .pos0 = pos0, .acc = acc };
        for (int64_t t = 0; t < ntask; t++) { acc[t].out = a.out; acc[t].ow = a.ow; acc[t].budget = budget; }
        ray_scan_fail_init(&c.fail);
        ray_pool_dispatch_n(pool, gsel_task, &c, (uint32_t)ntask);
        err = ray_scan_fail_finish(&c.fail, pool);
        for (int64_t t = 0; t < ntask; t++) a.nulls |= acc[t].nulls;
        if (!err) err = gsel_merge_pools(acc, ntask, pos0, &a);
        for (int64_t t = 0; t < ntask; t++) if (acc[t].pool) ray_release(acc[t].pool);
        ray_free_raw(pos0);
        ray_free_raw(acc);
    }
    if (err) { acc_abort(&a); return err; }
    return acc_finish(&a, src, out);
}

ray_t* ray_col_gather_span(ray_col_src_t* src, int64_t lo, int64_t hi, ray_t** out) {
    return gather_span(src, lo, hi, NULL, out);
}

/* Several encoded columns under one selection, one pool task a column
 * (ray_col_gather_sel_cols).  Task t gathers column ord[t]; the STR
 * columns, the slowest, are first. */
typedef struct {
    ray_t* const*   encs;
    ray_t*          sel;
    ray_t**         outs;
    const int64_t*  ord;
    ray_scan_fail_t fail;
} gcols_par_t;

static void gcols_task(void* ctxp, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    gcols_par_t* c = (gcols_par_t*)ctxp;
    for (int64_t t = start; t < end; t++) {
        int64_t j = c->ord[t];
        if (ray_scan_fail_skip(&c->fail, j)) continue;
        /* inside a pool task: the gather runs on this thread */
        ray_t* err = ray_col_gather_enc(c->encs[j], c->sel, false, NULL, 0, &c->outs[j]);
        if (err) ray_scan_fail_note(&c->fail, j, err);
    }
}

ray_t* ray_col_gather_sel_cols(ray_t* const* encs, int64_t n, ray_t* sel, ray_t** outs) {
    for (int64_t j = 0; j < n; j++) outs[j] = NULL;
    ray_rowsel_t* m = sel ? ray_rowsel_meta(sel) : NULL;
    if (!m) return NULL;
    int64_t cols = 0, strs = 0;
    for (int64_t j = 0; j < n; j++)
        if (encs[j]) { cols++; strs += ray_enccol_of(encs[j])->type == RAY_STR; }
    ray_pool_t* pool = ray_pool_get();
    if (cols < 2 || m->total_pass >= RAY_PARALLEL_THRESHOLD ||
        !ray_pool_par_dispatch_ok(pool, m->total_pass, GATHER_PAR_VECS) ||
        !gsel_wide(ray_rowsel_flags(sel), (int64_t)m->n_segs))
        return NULL;                             /* each column gathers on its own */
    int64_t ord_one[256];
    int64_t* ord = cols <= 256 ? ord_one : (int64_t*)ray_alloc_raw((size_t)cols * sizeof(int64_t));
    if (!ord) return ray_error("oom", "gather tasks");
    int64_t a = 0, b = strs;
    for (int64_t j = 0; j < n; j++) {
        if (!encs[j]) continue;
        if (ray_enccol_of(encs[j])->type == RAY_STR) ord[a++] = j; else ord[b++] = j;
    }
    gcols_par_t c = { .encs = encs, .sel = sel, .outs = outs, .ord = ord };
    ray_scan_fail_init(&c.fail);
    atomic_fetch_add_explicit(&g_par_gathers, 1, memory_order_relaxed);
    ray_pool_dispatch_n(pool, gcols_task, &c, (uint32_t)cols);
    ray_t* err = ray_scan_fail_finish(&c.fail, pool);
    for (int64_t j = 0; err && j < n; j++)
        if (outs[j]) { ray_release(outs[j]); outs[j] = NULL; }
    if (ord != ord_one) ray_free_raw(ord);
    return err;
}

ray_t* ray_col_gather_slot(ray_t* enc) {
    return (enc && enc->type == RAY_ENCCOL && !(enc->attrs & RAY_ATTR_SLICE)) ? enc : NULL;
}

ray_t* ray_col_gather_head(ray_t* enc, int64_t n, int64_t pool_cap, bool* over, ray_t** out) {
    *out = NULL;
    *over = false;
    ray_col_src_t s;
    ray_t* err = ray_col_src_bind(enc, &s);
    if (err) return err;
    gather_budget_t b;
    atomic_init(&b.left, pool_cap);
    err = gather_span(&s, 0, n < s.len ? n : s.len, &b, out);
    ray_col_src_release(&s);
    /* the budget spent: whatever else failed with it, nothing is kept and
     * the caller reads the column another way */
    if (atomic_load_explicit(&b.left, memory_order_relaxed) < 0) {
        if (err) ray_error_free(err);
        if (*out) { ray_release(*out); *out = NULL; }
        *over = true;
        return NULL;
    }
    return err;
}

ray_t* ray_col_gather_enc(ray_t* enc, ray_t* sel, bool by_rows, const int64_t* ids, int64_t n, ray_t** out) {
    *out = NULL;
    ray_col_src_t s;
    ray_t* err = ray_col_src_bind(enc, &s);
    if (err) return err;
    err = by_rows ? ray_col_gather_rows(&s, ids, n, out) : ray_col_gather_sel(&s, sel, out);
    ray_col_src_release(&s);
    return err;
}
