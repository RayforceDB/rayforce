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

/**   Shared helpers for exec.c split — included by expr.c, filter.c, join.c, etc.
 *   Small hot-path helpers are static inline; larger functions that remain in
 *   exec.c are declared extern.
 */

#ifndef RAY_EXEC_INTERNAL_H
#define RAY_EXEC_INTERNAL_H

#if !defined(RAY_OS_WINDOWS) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "exec.h"
#include "core/pool.h"
#include "core/profile.h"
#include "core/runtime.h"   /* ray_err_code — expr_eval_err_fatal */
#include "store/colrange.h"
#include "store/csr.h"
#include "store/hnsw.h"
#include "lftj.h"
#include "mem/heap.h"
#include "table/sym.h"
#include "table/table.h"
#include "vec/str.h"
#include "vec/vec.h"
#include <string.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

/* A serial loop over rows polls for a cancel once per RAY_CANCEL_ROWS rows
 * (#1747): it runs its rows in blocks of that many and calls
 * ray_cancel_poll() before each, so a cancel stops it within a block and the
 * per-row work is the loop's alone.  ray_cancel_poll() is ray_interrupted();
 * in DEBUG builds (every test flavour) it is that plus a test seam that
 * raises the cancel at the nth poll (ray_test_cancel_at_poll; 0 disarms
 * it), compiled out of release so a poll costs the release build no more
 * than ray_interrupted() does. */
#define RAY_CANCEL_ROWS ((int64_t)65536)

#ifdef DEBUG
/* Test seam (group.c): the nth allocation of the calling thread's own code
 * (not the pool tasks it runs) while the outermost group (exec_group) runs
 * fails; fired says whether it was reached, count how many the last
 * unfired run made.  nth 0 disarms. */
void ray_group_alloc_fail_for_test(int64_t nth);
bool ray_group_alloc_fail_fired_for_test(void);
int64_t ray_group_alloc_count_for_test(void);
/* Test seam (group.c): the radix route's buffer table fails to allocate,
 * so the route takes its sequential fallback. */
void ray_group_test_radix_bufs_fail(bool on);
int64_t ray_group_test_radix_bufs_forced(void);   /* times it forced the fallback */
/* Test seam (query.c): the nth allocation of the calling thread's own code
 * while a keys-only `select by:` builds its result fails; fired says
 * whether it was reached. */
void ray_select_keys_alloc_fail_for_test(int64_t nth);
bool ray_select_keys_alloc_fail_fired_for_test(void);
/* Test seam (query.c): the selects over no rows that raised the error of
 * their run over rows of zeros (#2052). */
extern int64_t ray_select_norows_raised_for_test;
extern int64_t ray_select_norows_syms_for_test;   /* symbols those runs added */
extern int64_t ray_select_norows_runs_for_test;   /* the runs over rows made */
/* Test seam (query.c): how many names the planner may still make on this
 * thread; the next one fails at 0.  Below 0: no limit.  And the names
 * refused: past 100,000 the process stops, so a search that does not end
 * at a refusal fails its test at once. */
extern _Thread_local int64_t ray_plan_names_left_for_test;
extern _Thread_local int64_t ray_plan_names_refused_for_test;
/* Test seam (query.c): the where: masks evaluated to tell whether a
 * percentile or quantile of a membership under by: has rows to read. */
extern int64_t ray_in_by_where_runs_for_test;
extern int64_t ray_in_by_where_rows_for_test;   /* the rows those masks read */
/* Test seam (query.c): the if conditions a keyless select asked over its
 * rows, a run each, to find the arm a helper's if takes (#2342). */
extern _Thread_local int64_t ray_if_twin_probes_for_test;
/* Test seam (query.c): the selects whose if tests had their aggregates
 * reduced ahead, with a pure range left out (#3161), and of those the
 * ones whose outputs were put back as written, their tests' aggregates
 * then reduced again. */
extern _Thread_local int64_t ray_range_tests_bound_for_test;
extern _Thread_local int64_t ray_range_tests_put_back_for_test;
/* Test seam (collection.c): the ranges til made, of any length, on any
 * route a select takes, its probes included (#3161). */
extern _Thread_local int64_t ray_til_made_for_test;
/* The calls written in the operands an update by: tried ahead of its `do`s
 * (hoist_ahead_run, #3041). */
extern _Thread_local int64_t ray_update_ahead_calls_for_test;
/* Test seam (query.c, graph.c): the next graph an update output compiles
 * (update_eval_on_impl) fails the allocation of its next integer zero
 * literal (ray_const_i64), once; fired says whether it was reached.  The
 * graph is g_zero_lit_fail_graph while it compiles. */
void ray_update_zero_lit_fail_for_test(bool on);
bool ray_update_zero_lit_fail_fired_for_test(void);
extern _Thread_local const ray_graph_t* g_zero_lit_fail_graph;
extern _Thread_local bool g_zero_lit_fail_fired;
/* Test seam (query.c): the update outputs whose plan did not compile and
 * went to the evaluator (update_eval_on_impl). */
extern _Thread_local int64_t ray_update_compile_declines_for_test;
#endif

/* Test seam (DEBUG): a holistic aggregate's per-group buffers fail their
 * nth allocation on the calling thread.  HOLISTIC_FAIL_ARM/_DISARM bound
 * the code that computes a median, quantile or mode column from its
 * row-index buffers (group.c, query.c); each region entered counts in
 * ray_holistic_fail_regions_for_test. */
#ifdef DEBUG
extern _Thread_local int64_t g_holistic_fail_nth;
extern _Thread_local int64_t g_holistic_fail_regions;
void ray_holistic_alloc_fail_for_test(int64_t nth);
int64_t ray_holistic_fail_regions_for_test(void);
#define HOLISTIC_FAIL_ARM() do { if (g_holistic_fail_nth) { g_holistic_fail_regions++; \
        ray_alloc_fail_set_for_test(g_holistic_fail_nth, 1); } } while (0)
#define HOLISTIC_FAIL_DISARM() do { if (g_holistic_fail_nth) ray_alloc_fail_set_for_test(0, 0); } while (0)
#else
#define HOLISTIC_FAIL_ARM() do { } while (0)
#define HOLISTIC_FAIL_DISARM() do { } while (0)
#endif
#ifdef DEBUG
/* Test seam (group.c): the nth partition-table init of a radix route's
 * phase 2 (v2 or classic) from now, on any thread, fails as a failed rows
 * allocation does (its slots allocated); with cancel it also raises the
 * cancel.  nth 0 disarms. */
void ray_group_test_ht_rows_fail(int64_t nth, bool cancel);
#endif
#ifdef DEBUG
bool ray_cancel_poll(void);
void ray_test_cancel_at_poll(uint32_t nth);
#else
static inline bool ray_cancel_poll(void) { return ray_interrupted(); }
#endif

/* A float start or length of substr as the integer it is read as: false
 * for NaN, which is a null.  A float beyond the int64 range is the largest
 * or the most negative non-null integer, as that integer start or length
 * answers, so the conversion is defined and `start - 1` cannot overflow. */
static inline bool substr_f64_count(double d, int64_t* out) {
    if (d != d) return false;
    if (d >= 9223372036854775807.0) *out = INT64_MAX;          /* 2^63 and up */
    else if (d <= -9223372036854775807.0) *out = -INT64_MAX;   /* -2^63 and down */
    else *out = (int64_t)d;
    return true;
}

/* Shared strict parser for launcher flags and .sys.args.  When core_count is
 * true, values are limited to the heap registry's total worker capacity. */
int parse_sys_int_arg(const char* s, bool nonnegative, bool core_count,
                      int64_t* out);

#ifdef DEBUG
/* Fail the first allocation in the nth temporary grouped-aggregate lowering
 * on this thread.  Zero resets/disarms both the target and allocator seam. */
void ray_group_dag_probe_fail_set_for_test(int invocation);
/* Fail the nth growth of the encoded query reference set. */
extern _Thread_local int ray_query_refs_fail_for_test;
#endif

/* True if every leaf is constant or reduced to a scalar. */
bool op_tree_is_scalar(ray_graph_t* g, uint32_t id);
bool op_tree_is_atom(ray_graph_t* g, uint32_t id);
bool op_tree_is_const_atom(ray_graph_t* g, uint32_t id);

/* Borrow only while the symbol table stays read-only through the dispatch
 * barrier. Workers compare or copy source-domain codes without interning.
 * File-domain lookup keeps its own publication/lifetime contract. */
typedef struct {
    ray_t** strings;
    uint32_t count;
} ray_group_sym_view_t;
static inline ray_t* ray_group_sym_read(const ray_group_sym_view_t* view, struct ray_sym_domain_s* domain, int64_t id) {
    if (domain == ray_sym_runtime_domain())
        return id >= 0 && (uint64_t)id < view->count ? view->strings[id] : NULL;
    return ray_sym_domain_str(domain, id);
}
/* ray_key_hash (collection.c) reading runtime symbols from `view`; sets
 * *seen (when given) if x holds a TIMESPAN. */
/* ray_key_hash_view's `inexact` bits: an I64 atom past ±2^53, a float atom.
 * Both among the keys make atom_eq non-transitive (#1330). */
#define RAY_KEY_BIG_I64 1
#define RAY_KEY_FLOAT   2
uint64_t ray_key_hash_view(ray_t* x, int spans, const ray_group_sym_view_t* view, bool* seen, uint8_t* inexact);


#include <stdio.h>
#include <stdlib.h>
#include <float.h>
#include <ctype.h>

/* ══════════════════════════════════════════
 * Parted segment helpers
 * ══════════════════════════════════════════ */

/* Output attrs for a flat vector gathered/flattened from parted segments:
 * the MAX SYM index width across segments (width bits only).  Partitions
 * legitimately carry different widths — each partition's width tracked
 * the shared vocabulary size at ITS save time, so partitions written
 * after the vocabulary crossed the 255/65535 boundaries are wider than
 * older ones.  The flat output must hold the widest segment's ids. */
static inline uint8_t parted_sym_max_attrs(ray_t** segs, int64_t n_segs) {
    uint8_t w = 0;
    for (int64_t i = 0; i < n_segs; i++)
        if (segs[i] && (segs[i]->attrs & RAY_SYM_W_MASK) > w)
            w = segs[i]->attrs & RAY_SYM_W_MASK;
    return w;
}

/* Copy n cells from flat source vec `src` [src_off..src_off+n) into the raw
 * output buffer `out_data` at [dst_off..), where the output was created
 * with element type `base` and attrs `out_attrs`.  Equal element size
 * (always true for non-SYM bases, and for SYM segments saved at the
 * output's width) takes the memcpy fast path.  A SYM source at a
 * different index width takes the per-cell conversion loop — ids are
 * positions in the shared domain, so widening preserves them verbatim.
 * The loop only runs for genuinely mixed-width parted tables. */
static inline void parted_copy_cells(void* out_data, int8_t base,
                                     uint8_t out_attrs, int64_t dst_off,
                                     ray_t* src, int64_t src_off, int64_t n) {
    uint8_t out_esz = ray_sym_elem_size(base, out_attrs);
    if (base != RAY_SYM ||
        ((src->attrs ^ out_attrs) & RAY_SYM_W_MASK) == 0) {
        char* d = (char*)out_data + (size_t)dst_off * out_esz;
        const char* s = (const char*)ray_data(src) + (size_t)src_off * out_esz;
        /* One cell (a selection's scattered rows: a run of one) is a move of
         * a known size, not a call. */
        switch (n == 1 ? out_esz : 0) {
            case 1:  *d = *s; return;
            case 2:  memcpy(d, s, 2); return;
            case 4:  memcpy(d, s, 4); return;
            case 8:  memcpy(d, s, 8); return;
            case 16: memcpy(d, s, 16); return;
            default: break;
        }
        memcpy(d, s, (size_t)n * out_esz);
        return;
    }
    const void* src_data = ray_data(src);
    for (int64_t i = 0; i < n; i++)
        ray_write_sym(out_data, dst_off + i,
                      (uint64_t)ray_read_sym(src_data, src_off + i,
                                             RAY_SYM, src->attrs),
                      RAY_SYM, out_attrs);
}

/* ══════════════════════════════════════════
 * Global profiler
 * ══════════════════════════════════════════ */

extern ray_profile_t g_ray_profile;

/* ══════════════════════════════════════════
 * Arena-based scratch allocation helpers
 * ══════════════════════════════════════════ */

/* Allocate zero-initialized scratch buffer, returns data pointer.
 * *hdr_out receives the ray_t* header for later ray_free(). */
static inline void* scratch_calloc(ray_t** hdr_out, size_t nbytes) {
    ray_t* h = ray_alloc_zeroed_query(nbytes);
    if (!h) { *hdr_out = NULL; return NULL; }
    *hdr_out = h;
    return ray_data(h);
}

/* Allocate uninitialized scratch buffer. */
static inline void* scratch_alloc(ray_t** hdr_out, size_t nbytes) {
    ray_t* h = ray_alloc(nbytes);
    if (!h) { *hdr_out = NULL; return NULL; }
    *hdr_out = h;
    return ray_data(h);
}

/* Reallocate: alloc new, copy old, free old. Returns new data pointer. */
static inline void* scratch_realloc(ray_t** hdr_out, size_t old_bytes, size_t new_bytes) {
    ray_t* old_h = *hdr_out;
    ray_t* new_h = ray_alloc(new_bytes);
    if (!new_h) return NULL;
    void* new_p = ray_data(new_h);
    if (old_h) {
        memcpy(new_p, ray_data(old_h), old_bytes < new_bytes ? old_bytes : new_bytes);
        ray_free(old_h);
    }
    *hdr_out = new_h;
    return new_p;
}

/* Free a scratch buffer (NULL-safe). */
static inline void scratch_free(ray_t* hdr) {
    if (!hdr) return;
    ray_free(hdr);
}

/* ══════════════════════════════════════════
 * Safe sym intern
 * ══════════════════════════════════════════ */

/* Safe sym intern for constant column names in graph algorithm result tables.
 * Falls back to 0 on failure (column name interning should never fail for
 * short constant strings unless ray_sym_init failed). */
static inline int64_t sym_intern_safe(const char* s, size_t len) {
    int64_t id = ray_sym_intern(s, len);
    return id >= 0 ? id : 0;
}

/* Result type of `deltas`: the type `-` answers between consecutive elements.
 * A difference of two TIMESTAMPs or two TIMEs is a TIMESPAN and of two DATEs
 * an I32 count of days; a TIMESPAN stays a TIMESPAN; floats answer F64 and
 * every other integer family I64. */
static inline int8_t deltas_out_type(int8_t t) {
    switch (t) {
        case RAY_F32: case RAY_F64:      return RAY_F64;
        case RAY_TIMESTAMP: case RAY_TIMESPAN: case RAY_TIME: return RAY_TIMESPAN;
        case RAY_DATE:                   return RAY_I32;
        default:                         return RAY_I64;
    }
}

/* Result type of the additive scans (sums, msum) over an integer-lane
 * input: a TIMESPAN stays a TIMESPAN, as `sum` and `-` keep it; every other
 * integer-lane input answers I64 counts.  Float inputs answer F64 and are not
 * routed here. */
static inline int8_t scan_int_out_type(int8_t t) {
    return t == RAY_TIMESPAN ? RAY_TIMESPAN : RAY_I64;
}

/* Result type of a mean or median (avg, avgs, mavg, med): F64, except that the
 * mean of durations is a duration. */
static inline int8_t mean_out_type(int8_t t) {
    return t == RAY_TIMESPAN ? RAY_TIMESPAN : RAY_F64;
}

/* ══════════════════════════════════════════
 * Unified column read/write helpers
 * ══════════════════════════════════════════ */

static inline int64_t read_col_i64(const void* data, int64_t row,
                                    int8_t type, uint8_t attrs) {
    switch (type) {
    case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:
        return ((const int64_t*)data)[row];
    case RAY_SYM:
        switch (attrs & RAY_SYM_W_MASK) {
        case RAY_SYM_W8:  return (int64_t)((const uint8_t*)data)[row];
        case RAY_SYM_W16: return (int64_t)((const uint16_t*)data)[row];
        case RAY_SYM_W32: return (int64_t)((const uint32_t*)data)[row];
        default:         return ((const int64_t*)data)[row];
        }
    case RAY_I32: case RAY_DATE: case RAY_TIME:
        return (int64_t)((const int32_t*)data)[row];
    case RAY_I16:
        return (int64_t)((const int16_t*)data)[row];
    case RAY_F32: {
        /* The 4-byte lane's bits, zero-extended, with -0.0 canonicalised
         * to +0.0 the way the F64 group-key readers do (group_key_f64_bits,
         * #407): a group hash table stores and compares these bits, so the
         * two zeros must read alike.  Bit-level, as there, because release
         * builds use -fno-signed-zeros.  Before this arm F32 fell to the
         * one-byte default below, and a multi-core group by an F32 key
         * hashed a byte of each value as the key (#760). */
        uint32_t u; memcpy(&u, (const float*)data + row, 4);
        if (u == 0x80000000u) u = 0;
        return (int64_t)u;
    }
    default: /* RAY_BOOL, RAY_U8 */
        return (int64_t)((const uint8_t*)data)[row];
    }
}

static inline void write_col_i64(void* data, int64_t row, int64_t val,
                                  int8_t type, uint8_t attrs) {
    switch (type) {
    case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:
        ((int64_t*)data)[row] = val; return;
    case RAY_SYM:
        ray_write_sym(data, row, (uint64_t)val, type, attrs); return;
    case RAY_I32: case RAY_DATE: case RAY_TIME:
        ((int32_t*)data)[row] = (int32_t)val; return;
    case RAY_I16:
        ((int16_t*)data)[row] = (int16_t)val; return;
    case RAY_F32: {
        uint32_t u = (uint32_t)val; memcpy((float*)data + row, &u, 4); return;
    }
    default: /* RAY_BOOL, RAY_U8; a float key's bits (agg_f64_key_bits) */
        if (type == RAY_F64) { memcpy((double*)data + row, &val, 8); return; }
        ((uint8_t*)data)[row] = (uint8_t)val; return;
    }
}

/* ══════════════════════════════════════════
 * RAY_SYM-aware column helpers
 * ══════════════════════════════════════════ */

static inline uint8_t col_esz(const ray_t* col) {
    return ray_sym_elem_size(col->type, col->attrs);
}

/* Fast key reader for DA/sort hot loops: elem_size is pre-computed and
 * loop-invariant, so the switch is always perfectly predicted.  Avoids the
 * ray_read_sym → type dispatch chain (3+ branches per element).
 *
 * Unsigned widening — appropriate for SYM dictionary IDs (which are
 * unsigned) and for packing keys into composite ints where bit-pattern
 * round-trip matters more than sign.  Do NOT use for arithmetic on
 * signed narrow column values (I16/I32/DATE/TIME) — use
 * `read_signed_by_esz` so a stored -1 reads as -1 and not 65535. */
static inline int64_t read_by_esz(const void* data, int64_t row, uint8_t esz) {
    switch (esz) {
    case 1:  return (int64_t)((const uint8_t*)data)[row];
    case 2:  return (int64_t)((const uint16_t*)data)[row];
    case 4:  return (int64_t)((const uint32_t*)data)[row];
    default: return ((const int64_t*)data)[row];
    }
}

/* Sign-aware reader.  Aggregate kernels (SUM/MIN/MAX/AVG) need the
 * stored value's mathematical magnitude, so signed narrow columns
 * must be sign-extended into the int64 result.  Pass `is_unsigned=1`
 * for U8/BOOL or SYM dict ID reads, `0` for I16/I32/I64 and the
 * temporal types (DATE/TIME/TIMESTAMP) which are stored signed. */
static inline int64_t read_signed_by_esz(const void* data, int64_t row,
                                         uint8_t esz, int is_unsigned) {
    if (is_unsigned) {
        switch (esz) {
        case 1:  return (int64_t)((const uint8_t*)data)[row];
        case 2:  return (int64_t)((const uint16_t*)data)[row];
        case 4:  return (int64_t)((const uint32_t*)data)[row];
        default: return ((const int64_t*)data)[row];
        }
    }
    switch (esz) {
    case 1:  return (int64_t)((const int8_t*)data)[row];
    case 2:  return (int64_t)((const int16_t*)data)[row];
    case 4:  return (int64_t)((const int32_t*)data)[row];
    default: return ((const int64_t*)data)[row];
    }
}

static inline ray_t* col_vec_new(const ray_t* src, int64_t cap) {
    if (src->type == RAY_SYM)
        return ray_sym_vec_new(src->attrs & RAY_SYM_W_MASK, cap);
    return ray_vec_new(src->type, cap);
}

/* Propagate str_pool from source to gathered result.
 * Source may be a slice — resolve to owner's pool. */
/* The views of column cells map and its kin hand to their function
 * (collection.c, #2031): the per-row pass drops the free ones as it ends. */
void ray_iter_views_drop(void);

static inline void col_propagate_str_pool(ray_t* dst, const ray_t* src) {
    if (src->type != RAY_STR || dst->type != RAY_STR) return;
    const ray_t* owner = (src->attrs & RAY_ATTR_SLICE) ? src->slice_parent : src;
    if (owner->str_pool) {
        if (dst->str_pool) ray_release(dst->str_pool);
        ray_retain(owner->str_pool);
        dst->str_pool = owner->str_pool;
    }
}

/* Propagate str_pool from parted segments to gathered result.
 * All segments must share the same pool for memcpy-gathered results
 * to be valid. For multi-pool cases, callers must use the deep-copy
 * gather path (parted_gather_str_col) instead. */
static inline void col_propagate_str_pool_parted(ray_t* dst, ray_t** segs, int64_t n_segs) {
    if (dst->type != RAY_STR) return;
    for (int64_t i = 0; i < n_segs; i++) {
        if (segs[i] && segs[i]->type == RAY_STR && segs[i]->str_pool) {
            col_propagate_str_pool(dst, segs[i]);
            return;
        }
    }
}

