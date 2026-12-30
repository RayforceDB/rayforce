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

/* test/test_join_buildside.c — build-side selection knob + differential scaffold */

#include "test.h"
#include "rayforce.h"
#include "ops/ops.h"
#include "ops/internal.h"
#include "core/profile.h"
#include "mem/heap.h"
#include "table/sym.h"
#include <stdlib.h>
#include <string.h>

/* ── Fixtures ──────────────────────────────────────────────────────────────
 * jb_table1: allocate a single-column I64 table with column name `name`.
 * The returned table is owned by the caller (ray_release when done).
 * ──────────────────────────────────────────────────────────────────────── */
static ray_t* jb_table1(const char* name, const int64_t* vals, int64_t n) {
    ray_t* col = ray_vec_from_raw(RAY_I64, vals, n);
    ray_t* tbl = ray_table_new(1);
    int64_t sym = ray_sym_intern(name, strlen(name));
    tbl = ray_table_add_col(tbl, sym, col);
    ray_release(col);
    return tbl;
}

static ray_t* jb_str_table1(const char* name, const char* value) {
    ray_t* col = ray_vec_new(RAY_STR, 1);
    if (!col || RAY_IS_ERR(col)) return col;
    ray_t* next = ray_str_vec_append(col, value, strlen(value));
    if (!next || RAY_IS_ERR(next)) {
        ray_release(col);
        return next;
    }
    col = next;
    ray_t* tbl = ray_table_new(1);
    int64_t sym = ray_sym_intern(name, strlen(name));
    tbl = ray_table_add_col(tbl, sym, col);
    ray_release(col);
    return tbl;
}

/* ── Join helper ───────────────────────────────────────────────────────────
 * jb_inner_join: build and execute a single-key inner join.
 *
 * Graph shape (mirrors query.c join_impl):
 *   g = ray_graph_new(lt)          — g->table = lt (used for type inference
 *                                     on lk scan; rk scan's sym resolves
 *                                     against right_table at exec time)
 *   lt_node = ray_const_table(g, lt)
 *   rt_node = ray_const_table(g, rt)
 *   lk_op   = ray_scan(g, lkey)   — OP_SCAN with sym=lkey; exec resolves
 *                                     against left_table via ray_table_get_col
 *   rk_op   = ray_scan(g, rkey)   — OP_SCAN with sym=rkey; exec resolves
 *                                     against right_table via ray_table_get_col
 *                                     (NOT g->table — see exec_join:827-828)
 *   jn      = ray_join(g, lt_node, {lk_op}, rt_node, {rk_op}, 1, 0)
 *
 * The caller owns the returned table (ray_release when done).
 * ──────────────────────────────────────────────────────────────────────── */
static ray_t* jb_inner_join(ray_t* lt, const char* lkey,
                             ray_t* rt, const char* rkey) {
    ray_graph_t* g = ray_graph_new(lt);
    if (!g) return ray_error("oom", "jb_inner_join: graph alloc");

    ray_op_t* lt_node = ray_const_table(g, lt);
    ray_op_t* rt_node = ray_const_table(g, rt);
    ray_op_t* lk_op   = ray_scan(g, lkey);
    ray_op_t* rk_op   = ray_scan(g, rkey);

    if (!lt_node || !rt_node || !lk_op || !rk_op) {
        ray_graph_free(g);
        return ray_error("oom", "jb_inner_join: node alloc");
    }

    ray_op_t* lk_arr[1] = { lk_op };
    ray_op_t* rk_arr[1] = { rk_op };
    ray_op_t* jn = ray_join(g, lt_node, lk_arr, rt_node, rk_arr, 1, 0);
    if (!jn) { ray_graph_free(g); return ray_error("oom", "jb_inner_join: join node"); }

    jn = ray_optimize(g, jn);
    ray_t* result = ray_execute(g, jn);
    ray_graph_free(g);
    return result;
}

/* ── Join-type-parameterized helper ────────────────────────────────────────
 * jb_join: identical to jb_inner_join but threads an explicit join_type
 * (0=INNER, 1=LEFT, 2=FULL) into ray_join.  Used by the dup-fallback edge
 * fixtures, which must exercise LEFT/FULL (where build is always the right
 * side) as well as INNER.  jb_results_equal already tolerates NULL cells
 * from LEFT/FULL unmatched rows.
 * ──────────────────────────────────────────────────────────────────────── */
static ray_t* jb_join(ray_t* lt, const char* lkey,
                      ray_t* rt, const char* rkey, uint8_t join_type) {
    ray_graph_t* g = ray_graph_new(lt);
    if (!g) return ray_error("oom", "jb_join: graph alloc");

    ray_op_t* lt_node = ray_const_table(g, lt);
    ray_op_t* rt_node = ray_const_table(g, rt);
    ray_op_t* lk_op   = ray_scan(g, lkey);
    ray_op_t* rk_op   = ray_scan(g, rkey);

    if (!lt_node || !rt_node || !lk_op || !rk_op) {
        ray_graph_free(g);
        return ray_error("oom", "jb_join: node alloc");
    }

    ray_op_t* lk_arr[1] = { lk_op };
    ray_op_t* rk_arr[1] = { rk_op };
    ray_op_t* jn = ray_join(g, lt_node, lk_arr, rt_node, rk_arr, 1, join_type);
    if (!jn) { ray_graph_free(g); return ray_error("oom", "jb_join: join node"); }

    jn = ray_optimize(g, jn);
    ray_t* result = ray_execute(g, jn);
    ray_graph_free(g);
    return result;
}

/* ── Two-column table helper ──────────────────────────────────────────────
 * jb_table2: allocate a two-column I64 table with column names n0/n1.
 * v0[]/v1[] must have `n` elements each.  Caller owns the returned table.
 * ──────────────────────────────────────────────────────────────────────── */
static ray_t* jb_table2(const char* n0, const int64_t* v0,
                         const char* n1, const int64_t* v1, int64_t n) {
    ray_t* c0 = ray_vec_from_raw(RAY_I64, v0, n);
    ray_t* c1 = ray_vec_from_raw(RAY_I64, v1, n);
    ray_t* tbl = ray_table_new(2);
    int64_t s0 = ray_sym_intern(n0, strlen(n0));
    int64_t s1 = ray_sym_intern(n1, strlen(n1));
    tbl = ray_table_add_col(tbl, s0, c0);
    tbl = ray_table_add_col(tbl, s1, c1);
    ray_release(c0);
    ray_release(c1);
    return tbl;
}

/* ── Two-key inner join ────────────────────────────────────────────────────
 * jb_inner_join2: like jb_inner_join but for two composite keys.
 * ──────────────────────────────────────────────────────────────────────── */
static ray_t* jb_inner_join2(ray_t* lt, const char* lk0, const char* lk1,
                              ray_t* rt, const char* rk0, const char* rk1) {
    ray_graph_t* g = ray_graph_new(lt);
    if (!g) return ray_error("oom", "jb_inner_join2: graph alloc");

    ray_op_t* lt_node = ray_const_table(g, lt);
    ray_op_t* rt_node = ray_const_table(g, rt);
    ray_op_t* lk0_op  = ray_scan(g, lk0);
    ray_op_t* lk1_op  = ray_scan(g, lk1);
    ray_op_t* rk0_op  = ray_scan(g, rk0);
    ray_op_t* rk1_op  = ray_scan(g, rk1);

    if (!lt_node || !rt_node || !lk0_op || !lk1_op || !rk0_op || !rk1_op) {
        ray_graph_free(g);
        return ray_error("oom", "jb_inner_join2: node alloc");
    }

    ray_op_t* lk_arr[2] = { lk0_op, lk1_op };
    ray_op_t* rk_arr[2] = { rk0_op, rk1_op };
    ray_op_t* jn = ray_join(g, lt_node, lk_arr, rt_node, rk_arr, 2, 0);
    if (!jn) { ray_graph_free(g); return ray_error("oom", "jb_inner_join2: join node"); }

    jn = ray_optimize(g, jn);
    ray_t* result = ray_execute(g, jn);
    ray_graph_free(g);
    return result;
}

/* ── Row sort (no globals) ─────────────────────────────────────────────────
 * jb_sort_rows: sort index array idx[0..n) by lexicographic row order over
 * cols[0..ncols).  NULLs sort before non-NULLs.
 *
 * Implementation: iterative bottom-up merge sort.  O(n log n) time,
 * O(n) scratch space (tmp array allocated by the caller and passed in).
 * No file-scope globals — cols/ncols are threaded through every call.
 * ──────────────────────────────────────────────────────────────────────── */
static int jb_row_compare(int64_t ra, int64_t rb,
                           ray_t** cols, int64_t ncols) {
    for (int64_t c = 0; c < ncols; c++) {
        ray_t* col = cols[c];
        bool na = ray_vec_is_null(col, ra);
        bool nb = ray_vec_is_null(col, rb);
        if (na && nb) continue;
        if (na)       return -1;
        if (nb)       return  1;
        int64_t va = ray_vec_get_i64(col, ra);
        int64_t vb = ray_vec_get_i64(col, rb);
        if (va < vb) return -1;
        if (va > vb) return  1;
    }
    return 0;
}

/* Merge two sorted runs [lo, mid) and [mid, hi) in idx[], using tmp[] as
 * scratch.  cols/ncols provide the row comparison context. */
static void jb_merge(int64_t* idx, int64_t* tmp,
                     int64_t lo, int64_t mid, int64_t hi,
                     ray_t** cols, int64_t ncols) {
    int64_t i = lo, j = mid, k = lo;
    while (i < mid && j < hi) {
        if (jb_row_compare(idx[i], idx[j], cols, ncols) <= 0)
            tmp[k++] = idx[i++];
        else
            tmp[k++] = idx[j++];
    }
    while (i < mid) tmp[k++] = idx[i++];
    while (j < hi)  tmp[k++] = idx[j++];
    for (int64_t x = lo; x < hi; x++) idx[x] = tmp[x];
}

/* Iterative bottom-up merge sort.  tmp must be at least n elements. */
static void jb_sort_rows(ray_t** cols, int64_t ncols,
                         int64_t* idx, int64_t* tmp, int64_t n) {
    for (int64_t width = 1; width < n; width *= 2) {
        for (int64_t lo = 0; lo < n; lo += 2 * width) {
            int64_t mid = lo + width;
            int64_t hi  = lo + 2 * width;
            if (mid > n) mid = n;
            if (hi  > n) hi  = n;
            if (mid < hi)
                jb_merge(idx, tmp, lo, mid, hi, cols, ncols);
        }
    }
}

