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
 * test_compile.c — unit tests for src/lang/compile.c
 *
 * Strategy: exercises compiler paths by calling user-defined lambdas via
 * ray_eval_str().  The compiler is invoked lazily on first call.
 * Tests target zero-hit regions identified from llvm-cov output.
 */

#include "test.h"
#include <rayforce.h>
#include "lang/eval.h"
#include "lang/env.h"
#include "lang/parse.h"
#include "core/runtime.h"   /* __VM, ray_vm_init: a VM for the small-stack thread */
#include "ops/graph.h"
#include "core/pool.h"      /* ray_pool_init / ray_pool_destroy: the worker count */
#include "core/platform.h"  /* ray_sleep_ms, ray_parallel_flag */
#include "mem/cow.h"         /* ray_rc_sync: the two-thread rebind test */
#include "mem/heap.h"        /* the allocation test seam: the spill record test */
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>         /* sysconf: macOS takes whole stack pages only */
#endif

/* __RUNTIME is internal test plumbing; runtime API declarations come from
 * <rayforce.h>. */
extern ray_runtime_t *__RUNTIME;

/* ---- Setup / Teardown ---- */

static void compile_setup(void) {
    ray_runtime_create(0, NULL);
}

static void compile_teardown(void) {
    ray_runtime_destroy(__RUNTIME);
}

/* ─── Helper macros ─── */

/* Evaluate expr string; assert no error; release result; PASS. */
#define EVAL_OK(expr) do { \
    ray_t *_r = ray_eval_str(expr); \
    if (!_r || RAY_IS_ERR(_r)) { \
        if (_r) ray_error_free(_r); \
        FAILF("eval error on: %s", expr); \
    } \
    ray_release(_r); \
} while (0)

/* Evaluate and assert integer result. */
#define EVAL_I64(expr, expected) do { \
    ray_t *_r = ray_eval_str(expr); \
    if (!_r || RAY_IS_ERR(_r)) { \
        if (_r) ray_error_free(_r); \
        FAILF("eval error on: %s", expr); \
    } \
    if (_r->type != -RAY_I64 || _r->i64 != (int64_t)(expected)) { \
        ray_release(_r); \
        FAILF("expected %lld from: %s", (long long)(expected), expr); \
    } \
    ray_release(_r); \
} while (0)

/* Evaluate; assert IS an error. */
#define EVAL_ERR(expr) do { \
    ray_t *_r = ray_eval_str(expr); \
    if (_r && !RAY_IS_ERR(_r)) { \
        ray_release(_r); \
        FAILF("expected error from: %s", expr); \
    } \
    if (_r) ray_error_free(_r); \
} while (0)

/* ════════════════════════════════════════════════════════════════════
 * 1. (set name val) inside a compiled lambda body
 *    The compiler evaluates the value in the current frame, forces lazy
 *    results, and stores the concrete value in the global environment.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_set_inside_fn(void) {
    /* Define a fn that calls (set ...) inside its body. */
    EVAL_I64(
        "(do "
          "(set f (fn [] (set compile_set_g 42) compile_set_g)) "
          "(f))",
        42);
    PASS();
}

/* A global written by compiled `set` must hold the concrete result, not the
 * single-use lazy handle returned by first/distinct/etc. */
static test_result_t test_compile_set_forces_lazy_value(void) {
    EVAL_I64(
        "(do "
          "(set xs [5 1 4 2]) "
          "(set f (fn [] (do (set lazy_set_g (first xs)) 0))) "
          "(f) "
          "(+ lazy_set_g lazy_set_g))",
        10);
    PASS();
}

static test_result_t test_compile_set_forces_lazy_chain(void) {
    EVAL_I64(
        "(do "
          "(set xs [\"aaa\" \"bbb\" \"aaa\"]) "
          "(set f (fn [] (do (set lazy_set_all (distinct xs)) 0))) "
          "(f) "
          "(+ (+ 0 (count lazy_set_all)) (count lazy_set_all)))",
        4);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 2. (if cond then) WITHOUT else branch (lines 268-277)
 *    Compiler emits a zero literal for the false branch.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_if_no_else_true(void) {
    /* When condition is true, result is the then-expr. */
    EVAL_I64(
        "(do (set f (fn [x] (if (> x 0) 99))) (f 5))",
        99);
    PASS();
}

static test_result_t test_compile_if_no_else_false(void) {
    /* When condition is false, result is the implicit 0. */
    EVAL_I64(
        "(do (set f (fn [x] (if (> x 0) 99))) (f -1))",
        0);
    PASS();
}

/* A compiled condition must test the value produced by a lazy aggregate. */
static test_result_t test_compile_if_forces_lazy_condition(void) {
    EVAL_I64(
        "(do (set xs [0 1 4 2]) (set f (fn [] (if (first xs) 1 0))) (f))",
        0);
    PASS();
}

/* A lazy handle with two owners stays readable for each (#1860): one
 * owner's materialization, or an extension of it, settles the handle to its
 * value, which the other owner reads again.  It used to be spent for the
 * other owner ("lazy handle already materialized"). */
static test_result_t test_compile_shared_lazy_reads_again(void) {
    ray_t* vec = ray_eval_str("[1 2 1]");
    TEST_ASSERT_NOT_NULL(vec);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vec));
    ray_t* lazy = ray_distinct_fn(vec);
    TEST_ASSERT_NOT_NULL(lazy);
    TEST_ASSERT_FALSE(RAY_IS_ERR(lazy));
    TEST_ASSERT_TRUE(ray_is_lazy(lazy));
    ray_retain(lazy);                              /* two owners */
    ray_t* concrete = ray_lazy_materialize(lazy);  /* the first owner's read */
    TEST_ASSERT_NOT_NULL(concrete);
    TEST_ASSERT_FALSE(RAY_IS_ERR(concrete));
    TEST_ASSERT_EQ_I(concrete->len, 2);

    ray_retain(lazy);                              /* two owners again */
    ray_t* cnt = ray_lazy_append(lazy, OP_COUNT);  /* shared: a fresh handle */
    TEST_ASSERT_NOT_NULL(cnt);
    TEST_ASSERT_FALSE(RAY_IS_ERR(cnt));
    TEST_ASSERT_TRUE(cnt != lazy && ray_is_lazy(cnt));
    ray_release(lazy);                             /* the caller's argument */
    ray_t* n = ray_lazy_materialize(cnt);
    TEST_ASSERT_TRUE(n && !RAY_IS_ERR(n) && n->type == -RAY_I64 && n->i64 == 2);
    ray_release(n);

    ray_t* again = ray_lazy_materialize(lazy);     /* the last owner reads the value */
    TEST_ASSERT_NOT_NULL(again);
    TEST_ASSERT_FALSE(RAY_IS_ERR(again));
    TEST_ASSERT_EQ_I(again->len, 2);
    TEST_ASSERT_EQ_I(((const int64_t*)ray_data(again))[0], ((const int64_t*)ray_data(concrete))[0]);
    TEST_ASSERT_EQ_I(((const int64_t*)ray_data(again))[1], ((const int64_t*)ray_data(concrete))[1]);

    ray_release(again);
    ray_release(concrete);
    ray_release(vec);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 3. (do ...) inside a compiled lambda body (lines 282-288)
 *    Compiler emits OP_POP between each expression.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_do_inside_fn(void) {
    /* fn body with explicit (do ...) triggers the do-special-form path. */
    EVAL_I64(
        "(do (set f (fn [x] (do (let y (* x 3)) (+ y 1)))) (f 4))",
        13);
    PASS();
}