/* ---- Null bitmap propagation helpers ---- */

/* Propagate nulls from src to dst via index array: dst[r] gets src's null
 * bit at indices[r].  indices may contain -1 for LEFT/OUTER join fill rows
 * (those are set null unconditionally). */
static inline void col_propagate_nulls_gather(ray_t* dst, const ray_t* src,
                                               const int64_t* indices,
                                               int64_t count) {
    /* Two loops, the may-have-nulls test hoisted out: this runs once per
     * row per gathered column, and with the test inside, inlined into a
     * large caller (sel_compact), the loop lost its registers and cost ~8%
     * on where-heavy group queries. */
    if (!ray_vec_may_have_nulls(src)) {
        for (int64_t r = 0; r < count; r++)
            if (indices[r] < 0) ray_vec_set_null(dst, r, true);
        return;
    }
    for (int64_t r = 0; r < count; r++) {
        int64_t i = indices[r];
        if (i < 0 || ray_vec_is_null((ray_t*)src, i))
            ray_vec_set_null(dst, r, true);
    }
}

/* Propagate nulls from src[src_off..src_off+count) to dst[dst_off..),
 * for contiguous range copies (HEAD, TAIL, range inserts). */
static inline void col_propagate_nulls_range(ray_t* dst, int64_t dst_off,
                                              const ray_t* src, int64_t src_off,
                                              int64_t count) {
    if (!ray_vec_may_have_nulls(src)) return;
    for (int64_t i = 0; i < count; i++) {
        if (ray_vec_is_null((ray_t*)src, src_off + i))
            ray_vec_set_null(dst, dst_off + i, true);
    }
}

/* Propagate nulls through a boolean filter mask: for each set bit in
 * mask[0..src_len), copy the null bit from src to dst[out_idx++]. */
static inline void col_propagate_nulls_filter(ray_t* dst, const ray_t* src,
                                               const uint8_t* mask,
                                               int64_t src_len) {
    if (!ray_vec_may_have_nulls(src)) return;
    int64_t out = 0;
    for (int64_t i = 0; i < src_len; i++) {
        if (mask[i]) {
            if (ray_vec_is_null((ray_t*)src, i))
                ray_vec_set_null(dst, out, true);
            out++;
        }
    }
}

/* ── Ragged parted tables ─────────────────────────────────────────────────
 * A partition may lack a trailing column (store/part.c): that column's
 * segment for it is NULL and stands for the partition's rows as typed
 * nulls, which is how ser and the formatter read it.  The partition's row
 * count lives in the table's partition-key (MAPCOMMON) column, so every
 * reader that flattens or gathers a parted column takes those counts and a
 * NULL segment contributes its rows as nulls rather than none.  Without
 * counts (a column met away from its table) a NULL segment contributes no
 * rows, as before. */
static inline const int64_t* parted_table_counts(ray_t* tbl, int64_t* n_out) {
    *n_out = 0;
    if (!tbl || RAY_IS_ERR(tbl) || tbl->type != RAY_TABLE) return NULL;
    int64_t nc = ray_table_ncols(tbl);
    for (int64_t c = 0; c < nc; c++) {
        /* metadata first: an encoded column stays encoded; MAPCOMMON is plain */
        ray_col_meta_t m;
        if (!ray_table_col_meta_idx(tbl, c, &m) || m.type != RAY_MAPCOMMON) continue;
        ray_t* col = ray_table_col_idx(tbl, c);
        if (col && !RAY_IS_ERR(col) && col->type == RAY_MAPCOMMON) {
            ray_t* rc = ((ray_t**)ray_data(col))[1];   /* not-a-table */
            if (!rc || RAY_IS_ERR(rc)) return NULL;
            *n_out = rc->len;
            return (const int64_t*)ray_data(rc);
        }
    }
    return NULL;
}

/* Rows segment s stands for: its length, or a NULL segment's partition count. */
static inline int64_t parted_seg_rows(ray_t** segs, int64_t s,
                                      const int64_t* cnt, int64_t ncnt) {
    if (segs[s] && !RAY_IS_ERR(segs[s])) return segs[s]->len;
    return (cnt && s < ncnt) ? cnt[s] : 0;
}

/* Rows of a parted column, NULL segments counted by the partition counts. */
static inline int64_t parted_rows_counted(ray_t* col, const int64_t* cnt, int64_t ncnt) {
    ray_t** segs = (ray_t**)ray_data(col);
    int64_t total = 0;
    for (int64_t s = 0; s < col->len; s++) total += parted_seg_rows(segs, s, cnt, ncnt);
    return total;
}

/* Rows [off, off+n) of a flat fixed-width or SYM vector (len already
 * covering them) as the type's null; BOOL/U8 have none and get 0. */
static inline void parted_fill_nulls(ray_t* flat, int64_t off, int64_t n) {
    if (n <= 0) return;
    if (flat->type == RAY_BOOL || flat->type == RAY_U8) {
        memset((char*)ray_data(flat) + off, 0, (size_t)n);
        return;
    }
    for (int64_t i = 0; i < n; i++) ray_vec_set_null(flat, off + i, true);
}

/* Gather from a parted column using global row indices (sorted ascending).
 * Walks match_idx with an advancing segment cursor — O(count + n_segs).
 * Polls for a cancel once per RAY_CANCEL_ROWS rows: false when one
 * stopped it, dst_col's cells then not all written (the caller releases
 * it and answers the cancel). */
static inline bool parted_gather_col(ray_t* parted_col, const int64_t* match_idx,
                                     int64_t count, ray_t* dst_col,
                                     const int64_t* cnt, int64_t ncnt) {
    int64_t n_segs = parted_col->len;
    if (n_segs == 0) return true;  /* zero-length VLA is UB in C17 */
    ray_t** segs = (ray_t**)ray_data(parted_col);
    int8_t base = (int8_t)RAY_PARTED_BASETYPE(parted_col->type);
    /* Output width is fixed by dst_col (callers allocate it at the max
     * segment width); narrower segments are widened per cell. */
    uint8_t out_attrs = (base == RAY_SYM) ? dst_col->attrs : 0;
    uint8_t esz = ray_sym_elem_size(base, out_attrs);
    char* dst = (char*)ray_data(dst_col);
    memset(dst, 0, (size_t)count * esz);

    /* Build prefix-sum segment end table (a NULL segment spans its
     * partition's rows, from the table's partition counts) */
    int64_t seg_ends[n_segs];
    int64_t cumul = 0;
    for (int64_t i = 0; i < n_segs; i++) {
        cumul += parted_seg_rows(segs, i, cnt, ncnt);
        seg_ends[i] = cumul;
    }

    /* Walk match_idx (sorted ascending) with advancing segment cursor */
    int64_t seg = 0;
    for (int64_t b = 0; b < count; b += RAY_CANCEL_ROWS) {
        if (ray_cancel_poll()) return false;
        int64_t e = count - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : count;
        for (int64_t i = b; i < e; i++) {
            int64_t row = match_idx[i];
            while (seg < n_segs - 1 && row >= seg_ends[seg]) seg++;
            if (!segs[seg]) {
                parted_fill_nulls(dst_col, i, 1);   /* a missing segment's row */
                continue;
            }
            int64_t seg_start = (seg > 0) ? seg_ends[seg - 1] : 0;
            int64_t local_row = row - seg_start;
            parted_copy_cells(dst, base, out_attrs, i, segs[seg], local_row, 1);
            if (ray_vec_may_have_nulls(segs[seg]) &&
                ray_vec_is_null(segs[seg], local_row))
                ray_vec_set_null(dst_col, i, true);
        }
    }
    return true;
}

/* Append one string element from a parted segment, preserving nulls. */
static inline ray_t* parted_str_append_elem(ray_t* out, ray_t* seg,
                                            int64_t local_idx,
                                            const char* pool_base) {
    if (ray_vec_may_have_nulls(seg) && ray_vec_is_null(seg, local_idx)) {
        out = ray_str_vec_append(out, "", 0);
        if (!RAY_IS_ERR(out))
            ray_vec_set_null(out, out->len - 1, true);
    } else {
        ray_str_t* elems = (ray_str_t*)ray_data(seg);
        const char* str = ray_str_t_ptr(&elems[local_idx], pool_base);
        out = ray_str_vec_append(out, str, elems[local_idx].len);
    }
    return out;
}

/* Deep-copy gather from parted RAY_STR segments by row index.
 * Resolves each string from its source segment's pool and appends
 * into the output vector's own pool. Safe for multi-pool segments.
 * Polls for a cancel once per RAY_CANCEL_ROWS rows and answers it. */
static inline ray_t* parted_gather_str_rows_c(ray_t** segs, int64_t n_segs,
                                              const int64_t* row_indices,
                                              int64_t count,
                                              const int64_t* cnt, int64_t ncnt) {
    /* Build prefix-sum segment boundaries (a NULL segment spans its
     * partition's rows) */
    int64_t cumul = 0;
    int64_t stack_ends[64];
    int64_t* seg_ends = (n_segs <= 64) ? stack_ends : NULL;
    ray_t* ends_hdr = NULL;
    if (!seg_ends) {
        seg_ends = (int64_t*)scratch_alloc(&ends_hdr, (size_t)n_segs * sizeof(int64_t));
        if (!seg_ends) return ray_error("oom", NULL);
    }
    for (int64_t i = 0; i < n_segs; i++) {
        cumul += parted_seg_rows(segs, i, cnt, ncnt);
        seg_ends[i] = cumul;
    }

    ray_t* out = ray_vec_new(RAY_STR, count);
    if (!out || RAY_IS_ERR(out)) { if (ends_hdr) scratch_free(ends_hdr); return out; }

    int64_t seg = 0;
    for (int64_t i = 0; i < count; i++) {
        if (i % RAY_CANCEL_ROWS == 0 && ray_cancel_poll()) {
            ray_release(out);
            if (ends_hdr) scratch_free(ends_hdr);
            return ray_error("cancel", "interrupted");
        }
        int64_t row = row_indices[i];
        while (seg < n_segs - 1 && row >= seg_ends[seg]) seg++;
        if (!segs[seg]) {
            out = ray_str_vec_append(out, "", 0);
            if (!RAY_IS_ERR(out))
                ray_vec_set_null(out, out->len - 1, true);
        } else {
            int64_t seg_start = (seg > 0) ? seg_ends[seg - 1] : 0;
            int64_t local = row - seg_start;
            const char* pool_base = segs[seg]->str_pool
                                  ? (const char*)ray_data(segs[seg]->str_pool) : NULL;
            out = parted_str_append_elem(out, segs[seg], local, pool_base);
        }
        if (RAY_IS_ERR(out)) { if (ends_hdr) scratch_free(ends_hdr); return out; }
    }
    if (ends_hdr) scratch_free(ends_hdr);
    return out;
}

static inline ray_t* parted_gather_str_rows(ray_t** segs, int64_t n_segs,
                                            const int64_t* row_indices,
                                            int64_t count) {
    return parted_gather_str_rows_c(segs, n_segs, row_indices, count, NULL, 0);
}

/* Rows [from, to) of parted RAY_STR segment s appended to out; a NULL
 * segment's rows are null strings.  Polls for a cancel once per
 * RAY_CANCEL_ROWS rows (#1747): on a cancel out is released and the answer
 * is `cancel`. */
static inline ray_t* parted_str_append_rows(ray_t* out, ray_t** segs, int64_t s,
                                            int64_t from, int64_t to) {
    bool none = !segs[s] || RAY_IS_ERR(segs[s]);
    const char* pool_base = !none && segs[s]->str_pool
                          ? (const char*)ray_data(segs[s]->str_pool) : NULL;
    for (int64_t b = from; b < to; b += RAY_CANCEL_ROWS) {
        if (ray_cancel_poll()) {
            ray_release(out);
            return ray_error("cancel", "interrupted");
        }
        int64_t e = to - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : to;
        if (none) {
            for (int64_t i = b; i < e; i++) {
                out = ray_str_vec_append(out, "", 0);
                if (RAY_IS_ERR(out)) return out;
                ray_vec_set_null(out, out->len - 1, true);
            }
        } else {
            for (int64_t i = b; i < e; i++) {
                out = parted_str_append_elem(out, segs[s], i, pool_base);
                if (RAY_IS_ERR(out)) return out;
            }
        }
    }
    return out;
}

/* First n rows from parted RAY_STR segments; a NULL segment's rows (its
 * partition count) are null strings. */
static inline ray_t* parted_head_str_c(ray_t** segs, int64_t n_segs, int64_t n,
                                       const int64_t* cnt, int64_t ncnt) {
    ray_t* out = ray_vec_new(RAY_STR, n);
    if (!out || RAY_IS_ERR(out)) return out;
    int64_t remaining = n;
    for (int64_t s = 0; s < n_segs && remaining > 0; s++) {
        int64_t seg_len = parted_seg_rows(segs, s, cnt, ncnt);
        int64_t take = seg_len < remaining ? seg_len : remaining;
        out = parted_str_append_rows(out, segs, s, 0, take);
        if (RAY_IS_ERR(out)) return out;
        remaining -= take;
    }
    return out;
}
static inline ray_t* parted_head_str(ray_t** segs, int64_t n_segs, int64_t n) {
    return parted_head_str_c(segs, n_segs, n, NULL, 0);
}

/* Last n rows from parted RAY_STR segments; a NULL segment's rows (its
 * partition count) are null strings. */
static inline ray_t* parted_tail_str_c(ray_t** segs, int64_t n_segs, int64_t n,
                                       const int64_t* cnt, int64_t ncnt) {
    int64_t total = 0;
    for (int64_t s = 0; s < n_segs; s++) total += parted_seg_rows(segs, s, cnt, ncnt);
    int64_t skip = total - n;
    if (skip < 0) { skip = 0; n = total; }
    ray_t* out = ray_vec_new(RAY_STR, n);
    if (!out || RAY_IS_ERR(out)) return out;
    int64_t skipped = 0;
    for (int64_t s = 0; s < n_segs; s++) {
        int64_t seg_len = parted_seg_rows(segs, s, cnt, ncnt);
        int64_t seg_start = 0;
        if (skipped + seg_len <= skip) { skipped += seg_len; continue; }
        if (skipped < skip) { seg_start = skip - skipped; skipped = skip; }
        out = parted_str_append_rows(out, segs, s, seg_start, seg_len);
        if (RAY_IS_ERR(out)) return out;
        skipped += seg_len;
    }
    return out;
}
static inline ray_t* parted_tail_str(ray_t** segs, int64_t n_segs, int64_t n) {
    return parted_tail_str_c(segs, n_segs, n, NULL, 0);
}

/* Deep-copy flatten all rows from parted RAY_STR segments; a NULL segment
 * yields its partition's rows as null (empty) strings.  One string at a
 * time through ray_str_vec_append: the general form, kept for a sliced
 * segment and for a pool past what an offset can address. */
static inline ray_t* parted_flatten_str_append_c(ray_t** segs, int64_t n_segs,
                                                 const int64_t* cnt, int64_t ncnt) {
    int64_t total = 0;
    for (int64_t s = 0; s < n_segs; s++) total += parted_seg_rows(segs, s, cnt, ncnt);
    ray_t* out = ray_vec_new(RAY_STR, total);
    if (!out || RAY_IS_ERR(out)) return out;
    for (int64_t s = 0; s < n_segs; s++) {
        if (!segs[s] || RAY_IS_ERR(segs[s])) {
            int64_t n = parted_seg_rows(segs, s, cnt, ncnt);
            for (int64_t b = 0; b < n; b += RAY_CANCEL_ROWS) {
                if (ray_cancel_poll()) {
                    ray_release(out);
                    return ray_error("cancel", "interrupted");
                }
                int64_t e = n - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : n;
                for (int64_t i = b; i < e; i++) {
                    out = ray_str_vec_append(out, "", 0);
                    if (RAY_IS_ERR(out)) return out;
                    ray_vec_set_null(out, out->len - 1, true);
                }
            }
            continue;
        }
        if (segs[s]->len <= 0) continue;
        const char* pool_base = segs[s]->str_pool
                              ? (const char*)ray_data(segs[s]->str_pool) : NULL;
        for (int64_t b = 0; b < segs[s]->len; b += RAY_CANCEL_ROWS) {
            if (ray_cancel_poll()) {
                ray_release(out);
                return ray_error("cancel", "interrupted");
            }
            int64_t e = segs[s]->len - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : segs[s]->len;
            for (int64_t i = b; i < e; i++) {
                out = parted_str_append_elem(out, segs[s], i, pool_base);
                if (RAY_IS_ERR(out)) return out;
            }
        }
    }
    return out;
}

/* Deep-copy flatten all rows from parted RAY_STR segments; a NULL segment
 * yields its partition's rows as null (empty) strings.  The same vector
 * parted_flatten_str_append_c builds, in two passes: the pool is sized once,
 * then each descriptor is copied and each pooled string copied to its new
 * offset, without the copy-on-write and pool checks of an append per
 * string (#1692).  An empty string is the STR null, as an append marks it. */
static inline ray_t* parted_flatten_str_c(ray_t** segs, int64_t n_segs,
                                          const int64_t* cnt, int64_t ncnt) {
    int64_t total = 0;
    uint64_t pool_bytes = 0;
    for (int64_t s = 0; s < n_segs; s++) {
        total += parted_seg_rows(segs, s, cnt, ncnt);
        if (!segs[s] || RAY_IS_ERR(segs[s])) continue;
        if (segs[s]->attrs & RAY_ATTR_SLICE) return parted_flatten_str_append_c(segs, n_segs, cnt, ncnt);
        const ray_str_t* e = (const ray_str_t*)ray_data(segs[s]);
        for (int64_t i = 0; i < segs[s]->len; i++)
            if (e[i].len > RAY_STR_INLINE_MAX) pool_bytes += e[i].len;
    }
    if (pool_bytes > UINT32_MAX) return parted_flatten_str_append_c(segs, n_segs, cnt, ncnt);
    ray_t* out = ray_vec_new(RAY_STR, total);
    if (!out || RAY_IS_ERR(out)) return out;
    char* pool = NULL;
    if (pool_bytes > 0) {
        out->str_pool = ray_alloc((size_t)pool_bytes + 32);
        if (!out->str_pool || RAY_IS_ERR(out->str_pool)) {
            out->str_pool = NULL;
            ray_release(out);
            return ray_error("oom", NULL);
        }
        out->str_pool->type = RAY_U8;
        out->str_pool->len = 0;
        pool = (char*)ray_data(out->str_pool);
    }
    ray_str_t* d = (ray_str_t*)ray_data(out);
    uint64_t used = 0;
    bool nulls = false;
    int64_t r = 0;
    for (int64_t s = 0; s < n_segs; s++) {
        if (!segs[s] || RAY_IS_ERR(segs[s])) {
            int64_t n = parted_seg_rows(segs, s, cnt, ncnt);
            memset(d + r, 0, (size_t)n * sizeof(ray_str_t));
            r += n;
            nulls |= n > 0;
            continue;
        }
        const ray_str_t* e = (const ray_str_t*)ray_data(segs[s]);
        const char* src_pool = segs[s]->str_pool ? (const char*)ray_data(segs[s]->str_pool) : NULL;
        /* the rows in blocks, a cancel poll before each (#1747) */
        for (int64_t b = 0; b < segs[s]->len; b += RAY_CANCEL_ROWS) {
            if (ray_cancel_poll()) {
                ray_release(out);
                return ray_error("cancel", "interrupted");
            }
            int64_t end = segs[s]->len - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : segs[s]->len;
            for (int64_t i = b; i < end; i++, r++) {
                uint32_t len = e[i].len;
                memset(&d[r], 0, sizeof(ray_str_t));
                d[r].len = len;
                if (len == 0) { nulls = true; continue; }
                if (len <= RAY_STR_INLINE_MAX) { memcpy(d[r].data, e[i].data, len); continue; }
                const char* str = src_pool + e[i].pool_off;
                memcpy(pool + used, str, len);
                memcpy(d[r].prefix, str, 4);
                d[r].pool_off = (uint32_t)used;
                ray_str_t_cache_hash(&d[r], pool);
                used += len;
            }
        }
    }
    if (out->str_pool) out->str_pool->len = (int64_t)used;
    out->len = r;
    if (nulls) out->attrs |= RAY_ATTR_HAS_NULLS;
    return out;
}

/* Deep-copy flatten all rows from parted RAY_STR segments. */
static inline ray_t* parted_flatten_str(ray_t** segs, int64_t n_segs, int64_t total) {
    (void)total;   /* a capacity hint; the segments give the exact count */
    return parted_flatten_str_c(segs, n_segs, NULL, 0);
}

/* ── LIST analogues of the parted STR helpers ────────────────────────────
 * A LIST cell is a ray_t* — every copy below SHARES elements via
 * ray_retain, never byte-copies: a raw memcpy of the 8-byte pointers
 * would alias the segments' elements without a refcount and double-free
 * on release (issue #355).  NULL segments contribute zero rows, matching
 * parted_gather_col's row numbering. */

/* Rows [from, to) of parted RAY_LIST segment s shared (retained) into
 * dst from *pos on; a NULL segment's rows are the null object.  Polls for a
 * cancel once per RAY_CANCEL_ROWS rows (#1747): false when one stopped it,
 * *pos then counting the cells retained so far. */
static inline bool parted_list_share_rows(ray_t** dst, int64_t* pos, ray_t** segs,
                                          int64_t s, int64_t from, int64_t to) {
    bool none = !segs[s] || RAY_IS_ERR(segs[s]);
    ray_t** src = none ? NULL : (ray_t**)ray_data(segs[s]);
    int64_t p = *pos;
    for (int64_t b = from; b < to; b += RAY_CANCEL_ROWS) {
        if (ray_cancel_poll()) { *pos = p; return false; }
        int64_t e = to - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : to;
        if (none) {
            for (int64_t i = b; i < e; i++) {
                ray_retain(RAY_NULL_OBJ);
                dst[p++] = RAY_NULL_OBJ;
            }
        } else {
            /* Each retain writes the cell's header, a miss per cell when
             * the cells are cold: ask for the header 16 cells ahead. */
            for (int64_t i = b; i < e; i++) {
                if (i + 16 < e && src[i + 16]) __builtin_prefetch(src[i + 16]);
                ray_t* x = src[i];
                if (x) ray_retain(x);
                dst[p++] = x;
            }
        }
    }
    *pos = p;
    return true;
}

