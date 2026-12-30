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

#include "test.h"
#include <rayforce.h>
#include <rayforce.h>
#include "mem/heap.h"
#include "table/table.h"
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>
#include "vec/str.h"
#include "lang/eval.h"
#include "core/runtime.h"
#include "ops/internal.h"
#include "lang/format.h"   /* ray_type_name */

/* ---- Setup / Teardown -------------------------------------------------- */

static void cow_setup(void) {
    ray_heap_init();
}

static void cow_teardown(void) {
    ray_heap_destroy();
}

/* ---- retain/release basic ---------------------------------------------- */

static test_result_t test_retain_release(void) {
    ray_t* v = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));

    /* rc starts at 1 */
    TEST_ASSERT_EQ_U(v->rc, 1);

    /* retain -> rc=2 */
    ray_retain(v);
    TEST_ASSERT_EQ_U(v->rc, 2);

    /* release -> rc=1 */
    ray_release(v);
    TEST_ASSERT_EQ_U(v->rc, 1);

    /* release -> rc=0, block freed (don't access v after this) */
    ray_release(v);

    PASS();
}

/* ---- cow sole owner ---------------------------------------------------- */

static test_result_t test_cow_sole_owner(void) {
    ray_t* v = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(v);
    v->type = -RAY_I64;
    v->i64 = 42;

    /* rc=1, sole owner -> cow returns same pointer */
    ray_t* w = ray_cow(v);
    TEST_ASSERT_EQ_PTR(v, w);
    TEST_ASSERT_EQ_U(w->rc, 1);

    ray_release(w);
    PASS();
}

/* ---- cow shared -------------------------------------------------------- */

static test_result_t test_cow_shared(void) {
    ray_t* v = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(v);
    v->type = -RAY_I64;
    v->i64 = 99;

    /* retain to rc=2 (shared) */
    ray_retain(v);
    TEST_ASSERT_EQ_U(v->rc, 2);

    /* cow on shared object -> returns different pointer */
    ray_t* w = ray_cow(v);
    TEST_ASSERT_NOT_NULL(w);
    TEST_ASSERT_FALSE(RAY_IS_ERR(w));
    TEST_ASSERT_TRUE((void*)w != (void*)v);

    /* Copy should have rc=1 */
    TEST_ASSERT_EQ_U(w->rc, 1);

    /* Original should have rc=1 (cow decremented from 2 to 1) */
    TEST_ASSERT_EQ_U(v->rc, 1);

    /* Value should be preserved */
    TEST_ASSERT_EQ_I(w->type, -RAY_I64);
    TEST_ASSERT_EQ_I(w->i64, 99);

    ray_release(v);
    ray_release(w);
    PASS();
}

/* ---- null/error safety ------------------------------------------------- */

static test_result_t test_null_error_safety(void) {
    /* These should not crash */
    ray_retain(NULL);
    ray_release(NULL);
    ray_t* r = ray_cow(NULL);
    TEST_ASSERT_NULL(r);

    /* Error objects (new model: ray_error returns a real ray_t with type RAY_ERROR) */
    ray_t* err = ray_error("oom", NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    ray_retain(err);
    ray_release(err);
    ray_t* r2 = ray_cow(err);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r2));
    ray_release(err);

    PASS();
}

/* ---- cow with vector data ---------------------------------------------- */

static test_result_t test_cow_vector(void) {
    /* Create a vector with actual data */
    size_t data_size = 10 * sizeof(int64_t);
    ray_t* v = ray_alloc(data_size);
    TEST_ASSERT_NOT_NULL(v);
    v->type = RAY_I64;
    v->len = 10;
    int64_t* data = (int64_t*)ray_data(v);
    for (int i = 0; i < 10; i++) {
        data[i] = (int64_t)(i * 100);
    }

    /* Share and cow */
    ray_retain(v);
    ray_t* w = ray_cow(v);
    TEST_ASSERT_NOT_NULL(w);
    TEST_ASSERT_TRUE((void*)w != (void*)v);
    TEST_ASSERT_EQ_I(w->type, RAY_I64);
    TEST_ASSERT_EQ_I(w->len, 10);

    /* Verify data was copied */
    int64_t* wdata = (int64_t*)ray_data(w);
    for (int i = 0; i < 10; i++) {
        TEST_ASSERT_EQ_I(wdata[i], (int64_t)(i * 100));
    }

    /* Modifying copy should not affect original */
    wdata[0] = 999;
    TEST_ASSERT_EQ_I(data[0], 0);

    ray_release(v);
    ray_release(w);
    PASS();
}

/* ---- block_copy retains children --------------------------------------- */

extern ray_t* ray_block_copy(ray_t* src);

static test_result_t test_block_copy_retains_children(void) {
    (void)ray_sym_init();

    int64_t vals[] = {1, 2, 3};
    ray_t* vec = ray_vec_from_raw(RAY_I64, vals, 3);
    int64_t name = ray_sym_intern("x", 1);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, name, vec);
    ray_release(vec);

    /* Tables now hold a 2-pointer block [schema, cols_list]; retaining the
     * table retains both slots.  Probe the cols list's rc rather than an
     * individual column's, since cols inside the list are owned by the list
     * (the table block doesn't reach through to bump them on copy). */
    ray_t** slots = (ray_t**)ray_data(tbl);
    ray_t* cols_list = slots[1];
    uint32_t rc_before = cols_list->rc;

    /* Copy the table block */
    ray_t* copy = ray_block_copy(tbl);
    TEST_ASSERT_NOT_NULL(copy);
    TEST_ASSERT_FALSE(RAY_IS_ERR(copy));

    /* cols-list ref count should have increased by 1 */
    uint32_t rc_after = cols_list->rc;
    TEST_ASSERT_EQ_U(rc_after, rc_before + 1);

    ray_release(copy);
    ray_release(tbl);
    ray_sym_destroy();

    PASS();
}

/* ---- Suite definition -------------------------------------------------- */

#ifdef DEBUG
/* ---- a failed growing write leaves a shared input as it was (#1857) ---- */

/* A full vector (its next append must grow it): I64 0, 1, 2, ... */
static ray_t* cow_full_i64(void) {
    ray_t* v = ray_vec_new(RAY_I64, 1);
    if (!v || RAY_IS_ERR(v)) return NULL;
    int64_t x = 0;
    while (!v->len || (size_t)v->len * sizeof(int64_t) < ray_block_data_bytes(v)) {
        ray_t* nv = ray_vec_append(v, &x);
        if (!nv || RAY_IS_ERR(nv)) return NULL;
        v = nv; x++;
    }
    return v;
}
static ray_t* cow_full_list(void) {
    ray_t* l = ray_list_new(1);
    if (!l || RAY_IS_ERR(l)) return NULL;
    while (!l->len || (size_t)l->len * sizeof(ray_t*) < ray_block_data_bytes(l)) {
        ray_t* a = ray_i64(l->len);
        ray_t* nl = ray_list_append(l, a);
        ray_release(a);
        if (!nl || RAY_IS_ERR(nl)) return NULL;
        l = nl;
    }
    return l;
}
static ray_t* cow_full_str(void) {
    ray_t* v = ray_vec_new(RAY_STR, 1);
    if (!v || RAY_IS_ERR(v)) return NULL;
    while (!v->len || (size_t)v->len * sizeof(ray_str_t) < ray_block_data_bytes(v)) {
        ray_t* nv = ray_str_vec_append(v, "a string longer than inline", 27);
        if (!nv || RAY_IS_ERR(nv)) return NULL;
        v = nv;
    }
    return v;
}

typedef ray_t* (*cow_op_t)(ray_t*);
static ray_t* op_vec_append(ray_t* v)     { int64_t x = 99; return ray_vec_append(v, &x); }
static ray_t* op_vec_append_raw(ray_t* v) { int64_t x[3] = {7, 8, 9}; return ray_vec_append_raw(v, x, 3); }
static ray_t* op_vec_reserve(ray_t* v)    { return ray_vec_reserve(v, 1000); }
static ray_t* op_vec_insert_at(ray_t* v)  { int64_t x = 99; return ray_vec_insert_at(v, 1, &x); }
static ray_t* op_str_append(ray_t* v)     { return ray_str_vec_append(v, "another long string here", 24); }
static ray_t* op_str_set(ray_t* v)        { return ray_str_vec_set(v, 0, "a replacement longer than inline", 32); }
static ray_t* op_list_append(ray_t* l)    { return ray_list_append(l, RAY_NULL_OBJ); }
static ray_t* op_list_insert_at(ray_t* l) { return ray_list_insert_at(l, 1, RAY_NULL_OBJ); }

/* The nth allocation of `op` on a shared, full input fails, for every n it
 * reaches.  A failure answers an error and leaves the input with both its
 * references, its length and its cells; a success answers a new block.
 * Returns the count of failures after the copy was made, or -1. */
static int cow_sweep(ray_t* (*make)(void), cow_op_t op) {
    int after_copy = 0;
    for (int64_t n = 1; n <= 16; n++) {
        ray_t* v = make();
        if (!v) return -1;
        ray_retain(v);                         /* a second owner: shared */
        int64_t len0 = v->len;
        size_t bytes = (size_t)len0 * (v->type == RAY_LIST ? sizeof(ray_t*) : v->type == RAY_STR ? sizeof(ray_str_t) : 8);
        void* snap = malloc(bytes ? bytes : 1);
        memcpy(snap, ray_data(v), bytes);
        ray_alloc_fail_set_for_test(n, 1);
        ray_t* r = op(v);
        bool fired = ray_alloc_fail_armed_for_test() == 0;
        ray_alloc_fail_set_for_test(0, 0);
        if (r && RAY_IS_ERR(r)) {
            bool ok = v->rc == 2 && v->len == len0 && memcmp(snap, ray_data(v), bytes) == 0;
            ray_error_free(r);
            free(snap);
            if (!ok) { fprintf(stderr, "  allocation %lld fails: the input has rc %u, len %lld (was 2, %lld)\n", (long long)n, (unsigned)v->rc, (long long)v->len, (long long)len0); return -1; }
            if (n > 1) after_copy++;
            ray_release(v); ray_release(v);    /* both owners */
        } else {
            free(snap);
            if (!r || r == v || v->rc != 1) { fprintf(stderr, "  allocation %lld: a success left rc %u (same block %d, fired %d, len %lld cap %zu)\n", (long long)n, (unsigned)v->rc, r == v, fired, (long long)v->len, ray_block_data_bytes(v)); return -1; }
            ray_release(r); ray_release(v);    /* the answer, and the other owner */
        }
        if (!fired) break;
    }
    return after_copy;
}

static test_result_t test_cow_failed_write_keeps_input(void) {
    struct { const char* name; ray_t* (*make)(void); cow_op_t op; } cases[] = {
        { "ray_vec_append",      cow_full_i64,  op_vec_append },
        { "ray_vec_append_raw",  cow_full_i64,  op_vec_append_raw },
        { "ray_vec_reserve",     cow_full_i64,  op_vec_reserve },
        { "ray_vec_insert_at",   cow_full_i64,  op_vec_insert_at },
        { "ray_str_vec_append",  cow_full_str,  op_str_append },
        { "ray_str_vec_set",     cow_full_str,  op_str_set },
        { "ray_list_append",     cow_full_list, op_list_append },
        { "ray_list_insert_at",  cow_full_list, op_list_insert_at },
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        int after = cow_sweep(cases[i].make, cases[i].op);
        TEST_ASSERT_FMT(after >= 0, "%s: a failure did not leave the shared input as it was", cases[i].name);
        TEST_ASSERT_FMT(after > 0, "%s: no failure after the copy", cases[i].name);
    }
    PASS();
}

/* #1857's repro: a select whose `format` output is added to a copy of the
 * table under an allocation failure.  A failed append to the shared schema
 * dropped the source table's reference, and the next select read the freed
 * schema (a SIGSEGV under ASan).  Every run answers the answer or `oom`, and
 * the table stays readable. */
static void cow_rt_setup(void) { ray_runtime_create(0, NULL); }
static void cow_rt_teardown(void) { ray_runtime_destroy(__RUNTIME); }

static test_result_t test_cow_table_add_col_fail(void) {
    ray_t* t = ray_eval_str("(set TB57 (table [k s v f] (list (% (til 40) 4) (at ['a 'b 'c] (% (til 40) 3)) (til 40) (as 'F64 (% (til 40) 5)))))");
    TEST_ASSERT(t && !RAY_IS_ERR(t), "setup");
    ray_release(t);
    const char* q = "(select {r: (format \"% %\" s v) from: TB57})";
    int ooms = 0;
    for (int64_t n = 1; n <= 4000; n++) {
        ray_alloc_fail_set_for_test(n, 1);
        ray_t* r = ray_eval_str(q);
        bool fired = ray_alloc_fail_armed_for_test() == 0;
        ray_alloc_fail_set_for_test(0, 0);
        if (r && RAY_IS_ERR(r)) {
            TEST_ASSERT_FMT(strcmp(ray_err_code(r), "oom") == 0, "allocation %lld fails: %s, not oom", (long long)n, ray_err_code(r));
            ray_error_free(r);
            ooms++;
        } else if (r) ray_release(r);
        ray_heap_gc();   /* a block freed too early goes back: the read below faults */
        ray_t* c = ray_eval_str("(count (select {s: s from: TB57}))");   /* the table is still whole */
        TEST_ASSERT_FMT(c && !RAY_IS_ERR(c) && c->i64 == 40, "allocation %lld fails: the table is not whole after", (long long)n);
        ray_release(c);
        if (!fired) break;
    }
    TEST_ASSERT_TRUE(ooms > 0);
    ray_t* z = ray_eval_str("(set TB57 0)");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    PASS();
}

/* assert-fact retains each column of the facts table and appends to it (a
 * copy, as the table shares it).  A failed append leaves the column with
 * that retain (#1857), which assert-fact must drop: a reference kept would
 * keep the table's columns alive after the table goes. */
static test_result_t test_cow_assert_fact_fail(void) {
    /* symbols interned once, before the trace: they are kept for good */
    ray_t* w = ray_eval_str("(assert-fact (assert-fact (datoms) 9 'age 1) 8 'age 2)");
    if (w && !RAY_IS_ERR(w)) ray_release(w); else ray_error_free(w);
    w = ray_eval_str("(set Db9 0)");   /* bound before: rebinding it frees the atom it held */
    if (w && !RAY_IS_ERR(w)) ray_release(w);
    ray_clear_error_trace();
    ray_heap_gc();
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    ray_t* t = ray_eval_str("(set Db9 (assert-fact (assert-fact (datoms) 1 'age 30) 2 'age 40))");
    TEST_ASSERT(t && !RAY_IS_ERR(t), "setup");
    ray_release(t);
    int ooms = 0;
    for (int64_t n = 1; n <= 2000; n++) {
        ray_alloc_fail_set_for_test(n, 1);
        ray_t* r = ray_eval_str("(assert-fact Db9 3 'age 50)");
        bool fired = ray_alloc_fail_armed_for_test() == 0;
        ray_alloc_fail_set_for_test(0, 0);
        if (r && RAY_IS_ERR(r)) { ray_error_free(r); ooms++; }
        else if (r) ray_release(r);
        ray_clear_error_trace();
        if (!fired) break;
    }
    ray_t* z = ray_eval_str("(set Db9 0)");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    ray_clear_error_trace();
    ray_heap_gc();
    ray_mem_trace_t tr;
    ray_mem_trace_end(&tr);
    TEST_ASSERT_TRUE(ooms > 0);
    TEST_ASSERT_FMT(tr.net_bytes == 0, "the facts table's columns outlive it: %lld bytes kept", (long long)tr.net_bytes);
    PASS();
}