static test_result_t test_compile_do_multi_exprs(void) {
    /* Three expressions in do — exercises the i > 1 OP_POP branch. */
    EVAL_I64(
        "(do (set f (fn [x] (do (* x 1) (* x 2) (+ x 10)))) (f 5))",
        15);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 4. (fn ...) nested lambda inside a compiled body (lines 292-297)
 *    The compiler emits OP_CALLD for inline fn forms.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_nested_fn(void) {
    /* An inner (fn ...) expression appearing inside a compiled lambda body.
     * The compiler emits OP_CALLD for the nested fn form.
     * The inner fn only uses its own parameter, avoiding closure over locals. */
    EVAL_I64(
        "(do "
          "(set outer (fn [x] "
            "(let adder (fn [y] (* y 3))) "
            "(+ x (adder 2)))) "
          "(outer 1))",
        7);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 5. (try body handler) inside a compiled lambda body (lines 300-321)
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_try_inside_fn_ok(void) {
    /* try body succeeds — handler not called. */
    EVAL_I64(
        "(do (set f (fn [x] (try (* x 2) (fn [e] -1)))) (f 5))",
        10);
    PASS();
}

static test_result_t test_compile_try_inside_fn_err(void) {
    /* try body raises — handler is called with the error object.
     * Handler returns a constant so no closure over locals needed. */
    EVAL_I64(
        "(do (set f (fn [x] (try (raise \"oops\") (fn [e] 99)))) (f 42))",
        99);
    PASS();
}

static test_result_t test_compile_try_div_zero(void) {
    /* Errors are caught inside compiled lambdas. */
    EVAL_I64(
        "(do (set f (fn [x] (try (raise \"oops\") (fn [e] 0)))) (f 0))",
        0);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 6. (self ...) recursive self-call (lines 325-334)
 *    'self' inside a lambda body triggers OP_CALLS.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_self_recursive(void) {
    /* Factorial using self — exercises OP_CALLS emission. */
    EVAL_I64(
        "(do "
          "(set fact (fn [n] (if (<= n 1) 1 (* n (self (- n 1)))))) "
          "(fact 5))",
        120);
    PASS();
}

static test_result_t test_compile_self_tail_recursive(void) {
    /* Tail-recursive countdown using self. */
    EVAL_I64(
        "(do "
          "(set countdown (fn [n acc] (if (== n 0) acc (self (- n 1) (+ acc 1))))) "
          "(countdown 10 0))",
        10);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 7. Unrecognized special form inside compiled body (lines 342-348)
 *    'and'/'or' are RAY_FN_SPECIAL_FORM but not handled specially.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_and_special_form(void) {
    /* 'and' is a RAY_FN_SPECIAL_FORM that compile_list dispatches as OP_CALLD.
     * The whole (and ...) AST is pushed and evaluated dynamically.
     * We use constant sub-expressions to avoid closure-over-local issues. */
    ray_t *r = ray_eval_str(
        "(do (set f (fn [] (and true true))) (f))");
    if (!r || RAY_IS_ERR(r)) {
        if (r) ray_error_free(r);
        FAILF("eval error in and_special_form");
    }
    ray_release(r);
    PASS();
}

static test_result_t test_compile_or_special_form(void) {
    /* 'or' is also RAY_FN_SPECIAL_FORM. */
    ray_t *r = ray_eval_str(
        "(do (set f (fn [] (or false true))) (f))");
    if (!r || RAY_IS_ERR(r)) {
        if (r) ray_error_free(r);
        FAILF("eval error in or_special_form");
    }
    ray_release(r);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 8. Non-list non-atom: vector/table literal inside lambda (lines 422-426)
 *    A RAY_I64 vector appearing as a subexpression.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_vector_literal(void) {
    /* A vector literal [1 2 3] in the body — ast->type == RAY_I64 (not list, not atom). */
    EVAL_OK(
        "(do (set f (fn [x] (+ [1 2 3] x))) (f 10))");
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * F64 / integer null-slot regression tests.
 *
 * Each consumer of a HAS_NULLS vector MUST see the width-correct
 * sentinel (NULL_F64 = NaN, NULL_I{16,32,64} = INT_MIN) in the raw
 * payload — kernels read the slot directly.  These tests assert the
 * payload value at the null index, not just HAS_NULLS.
 * ════════════════════════════════════════════════════════════════════ */

static test_result_t test_compile_f64_mixed_literal_null_slot_is_nan(void) {
    /* Mixed numeric literal [1.0 0N 3.0] promotes to F64 in parse.c.
     * The integer null 0N (typed I64 null with i64=0) must not write
     * 0.0 into the f64 slot — it must land as NULL_F64 (NaN). */
    ray_t* r = ray_eval_str("[1.0 0N 3.0]");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on mixed F64 literal"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_F64, "expected F64 vector");
    TEST_ASSERT(r->len == 3, "expected len 3");
    double* d = (double*)ray_data(r);
    TEST_ASSERT(d[0] == 1.0, "slot 0 should be 1.0");
    TEST_ASSERT(d[1] != d[1], "slot 1 (null) must be NaN");
    TEST_ASSERT(d[2] == 3.0, "slot 2 should be 3.0");
    ray_release(r);
    PASS();
}

static test_result_t test_compile_f64_cast_i64_null_slot_is_nan(void) {
    /* (as 'F64 [1 0N 3]) — cast an I64 vector with a null slot to F64.
     * The cast loop writes (double)src[i] regardless of null status, so
     * the post-cast pass must overwrite the null slot with NULL_F64. */
    ray_t* r = ray_eval_str("(as 'F64 [1 0N 3])");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on cast"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_F64, "expected F64 vector");
    TEST_ASSERT(r->len == 3, "expected len 3");
    double* d = (double*)ray_data(r);
    TEST_ASSERT(d[0] == 1.0, "slot 0 should be 1.0");
    TEST_ASSERT(d[1] != d[1], "slot 1 (null) must be NaN");
    TEST_ASSERT(d[2] == 3.0, "slot 2 should be 3.0");
    ray_release(r);
    PASS();
}

static test_result_t test_compile_i32_cast_i64_null_slot_is_sentinel(void) {
    /* (as 'I32 [1 0N 3]) — narrowing I64→I32 cast over a vector with a
     * null slot must leave NULL_I32 (INT32_MIN) in the payload, not the
     * cast result (int32_t)NULL_I64 = 0. */
    ray_t* r = ray_eval_str("(as 'I32 [1 0N 3])");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on cast"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_I32, "expected I32 vector");
    TEST_ASSERT(r->len == 3, "expected len 3");
    int32_t* d = (int32_t*)ray_data(r);
    TEST_ASSERT_EQ_I(d[0], 1);
    TEST_ASSERT_EQ_I(d[1], NULL_I32);
    TEST_ASSERT_EQ_I(d[2], 3);
    TEST_ASSERT_TRUE(ray_vec_is_null(r, 1));
    ray_release(r);
    PASS();
}

static test_result_t test_compile_i16_cast_i32_null_slot_is_sentinel(void) {
    /* Chained narrowing I64→I32→I16 cast over a vector with a null slot
     * must leave NULL_I16 (INT16_MIN) in the I16 payload, NOT
     * (int16_t)NULL_I32 = 0.  The destination-width sentinel must be
     * written post-cast directly — propagating through the cast macro
     * truncates the sentinel. */
    ray_t* r = ray_eval_str("(as 'I16 (as 'I32 [1 0N 3]))");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on cast"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_I16, "expected I16 vector");
    TEST_ASSERT(r->len == 3, "expected len 3");
    int16_t* d = (int16_t*)ray_data(r);
    TEST_ASSERT_EQ_I(d[0], 1);
    TEST_ASSERT_EQ_I(d[1], NULL_I16);
    TEST_ASSERT_EQ_I(d[2], 3);
    TEST_ASSERT_TRUE(ray_vec_is_null(r, 1));
    ray_release(r);
    PASS();
}

static test_result_t test_compile_i64_cast_i32_null_slot_is_sentinel(void) {
    /* Widening I32→I64 cast must still fill NULL_I64 in the null payload
     * slot — the cast macro would write (int64_t)NULL_I32 = -2147483648,
     * which collides with a legitimate I64 value. */
    ray_t* r = ray_eval_str("(as 'I64 (as 'I32 [1 0N 3]))");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on cast"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_I64, "expected I64 vector");
    TEST_ASSERT(r->len == 3, "expected len 3");
    int64_t* d = (int64_t*)ray_data(r);
    TEST_ASSERT_EQ_I(d[0], 1);
    TEST_ASSERT_EQ_I(d[1], NULL_I64);
    TEST_ASSERT_EQ_I(d[2], 3);
    TEST_ASSERT_TRUE(ray_vec_is_null(r, 1));
    ray_release(r);
    PASS();
}

static test_result_t test_compile_i64_scalar_null_propagation_slot_is_sentinel(void) {
    /* A binary op with a scalar-null I64 operand should fill the I64
     * result payload with NULL_I64, not leave it as the kernel's output.
     * `(+ 0Nl [1 2 3])` — scalar-null left operand triggers set_all_null
     * with an I64 result vector. */
    ray_t* r = ray_eval_str("(+ 0Nl [1 2 3])");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on scalar-null add"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_I64, "expected I64 vector");
    TEST_ASSERT(r->len == 3, "expected len 3");
    int64_t* d = (int64_t*)ray_data(r);
    TEST_ASSERT_EQ_I(d[0], NULL_I64);
    TEST_ASSERT_EQ_I(d[1], NULL_I64);
    TEST_ASSERT_EQ_I(d[2], NULL_I64);
    TEST_ASSERT_TRUE(ray_vec_is_null(r, 0));
    TEST_ASSERT_TRUE(ray_vec_is_null(r, 1));
    TEST_ASSERT_TRUE(ray_vec_is_null(r, 2));
    ray_release(r);
    PASS();
}

static test_result_t test_compile_update_promo_f64_to_i64_null_slot_is_sentinel(void) {
    /* An F64 expression into an I64 column is a type error (#1458: the
     * column keeps its type, only lossless widenings are stored).  An I32
     * expression with nulls widens into it and must fill NULL_I64 in the
     * destination payload, not a converted sentinel. */
    ray_t* e = ray_eval_str(
        "(do (set t (table [a b] (list [10 20 30] [1 2 3]))) "
          "(update {a: [1.5 0Nf 3.5] where: (> b 0) from: t}))");
    TEST_ASSERT_TRUE(e && RAY_IS_ERR(e));
    ray_error_free(e);
    ray_t* r = ray_eval_str(
        "(do "
          "(set t (table [a b] (list [10 20 30] [1 2 3]))) "
          "(set u (update {a: (as 'I32 [1 0Nl 3]) where: (> b 0) from: t})) "
          "(at u 'a))");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on update promo i32->i64"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_I64, "expected I64 vector");
    TEST_ASSERT(r->len == 3, "expected len 3");
    int64_t* d = (int64_t*)ray_data(r);
    TEST_ASSERT_EQ_I(d[1], NULL_I64);   /* not (int64_t)NaN */
    TEST_ASSERT_TRUE(ray_vec_is_null(r, 1));
    ray_release(r);
    PASS();
}

static test_result_t test_compile_update_promo_i64_to_f64_null_slot_is_sentinel(void) {
    /* UPDATE-WHERE that promotes an I64 expression with nulls into an
     * F64 column must fill NULL_F64 in the destination payload, not
     * (double)NULL_I64 (a large finite value). */
    ray_t* r = ray_eval_str(
        "(do "
          "(set t (table [a b] (list [1.0 2.0 3.0] [1 2 3]))) "
          "(set u (update {a: [10 0Nl 30] where: (> b 0) from: t})) "
          "(at u 'a))");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on update promo i64->f64"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_F64, "expected F64 vector");
    TEST_ASSERT(r->len == 3, "expected len 3");
    double* d = (double*)ray_data(r);
    TEST_ASSERT(d[1] != d[1], "slot 1 (null) must be NaN");
    TEST_ASSERT_TRUE(ray_vec_is_null(r, 1));
    ray_release(r);
    PASS();
}

static test_result_t test_compile_update_atom_broadcast_i64_null_slot_is_sentinel(void) {
    /* UPDATE that broadcasts an I64 typed-null atom into an I64 column
     * should fill NULL_I64 into the destination payload, not 0. */
    ray_t* r = ray_eval_str(
        "(do (set t (table [a] (list [10 20 30])))"
        "    (set u (update {a: 0Nl from: t}))"
        "    (at u 'a))");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on update atom broadcast i64"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_I64, "expected I64 vector");
    TEST_ASSERT(r->len == 3, "expected len 3");
    int64_t* d = (int64_t*)ray_data(r);
    TEST_ASSERT_EQ_I(d[0], NULL_I64);
    TEST_ASSERT_EQ_I(d[1], NULL_I64);
    TEST_ASSERT_EQ_I(d[2], NULL_I64);
    TEST_ASSERT_TRUE(ray_vec_is_null(r, 0));
    ray_release(r);
    PASS();
}

static test_result_t test_compile_update_atom_broadcast_where_i64_null_slot_is_sentinel(void) {
    /* UPDATE-WHERE that broadcasts an I64 typed-null atom into an I64
     * column should fill NULL_I64 into masked slots only. */
    ray_t* r = ray_eval_str(
        "(do (set t (table [a b] (list [10 20 30] [1 2 3])))"
        "    (set u (update {a: 0Nl where: (> b 1) from: t}))"
        "    (at u 'a))");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on update-where atom broadcast i64"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_I64, "expected I64 vector");
    TEST_ASSERT(r->len == 3, "expected len 3");
    int64_t* d = (int64_t*)ray_data(r);
    TEST_ASSERT_EQ_I(d[0], 10);          /* unmasked — unchanged */
    TEST_ASSERT_EQ_I(d[1], NULL_I64);    /* masked + null broadcast */
    TEST_ASSERT_EQ_I(d[2], NULL_I64);
    TEST_ASSERT_TRUE(ray_vec_is_null(r, 1));
    TEST_ASSERT_TRUE(ray_vec_is_null(r, 2));
    ray_release(r);
    PASS();
}

static test_result_t test_compile_group_by_i64_null_key_slot_is_sentinel(void) {
    /* Group-by on a nullable I64 column with a null row must write
     * NULL_I64 into the result column's null slot, not 0. */
    ray_t* r = ray_eval_str(
        "(do (set t (table [k v] (list [1 0Nl 2 0Nl 3] [10 20 30 40 50])))"
        "    (set r (select {c: (count v) from: t by: k}))"
        "    (at r 'k))");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on group-by i64 null key"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_I64, "expected I64 vector");
    int64_t n = r->len;
    bool found_null_slot = false;
    int64_t* d = (int64_t*)ray_data(r);
    for (int64_t i = 0; i < n; i++) {
        if (ray_vec_is_null(r, i)) {
            TEST_ASSERT_EQ_I(d[i], NULL_I64);   /* slot also holds sentinel */
            found_null_slot = true;
        }
    }
    TEST_ASSERT_TRUE(found_null_slot);
    ray_release(r);
    PASS();
}

static test_result_t test_compile_pivot_i64_null_key_slot_is_sentinel(void) {
    /* Pivot on a nullable I64 key column with null rows must fill
     * NULL_I64 into the result index-column's null slot, not 0. */
    ray_t* r = ray_eval_str(
        "(do (set t (table [k v c] (list [1 0Nl 2 0Nl 3] [10 20 30 40 50] ['a 'b 'a 'b 'c])))"
        "    (set p (pivot t 'k 'c 'v sum))"
        "    (at p 'k))");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on pivot i64 null key"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_I64, "expected I64 vector");
    int64_t n = r->len;
    bool found_null_slot = false;
    int64_t* d = (int64_t*)ray_data(r);
    for (int64_t i = 0; i < n; i++) {
        if (ray_vec_is_null(r, i)) {
            TEST_ASSERT_EQ_I(d[i], NULL_I64);   /* slot also holds sentinel */
            found_null_slot = true;
        }
    }
    TEST_ASSERT_TRUE(found_null_slot);
    ray_release(r);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * Producer-side null-slot regressions: temporal extract, strlen,
 * mark_i64_overflow_as_null, and median_per_group must each write the
 * width-correct sentinel (NULL_I64 / NULL_F64) into the payload at null
 * positions — leaving 0 / 0.0 there would let sentinel-aware readers
 * mistake the null for a legitimate value.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_temporal_extract_null_slot_is_sentinel(void) {
    /* Extract (yyyy ...) over a nullable TIMESTAMP column must fill
     * NULL_I64 in the result I64 payload, not 0. */
    ray_t* r = ray_eval_str(
        "(do (set __t13 (as 'TIMESTAMP (list 1000000000 0Np 2000000000)))"
        "    (yyyy __t13))");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on temporal extract null"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_I64, "expected I64 vector");
    TEST_ASSERT(r->len == 3, "expected len 3");
    int64_t* d = (int64_t*)ray_data(r);
    TEST_ASSERT_EQ_I(d[1], NULL_I64);
    TEST_ASSERT_TRUE(ray_vec_is_null(r, 1));
    TEST_ASSERT_FALSE(ray_vec_is_null(r, 0));
    TEST_ASSERT_FALSE(ray_vec_is_null(r, 2));
    ray_release(r);
    PASS();
}

static test_result_t test_compile_strlen_null_slot_is_sentinel(void) {
    /* strlen over a nullable STR vector must fill NULL_I64 in the I64
     * payload, not 0.  Mixed string-vec literal `[\"hello\" 0N \"x\"]`
     * parses as a LIST; cast to STR to get a proper typed nullable STR
     * vector. */
    ray_t* r = ray_eval_str("(strlen (as 'STR (concat \"hello\" (concat 0N \"x\"))))");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on strlen null"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_I64, "expected I64 vector");
    TEST_ASSERT(r->len == 3, "expected len 3");
    int64_t* d = (int64_t*)ray_data(r);
    TEST_ASSERT_EQ_I(d[0], 5);
    TEST_ASSERT_EQ_I(d[1], NULL_I64); /* canonical empty STR is null */
    TEST_ASSERT_EQ_I(d[2], 1);
    TEST_ASSERT_TRUE(ray_vec_is_null(r, 1));
    ray_release(r);
    PASS();
}

static test_result_t test_compile_overflow_neg_int64_min_slot_is_null_i64(void) {
    /* Negating INT64_MIN over an i64 column produces INT64_MIN (by
     * convention this surfaces as typed null).  Since INT64_MIN IS
     * NULL_I64, mark_i64_overflow_as_null must leave the sentinel in
     * place, not overwrite with 0. */
    ray_t* r = ray_eval_str(
        "(do (set Vneg (concat -9223372036854775808 (concat -5 (concat 5 0))))"
        "    (set Tneg (table [v] (list Vneg)))"
        "    (at (select {x: (neg v) from: Tneg}) 'x))");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on neg-overflow"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_I64, "expected I64 vector");
    TEST_ASSERT(r->len == 4, "expected len 4");
    int64_t* d = (int64_t*)ray_data(r);
    TEST_ASSERT_EQ_I(d[0], NULL_I64);    /* overflow row holds sentinel */
    TEST_ASSERT_TRUE(ray_vec_is_null(r, 0));
    ray_release(r);
    PASS();
}

static test_result_t test_compile_median_per_group_all_null_slot_is_nan(void) {
    /* Median over a per-group all-null F64 input must fill NULL_F64 in
     * the result slot, not leave it as 0.0. */
    ray_t* r = ray_eval_str(
        "(do (set __tm13 (table [k v] (list [1 1 2 2] [0Nf 0Nf 1.0 2.0])))"
        "    (set __rm13 (select {m: (med v) by: k from: __tm13}))"
        "    (at __rm13 'm))");
    TEST_ASSERT_NOT_NULL(r);
    if (RAY_IS_ERR(r)) { ray_error_free(r); FAIL("eval error on median per-group"); }
    TEST_ASSERT(ray_is_vec(r), "expected vector");
    TEST_ASSERT(r->type == RAY_F64, "expected F64 vector");
    TEST_ASSERT(r->len == 2, "expected len 2 (two groups)");
    double* d = (double*)ray_data(r);
    /* Group k=1 is all-null → slot must be NaN with bitmap bit set. */
    TEST_ASSERT(d[0] != d[0], "all-null group slot must be NaN");
    TEST_ASSERT_TRUE(ray_vec_is_null(r, 0));
    /* Group k=2 has 1.0 and 2.0 → median 1.5. */
    TEST_ASSERT(d[1] == 1.5, "k=2 group median should be 1.5");
    TEST_ASSERT_FALSE(ray_vec_is_null(r, 1));
    ray_release(r);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 9. let with invalid (non-symbol) name — compile error path (line 244)
 *    Triggers c->error = true in the let handler.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_let_reserved_name(void) {
    /* Trying to let-bind a reserved name (.sys.*) should trigger
     * c->error in the compiler, which falls back to the tree-walker.
     * The tree-walker raises a 'reserve' error. */
    EVAL_ERR(
        "(do (set f (fn [x] (let .sys.gc x) x)) (f 1))");
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 10. RAY_UNARY called with wrong argc (line 371 break + line 388-390)
 *     compile_list falls through to OP_CALLF after break.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_unary_wrong_arity(void) {
    /* Calling a known unary fn (neg) with 2 args causes the compiler
     * to emit OP_CALLF instead of OP_CALL1. Runtime will error. */
    EVAL_ERR(
        "(do (set f (fn [x y] (neg x y))) (f 1 2))");
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 11. RAY_BINARY called with wrong argc (line 374 break + line 388-390)
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_binary_wrong_arity(void) {
    /* Calling a known binary fn (+) with 3 args — falls through to OP_CALLF. */
    EVAL_ERR(
        "(do (set f (fn [a b c] (+ a b c))) (f 1 2 3))");
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 12. Lambda call path through OP_CALLF (lines 379-382 and 388-390)
 *     A user-defined lambda called from within another compiled lambda.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_lambda_call(void) {
    /* f calls g — g is a compiled lambda, so its call site in f's body
     * goes through case RAY_LAMBDA: which emits OP_CALLF. */
    EVAL_I64(
        "(do "
          "(set g (fn [x] (* x x))) "
          "(set f (fn [n] (g n))) "
          "(f 7))",
        49);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 13. Large constant pool (> 16 constants) — pool grow path (lines 142-154)
 *     Forces add_constant to reallocate the pool beyond initial cap=16.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_large_const_pool(void) {
    /* Body with many distinct constant integers to overflow the initial
     * const-pool cap of 16 and trigger the grow path (lines 142-154).
     * We use a do block with 20 unique integer constants being summed. */
    EVAL_I64(
        "(do (set f (fn [] (do "
          "(+ 1 2) (+ 3 4) (+ 5 6) (+ 7 8) (+ 9 10) "
          "(+ 11 12) (+ 13 14) (+ 15 16) (+ 17 18) (+ 19 20)"
          "))) "
          "(f))",
        39);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 13b. A constant is addressed with at most two bytes (OP_LOADCONST_W, and
 *      the operand of OP_PATHGET).  A pool past 0xFFFF constants would read
 *      constant 70000 as constant 4464, so add_constant refuses the index
 *      and the function stays on the tree walker, which is right.
 *      The bodies are lists of atoms, built here and handed to ray_fn.
 * ════════════════════════════════════════════════════════════════════ */

/* A function of `params` and the body `body[0..nbody)` (borrowed), bound to
 * the global `name`, returning the lambda for LAMBDA_IS_COMPILED once it
 * has been called. */
static ray_t* pool_fn(const char* name, const char* params, ray_t** body, int64_t nbody) {
    ray_t** args = (ray_t**)malloc((size_t)(nbody + 1) * sizeof *args);
    if (!args) return NULL;
    args[0] = ray_eval_str(params);
    for (int64_t i = 0; i < nbody; i++) args[1 + i] = body[i];
    ray_t* fn = ray_fn(args, nbody + 1);
    ray_release(args[0]);
    free(args);
    if (!fn || RAY_IS_ERR(fn)) return fn;
    ray_env_set(ray_sym_intern(name, strlen(name)), fn);
    return fn;
}

/* `n` distinct integer literals from `lo` appended to body[*at]. */
static void pool_lits(ray_t** body, int64_t* at, int64_t lo, int64_t n) {
    for (int64_t i = 0; i < n; i++) body[(*at)++] = ray_i64(lo + i);
}

/* (fn [] <nlit distinct literals> 123456789): nlit + 1 constants. */
static test_result_t pool_loadconst_w(int64_t nlit, bool compiled) {
    ray_t** body = (ray_t**)malloc((size_t)(nlit + 1) * sizeof *body);
    TEST_ASSERT_NOT_NULL(body);
    int64_t at = 0;
    pool_lits(body, &at, 3000000, nlit);
    body[at++] = ray_i64(123456789);
    ray_t* fn = pool_fn("pool_lw", "[]", body, at);
    free(body);
    TEST_ASSERT_FALSE(RAY_IS_ERR(fn));
    EVAL_I64("(pool_lw)", 123456789);
    TEST_ASSERT((LAMBDA_IS_COMPILED(fn) != 0) == compiled,
                compiled ? "a pool within 0x10000 constants compiles"
                         : "a pool past 0xFFFF constants stays on the tree walker");
    PASS();
}

/* (fn [d] <na literals> d.a <nb literals> d.v): na + nb + 2 constants, d.v
 * the last, so its index is na + nb + 1. */
static test_result_t pool_pathget(int64_t na, int64_t nb, bool compiled) {
    ray_t** body = (ray_t**)malloc((size_t)(na + nb + 2) * sizeof *body);
    TEST_ASSERT_NOT_NULL(body);
    int64_t at = 0;
    pool_lits(body, &at, 3000000, na);
    body[at++] = ray_sym(ray_sym_intern("d.a", 3));
    pool_lits(body, &at, 4000000, nb);
    body[at++] = ray_sym(ray_sym_intern("d.v", 3));
    ray_t* fn = pool_fn("pool_pg", "[d]", body, at);
    free(body);
    TEST_ASSERT_FALSE(RAY_IS_ERR(fn));
    EVAL_I64("(pool_pg (dict [a v] (list 7 42)))", 42);
    TEST_ASSERT((LAMBDA_IS_COMPILED(fn) != 0) == compiled,
                compiled ? "a pool within 0x10000 constants compiles"
                         : "a pool past 0xFFFF constants stays on the tree walker");
    PASS();
}

/* 0x10000 constants fit in the indexes 0..0xFFFF; one more does not. */
static test_result_t test_compile_pool_loadconst_w_at_limit(void) { return pool_loadconst_w(0xFFFF, true); }
static test_result_t test_compile_pool_loadconst_w_over(void)     { return pool_loadconst_w(0x10000, false); }
static test_result_t test_compile_pool_pathget_at_limit(void)     { return pool_pathget(4464, 0x10000 - 4464 - 2, true); }
static test_result_t test_compile_pool_pathget_over(void)         { return pool_pathget(4464, 65535, false); }

/* Past 64 constants add_constant finds a shared one through an index. The
 * pool must hold exactly what the scan it replaces would: each distinct
 * integer, float, bool and symbol once, however often it is repeated. */
static test_result_t test_compile_pool_shares_constants(void) {
    enum { N = 300 };
    ray_t* body[4 * N + 4];
    int64_t at = 0;
    for (int round = 0; round < 3; round++)          /* every value 3 times */
        for (int i = 0; i < N; i++) body[at++] = ray_i64(1000 + i);
    for (int i = 0; i < 100; i++) body[at++] = ray_f64(0.5 + i);
    for (int i = 0; i < 100; i++) body[at++] = ray_f64(0.5 + i);
    body[at++] = ray_bool(true);
    body[at++] = ray_bool(false);
    body[at++] = ray_bool(true);
    body[at++] = ray_i64(1000);                       /* last: the result */
    ray_t* fn = pool_fn("pool_sh", "[]", body, at);
    TEST_ASSERT_FALSE(RAY_IS_ERR(fn));
    EVAL_I64("(pool_sh)", 1000);
    TEST_ASSERT(LAMBDA_IS_COMPILED(fn), "compiled");
    TEST_ASSERT_EQ_I(LAMBDA_CONSTS(fn)->len, N + 100 + 2);   /* 300 ints, 100 floats, true, false */
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 14. Many symbols in body — forces OP_RESOLVE_W path (lines 409-413)
 *     Need > 256 distinct symbol entries in the const pool.
 *     We do this by having a big lambda with many unique variable refs.
 * ════════════════════════════════════════════════════════════════════ */

/* Helper: generate a big expression referencing many free-variable symbols
 * through a chain that forces 256+ entries in the constant pool.
 * We call a lambda that uses many different known builtins so each
 * builtin symbol is added to the constant pool once. */
static test_result_t test_compile_many_symbols(void) {
    /* Force OP_RESOLVE_W (lines 409-413) by building a const pool with
     * > 256 entries before a free-symbol resolution occurs.
     *
     * Strategy: a lambda body with 260 distinct integer constants (as
     * (do (+ 0 k0) (+ 0 k1) ...) where k0..k259 are all unique), then
     * references a global symbol (which would land at index >= 256).
     * We pre-define the global symbol externally. */

    /* First bind a global that the lambda can reference as a free var. */
    ray_t *pre = ray_eval_str("(set _sym_resolve_w_test 777)");
    if (!pre || RAY_IS_ERR(pre)) {
        if (pre) ray_error_free(pre);
        FAILF("pre-setup failed");
    }
    ray_release(pre);

    /* Build fn body: 260 distinct integer adds + a reference to the
     * global. The integers force the pool to grow past 256 entries.
     * The global sym resolves to a pool slot >= 256 => OP_RESOLVE_W. */
    char buf[65536];
    int pos = 0;
    pos += snprintf(buf + pos, sizeof(buf) - pos,
                    "(do (set bigfn2 (fn [] (do");

    /* 260 distinct integer literals: we add (+ 1000 k) for k=0..259 */
    for (int i = 0; i < 260 && pos < (int)sizeof(buf) - 300; i++) {
        pos += snprintf(buf + pos, sizeof(buf) - pos, " (+ 1000 %d)", i + 2);
    }
    /* Now reference the pre-defined global — this sym goes to pool at index > 256 */
    pos += snprintf(buf + pos, sizeof(buf) - pos,
                    " _sym_resolve_w_test))) (bigfn2))");

    ray_t *r = ray_eval_str(buf);
    if (!r || RAY_IS_ERR(r)) {
        if (r) ray_error_free(r);
        FAILF("eval error in test_compile_many_symbols");
    }
    int64_t val = r->i64;
    ray_release(r);
    TEST_ASSERT_EQ_I(val, 777);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 15. Code buffer grow path (lines 103-113)
 *     Emit > 256 bytes to force the buffer to double.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_code_buffer_grow(void) {
    /* Build a deeply nested expression to emit many opcodes.
     * Each arithmetic op emits at least 2 bytes; 150 nested ops = 300+ bytes. */
    char buf[32768];
    int pos = 0;
    pos += snprintf(buf + pos, sizeof(buf) - pos,
                    "(do (set f (fn [x] ");

    /* 130 nested additions: (+ (+ (+ ... x 1) 1) ... 1) */
    for (int i = 0; i < 130; i++) {
        pos += snprintf(buf + pos, sizeof(buf) - pos, "(+ ");
    }
    pos += snprintf(buf + pos, sizeof(buf) - pos, "x");
    for (int i = 0; i < 130; i++) {
        pos += snprintf(buf + pos, sizeof(buf) - pos, " 1)");
    }
    pos += snprintf(buf + pos, sizeof(buf) - pos, ")) (f 0))");

    ray_t *r = ray_eval_str(buf);
    if (!r || RAY_IS_ERR(r)) {
        if (r) ray_error_free(r);
        FAILF("eval error in test_compile_code_buffer_grow");
    }
    int64_t val = r->i64;
    ray_release(r);
    TEST_ASSERT_EQ_I(val, 130);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 16. (if ...) with 3+ branches ensures n >= 4 path and n < 4 path both covered
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_if_with_else(void) {
    EVAL_I64(
        "(do (set f (fn [x] (if (> x 0) 1 -1))) (f 5))",
        1);
    PASS();
}

static test_result_t test_compile_if_with_else_false(void) {
    EVAL_I64(
        "(do (set f (fn [x] (if (> x 0) 1 -1))) (f -5))",
        -1);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 17. Empty list as expression (lines 428-432)
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_empty_list_expr(void) {
    /* An empty list () appearing inside a lambda body — compile_expr
     * handles it via the ray_len(ast) == 0 path. */
    EVAL_OK(
        "(do (set f (fn [x] (if (> x 0) x ()))) (f 5))");
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 18. compile_list with zero-length list — c->error path (line 213)
 * ════════════════════════════════════════════════════════════════════ */

/* ════════════════════════════════════════════════════════════════════
 * 19. Multiple body expressions with OP_POP between them (line 458)
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_multi_body_exprs(void) {
    /* Lambda body with 3 expressions — first two are popped. */
    EVAL_I64(
        "(do "
          "(set f (fn [x] "
            "(* x 1) "
            "(* x 2) "
            "(+ x 100))) "
          "(f 5))",
        105);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 20. (try ...) error path when c.error is set (dbg_obj release)
 *     Covered by the reserved-name test above, but add a variant
 *     where try handler compilation also fails gracefully.
 * ════════════════════════════════════════════════════════════════════ */

/* ════════════════════════════════════════════════════════════════════
 * 21. Boolean and float literals inside compiled lambda (non-sym atoms)
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_bool_literal(void) {
    EVAL_I64(
        "(do (set f (fn [x] (if true x 0))) (f 42))",
        42);
    PASS();
}

static test_result_t test_compile_float_literal(void) {
    /* Float constant in pool — also exercises f64 dedup path. */
    ray_t *r = ray_eval_str(
        "(do (set f (fn [x] (+ x 1.5))) (f 0.5))");
    if (!r || RAY_IS_ERR(r)) {
        if (r) ray_error_free(r);
        FAILF("eval error on float literal test");
    }
    TEST_ASSERT(r->type == -RAY_F64, "expected f64");
    ray_release(r);
    PASS();
}

static test_result_t test_compile_signed_zero_constants(void) {
    const char* const exprs[] = {
        "(do (set f (fn [] (do 0.0 -0.0))) (f))",
        "(do (set f (fn [] (do -0.0 0.0))) (f))",
    };
    const uint64_t expected[] = { UINT64_C(0x8000000000000000), UINT64_C(0) };
    for (size_t i = 0; i < sizeof exprs / sizeof exprs[0]; i++) {
        ray_t* r = ray_eval_str(exprs[i]);
        if (!r || RAY_IS_ERR(r)) {
            if (r) ray_error_free(r);
            FAILF("eval error on signed-zero constant test");
        }
        TEST_ASSERT(r->type == -RAY_F64, "expected f64");
        uint64_t bits;
        memcpy(&bits, &r->f64, sizeof bits);
        ray_release(r);
        TEST_ASSERT_FMT(bits == expected[i],
                        "signed-zero bits: expected %016llx, got %016llx",
                        (unsigned long long)expected[i], (unsigned long long)bits);
    }
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 22. find_local hits existing local (returns slot >= 0) — let re-bind
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_let_rebind(void) {
    /* Re-binding the same name triggers find_local to return slot >= 0
     * and skip add_local — covers line 250 slot = find_local path. */
    EVAL_I64(
        "(do "
          "(set f (fn [x] "
            "(let r (* x 2)) "
            "(let r (+ r 1)) "
            "r)) "
          "(f 5))",
        11);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 23. Constant deduplication — same literal used twice
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_const_dedup(void) {
    /* Using 42 twice should reuse the same const pool slot. */
    EVAL_I64(
        "(do (set f (fn [x] (+ x (+ 42 42)))) (f 0))",
        84);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 24. ray_bc_dbg_get: called with NULL dbg → returns zero span.
 *     Covered by the existing 2 hits, but add explicit dbg test.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_ray_compile_reset(void) {
    /* ray_compile_reset resets the thread-local sym IDs — subsequent
     * compilation should still work correctly after a reset. */
    ray_compile_reset();
    EVAL_I64(
        "(do (set fr (fn [x] (+ x 1))) (fr 10))",
        11);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 25. LAMBDA_IS_COMPILED guard: calling same fn twice should not recompile
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_already_compiled(void) {
    /* First call compiles; second call should hit LAMBDA_IS_COMPILED guard. */
    EVAL_I64("(do (set fc (fn [x] (* x 3))) (fc 4))", 12);
    EVAL_I64("(fc 5)", 15);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 26. head not a symbol — compile_expr for head (else branch, line 357)
 *     When head is a literal (not a named sym), fn = NULL.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_head_is_lambda_literal(void) {
    /* The head of the call is itself a fn expression, not a symbol.
     * fn = NULL => falls into compile_expr(c, head) path. */
    EVAL_I64(
        "(do (set f (fn [x] ((fn [y] (+ y 1)) x))) (f 9))",
        10);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 27. self with zero args — argc == 0 (edge case, still exercises OP_CALLS)
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_self_zero_args(void) {
    /* self with zero args and a counter to stop recursion. */
    EVAL_I64(
        "(do "
          "(set g_cnt 0) "
          "(set noarg (fn [] "
            "(set g_cnt (+ g_cnt 1)) "
            "(if (< g_cnt 3) (self) g_cnt))) "
          "(noarg))",
        3);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 28. default case in switch(fn->type) (lines 383-384)
 *     Triggered when a global variable that is NOT a function type is
 *     used as the head of a call expression.  The compiler resolves
 *     `fn` from the env, finds it has a non-function type, hits the
 *     default: break branch and emits OP_CALLF anyway.  The VM then
 *     errors at runtime, which is expected.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_default_switch_case(void) {
    /* Bind a non-function global, then call it from a compiled lambda.
     * Compile-time: fn != NULL, fn->type is -RAY_I64 (a negative value)
     * => hits default: break => emits OP_CALLF => runtime error. */
    ray_t *pre = ray_eval_str("(set not_a_fn_val 99)");
    if (!pre || RAY_IS_ERR(pre)) {
        if (pre) ray_error_free(pre);
        FAILF("pre-setup failed");
    }
    ray_release(pre);

    EVAL_ERR("(do (set f (fn [x] (not_a_fn_val x))) (f 1))");
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 29. the depth guard holds on a thread with a small stack (#1546)
 *     A body nested 2000 levels deep is within the 2048-level count, but
 *     at 160 B a level in an optimized build it needs about 320 KB of C
 *     stack to compile, and about 7.5 KB a level in a sanitizer build.  Called
 *     first on a 256 KB thread (the VM an IPC hook binds), the compiler
 *     must stop at the end of that thread's stack and leave the body to the
 *     tree walker, which skips the deep branch and returns the parameter.
 *     Before the guard read the stack, the compile overflowed it.
 * ════════════════════════════════════════════════════════════════════ */
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
static void* compile_small_stack_worker(void* out) {
    ray_vm_t vm;
    ray_vm_init(&vm, -1);
    __VM = &vm;
    ray_t *r = ray_eval_str("(deepf 7)");
    *(int64_t*)out = (r && !RAY_IS_ERR(r) && r->type == -RAY_I64) ? r->i64 : -1;
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    if (vm.raise_val) ray_release(vm.raise_val);
    if (vm.return_val) ray_release(vm.return_val);
    if (vm.trace) ray_release(vm.trace);
    __VM = NULL;
    return NULL;
}
#endif

static test_result_t test_compile_depth_guard_small_stack(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    EVAL_OK("(set wrapD (fn [inner] (concat (take (parse \"(if true 0)\") 2) (enlist inner))))");
    EVAL_OK("(set buildD (fn [n] (let a (parse \"x\")) (times n (let a (wrapD a))) a))");
    EVAL_OK("(set deepB (buildD 2000))");
    EVAL_OK("(set deepf (eval (concat (take (parse \"(fn [x] 0)\") 2) "
              "(enlist (concat (take (parse \"(if false 0)\") 2) (list deepB (parse \"x\")))))))");
    pthread_attr_t attr; pthread_t worker; int64_t got = -2;
    TEST_ASSERT_EQ_I(pthread_attr_init(&attr), 0);
    int rc = pthread_attr_setstacksize(&attr, 256 * 1024);
    if (!rc) rc = pthread_create(&worker, &attr, compile_small_stack_worker, &got);
    pthread_attr_destroy(&attr);
    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_EQ_I(pthread_join(worker, NULL), 0);
    TEST_ASSERT_EQ_I(got, 7);
    /* and the main thread, which reuses what the worker decided, agrees */
    EVAL_I64("(deepf 9)", 9);
    PASS();
#else
    SKIP("requires POSIX thread stack attributes");
#endif
}

/* ════════════════════════════════════════════════════════════════════
 * 29'. a body the main thread's stack may not hold compiles on a larger one
 *     What a nesting level costs the compiler in C stack is the build's
 *     choice: about 160 B optimized, about 7.5 KB in an unoptimized
 *     sanitizer build, which on an 8 MB main stack stops at its stack
 *     reserve near 950 levels of nested if's.  On a 64 MB thread the stack
 *     is no bound in any build: a 1500-level chain compiles and returns the
 *     parameter (the tree walker would stop at its depth limit, 512), a
 *     closure body past the capture walk's guard (1024 levels) compiles
 *     with its captures bound, never with a captured name resolved as a
 *     global (the global gB here), and a 2500-level body is left to the
 *     tree walker, which raises limit.  No depth near 2000 is pinned: the
 *     bytecode's 16-bit jumps already reject a chain of about 1700-1800
 *     levels in every build, so where the walker takes over there is the
 *     jump range's doing, not the guard's.
 * ════════════════════════════════════════════════════════════════════ */
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
typedef struct { const char* expr; int64_t want; } depth_count_case_t;   /* want < 0: limit */
static const depth_count_case_t depth_count_cases[] = {
    { "((mkBI 1500) 1)", 1 },
    { "((mkBI 2500) 1)", -1 },
    { "(((mkBK 1100) 100) 1)", 101 },
    { "(((mkBK 1500) 100) 1)", 101 },
    { "(((mkBK 2500) 100) 1)", -1 },
};
static void* compile_large_stack_worker(void* out) {
    int* bad = out;   /* 0, 1 + the first case that went wrong, or -1: no VM */
    ray_vm_t* vm = malloc(sizeof *vm);
    if (!vm) { *bad = -1; return NULL; }
    ray_vm_init(vm, -1);
    __VM = vm;
    for (size_t i = 0; i < sizeof depth_count_cases / sizeof depth_count_cases[0] && !*bad; i++) {
        const depth_count_case_t* k = &depth_count_cases[i];
        ray_t* r = ray_eval_str(k->expr);
        bool ok;
        if (r && RAY_IS_ERR(r)) {
            ok = k->want < 0 && strcmp(ray_err_code(r), "limit") == 0;
            ray_error_free(r);
            ray_clear_error_trace();
        } else {
            ok = r && r->type == -RAY_I64 && r->i64 == k->want;
            if (r) ray_release(r);
        }
        if (!ok) *bad = (int)i + 1;
    }
    if (vm->raise_val) ray_release(vm->raise_val);
    if (vm->return_val) ray_release(vm->return_val);
    if (vm->trace) ray_release(vm->trace);
    __VM = NULL;
    free(vm);
    return NULL;
}
#endif

static test_result_t test_compile_depth_guard_large_stack(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    EVAL_OK("(set wrapB (fn [inner] (concat (take (parse \"(if true 0)\") 2) (enlist inner))))");
    EVAL_OK("(set buildB (fn [leaf n] (let a (parse leaf)) (times n (let a (wrapB a))) a))");
    EVAL_OK("(set mkBI (fn [n] (eval (concat (take (parse \"(fn [x] 0)\") 2) (enlist (buildB \"x\" n))))))");
    EVAL_OK("(set mkBK (fn [n] (eval (concat (take (parse \"(fn [gB] 0)\") 2) (enlist (concat (take (parse \"(fn [x] 0)\") 2) (enlist (buildB \"(+ gB x)\" n))))))))");
    EVAL_OK("(set gB 5000)");
    pthread_attr_t attr; pthread_t worker; int bad = 0;
    TEST_ASSERT_EQ_I(pthread_attr_init(&attr), 0);
    int rc = pthread_attr_setstacksize(&attr, (size_t)64 << 20);
    if (!rc) rc = pthread_create(&worker, &attr, compile_large_stack_worker, &bad);
    pthread_attr_destroy(&attr);
    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_EQ_I(pthread_join(worker, NULL), 0);
    if (bad < 0) FAILF("no VM for the worker");
    TEST_ASSERT_FMT(bad == 0, "case %d went wrong", bad - 1);
    PASS();
#else
    SKIP("requires POSIX thread stack attributes");
#endif
}

/* ════════════════════════════════════════════════════════════════════
 * 29a. a query's expression nested past what the stack holds raises limit:
 *     on a 1 MB thread each query answers up to some level and raises limit
 *     from the next one on, never another answer, and the main thread
 *     answers past that level.  In a build with large frames the parser
 *     refuses the deepest texts first, with its own error.
 * ════════════════════════════════════════════════════════════════════ */
typedef struct { const char* head; const char* wrap; const char* tail; int64_t want[3]; } plan_depth_q_t;
static const plan_depth_q_t plan_depth_qs[] = {
    { "(at (select {r: ", "(+ 0 ", " from: pdT}) 'r)", { 1, 2, 3 } },
    { "(at (update {r: ", "(+ 0 ", " from: pdT where: (> n 0)}) 'r)", { 1, 2, 3 } },
    { "(at (select {r: ", "(pdH ", " from: pdT}) 'r)", { 1, 2, 3 } },
    { "(at (select {r: n from: pdT where: (> ", "(+ 0 ", " 0)}) 'r)", { 1, 2, 3 } },
    { "(at (select {r: (+ 1 (sum ", "(+ 0 ", ")) from: pdT by: k}) 'r)", { 2, 3, 4 } },
};
enum { PLAN_DEPTH_N = sizeof plan_depth_qs / sizeof *plan_depth_qs };
/* queries that write pdW, which plan_depth_look then reads */
static const plan_depth_q_t plan_depth_ws[] = {
    { "(update {n: ", "(+ 0 ", " from: 'pdW})", { 0 } },
    { "(update {n: (+ 1 ", "(+ 0 ", ") from: 'pdW where: (> n 1)})", { 0 } },
    { "(update {m: ", "(+ 0 ", " from: 'pdW})", { 0 } },
    { "(update {n: 9 from: 'pdW where: (> ", "(+ 0 ", " 1)})", { 0 } },
    { "(update {n: (sum ", "(+ 0 ", ") from: 'pdW by: n})", { 0 } },
    { "(delete {from: 'pdW where: (> ", "(+ 0 ", " 1)})", { 0 } },
};
static const plan_depth_q_t plan_depth_look = { "(at (if (== (count (key pdW)) 1) pdW (table [z] (list [1]))) '", "", ")", { 1, 2, 3 } };
enum { PLAN_DEPTH_W = sizeof plan_depth_ws / sizeof *plan_depth_ws };
/* 1 the answer, 0 limit, 2 the parser's refusal of the text, -1 anything else */
static int plan_depth_run(const plan_depth_q_t* q, int levels) {
    size_t cap = strlen(q->head) + strlen(q->tail) + (size_t)levels * (strlen(q->wrap) + 1) + 8;
    char* text = malloc(cap);
    if (!text) return -1;
    size_t hn = strlen(q->head), wn = strlen(q->wrap), tn = strlen(q->tail);
    char* p = text;
    memcpy(p, q->head, hn);
    p += hn;
    for (int i = 0; i < levels; i++, p += wn) memcpy(p, q->wrap, wn);
    *p++ = 'n';
    for (int i = 0; i < levels; i++) *p++ = ')';
    memcpy(p, q->tail, tn + 1);
    ray_t* r = ray_eval_str(text);
    free(text);
    int got = -1;
    if (r && RAY_IS_ERR(r)) {
        if (strcmp(ray_err_code(r), "limit") == 0) got = 0;
        else if (strcmp(ray_err_code(r), "parse") == 0) got = 2;
        ray_error_free(r);
        ray_clear_error_trace();
    } else if (r) {
        if (r->type == RAY_I64 && r->len == 3 && memcmp(ray_data(r), q->want, sizeof q->want) == 0) got = 1;
        ray_release(r);
    }
    return got;
}
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
static void* plan_depth_worker(void* out) {
    int* bound = out;   /* the first level of each query that raises, or -1 */
    ray_vm_t* vm = malloc(sizeof *vm);
    if (!vm) return NULL;
    ray_vm_init(vm, -1);
    __VM = vm;
    for (int k = 0; k < PLAN_DEPTH_N; k++) {
        const plan_depth_q_t* q = &plan_depth_qs[k];
        int lo = 8, hi = 1000, top;
        while (hi > 2 * lo && plan_depth_run(q, hi) == 2) hi = hi * 3 / 4;   /* a level the parser takes */
        top = hi;
        bool ok = plan_depth_run(q, lo) == 1 && plan_depth_run(q, hi) == 0;
        while (ok && hi - lo > 1) {
            int mid = (lo + hi) / 2, got = plan_depth_run(q, mid);
            if (got == 1) lo = mid; else if (got == 0) hi = mid; else ok = false;
        }
        /* one level under the bound, at it and past it */
        for (int d = -4; ok && d <= 8 && hi + d <= top; d++) ok = plan_depth_run(q, hi + d) == (d < 0);
        for (int d = hi + 40; ok && d < top; d += 120) ok = plan_depth_run(q, d) == 0;
        bound[k] = ok ? hi : -1;
    }
    /* a named table is written by the query that answers, not by one that
     * raises */
    bound[PLAN_DEPTH_N] = 1;
    for (int k = 0; k < PLAN_DEPTH_W; k++) {
        ray_t* s = ray_eval_str("(set pdW (table [n] (list [1 2 3])))");
        if (s && !RAY_IS_ERR(s)) ray_release(s);
        int d = 900, got;
        while ((got = plan_depth_run(&plan_depth_ws[k], d)) == 2 && d > 16) d = d * 3 / 4;
        if (got != 0) bound[PLAN_DEPTH_N] = -2 - k;
        if (plan_depth_run(&plan_depth_look, 0) != 1) bound[PLAN_DEPTH_N] = -12 - k;
    }
    if (vm->raise_val) ray_release(vm->raise_val);
    if (vm->return_val) ray_release(vm->return_val);
    if (vm->trace) ray_release(vm->trace);
    __VM = NULL;
    free(vm);
    return NULL;
}
#endif
static test_result_t test_compile_plan_depth_small_stack(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    EVAL_OK("(set pdT (table [n k] (list [1 2 3] [1 2 3])))");
    EVAL_OK("(set pdH (fn [x] (+ x 0)))");
    pthread_attr_t attr; pthread_t worker; int bound[PLAN_DEPTH_N + 1] = {0};
    TEST_ASSERT_EQ_I(pthread_attr_init(&attr), 0);
    int rc = pthread_attr_setstacksize(&attr, 1024 * 1024);
    if (!rc) rc = pthread_create(&worker, &attr, plan_depth_worker, bound);
    pthread_attr_destroy(&attr);
    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_EQ_I(pthread_join(worker, NULL), 0);
    for (int k = 0; k < PLAN_DEPTH_N; k++) {
        TEST_ASSERT_FMT(bound[k] > 8, "query %d: no clean bound on a 1 MB stack", k);
        TEST_ASSERT_FMT(plan_depth_run(&plan_depth_qs[k], bound[k] + 1) == 1, "query %d, %d levels on the main thread", k, bound[k] + 1);
    }
    TEST_ASSERT_FMT(bound[PLAN_DEPTH_N] == 1, "a query that raised wrote its table (%d)", bound[PLAN_DEPTH_N]);
    /* the next query is not touched */
    EVAL_I64("(count (select {r: (+ n 1) from: pdT}))", 3);
    PASS();
#else
    SKIP("requires POSIX thread stack attributes");
#endif
}

/* A projection reading an earlier output through 256 nested additions, on
 * an 8 MB thread, as on Linux's default main stack: it answers from the
 * output a, the sum 10, not the lexical a (1000), and never meets the
 * stack's reserve.  A level of the planner's recursion (compile_expr_dag)
 * took about 20 KB under ASan at -O0 with clang, more than the 16 KB a
 * level query_plan_short plans for, and the query raised limit (#3456). */
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
enum { DEEP_SUM_LEVELS = 256 };
static void* deep_sum_worker(void* out) {
    int* got = out;   /* 1 the answer, 0 limit, 2 another answer, -1 another error, -2 no VM */
    ray_vm_t* vm = malloc(sizeof *vm);
    if (!vm) { *got = -2; return NULL; }
    ray_vm_init(vm, -1);
    __VM = vm;
    static const char head[] = "((fn [a] (at (select {a: (sum v) q: a r: ((fn [x] (+ x ";
    static const char tail[] = ")) v) s: (count a) p: (sum (do 5)) from: pdS}) 'r)) 1000)";
    char* text = malloc(sizeof head + sizeof tail + DEEP_SUM_LEVELS * 6 + 2);
    *got = -1;
    if (text) {
        char* p = text + snprintf(text, sizeof head, "%s", head);
        for (int i = 0; i < DEEP_SUM_LEVELS; i++, p += 3) memcpy(p, "(+ ", 3);
        *p++ = 'a';
        for (int i = 0; i < DEEP_SUM_LEVELS; i++, p += 3) memcpy(p, " 0)", 3);
        memcpy(p, tail, sizeof tail);
        ray_t* r = ray_eval_str(text);
        free(text);
        static const int64_t want[4] = { 11, 12, 13, 14 };
        if (r && RAY_IS_ERR(r)) {
            if (strcmp(ray_err_code(r), "limit") == 0) *got = 0;
            ray_error_free(r);
            ray_clear_error_trace();
        } else if (r) {
            *got = r->type == RAY_I64 && r->len == 4 && memcmp(ray_data(r), want, sizeof want) == 0 ? 1 : 2;
            ray_release(r);
        }
    }
    if (vm->raise_val) ray_release(vm->raise_val);
    if (vm->return_val) ray_release(vm->return_val);
    if (vm->trace) ray_release(vm->trace);
    __VM = NULL;
    free(vm);
    return NULL;
}
#endif
static test_result_t test_compile_plan_deep_sum_8mb_stack(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    EVAL_OK("(set pdS (table [v] (list [1 2 3 4])))");
    pthread_attr_t attr; pthread_t worker; int got = -3;
    TEST_ASSERT_EQ_I(pthread_attr_init(&attr), 0);
    int rc = pthread_attr_setstacksize(&attr, (size_t)8 << 20);
    if (!rc) rc = pthread_create(&worker, &attr, deep_sum_worker, &got);
    pthread_attr_destroy(&attr);
    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_EQ_I(pthread_join(worker, NULL), 0);
    TEST_ASSERT_FMT(got == 1, "256 nested additions on an 8 MB stack: %s (%d)",
                    got == 0 ? "limit" : got == 2 ? "a wrong answer" : "another error", got);
    PASS();
#else
    SKIP("requires POSIX thread stack attributes");
#endif
}

/* A select or update nested 900 and 1000 levels deep, on an 8 MB thread:
 * the walk that binds the free vectors (fv_subst, fv_subst_form) recurses
 * as deep as the text, and under ASan a level of it took more than the room
 * kept for one (QUERY_WALK_FRAME): the thread ran out of stack (#3488).  Under
 * clang's ASan each raises the verb's limit; elsewhere each keeps its answer
 * or the evaluator's limit, which may come first.  Shallower, the #3444
 * select answers. */
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
static const char* const fv_deep_heads[][2] = {
    { "(select {r: (sum (map pdY v ", ")) k: 7 from: pdW where: (> w 20)})" },
    { "(select {r: ", " from: pdT})" },
    { "(select {r: ", " from: pdT by: k})" },
    { "(update {r: ", " from: pdT})" },
    { "(select {a: (count (insert 'pdI (list 9 9))) r: ", " from: pdI})" },
};
enum { FV_DEEP_HEADS = sizeof fv_deep_heads / sizeof *fv_deep_heads };
static const int fv_deep_depths[] = { 900, 1000 };
static const int fv_shallow_depths[] = { 61, 62, 63, 64, 100, 200 };
enum { FV_DEEP_N = sizeof fv_deep_depths / sizeof *fv_deep_depths, FV_SHALLOW_N = sizeof fv_shallow_depths / sizeof *fv_shallow_depths };
typedef struct {
    char deep[FV_DEEP_HEADS][FV_DEEP_N][256];   /* how each deep query ended */
    int rows[FV_DEEP_N];                        /* pdI's rows after the effect head */
    char shallow[FV_SHALLOW_N][96];             /* how the #3444 select ended, "" right */
} fv_deep_arg_t;
/* head h around n levels: (neg ...) around (+ 1 [1 2 3 4]) for the #3444
 * select, (+ 0 ...) around n for the rest; the caller frees it */
static char* fv_deep_text(int h, int n) {
    const char* wrap = h == 0 ? "(neg " : "(+ 0 ";
    const char* in = h == 0 ? "(+ 1 [1 2 3 4])" : "n";
    size_t wn = strlen(wrap);
    char* text = malloc(160 + (size_t)n * (wn + 1));
    if (!text) return NULL;
    char* p = text + snprintf(text, 80, "%s", fv_deep_heads[h][0]);
    for (int i = 0; i < n; i++, p += wn) memcpy(p, wrap, wn);
    p += snprintf(p, 40, "%s", in);
    for (int i = 0; i < n; i++) *p++ = ')';
    snprintf(p, 80, "%s", fv_deep_heads[h][1]);
    return text;
}
static void fv_deep_outcome(ray_t* r, char* buf, size_t cap) {
    if (!r) snprintf(buf, cap, "null");
    else if (RAY_IS_ERR(r)) snprintf(buf, cap, "%s: %s", ray_err_code(r), ray_err_msg(r) ? ray_err_msg(r) : "");
    else snprintf(buf, cap, "answer");
    if (r && RAY_IS_ERR(r)) { ray_error_free(r); ray_clear_error_trace(); } else if (r) ray_release(r);
}
static void* fv_deep_worker(void* out) {
    fv_deep_arg_t* arg = out;
    ray_vm_t* vm = malloc(sizeof *vm);
    if (!vm) return NULL;
    ray_vm_init(vm, -1);
    __VM = vm;
    for (int h = 0; h < FV_DEEP_HEADS; h++)
        for (int d = 0; d < FV_DEEP_N; d++) {
            if (h == FV_DEEP_HEADS - 1) {
                ray_t* s = ray_eval_str("(set pdI (table [n k] (list [1 2 3] [1 1 2])))");
                if (s && !RAY_IS_ERR(s)) ray_release(s);
            }
            char* text = fv_deep_text(h, fv_deep_depths[d]);
            if (!text) { snprintf(arg->deep[h][d], sizeof arg->deep[h][d], "no memory"); continue; }
            fv_deep_outcome(ray_eval_str(text), arg->deep[h][d], sizeof arg->deep[h][d]);
            free(text);
            if (h == FV_DEEP_HEADS - 1) {
                ray_t* c = ray_eval_str("(count pdI)");
                arg->rows[d] = c && !RAY_IS_ERR(c) && c->type == -RAY_I64 ? (int)c->i64 : -1;
                if (c && RAY_IS_ERR(c)) ray_error_free(c); else if (c) ray_release(c);
            }
        }
    for (int d = 0; d < FV_SHALLOW_N; d++) {
        int n = fv_shallow_depths[d];
        char* text = fv_deep_text(0, n);
        ray_t* r = text ? ray_eval_str(text) : NULL;
        free(text);
        ray_t* c = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE ? ray_table_get_col(r, ray_sym_intern("r", 1)) : NULL;
        ray_t* k = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE ? ray_table_get_col(r, ray_sym_intern("k", 1)) : NULL;
        int64_t want = n & 1 ? -6 : 6;
        bool ok = c && c->type == RAY_I64 && c->len == 1 && ((int64_t*)ray_data(c))[0] == want && k && k->len == 1 &&
                  (k->type == RAY_I64 || k->type == -RAY_I64) && ((int64_t*)ray_data(k))[0] == 7;
        if (ok) { arg->shallow[d][0] = 0; if (r) ray_release(r); }
        else fv_deep_outcome(r, arg->shallow[d], sizeof arg->shallow[d]);
    }
    if (vm->raise_val) ray_release(vm->raise_val);
    if (vm->return_val) ray_release(vm->return_val);
    if (vm->trace) ray_release(vm->trace);
    __VM = NULL;
    free(vm);
    return NULL;
}
#endif
static test_result_t test_compile_fv_subst_deep_8mb_stack(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    EVAL_OK("(set pdT (table [n k] (list [1 2 3] [1 1 2])))");
    EVAL_OK("(set pdW (table [v w] (list [1 2 3 4] [40 10 30 20])))");
    EVAL_OK("(set pdY (fn [x y] y))");
    fv_deep_arg_t* arg = calloc(1, sizeof *arg);
    TEST_ASSERT_NOT_NULL(arg);
    memset(arg->shallow, 'x', sizeof arg->shallow[0]);   /* a worker that never ran is wrong */
    pthread_attr_t attr; pthread_t worker;
    TEST_ASSERT_EQ_I(pthread_attr_init(&attr), 0);
    int rc = pthread_attr_setstacksize(&attr, (size_t)8 << 20);
    if (!rc) rc = pthread_create(&worker, &attr, fv_deep_worker, arg);
    pthread_attr_destroy(&attr);
    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_EQ_I(pthread_join(worker, NULL), 0);
    char got[FV_DEEP_HEADS][FV_DEEP_N][256], shallow[FV_SHALLOW_N][96];
    int rows[FV_DEEP_N];
    memcpy(got, arg->deep, sizeof got);
    memcpy(shallow, arg->shallow, sizeof shallow);
    memcpy(rows, arg->rows, sizeof rows);
    free(arg);
    for (int d = 0; d < FV_SHALLOW_N; d++)
        TEST_ASSERT_FMT(!shallow[d][0], "#3444 select, %d neg: %.80s", fv_shallow_depths[d], shallow[d]);
    for (int h = 0; h < FV_DEEP_HEADS; h++)
        for (int d = 0; d < FV_DEEP_N; d++) {
            const char* g = got[h][d];
            /* where the walk's room runs out: the verb's own limit, which
             * has run none of the insert */
            const char* stack = fv_deep_heads[h][0][1] == 'u' ? "limit: update: expression nested too deep for this thread's stack"
                                                            : "limit: select: expression nested too deep for this thread's stack";
            /* elsewhere the select and update answer and the evaluator runs
             * out under by: and the neg's sum; the effect head ends, an
             * answer or a limit (the effect-before-limit rule's) */
            bool today = h == FV_DEEP_HEADS - 1 ? !strcmp(g, "answer") || !strncmp(g, "limit: ", 7)
                       : h == 0 || h == 2   ? !strcmp(g, "limit: eval depth exceeded")
                                            : !strcmp(g, "answer");
#if defined(RAY_STACK_SANITIZED) && defined(__clang__)
            /* clang's ASan frames: the walk meets the stack's end first */
            (void)today;
            TEST_ASSERT_FMT(!strcmp(g, stack), "head %d, %d levels: %.100s", h, fv_deep_depths[d], g);
#elif defined(RAY_STACK_SANITIZED)
            /* gcc's are smaller: the evaluator may run out first */
            TEST_ASSERT_FMT(!strcmp(g, stack) || today, "head %d, %d levels: %.100s", h, fv_deep_depths[d], g);
#else
            TEST_ASSERT_FMT(today, "head %d, %d levels: %.100s", h, fv_deep_depths[d], g);
#endif
            if (h == FV_DEEP_HEADS - 1 && !strcmp(g, stack))
                TEST_ASSERT_FMT(rows[d] == 3, "effect head, %d levels: limit with pdI at %d rows", fv_deep_depths[d], rows[d]);
        }
    PASS();
#else
    SKIP("requires POSIX thread stack attributes");
#endif
}

/* A query nested deep, on stacks of 256 KB to 1 MB: every form below answers
 * or raises limit (or the parser refuses the text) and the thread ends.  The
 * evaluator goes down to the stack's reserve, and a walk over the rest of the
 * text may start there; a do's and a helper's walks have large frames.  A
 * grouped select begun at the end of a recursion has room for its tables. */
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
static const struct { const char* wrap; const char* end; const char* in; } nest_walks[] = {
    { "(in 3 ", ")", "n" },      { "(+ 0 ", ")", "(do 1 n)" },       { "(+ 0 ", ")", "(do (let a (sum n)) (- n a))" },
    { "(+ 0 ", ")", "(sum V)" }, { "(pdH ", ")", "(pdH n)" },         { "((fn [z] (in 1 z)) ", ")", "n" },
    { "(if true ", " 0)", "n" }, { "(pdC ", ")", "(pdC n)" },         { "(do (let a 1) ", ")", "n" },
    { "(+ 0 ", ")", "(+ 1 (let a (count n)))" },   /* the one-value test reads all of it (#3667) */
};
static const char* const nest_heads[][2] = {
    { "(select {r: ", " from: pdT})" }, { "(select {r: ", " from: pdT by: k})" }, { "(update {r: ", " from: pdT where: (> n 1)})" },
    { "(select {r: n from: pdT where: (> ", " 0)})" },
};
#if defined(RAY_STACK_SANITIZED)
enum { NEST_SANITIZED = 1 };
#else
enum { NEST_SANITIZED = 0 };
#endif
static const char* const nest_sibling_heads[][2] = {
    { "(select {a: (do (insert 'pdI (list 9 9)) 1) r: ", " from: pdI})" },
    { "(update {a: (do (insert 'pdI (list 9 9)) 1) r: ", " from: pdI})" },
};
static const char* const nest_effect_heads[][2] = {
    { "(select {a: (count (insert 'pdI (list 9 9))) r: ", " from: pdI})" },
    { "(update {a: (count (insert 'pdI (list 9 9))) r: ", " from: pdI})" },
};
static const int nest_walk_depths[] = { 5, 60, 150, 250, 500, 1000 };
static const char* const nest_rec_ends[] = { "pdR", "pdRt", "pdRf" };
/* first[] holds the first wrong case, every one of which also goes to
 * stderr: the check, the query's head, the depth, how the query ended and
 * how many rows pdI kept.  A check that counts a wrong passes nest_wrong_*
 * only its own locals, at most six of them, and the text is built then, in
 * this caller-owned storage: the frames live while a query runs keep the
 * size they had (not inlined into them, these keep their own frames).
 * The row checks pass only &arg->wrong, so wrong stays the first member. */
#if defined(__GNUC__) || defined(__clang__)
#define NEST_NOINLINE __attribute__((noinline))
#else
#define NEST_NOINLINE
#endif
typedef struct { int wrong; int kb; char first[320]; char line[320]; } nest_walks_arg_t;
_Static_assert(offsetof(nest_walks_arg_t, wrong) == 0, "nest_wrong_rows recovers the arg from &arg->wrong");
NEST_NOINLINE static void nest_wrong_put(nest_walks_arg_t* arg, const char* check, const char* head, const char* head2, int depth, const char* outcome) {
    snprintf(arg->line, sizeof arg->line, "%s check, head %.80s%.40s, depth %d, %s", check, head, head2, depth, outcome);
    fprintf(stderr, "nest_walks_small_stack: %d KB: wrong: %s\n", arg->kb, arg->line);
    if (arg->wrong == 0) memcpy(arg->first, arg->line, sizeof arg->line);   /* the caller counts it next */
}
/* the insert (site 0), sibling (1) or effect (2) check: the query raised
 * limit or answered, and c is (count pdI) after it; counts the wrong too,
 * so the check's frame holds no more than the call */
NEST_NOINLINE static void nest_wrong_rows(bool limit, int* wrong, int site, size_t h, int n, ray_t* c) {
    nest_walks_arg_t* arg = (nest_walks_arg_t*)(void*)wrong;   /* wrong is its first member */
    char outcome[48];
    snprintf(outcome, sizeof outcome, "%s, pdI %lld rows", limit ? "limit" : "answer", (long long)c->i64);
    if (site == 0) nest_wrong_put(arg, "insert", "(select {r: ", "(do (let a (sum n)) (- a ", n, outcome);
    else if (site == 1) nest_wrong_put(arg, "sibling", nest_sibling_heads[h][0], "", n, outcome);
    else nest_wrong_put(arg, "effect", nest_effect_heads[h][0], "", n, outcome);
    ++*wrong;
}
/* how a query that does not touch pdI ended, read off r before it is freed */
NEST_NOINLINE static void nest_outcome(ray_t* r, char* buf, size_t cap) {
    if (!r) snprintf(buf, cap, "null, pdI not read");
    else if (!RAY_IS_ERR(r)) snprintf(buf, cap, "answer not [true true true], pdI not read");
    else snprintf(buf, cap, "%s%.24s, pdI not read", strcmp(ray_err_code(r), "limit") == 0 ? "limit" : "error ",
                  strcmp(ray_err_code(r), "limit") == 0 ? "" : ray_err_code(r));
}
/* a walk of nest_walks[w] under nest_heads[h] nest_walk_depths[d] deep, or
 * (one_level) the same walk one level deep under the plain select */
NEST_NOINLINE static void nest_wrong_walk(nest_walks_arg_t* arg, size_t w, size_t h, size_t d, bool one_level, ray_t* r) {
    char outcome[64];
    nest_outcome(r, outcome, sizeof outcome);
    nest_wrong_put(arg, one_level ? "walk one level" : "walk", nest_heads[h][0], nest_walks[w].wrap, one_level ? 1 : nest_walk_depths[d], outcome);
}
/* the recursion (nest_rec_ends[n % 3] n): head (pdRt, depth 7 is (pdRt 7) */
NEST_NOINLINE static void nest_wrong_rec(nest_walks_arg_t* arg, int n, ray_t* r) {
    char outcome[64];
    nest_outcome(r, outcome, sizeof outcome);
    nest_wrong_put(arg, "recursion", "(", nest_rec_ends[n % 3], n, outcome);
}
/* A query that raises limit has run none of the insert nested in it, and one
 * that answers has run it once, up to the 256 levels a do is hoisted from
 * (two a round here; past them it runs per row). */
static void nest_insert_check(int* wrong) {
    static const char wrap[] = "(do (let a (sum n)) (- a ", in[] = "(do (insert 'pdI (list 9 9)) (pdH n))";
    for (int n = 5; n < 300; n += 3) {
        ray_t* s = ray_eval_str("(set pdI (table [n k] (list [1 2 3] [1 1 2])))");
        if (s && !RAY_IS_ERR(s)) ray_release(s);
        char* text = malloc(160 + (size_t)n * (sizeof wrap + 2));
        if (!text) { *wrong = -1; return; }
        char* p = text + snprintf(text, 64, "(select {r: ");
        for (int i = 0; i < n; i++, p += sizeof wrap - 1) memcpy(p, wrap, sizeof wrap - 1);
        p += snprintf(p, 60, "%s", in);
        for (int i = 0; i < n; i++, p += 2) memcpy(p, "))", 2);
        snprintf(p, 40, " from: pdI})");
        ray_t* r = ray_eval_str(text);
        free(text);
        bool limit = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "limit") == 0, answer = r && !RAY_IS_ERR(r);
        if (r && RAY_IS_ERR(r)) { ray_error_free(r); ray_clear_error_trace(); } else if (r) ray_release(r);
        ray_t* c = ray_eval_str("(count pdI)");
        if (c && c->type == -RAY_I64 && ((limit && c->i64 != 3 && !(NEST_SANITIZED && c->i64 == 4)) || (answer && n <= 120 && c->i64 != 4))) nest_wrong_rows(limit, wrong, 0, 0, n, c);
        if (c && !RAY_IS_ERR(c)) ray_release(c);
    }
}
/* A deep `if` whose condition reads a column whole, beside a sibling clause
 * hoisted with an insert, as a `select` and an `update`: on a short stack
 * the condition walks reach their bound or the stack's end only after the
 * insert ran.  The query then keeps its answer, the insert run once; a
 * limit is raised only by a query that ran none of it (#2858). */
static void nest_sibling_check(int* wrong) {
    static const char wrap[] = "(+ 0 ", in[] = "(if (> (reverse n) 2) 1 0)";
    static const int depths[] = { 5, 60, 61, 62, 63, 64, 66, 100, 150, 250 };
    for (size_t h = 0; h < sizeof nest_sibling_heads / sizeof *nest_sibling_heads; h++)
        for (size_t d = 0; d < sizeof depths / sizeof *depths; d++) {
            int n = depths[d];
            ray_t* s = ray_eval_str("(set pdI (table [n k] (list [1 2 3] [1 1 2])))");
            if (s && !RAY_IS_ERR(s)) ray_release(s);
            char* text = malloc(160 + (size_t)n * (sizeof wrap + 1));
            if (!text) { *wrong = -1; return; }
            char* p = text + snprintf(text, 80, "%s", nest_sibling_heads[h][0]);
            for (int i = 0; i < n; i++, p += sizeof wrap - 1) memcpy(p, wrap, sizeof wrap - 1);
            p += snprintf(p, 40, "%s", in);
            for (int i = 0; i < n; i++, p++) *p = ')';
            snprintf(p, 40, "%s", nest_sibling_heads[h][1]);
            ray_t* r = ray_eval_str(text);
            free(text);
            bool limit = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "limit") == 0, answer = r && !RAY_IS_ERR(r);
            if (r && RAY_IS_ERR(r)) { ray_error_free(r); ray_clear_error_trace(); } else if (r) ray_release(r);
            ray_t* c = ray_eval_str("(count pdI)");
            if (c && c->type == -RAY_I64 && ((limit && c->i64 != 3) || (answer && c->i64 != 4))) nest_wrong_rows(limit, wrong, 1, h, n, c);
            if (c && !RAY_IS_ERR(c)) ray_release(c);
        }
}
/* The same with an effect the query does not hoist: an output that
 * inserts, read before the deep sibling is planned.  A short stack refuses
 * the query before the insert, or it answers with the insert run once. */
static void nest_effect_check(int* wrong) {
    static const char wrap[] = "(+ 0 ";
    static const int depths[] = { 5, 40, 50, 55, 60, 100 };
    for (size_t h = 0; h < sizeof nest_effect_heads / sizeof *nest_effect_heads; h++)
        for (size_t d = 0; d < sizeof depths / sizeof *depths; d++) {
            int n = depths[d];
            ray_t* s = ray_eval_str("(set pdI (table [n k] (list [1 2 3] [1 1 2])))");
            if (s && !RAY_IS_ERR(s)) ray_release(s);
            char* text = malloc(160 + (size_t)n * (sizeof wrap + 1));
            if (!text) { *wrong = -1; return; }
            char* p = text + snprintf(text, 80, "%s", nest_effect_heads[h][0]);
            for (int i = 0; i < n; i++, p += sizeof wrap - 1) memcpy(p, wrap, sizeof wrap - 1);
            *p++ = 'n';
            for (int i = 0; i < n; i++, p++) *p = ')';
            snprintf(p, 40, "%s", nest_effect_heads[h][1]);
            ray_t* r = ray_eval_str(text);
            free(text);
            bool limit = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "limit") == 0, answer = r && !RAY_IS_ERR(r);
            if (r && RAY_IS_ERR(r)) { ray_error_free(r); ray_clear_error_trace(); } else if (r) ray_release(r);
            ray_t* c = ray_eval_str("(count pdI)");
            if (c && c->type == -RAY_I64 && ((limit && c->i64 != 3) || (answer && c->i64 != 4))) nest_wrong_rows(limit, wrong, 2, h, n, c);
            if (c && !RAY_IS_ERR(c)) ray_release(c);
        }
}
/* A helper per level inside one select: each level plans a whole select of
 * its own, so on a 256 KB stack five of them may meet the reserve and raise
 * limit, which docs/docs/language/syntax.md allows ("too deep for the stack
 * that is left").  There, and only there, depth five answers [true true true]
 * or raises limit with pdT as it was, and the same query one level deep
 * answers after it.  Every other walk and stack answers five levels. */
static const char NEST_IN_WRAP[] = "((fn [z] (in 1 z)) ";
/* 1 the answer [true true true] in a table's r, 0 limit, -1 anything else */
static int nest_in_result(ray_t* r) {
    if (r && RAY_IS_ERR(r)) return strcmp(ray_err_code(r), "limit") == 0 ? 0 : -1;
    if (!r || r->type != RAY_TABLE || ray_table_nrows(r) != 3) return -1;
    ray_t* c = ray_table_get_col(r, ray_sym_intern("r", 1));
    if (!c || c->type != RAY_BOOL || c->len != 3) return -1;
    const uint8_t* b = ray_data(c);
    return b[0] == 1 && b[1] == 1 && b[2] == 1 ? 1 : -1;
}
/* pdT still holds n [1 2 3] and k [1 1 2] */
static bool nest_pdt_kept(void) {
    static const int64_t want[2][3] = { { 1, 2, 3 }, { 1, 1, 2 } };
    ray_t* t = ray_eval_str("pdT");
    bool ok = t && !RAY_IS_ERR(t) && t->type == RAY_TABLE && ray_table_ncols(t) == 2 && ray_table_nrows(t) == 3;
    for (int i = 0; ok && i < 2; i++) {
        ray_t* c = ray_table_get_col(t, ray_sym_intern(i ? "k" : "n", 1));
        ok = c && c->type == RAY_I64 && c->len == 3 && memcmp(ray_data(c), want[i], sizeof want[i]) == 0;
    }
    if (t && RAY_IS_ERR(t)) { ray_error_free(t); ray_clear_error_trace(); } else if (t) ray_release(t);
    return ok;
}
static void* nest_walks_worker(void* out) {
    nest_walks_arg_t* arg = out;
    int* wrong = &arg->wrong;
    ray_vm_t* vm = malloc(sizeof *vm);
    if (!vm) { *wrong = -1; return NULL; }
    ray_vm_init(vm, -1);
    __VM = vm;
    for (size_t w = 0; w < sizeof nest_walks / sizeof *nest_walks; w++)
        for (size_t h = 0; h < sizeof nest_heads / sizeof *nest_heads; h++)
            for (size_t d = 0; d < sizeof nest_walk_depths / sizeof *nest_walk_depths; d++) {
                size_t wn = strlen(nest_walks[w].wrap), en = strlen(nest_walks[w].end);
                char* text = malloc(128 + (size_t)nest_walk_depths[d] * (wn + en));
                if (!text) { *wrong = -1; break; }
                char* p = text + snprintf(text, 64, "%s", nest_heads[h][0]);
                for (int i = 0; i < nest_walk_depths[d]; i++, p += wn) memcpy(p, nest_walks[w].wrap, wn);
                p += snprintf(p, 40, "%s", nest_walks[w].in);
                for (int i = 0; i < nest_walk_depths[d]; i++, p += en) memcpy(p, nest_walks[w].end, en);
                snprintf(p, 40, "%s", nest_heads[h][1]);
                ray_t* r = ray_eval_str(text);
                free(text);
                bool in_select = h == 0 && strcmp(nest_walks[w].wrap, NEST_IN_WRAP) == 0;
                if (nest_walk_depths[d] == 5 && !NEST_SANITIZED && in_select) {
                    int got = nest_in_result(r);
                    if (got < 0 || (got == 0 && (arg->kb > 256 || !nest_pdt_kept()))) { nest_wrong_walk(arg, w, h, d, false, r); ++*wrong; }
                } else if (r && RAY_IS_ERR(r) && nest_walk_depths[d] == 5 && !NEST_SANITIZED && strcmp(ray_err_code(r), "limit") == 0) { nest_wrong_walk(arg, w, h, d, false, r); ++*wrong; }
                if (r && RAY_IS_ERR(r)) { ray_error_free(r); ray_clear_error_trace(); } else if (r) ray_release(r);
                if (nest_walk_depths[d] == 5 && !NEST_SANITIZED && in_select && arg->kb == 256) {
                    char shallow[96];
                    snprintf(shallow, sizeof shallow, "%s%s%s%s%s", nest_heads[0][0], nest_walks[w].wrap, nest_walks[w].in, nest_walks[w].end, nest_heads[0][1]);
                    ray_t* s = ray_eval_str(shallow);
                    if (nest_in_result(s) != 1) { nest_wrong_walk(arg, w, 0, d, true, s); ++*wrong; }
                    if (s && RAY_IS_ERR(s)) { ray_error_free(s); ray_clear_error_trace(); } else if (s) ray_release(s);
                }
            }
    nest_insert_check(wrong);
    nest_sibling_check(wrong);
    nest_effect_check(wrong);
    for (int n = 4; n < 1000; n += n < 160 ? 1 : 60) {
        char q[64];
        snprintf(q, sizeof q, "(%s %d)", nest_rec_ends[n % 3], n);
        ray_t* r = ray_eval_str(q);
        if (r && RAY_IS_ERR(r)) { if (strcmp(ray_err_code(r), "limit") != 0) { nest_wrong_rec(arg, n, r); ++*wrong; } ray_error_free(r); ray_clear_error_trace(); }
        else if (r) ray_release(r);
    }
    if (vm->raise_val) ray_release(vm->raise_val);
    if (vm->return_val) ray_release(vm->return_val);
    if (vm->trace) ray_release(vm->trace);
    __VM = NULL;
    free(vm);
    return NULL;
}
#endif
static test_result_t test_compile_nest_walks_small_stack(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    EVAL_OK("(set pdT (table [n k] (list [1 2 3] [1 1 2])))");
    EVAL_OK("(set pdB (table [n k] (list (til 70000) (% (til 70000) 7))))");
    EVAL_OK("(set V [1 2 3])");
    EVAL_OK("(set pdH (fn [x] 1 (+ x 0)))");
    EVAL_OK("(set pdC ((fn [n] (fn [x] (+ x n))) 0))");
    EVAL_OK("(set pdR (fn [m] (if (> m 0) (+ 0 (eval (list pdR (- m 1)))) (count (select {r: (sum n) from: pdB by: k})))))");
    EVAL_OK("(set pdRt (fn [m] (if (> m 0) (+ 0 (eval (list pdRt (- m 1)))) (count (select {r: (top n 3) from: pdT by: k where: (> n 1)})))))");
    EVAL_OK("(set pdRf (fn [m] (if (> m 0) (+ 0 (eval (list pdRf (- m 1)))) (count (select {r: (first n) s: (last n) from: pdB by: k where: (> n 9)})))))");
    static const size_t kb[] = { 256, 512, 1024 };
    for (size_t i = 0; i < sizeof kb / sizeof *kb; i++) {
#if defined(RAY_STACK_SANITIZED) || !defined(__OPTIMIZE__)
        if (kb[i] < 1024) continue;   /* one level of the evaluator takes most of it */
#endif
        pthread_attr_t attr; pthread_t worker; nest_walks_arg_t arg = { 0, (int)kb[i], "", "" };
        TEST_ASSERT_EQ_I(pthread_attr_init(&attr), 0);
        int rc = pthread_attr_setstacksize(&attr, kb[i] * 1024);
        if (!rc) rc = pthread_create(&worker, &attr, nest_walks_worker, &arg);
        pthread_attr_destroy(&attr);
        TEST_ASSERT_EQ_I(rc, 0);
        TEST_ASSERT_EQ_I(pthread_join(worker, NULL), 0);
        TEST_ASSERT_FMT(arg.wrong == 0, "%d wrong on a stack of %d KB, the first: %s", arg.wrong, (int)kb[i], arg.first);
    }
    /* what a query kept of the stack it gave back */
    EVAL_I64("(count (select {r: (+ n 1) from: pdT}))", 3);
    PASS();
#else
    SKIP("requires POSIX thread stack attributes");
#endif
}

/* Count all graphs for #3459 (the first PLAN_TOTALS queries), and those
 * already built when the first output runs for shapes that still need to
 * plan ahead.  The second has a head a rewrite gives as a builtin. */
#if defined(DEBUG) && defined(__OPTIMIZE__) && !defined(RAY_STACK_SANITIZED) && !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
static const char* const plan_queries[] = {
    "(update {a: (set mark 7) r: (+ n 1) from: pdI})",
    "(update {a: (count (insert 'pdJ (list 9))) r: (+ n 1) from: pdI})",
    "(update {a: (set mark (pdGraphs 7)) r: (+ n 1) from: pdI})",
    "(update {a: (set mark (pdGraphs 7)) r: "
    "(+ 1 (+ 1 (+ 1 (+ 1 (+ 1 (+ 1 (+ 1 (+ 1 "
    "(+ 1 (+ 1 (+ 1 (+ 1 (+ 1 (+ 1 (+ 1 (+ 1 (+ 1 n))))))))))))))))) from: pdI})",
    "(update {a: (set mark (pdGraphs 7)) r: (pdHelper n) from: pdI})",
    "(update {a: (set mark (pdGraphs 7)) r: (map pdHelper n) from: pdI})",
    "(update {a: (set mark (pdGraphs 7)) r: (count (select {n: n from: pdI})) from: pdI})",
    "(update {a: (set mark (pdGraphs 7)) r: (count (update {v: n from: pdI})) from: pdI})",
};
enum { PLAN_QUERIES = sizeof plan_queries / sizeof *plan_queries, PLAN_TOTALS = 2 };
static ray_t* plan_graphs(ray_t* x) {
    (void)x;
    return ray_i64(ray_graph_new_calls_for_test);
}

static void* plan_worker(void* out) {
    int64_t* counts = out;
    ray_vm_t* vm = malloc(sizeof *vm);
    if (!vm) return out;
    ray_vm_init(vm, -1);
    __VM = vm;
    for (int i = 0; i < PLAN_QUERIES; i++) {
        ray_graph_new_calls_for_test = 0;
        ray_t* r = ray_eval_str(plan_queries[i]);
        if (!r || RAY_IS_ERR(r)) {
            if (r) ray_error_free(r);
            break;
        }
        ray_release(r);
        ray_t* mark = ray_env_get(ray_sym_intern("mark", 4));
        if (!mark || mark->type != -RAY_I64 || (i == 0 && mark->i64 != 7)) break;
        counts[i] = i >= PLAN_TOTALS ? mark->i64 : ray_graph_new_calls_for_test;
    }
    if (vm->raise_val) ray_release(vm->raise_val);
    if (vm->return_val) ray_release(vm->return_val);
    if (vm->trace) ray_release(vm->trace);
    __VM = NULL;
    free(vm);
    return NULL;
}
#endif

static test_result_t test_compile_update_plan_graphs(void) {
#if defined(DEBUG) && defined(__OPTIMIZE__) && !defined(RAY_STACK_SANITIZED) && !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    EVAL_OK("(set pdI (table [n k] (list [1 2 3] [1 1 2])))");
    EVAL_OK("(set pdHelper (fn [x] (+ x 1)))");
    EVAL_OK("(set pdJ (table [n] (list [1])))");
    ray_t* fn = ray_fn_unary("pdGraphs", 0, plan_graphs);
    TEST_ASSERT(fn && !RAY_IS_ERR(fn), "pdGraphs allocation failed");
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("pdGraphs", 8), fn), RAY_OK);
    ray_release(fn);
    int64_t counts[2][PLAN_QUERIES];
    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < PLAN_QUERIES; j++) counts[i][j] = -1;
        pthread_attr_t attr;
        pthread_t worker;
        TEST_ASSERT_EQ_I(pthread_attr_init(&attr), 0);
        int rc = pthread_attr_setstacksize(&attr, i ? 512 << 10 : 8 << 20);
        if (!rc) rc = pthread_create(&worker, &attr, plan_worker, counts[i]);
        pthread_attr_destroy(&attr);
        TEST_ASSERT_EQ_I(rc, 0);
        TEST_ASSERT_EQ_I(pthread_join(worker, NULL), 0);
        for (int j = 0; j < PLAN_QUERIES; j++)
            TEST_ASSERT_FMT(counts[i][j] >= 0, "plan query %d failed on stack %d", j, i);
    }
    TEST_ASSERT_EQ_I(counts[0][0], 2);
    TEST_ASSERT_EQ_I(counts[1][0], counts[0][0]);
    TEST_ASSERT_EQ_I(counts[1][1], counts[0][1]);
    TEST_ASSERT_EQ_I(counts[1][2], counts[0][2]);
    for (int j = 3; j < PLAN_QUERIES; j++)
        TEST_ASSERT_FMT(counts[1][j] > counts[0][j], "plan query %d did not plan before set", j);
    PASS();
#else
    SKIP("requires optimized unsanitized DEBUG build and POSIX thread stack attributes");
#endif
}

/* An `if` whose taken arm is a vector of another length than the rows,
 * under many `if`s, deep, or at the end of a long chain, on stacks of 256 KB
 * to 2 MB (#3478): the query raises length, or limit when the stack is too
 * short for the walk that registers the `if`s, and never answers with the arm handed to each row that takes it,
 * a list column. */
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
typedef struct { ray_t* ast; int got; char code[16]; } rowif_stack_arg_t;
static void* rowif_stack_worker(void* out) {
    rowif_stack_arg_t* arg = out;
    ray_vm_t* vm = malloc(sizeof *vm);
    if (!vm) { arg->got = -1; return NULL; }
    ray_vm_init(vm, -1);
    __VM = vm;
    ray_t* r = ray_eval(arg->ast);
    /* 0: length or limit,
     * 1: an answer, 2: another error */
    if (r && RAY_IS_ERR(r)) {
        const char* c = ray_err_code(r);
        snprintf(arg->code, sizeof arg->code, "%.15s", c);
        arg->got = (strcmp(c, "length") == 0 || strcmp(c, "limit") == 0) ? 0 : 2;
        ray_error_free(r);
    } else {
        arg->got = 1;
        if (r) ray_release(r);
    }
    if (vm->raise_val) ray_release(vm->raise_val);
    if (vm->return_val) ray_release(vm->return_val);
    if (vm->trace) ray_release(vm->trace);
    __VM = NULL;
    free(vm);
    /* Hand the heap to the next worker: hundreds of exiting threads must
     * not each leave one behind for later heap tests to count. */
    ray_heap_abandon();
    return NULL;
}
#endif
static test_result_t test_compile_rowif_registry_small_stack(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    EVAL_OK("(set rsT (table [v] (list [0 1 2 3 4])))");
    EVAL_OK("(set rsG (fn [x] x (let y 1) (> x y)))");
    /* the inner `if`, rows 2 to 4 take [1 2], under 16, 33 and 63 levels
     * of (+ 0 ...), under 40 outer `if`s, and a chain of 40 pairs */
    static const int depths[] = { 16, 33, 63 };
    enum { NQ = 2 * 5, QCAP = 4096 };
    char* qs = malloc((size_t)NQ * QCAP);
    TEST_ASSERT_NOT_NULL(qs);
    int nq = 0;
    for (int h = 0; h < 2; h++) {
        const char* head = h ? "update" : "select";
        for (size_t d = 0; d < sizeof depths / sizeof *depths; d++) {
            char* q = qs + (size_t)nq++ * QCAP;
            int o = snprintf(q, QCAP, "(%s {n: ", head);
            for (int i = 0; i < depths[d]; i++) o += snprintf(q + o, QCAP - o, "(+ 0 ");
            o += snprintf(q + o, QCAP - o, "(if (rsG v) [1 2] 0)");
            for (int i = 0; i < depths[d]; i++) o += snprintf(q + o, QCAP - o, ")");
            snprintf(q + o, QCAP - o, " from: rsT})");
        }
        char* q = qs + (size_t)nq++ * QCAP;
        int o = snprintf(q, QCAP, "(%s {n: ", head);
        for (int i = 0; i < 40; i++) o += snprintf(q + o, QCAP - o, "(+ (if (rsG (+ v %d)) 0 [1 2]) ", 100 + i);
        o += snprintf(q + o, QCAP - o, "(if (rsG v) [1 2] 0)");
        for (int i = 0; i < 40; i++) o += snprintf(q + o, QCAP - o, ")");
        snprintf(q + o, QCAP - o, " from: rsT})");
        q = qs + (size_t)nq++ * QCAP;
        o = snprintf(q, QCAP, "(%s {n: (if", head);
        for (int i = 0; i < 40; i++) o += snprintf(q + o, QCAP - o, " (rsG (- v %d)) 0", 100 + i);
        snprintf(q + o, QCAP - o, " (rsG v) [1 2] 0) from: rsT})");
    }
#if defined(RAY_STACK_SANITIZED) || !defined(__OPTIMIZE__)
    enum { KB_LO = 512, KB_HI = 2048, KB_STEP = 64 };
#else
    /* From 256 KB, as nest_walks_small_stack: glibc carves the static TLS
     * (about 100 KB here) out of the thread's stack, and below that the
     * planner's own walks, which take no part in this, run out first. */
    enum { KB_LO = 256, KB_HI = 1024, KB_STEP = 32 };
#endif
    int wrong = 0;
    char first[200] = "";
    for (int k = 0; k < nq; k++) {
        /* Measure the query's stack, independently of the parser's. */
        const char* q = qs + (size_t)k * QCAP;
        ray_t* ast = ray_parse(q);
        TEST_ASSERT_TRUE(ast && !RAY_IS_ERR(ast));
        for (int kb = KB_LO; kb <= KB_HI; kb += KB_STEP) {
            rowif_stack_arg_t arg = { ast, -3, "" };
            pthread_attr_t attr; pthread_t worker;
            int rc = pthread_attr_init(&attr);
            if (rc) { ray_release(ast); free(qs); FAILF("cannot initialize attributes for %d KB", kb); }
            rc = pthread_attr_setstacksize(&attr, (size_t)kb * 1024);
            if (!rc) rc = pthread_create(&worker, &attr, rowif_stack_worker, &arg);
            pthread_attr_destroy(&attr);
            if (!rc) rc = pthread_join(worker, NULL);
            if (rc) { ray_release(ast); free(qs); FAILF("cannot run a thread of %d KB", kb); }
            if (arg.got != 0 && wrong++ == 0)
                snprintf(first, sizeof first, "query %d on %d KB: %s %.15s: %.100s", k, kb,
                         arg.got == 1 ? "an answer" : arg.got == 2 ? "error" : "no result", arg.code, q);
        }
        ray_release(ast);
    }
    free(qs);
    TEST_ASSERT_FMT(wrong == 0, "%d wrong, the first: %s", wrong, first);
    PASS();
#else
    SKIP("requires POSIX thread stack attributes");
#endif
}

/* The effect and sibling heads above, as the first queries of a fresh
 * process (#3455): each stack size and head in a child of its own, which
 * runs the head at every depth from 16 to 56 on a thread of that stack.  A
 * query that raises limit has run none of its insert, one that answers has
 * run it once.  Whether planning the deep output fits is asked before the
 * insert runs (query_plan_first), by planning it (in an optimized build a
 * hoisted `do` is left to query_plan_short's estimate), so the answer does
 * not hang on what an earlier query in the process planned.  Every wrong
 * case goes to stderr; the child writes the first to the file it is given
 * and exits with how many it met. */
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
#if defined(RAY_STACK_SANITIZED) || !defined(__OPTIMIZE__)
enum { EFFECT_COLD_KB_LO = 768, EFFECT_COLD_KB_HI = 1280 };
#else
enum { EFFECT_COLD_KB_LO = 160, EFFECT_COLD_KB_HI = 672 };
#endif
enum { EFFECT_COLD_KB_STEP = 16, EFFECT_COLD_DEPTH_LO = 16, EFFECT_COLD_DEPTH_HI = 56 };
typedef struct { int head; int kb; int wrong; char first[256]; } effect_cold_arg_t;
static void* effect_cold_worker(void* out) {
    effect_cold_arg_t* arg = out;
    ray_vm_t* vm = malloc(sizeof *vm);
    if (!vm) { arg->wrong = -1; return NULL; }
    ray_vm_init(vm, -1);
    __VM = vm;
    int h = arg->head;
    const char* const* head = h < 2 ? nest_effect_heads[h] : nest_sibling_heads[h - 2];
    const char* in = h < 2 ? "n" : "(if (> (reverse n) 2) 1 0)";
    for (int n = EFFECT_COLD_DEPTH_LO; n <= EFFECT_COLD_DEPTH_HI; n++) {
        ray_t* s = ray_eval_str("(set pdI (table [n k] (list [1 2 3] [1 1 2])))");
        if (s && !RAY_IS_ERR(s)) ray_release(s);
        char* text = malloc(160 + (size_t)n * 6);
        if (!text) { arg->wrong = -1; break; }
        char* p = text + snprintf(text, 80, "%s", head[0]);
        for (int i = 0; i < n; i++, p += 5) memcpy(p, "(+ 0 ", 5);
        p += snprintf(p, 40, "%s", in);
        for (int i = 0; i < n; i++, p++) *p = ')';
        snprintf(p, 40, "%s", head[1]);
        ray_t* r = ray_eval_str(text);
        free(text);
        bool limit = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "limit") == 0, answer = r && !RAY_IS_ERR(r);
        if (r && RAY_IS_ERR(r)) { ray_error_free(r); ray_clear_error_trace(); } else if (r) ray_release(r);
        ray_t* c = ray_eval_str("(count pdI)");
        if (c && c->type == -RAY_I64 && ((limit && c->i64 != 3) || (answer && c->i64 != 4))) {
            char line[256];
            snprintf(line, sizeof line, "%s check, head %.64s, depth %d, %s, pdI %lld rows, a fresh process on a stack of %d KB",
                     h < 2 ? "effect" : "sibling", head[0], n, limit ? "limit" : "answer", (long long)c->i64, arg->kb);
            fprintf(stderr, "effect_limit_cold_process: wrong: %s\n", line);
            if (arg->wrong == 0) memcpy(arg->first, line, sizeof line);
            arg->wrong++;
        }
        if (c && !RAY_IS_ERR(c)) ray_release(c);
    }
    if (vm->raise_val) ray_release(vm->raise_val);
    if (vm->return_val) ray_release(vm->return_val);
    if (vm->trace) ray_release(vm->trace);
    __VM = NULL;
    free(vm);
    return NULL;
}
#endif
/* --child compile/effect_limit_cold KB HEAD FILE: 0, the wrong cases met
 * (at most 100), or 120 and up when it could not run them */
#if !defined(_WIN32)
int compile_child_effect_limit_cold(int argc, char** argv) {
#if defined(RAY_OS_WINDOWS) || defined(RAY_OS_WASM)
    (void)argc; (void)argv;
    return 126;
#else
    if (argc != 3) return 120;
    effect_cold_arg_t arg = { atoi(argv[1]), atoi(argv[0]), 0, "" };
    if (arg.head < 0 || arg.head > 3 || arg.kb <= 0) return 121;
    if (ray_runtime_create(0, NULL) == NULL) return 122;
    pthread_attr_t attr; pthread_t worker;
    if (pthread_attr_init(&attr) != 0) return 123;
    int rc = pthread_attr_setstacksize(&attr, (size_t)arg.kb * 1024);
    if (!rc) rc = pthread_create(&worker, &attr, effect_cold_worker, &arg);
    pthread_attr_destroy(&attr);
    if (rc || pthread_join(worker, NULL) != 0) return 124;
    if (arg.wrong < 0) return 125;
    if (arg.wrong) {
        FILE* f = fopen(argv[2], "w");
        if (f) { fputs(arg.first, f); fclose(f); }
    }
    return arg.wrong > 100 ? 100 : arg.wrong;
#endif
}
#endif
static test_result_t test_compile_effect_limit_cold_process(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    char path[512];
    TEST_PATHF(path, "%s", ray_test_tmp("/tmp/effect_limit_cold_first"));
    int wrong = 0;
    char first[256] = "";
    for (int kb = EFFECT_COLD_KB_LO; kb <= EFFECT_COLD_KB_HI; kb += EFFECT_COLD_KB_STEP)
        for (int h = 0; h < 4; h++) {
            char kbs[16], hs[4];
            snprintf(kbs, sizeof kbs, "%d", kb);
            snprintf(hs, sizeof hs, "%d", h);
            const char* args[] = { kbs, hs, path, NULL };
            remove(path);
            int rc = test_child_run("compile/effect_limit_cold", args);
            TEST_ASSERT_FMT(rc >= 0 && rc <= 100, "the child for head %d on a stack of %d KB: status %d", h, kb, rc);
            if (rc && !wrong) {
                FILE* f = fopen(path, "r");
                if (f) { if (!fgets(first, sizeof first, f)) first[0] = '\0'; fclose(f); }
            }
            wrong += rc;
        }
    remove(path);
    TEST_ASSERT_FMT(wrong == 0, "%d wrong, the first: %s", wrong, first);
    PASS();
#else
    SKIP("requires POSIX thread stack attributes and a child process");
#endif
}

/* The arithmetic over a free aggregate, (+ 0 (+ 0 ... (sum V))) N deep, as
 * the first query of a fresh process (#3505): its rewrite (agg_arith_rewrite)
 * and the count pass (count_atom_walk) take 7.9 and 8.7 KB a level on arm64
 * under clang ASan at -O0 and ran out of a 592-848 KB stack.  Each stack size
 * and depth in a child of its own, on a thread of exactly that stack: it
 * answers [6] or raises limit, never crashes. */
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
/* Under a sanitizer every 16 KB from 512 to 1024 KB, where the frames are
 * large enough to reach the walks' floor; elsewhere a few points, which
 * only show the answers are kept.  976 KB, the grid's one point in 972-984,
 * is left out under a sanitizer: on arm64 ASan the group's execution itself,
 * not a walk over the text, runs out of stack there (exec_group_run under
 * three nested ray_select_body frames, at 1 level deep as well), on the
 * base too: a separate fault. */
#if defined(RAY_STACK_SANITIZED)
enum { ARITH_COLD_KB_LO = 512, ARITH_COLD_KB_HI = 1024, ARITH_COLD_KB_STEP = 16, ARITH_COLD_KB_SKIP = 976 };
#else
enum { ARITH_COLD_KB_LO = 512, ARITH_COLD_KB_HI = 1024, ARITH_COLD_KB_STEP = 256, ARITH_COLD_KB_SKIP = 0 };
#endif
/* An optimized build without a sanitizer, besides: every KB from 128 to
 * 192, where the free-aggregate split's rewrite meets its stack check.  On
 * 133-140 KB (x86_64, arm64 clang -O3) the frame a new name took in
 * sym_intern_new, 9 KB for a dotted name's plan though the hidden ids have
 * no dot, ran past the margin that check leaves (#3645). */
#if !defined(RAY_STACK_SANITIZED) && defined(__OPTIMIZE__)
#define ARITH_COLD_SMALL 1
/* Under GCC -O1 (make test) 1 level deep on 170-174 KB, x86_64 and arm64,
 * the group's execution itself runs out of stack (expr_eval_morsel under
 * split_run's ray_select_body), with or without this fix: a separate fault,
 * left out with a margin, as 976 KB is above. */
#if defined(__GNUC__) && !defined(__clang__)
#define ARITH_COLD_SMALL_SKIP(kb, d) ((d) == 1 && (kb) >= 164 && (kb) <= 180)
#else
#define ARITH_COLD_SMALL_SKIP(kb, d) 0
#endif
#endif
typedef struct { int depth; int rc; } arith_cold_arg_t;
static void* arith_cold_worker(void* out) {
    arith_cold_arg_t* arg = out;
    ray_vm_t* vm = malloc(sizeof *vm);
    if (!vm) { arg->rc = 125; return NULL; }
    ray_vm_init(vm, -1);
    __VM = vm;
    arg->rc = 125;
    ray_t* s = ray_eval_str("(set pdT (table [n k] (list [1 2 3] [1 1 2])))");
    if (s && !RAY_IS_ERR(s)) ray_release(s);
    s = ray_eval_str("(set V [1 2 3])");
    if (s && !RAY_IS_ERR(s)) ray_release(s);
    char* text = malloc(80 + (size_t)arg->depth * 6);
    if (text) {
        char* p = text + snprintf(text, 40, "(at (select {r: ");
        for (int i = 0; i < arg->depth; i++, p += 5) memcpy(p, "(+ 0 ", 5);
        p += snprintf(p, 16, "(sum V)");
        for (int i = 0; i < arg->depth; i++, p++) *p = ')';
        snprintf(p, 40, " from: pdT}) 'r)");
        ray_t* r = ray_eval_str(text);
        free(text);
        if (r && RAY_IS_ERR(r)) {
            /* the parser's own refusal of the text for this stack, before
             * any query runs, is that limit too: met at 50 and 60 levels on
             * 512-640 KB on arm64 under ASan */
            const char* msg = ray_err_msg(r);
            bool parse_deep = strcmp(ray_err_code(r), "parse") == 0 && msg && strstr(msg, "for this thread's stack");
            arg->rc = strcmp(ray_err_code(r), "limit") == 0 ? 11 : parse_deep ? 14 : 12;
            if (arg->rc == 12) fprintf(stderr, "arith_nest_cold_process: depth %d: error %s: %.80s\n",
                                       arg->depth, ray_err_code(r), msg ? msg : "");
            ray_error_free(r);
            ray_clear_error_trace();
        } else if (r) {
            bool six = r->type == RAY_I64 && r->len == 1 && ((int64_t*)ray_data(r))[0] == 6;
            arg->rc = six ? 0 : 13;
            if (!six) fprintf(stderr, "arith_nest_cold_process: depth %d: type %d, %lld long, not [6]\n",
                              arg->depth, (int)r->type, (long long)r->len);
            ray_release(r);
        }
    }
    if (vm->raise_val) ray_release(vm->raise_val);
    if (vm->return_val) ray_release(vm->return_val);
    if (vm->trace) ray_release(vm->trace);
    __VM = NULL;
    free(vm);
    return NULL;
}
#endif
/* --child compile/arith_nest_cold KB DEPTH: 0 for [6], 11 for limit, 14 for
 * the parser's refusal for this stack (a limit as well), 12 for another
 * error, 13 for another answer, 120 and up when it could not run.  Not 1 for limit: that is how
 * ASan exits on a stack overflow. */
#if !defined(_WIN32)
int compile_child_arith_nest_cold(int argc, char** argv) {
#if defined(RAY_OS_WINDOWS) || defined(RAY_OS_WASM)
    (void)argc; (void)argv;
    return 126;
#else
    if (argc != 2) return 120;
    int kb = atoi(argv[0]);
    arith_cold_arg_t arg = { atoi(argv[1]), 0 };
    if (kb <= 0 || arg.depth <= 0) return 121;
    if (ray_runtime_create(0, NULL) == NULL) return 122;
    pthread_attr_t attr; pthread_t worker;
    if (pthread_attr_init(&attr) != 0) return 123;
    size_t bytes = (size_t)kb * 1024;
    int rc = pthread_attr_setstacksize(&attr, bytes);
    /* macOS takes only whole pages (16 KB on arm64): the next one up */
    long page = sysconf(_SC_PAGESIZE);
    if (rc == EINVAL && page > 0) rc = pthread_attr_setstacksize(&attr, (bytes + (size_t)page - 1) / (size_t)page * (size_t)page);
    if (!rc) rc = pthread_create(&worker, &attr, arith_cold_worker, &arg);
    pthread_attr_destroy(&attr);
    if (rc || pthread_join(worker, NULL) != 0) return 124;
    return arg.rc;
#endif
}
#endif
static test_result_t test_compile_arith_nest_cold_process(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    static const int depth[] = { 30, 40, 50, 60 };
    for (int kb = ARITH_COLD_KB_LO; kb <= ARITH_COLD_KB_HI; kb += ARITH_COLD_KB_STEP) {
        if (kb == ARITH_COLD_KB_SKIP) continue;
        for (size_t d = 0; d < sizeof depth / sizeof depth[0]; d++) {
            char kbs[16], ds[16];
            snprintf(kbs, sizeof kbs, "%d", kb);
            snprintf(ds, sizeof ds, "%d", depth[d]);
            const char* args[] = { kbs, ds, NULL };
            int rc = test_child_run("compile/arith_nest_cold", args);
            TEST_ASSERT_FMT(rc == 0 || rc == 11 || rc == 14,
                            "depth %d, a fresh process on a stack of %d KB: status %d (0 [6], 11 limit, 14 parse limit)",
                            depth[d], kb, rc);
        }
    }
#if defined(ARITH_COLD_SMALL)
    static const int small_depth[] = { 1, 20, 30, 60 };
    for (int kb = 128; kb <= 192; kb++) {
        for (size_t d = 0; d < sizeof small_depth / sizeof small_depth[0]; d++) {
            if (ARITH_COLD_SMALL_SKIP(kb, small_depth[d])) continue;
            char kbs[16], ds[16];
            snprintf(kbs, sizeof kbs, "%d", kb);
            snprintf(ds, sizeof ds, "%d", small_depth[d]);
            const char* args[] = { kbs, ds, NULL };
            int rc = test_child_run("compile/arith_nest_cold", args);
            TEST_ASSERT_FMT(rc == 0 || rc == 11 || rc == 14,
                            "depth %d, a fresh process on a stack of %d KB: status %d (0 [6], 11 limit, 14 parse limit)",
                            small_depth[d], kb, rc);
        }
    }
#endif
    PASS();
#else
    SKIP("requires POSIX thread stack attributes and a child process");
#endif
}

/* Four more shapes of a select with an effect (#3464), each the first query
 * of a fresh process on a thread of KB, at every depth from 0 to 40 (the
 * where: one at depth 0): a deep by: key beside the effect output, an effect
 * output itself deep, a nested select in an effect-free output, and an
 * effect in where:.  The engine's own room is not all free on a short
 * stack, and the planner reaches a by: key, a deep argument of the effect
 * output or a nested select only after the insert ran.  A query that
 * raises limit has run none of its insert, one that answers has run it
 * once; in an optimized build, from 512 KB up, the shallowest answers. */
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
#if defined(RAY_STACK_SANITIZED) || !defined(__OPTIMIZE__)
enum { EFFECT_SHAPE_KB_LO = 640, EFFECT_SHAPE_KB_HI = 1600, EFFECT_SHAPE_KB_STEP = 32, EFFECT_SHAPE_ANSWER_KB = 0 };
#else
enum { EFFECT_SHAPE_KB_LO = 128, EFFECT_SHAPE_KB_HI = 672, EFFECT_SHAPE_KB_STEP = 16, EFFECT_SHAPE_ANSWER_KB = 512 };
#endif
enum { EFFECT_SHAPE_DEPTH_HI = 40 };
/* head, the deep expression's innermost form, tail */
static const char* const effect_shapes[][3] = {
    { "(select {a: (count (insert 'pdI (list 9 9))) r: (sum n) from: pdI by: ", "k", "})" },
    { "(select {a: (+ (count (insert 'pdI (list 9 9))) ", "n", ") from: pdI})" },
    { "(select {a: (count (insert 'pdI (list 9 9))) r: (count (select {z: ", "n", " from: pdI})) from: pdI})" },
    { "(select {r: n from: pdI where: (> (count (insert 'pdI (list 9 9))) ", "0", ")})" },
};
enum { EFFECT_SHAPES_N = sizeof effect_shapes / sizeof *effect_shapes };
static void* effect_shape_worker(void* out) {
    effect_cold_arg_t* arg = out;
    ray_vm_t* vm = malloc(sizeof *vm);
    if (!vm) { arg->wrong = -1; return NULL; }
    ray_vm_init(vm, -1);
    __VM = vm;
    const char* const* shape = effect_shapes[arg->head];
    int hi = arg->head == 3 ? 0 : EFFECT_SHAPE_DEPTH_HI;
    for (int n = 0; n <= hi; n++) {
        ray_t* s = ray_eval_str("(set pdI (table [n k] (list [1 2 3] [1 1 2])))");
        if (s && !RAY_IS_ERR(s)) ray_release(s);
        char* text = malloc(200 + (size_t)n * 6);
        if (!text) { arg->wrong = -1; break; }
        char* p = text + snprintf(text, 120, "%s", shape[0]);
        for (int i = 0; i < n; i++, p += 5) memcpy(p, "(+ 0 ", 5);
        p += snprintf(p, 8, "%s", shape[1]);
        for (int i = 0; i < n; i++, p++) *p = ')';
        snprintf(p, 40, "%s", shape[2]);
        ray_t* r = ray_eval_str(text);
        free(text);
        bool limit = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "limit") == 0, answer = r && !RAY_IS_ERR(r);
        if (r && RAY_IS_ERR(r)) { ray_error_free(r); ray_clear_error_trace(); } else if (r) ray_release(r);
        ray_t* c = ray_eval_str("(count pdI)");
        bool refused = EFFECT_SHAPE_ANSWER_KB > 0 && arg->kb >= EFFECT_SHAPE_ANSWER_KB && n == 0 && !answer;
        if (c && c->type == -RAY_I64 && ((limit && c->i64 != 3) || (answer && c->i64 != 4) || refused)) {
            char line[256];
            snprintf(line, sizeof line, "shape %d, depth %d, %s, pdI %lld rows, a fresh process on a stack of %d KB",
                     arg->head, n, limit ? "limit" : answer ? "answer" : "another error", (long long)c->i64, arg->kb);
            fprintf(stderr, "effect_shapes_cold_process: wrong: %s\n", line);
            if (arg->wrong == 0) memcpy(arg->first, line, sizeof line);
            arg->wrong++;
        }
        if (c && !RAY_IS_ERR(c)) ray_release(c);
    }
    if (vm->raise_val) ray_release(vm->raise_val);
    if (vm->return_val) ray_release(vm->return_val);
    if (vm->trace) ray_release(vm->trace);
    __VM = NULL;
    free(vm);
    return NULL;
}
#endif
/* --child compile/effect_shapes_cold KB SHAPE FILE: as compile/effect_limit_cold */
#if !defined(_WIN32)
int compile_child_effect_shapes_cold(int argc, char** argv) {
#if defined(RAY_OS_WINDOWS) || defined(RAY_OS_WASM)
    (void)argc; (void)argv;
    return 126;
#else
    if (argc != 3) return 120;
    effect_cold_arg_t arg = { atoi(argv[1]), atoi(argv[0]), 0, "" };
    if (arg.head < 0 || arg.head >= EFFECT_SHAPES_N || arg.kb <= 0) return 121;
    if (ray_runtime_create(0, NULL) == NULL) return 122;
    pthread_attr_t attr; pthread_t worker;
    if (pthread_attr_init(&attr) != 0) return 123;
    int rc = pthread_attr_setstacksize(&attr, (size_t)arg.kb * 1024);
    if (!rc) rc = pthread_create(&worker, &attr, effect_shape_worker, &arg);
    pthread_attr_destroy(&attr);
    if (rc || pthread_join(worker, NULL) != 0) return 124;
    if (arg.wrong < 0) return 125;
    if (arg.wrong) {
        FILE* f = fopen(argv[2], "w");
        if (f) { fputs(arg.first, f); fclose(f); }
    }
    return arg.wrong > 100 ? 100 : arg.wrong;
#endif
}
#endif
static test_result_t test_compile_effect_shapes_cold_process(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    char path[512];
    TEST_PATHF(path, "%s", ray_test_tmp("/tmp/effect_shapes_cold_first"));
    int wrong = 0;
    char first[256] = "";
    for (int kb = EFFECT_SHAPE_KB_LO; kb <= EFFECT_SHAPE_KB_HI; kb += EFFECT_SHAPE_KB_STEP)
        for (int h = 0; h < EFFECT_SHAPES_N; h++) {
            char kbs[16], hs[4];
            snprintf(kbs, sizeof kbs, "%d", kb);
            snprintf(hs, sizeof hs, "%d", h);
            const char* args[] = { kbs, hs, path, NULL };
            remove(path);
            int rc = test_child_run("compile/effect_shapes_cold", args);
            TEST_ASSERT_FMT(rc >= 0 && rc <= 100, "the child for shape %d on a stack of %d KB: status %d", h, kb, rc);
            if (rc && !wrong) {
                FILE* f = fopen(path, "r");
                if (f) { if (!fgets(first, sizeof first, f)) first[0] = '\0'; fclose(f); }
            }
            wrong += rc;
        }
    remove(path);
    TEST_ASSERT_FMT(wrong == 0, "%d wrong, the first: %s", wrong, first);
    PASS();
#else
    SKIP("requires POSIX thread stack attributes and a child process");
#endif
}

/* ════════════════════════════════════════════════════════════════════
 * 29a'. helpers inside each other, each with 900 nested calls in its body
 *     (#2315): the query's own text is one call deep.  It answers or raises
 *     limit on the main thread, and raises limit on a 1 MB thread.
 * ════════════════════════════════════════════════════════════════════ */
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
enum { PDEEP_LEVELS = 900, PDEEP_HELPERS = 5 };
static const plan_depth_q_t plan_deep_qs[] = {
    { "(at (select {r: (pdE2 ", "", ") from: pdT}) 'r)", { 1, 2, 3 } },
    { "(at (select {r: (pdE3 ", "", ") from: pdT}) 'r)", { 1, 2, 3 } },
    { "(at (select {r: (pdE5 ", "", ") from: pdT}) 'r)", { 1, 2, 3 } },
    { "(at (select {r: n from: pdT where: (> (pdE3 ", "", ") 0)}) 'r)", { 1, 2, 3 } },
    { "(at (select {r: (+ 1 (sum (pdE3 ", "", "))) from: pdT by: k}) 'r)", { 2, 3, 4 } },
    { "(at (update {r: (pdE3 ", "", ") from: pdT}) 'r)", { 1, 2, 3 } },
    { "(at (update {r: (pdE5 ", "", ") from: pdT where: (> n 0)}) 'r)", { 1, 2, 3 } },
};
enum { PDEEP_N = sizeof plan_deep_qs / sizeof *plan_deep_qs };
static bool plan_deep_define(void) {
    size_t cap = PDEEP_LEVELS * 6 + 64;
    char* text = malloc(cap);
    if (!text) return false;
    bool ok = true;
    for (int h = 1; ok && h <= PDEEP_HELPERS; h++) {
        char* p = text + snprintf(text, cap, "(set pdE%d (fn [x] ", h);
        for (int i = 0; i < PDEEP_LEVELS; i++, p += 5) memcpy(p, "(+ 0 ", 5);
        size_t room = cap - (size_t)(p - text);
        p += h == 1 ? snprintf(p, room, "x") : snprintf(p, room, "(pdE%d x)", h - 1);
        memset(p, ')', PDEEP_LEVELS + 2);
        p[PDEEP_LEVELS + 2] = '\0';
        ray_t* r = ray_eval_str(text);
        ok = r && !RAY_IS_ERR(r);
        if (ok) ray_release(r); else ray_error_free(r);
    }
    free(text);
    return ok;
}
static void* plan_deep_worker(void* out) {
    int* got = out;
    ray_vm_t* vm = malloc(sizeof *vm);
    if (!vm) return NULL;
    ray_vm_init(vm, -1);
    __VM = vm;
    for (int k = 0; k < PDEEP_N; k++) got[k] = plan_depth_run(&plan_deep_qs[k], 0);
    if (vm->raise_val) ray_release(vm->raise_val);
    if (vm->return_val) ray_release(vm->return_val);
    if (vm->trace) ray_release(vm->trace);
    __VM = NULL;
    free(vm);
    return NULL;
}
#endif
static test_result_t test_compile_plan_depth_helpers(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    EVAL_OK("(set pdT (table [n k] (list [1 2 3] [1 2 3])))");
    TEST_ASSERT_TRUE(plan_deep_define());
    for (int k = 0; k < PDEEP_N; k++)
        TEST_ASSERT_FMT(plan_depth_run(&plan_deep_qs[k], 0) >= 0, "query %d neither answers nor raises limit", k);
    pthread_attr_t attr; pthread_t worker; int got[PDEEP_N];
    for (int k = 0; k < PDEEP_N; k++) got[k] = -1;
    TEST_ASSERT_EQ_I(pthread_attr_init(&attr), 0);
    int rc = pthread_attr_setstacksize(&attr, 1024 * 1024);
    if (!rc) rc = pthread_create(&worker, &attr, plan_deep_worker, got);
    pthread_attr_destroy(&attr);
    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_EQ_I(pthread_join(worker, NULL), 0);
    for (int k = 0; k < PDEEP_N; k++) TEST_ASSERT_FMT(got[k] == 0, "query %d on a 1 MB stack: %d", k, got[k]);
    EVAL_I64("(count (select {r: (+ n 1) from: pdT}))", 3);
    PASS();
#else
    SKIP("requires POSIX thread stack attributes");
#endif
}

/* ════════════════════════════════════════════════════════════════════
 * 29a. nested calls of a helper that reads its parameter several times,
 *     over a free vector (#2729): the planner shares the argument the
 *     inlined calls hold when every vector in the text is a global one of
 *     one length, so a level adds a few nodes, not four times the plan
 *     below it (6 levels over N held 9,556 nodes).  A column beside the vector,
 *     (+ v N), is still copied: what it answers is not settled.
 * ════════════════════════════════════════════════════════════════════ */
#ifdef DEBUG
/* The most nodes a plan of the query held; the query's answer is ignored. */
static uint32_t nested_vec_plan_nodes(const char* query, const char* arg, int levels) {
    char e[512], q[1024];
    int n = 0;
    for (int i = 0; i < levels; i++) n += snprintf(e + n, sizeof e - (size_t)n, "(nvG ");
    n += snprintf(e + n, sizeof e - (size_t)n, "%s", arg);
    for (int i = 0; i < levels; i++) n += snprintf(e + n, sizeof e - (size_t)n, ")");
    snprintf(q, sizeof q, query, e);
    ray_graph_nodes_peak_for_test = 0;
    ray_t* r = ray_eval_str(q);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return ray_graph_nodes_peak_for_test;
}
#endif
static test_result_t test_compile_nested_helper_vector_plan_linear(void) {
#ifdef DEBUG
    EVAL_OK("(set nvU (table [v w k] (list [1 2 3] [10 20 30] [0 0 1])))");
    EVAL_OK("(set nvN [4 5 6])");
    EVAL_OK("(set nvG (fn [x] (if (> x 1) (+ x x) x)))");
    static const char* const qs[] = {
        "(update {r: %s from: nvU by: k})",
        "(select {r: (sum %s) from: nvU by: k})",
    };
    for (size_t k = 0; k < sizeof qs / sizeof *qs; k++) {
        uint32_t c[15] = {0};
        for (int l = 5; l <= 14; l++) c[l] = nested_vec_plan_nodes(qs[k], "nvN", l);
        /* a level adds a few nodes at most: dev 17bf53d6c held 2,388 at 5
         * levels and four times as many each level on, 2,446,676 at 10
         * (the update); the grouped select's plans hold about 1,300 to 1,650
         * at 5 to 12 levels.  At 13 the inliner writes the inner 12 in place
         * and leaves the outer call (its depth bound), and the plan, which
         * did not share a text with a helper call in it, went past its
         * 4,194,304-node limit; from 14 it writes none in place. */
        TEST_ASSERT_FMT(c[5] > 0 && c[5] < 2000, "query %zu: %u nodes at 5 levels", k, c[5]);
        for (int l = 6; l <= 14; l++) {
            TEST_ASSERT_FMT(c[l] < 4096, "query %zu: %u nodes at %d levels", k, c[l], l);
            if (l <= 13)
                TEST_ASSERT_FMT(c[l] <= c[l - 1] + 256, "query %zu: %u nodes at %d levels, %u at %d", k, c[l], l, c[l - 1], l - 1);
        }
    }
    PASS();
#else
    SKIP("requires the DEBUG plan-size seam");
#endif
}

/* ════════════════════════════════════════════════════════════════════
 * 29a'. the same text where the update evaluates it for each group
 *     (#2729): at 12 levels over N the update's length check sends it to
 *     the select's per-group pass, which read the inlined text as a tree,
 *     a helper's argument once per read at every level.  Its forms are
 *     now evaluated once a group, and no form is reused across groups.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_nested_helper_group_eval_linear(void) {
#ifdef DEBUG
    EVAL_OK("(set nvU (table [v w k] (list [1 2 3] [10 20 30] [0 0 1])))");
    EVAL_OK("(set nvN [4 5 6])");
    EVAL_OK("(set nvG (fn [x] (if (> x 1) (+ x x) x)))");
    /* at 13 levels the outer call is left a call (the inliner's depth
     * bound) over the 12 written in place, and the pass read the text as a
     * tree: a text with a helper call in it was not given its shares */
    for (int levels = 12; levels <= 13; levels++) {
        char e[512];
        int n = 0;
        for (int i = 0; i < levels; i++) n += snprintf(e + n, sizeof e - (size_t)n, "(nvG ");
        n += snprintf(e + n, sizeof e - (size_t)n, "nvN");
        for (int i = 0; i < levels; i++) n += snprintf(e + n, sizeof e - (size_t)n, ")");
        char q[1024];
        snprintf(q, sizeof q, "(update {r: %s from: nvU by: k})", e);
        ray_eval_lists_for_test = 0;
        ray_t* r = ray_eval_str(q);
        uint64_t lists = ray_eval_lists_for_test;
        TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
        TEST_ASSERT_STR_EQ(ray_err_code(r), "length");
        ray_error_free(r);
        /* read as a tree, each group evaluated 4^levels calls */
        TEST_ASSERT_FMT(lists < 100000, "%llu lists evaluated at %d levels", (unsigned long long)lists, levels);
    }
    PASS();
#else
    SKIP("requires the DEBUG evaluation counter");
#endif
}

/* ════════════════════════════════════════════════════════════════════
 * 29a''. the same text under where: (#2729): from 12 levels over (+ v N)
 *     the kept rows fail the length check, and the update looks for the
 *     vectors the text reads as rows (row_globals_walk).  It met the shared
 *     argument once per read at every level and typed the arms of each if
 *     met there as often (each a compile and a run): about 18 million
 *     visits and 2.8 million arms at 12 to 14 levels, 3 s.  It walks each
 *     shared form once now, a few more visits a level.
 * ════════════════════════════════════════════════════════════════════ */
#ifdef DEBUG
/* The visits of row_globals_walk and the arms it typed in the update
 * `query` of nvG nested `levels` deep over `arg`; its code into `code`. */
static void nested_where_walk(const char* query, const char* arg, int levels,
                              uint64_t* visits, uint64_t* arms, const char** code) {
    char e[512], q[1024];
    int n = 0;
    for (int i = 0; i < levels; i++) n += snprintf(e + n, sizeof e - (size_t)n, "(nvG ");
    n += snprintf(e + n, sizeof e - (size_t)n, "%s", arg);
    for (int i = 0; i < levels; i++) n += snprintf(e + n, sizeof e - (size_t)n, ")");
    snprintf(q, sizeof q, query, e);
    ray_row_globals_visits_for_test = ray_row_globals_arm_types_for_test = 0;
    ray_t* r = ray_eval_str(q);
    *visits = ray_row_globals_visits_for_test;
    *arms = ray_row_globals_arm_types_for_test;
    *code = r && RAY_IS_ERR(r) && ray_err_code(r) && !strcmp(ray_err_code(r), "length") ? "length" : "other";
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
}
#endif
static test_result_t test_compile_nested_helper_where_walk_linear(void) {
#ifdef DEBUG
    EVAL_OK("(set nvU (table [v w k] (list [1 2 3] [10 20 30] [0 0 1])))");
    EVAL_OK("(set nvN [4 5 6])");
    EVAL_OK("(set nvG (fn [x] (if (> x 1) (+ x x) x)))");
    /* a call the inliner leaves: the walk runs at every depth */
    EVAL_OK("(set nvQ (fn [x] (first (enlist x))))");
    uint64_t visits[15] = {0}, arms[15] = {0};
    const char* code;
    /* dev c49f7dfcb: 4,438 visits and 682 arms at 5 levels, four times as
     * many each level on, 283,990 and 43,690 at 8 (and 4,543,830 and
     * 699,050 at 10) */
    for (int l = 5; l <= 8; l++) {
        nested_where_walk("(update {r: (nvQ %s) from: nvU where: (> v 1)})", "(+ v nvN)", l,
                          &visits[l], &arms[l], &code);
        TEST_ASSERT_STR_EQ(code, "length");
        TEST_ASSERT_FMT(visits[l] > 0, "no visit at %d levels", l);
        if (l == 5) continue;
        TEST_ASSERT_FMT(visits[l] <= visits[l - 1] + 256, "%llu visits at %d levels, %llu at %d",
                        (unsigned long long)visits[l], l, (unsigned long long)visits[l - 1], l - 1);
        TEST_ASSERT_FMT(arms[l] <= arms[l - 1] + 64, "%llu arms typed at %d levels, %llu at %d",
                        (unsigned long long)arms[l], l, (unsigned long long)arms[l - 1], l - 1);
    }
    /* the issue's query: the walk ran from 12 levels, where dev made
     * 18,175,317 visits and typed 2,796,202 arms (3 s), the same at 13 and
     * 14 (the inliner wrote 12 levels in place).  The text is kept as
     * written there now and answers as the helper called (#2729). */
    for (int l = 10; l <= 14; l++) {
        nested_where_walk("(update {r: %s from: nvU where: (> v 1)})", "(+ v nvN)", l,
                          &visits[l], &arms[l], &code);
        if (l >= 12) TEST_ASSERT_STR_EQ(code, "other");
        TEST_ASSERT_FMT(visits[l] < 4096 && arms[l] < 1024, "%llu visits, %llu arms typed at %d levels",
                        (unsigned long long)visits[l], (unsigned long long)arms[l], l);
        if (l >= 13)
            TEST_ASSERT_FMT(visits[l] <= visits[l - 1] + 256 && arms[l] <= arms[l - 1] + 64,
                            "%llu visits at %d levels, %llu at %d", (unsigned long long)visits[l], l,
                            (unsigned long long)visits[l - 1], l - 1);
    }
    PASS();
#else
    SKIP("requires the DEBUG walk counters");
#endif
}

/* #3174: the later guard is unreachable, but the hoist preflight still
 * checks it for a do. Count this pass independently of other walks. */
static test_result_t test_compile_shared_guard_3174(void) {
#ifdef DEBUG
    extern _Thread_local uint64_t ray_guard_do_visits_for_test;
    EVAL_OK("(set sgT (table [v] (list [1 2 3 4])))");
    EVAL_OK("(set sgE 1)");
    for (int depth = 4; depth <= 12; depth += 4) {
        EVAL_OK("(set sgE (fold (fn [e i] (list (as 'SYMBOL \"+\") e e)) sgE (til 4)))");
        EVAL_OK("(set sgArg (list (as 'SYMBOL \"if\") true (as 'SYMBOL \"a\") sgE 2 3))");
        EVAL_OK("(set sgQ (dict ['a 'q 'r 'from] (list (parse \"(sum v)\") sgArg (parse \"(do (let y 7) y)\") sgT)))");
        ray_guard_do_visits_for_test = 0;
        ray_t* r = ray_eval_str("((fn [a] (value (eval (list 'select sgQ)))) [7 8 9])");
        uint64_t visits = ray_guard_do_visits_for_test;
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_LIST && r->len == 3);
        ray_t** cols = ray_data(r);
        for (int i = 0; i < 3; i++) {
            TEST_ASSERT_TRUE(cols[i]->type == RAY_I64 && cols[i]->len == 1);
            TEST_ASSERT_TRUE(*(int64_t*)ray_data(cols[i]) == (i == 2 ? 7 : 10));
        }
        ray_release(r);
        TEST_ASSERT_FMT(visits >= (uint64_t)depth && visits <= 16 * (uint64_t)depth,
                        "depth %d: %llu guard visits", depth, (unsigned long long)visits);
    }
    PASS();
#else
    SKIP("requires the DEBUG walk counters");
#endif
}

/* #3584: a keyless select with where: keeps where:'s mask only when an
 * output reads a global vector where the select without the do reads it
 * as a column; a vector read whole (`in`'s set, `at`, `reverse`, an
 * aggregate's input of another length) keeps the gathered kept rows. */
static test_result_t test_compile_free_vec_route_3584(void) {
#ifdef DEBUG
    extern _Thread_local uint64_t ray_hoist_keep_mask_for_test;
    EVAL_OK("(set fvT (table [x y] (list [1 2 3 4] [10 20 30 40])))");
    EVAL_OK("(set fvA [4 5 6 7])");
    EVAL_OK("(set fvV [2 3])");
    static const struct { const char* q; uint64_t mask; } cases[] = {
        { "(select {r: (do (sum x) fvA) from: fvT where: (!= x 2)})", 1 },
        { "(select {r: (do (sum x) (+ y fvA)) from: fvT where: (!= x 2)})", 1 },
        { "(select {r: (sum (do (sum x) fvA)) from: fvT where: (!= x 2)})", 1 },
        { "(select {r: (do (sum x) (til (count fvA))) from: fvT where: (!= x 2)})", 1 },
        { "(select {r: fvA s: (do (sum x) 1) from: fvT where: (!= x 2)})", 1 },
        { "(select {r: (do (sum x) (in x fvV)) from: fvT where: (!= x 2)})", 0 },
        { "(select {r: (do (sum x) (in x fvA)) from: fvT where: (!= x 2)})", 0 },
        { "(select {r: (do (sum x) (+ y (first fvV))) from: fvT where: (!= x 2)})", 0 },
        { "(select {r: (do (sum x) (at fvA 0)) from: fvT where: (!= x 2)})", 0 },
        { "(select {r: (do (sum x) (reverse fvA)) from: fvT where: (!= x 2)})", 0 },
        { "(select {r: (do (sum x) (if true fvA 0)) from: fvT where: (!= x 2)})", 0 },
        { "(select {r: (do (sum x) (+ y 1)) from: fvT where: (!= x 2)})", 0 },
        { "(select {r: (do (sum x) fvA) from: fvT})", 0 },
        { "(select {r: (+ y (sum fvA)) from: fvT where: (!= x 2)})", 0 },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        ray_hoist_keep_mask_for_test = 0;
        ray_t* r = ray_eval_str(cases[i].q);
        uint64_t got = ray_hoist_keep_mask_for_test;
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "error on %s", cases[i].q);
        ray_release(r);
        TEST_ASSERT_FMT(got == cases[i].mask, "%s: mask route %llu, expected %llu", cases[i].q,
                        (unsigned long long)got, (unsigned long long)cases[i].mask);
    }
    PASS();
#else
    SKIP("requires the DEBUG walk counters");
#endif
}

/* #3174: count rewrite and split work independently of evaluation.
 * At each level only the right branch keeps the incoming binding. */
static test_result_t test_compile_shared_locals_3174(void) {
#ifdef DEBUG
    extern _Thread_local uint64_t ray_agg_locals_writes_for_test;
    EVAL_OK("(set slT (table [v] (list [1 2 3 4])))");
    /* A dead conditional let still checks its shared initializer for escaping names. */
    extern _Thread_local uint64_t ray_agg_kept_for_test;
    EVAL_OK("(set slE (fold (fn [e i] (list (as 'SYMBOL \"+\") e e)) 1 (til 12)))");
    EVAL_OK("(set slArg (list (as 'SYMBOL \"do\") (list (as 'SYMBOL \"if\") false "
            "(list (as 'SYMBOL \"let\") (as 'SYMBOL \"a\") slE) 0) (as 'SYMBOL \"a\")))");
    EVAL_OK("(set slQ (dict ['a 's 'from] (list (parse \"(sum v)\") (list (as 'SYMBOL \"count\") slArg) slT)))");
    EVAL_OK("(set slRun (fn [a] (value (eval (list 'select slQ)))))");
    ray_agg_kept_for_test = 0;
    EVAL_OK("(slRun [7 8 9])");
    TEST_ASSERT_FMT(ray_agg_kept_for_test > 0 && ray_agg_kept_for_test < 128, "%llu kept visits",
                    (unsigned long long)ray_agg_kept_for_test);
    EVAL_OK("(set slE (as 'SYMBOL \"a\"))");
    for (int depth = 2; depth <= 10; depth += 2) {
        EVAL_OK("(set slE (fold (fn [e i] (list (as 'SYMBOL \"+\") "
                "(list (as 'SYMBOL \"do\") (parse \"(let a 5)\") e) (list (as 'SYMBOL \"do\") e))) slE (til 2)))");
        EVAL_OK("(set slQ (dict ['a 'q 'r 's 'from] (list (parse \"(sum v)\") slE "
                "(parse \"(take a 2)\") (parse \"(count a)\") slT)))");
        ray_agg_locals_writes_for_test = 0;
        ray_t* r = ray_eval_str("((fn [a] (at (eval (list 'select slQ)) 'q)) [7 8 9])");
        uint64_t writes = ray_agg_locals_writes_for_test;
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 2);
        int64_t* q = ray_data(r);
        int64_t expected = 5 * ((1 << depth) - 1) + 10;
        TEST_ASSERT_TRUE(q[0] == expected && q[1] == expected);
        ray_release(r);
        TEST_ASSERT_FMT(writes > 0 && writes <= 32 * (uint64_t)depth, "depth %d: %llu local writes",
                        depth, (unsigned long long)writes);
    }
    /* Each left edge adds a different binding, none read by the child.
     * Counting every subset of enclosing lets took 14333 visits at ten. */
    extern _Thread_local uint64_t ray_split_hidden_visits_for_test;
    /* Unrelated reads in a dead arm used to exhaust the name mask,
     * restoring the exponential walk (22547 visits at depth ten). */
    const char* leaves[] = {
        "(set slE (as 'SYMBOL \"a\"))",
        "(set slE (parse \"(+ a (if false (list w0 w1 w2 w3 w4 w5 w6 w7 w8 w9 "
        "w10 w11 w12 w13 w14 w15 w16 w17 w18 w19 w20 w21 w22 w23 w24 w25 w26 w27 "
        "w28 w29 w30 w31 w32 w33) 0))\"))",
        "(set slE (parse \"(+ a (if true 0 (list z1 z2 z3 z4 z5 z6 z7 z8 z9 z10)))\"))",
    };
    for (size_t leaf = 0; leaf < sizeof leaves / sizeof *leaves; leaf++) {
        EVAL_OK(leaves[leaf]);
        for (int depth = 1; depth <= 10; depth++) {
            char expr[256];
            snprintf(expr, sizeof expr, "(set slE (list (as 'SYMBOL \"+\") "
                     "(list (as 'SYMBOL \"do\") (parse \"(let z%d 5)\") slE) (list (as 'SYMBOL \"do\") slE)))", depth);
            EVAL_OK(expr);
            if (depth < 4 || depth % 2) continue;
            EVAL_OK("(set slQ (dict ['a 'q 'r 's 'from] (list (parse \"(sum v)\") slE "
                    "(parse \"(take a 2)\") (parse \"(count a)\") slT)))");
            ray_split_hidden_visits_for_test = ray_agg_locals_writes_for_test = 0;
            ray_t* r = ray_eval_str("((fn [a] (at (eval (list 'select slQ)) 'q)) [7 8 9])");
            uint64_t visits = ray_split_hidden_visits_for_test, writes = ray_agg_locals_writes_for_test;
            TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 2);
            int64_t* q = ray_data(r);
            TEST_ASSERT_TRUE(q[0] == (10 << depth) && q[1] == (10 << depth));
            ray_release(r);
            TEST_ASSERT_FMT(visits > 0 && visits <= 32 * (uint64_t)depth, "depth %d: %llu split visits",
                            depth, (unsigned long long)visits);
            TEST_ASSERT_FMT(writes > 0 && writes <= 32 * (uint64_t)depth, "depth %d: %llu local writes",
                            depth, (unsigned long long)writes);
        }
    }
    PASS();
#else
    SKIP("requires the DEBUG walk counters");
#endif
}

/* #3327: count substitution work alone, including visits to atoms.
 * The arithmetic still runs once per occurrence. */
static test_result_t test_compile_shared_list_fv_3327(void) {
#ifdef DEBUG
    extern _Thread_local uint64_t ray_fv_subst_visits_for_test;
    EVAL_OK("(set fvT (table [v] (list [1 2 3])))");
    for (int shared = 0; shared <= 1; shared++) {
        for (int depth = 4; depth <= 10; depth += 3) {
            char build[128];
            snprintf(build, sizeof build, "(set fvD (fold (fn [e i] (list '+ e %s)) (parse \"(+ 0 0)\") (til %d)))",
                     shared ? "e" : "0", depth);
            EVAL_OK(build);
            for (int quoted = 0; quoted <= 1; quoted++) {
                EVAL_OK(quoted ? "(set fvR (list 'count (list 'take (as 'SYMBOL \"v\") (list 'eval (list 'quote fvD)))))"
                               : "(set fvR fvD)");
                EVAL_OK("(set fvQ (dict ['r 'k 'from] (list fvR 7 fvT)))");
                ray_fv_subst_visits_for_test = 0;
                EVAL_OK("(at (eval (list 'select fvQ)) 'r)");
                uint64_t visits = ray_fv_subst_visits_for_test;
                uint64_t plain = 3 + 2 * depth + 5 * quoted;
                TEST_ASSERT_FMT(shared ? visits >= plain && visits < 200 : visits == plain,
                                "shared %d quoted %d depth %d got %llu substitution visits",
                                shared, quoted, depth, (unsigned long long)visits);
            }
        }
    }
    PASS();
#else
    SKIP("requires the DEBUG walk counters");
#endif
}

/* #3174: the early error isolates planning. Check the shared body for
 * bindings directly too: planning can skip the helper altogether. */
static test_result_t test_compile_shared_text_lets_3174(void) {
#ifdef DEBUG
    extern _Thread_local uint64_t ray_text_lets_visits_for_test;
    extern bool ray_query_text_lets_for_test(ray_t*);
    EVAL_OK("(set saT (table [v] (list [1 2 3 4])))");
    EVAL_OK("(set saE (parse \"(+ x a)\"))");
    for (int depth = 2; depth <= 12; depth += 2) {
        EVAL_OK("(set saE (fold (fn [e i] (list (as 'SYMBOL \"+\") e e)) saE (til 2)))");
        EVAL_OK("(set saH (list (list (as 'SYMBOL \"fn\") ['x] saE) (as 'SYMBOL \"v\")))");
        EVAL_OK("(set saQ (dict ['err 'a 'q 'r 's 'p 'from] (list (parse \"(raise 8)\") "
                "(parse \"(sum v)\") (as 'SYMBOL \"a\") saH (parse \"(count a)\") (parse \"(sum (do 5))\") saT)))");
        ray_text_lets_visits_for_test = 0;
        EVAL_I64("(try ((fn [a] (at (eval (list 'select saQ)) 'r)) 1000) (fn [e] e))", 8);
        uint64_t visits = ray_text_lets_visits_for_test;
        /* Allow form_once its initial 64 shared forms before caching. */
        TEST_ASSERT_FMT(visits <= 256 + 8 * (uint64_t)depth, "depth %d: %llu planner let checks",
                        depth, (unsigned long long)visits);
        ray_t* body = ray_eval_str("saE");
        TEST_ASSERT_TRUE(body && !RAY_IS_ERR(body) && body->type == RAY_LIST);
        ray_text_lets_visits_for_test = 0;
        bool binds = ray_query_text_lets_for_test(body);
        visits = ray_text_lets_visits_for_test;
        ray_release(body);
        TEST_ASSERT_TRUE(!binds);
        TEST_ASSERT_FMT(visits >= (uint64_t)depth && visits <= 256 + 8 * (uint64_t)depth,
                        "depth %d: %llu let checks", depth, (unsigned long long)visits);
    }
    PASS();
#else
    SKIP("requires the DEBUG walk counters");
#endif
}

/* #3174: a leading error stops evaluation, not inspection of the shared
 * argument of a hidden aggregate. Count planner visits, not elapsed time. */
static test_result_t test_compile_shared_output_reads_3174(void) {
#ifdef DEBUG
    extern _Thread_local uint64_t ray_output_reads_visits_for_test;
    EVAL_OK("(set soT (table [v] (list [1 2 3 4])))");
    EVAL_OK("(set soE 1)");
    for (int depth = 4; depth <= 8; depth += 4) {
        EVAL_OK("(set soE (fold (fn [e i] (list (as 'SYMBOL \"+\") e e)) soE (til 4)))");
        EVAL_OK("(set soArg (list (as 'SYMBOL \"if\") true 1 soE))");
        EVAL_OK("(set soQ (dict ['p 'a 'q 'from] (list (parse \"(raise 8)\") "
                "(list (as 'SYMBOL \"sum\") soArg) (as 'SYMBOL \"a\") soT)))");
        ray_output_reads_visits_for_test = 0;
        EVAL_I64("(try ((fn [a] (value (eval (list 'select soQ)))) 1000) (fn [e] e))", 8);
        uint64_t visits = ray_output_reads_visits_for_test;
        TEST_ASSERT_FMT(visits > 0 && visits <= 64 * (uint64_t)depth, "depth %d: %llu output visits",
                        depth, (unsigned long long)visits);

        /* A shared projection before a later aggregate reads the shadowed
         * output. The argument walk's notes do not apply here. */
        EVAL_OK("(set soQ (dict ['p 'a 'q 'r 's 'from] (list (parse \"(raise 8)\") "
                "(parse \"(sum v)\") (as 'SYMBOL \"a\") soE (parse \"(count a)\") soT)))");
        extern _Thread_local uint64_t ray_proj_bounds_for_test;
        ray_proj_bounds_for_test = 0;
        ray_split_one_value_visits_for_test = 0;
        EVAL_I64("(try ((fn [a] (value (eval (list 'select soQ)))) 1000) (fn [e] e))", 8);
        TEST_ASSERT_FMT(!ray_proj_bounds_for_test, "depth %d: %llu projection walks on table sources",
                        depth, (unsigned long long)ray_proj_bounds_for_test);
        visits = ray_split_one_value_visits_for_test;
        TEST_ASSERT_FMT(visits > 0 && visits <= 8 * (uint64_t)depth + 8, "depth %d: %llu projection visits",
                        depth, (unsigned long long)visits);
    }
    PASS();
#else
    SKIP("requires the DEBUG walk counters");
#endif
}

/* #3174: count only the hidden-output walk, not evaluation of each path. */
static test_result_t test_compile_shared_hidden_3174(void) {
#ifdef DEBUG
    extern _Thread_local uint64_t ray_split_hidden_visits_for_test;
    EVAL_OK("(set shT (table [v] (list [1 2 3 4])))");
    EVAL_OK("(set shE (fold (fn [e i] (list (as 'SYMBOL \"+\") e e)) (as 'SYMBOL \"a\") (til 8)))");
    EVAL_OK("(set shQ (dict ['a 'q 'r 's 'from] (list (parse \"(sum v)\") shE (parse \"(take a 2)\") (parse \"(count a)\") shT)))");
    ray_split_hidden_visits_for_test = 0;
    ray_t* r = ray_eval_str("((fn [a] (at (eval (list 'select shQ)) 'q)) [7 8 9])");
    uint64_t visits = ray_split_hidden_visits_for_test;
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 2);
    int64_t* q = ray_data(r);
    TEST_ASSERT_TRUE(q[0] == 2560 && q[1] == 2560);
    ray_release(r);
    /* Without sharing, the eight additions took 775 visits. */
    TEST_ASSERT_FMT(visits > 0 && visits <= 96, "%llu hidden-output visits", (unsigned long long)visits);
    {
        EVAL_OK("(set shE (fold (fn [e i] (list (as 'SYMBOL \"+\") (list (as 'SYMBOL \"do\") e) (list (as 'SYMBOL \"do\") e))) (as 'SYMBOL \"a\") (til 8)))");
        EVAL_OK("(set shQ (dict ['a 'q 'r 's 'from] (list (parse \"(sum v)\") shE (parse \"(take a 2)\") (parse \"(count a)\") shT)))");
        ray_split_hidden_visits_for_test = 0;
        ray_t* r = ray_eval_str("((fn [a] (at (eval (list 'select shQ)) 'q)) [7 8 9])");
        uint64_t visits = ray_split_hidden_visits_for_test;
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 2);
        int64_t* q = ray_data(r);
        TEST_ASSERT_TRUE(q[0] == 2560 && q[1] == 2560);
        ray_release(r);
        TEST_ASSERT_FMT(visits > 0 && visits <= 96, "%llu hidden-output visits", (unsigned long long)visits);
    }
    {
        EVAL_OK("(set shE (fold (fn [e i] (list (as 'SYMBOL \"+\") (list (as 'SYMBOL \"do\") 0 e) (list (as 'SYMBOL \"do\") 0 e))) (as 'SYMBOL \"a\") (til 8)))");
        EVAL_OK("(set shQ (dict ['a 'q 'r 's 'from] (list (parse \"(sum v)\") shE (parse \"(take a 2)\") (parse \"(count a)\") shT)))");
        ray_split_hidden_visits_for_test = 0;
        ray_t* r = ray_eval_str("((fn [a] (at (eval (list 'select shQ)) 'q)) [7 8 9])");
        uint64_t visits = ray_split_hidden_visits_for_test;
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 2);
        int64_t* q = ray_data(r);
        TEST_ASSERT_TRUE(q[0] == 2560 && q[1] == 2560);
        ray_release(r);
        TEST_ASSERT_FMT(visits > 0 && visits <= 400, "%llu hidden-output visits", (unsigned long long)visits);
    }
    {
        EVAL_OK("(set shE (fold (fn [e i] (list (as 'SYMBOL \"+\") (list (as 'SYMBOL \"do\") (parse \"(let z 5)\") e) (list (as 'SYMBOL \"do\") (parse \"(let z 5)\") e))) (as 'SYMBOL \"a\") (til 8)))");
        EVAL_OK("(set shQ (dict ['a 'q 'r 's 'from] (list (parse \"(sum v)\") shE (parse \"(take a 2)\") (parse \"(count a)\") shT)))");
        ray_split_hidden_visits_for_test = 0;
        ray_t* r = ray_eval_str("((fn [a] (at (eval (list 'select shQ)) 'q)) [7 8 9])");
        uint64_t visits = ray_split_hidden_visits_for_test;
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 2);
        int64_t* q = ray_data(r);
        TEST_ASSERT_TRUE(q[0] == 2560 && q[1] == 2560);
        ray_release(r);
        TEST_ASSERT_FMT(visits > 0 && visits <= 400, "%llu hidden-output visits", (unsigned long long)visits);
    }
    {
        EVAL_OK("(set shE (fold (fn [e i] (list (as 'SYMBOL \"+\") (list (as 'SYMBOL \"do\") (parse \"(let a 5)\") e) (list (as 'SYMBOL \"do\") e))) (as 'SYMBOL \"a\") (til 8)))");
        EVAL_OK("(set shQ (dict ['a 'q 'r 's 'from] (list (parse \"(sum v)\") shE (parse \"(take a 2)\") (parse \"(count a)\") shT)))");
        ray_split_hidden_visits_for_test = 0;
        ray_t* r = ray_eval_str("((fn [a] (at (eval (list 'select shQ)) 'q)) [7 8 9])");
        uint64_t visits = ray_split_hidden_visits_for_test;
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 2);
        int64_t* q = ray_data(r);
        TEST_ASSERT_TRUE(q[0] == 1285 && q[1] == 1285);
        ray_release(r);
        TEST_ASSERT_FMT(visits > 0 && visits <= 400, "%llu hidden-output visits", (unsigned long long)visits);
    }
    /* Spend all inline binding bits in a sibling before the shared child.
     * Each left edge adds another unrelated binding. */
    EVAL_OK("(set shWide (parse \"((fn [p0 p1 p2 p3 p4 p5 p6 p7 p8 p9 p10 p11 p12 p13 p14 p15 "
            "p16 p17 p18 p19 p20 p21 p22 p23 p24 p25 p26 p27 p28 p29 p30 p31 p32] 0) "
            "0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0)\"))");
    /* Naming the enclosing lets only in an unreachable arm must not
     * distinguish every subset of those bindings in the split memo. */
    extern _Thread_local size_t ray_split_hidden_peak_for_test;
    for (int dead = 0; dead < 2; dead++) {
        if (dead) {
            EVAL_OK("(set shOp (as 'SYMBOL \"+\"))");
            EVAL_OK("(set shE (parse \"(+ a (if false (list z1 z2 z3 z4 z5 z6 z7 z8 z9 z10) 0))\"))");
        } else {
            EVAL_OK("(set shOp (as 'SYMBOL \"do\"))");
            EVAL_OK("(set shE (as 'SYMBOL \"a\"))");
        }
        for (int depth = 1; depth <= 10; depth++) {
            char expr[256];
            snprintf(expr, sizeof expr, "(set shE (list (as 'SYMBOL \"+\") "
                     "(list (as 'SYMBOL \"do\") (parse \"(let z%d 5)\") shE) (list (as 'SYMBOL \"do\") shE)))", depth);
            EVAL_OK(expr);
            if (depth < 4 || depth % 2) continue;
            EVAL_OK("(set shQ (dict ['a 'q 'r 's 'from] (list (parse \"(sum v)\") "
                    "(list shOp shWide shE) (parse \"(take a 2)\") (parse \"(count a)\") shT)))");
            ray_split_hidden_visits_for_test = ray_split_hidden_peak_for_test = 0;
            r = ray_eval_str("((fn [a] (at (eval (list 'select shQ)) 'q)) [7 8 9])");
            visits = ray_split_hidden_visits_for_test;
            TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == (dead ? 4 : 2));
            q = ray_data(r);
            for (int64_t j = 0; j < r->len; j++) TEST_ASSERT_TRUE(q[j] == (10 << depth));
            ray_release(r);
            TEST_ASSERT_FMT(visits > 0 && visits <= 128 + 32 * (uint64_t)depth, "depth %d: %llu split visits",
                            depth, (unsigned long long)visits);
            TEST_ASSERT_FMT(ray_split_hidden_peak_for_test > 0 && ray_split_hidden_peak_for_test <= 4096 * (size_t)depth,
                            "depth %d: %zu split memo and overflow bytes", depth, ray_split_hidden_peak_for_test);
        }
    }
    /* The same child reads the let in one block and the output in the other. */
    EVAL_OK("(set shNode (parse \"(+ a 1)\"))");
    EVAL_OK("(set shPair (list (as 'SYMBOL \"+\") (list (as 'SYMBOL \"do\") (parse \"(let a 5)\") shNode) (list (as 'SYMBOL \"do\") shNode)))");
    /* Cache the child read mask under z before the left branch binds a. */
    EVAL_OK("(set shPair (list (as 'SYMBOL \"do\") (parse \"(let z 1)\") shPair))");
    /* Also distinguish the two scopes when both z and a spill. */
    for (int wide = 0; wide < 2; wide++) {
        if (wide) EVAL_OK("(set shPair (list (as 'SYMBOL \"do\") shWide shPair))");
        EVAL_OK("(set shDict (dict ['a 'shPair 'r 's 'from] (list (parse \"(sum v)\") shPair (parse \"(take a 2)\") (parse \"(count a)\") shT)))");
        r = ray_eval_str("((fn [a] (at (eval (list 'select shDict)) 'shPair)) [7 8 9])");
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 2);
        q = ray_data(r);
        TEST_ASSERT_TRUE(q[0] == 17 && q[1] == 17);
        ray_release(r);
    }
    PASS();
#else
    SKIP("requires the DEBUG walk counters");
#endif
}

/* One shared form per level, not one per path. Compare the extra work of
 * the collision to the same execution with the parameter renamed. */
static test_result_t test_compile_shared_alias_3174(void) {
    EVAL_OK("(set saT (table [v] (list [1 2 3 4])))");
    EVAL_OK("(set saE (as 'SYMBOL \"a\"))");
    for (int level = 2; level <= 14; level += 2) {
        EVAL_OK("(set saE (fold (fn [e i] (list '+ e e)) saE (til 2)))");
        if (level < 8) continue;
        for (int fail = 0; fail < 2; fail++) {
            EVAL_OK(fail ? "(set saQ (dict ['a 'q 'from] (list (parse \"(sum v)\") saE (parse \"(do saMissing)\"))))"
                         : "(set saQ (dict ['a 'q 'from] (list (parse \"(sum v)\") saE saT)))");
            uint64_t allocs[2];
            for (int hide = 0; hide < 2; hide++) {
                ray_t* ast = ray_parse(hide ? "((fn [a] (at (eval (list 'select saQ)) 'q)) 1000)"
                                            : "((fn [z] (at (eval (list 'select saQ)) 'q)) 1000)");
                TEST_ASSERT_TRUE(ast && !RAY_IS_ERR(ast));
                ray_mem_trace_t tr;
                TEST_ASSERT_TRUE(ray_mem_trace_begin());
                ray_t* r = ray_eval(ast);
                ray_mem_trace_end(&tr);
                allocs[hide] = tr.alloc_count;
                if (fail) {
                    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r) && !strcmp(ray_err_code(r), "name"));
                    ray_error_free(r);
                    ray_error_clear();
                } else {
                    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 1 &&
                                     ((int64_t*)ray_data(r))[0] == (10LL << level));
                    ray_release(r);
                }
                ray_release(ast);
            }
            /* The evaluator still visits each path. The alias pass may add
             * work per distinct level, but none per path. A failed source
             * should do no output rewriting at all. */
            uint64_t limit = fail ? 64 : allocs[0] + 8 * level + 64;
            TEST_ASSERT_FMT(allocs[1] <= limit, "depth %d, failed source %d: %llu allocations, limit %llu",
                            level, fail, (unsigned long long)allocs[1], (unsigned long long)limit);
        }
    }
    PASS();
}

/* #3290: beside a helper's reduction of a free vector, (+ v a) reading the
 * earlier output a by its public name runs over the whole kept column, as
 * it does when a local a gives the output a private name: no scalar add
 * per row, and allocations that do not grow with the rows. */
static test_result_t test_compile_public_output_bulk_3290(void) {
#ifdef DEBUG
    extern _Thread_local uint64_t ray_add_atom_calls_for_test;
    extern _Thread_local uint64_t ray_agg_output_bulk_for_test;
    EVAL_OK("(set pbTot (fn [x] (sum x)))");
    EVAL_OK("(set pbG [7 8 9])");
    static const char* const qs[] = {
        "((fn [a] (value (select {a: (sum v) q: (+ v a) s: (sum (pbTot a))%s from: pbT}))) [7 8 9])",
        "((fn [zz] (value (select {a: (sum v) q: (+ v a) s: (sum (pbTot zz))%s from: pbT}))) [7 8 9])",
        "(value (select {a: (sum v) q: (+ v a) s: (sum (pbTot pbG))%s from: pbT}))",
        "(value (select {a: (sum v) q: (+ v a) s: (sum (pbTot [7 8 9]))%s from: pbT}))",
    };
    /* the where: clauses and the rows each keeps */
    static const char* const wh[][2] = {
        { "", "pbV" }, { " where: (>= v 0)", "pbV" }, { " where: (> v 9)", "(drop pbV 10)" },
    };
    static const int64_t rows[] = { 32, 2048 };
    for (size_t k = 0; k < sizeof qs / sizeof *qs; k++) {
        for (size_t w = 0; w < sizeof wh / sizeof *wh; w++) {
            char q[256];
            int ql = snprintf(q, sizeof q, qs[k], wh[w][0]);
            TEST_ASSERT_TRUE(ql > 0 && (size_t)ql < sizeof q);
            uint64_t allocs[2];
            for (int r = 0; r < 2; r++) {
                char setup[256];
                int sl = snprintf(setup, sizeof setup,
                                  "(do (set pbV (til %lld)) (set pbT (table [v] (list pbV))) (set pbK %s) "
                                  "(set pbX (list (+ (* 0 pbK) (sum pbK)) (+ pbK (sum pbK)) (+ (* 0 pbK) 24))) 0)",
                                  (long long)rows[r], wh[w][1]);
                TEST_ASSERT_TRUE(sl > 0 && (size_t)sl < sizeof setup);
                EVAL_OK(setup);
                ray_t* ast = ray_parse(q);
                TEST_ASSERT_TRUE(ast && !RAY_IS_ERR(ast));
                ray_add_atom_calls_for_test = 0;
                ray_agg_output_bulk_for_test = 0;
                ray_mem_trace_t tr;
                TEST_ASSERT_TRUE(ray_mem_trace_begin());
                ray_t* v = ray_eval(ast);
                ray_mem_trace_end(&tr);
                uint64_t adds = ray_add_atom_calls_for_test, bulk = ray_agg_output_bulk_for_test;
                ray_release(ast);
                allocs[r] = tr.alloc_count;
                TEST_ASSERT_FMT(v && !RAY_IS_ERR(v), "%lld rows: error from %.160s", (long long)rows[r], q);
                ray_err_t set = ray_env_set(ray_sym_intern("pbR", 3), v);
                ray_release(v);
                TEST_ASSERT_EQ_I(set, RAY_OK);
                EVAL_I64("(as 'I64 (identical pbR pbX))", 1);
                TEST_ASSERT_FMT(adds == 0 && bulk > 0, "%lld rows: %llu scalar adds, %llu whole projections in %.160s",
                                (long long)rows[r], (unsigned long long)adds, (unsigned long long)bulk, q);
            }
            TEST_ASSERT_FMT(allocs[1] <= allocs[0] + 16, "%llu allocations at 32 rows, %llu at 2048 in %.160s",
                            (unsigned long long)allocs[0], (unsigned long long)allocs[1], q);
        }
    }
    EVAL_OK("(do (set pbT 0) (set pbV 0) (set pbK 0) (set pbX 0) (set pbR 0) 0)");
    PASS();
#else
    SKIP("requires the DEBUG add counter");
#endif
}

/* ════════════════════════════════════════════════════════════════════
 * 29a''-. a chain of earlier outputs beside one a parameter hides
 *     (#3153): with a: (sum v), a parameter a, x0: 1 and xi: (+ xprev
 *     xprev), the keyless select asked of every output whether it is one
 *     value with no memo shared between them, each output walking both
 *     reads of its predecessor again: 524,248 calls at 16 levels.  A
 *     renamed parameter took 32.  One memo serves every output now.
 * ════════════════════════════════════════════════════════════════════ */
#ifdef DEBUG
/* The visits of split_output_one_value for the chain `levels` deep over
 * the parameter `p`; the last output's value, or -1. */
static int64_t keyless_chain_visits(const char* p, int levels, uint64_t* visits) {
    char q[2048];
    int n = snprintf(q, sizeof q, "((fn [%s] (at (select {a: (sum v) x0: 1", p);
    for (int i = 1; i <= levels; i++)
        n += snprintf(q + n, sizeof q - (size_t)n, " x%d: (+ x%d x%d)", i, i - 1, i - 1);
    snprintf(q + n, sizeof q - (size_t)n, " s: (count [1 2 3]) from: kcT}) 'x%d)) 1000)", levels);
    ray_split_one_value_visits_for_test = 0;
    ray_t* r = ray_eval_str(q);
    *visits = ray_split_one_value_visits_for_test;
    int64_t v = r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 1 ? ((int64_t*)ray_data(r))[0] : -1;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return v;
}
#endif
static test_result_t test_compile_keyless_hidden_chain_linear(void) {
#ifdef DEBUG
    EVAL_OK("(set kcT (table [v] (list [1 2 3 4])))");
    uint64_t hid[17] = {0}, ren[17] = {0};
    for (int l = 4; l <= 16; l += 4) {
        int64_t want = (int64_t)1 << l;
        int64_t a = keyless_chain_visits("a", l, &hid[l]);
        int64_t z = keyless_chain_visits("zz", l, &ren[l]);
        TEST_ASSERT_FMT(a == want && z == want, "x%d: %lld with a, %lld with zz, want %lld", l,
                        (long long)a, (long long)z, (long long)want);
        TEST_ASSERT_FMT(hid[l] > 0, "no visit at %d levels", l);
        /* fc81466b5: 112, 2,024, 32,736 and 524,248 visits */
        TEST_ASSERT_FMT(hid[l] <= 8 * (uint64_t)l + 8 * ren[l] + 64, "%llu visits at %d levels, %llu renamed",
                        (unsigned long long)hid[l], l, (unsigned long long)ren[l]);
        if (l > 4)
            TEST_ASSERT_FMT(hid[l] <= hid[l - 4] + 64, "%llu visits at %d levels, %llu at %d",
                            (unsigned long long)hid[l], l, (unsigned long long)hid[l - 4], l - 4);
    }
    EVAL_OK("(set kcT 0)");
    PASS();
#else
    SKIP("requires the DEBUG walk counters");
#endif
}

/* ════════════════════════════════════════════════════════════════════
 * 29a'''. update by: over (+ v N), a group's two rows beside three values
 *     (#2729): every reader runs (+ v N), the test of the innermost if,
 *     which raises length before an arm does.  The plan copied the text,
 *     four times the nodes a level (4,436 at 5 levels), and the per-row
 *     pass read the inlined text as a tree on each row before it raised the
 *     same error: 0.8 s at 8 levels, 15 s or more at 11 to 14.  The plan
 *     shares it now, and its error stands without the pass.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_nested_helper_mixed_vector_linear(void) {
#ifdef DEBUG
    EVAL_OK("(set nvU (table [v w k] (list [1 2 3] [10 20 30] [0 0 1])))");
    EVAL_OK("(set nvN [4 5 6])");
    EVAL_OK("(set nvG (fn [x] (if (> x 1) (+ x x) x)))");
    uint32_t c[15] = {0};
    for (int l = 5; l <= 14; l++) {
        ray_eval_lists_for_test = 0;
        c[l] = nested_vec_plan_nodes("(update {r: %s from: nvU by: k})", "(+ v nvN)", l);
        uint64_t lists = ray_eval_lists_for_test;
        TEST_ASSERT_FMT(c[l] > 0 && c[l] < 4096, "%u nodes at %d levels", c[l], l);
        if (l > 5 && l <= 13)
            TEST_ASSERT_FMT(c[l] <= c[l - 1] + 256, "%u nodes at %d levels, %u at %d", c[l], l, c[l - 1], l - 1);
        /* the pass evaluated 3^levels forms a row */
        TEST_ASSERT_FMT(lists < 4096, "%llu lists evaluated at %d levels", (unsigned long long)lists, l);
    }
    /* an arm that joins the test, the rows or nvN again, in either arm,
     * shares as well; an arm of yet another length (nvQ, four values) does
     * not: its copies may raise that arm's mismatch (the if's usage with
     * it), so the plan copies the text as dev did, four times a level */
    EVAL_OK("(set nvQ [7 8 9 10])");
    static const char* const joins[] = { "(if (> (+ v nvN) 1) v (+ v nvN))", "(if (> (+ v nvN) 1) (+ v nvN) v)" };
    static const char* const others[] = { "(if (> (+ v nvN) 1) v (+ v nvQ))", "(if (> (+ v nvN) 1) (+ v nvQ) v)" };
    for (int k = 0; k < 2; k++) {
        uint32_t j[11] = {0};
        for (int l = 5; l <= 10; l++) {
            j[l] = nested_vec_plan_nodes("(update {r: %s from: nvU by: k})", joins[k], l);
            TEST_ASSERT_FMT(j[l] > 0 && j[l] < 4096, "%u nodes at %d levels", j[l], l);
            if (l > 5) TEST_ASSERT_FMT(j[l] <= j[l - 1] + 256, "%u nodes at %d levels, %u at %d", j[l], l, j[l - 1], l - 1);
        }
        uint32_t o5 = nested_vec_plan_nodes("(update {r: %s from: nvU by: k})", others[k], 5);
        uint32_t o6 = nested_vec_plan_nodes("(update {r: %s from: nvU by: k})", others[k], 6);
        TEST_ASSERT_FMT(o5 > 1024 && o6 >= 3 * o5, "%u nodes at 5 levels, %u at 6, arm of another length", o5, o6);
    }
    /* the error, as before */
    ray_t* r = ray_eval_str("(update {r: (nvG (nvG (nvG (nvG (nvG (nvG (nvG (nvG (+ v nvN))))))))) from: nvU by: k})");
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
    TEST_ASSERT_STR_EQ(ray_err_code(r), "length");
    TEST_ASSERT_TRUE(ray_err_msg(r) && strstr(ray_err_msg(r), "operand lengths must match, got 2 and 3"));
    ray_error_free(r);
    PASS();
#else
    SKIP("requires the DEBUG plan-size seam");
#endif
}

