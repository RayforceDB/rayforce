/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.
 *
 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:
 *
 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

/*
 * test_group_extra.c — C-level tests for src/ops/group.c paths that the
 * .rfl harness cannot reach.
 *
 * The rfl `select {agg: (op col) from: T}` without a `by:` clause evaluates
 * each aggregator row-by-row (not through exec_group), so the n_keys==0
 * scalar fast-path in exec_group is only reachable from the C API:
 *
 *   ray_group(g, NULL, 0, agg_ops, agg_ins, n_aggs)
 *
 * Coverage targets:
 *   group.c L1662-1671  scalar_sum_f64_fn (n_keys=0, SUM/AVG, F64, parallel)
 *   group.c L1673-1694  scalar_sum_linear_i64_fn
 *   group.c L1721-1741  scalar_accum_row PROD / FIRST / LAST / MIN / MAX
 *   group.c L2579-2776  entire n_keys=0 scalar fast-path + parallel merge
 *
 * All tests use N=70 000 rows so the pool threshold (65 536) is crossed and
 * sc_n > 1 exercises the merge loops.
 */

#include "test.h"
#include <rayforce.h>
#include "mem/heap.h"
#include "ops/ops.h"
#include "ops/internal.h"
#include "ops/hll.h"
#include "ops/cdfuse.h"
#include "ops/rowsel.h"
#include "table/sym.h"
#include "core/platform.h"  /* ray_thread_stack_bounds, RAY_STACK_SANITIZED */
#include "core/runtime.h"   /* __VM, ray_vm_init: a VM for the small-stack thread */
#include "lang/eval.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#define N 70000  /* > RAY_PARALLEL_THRESHOLD (65536) */

/* --------------------------------------------------------------------------
 * Helpers
 * -------------------------------------------------------------------------- */

/* Build a single-column table with F64 data v[i] = (double)(i+1). */
static ray_t* make_f64_table(const char* col, int64_t n) {
    ray_t* vec = ray_vec_new(RAY_F64, n);
    if (!vec || RAY_IS_ERR(vec)) return NULL;
    vec->len = n;
    double* p = (double*)ray_data(vec);
    for (int64_t i = 0; i < n; i++) p[i] = (double)(i + 1);
    int64_t name = ray_sym_intern(col, (int32_t)strlen(col));
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, name, vec);
    ray_release(vec);
    return tbl;
}

/* Build a single-column table with I64 data v[i] = i+1. */
static ray_t* make_i64_table(const char* col, int64_t n) {
    ray_t* vec = ray_vec_new(RAY_I64, n);
    if (!vec || RAY_IS_ERR(vec)) return NULL;
    vec->len = n;
    int64_t* p = (int64_t*)ray_data(vec);
    for (int64_t i = 0; i < n; i++) p[i] = i + 1;
    int64_t name = ray_sym_intern(col, (int32_t)strlen(col));
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, name, vec);
    ray_release(vec);
    return tbl;
}

/* --------------------------------------------------------------------------
 * Test 1: n_keys=0 SUM/AVG on F64 column (parallel path)
 *
 * Triggers scalar_sum_f64_fn (group.c L1662-1671) because:
 *   - n_keys == 0
 *   - n_aggs == 1, no match_idx, agg_ptrs[0] != NULL
 *   - op == OP_SUM/OP_AVG and type == RAY_F64
 *   - N > 65536 so sc_n > 1 → exercises the merge loop
 *
 * Expected SUM = N*(N+1)/2, AVG = (N+1)/2.
 * -------------------------------------------------------------------------- */
static test_result_t test_scalar_sum_f64_parallel(void) {
    ray_heap_init();
    (void)ray_sym_init();

    ray_t* tbl = make_f64_table("x", N);
    TEST_ASSERT_NOT_NULL(tbl);

    /* ---- SUM ---- */
    ray_graph_t* g = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g);
    ray_op_t* scan = ray_scan(g, "x");
    uint16_t ops[] = { OP_SUM };
    ray_op_t* ins[] = { scan };
    ray_op_t* grp = ray_group(g, NULL, 0, ops, ins, 1);
    TEST_ASSERT_NOT_NULL(grp);

    ray_t* res = ray_execute(g, grp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(res->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(res), 1);
    TEST_ASSERT_EQ_I(ray_table_ncols(res), 1);

    ray_t* col = ray_table_get_col_idx(res, 0);
    TEST_ASSERT_NOT_NULL(col);
    double got_sum = ((double*)ray_data(col))[0];
    double exp_sum = (double)N * (N + 1) / 2.0;
    TEST_ASSERT_EQ_F(got_sum, exp_sum, 1.0);

    ray_release(res);
    ray_graph_free(g);

    /* ---- AVG ---- */
    ray_graph_t* g2 = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g2);
    ray_op_t* scan2 = ray_scan(g2, "x");
    uint16_t ops2[] = { OP_AVG };
    ray_op_t* ins2[] = { scan2 };
    ray_op_t* grp2 = ray_group(g2, NULL, 0, ops2, ins2, 1);
    TEST_ASSERT_NOT_NULL(grp2);

    ray_t* res2 = ray_execute(g2, grp2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res2));
    ray_t* col2 = ray_table_get_col_idx(res2, 0);
    TEST_ASSERT_NOT_NULL(col2);
    double got_avg = ((double*)ray_data(col2))[0];
    double exp_avg = (N + 1.0) / 2.0;
    TEST_ASSERT_EQ_F(got_avg, exp_avg, 1e-3);

    ray_release(res2);
    ray_graph_free(g2);

    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 2: n_keys=0 SUM on a linear integer expression  (parallel path)
 *
 * Triggers scalar_sum_linear_i64_fn (group.c L1673-1694) because:
 *   - n_keys == 0, n_aggs == 1, no match_idx
 *   - op == OP_SUM
 *   - agg input is (x + 1), a linear integer expression
 *     → try_linear_sumavg_input_i64 sets agg_linear[0].enabled
 *   - N > 65536 so sc_n > 1
 *
 * Expected SUM(x+1) = sum(i+2 for i=0..N-1) = N*(N+3)/2.
 * -------------------------------------------------------------------------- */
static test_result_t test_scalar_sum_linear_i64_parallel(void) {
    ray_heap_init();
    (void)ray_sym_init();

    ray_t* tbl = make_i64_table("x", N);
    TEST_ASSERT_NOT_NULL(tbl);

    ray_graph_t* g = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g);
    ray_op_t* scan = ray_scan(g, "x");
    ray_op_t* one  = ray_const_i64(g, 1);
    ray_op_t* expr = ray_add(g, scan, one);

    uint16_t ops[] = { OP_SUM };
    ray_op_t* ins[] = { expr };
    ray_op_t* grp = ray_group(g, NULL, 0, ops, ins, 1);
    TEST_ASSERT_NOT_NULL(grp);

    ray_t* res = ray_execute(g, grp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(res->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(res), 1);

    ray_t* col = ray_table_get_col_idx(res, 0);
    TEST_ASSERT_NOT_NULL(col);
    /* SUM(x+1) where x = 1..N → SUM = N*(N+1)/2 + N */
    int64_t exp = (int64_t)N * (N + 1) / 2 + (int64_t)N;
    int64_t got = ((int64_t*)ray_data(col))[0];
    TEST_ASSERT_EQ_I(got, exp);

    ray_release(res);
    ray_graph_free(g);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 3: n_keys=0 PROD on I64 column (generic scalar_accum_fn path)
 *
 * Triggers scalar_accum_row PROD branch (group.c L1721-1728) and
 * the OP_PROD merge in the parallel merge loop (group.c L2704-2711).
 *
 * A PROD of all N values would overflow, so we use a 2-column table where
 * one column has all 1s (product = 1) — easy to verify.
 * -------------------------------------------------------------------------- */
static test_result_t test_scalar_prod_i64_parallel(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* Build a table with N rows, all values = 1, column name "ones" */
    ray_t* vec = ray_vec_new(RAY_I64, N);
    TEST_ASSERT_NOT_NULL(vec);
    vec->len = N;
    int64_t* p = (int64_t*)ray_data(vec);
    for (int64_t i = 0; i < N; i++) p[i] = 1;

    int64_t cname = ray_sym_intern("ones", 4);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, cname, vec);
    ray_release(vec);
    TEST_ASSERT_NOT_NULL(tbl);

    ray_graph_t* g = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g);
    ray_op_t* scan = ray_scan(g, "ones");
    uint16_t ops[] = { OP_PROD };
    ray_op_t* ins[] = { scan };
    ray_op_t* grp = ray_group(g, NULL, 0, ops, ins, 1);
    TEST_ASSERT_NOT_NULL(grp);

    ray_t* res = ray_execute(g, grp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(res->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(res), 1);

    ray_t* col = ray_table_get_col_idx(res, 0);
    TEST_ASSERT_NOT_NULL(col);
    int64_t prod_result = ((int64_t*)ray_data(col))[0];
    TEST_ASSERT_EQ_I(prod_result, 1);  /* 1 * 1 * ... * 1 = 1 */

    ray_release(res);
    ray_graph_free(g);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 4: n_keys=0 FIRST and LAST on I64 column (scalar_accum_row)
 *
 * Triggers scalar_accum_row FIRST branch (L1729-1732) and LAST (L1733-1734)
 * and the OP_FIRST / OP_LAST merge paths (group.c L2698-2703).
 *
 * A constant column (all values = 42): FIRST and LAST both return 42.
 * Distinct values, nulls spanning whole chunks and every pool size are
 * covered by reduction_bits_any_pool below.
 * -------------------------------------------------------------------------- */
static test_result_t test_scalar_first_last_parallel(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* All-constant column: FIRST = LAST = 42 regardless of worker assignment */
    ray_t* vec = ray_vec_new(RAY_I64, N);
    TEST_ASSERT_NOT_NULL(vec);
    vec->len = N;
    int64_t* p = (int64_t*)ray_data(vec);
    for (int64_t i = 0; i < N; i++) p[i] = 42;

    int64_t cname = ray_sym_intern("x", 1);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, cname, vec);
    ray_release(vec);
    TEST_ASSERT_NOT_NULL(tbl);

    /* FIRST */
    ray_graph_t* g = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g);
    ray_op_t* scan = ray_scan(g, "x");
    uint16_t ops[] = { OP_FIRST };
    ray_op_t* ins[] = { scan };
    ray_op_t* grp = ray_group(g, NULL, 0, ops, ins, 1);
    TEST_ASSERT_NOT_NULL(grp);

    ray_t* res = ray_execute(g, grp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(res->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(res), 1);

    ray_t* col = ray_table_get_col_idx(res, 0);
    TEST_ASSERT_NOT_NULL(col);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(col))[0], 42);

    ray_release(res);
    ray_graph_free(g);

    /* LAST */
    ray_graph_t* g2 = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g2);
    ray_op_t* scan2 = ray_scan(g2, "x");
    uint16_t ops2[] = { OP_LAST };
    ray_op_t* ins2[] = { scan2 };
    ray_op_t* grp2 = ray_group(g2, NULL, 0, ops2, ins2, 1);
    TEST_ASSERT_NOT_NULL(grp2);

    ray_t* res2 = ray_execute(g2, grp2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res2));
    ray_t* col2 = ray_table_get_col_idx(res2, 0);
    TEST_ASSERT_NOT_NULL(col2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(col2))[0], 42);

    ray_release(res2);
    ray_graph_free(g2);

    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 5: n_keys=0 MIN and MAX on F64 column (parallel merge)
 *
 * Triggers scalar_accum_row OP_MIN/OP_MAX branches (L1735-1740) and
 * the MIN/MAX merge loops (group.c L2725-2745).
 *
 * Data: x[i] = (double)(i+1). MIN = 1.0, MAX = N.
 * -------------------------------------------------------------------------- */
static test_result_t test_scalar_min_max_f64_parallel(void) {
    ray_heap_init();
    (void)ray_sym_init();

    ray_t* tbl = make_f64_table("x", N);
    TEST_ASSERT_NOT_NULL(tbl);

    /* MIN */
    ray_graph_t* g = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g);
    ray_op_t* scan = ray_scan(g, "x");
    uint16_t ops[] = { OP_MIN };
    ray_op_t* ins[] = { scan };
    ray_op_t* grp = ray_group(g, NULL, 0, ops, ins, 1);
    TEST_ASSERT_NOT_NULL(grp);

    ray_t* res = ray_execute(g, grp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(res->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(res), 1);

    ray_t* col = ray_table_get_col_idx(res, 0);
    TEST_ASSERT_NOT_NULL(col);
    TEST_ASSERT_EQ_F(((double*)ray_data(col))[0], 1.0, 1e-9);

    ray_release(res);
    ray_graph_free(g);

    /* MAX */
    ray_graph_t* g2 = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g2);
    ray_op_t* scan2 = ray_scan(g2, "x");
    uint16_t ops2[] = { OP_MAX };
    ray_op_t* ins2[] = { scan2 };
    ray_op_t* grp2 = ray_group(g2, NULL, 0, ops2, ins2, 1);
    TEST_ASSERT_NOT_NULL(grp2);

    ray_t* res2 = ray_execute(g2, grp2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res2));
    ray_t* col2 = ray_table_get_col_idx(res2, 0);
    TEST_ASSERT_NOT_NULL(col2);
    TEST_ASSERT_EQ_F(((double*)ray_data(col2))[0], (double)N, 1e-9);

    ray_release(res2);
    ray_graph_free(g2);

    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 6: n_keys=0 multi-agg (SUM + MIN + MAX + FIRST + LAST) on F64
 *
 * Uses the generic scalar_accum_fn because n_aggs > 1 (no specialised
 * tight-loop), triggering scalar_accum_row for every op.  Still parallel.
 *
 * For FIRST/LAST: use a constant column (all 7.0) so the result is
 * deterministic regardless of which worker processes which task range.
 * SUM, MIN, MAX use the ascending data column; FIRST/LAST use constant 7.0.
 * -------------------------------------------------------------------------- */
static test_result_t test_scalar_multi_agg_parallel(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* Ascending column for SUM/MIN/MAX */
    ray_t* asc_vec = ray_vec_new(RAY_F64, N);
    TEST_ASSERT_NOT_NULL(asc_vec);
    asc_vec->len = N;
    double* ap = (double*)ray_data(asc_vec);
    for (int64_t i = 0; i < N; i++) ap[i] = (double)(i + 1);

    /* Constant column for FIRST/LAST */
    ray_t* const_vec = ray_vec_new(RAY_F64, N);
    TEST_ASSERT_NOT_NULL(const_vec);
    const_vec->len = N;
    double* cp = (double*)ray_data(const_vec);
    for (int64_t i = 0; i < N; i++) cp[i] = 7.0;

    int64_t n_asc   = ray_sym_intern("asc",   3);
    int64_t n_const = ray_sym_intern("cst",   3);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, n_asc,   asc_vec);
    tbl = ray_table_add_col(tbl, n_const, const_vec);
    ray_release(asc_vec);
    ray_release(const_vec);
    TEST_ASSERT_NOT_NULL(tbl);

    ray_graph_t* g = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g);

    ray_op_t* s_sum   = ray_scan(g, "asc");
    ray_op_t* s_min   = ray_scan(g, "asc");
    ray_op_t* s_max   = ray_scan(g, "asc");
    ray_op_t* s_first = ray_scan(g, "cst");
    ray_op_t* s_last  = ray_scan(g, "cst");

    uint16_t ops[] = { OP_SUM, OP_MIN, OP_MAX, OP_FIRST, OP_LAST };
    ray_op_t* ins[] = { s_sum, s_min, s_max, s_first, s_last };
    ray_op_t* grp = ray_group(g, NULL, 0, ops, ins, 5);
    TEST_ASSERT_NOT_NULL(grp);

    ray_t* res = ray_execute(g, grp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(res->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(res), 1);
    TEST_ASSERT_EQ_I(ray_table_ncols(res), 5);

    /* SUM: N*(N+1)/2 */
    ray_t* c0 = ray_table_get_col_idx(res, 0);
    TEST_ASSERT_NOT_NULL(c0);
    TEST_ASSERT_EQ_F(((double*)ray_data(c0))[0], (double)N * (N + 1) / 2.0, 1.0);

    /* MIN: 1.0 */
    ray_t* c1 = ray_table_get_col_idx(res, 1);
    TEST_ASSERT_NOT_NULL(c1);
    TEST_ASSERT_EQ_F(((double*)ray_data(c1))[0], 1.0, 1e-9);

    /* MAX: N */
    ray_t* c2 = ray_table_get_col_idx(res, 2);
    TEST_ASSERT_NOT_NULL(c2);
    TEST_ASSERT_EQ_F(((double*)ray_data(c2))[0], (double)N, 1e-9);

    /* FIRST: 7.0 (constant — deterministic regardless of worker assignment) */
    ray_t* c3 = ray_table_get_col_idx(res, 3);
    TEST_ASSERT_NOT_NULL(c3);
    TEST_ASSERT_EQ_F(((double*)ray_data(c3))[0], 7.0, 1e-9);

    /* LAST: 7.0 (constant) */
    ray_t* c4 = ray_table_get_col_idx(res, 4);
    TEST_ASSERT_NOT_NULL(c4);
    TEST_ASSERT_EQ_F(((double*)ray_data(c4))[0], 7.0, 1e-9);

    ray_release(res);
    ray_graph_free(g);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 7: n_keys=0 MIN and MAX on I64 column (parallel merge)
 *
 * Triggers scalar_accum_row OP_MIN/OP_MAX I64 branches (L1735-1740) and
 * the I64 MIN/MAX merge loops (group.c L2731-2733, L2742-2744).
 *
 * Data: x[i] = i+1. MIN = 1, MAX = N.
 * -------------------------------------------------------------------------- */
static test_result_t test_scalar_min_max_i64_parallel(void) {
    ray_heap_init();
    (void)ray_sym_init();

    ray_t* tbl = make_i64_table("x", N);
    TEST_ASSERT_NOT_NULL(tbl);

    /* MIN */
    ray_graph_t* g = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g);
    ray_op_t* scan = ray_scan(g, "x");
    uint16_t ops[] = { OP_MIN };
    ray_op_t* ins[] = { scan };
    ray_op_t* grp = ray_group(g, NULL, 0, ops, ins, 1);
    TEST_ASSERT_NOT_NULL(grp);

    ray_t* res = ray_execute(g, grp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(res->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(res), 1);

    ray_t* col = ray_table_get_col_idx(res, 0);
    TEST_ASSERT_NOT_NULL(col);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(col))[0], 1);

    ray_release(res);
    ray_graph_free(g);

    /* MAX */
    ray_graph_t* g2 = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g2);
    ray_op_t* scan2 = ray_scan(g2, "x");
    uint16_t ops2[] = { OP_MAX };
    ray_op_t* ins2[] = { scan2 };
    ray_op_t* grp2 = ray_group(g2, NULL, 0, ops2, ins2, 1);
    TEST_ASSERT_NOT_NULL(grp2);

    ray_t* res2 = ray_execute(g2, grp2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res2));
    ray_t* col2 = ray_table_get_col_idx(res2, 0);
    TEST_ASSERT_NOT_NULL(col2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(col2))[0], N);

    ray_release(res2);
    ray_graph_free(g2);

    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 8: n_keys=0 STDDEV on F64 column (parallel: sumsq merge L2722-2724)
 *
 * Triggers scalar_accum_row OP_STDDEV path (L1717-1720) and the SUMSQ
 * merge loop (group.c L2722-2724).
 *
 * Data: x[i] = i+1 (1..N). Population stddev = sqrt(N^2-1)/12 * sqrt(N).
 * We just verify the result is positive and finite.
 * -------------------------------------------------------------------------- */
