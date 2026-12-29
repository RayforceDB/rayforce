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

#include "lang/internal.h"
#include "ops/ops.h"
#include "ops/internal.h"
#include "ops/idxop.h"   /* RAY_IDX_CHUNK_ZONE fast path for min/max */
#include "ops/colbind.h"   /* ray_col_bind_declines: column-reference lazies */
#include "ops/walkmemo.h"  /* memoized validation for shared nested dicts */
#include "ops/hash.h"      /* ray_hash_i64 */
#include "store/enccol.h"  /* directory twins of the zone answers */
#include "store/encw.h"    /* ray_encw_type_summable */
#include "mem/heap.h"
#include "io/parquet.h"   /* ray_parquet_source_table, _dict_source_rows */
#include "table/dict.h"
#include "table/domain.h"

#include <stdlib.h>  /* qsort (introselect fallback) */

static int dbl_cmp(const void* a, const void* b) {
    double da = *(const double*)a, db = *(const double*)b;
    return (da > db) - (da < db);
}

/* Partition vals[lo..hi] so that vals[k] holds the kth-smallest element,
 * with everything to the left ≤ and everything to the right ≥.  Average
 * O(n) (Hoare quickselect with median-of-three), worst-case O(n log n)
 * via qsort fallback when recursion exceeds 2*log2(range).  Mirrors
 * std::nth_element's contract — the standard quantile/quickselect
 * pattern. */
static void nth_element_dbl(double* a, int64_t lo, int64_t hi, int64_t k) {
    int depth_limit = 0;
    for (int64_t r = hi - lo + 1; r > 0; r >>= 1) depth_limit++;
    depth_limit *= 2;
    while (hi - lo > 16) {
        if (depth_limit-- <= 0) {
            qsort(a + lo, (size_t)(hi - lo + 1), sizeof(double), dbl_cmp);
            return;
        }
        int64_t mid = lo + ((hi - lo) >> 1);
        if (a[lo] > a[mid]) { double t = a[lo]; a[lo] = a[mid]; a[mid] = t; }
        if (a[lo] > a[hi])  { double t = a[lo]; a[lo] = a[hi];  a[hi]  = t; }
        if (a[mid] > a[hi]) { double t = a[mid]; a[mid] = a[hi]; a[hi] = t; }
        /* Park pivot at hi-1; partition (lo, hi-1) with sentinels at both ends. */
        { double t = a[mid]; a[mid] = a[hi - 1]; a[hi - 1] = t; }
        double pivot = a[hi - 1];
        int64_t i = lo, j = hi - 1;
        for (;;) {
            while (a[++i] < pivot) {}
            while (a[--j] > pivot) {}
            if (i >= j) break;
            double t = a[i]; a[i] = a[j]; a[j] = t;
        }
        /* Restore pivot to its final resting position i. */
        { double t = a[i]; a[i] = a[hi - 1]; a[hi - 1] = t; }
        if      (k < i) hi = i - 1;
        else if (k > i) lo = i + 1;
        else            return;
    }
    /* Small range: insertion sort the slice covers vals[lo..hi]. */
    for (int64_t i = lo + 1; i <= hi; i++) {
        double key = a[i];
        int64_t j = i - 1;
        while (j >= lo && a[j] > key) { a[j + 1] = a[j]; j--; }
        a[j + 1] = key;
    }
}

static int i64_cmp(const void* a, const void* b) {
    int64_t x = *(const int64_t*)a, y = *(const int64_t*)b;
    return (x > y) - (x < y);
}

/* nth_element_dbl over int64 values: a[k] ends up the kth-smallest, exactly,
 * where a double would round values above 2^53. */
static void nth_element_i64(int64_t* a, int64_t lo, int64_t hi, int64_t k) {
    int depth_limit = 0;
    for (int64_t r = hi - lo + 1; r > 0; r >>= 1) depth_limit++;
    depth_limit *= 2;
    while (hi - lo > 16) {
        if (depth_limit-- <= 0) {
            qsort(a + lo, (size_t)(hi - lo + 1), sizeof(int64_t), i64_cmp);
            return;
        }
        int64_t mid = lo + ((hi - lo) >> 1);
        if (a[lo] > a[mid]) { int64_t t = a[lo]; a[lo] = a[mid]; a[mid] = t; }
        if (a[lo] > a[hi])  { int64_t t = a[lo]; a[lo] = a[hi];  a[hi]  = t; }
        if (a[mid] > a[hi]) { int64_t t = a[mid]; a[mid] = a[hi]; a[hi] = t; }
        { int64_t t = a[mid]; a[mid] = a[hi - 1]; a[hi - 1] = t; }
        int64_t pivot = a[hi - 1];
        int64_t i = lo, j = hi - 1;
        for (;;) {
            while (a[++i] < pivot) {}
            while (a[--j] > pivot) {}
            if (i >= j) break;
            int64_t t = a[i]; a[i] = a[j]; a[j] = t;
        }
        { int64_t t = a[i]; a[i] = a[hi - 1]; a[hi - 1] = t; }
        if      (k < i) hi = i - 1;
        else if (k > i) lo = i + 1;
        else            return;
    }
    for (int64_t i = lo + 1; i <= hi; i++) {
        int64_t key = a[i];
        int64_t j = i - 1;
        while (j >= lo && a[j] > key) { a[j + 1] = a[j]; j--; }
        a[j + 1] = key;
    }
}

/* ══════════════════════════════════════════
 * Aggregation builtins
 * ══════════════════════════════════════════ */

static int agg_parted_numeric_base(int8_t t) {
    return t == RAY_BOOL || t == RAY_U8 || t == RAY_I16 ||
           t == RAY_I32 || t == RAY_I64 || t == RAY_F32 || t == RAY_F64 ||
           t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP || t == RAY_TIMESPAN;
}

/* The answer the one-op DAG below gives for a plain numeric vector too
 * short to dispatch (fewer than RAY_PARALLEL_THRESHOLD rows), or NULL when
 * the vector must take the DAG.  Below that threshold the DAG's reduction
 * node is this same serial exec_reduction call over the same vector, with
 * the result type its constructor (ray_sum, ray_avg, ...) assigns; calling
 * it directly skips the graph's fixed node array, the optimizer and the
 * executor, which cost about 130 KB of allocation per call.  Types the DAG
 * would refuse (agg_type_admitted) still take it, for its error. */
static ray_t* agg_vec_serial(ray_t* x, uint16_t opcode) {
    int8_t t = x->type;
    if (x->len >= RAY_PARALLEL_THRESHOLD || !agg_parted_numeric_base(t) ||
        !agg_type_admitted(opcode, t))
        return NULL;
    bool flt = t == RAY_F64 || t == RAY_F32;
    int8_t out;
    switch (opcode) {
    case OP_SUM:  out = flt ? RAY_F64 : t == RAY_TIMESPAN ? RAY_TIMESPAN : RAY_I64; break;
    case OP_PROD: out = flt ? RAY_F64 : RAY_I64; break;
    case OP_AVG:  out = mean_out_type(t); break;
    default:      out = t; break;   /* OP_MIN, OP_MAX */
    }
    ray_op_t op = { .opcode = opcode, .out_type = out };
    return exec_reduction(NULL, &op, x);
}

/* Build a one-op DAG over a single input vector and execute it — after
 * the serial answer for a short numeric vector (agg_vec_serial). */
#define AGG_VEC_VIA_DAG(x, ctor, opcode) do {               \
    ray_t* small_ = agg_vec_serial(x, opcode);              \
    if (small_) return small_;                              \
    ray_graph_t* g = ray_graph_new_small(NULL);              \
    if (!g) return ray_error("oom", NULL);                  \
    ray_op_t* in = ray_graph_input_vec(g, x);              \
    ray_op_t* op = ctor(g, in);                            \
    if (!op && g->compile_err) {   /* a node failed: its error */ \
        ray_t* err_ = g->compile_err;                       \
        g->compile_err = NULL;                              \
        ray_graph_free(g);                                  \
        return err_;                                        \
    }                                                       \
    return ray_lazy_wrap(g, op);                            \
} while(0)

static int64_t agg_read_i64(ray_t* v, int64_t i) {
    void* d = ray_data(v);
    switch (v->type) {
    case RAY_BOOL:
    case RAY_U8: return ((uint8_t*)d)[i];
    case RAY_I16: return ((int16_t*)d)[i];
    case RAY_I32:
    case RAY_DATE:
    case RAY_TIME: return ((int32_t*)d)[i];
    case RAY_I64:
    case RAY_TIMESPAN: case RAY_TIMESTAMP: return ((int64_t*)d)[i];
    default: return 0;
    }
}

static ray_t* agg_atom_i64_for_type(int8_t t, int64_t v) {
    switch (t) {
    case RAY_BOOL: return ray_bool(v != 0);
    case RAY_U8: return ray_u8((uint8_t)v);
    case RAY_I16: return ray_i16((int16_t)v);
    case RAY_I32: return ray_i32((int32_t)v);
    case RAY_DATE: return ray_date(v);
    case RAY_TIME: return ray_time(v);
    case RAY_TIMESPAN: return ray_timespan(v);
    case RAY_TIMESTAMP: return ray_timestamp(v);
    default: return ray_i64(v);
    }
}

static ray_t* agg_parted_sum(ray_t* x) {
    int8_t base = (int8_t)RAY_PARTED_BASETYPE(x->type);
    /* Explicit runtime whitelist: numeric + duration-like TIME.  NOT
     * agg_type_admitted() — that is a permissive *plan-time* guard which only
     * rejects the types it KNOWS are bad and admits unknown wrappers (incl.
     * RAY_LIST); as the final runtime gate it would let a parted LIST column
     * fall into the integer loop and silently sum to 0.  DATE/TIMESTAMP are
     * absolute points and are rejected here too, matching flat sum (which
     * rejects them via agg_type_admitted); the parted path previously summed a
     * TIMESTAMP column instead. */
    if (!agg_parted_numeric_base(base) || base == RAY_DATE || base == RAY_TIMESTAMP)
        return ray_error("type", "sum expects a numeric or time-duration parted column, got %s", ray_type_name(base));
    ray_t** segs = (ray_t**)ray_data(x);
    if (base == RAY_F64 || base == RAY_F32) {
        double sum = 0.0;
        for (int64_t s = 0; s < x->len; s++) {
            ray_t* seg = segs[s];
            if (!seg) continue;
            int has_nulls = ray_vec_may_have_nulls(seg);
            for (int64_t i = 0; i < seg->len; i++)
                if (!has_nulls || !ray_vec_is_null(seg, i)) {
                    if (base == RAY_F64) sum += ((double*)ray_data(seg))[i];
                    else sum += (double)((float*)ray_data(seg))[i];
                }
        }
        return make_f64(sum);
    }
    int64_t sum = 0;
    for (int64_t s = 0; s < x->len; s++) {
        ray_t* seg = segs[s];
        if (!seg) continue;
        int has_nulls = ray_vec_may_have_nulls(seg);
        for (int64_t i = 0; i < seg->len; i++)
            if (!has_nulls || !ray_vec_is_null(seg, i)) sum = wrap_add_i64(sum, agg_read_i64(seg, i));
    }
    if (base == RAY_TIMESPAN) return ray_timespan(sum);
    if (base == RAY_TIME) return ray_time(sum);
    return make_i64(sum);
}

static ray_t* agg_parted_avg(ray_t* x) {
    int8_t base = (int8_t)RAY_PARTED_BASETYPE(x->type);
    if (!agg_parted_numeric_base(base)) return ray_error("type", "avg expects a numeric or temporal parted column, got %s", ray_type_name(base));
    ray_t** segs = (ray_t**)ray_data(x);
    double sum = 0.0;
    int64_t hi = 0; uint64_t lo = 0;   /* integer segments: exact 128-bit sum */
    int64_t cnt = 0;
    bool fp = base == RAY_F64 || base == RAY_F32;
    for (int64_t s = 0; s < x->len; s++) {
        ray_t* seg = segs[s];
        if (!seg) continue;
        int has_nulls = ray_vec_may_have_nulls(seg);
        if (fp) {
            for (int64_t i = 0; i < seg->len; i++) {
                if (has_nulls && ray_vec_is_null(seg, i)) continue;
                if (base == RAY_F64) sum += ((double*)ray_data(seg))[i];
                else sum += (double)((float*)ray_data(seg))[i];
                cnt++;
            }
        } else {
            for (int64_t i = 0; i < seg->len; i++) {
                if (has_nulls && ray_vec_is_null(seg, i)) continue;
                ray_i128_add(&hi, &lo, agg_read_i64(seg, i)); cnt++;
            }
        }
    }
    if (cnt == 0) return ray_typed_null(-RAY_F64);
    return make_f64((fp ? sum : ray_i128_to_f64(hi, lo)) / (double)cnt);
}

static ray_t* agg_parted_prod(ray_t* x) {
    int8_t base = (int8_t)RAY_PARTED_BASETYPE(x->type);
    if (!agg_parted_numeric_base(base) ||
        base == RAY_DATE || base == RAY_TIME || base == RAY_TIMESTAMP || base == RAY_TIMESPAN) {
        return ray_error("type", "prod expects a numeric parted column, got %s", ray_type_name(base));
    }
    ray_t** segs = (ray_t**)ray_data(x);
    if (base == RAY_F64 || base == RAY_F32) {
        double prod = 1.0;
        for (int64_t s = 0; s < x->len; s++) {
            ray_t* seg = segs[s];
            if (!seg) continue;
            int has_nulls = ray_vec_may_have_nulls(seg);
            for (int64_t i = 0; i < seg->len; i++) {
                if (has_nulls && ray_vec_is_null(seg, i)) continue;
                if (base == RAY_F64) prod *= ((double*)ray_data(seg))[i];
                else prod *= (double)((float*)ray_data(seg))[i];
            }
        }
        return make_f64(prod);
    }

    int64_t prod = 1;
    for (int64_t s = 0; s < x->len; s++) {
        ray_t* seg = segs[s];
        if (!seg) continue;
        int has_nulls = ray_vec_may_have_nulls(seg);
        for (int64_t i = 0; i < seg->len; i++) {
            if (has_nulls && ray_vec_is_null(seg, i)) continue;
            prod = wrap_mul_i64(prod, agg_read_i64(seg, i));
        }
    }
    return make_i64(prod);
}

static ray_t* agg_parted_minmax(ray_t* x, int want_max) {
    int8_t base = (int8_t)RAY_PARTED_BASETYPE(x->type);
    if (!agg_parted_numeric_base(base)) return ray_error("type", want_max ? "max expects a numeric or temporal parted column, got %s" : "min expects a numeric or temporal parted column, got %s", ray_type_name(base));
    ray_t** segs = (ray_t**)ray_data(x);
    int found = 0;
    double best_f = 0.0;
    int64_t best_i = 0;
    for (int64_t s = 0; s < x->len; s++) {
        ray_t* seg = segs[s];
        if (!seg) continue;
        int has_nulls = ray_vec_may_have_nulls(seg);
        if (base == RAY_F64 || base == RAY_F32) {
            for (int64_t i = 0; i < seg->len; i++) {
                if (has_nulls && ray_vec_is_null(seg, i)) continue;
                double v = base == RAY_F64
                    ? ((double*)ray_data(seg))[i]
                    : (double)((float*)ray_data(seg))[i];
                if (!found || (want_max ? v > best_f : v < best_f)) {
                    best_f = v; found = 1;
                }
            }
        } else {
            for (int64_t i = 0; i < seg->len; i++) {
                if (has_nulls && ray_vec_is_null(seg, i)) continue;
                int64_t v = agg_read_i64(seg, i);
                if (!found || (want_max ? v > best_i : v < best_i)) {
                    best_i = v; found = 1;
                }
            }
        }
    }
    if (!found) return ray_typed_null(-base);
    if (base == RAY_F64) return make_f64(best_f);
    if (base == RAY_F32) return ray_f32((float)best_f);
    return agg_atom_i64_for_type(base, best_i);
}

static int agg_numeric_flat_type(int8_t t) {
    return t == RAY_BOOL || t == RAY_U8 || t == RAY_I16 ||
           t == RAY_I32 || t == RAY_I64 || t == RAY_F32 || t == RAY_F64;
}

static inline __attribute__((always_inline)) int agg_read_vec_f64(ray_t* v, int64_t i, double* out) {
    void* d = ray_data(v);
    switch (v->type) {
    case RAY_F64: *out = ((double*)d)[i]; return 1;
    case RAY_F32: *out = (double)((float*)d)[i]; return 1;
    case RAY_I64: *out = (double)((int64_t*)d)[i]; return 1;
    case RAY_I32: *out = (double)((int32_t*)d)[i]; return 1;
    case RAY_I16: *out = (double)((int16_t*)d)[i]; return 1;
    case RAY_U8:
    case RAY_BOOL: *out = (double)((uint8_t*)d)[i]; return 1;
    default: return 0;
    }
}

/* An integer element (agg_numeric_flat_type's integer types). */
static inline __attribute__((always_inline)) int64_t agg_read_vec_i64(ray_t* v, int64_t i) {
    const void* d = ray_data(v);
    switch (v->type) {
    case RAY_I64: return ((const int64_t*)d)[i];
    case RAY_I32: return ((const int32_t*)d)[i];
    case RAY_I16: return ((const int16_t*)d)[i];
    default:      return ((const uint8_t*)d)[i];   /* U8, BOOL */
    }
}

static ray_t* agg_parted_truth(ray_t* x, int want_all) {
    int8_t base = (int8_t)RAY_PARTED_BASETYPE(x->type);
    if (!agg_numeric_flat_type(base))
        return ray_error("type", want_all ? "all expects a numeric parted column, got %s"
                                          : "any expects a numeric parted column, got %s",
                         ray_type_name(base));
    ray_t** segs = (ray_t**)ray_data(x);
    int64_t seen = 0, truthy = 0;
    for (int64_t s = 0; s < x->len; s++) {
        ray_t* seg = segs[s];
        if (!seg) continue;
        int has_nulls = ray_vec_may_have_nulls(seg);
        for (int64_t i = 0; i < seg->len; i++) {
            if (((i | s) & 65535) == 0 && ray_interrupted())
                return ray_error("cancel", "interrupted");
            if (has_nulls && ray_vec_is_null(seg, i)) continue;
            double v = 0.0;
            if (!agg_read_vec_f64(seg, i, &v)) continue;
            seen++;
            if (v != 0.0) truthy++;
        }
    }
    return ray_bool(want_all ? (truthy == seen) : (truthy > 0));
}