#include "lang/parse.h"
/* One query under an allocation failure, for every n it reaches: of the
 * parsed tree, or of the text (parse included) when `text`.  Each run
 * answers the unfailed answer or `oom`, keeping nothing.  The oom count,
 * or -1 (reported). */
static int take_sweep_one(const char* q, bool text) {
    ray_t* ref = ray_eval_str(q);
    if (!ref || RAY_IS_ERR(ref)) { fprintf(stderr, "  %s: no reference\n", q); return -1; }
    ray_t* rf = ray_fmt(ref, 1);
    ray_release(ref);
    ray_t* parsed = ray_parse(q);
    if (!rf || RAY_IS_ERR(rf) || !parsed || RAY_IS_ERR(parsed)) return -1;
    int ooms = 0;
    for (int64_t n = 1; n <= 20000; n++) {
        ray_heap_gc();
        bool traced = ray_mem_trace_begin();
        ray_clear_error_trace();
        ray_raise_clear();
        ray_alloc_fail_set_for_test(n, 1);
        ray_t* got = text ? ray_eval_str(q) : ray_eval(parsed);
        if (!text) ray_eval_request_end();
        if (got && !RAY_IS_ERR(got) && ray_is_lazy(got)) got = ray_lazy_materialize(got);
        bool fired = ray_alloc_fail_armed_for_test() == 0;
        ray_alloc_fail_set_for_test(0, 0);
        ray_clear_error_trace();
        bool ok;
        if (ray_query_test_plan_oom()) {
            fprintf(stderr, "  %s, allocation %lld fails: the plan's oom flag left set\n", q, (long long)n);
            if (got && RAY_IS_ERR(got)) ray_error_free(got); else if (got) ray_release(got);
            ray_release(rf); ray_release(parsed);
            return -1;
        }
        if (got && RAY_IS_ERR(got)) {
            ok = strcmp(ray_err_code(got), "oom") == 0;
            if (!ok) fprintf(stderr, "  %s, allocation %lld fails: %s, not oom\n", q, (long long)n, ray_err_code(got));
            ray_error_free(got);
            ooms++;
        } else {
            ray_t* gf = got ? ray_fmt(got, 1) : NULL;
            ok = gf && !RAY_IS_ERR(gf) && ray_str_len(gf) == ray_str_len(rf) &&
                 memcmp(ray_str_ptr(gf), ray_str_ptr(rf), ray_str_len(rf)) == 0;
            if (!ok) fprintf(stderr, "  %s, allocation %lld fails: an answer, not the reference\n", q, (long long)n);
            if (gf && RAY_IS_ERR(gf)) ray_error_free(gf); else if (gf) ray_release(gf);
            if (got) ray_release(got);
        }
        ray_heap_gc();
        ray_mem_trace_t tr = {0};
        if (traced) ray_mem_trace_end(&tr);
        if (ok && tr.net_bytes != 0) {
            fprintf(stderr, "  %s, allocation %lld fails: %lld bytes kept\n", q, (long long)n, (long long)tr.net_bytes);
            ok = false;
        }
        if (!ok) { ray_release(rf); ray_release(parsed); return -1; }
        if (!fired) break;
    }
    ray_release(rf);
    ray_release(parsed);
    return ooms;
}

/* q raises `code`, with no allocation failing, and keeps nothing: its
 * second run is traced (the first warms what a run caches). */
static bool raise_keeps_nothing(const char* q, const char* code) {
    ray_t* parsed = ray_parse(q);
    if (!parsed || RAY_IS_ERR(parsed)) return false;
    bool ok = true;
    for (int run = 0; run < 2 && ok; run++) {
        ray_heap_gc();
        bool traced = run && ray_mem_trace_begin();
        ray_clear_error_trace();
        ray_raise_clear();
        ray_t* got = ray_eval(parsed);
        ray_eval_request_end();
        ok = got && RAY_IS_ERR(got) && strcmp(ray_err_code(got), code) == 0;
        if (!ok) fprintf(stderr, "  %s: %s, not %s\n", q, got && RAY_IS_ERR(got) ? ray_err_code(got) : "an answer", code);
        if (got && RAY_IS_ERR(got)) ray_error_free(got); else if (got) ray_release(got);
        ray_clear_error_trace();
        ray_heap_gc();
        ray_mem_trace_t tr = {0};
        if (traced) ray_mem_trace_end(&tr);
        if (ok && tr.net_bytes != 0) {
            fprintf(stderr, "  %s: %lld bytes kept\n", q, (long long)tr.net_bytes);
            ok = false;
        }
    }
    ray_release(parsed);
    return ok;
}

/* An output that calls around an aggregate under by: is rewritten before
 * it is evaluated; a failed allocation anywhere in the query answers `oom`
 * and keeps nothing of the rewrite, and neither does a query that raises
 * after the rewrite: the select's owned references hold it (#2257). */
static test_result_t test_cow_by_compound_fail(void) {
    static const char* const setup[] = {
        "(set T8 (table [v g h] (list [1 2 3 4 5 6] [1 1 2 2 3 3] ['a 'b 'a 'a 'b 'b])))",
        "(set in8 (fn [x] (let y (neg x)) (+ y 1)))",
        "(set pl8 (fn [x] (+ (in8 x) ((fn [z] (neg z)) x))))",
        "(set hh8 (fn [x y] (pl8 (- x y))))",
    };
    for (size_t i = 0; i < sizeof setup / sizeof *setup; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT(r && !RAY_IS_ERR(r), "setup");
        ray_release(r);
    }
    static const char* const qs[] = {
        "(select {r: (neg (sum v)) from: T8 by: g})",
        "(select {r: (pl8 (sum v)) from: T8 by: g})",
        "(select {r: (+ (neg (sum v)) (abs (max v))) from: T8 by: g})",
        "(select {r: (neg (sum v)) s: (pl8 (max v)) from: T8 by: g})",
        "(select {a: (sum v) c: v r: (neg (sum v)) s: (pl8 (max v)) from: T8 by: g})",
        "(select {r: (neg (sum v)) from: T8 by: g desc: r take: 2})",
        "(select {r: (neg (sum v)) s: (pl8 (max v)) from: T8 by: [g h]})",
        "(select {r: (+ (neg (sum v)) (pl8 (count v))) s: (hh8 (sum v) (avg v)) from: T8 by: g})",
        "(select {r: (neg (sum v)) from: (select {v: v g: g from: T8 where: (> v 1)}) by: g})",
        "(update {r: (neg (sum v)) from: T8 by: g})",
        "(select {r: (neg (sum v)) from: T8 where: (> v 1) by: g})",
        "(select {s: (- (max v) (min v)) from: T8 where: (> v 1) by: g})",
        "(select {r: (neg (sum v)) s: (pl8 (max v)) from: T8 where: (> v 1) by: g})",
        "(select {r: (neg (sum v)) s: (hh8 (max v) (min v)) from: T8 where: (> v 1) by: g})",
        /* a where: that keeps no row (#2286) */
        "(select {r: (neg (sum v)) s: (pl8 (max v)) from: T8 where: (> v 100) by: g})",
        "(select {r: (neg (sum v)) from: T8 where: (> v 100) by: g})",
        "(select {r: (pl8 (sum v)) from: T8 where: (> v 100) by: g})",
        "(select {a: (sum v) r: (+ (neg (sum v)) (abs (max v))) from: T8 where: (> v 100) by: g})",
        "(select {r: (neg (sum v)) s: (hh8 (max v) (min v)) from: T8 where: (> v 100) by: [g h]})",
    };
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++)
        TEST_ASSERT_FMT(take_sweep_one(qs[i], false) > 0, "%s: an allocation failure answered other than the answer or oom keeping nothing", qs[i]);
    static const struct { const char* q; const char* code; } raising[] = {
        { "(select {r: (neg (sum v)) from: T8 where: (> nosuch 1) by: g})", "schema" },
        { "(select {r: (neg (sum v)) from: T8 by: g take: 'x})", "domain" },
        { "(select {r: (neg (sum v)) s: (top v 0) from: T8 by: g})", "range" },
    };
    for (size_t i = 0; i < sizeof raising / sizeof *raising; i++)
        TEST_ASSERT_FMT(raise_keeps_nothing(raising[i].q, raising[i].code), "%s: not %s keeping nothing", raising[i].q, raising[i].code);
    ray_t* z = ray_eval_str("(do (set T8 0) (set in8 0) (set pl8 0) (set hh8 0))");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    PASS();
}

/* Under by:, an aggregate of an atom's membership is rewritten before
 * the query runs (#2238, #2287): its one pass, its one-row wrapper, its
 * helpers' twins, and in an update the select's value per group.  A
 * failed allocation anywhere answers the answer or `oom` and keeps no
 * byte of the rewritten forms. */
static test_result_t test_cow_in_by_fail(void) {
    static const char* const setup[] = {
        "(set Tq (table [i y k j] (list [3 1 4 1 5] ['p 'q 'p 'q 'q] [1 2 1 2 2] [4 0 4 4 7])))",
        "(set Uq (fn [v] (sum v)))",
        "(set g0q (fn [] (in 'q y)))",
        "(set g1q (fn [v] (in v y)))",
        /* each helper run once as written: a run that falls back to it
         * compiles it, and that body is its own, not the query's */
        "(Uq [1 2])",
    };
    for (size_t i = 0; i < sizeof setup / sizeof *setup; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT(r && !RAY_IS_ERR(r), "setup");
        ray_release(r);
    }
    static const char* const qs[] = {
        "(select {r: (sum (in 'q y)) from: Tq by: k})",
        "(select {r: (sum (in 3 [1 2 3])) from: Tq by: k})",
        "(select {r: (Uq (in 'q y)) s: (count (g0q)) from: Tq by: k})",
        "(select {r: (+ 1 (sum (g1q 'q))) from: Tq by: k})",
        "(select {r: (- i (sum (g0q))) from: Tq by: k})",
        "(select {r: (percentile (in 4 j) 50) s: (sum (in (as 'I32 4) j)) from: Tq by: k})",
        "(select {r: (quantile (in 4 j) 0.5) from: Tq where: (> j 0) by: k})",
        "(update {r: (sum (in 'q y)) s: (sum i) from: Tq by: k})",
        "(update {r: (- 10 (sum (in (as 'I32 4) j))) from: Tq by: k})",
        "(update {r: (- i (sum (g1q 'q))) s: (count (g0q)) from: Tq by: k})",
    };
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++)
        TEST_ASSERT_FMT(take_sweep_one(qs[i], false) > 0, "%s: an allocation failure answered other than the answer or oom keeping nothing", qs[i]);
    ray_t* z = ray_eval_str("(do (set Tq 0) (set Uq 0) (set g0q 0) (set g1q 0))");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    PASS();
}

/* Under by:, a call whose verb reads a group's value is put off, and runs
 * per group, over the column in C, or cell by cell (#2150).  A failed
 * allocation anywhere answers the answer or `oom` and keeps nothing. */
static test_result_t test_cow_by_verb_fail(void) {
    static const char* const setup[] = {
        "(set Tv (table [v g] (list [1 2 3 4 5 6] [1 1 2 2 3 3])))",
        "(set Uv [3 1 5])",
        "(set pv (fn [x] (let y (* x 2)) (% (asc y) 7)))",
        "(set iv (fn [x] (if (> x 5) (reverse x) 0)))",
        "(set mv (fn [x] (asc (as 'F64 (+ x (reverse Uv))))))",
        "(set cv (fn [x] (reverse (list x 9))))",
        "(set ov (fn [x] (if (> x 5) (reverse (+ x Uv)) (asc (+ x (desc Uv))))))",
        "(set uv (fn [x] (asc (+ x Uv))))",
        "(set nv (fn [x] (do (asc (uv x)))))",
        "(pv 1)", "(iv 1)", "(mv 1)", "(cv 1)", "(ov 1)", "(uv 1)", "(nv 1)",
    };
    for (size_t i = 0; i < sizeof setup / sizeof *setup; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT(r && !RAY_IS_ERR(r), "setup");
        ray_release(r);
    }
    static const char* const qs[] = {
        "(select {r: (+ 1 (reverse (sum v))) from: Tv by: g})",
        "(select {r: (pv (sum v)) from: Tv by: g})",
        "(select {r: (iv (sum v)) s: (+ (iv (max v)) (pv (sum v))) from: Tv by: g})",
        "(select {r: (mv (sum v)) from: Tv by: g})",
        "(select {r: (cv (sum v)) from: Tv by: g})",
        "(select {r: (and (> (max v) 3) (> (reverse (+ (max v) Uv)) 0)) from: Tv by: g})",
        "(select {r: (iv (+ (sum v) (asc (max v)))) from: Tv where: (> v 1) by: g})",
        "(select {r: (ov (sum v)) from: Tv by: g})",
        "(select {r: (uv (sum v)) from: Tv by: g})",
        "(select {r: (nv (sum v)) from: Tv by: g})",
    };
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++)
        TEST_ASSERT_FMT(take_sweep_one(qs[i], false) > 0, "%s: an allocation failure answered other than the answer or oom keeping nothing", qs[i]);
    ray_t* z = ray_eval_str("(do (set Tv 0) (set Uv 0) (set pv 0) (set iv 0) (set mv 0) (set cv 0) (set ov 0) (set uv 0) (set nv 0))");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    PASS();
}

/* A failed allocation while a query is planned answers `oom` and keeps
 * nothing: a classifier that could not build what it reads is not told
 * "not this shape" (#2301), and a helper whose inlining fails keeps none of
 * what the walk built (#2302). */
