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


#define _POSIX_C_SOURCE 200809L
#include "test.h"
#include <rayforce.h>
#include "mem/heap.h"
#include "ops/ops.h"
#include "ops/idxop.h"
#include "ops/colbind.h"
#include "ops/fused_pred.h"
#include "ops/fused_topk.h"
#include "ops/internal.h"
#include "ops/rowsel.h"
#include "ops/agg_engine.h"
#include "ops/fused_group.h"
#include "lang/parse.h"
#include "table/sym.h"
#include "table/table.h"
#include "core/runtime.h"
#include "lang/eval.h"
#include "core/platform.h"
#include "store/col.h"
#include "store/colrange.h"
#include "table/domain.h"
#include "store/encfmt.h"
#include "store/enccol.h"
#include "store/splay.h"
#include "store/part.h"
#include "store/serde.h"
#include "store/stream.h"
#include "store/fileio.h"
#include "vec/str.h"
#include "ops/datalog.h"
#include "core/ipc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CS_TMP "/tmp/rayforce_compress"

static void cs_setup(void)    { ray_heap_init(); (void)ray_sym_init(); (void)ray_test_rm_rf(ray_test_tmp(CS_TMP)); (void)ray_test_mkdir_p(ray_test_tmp(CS_TMP)); }
static void cs_teardown(void) { ray_test_hooks_off(); (void)ray_test_rm_rf(ray_test_tmp(CS_TMP)); ray_sym_destroy(); ray_heap_destroy(); }

static ray_t* i64_col(int64_t n, int64_t mul) {
    ray_t* v = ray_vec_new(RAY_I64, n); v->len = n;
    for (int64_t i = 0; i < n; i++) ((int64_t*)ray_data(v))[i] = i * mul;
    return v;
}

/* A loaded table whose column `a` is generation 2 and `b` generation 0. */
static ray_t* mixed_table(void) {
    char p[1024];
    (void)ray_test_mkdir_p(ray_test_tmp(CS_TMP "/mix"));
    ray_t* a = i64_col(3000, 3); ray_t* b = i64_col(3000, 5);
    TEST_PATHF(p, "%s/mix/a", ray_test_tmp(CS_TMP)); ray_col_save_gen(a, p, 2);
    TEST_PATHF(p, "%s/mix/b", ray_test_tmp(CS_TMP)); ray_col_save_gen(b, p, 0);
    ray_release(a); ray_release(b);
    ray_t* names = ray_vec_new(RAY_STR, 2);
    names = ray_str_vec_append(names, "a", 1); names = ray_str_vec_append(names, "b", 1);
    TEST_PATHF(p, "%s/mix/.d", ray_test_tmp(CS_TMP)); ray_col_save(names, p); ray_release(names);
    return ray_read_splayed(ray_test_tmp(CS_TMP "/mix"), NULL);
}

static test_result_t test_meta_without_decode(void) {
    ray_t* t = mixed_table();
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    ray_enc_counters_reset();
    ray_col_meta_t m;
    TEST_ASSERT_TRUE(ray_table_col_meta(t, ray_sym_intern("a", 1), &m));
    TEST_ASSERT_EQ_I(m.type, RAY_I64);
    TEST_ASSERT_EQ_I(m.len, 3000);
    TEST_ASSERT_TRUE(m.enc != NULL);
    TEST_ASSERT_EQ_I(ray_col_meta_nulls(&m), 0);
    TEST_ASSERT_TRUE(ray_table_col_meta(t, ray_sym_intern("b", 1), &m));
    TEST_ASSERT_TRUE(m.enc == NULL);
    TEST_ASSERT_EQ_I(ray_col_meta_nulls(&m), -1);
    TEST_ASSERT_FALSE(ray_table_col_meta(t, ray_sym_intern("zz", 2), &m));
    ray_t* ix = (ray_t*)1;
    TEST_ASSERT_NULL(ray_table_col_index(t, ray_sym_intern("a", 1), &ix));
    TEST_ASSERT_NULL(ix);                                   /* no index, no decode */
    TEST_ASSERT_FALSE(ray_table_col_has_nulls(t, ray_sym_intern("a", 1)));
    ray_enc_counters_t k; ray_enc_counters_get(&k);
    TEST_ASSERT_EQ_U(k.materialized, 0);
    ray_t* a = ray_table_col(t, ray_sym_intern("a", 1));
    TEST_ASSERT_TRUE(a && !RAY_IS_ERR(a) && a->type == RAY_I64);
    TEST_ASSERT_EQ_PTR(ray_table_col_idx(t, 0), a);         /* cached */
    TEST_ASSERT_TRUE(ray_table_get_col_enc(t, ray_sym_intern("a", 1)) != NULL);
    TEST_ASSERT_NULL(ray_table_get_col_enc(t, ray_sym_intern("b", 1)));
    ray_enc_counters_get(&k);
    TEST_ASSERT_EQ_U(k.materialized, 1);
    ray_release(t);
    PASS();
}

/* Legacy getters: absent, non-table and success, each after a stale error
 * in the slot, keep its message. */
static test_result_t test_legacy_getters(void) {
    ray_t* t = mixed_table();
    ray_t* stale;
    stale = ray_error("domain", "stale"); ray_error_free(stale);
    TEST_ASSERT_NULL(ray_table_get_col(t, ray_sym_intern("zz", 2)));
    TEST_ASSERT_STR_EQ(ray_error_msg(), "stale");
    stale = ray_error("domain", "stale"); ray_error_free(stale);
    ray_t* atom = ray_i64(3);
    TEST_ASSERT_NULL(ray_table_get_col(atom, 0));
    TEST_ASSERT_STR_EQ(ray_error_msg(), "stale");
    ray_release(atom);
    stale = ray_error("domain", "stale"); ray_error_free(stale);
    TEST_ASSERT_NOT_NULL(ray_table_get_col(t, ray_sym_intern("a", 1)));
    TEST_ASSERT_STR_EQ(ray_error_msg(), "stale");
    ray_release(t);
    PASS();
}

typedef struct { ray_t* t; int64_t id; ray_t* got; } cs_thr_t;
static void cs_col_thread(void* raw) {
    cs_thr_t* x = raw;
    x->got = ray_table_col(x->t, x->id);
    ray_heap_abandon();
}

static test_result_t test_concurrent_one_materialization(void) {
    ray_t* t = mixed_table();
    ray_enc_counters_reset();
    cs_thr_t th[8]; ray_thread_t id[8];
    for (int i = 0; i < 8; i++) { th[i].t = t; th[i].id = ray_sym_intern("a", 1); th[i].got = NULL;
        TEST_ASSERT_EQ_I(ray_thread_create(&id[i], cs_col_thread, &th[i]), RAY_OK); }
    for (int i = 0; i < 8; i++) ray_thread_join(id[i]);
    for (int i = 1; i < 8; i++) TEST_ASSERT_EQ_PTR(th[i].got, th[0].got);
    ray_enc_counters_t k; ray_enc_counters_get(&k);
    TEST_ASSERT_EQ_U(k.materialized, 1);
    ray_release(t);
    PASS();
}

typedef struct { ray_t* t; int64_t id; ray_t* ix; ray_t* err; } cs_ix_thr_t;
static void cs_index_thread(void* raw) {
    cs_ix_thr_t* x = raw;
    x->err = ray_table_col_index(x->t, x->id, &x->ix);
    ray_heap_abandon();
}

/* Many threads asking one fresh UNIQUE column for its index: one
 * materialization, one root for all. */
static test_result_t test_concurrent_col_index(void) {
    (void)ray_test_mkdir_p(ray_test_tmp(CS_TMP "/ux"));
    ray_t* a = i64_col(3000, 7);
    ray_t* root = ray_index_new_root(RAY_IDX_NONE, RAY_I64, 3000);
    ray_index_payload(root)->markers = RAY_MARK_UNIQUE;
    ray_t* ua = ray_index_attach_persisted(&a, root);
    TEST_ASSERT_TRUE(ua && !RAY_IS_ERR(ua)); a = ua;
    TEST_ASSERT_EQ_I(ray_col_save_gen(a, ray_test_tmp(CS_TMP "/ux/a"), 2), RAY_OK);
    ray_release(a);
    ray_t* names = ray_vec_new(RAY_STR, 1); names = ray_str_vec_append(names, "a", 1);
    ray_col_save(names, ray_test_tmp(CS_TMP "/ux/.d")); ray_release(names);
    ray_t* t = ray_read_splayed(ray_test_tmp(CS_TMP "/ux"), NULL);
    ray_enc_counters_reset();
    cs_ix_thr_t th[8]; ray_thread_t id[8];
    for (int i = 0; i < 8; i++) { th[i] = (cs_ix_thr_t){ t, ray_sym_intern("a", 1), NULL, NULL };
        TEST_ASSERT_EQ_I(ray_thread_create(&id[i], cs_index_thread, &th[i]), RAY_OK); }
    for (int i = 0; i < 8; i++) ray_thread_join(id[i]);
    for (int i = 0; i < 8; i++) { TEST_ASSERT_NULL(th[i].err); TEST_ASSERT_EQ_PTR(th[i].ix, th[0].ix); }
    TEST_ASSERT_NOT_NULL(th[0].ix);
    TEST_ASSERT_TRUE(ray_index_payload(th[0].ix)->markers & RAY_MARK_UNIQUE);
    ray_enc_counters_t k; ray_enc_counters_get(&k);
    TEST_ASSERT_EQ_U(k.materialized, 1);
    ray_release(t);
    PASS();
}

/* A transient failure through the legacy getter: NULL with the message in
 * the slot, nothing leaked, the next call succeeds. */
static test_result_t test_legacy_transient_no_leak(void) {
    ray_t* t = mixed_table();
    ray_mem_stats_t m0, m1; ray_mem_stats(&m0);
    for (int i = 0; i < 4; i++) {
        ray_enccol_test_fail_alloc(1);
        TEST_ASSERT_NULL(ray_table_get_col(t, ray_sym_intern("a", 1)));
        ray_enccol_test_fail_alloc(0);
        TEST_ASSERT_NOT_NULL(ray_error_msg());
    }
    ray_mem_stats(&m1);
    TEST_ASSERT_EQ_U(m1.bytes_allocated, m0.bytes_allocated);
    ray_error_clear();
    TEST_ASSERT_NOT_NULL(ray_table_get_col(t, ray_sym_intern("a", 1)));
    TEST_ASSERT_NULL(ray_error_msg());
    ray_release(t);
    PASS();
}

/* Serializing a table that holds an encoded column sends its values. */
static test_result_t test_serde_encoded_table(void) {
    ray_t* t = mixed_table();
    ray_t* w = ray_ser(t);
    TEST_ASSERT_TRUE(w && !RAY_IS_ERR(w));
    ray_t* back = ray_de(w);
    TEST_ASSERT_TRUE(back && !RAY_IS_ERR(back));
    ray_t* a = ray_table_col(back, ray_sym_intern("a", 1));
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(a))[2999], 2999 * 3);
    ray_release(back); ray_release(w); ray_release(t);
    PASS();
}

static void rt_setup(void)    { ray_runtime_create(0, NULL); (void)ray_test_rm_rf(ray_test_tmp(CS_TMP)); (void)ray_test_mkdir_p(ray_test_tmp(CS_TMP)); }
static void rt_teardown(void) { ray_test_hooks_off(); (void)ray_test_rm_rf(ray_test_tmp(CS_TMP)); ray_runtime_destroy(__RUNTIME); }

/* A table `name` (columns k, v: I64 3000 rows, k = i, v = 10 i) saved as
 * generation 2, loaded and bound to the global `t`.  Returns the retained
 * loaded table. */
static ray_t* bind_gen2_table(const char* name) {
    char dir[1024], p[1024];
    TEST_PATHF(dir, "%s/%s", ray_test_tmp(CS_TMP), name);
    (void)ray_test_mkdir_p(dir);
    ray_t* k = i64_col(3000, 1); ray_t* v = i64_col(3000, 10);
    TEST_PATHF(p, "%s/k", dir); if (ray_col_save_gen(k, p, 2) != RAY_OK) return NULL;
    TEST_PATHF(p, "%s/v", dir); if (ray_col_save_gen(v, p, 2) != RAY_OK) return NULL;
    ray_release(k); ray_release(v);
    ray_t* names = ray_vec_new(RAY_STR, 2);
    names = ray_str_vec_append(names, "k", 1); names = ray_str_vec_append(names, "v", 1);
    TEST_PATHF(p, "%s/.d", dir);
    ray_err_t de = ray_col_save(names, p); ray_release(names);
    if (de != RAY_OK) return NULL;
    ray_t* t = ray_read_splayed(dir, NULL);
    if (!t || RAY_IS_ERR(t)) return NULL;
    ray_env_set(ray_sym_intern("t", 1), t);
    return t;
}

static int64_t cell(ray_t* tbl, const char* col, int64_t row) {
    ray_t* c = ray_table_col(tbl, ray_sym_intern(col, (int64_t)strlen(col)));
    return c && !RAY_IS_ERR(c) ? ((int64_t*)ray_data(c))[row] : INT64_MIN;
}

/* The exact source column and the earlier alias have different lengths.
 * Fail the first decode allocation without changing the saved column. */
static test_result_t test_keyless_exact_column_try(void) {
    ray_t* mixed = mixed_table();
    TEST_ASSERT_TRUE(mixed && !RAY_IS_ERR(mixed));
    ray_t* enc = ray_table_get_col_enc(mixed, ray_sym_intern("a", 1));
    TEST_ASSERT_NOT_NULL(enc);
    ray_t* t = ray_table_add_col(ray_table_new(1), ray_sym_intern("my.X", 4), enc);
    ray_release(mixed);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_NULL(ray_enccol_decoded_peek(enc));
    int64_t name = ray_sym_intern("exactSource", 11);
    TEST_ASSERT_EQ_I(ray_env_set(name, t), RAY_OK);
    const char* query = "(at (select {my: {X: [9]} c: (count (try my.X [1 2])) from: exactSource}) 'c)";
    const char* probes[] = {
        query,
        "(at (select {my: {X: [9]} c: (first (try my.X [1 2])) from: exactSource}) 'c)",
        "(at (select {my: {X: [9]} c: (last (try my.X [1 2])) from: exactSource}) 'c)"
    };
    const int64_t expected[] = {2, 1, 2};
    ray_t* r;
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        ray_enccol_test_fail_alloc(1);
        r = ray_eval_str(probes[i]);
        ray_enccol_test_fail_alloc(0);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "select returned an error: %s", ray_error_msg());
        TEST_ASSERT_TRUE(r->type == RAY_I64 && r->len == 1);
        TEST_ASSERT_EQ_I(((int64_t*)ray_data(r))[0], expected[i]);
        ray_release(r);
        TEST_ASSERT_NULL(ray_enccol_decoded_peek(enc));
    }

    /* A successful body leaves the fallback's encoded column unread. */
    ray_enccol_test_fail_alloc(1);
    r = ray_eval_str("(at (select {my: {X: [9]} c: (count (try [1 2 3 4] my.X)) from: exactSource}) 'c)");
    ray_enccol_test_fail_alloc(0);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 1);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(r))[0], 4);
    ray_release(r);
    TEST_ASSERT_NULL(ray_enccol_decoded_peek(enc));

    r = ray_eval_str(query);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 1);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(r))[0], 3000);
    ray_release(r);
    ray_env_set(name, NULL);
    ray_release(t);
    PASS();
}

/* The in-place insert, upsert, update and delete arms write a table's slots
 * as plain vectors: a table loaded with encoded columns must take the copying
 * arms.  Each verb gets its own freshly loaded table; the retained original
 * must keep its values. */
static test_result_t dml_case(const char* name, const char* src, int64_t nrows_after,
                              const char* col, int64_t row, int64_t want, bool keep) {
    ray_t* orig = bind_gen2_table(name);
    TEST_ASSERT_TRUE(orig != NULL);
    /* keep: a second reference forces the copying arms; without it the
     * binding is the only owner and the in-place gates are what protect the
     * encoded slots. */
    if (!keep) { ray_release(orig); orig = NULL; }
    TEST_ASSERT_TRUE(!orig || ray_table_get_col_enc(orig, ray_sym_intern("k", 1)) != NULL);
    ray_t* r = ray_eval_str(src);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    ray_t* now = ray_env_get(ray_sym_intern("t", 1));
    TEST_ASSERT_EQ_I(ray_table_nrows(now), nrows_after);
    TEST_ASSERT_EQ_I(cell(now, col, row), want);
    if (keep) {
        TEST_ASSERT_EQ_I(ray_table_nrows(orig), 3000);          /* the retained original is intact */
        for (int64_t i = 0; i < 3000; i += 499) {
            TEST_ASSERT_EQ_I(cell(orig, "k", i), i);
            TEST_ASSERT_EQ_I(cell(orig, "v", i), i * 10);
        }
        ray_release(orig);
    }
    PASS();
}
#define DML_TESTS(NAME, SRC, NROWS, COL, ROW, WANT) \
    static test_result_t test_dml_##NAME##_copy(void)    { return dml_case(#NAME "c", SRC, NROWS, COL, ROW, WANT, true); } \
    static test_result_t test_dml_##NAME##_inplace(void) { return dml_case(#NAME "i", SRC, NROWS, COL, ROW, WANT, false); }
DML_TESTS(upsert, "(upsert 't 'k (list 5 -1))", 3000, "v", 5, -1)
DML_TESTS(insert, "(insert 't (list 9999 7))", 3001, "k", 3000, 9999)
DML_TESTS(update, "(update {v: 1 from: 't where: (== k 7)})", 3000, "v", 7, 1)
DML_TESTS(delete, "(delete {from: 't where: (== k 7)})", 2999, "k", 7, 8)

static const char* ev_code(const char* src);

/* Value operations on a table whose slots are encoded copy the column: the
 * cached materialization and other tables sharing the encoded object keep
 * the old values (spec "Table core: Mutation"). */
static test_result_t test_value_ops_copy_encoded(void) {
    TEST_ASSERT_STR_EQ(ev_code("(set t (table ['k 'v] (list [1 2 3 4] [10 20 30 40])))"), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/vo\" t {compress: true})")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set a (.db.splayed.get \"" CS_TMP "/vo\"))")), "");
    TEST_ASSERT_STR_EQ(ev_code("(set b a)"), "");
    ray_enc_counters_reset();
    TEST_ASSERT_STR_EQ(ev_code("(set a (update {v: (* v 2) from: a}))"), "");
    ray_enc_counters_t k; ray_enc_counters_get(&k);
    TEST_ASSERT_EQ_U(k.materialized, 0);              /* (* v 2) range-reads v */
    ray_t* r = ray_eval_str("(sum (at b 'v))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->i64 == 100);
    ray_release(r);
    r = ray_eval_str("(sum (at a 'v))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->i64 == 200);
    ray_release(r);
    TEST_ASSERT_STR_EQ(ev_code("(set a (insert a (list 5 50)))"), "");
    TEST_ASSERT_STR_EQ(ev_code("(set a (delete {from: a where: (== k 1)}))"), "");
    r = ray_eval_str("(count a)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->i64 == 4);
    ray_release(r);
    r = ray_eval_str("(sum (at b 'v))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->i64 == 100);
    ray_release(r);
    PASS();
}

static int64_t ev_i64(const char* src) {
    ray_t* r = ray_eval_str(src);
    int64_t v = (r && !RAY_IS_ERR(r) && r->type == -RAY_I64) ? r->i64 : INT64_MIN;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return v;
}

/* Engine-built tables (a select's output) may carry the source's encoded
 * slots: update, insert, upsert and delete on such a result work, by name and
 * by value, and the generation-2 source keeps its values. */
static test_result_t test_dml_on_select_result(void) {
    ray_t* g = bind_gen2_table("sr");
    TEST_ASSERT_TRUE(g != NULL);
    ray_release(g);
    static const char* const steps[] = {
        "(set s (select {from: t}))",
        "(set s (update {v: (* v 2) from: s where: (< k 10)}))",
        "(set s (insert s (list 3000 1)))",
        "(set s (upsert s 'k (list 5 -1)))",
        "(set s (delete {from: s where: (== k 7)}))",
        "(set u (select {k: k v: v from: t}))",
        "(update {v: 0 from: 'u where: (== k 1)})",
        "(insert 'u (list 3000 1))",
        "(upsert 'u 'k (list 2 -2))",
        "(delete {from: 'u where: (== k 3)})",
    };
    for (size_t i = 0; i < sizeof steps / sizeof *steps; i++) {
        const char* code = ev_code(steps[i]);
        TEST_ASSERT_FMT(strcmp(code, "") == 0, "%s: %s", steps[i], code);
    }
    TEST_ASSERT_EQ_I(ev_i64("(count s)"), 3000);
    TEST_ASSERT_EQ_I(ev_i64("(at (at s 'v) 4)"), 80);
    TEST_ASSERT_EQ_I(ev_i64("(at (at s 'v) 5)"), -1);
    TEST_ASSERT_EQ_I(ev_i64("(at (at s 'k) 7)"), 8);
    TEST_ASSERT_EQ_I(ev_i64("(at (at s 'v) 2999)"), 1);
    TEST_ASSERT_EQ_I(ev_i64("(count u)"), 3000);
    TEST_ASSERT_EQ_I(ev_i64("(at (at u 'v) 1)"), 0);
    TEST_ASSERT_EQ_I(ev_i64("(at (at u 'v) 2)"), -2);
    TEST_ASSERT_EQ_I(ev_i64("(at (at u 'k) 3)"), 4);
    TEST_ASSERT_EQ_I(ev_i64("(sum (at t 'v))"), 10 * (2999LL * 3000 / 2));
    TEST_ASSERT_EQ_I(ev_i64("(count t)"), 3000);
    PASS();
}

/* The generation-2 column `a` beside the generation-0 column `b`, bound to
 * `t`. */
static ray_t* bind_mixed_table(void) {
    ray_t* t = mixed_table();
    if (t && !RAY_IS_ERR(t)) ray_env_set(ray_sym_intern("t", 1), t);
    return t;
}

/* An update that never reads the encoded column does not decode it: the
 * verbs read encoded columns lazily, so it passes `a` on encoded. */
static test_result_t test_update_passes_encoded(void) {
    ray_t* t = bind_mixed_table();
    TEST_ASSERT_TRUE(t != NULL && !RAY_IS_ERR(t));
    static const char* const lazy[] = { "(update {b: 1 from: t where: (== b 5)})", "(update {b: 1 from: t})" };
    for (size_t i = 0; i < 2; i++) {
        ray_enc_counters_reset();
        ray_t* ok = ray_eval_str(lazy[i]);
        ray_enc_counters_t c; ray_enc_counters_get(&c);
        TEST_ASSERT_FMT(c.materialized == 0, "%s: decoded a", lazy[i]);
        TEST_ASSERT_FMT(ok && !RAY_IS_ERR(ok) && ok->type == RAY_TABLE, "%s", lazy[i]);
        TEST_ASSERT_TRUE(ray_table_get_col_enc(ok, ray_sym_intern("a", 1)) != NULL);
        ray_release(ok);
    }
    ray_release(t);
    PASS();
}

/* A generation-0 table and the same table loaded from generation 2 serialize
 * to identical bytes. */
static test_result_t test_serde_byte_identity(void) {
    ray_t* ref = ray_table_new(2);
    ray_t* a = i64_col(3000, 3);
    ray_t* f = ray_vec_new(RAY_F64, 3000); f->len = 3000;
    for (int i = 0; i < 3000; i++) ((double*)ray_data(f))[i] = i * 0.5;
    ref = ray_table_add_col(ref, ray_sym_intern("a", 1), a);
    ref = ray_table_add_col(ref, ray_sym_intern("f", 1), f);
    ray_release(a); ray_release(f);
    TEST_ASSERT_EQ_I(ray_splay_save(ref, ray_test_tmp(CS_TMP "/g0"), NULL), RAY_OK);
    (void)ray_test_mkdir_p(ray_test_tmp(CS_TMP "/g2"));
    ray_t* names = ray_vec_new(RAY_STR, 2);
    for (int64_t c = 0; c < 2; c++) {
        char p[1024]; ray_t* nm = ray_sym_str(ray_table_col_name(ref, c));
        TEST_PATHF(p, "%s/g2/%.*s", ray_test_tmp(CS_TMP), (int)ray_str_len(nm), ray_str_ptr(nm));
        TEST_ASSERT_EQ_I(ray_col_save_gen(ray_table_get_col_idx(ref, c), p, 2), RAY_OK);
        names = ray_str_vec_append(names, ray_str_ptr(nm), ray_str_len(nm));
    }
    ray_col_save(names, ray_test_tmp(CS_TMP "/g2/.d")); ray_release(names);
    ray_t* t0 = ray_read_splayed(ray_test_tmp(CS_TMP "/g0"), NULL);
    ray_t* t2 = ray_read_splayed(ray_test_tmp(CS_TMP "/g2"), NULL);
    TEST_ASSERT_TRUE(t0 && !RAY_IS_ERR(t0) && t2 && !RAY_IS_ERR(t2));
    TEST_ASSERT_TRUE(ray_table_get_col_enc_idx(t2, 0) != NULL);
    int64_t n0 = ray_serde_size(t0), n2 = ray_serde_size(t2);
    TEST_ASSERT_TRUE(n0 > 0);
    TEST_ASSERT_EQ_I(n0, n2);
    ray_t* w0 = ray_ser(t0); ray_t* w2 = ray_ser(t2);
    TEST_ASSERT_TRUE(w0 && !RAY_IS_ERR(w0) && w2 && !RAY_IS_ERR(w2));
    TEST_ASSERT_EQ_I(w0->len, w2->len);
    TEST_ASSERT_TRUE(memcmp(ray_data(w0), ray_data(w2), (size_t)w0->len) == 0);
    ray_release(w0); ray_release(w2); ray_release(t0); ray_release(t2); ray_release(ref);
    PASS();
}

/* A success must not erase a pending message. */
static test_result_t test_getter_keeps_pending_message(void) {
    ray_t* t = ray_table_new(1);
    ray_t* a = i64_col(10, 1);
    t = ray_table_add_col(t, ray_sym_intern("a", 1), a);
    ray_release(a);
    ray_error_free(ray_error("domain", "x"));
    TEST_ASSERT_NOT_NULL(ray_table_get_col(t, ray_sym_intern("a", 1)));
    TEST_ASSERT_TRUE(ray_error_msg() && strcmp(ray_error_msg(), "x") == 0);
    TEST_ASSERT_NOT_NULL(ray_table_get_col_idx(t, 0));
    TEST_ASSERT_TRUE(ray_error_msg() && strcmp(ray_error_msg(), "x") == 0);
    TEST_ASSERT_NULL(ray_table_get_col(t, ray_sym_intern("zz", 2)));       /* absent: not a failure */
    TEST_ASSERT_TRUE(ray_error_msg() && strcmp(ray_error_msg(), "x") == 0);
    ray_release(t);
    PASS();
}

/* .mem.objsize counts the decoded cache of an encoded column. */
static test_result_t test_objsize_counts_cache(void) {
    ray_t* t = bind_gen2_table("os");
    TEST_ASSERT_TRUE(t != NULL);
    ray_t* before = ray_eval_str("(.mem.objsize t)");
    TEST_ASSERT_TRUE(before && !RAY_IS_ERR(before));
    int64_t b = before->i64; ray_release(before);
    TEST_ASSERT_TRUE(ray_table_col(t, ray_sym_intern("k", 1)) != NULL);
    ray_t* after = ray_eval_str("(.mem.objsize t)");
    TEST_ASSERT_TRUE(after && !RAY_IS_ERR(after));
    TEST_ASSERT_TRUE(after->i64 >= b + 3000 * 8);
    ray_release(after); ray_release(t);
    PASS();
}

/* A generation-0 parted column's null flag lives on its segments. */
static test_result_t test_has_nulls_parted(void) {
    ray_t* s0 = i64_col(5, 1); ray_t* s1 = i64_col(5, 1);
    s1->attrs |= RAY_ATTR_HAS_NULLS;
    ray_t* w = ray_alloc(2 * sizeof(ray_t*));
    w->type = RAY_PARTED_BASE + RAY_I64; w->len = 2; w->attrs = 0;
    memset(w->aux, 0, 16);
    ((ray_t**)ray_data(w))[0] = s0; ((ray_t**)ray_data(w))[1] = s1;
    ray_t* t = ray_table_new(1);
    t = ray_table_add_col(t, ray_sym_intern("p", 1), w);
    ray_release(w);
    TEST_ASSERT_TRUE(ray_table_col_has_nulls(t, ray_sym_intern("p", 1)));
    s1->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;
    TEST_ASSERT_FALSE(ray_table_col_has_nulls(t, ray_sym_intern("p", 1)));
    ray_release(t);
    PASS();
}

/* .db.parted.get loads partitions of either generation, mixed, and
 * decodes a generation-2 segment only on materialization. */
static void write_part(const char* day, int gen) {
    char dir[1024], p[1024];
    TEST_PATHF(dir, "%s/pdb/%s/tb", ray_test_tmp(CS_TMP), day);
    (void)ray_test_mkdir_p(dir);
    ray_t* a = i64_col(3000, 3);
    TEST_PATHF(p, "%s/a", dir); ray_col_save_gen(a, p, gen);
    ray_release(a);
    ray_t* names = ray_vec_new(RAY_STR, 1); names = ray_str_vec_append(names, "a", 1);
    TEST_PATHF(p, "%s/.d", dir); ray_col_save(names, p); ray_release(names);
}
static test_result_t test_parted_gen2_loads(void) {
    write_part("2024.01.01", 0); write_part("2024.01.02", 0);
    ray_t* ok = ray_read_parted(ray_test_tmp(CS_TMP "/pdb"), "tb");
    TEST_ASSERT_TRUE(ok && !RAY_IS_ERR(ok));
    TEST_ASSERT_EQ_I(ray_table_ncols(ok), 2);
    ray_release(ok);
    ray_t* a = NULL;
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 0) { write_part("2024.01.01", 2); write_part("2024.01.02", 0); }
        else           { write_part("2024.01.01", 0); write_part("2024.01.02", 2); }
        ray_t* t = ray_read_parted(ray_test_tmp(CS_TMP "/pdb"), "tb");
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        TEST_ASSERT_EQ_I(ray_table_ncols(t), 2);
        a = ray_table_col(t, ray_sym_intern("a", 1));
        TEST_ASSERT_TRUE(a && !RAY_IS_ERR(a));
        TEST_ASSERT_EQ_I(a->type, RAY_PARTED_BASE + RAY_I64);
        TEST_ASSERT_EQ_I(ray_parted_nrows(a), 6000);
        ray_t** sg = (ray_t**)ray_data(a);
        for (int i = 0; i < 2; i++) {
            TEST_ASSERT_TRUE(sg[i] && sg[i]->type == RAY_I64 && sg[i]->len == 3000);
            for (int64_t r = 0; r < 3000; r++)
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(sg[i]))[r], r * 3);
        }
        ray_release(t);
    }
    PASS();
}

static uint8_t file_gen(const char* path) {
    uint8_t h[32] = {0};
    FILE* f = fopen(path, "rb");
    if (!f) return 255;
    size_t n = fread(h, 1, 32, f); fclose(f);
    if (n != 32) return 255;
    int g = ray_col_gen_of(h);
    return g < 0 ? 254 : (uint8_t)g;
}

/* NULL with *n == 0 when the file is missing or cannot be read whole: callers
 * must check it, that is a failure and not an empty file.  An empty file is a
 * non-NULL buffer with *n == 0. */
static uint8_t* slurp(const char* path, size_t* n) {
    *n = 0;
    FILE* f = fopen(path, "rb"); if (!f) return NULL;
    long sz = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    uint8_t* b = sz >= 0 && fseek(f, 0, SEEK_SET) == 0 ? malloc((size_t)sz + 1) : NULL;
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
    fclose(f);
    if (b) *n = (size_t)sz;
    return b;
}

static ray_err_t save_ctx(ray_t* col, const char* path, uint8_t gen, struct ray_sym_domain_s* dom) {
    ray_col_write_t w; memset(&w, 0, sizeof w);
    ray_t* e = ray_col_src_bind(col, &w.src);
    if (e) { ray_error_free(e); return RAY_ERR_TYPE; }
    w.name = "c"; w.gen = gen; w.target_dom = dom; w.durable = false;
    ray_err_t r = ray_col_save_ctx(&w, path);
    ray_col_src_release(&w.src);
    return r;
}

static test_result_t test_matrix_flat(void) {
    ray_t* v = i64_col(140000, 7);
    /* plain -> 0 is today's writer, byte for byte */
    TEST_ASSERT_EQ_I(save_ctx(v, ray_test_tmp(CS_TMP "/p0"), 0, NULL), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_save_bulk(v, ray_test_tmp(CS_TMP "/ref0")), RAY_OK);
    size_t na, nb; uint8_t* a = slurp(ray_test_tmp(CS_TMP "/p0"), &na); uint8_t* b = slurp(ray_test_tmp(CS_TMP "/ref0"), &nb);
    TEST_ASSERT_TRUE(a && b && na == nb && memcmp(a, b, na) == 0); free(a); free(b);
    /* plain -> 2 */
    TEST_ASSERT_EQ_I(save_ctx(v, ray_test_tmp(CS_TMP "/p2"), 2, NULL), RAY_OK);
    TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/p2")), 2);
    /* encoded -> 2: range reads, no materialization, identical bytes */
    ray_t* enc = ray_col_mmap(ray_test_tmp(CS_TMP "/p2"));
    ray_enc_counters_reset();
    TEST_ASSERT_EQ_I(save_ctx(enc, ray_test_tmp(CS_TMP "/e2"), 2, NULL), RAY_OK);
    ray_enc_counters_t k; ray_enc_counters_get(&k);
    TEST_ASSERT_EQ_U(k.materialized, 0);
    a = slurp(ray_test_tmp(CS_TMP "/p2"), &na); b = slurp(ray_test_tmp(CS_TMP "/e2"), &nb);
    TEST_ASSERT_TRUE(a && b && na == nb && memcmp(a, b, na) == 0); free(a); free(b);
    /* encoded -> 0: materializes once, then today's writer */
    TEST_ASSERT_EQ_I(save_ctx(enc, ray_test_tmp(CS_TMP "/e0"), 0, NULL), RAY_OK);
    ray_enc_counters_get(&k);
    TEST_ASSERT_EQ_U(k.materialized, 1);
    TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/e0")), 0);
    a = slurp(ray_test_tmp(CS_TMP "/e0"), &na); b = slurp(ray_test_tmp(CS_TMP "/ref0"), &nb);
    TEST_ASSERT_TRUE(a && b && na == nb && memcmp(a, b, na) == 0); free(a); free(b);
    ray_release(enc); ray_release(v);
    PASS();
}

/* A SYM column over domain A (insertion order z, a, m) re-encoded into a
 * domain B with another order and a wider width class. */
static test_result_t test_matrix_sym_remap(void) {
    struct ray_sym_domain_s* A = ray_sym_domain_open_or_create(ray_test_tmp(CS_TMP "/A.sym"));
    struct ray_sym_domain_s* B = ray_sym_domain_open_or_create(ray_test_tmp(CS_TMP "/B.sym"));
    TEST_ASSERT_TRUE(A && B);
    ray_sym_domain_intern(A, "", 0); ray_sym_domain_intern(B, "", 0);
    static const char* w[3] = { "z", "a", "m" };
    for (int i = 0; i < 3; i++) ray_sym_domain_intern(A, w[i], 1);
    for (int i = 0; i < 300; i++) { char b[16]; int n = snprintf(b, sizeof b, "pad%d", i); ray_sym_domain_intern(B, b, (size_t)n); }
    for (int i = 2; i >= 0; i--) ray_sym_domain_intern(B, w[i], 1);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(A, false), RAY_OK);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(B, false), RAY_OK);
    ray_t* v = ray_sym_vec_new(RAY_SYM_W8, 5000); v->len = 5000;
    for (int64_t i = 0; i < 5000; i++) ray_write_sym(ray_data(v), i, (uint64_t)(i % 4), RAY_SYM, RAY_SYM_W8);
    v->sym_domain = A; ray_sym_domain_retain(A);
    v->attrs |= RAY_ATTR_HAS_NULLS;
    /* plain -> 2 over A, then encoded -> 2 into B, then encoded -> 0 into B */
    TEST_ASSERT_EQ_I(save_ctx(v, ray_test_tmp(CS_TMP "/sa"), 2, A), RAY_OK);
    ray_t* enc = ray_col_mmap_splayed_dom(ray_test_tmp(CS_TMP "/sa"), A);
    TEST_ASSERT_TRUE(enc && !RAY_IS_ERR(enc));
    TEST_ASSERT_EQ_I(save_ctx(enc, ray_test_tmp(CS_TMP "/sb2"), 2, B), RAY_OK);
    TEST_ASSERT_EQ_I(save_ctx(enc, ray_test_tmp(CS_TMP "/sb0"), 0, B), RAY_OK);
    const char* outs[2] = { ray_test_tmp(CS_TMP "/sb2"), ray_test_tmp(CS_TMP "/sb0") };
    for (int o = 0; o < 2; o++) {
        ray_t* r = ray_col_load_dom(outs[o], B);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "reload %s", outs[o]);
        TEST_ASSERT_EQ_I(r->attrs & RAY_SYM_W_MASK, RAY_SYM_W16);
        for (int64_t i = 0; i < 5000; i++) {
            ray_t* s0 = ray_sym_vec_cell(v, i); ray_t* s1 = ray_sym_vec_cell(r, i);
            TEST_ASSERT_TRUE(ray_str_len(s0) == ray_str_len(s1) &&
                             memcmp(ray_str_ptr(s0), ray_str_ptr(s1), ray_str_len(s0)) == 0);
        }
        TEST_ASSERT_TRUE(r->attrs & RAY_ATTR_HAS_NULLS);
        ray_release(r);
    }
    ray_release(enc); ray_release(v);
    ray_sym_domain_release(A); ray_sym_domain_release(B);
    PASS();
}

/* Equal long strings at distinct pool offsets with differing cached hashes
 * are one value (storage equality ignores pool_off and hash32): CONST, and
 * the round trip gives both rows the bytes. */
static test_result_t test_str_const_distinct_offsets(void) {
    static const char txt[] = "a twenty-one-byte str";      /* 21 bytes */
    ray_t* v = ray_vec_new(RAY_STR, 2); v->len = 2;
    ray_t* pool = ray_alloc(42); pool->type = RAY_U8; pool->len = 42;
    memcpy(ray_data(pool), txt, 21); memcpy((char*)ray_data(pool) + 21, txt, 21);
    v->str_pool = pool;
    ray_str_t* d = ray_data(v);
    for (int i = 0; i < 2; i++) {
        memset(&d[i], 0, sizeof d[i]);
        d[i].len = 21; memcpy(d[i].prefix, txt, 4);
        d[i].pool_off = (uint32_t)(21 * i); d[i].hash32 = i ? 9u : 5u;
    }
    TEST_ASSERT_EQ_I(ray_col_save_gen(v, ray_test_tmp(CS_TMP "/sc"), 2), RAY_OK);
    ray_t* c = ray_col_mmap(ray_test_tmp(CS_TMP "/sc"));
    TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c));
    ray_enc_desc_t d0; memcpy(&d0, ray_enccol_of(c)->base + 160, 48);
    TEST_ASSERT_EQ_I(d0.encoding, RAY_ENC_CONST);
    ray_t* m = ray_enccol_materialize(c);
    TEST_ASSERT_TRUE(m && !RAY_IS_ERR(m));
    for (int i = 0; i < 2; i++) {
        size_t n; const char* p = ray_str_vec_get(m, i, &n);
        TEST_ASSERT_TRUE(n == 21 && memcmp(p, txt, 21) == 0);
    }
    TEST_ASSERT_EQ_I(m->str_pool->len, 42);                 /* once per occurrence */
    ray_release(c); ray_release(v);
    PASS();
}

/* Failure injection: the range writer's buffers (at least one injection is
 * asserted to fire), the encoded source's own allocations and a mid-write I/O
 * failure leave no file, no
 * staging file and no leaked bytes. */
static test_result_t test_matrix_failure_inject(void) {
    ray_t* v = ray_vec_new(RAY_STR, 70000); v->len = 70000;
    ray_t* pool = ray_alloc(70000 * 24); pool->type = RAY_U8; pool->len = 70000 * 24;
    ray_str_t* d = ray_data(v);
    for (int64_t i = 0; i < 70000; i++) {
        memset(&d[i], 0, sizeof d[i]);
        d[i].len = 24; d[i].pool_off = (uint32_t)(24 * i);
        for (int k = 0; k < 24; k++) ((char*)ray_data(pool))[24 * i + k] = (char)('a' + (i * 7 + k * 13) % 26);
        memcpy(d[i].prefix, (char*)ray_data(pool) + 24 * i, 4);
    }
    v->str_pool = pool;
    TEST_ASSERT_EQ_I(ray_col_save_gen(v, ray_test_tmp(CS_TMP "/s"), 2), RAY_OK);
    ray_release(v);
    ray_t* enc = ray_col_mmap(ray_test_tmp(CS_TMP "/s"));
    TEST_ASSERT_TRUE(enc && !RAY_IS_ERR(enc));
    /* P6: the 26 distinct strings select STR_DICT, whose parsed
     * dictionary is a once-state the source keeps after its first read (a
     * cache, not a leak): validated before the baseline, so each injection
     * counts only what the save owns.  The decode-side bound below grows by
     * Task 4's gated allocations (the dictionary offsets) within its 16. */
    const ray_enc_sdict_t* sd = NULL;
    ray_t* sde = ray_enccol_strdict(ray_enccol_of(enc), &sd);
    TEST_ASSERT_NULL(sde);
    TEST_ASSERT_NOT_NULL(sd);
    /* likewise the per-vector check bits (vec_ok), taken at the first read */
    ray_enc_vview_t vv0; ray_t* vve = NULL;
    TEST_ASSERT_EQ_I(ray_enccol_vview(ray_enccol_of(enc), 0, &vv0, &vve), 1);
    ray_mem_stats_t m0, m1; ray_mem_stats(&m0);
    bool done = false;
    int injected = 0;
    for (int nth = 1; nth <= 8 && !done; nth++) {
        ray_col_test_fail_alloc(nth);
        ray_err_t r = save_ctx(enc, ray_test_tmp(CS_TMP "/d"), 2, NULL);
        ray_col_test_fail_alloc(0);
        if (r == RAY_OK) { done = true; break; }
        injected++;
        TEST_ASSERT_EQ_I(r, RAY_ERR_OOM);
        TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/d")), 255);
        TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/d.tmp")), 255);
        ray_mem_stats(&m1);
        TEST_ASSERT_FMT(m1.bytes_allocated == m0.bytes_allocated, "nth %d leaked", nth);
    }
    TEST_ASSERT_TRUE(done);
    TEST_ASSERT_TRUE(injected >= 1);                        /* the writer's buffers were really failed */
    {   /* encoded -> 2 keeps a STR column byte for byte */
        size_t na, nb; uint8_t* a = slurp(ray_test_tmp(CS_TMP "/s"), &na); uint8_t* b = slurp(ray_test_tmp(CS_TMP "/d"), &nb);
        TEST_ASSERT_TRUE(a && b && na == nb && memcmp(a, b, na) == 0); free(a); free(b);
    }
    (void)remove(ray_test_tmp(CS_TMP "/d"));
    /* decode-side allocation failures, encoded -> 2 and encoded -> 0 */
    for (int g = 0; g <= 2; g += 2) {
        int ok_at = 0;
        for (int nth = 1; nth <= 16; nth++) {
            ray_enccol_test_fail_alloc(nth);
            ray_err_t r = save_ctx(enc, ray_test_tmp(CS_TMP "/g"), (uint8_t)g, NULL);
            ray_enccol_test_fail_alloc(0);
            if (r == RAY_OK) { (void)remove(ray_test_tmp(CS_TMP "/g")); ok_at = nth; break; }
            TEST_ASSERT_EQ_I(r, RAY_ERR_OOM);
            TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/g")), 255);
            TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/g.tmp")), 255);
            ray_mem_stats(&m1);
            TEST_ASSERT_TRUE(m1.bytes_allocated == m0.bytes_allocated);
        }
        TEST_ASSERT_FMT(ok_at > 0, "encoded -> %d: no success within the bound", g);
        /* encoded -> 0 decodes, so its loop must really inject (7 points at
         * HEAD: materialize, chunk_pool, pool, dict_pool_off, chunk results,
         * DICT codes, DICT root); encoded -> 2 is a passenger copy that
         * decodes nothing (succeeds at nth 1, recorded in Task 4b) */
        if (g == 0) TEST_ASSERT_FMT(ok_at > 1, "encoded -> 0: no injection fired (ok at nth %d)", ok_at);
    }
    (void)remove(ray_test_tmp(CS_TMP "/g"));
    ray_mem_stats(&m0);                                     /* the successful encoded -> 0 cached its materialization */
    /* staging path unusable: the open fails, nothing appears */
    TEST_ASSERT_EQ_I(mkdir(ray_test_tmp(CS_TMP "/e.tmp"), 0700), 0);
    TEST_ASSERT_EQ_I(save_ctx(enc, ray_test_tmp(CS_TMP "/e"), 2, NULL), RAY_ERR_IO);
    TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/e")), 255);
    (void)rmdir(ray_test_tmp(CS_TMP "/e.tmp"));
    /* I/O failure while writing: file size limit */
    struct rlimit old, lim;
    if (getrlimit(RLIMIT_FSIZE, &old) == 0) {
        /* half the source file: the write fails part way (P6: STR_DICT
         * makes this file a few KiB, under the 64 KiB the RAW file had) */
        size_t sn = 0; uint8_t* sb = slurp(ray_test_tmp(CS_TMP "/s"), &sn); free(sb);
        TEST_ASSERT_TRUE(sn > 4096);
        lim = old; lim.rlim_cur = (rlim_t)(sn / 2);
        void (*oldsig)(int) = signal(SIGXFSZ, SIG_IGN);
        if (setrlimit(RLIMIT_FSIZE, &lim) == 0) {
            ray_err_t r = save_ctx(enc, ray_test_tmp(CS_TMP "/f"), 2, NULL);
            setrlimit(RLIMIT_FSIZE, &old);
            TEST_ASSERT_EQ_I(r, RAY_ERR_IO);
            TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/f")), 255);
            TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/f.tmp")), 255);
        }
        signal(SIGXFSZ, oldsig);
    }
    ray_mem_stats(&m1);
    TEST_ASSERT_TRUE(m1.bytes_allocated == m0.bytes_allocated);
    ray_release(enc);
    PASS();
}

static ray_t* sym_vec_over(struct ray_sym_domain_s* d, const int64_t* ids, int64_t n) {
    ray_t* v = ray_sym_vec_new(RAY_SYM_W8, n); v->len = n;
    for (int64_t i = 0; i < n; i++) ray_write_sym(ray_data(v), i, (uint64_t)ids[i], RAY_SYM, RAY_SYM_W8);
    v->sym_domain = d; ray_sym_domain_retain(d);
    return v;
}

static test_result_t test_write_sym_domains(void) {
    struct ray_sym_domain_s* A = ray_sym_domain_open_or_create(ray_test_tmp(CS_TMP "/A.sym"));
    struct ray_sym_domain_s* C = ray_sym_domain_open_or_create(ray_test_tmp(CS_TMP "/C.sym"));
    TEST_ASSERT_TRUE(A && C);
    static const char* w[4] = { "", "q", "r", "s" };
    for (int i = 0; i < 4; i++) ray_sym_domain_intern(A, w[i], strlen(w[i]));
    for (int i = 0; i < 3; i++) ray_sym_domain_intern(C, w[i], strlen(w[i]));   /* no "s" */
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(A, false), RAY_OK);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(C, false), RAY_OK);

    /* an id past the target's count is corrupt in both generations, nothing left behind */
    int64_t bad[3] = { 1, 2, 9 };
    ray_t* vb = sym_vec_over(A, bad, 3);
    for (int g = 0; g <= 2; g += 2) {
        TEST_ASSERT_EQ_I(save_ctx(vb, ray_test_tmp(CS_TMP "/bad"), (uint8_t)g, A), RAY_ERR_CORRUPT);
        TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/bad")), 255);
        TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/bad.tmp")), 255);
    }
    ray_release(vb);

    /* absent from the target domain: corrupt, encoded -> 0 leaves no staging file */
    int64_t ok[6] = { 1, 1, 2, 3, 3, 3 };                   /* sorted */
    ray_t* v = sym_vec_over(A, ok, 6);
    v->attrs |= RAY_ATTR_SORTED;
    TEST_ASSERT_EQ_I(save_ctx(v, ray_test_tmp(CS_TMP "/pa"), 2, A), RAY_OK);
    ray_t* enc = ray_col_mmap_splayed_dom(ray_test_tmp(CS_TMP "/pa"), A);
    TEST_ASSERT_TRUE(enc && !RAY_IS_ERR(enc));
    for (int g = 0; g <= 2; g += 2) {
        TEST_ASSERT_EQ_I(save_ctx(enc, ray_test_tmp(CS_TMP "/miss"), (uint8_t)g, C), RAY_ERR_CORRUPT);
        TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/miss")), 255);
        TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/miss.tmp")), 255);
    }
    /* same domain: byte identical to plain -> 2, SORTED kept, rc = count */
    TEST_ASSERT_EQ_I(save_ctx(enc, ray_test_tmp(CS_TMP "/same"), 2, A), RAY_OK);
    size_t na, nb; uint8_t* a = slurp(ray_test_tmp(CS_TMP "/pa"), &na); uint8_t* b = slurp(ray_test_tmp(CS_TMP "/same"), &nb);
    TEST_ASSERT_TRUE(a && b && na == nb && memcmp(a, b, na) == 0);
    uint32_t rc; memcpy(&rc, b + 20, 4);
    TEST_ASSERT_EQ_I(rc, 4); free(a); free(b);
    ray_t* r = ray_col_load_dom(ray_test_tmp(CS_TMP "/same"), A);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && (r->attrs & RAY_ATTR_SORTED));
    ray_release(r);
    /* another domain that has every symbol: SORTED dropped */
    struct ray_sym_domain_s* D = ray_sym_domain_open_or_create(ray_test_tmp(CS_TMP "/D.sym"));
    for (int i = 3; i >= 0; i--) ray_sym_domain_intern(D, w[i], strlen(w[i]));
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(D, false), RAY_OK);
    TEST_ASSERT_EQ_I(save_ctx(enc, ray_test_tmp(CS_TMP "/other"), 2, D), RAY_OK);
    r = ray_col_load_dom(ray_test_tmp(CS_TMP "/other"), D);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && !(r->attrs & RAY_ATTR_SORTED));
    ray_release(r);
    /* bare file from a FILE-domain source: process-local ids through the LUT */
    for (int g = 0; g <= 2; g += 2) {
        const char* o = g ? ray_test_tmp(CS_TMP "/bare2") : ray_test_tmp(CS_TMP "/bare0");
        TEST_ASSERT_EQ_I(save_ctx(enc, o, (uint8_t)g, NULL), RAY_OK);
        r = ray_col_load(o);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        for (int64_t i = 0; i < 6; i++) {
            ray_t* s0 = ray_sym_vec_cell(v, i); ray_t* s1 = ray_sym_vec_cell(r, i);
            TEST_ASSERT_TRUE(ray_str_len(s0) == ray_str_len(s1) &&
                             memcmp(ray_str_ptr(s0), ray_str_ptr(s1), ray_str_len(s0)) == 0);
        }
        ray_release(r);
    }
    /* P4: DROP is a decision of generation 2 (no index recorded); generation
     * 0 writes its index as today and takes KEEP only */
    ray_col_write_t cw; memset(&cw, 0, sizeof cw);
    TEST_ASSERT_TRUE(ray_col_src_bind(v, &cw.src) == NULL);
    cw.gen = 2; cw.target_dom = A; cw.index_decision = RAY_COL_IDX_DROP;
    ray_err_t de = ray_col_save_ctx(&cw, ray_test_tmp(CS_TMP "/idx"));
    cw.gen = 0;
    ray_err_t de0 = ray_col_save_ctx(&cw, ray_test_tmp(CS_TMP "/idx0"));
    ray_col_src_release(&cw.src);
    TEST_ASSERT_EQ_I(de, RAY_OK);
    TEST_ASSERT_EQ_I(de0, RAY_ERR_NYI);
    TEST_ASSERT_EQ_U(file_gen(ray_test_tmp(CS_TMP "/idx")), 2);
    ray_release(enc); ray_release(v);
    ray_sym_domain_release(A); ray_sym_domain_release(C); ray_sym_domain_release(D);
    PASS();
}

/* A parted source is refused up front in both generations, undecoded. */
static test_result_t test_write_parted_refused(void) {
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 0) { write_part("2024.01.01", 2); write_part("2024.01.02", 2); }
        else           { write_part("2024.01.01", 2); write_part("2024.01.02", 0); }
        ray_t* t = ray_read_parted(ray_test_tmp(CS_TMP "/pdb"), "tb");
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        ray_t* a = ray_table_col(t, ray_sym_intern("a", 1));
        TEST_ASSERT_TRUE(a && !RAY_IS_ERR(a));
        ray_enc_counters_reset();
        for (int g = 0; g <= 2; g += 2) {
            TEST_ASSERT_EQ_I(save_ctx(a, ray_test_tmp(CS_TMP "/pq"), (uint8_t)g, NULL), RAY_ERR_NYI);
            TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/pq")), 255);
            TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/pq.tmp")), 255);
        }
        ray_enc_counters_t k; ray_enc_counters_get(&k);
        TEST_ASSERT_EQ_U(k.materialized, 0);
        ray_release(t);
    }
    PASS();
}


/* ---- Task 15: generation resolution in splayed saves ---- */

static uint8_t col_gen_in(const char* dir, const char* name) {
    char cur[1024], p[1200];
    if (ray_splay_resolve_dir(dir, cur, sizeof cur) != RAY_OK) return 253;
    if (snprintf(p, sizeof p, "%s/%s", cur, name) >= (int)sizeof p) return 253;
    return file_gen(p);
}

static ray_t* plain_tbl(int64_t n) {
    ray_t* t = ray_table_new(2);
    ray_t* a = i64_col(n, 3); ray_t* b = i64_col(n, 5);
    t = ray_table_add_col(t, ray_sym_intern("a", 1), a);
    t = ray_table_add_col(t, ray_sym_intern("b", 1), b);
    ray_release(a); ray_release(b);
    return t;
}

static test_result_t test_inherit_destination(void) {
    const char* d = ray_test_tmp(CS_TMP "/inh");
    ray_t* t = plain_tbl(3000);
    TEST_ASSERT_EQ_I(ray_splay_save_mode(t, d, NULL, RAY_COMPRESS_ON), RAY_OK);
    TEST_ASSERT_EQ_I(col_gen_in(d, "a"), 2);
    TEST_ASSERT_EQ_I(col_gen_in(d, "b"), 2);
    /* a fresh plain table, no option: the destination keeps generation 2 */
    TEST_ASSERT_EQ_I(ray_splay_save(t, d, NULL), RAY_OK);
    TEST_ASSERT_EQ_I(col_gen_in(d, "a"), 2);
    /* the loaded (encoded) table into a new directory: the source rule */
    ray_t* l = ray_read_splayed(d, NULL);
    TEST_ASSERT_EQ_I(ray_splay_save(l, ray_test_tmp(CS_TMP "/inh2"), NULL), RAY_OK);
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/inh2"), "b"), 2);
    ray_release(l);
    /* explicit false writes generation 0 */
    TEST_ASSERT_EQ_I(ray_splay_save_mode(t, d, NULL, RAY_COMPRESS_OFF), RAY_OK);
    TEST_ASSERT_EQ_I(col_gen_in(d, "a"), 0);
    TEST_ASSERT_EQ_I(col_gen_in(d, "b"), 0);
    /* absent over a generation-0 destination stays 0 */
    TEST_ASSERT_EQ_I(ray_splay_save(t, d, NULL), RAY_OK);
    TEST_ASSERT_EQ_I(col_gen_in(d, "a"), 0);
    ray_release(t);
    PASS();
}

static test_result_t test_update_then_save(void) {
    const char* d = ray_test_tmp(CS_TMP "/upd");
    ray_t* t = plain_tbl(3000);
    TEST_ASSERT_EQ_I(ray_splay_save_mode(t, d, NULL, RAY_COMPRESS_ON), RAY_OK);
    ray_release(t);
    ray_t* l = ray_read_splayed(d, NULL);
    ray_t* mut = i64_col(3000, 11);                     /* a value update's plain result */
    ray_table_set_col_idx(l, 0, mut);
    ray_release(mut);
    TEST_ASSERT_EQ_I(ray_splay_save(l, d, NULL), RAY_OK);         /* same directory */
    TEST_ASSERT_EQ_I(col_gen_in(d, "a"), 2);
    TEST_ASSERT_EQ_I(col_gen_in(d, "b"), 2);
    TEST_ASSERT_EQ_I(ray_splay_save(l, ray_test_tmp(CS_TMP "/upd2"), NULL), RAY_OK);  /* new directory */
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/upd2"), "a"), 0);
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/upd2"), "b"), 2);
    /* the mixed directory keeps each column's generation on a plain resave */
    ray_release(l);
    l = plain_tbl(3000);
    TEST_ASSERT_EQ_I(ray_splay_save(l, ray_test_tmp(CS_TMP "/upd2"), NULL), RAY_OK);
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/upd2"), "a"), 0);
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/upd2"), "b"), 2);
    ray_release(l);
    PASS();
}

static test_result_t test_forced_generation0(void) {
    const char* d = ray_test_tmp(CS_TMP "/forced");
    ray_t* t = ray_table_new(3);
    ray_t* lnk = i64_col(100, 1);
    lnk->attrs |= RAY_ATTR_HAS_LINK; lnk->link_target = ray_sym_intern("other", 5);
    ray_t* hx = i64_col(100, 2);
    ray_t* hi = ray_index_attach_hash(&hx);
    TEST_ASSERT_TRUE(hi && !RAY_IS_ERR(hi)); hx = hi;
    ray_t* lst = ray_list_new(100);
    for (int i = 0; i < 100; i++) { ray_t* x = ray_i64(i); lst = ray_list_append(lst, x); ray_release(x); }
    t = ray_table_add_col(t, ray_sym_intern("l", 1), lnk);
    t = ray_table_add_col(t, ray_sym_intern("h", 1), hx);
    t = ray_table_add_col(t, ray_sym_intern("x", 1), lst);
    ray_release(lnk); ray_release(hx); ray_release(lst);
    TEST_ASSERT_EQ_I(ray_splay_save_mode(t, d, NULL, RAY_COMPRESS_ON), RAY_OK);
    TEST_ASSERT_EQ_I(col_gen_in(d, "l"), 0);
    TEST_ASSERT_EQ_I(col_gen_in(d, "h"), 2);           /* P4: an indexed column is generation 2 */
    char cur[1024], p[1200];
    ray_splay_resolve_dir(d, cur, sizeof cur);
    snprintf(p, sizeof p, "%s/l.link", cur);
    TEST_ASSERT_EQ_I(access(p, F_OK), 0);               /* the .link sidecar was written */
    ray_release(t);
    PASS();
}

/* The four-way matrix over partitions, with ZONE / UNIQUE / linked inputs:
 * plain -> 2, encoded -> 2 (index kind and flag carried), encoded -> 0
 * (materialized, the synthesized index persisted the generation-0 way), and
 * linked columns stay generation 0 with their sidecar. */
static test_result_t test_matrix_parted_indexed(void) {
    for (int p = 0; p < 2; p++) {
        char dir[1024]; TEST_PATHF(dir, "%s/mp/2024.01.0%d/t", ray_test_tmp(CS_TMP), p + 1);
        ray_t* z = i64_col(3000, 3 + p);
        ray_t* zi = ray_index_attach_zone(&z); TEST_ASSERT_TRUE(zi && !RAY_IS_ERR(zi)); z = zi;
        ray_t* u = i64_col(3000, 1);
        ray_t* root = ray_index_new_root(RAY_IDX_NONE, RAY_I64, 3000);
        ray_index_payload(root)->markers = RAY_MARK_UNIQUE;
        ray_t* ui = ray_index_attach_persisted(&u, root); TEST_ASSERT_TRUE(ui && !RAY_IS_ERR(ui)); u = ui;
        ray_t* l = i64_col(3000, 1);
        l->attrs |= RAY_ATTR_HAS_LINK; l->link_target = ray_sym_intern("other", 5);
        ray_t* t = ray_table_new(3);
        t = ray_table_add_col(t, ray_sym_intern("z", 1), z);
        t = ray_table_add_col(t, ray_sym_intern("u", 1), u);
        t = ray_table_add_col(t, ray_sym_intern("l", 1), l);
        ray_release(z); ray_release(u); ray_release(l);
        TEST_ASSERT_EQ_I(ray_splay_save_mode(t, dir, NULL, RAY_COMPRESS_ON), RAY_OK);
        ray_release(t);
        TEST_ASSERT_EQ_I(col_gen_in(dir, "z"), 2);
        TEST_ASSERT_EQ_I(col_gen_in(dir, "u"), 2);
        TEST_ASSERT_EQ_I(col_gen_in(dir, "l"), 0);
    }
    for (int p = 0; p < 2; p++) {
        char src[1024], d2[1024], d0[1024], cur[1024], lp[1200];
        TEST_PATHF(src, "%s/mp/2024.01.0%d/t", ray_test_tmp(CS_TMP), p + 1);
        TEST_PATHF(d2, "%s/mp2/2024.01.0%d/t", ray_test_tmp(CS_TMP), p + 1);
        TEST_PATHF(d0, "%s/mp0/2024.01.0%d/t", ray_test_tmp(CS_TMP), p + 1);
        ray_t* t = ray_read_splayed(src, NULL);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        ray_enc_counters_reset();
        TEST_ASSERT_EQ_I(ray_splay_save(t, d2, NULL), RAY_OK);                 /* encoded -> 2 */
        ray_enc_counters_t k; ray_enc_counters_get(&k);
        TEST_ASSERT_EQ_U(k.materialized, 0);
        TEST_ASSERT_EQ_I(ray_splay_save_mode(t, d0, NULL, RAY_COMPRESS_OFF), RAY_OK);  /* encoded -> 0 */
        ray_release(t);
        TEST_ASSERT_EQ_I(col_gen_in(d2, "z"), 2);
        TEST_ASSERT_EQ_I(col_gen_in(d0, "z"), 0);
        ray_splay_resolve_dir(d2, cur, sizeof cur);
        snprintf(lp, sizeof lp, "%s/l.link", cur);
        TEST_ASSERT_EQ_I(access(lp, F_OK), 0);
        ray_t* t2 = ray_read_splayed(d2, NULL);
        ray_col_meta_t m;
        TEST_ASSERT_TRUE(ray_table_col_meta(t2, ray_sym_intern("z", 1), &m) && m.index_kind == RAY_IDX_ZONE);
        TEST_ASSERT_TRUE(ray_table_col_meta(t2, ray_sym_intern("u", 1), &m) && m.unique);
        ray_release(t2);
        ray_t* t0 = ray_read_splayed(d0, NULL);
        ray_t* z0 = ray_table_col(t0, ray_sym_intern("z", 1));
        TEST_ASSERT_EQ_I(ray_index_kind(z0), RAY_IDX_ZONE);
        ray_t* u0 = ray_table_col(t0, ray_sym_intern("u", 1));
        TEST_ASSERT_TRUE(ray_index_has(u0) && (ray_index_payload(u0->index)->markers & RAY_MARK_UNIQUE));
        ray_release(t0);
    }
    ray_t* pt = ray_read_parted(ray_test_tmp(CS_TMP "/mp2"), "t");
    TEST_ASSERT_TRUE(pt && !RAY_IS_ERR(pt));
    TEST_ASSERT_EQ_I(ray_table_nrows(pt), 6000);
    ray_release(pt);
    PASS();
}

static test_result_t test_chunk_zone_recorded(void) {
    const char* d = ray_test_tmp(CS_TMP "/cz");
    ray_t* t = plain_tbl(70000);
    TEST_ASSERT_EQ_I(ray_splay_save_mode(t, d, NULL, RAY_COMPRESS_ON), RAY_OK);
    ray_release(t);
    ray_t* l = ray_read_splayed(d, NULL);
    ray_col_meta_t m;
    TEST_ASSERT_TRUE(ray_table_col_meta(l, ray_sym_intern("a", 1), &m));
    TEST_ASSERT_EQ_I(m.index_kind, RAY_IDX_CHUNK_ZONE);
    ray_t* a = ray_table_col(l, ray_sym_intern("a", 1));
    TEST_ASSERT_EQ_I(ray_index_kind(a), RAY_IDX_CHUNK_ZONE);
    ray_release(l);
    PASS();
}

static test_result_t test_staged_and_sym(void) {
    ray_t* t = ray_table_new(1);
    ray_t* s = ray_sym_vec_new(RAY_SYM_W64, 2000); s->len = 2000;
    int64_t ids[3] = { ray_sym_intern("x", 1), ray_sym_intern("y", 1), ray_sym_intern("z", 1) };
    for (int i = 0; i < 2000; i++) ((int64_t*)ray_data(s))[i] = ids[i % 3];
    t = ray_table_add_col(t, ray_sym_intern("s", 1), s);
    ray_release(s);
    TEST_ASSERT_EQ_I(ray_splay_save_mode(t, ray_test_tmp(CS_TMP "/sy"), ray_test_tmp(CS_TMP "/sy.sym"), RAY_COMPRESS_ON), RAY_OK);
    ray_release(t);
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/sy"), "s"), 2);
    ray_t* l = ray_read_splayed(ray_test_tmp(CS_TMP "/sy"), ray_test_tmp(CS_TMP "/sy.sym"));
    TEST_ASSERT_TRUE(l && !RAY_IS_ERR(l));
    /* private staging path, absent mode, encoded source: generation 2, into
     * another symfile.  Like the CSV/Parquet staging callers, the test holds
     * the target domain alive across the save and flushes it afterwards. */
    struct ray_sym_domain_s* d2 = ray_sym_domain_open_or_create(ray_test_tmp(CS_TMP "/sy2.sym"));
    TEST_ASSERT_NOT_NULL(d2);
    ray_enc_counters_reset();
    TEST_ASSERT_EQ_I(ray_splay_save_staged_bulk_mode(l, ray_test_tmp(CS_TMP "/sy2"), ray_test_tmp(CS_TMP "/sy2.sym"), RAY_COMPRESS_ABSENT), RAY_OK);
    ray_enc_counters_t k; ray_enc_counters_get(&k);
    TEST_ASSERT_EQ_U(k.materialized, 0);              /* merge and write by range */
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(d2, false), RAY_OK);
    ray_sym_domain_release(d2);
    TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/sy2/s")), 2);
    ray_t* l2 = ray_read_splayed(ray_test_tmp(CS_TMP "/sy2"), ray_test_tmp(CS_TMP "/sy2.sym"));
    TEST_ASSERT_TRUE(l2 && !RAY_IS_ERR(l2));
    ray_t* c1 = ray_table_col(l, ray_sym_intern("s", 1));
    ray_t* c2 = ray_table_col(l2, ray_sym_intern("s", 1));
    for (int64_t i = 0; i < 2000; i++) {
        ray_t* x = ray_sym_vec_cell(c1, i); ray_t* y = ray_sym_vec_cell(c2, i);
        TEST_ASSERT_TRUE(ray_str_len(x) == ray_str_len(y) && memcmp(ray_str_ptr(x), ray_str_ptr(y), ray_str_len(x)) == 0);
    }
    ray_release(l2); ray_release(l);
    PASS();
}

/* Preflight admits a single encoded column but keeps refusing parted kinds
 * (a parted RAY_ENCCOL and a plain parted wrapper) and the partition key
 * column: they have no single-file form.  A splayed save of a table
 * carrying one streams it a segment at a time (#1182): the column comes to
 * every partition's rows, in the generation the mode asks for, and nothing
 * is decoded whole. */
static test_result_t test_save_streams_parted_kinds(void) {
    for (int pass = 0; pass < 2; pass++) {
        write_part("2024.01.01", pass ? 0 : 2); write_part("2024.01.02", pass ? 0 : 2);
        ray_t* pt = ray_read_parted(ray_test_tmp(CS_TMP "/pdb"), "tb");
        TEST_ASSERT_TRUE(pt && !RAY_IS_ERR(pt));
        TEST_ASSERT_EQ_I(ray_table_ncols(pt), 2);
        ray_t* key = ray_table_get_col_enc_idx(pt, 0) ? NULL : ray_table_col_idx(pt, 0);
        TEST_ASSERT_TRUE(key && key->type == RAY_MAPCOMMON);
        ray_t* enc = ray_table_get_col_enc_idx(pt, 1);
        ray_t* slot = enc ? enc : ray_table_col_idx(pt, 1);
        if (pass == 0) TEST_ASSERT_TRUE(enc && ray_enccol_is_parted(enc));
        else           TEST_ASSERT_TRUE(!enc && RAY_IS_PARTED(slot->type));
        ray_enc_counters_reset();
        TEST_ASSERT_EQ_I(ray_col_save_preflight(slot), RAY_ERR_NYI);
        TEST_ASSERT_EQ_I(ray_col_save_preflight(key), RAY_ERR_NYI);
        for (int which = 0; which < 3; which++) {
            ray_t* t;
            if (which == 2) { t = pt; ray_retain(t); }
            else {
                t = ray_table_new(1);
                t = ray_table_add_col(t, ray_sym_intern("c", 1), which ? key : slot);
                TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
            }
            for (int m = 0; m < 3; m++) {
                (void)ray_test_rm_rf(ray_test_tmp(CS_TMP "/pref"));
                TEST_ASSERT_EQ_I(ray_splay_save_mode(t, ray_test_tmp(CS_TMP "/pref"), NULL, (ray_compress_t)m), RAY_OK);
                ray_t* back = ray_read_splayed(ray_test_tmp(CS_TMP "/pref"), NULL);
                TEST_ASSERT_TRUE(back && !RAY_IS_ERR(back));
                TEST_ASSERT_EQ_I(ray_table_nrows(back), 6000);
                ray_release(back);
                /* the source decides an absent mode: an encoded parted column stays 2 */
                uint8_t want = m == RAY_COMPRESS_ON ? 2 : m == RAY_COMPRESS_OFF ? 0
                             : (pass == 0 && which != 1) ? 2 : 0;
                const char* name = which == 2 ? "a" : "c";
                TEST_ASSERT_FMT(col_gen_in(ray_test_tmp(CS_TMP "/pref"), name) == want,
                                "pass %d, table %d, mode %d: generation %u, want %u", pass, which, m,
                                col_gen_in(ray_test_tmp(CS_TMP "/pref"), name), want);
            }
            ray_release(t);
        }
        ray_enc_counters_t k; ray_enc_counters_get(&k);
        TEST_ASSERT_EQ_U(k.materialized, 0);
        ray_release(pt);
    }
    /* a single encoded column passes preflight */
    ray_t* v = i64_col(3000, 3);
    TEST_ASSERT_EQ_I(ray_col_save_gen(v, ray_test_tmp(CS_TMP "/one"), 2), RAY_OK);
    ray_release(v);
    ray_t* e = ray_col_mmap(ray_test_tmp(CS_TMP "/one"));
    TEST_ASSERT_TRUE(e && !RAY_IS_ERR(e) && e->type == RAY_ENCCOL);
    TEST_ASSERT_EQ_I(ray_col_save_preflight(e), RAY_OK);
    ray_release(e);
    PASS();
}

/* The resolver on its own: explicit modes, the source rule, the destination
 * rule, the forced kinds, and the equivalence-run hook. */
static test_result_t test_resolver_rules(void) {
    ray_t* v = i64_col(100, 1);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen(RAY_COMPRESS_ON, v, NULL, "a", 1), 2);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen(RAY_COMPRESS_OFF, v, NULL, "a", 1), 0);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen(RAY_COMPRESS_ABSENT, v, NULL, "a", 1), 0);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen(RAY_COMPRESS_ABSENT, v, "", "a", 1), 0);
    (void)ray_test_mkdir_p(ray_test_tmp(CS_TMP "/rd"));
    TEST_ASSERT_EQ_I(ray_col_save_gen(v, ray_test_tmp(CS_TMP "/rd/a"), 2), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_save_gen(v, ray_test_tmp(CS_TMP "/rd/b"), 0), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_file_gen(ray_test_tmp(CS_TMP "/rd/a")), 2);
    TEST_ASSERT_EQ_I(ray_col_file_gen(ray_test_tmp(CS_TMP "/rd/b")), 0);
    TEST_ASSERT_EQ_I(ray_col_file_gen(ray_test_tmp(CS_TMP "/rd/missing")), 0);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen(RAY_COMPRESS_ABSENT, v, ray_test_tmp(CS_TMP "/rd"), "a", 1), 2);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen(RAY_COMPRESS_ABSENT, v, ray_test_tmp(CS_TMP "/rd"), "b", 1), 0);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen(RAY_COMPRESS_OFF, v, ray_test_tmp(CS_TMP "/rd"), "a", 1), 0);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen_type(RAY_COMPRESS_ABSENT, RAY_I64, ray_test_tmp(CS_TMP "/rd"), "a", 1), 2);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen_type(RAY_COMPRESS_ABSENT, RAY_I64, ray_test_tmp(CS_TMP "/rd"), "b", 1), 0);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen_type(RAY_COMPRESS_ON, RAY_LIST, NULL, "a", 1), 0);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen_type(RAY_COMPRESS_ON, RAY_I64, NULL, "a", 1), 2);
    ray_t* e = ray_col_mmap(ray_test_tmp(CS_TMP "/rd/a"));
    TEST_ASSERT_EQ_I(ray_col_resolve_gen(RAY_COMPRESS_ABSENT, e, NULL, "x", 1), 2);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen(RAY_COMPRESS_OFF, e, NULL, "x", 1), 0);
    ray_release(e);
    ray_t* lnk = i64_col(10, 1);
    lnk->attrs |= RAY_ATTR_HAS_LINK; lnk->link_target = ray_sym_intern("other", 5);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen(RAY_COMPRESS_ON, lnk, ray_test_tmp(CS_TMP "/rd"), "a", 1), 0);
    ray_release(lnk);
    ray_store_test_force_compress(true);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen(RAY_COMPRESS_ABSENT, v, NULL, "a", 1), 2);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen(RAY_COMPRESS_OFF, v, NULL, "a", 1), 0);
    ray_store_test_force_compress(false);
    TEST_ASSERT_EQ_I(ray_col_resolve_gen(RAY_COMPRESS_ABSENT, v, NULL, "a", 1), 0);
    ray_release(v);
    PASS();
}


static ray_t* sym_tbl(const char* pfx, int nd, int64_t n) {
    ray_t* s = ray_sym_vec_new(RAY_SYM_W64, n); s->len = n;
    for (int64_t i = 0; i < n; i++) {
        char b[32]; int k = snprintf(b, sizeof b, "%s%d", pfx, (int)(i % nd));
        ((int64_t*)ray_data(s))[i] = ray_sym_intern(b, (size_t)k);
    }
    ray_t* t = ray_table_new(1);
    t = ray_table_add_col(t, ray_sym_intern("s", 1), s);
    ray_release(s);
    return t;
}

static bool sym_cells_eq(ray_t* x, ray_t* y, int64_t n) {
    if (!x || !y || RAY_IS_ERR(x) || RAY_IS_ERR(y) || x->len != n || y->len != n) return false;
    for (int64_t i = 0; i < n; i++) {
        ray_t* a = ray_sym_vec_cell(x, i); ray_t* b = ray_sym_vec_cell(y, i);
        if (!a || !b || ray_str_len(a) != ray_str_len(b) ||
            memcmp(ray_str_ptr(a), ray_str_ptr(b), ray_str_len(a)) != 0) return false;
    }
    return true;
}

/* Sources of different SYM id widths (an 8-bit and a 16-bit generation-2
 * column over two symfiles, and a plain 64-bit runtime column) through one
 * vocabulary merge into a third symfile: decode-free, ids correct. */
static test_result_t test_merge_mixed_widths(void) {
    const int64_t n = 3000;
    ray_t* t1 = sym_tbl("p", 2, n);
    ray_t* t2 = sym_tbl("k", 300, n);
    TEST_ASSERT_EQ_I(ray_splay_save_mode(t1, ray_test_tmp(CS_TMP "/m1"), ray_test_tmp(CS_TMP "/m1.sym"), RAY_COMPRESS_ON), RAY_OK);
    TEST_ASSERT_EQ_I(ray_splay_save_mode(t2, ray_test_tmp(CS_TMP "/m2"), ray_test_tmp(CS_TMP "/m2.sym"), RAY_COMPRESS_ON), RAY_OK);
    ray_t* l1 = ray_read_splayed(ray_test_tmp(CS_TMP "/m1"), ray_test_tmp(CS_TMP "/m1.sym"));
    ray_t* l2 = ray_read_splayed(ray_test_tmp(CS_TMP "/m2"), ray_test_tmp(CS_TMP "/m2.sym"));
    TEST_ASSERT_TRUE(l1 && !RAY_IS_ERR(l1) && l2 && !RAY_IS_ERR(l2));
    ray_t* e1 = ray_table_get_col_enc_idx(l1, 0);
    ray_t* e2 = ray_table_get_col_enc_idx(l2, 0);
    TEST_ASSERT_TRUE(e1 && e2);
    ray_col_meta_t m1, m2;
    TEST_ASSERT_TRUE(ray_col_meta_of(e1, &m1) && ray_col_meta_of(e2, &m2));
    TEST_ASSERT_EQ_I(m1.attrs & RAY_SYM_W_MASK, RAY_SYM_W8);
    TEST_ASSERT_EQ_I(m2.attrs & RAY_SYM_W_MASK, RAY_SYM_W16);
    ray_t* c3 = ray_table_col_idx(t2, 0);                  /* plain W64 runtime ids */
    ray_t* t = ray_table_new(3);
    t = ray_table_add_col(t, ray_sym_intern("a", 1), e1);
    t = ray_table_add_col(t, ray_sym_intern("b", 1), e2);
    t = ray_table_add_col(t, ray_sym_intern("c", 1), c3);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    struct ray_sym_domain_s* d3 = ray_sym_domain_open_or_create(ray_test_tmp(CS_TMP "/m3.sym"));
    TEST_ASSERT_NOT_NULL(d3);
    ray_enc_counters_reset();
    TEST_ASSERT_EQ_I(ray_splay_save_staged_bulk_mode(t, ray_test_tmp(CS_TMP "/m3"), ray_test_tmp(CS_TMP "/m3.sym"), RAY_COMPRESS_ABSENT), RAY_OK);
    ray_enc_counters_t k; ray_enc_counters_get(&k);
    TEST_ASSERT_EQ_U(k.materialized, 0);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(d3, false), RAY_OK);
    ray_sym_domain_release(d3);
    TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/m3/a")), 2);
    TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/m3/b")), 2);
    TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/m3/c")), 0);
    ray_t* l3 = ray_read_splayed(ray_test_tmp(CS_TMP "/m3"), ray_test_tmp(CS_TMP "/m3.sym"));
    TEST_ASSERT_TRUE(l3 && !RAY_IS_ERR(l3));
    TEST_ASSERT_TRUE(sym_cells_eq(ray_table_col_idx(l3, 0), ray_table_col_idx(t1, 0), n));
    TEST_ASSERT_TRUE(sym_cells_eq(ray_table_col_idx(l3, 1), ray_table_col_idx(t2, 0), n));
    TEST_ASSERT_TRUE(sym_cells_eq(ray_table_col_idx(l3, 2), ray_table_col_idx(t2, 0), n));
    ray_release(l3); ray_release(t);
    ray_release(l1); ray_release(l2); ray_release(t1); ray_release(t2);
    PASS();
}

static bool files_eq(const char* a, const char* b) {
    size_t na, nb;
    uint8_t* x = slurp(a, &na); uint8_t* y = slurp(b, &nb);
    bool eq = x && y && na == nb && memcmp(x, y, na) == 0;
    free(x); free(y);
    return eq;
}

/* Existing users: an absent option onto no destination and onto a
 * generation-0 destination writes exactly what the per-column generation-0
 * writers produce (the pre-resolution path). */
static test_result_t test_absent_byte_identity(void) {
    const int64_t n = 3000;
    ray_t* t = sym_tbl("v", 7, n);
    ray_t* a = i64_col(n, 3);
    ray_t* st = ray_vec_new(RAY_STR, n);
    for (int64_t i = 0; i < n; i++) {
        char b[48]; int k = snprintf(b, sizeof b, i % 3 ? "x%d" : "a long string value %d", (int)i);
        st = ray_str_vec_append(st, b, (size_t)k);
    }
    t = ray_table_add_col(t, ray_sym_intern("a", 1), a);
    t = ray_table_add_col(t, ray_sym_intern("t", 1), st);
    ray_release(a); ray_release(st);
    TEST_ASSERT_EQ_I(ray_splay_save(t, ray_test_tmp(CS_TMP "/bi"), ray_test_tmp(CS_TMP "/bi.sym")), RAY_OK);
    /* the reference: today's per-column writers */
    (void)ray_test_mkdir_p(ray_test_tmp(CS_TMP "/ref"));
    struct ray_sym_domain_s* dom = ray_sym_domain_open_or_create(ray_test_tmp(CS_TMP "/bi.sym"));
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT_EQ_I(ray_col_save_sym_encoded(ray_table_col_idx(t, 0), ray_test_tmp(CS_TMP "/ref/s"), dom, true), RAY_OK);
    ray_sym_domain_release(dom);
    TEST_ASSERT_EQ_I(ray_col_save(ray_table_col_idx(t, 1), ray_test_tmp(CS_TMP "/ref/a")), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_save(ray_table_col_idx(t, 2), ray_test_tmp(CS_TMP "/ref/t")), RAY_OK);
    ray_t* names = ray_vec_new(RAY_STR, 3);
    names = ray_str_vec_append(names, "s", 1);
    names = ray_str_vec_append(names, "a", 1);
    names = ray_str_vec_append(names, "t", 1);
    TEST_ASSERT_EQ_I(ray_col_save(names, ray_test_tmp(CS_TMP "/ref/.d")), RAY_OK);
    ray_release(names);
    const char* files[4] = { "s", "a", "t", ".d" };
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1)   /* again, onto the generation-0 destination */
            TEST_ASSERT_EQ_I(ray_splay_save(t, ray_test_tmp(CS_TMP "/bi"), ray_test_tmp(CS_TMP "/bi.sym")), RAY_OK);
        char cur[1024], p[1200], r[1024];
        TEST_ASSERT_EQ_I(ray_splay_resolve_dir(ray_test_tmp(CS_TMP "/bi"), cur, sizeof cur), RAY_OK);
        for (int f = 0; f < 4; f++) {
            snprintf(p, sizeof p, "%s/%s", cur, files[f]);
            TEST_PATHF(r, "%s/ref/%s", ray_test_tmp(CS_TMP), files[f]);
            TEST_ASSERT_TRUE(files_eq(p, r));
        }
    }
    ray_release(t);
    PASS();
}

/* An absent option never drops inheritance silently: an unreadable
 * destination column or generation pointer fails the save, and nothing is
 * published.  A destination file in a header-less list format is
 * generation 0, not an error. */
static test_result_t test_unreadable_destination(void) {
    if (geteuid() == 0) SKIP("running as root: permissions are not enforced");
    const char* d = ray_test_tmp(CS_TMP "/ur");
    ray_t* t = plain_tbl(3000);
    TEST_ASSERT_EQ_I(ray_splay_save_mode(t, d, NULL, RAY_COMPRESS_OFF), RAY_OK);
    char cur[1024], cur2[1024], p[1200];
    TEST_ASSERT_EQ_I(ray_splay_resolve_dir(d, cur, sizeof cur), RAY_OK);
    snprintf(p, sizeof p, "%s/a", cur);
    uint8_t g = 9;
    TEST_ASSERT_EQ_I(chmod(p, 0), 0);
    TEST_ASSERT_EQ_I(ray_col_file_gen_err(p, &g), RAY_ERR_IO);
    TEST_ASSERT_EQ_I(ray_splay_save(t, d, NULL), RAY_ERR_IO);
    TEST_ASSERT_EQ_I(ray_splay_resolve_dir(d, cur2, sizeof cur2), RAY_OK);
    TEST_ASSERT_TRUE(strcmp(cur2, cur) == 0);           /* nothing published */
    /* an explicit option does not read the destination */
    TEST_ASSERT_EQ_I(ray_splay_save_mode(t, d, NULL, RAY_COMPRESS_OFF), RAY_OK);
    TEST_ASSERT_EQ_I(col_gen_in(d, "a"), 0);
    TEST_ASSERT_EQ_I(ray_splay_resolve_dir(d, cur, sizeof cur), RAY_OK);
    snprintf(p, sizeof p, "%s/a", cur);
    TEST_ASSERT_EQ_I(chmod(p, 0), 0);
    TEST_ASSERT_EQ_I(ray_splay_save_mode(t, d, NULL, RAY_COMPRESS_ON), RAY_OK);
    TEST_ASSERT_EQ_I(col_gen_in(d, "a"), 2);
    /* the generation pointer itself unreadable: an inheriting save fails,
     * explicit ones proceed as before */
    TEST_ASSERT_EQ_I(ray_splay_resolve_dir(d, cur, sizeof cur), RAY_OK);
    snprintf(p, sizeof p, "%s/.current", d);
    TEST_ASSERT_EQ_I(chmod(p, 0), 0);
    TEST_ASSERT_TRUE(ray_splay_save(t, d, NULL) != RAY_OK);
    TEST_ASSERT_EQ_I(chmod(p, 0644), 0);
    TEST_ASSERT_EQ_I(ray_splay_resolve_dir(d, cur2, sizeof cur2), RAY_OK);
    TEST_ASSERT_TRUE(strcmp(cur2, cur) == 0);           /* nothing published */
    TEST_ASSERT_EQ_I(col_gen_in(d, "a"), 2);
    for (int m = RAY_COMPRESS_ON; m <= RAY_COMPRESS_OFF; m++) {
        TEST_ASSERT_EQ_I(chmod(p, 0), 0);
        TEST_ASSERT_EQ_I(ray_splay_save_mode(t, d, NULL, (ray_compress_t)m), RAY_OK);
        TEST_ASSERT_EQ_I(chmod(p, 0644), 0);
        TEST_ASSERT_EQ_I(col_gen_in(d, "a"), m == RAY_COMPRESS_ON ? 2 : 0);
    }
    TEST_ASSERT_EQ_I(ray_splay_resolve_dir(d, cur, sizeof cur), RAY_OK);
    /* a short (truncated) destination column is corrupt, not 0 */
    snprintf(p, sizeof p, "%s/b", cur);
    TEST_ASSERT_EQ_I(truncate(p, 10), 0);
    TEST_ASSERT_EQ_I(ray_col_file_gen_err(p, &g), RAY_ERR_CORRUPT);
    TEST_ASSERT_EQ_I(ray_col_file_gen_err(ray_test_tmp(CS_TMP "/nope"), &g), RAY_OK);
    TEST_ASSERT_EQ_I(g, 0);
    TEST_ASSERT_EQ_I(ray_splay_save(t, d, NULL), RAY_ERR_CORRUPT);
    TEST_ASSERT_EQ_I(ray_splay_resolve_dir(d, cur2, sizeof cur2), RAY_OK);
    TEST_ASSERT_TRUE(strcmp(cur2, cur) == 0);
    TEST_ASSERT_EQ_I(ray_splay_save_mode(t, d, NULL, RAY_COMPRESS_OFF), RAY_OK);   /* explicit: replaced */
    TEST_ASSERT_EQ_I(col_gen_in(d, "b"), 0);
    ray_release(t);
    /* a string-list column file at the name of a now-plain column */
    ray_t* lt = ray_table_new(1);
    ray_t* lst = ray_list_new(3);
    for (int i = 0; i < 3; i++) { ray_t* x = ray_str("ab", 2); lst = ray_list_append(lst, x); ray_release(x); }
    lt = ray_table_add_col(lt, ray_sym_intern("a", 1), lst);
    ray_release(lst);
    TEST_ASSERT_EQ_I(ray_splay_save(lt, ray_test_tmp(CS_TMP "/ul"), NULL), RAY_OK);
    ray_release(lt);
    TEST_ASSERT_EQ_I(ray_splay_resolve_dir(ray_test_tmp(CS_TMP "/ul"), cur, sizeof cur), RAY_OK);
    snprintf(p, sizeof p, "%s/a", cur);
    TEST_ASSERT_EQ_I(ray_col_file_gen_err(p, &g), RAY_OK);
    TEST_ASSERT_EQ_I(g, 0);
    ray_t* pt = ray_table_new(1);
    ray_t* v = i64_col(3, 1);
    pt = ray_table_add_col(pt, ray_sym_intern("a", 1), v);
    ray_release(v);
    TEST_ASSERT_EQ_I(ray_splay_save(pt, ray_test_tmp(CS_TMP "/ul"), NULL), RAY_OK);
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/ul"), "a"), 0);
    ray_release(pt);
    PASS();
}

/* Evaluate and return the error code ("" for success), releasing the value. */
static const char* ev_code(const char* src) {
    static char code[16];
    ray_t* r = ray_eval_str(src);
    snprintf(code, sizeof code, "%s", (r && RAY_IS_ERR(r)) ? ray_err_code(r) : "");
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return code;
}

/* The user-visible values built from a generation-2 table are plain. */
static test_result_t test_user_values_are_plain(void) {
    TEST_ASSERT_STR_EQ(ev_code("(set t (table ['a 'b] (list [1 2 3] [4 5 6])))"), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/uv\" t {compress: true})")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set u (.db.splayed.get \"" CS_TMP "/uv\"))")), "");
    ray_t* a = ray_eval_str("(at u 'a)");
    TEST_ASSERT_TRUE(a && !RAY_IS_ERR(a) && a->type == RAY_I64 && a->len == 3);
    ray_release(a);
    ray_t* s = ray_eval_str("(format \"%\" u)");
    TEST_ASSERT_TRUE(s && !RAY_IS_ERR(s));
    ray_release(s);
    PASS();
}

static test_result_t test_db_splayed_set_forms(void) {
    TEST_ASSERT_STR_EQ(ev_code("(set t (table ['a 'b] (list [1 2 3] [4 5 6])))"), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/f1\" t)")), "");
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/f1"), "a"), 0);
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/f2\" t \"" CS_TMP "/f2.sym\")")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/f3\" t {compress: true})")), "");
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/f3"), "a"), 2);
    /* absent over a generation-2 destination inherits it */
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/f3\" t)")), "");
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/f3"), "a"), 2);
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/f3\" t \"" CS_TMP "/f3.sym\" {compress: false})")), "");
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/f3"), "a"), 0);
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/f4\" t {compress: true} {compress: true})")), "domain");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/f4\" t {compress: 1})")), "domain");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/f4\" t {other: true})")), "domain");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(sum (at (.db.splayed.get \"" CS_TMP "/f3\") 'b))")), "");
    /* round trip through a generation-2 destination */
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/f5\" t {compress: true})")), "");
    ray_t* r = ray_eval_str(ray_test_tmp("(sum (at (.db.splayed.get \"" CS_TMP "/f5\") 'b))"));
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->i64 == 15);
    ray_release(r);
    r = ray_eval_str(ray_test_tmp("(all (== (at (.db.splayed.get \"" CS_TMP "/f5\") 'a) [1 2 3]))"));
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8);
    ray_release(r);
    /* {} is absent; a null compress is a domain error */
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/f6\" t {})")), "");
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/f6"), "a"), 0);
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/f6\" t {compress: null})")), "domain");
    /* an empty symfile path keeps its old meaning: no convention fallback */
    TEST_ASSERT_STR_EQ(ev_code("(set ts (table ['s] (list ['x 'y])))"), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/f7\" ts \"\")")), "domain");
    PASS();
}

static test_result_t test_csv_parted_option(void) {
    TEST_ASSERT_STR_EQ(ev_code("(set t (table ['a 'b] (list [1 2 3 4] [10 20 30 40])))"), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.write t \"" CS_TMP "/in.csv\")")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.parted {compress: true} \"" CS_TMP "/in.csv\" \"" CS_TMP "/pr\" 't)")), "");
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/pr/0/t"), "a"), 2);
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.parted \"" CS_TMP "/in.csv\" \"" CS_TMP "/pr0\" 't)")), "");
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/pr0/0/t"), "a"), 0);
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.parted {compress: true} {compress: true} \"" CS_TMP "/in.csv\" \"" CS_TMP "/pr1\" 't)")), "domain");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.parted {zone: true} \"" CS_TMP "/in.csv\" \"" CS_TMP "/pr1\" 't)")), "domain");
    /* existing root: explicit modes and inheritance, typed + rows_per_part */
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.parted {compress: false} \"" CS_TMP "/in.csv\" \"" CS_TMP "/pr\" 't)")), "");
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/pr/0/t"), "a"), 0);
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.parted {compress: true} \"" CS_TMP "/in.csv\" \"" CS_TMP "/pr\" 't)")), "");
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/pr/0/t"), "a"), 2);
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.parted \"" CS_TMP "/in.csv\" \"" CS_TMP "/pr\" 't)")), "");
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/pr/0/t"), "a"), 2);
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.parted {compress: true} [I64 I64] \"" CS_TMP "/in.csv\" 2 \"" CS_TMP "/pt\" 't)")), "");
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/pt/1/t"), "a"), 2);
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.parted {compress: null} \"" CS_TMP "/in.csv\" \"" CS_TMP "/pr1\" 't)")), "domain");
    ray_t* r = ray_eval_str(ray_test_tmp("(sum (at (.db.parted.get \"" CS_TMP "/pr\" 't) 'b))"));
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->i64 == 100);
    ray_release(r);
    PASS();
}

/* ---- Task 17: generation-2 stream writer; .csv.splayed and Parquet ---- */

/* Streaming the same I64 values in two appends gives the resident bytes. */
static test_result_t test_stream_matches_resident(void) {
    int64_t n = 140000;
    ray_t* v = i64_col(n, 13);
    TEST_ASSERT_EQ_I(ray_col_save_gen(v, ray_test_tmp(CS_TMP "/res"), 2), RAY_OK);
    ray_col_stream_t w;
    TEST_ASSERT_EQ_I(ray_col_stream_open(&w, ray_test_tmp(CS_TMP), ray_sym_intern("str1", 4), RAY_I64, NULL, 2), RAY_OK);
    ray_t* p1 = ray_vec_new(RAY_I64, 70000); p1->len = 70000;
    ray_t* p2 = ray_vec_new(RAY_I64, n - 70000); p2->len = n - 70000;
    for (int64_t i = 0; i < 70000; i++) ((int64_t*)ray_data(p1))[i] = i * 13;
    for (int64_t i = 0; i < n - 70000; i++) ((int64_t*)ray_data(p2))[i] = (70000 + i) * 13;
    TEST_ASSERT_EQ_I(ray_col_stream_append(&w, p1), RAY_OK);   /* streams reject slices */
    TEST_ASSERT_EQ_I(ray_col_stream_append(&w, p2), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_stream_close(&w, false), RAY_OK);
    ray_col_stream_abort(&w);                                    /* always valid; nothing left */
    size_t na, nb; uint8_t* a = slurp(ray_test_tmp(CS_TMP "/res"), &na); uint8_t* b = slurp(ray_test_tmp(CS_TMP "/str1"), &nb);
    TEST_ASSERT_TRUE(a && b);
    TEST_ASSERT_TRUE(na == nb && memcmp(a, b, na) == 0);   /* no zone accumulator: identical */
    free(a); free(b);
    /* with the converters' zone accumulator the stream records CHUNK_ZONE,
     * as the generation-0 stream persists one */
    TEST_ASSERT_EQ_I(ray_col_stream_open(&w, ray_test_tmp(CS_TMP), ray_sym_intern("str2", 4), RAY_I64, NULL, 2), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_stream_index_begin(&w, 0), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_stream_append(&w, p1), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_stream_append(&w, p2), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_stream_close(&w, false), RAY_OK);
    ray_col_stream_abort(&w);
    b = slurp(ray_test_tmp(CS_TMP "/str2"), &nb);
    TEST_ASSERT_TRUE(b && nb >= 96);
    ray_enc_hdr_t hb; memcpy(&hb, b + 32, 64);
    TEST_ASSERT_EQ_I(hb.index_kind, RAY_IDX_CHUNK_ZONE);
    free(b);
    ray_release(p1); ray_release(p2); ray_release(v);
    PASS();
}

/* STR rows [lo, hi): empties, short inline cells and repeating long cells. */
static ray_t* str_rows(int64_t lo, int64_t hi) {
    ray_t* v = ray_vec_new(RAY_STR, hi - lo);
    char b[96];
    for (int64_t i = lo; i < hi; i++) {
        int len;
        if (i % 7 == 0) len = 0;
        else if (i % 3 == 0) len = snprintf(b, sizeof b, "s%lld", (long long)(i % 50));
        else len = snprintf(b, sizeof b, "a much longer string value number %lld", (long long)(i % 1000));
        v = ray_str_vec_append(v, b, (size_t)len);
    }
    return v;
}

/* Same bytes from offset `from` on. */
static bool same_file_from(const char* x, const char* y, size_t from) {
    size_t na, nb; uint8_t* a = slurp(x, &na); uint8_t* b = slurp(y, &nb);
    bool ok = a && b && na == nb && na >= from && memcmp(a + from, b + from, na - from) == 0;
    free(a); free(b);
    return ok;
}

/* A STR column across several chunks, streamed in three appends (each its
 * own pool) gives the resident generation-2 bytes; generation 0 streams
 * stay today's bytes (the resident generation-0 writer's). */
static test_result_t test_stream_str_matches_resident(void) {
    int64_t n = 200000, cut[4] = { 0, 50000, 130001, 200000 };
    ray_t* v = str_rows(0, n);
    TEST_ASSERT_EQ_I(ray_col_save_gen(v, ray_test_tmp(CS_TMP "/sres"), 2), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_save_bulk(v, ray_test_tmp(CS_TMP "/sres0")), RAY_OK);
    ray_col_stream_t w;
    TEST_ASSERT_EQ_I(ray_col_stream_open(&w, ray_test_tmp(CS_TMP), ray_sym_intern("sst2", 4), RAY_STR, NULL, 2), RAY_OK);
    for (int k = 0; k < 3; k++) {
        ray_t* p = str_rows(cut[k], cut[k + 1]);
        TEST_ASSERT_EQ_I(ray_col_stream_append(&w, p), RAY_OK);
        ray_release(p);
    }
    TEST_ASSERT_EQ_I(ray_col_stream_close(&w, false), RAY_OK);
    ray_col_stream_abort(&w);
    TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/sst2")), 2);
    TEST_ASSERT_TRUE(same_file_from(ray_test_tmp(CS_TMP "/sres"), ray_test_tmp(CS_TMP "/sst2"), 0));
    /* generation 0, one append: the resident generation-0 bytes */
    TEST_ASSERT_EQ_I(ray_col_stream_open(&w, ray_test_tmp(CS_TMP), ray_sym_intern("sst0", 4), RAY_STR, NULL, 0), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_stream_append(&w, v), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_stream_close(&w, false), RAY_OK);
    ray_col_stream_abort(&w);
    TEST_ASSERT_TRUE(same_file_from(ray_test_tmp(CS_TMP "/sres0"), ray_test_tmp(CS_TMP "/sst0"), 0));
    /* the generation-2 file loads back to the same cells */
    ray_t* back = ray_col_load(ray_test_tmp(CS_TMP "/sst2"));
    TEST_ASSERT_TRUE(back && !RAY_IS_ERR(back) && back->len == n);
    for (int64_t i = 0; i < n; i += 997) {
        size_t la, lb; const char* a = ray_str_vec_get(v, i, &la); const char* b = ray_str_vec_get(back, i, &lb);
        TEST_ASSERT_TRUE(la == lb && (la == 0 || memcmp(a, b, la) == 0));
    }
    ray_release(back);
    /* I64 generation 0 streamed in two appends: the resident bytes */
    ray_t* iv = i64_col(140000, 13);
    TEST_ASSERT_EQ_I(ray_col_save_bulk(iv, ray_test_tmp(CS_TMP "/ires0")), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_stream_open(&w, ray_test_tmp(CS_TMP), ray_sym_intern("ist0", 4), RAY_I64, NULL, 0), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_stream_append(&w, iv), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_stream_close(&w, false), RAY_OK);
    ray_col_stream_abort(&w);
    TEST_ASSERT_TRUE(same_file_from(ray_test_tmp(CS_TMP "/ires0"), ray_test_tmp(CS_TMP "/ist0"), 0));
    /* any other generation is refused before a file exists */
    TEST_ASSERT_EQ_I(ray_col_stream_open(&w, ray_test_tmp(CS_TMP), ray_sym_intern("bad", 3), RAY_I64, NULL, 1), RAY_ERR_VERSION);
    ray_col_stream_abort(&w);
    ray_release(iv); ray_release(v);
    PASS();
}

/* SYM rows [lo, hi) as strings: a null ("") every 11th row. */
static ray_t* sym_text_rows(int64_t lo, int64_t hi) {
    ray_t* v = ray_vec_new(RAY_STR, hi - lo);
    char b[32];
    for (int64_t i = lo; i < hi; i++) {
        int len = i % 11 == 0 ? 0 : snprintf(b, sizeof b, "v%lld", (long long)(i % 300));
        v = ray_str_vec_append(v, b, (size_t)len);
    }
    return v;
}

static ray_err_t stream_sym(struct ray_sym_domain_s* d, const char* name, uint8_t gen, int64_t n) {
    ray_col_stream_t w;
    ray_err_t e = ray_col_stream_open(&w, ray_test_tmp(CS_TMP), ray_sym_intern(name, strlen(name)), RAY_SYM, d, gen);
    int64_t cut[4] = { 0, n / 3, n / 3 * 2 + 1, n };
    for (int k = 0; e == RAY_OK && k < 3; k++) {
        ray_t* p = sym_text_rows(cut[k], cut[k + 1]);
        e = ray_col_stream_append(&w, p);
        ray_release(p);
    }
    if (e == RAY_OK) e = ray_col_stream_close(&w, false);
    ray_col_stream_abort(&w);
    return e;
}

/* A generation-2 SYM stream (three chunks, null ids) loads back to the
 * generation-0 stream of the same values; its outer header keeps the
 * symfile count in rc, the W32 width it was opened with and HAS_NULLS. */
static test_result_t test_stream_sym_gen2(void) {
    struct ray_sym_domain_s* d = ray_sym_domain_open_or_create(ray_test_tmp(CS_TMP "/s.sym"));
    TEST_ASSERT_TRUE(d != NULL);
    TEST_ASSERT_EQ_I(ray_sym_domain_intern(d, "", 0), 0);
    int64_t n = 140000;
    TEST_ASSERT_EQ_I(stream_sym(d, "sy0", 0, n), RAY_OK);
    TEST_ASSERT_EQ_I(stream_sym(d, "sy2", 2, n), RAY_OK);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(d, false), RAY_OK);
    TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/sy0")), 0);
    TEST_ASSERT_EQ_I(file_gen(ray_test_tmp(CS_TMP "/sy2")), 2);
    size_t nb; uint8_t* b = slurp(ray_test_tmp(CS_TMP "/sy2"), &nb);
    TEST_ASSERT_TRUE(b && nb >= 32);
    ray_t hdr; memcpy(&hdr, b, 32); free(b);
    TEST_ASSERT_EQ_I(hdr.type, RAY_SYM);
    TEST_ASSERT_EQ_I((int64_t)hdr.rc, ray_sym_domain_count(d));
    TEST_ASSERT_EQ_I(hdr.attrs & RAY_SYM_W_MASK, RAY_SYM_W32);
    TEST_ASSERT_TRUE(hdr.attrs & RAY_ATTR_HAS_NULLS);
    TEST_ASSERT_EQ_I(hdr.len, n);
    ray_t* a = ray_col_load_dom(ray_test_tmp(CS_TMP "/sy0"), d);
    ray_t* c = ray_col_load_dom(ray_test_tmp(CS_TMP "/sy2"), d);
    TEST_ASSERT_TRUE(a && !RAY_IS_ERR(a) && c && !RAY_IS_ERR(c));
    TEST_ASSERT_EQ_I(a->len, n); TEST_ASSERT_EQ_I(c->len, n);
    TEST_ASSERT_TRUE(c->attrs & RAY_ATTR_HAS_NULLS);
    int64_t nulls = 0;
    for (int64_t i = 0; i < n; i++) {
        ray_t* s0 = ray_sym_vec_cell(a, i); ray_t* s1 = ray_sym_vec_cell(c, i);
        TEST_ASSERT_TRUE(s0 && s1 && ray_str_len(s0) == ray_str_len(s1) &&
                         memcmp(ray_str_ptr(s0), ray_str_ptr(s1), ray_str_len(s0)) == 0);
        if (!ray_str_len(s1)) nulls++;
    }
    TEST_ASSERT_EQ_I(nulls, (n + 10) / 11);
    ray_release(a); ray_release(c);
    ray_sym_domain_release(d);
    PASS();
}

/* A generation-2 transcode that cannot write its output (RLIMIT_FSIZE at
 * the raw staging size, so only the encoded file overflows) fails the close
 * and leaves nothing: no column file, no .stream-* staging or .g2 file. */
#ifdef RAY_OS_LINUX
static bool cs_dir_has_stream_tmp(const char* dir) {
    char cmd[256];
    snprintf(cmd, sizeof cmd, "ls -A %s | grep -q '^\\.stream-'", dir);
    return system(cmd) == 0;
}
#endif
/* Child (test_child_spawn): stream n incompressible rows into dir at
 * generation 2 past a file limit the raw staging file fits exactly; 0 when
 * the close says io. */
int cs_child_stream_gen2_transcode_failure(int argc, char** argv) {
#ifdef RAY_OS_LINUX
    if (argc != 2) return 2;
    ray_heap_init(); (void)ray_sym_init();
    int64_t n = atoll(argv[1]);
    ray_t* v = ray_vec_new(RAY_I64, n); v->len = n;
    uint64_t x = 0x9E3779B97F4A7C15ull;
    for (int64_t i = 0; i < n; i++) {                 /* incompressible: RAW vectors */
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        ((int64_t*)ray_data(v))[i] = (int64_t)(x & 0x7FFFFFFFFFFFFFFFull);
    }
    ray_col_stream_t w;
    struct rlimit limit;
    if (getrlimit(RLIMIT_FSIZE, &limit)) return 2;
    limit.rlim_cur = (rlim_t)(32 + n * 8);              /* the raw staging file fits exactly */
    if (signal(SIGXFSZ, SIG_IGN) == SIG_ERR || setrlimit(RLIMIT_FSIZE, &limit)) return 2;
    if (ray_col_stream_open(&w, argv[0], ray_sym_intern("tf", 2), RAY_I64, NULL, 2) != RAY_OK) return 2;
    if (ray_col_stream_append(&w, v) != RAY_OK) return 2;
    ray_err_t e = ray_col_stream_close(&w, false);
    ray_col_stream_abort(&w);
    return e == RAY_ERR_IO ? 0 : 1;
#else
    (void)argc; (void)argv;
    return 125;
#endif
}

static test_result_t test_stream_gen2_transcode_failure(void) {
#ifdef RAY_OS_LINUX
    const char* args[] = { ray_test_tmp(CS_TMP), "140000", NULL };
    TEST_ASSERT_EQ_I(test_child_run("compress/stream_gen2_transcode_failure", args), 0);
    TEST_ASSERT_TRUE(access(ray_test_tmp(CS_TMP "/tf"), F_OK) != 0);
    TEST_ASSERT_FALSE(cs_dir_has_stream_tmp(ray_test_tmp(CS_TMP)));
    PASS();
#else
    SKIP("requires Linux RLIMIT_FSIZE fault injection");
#endif
}

/* Three appends of 140000 rows streamed into `name` at generation 2, the
 * payload staged in memory when `mem` (*staged: it was): I64 with nulls
 * every 7th row, or SYM text over d; the converters' zone accumulator on. */
static ray_err_t stream_staged(const char* name, int8_t type, struct ray_sym_domain_s* d, bool mem, bool* staged) {
    ray_col_stream_t w;
    ray_err_t e = ray_col_stream_open(&w, ray_test_tmp(CS_TMP), ray_sym_intern(name, strlen(name)), type, d, 2);
    *staged = e == RAY_OK && mem && ray_col_stream_stage_mem(&w);
    if (e == RAY_OK) e = ray_col_stream_index_begin(&w, 0);
    int64_t cut[4] = { 0, 50000, 100001, 140000 };
    for (int k = 0; e == RAY_OK && k < 3; k++) {
        ray_t* p;
        if (type == RAY_SYM) p = sym_text_rows(cut[k], cut[k + 1]);
        else {
            p = ray_vec_new(RAY_I64, cut[k + 1] - cut[k]); p->len = cut[k + 1] - cut[k];
            for (int64_t i = 0; i < p->len; i++)
                ((int64_t*)ray_data(p))[i] = (cut[k] + i) % 7 ? (cut[k] + i) * 13 : NULL_I64;
            p->attrs |= RAY_ATTR_HAS_NULLS;
        }
        e = ray_col_stream_append(&w, p);
        ray_release(p);
    }
    if (e == RAY_OK) e = ray_col_stream_close(&w, false);
    ray_col_stream_abort(&w);
    return e;
}

/* Whether this host has memory files (ray_file_open_mem): optional even on
 * Linux, where a denied memfd or /proc reopen falls back to the file. */
static bool cs_mem_files(void) {
    char path[64];
    ray_fd_t fd = ray_file_open_mem(path, sizeof(path));
    if (fd == RAY_FD_INVALID) return false;
    ray_file_close(fd);
    return true;
}

/* A payload staged in memory (where memory files exist) gives the column
 * file the staging file gives, byte for byte, and leaves no staging behind.
 * Only a generation-2 writer of a type other than STR stages so, and only
 * before its first append; an abort after appends to a memory stage leaves
 * nothing. */
static test_result_t test_stream_stage_mem(void) {
    struct ray_sym_domain_s* d = ray_sym_domain_open_or_create(ray_test_tmp(CS_TMP "/m.sym"));
    TEST_ASSERT_TRUE(d != NULL);
    TEST_ASSERT_EQ_I(ray_sym_domain_intern(d, "", 0), 0);
    bool mem_files = cs_mem_files();
    const char* names[2][2] = { { "mi0", "mi1" }, { "ms0", "ms1" } };
    for (int t = 0; t < 2; t++) {
        int8_t type = t ? RAY_SYM : RAY_I64;
        bool staged;
        TEST_ASSERT_EQ_I(stream_staged(names[t][0], type, t ? d : NULL, false, &staged), RAY_OK);
        TEST_ASSERT_FALSE(staged);
        TEST_ASSERT_EQ_I(stream_staged(names[t][1], type, t ? d : NULL, true, &staged), RAY_OK);
        TEST_ASSERT_TRUE(staged == mem_files);
        char a[1024], b[1024];
        TEST_PATHF(a, "%s/%s", ray_test_tmp(CS_TMP), names[t][0]);
        TEST_PATHF(b, "%s/%s", ray_test_tmp(CS_TMP), names[t][1]);
        size_t na, nb; uint8_t* pa = slurp(a, &na); uint8_t* pb = slurp(b, &nb);
        TEST_ASSERT_TRUE(pa && pb && na == nb && memcmp(pa, pb, na) == 0);
        free(pa); free(pb);
    }
#ifdef RAY_OS_LINUX
    TEST_ASSERT_FALSE(cs_dir_has_stream_tmp(ray_test_tmp(CS_TMP)));
#endif
    ray_col_stream_t w;
    TEST_ASSERT_EQ_I(ray_col_stream_open(&w, ray_test_tmp(CS_TMP), ray_sym_intern("g0", 2), RAY_I64, NULL, 0), RAY_OK);
    TEST_ASSERT_FALSE(ray_col_stream_stage_mem(&w));   /* generation 0: the staging file is the column file */
    ray_col_stream_abort(&w);
    TEST_ASSERT_EQ_I(ray_col_stream_open(&w, ray_test_tmp(CS_TMP), ray_sym_intern("st", 2), RAY_STR, NULL, 2), RAY_OK);
    TEST_ASSERT_FALSE(ray_col_stream_stage_mem(&w));   /* STR: its pool spools beside it */
    ray_col_stream_abort(&w);
    ray_t* v = i64_col(1000, 3);
    TEST_ASSERT_EQ_I(ray_col_stream_open(&w, ray_test_tmp(CS_TMP), ray_sym_intern("ap", 2), RAY_I64, NULL, 2), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_stream_append(&w, v), RAY_OK);
    TEST_ASSERT_FALSE(ray_col_stream_stage_mem(&w));   /* rows already in the staging file */
    ray_col_stream_abort(&w);
    TEST_ASSERT_EQ_I(ray_col_stream_open(&w, ray_test_tmp(CS_TMP), ray_sym_intern("ab", 2), RAY_I64, NULL, 2), RAY_OK);
    TEST_ASSERT_TRUE(ray_col_stream_stage_mem(&w) == mem_files);
    TEST_ASSERT_FALSE(ray_col_stream_stage_mem(&w));   /* staged once */
    TEST_ASSERT_EQ_I(ray_col_stream_append(&w, v), RAY_OK);
    ray_col_stream_abort(&w);
    ray_release(v);
    const char* gone[] = { "g0", "st", "ap", "ab" };
    for (int i = 0; i < 4; i++) {
        char p[1024];
        TEST_PATHF(p, "%s/%s", ray_test_tmp(CS_TMP), gone[i]);
        TEST_ASSERT_TRUE(access(p, F_OK) != 0);
    }
#ifdef RAY_OS_LINUX
    TEST_ASSERT_FALSE(cs_dir_has_stream_tmp(ray_test_tmp(CS_TMP)));
#endif
    ray_sym_domain_release(d);
    PASS();
}

/* The resident generation-0 STR writer used to copy the runtime str_pool
 * pointer (aux bytes 8..15) into the file when HAS_NULLS was set: two saves
 * of equal vectors now give identical bytes, with those bytes zero. */
static test_result_t test_str_header_no_pointer(void) {
    ray_t* a = str_rows(0, 5000);
    ray_t* b = str_rows(0, 5000);
    TEST_ASSERT_TRUE(a->attrs & RAY_ATTR_HAS_NULLS);   /* the case that kept aux */
    TEST_ASSERT_EQ_I(ray_col_save(a, ray_test_tmp(CS_TMP "/h1")), RAY_OK);
    TEST_ASSERT_EQ_I(ray_col_save(b, ray_test_tmp(CS_TMP "/h2")), RAY_OK);
    TEST_ASSERT_TRUE(same_file_from(ray_test_tmp(CS_TMP "/h1"), ray_test_tmp(CS_TMP "/h2"), 0));
    size_t n; uint8_t* p = slurp(ray_test_tmp(CS_TMP "/h1"), &n);
    TEST_ASSERT_TRUE(p && n >= 32);
    static const uint8_t zero[8];
    TEST_ASSERT_TRUE(memcmp(p + 8, zero, 8) == 0);
    free(p);
    ray_t* back = ray_col_load(ray_test_tmp(CS_TMP "/h1"));
    TEST_ASSERT_TRUE(back && !RAY_IS_ERR(back) && back->len == 5000);
    for (int64_t i = 0; i < 5000; i++) {
        size_t la, lb; const char* x = ray_str_vec_get(a, i, &la); const char* y = ray_str_vec_get(back, i, &lb);
        TEST_ASSERT_TRUE(la == lb && (la == 0 || memcmp(x, y, la) == 0));
    }
    ray_release(back); ray_release(a); ray_release(b);
    PASS();
}

/* Parquet: one options dict per call. */
static test_result_t test_parquet_two_dicts(void) {
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.parquet.splayed {compress: true} {compress: true} \"test/data/parquet/flat-0-v1.parquet\" \"" CS_TMP "/p2d\")")), "domain");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.parquet.parted {compress: true} {rows: 2} \"test/data/parquet/flat-0-v1.parquet\" \"" CS_TMP "/p2p\" 't)")), "domain");
    PASS();
}

static test_result_t test_csv_splayed_option(void) {
    TEST_ASSERT_STR_EQ(ev_code("(set t (table ['a 's] (list [1 2 3 4] [\"alpha\" \"a much longer value\" \"\" \"x\"])))"), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.write t \"" CS_TMP "/in.csv\")")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.splayed {compress: true} [I64 STR] \"" CS_TMP "/in.csv\" \"" CS_TMP "/cs\")")), "");
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/cs"), "a"), 2);
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/cs"), "s"), 2);
    ray_t* r = ray_eval_str(ray_test_tmp("(at (.db.splayed.get \"" CS_TMP "/cs\") 's)"));
    ray_t* want = ray_eval_str("[\"alpha\" \"a much longer value\" \"\" \"x\"]");
    ray_t* fa = ray_fmt(r, 0); ray_t* fb = ray_fmt(want, 0);
    TEST_ASSERT_TRUE(ray_str_len(fa) == ray_str_len(fb) && memcmp(ray_str_ptr(fa), ray_str_ptr(fb), ray_str_len(fa)) == 0);
    ray_release(fa); ray_release(fb); ray_release(r); ray_release(want);
    /* absent over the generation-2 destination inherits it */
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.splayed [I64 STR] \"" CS_TMP "/in.csv\" \"" CS_TMP "/cs\")")), "");
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/cs"), "a"), 2);
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.splayed {compress: true} {compress: true} \"" CS_TMP "/in.csv\" \"" CS_TMP "/cs2\")")), "domain");
    PASS();
}

/* .csv.splayed {compress: true} with a SYMBOL column (nulls, several
 * chunks) loads back equal to the generation-0 import. */
static test_result_t test_csv_splayed_symbol(void) {
    FILE* f = fopen(ray_test_tmp(CS_TMP "/sy.csv"), "w");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "a,s\n");
    for (int64_t i = 0; i < 140000; i++) {
        if (i % 13 == 0) fprintf(f, "%lld,\n", (long long)i);
        else fprintf(f, "%lld,k%lld\n", (long long)i, (long long)(i % 400));
    }
    fclose(f);
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.splayed {compress: true} [I64 SYMBOL] \"" CS_TMP "/sy.csv\" \"" CS_TMP "/sy2\")")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.csv.splayed {compress: false} [I64 SYMBOL] \"" CS_TMP "/sy.csv\" \"" CS_TMP "/sy0\")")), "");
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/sy2"), "s"), 2);
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/sy2"), "a"), 2);
    TEST_ASSERT_EQ_I(col_gen_in(ray_test_tmp(CS_TMP "/sy0"), "s"), 0);
    ray_t* x = ray_eval_str(ray_test_tmp("(at (.db.splayed.get \"" CS_TMP "/sy2\") 's)"));
    ray_t* y = ray_eval_str(ray_test_tmp("(at (.db.splayed.get \"" CS_TMP "/sy0\") 's)"));
    TEST_ASSERT_TRUE(x && !RAY_IS_ERR(x) && y && !RAY_IS_ERR(y));
    TEST_ASSERT_EQ_I(x->len, 140000); TEST_ASSERT_EQ_I(y->len, 140000);
    int64_t nulls = 0;
    for (int64_t i = 0; i < 140000; i++) {
        ray_t* s0 = ray_sym_vec_cell(y, i); ray_t* s1 = ray_sym_vec_cell(x, i);
        TEST_ASSERT_TRUE(s0 && s1 && ray_str_len(s0) == ray_str_len(s1) &&
                         memcmp(ray_str_ptr(s0), ray_str_ptr(s1), ray_str_len(s0)) == 0);
        if (!ray_str_len(s1)) nulls++;
    }
    TEST_ASSERT_EQ_I(nulls, (140000 + 12) / 13);
    ray_release(x); ray_release(y);
    PASS();
}

static test_result_t test_parquet_option(void) {
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.parquet.splayed {compress: true} \"test/data/parquet/flat-0-v1.parquet\" \"" CS_TMP "/pq\")")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.parquet.splayed \"test/data/parquet/flat-0-v1.parquet\" \"" CS_TMP "/pq0\")")), "");
    ray_t* a = ray_eval_str(ray_test_tmp("(.db.splayed.get \"" CS_TMP "/pq\")"));
    ray_t* b = ray_eval_str(ray_test_tmp("(.db.splayed.get \"" CS_TMP "/pq0\")"));
    TEST_ASSERT_TRUE(a && !RAY_IS_ERR(a) && b && !RAY_IS_ERR(b));
    for (int64_t c = 0; c < ray_table_ncols(a); c++) {
        ray_t* nm = ray_sym_str(ray_table_col_name(a, c));
        char cn[256]; snprintf(cn, sizeof cn, "%.*s", (int)ray_str_len(nm), ray_str_ptr(nm));
        ray_col_meta_t m; ray_table_col_meta_idx(a, c, &m);
        uint8_t want = (m.type >= RAY_BOOL && m.type <= RAY_STR) ? 2 : 0;
        TEST_ASSERT_FMT(col_gen_in(ray_test_tmp(CS_TMP "/pq"), cn) == want, "column %s", cn);
        TEST_ASSERT_FMT(col_gen_in(ray_test_tmp(CS_TMP "/pq0"), cn) == 0, "column %s (absent)", cn);
    }
    ray_t* fa = ray_fmt(a, 0); ray_t* fb = ray_fmt(b, 0);
    TEST_ASSERT_TRUE(ray_str_len(fa) == ray_str_len(fb) && memcmp(ray_str_ptr(fa), ray_str_ptr(fb), ray_str_len(fa)) == 0);
    ray_release(fa); ray_release(fb); ray_release(a); ray_release(b);
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.parquet.parted {compress: true rows: 2} \"test/data/parquet/flat-0-v1.parquet\" \"" CS_TMP "/pqp\" 't)")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.parquet.splayed {compress: 1} \"test/data/parquet/flat-0-v1.parquet\" \"" CS_TMP "/pq2\")")), "domain");
    PASS();
}

/* A loaded table whose three columns are generation 2. */
static ray_t* gen2_tbl3(void) {
    ray_t* t = ray_table_new(3);
    ray_t* k = i64_col(5000, 1);
    ray_t* v = ray_vec_new(RAY_F64, 5000); v->len = 5000;
    for (int i = 0; i < 5000; i++) ((double*)ray_data(v))[i] = i * 0.5;
    ray_t* s = ray_vec_new(RAY_STR, 5000);
    for (int i = 0; i < 5000; i++) s = ray_str_vec_append(s, (i & 1) ? "odd value text" : "ev", (i & 1) ? 14 : 2);
    t = ray_table_add_col(t, ray_sym_intern("k", 1), k);
    t = ray_table_add_col(t, ray_sym_intern("v", 1), v);
    t = ray_table_add_col(t, ray_sym_intern("s", 1), s);
    ray_release(k); ray_release(v); ray_release(s);
    ray_err_t e = ray_splay_save_mode(t, ray_test_tmp(CS_TMP "/plan"), NULL, RAY_COMPRESS_ON);
    ray_release(t);
    if (e != RAY_OK) return ray_error("io", "save failed");
    return ray_read_splayed(ray_test_tmp(CS_TMP "/plan"), NULL);
}

static test_result_t test_planning_never_materializes(void) {
    ray_t* t = gen2_tbl3();
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    ray_enc_counters_reset();
    ray_graph_t* g = ray_graph_new(t);
    ray_op_t* keys[] = { ray_scan(g, "k") };
    ray_op_t* val = ray_scan(g, "v");
    ray_op_t* ins[] = { val };
    uint16_t ops[] = { OP_SUM };
    ray_op_t* grp = ray_group(g, keys, 1, ops, ins, 1);
    (void)agg_v2_admission(g, grp, t);
    ray_op_t* p = ray_gt(g, ray_scan(g, "k"), ray_const_i64(g, 5));
    (void)ray_optimize(g, p);
    ray_t* e1 = ray_parse("(> k 5)");
    ray_t* e2 = ray_parse("(like s \"odd*\")");
    ray_t* e3 = ray_parse("(in k [1 2 3])");
    (void)ray_fused_group_supported(e1, t);
    (void)ray_fused_group_supported(e2, t);
    (void)ray_fused_group_supported(e3, t);
    ray_enc_counters_t c; ray_enc_counters_get(&c);
    TEST_ASSERT_EQ_U(c.materialized, 0);
    TEST_ASSERT_EQ_U(c.decoded_bytes, 0);
    ray_release(e1); ray_release(e2); ray_release(e3);
    ray_graph_free(g);
    ray_release(t);
    PASS();
}

static test_result_t test_exec_start_snapshot(void) {
    ray_t* t = gen2_tbl3();
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    ray_enc_counters_reset();
    ray_enc_counters_t c; ray_enc_counters_get(&c);
    TEST_ASSERT_EQ_U(c.at_first_exec, UINT64_MAX);
    ray_graph_t* g = ray_graph_new(t);
    ray_op_t* s = ray_scan(g, "k");
    ray_t* out = ray_execute(g, s);
    TEST_ASSERT_TRUE(out && !RAY_IS_ERR(out));
    ray_enc_counters_get(&c);
    TEST_ASSERT_EQ_U(c.at_first_exec, 0);         /* nothing before execution */
    ray_release(out); ray_graph_free(g); ray_release(t);
    PASS();
}

/* first (asc v) over a parted column with a null must not become OP_MIN
 * (MIN skips nulls; asc puts them first).  The wrapper's own attrs are
 * always 0, so the check reads the segments' null flags. */
static int first_asc_stays(ray_t* t, const char* col) {
    ray_graph_t* g = ray_graph_new(t);
    ray_op_t* f = ray_first(g, ray_asc_op(g, ray_scan(g, col)));
    ray_op_t* r = ray_optimize(g, f);
    int stays = r && r->opcode != OP_MIN;
    ray_graph_free(g);
    return stays;
}

static test_result_t test_first_asc_parted_nulls_gen0(void) {
    ray_t* s0 = i64_col(5, 1); ray_t* s1 = i64_col(5, 1);
    ray_vec_set_null(s1, 2, true);
    ray_t* w = ray_alloc(2 * sizeof(ray_t*));
    w->type = RAY_PARTED_BASE + RAY_I64; w->len = 2; w->attrs = 0;
    memset(w->aux, 0, 16);
    ((ray_t**)ray_data(w))[0] = s0; ((ray_t**)ray_data(w))[1] = s1;
    ray_t* t = ray_table_new(1);
    t = ray_table_add_col(t, ray_sym_intern("p", 1), w);
    ray_release(w);
    TEST_ASSERT_TRUE(first_asc_stays(t, "p"));
    /* without a null the rewrite is still taken */
    ray_vec_set_null(s1, 2, false);
    s1->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;
    TEST_ASSERT_FALSE(first_asc_stays(t, "p"));
    ray_release(t);
    PASS();
}

/* A text segment: SYM ids or STR cells; `null_at` >= 0 holds the null (id
 * 0, the empty string) there. */
static ray_t* text_seg(int8_t ty, int64_t n, int64_t null_at) {
    static const char* const w[3] = { "aa", "bb", "cc" };
    if (ty == RAY_SYM) {
        ray_t* v = ray_sym_vec_new(RAY_SYM_W64, n); v->len = n;
        for (int64_t i = 0; i < n; i++)
            ((int64_t*)ray_data(v))[i] = i == null_at ? 0 : ray_sym_intern(w[i % 3], 2);
        return v;
    }
    ray_t* v = ray_vec_new(RAY_STR, n);
    for (int64_t i = 0; i < n; i++)
        v = i == null_at ? ray_str_vec_append(v, "", 0) : ray_str_vec_append(v, w[i % 3], 2);
    /* the in-band null alone: appending "" sets the flag, which a segment
     * need not carry (SYM ids never do), and the flag would answer for it */
    v->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;
    return v;
}

/* (first (asc p)) takes the same route over a parted SYM/STR column as over
 * the flat column with the same cells: text nulls are in-band (no flag), so
 * the parted check reads each plain segment's payload. */
static test_result_t test_first_asc_parted_text_nulls(void) {
    static const int8_t tys[2] = { RAY_SYM, RAY_STR };
    for (int ti = 0; ti < 2; ti++) {
        for (int with_null = 0; with_null < 2; with_null++) {
            ray_t* s0 = text_seg(tys[ti], 5, -1);
            ray_t* s1 = text_seg(tys[ti], 5, with_null ? 2 : -1);
            ray_t* w = ray_alloc(2 * sizeof(ray_t*));
            w->type = RAY_PARTED_BASE + tys[ti]; w->len = 2; w->attrs = 0;
            memset(w->aux, 0, 16);
            ((ray_t**)ray_data(w))[0] = s0; ((ray_t**)ray_data(w))[1] = s1;
            ray_t* t = ray_table_new(1);
            t = ray_table_add_col(t, ray_sym_intern("p", 1), w);
            ray_release(w);
            ray_t* fl = text_seg(tys[ti], 10, with_null ? 7 : -1);   /* the same cells, flat */
            ray_t* tf = ray_table_new(1);
            tf = ray_table_add_col(tf, ray_sym_intern("p", 1), fl);
            ray_release(fl);
            bool has = ray_table_col_has_nulls(t, ray_sym_intern("p", 1));
            /* the answer is cached on the wrapper: later calls scan nothing */
            bool cached = (ray_table_slot(t, ray_sym_intern("p", 1))->aux[0] & 0x01) != 0;
            bool again = ray_table_col_has_nulls(t, ray_sym_intern("p", 1));
            int parted = first_asc_stays(t, "p"), flat = first_asc_stays(tf, "p");
            ray_release(t); ray_release(tf);
            TEST_ASSERT_FMT(has == (bool)with_null, "type %d null %d: has_nulls %d", tys[ti], with_null, has);
            TEST_ASSERT_FMT(cached && again == has, "type %d null %d: cached %d", tys[ti], with_null, cached);
            TEST_ASSERT_FMT(parted == flat, "type %d null %d: parted route %d, flat %d", tys[ti], with_null, parted, flat);
        }
    }
    PASS();
}

/* A parted STR column whose generation-0 segment holds the null beside a
 * generation-2 segment: the encoded wrapper reports it too. */
static void write_str_part(const char* day, int gen, bool with_null) {
    char dir[1024], p[1024];
    TEST_PATHF(dir, "%s/pdt/%s/tb", ray_test_tmp(CS_TMP), day);
    (void)ray_test_mkdir_p(dir);
    ray_t* a = text_seg(RAY_STR, 3000, with_null ? 7 : -1);
    TEST_PATHF(p, "%s/a", dir); ray_col_save_gen(a, p, gen);
    ray_release(a);
    ray_t* names = ray_vec_new(RAY_STR, 1); names = ray_str_vec_append(names, "a", 1);
    TEST_PATHF(p, "%s/.d", dir); ray_col_save(names, p); ray_release(names);
}

static test_result_t test_parted_text_nulls_mixed_gen(void) {
    for (int pass = 0; pass < 2; pass++) {
        (void)ray_test_rm_rf(ray_test_tmp(CS_TMP "/pdt"));
        write_str_part("2024.01.01", 0, pass == 0);
        write_str_part("2024.01.02", 2, false);
        ray_t* t = ray_read_parted(ray_test_tmp(CS_TMP "/pdt"), "tb");
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        TEST_ASSERT_TRUE(ray_table_get_col_enc(t, ray_sym_intern("a", 1)) != NULL);   /* the encoded wrapper */
        bool has = ray_table_col_has_nulls(t, ray_sym_intern("a", 1));
        ray_release(t);
        TEST_ASSERT_EQ_I(has, pass == 0);
    }
    PASS();
}

static void write_null_part(const char* day, int gen, bool with_null) {
    char dir[1024], p[1024];
    TEST_PATHF(dir, "%s/pdb/%s/tb", ray_test_tmp(CS_TMP), day);
    (void)ray_test_mkdir_p(dir);
    ray_t* a = i64_col(3000, 3);
    if (with_null) ray_vec_set_null(a, 7, true);
    TEST_PATHF(p, "%s/a", dir); ray_col_save_gen(a, p, gen);
    ray_release(a);
    ray_t* names = ray_vec_new(RAY_STR, 1); names = ray_str_vec_append(names, "a", 1);
    TEST_PATHF(p, "%s/.d", dir); ray_col_save(names, p); ray_release(names);
}

static test_result_t test_first_asc_parted_nulls_gen2(void) {
    for (int pass = 0; pass < 2; pass++) {
        (void)ray_test_rm_rf(ray_test_tmp(CS_TMP "/pdb"));
        write_null_part("2024.01.01", 2, pass == 0);
        write_null_part("2024.01.02", 2, false);
        ray_t* t = ray_read_parted(ray_test_tmp(CS_TMP "/pdb"), "tb");
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        TEST_ASSERT_EQ_I(first_asc_stays(t, "a"), pass == 0);
        ray_release(t);
    }
    PASS();
}

/* Binding never decodes; literal translation reads the bound domain; the
 * plain column is produced only on request; the graph releases its binds. */
static test_result_t test_bind_stage(void) {
    ray_t* t = ray_table_new(1);
    ray_t* s = ray_sym_vec_new(RAY_SYM_W64, 3000); s->len = 3000;
    int64_t ids[3] = { ray_sym_intern("x", 1), ray_sym_intern("y", 1), ray_sym_intern("z", 1) };
    for (int i = 0; i < 3000; i++) ((int64_t*)ray_data(s))[i] = ids[i % 3];
    t = ray_table_add_col(t, ray_sym_intern("s", 1), s);
    ray_release(s);
    ray_err_t se = ray_splay_save_mode(t, ray_test_tmp(CS_TMP "/bd"), ray_test_tmp(CS_TMP "/bd.sym"), RAY_COMPRESS_ON);
    ray_release(t);
    TEST_ASSERT_EQ_I(se, RAY_OK);
    t = ray_read_splayed(ray_test_tmp(CS_TMP "/bd"), ray_test_tmp(CS_TMP "/bd.sym"));
    ray_enc_counters_reset();
    ray_graph_t* g = ray_graph_new(t);
    ray_t* err = NULL;
    ray_col_src_t* a = ray_graph_bind_col(g, t, ray_sym_intern("s", 1), &err);
    bool dedup = a && ray_graph_bind_col(g, t, ray_sym_intern("s", 1), &err) == a;
    bool absent = ray_graph_bind_col(g, t, ray_sym_intern("nope", 4), &err) == NULL && !err;
    int64_t py = -1, pabs = 0, dc = 0;
    bool file_dom = false, ty_ok = false;
    if (a) {
        ty_ok = a->type == RAY_SYM;
        file_dom = a->dom != ray_sym_runtime_domain();
        py = ray_col_src_sym_find(a, "y", 1);
        pabs = ray_col_src_sym_find(a, "absent", 6);
        dc = ray_col_src_dict_code(a, "y", 1);
    }
    ray_enc_counters_t k; ray_enc_counters_get(&k);
    uint64_t mat_before = k.materialized;
    ray_t* plain = NULL;
    ray_t* perr = a ? ray_col_src_plain(a, &plain) : NULL;
    int64_t cell1 = (plain && plain->type == RAY_SYM) ? ray_read_sym(ray_data(plain), 1, RAY_SYM, plain->attrs) : -9;
    ray_enc_counters_get(&k);
    uint32_t nb = ray_graph_binds_count(g);
    ray_graph_free(g);                                  /* releases the bind (ASan) */
    ray_release(t);
    TEST_ASSERT_TRUE(a && !err && dedup && absent && ty_ok);
    TEST_ASSERT_TRUE(file_dom);                         /* the file domain */
    TEST_ASSERT_TRUE(py > 0);
    TEST_ASSERT_EQ_I(pabs, -1);
    TEST_ASSERT_EQ_I(dc, -2);
    TEST_ASSERT_EQ_U(mat_before, 0);                    /* bind and literal translation never decode */
    TEST_ASSERT_NULL(perr);
    TEST_ASSERT_EQ_I(cell1, py);
    TEST_ASSERT_EQ_U(k.materialized, 1);
    TEST_ASSERT_EQ_I(nb, 1);
    PASS();
}


/* A bind is keyed by the table's address and name; a column replaced under the
 * same table (or a table released and reallocated at that address) must not
 * return the old binding.  The replacement is made in the slot list itself. */
static test_result_t test_bind_dedup_validates(void) {
    int64_t sa = ray_sym_intern("a", 1);
    ray_t* c1 = ray_vec_new(RAY_I64, 4); c1->len = 4;
    for (int i = 0; i < 4; i++) ((int64_t*)ray_data(c1))[i] = i;
    ray_t* t = ray_table_new(1);
    t = ray_table_add_col(t, sa, c1);
    ray_release(c1);
    ray_graph_t* g = ray_graph_new(t);
    ray_t* err = NULL;
    ray_col_src_t* s1 = ray_graph_bind_col(g, t, sa, &err);
    TEST_ASSERT_TRUE(s1 && !err);
    TEST_ASSERT_TRUE(ray_graph_bind_col(g, t, sa, &err) == s1);       /* same column: the same binding */
    ray_t* o1 = s1->obj;
    ray_t* c2 = ray_vec_new(RAY_I64, 4); c2->len = 4;
    for (int i = 0; i < 4; i++) ((int64_t*)ray_data(c2))[i] = 100 + i;
    ray_t* cols = ((ray_t**)ray_data(t))[1];
    ray_t* old = ((ray_t**)ray_data(cols))[0];
    ((ray_t**)ray_data(cols))[0] = c2;                                 /* takes the reference */
    ray_release(old);
    ray_col_src_t* s2 = ray_graph_bind_col(g, t, sa, &err);
    TEST_ASSERT_TRUE(s2 && !err && s2 != s1);
    ray_t* plain = NULL;
    TEST_ASSERT_NULL(ray_col_src_plain(s2, &plain));
    TEST_ASSERT_TRUE(s2->obj != o1 && s2->obj == c2 && ((int64_t*)ray_data(plain))[0] == 100);
    TEST_ASSERT_EQ_I(ray_graph_binds_count(g), 2);
    ray_graph_free(g);
    ray_release(t);
    PASS();
}

/* The predicate fixture: 3000 rows of row id, a SYM, an I64 and an F64 with
 * nulls, saved at generation 0 and 2 under CS_TMP "/<name>0" and "2". */
enum { FQ_N = 3000 };
static ray_t* fq_table(void) {
    ray_t* t = ray_table_new(5);
    ray_t* w = ray_vec_new(RAY_I64, FQ_N); w->len = FQ_N;
    for (int i = 0; i < FQ_N; i++) ((int64_t*)ray_data(w))[i] = i % 13;
    ray_t* id = ray_vec_new(RAY_I64, FQ_N); id->len = FQ_N;
    ray_t* s = ray_sym_vec_new(RAY_SYM_W64, FQ_N); s->len = FQ_N;
    ray_t* v = ray_vec_new(RAY_I64, FQ_N); v->len = FQ_N;
    ray_t* d = ray_vec_new(RAY_F64, FQ_N); d->len = FQ_N;
    const char* names[4] = { "alpha", "beta", "gamma", "alps" };
    for (int i = 0; i < FQ_N; i++) {
        ((int64_t*)ray_data(id))[i] = i;
        ((int64_t*)ray_data(s))[i] = ray_sym_intern(names[i % 4], strlen(names[i % 4]));
        ((int64_t*)ray_data(v))[i] = i % 17;
        ((double*)ray_data(d))[i] = (double)(i % 11) * 0.5;
    }
    for (int i = 0; i < FQ_N; i += 7) { ray_vec_set_null(v, i, true); ray_vec_set_null(d, i, true); }
    t = ray_table_add_col(t, ray_sym_intern("i", 1), id);
    t = ray_table_add_col(t, ray_sym_intern("s", 1), s);
    t = ray_table_add_col(t, ray_sym_intern("v", 1), v);
    t = ray_table_add_col(t, ray_sym_intern("d", 1), d);
    t = ray_table_add_col(t, ray_sym_intern("w", 1), w);
    ray_release(id); ray_release(s); ray_release(v); ray_release(d); ray_release(w);
    return t;
}

static bool fq_save(const char* name) {
    char d0[1024], d2[1024], s0[1024], s2[1024];
    TEST_PATHF(d0, "%s/%s0", ray_test_tmp(CS_TMP), name); TEST_PATHF(s0, "%s.sym", d0);
    TEST_PATHF(d2, "%s/%s2", ray_test_tmp(CS_TMP), name); TEST_PATHF(s2, "%s.sym", d2);
    ray_t* t = fq_table();
    bool ok = ray_splay_save_mode(t, d0, s0, RAY_COMPRESS_OFF) == RAY_OK &&
              ray_splay_save_mode(t, d2, s2, RAY_COMPRESS_ON) == RAY_OK;
    ray_release(t);
    return ok;
}

static ray_t* fq_run(const char* name, int gen, const char* where, const char* tail) {
    char q[2048];
    TEST_PATHF(q, "(select {i:i v:v d:d from: (.db.splayed.get \"%s/%s%d\" \"%s/%s%d.sym\") where: %s %s})",
             ray_test_tmp(CS_TMP), name, gen, ray_test_tmp(CS_TMP), name, gen, where, tail);
    return ray_eval_str(q);
}

/* Same columns, same bytes (SYM is not projected: row ids pin the rows). */
static bool fq_same(ray_t* a, ray_t* b, int64_t want_rows) {
    if (!a || !b || RAY_IS_ERR(a) || RAY_IS_ERR(b)) return false;
    static const char* const cols[] = { "i", "v", "d" };
    for (int c = 0; c < 3; c++) {
        ray_t* x = ray_table_get_col(a, ray_sym_intern(cols[c], 1));
        ray_t* y = ray_table_get_col(b, ray_sym_intern(cols[c], 1));
        if (!x || !y || x->len != y->len || x->len != want_rows) return false;
        if (memcmp(ray_data(x), ray_data(y), (size_t)x->len * 8) != 0) return false;
    }
    return true;
}

/* Fused take and fused top-k, through select with take:, on generation 0
 * and generation 2: the fused path compiled the predicate on both (never
 * declined) and the full results are identical. */
static test_result_t test_fused_pred_bound(void) {
    TEST_ASSERT_TRUE(fq_save("fb"));
    static const char* const w[] = {
        "(== s 'beta)", "(!= s 'beta)", "(== s 'nowhere)", "(!= s 'nowhere)",
        "(in w [1 2 3])", "(like s \"alp*\")", "(like s \"*mm*\")",
        "(> v 5)", "(<= v 3)", "(== v 4)", "(!= v 4)", "(< d 2.0)", "(>= d 1.5)",
        "(and (== s 'alpha) (> v 5))",
    };
    static const char* const tails[] = { "take: 10", "desc: i take: 10" };
    for (size_t i = 0; i < sizeof w / sizeof *w; i++)
        for (int m = 0; m < 2; m++) {
            ray_fused_topk_counters_reset();
            ray_t* a = fq_run("fb", 0, w[i], tails[m]);
            ray_t* b = fq_run("fb", 2, w[i], tails[m]);
            uint64_t ran, dec; ray_fused_topk_counters(&ran, &dec);
            int64_t rows = (a && !RAY_IS_ERR(a)) ? ray_table_nrows(a) : -1;
            bool same = fq_same(a, b, rows);
            bool absent = strstr(w[i], "nowhere") && strstr(w[i], "==");
            bool ok = same && ran == 2 && dec == 0 && (absent ? rows == 0 : rows == 10);
            if (!ok) fprintf(stderr, "fused_pred_bound: %s %s rows=%lld same=%d ran=%llu declined=%llu\n",
                             w[i], tails[m], (long long)rows, same, (unsigned long long)ran, (unsigned long long)dec);
            if (a) ray_release(a);
            if (b) ray_release(b);
            TEST_ASSERT_TRUE(ok);
        }
    PASS();
}

/* The compiled predicate over bound encoded sources (no query-entry decode)
 * selects the same rows as over generation 0. */
static test_result_t test_fused_pred_enc_source(void) {
    TEST_ASSERT_TRUE(fq_save("fe"));
    static const char* const w[] = {
        "(== s 'beta)", "(!= s 'nowhere)", "(in w [1 2 3])", "(like s \"alp*\")",
        "(> v 5)", "(== v 4)", "(< d 2.0)", "(and (== s 'alpha) (> v 5))",
    };
    ray_t* t0 = ray_read_splayed(ray_test_tmp(CS_TMP "/fe0"), ray_test_tmp(CS_TMP "/fe0.sym"));
    ray_t* t2 = ray_read_splayed(ray_test_tmp(CS_TMP "/fe2"), ray_test_tmp(CS_TMP "/fe2.sym"));
    TEST_ASSERT_TRUE(t0 && t2);
    ray_enc_counters_reset();
    for (size_t i = 0; i < sizeof w / sizeof *w; i++) {
        uint8_t* bits[2] = { ray_alloc_raw(FQ_N + 64), ray_alloc_raw(FQ_N + 64) };
        ray_t* tb[2] = { t0, t2 };
        int rc[2] = { 0, 0 };
        bool rerr = false;
        for (int g = 0; g < 2; g++) {
            ray_graph_t* gr = ray_graph_new(tb[g]);
            ray_t* e = ray_parse(w[i]);
            ray_op_t* dag = compile_expr_dag(gr, e);
            fp_pred_t p; ray_t* err = NULL;
            rc[g] = dag ? fp_compile_pred(gr, dag, tb[g], &p, &err) : -1;
            if (err) { ray_error_free(err); rc[g] = -2; }
            memset(bits[g], 0, FQ_N + 64);
            if (rc[g] == 0) {                  /* encoded children read by range */
                fp_scratch_t sc; fp_scratch_init(&sc);
                for (int64_t st = 0; st < FQ_N && !rerr; st += 1024) {
                    ray_t* ee = fp_eval_pred_rs(&p, st, st + 1024 < FQ_N ? st + 1024 : FQ_N, bits[g] + st, &sc);
                    if (ee) { ray_error_free(ee); rerr = true; }
                }
                fp_scratch_free(&sc);
                fp_pred_cleanup(&p);
            }
            ray_release(e);
            ray_graph_free(gr);
        }
        bool same = rc[0] == 0 && rc[1] == 0 && !rerr && memcmp(bits[0], bits[1], FQ_N) == 0;
        bool any = false;
        for (int r = 0; r < FQ_N; r++) if (bits[0][r]) { any = true; break; }
        ray_free_raw(bits[0]); ray_free_raw(bits[1]);
        if (!same || !any) fprintf(stderr, "fused_pred_enc_source: %s rc=%d,%d any=%d\n", w[i], rc[0], rc[1], any);
        if (!(same && any)) { ray_release(t0); ray_release(t2); }
        TEST_ASSERT_TRUE(same && any);
    }
    ray_release(t0); ray_release(t2);
    PASS();
}

/* A bind failure reaches the query as its error; a bound encoded column
 * compiles without a decode (a failed range read is the scan's error,
 * scanrange/topk_take_error); a decline stays a decline. */
static test_result_t test_fused_pred_bind_failure(void) {
    TEST_ASSERT_TRUE(fq_save("ff"));
    ray_fused_topk_counters_reset();
    ray_graph_bind_test_fail_alloc(1);
    ray_t* r = fq_run("ff", 0, "(> v 5)", "take: 10");
    ray_graph_bind_test_fail_alloc(0);
    bool is_err = r && RAY_IS_ERR(r);
    bool code_ok = is_err && strcmp(ray_err_code(r), "oom") == 0;
    bool msg_ok = is_err && ray_error_msg() && strstr(ray_error_msg(), "column bind");
    if (is_err) ray_error_free(r); else if (r) ray_release(r);
    TEST_ASSERT_TRUE(is_err && code_ok && msg_ok);
    /* the same through the top-k executor */
    ray_graph_bind_test_fail_alloc(1);
    r = fq_run("ff", 0, "(> v 5)", "desc: i take: 10");
    ray_graph_bind_test_fail_alloc(0);
    is_err = r && RAY_IS_ERR(r);
    if (is_err) ray_error_free(r); else if (r) ray_release(r);
    TEST_ASSERT_TRUE(is_err);
    /* after the injection the query answers normally */
    r = fq_run("ff", 0, "(> v 5)", "take: 10");
    bool ok = r && !RAY_IS_ERR(r) && ray_table_nrows(r) == 10;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    TEST_ASSERT_TRUE(ok);

    /* a bound encoded column: compiling decodes nothing (the child reads by
     * range), so an injected decode failure is not reached */
    ray_t* t2 = ray_read_splayed(ray_test_tmp(CS_TMP "/ff2"), ray_test_tmp(CS_TMP "/ff2.sym"));
    TEST_ASSERT_TRUE(t2 && !RAY_IS_ERR(t2));
    ray_graph_t* gr = ray_graph_new(t2);
    ray_op_t* dag = ray_gt(gr, ray_scan(gr, "v"), ray_const_i64(gr, 5));   /* no column lookup: nothing decoded yet */
    fp_pred_t p; ray_t* err = NULL;
    ray_enccol_test_fail_alloc(1);
    int rc = dag ? fp_compile_pred(gr, dag, t2, &p, &err) : -1;
    bool compiled = rc == 0 && !err && p.n_children == 1 && p.children[0].enc;
    ray_enccol_test_fail_alloc(0);
    if (rc == 0) fp_pred_cleanup(&p);
    if (err) ray_error_free(err);
    ray_graph_free(gr);
    ray_t* e;
    /* an unsupported leaf declines without an error */
    gr = ray_graph_new(t2);
    e = ray_parse("(== nosuchcol 1)");
    dag = compile_expr_dag(gr, e);
    err = NULL;
    int rc2 = dag ? fp_compile_pred(gr, dag, t2, &p, &err) : -1;
    bool decline = rc2 != 0 && err == NULL;
    if (rc2 == 0) fp_pred_cleanup(&p);
    ray_release(e);
    ray_graph_free(gr);
    ray_release(t2);
    TEST_ASSERT_TRUE(compiled);
    TEST_ASSERT_TRUE(decline);
    PASS();
}

/* ---- Task 20: expression, aggregate and top-k compilation from bound sources ----
 *
 * Query-level checks go through select, which still decodes at its entry
 * (transitional: Tasks 30-32 remove it), so select sees plain columns.  The
 * direct-compile checks below bind a table read from generation-2 files (its
 * slots are RAY_ENCCOL), which is where the converted sites read encoded
 * sources. */

/* Same formatted output. */
static bool cp_fmt_same(ray_t* x, ray_t* y) {
    if (!x || !y || RAY_IS_ERR(x) || RAY_IS_ERR(y)) return false;
    ray_t* fx = ray_fmt(x, 0); ray_t* fy = ray_fmt(y, 0);
    bool same = fx && fy && ray_str_len(fx) == ray_str_len(fy) &&
                memcmp(ray_str_ptr(fx), ray_str_ptr(fy), ray_str_len(fx)) == 0;
    if (fx) ray_release(fx);
    if (fy) ray_release(fy);
    return same;
}

/* An injected bind failure arrives as the oom "column bind" error. */
static bool cp_is_bind_error(ray_t* r) {
    if (!r || !RAY_IS_ERR(r)) return false;
    bool ok = strcmp(ray_err_code(r), "oom") == 0 && ray_error_msg() && strstr(ray_error_msg(), "column bind");
    return ok;
}

/* Brief: group-by with sum / avg over an expression and top-k over a
 * generation-2 table equal the generation-0 answers.  The compiled paths
 * ran (expression compiles counted, fused top-k executions counted). */
static test_result_t test_compile_paths_bound(void) {
    TEST_ASSERT_STR_EQ(ev_code("(set t (table ['k 'v 'w] (list (take [1 2 3] 3000) (til 3000) (* 2 (til 3000)))))"), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/cp2\" t {compress: true})")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/cp0\" t {compress: false})")), "");
    static const char* const q[] = {
        "(select {s: (sum (+ v w)) a: (avg (* 3 v)) from: (.db.splayed.get \"%s\") by: k})",
        "(select {from: (.db.splayed.get \"%s\") where: (> v 10) desc: v take: 5})",
        "(select {from: (.db.splayed.get \"%s\") where: (< w 100) take: 3})",
        NULL,
    };
    for (int i = 0; q[i]; i++) {
        char a2[1024], a0[1024];
        TEST_PATHF(a2, q[i], ray_test_tmp(CS_TMP "/cp2"));
        TEST_PATHF(a0, q[i], ray_test_tmp(CS_TMP "/cp0"));
        uint64_t ok0 = ray_expr_compile_ok, ran0, dec0, ran1, dec1;
        ray_fused_topk_counters(&ran0, &dec0);
        ray_t* x = ray_eval_str(a2); ray_t* y = ray_eval_str(a0);
        ray_fused_topk_counters(&ran1, &dec1);
        TEST_ASSERT_FMT(x && y && !RAY_IS_ERR(x) && !RAY_IS_ERR(y), "query %d", i);
        TEST_ASSERT_FMT(cp_fmt_same(x, y), "query %d differs", i);
        if (i == 0) TEST_ASSERT_FMT(ray_expr_compile_ok >= ok0 + 2, "query %d: expression compiled on both", i);
        else TEST_ASSERT_FMT(ran1 >= ran0 + 2, "query %d: fused top-k ran on both (ran %llu->%llu)", i,
                             (unsigned long long)ran0, (unsigned long long)ran1);
        ray_release(x); ray_release(y);
    }
    /* A failed bind anywhere in the group-by planners (expression inputs, the
     * linear / affine plans) is the query's error, never a silent fallback. */
    static const char* const qb[] = {
        "(select {s: (sum (+ v w)) a: (avg (* 3 v)) from: (.db.splayed.get \"%s\") by: k})",
        "(select {s: (sum (+ (* 2 v) w)) from: (.db.splayed.get \"%s\")})",
        "(select {s: (sum (+ v 1)) a: (avg (- w 2)) from: (.db.splayed.get \"%s\") by: k})",
        NULL,
    };
    for (int i = 0; qb[i]; i++) {
        char a0[1024];
        TEST_PATHF(a0, qb[i], ray_test_tmp(CS_TMP "/cp0"));
        int n = 1;
        for (; n < 20; n++) {
            ray_graph_bind_test_fail_alloc(n);
            ray_t* r = ray_eval_str(a0);
            ray_graph_bind_test_fail_alloc(0);
            bool is_err = r && RAY_IS_ERR(r);
            bool be = cp_is_bind_error(r);
            if (is_err) ray_error_free(r); else if (r) ray_release(r);
            if (!is_err) break;
            TEST_ASSERT_FMT(be, "query %d bind %d: not the bind error", i, n);
        }
        /* v and w, each failing in turn, and the group key k (P2 Task 13:
         * the v2 engine binds its keys) */
        TEST_ASSERT_FMT(n - 1 == (i == 1 ? 2 : 3), "query %d: %d binds", i, n - 1);
    }
    PASS();
}


static ray_t* cp_tiny(int64_t base) {
    ray_t* t = ray_table_new(1);
    ray_t* c = ray_vec_new(RAY_I64, 4); c->len = 4;
    for (int i = 0; i < 4; i++) ((int64_t*)ray_data(c))[i] = base + i;
    t = ray_table_add_col(t, ray_sym_intern("a", 1), c);
    ray_release(c);
    return t;
}

/* A released temporary table's address is reused by another table with other
 * columns: the bind must not return the first table's column.  Tables of the
 * same shape are built until the allocator hands back the freed address. */
static test_result_t test_bind_address_reuse(void) {
    int64_t sa = ray_sym_intern("a", 1);
    ray_t* t1 = cp_tiny(0);
    ray_t* host = cp_tiny(500);
    ray_graph_t* g = ray_graph_new(host);
    ray_t* err = NULL;
    ray_col_src_t* s1 = ray_graph_bind_col(g, t1, sa, &err);
    TEST_ASSERT_TRUE(s1 && !err);
    ray_t* o1 = s1->obj;
    ray_t* addr1 = t1;
    ray_release(t1);                         /* released without ray_graph_unbind_table */
    ray_t* pile[256]; int np = 0;
    ray_t* t2 = NULL;
    while (np < 256 && !t2) {
        pile[np] = cp_tiny(100);
        if (pile[np] == addr1) t2 = pile[np];
        np++;
    }
    TEST_ASSERT_TRUE(t2 != NULL);            /* the allocator reused the address */
    ray_col_src_t* s2 = ray_graph_bind_col(g, t2, sa, &err);
    TEST_ASSERT_TRUE(s2 && !err && s2 != s1 && s2->obj != o1);
    ray_t* plain = NULL;
    TEST_ASSERT_NULL(ray_col_src_plain(s2, &plain));
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(plain))[0], 100);
    for (int i = 0; i < np; i++) ray_release(pile[i]);
    ray_graph_free(g);
    ray_release(host);
    PASS();
}

/* Binds of a released temporary are dropped by ray_graph_unbind_table: the
 * column memory goes back with the table, and a gen-0 group-by over an
 * expression drops the binds of its synthetic sub-table with unchanged results. */
static test_result_t test_unbind_releases_temporaries(void) {
    int64_t sa = ray_sym_intern("a", 1);
    enum { N = 1 << 17 };
    ray_t* host = cp_tiny(0);
    ray_graph_t* g = ray_graph_new(host);
    ray_mem_stats_t m0, m1, m2;
    ray_err_t dummy = RAY_OK; (void)dummy;
    ray_t* err = NULL;
    ray_mem_stats(&m0);
    /* unbound before the release: the column memory goes back with the table */
    ray_t* big = ray_vec_new(RAY_I64, N); big->len = N;
    ray_t* t = ray_table_new(1);
    t = ray_table_add_col(t, sa, big);
    ray_release(big);
    TEST_ASSERT_TRUE(ray_graph_bind_col(g, t, sa, &err) && !err);
    TEST_ASSERT_EQ_I(ray_graph_binds_count(g), 1);
    ray_graph_unbind_table(g, t);
    TEST_ASSERT_EQ_I(ray_graph_binds_count(g), 0);
    ray_release(t);
    ray_mem_stats(&m1);
    TEST_ASSERT_TRUE(m1.bytes_allocated < m0.bytes_allocated + 4096);
    /* released without unbinding: the bind keeps the column */
    big = ray_vec_new(RAY_I64, N); big->len = N;
    t = ray_table_new(1);
    t = ray_table_add_col(t, sa, big);
    ray_release(big);
    TEST_ASSERT_TRUE(ray_graph_bind_col(g, t, sa, &err) && !err);
    ray_release(t);
    ray_mem_stats(&m2);
    TEST_ASSERT_TRUE(m2.bytes_allocated >= m0.bytes_allocated + (size_t)N * 8);
    ray_graph_free(g);
    ray_release(host);

    /* gen-0 group-by over an expression: the sub-table's binds are dropped */
    TEST_ASSERT_STR_EQ(ev_code("(set T (table ['k 'v 'w] (list (take [1 2 3] 200000) (til 200000) (* 2 (til 200000)))))"), "");
    const char* q = "(select {s: (sum (+ v w)) a: (avg (* 3 v)) from: T by: k})";
    uint64_t d0 = ray_graph_binds_dropped();
    ray_t* r = ray_eval_str(q);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    TEST_ASSERT_TRUE(ray_graph_binds_dropped() > d0);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 3);
    ray_t* s = ray_table_get_col(r, ray_sym_intern("s", 1));
    int64_t tot = 0;
    for (int i = 0; i < 3; i++) tot += ((int64_t*)ray_data(s))[i];
    TEST_ASSERT_EQ_I(tot, 3 * ((int64_t)199999 * 200000 / 2));                       /* sum of v + w = 3 * v */
    ray_release(r);

    /* gen-0 IF projection: each branch runs over its rows' compacted
     * sub-table, whose binds are dropped with it; the memory is back after
     * the query */
    ray_mem_stats(&m0);
    d0 = ray_graph_binds_dropped();
    r = ray_eval_str("(select {x: (if (> v 100000) (+ v w) (- v w)) from: T})");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    TEST_ASSERT_TRUE(ray_graph_binds_dropped() >= d0 + 2);                         /* both branches */
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 200000);
    ray_t* x = ray_table_get_col(r, ray_sym_intern("x", 1));
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(x))[7], -7);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(x))[150000], 450000);
    ray_release(r);
    ray_mem_stats(&m1);
    TEST_ASSERT_TRUE(m1.bytes_allocated < m0.bytes_allocated + 65536);
    PASS();
}

/* The compile fixture: CP_N rows saved at generation 0 and 2 under
 * CS_TMP "/cp0g" and "/cp2g".  Group keys k0 (4 dense), k1 (4 sparse),
 * k2 (8192 dense), k4 (all distinct); null-free I64 a, b; null-free F64 f,
 * g with exactly representable sums; I64 v and SYM x with nulls; SYM y
 * without. */
enum { CP_N = 70000 };
static ray_t* cp_table(void) {
    ray_t* t = ray_table_new(11);
    ray_t* c[11];
    int8_t ty[11] = { RAY_I64, RAY_I64, RAY_I64, RAY_I64, RAY_I64, RAY_I64, RAY_F64, RAY_F64, RAY_I64, RAY_SYM, RAY_SYM };
    static const char* const nm[11] = { "k0", "k1", "k2", "k4", "a", "b", "f", "g", "v", "x", "y" };
    for (int j = 0; j < 11; j++) {
        c[j] = ty[j] == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, CP_N) : ray_vec_new(ty[j], CP_N);
        c[j]->len = CP_N;
    }
    const char* ys[4] = { "ya", "yb", "yc", "yd" };
    const char* xs[3] = { "xa", "xb", "xc" };
    for (int64_t i = 0; i < CP_N; i++) {
        ((int64_t*)ray_data(c[0]))[i] = i % 4;
        ((int64_t*)ray_data(c[1]))[i] = (i % 4) * 1000000;
        ((int64_t*)ray_data(c[2]))[i] = i % 8192;
        ((int64_t*)ray_data(c[3]))[i] = i * 1000000;
        ((int64_t*)ray_data(c[4]))[i] = i % 1000;
        ((int64_t*)ray_data(c[5]))[i] = (i * 7) % 1000;
        ((double*)ray_data(c[6]))[i] = (double)(i % 64) * 0.5;
        ((double*)ray_data(c[7]))[i] = (double)(i % 32) * 0.25;
        ((int64_t*)ray_data(c[8]))[i] = i % 17;
        ((int64_t*)ray_data(c[9]))[i] = ray_sym_intern(xs[i % 3], 2);
        ((int64_t*)ray_data(c[10]))[i] = ray_sym_intern(ys[i % 4], 2);
    }
    for (int64_t i = 0; i < CP_N; i += 9) { ray_vec_set_null(c[8], i, true); ray_vec_set_null(c[9], i, true); }
    for (int j = 0; j < 11; j++) { t = ray_table_add_col(t, ray_sym_intern(nm[j], strlen(nm[j])), c[j]); ray_release(c[j]); }
    return t;
}

static bool cp_save(void) {
    ray_t* t = cp_table();
    bool ok = ray_splay_save_mode(t, ray_test_tmp(CS_TMP "/cp0g"), ray_test_tmp(CS_TMP "/cp0g.sym"), RAY_COMPRESS_OFF) == RAY_OK &&
              ray_splay_save_mode(t, ray_test_tmp(CS_TMP "/cp2g"), ray_test_tmp(CS_TMP "/cp2g.sym"), RAY_COMPRESS_ON) == RAY_OK;
    ray_release(t);
    return ok;
}

static ray_t* cp_read(int gen) {
    return gen == 2 ? ray_read_splayed(ray_test_tmp(CS_TMP "/cp2g"), ray_test_tmp(CS_TMP "/cp2g.sym"))
                    : ray_read_splayed(ray_test_tmp(CS_TMP "/cp0g"), ray_test_tmp(CS_TMP "/cp0g.sym"));
}

static ray_op_t* cp_dag(ray_graph_t* g, const char* src, ray_t** e) {
    *e = ray_parse(src);
    return *e ? compile_expr_dag(g, *e) : NULL;
}

/* The three sum/avg planners over bound sources, generation 0 and 2: the
 * plans read the right data, decline exactly as before, decode nothing on a
 * decline, and report bind and plain failures through their error out. */
static test_result_t test_try_plans_bound(void) {
    TEST_ASSERT_TRUE(cp_save());
    for (int gen = 0; gen <= 2; gen += 2) {
        ray_t* t = cp_read(gen);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        TEST_ASSERT_EQ_I(ray_table_get_col_enc(t, ray_sym_intern("a", 1)) != NULL, gen == 2);
        /* The DAG is built over the table itself: column presence is read from
         * metadata, so building it decodes nothing (asserted below). */
        ray_graph_t* gr = ray_graph_new(t);
        ray_t *e1, *e2, *e3, *e4, *e5, *e6, *e7, *e8;
        ray_t* err = NULL;

        /* a decline decodes nothing: a nullable term, int x int, an unknown column */
        agg_linear_t lin; agg_prod_t prod; agg_affine_t aff; ray_t* vec = NULL;
        ray_enc_counters_reset();
        ray_op_t* d_null = cp_dag(gr, "(+ (* 2 b) v)", &e1);
        ray_op_t* d_ii   = cp_dag(gr, "(* a b)", &e2);
        ray_op_t* d_fv   = cp_dag(gr, "(* f v)", &e3);
        ray_op_t* d_lin = cp_dag(gr, "(+ (+ (* 2 b) a) 7)", &e4);
        ray_op_t* d_fg = cp_dag(gr, "(* f g)", &e5);
        ray_op_t* d_fa = cp_dag(gr, "(* f a)", &e6);
        ray_op_t* d_af = cp_dag(gr, "(- f 1.5)", &e7);
        ray_op_t* d_ai = cp_dag(gr, "(+ a 5)", &e8);
        TEST_ASSERT_TRUE(d_null && d_ii && d_fv && d_lin && d_fg && d_fa && d_af && d_ai);
        ray_enc_counters_t kb; ray_enc_counters_get(&kb);
        TEST_ASSERT_EQ_U(kb.materialized, 0);               /* DAG construction decodes nothing */
        ray_enc_counters_reset();
        TEST_ASSERT_FALSE(try_linear_sumavg_input_i64(gr, t, d_null, false, false, &lin, &err)); TEST_ASSERT_NULL(err);
        TEST_ASSERT_FALSE(try_prod_sumavg_input_f64(gr, t, d_ii, &prod, &err));    TEST_ASSERT_NULL(err);
        TEST_ASSERT_FALSE(try_prod_sumavg_input_f64(gr, t, d_fv, &prod, &err));    TEST_ASSERT_NULL(err);
        ray_enc_counters_t k; ray_enc_counters_get(&k);
        TEST_ASSERT_EQ_U(k.materialized, 0);
        TEST_ASSERT_TRUE(ray_graph_binds_count(gr) >= 3);

        if (gen == 2) {
            /* P2 Task 10: the linear and product plans read whole-column
             * pointers, so encoded terms not yet materialized decline them
             * (a shape decline: *err NULL, nothing decoded); the affine plan
             * hands back the encoded object for the caller to bind. */
            TEST_ASSERT_FALSE(try_linear_sumavg_input_i64(gr, t, d_lin, false, false, &lin, &err)); TEST_ASSERT_NULL(err);
            TEST_ASSERT_FALSE(try_prod_sumavg_input_f64(gr, t, d_fg, &prod, &err));   TEST_ASSERT_NULL(err);
            TEST_ASSERT_FALSE(try_prod_sumavg_input_f64(gr, t, d_fa, &prod, &err));   TEST_ASSERT_NULL(err);
            memset(&aff, 0, sizeof aff);
            TEST_ASSERT_TRUE(d_af && try_affine_sumavg_input(gr, t, d_af, false, false, &vec, &aff, &err));
            TEST_ASSERT_NULL(err);
            TEST_ASSERT_TRUE(aff.enabled && aff.bias_f64 == -1.5 && vec && vec->type == RAY_ENCCOL);
            TEST_ASSERT_TRUE(vec == ray_table_get_col_enc(t, ray_sym_intern("f", 1)));
            memset(&aff, 0, sizeof aff);
            TEST_ASSERT_TRUE(d_ai && try_affine_sumavg_input(gr, t, d_ai, false, false, &vec, &aff, &err));
            TEST_ASSERT_TRUE(aff.enabled && aff.bias_i64 == 5 && vec->type == RAY_ENCCOL);
            ray_enc_counters_get(&k); TEST_ASSERT_EQ_U(k.materialized, 0);
            /* a published materialization is a ready column: the plans take it */
            ray_t* fa = ray_table_col(t, ray_sym_intern("a", 1));
            ray_t* fb = ray_table_col(t, ray_sym_intern("b", 1));
            TEST_ASSERT_TRUE(fa && !RAY_IS_ERR(fa) && fb && !RAY_IS_ERR(fb));
            TEST_ASSERT_TRUE(try_linear_sumavg_input_i64(gr, t, d_lin, false, false, &lin, &err));
            TEST_ASSERT_TRUE(lin.term_ptrs[0] == ray_data(fb) || lin.term_ptrs[0] == ray_data(fa));
            ray_t* ff = ray_table_col(t, ray_sym_intern("f", 1));
            ray_t* fg = ray_table_col(t, ray_sym_intern("g", 1));
            TEST_ASSERT_TRUE(ff && !RAY_IS_ERR(ff) && fg && !RAY_IS_ERR(fg));
            TEST_ASSERT_TRUE(try_prod_sumavg_input_f64(gr, t, d_fg, &prod, &err)); TEST_ASSERT_NULL(err);
            TEST_ASSERT_TRUE(prod.pa == ray_data(ff) && prod.pb == ray_data(fg));
            memset(&aff, 0, sizeof aff);
            TEST_ASSERT_TRUE(try_affine_sumavg_input(gr, t, d_af, false, false, &vec, &aff, &err)); TEST_ASSERT_NULL(err);
            TEST_ASSERT_TRUE(vec == ff && vec->type == RAY_F64 && aff.bias_f64 == -1.5);
            memset(&aff, 0, sizeof aff);
            TEST_ASSERT_TRUE(try_affine_sumavg_input(gr, t, d_ai, false, false, &vec, &aff, &err));
            TEST_ASSERT_TRUE(vec == fa && vec->type == RAY_I64 && ((const int64_t*)ray_data(vec))[1234] == 234);
        } else {
            /* linear: 2 * b + a + 7 */
            TEST_ASSERT_TRUE(d_lin && try_linear_sumavg_input_i64(gr, t, d_lin, false, false, &lin, &err));
            TEST_ASSERT_NULL(err);
            TEST_ASSERT_TRUE(lin.enabled && lin.n_terms == 2 && lin.bias_i64 == 7);
            for (int64_t i = 0; i < CP_N; i += 997) {
                int64_t sum = lin.bias_i64;
                for (uint8_t j = 0; j < lin.n_terms; j++) sum += lin.coeff_i64[j] * ((const int64_t*)lin.term_ptrs[j])[i];
                TEST_ASSERT_EQ_I(sum, 2 * ((i * 7) % 1000) + (i % 1000) + 7);
            }
            /* product: f * g (F64 x F64) and f * a (F64 x I64) */
            TEST_ASSERT_TRUE(d_fg && try_prod_sumavg_input_f64(gr, t, d_fg, &prod, &err));
            TEST_ASSERT_NULL(err);
            TEST_ASSERT_TRUE(prod.enabled && prod.ta == RAY_F64 && prod.tb == RAY_F64);
            for (int64_t i = 0; i < CP_N; i += 997)
                TEST_ASSERT_TRUE(((const double*)prod.pa)[i] * ((const double*)prod.pb)[i] == (double)(i % 64) * 0.5 * ((double)(i % 32) * 0.25));
            TEST_ASSERT_TRUE(d_fa && try_prod_sumavg_input_f64(gr, t, d_fa, &prod, &err));
            TEST_ASSERT_TRUE(prod.ta == RAY_F64 && prod.tb == RAY_I64);
            /* affine: f - 1.5, a + 5 */
            memset(&aff, 0, sizeof aff);
            TEST_ASSERT_TRUE(d_af && try_affine_sumavg_input(gr, t, d_af, false, false, &vec, &aff, &err));
            TEST_ASSERT_NULL(err);
            TEST_ASSERT_TRUE(aff.enabled && aff.bias_f64 == -1.5 && vec && vec->type == RAY_F64 && vec->len == CP_N);
            TEST_ASSERT_TRUE(((const double*)ray_data(vec))[5] == 2.5);
            memset(&aff, 0, sizeof aff);
            TEST_ASSERT_TRUE(d_ai && try_affine_sumavg_input(gr, t, d_ai, false, false, &vec, &aff, &err));
            TEST_ASSERT_TRUE(aff.enabled && aff.bias_i64 == 5 && vec->type == RAY_I64 && ((const int64_t*)ray_data(vec))[1234] == 234);
        }

        ray_release(e1); ray_release(e2); ray_release(e3); ray_release(e4);
        ray_release(e5); ray_release(e6); ray_release(e7); ray_release(e8);
        ray_graph_free(gr);
        ray_release(t);

        /* a failed bind is the planner's error, not a decline */
        t = cp_read(gen);
        gr = ray_graph_new(t);
        ray_op_t* dl = cp_dag(gr, "(+ (* 2 b) a)", &e1);
        ray_op_t* dp = cp_dag(gr, "(* f g)", &e2);
        ray_op_t* da = cp_dag(gr, "(- f 1.5)", &e3);
        TEST_ASSERT_TRUE(dl && dp && da);
        ray_graph_bind_test_fail_alloc(1);
        bool r = try_linear_sumavg_input_i64(gr, t, dl, false, false, &lin, &err);
        ray_graph_bind_test_fail_alloc(0);
        bool bind_err = !r && cp_is_bind_error(err);
        if (err) ray_error_free(err);
        err = NULL;
        ray_graph_bind_test_fail_alloc(1);
        r = try_prod_sumavg_input_f64(gr, t, dp, &prod, &err);
        ray_graph_bind_test_fail_alloc(0);
        bool bind_err2 = !r && cp_is_bind_error(err);
        if (err) ray_error_free(err);
        err = NULL;
        ray_graph_bind_test_fail_alloc(1);
        r = try_affine_sumavg_input(gr, t, da, false, false, &vec, &aff, &err);
        ray_graph_bind_test_fail_alloc(0);
        bool bind_err3 = !r && cp_is_bind_error(err);
        if (err) ray_error_free(err);
        err = NULL;
        TEST_ASSERT_TRUE(bind_err && bind_err2 && bind_err3);
        /* a failed materialization of a bound encoded column: the plans
         * no longer request one (P2 Task 10: they decline, or hand back the
         * encoded object), so the failure never fires */
        if (gen == 2) {
            ray_enccol_test_fail_alloc(1);
            r = try_linear_sumavg_input_i64(gr, t, dl, false, false, &lin, &err);
            ray_enccol_test_fail_alloc(0);
            bool plain_err = !r && err && RAY_IS_ERR(err);
            if (err) ray_error_free(err);
            err = NULL;
            ray_enccol_test_fail_alloc(1);
            r = try_prod_sumavg_input_f64(gr, t, dp, &prod, &err);
            ray_enccol_test_fail_alloc(0);
            bool plain_err2 = !r && err && RAY_IS_ERR(err);
            if (err) ray_error_free(err);
            err = NULL;
            ray_enccol_test_fail_alloc(1);
            memset(&aff, 0, sizeof aff);
            r = try_affine_sumavg_input(gr, t, da, false, false, &vec, &aff, &err);
            ray_enccol_test_fail_alloc(0);
            bool plain_err3 = !r && err && RAY_IS_ERR(err);
            if (err) ray_error_free(err);
            TEST_ASSERT_TRUE(!plain_err && !plain_err2 && !plain_err3);
        }
        ray_release(e1); ray_release(e2); ray_release(e3);
        ray_graph_free(gr);
        ray_release(t);
    }
    PASS();
}

/* Run `body` with the nth bind failing, n = 1, 2, ...: every failure before
 * the first success must be the bind error (never a decline or a silently
 * different answer); returns how many binds the body makes. */
typedef ray_t* (*cp_body_fn)(void* ctx);
static int cp_bind_sweep(cp_body_fn body, void* ctx, bool* all_errors) {
    *all_errors = true;
    int n = 1;
    for (; n < 40; n++) {
        ray_graph_bind_test_fail_alloc(n);
        ray_t* r = body(ctx);
        ray_graph_bind_test_fail_alloc(0);
        bool is_err = r && RAY_IS_ERR(r);
        bool bind_err = cp_is_bind_error(r);
        if (is_err) ray_error_free(r); else if (r) ray_release(r);
        if (!is_err) break;
        if (!bind_err) *all_errors = false;
    }
    return n - 1;
}

typedef struct { ray_t* t; const char* src; } cp_expr_ctx_t;
static ray_t* cp_expr_body(void* c) {
    cp_expr_ctx_t* x = c;
    ray_graph_t* g = ray_graph_new(x->t);
    ray_t* e = ray_parse(x->src);
    ray_op_t* dag = compile_expr_dag(g, e);
    ray_t* r = dag ? ray_execute(g, dag) : NULL;
    if (r && ray_is_lazy(r)) r = ray_lazy_materialize(r);
    ray_release(e);
    ray_graph_free(g);
    return r;
}

/* expr_compile over bound sources: the scan arm decides from the source
 * (generation 0 and 2 alike), the registers carry their source, and the
 * three execution routes (root compile, per-node fusion, predicate to
 * selection) answer identically and propagate a failed bind. */
static test_result_t test_expr_compile_bound(void) {
    TEST_ASSERT_TRUE(cp_save());
    ray_t* res[2][3] = {{ NULL }};
    bool nullable[2][3];
    for (int gi = 0; gi < 2; gi++) {
        int gen = gi * 2;
        ray_t* t = cp_read(gen);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        ray_graph_t* gr = ray_graph_new(t);
        ray_t *e3, *e4, *e5;
        ray_t* err = NULL;
        ray_expr_t ex;
        static const char* const srcs[3] = { "(+ (* a 3) b)", "(+ v 1)", "(+ a 1)" };
        for (int s = 0; s < 3; s++) {
            ray_t* e;
            ray_op_t* d = cp_dag(gr, srcs[s], &e);
            TEST_ASSERT_TRUE(d && expr_compile(gr, t, d, &ex, &err));
            TEST_ASSERT_NULL(err);
            nullable[gi][s] = false;
            bool src_set = false;
            for (int r = 0; r < ex.n_regs; r++) {
                if (ex.regs[r].kind != REG_SCAN) continue;
                if (ex.regs[r].nullable) nullable[gi][s] = true;
                /* the register reads a source bound on the graph: the
                 * registry's entry for one of the scanned columns (a hit,
                 * no new bind), encoded exactly at generation 2, where it
                 * is range-read (enc, no captured pointer) */
                src_set = false;
                static const char* const cn[3] = { "a", "b", "v" };
                for (int k = 0; k < 3 && !src_set; k++) {
                    uint32_t nb = ray_graph_binds_count(gr);
                    ray_col_src_t* bs = ray_graph_bind_col(gr, t, ray_sym_intern(cn[k], 1), &err);
                    /* a column this expression scans is already bound: a hit */
                    bool scanned = strstr(srcs[s], cn[k]) != NULL;
                    if (scanned) TEST_ASSERT_EQ_I(ray_graph_binds_count(gr), nb);
                    TEST_ASSERT_NULL(err);
                    if (!bs || !bs->obj || ex.regs[r].src != bs) continue;
                    if (gen == 2) {
                        src_set = bs->obj->type == RAY_ENCCOL && ex.regs[r].enc && !ex.regs[r].data;
                    } else {
                        ray_t* plain = NULL;
                        if (ray_col_src_plain(bs, &plain) || !plain) continue;
                        src_set = bs->obj->type != RAY_ENCCOL && !ex.regs[r].enc &&
                                  ex.regs[r].data == ray_data(plain);
                    }
                }
                if (!src_set) break;
            }
            TEST_ASSERT_TRUE(src_set);
            res[gi][s] = expr_eval_full(&ex, CP_N);
            TEST_ASSERT_TRUE(res[gi][s] && !RAY_IS_ERR(res[gi][s]));
            ray_release(e);
        }
        /* a: no nulls; v: nulls (the directory count at generation 2) */
        TEST_ASSERT_FALSE(nullable[gi][0]);
        TEST_ASSERT_TRUE(nullable[gi][1]);
        TEST_ASSERT_FALSE(nullable[gi][2]);

        /* SYM columns read from files resolve over the file's domain: both
         * generations bail on the bound source's domain when the fused
         * program would read the raw ids as values; EQ / NE against a
         * constant compiles, the constant translated into the domain (P3
         * Task 4) */
        uint64_t nb = ray_expr_bail_counts[EXPR_BAIL_SYM_DOMAIN];
        ray_op_t* dx = ray_isnull(gr, ray_scan(gr, "x"));
        TEST_ASSERT_FALSE(expr_compile(gr, t, dx, &ex, &err));
        TEST_ASSERT_NULL(err);
        ray_op_t* dy = ray_eq(gr, ray_scan(gr, "y"), ray_const_str(gr, "yb", 2));
        TEST_ASSERT_TRUE(expr_compile(gr, t, dy, &ex, &err));
        TEST_ASSERT_NULL(err);
        ray_op_t* dw = ray_lt(gr, ray_scan(gr, "y"), ray_const_str(gr, "yb", 2));
        TEST_ASSERT_FALSE(expr_compile(gr, t, dw, &ex, &err));
        TEST_ASSERT_NULL(err);
        TEST_ASSERT_EQ_U(ray_expr_bail_counts[EXPR_BAIL_SYM_DOMAIN], nb + 2);
        ray_t *e1 = NULL;
        /* a partition key column and an unknown column are bails, not errors */
        ray_op_t* dz = cp_dag(gr, "(+ nosuch 1)", &e3);
        TEST_ASSERT_FALSE(dz && expr_compile(gr, t, dz, &ex, &err));
        TEST_ASSERT_NULL(err);
        ray_release(e3);

        /* the failure paths of the scan arm */
        ray_graph_free(gr);
        ray_release(t);
        t = cp_read(gen);
        gr = ray_graph_new(t);
        ray_op_t* d = cp_dag(gr, "(+ a b)", &e4);
        ray_graph_bind_test_fail_alloc(1);
        bool r = expr_compile(gr, t, d, &ex, &err);
        ray_graph_bind_test_fail_alloc(0);
        TEST_ASSERT_TRUE(!r && cp_is_bind_error(err));
        ray_error_free(err); err = NULL;
        if (gen == 2) {
            /* P2: the scan arm no longer decodes (its registers are
             * range-read), so a failing decode allocation cannot fail the
             * compile; range-read failures are scanrange/expr_error's */
            ray_enccol_test_fail_alloc(1);
            ray_enc_counters_reset();
            r = expr_compile(gr, t, d, &ex, &err);
            ray_enccol_test_fail_alloc(0);
            TEST_ASSERT_TRUE(r && !err);
            ray_enc_counters_t kc; ray_enc_counters_get(&kc);
            TEST_ASSERT_EQ_U(kc.materialized, 0);
        }
        ray_release(e4);

        /* the predicate-to-selection route */
        ray_op_t* dp = cp_dag(gr, "(> a 500)", &e5);
        bool all_pass = false;
        ray_t* sel = exec_pred_to_selection(gr, dp, CP_N, &all_pass);
        TEST_ASSERT_TRUE(sel && !RAY_IS_ERR(sel));
        int64_t tp = ray_rowsel_meta(sel)->total_pass;
        ray_release(sel);
        TEST_ASSERT_EQ_I(tp, 70 * 499);                  /* a > 500 over 70 blocks of a = i % 1000 */
        ray_graph_free(gr);
        gr = ray_graph_new(t);             /* fresh graph: nothing bound yet */
        ray_graph_bind_test_fail_alloc(1);
        dp = cp_dag(gr, "(> a 500)", &e1);
        sel = exec_pred_to_selection(gr, dp, CP_N, &all_pass);
        ray_graph_bind_test_fail_alloc(0);
        TEST_ASSERT_TRUE(cp_is_bind_error(sel));
        ray_error_free(sel);
        ray_release(e1); ray_release(e5);
        ray_graph_free(gr);
        ray_release(t);
    }
    /* generation 0 and 2 expressions are the same values, nulls included */
    for (int s = 0; s < 3; s++) {
        TEST_ASSERT_TRUE(res[0][s]->len == res[1][s]->len && res[0][s]->type == res[1][s]->type);
        TEST_ASSERT_TRUE(memcmp(ray_data(res[0][s]), ray_data(res[1][s]), (size_t)res[0][s]->len * 8) == 0);
        TEST_ASSERT_EQ_I(nullable[0][s], nullable[1][s]);
        ray_release(res[0][s]); ray_release(res[1][s]);
    }

    /* the execution routes: root compile and per-node fusion (the root bails on
     * the nullable SYM, its subtree compiles) answer the same on both generations
     * and every failed bind is returned */
    static const char* const routes[2] = { "(+ a b)", "(+ (as 'I64 (nil? x)) (+ a b))" };
    for (int ri = 0; ri < 2; ri++) {
        ray_t* out[2] = { NULL, NULL };
        int nbinds[2] = { 0, 0 };
        for (int gi = 0; gi < 2; gi++) {
            ray_t* t = cp_read(gi * 2);
            cp_expr_ctx_t cx = { t, routes[ri] };
            uint64_t ok0 = ray_expr_compile_ok;
            out[gi] = cp_expr_body(&cx);
            TEST_ASSERT_TRUE(out[gi] && !RAY_IS_ERR(out[gi]));
            TEST_ASSERT_TRUE(ray_expr_compile_ok > ok0);                  /* the compile ran */
            bool all_err = false;
            nbinds[gi] = cp_bind_sweep(cp_expr_body, &cx, &all_err);
            TEST_ASSERT_TRUE(all_err);
            TEST_ASSERT_FMT(nbinds[gi] == (ri == 0 ? 2 : 3), "route %d: %d binds", ri, nbinds[gi]);   /* every bind of a clean run fails in turn */
            ray_release(t);
        }
        TEST_ASSERT_EQ_I(nbinds[0], nbinds[1]);
        TEST_ASSERT_TRUE(out[0]->len == out[1]->len);
        TEST_ASSERT_TRUE(memcmp(ray_data(out[0]), ray_data(out[1]), (size_t)out[0]->len * 8) == 0);
        ray_release(out[0]); ray_release(out[1]);
    }
    PASS();
}

typedef struct { ray_t* t; const char* key; uint16_t* ops; const char* const* cols; int na; } cp_group_ctx_t;
static ray_t* cp_group_body(void* c) {
    cp_group_ctx_t* x = c;
    ray_graph_t* g = ray_graph_new(x->t);
    ray_op_t* keys[1] = { ray_scan(g, x->key) };
    ray_op_t* ins[4];
    for (int i = 0; i < x->na; i++) ins[i] = ray_scan(g, x->cols[i]);
    ray_t* r = ray_execute(g, ray_group(g, keys, 1, x->ops, ins, (uint8_t)x->na));
    if (r && ray_is_lazy(r)) r = ray_lazy_materialize(r);
    ray_graph_free(g);
    return r;
}

typedef struct { int64_t key; int64_t row; } cp_krow_t;
static int cp_krow_cmp(const void* a, const void* b) {
    int64_t x = ((const cp_krow_t*)a)->key, y = ((const cp_krow_t*)b)->key;
    return x < y ? -1 : x > y;
}

/* Group results equal as maps from key to the 8-byte aggregate cells. */
static bool cp_groups_same(ray_t* x, ray_t* y, int64_t want_groups, int ncols) {
    if (!x || !y || RAY_IS_ERR(x) || RAY_IS_ERR(y)) return false;
    if (ray_table_nrows(x) != want_groups || ray_table_nrows(y) != want_groups) return false;
    cp_krow_t* kx = ray_alloc_raw((size_t)want_groups * sizeof *kx);
    cp_krow_t* ky = ray_alloc_raw((size_t)want_groups * sizeof *ky);
    bool ok = kx && ky;
    for (int64_t i = 0; ok && i < want_groups; i++) {
        kx[i] = (cp_krow_t){ ((const int64_t*)ray_data(ray_table_get_col_idx(x, 0)))[i], i };
        ky[i] = (cp_krow_t){ ((const int64_t*)ray_data(ray_table_get_col_idx(y, 0)))[i], i };
    }
    if (ok) {
        qsort(kx, (size_t)want_groups, sizeof *kx, cp_krow_cmp);
        qsort(ky, (size_t)want_groups, sizeof *ky, cp_krow_cmp);
        for (int64_t i = 0; ok && i < want_groups; i++) {
            if (kx[i].key != ky[i].key) { ok = false; break; }
            for (int c = 1; c <= ncols; c++) {
                const int64_t* cx = ray_data(ray_table_get_col_idx(x, c));
                const int64_t* cy = ray_data(ray_table_get_col_idx(y, c));
                if (cx[kx[i].row] != cy[ky[i].row]) { ok = false; break; }
            }
        }
    }
    ray_free_raw(kx); ray_free_raw(ky);
    return ok;
}

/* agg_desc_init, exercised through every parallel strategy that builds a
 * descriptor (dense, small-hash/table-stack, radix, shared sample, partition
 * payload) over bound sources: generation 0 and 2 answer the same, the route
 * is the expected one, and a failed bind of any value column is the
 * query's error. */
static test_result_t test_group_desc_bound(void) {
    TEST_ASSERT_TRUE(cp_save());
    uint32_t cores = ray_pool_total_workers(ray_pool_get());
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(2), RAY_OK);
    static uint16_t sum_avg[2] = { OP_SUM, OP_AVG };
    static uint16_t min_max[2] = { OP_MIN, OP_MAX };
    static const char* const cols_af[2] = { "a", "f" };
    static const struct { const char* key; uint16_t* ops; int64_t groups; agg_route_t route; } cases[] = {
        { "k0", sum_avg, 4,       AGG_ROUTE_V2_DENSE },
        { "k1", sum_avg, 4,       AGG_ROUTE_V2_TABLESTACK },
        { "k4", sum_avg, CP_N,    AGG_ROUTE_V2_RADIX },
        { "k2", sum_avg, 8192,    AGG_ROUTE_V2_DENSE },       /* partition payload estimate */
        { "k2", min_max, 8192,    AGG_ROUTE_V2_DENSE },       /* shared-state sample */
    };
    for (size_t c = 0; c < sizeof cases / sizeof *cases; c++) {
        ray_t* out[2] = { NULL, NULL };
        for (int gi = 0; gi < 2; gi++) {
            ray_t* t = cp_read(gi * 2);
            TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
            cp_group_ctx_t cx = { t, cases[c].key, cases[c].ops, cols_af, 2 };
            agg_route_reset();
            out[gi] = cp_group_body(&cx);
            agg_route_stats_t st = agg_route_stats();
            TEST_ASSERT_FMT(out[gi] && !RAY_IS_ERR(out[gi]), "case %zu gen %d ran", c, gi * 2);
            TEST_ASSERT_FMT(st.routes[cases[c].route] == 1, "case %zu gen %d route", c, gi * 2);
            /* every failure before the first success is the bind error: the
             * key (P2 Task 13: the v2 engine binds its keys) and both value
             * columns */
            bool all_err = false;
            int nb = cp_bind_sweep(cp_group_body, &cx, &all_err);
            TEST_ASSERT_FMT(all_err && nb == 3, "case %zu gen %d sweep nb=%d all_err=%d", c, gi * 2, nb, all_err);
            ray_release(t);
        }
        TEST_ASSERT_FMT(cp_groups_same(out[0], out[1], cases[c].groups, 2), "case %zu answers differ", c);
        ray_release(out[0]); ray_release(out[1]);
    }
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(cores), RAY_OK);
    PASS();
}

typedef struct {
    ray_t* t; ray_t* where; int mode;          /* 0 top-k, 1 take, 2 take from the end */
    int64_t sk[2]; uint8_t desc[2]; int64_t outs[4];
} cp_topk_ctx_t;
static ray_t* cp_topk_body(void* c) {
    cp_topk_ctx_t* x = c;
    if (x->mode == 0)
        return ray_fused_topk_select(x->t, x->where, x->sk, x->desc, 2, 10, x->outs, NULL, 4);
    return ray_fused_take_select(x->t, x->where, x->mode == 1 ? 7 : -7, x->outs, NULL, 4);
}

/* The fused top-k and take executors on bound sources: sort keys and gathers
 * (generation 0 and 2, direct on a table whose slots are encoded) give the
 * same rows, run (not decline), and return a failed bind of a sort key, a
 * predicate column or a gathered column. */
static test_result_t test_topk_bound(void) {
    TEST_ASSERT_TRUE(fq_save("tk"));
    int64_t si = ray_sym_intern("i", 1), sv = ray_sym_intern("v", 1), sd = ray_sym_intern("d", 1);
    int64_t ss = ray_sym_intern("s", 1);
    struct { int mode; int64_t k0, k1; uint8_t d0; const char* where; int min_binds; } cases[] = {
        { 0, sv, si, 1, "(> v 5)",  4 },     /* nullable I64 desc, then i; where on v */
        { 0, ss, si, 0, "(!= s 'beta)", 4 }, /* SYM sort key (file domain at generation 2) */
        { 0, sd, si, 1, "(< d 2.0)", 4 },    /* F64 desc with nulls */
        { 1, 0, 0, 0, "(> v 5)", 4 },        /* take from the front */
        { 2, 0, 0, 0, "(== s 'gamma)", 4 },  /* take from the end */
    };
    for (size_t c = 0; c < sizeof cases / sizeof *cases; c++) {
        ray_t* out[2] = { NULL, NULL };
        int nbinds[2] = { 0, 0 };
        for (int gi = 0; gi < 2; gi++) {
            ray_t* t = ray_read_splayed(gi ? ray_test_tmp(CS_TMP "/tk2") : ray_test_tmp(CS_TMP "/tk0"), gi ? ray_test_tmp(CS_TMP "/tk2.sym") : ray_test_tmp(CS_TMP "/tk0.sym"));
            TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
            TEST_ASSERT_EQ_I(ray_table_get_col_enc(t, si) != NULL, gi);
            ray_t* w = ray_parse(cases[c].where);
            cp_topk_ctx_t cx = { .t = t, .where = w, .mode = cases[c].mode,
                                 .sk = { cases[c].k0, cases[c].k1 }, .desc = { cases[c].d0, 0 },
                                 .outs = { si, sv, sd, ss } };
            ray_fused_topk_counters_reset();
            out[gi] = cp_topk_body(&cx);
            uint64_t ran, dec; ray_fused_topk_counters(&ran, &dec);
            TEST_ASSERT_FMT(out[gi] && !RAY_IS_ERR(out[gi]) && ran == 1 && dec == 0,
                            "case %zu gen %d ran=%llu declined=%llu", c, gi * 2,
                            (unsigned long long)ran, (unsigned long long)dec);
            bool all_err = false;
            nbinds[gi] = cp_bind_sweep(cp_topk_body, &cx, &all_err);
            TEST_ASSERT_FMT(all_err && nbinds[gi] == cases[c].min_binds, "case %zu gen %d sweep nb=%d all_err=%d",
                            c, gi * 2, nbinds[gi], all_err);
            ray_release(w);
            ray_release(t);
        }
        TEST_ASSERT_EQ_I(nbinds[0], nbinds[1]);
        TEST_ASSERT_FMT(cp_fmt_same(out[0], out[1]), "case %zu rows differ", c);
        TEST_ASSERT_TRUE(ray_table_nrows(out[0]) == (cases[c].mode == 0 ? 10 : 7));
        ray_release(out[0]); ray_release(out[1]);
    }
    /* the plain request of an encoded sort key failing is returned too */
    ray_t* t = ray_read_splayed(ray_test_tmp(CS_TMP "/tk2"), ray_test_tmp(CS_TMP "/tk2.sym"));
    ray_t* w = ray_parse("(> v 5)");
    cp_topk_ctx_t cx = { .t = t, .where = w, .mode = 0, .sk = { sv, si }, .desc = { 1, 0 }, .outs = { si, sv, sd, ss } };
    ray_enccol_test_fail_alloc(1);
    ray_t* r = cp_topk_body(&cx);
    ray_enccol_test_fail_alloc(0);
    bool plain_err = r && RAY_IS_ERR(r);
    if (plain_err) ray_error_free(r); else if (r) ray_release(r);
    ray_release(w); ray_release(t);
    TEST_ASSERT_TRUE(plain_err);
    PASS();
}


/* ---- Task 27: executor, filter, sort, window, pivot sites ---- */

/* `n` rows of a (generation 2, 3 i) and b (generation 0, 5 i). */
static ray_t* ex_table(int64_t n) {
    char p[1024];
    (void)ray_test_rm_rf(ray_test_tmp(CS_TMP "/ex"));
    (void)ray_test_mkdir_p(ray_test_tmp(CS_TMP "/ex"));
    ray_t* a = i64_col(n, 3); ray_t* b = i64_col(n, 5);
    TEST_PATHF(p, "%s/ex/a", ray_test_tmp(CS_TMP)); ray_col_save_gen(a, p, 2);
    TEST_PATHF(p, "%s/ex/b", ray_test_tmp(CS_TMP)); ray_col_save_gen(b, p, 0);
    ray_release(a); ray_release(b);
    ray_t* names = ray_vec_new(RAY_STR, 2);
    names = ray_str_vec_append(names, "a", 1); names = ray_str_vec_append(names, "b", 1);
    TEST_PATHF(p, "%s/ex/.d", ray_test_tmp(CS_TMP)); ray_col_save(names, p); ray_release(names);
    return ray_read_splayed(ray_test_tmp(CS_TMP "/ex"), NULL);
}

typedef enum { EX_HEAD, EX_TAIL, EX_FILTER, EX_FILTER_SOME, EX_SORT_B, EX_SORT_A, EX_TOPK_B,
               EX_PIVOT, EX_WINDOW_FN_A, EX_SELECT_PASS, EX_WINDOW_PASS, EX_MERGE, EX_FILTER_NONE,
               EX_HEAD_FILTER, EX_EAGER_FILTER, EX_TOPK_A, EX_N } ex_case_t;

static ray_t* ex_run(ray_t* t, ex_case_t k) {
    if (k == EX_MERGE) return ray_result_merge(t, t);
    if (k == EX_EAGER_FILTER) {                   /* the eager gather: the lazy path never reaches it over a table */
        int64_t n = ray_table_nrows(t);
        ray_t* pred = ray_vec_new(RAY_BOOL, n); pred->len = n;
        for (int64_t i = 0; i < n; i++) ((uint8_t*)ray_data(pred))[i] = i % 3 != 0;
        ray_error_clear();
        ray_t* r = exec_filter(NULL, NULL, t, pred);
        ray_release(pred);
        return r;
    }
    ray_graph_t* g = ray_graph_new(t);
    ray_op_t* tb = ray_const_table(g, t);
    ray_op_t* sb = ray_scan(g, "b");
    ray_op_t* root = NULL;
    uint8_t nf0[1] = { 0 }, d0[1] = { 0 };
    switch (k) {
    case EX_HEAD:  root = ray_head(g, tb, 5); break;
    case EX_TAIL:  root = ray_tail(g, tb, 5); break;
    case EX_FILTER: root = ray_filter(g, tb, ray_ge(g, sb, ray_const_i64(g, 5))); break;
    case EX_HEAD_FILTER: root = ray_head(g, ray_filter(g, tb, ray_gt(g, sb, ray_const_i64(g, 50))), 4); break;
    case EX_FILTER_SOME: root = ray_filter(g, tb, ray_gt(g, sb, ray_const_i64(g, 500))); break;
    case EX_FILTER_NONE: root = ray_filter(g, tb, ray_lt(g, sb, ray_const_i64(g, -1))); break;
    case EX_SORT_B: {   /* descending: b ascends, and an ordered table is returned ungathered */
        uint8_t d1[1] = { 1 };
        ray_op_t* ks[1] = { sb }; root = ray_sort_op(g, tb, ks, d1, nf0, 1); break; }
    case EX_SORT_A: { ray_op_t* ks[1] = { ray_scan(g, "a") }; root = ray_sort_op(g, tb, ks, d0, nf0, 1); break; }
    case EX_TOPK_A: { ray_op_t* ks[1] = { ray_scan(g, "a") }; root = ray_head(g, ray_sort_op(g, tb, ks, d0, nf0, 1), 3); break; }
    case EX_TOPK_B: { ray_op_t* ks[1] = { sb }; root = ray_head(g, ray_sort_op(g, tb, ks, d0, nf0, 1), 3); break; }
    case EX_PIVOT: { ray_op_t* ix[1] = { sb };
                     root = ray_pivot_op(g, ix, 1, ray_scan(g, "a"), sb, OP_SUM); break; }
    case EX_WINDOW_FN_A: case EX_WINDOW_PASS: {
        ray_op_t* ord[1] = { sb };
        uint8_t kinds[1] = { RAY_WIN_SUM };
        ray_op_t* fin[1] = { k == EX_WINDOW_FN_A ? ray_scan(g, "a") : sb };
        int64_t prm[1] = { 0 };
        root = ray_window_op(g, tb, NULL, 0, ord, d0, 1, kinds, fin, prm, 1, RAY_FRAME_ROWS,
                             RAY_BOUND_UNBOUNDED_PRECEDING, RAY_BOUND_UNBOUNDED_FOLLOWING, 0, 0);
        break; }
    case EX_SELECT_PASS: { ray_op_t* cs[2] = { ray_scan(g, "a"), sb }; root = ray_select_op(g, tb, cs, 2); break; }
    default: break;
    }
    ray_error_clear();
    ray_t* r = root ? ray_execute(g, root) : NULL;
    ray_graph_free(g);
    return r;
}

/* The executor sites that only pass or measure a column never decode it. */
static test_result_t test_exec_sites_pass_encoded(void) {
    static const ex_case_t ks[3] = { EX_SELECT_PASS, EX_WINDOW_PASS, EX_FILTER_NONE };
    static const char* const names[3] = { "select-pass", "window-pass", "filter-none" };
    int64_t sa = ray_sym_intern("a", 1);
    for (int i = 0; i < 3; i++) {
        ray_t* t = ex_table(3000);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        ray_enc_counters_reset();
        ray_t* r = ex_run(t, ks[i]);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r) && r->type == RAY_TABLE, "%s: expected a table", names[i]);
        ray_enc_counters_t c; ray_enc_counters_get(&c);
        if (ks[i] == EX_FILTER_NONE)
            TEST_ASSERT_FMT(ray_table_nrows(r) == 0 && ray_table_ncols(r) == 2, "%s: schema", names[i]);
        else
            TEST_ASSERT_FMT(ray_table_get_col_enc(r, sa) != NULL, "%s: a is passed encoded", names[i]);
        TEST_ASSERT_FMT(c.materialized == 0, "%s: materialized %llu", names[i], (unsigned long long)c.materialized);
        ray_release(r);
        ray_release(t);
    }
    PASS();
}

/* A healthy generation-2 table gives the same answers as the plain one at
 * every site above. */
static test_result_t test_exec_sites_gen2_equal(void) {
    ray_t* t2 = ex_table(3000);
    TEST_ASSERT_TRUE(t2 && !RAY_IS_ERR(t2));
    ray_t* t0 = ray_table_new(2);
    t0 = ray_table_add_col(t0, ray_sym_intern("a", 1), i64_col(3000, 3));
    t0 = ray_table_add_col(t0, ray_sym_intern("b", 1), i64_col(3000, 5));
    for (int k = 0; k < EX_N; k++) {
        /* pivot: its output columns follow the hash table's order, so rows are compared by the
         * dedicated pivot tests; merge and the eager filter take no graph. */
        if (k == EX_PIVOT || k == EX_MERGE || k == EX_EAGER_FILTER) continue;
        ray_t* r2 = ex_run(t2, (ex_case_t)k);
        ray_t* r0 = ex_run(t0, (ex_case_t)k);
        TEST_ASSERT_FMT(r2 && r0 && !RAY_IS_ERR(r2) && !RAY_IS_ERR(r0), "case %d", k);
        TEST_ASSERT_FMT(cp_fmt_same(r0, r2), "case %d rows differ", k);
        ray_release(r2); ray_release(r0);
    }
    ray_release(t0); ray_release(t2);
    PASS();
}


/* Rows of a graph FILTER on column s (SYM) or v over the fixture table, run on generation 0 or 2. */
static int64_t fq_filter_rows(const char* name, int gen, const char* col, ray_t* atom, ray_enc_counters_t* c) {
    char d[1024], sy[1024];
    TEST_PATHF(d, "%s/%s%d", ray_test_tmp(CS_TMP), name, gen); TEST_PATHF(sy, "%s.sym", d);
    ray_t* t = ray_read_splayed(d, sy);
    if (!t || RAY_IS_ERR(t)) return -1;
    ray_graph_t* g = ray_graph_new(t);
    ray_op_t* root = ray_filter(g, ray_const_table(g, t),
                                ray_eq(g, ray_scan(g, col), ray_const_atom(g, atom)));
    ray_enc_counters_reset();
    ray_t* r = ray_execute(g, root);
    ray_enc_counters_get(c);
    int64_t n = (r && !RAY_IS_ERR(r)) ? (g->selection ? ray_rowsel_meta(g->selection)->total_pass : ray_table_nrows(r)) : -1;
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    ray_graph_free(g);
    ray_release(t);
    return n;
}

/* An equality on a symbol missing from the column's domain selects no rows from the domain alone: a
 * generation-2 column is not decoded to learn that; a present symbol, and a predicate on an encoded
 * column with no index, give the same rows on both generations. */
static test_result_t test_filter_absent_symbol(void) {
    TEST_ASSERT_TRUE(fq_save("as"));
    ray_t* none = ray_sym(ray_sym_intern("nowhere_at_all", 14));
    ray_t* beta = ray_sym(ray_sym_intern("beta", 4));
    ray_t* four = ray_i64(4);
    ray_enc_counters_t c0, c2;
    TEST_ASSERT_EQ_I(fq_filter_rows("as", 0, "s", none, &c0), 0);
    TEST_ASSERT_EQ_I(fq_filter_rows("as", 2, "s", none, &c2), 0);
    TEST_ASSERT_EQ_U(c2.materialized, 0);
    TEST_ASSERT_EQ_I(fq_filter_rows("as", 0, "s", beta, &c0), 750);
    TEST_ASSERT_EQ_I(fq_filter_rows("as", 2, "s", beta, &c2), 750);
    TEST_ASSERT_EQ_U(c2.materialized, 0);                  /* the scan reads s by range; the result gathers by range (P3 Task 6) */
    int64_t v0 = fq_filter_rows("as", 0, "v", four, &c0);
    int64_t v2 = fq_filter_rows("as", 2, "v", four, &c2);
    TEST_ASSERT_TRUE(v0 > 0 && v0 == v2);
    TEST_ASSERT_EQ_U(c2.materialized, 0);                  /* no index: the scan and the result gather read by range */
    ray_release(none); ray_release(beta); ray_release(four);
    PASS();
}

/* ---- Task 23: pruned parted execution ---- */

/* Three partitions 2024.01.01..03 (dates 8766..8768).  Partition p holds a =
 * i * (3 + p), b = 5 i + p over rows[p] rows (3000 for pdb_make); bit p of `gen2` selects
 * generation 2, and `ragged` drops column b from the last partition. */
static ray_t* pdb_make_rows(const char* root, unsigned gen2, bool ragged, const int64_t rows[3]) {
    for (int p = 0; p < 3; p++) {
        char dir[1024]; TEST_PATHF(dir, "%s/2024.01.0%d/t", root, p + 1);
        ray_t* t = ray_table_new(2);
        ray_t* a = i64_col(rows[p], 3 + p);
        ray_t* b = i64_col(rows[p], 5);
        for (int64_t i = 0; i < rows[p]; i++) ((int64_t*)ray_data(b))[i] += p;
        t = ray_table_add_col(t, ray_sym_intern("a", 1), a);
        if (!(ragged && p == 2)) t = ray_table_add_col(t, ray_sym_intern("b", 1), b);
        ray_release(a); ray_release(b);
        if (ray_splay_save_mode(t, dir, NULL, (gen2 >> p) & 1 ? RAY_COMPRESS_ON : RAY_COMPRESS_OFF) != RAY_OK) {
            ray_release(t); return NULL;
        }
        ray_release(t);
    }
    ray_t* t = ray_read_parted(root, "t");
    return (t && !RAY_IS_ERR(t)) ? t : NULL;
}
static ray_t* pdb_make(const char* root, unsigned gen2, bool ragged) {
    static const int64_t rows[3] = { 3000, 3000, 3000 };
    return pdb_make_rows(root, gen2, ragged, rows);
}

/* Predicates over the partition key and the roots under test. */
enum { Q_EQ_02, Q_LE_02, Q_01_03, Q_NONE };
enum { R_SUM, R_A, R_DATE };

/* The shared plan: filter(root expr, pred) over default-table scans (a
 * const-table root never streams).  Reports whether the graph's bind list
 * is empty once the run is over (per-segment tables unbound). */
static ray_t* pruned_run(ray_t* t, int q, int root_kind, bool* binds_clean) {
    ray_graph_t* g = ray_graph_new(t);
    ray_t* l1 = ray_date(8766); ray_t* l2 = ray_date(8767); ray_t* l3 = ray_date(8768);
    ray_op_t* pred = NULL;
    switch (q) {
    case Q_EQ_02: pred = ray_eq(g, ray_scan(g, "date"), ray_const_atom(g, l2)); break;
    case Q_LE_02: pred = ray_le(g, ray_scan(g, "date"), ray_const_atom(g, l2)); break;
    case Q_01_03:
        pred = ray_or(g, ray_eq(g, ray_scan(g, "date"), ray_const_atom(g, l1)),
                         ray_eq(g, ray_scan(g, "date"), ray_const_atom(g, l3)));
        break;
    default: pred = ray_gt(g, ray_scan(g, "date"), ray_const_atom(g, l3)); break;
    }
    ray_op_t* e = root_kind == R_SUM ? ray_add(g, ray_scan(g, "a"), ray_scan(g, "b"))
                : root_kind == R_A ? ray_scan(g, "a") : ray_scan(g, "date");
    ray_op_t* root = ray_optimize(g, ray_filter(g, e, pred));
    ray_t* out = ray_execute(g, root);
    if (binds_clean) *binds_clean = ray_graph_binds_count(g) == 0;
    ray_release(l1); ray_release(l2); ray_release(l3); ray_graph_free(g);
    return out;
}

/* Same query on two tables: both outcomes are an error with the same code,
 * or vectors of the same type and bytes. */
static bool same_outcome(ray_t* x, ray_t* y) {
    if (!x || !y) return false;
    if (RAY_IS_ERR(x) || RAY_IS_ERR(y))
        return RAY_IS_ERR(x) && RAY_IS_ERR(y) && strcmp(ray_err_code(x), ray_err_code(y)) == 0;
    if (x->type != y->type || x->len != y->len) return false;
    size_t esz = (size_t)ray_type_sizes[(uint8_t)x->type];
    return memcmp(ray_data(x), ray_data(y), (size_t)x->len * esz) == 0;
}
static void drop_out(ray_t* o) { if (!o) return; if (RAY_IS_ERR(o)) ray_error_free(o); else ray_release(o); }

static test_result_t test_parted_pruning_fetch(void) {
    ray_t* t = pdb_make(ray_test_tmp(CS_TMP "/pdb"), 7, false);
    TEST_ASSERT_NOT_NULL(t);
    ray_t* t0 = pdb_make(ray_test_tmp(CS_TMP "/pdb0"), 0, false);
    TEST_ASSERT_NOT_NULL(t0);
    ray_enc_counters_reset();
    bool clean = false;
    ray_t* out = pruned_run(t, Q_EQ_02, R_SUM, &clean);
    TEST_ASSERT_TRUE(out && !RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->len, 3000);
    TEST_ASSERT_TRUE(clean);                             /* per-segment tables unbound */
    ray_enc_counters_t c; ray_enc_counters_get(&c);
    /* columns a and b of the surviving partition are range-read by the
     * fused (+ a b): nothing is materialized */
    TEST_ASSERT_FMT(c.materialized == 0, "materialized %llu segment columns", (unsigned long long)c.materialized);
    const int64_t* d = (const int64_t*)ray_data(out);
    for (int i = 0; i < 3000; i++)
        TEST_ASSERT_EQ_I(d[i], (int64_t)i * 4 + (int64_t)i * 5 + 1);   /* partition 1: 4 i + 5 i + 1 */
    ray_t* o0 = pruned_run(t0, Q_EQ_02, R_SUM, NULL);
    TEST_ASSERT_TRUE(same_outcome(out, o0));
    drop_out(out); drop_out(o0); ray_release(t); ray_release(t0);
    PASS();
}

/* Per-segment execution on generation 0 is unchanged: nothing decoded and
 * the answers match generation 2 for every query shape. */
static test_result_t test_parted_pruning_gen0(void) {
    ray_t* t0 = pdb_make(ray_test_tmp(CS_TMP "/p0"), 0, false);
    ray_t* t2 = pdb_make(ray_test_tmp(CS_TMP "/p2"), 7, false);
    TEST_ASSERT_TRUE(t0 && t2);
    ray_enc_counters_reset();
    ray_t* o0 = pruned_run(t0, Q_EQ_02, R_SUM, NULL);
    ray_enc_counters_t c; ray_enc_counters_get(&c);
    TEST_ASSERT_EQ_U(c.materialized, 0);
    TEST_ASSERT_TRUE(o0 && !RAY_IS_ERR(o0) && o0->len == 3000);
    ray_t* o2 = pruned_run(t2, Q_EQ_02, R_SUM, NULL);
    TEST_ASSERT_TRUE(same_outcome(o0, o2));
    drop_out(o0); drop_out(o2); ray_release(t0); ray_release(t2);
    PASS();
}

/* Nothing survives: the empty result has generation 0's schema (the key's
 * DATE type from the MAPCOMMON, the I64 base of the parted columns) and
 * nothing is decoded. */
static test_result_t test_parted_pruning_empty(void) {
    ray_t* t0 = pdb_make(ray_test_tmp(CS_TMP "/e0"), 0, false);
    ray_t* t2 = pdb_make(ray_test_tmp(CS_TMP "/e2"), 7, false);
    TEST_ASSERT_TRUE(t0 && t2);
    static const int8_t want[] = { RAY_I64, RAY_I64, RAY_DATE };
    for (int rk = R_SUM; rk <= R_DATE; rk++) {
        ray_enc_counters_reset();
        bool clean = false;
        ray_t* o2 = pruned_run(t2, Q_NONE, rk, &clean);
        ray_enc_counters_t c; ray_enc_counters_get(&c);
        ray_t* o0 = pruned_run(t0, Q_NONE, rk, NULL);
        TEST_ASSERT_TRUE(o0 && o2 && !RAY_IS_ERR(o0) && !RAY_IS_ERR(o2));
        TEST_ASSERT_EQ_I(o2->len, 0);
        TEST_ASSERT_EQ_I(o2->type, want[rk]);
        TEST_ASSERT_EQ_I(o0->type, o2->type);
        TEST_ASSERT_EQ_I(o0->len, o2->len);
        TEST_ASSERT_EQ_U(c.materialized, 0);
        TEST_ASSERT_TRUE(clean);
        ray_release(o0); ray_release(o2);
    }
    ray_release(t0); ray_release(t2);
    PASS();
}

static test_result_t test_parted_pruning_multi(void) {
    ray_t* t0 = pdb_make(ray_test_tmp(CS_TMP "/m0"), 0, false);
    ray_t* t2 = pdb_make(ray_test_tmp(CS_TMP "/m2"), 7, false);
    TEST_ASSERT_TRUE(t0 && t2);
    ray_enc_counters_reset();
    bool clean = false;
    ray_t* o2 = pruned_run(t2, Q_LE_02, R_SUM, &clean);
    ray_enc_counters_t c; ray_enc_counters_get(&c);
    TEST_ASSERT_TRUE(o2 && !RAY_IS_ERR(o2) && o2->len == 6000);
    TEST_ASSERT_TRUE(clean);
    /* the fused (+ a b) range-reads both partitions' columns */
    TEST_ASSERT_FMT(c.materialized == 0, "materialized %llu segment columns", (unsigned long long)c.materialized);
    ray_t* o0 = pruned_run(t0, Q_LE_02, R_SUM, NULL);
    TEST_ASSERT_TRUE(same_outcome(o0, o2));
    drop_out(o0); drop_out(o2); ray_release(t0); ray_release(t2);
    PASS();
}

/* Mixed generations and a ragged tail partition go through the
 * per-segment tables like all generation 0. */
static test_result_t test_parted_pruning_mixed(void) {
    static const unsigned masks[] = { 0x5, 0x2 };
    for (int k = 0; k < 2; k++) {
        for (int rag = 0; rag < 2; rag++) {
            char r0[1024], rm[1024];
            TEST_PATHF(r0, "%s/x0_%d_%d", ray_test_tmp(CS_TMP), k, rag);
            TEST_PATHF(rm, "%s/xm_%d_%d", ray_test_tmp(CS_TMP), k, rag);
            ray_t* t0 = pdb_make(r0, 0, rag);
            ray_t* tm = pdb_make(rm, masks[k], rag);
            TEST_ASSERT_TRUE(t0 && tm);
            for (int q = Q_EQ_02; q <= Q_NONE; q++) {
                for (int rk = R_SUM; rk <= R_A; rk++) {
                    bool clean = false;
                    ray_t* a = pruned_run(t0, q, rk, NULL);
                    ray_t* b = pruned_run(tm, q, rk, &clean);
                    TEST_ASSERT_FMT(same_outcome(a, b), "mask %u ragged %d query %d root %d", masks[k], rag, q, rk);
                    TEST_ASSERT_TRUE(clean);
                    /* ragged too (#724): 2024.01.03's missing b reads as nulls */
                    if (rk == R_SUM && q == Q_01_03) TEST_ASSERT_TRUE(!RAY_IS_ERR(b) && b->len == 6000);
                    drop_out(a); drop_out(b);
                }
            }
            ray_release(t0); ray_release(tm);
        }
    }
    PASS();
}


/* The slice-group kernel's shape admission binds the product columns
 * (sg_shape_eligible through the early settle hook): the answer equals the
 * plain-sym table's and a failed bind is the query's error. */
static test_result_t test_slice_group_bound(void) {
    TEST_ASSERT_STR_EQ(ev_code("(set SY ['aa 'bb 'cc 'dd 'ee 'ff 'gg 'hh])"), "");
    TEST_ASSERT_STR_EQ(ev_code("(set KS (as 'SYM (at SY (% (til 4000) 8))))"), "");
    TEST_ASSERT_STR_EQ(ev_code("(set FF (* 0.5 (as 'F64 (% (til 4000) 64))))"), "");
    TEST_ASSERT_STR_EQ(ev_code("(set GG (* 0.25 (as 'F64 (% (til 4000) 32))))"), "");
    TEST_ASSERT_STR_EQ(ev_code("(set TP (table [s f g] (list KS FF GG)))"), "");
    TEST_ASSERT_STR_EQ(ev_code("(set TI (table [s f g] (list (.attr.set 'grouped KS) FF GG)))"), "");
    const char* qi = "(select {sv: (sum (* f g)) from: TI by: s asc: s where: (in s ['aa 'cc])})";
    const char* qp = "(select {sv: (sum (* f g)) from: TP by: s asc: s where: (in s ['aa 'cc])})";
    uint64_t hits0 = ray_idx_hits[IDX_SITE_GROUP_SLICE];
    ray_t* a = ray_eval_str(qi);
    ray_t* b = ray_eval_str(qp);
    TEST_ASSERT_TRUE(ray_idx_hits[IDX_SITE_GROUP_SLICE] == hits0 + 1);        /* the slice path ran once */
    TEST_ASSERT_TRUE(cp_fmt_same(a, b) && ray_table_nrows(a) == 2);
    ray_release(a); ray_release(b);
    ray_graph_bind_test_fail_alloc(1);
    a = ray_eval_str(qi);
    ray_graph_bind_test_fail_alloc(0);
    TEST_ASSERT_TRUE(cp_is_bind_error(a));
    ray_error_free(a);
    PASS();
}

/* ---- Task 28: group-by and the aggregate engine ---- */

typedef struct { ray_t* t; const char* key; uint16_t op; const char* c1; const char* c2; } gp_ctx_t;
static ray_t* gp_body(void* c) {
    gp_ctx_t* x = c;
    ray_graph_t* g = ray_graph_new(x->t);
    ray_op_t* keys[1] = { ray_scan(g, x->key) };
    uint16_t ops[1] = { x->op };
    ray_op_t* ins[1] = { ray_scan(g, x->c1) };
    ray_op_t* ins2[1] = { x->c2 ? ray_scan(g, x->c2) : NULL };
    ray_t* r = ray_execute(g, ray_group_build(g, keys, 1, ops, ins, x->c2 ? ins2 : NULL, NULL, 1));
    if (r && ray_is_lazy(r)) r = ray_lazy_materialize(r);
    ray_graph_free(g);
    return r;
}

/* A healthy generation-2 table, directly and through a select result, groups
 * to the generation-0 answer, and takes the same route with the same
 * planning outcome. */
static test_result_t gp_same_routes(ray_t* t0, ray_t* t2, const char* key, uint16_t op, const char* c1,
                                    const char* c2, const char* what) {
    gp_ctx_t c0 = { t0, key, op, c1, c2 }, cg = { t2, key, op, c1, c2 };
    agg_route_reset();
    ray_t* r0 = gp_body(&c0);
    agg_route_stats_t s0 = agg_route_stats();
    agg_route_reset();
    ray_t* r2 = gp_body(&cg);
    agg_route_stats_t s2 = agg_route_stats();
    TEST_ASSERT_FMT(r0 && r2 && !RAY_IS_ERR(r0) && !RAY_IS_ERR(r2), "%s: ran", what);
    TEST_ASSERT_FMT(memcmp(s0.routes, s2.routes, sizeof s0.routes) == 0, "%s: routes differ", what);
    TEST_ASSERT_FMT(s0.last_v2_reason == s2.last_v2_reason && s0.nullable_key == s2.nullable_key &&
                    s0.dense_plan_available == s2.dense_plan_available &&
                    s0.dense_strategy == s2.dense_strategy && s0.dense_tasks == s2.dense_tasks,
                    "%s: planning differs", what);
    TEST_ASSERT_FMT(cp_fmt_same(r0, r2), "%s: answers differ", what);
    ray_release(r0); ray_release(r2);
    PASS();
}

static test_result_t test_group_sites_routes_same(void) {
    TEST_ASSERT_TRUE(cp_save());
    uint32_t cores = ray_pool_total_workers(ray_pool_get());
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(2), RAY_OK);
    ray_t* t0 = cp_read(0); ray_t* t2 = cp_read(2);
    TEST_ASSERT_TRUE(t0 && t2 && !RAY_IS_ERR(t0) && !RAY_IS_ERR(t2));
    static const struct { const char* key; uint16_t op; const char* c1; const char* c2; } cases[] = {
        { "k0", OP_SUM, "a", NULL },            /* dense */
        { "k1", OP_SUM, "a", NULL },            /* sparse: table-stack */
        { "k2", OP_AVG, "f", NULL },            /* dense, 8192 groups */
        { "k4", OP_SUM, "a", NULL },            /* radix */
        { "f",  OP_SUM, "a", NULL },            /* F64 key: indexed */
        { "x",  OP_SUM, "a", NULL },            /* nullable SYM key */
        { "k0", OP_MEDIAN, "a", NULL },         /* holistic: indexed */
        { "k0", OP_FIRST, "a", NULL },          /* first/last */
        { "k0", OP_PEARSON_CORR, "a", "b" },    /* binary */
        { "k0", OP_COUNT, "a", NULL },
    };
    test_result_t res = { TEST_PASS, NULL };
    for (size_t i = 0; i < sizeof cases / sizeof *cases && res.status == TEST_PASS; i++) {
        char w[64]; snprintf(w, sizeof w, "case %zu (%s)", i, cases[i].key);
        res = gp_same_routes(t0, t2, cases[i].key, cases[i].op, cases[i].c1, cases[i].c2, w);
    }
    /* the same shapes over a select result whose slots are encoded */
    if (res.status == TEST_PASS) {
        ray_graph_t* g = ray_graph_new(t2);
        ray_op_t* cs[3] = { ray_scan(g, "k0"), ray_scan(g, "k4"), ray_scan(g, "a") };
        ray_t* sel = ray_execute(g, ray_select_op(g, ray_const_table(g, t2), cs, 3));
        ray_graph_free(g);
        TEST_ASSERT_TRUE(sel && !RAY_IS_ERR(sel) && sel->type == RAY_TABLE);
        TEST_ASSERT_TRUE(ray_table_get_col_enc(sel, ray_sym_intern("a", 1)) != NULL);
        res = gp_same_routes(t0, sel, "k0", OP_SUM, "a", NULL, "select result k0");
        if (res.status == TEST_PASS) res = gp_same_routes(t0, sel, "k4", OP_SUM, "a", NULL, "select result k4");
        ray_release(sel);
    }
    /* an expression aggregate (exec_group_v2_exprs passes the encoded slots on) */
    if (res.status == TEST_PASS) {
        ray_t* r[2]; agg_route_stats_t st[2];
        for (int gi = 0; gi < 2; gi++) {
            ray_t* t = gi ? t2 : t0;
            ray_graph_t* g = ray_graph_new(t);
            ray_op_t* keys[1] = { ray_scan(g, "k0") };
            uint16_t ops[1] = { OP_SUM };
            ray_op_t* ins[1] = { ray_add(g, ray_scan(g, "a"), ray_mul(g, ray_scan(g, "b"), ray_const_i64(g, 3))) };
            agg_route_reset();
            r[gi] = ray_execute(g, ray_group(g, keys, 1, ops, ins, 1));
            if (r[gi] && ray_is_lazy(r[gi])) r[gi] = ray_lazy_materialize(r[gi]);
            st[gi] = agg_route_stats();
            ray_graph_free(g);
        }
        TEST_ASSERT_TRUE(r[0] && r[1] && !RAY_IS_ERR(r[0]) && !RAY_IS_ERR(r[1]));
        TEST_ASSERT_TRUE(memcmp(st[0].routes, st[1].routes, sizeof st[0].routes) == 0);
        TEST_ASSERT_TRUE(cp_fmt_same(r[0], r[1]));
        ray_release(r[0]); ray_release(r[1]);
    }
    ray_release(t0); ray_release(t2);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(cores), RAY_OK);
    return res;
}

/* The slice-group route is taken on a table loaded from generation 2 with a
 * recorded index, as it is on generation 0. */
static test_result_t gp_slice_route(const char* dir, bool compress, ray_t** out) {
    TEST_ASSERT_STR_EQ(ev_code("(set SY ['aa 'bb 'cc 'dd 'ee 'ff 'gg 'hh])"), "");
    TEST_ASSERT_STR_EQ(ev_code("(set KS (as 'SYM (at SY (% (til 4000) 8))))"), "");
    TEST_ASSERT_STR_EQ(ev_code("(set FF (* 0.5 (as 'F64 (% (til 4000) 64))))"), "");
    TEST_ASSERT_STR_EQ(ev_code("(set TI (table [s f] (list (.attr.set 'grouped KS) FF)))"), "");
    char cmd[1024];
    TEST_PATHF(cmd, "(.db.splayed.set \"%s\" TI {compress: %s})", dir, compress ? "true" : "false");
    TEST_ASSERT_STR_EQ(ev_code(cmd), "");
    TEST_PATHF(cmd, "(set TL (.db.splayed.get \"%s\"))", dir);
    TEST_ASSERT_STR_EQ(ev_code(cmd), "");
    uint64_t hits0 = ray_idx_hits[IDX_SITE_GROUP_SLICE];
    *out = ray_eval_str("(select {sv: (sum f) c: (count f) from: TL by: s asc: s where: (in s ['aa 'cc])})");
    TEST_ASSERT_TRUE(*out && !RAY_IS_ERR(*out));
    TEST_ASSERT_FMT(ray_idx_hits[IDX_SITE_GROUP_SLICE] == hits0 + 1, "%s: slice path ran %llu times", compress ? "gen 2" : "gen 0",
                    (unsigned long long)(ray_idx_hits[IDX_SITE_GROUP_SLICE] - hits0));
    PASS();
}

static test_result_t test_group_sites_slice_route(void) {
    ray_t *a = NULL, *b = NULL;
    test_result_t r = gp_slice_route(ray_test_tmp(CS_TMP "/sl0"), false, &a);
    if (r.status != TEST_PASS) return r;
    r = gp_slice_route(ray_test_tmp(CS_TMP "/sl2"), true, &b);
    if (r.status != TEST_PASS) return r;
    TEST_ASSERT_TRUE(cp_fmt_same(a, b) && ray_table_nrows(a) == 2);
    ray_release(a); ray_release(b);
    PASS();
}

/* Parted group-by: the per-partition route (MAPCOMMON key), the concat
 * fallback (a parted key) and the pass of encoded segments take the same
 * routes and give the same answers on generation 0 and 2; a segment that
 * fails to materialize is the query's error. */

/* An expression key ((b % 7), per-partition materialized over the borrowed
 * segments) or an expression aggregate ((a + b)) over a group. */
static ray_t* gp_expr_body(ray_t* t, bool expr_key) {
    ray_graph_t* g = ray_graph_new(t);
    ray_op_t* keys[1] = { expr_key ? ray_mod(g, ray_scan(g, "b"), ray_const_i64(g, 7)) : ray_scan(g, "date") };
    uint16_t ops[1] = { OP_SUM };
    ray_op_t* ins[1] = { expr_key ? ray_scan(g, "a") : ray_add(g, ray_scan(g, "a"), ray_scan(g, "b")) };
    ray_t* r = ray_execute(g, ray_group(g, keys, 1, ops, ins, 1));
    if (r && ray_is_lazy(r)) r = ray_lazy_materialize(r);
    ray_graph_free(g);
    return r;
}
static test_result_t gp_expr_same(ray_t* t0, ray_t* t2, bool expr_key, bool want_parted, const char* what) {
    agg_route_reset(); ray_t* r0 = gp_expr_body(t0, expr_key); agg_route_stats_t s0 = agg_route_stats();
    agg_route_reset(); ray_t* r2 = gp_expr_body(t2, expr_key); agg_route_stats_t s2 = agg_route_stats();
    TEST_ASSERT_FMT(r0 && r2 && !RAY_IS_ERR(r0) && !RAY_IS_ERR(r2), "%s: ran", what);
    if (want_parted) TEST_ASSERT_FMT(s0.routes[AGG_ROUTE_PARTED] >= 1, "%s: parted route", what);
    TEST_ASSERT_FMT(memcmp(s0.routes, s2.routes, sizeof s0.routes) == 0, "%s: routes differ", what);
    TEST_ASSERT_FMT(cp_fmt_same(r0, r2), "%s: answers differ", what);
    ray_release(r0); ray_release(r2);
    PASS();
}
static test_result_t test_group_sites_parted(void) {
    ray_t* t0 = pdb_make(ray_test_tmp(CS_TMP "/gp0"), 0, false);
    ray_t* t2 = pdb_make(ray_test_tmp(CS_TMP "/gp2"), 7, false);
    TEST_ASSERT_TRUE(t0 && t2);
    static const struct { const char* key; uint16_t op; const char* c1; } cases[] = {
        { "date", OP_SUM, "a" },           /* per-partition */
        { "date", OP_AVG, "b" },           /* per-partition with the AVG decomposition */
        { "a",    OP_SUM, "b" },           /* high cardinality: concat fallback */
    };
    test_result_t res = { TEST_PASS, NULL };
    for (size_t i = 0; i < sizeof cases / sizeof *cases && res.status == TEST_PASS; i++) {
        gp_ctx_t c0 = { t0, cases[i].key, cases[i].op, cases[i].c1, NULL };
        gp_ctx_t c2 = { t2, cases[i].key, cases[i].op, cases[i].c1, NULL };
        agg_route_reset(); ray_t* r0 = gp_body(&c0); agg_route_stats_t s0 = agg_route_stats();
        agg_route_reset(); ray_t* r2 = gp_body(&c2); agg_route_stats_t s2 = agg_route_stats();
        TEST_ASSERT_FMT(r0 && r2 && !RAY_IS_ERR(r0) && !RAY_IS_ERR(r2), "case %zu ran", i);
        TEST_ASSERT_FMT(s0.routes[AGG_ROUTE_PARTED] >= 1, "case %zu: parted route", i);
        TEST_ASSERT_FMT(memcmp(s0.routes, s2.routes, sizeof s0.routes) == 0, "case %zu: routes differ", i);
        TEST_ASSERT_FMT(cp_fmt_same(r0, r2), "case %zu: answers differ", i);
        ray_release(r0); ray_release(r2);
    }
    /* a table mixing generations (partitions 1 and 3 on generation 2) and the
     * expression key / aggregate shapes over encoded and mixed segments */
    ray_t* t5 = pdb_make(ray_test_tmp(CS_TMP "/gp5"), 5, false);
    TEST_ASSERT_TRUE(t5);
    for (int i = 0; i < 3 && res.status == TEST_PASS; i++) {
        gp_ctx_t c0 = { t0, cases[i].key, cases[i].op, cases[i].c1, NULL };
        gp_ctx_t c5 = { t5, cases[i].key, cases[i].op, cases[i].c1, NULL };
        agg_route_reset(); ray_t* r0 = gp_body(&c0); agg_route_stats_t s0 = agg_route_stats();
        agg_route_reset(); ray_t* r5 = gp_body(&c5); agg_route_stats_t s5 = agg_route_stats();
        TEST_ASSERT_FMT(r0 && r5 && !RAY_IS_ERR(r0) && !RAY_IS_ERR(r5), "mixed case %d ran", i);
        TEST_ASSERT_FMT(memcmp(s0.routes, s5.routes, sizeof s0.routes) == 0, "mixed case %d: routes differ", i);
        TEST_ASSERT_FMT(cp_fmt_same(r0, r5), "mixed case %d: answers differ", i);
        ray_release(r0); ray_release(r5);
    }
    res = gp_expr_same(t0, t2, true, true, "expression key, encoded");
    if (res.status == TEST_PASS) res = gp_expr_same(t0, t5, true, true, "expression key, mixed");
    if (res.status == TEST_PASS) res = gp_expr_same(t0, t2, false, true, "expression aggregate, encoded");
    if (res.status == TEST_PASS) res = gp_expr_same(t0, t5, false, true, "expression aggregate, mixed");
    ray_release(t5);
    ray_release(t0); ray_release(t2);
    return res;
}

/* ---- Task 29: joins, table ops and Datalog ---- */

/* A table of plain I64 columns saved under `dir` at generation `gen` and
 * loaded back. */
static ray_t* t29_disk(const char* dir, const char* const* names, const int64_t* mul, int nc, int64_t n,
                       int gen) {
    char p[1024];
    (void)ray_test_rm_rf(dir);
    (void)ray_test_mkdir_p(dir);
    ray_t* nm = ray_vec_new(RAY_STR, nc);
    for (int j = 0; j < nc; j++) {
        ray_t* c = i64_col(n, mul[j]);
        TEST_PATHF(p, "%s/%s", dir, names[j]);
        ray_col_save_gen(c, p, gen);
        ray_release(c);
        nm = ray_str_vec_append(nm, names[j], strlen(names[j]));
    }
    TEST_PATHF(p, "%s/.d", dir);
    ray_col_save(nm, p);
    ray_release(nm);
    return ray_read_splayed(dir, NULL);
}

static ray_t* t29_plain(const char* n0, const int64_t* v0, const char* n1, const int64_t* v1, int64_t n) {
    ray_t* t = ray_table_new(2);
    ray_t* a = ray_vec_from_raw(RAY_I64, v0, n);
    ray_t* b = ray_vec_from_raw(RAY_I64, v1, n);
    t = ray_table_add_col(t, ray_sym_intern(n0, strlen(n0)), a);
    t = ray_table_add_col(t, ray_sym_intern(n1, strlen(n1)), b);
    ray_release(a); ray_release(b);
    return t;
}

/* kind 0 join (type jt), 1 anti-join, 2 window join (time key lk, optional eq key). */
static ray_t* t29_join(ray_t* lt, ray_t* rt, int kind, const char* lk, const char* rk, uint8_t jt, const char* eq) {
    ray_graph_t* g = ray_graph_new(lt);
    ray_op_t* ln = ray_const_table(g, lt);
    ray_op_t* rn = ray_const_table(g, rt);
    ray_op_t* root;
    if (kind == 2) {
        ray_op_t* eqk[1] = { eq ? ray_scan(g, eq) : NULL };
        root = ray_asof_join(g, ln, rn, ray_scan(g, lk), eq ? eqk : NULL, eq ? 1 : 0, jt);
    } else {
        ray_op_t* l1[1] = { ray_scan(g, lk) };
        ray_op_t* r1[1] = { ray_scan(g, rk) };
        root = kind == 1 ? ray_antijoin(g, ln, l1, rn, r1, 1) : ray_join(g, ln, l1, rn, r1, 1, jt);
        root = ray_optimize(g, root);
    }
    ray_error_clear();
    ray_t* r = ray_execute(g, root);
    if (r && ray_is_lazy(r)) r = ray_lazy_materialize(r);
    ray_graph_free(g);
    return r;
}

/* Equal serialized bytes: same shape, names, values and nulls. */
static bool t29_same(ray_t* x, ray_t* y) {
    if (!x || !y || RAY_IS_ERR(x) || RAY_IS_ERR(y)) return false;
    ray_t* sx = ray_ser(x); ray_t* sy = ray_ser(y);
    bool same = sx && sy && !RAY_IS_ERR(sx) && !RAY_IS_ERR(sy) && sx->len == sy->len &&
                memcmp(ray_data(sx), ray_data(sy), (size_t)sx->len) == 0;
    if (sx && !RAY_IS_ERR(sx)) ray_release(sx);
    if (sy && !RAY_IS_ERR(sy)) ray_release(sy);
    return same;
}

/* Generation 0 and 2 (and a select result of generation 2) join to the same
 * rows, and the null-free key proof is taken on exactly the same joins. */
static test_result_t test_join_sites_gen2_equal(void) {
    TEST_ASSERT_TRUE(cp_save());
    ray_t* t0 = cp_read(0); ray_t* t2 = cp_read(2);
    TEST_ASSERT_TRUE(t0 && t2 && !RAY_IS_ERR(t0) && !RAY_IS_ERR(t2));
    int64_t k0v[4] = { 0, 1, 2, 3 }, wv[4] = { 10, 20, 30, 40 };
    ray_t* RK = t29_plain("k0", k0v, "w", wv, 4);
    enum { RT_N = 10000 };
    static int64_t tv[RT_N], rvv[RT_N], rk0[RT_N];
    for (int64_t j = 0; j < RT_N; j++) { tv[j] = j * 7000000; rvv[j] = j; rk0[j] = j % 4; }
    ray_t* RT = t29_plain("k4", tv, "rv", rvv, RT_N);
    ray_t* RT2 = ray_table_new(3);
    {
        ray_t* a = ray_vec_from_raw(RAY_I64, rk0, RT_N); ray_t* b = ray_vec_from_raw(RAY_I64, tv, RT_N);
        ray_t* c = ray_vec_from_raw(RAY_I64, rvv, RT_N);
        RT2 = ray_table_add_col(RT2, ray_sym_intern("k0", 2), a);
        RT2 = ray_table_add_col(RT2, ray_sym_intern("k4", 2), b);
        RT2 = ray_table_add_col(RT2, ray_sym_intern("rv", 2), c);
        ray_release(a); ray_release(b); ray_release(c);
    }
    ray_t* RX = ray_table_new(2);
    {
        ray_t* x = ray_sym_vec_new(RAY_SYM_W64, 2); x->len = 2;
        ((int64_t*)ray_data(x))[0] = ray_sym_intern("xa", 2); ((int64_t*)ray_data(x))[1] = ray_sym_intern("xb", 2);
        ray_t* w = ray_vec_from_raw(RAY_I64, wv, 2);
        RX = ray_table_add_col(RX, ray_sym_intern("x", 1), x);
        RX = ray_table_add_col(RX, ray_sym_intern("wx", 2), w);
        ray_release(x); ray_release(w);
    }
    /* a select result of each: the encoded slots of generation 2 pass through */
    ray_t* sel[2];
    for (int gi = 0; gi < 2; gi++) {
        ray_t* t = gi ? t2 : t0;
        ray_graph_t* g = ray_graph_new(t);
        ray_op_t* cs[4] = { ray_scan(g, "k0"), ray_scan(g, "x"), ray_scan(g, "k4"), ray_scan(g, "a") };
        sel[gi] = ray_execute(g, ray_select_op(g, ray_const_table(g, t), cs, 4));
        ray_graph_free(g);
        TEST_ASSERT_TRUE(sel[gi] && !RAY_IS_ERR(sel[gi]) && sel[gi]->type == RAY_TABLE);
    }
    TEST_ASSERT_TRUE(ray_table_get_col_enc(sel[1], ray_sym_intern("a", 1)) != NULL);
    static const struct { int src; int kind; bool t_left; const char* lk; const char* rk; uint8_t jt; const char* eq; int rhs; const char* what; } cs[] = {
        { 0, 0, true,  "k0", "k0", 0, NULL, 0, "inner k0" },
        { 0, 0, true,  "k0", "k0", 1, NULL, 0, "left k0" },
        { 0, 1, true,  "k0", "k0", 0, NULL, 0, "anti k0" },
        { 0, 0, false, "k0", "k0", 0, NULL, 0, "inner, table on the right" },
        { 0, 0, true,  "x",  "x",  0, NULL, 1, "inner nullable SYM key" },
        { 0, 0, true,  "x",  "x",  1, NULL, 1, "left nullable SYM key" },
        { 0, 1, true,  "x",  "x",  0, NULL, 1, "anti nullable SYM key" },
        { 0, 2, true,  "k4", "k4", 0, NULL, 2, "window join" },
        { 0, 2, true,  "k4", "k4", 1, NULL, 2, "window join, left" },
        { 0, 2, true,  "k4", "k4", 0, "k0", 3, "window join with an equality key" },
        { 1, 0, true,  "k0", "k0", 0, NULL, 0, "select result, inner k0" },
        { 1, 0, true,  "x",  "x",  1, NULL, 1, "select result, left nullable SYM key" },
        { 1, 1, true,  "k0", "k0", 0, NULL, 0, "select result, anti k0" },
        { 1, 2, true,  "k4", "k4", 0, NULL, 2, "select result, window join" },
    };
    test_result_t res = { TEST_PASS, NULL };
    ray_t* rhs[4] = { RK, RX, RT, RT2 };
    for (size_t i = 0; i < sizeof cs / sizeof *cs && res.status == TEST_PASS; i++) {
        ray_t* a = cs[i].src ? sel[0] : t0;
        ray_t* b = cs[i].src ? sel[1] : t2;
        ray_t* r[2]; uint64_t nf[2];
        for (int gi = 0; gi < 2; gi++) {
            ray_t* t = gi ? b : a;
            uint64_t before = ray_join_nullfree_keys;
            r[gi] = cs[i].t_left ? t29_join(t, rhs[cs[i].rhs], cs[i].kind, cs[i].lk, cs[i].rk, cs[i].jt, cs[i].eq)
                                 : t29_join(rhs[cs[i].rhs], t, cs[i].kind, cs[i].lk, cs[i].rk, cs[i].jt, cs[i].eq);
            nf[gi] = ray_join_nullfree_keys - before;
        }
        if (!(r[0] && r[1] && !RAY_IS_ERR(r[0]) && !RAY_IS_ERR(r[1]))) {
            res = (test_result_t){ TEST_FAIL, "join did not run" };
            fprintf(stderr, "  %s: join did not run (%s / %s)\n", cs[i].what,
                    r[0] && RAY_IS_ERR(r[0]) ? ray_err_code(r[0]) : "ok", r[1] && RAY_IS_ERR(r[1]) ? ray_err_code(r[1]) : "ok");
        } else if (nf[0] != nf[1]) {
            res = (test_result_t){ TEST_FAIL, "null-free proof differs" };
            fprintf(stderr, "  %s: null-free proofs %llu vs %llu\n", cs[i].what, (unsigned long long)nf[0], (unsigned long long)nf[1]);
        } else if (!t29_same(r[0], r[1])) {
            res = (test_result_t){ TEST_FAIL, "join answers differ" };
            fprintf(stderr, "  %s: answers differ\n", cs[i].what);
        }
        for (int gi = 0; gi < 2; gi++) if (r[gi]) { if (RAY_IS_ERR(r[gi])) ray_error_free(r[gi]); else ray_release(r[gi]); }
    }
    ray_release(sel[0]); ray_release(sel[1]);
    ray_release(RK); ray_release(RT); ray_release(RT2); ray_release(RX);
    ray_release(t0); ray_release(t2);
    return res;
}

/* A table of 2000 rows (a unique id, a key, a nullable value, a float and a
 * symbol) saved at generation 0 and 2 under tb0 / tb2. */
static bool t29_tb_save(void) {
    enum { N = 2000 };
    ray_t* t = ray_table_new(5);
    ray_t* u = ray_vec_new(RAY_I64, N); u->len = N;
    ray_t* k = ray_vec_new(RAY_I64, N); k->len = N;
    ray_t* v = ray_vec_new(RAY_I64, N); v->len = N;
    ray_t* f = ray_vec_new(RAY_F64, N); f->len = N;
    ray_t* s = ray_sym_vec_new(RAY_SYM_W64, N); s->len = N;
    static const char* const nm[4] = { "pa", "pb", "pc", "pd" };
    for (int64_t i = 0; i < N; i++) {
        ((int64_t*)ray_data(u))[i] = i;
        ((int64_t*)ray_data(k))[i] = i % 10;
        ((int64_t*)ray_data(v))[i] = i * 3;
        ((double*)ray_data(f))[i] = (double)(i % 7) * 0.5;
        ((int64_t*)ray_data(s))[i] = ray_sym_intern(nm[i % 4], 2);
    }
    for (int64_t i = 0; i < N; i += 9) ray_vec_set_null(v, i, true);
    t = ray_table_add_col(t, ray_sym_intern("u", 1), u);
    t = ray_table_add_col(t, ray_sym_intern("k", 1), k);
    t = ray_table_add_col(t, ray_sym_intern("v", 1), v);
    t = ray_table_add_col(t, ray_sym_intern("f", 1), f);
    t = ray_table_add_col(t, ray_sym_intern("s", 1), s);
    ray_release(u); ray_release(k); ray_release(v); ray_release(f); ray_release(s);
    bool ok = ray_splay_save_mode(t, ray_test_tmp(CS_TMP "/tb0"), ray_test_tmp(CS_TMP "/tb0.sym"), RAY_COMPRESS_OFF) == RAY_OK &&
              ray_splay_save_mode(t, ray_test_tmp(CS_TMP "/tb2"), ray_test_tmp(CS_TMP "/tb2.sym"), RAY_COMPRESS_ON) == RAY_OK;
    ray_release(t);
    return ok;
}

/* pivot and the table builtins give the generation-0 answer on a generation-2
 * table and on tables that carry its encoded slots (xcol, xcols, modify). */
static test_result_t test_tblop_sites_gen2_equal(void) {
    TEST_ASSERT_TRUE(t29_tb_save());
    ray_t* t0 = ray_read_splayed(ray_test_tmp(CS_TMP "/tb0"), ray_test_tmp(CS_TMP "/tb0.sym"));
    ray_t* t2 = ray_read_splayed(ray_test_tmp(CS_TMP "/tb2"), ray_test_tmp(CS_TMP "/tb2.sym"));
    TEST_ASSERT_TRUE(t0 && t2 && !RAY_IS_ERR(t0) && !RAY_IS_ERR(t2));
    TEST_ASSERT_TRUE(ray_table_get_col_enc(t2, ray_sym_intern("u", 1)) != NULL);
    TEST_ASSERT_TRUE(ray_table_get_col_enc(t0, ray_sym_intern("u", 1)) == NULL);
    static const char* const verbs[] = {
        "(pivot T 'k 's 'u sum)", "(pivot T 'k 'f 'u sum)", "(pivot T ['k] 's 'v avg)",
        "(pivot T 'k 's 'u (fn [x] (sum x)))",
        "(xcol T ['A 'B 'C 'D 'E])", "(xcols T ['v 'k])", "(xkey T ['u])", "(xgroup T ['k])", "(fkeys T)",
        "(modify T 'v (fn [c] (+ c 1)))", "(modify T 'u (fn [c] c))", "(union-all T T)",
        "(distinct (xcols T ['k 's]))",
    };
    int64_t sT = ray_sym_intern("T", 1);
    for (size_t i = 0; i < sizeof verbs / sizeof *verbs; i++) {
        ray_t* r[2];
        for (int gi = 0; gi < 2; gi++) {
            ray_env_set(sT, gi ? t2 : t0);
            ray_error_clear();
            r[gi] = ray_eval_str(verbs[i]);
        }
        bool ok = r[0] && r[1] && !RAY_IS_ERR(r[0]) && !RAY_IS_ERR(r[1]) && t29_same(r[0], r[1]);
        if (!ok) fprintf(stderr, "  %s: %s / %s\n", verbs[i], r[0] && RAY_IS_ERR(r[0]) ? ray_err_code(r[0]) : "ok",
                         r[1] && RAY_IS_ERR(r[1]) ? ray_err_code(r[1]) : "ok");
        for (int gi = 0; gi < 2; gi++) if (r[gi]) { if (RAY_IS_ERR(r[gi])) ray_error_free(r[gi]); else ray_release(r[gi]); }
        TEST_ASSERT_FMT(ok, "%s: answers differ", verbs[i]);
    }
    /* the slot-passing builtins keep the encoded object (no decode) */
    ray_env_set(sT, t2);
    ray_t* xc = ray_eval_str("(xcols T ['u])");
    TEST_ASSERT_TRUE(xc && !RAY_IS_ERR(xc) && ray_table_get_col_enc(xc, ray_sym_intern("u", 1)) != NULL);
    ray_release(xc);
    ray_env_set(sT, NULL);
    ray_release(t0); ray_release(t2);
    PASS();
}

/* A left join that keeps the left rows in place passes the encoded column
 * a through as the same encoded object, nothing decoded, with the right
 * column beside it: over distinct right keys the lookup, and over a right
 * side with a duplicate key no left row holds the pairs (every left row
 * one pair, in order: the identity case). */
static test_result_t test_left_join_lookup_encoded(void) {
    ray_t* t = bind_mixed_table();
    TEST_ASSERT_TRUE(t != NULL && !RAY_IS_ERR(t));
    int64_t sa = ray_sym_intern("a", 1);
    static const struct { const char* q; uint64_t lookups; } qs[] = {
        { "(left-join [b] t (table [b w] (list [10 0 15 5] [8 7 6 9])))", 1 },
        { "(left-join [b] t (table [b w] (list [10 0 -1 15 5 -1] [8 7 1 6 9 2])))", 0 },
    };
    for (size_t q = 0; q < sizeof qs / sizeof qs[0]; q++) {
        ray_error_clear();
        ray_enc_counters_reset();
        uint64_t before = ray_join_left_lookups;
        ray_t* r = ray_eval_str(qs[q].q);
        ray_enc_counters_t c; ray_enc_counters_get(&c);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r) && r->type == RAY_TABLE, "%s", qs[q].q);
        TEST_ASSERT_FMT(ray_join_left_lookups == before + qs[q].lookups, "%s: lookups", qs[q].q);
        TEST_ASSERT_FMT(c.materialized == 0, "%s: decoded a", qs[q].q);
        TEST_ASSERT_TRUE(ray_table_get_col_enc(r, sa) != NULL);
        TEST_ASSERT_TRUE(ray_table_slot(r, sa) == ray_table_slot(t, sa));
        TEST_ASSERT_EQ_I(ray_table_nrows(r), 3000);
        /* b = 5i meets w for i in 0..3 (b 0 5 10 15: w 7 9 8 6), the rest null */
        ray_t* w = ray_table_col(r, ray_sym_intern("w", 1));
        ray_t* a = ray_table_col(r, sa);
        TEST_ASSERT_TRUE(w && a && !RAY_IS_ERR(w) && !RAY_IS_ERR(a));
        static const int64_t wv[4] = { 7, 9, 8, 6 };
        for (int64_t i = 0; i < 3000; i++) {
            TEST_ASSERT_EQ_I(((int64_t*)ray_data(a))[i], 3 * i);
            TEST_ASSERT_TRUE(ray_vec_is_null(w, i) == (i >= 4));
            if (i < 4) TEST_ASSERT_EQ_I(((int64_t*)ray_data(w))[i], wv[i]);
        }
        ray_release(r);
    }
    ray_release(t);
    PASS();
}

/* Builtins that never read the encoded column a do not decode it. */
static test_result_t test_tblop_sites_lazy(void) {
    ray_t* t = bind_mixed_table();
    TEST_ASSERT_TRUE(t != NULL && !RAY_IS_ERR(t));
    static const char* const good[] = {
        "(xcol t ['x 'y])", "(xcols t ['a 'b])", "(fkeys t)", "(modify t 'b (fn [c] c))",
    };
    for (size_t i = 0; i < sizeof good / sizeof *good; i++) {
        ray_error_clear();
        ray_enc_counters_reset();
        ray_t* r = ray_eval_str(good[i]);
        ray_enc_counters_t c; ray_enc_counters_get(&c);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "%s: ran", good[i]);
        TEST_ASSERT_FMT(c.materialized == 0, "%s: must not decode column a", good[i]);
        ray_release(r);
    }
    ray_release(t);
    PASS();
}

/* A recursive program with provenance over an EDB loaded from generation 0
 * and 2 derives the same relation and the same proofs; so does a query over
 * env-bound tables. */
static ray_t* t29_dl_run(ray_t* edge, ray_t** prov_off, ray_t** prov_data) {
    dl_program_t* prog = dl_program_new();
    if (!prog) return NULL;
    prog->flags |= DL_FLAG_PROVENANCE;
    dl_add_edb(prog, "edge", edge, 2);
    dl_rule_t r0; dl_rule_init(&r0, "path", 2);
    dl_rule_head_var(&r0, 0, 0); dl_rule_head_var(&r0, 1, 1);
    int b = dl_rule_add_atom(&r0, "edge", 2);
    dl_body_set_var(&r0, b, 0, 0); dl_body_set_var(&r0, b, 1, 1);
    r0.n_vars = 2;
    dl_add_rule(prog, &r0);
    dl_rule_t r1; dl_rule_init(&r1, "path", 2);
    dl_rule_head_var(&r1, 0, 0); dl_rule_head_var(&r1, 1, 2);
    int b0 = dl_rule_add_atom(&r1, "path", 2);
    dl_body_set_var(&r1, b0, 0, 0); dl_body_set_var(&r1, b0, 1, 1);
    int b1 = dl_rule_add_atom(&r1, "edge", 2);
    dl_body_set_var(&r1, b1, 0, 1); dl_body_set_var(&r1, b1, 1, 2);
    r1.n_vars = 3;
    dl_add_rule(prog, &r1);
    ray_t* out = NULL;
    if (dl_eval(prog) == 0) {
        out = dl_query(prog, "path");
        if (out) ray_retain(out);
        ray_t* o = dl_get_provenance_src_offsets(prog, "path");
        ray_t* d = dl_get_provenance_src_data(prog, "path");
        *prov_off = o ? (ray_retain(o), o) : NULL;
        *prov_data = d ? (ray_retain(d), d) : NULL;
    }
    dl_program_free(prog);
    return out;
}

static test_result_t test_datalog_sites_gen2_equal(void) {
    static const char* const nm[2] = { "s", "d" };
    static const int64_t mul[2] = { 1, 1 };
    ray_t* e[2]; ray_t* out[2]; ray_t* po[2] = { NULL, NULL }; ray_t* pd[2] = { NULL, NULL };
    for (int gi = 0; gi < 2; gi++) {
        e[gi] = t29_disk(gi ? ray_test_tmp(CS_TMP "/e2") : ray_test_tmp(CS_TMP "/e0"), nm, mul, 2, 30, gi ? 2 : 0);
        TEST_ASSERT_TRUE(e[gi] && !RAY_IS_ERR(e[gi]));
        /* d = s + 1: shift the destination column through a derived table */
        ray_t* s = ray_table_col(e[gi], ray_sym_intern("s", 1));
        ray_t* dd = ray_vec_new(RAY_I64, 30); dd->len = 30;
        for (int64_t i = 0; i < 30; i++) ((int64_t*)ray_data(dd))[i] = ((int64_t*)ray_data(s))[i] + 1;
        ray_t* te = ray_table_new(2);
        ray_t* sc = gi ? ray_table_get_col_enc(e[gi], ray_sym_intern("s", 1)) : s;
        te = ray_table_add_col(te, ray_sym_intern("s", 1), sc);
        te = ray_table_add_col(te, ray_sym_intern("d", 1), dd);
        ray_release(dd);
        ray_release(e[gi]);
        e[gi] = te;
        out[gi] = t29_dl_run(e[gi], &po[gi], &pd[gi]);
    }
    TEST_ASSERT_TRUE(ray_table_get_col_enc(e[1], ray_sym_intern("s", 1)) != NULL);
    TEST_ASSERT_TRUE(out[0] && out[1] && ray_table_nrows(out[0]) == 30 * 31 / 2);
    TEST_ASSERT_TRUE(t29_same(out[0], out[1]));
    TEST_ASSERT_TRUE(po[0] && po[1] && t29_same(po[0], po[1]));
    TEST_ASSERT_TRUE(pd[0] && pd[1] && t29_same(pd[0], pd[1]));
    for (int gi = 0; gi < 2; gi++) { ray_release(out[gi]); ray_release(po[gi]); ray_release(pd[gi]); ray_release(e[gi]); }
    PASS();
}

static test_result_t test_datalog_query_gen2_equal(void) {
    static const char* const nm3[3] = { "e", "a", "v" };
    static const int64_t mul3[3] = { 1, 1, 10 };
    static const char* const nm2[2] = { "p", "q" };
    static const int64_t mul2[2] = { 1, 100 };
    ray_t* r[2];
    for (int gi = 0; gi < 2; gi++) {
        ray_t* db = t29_disk(gi ? ray_test_tmp(CS_TMP "/q2") : ray_test_tmp(CS_TMP "/q0"), nm3, mul3, 3, 50, gi ? 2 : 0);
        ray_t* ex = t29_disk(gi ? ray_test_tmp(CS_TMP "/x2") : ray_test_tmp(CS_TMP "/x0"), nm2, mul2, 2, 50, gi ? 2 : 0);
        TEST_ASSERT_TRUE(db && ex && !RAY_IS_ERR(db) && !RAY_IS_ERR(ex));
        if (gi) TEST_ASSERT_TRUE(ray_table_get_col_enc(ex, ray_sym_intern("p", 1)) != NULL);
        ray_env_set(ray_sym_intern("qdb", 3), db);
        ray_env_set(ray_sym_intern("extra", 5), ex);
        ray_error_clear();
        r[gi] = ray_eval_str("(query qdb (find ?x ?b) (where (eav ?x ?p ?v) (extra ?x ?b)))");
        ray_env_set(ray_sym_intern("qdb", 3), NULL);
        ray_env_set(ray_sym_intern("extra", 5), NULL);
        ray_release(db); ray_release(ex);
    }
    TEST_ASSERT_TRUE(r[0] && r[1] && !RAY_IS_ERR(r[0]) && !RAY_IS_ERR(r[1]));
    TEST_ASSERT_EQ_I((int)ray_table_nrows(r[0]), 50);
    TEST_ASSERT_TRUE(t29_same(r[0], r[1]));
    ray_release(r[0]); ray_release(r[1]);
    PASS();
}

/* Update, delete, upsert refusal and the live-tail insert over a parted table
 * whose segments are partly or wholly encoded give the generation-0 answer:
 * the verbs read the encoded wrappers through the accessors. */
static test_result_t test_dml_parted_gen2(void) {
    static const unsigned masks[] = { 0, 7, 5 };
    static const char* const qs[] = {
        "(sum (at (update {a: (* a 2) from: pt where: (> b 6)}) 'a))",
        "(sum (at (update {a: (+ a b) from: pt}) 'a))",
        "(count (delete {from: pt where: (== b 6)}))",
        "(sum (at (delete {from: pt where: (== b 6)}) 'a))",
        "(count (insert pt 2024.01.03 (list 7 8)))",
        "(sum (at (insert pt 2024.01.04 (list 7 8)) 'b))",
    };
    int64_t want[sizeof qs / sizeof *qs];
    for (int m = 0; m < 3; m++) {
        char logical[64]; snprintf(logical, sizeof logical, CS_TMP "/dp%d", m);
        const char* dir = ray_test_tmp(logical);
        ray_t* t = pdb_make(dir, masks[m], false);
        TEST_ASSERT_NOT_NULL(t);
        if (m) TEST_ASSERT_TRUE(ray_table_get_col_enc(t, ray_sym_intern("a", 1)) != NULL);
        ray_env_set(ray_sym_intern("pt", 2), t);
        ray_release(t);
        int64_t sum0 = ev_i64("(sum (at pt 'a))"), sumb0 = ev_i64("(sum (at pt 'b))");
        TEST_ASSERT_TRUE(sum0 != INT64_MIN && sumb0 != INT64_MIN);
        for (size_t i = 0; i < sizeof qs / sizeof *qs; i++) {
            int64_t v = ev_i64(qs[i]);
            TEST_ASSERT_FMT(v != INT64_MIN, "%s (mask %u): %s", qs[i], masks[m], ev_code(qs[i]));
            if (m == 0) want[i] = v;
            else TEST_ASSERT_FMT(v == want[i], "%s (mask %u): %lld vs %lld", qs[i], masks[m],
                                 (long long)v, (long long)want[i]);
        }
        TEST_ASSERT_STR_EQ(ev_code("(upsert pt 'a (list 1 2))"), "nyi");
        /* the by-value verbs left the bound table as it was */
        TEST_ASSERT_EQ_I(ev_i64("(count pt)"), 9000);
        TEST_ASSERT_EQ_I(ev_i64("(sum (at pt 'a))"), sum0);
        TEST_ASSERT_EQ_I(ev_i64("(sum (at pt 'b))"), sumb0);
        ray_env_set(ray_sym_intern("pt", 2), NULL);
    }
    PASS();
}

/* The live-tail insert still refuses a parted target whose column-list
 * container is not canonical (a LIST with zero attrs, as long as the schema),
 * and accepts the canonical one. */
static test_result_t test_parted_insert_container(void) {
    ray_t* t = pdb_make(ray_test_tmp(CS_TMP "/pc"), 7, false);
    TEST_ASSERT_NOT_NULL(t);
    ray_env_set(ray_sym_intern("pt", 2), t);
    ray_t* cols = ((ray_t**)ray_data(t))[1];       /* test-only container edits, restored */
    const char* q = "(insert pt 2024.01.03 (list 7 8))";
    uint8_t a0 = cols->attrs;
    cols->attrs = 1;
    ray_error_clear();
    TEST_ASSERT_STR_EQ(ev_code(q), "corrupt");
    cols->attrs = a0;
    int8_t t0 = cols->type;
    cols->type = RAY_I64;
    TEST_ASSERT_STR_EQ(ev_code(q), "corrupt");
    cols->type = t0;
    int64_t n0 = cols->len;
    cols->len = n0 + 1;
    TEST_ASSERT_STR_EQ(ev_code(q), "corrupt");
    cols->len = n0;
    TEST_ASSERT_EQ_I(ev_i64("(count (insert pt 2024.01.03 (list 7 8)))"), 9001);
    ray_env_set(ray_sym_intern("pt", 2), NULL);
    ray_release(t);
    PASS();
}

/* A vector descriptor whose payload lies outside its chunk (#3504): an
 * offset or a length of 2^40, or an offset near 2^64 that wraps, answers
 * `corrupt` from every reader of the vector instead of reading outside the
 * mapping: the full read, a range read, a point read (one row, a batch,
 * a STR cell).  Vector 1 damaged under a RAW vector 0 also reaches the
 * read-ahead of ray_enccol_raw_view, which reads every RAW payload of the
 * chunk when vector 0 is viewed: vector 0 still reads.  The file is
 * replaced, not patched in place, as a restore would leave it. */
static bool pe_replace(const char* path, long off, uint64_t v) {
    size_t n = 0;
    uint8_t* b = slurp(path, &n);
    if (!b || off < 0 || (size_t)off + 8 > n) { free(b); return false; }
    memcpy(b + off, &v, 8);
    bool ok = remove(path) == 0;
    FILE* f = ok ? fopen(path, "wb") : NULL;
    ok = f && fwrite(b, 1, n, f) == n;
    if (f) ok = fclose(f) == 0 && ok;
    free(b);
    return ok;
}
static const char* pe_code(ray_t* r) {
    static char code[16];
    snprintf(code, sizeof code, "%s", (r && RAY_IS_ERR(r)) ? ray_err_code(r) : "");
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return code;
}
static int64_t pe_val(int64_t i) {                     /* splitmix64: no codec beats RAW */
    uint64_t z = (uint64_t)i * 0x9E3779B97F4A7C15ull + 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return (int64_t)(z ^ (z >> 31));
}
static test_result_t test_payload_extent_corrupt(void) {
    /* I64 twice: chunk 0 is VALUE_DICT coded (the dictionary is trained on
     * it), chunk 1's values miss the dictionary and are RAW */
    static const char* const cols[] = {
        "pe_i64", "pe_i64",
        "(map (fn [x] (format \"row %-30 of the column\" x)) (til 3000))",   /* STR, pooled */
        "(guid 3000)",
    };
    static const int8_t types[] = { RAY_I64, RAY_I64, RAY_STR, RAY_GUID };
    static const int chunks[] = { 0, 1, 0, 0 };
    const struct { long field; uint64_t v; } cases[] = {
        { (long)offsetof(ray_enc_desc_t, payload_off),   (uint64_t)1 << 40 },
        { (long)offsetof(ray_enc_desc_t, payload_bytes), (uint64_t)1 << 40 },
        { (long)offsetof(ray_enc_desc_t, payload_off),   UINT64_MAX - 615 },   /* wraps: base - 616 */
    };
    char dir[1024], vp[sizeof dir + 2], src[2048];
    const int64_t ni = RAY_ENC_CHUNK + 3000;
    ray_t* iv = ray_vec_new(RAY_I64, ni);
    TEST_ASSERT_TRUE(iv && !RAY_IS_ERR(iv));
    iv->len = ni;
    for (int64_t i = 0; i < ni; i++) ((int64_t*)ray_data(iv))[i] = pe_val(i);
    ray_env_set(ray_sym_intern("pe_i64", 6), iv);
    ray_release(iv);
    for (int t = 0; t < 4; t++)
        for (size_t k = 0; k < sizeof cases / sizeof *cases; k++)
            for (int j = 0; j < 2; j++) {
                /* a table of its own: a save over one already read keeps generations */
                char logical[64]; snprintf(logical, sizeof logical, CS_TMP "/pe%d%zu%d", t, k, j);
                snprintf(dir, sizeof dir, "%s", ray_test_tmp(logical));
                snprintf(vp, sizeof vp, "%s/v", dir);
                snprintf(src, sizeof src, "(.db.splayed.set \"%s\" (table [v] (list %s)) {compress: true})", dir, cols[t]);
                TEST_ASSERT_STR_EQ(ev_code(src), "");
                snprintf(src, sizeof src, "(count (ser (at (.db.splayed.get \"%s\") 'v)))", dir);
                TEST_ASSERT_STR_EQ(ev_code(src), "");                         /* undamaged: reads */
                size_t n = 0;
                uint8_t* b = slurp(vp, &n);
                const int ch = chunks[t];
                TEST_ASSERT_FMT(b != NULL, "config %d case %zu vector %d: %s unreadable", t, k, j, vp);
                TEST_ASSERT_TRUE(n >= RAY_ENC_DIR_OFF + (ch + 1) * sizeof(ray_enc_dirent_t));
                ray_enc_dirent_t de; memcpy(&de, b + RAY_ENC_DIR_OFF + ch * sizeof de, sizeof de);
                TEST_ASSERT_TRUE(de.offset + sizeof(ray_enc_desc_t) <= n);
                ray_enc_desc_t d0; memcpy(&d0, b + de.offset, sizeof d0);
                free(b);
                TEST_ASSERT_EQ_I(d0.encoding, ch ? RAY_ENC_RAW : d0.encoding);   /* RAW: the read-ahead runs */
                const long at = (long)de.offset + j * (long)sizeof(ray_enc_desc_t) + cases[k].field;
                TEST_ASSERT_TRUE(pe_replace(vp, at, cases[k].v));
                TEST_ASSERT_FMT(strcmp(ev_code(src), "corrupt") == 0, "type %d case %zu vector %d: full read %s",
                                types[t], k, j, ev_code(src));
                ray_t* c = ray_col_mmap(vp);
                TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c) && c->type == RAY_ENCCOL);
                ray_enccol_t* e = ray_enccol_of(c);
                ray_col_src_t cs;
                TEST_ASSERT_NULL(ray_col_src_bind(c, &cs));
                ray_col_scratch_t sc; ray_col_scratch_init(&sc);
                ray_col_range_t r;
                const int64_t r0 = (int64_t)ch * RAY_ENC_CHUNK;
                const int64_t bad = r0 + (int64_t)j * RAY_ENC_VEC + 7, good = r0 + (int64_t)(1 - j) * RAY_ENC_VEC + 7;
                TEST_ASSERT_STR_EQ(pe_code(ray_col_range(&cs, good, 5, &sc, &r)), "");
                TEST_ASSERT_FMT(strcmp(pe_code(ray_col_range(&cs, bad, 5, &sc, &r)), "corrupt") == 0,
                                "type %d case %zu vector %d: range", types[t], k, j);
                if (types[t] == RAY_I64) {
                    int64_t x = 0, xs[2], rows[2] = { bad, bad + 1 };
                    ray_t* err = NULL;
                    TEST_ASSERT_EQ_I(ray_enccol_point_i64(e, good, &x, &err), 1);
                    TEST_ASSERT_EQ_I(x, pe_val(good));
                    TEST_ASSERT_EQ_I(ray_enccol_point_i64(e, bad, &x, &err), -1);
                    TEST_ASSERT_STR_EQ(pe_code(err), "corrupt");
                    err = NULL;
                    TEST_ASSERT_EQ_I(ray_enccol_points_i64(e, rows, 2, 0, xs, &err), -1);
                    TEST_ASSERT_STR_EQ(pe_code(err), "corrupt");
                    int64_t got = 0;
                    uint8_t dst[RAY_ENC_VEC * 8];
                    TEST_ASSERT_FMT(strcmp(pe_code(ray_col_range_into(&cs, bad - 7, RAY_ENC_VEC, &sc,
                                                                      0, dst, &got)), "corrupt") == 0,
                                    "case %zu vector %d: range into", k, j);
                }
                if (types[t] == RAY_STR) {
                    ray_enc_cellbuf_t cb = { 0 };
                    const char* sp = NULL; uint32_t sl = 0;
                    TEST_ASSERT_STR_EQ(pe_code(ray_enccol_str_cell(e, good, &cb, &sp, &sl)), "");
                    TEST_ASSERT_FMT(strcmp(pe_code(ray_enccol_str_cell(e, bad, &cb, &sp, &sl)), "corrupt") == 0,
                                    "case %zu vector %d: cell", k, j);
                    if (cb.heap) ray_free_raw(cb.p);
                }
                ray_t* m = ray_enccol_materialize(c);                  /* borrowed, or an owned error */
                TEST_ASSERT_TRUE(m && RAY_IS_ERR(m));
                TEST_ASSERT_STR_EQ(pe_code(m), "corrupt");
                ray_col_scratch_free(&sc);
                ray_release(c);
            }
    ray_env_set(ray_sym_intern("pe_i64", 6), NULL);
    PASS();
}

/* A join over a parted table whose segments are partly or wholly encoded
 * (join_parted_seg_count, join_table_has_parted_col, the per-segment and
 * flatten routes) gives the generation-0 answer, on either side. */
static test_result_t test_join_sites_parted(void) {
    ray_t* t0 = pdb_make(ray_test_tmp(CS_TMP "/jp0"), 0, false);
    TEST_ASSERT_NOT_NULL(t0);
    static const unsigned masks[] = { 7, 5 };
    int64_t pv[3000], cv[3000];
    for (int64_t i = 0; i < 3000; i++) { pv[i] = 5 * i + (i % 3); cv[i] = i; }
    ray_t* P = t29_plain("b", pv, "c", cv, 3000);
    for (int m = 0; m < 2; m++) {
        char logical[64]; snprintf(logical, sizeof logical, CS_TMP "/jp%d", m + 1);
        const char* dir = ray_test_tmp(logical);
        ray_t* tm = pdb_make(dir, masks[m], false);
        TEST_ASSERT_NOT_NULL(tm);
        for (int c = 0; c < 6; c++) {
            int kind = c % 3 == 2 ? 1 : 0;
            uint8_t jt = c % 3 == 1 ? 1 : 0;
            bool parted_left = c < 3;
            ray_t* r0 = parted_left ? t29_join(t0, P, kind, "b", "b", jt, NULL) : t29_join(P, t0, kind, "b", "b", jt, NULL);
            ray_t* rm = parted_left ? t29_join(tm, P, kind, "b", "b", jt, NULL) : t29_join(P, tm, kind, "b", "b", jt, NULL);
            bool ok = r0 && rm && !RAY_IS_ERR(r0) && !RAY_IS_ERR(rm) && t29_same(r0, rm);
            if (r0) { if (RAY_IS_ERR(r0)) ray_error_free(r0); else ray_release(r0); }
            if (rm) { if (RAY_IS_ERR(rm)) ray_error_free(rm); else ray_release(rm); }
            TEST_ASSERT_FMT(ok, "mask %u case %d: answers differ", masks[m], c);
        }
        ray_release(tm);
    }
    ray_release(P); ray_release(t0);
    PASS();
}

/* ---- Task 30: query.c helpers before the select implementation ---- */

/* A scalar aggregate over a column large enough to record CHUNK_ZONE:
 * planning must not materialize it to read the synthesized zone. */
static test_result_t test_scalar_agg_planning_zoned(void) {
    TEST_ASSERT_STR_EQ(ev_code("(set t (table ['v] (list (til 70000))))"), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/za\" t {compress: true})")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set u (.db.splayed.get \"" CS_TMP "/za\"))")), "");
    ray_col_meta_t m;
    ray_t* u = ray_eval_str("u");
    TEST_ASSERT_TRUE(ray_table_col_meta(u, ray_sym_intern("v", 1), &m) && m.index_kind == RAY_IDX_CHUNK_ZONE);
    ray_release(u);
    static const char* const qs[] = {
        "(select {s: (sum v) from: u})", "(select {m: (max v) n: (min v) from: u})", "(select {c: (count v) a: (avg v) from: u})", NULL,
    };
    for (int i = 0; qs[i]; i++) {
        ray_enc_counters_reset();
        ray_t* r = ray_eval_str(qs[i]);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "query %d", i);
        ray_release(r);
        ray_enc_counters_t c; ray_enc_counters_get(&c);
        /* P2 Task 10 (finding C3): answered during planning from the
         * directory, as generation 0 answers from its zone, so the query
         * never reaches ray_execute (UINT64_MAX) and nothing decodes. */
        TEST_ASSERT_FMT(c.at_first_exec == UINT64_MAX && c.materialized == 0,
                        "query %d: %llu materialized, at first exec %llu", i,
                        (unsigned long long)c.materialized, (unsigned long long)c.at_first_exec);
    }
    ray_t* r = ray_eval_str("(sum (at u 'v))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->i64 == (int64_t)69999 * 70000 / 2);
    ray_release(r);
    PASS();
}

/* DAG construction names columns by metadata: over a generation-2 table,
 * compiling every name form succeeds without decoding, and the DAG runs. */
static test_result_t test_dag_presence_without_decode(void) {
    ray_t* t = ex_table(3000);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    static const char* const forms[] = { "a", "(+ a 1)", "(sum (+ a 1))", "'a", "(neg a)", NULL };
    for (int i = 0; forms[i]; i++) {
        ray_graph_t* g = ray_graph_new(t);
        ray_t* e = ray_parse(forms[i]);
        ray_enc_counters_reset();
        ray_op_t* dag = compile_expr_dag(g, e);
        ray_enc_counters_t c; ray_enc_counters_get(&c);
        TEST_ASSERT_FMT(dag != NULL, "form %s: compiled", forms[i]);
        TEST_ASSERT_FMT(c.materialized == 0, "form %s: construction decoded", forms[i]);
        if (dag) {
            ray_error_clear();
            ray_t* r = ray_execute(g, ray_optimize(g, dag));
            if (r && ray_is_lazy(r)) r = ray_lazy_materialize(r);
            bool ran = r && !RAY_IS_ERR(r);
            if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
            if (!ran) { ray_release(e); ray_graph_free(g); ray_release(t); }
            TEST_ASSERT_FMT(ran, "form %s: ran", forms[i]);
        }
        ray_release(e);
        ray_graph_free(g);
    }
    /* an absent name is still absent: a column of another table is not found */
    ray_graph_t* g = ray_graph_new(t);
    ray_t* e = ray_parse("nosuchcol");
    ray_op_t* dag = compile_expr_dag(g, e);
    ray_t* r = dag ? ray_execute(g, ray_optimize(g, dag)) : NULL;
    TEST_ASSERT_TRUE(!dag || (r && RAY_IS_ERR(r)));
    if (r && RAY_IS_ERR(r)) ray_error_free(r);
    ray_release(e);
    ray_graph_free(g);
    ray_release(t);
    PASS();
}

/* Queries over the helpers of this part, on a table read from generation-0
 * and generation-2 files, give the same answer. */
static test_result_t test_query_helpers_gen2_equal(void) {
    TEST_ASSERT_STR_EQ(ev_code("(set t (table ['k 'm 'v 's] (list (% (til 80000) 7) (% (til 80000) 5) (% (* (til 80000) 13) 1000) (take ['aa 'bb 'cc 'dd] 80000))))"), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/q0\" t {compress: false})")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/q2\" t {compress: true})")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set u0 (.db.splayed.get \"" CS_TMP "/q0\"))")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set u2 (.db.splayed.get \"" CS_TMP "/q2\"))")), "");
    ray_t* u2 = ray_eval_str("u2");
    TEST_ASSERT_TRUE(u2 && ray_table_get_col_enc(u2, ray_sym_intern("v", 1)) != NULL);
    ray_release(u2);
    static const char* const qs[] = {
        "(select {c: (count (distinct v)) by: k from: %s})",
        "(select {c: (count (distinct v)) by: [k m] from: %s})",
        "(select {c: (count (distinct v)) by: k from: %s where: (> v 100)})",
        "(select {s: (sum v) a: (avg v) by: k from: %s desc: s take: 3})",
        "(select {s: (sum v) by: [k m] from: %s asc: s take: 4})",
        "(select {c: (count v) from: %s where: (== k 3)})",
        "(select {c: (count v) from: %s where: (> v 500)})",
        "(select {c: (count v) by: s from: %s})",
        "(select {c: (count v) by: (+ k 1) from: %s})",
        "(select {x: (+ (sum v) (count v)) by: k from: %s})",
        "(select {x: (med v) y: (max v) by: k from: %s})",
        "(select {k: k w: (+ v 1) from: %s take: 5})",
        "(select {w: (* v 2) from: %s where: (< k 2) take: 6})",
        "(select {s: (sum v) m: (min v) from: %s})",
        NULL,
    };
    for (int i = 0; qs[i]; i++) {
        char q0[256], q2[256];
        snprintf(q0, sizeof q0, qs[i], "u0");
        snprintf(q2, sizeof q2, qs[i], "u2");
        ray_t* a = ray_eval_str(q0);
        ray_t* b = ray_eval_str(q2);
        bool ok = a && b && !RAY_IS_ERR(a) && !RAY_IS_ERR(b) && cp_fmt_same(a, b);
        if (!ok) fprintf(stderr, "query_helpers_gen2_equal: %s\n", q2);
        if (a && RAY_IS_ERR(a)) ray_error_free(a); else if (a) ray_release(a);
        if (b && RAY_IS_ERR(b)) ray_error_free(b); else if (b) ray_release(b);
        TEST_ASSERT_FMT(ok, "query %d", i);
    }
    PASS();
}

/* ---- Task 31: ray_select_impl ---- */

/* The slice-group probe reads the key's index only after metadata admits it
 * (a SYM key with a HASH or PART index).  The HASH-indexed SYM key is saved
 * as generation 2 with its index rebuilt over the target ids, so the probe
 * reads the index its materialization attaches; the slice route runs over
 * an encoded aggregate column. */
static test_result_t test_select_slice_probe_route(void) {
    static const char* const cols[] = { "f", NULL };
    for (int c = 0; cols[c]; c++) {
        TEST_ASSERT_STR_EQ(ev_code("(set SY ['aa 'bb 'cc 'dd 'ee 'ff 'gg 'hh])"), "");
        TEST_ASSERT_STR_EQ(ev_code("(set KS (as 'SYM (at SY (% (til 4000) 8))))"), "");
        TEST_ASSERT_STR_EQ(ev_code("(set FF (* 0.5 (as 'F64 (% (til 4000) 64))))"), "");
        TEST_ASSERT_STR_EQ(ev_code("(set TI (table [s f] (list (.attr.set 'grouped KS) FF)))"), "");
        TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/sp\" TI {compress: true})")), "");
        char p[1024]; TEST_PATHF(p, "%s/sp/%s", ray_test_tmp(CS_TMP), cols[c]);
        TEST_ASSERT_EQ_U(file_gen(p), 2);
        TEST_ASSERT_EQ_U(file_gen(ray_test_tmp(CS_TMP "/sp/s")), 2);   /* the HASH-indexed SYM key */
        TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set TL (.db.splayed.get \"" CS_TMP "/sp\"))")), "");
        uint64_t hits0 = ray_idx_hits[IDX_SITE_GROUP_SLICE];
        ray_error_clear();
        ray_t* r = ray_eval_str("(select {sv: (sum f) c: (count f) from: TL by: s asc: s where: (in s ['aa 'cc])})");
        TEST_ASSERT_FMT(ray_idx_hits[IDX_SITE_GROUP_SLICE] == hits0 + 1, "the slice route ran %llu times",
                        (unsigned long long)(ray_idx_hits[IDX_SITE_GROUP_SLICE] - hits0));
        bool ok = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE && ray_table_nrows(r) == 2;
        if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
        TEST_ASSERT_FMT(ok, "%s: two groups", cols[c]);
    }
    PASS();
}

/* by-dict values and computed keys bind only the encoded columns they name:
 * over a 20-column generation-2 table each query materializes exactly the
 * columns it references, and answers as generation 0 does. */
static test_result_t test_select_bydict_binds_referenced(void) {
    TEST_ASSERT_STR_EQ(ev_code("(set t (table ['k1 'k2 'a 'c03 'c04 'c05 'c06 'c07 'c08 'c09 'c10 'c11 'c12 'c13 'c14 'c15 'c16 'c17 'c18 'c19] "
        "(list (% (til 70000) 7) (% (til 70000) 5) (% (* 3 (til 70000)) 1001) (til 70000) (til 70000) (til 70000) (til 70000) (til 70000) "
        "(til 70000) (til 70000) (til 70000) (til 70000) (til 70000) (til 70000) (til 70000) (til 70000) (til 70000) (til 70000) (til 70000) (til 70000))))"), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/w0\" t {compress: false})")), "");
    TEST_ASSERT_STR_EQ(ev_code("(set lam_k2 (fn [] (% k2 2)))"), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/w2\" t {compress: true})")), "");
    static const struct { const char* q; uint64_t cols; } qs[] = {
        { "(select {c: (count a) by: {k1: k1 k2: k2} from: %s})",              0 },  /* P2 Task 13: v2 reads keys by range */
        { "(select {s: (sum a) by: {k1: k1 k2: k2} from: %s})",                0 },  /* P2 Task 13 */
        { "(select {c: (count a) by: {m: (%% a 3)} from: %s})",                1 },
        { "(select {s: (sum a) by: {k1: k1 m: (%% k2 3)} from: %s})",          1 },  /* P2 Task 13: the computed key materializes k2 */
        { "(select {s: (sum a) by: {g: k2} from: %s where: (> a 10)})",        1 },  /* P2 Task 13: a reads by range; the renamed key {g: k2} materializes k2 */
        { "(select {d: (count (distinct a)) by: (%% k2 3) from: %s})",         2 },
        { "(select {c: (count a) by: {g: (lam_k2)} from: %s})",                1 },  /* the helper's body reads k2 (#3528) */
        { NULL, 0 },
    };
    for (int i = 0; qs[i].q; i++) {
        char q0[256], q2[256];
        snprintf(q0, sizeof q0, qs[i].q, "u0");
        snprintf(q2, sizeof q2, qs[i].q, "u2");
        TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set u0 (.db.splayed.get \"" CS_TMP "/w0\"))")), "");
        TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set u2 (.db.splayed.get \"" CS_TMP "/w2\"))")), "");
        ray_t* a = ray_eval_str(q0);
        ray_enc_counters_reset();
        ray_t* b = ray_eval_str(q2);
        ray_enc_counters_t c; ray_enc_counters_get(&c);
        bool same = a && b && !RAY_IS_ERR(a) && !RAY_IS_ERR(b) && t29_same(a, b);
        if (a && RAY_IS_ERR(a)) ray_error_free(a); else if (a) ray_release(a);
        if (b && RAY_IS_ERR(b)) ray_error_free(b); else if (b) ray_release(b);
        TEST_ASSERT_FMT(same, "%s: answers differ", q2);
        TEST_ASSERT_FMT(c.materialized == qs[i].cols, "%s: materialized %llu, references %llu",
                        q2, (unsigned long long)c.materialized, (unsigned long long)qs[i].cols);
    }
    PASS();
}

/* A select over a generation-2 table materializes exactly the columns it
 * references, never the table's width, for where, by, aggregate and take
 * shapes. */
static test_result_t test_select_decodes_referenced_only(void) {
    TEST_ASSERT_STR_EQ(ev_code("(set t (table ['k 'm 'v 'w 'x 'y] (list (% (til 80000) 7) (% (til 80000) 5) (% (* (til 80000) 13) 1000) (% (til 80000) 11) (til 80000) (* 2 (til 80000)))))"), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/rr\" t {compress: true})")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set u2 (.db.splayed.get \"" CS_TMP "/rr\"))")), "");
    static const char* const cn[] = { "k", "m", "v", "w", "x", "y" };
    for (int c = 0; c < 6; c++) {
        ray_t* u = ray_eval_str("u2");
        bool enc = u && ray_table_get_col_enc(u, ray_sym_intern(cn[c], 1)) != NULL;
        ray_release(u);
        TEST_ASSERT_FMT(enc, "column %s is encoded", cn[c]);
    }
    static const struct { const char* q; uint64_t cols; } qs[] = {
        { "(select {c: (count v) from: u2 where: (> v 100)})",                0 },  /* P2 Task 10: the scalar route range-reads */
        { "(select {s: (sum v) from: u2 where: (== k 3)})",                   0 },  /* P2: k's consult reads the directory; Task 10: v by range */
        { "(select {from: u2 where: (== k 3)})",                              0 },  /* every column is output: gathered by range (P3 Task 6) */
        { "(select {s: (sum v) by: k from: u2})",                             0 },  /* P2 Task 13: v2 reads by range */
        { "(select {s: (sum v) c: (max w) by: [k m] from: u2})",              0 },  /* P2 Task 13 */
        { "(select {s: (sum v) by: k from: u2 where: (> w 5)})",              0 },  /* P2: w's consult reads the directory; P3 Task 6: the compact gathers by range */
        { "(select {s: (sum v) by: k from: u2 desc: s take: 2})",             0 },  /* P2 Task 13 */
        { "(select {d: (med v) e: (first w) from: u2})",                      1 },  /* P2 Task 10: med reads plain v, first w by range */
        { "(select {d: (avg v) e: (dev w) from: u2 where: (< x 1000)})",      0 },  /* P2: x's consult reads the directory; Task 10: v, w by range */
        { "(select {k: k v: v from: u2 take: 5})",                            0 },  /* #2273: the head gathers by range */
        { "(select {k: k v: v from: u2 where: (> w 5) take: 5})",             0 },  /* P2: the take scan range-reads w; P3 Task 6: k, v gathered */
        { "(select {v: v from: u2 desc: v take: 3})",                         0 },  /* the sort key read by range (fpk_rk_t) */
        { "(select {v: v x: x from: u2 where: (> w 5) asc: x take: 4})",      0 },  /* P2: the top-k scan range-reads w; the sort key x by range too */
        { "(select {z: (+ v x) from: u2 where: (> w 5)})",                    0 },  /* P2: a fused side range-reads; w's consult reads the directory */
        { NULL, 0 },
    };
    for (int i = 0; qs[i].q; i++) {
        ray_t* u = ray_eval_str(ray_test_tmp("(set u2 (.db.splayed.get \"" CS_TMP "/rr\"))"));   /* a fresh load: no cached decode */
        TEST_ASSERT_TRUE(u && !RAY_IS_ERR(u));
        ray_release(u);
        ray_enc_counters_reset();
        ray_t* r = ray_eval_str(qs[i].q);
        ray_enc_counters_t c; ray_enc_counters_get(&c);
        bool ok = r && !RAY_IS_ERR(r);
        if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
        TEST_ASSERT_FMT(ok, "%s: answered", qs[i].q);
        TEST_ASSERT_FMT(c.materialized == qs[i].cols, "%s: materialized %llu, references %llu",
                        qs[i].q, (unsigned long long)c.materialized, (unsigned long long)qs[i].cols);
    }
    PASS();
}

/* Generation 0 and 2 give the same answers over a broad set of select shapes. */
static test_result_t test_select_gen2_equal(void) {
    TEST_ASSERT_STR_EQ(ev_code("(set t (table ['k 'm 'v 'w 's 'f 'bl 'st 'h] (list (% (til 80000) 7) (% (til 80000) 5) (% (* (til 80000) 13) 1000) (- 40000 (til 80000)) (take ['aa 'bb 'cc 'dd] 80000) (* 0.5 (% (til 80000) 333)) "
        "(as 'BOOL (== 0 (% (til 80000) 3))) (as 'STR (take ['red 'green 'blue 'cyan 'magenta] 80000)) (% (til 80000) 60000))))"), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/e0\" t {compress: false})")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/e2\" t {compress: true})")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set u0 (.db.splayed.get \"" CS_TMP "/e0\"))")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set u2 (.db.splayed.get \"" CS_TMP "/e2\"))")), "");
    static const char* const qs[] = {
        "(select {from: %s})",
        "(select {from: %s where: (== k 3)})",
        "(select {from: %s take: 7})",
        "(select {from: %s take: -7})",
        "(select {from: %s asc: v take: 9})",
        "(select {from: %s desc: [k v] take: 9})",
        "(select {v: v w: w from: %s where: (> v 990) asc: w})",
        "(select {v: v w: w from: %s where: (> v 990) desc: w take: 5})",
        "(select {v: v from: %s where: (> w 0) take: 6})",
        "(select {v: v from: %s where: (> w 0) take: -6})",
        "(select {x: (+ v w) y: (* f 2) from: %s where: (< k 2) take: 8})",
        "(select {c: (count v) from: %s})",
        "(select {s: (sum v) a: (avg f) mn: (min w) mx: (max w) from: %s})",
        "(select {s: (sum v) d: (dev f) from: %s where: (in k [1 2])})",
        "(select {d: (med v) from: %s where: (== s 'bb)})",
        "(select {s: (sum v) by: k from: %s})",
        "(select {sv: (sum v) by: s from: %s})",
        "(select {sf: (sum f) c: (count v) by: [k s] from: %s})",
        "(select {s: (sum v) by: k from: %s where: (> w 100)})",
        "(select {s: (sum v) by: m from: %s where: (== s 'cc) desc: s})",
        "(select {s: (sum v) by: k from: %s asc: s take: 3})",
        "(select {f1: (first v) l1: (last w) by: k from: %s})",
        "(select {mx: (max f) mn: (min v) by: [m k] from: %s})",
        "(select {c: (count (distinct v)) by: m from: %s})",
        "(select {c: (count (distinct s)) by: k from: %s where: (> v 10)})",
        "(select {x: (+ v 1) by: k from: %s where: (< w -39990)})",
        "(select {s: (sum v) by: (%% w 3) from: %s})",
        "(select {s: (sum v) by: k from: %s where: (> v 500) desc: s take: 2})",
        "(select {a: (avg v) by: k from: %s where: (== s 'aa)})",
        "(select {v: v from: %s where: (and (> v 100) (< w 0)) asc: v take: 4})",
        "(select {k: k s: s from: %s where: (== v 13) take: 3})",
        "(select {q: (* v 2) r: (- w 1) from: %s where: (== k 6) desc: v take: 2})",
        "(select {from: %s by: k})",
        "(select {from: %s by: m})",
        "(select {s: (sum v) by: {k: k} from: %s})",
        "(select {s: (sum v) by: {kk: (+ k 1) mm: m} from: %s})",
        "(select {c: (count v) by: {k: k kk: (- k 1)} from: %s})",
        "(select {s: (sum v) by: bl from: %s})",
        "(select {from: %s by: bl})",
        "(select {x: (+ v 1) by: st from: %s where: (< w -39990)})",
        "(select {m: (max v) x: (+ v 1) by: st from: %s where: (< w -39980)})",
        "(select {from: %s by: st})",
        "(select {from: %s by: [k f] where: (< w -39900)})",
        "(select {from: %s by: k where: (< w -50000)})",
        "(select {from: %s by: s where: (< w -50000)})",
        "(select {from: %s by: st where: (< w -50000)})",
        "(select {s: (sum v) by: k from: %s where: (< w -50000)})",
        "(select {s: (sum v) by: (+ k 1) from: %s where: (< w -50000)})",
        "(select {s: (sum v) x: (+ v 1) by: k from: %s where: (< w -39990)})",
        "(select {c: (count (distinct v)) s: (sum w) by: h from: %s})",
        "(select {d: (count (distinct v)) by: (%% m 2) from: %s})",
        NULL,
    };
    for (int i = 0; qs[i]; i++) {
        char q0[256], q2[256];
        snprintf(q0, sizeof q0, qs[i], "u0");
        snprintf(q2, sizeof q2, qs[i], "u2");
        ray_t* a = ray_eval_str(q0);
        ray_t* b = ray_eval_str(q2);
        bool ok = a && b && !RAY_IS_ERR(a) && !RAY_IS_ERR(b) && t29_same(a, b) && cp_fmt_same(a, b);
        if (!ok) fprintf(stderr, "select_gen2_equal: %s\n", q2);
        if (a && RAY_IS_ERR(a)) ray_error_free(a); else if (a) ray_release(a);
        if (b && RAY_IS_ERR(b)) ray_error_free(b); else if (b) ray_release(b);
        TEST_ASSERT_FMT(ok, "query %d", i);
    }
    PASS();
}

/* ---- Task 31b: select over a parted table prunes before fetching ---- */

/* Select shapes over the parted table t; %s is the where predicate. */
static const char* const sp_shapes[] = {
    "(select {from: t where: %s})",
    "(select {s: (sum a) from: t where: %s})",
    "(select {c: (count a) from: t by: b where: %s})",
    "(select {a: a from: t where: %s take: 10})",
    "(select {a: a from: t where: %s take: -4})",
    "(select {a: a b: b from: t where: %s desc: a take: 5})",
    "(select {s: (sum a) m: (max b) by: date from: t where: %s})",
    "(select {c: (count b) from: t where: (and %s (> a 100))})",
    "(select {x: (+ a b) from: t where: %s})",
    "(select {from: t where: %s asc: b})",
    "(select {c: (count (distinct b)) by: date from: t where: %s})",
    /* shapes reading rows the where rejects, or positional: not pruned */
    "(select {r: (sums a) from: t where: %s})",
    "(select {r: (deltas b) from: t where: %s})",
    "(select {r: (- a (avg a)) from: t where: %s})",
    "(select {a: a from: t where: (and (> (count a) 6000) %s)})",
    "(select {c: (count (distinct date)) from: t where: %s})",
    "(select {s: (sum a) by: (sums b) from: t where: %s})",
    NULL,
};
/* Prunable predicates (the second rules every partition out). */
static const char* const sp_preds[] = {
    "(== date 2024.01.02)", "(> date 2024.01.03)", "(<= date 2024.01.02)",
    "(in date [2024.01.01 2024.01.03])", "(!= date 2024.01.02)", "(>= 2024.01.02 date)", NULL,
};

/* The query of shape i over predicate p; `unpruned` wraps the predicate in
 * an `or` with a `false` operand, which narrows no partition, so the whole
 * table is scanned. */
static ray_t* sp_eval(int i, const char* p, bool unpruned) {
    char pred[160], q[400];
    if (unpruned) snprintf(pred, sizeof pred, "(or false %s %s)", p, p);
    else snprintf(pred, sizeof pred, "%s", p);
    snprintf(q, sizeof q, sp_shapes[i], pred);
    return ray_eval_str(q);
}
static void sp_bind(ray_t* t) { ray_env_set(ray_sym_intern("t", 1), t); }

/* Both outcomes are errors with one code, or the same serialized value. */
static bool sp_same(ray_t* x, ray_t* y) {
    if (!x || !y) return false;
    if (RAY_IS_ERR(x) || RAY_IS_ERR(y))
        return RAY_IS_ERR(x) && RAY_IS_ERR(y) && strcmp(ray_err_code(x), ray_err_code(y)) == 0;
    return t29_same(x, y) && cp_fmt_same(x, y);
}

/* A select over a parted generation-2 table decodes only the surviving
 * partitions' referenced columns: the where on the partition key prunes
 * before any column is fetched.  Before this change the four shapes
 * materialized 6, 2, 6 and 3 segment columns; since P3 Task 6 the
 * surviving rows are gathered by range and only a sort key materializes. */
static test_result_t test_select_parted_prunes_fetch(void) {
    ray_t* t = pdb_make(ray_test_tmp(CS_TMP "/sp"), 7, false);
    ray_t* t0 = pdb_make(ray_test_tmp(CS_TMP "/sp0"), 0, false);
    TEST_ASSERT_TRUE(t && t0);
    ray_release(t);
    static const struct { const char* q; uint64_t cols; int64_t rows; } qs[] = {
        { "(select {from: t where: (== date 2024.01.02)})",                      0, 3000 },  /* a and b of 01.02, gathered by range (P3 Task 6) */
        { "(select {s: (sum a) from: t where: (== date 2024.01.02)})",           0, 1 },     /* P2 Task 10: the scalar route range-reads a of 01.02 */
        { "(select {c: (count a) from: t by: b where: (== date 2024.01.02)})",   0, 3000 },  /* P2 Task 14: the parted group reads a and b of 01.02 by range */
        { "(select {a: a from: t where: (<= date 2024.01.02) take: 10})",        0, 10 },    /* a of 01.01 and 01.02, gathered by range */
        { "(select {a: a from: t where: (<= date 2024.01.02) asc: b})",          2, 6000 },  /* the sort key b of 01.01, 01.02; a gathered */
        { "(select {c: (count a) from: t where: (> date 2024.01.03)})",          0, 1 },     /* the stand-in alone */
        { NULL, 0, 0 },
    };
    for (int i = 0; qs[i].q; i++) {
        t = ray_read_parted(ray_test_tmp(CS_TMP "/sp"), "t");                     /* a fresh load: nothing cached */
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        sp_bind(t);
        ray_release(t);
        ray_enc_counters_reset();
        ray_t* r = ray_eval_str(qs[i].q);
        ray_enc_counters_t c; ray_enc_counters_get(&c);
        sp_bind(t0);
        ray_t* r0 = ray_eval_str(qs[i].q);
        bool ok = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE && ray_table_nrows(r) == qs[i].rows;
        bool same = sp_same(r, r0);
        drop_out(r); drop_out(r0);
        TEST_ASSERT_FMT(ok, "%s: answered", qs[i].q);
        TEST_ASSERT_FMT(same, "%s: generation 0 and 2 agree", qs[i].q);
        TEST_ASSERT_FMT(c.materialized == qs[i].cols, "%s: materialized %llu, expected %llu",
                        qs[i].q, (unsigned long long)c.materialized, (unsigned long long)qs[i].cols);
    }
    sp_bind(NULL);
    ray_release(t0);
    PASS();
}

/* Row-local additions must really create the narrowed source, not just
 * return equal answers through the old full scan. The top-level OR used by
 * the reference cannot derive a necessary mask: its `false` operand narrows
 * no partition, so neither does the union.
 * No timing assertion, encoded-materialization count or physical-I/O claim. */
static test_result_t test_select_parted_prunes_local_shapes(void) {
    static const struct { const char* output; const char* pred; int64_t rows; bool pruned; } qs[] = {
        { "a: a", "(and (== date 2024.01.02) (not (< a 8)))", 2998, true },
        { "a: a", "(and (== date 2024.01.02) (or (< a 8) (> a 11992)))", 3, true },
        { "by: b f: (first a) l: (last a)", "(== date 2024.01.02)", 3000, true },
        { "c: (count (distinct a))", "(== date 2024.01.02)", 1, true },
        { "q: (if (< a 8) a 0)", "(== date 2024.01.02)", 3000, true },
        { "q: (if (< a 8) a 0Nl)", "(== date 2024.01.02)", 3000, true },
        { "q: (if (< a 8) a 0)", "(> date 2024.01.03)", 0, true },
        { "q: (if (< a 8) a 0)", "(>= date 2024.01.01)", 9000, false },
        { "a: a", "(and (>= date 2024.01.02) (> a (avg a)))", 3300, false },
        { "a: a", "(and (== date 2024.01.02) (== (and (> a 0) (< a 12000)) true))", 2999, true },
        { "by: b s: (sum (if (< a 8) a 0))", "(== date 2024.01.02)", 3000, true },
        /* an IF named like a column: pruned when no later output reads
         * that name (#1698) */
        { "a: (if (< a 8) a 0)", "(== date 2024.01.02)", 3000, true },
        { "b: (if (< a 8) a 0)", "(== date 2024.01.02)", 3000, true },
        { "a: (if (< a 8) a 0) z: a", "(== date 2024.01.02)", 3000, false },
        { "a: (if (< a 8) a 0) z: (+ b 1)", "(== date 2024.01.02)", 3000, true },
        { "b: (+ a 1) a: (if (< b 8) a 0)", "(== date 2024.01.02)", 3000, false },
        /* an IF beside other row-local outputs (#1181) */
        { "b: b a: a q: (if (or (< a 8) (> a 11990)) a 0)", "(== date 2024.01.02)", 3000, true },
        { "q: (if (< a 8) a b) r: (if (> b a) 1 0) s: (+ a b)", "(and (== date 2024.01.02) (> a 5))", 2998, true },
        { "q: (if (< a 8) a 0) r: (if (> a 11992) b a)", "(> date 2024.01.03)", 0, true },
        { "a: a q: (if (< a 8) a 0)", "(>= date 2024.01.01)", 9000, false },
        { "a: a q: (if (< a 8) a 0) take: 5", "(== date 2024.01.02)", 5, false },
        /* an IF operand in where: (#1181) */
        { "a: a", "(and (== date 2024.01.02) (> (if (< a 8) b a) 10))", 2997, true },
        { "a: a b: b", "(and (== date 2024.01.02) (== (if (< a 8) a b) (if (> a 4) b a)))", 3000, true },
        { "a: a", "(and (>= date 2024.01.02) (> (if (< a 8) b a) 10))", 5994, true },
        { "a: a", "(and (== date 2024.01.02) (> (if (< a 8) b (sum a)) 10))", 2998, false },
    };
    for (int gen = 0; gen < 2; gen++) {
        char path[1024];
        TEST_PATHF(path, "%s/local%d", ray_test_tmp(CS_TMP), gen);
        ray_t* t = pdb_make(path, gen ? 7 : 0, false);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        sp_bind(t);
        for (size_t i = 0; i < sizeof qs / sizeof qs[0]; i++) {
            char q[512], ref[768];
            snprintf(q, sizeof q, "(select {from: t where: %s %s})", qs[i].pred, qs[i].output);
            snprintf(ref, sizeof ref, "(select {from: t where: (or false %s %s) %s})",
                     qs[i].pred, qs[i].pred, qs[i].output);
#ifdef DEBUG
            (void)ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* r = ray_eval_str(q);
#ifdef DEBUG
            uint64_t created = ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* u = ray_eval_str(ref);
            bool structural = true;
#ifdef DEBUG
            structural = created == (uint64_t)qs[i].pruned &&
                         ray_query_test_parted_pruned_sources(true) == 0;
#endif
            bool values = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE &&
                          ray_table_nrows(r) == qs[i].rows && sp_same(r, u);
            drop_out(r); drop_out(u);
            if (!values || !structural) {
                sp_bind(NULL); ray_release(t);
                TEST_ASSERT_FMT(values && structural, "gen %d case %zu: values=%d structural=%d: %s",
                                gen, i, (int)values, (int)structural, q);
            }
        }
        sp_bind(NULL); ray_release(t);
    }
    PASS();
}

/* Ordinary pruning predates the bounded IF/group grammars. Wide WHERE
 * trees and deep atomic output trees must not inherit those proof limits. */
static test_result_t test_select_parted_prunes_ordinary_uncapped(void) {
    for (int gen = 0; gen < 2; gen++) {
        char path[1024];
        TEST_PATHF(path, "%s/ordinary_limits%d", ray_test_tmp(CS_TMP), gen);
        ray_t* t = pdb_make(path, gen ? 7 : 0, false);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        sp_bind(t);
        char wide[4096] = "(and (== date 2024.01.02)";
        for (int i = 0; i < 45; i++) strcat(wide, " (>= a 0)");
        strcat(wide, ")");
        char deep[4096] = "";
        for (int i = 0; i < 40; i++) strcat(deep, "(+ 0 ");
        strcat(deep, "a");
        for (int i = 0; i < 40; i++) strcat(deep, ")");
        for (int kind = 0; kind < 2; kind++) {
            const char* pred = kind ? "(== date 2024.01.02)" : wide;
            const char* expr = kind ? deep : "a";
            char q[12288], ref[16384];
            snprintf(q, sizeof q, "(select {from: t where: %s q: %s})", pred, expr);
            snprintf(ref, sizeof ref, "(select {from: t where: (or false %s %s) q: %s})", pred, pred, expr);
#ifdef DEBUG
            (void)ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* r = ray_eval_str(q);
            bool structure = true;
#ifdef DEBUG
            structure = ray_query_test_parted_pruned_sources(true) == 1;
#endif
            ray_t* u = ray_eval_str(ref);
#ifdef DEBUG
            structure = structure && ray_query_test_parted_pruned_sources(true) == 0;
#endif
            bool values = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE &&
                          ray_table_nrows(r) == 3000 && sp_same(r, u);
            drop_out(r); drop_out(u);
            if (!structure || !values) {
                sp_bind(NULL); ray_release(t);
                TEST_ASSERT_FMT(structure && values, "ordinary gen=%d kind=%d values=%d structure=%d",
                                gen, kind, (int)values, (int)structure);
            }
        }
        sp_bind(NULL); ray_release(t);
    }
    PASS();
}

/* Two groups in each DATE partition. Values are deliberately small and
 * nullable; symbol NULL is the existing empty-symbol representation. */
static ray_t* pdb_make_grouped_if(const char* root, bool compressed) {
    char sym_path[1024];
    TEST_PATHF(sym_path, "%s/.sym", root);
    for (int p = 0; p < 3; p++) {
        char dir[1024];
        TEST_PATHF(dir, "%s/2024.01.0%d/t", root, p + 1);
        ray_t* t = ray_eval_str(
            "(table [g x a b act qty] (list [7 7 7 7 8 8 8 8] "
            "[-1 1 0 2 -1 1 0 2] [10 20 0Nl 40 0Nl 2 0Nl 4] "
            "[100 200 300 0Nl 5 0Nl 7 8] "
            "(as 'SYM [\"Accepted\" \"\" \"New\" \"Accepted\" \"Accepted\" \"\" \"New\" \"Accepted\"]) "
            "[10 0Nl 30 40 0Nl 2 0Nl 4]))");
        if (!t || RAY_IS_ERR(t) || t->type != RAY_TABLE) { drop_out(t); return NULL; }
        ray_err_t err = ray_splay_save_mode(t, dir, sym_path,
            compressed ? RAY_COMPRESS_ON : RAY_COMPRESS_OFF);
        ray_release(t);
        if (err != RAY_OK) return NULL;
    }
    ray_t* t = ray_read_parted(root, "t");
    if (t && RAY_IS_ERR(t)) { ray_error_free(t); return NULL; }
    return t;
}

/* Match group identities, not incidental hash-group order. Empty output
 * still has the ordered, typed g/s/t schema. All SUM outputs here are nonnull. */
static bool pdb_grouped_if_values(ray_t* t, bool empty, const int64_t expected[4]) {
    if (!t || RAY_IS_ERR(t) || t->type != RAY_TABLE ||
        ray_table_ncols(t) != 3 || ray_table_nrows(t) != (empty ? 0 : 2)) return false;
    const char* names[] = { "g", "s", "t" };
    ray_t* cols[3] = { NULL, NULL, NULL };
    for (int i = 0; i < 3; i++) {
        if (ray_table_col_name(t, i) != ray_sym_find(names[i], 1)) return false;
        cols[i] = ray_table_col_idx(t, i);
        if (!cols[i] || RAY_IS_ERR(cols[i])) {
            if (RAY_IS_ERR(cols[i])) ray_error_free(cols[i]);
            return false;
        }
        if (cols[i]->type != RAY_I64 || ray_len(cols[i]) != (empty ? 0 : 2)) return false;
    }
    unsigned seen = 0;
    for (int row = 0; row < (empty ? 0 : 2); row++) {
        int64_t group = ((int64_t*)ray_data(cols[0]))[row];
        if (group != 7 && group != 8) return false;
        unsigned bit = 1u << (unsigned)(group - 7);
        if (seen & bit) return false;
        seen |= bit;
        for (int i = 0; i < 3; i++) if (ray_vec_is_null(cols[i], row)) return false;
        for (int i = 1; i < 3; i++)
            if (((int64_t*)ray_data(cols[i]))[row] != expected[(i - 1) * 2 + (group - 7)]) return false;
    }
    return seen == (empty ? 0u : 3u);
}

static void pdb_grouped_if_bind(ray_t* t) {
    static const char name[] = "_prune_grouped_source";
    ray_env_set(ray_sym_intern(name, sizeof name - 1), t);
}

/* Construct shallow balanced trees for the visit edge, or one-sided
 * trees for the depth edge. Both branches yield the same source values. */
static size_t pdb_if_tree(char* out, size_t cap, int nodes, bool chain, int extra_not) {
    if (!nodes) {
        if (cap < 2) return SIZE_MAX;
        memcpy(out, "a", 2); return 1;
    }
    const char* condition = extra_not == 1 ? "(not (> x 0))" :
                            extra_not == 2 ? "(not (not (> x 0)))" : "(> x 0)";
    int k = snprintf(out, cap, "(if %s ", condition);
    if (k < 0 || (size_t)k >= cap) return SIZE_MAX;
    size_t n = (size_t)k;
    int left = chain ? nodes - 1 : (nodes - 1) / 2;
    size_t used = pdb_if_tree(out + n, cap - n, left, chain, 0);
    if (used == SIZE_MAX || used + 2 >= cap - n) return SIZE_MAX;
    n += used; out[n++] = ' ';
    used = pdb_if_tree(out + n, cap - n, nodes - 1 - left, chain, 0);
    if (used == SIZE_MAX || used + 2 > cap - n) return SIZE_MAX;
    n += used; out[n++] = ')'; out[n] = 0; return n;
}

static test_result_t test_select_parted_prunes_if_limits(void) {
    static const struct { int nodes; bool chain; int extra_not; bool pruned; } cases[] = {
        /* 42 IFs: 42 projections + 42 conditions + 43 leaves = 127.
         * One/two extra NOTs reach exactly 128/129 visits. */
        { 42, false, 1, true }, { 42, false, 2, false },
        { 32, true, 0, true }, { 33, true, 0, false },
    };
    for (int gen = 0; gen < 2; gen++) {
        char path[1024];
        TEST_PATHF(path, "%s/if_limits%d", ray_test_tmp(CS_TMP), gen);
        ray_t* t = pdb_make_grouped_if(path, gen != 0);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t)); sp_bind(t);
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            char expr[8192], q[10000], ref[11000];
            size_t written = pdb_if_tree(expr, sizeof expr, cases[i].nodes,
                                         cases[i].chain, cases[i].extra_not);
            if (written == SIZE_MAX) {
                sp_bind(NULL); ray_release(t);
                TEST_ASSERT_TRUE(written != SIZE_MAX);
            }
            snprintf(q, sizeof q, "(select {from:t where:(== date 2024.01.02) q:%s})", expr);
            snprintf(ref, sizeof ref, "(select {from:t where:(or false (== date 2024.01.02) (== date 2024.01.02)) q:%s})", expr);
#ifdef DEBUG
            (void)ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* r = ray_eval_str(q);
            bool structure = true;
#ifdef DEBUG
            structure = ray_query_test_parted_pruned_sources(true) == (uint64_t)cases[i].pruned;
#endif
            ray_t* u = ray_eval_str(ref);
#ifdef DEBUG
            structure = structure && ray_query_test_parted_pruned_sources(true) == 0;
#endif
            ray_t* expected = ray_eval_str("[10 20 0Nl 40 0Nl 2 0Nl 4]");
            bool values = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE && ray_table_nrows(r) == 8 &&
                          sp_same(r, u) && expected && !RAY_IS_ERR(expected);
            ray_t* col = values ? ray_table_col(r, ray_sym_intern("q", 1)) : NULL;
            values = values && col && !RAY_IS_ERR(col) && t29_same(col, expected);
            if (col && RAY_IS_ERR(col)) ray_error_free(col);
            drop_out(expected); drop_out(r); drop_out(u);
            if (!values || !structure) {
                sp_bind(NULL); ray_release(t);
                TEST_ASSERT_FMT(values && structure, "IF limits gen=%d case=%zu values=%d structure=%d",
                                gen, i, (int)values, (int)structure);
            }
        }
        sp_bind(NULL); ray_release(t);
    }
    PASS();
}

/* F64 conditions, F64 and SYM branches (#1181): pruned and unpruned answers
 * agree, nulls (an F64 NaN is null) and symbols outside the root's domain
 * included; mixed I64/F64 branches keep the full source. */
static test_result_t test_select_parted_prunes_if_f64_sym(void) {
    /* rows: of the answer over 2024.01.02 */
    static const struct { const char* output; bool pruned; const char* pred; int64_t rows; } cases[] = {
        { "q: (if (>= px 1.0) qty 0)", true, NULL, 8 },
        { "q: (if (< px 1.0) 1 0) r: (if (== px px) 1 0) s: (if (!= px 0.0) 1 0)", true, NULL, 8 },
        { "q: (if (> qty 2) px 0.0) r: (if (> px 0.5) px -1.5) px: px", true, NULL, 8 },
        { "q: (if (> qty 2) act 'none) r: (if (== side 'b) act side)", true, NULL, 8 },
        { "q: (if (and (> px 0.5) (== act 'New)) 'Hit (if (< px 0.5) 'Low act))", true, NULL, 8 },
        { "by: g n: (sum (if (>= px 1.0) qty 0)) m: (sum (if (> qty 2) px 0.0))", true, NULL, 2 },
        { "by: g n: (sum (if (< px 1.0) px 0.5)) c: (count qty)", true, NULL, 2 },
        { "q: (if (> qty 2) px qty)", false, NULL, 8 },
        { "by: g n: (sum (if (> qty 2) px qty))", false, NULL, 2 },
        /* an output rebinding a column the IF reads */
        { "px: (* px 2.0) q: (if (> px 1.0) px 0.0)", false, NULL, 8 },
        { "qty: (avg qty) q: (if (> px 1.0) qty 0)", false, NULL, 8 },
        /* an IF operand in where: */
        { "q: qty", true, "(and (== date 2024.01.02) (== (if (== side 'b) 'A 'B) 'B))", 4 },
        { "q: qty", true, "(and (== date 2024.01.02) (== (if (== side 'b) act side) 'New))", 2 },
        { "q: qty", true, "(and (== date 2024.01.02) (> (if (>= px 1.0) px 0.0) 1.2))", 5 },
        { "by: g n: (count qty)", true, "(and (== date 2024.01.02) (!= (if (> px 0.5) act 'none) 'none))", 2 },
        { "q: qty", true, "(and (== date 2024.01.02) (in (if (== side 'b) act side) ['New 's]))", 5 },
        /* not an operand: a bare conjunct, under a logic head */
        { "q: qty", false, "(and (== date 2024.01.02) (if (> px 1.0) (> qty 2) (< qty 2)))", -1 },
        { "q: qty", false, "(and (== date 2024.01.02) (if (> px 1.0) qty 0))", -1 },
        { "q: qty", false, "(and (== date 2024.01.02) (if (> px 1.0) act side))", -1 },
        { "q: qty", false, "(and (== date 2024.01.02) (or (if (> px 1.0) (> qty 2) (< qty 2)) (> qty 4)))", -1 },
        /* a by: key computing an if reads only its row (#1604, after #1605);
         * one whose branches have two types stays declined */
        { "by: {k: (if (> px 1.0) 1 0)} n: (count qty)", true, NULL, 2 },
        { "by: {k: (if (> px 1.0) 1 0.5)} n: (count qty)", false, NULL, 2 },
    };
    for (int gen = 0; gen < 2; gen++) {
        char root[1024], sym_path[1024];
        TEST_PATHF(root, "%s/if_f64_sym%d", ray_test_tmp(CS_TMP), gen);
        TEST_PATHF(sym_path, "%s/.sym", root);
        for (int p = 0; p < 3; p++) {
            char dir[1024], src[1024];
            TEST_PATHF(dir, "%s/2024.01.0%d/t", root, p + 1);
            snprintf(src, sizeof src,
                "(table [g px qty act side] (list [7 7 7 7 8 8 8 8] "
                "(+ %d.0 [0.5 1.5 0Nf 2.0 -0.0 1.0 0.25 0Nf]) [1 3 0Nl 4 5 0Nl 2 9] "
                "(as 'SYM [\"New\" \"Accepted\" \"\" \"New\" \"Rejected\" \"New\" \"Accepted\" \"P%d\"]) "
                "(as 'SYM [\"b\" \"s\" \"b\" \"\" \"s\" \"b\" \"s\" \"b\"])))", p, p);
            ray_t* t = ray_eval_str(src);
            TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t) && t->type == RAY_TABLE);
            ray_err_t err = ray_splay_save_mode(t, dir, sym_path,
                gen ? RAY_COMPRESS_ON : RAY_COMPRESS_OFF);
            ray_release(t);
            TEST_ASSERT_TRUE(err == RAY_OK);
        }
        ray_t* t = ray_read_parted(root, "t");
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        sp_bind(t);
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            char q[1024], ref[1536];
            const char* pred = cases[i].pred ? cases[i].pred : "(== date 2024.01.02)";
            snprintf(q, sizeof q, "(xasc (select {from: t where: %s %s}) (key (select {from: t where: %s %s})))",
                     pred, cases[i].output, pred, cases[i].output);
            snprintf(ref, sizeof ref, "(xasc (select {from: t where: (or false %s %s) %s}) (key (select {from: t where: (or false %s %s) %s})))",
                     pred, pred, cases[i].output, pred, pred, cases[i].output);
#ifdef DEBUG
            (void)ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* r = ray_eval_str(q);
            bool structure = true;
#ifdef DEBUG
            /* the query runs the select twice: the rows and their key */
            structure = ray_query_test_parted_pruned_sources(true) == (cases[i].pruned ? 2u : 0u);
#endif
            ray_t* u = ray_eval_str(ref);
#ifdef DEBUG
            structure = structure && ray_query_test_parted_pruned_sources(true) == 0;
#endif
            bool values = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE &&
                          (cases[i].rows < 0 || ray_table_nrows(r) == cases[i].rows) && sp_same(r, u);
            /* rows -1: the answer may be an error; both sources must agree on it */
            if (cases[i].rows < 0 && r && u && RAY_IS_ERR(r) && RAY_IS_ERR(u))
                values = strcmp(ray_err_code(r), ray_err_code(u)) == 0;
            drop_out(r); drop_out(u);
            if (!values || !structure) {
                sp_bind(NULL); ray_release(t);
                TEST_ASSERT_FMT(values && structure, "if f64/sym gen=%d case=%zu values=%d structure=%d",
                                gen, i, (int)values, (int)structure);
            }
        }
        sp_bind(NULL); ray_release(t);
    }
    PASS();
}

/* SYM conditions in the separate ungrouped IF proof. A tick name that
 * resolves to a source column is not a literal, even when values agree. */
static test_result_t test_select_parted_prunes_if_symbols(void) {
    static const struct { const char* cond; const char* expected; bool pruned; } cases[] = {
        { "(== act 'Accepted)", "[1 0 0 1 1 0 0 1]", true },
        { "(!= act 'Accepted)", "[0 1 1 0 0 1 1 0]", true },
        { "(== act 'act)", NULL, false },
        { "(== 'act act)", NULL, false },
    };
    for (int gen = 0; gen < 2; gen++) {
        char path[1024];
        TEST_PATHF(path, "%s/if_symbols%d", ray_test_tmp(CS_TMP), gen);
        ray_t* t = pdb_make_grouped_if(path, gen != 0);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        sp_bind(t);
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            char q[768], ref[1024];
            snprintf(q, sizeof q, "(select {from: t where: (== date 2024.01.02) q: (if %s 1 0)})", cases[i].cond);
            snprintf(ref, sizeof ref, "(select {from: t where: (or false (== date 2024.01.02) (== date 2024.01.02)) q: (if %s 1 0)})", cases[i].cond);
#ifdef DEBUG
            (void)ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* r = ray_eval_str(q);
            bool structure = true;
#ifdef DEBUG
            structure = ray_query_test_parted_pruned_sources(true) == (uint64_t)cases[i].pruned;
#endif
            ray_t* u = ray_eval_str(ref);
#ifdef DEBUG
            structure = structure && ray_query_test_parted_pruned_sources(true) == 0;
#endif
            bool values = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE &&
                          ray_table_nrows(r) == 8 && sp_same(r, u);
            ray_t* expected = cases[i].expected ? ray_eval_str(cases[i].expected) : NULL;
            if (cases[i].expected) {
                values = values && expected && !RAY_IS_ERR(expected);
                ray_t* col = values ? ray_table_col(r, ray_sym_intern("q", 1)) : NULL;
                values = values && col && !RAY_IS_ERR(col) && t29_same(col, expected);
                if (col && RAY_IS_ERR(col)) ray_error_free(col);
            }
            drop_out(expected); drop_out(r); drop_out(u);
            if (!values || !structure) {
                sp_bind(NULL); ray_release(t);
                TEST_ASSERT_FMT(values && structure, "if symbols gen=%d case=%zu values=%d structure=%d",
                                gen, i, (int)values, (int)structure);
            }
        }
        sp_bind(NULL); ray_release(t);
    }
    PASS();
}

/* Separate output-count and condition-depth edges, with an independent
 * successful two-group result and no-mask comparison on both sides. */
static test_result_t test_select_parted_prunes_group_limits(void) {
    static const struct { int outputs, not_depth, refs_edge; bool pruned; } cases[] = {
        { 32, 0, 0, true }, { 33, 0, 0, false },
        { 1, 24, 0, true }, { 1, 25, 0, false },
        /* Four initial visits/refs, then 32 seven-visit/ref outputs.
         * 28/29 extra NOT heads reach 256/257 for both counters. These
         * pin the shared edge, not which counter rejects first. */
        { 32, 0, 28, true }, { 32, 0, 29, false },
    };
    for (int gen = 0; gen < 2; gen++) {
        char path[1024];
        TEST_PATHF(path, "%s/group_limits%d", ray_test_tmp(CS_TMP), gen);
        ray_t* t = pdb_make_grouped_if(path, gen != 0);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        sp_bind(t);
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            char cond[2048] = "", outs[16384] = "", q[20000], ref[22000];
            size_t at = 0, out_at = 0;
            for (int k = 0; k < cases[i].not_depth; k++)
                at += (size_t)snprintf(cond + at, sizeof cond - at, "(not ");
            at += (size_t)snprintf(cond + at, sizeof cond - at, "(> x 0)");
            for (int k = 0; k < cases[i].not_depth; k++)
                at += (size_t)snprintf(cond + at, sizeof cond - at, ")");
            for (int k = 0; k < cases[i].outputs; k++) {
                const char* c = cases[i].refs_edge ?
                    (k < cases[i].refs_edge ? "(not (> x x))" : "(> x x)") : cond;
                out_at += (size_t)snprintf(outs + out_at, sizeof outs - out_at,
                                          " q%d:(sum (if %s a %s))", k, c,
                                          cases[i].refs_edge ? "b" : "0");
            }
            snprintf(q, sizeof q, "(select {from:t where:(== date 2024.01.02) by:g%s})", outs);
            snprintf(ref, sizeof ref, "(select {from:t where:(or false (== date 2024.01.02) (== date 2024.01.02)) by:g%s})", outs);
#ifdef DEBUG
            (void)ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* r = ray_eval_str(q);
            bool structure = true;
#ifdef DEBUG
            structure = ray_query_test_parted_pruned_sources(true) == (uint64_t)cases[i].pruned;
#endif
            ray_t* u = ray_eval_str(ref);
#ifdef DEBUG
            structure = structure && ray_query_test_parted_pruned_sources(true) == 0;
#endif
            bool values = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE &&
                          ray_table_nrows(r) == 2 && sp_same(r, u);
            ray_t* expected = ray_eval_str(cases[i].not_depth % 2 ? "[10 0]" : "[60 6]");
            values = values && expected && !RAY_IS_ERR(expected);
            for (int k = 0; values && k < cases[i].outputs; k++) {
                char name[24]; snprintf(name, sizeof name, "q%d", k);
                ray_t* col = ray_table_col(r, ray_sym_intern(name, strlen(name)));
                ray_t* edge_expected = cases[i].refs_edge ?
                    ray_eval_str(k < cases[i].refs_edge ? "[70 6]" : "[600 20]") : NULL;
                ray_t* want = cases[i].refs_edge ? edge_expected : expected;
                values = col && !RAY_IS_ERR(col) && want && !RAY_IS_ERR(want) && t29_same(col, want);
                drop_out(edge_expected);
                if (col && RAY_IS_ERR(col)) ray_error_free(col);
            }
            drop_out(expected); drop_out(r); drop_out(u);
            if (!values || !structure) {
                sp_bind(NULL); ray_release(t);
                TEST_ASSERT_FMT(values && structure, "group limits gen=%d case=%zu values=%d structure=%d",
                                gen, i, (int)values, (int)structure);
            }
        }
        sp_bind(NULL); ray_release(t);
    }
    PASS();
}

/* These statements check the new restricted grouped admission, not general
 * IF locality. Duplicated top-level OR supplies a no-necessary-mask reference;
 * exact independent values additionally pin NULL skipping and literal capture. */
static test_result_t test_select_parted_prunes_grouped_if(void) {
    static const struct {
        const char* pred;
        const char* outputs;
        int64_t expected[4]; /* s(g7),s(g8),t(g7),t(g8) */
        bool empty;
        bool pruned;
    } cases[] = {
        { "(== date 2024.01.02)",
          "s:(sum (if (> x 0) a b)) t:(sum (if (> x 0) b a))",
          {460, 18, 210, 8}, false, true },
        { "(== date 2024.01.02)",
          "s:(sum (if (and (> x 0) (not (== x 2))) a b)) t:(sum (if (or (> x 0) (== x 0)) a b))",
          {420, 22, 160, 11}, false, true },
        { "(== date 2024.01.02)",
          "s:(sum (if (> x 0) 3 2)) t:(sum (if (> x 0) 0Nl 5))",
          {10, 10, 10, 10}, false, true },
        { "(== date 2024.01.02)",
          "s:(sum (if (> x 0) 0Nl 0Nl)) t:(sum (if (> x 0) qty qty))",
          {0, 0, 80, 6}, false, true },
        { "(== date 2024.01.02)",
          "s:(sum (if (== act 'Accepted) qty 0)) t:(sum (if (!= act 'Accepted) qty 0))",
          {50, 4, 30, 2}, false, true },
        { "(== date 2024.01.02)",
          "s:(sum (if (== 'Accepted act) qty 0)) t:(sum (if (!= 'Accepted act) qty 0))",
          {50, 4, 30, 2}, false, true },
        { "(== date 2024.01.02)",
          "s:(sum (if (== act 'MissingGroupedIf1181) qty 0)) t:(sum (if (!= act 'MissingGroupedIf1181) qty 0))",
          {0, 0, 80, 6}, false, true },
        { "(> date 2024.01.03)",
          "s:(sum (if (> x 0) a b)) t:(sum (if (> x 0) b a))",
          {0, 0, 0, 0}, true, true },
        { "(== date 2024.01.02)",
          "s:(sum (if true a b)) t:(sum (if true b a))",
          {70, 6, 600, 20}, false, false },
        { "(== date 2024.01.02)",
          "s:(sum (if (and (> x 0) (< x 2) (== x 1)) a b)) t:(sum (if (or (> x 0) (== x 0) (< x 0)) a b))",
          {420, 22, 70, 6}, false, false },
    };
    for (int gen = 0; gen < 2; gen++) {
        char path[1024];
        TEST_PATHF(path, "%s/group_if%d", ray_test_tmp(CS_TMP), gen);
        ray_t* t = pdb_make_grouped_if(path, gen != 0);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        pdb_grouped_if_bind(t);
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            char q[1024], ref[1536];
            int n = snprintf(q, sizeof q, "(select {from:_prune_grouped_source where:%s by:g %s})", cases[i].pred, cases[i].outputs);
            int m = snprintf(ref, sizeof ref, "(select {from:_prune_grouped_source where:(or false %s %s) by:g %s})",
                cases[i].pred, cases[i].pred, cases[i].outputs);
            if (n < 0 || (size_t)n >= sizeof q || m < 0 || (size_t)m >= sizeof ref) {
                pdb_grouped_if_bind(NULL); ray_release(t); FAIL("grouped IF query buffer");
            }
#ifdef DEBUG
            (void)ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* r = ray_eval_str(q);
#ifdef DEBUG
            uint64_t created = ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* u = ray_eval_str(ref);
            bool structural = true;
#ifdef DEBUG
            structural = created == (uint64_t)cases[i].pruned && ray_query_test_parted_pruned_sources(true) == 0;
#endif
            bool values = pdb_grouped_if_values(r, cases[i].empty, cases[i].expected) &&
                          pdb_grouped_if_values(u, cases[i].empty, cases[i].expected) && sp_same(r, u);
            drop_out(r); drop_out(u);
            if (!values || !structural) {
                pdb_grouped_if_bind(NULL); ray_release(t);
                TEST_ASSERT_FMT(values && structural, "gen %d case %zu: values=%d structural=%d: %s",
                    gen, i, (int)values, (int)structural, q);
            }
        }
        pdb_grouped_if_bind(NULL); ray_release(t);
    }
    PASS();
}

/* Partitions that differ row for row, so a wrong partition shows. */
static const char* const pdb_mix_parts[3] = {
    "(table [g x a b act qty] (list [7 7 7 7 8 8 8 8] [-1 1 0 2 -1 1 0 2] "
    "[10 20 0Nl 40 0Nl 2 0Nl 4] [100 200 300 0Nl 5 0Nl 7 8] "
    "(as 'SYM [\"Accepted\" \"\" \"New\" \"Accepted\" \"Accepted\" \"\" \"New\" \"Accepted\"]) "
    "[10 0Nl 30 40 0Nl 2 0Nl 4]))",
    "(table [g x a b act qty] (list [8 7 8 7 7 8 9 7] [2 -3 1 0 5 -1 1 2] "
    "[3 0Nl 5 6 7 8 0Nl 1] [0Nl 11 12 13 14 15 16 17] "
    "(as 'SYM [\"New\" \"New\" \"\" \"Rejected\" \"Accepted\" \"Accepted\" \"\" \"New\"]) "
    "[1 2 0Nl 4 5 6 7 0Nl]))",
    "(table [g x a b act qty] (list [9 9 7 8 7 8 7 8] [1 1 -1 0 3 2 1 -2] "
    "[50 60 70 0Nl 90 100 0Nl 120] [1 2 3 4 0Nl 6 7 8] "
    "(as 'SYM [\"Rejected\" \"\" \"Accepted\" \"New\" \"New\" \"Rejected\" \"Accepted\" \"\"]) "
    "[0Nl 9 8 7 6 5 4 3]))",
};

/* The same rows three ways: parted (_pm_p), splayed (_pm_s, the partition
 * key a column) and in memory (_pm_f). */
static bool pdb_mix_bind(const char* root, bool compressed) {
    char path[1024], src[2048];
    TEST_PATHF(path, "%s/.sym", root);
    for (int p = 0; p < 3; p++) {
        char dir[1024];
        TEST_PATHF(dir, "%s/2024.01.0%d/t", root, p + 1);
        ray_t* t = ray_eval_str(pdb_mix_parts[p]);
        if (!t || RAY_IS_ERR(t) || t->type != RAY_TABLE) { drop_out(t); return false; }
        ray_err_t err = ray_splay_save_mode(t, dir, path, compressed ? RAY_COMPRESS_ON : RAY_COMPRESS_OFF);
        ray_release(t);
        if (err != RAY_OK) return false;
    }
    ray_t* t = ray_read_parted(root, "t");
    if (!t || RAY_IS_ERR(t)) { drop_out(t); return false; }
    ray_env_set(ray_sym_intern("_pm_p", 5), t);
    ray_release(t);
    int n = snprintf(src, sizeof src, "(do (.db.splayed.set \"%s_s/t/\" _pm_p) "
                     "(set _pm_s (.db.splayed.get \"%s_s/t/\")) 0)", root, root);
    if (n < 0 || (size_t)n >= sizeof src) return false;
    ray_t* r = ray_eval_str(src);
    bool ok = r && !RAY_IS_ERR(r);
    drop_out(r);
    n = snprintf(src, sizeof src, "(do (set _pm_1 %s) (set _pm_2 %s) (set _pm_3 %s) "
                 "(set _pm_f (table [date g x a b act qty] (list "
                 "(concat (take 2024.01.01 8) (concat (take 2024.01.02 8) (take 2024.01.03 8))) "
                 "(concat (at _pm_1 'g) (concat (at _pm_2 'g) (at _pm_3 'g))) "
                 "(concat (at _pm_1 'x) (concat (at _pm_2 'x) (at _pm_3 'x))) "
                 "(concat (at _pm_1 'a) (concat (at _pm_2 'a) (at _pm_3 'a))) "
                 "(concat (at _pm_1 'b) (concat (at _pm_2 'b) (at _pm_3 'b))) "
                 "(concat (at _pm_1 'act) (concat (at _pm_2 'act) (at _pm_3 'act))) "
                 "(concat (at _pm_1 'qty) (concat (at _pm_2 'qty) (at _pm_3 'qty)))))) 0)",
                 pdb_mix_parts[0], pdb_mix_parts[1], pdb_mix_parts[2]);
    if (!ok || n < 0 || (size_t)n >= sizeof src) return false;
    r = ray_eval_str(src);
    ok = r && !RAY_IS_ERR(r);
    drop_out(r);
    return ok;
}

static void pdb_mix_unbind(void) {
    static const char* const names[] = { "_pm_p", "_pm_s", "_pm_f", "_pm_r", "_pm_1", "_pm_2", "_pm_3" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        ray_env_set(ray_sym_intern(names[i], strlen(names[i])), NULL);
}

/* Under by:, a percentile of a membership asks whether its where: keeps a
 * row (#2287).  Over a parted table it prunes the partitions the where:
 * rules out first, by the where: alone, so its mask reads the kept
 * partitions' rows and the one stand-in row pruning keeps: no more than
 * the select itself reads, which prunes none for this shape, as on dev.
 * Each answer is the in-memory table's. */
static test_result_t test_select_parted_in_by_where_prunes(void) {
    static const struct { const char* pred; int64_t rows; } cases[] = {
        { "(== date 2024.01.02)", 9 },
        { "(>= date 2024.01.02)", 17 },
        { "(and (== date 2024.01.03) (> x 0))", 9 },
        { "(== date 2024.01.09)", 1 },
        { "(> x 0)", 24 },
    };
    char root[1024];
    TEST_PATHF(root, "%s/in_by_where", ray_test_tmp(CS_TMP));
    if (!pdb_mix_bind(root, false)) { pdb_mix_unbind(); FAIL("parted fixture"); }
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char q[512], f[512];
        snprintf(q, sizeof q, "(xasc (select {from:_pm_p where:%s by:act s:(percentile (in 7 g) 50)}) 'act)",
                 cases[i].pred);
        snprintf(f, sizeof f, "(xasc (select {from:_pm_f where:%s by:act s:(percentile (in 7 g) 50)}) 'act)",
                 cases[i].pred);
        int64_t rows0 = ray_in_by_where_rows_for_test;
        ray_t* r = ray_eval_str(q);
        int64_t rows = ray_in_by_where_rows_for_test - rows0;
        ray_t* u = ray_eval_str(f);
        ray_t* rf = r && !RAY_IS_ERR(r) ? ray_fmt(r, 1) : NULL;
        ray_t* uf = u && !RAY_IS_ERR(u) ? ray_fmt(u, 1) : NULL;
        bool same = rf && uf && !RAY_IS_ERR(rf) && !RAY_IS_ERR(uf) && ray_str_len(rf) == ray_str_len(uf) &&
                    memcmp(ray_str_ptr(rf), ray_str_ptr(uf), ray_str_len(rf)) == 0;
        drop_out(rf); drop_out(uf); drop_out(r); drop_out(u);
        if (!same || rows != cases[i].rows) {
            pdb_mix_unbind();
            FAILF("%s: %lld rows read by the where: mask, not %lld; answers %s",
                  cases[i].pred, (long long)rows, (long long)cases[i].rows, same ? "match" : "differ");
        }
    }
    pdb_mix_unbind();
    PASS();
}

/* The names test_select_parted_in_by_prunes binds, unbound. */
static void in_by_prunes_unbind(void) {
    ray_env_set(ray_sym_intern("_pm_pp", 6), NULL);
    ray_env_set(ray_sym_intern("_pm_w", 5), NULL);
    ray_env_set(ray_sym_intern("_pm_w2", 6), NULL);
}

/* Under by:, an aggregate of an atom's membership in a column prunes the
 * partitions its where: rules out, as the plain aggregate does (#2304):
 * one prune run of the select, two partitions dropped for one kept date.
 * A percentile's row check (#2293) then asks its where: of the pruned
 * table and drops its stand-in partition: a second run.  A membership
 * query_in_by does not read per group (a probability given by a name, a
 * membership inside arithmetic) prunes as before, none.  So does one
 * whose atom may read the table's row count (an aggregate of a global
 * vector: as long as the table, it answers; as long as the pruned table,
 * it raises length, as dev does), and one beside an output reading a
 * global vector; an aggregate of a column prunes.  A where: that keeps no
 * partition drops all three and answers an empty table.  Each answer, or
 * error, equals the select with pruning off, (or false p p), and the flat
 * table's. */
static test_result_t test_select_parted_in_by_prunes(void) {
    static const struct { const char* pred; const char* by; const char* outputs; uint64_t runs, pruned; bool empty; } cases[] = {
        { "(== date 2024.01.02)", "act", "s:(sum (in 7 g))", 1, 2, false },
        { "(== date 2024.01.02)", "act", "s:(med (in 7 g))", 1, 2, false },
        { "(== date 2024.01.02)", "act", "s:(percentile (in 7 g) 50)", 2, 3, false },
        { "(== date 2024.01.02)", "act", "s:(count (in 9 g)) t:(avg (not-in 8 g))", 1, 2, false },
        { "(== date 2024.01.02)", "g", "s:(sum (in 'New act)) m:(sum qty)", 1, 2, false },
        { "(>= date 2024.01.02)", "act", "s:(sum (in 7 g)) f:(first (in 8 g))", 1, 1, false },
        { "(and (== date 2024.01.03) (> x 0))", "act", "s:(max (in 9 g))", 1, 2, false },
        { "(== date 2024.01.02)", "act", "s:(sum (in 7 g)) p:(percentile (in 7 g) _pm_pp)", 0, 0, false },
        { "(== date 2024.01.02)", "act", "s:(sum (+ 1 (in 7 g)))", 0, 0, false },
        { "(== date 2024.01.02)", "act", "s:(sum (in (max g) g))", 1, 2, false },
        { "(== date 2024.01.02)", "act", "s:(sum (in (max _pm_w) g))", 0, 0, false },
        { "(== date 2024.01.02)", "act", "s:(sum (in (max _pm_w2) g))", 0, 0, false },
        { "(== date 2024.01.02)", "act", "s:(sum (in 7 g)) w:(sum (+ x _pm_w))", 0, 0, false },
        { "(== date 2030.01.01)", "act", "s:(sum (in 7 g))", 1, 3, true },   /* keeps no partition */
    };
    char root[1024];
    TEST_PATHF(root, "%s/in_by_prunes", ray_test_tmp(CS_TMP));
    if (!pdb_mix_bind(root, false)) { pdb_mix_unbind(); FAIL("parted fixture"); }
    ray_t* pp = ray_eval_str("(set _pm_pp 50)");
    drop_out(pp);
    /* a global vector as long as the table, and one as long as the table
     * pruned to the kept date with its stand-in row */
    pp = ray_eval_str("(set _pm_w (til (count _pm_f)))");
    drop_out(pp);
    pp = ray_eval_str("(set _pm_w2 (til (+ 1 (count (select {from: _pm_f where: (== date 2024.01.02)})))))");
    drop_out(pp);
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char key[32], q[512], ref[768], flat[512];
        snprintf(key, sizeof key, "'%s", cases[i].by);
        snprintf(q, sizeof q, "(xasc (select {from:_pm_p where:%s by:%s %s}) %s)",
                 cases[i].pred, cases[i].by, cases[i].outputs, key);
        snprintf(ref, sizeof ref, "(xasc (select {from:_pm_p where:(or false %s %s) by:%s %s}) %s)",
                 cases[i].pred, cases[i].pred, cases[i].by, cases[i].outputs, key);
        snprintf(flat, sizeof flat, "(xasc (select {from:_pm_f where:%s by:%s %s}) %s)",
                 cases[i].pred, cases[i].by, cases[i].outputs, key);
        uint64_t runs0, parts0, runs1, parts1, runs2, parts2;
        ray_query_test_part_prune(&runs0, &parts0);
        ray_t* r = ray_eval_str(q);
        ray_query_test_part_prune(&runs1, &parts1);
        ray_t* u = ray_eval_str(ref);
        ray_query_test_part_prune(&runs2, &parts2);
        ray_t* f = ray_eval_str(flat);
        bool counted = runs1 - runs0 == cases[i].runs && parts1 - parts0 == cases[i].pruned &&
                       runs2 == runs1 && parts2 == parts1;
        bool values = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE && (ray_table_nrows(r) > 0) != cases[i].empty &&
                      t29_same(r, u) && t29_same(r, f);
        /* or the same error from all three */
        if (r && RAY_IS_ERR(r) && u && RAY_IS_ERR(u) && f && RAY_IS_ERR(f))
            values = strcmp(ray_err_code(r), ray_err_code(u)) == 0 && strcmp(ray_err_code(r), ray_err_code(f)) == 0;
        drop_out(r); drop_out(u); drop_out(f);
        if (!values || !counted) {
            pdb_mix_unbind();
            in_by_prunes_unbind();
            TEST_ASSERT_FMT(values && counted, "case %zu: values=%d pruned %llu in %llu runs, want %llu in %llu: %s",
                            i, (int)values, (unsigned long long)(parts1 - parts0), (unsigned long long)(runs1 - runs0),
                            (unsigned long long)cases[i].pruned, (unsigned long long)cases[i].runs, q);
        }
    }
    pdb_mix_unbind();
    in_by_prunes_unbind();
    PASS();
}

/* A grouped sum(if) over a table partitioned by a TIMESTAMP key (directories
 * YYYY.MM.DD.HH.MM.SS): a comparison of the key with a timestamp prunes as a
 * DATE key's does (#1604); a date literal against it stays declined in the
 * grouped proof.  Every answer equals the one with pruning off. */
static test_result_t test_select_parted_prunes_grouped_if_ts_key(void) {
    static const struct { const char* pred; bool pruned; } cases[] = {
        { "(>= part 2024.01.16D00:00:00.000)", true },
        { "(== part 2024.01.17D00:00:00.000)", true },
        { "(< part 2024.01.16D00:00:00.000)", true },
        { "(and (>= part 2024.01.16D00:00:00.000) (> x -1))", true },
        { "(>= part 2024.01.16)", false },
    };
    static const char* const dirs[] = { "2024.01.15.10.00.00", "2024.01.16.00.00.00", "2024.01.17.00.00.00" };
    for (int gen = 0; gen < 2; gen++) {
        char root[1024], sym_path[1024];
        TEST_PATHF(root, "%s/group_if_ts%d", ray_test_tmp(CS_TMP), gen);
        TEST_PATHF(sym_path, "%s/.sym", root);
        for (int p = 0; p < 3; p++) {
            char dir[1024];
            TEST_PATHF(dir, "%s/%s/t", root, dirs[p]);
            ray_t* t = ray_eval_str(
                "(table [g x a b act qty] (list [7 7 7 7 8 8 8 8] "
                "[-1 1 0 2 -1 1 0 2] [10 20 0Nl 40 0Nl 2 0Nl 4] "
                "[100 200 300 0Nl 5 0Nl 7 8] "
                "(as 'SYM [\"Accepted\" \"\" \"New\" \"Accepted\" \"Accepted\" \"\" \"New\" \"Accepted\"]) "
                "[10 0Nl 30 40 0Nl 2 0Nl 4]))");
            TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t) && t->type == RAY_TABLE);
            ray_err_t err = ray_splay_save_mode(t, dir, sym_path, gen ? RAY_COMPRESS_ON : RAY_COMPRESS_OFF);
            ray_release(t);
            TEST_ASSERT_TRUE(err == RAY_OK);
        }
        ray_t* t = ray_read_parted(root, "t");
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        pdb_grouped_if_bind(t);
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            char q[1024], ref[1536];
            const char* out = "s:(sum (if (> x 0) a b)) t:(sum (if (== act 'Accepted) qty 0))";
            snprintf(q, sizeof q, "(select {from:_prune_grouped_source where:%s by:g %s})", cases[i].pred, out);
            snprintf(ref, sizeof ref, "(select {from:_prune_grouped_source where:(or false %s %s) by:g %s})",
                     cases[i].pred, cases[i].pred, out);
#ifdef DEBUG
            (void)ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* r = ray_eval_str(q);
            bool structure = true;
#ifdef DEBUG
            structure = ray_query_test_parted_pruned_sources(true) == (cases[i].pruned ? 1u : 0u);
#endif
            ray_t* u = ray_eval_str(ref);
#ifdef DEBUG
            structure = structure && ray_query_test_parted_pruned_sources(true) == 0;
#endif
            bool values = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE && sp_same(r, u);
            drop_out(r); drop_out(u);
            if (!values || !structure) {
                pdb_grouped_if_bind(NULL); ray_release(t);
                TEST_ASSERT_FMT(values && structure, "grouped if ts key gen=%d case=%zu values=%d structure=%d",
                                gen, i, (int)values, (int)structure);
            }
        }
        pdb_grouped_if_bind(NULL); ray_release(t);
    }
    PASS();
}

/* SUM(IF) beside other aggregates, and grouped by a SYM column. Each answer
 * equals, cell for cell, the unpruned parted answer (in order), and the
 * splayed and in-memory answers sorted by the key; the part-prune counter
 * pins which shapes prune. Declined: an unproven companion (a bare
 * projection, COUNT(DISTINCT)), an output name another output spells, a
 * composite or partition-key BY. */
static test_result_t test_select_parted_prunes_grouped_if_mixed(void) {
    static const struct {
        const char* pred;
        const char* by;
        const char* outputs;
        uint64_t pruned;           /* partitions dropped; 0: declined */
        const char* want;          /* optional: (at <sorted> 's) */
    } cases[] = {
        { "(== date 2024.01.02)", "g", "s:(sum (if (> x 0) a b)) m:(sum qty)", 2, "[32 23 0]" },
        { "(== date 2024.01.02)", "g",
          "s:(sum (if (> x 0) a b)) c:(count qty) v:(avg a) lo:(min b) hi:(max qty)", 2, "[32 23 0]" },
        { "(== date 2024.01.02)", "g", "s:(sum (if (== act 'New) qty 0)) f:(first act) l:(last qty) md:(med a)", 2, "[2 1 0]" },
        { "(== date 2024.01.02)", "g", "qty:(sum qty) s:(sum (if (!= act 'New) 1 0))", 2, NULL },
        { "(and (== date 2024.01.02) (!= act 'Rejected))", "g", "s:(sum (if (> x 0) a b)) n:(count b)", 2, NULL },
        { "(>= date 2024.01.02)", "g", "s:(sum (if (> x 0) a b)) m:(sum (+ qty a))", 1, NULL },
        { "(== date 2024.01.02)", "act", "s:(sum (if (> x 0) a b)) m:(sum qty)", 2, "[5 22 15 13]" },
        { "(== date 2024.01.02)", "act", "s:(sum (if (> x 0) a b)) t:(sum (if (<= x 0) a b))", 2, NULL },
        { "(>= date 2024.01.02)", "act", "s:(sum (if (and (> x 0) (!= g 9)) a 0)) f:(first g) c:(count x)", 1, NULL },
        { "(== date 2024.01.02)", "g", "s:(sum (if (> x 0) a b)) q:qty", 0, NULL },
        { "(== date 2024.01.02)", "g", "s:(sum (if (> x 0) a b)) c:(count (distinct act))", 0, NULL },
        { "(== date 2024.01.02)", "g", "a:(sum qty) s:(sum (if (> x 0) a b))", 0, NULL },
        { "(== date 2024.01.02)", "[g act]", "s:(sum (if (> x 0) a b)) m:(sum qty)", 0, NULL },
        { "(== date 2024.01.02)", "date", "s:(sum (if (> x 0) a b)) m:(sum qty)", 0, NULL },
    };
    for (int gen = 0; gen < 2; gen++) {
        char root[1024];
        TEST_PATHF(root, "%s/group_mix%d", ray_test_tmp(CS_TMP), gen);
        if (!pdb_mix_bind(root, gen != 0)) { pdb_mix_unbind(); FAIL("grouped mix fixture"); }
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            /* sorted by the whole key: a composite one sorts by its columns */
            char key[32];
            snprintf(key, sizeof key, cases[i].by[0] == '[' ? "%s" : "'%s", cases[i].by);
            char q[1024], ref[1536], flat[1536], spl[1536], want[64];
            int n0 = snprintf(q, sizeof q, "(select {from:_pm_p where:%s by:%s %s})",
                              cases[i].pred, cases[i].by, cases[i].outputs);
            int n1 = snprintf(ref, sizeof ref, "(select {from:_pm_p where:(or false %s %s) by:%s %s})",
                              cases[i].pred, cases[i].pred, cases[i].by, cases[i].outputs);
            int n2 = snprintf(flat, sizeof flat, "(xasc (select {from:_pm_f where:%s by:%s %s}) %s)",
                              cases[i].pred, cases[i].by, cases[i].outputs, key);
            int n3 = snprintf(spl, sizeof spl, "(xasc (select {from:_pm_s where:%s by:%s %s}) %s)",
                              cases[i].pred, cases[i].by, cases[i].outputs, key);
            int n4 = snprintf(want, sizeof want, "(at (xasc _pm_r %s) 's)", key);
            if (n0 < 0 || (size_t)n0 >= sizeof q || n1 < 0 || (size_t)n1 >= sizeof ref ||
                n2 < 0 || (size_t)n2 >= sizeof flat || n3 < 0 || (size_t)n3 >= sizeof spl ||
                n4 < 0 || (size_t)n4 >= sizeof want) {
                pdb_mix_unbind(); FAIL("grouped mix query buffer");
            }
            uint64_t runs0, parts0, runs1, parts1, runs2, parts2;
            ray_query_test_part_prune(&runs0, &parts0);
            ray_t* r = ray_eval_str(q);
            ray_query_test_part_prune(&runs1, &parts1);
            ray_t* u = ray_eval_str(ref);
            ray_query_test_part_prune(&runs2, &parts2);
            bool counted = runs1 - runs0 == (cases[i].pruned ? 1u : 0u) &&
                           parts1 - parts0 == cases[i].pruned && runs2 == runs1 && parts2 == parts1;
            bool values = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE && ray_table_nrows(r) > 0 && sp_same(r, u);
            if (values) ray_env_set(ray_sym_intern("_pm_r", 5), r);
            char sorted[96];
            snprintf(sorted, sizeof sorted, "(xasc _pm_r %s)", key);
            ray_t* rs = values ? ray_eval_str(sorted) : NULL;
            ray_t* f = values ? ray_eval_str(flat) : NULL;
            ray_t* sp = values ? ray_eval_str(spl) : NULL;
            values = values && t29_same(rs, f) && t29_same(rs, sp);
            if (values && cases[i].want) {
                ray_t* got = ray_eval_str(want);
                ray_t* exp = ray_eval_str(cases[i].want);
                values = got && exp && !RAY_IS_ERR(got) && !RAY_IS_ERR(exp) && t29_same(got, exp);
                drop_out(got); drop_out(exp);
            }
            drop_out(rs); drop_out(f); drop_out(sp); drop_out(r); drop_out(u);
            if (!values || !counted) {
                pdb_mix_unbind();
                TEST_ASSERT_FMT(values && counted, "grouped mix gen %d case %zu: values=%d counted=%d "
                                "(runs %llu parts %llu): %s", gen, i, (int)values, (int)counted,
                                (unsigned long long)(runs1 - runs0), (unsigned long long)(parts1 - parts0), q);
            }
        }
        pdb_mix_unbind();
    }
    PASS();
}

/* A cast of literals used as a comparison's bound prunes as the literal it
 * denotes (#1742): (as 'DATE "…") and (as (quote DATE) "…") on the
 * partition key drop the partitions the literal drops, also beside another
 * conjunct.  A cast that raises narrows nothing and raises as unpruned.
 * Each answer equals the select with pruning off, (or false p p). */
static test_result_t test_select_parted_prunes_cast_bound(void) {
    static const struct { const char* pred; uint64_t pruned; } cases[] = {
        { "(== date 2024.01.02)", 2 },
        { "(== date (as 'DATE \"2024.01.02\"))", 2 },
        { "(== date (as (quote DATE) \"2024.01.02\"))", 2 },
        { "(>= date (as (quote DATE) 8767))", 1 },
        { "(and (== date (as (quote DATE) \"2024.01.03\")) (> qty 0))", 2 },
        /* an in set is left as written: admitted, not folded */
        { "(in date (as (quote DATE) (list 8766 8768)))", 0 },
        { "(== date (as (quote DATE) 0Nl))", 0 },
    };
    for (int gen = 0; gen < 2; gen++) {
        char root[1024];
        TEST_PATHF(root, "%s/cast_bound%d", ray_test_tmp(CS_TMP), gen);
        if (!pdb_mix_bind(root, gen != 0)) { pdb_mix_unbind(); FAIL("cast bound fixture"); }
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            char q[512], ref[768];
            snprintf(q, sizeof q, "(select {from:_pm_p where:%s n:(count qty) s:(sum qty) a:(min a)})", cases[i].pred);
            snprintf(ref, sizeof ref, "(select {from:_pm_p where:(or false %s %s) n:(count qty) s:(sum qty) a:(min a)})",
                     cases[i].pred, cases[i].pred);
            uint64_t runs0, parts0, runs1, parts1;
            ray_query_test_part_prune(&runs0, &parts0);
            ray_t* r = ray_eval_str(q);
            ray_query_test_part_prune(&runs1, &parts1);
            ray_t* u = ray_eval_str(ref);
            bool counted = parts1 - parts0 == cases[i].pruned && runs1 - runs0 == (cases[i].pruned ? 1u : 0u);
            bool values = r && !RAY_IS_ERR(r) && u && !RAY_IS_ERR(u) && sp_same(r, u);
            drop_out(r); drop_out(u);
            if (!values || !counted) {
                pdb_mix_unbind();
                TEST_ASSERT_FMT(values && counted, "cast bound gen %d: %s: values=%d pruned %llu, want %llu",
                                gen, cases[i].pred, (int)values, (unsigned long long)(parts1 - parts0),
                                (unsigned long long)cases[i].pruned);
            }
        }
        /* a cast that raises: the same error pruned and unpruned, and nothing pruned by it */
        uint64_t runs0, parts0, runs1, parts1;
        ray_query_test_part_prune(&runs0, &parts0);
        ray_t* e1 = ray_eval_str("(select {from:_pm_p where:(== date (as (quote DATE) \"bad\")) n:(count qty)})");
        ray_query_test_part_prune(&runs1, &parts1);
        ray_t* e2 = ray_eval_str("(select {from:_pm_p where:(or false (== date (as (quote DATE) \"bad\")) (== date (as (quote DATE) \"bad\"))) n:(count qty)})");
        bool raised = e1 && RAY_IS_ERR(e1) && e2 && RAY_IS_ERR(e2) &&
                      strcmp(ray_err_code(e1), ray_err_code(e2)) == 0 && parts1 == parts0;
        if (e1 && RAY_IS_ERR(e1)) ray_error_free(e1); else drop_out(e1);
        if (e2 && RAY_IS_ERR(e2)) ray_error_free(e2); else drop_out(e2);
        if (!raised) { pdb_mix_unbind(); FAIL("a raising cast bound"); }
        pdb_mix_unbind();
    }
    PASS();
}

/* Local canonical-looking heads and earlier output aliases must not be
 * mistaken for the native, fresh-name grammar. Keep one admitted control so
 * blanket rejection cannot satisfy the decline assertions. */
static test_result_t test_select_parted_prunes_grouped_if_captures(void) {
    /* These concrete lexical calls intentionally retain their evaluator
     * semantics. A local IF is no special form, but the builtin it holds
     * chooses per row over a boolean condition vector, as `if` does, so it
     * answers the same values; only the pruning is declined. A local NOT only stops the DAG
     * lowering; the `if` still chooses per row over the evaluated condition
     * (#1300). A local SUM still aggregates the rowwise-lowered inner IF in
     * this query shape. */
    static const struct { const char* local; bool pruned; int64_t expected[4]; } heads[] = {
        { NULL,  true,  { 370, 13, 300, 13 } },
        { "if",  false, { 370, 13, 300, 13 } },
        { "sum", false, { 370, 13, 300, 13 } },
        { "not", false, { 370, 13, 300, 13 } },
    };
    for (int gen = 0; gen < 2; gen++) {
        char path[1024];
        TEST_PATHF(path, "%s/group_capture%d", ray_test_tmp(CS_TMP), gen);
        ray_t* t = pdb_make_grouped_if(path, gen != 0);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        pdb_grouped_if_bind(t);
        for (size_t i = 0; i < sizeof heads / sizeof heads[0]; i++) {
            const int64_t* expected = heads[i].expected;
            char q[1024], ref[1536], actual[1536], reference[2048];
            const char* pred = "(== date 2024.01.02)";
            const char* output = "by:g s:(sum (if (not (== x 0)) a b)) t:(sum (if (not (== x 0)) b a))";
            int a = snprintf(q, sizeof q, "(select {from:_prune_grouped_source where:%s %s})", pred, output);
            int b = snprintf(ref, sizeof ref, "(select {from:_prune_grouped_source where:(or false %s %s) %s})", pred, pred, output);
            int c, d;
            if (heads[i].local) {
                c = snprintf(actual, sizeof actual, "((fn [%s] %s) %s)", heads[i].local, q, heads[i].local);
                d = snprintf(reference, sizeof reference, "((fn [%s] %s) %s)", heads[i].local, ref, heads[i].local);
            } else {
                c = snprintf(actual, sizeof actual, "%s", q);
                d = snprintf(reference, sizeof reference, "%s", ref);
            }
            if (a < 0 || (size_t)a >= sizeof q || b < 0 || (size_t)b >= sizeof ref ||
                c < 0 || (size_t)c >= sizeof actual || d < 0 || (size_t)d >= sizeof reference) {
                pdb_grouped_if_bind(NULL); ray_release(t); FAIL("grouped capture query buffer");
            }
#ifdef DEBUG
            (void)ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* r = ray_eval_str(actual);
#ifdef DEBUG
            uint64_t created = ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* u = ray_eval_str(reference);
            bool values = pdb_grouped_if_values(r, false, expected) &&
                          pdb_grouped_if_values(u, false, expected) && sp_same(r, u);
            bool structural = true;
#ifdef DEBUG
            structural = created == (uint64_t)heads[i].pruned &&
                         ray_query_test_parted_pruned_sources(true) == 0;
#endif
            drop_out(r); drop_out(u);
            if (!values || !structural) {
                pdb_grouped_if_bind(NULL); ray_release(t);
                TEST_ASSERT_FMT(values && structural, "group capture gen %d case %zu: values=%d structural=%d: %s",
                                gen, i, (int)values, (int)structural, actual);
            }
        }
        /* Tick-quoted Accepted resolves to the preceding grouped output,
         * not a literal string. Preserve the owned reaggregation refusal. */
        const char* outputs = "by:g Accepted:(sum (if (== act 'New) qty 0)) s:(sum (if (== act 'Accepted) qty 0)) t:(sum (if (!= act 'Accepted) qty 0))";
        char q[1024], ref[1536];
        int a = snprintf(q, sizeof q, "(select {from:_prune_grouped_source where:(== date 2024.01.02) %s})", outputs);
        int b = snprintf(ref, sizeof ref, "(select {from:_prune_grouped_source where:(or false (== date 2024.01.02) (== date 2024.01.02)) %s})", outputs);
        if (a < 0 || (size_t)a >= sizeof q || b < 0 || (size_t)b >= sizeof ref) {
            pdb_grouped_if_bind(NULL); ray_release(t); FAIL("grouped alias query buffer");
        }
#ifdef DEBUG
        (void)ray_query_test_parted_pruned_sources(true);
#endif
        ray_t* r = ray_eval_str(q);
        /* Error detail is thread-local: inspect it before the next eval. */
        const char* msg = ray_error_msg();
        bool actual_error = r && RAY_IS_ERR(r) && !strcmp(ray_err_code(r), "domain") &&
                            msg && strstr(msg, "`Accepted`") && strstr(msg, "cannot be aggregated again");
#ifdef DEBUG
        uint64_t created = ray_query_test_parted_pruned_sources(true);
#endif
        ray_t* u = ray_eval_str(ref);
        msg = ray_error_msg();
        bool reference_error = u && RAY_IS_ERR(u) && !strcmp(ray_err_code(u), "domain") &&
                               msg && strstr(msg, "`Accepted`") && strstr(msg, "cannot be aggregated again");
        bool errors = actual_error && reference_error;
        bool structural = true;
#ifdef DEBUG
        structural = created == 0 && ray_query_test_parted_pruned_sources(true) == 0;
#endif
        drop_out(r); drop_out(u);
        pdb_grouped_if_bind(NULL); ray_release(t);
        TEST_ASSERT_FMT(errors && structural, "group alias gen %d: domain=%d structural=%d", gen, (int)errors, (int)structural);
    }
    PASS();
}

/* Canonical-looking heads with lexical bindings, quoted heads and opaque
 * effectful helpers remain conservative. Compare the same query without a
 * necessary mask; do not assume scalar rebinding dictates query lowering. */
static test_result_t test_select_parted_prunes_head_bindings(void) {
    static const struct { const char* names; const char* args; const char* pred; const char* output; } qs[] = {
        { "not", "not", "(and (== date 2024.01.02) (not (< a 8)))", "a: a" },
        { "if", "if", "(== date 2024.01.02)", "q: (if (< a 8) a 0)" },
        { "first", "first", "(== date 2024.01.02)", "by: b f: (first a) l: (last a)" },
        { "count distinct", "count distinct", "(== date 2024.01.02)", "c: (count (distinct a))" },
        { "", "", "(== date 2024.01.02)", "s: ('sum a)" },
        { "f", "(fn [x] (do (set _prune_hits (+ _prune_hits 1)) x))", "(== date 2024.01.02)", "a: (f a)" },
    };
    for (int gen = 0; gen < 2; gen++) {
        char path[1024];
        TEST_PATHF(path, "%s/heads%d", ray_test_tmp(CS_TMP), gen);
        ray_t* t = pdb_make(path, gen ? 7 : 0, false);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        sp_bind(t);
        for (size_t i = 0; i < sizeof qs / sizeof qs[0]; i++) {
            char q[1024], ref[1536];
            snprintf(q, sizeof q, "((fn [%s] (select {from: t where: %s %s})) %s)",
                     qs[i].names, qs[i].pred, qs[i].output, qs[i].args);
            snprintf(ref, sizeof ref, "((fn [%s] (select {from: t where: (or false %s %s) %s})) %s)",
                     qs[i].names, qs[i].pred, qs[i].pred, qs[i].output, qs[i].args);
            drop_out(ray_eval_str("(set _prune_hits 0)"));
#ifdef DEBUG
            (void)ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* r = ray_eval_str(q);
#ifdef DEBUG
            uint64_t created = ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* u = ray_eval_str(ref);
            bool structural = true;
#ifdef DEBUG
            structural = created == 0 && ray_query_test_parted_pruned_sources(true) == 0;
#endif
            bool values = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE && sp_same(r, u);
#ifdef DEBUG
            structural = structural && ray_query_test_parted_pruned_sources(true) == 0;
#endif
            drop_out(r); drop_out(u);
            bool effect = true;
            if (i == 5) {
                ray_t* seen = ray_eval_str("(> _prune_hits 0)");
                effect = seen && !RAY_IS_ERR(seen) && seen->type == -RAY_BOOL && seen->b8;
                drop_out(seen);
            }
            if (!values || !structural || !effect) {
                sp_bind(NULL); ray_release(t);
                TEST_ASSERT_FMT(values && structural && effect, "head gen %d case %zu: values=%d structural=%d effect=%d: %s",
                                gen, i, (int)values, (int)structural, (int)effect, q);
            }
        }
        sp_bind(NULL); ray_release(t);
    }
    PASS();
}

/* Pruned answers (or errors) equal the unpruned scan's, on generation 0 and
 * 2, for every shape and prunable predicate (nothing surviving included);
 * generation 0 decodes nothing.  On these even partitions that includes the
 * whole scan's oddities (an empty first-partition group under by: on the
 * key, a `type` error for a distinct of the key).  On uneven partitions the
 * whole scan's spurious empty first-partition group under by: on the key
 * no longer appears when pruning applies (see prunes_by_key_uneven); it
 * still appears when nothing survives, as on dev, and for unpruned shapes. */
static test_result_t test_select_parted_prunes_same(void) {
    ray_t* t0 = pdb_make(ray_test_tmp(CS_TMP "/sq0"), 0, false);
    ray_t* t2 = pdb_make(ray_test_tmp(CS_TMP "/sq2"), 7, false);
    TEST_ASSERT_TRUE(t0 && t2);
    for (int i = 0; sp_shapes[i]; i++) {
        for (int k = 0; sp_preds[k]; k++) {
            sp_bind(t0);
            ray_enc_counters_reset();
            ray_t* p0 = sp_eval(i, sp_preds[k], false);
            ray_enc_counters_t c; ray_enc_counters_get(&c);
            ray_t* u0 = sp_eval(i, sp_preds[k], true);
            sp_bind(t2);
            ray_t* p2 = sp_eval(i, sp_preds[k], false);
            bool gen = sp_same(p0, p2);
            /* the count-in-where shape (14) is not pruned, and its `or` form
             * answers differently on the whole scan already (on dev too) */
            bool unp = i == 14 || sp_same(p0, u0);
            drop_out(p0); drop_out(u0); drop_out(p2);
            TEST_ASSERT_FMT(gen, "shape %d pred %s: generations agree", i, sp_preds[k]);
            TEST_ASSERT_FMT(unp, "shape %d pred %s: pruned equals unpruned", i, sp_preds[k]);
            TEST_ASSERT_EQ_U(c.materialized, 0);
        }
    }
    sp_bind(NULL);
    ray_release(t0); ray_release(t2);
    PASS();
}

/* Mixed generations and a ragged tail (the last partition lacks b): the
 * pruned answer equals all-generation-0's.  A where that prunes the ragged
 * partition (or prunes everything) answers as the whole table would, never
 * touching it; one that keeps it, or a shape that is not pruned, leaves the
 * source unpruned (the existing ragged-table behaviour, not compared here). */
static test_result_t test_select_parted_prunes_mixed(void) {
    static const unsigned masks[] = { 0x5, 0x2 };
    ray_t* t0 = pdb_make(ray_test_tmp(CS_TMP "/sx0"), 0, false);
    TEST_ASSERT_NOT_NULL(t0);
    for (int rag = 0; rag < 2; rag++) {
        for (int m = 0; m < 2; m++) {
            char rm[1024];
            TEST_PATHF(rm, "%s/sxm_%d_%d", ray_test_tmp(CS_TMP), m, rag);
            ray_t* tm = pdb_make(rm, masks[m], rag);
            TEST_ASSERT_NOT_NULL(tm);
            for (int i = 0; sp_shapes[i]; i++) {
                for (int k = 0; sp_preds[k]; k++) {
                    if (rag && (k == 3 || k == 4)) continue;     /* keeps 01.03 */
                    if (rag && i >= 11) continue;                /* not pruned: reads 01.03 */
                    sp_bind(t0);
                    ray_t* a = sp_eval(i, sp_preds[k], false);
                    sp_bind(tm);
                    ray_t* b = sp_eval(i, sp_preds[k], false);
                    bool same = sp_same(a, b) && !RAY_IS_ERR(b);
                    drop_out(a); drop_out(b);
                    TEST_ASSERT_FMT(same, "mask %u ragged %d shape %d pred %s", masks[m], rag, i, sp_preds[k]);
                }
            }
            ray_release(tm);
        }
    }
    sp_bind(NULL);
    ray_release(t0);
    PASS();
}

/* Head names present as real parted columns: a builtin wins over a column
 * of its name as a call's head (#2072), so each query prunes as it does
 * over a table without such columns, and answers as its unprunable twin.
 * LAST, absent from the schema, is the control. */
static ray_t* pdb_make_head_columns(const char* root, unsigned gen2) {
    static const char* const names[] = { "not", "if", "first", "distinct" };
    for (int p = 0; p < 3; p++) {
        /* The caller has a 256-byte root; leave room for the date suffix. */
        char dir[1024]; TEST_PATHF(dir, "%s/2024.01.0%d/t", root, p + 1);
        ray_t* t = ray_table_new(6);
        ray_t* a = i64_col(3000, 3 + p);
        ray_t* b = i64_col(3000, 5);
        for (int64_t i = 0; i < 3000; i++) ((int64_t*)ray_data(b))[i] += p;
        t = ray_table_add_col(t, ray_sym_intern("a", 1), a);
        if (t && !RAY_IS_ERR(t)) t = ray_table_add_col(t, ray_sym_intern("b", 1), b);
        for (size_t i = 0; i < sizeof names / sizeof names[0] && t && !RAY_IS_ERR(t); i++)
            t = ray_table_add_col(t, ray_sym_intern(names[i], strlen(names[i])), a);
        ray_release(a); ray_release(b);
        if (!t || RAY_IS_ERR(t)) { drop_out(t); return NULL; }
        ray_err_t e = ray_splay_save_mode(t, dir, NULL,
            (gen2 >> p) & 1 ? RAY_COMPRESS_ON : RAY_COMPRESS_OFF);
        ray_release(t);
        if (e != RAY_OK) return NULL;
    }
    ray_t* t = ray_read_parted(root, "t");
    if (t && RAY_IS_ERR(t)) { ray_error_free(t); return NULL; }
    return t;
}
static test_result_t test_select_parted_prunes_table_heads(void) {
    static const struct { const char* pred; const char* output; uint64_t expected; } qs[] = {
        { "(and (== date 2024.01.02) (not (< a 8)))", "a: a", 1 },
        { "(== date 2024.01.02)", "q: (if (< a 8) a b)", 1 },
        { "(== date 2024.01.02)", "by: b q: (first a)", 1 },
        { "(== date 2024.01.02)", "q: (count (distinct a))", 1 },
        { "(== date 2024.01.02)", "by: b q: (last a)", 1 },
    };
    for (int gen = 0; gen < 2; gen++) {
        char path[1024]; TEST_PATHF(path, "%s/tableheads%d", ray_test_tmp(CS_TMP), gen);
        ray_t* t = pdb_make_head_columns(path, gen ? 7 : 0);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        sp_bind(t);
        for (size_t i = 0; i < sizeof qs / sizeof qs[0]; i++) {
            char q[512], ref[768];
            snprintf(q, sizeof q, "(select {from: t where: %s %s})", qs[i].pred, qs[i].output);
            snprintf(ref, sizeof ref, "(select {from: t where: (or false %s %s) %s})",
                     qs[i].pred, qs[i].pred, qs[i].output);
            uint64_t created = 0, reference = 0;
#ifdef DEBUG
            (void)ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* r = ray_eval_str(q);
#ifdef DEBUG
            created = ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* u = ray_eval_str(ref);
            /* An error would keep its category on both; LAST must succeed,
             * proving that this source can be pruned. */
            bool values = r && u && RAY_IS_ERR(r) && RAY_IS_ERR(u)
                ? strcmp(ray_err_code(r), ray_err_code(u)) == 0
                : r && u && !RAY_IS_ERR(r) && !RAY_IS_ERR(u) &&
                  r->type == RAY_TABLE && u->type == RAY_TABLE && sp_same(r, u);
            if (i == 4 && (!r || RAY_IS_ERR(r) || r->type != RAY_TABLE)) values = false;
            bool structural = true;
#ifdef DEBUG
            reference = ray_query_test_parted_pruned_sources(true);
            structural = created == qs[i].expected && reference == 0;
#endif
            drop_out(r); drop_out(u);
            if (!values || !structural) {
                sp_bind(NULL); ray_release(t);
                TEST_ASSERT_FMT(values && structural,
                    "table head gen %d case %zu: values=%d created=%llu expected=%llu reference=%llu: %s",
                    gen, i, (int)values, (unsigned long long)created,
                    (unsigned long long)qs[i].expected, (unsigned long long)reference, q);
            }
        }
        sp_bind(NULL); ray_release(t);
    }
    PASS();
}

/* Build genuine compact-width runtime SYM clause keys, not a forged header.
 * The parsed clause expressions remain unevaluated; the public SELECT entry
 * receives a normal dictionary value. */
static ray_t* pdb_select_key_width(const char* clauses, uint8_t width) {
    ray_t* d = ray_eval_str(clauses);
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
    ray_t* old_keys = ray_dict_keys(d);
    ray_t* vals = ray_dict_vals(d);
    if (d->type != RAY_DICT || !old_keys || old_keys->type != RAY_SYM || !vals || vals->type != RAY_LIST) {
        ray_release(d);
        return ray_error("type", "compact clause fixture: expected dictionary");
    }
    ray_t* keys = ray_sym_vec_new(width, old_keys->len);
    if (!keys || RAY_IS_ERR(keys)) { ray_release(d); return keys ? keys : ray_error("oom", NULL); }
    for (int64_t i = 0; i < old_keys->len; i++) {
        int64_t id = ray_vec_get_sym_id(old_keys, i);
        if (id <= 0 || (uint64_t)id >= UINT16_MAX) {
            ray_release(keys); ray_release(d);
            return ray_error("domain", "compact clause fixture: runtime id outside W16 range");
        }
        if (width == RAY_SYM_W16) ((uint16_t*)ray_data(keys))[i] = (uint16_t)id;
        else ((uint32_t*)ray_data(keys))[i] = (uint32_t)id;
    }
    keys->len = old_keys->len; /* freshly allocated initialized cells, all non-NULL */
    ray_retain(vals);
    ray_t* compact = ray_dict_new(keys, vals); /* consumes both sides */
    ray_release(d);
    if (!compact || RAY_IS_ERR(compact)) return compact ? compact : ray_error("oom", NULL);
    ray_t* r = ray_select(&compact, 1);
    ray_release(compact);
    return r;
}

static test_result_t test_select_parted_prunes_dictionary_key_widths(void) {
    static const uint8_t widths[] = { RAY_SYM_W16, RAY_SYM_W32 };
    for (int gen = 0; gen <= 1; gen++) {
        char path[1024]; TEST_PATHF(path, "%s/compact_keys%d", ray_test_tmp(CS_TMP), gen);
        ray_t* t = pdb_make(path, gen ? 7u : 0u, false);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        sp_bind(t);
        for (size_t wi = 0; wi < sizeof(widths)/sizeof(widths[0]); wi++) {
            for (int alias = 0; alias <= 1; alias++) {
                const char* name = alias ? "a" : "q";
                char actual[256], reference[320];
                snprintf(actual, sizeof(actual), "{%s:(if (< a 8) a 0) from:t where:(== date 2024.01.02)}", name);
                snprintf(reference, sizeof(reference), "{%s:(if (< a 8) a 0) from:t where:(or false (== date 2024.01.02) (== date 2024.01.02))}", name);
#ifdef DEBUG
                ray_query_test_parted_pruned_sources(true);
#endif
                ray_t* r = pdb_select_key_width(actual, widths[wi]);
                uint64_t created = 0, ref_created = 0;
#ifdef DEBUG
                created = ray_query_test_parted_pruned_sources(true);
#endif
                ray_t* u = pdb_select_key_width(reference, widths[wi]);
#ifdef DEBUG
                ref_created = ray_query_test_parted_pruned_sources(true);
#endif
                bool values = r && u && !RAY_IS_ERR(r) && !RAY_IS_ERR(u) &&
                              r->type == RAY_TABLE && u->type == RAY_TABLE && sp_same(r, u);
                bool structural = true;
#ifdef DEBUG
                /* named like the column `a` it reads, the IF is pruned too:
                 * no later output reads `a` (#1698) */
                structural = created == 1u && ref_created == 0;
#endif
                drop_out(r); drop_out(u);
                if (!values || !structural) {
                    sp_bind(NULL); ray_release(t);
                    TEST_ASSERT_FMT(false, "compact query keys gen=%d width=%u alias=%d values=%d created=%llu reference=%llu",
                                    gen, (unsigned)widths[wi], alias, values,
                                    (unsigned long long)created, (unsigned long long)ref_created);
                }
            }
        }
        sp_bind(NULL); ray_release(t);
    }
    PASS();
}

/* TAKE is evaluated after pruning admission. Preserve the unpruned query's
 * effective behavior and exactly-once effect even if TAKE changes a head. */
static test_result_t test_select_parted_prunes_take_head_effects(void) {
    for (int gen = 0; gen <= 1; gen++) {
        char path[1024]; TEST_PATHF(path, "%s/take_heads%d", ray_test_tmp(CS_TMP), gen);
        ray_t* t = pdb_make(path, gen ? 7u : 0u, false);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        sp_bind(t);
        for (int which = 0; which < 2; which++) {
            const char* head = which ? "first" : "not";
            const char* output = which ? "(first a)" : "(sum a)";
            const char* by = which ? " by:date" : "";
            const char* where = which ? "(== date 2024.01.02)" : "(and (== date 2024.01.02) (not (< a 4)))";
            const char* replacement = which ? "(fn [_x] (count (at t 'a)))" : "(fn [_x] _x)";
            char setup[256], restore[128], effect[512], actual[1024], reference[1280];
            snprintf(setup, sizeof(setup), "(do (set _prune_saved_head %s) (set _prune_take_hits 0))", head);
            snprintf(restore, sizeof(restore), "(set %s _prune_saved_head)", head);
            snprintf(effect, sizeof(effect), "(do (set _prune_take_hits (+ _prune_take_hits 1)) (set %s %s) 1)", head, replacement);
            snprintf(actual, sizeof(actual), "(select {q:%s from:t where:%s%s take:%s})", output, where, by, effect);
            snprintf(reference, sizeof(reference), "(select {q:%s from:t where:(or false %s %s)%s take:%s})", output, where, where, by, effect);
            ray_t* init = ray_eval_str(setup);
            bool ready = init && !RAY_IS_ERR(init);
            drop_out(init);
#ifdef DEBUG
            ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* r = ready ? ray_eval_str(actual) : NULL;
            /* Demand under the changed binding, before restoring the head. */
            ray_t* r_wire = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE ? ray_ser(r) : NULL;
            uint64_t created = 0, ref_created = 0;
#ifdef DEBUG
            created = ray_query_test_parted_pruned_sources(true);
#endif
            ray_t* reset = ray_eval_str(restore);
            bool restored = reset && !RAY_IS_ERR(reset);
            drop_out(reset);
            ray_t* u = ready && restored ? ray_eval_str(reference) : NULL;
            ray_t* u_wire = u && !RAY_IS_ERR(u) && u->type == RAY_TABLE ? ray_ser(u) : NULL;
#ifdef DEBUG
            ref_created = ray_query_test_parted_pruned_sources(true);
#endif
            reset = ray_eval_str(restore);
            restored = restored && reset && !RAY_IS_ERR(reset);
            drop_out(reset);
            ray_t* hits = ray_eval_str("_prune_take_hits");
            bool values = r && u && !RAY_IS_ERR(r) && !RAY_IS_ERR(u) &&
                          r->type == RAY_TABLE && u->type == RAY_TABLE &&
                          r_wire && u_wire && !RAY_IS_ERR(r_wire) && !RAY_IS_ERR(u_wire) &&
                          r_wire->len == u_wire->len &&
                          memcmp(ray_data(r_wire), ray_data(u_wire), (size_t)r_wire->len) == 0 && sp_same(r, u);
            bool once_each = hits && !RAY_IS_ERR(hits) && hits->type == -RAY_I64 && hits->i64 == 2;
            bool structural = true;
#ifdef DEBUG
            structural = created == 1 && ref_created == 0;
#endif
            drop_out(r_wire); drop_out(u_wire);
            drop_out(r); drop_out(u); drop_out(hits);
            if (!ready || !restored || !values || !once_each || !structural) {
                sp_bind(NULL); ray_release(t);
                TEST_ASSERT_FMT(false, "take head gen=%d head=%s ready=%d restored=%d values=%d once=%d created=%llu reference=%llu",
                                gen, head, ready, restored, values, once_each,
                                (unsigned long long)created, (unsigned long long)ref_created);
            }
        }
        sp_bind(NULL); ray_release(t);
    }
    PASS();
}

/* A lambda formal named like the key shadows it: the where compares the
 * formal, so nothing is pruned and the answer is the whole table's. */
static test_result_t test_select_parted_prunes_shadow(void) {
    ray_t* t = pdb_make(ray_test_tmp(CS_TMP "/sh"), 7, false);
    TEST_ASSERT_NOT_NULL(t);
    sp_bind(t);
    ray_release(t);
    ray_t* a = ray_eval_str("((fn [date] (select {s: (sum a) from: t where: (<= date 2024.01.01)})) 2024.01.01)");
    ray_t* b = ray_eval_str("(select {s: (sum a) from: t})");
    ray_t* c = ray_eval_str("((fn [date] (select {a: a from: t where: (== date 2024.01.02)})) 2024.01.01)");
    bool same = sp_same(a, b);
    bool none = c && !RAY_IS_ERR(c) && c->type == RAY_TABLE && ray_table_nrows(c) == 0;
    drop_out(a); drop_out(b); drop_out(c);
    sp_bind(NULL);
    TEST_ASSERT_TRUE(same);
    TEST_ASSERT_TRUE(none);
    PASS();
}

/* Nothing survives, partitions of different sizes: the source is the
 * stand-in alone (01.01's key, one synthetic row), nothing is decoded, and
 * the answers equal the whole scan's — an empty table with the source's
 * schema, a zero count, and no group under by: date (an empty selection
 * forms no group, as in memory). */
static test_result_t test_select_parted_prunes_none(void) {
    static const int64_t rows[3] = { 2500, 700, 1800 };
    ray_t* t = pdb_make_rows(ray_test_tmp(CS_TMP "/sn"), 7, false, rows);
    TEST_ASSERT_NOT_NULL(t);
    ray_release(t);
    static const char* const qs[] = {
        "(select {from: t where: %s})",
        "(select {c: (count a) s: (sum b) from: t where: %s})",
        "(select {c: (count a) by: date from: t where: %s})",
        "(select {c: (count a) by: b from: t where: %s})",
        "(select {a: a from: t where: %s desc: a take: 3})",
        NULL,
    };
    ray_t* got[5] = {0};
    for (int i = 0; qs[i]; i++) {
        t = ray_read_parted(ray_test_tmp(CS_TMP "/sn"), "t");
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        sp_bind(t);
        ray_release(t);
        char q[256], u[256];
        snprintf(q, sizeof q, qs[i], "(> date 2024.01.03)");
        snprintf(u, sizeof u, qs[i], "(or (> date 2024.01.03) (> date 2024.01.03))");
        ray_enc_counters_reset();
        got[i] = ray_eval_str(q);
        ray_enc_counters_t c; ray_enc_counters_get(&c);
        ray_t* ref = ray_eval_str(u);
        bool same = sp_same(got[i], ref);
        drop_out(ref);
        TEST_ASSERT_FMT(same, "%s: equals the whole scan", q);
        TEST_ASSERT_FMT(c.materialized == 0, "%s: materialized %llu", q, (unsigned long long)c.materialized);
    }
    sp_bind(NULL);
    bool shape = got[0] && got[0]->type == RAY_TABLE && ray_table_nrows(got[0]) == 0 && ray_table_ncols(got[0]) == 3;
    ray_t* cnt = got[1] && got[1]->type == RAY_TABLE ? ray_table_get_col(got[1], ray_sym_intern("c", 1)) : NULL;
    bool zero = cnt && cnt->len == 1 && ((const int64_t*)ray_data(cnt))[0] == 0;
    ray_t* key = got[2] && got[2]->type == RAY_TABLE ? ray_table_get_col(got[2], ray_sym_intern("date", 4)) : NULL;
    bool group = key && key->type == RAY_DATE && key->len == 0;
    bool by_b = got[3] && got[3]->type == RAY_TABLE && ray_table_nrows(got[3]) == 0;
    bool topk = got[4] && got[4]->type == RAY_TABLE && ray_table_nrows(got[4]) == 0;
    for (int i = 0; i < 5; i++) drop_out(got[i]);
    TEST_ASSERT_TRUE(shape);
    TEST_ASSERT_TRUE(zero);
    TEST_ASSERT_TRUE(group);
    TEST_ASSERT_TRUE(by_b);
    TEST_ASSERT_TRUE(topk);
    PASS();
}

/* Uneven partitions (50/2000/3/4000/10 rows): a group by the key over a where
 * selecting the third partition answers the single correct group, on
 * generation 0 and 2.  The whole scan (dev) also answers an empty group for
 * 2024.01.01 here (its first partition has no survivor and fewer rows pass
 * than it holds); pruning drops that partition, and the spurious group with
 * it. */
static test_result_t test_select_parted_prunes_by_key_uneven(void) {
    static const int64_t rows[5] = { 50, 2000, 3, 4000, 10 };
    ray_t* t[2] = { NULL, NULL };
    for (int g = 0; g < 2; g++) {
        const char* root = g ? ray_test_tmp(CS_TMP "/bu2") : ray_test_tmp(CS_TMP "/bu0");
        for (int p = 0; p < 5; p++) {
            char dir[1024]; TEST_PATHF(dir, "%s/2024.01.0%d/t", root, p + 1);
            ray_t* x = ray_table_new(2);
            ray_t* a = i64_col(rows[p], 1);
            ray_t* b = i64_col(rows[p], 7);
            x = ray_table_add_col(x, ray_sym_intern("a", 1), a);
            x = ray_table_add_col(x, ray_sym_intern("b", 1), b);
            ray_release(a); ray_release(b);
            TEST_ASSERT_TRUE(ray_splay_save_mode(x, dir, NULL, g ? RAY_COMPRESS_ON : RAY_COMPRESS_OFF) == RAY_OK);
            ray_release(x);
        }
        t[g] = ray_read_parted(root, "t");
        TEST_ASSERT_TRUE(t[g] && !RAY_IS_ERR(t[g]));
    }
    static const struct { const char* q; int ng; int32_t d[2]; int64_t c[2]; } qs[] = {
        { "(select {c: (count a) by: date from: t where: (== date 2024.01.03)})",               1, { 8768, 0 }, { 3, 0 } },
        { "(select {c: (count a) by: date from: t where: (in date [2024.01.03 2024.01.05])})",  2, { 8768, 8770 }, { 3, 10 } },
        { "(select {c: (count a) by: date from: t where: (and (== date 2024.01.03) (> a 0))})", 1, { 8768, 0 }, { 2, 0 } },
        { NULL, 0, { 0, 0 }, { 0, 0 } },
    };
    for (int i = 0; qs[i].q; i++) {
        ray_t* r[2];
        for (int g = 0; g < 2; g++) { sp_bind(t[g]); r[g] = ray_eval_str(qs[i].q); }
        bool same = sp_same(r[0], r[1]);
        ray_t* d = r[0] && !RAY_IS_ERR(r[0]) && r[0]->type == RAY_TABLE ? ray_table_get_col(r[0], ray_sym_intern("date", 4)) : NULL;
        ray_t* c = r[0] && !RAY_IS_ERR(r[0]) && r[0]->type == RAY_TABLE ? ray_table_get_col(r[0], ray_sym_intern("c", 1)) : NULL;
        bool ok = d && c && d->type == RAY_DATE && d->len == qs[i].ng && c->len == qs[i].ng;
        for (int k = 0; ok && k < qs[i].ng; k++)
            ok = ((const int32_t*)ray_data(d))[k] == qs[i].d[k] && ((const int64_t*)ray_data(c))[k] == qs[i].c[k];
        drop_out(r[0]); drop_out(r[1]);
        TEST_ASSERT_FMT(same, "%s: generations agree", qs[i].q);
        TEST_ASSERT_FMT(ok, "%s: the surviving groups only", qs[i].q);
    }
    sp_bind(NULL);
    ray_release(t[0]); ray_release(t[1]);
    PASS();
}

/* A grouped non-aggregate output over a generation-2 table decodes only the
 * columns it names (and the key): the full-table evaluation behind the
 * per-group scatter binds the referenced columns, not every column.  The
 * DAG scatter (an integer key) and the eval-level group (a STR key) both. */
static test_result_t test_grouped_nonagg_binds_referenced(void) {
    TEST_ASSERT_STR_EQ(ev_code("(set t (table ['k 's 'v 'w 'z] (list (% (til 3000) 7) (at (list \"a\" \"b\" \"c\") (% (til 3000) 3)) (til 3000) (* 2 (til 3000)) (* 3 (til 3000)))))"), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/gnb\" t {compress: true})")), "");
    static const char* const qs[] = {
        "(select {x: (+ v 1) by: k from: u})",
        "(select {x: (+ v 1) by: s from: u})",
        NULL,
    };
    for (int i = 0; qs[i]; i++) {
        TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set u (.db.splayed.get \"" CS_TMP "/gnb\"))")), "");   /* nothing cached */
        ray_enc_counters_reset();
        ray_t* r = ray_eval_str(qs[i]);
        ray_enc_counters_t c; ray_enc_counters_get(&c);
        bool ok = r && !RAY_IS_ERR(r) && r->type == RAY_TABLE;
        if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
        TEST_ASSERT_FMT(ok, "%s: answered", qs[i]);
        TEST_ASSERT_FMT(c.materialized == 2, "%s: materialized %llu, expected 2 (the key and v)",
                        qs[i], (unsigned long long)c.materialized);
    }
    PASS();
}

/* simplify_agg_idiom: (first (asc c)) -> min is taken only for a null-free
 * column.  Over a parted generation-0 column with a null in one segment the
 * rewrite declines and the group answers as the same rows in memory; the
 * parted null-free column still takes it. */
static test_result_t test_query_first_asc_parted_nulls_gen0(void) {
    ray_t* s0 = i64_col(5, 1); ray_t* s1 = i64_col(5, 1);
    ray_vec_set_null(s1, 2, true);
    ray_t* w = ray_alloc(2 * sizeof(ray_t*));
    w->type = RAY_PARTED_BASE + RAY_I64; w->len = 2; w->attrs = 0;
    memset(w->aux, 0, 16);
    ((ray_t**)ray_data(w))[0] = s0; ((ray_t**)ray_data(w))[1] = s1;
    ray_t* t = ray_table_new(1);
    t = ray_table_add_col(t, ray_sym_intern("p", 1), w);
    ray_release(w);
    ray_t* kc = ray_vec_new(RAY_I64, 10); kc->len = 10;
    memset(ray_data(kc), 0, 10 * sizeof(int64_t));
    t = ray_table_add_col(t, ray_sym_intern("k", 1), kc);
    ray_release(kc);
    ray_env_set(ray_sym_intern("pt", 2), t);
    /* the rewrite declines (simplify_agg_idiom sees the segment's null);
     * the group then answers as the same rows in memory do */
    ray_t* fl = ray_eval_str("(at (select {m: (first (asc p)) by: k from: "
                             "(table [p k] (list [0 1 2 3 4 0 1 0N 3 4] [0 0 0 0 0 0 0 0 0 0]))}) 'm)");
    TEST_ASSERT_TRUE(fl && !RAY_IS_ERR(fl) && fl->type == RAY_I64 && fl->len == 1);
    ray_t* r = ray_eval_str("(at (select {m: (first (asc p)) by: k from: pt}) 'm)");
    TEST_ASSERT_FMT(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 1, "%s",
                    r && RAY_IS_ERR(r) ? ray_error_msg() : "not one I64");
    TEST_ASSERT_EQ_I(ray_vec_is_null(r, 0), ray_vec_is_null(fl, 0));
    if (!ray_vec_is_null(fl, 0)) TEST_ASSERT_EQ_I(((const int64_t*)ray_data(r))[0], ((const int64_t*)ray_data(fl))[0]);
    ray_release(r); ray_release(fl);
    /* without a null the rewrite is taken: the answer is the minimum */
    ray_vec_set_null(s1, 2, false);
    ((int64_t*)ray_data(s1))[2] = 7;
    s1->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;
    r = ray_eval_str("(select {m: (first (asc p)) by: k from: pt})");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_TABLE);
    ray_t* col = ray_table_col(r, ray_sym_intern("m", 1));
    TEST_ASSERT_TRUE(col && col->len == 1 && ((const int64_t*)ray_data(col))[0] == 0);
    ray_release(r);
    ray_release(t);
    PASS();
}

/* Planning a full select reads metadata only: no column is materialized
 * before the first ray_execute. */
static test_result_t test_select_planning_no_materialize(void) {
    TEST_ASSERT_STR_EQ(ev_code("(set t (table ['k 'v 's] (list [1 2 3 4 5 6] [1.5 2.5 3.5 4.5 5.5 6.5] [\"a\" \"b\" \"a\" \"c\" \"b\" \"a\"])))"), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/sp\" t {compress: true})")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set u (.db.splayed.get \"" CS_TMP "/sp\"))")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(.db.splayed.set \"" CS_TMP "/spz\" (table ['v] (list (til 70000))) {compress: true})")), "");
    TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set w (.db.splayed.get \"" CS_TMP "/spz\"))")), "");
    static const char* const qs[] = {
        "(select {from: u where: (> k 2)})",
        "(select {s: (sum v) from: u by: k})",
        "(select {from: u where: (in k [1 3 5])})",
        "(select {from: u where: (== s \"a\")})",           /* a scalar reduction or group-by under a filter pre-executes it in query.c, never reaching ray_execute */
        "(select {s: (sum v) from: w})",                /* 70000 rows: CHUNK_ZONE recorded */
        NULL,
    };
    for (int i = 0; qs[i]; i++) {
        /* a fresh table per query: a column decoded by an earlier one stays cached */
        TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set u (.db.splayed.get \"" CS_TMP "/sp\"))")), "");
        TEST_ASSERT_STR_EQ(ev_code(ray_test_tmp("(set w (.db.splayed.get \"" CS_TMP "/spz\"))")), "");
        ray_enc_counters_reset();
        ray_t* r = ray_eval_str(qs[i]);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "query %d: %s", i, r ? ray_err_code(r) : "null");
        ray_release(r);
        ray_enc_counters_t c; ray_enc_counters_get(&c);
        /* query 4 is answered at planning from the directory (P2 Task 10,
         * finding C3), so it never reaches ray_execute: nothing decodes */
        if (i == 4) TEST_ASSERT_FMT(c.at_first_exec == UINT64_MAX && c.materialized == 0,
                                    "query %d: answered from the directory", i);
        else TEST_ASSERT_FMT(c.at_first_exec == 0, "query %d materialized %llu columns before execution",
                             i, (unsigned long long)c.at_first_exec);
    }
    PASS();
}

/* A computed key beside a renamed one over a parted generation-2 table is
 * deferred to the per-partition group kernel, as over generation 0.  The
 * select's streamable-key gate read an encoded parted slot's type as the
 * parted type (RAY_PARTED_BASE + SYM), not its base type, so the by-dict was
 * flattened eagerly and the group never streamed. */
static test_result_t test_select_parted_bydict_streams(void) {
    static const char* const gens[] = { "true", "false" };
    ray_t* res[2] = { NULL, NULL };
    for (int g = 0; g < 2; g++) {
        char q[2048];
        TEST_PATHF(q,
                 "(do (set P (table [ts sg v] (list (til 400) (as 'SYM (%% (til 400) 2)) (as 'F64 (til 400)))))"
                 " (.db.splayed.set \"%s/pb%d/1/t/\" P {compress: %s})"
                 " (.db.splayed.set \"%s/pb%d/2/t/\" P {compress: %s})"
                 " (set t (.db.parted.get \"%s/pb%d/\" 't))"
                 " (set B (at (.sys.mem) 'group-perpart-runs))"
                 " (set R (select {sv: (sum v) by: {tb: (xbar ts 200) s: sg} from: t asc: tb}))"
                 " (list (- (at (.sys.mem) 'group-perpart-runs) B) R))",
                 ray_test_tmp(CS_TMP), g, gens[g], ray_test_tmp(CS_TMP), g, gens[g], ray_test_tmp(CS_TMP), g);
        res[g] = ray_eval_str(q);
        TEST_ASSERT_FMT(res[g] && !RAY_IS_ERR(res[g]) && res[g]->type == RAY_LIST && res[g]->len == 2,
                        "compress %s: answered", gens[g]);
        ray_t* runs = ((ray_t**)ray_data(res[g]))[0];
        TEST_ASSERT_FMT(runs->i64 == 1, "compress %s: per-partition runs %lld, expected 1",
                        gens[g], (long long)runs->i64);
    }
    ray_t* r2 = ((ray_t**)ray_data(res[0]))[1];
    ray_t* r0 = ((ray_t**)ray_data(res[1]))[1];
    TEST_ASSERT_EQ_I(ray_table_nrows(r2), 4);
    TEST_ASSERT_TRUE(sp_same(r2, r0));
    ray_release(res[0]); ray_release(res[1]);
    PASS();
}

/* The empty-key and nullability helpers of the select planner, over a parted
 * generation-2 table, answer as over generation 0: a grouped select whose
 * where leaves no row (zero groups: the empty key column is built from the
 * filtered table), and a nullable sort key under a positional take.  The
 * parted arms of those helpers (an encoded parted slot's base type, a plain
 * parted wrapper's nulls from its segments) sit behind gates no select
 * reaches today: an unfiltered zero-group select needs an empty parted table,
 * which the parted group refuses first (nyi, both generations), and the
 * nullable-key take needs SORTED, which no parted slot carries. */
static test_result_t test_select_parted_empty_nullable(void) {
    static const char* const qs[] = {
        "(select {from: t by: sg where: (> v 1000.0)})",
        "(select {from: t by: n where: (> v 1000.0)})",
        "(select {from: t by: s where: (> v 1000.0)})",
        "(select {x: (count v) from: t by: n where: (> v 1000.0)})",
        "(select {from: t where: (> v 10.0) asc: n take: 3})",
        "(select {from: t where: (> v 10.0) desc: n take: 3})",
        "(select {from: t by: sg})",
        NULL,   /* (select {from: t}) stays parted: no serialized form to compare (#728) */
    };
    ray_t* tb[2] = { NULL, NULL };
    static const char* const gens[] = { "true", "false" };
    for (int g = 0; g < 2; g++) {
        char q[2048];
        TEST_PATHF(q,
                 "(do (set P (table [sg v n s] (list (as 'SYM (%% (til 400) 2)) (as 'F64 (til 400))"
                 " (concat [0N 0N] (til 398)) (at [\"a\" \"\" \"c\"] (%% (til 400) 3)))))"
                 " (.db.splayed.set \"%s/pe%d/1/t/\" P {compress: %s})"
                 " (.db.splayed.set \"%s/pe%d/2/t/\" P {compress: %s})"
                 " (.db.parted.get \"%s/pe%d/\" 't))",
                 ray_test_tmp(CS_TMP), g, gens[g], ray_test_tmp(CS_TMP), g, gens[g], ray_test_tmp(CS_TMP), g);
        tb[g] = ray_eval_str(q);
        TEST_ASSERT_FMT(tb[g] && !RAY_IS_ERR(tb[g]) && tb[g]->type == RAY_TABLE,
                        "compress %s: loaded", gens[g]);
    }
    TEST_ASSERT_TRUE(ray_table_get_col_enc(tb[0], ray_sym_intern("n", 1)) != NULL);
    for (int i = 0; qs[i]; i++) {
        sp_bind(tb[0]);
        ray_t* r2 = ray_eval_str(qs[i]);
        sp_bind(tb[1]);
        ray_t* r0 = ray_eval_str(qs[i]);
        bool same = sp_same(r2, r0);
        drop_out(r2); drop_out(r0);
        TEST_ASSERT_FMT(same, "%s: generation 0 and 2 agree", qs[i]);
    }
    sp_bind(NULL);
    ray_release(tb[0]); ray_release(tb[1]);
    PASS();
}

/* The parted group's cardinality estimate over an I64 key whose first
 * partition holds a null (INT64_MIN) beside positive values: the span is
 * taken in u64 and capped, never a signed overflow (UBSan), and the grouped
 * answer equals the flat one, in both generations. */
static test_result_t test_parted_group_null_i64_estimate(void) {
    static const char* const gens[] = { "true", "false" };
    for (int g = 0; g < 2; g++) {
        char q[2048];
        TEST_PATHF(q,
                 "(do (set P (table [n v] (list (concat [0N 0N] (%% (til 398) 3)) (as 'F64 (til 400)))))"
                 " (.db.splayed.set \"%s/pn%d/1/t/\" P {compress: %s})"
                 " (.db.splayed.set \"%s/pn%d/2/t/\" P {compress: %s})"
                 " (set t (.db.parted.get \"%s/pn%d/\" 't))"
                 " (set F (table [n v] (list (concat (at P 'n) (at P 'n)) (concat (at P 'v) (at P 'v)))))"
                 " (list (select {s: (sum v) c: (count v) from: t by: n asc: n})"
                 "       (select {s: (sum v) c: (count v) from: F by: n asc: n})))",
                 ray_test_tmp(CS_TMP), g, gens[g], ray_test_tmp(CS_TMP), g, gens[g], ray_test_tmp(CS_TMP), g);
        ray_t* r = ray_eval_str(q);
        bool ok = r && !RAY_IS_ERR(r) && r->type == RAY_LIST && r->len == 2 &&
                  ray_table_nrows(((ray_t**)ray_data(r))[0]) == 4 &&
                  sp_same(((ray_t**)ray_data(r))[0], ((ray_t**)ray_data(r))[1]);
        drop_out(r);
        TEST_ASSERT_FMT(ok, "compress %s: parted group equals flat", gens[g]);
    }
    PASS();
}

/* A cast of a literal used as a comparison's bound skips the chunks inside
 * the kept partitions the literal skips (#1745): the encoded columns' chunk
 * statistics see the atom the cast denotes, so the kept partition's
 * columns are decoded as far as for the literal, a chunk at most (the cast
 * decoded both columns whole before, 3.2 MB).  The same for each spelling
 * of the cast, an alias of `as` included, and the same rows. */
static test_result_t test_select_parted_cast_bound_skips_chunks(void) {
    char root[1024], q[2048];
    TEST_PATHF(root, "%s/cast_chunks", ray_test_tmp(CS_TMP));
    (void)ray_test_rm_rf(root);
    TEST_PATHF(q,
             "(do (set _cc_n 200000)"
             " (set _cc_mk (fn [d] (table [ts s v] (list (+ d (* 60000000000 (til _cc_n))) (at ['x 'y 'z] (%% (til _cc_n) 3)) (til _cc_n)))))"
             " (.db.splayed.set \"%s/2026.01.05/t/\" (_cc_mk 2026.01.05D00:00:00.000) \"%s/.sym\" {compress: true})"
             " (.db.splayed.set \"%s/2026.01.06/t/\" (_cc_mk 2026.01.06D00:00:00.000) \"%s/.sym\" {compress: true})"
             " (set _cc_p (.db.parted.get \"%s/\" 't)) (set _cc_as as) 0)", root, root, root, root, root);
    ray_t* mk = ray_eval_str(q);
    bool made = mk && !RAY_IS_ERR(mk);
    drop_out(mk);
    TEST_ASSERT_TRUE(made);
    /* 2026.01.06D10:00:00 and 11:00:00 are these ns from 2000.01.01 */
    static const char* bounds[] = {
        "(>= ts 2026.01.06D10:00:00.000) (< ts 2026.01.06D11:00:00.000)",
        "(>= ts (as 'TIMESTAMP 821008800000000000)) (< ts (as 'TIMESTAMP 821012400000000000))",
        "(>= ts (as (quote TIMESTAMP) 821008800000000000)) (< ts (as (quote TIMESTAMP) 821012400000000000))",
        "(>= ts (_cc_as 'TIMESTAMP 821008800000000000)) (> (_cc_as 'TIMESTAMP 821012400000000000) ts)",
    };
    ray_t* lit = NULL;
    uint64_t lit_vecs = 0, lit_bytes = 0;
    bool ok = true;
    for (size_t i = 0; i < sizeof bounds / sizeof *bounds && ok; i++) {
        snprintf(q, sizeof q, "(select {from:_cc_p where:(and (== s 'x) %s) c:(count v) m:(max v)})", bounds[i]);
        ray_enc_counters_t e0, e1;
        ray_enc_counters_get(&e0);
        ray_t* r = ray_eval_str(q);
        ray_enc_counters_get(&e1);
        uint64_t vecs = e1.materialized - e0.materialized, bytes = e1.decoded_bytes - e0.decoded_bytes;
        ok = r && !RAY_IS_ERR(r);
        if (i == 0) { lit = r; lit_vecs = vecs; lit_bytes = bytes; ok = ok && bytes < 1048576; }
        else { ok = ok && vecs == lit_vecs && bytes == lit_bytes && sp_same(r, lit); drop_out(r); }
        if (!ok) fprintf(stderr, "  bound %zu: %llu vectors, %llu bytes decoded; the literal %llu, %llu\n",
                         i, (unsigned long long)vecs, (unsigned long long)bytes,
                         (unsigned long long)lit_vecs, (unsigned long long)lit_bytes);
    }
    drop_out(lit);
    (void)ray_test_rm_rf(root);
    TEST_ASSERT_TRUE(ok);
    PASS();
}

const test_entry_t compress_entries[] = {
    { "compress/select_planning_no_materialize", test_select_planning_no_materialize, rt_setup, rt_teardown },
    { "compress/stream_matches_resident", test_stream_matches_resident, cs_setup, cs_teardown },
    { "compress/stream_str_matches_resident", test_stream_str_matches_resident, cs_setup, cs_teardown },
    { "compress/stream_sym_gen2",          test_stream_sym_gen2,          cs_setup, cs_teardown },
    { "compress/stream_gen2_transcode_failure", test_stream_gen2_transcode_failure, cs_setup, cs_teardown },
    { "compress/stream_stage_mem",          test_stream_stage_mem,          cs_setup, cs_teardown },
    { "compress/str_header_no_pointer",    test_str_header_no_pointer,    cs_setup, cs_teardown },
    { "compress/csv_splayed_symbol",       test_csv_splayed_symbol,       rt_setup, rt_teardown },
    { "compress/csv_splayed_option",      test_csv_splayed_option,      rt_setup, rt_teardown },
    { "compress/parquet_option",          test_parquet_option,          rt_setup, rt_teardown },
    { "compress/parquet_two_dicts",       test_parquet_two_dicts,       rt_setup, rt_teardown },
    { "compress/merge_mixed_widths",  test_merge_mixed_widths,  cs_setup, cs_teardown },
    { "compress/absent_byte_identity", test_absent_byte_identity, cs_setup, cs_teardown },
    { "compress/unreadable_destination", test_unreadable_destination, cs_setup, cs_teardown },
    { "compress/inherit_destination", test_inherit_destination, cs_setup, cs_teardown },
    { "compress/update_then_save",    test_update_then_save,    cs_setup, cs_teardown },
    { "compress/forced_generation0",  test_forced_generation0,  cs_setup, cs_teardown },
    { "compress/chunk_zone_recorded", test_chunk_zone_recorded, cs_setup, cs_teardown },
    { "compress/matrix_parted_indexed", test_matrix_parted_indexed, cs_setup, cs_teardown },
    { "compress/staged_and_sym",      test_staged_and_sym,      cs_setup, cs_teardown },
    { "compress/save_streams_parted_kinds", test_save_streams_parted_kinds, rt_setup, rt_teardown },
    { "compress/resolver_rules",      test_resolver_rules,      cs_setup, cs_teardown },
    { "compress/write_sym_domains",      test_write_sym_domains,      cs_setup, cs_teardown },
    { "compress/write_parted_refused",   test_write_parted_refused,   rt_setup, rt_teardown },
    { "compress/matrix_failure_inject",  test_matrix_failure_inject,  cs_setup, cs_teardown },
    { "compress/matrix_flat",            test_matrix_flat,            cs_setup, cs_teardown },
    { "compress/matrix_sym_remap",       test_matrix_sym_remap,       cs_setup, cs_teardown },
    { "compress/str_const_offsets",      test_str_const_distinct_offsets, cs_setup, cs_teardown },
    { "compress/dml_upsert_copy", test_dml_upsert_copy, rt_setup, rt_teardown },
    { "compress/dml_upsert_inplace", test_dml_upsert_inplace, rt_setup, rt_teardown },
    { "compress/dml_insert_copy", test_dml_insert_copy, rt_setup, rt_teardown },
    { "compress/dml_insert_inplace", test_dml_insert_inplace, rt_setup, rt_teardown },
    { "compress/dml_update_copy", test_dml_update_copy, rt_setup, rt_teardown },
    { "compress/dml_update_inplace", test_dml_update_inplace, rt_setup, rt_teardown },
    { "compress/dml_delete_copy", test_dml_delete_copy, rt_setup, rt_teardown },
    { "compress/dml_delete_inplace", test_dml_delete_inplace, rt_setup, rt_teardown },
    { "compress/value_ops_copy_encoded", test_value_ops_copy_encoded, rt_setup, rt_teardown },
    { "compress/dml_on_select_result", test_dml_on_select_result, rt_setup, rt_teardown },
    { "compress/update_passes_encoded",         test_update_passes_encoded,          rt_setup, rt_teardown },
    { "compress/serde_byte_identity",           test_serde_byte_identity,            rt_setup, rt_teardown },
    { "compress/getter_keeps_pending_message",  test_getter_keeps_pending_message,   cs_setup, cs_teardown },
    { "compress/objsize_counts_cache",          test_objsize_counts_cache,           rt_setup, rt_teardown },
    { "compress/has_nulls_parted",              test_has_nulls_parted,               cs_setup, cs_teardown },
    { "compress/parted_gen2_loads",           test_parted_gen2_loads,            rt_setup, rt_teardown },
    { "compress/meta_without_decode",           test_meta_without_decode,            cs_setup, cs_teardown },
    { "compress/user_values_are_plain",         test_user_values_are_plain,          rt_setup, rt_teardown },
    { "compress/legacy_getters",                test_legacy_getters,                 cs_setup, cs_teardown },
    { "compress/concurrent_one_materialization",test_concurrent_one_materialization, cs_setup, cs_teardown },
    { "compress/serde_encoded_table",           test_serde_encoded_table,            cs_setup, cs_teardown },
    { "compress/concurrent_col_index",          test_concurrent_col_index,           cs_setup, cs_teardown },
    { "compress/legacy_transient_no_leak",      test_legacy_transient_no_leak,       cs_setup, cs_teardown },
    { "compress/keyless_exact_column_try",     test_keyless_exact_column_try,      rt_setup, rt_teardown },
    { "compress/db_splayed_set_forms", test_db_splayed_set_forms, rt_setup, rt_teardown },
    { "compress/csv_parted_option",    test_csv_parted_option,    rt_setup, rt_teardown },
    { "compress/planning_never_materializes", test_planning_never_materializes, cs_setup, cs_teardown },
    { "compress/exec_start_snapshot",         test_exec_start_snapshot,         cs_setup, cs_teardown },
    { "compress/first_asc_parted_nulls_gen0", test_first_asc_parted_nulls_gen0, cs_setup, cs_teardown },
    { "compress/query_first_asc_parted_nulls_gen0", test_query_first_asc_parted_nulls_gen0, rt_setup, rt_teardown },
    { "compress/grouped_nonagg_binds_referenced", test_grouped_nonagg_binds_referenced, rt_setup, rt_teardown },
    { "compress/first_asc_parted_nulls_gen2", test_first_asc_parted_nulls_gen2, rt_setup, rt_teardown },
    { "compress/first_asc_parted_text_nulls", test_first_asc_parted_text_nulls, rt_setup, rt_teardown },
    { "compress/parted_text_nulls_mixed_gen", test_parted_text_nulls_mixed_gen, rt_setup, rt_teardown },
    { "compress/bind_stage",        test_bind_stage,       cs_setup, cs_teardown },
    { "compress/fused_pred_bound",  test_fused_pred_bound, rt_setup, rt_teardown },
    { "compress/fused_pred_enc_source", test_fused_pred_enc_source, rt_setup, rt_teardown },
    { "compress/fused_pred_bind_failure", test_fused_pred_bind_failure, rt_setup, rt_teardown },
    { "compress/bind_dedup_validates",    test_bind_dedup_validates,    rt_setup, rt_teardown },
    { "compress/bind_address_reuse",      test_bind_address_reuse,      rt_setup, rt_teardown },
    { "compress/unbind_releases_temporaries", test_unbind_releases_temporaries, rt_setup, rt_teardown },
    { "compress/compile_paths_bound",     test_compile_paths_bound,     rt_setup, rt_teardown },
    { "compress/try_plans_bound",         test_try_plans_bound,         rt_setup, rt_teardown },
    { "compress/expr_compile_bound",      test_expr_compile_bound,      rt_setup, rt_teardown },
    { "compress/group_desc_bound",        test_group_desc_bound,        rt_setup, rt_teardown },
    { "compress/topk_bound",              test_topk_bound,              rt_setup, rt_teardown },
    { "compress/slice_group_bound",       test_slice_group_bound,       rt_setup, rt_teardown },
    { "compress/parted_pruning_fetch",    test_parted_pruning_fetch,    rt_setup, rt_teardown },
    { "compress/parted_pruning_gen0",     test_parted_pruning_gen0,     rt_setup, rt_teardown },
    { "compress/parted_pruning_empty",    test_parted_pruning_empty,    rt_setup, rt_teardown },
    { "compress/parted_pruning_multi",    test_parted_pruning_multi,    rt_setup, rt_teardown },
    { "compress/parted_pruning_mixed",    test_parted_pruning_mixed,    rt_setup, rt_teardown },
    { "compress/exec_sites_pass_encoded",  test_exec_sites_pass_encoded,  rt_setup, rt_teardown },
    { "compress/exec_sites_gen2_equal",    test_exec_sites_gen2_equal,    rt_setup, rt_teardown },
    { "compress/filter_absent_symbol",     test_filter_absent_symbol,     rt_setup, rt_teardown },
    { "compress/group_sites_routes_same",   test_group_sites_routes_same,   rt_setup, rt_teardown },
    { "compress/group_sites_slice_route",   test_group_sites_slice_route,   rt_setup, rt_teardown },
    { "compress/group_sites_parted",        test_group_sites_parted,        rt_setup, rt_teardown },
    { "compress/join_sites_gen2_equal",      test_join_sites_gen2_equal,      rt_setup, rt_teardown },
    { "compress/tblop_sites_gen2_equal",     test_tblop_sites_gen2_equal,     rt_setup, rt_teardown },
    { "compress/tblop_sites_lazy",           test_tblop_sites_lazy,           rt_setup, rt_teardown },
    { "compress/left_join_lookup_encoded",   test_left_join_lookup_encoded,   rt_setup, rt_teardown },
    { "compress/datalog_sites_gen2_equal",   test_datalog_sites_gen2_equal,   rt_setup, rt_teardown },
    { "compress/join_sites_parted",          test_join_sites_parted,          rt_setup, rt_teardown },
    { "compress/dml_parted_gen2",            test_dml_parted_gen2,            rt_setup, rt_teardown },
    { "compress/parted_insert_container",    test_parted_insert_container,    rt_setup, rt_teardown },
    { "compress/payload_extent_corrupt",     test_payload_extent_corrupt,     rt_setup, rt_teardown },
    { "compress/datalog_query_gen2_equal",   test_datalog_query_gen2_equal,   rt_setup, rt_teardown },
    { "compress/scalar_agg_planning_zoned", test_scalar_agg_planning_zoned, rt_setup, rt_teardown },
    { "compress/dag_presence_without_decode", test_dag_presence_without_decode, rt_setup, rt_teardown },
    { "compress/query_helpers_gen2_equal",   test_query_helpers_gen2_equal,   rt_setup, rt_teardown },
    { "compress/select_slice_probe_route", test_select_slice_probe_route, rt_setup, rt_teardown },
    { "compress/select_bydict_binds_referenced", test_select_bydict_binds_referenced, rt_setup, rt_teardown },
    { "compress/select_decodes_referenced_only", test_select_decodes_referenced_only, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_fetch",   test_select_parted_prunes_fetch,   rt_setup, rt_teardown },
    { "compress/select_parted_prunes_same",    test_select_parted_prunes_same,    rt_setup, rt_teardown },
    { "compress/select_parted_prunes_local_shapes", test_select_parted_prunes_local_shapes, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_if_f64_sym", test_select_parted_prunes_if_f64_sym, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_ordinary_uncapped", test_select_parted_prunes_ordinary_uncapped, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_head_bindings", test_select_parted_prunes_head_bindings, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_grouped_if", test_select_parted_prunes_grouped_if, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_grouped_if_ts_key", test_select_parted_prunes_grouped_if_ts_key, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_grouped_if_mixed", test_select_parted_prunes_grouped_if_mixed, rt_setup, rt_teardown },
    { "compress/select_parted_in_by_where_prunes", test_select_parted_in_by_where_prunes, rt_setup, rt_teardown },
    { "compress/select_parted_in_by_prunes", test_select_parted_in_by_prunes, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_group_limits", test_select_parted_prunes_group_limits, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_if_symbols", test_select_parted_prunes_if_symbols, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_if_limits", test_select_parted_prunes_if_limits, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_grouped_if_captures", test_select_parted_prunes_grouped_if_captures, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_mixed",   test_select_parted_prunes_mixed,   rt_setup, rt_teardown },
    { "compress/select_parted_prunes_table_heads", test_select_parted_prunes_table_heads, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_dictionary_key_widths", test_select_parted_prunes_dictionary_key_widths, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_take_head_effects", test_select_parted_prunes_take_head_effects, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_shadow",  test_select_parted_prunes_shadow,  rt_setup, rt_teardown },
    { "compress/select_parted_prunes_none",    test_select_parted_prunes_none,    rt_setup, rt_teardown },
    { "compress/select_parted_prunes_cast_bound", test_select_parted_prunes_cast_bound, rt_setup, rt_teardown },
    { "compress/select_parted_prunes_by_key_uneven", test_select_parted_prunes_by_key_uneven, rt_setup, rt_teardown },
    { "compress/select_gen2_equal",          test_select_gen2_equal,          rt_setup, rt_teardown },
    { "compress/select_parted_bydict_streams", test_select_parted_bydict_streams, rt_setup, rt_teardown },
    { "compress/select_parted_empty_nullable", test_select_parted_empty_nullable, rt_setup, rt_teardown },
    { "compress/parted_group_null_i64_estimate", test_parted_group_null_i64_estimate, rt_setup, rt_teardown },
    { "compress/select_parted_cast_bound_skips_chunks", test_select_parted_cast_bound_skips_chunks, rt_setup, rt_teardown },
    { NULL, NULL, NULL, NULL },
};