/* A LIST copy a cancel stopped: its pos cells retained so far released
 * with it, and the answer `cancel`. */
static inline ray_t* parted_list_cancelled(ray_t* out, int64_t pos) {
    out->len = pos;
    ray_release(out);
    return ray_error("cancel", "interrupted");
}

/* Flatten all rows from parted RAY_LIST segments; a NULL segment yields its
 * partition's rows as the null object. */
static inline ray_t* parted_flatten_list_c(ray_t** segs, int64_t n_segs,
                                           const int64_t* cnt, int64_t ncnt) {
    int64_t total = 0;
    for (int64_t s = 0; s < n_segs; s++) total += parted_seg_rows(segs, s, cnt, ncnt);
    ray_t* out = ray_list_new(total);
    if (!out || RAY_IS_ERR(out)) return out;
    ray_t** dst = (ray_t**)ray_data(out);
    int64_t pos = 0;
    for (int64_t s = 0; s < n_segs; s++) {
        int64_t n = !segs[s] || RAY_IS_ERR(segs[s]) ? parted_seg_rows(segs, s, cnt, ncnt)
                                                    : segs[s]->len;
        if (n > total - pos) n = total - pos;
        if (!parted_list_share_rows(dst, &pos, segs, s, 0, n))
            return parted_list_cancelled(out, pos);
    }
    out->len = pos;
    return out;
}

/* Flatten all rows from parted RAY_LIST segments. */
static inline ray_t* parted_flatten_list(ray_t** segs, int64_t n_segs,
                                         int64_t total) {
    (void)total;
    return parted_flatten_list_c(segs, n_segs, NULL, 0);
}

/* First n rows from parted RAY_LIST segments; a NULL segment's rows are the
 * null object. */
static inline ray_t* parted_head_list_c(ray_t** segs, int64_t n_segs, int64_t n,
                                        const int64_t* cnt, int64_t ncnt) {
    ray_t* out = ray_list_new(n);
    if (!out || RAY_IS_ERR(out)) return out;
    ray_t** dst = (ray_t**)ray_data(out);
    int64_t pos = 0;
    for (int64_t s = 0; s < n_segs && pos < n; s++) {
        int64_t take = parted_seg_rows(segs, s, cnt, ncnt);
        if (take > n - pos) take = n - pos;
        if (!parted_list_share_rows(dst, &pos, segs, s, 0, take))
            return parted_list_cancelled(out, pos);
    }
    out->len = pos;
    return out;
}
static inline ray_t* parted_head_list(ray_t** segs, int64_t n_segs, int64_t n) {
    return parted_head_list_c(segs, n_segs, n, NULL, 0);
}

/* Last n rows from parted RAY_LIST segments; a NULL segment's rows are the
 * null object. */
static inline ray_t* parted_tail_list_c(ray_t** segs, int64_t n_segs, int64_t n,
                                        const int64_t* cnt, int64_t ncnt) {
    int64_t total = 0;
    for (int64_t s = 0; s < n_segs; s++) total += parted_seg_rows(segs, s, cnt, ncnt);
    int64_t skip = total - n;
    if (skip < 0) { skip = 0; n = total; }
    ray_t* out = ray_list_new(n);
    if (!out || RAY_IS_ERR(out)) return out;
    ray_t** dst = (ray_t**)ray_data(out);
    int64_t pos = 0, skipped = 0;
    for (int64_t s = 0; s < n_segs && pos < n; s++) {
        int64_t seg_len = parted_seg_rows(segs, s, cnt, ncnt);
        int64_t seg_start = 0;
        if (skipped + seg_len <= skip) { skipped += seg_len; continue; }
        if (skipped < skip) { seg_start = skip - skipped; skipped = skip; }
        int64_t seg_end = seg_len - seg_start > n - pos ? seg_start + (n - pos) : seg_len;
        if (!parted_list_share_rows(dst, &pos, segs, s, seg_start, seg_end))
            return parted_list_cancelled(out, pos);
        skipped += seg_len;
    }
    out->len = pos;
    return out;
}
static inline ray_t* parted_tail_list(ray_t** segs, int64_t n_segs, int64_t n) {
    return parted_tail_list_c(segs, n_segs, n, NULL, 0);
}

/* Gather rows (global row indices, sorted ascending) from parted RAY_LIST
 * segments — LIST counterpart of parted_gather_str_rows.  Polls for a
 * cancel once per RAY_CANCEL_ROWS rows and answers it. */
static inline ray_t* parted_gather_list_rows_c(ray_t** segs, int64_t n_segs,
                                               const int64_t* idx, int64_t count,
                                               const int64_t* cnt, int64_t ncnt) {
    ray_t* out = ray_list_new(count);
    if (!out || RAY_IS_ERR(out)) return out;
    ray_t** dst = (ray_t**)ray_data(out);
    int64_t seg = 0;
    int64_t seg_start = 0;
    int64_t seg_end = n_segs > 0 ? parted_seg_rows(segs, 0, cnt, ncnt) : 0;
    for (int64_t j = 0; j < count; j++) {
        if (j % RAY_CANCEL_ROWS == 0 && ray_cancel_poll()) {
            out->len = j;   /* the cells retained so far */
            ray_release(out);
            return ray_error("cancel", "interrupted");
        }
        int64_t r = idx[j];
        while (seg < n_segs - 1 && r >= seg_end) {
            seg_start = seg_end;
            seg++;
            seg_end += parted_seg_rows(segs, seg, cnt, ncnt);
        }
        ray_t* e = NULL;
        if (segs[seg] && r >= seg_start && r - seg_start < segs[seg]->len)
            e = ((ray_t**)ray_data(segs[seg]))[r - seg_start];
        else if (!segs[seg] && r >= seg_start && r < seg_end)
            e = RAY_NULL_OBJ;   /* a missing segment's row */
        if (e) ray_retain(e);
        dst[j] = e;
    }
    out->len = count;
    return out;
}

static inline ray_t* parted_gather_list_rows(ray_t** segs, int64_t n_segs,
                                             const int64_t* idx,
                                             int64_t count) {
    return parted_gather_list_rows_c(segs, n_segs, idx, count, NULL, 0);
}

/* Filter parted RAY_LIST segments by a boolean predicate over the column's
 * global rows; a NULL segment spans its partition's rows, which pass as
 * the null object.  Polls for a cancel once per RAY_CANCEL_ROWS rows of a
 * segment and answers it. */
static inline ray_t* parted_filter_list_c(ray_t** segs, int64_t n_segs,
                                          const uint8_t* pred, int64_t pass_count,
                                          const int64_t* cnt, int64_t ncnt) {
    ray_t* out = ray_list_new(pass_count);
    if (!out || RAY_IS_ERR(out)) return out;
    ray_t** dst = (ray_t**)ray_data(out);
    int64_t off = 0, pos = 0;
    for (int64_t s = 0; s < n_segs; s++) {
        int64_t seg_len = parted_seg_rows(segs, s, cnt, ncnt);
        if (!segs[s] || RAY_IS_ERR(segs[s])) {
            for (int64_t i = 0; i < seg_len && pos < pass_count; i++) {
                if (i % RAY_CANCEL_ROWS == 0 && ray_cancel_poll()) goto cancelled;
                if (!pred[off + i]) continue;
                ray_retain(RAY_NULL_OBJ);
                dst[pos++] = RAY_NULL_OBJ;
            }
            off += seg_len;
            continue;
        }
        ray_t** src = (ray_t**)ray_data(segs[s]);
        for (int64_t i = 0; i < seg_len; i++) {
            if (i % RAY_CANCEL_ROWS == 0 && ray_cancel_poll()) goto cancelled;
            if (!pred[off + i]) continue;
            if (pos >= pass_count) break;
            ray_t* e = src[i];
            if (e) ray_retain(e);
            dst[pos++] = e;
        }
        off += seg_len;
    }
    out->len = pos;
    return out;
cancelled:
    out->len = pos;   /* the cells retained so far */
    ray_release(out);
    return ray_error("cancel", "interrupted");
}
static inline ray_t* parted_filter_list(ray_t** segs, int64_t n_segs,
                                        const uint8_t* pred, int64_t pass_count) {
    return parted_filter_list_c(segs, n_segs, pred, pass_count, NULL, 0);
}

/* True for a parted column whose segments are RAY_LIST vectors — such a
 * column must go through the retaining LIST helpers above, never the
 * byte-copy gather kernels. */
static inline bool parted_base_is_list(const ray_t* col) {
    return RAY_IS_PARTED(col->type) &&
           (int8_t)RAY_PARTED_BASETYPE(col->type) == RAY_LIST;
}

/* Same but from explicit type + attrs (for parted base type, etc.) */
static inline ray_t* typed_vec_new(int8_t type, uint8_t attrs, int64_t cap) {
    if (type == RAY_SYM)
        return ray_sym_vec_new(attrs & RAY_SYM_W_MASK, cap);
    return ray_vec_new(type, cap);
}

/* ══════════════════════════════════════════
 * Cancellation check
 * ══════════════════════════════════════════ */

static inline bool pool_cancelled(ray_pool_t* pool) {
    if (RAY_UNLIKELY(ray_interrupted())) return true;
    return pool && RAY_UNLIKELY(atomic_load_explicit(&pool->cancelled,
                                                     memory_order_relaxed));
}

#define CHECK_CANCEL(pool)                                \
    do { if (pool_cancelled(pool))                        \
             return ray_error("cancel", NULL); } while(0)

#define CHECK_CANCEL_GOTO(pool, lbl)                      \
    do { if (pool_cancelled(pool)) {                      \
             result = ray_error("cancel", NULL);          \
             goto lbl;                                    \
         }                                                \
    } while(0)

/* ══════════════════════════════════════════
 * Graph helpers: ext-node allocation + lookup
 * ══════════════════════════════════════════ */

/* Allocate an ext node (64 B + `extra` trailing bytes for inline arrays).
 * Defined in graph.c.  Used by ray_*-style graph constructors that need
 * to embed variable-length data (keys, agg lists, etc.) after the ext
 * struct.  Use EXT_TRAIL() to find the trailing bytes. */
ray_op_ext_t* graph_alloc_ext_node_ex(ray_graph_t* g, size_t extra);

/* Allocate a plain 32-byte node, growing g->nodes if needed.  Defined in
 * graph.c.  Shared with opt.c (no second copy of the growth logic). */
ray_op_t* graph_alloc_node(ray_graph_t* g);

/* Compile a Rayfall AST sub-expression to a DAG node.  Defined in
 * query.c.  Used by fused_* operators that need to evaluate a small
 * predicate without going through the full select planner. */
ray_op_t* compile_expr_dag(ray_graph_t* g, ray_t* expr);

/* A mixed keyless projection marks its outer reduction and, when present,
 * the arithmetic root whose scalar result it needs (#3325).
 * pad[0] holds OP_RUN_TYPE. Nodes start zeroed. */
#define OP_NESTED_SPREAD(op) ((op)->pad[1])
ray_t* select_nested_reduce(uint16_t op, ray_t* x, int64_t n);

/* The rows a `where:` keeps, sampled for the distinct-count route gate
 * (query.c; exposed for the contract tests): the table rows surviving the
 * predicate among CD_GATE_WHERE_SAMPLE sampled ones in *rows, *nrows of
 * them, *population the rows the whole predicate would keep.  The sample is
 * drawn from the P rows of the chunks the zone gate lets through; when it
 * keeps every sampled row, those sampled rows with *population = P, or NULL
 * with *population the table's rows when no chunk was ruled out.  NULL with
 * *population 0 (the outputs describe the whole table) when the predicate
 * names no column the gather covers. */
ray_t* query_cd_gate_where_rows(ray_t* tbl, ray_t* where_expr, int64_t n_table,
                                const int64_t** rows, int64_t* nrows, int64_t* population);

/* Pointer to trailing bytes after an ext node. */
#define EXT_TRAIL(ext) ((char*)((ext) + 1))

static inline ray_op_ext_t* find_ext(ray_graph_t* g, uint32_t node_id) {
    if (RAY_UNLIKELY(g->ext_count > RAY_EXT_FEW)) return ray_graph_ext_many(g, node_id);
    for (uint32_t i = 0; i < g->ext_count; i++) {
        if (g->ext_nodes[i] && g->ext_nodes[i]->base.id == node_id)
            return g->ext_nodes[i];
    }
    return NULL;
}

/* Resolve a node id to its ray_op_t* in g->nodes.  Returns NULL for the
 * RAY_OP_NONE sentinel.  The array grows in place, so the
 * pointer is good as long as the graph (#2269). */
static inline ray_op_t* op_node(ray_graph_t* g, uint32_t id) {
    return id == RAY_OP_NONE ? NULL : &g->nodes[id];
}

/* Resolve input edge i (0 or 1) of op to its child node, or NULL if unused. */
static inline ray_op_t* op_child(ray_graph_t* g, const ray_op_t* op, int i) {
    return op_node(g, op->in_id[i]);
}

/* ══════════════════════════════════════════
 * String helpers
 * ══════════════════════════════════════════ */

/* Convert an atom (-RAY_STR or RAY_SYM scalar) to ray_str_t for comparison */
static inline void atom_to_str_t(ray_t* atom, ray_str_t* out, const char** out_pool) {
    const char* sp;
    size_t sl;
    if (atom->type == -RAY_STR) {
        sp = ray_str_ptr(atom);
        sl = ray_str_len(atom);
    } else if (atom->type == RAY_STR) {
        /* Length-1 RAY_STR vector used as scalar */
        if (atom->len < 1) {
            memset(out, 0, sizeof(ray_str_t));
            *out_pool = NULL;
            return;
        }
        /* Resolve slice to parent data — slices have no data of their own,
         * and str_pool shares the union with slice_offset. */
        ray_t* src = atom;
        int64_t idx = 0;
        if (atom->attrs & RAY_ATTR_SLICE) {
            src = atom->slice_parent;
            idx = atom->slice_offset;
        }
        const ray_str_t* elems = (const ray_str_t*)ray_data(src);
        *out = elems[idx];
        *out_pool = src->str_pool ? (const char*)ray_data(src->str_pool) : NULL;
        return;
    } else if (RAY_IS_SYM(atom->type) && ray_is_atom(atom)) {
        /* SAFETY: ray_sym_str returns a borrowed pointer into the append-only
         * sym table.  The pointer is valid for the lifetime of the sym table
         * (i.e., the entire query execution).  If the sym table ever gains
         * eviction, this must retain the returned atom. */
        ray_t* s = ray_sym_str(atom->i64);
        sp = s ? ray_str_ptr(s) : "";
        sl = s ? ray_str_len(s) : 0;
    } else {
        sp = ""; sl = 0;
    }
    memset(out, 0, sizeof(ray_str_t));
    out->len = (uint32_t)sl;
    if (sl <= RAY_STR_INLINE_MAX) {
        if (sl > 0) memcpy(out->data, sp, sl);
        *out_pool = NULL;
    } else {
        memcpy(out->prefix, sp, 4);
        out->pool_off = 0;
        *out_pool = sp; /* point directly at atom's string data */
    }
}

/* Resolve RAY_STR vec to data owner, accounting for slices.
 * Returns element pointer (already offset for slices) and pool pointer. */
static inline void str_resolve(const ray_t* v, const ray_str_t** elems,
                               const char** pool) {
    const ray_t* owner = (v->attrs & RAY_ATTR_SLICE) ? v->slice_parent : v;
    int64_t base = (v->attrs & RAY_ATTR_SLICE) ? v->slice_offset : 0;
    *elems = (const ray_str_t*)ray_data((ray_t*)owner) + base;
    *pool = owner->str_pool ? (const char*)ray_data(owner->str_pool) : NULL;
}

/* Helper: resolve sym/enum element to string.  The id is CELL DATA of
 * `input`, so it resolves through the COLUMN's domain (sym-domain
 * Phase 2) — exact no-op while the domain is the runtime singleton
 * (ray_sym_domain_str delegates to ray_sym_str). */
static inline void sym_elem(const ray_t* input, int64_t i,
                            const char** out_str, size_t* out_len) {
    int64_t sym_id = ray_read_sym(ray_data((ray_t*)input), i, input->type, input->attrs);
    ray_t* atom = ray_sym_domain_str(ray_sym_vec_domain((ray_t*)input), sym_id);
    if (!atom) { *out_str = ""; *out_len = 0; return; }
    *out_str = ray_str_ptr(atom);
    *out_len = ray_str_len(atom);
}

/* ══════════════════════════════════════════
 * Shared types — used by expr.c and exec.c
 * ══════════════════════════════════════════ */

typedef struct {
    bool    enabled;
    bool    f64;        /* a FLOAT bias over an integer column: SUM and AVG
                         * emit F64 from the integer sum (bias_i64 unused) */
    double  bias_f64;
    int64_t bias_i64;
} agg_affine_t;

#define AGG_LINEAR_MAX_TERMS 8

typedef struct {
    bool    enabled;
    uint8_t n_terms;
    void*   term_ptrs[AGG_LINEAR_MAX_TERMS];
    int8_t  term_types[AGG_LINEAR_MAX_TERMS];
    int64_t coeff_i64[AGG_LINEAR_MAX_TERMS];
    int64_t bias_i64;
    /* The no-wrap proof of a narrow expression (#1287) read every term:
     * pre_sum is the whole column's total, exact (it cannot leave int64),
     * and a lone unfiltered SUM / AVG takes it without a pass. */
    bool    pre;
    int64_t pre_sum, pre_hi;
    /* pre_sum also holds rows the pass summed row by row (they could wrap):
     * the plan is the total alone, never the per-row terms */
    bool    pre_only;
} agg_linear_t;

typedef struct {
    uint8_t n_terms;
    int64_t syms[AGG_LINEAR_MAX_TERMS];
    int64_t coeff_i64[AGG_LINEAR_MAX_TERMS];
    int64_t bias_i64;
} linear_expr_i64_t;

/* SUM/AVG(a * b) fused product input: the group accumulators read both
 * source columns and multiply per row (as F64, exactly the expr path's
 * promote-to-double semantics) instead of materializing the product
 * vector — for a 1M-row group that vector is 8MB of alloc+fault+write
 * per query.  Gated to flat, null-free columns with a float product. */
typedef struct {
    bool        enabled;
    const void* pa; int8_t ta; uint8_t aa;
    const void* pb; int8_t tb; uint8_t ab;
} agg_prod_t;

/* ── Expression compiler types ── */

typedef enum {
    EXPR_BAIL_ROOT = 0, EXPR_BAIL_SIZE, EXPR_BAIL_DEPTH, EXPR_BAIL_REGS,
    EXPR_BAIL_INS, EXPR_BAIL_MAPCOMMON, EXPR_BAIL_STR, EXPR_BAIL_GUID,
    EXPR_BAIL_NULLS,
    EXPR_BAIL_SLICE, EXPR_BAIL_SYM_DOMAIN, EXPR_BAIL_CONST,
    EXPR_BAIL_NULL_SHAPE, /* nullable program hit a not-yet-null-capable instruction */
    EXPR_BAIL_OTHER, EXPR_BAIL__N
} expr_bail_t;

extern uint64_t ray_expr_bail_counts[EXPR_BAIL__N];
extern uint64_t ray_expr_compile_ok;
/* #1287: the narrow linear / affine sum plans, by how the no-wrap proof
 * went (diagnostic and test counters, not synchronized): proved from the
 * types, from column metadata, by a min/max pass; refused. */
typedef enum {
    NARROW_SUM_TYPE, NARROW_SUM_META, NARROW_SUM_SCAN,
    NARROW_SUM_PARTIAL,   /* the pass summed the slices it could not prove row by row */
    NARROW_SUM_SAMPLE,    /* refused by the sample blocks, no pass */
    NARROW_SUM_REFUSED,
    NARROW_SUM_PRE,       /* a lone SUM / AVG took the pass's total (group.c) */
    NARROW_SUM__N
} narrow_sum_route_t;
extern _Atomic(uint64_t) ray_narrow_sum_routes[NARROW_SUM__N];
#ifdef DEBUG
extern _Atomic(uint64_t) ray_narrow_left_ranges;
extern _Atomic(uint64_t) ray_expr_bounded_narrows;
#endif
extern bool     ray_expr_disable;
extern bool     ray_opt_no_group_pushdown;
extern bool     ray_join_no_build_swap;
extern uint64_t ray_join_build_swaps;
extern bool     ray_join_force_dup_fallback;
/* perf-gate bypass: disable the auto dup-fallback to measure the pre-fix O(dup²) build */
extern bool     ray_join_no_dup_fallback;
extern uint64_t ray_join_dup_fallbacks;
extern uint64_t ray_join_null_fallbacks;
extern bool     ray_join_force_null_checks;
extern uint64_t ray_join_nullfree_keys;
/* #595: right-side key bitmap prefilter on the chained probe */
extern bool     ray_join_no_prefilter;
extern uint64_t ray_join_prefilter_builds;
/* #595 step 3: a switch (set from C) suppressing the index-probe access
 * path, and the joins (and masks) whose left rows it took from an index. */
extern bool     ray_join_no_index_probe;
extern uint64_t ray_join_index_probes;
extern _Atomic(uint64_t) ray_join_prefilter_skips;
/* #599: settable dispatch floor of the chained probe (.sys.join.par.min).
 * The default is one join morsel plus one row: the split rule before #599. */
