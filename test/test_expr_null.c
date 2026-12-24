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

/* test/test_expr_null.c — null-aware fused expression tests */
#include "test.h"
#include <rayforce.h>
#include "core/types.h"
#include "ops/ops.h"
#include "ops/internal.h"
#include "mem/heap.h"
#include "table/sym.h"
#include "table/domain.h"
#include "ops/idxop.h"
#include "ops/fused_pred.h"
#include <limits.h>
#include <string.h>
#include <math.h>

/* Build an I64 column with nulls at given indices. */
static ray_t* vec_i64_with_nulls(const int64_t* vals, int64_t n,
                                 const int64_t* null_idx, int64_t n_nulls) {
    ray_t* v = ray_vec_from_raw(RAY_I64, (void*)vals, n);
    for (int64_t i = 0; i < n_nulls; i++)
        ray_vec_set_null(v, null_idx[i], true);
    return v;
}

static ray_t* vec_i32_with_nulls(const int32_t* vals, int64_t n,
                                 const int64_t* null_idx, int64_t n_nulls) {
    ray_t* v = ray_vec_from_raw(RAY_I32, (void*)vals, n);
    for (int64_t i = 0; i < n_nulls; i++)
        ray_vec_set_null(v, null_idx[i], true);
    return v;
}

static ray_t* vec_i16_with_nulls(const int16_t* vals, int64_t n,
                                 const int64_t* null_idx, int64_t n_nulls) {
    ray_t* v = ray_vec_from_raw(RAY_I16, (void*)vals, n);
    for (int64_t i = 0; i < n_nulls; i++)
        ray_vec_set_null(v, null_idx[i], true);
    return v;
}

/* Compare two vectors element-wise: same length, same null positions,
 * same non-null values (F64 compared bitwise-as-null + 1e-12 tolerance).
 * Convention: a=fused, b=fallback (matches the diff_run call site). */
static test_result_t vec_expect_equal(ray_t* a, ray_t* b) {
    TEST_ASSERT(a && b && !RAY_IS_ERR(a) && !RAY_IS_ERR(b), "valid results");
    TEST_ASSERT_FMT(a->type == b->type, "type %d != %d", a->type, b->type);
    TEST_ASSERT_FMT(a->len == b->len, "len %lld != %lld",
                    (long long)a->len, (long long)b->len);
    for (int64_t i = 0; i < a->len; i++) {
        bool na = ray_vec_is_null(a, i), nb = ray_vec_is_null(b, i);
        TEST_ASSERT_FMT(na == nb, "null mismatch at %lld: fused=%d fallback=%d",
                        (long long)i, na, nb);
        if (na) continue;
        if (a->type == RAY_F64) {
            double xa = ((double*)ray_data(a))[i];
            double xb = ((double*)ray_data(b))[i];
            /* Both-NaN is an acceptable match: F64 ops (e.g. DIV by zero)
             * legitimately produce non-null NaN in both fused and fallback
             * paths; the harness contract is fused≡fallback, not absolute
             * correctness. Null-position equivalence is checked above. */
            TEST_ASSERT_FMT(fabs(xa - xb) < 1e-12 || (xa != xa && xb != xb),
                            "f64 mismatch at %lld: fused=%g fallback=%g",
                            (long long)i, xa, xb);
        } else {
            /* Hoist elem size: type equality asserted above, so a->type == b->type. */
            uint8_t esz = ray_elem_size(a->type);
            int64_t xa = 0, xb = 0;
            memcpy(&xa, (char*)ray_data(a) + i * esz, esz);
            memcpy(&xb, (char*)ray_data(b) + i * esz, esz);
            /* Sign-extend narrow values so diagnostic messages are readable
             * (e.g. I32 -1 prints as -1, not 4294967295). */
            if      (esz == 4) { xa = (int32_t)xa; xb = (int32_t)xb; }
            else if (esz == 2) { xa = (int16_t)xa; xb = (int16_t)xb; }
            else if (esz == 1) { xa = (int8_t)xa;  xb = (int8_t)xb;  }
            TEST_ASSERT_FMT(xa == xb, "mismatch at %lld: fused=%lld fallback=%lld",
                            (long long)i, (long long)xa, (long long)xb);
        }
    }
    PASS();
}

/* Sum all bail counters across all bail reasons. */
static uint64_t expr_bails_total(void) {
    uint64_t t = 0;
    for (int i = 0; i < EXPR_BAIL__N; i++) t += ray_expr_bail_counts[i];
    return t;
}

/* Execute builder() twice — fused-eligible and forced-fallback — and
 * compare. expect_fused: assert the fused path actually compiled.
 *
 * Root-compile detection uses BOTH ok and bails snapshots.  Using ok alone
 * is a false-positive: when the root bails, exec.c recursively evaluates
 * children, and an all-non-null child subtree can compile (incrementing ok)
 * even though root fusion never happened.  A genuine root-level compile
 * produces ok_delta >= 1 with bail_delta == 0; a root bail produces
 * bail_delta >= 1 (the root contributes at least one bail count). */
typedef ray_op_t* (*expr_builder_t)(ray_graph_t* g);

static test_result_t diff_run(ray_t* tbl, expr_builder_t builder,
                              bool expect_fused) {
    uint64_t ok_before    = ray_expr_compile_ok;
    uint64_t bails_before = expr_bails_total();

    ray_graph_t* g1 = ray_graph_new(tbl);
    ray_t* fused = ray_execute(g1, builder(g1));

    /* Capture bails AFTER the first execute but BEFORE disabling fusion,
     * so the disabled second run's (uncounted) path doesn't skew the delta. */
    bool compiled = (ray_expr_compile_ok > ok_before) &&
                    (expr_bails_total() == bails_before);

    ray_expr_disable = true;
    ray_graph_t* g2 = ray_graph_new(tbl);
    ray_t* fall = ray_execute(g2, builder(g2));
    ray_expr_disable = false;

    test_result_t res = vec_expect_equal(fused, fall);
    if (res.status == TEST_PASS && expect_fused && !compiled)
        res = (test_result_t){ TEST_FAIL,
            "expected fused compile but expr_compile bailed" };

    ray_release(fused); ray_release(fall);
    ray_graph_free(g1); ray_graph_free(g2);
    return res;
}

static test_result_t test_expr_bail_counter_nulls(void) {
    ray_heap_init();
    (void)ray_sym_init();
    int64_t vals[] = {1, 2, 3, 4, 5, 6, 7, 8};
    int64_t nidx[] = {2, 5};
    ray_t* col = vec_i64_with_nulls(vals, 8, nidx, 2);
    TEST_ASSERT(col->attrs & RAY_ATTR_HAS_NULLS, "attr set");

    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), col);
    ray_release(col);

    /* Task 7: nullable i64 arithmetic now has a null-aware kernel variant.
     * The fused path compiles and executes — no EXPR_BAIL_NULL_SHAPE fires. */
    uint64_t ok_before   = ray_expr_compile_ok;
    uint64_t bail_before = 0;
    for (int i = 0; i < EXPR_BAIL__N; i++) bail_before += ray_expr_bail_counts[i];
    ray_graph_t* g = ray_graph_new(tbl);
    ray_op_t* x = ray_scan(g, "x");
    ray_op_t* e = ray_add(g, x, ray_const_i64(g, 1));
    ray_t* r = ray_execute(g, e);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    /* Fused compile should succeed: ok increments, bails do not. */
    TEST_ASSERT(ray_expr_compile_ok > ok_before,
                "nullable i64+const now compiles in fused path (Task 7)");
    uint64_t bail_after = 0;
    for (int i = 0; i < EXPR_BAIL__N; i++) bail_after += ray_expr_bail_counts[i];
    TEST_ASSERT(bail_after == bail_before,
                "no bail for nullable i64+const (kernel variant live)");

    ray_release(r); ray_graph_free(g); ray_release(tbl);
    ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

static test_result_t test_nullfree_i64_producer(void) {
    ray_heap_init(); (void)ray_sym_init();
    int64_t vals[] = {1, 2, 3, 4, 5, 6, 7, 8};
    ray_t* col = ray_vec_from_raw(RAY_I64, vals, 8);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), col);
    ray_release(col);

    ray_graph_t* g = ray_graph_new(tbl);
    ray_op_t* e = ray_mul(g, ray_add(g, ray_scan(g, "x"),
                                     ray_const_i64(g, 1)),
                          ray_const_i64(g, 2));
    ray_expr_t ex;
    TEST_ASSERT(expr_compile(g, tbl, e, &ex, &(ray_t*){NULL}), "null-free compiles");
    TEST_ASSERT(ex.n_ins == 2, "ADD then MUL");
    TEST_ASSERT(!ex.ins[0].null_aware, "ADD has null-free inputs");
    TEST_ASSERT(ex.regs[ex.ins[0].dst].nullable, "ADD can generate the sentinel");
    TEST_ASSERT(ex.ins[1].null_aware, "MUL must propagate a generated null");
    TEST_ASSERT(!ex.regs[ex.ins[1].dst].null_src, "no nullable source column");

    ray_graph_free(g); ray_release(tbl);
    ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

static ray_op_t* build_add_const(ray_graph_t* g) {
    return ray_add(g, ray_scan(g, "x"), ray_const_i64(g, 7));
}

static test_result_t test_diff_i64_add_nullable_prelanding(void) {
    ray_heap_init(); (void)ray_sym_init();
    int64_t vals[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    int64_t nidx[] = {0, 4, 9};
    ray_t* col = vec_i64_with_nulls(vals, 10, nidx, 3);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), col);
    ray_release(col);

    /* Task 7: null-aware i64 arithmetic kernel landed; expect_fused=true. */
    test_result_t r = diff_run(tbl, build_add_const, true);

    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

/* ---- Step 1: new diff tests for nullable F64 fused execution ---- */

/* (f * 2.0 + 1.0) > 5.0 — arith chain into null-aware f64 compare */
static ray_op_t* build_f64_chain(ray_graph_t* g) {
    ray_op_t* f = ray_scan(g, "f");
    ray_op_t* m = ray_mul(g, f, ray_const_f64(g, 2.0));
    ray_op_t* a = ray_add(g, m, ray_const_f64(g, 1.0));
    return ray_gt(g, a, ray_const_f64(g, 5.0));
}

static test_result_t test_diff_f64_chain_nullable(void) {
    ray_heap_init(); (void)ray_sym_init();

    int64_t n = 10;
    double raw[10];
    for (int64_t i = 0; i < n; i++) raw[i] = 0.5 + (double)i;
    ray_t* col = ray_vec_from_raw(RAY_F64, raw, n);
    ray_vec_set_null(col, 1, true);
    ray_vec_set_null(col, 6, true);

    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, ray_sym_intern("f", 1), col);
    ray_release(col);

    test_result_t r = diff_run(tbl, build_f64_chain, true);

    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

/* x / 2.0 — nullable i64 promoted to f64 via inserted CAST */
static ray_op_t* build_i64_promoted(ray_graph_t* g) {
    return ray_div(g, ray_scan(g, "x"), ray_const_f64(g, 2.0));
}

static test_result_t test_diff_i64_promoted_nullable(void) {
    ray_heap_init(); (void)ray_sym_init();

    int64_t vals[] = {2, 4, 6, 8, 10, 12, 14, 16, 18, 20};
    int64_t nidx[] = {0, 5, 9};
    ray_t* col = vec_i64_with_nulls(vals, 10, nidx, 3);

    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), col);
    ray_release(col);

    test_result_t r = diff_run(tbl, build_i64_promoted, true);

    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_f64_chain_parallel(void) {
    ray_heap_init(); (void)ray_sym_init();

    int64_t n = 100000;
    ray_t* col = ray_vec_new(RAY_F64, n);
    col->len = n;
    double* d = (double*)ray_data(col);
    for (int64_t i = 0; i < n; i++) d[i] = 0.5 + (double)(i % 10);
    /* null every 1000th row */
    for (int64_t i = 0; i < n; i += 1000)
        ray_vec_set_null(col, i, true);

    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, ray_sym_intern("f", 1), col);
    ray_release(col);

    test_result_t r = diff_run(tbl, build_f64_chain, true);

    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

/* ---- Step 6: null-free promotion case ---- */

/* x + f — forces expr_ensure_type cast from i64 to f64 */
static ray_op_t* build_i64_plus_f64(ray_graph_t* g) {
    return ray_add(g, ray_scan(g, "x"), ray_scan(g, "f"));
}

