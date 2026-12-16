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

#define _GNU_SOURCE

#include "test.h"
#include <rayforce.h>
#include "mem/heap.h"
#include "vec/vec.h"
#include "table/sym.h"
#include "table/table.h"
#include "lang/eval.h"
#include "lang/env.h"

#include "ops/linkop.h"
#include "ops/idxop.h"
#include "ops/ops.h"
#include "store/col.h"
#include "store/splay.h"
#include "store/part.h"
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <string.h>

/* Tests run inside a runtime so the env is alive (link target lookup
 * needs that).  Use the same setup/teardown shape as test_lang.c. */
extern ray_runtime_t* __RUNTIME;

static void link_setup(void)    { ray_runtime_create(0, NULL); }
static void link_teardown(void) { ray_runtime_destroy(__RUNTIME); }

/* ─── Helpers ──────────────────────────────────────────────────────── */

static ray_t* make_i64_vec(const int64_t* xs, int64_t n) {
    ray_t* v = ray_vec_new(RAY_I64, n);
    for (int64_t i = 0; i < n; i++) v = ray_vec_append(v, &xs[i]);
    return v;
}

/* Build a tiny target table {id, age, name(SYM), city(STR)} for tests. */
static ray_t* build_target_table(const char* name) {
    int64_t ids[]  = { 100, 200, 300 };
    int64_t ages[] = {  18,  25,  42 };
    ray_t* idcol  = make_i64_vec(ids,  3);
    ray_t* agecol = make_i64_vec(ages, 3);

    /* SYM column: alice, bob, carol. */
    ray_t* namecol = ray_sym_vec_new(RAY_SYM_W64, 3);
    int64_t s_alice = ray_sym_intern("alice", 5);
    int64_t s_bob   = ray_sym_intern("bob",   3);
    int64_t s_carol = ray_sym_intern("carol", 5);
    namecol = ray_vec_append(namecol, &s_alice);
    namecol = ray_vec_append(namecol, &s_bob);
    namecol = ray_vec_append(namecol, &s_carol);

    /* STR column: NYC, LA, SF — short enough to be inline (<=12 chars). */
    ray_t* citycol = ray_vec_new(RAY_STR, 3);
    citycol = ray_str_vec_append(citycol, "NYC", 3);
    citycol = ray_str_vec_append(citycol, "LA",  2);
    citycol = ray_str_vec_append(citycol, "SF",  2);

    ray_t* tab = ray_table_new(4);
    tab = ray_table_add_col(tab, ray_sym_intern("id",   2), idcol);
    tab = ray_table_add_col(tab, ray_sym_intern("age",  3), agecol);
    tab = ray_table_add_col(tab, ray_sym_intern("name", 4), namecol);
    tab = ray_table_add_col(tab, ray_sym_intern("city", 4), citycol);
    ray_release(idcol);
    ray_release(agecol);
    ray_release(namecol);
    ray_release(citycol);
    (void)name;
    return tab;
}

/* ─── Pass 1: storage round-trip ──────────────────────────────────── */

static test_result_t test_link_attach_basic(void) {
    int64_t rids[] = { 0, 1, 2, 1, 0 };
    ray_t* v = make_i64_vec(rids, 5);
    TEST_ASSERT_FALSE(v->attrs & RAY_ATTR_HAS_LINK);

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);  /* env now holds 'custs' -> table */
    ray_release(target);

    ray_t* w = v;
    ray_t* r = ray_link_attach(&w, custs_sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_TRUE(w->attrs & RAY_ATTR_HAS_LINK);
    TEST_ASSERT_EQ_I(w->link_target, custs_sym);
    TEST_ASSERT_TRUE(ray_link_has(w));
    TEST_ASSERT_EQ_I(ray_link_target_id(w), custs_sym);

    /* Detach. */
    w = ray_link_detach(&w);
    TEST_ASSERT_FALSE(w->attrs & RAY_ATTR_HAS_LINK);
    TEST_ASSERT_EQ_I(w->link_target, 0);

    ray_release(w);
    PASS();
}

static test_result_t test_link_reject_wrong_type(void) {
    ray_t* v = ray_vec_new(RAY_F64, 3);
    double zeros[] = { 0.0, 0.0, 0.0 };
    for (int i = 0; i < 3; i++) v = ray_vec_append(v, &zeros[i]);

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    ray_t* w = v;
    ray_t* r = ray_link_attach(&w, custs_sym);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    TEST_ASSERT_FALSE(w->attrs & RAY_ATTR_HAS_LINK);

    if (RAY_IS_ERR(r)) ray_error_free(r);
    ray_release(w);
    PASS();
}

static test_result_t test_link_reject_unknown_target(void) {
    int64_t rids[] = { 0, 1, 2 };
    ray_t* v = make_i64_vec(rids, 3);

    int64_t bogus = ray_sym_intern("nope_no_table_here", 18);
    ray_t* w = v;
    ray_t* r = ray_link_attach(&w, bogus);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    TEST_ASSERT_FALSE(w->attrs & RAY_ATTR_HAS_LINK);

    if (RAY_IS_ERR(r)) ray_error_free(r);
    ray_release(w);
    PASS();
}

static test_result_t test_link_with_inline_nulls_promotes(void) {
    int64_t rids[] = { 0, 1, 2, 1, 0 };
    ray_t* v = make_i64_vec(rids, 5);
    TEST_ASSERT_EQ_I(ray_vec_set_null_checked(v, 1, true), RAY_OK);
    TEST_ASSERT_TRUE(v->attrs & RAY_ATTR_HAS_NULLS);

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    ray_t* w = v;
    ray_t* r = ray_link_attach(&w, custs_sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    /* Nulls live as NULL_I64 in the payload and don't consume the
     * union arm, so link_attach is unconditional and the column stays
     * nullable. */
    TEST_ASSERT_TRUE(w->attrs & RAY_ATTR_HAS_LINK);
    TEST_ASSERT_TRUE(w->attrs & RAY_ATTR_HAS_NULLS);
    TEST_ASSERT_TRUE(ray_vec_is_null(w, 1));
    TEST_ASSERT_EQ_I(w->link_target, custs_sym);

    ray_release(w);
    PASS();
}

static test_result_t test_link_mutation_preserves_link(void) {
    int64_t rids[] = { 0, 1, 2 };
    ray_t* v = make_i64_vec(rids, 3);
    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    ray_t* w = v;
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));
    TEST_ASSERT_TRUE(w->attrs & RAY_ATTR_HAS_LINK);

    /* Mutate row 1. */
    int64_t new_rid = 0;
    w = ray_vec_set(w, 1, &new_rid);
    TEST_ASSERT_FALSE(RAY_IS_ERR(w));
    /* Link must survive the mutation. */
    TEST_ASSERT_TRUE(w->attrs & RAY_ATTR_HAS_LINK);
    TEST_ASSERT_EQ_I(w->link_target, custs_sym);

    ray_release(w);
    PASS();
}

/* ─── Pass 2: deref ──────────────────────────────────────────────── */

static test_result_t test_link_deref_basic(void) {
    int64_t rids[] = { 2, 0, 1, 2 };
    ray_t* v = make_i64_vec(rids, 4);
    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    ray_t* w = v;
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));

    /* Deref the 'age' field — expected: [42, 18, 25, 42]. */
    int64_t age_sym = ray_sym_intern("age", 3);
    ray_t* result = ray_link_deref(w, age_sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->len, 4);
    TEST_ASSERT_EQ_I(result->type, RAY_I64);
    int64_t* d = (int64_t*)ray_data(result);
    TEST_ASSERT_EQ_I(d[0], 42);
    TEST_ASSERT_EQ_I(d[1], 18);
    TEST_ASSERT_EQ_I(d[2], 25);
    TEST_ASSERT_EQ_I(d[3], 42);

    ray_release(result);
    ray_release(w);
    PASS();
}

static test_result_t test_link_deref_null_propagation(void) {
    int64_t rids[] = { 0, 1, 2 };
    ray_t* v = make_i64_vec(rids, 3);
    /* Mark row 1 of the link column as null. */
    TEST_ASSERT_EQ_I(ray_vec_set_null_checked(v, 1, true), RAY_OK);

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    ray_t* w = v;
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));

    int64_t age_sym = ray_sym_intern("age", 3);
    ray_t* result = ray_link_deref(w, age_sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->len, 3);
    TEST_ASSERT_FALSE(ray_vec_is_null(result, 0));
    TEST_ASSERT_TRUE (ray_vec_is_null(result, 1));   /* link[1] null -> result null */
    TEST_ASSERT_FALSE(ray_vec_is_null(result, 2));
    int64_t* d = (int64_t*)ray_data(result);
    TEST_ASSERT_EQ_I(d[0], 18);
    TEST_ASSERT_EQ_I(d[2], 42);

    ray_release(result);
    ray_release(w);
    PASS();
}