#define RAY_JOIN_PAR_MIN_DEFAULT 8193
int64_t  ray_join_par_min(void);
void     ray_join_set_par_min(int64_t rows);
extern _Atomic(uint64_t) ray_join_par_probes; /* count + fill dispatches */
extern _Atomic(uint64_t) ray_join_left_lookups; /* left joins run as a lookup over distinct right keys */
extern _Atomic(uint64_t) ray_group_if_bytes;    /* grouped sum/mean inputs (if c a b) taken as bytes */
extern bool     ray_agg_engine_v2; /* route OP_GROUP through v2 agg engine; default ON (agg_engine.c) */
void ray_expr_stats_init(void);

#define EXPR_MAX_REGS 32
#define EXPR_MAX_INS  96
#define EXPR_MORSEL   RAY_MORSEL_ELEMS

typedef struct {
    uint8_t opcode;     /* OP_ADD, OP_NEG, OP_CAST, etc. */
    uint8_t dst;        /* destination register */
    uint8_t src1;       /* source 1 register */
    uint8_t src2;       /* source 2 register (0xFF for unary) */
    uint8_t null_aware; /* 1 = use sentinel-checking kernel variant */
    uint8_t u8_mod_zero; /* U8 divisor: modulo by zero yields 0 */
    uint8_t xbar;       /* OP_MOD of an xbar: a zero or null divisor raises */
    uint8_t xbar_guard; /* xbar under a where: AND: conjuncts (conj_reg[0..n))
                         * written before it, whose false rows it never sees */
} expr_ins_t;

#define EXPR_MAX_CONJ 16

enum { REG_SCAN = 0, REG_CONST = 1, REG_SCRATCH = 2 };

typedef struct {
    uint8_t n_ins;
    uint8_t n_regs;
    uint8_t n_scratch;      /* scratch registers needed */
    uint8_t out_reg;
    int8_t  out_type;       /* RAY_F64, RAY_I64, or RAY_BOOL */
    bool    has_parted;     /* true if any REG_SCAN refs a parted column */
    /* An xbar instruction's row domain (borrowed g->selection, NULL: every
     * row): a bad divisor on a row the selection drops is no error, as the
     * builtin over the selected rows would not see it.  sel_off maps a
     * morsel's row (segment-relative in a parted run) to the selection's. */
    ray_t*  sel;
    int64_t sel_off;
    uint8_t conj_reg[EXPR_MAX_CONJ];   /* a root AND's conjuncts, in order (xbar_guard) */
    struct {
        uint8_t     kind;       /* REG_SCAN / REG_CONST / REG_SCRATCH */
        int8_t      type;       /* computational type: RAY_F64 / RAY_I64 / RAY_BOOL */
        int8_t      col_type;   /* original column type (REG_SCAN only) */
        uint8_t     col_attrs;  /* column attrs — RAY_SYM width (REG_SCAN only) */
        bool        is_parted;  /* true if this SCAN refs a parted column */
        bool        nullable;   /* lanes may contain NULL_I64 / NaN */
        bool        null_src;   /* that nullability traces to a nullable column
                                 * (else: only op-generated sentinels) */
        ray_col_src_t* src;     /* bound source (REG_SCAN; borrowed from the graph) */
        bool        enc;        /* src is range-read per morsel (generation 2,
                                 * single file, not materialized; or, rebound
                                 * per segment, an encoded parted segment):
                                 * data is NULL */
        const void* data;       /* column data pointer (REG_SCAN only) */
        ray_t*       col_obj;    /* source column vec (REG_SCAN, non-parted) —
                                  * carries the chunk-zone index for zone-skip */
        ray_t*       parted_col; /* parted wrapper, or a RAY_ENCCOL_PARTED without a
                                  * published materialization (is_parted only):
                                  * expr_eval_full_parted rebinds it per segment */
        double      const_f64;  /* scalar value (REG_CONST) */
        int64_t     const_i64;  /* scalar value (REG_CONST) */
    } regs[EXPR_MAX_REGS];
    expr_ins_t ins[EXPR_MAX_INS];
} ray_expr_t;

/* Encoded leaves of a fused BOOL program (expr.c, expr_enc_plan_build): a
 * comparison of an encoded single-file scan register with a constant of
 * the same lane type, evaluated on the vector's view instead of its
 * decoded values. */
typedef struct {
    uint8_t  ins;          /* the compare instruction */
    uint8_t  reg;          /* its encoded scan register */
    uint16_t op;           /* normalized: the column on the left */
    bool     is_f64;       /* F64 lanes: the scan register and the constant are both F64 */
    int64_t  ci;           /* the constant, I64 lanes */
    double   cf;           /* the constant, F64 lanes */
    uint8_t  null_result;  /* the leaf kernel's result on the lane's null sentinel */
} expr_enc_leaf_t;
typedef struct {
    uint8_t         n_leaves;
    int8_t          leaf_of_ins[EXPR_MAX_INS];
    bool            load_reg[EXPR_MAX_REGS];   /* some non-leaf instruction reads the register */
    expr_enc_leaf_t leaf[EXPR_MAX_INS];
} expr_enc_plan_t;

/* ══════════════════════════════════════════
 * Shared gather types — used by filter.c, exec.c (sort, join)
 * ══════════════════════════════════════════ */

#define MGATHER_MAX_COLS 16

typedef struct {
    const int64_t* idx;
    char*          srcs[MGATHER_MAX_COLS];
    char*          dsts[MGATHER_MAX_COLS];
    uint8_t        esz[MGATHER_MAX_COLS];
    int64_t        ncols;
} multi_gather_ctx_t;

typedef struct {
    int64_t*     idx;
    ray_t*        src_col;
    ray_t*        dst_col;
    uint8_t      esz;
    bool         nullable;  /* true = idx may contain -1 (LEFT JOIN nulls) */
} gather_ctx_t;

/* ══════════════════════════════════════════
 * Shared sort types and constants — used by sort_exec.c, exec.c (window)
 * ══════════════════════════════════════════ */

#define RADIX_SORT_THRESHOLD 4096  /* switch from comparison to radix sort */
#define SMALL_POOL_THRESHOLD 8192  /* skip pool dispatch below this size */
#define NEARLY_SORTED_FRAC   0.05  /* threshold for nearly-sorted detection */
#define MK_PRESCAN_MAX_KEYS  8     /* max sort keys for stack allocation */

/* Where a null sorts, stated once for every sort path.
 *
 * A null is the smallest value, so ascending puts nulls first and descending
 * puts them last.  Any path that needs the default must ask here rather than
 * spell it out: two paths spelling out opposite defaults is what made a null's
 * position depend on the row count and the column type, since which path runs
 * is chosen by both. */
static inline uint8_t sort_nulls_first(uint8_t desc) { return (uint8_t)!desc; }

/* Column types whose directory statistics are ordered for the zone gate
 * in P2: BOOL, U8, I16, I32, I64, DATE, TIME, TIMESTAMP. */
static inline bool zone_dir_type(int8_t t) {
    return t == RAY_BOOL || t == RAY_U8 || t == RAY_I16 || t == RAY_I32 || t == RAY_I64 ||
           t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP;
}

/* Three-valued decision of (col cmp_op cval) over a range from its
 * non-null extrema: 1 all-pass, 0 all-fail, -1 undecided.  Nulls rank
 * below every value (zone_cmp_decision's rule).  all_null ranges and
 * ranges without extrema are undecided. */
static inline int zone_cmp_core(int64_t cmin, int64_t cmax, bool has_minmax, bool has_nulls,
                                bool all_null, uint16_t cmp_op, int64_t cval) {
    if (all_null || !has_minmax || cmin > cmax) return -1;   /* leave to the kernel */
    switch (cmp_op) {
    case OP_EQ:
        if (cval < cmin || cval > cmax)                 return 0;
        if (!has_nulls && cmin == cmax)                 return 1;
        break;
    case OP_NE:
        if (!has_nulls && (cval < cmin || cval > cmax)) return 1;
        if (!has_nulls && cmin == cmax && cval == cmin) return 0;
        break;
    case OP_LT:
        if (!has_nulls && cmin >= cval)                 return 0;
        if (!has_nulls && cmax <  cval)                 return 1;
        break;
    case OP_LE:
        if (!has_nulls && cmin >  cval)                 return 0;
        if (!has_nulls && cmax <= cval)                 return 1;
        break;
    case OP_GT:
        if (cmax <= cval)                               return 0;
        if (!has_nulls && cmin >  cval)                 return 1;
        break;
    case OP_GE:
        if (cmax <  cval)                               return 0;
        if (!has_nulls && cmin >= cval)                 return 1;
        break;
    default: break;
    }
    return -1;
}

/* The SYM membership rule: (ids == c) or (ids != c) over a range whose
 * statistics exclude id 0 ("", the in-band null): min / max over the
 * nonzero ids (has_minmax false when every row is id 0), n_nulls the id-0
 * rows of `rows`.  1 all-pass, 0 all-fail, -1 undecided.  c is an id of
 * the column's domain, or -1 for a string absent from it (EQ all-fail, NE
 * all-pass, without statistics).  c == 0 is decided by the null count
 * alone, a nonzero c by [min, max].  EQ / NE only: ids are never ordered
 * (#738); any other operator is undecided. */
static inline int zone_sym_decision(int64_t cmin, int64_t cmax, bool has_minmax, int64_t n_nulls,
                                    int64_t rows, uint16_t op, int64_t c) {
    if (op != OP_EQ && op != OP_NE) return -1;
    int eq = -1;
    if (c < 0) eq = 0;
    else if (rows <= 0) eq = -1;
    else if (c == 0) eq = n_nulls == 0 ? 0 : n_nulls == rows ? 1 : -1;
    else if (n_nulls == rows) eq = 0;
    else if (!has_minmax || cmin > cmax) eq = -1;
    else if (c < cmin || c > cmax) eq = 0;
    else if (cmin == cmax && n_nulls == 0) eq = 1;
    if (eq < 0) return -1;
    return op == OP_EQ ? eq : 1 - eq;
}

/* zone_cmp_core over double extrema (F32 / F64 directory and descriptor
 * statistics, NaN excluded as the null): the same table under the
 * predicate comparator, where -0.0 == +0.0 as plain C comparison gives. */
static inline int zone_cmp_core_f64(double cmin, double cmax, bool has_minmax, bool has_nulls,
                                    bool all_null, uint16_t cmp_op, double cval) {
    if (all_null || !has_minmax || !(cmin <= cmax) || cval != cval) return -1;   /* leave to the kernel */
    switch (cmp_op) {
    case OP_EQ:
        if (cval < cmin || cval > cmax)                 return 0;
        if (!has_nulls && cmin == cmax)                 return 1;
        break;
    case OP_NE:
        if (!has_nulls && (cval < cmin || cval > cmax)) return 1;
        if (!has_nulls && cmin == cmax && cval == cmin) return 0;
        break;
    case OP_LT:
        if (!has_nulls && cmin >= cval)                 return 0;
        if (!has_nulls && cmax <  cval)                 return 1;
        break;
    case OP_LE:
        if (!has_nulls && cmin >  cval)                 return 0;
        if (!has_nulls && cmax <= cval)                 return 1;
        break;
    case OP_GT:
        if (cmax <= cval)                               return 0;
        if (!has_nulls && cmin >  cval)                 return 1;
        break;
    case OP_GE:
        if (cmax <  cval)                               return 0;
        if (!has_nulls && cmin >= cval)                 return 1;
        break;
    default: break;
    }
    return -1;
}

typedef struct {
    ray_t**       vecs;
    uint8_t*     desc;
    /* NULL means "the default for each key's direction" — see
     * sort_nulls_first.  A caller with its own policy passes one flag per
     * key. */
    uint8_t*     nulls_first;
    uint32_t     n_sort;
} sort_cmp_ctx_t;

/* Radix pass context (shared across histogram + scatter phases) */
typedef struct {
    const uint64_t*  keys;
    const int64_t*   idx;
    uint64_t*        keys_out;
    int64_t*         idx_out;
    int64_t          n;
    uint8_t          shift;
    uint32_t         n_tasks;
    uint32_t*        hist;       /* flat [n_tasks * 256] */
    int64_t*         offsets;    /* flat [n_tasks * 256] */
} radix_pass_ctx_t;

/* Lexical ranks of the symbols one SYM column holds (build_sym_rank).
 * Only the ids that occur in the column are ranked: a dense rank in
 * 0..n-1 by (string, id).  blk holds, per 64 ids, the presence bits and
 * how many present ids lie below the word; rank is indexed by an id's
 * position among the present ids.  Defined only for ids the column holds. */
typedef struct ray_sym_rank_s {
    const uint64_t* blk;    /* [2*w]: presence bits of ids 64w..64w+63; [2*w+1]: present ids below 64w */
    const uint32_t* rank;   /* by present position: lexical rank */
    uint32_t        n;      /* distinct ids present */
    bool            full;   /* every id 0..n-1 ranked: rank is by id */
} ray_sym_rank_t;

static inline uint32_t ray_sym_rank_of(const ray_sym_rank_t* r, uint32_t id) {
    if (r->full) return r->rank[id];
    const uint64_t* b = r->blk + 2 * (size_t)(id >> 6);
    uint64_t below = b[0] & ((1ULL << (id & 63)) - 1);
    return r->rank[b[1] + (uint64_t)__builtin_popcountll(below)];
}

/* Key-encoding context for parallel encode phase */
typedef struct {
    uint64_t*       keys;      /* output */
    int64_t*        indices;   /* if non-NULL, initialize indices[i]=i (fused iota) */
    /* Single-key fields: */
    const void*     data;      /* raw column data */
    ray_t*          col;       /* source column (for null bitmap access) */
    int8_t          type;      /* column type */
    uint8_t         col_attrs; /* RAY_SYM width attrs */
    bool            desc;
    /* Where this key's nulls go: 1=first, 0=last.  Read by every typed
     * single-key arm, not just the float one; the composite encode does
     * not consult it and declines a nullable F64 key instead. */
    bool            nulls_first;
    /* SYM rank mapping (NULL if not sym): */
    const ray_sym_rank_t* enum_rank; /* intern_id → sort rank */
    /* Composite-key fields (n_keys > 1): */
    uint8_t         n_keys; /* uint8: filled only under the <=16 radix gates (sort.c/window.c) */
    ray_t**          vecs;
    int64_t         mins[16];
    int64_t         ranges[16];
    uint8_t         bit_shifts[16]; /* bit offset for key k in composite */
    uint8_t         descs[16];
    const ray_sym_rank_t* enum_ranks[16]; /* per-key rank mappings */
} radix_encode_ctx_t;

/* Parallel multi-key min/max prescan context */
typedef struct {
    ray_t*     const* vecs;
    const ray_sym_rank_t* const* enum_ranks;
    uint32_t         n_keys;
    int64_t          nrows;
    uint32_t         n_workers;
    int64_t*         pw_mins;
    int64_t*         pw_maxs;
} mk_prescan_ctx_t;

/* Parallel sort phase 1 context */
typedef struct {
    const sort_cmp_ctx_t* cmp_ctx;
    int64_t*  indices;
    int64_t*  tmp;
    int64_t   nrows;
    uint32_t  n_chunks;
} sort_phase1_ctx_t;

/* Parallel merge pass context */
typedef struct {
    const sort_cmp_ctx_t* cmp_ctx;
    const int64_t*  src;
    int64_t*        dst;
    int64_t         nrows;
    int64_t         run_size;
} sort_merge_ctx_t;

/* Compute the number of significant bytes for radix sort based on type.
 * Returns 1..8: the number of byte passes radix_sort_run needs. */
static inline uint8_t radix_key_bytes(int8_t type) {
    switch (type) {
    case RAY_BOOL: case RAY_U8:   return 1;
    case RAY_I16:                return 2;
    case RAY_I32: case RAY_F32: case RAY_DATE: case RAY_TIME: return 4;
    default:                    return 8;  /* I64, F64, TIMESTAMP, SYM */
    }
}

/* ══════════════════════════════════════════
 * Extern forward declarations — larger functions in exec.c
 * ══════════════════════════════════════════ */

/* ── exec.c (gather helpers) ── */
void multi_gather_fn(void* raw, uint32_t wid, int64_t start, int64_t end);
void gather_fn(void* raw, uint32_t wid, int64_t start, int64_t end);
void partitioned_gather(ray_pool_t* pool, const int64_t* idx, int64_t n,
                        int64_t src_rows, char** srcs, char** dsts,
                        const uint8_t* esz, int64_t ncols);

/* ── filter.c ── */
/* Scan read-ahead registration (ray_pool_scan_set).  exec_scan_add_col adds
 * `col` when it is a mapped fixed-width vector of the registration's length
 * (the first such column sets it, resident or not) whose pages are not
 * already resident, so a warm query registers nothing to read. */
void exec_scan_init(ray_pool_scan_t* s);
void exec_scan_add_col(ray_pool_scan_t* s, ray_t* col);
/* The running select's filter produced selection `sel` (NULL: every row
 * kept, or a compacted table of `kept` rows): request the columns its
 * registration held back for it (query.c). */
void ray_select_scan_filtered(ray_t* sel, int64_t kept);

ray_t* exec_filter(ray_graph_t* g, ray_op_t* op, ray_t* input, ray_t* pred);
ray_t* exec_filter_head(ray_t* input, ray_t* pred, int64_t limit);
/* The one `where:` rule (see filter.c): consumes `pred`, returns an owned
 * BOOL mask of `tn` rows or an error.  `label` prefixes the error. */
ray_t* ray_where_mask_coerce(ray_t* pred, int64_t tn, const char* label);
/* Typed membership kernel (verdict-LUT / SIMD / pool-parallel); NULL when
 * the col/set shape is unsupported — caller falls back to its own path. */
ray_t* ray_in_vec_exec(ray_t* col, ray_t* set, bool negate);
/* A computed LIST set holding strings, read against a SYM operand: the
 * string vector of its texts (symbols by name); NULL when not that shape. */
ray_t* ray_in_sym_list_as_str(ray_t* set);
ray_t* sel_compact(ray_graph_t* g, ray_t* tbl, ray_t* sel,
                   const int64_t* keep_syms, int keep_n);

/* ── expr.c ── */
/* The try_* planners and expr_compile return false for "not this shape".  A
 * failed column bind (or plain request) also returns false but leaves an
 * owned error in *err (ray_error_free); *err is NULL otherwise. */
/* try_affine_sumavg_input's *out_vec is the base scan's column object: the
 * plain column when it is ready, else a RAY_ENCCOL the caller binds
 * (ray_col_src_bind) and reads by range.  try_linear_sumavg_input_i64 and
 * try_prod_sumavg_input_f64 read whole-column pointers: an encoded term not
 * yet materialized declines them (*err NULL). */
/* Borrowed identity of an exact plain I64 slice, valid within one group execution. */
typedef struct {
    const ray_t* obj;
    const void* base;
    int64_t rows, lo, hi;
} affine_bounds_t;
bool try_affine_sumavg_input(ray_graph_t* g, ray_t* tbl, ray_op_t* input_op,
                             bool f64_bias_ok, bool defer_scan,
                             ray_t** out_vec, agg_affine_t* out_affine, ray_t** err);
bool try_affine_sumavg_pair(ray_graph_t* g, ray_t* tbl, ray_op_t* input_op,
                             bool f64_bias_ok, bool defer_scan, affine_bounds_t* bounds,
                             ray_t** out_vec, agg_affine_t* out_affine, ray_t** err);
bool try_linear_sumavg_input_i64(ray_graph_t* g, ray_t* tbl, ray_op_t* input_op, bool lone, bool avg,
                                 agg_linear_t* out_plan, ray_t** err);
bool try_prod_sumavg_input_f64(ray_graph_t* g, ray_t* tbl, ray_op_t* input_op,
                               agg_prod_t* out, ray_t** err);
bool expr_compile(ray_graph_t* g, ray_t* tbl, ray_op_t* root, ray_expr_t* out, ray_t** err);
ray_t* expr_eval_full(const ray_expr_t* expr, int64_t nrows);
/* A failed expr_eval_full result: NULL or oom keeps the caller's fallback;
 * any other error (a range read's corrupt, a cancel) is the query's answer,
 * since a fallback would re-read the same column and hide the path. */
static inline bool expr_eval_err_fatal(ray_t* v) {
    return v && RAY_IS_ERR(v) && strcmp(ray_err_code(v), "oom") != 0;
}
/* Test hook: run the morsel evaluator of a BOOL program over [start, end)
 * (at most EXPR_MORSEL rows, any alignment) into out[0 .. end - start). */
void ray_expr_test_eval_range(const ray_expr_t* expr, int64_t start, int64_t end,
                              uint8_t* out, ray_t** err);
/* Test hook: the parted evaluator runs every segment instead of stopping
 * at the first failing one (false restores the stop). */
void ray_expr_test_parted_all_segments(bool on);
/* Monotonic count of fused-expression morsels decided from statistics
 * (zone or directory) without reading their rows.  Tests. */
int64_t ray_expr_test_zone_skips(void);
/* Test hook: selection segments a single-leaf program emitted from an RLE
 * view's runs (expr_leaf_emit), never expanded to bools. */
int64_t ray_expr_test_leaf_runs(void);

/* exec.c test hook: membership tests the sparse filter refinement took
 * (refine_in_keep) since process start. */
uint64_t ray_exec_test_refine_in(void);
/* join.c test hook: ids the SYM key translations (join_sym_xlat) resolved
 * by string lookup, the misses of the per-domain-pair cache, since
 * process start. */
uint64_t ray_join_test_sym_finds(void);
/* exec.c test hook: filter chains pruned from their conjuncts' chunk
 * statistics before running (exec_filter_chain_prune), and the selection
 * segments (vectors) they dropped, since process start. */