static test_result_t test_scalar_stddev_f64_parallel(void) {
    ray_heap_init();
    (void)ray_sym_init();

    ray_t* tbl = make_f64_table("x", N);
    TEST_ASSERT_NOT_NULL(tbl);

    ray_graph_t* g = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g);
    ray_op_t* scan = ray_scan(g, "x");
    uint16_t ops[] = { OP_STDDEV };
    ray_op_t* ins[] = { scan };
    ray_op_t* grp = ray_group(g, NULL, 0, ops, ins, 1);
    TEST_ASSERT_NOT_NULL(grp);

    ray_t* res = ray_execute(g, grp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(res->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(res), 1);

    ray_t* col = ray_table_get_col_idx(res, 0);
    TEST_ASSERT_NOT_NULL(col);
    double got = ((double*)ray_data(col))[0];
    /* Sample stddev of 1..N: sqrt((N^2-1)/12) approximately */
    /* For N=70000: ~20207.  Just verify it's positive and < N. */
    TEST_ASSERT_TRUE(got > 0.0 && got < (double)N);

    ray_release(res);
    ray_graph_free(g);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 9: n_keys=0 PROD on F64 column
 *
 * Triggers scalar_accum_row PROD f64 branch (L1722-1724) and the
 * OP_PROD F64 merge path (group.c L2708-2709).
 * Use all-1.0 values so product = 1.0.
 * -------------------------------------------------------------------------- */
static test_result_t test_scalar_prod_f64_parallel(void) {
    ray_heap_init();
    (void)ray_sym_init();

    ray_t* vec = ray_vec_new(RAY_F64, N);
    TEST_ASSERT_NOT_NULL(vec);
    vec->len = N;
    double* p = (double*)ray_data(vec);
    for (int64_t i = 0; i < N; i++) p[i] = 1.0;

    int64_t cname = ray_sym_intern("ones", 4);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, cname, vec);
    ray_release(vec);

    ray_graph_t* g = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g);
    ray_op_t* scan = ray_scan(g, "ones");
    uint16_t ops[] = { OP_PROD };
    ray_op_t* ins[] = { scan };
    ray_op_t* grp = ray_group(g, NULL, 0, ops, ins, 1);

    ray_t* res = ray_execute(g, grp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(ray_table_nrows(res), 1);
    ray_t* col = ray_table_get_col_idx(res, 0);
    TEST_ASSERT_NOT_NULL(col);
    TEST_ASSERT_EQ_F(((double*)ray_data(col))[0], 1.0, 1e-9);

    ray_release(res);
    ray_graph_free(g);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 10: count_distinct on I32/I16/BOOL columns (group.c L169-173)
 *
 * exec_count_distinct only gets I64/F64 from existing tests.  The
 * RAY_BOOL/RAY_U8/RAY_I16/RAY_I32 case arms are uncovered.
 * -------------------------------------------------------------------------- */
static test_result_t test_count_distinct_small_types(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* ---- I32: [1,2,3,1,2] → 3 distinct ---- */
    int32_t i32_data[] = {1, 2, 3, 1, 2};
    ray_t* i32_vec = ray_vec_from_raw(RAY_I32, i32_data, 5);
    TEST_ASSERT_NOT_NULL(i32_vec);
    int64_t n_i32 = ray_sym_intern("v32", 3);
    ray_t* t32 = ray_table_new(1);
    t32 = ray_table_add_col(t32, n_i32, i32_vec);
    ray_release(i32_vec);

    ray_graph_t* g = ray_graph_new(t32);
    ray_op_t* cd = ray_count_distinct(g, ray_scan(g, "v32"));
    ray_t* res = ray_execute(g, cd);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(res->i64, 3);
    ray_release(res);
    ray_graph_free(g);
    ray_release(t32);

    /* ---- I16: [10,20,10,30] → 3 distinct ---- */
    int16_t i16_data[] = {10, 20, 10, 30};
    ray_t* i16_vec = ray_vec_from_raw(RAY_I16, i16_data, 4);
    TEST_ASSERT_NOT_NULL(i16_vec);
    int64_t n_i16 = ray_sym_intern("v16", 3);
    ray_t* t16 = ray_table_new(1);
    t16 = ray_table_add_col(t16, n_i16, i16_vec);
    ray_release(i16_vec);

    ray_graph_t* g2 = ray_graph_new(t16);
    ray_op_t* cd2 = ray_count_distinct(g2, ray_scan(g2, "v16"));
    ray_t* res2 = ray_execute(g2, cd2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res2));
    TEST_ASSERT_EQ_I(res2->i64, 3);
    ray_release(res2);
    ray_graph_free(g2);
    ray_release(t16);

    /* ---- BOOL: [0,1,0,1,0] → 2 distinct ---- */
    uint8_t bool_data[] = {0, 1, 0, 1, 0};
    ray_t* bool_vec = ray_vec_from_raw(RAY_BOOL, bool_data, 5);
    TEST_ASSERT_NOT_NULL(bool_vec);
    int64_t n_bool = ray_sym_intern("vb", 2);
    ray_t* tb = ray_table_new(1);
    tb = ray_table_add_col(tb, n_bool, bool_vec);
    ray_release(bool_vec);

    ray_graph_t* g3 = ray_graph_new(tb);
    ray_op_t* cd3 = ray_count_distinct(g3, ray_scan(g3, "vb"));
    ray_t* res3 = ray_execute(g3, cd3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res3));
    TEST_ASSERT_EQ_I(res3->i64, 2);
    ray_release(res3);
    ray_graph_free(g3);
    ray_release(tb);

    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 11: exec_reduction parallel: PROD on large I64 vector
 *
 * exec_reduction's parallel path (group.c:307-373) has an OP_PROD case at
 * line 346 that is only reachable when:
 *   - op->opcode == OP_PROD
 *   - scan_n >= RAY_PARALLEL_THRESHOLD (65536)
 *   - in_type != RAY_F64 (else the F64 prod branch fires)
 *
 * `prod` has no standalone rfl binding, so we must build the DAG manually.
 * Using all-1s vector: prod = 1.
 * -------------------------------------------------------------------------- */
static test_result_t test_reduction_prod_parallel(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n = N;  /* 70000 > 65536 */
    ray_t* vec = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(vec);
    vec->len = n;
    int64_t* p = (int64_t*)ray_data(vec);
    for (int64_t i = 0; i < n; i++) p[i] = 1;  /* all ones */

    int64_t cname = ray_sym_intern("v", 1);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, cname, vec);
    ray_release(vec);

    ray_graph_t* g = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g);
    ray_op_t* scan = ray_scan(g, "v");
    ray_op_t* prod_op = ray_prod(g, scan);

    ray_t* res = ray_execute(g, prod_op);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(res->i64, 1);

    ray_release(res);
    ray_graph_free(g);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 12: exec_reduction parallel: VAR/STDDEV on large I64 vector
 *
 * exec_reduction's parallel path (group.c:358-359) has:
 *   if (in_type == RAY_F64) { ...F64 path... }
 *   else { ...I64 path... }  <- line 359 (currently uncovered)
 *
 * Using I64 vector 0..N-1 to trigger the I64 branch.
 * VAR_POP of 0..N-1 = (N^2-1)/12. For N=70000: ≈ 408333333.
 * -------------------------------------------------------------------------- */
static test_result_t test_reduction_var_i64_parallel(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n = N;  /* 70000 > 65536 */
    ray_t* vec = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(vec);
    vec->len = n;
    int64_t* p = (int64_t*)ray_data(vec);
    for (int64_t i = 0; i < n; i++) p[i] = i;

    int64_t cname = ray_sym_intern("v", 1);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, cname, vec);
    ray_release(vec);

    /* OP_VAR_POP on I64: hits the else branch at line 359 */
    {
        ray_graph_t* g = ray_graph_new(tbl);
        TEST_ASSERT_NOT_NULL(g);
        ray_op_t* scan = ray_scan(g, "v");
        ray_op_t* vp_op = ray_var_pop(g, scan);
        ray_t* res = ray_execute(g, vp_op);
        TEST_ASSERT_FALSE(RAY_IS_ERR(res));
        TEST_ASSERT(res->type == -RAY_F64 || res->type == RAY_F64, "var_pop result type");
        double vp = res->f64;
        TEST_ASSERT(vp > 400000000.0 && vp < 420000000.0, "var_pop range");
        ray_release(res);
        ray_graph_free(g);
    }

    /* OP_VAR on I64: sample variance (line 363) */
    {
        ray_graph_t* g = ray_graph_new(tbl);
        TEST_ASSERT_NOT_NULL(g);
        ray_op_t* scan = ray_scan(g, "v");
        ray_op_t* v_op = ray_var(g, scan);
        ray_t* res = ray_execute(g, v_op);
        TEST_ASSERT_FALSE(RAY_IS_ERR(res));
        double sv = res->f64;
        TEST_ASSERT(sv > 400000000.0 && sv < 420000000.0, "var range");
        ray_release(res);
        ray_graph_free(g);
    }

    /* OP_STDDEV_POP on I64: hits line 364 */
    {
        ray_graph_t* g = ray_graph_new(tbl);
        TEST_ASSERT_NOT_NULL(g);
        ray_op_t* scan = ray_scan(g, "v");
        ray_op_t* sp_op = ray_stddev_pop(g, scan);
        ray_t* res = ray_execute(g, sp_op);
        TEST_ASSERT_FALSE(RAY_IS_ERR(res));
        double sp = res->f64;
        TEST_ASSERT(sp > 20000.0 && sp < 22000.0, "stddev_pop range");
        ray_release(res);
        ray_graph_free(g);
    }

    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 12b: keyless reductions give the same bits at any pool size, run
 * after run
 *
 * Pooled keyless reductions — exec_reduction and exec_group's n_keys==0
 * scan — kept one accumulator per worker.  Under dynamic dispatch the rows
 * a worker claimed changed from run to run, so a float sum associated
 * differently on every call: on values whose partial sums overflow or
 * cancel, (sum p) came out 3.2, 0 or 0Nf.  Partials now belong to chunks
 * whose shape depends on the row count alone and fold in chunk order, so
 * every pool size, the serial one included, gives the same bits.  The
 * keyless scan's FIRST/LAST follow the same chunk order (they used to force
 * a serial scan), so their values are checked as well.
 *
 * Columns:
 *   p  MAX, -MAX, 3.2 repeating          partial sums overflow
 *   c  1e16, 1, -1e16 repeating          partial sums cancel
 *   a  2^53, then 1s                     a 1 is lost next to 2^53, not
 *                                        next to other 1s: the sum moves
 *                                        with every split of the rows
 *   z  +0 / -0 on even rows, i on odd    min is a signed-zero tie
 *   w  -z                                max is a signed-zero tie
 *   f  null on the first and last RD_EDGE rows (several chunks), i + 0.5
 *   q  I64 3i + 1, no nulls (FIRST/LAST without non-null counters)
 * -------------------------------------------------------------------------- */
#define RD_N    131073      /* 17 chunks of 8192 rows */
#define RD_WIDE 8400001     /* past 1024 chunks: 16384-row chunks */
#define RD_EDGE 20000
#define RD_MAX  64

static ray_t* rd_add_f64(ray_t* tbl, const char* name, int64_t n) {
    static const double pp[3] = { DBL_MAX, -DBL_MAX, 3.2 };
    static const double cc[3] = { 1e16, 1.0, -1e16 };
    ray_t* v = ray_vec_new(RAY_F64, n);
    if (!v || RAY_IS_ERR(v)) return NULL;
    v->len = n;
    double* d = (double*)ray_data(v);
    for (int64_t i = 0; i < n; i++) {
        double zi = (i & 1) ? (double)i : ((i & 2) ? -0.0 : 0.0);
        switch (name[0]) {
        case 'p': d[i] = pp[i % 3]; break;
        case 'c': d[i] = cc[i % 3]; break;
        case 'a': d[i] = i ? 1.0 : 9007199254740992.0; break;
        case 'z': d[i] = zi; break;
        case 'w': d[i] = -zi; break;
        default:  d[i] = (i < RD_EDGE || i >= n - RD_EDGE) ? NAN : (double)i + 0.5; break;
        }
    }
    if (name[0] == 'f') v->attrs |= RAY_ATTR_HAS_NULLS;
    tbl = ray_table_add_col(tbl, ray_sym_intern(name, 1), v);
    ray_release(v);
    return tbl;
}

/* p, c and a; unless narrow, also z, w, f and q */
static ray_t* rd_make_table(int64_t n, bool narrow) {
    ray_t* tbl = ray_table_new(7);
    const char* cols[] = { "p", "c", "a", "z", "w", "f" };
    for (int c = 0; c < (narrow ? 3 : 6) && tbl; c++) tbl = rd_add_f64(tbl, cols[c], n);
    if (narrow || !tbl) return tbl;
    ray_t* q = ray_vec_new(RAY_I64, n);
    if (!q || RAY_IS_ERR(q)) return NULL;
    q->len = n;
    for (int64_t i = 0; i < n; i++) ((int64_t*)ray_data(q))[i] = 3 * i + 1;
    tbl = ray_table_add_col(tbl, ray_sym_intern("q", 1), q);
    ray_release(q);
    return tbl;
}

/* Rows a where: keeps — drops every fifth row and every fourth 8192-row
 * stretch whole. */
static bool rd_pass(int64_t i) { return i % 5 != 2 && (i / 8192) % 4 != 1; }

static ray_t* rd_make_sel(int64_t n) {
    ray_t* pred = ray_vec_new(RAY_BOOL, n);
    if (!pred || RAY_IS_ERR(pred)) return NULL;
    pred->len = n;
    for (int64_t i = 0; i < n; i++) ((uint8_t*)ray_data(pred))[i] = rd_pass(i);
    ray_t* sel = ray_rowsel_from_pred(pred);
    ray_release(pred);
    return sel;
}

/* (op col), through the DAG; with sel, exec_reduction under that where: */
static ray_t* rd_reduce(ray_t* tbl, const char* col, uint16_t opc, ray_t* sel) {
    ray_graph_t* g = ray_graph_new(tbl);
    if (!g) return NULL;
    ray_op_t* in = ray_scan(g, col);
    ray_op_t* op = opc == OP_SUM ? ray_sum(g, in) : opc == OP_AVG ? ray_avg(g, in)
                 : opc == OP_VAR_POP ? ray_var_pop(g, in) : opc == OP_MIN ? ray_min_op(g, in)
                 : opc == OP_MAX ? ray_max_op(g, in) : opc == OP_FIRST ? ray_first(g, in)
                 : ray_last(g, in);
    ray_t* out;
    if (sel) {
        g->selection = sel;
        out = exec_reduction(g, op, ray_table_get_col(tbl, ray_sym_intern(col, 1)));
        g->selection = NULL;
    } else {
        out = ray_execute(g, op);
    }
    if (out && !RAY_IS_ERR(out) && ray_is_lazy(out)) out = ray_lazy_materialize(out);
    ray_graph_free(g);
    return out;
}

/* select {a0:(op0 col0) a1:(op1 col1) ...} with no by:, optionally under sel */
static ray_t* rd_keyless(ray_t* tbl, const char* cols, const uint16_t* ops,
                         uint32_t n_aggs, ray_t* sel) {
    ray_graph_t* g = ray_graph_new(tbl);
    if (!g) return NULL;
    ray_op_t* ins[8];
    uint16_t o[8];
    for (uint32_t a = 0; a < n_aggs; a++) {
        char name[2] = { cols[a], 0 };
        ins[a] = ray_scan(g, name);
        o[a] = ops[a];
    }
    ray_op_t* grp = ray_group(g, NULL, 0, o, ins, n_aggs);
    ray_t* out;
    if (sel) {
        g->selection = sel;
        out = exec_group(g, grp, tbl, 0);
        g->selection = NULL;
    } else {
        out = ray_execute(g, grp);
    }
    if (out && !RAY_IS_ERR(out) && ray_is_lazy(out)) out = ray_lazy_materialize(out);
    ray_graph_free(g);
    return out;
}

/* Append the bits of an atom, or of every cell of a 1-row table, to out;
 * the new count, or -1 for an error result. */
static int rd_put(ray_t* r, uint64_t* out, int k) {
    if (k < 0 || !r || RAY_IS_ERR(r)) return -1;
    if (r->type == RAY_TABLE) {
        int64_t nc = ray_table_ncols(r);
        if (ray_table_nrows(r) != 1 || k + nc > RD_MAX) { ray_release(r); return -1; }
        for (int64_t c = 0; c < nc; c++)
            memcpy(&out[k++], ray_data(ray_table_get_col_idx(r, c)), sizeof(uint64_t));
    } else {
        if (k >= RD_MAX) { ray_release(r); return -1; }
        memcpy(&out[k++], &r->i64, sizeof(uint64_t));
    }
    ray_release(r);
    return k;
}

static double rd_f64(uint64_t bits) { double d; memcpy(&d, &bits, sizeof d); return d; }

/* Every reduction under test, in a fixed order, into out[0 .. *n_out);
 * the order-defined ones (first/last, signed-zero extrema) are checked
 * against their values. */
static test_result_t rd_collect(ray_t* tbl, ray_t* sel, int64_t n, bool narrow,
                                uint64_t* out, int* n_out) {
    static const uint16_t sums[] = { OP_SUM, OP_AVG, OP_VAR_POP };
    int k = 0;
    if (narrow) {   /* the single-pass kernels only: big inputs */
        k = rd_put(rd_reduce(tbl, "p", OP_SUM, NULL), out, k);
        k = rd_put(rd_reduce(tbl, "a", OP_SUM, NULL), out, k);
        k = rd_put(rd_reduce(tbl, "c", OP_AVG, NULL), out, k);
        k = rd_put(rd_keyless(tbl, "a", (const uint16_t[]){ OP_SUM }, 1, NULL), out, k);
        k = rd_put(rd_reduce(tbl, "a", OP_SUM, sel), out, k);
        TEST_ASSERT(k > 0, "keyless reduction failed");
        *n_out = k;
        PASS();
    }
    for (int c = 0; c < 3; c++)
        for (int o = 0; o < 3; o++)
            k = rd_put(rd_reduce(tbl, c == 0 ? "p" : c == 1 ? "c" : "a", sums[o], NULL), out, k);
    k = rd_put(rd_keyless(tbl, "p", (const uint16_t[]){ OP_SUM }, 1, NULL), out, k);
    k = rd_put(rd_keyless(tbl, "a", (const uint16_t[]){ OP_SUM }, 1, NULL), out, k);
    k = rd_put(rd_keyless(tbl, "ccaa", (const uint16_t[]){ OP_SUM, OP_VAR_POP, OP_SUM, OP_AVG }, 4, NULL), out, k);
    k = rd_put(rd_reduce(tbl, "c", OP_SUM, sel), out, k);
    k = rd_put(rd_reduce(tbl, "a", OP_SUM, sel), out, k);
    k = rd_put(rd_keyless(tbl, "pca", (const uint16_t[]){ OP_SUM, OP_SUM, OP_VAR_POP }, 3, sel), out, k);
    TEST_ASSERT(k > 0, "keyless reduction failed");

    int kv = k;   /* order-defined results start here */
    static const uint16_t ord[] = { OP_MIN, OP_MAX, OP_FIRST, OP_LAST, OP_FIRST, OP_LAST };
    static const char ord_cols[] = "zwffqq";
    for (int o = 0; o < 6; o++) {
        char col[2] = { ord_cols[o], 0 };
        k = rd_put(rd_reduce(tbl, col, ord[o], NULL), out, k);
    }
    k = rd_put(rd_keyless(tbl, ord_cols, ord, 6, NULL), out, k);
    k = rd_put(rd_keyless(tbl, "qqp", (const uint16_t[]){ OP_FIRST, OP_LAST, OP_SUM }, 3, NULL), out, k);
    k = rd_put(rd_keyless(tbl, "zffp", (const uint16_t[]){ OP_MIN, OP_FIRST, OP_LAST, OP_SUM }, 4, sel), out, k);
    TEST_ASSERT(k > 0, "keyless reduction failed");

    int64_t f_first = RD_EDGE, f_last = n - RD_EDGE - 1;
    int64_t s_first = f_first, s_last = f_last;
    while (!rd_pass(s_first)) s_first++;
    while (!rd_pass(s_last)) s_last--;
    for (int set = 0; set < 2; set++) {   /* the vector forms, then the keyless scan */
        const uint64_t* v = out + kv + 6 * set;
        TEST_ASSERT_FMT(rd_f64(v[0]) == 0.0 && rd_f64(v[1]) == 0.0,
                        "set %d: min/max of a signed-zero tie gave %g / %g",
                        set, rd_f64(v[0]), rd_f64(v[1]));
        TEST_ASSERT_FMT(rd_f64(v[2]) == (double)f_first + 0.5 && rd_f64(v[3]) == (double)f_last + 0.5,
                        "set %d: first/last f gave %.1f / %.1f", set, rd_f64(v[2]), rd_f64(v[3]));
        TEST_ASSERT_FMT((int64_t)v[4] == 1 && (int64_t)v[5] == 3 * (n - 1) + 1,
                        "set %d: first/last q gave %lld / %lld",
                        set, (long long)v[4], (long long)v[5]);
    }
    const uint64_t* v = out + kv + 12;
    TEST_ASSERT_FMT((int64_t)v[0] == 1 && (int64_t)v[1] == 3 * (n - 1) + 1,
                    "keyless first/last q (no non-null counters) gave %lld / %lld",
                    (long long)v[0], (long long)v[1]);
    v = out + kv + 15;
    TEST_ASSERT_FMT(rd_f64(v[0]) == 0.0, "selected min z gave %g", rd_f64(v[0]));
    TEST_ASSERT_FMT(rd_f64(v[1]) == (double)s_first + 0.5 && rd_f64(v[2]) == (double)s_last + 0.5,
                    "selected first/last f gave %.1f / %.1f, expected %.1f / %.1f",
                    rd_f64(v[1]), rd_f64(v[2]), (double)s_first + 0.5, (double)s_last + 0.5);
    *n_out = k;
    PASS();
}

