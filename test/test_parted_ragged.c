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

/* Ragged parted tables (#724): a partition lacking a tail column reads as
 * that column's nulls, so every column has the table's row count.  Answers
 * on generation 0, generation 2 and mixed ragged tables equal those of the
 * same table written with explicit nulls in the missing rows. */

#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE   /* mkdtemp, as in test_store.c */
#endif
#include "test.h"
#include <rayforce.h>
#include "mem/heap.h"
#include "core/runtime.h"
#include "lang/eval.h"
#include "table/sym.h"
#include "table/table.h"
#include "store/enccol.h"
#include "store/encw.h"
#include "vec/str.h"
#include "store/part.h"
#include "store/serde.h"
#include "store/splay.h"
#include "store/col.h"
#include "store/stream.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <string.h>
#include <errno.h>
#ifndef _WIN32
#include <unistd.h>   /* symlink: a link loop */
#endif

#define PR_TMP "/tmp/rayforce_parted_ragged"

static void pr_setup(void)    { ray_runtime_create(0, NULL); (void)ray_test_rm_rf(ray_test_tmp(PR_TMP)); (void)ray_test_mkdir_p(ray_test_tmp(PR_TMP)); }
static void pr_teardown(void) { ray_test_hooks_off(); (void)ray_test_rm_rf(ray_test_tmp(PR_TMP)); ray_runtime_destroy(__RUNTIME); }

static void drop_out(ray_t* o) { if (!o) return; if (RAY_IS_ERR(o)) ray_error_free(o); else ray_release(o); }

static bool ev_ok(const char* src) {
    ray_t* r = ray_eval_str(src);
    bool ok = r && !RAY_IS_ERR(r);
    drop_out(r);
    return ok;
}

/* Same serialized value and same printed form. */
static bool same_value(ray_t* x, ray_t* y) {
    if (!x || !y || RAY_IS_ERR(x) || RAY_IS_ERR(y)) return false;
    ray_t* sx = ray_ser(x); ray_t* sy = ray_ser(y);
    bool same = sx && sy && !RAY_IS_ERR(sx) && !RAY_IS_ERR(sy) && sx->len == sy->len &&
                memcmp(ray_data(sx), ray_data(sy), (size_t)sx->len) == 0;
    if (sx && !RAY_IS_ERR(sx)) ray_release(sx);
    if (sy && !RAY_IS_ERR(sy)) ray_release(sy);
    if (!same) return false;
    ray_t* fx = ray_fmt(x, 0); ray_t* fy = ray_fmt(y, 0);
    same = fx && fy && ray_str_len(fx) == ray_str_len(fy) &&
           memcmp(ray_str_ptr(fx), ray_str_ptr(fy), ray_str_len(fx)) == 0;
    if (fx) ray_release(fx);
    if (fy) ray_release(fy);
    return same;
}

/* Three partitions of t under `root`; bit p of `gen2` writes partition p as
 * generation 2.  `ragged` writes the last partition with column a alone;
 * otherwise it carries the other columns' nulls explicitly (the reference). */
static bool write_db(const char* root, unsigned gen2, bool ragged) {
    static const char* const parts[3] = {
        "(table [a b s f str d flag] (list [1 2 3] [10 20 30] ['x 'y 'x] [1.5 2.5 3.5] [\"p\" \"q\" \"r\"] "
        "[2024.01.01 2024.01.02 2024.01.03] [true false true]))",
        "(table [a b s f str d flag] (list [4 5] [40 50] ['y 'z] [4.5 5.5] [\"s\" \"t\"] "
        "[2024.02.01 2024.02.02] [false true]))",
        "(table [a b s f str d flag] (list [6 7 8 9] (take [0Nl] 4) (take ['] 4) (take [0Nf] 4) "
        "(take [\"\"] 4) (take [0Nd] 4) (take [false] 4)))",
    };
    for (int p = 0; p < 3; p++) {
        char q[1024];
        const char* tbl = (ragged && p == 2) ? "(table [a] (list [6 7 8 9]))" : parts[p];
        TEST_PATHF(q, "(.db.splayed.set \"%s/2024.01.0%d/t/\" %s {compress: %s})",
                 root, p + 1, tbl, ((gen2 >> p) & 1) ? "true" : "false");
        if (!ev_ok(q)) return false;
    }
    return true;
}

static ray_t* load_db(const char* root) {
    ray_t* t = ray_read_parted(root, "t");
    return (t && !RAY_IS_ERR(t)) ? t : NULL;
}

static void bind_t(ray_t* t) { ray_env_set(ray_sym_intern("t", 1), t); }

static const char* const queries[] = {
    "(select {s: (sum b) from: t})",
    "(select {c: (count a) by: b from: t where: (> a 0)})",
    "(select {b: b from: t where: (>= date 2024.01.02)})",
    "(select {b: b s: s from: t where: (== date 2024.01.03)})",
    "(select {s: (sum b) from: t where: (== date 2024.01.03)})",
    "(select {date: date a: a b: b s: s f: f str: str d: d flag: flag from: t})",
    "(select {from: t where: (> a 4)})",
    "(select {s: (sum f) m: (max d) n: (count s) x: (min b) by: date from: t})",
    "(select {c: (count a) by: s from: t})",
    "(select {c: (count a) by: str from: t})",
    "(select {c: (count a) by: flag from: t})",
    "(select {x: (+ a b) y: (* f 2) from: t})",
    "(xasc (select {a: a b: b from: t}) 'b)",
    "(xdesc (select {a: a d: d from: t}) 'd)",
    "(xasc t 'b)",
    "(xdesc t ['d 'a])",
    "(select {s: (sum a) from: t where: (> b 15)})",
    "(select {a: a from: t where: (== s 'x)})",
    "(select {c: (count (distinct b)) by: date from: t})",
    "(select {r: (sums b) from: t})",
    "(at t 'b)",
    "(at t 's)",
    "(at t 'str)",
    "(at t 'flag)",
    "(sum (at t 'b))",
    "(count (at t 'f))",
    NULL,
};

/* Every query answers on the ragged table exactly as on the reference. */
static test_result_t ragged_matches(unsigned gen2) {
    char rr[1024], rf[1024];
    TEST_PATHF(rr, "%s/rag_%u", ray_test_tmp(PR_TMP), gen2);
    TEST_PATHF(rf, "%s/ref_%u", ray_test_tmp(PR_TMP), gen2);
    TEST_ASSERT_TRUE(write_db(rr, gen2, true));
    TEST_ASSERT_TRUE(write_db(rf, gen2, false));
    ray_t* tr = load_db(rr);
    ray_t* tf = load_db(rf);
    TEST_ASSERT_TRUE(tr && tf);
    for (int i = 0; queries[i]; i++) {
        bind_t(tf);
        ray_t* want = ray_eval_str(queries[i]);
        bind_t(tr);
        ray_t* got = ray_eval_str(queries[i]);
        bool ok = want && !RAY_IS_ERR(want);
        bool same = same_value(want, got);
        drop_out(want); drop_out(got);
        TEST_ASSERT_FMT(ok, "gen2 %u: %s: reference answers", gen2, queries[i]);
        TEST_ASSERT_FMT(same, "gen2 %u: %s: ragged equals reference", gen2, queries[i]);
    }
    bind_t(NULL);
    ray_release(tr); ray_release(tf);
    PASS();
}

static test_result_t test_ragged_gen0(void)  { return ragged_matches(0); }
static test_result_t test_ragged_gen2(void)  { return ragged_matches(7); }
static test_result_t test_ragged_mixed(void) {
    test_result_t r = ragged_matches(3);          /* the ragged partition is generation 0 */
    if (r.status != TEST_PASS) return r;
    return ragged_matches(4);                     /* only the ragged partition is generation 2 */
}