void ray_exec_test_zone_prune(uint64_t* calls, uint64_t* pruned_segs);
#ifdef DEBUG
/* Completed synchronous sorted-find kernels; no release instrumentation. */
uint64_t ray_find_test_sorted_runs(bool reset);
/* Unboxed same-type atom scans: unsorted, or sorted and at most 64 rows. */
uint64_t ray_find_test_typed_scans(bool reset);
/* Successful query-level narrowed-source constructions, not physical reads. */
uint64_t ray_query_test_parted_pruned_sources(bool reset);
/* One count normalization pass. Mark only a fresh helper call on entry. */
ray_t* ray_query_test_count_atom(ray_t* e, ray_t* tbl, ray_t* outs, bool mark, int* changes);
#endif
/* exec.c test hook: later `in` conjuncts over a single-file generation-2
 * column answered by range (in_sel_single_within) since process start. */
uint64_t ray_exec_test_in_single_within(void);
/* temporal.c test hook: extract ops (exec_extract) the DAG executor ran
 * since process start. */
uint64_t ray_temporal_test_dag_extracts(void);
/* query.c test hook: counts the (count (select ... where <compare>)) fast
 * path answered since process start. */
uint64_t ray_query_test_count_fast(void);
/* query.c test hook: the grouped distinct counts the route gate
 * (ray_cd_two_pass_preferred) sent to the two-pass rewrite, and those it
 * sent to the slices, since process start. */
void ray_query_test_cd_gate(uint64_t* rewrite, uint64_t* slices);
/* query.c test hook: the route a grouped distinct count takes past the gate,
 * whatever it decides — 0 the gate's, 1 the rewrite, 2 the slices.
 * Disarmed by ray_test_hooks_off. */
void ray_query_test_cd_route(int route);
/* query.c test hook: true turns off ray_select_impl's net (a select that
 * answers while the pool's dispatches were cancelled answers `cancel`), so a
 * test pins each stage's own check.  Disarmed by ray_test_hooks_off. */
void ray_query_test_cancel_net_off(bool off);
/* query.c test hook: the keyless bind (#2984) fails the nth growth of its
 * aggregate arrays from now, past their first 64 (0 = off).  Disarmed by
 * ray_test_hooks_off. */
void ray_query_test_fail_bind_grow(int64_t nth);
/* query.c test hook: the largest unordered take the rewrite's first-N pick
 * serves from its small set (CD_FIRSTN_SET_MAX); past it, every group's
 * first row is found.  Negative restores the default; disarmed by
 * ray_test_hooks_off. */
void ray_query_test_cd_firstn_set_max(int64_t cap);
/* query.c test hook: selects whose parted source was pruned before fetch,
 * and the partitions they dropped, since process start. */
void ray_query_test_part_prune(uint64_t* runs, uint64_t* pruned_parts);
/* query.c test hook: the plan's oom flag on this thread, clear between
 * queries (#2330). */
bool ray_query_test_plan_oom(void);
/* Expressions a grouped select evaluated once per group (#1729; debug). */
uint64_t ray_query_test_group_evals(void);
#ifdef DEBUG
/* Schema lookups for names discovered in grouped eval (#3184). */
uint64_t ray_query_test_group_read_lookups(void);
#endif
/* outputs read as a row-aligned membership column, debug builds (#2704) */
uint64_t ray_query_test_members_aligned(void);
/* query.c test hook: rows of data[0, n) of `type` (BOOL, U8, I16, I32,
 * I64, DATE, TIME, TIMESTAMP) for which `x op rhs` holds, op 1..6 = == !=
 * < <= > >=; ref: through the reference widening compare instead of the
 * native-width kernels. */
int64_t  ray_query_test_count_compare(int8_t type, const void* data, int64_t n, int64_t rhs,
                                      int op, bool ref);

/* Fused predicate→selection (skips the full BOOL vec).
 *
 * Compiles and evaluates `pred` in selection-output mode (per-task rowsel
 * builders dispatched over [0,nrows), then finished into one rowsel block).
 * Handles the parted/non-BOOL guard.
 * Returns:
 *   - non-NULL rowsel block  → the selection (caller installs / reads it).
 *   - NULL with *all_pass=1  → every row passed (all-pass = "no selection").
 *   - NULL with *all_pass=0  → disabled / unsupported, or an OOM before the
 *                              dispatch (builders, rowsel block) — caller falls
 *                              back to exec_node→ray_rowsel_from_pred unchanged.
 *   - an owned error         → a column bind or a range read failed, a task's
 *                              fused or range scratch ran out of memory (oom),
 *                              or the dispatch was cancelled; the caller
 *                              returns it (no fallback). */
ray_t* exec_pred_to_selection(ray_graph_t* g, ray_op_t* pred, int64_t nrows,
                              bool* all_pass);
/* exec_pred_to_selection of `pred` ANDed with the existing selection `sel`
 * (borrowed): only the segments sel keeps are evaluated, with the fused
 * path's encoded leaves.  The same tri-state return (a block, NULL with
 * *all_pass, NULL unsupported) or an owned error. */
ray_t* exec_pred_refine_selection(ray_graph_t* g, ray_op_t* pred, ray_t* sel, bool* all_pass);

/* Per-morsel "fill this morsel's bool" callback used by pred_sel_drive.
 * Writes out[0..n) (1=selected, 0=not) for the kernel's verdict on global
 * rows [start, start+n).  Null rows must resolve to 0 (not-selected).  `sc`
 * is the calling task's range scratch: initialized at the task's start and
 * freed at its end on the same thread, so a fill that range-reads one
 * source keeps one decode buffer per task, not per morsel. */
typedef void (*pred_sel_fill_fn)(void* ctx, ray_col_scratch_t* sc, int64_t start,
                                 int64_t n, uint8_t* out);

/* Generic selection-output driver: dispatch `fill` over [0,nrows) in the
 * per-task rowsel-builder model, stitch into one block.  Same tri-state
 * return as exec_pred_to_selection (block / NULL+all_pass / NULL).  Used by
 * the standalone predicate kernels (exec_in_to_selection).  With `fail`
 * (initialized by the caller, noted by the fill), the dispatch's verdict is
 * ray_scan_fail_finish's: the lowest noted failure, else `cancel` for a
 * cancelled dispatch, returned as an owned error (no block). */
ray_t* pred_sel_drive(int64_t nrows, pred_sel_fill_fn fill, void* fill_ctx,
                      ray_scan_fail_t* fail, bool* all_pass);

/* `in` / `not-in` selection-output worker: a root OP_IN / OP_NOT_IN over a
 * flat column + literal set, streaming membership bools straight into a
 * rowsel (a generation-2 column is read by range).  Same tri-state return as
 * exec_pred_to_selection; NULL+all_pass=0 for any unsupported shape (non-CONST
 * set, parted/MAPCOMMON/STR/GUID column) → bool-path fallback; an owned
 * error for a bind or range-read failure or a cancel. */
ray_t* exec_in_to_selection(ray_graph_t* g, ray_op_t* pred, int64_t nrows,
                            bool* all_pass);
/* (== s "c") / (!= s "c") on a STR column whose source is generation 2
 * (single file or parted with an encoded segment), as a rowsel.  Byte
 * equality, nulls included ("" is the in-band null).  Per segment: one
 * dictionary lookup; chunks and vectors decided from code bounds; STR_DICT
 * vectors compared on codes; other vectors range-read and compared on
 * bytes.  Same tri-state as exec_pred_to_selection; NULL with *all_pass
 * false for any other shape (generation 0, a published materialization of
 * a single-file column, a SYM constant: their path is unchanged). */
ray_t* exec_str_to_selection(ray_graph_t* g, ray_op_t* pred, int64_t nrows, bool* all_pass);
/* exec_str_to_selection ANDed with the installed selection `sel`
 * (borrowed; a later conjunct, exec_pred_refine_selection): a morsel sel
 * drops is not read.  The same returns. */
ray_t* exec_str_refine_selection(ray_graph_t* g, ray_op_t* pred, ray_t* sel, bool* all_pass);
/* Test hook: STR selections answered (within 0: a first conjunct; 1: a
 * refinement) since process start. */
uint64_t ray_exec_test_str_sel(int within);
ray_t* exec_elementwise_unary(ray_graph_t* g, ray_op_t* op, ray_t* input);
ray_t* exec_elementwise_binary(ray_graph_t* g, ray_op_t* op, ray_t* lhs, ray_t* rhs);
ray_t* exec_sym_order(uint16_t opcode, ray_t* lhs, ray_t* rhs,
                      bool l_scalar, bool r_scalar);

/* ── sort_exec.c ── */
int sort_cmp(const sort_cmp_ctx_t* ctx, int64_t a, int64_t b);
void sort_insertion(const sort_cmp_ctx_t* ctx, int64_t* arr, int64_t n);
void sort_merge_recursive(const sort_cmp_ctx_t* ctx,
                          int64_t* arr, int64_t* tmp, int64_t n);
void sort_phase1_fn(void* arg, uint32_t worker_id, int64_t start, int64_t end);
void sort_merge_fn(void* arg, uint32_t worker_id, int64_t start, int64_t end);
/* One round of the comparator merge sort: runs of run_size rows of src
 * merged pairwise into dst, stably, the work of every pair spread over the
 * pool's workers (serial without a pool). */
void sort_merge_pass(ray_pool_t* pool, const sort_cmp_ctx_t* cmp,
                     const int64_t* src, int64_t* dst, int64_t nrows, int64_t run_size);
void key_introsort(uint64_t* keys, int64_t* idx, int64_t n);
double detect_sortedness(ray_pool_t* pool, const uint64_t* keys, int64_t n);
uint8_t compute_key_nbytes(ray_pool_t* pool, const uint64_t* keys,
                            int64_t n, uint8_t type_max);
int64_t* radix_sort_run(ray_pool_t* pool, uint64_t* keys, int64_t* indices,
                         uint64_t* keys_tmp, int64_t* idx_tmp,
                         int64_t n, uint8_t n_bytes,
                         uint64_t** sorted_keys_out);
uint64_t* packed_radix_sort_run(ray_pool_t* pool, uint64_t* data,
                                 uint64_t* tmp, int64_t n, uint8_t n_bytes);
int64_t* msd_radix_sort_run(ray_pool_t* pool, uint64_t* keys, int64_t* indices,
                              uint64_t* keys_tmp, int64_t* idx_tmp,
                              int64_t n, uint8_t n_bytes,
                              uint64_t** sorted_keys_out);
void radix_encode_fn(void* arg, uint32_t wid, int64_t start, int64_t end);
/* A double as a composite radix component: the bits read as an i64 with
 * a negative value's low 63 bits flipped, so signed i64 order equals
 * numeric order.  The composite prescans take SIGNED min/max per key; the
 * single-key encoding (bits ^ mask) is unsigned-ordered instead and would
 * put every positive below every negative there.  The encode subtracts the
 * min and so only needs the same form on both sides.  -0.0 reads as +0.0:
 * the comparator holds the two equal, so a tie between them must not be
 * split by sign here either (it was, above the comparator's row count). */
static inline int64_t radix_f64_ord(double x) {
    if (x == 0.0) x = 0.0;
    uint64_t bits;
    memcpy(&bits, &x, 8);
    return (int64_t)(bits ^ (-(bits >> 63) >> 1));
}

/* A float null is NaN.  Its bits would pack above every real number, so a
 * null-bearing float key sorted one way below 64 rows (comparator: a null
 * is the smallest value) and the other above (composite).  Instead the
 * prescans leave nulls out of the key's min/max, radix_key_bounds_finish
 * reserves the slot below the minimum, and the encode maps a null there:
 * first on ascending, last on descending, as the I64 sentinel INT64_MIN
 * already is and as the comparator orders it. */
static inline bool radix_f64_is_null(double x) { return x != x; }

/* Final bounds of key `col` for the composite, once kmin/kmax hold the
 * min/max over its non-null values.  An F64 key that may hold nulls gets
 * one slot below its minimum for them; a key with no non-null value at all
 * (every row null) spans a single slot. */
static inline void radix_key_bounds_finish(ray_t* col, int64_t* kmin, int64_t* kmax) {
    if (col->type != RAY_F64) return;
    if (*kmin > *kmax) { *kmin = 0; *kmax = 0; }
    if (ray_vec_may_have_nulls(col)) *kmin = (int64_t)((uint64_t)*kmin - 1);
}
void mk_prescan_fn(void* arg, uint32_t wid, int64_t start, int64_t end);
/* Lexical ranks of the ids `col` holds over its first nrows rows; caller
 * scratch_free()s *hdr_out.  NULL on OOM or an id past UINT32_MAX - 1. */
const ray_sym_rank_t* build_sym_rank(ray_t* col, int64_t nrows, ray_t** hdr_out);
ray_t* exec_sort(ray_graph_t* g, ray_op_t* op, ray_t* tbl, int64_t limit);
/* HEAD(SORT) of `limit` rows under the lazy selection `sel` (borrowed),
 * late materialization: the keys compacted and top-k'd, then only the
 * winners' rows gathered, the old route's answer row for row.  NULL when
 * the shape is not the top-k shortcut's (compact the table and sort). */
ray_t* exec_sort_head_sel(ray_graph_t* g, ray_op_t* op, ray_t* tbl, ray_t* sel, int64_t limit);
uint64_t ray_sort_test_late_heads(void);   /* test hook: HEAD(SORT)s it answered */
#ifdef DEBUG
/* Single-key top-k selections run on the pool (topk_sel_run). */
uint64_t ray_sort_test_topk_chunked(void);
/* Buffer pairs (ranges x room) the last single-key top-k selection reserved
 * (0 when it ran in place). */
int64_t ray_sort_test_topk_pairs(void);
/* Single-key top-k selections made in place (topk_place_fn), no buffers. */
uint64_t ray_sort_test_topk_inplace(void);
/* Parted columns sel_compact gathered on the pool (sel_parted_gather). */
uint64_t ray_filter_test_parted_runs(void);
/* Columns a filter gathered: sel_compact's kept columns, and every column
 * of exec_filter_head's input (#1691). */
uint64_t ray_filter_test_cols_gathered(void);
#endif

/* exec.c: the rows of ids[0..n) the filter keeps (#1695). */
ray_t* exec_filter_keep_rows(ray_graph_t* g, ray_op_t* filter_op, int64_t* ids, int64_t n,
                             int64_t* kept);

/* ── join.c ── */
ray_t* exec_join(ray_graph_t* g, ray_op_t* op, ray_t* left_table, ray_t* right_table);
ray_t* exec_antijoin(ray_graph_t* g, ray_op_t* op,
                     ray_t* left_table, ray_t* right_table);
ray_t* exec_window_join(ray_graph_t* g, ray_op_t* op,
                        ray_t* left_table, ray_t* right_table);
ray_t* ray_join_mask(ray_t* left_table, ray_t* right_table,
                     const int64_t* key_names, uint32_t n_keys, bool anti);
/* How two time-key columns of an as-of or window join compare (#3509):
 * JOIN_TK_I64 by stored number (narrow lanes widened), JOIN_TK_NS with DATE
 * and TIME turned into nanoseconds, JOIN_TK_F64 by float value; 0 for a pair
 * that does not compare (a `type` error).  Decided once per join call. */
enum { JOIN_TK_TYPE = 0, JOIN_TK_I64, JOIN_TK_NS, JOIN_TK_F64 };
int join_time_key_kind(int8_t a, int8_t b);
/* Whether equi-join keys of types a and b can be joined (#3510): not a
 * symbol with a non-symbol, nor a float with a type it does not compare
 * with.  The front ends check it once per key; STR is checked there. */
bool join_key_types_comparable(int8_t a, int8_t b);
/* The kind both bounds of a window take against one time column, from each
 * bound's kind: the same kind, NS over I64, F64 over I64, else 0. */
int join_time_key_kind_merge(int k1, int k2);
/* Column `col` as int64 keys ordered as `kind` compares, in *keys: NULL when
 * the column's own 8-byte data serves (aliased, no copy), else an owned
 * vector holding the keys (one pass, parallel when large), or an error. */
ray_t* join_time_keys(ray_t* col, int kind, const int64_t** keys);
/* join_time_keys written into dst[0..col->len): NULL, or an error. */
ray_t* join_time_keys_into(ray_t* col, int kind, int64_t* dst);
/* The kind of a window join's two interval bounds (the vectors of
 * `intervals`) against right time type rt, their types in *lt / *ht.
 * JOIN_TK_I64 when the bounds are not two vectors (refused later). */
int join_window_time_kind(ray_t* intervals, int8_t rt, int8_t* lt, int8_t* ht);

/* ── group.c ── */
/* Builtin prod over one evaluator group's operand (#3194). */
ray_t* ray_group_prod(ray_t* input);
/* SUM or PROD of n > 1 copies of a non-null F64. Caller owns *scratch
 * (initially NULL), including on error, and may reuse it across groups. */
ray_t* ray_reduce_repeat_f64(uint16_t opcode, double x, int64_t n, ray_t** scratch);
ray_t* exec_reduction(ray_graph_t* g, ray_op_t* op, ray_t* input);
/* Reduction `opcode` (out_type: the op's, 0 for the input's) over a bound
 * encoded source without a selection: the result exec_reduction gives over
 * its materialization, from directory statistics where agg.c answers a
 * generation-0 CHUNK_ZONE column from its zone (ray_zone_dir_answer),
 * else by range reads.  NULL when the type or op is not served here (the
 * caller takes the plain path); otherwise a result or an owned error. */
ray_t* ray_reduce_src(ray_col_src_t* src, uint16_t opcode, int8_t out_type);
/* Test hook (C tests only): 0 normal routing; 1 skip the v2 aggregate
 * engine (legacy ladder); 2 also skip the direct-array route (legacy
 * radix); 3 also skip the slice-group probe.  Disarmed by
 * ray_test_hooks_off. */
void ray_group_test_route(int route);
/* Fail the next scalar chunk-buffer allocation, then disarm automatically. */
void ray_group_test_fail_scalar_alloc(int fail);
/* Test hooks (C tests only) for the guid distinct kernel: fail its nth
 * scratch allocation, a worker's table included (0 = off); cap a worker's
 * table at `slots` (32 or more, rounded down to a power of 2; 0 = off).
 * Disarmed by ray_test_hooks_off. */
void ray_distinct_guid_test_fail_alloc(int64_t nth);
void ray_distinct_guid_test_table_cap(int64_t slots);
/* Test hook (C tests only): fail the nth slot table of the parallel
 * per-group count distinct's partitions, in the order the workers take
 * them (0 = off).  Disarmed by ray_test_hooks_off. */
void ray_cdpg_test_fail_slots(int64_t nth);
/* Test hook (C tests only): the scalar route's chunk walk (scalar_chunk_fn)
 * runs serially in tasks of `rows` rows, any cut (as ray_pool_dispatch's
 * grain after its ring clamp); 0 dispatches as usual.  Disarmed by
 * ray_test_hooks_off. */
void ray_group_test_scalar_grain(int64_t rows);
/* Test hook (C tests only): the scalar route's F64 lane sum of d[0, n) at
 * absolute row row0, as one block (*whole) and as pieces cut at cuts[]
 * through the staged piece function (*cut). */
void ray_group_test_f64_lanes(const double* d, int64_t row0, int64_t n, const int64_t* cuts,
                              int ncuts, double* whole, double* cut);
#ifdef DEBUG
/* Test hook (C tests only, DEBUG builds): the number of row-and-input steps
 * the scalar route has taken through its generic per-row path
 * (scalar_accum_agg), on every thread, since the process started.  A keyless
 * sum, min, max, prod, first or last over a plain numeric column takes none:
 * each runs a typed loop (#1628). */
int64_t ray_group_test_scalar_generic_rows(void);
#endif
ray_t* exec_reduction_src(ray_graph_t* g, ray_op_t* op, ray_col_src_t* src);
/* ray_first_fn / ray_last_fn of a bound source for the types they read
 * with collection_elem among those served here (I32, I16, BOOL, U8, DATE,
 * TIME, TIMESTAMP): row 0 (len - 1) itself, a null row a typed null, read
 * by range.  NULL for any other type; else an atom or an owned error. */
ray_t* ray_reduce_src_elem(ray_col_src_t* src, bool last);
/* (collection.c) The value (at tbl 'col) returns eagerly. */
ray_t* ray_table_col_value(ray_t* tbl, int64_t sym);
ray_t* exec_count_distinct(ray_graph_t* g, ray_op_t* op, ray_t* input);

/* Parallel distinct for large fixed-width columns: radix-partitioned
 * dedup (exec_count_distinct's layout) returning an I64 vec of
 * first-occurrence row ids in first-appearance order.  Returns NULL
 * when the kernel doesn't apply (unsupported type, small input, no
 * pool) — caller falls back to the eager hashset.  Errors are
 * RAY_IS_ERR ray_t*. */
ray_t* distinct_radix_first_ids(ray_t* input);

/* Single-pass per-group count(distinct).  Returns I64 vec of length
 * n_groups, or NULL if `src->type` isn't a supported scalar/SYM type
 * (caller falls back to per-group exec_count_distinct).  Errors are
 * returned as RAY_IS_ERR ray_t*. */
/* Up to this many groups, ray_count_distinct_per_group partitions the rows
 * by (group, value), so few large groups spread over the workers; the
 * select routes such shapes to it (ray_cd_few_groups_kernel_ok: workers to
 * spread over, room for its buffers) instead of the per-group slices. */
#define CDPG_FEW_GROUPS 4096
bool ray_cd_few_groups_kernel_ok(int64_t n_rows, int64_t n_groups);
ray_t* ray_count_distinct_per_group(ray_t* src, const int64_t* row_gid,
                                    int64_t n_rows, int64_t n_groups);

/* Mean and median of durations are durations: round an F64 atom / vector of
 * nanosecond counts to a TIMESPAN one (consumes its argument; nulls stay
 * null, errors pass through).  See agg.c. */
ray_t* ray_timespan_of_f64_atom(ray_t* r);
ray_t* ray_timespan_of_f64_vec(ray_t* col);
/* The type a time-series op's run gives on a flat vector of type `t`, or 0
 * when the run refuses `t` or `opcode` is not one of them (collection.c). */