/* Dependency inspection must follow helpers even in skipped branches, but
 * not expand their shared bodies once per path (#3175). */
static test_result_t test_compile_eval_helper_walk(void) {
#ifdef DEBUG
    EVAL_OK("(set hwT (table [v w] (list [1 2 3 4] [1 1 2 3])))");
    EVAL_OK("(set hw0 (fn [] 1))");
    EVAL_OK("(set hwE (quote (hw4)))");
    for (int refs = 4; refs <= 16; refs *= 2) {
        for (int i = 1; i <= 4; i++) {
            char def[256];
            int n = snprintf(def, sizeof def, "(set hw%d (fn [] (if true 7 (list", i);
            for (int j = 0; j < refs; j++) n += snprintf(def + n, sizeof def - (size_t)n, " (hw%d)", i - 1);
            snprintf(def + n, sizeof def - (size_t)n, "))))");
            EVAL_OK(def);
        }
        ray_rw_helper_visits_for_test = 0;
        EVAL_I64("(sum (at (select {r: (+ 1 (count (eval hwE))) from: hwT by: w}) 'r))", 7);
        uint64_t visits = ray_rw_helper_visits_for_test;
        TEST_ASSERT_FMT(visits == 5, "%llu helper visits at %d references", (unsigned long long)visits, refs);
    }
    PASS();
#else
    SKIP("requires the DEBUG helper visit counter");
#endif
}