static ray_t* agg_truth_vec(ray_t* x, int want_all) {
    if (!ray_is_vec(x))
        return ray_error("type", want_all ? "all expects a numeric vector, got %s"
                                          : "any expects a numeric vector, got %s",
                         ray_type_name(x->type));
    if (!agg_numeric_flat_type(x->type))
        return ray_error("type", want_all ? "all expects a numeric vector, got %s"
                                          : "any expects a numeric vector, got %s",
                         ray_type_name(x->type));
    if (x->type == RAY_BOOL || x->type == RAY_U8) {
        /* A byte vector holds no null: any is "some byte is non-zero", all
         * is "no byte is zero".  Eight bytes at a time, stopping at the first
         * word that decides it (a mask guard like (any (nil? v)) runs at memory
         * speed), with the interrupt polled once per 64K bytes. */
        const uint8_t* d = (const uint8_t*)ray_data(x);
        int64_t n = x->len;
        const uint64_t lo = 0x0101010101010101ULL, hi = 0x8080808080808080ULL;
        for (int64_t blk = 0; blk < n; blk += 65536) {
            if (ray_interrupted())
                return ray_error("cancel", "interrupted");
            int64_t end = blk + 65536 < n ? blk + 65536 : n;
            int64_t i = blk;
            for (; i + 8 <= end; i += 8) {
                uint64_t w;
                memcpy(&w, d + i, 8);
                if (want_all ? (((w - lo) & ~w & hi) != 0) : (w != 0))
                    return ray_bool(!want_all);
            }
            for (; i < end; i++)
                if (want_all ? d[i] == 0 : d[i] != 0)
                    return ray_bool(!want_all);
        }
        return ray_bool(want_all);
    }
    bool has_nulls = ray_vec_may_have_nulls(x);
    int64_t seen = 0, truthy = 0;
    for (int64_t i = 0; i < x->len; i++) {
        if ((i & 65535) == 0 && ray_interrupted())
            return ray_error("cancel", "interrupted");
        if (has_nulls && ray_vec_is_null(x, i)) continue;
        double v = 0.0;
        agg_read_vec_f64(x, i, &v);
        seen++;
        if (v != 0.0) truthy++;
    }
    return ray_bool(want_all ? (truthy == seen) : (truthy > 0));
}

static ray_t* agg_truth_list(ray_t* x, int want_all) {
    int64_t n = ray_len(x);
    int64_t seen = 0, truthy = 0;
    ray_t** elems = (ray_t**)ray_data(x);
    for (int64_t i = 0; i < n; i++) {
        if ((i & 65535) == 0 && ray_interrupted())
            return ray_error("cancel", "interrupted");
        if (!is_numeric(elems[i]))
            return ray_error("type", want_all ? "all: list elements must be numeric, got %s"
                                              : "any: list elements must be numeric, got %s",
                             ray_type_name(elems[i]->type));
        if (RAY_ATOM_IS_NULL(elems[i])) continue;
        seen++;
        if (as_f64(elems[i]) != 0.0) truthy++;
    }
    return ray_bool(want_all ? (truthy == seen) : (truthy > 0));
}

/* One side's differences about its pivot slot k for rows lo..hi into d,
 * by the side's type, once per block: a float side, or an integer side in
 * float mode, as v - k in doubles; an I64 side in integer mode in int64
 * (ray_comom_d_i); a narrower integer side in integer mode as v - k in
 * doubles too, exact, since its pivot is one of its values or their mean
 * rounded, and both and their difference fit the double.  With ok, a side
 * that may hold nulls also clears ok[i] at a null: its sentinel, as
 * ray_vec_is_null reads it (NaN, or the integer type's least value). */
#define AGG_COMOM_LOAD(T, DIFF, ISNULL) do {                                         \
        const T* s = (const T*)p + lo;                                               \
        if (ok) for (int64_t i = 0; i < m; i++) { T v = s[i]; ok[i] &= !(ISNULL); d[i] = DIFF; } \
        else    for (int64_t i = 0; i < m; i++) { T v = s[i]; d[i] = DIFF; }          \
    } while (0)
static void agg_comom_load(ray_t* v, bool im, int64_t lo, int64_t hi, double k, double* d,
                           uint8_t* ok) {
    const void* p = ray_data(v);
    int64_t m = hi - lo;
    double kd = im ? (double)ray_comom_pivot_iv(k) : k;
    switch (v->type) {
    case RAY_F64: AGG_COMOM_LOAD(double, v - k, v != v); break;
    case RAY_F32: AGG_COMOM_LOAD(float, (double)v - k, v != v); break;
    case RAY_I64:
        if (im) AGG_COMOM_LOAD(int64_t, ray_comom_d_i(v, k), v == NULL_I64);
        else    AGG_COMOM_LOAD(int64_t, (double)v - k, v == NULL_I64);
        break;
    case RAY_I32: AGG_COMOM_LOAD(int32_t, (double)v - kd, v == NULL_I32); break;
    case RAY_I16: AGG_COMOM_LOAD(int16_t, (double)v - kd, v == NULL_I16); break;
    default:      AGG_COMOM_LOAD(uint8_t, (double)v - kd, 0); break;   /* U8, BOOL: no null */
    }
}
#undef AGG_COMOM_LOAD

/* cov, scov and pearson_corr of two validated vectors (#1847, #1870):
 * about the first non-null pair, moved to the running mean at the due
 * counts as every accumulator moves it (ray_comom_repivot_cold); an integer
 * side's differences taken in integers, per side.  Out of agg_pair_vec so
 * that wsum's and wavg's raw loop keeps its code. */
static __attribute__((noinline)) ray_t* agg_pair_comom(ray_t* x, ray_t* y, uint16_t op) {
    bool xn = ray_vec_may_have_nulls(x);
    bool yn = ray_vec_may_have_nulls(y);
    int64_t cnt = 0;
    double sx = 0.0, sy = 0.0, sxx = 0.0, syy = 0.0, sxy = 0.0;
    unsigned im = ray_comom_im(x->type, y->type);
    bool imx = (im & RAY_COMOM_IMX) != 0, imy = (im & RAY_COMOM_IMY) != 0;
    bool sq = op == OP_PEARSON_CORR;
    bool tight = x->type == y->type && !xn && !yn &&
                 (x->type == RAY_F64 || x->type == RAY_F32 || x->type == RAY_I64);
    double pivx = 0.0, pivy = 0.0;
    int64_t i0 = 0;
    while (i0 < x->len && ((xn && ray_vec_is_null(x, i0)) || (yn && ray_vec_is_null(y, i0)))) i0++;
    if (i0 < x->len) {
        if (imx) pivx = ray_comom_pivot_i(agg_read_vec_i64(x, i0));
        else agg_read_vec_f64(x, i0, &pivx);
        if (imy) pivy = ray_comom_pivot_i(agg_read_vec_i64(y, i0));
        else agg_read_vec_f64(y, i0, &pivy);
    }
    /* The null-free pairs of one type: in segments between the due counts,
     * the pivot and the sums in locals, so a segment is a plain reduction
     * the compiler can vectorize; the pivot moves at each segment's end. */
    #define COMOM_LOOP(T, D, SQ) COMOM_LOOPXY(T, T, D, D, SQ)
    #define COMOM_LOOP2(TX, TY, SQ) COMOM_LOOPXY(TX, TY, D_F, D_F, SQ)
    #define COMOM_LOOPXY(TX, TY, DX_, DY_, SQ) do {                                  \
        const TX* xd = (const TX*)ray_data(x);                                       \
        const TY* yd = (const TY*)ray_data(y);                                       \
        int64_t len = x->len;                                                        \
        double ax = 0.0, ay = 0.0, axy = 0.0, axx = 0.0, ayy = 0.0;                  \
        double lkx = pivx, lky = pivy;                                               \
        for (int64_t j = 0; j < len; ) {                                             \
            int64_t due = j ? 2 * j : RAY_COMOM_DUE0, e = due < len ? due : len;     \
            for (int64_t lo = j; lo < e; ) {                                         \
                int64_t hi = e - lo > 65536 ? lo + 65536 : e;                        \
                if (hi - lo == 65536 && ray_interrupted())                           \
                    return ray_error("cancel", "interrupted");                       \
                for (int64_t i = lo; i < hi; i++) {                                  \
                    double dx = DX_(xd[i], lkx), dy = DY_(yd[i], lky);               \
                    ax += dx; ay += dy; axy += dx * dy;                              \
                    if (SQ) { axx += dx * dx; ayy += dy * dy; }                      \
                }                                                                    \
                lo = hi;                                                             \
            }                                                                        \
            j = e;                                                                   \
            if (j == due)                                                            \
                ray_comom_repivot_local(im, (double)j, &lkx, &lky, &ax, &ay, &axy,    \
                                       SQ ? &axx : NULL, SQ ? &ayy : NULL);          \
        }                                                                            \
        sx = ax; sy = ay; sxy = axy; sxx = axx; syy = ayy;                           \
        cnt = len;                                                                   \
    } while (0)
    /* Typed pairs of two kinds, or with nulls: row by row, the pivot and the
     * sums in locals, the due count tested per counted pair.  DX(i) and
     * DY(i) are a row's differences, SKIP(i) a pair with a null side. */
    #define COMOM_ROWS(DX, DY, SKIP, SQ) do {                                        \
        double ax = 0.0, ay = 0.0, axy = 0.0, axx = 0.0, ayy = 0.0;                  \
        double lkx = pivx, lky = pivy;                                               \
        int64_t c = 0, due = RAY_COMOM_DUE0, len = x->len;                           \
        for (int64_t lo = 0; lo < len; lo += 65536) {                                \
            if (ray_interrupted()) return ray_error("cancel", "interrupted");        \
            int64_t hi = len - lo > 65536 ? lo + 65536 : len;                        \
            for (int64_t i = lo; i < hi; i++) {                                      \
                if (SKIP(i)) continue;                                               \
                double dx = DX(i), dy = DY(i);                                       \
                ax += dx; ay += dy; axy += dx * dy;                                  \
                if (SQ) { axx += dx * dx; ayy += dy * dy; }                          \
                if (RAY_UNLIKELY(++c == due)) {                                      \
                    ray_comom_repivot_local(im, (double)c, &lkx, &lky, &ax, &ay, &axy, \
                                           SQ ? &axx : NULL, SQ ? &ayy : NULL);      \
                    due *= 2;                                                        \
                }                                                                    \
            }                                                                        \
        }                                                                            \
        sx = ax; sy = ay; sxy = axy; sxx = axx; syy = ayy;                           \
        cnt = c;                                                                     \
    } while (0)
    /* Every other pair: blocks of up to 256 rows, each side's differences
     * loaded by type (agg_comom_load), a pair with a null side zeroed (it
     * adds nothing to the sums) and not counted, then the sums a plain loop
     * over the block.  A block holding the due pair is summed up to it, the
     * pivot moves, and the rest is loaded again about the new pivot. */
    #define COMOM_BLOCKS(SQ) do {                                                    \
        double dxb[256], dyb[256];                                                   \
        uint8_t okb[256];                                                            \
        double ax = 0.0, ay = 0.0, axy = 0.0, axx = 0.0, ayy = 0.0;                  \
        double lkx = pivx, lky = pivy;                                               \
        int64_t c = 0, due = RAY_COMOM_DUE0, len = x->len, poll = 65536;             \
        for (int64_t lo = 0; lo < len; ) {                                           \
            if (lo >= poll) {                                                        \
                if (ray_interrupted()) return ray_error("cancel", "interrupted");    \
                poll += 65536;                                                       \
            }                                                                        \
            int64_t m = len - lo > 256 ? 256 : len - lo, nv = m;                     \
            if (nulls) memset(okb, 1, (size_t)m);                                    \
            agg_comom_load(x, imx, lo, lo + m, lkx, dxb, xn ? okb : NULL);           \
            agg_comom_load(y, imy, lo, lo + m, lky, dyb, yn ? okb : NULL);           \
            if (nulls) {                                                             \
                nv = 0;                                                              \
                for (int64_t i = 0; i < m; i++) {   /* a null's difference is NaN or junk */ \
                    dxb[i] = okb[i] ? dxb[i] : 0.0;                                  \
                    dyb[i] = okb[i] ? dyb[i] : 0.0;                                  \
                    nv += okb[i];                                                    \
                }                                                                    \
            }                                                                        \
            int64_t k = m;                                                           \
            if (c + nv >= due) {   /* the due pair is in this block */               \
                if (!nulls) k = due - c;                                             \
                else for (int64_t need = due - c, i = 0; ; i++)                      \
                         if (okb[i] && --need == 0) { k = i + 1; break; }            \
                nv = due - c;                                                        \
            }                                                                        \
            for (int64_t i = 0; i < k; i++) {                                        \
                double dx = dxb[i], dy = dyb[i];                                     \
                ax += dx; ay += dy; axy += dx * dy;                                  \
                if (SQ) { axx += dx * dx; ayy += dy * dy; }                          \
            }                                                                        \
            c += nv; lo += k;                                                        \
            if (c == due) {                                                          \
                ray_comom_repivot_local(im, (double)c, &lkx, &lky, &ax, &ay, &axy,    \
                                       SQ ? &axx : NULL, SQ ? &ayy : NULL);          \
                due *= 2;                                                            \
            }                                                                        \
        }                                                                            \
        sx = ax; sy = ay; sxy = axy; sxx = axx; syy = ayy;                           \
        cnt = c;                                                                     \
    } while (0)
    #define D_F(v, k) ((double)(v) - (k))
    #define NOSKIP(i) 0
    #define SKIPN(i) ((xn && ray_vec_is_null(x, i)) || (yn && ray_vec_is_null(y, i)))
    #define ROWS2(DX, DY, SKIP) do { if (sq) COMOM_ROWS(DX, DY, SKIP, 1); else COMOM_ROWS(DX, DY, SKIP, 0); } while (0)
    const void* xv = ray_data(x);
    const void* yv = ray_data(y);
    #define XF64(i) (((const double*)xv)[i] - lkx)
    #define YF64(i) (((const double*)yv)[i] - lky)
    #define XI32F(i) ((double)((const int32_t*)xv)[i] - lkx)
    #define YI32F(i) ((double)((const int32_t*)yv)[i] - lky)
    #define XI64(i) ray_comom_d_i(((const int64_t*)xv)[i], lkx)
    #define YI64(i) ray_comom_d_i(((const int64_t*)yv)[i], lky)
    int8_t tx = x->type, ty = y->type;
    bool nulls = xn || yn;
    if (tight && tx == RAY_F64) { if (sq) COMOM_LOOP(double, D_F, 1); else COMOM_LOOP(double, D_F, 0); }
    else if (tight && tx == RAY_F32) { if (sq) COMOM_LOOP(float, D_F, 1); else COMOM_LOOP(float, D_F, 0); }
    else if (tight) { if (sq) COMOM_LOOP(int64_t, ray_comom_d_i, 1); else COMOM_LOOP(int64_t, ray_comom_d_i, 0); }
    else if (tx == RAY_F64 && ty == RAY_F64) ROWS2(XF64, YF64, SKIPN);   /* with nulls */
    /* an I32 side beside a float side is in float mode (ray_comom_im) */
    else if (tx == RAY_F64 && ty == RAY_I32 && !nulls) { if (sq) COMOM_LOOP2(double, int32_t, 1); else COMOM_LOOP2(double, int32_t, 0); }
    else if (tx == RAY_I32 && ty == RAY_F64 && !nulls) { if (sq) COMOM_LOOP2(int32_t, double, 1); else COMOM_LOOP2(int32_t, double, 0); }
    else if (tx == RAY_F64 && ty == RAY_I32) ROWS2(XF64, YI32F, SKIPN);
    else if (tx == RAY_I32 && ty == RAY_F64) ROWS2(XI32F, YF64, SKIPN);
    else if (tx == RAY_F64 && ty == RAY_I64) { if (nulls) ROWS2(XF64, YI64, SKIPN); else ROWS2(XF64, YI64, NOSKIP); }
    else if (tx == RAY_I64 && ty == RAY_F64) { if (nulls) ROWS2(XI64, YF64, SKIPN); else ROWS2(XI64, YF64, NOSKIP); }
    else if (sq) COMOM_BLOCKS(1);
    else COMOM_BLOCKS(0);
    #undef XF64
    #undef YF64
    #undef XI32F
    #undef YI32F
    #undef XI64
    #undef YI64
    #undef ROWS2
    #undef SKIPN
    #undef NOSKIP
    #undef D_F
    #undef COMOM_ROWS
    #undef COMOM_BLOCKS
    #undef COMOM_LOOP
    #undef COMOM_LOOP2
    #undef COMOM_LOOPXY

    if (op == OP_COV) {
        if (cnt <= 0) return ray_typed_null(-RAY_F64);
        double dn = (double)cnt;
        return ray_f64(ray_f64_fin(ray_comom_cov(dn, sx, sy, sxy, dn)));
    }
    if (op == OP_SCOV) {
        if (cnt <= 1) return ray_typed_null(-RAY_F64);
        double dn = (double)cnt;
        return ray_f64(ray_f64_fin(ray_comom_cov(dn, sx, sy, sxy, dn - 1.0)));
    }
    if (cnt < 2) return ray_typed_null(-RAY_F64);
    double r = ray_f64_fin(ray_comom_pearson((double)cnt, sx, sy, sxx, syy, sxy));
    return r == r ? ray_f64(r) : ray_typed_null(-RAY_F64);
}