static test_result_t rd_check_pools(int64_t n, bool narrow, const uint32_t* pools,
                                    int n_pools, int reps) {
    ray_heap_init();
    (void)ray_sym_init();
    uint32_t cores = ray_pool_total_workers(ray_pool_get());
    ray_t* tbl = rd_make_table(n, narrow);
    ray_t* sel = rd_make_sel(n);
    test_result_t res = { TEST_PASS, NULL };
    if (!tbl || RAY_IS_ERR(tbl) || !sel) res = (test_result_t){ TEST_FAIL, "fixture" };
    uint64_t ref[RD_MAX], got[RD_MAX];
    int n_ref = 0, n_got = 0;
    for (int p = 0; p < n_pools && res.status == TEST_PASS; p++) {
        ray_pool_destroy();
        ray_pool_init_total(pools[p]);
        for (int rep = 0; rep < reps && res.status == TEST_PASS; rep++) {
            bool first_run = p == 0 && rep == 0;
            res = rd_collect(tbl, sel, n, narrow, first_run ? ref : got,
                             first_run ? &n_ref : &n_got);
            if (res.status != TEST_PASS || first_run) continue;
            for (int i = 0; i < n_ref; i++) {
                if (n_got == n_ref && got[i] == ref[i]) continue;
                snprintf(ray_test_fail_buf, sizeof ray_test_fail_buf,
                         "%lld rows, pool %u run %d: result %d is %016llx (%.17g), "
                         "pool %u run 0 gave %016llx (%.17g)",
                         (long long)n, pools[p], rep, i, (unsigned long long)got[i],
                         rd_f64(got[i]), pools[0], (unsigned long long)ref[i], rd_f64(ref[i]));
                res = (test_result_t){ TEST_FAIL, ray_test_fail_buf };
                break;
            }
        }
    }
    ray_pool_destroy();
    ray_pool_init_total(cores);
    if (sel) ray_rowsel_release(sel);
    if (tbl && !RAY_IS_ERR(tbl)) ray_release(tbl);
    /* The wide columns' freed mappings would otherwise sit in the direct
     * reuse cache and serve later tests' size-matched requests. */
    ray_heap_direct_cache_drain();
    ray_sym_destroy();
    ray_heap_destroy();
    return res;
}

static test_result_t test_reduction_bits_any_pool(void) {
    static const uint32_t pools[] = { 1, 2, 5, 8 };
    return rd_check_pools(RD_N, false, pools, 4, 2);
}

/* The same past 1024 chunks, where each chunk spans several 8192-row
 * blocks. */
static test_result_t test_reduction_bits_wide_chunks(void) {
    static const uint32_t pools[] = { 1, 5 };
    return rd_check_pools(RD_WIDE, true, pools, 2, 2);
}

/* --------------------------------------------------------------------------
 * Test 13: count_distinct parallel path runs on every flat numeric type
 *
 * exec_count_distinct's parallel kernel (group.c L490+, len >= 65536)
 * dispatches cd_hist_fn / cd_scatter_fn / cd_part_dedup_fn over every
 * flat numeric type.  These per-type arms are the focus of chunk 1 in
 * the coverage plan.
 *
 * After the task-keyed cursor fix, exact distinct counts are stable
 * across runs.
 * -------------------------------------------------------------------------- */
static test_result_t test_count_distinct_parallel_types(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t name_v = ray_sym_intern("v", 1);

    /* I64: 70000 rows, ascending values → 70000 distinct. */
    {
        ray_t* vec = ray_vec_new(RAY_I64, N);
        TEST_ASSERT_NOT_NULL(vec);
        vec->len = N;
        int64_t* p = (int64_t*)ray_data(vec);
        for (int64_t i = 0; i < N; i++) p[i] = i;
        ray_t* tbl = ray_table_new(1);
        tbl = ray_table_add_col(tbl, name_v, vec);
        ray_release(vec);

        ray_graph_t* g = ray_graph_new(tbl);
        TEST_ASSERT_NOT_NULL(g);
        ray_op_t* cd = ray_count_distinct(g, ray_scan(g, "v"));
        ray_t* res = ray_execute(g, cd);
        TEST_ASSERT_FALSE(RAY_IS_ERR(res));
        TEST_ASSERT(res->type == -RAY_I64, "count_distinct returns I64 atom");
        TEST_ASSERT_EQ_I(res->i64, N);
        ray_release(res);
        ray_graph_free(g);
        ray_release(tbl);
    }

    /* F64: 70000 rows → 70000 distinct. */
    {
        ray_t* vec = ray_vec_new(RAY_F64, N);
        TEST_ASSERT_NOT_NULL(vec);
        vec->len = N;
        double* p = (double*)ray_data(vec);
        for (int64_t i = 0; i < N; i++) p[i] = (double)i;
        ray_t* tbl = ray_table_new(1);
        tbl = ray_table_add_col(tbl, name_v, vec);
        ray_release(vec);

        ray_graph_t* g = ray_graph_new(tbl);
        ray_op_t* cd = ray_count_distinct(g, ray_scan(g, "v"));
        ray_t* res = ray_execute(g, cd);
        TEST_ASSERT_FALSE(RAY_IS_ERR(res));
        TEST_ASSERT_EQ_I(res->i64, N);
        ray_release(res);
        ray_graph_free(g);
        ray_release(tbl);
    }

    /* I32 mod 1000 → exactly 1000 distinct. */
    {
        ray_t* vec = ray_vec_new(RAY_I32, N);
        TEST_ASSERT_NOT_NULL(vec);
        vec->len = N;
        int32_t* p = (int32_t*)ray_data(vec);
        for (int64_t i = 0; i < N; i++) p[i] = (int32_t)(i % 1000);
        ray_t* tbl = ray_table_new(1);
        tbl = ray_table_add_col(tbl, name_v, vec);
        ray_release(vec);

        ray_graph_t* g = ray_graph_new(tbl);
        ray_op_t* cd = ray_count_distinct(g, ray_scan(g, "v"));
        ray_t* res = ray_execute(g, cd);
        TEST_ASSERT_FALSE(RAY_IS_ERR(res));
        TEST_ASSERT_EQ_I(res->i64, 1000);
        ray_release(res);
        ray_graph_free(g);
        ray_release(tbl);
    }

    /* I16 mod 250 → 250 distinct. */
    {
        ray_t* vec = ray_vec_new(RAY_I16, N);
        TEST_ASSERT_NOT_NULL(vec);
        vec->len = N;
        int16_t* p = (int16_t*)ray_data(vec);
        for (int64_t i = 0; i < N; i++) p[i] = (int16_t)(i % 250);
        ray_t* tbl = ray_table_new(1);
        tbl = ray_table_add_col(tbl, name_v, vec);
        ray_release(vec);

        ray_graph_t* g = ray_graph_new(tbl);
        ray_op_t* cd = ray_count_distinct(g, ray_scan(g, "v"));
        ray_t* res = ray_execute(g, cd);
        TEST_ASSERT_FALSE(RAY_IS_ERR(res));
        TEST_ASSERT_EQ_I(res->i64, 250);
        ray_release(res);
        ray_graph_free(g);
        ray_release(tbl);
    }

    /* U8 mod 200 → 200 distinct. */
    {
        ray_t* vec = ray_vec_new(RAY_U8, N);
        TEST_ASSERT_NOT_NULL(vec);
        vec->len = N;
        uint8_t* p = (uint8_t*)ray_data(vec);
        for (int64_t i = 0; i < N; i++) p[i] = (uint8_t)(i % 200);
        ray_t* tbl = ray_table_new(1);
        tbl = ray_table_add_col(tbl, name_v, vec);
        ray_release(vec);

        ray_graph_t* g = ray_graph_new(tbl);
        ray_op_t* cd = ray_count_distinct(g, ray_scan(g, "v"));
        ray_t* res = ray_execute(g, cd);
        TEST_ASSERT_FALSE(RAY_IS_ERR(res));
        TEST_ASSERT_EQ_I(res->i64, 200);
        ray_release(res);
        ray_graph_free(g);
        ray_release(tbl);
    }

    /* BOOL alternating → exactly 2 distinct. */
    {
        ray_t* vec = ray_vec_new(RAY_BOOL, N);
        TEST_ASSERT_NOT_NULL(vec);
        vec->len = N;
        uint8_t* p = (uint8_t*)ray_data(vec);
        for (int64_t i = 0; i < N; i++) p[i] = (uint8_t)(i & 1);
        ray_t* tbl = ray_table_new(1);
        tbl = ray_table_add_col(tbl, name_v, vec);
        ray_release(vec);

        ray_graph_t* g = ray_graph_new(tbl);
        ray_op_t* cd = ray_count_distinct(g, ray_scan(g, "v"));
        ray_t* res = ray_execute(g, cd);
        TEST_ASSERT_FALSE(RAY_IS_ERR(res));
        TEST_ASSERT_EQ_I(res->i64, 2);
        ray_release(res);
        ray_graph_free(g);
        ray_release(tbl);
    }

    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 13b: count_distinct over runs and many partitions
 *
 * Past 8M rows the parallel kernel takes 128+ partitions for a column of
 * many distinct values (few values keep the few partitions of a small
 * column), and a value equal to the row before it in a task is one record
 * with it.  Exact counts, in the order run: I64 runs of 3, I32 runs of 7,
 * F64 runs with signed zeros and NaNs, multiples of 4096 in runs of 2,
 * values with no runs (every one distinct), few values with no runs
 * (I64 cycling through 1000, I16 through 300), and I64 values repeating
 * with a period of 100K rows.
 * -------------------------------------------------------------------------- */
static int64_t cd_exec_count(ray_t* vec) {
    int64_t name_v = ray_sym_intern("v", 1);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, name_v, vec);
    ray_graph_t* g = ray_graph_new(tbl);
    ray_t* res = ray_execute(g, ray_count_distinct(g, ray_scan(g, "v")));
    int64_t n = res && !RAY_IS_ERR(res) && res->type == -RAY_I64 ? res->i64 : -1;
    if (res && RAY_IS_ERR(res)) ray_error_free(res); else if (res) ray_release(res);
    ray_graph_free(g);
    ray_release(tbl);
    return n;
}

static test_result_t test_count_distinct_runs_partitions(void) {
    ray_heap_init();
    (void)ray_sym_init();
    const int64_t n = ((int64_t)1 << 23) + 12345;

    /* I64 runs of 3 over 1000003 values (each in two or three runs) */
    ray_t* v = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(v);
    v->len = n;
    int64_t* p = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) p[i] = ((i / 3) % 1000003) * 7919;
    TEST_ASSERT_EQ_I(cd_exec_count(v), 1000003);
    ray_release(v);

    /* I32 runs of 7 over 50021 values */
    v = ray_vec_new(RAY_I32, n);
    TEST_ASSERT_NOT_NULL(v);
    v->len = n;
    int32_t* q = (int32_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) q[i] = (int32_t)((i / 7) % 50021) - 25000;
    TEST_ASSERT_EQ_I(cd_exec_count(v), 50021);
    ray_release(v);

    /* F64 runs of 5 over 777 values: value 0 alternates 0.0 and -0.0 inside
     * its runs, value 1 is a NaN of one of three bit patterns */
    v = ray_vec_new(RAY_F64, n);
    TEST_ASSERT_NOT_NULL(v);
    v->len = n;
    double* d = (double*)ray_data(v);
    for (int64_t i = 0; i < n; i++) {
        int64_t k = (i / 5) % 777;
        if (k == 0) d[i] = (i & 1) ? -0.0 : 0.0;
        else if (k == 1) {
            uint64_t bits = 0x7FF8000000000000ULL | (uint64_t)(i % 3);
            memcpy(&d[i], &bits, sizeof bits);
        } else d[i] = (double)k * 0.5;
    }
    TEST_ASSERT_EQ_I(cd_exec_count(v), 777);
    ray_release(v);

    /* runs of 2 over multiples of 4096 (low bits all zero), n / 2 values */
    v = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(v);
    v->len = n;
    p = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) p[i] = (i / 2) * 4096;
    TEST_ASSERT_EQ_I(cd_exec_count(v), (n + 1) / 2);
    ray_release(v);

    /* no runs: i * 2654435761 mod a prime above n, every value distinct */
    v = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(v);
    v->len = n;
    p = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) p[i] = (int64_t)(((uint64_t)i * 2654435761ULL) % 1000000007ULL);
    TEST_ASSERT_EQ_I(cd_exec_count(v), n);
    ray_release(v);

    /* few values, no runs: I64 cycling through 1000, I16 through 300 */
    v = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(v);
    v->len = n;
    p = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) p[i] = (i % 1000) * 7919;
    TEST_ASSERT_EQ_I(cd_exec_count(v), 1000);
    ray_release(v);
    v = ray_vec_new(RAY_I16, n);
    TEST_ASSERT_NOT_NULL(v);
    v->len = n;
    int16_t* h = (int16_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) h[i] = (int16_t)((i * 7) % 300 - 150);
    TEST_ASSERT_EQ_I(cd_exec_count(v), 300);
    ray_release(v);

    /* values repeating with a long period: (i * 7919) mod 100000 */
    v = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(v);
    v->len = n;
    p = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) p[i] = (i * 7919) % 100000;
    TEST_ASSERT_EQ_I(cd_exec_count(v), 100000);
    ray_release(v);

    /* distinct values shares the partition function and slots its own
     * table on the top bits of val * K1: 1M distinct values, then 1M
     * multiples of 4096, each kept once, in first-occurrence order, so the
     * output is the input (#1477) (a partition on those same bits packs its
     * values into 1/P of the table: minutes) */
    const int64_t m = (int64_t)1 << 20;
    for (int pass = 0; pass < 2; pass++) {
        v = ray_vec_new(RAY_I64, m);
        TEST_ASSERT_NOT_NULL(v);
        v->len = m;
        p = (int64_t*)ray_data(v);
        for (int64_t i = 0; i < m; i++)
            p[i] = pass ? i * 4096 : (int64_t)(((uint64_t)i * 2654435761ULL) % 1000000007ULL);
        ray_t* d = distinct_vec_eager(v);
        TEST_ASSERT(d && !RAY_IS_ERR(d), "distinct values");
        TEST_ASSERT_EQ_I(d->len, m);
        const int64_t* q64 = (const int64_t*)ray_data(d);
        int64_t same = 0;
        for (int64_t i = 0; i < m; i++) same += q64[i] == p[i];
        TEST_ASSERT_EQ_I(same, m);
        ray_release(d);
        ray_release(v);
    }

    /* the freed 67 MB columns and scratch stay in the process-wide direct
     * block cache; later tests measure fresh direct mappings */
    ray_heap_direct_cache_drain();
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 14: ray_count_distinct_per_group parallel path (chunk 2)
 *
 * Direct C invocation of ray_count_distinct_per_group with n_rows >=
 * 200000 to reach the parallel branch (group.c:991-997 →
 * count_distinct_per_group_parallel L840-949).  This path is otherwise
 * gated by query.c's n_groups > 50000 check and the >=200000 row count.
 *
 * Bypasses the rfl pipeline, so any planner / select fast-path
 * optimisations don't kick in.  Uses the exact API entry point that
 * production code calls when the `(count (distinct col)) by k` shape
 * lands on the global-hash kernel.
 *
 * Verifies that the kernel returns a non-error I64 vec of length
 * n_groups and that every entry equals the expected per-group distinct
 * count.  The 200000-row dataset uses gid = i % 51000 and val = i % 16,
 * so each group sees ⌈200000/51000⌉ ≤ 4 rows and at most 4 distinct vals.
 * -------------------------------------------------------------------------- */