static test_result_t test_cow_plan_fail(void) {
    static const char* const setup[] = {
        "(set Tq (table [i y k j] (list [3 1 4 1 5] ['p 'q 'p 'q 'q] [1 2 1 2 2] [4 0 4 4 7])))",
        "(set Th (table [g v l] (list ['a 'a 'b 'c 'c] [1 2 3 4 5] (list [1 2] \"two\" 'three 4 \"five\"))))",
        "(set Hh (fn [g v l] (if (== (first g) 'a) v (if (== (first g) 'b) (* 1.5 v) (reverse l)))))",
        /* each helper run once as written: a run that falls back to it
         * compiles it, and that body is its own, not the query's */
        "(set Hn (fn [g v l] (if (== (first g) 'a) (as 'I32 v) (if (== (first g) 'b) v (reverse l)))))",
        "(Hh ['a] [1] (list 1))",
        "(Hn ['a] [1] (list 1))",
    };
    for (size_t i = 0; i < sizeof setup / sizeof *setup; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT(r && !RAY_IS_ERR(r), "setup");
        ray_release(r);
    }
    static const char* const qs[] = {
        "(select {r: (+ 1 (sum (in 3 [1 2 3]))) from: Tq by: k})",
        "(select {r: (+ 1 (sum true)) from: Tq by: k})",
        "(select {r: (count (in 3 [1 2 3])) from: Tq by: k})",
        "(update {r: (sum (in 3 [1 2 3])) from: Tq by: k})",
        "(select {r: (in (first y) y) from: Tq where: (> j 0)})",
        "(update {r: (in (first y) y) from: Tq where: (> j 0)})",
        "(update {l: (Hh g v l) from: Th by: g})",
        "(update {p: (Hh g v l) from: Th by: g})",
        "(update {p: (Hn g v l) from: Th by: g})",
        "(update {l: (Hn g v l) from: Th by: g})",
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++)
        if (take_sweep_one(qs[i], false) <= 0) bad++;
    /* the membership queries over a parted table read from disk */
    {
        const char* dir = ray_test_tmp("/tmp/rf_cow_planp");
        (void)ray_test_rm_rf(dir);
        char q[2048];
        for (int p = 1; p <= 2; p++) {
            TEST_PATHF(q, "(.db.splayed.set \"%s/2024.01.0%d/t/\" (table [i y k j] (list [3 1 4 1 5] ['p 'q 'p 'q 'q] [1 2 1 2 2] [4 0 4 4 7])) \"%s/.sym\")", dir, p, dir);
            ray_t* w = ray_eval_str(q);
            TEST_ASSERT_FMT(w && !RAY_IS_ERR(w), "a partition is written");
            ray_release(w);
        }
        TEST_PATHF(q, "(set Tp (.db.parted.get \"%s\" 't))", dir);
        ray_t* w = ray_eval_str(q);
        TEST_ASSERT_FMT(w && !RAY_IS_ERR(w), "the parted table is read");
        ray_release(w);
        static const char* const pqs[] = {
            "(select {r: (count (in 3 [1 2 3])) from: Tp by: k})",
            "(select {r: (+ 1 (sum (in 3 [1 2 3]))) from: Tp by: k})",
        };
        for (size_t i = 0; i < sizeof pqs / sizeof *pqs; i++)
            if (take_sweep_one(pqs[i], false) <= 0) bad++;
        ray_t* z = ray_eval_str("(set Tp 0)");
        if (z && !RAY_IS_ERR(z)) ray_release(z);
        (void)ray_test_rm_rf(dir);
    }
    /* a helper's first run compiles its body, which the helper holds: the
     * bytes go when the helper is dropped (#2302) */
    ray_t* hu = ray_eval_str("(set Hu 0)");   /* the name interned before the trace */
    if (hu && !RAY_IS_ERR(hu)) ray_release(hu);
    ray_heap_gc();
    bool traced = ray_mem_trace_begin();
    hu = ray_eval_str("(set Hu (fn [g v l] (if (== (first g) 'a) v (if (== (first g) 'b) (* 1.5 v) (reverse l)))))");
    TEST_ASSERT(hu && !RAY_IS_ERR(hu), "setup");
    ray_release(hu);
    ray_t* ur = ray_eval_str("(update {p: (Hu g v l) from: Th by: g})");
    bool answered = ur && !RAY_IS_ERR(ur);
    if (ur && RAY_IS_ERR(ur)) ray_error_free(ur); else if (ur) ray_release(ur);
    ray_t* drop = ray_eval_str("(set Hu 0)");
    if (drop && !RAY_IS_ERR(drop)) ray_release(drop);
    ray_heap_gc();
    ray_mem_trace_t tr = {0};
    if (traced) ray_mem_trace_end(&tr);
    TEST_ASSERT_FMT(answered, "the unwarmed helper's update did not answer");
    TEST_ASSERT_FMT(!traced || tr.net_bytes == 0, "%lld bytes kept after the helper was dropped", (long long)tr.net_bytes);
    ray_t* z = ray_eval_str("(do (set Tq 0) (set Th 0) (set Hh 0) (set Hn 0))");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    TEST_ASSERT_FMT(bad == 0, "%d queries answered other than the answer or oom keeping nothing", bad);
    PASS();
}

/* An output that calls a closure (#2202), however it is reached: with each
 * allocation failed in turn, the search for the call included, the answer
 * is the answer or oom, keeping nothing. */
static test_result_t test_cow_closure_fail(void) {
    static const char* const setup[] = {
        "(set Tc (table [x k g] (list [3 1 4 1 5 2] [1 2 3 4 5 6] [1 2 1 2 1 2])))",
        "(set L [1 2 3 4 5 6])",
        "(set mk (fn [n] (fn [x] (+ n (sum x)))))",
        "(set me (fn [n] (fn [x] (+ n x))))",
        "(set cS (mk 2))",
        "(set cE (me 2))",
        "(set cR ((fn [n] (fn [x] (if (> x n) (- x 1) 0))) 2))",
        "(set pS (fn [x] (+ 2 (sum x))))",
        "(set ap (fn [f y] (f y)))",
        "(set H (fn [x] (let f (mk 2)) (f x)))",
        "(set fs (list pS cS))",
        /* each run once: its compiled body is its own, not the query's */
        "(list (cS L) (cE L) (cR L) (pS L) (ap cS L) (H L) ((mk 3) L))",
    };
    for (size_t i = 0; i < sizeof setup / sizeof *setup; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT(r && !RAY_IS_ERR(r), "setup");
        ray_release(r);
    }
    static const char* const qs[] = {
        "(select {r: ((mk 3) x) from: Tc})",
        "(select {r: (cS x) from: Tc})",
        "(select {r: (+ x (cS x)) from: Tc})",
        "(select {m: (cS x) n: (cE x) o: (+ n m) from: Tc})",
        "(select {r: (H x) from: Tc where: (> k 2)})",
        "(select {r: (ap (if true cS pS) x) from: Tc})",
        "(select {r: (ap (at fs 1) x) from: Tc})",
        "(select {r: (eval (quote (cS x))) from: Tc})",
        "(select {r: (+ L (cS x)) from: Tc where: (> k 2)})",
        "(select {m: (cE x) s: (sum x) n: (+ s (sum m)) o: (+ m 1) from: Tc by: g})",
        "(select {r: (+ L (cE x)) from: Tc by: g})",
        "(update {r: (cE x) from: Tc})",
        "(update {x: (+ L (cE x)) from: Tc where: (> k 2)})",
        "(update {r: ((mk 3) x) from: Tc by: g})",
        /* proven a function of each row (clo_row) */
        "(select {r: (cR x) from: Tc by: g})",
        "(select {m: (cR x) n: (+ m (cS x)) from: Tc where: (> k 2) by: g})",
        "(update {x: (cR x) from: Tc where: (> k 2)})",
        "(update {x: (cR x) r: (cE x) from: Tc where: (> k 5)})",
        "(update {r: (cR x) from: Tc by: g})",
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++)
        if (take_sweep_one(qs[i], false) <= 0) bad++;
    ray_t* z = ray_eval_str("(do (set Tc 0) (set L 0) (set cS 0) (set cE 0) (set cR 0) (set fs 0))");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    TEST_ASSERT_FMT(bad == 0, "%d queries answered other than the answer or oom keeping nothing", bad);
    PASS();
}

/* The text of the value `name` holds, owned; NULL when it cannot be made. */
static ray_t* plan_fail_text_of(const char* name) {
    ray_t* v = ray_eval_str(name);
    if (!v || RAY_IS_ERR(v)) { if (v) ray_error_free(v); return NULL; }
    if (ray_is_lazy(v)) v = ray_lazy_materialize(v);
    ray_t* f = v && !RAY_IS_ERR(v) ? ray_fmt(v, 1) : NULL;
    if (v && !RAY_IS_ERR(v)) ray_release(v);
    if (f && RAY_IS_ERR(f)) { ray_error_free(f); return NULL; }
    return f;
}
static bool plan_fail_same_text(ray_t* a, ray_t* b) {
    return a && b && ray_str_len(a) == ray_str_len(b) && memcmp(ray_str_ptr(a), ray_str_ptr(b), ray_str_len(a)) == 0;
}

/* `q` writes the table `name` names, made afresh by `setup` before each
 * run.  With each allocation failed in turn: a run that raises raises oom
 * and has written nothing, and a run that answers answers as with none
 * failing and has written the table exactly once (#2301).  -1 on a
 * failure, else the number of runs that raised. */
/* Run after each evaluation of a sweep's setup when set: a state the
 * language does not write (share_index_setup). */
static bool (*g_pfw_setup_hook)(void);

/* T over private copies of S's columns, each sharing its index and pool
 * with S's (as ray_alloc_copy shares them): a column of T whose rows are
 * its own, whose index and pool another holds. */
static bool share_index_setup(void) {
    ray_t* S = ray_env_get(ray_sym_intern("S", 1));
    if (!S || S->type != RAY_TABLE) return false;
    ray_t* t = ray_table_new(3);
    const char* nm[] = { "s", "w", "v" };
    for (int i = 0; i < 3 && t && !RAY_IS_ERR(t); i++) {
        int64_t id = ray_sym_intern(nm[i], 1);
        ray_t* c = ray_table_slot(S, id);
        ray_t* cp = c ? ray_alloc_copy(c) : NULL;
        if (!cp || RAY_IS_ERR(cp)) { ray_release(t); return false; }
        t = ray_table_add_col(t, id, cp);
        ray_release(cp);
    }
    if (!t || RAY_IS_ERR(t)) return false;
    ray_env_set(ray_sym_intern("T", 1), t);
    ray_release(t);
    return true;
}

static int plan_fail_write_sweep(const char* setup, const char* q, const char* name) {
    ray_t* r = ray_eval_str(setup);
    if (!r || RAY_IS_ERR(r)) { fprintf(stderr, "  %s: no setup\n", setup); return -1; }
    ray_release(r);
    if (g_pfw_setup_hook && !g_pfw_setup_hook()) return -1;
    ray_t* before = plan_fail_text_of(name);
    ray_t* ans = ray_eval_str(q);
    ray_t* ansf = ans && !RAY_IS_ERR(ans) ? ray_fmt(ans, 1) : NULL;
    if (ans && RAY_IS_ERR(ans)) ray_error_free(ans); else if (ans) ray_release(ans);
    ray_t* after = plan_fail_text_of(name);
    if (!before || !ansf || RAY_IS_ERR(ansf) || !after || plan_fail_same_text(before, after)) {
        fprintf(stderr, "  %s: no reference\n", q);
        return -1;
    }
    ray_t* parsed = ray_parse(q);
    if (!parsed || RAY_IS_ERR(parsed)) return -1;
    int ooms = 0, bad = 0;
    for (int64_t n = 1; n <= 20000 && !bad; n++) {
        r = ray_eval_str(setup);
        if (!r || RAY_IS_ERR(r)) { bad = 1; break; }
        ray_release(r);
        if (g_pfw_setup_hook && !g_pfw_setup_hook()) { bad = 1; break; }
        ray_clear_error_trace();
        ray_raise_clear();
        ray_alloc_fail_set_for_test(n, 1);
        ray_t* got = ray_eval(parsed);
        ray_eval_request_end();
        bool fired = ray_alloc_fail_armed_for_test() == 0;
        ray_alloc_fail_set_for_test(0, 0);
        ray_clear_error_trace();
        if (ray_query_test_plan_oom()) {
            fprintf(stderr, "  %s, allocation %lld fails: the plan's oom flag left set\n", q, (long long)n);
            bad = 1;
        }
        ray_t* now = plan_fail_text_of(name);
        if (got && RAY_IS_ERR(got)) {
            if (strcmp(ray_err_code(got), "oom") != 0) {
                fprintf(stderr, "  %s, allocation %lld fails: %s, not oom\n", q, (long long)n, ray_err_code(got));
                bad = 1;
            } else if (!plan_fail_same_text(now, before)) {
                fprintf(stderr, "  %s, allocation %lld fails: oom, and %s was written\n", q, (long long)n, name);
                bad = 1;
            }
            ray_error_free(got);
            ooms++;
        } else {
            ray_t* gf = got ? ray_fmt(got, 1) : NULL;
            if (!plan_fail_same_text(gf, ansf)) {
                fprintf(stderr, "  %s, allocation %lld fails: an answer, not the reference\n", q, (long long)n);
                bad = 1;
            } else if (!plan_fail_same_text(now, after)) {
                fprintf(stderr, "  %s, allocation %lld fails: %s not written exactly once\n", q, (long long)n, name);
                bad = 1;
            }
            if (gf && RAY_IS_ERR(gf)) ray_error_free(gf); else if (gf) ray_release(gf);
            if (got) ray_release(got);
        }
        if (now) ray_release(now);
        if (!fired) break;
    }
    ray_release(parsed);
    ray_release(before);
    ray_release(ansf);
    ray_release(after);
    return bad ? -1 : ooms;
}

/* An update of a named table that raises oom while it is planned has
 * written nothing: the table in memory, and one read from disk (#2301). */