static ray_t* agg_pair_vec(ray_t* x, ray_t* y, uint16_t op) {
    const char* name = op == OP_COV ? "cov" :
                       op == OP_SCOV ? "scov" :
                       op == OP_WSUM ? "wsum" :
                       op == OP_WAVG ? "wavg" : "pearson_corr";
    if (!x || RAY_IS_ERR(x) || !y || RAY_IS_ERR(y))
        return ray_error("type", "%s: both arguments must be valid values", name);
    if (!ray_is_vec(x) || !ray_is_vec(y))
        return ray_error("type", "%s expects two numeric vectors, got %s and %s", name, ray_type_name(x->type), ray_type_name(y->type));
    if (x->len != y->len)
        return ray_error("length", "%s: vectors must have equal length, got %lld and %lld", name, (long long)x->len, (long long)y->len);
    if (!agg_numeric_flat_type(x->type) || !agg_numeric_flat_type(y->type))
        return ray_error("type", "%s expects numeric vectors, got %s and %s", name, ray_type_name(x->type), ray_type_name(y->type));

    /* cov, scov and pearson_corr sum about a pivot that follows the running
     * mean (#1847, #1870), in agg_pair_comom; wsum and wavg read the raw
     * sums here. */
    if (agg_is_comoment_agg(op)) return agg_pair_comom(x, y, op);
    bool xn = ray_vec_may_have_nulls(x);
    bool yn = ray_vec_may_have_nulls(y);
    int64_t cnt = 0;
    double sx = 0.0, sxy = 0.0;
    for (int64_t i = 0; i < x->len; i++) {
        if ((i & 65535) == 0 && ray_interrupted())
            return ray_error("cancel", "interrupted");
        if ((xn && ray_vec_is_null(x, i)) || (yn && ray_vec_is_null(y, i)))
            continue;
        double xv = 0.0, yv = 0.0;
        agg_read_vec_f64(x, i, &xv);
        agg_read_vec_f64(y, i, &yv);
        sx += xv; sxy += xv * yv;
        cnt++;
    }

    if (op == OP_WSUM) return ray_f64(ray_f64_fin(sxy));
    if (cnt <= 0 || sx == 0.0) return ray_typed_null(-RAY_F64);
    return ray_f64(ray_f64_fin(sxy / sx));
}

/* Per-chunk aggregates of an integer column's chunk-zone index, or NULL:
 * [sum low words | non-null counts | sum high words] (the last block only
 * in the current layout). */
static const int64_t* zone_aggs(ray_t* x, uint32_t* n_out, bool* have_hi) {
    if (!x || !ray_is_vec(x) || ray_index_kind(x) != RAY_IDX_CHUNK_ZONE) return NULL;
    ray_index_t* ix = ray_index_payload(x->index);
    if (ix->built_for_len != x->len || ix->u.chunk_zone.is_f64 || !ix->u.chunk_zone.aggs)
        return NULL;
    uint32_t n = ix->u.chunk_zone.n_chunks;
    int64_t len = ix->u.chunk_zone.aggs->len;
    if (len != 2 * (int64_t)n && len != 3 * (int64_t)n) return NULL;
    *n_out = n;
    *have_hi = len == 3 * (int64_t)n;
    return (const int64_t*)ray_data(ix->u.chunk_zone.aggs);
}

bool ray_zone_int_sum(ray_t* x, int64_t* sum_out, int64_t* nn_out) {
    uint32_t n; bool have_hi;
    const int64_t* ag = zone_aggs(x, &n, &have_hi);
    if (!ag) return false;
    uint64_t sum = 0;
    int64_t nn = 0;
    for (uint32_t g = 0; g < n; g++) {
        sum += (uint64_t)ag[g];
        nn  += ag[n + g];
    }
    *sum_out = (int64_t)sum;
    *nn_out = nn;
    return true;
}

bool ray_zone_int_sum128(ray_t* x, int64_t* hi_out, uint64_t* lo_out, int64_t* nn_out) {
    uint32_t n; bool have_hi;
    const int64_t* ag = zone_aggs(x, &n, &have_hi);
    if (!ag) return false;
    ray_index_t* ix = ray_index_payload(x->index);
    const int64_t* mins = (const int64_t*)ray_data(ix->u.chunk_zone.mins);
    const int64_t* maxs = (const int64_t*)ray_data(ix->u.chunk_zone.maxs);
    int64_t hi = 0; uint64_t lo = 0; int64_t nn = 0;
    double bound = 0.0;
    for (uint32_t g = 0; g < n; g++) {
        int64_t cnt = ag[n + g];
        nn += cnt;
        if (have_hi) {
            ray_i128_add128(&hi, &lo, ag[2 * (int64_t)n + g], (uint64_t)ag[g]);
        } else {
            /* no high words stored: the wrapped low word is the chunk's
             * exact sum only when no partial sum could leave int64 */
            if (cnt > 0) {
                double a = fabs((double)mins[g]), b = fabs((double)maxs[g]);
                bound += (a > b ? a : b) * (double)cnt;
            }
            ray_i128_add(&hi, &lo, ag[g]);
        }
    }
    if (!have_hi && !(bound < 9223372036854775808.0)) return false;   /* 2^63 */
    *hi_out = hi; *lo_out = lo; *nn_out = nn;
    return true;
}

/* The error sum, avg and prod give for an element type their admission
 * (agg_type_admitted, which their runs apply too) refuses, or NULL when
 * `t` is admitted or `op` is not one of them.  The call on a vector, a
 * column reference (colref_answer) and a reduction appended to a lazy
 * time-series value (ray_lazy_append, #2064) raise it. */
ray_t* agg_input_error(uint16_t op, int8_t t) {
    switch (op) {
    case OP_SUM:
        if (agg_type_admitted(OP_SUM, t)) return NULL;
        return ray_error("type", "sum expects a numeric or time-duration vector, got %s", ray_type_name(t));
    case OP_AVG:
        if (agg_type_admitted(OP_AVG, t)) return NULL;
        return ray_error("type", "avg expects a numeric or temporal vector, got %s", ray_type_name(t));
    case OP_PROD:
        if (agg_type_admitted(OP_PROD, t)) return NULL;
        return ray_error("type", "prod expects a numeric vector, got %s", ray_type_name(t));
    default:
        return NULL;
    }
}

/* (at tbl 'col) of an encoded slot is a column-reference lazy
 * (collection.c).  The builtins below answer it as they answer the column:
 * on its bound source (ray_reduce_src: the directory, or range reads), with
 * the column's type-error messages, and with the out type the vector path
 * gives.  first / last read row
 * 0 / len - 1 itself for the types they read with collection_elem (SYM,
 * STR, GUID: by forcing the column).  *done false: not a column reference,
 * or an op the source does not serve (the caller appends it: the lazy is
 * promoted to its OP_SCAN graph). */
static ray_t* colref_answer(ray_t* x, uint16_t op, bool* done) {
    *done = false;
    ray_t* tbl; int64_t sym;
    if (!ray_lazy_colref_get(x, &tbl, &sym) || ray_col_bind_declines(tbl, sym)) return NULL;
    ray_col_src_t src;
    ray_t* r = ray_table_col_src(tbl, sym, &src);
    if (r) { *done = true; return r; }
    if (!src.obj) return NULL;
    int8_t t = src.type;
    bool edge = op == OP_FIRST || op == OP_LAST;
    switch (op) {
    case OP_SUM: case OP_AVG: case OP_PROD:
        r = agg_input_error(op, t);
        break;
    case OP_ALL: case OP_ANY:
        if (!agg_numeric_flat_type(t)) r = ray_error("type", op == OP_ALL ? "all expects a numeric vector, got %s"
                                                                       : "any expects a numeric vector, got %s", ray_type_name(t));
        break;
    default: break;
    }
    /* first / last of a column reference are positional for every type, as
     * over the vector (#1420) */
    bool elem_type = t == RAY_SYM || t == RAY_I64 || t == RAY_F64 || t == RAY_F32 ||
                     t == RAY_I32 || t == RAY_I16 || t == RAY_GUID || t == RAY_STR ||
                     t == RAY_BOOL || t == RAY_U8 || t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP || t == RAY_TIMESPAN;
    if (!r) {
        if (op == OP_COUNT) {
            r = make_i64(src.len);
        } else if (edge && elem_type) {
            r = ray_reduce_src_elem(&src, op == OP_LAST);
            if (!r) {                                 /* SYM / STR / GUID / TIMESPAN: the column's own element */
                ray_col_src_release(&src);
                ray_retain(x);                        /* materialize consumes one reference */
                ray_t* v = ray_lazy_materialize(x);
                *done = true;
                if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
                r = op == OP_LAST ? ray_last_fn(v) : ray_first_fn(v);
                ray_release(v);
                return r;
            }
        } else {
            int8_t out = 0;
            if (op == OP_MIN || op == OP_MAX) out = t;
            else if (op == OP_SUM || op == OP_PROD) out = (t == RAY_F64 || t == RAY_F32) ? RAY_F64 : RAY_I64;
            else if (op == OP_AVG) out = RAY_F64;
            r = ray_reduce_src(&src, op, out);
        }
    }
    ray_col_src_release(&src);
    *done = r != NULL;
    return r;
}

/* The lazy branch of an aggregate builtin: a column reference answered in
 * place, any other lazy extended by the op. */
#define AGG_LAZY(x, op) do {                                 \
    bool done_;                                              \
    ray_t* r_ = colref_answer((x), (op), &done_);            \
    if (done_) return r_;                                    \
    return ray_lazy_append((x), (op));                       \
} while (0)

/* ---- Directory twins of the CHUNK_ZONE answers (P2) ----
 * A single-file generation-2 column whose recorded index is CHUNK_ZONE is
 * materialized with the chunk zone enc_synth_chunk_zone builds from its
 * directory (enccol.c): aggs [sum_lo | non-null rows | sum_hi] for the
 * summable types, mins / maxs with absent chunks at the empty extrema.
 * These read the same entries and return what ray_sum_fn, ray_avg_fn,
 * ray_min_fn and ray_max_fn return from that zone. */
/* A single-file, stored (not synthetic) generation-2 column: it has a
 * directory whether or not it records an index. */
static ray_enccol_t* dir_col(ray_t* encv) {
    if (!encv || encv->type != RAY_ENCCOL) return NULL;
    ray_enccol_t* e = ray_enccol_of(encv);
    if (!e || e->kind != RAY_ENCCOL_SINGLE || e->synthetic) return NULL;
    return e;
}

/* The same, recording CHUNK_ZONE: generation 0 answers from the zone only
 * where one is recorded (finding C3), and planning-time answers
 * (select_agg_dir_answer) keep that gate so they never widen. */
static ray_enccol_t* zone_dir_col(ray_t* encv) {
    ray_enccol_t* e = dir_col(encv);
    return e && e->hdr.index_kind == RAY_IDX_CHUNK_ZONE ? e : NULL;
}

/* Whether the directory of a column of type t answers opcode: the types and
 * operations the zone's aggs would. */
static bool dir_op_ok(int8_t t, uint16_t opcode) {
    bool int_sum_type = t == RAY_I64 || t == RAY_I32 || t == RAY_I16 || t == RAY_U8;   /* ray_sum_fn / ray_avg_fn */
    if (opcode == OP_SUM || opcode == OP_AVG) return int_sum_type && ray_encw_type_summable(t);
    if (opcode == OP_MIN || opcode == OP_MAX) return ray_zone_acc_supported(t);   /* enc_attach_index */
    return false;
}

static ray_t* dir_answer(ray_enccol_t* e, uint16_t opcode) {
    if (!e) return NULL;
    int8_t t = e->type;
    bool fl = t == RAY_F32 || t == RAY_F64;
    bool have_aggs = !fl && ray_encw_type_summable(t);   /* zone_aggs: the summable, non-float types */
    if (!dir_op_ok(t, opcode)) return NULL;
    /* the directory carries the high words (3 * n): the exact total */
    ray_enc_col_totals_t z;
    ray_enccol_dir_totals(e, &z);
    /* a chunk with non-null rows but no statistics is read, not skipped */
    if ((opcode == OP_MIN || opcode == OP_MAX) && z.mm_partial) return NULL;
    switch (opcode) {
    case OP_SUM:
        return make_i64((int64_t)z.sum_wrapped);                            /* ray_zone_int_sum */
    case OP_AVG:
        if (z.nonnull == 0) return ray_typed_null(-RAY_F64);
        return make_f64(ray_i128_to_f64(z.sum_hi, z.sum_lo) / (double)z.nonnull);   /* ray_zone_int_sum128 */
    default: {
        bool mx = opcode == OP_MAX;
        if (fl) {
            /* absent chunks sit at +/-inf and never win */
            double m = mx ? z.max_f : z.min_f;
            if (m == (mx ? -INFINITY : INFINITY)) return ray_typed_null(-RAY_F64);
            return make_f64(m);
        }
        int64_t m = mx ? z.max_i : z.min_i;
        if (t == RAY_TIMESPAN)
            return z.nonnull ? ray_timespan(m) : ray_typed_null(-RAY_TIMESPAN);
        /* all-null by the non-null counts when the directory has sums */
        if (have_aggs ? z.nonnull == 0 : m == (mx ? INT64_MIN : INT64_MAX)) return ray_typed_null(-t);
        switch (t) {
        case RAY_BOOL:      return ray_bool((bool)m);
        case RAY_U8:        return ray_u8((uint8_t)m);
        case RAY_I16:       return ray_i16((int16_t)m);
        case RAY_I32:       return ray_i32((int32_t)m);
        case RAY_DATE:      return ray_date((int32_t)m);
        case RAY_TIME:      return ray_time(m);
        case RAY_TIMESPAN: return ray_timespan(m);
        case RAY_TIMESTAMP: return ray_timestamp(m);
        default:            return ray_i64(m);
        }
    }
    }
}

ray_t* ray_zone_dir_answer(ray_t* encv, uint16_t opcode) { return dir_answer(zone_dir_col(encv), opcode); }
ray_t* ray_dir_answer(ray_t* encv, uint16_t opcode) { return dir_answer(dir_col(encv), opcode); }

bool ray_dir_seg_totals(ray_t* segv, uint16_t opcode, void* totals_out) {
    ray_enc_col_totals_t* out = totals_out;
    ray_enccol_t* e = dir_col(segv);
    if (!e || !dir_op_ok(e->type, opcode) || e->type == RAY_F32 || e->type == RAY_F64) return false;
    ray_enccol_dir_totals(e, out);
    if ((opcode == OP_MIN || opcode == OP_MAX) && out->mm_partial) return false;
    return true;
}

bool ray_zone_dir_int_sum128(ray_t* encv, int64_t* hi, uint64_t* lo, int64_t* nn) {
    ray_enccol_t* e = zone_dir_col(encv);
    if (!e) return false;
    int8_t t = e->type;
    /* ray_zone_int_sum128 answers the integer types whose zone has aggs */
    if (!(t == RAY_I64 || t == RAY_I32 || t == RAY_I16 || t == RAY_U8) || !ray_encw_type_summable(t))
        return false;
    ray_enc_col_totals_t z;
    ray_enccol_dir_totals(e, &z);
    *hi = z.sum_hi; *lo = z.sum_lo; *nn = z.nonnull;
    return true;
}

/* A LIST (cells e, n of them) holding `el`, a cell that is not a number,
 * answers as the vector of its cells does, `fn` of that vector, when every
 * cell is an atom of one type (so a temporal one: DATE, TIME, TIMESTAMP,
 * TIMESPAN) and the vector has an answer (#2013).  Else it raises the list's
 * own type error, which names `el`.  Most callers check the first cell
 * before their loop, so the loop over a list of numbers stays as it was. */
__attribute__((noinline, cold))
static ray_t* agg_list_not_numeric(ray_t** e, int64_t n, ray_t* el,
                                   ray_t* (*fn)(ray_t*), const char* name) {
    ray_t* v = ray_atoms_uniform_vec(e, n);
    if (v && RAY_IS_ERR(v)) return v;
    if (v) {
        ray_t* r = fn(v);
        ray_release(v);
        if (!r || !RAY_IS_ERR(r)) return r;
        ray_error_free(r);
    }
    return ray_error("type", "%s: list elements must be numeric, got %s", name, ray_type_name(el->type));
}

/* A LIST cell that is a vector of numbers (a group's rows, a picked cell):
 * sum names it as a vector, so its type error says the list wants numeric
 * atoms rather than reading as if the cell were not numeric (#3305). */
static bool sum_list_cell_is_num_vec(ray_t* el) {
    switch (el->type) {
    case RAY_I64: case RAY_F64: case RAY_F32: case RAY_I16:
    case RAY_I32: case RAY_U8:  case RAY_BOOL:
        return true;
    default:
        return false;
    }
}

/* sum's LIST type error for cell `el`, which is not a number; off the
 * summing loop's success path. */
__attribute__((noinline, cold))
static ray_t* sum_list_cell_error(ray_t* el) {
    if (sum_list_cell_is_num_vec(el))
        return ray_error("type", "sum: list elements must be numeric atoms, got %s vector",
                         ray_type_name(el->type));
    return ray_error("type", "sum: list elements must be numeric, got %s", ray_type_name(el->type));
}

/* Validate recursively that a singleton dictionary's values are summable
 * without invoking arithmetic (preserving narrow element types). Memoize
 * shared containers so DAG-shared children are validated once. */
static ray_t* dict_sum_value_ok(ray_t* v, int depth, ray_walk_memo_t* memo) {
    if (depth > 1024)
        return ray_error("limit", "sum: dictionary nesting too deep");
    if (!v)
        return ray_error("type", "sum: missing value in dictionary");
    if (is_numeric(v) || is_temporal(v) || v->type == -RAY_TIMESPAN)
        return NULL;
    if (agg_numeric_flat_type(v->type) || v->type == RAY_DATE ||
        v->type == RAY_TIME || v->type == RAY_TIMESTAMP || v->type == RAY_TIMESPAN)
        return NULL;
    if (v->type == RAY_DICT) {
        if (memo && ray_wm_shared(v)) {
            uint64_t seen = 0;
            if (ray_wm_get(memo, v, NULL, 1, &seen)) return NULL;
        }
        ray_t* err = dict_sum_value_ok(ray_dict_vals(v), depth + 1, memo);
        if (!err && memo && ray_wm_shared(v))
            (void)ray_wm_put(memo, v, NULL, 1, 1);
        return err;
    }
    if (v->type == RAY_LIST) {
        if (memo && ray_wm_shared(v)) {
            uint64_t seen = 0;
            if (ray_wm_get(memo, v, NULL, 1, &seen)) return NULL;
        }
        ray_t** items = (ray_t**)ray_data(v);
        for (int64_t i = 0; i < v->len; i++) {
            ray_t* err = dict_sum_value_ok(items[i], depth + 1, memo);
            if (err) return err;
        }
        if (memo && ray_wm_shared(v))
            (void)ray_wm_put(memo, v, NULL, 1, 1);
        return NULL;
    }
    return ray_error("type", "sum: cannot add %s", ray_type_name(v->type));
}