static test_result_t test_nullfree_promotion_invariance(void) {
    ray_heap_init(); (void)ray_sym_init();

    int64_t xvals[] = {1, 2, 3, 4, 5, 6, 7, 8};
    double  fvals[] = {1.5, 2.5, 3.5, 4.5, 5.5, 6.5, 7.5, 8.5};
    ray_t* xcol = ray_vec_from_raw(RAY_I64, xvals, 8);
    ray_t* fcol = ray_vec_from_raw(RAY_F64, fvals, 8);

    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), xcol);
    tbl = ray_table_add_col(tbl, ray_sym_intern("f", 1), fcol);
    ray_release(xcol); ray_release(fcol);

    ray_graph_t* g = ray_graph_new(tbl);
    ray_expr_t ex;
    TEST_ASSERT(expr_compile(g, tbl, build_i64_plus_f64(g), &ex, &(ray_t*){NULL}),
                "null-free promotion compiles");
    /* No INPUT is nullable, so the compiler marks no instruction null_aware
     * and no reg null_src (column-derived nullability).  Single-null float
     * model: the F64 ADD may yield 0Nf from finite inputs (overflow), so its
     * destination IS nullable — downstream kernels would have to honour the
     * sentinel — but HAS_NULLS on the output comes from a PRECISE post-scan
     * in expr_eval_full (expr_flag_output_nulls + mark_f64_nonfinite_as_null),
     * NOT from a conservative flag, so a finite result stays null-free. */
    for (uint8_t i = 0; i < ex.n_ins; i++)
        TEST_ASSERT(ex.ins[i].null_aware == 0,
                    "no null_aware on null-free promotion");
    for (uint8_t r2 = 0; r2 < ex.n_regs; r2++)
        TEST_ASSERT(!ex.regs[r2].null_src,
                    "no column-derived nullable regs on null-free promotion");
    for (uint8_t r2 = 0; r2 < ex.n_regs; r2++)
        if (ex.regs[r2].kind != REG_SCRATCH || r2 == ex.out_reg) continue;
        else TEST_ASSERT(!ex.regs[r2].nullable, "promotion cast is not nullable");
    TEST_ASSERT(ex.regs[ex.out_reg].nullable,
                "F64 ADD destination is nullable (overflow -> 0Nf generator)");

    ray_graph_free(g); ray_release(tbl);
    ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* (f * 2.0) + 1.0 — pure arithmetic output, stays F64, no comparison.
 * Verifies: fused == fallback for numeric output; AND that the result
 * vec has RAY_ATTR_HAS_NULLS set with nulls exactly at the input null
 * positions {2,7} (numeric-output attr propagation). */
static ray_op_t* build_f64_arith_output(ray_graph_t* g) {
    ray_op_t* f = ray_scan(g, "f");
    ray_op_t* m = ray_mul(g, f, ray_const_f64(g, 2.0));
    return ray_add(g, m, ray_const_f64(g, 1.0));
}

static test_result_t test_diff_f64_arith_output(void) {
    ray_heap_init(); (void)ray_sym_init();

    int64_t n = 10;
    double raw[10];
    for (int64_t i = 0; i < n; i++) raw[i] = 0.5 + (double)i;
    ray_t* col = ray_vec_from_raw(RAY_F64, raw, n);
    ray_vec_set_null(col, 2, true);
    ray_vec_set_null(col, 7, true);

    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, ray_sym_intern("f", 1), col);
    ray_release(col);

    /* diff_run: fused == fallback */
    test_result_t r = diff_run(tbl, build_f64_arith_output, true);
    if (r.status != TEST_PASS) {
        ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
        return r;
    }

    /* Re-execute normally and check attr propagation + null positions */
    ray_graph_t* g = ray_graph_new(tbl);
    ray_t* res = ray_execute(g, build_f64_arith_output(g));
    TEST_ASSERT(res && !RAY_IS_ERR(res), "execute succeeded");
    TEST_ASSERT(res->attrs & RAY_ATTR_HAS_NULLS, "HAS_NULLS attr set on numeric output");
    TEST_ASSERT(ray_vec_is_null(res, 2), "null at index 2");
    TEST_ASSERT(ray_vec_is_null(res, 7), "null at index 7");
    for (int64_t i = 0; i < n; i++) {
        if (i == 2 || i == 7) continue;
        TEST_ASSERT_FMT(!ray_vec_is_null(res, i),
                        "unexpected null at index %lld", (long long)i);
    }
    ray_release(res); ray_graph_free(g);

    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* ---- Task 6: null-aware i64 comparisons, AND/OR, ISNULL ---- */

/* Fixture: 10-row table with two nullable i64 columns.
 *   x: vals 1..10, nulls at {0,4,9}
 *   y: vals 10..1 (decreasing), nulls at {0,3,8} */
static ray_t* make_task6_table(void) {
    int64_t xv[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    int64_t xi[] = {0, 4, 9};
    int64_t yv[] = {10, 9, 8, 7, 6, 5, 4, 3, 2, 1};
    int64_t yi[] = {0, 3, 8};
    ray_t* xcol = vec_i64_with_nulls(xv, 10, xi, 3);
    ray_t* ycol = vec_i64_with_nulls(yv, 10, yi, 3);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), xcol);
    tbl = ray_table_add_col(tbl, ray_sym_intern("y", 1), ycol);
    ray_release(xcol); ray_release(ycol);
    return tbl;
}

/* x > 5 */
static ray_op_t* build_x_gt_const(ray_graph_t* g) {
    return ray_gt(g, ray_scan(g, "x"), ray_const_i64(g, 5));
}
/* x == 3 */
static ray_op_t* build_x_eq_const(ray_graph_t* g) {
    return ray_eq(g, ray_scan(g, "x"), ray_const_i64(g, 3));
}
/* x != 3 */
static ray_op_t* build_x_ne_const(ray_graph_t* g) {
    return ray_ne(g, ray_scan(g, "x"), ray_const_i64(g, 3));
}
/* x <= y */
static ray_op_t* build_x_le_y(ray_graph_t* g) {
    return ray_le(g, ray_scan(g, "x"), ray_scan(g, "y"));
}
/* (x > 1) and (y < 5) */
static ray_op_t* build_and_expr(ray_graph_t* g) {
    return ray_and(g,
        ray_gt(g, ray_scan(g, "x"), ray_const_i64(g, 1)),
        ray_lt(g, ray_scan(g, "y"), ray_const_i64(g, 5)));
}
/* (x > 1) or (y < 5) */
static ray_op_t* build_or_expr(ray_graph_t* g) {
    return ray_or(g,
        ray_gt(g, ray_scan(g, "x"), ray_const_i64(g, 1)),
        ray_lt(g, ray_scan(g, "y"), ray_const_i64(g, 5)));
}
/* isnull(x) */
static ray_op_t* build_isnull_x(ray_graph_t* g) {
    return ray_isnull(g, ray_scan(g, "x"));
}