/* The issue's repro: pinned answers, not only reference equality. */
static test_result_t test_issue_repro(void) {
    TEST_ASSERT_TRUE(write_db(ray_test_tmp(PR_TMP "/repro"), 0, true));
    ray_t* t = load_db(ray_test_tmp(PR_TMP "/repro"));
    TEST_ASSERT_NOT_NULL(t);
    bind_t(t);
    ray_t* r = ray_eval_str("(at (select {s: (sum b) from: t}) 's)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 1);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(r))[0], 150);
    drop_out(r);
    /* the four rows of 2024.01.03 group under the null key */
    r = ray_eval_str("(at (select {c: (count a) by: b from: t where: (> a 0)}) 'c)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 6);
    int64_t total = 0, four = 0;
    for (int64_t i = 0; i < r->len; i++) { total += ((int64_t*)ray_data(r))[i]; four += ((int64_t*)ray_data(r))[i] == 4; }
    TEST_ASSERT_EQ_I(total, 9);
    TEST_ASSERT_EQ_I(four, 1);
    drop_out(r);
    r = ray_eval_str("(at (select {c: (count a) by: b from: t where: (> a 0)}) 'b)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64 && r->len == 6);
    int64_t nulls = 0;
    for (int64_t i = 0; i < r->len; i++) nulls += ((int64_t*)ray_data(r))[i] == NULL_I64;
    TEST_ASSERT_EQ_I(nulls, 1);
    drop_out(r);
    /* the filter keeps 2024.01.02 and 2024.01.03 only */
    r = ray_eval_str("(at (select {b: b from: t where: (>= date 2024.01.02)}) 'b)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64);
    TEST_ASSERT_EQ_I(r->len, 6);
    static const int64_t want[6] = { 40, 50, NULL_I64, NULL_I64, NULL_I64, NULL_I64 };
    for (int i = 0; i < 6; i++) TEST_ASSERT_EQ_I(((int64_t*)ray_data(r))[i], want[i]);
    drop_out(r);
    bind_t(NULL);
    ray_release(t);
    PASS();
}

/* A loaded ragged column has a segment per partition, each with its
 * partition's MAPCOMMON row count; ray_parted_nrows is the table's rows. */
static test_result_t test_segments_full(void) {
    for (unsigned gen2 = 0; gen2 < 8; gen2 += 4) {
        char root[1024]; TEST_PATHF(root, "%s/seg_%u", ray_test_tmp(PR_TMP), gen2);
        TEST_ASSERT_TRUE(write_db(root, gen2 | 1, true));
        ray_t* t = load_db(root);
        TEST_ASSERT_NOT_NULL(t);
        TEST_ASSERT_EQ_I(ray_table_nrows(t), 9);
        ray_t* mc = ray_table_col_idx(t, 0);
        TEST_ASSERT_TRUE(mc && mc->type == RAY_MAPCOMMON);
        const int64_t* counts = (const int64_t*)ray_data(((ray_t**)ray_data(mc))[1]);
        for (int64_t c = 1; c < ray_table_ncols(t); c++) {
            ray_t* slot = ray_table_get_col_enc_idx(t, c);
            ray_t* w = slot ? NULL : ray_table_col_idx(t, c);
            TEST_ASSERT_EQ_I(ray_table_col_nrows(slot ? slot : w), 9);
            if (w) TEST_ASSERT_EQ_I(ray_parted_nrows(w), 9);
            for (int32_t p = 0; p < 3; p++) {
                ray_t* seg = slot ? ray_enccol_seg(slot, p) : ((ray_t**)ray_data(w))[p];
                TEST_ASSERT_FMT(seg != NULL, "gen2 %u col %lld seg %d present", gen2, (long long)c, p);
                TEST_ASSERT_EQ_I(ray_table_col_nrows(seg), counts[p]);
            }
        }
        ray_release(t);
    }
    PASS();
}

/* A 2-row partition beside a 1M-row partition lacking b: every answer is
 * the null-filled reference's (a read past the 2-row b would not be). */
static test_result_t test_large_ragged(void) {
    for (unsigned gen2 = 0; gen2 < 4; gen2++) {
        char rr[1024], rf[1024], q[2048];
        TEST_PATHF(rr, "%s/lrag_%u", ray_test_tmp(PR_TMP), gen2);
        TEST_PATHF(rf, "%s/lref_%u", ray_test_tmp(PR_TMP), gen2);
        for (int k = 0; k < 2; k++) {
            const char* root = k ? rf : rr;
            TEST_PATHF(q, "(.db.splayed.set \"%s/2024.01.01/t/\" (table [a b] (list [1 2] [10 20])) {compress: %s})",
                     root, (gen2 & 1) ? "true" : "false");
            TEST_ASSERT_TRUE(ev_ok(q));
            TEST_PATHF(q, "(.db.splayed.set \"%s/2024.01.02/t/\" %s {compress: %s})", root,
                     k ? "(table [a b] (list (til 1000000) (take [0Nl] 1000000)))" : "(table [a] (list (til 1000000)))",
                     (gen2 & 2) ? "true" : "false");
            TEST_ASSERT_TRUE(ev_ok(q));
        }
        ray_t* tr = load_db(rr);
        ray_t* tf = load_db(rf);
        TEST_ASSERT_TRUE(tr && tf);
        static const char* const lq[] = {
            "(select {s: (sum b) c: (count b) m: (max b) from: t})",
            "(select {c: (count a) by: b from: t})",
            "(select {s: (sum a) from: t where: (> b 0)})",
            "(select {b: b from: t where: (< a 3)})",
            "(select {s: (sum b) by: date from: t})",
            NULL,
        };
        for (int i = 0; lq[i]; i++) {
            bind_t(tf);
            ray_t* want = ray_eval_str(lq[i]);
            bind_t(tr);
            ray_t* got = ray_eval_str(lq[i]);
            bool same = same_value(want, got);
            drop_out(want); drop_out(got);
            TEST_ASSERT_FMT(same, "gen2 %u: %s", gen2, lq[i]);
        }
        bind_t(tr);
        ray_t* s = ray_eval_str("(at (select {s: (sum b) from: t}) 's)");
        TEST_ASSERT_TRUE(s && !RAY_IS_ERR(s) && s->type == RAY_I64 && s->len == 1);
        TEST_ASSERT_EQ_I(((int64_t*)ray_data(s))[0], 30);
        drop_out(s);
        bind_t(NULL);
        ray_release(tr); ray_release(tf);
    }
    PASS();
}

/* A hand-built parted column with a missing (NULL) segment, which
 * ray_read_parted never produces: the executor reads the missing partition
 * as its rows of nulls (the partition-key counts give them), never past the
 * column's end.  Every query answers as over the same table with that
 * segment an all-null vector of the partition's rows. */
static ray_t* pr_fmt_q(const char* q) {
    ray_t* r = ray_eval_str(q);
    if (!r || RAY_IS_ERR(r)) { drop_out(r); return NULL; }
    ray_t* f = ray_fmt(r, 0);
    drop_out(r);
    return f;
}
static test_result_t test_missing_segment_nulls(void) {
    TEST_ASSERT_TRUE(write_db(ray_test_tmp(PR_TMP "/hand"), 0, false));
    ray_t* src = load_db(ray_test_tmp(PR_TMP "/hand"));
    TEST_ASSERT_NOT_NULL(src);
    ray_t* b = ray_table_col(src, ray_sym_intern("b", 1));
    TEST_ASSERT_TRUE(b && RAY_IS_PARTED(b->type) && b->len == 3);
    ray_t* seg2 = ((ray_t**)ray_data(b))[2];
    TEST_ASSERT_TRUE(seg2 && !RAY_IS_ERR(seg2) && seg2->type != RAY_ENCCOL);
    ray_t* w[2];
    for (int k = 0; k < 2; k++) {                       /* 0: the missing segment; 1: its nulls */
        w[k] = ray_alloc(3 * sizeof(ray_t*));
        TEST_ASSERT_NOT_NULL(w[k]);
        w[k]->type = b->type; w[k]->len = 3; w[k]->attrs = 0; memset(w[k]->aux, 0, 16);
        ray_t** ws = (ray_t**)ray_data(w[k]);
        for (int i = 0; i < 3; i++) {
            ws[i] = i == 2 ? NULL : ((ray_t**)ray_data(b))[i];
            if (ws[i]) ray_retain(ws[i]);
        }
        if (k == 1) {
            ray_t* nv = ray_vec_new(seg2->type, seg2->len);
            TEST_ASSERT_TRUE(nv && !RAY_IS_ERR(nv));
            nv->len = seg2->len;
            for (int64_t r = 0; r < nv->len; r++) ray_vec_set_null(nv, r, true);
            ws[2] = nv;
        }
    }
    ray_t* t[2];
    for (int k = 0; k < 2; k++) {
        t[k] = ray_table_new(3);
        t[k] = ray_table_add_col(t[k], ray_table_col_name(src, 0), ray_table_col_idx(src, 0));
        t[k] = ray_table_add_col(t[k], ray_sym_intern("a", 1), ray_table_col(src, ray_sym_intern("a", 1)));
        t[k] = ray_table_add_col(t[k], ray_sym_intern("b", 1), w[k]);
        ray_release(w[k]);
        TEST_ASSERT_TRUE(t[k] && !RAY_IS_ERR(t[k]));
    }
    static const char* const hq[] = {
        "(select {s: (sum b) from: t})",
        "(select {c: (count a) by: b from: t asc: b})",
        "(select {b: b from: t where: (>= date 2024.01.02)})",
        "(select {a: a b: b from: t})",
        NULL,
    };
    for (int i = 0; hq[i]; i++) {
        ray_t* f[2];
        for (int k = 0; k < 2; k++) { bind_t(t[k]); f[k] = pr_fmt_q(hq[i]); }
        bool same = f[0] && f[1] && ray_str_len(f[0]) == ray_str_len(f[1]) &&
                    memcmp(ray_str_ptr(f[0]), ray_str_ptr(f[1]), ray_str_len(f[0])) == 0;
        for (int k = 0; k < 2; k++) if (f[k]) ray_release(f[k]);
        TEST_ASSERT_FMT(same, "%s: the missing segment does not read as its nulls", hq[i]);
    }
    bind_t(NULL);
    ray_release(t[0]); ray_release(t[1]); ray_release(src);
    PASS();
}

/* A non-null column of `type` over n rows (LIST: I64 atoms). */
static ray_t* typed_col(int8_t type, int64_t n) {
    if (type == RAY_LIST) {
        ray_t* l = ray_list_new(n);
        for (int64_t i = 0; i < n; i++) { ray_t* a = ray_i64(i + 1); l = ray_list_append(l, a); ray_release(a); }
        return l;
    }
    if (type == RAY_STR) {
        ray_t* v = ray_vec_new(RAY_STR, n);
        for (int64_t i = 0; i < n; i++) v = ray_str_vec_append(v, "v", 1);
        return v;
    }
    if (type == RAY_SYM) {
        ray_t* v = ray_vec_new(RAY_SYM, n);
        for (int64_t i = 0; i < n; i++) { int64_t id = ray_sym_intern("k", 1); v = ray_vec_append(v, &id); }
        return v;
    }
    ray_t* v = ray_vec_new(type, n);
    v->len = n;
    uint8_t* d = (uint8_t*)ray_data(v);
    size_t esz = ray_elem_size(type);
    memset(d, 0, (size_t)n * esz);
    for (int64_t i = 0; i < n; i++) d[(size_t)i * esz] = 1;   /* 1 (true for BOOL): never a sentinel */
    if (type == RAY_F64) for (int64_t i = 0; i < n; i++) ((double*)d)[i] = (double)i + 0.5;
    if (type == RAY_F32) for (int64_t i = 0; i < n; i++) ((float*)d)[i] = (float)i + 0.5f;
    return v;
}

/* Is cell i of the filled segment the type's null fill? */
static bool fill_cell_ok(ray_t* seg, int64_t i) {
    const void* d = ray_data(seg);
    switch (seg->type) {
        case RAY_F64:  { double x = ((const double*)d)[i]; return x != x; }
        case RAY_F32:  { float x = ((const float*)d)[i]; return x != x; }
        case RAY_I64: case RAY_TIMESTAMP: return ((const int64_t*)d)[i] == NULL_I64;
        case RAY_I32: case RAY_DATE: case RAY_TIME: return ((const int32_t*)d)[i] == NULL_I32;
        case RAY_I16:  return ((const int16_t*)d)[i] == NULL_I16;
        case RAY_BOOL: case RAY_U8: return ((const uint8_t*)d)[i] == 0;
        case RAY_SYM:  return ray_read_sym(d, i, RAY_SYM, seg->attrs) == 0;
        case RAY_STR: case RAY_GUID: {
            static const uint8_t zero[16] = {0};
            return memcmp((const uint8_t*)d + i * 16, zero, 16) == 0;
        }
        case RAY_LIST: return ((ray_t* const*)d)[i] == RAY_NULL_OBJ;
        default: return false;
    }
}

/* Every column type a partition can lack fills with its null (the non-nullable
 * BOOL / U8 with 0, LIST with the null object): HAS_NULLS on exactly the
 * nullable vector types, the table's row count, ray_vec_is_null on every
 * nullable cell.  Generation 0 and generation 2 (where the type saves).
 * Every type generation 2 stores reads as a lazy all-null segment (a
 * RAY_ENCCOL) whose materialization is that fill; LIST stays a heap fill. */
static test_result_t test_fill_every_type(void) {
    static const int8_t types[] = {
        RAY_BOOL, RAY_U8, RAY_I16, RAY_I32, RAY_I64, RAY_F32, RAY_F64, RAY_DATE, RAY_TIME,
        RAY_TIMESTAMP, RAY_SYM, RAY_STR, RAY_GUID, RAY_LIST,
    };
    for (int gen = 0; gen < 2; gen++) {
        for (size_t k = 0; k < sizeof types / sizeof types[0]; k++) {
            int8_t ty = types[k];
            char root[1024], dir[1024], symp[1024];
            TEST_PATHF(root, "%s/ty_%d_%d", ray_test_tmp(PR_TMP), gen, (int)ty);
            TEST_PATHF(symp, "%s/.sym", root);
            for (int p = 0; p < 2; p++) {
                TEST_PATHF(dir, "%s/2024.01.0%d/t", root, p + 1);
                int64_t n = p == 0 ? 3 : 5;
                ray_t* t = ray_table_new(2);
                ray_t* a = typed_col(RAY_I64, n);
                t = ray_table_add_col(t, ray_sym_intern("a", 1), a);
                ray_release(a);
                if (p == 0) {
                    ray_t* x = typed_col(ty, n);
                    TEST_ASSERT_TRUE(x && !RAY_IS_ERR(x) && x->len == n);
                    t = ray_table_add_col(t, ray_sym_intern("x", 1), x);
                    ray_release(x);
                }
                ray_err_t e = ray_splay_save_mode(t, dir, symp, gen ? RAY_COMPRESS_ON : RAY_COMPRESS_OFF);
                ray_release(t);
                TEST_ASSERT_FMT(e == RAY_OK, "gen %d type %d partition %d: save %d", gen, (int)ty, p, (int)e);
            }
            ray_enc_counters_reset();
            ray_t* t = ray_read_parted(root, "t");
            TEST_ASSERT_FMT(t && !RAY_IS_ERR(t), "gen %d type %d: load", gen, (int)ty);
            ray_t* slot = ray_table_get_col_enc(t, ray_sym_intern("x", 1));
            ray_t* w = slot ? NULL : ray_table_col(t, ray_sym_intern("x", 1));
            TEST_ASSERT_EQ_I(ray_table_col_nrows(slot ? slot : w), 8);
            ray_t* seg = slot ? ray_enccol_seg(slot, 1) : ((ray_t**)ray_data(w))[1];
            bool lazy = ty != RAY_LIST;
            TEST_ASSERT_FMT(seg && seg->type == (lazy ? RAY_ENCCOL : ty) && ray_table_col_nrows(seg) == 5,
                            "gen %d type %d: filled segment", gen, (int)ty);
            bool nullable = ty != RAY_BOOL && ty != RAY_U8 && ty != RAY_LIST;
            /* null presence answers without a decode (directory null counts) */
            TEST_ASSERT_FMT(ray_table_col_has_nulls(t, ray_sym_intern("x", 1)) == nullable,
                            "gen %d type %d: column has nulls", gen, (int)ty);
            ray_enc_counters_t cn; ray_enc_counters_get(&cn);
            TEST_ASSERT_FMT(cn.materialized == 0, "gen %d type %d: nothing decoded at open", gen, (int)ty);
            ray_t* plain = lazy ? ray_enccol_seg_col(slot, 1) : seg;
            TEST_ASSERT_FMT(plain && !RAY_IS_ERR(plain) && plain->type == ty && plain->len == 5,
                            "gen %d type %d: materialized fill", gen, (int)ty);
            TEST_ASSERT_FMT(((plain->attrs & RAY_ATTR_HAS_NULLS) != 0) == nullable, "gen %d type %d: HAS_NULLS", gen, (int)ty);
            for (int64_t i = 0; i < 5; i++) {
                TEST_ASSERT_FMT(fill_cell_ok(plain, i), "gen %d type %d: cell %lld", gen, (int)ty, (long long)i);
                if (nullable && ty != RAY_SYM) TEST_ASSERT_TRUE(ray_vec_is_null(plain, i));
            }
            if (ty == RAY_SYM) {                /* id 0 resolves over the db's domain */
                ray_t* s0 = slot ? ray_enccol_seg_col(slot, 0) : ((ray_t**)ray_data(w))[0];
                TEST_ASSERT_TRUE(s0 && !RAY_IS_ERR(s0) && s0->type == RAY_SYM);
                TEST_ASSERT_TRUE(plain->sym_domain == s0->sym_domain);
            }
            /* the column reads whole: present rows, then the fill */
            bind_t(t);
            ray_t* c = ray_eval_str("(count (at t 'x))");
            TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c) && c->i64 == 8);
            drop_out(c);
            bind_t(NULL);
            ray_release(t);
        }
    }
    PASS();
}

/* The all-null image at chunk and vector boundaries: it opens (every
 * structural check of a file load), materializes to nulls, and its mapping
 * is released exactly once (the mapped-bytes total returns to its start). */
static test_result_t test_null_image_shapes(void) {
    static const int64_t lens[] = { 0, 1, 1023, 1025, 65536, 65537, 131072, 200000 };
    static const int8_t types[] = { RAY_I64, RAY_STR, RAY_BOOL, RAY_SYM, RAY_F64, RAY_GUID };
    for (size_t k = 0; k < sizeof types / sizeof types[0]; k++) {
        for (size_t li = 0; li < sizeof lens / sizeof lens[0]; li++) {
            int8_t ty = types[k];
            int64_t n = lens[li];
            int64_t fn = n < 65536 ? n : 65536;
            ray_t* fill = ty == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W8, fn) : ray_vec_new(ty, fn);
            TEST_ASSERT_TRUE(fill && !RAY_IS_ERR(fill));
            fill->len = fn;
            size_t esz = ray_sym_elem_size(ty, fill->attrs);
            memset(ray_data(fill), 0, (size_t)fn * esz);
            if (ty == RAY_I64) for (int64_t i = 0; i < fn; i++) ((int64_t*)ray_data(fill))[i] = NULL_I64;
            if (ty == RAY_F64) for (int64_t i = 0; i < fn; i++) ((double*)ray_data(fill))[i] = NULL_F64;
            if (ty != RAY_BOOL && fn > 0) fill->attrs |= RAY_ATTR_HAS_NULLS;   /* as the heap fill */
            ray_mem_stats_t m0, m1;
            ray_mem_stats(&m0);
            void* img = NULL; size_t size = 0;
            TEST_ASSERT_EQ_I(ray_encw_null_image(ty, fill->attrs, n, 0, ray_data(fill), &img, &size), RAY_OK);
            ray_release(fill);
            ray_t* v = ray_enccol_open(img, size, "null image", NULL, false);
            TEST_ASSERT_FMT(v && !RAY_IS_ERR(v), "type %d len %lld: opens", (int)ty, (long long)n);
            TEST_ASSERT_EQ_I((int64_t)ray_enccol_own_bytes(v), (int64_t)size);
            ray_col_meta_t m;
            ray_enccol_meta(v, &m);
            TEST_ASSERT_EQ_I(ray_col_meta_nulls(&m), (ty == RAY_BOOL) ? 0 : n);
            ray_t* pv = ray_enccol_materialize(v);
            TEST_ASSERT_FMT(pv && !RAY_IS_ERR(pv) && pv->type == ty && pv->len == n,
                            "type %d len %lld: materializes", (int)ty, (long long)n);
            for (int64_t i = 0; i < n; i++) {
                bool ok = ty == RAY_BOOL ? ((uint8_t*)ray_data(pv))[i] == 0
                        : ty == RAY_SYM  ? ray_read_sym(ray_data(pv), i, RAY_SYM, pv->attrs) == 0
                        : ty == RAY_STR  ? ((ray_str_t*)ray_data(pv))[i].len == 0
                        : ray_vec_is_null(pv, i);
                if (!ok) TEST_ASSERT_FMT(ok, "type %d len %lld: row %lld null", (int)ty, (long long)n, (long long)i);
            }
            ray_release(v);
            ray_mem_stats(&m1);
            TEST_ASSERT_EQ_I((int64_t)m1.sys_mapped, (int64_t)m0.sys_mapped);
        }
    }
    PASS();
}

/* Whole-file bytes, owned by the caller (ray_free_raw); NULL when unreadable. */
static uint8_t* file_bytes(const char* path, size_t* n) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t* b = len >= 0 ? ray_alloc_raw((size_t)len + 1) : NULL;
    size_t got = b ? fread(b, 1, (size_t)len, f) : 0;
    fclose(f);
    if (!b || got != (size_t)len) { ray_free_raw(b); return NULL; }
    *n = (size_t)len;
    return b;
}