/* Growable raw-buffer helper for sum_dict_typed_union. */
static void* sum_dict_grow_buf(void* old, int64_t old_n, int64_t new_n, size_t elem_sz) {
    void* buf = ray_alloc_raw((size_t)new_n * elem_sz);
    if (!buf) return NULL;
    if (old && old_n > 0) memcpy(buf, old, (size_t)old_n * elem_sz);
    if (old) ray_free_raw(old);
    return buf;
}

static bool sum_dict_rehash(int64_t** slots_p, uint64_t* cap_p,
                            const int64_t* out_keys, int64_t len, uint64_t new_cap) {
    int64_t* ns = (int64_t*)ray_alloc_raw((size_t)new_cap * sizeof(*ns));
    if (!ns) return false;
    memset(ns, 0xff, (size_t)new_cap * sizeof(*ns));
    uint64_t mask = new_cap - 1;
    for (int64_t pos = 0; pos < len; pos++) {
        uint64_t h = ray_hash_i64(out_keys[pos]) & mask;
        while (ns[h] >= 0) {
            if (out_keys[ns[h]] == out_keys[pos]) {
                ray_free_raw(ns);
                return false; /* duplicate key in seed dict */
            }
            h = (h + 1) & mask;
        }
        ns[h] = pos;
    }
    if (*slots_p) ray_free_raw(*slots_p);
    *slots_p = ns;
    *cap_p = new_cap;
    return true;
}

/* Unboxed union-and-accumulate for uniform typed I64/F64 dict lists.
 * Aligned dicts skip hashing completely; non-aligned dicts lazily build a
 * single open-addressing index over the union. Returns NULL on duplicate keys
 * so the caller falls back to pairwise ray_add_fn. */
static ray_t* sum_dict_typed_union(ray_t** dicts, int64_t n, int8_t key_type, int8_t val_type,
                                   ray_t* first_k, bool has_empty, bool all_same_len) {
    int64_t first_i = -1;
    for (int64_t i = 0; i < n; i++) {
        if (ray_dict_keys(dicts[i])->len > 0) { first_i = i; break; }
    }
    if (first_i < 0) return NULL;
    ray_t* first_v = ray_dict_vals(dicts[first_i]);
    int64_t first_len = first_k->len;
    int64_t cap = first_len < 16 ? 16 : first_len;
    bool is_f64 = (val_type == RAY_F64);

    int64_t* out_keys = (int64_t*)ray_alloc_raw((size_t)cap * sizeof(*out_keys));
    int64_t* acc_i64 = is_f64 ? NULL : (int64_t*)ray_alloc_raw((size_t)cap * sizeof(*acc_i64));
    double* acc_f64 = is_f64 ? (double*)ray_alloc_raw((size_t)cap * sizeof(*acc_f64)) : NULL;
    int64_t* last = NULL;
    int64_t* hits = NULL;
    int64_t* slots = NULL;
    uint64_t slot_cap = 0;
    if (!out_keys || (!is_f64 && !acc_i64) || (is_f64 && !acc_f64)) {
        if (out_keys) ray_free_raw(out_keys);
        if (acc_i64) ray_free_raw(acc_i64);
        if (acc_f64) ray_free_raw(acc_f64);
        return ray_error("oom", NULL);
    }

    bool has_null_key = false;
    const int64_t* fk_raw = ray_data(first_k);
    for (int64_t j = 0; j < first_len; j++) {
        int64_t key = key_type == RAY_SYM ? ray_read_sym(fk_raw, j, key_type, first_k->attrs)
                                          : fk_raw[j];
        out_keys[j] = key;
        if (key == (key_type == RAY_SYM ? 0 : NULL_I64)) has_null_key = true;
    }
    if (is_f64) memcpy(acc_f64, ray_data(first_v), (size_t)first_len * sizeof(double));
    else memcpy(acc_i64, ray_data(first_v), (size_t)first_len * sizeof(int64_t));

    int64_t len = first_len;
    int64_t non_empty_n = 1;
    int64_t aligned_hits = 1;
    bool fallback = false;
    ray_t* err = NULL;

    for (int64_t i = first_i + 1; i < n && !fallback && !err; i++) {
        if ((i & 0xFF) == 0 && ray_interrupted()) {
            err = ray_error("cancel", "interrupted");
            break;
        }
        ray_t* k = ray_dict_keys(dicts[i]);
        if (k->len == 0) continue;
        ray_t* v = ray_dict_vals(dicts[i]);
        non_empty_n++;

        bool aligned = false;
        if (k->len == first_len) {
            ray_t* same = ray_identical_fn(first_k, k);
            if (same && !RAY_IS_ERR(same)) {
                aligned = same->b8 != 0;
                ray_release(same);
            } else if (same) {
                ray_error_free(same);
            }
        }
        if (aligned) {
            if (is_f64) {
                const double* src = (const double*)ray_data(v);
                for (int64_t j = 0; j < first_len; j++)
                    acc_f64[j] = ray_f64_fin(acc_f64[j] + src[j]);
            } else {
                const int64_t* src = (const int64_t*)ray_data(v);
                for (int64_t j = 0; j < first_len; j++) {
                    int64_t a = acc_i64[j], b = src[j];
                    acc_i64[j] = (a == NULL_I64 || b == NULL_I64)
                               ? NULL_I64
                               : (int64_t)((uint64_t)a + (uint64_t)b);
                }
            }
            aligned_hits++;
            continue;
        }

        if (!slots) {
            last = (int64_t*)ray_alloc_raw((size_t)cap * sizeof(*last));
            if (is_f64) hits = (int64_t*)ray_alloc_raw((size_t)cap * sizeof(*hits));
            if (!last || (is_f64 && !hits)) { err = ray_error("oom", NULL); break; }
            memset(last, 0xff, (size_t)cap * sizeof(*last));
            if (hits) memset(hits, 0, (size_t)cap * sizeof(*hits));
            uint64_t init_cap = 16;
            while (init_cap < (uint64_t)len * 2) init_cap <<= 1;
            if (!sum_dict_rehash(&slots, &slot_cap, out_keys, len, init_cap)) {
                /* Either OOM or duplicate key in first_k: fall back to pairwise fold. */
                fallback = true;
                break;
            }
        }

        const int64_t* raw_keys = ray_data(k);
        const int64_t* src_i64 = is_f64 ? NULL : (const int64_t*)ray_data(v);
        const double* src_f64 = is_f64 ? (const double*)ray_data(v) : NULL;
        for (int64_t j = 0; j < k->len; j++) {
            int64_t key = key_type == RAY_SYM ? ray_read_sym(raw_keys, j, key_type, k->attrs)
                                              : raw_keys[j];
            uint64_t mask = slot_cap - 1;
            uint64_t h = ray_hash_i64(key) & mask;
            int64_t pos = -1;
            while (slots[h] >= 0) {
                if (out_keys[slots[h]] == key) { pos = slots[h]; break; }
                h = (h + 1) & mask;
            }
            if (pos >= 0) {
                if (last[pos] == i) { fallback = true; break; }
                last[pos] = i;
                if (is_f64) {
                    hits[pos]++;
                    acc_f64[pos] = ray_f64_fin(acc_f64[pos] + src_f64[j]);
                } else {
                    int64_t a = acc_i64[pos], b = src_i64[j];
                    acc_i64[pos] = (a == NULL_I64 || b == NULL_I64)
                                 ? NULL_I64
                                 : (int64_t)((uint64_t)a + (uint64_t)b);
                }
            } else {
                if (len == cap) {
                    if (cap > INT64_MAX / 2) { err = ray_error("oom", NULL); break; }
                    int64_t ncap = cap * 2;
                    int64_t* nk = (int64_t*)sum_dict_grow_buf(out_keys, len, ncap, sizeof(*nk));
                    if (!nk) { err = ray_error("oom", NULL); break; }
                    out_keys = nk;
                    if (is_f64) {
                        double* na = (double*)sum_dict_grow_buf(acc_f64, len, ncap, sizeof(*na));
                        int64_t* nh = (int64_t*)sum_dict_grow_buf(hits, len, ncap, sizeof(*nh));
                        if (!na || !nh) {
                            if (na) acc_f64 = na;
                            if (nh) hits = nh;
                            err = ray_error("oom", NULL);
                            break;
                        }
                        acc_f64 = na;
                        hits = nh;
                        memset(hits + len, 0, (size_t)(ncap - len) * sizeof(*hits));
                    } else {
                        int64_t* na = (int64_t*)sum_dict_grow_buf(acc_i64, len, ncap, sizeof(*na));
                        if (!na) { err = ray_error("oom", NULL); break; }
                        acc_i64 = na;
                    }
                    int64_t* nl = (int64_t*)sum_dict_grow_buf(last, len, ncap, sizeof(*nl));
                    if (!nl) { err = ray_error("oom", NULL); break; }
                    last = nl;
                    memset(last + len, 0xff, (size_t)(ncap - len) * sizeof(*last));
                    cap = ncap;
                }
                if ((uint64_t)(len + 1) * 2 > slot_cap) {
                    if (slot_cap > ((uint64_t)1 << 62) ||
                        !sum_dict_rehash(&slots, &slot_cap, out_keys, len, slot_cap * 2)) {
                        err = ray_error("oom", NULL);
                        break;
                    }
                    mask = slot_cap - 1;
                    h = ray_hash_i64(key) & mask;
                    while (slots[h] >= 0) h = (h + 1) & mask;
                }
                pos = len++;
                out_keys[pos] = key;
                if (key == (key_type == RAY_SYM ? 0 : NULL_I64)) has_null_key = true;
                slots[h] = pos;
                last[pos] = i;
                if (is_f64) {
                    double val = src_f64[j];
                    acc_f64[pos] = (val == 0.0) ? 0.0 : val;
                    hits[pos] = 1;
                } else {
                    acc_i64[pos] = src_i64[j];
                }
            }
        }
    }

    ray_t* res = NULL;
    if (!err && !fallback) {
        if (is_f64) {
            for (int64_t pos = 0; pos < len; pos++) {
                int64_t seen_total = hits ? (hits[pos] + (pos < first_len ? aligned_hits : 0))
                                          : aligned_hits;
                if ((has_empty || seen_total < non_empty_n) && acc_f64[pos] == 0.0)
                    acc_f64[pos] = 0.0;
            }
        }
        ray_t* keys = key_type == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, len)
                                          : ray_vec_new(RAY_I64, len);
        if (!keys || RAY_IS_ERR(keys)) {
            err = keys ? keys : ray_error("oom", NULL);
        } else {
            memcpy(ray_data(keys), out_keys, (size_t)len * sizeof(int64_t));
            keys->len = len;
            if (has_null_key) keys->attrs |= RAY_ATTR_HAS_NULLS;
            ray_t* vals = NULL;
            if (len == first_len && all_same_len) {
                vals = ray_vec_from_raw(is_f64 ? RAY_F64 : RAY_I64,
                                        is_f64 ? (const void*)acc_f64 : (const void*)acc_i64,
                                        len);
            } else {
                vals = ray_list_new(len);
                if (vals && !RAY_IS_ERR(vals)) {
                    ray_t** dst = (ray_t**)ray_data(vals);
                    vals->len = 0;
                    for (int64_t pos = 0; pos < len; pos++) {
                        ray_t* atom = is_f64 ? ray_f64(acc_f64[pos]) : ray_i64(acc_i64[pos]);
                        if (!atom || RAY_IS_ERR(atom)) {
                            err = atom ? atom : ray_error("oom", NULL);
                            break;
                        }
                        dst[vals->len++] = atom;
                    }
                    if (err) { ray_release(vals); vals = NULL; }
                }
            }
            if (!err && (!vals || RAY_IS_ERR(vals)))
                err = vals ? vals : ray_error("oom", NULL);
            if (err) ray_release(keys);
            else res = ray_dict_new(keys, vals);
        }
    }

    if (slots) ray_free_raw(slots);
    if (hits) ray_free_raw(hits);
    if (last) ray_free_raw(last);
    if (acc_f64) ray_free_raw(acc_f64);
    if (acc_i64) ray_free_raw(acc_i64);
    ray_free_raw(out_keys);
    return err ? err : res;
}

/* Continue an input-order fold, consuming the already accumulated value. */
static ray_t* sum_dict_fold_tail(ray_t* acc, ray_t** dicts, int64_t first, int64_t n) {
    for (int64_t i = first; i < n; i++) {
        if ((i & 0xFFFF) == 0 && ray_interrupted()) {
            ray_release(acc);
            return ray_error("cancel", "interrupted");
        }
        ray_t* next = ray_add_fn(acc, dicts[i]);
        ray_release(acc);
        if (!next || RAY_IS_ERR(next)) return next ? next : ray_error("oom", NULL);
        acc = next;
    }
    return acc;
}

/* Fold scalar dictionary values by key. Missing inputs add I64 zero,
 * which can promote a value; within a gap, every further zero is redundant. */