/* ── Multiset comparison ───────────────────────────────────────────────────
 * jb_results_equal: compare two I64-only result tables as multisets.
 * Sort each by a lexicographic row order (column 0 primary, column 1
 * secondary, …) then compare cell-by-cell in sorted order.
 *
 * NULLs sort before non-NULLs (consistent within both tables).
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t jb_results_equal(ray_t* a, ray_t* b) {
    int64_t ncols = ray_table_ncols(a);
    int64_t nrows = ray_table_nrows(a);
    TEST_ASSERT_EQ_I(ncols, ray_table_ncols(b));
    TEST_ASSERT_EQ_I(nrows, ray_table_nrows(b));

    /* 0-row result: ncols already verified equal; nothing to sort/compare. */
    if (nrows == 0)
        return (test_result_t){ TEST_PASS, NULL };

    int64_t* ia      = NULL;
    int64_t* ib      = NULL;
    int64_t* tmp     = NULL;
    ray_t**  cols_a  = NULL;
    ray_t**  cols_b  = NULL;

    test_result_t result = { TEST_PASS, NULL };

    ia = (int64_t*)malloc((size_t)nrows * sizeof(int64_t));
    ib = (int64_t*)malloc((size_t)nrows * sizeof(int64_t));
    if (!ia || !ib) {
        result = (test_result_t){ TEST_FAIL, "jb_results_equal: malloc ia/ib" };
        goto cleanup;
    }
    for (int64_t r = 0; r < nrows; r++) { ia[r] = r; ib[r] = r; }

    tmp = (int64_t*)malloc((size_t)nrows * sizeof(int64_t));
    if (!tmp) {
        result = (test_result_t){ TEST_FAIL, "jb_results_equal: malloc tmp" };
        goto cleanup;
    }

    cols_a = (ray_t**)malloc((size_t)ncols * sizeof(ray_t*));
    if (!cols_a) {
        result = (test_result_t){ TEST_FAIL, "jb_results_equal: malloc cols_a" };
        goto cleanup;
    }
    for (int64_t c = 0; c < ncols; c++)
        cols_a[c] = ray_table_get_col_idx(a, c);
    jb_sort_rows(cols_a, ncols, ia, tmp, nrows);

    cols_b = (ray_t**)malloc((size_t)ncols * sizeof(ray_t*));
    if (!cols_b) {
        result = (test_result_t){ TEST_FAIL, "jb_results_equal: malloc cols_b" };
        goto cleanup;
    }
    for (int64_t c = 0; c < ncols; c++)
        cols_b[c] = ray_table_get_col_idx(b, c);
    jb_sort_rows(cols_b, ncols, ib, tmp, nrows);

    /* Compare sorted rows cell-by-cell */
    for (int64_t r = 0; r < nrows && result.status == TEST_PASS; r++) {
        int64_t ra = ia[r], rb = ib[r];
        for (int64_t c = 0; c < ncols; c++) {
            bool na = ray_vec_is_null(cols_a[c], ra);
            bool nb = ray_vec_is_null(cols_b[c], rb);
            if (na != nb) {
                snprintf(ray_test_fail_buf, sizeof ray_test_fail_buf,
                         "null mismatch at sorted row %lld col %lld",
                         (long long)r, (long long)c);
                result = (test_result_t){ TEST_FAIL, ray_test_fail_buf };
                break;
            }
            if (!na) {
                int64_t va = ray_vec_get_i64(cols_a[c], ra);
                int64_t vb = ray_vec_get_i64(cols_b[c], rb);
                if (va != vb) {
                    snprintf(ray_test_fail_buf, sizeof ray_test_fail_buf,
                             "value mismatch at sorted row %lld col %lld: %lld vs %lld",
                             (long long)r, (long long)c,
                             (long long)va, (long long)vb);
                    result = (test_result_t){ TEST_FAIL, ray_test_fail_buf };
                    break;
                }
            }
        }
    }

cleanup:
    free(ia);
    free(ib);
    free(tmp);
    free(cols_a);
    free(cols_b);
    return result;
}

/* ── Dup-fallback differential wrapper ──────────────────────────────────────
 * jb_diff_dup: run a join with the force knob OFF (auto path); assert the
 * dup-fallback counter advanced iff expect_trip.  Then run with the force
 * knob ON (forced-chained oracle) and assert multiset equality.  Reused by
 * every dup-fallback edge fixture.  Does NOT init/destroy the heap — caller
 * owns the session (so not_sticky can chain two joins in one heap).
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t jb_diff_dup(ray_t* lt, const char* lkey,
                                  ray_t* rt, const char* rkey,
                                  uint8_t join_type, bool expect_trip) {
    uint64_t before = ray_join_dup_fallbacks;
    ray_join_force_dup_fallback = false;                 /* auto path */
    ray_t* got = jb_join(lt, lkey, rt, rkey, join_type);
    bool fired = ray_join_dup_fallbacks > before;

    ray_join_force_dup_fallback = true;                  /* forced-chained oracle */
    ray_t* oracle = jb_join(lt, lkey, rt, rkey, join_type);
    ray_join_force_dup_fallback = false;

    if (!got || RAY_IS_ERR(got) || !oracle || RAY_IS_ERR(oracle)) {
        ray_release(got); ray_release(oracle);
        return (test_result_t){ TEST_FAIL, "jb_diff_dup: join returned error" };
    }

    test_result_t rr = jb_results_equal(got, oracle);
    if (rr.status == TEST_PASS && fired != expect_trip)
        rr = (test_result_t){ TEST_FAIL,
            expect_trip ? "expected dup-fallback to trip"
                        : "dup-fallback tripped unexpectedly" };
    ray_release(got); ray_release(oracle);
    return rr;
}

/* ── Baseline test ─────────────────────────────────────────────────────────
 * Build a right-side table larger than RAY_PARALLEL_THRESHOLD to trigger
 * the radix path.  Run the join twice: once with the no-swap knob set
 * (legacy build-on-right) and once with it cleared (future swap logic).
 * Today both runs are identical, so jb_results_equal passes trivially.
 * This test pins the harness shape for Task 2.
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_baseline_radix_inner(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000;   /* right > RAY_PARALLEL_THRESHOLD */
    int64_t n_l = 2000;

    int64_t* rv = (int64_t*)malloc((size_t)n_r * sizeof(int64_t));
    int64_t* lv = (int64_t*)malloc((size_t)n_l * sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc key arrays");

    for (int64_t i = 0; i < n_r; i++) rv[i] = i % 1000;
    for (int64_t i = 0; i < n_l; i++) lv[i] = i % 1000;

    ray_t* rt = jb_table1("rk", rv, n_r);
    ray_t* lt = jb_table1("lk", lv, n_l);

    ray_join_no_build_swap = true;
    ray_t* a = jb_inner_join(lt, "lk", rt, "rk");

    ray_join_no_build_swap = false;
    ray_t* b = jb_inner_join(lt, "lk", rt, "rk");

    ray_join_no_build_swap = false;   /* always reset */

    TEST_ASSERT(a && !RAY_IS_ERR(a), "join (no-swap) returned error");
    TEST_ASSERT(b && !RAY_IS_ERR(b), "join (default) returned error");

    test_result_t rr = jb_results_equal(a, b);

    ray_release(a);
    ray_release(b);
    ray_release(lt);
    ray_release(rt);
    free(lv);
    free(rv);
    ray_sym_destroy();
    ray_heap_destroy();
    return rr;
}

/* ── Differential swap test ────────────────────────────────────────────────
 * Left side (2000 rows) is much smaller than the right side (>threshold), so
 * the build-side decision must fire and build the hash on the small left side.
 * The swapped result must be a multiset-identical match to the forced-legacy
 * (build-on-right) result, AND the swap counter must increment.
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_swap_inner_matches(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000, n_l = 2000;
    int64_t* rv = malloc(n_r*sizeof(int64_t)); int64_t* lv = malloc(n_l*sizeof(int64_t));
    for (int64_t i=0;i<n_r;i++) rv[i]=i%1000;
    for (int64_t i=0;i<n_l;i++) lv[i]=i%1000;
    ray_t* rt = jb_table1("rk", rv, n_r);
    ray_t* lt = jb_table1("lk", lv, n_l);
    uint64_t before = ray_join_build_swaps;
    ray_join_no_build_swap = false;          /* allow swap */
    ray_t* swapped = jb_inner_join(lt,"lk",rt,"rk");
    bool fired = ray_join_build_swaps > before;
    ray_join_no_build_swap = true;           /* force no swap */
    ray_t* plain = jb_inner_join(lt,"lk",rt,"rk");
    ray_join_no_build_swap = false;
    test_result_t rr = jb_results_equal(swapped, plain);
    if (rr.status == TEST_PASS && !fired)
        rr = (test_result_t){ TEST_FAIL, "expected build-side swap to fire" };
    ray_release(swapped); ray_release(plain); ray_release(lt); ray_release(rt);
    free(lv); free(rv); ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* ── Differential wrapper ──────────────────────────────────────────────────
 * jb_diff: run the inner join swap-enabled vs knob-forced-no-swap and assert
 * multiset equality.  When expect_swap is true the counter must advance.
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t jb_diff(ray_t* lt, const char* lkey,
                              ray_t* rt, const char* rkey, bool expect_swap) {
    uint64_t before = ray_join_build_swaps;
    ray_join_no_build_swap = false;
    ray_t* sw = jb_inner_join(lt, lkey, rt, rkey);
    bool fired = ray_join_build_swaps > before;
    ray_join_no_build_swap = true;
    ray_t* pl = jb_inner_join(lt, lkey, rt, rkey);
    ray_join_no_build_swap = false;
    test_result_t rr = jb_results_equal(sw, pl);
    if (rr.status == TEST_PASS && expect_swap != fired)
        rr = (test_result_t){ TEST_FAIL,
            expect_swap ? "expected swap to fire" : "swap fired unexpectedly" };
    ray_release(sw); ray_release(pl);
    return rr;
}