static test_result_t test_link_deref_oob_yields_null(void) {
    int64_t rids[] = { 0, 99, 2 };  /* 99 is out-of-bounds */
    ray_t* v = make_i64_vec(rids, 3);

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    ray_t* w = v;
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));

    int64_t age_sym = ray_sym_intern("age", 3);
    ray_t* result = ray_link_deref(w, age_sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_FALSE(ray_vec_is_null(result, 0));
    TEST_ASSERT_TRUE (ray_vec_is_null(result, 1));   /* 99 OOB -> null */
    TEST_ASSERT_FALSE(ray_vec_is_null(result, 2));

    ray_release(result);
    ray_release(w);
    PASS();
}

/* ─── Pass 3: persistence round-trip ─────────────────────────────── */

static test_result_t test_link_persistence_roundtrip(void) {
    int64_t rids[] = { 0, 1, 2, 1, 0 };
    ray_t* v = make_i64_vec(rids, 5);

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    ray_t* w = v;
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));

    /* Save to a temp path. */
    char path[] = "/tmp/link_persist_test_XXXXXX";
    int fd = mkstemp(path);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);
    ray_err_t err = ray_col_save(w, path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Sidecar must exist. */
    char link_path[256];
    snprintf(link_path, sizeof link_path, "%s.link", path);
    FILE* lf = fopen(link_path, "rb");
    TEST_ASSERT_NOT_NULL(lf);
    fclose(lf);

    /* Load back and verify HAS_LINK + target. */
    ray_t* loaded = ray_col_load(path);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_TRUE(loaded->attrs & RAY_ATTR_HAS_LINK);
    TEST_ASSERT_EQ_I(loaded->link_target, custs_sym);
    TEST_ASSERT_EQ_I(loaded->len, 5);

    /* Deref still works. */
    int64_t age_sym = ray_sym_intern("age", 3);
    ray_t* result = ray_link_deref(loaded, age_sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    int64_t* d = (int64_t*)ray_data(result);
    TEST_ASSERT_EQ_I(d[0], 18);
    TEST_ASSERT_EQ_I(d[1], 25);
    TEST_ASSERT_EQ_I(d[2], 42);

    unlink(path);
    unlink(link_path);
    ray_release(result);
    ray_release(loaded);
    ray_release(w);
    PASS();
}

/* Regression: a link sidecar whose target sym name is longer than the old
 * 256-byte read buffer must round-trip intact.  The buggy reader truncated to
 * 255 bytes and interned a DIFFERENT symbol, silently linking the column to the
 * wrong table.  Use a 300-byte name and assert the loaded link_target still
 * resolves to the original symbol. */
static test_result_t test_link_persistence_long_target_name(void) {
    char longname[300];
    memset(longname, 'a', sizeof(longname));            /* 300 bytes, > 255 */
    int64_t long_sym = ray_sym_intern(longname, sizeof(longname));
    TEST_ASSERT_TRUE(long_sym >= 0);

    ray_t* target = build_target_table("custs");
    ray_env_set(long_sym, target);
    ray_release(target);

    int64_t rids[] = { 0, 1, 2 };
    ray_t* w = make_i64_vec(rids, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, long_sym)));
    TEST_ASSERT_EQ_I(w->link_target, long_sym);

    char path[] = "/tmp/link_long_name_test_XXXXXX";
    int fd = mkstemp(path);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);
    TEST_ASSERT_EQ_I(ray_col_save(w, path), RAY_OK);

    ray_t* loaded = ray_col_load(path);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_TRUE(loaded->attrs & RAY_ATTR_HAS_LINK);
    /* Fails if the reader truncated the sidecar to 255 bytes (wrong symbol). */
    TEST_ASSERT_EQ_I(loaded->link_target, long_sym);

    char link_path[512];
    snprintf(link_path, sizeof link_path, "%s.link", path);
    unlink(path);
    unlink(link_path);
    ray_release(loaded);
    ray_release(w);
    PASS();
}

/* ─── Sidecar must be picked up by ray_col_mmap too (splay-mmap path) ── */

static test_result_t test_link_mmap_loads_sidecar(void) {
    int64_t rids[] = { 0, 1, 2 };
    ray_t* v = make_i64_vec(rids, 3);

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    ray_t* w = v;
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));

    char path[] = "/tmp/link_mmap_test_XXXXXX";
    int fd = mkstemp(path);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);
    TEST_ASSERT_EQ_I(ray_col_save(w, path), RAY_OK);

    /* Load via mmap path (splayed-table mmap mode uses this). */
    ray_t* mapped = ray_col_mmap(path);
    TEST_ASSERT_FALSE(RAY_IS_ERR(mapped));
    TEST_ASSERT_TRUE(mapped->attrs & RAY_ATTR_HAS_LINK);
    TEST_ASSERT_EQ_I(mapped->link_target, custs_sym);

    char link_path[256];
    snprintf(link_path, sizeof link_path, "%s.link", path);
    unlink(path);
    unlink(link_path);
    ray_release(mapped);
    ray_release(w);
    PASS();
}

/* ─── Deref must NOT leak the target table ref ────────────────────── */

static test_result_t test_link_deref_no_target_leak(void) {
    int64_t rids[] = { 2, 0, 1, 2 };
    ray_t* v = make_i64_vec(rids, 4);

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    /* Snapshot target rc after env-set + our local hold. */
    uint32_t rc_before = ray_atomic_load(&target->rc);

    ray_t* w = v;
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));
    int64_t age_sym = ray_sym_intern("age", 3);

    /* Run many derefs; rc on target must not grow. */
    for (int i = 0; i < 100; i++) {
        ray_t* r = ray_link_deref(w, age_sym);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        ray_release(r);
    }
    uint32_t rc_after = ray_atomic_load(&target->rc);
    TEST_ASSERT_EQ_U(rc_before, rc_after);

    ray_release(target);
    ray_release(w);
    PASS();
}

/* ─── Deref through SYM and STR target columns ────────────────────── */

static test_result_t test_link_deref_sym_target(void) {
    int64_t rids[] = { 2, 0, 1, 2 };
    ray_t* v = make_i64_vec(rids, 4);

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    ray_t* w = v;
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));

    int64_t name_sym = ray_sym_intern("name", 4);
    ray_t* result = ray_link_deref(w, name_sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_SYM);
    TEST_ASSERT_EQ_I(result->len, 4);
    /* Width must match the target's. */
    TEST_ASSERT_EQ_U((unsigned)(result->attrs & RAY_SYM_W_MASK), RAY_SYM_W64);

    /* Element values are global sym IDs since the target uses the global
     * sym table (sym_dict NULL) — directly comparable. */
    int64_t s_alice = ray_sym_intern("alice", 5);
    int64_t s_bob   = ray_sym_intern("bob",   3);
    int64_t s_carol = ray_sym_intern("carol", 5);
    int64_t* sd = (int64_t*)ray_data(result);
    TEST_ASSERT_EQ_I(sd[0], s_carol);   /* rid 2 */
    TEST_ASSERT_EQ_I(sd[1], s_alice);   /* rid 0 */
    TEST_ASSERT_EQ_I(sd[2], s_bob);     /* rid 1 */
    TEST_ASSERT_EQ_I(sd[3], s_carol);   /* rid 2 */

    ray_release(result);
    ray_release(w);
    PASS();
}

static test_result_t test_link_deref_str_target(void) {
    int64_t rids[] = { 0, 2, 1 };
    ray_t* v = make_i64_vec(rids, 3);

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    ray_t* w = v;
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));

    int64_t city_sym = ray_sym_intern("city", 4);
    ray_t* result = ray_link_deref(w, city_sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_STR);
    TEST_ASSERT_EQ_I(result->len, 3);

    /* Verify each row reads back as the expected string via ray_str_vec_get,
     * which resolves inline + pool storage transparently. */
    size_t L = 0;
    const char* s0 = ray_str_vec_get(result, 0, &L);
    TEST_ASSERT_EQ_U(L, 3);
    TEST_ASSERT_MEM_EQ(3, s0, "NYC");
    const char* s1 = ray_str_vec_get(result, 1, &L);
    TEST_ASSERT_EQ_U(L, 2);
    TEST_ASSERT_MEM_EQ(2, s1, "SF");
    const char* s2 = ray_str_vec_get(result, 2, &L);
    TEST_ASSERT_EQ_U(L, 2);
    TEST_ASSERT_MEM_EQ(2, s2, "LA");

    ray_release(result);
    ray_release(w);
    PASS();
}

/* ─── alter set: shared COW + failed validation must not leak ─────── */

extern ray_t* ray_eval_str(const char* src);
extern ray_err_t ray_env_set(int64_t sym_id, ray_t* val);