static ray_t* sum_dict_indexed(ray_t** dicts, int64_t n) {
    int64_t total = 0;
    int8_t type = 0;
    int8_t val_type = 0;
    bool all_typed = true;
    bool same_val_type = true;
    bool all_aligned = true;
    bool all_same_len = true;
    bool has_empty = false;
    ray_t* first_k = NULL;
    for (int64_t i = 0; i < n; i++) {
        ray_t* k = ray_dict_keys(dicts[i]);
        ray_t* v = ray_dict_vals(dicts[i]);
        if (k->len == 0) { has_empty = true; continue; }
        bool is_typed = agg_numeric_flat_type(v->type);
        if ((k->type != RAY_I64 && k->type != RAY_SYM) ||
            (type && k->type != type) ||
            (v->type != RAY_LIST && !is_typed) ||
            (k->type == RAY_SYM && ray_sym_vec_domain(k) != ray_sym_runtime_domain()))
            return NULL;
        if (!is_typed) all_typed = false;
        else if (!val_type) val_type = v->type;
        else if (v->type != val_type) same_val_type = false;
        if (!first_k) {
            first_k = k;
        } else {
            if (k->len != first_k->len) {
                all_same_len = false;
                all_aligned = false;
            } else if (all_aligned) {
                ray_t* same = ray_identical_fn(first_k, k);
                if (!same || RAY_IS_ERR(same)) {
                    if (same) ray_error_free(same);
                    all_aligned = false;
                } else {
                    all_aligned = same->b8 != 0;
                    ray_release(same);
                }
            }
        }
        type = k->type;
        if (k->len > INT64_MAX - total) return ray_error("oom", NULL);
        total += k->len;
    }
    if (!total) return NULL;
    if (all_typed && all_aligned) {
        ray_t* acc = NULL;
        bool leading_empty = false;
        bool promoted_empty = false;
        ray_t zero = {.type = -RAY_I64, .i64 = 0};
        for (int64_t i = 0; i < n; i++) {
            ray_t* k = ray_dict_keys(dicts[i]);
            if (k->len == 0) {
                if (!acc) {
                    leading_empty = true;
                } else if (!promoted_empty) {
                    ray_t* promoted = atomic_map_binary_op(ray_add_fn, OP_ADD, acc, &zero);
                    ray_release(acc);
                    if (!promoted || RAY_IS_ERR(promoted))
                        return promoted ? promoted : ray_error("oom", NULL);
                    acc = promoted;
                    promoted_empty = true;
                }
                continue;
            }
            ray_t* v = ray_dict_vals(dicts[i]);
            if (!acc) {
                if (leading_empty) {
                    ray_t* promoted = atomic_map_binary_op(ray_add_fn, OP_ADD, &zero, v);
                    if (!promoted || RAY_IS_ERR(promoted))
                        return promoted ? promoted : ray_error("oom", NULL);
                    acc = promoted;
                    promoted_empty = true;
                } else {
                    ray_retain(v);
                    acc = v;
                }
            } else {
                ray_t* next = atomic_map_binary_op(ray_add_fn, OP_ADD, acc, v);
                ray_release(acc);
                if (!next || RAY_IS_ERR(next))
                    return next ? next : ray_error("oom", NULL);
                acc = next;
            }
        }
        ray_retain(first_k);
        return ray_dict_new(first_k, acc);
    }
    if (all_typed && same_val_type && (val_type == RAY_I64 || val_type == RAY_F64)) {
        ray_t* u = sum_dict_typed_union(dicts, n, type, val_type, first_k, has_empty, all_same_len);
        if (u) return u;
    }
    ray_t* prefix = NULL;
    int64_t prefix_end = 0;
    if (val_type) {
        int64_t len = first_k->len;
        const int64_t* first_raw = ray_data(first_k);
        ray_sympos_t idx;
        if (!ray_sympos_init(&idx, len)) return ray_error("oom", NULL);
        bool first_unique = true;
        for (int64_t j = 0; j < len; j++) {
            int64_t key = type == RAY_SYM ? ray_read_sym(first_raw, j, type, first_k->attrs)
                                          : first_raw[j];
            if (ray_sympos_find(&idx, key, NULL) >= 0) { first_unique = false; break; }
            ray_sympos_add(&idx, key, j);
        }
        int64_t* seen = first_unique ? (int64_t*)ray_alloc_raw((size_t)len * sizeof(*seen)) : NULL;
        ray_t* perm_vec = seen ? ray_vec_new(RAY_I64, len) : NULL;
        if (!first_unique || !seen || !perm_vec || RAY_IS_ERR(perm_vec)) {
            if (perm_vec && RAY_IS_ERR(perm_vec)) ray_error_free(perm_vec);
            else if (perm_vec) ray_release(perm_vec);
            if (seen) ray_free_raw(seen);
            ray_sympos_free(&idx);
        } else {
            memset(seen, 0, (size_t)len * sizeof(*seen));
            perm_vec->len = len;
            int64_t* perm = ray_data(perm_vec);
            ray_t* acc = NULL;
            ray_t* rerr = NULL;
            bool same_set = true;
            bool leading_empty = false;
            bool promoted_empty = false;
            int64_t fail_i = -1;
            ray_t zero = {.type = -RAY_I64, .i64 = 0};
            for (int64_t i = 0; i < n && same_set && !rerr; i++) {
                if (ray_interrupted()) { rerr = ray_error("cancel", "interrupted"); break; }
                ray_t* k = ray_dict_keys(dicts[i]);
                if (k->len == 0) {
                    if (!acc) {
                        leading_empty = true;
                    } else if (!promoted_empty) {
                        ray_t* promoted = atomic_map_binary_op(ray_add_fn, OP_ADD, acc, &zero);
                        ray_release(acc);
                        if (!promoted || RAY_IS_ERR(promoted)) {
                            acc = NULL;
                            rerr = promoted ? promoted : ray_error("oom", NULL);
                            break;
                        }
                        acc = promoted;
                        promoted_empty = true;
                    }
                    continue;
                }
                ray_t* v = ray_dict_vals(dicts[i]);
                if (!agg_numeric_flat_type(v->type) || k->len != len) {
                    same_set = false;
                    fail_i = i;
                    break;
                }
                if (!acc) {
                    /* First non-empty dict IS first_k. */
                    if (leading_empty) {
                        ray_t* promoted = atomic_map_binary_op(ray_add_fn, OP_ADD, &zero, v);
                        if (!promoted || RAY_IS_ERR(promoted)) {
                            rerr = promoted ? promoted : ray_error("oom", NULL);
                            break;
                        }
                        acc = promoted;
                        promoted_empty = true;
                    } else {
                        ray_retain(v);
                        acc = v;
                    }
                    continue;
                }
                bool aligned = false;
                ray_t* same = ray_identical_fn(first_k, k);
                if (same && !RAY_IS_ERR(same)) {
                    aligned = same->b8 != 0;
                    ray_release(same);
                } else if (same) {
                    ray_error_free(same);
                }
                ray_t* src = v;
                ray_t* gathered = NULL;
                if (!aligned) {
                    const int64_t* raw_keys = ray_data(k);
                    int64_t tag = i + 1;
                    for (int64_t j = 0; j < len; j++) {
                        int64_t key = type == RAY_SYM ? ray_read_sym(raw_keys, j, type, k->attrs)
                                                      : raw_keys[j];
                        int64_t pos = ray_sympos_find(&idx, key, NULL);
                        if (pos < 0 || seen[pos] == tag) { same_set = false; fail_i = i; break; }
                        seen[pos] = tag;
                        perm[pos] = j;
                    }
                    if (!same_set) break;
                    gathered = ray_at_fn(v, perm_vec);
                    if (!gathered || RAY_IS_ERR(gathered)) {
                        rerr = gathered ? gathered : ray_error("oom", NULL);
                        break;
                    }
                    src = gathered;
                }
                ray_t* next = atomic_map_binary_op(ray_add_fn, OP_ADD, acc, src);
                if (gathered) ray_release(gathered);
                ray_release(acc);
                if (!next || RAY_IS_ERR(next)) {
                    acc = NULL;
                    rerr = next ? next : ray_error("oom", NULL);
                    break;
                }
                acc = next;
            }
            ray_release(perm_vec);
            ray_free_raw(seen);
            ray_sympos_free(&idx);
            if (rerr) {
                if (acc) ray_release(acc);
                return rerr;
            }
            if (same_set && acc) {
                ray_retain(first_k);
                return ray_dict_new(first_k, acc);
            }
            if (acc && (all_aligned || fail_i == n - 1)) {
                /* Fixed keys do not grow the union. A single trailing
                 * change also needs only one dictionary merge. */
                ray_retain(first_k);
                ray_t* cur = ray_dict_new(first_k, acc);
                if (!cur || RAY_IS_ERR(cur)) return cur ? cur : ray_error("oom", NULL);
                return sum_dict_fold_tail(cur, dicts, fail_i, n);
            }
            if (acc) {
                /* Seed the indexed union with the already folded prefix.
                 * The next dictionary still applies missing-key zeroes at
                 * its original position, including after a leading empty. */
                prefix = acc;
                prefix_end = fail_i;
                for (int64_t i = 0; i < prefix_end; i++)
                    total -= ray_dict_keys(dicts[i])->len;
                total += len;
            }
        }
    }
    if (!prefix && all_aligned) return NULL;
    ray_t* keys = type == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, total)
                                 : ray_vec_new(RAY_I64, total);
    if (!keys || RAY_IS_ERR(keys)) {
        ray_release(prefix);
        return keys ? keys : ray_error("oom", NULL);
    }
    ray_t* vals = ray_list_new(total);
    if (!vals || RAY_IS_ERR(vals)) {
        ray_release(prefix);
        ray_release(keys);
        return vals ? vals : ray_error("oom", NULL);
    }
    ray_sympos_t index;
    if (!ray_sympos_init(&index, total)) {
        ray_release(prefix);
        ray_release(keys);
        ray_release(vals);
        return ray_error("oom", NULL);
    }
    int64_t* last = ray_alloc_raw((size_t)total * sizeof(*last));
    ray_t* err = last ? NULL : ray_error("oom", NULL);
    bool fallback = false;
    ray_t zero = {.type = -RAY_I64, .i64 = 0};
    int64_t* output_keys = ray_data(keys);
    ray_t** output_vals = ray_data(vals);
    int64_t start = prefix ? prefix_end - 1 : 0;
    for (int64_t i = start; i < n && !err && !fallback; i++) {
        if (ray_interrupted()) { err = ray_error("cancel", "interrupted"); break; }
        bool seed = prefix && i == start;
        ray_t* k = seed ? first_k : ray_dict_keys(dicts[i]);
        ray_t* v = seed ? prefix : ray_dict_vals(dicts[i]);
        const int64_t* raw_keys = ray_data(k);
        bool v_is_list = (v->type == RAY_LIST);
        ray_t** list_vals = v_is_list ? (ray_t**)ray_data(v) : NULL;
        for (int64_t j = 0; j < k->len; j++) {
            int64_t key = type == RAY_SYM ? ray_read_sym(raw_keys, j, type, k->attrs)
                                          : raw_keys[j];
            int64_t pos = ray_sympos_find(&index, key, NULL);
            int alloc = 0;
            ray_t* val = v_is_list ? list_vals[j] : collection_elem(v, j, &alloc);
            if (!val || RAY_IS_ERR(val)) {
                err = val ? val : ray_error("oom", NULL);
                break;
            }
            if (!is_numeric(val) || (pos >= 0 && last[pos] == i)) {
                if (alloc) ray_release(val);
                fallback = true;
                break;
            }
            ray_t* next;
            if (pos < 0) {
                pos = keys->len;
                if (i && !seed) {
                    next = ray_add_fn(&zero, val);
                    if (alloc) ray_release(val);
                } else if (alloc) {
                    next = val;
                } else {
                    ray_retain(val);
                    next = val;
                }
                if (!next || RAY_IS_ERR(next)) { err = next ? next : ray_error("oom", NULL); break; }
                ray_sympos_add(&index, key, pos);
                output_keys[keys->len++] = key;
                if (key == (type == RAY_SYM ? 0 : NULL_I64)) keys->attrs |= RAY_ATTR_HAS_NULLS;
                output_vals[vals->len++] = next;
            } else {
                ray_t* prev = output_vals[pos];
                ray_t* promoted = last[pos] + 1 == i ? NULL : ray_add_fn(prev, &zero);
                if (RAY_IS_ERR(promoted)) {
                    if (alloc) ray_release(val);
                    err = promoted;
                    break;
                }
                next = ray_add_fn(promoted ? promoted : prev, val);
                if (alloc) ray_release(val);
                ray_release(promoted);
                if (!next || RAY_IS_ERR(next)) { err = next ? next : ray_error("oom", NULL); break; }
                output_vals[pos] = next;
                ray_release(prev);
            }
            last[pos] = i;
        }
    }
    for (int64_t j = 0; j < vals->len && !err && !fallback; j++) {
        if (last[j] == n - 1) continue;
        ray_t* prev = output_vals[j];
        ray_t* next = ray_add_fn(prev, &zero);
        if (!next || RAY_IS_ERR(next)) { err = next ? next : ray_error("oom", NULL); break; }
        output_vals[j] = next;
        ray_release(prev);
    }
    ray_release(prefix);
    if (last) ray_free_raw(last);
    ray_sympos_free(&index);
    if (err || fallback) {
        ray_release(keys);
        ray_release(vals);
        return err;
    }
    if (all_typed && all_same_len && keys->len == first_k->len) {
        ray_t* narrow = ray_atoms_uniform_vec(output_vals, vals->len);
        if (narrow && !RAY_IS_ERR(narrow)) {
            ray_release(vals);
            vals = narrow;
        } else if (narrow && RAY_IS_ERR(narrow)) {
            ray_error_free(narrow);
        }
    }
    return ray_dict_new(keys, vals);
}

static ray_t* sum_dict_list(ray_t** e, int64_t n) {
    for (int64_t i = 1; i < n; i++) {
        if (!e[i] || e[i]->type != RAY_DICT)
            return ray_error("type", "sum: list of dicts cannot mix with %s",
                             e[i] ? ray_type_name(e[i]->type) : "null");
    }
    if (n == 1) {
        ray_walk_memo_t memo = { 0 };
        bool began = ray_wm_begin(&memo);
        ray_t* err = dict_sum_value_ok(e[0], 0, began ? &memo : NULL);
        if (began) ray_wm_end(&memo);
        if (err) return err;
        ray_retain(e[0]);
        return e[0];
    }
    ray_t* indexed = sum_dict_indexed(e, n);
    if (indexed) return indexed;
    ray_retain(e[0]);
    return sum_dict_fold_tail(e[0], e, 1, n);
}

/* First cell of sum's LIST not a number.  A numeric vector cannot start a
 * list of temporal atoms, so it is named at once; any other cell goes to
 * the shared temporal fallback, which answers or raises its own error. */
__attribute__((noinline, cold))
static ray_t* sum_list_first_not_numeric(ray_t** e, int64_t n) {
    if (e[0]->type == RAY_DICT) return sum_dict_list(e, n);
    if (sum_list_cell_is_num_vec(e[0])) return sum_list_cell_error(e[0]);
    return agg_list_not_numeric(e, n, e[0], ray_sum_fn, "sum");
}

ray_t* ray_sum_fn(ray_t* x) {
    if (x->type == RAY_TIMESPAN) {
        ray_t* counts = ray_vec_from_raw(RAY_I64, ray_data(x), x->len);
        if (RAY_IS_ERR(counts)) return counts;
        counts->attrs |= x->attrs & RAY_ATTR_HAS_NULLS;
        ray_t* result = ray_sum_fn(counts);
        ray_release(counts);
        if (ray_is_lazy(result)) result = ray_lazy_materialize(result);
        if (!RAY_IS_ERR(result)) result->type = -RAY_TIMESPAN;
        return result;
    }

    if (ray_is_lazy(x)) AGG_LAZY(x, OP_SUM);
    if (RAY_IS_PARTED(x->type)) return agg_parted_sum(x);
    if (ray_is_atom(x)) {
        /* u8/i16 scalar sum promotes to i64 */
        if (x->type == -RAY_U8)  return make_i64((int64_t)x->u8);
        if (x->type == -RAY_I16) return make_i64((int64_t)x->i16);
        ray_retain(x); return x;
    }
    if (ray_is_vec(x)) {
        /* Canonical admission: numeric + TIME (duration); DATE/TIMESTAMP are
         * absolute points and SYM/STR/GUID are non-numeric → type error. */
        ray_t* bad = agg_input_error(OP_SUM, x->type);
        if (bad) return bad;
        /* Integer columns with per-chunk sums in their zone index. */
        if (x->type == RAY_I64 || x->type == RAY_I32 || x->type == RAY_I16 || x->type == RAY_U8) {
            int64_t zs, zn;
            if (ray_zone_int_sum(x, &zs, &zn)) return make_i64(zs);
        }
        /* Narrow/temporal types need specific return constructors that the
         * DAG executor doesn't provide — use scalar path for these.  TIMESTAMP
         * is rejected by agg_type_admitted() above, so only the duration-like
         * TIME and the narrow integer widths reach here.  Accumulation wraps
         * via wrap_add_i64 to stay UB-free (overflow needs a multi-GiB column
         * for the narrow types, but the wrap keeps the whole family uniform). */
        if (x->type == RAY_I32 || x->type == RAY_I16 || x->type == RAY_U8 ||
            x->type == RAY_TIME) {
            int64_t n = x->len;
            bool has_nulls = ray_vec_may_have_nulls(x);
            int64_t sum = 0;
            if (x->type == RAY_I32) {
                int32_t* d = (int32_t*)ray_data(x);
                if (has_nulls) { for (int64_t i = 0; i < n; i++) if (!ray_vec_is_null(x, i)) sum = wrap_add_i64(sum, d[i]); }
                else { for (int64_t i = 0; i < n; i++) sum = wrap_add_i64(sum, d[i]); }
                return make_i64(sum);
            } else if (x->type == RAY_I16) {
                int16_t* d = (int16_t*)ray_data(x);
                if (has_nulls) { for (int64_t i = 0; i < n; i++) if (!ray_vec_is_null(x, i)) sum = wrap_add_i64(sum, d[i]); }
                else { for (int64_t i = 0; i < n; i++) sum = wrap_add_i64(sum, d[i]); }
                return make_i64(sum);
            } else if (x->type == RAY_U8) {
                uint8_t* d = (uint8_t*)ray_data(x);
                if (has_nulls) { for (int64_t i = 0; i < n; i++) if (!ray_vec_is_null(x, i)) sum = wrap_add_i64(sum, d[i]); }
                else { for (int64_t i = 0; i < n; i++) sum = wrap_add_i64(sum, d[i]); }
                return make_i64(sum);
            } else {
                int32_t* d = (int32_t*)ray_data(x);
                if (has_nulls) { for (int64_t i = 0; i < n; i++) if (!ray_vec_is_null(x, i)) sum = wrap_add_i64(sum, d[i]); }
                else { for (int64_t i = 0; i < n; i++) sum = wrap_add_i64(sum, d[i]); }
                return ray_time(sum);
            }
        }
        /* I64/F64: parallel morsel-driven reduction via DAG executor */
        AGG_VEC_VIA_DAG(x, ray_sum, OP_SUM);
    }
    if (!is_list(x)) return ray_error("type", "sum expects a numeric vector, atom, or list, got %s", ray_type_name(x->type));
    int64_t len = ray_len(x);
    if (len == 0) return make_i64(0);
    ray_t** elems = (ray_t**)ray_data(x);
    if (!is_numeric(elems[0])) return sum_list_first_not_numeric(elems, len);
    int has_float = 0;
    double fsum = 0.0;
    int64_t isum = 0;
    for (int64_t i = 0; i < len; i++) {
        if (!is_numeric(elems[i])) return sum_list_cell_error(elems[i]);
        if (RAY_ATOM_IS_NULL(elems[i])) {
            if (elems[i]->type == -RAY_F64 || elems[i]->type == -RAY_F32) has_float = 1;
            continue;
        }
        if (elems[i]->type == -RAY_F64 || elems[i]->type == -RAY_F32) { has_float = 1; fsum += elems[i]->f64; }
        else {
            /* i64 atoms are read directly (exact above 2^53); other integer /
             * temporal atoms via as_f64.  Wrap-accumulate: signed overflow is
             * UB, and the typed-vector path already wraps. */
            int64_t v = (elems[i]->type == -RAY_I64) ? elems[i]->i64 : (int64_t)as_f64(elems[i]);
            isum = wrap_add_i64(isum, v);
            fsum += (double)v;
        }
    }
    return has_float ? make_f64(fsum) : make_i64(isum);
}

ray_t* ray_prod_fn(ray_t* x) {
    if (ray_is_lazy(x)) AGG_LAZY(x, OP_PROD);
    if (RAY_IS_PARTED(x->type)) return agg_parted_prod(x);
    if (ray_is_atom(x)) { ray_retain(x); return x; }
    if (ray_is_vec(x)) {
        ray_t* bad = agg_input_error(OP_PROD, x->type);
        if (bad) return bad;
        AGG_VEC_VIA_DAG(x, ray_prod, OP_PROD);
    }
    if (!is_list(x)) return ray_error("type", "prod expects a numeric vector, atom, or list, got %s", ray_type_name(x->type));
    int64_t len = ray_len(x);
    if (len == 0) return make_i64(1);
    ray_t** elems = (ray_t**)ray_data(x);
    int has_float = 0;
    double fprod = 1.0;
    int64_t iprod = 1;
    for (int64_t i = 0; i < len; i++) {
        if (!is_numeric(elems[i]))
            return ray_error("type", "prod: list elements must be numeric, got %s", ray_type_name(elems[i]->type));
        if (RAY_ATOM_IS_NULL(elems[i])) {
            if (elems[i]->type == -RAY_F64 || elems[i]->type == -RAY_F32) has_float = 1;
            continue;
        }
        if (elems[i]->type == -RAY_F64 || elems[i]->type == -RAY_F32) {
            has_float = 1;
            fprod *= elems[i]->f64;
        } else {
            /* Read i64 directly: (int64_t)as_f64(atom) both loses precision
             * above 2^53 and is UB when the value rounds to >= 2^63.  Wrap-
             * multiply keeps overflow well-defined. */
            int64_t v = (elems[i]->type == -RAY_I64) ? elems[i]->i64 : (int64_t)as_f64(elems[i]);
            iprod = wrap_mul_i64(iprod, v);
            fprod *= (double)v;
        }
    }
    return has_float ? make_f64(fprod) : make_i64(iprod);
}