/* ════════════════════════════════════════════════════════════════════
 * 29a''''. update by: over (+ v N) where a group's rows match N's three
 *     values (#2729): the update asks whether an if's condition reads a
 *     whole-column verb (update_cond_whole), and the purity walk of that
 *     condition met the shared argument once per read at every level.
 * ════════════════════════════════════════════════════════════════════ */
#ifdef DEBUG
typedef struct { uint64_t visits, names, notes; ray_t* r; } cond_walk_t;
/* The purity walk of the update `query` of `helper` nested `levels` deep
 * over `arg`, with the notes on or off; its answer formatted, owned. */
static cond_walk_t nested_cond_walk(const char* query, const char* helper, const char* arg, int levels, bool notes) {
    char e[1024], t[1536], q[2048];
    int n = 0;
    for (int i = 0; i < levels; i++) n += snprintf(e + n, sizeof e - (size_t)n, "(%s ", helper);
    n += snprintf(e + n, sizeof e - (size_t)n, "%s", arg);
    for (int i = 0; i < levels; i++) n += snprintf(e + n, sizeof e - (size_t)n, ")");
    snprintf(t, sizeof t, query, e);
    snprintf(q, sizeof q, "(try (at %s 'r) (fn [e] (list (at e 'code) (at e 'msg) (at e 'usage))))", t);
    ray_key_pure_cond_visits_for_test = ray_key_pure_cond_names_for_test = ray_key_pure_cond_notes_for_test = 0;
    ray_key_pure_notes_off_for_test = !notes;
    ray_t* r = ray_eval_str(q);
    ray_key_pure_notes_off_for_test = false;
    cond_walk_t w = { ray_key_pure_cond_visits_for_test, ray_key_pure_cond_names_for_test,
                      ray_key_pure_cond_notes_for_test, NULL };
    w.r = r && !RAY_IS_ERR(r) ? ray_fmt(r, 1) : NULL;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return w;
}
static bool cond_walk_same(const cond_walk_t* a, const cond_walk_t* b) {
    return a->r && b->r && ray_str_len(a->r) == ray_str_len(b->r) &&
           !memcmp(ray_str_ptr(a->r), ray_str_ptr(b->r), ray_str_len(a->r));
}
static void cond_walk_free(cond_walk_t* w) { if (w->r) ray_release(w->r); w->r = NULL; }
#endif
static test_result_t test_compile_nested_helper_cond_walk_noted(void) {
#ifdef DEBUG
    EVAL_OK("(set nvU (table [v w k] (list [1 2 3] [10 20 30] [0 0 1])))");
    EVAL_OK("(set nvU3 (table [v w k] (list [1 2 3] [10 20 30] [0 0 0])))");
    EVAL_OK("(set nvN [4 5 6])");
    EVAL_OK("(set nvG (fn [x] (if (> x 1) (+ x x) x)))");
    EVAL_OK("(set nvT (fn [x] (if (> x 1) (+ x 1) x)))");
    /* the fixture: nvT reads its parameter three times, 8 levels.  Without
     * notes the walk met the leaves of (+ v nvN) 3^8 - 1 times, 6,560
     * names in 18,036 visits; with them a few a level */
    cond_walk_t on = nested_cond_walk("(update {r: %s from: nvU by: k})", "nvT", "(+ v nvN)", 8, true);
    cond_walk_t off = nested_cond_walk("(update {r: %s from: nvU by: k})", "nvT", "(+ v nvN)", 8, false);
    TEST_ASSERT_FMT(off.names == 6560, "%llu names met without notes", (unsigned long long)off.names);
    TEST_ASSERT_FMT(on.names <= 4 * 8 && on.visits * 16 < off.visits && on.notes > 0,
                    "%llu names, %llu visits, %llu notes with notes; %llu visits without",
                    (unsigned long long)on.names, (unsigned long long)on.visits, (unsigned long long)on.notes,
                    (unsigned long long)off.visits);
    TEST_ASSERT_TRUE(cond_walk_same(&on, &off));
    TEST_ASSERT_STR_EQ(ray_str_ptr(on.r), "(length \"expr eval: binary op operand lengths must match, got 2 and 3\" 0Nl)");
    cond_walk_free(&on); cond_walk_free(&off);
    /* no note kept (no room for them): the walk as without notes */
    ray_key_pure_notes_fail_for_test = true;
    on = nested_cond_walk("(update {r: %s from: nvU by: k})", "nvT", "(+ v nvN)", 8, true);
    ray_key_pure_notes_fail_for_test = false;
    TEST_ASSERT_FMT(on.names == 6560 && on.notes == 0, "%llu names, %llu notes kept", (unsigned long long)on.names,
                    (unsigned long long)on.notes);
    TEST_ASSERT_STR_EQ(ray_str_ptr(on.r), "(length \"expr eval: binary op operand lengths must match, got 2 and 3\" 0Nl)");
    cond_walk_free(&on);
    /* from 2 to 10 levels, both helpers, the same answers as the walk
     * without notes.  A text with fewer than 16 calls written in place
     * (FORM_READS: nvT to 5 levels, nvG to 3) takes no note and is walked
     * as before; from there a level adds four names.  Over nvU3 the
     * group's three rows match nvN: the update reaches the walk from 10
     * levels */
    static const char* const hs[] = { "nvT", "nvG" };
    for (int h = 0; h < 2; h++) {
        int from = h ? 4 : 6;
        for (int l = 2; l <= 10; l++) {
            on = nested_cond_walk("(update {r: %s from: nvU by: k})", hs[h], "(+ v nvN)", l, true);
            off = nested_cond_walk("(update {r: %s from: nvU by: k})", hs[h], "(+ v nvN)", l, false);
            TEST_ASSERT_FMT(cond_walk_same(&on, &off), "%s at %d levels: %s, without notes %s", hs[h], l,
                            on.r ? ray_str_ptr(on.r) : "?", off.r ? ray_str_ptr(off.r) : "?");
            if (l < from)
                TEST_ASSERT_FMT(on.notes == 0 && on.visits == off.visits && on.names == off.names,
                                "%s at %d levels: %llu notes, %llu visits, %llu without notes", hs[h], l,
                                (unsigned long long)on.notes, (unsigned long long)on.visits, (unsigned long long)off.visits);
            else
                TEST_ASSERT_FMT(on.notes > 0 && on.names <= 4 * (uint64_t)l && on.visits < 1024,
                                "%s: %llu names, %llu visits, %llu notes at %d levels", hs[h], (unsigned long long)on.names,
                                (unsigned long long)on.visits, (unsigned long long)on.notes, l);
            cond_walk_free(&on); cond_walk_free(&off);
        }
        for (int l = 10; h == 1 && l <= 11; l++) {
            on = nested_cond_walk("(update {r: %s from: nvU3 by: k})", hs[h], "(+ v nvN)", l, true);
            off = nested_cond_walk("(update {r: %s from: nvU3 by: k})", hs[h], "(+ v nvN)", l, false);
            TEST_ASSERT_FMT(cond_walk_same(&on, &off) && on.r && ray_str_ptr(on.r)[0] == '[',
                            "%s at %d levels over matching rows: %s, without notes %s", hs[h], l,
                            on.r ? ray_str_ptr(on.r) : "?", off.r ? ray_str_ptr(off.r) : "?");
            TEST_ASSERT_FMT(off.names >= 59048 && on.names <= 4 * (uint64_t)l, "%s at %d levels: %llu names, %llu without notes",
                            hs[h], l, (unsigned long long)on.names, (unsigned long long)off.names);
            cond_walk_free(&on); cond_walk_free(&off);
        }
    }
    /* What a note may not cover.  A plain form 15 deep is pure read from
     * depth 0, but not two levels further down, where its leaves pass the
     * walk's bound of 16: met again there, it is walked again.  Nor is a
     * form met after a `let` bound a name: (+ v 1) after
     * (let + (fn [a b] (println a))) calls println.  Nor are forms holding
     * try, a vector literal or an effect noted; each answer is that of the
     * walk without notes. */
    char deep[256];
    int n = 0;
    for (int i = 0; i < 14; i++) n += snprintf(deep + n, sizeof deep - (size_t)n, "(+ ");
    n += snprintf(deep + n, sizeof deep - (size_t)n, "v");
    for (int i = 0; i < 14; i++) n += snprintf(deep + n, sizeof deep - (size_t)n, " 1)");
    ray_t* d = ray_parse(deep);
    ray_t* s = ray_parse("(+ v 1)");
    ray_t* plus = ray_parse("+");
    ray_t* dosym = ray_parse("do");
    ray_t* let = ray_parse("(let + (fn [a b] (println a)))");
    TEST_ASSERT_TRUE(d && !RAY_IS_ERR(d) && s && !RAY_IS_ERR(s) && plus && plus->type == -RAY_SYM &&
                     dosym && dosym->type == -RAY_SYM && let && !RAY_IS_ERR(let));
    ray_t* one = ray_i64(1);
    ray_t* d1 = ray_list_append_take(ray_list_append_take(ray_list_append_take(ray_list_new(3), plus), d), one);
    ray_t* d2 = ray_list_append_take(ray_list_append_take(ray_list_append_take(ray_list_new(3), plus), d1), one);
    ray_t* d3 = ray_list_append_take(ray_list_append_take(ray_list_append_take(ray_list_new(3), plus), d2), one);
    ray_t* bound = ray_list_new(4);
    ray_t* parts[] = { dosym, s, let, s };
    for (int i = 0; i < 4; i++) bound = ray_list_append_take(bound, parts[i]);
    ray_t* trys = ray_parse("(+ (try (+ v 1) 0) (try (+ v 1) 0))");
    ray_t* lits = ray_parse("(+ (+ v [7 8 9]) (+ v [7 8 9]))");
    ray_t* fx = ray_parse("(+ (+ v (println 1)) (+ v (println 1)))");
    TEST_ASSERT_TRUE(!RAY_IS_ERR(d3) && !RAY_IS_ERR(bound) && trys && !RAY_IS_ERR(trys) && lits && !RAY_IS_ERR(lits) &&
                     fx && !RAY_IS_ERR(fx));
    /* walked as an expression: d1 (d at 1, its leaves at 15), then d3 (d
     * at 3, its leaves at 17) */
    ray_t* es[] = { d1, d3, s, bound, trys, lits, fx };
    bool text[] = { false, false, false, false, false, false, false };
    bool want[] = { true, false, true, false, true, true, false };
    bool pure[7], plain[7];
    ray_key_pure_notes_off_for_test = true;
    ray_key_pure_noted_for_test(es, text, 7, plain);
    ray_key_pure_notes_off_for_test = false;
    for (int i = 0; i < 7; i++) TEST_ASSERT_FMT(plain[i] == want[i], "expression %d without notes: %d", i, plain[i]);
    ray_key_pure_cond_notes_for_test = 0;
    ray_key_pure_noted_for_test(es, text, 7, pure);
    for (int i = 0; i < 7; i++) TEST_ASSERT_FMT(pure[i] == want[i], "expression %d with notes: %d", i, pure[i]);
    TEST_ASSERT_TRUE(ray_key_pure_cond_notes_for_test > 0);
    /* each alone: a try is not noted, nor the form over it (only the plain
     * (+ v 1) in each body is), nor a form over a literal vector or an
     * effect */
    static const uint64_t want_notes[] = { 2, 0, 0 };
    for (int i = 4; i < 7; i++) {
        ray_key_pure_cond_notes_for_test = 0;
        ray_key_pure_noted_for_test(&es[i], &text[i], 1, &pure[i]);
        TEST_ASSERT_FMT(pure[i] == want[i] && ray_key_pure_cond_notes_for_test == want_notes[i - 4],
                        "expression %d: %d, %llu notes", i, pure[i], (unsigned long long)ray_key_pure_cond_notes_for_test);
    }
    ray_release(d3); ray_release(bound); ray_release(trys); ray_release(lits); ray_release(fx);
    PASS();
#else
    SKIP("requires the DEBUG walk counters");
#endif
}