static bool files_equal(const char* x, const char* y) {
    size_t nx = 0, ny = 0;
    uint8_t* bx = file_bytes(x, &nx);
    uint8_t* by = file_bytes(y, &ny);
    bool eq = bx && by && nx == ny && memcmp(bx, by, nx) == 0;
    ray_free_raw(bx); ray_free_raw(by);
    return eq;
}

/* The lazy segment's image is the file the generation-2 writer writes for
 * the heap fill it stands for (same header attrs, HAS_NULLS included): the
 * materialized segment, saved at generation 2, reproduces it byte for byte. */
static test_result_t test_null_image_is_writer_output(void) {
    static const int8_t types[] = {
        RAY_BOOL, RAY_U8, RAY_I16, RAY_I32, RAY_I64, RAY_F32, RAY_F64, RAY_DATE, RAY_TIME,
        RAY_TIMESTAMP, RAY_STR, RAY_GUID,
    };
    static const int64_t lens[] = { 5, 65536, 70000 };
    for (size_t k = 0; k < sizeof types / sizeof types[0]; k++) {
        for (size_t li = 0; li < sizeof lens / sizeof lens[0]; li++) {
            int8_t ty = types[k];
            int64_t n = lens[li];
            char root[1024], dir[1024], img_path[1024], out[1024];
            TEST_PATHF(root, "%s/wo_%d_%lld", ray_test_tmp(PR_TMP), (int)ty, (long long)n);
            for (int p = 0; p < 2; p++) {
                TEST_PATHF(dir, "%s/2024.01.0%d/t", root, p + 1);
                ray_t* t = ray_table_new(2);
                ray_t* a = typed_col(RAY_I64, p == 0 ? 3 : n);
                t = ray_table_add_col(t, ray_sym_intern("a", 1), a);
                ray_release(a);
                if (p == 0) { ray_t* x = typed_col(ty, 3); t = ray_table_add_col(t, ray_sym_intern("x", 1), x); ray_release(x); }
                TEST_ASSERT_EQ_I(ray_splay_save_mode(t, dir, NULL, RAY_COMPRESS_OFF), RAY_OK);
                ray_release(t);
            }
            ray_t* t = ray_read_parted(root, "t");
            TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
            ray_t* seg = ray_enccol_seg(ray_table_get_col_enc(t, ray_sym_intern("x", 1)), 1);
            ray_enccol_t* e = ray_enccol_of(seg);
            TEST_ASSERT_NOT_NULL(e);
            TEST_PATHF(img_path, "%s/image", root);
            FILE* f = fopen(img_path, "wb");
            TEST_ASSERT_NOT_NULL(f);
            TEST_ASSERT_EQ_I((int64_t)fwrite(e->base, 1, (size_t)e->size, f), (int64_t)e->size);
            fclose(f);
            ray_t* plain = ray_enccol_materialize(seg);
            TEST_ASSERT_TRUE(plain && !RAY_IS_ERR(plain));
            TEST_PATHF(out, "%s/writer", root);
            TEST_ASSERT_EQ_I(ray_col_save_gen(plain, out, 2), RAY_OK);
            TEST_ASSERT_FMT(files_equal(img_path, out), "type %d len %lld: image is the writer's file",
                            (int)ty, (long long)n);
            ray_release(t);
        }
    }
    PASS();
}