static test_result_t test_cow_plan_fail_write(void) {
    static const char* const mk =
        "(set T (table [i y k j v] (list [3 1 4 1 5] ['p 'q 'p 'q 'q] [1 2 1 2 2] [4 0 4 4 7] [10 20 30 40 50])))";
    static const char* const qs[] = {
        "(update {r: (in (first y) y) v: (+ v 1) from: 'T where: (> j 0)})",
        "(update {v: (+ v 1) r: (in (first y) y) from: 'T where: (> j 0)})",
        "(update {r: (in (first y) y) v: (+ v 1) from: 'T})",
        "(update {r: (sum (in 3 [1 2 3])) v: (+ v (count (in 3 [1 2 3]))) from: 'T by: k})",
        "(update {v: (+ v (sum (in 3 [1 2 3]))) from: 'T by: k})",
        "(update {v: (+ 1 v) from: 'T where: (in (first y) y)})",
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++)
        if (plan_fail_write_sweep(mk, qs[i], "T") < 0) bad++;
    /* a string column written in place: a string that does not fit its
     * cell goes to the column's pool, which grows as the rows are written;
     * at lengths 20 to 400, one of the writes after the first grows it */
    for (int len = 20; len <= 400; len += 20) {
        char su[512], cell[401];
        memset(cell, 'x', (size_t)len);
        cell[len] = 0;
        snprintf(su, sizeof su, "(update {s: \"%s\" from: 'T where: (> v 1)})", cell);
        if (plan_fail_write_sweep("(set T (table [s v] (list (list \"a\" \"b\" \"c\" \"d\" \"e\") [1 2 3 4 5])))", su, "T") < 0) bad++;
    }
    /* several target columns: every one is made ready (its index dropped,
     * its pool its own with room for its rows) before the first is
     * written, so a failure in a later column leaves an earlier one as it
     * was; a numeric column before a string column, two string columns,
     * and a numeric, a string, a SYM and a LIST target in every order,
     * over a table with its columns in two orders */
    static const char* const mkm[] = {
        "(set T (table [v s y l w] (list [1 2 3 4 5] (list \"a\" \"b\" \"c\" \"d\" \"e\") ['a 'b 'c 'd 'e]"
        " (list [1 2] \"b\" 'c [4] [5]) (list \"p\" \"q\" \"r\" \"s\" \"t\"))))",
        "(set T (table [l w y s v] (list (list [1 2] \"b\" 'c [4] [5]) (list \"p\" \"q\" \"r\" \"s\" \"t\")"
        " ['a 'b 'c 'd 'e] (list \"a\" \"b\" \"c\" \"d\" \"e\") [1 2 3 4 5])))",
    };
    static const char* const tg[] = {
        "v: (+ v 10)", "s: \"a string longer than twelve bytes\"", "y: 'z", "l: 9",
    };
    /* a column whose pool another table's column shares (take): a short
     * string needs no pool bytes, but the pool is made the column's own
     * before any column is written */
    if (plan_fail_write_sweep("(do (set S (table [v s] (list [1 2 3 4 5] [\"a string longer than twelve bytes\""
                              " \"b\" \"c\" \"d\" \"e\"]))) (set T (take S 5)))",
                              "(update {v: (+ v 10) s: \"x\" from: 'T where: (> v 1)})", "(list T S)") < 0) bad++;
    /* indexed targets: a failed update leaves every target column its
     * index (.idx.info but its capacity), its attributes and a lookup of
     * every key as they were; a numeric and a string target, two numeric
     * ones beside a string one, over a small table and one whose string
     * pool must grow */
    static const char* const sti =
        "(do (.idx.uses T) (list T (map (fn [c] (map (fn [x] (find (at T c) x)) (at T c))) (key T)) (.idx.uses T)"
        " (map (fn [c] (do (let i (.idx.info (at T c))) (if (nil? i) i (at i ['kind 'length 'n_keys 'n_groups 'delta])))) (key T))"
        " (map (fn [c] (.attr.get (at T c))) (key T))))";
    static const char* const mki[] = {
        "(set T (table [v s w f] (list (.idx.hash [1 2 3 4 5 6]) (.idx.hash [\"a\" \"b\" \"c\" \"d\" \"e\" \"f\"])"
        " (.idx.hash [10 20 30 40 50 60]) [1.5 2.5 3.5 4.5 5.5 6.5])))",
        "(set T (table [v s] (list (.idx.hash (til 300))"
        " (.idx.hash (take [\"alpha\" \"beta\" \"a string longer than twelve\"] 300)))))",
    };
    /* a string column whose index another table's column shares, and
     * whose pool the write replaces (shared too) before a later column
     * fails: the failed write puts the pool back and leaves the index as
     * it was (T is made in C: share_index_setup) */
    static const char* const sts =
        "(do (.idx.uses T) (list T S (map (fn [x] (find (at T 's) x)) (at T 's)) (.idx.uses T)"
        " (map (fn [c] (do (let i (.idx.info (at T c))) (if (nil? i) i (at i ['kind 'length 'n_keys 'n_groups 'delta])))) (key T))"
        " (map (fn [c] (.attr.get (at T c))) (key T))))";
    static const char* const mks =
        "(set S (table [s w v] (list (.idx.hash [\"a string longer than twelve bytes\" \"b\" \"c\" \"d\" \"e\"])"
        " [\"p\" \"q\" \"r\" \"s\" \"t\"] [1 2 3 4 5])))";
    g_pfw_setup_hook = share_index_setup;
    if (plan_fail_write_sweep(mks, "(update {s: \"x\" w: \"another string beyond the cell\" from: 'T where: (> v 1)})", sts) <= 0) bad++;
    if (plan_fail_write_sweep(mks, "(update {s: \"a second string beyond the cell\" w: \"another string beyond the cell\" from: 'T where: (> v 1)})", sts) <= 0) bad++;
    if (plan_fail_write_sweep(mks, "(insert 'T (list \"a third string beyond the cell\" \"another string beyond the cell\" 9))", sts) <= 0) bad++;
    g_pfw_setup_hook = NULL;
    static const char* const qi[] = {
        "(update {v: (+ v 10) s: \"%s\" from: 'T where: (> v 2)})",
        "(update {s: \"%s\" v: (+ v 1) from: 'T where: (> v 2)})",
        "(update {s: \"%.20s\" from: 'T where: (> v 2)})",
        "(update {v: (+ v 1) s: \"%.20s\" from: 'T where: (> v 2)})",
        "(update {w: (+ w 1) s: \"%s\" v: (* v 2) from: 'T where: (> v 2)})",
    };
    {
        char cell[101];
        for (int i = 0; i < 100; i++) cell[i] = (char)('a' + i % 26);
        cell[100] = 0;
        for (size_t m = 0; m < sizeof mki / sizeof *mki; m++)
            for (size_t i = 0; i < sizeof qi / sizeof *qi; i++) {
                if (m == 1 && i == 4) continue;   /* no w */
                char su[512];
                snprintf(su, sizeof su, qi[i], cell);
                if (plan_fail_write_sweep(mki[m], su, sti) <= 0) bad++;
            }
    }
    for (size_t m = 0; m < sizeof mkm / sizeof *mkm; m++) {
        char su[512];
        snprintf(su, sizeof su, "(update {%s %s from: 'T where: (> v 1)})", tg[0], tg[1]);
        if (plan_fail_write_sweep(mkm[m], su, "T") < 0) bad++;
        snprintf(su, sizeof su, "(update {%s w: \"another string beyond the cell\" from: 'T where: (> v 1)})", tg[1]);
        if (plan_fail_write_sweep(mkm[m], su, "T") < 0) bad++;
        /* the 24 orders of the four targets */
        for (int a = 0; a < 4; a++) for (int b = 0; b < 4; b++) for (int c = 0; c < 4; c++) {
            int d = 6 - a - b - c;
            if (a == b || a == c || b == c || d < 0 || d > 3 || d == a || d == b || d == c) continue;
            snprintf(su, sizeof su, "(update {%s %s %s %s from: 'T where: (> v 1)})", tg[a], tg[b], tg[c], tg[d]);
            if (plan_fail_write_sweep(mkm[m], su, "T") < 0) bad++;
        }
    }
    /* the same over a splayed table read from disk */
    const char* dir = ray_test_tmp("/tmp/rf_cow_planw");
    (void)ray_test_rm_rf(dir);
    char q[1024];
    TEST_PATHF(q, "(.db.splayed.set \"%s/t/\" (table [i y k j v] (list [3 1 4 1 5] ['p 'q 'p 'q 'q] [1 2 1 2 2] [4 0 4 4 7] [10 20 30 40 50])))", dir);
    ray_t* w = ray_eval_str(q);
    TEST_ASSERT_FMT(w && !RAY_IS_ERR(w), "the splayed table is written");
    ray_release(w);
    char mkd[1024];
    TEST_PATHF(mkd, "(set T (.db.splayed.get \"%s/t/\"))", dir);
    for (size_t i = 0; i < 2; i++)
        if (plan_fail_write_sweep(mkd, qs[i], "T") < 0) bad++;
    ray_t* z = ray_eval_str("(set T 0)");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    (void)ray_test_rm_rf(dir);
    TEST_ASSERT_FMT(bad == 0, "%d updates raised having written, or wrote other than once", bad);
    PASS();
}

/* A large insert of a few repeated keys into a small indexed table holds no
 * delta in proportion to the batch: the extension folds it once it is due,
 * as an append does, and can still undo the write (#2332).  The peak bytes
 * the indexed insert of 1,000,000 rows of 10 keys holds beyond the same
 * insert into a plain table are about what they were before #2332.
 *
 * The trace counts every thread's allocations and the heap's state before
 * it, so a peak can come out higher in some orders of the suite; each is
 * the least of three runs, from a heap swept and released before each. */
static int64_t insert_peak(const char* mk) {
    int64_t best = -1;
    for (int run = 0; run < 3; run++) {
        ray_t* r = ray_eval_str(mk);
        if (!r || RAY_IS_ERR(r)) return -1;
        ray_release(r);
        r = ray_eval_str("(set B (table [k v] (list (% (til 1000000) 10) (til 1000000))))");
        if (!r || RAY_IS_ERR(r)) return -1;
        ray_release(r);
        ray_heap_gc();
        (void)ray_heap_release_now();
        if (!ray_mem_trace_begin()) return -1;
        r = ray_eval_str("(insert 'G B)");
        ray_mem_trace_t tr = {0};
        ray_mem_trace_end(&tr);
        if (!r || RAY_IS_ERR(r)) { if (r) ray_error_free(r); return -1; }
        ray_release(r);
        if (best < 0 || (int64_t)tr.peak_live_bytes < best) best = (int64_t)tr.peak_live_bytes;
    }
    return best;
}

static test_result_t test_cow_insert_delta_bounded(void) {
    int64_t plain = insert_peak("(set G (table [k v] (list (til 10) (til 10))))");
    int64_t indexed = insert_peak("(set G (table [k v] (list (.idx.hash (til 10)) (til 10))))");
    ray_t* i = ray_eval_str("(at (.idx.info (at G 'k)) 'n_keys)");
    bool kept = i && !RAY_IS_ERR(i) && i->type == -RAY_I64 && i->i64 == 1000010;
    if (i) { if (RAY_IS_ERR(i)) ray_error_free(i); else ray_release(i); }
    ray_t* z = ray_eval_str("(do (set G 0) (set B 0))");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    TEST_ASSERT_FMT(plain > 0 && indexed > 0 && kept, "the inserts ran and the index was kept");
    /* the index's rows, their fold's copy and a delta of at most half the
     * rows: 28,426,112 bytes before #2332, 28,557,440 with it, and up to
     * 31,096,960 in one order of the suite; a delta of the whole batch,
     * folded at the commit, held 36,815,104 */
    TEST_ASSERT_FMT(indexed - plain < 33 * 1000000,
                    "the indexed insert holds %lld bytes beyond the plain one's %lld",
                    (long long)(indexed - plain), (long long)plain);
    PASS();
}

/* The bytes kept by a whole round: the table made, q run with allocation
 * n failing (0: none), the table dropped.  *fired: the failure was reached. */
static int64_t undo_round_net(const char* mk, const char* q, int64_t n, bool* fired) {
    ray_heap_gc();
    if (!ray_mem_trace_begin()) return -1;
    ray_clear_error_trace();
    ray_raise_clear();
    ray_t* r = ray_eval_str(mk);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_alloc_fail_set_for_test(n, 1);
    r = ray_eval_str(q);
    *fired = n && ray_alloc_fail_armed_for_test() == 0;
    ray_alloc_fail_set_for_test(0, 0);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    r = ray_eval_str("(set G 0)");
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_clear_error_trace();
    ray_heap_gc();
    ray_mem_trace_t tr = {0};
    ray_mem_trace_end(&tr);
    return (int64_t)tr.net_bytes;
}

/* An extension undone frees the delta it made: an insert whose repeated
 * key enters a delta the index did not have, then whose numeric null
 * makes the index drop, keeps nothing once the table goes, and so does
 * an insert that folded with no delta before it and then failed (#2332). */
static test_result_t test_cow_insert_undo_frees_delta(void) {
    static const char* const mk[] = {
        "(set G (table [k v] (list (.idx.hash [1 2 3]) [1 2 3])))",
        "(set G (table [k v] (list (.idx.hash (til 4)) (til 4))))",
    };
    static const char* const q[] = {
        "(insert 'G (list [1 0N] [4 5]))",
        "(insert 'G (list (% (til 9000) 4) (til 9000)))",
    };
    int bad = 0;
    bool fired;
    for (size_t i = 0; i < 2; i++) {
        (void)undo_round_net(mk[i], q[i], 0, &fired);   /* warms what a round caches */
        int64_t net = undo_round_net(mk[i], q[i], 0, &fired);
        if (net != 0) { fprintf(stderr, "  %s: %lld bytes kept\n", q[i], (long long)net); bad++; }
    }
    for (int64_t n = 1; n <= 20000; n++) {
        int64_t net = undo_round_net(mk[1], q[1], n, &fired);
        if (net != 0) { fprintf(stderr, "  %s, allocation %lld fails: %lld bytes kept\n", q[1], (long long)n, (long long)net); bad++; break; }
        if (!fired) break;
    }
    TEST_ASSERT_FMT(bad == 0, "%d rounds kept bytes", bad);
    PASS();
}

/* A helper whose if a select may write in place (#2203), with a function
 * under an aggregate (#2328), or an aggregate of what reads no column in
 * an arm (#2335), or whose arm not taken raises (#2342): a failed
 * allocation anywhere answers the answer or `oom` and keeps nothing. */
static test_result_t test_cow_if_twin_fail(void) {
    static const char* const setup[] = {
        "(set Tw (table [x] (list [11 23 32 45])))",
        "(set gw +)",
        "(set fw (list + neg))",
        "(set w3 (fn [x] (if (== 1 (count (at fw 0))) x 0)))",
        "(set w4 (fn [x] (if (> (max x) 3) (+ x 1) (count gw))))",
        "(set w5 (fn [x] (if (> (max x) 3) x (sum (til 64)))))",
        "(set Tr (table [x s] (list [3 1 4 1] ['p 'q 'p 'q])))",
        "(set w6 (fn [x s] (if (> (sum x) 50) (+ (sum s) (sum (til 3))) (> (sum x) 5) 7 0)))",
        "(w3 [1 2])", "(w4 [1 2])", "(w5 [1 2])", "(w6 [3 1 4 1] ['p 'q 'p 'q])",
    };
    for (size_t i = 0; i < sizeof setup / sizeof *setup; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT(r && !RAY_IS_ERR(r), "setup");
        ray_release(r);
    }
    static const char* const qs[] = {
        "(select {r: (w3 x) from: Tw})",
        "(select {r: (w4 x) from: Tw})",
        "(select {r: (w5 x) from: Tw})",
        "(select {r: (w5 x) from: Tw where: (> x 20)})",
        "(select {r: (w6 x s) from: Tr})",
        "(select {r: (+ 1 (w6 x s)) from: Tr where: (> x 1)})",
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++) if (take_sweep_one(qs[i], false) <= 0) bad++;
    ray_t* z = ray_eval_str("(do (set Tw 0) (set gw 0) (set fw 0) (set w3 0) (set w4 0) (set w5 0) (set Tr 0) (set w6 0))");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    TEST_ASSERT_FMT(bad == 0, "%d queries answered other than the answer or oom keeping nothing", bad);
    PASS();
}

/* An if written in a select with an aggregate of a literal range, (sum
 * (til 16)), that the select reads from its text (#3143): on the split
 * (a scalar arm, an arithmetic output) and over a where:, a failed
 * allocation anywhere answers the answer or `oom` and keeps nothing.  The
 * bind (a column arm) is left out: a failure there keeps 128 bytes before
 * the range is read. */
static test_result_t test_cow_if_range_fail(void) {
    ray_t* r = ray_eval_str("(set Ti (table [x] (list [1 2 3 4])))");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "setup");
    ray_release(r);
    static const char* const qs[] = {
        "(select {r: (if (> (max x) 3) 7 (sum (til 16))) from: Ti})",
        "(select {r: (+ 1 (sum (til 16))) from: Ti})",
        "(select {r: (if (> (max x) 3) (min (til 0)) 7) from: Ti where: (> x 2)})",
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++) if (take_sweep_one(qs[i], false) <= 0) bad++;
    ray_t* z = ray_eval_str("(set Ti 0)");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    TEST_ASSERT_FMT(bad == 0, "%d queries answered other than the answer or oom keeping nothing", bad);
    PASS();
}

/* An insert, upsert or delete of a named table that raises oom has written
 * nothing, and one that answers has written the table exactly once: in
 * memory, splayed on disk and parted, a value at each column type the
 * writers treat apart (a boxed and a STR cell, a hash index) included. */