static test_result_t test_link_alter_set_failed_no_leak(void) {
    /* Build an indexed column and bind it to TWO env names so the
     * shared rc forces ray_cow to allocate a copy inside alter set.
     * Trigger a failed write — index out of range — and verify both
     * the column data and the attached index survive untouched.
     *
     * The fix this test pins: alter set's COW path now releases its
     * cow'd copy before returning the validation error.  Without that
     * release the copy leaks (rc=1, no holder) — the heap-destroy
     * backstop hides this from ASan's leak detector at process exit,
     * so the visible-state assertions below are what we can robustly
     * pin in CI.  Code review verifies the release itself. */
    ray_t* setup = ray_eval_str(
        "(set v [5 1 9 3 7])"
        "(set vi (.idx.zone v))"
        "(set alpha vi)"
        "(set beta vi)");
    if (setup && !RAY_IS_ERR(setup)) ray_release(setup);

    /* Failed write — out-of-range. */
    ray_t* err_r = ray_eval_str("(alter 'alpha set 99 100)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(err_r));
    if (RAY_IS_ERR(err_r)) ray_error_free(err_r);

    /* Both holders still see the indexed column. */
    ray_t* a_has = ray_eval_str("(.idx.has? alpha)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(a_has));
    TEST_ASSERT_EQ_I(a_has->u8, 1);
    ray_release(a_has);
    ray_t* b_has = ray_eval_str("(.idx.has? beta)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(b_has));
    TEST_ASSERT_EQ_I(b_has->u8, 1);
    ray_release(b_has);

    /* Failed write — wrong type. */
    ray_t* err2 = ray_eval_str("(alter 'alpha set \"junk\" 100)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(err2));
    if (RAY_IS_ERR(err2)) ray_error_free(err2);

    ray_t* a_has2 = ray_eval_str("(.idx.has? alpha)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(a_has2));
    TEST_ASSERT_EQ_I(a_has2->u8, 1);
    ray_release(a_has2);

    PASS();
}

/* ─── alter set through a dotted name: in place only when sole ────── */

static test_result_t test_link_alter_set_dotted_in_place(void) {
    /* A chain of dicts each held once is amended in place: the leaf the
     * name resolves to is the same block before and after (#821 — every
     * call used to copy the whole vector).  Once the head is aliased the
     * write must copy, so the alias keeps the old value. */
    ray_t* setup = ray_eval_str("(set PD (dict [cash v] (list 100 (til 4))))");
    if (setup && !RAY_IS_ERR(setup)) ray_release(setup);
    int64_t s_pdv = ray_sym_intern("PD.v", 4);

    ray_t* before = ray_env_get(s_pdv);
    TEST_ASSERT_NOT_NULL(before);
    ray_t* r = ray_eval_str("(alter 'PD.v set 1 50)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    ray_t* after = ray_env_get(s_pdv);
    TEST_ASSERT_TRUE(after == before);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(after))[1], 50);

    r = ray_eval_str("(set PE PD)");
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    r = ray_eval_str("(alter 'PD.v set 2 60)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    ray_t* copied = ray_env_get(s_pdv);
    TEST_ASSERT_TRUE(copied != before);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(copied))[2], 60);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(before))[2], 2);

    PASS();
}

/* ─── alter set's cow-failure cleanup helper, both branches ───────── */

extern ray_t* ray_alter_set_cow_fail(ray_t* original_var, ray_t* cow_result,
                                     ray_t* idx, ray_t* val, ray_t* name_sym);

static test_result_t test_link_alter_set_cow_fail_null(void) {
    /* When ray_cow returns NULL (alloc_copy hit RAY_HEAP_MAX_ORDER),
     * the helper must:
     *   - synthesize an "oom" RAY_ERROR (RAY_IS_ERR(NULL) is false, so
     *     a bare pass-through would propagate NULL into the eval stack);
     *   - release the retain on `original_var` exactly once (no leak,
     *     no double-free);
     *   - release each non-NULL helper-arg (idx, val, name_sym).
     *
     * Build refcountable arguments, snapshot rc before, call the
     * helper with cow_result=NULL, assert refcounts dropped by 1. */
    int64_t five = 5;
    ray_t* original = ray_vec_new(RAY_I64, 1);
    original = ray_vec_append(original, &five);
    ray_t* idx = ray_i64(0);
    ray_t* val = ray_i64(100);
    ray_t* name = ray_sym(ray_sym_intern("dummy", 5));
    /* Re-retain each so ray_release inside the helper doesn't free
     * the block out from under our subsequent rc inspection. */
    ray_retain(original); ray_retain(idx); ray_retain(val); ray_retain(name);
    uint32_t rc_o = ray_atomic_load(&original->rc);
    uint32_t rc_i = ray_atomic_load(&idx->rc);
    uint32_t rc_v = ray_atomic_load(&val->rc);
    uint32_t rc_n = ray_atomic_load(&name->rc);

    ray_t* err = ray_alter_set_cow_fail(original, NULL, idx, val, name);

    TEST_ASSERT_NOT_NULL(err);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    /* Each ref count dropped by exactly 1. */
    TEST_ASSERT_EQ_U(ray_atomic_load(&original->rc), rc_o - 1);
    TEST_ASSERT_EQ_U(ray_atomic_load(&idx->rc),      rc_i - 1);
    TEST_ASSERT_EQ_U(ray_atomic_load(&val->rc),      rc_v - 1);
    TEST_ASSERT_EQ_U(ray_atomic_load(&name->rc),     rc_n - 1);

    ray_error_free(err);
    ray_release(original); ray_release(idx); ray_release(val); ray_release(name);
    PASS();
}

static test_result_t test_link_alter_set_cow_fail_error(void) {
    /* When ray_cow returns a RAY_ERROR pointer (alloc_copy hit its
     * len-overflow guard), the helper must pass it through unchanged
     * AND still release the original_var + arg refs. */
    int64_t five = 5;
    ray_t* original = ray_vec_new(RAY_I64, 1);
    original = ray_vec_append(original, &five);
    ray_t* idx = ray_i64(0);
    ray_t* val = ray_i64(100);
    ray_t* name = ray_sym(ray_sym_intern("dummy", 5));
    ray_retain(original); ray_retain(idx); ray_retain(val); ray_retain(name);
    uint32_t rc_o = ray_atomic_load(&original->rc);
    uint32_t rc_i = ray_atomic_load(&idx->rc);
    ray_t* injected_err = ray_error("oom", NULL);

    ray_t* err = ray_alter_set_cow_fail(original, injected_err, idx, val, name);

    /* Pass-through: same pointer back. */
    TEST_ASSERT_EQ_PTR(err, injected_err);
    /* Refcounts dropped. */
    TEST_ASSERT_EQ_U(ray_atomic_load(&original->rc), rc_o - 1);
    TEST_ASSERT_EQ_U(ray_atomic_load(&idx->rc),      rc_i - 1);

    ray_error_free(err);
    ray_release(original); ray_release(idx); ray_release(val); ray_release(name);
    PASS();
}

/* ─── Slice over a linked parent must inherit the link ───────────── */

static test_result_t test_link_slice_inherits(void) {
    /* Parent: 5 row-IDs into custs.  Slice rows [1..4) -> 3 rows. */
    int64_t rids[] = { 0, 2, 1, 0, 2 };
    ray_t* parent = make_i64_vec(rids, 5);

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    ray_t* w = parent;
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));
    TEST_ASSERT_TRUE(w->attrs & RAY_ATTR_HAS_LINK);

    /* Slice rows 1..4 (rids 2, 1, 0). */
    ray_t* slice = ray_vec_slice(w, 1, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(slice));
    TEST_ASSERT_TRUE(slice->attrs & RAY_ATTR_SLICE);
    /* Slice's own attrs do NOT carry HAS_LINK — the bit is inherited
     * transparently via slice_parent at deref time. */
    TEST_ASSERT_FALSE(slice->attrs & RAY_ATTR_HAS_LINK);

    /* But ray_link_has reaches through. */
    TEST_ASSERT_TRUE(ray_link_has(slice));
    TEST_ASSERT_EQ_I(ray_link_target_id(slice), custs_sym);

    /* (.col.target slice) builtin must also report the parent's target,
     * not garbage from reading the slice's bytes 8-15 as a sym ID. */
    ray_t* tgt_sym = ray_col_target_fn(slice);
    TEST_ASSERT_NOT_NULL(tgt_sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tgt_sym));
    TEST_ASSERT_EQ_I(tgt_sym->type, -RAY_SYM);
    TEST_ASSERT_EQ_I(tgt_sym->i64, custs_sym);
    ray_release(tgt_sym);

    /* Deref must work and produce the right values for rids [2,1,0]. */
    int64_t age_sym = ray_sym_intern("age", 3);
    ray_t* result = ray_link_deref(slice, age_sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->len, 3);
    int64_t* d = (int64_t*)ray_data(result);
    /* target.age = [18, 25, 42]; rids[1..4] = [2, 1, 0]. */
    TEST_ASSERT_EQ_I(d[0], 42);
    TEST_ASSERT_EQ_I(d[1], 25);
    TEST_ASSERT_EQ_I(d[2], 18);

    ray_release(result);
    ray_release(slice);
    ray_release(w);
    PASS();
}

/* ─── Empty link column ──────────────────────────────────────────── */

static test_result_t test_link_deref_empty_link(void) {
    ray_t* v = ray_vec_new(RAY_I64, 0);  /* zero-length link */
    v->len = 0;

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    ray_t* w = v;
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));
    TEST_ASSERT_EQ_I(w->len, 0);

    int64_t age_sym = ray_sym_intern("age", 3);
    ray_t* result = ray_link_deref(w, age_sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->len, 0);

    ray_release(result);
    ray_release(w);
    PASS();
}