static test_result_t test_diff_i64_gt_const(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task6_table();
    test_result_t r = diff_run(tbl, build_x_gt_const, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_i64_eq_const(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task6_table();
    test_result_t r = diff_run(tbl, build_x_eq_const, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_i64_ne_const(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task6_table();
    test_result_t r = diff_run(tbl, build_x_ne_const, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_i64_le_y(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task6_table();
    test_result_t r = diff_run(tbl, build_x_le_y, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_i64_and(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task6_table();
    test_result_t r = diff_run(tbl, build_and_expr, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_i64_or(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task6_table();
    test_result_t r = diff_run(tbl, build_or_expr, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_isnull_x(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task6_table();
    test_result_t r = diff_run(tbl, build_isnull_x, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

/* isnull over a NULL-FREE i64 column: result must be all-false BOOL vec.
 * Pre-change: ISNULL falls through ot=RAY_I64 in expr_compile so it bails
 * (BOOL output type is wrong → sentinel path is absent) — the fused path
 * would produce garbage if it didn't bail, but the capability choke fires
 * EXPR_BAIL_NULL_SHAPE and the fallback runs instead.  This test pins the
 * correct all-false result regardless of whether fusion fires. */
static test_result_t test_isnull_nonnullable_fused(void) {
    ray_heap_init(); (void)ray_sym_init();

    int64_t vals[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    ray_t* col = ray_vec_from_raw(RAY_I64, vals, 10);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), col);
    ray_release(col);

    ray_graph_t* g = ray_graph_new(tbl);
    ray_t* res = ray_execute(g, ray_isnull(g, ray_scan(g, "x")));
    TEST_ASSERT(res && !RAY_IS_ERR(res), "execute succeeded");
    TEST_ASSERT(res->type == RAY_BOOL, "result is BOOL");
    TEST_ASSERT_FMT(res->len == 10, "len %lld", (long long)res->len);
    uint8_t* d = (uint8_t*)ray_data(res);
    for (int64_t i = 0; i < 10; i++)
        TEST_ASSERT_FMT(d[i] == 0, "expected false at %lld, got %d",
                        (long long)i, (int)d[i]);
    ray_release(res); ray_graph_free(g);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* ---- Raw nullable i64 AND/OR: both inputs are nullable i64 columns ----
 * Unlike the Task 6 tests (which feed AND/OR from comparison outputs that
 * are non-nullable BOOLs), these feed raw nullable i64 values directly so
 * the null_aware I64 BOOL kernel cells are exercised.
 *
 * Fixture:
 *   x: vals {1,0,3,4,5,6,7,8,9,10,INT64_MIN+1,INT64_MIN+2}  nulls {0,4,9}
 *   y: vals {1,2,0,4,5,6,7,8,9,10,1,0}                     nulls {0,3,8}
 *
 * Interesting rows:
 *   row 0: x null,  y null   → both null
 *   row 2: x=3,     y=0      → y is zero (falsy non-null)
 *   row 3: x=4,     y null   → y null, x truthy
 *   row 4: x null,  y=5      → x null, y truthy
 *   row 8: x=9,     y null   → y null, x truthy
 *   row 9: x null,  y=10     → x null, y truthy
 *   remaining rows: both non-null, varying truthiness
 *   row 10: valid near-NULL_I64 value && 1 -> true
 *   row 11: valid near-NULL_I64 value || 0 -> true
 *
 * Expected fallback semantics (any null → 0):
 *   AND: null-on-either → 0; else (a && b) ? 1 : 0
 *   OR:  null-on-either → 0; else (a || b) ? 1 : 0
 */
static ray_t* make_raw_andor_table(void) {
    int64_t xv[] = {1, 0, 3, 4, 5, 6, 7, 8, 9, 10, INT64_MIN + 1, INT64_MIN + 2};
    int64_t xi[] = {0, 4, 9};
    int64_t yv[] = {1, 2, 0, 4, 5, 6, 7, 8, 9, 10, 1, 0};
    int64_t yi[] = {0, 3, 8};
    ray_t* xcol = vec_i64_with_nulls(xv, 12, xi, 3);
    ray_t* ycol = vec_i64_with_nulls(yv, 12, yi, 3);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), xcol);
    tbl = ray_table_add_col(tbl, ray_sym_intern("y", 1), ycol);
    ray_release(xcol); ray_release(ycol);
    return tbl;
}

static ray_op_t* build_and_raw(ray_graph_t* g) {
    return ray_and(g, ray_scan(g, "x"), ray_scan(g, "y"));
}

static ray_op_t* build_or_raw(ray_graph_t* g) {
    return ray_or(g, ray_scan(g, "x"), ray_scan(g, "y"));
}

/* x < 5 — LT with a constant, exercises the null-aware LT comparison cell */
static ray_op_t* build_x_lt_const(ray_graph_t* g) {
    return ray_lt(g, ray_scan(g, "x"), ray_const_i64(g, 5));
}

/* x >= y — GE between two nullable i64 columns */
static ray_op_t* build_x_ge_y(ray_graph_t* g) {
    return ray_ge(g, ray_scan(g, "x"), ray_scan(g, "y"));
}

static test_result_t test_diff_i64_lt_const(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task6_table();
    test_result_t r = diff_run(tbl, build_x_lt_const, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_i64_ge_y(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task6_table();
    test_result_t r = diff_run(tbl, build_x_ge_y, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_i64_and_raw(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_raw_andor_table();
    test_result_t r = diff_run(tbl, build_and_raw, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_i64_or_raw(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_raw_andor_table();
    test_result_t r = diff_run(tbl, build_or_raw, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

/* Narrow-int AND/OR fallback: the fallback binary_range reads raw column
 * memory, so an I32/I16 null arrives as (double)INT32_MIN / (double)INT16_MIN,
 * NOT the widened NULL_I64 the VM kernel sees.  The truthiness helper must
 * treat every per-type null sentinel as false so fallback ≡ fused for these
 * types (regression guard for the I32/I16 null-truthiness path). */
static ray_t* make_raw_andor_table_i32(void) {
    int32_t xv[] = {1, 0, 3, 4, 5, 6, 7, 8, 9, 10};
    int64_t xi[] = {0, 4, 9};
    int32_t yv[] = {1, 2, 0, 4, 5, 6, 7, 8, 9, 10};
    int64_t yi[] = {0, 3, 8};
    ray_t* xcol = vec_i32_with_nulls(xv, 10, xi, 3);
    ray_t* ycol = vec_i32_with_nulls(yv, 10, yi, 3);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), xcol);
    tbl = ray_table_add_col(tbl, ray_sym_intern("y", 1), ycol);
    ray_release(xcol); ray_release(ycol);
    return tbl;
}

static ray_t* make_raw_andor_table_i16(void) {
    int16_t xv[] = {1, 0, 3, 4, 5, 6, 7, 8, 9, 10};
    int64_t xi[] = {0, 4, 9};
    int16_t yv[] = {1, 2, 0, 4, 5, 6, 7, 8, 9, 10};
    int64_t yi[] = {0, 3, 8};
    ray_t* xcol = vec_i16_with_nulls(xv, 10, xi, 3);
    ray_t* ycol = vec_i16_with_nulls(yv, 10, yi, 3);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), xcol);
    tbl = ray_table_add_col(tbl, ray_sym_intern("y", 1), ycol);
    ray_release(xcol); ray_release(ycol);
    return tbl;
}

static test_result_t test_diff_i32_and_raw(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_raw_andor_table_i32();
    test_result_t r = diff_run(tbl, build_and_raw, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_i32_or_raw(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_raw_andor_table_i32();
    test_result_t r = diff_run(tbl, build_or_raw, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_i16_and_raw(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_raw_andor_table_i16();
    test_result_t r = diff_run(tbl, build_and_raw, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_i16_or_raw(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_raw_andor_table_i16();
    test_result_t r = diff_run(tbl, build_or_raw, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

/* ---- Task 7: null-aware i64 arithmetic + f64 min2/max2 ---- */

/* Two-column i64 fixture:
 *   x: {1,2,3,4,5,6,7,8,9,10}  nulls {0,4,9}
 *   y: {0,3,0,7,6,5,4,3,2,1}   nulls {0,3,8}
 *
 * y has zero values at non-null rows 2 and 6 (for div/mod zero-divisor tests).
 * Null rows 0 and 3 have value 0 in raw storage but are null-flagged. */
static ray_t* make_task7_table(void) {
    int64_t xv[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    int64_t xi[] = {0, 4, 9};
    int64_t yv[] = {0, 3, 0, 7, 6, 5, 4, 3, 2, 1};
    int64_t yi[] = {0, 3, 8};
    ray_t* xcol = vec_i64_with_nulls(xv, 10, xi, 3);
    ray_t* ycol = vec_i64_with_nulls(yv, 10, yi, 3);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), xcol);
    tbl = ray_table_add_col(tbl, ray_sym_intern("y", 1), ycol);
    ray_release(xcol); ray_release(ycol);
    return tbl;
}

static ray_op_t* build_i64_sub(ray_graph_t* g) {
    return ray_sub(g, ray_scan(g, "x"), ray_scan(g, "y"));
}
static ray_op_t* build_i64_mul(ray_graph_t* g) {
    return ray_mul(g, ray_scan(g, "x"), ray_scan(g, "y"));
}
static ray_op_t* build_i64_div(ray_graph_t* g) {
    /* y has zero at rows 2,6 (non-null) → zero-divisor null; y null at 0,3,8 → propagate null */
    return ray_div(g, ray_scan(g, "x"), ray_scan(g, "y"));
}
static ray_op_t* build_i64_mod(ray_graph_t* g) {
    return ray_mod(g, ray_scan(g, "x"), ray_scan(g, "y"));
}
static ray_op_t* build_i64_min2(ray_graph_t* g) {
    return ray_min2(g, ray_scan(g, "x"), ray_scan(g, "y"));
}
static ray_op_t* build_i64_max2(ray_graph_t* g) {
    return ray_max2(g, ray_scan(g, "x"), ray_scan(g, "y"));
}

static test_result_t test_diff_i64_sub(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task7_table();
    test_result_t r = diff_run(tbl, build_i64_sub, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}
static test_result_t test_diff_i64_mul(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task7_table();
    test_result_t r = diff_run(tbl, build_i64_mul, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}
static test_result_t test_diff_i64_div(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task7_table();
    test_result_t r = diff_run(tbl, build_i64_div, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}
static test_result_t test_diff_i64_mod(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task7_table();
    test_result_t r = diff_run(tbl, build_i64_mod, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}
static test_result_t test_diff_i64_min2(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task7_table();
    test_result_t r = diff_run(tbl, build_i64_min2, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}
static test_result_t test_diff_i64_max2(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task7_table();
    test_result_t r = diff_run(tbl, build_i64_max2, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

/* Unary NEG/ABS: include INT64_MIN+1 and large-magnitude values.
 * Fixture:
 *   x: {1, -1, INT64_MIN+1, INT64_MAX, 0, 42, -42, 100, -100, 7}
 *   nulls at {0, 5}
 *
 * INT64_MIN+1 negated = INT64_MAX (no overflow).
 * INT64_MAX negated = INT64_MIN+1 via unsigned wrap (no overflow but result is negative large).
 * Note: INT64_MIN itself would overflow via unsigned wrap → NULL_I64; not placed at a non-null
 * index to keep the fixture simple (overflow sentinel is exercised by mark_i64_overflow_as_null). */
static ray_t* make_neg_abs_table(void) {
    int64_t xv[] = {1, -1, INT64_MIN+1, INT64_MAX, 0, 42, -42, 100, -100, 7};
    int64_t xi[] = {0, 5};
    ray_t* xcol = vec_i64_with_nulls(xv, 10, xi, 2);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), xcol);
    ray_release(xcol);
    return tbl;
}

static ray_op_t* build_i64_neg(ray_graph_t* g) {
    return ray_neg(g, ray_scan(g, "x"));
}
static ray_op_t* build_i64_abs(ray_graph_t* g) {
    return ray_abs(g, ray_scan(g, "x"));
}

static test_result_t test_diff_i64_neg(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_neg_abs_table();
    test_result_t r = diff_run(tbl, build_i64_neg, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}
static test_result_t test_diff_i64_abs(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_neg_abs_table();
    test_result_t r = diff_run(tbl, build_i64_abs, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

/* Deep chain: ((x + 1) * y - 3) % 7
 * Exercises scratch-register sentinel flow through a multi-op chain.
 * Uses make_task7_table (y has zero divisors for % but 7 is the right divisor here — no zero). */
static ray_op_t* build_i64_deep_chain(ray_graph_t* g) {
    ray_op_t* x = ray_scan(g, "x");
    ray_op_t* y = ray_scan(g, "y");
    ray_op_t* xp1 = ray_add(g, x, ray_const_i64(g, 1));
    ray_op_t* mul = ray_mul(g, xp1, y);
    ray_op_t* sub = ray_sub(g, mul, ray_const_i64(g, 3));
    return ray_mod(g, sub, ray_const_i64(g, 7));
}

static test_result_t test_diff_i64_deep_chain(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_task7_table();
    test_result_t r = diff_run(tbl, build_i64_deep_chain, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

/* F64 min2/max2 over two nullable F64 columns (no zero-div shapes).
 * Fixture:
 *   f: {1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0}  nulls {1, 6}
 *   g: {10.0, 9.0, 8.0, 7.0, 6.0, 5.0, 4.0, 3.0, 2.0, 1.0}  nulls {2, 7} */
static ray_t* make_f64_minmax_table(void) {
    double fv[] = {1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0};
    double gv[] = {10.0, 9.0, 8.0, 7.0, 6.0, 5.0, 4.0, 3.0, 2.0, 1.0};
    ray_t* fcol = ray_vec_from_raw(RAY_F64, fv, 10);
    ray_vec_set_null(fcol, 1, true);
    ray_vec_set_null(fcol, 6, true);
    ray_t* gcol = ray_vec_from_raw(RAY_F64, gv, 10);
    ray_vec_set_null(gcol, 2, true);
    ray_vec_set_null(gcol, 7, true);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, ray_sym_intern("f", 1), fcol);
    tbl = ray_table_add_col(tbl, ray_sym_intern("g", 1), gcol);
    ray_release(fcol); ray_release(gcol);
    return tbl;
}

static ray_op_t* build_f64_min2(ray_graph_t* g) {
    return ray_min2(g, ray_scan(g, "f"), ray_scan(g, "g"));
}
static ray_op_t* build_f64_max2(ray_graph_t* g) {
    return ray_max2(g, ray_scan(g, "f"), ray_scan(g, "g"));
}

static test_result_t test_diff_f64_min2(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_f64_minmax_table();
    test_result_t r = diff_run(tbl, build_f64_min2, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}
static test_result_t test_diff_f64_max2(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_f64_minmax_table();
    test_result_t r = diff_run(tbl, build_f64_max2, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

/* ---- Task 7 guard: non-parted len-1 scalar-broadcast column bails fused compile ----
 *
 * ray_table_add_col does NOT validate column length — a len-1 column can be
 * appended to a 5-row table.  ray_table_nrows() uses the FIRST column's length,
 * so nrows=5 but b->len=1.  The guard in expr_compile (SCAN branch) detects
 * col->len != nrows for non-parted columns and fires EXPR_BAIL_OTHER, preventing
 * the fused evaluator from overreading b.  The fallback exec_elementwise_binary
 * handles the len-1 column correctly as a scalar broadcast (r_scalar=true path).
 *
 * Table:
 *   x: {10, 20, 30, 40, 50}          — 5 rows, no nulls
 *   b: {7}                            — 1 row (scalar-broadcast, no nulls)
 *
 * expr_compile called directly on x+b: must return false, EXPR_BAIL_OTHER++
 * ray_execute (fused bails → fallback): result == {17, 27, 37, 47, 57}
 * diff_run (expect_fused=false): fused-via-fallback == forced-fallback */
static test_result_t test_scalar_broadcast_col_bails(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* x: 5-row column — drives ray_table_nrows() == 5 */
    int64_t xv[] = {10, 20, 30, 40, 50};
    ray_t* xcol = ray_vec_from_raw(RAY_I64, xv, 5);
    /* b: len-1 column — legitimate scalar-broadcast, but not an atom (type > 0) */
    int64_t bv[] = {7};
    ray_t* bcol = ray_vec_from_raw(RAY_I64, bv, 1);

    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), xcol);
    tbl = ray_table_add_col(tbl, ray_sym_intern("b", 1), bcol);
    ray_release(xcol);
    ray_release(bcol);

    /* --- Part 1: expr_compile directly must bail with EXPR_BAIL_OTHER --- */
    ray_graph_t* gc = ray_graph_new(tbl);
    ray_op_t* sx = ray_scan(gc, "x");
    ray_op_t* sb = ray_scan(gc, "b");
    ray_op_t* add = ray_add(gc, sx, sb);

    uint64_t bail_other_before = ray_expr_bail_counts[EXPR_BAIL_OTHER];
    ray_expr_t ex;
    bool compiled = expr_compile(gc, tbl, add, &ex, &(ray_t*){NULL});
    TEST_ASSERT_FALSE(compiled);
    TEST_ASSERT_FMT(ray_expr_bail_counts[EXPR_BAIL_OTHER] > bail_other_before,
                    "EXPR_BAIL_OTHER must increment (was %llu, now %llu)",
                    (unsigned long long)bail_other_before,
                    (unsigned long long)ray_expr_bail_counts[EXPR_BAIL_OTHER]);
    ray_graph_free(gc);

    /* --- Part 2: ray_execute bails fused and falls back to scalar-broadcast path ---
     * The fallback exec_elementwise_binary treats len-1 as r_scalar=true;
     * result should be {17, 27, 37, 47, 57}. */
    ray_graph_t* g1 = ray_graph_new(tbl);
    ray_t* res = ray_execute(g1, ray_add(g1, ray_scan(g1, "x"), ray_scan(g1, "b")));
    TEST_ASSERT(res && !RAY_IS_ERR(res), "ray_execute fallback succeeded");
    TEST_ASSERT_FMT(res->type == RAY_I64, "result type I64, got %d", (int)res->type);
    TEST_ASSERT_FMT(res->len == 5, "result len 5, got %lld", (long long)res->len);
    int64_t* rd = (int64_t*)ray_data(res);
    for (int64_t i = 0; i < 5; i++) {
        int64_t expected = xv[i] + bv[0];
        TEST_ASSERT_FMT(rd[i] == expected,
                        "row %lld: expected %lld got %lld",
                        (long long)i, (long long)expected, (long long)rd[i]);
    }
    ray_release(res);
    ray_graph_free(g1);

    /* --- Part 3: diff_run — fused-via-fallback == forced-fallback (expect_fused=false) --- */
    {
        /* reuse tbl — build fresh graph inside diff_run via builder */
        ray_graph_t* gf = ray_graph_new(tbl);
        ray_t* fused_res = ray_execute(gf, ray_add(gf, ray_scan(gf, "x"), ray_scan(gf, "b")));

        ray_expr_disable = true;
        ray_graph_t* gfall = ray_graph_new(tbl);
        ray_t* fall_res = ray_execute(gfall, ray_add(gfall, ray_scan(gfall, "x"), ray_scan(gfall, "b")));
        ray_expr_disable = false;

        test_result_t cmp = vec_expect_equal(fused_res, fall_res);
        ray_release(fused_res); ray_release(fall_res);
        ray_graph_free(gf); ray_graph_free(gfall);
        if (cmp.status != TEST_PASS) {
            ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
            return cmp;
        }
    }

    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ---- Task 8: null-aware narrow demotion casts (I64→I32, I64→I16, F64→I32) ----
 *
 * Builders:
 *   (cast I32 (x + 1)) — i64 arithmetic then narrow; x values 1-10 (fit i16),
 *                         nulls at {0,4,9}; uses make_cast_narrow_table()
 *   (cast I16 (x + 1)) — identical shape, I16 destination
 *   (cast I32 f)        — direct f64→I32; f values 1.0-10.0, nulls at {1,6};
 *                         uses make_f64_minmax_table()
 *
 * Fallback semantics (Step 2 finding):
 *   exec_elementwise_unary does plain truncation for non-null values, then calls
 *   propagate_nulls which writes the type-correct NULL_I32/NULL_I16 sentinel via
 *   ray_vec_set_null at null positions.  ray_vec_is_null is sentinel-based, so the
 *   fused null_aware kernel must write NULL_I32/NULL_I16 for null input lanes to
 *   match the fallback's output exactly.  F64 null-check: NaN detection (a[j]!=a[j]).
 *   No out-of-range handling in fallback (values are small in this fixture); plain
 *   (int32_t) / (int16_t) truncation is the contract for non-null lanes.
 *
 * Narrow dt (I32/I16) only appears in the fused compile via an explicit OP_CAST node;
 * the ot derivation for non-CAST ops produces only I64/F64/BOOL (confirmed in
 * expr.c:636–647).  So no arithmetic produces narrow scratch registers — only CAST. */

static ray_t* make_cast_narrow_table(void) {
    int64_t xv[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    int64_t xi[] = {0, 4, 9};
    ray_t* xcol = vec_i64_with_nulls(xv, 10, xi, 3);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), xcol);
    ray_release(xcol);
    return tbl;
}

/* (cast I32 (x + 1)) */
static ray_op_t* build_cast_i32(ray_graph_t* g) {
    ray_op_t* x  = ray_scan(g, "x");
    ray_op_t* s  = ray_add(g, x, ray_const_i64(g, 1));
    return ray_cast(g, s, RAY_I32);
}

/* (cast I16 (x + 1)) */
static ray_op_t* build_cast_i16(ray_graph_t* g) {
    ray_op_t* x  = ray_scan(g, "x");
    ray_op_t* s  = ray_add(g, x, ray_const_i64(g, 1));
    return ray_cast(g, s, RAY_I16);
}

/* (cast I32 f) — direct f64→I32 narrow */
static ray_op_t* build_cast_f64_to_i32(ray_graph_t* g) {
    return ray_cast(g, ray_scan(g, "f"), RAY_I32);
}

static test_result_t test_diff_cast_i32(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_cast_narrow_table();
    test_result_t r = diff_run(tbl, build_cast_i32, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_cast_i16(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_cast_narrow_table();
    test_result_t r = diff_run(tbl, build_cast_i16, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_cast_f64_to_i32(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_f64_minmax_table();
    test_result_t r = diff_run(tbl, build_cast_f64_to_i32, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_cast_f64_narrow_saturates(void) {
    TEST_ASSERT(ray_cast_f64_to_i32_null(NAN) == NULL_I32, "i32 NaN -> null");
    TEST_ASSERT(ray_cast_f64_to_i32_null(1e300) == INT32_MAX, "i32 overflow clamps high");
    TEST_ASSERT(ray_cast_f64_to_i32_null(-1e300) == INT32_MIN + 1, "i32 overflow preserves null sentinel");
    TEST_ASSERT(ray_cast_f64_to_i16_null(NAN) == NULL_I16, "i16 NaN -> null");
    TEST_ASSERT(ray_cast_f64_to_i16_null(1e300) == INT16_MAX, "i16 overflow clamps high");
    TEST_ASSERT(ray_cast_f64_to_i16_null(-1e300) == INT16_MIN + 1, "i16 overflow preserves null sentinel");
    TEST_ASSERT(ray_cast_f64_to_u8_null(NAN) == 0, "u8 NaN -> false/nullish");
    TEST_ASSERT(ray_cast_f64_to_u8_null(1e300) == UINT8_MAX, "u8 overflow clamps high");
    TEST_ASSERT(ray_cast_f64_to_u8_null(-1e300) == 0, "u8 underflow clamps low");
    PASS();
}

/* ---- Task 9: fused agg input — attr propagation gates sentinel-aware aggregation ----
 *
 * Table: k=[1,1,2,2] (group key), x=[10,20,NULL,NULL] (values).
 * Fused expression: x * 2  (MUL bypasses try_affine_sumavg_input which
 * only handles OP_ADD/OP_SUB; try_linear_sumavg_input_i64 only fires for
 * n_keys==0).  So expr_compile fires in group.c for n_keys=1.
 *
 * The critical invariant this test pins:
 *   expr_eval_full MUST set RAY_ATTR_HAS_NULLS on the output vec when the
 *   out register is nullable.  Without this attr, the accumulator's
 *   sentinel-skip mask (da_int_null_mask / sc_int_null_mask) is never set,
 *   NULL_I64 sentinels are summed as raw INT_MIN values, and non-null counts
 *   are wrong — all silently.
 *
 * Part A: direct attr check — compile x*2, eval, assert HAS_NULLS on output.
 *
 * Part B: GROUP BY k, AVG(x*2) — AVG returns NULL for all-null group (nn==0
 *   → NULL_F64; the `nn==0` guard in emit_agg_columns for AVG is the gate).
 *   group k=1: avg((10*2),(20*2)) = avg(20,40) = 30.0
 *   group k=2: all inputs NULL → result IS NULL
 *   This proves the attr is load-bearing: without HAS_NULLS, da_any_nullable
 *   is false, nn_count is never allocated, nn falls back to counts[gi]=2 (>0),
 *   and AVG would return 0.0/2 = 0.0 instead of NULL.
 *
 * Part C: GROUP BY k, AVG(x*2) fused == fallback (cross-check).
 *
 * Group order is hash-bucket order — scan key column to locate groups. */
static test_result_t test_fused_agg_input_allnull_group(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* k=[1,1,2,2], x=[10,20,NULL,NULL] */
    int64_t kv[] = {1, 1, 2, 2};
    int64_t xv[] = {10, 20, 0, 0};
    int64_t xi[] = {2, 3};
    ray_t* kcol = ray_vec_from_raw(RAY_I64, kv, 4);
    ray_t* xcol = vec_i64_with_nulls(xv, 4, xi, 2);

    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, ray_sym_intern("k", 1), kcol);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), xcol);
    ray_release(kcol);
    ray_release(xcol);

    /* ----- Part A: direct attr check ----- */
    {
        uint64_t ok_before    = ray_expr_compile_ok;
        uint64_t bails_before = expr_bails_total();

        ray_graph_t* gA = ray_graph_new(tbl);
        ray_op_t* xA  = ray_scan(gA, "x");
        ray_op_t* mulA = ray_mul(gA, xA, ray_const_i64(gA, 2));

        ray_expr_t exA;
        bool compiled = expr_compile(gA, tbl, mulA, &exA, &(ray_t*){NULL});
        TEST_ASSERT(compiled, "Part A: x*2 expr_compile must succeed for nullable i64");
        TEST_ASSERT(ray_expr_compile_ok > ok_before,
                    "Part A: compile_ok must increment");
        TEST_ASSERT(expr_bails_total() == bails_before,
                    "Part A: no bails for x*2 nullable");

        /* out register must be marked nullable */
        TEST_ASSERT(exA.regs[exA.out_reg].nullable,
                    "Part A: out register must be nullable");

        ray_t* evec = expr_eval_full(&exA, 4);
        TEST_ASSERT(evec && !RAY_IS_ERR(evec), "Part A: eval succeeded");
        TEST_ASSERT(evec->attrs & RAY_ATTR_HAS_NULLS,
                    "Part A: expr_eval_full output MUST have RAY_ATTR_HAS_NULLS");
        /* Also verify the null positions are correct (rows 2 and 3) */
        TEST_ASSERT(!ray_vec_is_null(evec, 0), "Part A: row 0 non-null");
        TEST_ASSERT(!ray_vec_is_null(evec, 1), "Part A: row 1 non-null");
        TEST_ASSERT( ray_vec_is_null(evec, 2), "Part A: row 2 null");
        TEST_ASSERT( ray_vec_is_null(evec, 3), "Part A: row 3 null");
        /* And non-null values are correct: 10*2=20, 20*2=40 */
        int64_t* ev = (int64_t*)ray_data(evec);
        TEST_ASSERT_FMT(ev[0] == 20, "Part A: row 0 expected 20, got %lld", (long long)ev[0]);
        TEST_ASSERT_FMT(ev[1] == 40, "Part A: row 1 expected 40, got %lld", (long long)ev[1]);

        ray_release(evec);
        ray_graph_free(gA);
    }

    /* ----- Parts B and C: GROUP BY k, AVG(x*2) — fused and fallback -----
     * AVG uses nn_count (gated on HAS_NULLS) as its divisor.  If HAS_NULLS
     * is missing: da_any_nullable=false, nn_count=NULL, nn falls back to
     * counts[gi]=2, AVG = 0/2 = 0.0 (WRONG).
     * If HAS_NULLS is set: nn_count=0 for group 2 → null finalization. */
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) ray_expr_disable = true;

        uint64_t ok_before    = ray_expr_compile_ok;
        uint64_t bails_before = expr_bails_total();

        ray_graph_t* g = ray_graph_new(tbl);
        ray_op_t* k_op    = ray_scan(g, "k");
        ray_op_t* x_op    = ray_scan(g, "x");
        /* x * 2: MUL bypasses try_affine_sumavg_input (ADD/SUB only) */
        ray_op_t* x2      = ray_mul(g, x_op, ray_const_i64(g, 2));
        ray_op_t* keys[1]    = { k_op };
        ray_op_t* agg_ins[1] = { x2 };
        uint16_t  agg_ops[1] = { OP_AVG };
        ray_op_t* grp = ray_group(g, keys, 1, agg_ops, agg_ins, 1);
        ray_t* result = ray_execute(g, grp);

        TEST_ASSERT_FALSE(RAY_IS_ERR(result));
        TEST_ASSERT_EQ_I(result->type, RAY_TABLE);
        TEST_ASSERT_EQ_I(ray_table_nrows(result), 2);

        /* Check fused engagement on pass 0 only */
        if (pass == 0) {
            bool fused = (ray_expr_compile_ok > ok_before) &&
                         (expr_bails_total() == bails_before);
            TEST_ASSERT(fused,
                "Part B: fused agg compile must fire (compile_ok advanced, no bails)");
        }

        /* result layout for n_keys=1: col 0 = k (key), col 1 = _0 (avg agg F64) */
        ray_t* key_col = ray_table_get_col_idx(result, 0);
        ray_t* avg_col = ray_table_get_col_idx(result, 1);
        TEST_ASSERT_NOT_NULL(key_col);
        TEST_ASSERT_NOT_NULL(avg_col);

        int64_t* kd = (int64_t*)ray_data(key_col);

        bool found_k1 = false, found_k2 = false;
        for (int64_t r = 0; r < 2; r++) {
            if (kd[r] == 1) {
                found_k1 = true;
                TEST_ASSERT_FMT(!ray_vec_is_null(avg_col, r),
                                "pass %d: group k=1 avg must NOT be null", pass);
                double v = ((double*)ray_data(avg_col))[r];
                TEST_ASSERT_FMT(fabs(v - 30.0) < 1e-9,
                                "pass %d: group k=1 avg(x*2) expected 30.0, got %g",
                                pass, v);
            } else if (kd[r] == 2) {
                found_k2 = true;
                /* Without HAS_NULLS: nn fallback = counts[gi]=2 → avg=0/2=0.0 (wrong).
                 * With HAS_NULLS: nn_count=0 → NULL finalization (correct). */
                TEST_ASSERT_FMT(ray_vec_is_null(avg_col, r),
                                "pass %d: group k=2 avg(x*2) must be NULL "
                                "(HAS_NULLS gates nn_count; without it AVG would return 0.0)",
                                pass);
            }
        }
        TEST_ASSERT_FMT(found_k1, "pass %d: group k=1 not found in result", pass);
        TEST_ASSERT_FMT(found_k2, "pass %d: group k=2 not found in result", pass);

        ray_release(result);
        ray_graph_free(g);

        if (pass == 1) ray_expr_disable = false;
    }

    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ---- Task 10: parted nullable columns through the fused path ---------------
 *
 * Fixture: 3 segments of I64, each 4 rows.
 *   seg0 = [1, 2, 3, 4]          — no nulls
 *   seg1 = [5, 6, 7, 8]          — nulls at local indices {1, 3}
 *   seg2 = [9, 10, 11, 12]       — no nulls
 * Expression: x + 7
 *
 * Part A — diff_run on the parted table.
 *   Streaming mode (exec.c dag_can_stream → true for elementwise ops)
 *   calls exec_node per segment with a flat copy of each segment's table.
 *   Each flat segment's expr_compile sees that segment's attrs:
 *     seg0/seg2: nullable=false, null_aware=false (fast path)
 *     seg1:      nullable=true,  null_aware=true  (sentinel-preserving path)
 *   Fused and fallback both concatenate segment results → must match.
 *   expect_fused=true: the flat-segment expr_compile fires on each segment.
 *
 * Part B — compile-time union: expr_compile on the raw parted table.
 *   When group.c (or similar) calls expr_compile(g, parted_tbl, ...) the
 *   compile sees ALL segments; the SCAN handler unions HAS_NULLS across segs.
 *   Assert regs[out_reg].nullable == true (seg1 poisons the union).
 *   Assert has_parted == true.
 *
 * Part C — expr_eval_full_parted correctness.
 *   eval on the compiled parted expr (has_parted=true) → expr_eval_full
 *   dispatches to expr_eval_full_parted.  Morsel evaluator uses compile-time
 *   nullable (=true union) for every segment; no-null segments just never
 *   match the sentinel check.  Verify output values and null positions:
 *     rows  0-3: {8,9,10,11}  — non-null (seg0)
 *     rows  4-7: {12,NULL,14,NULL}  — nulls at global {5,7} (seg1)
 *     rows 8-11: {16,17,18,19}  — non-null (seg2)
 *   Also assert output vector carries RAY_ATTR_HAS_NULLS. */

/* Build a 3-segment parted I64 column: seg0 all non-null, seg1 with 2 nulls,
 * seg2 all non-null.  Returns owned parted wrapper; caller releases. */
static ray_t* make_parted_i64_col(void) {
    int64_t v0[] = {1, 2, 3, 4};
    int64_t v1[] = {5, 6, 7, 8};
    int64_t v2[] = {9, 10, 11, 12};

    ray_t* s0 = ray_vec_from_raw(RAY_I64, v0, 4);
    ray_t* s1 = ray_vec_from_raw(RAY_I64, v1, 4);
    ray_t* s2 = ray_vec_from_raw(RAY_I64, v2, 4);
    ray_vec_set_null(s1, 1, true); /* local index 1 → global row 5 */
    ray_vec_set_null(s1, 3, true); /* local index 3 → global row 7 */

    /* Parted wrapper: data = array of 3 ray_t* pointers. */
    ray_t* col = ray_alloc(3 * sizeof(ray_t*));
    col->type = (int8_t)(RAY_PARTED_BASE + RAY_I64);
    col->len  = 3;
    col->attrs = 0;
    memset(col->aux, 0, sizeof(col->aux));
    ray_t** ptrs = (ray_t**)ray_data(col);
    ptrs[0] = s0;
    ptrs[1] = s1;
    ptrs[2] = s2;
    return col;
}

/* x + 7 (reuses build_add_const which scans "x") */

static test_result_t test_diff_parted_nullable(void) {
    ray_heap_init();
    (void)ray_sym_init();

    ray_t* col = make_parted_i64_col();
    TEST_ASSERT(col && !RAY_IS_ERR(col), "parted col");

    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), col);
    ray_release(col);
    TEST_ASSERT(tbl && !RAY_IS_ERR(tbl), "parted tbl");

    /* ----- Part A: streaming diff (per-segment fused compile) ----- */
    test_result_t r = diff_run(tbl, build_add_const, true);
    if (r.status != TEST_PASS) {
        ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
        return r;
    }

    /* ----- Part B: compile-time union check on raw parted table ----- */
    ray_t* xcol = ray_table_get_col(tbl, ray_sym_intern("x", 1));
    TEST_ASSERT(xcol && RAY_IS_PARTED(xcol->type), "col is parted");

    ray_graph_t* gc = ray_graph_new(tbl);
    ray_op_t* root_b = build_add_const(gc);
    ray_expr_t ex;
    bool ok = expr_compile(gc, tbl, root_b, &ex, &(ray_t*){NULL});
    TEST_ASSERT(ok, "expr_compile on parted tbl succeeds");
    TEST_ASSERT(ex.has_parted, "has_parted set");
    TEST_ASSERT(ex.regs[ex.out_reg].nullable,
                "compile-time nullable is true (union across segments)");
    /* The SCAN register for 'x' must also be marked nullable. */
    bool scan_nullable = false;
    for (uint8_t r2 = 0; r2 < ex.n_regs; r2++) {
        if (ex.regs[r2].kind == REG_SCAN && ex.regs[r2].nullable) {
            scan_nullable = true; break;
        }
    }
    TEST_ASSERT(scan_nullable, "SCAN reg nullable = union across segs");

    /* ----- Part C: expr_eval_full_parted correctness ----- */
    int64_t nrows = ray_table_nrows(tbl); /* 12 = 4+4+4 */
    TEST_ASSERT_FMT(nrows == 12, "nrows=%lld", (long long)nrows);

    ray_t* res = expr_eval_full(&ex, nrows);
    TEST_ASSERT(res && !RAY_IS_ERR(res), "eval result valid");
    TEST_ASSERT_FMT(res->len == 12, "result len=%lld", (long long)res->len);
    TEST_ASSERT(res->attrs & RAY_ATTR_HAS_NULLS, "output carries HAS_NULLS");

    /* Expected output: seg0→{8,9,10,11}, seg1→{12,NULL,14,NULL}, seg2→{16,17,18,19} */
    int64_t expect_val[] = {8,9,10,11, 12,0,14,0, 16,17,18,19};
    int      expect_null[] = {0,0,0,0, 0,1,0,1, 0,0,0,0};
    int64_t* d = (int64_t*)ray_data(res);
    for (int64_t i = 0; i < 12; i++) {
        bool is_n = ray_vec_is_null(res, i);
        TEST_ASSERT_FMT(is_n == (bool)expect_null[i],
                        "null at %lld: got=%d want=%d", (long long)i, is_n, expect_null[i]);
        if (!is_n) {
            TEST_ASSERT_FMT(d[i] == expect_val[i],
                            "val at %lld: got=%lld want=%lld",
                            (long long)i, (long long)d[i], (long long)expect_val[i]);
        }
    }

    ray_release(res);
    ray_graph_free(gc);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ---- F64 AND/OR choke: nullable F64 inputs to AND/OR bail EXPR_BAIL_NULL_SHAPE ----
 *
 * Shape: ray_and(g, scan("f"), scan("g")) where f and g are nullable F64 columns.
 * Graph-build (graph.c): ray_and always emits OP_AND with out_type RAY_BOOL —
 *   inputs are accepted regardless of type; rejection happens at compile time.
 * expr_compile: the BOOL output path sets ins_null_aware=true for F64 AND/OR
 *   (op==OP_AND || OP_OR overrides the F64 type check at line ~702), then the
 *   null-capability choke fires because expr_null_capable returns false for
 *   (dt=BOOL, t1=F64, op=OP_AND) — only I64 operands are wired.
 *   Result: EXPR_BAIL_NULL_SHAPE is counted; fused falls through to fallback.
 *
 * Assertions:
 *   - ray_expr_bail_counts[EXPR_BAIL_NULL_SHAPE] advances after the first execute
 *   - diff_run(tbl, build_f64_and, false): values agree fused-via-fallback == fallback
 *
 * Table: reuses make_f64_minmax_table() which has nullable F64 columns "f" and "g". */
static ray_op_t* build_f64_and(ray_graph_t* g) {
    return ray_and(g, ray_scan(g, "f"), ray_scan(g, "g"));
}

static test_result_t test_diff_f64_andor_chokes(void) {
    ray_heap_init(); (void)ray_sym_init();

    ray_t* tbl = make_f64_minmax_table();

    /* Snapshot EXPR_BAIL_NULL_SHAPE before first execute */
    uint64_t null_shape_before = ray_expr_bail_counts[EXPR_BAIL_NULL_SHAPE];

    /* First execute: fused compile should bail and fall through to fallback */
    ray_graph_t* g1 = ray_graph_new(tbl);
    ray_t* r1 = ray_execute(g1, build_f64_and(g1));
    TEST_ASSERT(r1 && !RAY_IS_ERR(r1), "first execute succeeded via fallback");

    TEST_ASSERT_FMT(ray_expr_bail_counts[EXPR_BAIL_NULL_SHAPE] > null_shape_before,
                    "EXPR_BAIL_NULL_SHAPE must advance (was %llu, now %llu)",
                    (unsigned long long)null_shape_before,
                    (unsigned long long)ray_expr_bail_counts[EXPR_BAIL_NULL_SHAPE]);

    ray_release(r1);
    ray_graph_free(g1);

    /* diff_run: expect_fused=false — shape must bail, but fused-via-fallback == fallback */
    test_result_t res = diff_run(tbl, build_f64_and, false);

    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return res;
}


/* ---- Issue #533: null-bearing SYM columns fuse when every consumer is a
 * comparison against a non-null constant or another SYM column -------------
 *
 * A null SYM is id 0, below every real intern id, and the fallback treats a
 * null SYM as "smaller than everything" in all six comparisons (null == null,
 * null != x, null < x are true; null == x, x < null are false).  Raw id
 * equality compares in the fused lane give the same table. Ordered compares
 * must use lexical ranks (#738), so they now take the vocabulary-LUT path.
 * Consumers that read the lane as a value
 * (ISNULL, CAST, arithmetic) still need the proof and must bail. */

/* SYM column at the given width: "a","b",NULL,"a","c",NULL,"b","a","c" */
static ray_t* make_sym_col_with_nulls(uint8_t width) {
    const char* names[] = {"a","b","","a","c","","b","a","c"};
    ray_t* v = ray_sym_vec_new(width, 9);
    for (int i = 0; i < 9; i++) {
        int64_t id = names[i][0] ? ray_sym_intern(names[i], 1) : 0;
        uint8_t b8 = (uint8_t)id; uint16_t b16 = (uint16_t)id;
        uint32_t b32 = (uint32_t)id; int64_t b64 = id;
        const void* src = width == RAY_SYM_W8  ? (const void*)&b8  :
                          width == RAY_SYM_W16 ? (const void*)&b16 :
                          width == RAY_SYM_W32 ? (const void*)&b32 : (const void*)&b64;
        v = ray_vec_append(v, src);
    }
    return v;
}

/* second SYM column, W64: "a",NULL,NULL,"c","c","b",NULL,"a","b" */
static ray_t* make_sym_col2_with_nulls(void) {
    const char* names[] = {"a","","","c","c","b","","a","b"};
    ray_t* v = ray_sym_vec_new(RAY_SYM_W64, 9);
    for (int i = 0; i < 9; i++) {
        int64_t id = names[i][0] ? ray_sym_intern(names[i], 1) : 0;
        v = ray_vec_append(v, &id);
    }
    return v;
}

static ray_t* make_sym_null_table(void) {
    ray_t* s  = make_sym_col_with_nulls(RAY_SYM_W8);
    ray_t* s2 = make_sym_col2_with_nulls();
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, ray_sym_intern("s", 1), s);
    tbl = ray_table_add_col(tbl, ray_sym_intern("s2", 2), s2);
    ray_release(s); ray_release(s2);
    return tbl;
}

static ray_op_t* b_sym_eq_const(ray_graph_t* g) { return ray_eq(g, ray_scan(g, "s"), ray_const_str(g, "b", 1)); }
static ray_op_t* b_sym_ne_const(ray_graph_t* g) { return ray_ne(g, ray_scan(g, "s"), ray_const_str(g, "b", 1)); }
static ray_op_t* b_sym_lt_const(ray_graph_t* g) { return ray_lt(g, ray_scan(g, "s"), ray_const_str(g, "b", 1)); }
static ray_op_t* b_sym_le_const(ray_graph_t* g) { return ray_le(g, ray_scan(g, "s"), ray_const_str(g, "b", 1)); }
static ray_op_t* b_sym_gt_const(ray_graph_t* g) { return ray_gt(g, ray_scan(g, "s"), ray_const_str(g, "b", 1)); }
static ray_op_t* b_sym_ge_const(ray_graph_t* g) { return ray_ge(g, ray_scan(g, "s"), ray_const_str(g, "b", 1)); }
static ray_op_t* b_const_eq_sym(ray_graph_t* g) { return ray_eq(g, ray_const_str(g, "b", 1), ray_scan(g, "s")); }
static ray_op_t* b_sym_and_or(ray_graph_t* g) {
    return ray_or(g, ray_and(g, ray_ne(g, ray_scan(g, "s"), ray_const_str(g, "a", 1)),
                                ray_lt(g, ray_scan(g, "s"), ray_const_str(g, "c", 1))),
                     ray_eq(g, ray_scan(g, "s"), ray_const_str(g, "c", 1)));
}
static ray_op_t* b_sym_eq_col(ray_graph_t* g) { return ray_eq(g, ray_scan(g, "s"), ray_scan(g, "s2")); }
static ray_op_t* b_sym_ne_col(ray_graph_t* g) { return ray_ne(g, ray_scan(g, "s"), ray_scan(g, "s2")); }
static ray_op_t* b_sym_isnull(ray_graph_t* g) { return ray_isnull(g, ray_scan(g, "s")); }
static ray_op_t* b_sym_eq_and_isnull(ray_graph_t* g) {
    return ray_or(g, ray_eq(g, ray_scan(g, "s"), ray_const_str(g, "a", 1)),
                     ray_isnull(g, ray_scan(g, "s")));
}

static test_result_t test_diff_sym_nulls_cmp_const(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_sym_null_table();
    static const expr_builder_t builders[] = {
        b_sym_eq_const, b_sym_ne_const, b_sym_lt_const, b_sym_le_const,
        b_sym_gt_const, b_sym_ge_const, b_const_eq_sym, b_sym_and_or,
    };
    test_result_t r = { TEST_PASS, NULL };
    for (size_t i = 0; i < sizeof(builders) / sizeof(builders[0]) && r.status == TEST_PASS; i++)
        r = diff_run(tbl, builders[i], i < 2 || i == 6);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_sym_nulls_cmp_col(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_sym_null_table();
    test_result_t r = diff_run(tbl, b_sym_eq_col, true);
    if (r.status == TEST_PASS) r = diff_run(tbl, b_sym_ne_col, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

/* A consumer that reads the SYM lane as a value keeps the null proof: with
 * nulls present the compile must bail EXPR_BAIL_NULLS, even when the same
 * column also feeds a null-safe comparison elsewhere in the tree. */
static test_result_t test_sym_nulls_value_consumer_bails(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_sym_null_table();
    test_result_t r = { TEST_PASS, NULL };
    static const expr_builder_t builders[] = { b_sym_isnull, b_sym_eq_and_isnull };
    for (size_t i = 0; i < 2 && r.status == TEST_PASS; i++) {
        uint64_t nulls_before = ray_expr_bail_counts[EXPR_BAIL_NULLS];
        r = diff_run(tbl, builders[i], false);
        if (r.status == TEST_PASS && ray_expr_bail_counts[EXPR_BAIL_NULLS] == nulls_before)
            r = (test_result_t){ TEST_FAIL, "value consumer of null SYM did not bail NULLS" };
    }
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

static test_result_t test_diff_sym_nulls_parted(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* s0 = make_sym_col_with_nulls(RAY_SYM_W8);
    ray_t* s1 = make_sym_col_with_nulls(RAY_SYM_W16);
    ray_t* s2 = make_sym_col_with_nulls(RAY_SYM_W64);
    ray_t* col = ray_alloc(3 * sizeof(ray_t*));
    col->type = (int8_t)(RAY_PARTED_BASE + RAY_SYM);
    col->len  = 3;
    col->attrs = 0;
    memset(col->aux, 0, sizeof(col->aux));
    ray_t** ptrs = (ray_t**)ray_data(col);
    ptrs[0] = s0; ptrs[1] = s1; ptrs[2] = s2;
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, ray_sym_intern("s", 1), col);
    ray_release(col);
    test_result_t r = diff_run(tbl, b_sym_eq_const, true);
    if (r.status == TEST_PASS) r = diff_run(tbl, b_sym_ne_const, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}


/* ---- Chunk-zone skip must keep null rows for NE / LT / LE ---------------
 *
 * The null-aware truth table ranks a null below every value: null != c,
 * null < c and null <= c are TRUE.  Zone extrema exclude nulls, so an
 * all-fail decision taken from extrema alone drops those rows whenever the
 * chunk also holds a null.  Layout: chunk_log2 = 10 so each 1024-row morsel
 * is exactly one chunk.  Chunk 0 is all 5 with a null at row 7, chunk 1 is
 * all 9 with a null at row 1030, chunk 2 is all 5, chunk 3 is 1..1024. */
#define ZN_ROWS 4096
static int64_t zn_vals[ZN_ROWS];
static bool    zn_null[ZN_ROWS];

static ray_t* make_zone_null_table(void) {
    ray_t* v = ray_vec_new(RAY_I64, ZN_ROWS);
    for (int64_t i = 0; i < ZN_ROWS; i++) {
        int64_t x = i < 1024 ? 5 : i < 2048 ? 9 : i < 3072 ? 5 : (i - 3072 + 1);
        zn_vals[i] = x; zn_null[i] = false;
        v = ray_vec_append(v, &x);
    }
    ray_vec_set_null(v, 7, true);    zn_null[7] = true;
    ray_vec_set_null(v, 1030, true); zn_null[1030] = true;
    ray_t* r = ray_index_attach_chunk_zone(&v, 10);
    if (RAY_IS_ERR(r)) { ray_release(v); return r; }
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), v);
    ray_release(v);
    return tbl;
}

static int zn_expect(int64_t i, uint16_t op) {
    const int64_t c = 5;
    if (zn_null[i]) return op == OP_NE || op == OP_LT || op == OP_LE;
    int64_t v = zn_vals[i];
    switch (op) {
        case OP_EQ: return v == c; case OP_NE: return v != c;
        case OP_LT: return v <  c; case OP_LE: return v <= c;
        case OP_GT: return v >  c; default:    return v >= c;
    }
}

static uint16_t zn_op;
static ray_op_t* b_zone_cmp(ray_graph_t* g) {
    ray_op_t* x = ray_scan(g, "x"); ray_op_t* c = ray_const_i64(g, 5);
    switch (zn_op) {
        case OP_EQ: return ray_eq(g, x, c); case OP_NE: return ray_ne(g, x, c);
        case OP_LT: return ray_lt(g, x, c); case OP_LE: return ray_le(g, x, c);
        case OP_GT: return ray_gt(g, x, c); default:    return ray_ge(g, x, c);
    }
}

static test_result_t test_zone_skip_keeps_nulls_expr(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_zone_null_table();
    TEST_ASSERT(tbl && !RAY_IS_ERR(tbl), "zone table");
    static const uint16_t ops[] = { OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE };
    for (size_t k = 0; k < 6; k++) {
        zn_op = ops[k];
        ray_graph_t* g = ray_graph_new(tbl);
        ray_t* r = ray_execute(g, b_zone_cmp(g));
        TEST_ASSERT(r && !RAY_IS_ERR(r) && r->type == RAY_BOOL && r->len == ZN_ROWS, "bool result");
        const uint8_t* d = (const uint8_t*)ray_data(r);
        for (int64_t i = 0; i < ZN_ROWS; i++)
            TEST_ASSERT_FMT((int)d[i] == zn_expect(i, ops[k]),
                            "op %u row %lld: got %d want %d",
                            (unsigned)ops[k], (long long)i, (int)d[i], zn_expect(i, ops[k]));
        ray_release(r); ray_graph_free(g);
    }
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* fused_pred.c has the same chunk-zone arms.  It admits nullable numeric
 * columns with null-as-minimum ordering and today routes them through the
 * typed per-row compare ahead of the zone block, so the guarded arms are
 * not reached with nulls yet.  Drive fp_eval_pred one chunk at a time,
 * exactly as the morsel loop does, and check every row, so the contract
 * holds whichever path a future change sends nullable columns down. */
static test_result_t test_zone_skip_keeps_nulls_fused_pred(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_t* tbl = make_zone_null_table();
    TEST_ASSERT(tbl && !RAY_IS_ERR(tbl), "zone table");
    static const uint16_t ops[] = { OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE };
    static uint8_t bits[ZN_ROWS];
    for (size_t k = 0; k < 6; k++) {
        zn_op = ops[k];
        ray_graph_t* g = ray_graph_new(tbl);
        fp_pred_t fp;
        TEST_ASSERT(fp_compile_pred(g, b_zone_cmp(g), tbl, &fp, &(ray_t*){NULL}) == 0, "fp compiles");
        for (int64_t ms = 0; ms < ZN_ROWS; ms += 1024)
            fp_eval_pred(&fp, ms, ms + 1024, bits + ms);
        for (int64_t i = 0; i < ZN_ROWS; i++)
            TEST_ASSERT_FMT((int)bits[i] == zn_expect(i, ops[k]),
                            "fp op %u row %lld: got %d want %d",
                            (unsigned)ops[k], (long long)i, (int)bits[i], zn_expect(i, ops[k]));
        fp_pred_cleanup(&fp); ray_graph_free(g);
    }
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* #738: vocabularies deliberately disagree with lexical order and with
 * each other. Check actual lexical answers, not just fused/fallback parity. */
static ray_t* sym_order_test_vec(ray_sym_domain_t* dom, uint8_t width,
                                int64_t n, bool right) {
    const char* left_names[] = {"zz", "mm", "", "aa", "mm"};
    const char* right_names[] = {"mm", "zz", "", "mm", "aa"};
    const char** names = right ? right_names : left_names;
    ray_t* v = ray_sym_vec_new(width, n);
    if (!v || RAY_IS_ERR(v)) return v;
    ray_sym_domain_retain(dom);
    v->sym_domain = dom;
    v->len = n;
    for (int64_t i = 0; i < n; i++) {
        int64_t id = ray_sym_domain_find(dom, names[i % 5], strlen(names[i % 5]));
        ray_write_sym(ray_data(v), i, id, RAY_SYM, width);
        if (id == 0) ray_vec_set_null(v, i, true);
    }
    return v;
}

static test_result_t test_sym_ordered_domains_widths(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_sym_domain_t* d1 = ray_sym_domain_new();
    ray_sym_domain_t* d2 = ray_sym_domain_new();
    TEST_ASSERT(d1 && d2, "private domains");
    const char* a[] = {"zz", "mm", "aa"};
    const char* b[] = {"aa", "zz", "mm"};
    for (int i = 0; i < 3; i++) {
        TEST_ASSERT(ray_sym_intern(a[i], 2) >= 0, "runtime intern");
        TEST_ASSERT(ray_sym_domain_intern(d1, a[i], 2) >= 0, "left intern");
        TEST_ASSERT(ray_sym_domain_intern(d2, b[i], 2) >= 0, "right intern");
    }
    typedef ray_op_t* (*cmp_ctor_t)(ray_graph_t*, ray_op_t*, ray_op_t*);
    const cmp_ctor_t ctors[] = {ray_lt, ray_le, ray_gt, ray_ge};
    const int lr[] = {3, 2, 0, 1, 2}, rr[] = {2, 3, 0, 2, 1};
    for (int domains = 0; domains < 3; domains++) {
        ray_sym_domain_t* ld = domains == 0 ? ray_sym_runtime_domain() : d1;
        ray_sym_domain_t* rd = domains == 2 ? d2 : ld;
        for (uint8_t width = RAY_SYM_W8; width <= RAY_SYM_W64; width++) {
            int64_t n = domains == 2 && width == RAY_SYM_W16 ? 50000 : 5;
            ray_t* l = sym_order_test_vec(ld, width, n, false);
            ray_t* r = sym_order_test_vec(rd, RAY_SYM_W64, n, true);
            ray_t* tbl = ray_table_new(2);
            tbl = ray_table_add_col(tbl, ray_sym_intern("s", 1), l);
            tbl = ray_table_add_col(tbl, ray_sym_intern("t", 1), r);
            TEST_ASSERT(tbl && !RAY_IS_ERR(tbl), "symbol table");
            for (int k = 0; k < 4; k++) {
                /* Column, present string, absent string, null string,
                 * and a length-one SYM vector from another domain. */
                for (int mode = 0; mode < 5; mode++) {
                    ray_graph_t* g = ray_graph_new(tbl);
                    ray_op_t* rhs;
                    ray_t* one = NULL;
                    if (mode == 0) rhs = ray_scan(g, "t");
                    else if (mode == 4) {
                        one = sym_order_test_vec(rd, RAY_SYM_W32, 1, true);
                        rhs = ray_const_vec(g, one);
                    } else {
                        const char* lit = mode == 1 ? "mm" : mode == 2 ? "nn" : "";
                        rhs = ray_const_str(g, lit, strlen(lit));
                    }
                    ray_op_t* pred = ctors[k](g, ray_scan(g, "s"), rhs);
                    ray_t* out = ray_execute(g, pred);
                    TEST_ASSERT(out && !RAY_IS_ERR(out), "ordered result");
                    TEST_ASSERT_EQ_I(out->type, RAY_BOOL);
                    TEST_ASSERT_EQ_I(out->len, n);
                    for (int64_t i = 0; i < n; i++) {
                        int left = lr[i % 5] * 2;
                        int right = mode == 0 ? rr[i % 5] * 2 :
                                    mode == 2 ? 5 : mode == 3 ? 0 : 4;
                        bool want = k == 0 ? left < right : k == 1 ? left <= right :
                                    k == 2 ? left > right : left >= right;
                        TEST_ASSERT_FMT(((bool*)ray_data(out))[i] == want,
                            "domain=%d width=%u op=%d mode=%d row=%lld",
                            domains, width, k, mode, (long long)i);
                    }
                    ray_release(out);
                    ray_graph_free(g);
                    ray_release(one);
                }
            }
            ray_release(l); ray_release(r); ray_release(tbl);
        }
    }
    ray_sym_domain_release(d1); ray_sym_domain_release(d2);
    ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* == and != of two SYM vectors: a null is id 0, null == null and null != x.
 * Every answer is checked against the names each row holds, on the fused and
 * the fallback route: every width on either side, a serial and a parallel
 * length, slices at different offsets, one shared and two private
 * dictionaries, and nulls on both sides, one side or none.  Last, a
 * nullable I32 against a nullable I64 that holds a real INT32_MIN where only
 * the I32 is null: the value compare alone answers those rows (and the rows
 * null on both sides) wrongly, so these keep the null pass SYM operands
 * skip. */
static const char* sym_eqnull_name(int pat, int64_t i) {
    static const char* nl[] = {"a", "", "b", "c", "", "a", "b"};
    static const char* nr[] = {"a", "b", "", "c", "", "b", "a", "", "c", "a", "b"};
    static const char* nn[] = {"c", "a", "b", "b", "a"};
    return pat == 0 ? nl[i % 7] : pat == 1 ? nr[i % 11] : nn[i % 5];
}

static ray_t* sym_eqnull_vec(ray_sym_domain_t* dom, uint8_t width, int pat, int64_t n) {
    ray_t* v = ray_sym_vec_new(width, n);
    if (!v || RAY_IS_ERR(v)) return v;
    ray_sym_domain_retain(dom);
    v->sym_domain = dom;
    v->len = n;
    int64_t ids[11];
    for (int k = 0; k < 11; k++) {
        const char* s = sym_eqnull_name(pat, k);
        ids[k] = ray_sym_domain_find(dom, s, strlen(s));
    }
    int period = pat == 0 ? 7 : pat == 1 ? 11 : 5;
    for (int64_t i = 0; i < n; i++) {
        int64_t id = ids[i % period];
        ray_write_sym(ray_data(v), i, (uint64_t)id, RAY_SYM, width);
        if (id == 0) ray_vec_set_null(v, i, true);
    }
    return v;
}

static test_result_t test_sym_eq_ne_nulls_widths(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_sym_domain_t* d1 = ray_sym_domain_new();
    ray_sym_domain_t* d2 = ray_sym_domain_new();
    TEST_ASSERT(d1 && d2, "private domains");
    const char* a[] = {"a", "b", "c"};
    const char* b[] = {"c", "a", "b"};
    for (int i = 0; i < 3; i++) {
        TEST_ASSERT(ray_sym_intern(a[i], 1) > 0 && ray_sym_intern(a[i], 1) < 256, "runtime intern");
        TEST_ASSERT(ray_sym_domain_intern(d1, a[i], 1) > 0, "left intern");
        TEST_ASSERT(ray_sym_domain_intern(d2, b[i], 1) > 0, "right intern");
    }
    const int pats[3][2] = { {0, 1}, {0, 2}, {2, 1} };
    const int64_t lens[2] = { 9, RAY_PARALLEL_THRESHOLD + 4099 };
    for (int domains = 0; domains < 3; domains++)
    for (uint8_t lw = RAY_SYM_W8; lw <= RAY_SYM_W64; lw++)
    for (int rk = 0; rk < 2; rk++)
    for (int pk = 0; pk < 3; pk++)
    for (int nk = 0; nk < 2; nk++)
    for (int sliced = 0; sliced < 2; sliced++) {
        /* the parallel length: nulls on both sides, sliced, every width
         * on each side; the serial one takes every shape */
        if (nk && (pk || rk || !sliced)) continue;
        uint8_t rw = rk ? lw : (uint8_t)((lw + 1) & 3);
        ray_sym_domain_t* ld = domains == 0 ? ray_sym_runtime_domain() : d1;
        ray_sym_domain_t* rd = domains == 2 ? d2 : ld;
        int64_t n = lens[nk];
        int64_t lo = sliced ? 3 : 0, ro = sliced ? 5 : 0;
        ray_t* l = sym_eqnull_vec(ld, lw, pats[pk][0], n + lo);
        ray_t* r = sym_eqnull_vec(rd, rw, pats[pk][1], n + ro);
        TEST_ASSERT(l && r && !RAY_IS_ERR(l) && !RAY_IS_ERR(r), "symbol vectors");
        ray_t* lv = sliced ? ray_vec_slice(l, lo, n) : (ray_retain(l), l);
        ray_t* rv = sliced ? ray_vec_slice(r, ro, n) : (ray_retain(r), r);
        TEST_ASSERT(lv && rv && !RAY_IS_ERR(lv) && !RAY_IS_ERR(rv), "operands");
        for (int ne = 0; ne < 2; ne++)
        for (int fb = 0; fb < 2; fb++) {
            ray_expr_disable = fb != 0;
            ray_graph_t* g = ray_graph_new(NULL);
            ray_op_t* lop = ray_const_vec(g, lv);
            ray_op_t* rop = ray_const_vec(g, rv);
            ray_t* out = ray_execute(g, ne ? ray_ne(g, lop, rop) : ray_eq(g, lop, rop));
            ray_expr_disable = false;
            TEST_ASSERT(out && !RAY_IS_ERR(out), "comparison result");
            TEST_ASSERT_EQ_I(out->type, RAY_BOOL);
            TEST_ASSERT_EQ_I(out->len, n);
            const uint8_t* o = (const uint8_t*)ray_data(out);
            for (int64_t i = 0; i < n; i++) {
                const char* x = sym_eqnull_name(pats[pk][0], i + lo);
                const char* y = sym_eqnull_name(pats[pk][1], i + ro);
                int want = (x[0] == y[0]) != ne;
                TEST_ASSERT_FMT(o[i] == want,
                    "domains=%d lw=%u rw=%u pat=%d n=%lld sliced=%d op=%s fallback=%d row=%lld",
                    domains, lw, rw, pk, (long long)n, sliced, ne ? "!=" : "==", fb,
                    (long long)i);
            }
            ray_release(out);
            ray_graph_free(g);
        }
        ray_release(lv); ray_release(rv); ray_release(l); ray_release(r);
    }
    for (int nk = 0; nk < 2; nk++) {
        int64_t n = lens[nk];
        ray_t* x = ray_vec_new(RAY_I32, n);
        ray_t* y = ray_vec_new(RAY_I64, n);
        TEST_ASSERT(x && y && !RAY_IS_ERR(x) && !RAY_IS_ERR(y), "integer vectors");
        x->len = n; y->len = n;
        for (int64_t i = 0; i < n; i++) {
            ((int32_t*)ray_data(x))[i] = (int32_t)(i % 5);
            /* a real INT32_MIN where only x is null: its widened sentinel */
            ((int64_t*)ray_data(y))[i] = i % 3 == 0 ? (int64_t)INT32_MIN : i % 7;
            if (i % 3 == 0) ray_vec_set_null(x, i, true);
            if (i % 4 == 0) ray_vec_set_null(y, i, true);
        }
        for (int ne = 0; ne < 2; ne++)
        for (int fb = 0; fb < 2; fb++) {
            ray_expr_disable = fb != 0;
            ray_graph_t* g = ray_graph_new(NULL);
            ray_op_t* lop = ray_const_vec(g, x);
            ray_op_t* rop = ray_const_vec(g, y);
            ray_t* out = ray_execute(g, ne ? ray_ne(g, lop, rop) : ray_eq(g, lop, rop));
            ray_expr_disable = false;
            TEST_ASSERT(out && !RAY_IS_ERR(out), "integer comparison");
            TEST_ASSERT_EQ_I(out->type, RAY_BOOL);
            TEST_ASSERT_EQ_I(out->len, n);
            const uint8_t* o = (const uint8_t*)ray_data(out);
            for (int64_t i = 0; i < n; i++) {
                bool xn = i % 3 == 0, yn = i % 4 == 0;
                int eq = xn || yn ? xn && yn : i % 5 == i % 7;
                TEST_ASSERT_FMT(o[i] == (eq != ne), "i32/i64 n=%lld op=%s fallback=%d row=%lld",
                                (long long)n, ne ? "!=" : "==", fb, (long long)i);
            }
            ray_release(out);
            ray_graph_free(g);
        }
        ray_release(x); ray_release(y);
    }
    ray_sym_domain_release(d1); ray_sym_domain_release(d2);
    ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* Ordered partition keys must not prune segments by raw intern id. Also
 * exercise a parted SYM data column with a different width per segment. */
static test_result_t test_sym_ordered_partitions(void) {
    ray_heap_init(); (void)ray_sym_init();
    (void)ray_sym_intern("zz", 2);
    int64_t mm = ray_sym_intern("mm", 2);
    (void)ray_sym_intern("aa", 2);
    ray_t* keys = sym_order_test_vec(ray_sym_runtime_domain(), RAY_SYM_W64, 5, false);
    int64_t counts[] = {2, 2, 2, 2, 2};
    ray_t* mc = ray_alloc(2 * sizeof(ray_t*));
    mc->type = RAY_MAPCOMMON; mc->len = 2;
    ((ray_t**)ray_data(mc))[0] = keys;
    ((ray_t**)ray_data(mc))[1] = ray_vec_from_raw(RAY_I64, counts, 5);
    ray_t* vals = ray_alloc(5 * sizeof(ray_t*));
    vals->type = RAY_PARTED_BASE + RAY_I64; vals->len = 5;
    ray_t* syms = ray_alloc(5 * sizeof(ray_t*));
    syms->type = RAY_PARTED_BASE + RAY_SYM; syms->len = 5;
    for (int i = 0; i < 5; i++) {
        int64_t rows[] = {2 * i, 2 * i + 1};
        ((ray_t**)ray_data(vals))[i] = ray_vec_from_raw(RAY_I64, rows, 2);
        uint8_t width = (uint8_t)(i % 4);
        ray_t* seg = ray_sym_vec_new(width, 2);
        seg->len = 2;
        int64_t id = ray_read_sym(ray_data(keys), i, RAY_SYM, keys->attrs);
        ray_write_sym(ray_data(seg), 0, id, RAY_SYM, width);
        ray_write_sym(ray_data(seg), 1, id, RAY_SYM, width);
        if (id == 0) { ray_vec_set_null(seg, 0, true); ray_vec_set_null(seg, 1, true); }
        ((ray_t**)ray_data(syms))[i] = seg;
    }
    ray_t* tbl = ray_table_new(3);
    tbl = ray_table_add_col(tbl, ray_sym_intern("pkey", 4), mc);
    tbl = ray_table_add_col(tbl, ray_sym_intern("val", 3), vals);
    tbl = ray_table_add_col(tbl, ray_sym_intern("s", 1), syms);
    ray_t* lit = ray_sym(mm);
    for (int key = 0; key < 2; key++) {
        ray_graph_t* g = ray_graph_new(tbl);
        ray_op_t* pred = ray_lt(g, ray_scan(g, key ? "pkey" : "s"), ray_const_atom(g, lit));
        ray_op_t* root = ray_filter(g, ray_scan(g, "val"), pred);
        ray_op_t* opt = ray_optimize(g, root);
        for (uint32_t i = 0; i < g->ext_count; i++)
            TEST_ASSERT(!g->ext_nodes[i] || !g->ext_nodes[i]->seg_mask,
                        "symbol ordering cannot prune by numeric id");
        ray_t* out = ray_execute(g, opt);
        TEST_ASSERT(out && !RAY_IS_ERR(out), "parted ordering");
        TEST_ASSERT_EQ_I(out->type, RAY_I64);
        TEST_ASSERT_EQ_I(out->len, 4);
        for (int i = 0; i < 4; i++) TEST_ASSERT_EQ_I(((int64_t*)ray_data(out))[i], i + 4);
        ray_release(out); ray_graph_free(g);
    }
    ray_release(lit); ray_release(mc); ray_release(vals); ray_release(syms); ray_release(tbl);
    ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* A few used ids spread across a much larger domain exercise sparse-map
 * growth, union ranking, and scalar broadcasts without runtime interning. */
static test_result_t test_sym_ordered_sparse_no_intern(void) {
    ray_heap_init(); (void)ray_sym_init();
    ray_sym_domain_t* dom[2] = {ray_sym_domain_new(), ray_sym_domain_new()};
    TEST_ASSERT(dom[0] && dom[1], "domains");
    enum { VOCAB = 70001, PERIOD = 257, N = 50003 };
    char buf[64];
    for (int side = 0; side < 2; side++) {
        for (int i = 0; i < VOCAB; i++) {
            int value = side ? VOCAB - 1 - i : i;
            int len = snprintf(buf, sizeof(buf), "common-prefix-%05d", value);
            TEST_ASSERT(ray_sym_domain_intern(dom[side], buf, (size_t)len) >= 0, "intern fixture");
        }
    }
    ray_t* col[2];
    int values[2][N];
    for (int side = 0; side < 2; side++) {
        col[side] = ray_sym_vec_new(side ? RAY_SYM_W64 : RAY_SYM_W32, N);
        TEST_ASSERT(col[side] && !RAY_IS_ERR(col[side]), "column");
        col[side]->len = N;
        ray_sym_domain_retain(dom[side]); col[side]->sym_domain = dom[side];
        for (int i = 0; i < N; i++) {
            int j = i % PERIOD;
            int value = j % 31 == 0 ? -1 : (j * (side ? 521 : 271)) % VOCAB;
            values[side][i] = value;
            int64_t id = value < 0 ? 0 : side ? VOCAB - value : value + 1;
            ray_write_sym(ray_data(col[side]), i, id, RAY_SYM, col[side]->attrs);
        }
    }
    uint32_t before = ray_sym_count();
    const uint16_t ops[] = {OP_LT, OP_LE, OP_GT, OP_GE};
    for (int k = 0; k < 4; k++) {
        ray_t* out = exec_sym_order(ops[k], col[0], col[1], false, false);
        TEST_ASSERT(out && !RAY_IS_ERR(out), "sparse union ranks");
        for (int i = 0; i < N; i++) {
            int l = values[0][i], r = values[1][i];
            bool want = k == 0 ? l < r : k == 1 ? l <= r : k == 2 ? l > r : l >= r;
            TEST_ASSERT_EQ_I(((bool*)ray_data(out))[i], want);
        }
        ray_release(out);
    }
    for (int q = 0; q < 64; q++) {
        int value = 30000 + q;
        int len = snprintf(buf, sizeof(buf), "common-prefix-%05d-extra", value);
        ray_t* lit = ray_str(buf, (size_t)len);
        ray_t* out = exec_sym_order(OP_LT, col[0], lit, false, true);
        TEST_ASSERT(out && !RAY_IS_ERR(out), "sparse literal verdicts");
        for (int i = 0; i < N; i++)
            TEST_ASSERT_EQ_I(((bool*)ray_data(out))[i], values[0][i] <= value);
        ray_release(out); ray_release(lit);
    }
    /* A scalar from a FILE-like domain must not translate its vocabulary
     * into runtime ids just to obtain the literal's bytes. */
    ray_t* one = ray_vec_slice(col[1], 1, 1);
    ray_t* out = exec_sym_order(OP_GT, one, col[0], true, false);
    TEST_ASSERT(out && !RAY_IS_ERR(out), "domain scalar broadcast");
    for (int i = 0; i < N; i++)
        TEST_ASSERT_EQ_I(((bool*)ray_data(out))[i], values[1][1] > values[0][i]);
    TEST_ASSERT_EQ_I(ray_sym_count(), before);
    ray_release(out); ray_release(one);
    for (int side = 0; side < 2; side++) {
        ray_release(col[side]); ray_sym_domain_release(dom[side]);
    }
    ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* ---- Zero divisor over null-free inputs ----------------------------------
 * A null-free program compiles every instruction with null_aware = 0; the
 * plain I64 DIV / IDIV / MOD kernels used to write 0 for a zero divisor
 * where the builtin and the fallback give 0Nl, and the output scan then
 * found no sentinel.  Pin the fused result against the fallback and
 * against the expected null rows, and require HAS_NULLS on the output.
 * Divisor columns of every integer width plus BOOL (the fallback's
 * zero-divisor pass covered I64 / I32 only) and a constant zero. */
static ray_t* make_zero_div_table(int8_t yt) {
    int64_t xv[] = {7, -7, 5, 9, -3, 1, 4, 8};
    int64_t yv[] = {3, 0, -2, 0, 5, 1, 0, 2};      /* zero at rows 1, 3, 6 */
    ray_t* xcol = ray_vec_from_raw(RAY_I64, xv, 8);
    ray_t* ycol;
    if (yt == RAY_I64) {
        ycol = ray_vec_from_raw(RAY_I64, yv, 8);
    } else if (yt == RAY_I32) {
        int32_t v[8]; for (int i = 0; i < 8; i++) v[i] = (int32_t)yv[i];
        ycol = ray_vec_from_raw(RAY_I32, v, 8);
    } else if (yt == RAY_I16) {
        int16_t v[8]; for (int i = 0; i < 8; i++) v[i] = (int16_t)yv[i];
        ycol = ray_vec_from_raw(RAY_I16, v, 8);
    } else {
        uint8_t v[8]; for (int i = 0; i < 8; i++) v[i] = yv[i] != 0;
        ycol = ray_vec_from_raw(RAY_BOOL, v, 8);
    }
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), xcol);
    tbl = ray_table_add_col(tbl, ray_sym_intern("y", 1), ycol);
    ray_release(xcol); ray_release(ycol);
    return tbl;
}

static ray_op_t* build_zd_idiv(ray_graph_t* g) { return ray_idiv(g, ray_scan(g, "x"), ray_scan(g, "y")); }
static ray_op_t* build_zd_mod(ray_graph_t* g)  { return ray_mod(g, ray_scan(g, "x"), ray_scan(g, "y")); }
static ray_op_t* build_zd_div(ray_graph_t* g)  { return ray_div(g, ray_scan(g, "x"), ray_scan(g, "y")); }
static ray_op_t* build_zd_idiv0(ray_graph_t* g) { return ray_idiv(g, ray_scan(g, "x"), ray_const_i64(g, 0)); }
static ray_op_t* build_zd_mod0(ray_graph_t* g)  { return ray_mod(g, ray_scan(g, "x"), ray_const_i64(g, 0)); }
/* the sentinel survives a downstream (null-aware) kernel */
static ray_op_t* build_zd_mod_add(ray_graph_t* g) {
    return ray_add(g, ray_mod(g, ray_scan(g, "x"), ray_scan(g, "y")), ray_const_i64(g, 1));
}

static test_result_t test_u8_mod_composition_fuses(void) {
    ray_heap_init(); (void)ray_sym_init();
    int64_t xv[] = {7, -7, 5, 9, -3, 1, 4, 8};
    uint8_t yv[] = {3, 0, 2, 0, 5, 1, 0, 2};
    ray_t* xcol = ray_vec_from_raw(RAY_I64, xv, 8);
    ray_t* ycol = ray_vec_from_raw(RAY_U8, yv, 8);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), xcol);
    tbl = ray_table_add_col(tbl, ray_sym_intern("y", 1), ycol);
    ray_release(xcol); ray_release(ycol);
    test_result_t r = diff_run(tbl, build_zd_mod_add, true);
    ray_release(tbl); ray_sym_destroy(); ray_heap_destroy();
    return r;
}

/* Fused result: nulls exactly at the rows in want[], HAS_NULLS set, and
 * equal to the forced fallback.  fused: the program must compile (an I64
 * divisor does; a narrower one may take the typed executor, whose
 * zero-divisor pass is then the one under test). */
static test_result_t zd_check(ray_t* tbl, expr_builder_t b, const bool want[8], bool fused) {
    test_result_t r = diff_run(tbl, b, fused);
    if (r.status != TEST_PASS) return r;
    ray_graph_t* g = ray_graph_new(tbl);
    ray_t* v = ray_execute(g, b(g));
    TEST_ASSERT(v && !RAY_IS_ERR(v) && v->len == 8, "fused result");
    TEST_ASSERT(v->attrs & RAY_ATTR_HAS_NULLS, "HAS_NULLS on a zero-divisor result");
    for (int64_t i = 0; i < 8; i++)
        TEST_ASSERT_FMT(ray_vec_is_null(v, i) == want[i], "null at row %lld: got %d want %d",
                        (long long)i, ray_vec_is_null(v, i), want[i]);
    ray_release(v); ray_graph_free(g);
    PASS();
}

static test_result_t test_zero_divisor_nullfree(void) {
    ray_heap_init(); (void)ray_sym_init();
    const bool zero_rows[8] = {false, true, false, true, false, false, true, false};
    const bool all_rows[8]  = {true, true, true, true, true, true, true, true};
    const int8_t yts[] = {RAY_I64, RAY_I32, RAY_I16, RAY_BOOL};
    test_result_t r = { TEST_PASS, NULL };
    for (size_t t = 0; t < sizeof yts / sizeof yts[0] && r.status == TEST_PASS; t++) {
        ray_t* tbl = make_zero_div_table(yts[t]);
        bool i64 = yts[t] == RAY_I64;
        r = zd_check(tbl, build_zd_idiv, zero_rows, false);   /* IDIV is not fused */
        if (r.status == TEST_PASS) r = zd_check(tbl, build_zd_mod, zero_rows, i64);
        if (r.status == TEST_PASS) r = zd_check(tbl, build_zd_div, zero_rows, i64);
        if (r.status == TEST_PASS) r = zd_check(tbl, build_zd_mod_add, zero_rows, i64);
        if (r.status == TEST_PASS && i64) {
            r = zd_check(tbl, build_zd_idiv0, all_rows, false);
            if (r.status == TEST_PASS) r = zd_check(tbl, build_zd_mod0, all_rows, true);
        }
        ray_release(tbl);
    }
    ray_sym_destroy(); ray_heap_destroy();
    return r;
}

/* A partial final morsel and a null produced only in the last task
 * exercise the tail bounds and the post-dispatch reduction. */
static test_result_t test_generated_i64_output(void) {
    ray_heap_init(); (void)ray_sym_init();
    const int n = RAY_PARALLEL_THRESHOLD + 3;
    for (int shape = 0; shape < 4; shape++) {
        ray_t* col = ray_vec_new(RAY_I64, n);
        col->len = n;
        int64_t* p = ray_data(col);
        for (int i = 0; i < n; i++) {
            bool hit = shape == 1 ? (i & 1) : shape == 2 || (shape == 3 && i == n - 1);
            p[i] = hit ? INT64_MAX : INT64_MAX - 1;
        }
        ray_t* tbl = ray_table_new(1);
        tbl = ray_table_add_col(tbl, ray_sym_intern("x", 1), col);
        ray_graph_t* g = ray_graph_new(tbl);
        /* Second ADD must propagate a generated null, but wrap the other
         * rows normally (MAX + 2 == MIN + 1, not null). */
        ray_op_t* a = ray_add(g, ray_scan(g, "x"), ray_const_i64(g, 1));
        ray_op_t* e = ray_add(g, a, ray_const_i64(g, 2));
        ray_expr_t ex;
        TEST_ASSERT(expr_compile(g, tbl, e, &ex, &(ray_t*){NULL}), "fused ADD chain");
        ray_t* out = expr_eval_full(&ex, n);
        TEST_ASSERT(out && !RAY_IS_ERR(out) && out->len == n, "fused output");
        TEST_ASSERT_EQ_I(!!(out->attrs & RAY_ATTR_HAS_NULLS), shape != 0);
        for (int i = 0; i < n; i++) {
            bool hit = p[i] == INT64_MAX;
            TEST_ASSERT_EQ_I(((int64_t*)ray_data(out))[i], hit ? NULL_I64 : INT64_MIN + 1);
        }
        ray_release(out); ray_graph_free(g); ray_release(tbl);
        ray_release(col);
    }
    ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

const test_entry_t expr_null_entries[] = {
    { "expr_null/generated_i64_output", test_generated_i64_output, NULL, NULL },
    { "expr_null/sym_ordered_sparse_no_intern", test_sym_ordered_sparse_no_intern, NULL, NULL },
    { "expr_null/sym_ordered_partitions", test_sym_ordered_partitions, NULL, NULL },
    { "expr_null/sym_ordered_domains_widths", test_sym_ordered_domains_widths, NULL, NULL },
    { "expr_null/sym_eq_ne_nulls_widths", test_sym_eq_ne_nulls_widths, NULL, NULL },
    { "expr_null/bail_counter",            test_expr_bail_counter_nulls,          NULL, NULL },
    { "expr_null/nullfree_i64_producer",     test_nullfree_i64_producer,        NULL, NULL },
    { "expr_null/diff_i64_add",            test_diff_i64_add_nullable_prelanding, NULL, NULL },
    { "expr_null/diff_f64_chain",          test_diff_f64_chain_nullable,          NULL, NULL },
    { "expr_null/diff_i64_promoted",       test_diff_i64_promoted_nullable,       NULL, NULL },
    { "expr_null/diff_f64_chain_parallel", test_diff_f64_chain_parallel,          NULL, NULL },
    { "expr_null/nullfree_promotion",      test_nullfree_promotion_invariance,    NULL, NULL },
    { "expr_null/diff_f64_arith_output",   test_diff_f64_arith_output,            NULL, NULL },
    /* Task 6: null-aware i64 comparisons, AND/OR, ISNULL */
    { "expr_null/diff_i64_gt_const",       test_diff_i64_gt_const,                NULL, NULL },
    { "expr_null/diff_i64_eq_const",       test_diff_i64_eq_const,                NULL, NULL },
    { "expr_null/diff_i64_ne_const",       test_diff_i64_ne_const,                NULL, NULL },
    { "expr_null/diff_i64_le_y",           test_diff_i64_le_y,                    NULL, NULL },
    { "expr_null/diff_i64_and",            test_diff_i64_and,                     NULL, NULL },
    { "expr_null/diff_i64_or",             test_diff_i64_or,                      NULL, NULL },
    { "expr_null/diff_isnull_x",           test_diff_isnull_x,                    NULL, NULL },
    { "expr_null/isnull_nonnullable",      test_isnull_nonnullable_fused,          NULL, NULL },
    /* LT/GE: additional null-aware comparison cells */
    { "expr_null/diff_i64_lt_const",       test_diff_i64_lt_const,                NULL, NULL },
    { "expr_null/diff_i64_ge_y",           test_diff_i64_ge_y,                    NULL, NULL },
    /* Raw nullable i64 AND/OR: exercises the null_aware I64 BOOL kernel directly */
    { "expr_null/diff_i64_and_raw",        test_diff_i64_and_raw,                 NULL, NULL },
    { "expr_null/diff_i64_or_raw",         test_diff_i64_or_raw,                  NULL, NULL },
    { "expr_null/diff_i32_and_raw",        test_diff_i32_and_raw,                 NULL, NULL },
    { "expr_null/diff_i32_or_raw",         test_diff_i32_or_raw,                  NULL, NULL },
    { "expr_null/diff_i16_and_raw",        test_diff_i16_and_raw,                 NULL, NULL },
    { "expr_null/diff_i16_or_raw",         test_diff_i16_or_raw,                  NULL, NULL },
    /* Task 7: null-aware i64 arithmetic */
    { "expr_null/diff_i64_sub",            test_diff_i64_sub,                     NULL, NULL },
    { "expr_null/diff_i64_mul",            test_diff_i64_mul,                     NULL, NULL },
    { "expr_null/diff_i64_div",            test_diff_i64_div,                     NULL, NULL },
    { "expr_null/diff_i64_mod",            test_diff_i64_mod,                     NULL, NULL },
    { "expr_null/zero_divisor_nullfree",   test_zero_divisor_nullfree,            NULL, NULL },
    { "expr_null/u8_mod_composition_fuses", test_u8_mod_composition_fuses,        NULL, NULL },
    { "expr_null/diff_i64_min2",           test_diff_i64_min2,                    NULL, NULL },
    { "expr_null/diff_i64_max2",           test_diff_i64_max2,                    NULL, NULL },
    { "expr_null/diff_i64_neg",            test_diff_i64_neg,                     NULL, NULL },
    { "expr_null/diff_i64_abs",            test_diff_i64_abs,                     NULL, NULL },
    { "expr_null/diff_i64_deep_chain",     test_diff_i64_deep_chain,              NULL, NULL },
    /* Task 7: null-aware f64 min2/max2 */
    { "expr_null/diff_f64_min2",           test_diff_f64_min2,                    NULL, NULL },
    { "expr_null/diff_f64_max2",           test_diff_f64_max2,                    NULL, NULL },
    /* Task 7 guard: non-parted len-1 scalar-broadcast column bails fused compile */
    { "expr_null/scalar_broadcast_bails",  test_scalar_broadcast_col_bails,       NULL, NULL },
    /* Task 8: null-aware narrow demotion casts */
    { "expr_null/diff_cast_i32",           test_diff_cast_i32,                    NULL, NULL },
    { "expr_null/diff_cast_i16",           test_diff_cast_i16,                    NULL, NULL },
    { "expr_null/diff_cast_f64_to_i32",    test_diff_cast_f64_to_i32,             NULL, NULL },
    { "expr_null/cast_f64_narrow_saturates", test_cast_f64_narrow_saturates,      NULL, NULL },
    /* Task 9: fused agg inputs — all-null group finalizes to NULL */
    { "expr_null/fused_agg_allnull_group", test_fused_agg_input_allnull_group,    NULL, NULL },
    /* Task 10: parted nullable columns through the fused path */
    { "expr_null/diff_parted_nullable",    test_diff_parted_nullable,             NULL, NULL },
    /* F64 AND/OR choke: nullable F64 operands must bail EXPR_BAIL_NULL_SHAPE */
    { "expr_null/diff_f64_andor_chokes",   test_diff_f64_andor_chokes,            NULL, NULL },
    /* Issue #533: null-bearing SYM comparisons fuse without the null scan */
    { "expr_null/diff_sym_nulls_cmp_const",   test_diff_sym_nulls_cmp_const,      NULL, NULL },
    { "expr_null/diff_sym_nulls_cmp_col",     test_diff_sym_nulls_cmp_col,        NULL, NULL },
    { "expr_null/sym_nulls_value_consumer_bails", test_sym_nulls_value_consumer_bails, NULL, NULL },
    { "expr_null/diff_sym_nulls_parted",      test_diff_sym_nulls_parted,         NULL, NULL },
    /* chunk-zone all-fail arms must not drop null rows for NE/LT/LE */
    { "expr_null/zone_skip_keeps_nulls_expr",       test_zone_skip_keeps_nulls_expr,       NULL, NULL },
    { "expr_null/zone_skip_keeps_nulls_fused_pred", test_zone_skip_keeps_nulls_fused_pred, NULL, NULL },
    { NULL, NULL, NULL, NULL },
};