int8_t ray_ts_result_type(uint16_t opcode, int8_t t);
/* ray_ts_result_type for opcode OP_LAG .. OP_MDEV and t > 0, remembered:
 * entry [opcode - OP_LAG][t] is filled from ray_ts_result_type the first
 * time it is asked and read with one load after that.  0 is "not asked
 * yet" or a refusal, which ask ray_ts_result_type again (collection.c). */
extern uint8_t g_ts_result_memo[OP_MDEV - OP_LAG + 1][128];
static inline __attribute__((always_inline)) int8_t ray_ts_result_type_memo(uint16_t opcode, int8_t t) {
    uint8_t* e = &g_ts_result_memo[opcode - OP_LAG][(uint8_t)t & 127];
    int8_t r = (int8_t)__atomic_load_n(e, __ATOMIC_RELAXED);
    if (__builtin_expect(r != 0, 1)) return r;
    r = ray_ts_result_type(opcode, t);
    if (r > 0) __atomic_store_n(e, (uint8_t)r, __ATOMIC_RELAXED);
    return r;
}
/* The element type a node's value has when it runs, known without running
 * it (#2064).  Meaningful only while the node has OP_FLAG_RUN_TYPE: pad[0]
 * means other things on other nodes (an OP_SCAN keeps its table there).
 * Set with ray_op_note_run_type on: a time-series step ray_lazy_append adds
 * over a value of known type, and the OP_CONST vector a shared value
 * settles to (> 0: the type); and the step a time-series builtin's call
 * starts over a vector (< 0: minus the vector's type, the step's input,
 * from which ray_lazy_append works out the step's type when it extends
 * it). */
#define OP_RUN_TYPE(op) (*(int8_t*)&(op)->pad[0])
static inline void ray_op_note_run_type(ray_op_t* op, int8_t t) {
    OP_RUN_TYPE(op) = t;
    op->flags |= OP_FLAG_RUN_TYPE;
}
/* The error a time-series op's run raises on a flat vector of type `t`,
 * or NULL when it accepts `t` (collection.c). */
ray_t* ray_ts_input_error(uint16_t opcode, int8_t t);
/* The error sum, avg and prod raise on element type `t`, or NULL (agg.c). */
ray_t* agg_input_error(uint16_t op, int8_t t);

/* Parallel exact median per group via ray_pool_dispatch_n.  idx_buf is
 * the group-contiguous row-index layout produced by the upstream
 * group-by phase (already prefix-summed; offsets[g]..offsets[g]+
 * grp_cnt[g] is group g's slice).  Returns F64 vec of n_groups, NULL
 * on unsupported source type (caller falls back to serial). */
ray_t* ray_median_per_group_buf(ray_t* src,
                                const int64_t* idx_buf,
                                const int64_t* offsets,
                                const int64_t* grp_cnt,
                                int64_t n_groups);

/* Parallel per-group bounded top-K / bot-K via ray_pool_dispatch_n.
 * Reuses the same idx_buf/offsets/grp_cnt layout as
 * ray_median_per_group_buf.  K must be >= 1; cells shorter than K when
 * grp_cnt[gi] < K (matches the standalone topk_take_vec convention).
 * desc=1 → top (K largest, descending), desc=0 → bot (K smallest,
 * ascending).  Returns ray_list_new(n_groups), each cell is a vec of
 * the same type as `src`.  NULL on unsupported source type. */
ray_t* ray_topk_per_group_buf(ray_t* src,
                              int64_t k,
                              uint8_t desc,
                              const int64_t* idx_buf,
                              const int64_t* offsets,
                              const int64_t* grp_cnt,
                              int64_t n_groups);

/* Per-group min/max/first/last for wide element types (STR/GUID).  Same
 * idx_buf/offsets/grp_cnt layout as the median/topk kernels; materialises the
 * winning element per group into a typed result column.  Returns NULL for a
 * non-wide src (caller falls back to the numeric path). */
ray_t* ray_wide_minmax_per_group_buf(ray_t* src, uint16_t op,
                                     const int64_t* idx_buf,
                                     const int64_t* offsets,
                                     const int64_t* grp_cnt,
                                     int64_t n_groups);

ray_t* exec_group(ray_graph_t* g, ray_op_t* op, ray_t* tbl, int64_t group_limit);

/* Monotonic count of streaming parted-GROUP kernel (exec_group_per_partition)
 * entries.  O(1) per query; surfaced via (.sys.mem)'s "group-perpart-runs". */
int64_t ray_group_perpart_runs(void);
/* Runs of the two-pass derived-key grouping that took its fused passes
 * (ops/query.c dk2_fuse_*): (.sys.mem)'s dkey-fused-runs. */
int64_t ray_derived_key_fused_runs(void);
/* Runs of the partitioned dense grouping that counted its groups in place,
 * every aggregate a COUNT (ops/agg_engine.c): (.sys.mem)'s
 * group-count-parts-runs. */
int64_t ray_group_count_parts_runs(void);
/* Runs of the per-distinct-code string path (ops/string.c, sym_map_by_code)
 * that served since process start: (.sys.mem)'s sym-map-runs. */
int64_t ray_string_sym_map_runs(void);
/* Of them, the runs over rows (a domain of more than 64 positions per row)
 * and the runs whose every entry mapped to its own string (the column is
 * the result): (.sys.mem)'s sym-map-row-runs and sym-map-same-runs. */
int64_t ray_string_sym_map_row_runs(void);
int64_t ray_string_sym_map_same_runs(void);
/* The like conjuncts of a filter matched straight into its selection
 * (ray_like_sym_sel): (.sys.mem)'s like-sel-runs. */
int64_t ray_string_like_sel_runs(void);
/* A BOOL or I64 value of one SYM column's string evaluated once per code
 * the rows use (ops/string.c): the plan hook (NULL: not such a value, its
 * operators run), the same check with nothing run, and an if chain's
 * conditions over the used codes of select_if_coded (1 served, 0 not, -1
 * cancelled).  Runs that served and their rounds of codes: (.sys.mem)'s
 * str-code-runs and str-code-rounds. */
ray_t*  ray_str_code_exec(ray_graph_t* g, ray_op_t* op);
bool    ray_str_code_ok(ray_graph_t* g, ray_op_t* op);
int     ray_str_code_chain(ray_graph_t* g, ray_op_t* const* conds, int k, int64_t col_sym, ray_t* col,
                           int64_t dn, const uint64_t* bits, const uint32_t* prefix, int64_t used,
                           const uint8_t* map, uint8_t* out);
int64_t ray_string_str_code_runs(void);
int64_t ray_string_str_code_rounds(void);
/* A select's values of one SYM column swept together (ops/string.c): the
 * select opens a scope (the token restores the enclosing one at close),
 * names its values' plans to the build — those that read the bytes of the
 * column most of them read are evaluated in one sweep of its dictionary —
 * and each value's own run takes its values from there.  Runs served so:
 * (.sys.mem)'s str-code-batch-hits. */
void*   ray_str_code_batch_open(void);
void    ray_str_code_batch_close(void* tok);
void    ray_str_code_batch_build(ray_graph_t* const* gs, ray_op_t* const* ops, int n);
bool    ray_str_code_batch_candidate(ray_graph_t* g, ray_op_t* op);
int64_t ray_string_str_code_batch_hits(void);
/* A streamed select's values per code across its chunks (ops/string.c):
 * the stream opens a memo of at most `room` bytes before its first chunk
 * (the token restores the enclosing one at close, which frees it); each
 * value's run then evaluates only the codes no earlier chunk did.  The
 * entries evaluated and those a memo served, over all queries, and the
 * bytes the open memos hold. */
void*   ray_str_code_memo_open(int64_t room);
void    ray_str_code_memo_close(void* tok);
int64_t ray_string_str_code_evals(void);
int64_t ray_string_str_code_memo_hits(void);
int64_t ray_string_str_code_memo_bytes(void);
/* The value `op` (NULL: none) is taken as a U8 by its caller when it is
 * such a value of constants within a byte, an `if` of 0 and 1 (the caller
 * reads the values, never the type: a grouping's key it gives back as I64,
 * a sum or a mean); ray_str_code_narrowed: whether it was. */
void    ray_str_code_narrow_set(const ray_op_t* op);
bool    ray_str_code_narrowed(void);
/* the values made so, over all queries: (.sys.mem)'s str-code-narrowed */
int64_t ray_string_str_code_narrowed(void);
/* The opcodes a value of ray_str_code_exec can have at its root. */
static inline bool ray_str_code_root(uint16_t opc) {
    switch (opc) {
    case OP_LIKE: case OP_STRLEN: case OP_STR_FIND: case OP_ISNULL: case OP_NOT:
    case OP_AND: case OP_OR: case OP_EQ: case OP_NE: case OP_LT: case OP_LE:
    case OP_GT: case OP_GE: case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
    case OP_IDIV: case OP_MIN2: case OP_MAX2: case OP_IF:
        return true;
    default:
        return false;
    }
}
/* Serial grouping invocations that used exact boxed-I64 hashing. */
int64_t ray_group_boxed_i64_runs(void);
/* Monotonic count of exec_group_per_partition runs that returned their
 * result (not the concat fallback's NULL, not an error).  Tests. */
int64_t ray_group_perpart_done(void);
/* Per-partition non-null count slots built for nullable AVG/VAR/DEV inputs
 * (test hook; a null-free input keeps the row count). */
int64_t ray_group_perpart_nn_slots(void);

/* Monotonic count of exec_group_parted's in-place concat groups (the
 * parted columns grouped from their segments, no flatten).  Tests. */
int64_t ray_group_segstream_runs(void);
/* Monotonic bytes of null fill the parted group built for ragged
 * partitions' stand-ins (bounded per query by the group's transient
 * budget, AGG_COMPACT_BITMAP_BUDGET).  Tests. */
int64_t ray_group_null_fill_bytes(void);
/* Monotonic count of rows the direct-array key prescan walked over a
 * staged (generation-2) key by range (minmax_piece).  Tests. */
int64_t ray_group_test_minmax_staged_rows(void);
/* Monotonic count of per-partition unordered takes answered from the
 * first keys read up front (grp_first_keys_scan).  Tests. */
int64_t ray_group_firstkeys_runs(void);

/* A parted fixed-width column (a plain parted wrapper or a RAY_ENCCOL_PARTED
 * slot; base neither STR nor LIST) copied into one owned flat vector of
 * `total` rows: segments read by range (in place when plain or already
 * materialized, a vector at a time when encoded; never materialized), SYM
 * cells at the widest segment's width over the first segment's domain,
 * HAS_NULLS from the segments.  An owned vector or error. */
ray_t* parted_flatten_fixed(ray_t* col, int64_t total);
/* parted_flatten_fixed reading a hand-built plain wrapper's missing (NULL)
 * segments as their partitions' rows of nulls (cnt / ncnt: the partition-key
 * counts, parted_table_counts). */
ray_t* parted_flatten_fixed_c(ray_t* col, int64_t total, const int64_t* cnt, int64_t ncnt);
/* Test hook: parted_flatten_fixed calls since process start (the flat
 * copies of parted columns the group fallbacks make). */
int64_t ray_group_test_flat_copies(void);
/* Test hook: pivots whose first / last ran over row numbers (pivot_edge_by_row,
 * the positional route for a value column that may hold a null, #1420). */
int64_t ray_pivot_test_by_row(void);
/* Test hook: slots of window min / max's last SYM rank map (dense ids or hash). */
int64_t ray_window_test_rank_slots(void);
/* The widest SYM width class over a parted SYM column's segments (a plain
 * parted wrapper or a RAY_ENCCOL_PARTED slot), read from their headers: the
 * width a vector holding every segment's ids needs.  0 for anything else. */
uint8_t parted_sym_width(ray_t* col);

/* Monotonic count of streaming parted asof-join per-partition (day) runs
 * bumped once per partition processed by the streaming asof path in query.c.
 * O(1) per partition; surfaced via (.sys.mem)'s "asof-perpart-runs". */
int64_t ray_asof_perpart_runs(void);

/* Monotonic count of per-partition runs taken by either parted ORDER BY
 * streaming path (concat of pre-sorted partitions, or per-partition top-k).
 * Bumped once per partition; surfaced via (.sys.mem)'s "sort-perpart-runs". */
int64_t ray_sort_perpart_runs(void);

/* Monotonic count of per-segment runs taken by the case-a streaming parted
 * window fast-path (PARTITION BY includes the physical/date key).  Bumped
 * once per segment; surfaced via (.sys.mem)'s "window-perpart-runs". */
int64_t ray_window_perpart_runs(void);

/* Monotonic count of per-segment runs taken by the join broadcast-streaming
 * fast-path (exactly one side parted, streamed against the whole other
 * side).  Bumped once per segment; surfaced via (.sys.mem)'s
 * "join-perpart-runs". */
int64_t ray_join_perpart_runs(void);

/* Are these key columns already sorted (single uniform direction) under the
 * sort's lexicographic ordering?  Null-free integer-family / SYM keys only;
 * everything else returns false.  O(nrows) with early bail.  Defined in
 * sort.c; used by the parted ORDER BY streaming path. */
bool ray_key_cols_sorted(ray_t** key_cols, int64_t n_keys, uint8_t descending,
                         int64_t nrows);

/* Build a flat table holding one segment (seg_idx) of a parted table:
 * parted columns yield segs[seg_idx], MAPCOMMON columns are broadcast.
 * Returns an owned flat RAY_TABLE (rc=1), or a RAY_IS_ERR value.  Defined
 * in exec.c; consumed by the streaming parted asof path in query.c. */
ray_t* build_segment_table(ray_t* parted_tbl, int32_t seg_idx);

/* May the DAG rooted at `root` run segment by segment with a concat merge:
 * streamable ops only, scalar constants only, and a scan of the default
 * table.  Defined in exec.c; the parted per-segment sort/take and asof
 * routes in query.c decide a clause's eligibility with it. */
bool dag_can_stream(ray_graph_t* g, ray_op_t* root);
/* Value invariance under order-preserving restriction of the default rows:
 * primitive scalars/row expressions only, with fixed membership-set edges.
 * Caller must separately establish the input/default-table correspondence.
 * Read-only and bounded; false declines a rewrite, not the language program.
 * This does not prove structural-domain or exception-order equivalence. */
bool ray_expr_subset_invariant(ray_graph_t* g, uint32_t root_id);
/* Is node `op` one value per row of the query's table, row for row: a scan
 * of the default table, or element-wise, running or `if` nodes over one?
 * A reduction of the rows, a constant, and anything unclassified is not.
 * Defined in exec.c; the set of an in / not-in under a where: (exec.c) and
 * a parted keyless aggregate of one (group.c) ask it. */
bool ray_op_rows_aligned(ray_graph_t* g, ray_op_t* op);
/* Does node `id` read the default table's rows, through filters, aliases
 * and materializations only?  Defined in opt.c; the correspondence
 * ray_expr_subset_invariant leaves to its caller. */
bool filter_input_default_domain(ray_graph_t* g, uint32_t id);

/* Does every node under `root_id` read only its own row or run over the
 * whole table (a running, moving or shift function, #916)?  Defined in
 * group.c; an aggregate, an order or distinct op, or anything else whose
 * value depends on which rows a where: keeps answers false. */
bool ray_group_expr_whole_table_ok(ray_graph_t* g, uint32_t root_id);
/* Does every node under `root_id` read only its own row?  Defined in
 * group.c (group_expr_src_syms). */
bool ray_group_expr_rowlocal_ok(ray_graph_t* g, uint32_t root_id);

/* Ordered concat-merge of two partial partition-streamed results (tables:
 * per-column concat; vectors: direct concat).  Returns an OWNED result.
 * Defined in exec.c; consumed by the streaming parted asof path in query.c. */
ray_t* ray_result_merge(ray_t* accum, ray_t* partial);
/* The same over parts[0..n) in order, each part copied once (exec.c). */
ray_t* ray_result_merge_n(ray_t* const* parts, int64_t n);

/* Slice-group fusion probe (exec.c): arm g's slice-group hint instead of
 * executing the WHERE filter when its predicate is exactly in/eq on the
 * single bare group-key column with a fresh CSR hash index.  See the
 * definition for the full contract. */
bool ray_slice_group_probe(ray_graph_t* g, ray_op_t* root, ray_t* by_col);

/* Early hint settle (group.c): fold an armed slice-group hint whose group
 * shape is kernel-ineligible into the equivalent g->selection, ahead of
 * OP_GROUP's sparse pre-compaction.  Returns an error to propagate or
 * NULL. */
ray_t* ray_group_slice_hint_settle(ray_graph_t* g, ray_op_t* op, ray_t* tbl,
                                   int64_t group_limit);

/* Dict-code count-distinct row_gid side-channel: exec_group stashes the
 * per-result-group dict codes so the count-distinct path can build row_gid
 * by remapping codes (cheap int) instead of re-hashing strings. */
typedef struct {
    int32_t*     result_codes;  /* [n_groups] dict code of each result group */
    int64_t      n_groups;
    int64_t      key_sym;
    const ray_t* tbl;
    int64_t      n_distinct;
    uint8_t      valid;
} ray_dict_cd_t;
ray_dict_cd_t ray_dict_cd_get(void);
void ray_dict_cd_clear(void);
/* Runtime teardown, before the heap goes: frees this thread's stash and
 * makes every other thread's stale (dropped, never freed: #865). */
void ray_dict_cd_runtime_gone(void);
/* Release what `require` kept (ops/builtins.c): its values and paths. */
void ray_require_runtime_end(void);

/* ── collection.c ── */
ray_t* distinct_vec_eager(ray_t* x);
ray_t* reverse_vec_eager(ray_t* x);
ray_t* lag_vec_eager(ray_t* x);
ray_t* lead_vec_eager(ray_t* x);
ray_t* deltas_vec_eager(ray_t* x);
ray_t* ratios_vec_eager(ray_t* x);
ray_t* fills_vec_eager(ray_t* x);
ray_t* running_vec_eager(ray_t* x, uint16_t opcode);
ray_t* differ_vec_eager(ray_t* x);
ray_t* moving_vec_eager(ray_t* x, uint16_t opcode, int64_t window);

/* ── sort.c ── */
ray_t* asc_vec_eager(ray_t* x);
ray_t* desc_vec_eager(ray_t* x);

/* Group HT types and helpers — shared with pivot (exec.c) */
#define GHT_NEED_SUM     0x01
#define GHT_NEED_MIN     0x02
#define GHT_NEED_MAX     0x04
#define GHT_NEED_SUMSQ   0x08
/* OP_PEARSON_CORR per-group accumulators: x-side piggybacks on SUM and
 * SUMSQ blocks; this flag enables the y-side blocks (Σy, Σy², Σxy). */
#define GHT_NEED_PEARSON 0x10
/* Exact integer AVG: an extra int64 block (off_sum_hi) carries the high
 * word of a 128-bit two's-complement sum next to each off_sum slot, so an
 * integer mean never divides a wrapped int64 (ray_i128_add / ray_i128_to_f64
 * in idxop.h).  Set whenever an OP_AVG agg has a non-float input; SUM keeps
 * reading off_sum alone (int64 wraparound is its contract). */
#define GHT_NEED_SUM128  0x20
/* The variance family, OP_VAR_K / OP_VAR_D included: one accumulator
 * (sums about a value k of the group, #1666). */
static inline bool agg_op_is_var(uint16_t op) {
    return op == OP_VAR || op == OP_VAR_POP || op == OP_STDDEV || op == OP_STDDEV_POP ||
           op == OP_VAR_K || op == OP_VAR_D;
}

/* k minus k rounded to double, exact (its magnitude is at most half an ulp
 * of k, below 2^10): OP_VAR_D's integer remainder. */
static inline double ray_var_k_rem(int64_t k) {
    double kf = (double)k;
    if (kf >= 9223372036854775808.0)          /* k rounded up to 2^63 */
        return (double)(int64_t)((uint64_t)k - (uint64_t)INT64_MAX) - 1.0;
    return (double)(int64_t)((uint64_t)k - (uint64_t)(int64_t)kf);
}

/* A variance-family result from its shifted state: n non-null values,
 * s1 = sum(x - k), s2 = sum((x - k)^2), k as an int64 (k_is_f false) or the
 * bits of a double.  *is_null is set for too few values. */
static inline double ray_var_final(uint16_t op, int64_t n, double s1, double s2,
                                   bool k_is_f, int64_t k_bits, bool* is_null) {
    bool sample = op == OP_VAR || op == OP_STDDEV;
    *is_null = sample ? n <= 1 : n <= 0;
    if (*is_null) return 0.0;
    double dn = (double)n;
    if (op == OP_VAR_K || op == OP_VAR_D) {
        double kd;
        if (k_is_f) memcpy(&kd, &k_bits, sizeof kd); else kd = (double)k_bits;
        if (op == OP_VAR_K) return kd;
        double dv = (k_is_f ? 0.0 : ray_var_k_rem(k_bits)) + s1 / dn;
        *is_null = !isfinite(dv);
        return dv;
    }
    /* An intermediate that overflowed (#1669: the sums are doubles) makes
     * the result null, never a number: only a finite rounding residue
     * below 0 is taken as 0. */
    double mean = s1 / dn;
    double vp = s2 / dn - mean * mean;   /* an overflowed mean^2 leaves -inf */
    if (!isfinite(s1) || !isfinite(s2) || !isfinite(vp)) { *is_null = true; return 0.0; }
    if (vp < 0) vp = 0;
    if (op == OP_VAR_POP) return vp;
    if (op == OP_VAR) return vp * dn / (dn - 1);
    if (op == OP_STDDEV_POP) return sqrt(vp);
    return sqrt(vp * dn / (dn - 1));
}

/* VAR/STDDEV about the group's first value (#1666): an int64 block
 * (off_var_k) holds each such slot's value, an integer or a double's bits,
 * and off_sum / off_sumsq then hold the sums of (x - k) and its square. */
#define GHT_NEED_VARK    0x40