static test_result_t test_count_distinct_per_group_parallel(void) {
    ray_heap_init();
    (void)ray_sym_init();

    const int64_t NROWS = 200000;
    const int64_t NGROUPS = 51000;

    ray_t* vec = ray_vec_new(RAY_I64, NROWS);
    TEST_ASSERT_NOT_NULL(vec);
    vec->len = NROWS;
    int64_t* p = (int64_t*)ray_data(vec);
    for (int64_t i = 0; i < NROWS; i++) p[i] = i % 16;

    ray_t* gids = ray_vec_new(RAY_I64, NROWS);
    TEST_ASSERT_NOT_NULL(gids);
    gids->len = NROWS;
    int64_t* gp = (int64_t*)ray_data(gids);
    for (int64_t i = 0; i < NROWS; i++) gp[i] = i % NGROUPS;

    ray_t* out = ray_count_distinct_per_group(vec, gp, NROWS, NGROUPS);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->type, RAY_I64);
    TEST_ASSERT_EQ_I(out->len, NGROUPS);

    /* Each group sees the values gid+0*51000, gid+1*51000, gid+2*51000, gid+3*51000
     * filtered to NROWS — i.e. up to ⌈(NROWS-gid)/NGROUPS⌉ rows.  Within
     * those rows the val column is i % 16, so the distinct count per
     * group equals the number of distinct (i%16) values across the rows
     * landed in that group. */
    int64_t* od = (int64_t*)ray_data(out);
    for (int64_t g = 0; g < NGROUPS; g++) {
        /* Reproduce the build-side logic: rows i ∈ [0, NROWS) with i%NGROUPS == g.
         * Their vals are (i % 16); count distinct. */
        uint8_t seen[16] = {0};
        int64_t expected = 0;
        for (int64_t i = g; i < NROWS; i += NGROUPS) {
            uint8_t v = (uint8_t)(i % 16);
            if (!seen[v]) { seen[v] = 1; expected++; }
        }
        TEST_ASSERT_FMT(od[g] == expected,
                        "group %lld: got %lld, expected %lld",
                        (long long)g, (long long)od[g], (long long)expected);
    }

    ray_release(out);
    ray_release(gids);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_i16_group_top_count_emit_filter(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int16_t keys_data[] = {
        1,1,1,1,1,
        2,2,2,2,
        3,3,3,
        4,4,
        5
    };
    enum { R = (int)(sizeof(keys_data) / sizeof(keys_data[0])) };

    ray_t* keys_vec = ray_vec_new(RAY_I16, R);
    TEST_ASSERT_NOT_NULL(keys_vec);
    keys_vec->len = R;
    memcpy(ray_data(keys_vec), keys_data, sizeof(keys_data));

    int64_t key_sym = ray_sym_intern("k", 1);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, key_sym, keys_vec);
    ray_release(keys_vec);

    ray_graph_t* g = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g);
    ray_op_t* scan_key = ray_scan(g, "k");
    uint16_t ops[] = { OP_COUNT };
    ray_op_t* ins[] = { scan_key };
    ray_op_t* keys[] = { scan_key };
    ray_op_t* grp = ray_group(g, keys, 1, ops, ins, 1);
    TEST_ASSERT_NOT_NULL(grp);

    ray_group_emit_filter_t prev = ray_group_emit_filter_get();
    ray_group_emit_filter_t filter = {0};
    filter.enabled = 1;
    filter.agg_index = 0;
    filter.top_count_take = 2;
    /* Direction is explicit since issue #408: the keep-min count trims are
     * largest-first machinery, so they run for desc = 1 only (an asc take
     * keeps the SMALLEST N and is served by the bounded heap / the
     * downstream sort+take instead). */
    filter.desc = 1;
    ray_group_emit_filter_set(filter);
    ray_t* res = ray_execute(g, grp);
    ray_group_emit_filter_set(prev);

    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(ray_table_nrows(res), 2);

    ray_t* out_key = ray_table_get_col(res, key_sym);
    ray_t* out_cnt = ray_table_get_col_idx(res, 1);
    TEST_ASSERT_NOT_NULL(out_key);
    TEST_ASSERT_NOT_NULL(out_cnt);

    int got_1 = 0, got_2 = 0;
    for (int64_t i = 0; i < ray_table_nrows(res); i++) {
        int16_t k = ((int16_t*)ray_data(out_key))[i];
        int64_t c = ((int64_t*)ray_data(out_cnt))[i];
        if (k == 1 && c == 5) got_1 = 1;
        if (k == 2 && c == 4) got_2 = 1;
    }
    TEST_ASSERT_TRUE(got_1 && got_2);
    ray_release(res);

    /* Same filter with desc = 0 (`asc: c take: 2`): the emit filter must NOT
     * keep the two LARGEST groups (issue #408: asc returned the desc answer).
     * This shape now runs on the parallel engine and is trimmed to the
     * smallest-N superset, so the result is exactly the two smallest groups;
     * the caller's sort+take finalizes the order.  What must never happen is
     * the result losing the small groups. */
    filter.desc = 0;
    ray_group_emit_filter_set(filter);
    res = ray_execute(g, grp);
    ray_group_emit_filter_set(prev);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    out_key = ray_table_get_col(res, key_sym);
    out_cnt = ray_table_get_col_idx(res, 1);
    TEST_ASSERT_NOT_NULL(out_key);
    TEST_ASSERT_NOT_NULL(out_cnt);
    /* Counts are 5,4,3,2,1 with no ties: the asc top-2 superset is exactly
     * {k=4 (2), k=5 (1)}. */
    TEST_ASSERT_EQ_I(ray_table_nrows(res), 2);
    int got_smallest = 0, got_second = 0;
    for (int64_t i = 0; i < ray_table_nrows(res); i++) {
        int16_t k = ((int16_t*)ray_data(out_key))[i];
        int64_t c = ((int64_t*)ray_data(out_cnt))[i];
        if (k == 5 && c == 1) got_smallest = 1;
        if (k == 4 && c == 2) got_second = 1;
    }
    TEST_ASSERT_TRUE(got_smallest && got_second);

    ray_release(res);
    ray_graph_free(g);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_sym_group_top_count_emit_filter(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t sym_a = ray_sym_intern("alpha", 5);
    int64_t sym_b = ray_sym_intern("beta", 4);
    int64_t sym_c = ray_sym_intern("gamma", 5);
    int64_t sym_d = ray_sym_intern("delta", 5);
    uint32_t keys_data[] = {
        (uint32_t)sym_a, (uint32_t)sym_a, (uint32_t)sym_a, (uint32_t)sym_a,
        (uint32_t)sym_b, (uint32_t)sym_b, (uint32_t)sym_b,
        (uint32_t)sym_c, (uint32_t)sym_c,
        (uint32_t)sym_d
    };
    enum { R = (int)(sizeof(keys_data) / sizeof(keys_data[0])) };

    ray_t* keys_vec = ray_sym_vec_new(RAY_SYM_W32, R);
    TEST_ASSERT_NOT_NULL(keys_vec);
    keys_vec->len = R;
    memcpy(ray_data(keys_vec), keys_data, sizeof(keys_data));

    int64_t key_sym = ray_sym_intern("s", 1);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, key_sym, keys_vec);
    ray_release(keys_vec);

    ray_graph_t* g = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g);
    ray_op_t* scan_key = ray_scan(g, "s");
    uint16_t ops[] = { OP_COUNT };
    ray_op_t* ins[] = { scan_key };
    ray_op_t* keys[] = { scan_key };
    ray_op_t* grp = ray_group(g, keys, 1, ops, ins, 1);
    TEST_ASSERT_NOT_NULL(grp);

    ray_group_emit_filter_t prev = ray_group_emit_filter_get();
    ray_group_emit_filter_t filter = {0};
    filter.enabled = 1;
    filter.agg_index = 0;
    filter.top_count_take = 2;
    /* Direction is explicit since issue #408: the keep-min count trims are
     * largest-first machinery, so they run for desc = 1 only (an asc take
     * keeps the SMALLEST N and is served by the bounded heap / the
     * downstream sort+take instead). */
    filter.desc = 1;
    ray_group_emit_filter_set(filter);
    ray_t* res = ray_execute(g, grp);
    ray_group_emit_filter_set(prev);

    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(ray_table_nrows(res), 2);

    ray_t* out_key = ray_table_get_col(res, key_sym);
    ray_t* out_cnt = ray_table_get_col_idx(res, 1);
    TEST_ASSERT_NOT_NULL(out_key);
    TEST_ASSERT_NOT_NULL(out_cnt);

    int got_a = 0, got_b = 0;
    for (int64_t i = 0; i < ray_table_nrows(res); i++) {
        int64_t k = ray_read_sym(ray_data(out_key), i, out_key->type, out_key->attrs);
        int64_t c = ((int64_t*)ray_data(out_cnt))[i];
        if (k == sym_a && c == 4) got_a = 1;
        if (k == sym_b && c == 3) got_b = 1;
    }
    TEST_ASSERT_TRUE(got_a && got_b);

    ray_release(res);
    ray_graph_free(g);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_five_key_group_top_count_emit_filter(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int16_t rows[][5] = {
        {1, 10, 20, 30, 40}, {1, 10, 20, 30, 40},
        {1, 10, 20, 30, 40}, {1, 10, 20, 30, 40},
        {2, 11, 21, 31, 41}, {2, 11, 21, 31, 41},
        {2, 11, 21, 31, 41},
        {3, 12, 22, 32, 42}, {3, 12, 22, 32, 42},
        {4, 13, 23, 33, 43}
    };
    enum { R = (int)(sizeof(rows) / sizeof(rows[0])) };
    const char* names[5] = { "k0", "k1", "k2", "k3", "k4" };
    int64_t syms[5];

    ray_t* tbl = ray_table_new(5);
    TEST_ASSERT_NOT_NULL(tbl);
    for (int col = 0; col < 5; col++) {
        ray_t* vec = ray_vec_new(RAY_I16, R);
        TEST_ASSERT_NOT_NULL(vec);
        vec->len = R;
        int16_t* data = (int16_t*)ray_data(vec);
        for (int row = 0; row < R; row++)
            data[row] = rows[row][col];
        syms[col] = ray_sym_intern(names[col], 2);
        tbl = ray_table_add_col(tbl, syms[col], vec);
        ray_release(vec);
    }

    ray_graph_t* g = ray_graph_new(tbl);
    TEST_ASSERT_NOT_NULL(g);
    ray_op_t* scans[5];
    for (int i = 0; i < 5; i++) {
        scans[i] = ray_scan(g, names[i]);
        TEST_ASSERT_NOT_NULL(scans[i]);
    }
    uint16_t ops[] = { OP_COUNT };
    ray_op_t* ins[] = { scans[0] };
    ray_op_t* grp = ray_group(g, scans, 5, ops, ins, 1);
    TEST_ASSERT_NOT_NULL(grp);

    ray_group_emit_filter_t prev = ray_group_emit_filter_get();
    ray_group_emit_filter_t filter = {0};
    filter.enabled = 1;
    filter.agg_index = 0;
    filter.top_count_take = 2;
    /* Direction is explicit since issue #408: the keep-min count trims are
     * largest-first machinery, so they run for desc = 1 only (an asc take
     * keeps the SMALLEST N and is served by the bounded heap / the
     * downstream sort+take instead). */
    filter.desc = 1;
    ray_group_emit_filter_set(filter);
    ray_t* res = ray_execute(g, grp);
    ray_group_emit_filter_set(prev);

    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(ray_table_nrows(res), 2);

    ray_t* out_k0 = ray_table_get_col(res, syms[0]);
    ray_t* out_k1 = ray_table_get_col(res, syms[1]);
    ray_t* out_k4 = ray_table_get_col(res, syms[4]);
    ray_t* out_cnt = ray_table_get_col_idx(res, 5);
    TEST_ASSERT_NOT_NULL(out_k0);
    TEST_ASSERT_NOT_NULL(out_k1);
    TEST_ASSERT_NOT_NULL(out_k4);
    TEST_ASSERT_NOT_NULL(out_cnt);

    int got_1 = 0, got_2 = 0;
    for (int64_t i = 0; i < ray_table_nrows(res); i++) {
        int16_t k0 = ((int16_t*)ray_data(out_k0))[i];
        int16_t k1 = ((int16_t*)ray_data(out_k1))[i];
        int16_t k4 = ((int16_t*)ray_data(out_k4))[i];
        int64_t c = ((int64_t*)ray_data(out_cnt))[i];
        if (k0 == 1 && k1 == 10 && k4 == 40 && c == 4) got_1 = 1;
        if (k0 == 2 && k1 == 11 && k4 == 41 && c == 3) got_2 = 1;
    }
    TEST_ASSERT_TRUE(got_1 && got_2);

    ray_release(res);
    ray_graph_free(g);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 18: streaming per-group HLL — single-pass kernel
 *
 * Direct call to ray_count_distinct_approx_pg_stream with a small-group,
 * large-row layout that gates into the streaming path: each worker owns
 * a private bank of n_groups sketches and the kernel skips the
 * (idx_buf + offsets + counts) CSR scatter that the buf-form entry point
 * pays for upstream.
 *
 * Layout: n_rows = 2 M, n_groups = 100, val = i % 1000 within each group.
 * Each row's gid = i % 100, val = (i / 100) % 1000.  Per-group distinct
 * count is exactly 1000 (val cycles through 0..999 across 20000 rows per
 * group, covering every value at least once).  HLL has ~0.8 % std error
 * at P=14 → we accept estimates within 5 % to leave slack for the small-
 * cardinality bias-correction tail.
 *
 * Verifies (a) the path returns a populated I64 output, (b) per-group
 * counts are within 5 % of 1000, (c) no oom / dispatch failure.
 * -------------------------------------------------------------------------- */
static test_result_t test_count_distinct_pg_stream(void) {
    ray_heap_init();
    (void)ray_sym_init();

    const int64_t NROWS = 2 * 1024 * 1024;   /* > 1 M HLL gate */
    const int64_t NGROUPS = 100;             /* fits 8 MB-per-worker budget */
    const int64_t DISTINCT_PER_GROUP = 1000;

    ray_t* vec = ray_vec_new(RAY_I64, NROWS);
    TEST_ASSERT_NOT_NULL(vec);
    vec->len = NROWS;
    int64_t* p = (int64_t*)ray_data(vec);
    for (int64_t i = 0; i < NROWS; i++) p[i] = (i / NGROUPS) % DISTINCT_PER_GROUP;

    ray_t* gids = ray_vec_new(RAY_I64, NROWS);
    TEST_ASSERT_NOT_NULL(gids);
    gids->len = NROWS;
    int64_t* gp = (int64_t*)ray_data(gids);
    for (int64_t i = 0; i < NROWS; i++) gp[i] = i % NGROUPS;

    ray_t* out = ray_vec_new(RAY_I64, NGROUPS);
    TEST_ASSERT_NOT_NULL(out);
    out->len = NGROUPS;
    int64_t* od = (int64_t*)ray_data(out);
    memset(od, 0, (size_t)NGROUPS * sizeof(int64_t));

    int rc = ray_count_distinct_approx_pg_stream(vec, gp, NROWS, NGROUPS,
                                                  RAY_HLL_DEFAULT_P, od);
    TEST_ASSERT_FMT(rc == 0, "stream returned %d", rc);

    /* Each group has exactly 1000 distinct values.  Accept ±5 % drift
     * (real HLL std error is ~0.8 % at P=14; the wider band covers the
     * small-range bias-correction tail and the per-worker merge slop). */
    for (int64_t g = 0; g < NGROUPS; g++) {
        double err = fabs((double)od[g] - (double)DISTINCT_PER_GROUP) /
                     (double)DISTINCT_PER_GROUP;
        TEST_ASSERT_FMT(err <= 0.05,
                        "group %lld: got %lld, expected ~%lld (err=%.3f)",
                        (long long)g, (long long)od[g],
                        (long long)DISTINCT_PER_GROUP, err);
    }

    ray_release(out);
    ray_release(gids);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 19: ray_hll_init / ray_hll_reset / ray_hll_free direct
 *
 * The init/reset entry points are otherwise dead in the RFL pipeline —
 * ray_count_distinct_approx never reaches them (the scalar HLL path is
 * gated at len >= 1<<20 inside exec_count_distinct, and the pg kernels
 * only ever call ray_hll_init_sparse).  Direct C-level invocation drives
 * the precision-clamp branches (p<4 → 4, p>18 → 18), the scratch_calloc
 * dense allocation in ray_hll_init, the reset paths for both dense and
 * sparse modes, and the free / NULL-handle short-circuits.
 *
 * Also exercises ray_hll_add against a dense sketch — the fast path that
 * production code keeps fully inline — and ray_hll_estimate over dense.
 * -------------------------------------------------------------------------- */
static test_result_t test_hll_kernels_direct(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* --- 1. ray_hll_init clamps p<4 → 4, p>18 → 18 ----------------------- */
    {
        ray_hll_t h;
        TEST_ASSERT_EQ_I(ray_hll_init(&h, 2), 0);       /* clamped to 4 */
        TEST_ASSERT_EQ_I(h.p, 4);
        TEST_ASSERT_EQ_I(h.m, 1u << 4);
        TEST_ASSERT_NOT_NULL(h.regs);
        ray_hll_free(&h);
    }
    {
        ray_hll_t h;
        TEST_ASSERT_EQ_I(ray_hll_init(&h, 20), 0);      /* clamped to 18 */
        TEST_ASSERT_EQ_I(h.p, 18);
        TEST_ASSERT_EQ_I(h.m, 1u << 18);
        TEST_ASSERT_NOT_NULL(h.regs);
        ray_hll_free(&h);
    }

    /* --- 2. ray_hll_init / ray_hll_add / ray_hll_estimate on dense ------- */
    {
        ray_hll_t h;
        TEST_ASSERT_EQ_I(ray_hll_init(&h, 14), 0);
        for (int64_t i = 0; i < 10000; i++) ray_hll_add(&h, ray_hash_i64(i));
        int64_t est = ray_hll_estimate(&h);
        double err = fabs((double)est - 10000.0) / 10000.0;
        TEST_ASSERT_FMT(err < 0.05,
                        "estimate %lld vs truth 10000 (err=%.3f)",
                        (long long)est, err);

        /* --- 3. ray_hll_reset clears dense in-place --------------------- */
        ray_hll_reset(&h);
        TEST_ASSERT_EQ_I(ray_hll_estimate(&h), 0);
        ray_hll_free(&h);
    }

    /* --- 4. ray_hll_init NULL guard ------------------------------------- */
    TEST_ASSERT_EQ_I(ray_hll_init(NULL, 14), -1);

    /* --- 4b. ray_hll_estimate NULL + m==0 guards + uninit-sketch path --- */
    TEST_ASSERT_EQ_I(ray_hll_estimate(NULL), 0);
    {
        ray_hll_t z;
        memset(&z, 0, sizeof z);                         /* m == 0          */
        TEST_ASSERT_EQ_I(ray_hll_estimate(&z), 0);

        /* Force the `else` arm at hll.c L224 — neither regs nor sparse_keys
         * is set, but m > 0.  Linear-counting collapses to log(m/m) = 0. */
        z.m = 16;
        z.p = 4;
        TEST_ASSERT_EQ_I(ray_hll_estimate(&z), 0);
    }

    /* --- 5. ray_hll_free on a zeroed (uninitialised) sketch is a no-op  - */
    {
        ray_hll_t z;
        memset(&z, 0, sizeof z);
        ray_hll_free(&z);                                /* must not crash */
        ray_hll_free(NULL);                              /* NULL guard     */
    }

    /* --- 6. ray_hll_reset on uninit / NULL sketch is a no-op ------------ */
    ray_hll_reset(NULL);
    {
        ray_hll_t z;
        memset(&z, 0, sizeof z);
        ray_hll_reset(&z);                               /* no regs/sparse */
    }

    /* --- 7. ray_hll_reset of sparse sketch clears count, keeps buffers - */
    {
        ray_hll_t h;
        uint32_t  sparse[RAY_HLL_SPARSE_CAP];
        uint8_t   dense[1u << 8];
        ray_hll_init_sparse(&h, 8, sparse, RAY_HLL_SPARSE_CAP, dense);
        ray_hll_add(&h, ray_hash_i64(1));
        ray_hll_add(&h, ray_hash_i64(2));
        ray_hll_add(&h, ray_hash_i64(3));
        TEST_ASSERT(h.sparse_count >= 1u, "sparse_count populated");

        /* ray_hll_estimate on a sparse-only sketch: covers the
         * `else if (h->sparse_keys)` arm at hll.c L212. */
        int64_t est_sparse = ray_hll_estimate(&h);
        TEST_ASSERT_FMT(est_sparse >= 2 && est_sparse <= 4,
                        "sparse estimate: got %lld (expected ~3)",
                        (long long)est_sparse);

        ray_hll_reset(&h);
        TEST_ASSERT_EQ_I(h.sparse_count, 0);
        TEST_ASSERT_NOT_NULL(h.sparse_keys);             /* buffer retained */
        ray_hll_free(&h);                                /* tagged → no-op  */
    }

    /* --- 8. ray_hll_promote_to_dense scratch-alloc branch --------------
     * When a sparse sketch lacks a caller-owned dense buffer (low-bit
     * cleared _hdr), promote falls back to scratch_calloc.  We force
     * this by zero-ing the tagged pointer after init_sparse so the
     * caller_dense_buf() helper returns NULL.
     */
    {
        ray_hll_t h;
        uint32_t  sparse[RAY_HLL_SPARSE_CAP];
        uint8_t   dense[1u << 8];
        ray_hll_init_sparse(&h, 8, sparse, RAY_HLL_SPARSE_CAP, dense);
        /* Fill sparse to just below cap so the next add doesn't auto-promote.
         * Then manually drop the tagged dense buf and call promote — that's
         * the scratch_calloc fallback arm. */
        for (uint32_t i = 0; i < RAY_HLL_SPARSE_CAP / 2; i++) {
            ray_hll_add(&h, ray_hash_i64((int64_t)i + 7));
        }
        h._hdr = NULL;       /* drop tagged pointer so promote takes the scratch arm */
        ray_hll_promote_to_dense(&h);
        TEST_ASSERT_NOT_NULL(h.regs);
        TEST_ASSERT(h._hdr != NULL, "scratch_calloc allocated a real hdr");
        /* Estimate against the post-promotion sketch — RAY_HLL_SPARSE_CAP/2
         * = 128 unique vals; HLL within ±25 % at p=8 (m=256, std error ~6.5%). */
        int64_t est = ray_hll_estimate(&h);
        TEST_ASSERT_FMT(est >= 96 && est <= 160,
                        "promote+estimate: got %lld, expected ~128",
                        (long long)est);
        ray_hll_free(&h);    /* free the scratch arena */
    }

    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 20: ray_count_distinct_approx — scalar entry-point edge cases
 *
 * The scalar HLL entry is gated behind exec_count_distinct's
 * `len >= (1<<20)` check, so atom / empty / error / unsupported-type
 * branches near the function head are otherwise unreachable from RFL.
 * Direct invocation lights up:
 *   - NULL / error input pass-through
 *   - atom input (null → 0, non-null → 1)
 *   - non-vec / non-atom input → "type" error
 *   - empty vec → 0
 *   - unsupported element type (e.g. GUID) → "type" error
 *   - happy path on a small vec (len < 1<<20 still hits the kernel
 *     since we bypass the gate)
 * -------------------------------------------------------------------------- */
static test_result_t test_hll_count_distinct_approx_edges(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* NULL input pass-through. */
    TEST_ASSERT(ray_count_distinct_approx(NULL) == NULL,
                "NULL passes through");

    /* Error input pass-through.  ray_count_distinct_approx's early-return
     * gives back the same pointer it received — release once. */
    ray_t* err_in = ray_error("synth", "for HLL pass-through test");
    ray_t* err_out = ray_count_distinct_approx(err_in);
    TEST_ASSERT(RAY_IS_ERR(err_out), "error stays an error");
    TEST_ASSERT(err_out == err_in, "error returned by identity");
    ray_release(err_in);

    /* Atom non-null → 1.  Use a plain I64 atom. */
    {
        ray_t* a = ray_i64(42);
        ray_t* r = ray_count_distinct_approx(a);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(r->type, -RAY_I64);
        TEST_ASSERT_EQ_I(r->i64, 1);
        ray_release(r);
        ray_release(a);
    }

    /* Atom null → 0.  ray_typed_null(-RAY_I64) gives an I64-typed null atom. */
    {
        ray_t* nul = ray_typed_null(-RAY_I64);
        if (nul) {
            ray_t* r = ray_count_distinct_approx(nul);
            TEST_ASSERT_FALSE(RAY_IS_ERR(r));
            TEST_ASSERT_EQ_I(r->type, -RAY_I64);
            TEST_ASSERT_EQ_I(r->i64, 0);
            ray_release(r);
            ray_release(nul);
        }
    }

    /* Empty vec → 0. */
    {
        ray_t* v = ray_vec_new(RAY_I64, 0);
        v->len = 0;
        ray_t* r = ray_count_distinct_approx(v);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(r->i64, 0);
        ray_release(r);
        ray_release(v);
    }

    /* List input is non-atom non-vec → "type" error. */
    {
        ray_t* lst = ray_list_new(0);
        if (lst) {
            ray_t* r = ray_count_distinct_approx(lst);
            TEST_ASSERT(RAY_IS_ERR(r), "list → type error");
            ray_release(r);
            ray_release(lst);
        }
    }

    /* Unsupported element type — RAY_GUID is not in the hashable list. */
    {
        ray_t* v = ray_vec_new(RAY_GUID, 4);
        v->len = 4;
        memset(ray_data(v), 0, 4 * 16);
        ray_t* r = ray_count_distinct_approx(v);
        TEST_ASSERT(RAY_IS_ERR(r), "GUID → type error");
        ray_release(r);
        ray_release(v);
    }

    /* Happy path — small I64 vec hits cda_scalar_fn serial arm (n < THRESH).
     * 10000 vals, 100 distinct → linear-counting branch.  Tolerance ±5 %. */
    {
        const int64_t Nlo = 10000;
        ray_t* v = ray_vec_new(RAY_I64, Nlo);
        v->len = Nlo;
        int64_t* p = (int64_t*)ray_data(v);
        for (int64_t i = 0; i < Nlo; i++) p[i] = i % 100;
        ray_t* r = ray_count_distinct_approx(v);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(r->type, -RAY_I64);
        double err = fabs((double)r->i64 - 100.0) / 100.0;
        TEST_ASSERT_FMT(err <= 0.05,
                        "I64 small-card: got %lld (err=%.3f)",
                        (long long)r->i64, err);
        ray_release(r);
        ray_release(v);
    }

    /* Happy path — F64 vec including NaN-skip arm in cda_scalar_fn. */
    {
        const int64_t Nlo = 10000;
        ray_t* v = ray_vec_new(RAY_F64, Nlo);
        v->len = Nlo;
        double* p = (double*)ray_data(v);
        for (int64_t i = 0; i < Nlo; i++)
            p[i] = (i & 7) == 0 ? (0.0 / 0.0) : (double)(i % 100);
        ray_t* r = ray_count_distinct_approx(v);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        double err = fabs((double)r->i64 - 100.0) / 100.0;
        TEST_ASSERT_FMT(err <= 0.10,
                        "F64+NaN: got %lld (err=%.3f)",
                        (long long)r->i64, err);
        ray_release(r);
        ray_release(v);
    }

    /* Happy path — STR vec hits cda_scalar_fn STR arm via ray_str_vec_get.
     * RFL coverage of this arm is awkward (lists materialise as RAY_LIST),
     * so we exercise it directly here. */
    {
        ray_t* v = ray_vec_new(RAY_STR, 0);
        v = ray_str_vec_append(v, "apple", 5);
        v = ray_str_vec_append(v, "banana", 6);
        v = ray_str_vec_append(v, "apple", 5);
        v = ray_str_vec_append(v, "cherry", 6);
        v = ray_str_vec_append(v, "", 0);              /* skipped: len 0  */
        v = ray_str_vec_append(v, "banana", 6);
        ray_t* r = ray_count_distinct_approx(v);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        /* 3 distinct (apple, banana, cherry); empty skipped. */
        TEST_ASSERT_FMT(r->i64 >= 2 && r->i64 <= 4,
                        "STR distinct: got %lld (expected ~3)",
                        (long long)r->i64);
        ray_release(r);
        ray_release(v);
    }

    /* Large-vec parallel cda_scalar_fn typed-arm coverage.
     *
     * The RFL pipeline routes `(count (distinct (as 'I32 V)))` over 1.05 M
     * rows through ray_count_distinct_approx, but in practice the optimiser
     * may fold the typed-cast / distinct chain so cda_scalar_fn's I32 / I16
     * / U8 / SYM arms don't actually execute in the worker.  Direct-API
     * coverage here closes those arms unambiguously.  Each typed vec is
     * sized just over the parallel threshold (1.05 M rows) so the kernel
     * dispatches the per-worker arm. */
    const int64_t Nbig = 1050000;
#define HLL_SCALAR_BIG(TYPE, CT, ASSIGN, EXPECT)                            \
    do {                                                                    \
        ray_t* v = ray_vec_new(TYPE, Nbig);                                 \
        TEST_ASSERT_NOT_NULL(v);                                            \
        v->len = Nbig;                                                      \
        CT* p = (CT*)ray_data(v);                                           \
        for (int64_t i = 0; i < Nbig; i++) { ASSIGN; }                      \
        ray_t* r = ray_count_distinct_approx(v);                            \
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));                                   \
        double err = fabs((double)r->i64 - (double)(EXPECT)) /              \
                     (double)(EXPECT);                                      \
        TEST_ASSERT_FMT(err <= 0.10,                                        \
                        #TYPE " big: got %lld (expected ~%d, err=%.3f)",    \
                        (long long)r->i64, (int)(EXPECT), err);             \
        ray_release(r);                                                     \
        ray_release(v);                                                     \
    } while (0)

    HLL_SCALAR_BIG(RAY_I32,       int32_t,  p[i] = (int32_t)(i % 1000),  1000);
    HLL_SCALAR_BIG(RAY_I16,       int16_t,  p[i] = (int16_t)(i % 250),    250);
    HLL_SCALAR_BIG(RAY_U8,        uint8_t,  p[i] = (uint8_t)(i % 200),    200);
    HLL_SCALAR_BIG(RAY_BOOL,      uint8_t,  p[i] = (uint8_t)(i & 1),        2);
    HLL_SCALAR_BIG(RAY_DATE,      int32_t,  p[i] = (int32_t)(i % 500),    500);
    HLL_SCALAR_BIG(RAY_TIME,      int32_t,  p[i] = (int32_t)(i % 500),    500);
    HLL_SCALAR_BIG(RAY_TIMESTAMP, int64_t,  p[i] = (int64_t)(i % 500),    500);

#undef HLL_SCALAR_BIG

    /* SYM widths W8 / W16 / W32 / W64 — direct ray_count_distinct_approx
     * over 1.05 M rows hits each SYM width branch of cda_scalar_fn. */
#define HLL_SCALAR_BIG_SYM(WIDTH, CT)                                       \
    do {                                                                    \
        ray_t* v = ray_sym_vec_new((WIDTH), Nbig);                          \
        TEST_ASSERT_NOT_NULL(v);                                            \
        v->len = Nbig;                                                      \
        CT* p = (CT*)ray_data(v);                                           \
        for (int64_t i = 0; i < Nbig; i++)                                  \
            p[i] = (CT)((i % 200) + 1);                                     \
        ray_t* r = ray_count_distinct_approx(v);                            \
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));                                   \
        double err = fabs((double)r->i64 - 200.0) / 200.0;                  \
        TEST_ASSERT_FMT(err <= 0.10,                                        \
                        "SYM-W%d big: got %lld (err=%.3f)",                 \
                        (int)((1 << (WIDTH)) * 8),                          \
                        (long long)r->i64, err);                            \
        ray_release(r);                                                     \
        ray_release(v);                                                     \
    } while (0)

    HLL_SCALAR_BIG_SYM(RAY_SYM_W8,  uint8_t);
    HLL_SCALAR_BIG_SYM(RAY_SYM_W16, uint16_t);
    HLL_SCALAR_BIG_SYM(RAY_SYM_W32, uint32_t);
    HLL_SCALAR_BIG_SYM(RAY_SYM_W64, int64_t);