/* A lazy null segment is not an encoded source for generation inheritance:
 * a table holding it saves, with no compress option over a fresh or
 * generation-0 destination, as generation 0 byte for byte what the plain
 * heap fill saves (the 9ca0dee2 eager behaviour); compress true still
 * writes generation 2. */
static test_result_t test_lazy_inherits_gen0(void) {
    TEST_ASSERT_TRUE(write_db(ray_test_tmp(PR_TMP "/inh"), 0, true));
    ray_t* src = load_db(ray_test_tmp(PR_TMP "/inh"));
    TEST_ASSERT_NOT_NULL(src);
    static const char* const cols[] = { "b", "s", "f", "str", "d", "flag" };
    for (size_t i = 0; i < sizeof cols / sizeof cols[0]; i++) {
        int64_t id = ray_sym_intern(cols[i], strlen(cols[i]));
        ray_t* seg = ray_enccol_seg(ray_table_get_col_enc(src, id), 2);
        TEST_ASSERT_TRUE(seg && seg->type == RAY_ENCCOL);
        TEST_ASSERT_EQ_I(ray_col_resolve_gen(RAY_COMPRESS_ABSENT, seg, NULL, cols[i], strlen(cols[i])), 0);
        TEST_ASSERT_TRUE(ray_col_resolve_needs_dest(RAY_COMPRESS_ABSENT, seg));
        TEST_ASSERT_EQ_I(ray_col_resolve_gen(RAY_COMPRESS_ON, seg, NULL, cols[i], strlen(cols[i])), 2);
        ray_t* plain = ray_enccol_materialize(seg);
        TEST_ASSERT_TRUE(plain && !RAY_IS_ERR(plain));
        for (int mode = 0; mode < 2; mode++) {      /* absent, then compress true */
            char dl[1024], dp[1024], fl[1024], fp[1024];
            ray_t* tl = ray_table_new(1);
            tl = ray_table_add_col(tl, id, seg);
            ray_t* tp = ray_table_new(1);
            tp = ray_table_add_col(tp, id, plain);
            TEST_PATHF(dl, "%s/inh_lazy_%zu_%d", ray_test_tmp(PR_TMP), i, mode);
            TEST_PATHF(dp, "%s/inh_plain_%zu_%d", ray_test_tmp(PR_TMP), i, mode);
            ray_compress_t m = mode ? RAY_COMPRESS_ON : RAY_COMPRESS_ABSENT;
            char symp[1024];
            TEST_PATHF(symp, "%s/.sym", ray_test_tmp(PR_TMP "/inh"));
            TEST_ASSERT_EQ_I(ray_splay_save_mode(tl, dl, symp, m), RAY_OK);
            TEST_ASSERT_EQ_I(ray_splay_save_mode(tp, dp, symp, m), RAY_OK);
            ray_release(tl); ray_release(tp);
            TEST_PATHF(fl, "%s/%s", dl, cols[i]);
            TEST_PATHF(fp, "%s/%s", dp, cols[i]);
            TEST_ASSERT_FMT(ray_col_file_gen(fl) == (mode ? 2 : 0), "%s mode %d: generation %d", cols[i], mode,
                            (int)ray_col_file_gen(fl));
            if (!mode) TEST_ASSERT_FMT(files_equal(fl, fp), "%s: generation 0 bytes equal the heap fill's", cols[i]);
        }
    }
    ray_release(src);
    PASS();
}

/* Resident set size in bytes (Linux /proc), 0 when unavailable. */
static int64_t rss_bytes(void) {
    FILE* f = fopen("/proc/self/statm", "r");
    if (!f) return 0;
    long long pages = 0, res = 0;
    int got = fscanf(f, "%lld %lld", &pages, &res);
    fclose(f);
    return got == 2 ? (int64_t)res * 4096 : 0;
}

/* A 20M-row partition lacking an I64 and a STR column opens in O(chunks)
 * bytes, not O(rows) (the eager fill held 160 MB + 320 MB on the heap),
 * and nothing decodes until a query reads the column. */