ray_t* ray_all_fn(ray_t* x) {
    if (ray_is_lazy(x)) AGG_LAZY(x, OP_ALL);
    if (RAY_IS_PARTED(x->type)) return agg_parted_truth(x, 1);
    if (ray_is_atom(x)) {
        if (!is_numeric(x)) return ray_error("type", "all expects numeric values, got %s", ray_type_name(x->type));
        if (RAY_ATOM_IS_NULL(x)) return ray_bool(true);
        return ray_bool(as_f64(x) != 0.0);
    }
    if (is_list(x)) return agg_truth_list(x, 1);
    return agg_truth_vec(x, 1);
}

ray_t* ray_any_fn(ray_t* x) {
    if (ray_is_lazy(x)) AGG_LAZY(x, OP_ANY);
    if (RAY_IS_PARTED(x->type)) return agg_parted_truth(x, 0);
    if (ray_is_atom(x)) {
        if (!is_numeric(x)) return ray_error("type", "any expects numeric values, got %s", ray_type_name(x->type));
        if (RAY_ATOM_IS_NULL(x)) return ray_bool(false);
        return ray_bool(as_f64(x) != 0.0);
    }
    if (is_list(x)) return agg_truth_list(x, 0);
    return agg_truth_vec(x, 0);
}

/* The mean and median of durations are durations: the F64 the numeric kernels
 * answer (a count of nanoseconds) is rounded back to a TIMESPAN, half away
 * from zero.  A value outside the int64 range cannot be a duration and reads
 * as null, as does a NaN (the all-null answer). */
static int64_t f64_to_timespan_ns(double v) {
    if (v != v || v >= 9223372036854775807.0 || v <= -9223372036854775807.0)
        return NULL_I64;
    return (int64_t)llround(v);
}

/* Consumes `r`, an F64 atom, and answers the TIMESPAN atom of the same value
 * (errors pass through). */
ray_t* ray_timespan_of_f64_atom(ray_t* r) {
    if (!r || RAY_IS_ERR(r) || r->type != -RAY_F64) return r;
    int64_t ns = RAY_ATOM_IS_NULL(r) ? NULL_I64 : f64_to_timespan_ns(r->f64);
    ray_release(r);
    return ns == NULL_I64 ? ray_typed_null(-RAY_TIMESPAN) : ray_timespan(ns);
}

/* Consumes `col`, an F64 vector, and answers the TIMESPAN vector of the same
 * values; null cells stay null. */
ray_t* ray_timespan_of_f64_vec(ray_t* col) {
    if (!col || RAY_IS_ERR(col) || col->type != RAY_F64) return col;
    int64_t n = col->len;
    ray_t* out = ray_vec_new(RAY_TIMESPAN, n);
    if (!out || RAY_IS_ERR(out)) { ray_release(col); return out ? out : ray_error("oom", NULL); }
    out->len = n;
    const double* src = (const double*)ray_data(col);
    int64_t* dst = (int64_t*)ray_data(out);
    bool nulls = false;
    for (int64_t i = 0; i < n; i++) {
        dst[i] = ray_vec_is_null(col, i) ? NULL_I64 : f64_to_timespan_ns(src[i]);
        nulls |= dst[i] == NULL_I64;
    }
    if (nulls) out->attrs |= RAY_ATTR_HAS_NULLS;
    ray_release(col);
    return out;
}

ray_t* ray_count_fn(ray_t* x) {
    if (ray_is_lazy(x)) AGG_LAZY(x, OP_COUNT);
    if (x->type == RAY_TABLE) return make_i64(ray_table_nrows(x));
    if (x->type == RAY_DICT) {
        /* A .parquet.scan source counts the rows it reads, from the footer;
         * only a dict of one or two keys can be one. */
        int64_t n = ray_dict_len(x);
        if (n == 1 || n == 2) {
            ray_t* scan = ray_parquet_dict_source_rows(x);
            if (scan) return scan;
        }
        return make_i64(n);
    }
    /* String atom: count = string length */
    if (ray_is_atom(x) && (-x->type) == RAY_STR)
        return make_i64((int64_t)ray_str_len(x));
    if (ray_is_vec(x))
        return make_i64(x->len);  /* count = total length including nulls */
    if (!is_list(x)) {
        /* Scalar atom → count 1 */
        if (ray_is_atom(x)) return make_i64(1);
        return ray_error("type", "count: unsupported type %s", ray_type_name(x->type));
    }
    return make_i64(ray_len(x));
}

/* The mean (mode 0), median (mode 1) or q-quantile (mode 2) of a TIMESPAN
 * vector, to the nanosecond: the integer total is exact (128 bits), and the
 * order statistics come from the int64 values, never through a double, so a
 * duration above 2^53 ns (about 104 days) is not rounded and a median of an
 * odd count is one of the inputs.  Null cells are skipped; no value at all
 * is a null duration. */
static ray_t* timespan_vec_stat(ray_t* x, int mode, double q) {
    int64_t len = x->len;
    const int64_t* d = (const int64_t*)ray_data(x);
    bool has_nulls = ray_vec_may_have_nulls(x);
    if (mode == 0) {
        int64_t hi = 0, cnt = 0;
        uint64_t lo = 0;
        for (int64_t i = 0; i < len; i++) {
            if (has_nulls && d[i] == NULL_I64) continue;
            ray_i128_add(&hi, &lo, d[i]);
            cnt++;
        }
        if (cnt == 0) return ray_typed_null(-RAY_TIMESPAN);
        return ray_timespan(ray_i128_div_round(hi, lo, cnt));
    }
    if (len == 0) return ray_typed_null(-RAY_TIMESPAN);
    ray_t* scratch = ray_alloc((size_t)len * sizeof(int64_t));
    if (!scratch) return ray_error("oom", NULL);
    scratch->type = RAY_I64;
    int64_t* a = (int64_t*)ray_data(scratch);
    int64_t n = 0;
    for (int64_t i = 0; i < len; i++)
        if (!has_nulls || d[i] != NULL_I64) a[n++] = d[i];
    scratch->len = n;
    if (n == 0) { ray_release(scratch); return ray_typed_null(-RAY_TIMESPAN); }

    int64_t v;
    if (mode == 1) {
        int64_t k = n / 2;
        nth_element_i64(a, 0, n - 1, k);
        if (n % 2 == 1) v = a[k];
        else {
            int64_t upper = a[k];
            nth_element_i64(a, 0, k - 1, k - 1);
            int64_t hi = 0; uint64_t lo = 0;
            ray_i128_add(&hi, &lo, a[k - 1]);
            ray_i128_add(&hi, &lo, upper);
            v = ray_i128_div_round(hi, lo, 2);
        }
    } else if (n == 1 || q <= 0.0) {
        nth_element_i64(a, 0, n - 1, 0);
        v = a[0];
    } else if (q >= 1.0) {
        nth_element_i64(a, 0, n - 1, n - 1);
        v = a[n - 1];
    } else {
        double pos = q * (double)(n - 1);
        int64_t lower_i = (int64_t)pos;
        double frac = pos - (double)lower_i;
        nth_element_i64(a, 0, n - 1, lower_i);
        v = a[lower_i];
        if (frac > 0.0) {
            nth_element_i64(a, lower_i + 1, n - 1, lower_i + 1);
            /* the endpoints are exact; only the fractional step is a double */
            uint64_t gap = (uint64_t)a[lower_i + 1] - (uint64_t)v;
            uint64_t step = (uint64_t)(frac * (double)gap + 0.5);
            if (step > gap) step = gap;
            v = (int64_t)((uint64_t)v + step);
        }
    }
    ray_release(scratch);
    return ray_timespan(v);
}

ray_t* ray_avg_fn(ray_t* x) {
    if (x->type == -RAY_TIMESPAN) { ray_retain(x); return x; }
    if (x->type == RAY_TIMESPAN) return timespan_vec_stat(x, 0, 0.0);

    if (ray_is_lazy(x)) AGG_LAZY(x, OP_AVG);
    if (RAY_IS_PARTED(x->type)) return agg_parted_avg(x);
    if (ray_is_atom(x)) {
        if (RAY_ATOM_IS_NULL(x)) return ray_typed_null(-RAY_F64);
        if (is_numeric(x)) return make_f64(as_f64(x));
        ray_retain(x); return x;
    }
    if (ray_is_vec(x)) {
        /* Canonical admission: numeric + temporal (→ F64); SYM/STR/GUID are
         * non-numeric → type error (the DAG path otherwise averaged raw ids). */
        ray_t* bad = agg_input_error(OP_AVG, x->type);
        if (bad) return bad;
        /* Integer columns with per-chunk sums: the exact 128-bit total is
         * what the row-wise reduction computes too, so the answers agree
         * bit for bit. */
        if (x->type == RAY_I64 || x->type == RAY_I32 || x->type == RAY_I16 || x->type == RAY_U8) {
            int64_t zh, zn; uint64_t zl;
            if (ray_zone_int_sum128(x, &zh, &zl, &zn)) {
                if (zn == 0) return ray_typed_null(-RAY_F64);
                return make_f64(ray_i128_to_f64(zh, zl) / (double)zn);
            }
        }
        AGG_VEC_VIA_DAG(x, ray_avg, OP_AVG);
    }
    if (!is_list(x)) return ray_error("type", "avg expects a numeric vector, atom, or list, got %s", ray_type_name(x->type));
    int64_t len = ray_len(x);
    /* the answer for every empty vector but a TIMESPAN one (#1790) */
    if (len == 0) return ray_typed_null(-RAY_F64);
    ray_t** elems = (ray_t**)ray_data(x);
    if (!is_numeric(elems[0])) return agg_list_not_numeric(elems, len, elems[0], ray_avg_fn, "avg");
    double sum = 0.0;
    int64_t cnt = 0;
    for (int64_t i = 0; i < len; i++) {
        if (!is_numeric(elems[i])) return ray_error("type", "avg: list elements must be numeric, got %s", ray_type_name(elems[i]->type));
        if (RAY_ATOM_IS_NULL(elems[i])) continue;
        sum += as_f64(elems[i]); cnt++;
    }
    if (cnt == 0) return ray_typed_null(-RAY_F64);
    return make_f64(sum / (double)cnt);
}

ray_t* ray_min_fn(ray_t* x) {
    if (ray_is_lazy(x)) AGG_LAZY(x, OP_MIN);
    if (RAY_IS_PARTED(x->type)) return agg_parted_minmax(x, 0);
    if (ray_is_atom(x)) { ray_retain(x); return x; }
    if (ray_is_vec(x)) {
        if (x->type == RAY_TIMESPAN) {
            const int64_t* d = ray_data(x);
            /* the null (INT64_MIN) would win a <, so it is skipped.  best stays 0Wn
             * when no value is there or 0Wn is the least: only then is a 0Wn
             * looked for, so the main loop stays as plain as dev's. */
            int64_t best = INT64_MAX;
            for (int64_t i = 0; i < x->len; i++)
                if (d[i] != NULL_I64 && d[i] < best) best = d[i];
            if (best == INT64_MAX) {
                bool seen = false;
                for (int64_t i = 0; i < x->len && !seen; i++) seen = d[i] == INT64_MAX;
                if (!seen) return ray_typed_null(-RAY_TIMESPAN);
            }
            return ray_timespan(best);
        }
        /* Per-chunk zone index fast path: O(n_chunks) instead of O(n_rows).
         * Only valid when the index was built for the column's current len
         * (mutation paths call ray_index_drop). */
        if (ray_index_kind(x) == RAY_IDX_CHUNK_ZONE) {
            ray_index_t* ix = ray_index_payload(x->index);
            if (ix->built_for_len == x->len && ix->u.chunk_zone.mins) {
                uint32_t n_chunks = ix->u.chunk_zone.n_chunks;
                if (ix->u.chunk_zone.is_f64) {
                    const double* mins = (const double*)ray_data(ix->u.chunk_zone.mins);
                    double mn = INFINITY;
                    for (uint32_t g = 0; g < n_chunks; g++)
                        if (mins[g] < mn) mn = mins[g];
                    /* the F32 zone is held as doubles: answer at the column's width */
                    if (x->type == RAY_F32)
                        return mn == INFINITY ? ray_typed_null(-RAY_F32) : ray_f32(ray_f64_to_f32_fin(mn));
                    if (mn == INFINITY) return ray_typed_null(-RAY_F64);
                    return make_f64(mn);
                } else {
                    const int64_t* mins = (const int64_t*)ray_data(ix->u.chunk_zone.mins);
                    int64_t mn = INT64_MAX;
                    for (uint32_t g = 0; g < n_chunks; g++)
                        if (mins[g] < mn) mn = mins[g];
                    /* All-null is what the non-null counts say when the
                     * zone has them; the sentinel alone cannot tell a
                     * column of INT64_MAX values from an empty one. */
                    int64_t zs_, zn_;
                    bool have_nn = ray_zone_int_sum(x, &zs_, &zn_);
                    if (have_nn ? zn_ == 0 : mn == INT64_MAX) return ray_typed_null(-x->type);
                    /* Preserve the column's storage width on the result. */
                    switch (x->type) {
                    case RAY_BOOL:      return ray_bool((bool)mn);
                    case RAY_U8:        return ray_u8((uint8_t)mn);
                    case RAY_I16:       return ray_i16((int16_t)mn);
                    case RAY_I32:       return ray_i32((int32_t)mn);
                    case RAY_DATE:      return ray_date((int32_t)mn);
                    case RAY_TIME:      return ray_time(mn);
                    case RAY_TIMESPAN: return ray_timespan(mn);
                    case RAY_TIMESTAMP: return ray_timestamp(mn);
                    default:            return ray_i64(mn);
                    }
                }
            }
        }
        AGG_VEC_VIA_DAG(x, ray_min_op, OP_MIN);
    }
    if (!is_list(x)) return ray_error("type", "min expects a vector, atom, or list, got %s", ray_type_name(x->type));
    int64_t len = ray_len(x);
    if (len == 0) return ray_error("domain", "min: empty list has no minimum");
    ray_t** elems = (ray_t**)ray_data(x);
    if (!is_numeric(elems[0])) return agg_list_not_numeric(elems, len, elems[0], ray_min_fn, "min");
    int has_float = 0, found = 0;
    double fmin = 0;
    /* the winning cell: its integer value is read once, whatever its width
     * (a B8, U8, I16 or I32 winner answered 0, #2015) */
    ray_t* wmin = NULL;
    for (int64_t i = 0; i < len; i++) {
        if (!is_numeric(elems[i])) return ray_error("type", "min: list elements must be numeric, got %s", ray_type_name(elems[i]->type));
        if (elems[i]->type == -RAY_F64 || elems[i]->type == -RAY_F32) has_float = 1;
        if (RAY_ATOM_IS_NULL(elems[i])) continue;
        double v = as_f64(elems[i]);
        if (!found || v < fmin) { fmin = v; wmin = elems[i]; found = 1; }
    }
    if (!found) return ray_typed_null(has_float ? -RAY_F64 : -RAY_I64);
    return has_float ? make_f64(fmin) : make_i64(elem_as_i64(wmin));
}

ray_t* ray_max_fn(ray_t* x) {
    if (ray_is_lazy(x)) AGG_LAZY(x, OP_MAX);
    if (RAY_IS_PARTED(x->type)) return agg_parted_minmax(x, 1);
    if (ray_is_atom(x)) { ray_retain(x); return x; }
    if (ray_is_vec(x)) {
        if (x->type == RAY_TIMESPAN) {
            const int64_t* d = ray_data(x);
            /* the null (INT64_MIN) never wins a >: starting from it, best stays null
             * exactly when no value is there, and -0Wn still wins */
            int64_t best = NULL_I64;
            for (int64_t i = 0; i < x->len; i++)
                if (d[i] > best) best = d[i];
            return best == NULL_I64 ? ray_typed_null(-RAY_TIMESPAN) : ray_timespan(best);
        }
        if (ray_index_kind(x) == RAY_IDX_CHUNK_ZONE) {
            ray_index_t* ix = ray_index_payload(x->index);
            if (ix->built_for_len == x->len && ix->u.chunk_zone.maxs) {
                uint32_t n_chunks = ix->u.chunk_zone.n_chunks;
                if (ix->u.chunk_zone.is_f64) {
                    const double* maxs = (const double*)ray_data(ix->u.chunk_zone.maxs);
                    double mx = -INFINITY;
                    for (uint32_t g = 0; g < n_chunks; g++)
                        if (maxs[g] > mx) mx = maxs[g];
                    /* the F32 zone is held as doubles: answer at the column's width */
                    if (x->type == RAY_F32)
                        return mx == -INFINITY ? ray_typed_null(-RAY_F32) : ray_f32(ray_f64_to_f32_fin(mx));
                    if (mx == -INFINITY) return ray_typed_null(-RAY_F64);
                    return make_f64(mx);
                } else {
                    const int64_t* maxs = (const int64_t*)ray_data(ix->u.chunk_zone.maxs);
                    int64_t mx = INT64_MIN;
                    for (uint32_t g = 0; g < n_chunks; g++)
                        if (maxs[g] > mx) mx = maxs[g];
                    /* All-null is what the non-null counts say when the
                     * zone has them; the sentinel alone cannot tell a
                     * column of INT64_MIN values from an empty one. */
                    int64_t zs_, zn_;
                    bool have_nn = ray_zone_int_sum(x, &zs_, &zn_);
                    if (have_nn ? zn_ == 0 : mx == INT64_MIN) return ray_typed_null(-x->type);
                    switch (x->type) {
                    case RAY_BOOL:      return ray_bool((bool)mx);
                    case RAY_U8:        return ray_u8((uint8_t)mx);
                    case RAY_I16:       return ray_i16((int16_t)mx);
                    case RAY_I32:       return ray_i32((int32_t)mx);
                    case RAY_DATE:      return ray_date((int32_t)mx);
                    case RAY_TIME:      return ray_time(mx);
                    case RAY_TIMESPAN: return ray_timespan(mx);
                    case RAY_TIMESTAMP: return ray_timestamp(mx);
                    default:            return ray_i64(mx);
                    }
                }
            }
        }
        AGG_VEC_VIA_DAG(x, ray_max_op, OP_MAX);
    }
    if (!is_list(x)) return ray_error("type", "max expects a vector, atom, or list, got %s", ray_type_name(x->type));
    int64_t len = ray_len(x);
    if (len == 0) return ray_error("domain", "max: empty list has no maximum");
    ray_t** elems = (ray_t**)ray_data(x);
    if (!is_numeric(elems[0])) return agg_list_not_numeric(elems, len, elems[0], ray_max_fn, "max");
    int has_float = 0, found = 0;
    double fmax = 0;
    /* the winning cell: its integer value is read once, whatever its width
     * (a B8, U8, I16 or I32 winner answered 0, #2015) */
    ray_t* wmax = NULL;
    for (int64_t i = 0; i < len; i++) {
        if (!is_numeric(elems[i])) return ray_error("type", "max: list elements must be numeric, got %s", ray_type_name(elems[i]->type));
        if (elems[i]->type == -RAY_F64 || elems[i]->type == -RAY_F32) has_float = 1;
        if (RAY_ATOM_IS_NULL(elems[i])) continue;
        double v = as_f64(elems[i]);
        if (!found || v > fmax) { fmax = v; wmax = elems[i]; found = 1; }
    }
    if (!found) return ray_typed_null(has_float ? -RAY_F64 : -RAY_I64);
    return has_float ? make_f64(fmax) : make_i64(elem_as_i64(wmax));
}