#undef HLL_SCALAR_BIG_SYM

    /* HAS_NULLS arms for the I64 / I32 / I16 / F64 scalar paths. */
    {
        const int64_t Nh = 1050000;
        ray_t* v = ray_vec_new(RAY_I64, Nh);
        v->len = Nh;
        v->attrs |= RAY_ATTR_HAS_NULLS;
        int64_t* p = (int64_t*)ray_data(v);
        for (int64_t i = 0; i < Nh; i++)
            p[i] = (i % 5 == 0) ? NULL_I64 : (int64_t)(i % 1000);
        ray_t* r = ray_count_distinct_approx(v);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        ray_release(r);
        ray_release(v);
    }
    {
        const int64_t Nh = 1050000;
        ray_t* v = ray_vec_new(RAY_I32, Nh);
        v->len = Nh;
        v->attrs |= RAY_ATTR_HAS_NULLS;
        int32_t* p = (int32_t*)ray_data(v);
        for (int64_t i = 0; i < Nh; i++)
            p[i] = (i % 5 == 0) ? NULL_I32 : (int32_t)(i % 1000);
        ray_t* r = ray_count_distinct_approx(v);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        ray_release(r);
        ray_release(v);
    }
    {
        const int64_t Nh = 1050000;
        ray_t* v = ray_vec_new(RAY_I16, Nh);
        v->len = Nh;
        v->attrs |= RAY_ATTR_HAS_NULLS;
        int16_t* p = (int16_t*)ray_data(v);
        for (int64_t i = 0; i < Nh; i++)
            p[i] = (i % 5 == 0) ? NULL_I16 : (int16_t)(i % 250);
        ray_t* r = ray_count_distinct_approx(v);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        ray_release(r);
        ray_release(v);
    }

    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 21: ray_count_distinct_approx_pg_buf — per-group CSR direct.
 *
 * Production code only reaches the buf entry-point through the streaming-
 * bailout fallback in group.c (line 1317).  Driving this directly lets us
 * hit every typed arm of cda_pg_buf_task and the error guards at the
 * function head:
 *   - NULL src / NULL idx_buf / NULL offsets / NULL counts / NULL out  → -1
 *   - error src → -1
 *   - unsupported element type → -1
 *   - n_groups <= 0 → 0 (early success)
 *   - p clamping (p<4 → 4, p>14 → 14)
 *   - happy paths across I64/I32/I16/U8/F64/SYM-W8 with serial dispatch
 *     (n_groups < 4 forces the cda_pg_buf_task serial arm).
 * -------------------------------------------------------------------------- */
static test_result_t test_hll_count_distinct_approx_pg_buf_direct(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* Tiny CSR layout for the error guards. */
    int64_t idx_buf[]  = { 0, 1, 2, 3 };
    int64_t offsets[]  = { 0, 2 };
    int64_t counts[]   = { 2, 2 };
    int64_t out[2]     = { -1, -1 };

    /* Error guards: every NULL pointer returns -1. */
    {
        ray_t* v = ray_vec_new(RAY_I64, 4);
        v->len = 4;
        int64_t* p = (int64_t*)ray_data(v);
        p[0]=1; p[1]=2; p[2]=3; p[3]=4;
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_buf(
            NULL, idx_buf, offsets, counts, 2, 14, out), -1);
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_buf(
            v, NULL, offsets, counts, 2, 14, out), -1);
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_buf(
            v, idx_buf, NULL, counts, 2, 14, out), -1);
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_buf(
            v, idx_buf, offsets, NULL, 2, 14, out), -1);
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_buf(
            v, idx_buf, offsets, counts, 2, 14, NULL), -1);
        ray_release(v);
    }

    /* Error input → -1. */
    {
        ray_t* err = ray_error("test", "synthetic");
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_buf(
            err, idx_buf, offsets, counts, 2, 14, out), -1);
        ray_release(err);
    }

    /* Unsupported type → -1. */
    {
        ray_t* v = ray_vec_new(RAY_GUID, 4);
        v->len = 4;
        memset(ray_data(v), 0, 4 * 16);
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_buf(
            v, idx_buf, offsets, counts, 2, 14, out), -1);
        ray_release(v);
    }

    /* n_groups <= 0 → 0 early success. */
    {
        ray_t* v = ray_vec_new(RAY_I64, 4);
        v->len = 4;
        int64_t* p = (int64_t*)ray_data(v);
        p[0]=1; p[1]=2; p[2]=3; p[3]=4;
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_buf(
            v, idx_buf, offsets, counts, 0, 14, out), 0);
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_buf(
            v, idx_buf, offsets, counts, -1, 14, out), 0);
        ray_release(v);
    }

    /* Happy path per typed arm — n_groups = 3 forces serial dispatch
     * (< 4 task threshold).  Each group covers a 5-row slice of the vec.
     *
     * Layout: 15 rows split as group g owns rows [5g, 5g+5).  Vals are
     * v[r] = r % 3, so each group sees distinct vals {0, 1, 2} → expect 3
     * (with HLL std error within ±25 % at p=14 for such small N this is
     * essentially exact via linear counting). */
    const int64_t NROWS = 15;
    const int64_t NG    = 3;
    int64_t pg_idx[15], pg_off[3], pg_cnt[3];
    for (int64_t i = 0; i < NROWS; i++) pg_idx[i] = i;
    for (int64_t g = 0; g < NG; g++) {
        pg_off[g] = g * 5;
        pg_cnt[g] = 5;
    }
    int64_t pg_out[3];

#define HLL_PG_BUF_CASE(TYPE, CT, ASSIGN)                                  \
    do {                                                                    \
        ray_t* v = ray_vec_new(TYPE, NROWS);                                \
        TEST_ASSERT_NOT_NULL(v);                                            \
        v->len = NROWS;                                                     \
        CT* p = (CT*)ray_data(v);                                           \
        for (int64_t i = 0; i < NROWS; i++) { ASSIGN; }                     \
        memset(pg_out, 0, sizeof pg_out);                                   \
        int rc = ray_count_distinct_approx_pg_buf(                          \
            v, pg_idx, pg_off, pg_cnt, NG, 14, pg_out);                     \
        TEST_ASSERT_EQ_I(rc, 0);                                            \
        for (int64_t g = 0; g < NG; g++) {                                  \
            TEST_ASSERT_FMT(pg_out[g] >= 2 && pg_out[g] <= 4,               \
                            #TYPE " pg %lld: got %lld (expected ~3)",       \
                            (long long)g, (long long)pg_out[g]);            \
        }                                                                   \
        ray_release(v);                                                     \
    } while (0)

    HLL_PG_BUF_CASE(RAY_I64,       int64_t,  p[i] = (int64_t)(i % 3));
    HLL_PG_BUF_CASE(RAY_I32,       int32_t,  p[i] = (int32_t)(i % 3));
    HLL_PG_BUF_CASE(RAY_I16,       int16_t,  p[i] = (int16_t)(i % 3));
    HLL_PG_BUF_CASE(RAY_U8,        uint8_t,  p[i] = (uint8_t)(i % 3));
    HLL_PG_BUF_CASE(RAY_BOOL,      uint8_t,  p[i] = (uint8_t)((i & 1)));
    HLL_PG_BUF_CASE(RAY_F64,       double,   p[i] = (double)(i % 3));
    HLL_PG_BUF_CASE(RAY_DATE,      int32_t,  p[i] = (int32_t)(i % 3));
    HLL_PG_BUF_CASE(RAY_TIME,      int32_t,  p[i] = (int32_t)(i % 3));
    HLL_PG_BUF_CASE(RAY_TIMESTAMP, int64_t,  p[i] = (int64_t)(i % 3));

#undef HLL_PG_BUF_CASE

    /* SYM-W8 (the default when dict <= 255) via the public SYM constructor. */
    {
        ray_t* v = ray_sym_vec_new(RAY_SYM_W8, NROWS);
        TEST_ASSERT_NOT_NULL(v);
        v->len = NROWS;
        uint8_t* p = (uint8_t*)ray_data(v);
        for (int64_t i = 0; i < NROWS; i++) p[i] = (uint8_t)((i % 3) + 1);
        memset(pg_out, 0, sizeof pg_out);
        int rc = ray_count_distinct_approx_pg_buf(
            v, pg_idx, pg_off, pg_cnt, NG, 14, pg_out);
        TEST_ASSERT_EQ_I(rc, 0);
        for (int64_t g = 0; g < NG; g++) {
            TEST_ASSERT_FMT(pg_out[g] >= 2 && pg_out[g] <= 4,
                            "SYM-W8 pg %lld: got %lld (expected ~3)",
                            (long long)g, (long long)pg_out[g]);
        }
        ray_release(v);
    }

    /* SYM-W16 (dict > 255 forces W16) via ray_sym_vec_new directly. */
    {
        ray_t* v = ray_sym_vec_new(RAY_SYM_W16, NROWS);
        TEST_ASSERT_NOT_NULL(v);
        v->len = NROWS;
        uint16_t* p = (uint16_t*)ray_data(v);
        for (int64_t i = 0; i < NROWS; i++) p[i] = (uint16_t)((i % 3) + 1);
        memset(pg_out, 0, sizeof pg_out);
        int rc = ray_count_distinct_approx_pg_buf(
            v, pg_idx, pg_off, pg_cnt, NG, 14, pg_out);
        TEST_ASSERT_EQ_I(rc, 0);
        for (int64_t g = 0; g < NG; g++) {
            TEST_ASSERT_FMT(pg_out[g] >= 2 && pg_out[g] <= 4,
                            "SYM-W16 pg %lld: got %lld (expected ~3)",
                            (long long)g, (long long)pg_out[g]);
        }
        ray_release(v);
    }

    /* SYM-W32. */
    {
        ray_t* v = ray_sym_vec_new(RAY_SYM_W32, NROWS);
        TEST_ASSERT_NOT_NULL(v);
        v->len = NROWS;
        uint32_t* p = (uint32_t*)ray_data(v);
        for (int64_t i = 0; i < NROWS; i++) p[i] = (uint32_t)((i % 3) + 1);
        memset(pg_out, 0, sizeof pg_out);
        int rc = ray_count_distinct_approx_pg_buf(
            v, pg_idx, pg_off, pg_cnt, NG, 14, pg_out);
        TEST_ASSERT_EQ_I(rc, 0);
        for (int64_t g = 0; g < NG; g++) {
            TEST_ASSERT_FMT(pg_out[g] >= 2 && pg_out[g] <= 4,
                            "SYM-W32 pg %lld: got %lld (expected ~3)",
                            (long long)g, (long long)pg_out[g]);
        }
        ray_release(v);
    }

    /* SYM-W64. */
    {
        ray_t* v = ray_sym_vec_new(RAY_SYM_W64, NROWS);
        TEST_ASSERT_NOT_NULL(v);
        v->len = NROWS;
        int64_t* p = (int64_t*)ray_data(v);
        for (int64_t i = 0; i < NROWS; i++) p[i] = (int64_t)((i % 3) + 1);
        memset(pg_out, 0, sizeof pg_out);
        int rc = ray_count_distinct_approx_pg_buf(
            v, pg_idx, pg_off, pg_cnt, NG, 14, pg_out);
        TEST_ASSERT_EQ_I(rc, 0);
        for (int64_t g = 0; g < NG; g++) {
            TEST_ASSERT_FMT(pg_out[g] >= 2 && pg_out[g] <= 4,
                            "SYM-W64 pg %lld: got %lld (expected ~3)",
                            (long long)g, (long long)pg_out[g]);
        }
        ray_release(v);
    }

    /* I64 with HAS_NULLS — exercises the `if (hn && v == NULL_I64) continue`
     * branch in cda_pg_buf_task. */
    {
        ray_t* v = ray_vec_new(RAY_I64, NROWS);
        v->len = NROWS;
        v->attrs |= RAY_ATTR_HAS_NULLS;
        int64_t* p = (int64_t*)ray_data(v);
        for (int64_t i = 0; i < NROWS; i++) {
            p[i] = (i % 5 == 0) ? NULL_I64 : (int64_t)(i % 3);
        }
        memset(pg_out, 0, sizeof pg_out);
        int rc = ray_count_distinct_approx_pg_buf(
            v, pg_idx, pg_off, pg_cnt, NG, 14, pg_out);
        TEST_ASSERT_EQ_I(rc, 0);
        ray_release(v);
    }

    /* High-cardinality n_groups > 65536 path — drives the element-based
     * dispatch arm in ray_count_distinct_approx_pg_buf (hll.c L581-583).
     * Each group has 1 row → fast.  Use p=8 to keep per-task stack regs
     * bounded (256 bytes regs[1<<8] + 1 KB sparse_buf).
     *
     * Auxiliary int64 buffers (idx_hi, off_hi, cnt_hi, out_hi) live in
     * fresh I64 vecs so we stay on the internal allocator (no libc malloc). */
    {
        const int64_t NG_HI    = 65600;
        const int64_t NROWS_HI = 65600;
        ray_t* v_hi   = ray_vec_new(RAY_I64, NROWS_HI);
        ray_t* idx_v  = ray_vec_new(RAY_I64, NROWS_HI);
        ray_t* off_v  = ray_vec_new(RAY_I64, NG_HI);
        ray_t* cnt_v  = ray_vec_new(RAY_I64, NG_HI);
        ray_t* out_v  = ray_vec_new(RAY_I64, NG_HI);
        TEST_ASSERT_NOT_NULL(v_hi);
        TEST_ASSERT_NOT_NULL(idx_v);
        TEST_ASSERT_NOT_NULL(off_v);
        TEST_ASSERT_NOT_NULL(cnt_v);
        TEST_ASSERT_NOT_NULL(out_v);
        v_hi->len  = NROWS_HI;
        idx_v->len = NROWS_HI;
        off_v->len = NG_HI;
        cnt_v->len = NG_HI;
        out_v->len = NG_HI;
        int64_t* vp     = (int64_t*)ray_data(v_hi);
        int64_t* idx_hi = (int64_t*)ray_data(idx_v);
        int64_t* off_hi = (int64_t*)ray_data(off_v);
        int64_t* cnt_hi = (int64_t*)ray_data(cnt_v);
        int64_t* out_hi = (int64_t*)ray_data(out_v);
        for (int64_t i = 0; i < NROWS_HI; i++) {
            vp[i]     = i;
            idx_hi[i] = i;
        }
        for (int64_t g = 0; g < NG_HI; g++) {
            off_hi[g] = g;
            cnt_hi[g] = 1;
            out_hi[g] = -1;
        }
        /* Use p=8 for a tiny dense buffer footprint per task (256 bytes
         * vs 16 KB at p=14) — the n_groups > 65536 branch routes via
         * ray_pool_dispatch (element-based) instead of dispatch_n. */
        int rc = ray_count_distinct_approx_pg_buf(
            v_hi, idx_hi, off_hi, cnt_hi, NG_HI, 8, out_hi);
        TEST_ASSERT_EQ_I(rc, 0);
        /* Each group has exactly 1 distinct value → estimate ≈ 1.
         * At p=8 (m=256) the small-cardinality linear-counting branch
         * gives a near-exact answer; allow {1, 2} as the expected range. */
        int64_t ones = 0;
        for (int64_t g = 0; g < NG_HI; g++) {
            if (out_hi[g] >= 1 && out_hi[g] <= 2) ones++;
        }
        TEST_ASSERT_FMT(ones >= NG_HI - 100,
                        "got %lld single-distinct groups out of %lld",
                        (long long)ones, (long long)NG_HI);
        ray_release(out_v);
        ray_release(cnt_v);
        ray_release(off_v);
        ray_release(idx_v);
        ray_release(v_hi);
    }

    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 22: ray_count_distinct_approx_pg_stream — error guards + SYM widths
 *
 * The existing test_count_distinct_pg_stream covers the I64 happy path.
 * This test fills in:
 *   - NULL src / NULL row_gid / NULL out → -1
 *   - error src / unsupported type → -1
 *   - n_rows <= 0 / n_groups <= 0 → -1
 *   - p clamping
 *   - happy paths for I32 / I16 / U8 / BOOL / F64 / DATE / TIME / TS
 *     (each through a sub-1M-row path that still flips the type switch)
 *   - SYM widths W8 / W16 / W32 / W64 hits the four width branches
 *
 * Layout for the happy paths: NROWS = 1.05 M (just above the gate),
 * NGROUPS = 32 (within the [16, 482] streaming window), gid = i % NGROUPS,
 * val = i % 4 — each group sees 4 distinct values across ~32 K rows.
 * -------------------------------------------------------------------------- */