/* An effect only in an arm of such an `if` (rw_arm_fx, #2858): the update
 * judges the condition in the same noted walk (update_cond_whole) and reads
 * it whole, the arm run once, when a row takes it, never when none does;
 * row by row it ran once per row.  The notes change no answer and no count
 * of runs, and the same `if` without the effect still takes them.  At 8
 * levels nvG gives [1280 1792 2304] over (+ v nvN). */
static test_result_t test_compile_nested_helper_cond_walk_arm_fx(void) {
#ifdef DEBUG
    EVAL_OK("(set nvU3 (table [v w k] (list [1 2 3] [10 20 30] [0 0 0])))");
    EVAL_OK("(set nvN [4 5 6])");
    EVAL_OK("(set nvG (fn [x] (if (> x 1) (+ x x) x)))");
    static const char* const qs[] = {
        "(update {r: (if (> (reverse %s) 1500) (do (set nvC (+ nvC 1)) 1) 0) from: nvU3 by: k})",
        "(update {r: (if (> (reverse %s) 9999) (do (set nvC (+ nvC 1)) 1) 0) from: nvU3 by: k})",
        "(update {r: (if (> (reverse %s) 1500) 1 0) from: nvU3 by: k})",
    };
    static const char* const want[] = { "[1 1 0]", "[0 0 0]", "[1 1 0]" };
    static const int64_t runs[] = { 1, 0, 0 };
    for (int i = 0; i < 3; i++) {
        EVAL_OK("(set nvC 0)");
        cond_walk_t on = nested_cond_walk(qs[i], "nvG", "(+ v nvN)", 8, true);
        ray_t* c_on = ray_eval_str("nvC");
        EVAL_OK("(set nvC 0)");
        cond_walk_t off = nested_cond_walk(qs[i], "nvG", "(+ v nvN)", 8, false);
        ray_t* c_off = ray_eval_str("nvC");
        TEST_ASSERT_FMT(on.r && !strcmp(ray_str_ptr(on.r), want[i]) && cond_walk_same(&on, &off),
                        "query %d: %s, without notes %s", i, on.r ? ray_str_ptr(on.r) : "?", off.r ? ray_str_ptr(off.r) : "?");
        TEST_ASSERT_FMT(c_on && c_on->type == -RAY_I64 && c_on->i64 == runs[i] && c_off && c_off->type == -RAY_I64 &&
                        c_off->i64 == runs[i], "query %d: the arm ran %lld, %lld times", i,
                        c_on ? (long long)c_on->i64 : -1LL, c_off ? (long long)c_off->i64 : -1LL);
        TEST_ASSERT_FMT(on.visits > 0 && on.visits <= off.visits && (i < 2 || (on.notes > 0 && on.visits * 4 < off.visits)),
                        "query %d: %llu visits, %llu notes with notes; %llu visits without", i,
                        (unsigned long long)on.visits, (unsigned long long)on.notes, (unsigned long long)off.visits);
        if (c_on) ray_release(c_on);
        if (c_off) ray_release(c_off);
        cond_walk_free(&on); cond_walk_free(&off);
    }
    PASS();
#else
    SKIP("requires the DEBUG walk counters");
#endif
}