/* ─── Probe miss (field not on target) returns NULL, not error ─────── */

static test_result_t test_link_deref_unknown_field(void) {
    int64_t rids[] = { 0, 1, 2 };
    ray_t* v = make_i64_vec(rids, 3);

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    ray_t* w = v;
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));

    /* Field 'phone' doesn't exist on the target; deref must return NULL,
     * not a hard error.  Letting the dotted-walk's method-dispatch
     * fallback (env.c:208-247) try other resolutions. */
    int64_t phone_sym = ray_sym_intern("phone", 5);
    ray_t* result = ray_link_deref(w, phone_sym);
    TEST_ASSERT_NULL(result);

    ray_release(w);
    PASS();
}

/* ─── Save→load with no link must NOT spuriously attach one ───────── */

static test_result_t test_link_save_no_link_no_sidecar(void) {
    int64_t xs[] = { 1, 2, 3 };
    ray_t* v = make_i64_vec(xs, 3);
    /* Plain int column — no link attached. */
    TEST_ASSERT_FALSE(v->attrs & RAY_ATTR_HAS_LINK);

    char path[] = "/tmp/link_no_sidecar_XXXXXX";
    int fd = mkstemp(path);
    TEST_ASSERT_TRUE(fd >= 0);
    close(fd);
    TEST_ASSERT_EQ_I(ray_col_save(v, path), RAY_OK);

    /* No `.link` sidecar should exist. */
    char link_path[256];
    snprintf(link_path, sizeof link_path, "%s.link", path);
    FILE* lf = fopen(link_path, "rb");
    if (lf) { fclose(lf); FAILF("unexpected sidecar at %s", link_path); }

    ray_t* loaded = ray_col_load(path);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_FALSE(loaded->attrs & RAY_ATTR_HAS_LINK);

    unlink(path);
    ray_release(loaded);
    ray_release(v);
    PASS();
}

/* ─── Slice + narrow-width sym target ────────────────────────────── */

static test_result_t test_link_deref_sym_slice_w8(void) {
    /* Build a narrow W8 sym column with 4 rows, then place a slice of
     * the last 3 rows into the table.  Without slice-aware width
     * resolution, the deref reads slice attrs (which carry W_MASK = 0
     * = W8) AND ray_data() multiplies slice_offset by 8 (W64 default
     * in ray_type_sizes), giving a misaligned base.  This test catches
     * both errors. */
    int64_t s_a = ray_sym_intern("aa", 2);
    int64_t s_b = ray_sym_intern("bb", 2);
    int64_t s_c = ray_sym_intern("cc", 2);
    int64_t s_d = ray_sym_intern("dd", 2);

    /* W8 sym vec: ['aa, 'bb, 'cc, 'dd] but stored as 1-byte indices.
     * ray_sym_vec_new + ray_vec_append handles the width-narrow path. */
    ray_t* full = ray_sym_vec_new(RAY_SYM_W8, 4);
    full = ray_vec_append(full, &s_a);
    full = ray_vec_append(full, &s_b);
    full = ray_vec_append(full, &s_c);
    full = ray_vec_append(full, &s_d);
    TEST_ASSERT_EQ_U((unsigned)(full->attrs & RAY_SYM_W_MASK), RAY_SYM_W8);

    /* Slice to rows [1..4): ['bb, 'cc, 'dd]. */
    ray_t* slice = ray_vec_slice(full, 1, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(slice));
    TEST_ASSERT_TRUE(slice->attrs & RAY_ATTR_SLICE);

    /* Build target table with the SLICE as the 'name' column. */
    int64_t ids[]  = { 100, 200, 300 };
    ray_t* idcol = make_i64_vec(ids, 3);
    ray_t* tab = ray_table_new(2);
    tab = ray_table_add_col(tab, ray_sym_intern("id",   2), idcol);
    tab = ray_table_add_col(tab, ray_sym_intern("name", 4), slice);
    ray_release(idcol);
    ray_release(slice);
    ray_release(full);

    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, tab);
    ray_release(tab);

    /* Link: rids point at the slice (not the full vec). */
    int64_t rids[] = { 0, 2, 1 };
    ray_t* v = make_i64_vec(rids, 3);
    ray_t* w = v;
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));

    int64_t name_sym = ray_sym_intern("name", 4);
    ray_t* result = ray_link_deref(w, name_sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_SYM);
    /* Result width must mirror the slice's parent width. */
    TEST_ASSERT_EQ_U((unsigned)(result->attrs & RAY_SYM_W_MASK), RAY_SYM_W8);

    /* Read elements back through ray_vec_get, which is width-aware,
     * and intern-compare with the expected names. */
    uint8_t* d = (uint8_t*)ray_data(result);
    TEST_ASSERT_EQ_U(d[0], (uint8_t)s_b);  /* slice[0] = parent[1] = 'bb */
    TEST_ASSERT_EQ_U(d[1], (uint8_t)s_d);  /* slice[2] = parent[3] = 'dd */
    TEST_ASSERT_EQ_U(d[2], (uint8_t)s_c);  /* slice[1] = parent[2] = 'cc */

    ray_release(result);
    ray_release(w);
    PASS();
}

/* ─── Pass 4: coexistence with HAS_INDEX ─────────────────────────── */

static test_result_t test_link_coexists_with_index(void) {
    int64_t rids[] = { 0, 1, 2, 1, 0 };
    ray_t* v = make_i64_vec(rids, 5);

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    /* Attach link first, then index. */
    ray_t* w = v;
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));
    TEST_ASSERT_TRUE(w->attrs & RAY_ATTR_HAS_LINK);

    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_index_attach_zone(&w)));
    TEST_ASSERT_TRUE(w->attrs & RAY_ATTR_HAS_INDEX);
    TEST_ASSERT_TRUE(w->attrs & RAY_ATTR_HAS_LINK);
    TEST_ASSERT_EQ_I(w->link_target, custs_sym);

    /* Drop the index — link must remain. */
    ray_t* x = w;
    ray_index_drop(&x);
    TEST_ASSERT_FALSE(x->attrs & RAY_ATTR_HAS_INDEX);
    TEST_ASSERT_TRUE (x->attrs & RAY_ATTR_HAS_LINK);
    TEST_ASSERT_EQ_I(x->link_target, custs_sym);

    /* Deref still works after index drop. */
    int64_t age_sym = ray_sym_intern("age", 3);
    ray_t* result = ray_link_deref(x, age_sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->len, 5);
    int64_t* d = (int64_t*)ray_data(result);
    TEST_ASSERT_EQ_I(d[0], 18);
    TEST_ASSERT_EQ_I(d[1], 25);
    TEST_ASSERT_EQ_I(d[2], 42);

    ray_release(result);
    ray_release(x);
    PASS();
}

/* ─── Pass 5: parted-table interaction ────────────────────────────── */

#define TMP_LINK_PART_DB    "/tmp/rayforce_test_link_parted_db"
#define TMP_LINK_PART_TBL   "facts"

/* Build a tiny dim "custs" + bind it in env at sym `custs`.
 * Returns the interned sym ID; caller does not need to release the table. */
static int64_t setup_custs_dim(void) {
    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);
    return custs_sym;
}

/* Helper: write a single splayed-table partition with one linked I64 column
 * "rid" (target = custs_sym) and one plain I64 column "qty". */
static ray_err_t write_link_partition(const char* part_dir,
                                      const int64_t* rids, int64_t n_rid,
                                      const int64_t* qtys, int64_t n_qty,
                                      int64_t custs_sym) {
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s/%s/" TMP_LINK_PART_TBL, ray_test_tmp(TMP_LINK_PART_DB), part_dir);
    if (ray_test_mkdir_p(dir) != 0) return RAY_ERR_IO;

    ray_t* ridcol = ray_vec_from_raw(RAY_I64, (void*)rids, n_rid);
    if (!ridcol || RAY_IS_ERR(ridcol)) return RAY_ERR_OOM;
    ray_t* w = ridcol;
    ray_retain(w);
    ray_t* attached = ray_link_attach(&w, custs_sym);
    if (!attached || RAY_IS_ERR(attached)) {
        ray_release(w); ray_release(ridcol);
        return RAY_ERR_TYPE;
    }
    ray_t* qtycol = ray_vec_from_raw(RAY_I64, (void*)qtys, n_qty);

    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, ray_sym_intern("rid", 3), w);
    tbl = ray_table_add_col(tbl, ray_sym_intern("qty", 3), qtycol);

    ray_err_t err = ray_splay_save(tbl, dir, NULL);

    ray_release(tbl);
    ray_release(qtycol);
    ray_release(w);
    ray_release(ridcol);
    return err;
}

/* When a parted table on disk carries a linked column with a .link sidecar,
 * loading via ray_read_parted must yield per-segment vectors that each carry
 * HAS_LINK + link_target.  This is the core path for streaming execution
 * across partitioned data — build_segment_table extracts segs[seg_idx] as-is,
 * so HAS_LINK on the segment is what makes deref work during streaming. */