static test_result_t test_cow_write_fail(void) {
    static const char* const mk =
        "(set G (table [k s v t] (list [1 2 3] ['a 'b 'c] [10 20 30] (list \"p\" \"q\" \"r\"))))";
    static const char* const qs[] = {
        "(insert 'G (list 4 'd 40 \"s\"))",
        "(insert 'G (table [k s v t] (list [4 5] ['d 'e] [40 50] (list \"s\" \"u\"))))",
        "(insert 'G (table [k s v t] (list (til 100) (take ['x] 100) (til 100) (take (list \"s\") 100))))",
        "(upsert 'G 1 (list 2 'w 99 \"s\"))",
        "(upsert 'G 1 (list 7 'w 99 \"s\"))",
        "(upsert 'G 1 (table [k s v t] (list [2 8] ['x 'y] [1 2] (list \"s\" \"u\"))))",
        /* a matched row written before the appends that follow it, and after */
        "(upsert 'G 1 (table [k s v t] (list (concat [2] (+ 10 (til 40))) (take ['x] 41) (til 41) (take (list \"s\") 41))))",
        "(upsert 'G 1 (table [k s v t] (list (concat (+ 10 (til 40)) [2]) (take ['x] 41) (til 41) (take (list \"s\") 41))))",
        /* a column left out: its null */
        "(upsert 'G 1 (table [k s v] (list [2 8] ['x 'y] [1 2])))",
        "(delete {from: 'G where: (> k 1)})",
    };
    /* the column by column upsert, and columns with a hash index */
    static const char* const mkv =
        "(set G (table [k v w] (list [1 2 3] (.idx.hash [10 20 30]) [1.5 2.5 3.5])))";
    static const char* const qv[] = {
        "(upsert 'G 1 (table [k v w] (list [2 8 9] [7 8 9] [0.5 0.25 0.125])))",
        "(upsert 'G 1 (table [k v w] (list (+ 10 (til 40)) (til 40) (take [0.5] 40))))",
        "(insert 'G (table [k v w] (list [4 5] [40 50] [4.5 5.5])))",
        "(delete {from: 'G where: (> k 1)})",
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++)
        if (plan_fail_write_sweep(mk, qs[i], "G") <= 0) bad++;
    for (size_t i = 0; i < sizeof qv / sizeof *qv; i++)
        if (plan_fail_write_sweep(mkv, qv[i], "G") <= 0) bad++;

    /* A hash index on the key and a sorted column, and a hash index on a
     * column a matched row writes: compared with the values, each column's
     * index (.idx.info but its capacity, which a failed write may leave
     * grown) and attributes, and a lookup of every key, each counted as a
     * use of the index.  A write that raises leaves them as they were; one
     * that answers, as the single write leaves them. */
    static const char* const mkh =
        "(set G (table [k v w] (list (.idx.hash [1 2 3]) (.attr.set 'sorted [10 20 30]) [1.5 2.5 3.5])))";
    static const char* const sth =
        "(do (.idx.uses G) (list G (map (fn [x] (find (at G 'k) x)) (at G 'k)) (.idx.uses G)"
        " (map (fn [c] (do (let i (.idx.info (at G c))) (if (nil? i) i (at i ['kind 'length 'n_keys 'n_groups 'delta])))) (key G)) (map (fn [c] (.attr.get (at G c))) (key G))))";
    static const char* const qh[] = {
        "(insert 'G (list 4 40 4.5))",
        "(insert 'G (list 2 40 4.5))",                    /* a key held: the index's delta */
        "(insert 'G (table [k v w] (list [4 5] [40 50] [4.5 5.5])))",
        /* the index's slot table grows */
        "(insert 'G (table [k v w] (list (+ 10 (til 100)) (+ 100 (til 100)) (take [0.5] 100))))",
        "(upsert 'G 1 (list 2 99 9.5))",
        "(upsert 'G 1 (list 7 99 9.5))",
        "(upsert 'G 1 (table [k v w] (list [2 8 9] [7 8 9] [0.5 0.25 0.125])))",
        "(upsert 'G 1 (table [k v w] (list (+ 10 (til 40)) (til 40) (take [0.5] 40))))",
        /* cell by cell: a payload column of another type */
        "(upsert 'G 1 (table [k v w] (list [2 8] (as 'I32 [7 8]) [0.5 0.25])))",
        "(upsert 'G 1 (table [k v w] (list [8 9] (as 'I32 [7 8]) [0.5 0.25])))",
        "(delete {from: 'G where: (> k 1)})",
    };
    static const char* const mkh2 =
        "(set G (table [k v] (list [1 2 3] (.idx.hash [10 20 30]))))";
    static const char* const sth2 =
        "(do (.idx.uses G) (list G (map (fn [x] (find (at G 'v) x)) (at G 'v)) (.idx.uses G)"
        " (map (fn [c] (do (let i (.idx.info (at G c))) (if (nil? i) i (at i ['kind 'length 'n_keys 'n_groups 'delta])))) (key G)) (map (fn [c] (.attr.get (at G c))) (key G))))";
    static const char* const qh2[] = {
        "(insert 'G (list 4 40))",
        "(upsert 'G 1 (list 2 99))",
        "(upsert 'G 1 (list 7 99))",
        "(upsert 'G 1 (table [k v] (list [2 8] [7 8])))",
        "(upsert 'G 1 (table [k v] (list [8 9] [7 8])))",
    };
    for (size_t i = 0; i < sizeof qh / sizeof *qh; i++)
        if (plan_fail_write_sweep(mkh, qh[i], sth) <= 0) bad++;
    for (size_t i = 0; i < sizeof qh2 / sizeof *qh2; i++)
        if (plan_fail_write_sweep(mkh2, qh2[i], sth2) <= 0) bad++;
    /* a write large enough that the index's delta is due while it is
     * extended: folded then, and undone exactly, with and without a delta
     * the index held before the write */
    static const char* const mkhd =
        "(do (set G (table [k v w] (list (.idx.hash [1 2 3]) (.attr.set 'sorted [10 20 30]) [1.5 2.5 3.5])))"
        " (insert 'G (list 2 40 4.5)) (insert 'G (list 3 50 5.5)))";
    static const char* const qhd =
        "(insert 'G (table [k v w] (list (% (til 9000) 4) (+ 100 (til 9000)) (take [0.5] 9000))))";
    if (plan_fail_write_sweep(mkh, qhd, sth) <= 0) bad++;
    if (plan_fail_write_sweep(mkhd, qhd, sth) <= 0) bad++;

    /* splayed on disk, and parted: the files are never written */
    const char* dir = ray_test_tmp("/tmp/rf_cow_wfail");
    (void)ray_test_rm_rf(dir);
    char q[2048];
    TEST_PATHF(q, "(.db.splayed.set \"%s/s/\" (table [k s v] (list [1 2 3] ['a 'b 'c] [10 20 30])))", dir);
    ray_t* w = ray_eval_str(q);
    TEST_ASSERT_FMT(w && !RAY_IS_ERR(w), "the splayed table is written");
    ray_release(w);
    for (int p = 1; p <= 2; p++) {
        TEST_PATHF(q, "(.db.splayed.set \"%s/p/2024.01.0%d/t/\" (table [k s v] (list [1 2 3] ['a 'b 'c] [10 20 30])) \"%s/p/.sym\")", dir, p, dir);
        w = ray_eval_str(q);
        TEST_ASSERT_FMT(w && !RAY_IS_ERR(w), "a partition is written");
        ray_release(w);
    }
    char mks[1024], mkp[1024], mkl[1024];
    TEST_PATHF(mks, "(set G (.db.splayed.get \"%s/s/\"))", dir);
    TEST_PATHF(mkp, "(set G (.db.parted.get \"%s/p\" 't))", dir);
    /* a live tail the binding alone holds: a same-key insert appends in place */
    TEST_PATHF(mkl, "(do (set G (.db.parted.get \"%s/p\" 't)) (insert 'G 2024.01.03 (list 9 'z 90)))", dir);
    static const char* const qsp[] = {
        "(insert 'G (list 4 'd 40))",
        "(insert 'G (table [k s v] (list [4 5] ['d 'e] [40 50])))",
        "(upsert 'G 1 (list 2 'w 99))",
        "(upsert 'G 1 (list 7 'w 99))",
        "(upsert 'G 1 (table [k s v] (list [2 8] ['x 'y] [1 2])))",
        "(delete {from: 'G where: (> k 1)})",
    };
    for (size_t i = 0; i < sizeof qsp / sizeof *qsp; i++)
        if (plan_fail_write_sweep(mks, qsp[i], "G") <= 0) bad++;
    static const char* const qp[] = {
        "(insert 'G 2024.01.03 (list 4 'd 40))",
        "(insert 'G 2024.01.03 (table [k s v] (list [4 5] ['d 'e] [40 50])))",
        "(insert 'G 2024.01.04 (list 4 'd 40))",
        "(delete {from: 'G where: (> k 1)})",
    };
    for (size_t i = 0; i < sizeof qp / sizeof *qp; i++) {
        if (plan_fail_write_sweep(mkp, qp[i], "G") <= 0) bad++;
        if (plan_fail_write_sweep(mkl, qp[i], "G") <= 0) bad++;
    }
    /* the same with a hash index on k and a sorted v, written with them */
    TEST_PATHF(q, "(.db.splayed.set \"%s/hs/\" (table [k v w] (list (.idx.hash [1 2 3]) (.attr.set 'sorted [10 20 30]) [1.5 2.5 3.5])))", dir);
    w = ray_eval_str(q);
    TEST_ASSERT_FMT(w && !RAY_IS_ERR(w), "the indexed splayed table is written");
    ray_release(w);
    for (int p = 1; p <= 2; p++) {
        TEST_PATHF(q, "(.db.splayed.set \"%s/hp/2024.01.0%d/t/\" (table [k v] (list (.idx.hash [1 2 3]) (.attr.set 'sorted [10 20 30]))) \"%s/hp/.sym\")", dir, p, dir);
        w = ray_eval_str(q);
        TEST_ASSERT_FMT(w && !RAY_IS_ERR(w), "an indexed partition is written");
        ray_release(w);
    }
    TEST_PATHF(mks, "(set G (.db.splayed.get \"%s/hs/\"))", dir);
    for (size_t i = 0; i < 5; i++)
        if (plan_fail_write_sweep(mks, qh[i], sth) <= 0) bad++;
    static const char* const stp =
        "(list G (find (at G 'k) 2) (map (fn [c] (.attr.get (at G c))) (key G)))";
    TEST_PATHF(mkp, "(set G (.db.parted.get \"%s/hp\" 't))", dir);
    TEST_PATHF(mkl, "(do (set G (.db.parted.get \"%s/hp\" 't)) (insert 'G 2024.01.03 (list 9 90)))", dir);
    static const char* const qhp[] = {
        "(insert 'G 2024.01.03 (list 4 40))",
        "(insert 'G 2024.01.03 (table [k v] (list [4 5] [40 50])))",
        "(delete {from: 'G where: (> k 1)})",
    };
    for (size_t i = 0; i < sizeof qhp / sizeof *qhp; i++) {
        if (plan_fail_write_sweep(mkp, qhp[i], stp) <= 0) bad++;
        if (plan_fail_write_sweep(mkl, qhp[i], stp) <= 0) bad++;
    }
    ray_t* z = ray_eval_str("(set G 0)");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    (void)ray_test_rm_rf(dir);
    TEST_ASSERT_FMT(bad == 0, "%d writes raised having written, or wrote other than once", bad);
    PASS();
}

/* A constant folded while a query is planned (opt.c, fold_unary_const and
 * fold_binary_const): when the folded value cannot be made, the node is
 * left as written and the oom the allocation gave is freed, not kept.  A
 * helper inlined: when its expansion cannot be built, or an aggregate its
 * body brings cannot be reduced, the query raises oom; evaluated as
 * written, the helper's call could answer otherwise (hy reads the column
 * yv inlined, the global yv called).  The count of a select plans as the
 * select does and follows the same rule.  Each run answers the answer or
 * oom, keeping nothing, and leaves the plan's oom flag clear (#2330). */
static test_result_t test_cow_fold_fail(void) {
    static const char* const setup[] = {
        "(set Tf (table [x] (list [11 23 32 45 101 7])))",
        "(set cf neg)",
        "(set gf (fn [x] (if (> (max x) 99) (cf (xbar x 5)) x)))",
        "(set hf (fn [x] (+ x (neg (+ 2 3)))))",
        "(set kf (fn [x] (if (> (xbar x 5) 50) (cf (xbar x 5)) (or (< x 9) (> (cf (xbar x 5)) -12)))))",
        "(set Tk (table [x] (list [3 6 8 12 20 30])))",
        "(set yv 1000)",
        "(set Ty (table [x yv] (list [1 2 3 4 5 6] [10 20 30 40 50 60])))",
        "(set hy (fn [a] (+ a yv)))",
        "(set apf (fn [f v] (f v)))",
        "(set g1 (fn [x] (if (> (max x) 99) (map cf (xbar x 5)) x)))",
        "(set g2 (fn [x] (if (> (max x) 99) (apf cf (xbar x 5)) x)))",
        "(set g4 (fn [x] (if (> (max x) 99) (+ (xbar x 5) (count (list cf))) x)))",
        "(g1 [1 2])", "(g2 [1 2])", "(g4 [1 2])",
        "(set gy (fn [x] (if (> (max x) 3) (+ (xbar x 5) yv) x)))",
        "(gf [1 2])", "(hf [1 2])", "(kf [1 2])", "(hy 1)", "(gy [1 2])",
    };
    for (size_t i = 0; i < sizeof setup / sizeof *setup; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT(r && !RAY_IS_ERR(r), "setup");
        ray_release(r);
    }
    static const char* const qs[] = {
        "(select {r: (gf x) from: Tf})",
        "(select {r: (hf x) from: Tf})",
        "(select {r: (+ x (* 2 3)) from: Tf})",
        "(select {r: (+ x (neg 4)) from: Tf where: (> x (abs -10))})",
        "(update {r: (kf x) from: Tk where: (> x 5)})",
        "(count (select {from: Tf where: (> (gf x) -30)}))",
        "(count (select {from: Tf where: (> (hf x) 10)}))",
        "(count (select {from: Tf where: (> (g1 x) -30)}))",
        "(count (select {from: Tf where: (> (g2 x) -30)}))",
        "(count (select {from: Tf where: (> (g4 x) 30)}))",
        "(select {r: (hy x) from: Ty})",
        "(count (select {from: Ty where: (> (hy x) 40)}))",
        "(select {r: (gy x) from: Ty})",
        "(count (select {from: Ty where: (> (gy x) 40)}))",
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++) if (take_sweep_one(qs[i], false) <= 0) bad++;
    /* a delete plans as an update does: in place, and of a value */
    static const char* const qd[] = {
        "(delete {from: 'Td where: (> (g1 x) -30)})",
        "(delete {from: 'Td where: (> (g4 x) 30)})",
        "(delete {from: 'Td where: (> (hy x) 40)})",
        "(delete {from: 'Td where: (> (gy x) 40)})",
    };
    for (size_t i = 0; i < sizeof qd / sizeof *qd; i++)
        if (plan_fail_write_sweep("(set Td (table [x yv] (list [11 23 32 45 101 7] [10 20 30 40 50 60])))", qd[i], "Td") <= 0) bad++;
    for (size_t i = 0; i < sizeof qd / sizeof *qd; i++) {
        char q[160];
        snprintf(q, sizeof q, "(count %s)", qd[i]);
        q[strlen("(count (delete {from: ")] = ' ';   /* 'Td -> Td: a value */
        if (take_sweep_one(q, false) <= 0) bad++;
    }
    ray_t* z = ray_eval_str("(do (set Tf 0) (set Tk 0) (set Ty 0) (set Td 0) (set cf 0) (set gf 0) (set hf 0) (set kf 0) (set hy 0) (set gy 0) (set yv 0)"
                            " (set g1 0) (set g2 0) (set g4 0) (set apf 0))");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    TEST_ASSERT_FMT(bad == 0, "%d queries answered other than the answer or oom keeping nothing", bad);
    PASS();
}