/* Whether a lazy value is known to hold no null: a chain of ops that only
 * reorder or drop cells (asc, desc, reverse, distinct) over a literal or a
 * table column without nulls.  Then the DAG's first / last, which skip nulls,
 * take the positional cell, and the first(asc) -> min idiom still applies. */
static bool lazy_null_free(ray_t* x) {
    if (!x || x->type != RAY_LAZY) return false;
    /* a shared or settled handle is not walked: another owner may be
     * settling it (graph.c, #1860); not known null-free, no shortcut */
    if (__atomic_load_n(&x->rc, __ATOMIC_RELAXED) > 1) return false;
    ray_graph_t* g = RAY_LAZY_GRAPH(x);
    if (RAY_LAZY_G_STATE(g)) return false;
    ray_op_t* op = RAY_LAZY_OP(x);
    if (!g || !op) return false;
    while (op && (op->opcode == OP_ASC || op->opcode == OP_DESC ||
                  op->opcode == OP_REVERSE || op->opcode == OP_DISTINCT))
        op = op->arity >= 1 ? op_child(g, op, 0) : NULL;
    if (!op) return false;
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return false;
    if (op->opcode == OP_CONST)
        return ext->literal && ray_is_vec(ext->literal) && ext->literal->type != RAY_LIST &&
               !ray_vec_has_nulls(ext->literal);
    if (op->opcode == OP_SCAN) {
        uint16_t stored = 0;
        memcpy(&stored, op->pad, sizeof(uint16_t));
        ray_t* tbl = stored > 0 ? (g->tables && (uint16_t)(stored - 1) < g->n_tables ? g->tables[stored - 1] : NULL)
                                : g->table;
        ray_col_meta_t m;
        if (!tbl || !ray_table_col_meta(tbl, ext->sym, &m)) return false;
        if (!ray_is_vector_type(m.type) || m.type == RAY_LIST) return false;
        return !ray_table_col_has_nulls(tbl, ext->sym);
    }
    return false;
}

/* first / last of a lazy value, positional (#1420): a column reference reads
 * its row; a chain known to hold no null keeps the DAG op (and its idioms);
 * anything else is materialized and its cell taken. */
static ray_t* edge_of_lazy(ray_t* x, bool last) {
    bool done;
    ray_t* r = colref_answer(x, last ? OP_LAST : OP_FIRST, &done);
    if (done) return r;
    if (lazy_null_free(x)) return ray_lazy_append(x, last ? OP_LAST : OP_FIRST);
    ray_retain(x);                                     /* materialize consumes one reference */
    ray_t* v = ray_lazy_materialize(x);
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
    r = last ? ray_last_fn(v) : ray_first_fn(v);
    ray_release(v);
    return r;
}

ray_t* ray_first_fn(ray_t* x) {
    if (ray_is_lazy(x)) return edge_of_lazy(x, false);
    /* A .parquet.scan source is the table it reads: its first row. */
    ray_t* scan = ray_parquet_source_table(x);
    if (scan) {
        if (RAY_IS_ERR(scan)) return scan;
        ray_t* r = ray_first_fn(scan); ray_release(scan); return r;
    }
    /* String first: return first char */
    if (ray_is_atom(x) && (-x->type) == RAY_STR) {
        size_t slen = ray_str_len(x);
        if (slen == 0) return ray_error("domain", "first: empty string has no first char");
        const char* p = ray_str_ptr(x);
        return ray_str(p, 1);
    }
    if (ray_is_atom(x)) { ray_retain(x); return x; }
    /* Table first: return first row as dict */
    if (x->type == RAY_TABLE) {
        if (ray_table_nrows(x) == 0) return ray_error("domain", "first: empty table has no first row");
        ray_t* idx = make_i64(0);
        ray_t* result = ray_at_fn(x, idx);
        ray_release(idx);
        return result;
    }
    if (ray_is_vec(x)) {
        if (ray_len(x) == 0) return ray_typed_null(-x->type);
        /* A direct call is positional for every type, nulls included (#1420):
         * inside a select the query's own first/last skips them (#1368). */
        int alloc = 0;
        return collection_elem(x, 0, &alloc);
    }
    if (!is_list(x)) return ray_error("type", "first: unsupported type %s", ray_type_name(x->type));
    if (ray_len(x) == 0) return ray_typed_null(-RAY_I64);
    ray_t* elem = ((ray_t**)ray_data(x))[0];
    ray_retain(elem);
    return elem;
}

ray_t* ray_last_fn(ray_t* x) {
    if (ray_is_lazy(x)) return edge_of_lazy(x, true);
    /* A .parquet.scan source is the table it reads: its last row. */
    ray_t* scan = ray_parquet_source_table(x);
    if (scan) {
        if (RAY_IS_ERR(scan)) return scan;
        ray_t* r = ray_last_fn(scan); ray_release(scan); return r;
    }
    /* String last: return last char */
    if (ray_is_atom(x) && (-x->type) == RAY_STR) {
        size_t slen = ray_str_len(x);
        if (slen == 0) return ray_error("domain", "last: empty string has no last char");
        const char* p = ray_str_ptr(x);
        return ray_str(p + slen - 1, 1);
    }
    if (ray_is_atom(x)) { ray_retain(x); return x; }
    /* Table last: return last row as dict */
    if (x->type == RAY_TABLE) {
        int64_t nrows = ray_table_nrows(x);
        if (nrows == 0) return ray_error("domain", "last: empty table has no last row");
        ray_t* idx = make_i64(nrows - 1);
        ray_t* result = ray_at_fn(x, idx);
        ray_release(idx);
        return result;
    }
    if (ray_is_vec(x)) {
        if (ray_len(x) == 0) return ray_typed_null(-x->type);
        /* Positional for every type: see ray_first_fn. */
        int alloc = 0;
        return collection_elem(x, ray_len(x) - 1, &alloc);
    }
    if (!is_list(x)) return ray_error("type", "last: unsupported type %s", ray_type_name(x->type));
    int64_t len = ray_len(x);
    if (len == 0) return ray_typed_null(-RAY_I64);
    ray_t* elem = ((ray_t**)ray_data(x))[len - 1];
    ray_retain(elem);
    return elem;
}

/* Helper: copy non-null vec elements to double scratch buffer, compacted.
 * scratch->len is set to the number of non-null values copied.
 * Returns scratch ray_t* (caller must ray_release), or error. */
/* The vector types med, quantile, var and stddev read (vec_to_f64_scratch,
 * var_shifted_scratch); any other is a type error, empty or not (#1677). */
static bool vec_stat_type_ok(int8_t t) {
    switch (t) {
    case RAY_I64: case RAY_TIMESTAMP: case RAY_TIMESPAN:
    case RAY_F64: case RAY_F32: case RAY_I32: case RAY_DATE: case RAY_TIME:
    case RAY_I16: case RAY_U8: case RAY_BOOL:
        return true;
    default:
        return false;
    }
}

static ray_t* vec_to_f64_scratch(ray_t* x, double** out_vals) {
    int64_t len = ray_len(x);
    ray_t* scratch = ray_alloc(len * sizeof(double));
    if (!scratch) return ray_error("oom", NULL);
    scratch->type = RAY_F64;
    double* vals = (double*)ray_data(scratch);
    int64_t cnt = 0;
    if (x->type == RAY_I64) {
        int64_t* d = (int64_t*)ray_data(x);
        for (int64_t i = 0; i < len; i++) { if (!ray_vec_is_null(x, i)) vals[cnt++] = (double)d[i]; }
    } else if (x->type == RAY_F64) {
        double* d = (double*)ray_data(x);
        for (int64_t i = 0; i < len; i++) { if (!ray_vec_is_null(x, i)) vals[cnt++] = d[i]; }
    } else if (x->type == RAY_F32) {
        float* d = (float*)ray_data(x);
        for (int64_t i = 0; i < len; i++) { if (!ray_vec_is_null(x, i)) vals[cnt++] = (double)d[i]; }
    } else if (x->type == RAY_I32) {
        int32_t* d = (int32_t*)ray_data(x);
        for (int64_t i = 0; i < len; i++) { if (!ray_vec_is_null(x, i)) vals[cnt++] = (double)d[i]; }
    } else if (x->type == RAY_I16) {
        int16_t* d = (int16_t*)ray_data(x);
        for (int64_t i = 0; i < len; i++) { if (!ray_vec_is_null(x, i)) vals[cnt++] = (double)d[i]; }
    } else if (x->type == RAY_U8 || x->type == RAY_BOOL) {
        uint8_t* d = (uint8_t*)ray_data(x);
        for (int64_t i = 0; i < len; i++) { if (!ray_vec_is_null(x, i)) vals[cnt++] = (double)d[i]; }
    } else if (x->type == RAY_DATE || x->type == RAY_TIME) {
        /* temporal stored as int32 days/ms — avg/var/stddev compute over the
         * raw counts (result F64), per the canonical admission table. */
        int32_t* d = (int32_t*)ray_data(x);
        for (int64_t i = 0; i < len; i++) { if (!ray_vec_is_null(x, i)) vals[cnt++] = (double)d[i]; }
    } else if (x->type == RAY_TIMESTAMP || x->type == RAY_TIMESPAN) {
        int64_t* d = (int64_t*)ray_data(x);
        for (int64_t i = 0; i < len; i++) { if (!ray_vec_is_null(x, i)) vals[cnt++] = (double)d[i]; }
    } else {
        ray_release(scratch);
        return ray_error("type", "expects a numeric or temporal vector, got %s", ray_type_name(x->type));
    }
    scratch->len = cnt;
    *out_vals = vals;
    return scratch;
}

static ray_t* med_f64(ray_t* x) {
    /* The dispatcher always materialises non-LAZY_AWARE fn args, so x
     * is already concrete here. */
    if (RAY_IS_ERR(x)) return x;
    /* Scalar: median of single value → f64 */
    if (ray_is_atom(x)) {
        if (RAY_ATOM_IS_NULL(x)) return ray_typed_null(-RAY_F64);
        if (is_numeric(x)) return make_f64(as_f64(x));
        return ray_error("type", "med expects a numeric atom, got %s", ray_type_name(x->type));
    }
    int64_t len;
    ray_t* scratch = NULL;
    double* vals = NULL;

    if (ray_is_vec(x)) {
        len = ray_len(x);
        /* an empty vector is checked for its type like any other (#1677) */
        if (len == 0 && vec_stat_type_ok(x->type)) return ray_typed_null(-RAY_F64);
        scratch = vec_to_f64_scratch(x, &vals);
        if (RAY_IS_ERR(scratch)) return scratch;
    } else if (is_list(x)) {
        len = ray_len(x);
        if (len == 0) return ray_typed_null(-RAY_F64);
        ray_t** elems = (ray_t**)ray_data(x);
        scratch = ray_alloc(len * sizeof(double));
        if (!scratch) return ray_error("oom", NULL);
        scratch->type = RAY_F64;
        scratch->len = 0;
        vals = (double*)ray_data(scratch);
        int64_t cnt_l = 0;
        for (int64_t i = 0; i < len; i++) {
            if (ray_is_atom(elems[i]) && RAY_ATOM_IS_NULL(elems[i])) continue;
            /* nulls are skipped first, so a list of null cells is
             * answered here, and the error names this cell */
            if (!is_numeric(elems[i])) {
                ray_release(scratch);
                return agg_list_not_numeric(elems, len, elems[i], ray_med_fn, "med");
            }
            vals[cnt_l++] = as_f64(elems[i]);
        }
        scratch->len = cnt_l;
    } else {
        return ray_error("type", "med expects a numeric atom, vector, or list, got %s", ray_type_name(x->type));
    }

    /* scratch->len holds the count of non-null values (already compacted) */
    int64_t cnt = scratch->len;
    if (cnt == 0) { ray_release(scratch); return ray_typed_null(-RAY_F64); }

    /* O(n) average partial-sort.  Two-call quantile-interpolator
     * pattern: for odd n one nth_element places the middle; for even
     * n a second nth_element on the right half locates the upper
     * middle.  Replaces an O(n^2) insertion sort that hung for
     * groups larger than ~10k. */
    int64_t k = cnt / 2;
    double median;
    if (cnt % 2 == 1) {
        nth_element_dbl(vals, 0, cnt - 1, k);
        median = vals[k];
    } else {
        nth_element_dbl(vals, 0, cnt - 1, k - 1);
        nth_element_dbl(vals, k, cnt - 1, k);
        median = (vals[k - 1] + vals[k]) / 2.0;
    }
    ray_release(scratch);
    return make_f64(median);
}

/* The median of durations is a duration, rounded to the nanosecond. */
ray_t* ray_med_fn(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x;
    /* the median of one duration is that duration (a null stays null) */
    if (x->type == -RAY_TIMESPAN) { ray_retain(x); return x; }
    if (x->type == RAY_TIMESPAN) return timespan_vec_stat(x, 1, 0.0);
    return med_f64(x);
}

ray_t* ray_mode_fn(ray_t* x) {
    if (RAY_IS_ERR(x)) return x;
    if (ray_is_atom(x)) {
        ray_retain(x);
        return x;
    }
    if (!ray_is_vec(x) && !is_list(x))
        return ray_error("type", "mode expects an atom, vector, or list, got %s", ray_type_name(x->type));
    if (ray_len(x) == 0) {
        int8_t nt = ray_is_vec(x) ? (int8_t)(-x->type) : (int8_t)(-RAY_I64);
        return ray_typed_null(nt);
    }

    ray_t* groups = ray_group_indices_fn(x);
    if (!groups || RAY_IS_ERR(groups))
        return groups ? groups : ray_error("oom", NULL);

    ray_t* keys = ray_dict_keys(groups);
    ray_t* vals = ray_dict_vals(groups);
    if (!keys || !vals || vals->type != RAY_LIST) {
        ray_release(groups);
        return ray_error("type", "mode: failed to group input");
    }

    int64_t best = -1;
    int64_t best_count = -1;
    ray_t** idx_vecs = (ray_t**)ray_data(vals);
    for (int64_t i = 0; i < ray_len(vals); i++) {
        bool is_null_key = false;
        if (keys->type == RAY_LIST) {
            ray_t* k = ((ray_t**)ray_data(keys))[i];
            is_null_key = ray_is_atom(k) && RAY_ATOM_IS_NULL(k);
        } else {
            is_null_key = ray_vec_is_null(keys, i);
        }
        if (is_null_key) continue;
        int64_t cnt = idx_vecs[i] ? ray_len(idx_vecs[i]) : 0;
        if (cnt > best_count) {
            best = i;
            best_count = cnt;
        }
    }

    if (best < 0) {
        ray_release(groups);
        int8_t nt = ray_is_vec(x) ? (int8_t)(-x->type) : (int8_t)(-RAY_I64);
        return ray_typed_null(nt);
    }

    int alloc = 0;
    ray_t* out = collection_elem(keys, best, &alloc);
    if (!out || RAY_IS_ERR(out)) {
        ray_release(groups);
        return out ? out : ray_error("oom", NULL);
    }
    if (!alloc) ray_retain(out);
    ray_release(groups);
    return out;
}

/* The probability argument of quantile (scale 1) or percentile (scale
 * 100): NULL and *out_q in 0..1, or the builtin's error.  A select's
 * quantile checks its probability with it too (query.c). */
ray_t* ray_quantile_prob_arg(ray_t* q_obj, double scale, const char* name,
                             double* out_q) {
    if (!q_obj || !ray_is_atom(q_obj) || !is_numeric(q_obj))
        return ray_error("type", "%s: probability must be a numeric atom", name);
    if (RAY_ATOM_IS_NULL(q_obj))
        return ray_error("domain", "%s: probability must be non-null", name);
    double raw = as_f64(q_obj);
    if (!__builtin_isfinite(raw))
        return ray_error("domain", "%s: probability must be finite", name);
    if (raw < 0.0 || raw > scale)
        return ray_error("domain", "%s: probability out of range", name);
    *out_q = raw / scale;
    return NULL;
}

double ray_nth_dbl_inplace(double* a, int64_t n, int64_t k) {
    if (!a || n <= 0 || k < 0 || k >= n) return NULL_F64;
    nth_element_dbl(a, 0, n - 1, k);
    return a[k];
}

double ray_quantile_dbl_inplace(double* a, int64_t n, double q) {
    if (n <= 0) return 0.0;
    if (n == 1) return a[0];
    if (q <= 0.0) {
        nth_element_dbl(a, 0, n - 1, 0);
        return a[0];
    }
    if (q >= 1.0) {
        nth_element_dbl(a, 0, n - 1, n - 1);
        return a[n - 1];
    }
    double pos = q * (double)(n - 1);
    int64_t lo = (int64_t)pos;
    double frac = pos - (double)lo;
    if (frac <= 0.0) {
        nth_element_dbl(a, 0, n - 1, lo);
        return a[lo];
    }
    int64_t hi = lo + 1;
    nth_element_dbl(a, 0, n - 1, lo);
    double lower = a[lo];
    nth_element_dbl(a, hi, n - 1, hi);
    double upper = a[hi];
    return lower + frac * (upper - lower);
}