static test_result_t test_link_parted_load_propagates(void) {
    int64_t custs_sym = setup_custs_dim();

    (void)ray_test_rm_rf(ray_test_tmp(TMP_LINK_PART_DB));

    int64_t r1[] = { 0, 1, 2 };
    int64_t q1[] = { 10, 20, 30 };
    TEST_ASSERT_EQ_I(write_link_partition("2024.01.01", r1, 3, q1, 3, custs_sym), RAY_OK);

    int64_t r2[] = { 2, 1 };
    int64_t q2[] = { 40, 50 };
    TEST_ASSERT_EQ_I(write_link_partition("2024.01.02", r2, 2, q2, 2, custs_sym), RAY_OK);

    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_LINK_PART_DB "/.sym")), RAY_OK);

    ray_t* parted = ray_read_parted(ray_test_tmp(TMP_LINK_PART_DB), TMP_LINK_PART_TBL);
    TEST_ASSERT_NOT_NULL(parted);
    TEST_ASSERT_FALSE(RAY_IS_ERR(parted));

    /* Schema: MAPCOMMON (date) + parted rid + parted qty = 3 cols. */
    TEST_ASSERT_EQ_I(ray_table_ncols(parted), 3);

    /* Locate the rid column (parted I64) and check each segment carries the
     * link.  The wrapper itself does not carry HAS_LINK — the per-segment
     * vectors do, because ray_col_mmap re-attaches via try_load_link_sidecar. */
    int64_t rid_name = ray_sym_intern("rid", 3);
    ray_t* rid_parted = ray_table_get_col(parted, rid_name);
    TEST_ASSERT_NOT_NULL(rid_parted);
    TEST_ASSERT_TRUE(RAY_IS_PARTED(rid_parted->type));
    TEST_ASSERT_EQ_I(RAY_PARTED_BASETYPE(rid_parted->type), RAY_I64);
    TEST_ASSERT_EQ_I(rid_parted->len, 2);

    ray_t** segs = (ray_t**)ray_data(rid_parted);
    TEST_ASSERT_NOT_NULL(segs[0]);
    TEST_ASSERT_NOT_NULL(segs[1]);

    /* Segment 0 must carry the link from disk. */
    TEST_ASSERT_TRUE (segs[0]->attrs & RAY_ATTR_HAS_LINK);
    TEST_ASSERT_EQ_I(segs[0]->link_target, custs_sym);
    TEST_ASSERT_EQ_I(segs[0]->len, 3);

    /* Segment 1 likewise. */
    TEST_ASSERT_TRUE (segs[1]->attrs & RAY_ATTR_HAS_LINK);
    TEST_ASSERT_EQ_I(segs[1]->link_target, custs_sym);
    TEST_ASSERT_EQ_I(segs[1]->len, 2);

    /* Deref segment 0 — produces dim's age column at rids [0, 1, 2] = [18, 25, 42]. */
    int64_t age_sym = ray_sym_intern("age", 3);
    ray_t* ages0 = ray_link_deref(segs[0], age_sym);
    TEST_ASSERT_NOT_NULL(ages0);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ages0));
    TEST_ASSERT_EQ_I(ages0->len, 3);
    int64_t* a0 = (int64_t*)ray_data(ages0);
    TEST_ASSERT_EQ_I(a0[0], 18);
    TEST_ASSERT_EQ_I(a0[1], 25);
    TEST_ASSERT_EQ_I(a0[2], 42);
    ray_release(ages0);

    /* Deref segment 1 — rids [2, 1] -> ages [42, 25]. */
    ray_t* ages1 = ray_link_deref(segs[1], age_sym);
    TEST_ASSERT_NOT_NULL(ages1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ages1));
    TEST_ASSERT_EQ_I(ages1->len, 2);
    int64_t* a1 = (int64_t*)ray_data(ages1);
    TEST_ASSERT_EQ_I(a1[0], 42);
    TEST_ASSERT_EQ_I(a1[1], 25);
    ray_release(ages1);

    ray_release(parted);
    (void)ray_test_rm_rf(ray_test_tmp(TMP_LINK_PART_DB));
    PASS();
}

/* The link-attach surface must refuse parted tables as targets — there's no
 * way to give them sensible deref semantics today (a global rowid would have
 * to be translated through partition row offsets, which the deref math does
 * not do).  Better an explicit nyi error than a silent NULL deref. */
static test_result_t test_link_attach_rejects_parted_target(void) {
    /* Build a parted table on disk and load via ray_read_parted so we have a
     * real RAY_TABLE-with-RAY_PARTED-cols handle to point at. */
    int64_t custs_sym = setup_custs_dim();
    (void)ray_test_rm_rf(ray_test_tmp(TMP_LINK_PART_DB));

    int64_t r1[] = { 0, 1, 2 };
    int64_t q1[] = { 10, 20, 30 };
    TEST_ASSERT_EQ_I(write_link_partition("2024.01.01", r1, 3, q1, 3, custs_sym), RAY_OK);
    int64_t r2[] = { 2, 1 };
    int64_t q2[] = { 40, 50 };
    TEST_ASSERT_EQ_I(write_link_partition("2024.01.02", r2, 2, q2, 2, custs_sym), RAY_OK);
    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_LINK_PART_DB "/.sym")), RAY_OK);

    ray_t* parted = ray_read_parted(ray_test_tmp(TMP_LINK_PART_DB), TMP_LINK_PART_TBL);
    TEST_ASSERT_NOT_NULL(parted);
    TEST_ASSERT_FALSE(RAY_IS_ERR(parted));

    /* Bind it under the sym `parted_dim`. */
    int64_t parted_sym = ray_sym_intern("parted_dim", 10);
    ray_env_set(parted_sym, parted);
    ray_release(parted);

    /* Build a plain I64 column we'd like to link to the parted table. */
    int64_t rids[] = { 0, 1, 0 };
    ray_t* v = make_i64_vec(rids, 3);

    ray_t* w = v;
    ray_retain(w);
    ray_t* attached = ray_link_attach(&w, parted_sym);
    /* Must fail — parted dims are not legal targets. */
    TEST_ASSERT_TRUE(RAY_IS_ERR(attached));
    /* And w must be untouched (no HAS_LINK leaked through). */
    TEST_ASSERT_FALSE(w->attrs & RAY_ATTR_HAS_LINK);

    ray_release(w);
    ray_release(v);
    (void)ray_test_rm_rf(ray_test_tmp(TMP_LINK_PART_DB));
    PASS();
}

/* Attach-time guard checks the env at attach, but the sym is resolved
 * at every deref.  If the user rebinds the same sym to a parted table
 * after attach (or loads a link via .link sidecar that names a sym
 * later bound to a parted table), the attach-time guard never fires.
 * Deref must catch this — a silent NULL return would let the wrong-
 * answer bug propagate. */
static test_result_t test_link_deref_rejects_parted_after_rebind(void) {
    int64_t custs_sym = setup_custs_dim();

    /* Attach link to the non-parted dim — succeeds. */
    int64_t rids[] = { 0, 1, 2 };
    ray_t* v = make_i64_vec(rids, 3);
    ray_t* w = v;
    ray_retain(w);
    ray_t* attached = ray_link_attach(&w, custs_sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(attached));

    /* Sanity: deref works while target is non-parted. */
    int64_t age_sym = ray_sym_intern("age", 3);
    ray_t* good = ray_link_deref(w, age_sym);
    TEST_ASSERT_NOT_NULL(good);
    TEST_ASSERT_FALSE(RAY_IS_ERR(good));
    TEST_ASSERT_EQ_I(good->len, 3);
    ray_release(good);

    /* Build a parted table on disk and rebind `custs` to it. */
    (void)ray_test_rm_rf(ray_test_tmp(TMP_LINK_PART_DB));
    int64_t r1[] = { 0, 1 };
    int64_t q1[] = { 10, 20 };
    TEST_ASSERT_EQ_I(write_link_partition("2024.01.01", r1, 2, q1, 2, custs_sym), RAY_OK);
    int64_t r2[] = { 1, 0 };
    int64_t q2[] = { 30, 40 };
    TEST_ASSERT_EQ_I(write_link_partition("2024.01.02", r2, 2, q2, 2, custs_sym), RAY_OK);
    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_LINK_PART_DB "/.sym")), RAY_OK);

    ray_t* parted = ray_read_parted(ray_test_tmp(TMP_LINK_PART_DB), TMP_LINK_PART_TBL);
    TEST_ASSERT_NOT_NULL(parted);
    TEST_ASSERT_FALSE(RAY_IS_ERR(parted));

    /* Rebind: the same sym now resolves to a parted table. */
    ray_env_set(custs_sym, parted);
    ray_release(parted);

    /* Deref must surface a real error, not silent NULL. */
    ray_t* bad = ray_link_deref(w, age_sym);
    TEST_ASSERT_TRUE(RAY_IS_ERR(bad));

    ray_release(w);
    ray_release(v);
    (void)ray_test_rm_rf(ray_test_tmp(TMP_LINK_PART_DB));
    PASS();
}