/* asof-join, flat and streamed a day at a time over parted tables: a
 * failed allocation answers the join or raises oom, keeping nothing,
 * whichever allocation it is (#2359). */
static test_result_t test_cow_asof_join_fail(void) {
    static const char* const setup[] = {
        "(set La (table [s t p] (list ['a 'b 'a 'b] [1 2 3 4] [10 20 30 40])))",
        "(set Ra (table [s t q] (list ['a 'a 'b 'b] [0 2 1 3] [5 6 7 8])))",
    };
    for (size_t i = 0; i < sizeof setup / sizeof *setup; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT(r && !RAY_IS_ERR(r), "setup");
        ray_release(r);
    }
    static const char* const qs[] = {
        "(asof-join [s t] La Ra)",
        "(asof-join [t] La Ra)",
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++) if (take_sweep_one(qs[i], false) <= 0) bad++;
    /* the per-day streaming join of two parted tables */
    const char* dir = ray_test_tmp("/tmp/rf_cow_asof");
    (void)ray_test_rm_rf(dir);
    static const char* const parts[] = {
        "(.db.splayed.set \"%s/t/2024.01.01/t/\" (table [s t p] (list ['a 'b] [1 2] [10 20])))",
        "(.db.splayed.set \"%s/t/2024.01.02/t/\" (table [s t p] (list ['a 'b] [3 4] [30 40])))",
        "(.db.splayed.set \"%s/q/2024.01.01/q/\" (table [s t q] (list ['a 'b] [0 1] [5 6])))",
        "(.db.splayed.set \"%s/q/2024.01.02/q/\" (table [s t q] (list ['a] [2] [7])))",
        "(set Pl (.db.parted.get \"%s/t/\" 't))",
        "(set Pr (.db.parted.get \"%s/q/\" 'q))",
    };
    for (size_t i = 0; i < sizeof parts / sizeof *parts; i++) {
        char q[1024];
        TEST_PATHF(q, parts[i], dir);
        ray_t* r = ray_eval_str(q);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "the parted tables are written");
        ray_release(r);
    }
    if (take_sweep_one("(asof-join [s t] (select {from: Pl}) (select {from: Pr}))", false) <= 0) bad++;
    ray_t* z = ray_eval_str("(do (set La 0) (set Ra 0) (set Pl 0) (set Pr 0))");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    (void)ray_test_rm_rf(dir);
    TEST_ASSERT_FMT(bad == 0, "%d joins answered other than the answer or oom keeping nothing", bad);
    PASS();
}

/* A window join written two tables first, (window-join left right keys
 * 'time), frees its evaluated arguments: rounds that make the tables, join
 * them and drop them keep no bytes, whether the join answers or raises,
 * and a failed allocation answers the join or raises oom. */
static int64_t wj_round_net(const char* q) {
    ray_heap_gc();
    if (!ray_mem_trace_begin()) return -1;
    ray_clear_error_trace();
    ray_raise_clear();
    ray_t* r = ray_eval_str(
        "(do (set Wt (table [s t p] (list [1 1 2] [100 200 300] [10 20 30])))"
        " (set Wq (table [s t b] (list [1 1 2] [50 150 250] [5 15 25]))))");
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    r = ray_eval_str(q);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    r = ray_eval_str("(do (set Wt 0) (set Wq 0))");
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_clear_error_trace();
    ray_heap_gc();
    ray_mem_trace_t tr = {0};
    ray_mem_trace_end(&tr);
    return (int64_t)tr.net_bytes;
}

static test_result_t test_cow_window_join_tables_first(void) {
    static const char* const qs[] = {
        "(window-join Wt Wq ['s] 't)",
        "(window-join Wt Wq (list 's) 't)",
        "(window-join Wt Wq [] 't)",
        "(window-join Wt 1 ['s] 't)",         /* type: not a table */
        "(window-join Wt Wq ['s] 1)",         /* type: time key */
        "(window-join Wt Wq (list 1) 't)",    /* type: equality key */
        "(window-join Wt Wq ['z] 't)",        /* nyi: no such column */
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++) {
        (void)wj_round_net(qs[i]);   /* warms what a round caches */
        for (int k = 0; k < 3; k++) {
            int64_t net = wj_round_net(qs[i]);
            if (net != 0) { fprintf(stderr, "  %s: %lld bytes kept\n", qs[i], (long long)net); bad++; break; }
        }
    }
    /* the answer: each trade's prevailing quote */
    ray_t* r = ray_eval_str(
        "(do (set Wt (table [s t p] (list [1 1 2] [100 200 300] [10 20 30])))"
        " (set Wq (table [s t b] (list [1 1 2] [50 150 250] [5 15 25])))"
        " (at (window-join Wt Wq ['s] 't) 'b))");
    ray_t* f = r && !RAY_IS_ERR(r) ? ray_fmt(r, 1) : NULL;
    bool same = f && !RAY_IS_ERR(f) && ray_str_len(f) == 9 && memcmp(ray_str_ptr(f), "[5 15 25]", 9) == 0;
    if (!same && f && !RAY_IS_ERR(f)) fprintf(stderr, "  answer: %.*s\n", (int)ray_str_len(f), ray_str_ptr(f));
    if (f && RAY_IS_ERR(f)) ray_error_free(f); else if (f) ray_release(f);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    /* and under each failed allocation: the answer or oom, keeping nothing */
    if (take_sweep_one("(window-join Wt Wq ['s] 't)", false) <= 0) bad++;
    ray_t* z = ray_eval_str("(do (set Wt 0) (set Wq 0))");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    TEST_ASSERT_FMT(same, "the join answers each trade's prevailing quote");
    TEST_ASSERT_FMT(bad == 0, "%d window joins kept bytes or raised other than oom", bad);
    PASS();
}

/* A keys-first window join whose intervals are not [lo hi] vectors raises
 * domain, and, when an allocation of its interval check fails, oom: under
 * each failed allocation it raises domain or oom and keeps nothing. */
static test_result_t test_cow_window_join_intervals_fail(void) {
    ray_t* r = ray_eval_str(
        "(do (set Ki (table [s t p] (list [1 1 2] [100 200 300] [10 20 30])))"
        " (set Kj (table [s t b] (list [1 1 2] [50 150 250] [5 15 25]))))");
    TEST_ASSERT(r && !RAY_IS_ERR(r), "setup");
    ray_release(r);
    static const char* const qs[] = {
        "(window-join [s t] [1 2] Ki Kj {mb: (min b)})",
        "(window-join1 [s t] [1 2] Ki Kj {mb: (min b)})",
    };
    int bad = 0, ooms = 0;
    for (size_t i = 0; i < sizeof qs / sizeof *qs && !bad; i++) {
        ray_t* parsed = ray_parse(qs[i]);
        TEST_ASSERT(parsed && !RAY_IS_ERR(parsed), "parse");
        for (int64_t n = 0; n <= 20000; n++) {
            ray_heap_gc();
            bool traced = ray_mem_trace_begin();
            ray_clear_error_trace();
            ray_raise_clear();
            ray_alloc_fail_set_for_test(n, n ? 1 : 0);
            ray_t* got = ray_eval(parsed);
            ray_eval_request_end();
            bool fired = n && ray_alloc_fail_armed_for_test() == 0;
            ray_alloc_fail_set_for_test(0, 0);
            ray_clear_error_trace();
            const char* code = got && RAY_IS_ERR(got) ? ray_err_code(got) : NULL;
            bool ok = code && (strcmp(code, "domain") == 0 || (n && strcmp(code, "oom") == 0));
            if (code && strcmp(code, "oom") == 0) ooms++;
            if (!ok) fprintf(stderr, "  %s, allocation %lld fails: %s\n", qs[i], (long long)n, code ? code : "an answer");
            if (got && RAY_IS_ERR(got)) ray_error_free(got); else if (got) ray_release(got);
            ray_clear_error_trace();
            ray_heap_gc();
            ray_mem_trace_t tr = {0};
            if (traced) ray_mem_trace_end(&tr);
            if (ok && n && tr.net_bytes != 0) {   /* run 0 warms what a run caches */
                fprintf(stderr, "  %s, allocation %lld fails: %lld bytes kept\n", qs[i], (long long)n, (long long)tr.net_bytes);
                ok = false;
            }
            if (!ok) { bad++; break; }
            if (n && !fired) break;
        }
        ray_release(parsed);
    }
    ray_t* z = ray_eval_str("(do (set Ki 0) (set Kj 0))");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    TEST_ASSERT_FMT(bad == 0 && ooms > 0, "%d joins raised other than domain or oom, or kept bytes (%d oom)", bad, ooms);
    PASS();
}

/* The consuming `_take` writes in the overwrite form (#1864), a site of
 * each file that has one and that a query reaches: on a failure the input
 * is released, never kept, and the answer is the answer or `oom`. */
static test_result_t test_cow_take_sites_fail(void) {
    static const char* const setup[] = {
        "(set T9 (table [k v] (list (% (til 20) 4) (til 20))))",
        "(set Db9 (assert-fact (assert-fact (datoms) 1 'age 30) 2 'age 40))",
        "(set E9 (table [src dst] (list [0 1 2] [1 2 0])))",
        "(set V9 (list [1.0 0.0] [0.0 1.0] [1.0 1.0] [0.5 0.5]))",
        "(set Z9 (.idx.zone [1.5 2.5 -3.0]))",
    };
    for (size_t i = 0; i < sizeof setup / sizeof *setup; i++) {
        ray_t* r = ray_eval_str(setup[i]);
        TEST_ASSERT(r && !RAY_IS_ERR(r), "setup");
        ray_release(r);
    }
    static const struct { const char* q; bool text; } qs[] = {
        { "(count (.sys.querylog.stats))", false },                                   /* core/qlog.c */
        { "(.json.parse \"[1,2,null,3]\")", false },                                    /* io/json.c */
        { "(.json.parse \"{\\\"a\\\":1,\\\"b\\\":[1.5,2],\\\"c\\\":[\\\"x\\\",null]}\")", false },
        { "((fn [x] (+ x 1)) 2)", true },                                             /* lang/compile.c */
        { "(table [a b] (list 1 2))", false },                                        /* lang/eval.c */
        { "{a: 1 b: [1 2]}", true },                                                  /* lang/parse.c */
        { "{a: 1 b: 2 c: 3 d: 4 e: 5 f: 6 g: 7 h: 8 i: 9 j: 10 k: 11 l: 12 m: 13 n: 14 o: 15 p: 16 q: 17 r: 18 s: 19 t: 20}", true },
        { "(group [1 2 1])", false },                                                 /* ops/builtins.c */
        { "(as 'STR [1 2])", false },
        { "(dict [1 2] [3 4])", false },
        { "(not (list 1 0))", false },                                                /* ops/cmp.c */
        { "(== {a: 1} {a: 1})", false },
        { "(cross [1 2] [3 4])", false },                                             /* ops/collection.c */
        { "(reverse (list 1 \"a\"))", false },
        { "(at {a: 1 b: 2} ['a 'b])", false },
        { "(pull Db9 1)", false },                                                    /* ops/datalog.c */
        { "(select {a: 1 b: v from: T9})", false },                                   /* ops/exec.c */
        { "(if [true false] [1 2] [3 4])", false },                                   /* ops/pivot.c */
        { "(substr [\"hello\" \"world\"] 1 3)", false },                              /* ops/string.c */
        { "(split \"a,b,c\" \",\")", false },                                         /* ops/strop.c */
        { "(meta T9)", false },                                                       /* ops/system.c */
        { "(unify T9 T9)", false },                                                   /* ops/tblop.c */
        { "(select {s: (sum v) from: T9 by: k})", false },                            /* ops/query.c */
        { "(insert T9 (list 1 2))", false },
        { "(update {v: (+ v 1) from: T9 by: k})", false },
        { "(.idx.uses T9)", false },                                                  /* ops/idxop.c */
        { "(insert (list 1 \"a\" 2 3 4 5 6 7) 9)", false },                              /* ops/query.c, grows */
        { "(insert (list \"a\" \"b\" \"c\" \"d\" \"e\" \"f\" \"g\") [\"x\" \"y\"])", false },
        { "(insert [1 2 3 4 5 6 7] 8)", false },
        { "(insert [\"a\" \"b\" \"c\" \"d\" \"e\" \"f\" \"g\"] [\"x\" \"y\"])", false },
        { "(pivot (table [s c q] (list (til 40) (% (til 40) 2) (til 40))) 's 'c 'q sum)", false },   /* ops/tblop.c, grows */
        { "(flip (list [1 2] [3 4]))", false },                                       /* ops/linalg.c */
        { "(.repl.signature 'min)", false },                                          /* lang/inspect.c */
        { "((fn [x] (do (let y 2) ((fn [z] (+ z y)) x))) 1)", true },                 /* lang/env.c */
        { "(.graph.info (.graph.build E9 'src 'dst))", false },                       /* ops/graph_builtin.c */
        { "(.mc.stats)", false },                                                     /* core/mcast.c */
        { "(count (.emb.hnsw.info (.emb.hnsw.build V9 'l2 8 100)))", false },         /* ops/embedding.c */
        { "(.idx.info Z9)", false },                                                  /* ops/idxop.c, a float zone */
        { "(.json.get [\"{\\\"a\\\":\\\"a string longer than inline one\\\"}\" \"{\\\"a\\\":\\\"another string longer than inline\\\"}\" \"{\\\"b\\\":1}\"] \"a\" 'STR)", false },   /* io/json.c, typed STR */
    };
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++)
        TEST_ASSERT_FMT(take_sweep_one(qs[i].q, qs[i].text) >= 0, "%s: an allocation failure answered other than the answer or oom keeping nothing", qs[i].q);
    /* The writes and reads of stored data, on a fixture of this test's own:
     * a journal, a splayed table with a list column (store/col.c) written
     * (store/splay.c) and read back. */
    const char* dir = ray_test_tmp("/tmp/rf_cow_take9");
    (void)ray_test_rm_rf(dir);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(dir), 0);
    char path[1024], q[1024];
    TEST_PATHF(path, "%s/j.log", dir);
    FILE* f = fopen(path, "wb");
    TEST_ASSERT(f != NULL, "fixture");
    fclose(f);
    TEST_PATHF(q, "(.log.validate \"%s\")", path);                                   /* ops/journal.c */
    TEST_ASSERT_FMT(take_sweep_one(q, false) >= 0, "%s", q);
    TEST_PATHF(q, "(.db.splayed.set \"%s/s/\" (table [a b] (list (list [1 2] [3]) (list \"p\" \"q\"))))", dir);
    ray_t* r = ray_eval_str(q);
    TEST_ASSERT(r && !RAY_IS_ERR(r), "fixture");
    ray_release(r);
    TEST_PATHF(q, "(.db.splayed.get \"%s/s/\")", dir);                                 /* store/col.c */
    TEST_ASSERT_FMT(take_sweep_one(q, false) >= 0, "%s", q);
    TEST_PATHF(q, "(count (.db.splayed.set \"%s/w/\" T9))", dir);                       /* store/splay.c */
    TEST_ASSERT_FMT(take_sweep_one(q, false) >= 0, "%s", q);
    (void)ray_test_rm_rf(dir);
    ray_t* z = ray_eval_str("(do (set T9 0) (set Db9 0) (set E9 0) (set V9 0) (set Z9 0))");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    PASS();
}