static test_result_t test_hll_count_distinct_approx_pg_stream_types(void) {
    ray_heap_init();
    (void)ray_sym_init();

    const int64_t NROWS   = 1100000;
    const int64_t NGROUPS = 32;

    /* Common gid array. */
    ray_t* gids = ray_vec_new(RAY_I64, NROWS);
    gids->len = NROWS;
    int64_t* gp = (int64_t*)ray_data(gids);
    for (int64_t i = 0; i < NROWS; i++) gp[i] = i % NGROUPS;

    int64_t out[32];

    /* Error guards. */
    {
        ray_t* v = ray_vec_new(RAY_I64, NROWS);
        v->len = NROWS;
        int64_t* p = (int64_t*)ray_data(v);
        for (int64_t i = 0; i < NROWS; i++) p[i] = i % 4;

        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_stream(
            NULL, gp, NROWS, NGROUPS, 14, out), -1);
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_stream(
            v, NULL, NROWS, NGROUPS, 14, out), -1);
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_stream(
            v, gp, NROWS, NGROUPS, 14, NULL), -1);
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_stream(
            v, gp, 0, NGROUPS, 14, out), -1);
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_stream(
            v, gp, NROWS, 0, 14, out), -1);

        /* Error input. */
        ray_t* err = ray_error("test", "synthetic");
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_stream(
            err, gp, NROWS, NGROUPS, 14, out), -1);
        ray_release(err);

        ray_release(v);
    }

    /* Unsupported type → -1. */
    {
        ray_t* v = ray_vec_new(RAY_GUID, NROWS);
        v->len = NROWS;
        memset(ray_data(v), 0, (size_t)NROWS * 16);
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_stream(
            v, gp, NROWS, NGROUPS, 14, out), -1);
        ray_release(v);
    }

#define HLL_PG_STREAM_CASE(TYPE, CT, ASSIGN, DISTINCT)                      \
    do {                                                                    \
        ray_t* v = ray_vec_new(TYPE, NROWS);                                \
        TEST_ASSERT_NOT_NULL(v);                                            \
        v->len = NROWS;                                                     \
        CT* p = (CT*)ray_data(v);                                           \
        for (int64_t i = 0; i < NROWS; i++) { ASSIGN; }                     \
        memset(out, 0, sizeof out);                                         \
        int rc = ray_count_distinct_approx_pg_stream(                       \
            v, gp, NROWS, NGROUPS, 14, out);                                \
        TEST_ASSERT_EQ_I(rc, 0);                                            \
        for (int64_t g = 0; g < NGROUPS; g++) {                             \
            double err = fabs((double)out[g] - (double)(DISTINCT)) /        \
                         (double)(DISTINCT);                                \
            TEST_ASSERT_FMT(err <= 0.10,                                    \
                            #TYPE " pg %lld: got %lld (expected ~%d, err=%.3f)", \
                            (long long)g, (long long)out[g],                \
                            (int)(DISTINCT), err);                          \
        }                                                                   \
        ray_release(v);                                                     \
    } while (0)

    /* gid = i % NGROUPS, val = i % 4 → each group sees vals
     * {gid % 4, (gid + NGROUPS) % 4, (gid + 2 NGROUPS) % 4, ...}.  Since
     * gcd(NGROUPS=32, 4)=4, each group sees exactly 1 distinct val (val =
     * (gid % 4)).  Use val = i % 100 instead → 100 vals % 32 distinct
     * groupings, and each group sees gcd-pattern over 100 vals: ~50 each. */

    HLL_PG_STREAM_CASE(RAY_I64,       int64_t,  p[i] = (int64_t)(i % 100), 100 / 4);  /* 25 per group */
    HLL_PG_STREAM_CASE(RAY_I32,       int32_t,  p[i] = (int32_t)(i % 100), 25);
    HLL_PG_STREAM_CASE(RAY_I16,       int16_t,  p[i] = (int16_t)(i % 100), 25);
    HLL_PG_STREAM_CASE(RAY_U8,        uint8_t,  p[i] = (uint8_t)(i % 100), 25);
    /* BOOL: gid = i % NGROUPS (32), so i & 1 aliases with the group index
     * (every gid sees only one BOOL value).  Use a non-aliasing pattern
     * — i % 7 < 4 — to give each group both true and false. */
    HLL_PG_STREAM_CASE(RAY_BOOL,      uint8_t,  p[i] = (uint8_t)((i % 7) < 4),  2);
    HLL_PG_STREAM_CASE(RAY_F64,       double,   p[i] = (double)(i % 100),  25);
    HLL_PG_STREAM_CASE(RAY_DATE,      int32_t,  p[i] = (int32_t)(i % 100), 25);
    HLL_PG_STREAM_CASE(RAY_TIME,      int32_t,  p[i] = (int32_t)(i % 100), 25);
    HLL_PG_STREAM_CASE(RAY_TIMESTAMP, int64_t,  p[i] = (int64_t)(i % 100), 25);

#undef HLL_PG_STREAM_CASE

    /* SYM width branches.  Skip values of 0 (treated as null sentinel by
     * the SYM arm) by offsetting by 1.  Use val pattern i % 100 + 1. */
#define HLL_PG_STREAM_SYM(WIDTH, CT)                                        \
    do {                                                                    \
        ray_t* v = ray_sym_vec_new((WIDTH), NROWS);                         \
        TEST_ASSERT_NOT_NULL(v);                                            \
        v->len = NROWS;                                                     \
        CT* p = (CT*)ray_data(v);                                           \
        for (int64_t i = 0; i < NROWS; i++)                                 \
            p[i] = (CT)((i % 100) + 1);                                     \
        memset(out, 0, sizeof out);                                         \
        int rc = ray_count_distinct_approx_pg_stream(                       \
            v, gp, NROWS, NGROUPS, 14, out);                                \
        TEST_ASSERT_EQ_I(rc, 0);                                            \
        for (int64_t g = 0; g < NGROUPS; g++) {                             \
            double err = fabs((double)out[g] - 25.0) / 25.0;                \
            TEST_ASSERT_FMT(err <= 0.10,                                    \
                            "SYM-W%d pg %lld: got %lld (err=%.3f)",         \
                            (int)((1 << (WIDTH)) * 8),                      \
                            (long long)g, (long long)out[g], err);          \
        }                                                                   \
        ray_release(v);                                                     \
    } while (0)

    HLL_PG_STREAM_SYM(RAY_SYM_W8,  uint8_t);
    HLL_PG_STREAM_SYM(RAY_SYM_W16, uint16_t);
    HLL_PG_STREAM_SYM(RAY_SYM_W32, uint32_t);
    HLL_PG_STREAM_SYM(RAY_SYM_W64, int64_t);

#undef HLL_PG_STREAM_SYM

    /* p clamping — p<4 → 4, p>14 → 14.  Both arms return 0 success on a
     * small happy-path input. */
    {
        ray_t* v = ray_vec_new(RAY_I64, NROWS);
        v->len = NROWS;
        int64_t* p = (int64_t*)ray_data(v);
        for (int64_t i = 0; i < NROWS; i++) p[i] = i % 10;
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_stream(
            v, gp, NROWS, NGROUPS, 2, out), 0);          /* clamped to 4 */
        TEST_ASSERT_EQ_I(ray_count_distinct_approx_pg_stream(
            v, gp, NROWS, NGROUPS, 20, out), 0);         /* clamped to 14 */
        ray_release(v);
    }

    ray_release(gids);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test 23: ray_hll_merge edge cases — sparse → sparse, sparse → dense,
 * NULL guards, precision mismatch.
 *
 * ray_hll_merge has four (sparse|dense) × (sparse|dense) arms.  The
 * dense+dense and sparse+dense arms are already exercised through the
 * pg_stream merge loop (test 18).  Here we hit:
 *   - NULL guards (dst NULL, src NULL)
 *   - precision mismatch returns silently
 *   - sparse→sparse: src sparse + dst sparse → promotes dst, then sparse-
 *     into-dense replay
 *   - sparse src + dense dst (other direction from existing coverage)
 *   - merge that triggers promote on a dst with no caller buffer (scratch
 *     calloc inside promote_to_dense) — exercises lines 85-93 of hll.c
 *     and the dense-dst path inside ray_hll_merge.
 * -------------------------------------------------------------------------- */
static test_result_t test_hll_merge_edges(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* NULL guards: silent no-op. */
    ray_hll_merge(NULL, NULL);

    /* Precision mismatch: silent no-op. */
    {
        ray_hll_t a, b;
        TEST_ASSERT_EQ_I(ray_hll_init(&a, 14), 0);
        TEST_ASSERT_EQ_I(ray_hll_init(&b, 12), 0);
        ray_hll_merge(&a, &b);                            /* m mismatch */
        ray_hll_free(&a);
        ray_hll_free(&b);
    }

    /* sparse → sparse: dst is sparse with a caller buffer.  Merge a sparse
     * src into it, which should promote dst to dense (via the caller buf
     * arm) and then replay src's sparse entries. */
    {
        uint32_t dst_sparse[RAY_HLL_SPARSE_CAP];
        uint8_t  dst_dense[1u << 14];
        uint32_t src_sparse[RAY_HLL_SPARSE_CAP];
        uint8_t  src_dense[1u << 14];

        ray_hll_t dst, src;
        ray_hll_init_sparse(&dst, 14, dst_sparse,
                            RAY_HLL_SPARSE_CAP, dst_dense);
        ray_hll_init_sparse(&src, 14, src_sparse,
                            RAY_HLL_SPARSE_CAP, src_dense);

        /* Populate both with a handful of distinct values. */
        for (int64_t i = 0; i < 50; i++) {
            ray_hll_add(&dst, ray_hash_i64(i));
            ray_hll_add(&src, ray_hash_i64(i + 10000));
        }
        ray_hll_merge(&dst, &src);
        TEST_ASSERT_NOT_NULL(dst.regs);                   /* dst promoted */
        int64_t est = ray_hll_estimate(&dst);
        /* Union should be ~100 distinct.  p=14 is very tight here. */
        TEST_ASSERT_FMT(est >= 90 && est <= 110,
                        "sparse+sparse merge: got %lld (expected ~100)",
                        (long long)est);

        ray_hll_free(&dst);
        ray_hll_free(&src);
    }

    /* sparse src + dense dst: dst has regs (allocated via ray_hll_init), src
     * is sparse.  Exercises the `src->sparse_keys` else-if branch in
     * ray_hll_merge → hll_merge_sparse_into_dense. */
    {
        ray_hll_t dst;
        TEST_ASSERT_EQ_I(ray_hll_init(&dst, 14), 0);
        for (int64_t i = 0; i < 100; i++) ray_hll_add(&dst, ray_hash_i64(i));

        uint32_t src_sparse[RAY_HLL_SPARSE_CAP];
        uint8_t  src_dense[1u << 14];
        ray_hll_t src;
        ray_hll_init_sparse(&src, 14, src_sparse,
                            RAY_HLL_SPARSE_CAP, src_dense);
        for (int64_t i = 0; i < 50; i++)
            ray_hll_add(&src, ray_hash_i64(i + 10000));

        ray_hll_merge(&dst, &src);
        int64_t est = ray_hll_estimate(&dst);
        TEST_ASSERT_FMT(est >= 135 && est <= 165,
                        "sparse→dense merge: got %lld (expected ~150)",
                        (long long)est);

        ray_hll_free(&dst);
        ray_hll_free(&src);
    }

    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: ght_layout_copy depth-invariance (review fix, unbounded-slots cut 4)
 *
 * ght_compute_layout carves ONE owned heap spill block when n_keys or
 * n_aggs exceeds GHT_INLINE (8); ght_layout_copy re-points a copy's base
 * pointers at either the copy's own inline arrays (inline src) or the
 * shared spill block (spilled src, borrowed read-only).
 *
 * The defect this test targets: a BORROWER (a copy of a spilled master)
 * has spill_hdr == NULL too — that's how "borrow, don't own" is encoded —
 * so a naive `src->spill_hdr == NULL` test in ght_layout_copy cannot tell
 * a true-inline source from a borrower source.  Copying FROM a borrower
 * (master -> b1 -> b2, exactly the group_ht_init_sized(&c->part_hts[p],
 * ..., &c->layout, ...) / group_ht_init_sized(&my_hts[p], ..., ly, ...)
 * shape used for per-partition HTs) would take the wrong branch and
 * re-point b2's bases at b2's own zeroed size-8 *_in arrays — silently
 * truncating any layout with > 8 keys/aggs two copies deep.
 *
 * The fix dispatches on STORAGE identity (src->agg_val_slot ==
 * src->agg_val_slot_in) instead of ownership (spill_hdr == NULL), which is
 * depth-invariant: this test builds a 10-key/10-agg (> GHT_INLINE) layout
 * directly via ght_compute_layout, copies it twice (master -> b1 -> b2),
 * and asserts b2's bases are pointer-identical to the master's spill bases
 * (not b2's own inline arrays) and that master/b1/b2 read identical values
 * through those bases.  Free order: borrowers (no-ops) then the owning
 * master last.
 * -------------------------------------------------------------------------- */
static test_result_t test_ght_layout_copy_depth_invariance(void) {
    ray_heap_init();
    (void)ray_sym_init();

    enum { NK = 10, NA = 10 };  /* both > GHT_INLINE (8): forces the spill path */

    int8_t key_types[NK];
    for (int i = 0; i < NK; i++) key_types[i] = RAY_I64;  /* narrow keys, no wide-key path */

    uint16_t agg_ops[NA];
    ray_t* agg_vecs[NA];
    for (int i = 0; i < NA; i++) {
        agg_ops[i] = OP_SUM;
        agg_vecs[i] = ray_vec_new(RAY_F64, 1);
        TEST_ASSERT_NOT_NULL(agg_vecs[i]);
        agg_vecs[i]->len = 1;
        ((double*)ray_data(agg_vecs[i]))[0] = 0.0;
    }

    ght_layout_t master;
    TEST_ASSERT_TRUE(ght_compute_layout(&master, NK, NA, agg_vecs, NULL,
                                        GHT_NEED_SUM, agg_ops, key_types,
                                        NULL));
    /* > GHT_INLINE on both axes: this must be a real, owned spill block. */
    TEST_ASSERT_NOT_NULL(master.spill_hdr);
    TEST_ASSERT_FALSE(master.agg_val_slot == master.agg_val_slot_in);

    ght_layout_t b1;
    ght_layout_copy(&b1, &master);
    TEST_ASSERT_NULL(b1.spill_hdr);                          /* borrows, doesn't own */
    TEST_ASSERT_EQ_PTR(b1.agg_val_slot, master.agg_val_slot); /* shares master's spill */
    TEST_ASSERT_EQ_PTR(b1.key_off,      master.key_off);
    TEST_ASSERT_EQ_PTR(b1.agg_flags,    master.agg_flags);
    TEST_ASSERT_EQ_PTR(b1.wide_key_esz, master.wide_key_esz);
    TEST_ASSERT_EQ_PTR(b1.agg_flags2,       master.agg_flags2);
    TEST_ASSERT_EQ_PTR(b1.agg_null_sentinel, master.agg_null_sentinel);
    TEST_ASSERT_EQ_PTR(b1.agg_dom,          master.agg_dom);
    TEST_ASSERT_EQ_PTR(b1.key_flags,        master.key_flags);
    TEST_ASSERT_EQ_PTR(b1.wide_key_type,    master.wide_key_type);

    /* The bug: copying FROM a borrower.  b1.spill_hdr == NULL looks
     * identical to a true-inline layout to the old (fixed) spill_hdr-based
     * test, so the buggy branch would re-point b2 at b2's OWN inline
     * arrays instead of the shared spill block. */
    ght_layout_t b2;
    ght_layout_copy(&b2, &b1);
    TEST_ASSERT_NULL(b2.spill_hdr);
    TEST_ASSERT_EQ_PTR(b2.agg_val_slot, master.agg_val_slot);
    TEST_ASSERT_EQ_PTR(b2.key_off,      master.key_off);
    TEST_ASSERT_EQ_PTR(b2.agg_flags,    master.agg_flags);
    TEST_ASSERT_EQ_PTR(b2.wide_key_esz, master.wide_key_esz);
    TEST_ASSERT_EQ_PTR(b2.agg_flags2,       master.agg_flags2);
    TEST_ASSERT_EQ_PTR(b2.agg_null_sentinel, master.agg_null_sentinel);
    TEST_ASSERT_EQ_PTR(b2.agg_dom,          master.agg_dom);
    TEST_ASSERT_EQ_PTR(b2.key_flags,        master.key_flags);
    TEST_ASSERT_EQ_PTR(b2.wide_key_type,    master.wide_key_type);
    /* The failure signature the bug would produce, explicitly ruled out:
     * b2 re-pointed at its own inline storage instead of the spill. */
    TEST_ASSERT_FALSE(b2.agg_val_slot == b2.agg_val_slot_in);
    TEST_ASSERT_FALSE(b2.key_off == b2.key_off_in);

    /* All three read identical values through their (possibly distinct
     * struct, but pointer-identical base) views. */
    for (int a = 0; a < NA; a++) {
        TEST_ASSERT_EQ_I(master.agg_val_slot[a], b1.agg_val_slot[a]);
        TEST_ASSERT_EQ_I(master.agg_val_slot[a], b2.agg_val_slot[a]);
        TEST_ASSERT_EQ_I(master.agg_flags[a],    b2.agg_flags[a]);
    }
    for (int k = 0; k <= NK; k++) {
        TEST_ASSERT_EQ_I(master.key_off[k], b1.key_off[k]);
        TEST_ASSERT_EQ_I(master.key_off[k], b2.key_off[k]);
    }

    /* Inline leg of the copy dispatch: a true-inline (≤ GHT_INLINE) source
     * must have its copy RE-POINTED at the destination's own inline arrays,
     * never left aliasing the source's — the mirror of the spill leg above. */
    ght_layout_t inl;
    TEST_ASSERT_TRUE(ght_compute_layout(&inl, 2, 2, agg_vecs, NULL,
                                        GHT_NEED_SUM, agg_ops, key_types,
                                        NULL));
    TEST_ASSERT_NULL(inl.spill_hdr);
    TEST_ASSERT_TRUE(inl.agg_val_slot == inl.agg_val_slot_in);
    ght_layout_t ic;
    ght_layout_copy(&ic, &inl);
    TEST_ASSERT_NULL(ic.spill_hdr);
    TEST_ASSERT_TRUE(ic.agg_val_slot == ic.agg_val_slot_in);   /* its OWN inline */
    TEST_ASSERT_FALSE(ic.agg_val_slot == inl.agg_val_slot);    /* not the source's */
    TEST_ASSERT_TRUE(ic.key_off == ic.key_off_in);
    ght_layout_free(&ic);
    ght_layout_free(&inl);

    /* Free order: borrowers first (no-ops — dst->spill_hdr is NULL for
     * both), the owning master last (actually frees the block). Freeing
     * a borrower must never touch the master's block. */
    ght_layout_free(&b2);
    ght_layout_free(&b1);
    TEST_ASSERT_NOT_NULL(master.spill_hdr);  /* untouched by borrower frees */
    ght_layout_free(&master);
    TEST_ASSERT_NULL(master.spill_hdr);

    for (int i = 0; i < NA; i++) ray_release(agg_vecs[i]);

    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Packed-key eligibility: F64 keys must never join the packed lane path.
 * read_col_i64 — which the packed stagers use to load every lane — does not
 * decode F64, so a packed F64 key would hash and compare the wrong bits; the
 * exclusion also keeps the packed lanes clear of the -0.0 canonicalisation
 * the F64 key builders apply (group_key_f64_bits, #407).  No rfl-level
 * assertion can pin the predicate itself (every layout now agrees on the
 * ±0.0 answer), so it is asserted directly here.
 * -------------------------------------------------------------------------- */
static test_result_t test_ght_packed_key_excludes_f64(void) {
    ray_heap_init();
    (void)ray_sym_init();

    uint16_t agg_ops[1] = { OP_SUM };
    ray_t* agg_vecs[1] = { ray_vec_new(RAY_F64, 1) };
    TEST_ASSERT_NOT_NULL(agg_vecs[0]);
    agg_vecs[0]->len = 1;
    ((double*)ray_data(agg_vecs[0]))[0] = 0.0;

    int8_t key_types[2] = { RAY_I64, RAY_I64 };
    ght_layout_t ly;
    TEST_ASSERT_TRUE(ght_compute_layout(&ly, 2, 1, agg_vecs, NULL,
                                        GHT_NEED_SUM, agg_ops, key_types,
                                        NULL));
    TEST_ASSERT_TRUE(ly.packed_key);      /* integer keys: packed */
    ght_layout_free(&ly);

    key_types[1] = RAY_F64;
    TEST_ASSERT_TRUE(ght_compute_layout(&ly, 2, 1, agg_vecs, NULL,
                                        GHT_NEED_SUM, agg_ops, key_types,
                                        NULL));
    TEST_ASSERT_FALSE(ly.packed_key);     /* any F64 key: excluded */
    ght_layout_free(&ly);

    ray_release(agg_vecs[0]);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Fused grouped count-distinct kernel (src/ops/cdfuse.c)
 * -------------------------------------------------------------------------- */

/* Full O(n) reference check of a ray_cd_fused result against the row-major
 * key/value arrays the caller generated.  Verifies, for EVERY group: the key
 * (in first-seen order), the distinct count, and the _first row — plus that
 * the emitted _first column is strictly increasing.  Key values must lie in
 * [0,nk), value values in [0,nv). */
static test_result_t cdf_verify(ray_t* r, const int64_t* kref, const int64_t* vref,
                                int64_t n, int64_t nk, int64_t nv) {
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT(r->type == RAY_TABLE, "fused cd returns a table");

    int64_t* exp_cnt = (int64_t*)calloc((size_t)nk, sizeof(int64_t));
    int64_t* exp_first = (int64_t*)malloc((size_t)nk * sizeof(int64_t));
    int64_t* exp_key = (int64_t*)malloc((size_t)nk * sizeof(int64_t));
    char* seen = (char*)calloc((size_t)nk * (size_t)nv, 1);
    TEST_ASSERT_NOT_NULL(exp_cnt);
    TEST_ASSERT_NOT_NULL(exp_first);
    TEST_ASSERT_NOT_NULL(exp_key);
    TEST_ASSERT_NOT_NULL(seen);
    for (int64_t i = 0; i < nk; i++) exp_first[i] = -1;

    int64_t exp_ng = 0;
    for (int64_t i = 0; i < n; i++) {
        int64_t kk = kref[i], vv = vref[i];
        if (exp_first[kk] < 0) { exp_first[kk] = i; exp_key[exp_ng++] = kk; }
        char* slot = &seen[kk * nv + vv];
        if (!*slot) { *slot = 1; exp_cnt[kk]++; }
    }

    ray_t* keys = ray_table_get_col_idx(r, 0);
    ray_t* cnts = ray_table_get_col_idx(r, 1);
    ray_t* firsts = ray_table_get_col_idx(r, 2);
    TEST_ASSERT_NOT_NULL(keys);
    TEST_ASSERT_NOT_NULL(cnts);
    TEST_ASSERT_NOT_NULL(firsts);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), exp_ng);
    const int64_t* gk = (const int64_t*)ray_data(keys);
    const int64_t* gc = (const int64_t*)ray_data(cnts);
    const int64_t* gf = (const int64_t*)ray_data(firsts);
    for (int64_t g = 0; g < exp_ng; g++) {
        TEST_ASSERT_FMT(gk[g] == exp_key[g],
                        "group %lld key: got %lld, expected %lld",
                        (long long)g, (long long)gk[g], (long long)exp_key[g]);
        TEST_ASSERT_FMT(gc[g] == exp_cnt[exp_key[g]],
                        "group %lld (key %lld) count: got %lld, expected %lld",
                        (long long)g, (long long)exp_key[g], (long long)gc[g],
                        (long long)exp_cnt[exp_key[g]]);
        TEST_ASSERT_FMT(gf[g] == exp_first[exp_key[g]],
                        "group %lld (key %lld) _first: got %lld, expected %lld",
                        (long long)g, (long long)exp_key[g], (long long)gf[g],
                        (long long)exp_first[exp_key[g]]);
        TEST_ASSERT_FMT(g == 0 || gf[g] > gf[g - 1],
                        "_first not strictly increasing at group %lld", (long long)g);
    }
    free(exp_cnt); free(exp_first); free(exp_key); free(seen);
    PASS();
}

static test_result_t test_cd_fused_basic(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* 300000 rows, 1000 keys, 3 distinct values per key (see the rfl pin).
     * Row count is >= CDF_MIN_ROWS so the kernel's admission gate passes;
     * the key/value shape mirrors the brief's 200-key sketch. */
    int64_t n = 300000, nk = 1000, nv = 3000;
    ray_t* k = ray_vec_new(RAY_I64, n);
    ray_t* v = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(k);
    TEST_ASSERT_NOT_NULL(v);
    int64_t* kd = (int64_t*)ray_data(k);
    int64_t* vd = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) { kd[i] = i % nk; vd[i] = i % nv; }
    k->len = n; v->len = n;

    ray_t* r = ray_cd_fused(k, v, n);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), nk);
    /* stable first-seen order: key i at row i for this data */
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(r, 0)))[0], 0);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(r, 0)))[nk - 1], nk - 1);
    test_result_t chk = cdf_verify(r, kd, vd, n, nk, nv);
    if (chk.status != TEST_PASS) return chk;
    int64_t total = 0;
    for (int64_t g = 0; g < nk; g++)
        total += ((int64_t*)ray_data(ray_table_get_col_idx(r, 1)))[g];
    TEST_ASSERT_EQ_I(total, nk * 3);   /* 3 distinct values per key */
    ray_release(r); ray_release(k); ray_release(v);

    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Interleaved keys: first occurrences are NOT monotonic in key value, so the
 * emitted order genuinely exercises the cross-partition first_row sort and the
 * per-record first_row MIN.  Distinct counts differ between groups. */
