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

/*
 * Tests for Rayfall embedding / vector-similarity / HNSW builtins.
 * Names: .emb.cos-dist, .emb.l2-dist, .emb.inner-prod, plus norm, knn,
 * .emb.hnsw.build, ann, .emb.hnsw.set, .emb.hnsw.get, .emb.hnsw.info, .emb.hnsw.free.
 */

#define _GNU_SOURCE   /* symlink() under -std=c17 */
#include "test.h"
#include <rayforce.h>
#include <rayforce.h>
#include "mem/heap.h"
#include "table/sym.h"
#include "lang/eval.h"
#include "lang/internal.h"
#include "ops/internal.h"
#include "lang/format.h"
#include "core/platform.h"
#include "core/pool.h"
#include "store/hnsw.h"
#include "store/fileio.h"
#include <math.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#ifndef RAY_OS_WINDOWS
#include <fcntl.h>
#include <unistd.h>
#endif

extern ray_runtime_t* __RUNTIME;
extern const char* ray_error_msg(void);

/* Small epsilon for F64 comparisons. */
#define EPS 1e-6

static void emb_setup(void) {
    ray_runtime_create(0, NULL);
}

static void emb_teardown(void) {
    ray_runtime_destroy(__RUNTIME);
}

/* Evaluate a Rayfall expression and return its F64 atom value.  Scalar
 * return means we can't use the early-return FAIL macros; on failure we
 * call ray_test_fatal(), which longjmp's out of the current test.  The
 * runner catches the jump and reports a normal FAIL, so subsequent
 * tests still run — only the offending test is marked failed. */
static double eval_f64(const char* expr) {
    ray_t* r = ray_eval_str(expr);
    if (!r || RAY_IS_ERR(r) || r->type != -RAY_F64) {
        /* Capture formatted error into a local buffer, reclaim the ray_t
         * error object (ray_release is a no-op on errors), then longjmp
         * via ray_test_fatal — must free before the noreturn call. */
        ray_t*      fs = r ? ray_fmt(r, 0) : NULL;
        char em[256]; size_t fl = fs ? ray_str_len(fs) : 5;
        if (fl > sizeof em - 1) fl = sizeof em - 1;
        if (fs) { memcpy(em, ray_str_ptr(fs), fl); ray_release(fs); }
        else    { memcpy(em, "<nil>", 5); fl = 5; }
        em[fl] = '\0';
        if (r && RAY_IS_ERR(r)) ray_error_free(r);
        ray_test_fatal("eval_f64 failed: %s  -> %s", expr, em);
    }
    double v = r->f64;
    ray_release(r);
    return v;
}

static int64_t eval_i64(const char* expr) {
    ray_t* r = ray_eval_str(expr);
    if (!r || RAY_IS_ERR(r)
        || (r->type != -RAY_I64 && r->type != -RAY_I32 && r->type != -RAY_I16)) {
        ray_t*      fs = r ? ray_fmt(r, 0) : NULL;
        char em[256]; size_t fl = fs ? ray_str_len(fs) : 5;
        if (fl > sizeof em - 1) fl = sizeof em - 1;
        if (fs) { memcpy(em, ray_str_ptr(fs), fl); ray_release(fs); }
        else    { memcpy(em, "<nil>", 5); fl = 5; }
        em[fl] = '\0';
        if (r && RAY_IS_ERR(r)) ray_error_free(r);
        ray_test_fatal("eval_i64 failed: %s  -> %s", expr, em);
    }
    int64_t v;
    switch (r->type) {
        case -RAY_I64: v = r->i64; break;
        case -RAY_I32: v = r->i32; break;
        default:       v = r->i16; break;
    }
    ray_release(r);
    return v;
}

/* ============ Direct metric builtins — scalar results ============ */

static test_result_t test_cos_dist_scalar(void) {
    /* Orthogonal vectors: cos(90°) = 0 → distance 1. */
    TEST_ASSERT_EQ_F(eval_f64("(.emb.cos-dist [1.0 0.0] [0.0 1.0])"), 1.0, 1e-6);
    /* Parallel identical: cos(0°) = 1 → distance 0. */
    TEST_ASSERT_EQ_F(eval_f64("(.emb.cos-dist [1.0 1.0] [1.0 1.0])"), 0.0, 1e-6);
    /* Opposite: cos(180°) = -1 → distance 2. */
    TEST_ASSERT_EQ_F(eval_f64("(.emb.cos-dist [1.0 0.0] [-1.0 0.0])"), 2.0, 1e-6);
    /* 45°: cos = √2/2 → distance 1 - √2/2 ≈ 0.2929. */
    double v = eval_f64("(.emb.cos-dist [1.0 0.0] [1.0 1.0])");
    TEST_ASSERT_EQ_F(v, 1.0 - 1.0/sqrt(2.0), 1e-6);
    PASS();
}

static test_result_t test_l2_dist_scalar(void) {
    TEST_ASSERT_EQ_F(eval_f64("(.emb.l2-dist [0.0 0.0] [3.0 4.0])"), 5.0, 1e-6);
    TEST_ASSERT_EQ_F(eval_f64("(.emb.l2-dist [1.0 1.0] [1.0 1.0])"), 0.0, 1e-6);
    TEST_ASSERT_EQ_F(eval_f64("(.emb.l2-dist [0.0 0.0 0.0] [1.0 2.0 2.0])"), 3.0, 1e-6);
    PASS();
}

static test_result_t test_inner_prod_scalar(void) {
    TEST_ASSERT_EQ_F(eval_f64("(.emb.inner-prod [1.0 2.0 3.0] [4.0 5.0 6.0])"), 32.0, 1e-6);
    TEST_ASSERT_EQ_F(eval_f64("(.emb.inner-prod [1.0 0.0] [0.0 1.0])"), 0.0, 1e-6);
    TEST_ASSERT_EQ_F(eval_f64("(.emb.inner-prod [2.0 3.0] [-1.0 -1.0])"), -5.0, 1e-6);
    PASS();
}

static test_result_t test_norm_scalar(void) {
    TEST_ASSERT_EQ_F(eval_f64("(norm [3.0 4.0])"), 5.0, 1e-6);
    TEST_ASSERT_EQ_F(eval_f64("(norm [0.0 0.0])"), 0.0, 1e-6);
    TEST_ASSERT_EQ_F(eval_f64("(norm [1.0 2.0 2.0])"), 3.0, 1e-6);
    PASS();
}

/* ============ Errors on malformed inputs ============ */