/* #3174: counting a scalar must not drop a vectorizable projection to a
 * closure call per row. Check both its binding and the allocation slope. */
#ifdef DEBUG
static test_result_t check_scalar_count_3174(const char* src) {
    int64_t small = 0;
    for (int n = 64; n <= 2048; n *= 32) {
        char setup[128];
        snprintf(setup, sizeof setup, "(set scT (table [v] (list (til %d))))", n);
        EVAL_OK(setup);
        EVAL_OK(src);
        ray_mem_trace_t tr;
        TEST_ASSERT_TRUE(ray_mem_trace_begin());
        ray_t* r = ray_eval_str(src);
        ray_mem_trace_end(&tr);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && ray_len(r) == n);
        int64_t last = ((int64_t*)ray_data(r))[n - 1];
        ray_release(r);
        TEST_ASSERT_EQ_I(last, n * (n - 1) / 2 + n - 1);
        if (!small) small = tr.alloc_count;
        TEST_ASSERT_FMT(small > 0 && (int64_t)tr.alloc_count < small * 2,
                        "64 rows: %lld allocations, %d rows: %lld", (long long)small, n, (long long)tr.alloc_count);
    }
    PASS();
}
#endif

/* A lexical namesake never read by another output must not incur a
 * scratch memo allocation per aggregate producer. */