/* ── Edge fixture: many-to-many ────────────────────────────────────────────
 * right n=T+5000 keys i%50, left n=500 keys i%50 — heavy m:n fanout.
 * Swap fires (left < right).
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_many_to_many(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000;
    int64_t n_l = 500;
    int64_t* rv = malloc((size_t)n_r * sizeof(int64_t));
    int64_t* lv = malloc((size_t)n_l * sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc key arrays");
    for (int64_t i = 0; i < n_r; i++) rv[i] = i % 50;
    for (int64_t i = 0; i < n_l; i++) lv[i] = i % 50;

    ray_t* rt = jb_table1("rk", rv, n_r);
    ray_t* lt = jb_table1("lk", lv, n_l);
    test_result_t rr = jb_diff(lt, "lk", rt, "rk", /*expect_swap=*/true);

    ray_release(lt); ray_release(rt);
    free(lv); free(rv);
    ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* ── Edge fixture: no matches ──────────────────────────────────────────────
 * right keys i%1000, left keys 1000+(i%1000) — disjoint, 0 output rows.
 * Swap fires (left < right); jb_results_equal handles 0-row result.
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_no_matches(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000;
    int64_t n_l = 2000;
    int64_t* rv = malloc((size_t)n_r * sizeof(int64_t));
    int64_t* lv = malloc((size_t)n_l * sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc key arrays");
    for (int64_t i = 0; i < n_r; i++) rv[i] = i % 1000;
    for (int64_t i = 0; i < n_l; i++) lv[i] = 1000 + (i % 1000);

    ray_t* rt = jb_table1("rk", rv, n_r);
    ray_t* lt = jb_table1("lk", lv, n_l);
    test_result_t rr = jb_diff(lt, "lk", rt, "rk", /*expect_swap=*/true);

    ray_release(lt); ray_release(rt);
    free(lv); free(rv);
    ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* ── Edge fixture: all match ───────────────────────────────────────────────
 * right n=T+2000 all key 7, left n=1 all key 7 — full cross-product.
 * (right=67536 × left=1 = 67,536 output rows; stresses HT-grow path.)
 * Swap fires (left << right).
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_all_match(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 2000;
    int64_t n_l = 1;
    int64_t* rv = malloc((size_t)n_r * sizeof(int64_t));
    int64_t* lv = malloc((size_t)n_l * sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc key arrays");
    for (int64_t i = 0; i < n_r; i++) rv[i] = 7;
    for (int64_t i = 0; i < n_l; i++) lv[i] = 7;

    ray_t* rt = jb_table1("rk", rv, n_r);
    ray_t* lt = jb_table1("lk", lv, n_l);
    test_result_t rr = jb_diff(lt, "lk", rt, "rk", /*expect_swap=*/true);

    ray_release(lt); ray_release(rt);
    free(lv); free(rv);
    ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* ── Edge fixture: null keys ───────────────────────────────────────────────
 * right n=T+5000 keys i%1000 (some null), left n=2000 keys i%1000 (some
 * null).  Swap path must match no-swap for whatever null-key semantics the
 * engine applies (NULLs never match NULLs in SQL inner join).
 *
 * Nulling a table column: get the column vec via ray_table_get_col_idx
 * (returns the live vec owned by the table), then call ray_vec_set_null on
 * it directly — the table owns the vec so the mutation is in-place.
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_null_keys(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000;
    int64_t n_l = 2000;
    int64_t* rv = malloc((size_t)n_r * sizeof(int64_t));
    int64_t* lv = malloc((size_t)n_l * sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc key arrays");
    for (int64_t i = 0; i < n_r; i++) rv[i] = i % 1000;
    for (int64_t i = 0; i < n_l; i++) lv[i] = i % 1000;

    ray_t* rt = jb_table1("rk", rv, n_r);
    ray_t* lt = jb_table1("lk", lv, n_l);

    /* Null a handful of rows in each table's key column via the live vec. */
    ray_t* rc = ray_table_get_col_idx(rt, 0);
    ray_t* lc = ray_table_get_col_idx(lt, 0);
    TEST_ASSERT(rc && !RAY_IS_ERR(rc), "rt col 0");
    TEST_ASSERT(lc && !RAY_IS_ERR(lc), "lt col 0");
    ray_vec_set_null(rc, 0, true);
    ray_vec_set_null(rc, 100, true);
    ray_vec_set_null(rc, 999, true);
    ray_vec_set_null(lc, 1, true);
    ray_vec_set_null(lc, 500, true);

    test_result_t rr = jb_diff(lt, "lk", rt, "rk", /*expect_swap=*/true);

    ray_release(lt); ray_release(rt);
    free(lv); free(rv);
    ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* ── Edge fixture: near-equal, no swap ────────────────────────────────────
 * Both sides n=T+1000, keys i%10000.  left_rows == right_rows, so swap must
 * NOT fire (strict less-than condition fails).
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_near_equal_no_swap(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n = RAY_PARALLEL_THRESHOLD + 1000;
    int64_t* rv = malloc((size_t)n * sizeof(int64_t));
    int64_t* lv = malloc((size_t)n * sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc key arrays");
    for (int64_t i = 0; i < n; i++) rv[i] = i % 10000;
    for (int64_t i = 0; i < n; i++) lv[i] = i % 10000;

    ray_t* rt = jb_table1("rk", rv, n);
    ray_t* lt = jb_table1("lk", lv, n);
    test_result_t rr = jb_diff(lt, "lk", rt, "rk", /*expect_swap=*/false);

    ray_release(lt); ray_release(rt);
    free(lv); free(rv);
    ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* ── Edge fixture: multi-key ───────────────────────────────────────────────
 * Two-column inner join (k0=i%100, k1=i%7).  right n=T+5000, left n=2000.
 * Swap fires (left < right).
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_multi_key(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000;
    int64_t n_l = 2000;
    int64_t* rv0 = malloc((size_t)n_r * sizeof(int64_t));
    int64_t* rv1 = malloc((size_t)n_r * sizeof(int64_t));
    int64_t* lv0 = malloc((size_t)n_l * sizeof(int64_t));
    int64_t* lv1 = malloc((size_t)n_l * sizeof(int64_t));
    TEST_ASSERT(rv0 && rv1 && lv0 && lv1, "malloc key arrays");
    for (int64_t i = 0; i < n_r; i++) { rv0[i] = i % 100; rv1[i] = i % 7; }
    for (int64_t i = 0; i < n_l; i++) { lv0[i] = i % 100; lv1[i] = i % 7; }

    ray_t* rt = jb_table2("rk0", rv0, "rk1", rv1, n_r);
    ray_t* lt = jb_table2("lk0", lv0, "lk1", lv1, n_l);

    /* jb_diff only handles single-key; run two-key inline. */
    uint64_t before = ray_join_build_swaps;
    ray_join_no_build_swap = false;
    ray_t* sw = jb_inner_join2(lt, "lk0", "lk1", rt, "rk0", "rk1");
    bool fired = ray_join_build_swaps > before;
    ray_join_no_build_swap = true;
    ray_t* pl = jb_inner_join2(lt, "lk0", "lk1", rt, "rk0", "rk1");
    ray_join_no_build_swap = false;

    test_result_t rr = jb_results_equal(sw, pl);
    if (rr.status == TEST_PASS && !fired)
        rr = (test_result_t){ TEST_FAIL, "expected swap to fire (multi-key)" };
    ray_release(sw); ray_release(pl);

    ray_release(lt); ray_release(rt);
    free(lv0); free(lv1); free(rv0); free(rv1);
    ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* ── Edge fixture: left bigger, no swap ───────────────────────────────────
 * right n=2000 (below RAY_PARALLEL_THRESHOLD → chained path, radix never
 * entered).  left n=T+5000.  Swap never fires; result is correct via the
 * chained path.
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_left_bigger_no_swap(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = 2000;
    int64_t n_l = RAY_PARALLEL_THRESHOLD + 5000;
    int64_t* rv = malloc((size_t)n_r * sizeof(int64_t));
    int64_t* lv = malloc((size_t)n_l * sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc key arrays");
    for (int64_t i = 0; i < n_r; i++) rv[i] = i % 1000;
    for (int64_t i = 0; i < n_l; i++) lv[i] = i % 1000;

    ray_t* rt = jb_table1("rk", rv, n_r);
    ray_t* lt = jb_table1("lk", lv, n_l);
    test_result_t rr = jb_diff(lt, "lk", rt, "rk", /*expect_swap=*/false);

    ray_release(lt); ray_release(rt);
    free(lv); free(rv);
    ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* ── Forced dup-fallback on ordinary data ──────────────────────────────────
 * The force knob makes every radix partition bail to the chained path before
 * allocating anything.  On ordinary low-duplication data the chained-build
 * result must be multiset-identical to the radix-build result, AND the
 * dup-fallback counter must advance (proving the routing fired).
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_force_fallback_ordinary(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000, n_l = 4000;   /* right > threshold → radix */
    int64_t* rv = malloc((size_t)n_r*sizeof(int64_t));
    int64_t* lv = malloc((size_t)n_l*sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc key arrays");
    for (int64_t i=0;i<n_r;i++) rv[i]=i%2000;      /* low dup ~35/key */
    for (int64_t i=0;i<n_l;i++) lv[i]=i%2000;
    ray_t* rt = jb_table1("rk", rv, n_r);
    ray_t* lt = jb_table1("lk", lv, n_l);
    uint64_t before = ray_join_dup_fallbacks;
    ray_join_force_dup_fallback = true;            /* → chained */
    ray_t* chained = jb_inner_join(lt,"lk",rt,"rk");
    bool fired = ray_join_dup_fallbacks > before;
    ray_join_force_dup_fallback = false;           /* → radix */
    ray_t* radix = jb_inner_join(lt,"lk",rt,"rk");
    test_result_t rr = jb_results_equal(chained, radix);
    if (rr.status == TEST_PASS && !fired)
        rr = (test_result_t){ TEST_FAIL, "forced dup-fallback did not fire" };
    ray_release(chained); ray_release(radix); ray_release(lt); ray_release(rt);
    free(lv); free(rv); ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* A join whose BUILD side has heavy per-key duplication (run > RADIX_DUP_RUN_MAX)
 * must auto-fall-back to the chained path and produce correct results.
 *
 * The radix path builds on the SMALLER side (INNER build-side swap), so to trip
 * the build-loop run counter the duplication must live on that smaller side:
 * the left side here has only 4 distinct keys (~2000 rows/key → run > 512), and
 * stays smaller than the right (so it is the build side and the right > the
 * parallel threshold to select the radix path).  The right side is low-dup with
 * few matching keys, keeping the PRE-FIX quadratic build and the join output
 * small (sub-0.1s, no catastrophic blow-up). */
static test_result_t test_jb_auto_fallback_dup(void) {
    ray_heap_init();
    (void)ray_sym_init();
    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000, n_l = 8000;
    int64_t* rv = malloc(n_r*sizeof(int64_t)); int64_t* lv = malloc(n_l*sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc");
    for (int64_t i=0;i<n_r;i++) rv[i]=i%2000;      /* probe side: low dup, ~35/key */
    for (int64_t i=0;i<n_l;i++) lv[i]=i%4;          /* build side: ~2000/key → run > 512 → trips */
    ray_t* rt = jb_table1("rk", rv, n_r);
    ray_t* lt = jb_table1("lk", lv, n_l);
    uint64_t before = ray_join_dup_fallbacks;
    ray_t* got = jb_inner_join(lt,"lk",rt,"rk");   /* knob off; auto-trip expected */
    bool fired = ray_join_dup_fallbacks > before;
    ray_join_force_dup_fallback = true;            /* oracle: forced chained */
    ray_t* oracle = jb_inner_join(lt,"lk",rt,"rk");
    ray_join_force_dup_fallback = false;
    test_result_t rr = jb_results_equal(got, oracle);
    if (rr.status == TEST_PASS && !fired)
        rr = (test_result_t){ TEST_FAIL, "expected auto dup-fallback to fire" };
    ray_release(got); ray_release(oracle); ray_release(lt); ray_release(rt);
    free(lv); free(rv); ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* ── LEFT join, duplicated build side ──────────────────────────────────────
 * For LEFT (join_type=1) the build-side swap never fires (swap is INNER-only),
 * so the BUILD side is ALWAYS the physical right.  To enter the radix path the
 * right must be > RAY_PARALLEL_THRESHOLD; to trip the dup run-length guard the
 * right (build) must be heavily duplicated.
 *
 *   right = 70536 rows, key i%64  → ~1102 rows/key → run > 512 → trips.
 *   left  = 4000 rows: a small matched subset (keys 0..7, even i) plus a large
 *           left-only remainder (key i%64+100) → unmatched LEFT rows emitted
 *           with NULL right cell.  The narrow matched key set keeps the join
 *           output bounded (~280K rows) so the forced-chained oracle stays fast.
 * expect_trip = true.  Build side = right (70536, dup).
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_dup_left_join(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000;   /* 70536 > threshold → radix */
    int64_t n_l = 4000;
    int64_t* rv = malloc((size_t)n_r * sizeof(int64_t));
    int64_t* lv = malloc((size_t)n_l * sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc key arrays");
    for (int64_t i = 0; i < n_r; i++) rv[i] = i % 64;            /* build: ~1102/key → trips */
    for (int64_t i = 0; i < n_l; i++)
        lv[i] = (i < 256) ? (i % 8) : (i % 64 + 100);           /* 256 matched (keys 0..7) + left-only */

    ray_t* rt = jb_table1("rk", rv, n_r);
    ray_t* lt = jb_table1("lk", lv, n_l);
    test_result_t rr = jb_diff_dup(lt, "lk", rt, "rk", /*join_type=*/1, /*expect_trip=*/true);

    ray_release(lt); ray_release(rt);
    free(lv); free(rv);
    ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* ── FULL join, duplicated build side ──────────────────────────────────────
 * Same shape as dup_left_join but join_type=2 (FULL OUTER).  Build side is the
 * physical right (70536, key i%64 → ~1102/key → trips).  Left has a narrow
 * matched subset (keys 0..7) plus left-only keys (i%64+100); right keys 8..63
 * have no left match, so both unmatched-left and unmatched-right rows appear.
 * expect_trip = true.  Build side = right (70536, dup).
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_dup_full_join(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000;
    int64_t n_l = 4000;
    int64_t* rv = malloc((size_t)n_r * sizeof(int64_t));
    int64_t* lv = malloc((size_t)n_l * sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc key arrays");
    for (int64_t i = 0; i < n_r; i++) rv[i] = i % 64;           /* build: ~1102/key → trips */
    for (int64_t i = 0; i < n_l; i++)
        lv[i] = (i < 256) ? (i % 8) : (i % 64 + 100);          /* 256 matched (0..7) + left-only */

    ray_t* rt = jb_table1("rk", rv, n_r);
    ray_t* lt = jb_table1("lk", lv, n_l);
    test_result_t rr = jb_diff_dup(lt, "lk", rt, "rk", /*join_type=*/2, /*expect_trip=*/true);

    ray_release(lt); ray_release(rt);
    free(lv); free(rv);
    ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* ── INNER join, no-swap, duplicated build side ────────────────────────────
 * With ray_join_no_build_swap = true the INNER swap is suppressed, so the
 * BUILD side is the physical right.  right = 70536 key i%64 (~1102/key, trips),
 * left = 4000 key i%8 (probe, narrow matched set to bound output).  Knob reset
 * after the run.  expect_trip = true.  Build side = right (70536, dup).
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_dup_inner_no_swap(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000;
    int64_t n_l = 4000;
    int64_t* rv = malloc((size_t)n_r * sizeof(int64_t));
    int64_t* lv = malloc((size_t)n_l * sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc key arrays");
    for (int64_t i = 0; i < n_r; i++) rv[i] = i % 64;          /* build: ~1102/key → trips */
    for (int64_t i = 0; i < n_l; i++)
        lv[i] = (i < 256) ? (i % 8) : (i % 8 + 1000);         /* 256 matched, rest non-matching */

    ray_t* rt = jb_table1("rk", rv, n_r);
    ray_t* lt = jb_table1("lk", lv, n_l);

    ray_join_no_build_swap = true;                              /* build = right */
    test_result_t rr = jb_diff_dup(lt, "lk", rt, "rk", /*join_type=*/0, /*expect_trip=*/true);
    ray_join_no_build_swap = false;                            /* reset */

    ray_release(lt); ray_release(rt);
    free(lv); free(rv);
    ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* ── INNER join, low duplication, no trip ──────────────────────────────────
 * The zero-regression correctness path: a large near-unique build side never
 * produces a probe run > RADIX_DUP_RUN_MAX, so the auto path stays on radix
 * (counter does NOT advance) and still matches the forced-chained oracle.
 *
 * Both sides near-unique so whichever becomes the build side after the INNER
 * swap is fine: right = 70536 key i%70000 (~1/key), left = 4000 key i%4000.
 * expect_trip = false.  Build side = left (4000) after swap, near-unique.
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_no_trip_low_dup(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000;
    int64_t n_l = 4000;
    int64_t* rv = malloc((size_t)n_r * sizeof(int64_t));
    int64_t* lv = malloc((size_t)n_l * sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc key arrays");
    for (int64_t i = 0; i < n_r; i++) rv[i] = i % 70000;       /* near-unique */
    for (int64_t i = 0; i < n_l; i++) lv[i] = i % 4000;        /* unique */

    ray_t* rt = jb_table1("rk", rv, n_r);
    ray_t* lt = jb_table1("lk", lv, n_l);
    test_result_t rr = jb_diff_dup(lt, "lk", rt, "rk", /*join_type=*/0, /*expect_trip=*/false);

    ray_release(lt); ray_release(rt);
    free(lv); free(rv);
    ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* ── Trip boundary ─────────────────────────────────────────────────────────
 * Two siblings straddling RADIX_DUP_RUN_MAX (512), both via INNER no-swap so
 * the build side is the physical right (the dup side).  The build loop's run
 * counter tracks the open-addressing linear-probe run length, which for M
 * duplicates of one key reaches ~M (same-hash duplicates chain from the same
 * start slot) PLUS inter-key collisions within the partition — so the run can
 * exceed M somewhat.  Sizes are chosen with margin on both sides:
 *   trips:    right = 70536 key i%64   → ~1102/key  → run ≫ 512 → trips.
 *   no-trip:  right = 70536 key i%2000 → ~35/key    → run ≪ 512 → no trip.
 * Both must match the forced-chained oracle; counter fires only on the dup case.
 * Build side = right (70536) for both.
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_trip_boundary(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000;   /* 70536 */
    int64_t n_l = 4000;
    int64_t* rv = malloc((size_t)n_r * sizeof(int64_t));
    int64_t* lv = malloc((size_t)n_l * sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc key arrays");
    for (int64_t i = 0; i < n_l; i++) lv[i] = i % 2000;        /* probe, low dup */

    ray_join_no_build_swap = true;                            /* build = right */

    /* Above boundary: ~1102/key → trips. */
    for (int64_t i = 0; i < n_r; i++) rv[i] = i % 64;
    ray_t* rt_hi = jb_table1("rk", rv, n_r);
    ray_t* lt_hi = jb_table1("lk", lv, n_l);
    test_result_t rr = jb_diff_dup(lt_hi, "lk", rt_hi, "rk", /*join_type=*/0, /*expect_trip=*/true);
    ray_release(lt_hi); ray_release(rt_hi);

    /* Below boundary: ~35/key → no trip. */
    if (rr.status == TEST_PASS) {
        for (int64_t i = 0; i < n_r; i++) rv[i] = i % 2000;
        ray_t* rt_lo = jb_table1("rk", rv, n_r);
        ray_t* lt_lo = jb_table1("lk", lv, n_l);
        rr = jb_diff_dup(lt_lo, "lk", rt_lo, "rk", /*join_type=*/0, /*expect_trip=*/false);
        ray_release(lt_lo); ray_release(rt_lo);
    }

    ray_join_no_build_swap = false;                           /* reset */
    free(lv); free(rv);
    ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* ── Null-run upfront fallback (#458) ──────────────────────────────────────
 * Every null key cell hashes to one canonical value, so >RADIX_DUP_RUN_MAX
 * build-side nulls used to START the radix build and then discard it on the
 * dup-run abort.  Now the null count routes the join to the chained path
 * upfront: the null-fallback counter advances, the dup-abort counter does
 * NOT (nothing was built and thrown away), and the answer still matches the
 * forced-chained oracle — nulls pairing with nulls included.
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_null_run_upfront_fallback(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000;
    int64_t n_l = 4000;
    int64_t* rv = malloc((size_t)n_r * sizeof(int64_t));
    int64_t* lv = malloc((size_t)n_l * sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc key arrays");

    /* Build side: low per-key duplication (~35/key, below the dup trip) plus
     * 600 nulls — above RADIX_DUP_RUN_MAX, so only the null gate can fire.
     * Probe side: a couple of nulls to exercise null==null output. */
    for (int64_t i = 0; i < n_r; i++) rv[i] = (i % 100 == 0 && i < 60000) ? NULL_I64 : i % 2000;
    for (int64_t i = 0; i < n_l; i++) lv[i] = (i == 7 || i == 4001 - 2000) ? NULL_I64 : i % 2000;

    ray_join_no_build_swap = true;                            /* build = right */

    uint64_t null_before = ray_join_null_fallbacks;
    uint64_t dup_before  = ray_join_dup_fallbacks;
    ray_t* rt = jb_table1("rk", rv, n_r);
    ray_t* lt = jb_table1("lk", lv, n_l);
    test_result_t rr = jb_diff_dup(lt, "lk", rt, "rk", /*join_type=*/0, /*expect_trip=*/false);
    if (rr.status == TEST_PASS && ray_join_null_fallbacks == null_before)
        rr = (test_result_t){ TEST_FAIL, "expected the null-run upfront fallback to fire" };
    if (rr.status == TEST_PASS && ray_join_dup_fallbacks != dup_before)
        rr = (test_result_t){ TEST_FAIL, "dup-run abort fired — radix work was built and discarded" };
    ray_release(lt); ray_release(rt);

    /* Few nulls (< RADIX_DUP_RUN_MAX): the gate must NOT fire. */
    if (rr.status == TEST_PASS) {
        for (int64_t i = 0; i < n_r; i++) rv[i] = (i < 100) ? NULL_I64 : i % 2000;
        uint64_t nb2 = ray_join_null_fallbacks;
        ray_t* rt2 = jb_table1("rk", rv, n_r);
        ray_t* lt2 = jb_table1("lk", lv, n_l);
        rr = jb_diff_dup(lt2, "lk", rt2, "rk", /*join_type=*/0, /*expect_trip=*/false);
        if (rr.status == TEST_PASS && ray_join_null_fallbacks != nb2)
            rr = (test_result_t){ TEST_FAIL, "null gate fired below its threshold" };
        ray_release(lt2); ray_release(rt2);
    }

    ray_join_no_build_swap = false;                           /* reset */
    free(lv); free(rv);
    ray_sym_destroy(); ray_heap_destroy();
    return rr;
}

/* ── Not sticky ────────────────────────────────────────────────────────────
 * The pathological flag is per-join (reset each exec_join), not a sticky
 * global.  Run a tripping join then a non-tripping join in the SAME heap
 * session and assert the dup-fallback counter advanced by EXACTLY 1.
 *
 * Both INNER no-swap (build = right).  Trip: right key i%64 (~1102/key).
 * No-trip: right key i%70000 (near-unique).  Probe key i%8 (narrow, bounded
 * output).
 * ──────────────────────────────────────────────────────────────────────── */
static test_result_t test_jb_not_sticky(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000;
    int64_t n_l = 4000;
    int64_t* rv = malloc((size_t)n_r * sizeof(int64_t));
    int64_t* lv = malloc((size_t)n_l * sizeof(int64_t));
    TEST_ASSERT(rv && lv, "malloc key arrays");
    for (int64_t i = 0; i < n_l; i++)
        lv[i] = (i < 256) ? (i % 8) : (i % 8 + 1000);        /* 256 matched, rest non-matching */

    ray_join_no_build_swap = true;                            /* build = right */
    uint64_t before = ray_join_dup_fallbacks;

    /* Pathological run first. */
    for (int64_t i = 0; i < n_r; i++) rv[i] = i % 64;         /* ~1102/key → trips */
    ray_t* rt_a = jb_table1("rk", rv, n_r);
    ray_t* lt_a = jb_table1("lk", lv, n_l);
    ray_t* got_a = jb_join(lt_a, "lk", rt_a, "rk", 0);
    ray_release(got_a); ray_release(lt_a); ray_release(rt_a);

    /* Low-dup run second, same session. */
    for (int64_t i = 0; i < n_r; i++) rv[i] = i % 70000;       /* no trip */
    ray_t* rt_b = jb_table1("rk", rv, n_r);
    ray_t* lt_b = jb_table1("lk", lv, n_l);
    ray_t* got_b = jb_join(lt_b, "lk", rt_b, "rk", 0);
    ray_release(got_b); ray_release(lt_b); ray_release(rt_b);

    uint64_t advanced = ray_join_dup_fallbacks - before;

    ray_join_no_build_swap = false;                           /* reset */
    free(lv); free(rv);
    ray_sym_destroy(); ray_heap_destroy();

    if (advanced != 1) {
        snprintf(ray_test_fail_buf, sizeof ray_test_fail_buf,
                 "expected dup-fallback counter to advance by exactly 1, got %llu",
                 (unsigned long long)advanced);
        return (test_result_t){ TEST_FAIL, ray_test_fail_buf };
    }
    return (test_result_t){ TEST_PASS, NULL };
}

/* A direct graph can pair unlike key types even though the Rayfall query
 * frontend rejects them.  The radix executor must use generic equality unless
 * both key vectors are STR. */
static test_result_t test_jb_mixed_type_radix(void) {
    ray_heap_init();
    (void)ray_sym_init();

    static const char str_key[] = "mixed-key-24497";

    int64_t n_r = RAY_PARALLEL_THRESHOLD + 5000;
    int64_t* rv = malloc((size_t)n_r * sizeof(*rv));
    TEST_ASSERT_NOT_NULL(rv);
    for (int64_t i = 0; i < n_r; i++) rv[i] = i;

    ray_t* lt = jb_str_table1("lk", str_key);
    ray_t* rt = jb_table1("rk", rv, n_r);
    free(rv);
    TEST_ASSERT(lt && !RAY_IS_ERR(lt), "STR table allocation");
    TEST_ASSERT(rt && !RAY_IS_ERR(rt), "I64 table allocation");

    ray_join_no_build_swap = true;
    ray_t* got = jb_inner_join(lt, "lk", rt, "rk");
    ray_join_no_build_swap = false;

    TEST_ASSERT(got && !RAY_IS_ERR(got), "mixed-type direct join execution");
    TEST_ASSERT_EQ_I(ray_table_nrows(got), 0);

    ray_release(got);
    ray_release(lt);
    ray_release(rt);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}


/* ── #597: null-free key-column fast path ─────────────────────────────────
 * A join proves once, per key column, whether the column can hold a null
 * (payload scan for SYM/STR, the HAS_NULLS bit otherwise) and skips the
 * per-cell null test in hash_row_keys / join_keys_eq when no key column can.
 *
 * ray_join_nullfree_keys counts the joins that took that path;
 * ray_join_force_null_checks suppresses it, giving the differential tests a
 * null-aware oracle inside one binary (same shape as the build-swap knob).
 * ──────────────────────────────────────────────────────────────────────── */

/* SYM table; a "" entry is the canonical SYM null (id 0). */
static ray_t* jb_sym_table1(const char* name, const char* const* vals, int64_t n) {
    ray_t* col = ray_sym_vec_new(RAY_SYM_W64, n);
    if (!col || RAY_IS_ERR(col)) return col;
    col->len = n;
    for (int64_t i = 0; i < n; i++) {
        int64_t id = vals[i][0] ? ray_sym_intern(vals[i], strlen(vals[i])) : 0;
        ray_write_sym(ray_data(col), i, (uint64_t)id, RAY_SYM, col->attrs);
    }
    ray_t* tbl = ray_table_new(1);
    int64_t sym = ray_sym_intern(name, strlen(name));
    tbl = ray_table_add_col(tbl, sym, col);
    ray_release(col);
    return tbl;
}

/* I64 table with an optional null at `null_at` (-1 for none). */
static ray_t* jb_table1_null(const char* name, const int64_t* vals, int64_t n,
                             int64_t null_at) {
    ray_t* col = ray_vec_from_raw(RAY_I64, vals, n);
    if (!col || RAY_IS_ERR(col)) return col;
    if (null_at >= 0) ray_vec_set_null(col, null_at, true);
    ray_t* tbl = ray_table_new(1);
    int64_t sym = ray_sym_intern(name, strlen(name));
    tbl = ray_table_add_col(tbl, sym, col);
    ray_release(col);
    return tbl;
}

/* SYM key columns with no null cell take the null-free path. */
static test_result_t test_jb_nf_sym_keys_prove(void) {
    ray_heap_init();
    (void)ray_sym_init();

    static const char* const lv[] = { "NYSE", "LSE",  "NYSE", "TSE" };
    static const char* const rv[] = { "LSE",  "NYSE", "XETR" };
    ray_t* lt = jb_sym_table1("venue", lv, 4);
    ray_t* rt = jb_sym_table1("rvenue", rv, 3);
    TEST_ASSERT(lt && !RAY_IS_ERR(lt), "left SYM table");
    TEST_ASSERT(rt && !RAY_IS_ERR(rt), "right SYM table");

    uint64_t before = ray_join_nullfree_keys;
    ray_t* got = jb_inner_join(lt, "venue", rt, "rvenue");
    TEST_ASSERT(got && !RAY_IS_ERR(got), "join execution");
    TEST_ASSERT(ray_join_nullfree_keys > before,
                "null-free SYM key columns must take the null-free path");
    TEST_ASSERT_EQ_I(ray_table_nrows(got), 3);

    ray_release(got);
    ray_release(lt);
    ray_release(rt);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* One null SYM cell on the left blocks the fast path.  SYM nulls are id 0
 * in the payload and are NOT reflected in HAS_NULLS, so this case is the
 * reason the proof scans the payload instead of reading the flag. */
static test_result_t test_jb_nf_sym_null_blocks(void) {
    ray_heap_init();
    (void)ray_sym_init();

    static const char* const lv[] = { "NYSE", "",    "NYSE", "TSE" };
    static const char* const rv[] = { "LSE",  "NYSE", "XETR" };
    ray_t* lt = jb_sym_table1("venue", lv, 4);
    ray_t* rt = jb_sym_table1("rvenue", rv, 3);
    TEST_ASSERT(lt && !RAY_IS_ERR(lt), "left SYM table");
    TEST_ASSERT(rt && !RAY_IS_ERR(rt), "right SYM table");
    TEST_ASSERT_FALSE(ray_table_get_col_idx(lt, 0)->attrs & RAY_ATTR_HAS_NULLS);

    uint64_t before = ray_join_nullfree_keys;
    ray_t* got = jb_inner_join(lt, "venue", rt, "rvenue");
    TEST_ASSERT(got && !RAY_IS_ERR(got), "join execution");
    TEST_ASSERT(ray_join_nullfree_keys == before,
                "a null SYM key cell must block the null-free path");

    ray_release(got);
    ray_release(lt);
    ray_release(rt);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* I64 keys: the HAS_NULLS bit decides. */
static test_result_t test_jb_nf_i64_flag_decides(void) {
    ray_heap_init();
    (void)ray_sym_init();

    static const int64_t lv[] = { 1, 2, 3, 4 };
    static const int64_t rv[] = { 2, 3, 9 };

    ray_t* lt_clean = jb_table1_null("lk", lv, 4, -1);
    ray_t* rt       = jb_table1_null("rk", rv, 3, -1);
    uint64_t before = ray_join_nullfree_keys;
    ray_t* got = jb_inner_join(lt_clean, "lk", rt, "rk");
    TEST_ASSERT(got && !RAY_IS_ERR(got), "clean join execution");
    TEST_ASSERT(ray_join_nullfree_keys > before,
                "HAS_NULLS-clear I64 keys must take the null-free path");
    ray_release(got);
    ray_release(lt_clean);

    ray_t* lt_null = jb_table1_null("lk", lv, 4, 1);
    TEST_ASSERT_TRUE(ray_table_get_col_idx(lt_null, 0)->attrs & RAY_ATTR_HAS_NULLS);
    before = ray_join_nullfree_keys;
    got = jb_inner_join(lt_null, "lk", rt, "rk");
    TEST_ASSERT(got && !RAY_IS_ERR(got), "nullable join execution");
    TEST_ASSERT(ray_join_nullfree_keys == before,
                "a HAS_NULLS I64 key column must block the null-free path");

    ray_release(got);
    ray_release(lt_null);
    ray_release(rt);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* The null-free path must not change any answer: run every join type, at
 * both the chained and the radix size, with and without null keys, against
 * the forced null-aware oracle. */
static test_result_t test_jb_nf_differential(void) {
    ray_heap_init();
    (void)ray_sym_init();

    const int64_t sizes[] = { 64, RAY_PARALLEL_THRESHOLD + 5000 };
    const uint8_t types[] = { 0, 1, 2 };
    test_result_t result = (test_result_t){ TEST_PASS, NULL };

    for (size_t s = 0; s < sizeof sizes / sizeof *sizes && result.status == TEST_PASS; s++) {
        int64_t n = sizes[s];
        int64_t* lv = malloc((size_t)n * sizeof(*lv));
        int64_t* rv = malloc((size_t)n * sizeof(*rv));
        if (!lv || !rv) { free(lv); free(rv); ray_sym_destroy(); ray_heap_destroy();
                          return (test_result_t){ TEST_FAIL, "malloc" }; }
        for (int64_t i = 0; i < n; i++) { lv[i] = i % (n / 4 + 1); rv[i] = i % (n / 3 + 1); }

        for (int nulls = 0; nulls < 2 && result.status == TEST_PASS; nulls++) {
            ray_t* lt = jb_table1_null("lk", lv, n, nulls ? n / 2 : -1);
            ray_t* rt = jb_table1_null("rk", rv, n, nulls ? n / 3 : -1);

            for (size_t t = 0; t < sizeof types / sizeof *types && result.status == TEST_PASS; t++) {
                ray_join_force_null_checks = true;
                ray_t* oracle = jb_join(lt, "lk", rt, "rk", types[t]);
                ray_join_force_null_checks = false;
                ray_t* fast = jb_join(lt, "lk", rt, "rk", types[t]);

                if (!oracle || RAY_IS_ERR(oracle) || !fast || RAY_IS_ERR(fast)) {
                    result = (test_result_t){ TEST_FAIL, "differential join execution" };
                } else {
                    result = jb_results_equal(fast, oracle);
                }
                ray_release(oracle);
                ray_release(fast);
            }
            ray_release(lt);
            ray_release(rt);
        }
        free(lv);
        free(rv);
    }

    ray_join_force_null_checks = false;
    ray_sym_destroy();
    ray_heap_destroy();
    return result;
}

/* A radix join of more than 1M pairs copies its partitions' pairs into
 * the output over the pool, each partition at its offset; a left join whose
 * mapping is the identity past its first 65536 rows checks the rest over
 * the pool.  1.5M left rows: against 100000 unique right keys (the radix
 * path) the inner join's rows equal the forced-chained oracle's, and
 * against 8000 even keys (the chained path, every left row once, in order)
 * the left join's equal the oracle with the null checks forced.  Each
 * pooled step ran once. */
static int jb_profile_ticks(const char* msg) {
    int n = 0;
    for (int32_t i = 0; i < g_ray_profile.n; i++)
        if (g_ray_profile.spans[i].msg && !strcmp(g_ray_profile.spans[i].msg, msg)) n++;
    return n;
}

/* The pooled steps run at 4 workers whatever the host's cpus (a host of
 * one would not dispatch): jb_pool_pin swaps the pool for one of 4 and
 * returns the size to restore, 0 when it could not; jb_pool_restore puts
 * that size back. */
static uint32_t jb_pool_pin(void) {
    ray_pool_t* p = ray_pool_get();
    uint32_t cores = p ? ray_pool_total_workers(p) : 1;
    ray_pool_destroy();
    if (ray_pool_init_total(4) == RAY_OK) return cores;
    (void)ray_pool_init_total(cores);
    return 0;
}

static bool jb_pool_restore(uint32_t cores) {
    ray_pool_destroy();
    return ray_pool_init_total(cores) == RAY_OK;
}

static test_result_t test_jb_pool_consolidate_identity(void) {
    ray_heap_init();
    (void)ray_sym_init();
    uint32_t cores = jb_pool_pin();
    if (!cores) {
        ray_sym_destroy();
        ray_heap_destroy();
        return (test_result_t){ TEST_FAIL, "no pool of 4 workers" };
    }
    const int64_t n = 1500000;
    ray_t* lh = ray_alloc((size_t)n * sizeof(int64_t));
    ray_t* rh = ray_alloc((size_t)100000 * sizeof(int64_t));
    int64_t* lv = (int64_t*)ray_data(lh);
    int64_t* rv = (int64_t*)ray_data(rh);
    for (int64_t i = 0; i < n; i++) lv[i] = (i * 7) % 100000;
    for (int64_t i = 0; i < 100000; i++) rv[i] = i;
    ray_t* lt = jb_table1("lk", lv, n);
    ray_t* rt = jb_table1("rk", rv, 100000);
    for (int64_t i = 0; i < 8000; i++) rv[i] = 2 * i;
    /* a duplicate key no left row holds: not a lookup (distinct right
     * keys), yet every left row is one pair, in order */
    rv[7998] = rv[7999] = -5;
    ray_t* rt2 = jb_table1("rk", rv, 8000);

    g_ray_profile.active = true;
    g_ray_profile.n = 0;
    ray_t* fast = jb_join(lt, "lk", rt, "rk", 0);
    int consolidated = jb_profile_ticks("join: consolidated pairs over the pool");
    g_ray_profile.n = 0;
    ray_t* left = jb_join(lt, "lk", rt2, "rk", 1);
    int identity = jb_profile_ticks("join: left identity checked over the pool");
    g_ray_profile.active = false;
    g_ray_profile.n = 0;

    ray_join_force_dup_fallback = true;
    ray_t* oracle = jb_join(lt, "lk", rt, "rk", 0);
    ray_join_force_dup_fallback = false;
    ray_join_force_null_checks = true;
    ray_t* left_oracle = jb_join(lt, "lk", rt2, "rk", 1);
    ray_join_force_null_checks = false;

    test_result_t result = (test_result_t){ TEST_PASS, NULL };
    if (!fast || RAY_IS_ERR(fast) || !oracle || RAY_IS_ERR(oracle) ||
        !left || RAY_IS_ERR(left) || !left_oracle || RAY_IS_ERR(left_oracle))
        result = (test_result_t){ TEST_FAIL, "join execution" };
    else if (consolidated != 1 || identity != 1)
        result = (test_result_t){ TEST_FAIL, "a pooled join step did not run once" };
    else if (ray_table_nrows(fast) != n || ray_table_nrows(left) != n)
        result = (test_result_t){ TEST_FAIL, "join row count" };
    else {
        result = jb_results_equal(fast, oracle);
        if (result.status == TEST_PASS) result = jb_results_equal(left, left_oracle);
    }
    if (fast && !RAY_IS_ERR(fast)) ray_release(fast);
    if (oracle && !RAY_IS_ERR(oracle)) ray_release(oracle);
    if (left && !RAY_IS_ERR(left)) ray_release(left);
    if (left_oracle && !RAY_IS_ERR(left_oracle)) ray_release(left_oracle);
    ray_release(lt); ray_release(rt); ray_release(rt2);
    ray_free(lh); ray_free(rh);
    if (!jb_pool_restore(cores) && result.status == TEST_PASS)
        result = (test_result_t){ TEST_FAIL, "pool restore" };
    ray_sym_destroy();
    ray_heap_destroy();
    return result;
}

/* The radix join keeps row order within a partition, so a left join whose
 * left rows come in blocks of one key each lists the block of the lowest
 * partition first: the identity over the first 65536 rows when that is the
 * first block, and past them a different order when the later blocks'
 * partitions are not in their row order.  Three blocks of 400000 rows
 * against 100000 unique right keys, over key triples until both outcomes of
 * the pooled check have been seen: each join's rows equal the forced-
 * chained oracle's. */
static test_result_t test_jb_pool_identity_differs(void) {
    ray_heap_init();
    (void)ray_sym_init();
    uint32_t cores = jb_pool_pin();
    if (!cores) {
        ray_sym_destroy();
        ray_heap_destroy();
        return (test_result_t){ TEST_FAIL, "no pool of 4 workers" };
    }
    const int64_t n = 1200000, blk = 400000;
    ray_t* lh = ray_alloc((size_t)n * sizeof(int64_t));
    ray_t* rh = ray_alloc((size_t)100000 * sizeof(int64_t));
    int64_t* lv = (int64_t*)ray_data(lh);
    int64_t* rv = (int64_t*)ray_data(rh);
    for (int64_t i = 0; i < 100000; i++) rv[i] = i;
    ray_t* rt = jb_table1("rk", rv, 100000);
    int same = 0, differs = 0;
    test_result_t result = (test_result_t){ TEST_PASS, NULL };
    for (int64_t t = 0; t < 48 && result.status == TEST_PASS && !(same && differs); t++) {
        for (int64_t i = 0; i < n; i++) lv[i] = (t * 7919 + (i / blk) * 104729) % 100000;
        ray_t* lt = jb_table1("lk", lv, n);
        g_ray_profile.active = true;
        g_ray_profile.n = 0;
        ray_t* got = jb_join(lt, "lk", rt, "rk", 1);
        int checked = jb_profile_ticks("join: left identity checked over the pool");
        int diff = jb_profile_ticks("join: left identity differs past its first rows");
        g_ray_profile.active = false;
        g_ray_profile.n = 0;
        ray_join_force_dup_fallback = true;
        ray_t* oracle = jb_join(lt, "lk", rt, "rk", 1);
        ray_join_force_dup_fallback = false;
        if (!got || RAY_IS_ERR(got) || !oracle || RAY_IS_ERR(oracle))
            result = (test_result_t){ TEST_FAIL, "join execution" };
        else
            result = jb_results_equal(got, oracle);
        if (checked) { if (diff) differs++; else same++; }
        if (got && !RAY_IS_ERR(got)) ray_release(got);
        if (oracle && !RAY_IS_ERR(oracle)) ray_release(oracle);
        ray_release(lt);
    }
    if (result.status == TEST_PASS && !(same && differs))
        result = (test_result_t){ TEST_FAIL, "the pooled identity check did not see both outcomes" };
    ray_release(rt);
    ray_free(lh); ray_free(rh);
    if (!jb_pool_restore(cores) && result.status == TEST_PASS)
        result = (test_result_t){ TEST_FAIL, "pool restore" };
    ray_sym_destroy();
    ray_heap_destroy();
    return result;
}

/* Identity LEFT gathers must retain ownership and fall back on expansion. */
static test_result_t test_jb_left_identity(void) {
    ray_heap_init();
    (void)ray_sym_init();
    const int64_t keys[] = {1, 2, 3};
    const int64_t rhs[] = {1, 3};
    ray_t* lt = jb_table1("lk", keys, 3);
    ray_t* rt = jb_table1("rk", rhs, 2);
    ray_t* payload = ray_vec_from_raw(RAY_I64, keys, 3);
    ray_vec_set_null(payload, 1, true);
    lt = ray_table_add_col(lt, ray_sym_intern("payload", 7), payload);
    ray_release(payload);
    ray_t* strings = ray_vec_new(RAY_STR, 3);
    strings = ray_str_vec_append(strings, "alpha", 5);
    strings = ray_str_vec_append(strings, "beta", 4);
    strings = ray_str_vec_append(strings, "gamma", 5);
    lt = ray_table_add_col(lt, ray_sym_intern("strings", 7), strings);
    ray_release(strings);
    ray_t* got = jb_join(lt, "lk", rt, "rk", 1);
    TEST_ASSERT(got && !RAY_IS_ERR(got), "identity left join");
    ray_t* src = ray_table_col_idx(lt, 1);
    ray_t* out = ray_table_col_idx(got, 1);
    TEST_ASSERT(out == src, "identity left output shares its source");
    TEST_ASSERT(ray_vec_is_null(out, 1), "shared null metadata");
    ray_retain(out);
    int64_t value = 99;
    ray_t* changed = ray_vec_set(out, 0, &value);
    TEST_ASSERT(changed && !RAY_IS_ERR(changed), "copy on write");
    TEST_ASSERT(changed != src, "mutation detaches shared output");
    TEST_ASSERT(*(int64_t*)ray_vec_get(src, 0) == 1, "source remains unchanged");
    ray_release(changed);
    ray_release(lt);
    TEST_ASSERT(*(int64_t*)ray_vec_get(out, 2) == 3, "output survives source release");
    ray_t* out_strings = ray_table_col_idx(got, 2);
    size_t str_len = 0;
    const char* str = ray_str_vec_get(out_strings, 2, &str_len);
    TEST_ASSERT(str && str_len == 5 && memcmp(str, "gamma", 5) == 0,
                "shared string pool survives source release");
    ray_release(got);
    ray_release(rt);

    const int64_t duplicates[] = {1, 1, 3};
    lt = jb_table1("lk", keys, 3);
    rt = jb_table1("rk", duplicates, 3);
    got = jb_join(lt, "lk", rt, "rk", 1);
    TEST_ASSERT(got && !RAY_IS_ERR(got), "duplicate left join");
    TEST_ASSERT(ray_table_nrows(got) == 4, "duplicates expand rows");
    TEST_ASSERT(ray_table_col_idx(got, 0) != ray_table_col_idx(lt, 0),
                "expanded output must gather");
    ray_release(got);
    ray_release(lt);
    ray_release(rt);

    const int64_t n = RAY_PARALLEL_THRESHOLD + 5000;
    int64_t* large_keys = malloc((size_t)n * sizeof(*large_keys));
    TEST_ASSERT(large_keys, "large identity fixture allocation");
    for (int64_t i = 0; i < n; i++) large_keys[i] = i;
    lt = jb_table1("lk", large_keys, n);
    /* Keep the build side below radix dispatch: radix partitioning may
     * reorder pairs and must fail the explicit identity check. */
    rt = jb_table1("rk", large_keys, 3);
    free(large_keys);
    got = jb_join(lt, "lk", rt, "rk", 1);
    TEST_ASSERT(got && !RAY_IS_ERR(got), "large identity left join");
    TEST_ASSERT(ray_table_nrows(got) == n, "large identity row count");
    TEST_ASSERT(ray_table_col_idx(got, 0) == ray_table_col_idx(lt, 0),
                "large identity shares its source");
    TEST_ASSERT(*(int64_t*)ray_vec_get(ray_table_col_idx(got, 0), n - 1) == n - 1,
                "large identity preserves final row");
    ray_release(got);
    ray_release(lt);
    ray_release(rt);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Slice-header COW does not detach the underlying parent payload. */
static test_result_t test_jb_left_identity_slice(void) {
    ray_heap_init();
    (void)ray_sym_init();
    const int64_t keys[] = {1, 2};
    const int64_t values[] = {10, 20, 30, 40};
    ray_t* lt = jb_table1("lk", keys, 2);
    ray_t* rt = jb_table1("rk", keys, 2);
    ray_t* parent = ray_vec_from_raw(RAY_I64, values, 4);
    ray_t* slice = ray_vec_slice(parent, 1, 2);
    TEST_ASSERT(slice && !RAY_IS_ERR(slice), "slice fixture");
    lt = ray_table_add_col(lt, ray_sym_intern("payload", 7), slice);
    ray_release(slice);
    ray_t* got = jb_join(lt, "lk", rt, "rk", 1);
    TEST_ASSERT(got && !RAY_IS_ERR(got), "identity join with slice payload");
    ray_t* src = ray_table_col_idx(lt, 1);
    ray_t* out = ray_table_col_idx(got, 1);
    ray_retain(out);
    int64_t value = 99;
    ray_t* changed = ray_vec_set(out, 0, &value);
    TEST_ASSERT(changed && !RAY_IS_ERR(changed), "owned output mutation");
    TEST_ASSERT(*(int64_t*)ray_vec_get(changed, 0) == 99, "changed value");
    TEST_ASSERT(*(int64_t*)ray_vec_get(src, 0) == 20, "source slice unchanged");
    TEST_ASSERT(*(int64_t*)ray_vec_get(out, 0) == 20, "original join unchanged");
    for (int64_t i = 0; i < 4; i++)
        TEST_ASSERT(*(int64_t*)ray_vec_get(parent, i) == values[i],
                    "source parent unchanged");
    TEST_ASSERT(!(out->attrs & RAY_ATTR_SLICE), "slice output is gathered");
    TEST_ASSERT(ray_table_col_idx(got, 0) == ray_table_col_idx(lt, 0),
                "ordinary column still shares in mixed representation table");
    ray_release(changed);
    ray_release(lt);
    ray_release(parent);
    TEST_ASSERT(*(int64_t*)ray_vec_get(out, 1) == 30, "gathered slice lifetime");
    ray_release(got);
    ray_release(rt);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Equal cardinality cannot prove identity: radix output is partition ordered. */
static test_result_t test_jb_left_identity_radix(void) {
    ray_heap_init();
    (void)ray_sym_init();
    const int64_t n = RAY_PARALLEL_THRESHOLD + 5000;
    int64_t* keys = malloc((size_t)n * sizeof(*keys));
    int64_t* values = malloc((size_t)n * sizeof(*values));
    TEST_ASSERT(keys && values, "radix fixture allocation");
    for (int64_t i = 0; i < n; i++) { keys[i] = i; values[i] = 7 * i + 11; }
    ray_t* lt = jb_table1("lk", keys, n);
    ray_t* rt = jb_table1("rk", keys, n);
    ray_t* right_ids = ray_vec_from_raw(RAY_I64, keys, n);
    rt = ray_table_add_col(rt, ray_sym_intern("right_id", 8), right_ids);
    ray_release(right_ids);
    ray_t* payload = ray_vec_from_raw(RAY_I64, values, n);
    lt = ray_table_add_col(lt, ray_sym_intern("payload", 7), payload);
    ray_release(payload);
    free(keys);
    free(values);
    ray_t* got = jb_join(lt, "lk", rt, "rk", 1);
    TEST_ASSERT(got && !RAY_IS_ERR(got), "radix left join");
    TEST_ASSERT(ray_table_nrows(got) == n, "equal output cardinality");
    ray_t* out_key = ray_table_col_idx(got, 0);
    ray_t* out_value = ray_table_col_idx(got, 1);
    ray_t* out_right_id = ray_table_col_idx(got, 2);
    uint8_t* seen = calloc((size_t)n, 1);
    TEST_ASSERT(seen, "radix membership allocation");
    bool reordered = false;
    for (int64_t i = 0; i < n; i++) {
        int64_t key = *(int64_t*)ray_vec_get(out_key, i);
        TEST_ASSERT(key >= 0 && key < n && !seen[key], "unique output key");
        seen[key] = 1;
        reordered |= key != i;
        TEST_ASSERT(*(int64_t*)ray_vec_get(out_right_id, i) == key,
                    "left and right payloads remain matched after reorder");
        TEST_ASSERT(*(int64_t*)ray_vec_get(out_value, i) == 7 * key + 11,
                    "payload follows its original row through radix reorder");
    }
    free(seen);
    TEST_ASSERT(reordered, "fixture exercises a nonidentity radix mapping");
    TEST_ASSERT(out_key != ray_table_col_idx(lt, 0), "reordered keys gathered");
    TEST_ASSERT(out_value != ray_table_col_idx(lt, 1), "reordered payload gathered");
    for (int64_t i = 0; i < n; i++) {
        TEST_ASSERT(*(int64_t*)ray_vec_get(ray_table_col_idx(lt, 0), i) == i,
                    "source keys unchanged");
        TEST_ASSERT(*(int64_t*)ray_vec_get(ray_table_col_idx(lt, 1), i) == 7 * i + 11,
                    "source payload unchanged");
    }
    ray_release(got);
    ray_release(lt);
    ray_release(rt);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ── Left join over distinct right keys: the lookup ────────────────────────
 * Each left row meets at most one right row, so the join answers without
 * pair arrays (ray_join_left_lookups counts it).  The answer is checked
 * against a nested-loop oracle over the inputs: every right column's cell
 * is the matched row's (its nulls kept) or, for a row with no match, a
 * null (a 0 for BOOL, which has no null); a null key meets the null key. */
enum { JB_LK_N = 20000, JB_LK_R = 11 };

/* The right row the oracle pairs left row i with, -1 for none. */
static int64_t jb_lk_oracle(ray_t* lk, int64_t i, ray_t* rk) {
    bool ln = ray_vec_is_null(lk, i);
    int64_t lv = ((const int64_t*)ray_data(lk))[i];
    for (int64_t j = 0; j < rk->len; j++) {
        bool rn = ray_vec_is_null(rk, j);
        if (ln ? rn : (!rn && ((const int64_t*)ray_data(rk))[j] == lv)) return j;
    }
    return -1;
}

static test_result_t test_jb_left_lookup(void) {
    ray_heap_init();
    (void)ray_sym_init();
    static int64_t lkv[JB_LK_N], pay[JB_LK_N];
    for (int64_t i = 0; i < JB_LK_N; i++) { lkv[i] = (i * 7) % 13 - 1; pay[i] = 3 * i; }
    ray_t* lt = jb_table1("lk", lkv, JB_LK_N);
    ray_t* lk = ray_table_col_idx(lt, 0);
    for (int64_t i = 5; i < JB_LK_N; i += 997) ray_vec_set_null(lk, i, true);
    ray_t* pv = ray_vec_from_raw(RAY_I64, pay, JB_LK_N);
    lt = ray_table_add_col(lt, ray_sym_intern("pay", 3), pv);
    ray_release(pv);

    /* keys 0..9 and a null; every value column but rb and rh holds a null */
    static const int64_t rkv[JB_LK_R] = { 9, 0, 4, 1, 7, 2, 0, 3, 8, 5, 6 };
    static const double rfv[JB_LK_R] = { 0.5, 1.5, -2.0, 3.25, 4.0, 5.5, 6.0, 7.75, 8.0, 9.5, 10.0 };
    static const int64_t riv[JB_LK_R] = { 90, 0, 40, 10, 70, 20, 99, 30, 80, 50, 60 };
    static const uint8_t rbv[JB_LK_R] = { 1, 0, 1, 1, 0, 1, 1, 0, 0, 1, 1 };
    static const int16_t rhv[JB_LK_R] = { -9, 0, -4, -1, -7, -2, 11, -3, -8, -5, -6 };
    static const char* const rsv[JB_LK_R] = { "nine", "zero", "four", "", "seven", "two", "null", "three", "eight", "five", "six" };
    static const char* const rtv[JB_LK_R] = { "s9", "s0", "", "s1", "s7", "s2", "sn", "s3", "s8", "s5", "a longer string six" };
    ray_t* rt = jb_table1("rk", rkv, JB_LK_R);
    ray_vec_set_null(ray_table_col_idx(rt, 0), 6, true);
    ray_t* rf = ray_vec_from_raw(RAY_F64, rfv, JB_LK_R); ray_vec_set_null(rf, 2, true);
    ray_t* ri = ray_vec_from_raw(RAY_I64, riv, JB_LK_R); ray_vec_set_null(ri, 4, true);
    ray_t* rb = ray_vec_from_raw(RAY_BOOL, rbv, JB_LK_R);
    ray_t* rh = ray_vec_from_raw(RAY_I16, rhv, JB_LK_R);
    ray_t* rstab = jb_sym_table1("rs", rsv, JB_LK_R);
    ray_t* rs = ray_table_col_idx(rstab, 0);
    ray_t* rstr = ray_vec_new(RAY_STR, JB_LK_R);
    for (int64_t j = 0; j < JB_LK_R; j++) rstr = ray_str_vec_append(rstr, rtv[j], strlen(rtv[j]));
    rt = ray_table_add_col(rt, ray_sym_intern("rf", 2), rf);
    rt = ray_table_add_col(rt, ray_sym_intern("ri", 2), ri);
    rt = ray_table_add_col(rt, ray_sym_intern("rb", 2), rb);
    rt = ray_table_add_col(rt, ray_sym_intern("rh", 2), rh);
    rt = ray_table_add_col(rt, ray_sym_intern("rs", 2), rs);
    rt = ray_table_add_col(rt, ray_sym_intern("rstr", 4), rstr);
    ray_release(rf); ray_release(ri); ray_release(rb); ray_release(rh); ray_release(rstr);
    ray_release(rstab);

    uint64_t before = ray_join_left_lookups;
    ray_t* got = jb_join(lt, "lk", rt, "rk", 1);
    TEST_ASSERT(got && !RAY_IS_ERR(got), "left join over distinct right keys");
    TEST_ASSERT(ray_join_left_lookups == before + 1, "the join ran as a lookup");
    TEST_ASSERT_EQ_I(ray_table_nrows(got), JB_LK_N);
    TEST_ASSERT_EQ_I(ray_table_ncols(got), 8);
    TEST_ASSERT(ray_table_col_idx(got, 0) == ray_table_col_idx(lt, 0), "left key column shared");
    TEST_ASSERT(ray_table_col_idx(got, 1) == ray_table_col_idx(lt, 1), "left payload shared");
    static const char* const names[] = { "lk", "pay", "rf", "ri", "rb", "rh", "rs", "rstr" };
    for (int64_t c = 0; c < 8; c++)
        TEST_ASSERT(ray_table_col_name(got, c) == ray_sym_intern(names[c], strlen(names[c])), "column order");

    ray_t* rkc = ray_table_col_idx(rt, 0);
    bool nulls[6] = { false };
    int64_t misses = 0;
    for (int64_t i = 0; i < JB_LK_N; i++) {
        int64_t j = jb_lk_oracle(lk, i, rkc);
        misses += j < 0;
        for (int64_t c = 2; c < 8; c++) {
            ray_t* src = ray_table_col_idx(rt, c - 1);
            ray_t* out = ray_table_col_idx(got, c);
            bool want_null = src->type != RAY_BOOL && (j < 0 || ray_vec_is_null(src, j));
            nulls[c - 2] |= want_null;
            TEST_ASSERT(ray_vec_is_null(out, i) == want_null, "null cell as the oracle's");
            if (want_null) continue;
            switch (src->type) {
            case RAY_F64:
                TEST_ASSERT(((double*)ray_data(out))[i] == ((double*)ray_data(src))[j], "F64 cell");
                break;
            case RAY_I64:
                TEST_ASSERT(((int64_t*)ray_data(out))[i] == ((int64_t*)ray_data(src))[j], "I64 cell");
                break;
            case RAY_BOOL:
                TEST_ASSERT(((uint8_t*)ray_data(out))[i] == (j < 0 ? 0 : ((uint8_t*)ray_data(src))[j]), "BOOL cell");
                break;
            case RAY_I16:
                TEST_ASSERT(((int16_t*)ray_data(out))[i] == ((int16_t*)ray_data(src))[j], "I16 cell");
                break;
            case RAY_SYM:
                TEST_ASSERT(ray_read_sym(ray_data(out), i, RAY_SYM, out->attrs) ==
                            ray_read_sym(ray_data(src), j, RAY_SYM, src->attrs), "SYM cell");
                break;
            default: {
                size_t a = 0, b = 0;
                const char* pa = ray_str_vec_get(out, i, &a);
                const char* pb = ray_str_vec_get(src, j, &b);
                TEST_ASSERT(a == b && memcmp(pa, pb, a) == 0, "STR cell");
            }
            }
        }
    }
    TEST_ASSERT(misses > 0 && misses < JB_LK_N, "fixture has matched and unmatched rows");
    for (int64_t c = 2; c < 8; c++) {
        ray_t* out = ray_table_col_idx(got, c);
        if (out->type == RAY_SYM || out->type == RAY_STR) continue;   /* nulls in the payload */
        TEST_ASSERT(!!(out->attrs & RAY_ATTR_HAS_NULLS) == nulls[c - 2], "HAS_NULLS iff a null cell");
    }
    ray_release(got);

    /* every left row matched: a null only where the right cell is one */
    /* every right row but 2 and 6; row 4's ri is its one null cell */
    static const int64_t pick[6] = { 0, 1, 3, 4, 8, 9 };
    static int64_t lk2[JB_LK_N];
    for (int64_t i = 0; i < JB_LK_N; i++) lk2[i] = rkv[pick[(i * 5) % 6]];
    ray_t* lt2 = jb_table1("lk", lk2, JB_LK_N);
    before = ray_join_left_lookups;
    got = jb_join(lt2, "lk", rt, "rk", 1);
    TEST_ASSERT(got && !RAY_IS_ERR(got), "all-matched lookup");
    TEST_ASSERT(ray_join_left_lookups == before + 1, "all-matched join ran as a lookup");
    for (int64_t i = 0; i < JB_LK_N; i++) {
        int64_t j = pick[(i * 5) % 6];
        TEST_ASSERT(ray_vec_is_null(ray_table_col_idx(got, 2), i) == (j == 4), "a right null cell stays null");
        if (j != 4)
            TEST_ASSERT(((int64_t*)ray_data(ray_table_col_idx(got, 2)))[i] == riv[j], "matched I64 cell");
        TEST_ASSERT(((int16_t*)ray_data(ray_table_col_idx(got, 4)))[i] == rhv[j], "matched I16 cell");
    }
    TEST_ASSERT(ray_table_col_idx(got, 2)->attrs & RAY_ATTR_HAS_NULLS, "a right null cell gathered: HAS_NULLS");
    TEST_ASSERT(!(ray_table_col_idx(got, 4)->attrs & RAY_ATTR_HAS_NULLS), "no null written, no HAS_NULLS");
    ray_release(got);
    ray_release(lt2);

    /* a duplicate right key keeps the pair path: every pair is a row */
    static const int64_t dupk[3] = { 1, 2, 1 };
    ray_t* rd = jb_table1("rk", dupk, 3);
    ray_t* rdv = ray_vec_from_raw(RAY_I64, dupk, 3);
    rd = ray_table_add_col(rd, ray_sym_intern("rv", 2), rdv);
    ray_release(rdv);
    before = ray_join_left_lookups;
    got = jb_join(lt, "lk", rd, "rk", 1);
    TEST_ASSERT(got && !RAY_IS_ERR(got), "left join over a duplicate right key");
    TEST_ASSERT(ray_join_left_lookups == before, "duplicate right keys take the pair path");
    int64_t want = 0;
    for (int64_t i = 0; i < JB_LK_N; i++)
        want += !ray_vec_is_null(lk, i) && lkv[i] == 1 ? 2 : 1;
    TEST_ASSERT_EQ_I(ray_table_nrows(got), want);
    ray_release(got);
    ray_release(rd);

    ray_release(lt);
    ray_release(rt);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ── Entry table ─────────────────────────────────────────────────────────── */

/* The lookup runs when its left rows are at least its right rows and its
 * cell tables (per right payload column, right_rows + 1 cells and as many
 * null bytes, all alive together) take no more bytes than the pair path's
 * two 8-byte row numbers a left row.  65536 left rows against 65536
 * distinct right keys: one I64 payload column is 65537 * 9 bytes, under
 * 16 * 65536, and is a lookup; two are past it and take the pairs, as do
 * 32 (an equal-cardinality wide right side).  The answers: column z<k> is
 * key + k on every row.  Then 49152 left rows against the same right side
 * with its one column: under the byte bound, yet fewer left rows than
 * right ones, so the pairs. */
static test_result_t test_jb_left_lookup_scratch(void) {
    ray_heap_init();
    (void)ray_sym_init();
    enum { N = 65536 };
    static int64_t kv[N], zv[N];
    for (int64_t i = 0; i < N; i++) kv[i] = (i * 40503) % N;   /* a permutation */
    ray_t* lt = jb_table1("lk", kv, N);
    for (int64_t i = 0; i < N; i++) kv[i] = i;
    static const struct { int cols; uint64_t lookups; } cases[] = { { 1, 1 }, { 2, 0 }, { 32, 0 } };
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        ray_t* rt = jb_table1("rk", kv, N);
        for (int k = 0; k < cases[c].cols; k++) {
            for (int64_t i = 0; i < N; i++) zv[i] = i + k;
            ray_t* z = ray_vec_from_raw(RAY_I64, zv, N);
            char name[16];
            snprintf(name, sizeof name, "z%d", k);
            rt = ray_table_add_col(rt, ray_sym_intern(name, strlen(name)), z);
            ray_release(z);
        }
        uint64_t before = ray_join_left_lookups;
        ray_t* got = jb_join(lt, "lk", rt, "rk", 1);
        TEST_ASSERT(got && !RAY_IS_ERR(got), "left join");
        TEST_ASSERT_FMT(ray_join_left_lookups - before == cases[c].lookups, "%d payload columns: %llu lookups",
                        cases[c].cols, (unsigned long long)(ray_join_left_lookups - before));
        TEST_ASSERT_EQ_I(ray_table_nrows(got), N);
        TEST_ASSERT_EQ_I(ray_table_ncols(got), 1 + cases[c].cols);
        const int64_t* lk = (const int64_t*)ray_data(ray_table_col_idx(lt, 0));
        for (int k = 0; k < cases[c].cols; k++) {
            ray_t* z = ray_table_col_idx(got, 1 + k);
            TEST_ASSERT(!(z->attrs & RAY_ATTR_HAS_NULLS), "every left row matched");
            for (int64_t i = 0; i < N; i++)
                TEST_ASSERT(((const int64_t*)ray_data(z))[i] == lk[i] + k, "z<k> is key + k");
        }
        ray_release(got);
        ray_release(rt);
    }
    ray_t* rt = jb_table1("rk", kv, N);
    for (int64_t i = 0; i < N; i++) zv[i] = i;
    ray_t* z = ray_vec_from_raw(RAY_I64, zv, N);
    rt = ray_table_add_col(rt, ray_sym_intern("z0", 2), z);
    ray_release(z);
    ray_t* lt3 = jb_table1("lk", kv, 3 * N / 4);
    uint64_t before = ray_join_left_lookups;
    ray_t* got = jb_join(lt3, "lk", rt, "rk", 1);
    TEST_ASSERT(got && !RAY_IS_ERR(got), "left join, fewer left rows");
    TEST_ASSERT(ray_join_left_lookups == before, "fewer left rows than right ones take the pairs");
    TEST_ASSERT_EQ_I(ray_table_nrows(got), 3 * N / 4);
    for (int64_t i = 0; i < 3 * N / 4; i++)
        TEST_ASSERT(((const int64_t*)ray_data(ray_table_col_idx(got, 1)))[i] == i, "z0 is the key");
    ray_release(got);
    ray_release(lt3);
    ray_release(rt);
    ray_release(lt);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

const test_entry_t join_buildside_entries[] = {
    { "join_buildside/left_identity_slice", test_jb_left_identity_slice, NULL, NULL },
    { "join_buildside/left_identity_radix", test_jb_left_identity_radix, NULL, NULL },
    { "join_buildside/left_identity", test_jb_left_identity, NULL, NULL },
    { "join_buildside/force_fallback_ordinary", test_jb_force_fallback_ordinary, NULL, NULL },
    { "join_buildside/auto_fallback_dup", test_jb_auto_fallback_dup, NULL, NULL },
    { "join_buildside/baseline_radix_inner", test_jb_baseline_radix_inner, NULL, NULL },
    { "join_buildside/swap_inner_matches", test_jb_swap_inner_matches, NULL, NULL },
    { "join_buildside/many_to_many", test_jb_many_to_many, NULL, NULL },
    { "join_buildside/no_matches", test_jb_no_matches, NULL, NULL },
    { "join_buildside/all_match", test_jb_all_match, NULL, NULL },
    { "join_buildside/null_keys", test_jb_null_keys, NULL, NULL },
    { "join_buildside/near_equal_no_swap", test_jb_near_equal_no_swap, NULL, NULL },
    { "join_buildside/multi_key", test_jb_multi_key, NULL, NULL },
    { "join_buildside/left_bigger_no_swap", test_jb_left_bigger_no_swap, NULL, NULL },
    { "join_buildside/dup_left_join", test_jb_dup_left_join, NULL, NULL },
    { "join_buildside/dup_full_join", test_jb_dup_full_join, NULL, NULL },
    { "join_buildside/dup_inner_no_swap", test_jb_dup_inner_no_swap, NULL, NULL },
    { "join_buildside/no_trip_low_dup", test_jb_no_trip_low_dup, NULL, NULL },
    { "join_buildside/trip_boundary", test_jb_trip_boundary, NULL, NULL },
    { "join_buildside/not_sticky", test_jb_not_sticky, NULL, NULL },
    { "join_buildside/mixed_type_radix", test_jb_mixed_type_radix, NULL, NULL },
    { "join_buildside/null_run_upfront_fallback", test_jb_null_run_upfront_fallback, NULL, NULL },
    { "join_buildside/nf_sym_keys_prove", test_jb_nf_sym_keys_prove, NULL, NULL },
    { "join_buildside/nf_sym_null_blocks", test_jb_nf_sym_null_blocks, NULL, NULL },
    { "join_buildside/nf_i64_flag_decides", test_jb_nf_i64_flag_decides, NULL, NULL },
    { "join_buildside/nf_differential", test_jb_nf_differential, NULL, NULL },
    { "join_buildside/pool_consolidate_identity", test_jb_pool_consolidate_identity, NULL, NULL },
    { "join_buildside/pool_identity_differs", test_jb_pool_identity_differs, NULL, NULL },
    { "join_buildside/left_lookup", test_jb_left_lookup, NULL, NULL },
    { "join_buildside/left_lookup_scratch", test_jb_left_lookup_scratch, NULL, NULL },
    { NULL, NULL, NULL, NULL },
};