/* End-to-end: when a user resolves a dotted name (`facts.age`), env.c walks
 * the segments and calls ray_link_deref under the hood.  An error from
 * ray_link_deref must propagate to the caller — not get swallowed and
 * surfaced as "name undefined", which would convert a real wrong-answer
 * guard into a confusing message.  This test rebinds the link target to a
 * parted table mid-session and confirms the dotted walk returns RAY_IS_ERR
 * rather than NULL. */
static test_result_t test_link_dotted_resolve_propagates_parted_error(void) {
    int64_t custs_sym = setup_custs_dim();

    /* Bind a fact column with HAS_LINK -> custs under the name `facts`. */
    int64_t rids[] = { 0, 1, 2 };
    ray_t* v = make_i64_vec(rids, 3);
    ray_t* w = v;
    ray_retain(w);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));

    int64_t facts_sym = ray_sym_intern("facts", 5);
    ray_env_set(facts_sym, w);

    /* Sanity: dotted resolve `facts.age` works while custs is non-parted. */
    int64_t facts_age = ray_sym_intern("facts.age", 9);
    ray_t* good = ray_env_resolve(facts_age);
    TEST_ASSERT_NOT_NULL(good);
    TEST_ASSERT_FALSE(RAY_IS_ERR(good));
    TEST_ASSERT_EQ_I(good->len, 3);
    int64_t* gd = (int64_t*)ray_data(good);
    TEST_ASSERT_EQ_I(gd[0], 18);
    TEST_ASSERT_EQ_I(gd[1], 25);
    TEST_ASSERT_EQ_I(gd[2], 42);
    ray_release(good);

    /* Rebind custs to a parted table on disk. */
    (void)ray_test_rm_rf(ray_test_tmp(TMP_LINK_PART_DB));
    int64_t r1[] = { 0, 1 };
    int64_t q1[] = { 10, 20 };
    TEST_ASSERT_EQ_I(write_link_partition("2024.01.01", r1, 2, q1, 2, custs_sym), RAY_OK);
    int64_t r2[] = { 1, 0 };
    int64_t q2[] = { 30, 40 };
    TEST_ASSERT_EQ_I(write_link_partition("2024.01.02", r2, 2, q2, 2, custs_sym), RAY_OK);
    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_LINK_PART_DB "/.sym")), RAY_OK);
    ray_t* parted = ray_read_parted(ray_test_tmp(TMP_LINK_PART_DB), TMP_LINK_PART_TBL);
    TEST_ASSERT_NOT_NULL(parted);
    TEST_ASSERT_FALSE(RAY_IS_ERR(parted));
    ray_env_set(custs_sym, parted);
    ray_release(parted);

    /* The dotted walk must surface the deref-time guard's nyi error rather
     * than swallow it into a generic NULL ("name undefined").  Without the
     * env.c change that propagates RAY_IS_ERR through env_resolve, this is
     * exactly the bypass the reviewer flagged: deref-time guard fires inside
     * ray_link_deref but never reaches the user. */
    ray_t* bad = ray_env_resolve(facts_age);
    TEST_ASSERT_NOT_NULL(bad);
    TEST_ASSERT_TRUE(RAY_IS_ERR(bad));

    ray_release(w);
    ray_release(v);
    (void)ray_test_rm_rf(ray_test_tmp(TMP_LINK_PART_DB));
    PASS();
}

/* End-to-end through the VM: ray_eval_str("facts.age") goes through
 * op_resolve (or the tree-walker resolve path), both of which previously
 * pushed RAY_IS_ERR(val) onto the stack as if it were a normal value.
 * The fix surfaces it as a VM error via vm_err_obj/goto vm_error.
 *
 * Without this fix, an unwary downstream op would either propagate the
 * error coincidentally, leak refs on it, or read fields off of it as if
 * it were a real value.  The user-visible symptom: the nyi message gets
 * lost or replaced with whatever generic error the next op produces. */
static test_result_t test_link_vm_eval_propagates_parted_error(void) {
    int64_t custs_sym = setup_custs_dim();

    /* Bind a fact column with HAS_LINK -> custs under the name `facts`. */
    int64_t rids[] = { 0, 1, 2 };
    ray_t* v = make_i64_vec(rids, 3);
    ray_t* w = v;
    ray_retain(w);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));
    ray_env_set(ray_sym_intern("facts", 5), w);

    /* Sanity: VM eval of `facts.age` yields the dim's age column rows. */
    ray_t* good = ray_eval_str("facts.age");
    TEST_ASSERT_NOT_NULL(good);
    TEST_ASSERT_FALSE(RAY_IS_ERR(good));
    TEST_ASSERT_EQ_I(good->len, 3);
    ray_release(good);

    /* Rebind custs to a parted table. */
    (void)ray_test_rm_rf(ray_test_tmp(TMP_LINK_PART_DB));
    int64_t r1[] = { 0, 1 };
    int64_t q1[] = { 10, 20 };
    TEST_ASSERT_EQ_I(write_link_partition("2024.01.01", r1, 2, q1, 2, custs_sym), RAY_OK);
    int64_t r2[] = { 1, 0 };
    int64_t q2[] = { 30, 40 };
    TEST_ASSERT_EQ_I(write_link_partition("2024.01.02", r2, 2, q2, 2, custs_sym), RAY_OK);
    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_LINK_PART_DB "/.sym")), RAY_OK);
    ray_t* parted = ray_read_parted(ray_test_tmp(TMP_LINK_PART_DB), TMP_LINK_PART_TBL);
    TEST_ASSERT_NOT_NULL(parted);
    TEST_ASSERT_FALSE(RAY_IS_ERR(parted));
    ray_env_set(custs_sym, parted);
    ray_release(parted);

    /* Through-the-VM eval must surface the deref-time guard's nyi error. */
    ray_t* bad = ray_eval_str("facts.age");
    TEST_ASSERT_NOT_NULL(bad);
    TEST_ASSERT_TRUE(RAY_IS_ERR(bad));

    ray_release(w);
    ray_release(v);
    (void)ray_test_rm_rf(ray_test_tmp(TMP_LINK_PART_DB));
    PASS();
}

/* ─── Long column paths: the .link sidecar at 1014..1019 bytes (#2945) ── */

#define TMP_LINK_LONG_ROOT "/tmp/rayforce_test_link_long"

/* The 1014..1019-byte column paths need a Linux-sized path limit: on macOS the
 * kernel's PATH_MAX (1024, with /tmp expanded to /private/tmp) and on Windows
 * MAX_PATH refuse them for the filesystem, not the sidecar.  The Linux runner
 * covers the regression. */
#if defined(__APPLE__) || defined(_WIN32)
#define LINK_LONG_PLATFORM_SKIP() \
    SKIP("column paths past 1013 bytes need Linux PATH_MAX (macOS PATH_MAX and Windows MAX_PATH refuse them)")
#else
#define LINK_LONG_PLATFORM_SKIP() ((void)0)
#endif

/* 0: a short, unpadded control path. */
static const size_t LINK_LONG_LENS[] = { 0, 1013, 1014, 1017, 1018, 1019 };

/* out := a + b + c, false when it does not fit cap (no snprintf: the
 * paths here are of runtime length). */
static bool link_long_join(char* out, size_t cap, const char* a, const char* b, const char* c) {
    size_t la = strlen(a), lb = strlen(b), lc = strlen(c);
    if (la + lb + lc >= cap) return false;
    memcpy(out, a, la);
    memcpy(out + la, b, lb);
    memcpy(out + la + lb, c, lc + 1);
    return true;
}

/* buf := base extended by "/x..." components (each name under 255 bytes)
 * to exactly n bytes.  False when n does not fit cap or is too short. */
static bool link_long_dir(char* buf, size_t cap, const char* base, size_t n) {
    size_t len = strlen(base);
    if (n >= cap || n < len + 2) return false;
    memcpy(buf, base, len);
    size_t pos = len, rem = n - len;
    while (rem > 0) {
        /* A segment is "/" plus seg-1 name bytes; rem never becomes 1. */
        size_t seg = rem > 202 ? 201 : rem;
        buf[pos++] = '/';
        memset(buf + pos, 'x', seg - 1);
        pos += seg - 1;
        rem -= seg;
    }
    buf[pos] = '\0';
    return true;
}

/* col := <dir>/<leaf>, where <dir> is the exact (len - 1 - strlen(leaf))
 * byte directory under base, created: col is exactly len bytes. */
static bool link_long_col(char* col, size_t cap, const char* base, size_t len, const char* leaf) {
    char dir[1100];
    size_t tail = 1 + strlen(leaf);
    if (len < tail || !link_long_dir(dir, sizeof dir, base, len - tail)) return false;
    if (ray_test_mkdir_p(dir) != 0) return false;
    return link_long_join(col, cap, dir, "/", leaf);
}

static long link_long_slurp(const char* p, unsigned char* buf, size_t cap) {
    FILE* f = fopen(p, "rb");
    if (!f) return -1;
    size_t n = fread(buf, 1, cap, f);
    int eof = feof(f);
    fclose(f);
    return eof ? (long)n : -1;
}