static test_result_t test_cd_fused_interleaved(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n = 300000, nk = 997, nv = 1013;
    ray_t* k = ray_vec_new(RAY_I64, n);
    ray_t* v = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(k);
    TEST_ASSERT_NOT_NULL(v);
    int64_t* kd = (int64_t*)ray_data(k);
    int64_t* vd = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) {
        kd[i] = (i * 391) % nk;   /* 391 coprime with 997 → scrambled order */
        vd[i] = (i * 7) % nv;
    }
    k->len = n; v->len = n;

    ray_t* r = ray_cd_fused(k, v, n);
    TEST_ASSERT_NOT_NULL(r);
    test_result_t chk = cdf_verify(r, kd, vd, n, nk, nv);
    if (chk.status != TEST_PASS) return chk;
    /* keys are emitted in first-seen (not sorted) order for this pattern */
    const int64_t* gk = (const int64_t*)ray_data(ray_table_get_col_idx(r, 0));
    int sorted = 1;
    for (int64_t g = 1; g < ray_table_nrows(r); g++)
        if (gk[g] < gk[g - 1]) { sorted = 0; break; }
    TEST_ASSERT(!sorted, "emitted key order must be first-seen, not sorted");
    ray_release(r); ray_release(k); ray_release(v);

    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* q08 shape: low-cardinality key (200), heavy skew (key 0 owns half the rows),
 * high-cardinality values.  Key-hash partitioning serialized phase 2 on the
 * fat key here; pair-hash partitioning must still produce the exact answer. */
static test_result_t test_cd_fused_skewed(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n = 300000, nk = 200, nv = 50021;
    ray_t* k = ray_vec_new(RAY_I64, n);
    ray_t* v = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(k);
    TEST_ASSERT_NOT_NULL(v);
    int64_t* kd = (int64_t*)ray_data(k);
    int64_t* vd = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) {
        /* every other row goes to key 0 → key 0 owns 50% of the table */
        kd[i] = (i & 1) ? 1 + ((i / 2) % (nk - 1)) : 0;
        vd[i] = (i * 2654435761u) % nv;   /* high-cardinality values */
    }
    k->len = n; v->len = n;

    ray_t* r = ray_cd_fused(k, v, n);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), nk);
    test_result_t chk = cdf_verify(r, kd, vd, n, nk, nv);
    if (chk.status != TEST_PASS) return chk;
    ray_release(r); ray_release(k); ray_release(v);

    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Tables that start at 1024 slots and double (phase 2): four million rows
 * over 1024 partitions.  Three keys over a million values each, the last
 * 1.2M rows repeating pairs seen before the pair tables doubled, so a pair
 * lost in a doubling is counted twice; and 262144 keys of sixteen values,
 * so the key tables double too (a key lost there opens a second group that
 * phase 3 joins again: only a crash or a hang would show).  Every group is
 * checked against the reference: key, count and first row. */
static test_result_t test_cd_fused_tables_grow(void) {
    ray_heap_init();
    (void)ray_sym_init();
    const int64_t n = 4194304;
    const struct { int64_t nk, nv; int many_keys; } cases[] = {
        { 3, 1000000, 0 },
        { 262144, 16, 1 },
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        ray_t* k = ray_vec_new(RAY_I64, n);
        ray_t* v = ray_vec_new(RAY_I64, n);
        TEST_ASSERT_NOT_NULL(k);
        TEST_ASSERT_NOT_NULL(v);
        int64_t* kd = (int64_t*)ray_data(k);
        int64_t* vd = (int64_t*)ray_data(v);
        for (int64_t i = 0; i < n; i++) {
            if (cases[c].many_keys) { kd[i] = i % 262144; vd[i] = i / 262144; }
            else                    { kd[i] = i % 3;      vd[i] = i % 1000000; }
        }
        k->len = n; v->len = n;
        ray_t* r = ray_cd_fused(k, v, n);
        TEST_ASSERT_FMT(r != NULL, "case %zu: the fused kernel declined", c);
        test_result_t chk = cdf_verify(r, kd, vd, n, cases[c].nk, cases[c].nv);
        if (chk.status != TEST_PASS) return chk;
        ray_release(r); ray_release(k); ray_release(v);
    }
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Self-correlated columns: v == k on every row.  A symmetric pair-hash combine
 * (hash(k) ^ hash(v)) cancels to zero here, sending every row to partition 0 at
 * dedupe slot 0 — a single serial probe cluster that took minutes on 20M rows.
 * At 300K rows the query completes either way, so this test guards the SHAPE's
 * correctness while the asymmetric combine in cdf_p1_fn guards the cliff. */
static test_result_t test_cd_fused_self(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n = 300000, nk = 200;
    ray_t* k = ray_vec_new(RAY_I64, n);
    ray_t* v = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(k);
    TEST_ASSERT_NOT_NULL(v);
    int64_t* kd = (int64_t*)ray_data(k);
    int64_t* vd = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) { kd[i] = i % nk; vd[i] = kd[i]; }
    k->len = n; v->len = n;

    ray_t* r = ray_cd_fused(k, v, n);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), nk);
    test_result_t chk = cdf_verify(r, kd, vd, n, nk, nk);
    if (chk.status != TEST_PASS) return chk;
    /* v == k → exactly one distinct value per key */
    const int64_t* gc = (const int64_t*)ray_data(ray_table_get_col_idx(r, 1));
    for (int64_t g = 0; g < nk; g++) TEST_ASSERT_EQ_I(gc[g], 1);
    ray_release(r); ray_release(k); ray_release(v);

    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Narrow column types: I32 key, I16 value (read_col_i64 widening path). */
static test_result_t test_cd_fused_narrow_types(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n = 300000, nk = 1000, nv = 300;
    ray_t* k = ray_vec_new(RAY_I32, n);
    ray_t* v = ray_vec_new(RAY_I16, n);
    ray_t* kr = ray_vec_new(RAY_I64, n);
    ray_t* vr = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(k);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_NOT_NULL(kr);
    TEST_ASSERT_NOT_NULL(vr);
    int32_t* kd = (int32_t*)ray_data(k);
    int16_t* vd = (int16_t*)ray_data(v);
    int64_t* kd64 = (int64_t*)ray_data(kr);
    int64_t* vd64 = (int64_t*)ray_data(vr);
    for (int64_t i = 0; i < n; i++) {
        kd64[i] = (i * 13) % nk;
        vd64[i] = (i * 3) % nv;
        kd[i] = (int32_t)kd64[i];
        vd[i] = (int16_t)vd64[i];
    }
    k->len = n; v->len = n; kr->len = n; vr->len = n;

    ray_t* r = ray_cd_fused(k, v, n);
    TEST_ASSERT_NOT_NULL(r);
    test_result_t chk = cdf_verify(r, kd64, vd64, n, nk, nv);
    if (chk.status != TEST_PASS) return chk;
    ray_release(r);
    ray_release(k); ray_release(v); ray_release(kr); ray_release(vr);

    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_repeat_f64_failures(void) {
#ifndef DEBUG
    SKIP("requires cancellation and allocation hooks");
#else
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    TEST_ASSERT_NOT_NULL(rt);
    ray_t* scratch = NULL;
    ray_t* r = ray_reduce_repeat_f64(OP_SUM, 0.1, 3, &scratch);
    TEST_ASSERT_TRUE(r && r->type == -RAY_F64);
    ray_release(r);

    /* A failed grow leaves the group's previous scratch owned and usable. */
    ray_t* old = scratch;
    ray_alloc_fail_set_for_test(1, 1);
    r = ray_reduce_repeat_f64(OP_PROD, 1.0, N, &scratch);
    ray_alloc_fail_set_for_test(0, 0);
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r) && !strcmp(ray_err_code(r), "oom"));
    ray_error_free(r);
    TEST_ASSERT_TRUE(scratch == old);

    /* Interrupt after the first chunk, while replaying full partials. */
    ray_test_cancel_at_poll(4);
    r = ray_reduce_repeat_f64(OP_PROD, 1.0, N, &scratch);
    ray_test_cancel_at_poll(0);
    ray_clear_interrupt();
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r) && !strcmp(ray_err_code(r), "cancel"));
    ray_error_free(r);
    old = scratch;
    r = ray_reduce_repeat_f64(OP_SUM, 0.5, 1000000, &scratch);
    TEST_ASSERT_TRUE(scratch == old && r && r->type == -RAY_F64 && r->f64 == 500000.0);
    ray_release(r);
    ray_release(scratch);

    /* The evaluator must unwind its group state and accept the next query. */
    const char* q = "(first (at (select {r: (+ 0 (sum (eval 0.5))) from: T by: w}) 'r))";
    r = ray_eval_str("(set T (table [w] (list (take 0 200000))))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    ray_test_cancel_at_poll(12);
    r = ray_eval_str(q);
    ray_test_cancel_at_poll(0);
    ray_clear_interrupt();
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r) && !strcmp(ray_err_code(r), "cancel"));
    ray_error_free(r);
    r = ray_eval_str(q);
    TEST_ASSERT_TRUE(r && r->type == -RAY_F64 && r->f64 == 100000.0);
    ray_release(r);
    ray_runtime_destroy(rt);
    PASS();
#endif
}

/* --------------------------------------------------------------------------
 * An aggregate select on a small thread, as the first query of a fresh
 * process: it answers right or raises limit, and never ends on a signal.
 * #3489: in an optimized clang build the 9 KB plan of a dotted name was
 * inlined into sym_intern_h, so every intern, one that finds its name
 * included, took it before any check of the group's; and on a stack just
 * past exec_group_v2_run's check the limit error itself (vsnprintf, bound
 * lazily) ran off the end.  #3496: a computed input or key, a where:
 * predicate (expr_full_block's encoded view), a where: with by:
 * (agg_sel_bounds_fn's row chunk) and a keyless reduction
 * (scalar_red_chunk_fn) each took a frame of 20 to 50 KB with no check of
 * the room left before it.
 * -------------------------------------------------------------------------- */

/* A child's statuses: none is 0 or 1, which a sanitizer's report of a signal
 * exits with. */
enum { COLD_ANSWER = 10, COLD_LIMIT, COLD_ERROR, COLD_WRONG, COLD_NULL };

#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
/* The swept queries, by index: #3489's first, then #3496's, the last of
 * them with an `in` predicate, then #3634's holistic keyless one.  pdI has
 * n = 1 .. R and k = 1 for its first (R + 1) / 2 rows, 2 for the rest:
 * [1 2 3] and [1 1 2] at R = 3. */
static const char* const cold_queries[] = {
    "(select {r: (sum n) from: pdI by: k})",
    "(select {r: (sum (+ n 1)) from: pdI by: k})",
    "(select {r: (sum n) from: pdI by: (+ k 1)})",
    "(select {r: (sum n) from: pdI where: (> n 1) by: k})",
    "(select {r: (sum n) from: pdI})",
    "(select {r: (sum n) from: pdI where: (> n 1)})",
    "(select {r: (sum n) from: pdI where: (in k [2]) by: k})",
    "(select {r: (med n) from: pdI})",
};
enum { COLD_NQ = sizeof cold_queries / sizeof *cold_queries };

/* The answer of query q over R rows: its r column, *nr long. */
static void cold_expect(int q, int64_t rows, int64_t r[2], int* nr) {
    int64_t h = (rows + 1) / 2, a = h * (h + 1) / 2, s = rows * (rows + 1) / 2;
    *nr = 2; r[0] = a; r[1] = s - a;
    switch (q) {
    case 1: r[0] += h; r[1] += rows - h; break;
    case 3: r[0] -= 1; break;
    case 4: *nr = 1; r[0] = s; break;
    case 5: *nr = 1; r[0] = s - 1; break;
    case 6: *nr = 1; r[0] = s - a; break;
    case 7: *nr = 1; break;   /* an F64, which cold_check works out */
    default: break;
    }
}

typedef struct { int q, kb, depth, rows, out; const char* dir; ray_t* res; } cold_arg_t;

/* Its status for an error: limit, or the parser's own refusal of a deep
 * text on a stack this small, is COLD_LIMIT. */
static int cold_err(ray_t* r, const cold_arg_t* a, const char* what) {
    const char* m = ray_err_msg(r);
    bool parse = strcmp(ray_err_code(r), "parse") == 0 && m && strstr(m, "thread's stack");
    int out = strcmp(ray_err_code(r), "limit") == 0 || parse ? COLD_LIMIT : COLD_ERROR;
    if (out == COLD_ERROR)
        fprintf(stderr, "stack_cold: %s %s (%s) of query %d at depth %d on %d KB\n",
                what, ray_err_code(r), m ? m : "", a->q, a->depth, a->kb);
    ray_error_free(r);
    return out;
}

static void* cold_worker(void* p) {
    cold_arg_t* a = p;
    ray_vm_t* vm = calloc(1, sizeof *vm);
    if (!vm) { a->out = 125; return NULL; }
    ray_vm_init(vm, -1);
    __VM = vm;
    char text[640], *t = text;
    if (a->dir)
        snprintf(text, sizeof text, "(set pdI (.db.splayed.get \"%s/t/\"))", a->dir);
    else if (a->rows == 3)
        snprintf(text, sizeof text, "(set pdI (table [n k] (list [1 2 3] [1 1 2])))");
    else
        text[0] = '\0';   /* made on the main thread */
    if (text[0]) {
        ray_t* s = ray_eval_str(text);
        if (!s) { a->out = COLD_NULL; return NULL; }
        if (RAY_IS_ERR(s)) { a->out = cold_err(s, a, "setup"); return NULL; }
        ray_release(s);
    }
    for (int i = 0; i < a->depth; i++) t += sprintf(t, "(do ");
    t += sprintf(t, "%s", cold_queries[a->q]);
    for (int i = 0; i < a->depth; i++) *t++ = ')';
    *t = '\0';
    ray_t* r = ray_eval_str(text);
    if (!r) a->out = COLD_NULL;
    else if (RAY_IS_ERR(r)) a->out = cold_err(r, a, "query");
    else { a->res = r; a->out = COLD_ANSWER; }   /* checked on the main thread */
    return NULL;
}

/* COLD_ANSWER when res is query q's answer over R rows, else COLD_WRONG. */
static int cold_check(ray_t* res, int q, int64_t rows) {
    int64_t want[2]; int nr;
    cold_expect(q, rows, want, &nr);
    if (res->type != RAY_TABLE || ray_table_nrows(res) != nr) return COLD_WRONG;
    ray_t* col = ray_table_get_col(res, ray_sym_intern("r", 1));
    if (q == 7)   /* the median of 1 .. R */
        return col && col->type == RAY_F64 && col->len == 1 &&
               ((const double*)ray_data(col))[0] * 2 == (double)(rows + 1) ? COLD_ANSWER : COLD_WRONG;
    if (!col || col->type != RAY_I64 || col->len != nr) return COLD_WRONG;
    for (int i = 0; i < nr; i++)
        if (((const int64_t*)ray_data(col))[i] != want[i]) return COLD_WRONG;
    return COLD_ANSWER;
}