/* ── ght_layout_t — inline-or-spill, fixed-size, by-value embeddable ──
 *
 * The per-agg and per-key metadata that used to live in fixed [8] arrays +
 * uint8 bitmasks now lives behind BASE POINTERS.  Widths ≤ GHT_INLINE (8)
 * point the bases at the in-struct inline arrays (same cache lines, same
 * memory locality as the old fixed [8] fields); wider layouts point them at
 * one owned heap spill block (spill_hdr).  Because a struct with pointers to
 * its own members does NOT survive a raw memcpy / by-value return, every
 * by-value materialisation MUST fix the bases: ght_compute_layout aims them
 * at the caller-provided out struct, and ght_layout_copy re-aims them at the
 * destination's own inline arrays (inline) or shares the source's spill
 * (spilled — the ORIGINAL owns/frees it, copies must not outlive it).
 *
 * The eight former per-agg / per-key bitmasks become per-element FLAG BYTES
 * (agg_flags[a] / key_flags[k]); agg_flags_any / any_wide_key / any_inline_str
 * are OR-summaries kept as scalar fast guards for the old `mask != 0` shape
 * tests. */
#define GHT_INLINE 8
/* agg_flags bits */
#define GHT_AF_F64      1u
#define GHT_AF_SYM      2u   /* lex compare for MIN/MAX (sym_lex_lt) */
#define GHT_AF_FIRST    4u
#define GHT_AF_LAST     8u
#define GHT_AF_PROD     16u
#define GHT_AF_BINARY   32u  /* two inputs (OP_PEARSON_CORR): packs (x,y) */
#define GHT_AF_HOLISTIC 64u  /* MEDIAN/QUANTILE/TOP/BOT/wide-mm: no accum slot */
#define GHT_AF_WIDE     128u /* subset of HOLISTIC: wide-element min/max/first/last */
/* agg_flags2 bits (agg_flags is full — 8 bits used) */
#define GHT_AF2_NULLABLE 1u  /* agg input column advertises HAS_NULLS: the row-layout
                              * accumulators skip F64 NaN / NULL_I* sentinels and track
                              * a per-slot non-null count (off_nn) for the divisor and
                              * all-null → typed-null finalization. */
#define GHT_AF2_TRUTHY   2u  /* OP_ALL/OP_ANY: off_sum stores truthy count */
#define GHT_AF2_Y_NULLABLE 4u /* binary agg whose y-side column advertises
                               * HAS_NULLS: the null-aware accumulators skip
                               * the whole (x,y) pair when y is null, matching
                               * the scalar reducer, the v2 engine and the DA
                               * path (pair-skip contract).  Entry packing
                               * canonicalizes int y nulls (NaN in F64-packed
                               * entries, NULL_I64 in int-packed ones). */
#define GHT_AF2_VAR      8u  /* VAR/STDDEV slot: accumulates about off_var_k */
#define GHT_AF2_COMOM   16u  /* cov/scov/pearson_corr slot (#1847): a pair whose
                              * co-moments accumulate about the pivot in
                              * off_var_k at slots s (x) and s+1 (y) */