/* The sidecar of col holds exactly `want` (the target sym name). */
static bool link_long_sidecar_is(const char* col, const char* want) {
    char lp[1100];
    if (!link_long_join(lp, sizeof lp, col, ".link", "")) return false;
    unsigned char b[64];
    long n = link_long_slurp(lp, b, sizeof b);
    return n >= 0 && (size_t)n == strlen(want) && memcmp(b, want, (size_t)n) == 0;
}

static bool link_long_sidecar_absent(const char* col) {
    char lp[1100];
    if (!link_long_join(lp, sizeof lp, col, ".link", "")) return false;
    FILE* f = fopen(lp, "rb");
    if (f) { fclose(f); return false; }
    return true;
}

static bool link_long_name_is(ray_t* v, const char* name) {
    if (!(v->attrs & RAY_ATTR_HAS_LINK)) return false;
    ray_t* s = ray_sym_str(v->link_target);
    return s && ray_str_len(s) == strlen(name) &&
           memcmp(ray_str_ptr(s), name, strlen(name)) == 0;
}

static void link_long_unlink_all(const char* col) {
    char p[1100];
    static const char* const sfx[] = { "", ".link", ".tmp", ".link.tmp" };
    for (size_t i = 0; i < sizeof sfx / sizeof sfx[0]; i++) {
        if (link_long_join(p, sizeof p, col, sfx[i], "")) (void)remove(p);
    }
}

static bool link_long_vec_is(ray_t* v, const int64_t* want, int64_t n) {
    if (RAY_IS_ERR(v) || v->len != n) return false;
    const int64_t* d = (const int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) if (d[i] != want[i]) return false;
    return true;
}

/* A linked I64 column saved, sidecar-checked and reloaded at each length
 * (both load paths), and an unlinked control beside it at the same length. */
static test_result_t test_link_long_path_roundtrip(void) {
    LINK_LONG_PLATFORM_SKIP();
    const char* base = ray_test_tmp(TMP_LINK_LONG_ROOT "/roundtrip");
    (void)ray_test_rm_rf(base);
    int64_t rids[] = { 0, 1, 2 };

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    for (size_t i = 0; i < sizeof LINK_LONG_LENS / sizeof LINK_LONG_LENS[0]; i++) {
        size_t L = LINK_LONG_LENS[i];
        char col[1100], ucol[1100];
        if (L == 0) {
            TEST_ASSERT_TRUE(link_long_join(col, sizeof col, base, "/short/c", ""));
            TEST_ASSERT_TRUE(link_long_join(ucol, sizeof ucol, base, "/short/u", ""));
            TEST_ASSERT_EQ_I(ray_test_mkdir_p(base), 0);
            char sdir[1100];
            TEST_ASSERT_TRUE(link_long_join(sdir, sizeof sdir, base, "/short", ""));
            TEST_ASSERT_EQ_I(ray_test_mkdir_p(sdir), 0);
        } else {
            TEST_ASSERT_TRUE(link_long_col(col, sizeof col, base, L, "c"));
            TEST_ASSERT_TRUE(link_long_col(ucol, sizeof ucol, base, L, "u"));
            TEST_ASSERT_EQ_I(strlen(col), L);
        }

        ray_t* w = make_i64_vec(rids, 3);
        TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));
        TEST_ASSERT_EQ_I(ray_col_save(w, col), RAY_OK);
        TEST_ASSERT_TRUE(link_long_sidecar_is(col, "custs"));

        ray_t* loaded = ray_col_load(col);
        TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
        TEST_ASSERT_TRUE(link_long_name_is(loaded, "custs"));
        TEST_ASSERT_EQ_I(loaded->link_target, custs_sym);
        TEST_ASSERT_TRUE(link_long_vec_is(loaded, rids, 3));

        ray_t* mapped = ray_col_mmap(col);
        TEST_ASSERT_FALSE(RAY_IS_ERR(mapped));
        TEST_ASSERT_TRUE(link_long_name_is(mapped, "custs"));
        TEST_ASSERT_EQ_I(mapped->link_target, custs_sym);

        /* Unlinked control at the same length: plain read, no sidecar. */
        ray_t* plain = make_i64_vec(rids, 3);
        TEST_ASSERT_EQ_I(ray_col_save(plain, ucol), RAY_OK);
        TEST_ASSERT_TRUE(link_long_sidecar_absent(ucol));
        ray_t* uloaded = ray_col_load(ucol);
        TEST_ASSERT_FALSE(RAY_IS_ERR(uloaded));
        TEST_ASSERT_FALSE(uloaded->attrs & RAY_ATTR_HAS_LINK);
        TEST_ASSERT_TRUE(link_long_vec_is(uloaded, rids, 3));

        ray_release(uloaded);
        ray_release(plain);
        ray_release(mapped);
        ray_release(loaded);
        ray_release(w);
        link_long_unlink_all(col);
        link_long_unlink_all(ucol);
    }
    (void)ray_test_rm_rf(base);
    PASS();
}

/* A sidecar written in a short directory follows the directory when it is
 * moved to a 1018-byte column path, and back: both loads see the target. */
static test_result_t test_link_long_path_moved_directory(void) {
    LINK_LONG_PLATFORM_SKIP();
    const char* base = ray_test_tmp(TMP_LINK_LONG_ROOT "/moved");
    (void)ray_test_rm_rf(base);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(base), 0);
    int64_t rids[] = { 0, 1, 2 };

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    char shortdir[1100], shortcol[1100];
    TEST_ASSERT_TRUE(link_long_join(shortdir, sizeof shortdir, base, "/src", ""));
    TEST_ASSERT_TRUE(link_long_join(shortcol, sizeof shortcol, shortdir, "/c", ""));
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(shortdir), 0);

    ray_t* w = make_i64_vec(rids, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));
    TEST_ASSERT_EQ_I(ray_col_save(w, shortcol), RAY_OK);

    /* Move the directory so the column path is 1018 bytes. */
    char longdir[1100], parent[1100], longcol[1100];
    TEST_ASSERT_TRUE(link_long_dir(longdir, sizeof longdir, base, 1016));
    TEST_ASSERT_TRUE(link_long_join(parent, sizeof parent, longdir, "", ""));
    *strrchr(parent, '/') = '\0';
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(parent), 0);
    TEST_ASSERT_EQ_I(rename(shortdir, longdir), 0);
    TEST_ASSERT_TRUE(link_long_join(longcol, sizeof longcol, longdir, "/c", ""));
    TEST_ASSERT_EQ_I(strlen(longcol), 1018);
    TEST_ASSERT_TRUE(link_long_sidecar_is(longcol, "custs"));

    ray_t* moved = ray_col_load(longcol);
    TEST_ASSERT_FALSE(RAY_IS_ERR(moved));
    TEST_ASSERT_TRUE(link_long_name_is(moved, "custs"));
    TEST_ASSERT_EQ_I(moved->link_target, custs_sym);
    TEST_ASSERT_TRUE(link_long_vec_is(moved, rids, 3));
    ray_t* mapped = ray_col_mmap(longcol);
    TEST_ASSERT_FALSE(RAY_IS_ERR(mapped));
    TEST_ASSERT_EQ_I(mapped->link_target, custs_sym);

    /* And back to a short directory. */
    char backdir[1100], backcol[1100];
    TEST_ASSERT_TRUE(link_long_join(backdir, sizeof backdir, base, "/back", ""));
    TEST_ASSERT_EQ_I(rename(longdir, backdir), 0);
    TEST_ASSERT_TRUE(link_long_join(backcol, sizeof backcol, backdir, "/c", ""));
    ray_t* back = ray_col_load(backcol);
    TEST_ASSERT_FALSE(RAY_IS_ERR(back));
    TEST_ASSERT_TRUE(link_long_name_is(back, "custs"));

    ray_release(back);
    ray_release(mapped);
    ray_release(moved);
    ray_release(w);
    (void)ray_test_rm_rf(base);
    PASS();
}

/* An unlinked save over a linked column removes the stale sidecar, at the
 * lengths the sidecar used to be dropped at, so the reload is unlinked. */
static test_result_t test_link_long_path_unlinked_clears_sidecar(void) {
    LINK_LONG_PLATFORM_SKIP();
    const char* base = ray_test_tmp(TMP_LINK_LONG_ROOT "/stale");
    (void)ray_test_rm_rf(base);
    int64_t rids[] = { 0, 1, 2 };

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    static const size_t lens[] = { 1014, 1018 };
    for (size_t i = 0; i < sizeof lens / sizeof lens[0]; i++) {
        char col[1100];
        TEST_ASSERT_TRUE(link_long_col(col, sizeof col, base, lens[i], "c"));
        ray_t* w = make_i64_vec(rids, 3);
        TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));
        TEST_ASSERT_EQ_I(ray_col_save(w, col), RAY_OK);
        TEST_ASSERT_TRUE(link_long_sidecar_is(col, "custs"));

        ray_t* plain = make_i64_vec(rids, 3);
        TEST_ASSERT_EQ_I(ray_col_save(plain, col), RAY_OK);
        TEST_ASSERT_TRUE(link_long_sidecar_absent(col));
        ray_t* loaded = ray_col_load(col);
        TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
        TEST_ASSERT_FALSE(loaded->attrs & RAY_ATTR_HAS_LINK);
        TEST_ASSERT_TRUE(link_long_vec_is(loaded, rids, 3));

        ray_release(loaded);
        ray_release(plain);
        ray_release(w);
        link_long_unlink_all(col);
    }
    (void)ray_test_rm_rf(base);
    PASS();
}