static ray_t* quantile_core(ray_t* x, double q, const char* name);

/* agg_list_not_numeric for quantile and percentile, whose answer also
 * takes the probability q (#2018). */
__attribute__((noinline, cold))
static ray_t* quantile_list_not_numeric(ray_t* x, ray_t* el, double q, const char* name) {
    ray_t* v = ray_atoms_uniform_vec((ray_t**)ray_data(x), ray_len(x));
    if (v && RAY_IS_ERR(v)) return v;
    if (v) {
        ray_t* r = quantile_core(v, q, name);
        ray_release(v);
        if (!r || !RAY_IS_ERR(r)) return r;
        ray_error_free(r);
    }
    return ray_error("type", "%s: list elements must be numeric, got %s", name, ray_type_name(el->type));
}

static ray_t* quantile_f64(ray_t* x, double q, const char* name) {
    if (RAY_IS_ERR(x)) return x;
    if (ray_is_atom(x)) {
        if (RAY_ATOM_IS_NULL(x)) return ray_typed_null(-RAY_F64);
        if (is_numeric(x)) return make_f64(as_f64(x));
        return ray_error("type", "%s expects a numeric atom, got %s", name, ray_type_name(x->type));
    }

    int64_t len;
    ray_t* scratch = NULL;
    double* vals = NULL;

    if (ray_is_vec(x)) {
        len = ray_len(x);
        /* an empty vector is checked for its type like any other (#1677) */
        if (len == 0 && vec_stat_type_ok(x->type)) return ray_typed_null(-RAY_F64);
        scratch = vec_to_f64_scratch(x, &vals);
        if (RAY_IS_ERR(scratch)) return scratch;
    } else if (is_list(x)) {
        len = ray_len(x);
        if (len == 0) return ray_typed_null(-RAY_F64);
        ray_t** elems = (ray_t**)ray_data(x);
        scratch = ray_alloc(len * sizeof(double));
        if (!scratch) return ray_error("oom", NULL);
        scratch->type = RAY_F64;
        scratch->len = 0;
        vals = (double*)ray_data(scratch);
        int64_t cnt_l = 0;
        for (int64_t i = 0; i < len; i++) {
            if (ray_is_atom(elems[i]) && RAY_ATOM_IS_NULL(elems[i])) continue;
            /* nulls are skipped first, so a list of null cells is
             * answered here, and the error names this cell */
            if (!is_numeric(elems[i])) {
                ray_release(scratch);
                return quantile_list_not_numeric(x, elems[i], q, name);
            }
            vals[cnt_l++] = as_f64(elems[i]);
        }
        scratch->len = cnt_l;
    } else {
        return ray_error("type", "%s expects a numeric atom, vector, or list, got %s", name, ray_type_name(x->type));
    }

    int64_t cnt = scratch->len;
    if (cnt == 0) {
        ray_release(scratch);
        return ray_typed_null(-RAY_F64);
    }
    double v = ray_quantile_dbl_inplace(vals, cnt, q);
    ray_release(scratch);
    return make_f64(v);
}

/* A quantile of durations is a duration, rounded to the nanosecond. */
static ray_t* quantile_core(ray_t* x, double q, const char* name) {
    if (!x || RAY_IS_ERR(x)) return x;
    if (x->type == -RAY_TIMESPAN) { ray_retain(x); return x; }
    if (x->type == RAY_TIMESPAN) return timespan_vec_stat(x, 2, q);
    return quantile_f64(x, q, name);
}

ray_t* ray_quantile_fn(ray_t* x, ray_t* q_obj) {
    double q = 0.0;
    ray_t* err = ray_quantile_prob_arg(q_obj, 1.0, "quantile", &q);
    if (err) return err;
    return quantile_core(x, q, "quantile");
}

ray_t* ray_percentile_fn(ray_t* x, ray_t* p_obj) {
    double q = 0.0;
    ray_t* err = ray_quantile_prob_arg(p_obj, 100.0, "percentile", &q);
    if (err) return err;
    return quantile_core(x, q, "percentile");
}

static ray_t* var_stddev_core(ray_t* x, int sample, int take_sqrt);


/* In-place exact median over a flat double buffer.  Caller owns the
 * buffer; we permute its elements via nth_element_dbl.  Returns NaN
 * if n <= 0 (caller must filter that case if a typed-null is needed).
 *
 * Used by the per-group median fast path in query.c which avoids the
 * full ray_med_fn slice-allocation cost — see aggr_med_per_group_buf. */
double ray_median_dbl_inplace(double* a, int64_t n) {
    if (n <= 0) return 0.0;
    if (n == 1) return a[0];
    int64_t k = n / 2;
    if (n % 2 == 1) {
        nth_element_dbl(a, 0, n - 1, k);
        return a[k];
    }
    nth_element_dbl(a, 0, n - 1, k - 1);
    nth_element_dbl(a, k, n - 1, k);
    return (a[k - 1] + a[k]) / 2.0;
}


/* The standard deviation of durations is a duration (a variance is a squared
 * duration and stays F64), rounded to the nanosecond. */
static ray_t* stddev_core(ray_t* x, int sample) {
    ray_t* r = var_stddev_core(x, sample, 1);
    return x && x->type == RAY_TIMESPAN ? ray_timespan_of_f64_atom(r) : r;
}

ray_t* ray_dev_fn(ray_t* x) { return stddev_core(x, 0); }

/* A numeric vector's non-null values as their differences from its first
 * non-null one, into a fresh F64 scratch (#1666): an integer's difference
 * exact in integer arithmetic (rounded once, to double, as the grouped
 * routes take it), a float's in double.  Its spread, not its magnitude,
 * then sets the error of the two passes over it.  Nulls are tested only on a
 * vector that may hold them, as ray_vec_is_null would. */
#define VAR_SHIFT_I(T)                                                         \
    do {                                                                       \
        const T* d = (const T*)ray_data(x);                                    \
        for (int64_t i = 0; i < len; i++) {                                    \
            if (hn && ray_vec_is_null(x, i)) continue;                         \
            int64_t v = (int64_t)d[i];                                         \
            if (!seen) { k = v; seen = true; }                                 \
            int64_t dv;                                                        \
            vals[cnt++] = __builtin_sub_overflow(v, k, &dv) ? (double)v - (double)k : (double)dv; \
        }                                                                      \
    } while (0)
#define VAR_SHIFT_F(T)                                                         \
    do {                                                                       \
        const T* d = (const T*)ray_data(x);                                    \
        for (int64_t i = 0; i < len; i++) {                                    \
            if (hn && ray_vec_is_null(x, i)) continue;                         \
            double v = (double)d[i];                                           \
            if (!seen) { kf = v; seen = true; }                                \
            vals[cnt++] = v - kf;                                              \
        }                                                                      \
    } while (0)
static ray_t* var_shifted_scratch(ray_t* x, double** out_vals) {
    int64_t len = ray_len(x);
    bool hn = ray_vec_may_have_nulls(x), seen = false;
    int64_t k = 0, cnt = 0;
    double kf = 0.0;
    double* vals;
    switch (x->type) {
    case RAY_I64: case RAY_TIMESTAMP: case RAY_TIMESPAN:
    case RAY_F64: case RAY_F32: case RAY_I32: case RAY_DATE: case RAY_TIME:
    case RAY_I16: case RAY_U8: case RAY_BOOL:
        break;
    default:
        return ray_error("type", "expects a numeric or temporal vector, got %s", ray_type_name(x->type));
    }
    ray_t* scratch = ray_alloc(len * sizeof(double));
    if (!scratch) return ray_error("oom", NULL);
    scratch->type = RAY_F64;
    vals = (double*)ray_data(scratch);
    switch (x->type) {
    case RAY_I64: case RAY_TIMESTAMP: case RAY_TIMESPAN: VAR_SHIFT_I(int64_t); break;
    case RAY_I32: case RAY_DATE: case RAY_TIME:          VAR_SHIFT_I(int32_t); break;
    case RAY_I16:                                        VAR_SHIFT_I(int16_t); break;
    case RAY_U8: case RAY_BOOL:                          VAR_SHIFT_I(uint8_t); break;
    case RAY_F64:                                        VAR_SHIFT_F(double);  break;
    default:                                             VAR_SHIFT_F(float);   break;
    }
    scratch->len = cnt;
    *out_vals = vals;
    return scratch;
}
#undef VAR_SHIFT_I
#undef VAR_SHIFT_F

/* Shared core for variance / stddev in sample or population mode.
 * sample=1 -> divide sum-of-squares by (n-1); sample=0 -> divide by n.
 * take_sqrt=1 -> stddev; take_sqrt=0 -> variance. */
static ray_t* var_stddev_core(ray_t* x, int sample, int take_sqrt) {
    /* The dispatcher always materialises non-LAZY_AWARE fn args, so x
     * is already concrete here. */
    if (RAY_IS_ERR(x)) return x;
    if (ray_is_atom(x)) {
        if (RAY_ATOM_IS_NULL(x)) return ray_typed_null(-RAY_F64);
        if (is_numeric(x)) return sample ? ray_typed_null(-RAY_F64) : make_f64(0.0);
        return ray_error("type", "var/stddev expects a numeric atom, got %s", ray_type_name(x->type));
    }

    double* vals = NULL;
    ray_t*  scratch = NULL;
    int64_t cnt = 0;

    if (ray_is_vec(x)) {
        /* an empty vector is checked for its type like any other (#1677) */
        if (ray_len(x) == 0 && vec_stat_type_ok(x->type)) return ray_typed_null(-RAY_F64);
        scratch = var_shifted_scratch(x, &vals);
        if (RAY_IS_ERR(scratch)) return scratch;
        cnt = scratch->len;
    } else if (is_list(x)) {
        int64_t len = ray_len(x);
        if (len == 0) return ray_typed_null(-RAY_F64);
        ray_t** elems = (ray_t**)ray_data(x);
        if (!is_numeric(elems[0]))
            return agg_list_not_numeric(elems, len, elems[0],
                                        take_sqrt ? (sample ? ray_stddev_fn : ray_dev_fn)
                                                  : (sample ? ray_var_fn : ray_var_pop_fn),
                                        "var/stddev");
        /* Use a fresh f64 vec as a scratch buffer so we reuse the vec path's cleanup. */
        scratch = ray_vec_new(RAY_F64, len);
        if (RAY_IS_ERR(scratch)) return scratch;
        vals = (double*)ray_data(scratch);
        for (int64_t i = 0; i < len; i++) {
            if (!is_numeric(elems[i])) { ray_release(scratch); return ray_error("type", "var/stddev: list elements must be numeric, got %s", ray_type_name(elems[i]->type)); }
            if (!RAY_ATOM_IS_NULL(elems[i])) vals[cnt++] = as_f64(elems[i]);
        }
        scratch->len = cnt;
        /* about the first value, as a vector's (var_shifted_scratch) */
        for (int64_t i = cnt - 1; i >= 0; i--) vals[i] -= vals[0];
    } else {
        return ray_error("type", "var/stddev expects a numeric atom, vector, or list, got %s", ray_type_name(x->type));
    }

    if (cnt == 0 || (sample && cnt <= 1)) {
        ray_release(scratch);
        return ray_typed_null(-RAY_F64);
    }

    double sum = 0.0;
    for (int64_t i = 0; i < cnt; i++) sum += vals[i];
    double mean = sum / (double)cnt;
    double sqdiff = 0.0;
    for (int64_t i = 0; i < cnt; i++) { double d = vals[i] - mean; sqdiff += d * d; }
    ray_release(scratch);
    double divisor = sample ? (double)(cnt - 1) : (double)cnt;
    double v = sqdiff / divisor;
    /* an intermediate that overflowed is null, never a number (#1669) */
    if (!isfinite(sum) || !isfinite(v)) return ray_typed_null(-RAY_F64);
    return make_f64(take_sqrt ? sqrt(v) : v);
}

ray_t* ray_stddev_fn(ray_t* x)     { return stddev_core(x, 1); }
ray_t* ray_var_fn(ray_t* x)        { return var_stddev_core(x, 1, 0); }
ray_t* ray_var_pop_fn(ray_t* x)    { return var_stddev_core(x, 0, 0); }

/* (pearson_corr x y) — Pearson correlation coefficient between two
 * numeric vectors of equal length.  Single-pass formulation:
 *
 *   r = (n·Σxy − Σx·Σy) / sqrt((n·Σx² − Σx²)(n·Σy² − Σy²))
 *
 * Returns F64 in [-1.0, 1.0], NaN when either side has zero variance
 * (constant column) or when n < 2 (correlation undefined).  Type-
 * coerces narrow ints / temporal types to F64 via as_f64 so the
 * single fp accumulator handles every numeric column type.  Nulls in
 * either vector skip the row from BOTH sums (pairwise complete-case
 * deletion, the conventional pearson-correlation default).
 *
 * Per-group usage: routed through the eval-level scatter — the
 * planner's expr_refs_row_column sees x and y as column refs, the
 * non-agg full-table eval collapses the call to a scalar, and the
 * non-row-aligned fallback re-runs the call on each group's slice. */
ray_t* ray_pearson_corr_fn(ray_t* x, ray_t* y) {
    return agg_pair_vec(x, y, OP_PEARSON_CORR);
}

ray_t* ray_cov_fn(ray_t* x, ray_t* y)  { return agg_pair_vec(x, y, OP_COV); }
ray_t* ray_scov_fn(ray_t* x, ray_t* y) { return agg_pair_vec(x, y, OP_SCOV); }
static ray_t* wsum_dict(ray_t* a, ray_t* b) {
    if (!a || !b || a->type != RAY_DICT || b->type != RAY_DICT)
        return ray_error("type", "wsum expects two numeric vectors or two dicts, got %s and %s",
                         a ? ray_type_name(a->type) : "null",
                         b ? ray_type_name(b->type) : "null");
    ray_t* ak = ray_dict_keys(a);
    ray_t* av = ray_dict_vals(a);
    int64_t an = ak->len;
    ray_t* bk = ray_dict_keys(b);
    ray_t* bv = ray_dict_vals(b);
    int64_t bn = bk->len;
    if (an == 0 || bn == 0) return ray_f64(0.0);
    if (ak->type != bk->type)
        return ray_error("type", "wsum: dictionary key types must match, got %s and %s",
                         ray_type_name(ak->type), ray_type_name(bk->type));
    bool aligned = false;
    if (an == bn) {
        ray_t* same = ray_identical_fn(ak, bk);
        if (!same || RAY_IS_ERR(same)) return same ? same : ray_error("oom", NULL);
        aligned = same->b8;
        ray_release(same);
    }
    bool typed = agg_numeric_flat_type(av->type) && agg_numeric_flat_type(bv->type);
    if (aligned && typed) return agg_pair_vec(av, bv, OP_WSUM);
    ray_t* matches = aligned ? NULL : ray_dict_find_keys(bk, ak);
    if (!aligned && (!matches || RAY_IS_ERR(matches)))
        return matches ? matches : ray_error("oom", NULL);
    if (typed && !aligned && bv->type != RAY_U8 && bv->type != RAY_BOOL) {
        ray_t* bv_aligned = ray_at_fn(bv, matches);
        ray_release(matches);
        if (!bv_aligned || RAY_IS_ERR(bv_aligned))
            return bv_aligned ? bv_aligned : ray_error("oom", NULL);
        if (bv_aligned != bv) bv_aligned->attrs |= RAY_ATTR_HAS_NULLS;
        ray_t* res = agg_pair_vec(av, bv_aligned, OP_WSUM);
        ray_release(bv_aligned);
        return res;
    }
    const int64_t* mdata = matches ? (const int64_t*)ray_data(matches) : NULL;
    double sxy = 0.0;
    for (int64_t i = 0; i < an; i++) {
        if ((i & 0xFFFF) == 0 && ray_interrupted()) {
            if (matches) ray_release(matches);
            return ray_error("cancel", "interrupted");
        }
        int64_t j = aligned ? i : mdata[i];
        if (j == NULL_I64) continue;
        if (typed) {
            double left, right;
            if (ray_vec_is_null(av, i) || ray_vec_is_null(bv, j)) continue;
            if (agg_read_vec_f64(av, i, &left) && agg_read_vec_f64(bv, j, &right))
                sxy += left * right;
            continue;
        }
        int la = 0, ra = 0;
        ray_t* lv = (av->type == RAY_LIST) ? ((ray_t**)ray_data(av))[i] : collection_elem(av, i, &la);
        ray_t* rv = (bv->type == RAY_LIST) ? ((ray_t**)ray_data(bv))[j] : collection_elem(bv, j, &ra);
        if (!lv || RAY_IS_ERR(lv) || !rv || RAY_IS_ERR(rv)) {
            ray_t* e = (lv && RAY_IS_ERR(lv)) ? lv : (rv && RAY_IS_ERR(rv)) ? rv : ray_error("oom", NULL);
            if (lv && lv != e && la) ray_release(lv);
            if (rv && rv != e) { if (RAY_IS_ERR(rv)) ray_error_free(rv); else if (ra) ray_release(rv); }
            if (matches) ray_release(matches);
            return e;
        }
        if (!is_numeric(lv) || !is_numeric(rv)) {
            const char* bad = ray_type_name(!is_numeric(lv) ? lv->type : rv->type);
            if (la) ray_release(lv);
            if (ra) ray_release(rv);
            if (matches) ray_release(matches);
            return ray_error("type", "wsum: dict values must be numeric, got %s", bad);
        }
        if (!RAY_ATOM_IS_NULL(lv) && !RAY_ATOM_IS_NULL(rv))
            sxy += as_f64(lv) * as_f64(rv);
        if (la) ray_release(lv);
        if (ra) ray_release(rv);
    }
    if (matches) ray_release(matches);
    return ray_f64(ray_f64_fin(sxy));
}

ray_t* ray_wsum_fn(ray_t* x, ray_t* y) {
    if ((x && x->type == RAY_DICT) || (y && y->type == RAY_DICT)) return wsum_dict(x, y);
    return agg_pair_vec(x, y, OP_WSUM);
}
ray_t* ray_wavg_fn(ray_t* x, ray_t* y) { return agg_pair_vec(x, y, OP_WAVG); }