/* The consuming forms themselves (#1864), on a full input so the write
 * must grow: a failure releases the caller's reference and answers an
 * error.  A shared input keeps its other owner's reference and cells; a
 * sole one is freed, nothing kept.  A success answers the grown block. */
static ray_t* op_vec_append_take(ray_t* v)     { int64_t x = 99; return ray_vec_append_take(v, &x); }
static ray_t* op_vec_append_raw_take(ray_t* v) { int64_t x[3] = {7, 8, 9}; return ray_vec_append_raw_take(v, x, 3); }
static ray_t* op_vec_insert_at_take(ray_t* v)  { int64_t x = 99; return ray_vec_insert_at_take(v, 1, &x); }
static ray_t* op_str_append_take(ray_t* v)     { return ray_str_vec_append_take(v, "another long string here", 24); }
static ray_t* op_str_set_take(ray_t* v)        { return ray_str_vec_set_take(v, 0, "a replacement longer than inline", 32); }
static ray_t* op_list_append_take(ray_t* l)    { return ray_list_append_take(l, RAY_NULL_OBJ); }
static ray_t* op_list_insert_at_take(ray_t* l) { return ray_list_insert_at_take(l, 1, RAY_NULL_OBJ); }

static test_result_t test_cow_take_forms_fail(void) {
    struct { const char* name; ray_t* (*make)(void); cow_op_t op; } cases[] = {
        { "ray_vec_append_take",      cow_full_i64,  op_vec_append_take },
        { "ray_vec_append_raw_take",  cow_full_i64,  op_vec_append_raw_take },
        { "ray_vec_insert_at_take",   cow_full_i64,  op_vec_insert_at_take },
        { "ray_str_vec_append_take",  cow_full_str,  op_str_append_take },
        { "ray_str_vec_set_take",     cow_full_str,  op_str_set_take },
        { "ray_list_append_take",     cow_full_list, op_list_append_take },
        { "ray_list_insert_at_take",  cow_full_list, op_list_insert_at_take },
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        for (int shared = 0; shared <= 1; shared++) {
            int fails = 0;
            for (int64_t n = 1; n <= 16; n++) {
                ray_heap_gc();
                bool traced = ray_mem_trace_begin();
                ray_t* v = cases[i].make();
                TEST_ASSERT(v != NULL, "fixture");
                if (shared) ray_retain(v);
                int64_t len0 = v->len;
                ray_alloc_fail_set_for_test(n, 1);
                ray_t* r = cases[i].op(v);
                bool fired = ray_alloc_fail_armed_for_test() == 0;
                ray_alloc_fail_set_for_test(0, 0);
                TEST_ASSERT_FMT(r != NULL, "%s: C NULL", cases[i].name);
                if (RAY_IS_ERR(r)) {
                    fails++;
                    ray_error_free(r);
                    if (shared) {
                        TEST_ASSERT_FMT(v->rc == 1 && v->len == len0, "%s, allocation %lld fails: the other owner's input has rc %u, len %lld", cases[i].name, (long long)n, (unsigned)v->rc, (long long)v->len);
                        ray_release(v);
                    }
                } else {
                    TEST_ASSERT_FMT(r != v || !shared, "%s: a shared input written in place", cases[i].name);
                    ray_release(r);
                    if (shared) ray_release(v);
                }
                ray_heap_gc();
                ray_mem_trace_t tr = {0};
                if (traced) ray_mem_trace_end(&tr);
                TEST_ASSERT_FMT(tr.net_bytes == 0, "%s (%s), allocation %lld: %lld bytes kept", cases[i].name, shared ? "shared" : "sole", (long long)n, (long long)tr.net_bytes);
                if (!fired) break;
            }
            /* a sole input's set writes in place: no allocation to fail */
            if (shared || cases[i].op != op_str_set_take)
                TEST_ASSERT_FMT(fails > 0, "%s (%s): no failure reached", cases[i].name, shared ? "shared" : "sole");
        }
    }
    PASS();
}

/* The in-place insert into a bound table (#1864 review): its appends write
 * through a pointer that aliases the table's column slot, and the roll-back
 * reads that slot after a failure, so a failed append must leave the column
 * where it is.  A consuming write there freed the table's column: the
 * roll-back wrote into the freed block and a later insert spun.  Each run
 * answers the insert or `oom`; after every failure the table is whole, its
 * two rows as they were, and the next insert is answered. */
static test_result_t test_cow_insert_inplace_fail(void) {
    const char* bind = "(set TZ (table [a s] (list (list 1 2) [\"u\" \"v\"])))";
    const char* qs[] = {
        "(insert 'TZ (table [a s] (list (list 1 2 3) [\"x\" \"y\" \"z\"])))",
        "(insert 'TZ (list (list 7 8) [\"p\" \"q\"]))",
    };
    for (size_t qi = 0; qi < sizeof qs / sizeof *qs; qi++) {
        int ooms = 0;
        for (int64_t n = 1; n <= 4000; n++) {
            ray_t* b = ray_eval_str(bind);
            TEST_ASSERT(b && !RAY_IS_ERR(b), "setup");
            ray_release(b);
            ray_alloc_fail_set_for_test(n, 1);
            ray_t* r = ray_eval_str(qs[qi]);
            bool fired = ray_alloc_fail_armed_for_test() == 0;
            ray_alloc_fail_set_for_test(0, 0);
            ray_clear_error_trace();
            if (r && RAY_IS_ERR(r)) {
                TEST_ASSERT_FMT(strcmp(ray_err_code(r), "oom") == 0, "%s, allocation %lld fails: %s, not oom", qs[qi], (long long)n, ray_err_code(r));
                ray_error_free(r);
                ooms++;
                ray_heap_gc();   /* a column freed too early goes back: the reads below see it */
                /* as it was, or (a failure after the rows went in, as for the
                 * answer's symbol) with every row: never a part of them */
                ray_t* f = ray_eval_str("(format \"%\" TZ)");
                ray_t* w0 = ray_eval_str("(format \"%\" (table [a s] (list (list 1 2) [\"u\" \"v\"])))");
                ray_t* w1 = ray_eval_str(qi == 0
                    ? "(format \"%\" (table [a s] (list (list 1 2 1 2 3) [\"u\" \"v\" \"x\" \"y\" \"z\"])))"
                    : "(format \"%\" (table [a s] (list (list 1 2 7 8) [\"u\" \"v\" \"p\" \"q\"])))");
                TEST_ASSERT(f && !RAY_IS_ERR(f) && w0 && !RAY_IS_ERR(w0) && w1 && !RAY_IS_ERR(w1), "format");
                bool was = ray_str_len(f) == ray_str_len(w0) && memcmp(ray_str_ptr(f), ray_str_ptr(w0), ray_str_len(w0)) == 0;
                bool all = ray_str_len(f) == ray_str_len(w1) && memcmp(ray_str_ptr(f), ray_str_ptr(w1), ray_str_len(w1)) == 0;
                TEST_ASSERT_FMT(was || all, "%s, allocation %lld fails: the table is neither as it was nor whole: %.*s",
                                qs[qi], (long long)n, (int)ray_str_len(f), ray_str_ptr(f));
                int64_t rows = was ? 2 : qi == 0 ? 5 : 4;
                ray_release(f); ray_release(w0); ray_release(w1);
                ray_t* c = ray_eval_str("(do (insert 'TZ (list (list 5 6) [\"m\" \"n\"])) (count TZ))");
                TEST_ASSERT_FMT(c && !RAY_IS_ERR(c) && c->i64 == rows + 2, "%s, allocation %lld fails: the next insert is not answered", qs[qi], (long long)n);
                ray_release(c);
            } else if (r) ray_release(r);
            if (!fired) break;
        }
        TEST_ASSERT_FMT(ooms > 0, "%s: no failure reached", qs[qi]);
    }
    ray_t* z = ray_eval_str("(set TZ 0)");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    PASS();
}

/* An atom of in nested deep, in calls that read their parameter twice or in
 * plain ones, when an allocation fails: the query answers its answer or oom,
 * never another answer or the limit error of one nested too deep (#2176). */
static test_result_t test_cow_in_atom_fail(void) {
    ray_t* b = ray_eval_str("(do (set IT (table [n] (list [1 2 3]))) (set IH (fn [x] (div (+ x x) 2))))");
    TEST_ASSERT(b && !RAY_IS_ERR(b), "setup");
    ray_release(b);
    struct { const char* head; const char* wrap; const char* atom; const char* tail; int levels; } qs[] = {
        { "(at (select {r: (in ", "(IH ", "(first n)", " n) from: IT}) 'r)", 10 },
        { "(at (select {r: (in ", "(IH ", "1", " n) from: IT}) 'r)", 10 },
        { "(at (select {r: (in ", "(+ 0 ", "1", " n) from: IT}) 'r)", 40 },
        { "(at (update {r: (in ", "(+ 0 ", "(first n)", " n) from: IT}) 'r)", 20 },
        /* under where: (#2310) */
        { "(at (select {r: (in ", "", "1", " n) from: IT where: (> n 1)}) 'r)", 0 },
        { "(at (select {r: (in ", "", "(first n)", " n) from: IT where: (> n 1)}) 'r)", 0 },
        { "(at (select {r: (in ", "(IH ", "(first n)", " n) from: IT where: (> n 1)}) 'r)", 10 },
        { "(at (select {r: (in ", "(+ 0 ", "1", " n) from: IT where: (> n 1)}) 'r)", 20 },
        { "(at (update {r: (in ", "(+ 0 ", "1", " n) from: IT where: (> n 1)}) 'r)", 20 },
        { "(at (update {r: (in ", "(+ 0 ", "(first n)", " n) from: IT where: (> n 1)}) 'r)", 20 },
    };
    for (size_t qi = 0; qi < sizeof qs / sizeof *qs; qi++) {
        char q[1024];
        size_t at = (size_t)snprintf(q, sizeof q, "%s", qs[qi].head);
        for (int k = 0; k < qs[qi].levels; k++) at += (size_t)snprintf(q + at, sizeof q - at, "%s", qs[qi].wrap);
        at += (size_t)snprintf(q + at, sizeof q - at, "%s", qs[qi].atom);
        for (int k = 0; k < qs[qi].levels; k++) at += (size_t)snprintf(q + at, sizeof q - at, ")");
        snprintf(q + at, sizeof q - at, "%s", qs[qi].tail);
        ray_t* want = ray_eval_str(q);
        TEST_ASSERT_FMT(want && !RAY_IS_ERR(want) && want->type == RAY_BOOL && want->len >= 1, "query %d: the answer", (int)qi);
        int ooms = 0;
        for (int64_t n = 1; n <= 20000; n++) {
            ray_alloc_fail_set_for_test(n, 1);
            ray_t* r = ray_eval_str(q);
            bool fired = ray_alloc_fail_armed_for_test() == 0;
            ray_alloc_fail_set_for_test(0, 0);
            ray_clear_error_trace();
            TEST_ASSERT_FMT(r != NULL, "query %d, allocation %lld: C NULL", (int)qi, (long long)n);
            if (RAY_IS_ERR(r)) {
                TEST_ASSERT_FMT(strcmp(ray_err_code(r), "oom") == 0, "query %d, allocation %lld fails: %s, not oom", (int)qi, (long long)n, ray_err_code(r));
                ray_error_free(r);
                ooms++;
            } else {
                TEST_ASSERT_FMT(r->type == RAY_BOOL && r->len == want->len && memcmp(ray_data(r), ray_data(want), (size_t)want->len) == 0,
                                "query %d, allocation %lld fails: another answer, %lld rows", (int)qi, (long long)n, (long long)r->len);
                ray_release(r);
            }
            if (!fired) break;
        }
        TEST_ASSERT_FMT(ooms > 0, "query %d: no failure reached", (int)qi);
        ray_release(want);
    }
    PASS();
}

/* A window join written keys first with no equality key,
 * (window-join [t] iv L R aggs), raises domain and frees its evaluated
 * arguments: rounds that make the tables, run it and drop them keep no
 * bytes, as rounds of the join with an equality key do. */
static int64_t wj_keys_round_net(const char* q) {
    ray_heap_gc();
    if (!ray_mem_trace_begin()) return -1;
    ray_clear_error_trace();
    ray_raise_clear();
    ray_t* r = ray_eval_str(
        "(do (set Kt (table [s t p] (list [1 1 2] [100 200 300] [10 20 30])))"
        " (set Kq (table [s t b] (list [1 1 2] [50 150 250] [5 15 25]))))");
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    r = ray_eval_str(q);
    bool raised = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "domain") == 0;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    r = ray_eval_str("(do (set Kt 0) (set Kq 0))");
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_clear_error_trace();
    ray_heap_gc();
    ray_mem_trace_t tr = {0};
    ray_mem_trace_end(&tr);
    return raised || strstr(q, "[s t]") ? (int64_t)tr.net_bytes : -2;
}

static test_result_t test_cow_window_join_one_key(void) {
    static const char* const qs[] = {
        "(window-join [t] (map-left + [-60 60] (at Kt 't)) Kt Kq {mb: (min b)})",
        "(window-join1 [t] (map-left + [-60 60] (at Kt 't)) Kt Kq {mb: (min b)})",
        "(window-join [s t] (map-left + [-60 60] (at Kt 't)) Kt Kq {mb: (min b)})",
    };
    int bad = 0;
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++) {
        (void)wj_keys_round_net(qs[i]);   /* warms what a round caches */
        for (int k = 0; k < 3; k++) {
            int64_t net = wj_keys_round_net(qs[i]);
            if (net == -2) { fprintf(stderr, "  %s: not domain\n", qs[i]); bad++; break; }
            if (net != 0) { fprintf(stderr, "  %s: %lld bytes kept\n", qs[i], (long long)net); bad++; break; }
        }
    }
    TEST_ASSERT_FMT(bad == 0, "%d window joins kept bytes or raised other than domain", bad);
    PASS();
}

/* The formatted value of the expression `src`, owned (a STR atom). */
static ray_t* cow_formatted(const char* src) {
    char q[512];
    snprintf(q, sizeof q, "(format \"%%\" %s)", src);
    return ray_eval_str(q);
}

static bool cow_same_str(ray_t* a, ray_t* b) {
    return a && b && !RAY_IS_ERR(a) && !RAY_IS_ERR(b) &&
           ray_str_len(a) == ray_str_len(b) &&
           memcmp(ray_str_ptr(a), ray_str_ptr(b), ray_str_len(a)) == 0;
}

/* The writes into a value its binding alone holds (insert and alter concat
 * on a vector or list, alter set on a dict, a dotted set) go into the bound
 * value, so a failed allocation part way must leave it as it was, never a
 * part of the write.  Each run answers or fails `oom`; after every failure
 * the binding reads as before or as after, and the next write is answered. */