/* A linked save that cannot stage its sidecar is refused before the column
 * is replaced: the old column and sidecar keep their bytes, no .tmp is left,
 * and the blocking entry the test created is untouched. */
static test_result_t test_link_long_path_sidecar_failure_refuses(void) {
    LINK_LONG_PLATFORM_SKIP();
    const char* base = ray_test_tmp(TMP_LINK_LONG_ROOT "/refuse");
    (void)ray_test_rm_rf(base);
    int64_t rids[] = { 0, 1, 2 };
    int64_t new_vals[] = { 7, 8, 9 };

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    char col[1100], blocker[1100], tmp[1100];
    TEST_ASSERT_TRUE(link_long_col(col, sizeof col, base, 1018, "c"));
    TEST_ASSERT_TRUE(link_long_join(blocker, sizeof blocker, col, ".link.tmp", ""));
    TEST_ASSERT_TRUE(link_long_join(tmp, sizeof tmp, col, ".tmp", ""));

    ray_t* w = make_i64_vec(rids, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));
    TEST_ASSERT_EQ_I(ray_col_save(w, col), RAY_OK);

    static unsigned char before[4096], after[4096];
    long nb = link_long_slurp(col, before, sizeof before);
    TEST_ASSERT_TRUE(nb > 0);

    /* A directory where the sidecar's staging file goes: fopen cannot open it. */
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(blocker), 0);

    ray_t* w2 = make_i64_vec(new_vals, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w2, custs_sym)));
    TEST_ASSERT_EQ_I(ray_col_save(w2, col), RAY_ERR_IO);

    long na = link_long_slurp(col, after, sizeof after);
    TEST_ASSERT_EQ_I(na, nb);
    TEST_ASSERT_MEM_EQ((size_t)nb, before, after);
    TEST_ASSERT_TRUE(link_long_sidecar_is(col, "custs"));
    FILE* tf = fopen(tmp, "rb");
    if (tf) { fclose(tf); FAILF("save left a temp file at %s", tmp); }
    struct stat st;
    TEST_ASSERT_EQ_I(stat(blocker, &st), 0);
    TEST_ASSERT_TRUE(S_ISDIR(st.st_mode));

    ray_t* loaded = ray_col_load(col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_TRUE(link_long_name_is(loaded, "custs"));
    TEST_ASSERT_TRUE(link_long_vec_is(loaded, rids, 3));

    ray_release(loaded);
    ray_release(w2);
    ray_release(w);
    (void)ray_test_rm_rf(blocker);
    link_long_unlink_all(col);
    (void)ray_test_rm_rf(base);
    PASS();
}

/* A column path one byte past what the column's own .tmp allows is refused
 * before anything is written: the existing column and sidecar are unchanged. */
static test_result_t test_link_long_path_over_limit_refused(void) {
    LINK_LONG_PLATFORM_SKIP();
    const char* base = ray_test_tmp(TMP_LINK_LONG_ROOT "/over");
    (void)ray_test_rm_rf(base);
    int64_t rids[] = { 0, 1, 2 };

    ray_t* target = build_target_table("custs");
    int64_t custs_sym = ray_sym_intern("custs", 5);
    ray_env_set(custs_sym, target);
    ray_release(target);

    char col[1100], tmp[1100];
    TEST_ASSERT_TRUE(link_long_col(col, sizeof col, base, 1020, "c"));
    TEST_ASSERT_TRUE(link_long_join(tmp, sizeof tmp, col, ".tmp", ""));
    static const unsigned char old[] = "existing column bytes";
    FILE* f = fopen(col, "wb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQ_I(fwrite(old, 1, sizeof old - 1, f), sizeof old - 1);
    fclose(f);
    char lp[1100];
    TEST_ASSERT_TRUE(link_long_join(lp, sizeof lp, col, ".link", ""));
    f = fopen(lp, "wb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQ_I(fwrite("custs", 1, 5, f), 5);
    fclose(f);

    ray_t* w = make_i64_vec(rids, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ray_link_attach(&w, custs_sym)));
    TEST_ASSERT_EQ_I(ray_col_save(w, col), RAY_ERR_IO);

    static unsigned char after[256];
    long na = link_long_slurp(col, after, sizeof after);
    TEST_ASSERT_EQ_I(na, (long)(sizeof old - 1));
    TEST_ASSERT_MEM_EQ(sizeof old - 1, old, after);
    TEST_ASSERT_TRUE(link_long_sidecar_is(col, "custs"));
    FILE* tf = fopen(tmp, "rb");
    if (tf) { fclose(tf); FAILF("save left a temp file at %s", tmp); }

    ray_release(w);
    link_long_unlink_all(col);
    (void)ray_test_rm_rf(base);
    PASS();
}

const test_entry_t link_entries[] = {
    { "link/long_path_roundtrip",            test_link_long_path_roundtrip,           link_setup, link_teardown },
    { "link/long_path_moved_directory",      test_link_long_path_moved_directory,     link_setup, link_teardown },
    { "link/long_path_unlinked_clears",      test_link_long_path_unlinked_clears_sidecar, link_setup, link_teardown },
    { "link/long_path_sidecar_refused",      test_link_long_path_sidecar_failure_refuses, link_setup, link_teardown },
    { "link/long_path_over_limit_refused",   test_link_long_path_over_limit_refused,  link_setup, link_teardown },
    { "link/attach_basic",                   test_link_attach_basic,                  link_setup, link_teardown },
    { "link/reject_wrong_type",              test_link_reject_wrong_type,             link_setup, link_teardown },
    { "link/reject_unknown_target",          test_link_reject_unknown_target,         link_setup, link_teardown },
    { "link/with_inline_nulls_promotes",     test_link_with_inline_nulls_promotes,    link_setup, link_teardown },
    { "link/mutation_preserves_link",        test_link_mutation_preserves_link,       link_setup, link_teardown },
    { "link/deref_basic",                    test_link_deref_basic,                   link_setup, link_teardown },
    { "link/deref_null_propagation",         test_link_deref_null_propagation,        link_setup, link_teardown },
    { "link/deref_oob_yields_null",          test_link_deref_oob_yields_null,         link_setup, link_teardown },
    { "link/persistence_roundtrip",          test_link_persistence_roundtrip,         link_setup, link_teardown },
    { "link/persistence_long_target_name",   test_link_persistence_long_target_name,  link_setup, link_teardown },
    { "link/coexists_with_index",            test_link_coexists_with_index,           link_setup, link_teardown },
    { "link/mmap_loads_sidecar",             test_link_mmap_loads_sidecar,            link_setup, link_teardown },
    { "link/deref_no_target_leak",           test_link_deref_no_target_leak,          link_setup, link_teardown },
    { "link/deref_sym_target",               test_link_deref_sym_target,              link_setup, link_teardown },
    { "link/deref_str_target",               test_link_deref_str_target,              link_setup, link_teardown },
    { "link/deref_sym_slice_w8",             test_link_deref_sym_slice_w8,            link_setup, link_teardown },
    { "link/deref_empty_link",               test_link_deref_empty_link,              link_setup, link_teardown },
    { "link/deref_unknown_field",            test_link_deref_unknown_field,           link_setup, link_teardown },
    { "link/save_no_link_no_sidecar",        test_link_save_no_link_no_sidecar,       link_setup, link_teardown },
    { "link/alter_set_failed_no_leak",       test_link_alter_set_failed_no_leak,      link_setup, link_teardown },
    { "link/alter_set_dotted_in_place",      test_link_alter_set_dotted_in_place,     link_setup, link_teardown },
    { "link/alter_set_cow_fail_null",        test_link_alter_set_cow_fail_null,       link_setup, link_teardown },
    { "link/alter_set_cow_fail_error",       test_link_alter_set_cow_fail_error,      link_setup, link_teardown },
    { "link/slice_inherits",                 test_link_slice_inherits,                link_setup, link_teardown },
    { "link/parted_load_propagates",         test_link_parted_load_propagates,        link_setup, link_teardown },
    { "link/attach_rejects_parted_target",   test_link_attach_rejects_parted_target,  link_setup, link_teardown },
    { "link/deref_rejects_parted_after_rebind", test_link_deref_rejects_parted_after_rebind, link_setup, link_teardown },
    { "link/dotted_resolve_propagates_parted_error", test_link_dotted_resolve_propagates_parted_error, link_setup, link_teardown },
    { "link/vm_eval_propagates_parted_error",        test_link_vm_eval_propagates_parted_error,       link_setup, link_teardown },
    { NULL, NULL, NULL, NULL },
};