static test_result_t test_compile_unused_3174(void) {
#ifdef DEBUG
    /* Two different lambdas share the same child at each level. Neither
     * parameter hides a producer. Memo storage should grow with the DAG. */
    EVAL_OK("(set seE (fold (fn [e i] (list '+ (list (list (as 'SYMBOL \"fn\") [x] e) 0) (list (list (as 'SYMBOL \"fn\") [y] e) 0))) 1 (til 10)))");
    extern bool ray_agg_reads_for_test(ray_t*, int64_t);
    ray_t* form = ray_env_get_global(ray_sym_intern("seE", 3));
    TEST_ASSERT_TRUE(form && form->type == RAY_LIST);
    int64_t name = ray_sym_intern("a", 1);
    ray_mem_trace_t dag;
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    bool found = ray_agg_reads_for_test(form, name);
    ray_mem_trace_end(&dag);
    TEST_ASSERT_TRUE(!found);
    TEST_ASSERT_FMT(dag.allocated_bytes < 65536, "shared form allocated %llu", (unsigned long long)dag.allocated_bytes);
    EVAL_OK("(set unT (table [v] (list [1 2 3 4])))");
    EVAL_OK("(set unF (fn [a0 a1 a2 a3 a4 a5 a6 a7] (at (select {"
            "a0: (sum v) a1: (sum v) a2: (sum v) a3: (sum v) "
            "a4: (sum v) a5: (sum v) a6: (sum v) a7: (sum v) c: v r: (count 5) from: unT}) 'r)))");
    EVAL_OK("(set unG (fn [b0 b1 b2 b3 b4 b5 b6 b7] (at (select {"
            "a0: (sum v) a1: (sum v) a2: (sum v) a3: (sum v) "
            "a4: (sum v) a5: (sum v) a6: (sum v) a7: (sum v) c: v r: (count 5) from: unT}) 'r)))");
    const char* calls[] = { "(unG 0 0 0 0 0 0 0 0)", "(unF 0 0 0 0 0 0 0 0)" };
    int64_t base = 0;
    for (int i = 0; i < 2; i++) {
        EVAL_OK(calls[i]);
        ray_mem_trace_t tr;
        TEST_ASSERT_TRUE(ray_mem_trace_begin());
        ray_t* r = ray_eval_str(calls[i]);
        ray_mem_trace_end(&tr);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && ray_len(r) == 4);
        int64_t last = ((int64_t*)ray_data(r))[3];
        ray_release(r);
        TEST_ASSERT_EQ_I(last, 1);
        if (!i) base = tr.alloc_count;
        TEST_ASSERT_FMT((int64_t)tr.alloc_count <= base + 2, "unused: %lld vs %lld", (long long)tr.alloc_count, (long long)base);
    }
    PASS();
#else
    SKIP("requires the DEBUG allocation trace");
#endif
}

static test_result_t test_compile_global_count_3174(void) {
#ifdef DEBUG
    EVAL_OK("(set scZ 33)");
    return check_scalar_count_3174(
        "((fn [a] (at (select {a: (sum v) q: a r: ((fn [x] (+ x a)) v) s: (count scZ) from: scT}) 'r)) 1000)");
#else
    SKIP("requires the DEBUG allocation trace");
#endif
}

static test_result_t test_compile_captured_count_3174(void) {
#ifdef DEBUG
    static const char* const bodies[] = { "a", "(do a)", "(+ a 0)",
        "0 a", "(let b a) b", "(do (let b a) b)" };
    for (size_t i = 0; i < sizeof bodies / sizeof *bodies; i++) {
        char src[256];
        snprintf(src, sizeof src, "((fn [a] (at (select {a: (sum v) q: ((fn [x] (+ x a)) v) "
                 "s: (count (do (let f (fn [] %s)) (f))) from: scT}) 'q)) [7 8 9])", bodies[i]);
        test_result_t result = check_scalar_count_3174(src);
        if (result.status != TEST_PASS) return result;
    }
    PASS();
#else
    SKIP("requires the DEBUG allocation trace");
#endif
}

static test_result_t test_compile_scalar_count_3174(void) {
#ifdef DEBUG
    test_result_t result = check_scalar_count_3174(
        "((fn [a] (at (select {a: (sum v) q: a r: ((fn [x] (+ x a)) v) s: (count a) from: scT}) 'r)) 1000)");
    if (result.status != TEST_PASS) return result;
    result = check_scalar_count_3174(
        "((fn [a] (at (select {a: (sum v) q: a r: ((fn [x] (abs (+ x (+ a 0)))) v) "
        "s: (count a) p: (sum (do 5)) from: scT}) 'r)) 1000)");
    if (result.status != TEST_PASS) return result;
    static const char* const sums[] = { "(sum 5)", "(sum (do 5))", "(+ (sum 5) 0)",
        "(if true (sum 5) 0)", "(sum (do (let x 5) x))" };
    for (size_t i = 0; i < sizeof sums / sizeof *sums; i++) {
        char src[256];
        snprintf(src, sizeof src, "((fn [a] (at (select {a: (sum v) q: a r: ((fn [x] (+ x a)) v) "
                 "s: (count a) p: %s from: scT}) 'r)) 1000)", sums[i]);
        result = check_scalar_count_3174(src);
        if (result.status != TEST_PASS) return result;
    }
    PASS();
#else
    SKIP("requires the DEBUG allocation trace");
#endif
}

/* The same walk with each allocation of the query failed in turn: the
 * answer is the length error or oom, never another, and the notes are
 * dropped on every path (the sanitizer build sees a leak). */
static test_result_t test_compile_nested_helper_cond_walk_oom(void) {
#ifdef DEBUG
    EVAL_OK("(set nvU (table [v w k] (list [1 2 3] [10 20 30] [0 0 1])))");
    EVAL_OK("(set nvN [4 5 6])");
    EVAL_OK("(set nvT (fn [x] (if (> x 1) (+ x 1) x)))");
    const char* src = "(update {r: (nvT (nvT (nvT (nvT (nvT (nvT (+ v nvN))))))) from: nvU by: k})";
    const char* msg = "expr eval: binary op operand lengths must match, got 2 and 3";
    ray_mem_trace_t tr;
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    ray_key_pure_cond_notes_for_test = 0;
    ray_t* r = ray_eval_str(src);
    ray_mem_trace_end(&tr);
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r) && !strcmp(ray_err_code(r), "length") && !strcmp(ray_err_msg(r), msg));
    ray_error_free(r);
    TEST_ASSERT_TRUE(ray_key_pure_cond_notes_for_test > 32);   /* the notes grew their table */
    int64_t failed = 0;
    for (int64_t nth = 1; nth <= (int64_t)tr.alloc_count + 4; nth++) {
        ray_alloc_fail_set_for_test(nth, 1);
        r = ray_eval_str(src);
        ray_alloc_fail_set_for_test(0, 0);
        TEST_ASSERT_FMT(r && RAY_IS_ERR(r), "allocation %lld: no error", (long long)nth);
        const char* code = ray_err_code(r);
        if (!strcmp(code, "oom")) failed++;
        /* the length error, its message too unless its own allocation failed */
        else TEST_ASSERT_FMT(!strcmp(code, "length") && (!ray_err_msg(r) || !strcmp(ray_err_msg(r), msg)), "allocation %lld: %s %s",
                             (long long)nth, code, ray_err_msg(r) ? ray_err_msg(r) : "");
        ray_error_free(r);
        ray_error_clear();
    }
    TEST_ASSERT_TRUE(failed > 0);
    r = ray_eval_str(src);
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r) && !strcmp(ray_err_code(r), "length") && !strcmp(ray_err_msg(r), msg));
    ray_error_free(r);
    PASS();
#else
    SKIP("requires the allocation test seam (DEBUG)");
#endif
}

/* ════════════════════════════════════════════════════════════════════
 * 29b. the scan for a window that may bind a name (#2081) holds the guard
 *     too: it walks the body before any of it compiles, through the forms
 *     in tail position and then into each, so on a 128 KB thread the
 *     2000-level body of 29 overflowed it in a sanitizer build.  It gives
 *     the body up to the tree walker as the compile does.
 * ════════════════════════════════════════════════════════════════════ */
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
static void* scan_small_stack_worker(void* out) {
    ray_vm_t* vm = malloc(sizeof *vm);   /* too large for this stack */
    if (!vm) return NULL;
    ray_vm_init(vm, -1);
    __VM = vm;
    ray_t *r = ray_eval_str("(deeps 7)");
    *(int64_t*)out = (r && !RAY_IS_ERR(r) && r->type == -RAY_I64) ? r->i64 : -1;
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    if (vm->raise_val) ray_release(vm->raise_val);
    if (vm->return_val) ray_release(vm->return_val);
    if (vm->trace) ray_release(vm->trace);
    __VM = NULL;
    free(vm);
    return NULL;
}
#endif

static test_result_t test_compile_window_scan_small_stack(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    EVAL_OK("(set wrapS (fn [inner] (concat (take (parse \"(if true 0)\") 2) (enlist inner))))");
    EVAL_OK("(set buildS (fn [n] (let a (parse \"x\")) (times n (let a (wrapS a))) a))");
    EVAL_OK("(set deepS (buildS 2000))");
    /* (fn [x] (if false deepS x)): the `if`'s results are in tail position */
    EVAL_OK("(set deeps (eval (concat (take (parse \"(fn [x] 0)\") 2) "
              "(enlist (concat (take (parse \"(if false 0)\") 2) (list deepS (parse \"x\")))))))");
    pthread_attr_t attr; pthread_t worker; int64_t got = -2;
    TEST_ASSERT_EQ_I(pthread_attr_init(&attr), 0);
#if defined(RAY_OS_LINUX) && defined(RAY_STACK_SANITIZED)
    /* Linux thread-local storage and sanitizer frames leave too little
     * of 128 KiB for evaluation. At 256 KiB the scan still hits the guard. */
    const size_t stack_kb = 256;
#else
    const size_t stack_kb = 128;
#endif
    int rc = pthread_attr_setstacksize(&attr, stack_kb * 1024);
    if (!rc) rc = pthread_create(&worker, &attr, scan_small_stack_worker, &got);
    pthread_attr_destroy(&attr);
    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_EQ_I(pthread_join(worker, NULL), 0);
    TEST_ASSERT_EQ_I(got, 7);
    EVAL_I64("(deeps 9)", 9);
    PASS();
#else
    SKIP("requires POSIX thread stack attributes");
#endif
}

/* ════════════════════════════════════════════════════════════════════
 * 29c. a window's names kept past it (#2081) need the spill frame's
 *     record: each allocation of the call failed in turn, the call
 *     answers the name's value or raises, never reading the name as
 *     unbound, which it did when the failed record dropped the name.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_window_spill_alloc_fail(void) {
#ifdef DEBUG
    const char* src = "((fn [] (eval (parse \"(let w 3)\")) w))";
    ray_mem_trace_t tr;
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    ray_t* r = ray_eval_str(src);
    ray_mem_trace_end(&tr);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == 3);
    ray_release(r);
    int64_t failed = 0;
    for (int64_t nth = 1; nth <= (int64_t)tr.alloc_count + 4; nth++) {
        ray_alloc_fail_set_for_test(nth, 1);
        r = ray_eval_str(src);
        ray_alloc_fail_set_for_test(0, 0);
        if (r && RAY_IS_ERR(r)) {
            const char* code = ray_err_code(r);
            TEST_ASSERT_FMT(strcmp(code, "name") != 0,
                            "allocation %lld: the name read as unbound", (long long)nth);
            failed++;
            ray_error_free(r);
        } else {
            TEST_ASSERT_FMT(r && r->type == -RAY_I64 && r->i64 == 3,
                            "allocation %lld: a wrong value", (long long)nth);
            ray_release(r);
        }
        ray_error_clear();
    }
    TEST_ASSERT_TRUE(failed > 0);
    EVAL_I64("((fn [] (eval (parse \"(let w 3)\")) w))", 3);
    PASS();
#else
    SKIP("requires the allocation test seam (DEBUG)");
#endif
}

/* ════════════════════════════════════════════════════════════════════
 * 30. a global rebound on one thread while another calls (#2028)
 *     rbwait, run on a second thread, calls rbg until rbg stops answering
 *     3; rbg called rbk = count once already, so its code holds count.
 *     The main thread rebinds rbk to a builtin that answers 3 too, to a
 *     lambda, and to count again before first: the caller's next call must
 *     answer first's 1.  When the code kept count, the loop ran to its
 *     bound and answered 3.  Everything either thread runs is compiled and
 *     every value the main thread binds is made before the second thread
 *     starts: during the race the main thread only writes the global.
 * ════════════════════════════════════════════════════════════════════ */
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
typedef struct { _Atomic int started; int64_t got; } rebind_thr_t;
static void* rebind_caller(void* raw) {
    rebind_thr_t* t = raw;
    ray_vm_t vm;
    ray_vm_init(&vm, -1);
    __VM = &vm;
    ray_rc_sync = true;
    atomic_store(&t->started, 1);
    ray_t *r = ray_eval_str("(rbwait 20000000)");
    t->got = (r && !RAY_IS_ERR(r) && r->type == -RAY_I64) ? r->i64 : -1;
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    if (vm.raise_val) ray_release(vm.raise_val);
    if (vm.return_val) ray_release(vm.return_val);
    if (vm.trace) ray_release(vm.trace);
    __VM = NULL;
    return NULL;
}
#endif

static test_result_t test_compile_rebind_other_thread(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    EVAL_OK("(set rbk count)");
    EVAL_OK("(set rbg (fn [] (rbk [1 2 3])))");
    EVAL_I64("(rbg)", 3);
    EVAL_OK("(set rbl (fn [x] 3))");
    EVAL_I64("(rbl 0)", 3);
    EVAL_OK("(set rbwait (fn [n] (let c 0) (let v 3) "
            "(while (and (== v 3) (< c n)) (let v (rbg)) (let c (+ c 1))) v))");
    EVAL_I64("(rbwait 1)", 3);
    int64_t rbk = ray_sym_intern("rbk", 3);
    static const char* const names[] = { "last", "rbl", "count", "first" };
    ray_t* vals[4];
    for (int i = 0; i < 4; i++) {
        vals[i] = ray_env_get_global(ray_sym_intern(names[i], strlen(names[i])));
        TEST_ASSERT_NOT_NULL(vals[i]);
        ray_retain(vals[i]);
    }
    rebind_thr_t t = { 0, -2 };
    atomic_store(&ray_parallel_flag, 1);
    ray_rc_sync = true;
    pthread_t caller;
    int rc = pthread_create(&caller, NULL, rebind_caller, &t);
    if (!rc) {
        while (!atomic_load(&t.started)) sched_yield();
        ray_sleep_ms(20);   /* the caller is in its loop when the rebinds land */
        for (int i = 0; i < 4; i++) ray_env_set(rbk, vals[i]);
        pthread_join(caller, NULL);
    }
    atomic_store(&ray_parallel_flag, 0);
    ray_rc_sync = false;
    for (int i = 0; i < 4; i++) ray_release(vals[i]);
    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_EQ_I(t.got, 1);
    EVAL_I64("(rbg)", 1);
    PASS();
#else
    SKIP("requires POSIX threads");
#endif
}

/* ════════════════════════════════════════════════════════════════════
 * 31. a `let` in one thread's frame while another thread calls (#2038)
 *     shg called shk = count once, so its code holds count.  A second
 *     thread calls shg in a loop: no frame of its own binds shk, so every
 *     call answers 3.  Meanwhile the main thread, inside a `do` whose
 *     `let` binds shk to first, calls shg in a loop: every call answers 1.
 *     The code is shared and the frame is the main thread's: the second
 *     thread's calls must not mark the site as answering count for both.
 *     Everything is compiled and the `do` parsed before the second thread
 *     starts, and the main thread evaluates it nested.
 * ════════════════════════════════════════════════════════════════════ */
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
typedef struct { _Atomic int started; int64_t got; } shadow_thr_t;
static void* shadow_caller(void* raw) {
    shadow_thr_t* t = raw;
    ray_vm_t vm;
    ray_vm_init(&vm, -1);
    __VM = &vm;
    ray_rc_sync = true;
    atomic_store(&t->started, 1);
    ray_t *r = ray_eval_str("(shloop 300000 3)");
    t->got = (r && !RAY_IS_ERR(r) && r->type == -RAY_I64) ? r->i64 : -1;
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    if (vm.raise_val) ray_release(vm.raise_val);
    if (vm.return_val) ray_release(vm.return_val);
    if (vm.trace) ray_release(vm.trace);
    __VM = NULL;
    return NULL;
}
#endif

static test_result_t test_compile_let_shadow_other_thread(void) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    EVAL_OK("(set shk count)");
    EVAL_OK("(set shg (fn [] (shk [1 2 3])))");
    EVAL_I64("(shg)", 3);
    /* how many of n calls of shg answered `want` */
    EVAL_OK("(set shloop (fn [n want] (let c 0) (let ok 0) "
            "(while (< c n) (if (== (shg) want) (let ok (+ ok 1))) (let c (+ c 1))) ok))");
    EVAL_I64("(shloop 1 3)", 1);
    EVAL_I64("(do (let shk first) (shloop 1 1))", 1);
    ray_t* ast = ray_parse("(do (let shk first) (shloop 300000 1))");
    TEST_ASSERT_TRUE(ast && !RAY_IS_ERR(ast));
    shadow_thr_t t = { 0, -2 };
    atomic_store(&ray_parallel_flag, 1);
    ray_rc_sync = true;
    pthread_t caller;
    int64_t mine = -2;
    int rc = pthread_create(&caller, NULL, shadow_caller, &t);
    if (!rc) {
        while (!atomic_load(&t.started)) sched_yield();
        ray_sleep_ms(5);   /* the caller is in its loop while the `let` holds */
        /* one level down, as a nested evaluation: only a top-level one
         * clears the process's progress span, which the other thread's
         * top-level evaluation clears */
        __VM->eval_depth++;
        ray_t* r = ray_eval(ast);
        __VM->eval_depth--;
        mine = (r && !RAY_IS_ERR(r) && r->type == -RAY_I64) ? r->i64 : -1;
        if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
        pthread_join(caller, NULL);
    }
    atomic_store(&ray_parallel_flag, 0);
    ray_rc_sync = false;
    ray_release(ast);
    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_EQ_I(mine, 300000);
    TEST_ASSERT_EQ_I(t.got, 300000);
    EVAL_I64("(shg)", 3);
    PASS();
#else
    SKIP("requires POSIX threads");
#endif
}