static test_result_t test_cow_sole_writes_fail(void) {
    static const struct { const char *bind, *op, *before, *after, *next; } cs[] = {
        { "(set SW [\"ab\" \"cd\"])", "(insert 'SW \"a string longer than twelve\")",
          "[\"ab\" \"cd\"]", "[\"ab\" \"cd\" \"a string longer than twelve\"]", "(insert 'SW \"e\")" },
        { "(set SW (list 1 2 3))", "(alter 'SW concat (list 4 5 6 7 8 9 10 11 12 13))",
          "(list 1 2 3)", "(list 1 2 3 4 5 6 7 8 9 10 11 12 13)", "(insert 'SW 0)" },
        { "(set SW [1 2 3 4])", "(insert 'SW (til 40))",
          "[1 2 3 4]", "(concat [1 2 3 4] (til 40))", "(insert 'SW 0)" },
        { "(set SW (dict ['a 'b] [1 2]))", "(alter 'SW set 'c 3)",
          "(dict ['a 'b] [1 2])", "(dict ['a 'b 'c] (list 1 2 3))", "(alter 'SW set 'd 4)" },
        { "(set SW (dict ['a 'b] [1 2]))", "(alter 'SW set 'a 9)",
          "(dict ['a 'b] [1 2])", "(dict ['a 'b] (list 9 2))", "(alter 'SW set 'd 4)" },
        { "(set SW (dict [\"a\"] [1]))", "(alter 'SW set \"a key longer than twelve\" 2)",
          "(dict [\"a\"] [1])", "(dict [\"a\" \"a key longer than twelve\"] (list 1 2))", "(alter 'SW set \"b\" 4)" },
        { "(set SW (dict ['a 'b] [1 2]))", "(set SW.c 3)",
          "(dict ['a 'b] [1 2])", "(dict ['a 'b 'c] (list 1 2 3))", "(set SW.d 4)" },
        /* keys and values both full: the value's growth fails after the key
         * went in */
        { "(set SW (dict ['a 'b 'c 'd] (list 1 2 3 4)))", "(alter 'SW set 'e 5)",
          "(dict ['a 'b 'c 'd] (list 1 2 3 4))", "(dict ['a 'b 'c 'd 'e] (list 1 2 3 4 5))", "(alter 'SW set 'f 6)" },
    };
    for (size_t ci = 0; ci < sizeof cs / sizeof *cs; ci++) {
        ray_t* w0 = cow_formatted(cs[ci].before);
        ray_t* w1 = cow_formatted(cs[ci].after);
        TEST_ASSERT(w0 && !RAY_IS_ERR(w0) && w1 && !RAY_IS_ERR(w1), "expected values");
        int ooms = 0;
        for (int64_t n = 1; n <= 4000; n++) {
            ray_t* b = ray_eval_str(cs[ci].bind);
            TEST_ASSERT(b && !RAY_IS_ERR(b), "setup");
            ray_release(b);
            ray_alloc_fail_set_for_test(n, 1);
            ray_t* r = ray_eval_str(cs[ci].op);
            bool fired = ray_alloc_fail_armed_for_test() == 0;
            ray_alloc_fail_set_for_test(0, 0);
            ray_clear_error_trace();
            if (r && RAY_IS_ERR(r)) {
                TEST_ASSERT_FMT(strcmp(ray_err_code(r), "oom") == 0, "%s, allocation %lld fails: %s, not oom", cs[ci].op, (long long)n, ray_err_code(r));
                ray_error_free(r);
                ooms++;
                ray_heap_gc();
                ray_t* f = cow_formatted("SW");
                TEST_ASSERT_FMT(cow_same_str(f, w0) || cow_same_str(f, w1),
                                "%s, allocation %lld fails: the value is neither as it was nor whole: %.*s",
                                cs[ci].op, (long long)n, f && !RAY_IS_ERR(f) ? (int)ray_str_len(f) : 0,
                                f && !RAY_IS_ERR(f) ? ray_str_ptr(f) : "");
                ray_release(f);
                ray_t* nx = ray_eval_str(cs[ci].next);
                TEST_ASSERT_FMT(nx && !RAY_IS_ERR(nx), "%s, allocation %lld fails: the next write is not answered", cs[ci].op, (long long)n);
                ray_release(nx);
            } else if (r) ray_release(r);
            if (!fired) break;
        }
        ray_release(w0);
        ray_release(w1);
        TEST_ASSERT_FMT(ooms > 0, "%s: no failure reached", cs[ci].op);
    }
    ray_t* z = ray_eval_str("(set SW 0)");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    PASS();
}

/* alter remove with repeated indices (#3474) keeps each element's
 * references balanced: on success a kept element has the reference the old
 * list had, now in the new one, and a removed element loses it; when any
 * allocation fails the binding still holds the old list and no element's
 * count moves.  The list spans several size classes and the indices repeat
 * often enough that sizing the new list per index given (the bug) leaves a
 * block far smaller than the elements written, which the capacity check
 * below sees even when the overrun corrupts nothing visible. */
static test_result_t test_cow_alter_remove_repeats_fail(void) {
    enum { N = 300 };
    static const int64_t removed[] = { 0, 5 };   /* the positions the index list below removes */
    int64_t sw = ray_sym_intern("SW", 2);
    int ooms = 0, oks = 0;
    for (int64_t n = 1; n <= 4000; n++) {
        ray_t* b = ray_eval_str("(set SW (as 'LIST (map (fn [i] (format \"an element longer than twelve %\" i)) (til 300))))");
        TEST_ASSERT(b && !RAY_IS_ERR(b), "setup");
        ray_release(b);
        ray_heap_gc();
        ray_t* old = ray_env_get(sw);
        TEST_ASSERT(old && old->type == RAY_LIST && old->len == N, "setup list");
        ray_t* el[N];
        uint32_t rc0[N];
        for (int64_t i = 0; i < N; i++) {
            el[i] = ((ray_t**)ray_data(old))[i];
            ray_retain(el[i]);
            rc0[i] = el[i]->rc;
        }
        ray_alloc_fail_set_for_test(n, 1);
        ray_t* r = ray_eval_str("(alter 'SW remove (concat (* 0 (til 200)) [5 0 5]))");
        bool fired = ray_alloc_fail_armed_for_test() == 0;
        ray_alloc_fail_set_for_test(0, 0);
        ray_clear_error_trace();
        bool failed = r && RAY_IS_ERR(r);
        if (failed) {
            TEST_ASSERT_FMT(strcmp(ray_err_code(r), "oom") == 0, "allocation %lld fails: %s, not oom", (long long)n, ray_err_code(r));
            ray_error_free(r);
            ooms++;
        } else {
            if (r) ray_release(r);
            oks++;
        }
        ray_heap_gc();
        ray_t* cur = ray_env_get(sw);
        TEST_ASSERT_FMT(cur && cur->type == RAY_LIST && cur->len == (failed ? N : N - 2),
                        "allocation %lld: SW has %lld elements", (long long)n, cur ? (long long)cur->len : -1LL);
        if (cur->mmod == 0) {
            size_t cap = (BSIZEOF(cur->order) - (size_t)((char*)ray_data(cur) - (char*)cur)) / sizeof(ray_t*);
            TEST_ASSERT_FMT((size_t)cur->len <= cap, "allocation %lld: SW holds %lld elements in a block for %zu",
                            (long long)n, (long long)cur->len, cap);
        }
        for (int64_t i = 0; i < N; i++) {
            bool gone = !failed && (i == removed[0] || i == removed[1]);
            uint32_t want = gone ? rc0[i] - 1 : rc0[i];
            TEST_ASSERT_FMT(el[i]->rc == want, "allocation %lld (%s): element %lld has rc %u, want %u",
                            (long long)n, failed ? "oom" : "ok", (long long)i, el[i]->rc, want);
            if (!failed) {
                int64_t at = i - (i > removed[0]) - (i > removed[1]);
                if (!gone) TEST_ASSERT_FMT(((ray_t**)ray_data(cur))[at] == el[i], "element %lld not at %lld", (long long)i, (long long)at);
            }
        }
        for (int64_t i = 0; i < N; i++) ray_release(el[i]);
        if (!fired) break;
    }
    TEST_ASSERT_FMT(ooms > 0 && oks > 0, "no failure reached (%d ooms, %d answered)", ooms, oks);
    ray_t* z = ray_eval_str("(set SW 0)");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    PASS();
}

/* One run of the parsed update `q`, its output column `r` read: the
 * column, or the query's error, owned.  With `fail`, the next zero literal
 * the update's own plan compiles fails to allocate (internal.h); *fired
 * says whether it did, *declined how many outputs went to the evaluator
 * for a plan that did not compile. */
static ray_t* cow_update_zero_lit_run(ray_t* parsed, bool fail, bool* fired, int64_t* declined) {
    ray_heap_gc();
    ray_clear_error_trace();
    ray_raise_clear();
    int64_t d0 = ray_update_compile_declines_for_test;
    ray_update_zero_lit_fail_for_test(fail);
    ray_t* got = ray_eval(parsed);
    ray_eval_request_end();
    *fired = ray_update_zero_lit_fail_fired_for_test();
    ray_update_zero_lit_fail_for_test(false);
    *declined = ray_update_compile_declines_for_test - d0;
    ray_clear_error_trace();
    return got;
}

static bool cow_i64_col_is(ray_t* v, const int64_t* want, int64_t n) {
    if (!v || RAY_IS_ERR(v) || v->type != RAY_I64 || v->len != n) return false;
    const int64_t* d = (const int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++)
        if (d[i] != want[i]) return false;
    return true;
}

/* An update by: whose output's plan fails to allocate a literal while it
 * compiles (#3063): the plan recorded `oom`, which the update read as the
 * planner declining, so it cached the decline and evaluated the output
 * row by row, each row's scalar plus the whole [10 20], a LIST of pairs
 * where the plan gives one I64 per row.  The failure is the answer now,
 * with nothing kept; the same query answers again after it, and an output
 * the planner does not take still goes to the evaluator. */
static test_result_t test_cow_update_zero_lit_fail(void) {
    ray_t* s = ray_eval_str("(set T63 (table [v k] (list [1 2 3 4] [0 1 0 1])))");
    TEST_ASSERT(s && !RAY_IS_ERR(s), "setup");
    ray_release(s);
    static const int64_t want[] = { 11, 12, 23, 24 }, rev[] = { 3, 4, 1, 2 };
    ray_t* q = ray_parse("(at (update {r: (+ (if (> v 0) v 0) [10 20]) from: T63 by: k}) 'r)");
    ray_t* u = ray_parse("(at (update {r: (reverse v) from: T63 by: k}) 'r)");
    TEST_ASSERT(q && !RAY_IS_ERR(q) && u && !RAY_IS_ERR(u), "parse");
    bool fired;
    int64_t declined;
    /* the reference, which also warms what a run caches */
    ray_t* r = cow_update_zero_lit_run(q, false, &fired, &declined);
    TEST_ASSERT_FMT(cow_i64_col_is(r, want, 4), "no failure: not I64 [11 12 23 24] (%s)",
                    r && RAY_IS_ERR(r) ? ray_err_code(r) : r ? ray_type_name(r->type) : "NULL");
    TEST_ASSERT_FMT(declined == 0, "no failure: %lld outputs declined", (long long)declined);
    ray_release(r);
    /* the zero literal fails: oom, no decline recorded, nothing kept */
    ray_heap_gc();
    TEST_ASSERT_TRUE(ray_mem_trace_begin());
    r = cow_update_zero_lit_run(q, true, &fired, &declined);
    bool oom = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "oom") == 0;
    const char* what = r && RAY_IS_ERR(r) ? ray_err_code(r) : r ? ray_type_name(r->type) : "NULL";
    char got[32];
    snprintf(got, sizeof got, "%s", what);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_clear_error_trace();
    ray_heap_gc();
    ray_mem_trace_t tr = {0};
    ray_mem_trace_end(&tr);
    TEST_ASSERT(fired, "the zero literal's allocation was not reached");
    TEST_ASSERT_FMT(oom, "the zero literal fails: %s, not oom", got);
    TEST_ASSERT_FMT(declined == 0, "the zero literal fails: read as %lld planner declines", (long long)declined);
    TEST_ASSERT_FMT(tr.net_bytes == 0, "the zero literal fails: %lld bytes kept", (long long)tr.net_bytes);
    TEST_ASSERT_FALSE(ray_query_test_plan_oom());
    /* the same query again, nothing failing */
    r = cow_update_zero_lit_run(q, false, &fired, &declined);
    TEST_ASSERT(!fired, "a failure fired unarmed");
    TEST_ASSERT(cow_i64_col_is(r, want, 4), "after the failure: not I64 [11 12 23 24]");
    TEST_ASSERT_FMT(declined == 0, "after the failure: %lld outputs declined", (long long)declined);
    ray_release(r);
    /* an output the planner does not take: the evaluator's answer, the
     * decline recorded once and the later group skipping the plan, the
     * seam armed and never reached */
    r = cow_update_zero_lit_run(u, true, &fired, &declined);
    TEST_ASSERT(!fired, "reverse: a zero literal compiled");
    TEST_ASSERT_FMT(cow_i64_col_is(r, rev, 4), "reverse: not I64 [3 4 1 2] (%s)",
                    r && RAY_IS_ERR(r) ? ray_err_code(r) : r ? ray_type_name(r->type) : "NULL");
    TEST_ASSERT_FMT(declined == 1, "reverse: %lld planner declines, not 1", (long long)declined);
    ray_release(r);
    ray_release(q);
    ray_release(u);
    ray_t* z = ray_eval_str("(set T63 0)");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    PASS();
}
#endif

const test_entry_t cow_entries[] = {
    { "cow/retain_release", test_retain_release, cow_setup, cow_teardown },
    { "cow/cow_sole_owner", test_cow_sole_owner, cow_setup, cow_teardown },
    { "cow/cow_shared", test_cow_shared, cow_setup, cow_teardown },
    { "cow/null_error_safety", test_null_error_safety, cow_setup, cow_teardown },
    { "cow/cow_vector", test_cow_vector, cow_setup, cow_teardown },
    { "cow/block_copy_retains", test_block_copy_retains_children, cow_setup, cow_teardown },
#ifdef DEBUG
    { "cow/failed_write_keeps_input", test_cow_failed_write_keeps_input, cow_setup, cow_teardown },
    { "cow/table_add_col_fail", test_cow_table_add_col_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/in_atom_fail", test_cow_in_atom_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/assert_fact_fail", test_cow_assert_fact_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/take_sites_fail", test_cow_take_sites_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/by_compound_fail", test_cow_by_compound_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/in_by_fail", test_cow_in_by_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/if_twin_fail", test_cow_if_twin_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/if_range_fail", test_cow_if_range_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/fold_fail", test_cow_fold_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/by_verb_fail", test_cow_by_verb_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/asof_join_fail", test_cow_asof_join_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/window_join_tables_first", test_cow_window_join_tables_first, cow_rt_setup, cow_rt_teardown },
    { "cow/window_join_intervals_fail", test_cow_window_join_intervals_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/plan_fail", test_cow_plan_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/closure_fail", test_cow_closure_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/plan_fail_write", test_cow_plan_fail_write, cow_rt_setup, cow_rt_teardown },
    { "cow/update_zero_lit_fail", test_cow_update_zero_lit_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/write_fail", test_cow_write_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/insert_delta_bounded", test_cow_insert_delta_bounded, cow_rt_setup, cow_rt_teardown },
    { "cow/insert_undo_frees_delta", test_cow_insert_undo_frees_delta, cow_rt_setup, cow_rt_teardown },
    { "cow/take_forms_fail", test_cow_take_forms_fail, cow_setup, cow_teardown },
    { "cow/insert_inplace_fail", test_cow_insert_inplace_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/window_join_one_key", test_cow_window_join_one_key, cow_rt_setup, cow_rt_teardown },
    { "cow/sole_writes_fail", test_cow_sole_writes_fail, cow_rt_setup, cow_rt_teardown },
    { "cow/alter_remove_repeats_fail", test_cow_alter_remove_repeats_fail, cow_rt_setup, cow_rt_teardown },
#endif
    { NULL, NULL, NULL, NULL },
};