static test_result_t test_lazy_open(void) {
    const int64_t N = 20000000;
    const char* root = ray_test_tmp(PR_TMP "/lazy");
    char q[2048];
    TEST_PATHF(q, "(.db.splayed.set \"%s/2024.01.01/t/\" (table [a b str] (list [1 2 3] [10 20 30] "
             "[\"p\" \"q\" \"r\"])) {compress: false})", root);
    TEST_ASSERT_TRUE(ev_ok(q));
    TEST_PATHF(q, "(.db.splayed.set \"%s/2024.01.02/t/\" (table [a] (list (til %lld))) {compress: false})",
             root, (long long)N);
    TEST_ASSERT_TRUE(ev_ok(q));
    ray_heap_gc();
    ray_mem_stats_t m0, m1;
    ray_mem_stats(&m0);
    int64_t rss0 = rss_bytes();
    ray_enc_counters_reset();
    ray_t* t = load_db(root);
    TEST_ASSERT_NOT_NULL(t);
    ray_mem_stats(&m1);
    int64_t rss1 = rss_bytes();
    /* committed RAM: buddy pools, direct mmaps and sys allocs */
    int64_t heap = (int64_t)m1.sys_current - (int64_t)m0.sys_current;
    TEST_ASSERT_FMT(heap < (16 << 20), "committed growth at open %lld bytes", (long long)heap);
    TEST_ASSERT_FMT(rss1 - rss0 < (16 << 20), "RSS growth at open %lld bytes", (long long)(rss1 - rss0));
    static const char* const missing[] = { "b", "str" };
    for (int i = 0; i < 2; i++) {
        ray_t* slot = ray_table_get_col_enc(t, ray_sym_intern(missing[i], strlen(missing[i])));
        TEST_ASSERT_NOT_NULL(slot);
        ray_t* seg = ray_enccol_seg(slot, 1);
        TEST_ASSERT_TRUE(seg && seg->type == RAY_ENCCOL && seg->len == N);
        TEST_ASSERT_FMT(ray_enccol_own_bytes(seg) < (8u << 20), "%s image %zu bytes",
                        missing[i], ray_enccol_own_bytes(seg));
    }
    ray_enc_counters_t c;
    ray_enc_counters_get(&c);
    TEST_ASSERT_EQ_I((int64_t)c.materialized, 0);
    bind_t(t);
    /* a query that does not reference the column */
    ray_t* r = ray_eval_str("(at (select {s: (sum a) from: t}) 's)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(r))[0], 6 + (N - 1) * N / 2);
    drop_out(r);
    ray_enc_counters_get(&c);
    TEST_ASSERT_EQ_I((int64_t)c.materialized, 0);
    /* a pruned query that excludes the ragged partition */
    r = ray_eval_str("(at (select {s: (sum b) from: t where: (== date 2024.01.01)}) 's)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(r))[0], 60);
    drop_out(r);
    ray_enc_counters_get(&c);
    TEST_ASSERT_EQ_I((int64_t)c.materialized, 0);
    /* a query that reads the column: the partition's rows are nulls */
    r = ray_eval_str("(at (select {s: (sum b) from: t}) 's)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == RAY_I64);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(r))[0], 60);
    drop_out(r);
    r = ray_eval_str("(count (select {b: b from: t where: (== b 0Nl)}))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, N);
    drop_out(r);
    bind_t(NULL);
    ray_release(t);
    PASS();
}

/* Saving what a lazy segment holds writes its nulls in either generation:
 * the flattened column, the pruned partition alone, and the segment object
 * itself through the column writer.  Each reloads equal to the same save
 * from the explicit-null reference. */
static test_result_t test_lazy_save(void) {
    static const char* const sq[] = {
        "(select {a: a b: b s: s f: f str: str d: d flag: flag from: t})",
        "(select {a: a b: b s: s f: f str: str d: d flag: flag from: t where: (== date 2024.01.03)})",
        NULL,
    };
    for (unsigned gen2 = 0; gen2 < 8; gen2 += 7) {
        char rr[1024], rf[1024];
        TEST_PATHF(rr, "%s/srag_%u", ray_test_tmp(PR_TMP), gen2);
        TEST_PATHF(rf, "%s/sref_%u", ray_test_tmp(PR_TMP), gen2);
        TEST_ASSERT_TRUE(write_db(rr, gen2, true));
        TEST_ASSERT_TRUE(write_db(rf, gen2, false));
        ray_t* tr = load_db(rr);
        ray_t* tf = load_db(rf);
        TEST_ASSERT_TRUE(tr && tf);
        for (int i = 0; sq[i]; i++) {
            for (int out_gen = 0; out_gen < 2; out_gen++) {
                ray_t* got[2] = { NULL, NULL };
                for (int k = 0; k < 2; k++) {
                    char q[1024];
                    bind_t(k ? tf : tr);
                    TEST_PATHF(q, "(.db.splayed.set \"%s/out_%d_%d_%d/\" %s {compress: %s})",
                             k ? rf : rr, i, out_gen, k, sq[i], out_gen ? "true" : "false");
                    TEST_ASSERT_FMT(ev_ok(q), "gen2 %u: save %s", gen2, sq[i]);
                    TEST_PATHF(q, "(.db.splayed.get \"%s/out_%d_%d_%d/\")", k ? rf : rr, i, out_gen, k);
                    got[k] = ray_eval_str(q);
                }
                bool same = same_value(got[1], got[0]);
                drop_out(got[0]); drop_out(got[1]);
                TEST_ASSERT_FMT(same, "gen2 %u out gen %d: %s reloads equal", gen2, out_gen, sq[i]);
            }
        }
        /* the lazy segment itself, saved by the column writer */
        ray_t* slot = ray_table_get_col_enc(tr, ray_sym_intern("b", 1));
        TEST_ASSERT_NOT_NULL(slot);
        ray_t* seg = ray_enccol_seg(slot, 2);
        TEST_ASSERT_TRUE(seg && seg->type == RAY_ENCCOL);
        for (int out_gen = 0; out_gen < 2; out_gen++) {
            char path[1024];
            TEST_PATHF(path, "%s/seg_b_%d", rr, out_gen);
            TEST_ASSERT_EQ_I(ray_col_save_gen(seg, path, out_gen ? 2 : 0), RAY_OK);
            TEST_ASSERT_EQ_I(ray_col_file_gen(path), out_gen ? 2 : 0);
            ray_t* v = ray_col_load(path);
            TEST_ASSERT_TRUE(v && !RAY_IS_ERR(v));
            ray_t* pv = v->type == RAY_ENCCOL ? ray_enccol_materialize(v) : v;
            TEST_ASSERT_TRUE(pv && !RAY_IS_ERR(pv) && pv->type == RAY_I64 && pv->len == 4);
            for (int64_t r = 0; r < 4; r++) TEST_ASSERT_EQ_I(((int64_t*)ray_data(pv))[r], NULL_I64);
            ray_release(v);
        }
        bind_t(NULL);
        ray_release(tr); ray_release(tf);
    }
    PASS();
}

/* The pruning key is a validated physical slot, not necessarily slot 0.
 * Reorder a reader-created table through normal retaining table APIs, keeping
 * encoded slots encoded. Explicit projections normalize output column order. */
static test_result_t test_partition_key_position(void) {
    for (unsigned gen2 = 0; gen2 <= 7; gen2 += 7) {
        char root[1024];
        TEST_PATHF(root, "%s/key_position_%u", ray_test_tmp(PR_TMP), gen2);
        TEST_ASSERT_TRUE(write_db(root, gen2, false));
        ray_t* src = load_db(root);
        TEST_ASSERT_NOT_NULL(src);
        int64_t nc = ray_table_ncols(src);
        TEST_ASSERT_TRUE(nc > 1);
        ray_col_meta_t m;
        TEST_ASSERT_TRUE(ray_table_col_meta_idx(src, 0, &m) && m.type == RAY_MAPCOMMON);
        ray_enc_counters_reset();
        ray_t* reordered = ray_table_new(nc);
        TEST_ASSERT_TRUE(reordered && !RAY_IS_ERR(reordered));
        for (int64_t j = 1; j <= nc; j++) {
            int64_t c = j % nc;                    /* original key moves last */
            ray_t* slot = ray_table_get_col_enc_idx(src, c);
            if (!slot) slot = ray_table_col_idx(src, c);
            TEST_ASSERT_TRUE(slot && !RAY_IS_ERR(slot));
            reordered = ray_table_add_col(reordered, ray_table_col_name(src, c), slot);
            TEST_ASSERT_TRUE(reordered && !RAY_IS_ERR(reordered));
        }
        TEST_ASSERT_TRUE(ray_table_col_meta_idx(reordered, nc - 1, &m) && m.type == RAY_MAPCOMMON);
        TEST_ASSERT_EQ_I(m.len, 9);                 /* public metadata rows stay meaningful */
        ray_enc_counters_t counters;
        ray_enc_counters_get(&counters);
        TEST_ASSERT_EQ_I((int64_t)counters.materialized, 0);
        static const char* const q[] = {
            "(select {date: date a: a b: b from: t where: (> a 0)})",
            "(select {date: date a: a b: b from: t where: (>= date 2024.01.02)})",
            NULL,
        };
        for (int i = 0; q[i]; i++) {
            bind_t(src); ray_t* want = ray_eval_str(q[i]);
            bind_t(reordered); ray_t* got = ray_eval_str(q[i]);
            bool same = same_value(want, got);
            drop_out(want); drop_out(got);
            TEST_ASSERT_FMT(same, "gen2 %u, key-last: %s", gen2, q[i]);
        }
        bind_t(NULL);
        ray_release(reordered); ray_release(src);
    }
    PASS();
}

/* .db.splayed.set of a parted table (#1182): every column is streamed a
 * segment at a time (one append per segment, none longer than the largest
 * partition), no encoded column is decoded whole and no parted column is
 * flattened, and the table reads back as its in-memory copy, the partition
 * key a real column.  Plain, encoded, mixed and ragged partitions. */
int64_t ray_group_test_flat_copies(void);
static bool fmt_same(ray_t* x, ray_t* y, const char* q) {
    bind_t(x); ray_t* fx = pr_fmt_q(q);
    bind_t(y); ray_t* fy = pr_fmt_q(q);
    bind_t(NULL);
    bool same = fx && fy && ray_str_len(fx) == ray_str_len(fy) &&
                memcmp(ray_str_ptr(fx), ray_str_ptr(fy), ray_str_len(fx)) == 0;
    if (fx) ray_release(fx);
    if (fy) ray_release(fy);
    return same;
}
static test_result_t test_splay_set_streams(void) {
    static const struct { unsigned gen2; bool ragged; } shapes[] = {
        { 0, false }, { 7, false }, { 5, false }, { 0, true }, { 7, true },
    };
    for (size_t k = 0; k < sizeof shapes / sizeof shapes[0]; k++) {
        char root[1024], out[1024], sym[1024];
        TEST_PATHF(root, "%s/s%zu", ray_test_tmp(PR_TMP), k);
        TEST_PATHF(out, "%s/out", root);
        TEST_PATHF(sym, "%s/.sym", out);
        TEST_ASSERT_TRUE(write_db(root, shapes[k].gen2, shapes[k].ragged));
        ray_t* src = load_db(root);
        TEST_ASSERT_NOT_NULL(src);
        int64_t nc = ray_table_ncols(src);
        TEST_ASSERT_EQ_I(nc, 8);                     /* date, then a b s f str d flag */
        ray_splay_test_parted_reset();
        ray_enc_counters_reset();
        int64_t f0 = ray_group_test_flat_copies(), p0 = ray_col_stream_test_sym_probes();
        TEST_ASSERT_EQ_I(ray_splay_save(src, out, sym), RAY_OK);
        /* s holds x, y, z and the null over 9 rows: one probe a value (and
         * one more for the ragged shapes' null segment, over another domain) */
        int64_t probes = ray_col_stream_test_sym_probes() - p0;
        TEST_ASSERT_FMT(probes <= 5, "shape %zu: %lld symbol probes for 4 values", k, (long long)probes);
        TEST_ASSERT_FMT(ray_splay_test_parted_appends() == nc * 3,
                        "shape %zu: %lld appends, want one per segment (%lld)", k,
                        (long long)ray_splay_test_parted_appends(), (long long)(nc * 3));
        TEST_ASSERT_FMT(ray_splay_test_parted_max_rows() == 4,
                        "shape %zu: an append of %lld rows, the largest partition holds 4", k,
                        (long long)ray_splay_test_parted_max_rows());
        ray_enc_counters_t ec;
        ray_enc_counters_get(&ec);
        TEST_ASSERT_FMT(ec.materialized == 0, "shape %zu: %llu encoded columns decoded whole", k,
                        (unsigned long long)ec.materialized);
        TEST_ASSERT_FMT(ray_group_test_flat_copies() == f0, "shape %zu: a parted column flattened", k);
        ray_t* got = ray_read_splayed(out, sym);
        TEST_ASSERT_TRUE(got && !RAY_IS_ERR(got));
        TEST_ASSERT_FMT(fmt_same(src, got, "(select {from: t where: (> a 0)})"),
                        "shape %zu: the written table is not the in-memory copy", k);
        ray_release(got);
        ray_release(src);
    }
    PASS();
}

/* A hand-built wrapper's missing segment is written as its partition's
 * nulls when the table carries the partition key, and refused (domain,
 * nothing written) when a projection without the key leaves its rows
 * unknown. */
static test_result_t test_splay_set_missing_segment(void) {
    TEST_ASSERT_TRUE(write_db(ray_test_tmp(PR_TMP "/miss"), 0, false));
    ray_t* src = load_db(ray_test_tmp(PR_TMP "/miss"));
    TEST_ASSERT_NOT_NULL(src);
    ray_t* b = ray_table_col(src, ray_sym_intern("b", 1));
    TEST_ASSERT_TRUE(b && RAY_IS_PARTED(b->type) && b->len == 3);
    ray_t* w = ray_alloc(3 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(w);
    w->type = b->type; w->len = 3; w->attrs = 0; memset(w->aux, 0, 16);
    for (int i = 0; i < 3; i++) {
        ray_t* s = i == 1 ? NULL : ((ray_t**)ray_data(b))[i];
        if (s) ray_retain(s);
        ((ray_t**)ray_data(w))[i] = s;
    }
    ray_t* keyed = ray_table_new(3);
    keyed = ray_table_add_col(keyed, ray_table_col_name(src, 0), ray_table_col_idx(src, 0));
    keyed = ray_table_add_col(keyed, ray_sym_intern("a", 1), ray_table_col(src, ray_sym_intern("a", 1)));
    keyed = ray_table_add_col(keyed, ray_sym_intern("b", 1), w);
    TEST_ASSERT_TRUE(keyed && !RAY_IS_ERR(keyed));
    ray_t* bare = ray_table_new(2);
    bare = ray_table_add_col(bare, ray_sym_intern("a", 1), ray_table_col(src, ray_sym_intern("a", 1)));
    bare = ray_table_add_col(bare, ray_sym_intern("b", 1), w);
    TEST_ASSERT_TRUE(bare && !RAY_IS_ERR(bare));
    ray_release(w);
    char out[1024];
    TEST_PATHF(out, "%s/out", ray_test_tmp(PR_TMP "/miss"));
    TEST_ASSERT_EQ_I(ray_splay_save(keyed, out, NULL), RAY_OK);
    ray_t* got = ray_read_splayed(out, NULL);
    TEST_ASSERT_TRUE(got && !RAY_IS_ERR(got));
    TEST_ASSERT_TRUE(fmt_same(keyed, got, "(select {from: t})"));
    bind_t(got);
    ray_t* nn = ray_eval_str("(count (select {from: t where: (nil? b)}))");
    bind_t(NULL);
    TEST_ASSERT_TRUE(nn && !RAY_IS_ERR(nn) && nn->i64 == 6);   /* 2 rows of the missing segment, 4 saved nulls */
    drop_out(nn);
    ray_release(got);
    char out2[1024];
    TEST_PATHF(out2, "%s/out2", ray_test_tmp(PR_TMP "/miss"));
    TEST_ASSERT_EQ_I(ray_splay_save(bare, out2, NULL), RAY_ERR_DOMAIN);
    TEST_ASSERT_FALSE(ray_splay_has_schema(out2));
    ray_release(keyed); ray_release(bare); ray_release(src);
    PASS();
}

/* A hand-built parted SYM column whose segments resolve over two different
 * symfiles: each segment's ids are read in its own domain (the writer's id
 * cache is per source domain), so every cell keeps its string. */
static test_result_t test_splay_set_mixed_domains(void) {
    char qa[2048], qb[2048];
    TEST_PATHF(qa, "(.db.splayed.set \"%s/2024.01.01/t/\" (table [a s] (list [1 2 3] ['x 'y 'x])))",
             ray_test_tmp(PR_TMP "/mda"));
    TEST_PATHF(qb, "(.db.splayed.set \"%s/2024.01.01/t/\" (table [a s] (list [4 5] ['m 'n])))",
             ray_test_tmp(PR_TMP "/mdb"));
    TEST_ASSERT_TRUE(ev_ok(qa) && ev_ok(qb));
    ray_t* ta = ray_read_parted(ray_test_tmp(PR_TMP "/mda"), "t");
    ray_t* tb = ray_read_parted(ray_test_tmp(PR_TMP "/mdb"), "t");
    TEST_ASSERT_TRUE(ta && !RAY_IS_ERR(ta) && tb && !RAY_IS_ERR(tb));
    ray_t* sa = ray_table_col(ta, ray_sym_intern("s", 1));
    ray_t* sb = ray_table_col(tb, ray_sym_intern("s", 1));
    TEST_ASSERT_TRUE(sa && RAY_IS_PARTED(sa->type) && sb && RAY_IS_PARTED(sb->type));
    ray_t* s0 = ((ray_t**)ray_data(sa))[0];
    ray_t* s1 = ((ray_t**)ray_data(sb))[0];
    TEST_ASSERT_TRUE(ray_sym_vec_domain(s0) != ray_sym_vec_domain(s1));
    ray_t* w = ray_alloc(2 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(w);
    w->type = sa->type; w->len = 2; w->attrs = 0; memset(w->aux, 0, 16);
    ray_retain(s0); ray_retain(s1);
    ((ray_t**)ray_data(w))[0] = s0;
    ((ray_t**)ray_data(w))[1] = s1;
    ray_t* t = ray_table_new(1);
    t = ray_table_add_col(t, ray_sym_intern("s", 1), w);
    ray_release(w);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    char out[1024], sym[1024];
    TEST_PATHF(out, "%s/out", ray_test_tmp(PR_TMP "/mda"));
    TEST_PATHF(sym, "%s/.sym", out);
    TEST_ASSERT_EQ_I(ray_splay_save(t, out, sym), RAY_OK);
    ray_t* got = ray_read_splayed(out, sym);
    TEST_ASSERT_TRUE(got && !RAY_IS_ERR(got));
    ray_t* gs = ray_table_get_col_idx(got, 0);
    TEST_ASSERT_TRUE(gs && gs->type == RAY_SYM && gs->len == 5);
    static const char* const want[] = { "x", "y", "x", "m", "n" };
    for (int64_t i = 0; i < 5; i++) {
        ray_t* c = ray_sym_vec_cell(gs, i);
        TEST_ASSERT_FMT(c && ray_str_len(c) == 1 && ray_str_ptr(c)[0] == want[i][0],
                        "row %lld: %.*s, want %s", (long long)i, c ? (int)ray_str_len(c) : 1,
                        c ? ray_str_ptr(c) : "?", want[i]);
    }
    ray_release(got); ray_release(t); ray_release(ta); ray_release(tb);
    PASS();
}

/* A generation-0 parted SYM column is stored at the width of the merged
 * vocabulary, as a flat save of the same rows stores it: three symbols over
 * 80,001 rows take one byte a row, not four. */
static int64_t col_file_size(const char* dir, const char* name) {
    char cur[1024], p[1200];
    if (ray_splay_resolve_dir(dir, cur, sizeof cur) != RAY_OK) return -1;
    snprintf(p, sizeof p, "%s/%s", cur, name);
    struct stat st;
    return stat(p, &st) == 0 ? (int64_t)st.st_size : -1;
}
static test_result_t test_splay_set_sym_width(void) {
    const char* root = ray_test_tmp(PR_TMP "/symw");
    char q[1024];
    snprintf(q, sizeof q, "(.db.splayed.set \"%s/db/2024.01.01/t/\" (table [s] (list (take ['a 'b 'c] 40000))))", root);
    TEST_ASSERT_TRUE(ev_ok(q));
    snprintf(q, sizeof q, "(.db.splayed.set \"%s/db/2024.01.02/t/\" (table [s] (list (take ['c 'a 'b] 40001))))", root);
    TEST_ASSERT_TRUE(ev_ok(q));
    char db[1024], po[1024], fo[1024], ps[1024], fs[1024];
    TEST_PATHF(db, "%s/db", root);
    TEST_PATHF(po, "%s/parted", root); TEST_PATHF(ps, "%s/.sym", po);
    TEST_PATHF(fo, "%s/flat", root);   TEST_PATHF(fs, "%s/.sym", fo);
    ray_t* src = load_db(db);
    TEST_ASSERT_NOT_NULL(src);
    TEST_ASSERT_EQ_I(ray_splay_save(src, po, ps), RAY_OK);
    bind_t(src);
    ray_t* flat = ray_eval_str("(select {from: t where: (!= s 'z)})");
    bind_t(NULL);
    TEST_ASSERT_TRUE(flat && !RAY_IS_ERR(flat) && ray_table_nrows(flat) == 80001);
    TEST_ASSERT_EQ_I(ray_splay_save(flat, fo, fs), RAY_OK);
    int64_t sp = col_file_size(po, "s"), sf = col_file_size(fo, "s");
    TEST_ASSERT_FMT(sp > 0 && sp == sf, "parted s: %lld bytes, flat s: %lld", (long long)sp, (long long)sf);
    TEST_ASSERT_FMT(sp < 2 * 80001, "parted s: %lld bytes for 80001 rows of 3 symbols", (long long)sp);
    ray_t* got = ray_read_splayed(po, ps);
    TEST_ASSERT_TRUE(got && !RAY_IS_ERR(got));
    TEST_ASSERT_TRUE(fmt_same(flat, got, "(select {from: t})"));
    ray_release(got); ray_release(flat); ray_release(src);
    PASS();
}

/* A hand-built parted column whose segment is an encoded column of another
 * type is refused (domain) before anything is written: its cells would be
 * copied at the wrong width. */
static test_result_t test_splay_set_segment_type(void) {
    TEST_ASSERT_TRUE(write_db(ray_test_tmp(PR_TMP "/segt"), 0, false));
    ray_t* src = load_db(ray_test_tmp(PR_TMP "/segt"));
    TEST_ASSERT_NOT_NULL(src);
    ray_t* b = ray_table_col(src, ray_sym_intern("b", 1));
    TEST_ASSERT_TRUE(b && RAY_IS_PARTED(b->type) && RAY_PARTED_BASETYPE(b->type) == RAY_I64);
    ray_t* f = ray_vec_new(RAY_F64, 2);
    TEST_ASSERT_TRUE(f && !RAY_IS_ERR(f));
    f->len = 2; ((double*)ray_data(f))[0] = 1.5; ((double*)ray_data(f))[1] = 2.5;
    char fp[1024];
    TEST_PATHF(fp, "%s/f64col", ray_test_tmp(PR_TMP "/segt"));
    TEST_ASSERT_EQ_I(ray_col_save_gen(f, fp, 2), RAY_OK);
    ray_release(f);
    ray_t* enc = ray_col_mmap(fp);
    TEST_ASSERT_TRUE(enc && !RAY_IS_ERR(enc) && enc->type == RAY_ENCCOL);
    ray_t* w = ray_alloc(3 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(w);
    w->type = b->type; w->len = 3; w->attrs = 0; memset(w->aux, 0, 16);
    for (int i = 0; i < 3; i++) {
        ray_t* s = i == 1 ? enc : ((ray_t**)ray_data(b))[i];
        ray_retain(s);
        ((ray_t**)ray_data(w))[i] = s;
    }
    ray_release(enc);
    ray_t* t = ray_table_new(1);
    t = ray_table_add_col(t, ray_sym_intern("b", 1), w);
    ray_release(w);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    char out[1024];
    TEST_PATHF(out, "%s/out", ray_test_tmp(PR_TMP "/segt"));
    TEST_ASSERT_EQ_I(ray_splay_save(t, out, NULL), RAY_ERR_DOMAIN);
    TEST_ASSERT_FALSE(ray_splay_has_schema(out));
    ray_release(t); ray_release(src);
    PASS();
}

/* The reader prefixes its bounded error message with the database path.
 * Keep the full reason visible even under a long TMPDIR. POSIX workers
 * have a private cwd; mkdtemp also isolates runs sharing a cwd on Windows. */
#define SCHEMA_TEMPLATE "rf_schema_XXXXXX"
static char schema_dir[sizeof SCHEMA_TEMPLATE];
static const char* schema_root;

static void schema_setup(void) {
    ray_runtime_create(0, NULL);
    memcpy(schema_dir, SCHEMA_TEMPLATE, sizeof schema_dir);
    schema_root = mkdtemp(schema_dir);
}

static void schema_teardown(void) {
    ray_test_hooks_off();
    ray_runtime_destroy(__RUNTIME);
    if (schema_root) (void)ray_test_rm_rf(schema_root);
}

/* Exercise the reader directly: independent writes need not agree on a schema. */
static bool put_part(const char* root, const char* name, const char* tbl) {
    char q[1536];
    TEST_PATHF(q, "(.db.splayed.set \"%s/%s/t/\" %s {compress: false})", root, name, tbl);
    return ev_ok(q);
}

static bool refused_with(const char* root, const char* needle) {
    ray_t* r = ray_read_parted(root, "t");
    bool ok = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "corrupt") == 0 &&
              ray_err_msg(r) && strstr(ray_err_msg(r), needle);
    drop_out(r);
    return ok;
}

static test_result_t test_schema_renamed_refused(void) {
    const char* root = schema_root;
    TEST_ASSERT_NOT_NULL(root);
    TEST_ASSERT_TRUE(put_part(root, "2024.01.15", "(table ['sym 'price 'qty] (list ['AAPL] [150.5] [100]))"));
    TEST_ASSERT_TRUE(put_part(root, "2024.01.16", "(table ['sym 'price 'qtx] (list ['MSFT] [410.0] [75]))"));
    TEST_ASSERT_FMT(refused_with(root, "partition 2024.01.16/t column 2 ('qtx') does not match partition 2024.01.15 (name/type mismatch)"),
                    "renamed column: not refused with the expected message");
    PASS();
}

static test_result_t test_schema_reordered_refused(void) {
    const char* root = schema_root;
    TEST_ASSERT_NOT_NULL(root);
    TEST_ASSERT_TRUE(put_part(root, "2024.01.15", "(table ['sym 'price 'qty] (list ['AAPL] [150.5] [100]))"));
    TEST_ASSERT_TRUE(put_part(root, "2024.01.16", "(table ['sym 'qty 'price] (list ['MSFT] [75] [410.0]))"));
    TEST_ASSERT_FMT(refused_with(root, "partition 2024.01.16/t column 1 ('qty') does not match partition 2024.01.15 (name/type mismatch)"),
                    "reordered columns: not refused with the expected message");
    PASS();
}

static test_result_t test_schema_retyped_refused(void) {
    const char* root = schema_root;
    TEST_ASSERT_NOT_NULL(root);
    TEST_ASSERT_TRUE(put_part(root, "2024.01.15", "(table ['sym 'price 'qty] (list ['AAPL] [150.5] [100]))"));
    TEST_ASSERT_TRUE(put_part(root, "2024.01.16", "(table ['sym 'price 'qty] (list ['MSFT] [410.0] [75.0]))"));
    TEST_ASSERT_FMT(refused_with(root, "partition 2024.01.16/t column 2 ('qty') does not match partition 2024.01.15 (name/type mismatch)"),
                    "retyped column: not refused with the expected message");
    PASS();
}

static test_result_t test_schema_first_no_columns_refused(void) {
    const char* root = schema_root;
    TEST_ASSERT_NOT_NULL(root);
    TEST_ASSERT_TRUE(put_part(root, "2024.01.15", "(table [] (list))"));
    TEST_ASSERT_TRUE(put_part(root, "2024.01.16", "(table ['a] (list [1]))"));
    TEST_ASSERT_FMT(refused_with(root, "first partition 2024.01.15/t has no columns"),
                    "first partition without columns: not refused with the expected message");
    PASS();
}

static test_result_t test_schema_missing_middle(void) {
    const char* root = schema_root;
    TEST_ASSERT_NOT_NULL(root);
    /* Same types throughout: only the name at position 1 reveals the gap. */
    TEST_ASSERT_TRUE(put_part(root, "1", "(table [id price qty] (list [1] [20] [3]))"));
    TEST_ASSERT_TRUE(put_part(root, "2", "(table [id qty] (list [2] [4]))"));
    TEST_ASSERT_TRUE(refused_with(root, "partition 2/t column 1 ('qty') does not match partition 1 (name/type mismatch)"));
    PASS();
}

static test_result_t test_schema_wider_remount(void) {
    const char* root = schema_root;
    TEST_ASSERT_NOT_NULL(root);
    /* 10 comes first both on write and lexically, but 2 sets the schema. */
    TEST_ASSERT_TRUE(put_part(root, "10", "(table [id qty] (list [10] [3]))"));
    TEST_ASSERT_TRUE(put_part(root, "2", "(table [id] (list [2]))"));
    TEST_ASSERT_TRUE(refused_with(root, "partition 10/t has 2 columns, expected at most 1 (from 2)"));

    /* Publish a corrected generation without removing the old files. */
    TEST_ASSERT_TRUE(put_part(root, "10", "(table [id] (list [11]))"));
    ray_t* t = load_db(root);
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_EQ_I(ray_table_nrows(t), 2);
    bind_t(t);
    ray_t* ids = ray_eval_str("(at t 'id)");
    TEST_ASSERT_TRUE(ids && !RAY_IS_ERR(ids) && ids->type == RAY_I64 && ids->len == 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ids))[0], 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ids))[1], 11);
    drop_out(ids);
    bind_t(NULL);
    ray_release(t);
    PASS();
}

static test_result_t test_schema_leftover_message(void) {
    const char* root = schema_root;
    TEST_ASSERT_NOT_NULL(root);
    TEST_ASSERT_TRUE(put_part(root, "1", "(table [id price qty] (list [1] [20] [3]))"));
    TEST_ASSERT_TRUE(put_part(root, "2", "(table [id price] (list [2] [30]))"));
    char path[1024];
    TEST_PATHF(path, "%s/2/t/qty", root);
    FILE* f = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQ_I(fclose(f), 0);
    TEST_ASSERT_TRUE(refused_with(root, "partition 2/t has 2 columns, but holds the file of "
                                       "column 2 ('qty') of 1, which its .d schema does not name"));
    PASS();
}

static test_result_t test_ignored_names(void) {
    const char* root = schema_root;
    TEST_ASSERT_NOT_NULL(root);
    TEST_ASSERT_TRUE(put_part(root, "abc", "(table [n] (list [3]))"));
    TEST_ASSERT_TRUE(put_part(root, ".5", "(table [n] (list [4]))"));
    TEST_ASSERT_TRUE(put_part(root, "1", "(table [n] (list [1]))"));
    ray_t* t = load_db(root);
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_EQ_I(ray_table_nrows(t), 1);
    ray_release(t);

    /* Neither ignored table turns the all-digit set into a SYM set. */
    TEST_ASSERT_TRUE(put_part(root, "99999999999999999999", "(table [n] (list [2]))"));
    TEST_ASSERT_TRUE(refused_with(root, "partition directory 99999999999999999999: integer name does not fit int64"));
    PASS();
}

/* Long roots (#3137).  A message holds 255 bytes; the reader names the root
 * ahead of the reason, so a long root could leave no room for the partition,
 * the column and the reason.  These roots are relative to the private
 * directory, so their length does not depend on the host's TMPDIR. */
static char long_buf[640];

/* A root of at least `len` bytes under schema_root, distinct per `tag`:
 * `nested` makes real directories of names of up to 60 bytes (exactly `len`
 * bytes), otherwise "/." steps spell the short directory schema_root/f<tag>. */
static const char* long_root(size_t len, bool nested, char tag) {
    size_t n = (size_t)snprintf(long_buf, sizeof long_buf, "%s", schema_root ? schema_root : "");
    if (nested) {
        while (n + 1 < len && n + 62 < sizeof long_buf) {
            size_t k = len - n - 1;
            if (k > 60) k = 60;
            long_buf[n++] = '/';
            memset(long_buf + n, tag, k);
            n += k;
        }
    } else {
        while (n + 3 < len && n + 6 < sizeof long_buf) { memcpy(long_buf + n, "/.", 2); n += 2; }
        long_buf[n++] = '/'; long_buf[n++] = 'f'; long_buf[n++] = tag;
    }
    long_buf[n] = '\0';
    return long_buf;
}

static bool put_part_t(const char* root, const char* name, const char* table, const char* tbl) {
    char q[1536];
    TEST_PATHF(q, "(.db.splayed.set \"%s/%s/%s/\" %s {compress: false})", root, name, table, tbl);
    return ev_ok(q);
}

/* Reading `table` under `root` fails with `code` and the message
 * "parted <root>: <reason>", the reason whole: the root whole when `whole`,
 * else "..." and a tail of the root. */
static test_result_t error_whole(ray_t* r, const char* root, const char* code,
                                 const char* reason, bool whole) {
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
    const char* got = ray_err_code(r);
    const char* m = ray_err_msg(r);
    char msg[256];
    snprintf(msg, sizeof msg, "%s", m ? m : "");
    bool code_ok = got && strcmp(got, code) == 0;
    drop_out(r);
    TEST_ASSERT_FMT(code_ok, "code %s, expected %s", got ? got : "(none)", code);
    size_t ml = strlen(msg), rl = strlen(reason), rootl = strlen(root);
    bool ok = ml >= rl + 9 && memcmp(msg, "parted ", 7) == 0 &&
              memcmp(msg + ml - rl - 2, ": ", 2) == 0 && strcmp(msg + ml - rl, reason) == 0;
    size_t shown = ok ? ml - rl - 9 : 0;   /* bytes between "parted " and ": " */
    if (ok && whole)
        ok = shown == rootl && memcmp(msg + 7, root, rootl) == 0;
    else if (ok)
        ok = shown > 3 && shown - 3 < rootl && memcmp(msg + 7, "...", 3) == 0 &&
             memcmp(msg + 10, root + rootl - (shown - 3), shown - 3) == 0;
    TEST_ASSERT_FMT(ok, "root of %zu bytes %s: got \"%.255s\", expected the reason \"%.255s\"",
                    rootl, whole ? "whole" : "by its tail", msg, reason);
    PASS();
}

static test_result_t refused_whole(const char* root, const char* table, const char* code,
                                   const char* reason, bool whole) {
    return error_whole(ray_read_parted(root, table), root, code, reason, whole);
}

/* The five refusals of the reader, each under its own root of at least `len`
 * bytes, and a valid table that still mounts under one. */
static test_result_t long_root_refusals(size_t len, bool nested) {
    TEST_ASSERT_NOT_NULL(schema_root);
    test_result_t tr;
    const char* root = long_root(len, nested, 'a');
    TEST_ASSERT_TRUE(strlen(root) >= len);
    TEST_ASSERT_TRUE(put_part(root, "2024.01.15", "(table ['sym 'price 'qty] (list ['AAPL] [150.5] [100]))"));
    TEST_ASSERT_TRUE(put_part(root, "2024.01.16", "(table ['sym 'price 'qtx] (list ['MSFT] [410.0] [75]))"));
    tr = refused_whole(root, "t", "corrupt",
                       "partition 2024.01.16/t column 2 ('qtx') does not match partition 2024.01.15 (name/type mismatch)", false);
    if (tr.status != TEST_PASS) return tr;

    root = long_root(len, nested, 'b');
    TEST_ASSERT_TRUE(put_part(root, "10", "(table [id qty] (list [10] [3]))"));
    TEST_ASSERT_TRUE(put_part(root, "2", "(table [id] (list [2]))"));
    tr = refused_whole(root, "t", "corrupt", "partition 10/t has 2 columns, expected at most 1 (from 2)", false);
    if (tr.status != TEST_PASS) return tr;

    root = long_root(len, nested, 'c');
    TEST_ASSERT_TRUE(put_part(root, "2024.01.15", "(table [] (list))"));
    TEST_ASSERT_TRUE(put_part(root, "2024.01.16", "(table ['a] (list [1]))"));
    tr = refused_whole(root, "t", "corrupt", "first partition 2024.01.15/t has no columns", false);
    if (tr.status != TEST_PASS) return tr;

    char path[1024];
    root = long_root(len, nested, 'd');
    TEST_ASSERT_TRUE(put_part(root, "1", "(table [id price qty] (list [1] [20] [3]))"));
    TEST_ASSERT_TRUE(put_part(root, "2", "(table [id price] (list [2] [30]))"));
    TEST_PATHF(path, "%s/2/t/qty", root);
    FILE* f = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQ_I(fclose(f), 0);
    tr = refused_whole(root, "t", "corrupt", "partition 2/t has 2 columns, but holds the file of "
                       "column 2 ('qty') of 1, which its .d schema does not name", false);
    if (tr.status != TEST_PASS) return tr;

#ifndef _WIN32
    root = long_root(len, nested, 'e');
    TEST_ASSERT_TRUE(put_part(root, "1", "(table [id price qty] (list [1] [20] [3]))"));
    TEST_ASSERT_TRUE(put_part(root, "2", "(table [id price] (list [2] [30]))"));
    TEST_PATHF(path, "%s/2/t/qty", root);
    TEST_ASSERT_EQ_I(symlink("qty", path), 0);   /* a link to itself */
    char reason[256];
    snprintf(reason, sizeof reason, "partition 2/t lacks column 2 ('qty') of 1, and its file "
             "there cannot be examined: %s", strerror(ELOOP));
    tr = refused_whole(root, "t", "io", reason, false);
    if (tr.status != TEST_PASS) return tr;
#endif

    /* A valid table under the same long root still mounts. */
    root = long_root(len, nested, 'g');
    TEST_ASSERT_TRUE(put_part(root, "1", "(table [id price] (list [1] [20]))"));
    TEST_ASSERT_TRUE(put_part(root, "2", "(table [id price] (list [2 3] [30 40]))"));
    ray_t* t = load_db(root);
    TEST_ASSERT_NOT_NULL(t);
    TEST_ASSERT_EQ_I(ray_table_nrows(t), 3);
    ray_release(t);
    PASS();
}

#ifdef _WIN32
/* A 440-byte real path may exceed the default Windows path limit. */
static test_result_t test_schema_long_root_nested(void) { SKIP("long nested paths"); }
#else
static test_result_t test_schema_long_root_nested(void) { return long_root_refusals(440, true); }
#endif
static test_result_t test_schema_long_root_dotted(void) { return long_root_refusals(420, false); }

/* Long names under a root of 100 bytes: shown whole, the root would push the
 * reason past the message. */
static test_result_t test_schema_long_names(void) {
    TEST_ASSERT_NOT_NULL(schema_root);
    static const char tbl[] = "trades_by_venue_2024";                       /* 20 bytes */
    static const char col[] = "bid_ask_spread_basis_points_at_close_utc";   /* 40 bytes */
    TEST_ASSERT_EQ_I(strlen(tbl), 20);
    TEST_ASSERT_EQ_I(strlen(col), 40);
    char q[512], reason[256];
    const char* root = long_root(100, true, 'h');
    TEST_ASSERT_EQ_I(strlen(root), 100);
    TEST_ASSERT_TRUE(put_part_t(root, "2024.01.15.09.30.00", tbl, "(table ['sym 'price 'qty] (list ['AAPL] [150.5] [100]))"));
    TEST_PATHF(q, "(table ['sym 'price '%s] (list ['MSFT] [410.0] [75]))", col);
    TEST_ASSERT_TRUE(put_part_t(root, "2024.01.15.16.00.00", tbl, q));
    snprintf(reason, sizeof reason, "partition 2024.01.15.16.00.00/%s column 2 ('%s') does not match "
             "partition 2024.01.15.09.30.00 (name/type mismatch)", tbl, col);
    test_result_t tr = refused_whole(root, tbl, "corrupt", reason, false);
    if (tr.status != TEST_PASS) return tr;

    root = long_root(100, true, 'i');
    TEST_PATHF(q, "(table ['id 'price '%s] (list [1] [20] [3]))", col);
    TEST_ASSERT_TRUE(put_part_t(root, "2024.01.15.09.30.00", tbl, q));
    TEST_ASSERT_TRUE(put_part_t(root, "2024.01.15.16.00.00", tbl, "(table ['id 'price] (list [2] [30]))"));
    char path[1024];
    TEST_PATHF(path, "%s/2024.01.15.16.00.00/%s/%s", root, tbl, col);
    FILE* f = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQ_I(fclose(f), 0);
    snprintf(reason, sizeof reason, "partition 2024.01.15.16.00.00/%s has 2 columns, but holds the file "
             "of column 2 ('%s') of 2024.01.15.09.30.00, which its .d schema does not name", tbl, col);
    return refused_whole(root, tbl, "corrupt", reason, false);
}

/* A root of 120 bytes is shown whole when the whole message fits. */
static test_result_t test_schema_root_whole(void) {
    TEST_ASSERT_NOT_NULL(schema_root);
    const char* root = long_root(120, true, 'j');
    TEST_ASSERT_EQ_I(strlen(root), 120);
    TEST_ASSERT_TRUE(put_part(root, "2024.01.15", "(table ['sym 'price 'qty] (list ['AAPL] [150.5] [100]))"));
    TEST_ASSERT_TRUE(put_part(root, "2024.01.16", "(table ['sym 'price 'qtx] (list ['MSFT] [410.0] [75]))"));
    return refused_whole(root, "t", "corrupt",
                         "partition 2024.01.16/t column 2 ('qtx') does not match partition 2024.01.15 (name/type mismatch)", true);
}

/* .db.parted.tables and .db.parted.fill name the root the same way: an
 * unreadable last partition, and a partition that cannot take the table. */
static test_result_t test_schema_long_root_tables_fill(void) {
    TEST_ASSERT_NOT_NULL(schema_root);
#ifdef _WIN32
    SKIP("POSIX permissions");
#else
    if (geteuid() == 0) SKIP("permissions do not bind root");
    char path[1024];
    const char* root = long_root(420, false, 'k');
    TEST_ASSERT_TRUE(put_part(root, "1", "(table [id] (list [1]))"));
    TEST_ASSERT_TRUE(put_part(root, "2", "(table [id] (list [2]))"));
    TEST_PATHF(path, "%s/2", root);
    TEST_ASSERT_EQ_I(chmod(path, 0), 0);
    ray_t* r = ray_parted_tables(root);
    (void)chmod(path, 0755);
    test_result_t tr = error_whole(r, root, "io", "cannot read partition 2", false);
    if (tr.status != TEST_PASS) return tr;

    root = long_root(420, false, 'l');
    TEST_ASSERT_TRUE(put_part(root, "1", "(table [id] (list [1]))"));
    TEST_PATHF(path, "(.db.splayed.set \"%s/2/u/\" (table [id] (list [2])) {compress: false})", root);
    TEST_ASSERT_TRUE(ev_ok(path));
    TEST_PATHF(path, "%s/2", root);
    TEST_ASSERT_EQ_I(chmod(path, 0555), 0);
    r = ray_parted_fill(root);
    (void)chmod(path, 0755);
    return error_whole(r, root, "io", "fill failed: table t (partition 2): save failed", false);
#endif
}

const test_entry_t parted_ragged_entries[] = {
    { "parted_ragged/schema_first_no_columns_refused", test_schema_first_no_columns_refused, schema_setup, schema_teardown },
    { "parted_ragged/schema_retyped_refused", test_schema_retyped_refused, schema_setup, schema_teardown },
    { "parted_ragged/schema_reordered_refused", test_schema_reordered_refused, schema_setup, schema_teardown },
    { "parted_ragged/schema_renamed_refused", test_schema_renamed_refused, schema_setup, schema_teardown },
    { "parted_ragged/schema_missing_middle", test_schema_missing_middle, schema_setup, schema_teardown },
    { "parted_ragged/schema_wider_remount", test_schema_wider_remount, schema_setup, schema_teardown },
    { "parted_ragged/schema_leftover_message", test_schema_leftover_message, schema_setup, schema_teardown },
    { "parted_ragged/schema_long_root_nested", test_schema_long_root_nested, schema_setup, schema_teardown },
    { "parted_ragged/schema_long_root_dotted", test_schema_long_root_dotted, schema_setup, schema_teardown },
    { "parted_ragged/schema_long_names", test_schema_long_names, schema_setup, schema_teardown },
    { "parted_ragged/schema_root_whole", test_schema_root_whole, schema_setup, schema_teardown },
    { "parted_ragged/schema_long_root_tables_fill", test_schema_long_root_tables_fill, schema_setup, schema_teardown },
    { "parted_ragged/ignored_names", test_ignored_names, schema_setup, schema_teardown },
    { "parted_ragged/splay_set_streams",    test_splay_set_streams,    pr_setup, pr_teardown },
    { "parted_ragged/splay_set_missing_seg", test_splay_set_missing_segment, pr_setup, pr_teardown },
    { "parted_ragged/splay_set_mixed_doms", test_splay_set_mixed_domains, pr_setup, pr_teardown },
    { "parted_ragged/splay_set_sym_width",  test_splay_set_sym_width,  pr_setup, pr_teardown },
    { "parted_ragged/splay_set_seg_type",   test_splay_set_segment_type, pr_setup, pr_teardown },
    { "parted_ragged/key_position",         test_partition_key_position, pr_setup, pr_teardown },
    { "parted_ragged/fill_every_type",      test_fill_every_type,      pr_setup, pr_teardown },
    { "parted_ragged/issue_repro",          test_issue_repro,          pr_setup, pr_teardown },
    { "parted_ragged/gen0",                 test_ragged_gen0,          pr_setup, pr_teardown },
    { "parted_ragged/gen2",                 test_ragged_gen2,          pr_setup, pr_teardown },
    { "parted_ragged/mixed",                test_ragged_mixed,         pr_setup, pr_teardown },
    { "parted_ragged/segments_full",        test_segments_full,        pr_setup, pr_teardown },
    { "parted_ragged/large",                test_large_ragged,         pr_setup, pr_teardown },
    { "parted_ragged/missing_segment_nulls", test_missing_segment_nulls, pr_setup, pr_teardown },
    { "parted_ragged/null_image_shapes",    test_null_image_shapes,    pr_setup, pr_teardown },
    { "parted_ragged/null_image_writer",    test_null_image_is_writer_output, pr_setup, pr_teardown },
    { "parted_ragged/lazy_inherits_gen0",   test_lazy_inherits_gen0,   pr_setup, pr_teardown },
    { "parted_ragged/lazy_open",            test_lazy_open,            pr_setup, pr_teardown },
    { "parted_ragged/lazy_save",            test_lazy_save,            pr_setup, pr_teardown },
    { NULL, NULL, NULL, NULL },
};