#define GHT_AF2_X_I64   32u  /* a COMOM slot packed F64 (the other side is a
                              * float) whose x is a 64-bit integer column
                              * (ray_comom_im): its entry slot keeps the
                              * int64 (#1847) */
#define GHT_AF2_Y_I64   64u  /* the same for the y side */
#define GHT_AF2_COMOM_SQ 128u /* a COMOM slot that keeps the squares too, in
                               * off_sumsq and off_sumsq_y (pearson_corr,
                               * #1870) */
/* key_flags bits */
#define GHT_KEYF_WIDE       1u  /* key does not fit in 8 B (RAY_GUID / RAY_STR) */
#define GHT_KEYF_INLINE_STR 2u  /* key stores a 16 B ray_str_t descriptor inline */
typedef struct ght_layout_s {
    uint16_t entry_stride;
    uint16_t row_stride;
    uint16_t n_keys;           /* widened from uint8_t (unbounded-ready) */
    uint16_t n_aggs;
    uint16_t n_agg_vals;
    uint8_t  need_flags;
    uint16_t off_sum;
    uint16_t off_min;
    uint16_t off_max;
    uint16_t off_sumsq;
    /* Per-slot source-row bounds for FIRST/LAST under work-stealing
     * dispatch (see ght_compute_layout).  Allocated only when any agg
     * is OP_FIRST or OP_LAST; otherwise both stay 0.  Each block is
     * n_agg_vals * 8 bytes of int64 (initialized in init_accum_from_entry
     * to the source row index of the entry that opened the group, then
     * monotonically updated by accum_from_entry).  The matching entry
     * tail slot at offset (entry_stride - 8) carries the source-row
     * index of the row the entry was built from. */
    uint16_t off_first_row;
    uint16_t off_last_row;
    /* OP_PEARSON_CORR y-side accumulators.  Allocated when
     * GHT_NEED_PEARSON is set; for an OP_PEARSON_CORR agg at slot s the
     * x-side accumulators live at off_sum[s] (Σx) and off_sumsq[s] (Σx²),
     * the y-side at these three offsets at the same slot index. */
    uint16_t off_sum_y;
    uint16_t off_sumsq_y;
    uint16_t off_sumxy;
    /* High words of the 128-bit integer sums (GHT_NEED_SUM128); 0 when the
     * layout carries none. */
    uint16_t off_sum_hi;
    /* The value each VAR/STDDEV slot centres on (GHT_NEED_VARK); 0 when the
     * layout carries none. */
    uint16_t off_var_k;
    /* Earliest contributing source row for this group.  Every packed entry
     * carries its source row in the tail slot; partition merges retain the
     * minimum so output order is independent of radix partition count. */
    uint16_t off_group_first;
    /* Per-slot non-null count block (n_agg_vals int64 slots), allocated only
     * when any_agg_null (any agg input column HAS_NULLS).  Zero otherwise —
     * finalize then divides by the group row count exactly as before, so
     * every null-free shape is byte-identical.  When present, AVG/VAR/STDDEV
     * use nn[s] as the divisor and MIN/MAX/PROD/FIRST/LAST/AVG/VAR/STDDEV
     * emit a typed null for nn[s]==0 (all-null group), matching the DA path. */
    uint16_t off_nn;
    uint16_t key_region;       /* total key region bytes = key_off[n_keys] + null_words*8 */
    /* Number of int64 null-mask words carried after the keys: ceil(n_keys/64)
     * (floored at 1 so the n_keys==0 fallback keeps a null slot).  Key null
     * bit k lives at word (k>>6), bit (k&63); word w is at key_off[n_keys]+w*8.
     * ≤64 keys use exactly one word — byte-identical to the legacy single-int64
     * null slot, so every reachable (≤8-key) shape is unchanged. */
    uint16_t null_words;
    uint8_t  agg_flags_any;    /* OR of all agg_flags[a] — scalar shape guard */
    uint8_t  any_wide_key;     /* replaces wide_key_mask != 0 */
    uint8_t  any_inline_str;   /* replaces key_inline_str != 0 */
    /* Set when the whole key tuple is plain fixed-width integer lanes: no
     * wide/inline-STR key and no floating-point key.  Such a key region is
     * exactly (n_keys + null_words) 8-byte lanes whose STORED BITS are the
     * identity, so hash and compare may treat it as one packed value.  F64
     * keys are excluded: read_col_i64 (which the packed stagers use) does not
     * decode F64 at all, and keeping them out also keeps the packed lanes free
     * of the -0.0 canonicalisation the F64 builders apply (#407,
     * group_key_f64_bits).  Pinned by group_extra/ght_packed_key_excludes_f64. */
    uint8_t  packed_key;
    uint8_t  any_agg_null;     /* OR of GHT_AF2_NULLABLE over aggs — hoisted hot-loop gate */
    /* The row accumulator for an existing group (group.c ght_accum_fns):
     * 0 plain, 1 plain with VAR / STDDEV about each slot's first value
     * (#1666), 2 null-aware, 3 null-aware with VAR / STDDEV.  Chosen once by
     * ght_compute_layout, so the per-entry call carries no test; a byte in
     * the padding, so the layout keeps its size. */
    uint8_t  accum_kind;
    /* ── base pointers: aim at the *_in inline arrays (≤8) or the spill block ── */
    int8_t*  agg_val_slot;     /* [n_aggs] accum slot per agg, -1 = none */
    uint8_t* agg_flags;        /* [n_aggs] GHT_AF_* per agg */
    /* Per-agg SYM resolution domain (sym-domain Phase 2): the domain of
     * agg_vecs[a] when it is a SYM column, NULL otherwise.  Borrowed —
     * the agg input vec outlives every layout use.  accum_from_entry's
     * lex MIN/MAX resolves cell ids through it (cell ids are positions
     * in the COLUMN's domain, not the global intern table). */
    struct ray_sym_domain_s** agg_dom;   /* [n_aggs] */
    /* Per-agg null metadata (populated only when any_agg_null).  agg_flags2[a]
     * bit GHT_AF2_NULLABLE marks a HAS_NULLS agg input; agg_null_sentinel[a]
     * is the NULL_I* sentinel for its integer/temporal type (0 for F64, which
     * detects null via NaN, and for non-nullable aggs).  Same inline-or-spill
     * base-pointer discipline as agg_flags/agg_val_slot. */
    uint8_t*  agg_flags2;      /* [n_aggs] GHT_AF2_* per agg */
    int64_t*  agg_null_sentinel; /* [n_aggs] integer null sentinel per agg */
    /* Byte offset of each key within the entry/HT-row key region (relative to
     * the start of the key region, i.e. entry+8 / row+8).  key_off[n_keys] is
     * the offset of null-mask word 0 (null_words words follow contiguously).
     * Most keys are 8 B (key_off[k]==k*8); a RAY_STR key
     * stores its ray_str_t descriptor INLINE (16 B) so probe/rehash compare it
     * cache-locally instead of chasing key_data[k]+row*16 in the source column. */
    uint16_t* key_off;         /* [n_keys + 1] */
    uint8_t*  key_flags;       /* [n_keys] GHT_KEYF_* per key */
    uint8_t*  wide_key_esz;    /* [n_keys] per-element byte size of source col */
    /* Per wide key, the source element type so resolution can branch:
     * RAY_GUID → fixed wide_key_esz bytes; RAY_STR → ray_str_t descriptor
     * (16 B) resolved via the string pool (key_pool[k]) with SSO-aware
     * hash/eq (inline ≤12 B keys need no pool deref). */
    int8_t*   wide_key_type;   /* [n_keys] */
    /* ── inline storage (used when n_keys ≤ 8 AND n_aggs ≤ 8) ── */
    int8_t    agg_val_slot_in[GHT_INLINE];
    uint8_t   agg_flags_in[GHT_INLINE];
    uint8_t   agg_flags2_in[GHT_INLINE];
    int64_t   agg_null_sentinel_in[GHT_INLINE];
    struct ray_sym_domain_s* agg_dom_in[GHT_INLINE];
    uint16_t  key_off_in[GHT_INLINE + 2];
    uint8_t   key_flags_in[GHT_INLINE];
    uint8_t   wide_key_esz_in[GHT_INLINE];
    int8_t    wide_key_type_in[GHT_INLINE];
    /* Owned heap spill block for wider layouts; NULL when inline OR when
     * this instance is a borrower (a copy of a spilled layout — its bases
     * point into the ORIGINAL owner's spill block, but spill_hdr stays NULL
     * so ght_layout_free is a no-op on it).  Because a borrower's own
     * spill_hdr reads NULL exactly like true-inline storage, ght_layout_copy
     * cannot dispatch on spill_hdr == NULL — it must test STORAGE identity
     * (agg_val_slot == agg_val_slot_in) instead; see ght_layout_copy.  That
     * test is depth-invariant: master -> borrower -> borrower -> ... all
     * correctly re-borrow the one shared block, however many copies deep.
     * Freed by ght_layout_free (the owning master only).  Lifetime rule:
     * the owning master must outlive every borrower transitively copied
     * from it — all borrowers, at any depth, must be done with before the
     * master frees the spill. */
    ray_t*    spill_hdr;
} ght_layout_t;

typedef struct {
    uint32_t*    slots;
    uint32_t     ht_cap;
    char*        rows;
    uint32_t     grp_count;
    uint32_t     grp_cap;
    ght_layout_t layout;
    /* Wide-key source-column resolution (non-NULL slots only when
     * layout.any_wide_key != 0).  key_data[k] = raw data pointer into the
     * original key column (slice-unaware) for group_probe_entry /
     * group_ht_rehash to resolve row-indexed wide keys; key_pool[k] = its
     * str-pool base for SSO-aware STR resolve.  BASE POINTERS (unbounded-
     * slots cut 4): aimed at the in-struct inline [8] arrays when n_keys ≤ 8
     * (byte-identical to the legacy fixed layout), or at one owned heap spill
     * (key_wide_hdr) carved by group_ht_init_sized when n_keys > 8.  Because
     * group_ht_t is only ever memset-then-init'd in place (never memcpy'd by
     * value), self-referential inline bases are safe.  Freed with the HT. */
    void**       key_data;
    const void** key_pool;
    void*        key_data_in[8];
    const void*  key_pool_in[8];
    ray_t*       key_wide_hdr;   /* owned spill for the >8-key key_data+key_pool block */
    ray_t*        _h_slots;
    ray_t*        _h_rows;
    uint8_t       oom;        /* set by group_probe_entry on grow failure */
    /* Optional growth target in SLOTS (0 = plain doubling).  Consumed ONLY by
     * group_ht_rehash — never by group_ht_grow, which keeps the row array,
     * where nearly all the bytes live, at O(groups).
     *
     * What the trigger actually proves: a rehash means the table just crossed
     * ht_cap/2 groups.  That is a lower bound on its cardinality, NOT evidence
     * that it will keep growing — so the caller's target (derived from how
     * many rows the table can still receive) is applied at most ONE extra
     * doubling per rehash rather than in full.  A table that stalls right
     * after a jump therefore over-allocates its slot array by 2x and nothing
     * else, while a genuinely near-unique table still reaches its final size
     * in far fewer rungs — and every rung skipped is one whole re-hash and
     * re-insert of every live group avoided.
     *
     * Idempotent (the jump is a max()), so once ht_cap reaches grow_cap the
     * field stops having any effect.  Placed here to land in the existing tail
     * padding — group_ht_t's size is unchanged. */
    uint32_t      grow_cap;
} group_ht_t;

/* Row-level accessors for group HT rows */
#define HT_SALT(h)  ((uint8_t)((h) >> 56))
#define HT_EMPTY    UINT32_MAX
#define HT_PACK(salt, gid)  (((uint32_t)(uint8_t)(salt) << 24) | ((gid) & 0xFFFFFF))
#define HT_GID(s)   ((s) & 0xFFFFFF)
#define HT_SALT_V(s) ((uint8_t)((s) >> 24))

#define ROW_RD_F64(row, off, slot) (((const double*)((const void*)((row) + (off))))[(slot)])
#define ROW_RD_I64(row, off, slot) (((const int64_t*)((const void*)((row) + (off))))[(slot)])
#define ROW_WR_F64(row, off, slot) (((double*)((void*)((row) + (off))))[(slot)])
#define ROW_WR_I64(row, off, slot) (((int64_t*)((void*)((row) + (off))))[(slot)])

/* Fill *out with the row/entry layout.  Returns false on unrecoverable
 * failure (key stride budget overflow, or spill-block OOM for wide layouts);
 * on false *out carries no owned spill.  On success *out owns its spill_hdr
 * (NULL when inline) and every base pointer aims at *out's own storage. */
/* Per-type integer null sentinel for an aggregation column.  Returns 0 for
 * the other types.  For SYM that is the null itself (cell id 0, the empty
 * symbol), and so it is for a strlen fusion over STR/SYM (length 0, the
 * empty string): the row-layout accumulators skip those zeros.  BOOL/U8 are
 * non-nullable and F64 nulls are NaN, so 0 is never consulted for them.
 * Shared by the group row-layout accumulators/finalizers and the pivot
 * finalizer. */
static inline int64_t agg_int_null_sentinel_for(int8_t t) {
    switch (t) {
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:            return NULL_I64;
        case RAY_I32: case RAY_DATE: case RAY_TIME:  return (int64_t)NULL_I32;
        case RAY_I16:                                return (int64_t)NULL_I16;
        default:                                     return 0;
    }
}

bool ght_compute_layout(ght_layout_t* out, uint32_t n_keys, uint32_t n_aggs,
                        ray_t** agg_vecs, ray_t** agg_vecs2,
                        uint8_t need_flags,
                        const uint16_t* agg_ops,
                        const int8_t* key_types,
                        ray_t* const* key_vecs);
/* By-value copy that fixes the base pointers.  Dispatches on STORAGE, not
 * ownership (src->spill_hdr == NULL is true both for genuine inline layouts
 * AND for borrowers, so it cannot be the test): when src->agg_val_slot ==
 * src->agg_val_slot_in, src's bases are self-referential inline storage and
 * dst's bases are re-aimed at dst's OWN inline arrays (self-contained).
 * Otherwise dst BORROWS the shared spill block that src's bases already
 * point into (dst->spill_hdr = NULL, so ght_layout_free(dst) is a no-op).
 * This makes the copy depth-invariant: master -> borrower -> borrower -> ...
 * all correctly borrow the one spill block regardless of copy depth.
 * Lifetime rule: the owning master MUST outlive every borrower copied from
 * it, transitively — all borrowers at any depth must be done with / freed
 * before the master frees the spill. */
void ght_layout_copy(ght_layout_t* dst, const ght_layout_t* src);
/* NULL-safe; frees the owned spill block (no-op when inline / already freed). */
void ght_layout_free(ght_layout_t* ly);
bool group_ht_init(group_ht_t* ht, uint32_t cap, const ght_layout_t* ly);
void group_ht_free(group_ht_t* ht);
typedef struct {
    int enabled;
    uint8_t agg_index;
    int64_t min_count_exclusive;
    int64_t top_count_take;
    /* Agg op of the filtered agg.  When 0 (the default for the
     * historical COUNT-only filter), consumers MUST treat it as
     * OP_COUNT.  When non-zero, must equal ext->agg_ops[agg_index].
     * Supported here: OP_COUNT, OP_SUM, OP_MIN, OP_MAX.  AVG and
     * higher-order aggs (STDDEV/VAR/PEARSON/MEDIAN) are excluded
     * because their ordering doesn't reduce to a single int64 read
     * from the row slot — they fall through to the full sort + take. */
    uint16_t agg_op;
    /* Direction: 1 = top-N largest (desc), 0 = top-N smallest (asc).
     * For COUNT/SUM/MAX the natural ordering is largest-first; for
     * MIN it's smallest-first.  Both directions are supported per
     * agg kind so `desc: min_value take: N` (the N groups with the
     * largest min) is also expressible.
     *
     * CONTRACT (#408): every arming site MUST set this explicitly.
     * A zero default is NOT coerced to largest-first for COUNT any
     * more — consumers take .desc at face value, and the desc-only
     * keep-min trims are gated off entirely when it is 0. */
    uint8_t  desc;
    /* Evaluation depth (__VM->eval_depth) of the select whose group node
     * this filter targets.  The filter is thread-local and stays armed while
     * an arming select evaluates its `from:` (the "having" shape arms it for
     * the DIRECT child select), so grouped selects nested deeper would see
     * it too; consumers read it through ray_group_emit_filter_active(),
     * which returns it only at this depth. */
    int32_t  target_depth;
} ray_group_emit_filter_t;
ray_group_emit_filter_t ray_group_emit_filter_get(void);
/* The armed filter when the calling thread's eval depth is its target
 * depth (or no VM is bound); a disabled filter otherwise. */
ray_group_emit_filter_t ray_group_emit_filter_active(void);
void ray_group_emit_filter_set(ray_group_emit_filter_t filter);
/* A grouped select that sorts its groups (asc:/desc:) arms this for its own
 * group node: the sort is stable and the group whose first source row comes
 * first wins a tie, so its input must come in first-seen order on every route
 * (#1664).  The dense slot routes emit slot (key value) order otherwise.  The
 * depth is the select's eval depth; -1 disarms.  Returns the previous depth. */
int32_t ray_group_first_seen_set(int32_t depth);
/* Whether the calling thread's eval depth is the armed depth. */
bool ray_group_first_seen_active(void);
/* Armed at a select's eval depth when a key's values are in no first-seen
 * order (a SYM column's codes standing for a STR key): its group node takes
 * no dense slot route, whose groups come in slot order.  -1 disarms;
 * returns the previous depth. */
int32_t ray_group_slot_order_off_set(int32_t depth);
bool ray_group_slot_order_off_active(void);
/* Hash-aggregate rows [start, end) into ht.
 *
 * When match_idx is non-NULL, the loop iterates `i` in [start, end)
 * and reads `row = match_idx[i]` — start/end index the selection
 * space (number of passing rows), not the source column length.
 * When match_idx is NULL, `row = i` — iterating directly over source
 * column rows (no selection). */
/* agg_vecs2 is the optional y-side input column per agg (NULL when no
 * binary aggs).  Pass 1 packs (x, y) consecutively for binary aggs. */
void group_rows_range(group_ht_t* ht, void** key_data, int8_t* key_types,
                      uint8_t* key_attrs, ray_t** key_vecs, ray_t** agg_vecs,
                      ray_t** agg_vecs2,
                      uint8_t* agg_strlen,
                      ray_t* rowsel,
                      int64_t start, int64_t end,
                      const int64_t* match_idx);

/* ══════════════════════════════════════════
 * Pivot ingest — shared parallel hash-aggregate path.
 *
 * Runs the same radix pipeline exec_group uses (phases 1+2), leaving
 * the result in a set of per-partition HTs with prefix offsets. Phase
 * 3 is left to the caller so pivot can restructure the output. For
 * small inputs or when no thread pool is available, falls back to a
 * single sequential HT transparently — the caller iterates
 * part_hts[0..n_parts) the same way either way.
 * ══════════════════════════════════════════ */

typedef struct {
    group_ht_t* part_hts;       /* n_parts entries */
    uint32_t*   part_offsets;   /* n_parts+1 entries (prefix sums of grp_counts) */
    uint32_t    n_parts;        /* 1 sequential; execution-derived when parallel */
    uint32_t    total_grps;
    uint16_t    row_stride;

    /* Internal cleanup state — do not touch from callers. */
    ray_t*      _part_hts_hdr;
    ray_t*      _offsets_hdr;
    void*       _radix_bufs;    /* radix_buf_t* — allocated only on parallel path */
    ray_t*      _radix_bufs_hdr;
    size_t      _n_bufs;
} pivot_ingest_t;

/* Run parallel (or sequential-fallback) hash aggregation for pivot.
 * Returns true on success, false on unrecoverable OOM. On true the
 * caller must eventually call pivot_ingest_free(). Cancellation is
 * propagated via ray_interrupted() — callers should check that too. */
bool pivot_ingest_run(pivot_ingest_t* out,
                      const ght_layout_t* ly,
                      void** key_data, int8_t* key_types, uint8_t* key_attrs,
                      ray_t** key_vecs, ray_t** agg_vecs,
                      int64_t n_scan);

void pivot_ingest_free(pivot_ingest_t* out);

/* ── window.c ── */
ray_t* exec_window(ray_graph_t* g, ray_op_t* op, ray_t* tbl);

/* ── graph_exec.c ── */
ray_t* exec_expand(ray_graph_t* g, ray_op_t* op, ray_t* src_vec);
ray_t* exec_var_expand(ray_graph_t* g, ray_op_t* op, ray_t* start_vec);
ray_t* exec_shortest_path(ray_graph_t* g, ray_op_t* op,
                          ray_t* src_val, ray_t* dst_val);
ray_t* exec_pagerank(ray_graph_t* g, ray_op_t* op);
ray_t* exec_connected_comp(ray_graph_t* g, ray_op_t* op);
ray_t* exec_dijkstra(ray_graph_t* g, ray_op_t* op,
                     ray_t* src_val, ray_t* dst_val);
ray_t* exec_wco_join(ray_graph_t* g, ray_op_t* op);
ray_t* exec_louvain(ray_graph_t* g, ray_op_t* op);
ray_t* exec_degree_cent(ray_graph_t* g, ray_op_t* op);
ray_t* exec_topsort(ray_graph_t* g, ray_op_t* op);
ray_t* exec_cluster_coeff(ray_graph_t* g, ray_op_t* op);
ray_t* exec_betweenness(ray_graph_t* g, ray_op_t* op);
ray_t* exec_closeness(ray_graph_t* g, ray_op_t* op);
ray_t* exec_mst(ray_graph_t* g, ray_op_t* op);
ray_t* exec_random_walk(ray_graph_t* g, ray_op_t* op, ray_t* src_val);
ray_t* exec_dfs(ray_graph_t* g, ray_op_t* op, ray_t* src_val);
ray_t* exec_astar(ray_graph_t* g, ray_op_t* op,
                  ray_t* src_val, ray_t* dst_val);
ray_t* exec_k_shortest(ray_graph_t* g, ray_op_t* op,
                       ray_t* src_val, ray_t* dst_val);
#ifdef DEBUG
/* Test seam (traverse.c): the work k-shortest did on this thread since the
 * test cleared it, by kind, and per kind the count that raises a cancel when
 * the work reaches it (0: none).  Unlike ray_test_cancel_at_poll it does not
 * need a poll there: it shows how much is still done after the cancel. */
enum {
    RAY_KSHORT_SEARCHES,   /* Dijkstra searches started */
    RAY_KSHORT_POPS,       /* heap pops */
    RAY_KSHORT_EDGES,      /* edges, counted as a run of them starts */
    RAY_KSHORT_SETUP,      /* array and mask elements reset and weights
                            * checked, likewise */
    RAY_KSHORT_POOL,       /* found and pending paths scanned for a
                            * duplicate or the cheapest or dearest, and
                            * their nodes compared */
    RAY_KSHORT_PREFIX,     /* found paths scanned for the root path of a
                            * spur, and their nodes compared */
    RAY_KSHORT_NWORK
};
extern _Thread_local int64_t ray_kshort_work_for_test[RAY_KSHORT_NWORK];
/* kshort_same_paid (traverse.c), counted as RAY_KSHORT_POOL: 1 when the
 * paths a and b visit the same len nodes, 0 when not, -1 when cancelled.
 * *budget is the work left before the next cancel poll. */
int ray_kshort_same_for_test(const int64_t* fwd_tgt, const int64_t* a, const int64_t* b,
                             int64_t len, int64_t* budget);
extern _Thread_local int64_t ray_kshort_cancel_at_for_test[RAY_KSHORT_NWORK];
#endif

/* ── pivot_exec.c ── */
ray_t* exec_if(ray_graph_t* g, ray_op_t* op);
bool   ray_if_text_mix(ray_graph_t* g, ray_op_t* op);

/* Is a descriptor view worth rebuilding over its own bytes (string.c)? */
bool ray_str_view_should_compact(uint64_t pooled_bytes, int64_t pool_len);

/* A yes/no walk over a plan that stops 64 levels down and visits a node the
 * plan shares once.  `room` holds, per node walked to its end without a
 * stop, 1 + the levels below it: met again further down it needs no second
 * walk, only the same look at the depth.  It is made once the walk has made
 * RAY_DAG_WALK_PLAIN visits, so a small plan allocates nothing; when it
 * cannot be made the walk goes on as a plain one. */
#define RAY_DAG_WALK_DEPTH 64
#define RAY_DAG_WALK_PLAIN 64
typedef struct {
    uint8_t* room;
    ray_t*   hdr;
    uint32_t n;
    uint32_t visits;
} ray_dag_walk_t;

static inline uint8_t* ray_dag_walk_room(ray_dag_walk_t* w, const ray_graph_t* g) {
    if (w->visits <= RAY_DAG_WALK_PLAIN && ++w->visits > RAY_DAG_WALK_PLAIN) {
        w->room = (uint8_t*)scratch_calloc(&w->hdr, g->node_count);
        w->n = w->room ? g->node_count : 0;
    }
    return w->room;
}

/* Shared-node memo around a sub-evaluation over a swapped g->table
 * (exec.c): push sets the outer memo aside and arms one for the current
 * table and sub-root; pop tears it down and restores the outer one. */
typedef struct {
    ray_t**   vals;
    uint32_t* uses;
    uint32_t  n;
    ray_t*    hdr;
    ray_t*    table;
    /* its values kept with rows made from a stand-in, the stand-ins
     * added before the sub-evaluation (#2268) */
    struct ray_if_taint_s* taint;
    ray_t*    taint_hdr;
    uint32_t  nrec;
    /* the values over no rows and the rows raised over (#2373), of the
     * outer table's rows */
    ray_t**   none_vals;
    ray_t**   none_over;
    const char** none_code;
    char**    none_msg;
    bool      try_outer;
} ray_exec_memo_save_t;
void ray_exec_memo_push(ray_graph_t* g, ray_op_t* root, ray_exec_memo_save_t* save);
void ray_exec_memo_pop(ray_graph_t* g, const ray_exec_memo_save_t* save);
/* After a push for an `if` arm over rows ids[0..count) of the outer table's
 * `nrows` rows of `ids_table` (the table before the arm's sub-table was
 * swapped in; a memo armed over another table seeds nothing): the arm's
 * memo takes, for every node it reads that the set-aside
 * outer memo holds a fixed-width value for, that value's rows at `ids` (the
 * value itself when count == nrows), so the arm reads shared nodes instead
 * of computing them again over its rows. */
void ray_exec_memo_seed(ray_graph_t* g, const ray_exec_memo_save_t* outer, ray_op_t* branch,
                        ray_t* ids_table, const int64_t* ids, int64_t count, int64_t nrows);
ray_t* exec_pivot(ray_graph_t* g, ray_op_t* op, ray_t* tbl);
ray_t* pivot_flatten_parted(ray_t* tbl);
/* A flattened copy of a table with a parted / mapcommon column (a ragged
 * partition's missing rows as typed nulls), the others carried as they are;
 * NULL when every column is already dense.  Owned table or RAY_ERR. */
ray_t* exec_flatten_parted_table(ray_t* tbl);
ray_t* pivot_col_names(ray_t* pcol, int64_t* rows, int64_t n, ray_t* tbl);

/* ── embedding.c / rerank.c ── */
/* How the cosine of a row of one width is to be taken against the query:
 * EMB_Q_IN, by the kernels against cd / cf, the query scaled by a power of
 * two when its own sum of squares is out of range in that width; KEEP, the
 * kernel's answer stands for every row, as for a query of zeros (at 1 from
 * all), a missing coordinate or one past the width, which no scaling helps. */
enum { EMB_Q_IN, EMB_Q_KEEP };

/* A query, laid out once for whatever width a row turns out to have;
 * emb_query_init fills every field. */
typedef struct emb_query {
    double* d;      /* dim doubles; owns the block the floats are in too */
    float*  f;      /* the same as floats */
    double  norm;
    double* cd;     /* the query a cosine sees in doubles: d, or d scaled into range */
    float*  cf;     /* and in floats: f, or f scaled into range */
    void*   cbuf;   /* the block of a scaled cd / cf, NULL when neither is */
    double  cnorm64, cnorm32; /* the norms of cd and cf */
    double  big64, big32; /* near the largest of d, of f: emb_cos_redo scales by its power of two */
    uint8_t cos64, cos32; /* EMB_Q_* for rows of doubles (and integers), of floats */
    int32_t dim;
} emb_query_t;

bool emb_query_init(emb_query_t* q, ray_t* v, int32_t dim);
void emb_query_drop(emb_query_t* q);
int64_t ray_emb_knn_scan_prepared(ray_t* col, const int64_t* part_rows, int64_t n_parts,
                                  const int64_t* only, int64_t n, const emb_query_t* q,
                                  ray_hnsw_metric_t metric, int64_t k, int64_t* ids, double* dists, int64_t* bad_row);
/* The graph borrows the prepared query through execution. */
ray_op_t* ray_knn_rerank_prepared(ray_graph_t* g, ray_op_t* src, int64_t col_sym,
                                  const emb_query_t* query, int64_t k, ray_hnsw_metric_t metric);
ray_t* exec_ann_rerank(ray_graph_t* g, ray_op_t* op, ray_t* src);
ray_t* exec_knn_rerank(ray_graph_t* g, ray_op_t* op, ray_t* src);
/* The rows idx[0, n) of `tbl`, ascending, as a flat table (ops/filter.c). */
ray_t* ray_table_gather_rows(ray_t* tbl, const int64_t* idx, int64_t n);

/* ── temporal_exec.c ── */
ray_t* exec_extract(ray_graph_t* g, ray_op_t* op);
ray_t* exec_date_trunc(ray_graph_t* g, ray_op_t* op);
ray_t* exec_tz_shift(ray_graph_t* g, ray_op_t* op);

/* ── string_exec.c ── */
ray_t* exec_like(ray_graph_t* g, ray_op_t* op);
/* Shared LIKE kernel over a STR/SYM column (see string.c); selection may be NULL. */
ray_t* ray_like_vec(ray_t* input, ray_t* pat_v, ray_t* selection);
/* A filter's predicate `op`, (like col pat) or (not (like col pat)) over
 * a SYM column of g->table, as the selection refining `sel` (NULL: every
 * row): NULL + !*all_pass for any other predicate (the BOOL path runs). */
ray_t* exec_like_selection(ray_graph_t* g, ray_op_t* op, ray_t* sel, bool* all_pass);
/* LIKE / ILIKE with a STR column as the pattern: row i against pattern i (#1615). */
ray_t* ray_like_rows(ray_t* x, ray_t* pat, bool ci);
/* Test hook: segments of a generation-2 STR column a like read by vector
 * (#1645), since process start. */
uint64_t ray_like_test_by_vector(void);
bool   ray_like_pat_rows(ray_t* pat);
ray_t* exec_ilike(ray_graph_t* g, ray_op_t* op);
ray_t* exec_string_unary(ray_graph_t* g, ray_op_t* op);
ray_t* exec_strlen(ray_graph_t* g, ray_op_t* op);
void ray_sym_strlen_into(ray_t* input, ray_t* result);   /* string.c */
/* The same into dst[0, input->len): whether a cell was null. */
bool ray_sym_strlen_to(ray_t* input, int64_t* dst);   /* string.c */
ray_t* exec_substr(ray_graph_t* g, ray_op_t* op);
ray_t* exec_replace(ray_graph_t* g, ray_op_t* op);
ray_t* exec_concat(ray_graph_t* g, ray_op_t* op);
ray_t* exec_str_find(ray_graph_t* g, ray_op_t* op);

/* ── exec.c ── */
/* Save one filter's selection before compaction or reranking consumes it.
 * The caller owns the returned reference. NULL means no selection. */
struct ray_filter_capture {
    ray_op_t* filter;
    ray_t* selection;
};
ray_t* materialize_mapcommon(ray_t* mc);
ray_t* materialize_mapcommon_head(ray_t* mc, int64_t n);
ray_t* materialize_mapcommon_filter(ray_t* mc, ray_t* pred, int64_t pass_count);
ray_t* materialize_mapcommon_gather(ray_t* mc, const int64_t* idx, int64_t n);
ray_t* broadcast_scalar(ray_t* atom, int64_t nrows);
ray_t* exec_node(ray_graph_t* g, ray_op_t* op);

/* ══════════════════════════════════════════
 * Parallel null-sentinel helpers (group/window)
 * ══════════════════════════════════════════ */

/* Write the type-correct NULL_* sentinel into a worker-owned payload slot.
 * Workers must own disjoint slots and leave the shared header unchanged:
 * even an atomic attrs OR races with ray_data()'s ordinary SLICE-bit read.
 * The producer derives HAS_NULLS with par_finalize_nulls after workers join,
 * before exposing the result to metadata consumers.
 *
 * BOOL/U8 are non-nullable (rejected at the producer surface).  SYM/STR/GUID
 * don't appear in parallel aggregation/window output columns and are no-ops
 * here.  Returns whether a sentinel was written, so a producer that tracks
 * the nulls it emits never counts one it could not write. */
static inline bool par_set_null(ray_t* vec, int64_t idx) {
    void* p = ray_data(vec);
    switch (vec->type) {
        case RAY_F64:                          ((double*)p)[idx] = NULL_F64; break;
        case RAY_F32:                          ((float*)p)[idx]  = NULL_F32; break;
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:      ((int64_t*)p)[idx] = NULL_I64; break;
        case RAY_I32: case RAY_DATE: case RAY_TIME: ((int32_t*)p)[idx] = NULL_I32; break;
        case RAY_I16:                          ((int16_t*)p)[idx] = NULL_I16; break;
        default: return false;
    }
    return true;
}

/* After workers join, derive RAY_ATTR_HAS_NULLS from type-correct NULL_*
 * sentinels before publishing the output. This serial pass is not a repair
 * for racing header accesses: workers must not write attrs in the first
 * place. No-op for non-sentinel types. */
static inline void par_finalize_nulls(ray_t* vec) {
    int64_t n = vec->len;
    const void* p = ray_data(vec);
    switch (vec->type) {
        case RAY_F64: {
            const double* d = (const double*)p;
            for (int64_t i = 0; i < n; i++)
                if (d[i] != d[i]) { vec->attrs |= RAY_ATTR_HAS_NULLS; return; }
            return;
        }
        case RAY_F32: {
            const float* d = (const float*)p;
            for (int64_t i = 0; i < n; i++)
                if (d[i] != d[i]) { vec->attrs |= RAY_ATTR_HAS_NULLS; return; }
            return;
        }
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP: {
            const int64_t* d = (const int64_t*)p;
            for (int64_t i = 0; i < n; i++)
                if (d[i] == NULL_I64) { vec->attrs |= RAY_ATTR_HAS_NULLS; return; }
            return;
        }
        case RAY_I32: case RAY_DATE: case RAY_TIME: {
            const int32_t* d = (const int32_t*)p;
            for (int64_t i = 0; i < n; i++)
                if (d[i] == NULL_I32) { vec->attrs |= RAY_ATTR_HAS_NULLS; return; }
            return;
        }
        case RAY_I16: {
            const int16_t* d = (const int16_t*)p;
            for (int64_t i = 0; i < n; i++)
                if (d[i] == NULL_I16) { vec->attrs |= RAY_ATTR_HAS_NULLS; return; }
            return;
        }
        default: return;
    }
}

/* ══════════════════════════════════════════
 * Single-null float model
 * ══════════════════════════════════════════
 * The F64 value domain is {finite} ∪ {0Nf}.  Any non-finite F64 result —
 * NaN OR ±Inf — canonicalizes to NULL_F64 (= __builtin_nan("")) at the
 * produce site; Inf is NOT a value.  Null detection is `x != x`.  Apply
 * ray_f64_fin() to every F64-RESULT produce site (kernels, finalizers,
 * computed-store sites) so a column never holds a non-finite-non-0Nf value.
 *
 * Written compare+select (no early-out branch) so vector loops stay
 * auto-vectorizable.  For DIV/MOD keep the explicit `divisor==0 → NULL_F64`
 * guard at the call site (mirrors the int kernels, avoids the FPU NaN slow
 * path) and wrap only the value-producing branch. */
static inline double ray_f64_fin(double r) {
    /* finite ⟺ |r| <= DBL_MAX: this comparison is FALSE for ±Inf (|Inf| >
     * DBL_MAX) AND for NaN (every NaN compare is false), so it selects exactly
     * the finite values and maps every non-finite to NULL_F64.  Use this fabs +
     * compare + select, NOT __builtin_isfinite — the latter lowers to a scalar
     * fpclassify-style sequence that breaks auto-vectorization and regressed
     * the hot float kernels ~50% (measured).  fabs is a bitwise-AND mask and
     * the ternary becomes a vector blend, keeping the kernel loops vectorized
     * (measured: within noise of baseline). */
    return (__builtin_fabs(r) <= DBL_MAX) ? r : NULL_F64;
}

/* Post-pass for fused/fallback F64 kernels that may have canonicalized a
 * non-finite result to NULL_F64 (NaN) in-buffer: scan [off,off+len) and set
 * RAY_ATTR_HAS_NULLS if any lane is a NaN sentinel.  Mirrors
 * mark_i64_overflow_as_null (which relies on the sentinel already being in
 * the payload — here NULL_F64 is too, so we only flip the attr).  Single
 * pass, memory-bound, branchless inner test; caller invokes single-threaded
 * after pool dispatch joins. */
static inline void mark_f64_nonfinite_as_null(ray_t* result, int64_t off, int64_t len) {
    const double* d = (const double*)ray_data(result) + off;
    for (int64_t i = 0; i < len; i++) {
        if (RAY_UNLIKELY(d[i] != d[i])) { result->attrs |= RAY_ATTR_HAS_NULLS; return; }
    }
}

/* Canonicalise IEEE 754 -0.0 → +0.0 via bit-level check.
 * Immune to -fno-signed-zeros (which makes `if (f==0) f=0` a no-op).
 * Used at output / hash-key boundaries only — not in hot SIMD loops. */
static inline double clear_neg_zero(double v) {
    uint64_t bits; memcpy(&bits, &v, 8);
    if (bits == UINT64_C(0x8000000000000000)) v = 0.0;
    return v;
}

/* One F64 value as one hash key.  Every NaN payload folds to the same
 * canonical NaN and -0.0 to +0.0, so a null counts once however it was
 * produced and 0.0 keys the same whichever sign it carries.
 *
 * Shared rather than open-coded because agreement between kernels is the
 * point: count-distinct answers from a serial loop, a partitioned one and a
 * per-group buffer depending on the row and group counts, and they have to
 * key a value identically or the count depends on the shape of the data. */
static inline int64_t canon_f64_key(double v) {
    if (v != v) v = (double)NAN;
    else v = clear_neg_zero(v);
    int64_t k;
    memcpy(&k, &v, sizeof(int64_t));
    return k;
}

/* Dispatch contiguous group slices by their row counts. */
void ray_group_dispatch(ray_pool_fn fn, void* context, const int64_t* counts, int64_t groups);

/* Associative winner reductions over stable source-row slices. The callback
 * also merges two non-null partial winners, in original slice order. */
typedef int64_t (*ray_group_winner_fn)(void* context, const int64_t* rows, int64_t count);
void ray_group_winners(ray_group_winner_fn fn, void* context, const int64_t* rows,
    const int64_t* offsets, const int64_t* counts, int64_t groups, int64_t* winners);

/* Gather winning group rows, retaining source domains and native types. */
ray_t* ray_tbl_col_empty(ray_t* tbl, int64_t sym);
ray_t* ray_group_gather(ray_t* column, const int64_t* rows, int64_t count);
/* Keep a grouped key column's "may have nulls" flag only when a key value is
 * null (vectorised, pool-split scan); see agg_engine.c. */
void   ray_group_key_settle_nulls(ray_t* kc);


/* A scalar `where:` predicate holds for every row or none.  It needs a truth
 * value: booleans, numbers and temporals have one (zero and null are false);
 * a symbol or a string does not. */
static inline bool ray_pred_atom_type_ok(int8_t t) {
    switch (t) {
    case -RAY_BOOL: case -RAY_U8: case -RAY_I16: case -RAY_I32: case -RAY_I64:
    case -RAY_F32: case -RAY_F64: case -RAY_DATE: case -RAY_TIME: case -RAY_TIMESTAMP:
        return true;
    default:
        return false;
    }
}

/* Owned merged query dict, or NULL when nested select composition is unsafe. */
ray_t* ray_select_merge_plan(ray_t* dict);

/* Read a symbol atom, vector, or list into caller-provided runtime IDs. */
ray_t* ray_table_read_symbols(ray_t* arg, const char* fn, int64_t* syms);

#endif /* RAY_EXEC_INTERNAL_H */