static test_result_t test_metric_length_mismatch(void) {
    ray_t* r = ray_eval_str("(.emb.cos-dist [1.0 2.0 3.0] [1.0 2.0])");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

static test_result_t test_metric_type_error(void) {
    /* String isn't a numeric vec. */
    ray_t* r = ray_eval_str("(.emb.l2-dist \"hello\" [1.0 2.0])");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* ============ LIST-column metrics — vector results ============ */

static test_result_t test_cos_dist_list(void) {
    /* Query [1,0,0] against rows [1,0,0], [0,1,0], [1,1,0]: distances 0, 1, 1-1/√2. */
    double d0 = eval_f64("(at (.emb.cos-dist (list [1.0 0.0 0.0] [0.0 1.0 0.0] [1.0 1.0 0.0]) [1.0 0.0 0.0]) 0)");
    double d1 = eval_f64("(at (.emb.cos-dist (list [1.0 0.0 0.0] [0.0 1.0 0.0] [1.0 1.0 0.0]) [1.0 0.0 0.0]) 1)");
    double d2 = eval_f64("(at (.emb.cos-dist (list [1.0 0.0 0.0] [0.0 1.0 0.0] [1.0 1.0 0.0]) [1.0 0.0 0.0]) 2)");
    TEST_ASSERT_EQ_F(d0, 0.0, 1e-6);
    TEST_ASSERT_EQ_F(d1, 1.0, 1e-6);
    TEST_ASSERT_EQ_F(d2, 1.0 - 1.0/sqrt(2.0), 1e-6);
    PASS();
}

static test_result_t test_l2_dist_list(void) {
    double d0 = eval_f64("(at (.emb.l2-dist (list [0.0 0.0] [3.0 4.0] [6.0 8.0]) [0.0 0.0]) 0)");
    double d1 = eval_f64("(at (.emb.l2-dist (list [0.0 0.0] [3.0 4.0] [6.0 8.0]) [0.0 0.0]) 1)");
    double d2 = eval_f64("(at (.emb.l2-dist (list [0.0 0.0] [3.0 4.0] [6.0 8.0]) [0.0 0.0]) 2)");
    TEST_ASSERT_EQ_F(d0, 0.0, 1e-6);
    TEST_ASSERT_EQ_F(d1, 5.0, 1e-6);
    TEST_ASSERT_EQ_F(d2, 10.0, 1e-6);
    PASS();
}

static test_result_t test_inner_prod_list(void) {
    double d0 = eval_f64("(at (.emb.inner-prod (list [1.0 0.0] [0.0 1.0] [1.0 1.0]) [1.0 2.0]) 0)");
    double d1 = eval_f64("(at (.emb.inner-prod (list [1.0 0.0] [0.0 1.0] [1.0 1.0]) [1.0 2.0]) 1)");
    double d2 = eval_f64("(at (.emb.inner-prod (list [1.0 0.0] [0.0 1.0] [1.0 1.0]) [1.0 2.0]) 2)");
    TEST_ASSERT_EQ_F(d0, 1.0, 1e-6);
    TEST_ASSERT_EQ_F(d1, 2.0, 1e-6);
    TEST_ASSERT_EQ_F(d2, 3.0, 1e-6);
    PASS();
}

static test_result_t test_norm_list(void) {
    double d0 = eval_f64("(at (norm (list [3.0 4.0] [5.0 12.0] [8.0 15.0])) 0)");
    double d1 = eval_f64("(at (norm (list [3.0 4.0] [5.0 12.0] [8.0 15.0])) 1)");
    double d2 = eval_f64("(at (norm (list [3.0 4.0] [5.0 12.0] [8.0 15.0])) 2)");
    TEST_ASSERT_EQ_F(d0, 5.0, 1e-6);
    TEST_ASSERT_EQ_F(d1, 13.0, 1e-6);
    TEST_ASSERT_EQ_F(d2, 17.0, 1e-6);
    PASS();
}

/* ============ Brute-force knn — correctness per metric ============ */

/* Helper: common 5-row test column built in-script. */
#define FIVE_VECS "(list [1.0 0.0 0.0] [0.0 1.0 0.0] [0.0 0.0 1.0] [1.0 1.0 0.0] [1.0 0.0 1.0])"

/* A prepared node borrows both widths. The original float constructor
 * must still search for the rounded value, even over double rows. */
static test_result_t test_knn_query_lifetime(void) {
    ray_t* tbl = ray_eval_str("(table [id vec] (list [0 1] (list [1.0 0.0] [1.00000001 0.0])))");
    ray_t* v = ray_eval_str("[1.00000001 0.0]");
    TEST_ASSERT(tbl && !RAY_IS_ERR(tbl) && v && !RAY_IS_ERR(v), "knn fixture");
    int64_t sym = ray_sym_intern("vec", 3);
    emb_query_t q;
    TEST_ASSERT_TRUE(emb_query_init(&q, v, 2));
    ray_release(v);
    TEST_ASSERT_EQ_PTR(q.f, (float*)(void*)(q.d + 2));
    for (int prepared = 0; prepared <= 1; prepared++) {
        ray_graph_t* g = ray_graph_new(tbl);
        TEST_ASSERT_NOT_NULL(g);
        ray_op_t* src = ray_const_table(g, tbl);
        ray_op_t* op = prepared ? ray_knn_rerank_prepared(g, src, sym, &q, 1, RAY_HNSW_L2)
                                : ray_knn_rerank(g, src, sym, q.f, 2, 1, RAY_HNSW_L2);
        TEST_ASSERT_NOT_NULL(op);
        ray_t* r = ray_execute(g, op);
        ray_graph_free(g);
        TEST_ASSERT(r && !RAY_IS_ERR(r), "knn rerank");
        ray_t* ids = ray_table_get_col(r, ray_sym_intern("id", 2));
        TEST_ASSERT(ids && ids->len == 1, "one winner");
        TEST_ASSERT_EQ_I(((int64_t*)ray_data(ids))[0], prepared);
        ray_release(r);
    }
    /* The caller can still scan with the query after graph teardown. */
    int64_t id;
    double d;
    int64_t got = ray_emb_knn_scan_prepared(ray_table_get_col(tbl, sym), NULL, 0, NULL, 2, &q,
                                            RAY_HNSW_L2, 1, &id, &d, NULL);
    TEST_ASSERT_EQ_I(got, 1);
    TEST_ASSERT_EQ_I(id, 1);
    TEST_ASSERT_TRUE(d == 0.0);
    emb_query_drop(&q);
    ray_release(tbl);
    PASS();
}

static test_result_t test_knn_cosine(void) {
    /* Top-3 nearest to [1,0,0] by cosine distance: row 0 (dist 0), then rows 3 and 4 (both 1-1/√2). */
    TEST_ASSERT_EQ_I(eval_i64("(at (at (.emb.knn " FIVE_VECS " [1.0 0.0 0.0] 3 'cosine) '_rowid) 0)"), 0);
    double d0 = eval_f64("(at (at (.emb.knn " FIVE_VECS " [1.0 0.0 0.0] 3 'cosine) '_dist) 0)");
    TEST_ASSERT_EQ_F(d0, 0.0, 1e-6);
    double d1 = eval_f64("(at (at (.emb.knn " FIVE_VECS " [1.0 0.0 0.0] 3 'cosine) '_dist) 1)");
    TEST_ASSERT_EQ_F(d1, 1.0 - 1.0/sqrt(2.0), 1e-6);
    double d2 = eval_f64("(at (at (.emb.knn " FIVE_VECS " [1.0 0.0 0.0] 3 'cosine) '_dist) 2)");
    TEST_ASSERT_EQ_F(d2, 1.0 - 1.0/sqrt(2.0), 1e-6);
    PASS();
}

static test_result_t test_knn_l2(void) {
    TEST_ASSERT_EQ_I(eval_i64("(at (at (.emb.knn " FIVE_VECS " [1.0 0.0 0.0] 3 'l2) '_rowid) 0)"), 0);
    double d0 = eval_f64("(at (at (.emb.knn " FIVE_VECS " [1.0 0.0 0.0] 3 'l2) '_dist) 0)");
    double d1 = eval_f64("(at (at (.emb.knn " FIVE_VECS " [1.0 0.0 0.0] 3 'l2) '_dist) 1)");
    double d2 = eval_f64("(at (at (.emb.knn " FIVE_VECS " [1.0 0.0 0.0] 3 'l2) '_dist) 2)");
    TEST_ASSERT_EQ_F(d0, 0.0, 1e-6);
    TEST_ASSERT_EQ_F(d1, 1.0, 1e-6);
    TEST_ASSERT_EQ_F(d2, 1.0, 1e-6);
    PASS();
}

static test_result_t test_knn_ip(void) {
    /* Inner-product metric sorts by -dot; all vecs that match with dot=1 tie at -1. */
    double d0 = eval_f64("(at (at (.emb.knn " FIVE_VECS " [1.0 0.0 0.0] 3 'ip) '_dist) 0)");
    double d1 = eval_f64("(at (at (.emb.knn " FIVE_VECS " [1.0 0.0 0.0] 3 'ip) '_dist) 1)");
    double d2 = eval_f64("(at (at (.emb.knn " FIVE_VECS " [1.0 0.0 0.0] 3 'ip) '_dist) 2)");
    TEST_ASSERT_EQ_F(d0, -1.0, 1e-6);
    TEST_ASSERT_EQ_F(d1, -1.0, 1e-6);
    TEST_ASSERT_EQ_F(d2, -1.0, 1e-6);
    PASS();
}

/* ============ HNSW lifecycle ============ */

static test_result_t test_hnsw_info_and_metric(void) {
    /* Build with 'l2 and verify .emb.hnsw.info reports dim, metric, n-nodes. */
    ray_eval_str("(set __idx (.emb.hnsw.build " FIVE_VECS " 'l2 4 50))");
    TEST_ASSERT_EQ_I(eval_i64("(at (.emb.hnsw.info __idx) 'dim)"), 3);
    TEST_ASSERT_EQ_I(eval_i64("(at (.emb.hnsw.info __idx) 'nrows)"), 5);
    TEST_ASSERT_EQ_I(eval_i64("(at (.emb.hnsw.info __idx) 'M)"), 4);
    TEST_ASSERT_EQ_I(eval_i64("(at (.emb.hnsw.info __idx) 'efc)"), 50);
    /* metric is a SYM atom; verify via equality with 'l2. */
    ray_t* r = ray_eval_str("(== (at (.emb.hnsw.info __idx) 'metric) 'l2)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_BOOL);
    TEST_ASSERT_EQ_U(r->b8, 1);
    ray_release(r);
    ray_eval_str("(.emb.hnsw.free __idx)");
    PASS();
}

/* M=1 is accepted. ln(1) is 0, so the level factor 1/ln(M) used to be
 * infinite and its conversion to int undefined (UBSan float-cast-overflow).
 * M=1 builds a flat graph: one layer, every node at level 0. */
static test_result_t test_hnsw_build_m1(void) {
    ray_eval_str("(set __idx (.emb.hnsw.build " FIVE_VECS " 'l2 1))");
    TEST_ASSERT_EQ_I(eval_i64("(at (.emb.hnsw.info __idx) 'M)"), 1);
    TEST_ASSERT_EQ_I(eval_i64("(at (.emb.hnsw.info __idx) 'nlayers)"), 1);
    TEST_ASSERT_EQ_I(eval_i64("(at (.emb.hnsw.info __idx) 'nrows)"), 5);
    ray_eval_str("(.emb.hnsw.free __idx)");

    /* Layer 0 holds 2*M = 2 neighbors per node, so three rows form a
     * complete graph and every query finds its exact nearest row. */
    ray_eval_str("(set __idx (.emb.hnsw.build (list [1.0 0.0 0.0] [0.0 1.0 0.0] [0.0 0.0 1.0]) 'l2 1))");
    TEST_ASSERT_EQ_I(eval_i64("(at (.emb.hnsw.info __idx) 'nlayers)"), 1);
    TEST_ASSERT_EQ_I(eval_i64("(at (at (.emb.ann __idx [0.9 0.1 0.0] 1) '_rowid) 0)"), 0);
    TEST_ASSERT_EQ_I(eval_i64("(at (at (.emb.ann __idx [0.1 0.9 0.0] 1) '_rowid) 0)"), 1);
    TEST_ASSERT_EQ_I(eval_i64("(at (at (.emb.ann __idx [0.0 0.1 0.9] 1) '_rowid) 0)"), 2);
    TEST_ASSERT_EQ_F(eval_f64("(at (at (.emb.ann __idx [0.0 0.0 1.0] 1) '_dist) 0)"), 0.0, 1e-6);
    ray_eval_str("(.emb.hnsw.free __idx)");
    PASS();
}

static test_result_t test_ann_topk(void) {
    ray_eval_str("(set __idx (.emb.hnsw.build " FIVE_VECS " 'cosine 8 100))");
    /* Row 0 must be the closest (identity). */
    TEST_ASSERT_EQ_I(eval_i64("(at (at (.emb.ann __idx [1.0 0.0 0.0] 1) '_rowid) 0)"), 0);
    TEST_ASSERT_EQ_F(eval_f64("(at (at (.emb.ann __idx [1.0 0.0 0.0] 1) '_dist) 0)"), 0.0, 1e-6);
    ray_eval_str("(.emb.hnsw.free __idx)");
    PASS();
}

/* Build two indexes with the same data, one per metric (l2, cosine), verify
 * that the row-0-self query gives distance 0 in both. */
static test_result_t test_ann_each_metric(void) {
    ray_eval_str("(set __idx_l2 (.emb.hnsw.build " FIVE_VECS " 'l2 8 100))");
    ray_eval_str("(set __idx_co (.emb.hnsw.build " FIVE_VECS " 'cosine 8 100))");
    TEST_ASSERT_EQ_F(eval_f64("(at (at (.emb.ann __idx_l2 [1.0 0.0 0.0] 1) '_dist) 0)"), 0.0, 1e-6);
    TEST_ASSERT_EQ_F(eval_f64("(at (at (.emb.ann __idx_co [1.0 0.0 0.0] 1) '_dist) 0)"), 0.0, 1e-6);
    ray_eval_str("(.emb.hnsw.free __idx_l2)");
    ray_eval_str("(.emb.hnsw.free __idx_co)");
    PASS();
}

/* Fresh threads start with the same HNSW level seed. Locate the entry on
 * finite data, then rebuild with that same row missing from the start. */
typedef struct {
    float rows[5000];
    ray_hnsw_t* idx;
} ann_missing_fixture_t;

static void build_missing_fixture(void* arg) {
    ann_missing_fixture_t* f = arg;
    f->idx = ray_hnsw_build(f->rows, 5000, 1, RAY_HNSW_L2, 8, 40);
}

static test_result_t test_ann_missing_entry(void) {
    ann_missing_fixture_t f;
    for (int i = 0; i < 5000; i++) f.rows[i] = (float)((i * 7919) % 5000);
    int64_t entry = -1;
    for (int pass = 0; pass < 2; pass++) {
        ray_thread_t thread;
        TEST_ASSERT_EQ_I(ray_thread_create(&thread, build_missing_fixture, &f), RAY_OK);
        TEST_ASSERT_EQ_I(ray_thread_join(thread), RAY_OK);
        TEST_ASSERT_NOT_NULL(f.idx);
        if (pass == 0) {
            entry = f.idx->entry_point;
            ((float*)f.idx->vectors)[entry] = f.rows[entry] = NULL_F32;
        }
        TEST_ASSERT_EQ_I(f.idx->entry_point, entry);

        float query = 0.0f;
        int64_t ids[200];
        double ds[200];
        int64_t count = ray_hnsw_search(f.idx, &query, 1, 10, 50, ids, ds);
        TEST_ASSERT_EQ_I(count, 10);
        /* Exact scan in increasing distance order: each integer occurs once
         * except the one replaced by null. */
        int rank = 0;
        for (int d = 0; rank < 10 && d <= 10; d++) {
            for (int i = 0; i < 5000; i++) {
                if (f.rows[i] != d) continue;
                TEST_ASSERT_EQ_I(ids[rank], i);
                TEST_ASSERT_TRUE(ds[rank] == d);
                rank++;
                break;
            }
        }
        TEST_ASSERT_EQ_I(rank, 10);

        query = NULL_F32;
        count = ray_hnsw_search(f.idx, &query, 1, 200, 200, ids, ds);
        ray_hnsw_free(f.idx);
        TEST_ASSERT_EQ_I(count, 200);
        for (int i = 0; i < count; i++) {
            TEST_ASSERT_EQ_I(ids[i], i);
            TEST_ASSERT_TRUE(isnan(ds[i]));
        }
    }
    PASS();
}

/* Recall check — build a random 200×16 index, measure recall@5 vs exact knn. */
static test_result_t test_ann_recall(void) {
    /* Use C random with fixed seed for reproducibility. */
    srand(42);
    const int N = 200, D = 16, K = 5, QUERIES = 10;

    /* Build an RAY_LIST of RAY_F32 vectors. */
    ray_t* list = ray_list_new(N);
    TEST_ASSERT_NOT_NULL(list);
    for (int i = 0; i < N; i++) {
        ray_t* v = ray_vec_new(RAY_F32, D);
        v->len = D;
        float* d = (float*)ray_data(v);
        for (int j = 0; j < D; j++) d[j] = (float)rand() / (float)RAND_MAX - 0.5f;
        list = ray_list_append(list, v);
        ray_release(v);
    }
    TEST_ASSERT_EQ_I(list->len, N);

    /* Bind list as a global variable so eval_str can reach it. */
    int64_t sym = ray_sym_intern("__recall_list", 13);
    TEST_ASSERT_EQ_I(ray_env_set(sym, list), RAY_OK);
    ray_release(list);

    ray_eval_str("(set __recall_idx (.emb.hnsw.build __recall_list 'l2 16 100))");

    int hits = 0, total = 0;
    for (int q = 0; q < QUERIES; q++) {
        /* Pick row q as the query (so exact match is guaranteed at position 0). */
        char expr[256];
        snprintf(expr, sizeof(expr),
                 "(at (at (.emb.ann __recall_idx (at __recall_list %d) %d) '_rowid) 0)", q, K);
        int64_t top_ann = eval_i64(expr);

        snprintf(expr, sizeof(expr),
                 "(at (at (.emb.knn __recall_list (at __recall_list %d) %d 'l2) '_rowid) 0)", q, K);
        int64_t top_exact = eval_i64(expr);

        if (top_ann == top_exact) hits++;
        total++;
    }
    ray_eval_str("(.emb.hnsw.free __recall_idx)");
    /* Self-query: every top-1 must be the row itself. */
    TEST_ASSERT_EQ_I(hits, total);
    PASS();
}

/* Review §2.9 #4/#5 — HNSW back-link saturation must keep the M closest
 * neighbors instead of silently dropping every back-link once a list is full.
 *
 * With a small M (=4) and many clustered vectors, back-link lists saturate
 * frequently during build.  Before the fix, prune was a dead no-op (M_keep ==
 * M_max), so a full list dropped the new back-link → degraded connectivity.
 * After the fix the saturated list keeps the M closest, so self-queries must
 * still resolve to the node itself (recall@1 == 1.0). */
static test_result_t test_ann_recall_saturated(void) {
    srand(1234);
    const int N = 150, D = 8, K = 5, QUERIES = 40;

    ray_t* list = ray_list_new(N);
    TEST_ASSERT_NOT_NULL(list);
    for (int i = 0; i < N; i++) {
        ray_t* v = ray_vec_new(RAY_F32, D);
        v->len = D;
        float* d = (float*)ray_data(v);
        /* Spread vectors so duplicates are unlikely (each row is a distinct
         * nearest neighbor of itself), but dense enough that the small-M
         * neighbor lists saturate and exercise the back-link replacement. */
        for (int j = 0; j < D; j++)
            d[j] = (float)rand() / (float)RAND_MAX - 0.5f;
        list = ray_list_append(list, v);
        ray_release(v);
    }
    int64_t sym = ray_sym_intern("__sat_list", 10);
    TEST_ASSERT_EQ_I(ray_env_set(sym, list), RAY_OK);
    ray_release(list);

    /* Small M (=4) forces back-link saturation during build.  With the
     * "keep M closest" replacement in place the graph stays well connected,
     * so self-queries resolve to the node itself with high recall.  Before
     * the fix, saturated lists silently dropped every back-link, fragmenting
     * the graph and degrading recall@1. */
    ray_eval_str("(set __sat_idx (.emb.hnsw.build __sat_list 'l2 4 80))");

    int hits = 0, total = 0;
    for (int q = 0; q < QUERIES; q++) {
        char expr[256];
        snprintf(expr, sizeof(expr),
                 "(at (at (.emb.ann __sat_idx (at __sat_list %d) %d) '_rowid) 0)", q, K);
        int64_t top_ann = eval_i64(expr);
        if (top_ann == q) hits++;
        total++;
    }
    ray_eval_str("(.emb.hnsw.free __sat_idx)");
    /* Self-query recall@1: the fix keeps this high even at M=4.  Assert a
     * conservative floor (90%) that the fixed connectivity comfortably meets
     * but the silent-drop regression would fall below. */
    TEST_ASSERT_TRUE(hits * 100 >= total * 90);
    PASS();
}

/* ============ Persistence round-trip ============ */

static test_result_t test_hnsw_save_load(void) {
    const char* dir = ray_test_tmp("/tmp/ray_hnsw_test_idx");
    /* Build and save in 'ip metric. */
    ray_eval_str("(set __idx (.emb.hnsw.build " FIVE_VECS " 'ip 4 50))");
    char expr[1024];
    TEST_PATHF(expr, "(.emb.hnsw.set \"%s\" __idx)", dir);
    ray_t* saved = ray_eval_str(expr);
    TEST_ASSERT_FALSE(RAY_IS_ERR(saved));
    ray_eval_str("(.emb.hnsw.free __idx)");

    /* Load from disk, confirm metric still 'ip, then query. */
    TEST_PATHF(expr, "(set __idx2 (.emb.hnsw.get \"%s\"))", dir);
    ray_t* loaded = ray_eval_str(expr);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));

    ray_t* metric_eq = ray_eval_str("(== (at (.emb.hnsw.info __idx2) 'metric) 'ip)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(metric_eq));
    TEST_ASSERT_EQ_I(metric_eq->type, -RAY_BOOL);
    TEST_ASSERT_EQ_U(metric_eq->b8, 1);
    ray_release(metric_eq);

    /* ann on a known vector must return an inner-product-optimal row.
     * Under 'ip, query [1,0,0] ties IP=1 across rows 0=[1,0,0], 3=[1,1,0]
     * and 4=[1,0,1], so the approximate top-1 is any of {0,3,4} depending on
     * graph connectivity — assert membership, not a specific (unstable) row.
     * (Re-baselined from a hard-coded 0, which pinned a build-order tie that
     * the HNSW saturation/back-link fix legitimately perturbs.) */
    int64_t ip_top = eval_i64("(at (at (.emb.ann __idx2 [1.0 0.0 0.0] 1) '_rowid) 0)");
    TEST_ASSERT_TRUE(ip_top == 0 || ip_top == 3 || ip_top == 4);
    ray_eval_str("(.emb.hnsw.free __idx2)");
    PASS();
}

/* ============ Persistence at long directory paths (#3476) ============ */

/* Writes into out[cap] the path root/aaa.../aaa... of exactly `want` bytes,
 * each component at most 200 bytes so no filesystem refuses a name for
 * being too long.  False when root leaves no room for it. */
static bool hnsw_long_dir(char* out, size_t cap, const char* root, size_t want) {
    size_t len = strlen(root);
    if (want >= cap || len + 2 > want) return false;
    memcpy(out, root, len);
    while (want - len > 202) {
        out[len++] = '/';
        memset(out + len, 'a', 200);
        len += 200;
    }
    out[len++] = '/';
    memset(out + len, 'b', want - len);
    len = want;
    out[len] = '\0';
    return true;
}

static bool hnsw_file_exists(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

/* Creates the file at path and removes it again.  False when the OS
 * refuses to create it (e.g. ENAMETOOLONG). */
static bool hnsw_probe_create(const char* path) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    fclose(f);
    (void)remove(path);
    return true;
}

/* .emb.hnsw.set / .emb.hnsw.get round-trip a multi-layer index at the
 * longest directory the wrappers accept (1022 bytes).  The writer built
 * "<dir>/hnsw_layer_<l>.bin" in a 1024-byte buffer without checking the
 * snprintf result, so every layer was cut to the same name, the save still
 * reported success and the load then failed. */
static test_result_t test_hnsw_save_load_longest_path(void) {
    const char* root = ray_test_tmp("/tmp/ray_hnsw_longest");
    char dir[1100];
    if (!hnsw_long_dir(dir, sizeof dir, root, 1022))
        SKIP("scratch root too long for a 1022-byte index directory");

    srand(3476);
    const int N = 400, D = 4;
    ray_t* list = ray_list_new(N);
    TEST_ASSERT_NOT_NULL(list);
    for (int i = 0; i < N; i++) {
        ray_t* v = ray_vec_new(RAY_F32, D);
        v->len = D;
        float* d = (float*)ray_data(v);
        for (int j = 0; j < D; j++) d[j] = (float)rand() / (float)RAND_MAX - 0.5f;
        list = ray_list_append(list, v);
        ray_release(v);
    }
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("__lp_list", 9), list), RAY_OK);
    ray_release(list);
    ray_t* built = ray_eval_str("(set __lp_idx (.emb.hnsw.build __lp_list 'l2 4 40))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(built));
    int64_t nlayers = eval_i64("(at (.emb.hnsw.info __lp_idx) 'nlayers)");
    TEST_ASSERT_TRUE(nlayers >= 2);

    /* Does the OS take the longest names the save creates?  macOS caps a
     * path at 1024 bytes: it makes the 1022-byte directory but refuses
     * "<dir>/hnsw_header.bin".  Probe by creating the directory and the two
     * longest files, then remove the files again. */
    char path[1200];
    bool os_ok = ray_test_mkdir_p(dir) == 0;
    if (os_ok) {
        TEST_PATHF(path, "%s/hnsw_layer_%lld.bin", dir, (long long)(nlayers - 1));
        os_ok = hnsw_probe_create(path);
    }
    if (os_ok) {
        TEST_PATHF(path, "%s/hnsw_vectors.bin", dir);
        os_ok = hnsw_probe_create(path);
    }

    char expr[1200];
    TEST_PATHF(expr, "(.emb.hnsw.set \"%s\" __lp_idx)", dir);
    ray_t* saved = ray_eval_str(expr);
    if (!os_ok) {
        /* The OS refuses the path: both calls must say so. */
        TEST_ASSERT_TRUE(saved && RAY_IS_ERR(saved));
        TEST_ASSERT_STR_EQ(ray_err_code(saved), "io");
        ray_error_free(saved);
        TEST_PATHF(expr, "(.emb.hnsw.get \"%s\")", dir);
        ray_t* got = ray_eval_str(expr);
        TEST_ASSERT_TRUE(got && RAY_IS_ERR(got));
        TEST_ASSERT_STR_EQ(ray_err_code(got), "io");
        ray_error_free(got);
        ray_eval_str("(.emb.hnsw.free __lp_idx)");
        (void)ray_test_rm_rf(root);
        PASS();
    }
    if (saved && RAY_IS_ERR(saved)) {
        const char* code = ray_err_code(saved);
        FAILF("save at a 1022-byte directory failed: %s", code ? code : "?");
    }

    for (int64_t l = 0; l < nlayers; l++) {
        TEST_PATHF(path, "%s/hnsw_layer_%lld.bin", dir, (long long)l);
        if (!hnsw_file_exists(path)) FAILF("hnsw_layer_%lld.bin was not written", (long long)l);
    }
    TEST_PATHF(path, "%s/hnsw_layer_.bin", dir);
    TEST_ASSERT_FALSE(hnsw_file_exists(path));
    TEST_PATHF(path, "%s/hnsw_layer_", dir);
    TEST_ASSERT_FALSE(hnsw_file_exists(path));
    TEST_PATHF(path, "%s/hnsw_vectors.bin", dir);
    TEST_ASSERT_TRUE(hnsw_file_exists(path));

    TEST_PATHF(expr, "(set __lp_idx2 (.emb.hnsw.get \"%s\"))", dir);
    ray_t* loaded = ray_eval_str(expr);
    if (loaded && RAY_IS_ERR(loaded)) {
        const char* code = ray_err_code(loaded);
        FAILF("load from a 1022-byte directory failed: %s", code ? code : "?");
    }

    static const char* const keys[] = { "nrows", "dim", "nlayers", "M", "efc" };
    for (size_t k = 0; k < sizeof keys / sizeof keys[0]; k++) {
        char q1[96], q2[96];
        snprintf(q1, sizeof q1, "(at (.emb.hnsw.info __lp_idx) '%s)", keys[k]);
        snprintf(q2, sizeof q2, "(at (.emb.hnsw.info __lp_idx2) '%s)", keys[k]);
        int64_t a = eval_i64(q1), b = eval_i64(q2);
        if (a != b) FAILF("info %s: %lld saved, %lld loaded", keys[k], (long long)a, (long long)b);
    }
    ray_t* metric_eq = ray_eval_str(
        "(== (at (.emb.hnsw.info __lp_idx) 'metric) (at (.emb.hnsw.info __lp_idx2) 'metric))");
    TEST_ASSERT_FALSE(RAY_IS_ERR(metric_eq));
    TEST_ASSERT_EQ_I(metric_eq->type, -RAY_BOOL);
    TEST_ASSERT_EQ_U(metric_eq->b8, 1);
    ray_release(metric_eq);

    for (int q = 0; q < 10; q++) {
        for (int j = 0; j < 5; j++) {
            char q1[128], q2[128];
            snprintf(q1, sizeof q1, "(at (at (.emb.ann __lp_idx (at __lp_list %d) 5) '_rowid) %d)", q * 37, j);
            snprintf(q2, sizeof q2, "(at (at (.emb.ann __lp_idx2 (at __lp_list %d) 5) '_rowid) %d)", q * 37, j);
            int64_t a = eval_i64(q1), b = eval_i64(q2);
            if (a != b) FAILF("ann query %d rank %d: row %lld saved, %lld loaded", q * 37, j, (long long)a, (long long)b);
        }
    }
    ray_eval_str("(.emb.hnsw.free __lp_idx)");
    ray_eval_str("(.emb.hnsw.free __lp_idx2)");
    (void)ray_test_rm_rf(root);
    PASS();
}

/* A directory too long for the writer's and loader's path buffer is refused
 * before anything is created or opened: no directory, no file at a name cut
 * short.  1061 bytes is the shortest refused: the widest file name,
 * "/hnsw_layer_<INT32_MIN>.bin" (27 bytes), and its NUL then overflow the
 * 1088-byte buffer, though this index's own names would still fit. */
static test_result_t test_hnsw_save_load_path_too_long(void) {
    const char* root = ray_test_tmp("/tmp/ray_hnsw_toolong");
    char dir[1400];
    if (!hnsw_long_dir(dir, sizeof dir, root, 1061))
        SKIP("scratch root too long for a 1061-byte directory");
    char parent[1400];
    memcpy(parent, dir, sizeof parent);
    *strrchr(parent, '/') = '\0';
    if (ray_test_mkdir_p(parent) != 0) {
        (void)ray_test_rm_rf(root);
        SKIP("the OS refuses a 1061-byte directory");
    }

    float vecs[5 * 3] = {
        1.0f, 0.0f, 0.0f,  0.0f, 1.0f, 0.0f,  0.0f, 0.0f, 1.0f,
        1.0f, 1.0f, 0.0f,  1.0f, 0.0f, 1.0f,
    };
    ray_hnsw_t* idx = ray_hnsw_build(vecs, 5, 3, RAY_HNSW_COSINE, 4, 50);
    TEST_ASSERT_NOT_NULL(idx);
    ray_err_t err = ray_hnsw_save(idx, dir);
    ray_hnsw_free(idx);
    TEST_ASSERT_EQ_I(err, RAY_ERR_IO);
    /* Nothing created: not the directory, not a file named by its first
     * 1023 bytes (what the unchecked snprintf opened). */
    TEST_ASSERT_FALSE(hnsw_file_exists(dir));
    char cut[1100];
    memcpy(cut, dir, 1023);
    cut[1023] = '\0';
    TEST_ASSERT_FALSE(hnsw_file_exists(cut));
    TEST_ASSERT_NULL(ray_hnsw_load(dir));
    (void)ray_test_rm_rf(root);
    PASS();
}

/* ray_hnsw_save reports a failing fclose.  Each index file in turn is a
 * symlink to /dev/full: its small write sits in the stdio buffer, so fwrite
 * succeeds and only the flush in fclose fails (ENOSPC). */
static test_result_t test_hnsw_save_close_error(void) {
#ifdef RAY_OS_WINDOWS
    SKIP("needs /dev/full and symlinks");
#else
    FILE* probe = fopen("/dev/full", "wb");
    if (!probe) SKIP("no /dev/full");
    fclose(probe);

    float vecs[5 * 3] = {
        1.0f, 0.0f, 0.0f,  0.0f, 1.0f, 0.0f,  0.0f, 0.0f, 1.0f,
        1.0f, 1.0f, 0.0f,  1.0f, 0.0f, 1.0f,
    };
    ray_hnsw_t* idx = ray_hnsw_build(vecs, 5, 3, RAY_HNSW_COSINE, 4, 50);
    TEST_ASSERT_NOT_NULL(idx);
    const char* dir = ray_test_tmp("/tmp/ray_hnsw_close_error");
    static const char* const names[] = {
        "hnsw_header.bin", "hnsw_levels.bin", "hnsw_layer_0.bin", "hnsw_vectors.bin",
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        (void)ray_test_rm_rf(dir);
        if (ray_test_mkdir_p(dir) != 0) { ray_hnsw_free(idx); FAIL("mkdir failed"); }
        char link[1200];
        TEST_PATHF(link, "%s/%s", dir, names[i]);
        if (symlink("/dev/full", link) != 0) { ray_hnsw_free(idx); FAIL("symlink failed"); }
        ray_err_t err = ray_hnsw_save(idx, dir);
        if (err != RAY_ERR_IO) {
            ray_hnsw_free(idx);
            FAILF("%s on /dev/full: save returned %d, not RAY_ERR_IO", names[i], (int)err);
        }
    }
    ray_hnsw_free(idx);
    (void)ray_test_rm_rf(dir);
    PASS();
#endif
}

/* ============ Handle lifecycle — double-free returns type error ============ */

static test_result_t test_hnsw_free_twice(void) {
    ray_eval_str("(set __idx (.emb.hnsw.build " FIVE_VECS " 'cosine 4 50))");
    ray_t* r1 = ray_eval_str("(.emb.hnsw.free __idx)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    /* Second free: handle attr is cleared, so unwrap fails → type error. */
    ray_t* r2 = ray_eval_str("(.emb.hnsw.free __idx)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r2));
    PASS();
}

/* Rebinding a handle variable must not leak the previously-bound index.
 * ASan would report the leak on runtime teardown if rc→0 cleanup missed it. */
static test_result_t test_hnsw_rebind_no_leak(void) {
    ray_eval_str("(set __idx (.emb.hnsw.build " FIVE_VECS " 'cosine 4 50))");
    /* Rebind: the old handle's rc hits zero, ray_free runs, the rc-cleanup
     * hook in src/mem/heap.c frees the underlying ray_hnsw_t. */
    ray_eval_str("(set __idx (.emb.hnsw.build " FIVE_VECS " 'l2 4 50))");
    ray_eval_str("(set __idx (.emb.hnsw.build " FIVE_VECS " 'ip 4 50))");
    ray_eval_str("(.emb.hnsw.free __idx)");
    PASS();
}

/* Handle produced inline (never bound) must not leak after the enclosing
 * expression completes. */
static test_result_t test_hnsw_inline_no_leak(void) {
    ray_t* r = ray_eval_str(
        "(at (at (.emb.ann (.emb.hnsw.build " FIVE_VECS " 'l2 4 50) [1.0 0.0 0.0] 1) '_rowid) 0)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    PASS();
}

/* Handle left bound to a variable at runtime teardown must not leak.
 * ASan reports any leaked ray_hnsw_t at process exit. */
static test_result_t test_hnsw_teardown_no_leak(void) {
    ray_eval_str("(set __leak_idx (.emb.hnsw.build " FIVE_VECS " 'cosine 4 50))");
    PASS();
}

/* Exercise the generic copy path directly.  ray_alloc_copy must deep-clone
 * the underlying ray_hnsw_t so the copy is a full, independent owner with
 * the same index contents — and freeing either does not disturb the other. */
static test_result_t test_hnsw_handle_cow(void) {
    ray_eval_str("(set __idx (.emb.hnsw.build " FIVE_VECS " 'cosine 4 50))");
    ray_t* h = ray_env_get(ray_sym_intern("__idx", 5));
    TEST_ASSERT_NOT_NULL(h);
    TEST_ASSERT_EQ_I(h->type, -RAY_I64);
    TEST_ASSERT_TRUE(h->attrs & RAY_ATTR_HNSW);
    int64_t orig_ptr = h->i64;
    TEST_ASSERT((orig_ptr) != (0), "orig_ptr != 0");

    /* Copy via the same path ray_cow uses.  The copy must OWN its own
     * ray_hnsw_t (deep-cloned from the source), not alias the original. */
    ray_t* copy = ray_alloc_copy(h);
    TEST_ASSERT_NOT_NULL(copy);
    TEST_ASSERT_EQ_I(copy->type, -RAY_I64);
    TEST_ASSERT_TRUE(copy->attrs & RAY_ATTR_HNSW);
    TEST_ASSERT((copy->i64) != (0), "copy->i64 != 0");
    TEST_ASSERT((copy->i64) != (orig_ptr), "copy->i64 != orig_ptr");

    /* Both indexes should answer the same query — same data, independent memory. */
    ray_hnsw_t* src = (ray_hnsw_t*)(uintptr_t)orig_ptr;
    ray_hnsw_t* dup = (ray_hnsw_t*)(uintptr_t)copy->i64;
    TEST_ASSERT_EQ_I(dup->n_nodes, src->n_nodes);
    TEST_ASSERT_EQ_I(dup->dim, src->dim);
    TEST_ASSERT_EQ_I(dup->metric, src->metric);

    float q[3] = {1.0f, 0.0f, 0.0f};
    int64_t ids_src[1], ids_dup[1];
    double  ds_src[1], ds_dup[1];
    TEST_ASSERT_EQ_I(ray_hnsw_search(src, q, 3, 1, 50, ids_src, ds_src), 1);
    TEST_ASSERT_EQ_I(ray_hnsw_search(dup, q, 3, 1, 50, ids_dup, ds_dup), 1);
    TEST_ASSERT_EQ_I(ids_src[0], ids_dup[0]);
    TEST_ASSERT_EQ_F(ds_src[0], ds_dup[0], 1e-6);

    /* Releasing the copy frees the cloned index but leaves the original intact. */
    ray_release(copy);
    TEST_ASSERT_TRUE(h->attrs & RAY_ATTR_HNSW);
    TEST_ASSERT_EQ_I(h->i64, orig_ptr);
    TEST_ASSERT_EQ_I(eval_i64("(at (.emb.hnsw.info __idx) 'nrows)"), 5);

    ray_eval_str("(.emb.hnsw.free __idx)");
    PASS();
}

/* ============ select ... nearest ... take — Pass 2 integration ============ */

/* Helper: build a 5-row test table with id / score / emb columns.  Runs
 * in the Rayfall env, then returns nothing.  The subsequent eval_* calls
 * reference `__docs` by name. */
static void build_docs(void) {
    ray_eval_str(
        "(set __docs (table [id score emb] "
        "  (list [0 1 2 3 4] "
        "        [0.9 0.2 0.8 0.1 0.7] "
        "        (list [1.0 0.0 0.0] [0.0 1.0 0.0] [0.0 0.0 1.0] "
        "              [1.0 1.0 0.0] [1.0 0.0 1.0]))))");
}

static test_result_t test_select_nearest_knn(void) {
    build_docs();
    /* Top-3 nearest to [1,0,0] by cosine over full table.  Expect row 0
     * first (exact match, dist 0).  `select ... nearest` returns source
     * columns projected at the matching rowids; use the user's id column. */
    TEST_ASSERT_EQ_I(eval_i64(
        "(at (at (select {from: __docs nearest: (.emb.knn emb [1.0 0.0 0.0]) take: 3}) 'id) 0)"), 0);
    /* `_dist` is only in the output when the user projects it explicitly. */
    TEST_ASSERT_EQ_F(eval_f64(
        "(at (at (select {id: id d: _dist from: __docs "
        "                 nearest: (.emb.knn emb [1.0 0.0 0.0]) take: 3}) 'd) 0)"), 0.0, 1e-6);
    PASS();
}

static test_result_t test_select_nearest_ann(void) {
    build_docs();
    ray_eval_str("(set __idx (.emb.hnsw.build (at __docs 'emb) 'cosine))");
    /* Top-1 must be exact match (row 0, id=0, dist=0). */
    TEST_ASSERT_EQ_I(eval_i64(
        "(at (at (select {from: __docs nearest: (.emb.ann __idx [1.0 0.0 0.0]) take: 1}) 'id) 0)"), 0);
    TEST_ASSERT_EQ_F(eval_f64(
        "(at (at (select {id: id d: _dist from: __docs "
        "                 nearest: (.emb.ann __idx [1.0 0.0 0.0]) take: 1}) 'd) 0)"), 0.0, 1e-6);
    ray_eval_str("(.emb.hnsw.free __idx)");
    PASS();
}

static test_result_t test_select_nearest_filter(void) {
    build_docs();
    /* Filter keeps rows {0, 2, 4} (score > 0.5).  Top-2 nearest to
     * [1,0,0]: id=0 (exact), id=4 (cos=1/√2, dist≈0.293).  id=3 is
     * excluded because its score=0.1. */
    ray_t* r = ray_eval_str(
        "(select {from: __docs where: (> score 0.5) "
        "         nearest: (.emb.knn emb [1.0 0.0 0.0]) take: 2})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 2);
    ray_release(r);

    TEST_ASSERT_EQ_I(eval_i64(
        "(at (at (select {from: __docs where: (> score 0.5) "
        "                 nearest: (.emb.knn emb [1.0 0.0 0.0]) take: 2}) 'id) 0)"), 0);
    TEST_ASSERT_EQ_I(eval_i64(
        "(at (at (select {from: __docs where: (> score 0.5) "
        "                 nearest: (.emb.knn emb [1.0 0.0 0.0]) take: 2}) 'id) 1)"), 4);
    PASS();
}

static test_result_t test_select_nearest_empty_filter(void) {
    build_docs();
    /* Filter rejects every row (score > 100) → empty result with schema. */
    ray_t* r = ray_eval_str(
        "(select {from: __docs where: (> score 100.0) "
        "         nearest: (.emb.knn emb [1.0 0.0 0.0]) take: 3})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 0);
    /* Schema preserved: id, score, emb (3 source columns).  `_dist` is
     * only present when the user projects it explicitly. */
    TEST_ASSERT_EQ_I(ray_table_ncols(r), 3);
    ray_release(r);
    PASS();
}

static test_result_t test_select_nearest_take_default(void) {
    build_docs();
    /* No take: default k=10, but table only has 5 rows → 5 results. */
    ray_t* r = ray_eval_str(
        "(select {from: __docs nearest: (.emb.knn emb [1.0 0.0 0.0])})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 5);
    ray_release(r);
    PASS();
}

static test_result_t test_select_nearest_asc_rejected(void) {
    build_docs();
    /* nearest + asc on same select must error — the two orderings are
     * mutually exclusive. */
    ray_t* r = ray_eval_str(
        "(select {from: __docs "
        "         nearest: (.emb.knn emb [1.0 0.0 0.0]) "
        "         asc: score take: 2})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* `_dist` must NOT leak into the output schema when the user didn't
 * project it.  (select {from: t nearest: ...}) must be shape-compatible
 * with (select {from: t}). */
static test_result_t test_select_nearest_implicit_no_dist(void) {
    build_docs();
    ray_t* r = ray_eval_str(
        "(select {from: __docs nearest: (.emb.knn emb [1.0 0.0 0.0]) take: 3})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    /* Must match source schema: id, score, emb — no _dist. */
    TEST_ASSERT_EQ_I(ray_table_ncols(r), 3);
    /* Look up `_dist` explicitly: should fail (column absent). */
    int64_t dist_sym = ray_sym_intern("_dist", 5);
    TEST_ASSERT_EQ_PTR(ray_table_get_col(r, dist_sym), NULL);
    ray_release(r);
    PASS();
}

/* STR columns in the source must project correctly through the rerank
 * gather path (previously errored with "nyi" and mis-copied DATE/TIME). */
static test_result_t test_select_nearest_str_col(void) {
    ray_eval_str(
        "(set __tdocs (table [id title emb] "
        "  (list [0 1 2 3 4] "
        "        (list \"alpha\" \"beta\" \"gamma\" \"delta\" \"epsilon\") "
        "        (list [1.0 0.0 0.0] [0.0 1.0 0.0] [0.0 0.0 1.0] "
        "              [1.0 1.0 0.0] [1.0 0.0 1.0]))))");
    /* Top-1 by cosine to [1,0,0] is row 0 ("alpha"). */
    ray_t* r = ray_eval_str(
        "(at (at (select {id: id title: title from: __tdocs "
        "                 nearest: (.emb.knn emb [1.0 0.0 0.0]) take: 1}) 'title) 0)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    /* STR atom. */
    TEST_ASSERT_EQ_I(r->type, -RAY_STR);
    TEST_ASSERT_EQ_I((int)ray_str_len(r), 5);
    TEST_ASSERT_MEM_EQ(5, ray_str_ptr(r), "alpha");
    ray_release(r);
    PASS();
}

/* SYM columns round-trip correctly through the rerank gather path.
 * (An earlier revision passed the ray_write_sym args in the wrong order,
 * producing garbage sym ids.) */
static test_result_t test_select_nearest_sym_col(void) {
    /* A SYM column holding the 5 tickers; each test sym_id is global. */
    ray_eval_str(
        "(set __sdocs (table [id tag emb] "
        "  (list [0 1 2 3 4] "
        "        [alpha beta gamma delta epsilon] "
        "        (list [1.0 0.0 0.0] [0.0 1.0 0.0] [0.0 0.0 1.0] "
        "              [1.0 1.0 0.0] [1.0 0.0 1.0]))))");
    /* Top-1 cosine to [1,0,0] → row 0 → tag `alpha`. */
    ray_t* r = ray_eval_str(
        "(at (at (select {id: id tag: tag from: __sdocs "
        "                 nearest: (.emb.knn emb [1.0 0.0 0.0]) take: 1}) 'tag) 0)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_SYM);
    int64_t expected = ray_sym_intern("alpha", 5);
    TEST_ASSERT_EQ_I(r->i64, expected);
    ray_release(r);
    PASS();
}

/* Empty source table (0 rows) must not crash the oversample or heap
 * allocation — returns a well-shaped 0-row result. */
static test_result_t test_select_nearest_empty_source(void) {
    /* Build a 3-column empty table with an empty list for `emb`. */
    ray_eval_str(
        "(set __empty (table [id emb] (list [] (list))))");
    ray_t* r = ray_eval_str(
        "(select {from: __empty nearest: (.emb.knn emb [1.0 0.0 0.0]) take: 5})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 0);
    TEST_ASSERT_EQ_I(ray_table_ncols(r), 2);  /* id, emb — no _dist */
    ray_release(r);
    PASS();
}

/* Inline HNSW handle in `nearest (.emb.ann ...)`: the handle has rc=1 at eval
 * time.  If the select parser releases it before ray_execute, the rc→0
 * hook frees the underlying index and the DAG exec uses a dangling
 * pointer — a use-after-free that ASan catches.  The handle must be kept
 * alive through ray_execute. */
static test_result_t test_select_nearest_ann_inline_handle(void) {
    build_docs();
    /* `(.emb.hnsw.build ...)` is evaluated inline and never bound to a var —
     * its rc is 1 at the moment `select` sees it.  Previously this
     * freed the index mid-DAG; the fix retains the handle through exec. */
    ray_t* r = ray_eval_str(
        "(select {id: id d: _dist from: __docs "
        "         nearest: (.emb.ann (.emb.hnsw.build (at __docs 'emb) 'cosine) "
        "                       [1.0 0.0 0.0]) "
        "         take: 3})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 3);
    /* Row 0 is the exact match for [1,0,0]. */
    ray_t* id_col = ray_table_get_col(r, ray_sym_intern("id", 2));
    TEST_ASSERT_NOT_NULL(id_col);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(id_col))[0], 0);
    ray_release(r);
    PASS();
}

/* Invalid handle payload: attr set but pointer zeroed (e.g. after
 * .emb.hnsw.free).  Must return a clean type error rather than dereferencing
 * NULL. */
static test_result_t test_select_nearest_ann_freed_handle(void) {
    build_docs();
    ray_eval_str("(set __idx (.emb.hnsw.build (at __docs 'emb)))");
    ray_eval_str("(.emb.hnsw.free __idx)");
    /* __idx now has attr cleared AND i64=0.  The attr-cleared state is
     * caught by the handle-type check; ensure a hypothetical attr-still-set
     * but i64=0 state also errors cleanly.  We hit the same error path via
     * the type check — just assert the query errors rather than crashes. */
    ray_t* r = ray_eval_str(
        "(select {from: __docs nearest: (.emb.ann __idx [1.0 0.0 0.0]) take: 1})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* Projection compile failure must not leak the retained inline HNSW handle
 * or the owned query buffer.  ASan catches leaks/UAF at runtime teardown. */
static test_result_t test_select_nearest_ann_projection_error(void) {
    build_docs();
    /* `(.emb.hnsw.build (at __docs 'emb))` is inline and rc=1.  The projection
     * uses an unknown function name that compile_expr_dag cannot lower —
     * the error path must release the nearest handle and free the query
     * buffer before returning. */
    ray_t* r = ray_eval_str(
        "(select {bad: (no-such-function id) "
        "         from: __docs "
        "         nearest: (.emb.ann (.emb.hnsw.build (at __docs 'emb) 'cosine) "
        "                       [1.0 0.0 0.0]) "
        "         take: 3})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    /* If we got here with no ASan complaint, the handle/query cleanup
     * worked.  A subsequent ordinary query must still run fine. */
    TEST_ASSERT_EQ_I(eval_i64(
        "(at (at (select {id: id from: __docs "
        "                 nearest: (.emb.knn emb [1.0 0.0 0.0]) take: 1}) 'id) 0)"), 0);
    PASS();
}

/* Filter-aware iterative scan: a modestly selective filter (~50% pass rate).
 *
 * The prior oversample+refilter path pulled K × oversample_factor candidates
 * without filter awareness, then dropped non-matching ones — risking
 * undershoot for any filter with local rejections.  The iterative scan
 * pushes the predicate into the beam so rejected candidates don't consume
 * result slots.
 *
 * We verify:
 *  - full K rows returned,
 *  - every returned row passes the filter,
 *  - ordering is ascending by _dist.
 *
 * (Very-low-selectivity filters are a separate domain — HNSW beam is
 * locality-bounded by design; the standard remedy is
 * `iterative_scan_max_tuples` / multi-entry restart.) */
static test_result_t test_select_nearest_iterative_selective(void) {
    srand(42);
    const int N = 300, D = 16, K = 10;

    ray_t* vlist = ray_list_new(N);
    ray_t* scores = ray_vec_new(RAY_F64, N);
    TEST_ASSERT_NOT_NULL(vlist);
    TEST_ASSERT_NOT_NULL(scores);
    scores->len = N;
    double* sdata = (double*)ray_data(scores);

    for (int i = 0; i < N; i++) {
        ray_t* v = ray_vec_new(RAY_F32, D);
        v->len = D;
        float* d = (float*)ray_data(v);
        for (int j = 0; j < D; j++) d[j] = (float)rand() / (float)RAND_MAX - 0.5f;
        vlist = ray_list_append(vlist, v);
        ray_release(v);
        /* ~50% pass the filter — enough density that iterative scan can
         * reliably fill K via graph traversal. */
        sdata[i] = (double)rand() / (double)RAND_MAX;
    }

    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("__it_list", 9), vlist), RAY_OK);
    ray_release(vlist);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("__it_scores", 11), scores), RAY_OK);
    ray_release(scores);

    ray_eval_str(
        "(set __it_tbl (table [id score emb] "
        "  (list (til 300) __it_scores __it_list)))");
    ray_eval_str("(set __it_idx (.emb.hnsw.build __it_list 'l2 16 100))");

    ray_t* r = ray_eval_str(
        "(select {id: id score: score d: _dist from: __it_tbl "
        "         where: (> score 0.5) "
        "         nearest: (.emb.ann __it_idx (at __it_list 0)) "
        "         take: 10})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    /* Must return K rows — iterative scan fills from graph neighborhood. */
    TEST_ASSERT_EQ_I(ray_table_nrows(r), K);

    /* Every returned row passes the filter (score > 0.5). */
    ray_t* sc_col = ray_table_get_col(r, ray_sym_intern("score", 5));
    TEST_ASSERT_NOT_NULL(sc_col);
    TEST_ASSERT_EQ_I(sc_col->type, RAY_F64);
    double* sc = (double*)ray_data(sc_col);
    for (int64_t i = 0; i < ray_table_nrows(r); i++)
        TEST_ASSERT_TRUE(sc[i] > 0.5);

    /* Distances ascending. */
    ray_t* d_col = ray_table_get_col(r, ray_sym_intern("d", 1));
    TEST_ASSERT_NOT_NULL(d_col);
    double* dd = (double*)ray_data(d_col);
    for (int64_t i = 1; i < ray_table_nrows(r); i++)
        TEST_ASSERT_TRUE(dd[i] >= dd[i - 1]);

    ray_release(r);
    ray_eval_str("(.emb.hnsw.free __it_idx)");
    PASS();
}

static test_result_t test_select_nearest_recall(void) {
    /* 200×16 random vectors, self-query each one: ANN top-1 via select must
     * match brute-force top-1 via select for every query (recall@1 = 1.0). */
    srand(17);
    const int N = 200, D = 16;
    ray_t* list = ray_list_new(N);
    TEST_ASSERT_NOT_NULL(list);
    for (int i = 0; i < N; i++) {
        ray_t* v = ray_vec_new(RAY_F32, D);
        v->len = D;
        float* d = (float*)ray_data(v);
        for (int j = 0; j < D; j++) d[j] = (float)rand() / (float)RAND_MAX - 0.5f;
        list = ray_list_append(list, v);
        ray_release(v);
    }
    int64_t list_sym = ray_sym_intern("__rv_list", 9);
    TEST_ASSERT_EQ_I(ray_env_set(list_sym, list), RAY_OK);
    ray_release(list);

    /* Build a table with row-id + emb. */
    ray_eval_str(
        "(set __rv (table [id emb] "
        "  (list (til 200) __rv_list)))");
    ray_eval_str("(set __rv_idx (.emb.hnsw.build __rv_list 'l2 16 100))");

    int hits = 0;
    for (int q = 0; q < 20; q++) {
        char expr[512];
        snprintf(expr, sizeof(expr),
            "(at (at (select {from: __rv "
            "                 nearest: (.emb.ann __rv_idx (at __rv_list %d)) "
            "                 take: 1}) 'id) 0)", q);
        int64_t ann_id = eval_i64(expr);

        snprintf(expr, sizeof(expr),
            "(at (at (select {from: __rv "
            "                 nearest: (.emb.knn emb (at __rv_list %d) 'l2) "
            "                 take: 1}) 'id) 0)", q);
        int64_t knn_id = eval_i64(expr);
        if (ann_id == knn_id && ann_id == q) hits++;
    }
    ray_eval_str("(.emb.hnsw.free __rv_idx)");
    TEST_ASSERT_EQ_I(hits, 20);
    PASS();
}

/* ============ Direct C-API coverage helpers ============ */

/* ray_hnsw_dim: the only public accessor that no existing test exercises. */
static test_result_t test_hnsw_dim_accessor(void) {
    /* Build a small 3-dim index via the C API directly. */
    float vecs[5 * 3] = {
        1.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 1.0f,
        1.0f, 1.0f, 0.0f,
        1.0f, 0.0f, 1.0f,
    };
    ray_hnsw_t* idx = ray_hnsw_build(vecs, 5, 3, RAY_HNSW_L2, 4, 50);
    TEST_ASSERT_NOT_NULL(idx);
    TEST_ASSERT_EQ_I(ray_hnsw_dim(idx), 3);
    /* NULL guard. */
    TEST_ASSERT_EQ_I(ray_hnsw_dim(NULL), 0);
    ray_hnsw_free(idx);
    PASS();
}

/* ray_hnsw_search_filter with accept=NULL falls through to plain search. */
static test_result_t test_hnsw_search_filter_null_accept(void) {
    float vecs[5 * 3] = {
        1.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 1.0f,
        1.0f, 1.0f, 0.0f,
        1.0f, 0.0f, 1.0f,
    };
    ray_hnsw_t* idx = ray_hnsw_build(vecs, 5, 3, RAY_HNSW_L2, 4, 50);
    TEST_ASSERT_NOT_NULL(idx);

    float q[3] = {1.0f, 0.0f, 0.0f};
    int64_t ids[3];
    double  dists[3];
    /* accept=NULL: delegates to ray_hnsw_search — must still return results. */
    int64_t n = ray_hnsw_search_filter(idx, q, 3, 3, 50, NULL, NULL, ids, dists);
    TEST_ASSERT_EQ_I(n, 3);
    TEST_ASSERT_EQ_I(ids[0], 0);
    TEST_ASSERT_EQ_F(dists[0], 0.0, 1e-6);

    ray_hnsw_free(idx);
    PASS();
}

/* Layer slots can be permuted on disk. Edges name global ids, so only
 * the neighbor blocks move with their owners, never the ids within them. */
static test_result_t test_hnsw_permuted_layers(void) {
    const char* dir = ray_test_tmp("/tmp/ray_hnsw_permuted");
    enum { N = 256, K = 5 };
    float vecs[N * 2];
    for (int i = 0; i < N; i++) {
        vecs[2 * i] = (float)i;
        vecs[2 * i + 1] = (float)(i % 7);
    }

    ray_hnsw_t* idx = ray_hnsw_build(vecs, N, 2, RAY_HNSW_L2, 4, 50);
    TEST_ASSERT_NOT_NULL(idx);
    TEST_ASSERT_TRUE(idx->n_layers > 1 && idx->layers[1].n_nodes > 1);
    ray_hnsw_t* ordinary_copy = ray_hnsw_clone(idx);
    TEST_ASSERT_NOT_NULL(ordinary_copy);
    const char* ordinary_dir = ray_test_tmp("/tmp/ray_hnsw_ordinary");
    TEST_ASSERT_EQ_I(ray_hnsw_save(idx, ordinary_dir), RAY_OK);
    ray_hnsw_t* ordinary_loaded = ray_hnsw_load(ordinary_dir);
    TEST_ASSERT_NOT_NULL(ordinary_loaded);

    ray_hnsw_t* reversed = ray_hnsw_clone(idx);
    TEST_ASSERT_NOT_NULL(reversed);
    for (int32_t l = 0; l < idx->n_layers; l++) {
        const ray_hnsw_layer_t* src = &idx->layers[l];
        ray_hnsw_layer_t* dst = &reversed->layers[l];
        for (int64_t i = 0; i < src->n_nodes; i++) {
            int64_t j = src->n_nodes - 1 - i;
            dst->node_ids[j] = src->node_ids[i];
            memcpy(&dst->neighbors[j * src->M_max], &src->neighbors[i * src->M_max],
                   (size_t)src->M_max * sizeof(int64_t));
        }
    }

    TEST_ASSERT_EQ_I(ray_hnsw_save(reversed, dir), RAY_OK);
    ray_hnsw_t* loaded = ray_hnsw_load(dir);
    TEST_ASSERT_NOT_NULL(loaded);
    ray_hnsw_t* copy = ray_hnsw_clone(loaded);
    TEST_ASSERT_NOT_NULL(copy);
    ray_hnsw_t* variants[] = { ordinary_copy, ordinary_loaded, reversed, loaded, copy };
    for (int i = 0; i < N; i += 17) {
        const float* q = &vecs[2 * i];
        int64_t expected[K], ids[K];
        double distances[K], dists[K];
        TEST_ASSERT_EQ_I(ray_hnsw_search(idx, q, 2, K, 10, expected, distances), K);
        for (size_t j = 0; j < sizeof(variants) / sizeof(variants[0]); j++) {
            TEST_ASSERT_EQ_I(ray_hnsw_search(variants[j], q, 2, K, 10, ids, dists), K);
            TEST_ASSERT_EQ_I(memcmp(ids, expected, sizeof(ids)), 0);
            TEST_ASSERT_EQ_I(memcmp(dists, distances, sizeof(dists)), 0);
        }
    }

    ray_hnsw_free(copy);
    ray_hnsw_free(loaded);
    ray_hnsw_free(reversed);
    ray_hnsw_free(ordinary_loaded);
    ray_hnsw_free(ordinary_copy);
    ray_hnsw_free(idx);
    PASS();
}

/* ray_hnsw_mmap: exercised via the C API directly (not exposed as a builtin). */
static test_result_t test_hnsw_mmap_load(void) {
    const char* dir = ray_test_tmp("/tmp/ray_hnsw_mmap_test");
    /* Build & save a small index. */
    float vecs[5 * 3] = {
        1.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 1.0f,
        1.0f, 1.0f, 0.0f,
        1.0f, 0.0f, 1.0f,
    };
    ray_hnsw_t* idx = ray_hnsw_build(vecs, 5, 3, RAY_HNSW_COSINE, 4, 50);
    TEST_ASSERT_NOT_NULL(idx);
    TEST_ASSERT_EQ_I(ray_hnsw_save(idx, dir), RAY_OK);
    ray_hnsw_free(idx);

    /* Load via mmap path — currently both paths read into memory,
     * but the call itself is the untouched region. */
    ray_hnsw_t* loaded = ray_hnsw_mmap(dir);
    TEST_ASSERT_NOT_NULL(loaded);
    TEST_ASSERT_EQ_I(ray_hnsw_dim(loaded), 3);

    float q[3] = {1.0f, 0.0f, 0.0f};
    int64_t ids[1];
    double dists[1];
    TEST_ASSERT_EQ_I(ray_hnsw_search(loaded, q, 3, 1, 50, ids, dists), 1);
    TEST_ASSERT_EQ_I(ids[0], 0);

    ray_hnsw_free(loaded);
    PASS();
}

/* Regression: ray_hnsw_build must reject dimensions whose
 * n_nodes * dim * sizeof(float) overflows size_t, before it copies the source
 * vectors.  Values are chosen so the byte count wraps to 16: without the guard
 * the copy under-allocates and memcpy over-reads the 1-element source (ASan
 * traps it); with the guard the call returns NULL and the source is never
 * touched.  (2^62 + 2) * 2 * sizeof(float) == 2^65 + 16 == 16 (mod 2^64). */
static test_result_t test_hnsw_build_overflow_rejected(void) {
    float dummy[1] = { 0.0f };
    ray_hnsw_t* idx = ray_hnsw_build(dummy, ((int64_t)1 << 62) + 2, 2,
                                     RAY_HNSW_L2, 4, 50);
    TEST_ASSERT_NULL(idx);
    PASS();
}

/* Directly exercises the vectors-block overflow guard that hnsw_load_impl
 * applies to an untrusted header (factored into ray_hnsw_vec_size_valid).  A
 * crafted header can make n_nodes * dim * sizeof(float) wrap size_t, under-
 * allocating the vectors buffer that the following fread overruns; the guard
 * must reject it.  Unit-tested at this layer rather than through ray_hnsw_load
 * because a header patched to overflow is refused earlier — the huge
 * node-level read fails first — so a full-load test cannot distinguish this
 * path (with or without the guard the load returns NULL). */
static test_result_t test_hnsw_vec_size_valid_guard(void) {
    /* Ordinary dimensions fit. */
    TEST_ASSERT_TRUE(ray_hnsw_vec_size_valid(100000, 1536));
    /* Non-positive dims are rejected. */
    TEST_ASSERT_FALSE(ray_hnsw_vec_size_valid(0, 4));
    TEST_ASSERT_FALSE(ray_hnsw_vec_size_valid(4, 0));
    TEST_ASSERT_FALSE(ray_hnsw_vec_size_valid(-1, 4));
    /* n_nodes * dim * sizeof(float) overflows size_t → rejected. */
    TEST_ASSERT_FALSE(ray_hnsw_vec_size_valid((int64_t)1 << 40, 1 << 25));
    /* Boundary: the largest element count whose * sizeof(float) still fits,
     * then one dim past it. */
    int64_t max_elems = (int64_t)(SIZE_MAX / sizeof(float));
    TEST_ASSERT_TRUE(ray_hnsw_vec_size_valid(max_elems, 1));
    TEST_ASSERT_FALSE(ray_hnsw_vec_size_valid(max_elems, 2));
    PASS();
}

/* A persisted neighbor id is an array index during greedy descent.  A
 * malformed file must be rejected by both load entry points before a query
 * can turn it into an out-of-bounds read / process crash. */
static test_result_t test_hnsw_load_rejects_bad_neighbor(void) {
    const char* dir = ray_test_tmp("/tmp/ray_hnsw_bad_neighbor");
    float vecs[2 * 2] = { 1.0f, 0.0f, 0.0f, 1.0f };
    ray_hnsw_t* idx = ray_hnsw_build(vecs, 2, 2, RAY_HNSW_L2, 4, 50);
    TEST_ASSERT_NOT_NULL(idx);
    TEST_ASSERT_EQ_I(ray_hnsw_save(idx, dir), RAY_OK);
    ray_hnsw_free(idx);

    char path[1024];
    TEST_PATHF(path, "%s/hnsw_layer_0.bin", dir);
    FILE* f = fopen(path, "r+b");
    TEST_ASSERT_NOT_NULL(f);
    /* Layer metadata is two int64 values; overwrite the first neighbor. */
    TEST_ASSERT_EQ_I(fseek(f, (long)(2 * sizeof(int64_t)), SEEK_SET), 0);
    int64_t bad_id = 1000000000;
    TEST_ASSERT_EQ_U(fwrite(&bad_id, sizeof(bad_id), 1, f), 1);
    TEST_ASSERT_EQ_I(fclose(f), 0);

    TEST_ASSERT_NULL(ray_hnsw_load(dir));
    TEST_ASSERT_NULL(ray_hnsw_mmap(dir));
    PASS();
}

/* Older builders could persist a one-way edge to a lower-level node in an
 * upper layer. Loading should discard that unusable edge, while still
 * rejecting malformed entry-point and layer-width metadata. */
static test_result_t test_hnsw_load_repairs_legacy_layer_edge(void) {
    const char* neighbor_dir = ray_test_tmp("/tmp/ray_hnsw_wrong_layer_neighbor");
    const char* entry_dir = ray_test_tmp("/tmp/ray_hnsw_wrong_layer_entry");
    const char* width_dir = ray_test_tmp("/tmp/ray_hnsw_wrong_layer_width");
    float vecs[128 * 2];
    for (int i = 0; i < 128; i++) {
        vecs[i * 2] = (float)i;
        vecs[i * 2 + 1] = (float)(i % 7);
    }

    ray_hnsw_t* idx = ray_hnsw_build(vecs, 128, 2, RAY_HNSW_L2, 4, 50);
    TEST_ASSERT_NOT_NULL(idx);
    if (idx->n_layers <= 1) {
        ray_hnsw_free(idx);
        TEST_ASSERT_TRUE(false);
    }

    int64_t low_level_id = -1;
    for (int64_t i = 0; i < idx->n_nodes; i++) {
        if (idx->node_level[i] == 0) {
            low_level_id = i;
            break;
        }
    }
    if (low_level_id < 0) {
        ray_hnsw_free(idx);
        TEST_ASSERT_TRUE(false);
    }
    int64_t injected_layers = 0;
    for (int32_t l = 1; l < idx->n_layers; l++) {
        ray_hnsw_layer_t* layer = &idx->layers[l];
        int64_t slot = -1;
        for (int64_t i = 0; i < layer->n_nodes && slot < 0; i++) {
            for (int64_t j = 0; j < layer->M_max; j++) {
                if (layer->neighbors[i * layer->M_max + j] != -1) {
                    slot = i * layer->M_max + j;
                    break;
                }
            }
        }
        if (slot >= 0) {
            layer->neighbors[slot] = low_level_id;
            injected_layers++;
        }
    }
    TEST_ASSERT_TRUE(injected_layers > 0);
    int64_t valid_entry = idx->entry_point;
    int32_t valid_M_max0 = idx->M_max0;

    ray_err_t neighbor_err = ray_hnsw_save(idx, neighbor_dir);

    idx->entry_point = low_level_id;
    ray_err_t entry_err = ray_hnsw_save(idx, entry_dir);

    idx->entry_point = valid_entry;
    idx->M_max0 = valid_M_max0 - 1;
    ray_err_t width_err = ray_hnsw_save(idx, width_dir);
    ray_hnsw_free(idx);
    TEST_ASSERT_EQ_I(neighbor_err, RAY_OK);
    TEST_ASSERT_EQ_I(entry_err, RAY_OK);
    TEST_ASSERT_EQ_I(width_err, RAY_OK);
#ifndef RAY_OS_WINDOWS
    char warning_path[96];
    snprintf(warning_path, sizeof(warning_path), "/tmp/ray_hnsw_warning_%ld.log",
             (long)getpid());
    int warning_fd = open(warning_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    TEST_ASSERT_TRUE(warning_fd >= 0);
    fflush(stderr);
    int saved_stderr = dup(STDERR_FILENO);
    TEST_ASSERT_TRUE(saved_stderr >= 0);
    TEST_ASSERT_EQ_I(dup2(warning_fd, STDERR_FILENO), STDERR_FILENO);
    ray_hnsw_t* loaded = ray_hnsw_load(neighbor_dir);
    ray_hnsw_t* mapped = ray_hnsw_mmap(neighbor_dir);
    fflush(stderr);
    TEST_ASSERT_EQ_I(dup2(saved_stderr, STDERR_FILENO), STDERR_FILENO);
    close(saved_stderr);

    char warning[512];
    TEST_ASSERT_EQ_I(lseek(warning_fd, 0, SEEK_SET), 0);
    ssize_t warning_len = read(warning_fd, warning, sizeof(warning) - 1);
    TEST_ASSERT_TRUE(warning_len >= 0);
    warning[warning_len] = '\0';
    close(warning_fd);
    unlink(warning_path);
    char expected_count[64];
    snprintf(expected_count, sizeof(expected_count), "repaired %lld legacy",
             (long long)injected_layers);
    TEST_ASSERT_TRUE(strstr(warning, expected_count) != NULL);
    TEST_ASSERT_TRUE(strstr(warning, "rebuild the index") != NULL);
#else
    ray_hnsw_t* loaded = ray_hnsw_load(neighbor_dir);
    ray_hnsw_t* mapped = ray_hnsw_mmap(neighbor_dir);
#endif

    TEST_ASSERT_NOT_NULL(loaded);
    for (int32_t l = 1; l < loaded->n_layers; l++) {
        ray_hnsw_layer_t* layer = &loaded->layers[l];
        for (int64_t i = 0; i < layer->n_nodes; i++) {
            for (int64_t j = 0; j < layer->M_max; j++) {
                int64_t id = layer->neighbors[i * layer->M_max + j];
                TEST_ASSERT_TRUE(id == -1 || loaded->node_level[id] >= l);
            }
        }
    }
    float query[2] = {0.0f, 0.0f};
    int64_t result_id;
    double result_dist;
    TEST_ASSERT_EQ_I(ray_hnsw_search(loaded, query, 2, 1, 50, &result_id,
                                     &result_dist),
                     1);
    ray_hnsw_free(loaded);

    TEST_ASSERT_NOT_NULL(mapped);
    ray_hnsw_free(mapped);
    TEST_ASSERT_NULL(ray_hnsw_load(entry_dir));
    TEST_ASSERT_NULL(ray_hnsw_mmap(entry_dir));
    TEST_ASSERT_NULL(ray_hnsw_load(width_dir));
    TEST_ASSERT_NULL(ray_hnsw_mmap(width_dir));
    PASS();
}

/* Trigger the maxheap_sift_down / results-replacement path in hnsw_search_layer.
 *
 * The replacement branch (lines 342-344) fires when:
 *   res_sz >= ef  AND  d < results[0].dist
 *
 * Strategy: build a large index with ef_construction=1.  During construction,
 * hnsw_search_layer is called with ef=1.  After the first candidate fills
 * the result heap (res_sz=1=ef), any neighbor that is closer than that one
 * result must enter via the sift-down replacement path.
 *
 * ef_construction=1 is intentionally aggressive (low quality index) but
 * fully legal — the test just verifies the code path is reached.
 * We additionally search with ef=1 to hit the same path at query time. */
static test_result_t test_hnsw_search_sift_down(void) {
    /* 200 random 4-D vectors — large enough that construction visits many
     * neighbors and the result-replacement branch fires at least once. */
    srand(99);
    const int N = 200, D = 4;
    float vecs[200 * 4];
    for (int i = 0; i < N * D; i++)
        vecs[i] = (float)rand() / (float)RAND_MAX - 0.5f;

    /* ef_construction=1: result heap saturates after 1 entry during build,
     * triggering sift_down whenever a better candidate arrives. */
    ray_hnsw_t* idx = ray_hnsw_build(vecs, N, D, RAY_HNSW_L2, 8, 1);
    TEST_ASSERT_NOT_NULL(idx);

    /* Also search with ef=1 so the same path fires at query time. */
    float q[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    int64_t ids[1];
    double dists[1];
    int64_t n = ray_hnsw_search(idx, q, D, 1, 1, ids, dists);
    TEST_ASSERT_TRUE(n >= 1);

    ray_hnsw_free(idx);
    PASS();
}

/* ============ Suite table ============ */

/* ─── rerank coverage (S7) ───────────────────────────────── */

static test_result_t test_knn_i32_source_vecs(void) {
    const int N = 4, D = 3;
    ray_t* vlist = ray_list_new(N);
    TEST_ASSERT_NOT_NULL(vlist);
    int32_t raw[3];
    /* row 0: [1,0,0], row 1: [0,1,0], row 2: [0,0,1], row 3: [1,1,0] */
    int32_t rows[4][3] = {{1,0,0},{0,1,0},{0,0,1},{1,1,0}};
    for (int i = 0; i < N; i++) {
        raw[0] = rows[i][0]; raw[1] = rows[i][1]; raw[2] = rows[i][2];
        ray_t* v = ray_vec_from_raw(RAY_I32, raw, D);
        TEST_ASSERT_NOT_NULL(v);
        vlist = ray_list_append(vlist, v);
        ray_release(v);
    }
    TEST_ASSERT_EQ_I(vlist->len, N);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("__i32vlist", 10), vlist), RAY_OK);
    ray_release(vlist);

    ray_eval_str(
        "(set __i32docs (table [id emb] "
        "  (list [0 1 2 3] __i32vlist)))");

    /* KNN over I32 vecs — rr_at_f64 RAY_I32 arm fires for each element. */
    ray_t* r = ray_eval_str(
        "(select {from: __i32docs nearest: (.emb.knn emb [1.0 0.0 0.0] 'l2) take: 2})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 2);
    /* Row 0 (id=0, [1,0,0]) is the exact match. */
    ray_t* id_col = ray_table_get_col(r, ray_sym_intern("id", 2));
    TEST_ASSERT_NOT_NULL(id_col);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(id_col))[0], 0);
    ray_release(r);
    PASS();
}

/* rr_at_f64: I64 source vectors — hits the RAY_I64 arm. */
static test_result_t test_knn_i64_source_vecs(void) {
    const int N = 4, D = 3;
    ray_t* vlist = ray_list_new(N);
    TEST_ASSERT_NOT_NULL(vlist);
    int64_t rows[4][3] = {{2,0,0},{0,2,0},{0,0,2},{2,2,0}};
    for (int i = 0; i < N; i++) {
        ray_t* v = ray_vec_from_raw(RAY_I64, rows[i], D);
        TEST_ASSERT_NOT_NULL(v);
        vlist = ray_list_append(vlist, v);
        ray_release(v);
    }
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("__i64vlist", 10), vlist), RAY_OK);
    ray_release(vlist);

    ray_eval_str(
        "(set __i64docs (table [id emb] "
        "  (list [0 1 2 3] __i64vlist)))");

    /* Query with a float [1,0,0]: row 0 ([2,0,0]) is closest by L2. */
    ray_t* r = ray_eval_str(
        "(select {from: __i64docs nearest: (.emb.knn emb [1.0 0.0 0.0] 'l2) take: 1})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 1);
    ray_t* id_col = ray_table_get_col(r, ray_sym_intern("id", 2));
    TEST_ASSERT_NOT_NULL(id_col);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(id_col))[0], 0);
    ray_release(r);
    PASS();
}

/* exec_ann_rerank: empty source table — hits the src_rows==0 branch.
 * We need an empty table with an HNSW index built from the same embedding
 * shape, but the source table being passed to exec_ann_rerank has 0 rows. */
static test_result_t test_ann_rerank_empty_source(void) {
    /* Build an index from a small non-empty list so the index is valid,
     * then create a 0-row table (matching dim=3) for the select. */
    ray_eval_str("(set __ann_idx (.emb.hnsw.build "
                 "(list [1.0 0.0 0.0] [0.0 1.0 0.0] [0.0 0.0 1.0]) 'cosine 4 50))");

    /* Empty source: 0-row table with emb LIST column. */
    ray_eval_str(
        "(set __ann_empty (table [id emb] (list [] (list))))");

    ray_t* r = ray_eval_str(
        "(select {from: __ann_empty "
        "         nearest: (.emb.ann __ann_idx [1.0 0.0 0.0]) "
        "         take: 3})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 0);
    /* Source has 2 cols (id, emb); _dist not projected → schema unchanged. */
    TEST_ASSERT_EQ_I(ray_table_ncols(r), 2);
    ray_release(r);
    ray_eval_str("(.emb.hnsw.free __ann_idx)");
    PASS();
}

/* exec_ann_rerank: filter rejects all rows — hits accepted_count==0 branch. */
static test_result_t test_ann_rerank_filter_rejects_all(void) {
    ray_eval_str(
        "(set __afdocs (table [id score emb] "
        "  (list [0 1 2] "
        "        [0.1 0.2 0.3] "
        "        (list [1.0 0.0 0.0] [0.0 1.0 0.0] [0.0 0.0 1.0]))))");
    ray_eval_str("(set __af_idx (.emb.hnsw.build (at __afdocs 'emb) 'cosine 4 50))");

    /* Filter rejects every row (score > 100) → accepted_count = 0. */
    ray_t* r = ray_eval_str(
        "(select {from: __afdocs where: (> score 100.0) "
        "         nearest: (.emb.ann __af_idx [1.0 0.0 0.0]) "
        "         take: 3})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 0);
    /* Source has 3 cols (id, score, emb); _dist not projected. */
    TEST_ASSERT_EQ_I(ray_table_ncols(r), 3);
    ray_release(r);
    ray_eval_str("(.emb.hnsw.free __af_idx)");
    PASS();
}

/* exec_knn_rerank identity scan: non-numeric row triggers type error.
 * The identity scan (no filter) iterates all rows; if any element is
 * not a numeric vector, exec_knn_rerank returns a type error. */
static test_result_t test_knn_rerank_identity_scan_bad_row(void) {
    /* Build a LIST where one element is a BOOL vector (not numeric). */
    ray_t* vlist = ray_list_new(3);
    TEST_ASSERT_NOT_NULL(vlist);
    /* Good rows. */
    float r0[3] = {1.0f, 0.0f, 0.0f};
    float r1[3] = {0.0f, 1.0f, 0.0f};
    ray_t* v0 = ray_vec_from_raw(RAY_F32, r0, 3);
    ray_t* v1 = ray_vec_from_raw(RAY_F32, r1, 3);
    /* Bad row: BOOL vector — rr_is_numeric returns false. */
    uint8_t bdata[3] = {1, 0, 1};
    ray_t* vbad = ray_vec_from_raw(RAY_BOOL, bdata, 3);
    TEST_ASSERT_NOT_NULL(v0); TEST_ASSERT_NOT_NULL(v1); TEST_ASSERT_NOT_NULL(vbad);
    vlist = ray_list_append(vlist, v0); ray_release(v0);
    vlist = ray_list_append(vlist, v1); ray_release(v1);
    vlist = ray_list_append(vlist, vbad); ray_release(vbad);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("__badvlist", 10), vlist), RAY_OK);
    ray_release(vlist);

    ray_eval_str(
        "(set __baddocs (table [id emb] "
        "  (list [0 1 2] __badvlist)))");

    /* Identity scan (no where clause) — should hit the type error in the else branch. */
    ray_t* r = ray_eval_str(
        "(select {from: __baddocs nearest: (.emb.knn emb [1.0 0.0 0.0]) take: 3})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* exec_knn_rerank filtered scan: non-numeric row triggers type error.
 * The filtered scan (accepted rowid list) iterates selected rows;
 * if any accepted element is not a numeric vector, type error is returned. */
static test_result_t test_knn_rerank_filtered_scan_bad_row(void) {
    /* Build a LIST where the first row (which passes the filter) is bad. */
    ray_t* vlist2 = ray_list_new(3);
    TEST_ASSERT_NOT_NULL(vlist2);
    uint8_t bdata2[3] = {0, 1, 0};
    ray_t* vbad2 = ray_vec_from_raw(RAY_BOOL, bdata2, 3);
    float r1[3] = {0.0f, 1.0f, 0.0f};
    float r2[3] = {1.0f, 0.0f, 0.0f};
    ray_t* vg1 = ray_vec_from_raw(RAY_F32, r1, 3);
    ray_t* vg2 = ray_vec_from_raw(RAY_F32, r2, 3);
    TEST_ASSERT_NOT_NULL(vbad2); TEST_ASSERT_NOT_NULL(vg1); TEST_ASSERT_NOT_NULL(vg2);
    vlist2 = ray_list_append(vlist2, vbad2); ray_release(vbad2);
    vlist2 = ray_list_append(vlist2, vg1);  ray_release(vg1);
    vlist2 = ray_list_append(vlist2, vg2);  ray_release(vg2);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("__badvlist2", 11), vlist2), RAY_OK);
    ray_release(vlist2);

    /* score col: row 0 has score=1.0 (passes > 0.5), rows 1,2 have score=0.0. */
    ray_eval_str(
        "(set __baddocs2 (table [id score emb] "
        "  (list [0 1 2] [1.0 0.0 0.0] __badvlist2)))");

    /* Filter keeps row 0 (score > 0.5); row 0's emb is a BOOL vec → type error. */
    ray_t* r = ray_eval_str(
        "(select {from: __baddocs2 where: (> score 0.5) "
        "         nearest: (.emb.knn emb [1.0 0.0 0.0]) take: 2})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* gather_rows_with_dist: nullable column — hits src_has_nulls branch (lines 200-204).
 * Build a table with a nullable I64 id column (some nulls) and an emb LIST,
 * then run select nearest knn so gather_rows_with_dist encounters a column
 * with RAY_ATTR_HAS_NULLS set. */
static test_result_t test_knn_rerank_nullable_col_gather(void) {
    /* id col with a null at row 1: [0, 0N, 2, 3, 4] */
    ray_eval_str(
        "(set __nulldocs (table [id emb] "
        "  (list [0 0Nl 2 3 4] "
        "        (list [1.0 0.0 0.0] [0.0 1.0 0.0] [0.0 0.0 1.0] "
        "              [1.0 1.0 0.0] [1.0 0.0 1.0]))))");

    /* Verify the id column actually has nulls (sanity check). */
    ray_t* tbl = ray_env_get(ray_sym_intern("__nulldocs", 10));
    TEST_ASSERT_NOT_NULL(tbl);
    ray_t* id_col = ray_table_get_col(tbl, ray_sym_intern("id", 2));
    TEST_ASSERT_NOT_NULL(id_col);
    TEST_ASSERT_TRUE((id_col->attrs & RAY_ATTR_HAS_NULLS) != 0);

    /* KNN query toward [0,1,0] (row 1 — the null row) — it must be selected.
     * This forces ray_vec_set_null to be called in gather_rows_with_dist. */
    ray_t* r = ray_eval_str(
        "(select {from: __nulldocs nearest: (.emb.knn emb [0.0 1.0 0.0] 'l2) take: 3})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 3);
    /* Check that row 1 (the null-id row) is included in the results. */
    ray_t* id_col2 = ray_table_get_col(r, ray_sym_intern("id", 2));
    TEST_ASSERT_NOT_NULL(id_col2);
    /* At least one result should be null (the id for the nearest row). */
    bool found_null = false;
    for (int64_t i = 0; i < ray_table_nrows(r); i++) {
        if (ray_vec_is_null(id_col2, i)) { found_null = true; break; }
    }
    TEST_ASSERT_TRUE(found_null);
    ray_release(r);
    PASS();
}

/* rr_row_dist cosine with zero denom — hits the `denom <= 0.0` false branch.
 * A zero query vector has q_norm=0, making denom=0*anything=0 → sim=0.0. */
static test_result_t test_knn_rerank_zero_query_cosine(void) {
    build_docs();
    /* Zero query vector: q_norm=0 → denom=0 in cosine distance → sim=0. */
    ray_t* r = ray_eval_str(
        "(select {from: __docs nearest: (.emb.knn emb [0.0 0.0 0.0] 'cosine) take: 3})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    /* All rows get distance 1.0 (1 - 0.0 = 1.0); any 3 rows are valid. */
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 3);
    ray_release(r);
    PASS();
}

/* rr_heap_insert: right-child wins in the percolate-down loop.
 * With k=3 and vectors at distances [3.0, 2.0, 2.5, 1.0] (L2 from origin),
 * inserting 1.0 replaces the root (3.0); left child is 2.0, right child is 2.5
 * → right child wins (best=r), covering line 303's true branch. */
static test_result_t test_knn_rerank_heap_right_child(void) {
    /* Vectors at L2 distances from [0,0]: [3,0]=3.0, [2,0]=2.0, [2.5,0]=2.5, [1,0]=1.0. */
    ray_eval_str(
        "(set __heapdocs (table [id emb] "
        "  (list [0 1 2 3] "
        "        (list [3.0 0.0] [2.0 0.0] [2.5 0.0] [1.0 0.0]))))");

    /* Take top-3 nearest to [0,0] by L2 → heap fill order triggers right-child win. */
    ray_t* r = ray_eval_str(
        "(select {from: __heapdocs nearest: (.emb.knn emb [0.0 0.0] 'l2) take: 3})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 3);
    /* Closest 3 by ascending distance: id=3 (d=1.0), id=1 (d=2.0), id=2 (d=2.5). */
    ray_t* id_col = ray_table_get_col(r, ray_sym_intern("id", 2));
    TEST_ASSERT_NOT_NULL(id_col);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(id_col))[0], 3);
    ray_release(r);
    PASS();
}

/* exec_knn_rerank F64 source vectors — hits the RAY_F64 arm in rr_at_f64. */
static test_result_t test_knn_f64_source_vecs(void) {
    const int N = 3, D = 3;
    ray_t* vlist = ray_list_new(N);
    TEST_ASSERT_NOT_NULL(vlist);
    double rows[3][3] = {{1.0,0.0,0.0},{0.0,1.0,0.0},{0.0,0.0,1.0}};
    for (int i = 0; i < N; i++) {
        ray_t* v = ray_vec_from_raw(RAY_F64, rows[i], D);
        TEST_ASSERT_NOT_NULL(v);
        vlist = ray_list_append(vlist, v);
        ray_release(v);
    }
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("__f64vlist", 10), vlist), RAY_OK);
    ray_release(vlist);

    ray_eval_str(
        "(set __f64docs (table [id emb] "
        "  (list [0 1 2] __f64vlist)))");

    ray_t* r = ray_eval_str(
        "(select {from: __f64docs nearest: (.emb.knn emb [1.0 0.0 0.0] 'cosine) take: 1})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 1);
    ray_t* id_col = ray_table_get_col(r, ray_sym_intern("id", 2));
    TEST_ASSERT_NOT_NULL(id_col);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(id_col))[0], 0);
    ray_release(r);
    PASS();
}

/* ============ Branch-coverage tests (S8) ============ */

/* vec_binary_metric NULL-arg guards: !a and !b. */
static test_result_t test_cos_dist_null_args(void) {
    /* NULL first arg → type error. */
    ray_t* r = ray_cos_dist_fn(NULL, NULL);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    /* NULL only first arg. */
    float f[2] = {1.0f, 0.0f};
    ray_t* v = ray_vec_from_raw(RAY_F32, f, 2);
    TEST_ASSERT_NOT_NULL(v);
    r = ray_cos_dist_fn(NULL, v);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    r = ray_cos_dist_fn(v, NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(v);

    /* Same for .emb.l2-dist and .emb.inner-prod. */
    r = ray_l2_dist_fn(NULL, NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    r = ray_inner_prod_fn(NULL, NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* ray_norm_fn with NULL input → type error. */
static test_result_t test_norm_null(void) {
    ray_t* r = ray_norm_fn(NULL);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* ray_knn_fn direct C-API: rank errors (too few / too many args). */
static test_result_t test_knn_rank_errors(void) {
    float f[3] = {1.0f, 0.0f, 0.0f};
    ray_t* v = ray_vec_from_raw(RAY_F32, f, 3);
    TEST_ASSERT_NOT_NULL(v);
    ray_t* col = ray_list_new(1);
    col = ray_list_append(col, v);

    /* Too few: n=2 (need 3-4). */
    ray_t* args2[2] = { col, v };
    ray_t* r = ray_knn_fn(args2, 2);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    /* Too many: n=5 (max 4). */
    ray_t* katom = make_i64(1);
    ray_t* args5[5] = { col, v, katom, NULL, NULL };
    r = ray_knn_fn(args5, 5);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    ray_release(v);
    ray_release(col);
    ray_release(katom);
    PASS();
}

/* ray_knn_fn: col is NULL or not a list → type error. */
static test_result_t test_knn_col_type_errors(void) {
    float f[3] = {1.0f, 0.0f, 0.0f};
    ray_t* v = ray_vec_from_raw(RAY_F32, f, 3);
    ray_t* katom = make_i64(1);

    /* col is NULL. */
    ray_t* args_null[3] = { NULL, v, katom };
    ray_t* r = ray_knn_fn(args_null, 3);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    /* col is not a list (a scalar). */
    ray_t* scalar = make_i64(42);
    ray_t* args_scalar[3] = { scalar, v, katom };
    r = ray_knn_fn(args_scalar, 3);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    ray_release(v);
    ray_release(katom);
    ray_release(scalar);
    PASS();
}

/* ray_knn_fn: query not numeric → type error. */
static test_result_t test_knn_query_type_error(void) {
    float f[3] = {1.0f, 0.0f, 0.0f};
    ray_t* v = ray_vec_from_raw(RAY_F32, f, 3);
    ray_t* col = ray_list_new(1);
    col = ray_list_append(col, v);
    ray_t* katom = make_i64(1);

    /* query is a scalar, not a vec. */
    ray_t* bad_query = make_i64(5);
    ray_t* args[3] = { col, bad_query, katom };
    ray_t* r = ray_knn_fn(args, 3);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    ray_release(v);
    ray_release(col);
    ray_release(katom);
    ray_release(bad_query);
    PASS();
}

/* ray_knn_fn: k atom is not int → type error. */
static test_result_t test_knn_k_type_error(void) {
    float f[3] = {1.0f, 0.0f, 0.0f};
    ray_t* v = ray_vec_from_raw(RAY_F32, f, 3);
    ray_t* col = ray_list_new(1);
    col = ray_list_append(col, v);

    /* k is a float, not int. */
    ray_t* kfloat = make_f64(1.5);
    ray_t* args[3] = { col, v, kfloat };
    ray_t* r = ray_knn_fn(args, 3);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    ray_release(v);
    ray_release(col);
    ray_release(kfloat);
    PASS();
}

/* ray_hnsw_build_fn direct C-API: rank errors. */
static test_result_t test_hnsw_build_rank_errors(void) {
    /* n=0: too few. */
    ray_t* r = ray_hnsw_build_fn(NULL, 0);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    /* n=5: too many. */
    ray_t* args[5] = { NULL, NULL, NULL, NULL, NULL };
    r = ray_hnsw_build_fn(args, 5);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* ray_hnsw_build_fn: col is NULL → type error. */
static test_result_t test_hnsw_build_col_null(void) {
    ray_t* args[1] = { NULL };
    ray_t* r = ray_hnsw_build_fn(args, 1);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* ray_ann_fn rank errors. */
static test_result_t test_ann_rank_errors(void) {
    ray_t* r = ray_ann_fn(NULL, 2);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_t* args[5] = { NULL, NULL, NULL, NULL, NULL };
    r = ray_ann_fn(args, 5);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* ray_ann_fn: handle is not HNSW → type error. */
static test_result_t test_ann_handle_type_error(void) {
    ray_t* bad = make_i64(42);
    float f[3] = {1.0f, 0.0f, 0.0f};
    ray_t* v = ray_vec_from_raw(RAY_F32, f, 3);
    ray_t* katom = make_i64(1);
    ray_t* args[3] = { bad, v, katom };
    ray_t* r = ray_ann_fn(args, 3);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(bad);
    ray_release(v);
    ray_release(katom);
    PASS();
}

/* ray_ann_fn: query not numeric → type error. */
static test_result_t test_ann_query_type_error(void) {
    /* Build a real index to get past the handle check. */
    float vecs[3 * 3] = {
        1.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 1.0f,
    };
    ray_t* col = ray_list_new(3);
    for (int i = 0; i < 3; i++) {
        ray_t* v = ray_vec_from_raw(RAY_F32, vecs + i * 3, 3);
        col = ray_list_append(col, v);
        ray_release(v);
    }
    ray_t* build_args[2];
    build_args[0] = col;
    int64_t cos_sym = ray_sym_intern("l2", 2);
    ray_t* metric_atom = ray_sym(cos_sym);
    build_args[1] = metric_atom;
    ray_t* handle = ray_hnsw_build_fn(build_args, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(handle));

    /* Query with a non-numeric (scalar I64). */
    ray_t* bad_query = make_i64(42);
    ray_t* katom = make_i64(1);
    ray_t* ann_args[3] = { handle, bad_query, katom };
    ray_t* r = ray_ann_fn(ann_args, 3);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    /* Query with wrong dimension. */
    float f2[2] = {1.0f, 0.0f};
    ray_t* short_v = ray_vec_from_raw(RAY_F32, f2, 2);
    ann_args[1] = short_v;
    r = ray_ann_fn(ann_args, 3);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    /* k is not int → type error. */
    float f3[3] = {1.0f, 0.0f, 0.0f};
    ray_t* good_q = ray_vec_from_raw(RAY_F32, f3, 3);
    ray_t* kfloat = make_f64(1.5);
    ray_t* ann_args2[3] = { handle, good_q, kfloat };
    r = ray_ann_fn(ann_args2, 3);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    /* k <= 0 → domain error. */
    ray_t* k0 = make_i64(0);
    ray_t* ann_args3[3] = { handle, good_q, k0 };
    r = ray_ann_fn(ann_args3, 3);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    ray_hnsw_free_fn(handle);
    ray_release(col);
    ray_release(metric_atom);
    ray_release(handle);
    ray_release(bad_query);
    ray_release(katom);
    ray_release(short_v);
    ray_release(good_q);
    ray_release(kfloat);
    ray_release(k0);
    PASS();
}

/* ray_hnsw_free_fn: non-handle → type error. */
static test_result_t test_hnsw_free_type_errors(void) {
    ray_t* r = ray_hnsw_free_fn(NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_t* s = make_i64(42);
    r = ray_hnsw_free_fn(s);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(s);
    PASS();
}

/* ray_hnsw_save_fn: various error paths. */
static test_result_t test_hnsw_save_type_errors(void) {
    /* NULL handle → type error. */
    ray_t* path = ray_eval_str("\"some_path\"");
    ray_t* r = ray_hnsw_save_fn(path, NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    /* Non-handle → type error. */
    ray_t* scalar = make_i64(42);
    r = ray_hnsw_save_fn(path, scalar);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    /* Valid handle, NULL path → type error. */
    float vecs[3] = {1.0f, 0.0f, 0.0f};
    ray_t* col = ray_list_new(1);
    ray_t* v = ray_vec_from_raw(RAY_F32, vecs, 3);
    col = ray_list_append(col, v);
    ray_t* build_args[1] = { col };
    ray_t* handle = ray_hnsw_build_fn(build_args, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(handle));

    r = ray_hnsw_save_fn(NULL, handle);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    /* Valid handle, non-string path → type error. */
    r = ray_hnsw_save_fn(scalar, handle);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    ray_hnsw_free_fn(handle);
    ray_release(v);
    ray_release(col);
    ray_release(handle);
    ray_release(path);
    ray_release(scalar);
    PASS();
}

/* ray_hnsw_load_fn: various error paths. */
static test_result_t test_hnsw_load_type_errors(void) {
    /* NULL → type error. */
    ray_t* r = ray_hnsw_load_fn(NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    /* Non-string → type error. */
    ray_t* scalar = make_i64(42);
    r = ray_hnsw_load_fn(scalar);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(scalar);

    ray_t* missing = ray_str("/tmp/ray_hnsw_missing_index_error_detail", 40);
    TEST_ASSERT_NOT_NULL(missing);
    r = ray_hnsw_load_fn(missing);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    const char* msg = ray_error_msg();
    TEST_ASSERT_NOT_NULL(msg);
    TEST_ASSERT_TRUE(strstr(msg, "rebuild it") != NULL);
    ray_error_free(r);
    ray_release(missing);
    PASS();
}

/* ray_hnsw_info_fn: non-handle → type error. */
static test_result_t test_hnsw_info_type_errors(void) {
    ray_t* r = ray_hnsw_info_fn(NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_t* scalar = make_i64(42);
    r = ray_hnsw_info_fn(scalar);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(scalar);
    PASS();
}

/* knn with k as I32 and I16 atoms (atom_to_i64 non-I64 branches). */
static test_result_t test_knn_k_i32_i16(void) {
    /* Build col via eval. */
    ray_eval_str("(set __k_test_col (list [1.0 0.0 0.0] [0.0 1.0 0.0] [0.0 0.0 1.0]))");
    /* k as I32 (1i suffix). */
    TEST_ASSERT_EQ_I(eval_i64("(first (at (.emb.knn __k_test_col [1.0 0.0 0.0] 1i 'l2) '_rowid))"), 0);
    /* k as I16 (1h suffix). */
    TEST_ASSERT_EQ_I(eval_i64("(first (at (.emb.knn __k_test_col [1.0 0.0 0.0] 1h 'l2) '_rowid))"), 0);
    PASS();
}

/* .emb.hnsw.build with I32/I64/F64 source vecs (rayvec_to_floats non-F32 path). */
static test_result_t test_hnsw_build_non_f32_source(void) {
    /* F64 vectors → rayvec_to_floats takes the loop path. */
    double f64_vecs[3][3] = {{1.0,0.0,0.0},{0.0,1.0,0.0},{0.0,0.0,1.0}};
    ray_t* col = ray_list_new(3);
    for (int i = 0; i < 3; i++) {
        ray_t* v = ray_vec_from_raw(RAY_F64, f64_vecs[i], 3);
        TEST_ASSERT_NOT_NULL(v);
        col = ray_list_append(col, v);
        ray_release(v);
    }
    ray_t* build_args[1] = { col };
    ray_t* handle = ray_hnsw_build_fn(build_args, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(handle));
    ray_hnsw_free_fn(handle);
    ray_release(handle);
    ray_release(col);

    /* I32 vectors. */
    int32_t i32_vecs[3][3] = {{1,0,0},{0,1,0},{0,0,1}};
    col = ray_list_new(3);
    for (int i = 0; i < 3; i++) {
        ray_t* v = ray_vec_from_raw(RAY_I32, i32_vecs[i], 3);
        TEST_ASSERT_NOT_NULL(v);
        col = ray_list_append(col, v);
        ray_release(v);
    }
    build_args[0] = col;
    handle = ray_hnsw_build_fn(build_args, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(handle));
    ray_hnsw_free_fn(handle);
    ray_release(handle);
    ray_release(col);

    /* I64 vectors. */
    int64_t i64_vecs[3][3] = {{1,0,0},{0,1,0},{0,0,1}};
    col = ray_list_new(3);
    for (int i = 0; i < 3; i++) {
        ray_t* v = ray_vec_from_raw(RAY_I64, i64_vecs[i], 3);
        TEST_ASSERT_NOT_NULL(v);
        col = ray_list_append(col, v);
        ray_release(v);
    }
    build_args[0] = col;
    handle = ray_hnsw_build_fn(build_args, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(handle));
    ray_hnsw_free_fn(handle);
    ray_release(handle);
    ray_release(col);
    PASS();
}

/* .emb.hnsw.build M out-of-range defaults: M=0 and M=999. */
static test_result_t test_hnsw_build_m_out_of_range(void) {
    float vecs[3 * 3] = {
        1.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 1.0f,
    };
    ray_t* col = ray_list_new(3);
    for (int i = 0; i < 3; i++) {
        ray_t* v = ray_vec_from_raw(RAY_F32, vecs + i * 3, 3);
        col = ray_list_append(col, v);
        ray_release(v);
    }
    int64_t l2_sym = ray_sym_intern("l2", 2);
    ray_t* metric_atom = ray_sym(l2_sym);

    /* M=0 → out-of-range, keeps default. */
    ray_t* m0 = make_i64(0);
    ray_t* args3[3] = { col, metric_atom, m0 };
    ray_t* h = ray_hnsw_build_fn(args3, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(h));
    ray_hnsw_free_fn(h);
    ray_release(h);

    /* M=999 → out-of-range (> 512), keeps default. */
    ray_t* m999 = make_i64(999);
    args3[2] = m999;
    h = ray_hnsw_build_fn(args3, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(h));
    ray_hnsw_free_fn(h);
    ray_release(h);

    /* M is not int → type error. */
    ray_t* mfloat = make_f64(8.0);
    args3[2] = mfloat;
    ray_t* r = ray_hnsw_build_fn(args3, 3);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    ray_release(col);
    ray_release(metric_atom);
    ray_release(m0);
    ray_release(m999);
    ray_release(mfloat);
    PASS();
}

/* .emb.hnsw.build ef_c out-of-range defaults: ef_c=0 and ef_c=9999. */
static test_result_t test_hnsw_build_efc_out_of_range(void) {
    float vecs[3 * 3] = {
        1.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 1.0f,
    };
    ray_t* col = ray_list_new(3);
    for (int i = 0; i < 3; i++) {
        ray_t* v = ray_vec_from_raw(RAY_F32, vecs + i * 3, 3);
        col = ray_list_append(col, v);
        ray_release(v);
    }
    int64_t l2_sym = ray_sym_intern("l2", 2);
    ray_t* metric_atom = ray_sym(l2_sym);
    ray_t* m8 = make_i64(8);

    /* ef_c=0 → out-of-range. */
    ray_t* ef0 = make_i64(0);
    ray_t* args4[4] = { col, metric_atom, m8, ef0 };
    ray_t* h = ray_hnsw_build_fn(args4, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(h));
    ray_hnsw_free_fn(h);
    ray_release(h);

    /* ef_c=9999 → out-of-range (> 4096). */
    ray_t* ef9999 = make_i64(9999);
    args4[3] = ef9999;
    h = ray_hnsw_build_fn(args4, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(h));
    ray_hnsw_free_fn(h);
    ray_release(h);

    /* ef_c is not int → type error. */
    ray_t* effloat = make_f64(50.0);
    args4[3] = effloat;
    ray_t* r = ray_hnsw_build_fn(args4, 4);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));

    ray_release(col);
    ray_release(metric_atom);
    ray_release(m8);
    ray_release(ef0);
    ray_release(ef9999);
    ray_release(effloat);
    PASS();
}

/* list_vec_validate return 3: mixed-dimension vectors in LIST. */
static test_result_t test_list_validate_dim_mismatch(void) {
    /* Build LIST with dim-mismatch: [1,0,0] and [1,0]. */
    ray_t* r = ray_eval_str("(.emb.cos-dist (list [1.0 0.0 0.0] [1.0 0.0]) [1.0 0.0 0.0])");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    /* Same for knn. */
    r = ray_eval_str("(.emb.knn (list [1.0 0.0 0.0] [1.0 0.0]) [1.0 0.0 0.0] 1)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    /* Same for .emb.hnsw.build. */
    r = ray_eval_str("(.emb.hnsw.build (list [1.0 0.0 0.0] [1.0 0.0]))");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* list_vec_validate return 2: first element non-numeric. */
static test_result_t test_list_validate_first_bad(void) {
    ray_t* r = ray_eval_str("(.emb.cos-dist (list (as 'BOOL [true false]) [1.0 0.0]) [1.0 0.0])");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    /* norm on list with bad first element. */
    r = ray_eval_str("(norm (list (as 'BOOL [true false]) [1.0 0.0]))");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* knn empty column with zero-dim query → empty result table. */
static test_result_t test_knn_empty_column(void) {
    ray_t* r = ray_eval_str("(count (.emb.knn (list) (as 'F64 []) 1))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    PASS();
}

/* .emb.cos-dist with zero-denom: zero row vector → denom == 0, sim=0, dist=1. */
static test_result_t test_cos_dist_zero_denom(void) {
    /* Zero row vector. */
    TEST_ASSERT_EQ_F(eval_f64("(.emb.cos-dist [0.0 0.0] [1.0 0.0])"), 1.0, 1e-6);
    /* Both zero vectors. */
    TEST_ASSERT_EQ_F(eval_f64("(.emb.cos-dist [0.0 0.0] [0.0 0.0])"), 1.0, 1e-6);
    /* LIST with zero row. */
    TEST_ASSERT_EQ_F(eval_f64("(at (.emb.cos-dist (list [0.0 0.0] [1.0 0.0]) [1.0 0.0]) 0)"), 1.0, 1e-6);
    PASS();
}

/* knn with IP metric: row_score dispatches through RAY_HNSW_IP → negated dot. */
static test_result_t test_knn_ip_negated_distance(void) {
    double d = eval_f64("(first (at (.emb.knn (list [1.0 0.0 0.0] [0.0 1.0 0.0]) [1.0 0.0 0.0] 1 'ip) '_dist))");
    TEST_ASSERT_EQ_F(d, -1.0, 1e-6);
    PASS();
}

/* vec_binary_metric scalar path: a->len <= 0 → length error. */
static test_result_t test_metric_scalar_empty_vec(void) {
    ray_t* r = ray_eval_str("(.emb.cos-dist (as 'F32 []) (as 'F32 []))");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    r = ray_eval_str("(.emb.l2-dist (as 'F32 []) (as 'F32 []))");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    r = ray_eval_str("(.emb.inner-prod (as 'F32 []) (as 'F32 []))");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* .emb.hnsw.build on empty list → dim <= 0 → length error. */
static test_result_t test_hnsw_build_empty_list(void) {
    ray_t* r = ray_eval_str("(.emb.hnsw.build (list))");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    PASS();
}

/* knn: k > nrows clamping and insertion sort on ascending output. */
static test_result_t test_knn_k_clamp_and_sort(void) {
    /* 3 rows, k=100 → clamped to 3. */
    TEST_ASSERT_EQ_I(eval_i64("(count (.emb.knn (list [1.0 0.0] [0.0 1.0] [1.0 1.0]) [1.0 0.0] 100 'l2))"), 3);
    /* Verify ascending sort. */
    double d0 = eval_f64("(first (at (.emb.knn (list [5.0 0.0] [3.0 0.0] [1.0 0.0]) [0.0 0.0] 3 'l2) '_dist))");
    double d2 = eval_f64("(last (at (.emb.knn (list [5.0 0.0] [3.0 0.0] [1.0 0.0]) [0.0 0.0] 3 'l2) '_dist))");
    TEST_ASSERT_EQ_F(d0, 1.0, 1e-6);
    TEST_ASSERT_EQ_F(d2, 5.0, 1e-6);
    PASS();
}

/* ann: ef_s out-of-range keeps computed ef. */
static test_result_t test_ann_efs_out_of_range(void) {
    ray_eval_str("(set __efs_idx (.emb.hnsw.build (list [1.0 0.0 0.0] [0.0 1.0 0.0] [0.0 0.0 1.0]) 'l2))");
    /* ef_s=0 → keeps default. */
    TEST_ASSERT_EQ_I(eval_i64("(count (.emb.ann __efs_idx [1.0 0.0 0.0] 2 0))"), 2);
    /* ef_s=9999 → v > 4096, keeps computed ef. */
    TEST_ASSERT_EQ_I(eval_i64("(count (.emb.ann __efs_idx [1.0 0.0 0.0] 2 9999))"), 2);
    /* ef_s as non-int → type error. */
    ray_t* r = ray_eval_str("(.emb.ann __efs_idx [1.0 0.0 0.0] 2 1.5)");
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_eval_str("(.emb.hnsw.free __efs_idx)");
    PASS();
}

/* .emb.hnsw.info for each metric to cover the switch. */
static test_result_t test_hnsw_info_all_metrics(void) {
    /* Cosine → "cosine" */
    ray_eval_str("(set __info_cos (.emb.hnsw.build (list [1.0 0.0 0.0] [0.0 1.0 0.0]) 'cosine))");
    ray_t* r = ray_eval_str("(== (at (.emb.hnsw.info __info_cos) 'metric) 'cosine)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_U(r->b8, 1);
    ray_release(r);
    ray_eval_str("(.emb.hnsw.free __info_cos)");

    /* L2 → "l2" */
    ray_eval_str("(set __info_l2 (.emb.hnsw.build (list [1.0 0.0 0.0] [0.0 1.0 0.0]) 'l2))");
    r = ray_eval_str("(== (at (.emb.hnsw.info __info_l2) 'metric) 'l2)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_U(r->b8, 1);
    ray_release(r);
    ray_eval_str("(.emb.hnsw.free __info_l2)");

    /* IP → "ip" */
    ray_eval_str("(set __info_ip (.emb.hnsw.build (list [1.0 0.0 0.0] [0.0 1.0 0.0]) 'ip))");
    r = ray_eval_str("(== (at (.emb.hnsw.info __info_ip) 'metric) 'ip)");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_U(r->b8, 1);
    ray_release(r);
    ray_eval_str("(.emb.hnsw.free __info_ip)");
    PASS();
}

/* knn heap sift patterns: exercises both heap-up break and sift-down paths
 * with a variety of k values and distance orderings. */
static test_result_t test_knn_heap_patterns(void) {
    /* 6 rows at distances 6,5,4,3,2,1 from origin. k=3.
     * First 3 fill heap: [6,5,4] (max-heap root=6).
     * Row 3 (d=3): 3 < 6 → replace root, sift-down.
     * Row 4 (d=2): 2 < 5 (new root after sift) → replace, sift-down.
     * Row 5 (d=1): 1 < 4 (new root) → replace, sift-down.
     * Final sorted: 1,2,3. */
    TEST_ASSERT_EQ_F(eval_f64("(first (at (.emb.knn (list [6.0 0.0] [5.0 0.0] [4.0 0.0] [3.0 0.0] [2.0 0.0] [1.0 0.0]) [0.0 0.0] 3 'l2) '_dist))"), 1.0, 1e-6);
    TEST_ASSERT_EQ_F(eval_f64("(last  (at (.emb.knn (list [6.0 0.0] [5.0 0.0] [4.0 0.0] [3.0 0.0] [2.0 0.0] [1.0 0.0]) [0.0 0.0] 3 'l2) '_dist))"), 3.0, 1e-6);

    /* k=1: first entry fills, subsequent replacements exercise sift-down
     * in the degenerate single-element heap (best == j, breaks immediately). */
    TEST_ASSERT_EQ_F(eval_f64("(first (at (.emb.knn (list [6.0 0.0] [5.0 0.0] [1.0 0.0]) [0.0 0.0] 1 'l2) '_dist))"), 1.0, 1e-6);

    /* All ties: heap fills but no replacements needed (d >= heap[0].d fails). */
    TEST_ASSERT_EQ_F(eval_f64("(first (at (.emb.knn (list [1.0 0.0] [0.0 1.0] [-1.0 0.0] [0.0 -1.0]) [0.0 0.0] 4 'l2) '_dist))"), 1.0, 1e-6);
    PASS();
}

/* A missing distance (a row with a null coordinate) ranks after every
 * distance there is, at any number of workers, in each worker's heap and in
 * the merge of them (#3346).  30000 rows [30000-i 0 0 0], row 29078 null:
 * the three nearest to zero are the last three rows, and the whole order is
 * the distances sorted with the missing one last; nearest: with and without
 * a filter agrees.  On the base, eight workers answered [29080 29079 29077]. */
static int64_t knn_missing_i64(const char* expr) {
    /* not eval_i64: its failure jumps out past the pool's restore */
    ray_t* r = ray_eval_str(expr);
    if (!r || RAY_IS_ERR(r) || r->type != -RAY_I64) {
        if (r && RAY_IS_ERR(r)) ray_error_free(r);
        else if (r) ray_release(r);
        return INT64_MIN;
    }
    int64_t v = r->i64;
    ray_release(r);
    return v;
}

static const char* knn_missing_check(void) {
    if (knn_missing_i64("(sum (== (at (.emb.knn V Z 3 'l2) '_rowid) [29999 29998 29997]))") != 3)
        return "l2 k=3 is not [29999 29998 29997]";
    if (knn_missing_i64("(sum (== (at (.emb.knn V Z 30000 'l2) '_rowid) ORD))") != 30000)
        return "l2 k=30000 is not the finite-first sort of .emb.l2-dist";
    if (knn_missing_i64("(sum (nil? (at (.emb.knn V Z 30000 'l2) '_dist)))") != 1)
        return "l2 _dist does not hold exactly one 0Nf";
    if (knn_missing_i64("(last (at (.emb.knn V Z 30000 'cosine) '_rowid))") != 29078)
        return "cosine: the missing row is not last";
    if (knn_missing_i64("(sum (== (at (.emb.knn V Z 3 'ip) '_rowid) [0 1 2]))") != 3)
        return "ip k=3 is not [0 1 2]";
    if (knn_missing_i64("(sum (== (at (select {from: TV nearest: (.emb.knn vec Z 'l2) take: 3}) 'id) [29999 29998 29997]))") != 3)
        return "nearest: k=3 is not [29999 29998 29997]";
    if (knn_missing_i64("(sum (== (at (select {from: TV where: (> id 28000) nearest: (.emb.knn vec Z 'l2) take: 2000}) 'id) "
                        "(at ORD (where (> ORD 28000)))))") != 1999)
        return "filtered nearest: is not the finite-first sort";
    return NULL;
}

static test_result_t test_knn_missing_any_workers(void) {
    ray_t* r = ray_eval_str(
        "(do (set V (map (fn [i] (if (== i 29078) [0Nf 0.0 0.0 0.0] (as 'F64 (concat (- 30000 i) [0 0 0])))) (til 30000)))"
        "    (set Z [0.0 0.0 0.0 0.0])"
        "    (set D (.emb.l2-dist V Z))"
        "    (set F (where (not (nil? D))))"
        "    (set ORD (concat (at F (iasc (at D F))) (where (nil? D))))"
        "    (set TV (table [id vec] (list (til 30000) V))) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    ray_pool_t* p = ray_pool_get();
    uint32_t cores = p ? ray_pool_total_workers(p) : 1;
    static const uint32_t totals[] = { 1, 2, 3, 4, 8 };
    const char* bad = NULL;
    uint32_t at = 0;
    for (size_t i = 0; i < sizeof totals / sizeof totals[0] && !bad; i++) {
        ray_pool_destroy();
        at = totals[i];
        if (ray_pool_init_total(at) != RAY_OK) bad = "no pool of that size";
        else bad = knn_missing_check();
    }
    /* the tests after it in this process get the pool they had */
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(cores), RAY_OK);
    if (bad) FAILF("%u workers: %s", (unsigned)at, bad);
    PASS();
}

/* Once a worker's heap is full, a row strictly farther than its worst is
 * skipped before its key is made; a tie still goes on to the row compare,
 * and a missing distance still gets its key (#3346).  The candidate rows are
 * given out of order, so a later row may be an earlier one: of equal
 * distances the lowest row wins whatever the order they come in, and a
 * missing distance (NaN, or -Inf from an overflowing inner product) never
 * displaces a distance there is. */
static test_result_t test_knn_full_heap_ties(void) {
    ray_t* col = ray_eval_str(
        "(list [1.0 0.0] [1.0 0.0] [1.0 0.0] [1.0 0.0] [1.0 0.0] [0Nf 0.0] [1.0 0.0] [1.0 0.0] [1.0 0.0] [1.0 0.0])");
    TEST_ASSERT_TRUE(col && !RAY_IS_ERR(col));
    const float q[2] = { 0.0f, 0.0f };
    static const int64_t only[] = { 9, 7, 5, 8, 6, 4, 3, 2, 1, 0 };
    int64_t ids[10];
    double ds[10];
    int64_t got = ray_emb_knn_scan(col, NULL, 0, only, 10, q, 2, RAY_HNSW_L2, 3, ids, ds, NULL);
    int ok = got == 3 && ids[0] == 0 && ids[1] == 1 && ids[2] == 2 && ds[0] == 1.0 && ds[2] == 1.0;
    /* k = n: every row, the missing one last */
    int64_t all = ray_emb_knn_scan(col, NULL, 0, only, 10, q, 2, RAY_HNSW_L2, 10, ids, ds, NULL);
    int ok_all = all == 10 && ids[0] == 0 && ids[8] == 9 && ids[9] == 5 && ds[9] != ds[9];
    ray_release(col);
    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_TRUE(ok_all);

    /* A heap full of missing distances, then -Inf ones: the earlier rows. */
    col = ray_eval_str("(list [1e300 1e300] [0Nf 0.0] [1e300 1e300] [0Nf 0.0])");
    TEST_ASSERT_TRUE(col && !RAY_IS_ERR(col));
    const float qi[2] = { 1e30f, 1e30f };
    static const int64_t only4[] = { 3, 1, 2, 0 };
    got = ray_emb_knn_scan(col, NULL, 0, only4, 4, qi, 2, RAY_HNSW_IP, 2, ids, ds, NULL);
    ok = got == 2 && ids[0] == 0 && ids[1] == 1 && ds[0] != ds[0] && ds[1] != ds[1];
    ray_release(col);
    TEST_ASSERT_TRUE(ok);
    PASS();
}

/* ============ Suite table ============ */

#ifdef DEBUG
#include "lang/parse.h"
/* One query under an allocation failure: the nth allocation of its
 * evaluation fails, for every n it reaches; of the text, parse included,
 * when `text` (a lambda literal compiles into the parsed tree it is in, so
 * a tree kept across runs keeps its first compile).  Each run answers the unfailed
 * answer or `oom`, keeping nothing either way.  The oom count, or -1. */
static int leftover_sweep_one(const char* q, bool text) {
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

/* Allocation failures the tree-wide grep of #1854 found outside its two
 * groups (#1865): loading a model (whose limits dict held a failed atom, read
 * as `domain`), compiling a lambda (whose symbol walk kept its failed
 * vector's error) and a select by a computed key (whose clause keys were
 * dropped or kept as errors).  Each answers the answer or `oom`, keeping
 * nothing. */
static test_result_t test_leftover_alloc_fail(void) {
    ray_t* t = ray_eval_str("(set T64 (table [k v] (list (% (til 60) 7) (% (til 60) 11))))");
    TEST_ASSERT(t && !RAY_IS_ERR(t), "setup");
    ray_release(t);
    static const struct { const char* q; bool text; } qs[] = {
        { "(.emb.model.info (.emb.model.get \"test/data/emb/tiny\"))", false },
        { "(fold-while (fn [a] (< a 10)) + 0 [1 2 3 4 5])", true },
        { "(select {c: (count (distinct v)) from: T64 by: (% k 3)})", false },
    };
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++)
        TEST_ASSERT_FMT(leftover_sweep_one(qs[i].q, qs[i].text) > 0, "%s: an allocation failure answered other than the answer or oom keeping nothing", qs[i].q);
    ray_t* z = ray_eval_str("(set T64 0)");
    if (z && !RAY_IS_ERR(z)) ray_release(z);
    PASS();
}
#endif

const test_entry_t embedding_entries[] = {
    { "embedding/cos_dist_scalar", test_cos_dist_scalar, emb_setup, emb_teardown },
    { "embedding/l2_dist_scalar", test_l2_dist_scalar, emb_setup, emb_teardown },
    { "embedding/inner_prod_scalar", test_inner_prod_scalar, emb_setup, emb_teardown },
    { "embedding/norm_scalar", test_norm_scalar, emb_setup, emb_teardown },
    { "embedding/metric_length_err", test_metric_length_mismatch, emb_setup, emb_teardown },
    { "embedding/metric_type_err", test_metric_type_error, emb_setup, emb_teardown },
    { "embedding/cos_dist_list", test_cos_dist_list, emb_setup, emb_teardown },
    { "embedding/l2_dist_list", test_l2_dist_list, emb_setup, emb_teardown },
    { "embedding/inner_prod_list", test_inner_prod_list, emb_setup, emb_teardown },
    { "embedding/norm_list", test_norm_list, emb_setup, emb_teardown },
    { "embedding/knn_query_lifetime", test_knn_query_lifetime, emb_setup, emb_teardown },
    { "embedding/knn_cosine", test_knn_cosine, emb_setup, emb_teardown },
    { "embedding/knn_l2", test_knn_l2, emb_setup, emb_teardown },
    { "embedding/knn_ip", test_knn_ip, emb_setup, emb_teardown },
    { "embedding/hnsw_info_metric", test_hnsw_info_and_metric, emb_setup, emb_teardown },
    { "embedding/hnsw_build_m1", test_hnsw_build_m1, emb_setup, emb_teardown },
    { "embedding/ann_topk", test_ann_topk, emb_setup, emb_teardown },
    { "embedding/ann_each_metric", test_ann_each_metric, emb_setup, emb_teardown },
    { "embedding/ann_missing_entry", test_ann_missing_entry, emb_setup, emb_teardown },
    { "embedding/ann_recall", test_ann_recall, emb_setup, emb_teardown },
    { "embedding/ann_recall_saturated", test_ann_recall_saturated, emb_setup, emb_teardown },
    { "embedding/hnsw_save_load", test_hnsw_save_load, emb_setup, emb_teardown },
    { "embedding/hnsw_save_load_longest_path", test_hnsw_save_load_longest_path, emb_setup, emb_teardown },
    { "embedding/hnsw_save_load_path_too_long", test_hnsw_save_load_path_too_long, emb_setup, emb_teardown },
    { "embedding/hnsw_save_close_error", test_hnsw_save_close_error, emb_setup, emb_teardown },
    { "embedding/hnsw_free_twice", test_hnsw_free_twice, emb_setup, emb_teardown },
    { "embedding/hnsw_rebind_no_leak", test_hnsw_rebind_no_leak, emb_setup, emb_teardown },
    { "embedding/hnsw_inline_no_leak", test_hnsw_inline_no_leak, emb_setup, emb_teardown },
    { "embedding/hnsw_teardown_no_leak", test_hnsw_teardown_no_leak, emb_setup, emb_teardown },
    { "embedding/hnsw_handle_cow", test_hnsw_handle_cow, emb_setup, emb_teardown },
    { "embedding/select_nearest_knn", test_select_nearest_knn, emb_setup, emb_teardown },
    { "embedding/select_nearest_ann", test_select_nearest_ann, emb_setup, emb_teardown },
    { "embedding/select_nearest_filter", test_select_nearest_filter, emb_setup, emb_teardown },
    { "embedding/select_nearest_empty_filter", test_select_nearest_empty_filter, emb_setup, emb_teardown },
    { "embedding/select_nearest_take_default", test_select_nearest_take_default, emb_setup, emb_teardown },
    { "embedding/select_nearest_asc_rejected", test_select_nearest_asc_rejected, emb_setup, emb_teardown },
    { "embedding/select_nearest_implicit_no_dist", test_select_nearest_implicit_no_dist, emb_setup, emb_teardown },
    { "embedding/select_nearest_empty_source", test_select_nearest_empty_source, emb_setup, emb_teardown },
    { "embedding/select_nearest_str_col", test_select_nearest_str_col, emb_setup, emb_teardown },
    { "embedding/select_nearest_sym_col", test_select_nearest_sym_col, emb_setup, emb_teardown },
    { "embedding/select_nearest_ann_inline_handle", test_select_nearest_ann_inline_handle, emb_setup, emb_teardown },
    { "embedding/select_nearest_ann_freed_handle", test_select_nearest_ann_freed_handle, emb_setup, emb_teardown },
    { "embedding/select_nearest_ann_projection_error", test_select_nearest_ann_projection_error, emb_setup, emb_teardown },
    { "embedding/select_nearest_iterative_selective", test_select_nearest_iterative_selective, emb_setup, emb_teardown },
    { "embedding/select_nearest_recall", test_select_nearest_recall, emb_setup, emb_teardown },
    { "embedding/hnsw_dim_accessor", test_hnsw_dim_accessor, emb_setup, emb_teardown },
    { "embedding/hnsw_search_filter_null_accept", test_hnsw_search_filter_null_accept, emb_setup, emb_teardown },
    { "embedding/hnsw_permuted_layers", test_hnsw_permuted_layers, emb_setup, emb_teardown },
    { "embedding/hnsw_mmap_load", test_hnsw_mmap_load, emb_setup, emb_teardown },
    { "embedding/hnsw_build_overflow_rejected", test_hnsw_build_overflow_rejected, emb_setup, emb_teardown },
    { "embedding/hnsw_vec_size_valid_guard", test_hnsw_vec_size_valid_guard, emb_setup, emb_teardown },
    { "embedding/hnsw_load_rejects_bad_neighbor", test_hnsw_load_rejects_bad_neighbor, emb_setup, emb_teardown },
    { "embedding/hnsw_load_repairs_legacy_layer_edge", test_hnsw_load_repairs_legacy_layer_edge, emb_setup, emb_teardown },
    { "embedding/hnsw_search_sift_down", test_hnsw_search_sift_down, emb_setup, emb_teardown },

    /* rerank coverage (S7) */
    { "embedding/rerank_knn_i32_source", test_knn_i32_source_vecs, emb_setup, emb_teardown },
    { "embedding/rerank_knn_i64_source", test_knn_i64_source_vecs, emb_setup, emb_teardown },
    { "embedding/rerank_knn_f64_source", test_knn_f64_source_vecs, emb_setup, emb_teardown },
    { "embedding/rerank_ann_empty_source", test_ann_rerank_empty_source, emb_setup, emb_teardown },
    { "embedding/rerank_ann_filter_rejects_all", test_ann_rerank_filter_rejects_all, emb_setup, emb_teardown },
    { "embedding/rerank_knn_identity_scan_bad_row", test_knn_rerank_identity_scan_bad_row, emb_setup, emb_teardown },
    { "embedding/rerank_knn_filtered_scan_bad_row", test_knn_rerank_filtered_scan_bad_row, emb_setup, emb_teardown },
    { "embedding/rerank_knn_nullable_col_gather", test_knn_rerank_nullable_col_gather, emb_setup, emb_teardown },
    { "embedding/rerank_knn_heap_right_child", test_knn_rerank_heap_right_child, emb_setup, emb_teardown },
    { "embedding/rerank_knn_zero_query_cosine", test_knn_rerank_zero_query_cosine, emb_setup, emb_teardown },

    /* branch coverage (S8) */
    { "embedding/cos_dist_null_args", test_cos_dist_null_args, emb_setup, emb_teardown },
    { "embedding/norm_null", test_norm_null, emb_setup, emb_teardown },
    { "embedding/knn_rank_errors", test_knn_rank_errors, emb_setup, emb_teardown },
    { "embedding/knn_col_type_errors", test_knn_col_type_errors, emb_setup, emb_teardown },
    { "embedding/knn_query_type_error", test_knn_query_type_error, emb_setup, emb_teardown },
    { "embedding/knn_k_type_error", test_knn_k_type_error, emb_setup, emb_teardown },
    { "embedding/hnsw_build_rank_errors", test_hnsw_build_rank_errors, emb_setup, emb_teardown },
    { "embedding/hnsw_build_col_null", test_hnsw_build_col_null, emb_setup, emb_teardown },
    { "embedding/ann_rank_errors", test_ann_rank_errors, emb_setup, emb_teardown },
    { "embedding/ann_handle_type_error", test_ann_handle_type_error, emb_setup, emb_teardown },
    { "embedding/ann_query_type_error", test_ann_query_type_error, emb_setup, emb_teardown },
    { "embedding/hnsw_free_type_errors", test_hnsw_free_type_errors, emb_setup, emb_teardown },
    { "embedding/hnsw_save_type_errors", test_hnsw_save_type_errors, emb_setup, emb_teardown },
    { "embedding/hnsw_load_type_errors", test_hnsw_load_type_errors, emb_setup, emb_teardown },
    { "embedding/hnsw_info_type_errors", test_hnsw_info_type_errors, emb_setup, emb_teardown },
    { "embedding/knn_k_i32_i16", test_knn_k_i32_i16, emb_setup, emb_teardown },
    { "embedding/hnsw_build_non_f32_source", test_hnsw_build_non_f32_source, emb_setup, emb_teardown },
    { "embedding/hnsw_build_m_out_of_range", test_hnsw_build_m_out_of_range, emb_setup, emb_teardown },
    { "embedding/hnsw_build_efc_out_of_range", test_hnsw_build_efc_out_of_range, emb_setup, emb_teardown },
    { "embedding/list_validate_dim_mismatch", test_list_validate_dim_mismatch, emb_setup, emb_teardown },
    { "embedding/list_validate_first_bad", test_list_validate_first_bad, emb_setup, emb_teardown },
    { "embedding/knn_empty_column", test_knn_empty_column, emb_setup, emb_teardown },
    { "embedding/cos_dist_zero_denom", test_cos_dist_zero_denom, emb_setup, emb_teardown },
    { "embedding/knn_ip_negated_distance", test_knn_ip_negated_distance, emb_setup, emb_teardown },
    { "embedding/metric_scalar_empty_vec", test_metric_scalar_empty_vec, emb_setup, emb_teardown },
    { "embedding/hnsw_build_empty_list", test_hnsw_build_empty_list, emb_setup, emb_teardown },
    { "embedding/knn_k_clamp_and_sort", test_knn_k_clamp_and_sort, emb_setup, emb_teardown },
    { "embedding/ann_efs_out_of_range", test_ann_efs_out_of_range, emb_setup, emb_teardown },
    { "embedding/hnsw_info_all_metrics", test_hnsw_info_all_metrics, emb_setup, emb_teardown },
    { "embedding/knn_heap_patterns", test_knn_heap_patterns, emb_setup, emb_teardown },
    { "embedding/knn_missing_any_workers", test_knn_missing_any_workers, emb_setup, emb_teardown },
    { "embedding/knn_full_heap_ties", test_knn_full_heap_ties, emb_setup, emb_teardown },
#ifdef DEBUG
    { "embedding/leftover_alloc_fail", test_leftover_alloc_fail, emb_setup, emb_teardown },
#endif

    { NULL, NULL, NULL, NULL },
};