/* ════════════════════════════════════════════════════════════════════
 * 32. a `let` under restriction (-U) (#2038)
 *     A restricted request binds only in frames it opened: a `let` at its
 *     top is refused and hides nothing; one inside its own `do` hides the
 *     global from a compiled call as from the interpreted one, and is gone
 *     with the `do`.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_let_shadow_restricted(void) {
    EVAL_OK("(set rsk count)");
    EVAL_OK("(set rsg (fn [] (rsk [5 6 7])))");
    EVAL_I64("(rsg)", 3);
    ray_restrict_save_t saved;
    ray_eval_restrict_enter(true, &saved);
    ray_t* refused = ray_eval_str("(let rsk first)");
    ray_t* after = ray_eval_str("(list (rsk [5 6 7]) (rsg))");
    ray_t* inner = ray_eval_str("(do (let rsk first) (list (rsk [5 6 7]) (rsg)))");
    ray_t* gone = ray_eval_str("(list (rsk [5 6 7]) (rsg))");
    ray_eval_restrict_leave(&saved);
    bool access = refused && RAY_IS_ERR(refused) &&
                  strcmp(ray_err_code(refused), "access") == 0;
    ray_t* fmt[3] = { after, inner, gone };
    char got[3][32] = { "", "", "" };
    for (int i = 0; i < 3; i++) {
        if (fmt[i] && !RAY_IS_ERR(fmt[i])) {
            ray_t* f = ray_fmt(fmt[i], 0);
            if (f && !RAY_IS_ERR(f))
                snprintf(got[i], sizeof got[i], "%.*s", (int)ray_str_len(f), ray_str_ptr(f));
            if (f) { if (RAY_IS_ERR(f)) ray_error_free(f); else ray_release(f); }
        }
        if (fmt[i]) { if (RAY_IS_ERR(fmt[i])) ray_error_free(fmt[i]); else ray_release(fmt[i]); }
    }
    if (refused) { if (RAY_IS_ERR(refused)) ray_error_free(refused); else ray_release(refused); }
    TEST_ASSERT_TRUE(access);
    TEST_ASSERT_STR_EQ(got[0], "[3 3]");
    TEST_ASSERT_STR_EQ(got[1], "[5 5]");
    TEST_ASSERT_STR_EQ(got[2], "[3 3]");
    EVAL_I64("(rsg)", 3);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 33. pmap under a frame `let` (#2038)
 *     The calling thread reads the frame and a pool worker does not, so a
 *     function calling a name the `let` hides is not proven for the workers:
 *     pmap answers as map does, on every run, for a function that already
 *     ran while the name held count and for one first compiled inside the
 *     pmap.  A clock that moves 1 ms a reading, read by the probe and by
 *     the workers, makes every call look heavy, so the rest goes to the
 *     workers whenever the proof allows;
 *     the workers' element count shows which route ran.  Named for the TSan
 *     job's `parallel` filter.
 * ════════════════════════════════════════════════════════════════════ */
static _Atomic int64_t g_sp_clock;
static int64_t sp_clock(void) { return atomic_fetch_add(&g_sp_clock, 1000000) + 1000000; }

static test_result_t test_compile_let_shadow_parallel_pmap(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init(3), RAY_OK);   /* 4 with the caller */
    ray_pmap_test_clock(sp_clock);
    ray_pmap_test_task_clock(sp_clock);
    EVAL_OK("(set spL (map (fn [i] (+ (* 10 i) (til 3))) (til 1024)))");
    EVAL_OK("(set spk count)");
    EVAL_OK("(set spg (fn [x] (spk x)))");
    EVAL_I64("(spg [1])", 1);
    /* nothing hidden: the workers make most of the elements */
    int64_t c0 = ray_pmap_test_parallel_elems();
    EVAL_I64("(sum (pmap spg spL))", 3072);
    TEST_ASSERT_TRUE(ray_pmap_test_parallel_elems() > c0);
    /* the firsts: 10 times the sum of til 1024 */
    EVAL_I64("(do (let spk first) (sum (map spg spL)))", 5237760);
    int64_t c1 = ray_pmap_test_parallel_elems();
    for (int i = 0; i < 12; i++) {
        EVAL_I64("(do (let spk first) (sum (pmap spg spL)))", 5237760);
        EVAL_OK("(set sph (fn [x] (spk x)))");
        EVAL_I64("(do (let spk first) (sum (pmap sph spL)))", 5237760);
    }
    TEST_ASSERT_EQ_I(ray_pmap_test_parallel_elems(), c1);   /* all on this thread */
    /* the frame gone: the global, on the workers again */
    EVAL_I64("(sum (pmap spg spL))", 3072);
    TEST_ASSERT_TRUE(ray_pmap_test_parallel_elems() > c1);
    ray_pmap_test_clock(NULL);
    ray_pmap_test_task_clock(NULL);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init(0), RAY_OK);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 33b. pmap judges a builtin by its own object, not by what its name is
 *      bound to now (#2115)
 *     rand reached through another name, with its own name rebound to +,
 *     is still rand: impure, so every element runs on this thread.  neg
 *     reached through another name, with its own name rebound to a lambda,
 *     is still neg: pure, so the workers make most of the elements.  The
 *     same clock as test 33 makes every call look heavy.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_rebound_builtin_parallel_pmap(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init(3), RAY_OK);   /* 4 with the caller */
    ray_pmap_test_clock(sp_clock);
    ray_pmap_test_task_clock(sp_clock);
    EVAL_OK("(set rbL (til 1024))");
    EVAL_OK("(set rbr rand)");
    EVAL_OK("(set rand +)");
    EVAL_OK("(set rbf (fn [x] (+ x (count (rbr 3 10)))))");
    int64_t c0 = ray_pmap_test_parallel_elems();
    EVAL_I64("(sum (pmap rbf rbL))", 526848);
    TEST_ASSERT_EQ_I(ray_pmap_test_parallel_elems(), c0);   /* all on this thread */
    EVAL_OK("(set rand rbr)");
    EVAL_OK("(set rbn neg)");
    EVAL_OK("(set neg (fn [x] x))");
    EVAL_OK("(set rbg (fn [x] (rbn x)))");
    EVAL_I64("(sum (pmap rbg rbL))", -523776);
    TEST_ASSERT_TRUE(ray_pmap_test_parallel_elems() > c0);
    EVAL_OK("(set neg rbn)");
    ray_pmap_test_clock(NULL);
    ray_pmap_test_task_clock(NULL);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init(0), RAY_OK);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 34. A head that gives a symbol under -U (#2026)
 *     The symbol names a function, which takes the restriction as the same
 *     call at the top level does: a restricted builtin, unary or variadic,
 *     is refused with access in a compiled function as on the tree walker,
 *     an unrestricted one runs, and a trusted lambda runs lifted.
 * ════════════════════════════════════════════════════════════════════ */
static const char* u26_code(ray_t* r, char* buf, size_t n) {
    if (!r) snprintf(buf, n, "null");
    else if (RAY_IS_ERR(r)) snprintf(buf, n, "err:%s", ray_err_code(r));
    else {
        ray_t* f = ray_fmt(r, 0);
        if (f && !RAY_IS_ERR(f)) snprintf(buf, n, "%.*s", (int)ray_str_len(f), ray_str_ptr(f));
        else snprintf(buf, n, "fmt?");
        if (f) { if (RAY_IS_ERR(f)) ray_error_free(f); else ray_release(f); }
    }
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    return buf;
}

static test_result_t test_compile_symbol_head_restricted(void) {
    EVAL_OK("(set u26rd (fn [] ('read \"/nonexistent-2026\")))");
    EVAL_OK("(set u26cv (fn [] ((first ['.csv.read]) \"/nonexistent-2026.csv\")))");
    EVAL_OK("(set u26ct (fn [] ((first ['count]) [1 2 3])))");
    EVAL_OK("(set u26tr (fn [p] (read p)))");
    EVAL_OK("(.sys.trust 'u26tr)");
    EVAL_OK("(set u26tc (fn [] ('u26tr \"/nonexistent-2026\")))");
    static const char* pairs[][2] = {
        { "('read \"/nonexistent-2026\")",                       "(u26rd)" },
        { "((first ['.csv.read]) \"/nonexistent-2026.csv\")",   "(u26cv)" },
        { "((first ['count]) [1 2 3])",                          "(u26ct)" },
        { "('u26tr \"/nonexistent-2026\")",                     "(u26tc)" },
    };
    static const char* want[] = { "err:access", "err:access", "3", NULL };
    char top[4][64], fun[4][64];
    ray_restrict_save_t saved;
    ray_eval_restrict_enter(true, &saved);
    for (int i = 0; i < 4; i++) {
        u26_code(ray_eval_str(pairs[i][0]), top[i], sizeof top[i]);
        u26_code(ray_eval_str(pairs[i][1]), fun[i], sizeof fun[i]);
    }
    ray_eval_restrict_leave(&saved);
    for (int i = 0; i < 4; i++) {
        TEST_ASSERT_STR_EQ(fun[i], top[i]);
        if (want[i]) TEST_ASSERT_STR_EQ(fun[i], want[i]);
    }
    /* the trusted lambda ran lifted: its read failed, not the restriction */
    TEST_ASSERT_TRUE(strncmp(fun[3], "err:", 4) == 0 && strcmp(fun[3], "err:access") != 0);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * 35. An if over a cell of a LIST column under -U (#2264)
 *     The plan stops at a cell it does not read, and the query runs once
 *     more with the if left to the evaluator: under the restriction it
 *     answers as before, and a restricted call in an arm is refused with
 *     access, as the direct call is.
 * ════════════════════════════════════════════════════════════════════ */
static test_result_t test_compile_if_cell_restricted(void) {
    EVAL_OK("(set T2264u (table [k v l] (list ['a 'a 'b] [1 2 3] (list [1 2] \"two\" 'three))))");
    static const char* q[] = {
        "(at (select {p: (if true (first l) \"q\") from: T2264u}) 'p)",
        "(at (update {p: (if true (first l) \"q\") from: T2264u}) 'p)",
        "(select {p: (if (> v 2) (first l) ('read \"/nonexistent-2264\")) from: T2264u})",
        "(select {p: (if (> v 2) ('read \"/nonexistent-2264\") (first l)) from: T2264u})",
        "(if (> [1 2 3] 2) (first (list [1 2])) ('read \"/nonexistent-2264\"))",
    };
    static const char* want[] = { "[1 2]", "err:length", "err:access", "err:access", "err:access" };
    char got[5][64];
    ray_restrict_save_t saved;
    ray_eval_restrict_enter(true, &saved);
    for (int i = 0; i < 5; i++) u26_code(ray_eval_str(q[i]), got[i], sizeof got[i]);
    ray_eval_restrict_leave(&saved);
    for (int i = 0; i < 5; i++) TEST_ASSERT_STR_EQ(got[i], want[i]);
    PASS();
}

/* ════════════════════════════════════════════════════════════════════
 * Entry table
 * ════════════════════════════════════════════════════════════════════ */
/* One lazy handle shared by many owners on many workers (#1860), with 2 and
 * 8 workers and a graph large enough to go parallel.  A pmap over a list
 * that repeats it reads the settled handle on every worker.  A dispatch
 * whose every task reads the same unsettled handle settles it once: one
 * task wins the claim and runs the graph, whose own dispatch runs inline on
 * that worker (a dispatch made inside another does), while the others wait
 * for the result.  Every read gets the value; a failing handle settles to
 * its error, and every read raises that error, never a spent handle. */
typedef struct {
    ray_t* lazy;
    bool failing;
    _Atomic int64_t good, bad;
} shared_lazy_ctx_t;

/* One task per element: this owner's reference to the shared handle, read. */
static void shared_lazy_task(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    shared_lazy_ctx_t* c = (shared_lazy_ctx_t*)ctx;
    for (int64_t i = start; i < end; i++) {
        ray_retain(c->lazy);
        ray_t* r = ray_lazy_materialize(c->lazy);   /* consumes this reference */
        bool ok = c->failing ? (RAY_IS_ERR(r) && strcmp(ray_err_code(r), "type") == 0)
                             : (r && !RAY_IS_ERR(r) && r->len == 1003);
        if (ok) c->good++; else c->bad++;
        if (r && RAY_IS_ERR(r)) ray_error_free(r);
        else if (r) ray_release(r);
    }
}

static test_result_t test_compile_shared_lazy_pmap_settles_once(void) {
    static const uint32_t n_workers[] = { 1, 7 };   /* 2 and 8 with the caller */
    int64_t sym_l = ray_sym_intern("L1860", 5);
    for (int c = 0; c < 2; c++) {
        ray_pool_destroy();
        TEST_ASSERT_EQ_I(ray_pool_init(n_workers[c]), RAY_OK);
        for (int failing = 0; failing < 2; failing++) {
            ray_t* x = ray_eval_str(failing ? "['a 'b 'a]" : "(% (til 2000000) 1003)");
            TEST_ASSERT_TRUE(x && !RAY_IS_ERR(x));
            ray_t* lazy = ray_distinct_fn(x);
            TEST_ASSERT_TRUE(lazy && ray_is_lazy(lazy));
            if (failing) {
                ray_t* s = ray_sum_fn(lazy);         /* (sum (distinct syms)): fails when it runs */
                ray_release(lazy);
                lazy = s;
                TEST_ASSERT_TRUE(lazy && ray_is_lazy(lazy));
            }
            ray_t* lst = ray_list_new(1000);
            for (int i = 0; i < 1000 && lst && !RAY_IS_ERR(lst); i++) lst = ray_list_append(lst, lazy);
            TEST_ASSERT_TRUE(lst && !RAY_IS_ERR(lst));
            ray_release(lazy);                       /* the list holds 1000 references */
            TEST_ASSERT_EQ_I(ray_env_set(sym_l, lst), RAY_OK);
            ray_release(lst);
            ray_t* r = ray_eval_str(failing
                ? "(pmap (fn [v] (try (count v) (fn [e] (at e 'code)))) L1860)"
                : "(pmap (fn [v] (count v)) L1860)");
            TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
            TEST_ASSERT_EQ_I(r->len, 1000);
            for (int64_t i = 0; i < 1000; i++) {
                if (failing) {
                    ray_t* e = r->type == RAY_LIST ? ((ray_t**)ray_data(r))[i] : NULL;
                    int64_t code = r->type == RAY_SYM ? ((int64_t*)ray_data(r))[i]
                                 : e && e->type == -RAY_SYM ? e->i64 : -1;
                    TEST_ASSERT_EQ_I(code, ray_sym_intern("type", 4));
                } else {
                    TEST_ASSERT_EQ_I(((int64_t*)ray_data(r))[i], 1003);
                }
            }
            ray_release(r);

            /* every task of a dispatch reads one unsettled shared handle */
            ray_t* y = ray_eval_str(failing ? "['a 'b 'a]" : "(% (til 2000000) 1003)");
            TEST_ASSERT_TRUE(y && !RAY_IS_ERR(y));
            ray_t* l2 = ray_distinct_fn(y);
            if (failing) { ray_t* s = ray_sum_fn(l2); ray_release(l2); l2 = s; }
            TEST_ASSERT_TRUE(l2 && ray_is_lazy(l2));
            ray_retain(l2);                            /* shared from the start */
            shared_lazy_ctx_t sc = { .lazy = l2, .failing = failing != 0 };
            int64_t n_tasks = 64 * (int64_t)ray_pool_total_workers(ray_pool_get());
            ray_pool_dispatch_grain(ray_pool_get(), shared_lazy_task, &sc, n_tasks, 1);
            TEST_ASSERT_EQ_I(sc.good, n_tasks);
            TEST_ASSERT_EQ_I(sc.bad, 0);
            ray_release(l2);
            ray_release(l2);
            ray_release(y);
            ray_release(x);
        }
    }
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init(0), RAY_OK);
    PASS();
}

/* A failing lazy handle with three owners (#1860): each owner's read, a
 * materialization or an extension, raises the value's own error, never a
 * spent handle, and each error is the reader's to free. */
static test_result_t test_compile_shared_lazy_failure_for_each(void) {
    ray_t* x = ray_eval_str("['a 'b 'a]");
    TEST_ASSERT_TRUE(x && !RAY_IS_ERR(x));
    ray_t* d = ray_distinct_fn(x);
    ray_t* lazy = ray_sum_fn(d);                   /* fails when it runs */
    ray_release(d);
    TEST_ASSERT_TRUE(lazy && ray_is_lazy(lazy));
    ray_retain(lazy); ray_retain(lazy);            /* three owners */
    ray_t* e1 = ray_lazy_materialize(lazy);        /* the first owner's read */
    TEST_ASSERT_TRUE(RAY_IS_ERR(e1) && strcmp(ray_err_code(e1), "type") == 0);
    ray_error_free(e1);
    ray_t* e2 = ray_lazy_append(lazy, OP_COUNT);   /* the second owner extends it */
    TEST_ASSERT_TRUE(RAY_IS_ERR(e2) && strcmp(ray_err_code(e2), "type") == 0);
    ray_error_free(e2);
    ray_release(lazy);                             /* the second owner's reference */
    ray_t* e3 = ray_lazy_materialize(lazy);        /* the last owner's read */
    TEST_ASSERT_TRUE(RAY_IS_ERR(e3) && strcmp(ray_err_code(e3), "type") == 0);
    ray_error_free(e3);
    ray_release(x);
    PASS();
}

const test_entry_t compile_entries[] = {
    { "compile/set_inside_fn",       test_compile_set_inside_fn,       compile_setup, compile_teardown },
    { "compile/set_forces_lazy_value", test_compile_set_forces_lazy_value, compile_setup, compile_teardown },
    { "compile/set_forces_lazy_chain", test_compile_set_forces_lazy_chain, compile_setup, compile_teardown },
    { "compile/if_no_else_true",     test_compile_if_no_else_true,     compile_setup, compile_teardown },
    { "compile/if_no_else_false",    test_compile_if_no_else_false,    compile_setup, compile_teardown },
    { "compile/if_forces_lazy_condition", test_compile_if_forces_lazy_condition, compile_setup, compile_teardown },
    { "compile/shared_lazy_reads_again", test_compile_shared_lazy_reads_again, compile_setup, compile_teardown },
    { "compile/do_inside_fn",        test_compile_do_inside_fn,        compile_setup, compile_teardown },
    { "compile/do_multi_exprs",      test_compile_do_multi_exprs,      compile_setup, compile_teardown },
    { "compile/nested_fn",           test_compile_nested_fn,           compile_setup, compile_teardown },
    { "compile/try_inside_fn_ok",    test_compile_try_inside_fn_ok,    compile_setup, compile_teardown },
    { "compile/try_inside_fn_err",   test_compile_try_inside_fn_err,   compile_setup, compile_teardown },
    { "compile/try_div_zero",        test_compile_try_div_zero,        compile_setup, compile_teardown },
    { "compile/self_recursive",      test_compile_self_recursive,      compile_setup, compile_teardown },
    { "compile/self_tail_recursive", test_compile_self_tail_recursive, compile_setup, compile_teardown },
    { "compile/and_special_form",    test_compile_and_special_form,    compile_setup, compile_teardown },
    { "compile/or_special_form",     test_compile_or_special_form,     compile_setup, compile_teardown },
    { "compile/vector_literal",      test_compile_vector_literal,      compile_setup, compile_teardown },
    { "compile/f64_mixed_literal_null_slot_is_nan",
                                     test_compile_f64_mixed_literal_null_slot_is_nan,
                                                                       compile_setup, compile_teardown },
    { "compile/f64_cast_i64_null_slot_is_nan",
                                     test_compile_f64_cast_i64_null_slot_is_nan,
                                                                       compile_setup, compile_teardown },
    { "compile/i32_cast_i64_null_slot_is_sentinel",
                                     test_compile_i32_cast_i64_null_slot_is_sentinel,
                                                                       compile_setup, compile_teardown },
    { "compile/i16_cast_i32_null_slot_is_sentinel",
                                     test_compile_i16_cast_i32_null_slot_is_sentinel,
                                                                       compile_setup, compile_teardown },
    { "compile/i64_cast_i32_null_slot_is_sentinel",
                                     test_compile_i64_cast_i32_null_slot_is_sentinel,
                                                                       compile_setup, compile_teardown },
    { "compile/i64_scalar_null_propagation_slot_is_sentinel",
                                     test_compile_i64_scalar_null_propagation_slot_is_sentinel,
                                                                       compile_setup, compile_teardown },
    { "compile/update_promo_f64_to_i64_null_slot_is_sentinel",
                                     test_compile_update_promo_f64_to_i64_null_slot_is_sentinel,
                                                                       compile_setup, compile_teardown },
    { "compile/update_promo_i64_to_f64_null_slot_is_sentinel",
                                     test_compile_update_promo_i64_to_f64_null_slot_is_sentinel,
                                                                       compile_setup, compile_teardown },
    { "compile/update_atom_broadcast_i64_null_slot_is_sentinel",
                                     test_compile_update_atom_broadcast_i64_null_slot_is_sentinel,
                                                                       compile_setup, compile_teardown },
    { "compile/update_atom_broadcast_where_i64_null_slot_is_sentinel",
                                     test_compile_update_atom_broadcast_where_i64_null_slot_is_sentinel,
                                                                       compile_setup, compile_teardown },
    { "compile/group_by_i64_null_key_slot_is_sentinel",
                                     test_compile_group_by_i64_null_key_slot_is_sentinel,
                                                                       compile_setup, compile_teardown },
    { "compile/pivot_i64_null_key_slot_is_sentinel",
                                     test_compile_pivot_i64_null_key_slot_is_sentinel,
                                                                       compile_setup, compile_teardown },
    { "compile/temporal_extract_null_slot_is_sentinel",
                                     test_compile_temporal_extract_null_slot_is_sentinel,
                                                                       compile_setup, compile_teardown },
    { "compile/strlen_null_slot_is_sentinel",
                                     test_compile_strlen_null_slot_is_sentinel,
                                                                       compile_setup, compile_teardown },
    { "compile/overflow_neg_int64_min_slot_is_null_i64",
                                     test_compile_overflow_neg_int64_min_slot_is_null_i64,
                                                                       compile_setup, compile_teardown },
    { "compile/median_per_group_all_null_slot_is_nan",
                                     test_compile_median_per_group_all_null_slot_is_nan,
                                                                       compile_setup, compile_teardown },
    { "compile/let_reserved_name",   test_compile_let_reserved_name,   compile_setup, compile_teardown },
    { "compile/unary_wrong_arity",   test_compile_unary_wrong_arity,   compile_setup, compile_teardown },
    { "compile/binary_wrong_arity",  test_compile_binary_wrong_arity,  compile_setup, compile_teardown },
    { "compile/lambda_call",         test_compile_lambda_call,         compile_setup, compile_teardown },
    { "compile/large_const_pool",    test_compile_large_const_pool,    compile_setup, compile_teardown },
    { "compile/pool_loadconst_w_at_limit", test_compile_pool_loadconst_w_at_limit, compile_setup, compile_teardown },
    { "compile/pool_loadconst_w_over",     test_compile_pool_loadconst_w_over,     compile_setup, compile_teardown },
    { "compile/pool_pathget_at_limit",     test_compile_pool_pathget_at_limit,     compile_setup, compile_teardown },
    { "compile/pool_pathget_over",         test_compile_pool_pathget_over,         compile_setup, compile_teardown },
    { "compile/pool_shares_constants",     test_compile_pool_shares_constants,     compile_setup, compile_teardown },
    { "compile/many_symbols",        test_compile_many_symbols,        compile_setup, compile_teardown },
    { "compile/code_buffer_grow",    test_compile_code_buffer_grow,    compile_setup, compile_teardown },
    { "compile/if_with_else",        test_compile_if_with_else,        compile_setup, compile_teardown },
    { "compile/if_with_else_false",  test_compile_if_with_else_false,  compile_setup, compile_teardown },
    { "compile/empty_list_expr",     test_compile_empty_list_expr,     compile_setup, compile_teardown },
    { "compile/multi_body_exprs",    test_compile_multi_body_exprs,    compile_setup, compile_teardown },
    { "compile/bool_literal",        test_compile_bool_literal,        compile_setup, compile_teardown },
    { "compile/float_literal",       test_compile_float_literal,       compile_setup, compile_teardown },
    { "compile/signed_zero_constants", test_compile_signed_zero_constants, compile_setup, compile_teardown },
    { "compile/let_rebind",          test_compile_let_rebind,          compile_setup, compile_teardown },
    { "compile/const_dedup",         test_compile_const_dedup,         compile_setup, compile_teardown },
    { "compile/compile_reset",       test_compile_ray_compile_reset,   compile_setup, compile_teardown },
    { "compile/already_compiled",    test_compile_already_compiled,    compile_setup, compile_teardown },
    { "compile/head_is_lambda",      test_compile_head_is_lambda_literal, compile_setup, compile_teardown },
    { "compile/self_zero_args",      test_compile_self_zero_args,      compile_setup, compile_teardown },
    { "compile/let_shadow_other_thread", test_compile_let_shadow_other_thread, compile_setup, compile_teardown },
    { "compile/let_shadow_restricted",   test_compile_let_shadow_restricted,   compile_setup, compile_teardown },
    { "compile/let_shadow_parallel_pmap", test_compile_let_shadow_parallel_pmap, compile_setup, compile_teardown },
    { "compile/rebound_builtin_parallel_pmap", test_compile_rebound_builtin_parallel_pmap, compile_setup, compile_teardown },
    { "compile/symbol_head_restricted", test_compile_symbol_head_restricted, compile_setup, compile_teardown },
    { "compile/if_cell_restricted",     test_compile_if_cell_restricted,     compile_setup, compile_teardown },
    { "compile/default_switch_case", test_compile_default_switch_case, compile_setup, compile_teardown },
    { "compile/depth_guard_small_stack", test_compile_depth_guard_small_stack, compile_setup, compile_teardown },
    { "compile/depth_guard_large_stack", test_compile_depth_guard_large_stack, compile_setup, compile_teardown },
    { "compile/plan_depth_small_stack", test_compile_plan_depth_small_stack, compile_setup, compile_teardown },
    { "compile/plan_deep_sum_8mb_stack", test_compile_plan_deep_sum_8mb_stack, compile_setup, compile_teardown },
    { "compile/fv_subst_deep_8mb_stack", test_compile_fv_subst_deep_8mb_stack, compile_setup, compile_teardown },
    { "compile/nest_walks_small_stack", test_compile_nest_walks_small_stack, compile_setup, compile_teardown },
    { "compile/update_plan_graphs", test_compile_update_plan_graphs, compile_setup, compile_teardown },
    { "compile/rowif_registry_small_stack", test_compile_rowif_registry_small_stack, compile_setup, compile_teardown },
    { "compile/effect_limit_cold_process", test_compile_effect_limit_cold_process, compile_setup, compile_teardown },
    { "compile/effect_shapes_cold_process", test_compile_effect_shapes_cold_process, compile_setup, compile_teardown },
    { "compile/arith_nest_cold_process", test_compile_arith_nest_cold_process, compile_setup, compile_teardown },
    { "compile/plan_depth_helpers", test_compile_plan_depth_helpers, compile_setup, compile_teardown },
    { "compile/nested_helper_vector_plan_linear", test_compile_nested_helper_vector_plan_linear, compile_setup, compile_teardown },
    { "compile/nested_helper_group_eval_linear", test_compile_nested_helper_group_eval_linear, compile_setup, compile_teardown },
    { "compile/nested_helper_where_walk_linear", test_compile_nested_helper_where_walk_linear, compile_setup, compile_teardown },
    { "compile/shared_guard_3174", test_compile_shared_guard_3174, compile_setup, compile_teardown },
    { "compile/free_vec_route_3584", test_compile_free_vec_route_3584, compile_setup, compile_teardown },
    { "compile/shared_locals_3174", test_compile_shared_locals_3174, compile_setup, compile_teardown },
    { "compile/shared_list_fv_3327", test_compile_shared_list_fv_3327, compile_setup, compile_teardown },
    { "compile/shared_text_lets_3174", test_compile_shared_text_lets_3174, compile_setup, compile_teardown },
    { "compile/shared_output_reads_3174", test_compile_shared_output_reads_3174, compile_setup, compile_teardown },
    { "compile/shared_hidden_3174", test_compile_shared_hidden_3174, compile_setup, compile_teardown },
    { "compile/shared_alias_3174", test_compile_shared_alias_3174, compile_setup, compile_teardown },
    { "compile/public_output_bulk_3290", test_compile_public_output_bulk_3290, compile_setup, compile_teardown },
    { "compile/keyless_hidden_chain_linear", test_compile_keyless_hidden_chain_linear, compile_setup, compile_teardown },
    { "compile/nested_helper_mixed_vector_linear", test_compile_nested_helper_mixed_vector_linear, compile_setup, compile_teardown },
    { "compile/eval_helper_walk", test_compile_eval_helper_walk, compile_setup, compile_teardown },
    { "compile/nested_helper_cond_walk_noted", test_compile_nested_helper_cond_walk_noted, compile_setup, compile_teardown },
    { "compile/nested_helper_cond_walk_arm_fx", test_compile_nested_helper_cond_walk_arm_fx, compile_setup, compile_teardown },
    { "compile/unused_3174", test_compile_unused_3174, compile_setup, compile_teardown },
    { "compile/global_count_3174", test_compile_global_count_3174, compile_setup, compile_teardown },
    { "compile/scalar_count_3174", test_compile_scalar_count_3174, compile_setup, compile_teardown },
    { "compile/captured_count_3174", test_compile_captured_count_3174, compile_setup, compile_teardown },
    { "compile/nested_helper_cond_walk_oom", test_compile_nested_helper_cond_walk_oom, compile_setup, compile_teardown },
    { "compile/window_scan_small_stack", test_compile_window_scan_small_stack, compile_setup, compile_teardown },
    { "compile/window_spill_alloc_fail", test_compile_window_spill_alloc_fail, compile_setup, compile_teardown },
    { "compile/rebind_other_thread", test_compile_rebind_other_thread, compile_setup, compile_teardown },
    { "compile/shared_lazy_pmap_settles_once", test_compile_shared_lazy_pmap_settles_once, compile_setup, compile_teardown },
    { "compile/shared_lazy_failure_for_each", test_compile_shared_lazy_failure_for_each, compile_setup, compile_teardown },
    { NULL, NULL, NULL, NULL },
};