/* The stack ray_sym_intern is left for a name already in the table: far
 * under the 9 KB the plan took, and far over what the lookup takes. */
enum { SYM_LOOKUP_ROOM = 4 << 10 };
static int64_t sym_lookup_got;
static __attribute__((noinline)) void sym_lookup_call(volatile char* low) {
    sym_lookup_got = ray_sym_intern("pdI", 3);
    low[0] = 0;
}
static __attribute__((noinline)) void sym_lookup_low(size_t take) {
    char low[take];   /* the stack down to the room left */
    sym_lookup_call(low);
}
static void* sym_lookup_worker(void* p) {
    int* out = p;
    int64_t id = ray_sym_intern("pdI", 3);
    uintptr_t lo, hi, here = (uintptr_t)__builtin_frame_address(0);
    if (id < 0 || !ray_thread_stack_bounds(&lo, &hi) || here <= lo + 2 * SYM_LOOKUP_ROOM) { *out = 121; return NULL; }
    sym_lookup_low(here - lo - SYM_LOOKUP_ROOM);
    *out = sym_lookup_got == id ? COLD_ANSWER : COLD_WRONG;
    return NULL;
}
#endif

/* --child group/stack_cold query Q KB DEPTH ROWS [DIR]: query Q of
 * cold_queries in DEPTH (do ...) over ROWS rows (3 or more), or over the
 * table stored in DIR, on a thread of KB KB: COLD_ANSWER when it answers
 * right, COLD_LIMIT when it raises limit (or the parser refuses its text
 * for the stack), else COLD_ERROR, COLD_WRONG or COLD_NULL.
 * --child group/stack_cold store DIR: stores the 3-row pdI, compressed, in
 * DIR; 0 when it did.
 * --child group/stack_cold lookup: ray_sym_intern of a known name with 4 KB
 * of the stack left, COLD_ANSWER when it finds it.  120 and up: could not
 * run. */
#if !defined(_WIN32)
int group_child_stack_cold(int argc, char** argv) {
#if defined(RAY_OS_WINDOWS) || defined(RAY_OS_WASM)
    (void)argc; (void)argv;
    return 126;
#else
    if (argc == 2 && strcmp(argv[0], "store") == 0) {
        if (ray_runtime_create(0, NULL) == NULL) return 122;
        char text[640];
        snprintf(text, sizeof text,
                 "(.db.splayed.set \"%s/t/\" (table [n k] (list [1 2 3] [1 1 2])) {compress: true})", argv[1]);
        ray_t* r = ray_eval_str(text);
        int rc = r && !RAY_IS_ERR(r) ? 0 : 121;
        if (r && RAY_IS_ERR(r)) { fprintf(stderr, "stack_cold store: %s\n", ray_err_code(r)); ray_error_free(r); }
        else if (r) ray_release(r);
        return rc;
    }
    bool query = (argc == 5 || argc == 6) && strcmp(argv[0], "query") == 0;
    if (!query && !(argc == 1 && strcmp(argv[0], "lookup") == 0)) return 120;
    cold_arg_t a = { 0, 256, 0, 3, 124, NULL, NULL };
    if (query) {
        a.q = atoi(argv[1]); a.kb = atoi(argv[2]); a.depth = atoi(argv[3]); a.rows = atoi(argv[4]);
        if (argc == 6) a.dir = argv[5];
    }
    if (a.q < 0 || a.q >= COLD_NQ || a.kb <= 0 || a.depth < 0 || a.depth > 64 || a.rows < 3) return 120;
    if (ray_runtime_create(0, NULL) == NULL) return 122;
    if (a.rows != 3 && !a.dir) {
        /* the table only: its arithmetic is not what the sweep is about */
        char text[200];
        snprintf(text, sizeof text, "(set pdI (table [n k] (list (+ 1 (til %d)) (+ 1 (div (* 2 (til %d)) %d)))))",
                 a.rows, a.rows, a.rows);
        ray_t* s = ray_eval_str(text);
        if (!s || RAY_IS_ERR(s)) { if (s) ray_error_free(s); return 121; }
        ray_release(s);
    }
    pthread_attr_t attr; pthread_t worker;
    if (pthread_attr_init(&attr) != 0) return 123;
    size_t bytes = (size_t)a.kb * 1024;
    int rc = pthread_attr_setstacksize(&attr, bytes);
    /* macOS takes only whole pages (16 KB on arm64): the next one up */
    long page = sysconf(_SC_PAGESIZE);
    if (rc == EINVAL && page > 0) rc = pthread_attr_setstacksize(&attr, (bytes + (size_t)page - 1) / (size_t)page * (size_t)page);
    /* a guard wider than any frame: a frame larger than the default guard
     * page could step over it and write another mapping unseen (a query
     * "answered" so below its first real answer, #3496); and as wide as
     * the frame the lookup must not take.  A write anywhere in it faults. */
    if (!rc) rc = pthread_attr_setguardsize(&attr, (size_t)64 << 10);
    if (!rc) rc = query ? pthread_create(&worker, &attr, cold_worker, &a)
                        : pthread_create(&worker, &attr, sym_lookup_worker, &a.out);
    pthread_attr_destroy(&attr);
    if (rc || pthread_join(worker, NULL) != 0) return 124;
    if (a.res) {
        a.out = cold_check(a.res, a.q, a.rows);
        if (a.out == COLD_WRONG)
            fprintf(stderr, "stack_cold: wrong answer of query %d at depth %d on %d KB\n", a.q, a.depth, a.kb);
        ray_release(a.res);
    }
    return a.out;
#endif
}
#endif

#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM) && (defined(RAY_STACK_SANITIZED) || defined(__OPTIMIZE__))
/* Queries qs[0 .. nq) at depths ds[0 .. nd) over ROWS rows (or the table in
 * dir) on every stack of LO + i * STEP up to HI KB, a fresh process each,
 * eight at a time.  The cases that neither answered right nor raised limit,
 * the first described in first; answered[i] counts qs[i]'s answers. */
static int cold_sweep_in(const int* qs, int nq, const int* ds, int nd, int rows, const char* dir,
                         int lo, int hi, int step, int* answered, char* first, size_t cap) {
    enum { PAR = 8 };
    const int ncase = ((hi - lo) / step + 1) * nq * nd;
    int pids[PAR], cases[PAR], running = 0, next = 0, bad = 0;
    for (int i = 0; i < nq; i++) answered[i] = 0;
    first[0] = '\0';
    while (next < ncase || running) {
        while (running < PAR && next < ncase) {
            char qv[16], kbs[16], dv[16], rv[16];
            int c = next, d = c % nd, q = c / nd % nq, kb = lo + c / nd / nq * step;
            snprintf(qv, sizeof qv, "%d", qs[q]);
            snprintf(kbs, sizeof kbs, "%d", kb);
            snprintf(dv, sizeof dv, "%d", ds[d]);
            snprintf(rv, sizeof rv, "%d", rows);
            const char* args[] = { "query", qv, kbs, dv, rv, dir, NULL };
            int pid = test_child_spawn("group/stack_cold", args);
            if (pid <= 0) { snprintf(first, cap, "could not start the child for %d KB", kb); return -1; }
            pids[running] = pid; cases[running++] = next++;
        }
        int st = 0, pid = waitpid(-1, &st, 0);
        if (pid <= 0) { snprintf(first, cap, "waitpid failed with %d running", running); return -1; }
        int i = 0;
        while (i < running && pids[i] != pid) i++;
        if (i == running) continue;   /* not one of ours */
        int c = cases[i];
        pids[i] = pids[--running]; cases[i] = cases[running];
        int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        if (code == COLD_ANSWER) answered[c / nd % nq]++;
        if (code == COLD_ANSWER || code == COLD_LIMIT) continue;
        if (!bad++)
            snprintf(first, cap, "%s %d: query %d at depth %d over %d rows%s on a stack of %d KB",
                     WIFSIGNALED(st) ? "signal" : "status", WIFSIGNALED(st) ? WTERMSIG(st) : code,
                     qs[c / nd % nq], ds[c % nd], rows, dir ? " stored" : "", lo + c / nd / nq * step);
    }
    return bad;
}
#endif
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM) && !defined(RAY_STACK_SANITIZED) && defined(__OPTIMIZE__)
/* Every stack from 128 to 640 KB in 1 KB steps. */
static int cold_sweep(const int* qs, int nq, const int* ds, int nd, int rows, const char* dir,
                      int* answered, char* first, size_t cap) {
    return cold_sweep_in(qs, nq, ds, nd, rows, dir, 128, 640, 1, answered, first, cap);
}
#endif

/* Unoptimized or sanitized, ray_select_body's own frame overflows a stack
 * of up to 600 KB before the group is reached: optimized builds only. */
#if defined(RAY_OS_WINDOWS) || defined(RAY_OS_WASM)
#define COLD_SWEEP_SKIP() SKIP("requires POSIX thread stack attributes and a child process")
#elif defined(RAY_STACK_SANITIZED) || !defined(__OPTIMIZE__)
#define COLD_SWEEP_SKIP() SKIP("unoptimized or sanitized, the select's own frames overflow first")
#else
#define COLD_SWEEP_SKIP() ((void)0)
#define COLD_SWEEP(QS, DS, ROWS, DIR) do {                                                   \
        int answered_[COLD_NQ]; char first_[200];                                            \
        enum { NQ_ = sizeof (QS) / sizeof *(QS), ND_ = sizeof (DS) / sizeof *(DS) };          \
        int bad_ = cold_sweep((QS), NQ_, (DS), ND_, (ROWS), (DIR), answered_, first_, sizeof first_); \
        TEST_ASSERT_FMT(bad_ >= 0, "%s", first_);                                            \
        TEST_ASSERT_FMT(bad_ == 0, "%d of %d cases neither answered right nor raised limit, the first: %s", \
                        bad_, (int)(513 * NQ_ * ND_), first_);                               \
        for (int i_ = 0; i_ < NQ_; i_++)                                                     \
            TEST_ASSERT_FMT(answered_[i_] > 0, "query %d never answered, up to 640 KB", (QS)[i_]); \
    } while (0)
#endif

/* #3489's query at eight depths. */
static test_result_t test_keyed_stack_cold(void) {
    COLD_SWEEP_SKIP();
#ifdef COLD_SWEEP
    static const int qs[] = { 0 }, ds[] = { 0, 1, 2, 4, 8, 16, 32, 64 };
    COLD_SWEEP(qs, ds, 3, NULL);
    PASS();
#endif
}

/* #3496: a computed aggregate input, a computed key. */
static test_result_t test_expr_stack_cold(void) {
    COLD_SWEEP_SKIP();
#ifdef COLD_SWEEP
    static const int qs[] = { 1, 2 }, ds[] = { 0, 8, 64 };
    COLD_SWEEP(qs, ds, 3, NULL);
    PASS();
#endif
}

/* #3496: where: with by:, by a comparison and by `in`. */
static test_result_t test_where_by_stack_cold(void) {
    COLD_SWEEP_SKIP();
#ifdef COLD_SWEEP
    static const int qs[] = { 3, 6 }, ds[] = { 0, 8, 64 };
    COLD_SWEEP(qs, ds, 3, NULL);
    PASS();
#endif
}

/* #3496: keyless, with and without where:. */
static test_result_t test_keyless_stack_cold(void) {
    COLD_SWEEP_SKIP();
#ifdef COLD_SWEEP
    static const int qs[] = { 4, 5 }, ds[] = { 0, 8, 64 };
    COLD_SWEEP(qs, ds, 3, NULL);
    PASS();
#endif
}

/* Every query over 200,000 rows: past the parallel threshold, where the
 * calling thread may or may not take a task itself. */
static test_result_t test_rows_stack_cold(void) {
    COLD_SWEEP_SKIP();
#ifdef COLD_SWEEP
    static const int qs[] = { 0, 1, 2, 3, 4, 5, 6 }, ds[] = { 0 };
    COLD_SWEEP(qs, ds, 200000, NULL);
    PASS();
#endif
}

/* Every query over stored, compressed columns: read through encoded views. */
static test_result_t test_stored_stack_cold(void) {
    COLD_SWEEP_SKIP();
#ifdef COLD_SWEEP
    /* in the worker's own directory, which the children start in */
    char path[64];
    snprintf(path, sizeof path, "rf_stack_cold_%ld", (long)getpid());
    (void)ray_test_rm_rf(path);
    TEST_ASSERT_FMT(mkdir(path, 0700) == 0, "could not make %s: %s", path, strerror(errno));
    const char* sargs[] = { "store", path, NULL };
    int rc = test_child_run("group/stack_cold", sargs);
    if (rc != 0) { (void)ray_test_rm_rf(path); TEST_ASSERT_FMT(false, "could not store the table: status %d", rc); }
    static const int qs[] = { 0, 1, 2, 3, 4, 5, 6 }, ds[] = { 0, 8 };
    enum { NQ = sizeof qs / sizeof *qs };
    int answered[NQ]; char first[200];
    int bad = cold_sweep(qs, NQ, ds, 2, 3, path, answered, first, sizeof first);
    (void)ray_test_rm_rf(path);
    TEST_ASSERT_FMT(bad >= 0, "%s", first);
    TEST_ASSERT_FMT(bad == 0, "%d of %d cases neither answered right nor raised limit, the first: %s",
                    bad, 513 * NQ * 2, first);
    for (int i = 0; i < NQ; i++)
        TEST_ASSERT_FMT(answered[i] > 0, "query %d over stored columns never answered, up to 640 KB", i);
    PASS();
#endif
}

/* Under a sanitizer, where exec_group_run's own frame is 181 KB on arm64:
 * a keyed, a keyless and a holistic keyless group on every 16 KB from 512
 * to 1040 KB answer right or raise limit (#3634: on arm64 ASan the keyless
 * one crashed at 543-597 KB, the keyed at 545-571, past exec_group's
 * check), and each answers by 1040 KB.  Other builds sweep finer above. */
static test_result_t test_sanitized_stack_cold(void) {
#if defined(RAY_OS_WINDOWS) || defined(RAY_OS_WASM)
    SKIP("requires POSIX thread stack attributes and a child process");
#elif !defined(RAY_STACK_SANITIZED)
    SKIP("sanitizer builds only: the others sweep every 1 KB");
#else
    enum { LO = 512, HI = 1040, STEP = 16 };
    static const int qs[] = { 0, 4, 7 }, ds[] = { 0 };
    enum { NQ = sizeof qs / sizeof *qs };
    int answered[NQ]; char first[200];
    int bad = cold_sweep_in(qs, NQ, ds, 1, 3, NULL, LO, HI, STEP, answered, first, sizeof first);
    TEST_ASSERT_FMT(bad >= 0, "%s", first);
    TEST_ASSERT_FMT(bad == 0, "%d of %d cases neither answered right nor raised limit, the first: %s",
                    bad, ((HI - LO) / STEP + 1) * NQ, first);
    for (int i = 0; i < NQ; i++)
        TEST_ASSERT_FMT(answered[i] > 0, "query %d never answered, up to %d KB", qs[i], HI);
    PASS();
#endif
}

/* ray_sym_intern of a name in the table takes little of the stack: no
 * frame of a new name's on the way (#3489).  Sanitizers add their own. */
static test_result_t test_sym_lookup_small_stack(void) {
#if defined(RAY_OS_WINDOWS) || defined(RAY_OS_WASM)
    SKIP("requires POSIX thread stack attributes and a child process");
#elif defined(RAY_STACK_SANITIZED)
    SKIP("a sanitizer's frames are larger than the room left");
#else
    const char* args[] = { "lookup", NULL };
    int rc = test_child_run("group/stack_cold", args);
    TEST_ASSERT_FMT(rc == COLD_ANSWER, "ray_sym_intern of a known name with %d KB of stack left: status %d", SYM_LOOKUP_ROOM >> 10, rc);
    PASS();
#endif
}

/* --------------------------------------------------------------------------
 * Test registry
 * -------------------------------------------------------------------------- */

const test_entry_t group_extra_entries[] = {
    { "group_extra/repeat_f64_failures", test_repeat_f64_failures, NULL, NULL },
    { "group_extra/keyed_stack_cold",    test_keyed_stack_cold,    NULL, NULL },
    { "group_extra/expr_stack_cold",     test_expr_stack_cold,     NULL, NULL },
    { "group_extra/where_by_stack_cold", test_where_by_stack_cold, NULL, NULL },
    { "group_extra/keyless_stack_cold",  test_keyless_stack_cold,  NULL, NULL },
    { "group_extra/rows_stack_cold",     test_rows_stack_cold,     NULL, NULL },
    { "group_extra/stored_stack_cold",   test_stored_stack_cold,   NULL, NULL },
    { "group_extra/sanitized_stack_cold", test_sanitized_stack_cold, NULL, NULL },
    { "group_extra/sym_lookup_small_stack", test_sym_lookup_small_stack, NULL, NULL },
    { "group_extra/scalar_sum_f64_parallel",       test_scalar_sum_f64_parallel,       NULL, NULL },
    { "group_extra/scalar_sum_linear_i64_parallel", test_scalar_sum_linear_i64_parallel, NULL, NULL },
    { "group_extra/scalar_prod_i64_parallel",      test_scalar_prod_i64_parallel,      NULL, NULL },
    { "group_extra/scalar_first_last_parallel",    test_scalar_first_last_parallel,    NULL, NULL },
    { "group_extra/scalar_min_max_f64_parallel",   test_scalar_min_max_f64_parallel,   NULL, NULL },
    { "group_extra/scalar_multi_agg_parallel",     test_scalar_multi_agg_parallel,     NULL, NULL },
    { "group_extra/scalar_prod_f64_parallel",      test_scalar_prod_f64_parallel,      NULL, NULL },
    { "group_extra/scalar_min_max_i64_parallel",   test_scalar_min_max_i64_parallel,   NULL, NULL },
    { "group_extra/scalar_stddev_f64_parallel",    test_scalar_stddev_f64_parallel,    NULL, NULL },
    { "group_extra/count_distinct_small_types",    test_count_distinct_small_types,    NULL, NULL },
    { "group_extra/reduction_prod_parallel",       test_reduction_prod_parallel,       NULL, NULL },
    { "group_extra/reduction_var_i64_parallel",    test_reduction_var_i64_parallel,    NULL, NULL },
    { "group_extra/reduction_bits_any_pool",       test_reduction_bits_any_pool,       NULL, NULL },
    { "group_extra/reduction_bits_wide_chunks",    test_reduction_bits_wide_chunks,    NULL, NULL },
    { "group_extra/count_distinct_parallel_types", test_count_distinct_parallel_types, NULL, NULL },
    { "group_extra/count_distinct_runs_partitions", test_count_distinct_runs_partitions, NULL, NULL },
    { "group_extra/count_distinct_per_group_parallel", test_count_distinct_per_group_parallel, NULL, NULL },
    { "group_extra/i16_group_top_count_emit_filter", test_i16_group_top_count_emit_filter, NULL, NULL },
    { "group_extra/sym_group_top_count_emit_filter", test_sym_group_top_count_emit_filter, NULL, NULL },
    { "group_extra/five_key_group_top_count_emit_filter", test_five_key_group_top_count_emit_filter, NULL, NULL },
    { "group_extra/count_distinct_pg_stream",      test_count_distinct_pg_stream,      NULL, NULL },
    { "group_extra/hll_kernels_direct",            test_hll_kernels_direct,            NULL, NULL },
    { "group_extra/hll_count_distinct_approx_edges", test_hll_count_distinct_approx_edges, NULL, NULL },
    { "group_extra/hll_count_distinct_approx_pg_buf_direct", test_hll_count_distinct_approx_pg_buf_direct, NULL, NULL },
    { "group_extra/hll_count_distinct_approx_pg_stream_types", test_hll_count_distinct_approx_pg_stream_types, NULL, NULL },
    { "group_extra/hll_merge_edges",               test_hll_merge_edges,               NULL, NULL },
    { "group_extra/ght_layout_copy_depth_invariance", test_ght_layout_copy_depth_invariance, NULL, NULL },
    { "group_extra/ght_packed_key_excludes_f64", test_ght_packed_key_excludes_f64, NULL, NULL },
    { "group_extra/cd_fused_basic",                test_cd_fused_basic,                NULL, NULL },
    { "group_extra/cd_fused_interleaved",          test_cd_fused_interleaved,          NULL, NULL },
    { "group_extra/cd_fused_narrow_types",         test_cd_fused_narrow_types,         NULL, NULL },
    { "group_extra/cd_fused_skewed",               test_cd_fused_skewed,               NULL, NULL },
    { "group_extra/cd_fused_self",                 test_cd_fused_self,                 NULL, NULL },
    { "group_extra/cd_fused_tables_grow",          test_cd_fused_tables_grow,          NULL, NULL },
    { NULL, NULL, NULL, NULL },
};
