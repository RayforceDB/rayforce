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
#include "mem/heap.h"
#include "table/sym.h"
#include "core/runtime.h"
#include "store/enc.h"
#include "store/encfmt.h"
#include "store/fsst.h"
#include "store/col.h"
#include "store/encw.h"
#include "store/enccol.h"
#include "core/pool.h"         /* the first-touch race */
#include "core/timer.h"        /* its barrier deadline */
#include "store/encidx.h"     /* ray_enc_idx_dict_t, ray_enc_dict_validate */
#include "store/colrange.h"
#include "vec/str.h"
#include "table/table.h"
#include "lang/env.h"
#include "lang/format.h"
#include "store/splay.h"
#include "ops/idxop.h"
#include "ops/internal.h"     /* ray_exec_test_str_sel */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ST_TMP "/tmp/rayforce_encstr"        /* always through ray_test_tmp (per-process root) */
/* Buffers a test owns, freed in teardown so an early-returning assertion
 * leaks nothing. */
static ray_enc_buf_t st_buf;
static uint8_t*      st_mem;                 /* malloc'd scratch */
static ray_t*        st_held[8];             /* objects (or errors) a test holds: st_hold */
static ray_col_src_t     st_src;             /* a bound source (st_src_on) */
static bool              st_src_on;
static ray_col_scratch_t st_sc;              /* a range-read scratch (st_sc_on) */
static bool              st_sc_on;
static ray_t* st_hold(ray_t* x) {
    for (int i = 0; i < 8; i++) if (!st_held[i]) { st_held[i] = x; return x; }
    abort();
}
/* x is no longer held (the caller releases it, or holds `by` instead). */
static void st_unhold(ray_t* x, ray_t* by) {
    for (int i = 0; i < 8; i++) if (st_held[i] == x) { st_held[i] = by; return; }
}
/* Before the heap goes: the scratch, the source, then the held objects. */
static void st_release_held(void) {
    if (st_sc_on) { ray_col_scratch_free(&st_sc); st_sc_on = false; }
    if (st_src_on) { ray_col_src_release(&st_src); st_src_on = false; }
    for (int i = 7; i >= 0; i--) {
        if (st_held[i] && RAY_IS_ERR(st_held[i])) ray_error_free(st_held[i]);
        else if (st_held[i]) ray_release(st_held[i]);
        st_held[i] = NULL;
    }
}
static void st_setup(void) {
    ray_heap_init(); (void)ray_sym_init();
    (void)ray_test_rm_rf(ray_test_tmp(ST_TMP)); (void)ray_test_mkdir_p(ray_test_tmp(ST_TMP));
}
static void st_teardown(void) {
    ray_enc_buf_free(&st_buf); st_buf = (ray_enc_buf_t){0};
    free(st_mem); st_mem = NULL;
    st_release_held();
    ray_test_hooks_off(); (void)ray_test_rm_rf(ray_test_tmp(ST_TMP)); ray_sym_destroy(); ray_heap_destroy();
}

static test_result_t test_strdict_body(void) {
    uint64_t codes[RAY_ENC_VEC], out[RAY_ENC_VEC];
    for (int i = 0; i < RAY_ENC_VEC; i++) codes[i] = (uint64_t)((i / 200) % 4);
    ray_enc_buf_t* b = &st_buf;
    TEST_ASSERT_TRUE(ray_enc_strdict_write(codes, RAY_ENC_VEC, b));
    TEST_ASSERT_EQ_I((int64_t)b->len, ray_enc_strdict_size(codes, RAY_ENC_VEC));
    TEST_ASSERT_EQ_I(b->p[0], RAY_ENC_RLE);                                /* codes child: runs */
    ray_enc_strdict_read(b->p, b->len, RAY_ENC_VEC, out);
    TEST_ASSERT_TRUE(memcmp(codes, out, sizeof codes) == 0);
    PASS();
}

static const char* const g_urls[] = {
    "http://example.com/a/b?c=1", "http://example.com/a/b?c=2", "https://shop.example.org/item/42",
    "", "x", "http://example.com/", "a fairly long free text title with words",
};
#define N_URLS 7

static void st_strings(int n, const char** s, uint32_t* len) {
    for (int i = 0; i < n; i++) { s[i] = g_urls[(i * 5) % N_URLS]; len[i] = (uint32_t)strlen(s[i]); }
}

static test_result_t test_fsst_body(void) {
    const char* s[RAY_ENC_VEC]; uint32_t len[RAY_ENC_VEC];
    st_strings(RAY_ENC_VEC, s, len);
    ray_fsst_table_t t;
    TEST_ASSERT_EQ_I(ray_fsst_train((const uint8_t* const*)s, len, RAY_ENC_VEC, &t), 1);
    TEST_ASSERT_TRUE(t.n > 0);
    ray_fsst_index_t ix; ray_fsst_index_build(&t, &ix);
    uint64_t sum = 0; for (int i = 0; i < RAY_ENC_VEC; i++) sum += len[i];
    uint8_t* buf = st_mem = malloc(2 * sum + 1);
    TEST_ASSERT_NOT_NULL(buf);
    uint64_t clen[RAY_ENC_VEC], xlen[RAY_ENC_VEC];
    uint64_t total = ray_enc_fsst_encode(&t, &ix, s, len, RAY_ENC_VEC, buf, clen);
    TEST_ASSERT_TRUE(total < sum);
    ray_enc_buf_t* b = &st_buf;
    TEST_ASSERT_TRUE(ray_enc_fsst_write(clen, RAY_ENC_VEC, buf, total, b));
    TEST_ASSERT_EQ_I((int64_t)b->len, ray_enc_fsst_size(clen, RAY_ENC_VEC, total));
    TEST_ASSERT_EQ_I((int64_t)(b->len & 7), 0);
    const uint8_t* bytes;
    uint64_t c2[RAY_ENC_VEC];
    ray_enc_fsst_parse(b->p, b->len, RAY_ENC_VEC, &t, c2, xlen, &bytes);
    uint64_t at = 0;
    for (int i = 0; i < RAY_ENC_VEC; i++) {
        TEST_ASSERT_EQ_U(c2[i], clen[i]);
        TEST_ASSERT_EQ_U(xlen[i], len[i]);
        char out[64];
        TEST_ASSERT_EQ_I(ray_fsst_decode(&t, bytes + at, (uint32_t)c2[i], (uint8_t*)out), (int64_t)len[i]);
        TEST_ASSERT_TRUE(memcmp(out, s[i], len[i]) == 0);
        at += c2[i];
    }
    TEST_ASSERT_EQ_U(at, total);
    PASS();
}

/* ray_fsst_train's verdict (D3): no string bytes trains no table. */
static test_result_t test_fsst_train_verdict(void) {
    const uint8_t* s[3] = { (const uint8_t*)"", (const uint8_t*)"", (const uint8_t*)"" };
    uint32_t len[3] = { 0, 0, 0 };
    ray_fsst_table_t t; memset(&t, 0xAB, sizeof t);
    TEST_ASSERT_EQ_I(ray_fsst_train(s, len, 3, &t), 0);
    TEST_ASSERT_EQ_I(t.n, 0);
    TEST_ASSERT_EQ_I(ray_fsst_train(s, len, 0, &t), 0);
    TEST_ASSERT_EQ_I(t.n, 0);
    const uint8_t* s1[1] = { (const uint8_t*)"abc" }; uint32_t l1[1] = { 3 };
    TEST_ASSERT_EQ_I(ray_fsst_train(s1, l1, 1, &t), 1);
    TEST_ASSERT_TRUE(t.n > 0);
    PASS();
}

/* ---- the STR writer (Task 2) ---- */
#define STP(p) ray_test_tmp(ST_TMP p)

static ray_t* str_col(int64_t n, const char* (*gen)(int64_t, char*)) {
    ray_t* v = ray_vec_new(RAY_STR, n);
    char buf[256];
    for (int64_t i = 0; i < n; i++) { const char* s = gen(i, buf); v = ray_str_vec_append(v, s, strlen(s)); }
    return v;
}
static const char* gen_lowcard(int64_t i, char* b) { snprintf(b, 64, "category number %lld long", (long long)(i % 37)); return b; }
static const char* gen_urls(int64_t i, char* b) { snprintf(b, 200, "https://www.example.com/path/%lld/item?id=%lld&ref=search", (long long)(i % 5000), (long long)(i * 7919 % 100003)); return b; }
static const char* gen_nullish(int64_t i, char* b) { if (i % 9 == 0) return ""; return gen_lowcard(i, b); }
/* High cardinality in the low-cardinality strings' shape: no dictionary chunk,
 * but an FSST table trained on gen_lowcard compresses them. */
static const char* gen_hc(int64_t i, char* b) { snprintf(b, 64, "category number %lld long", (long long)i); return b; }

/* `path` is already wrapped by ray_test_tmp. */
static int st_desc_enc(const char* path, int64_t vec, ray_enc_desc_t* out) {
    FILE* f = fopen(path, "rb"); if (!f) return -1;
    int64_t c = vec / 64, j = vec % 64;
    uint64_t off; fseek(f, RAY_ENC_DIR_OFF + c * 64, SEEK_SET); if (fread(&off, 8, 1, f) != 1) { fclose(f); return -1; }
    ray_enc_desc_t d; fseek(f, (long)(off + (uint64_t)j * 48), SEEK_SET);
    int ok = fread(&d, 1, 48, f) == 48;
    fclose(f);
    if (!ok) return -1;
    if (out) *out = d;
    return d.encoding;
}
static ray_enc_hdr_t st_hdr(const char* path) {
    ray_enc_hdr_t eh; memset(&eh, 0, sizeof eh);
    FILE* f = fopen(path, "rb"); if (!f) return eh;
    fseek(f, RAY_ENC_HDR_OFF, SEEK_SET); if (fread(&eh, 1, 64, f) != 64) memset(&eh, 0, sizeof eh);
    fclose(f);
    return eh;
}
static ray_enc_dirent_t st_dirent(const char* path, int64_t c) {
    ray_enc_dirent_t de; memset(&de, 0, sizeof de);
    FILE* f = fopen(path, "rb"); if (!f) return de;
    fseek(f, RAY_ENC_DIR_OFF + c * 64, SEEK_SET); if (fread(&de, 1, 64, f) != 64) memset(&de, 0, sizeof de);
    fclose(f);
    return de;
}

/* Low cardinality: STR_DICT with code bounds; directory bounds present. */
static test_result_t test_writer_strdict(void) {
    ray_t* v = str_col(70000, gen_nullish);
    ray_err_t e = ray_col_save_gen(v, STP("/sd"), 2);
    ray_release(v);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    ray_enc_desc_t d;
    TEST_ASSERT_EQ_I(st_desc_enc(STP("/sd"), 0, &d), RAY_ENC_STR_DICT);
    TEST_ASSERT_FALSE(d.flags & RAY_ENC_STAT_ABSENT);
    TEST_ASSERT_TRUE(d.min >= 1 && d.max <= 37 && d.min <= d.max);   /* "" (row 0) is code 0; the bounds cover non-null rows */
    TEST_ASSERT_EQ_I(st_desc_enc(STP("/sd"), 68, NULL), RAY_ENC_STR_DICT);   /* chunk 1 reuses the entries */
    ray_enc_dirent_t de = st_dirent(STP("/sd"), 0);
    TEST_ASSERT_FALSE(de.flags & RAY_ENC_STAT_ABSENT);
    TEST_ASSERT_TRUE(de.min >= 1 && de.max <= 37 && de.min <= de.max);
    ray_enc_hdr_t eh = st_hdr(STP("/sd"));
    TEST_ASSERT_TRUE(eh.side_off != 0);
    /* rule 1: the 37 entries over 12 bytes once; no RAW / FSST rows here */
    uint64_t want = 0; char b[64];
    for (int k = 0; k < 37; k++) { uint64_t l = (uint64_t)snprintf(b, sizeof b, "category number %d long", k); if (l > 12) want += l; }
    TEST_ASSERT_EQ_U(eh.str_pool_bytes, want);
    PASS();
}

/* URL-like strings: FSST; no statistics; the FSST_TABLE side entry. */
static test_result_t test_writer_fsst(void) {
    ray_t* v = str_col(3000, gen_urls);
    ray_err_t e = ray_col_save_gen(v, STP("/fs"), 2);
    ray_release(v);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    ray_enc_desc_t d;
    TEST_ASSERT_EQ_I(st_desc_enc(STP("/fs"), 0, &d), RAY_ENC_FSST);
    TEST_ASSERT_TRUE(d.flags & RAY_ENC_STAT_ABSENT);
    ray_enc_dirent_t de = st_dirent(STP("/fs"), 0);
    TEST_ASSERT_TRUE(de.flags & RAY_ENC_STAT_ABSENT);
    ray_enc_hdr_t eh = st_hdr(STP("/fs"));
    uint64_t want = 0; char b[256];
    for (int64_t i = 0; i < 3000; i++) { uint64_t l = strlen(gen_urls(i, b)); if (l > 12) want += l; }
    TEST_ASSERT_EQ_U(eh.str_pool_bytes, want);                         /* rule 2 */
    FILE* f = fopen(STP("/fs"), "rb"); TEST_ASSERT_NOT_NULL(f);
    uint8_t tb[32]; fseek(f, (long)eh.side_off, SEEK_SET);
    size_t got = fread(tb, 1, 32, f); fclose(f);
    TEST_ASSERT_EQ_I((int)got, 32);
    uint32_t ne; memcpy(&ne, tb, 4); uint16_t k0; memcpy(&k0, tb + 8, 2);
    TEST_ASSERT_EQ_I(ne, 1);
    TEST_ASSERT_EQ_I(k0, RAY_ENC_SIDE_FSST_TABLE);
    PASS();
}

/* Two side entries in kind order, 32-aligned: chunk 0 is a STR_DICT chunk
 * (low cardinality), chunk 1 a plain one (gen_hc, FSST).  A STR_DICT chunk
 * holding an all-null vector (CONST) has no code bounds. */
static test_result_t test_writer_two_entries(void) {
    int64_t n = 65536 + 4096;
    ray_t* v = ray_vec_new(RAY_STR, n);
    char b[256];
    for (int64_t i = 0; i < n; i++) {
        const char* s = i < 1024 ? "" : i < 65536 ? gen_lowcard(i, b) : gen_hc(i, b);
        v = ray_str_vec_append(v, s, strlen(s));
    }
    ray_err_t e = ray_col_save_gen(v, STP("/two"), 2);
    ray_release(v);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_EQ_I(st_desc_enc(STP("/two"), 0, NULL), RAY_ENC_CONST);      /* all null */
    ray_enc_desc_t d;
    TEST_ASSERT_EQ_I(st_desc_enc(STP("/two"), 1, &d), RAY_ENC_STR_DICT);
    TEST_ASSERT_FALSE(d.flags & RAY_ENC_STAT_ABSENT);                       /* the vector keeps its bounds (D5) */
    TEST_ASSERT_EQ_I(st_desc_enc(STP("/two"), 64, NULL), RAY_ENC_FSST);
    TEST_ASSERT_TRUE(st_dirent(STP("/two"), 0).flags & RAY_ENC_STAT_ABSENT);  /* CONST in the chunk */
    TEST_ASSERT_TRUE(st_dirent(STP("/two"), 1).flags & RAY_ENC_STAT_ABSENT);
    ray_enc_hdr_t eh = st_hdr(STP("/two"));
    FILE* f = fopen(STP("/two"), "rb");
    TEST_ASSERT_NOT_NULL(f);
    fseek(f, (long)eh.side_off, SEEK_SET);
    uint8_t tb[64]; size_t got = fread(tb, 1, 56, f); fclose(f);
    TEST_ASSERT_EQ_I((int)got, 56);
    uint32_t ne; memcpy(&ne, tb, 4);
    TEST_ASSERT_EQ_I(ne, 2);
    uint16_t k0, k1; memcpy(&k0, tb + 8, 2); memcpy(&k1, tb + 32, 2);
    TEST_ASSERT_EQ_I(k0, RAY_ENC_SIDE_STR_DICT); TEST_ASSERT_EQ_I(k1, RAY_ENC_SIDE_FSST_TABLE);
    uint64_t o0, o1; memcpy(&o0, tb + 16, 8); memcpy(&o1, tb + 40, 8);
    TEST_ASSERT_EQ_U(o0, 64);
    TEST_ASSERT_EQ_U(o1 % 32, 0);
    PASS();
}

/* ---- the reader (Task 3): side entries, statistics, vector-scope decode ---- */

/* `path` is already wrapped by ray_test_tmp. */
static bool st_read(const char* path, long off, void* b, size_t n) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    bool ok = fseek(f, off, SEEK_SET) == 0 && fread(b, 1, n, f) == n;
    fclose(f);
    return ok;
}
#define ST_READ(path, off, b, n) TEST_ASSERT_TRUE(st_read((path), (long)(off), (b), (n)))
static char st_msg[512];                     /* the last st_mat / st_scan error's message */
/* The error code of loading `path` and materializing it ("" when both pass). */
static const char* st_mat(const char* path) {
    static char code[16];
    st_msg[0] = 0;
    ray_error_clear();
    ray_t* c = ray_col_mmap(path);
    if (!c || RAY_IS_ERR(c)) {
        snprintf(code, sizeof code, "%s", c ? ray_err_code(c) : "null");
        snprintf(st_msg, sizeof st_msg, "%s", ray_error_msg() ? ray_error_msg() : "");
        if (c) ray_error_free(c);
        return code;
    }
    ray_t* m = ray_enccol_materialize(c);
    snprintf(code, sizeof code, "%s", RAY_IS_ERR(m) ? ray_err_code(m) : "");
    if (RAY_IS_ERR(m)) snprintf(st_msg, sizeof st_msg, "%s", ray_error_msg() ? ray_error_msg() : "");
    if (RAY_IS_ERR(m)) ray_error_free(m);
    ray_release(c);
    return code;
}
/* The error code of loading `path` and range-reading every vector (vector
 * scope: each STR_DICT / FSST vector decodes alone), "" when both pass. */
static const char* st_scan(const char* path) {
    static char code[16];
    st_msg[0] = 0;
    ray_error_clear();
    ray_t* c = ray_col_mmap(path);
    if (!c || RAY_IS_ERR(c)) {
        snprintf(code, sizeof code, "%s", c ? ray_err_code(c) : "null");
        snprintf(st_msg, sizeof st_msg, "%s", ray_error_msg() ? ray_error_msg() : "");
        if (c) ray_error_free(c);
        return code;
    }
    ray_col_src_t src;
    ray_t* err = ray_col_src_bind(c, &src);
    if (!err) {
        ray_col_scratch_t sc; ray_col_scratch_init(&sc);
        for (int64_t r = 0; r < src.len && !err; ) {
            ray_col_range_t rv;
            err = ray_col_range(&src, r, src.len - r, &sc, &rv);
            if (!err) r += rv.n;
        }
        ray_col_scratch_free(&sc); ray_col_src_release(&src);
    }
    snprintf(code, sizeof code, "%s", err ? ray_err_code(err) : "");
    if (err) snprintf(st_msg, sizeof st_msg, "%s", ray_error_msg() ? ray_error_msg() : "");
    if (err) ray_error_free(err);
    ray_release(c);
    return code;
}

/* Range reads decode each vector alone (vector scope): chunk 0 is a
 * STR_DICT chunk ("" every 9th row, in band), chunk 1 FSST.  Nothing is
 * materialized, and range reads leave hash32 0. */
static test_result_t test_range_reads_str(void) {
    const char* p = STP("/rr");
    ray_t* v = ray_vec_new(RAY_STR, 70000);
    char b[256];
    for (int64_t i = 0; i < 70000; i++) { const char* s = i >= 65536 ? gen_hc(i, b) : gen_nullish(i, b); v = ray_str_vec_append(v, s, strlen(s)); }
    TEST_ASSERT_EQ_I(ray_col_save_gen(v, p, 2), RAY_OK);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 0, NULL), RAY_ENC_STR_DICT);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 64, NULL), RAY_ENC_FSST);
    ray_t* c = ray_col_mmap(p);
    TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c));
    ray_col_src_t src; TEST_ASSERT_NULL(ray_col_src_bind(c, &src));
    ray_col_scratch_t sc; ray_col_scratch_init(&sc);
    ray_enc_counters_reset();
    bool same = true; int64_t bad = -1;
    for (int64_t r = 0; r < 70000 && same; ) {
        ray_col_range_t rv;
        ray_t* err = ray_col_range(&src, r, 70000 - r, &sc, &rv);
        if (err) { ray_error_free(err); same = false; bad = r; break; }
        for (int64_t k = 0; k < rv.n && same; k++) {
            size_t lb; const char* want = ray_str_vec_get(v, r + k, &lb);
            const ray_str_t* d = (const ray_str_t*)rv.data + k;
            if (d->len != lb || (lb && memcmp(ray_str_t_ptr(d, rv.str_pool), want, lb) != 0) ||
                (lb > RAY_STR_INLINE_MAX && d->hash32 != 0)) { same = false; bad = r + k; }
        }
        r += rv.n;
    }
    ray_enc_counters_t k; ray_enc_counters_get(&k);
    ray_col_scratch_free(&sc); ray_col_src_release(&src); ray_release(c); ray_release(v);
    TEST_ASSERT_FMT(same, "row %lld differs", (long long)bad);
    TEST_ASSERT_EQ_U(k.materialized, 0);
    PASS();
}

/* Ruling 3-1: in vector scope a STR_DICT vector copies each distinct pooled
 * entry once and its rows share the offset.  One 40-byte entry on every row
 * of two vectors (forced STR_DICT: selection would take CONST): each range
 * read needs 40 pool bytes, every row points at them, hash32 stays 0. */
static test_result_t test_range_shared_entry(void) {
    const char* p = STP("/se");
    static const char ent[] = "a forty byte entry repeated on every row";   /* 40 bytes */
    TEST_ASSERT_EQ_U(sizeof ent - 1, 40);
    ray_t* v = ray_vec_new(RAY_STR, 2048);
    for (int i = 0; i < 2048; i++) v = ray_str_vec_append(v, ent, 40);
    ray_encw_test_force_str(RAY_ENC_STR_DICT);
    ray_err_t se = ray_col_save_gen(v, p, 2);
    ray_encw_test_force_str(-1);
    ray_release(v);
    TEST_ASSERT_EQ_I(se, RAY_OK);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 0, NULL), RAY_ENC_STR_DICT);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 1, NULL), RAY_ENC_STR_DICT);
    ray_t* c = ray_col_mmap(p);
    TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c));
    uint64_t pb0 = 0, pb1 = 0;
    ray_t* e0 = ray_enccol_vec_pool_bytes(ray_enccol_of(c), 0, &pb0);
    ray_t* e1 = ray_enccol_vec_pool_bytes(ray_enccol_of(c), 1, &pb1);
    bool sized = !e0 && !e1 && pb0 == 40 && pb1 == 40;
    if (e0) ray_error_free(e0);
    if (e1) ray_error_free(e1);
    ray_col_src_t src; ray_t* be = ray_col_src_bind(c, &src);
    if (be) { ray_error_free(be); ray_release(c); FAIL("bind"); }
    ray_col_scratch_t sc; ray_col_scratch_init(&sc);
    bool same = true, shared = true, nohash = true, cap40 = true; int64_t nread = 0;
    for (int64_t r = 0; r < 2048; ) {
        ray_col_range_t rv;
        ray_t* err = ray_col_range(&src, r, 2048 - r, &sc, &rv);
        if (err) { ray_error_free(err); same = false; break; }
        cap40 = cap40 && sc.pool_cap == 40;
        const ray_str_t* d = (const ray_str_t*)rv.data;
        for (int64_t k = 0; k < rv.n; k++) {
            if (d[k].len != 40 || memcmp(ray_str_t_ptr(&d[k], rv.str_pool), ent, 40) != 0) same = false;
            if (d[k].pool_off != d[0].pool_off) shared = false;
            if (d[k].hash32 != 0) nohash = false;
        }
        r += rv.n; nread += rv.n;
    }
    ray_col_scratch_free(&sc); ray_col_src_release(&src); ray_release(c);
    TEST_ASSERT_TRUE(sized);                              /* the entry's bytes once per vector */
    TEST_ASSERT_EQ_I(nread, 2048);
    TEST_ASSERT_TRUE(same);
    TEST_ASSERT_TRUE(shared);
    TEST_ASSERT_TRUE(nohash);
    TEST_ASSERT_TRUE(cap40);                              /* the scratch pool is sized from them */
    PASS();
}

/* Side-entry and statistics reject rules (before any lookup / decode). */
static test_result_t test_strdict_lookup(void) {
    const char* p = STP("/sr");
    ray_t* v = str_col(5000, gen_lowcard);
    TEST_ASSERT_EQ_I(ray_col_save_gen(v, p, 2), RAY_OK);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 0, NULL), RAY_ENC_STR_DICT);
    ray_enc_hdr_t eh = st_hdr(p);
    const long e0 = (long)eh.side_off + 32;               /* the STR_DICT entry (the only one) */
    TEST_ASSERT_FMT(strcmp(st_mat(p), "") == 0, "materialize: %s", st_msg);
    uint32_t n; ST_READ(p, e0, &n, 4);
    TEST_ASSERT_EQ_U(n, 37);
    /* the lookup of a good file finds its codes (first occurrence) */
    {
        ray_t* c = ray_col_mmap(p);
        TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c));
        int64_t c1 = 7, cx = 7;
        ray_t* e1 = ray_enccol_strdict_code(ray_enccol_of(c), "category number 1 long", 22, &c1);
        ray_t* e2 = ray_enccol_strdict_code(ray_enccol_of(c), "category number 99 long", 23, &cx);
        ray_release(c);
        TEST_ASSERT_NULL(e1); TEST_ASSERT_NULL(e2);
        TEST_ASSERT_EQ_I(c1, 1); TEST_ASSERT_EQ_I(cx, -1);
    }
    ray_release(v);
    PASS();
}

/* ray_encw_test_force_str wins over ray_encw_test_force on STR vectors. */
static test_result_t test_force_str_wins(void) {
    ray_t* v = str_col(3000, gen_urls);                   /* unequal strings: CONST does not apply */
    ray_encw_test_force(RAY_ENC_CONST);
    ray_err_t e1 = ray_col_save_gen(v, STP("/fw1"), 2);
    ray_encw_test_force_str(RAY_ENC_RAW);
    ray_err_t e2 = ray_col_save_gen(v, STP("/fw2"), 2);
    ray_encw_test_force(RAY_ENC_RAW);
    ray_encw_test_force_str(RAY_ENC_FSST);
    ray_err_t e3 = ray_col_save_gen(v, STP("/fw3"), 2);
    ray_encw_test_force_str(-1); ray_encw_test_force(-1);
    ray_release(v);
    TEST_ASSERT_TRUE(e1 != RAY_OK);                                           /* the general force alone: nyi */
    TEST_ASSERT_EQ_I(e2, RAY_OK);
    TEST_ASSERT_EQ_I(st_desc_enc(STP("/fw2"), 0, NULL), RAY_ENC_RAW);
    TEST_ASSERT_EQ_I(e3, RAY_OK);
    TEST_ASSERT_EQ_I(st_desc_enc(STP("/fw3"), 0, NULL), RAY_ENC_FSST);
    TEST_ASSERT_STR_EQ(st_scan(STP("/fw3")), "");
    PASS();
}

/* ---- Task 2b: STR code bounds reach no ordered-statistics consumer ---- */
static ray_runtime_t* st_rt;
static void st_q_setup(void) {
    st_rt = ray_runtime_create(0, NULL);
    (void)ray_test_rm_rf(ray_test_tmp(ST_TMP)); (void)ray_test_mkdir_p(ray_test_tmp(ST_TMP));
}
static void st_q_teardown(void) {
    free(st_mem); st_mem = NULL;
    st_release_held();
    ray_test_hooks_off(); ray_encw_test_force_str(-1); ray_encw_test_force(-1);
    (void)ray_test_rm_rf(ray_test_tmp(ST_TMP)); ray_runtime_destroy(st_rt);
}
/* The query's formatted result; NULL when it fails (message in st_msg). */
static ray_t* st_q_fmt(const char* q) {
    ray_t* r = ray_eval_str(ray_test_tmp(q));
    if (!r || RAY_IS_ERR(r)) {
        snprintf(st_msg, sizeof st_msg, "%s", ray_error_msg() ? ray_error_msg() : "");
        if (r) ray_error_free(r);
        return NULL;
    }
    ray_t* f = ray_fmt(r, 0); ray_release(r);
    return f;
}
/* Evaluate q for its effect: false when it fails (message in st_msg). */
static bool st_q_run(const char* q) {
    st_msg[0] = 0;
    ray_t* r = ray_eval_str(ray_test_tmp(q));
    if (r && RAY_IS_ERR(r)) {
        snprintf(st_msg, sizeof st_msg, "%s", ray_error_msg() ? ray_error_msg() : "");
        ray_error_free(r);
        return false;
    }
    if (r) ray_release(r);
    return true;
}
#define ST_Q_OK(q) TEST_ASSERT_FMT(st_q_run(q), "%s: %s", (q), st_msg)
/* The query's result is the boolean true. */
static bool st_q_true(const char* q) {
    ray_t* r = ray_eval_str(ray_test_tmp(q));
    bool ok = r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8;
    if (r && RAY_IS_ERR(r)) { snprintf(st_msg, sizeof st_msg, "%s", ray_error_msg() ? ray_error_msg() : ""); ray_error_free(r); }
    else if (r) ray_release(r);
    return ok;
}
#define ST_Q_TRUE(q) TEST_ASSERT_FMT(st_q_true(q), "%s: %s", (q), st_msg)
/* The live generation's file of column `col` of the table saved at
 * ST_TMP `rel` (#649 / #713: the table directory holds generations). */
static bool st_live(const char* rel, const char* col, char* out, size_t n) {
    char tmp[256], dir[512];
    snprintf(tmp, sizeof tmp, "%s%s", ST_TMP, rel);
    if (ray_splay_resolve_dir(ray_test_tmp(tmp), dir, sizeof dir) != RAY_OK) return false;
    return (size_t)snprintf(out, n, "%s/%s", dir, col) < n;
}

/* The chokepoint over a three-string column (insertion order z, a, m:
 * codes 0, 1, 2 are not value order), its strings nm[0..2]. */
static test_result_t st_chokepoint(const char* const nm[3]) {
    ray_t* v = ray_vec_new(RAY_STR, 70000);
    for (int64_t i = 0; i < 70000; i++) { const char* x = nm[i % 3]; v = ray_str_vec_append(v, x, strlen(x)); }
    ray_t* tb = ray_table_new(1);
    tb = ray_table_add_col(tb, ray_sym_intern("s", 1), v); ray_release(v);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("W", 1), tb), RAY_OK);
    ray_release(tb);
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/g0/\" W {compress: false})");
    ray_encw_test_force_str(RAY_ENC_STR_DICT);
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/g2/\" W {compress: true})");
    ray_encw_test_force_str(-1);

    /* the accessors, on the generation-2 column */
    ST_Q_OK("(set T (.db.splayed.get \"" ST_TMP "/g2/\"))");
    ray_t* t = st_hold(ray_eval_str("T"));
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    ray_t* encv = ray_table_get_col_enc(t, ray_sym_intern("s", 1));
    TEST_ASSERT_TRUE(encv != NULL);
    ray_enccol_t* e = ray_enccol_of(encv);
    ray_t* be = ray_col_src_bind(encv, &st_src);
    if (be) st_hold(be);
    TEST_ASSERT_TRUE(be == NULL);
    st_src_on = true;
    ray_enc_chunk_stat_t cs;
    TEST_ASSERT_TRUE(ray_col_src_chunk_stat(&st_src, 0, &cs));
    TEST_ASSERT_FALSE(cs.has_minmax);
    TEST_ASSERT_TRUE(cs.min == 0 && cs.max == 0);                         /* no codes behind has_minmax */
    TEST_ASSERT_EQ_I(cs.rows, 65536);
    int64_t mn = 7, mx = 7; uint32_t nn = 0;
    TEST_ASSERT_FALSE(ray_col_src_vec_stat(&st_src, 0, &mn, &mx, &nn));
    ray_enc_col_totals_t tot; ray_enccol_dir_totals(e, &tot);
    TEST_ASSERT_TRUE(tot.mm_partial);
    TEST_ASSERT_TRUE(tot.min_i == INT64_MAX && tot.max_i == INT64_MIN);
    int64_t lo = -1, hi = -1;
    TEST_ASSERT_TRUE(ray_enccol_code_bounds(e, 0, -1, &lo, &hi));
    TEST_ASSERT_TRUE(lo == 0 && hi == 2);
    lo = hi = -1;
    TEST_ASSERT_TRUE(ray_enccol_code_bounds(e, 0, 0, &lo, &hi));
    TEST_ASSERT_TRUE(lo == 0 && hi == 2);
    TEST_ASSERT_FALSE(ray_enccol_code_bounds(e, 5, -1, &lo, &hi));          /* past the last chunk */

    /* the consumers answer as generation 0 does */
    static const char* const qs[] = {
        "(min (at T 's))", "(max (at T 's))",
        "(count (select {from: T where: (< s \"m\")}))",
        "(select {s: s from: T asc: s take: 3})",
        "(select {s: s from: T desc: s take: 3})",
    };
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++) {
        ray_t* f[2] = { NULL, NULL };
        for (int g = 0; g < 2; g++) {
            ST_Q_OK(g ? "(set T (.db.splayed.get \"" ST_TMP "/g2/\"))" : "(set T (.db.splayed.get \"" ST_TMP "/g0/\"))");
            f[g] = st_q_fmt(qs[i]);
            if (f[g]) st_hold(f[g]);
            TEST_ASSERT_FMT(f[g] != NULL, "%s gen %d: %s", qs[i], g ? 2 : 0, st_msg);
        }
        bool same = ray_str_len(f[0]) == ray_str_len(f[1]) && memcmp(ray_str_ptr(f[0]), ray_str_ptr(f[1]), ray_str_len(f[0])) == 0;
        TEST_ASSERT_FMT(same, "%s differs from generation 0", qs[i]);
        st_unhold(f[0], NULL); st_unhold(f[1], NULL);
        ray_release(f[0]); ray_release(f[1]);
    }
    PASS();
}

/* Inline strings: the materializing queries need no pool. */
static test_result_t test_stats_chokepoint(void) {
    static const char* const nm[3] = { "zulu", "alpha", "mike" };
    return st_chokepoint(nm);
}

/* The same over pooled strings (over 12 bytes), which materialize through
 * the dictionary-first pool. */
static test_result_t test_stats_chokepoint_pooled(void) {
    static const char* const nm[3] = { "zulu zulu zulu zulu", "alpha alpha alpha", "mike mike mike mike" };
    return st_chokepoint(nm);
}

/* Carry from the Task 3 review: in a STR_DICT vector's code-to-offset
 * table, codes that are multiples of 2048 spread (the high bits of the
 * product index the slot).  One distinct 20-byte entry per row for 32768
 * rows, then a vector whose rows cycle through the codes k * 2048. */
static test_result_t test_dict_slot_spread(void) {
    const char* p = STP("/sp");
    ray_t* v = st_hold(ray_vec_new(RAY_STR, 34816));
    char b[64];
    for (int64_t i = 0; i < 34816; i++) {
        int64_t k = i < 32768 ? i : ((i - 32768) % 16) * 2048;
        snprintf(b, sizeof b, "entry-%012lld-xx", (long long)k);
        ray_t* w = ray_str_vec_append(v, b, strlen(b));
        st_unhold(v, w); v = w;
    }
    ray_encw_test_force_str(RAY_ENC_STR_DICT);
    ray_err_t se = ray_col_save_gen(v, p, 2);
    ray_encw_test_force_str(-1);
    TEST_ASSERT_EQ_I(se, RAY_OK);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 32, NULL), RAY_ENC_STR_DICT);
    ray_t* c = st_hold(ray_col_mmap(p));
    TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c));
    ray_t* be = ray_col_src_bind(c, &st_src);
    if (be) st_hold(be);
    TEST_ASSERT_NULL(be);
    st_src_on = true;
    ray_col_scratch_init(&st_sc); st_sc_on = true;
    bool same = true; int64_t bad = -1;
    for (int64_t r = 0; r < 34816 && same; ) {
        ray_col_range_t rv;
        ray_t* err = ray_col_range(&st_src, r, 34816 - r, &st_sc, &rv);
        if (err) { ray_error_free(err); same = false; bad = r; break; }
        for (int64_t k = 0; k < rv.n && same; k++) {
            size_t lb; const char* want = ray_str_vec_get(v, r + k, &lb);
            const ray_str_t* d = (const ray_str_t*)rv.data + k;
            if (d->len != lb || memcmp(ray_str_t_ptr(d, rv.str_pool), want, lb) != 0) { same = false; bad = r + k; }
        }
        r += rv.n;
    }
    TEST_ASSERT_FMT(same, "row %lld differs", (long long)bad);
    PASS();
}

/* ---- Task 4: the dictionary-first pool; the DICT index (persisted since P6b) ---- */

/* Two STR vectors hold the same strings, row for row. */
static bool st_same(ray_t* a, ray_t* b) {
    if (!a || !b || RAY_IS_ERR(a) || RAY_IS_ERR(b) || a->type != RAY_STR || b->type != RAY_STR || a->len != b->len)
        return false;
    for (int64_t i = 0; i < a->len; i++) {
        size_t la, lb;
        const char* pa = ray_str_vec_get(a, i, &la);
        const char* pb = ray_str_vec_get(b, i, &lb);
        if (la != lb || (la && memcmp(pa, pb, la) != 0)) return false;
    }
    return true;
}

/* Review focus 2: the decoded pool order, element equality, hash32.  Chunk
 * 0 is a STR_DICT chunk; chunk 1 holds an FSST vector and a CONST vector. */
static test_result_t test_pool_order(void) {
    const char* p = STP("/po");
    int64_t n = 65536 + 2048;
    ray_t* v = st_hold(ray_vec_new(RAY_STR, n));
    char b[256];
    for (int64_t i = 0; i < n; i++) {
        const char* s = i < 65536 ? gen_lowcard(i, b) : i < 65536 + 1024 ? gen_urls(i, b) : "a constant long string value";
        ray_t* w = ray_str_vec_append(v, s, strlen(s));
        st_unhold(v, w); v = w;
    }
    TEST_ASSERT_EQ_I(ray_col_save_gen(v, p, 2), RAY_OK);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 0, NULL), RAY_ENC_STR_DICT);
    int e64 = st_desc_enc(p, 64, NULL);
    TEST_ASSERT_TRUE(e64 == RAY_ENC_FSST || e64 == RAY_ENC_RAW);      /* FSST trained on chunk 0 */
    TEST_ASSERT_EQ_I(st_desc_enc(p, 65, NULL), RAY_ENC_CONST);
    ray_t* c = st_hold(ray_col_mmap(p));
    TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c));
    ray_t* m = ray_enccol_materialize(c);                  /* borrowed: the column's cache */
    if (m && RAY_IS_ERR(m)) st_hold(m);
    TEST_ASSERT_FMT(m && !RAY_IS_ERR(m), "materialize: %s", ray_error_msg() ? ray_error_msg() : "");
    TEST_ASSERT_TRUE(st_same(m, v));
    TEST_ASSERT_FALSE(ray_index_has(m));                   /* a bare file records no DICT (P6b) */
    const char* pool = (const char*)ray_data(m->str_pool);
    TEST_ASSERT_EQ_U((uint64_t)m->str_pool->len, ray_enccol_of(c)->hdr.str_pool_bytes);
    /* the dictionary region: entries over 12 bytes, once, in code order */
    const ray_enc_sdict_t* sd;
    TEST_ASSERT_NULL(ray_enccol_strdict(ray_enccol_of(c), &sd));
    TEST_ASSERT_NOT_NULL(sd);
    uint64_t at = 0;
    for (uint32_t k = 0; k < sd->n; k++) {
        const char* ep; uint32_t el; ray_enc_sdict_entry(sd, k, &ep, &el);
        if (el <= RAY_STR_INLINE_MAX) continue;
        TEST_ASSERT_TRUE(memcmp(pool + at, ep, el) == 0);
        at += el;
    }
    TEST_ASSERT_EQ_U(at, sd->pooled);
    TEST_ASSERT_TRUE(sd->pooled > 0);
    const ray_str_t* s0 = (const ray_str_t*)ray_data(m);
    for (int64_t i = 0; i < 65536; i++)                   /* STR_DICT rows point into the region */
        if (!ray_str_is_inline(&s0[i])) TEST_ASSERT_TRUE(s0[i].pool_off + s0[i].len <= sd->pooled);
    /* the first pooled row of a non-dictionary vector starts right after it */
    int64_t r1 = 65536;
    while (r1 < m->len && ray_str_is_inline(&s0[r1])) r1++;
    TEST_ASSERT_TRUE(r1 < m->len);
    TEST_ASSERT_EQ_U(s0[r1].pool_off, sd->pooled);
    for (int64_t i = 0; i < m->len; i++) {
        const ray_str_t* s = &s0[i];
        if (ray_str_is_inline(s)) continue;
        uint32_t h = (uint32_t)ray_str_t_hash(s, pool); if (!h) h = 1;
        TEST_ASSERT_EQ_U(s->hash32, h);
    }
    PASS();
}

/* The persisted DICT equals generation 0's before materialization (the
 * region through the encoded object) and after it (the attached root,
 * whose codes vector is the code tier's), with nothing decoded for it. */
static test_result_t test_dict_equals_gen0(void) {
    ST_Q_OK("(set S (as 'STR (map (fn [j] (format \"value % of the domain\" (% (* j 7919) 300))) (til 70000))))");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/d0/\" (table [s] (list S)) {compress: false})");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/d2/\" (table [s] (list S)) {compress: true})");
    ray_t* t0 = st_hold(ray_eval_str(ray_test_tmp("(.db.splayed.get \"" ST_TMP "/d0/\")")));
    ray_t* t2 = st_hold(ray_eval_str(ray_test_tmp("(.db.splayed.get \"" ST_TMP "/d2/\")")));
    TEST_ASSERT_TRUE(t0 && !RAY_IS_ERR(t0) && t2 && !RAY_IS_ERR(t2));
    int64_t sym = ray_sym_intern("s", 1);
    ray_t* a = ray_table_col(t0, sym);
    TEST_ASSERT_TRUE(a && !RAY_IS_ERR(a));
    TEST_ASSERT_EQ_I(ray_index_kind(a), RAY_IDX_DICT);
    ray_index_t* x = ray_index_payload(ray_vec_index(a));
    ray_col_meta_t mt;
    TEST_ASSERT_TRUE(ray_table_col_meta(t2, sym, &mt));
    TEST_ASSERT_EQ_I(mt.index_kind, RAY_IDX_DICT);                 /* recorded: metadata, no decode */
    ray_enccol_t* e = ray_enccol_of(ray_table_get_col_enc(t2, sym));
    TEST_ASSERT_NOT_NULL(e);
    ray_enc_counters_reset();
    const ray_enc_idict_t* d = NULL;
    TEST_ASSERT_NULL(ray_enccol_idict(e, &d));
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQ_I(d->n_distinct, x->u.dict.n_distinct);
    TEST_ASSERT_TRUE(memcmp(d->first_occ, ray_data(x->u.dict.first_occ), (size_t)d->n_distinct * 4) == 0);
    for (int64_t r = 0; r < 70000; r += 1000) {                     /* by range, vector scope */
        const int32_t* cd = NULL;
        int64_t n = 70000 - r < 1000 ? 70000 - r : 1000;
        TEST_ASSERT_NULL(ray_enccol_idict_codes(e, r, n, &cd));
        TEST_ASSERT_TRUE(memcmp(cd, (const int32_t*)ray_data(x->u.dict.codes) + r, (size_t)n * 4) == 0);
    }
    ray_t* cv = NULL;
    TEST_ASSERT_NULL(ray_enccol_idict_codes_vec(e, &cv));
    TEST_ASSERT_TRUE(cv->type == RAY_I32 && cv->len == 70000);
    TEST_ASSERT_TRUE(memcmp(ray_data(cv), ray_data(x->u.dict.codes), 70000 * 4) == 0);
    int64_t code = -9;
    char b[64]; int bn = snprintf(b, sizeof b, "value %d of the domain", 7919 % 300);
    TEST_ASSERT_NULL(ray_enccol_idict_code(e, b, (size_t)bn, &code));
    TEST_ASSERT_EQ_I(code, 1);                                       /* row 1's string: code 1 */
    TEST_ASSERT_NULL(ray_enccol_idict_code(e, "absent", 6, &code));
    TEST_ASSERT_EQ_I(code, -1);
    ray_enc_counters_t k; ray_enc_counters_get(&k);
    TEST_ASSERT_EQ_U(k.materialized, 0);
    TEST_ASSERT_EQ_U(k.decoded_bytes, 0);
    /* after materialization: the attached root, sharing the code-tier vector */
    ray_t* m = ray_table_col(t2, sym);
    TEST_ASSERT_TRUE(m && !RAY_IS_ERR(m));
    TEST_ASSERT_EQ_I(ray_index_kind(m), RAY_IDX_DICT);
    ray_index_t* y = ray_index_payload(ray_vec_index(m));
    TEST_ASSERT_TRUE(y->u.dict.codes == cv);
    TEST_ASSERT_EQ_I(y->u.dict.n_distinct, x->u.dict.n_distinct);
    TEST_ASSERT_TRUE(memcmp(ray_data(y->u.dict.first_occ), ray_data(x->u.dict.first_occ), 300 * 4) == 0);
    TEST_ASSERT_TRUE(st_same(m, a));
    PASS();
}

/* HASH + all STR_DICT: HASH, no DICT.  The persisted DICT (P6b, recorded
 * by every save below) + UNIQUE from a heap source
 * and from an encoded passenger source (a generation-2 store resaved): UNIQUE
 * known before materialization (header), .attr.get equal to the source's
 * after it.  A generation-0 passenger source (the generation-0 store
 * resaved) also retains UNIQUE: the generation-0 STR save now persists a
 * marker-only UNIQUE index, so the resaved DICT and .attr.get match the
 * generation-0 source.  A short column (< 65536 rows) answers no index without
 * decoding. */
static test_result_t test_dict_variants(void) {
    /* low cardinality, long strings: every chunk is a STR_DICT chunk */
    ST_Q_OK("(set S (as 'STR (map (fn [j] (format \"value % of the domain\" (% (* j 7919) 300))) (til 70000))))");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/h2/\" (table [s] (list (.idx.hash S))) {compress: true})");
    char fh[600]; TEST_ASSERT_TRUE(st_live("/h2", "s", fh, sizeof fh));
    for (int c = 0; c < 2; c++) TEST_ASSERT_FALSE(st_dirent(fh, c).flags & RAY_ENC_STAT_ABSENT);
    ray_t* t = st_hold(ray_eval_str(ray_test_tmp("(.db.splayed.get \"" ST_TMP "/h2/\")")));
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    ray_t* col = ray_table_col(t, ray_sym_intern("s", 1));
    TEST_ASSERT_TRUE(col && !RAY_IS_ERR(col));
    TEST_ASSERT_EQ_I(ray_index_kind(col), RAY_IDX_HASH);                 /* HASH, no DICT */
    st_unhold(t, NULL); ray_release(t);
    /* UNIQUE: distinct strings forced to STR_DICT (selection would pick FSST) */
    ST_Q_OK("(set U (.attr.set 'unique (as 'STR (map (fn [j] (format \"unique key %\" j)) (til 70000)))))");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/u0/\" (table [s] (list U)) {compress: false})");
    ray_encw_test_force_str(RAY_ENC_STR_DICT);
    /* 70000 distinct strings: a save leaves the DICT out by its size (#1094,
     * test_idict_kept_iff_fits) unless index: true; the subject here is a
     * DICT with UNIQUE */
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/u2/\" (table [s] (list U)) {compress: true index: true})");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/uq/\" (.db.splayed.get \"" ST_TMP "/u2/\") {compress: true index: true})");   /* encoded passenger */
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/up/\" (.db.splayed.get \"" ST_TMP "/u0/\") {compress: true index: true})");   /* generation-0 passenger */
    ray_encw_test_force_str(-1);
    static const struct { const char* dir; bool unique; const char* ref; } vs[3] = {
        { "/u2", true,  "U" },
        { "/uq", true,  "U" },
        { "/up", true,  "(at (.db.splayed.get \"" ST_TMP "/u0/\") 's)" },
    };
    for (int d = 0; d < 3; d++) {
        char fl[600]; TEST_ASSERT_TRUE(st_live(vs[d].dir, "s", fl, sizeof fl));
        for (int c = 0; c < 2; c++) TEST_ASSERT_FALSE(st_dirent(fl, c).flags & RAY_ENC_STAT_ABSENT);
        char q[300]; snprintf(q, sizeof q, "(.db.splayed.get \"%s%s/\")", ST_TMP, vs[d].dir);
        t = st_hold(ray_eval_str(ray_test_tmp(q)));
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        ray_col_meta_t m;
        ray_enc_counters_reset();
        TEST_ASSERT_TRUE(ray_table_col_meta(t, ray_sym_intern("s", 1), &m));
        TEST_ASSERT_FMT(m.unique == vs[d].unique, "%s: unique %d", vs[d].dir, (int)m.unique);
        ray_enc_counters_t k; ray_enc_counters_get(&k);
        TEST_ASSERT_EQ_U(k.materialized, 0);
        col = ray_table_col(t, ray_sym_intern("s", 1));
        TEST_ASSERT_TRUE(col && !RAY_IS_ERR(col));
        TEST_ASSERT_EQ_I(ray_index_kind(col), RAY_IDX_DICT);
        TEST_ASSERT_EQ_I(!!(ray_index_payload(ray_vec_index(col))->markers & RAY_MARK_UNIQUE), vs[d].unique);
        TEST_ASSERT_EQ_I(ray_index_payload(ray_vec_index(col))->u.dict.n_distinct, 70000);
        st_unhold(t, NULL); ray_release(t);
        char qa[700];                                     /* .attr.get equal to the source's */
        snprintf(qa, sizeof qa, "(== (count (.attr.get %s)) (count (.attr.get (at (.db.splayed.get \"%s%s/\") 's))))",
                 vs[d].ref, ST_TMP, vs[d].dir);
        ST_Q_TRUE(qa);
        snprintf(qa, sizeof qa, "(all (== (.attr.get %s) (.attr.get (at (.db.splayed.get \"%s%s/\") 's))))",
                 vs[d].ref, ST_TMP, vs[d].dir);
        ST_Q_TRUE(qa);
    }
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/sh/\" (table [s] (list (take [\"a\" \"b\"] 5000))) {compress: true})");
    t = st_hold(ray_eval_str(ray_test_tmp("(.db.splayed.get \"" ST_TMP "/sh/\")")));
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_NOT_NULL(ray_table_get_col_enc(t, ray_sym_intern("s", 1)));
    ray_enc_counters_reset();
    ray_t* ix = (ray_t*)1;
    ray_t* ie = ray_table_col_index(t, ray_sym_intern("s", 1), &ix);
    if (ie) st_hold(ie);
    TEST_ASSERT_NULL(ie);
    TEST_ASSERT_NULL(ix);
    ray_enc_counters_t k; ray_enc_counters_get(&k);
    TEST_ASSERT_EQ_U(k.materialized, 0);
    PASS();
}

/* Vector scope through a query: a filter whose survivors are all in vector
 * 1 gathers only vector 1's slices, and nothing is materialized. */
static test_result_t test_fsst_scopes_query(void) {
    ST_Q_OK("(set S (as 'STR (map (fn [j] (format \"https://www.example.com/path/%/item?id=%&ref=search\" (% j 5000) (% (* j 7919) 100003))) (til 2048))))");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/fq/\" (table [s v] (list S (til 2048))) {compress: true})");
    char p[600]; TEST_ASSERT_TRUE(st_live("/fq", "s", p, sizeof p));
    ray_enc_desc_t d; TEST_ASSERT_EQ_I(st_desc_enc(p, 0, &d), RAY_ENC_FSST);
    ST_Q_OK("(set T (.db.splayed.get \"" ST_TMP "/fq/\"))");
    ray_enc_counters_reset();
    ST_Q_TRUE("(all (== (at (select {s: s from: T where: (>= v 1024)}) 's) (at S (+ 1024 (til 1024)))))");
    ray_enc_counters_t k; ray_enc_counters_get(&k);
    TEST_ASSERT_EQ_U(k.materialized, 0);
    PASS();
}

/* ---- Task 4b: STR_DICT helpers shared by later tests ---- */

#define SF_ROWS 70000

/* "" rows: an ordinary entry; the code of "" resolves; equality with the
 * generation-0 DICT holds. */
static test_result_t test_dict_inband_nulls(void) {
    ST_Q_OK("(set S (as 'STR (map (fn [j] (if (== 0 (% j 5)) \"\" (format \"value % of the domain\" (% j 300)))) (til 70000))))");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/n0/\" (table [s] (list S)) {compress: false})");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/n2/\" (table [s] (list S)) {compress: true})");
    ray_t* t0 = st_hold(ray_eval_str(ray_test_tmp("(.db.splayed.get \"" ST_TMP "/n0/\")")));
    ray_t* t2 = st_hold(ray_eval_str(ray_test_tmp("(.db.splayed.get \"" ST_TMP "/n2/\")")));
    TEST_ASSERT_TRUE(t0 && !RAY_IS_ERR(t0) && t2 && !RAY_IS_ERR(t2));
    int64_t sym = ray_sym_intern("s", 1);
    ray_enccol_t* e = ray_enccol_of(ray_table_get_col_enc(t2, sym));
    TEST_ASSERT_NOT_NULL(e);
    int64_t code = -9;
    TEST_ASSERT_NULL(ray_enccol_idict_code(e, "", 0, &code));
    TEST_ASSERT_EQ_I(code, 0);                                       /* row 0 is "" */
    const ray_enc_idict_t* d = NULL;
    TEST_ASSERT_NULL(ray_enccol_idict(e, &d));
    TEST_ASSERT_TRUE(d && d->ent->null_code == 0);
    ray_t* a = ray_table_col(t0, sym);
    TEST_ASSERT_TRUE(a && !RAY_IS_ERR(a));
    ray_index_t* x = ray_index_payload(ray_vec_index(a));
    TEST_ASSERT_EQ_I(d->n_distinct, x->u.dict.n_distinct);
    ray_t* cv = NULL;
    TEST_ASSERT_NULL(ray_enccol_idict_codes_vec(e, &cv));
    TEST_ASSERT_TRUE(memcmp(ray_data(cv), ray_data(x->u.dict.codes), 70000 * 4) == 0);
    TEST_ASSERT_TRUE(memcmp(d->first_occ, ray_data(x->u.dict.first_occ), (size_t)d->n_distinct * 4) == 0);
    PASS();
}

/* OOM in each tier: oom, nothing cached, the retry succeeds; allocator
 * accounting back at its start after each failure. */
static test_result_t test_dict_oom_retry(void) {
    ST_Q_OK("(set S (as 'STR (map (fn [j] (format \"value % of the domain\" (% (* j 7919) 300))) (til 70000))))");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/o/\" (table [s] (list S)) {compress: true})");
    char p[600]; TEST_ASSERT_TRUE(st_live("/o", "s", p, sizeof p));
    ray_t* c = st_hold(ray_col_mmap(p));
    TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c));
    ray_enccol_t* e = ray_enccol_of(c);
    const ray_enc_idict_t* d = NULL;
    ray_mem_stats_t m0, m1;
    ray_mem_stats(&m0);
    ray_enccol_test_fail_alloc(1);
    ray_t* e1 = ray_enccol_idict(e, &d);
    ray_enccol_test_fail_alloc(0);
    TEST_ASSERT_TRUE(e1 && strcmp(ray_err_code(e1), "oom") == 0); ray_error_free(e1);
    TEST_ASSERT_NULL(d);
    ray_mem_stats(&m1);
    TEST_ASSERT_EQ_U(m1.bytes_allocated, m0.bytes_allocated);
    TEST_ASSERT_NULL(ray_enccol_idict(e, &d));
    TEST_ASSERT_NOT_NULL(d);
    ray_t* cv = NULL;
    ray_mem_stats(&m0);
    ray_enccol_test_fail_alloc(1);
    ray_t* e2 = ray_enccol_idict_codes_vec(e, &cv);
    ray_enccol_test_fail_alloc(0);
    TEST_ASSERT_TRUE(e2 && strcmp(ray_err_code(e2), "oom") == 0); ray_error_free(e2);
    TEST_ASSERT_NULL(cv);
    ray_mem_stats(&m1);
    TEST_ASSERT_EQ_U(m1.bytes_allocated, m0.bytes_allocated);
    TEST_ASSERT_NULL(ray_enccol_idict_codes_vec(e, &cv));
    TEST_ASSERT_TRUE(cv && cv->len == 70000);
    /* the warm answer: rows, codes, first occurrences */
    ray_t* warm = ray_enccol_materialize(c);
    TEST_ASSERT_TRUE(warm && !RAY_IS_ERR(warm) && ray_index_kind(warm) == RAY_IDX_DICT);
    TEST_ASSERT_TRUE(ray_index_payload(ray_vec_index(warm))->u.dict.codes == cv);
    /* every injection point of a materialization on a fresh column: oom,
     * nothing leaked once the column goes, and the retry equals the warm
     * answer; the DICT's own points are among them (P6's sweep) */
    bool done = false;
    int dict_tier = 0, dict_root = 0, dict_gate = 0;
    for (int nth = 1; nth <= 64 && !done; nth++) {
        ray_mem_stats(&m0);
        ray_t* fc = ray_col_mmap(p);
        TEST_ASSERT_TRUE(fc && !RAY_IS_ERR(fc));
        ray_error_clear();
        ray_enccol_test_fail_alloc(nth);
        ray_t* r = ray_enccol_materialize(fc);
        ray_enccol_test_fail_alloc(0);
        if (r && RAY_IS_ERR(r)) {
            const char* msg = ray_error_msg() ? ray_error_msg() : "";
            const bool oom = strcmp(ray_err_code(r), "oom") == 0;
            if (strstr(msg, "index parse")) dict_gate++;
            else if (strstr(msg, "DICT index")) dict_root++;
            else if (strstr(msg, "DICT") && !strstr(msg, "STR_DICT")) dict_tier++;   /* not the side entry */
            ray_error_free(r);
            if (!oom) ray_release(fc);
            TEST_ASSERT_FMT(oom, "nth %d: not oom", nth);
            r = ray_enccol_materialize(fc);                 /* the retry */
        } else {
            done = true;
        }
        bool same = r && !RAY_IS_ERR(r) && st_same(r, warm) && ray_index_kind(r) == RAY_IDX_DICT;
        if (same) {
            const ray_index_t* a = ray_index_payload(ray_vec_index(r));
            const ray_index_t* b = ray_index_payload(ray_vec_index(warm));
            same = a->u.dict.n_distinct == b->u.dict.n_distinct &&
                   memcmp(ray_data(a->u.dict.codes), ray_data(b->u.dict.codes), 70000 * 4) == 0 &&
                   memcmp(ray_data(a->u.dict.first_occ), ray_data(b->u.dict.first_occ), 300 * 4) == 0;
        }
        if (r && RAY_IS_ERR(r)) ray_error_free(r);
        ray_release(fc);
        ray_mem_stats(&m1);
        TEST_ASSERT_FMT(same, "nth %d: retry differs from the warm answer", nth);
        TEST_ASSERT_FMT(m1.bytes_allocated == m0.bytes_allocated, "nth %d: %llu vs %llu", nth,
                        (unsigned long long)m1.bytes_allocated, (unsigned long long)m0.bytes_allocated);
    }
    TEST_ASSERT_TRUE(done);
    TEST_ASSERT_EQ_I(dict_gate, 1);              /* the attach's gate */
    TEST_ASSERT_EQ_I(dict_root, 2);              /* first_occ, then the root */
    TEST_ASSERT_EQ_I(dict_tier, 2);              /* the entry tier, the code tier */
    PASS();
}


/* ---- Task 5: STR equality and inequality in filters ---- */

/* ST_Q_OK for a long local query text: the message is cut */
#define ST_Q_OK_N(q) TEST_ASSERT_FMT(st_q_run(q), "%.400s: %.400s", (q), st_msg)

/* The generation-2 run's counters of st_same_q: materializations, decoded
 * bytes, and the STR selections it answered (a first conjunct, a
 * refinement). */
typedef struct { uint64_t mat, dec, sel, refine; } st_fk_t;

/* q (table T) on <name>0 and <name>2 (`load` formats the load of the
 * table directory): equal formatted results; the generation-0 run takes
 * no STR selection; the generation-2 run's counters into *k. */
static test_result_t st_same_load(const char* name, const char* load, const char* q, st_fk_t* k) {
    char buf[1024], ld[700];
    ray_t* out[2] = { NULL, NULL };
    for (int g = 0; g < 2; g++) {
        snprintf(ld, sizeof ld, load, ST_TMP, name, g ? 2 : 0);
        snprintf(buf, sizeof buf, "(set T %s)", ld);
        ST_Q_OK_N(buf);
        ray_enc_counters_reset();
        const uint64_t s0 = ray_exec_test_str_sel(0), r0 = ray_exec_test_str_sel(1);
        out[g] = st_q_fmt(q);
        TEST_ASSERT_FMT(out[g] != NULL, "%s gen %d: %s", q, g ? 2 : 0, st_msg);
        st_hold(out[g]);
        ray_enc_counters_t c; ray_enc_counters_get(&c);
        const uint64_t ds = ray_exec_test_str_sel(0) - s0, dr = ray_exec_test_str_sel(1) - r0;
        if (!g) TEST_ASSERT_FMT(ds == 0 && dr == 0, "%s: generation 0 took the STR selection", q);
        else if (k) *k = (st_fk_t){ c.materialized, c.decoded_bytes, ds, dr };
    }
    TEST_ASSERT_FMT(ray_str_len(out[0]) == ray_str_len(out[1]) &&
                    memcmp(ray_str_ptr(out[0]), ray_str_ptr(out[1]), ray_str_len(out[0])) == 0,
                    "%s differs: %.*s vs %.*s", q, (int)ray_str_len(out[0]), ray_str_ptr(out[0]),
                    (int)ray_str_len(out[1]), ray_str_ptr(out[1]));
    for (int g = 0; g < 2; g++) { st_unhold(out[g], NULL); ray_release(out[g]); }
    PASS();
}
#define ST_SPLAY_LOAD "(.db.splayed.get \"%s/%s%d/\")"
static test_result_t st_same_q(const char* name, const char* q, st_fk_t* k) {
    return st_same_load(name, ST_SPLAY_LOAD, q, k);
}
#define ST_SAME(name, q, k) do { test_result_t r_ = st_same_q((name), (q), (k)); \
    if (r_.status != TEST_PASS) return r_; } while (0)
#define ST_SAME_P(name, q, k) do { test_result_t r_ = st_same_load((name), "(.db.parted.get \"%s/%s%d\" 't)", (q), (k)); \
    if (r_.status != TEST_PASS) return r_; } while (0)

/* Table text `tbl` saved as <name>0 (generation 0) and <name>2. */
static test_result_t st_save2(const char* name, const char* tbl) {
    char q[4096];
    snprintf(q, sizeof q, "(set W %s)", tbl); ST_Q_OK_N(q);
    snprintf(q, sizeof q, "(.db.splayed.set \"" ST_TMP "/%s0/\" W {compress: false})", name); ST_Q_OK_N(q);
    snprintf(q, sizeof q, "(.db.splayed.set \"" ST_TMP "/%s2/\" W {compress: true})", name); ST_Q_OK_N(q);
    PASS();
}
#define ST_SAVE2(name, tbl) do { test_result_t r_ = st_save2((name), (tbl)); \
    if (r_.status != TEST_PASS) return r_; } while (0)

/* vectors 0..63 URL-like (FSST, its table trained on them), 64..127 low
 * cardinality (STR_DICT), 128.. short distinct strings (not STR_DICT); ""
 * every 97th row; f a U8 flag */
#define ST_FL_TABLE "(table [s v f] (list (as 'STR (map (fn [j] (if (== 0 (% j 97)) \"\" " \
    "(if (< j 65536) (format \"https://www.example.com/path/%/item?id=%&ref=search\" (% j 5000) (% (* j 7919) 100003)) " \
    "(if (< j 131072) (format \"cat % x\" (% j 37)) (format \"u%\" j))))) (til 140000))) (til 140000) (as 'U8 (% (til 140000) 3))))"
#define ST_FL_URL "https://www.example.com/path/1000/item?id=18763&ref=search"

static test_result_t test_filter_strdict(void) {
    /* subject: STR_DICT codes and bounds; the persisted DICT would answer (P6b) */
    ray_col_test_no_dict(true);
    ST_SAVE2("fl", ST_FL_TABLE);
    ray_col_test_no_dict(false);
    char p[600]; TEST_ASSERT_TRUE(st_live("/fl2", "s", p, sizeof p));
    TEST_ASSERT_EQ_I(st_hdr(p).index_kind, 0);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 0, NULL), RAY_ENC_FSST);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 64, NULL), RAY_ENC_STR_DICT);
    TEST_ASSERT_TRUE(st_desc_enc(p, 128, NULL) != RAY_ENC_STR_DICT);
    st_fk_t k;
    ST_SAME("fl", "(count (select {from: T where: (== s \"cat 5 x\")}))", &k);
    TEST_ASSERT_EQ_U(k.mat, 0);
    TEST_ASSERT_EQ_U(k.sel, 1);
    ST_SAME("fl", "(count (select {from: T where: (!= s \"cat 5 x\")}))", &k);
    TEST_ASSERT_EQ_U(k.mat, 0);
    TEST_ASSERT_EQ_U(k.sel, 1);
    ST_SAME("fl", "(count (select {from: T where: (== \"cat 5 x\" s)}))", &k);   /* the constant first */
    TEST_ASSERT_EQ_U(k.sel, 1);
    /* absent everywhere: the STR_DICT chunk decided, the FSST vectors decoded */
    ST_SAME("fl", "(count (select {from: T where: (== s \"nope\")}))", &k);
    TEST_ASSERT_EQ_U(k.mat, 0);
    TEST_ASSERT_TRUE(k.dec > 0);
    ST_SAME("fl", "(count (select {from: T where: (!= s \"nope\")}))", &k);
    TEST_ASSERT_EQ_U(k.mat, 0);
    /* an FSST-chunk value; the select returns rows by range gather */
    ST_SAME("fl", "(select {v: v from: T where: (== s \"" ST_FL_URL "\")})", &k);
    TEST_ASSERT_EQ_U(k.mat, 0);
    ST_SAME("fl", "(select {v: v s: s from: T where: (== s \"cat 36 x\")})", &k);
    TEST_ASSERT_EQ_U(k.mat, 0);
    /* nulls (""): byte equality, both sides */
    ST_SAME("fl", "(count (select {from: T where: (== s \"\")}))", &k);
    TEST_ASSERT_EQ_U(k.mat, 0);
    TEST_ASSERT_EQ_U(k.sel, 1);
    ST_SAME("fl", "(count (select {from: T where: (!= s \"\")}))", &k);
    TEST_ASSERT_EQ_U(k.mat, 0);
    PASS();
}

/* Only the STR_DICT chunk: code bounds decide the vectors, nothing decoded. */
static test_result_t test_filter_decided(void) {
    /* subject: STR_DICT codes and bounds; the persisted DICT would answer (P6b) */
    ray_col_test_no_dict(true);
    ST_SAVE2("fd", "(table [s] (list (as 'STR (map (fn [j] (format \"cat % x\" (% j 37))) (til 70000)))))");
    ST_SAVE2("fz", "(table [s] (list (as 'STR (at [\"z\" \"a\" \"m\"] (% (til 70000) 3)))))");
    ray_col_test_no_dict(false);
    char p[600]; TEST_ASSERT_TRUE(st_live("/fd2", "s", p, sizeof p));
    TEST_ASSERT_EQ_I(st_hdr(p).index_kind, 0);
    st_fk_t k;
    ST_SAME("fd", "(count (select {from: T where: (== s \"not a category\")}))", &k);
    TEST_ASSERT_EQ_U(k.mat, 0);
    TEST_ASSERT_EQ_U(k.dec, 0);
    ST_SAME("fd", "(count (select {from: T where: (== s \"cat 3 x\")}))", &k);
    TEST_ASSERT_EQ_U(k.mat, 0);
    TEST_ASSERT_EQ_U(k.dec, 0);                                       /* codes compared, not strings */
    ST_SAME("fd", "(count (select {from: T where: (!= s \"cat 3 x\")}))", &k);
    TEST_ASSERT_EQ_U(k.dec, 0);
    /* the `z, a, m` column of compress_str.rfl: code order is not value order */
    TEST_ASSERT_TRUE(st_live("/fz2", "s", p, sizeof p));
    TEST_ASSERT_EQ_I(st_hdr(p).index_kind, 0);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 0, NULL), RAY_ENC_STR_DICT);
    ST_SAME("fz", "(count (select {from: T where: (== s \"a\")}))", &k);
    TEST_ASSERT_EQ_U(k.mat, 0);
    TEST_ASSERT_EQ_U(k.dec, 0);
    ST_SAME("fz", "(count (select {from: T where: (== s \"b\")}))", &k);   /* between codes, absent */
    TEST_ASSERT_EQ_U(k.dec, 0);
    ST_SAME("fz", "(count (select {from: T where: (!= s \"m\")}))", &k);
    TEST_ASSERT_EQ_U(k.dec, 0);
    PASS();
}

/* Chained conjuncts (ruling R1): the optimizer splits the WHERE, runs the
 * conjunct it ranks most selective first (opt.c filter_rank_key: a STR
 * `==` ranks first, a STR `!=` after any equality and a narrow flag), and a
 * later STR conjunct refines the installed selection
 * (exec_pred_refine_selection), on codes.  Generation-0 equal, nothing
 * materialized, every query through a STR selection; `refines` marks the
 * queries whose STR conjunct runs second. */
static test_result_t test_filter_chained(void) {
    /* subject: STR_DICT codes and bounds; the persisted DICT would answer (P6b) */
    ray_col_test_no_dict(true);
    ST_SAVE2("fc", ST_FL_TABLE);
    ray_col_test_no_dict(false);
    { char p[600]; TEST_ASSERT_TRUE(st_live("/fc2", "s", p, sizeof p)); TEST_ASSERT_EQ_I(st_hdr(p).index_kind, 0); }
    static const struct { const char* q; bool refines; } qs[] = {
        /* the brief's pair: the STR equality ranks first either way */
        { "(count (select {from: T where: (and (> v 100) (== s \"cat 5 x\"))}))", false },
        { "(count (select {from: T where: (and (== s \"cat 5 x\") (> v 100))}))", false },
        { "(count (select {from: T where: (and (< v 70000) (!= s \"cat 5 x\"))}))", false },
        { "(count (select {from: T where: (and (>= v 60000) (== s \"\"))}))", false },
        /* the STR conjunct second */
        /* v < 3000 keeps three vectors of the chunk statistics: the chain
         * runs over them (exec_filter_chain_prune), the STR equality
         * refining that selection */
        { "(select {v: v from: T where: (and (< v 3000) (== s \"cat 5 x\"))})", true },
        { "(count (select {from: T where: (and (== f 1) (!= s \"\"))}))", true },
        { "(count (select {from: T where: (and (!= s \"\") (== f 1))}))", true },
        { "(count (select {from: T where: (and (== f 2) (!= s \"cat 5 x\"))}))", true },
        { "(count (select {from: T where: (and (== f 0) (!= s \"" ST_FL_URL "\"))}))", true },
        { "(count (select {from: T where: (and (in v [5 97 1000 70005 70006 131100 139999]) (!= s \"\"))}))", true },
        { "(select {v: v s: s from: T where: (and (in v [5 97 1000 70005 70006 131100 139999]) (!= s \"cat 6 x\"))})", true },
        { "(count (select {from: T where: (and (== s \"cat 5 x\") (!= s \"cat 6 x\"))}))", true },
        { "(count (select {from: T where: (and (== s \"cat 5 x\") (== s \"cat 6 x\"))}))", true },
        { "(count (select {from: T where: (and (== s \"cat 5 x\") (== s \"cat 5 x\"))}))", true },
        { "(count (select {from: T where: (and (== f 1) (!= s \"nope\"))}))", true },
        { "(count (select {from: T where: (and (== f 1) (> v 130000) (!= s \"\"))}))", true },
    };
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++) {
        st_fk_t k;
        ST_SAME("fc", qs[i].q, &k);
        TEST_ASSERT_FMT(k.mat == 0, "%s: %llu materializations", qs[i].q, (unsigned long long)k.mat);
        TEST_ASSERT_FMT(k.sel + k.refine >= 1, "%s: no STR selection", qs[i].q);
        if (qs[i].refines) TEST_ASSERT_FMT(k.refine == 1, "%s: %llu refinements", qs[i].q, (unsigned long long)k.refine);
        else TEST_ASSERT_FMT(k.sel == 1 && k.refine == 0, "%s: %llu first conjuncts, %llu refinements", qs[i].q,
                             (unsigned long long)k.sel, (unsigned long long)k.refine);
    }
    PASS();
}

/* Parted: two encoded partitions with their own dictionaries (a code of
 * one is not a code of the other), a generation-0 partition and a ragged
 * partition without the column (a synthetic all-null segment), each
 * against the same partitions saved as generation 0. */
static test_result_t test_filter_parted(void) {
    static const char* const parts[4] = {
        "(table [v s] (list (til 70000) (as 'STR (map (fn [j] (format \"cat % x\" (% j 37))) (til 70000)))))",
        "(table [v s] (list (til 3000) (as 'STR (map (fn [j] (if (== 0 (% j 7)) \"\" (format \"cat % x\" (% (+ j 11) 41)))) (til 3000)))))",
        "(table [v s] (list (til 5000) (as 'STR (map (fn [j] (format \"https://www.example.com/path/%/item?id=%&ref=search\" (% j 999) j)) (til 5000)))))",
        "(table [v] (list (til 2000)))",
    };
    /* subject: STR_DICT codes and bounds; the persisted DICT would answer (P6b) */
    ray_col_test_no_dict(true);
    for (int gen = 0; gen <= 2; gen += 2)
        for (int p = 0; p < 4; p++) {
            char q[1200];
            /* the second partition (p == 1, 2024.01.02) stays generation 0 in the encoded store */
            const bool enc = gen == 2 && p != 1;
            snprintf(q, sizeof q, "(.db.splayed.set \"" ST_TMP "/fp%d/2024.01.0%d/t/\" %s {compress: %s})",
                     gen, p + 1, parts[p], enc ? "true" : "false");
            ST_Q_OK_N(q);
        }
    ray_col_test_no_dict(false);
    { char p[600]; TEST_ASSERT_TRUE(st_live("/fp2/2024.01.01/t", "s", p, sizeof p)); TEST_ASSERT_EQ_I(st_hdr(p).index_kind, 0); }
    static const struct { const char* q; bool refines; } qs[] = {
        { "(count (select {from: T where: (== s \"cat 5 x\")}))", false },
        { "(count (select {from: T where: (!= s \"cat 5 x\")}))", false },
        { "(count (select {from: T where: (== s \"cat 40 x\")}))", false },  /* partition 2 only */
        { "(count (select {from: T where: (== s \"nope\")}))", false },
        { "(count (select {from: T where: (== s \"\")}))", false },  /* partitions 2 and 4 */
        { "(count (select {from: T where: (!= s \"\")}))", false },
        { "(count (select {from: T where: (== s \"https://www.example.com/path/7/item?id=4003&ref=search\")}))", false },
        { "(sum (at (select {from: T where: (== s \"cat 5 x\")}) 'v))", false },
        { "(count (select {from: T where: (and (> v 1000) (== s \"cat 5 x\"))}))", false },
        { "(count (select {from: T where: (and (> v 1000) (!= s \"\"))}))", false },
        { "(count (select {from: T where: (and (in v [0 7 14 1000 2999 4999 69999]) (!= s \"\"))}))", true },
        { "(count (select {from: T where: (and (== v 7) (!= s \"cat 5 x\"))}))", true },
    };
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++) {
        st_fk_t k;
        ST_SAME_P("fp", qs[i].q, &k);
        TEST_ASSERT_FMT(k.mat == 0, "%s: %llu materializations", qs[i].q, (unsigned long long)k.mat);
        /* `refines`: the `in` / `==` on v runs first, the STR conjunct refines */
        if (qs[i].refines) TEST_ASSERT_FMT(k.refine == 1, "%s: %llu refinements", qs[i].q, (unsigned long long)k.refine);
        else TEST_ASSERT_FMT(k.sel == 1 && k.refine == 0, "%s: %llu first conjuncts, %llu refinements", qs[i].q,
                             (unsigned long long)k.sel, (unsigned long long)k.refine);
    }
    PASS();
}

/* Mixed-encoding chunks (D4 / D5 nesting): chunk 0 is not a dictionary
 * chunk and mixes FSST vectors (URLs) with a CONST vector (one string) and
 * an all-null CONST vector; chunk 1 is a STR_DICT chunk holding an all-null
 * CONST vector, so it has no directory bounds over vectors that do. */
#define ST_MX_TABLE "(table [s v] (list (as 'STR (map (fn [j] " \
    "(if (and (>= j 3072) (< j 4096)) \"one constant string for this vector\" " \
    "(if (and (>= j 5120) (< j 6144)) \"\" " \
    "(if (< j 65536) (format \"https://www.example.com/path/%/item?id=%&ref=search\" (% j 5000) (% (* j 7919) 100003)) " \
    "(if (and (>= j 71680) (< j 72704)) \"\" (format \"cat % x\" (% j 37))))))) (til 131072))) (til 131072)))"
static test_result_t test_filter_mixed_chunks(void) {
    /* subject: STR_DICT codes and bounds; the persisted DICT would answer (P6b) */
    ray_col_test_no_dict(true);
    ST_SAVE2("fm", ST_MX_TABLE);
    ray_col_test_no_dict(false);
    char p[600]; TEST_ASSERT_TRUE(st_live("/fm2", "s", p, sizeof p));
    TEST_ASSERT_EQ_I(st_hdr(p).index_kind, 0);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 0, NULL), RAY_ENC_FSST);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 3, NULL), RAY_ENC_CONST);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 5, NULL), RAY_ENC_CONST);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 64, NULL), RAY_ENC_STR_DICT);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 70, NULL), RAY_ENC_CONST);
    TEST_ASSERT_TRUE(st_dirent(p, 0).flags & RAY_ENC_STAT_ABSENT);
    TEST_ASSERT_TRUE(st_dirent(p, 1).flags & RAY_ENC_STAT_ABSENT);   /* not every vector STR_DICT */
    ray_enc_desc_t d; TEST_ASSERT_EQ_I(st_desc_enc(p, 64, &d), RAY_ENC_STR_DICT);
    TEST_ASSERT_FALSE(d.flags & RAY_ENC_STAT_ABSENT);                 /* the vector keeps its bounds */
    static const char* const lits[] = {
        "cat 5 x", "", "one constant string for this vector", "nope",
        "https://www.example.com/path/1000/item?id=18763&ref=search",
    };
    for (size_t i = 0; i < sizeof lits / sizeof *lits; i++)
        for (int ne = 0; ne < 2; ne++) {
            char q[400]; st_fk_t k;
            snprintf(q, sizeof q, "(count (select {from: T where: (%s s \"%s\")}))", ne ? "!=" : "==", lits[i]);
            ST_SAME("fm", q, &k);
            TEST_ASSERT_FMT(k.mat == 0 && k.sel == 1, "%s: %llu materializations, %llu selections", q,
                            (unsigned long long)k.mat, (unsigned long long)k.sel);
        }
    PASS();
}

/* A single-file column whose materialization is published is declined
 * (its STR filter keeps the bool path, which reads it in place): the
 * answer equals generation 0 before and after the materialization. */
static test_result_t test_filter_materialized(void) {
    /* subject: the STR_DICT path declining a published materialization; the
     * persisted DICT serves a materialized column (P6b, idict_filter) */
    ray_col_test_no_dict(true);
    ST_SAVE2("fx", ST_FL_TABLE);
    ray_col_test_no_dict(false);
    { char p[600]; TEST_ASSERT_TRUE(st_live("/fx2", "s", p, sizeof p)); TEST_ASSERT_EQ_I(st_hdr(p).index_kind, 0); }
    static const char* const qs[] = {
        "(count (select {from: T where: (== s \"cat 5 x\")}))",
        "(count (select {from: T where: (!= s \"\")}))",
        "(count (select {from: T where: (and (== f 1) (!= s \"cat 5 x\"))}))",
    };
    for (int mat = 0; mat < 2; mat++)
        for (size_t i = 0; i < sizeof qs / sizeof *qs; i++) {
            if (!mat) {                                   /* not materialized: the STR selection */
                st_fk_t k;
                ST_SAME("fx", qs[i], &k);
                TEST_ASSERT_FMT(k.sel + k.refine == 1, "%s: not through the STR selection", qs[i]);
                continue;
            }
            /* materialize generation 2's column, then filter the same table */
            ST_Q_OK("(set T2 (.db.splayed.get \"" ST_TMP "/fx2/\"))");
            ray_t* t = st_hold(ray_eval_str("T2"));
            TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
            ray_t* encv = ray_table_get_col_enc(t, ray_sym_intern("s", 1));
            TEST_ASSERT_TRUE(encv != NULL);
            ray_t* m = ray_enccol_materialize(encv);              /* borrowed: the column's cache */
            TEST_ASSERT_TRUE(m && !RAY_IS_ERR(m));
            TEST_ASSERT_TRUE(ray_enccol_decoded_peek(encv) != NULL);
            ST_Q_OK("(set T (.db.splayed.get \"" ST_TMP "/fx0/\"))");
            ray_t* a = st_q_fmt(qs[i]);
            TEST_ASSERT_FMT(a != NULL, "%s gen 0: %s", qs[i], st_msg);
            st_hold(a);
            ST_Q_OK("(set T T2)");
            const uint64_t s0 = ray_exec_test_str_sel(0), r0 = ray_exec_test_str_sel(1);
            ray_t* b = st_q_fmt(qs[i]);
            TEST_ASSERT_FMT(b != NULL, "%s materialized: %s", qs[i], st_msg);
            st_hold(b);
            TEST_ASSERT_FMT(ray_exec_test_str_sel(0) == s0 && ray_exec_test_str_sel(1) == r0,
                            "%s: a published materialization took the STR selection", qs[i]);
            TEST_ASSERT_FMT(ray_str_len(a) == ray_str_len(b) && memcmp(ray_str_ptr(a), ray_str_ptr(b), ray_str_len(a)) == 0,
                            "%s differs after materializing", qs[i]);
            st_unhold(a, NULL); ray_release(a); st_unhold(b, NULL); ray_release(b);
            st_unhold(t, NULL); ray_release(t);
        }
    PASS();
}

/* ---- Task 6: group-by on dictionary codes, cross-segment translation ---- */

/* Rewrite column `col` (the column of W) of the table saved at ST_TMP `rel`
 * chunk by chunk through the writer, chunk c's STR vectors forced to
 * forces[c] (-1: selection), into the live generation's file (same type,
 * name and length as the file it replaces). */
static test_result_t st_rewrite(const char* rel, const char* col, int64_t n_chunks, const int* forces) {
    char path[600], tmp[620];
    TEST_ASSERT_TRUE(st_live(rel, col, path, sizeof path));
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    char q[64]; snprintf(q, sizeof q, "(at W '%s)", col);
    ray_t* w = st_hold(ray_eval_str(q));
    TEST_ASSERT_TRUE(w && !RAY_IS_ERR(w) && w->type == RAY_STR);
    const int64_t n = w->len;
    TEST_ASSERT_TRUE(n > (n_chunks - 1) * RAY_ENC_CHUNK && n <= n_chunks * RAY_ENC_CHUNK);
    FILE* f = fopen(tmp, "wb+");
    TEST_ASSERT_TRUE(f != NULL);
    ray_encw_t ew;
    ray_err_t rc = ray_encw_begin(&ew, f, RAY_STR, 0, 0, n, 0, 0, 0);
    const char* pool = w->str_pool ? (const char*)ray_data(w->str_pool) : NULL;
    for (int64_t c = 0; rc == RAY_OK && c < n_chunks; c++) {
        const int64_t m = n - c * RAY_ENC_CHUNK < RAY_ENC_CHUNK ? n - c * RAY_ENC_CHUNK : RAY_ENC_CHUNK;
        ray_encw_test_force_str(forces[c]);
        rc = ray_encw_chunk(&ew, (const ray_str_t*)ray_data(w) + c * RAY_ENC_CHUNK, pool, m);
    }
    ray_encw_test_force_str(-1);
    if (rc == RAY_OK) rc = ray_encw_finish(&ew);
    ray_encw_free(&ew); fclose(f);
    TEST_ASSERT_EQ_I(rc, RAY_OK);
    TEST_ASSERT_EQ_I(rename(tmp, path), 0);
    st_unhold(w, NULL); ray_release(w);
    PASS();
}
#define ST_REWRITE(rel, col, nc, forces) do { test_result_t r_ = st_rewrite((rel), (col), (nc), (forces)); \
    if (r_.status != TEST_PASS) return r_; } while (0)

/* Review focus 7: one hash.  Chunk 0 RAW (the cursor path hashes each
 * ray_str_t), chunk 1 STR_DICT (the remap hashes each entry's bytes), the
 * same three long strings in both: three groups, as generation 0. */
static test_result_t test_remap_hash_parity(void) {
    ST_SAVE2("hp", "(table [s v m] (list (as 'STR (at [\"first long string value\" \"second long string value\" "
                   "\"third long string value\"] (% (til 131072) 3))) (til 131072) (as 'U8 (% (til 131072) 2))))");
    static const int forces[2] = { RAY_ENC_RAW, RAY_ENC_STR_DICT };
    ST_REWRITE("/hp2", "s", 2, forces);
    char p[600]; TEST_ASSERT_TRUE(st_live("/hp2", "s", p, sizeof p));
    TEST_ASSERT_EQ_I(st_desc_enc(p, 0, NULL), RAY_ENC_RAW);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 64, NULL), RAY_ENC_STR_DICT);
    st_fk_t k;
    ST_Q_OK("(set T (.db.splayed.get \"" ST_TMP "/hp2/\"))");
    ST_Q_TRUE("(== 3 (count (select {c: (count v) from: T by: s})))");
    ST_SAME("hp", "(select {c: (count v) from: T by: s})", &k);
    TEST_ASSERT_EQ_U(k.mat, 0);
    ST_SAME("hp", "(select {c: (count v) from: T by: {s: s m: m}})", &k);
    TEST_ASSERT_EQ_U(k.mat, 0);
    PASS();
}

/* Review focus 3: partitions with conflicting codes.  Partition 1 meets
 * "red" first, partition 2 "blue": the same string has different codes,
 * the same code different strings. */
static test_result_t test_cross_segment_codes(void) {
    static const char* const parts[2] = {
        "(table [s v m] (list (as 'STR (at [\"red long value\" \"blue long value\" \"green\"] (% (til 70000) 3))) (til 70000) (as 'U8 (% (til 70000) 2))))",
        "(table [s v m] (list (as 'STR (at [\"blue long value\" \"red long value\" \"amber\"] (% (til 70000) 3))) (til 70000) (as 'U8 (% (til 70000) 2))))",
    };
    /* subject: the STR_DICT remap; the persisted DICT would take the key (P6b) */
    ray_col_test_no_dict(true);
    for (int g = 0; g <= 2; g += 2)
        for (int p = 0; p < 2; p++) {
            char q[1200];
            snprintf(q, sizeof q, "(.db.splayed.set \"" ST_TMP "/cs%d/2024.01.0%d/t/\" %s {compress: %s})",
                     g, p + 1, parts[p], g ? "true" : "false");
            ST_Q_OK_N(q);
        }
    ray_col_test_no_dict(false);
    for (int p = 0; p < 2; p++) {
        char rel[64], f[600];
        snprintf(rel, sizeof rel, "/cs2/2024.01.0%d/t", p + 1);
        TEST_ASSERT_TRUE(st_live(rel, "s", f, sizeof f));
        TEST_ASSERT_EQ_I(st_hdr(f).index_kind, 0);
        TEST_ASSERT_EQ_I(st_desc_enc(f, 0, NULL), RAY_ENC_STR_DICT);
        TEST_ASSERT_EQ_I(st_desc_enc(f, 64, NULL), RAY_ENC_STR_DICT);
    }
    /* `codes`: every vector read is a STR_DICT vector and only s is read
     * by range, so nothing is decoded (the remap reads codes) */
    static const struct { const char* q; bool codes; } qs[] = {
        { "(count (select {from: T where: (== s \"red long value\")}))", true },
        { "(count (select {from: T where: (!= s \"blue long value\")}))", true },
        { "(select {v: v from: T where: (== s \"amber\") take: 5})", false },
        { "(select {c: (count v) from: T by: s})", true },
        { "(select {c: (count v) from: T by: s asc: s})", true },
        { "(select {c: (count v) from: T by: {s: s m: m} asc: [s m]})", false },
        /* under a selection: ids first-occurrence over the selected rows */
        { "(select {c: (count v) from: T where: (!= s \"red long value\") by: s})", false },
        { "(select {c: (count v) from: T where: (== s \"blue long value\") by: s})", false },
        { "(select {c: (count v) from: T where: (> v 69990) by: s})", false },
        { "(select {c: (count v) sv: (sum v) from: T where: (and (> v 1000) (!= s \"green\")) by: s})", false },
    };
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++) {
        st_fk_t k;
        ST_SAME_P("cs", qs[i].q, &k);
        TEST_ASSERT_FMT(k.mat == 0, "%s: %llu materializations", qs[i].q, (unsigned long long)k.mat);
        if (qs[i].codes) TEST_ASSERT_FMT(k.dec == 0, "%s: %llu bytes decoded", qs[i].q, (unsigned long long)k.dec);
    }
    /* a computed second key materializes v (its path binds the referenced
     * columns, any generation-2 type); the STR key stays codes */
    ST_SAME_P("cs", "(select {c: (count v) from: T by: {s: s r: (% v 2)} asc: [s r]})", NULL);
    ST_Q_TRUE("(not (at (.idx.info T 's) 'materialized))");
    PASS();
}

/* Group-by under a STR_DICT filter on a column shorter than
 * RAY_DICT_MIN_ROWS: the ids are first-occurrence over the selected rows
 * (generation 0 groups such a column as STR, in that order). */
static test_result_t test_groupby_selection(void) {
    ST_SAVE2("gs", "(table [s v m] (list (as 'STR (map (fn [j] (if (== 0 (% j 13)) \"\" "
                   "(format \"group key % long text\" (% (* j 7) 23)))) (til 40000))) (til 40000) (as 'U8 (% (til 40000) 4))))");
    char p[600]; TEST_ASSERT_TRUE(st_live("/gs2", "s", p, sizeof p));
    TEST_ASSERT_EQ_I(st_desc_enc(p, 1, NULL), RAY_ENC_STR_DICT);
    static const char* const qs[] = {
        "(select {c: (count v) from: T by: s})",
        "(select {c: (count v) from: T where: (!= s \"\") by: s})",
        "(select {c: (count v) from: T where: (!= s \"group key 0 long text\") by: s})",
        "(select {c: (count v) from: T where: (== s \"group key 5 long text\") by: s})",
        "(select {c: (count v) from: T where: (> v 39000) by: s})",
        "(select {c: (count v) from: T where: (and (> v 20000) (!= s \"\")) by: {s: s m: m}})",
    };
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++) {
        st_fk_t k;
        ST_SAME("gs", qs[i], &k);
        TEST_ASSERT_FMT(k.mat == 0, "%s: %llu materializations", qs[i], (unsigned long long)k.mat);
        if (i == 0) TEST_ASSERT_FMT(k.dec == 0, "%s: %llu bytes decoded", qs[i], (unsigned long long)k.dec);
    }
    PASS();
}

/* Spec "Mixed STR group-by": one unparted column mixing STR_DICT, FSST,
 * CONST and RAW at chunk boundaries, equal strings crossing every
 * boundary, alone and inside a composite key. */
static test_result_t test_mixed_str_groupby(void) {
    /* rows 131072..132095 (vector 128) are all equal: CONST by selection;
     * the URLs are near-distinct, so unforced chunk 2 is a plain chunk */
    ST_SAVE2("mx", "(table [s v m] (list (as 'STR (map (fn [j] (if (and (>= j 131072) (< j 132096)) \"shared long key text\" "
                   "(if (< (% j 3) 2) (at [\"shared long key text\" \"another shared key text\" \"tiny\"] (% (div j 3) 3)) "
                   "(format \"https://e.com/%/%\" (% j 50) j)))) (til 262144))) (til 262144) (as 'U8 (% (til 262144) 3))))");
    static const int forces[4] = { RAY_ENC_STR_DICT, RAY_ENC_FSST, -1, RAY_ENC_RAW };
    ST_REWRITE("/mx2", "s", 4, forces);
    char p[600]; TEST_ASSERT_TRUE(st_live("/mx2", "s", p, sizeof p));
    TEST_ASSERT_EQ_I(st_desc_enc(p, 0, NULL), RAY_ENC_STR_DICT);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 64, NULL), RAY_ENC_FSST);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 128, NULL), RAY_ENC_CONST);
    TEST_ASSERT_TRUE(st_desc_enc(p, 129, NULL) != RAY_ENC_STR_DICT);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 192, NULL), RAY_ENC_RAW);
    static const char* const qs[] = {
        "(select {c: (count v) from: T by: s asc: s})",
        "(select {c: (count v) from: T by: s})",
        "(select {c: (count v) from: T by: {s: s m: m} asc: [s m]})",
        "(select {c: (count v) from: T by: {s: s m: m}})",
        "(select {c: (count v) from: T where: (!= s \"shared long key text\") by: s asc: s})",
    };
    for (size_t i = 0; i < sizeof qs / sizeof *qs; i++) {
        st_fk_t k;
        ST_SAME("mx", qs[i], &k);
        TEST_ASSERT_FMT(k.mat == 0, "%s: %llu materializations", qs[i], (unsigned long long)k.mat);
    }
    /* a computed second key materializes v (its path binds the referenced
     * columns, any generation-2 type); the STR key stays codes and ranges */
    ST_SAME("mx", "(select {c: (count v) from: T by: {s: s r: (% v 3)} asc: [s r]})", NULL);
    ST_Q_TRUE("(not (at (.idx.info T 's) 'materialized))");
    PASS();
}

/* Task 6 review Minor 3: the segment remap's allocation fails through the
 * materialization fail hook: the group-by answers `oom` and leaks nothing;
 * the retry answers.  The column is all STR_DICT (no vector decodes), and
 * after a warm run the remap is the query's only hooked allocation. */
static test_result_t test_groupby_remap_oom(void) {
    ray_t* v = st_hold(str_col(SF_ROWS, gen_lowcard));
    ray_t* tb = ray_table_new(2);
    tb = ray_table_add_col(tb, ray_sym_intern("s", 1), v);
    ray_t* iv = ray_vec_new(RAY_I64, SF_ROWS);
    for (int64_t i = 0; i < SF_ROWS; i++) iv = ray_vec_append(iv, &i);
    tb = ray_table_add_col(tb, ray_sym_intern("v", 1), iv);
    ray_release(iv);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("W", 1), tb), RAY_OK);
    ray_release(tb);
    /* subject: the STR_DICT remap; the persisted DICT would take the key (P6b) */
    ray_col_test_no_dict(true);
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/ro/\" W {compress: true})");
    ray_col_test_no_dict(false);
    char p[600]; TEST_ASSERT_TRUE(st_live("/ro", "s", p, sizeof p));
    TEST_ASSERT_EQ_I(st_hdr(p).index_kind, 0);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 0, NULL), RAY_ENC_STR_DICT);
    TEST_ASSERT_EQ_I(st_desc_enc(p, ray_enc_nvecs(SF_ROWS) - 1, NULL), RAY_ENC_STR_DICT);
    ST_Q_OK("(set T (.db.splayed.get \"" ST_TMP "/ro/\"))");
    static const char q[] = "(select {c: (count v) from: T by: s})";
    ray_t* want = st_hold(st_q_fmt(q));                     /* warm: the dictionary's once-state */
    TEST_ASSERT_NOT_NULL(want);
    ST_Q_TRUE("(== 37 (count (select {c: (count v) from: T by: s})))");
    ST_Q_TRUE("(not (at (.idx.info T 's) 'materialized))");
    /* nth 2 is never reached: one hooked allocation (the counter's next
     * check consumes the last step) */
    ray_enccol_test_fail_alloc(2);
    ray_t* r = st_q_fmt(q);
    TEST_ASSERT_NOT_NULL(r);
    ray_release(r);
    TEST_ASSERT_TRUE(ray_enccol_test_nth_alloc_fails());
    ray_enccol_test_fail_alloc(0);
    for (int k = 0; k < 2; k++) {
        ray_mem_stats_t m0, m1; ray_mem_stats(&m0);
        ray_enccol_test_fail_alloc(1);
        r = ray_eval_str(q);
        ray_enccol_test_fail_alloc(0);
        const bool oom = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "oom") == 0;
        const char* got = r && RAY_IS_ERR(r) ? ray_err_code(r) : "an answer";
        if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
        TEST_ASSERT_FMT(oom, "round %d: %s", k, got);
        ray_mem_stats(&m1);
        TEST_ASSERT_FMT(m1.bytes_allocated == m0.bytes_allocated, "round %d: %llu vs %llu", k,
                        (unsigned long long)m1.bytes_allocated, (unsigned long long)m0.bytes_allocated);
    }
    r = st_hold(st_q_fmt(q));                              /* the retry */
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(ray_str_len(r) == ray_str_len(want) && memcmp(ray_str_ptr(r), ray_str_ptr(want), ray_str_len(r)) == 0);
    PASS();
}

/* ---- Task 7: abandonment, representation, stream identity ---- */

/* The whole file at `path` (malloc'd, NULL on failure); its size in *n. */
static uint8_t* slurp_file(const char* path, size_t* n) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t* p = NULL;
    long sz = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (sz >= 0 && fseek(f, 0, SEEK_SET) == 0 && (p = malloc((size_t)sz + 1)) != NULL &&
        fread(p, 1, (size_t)sz, f) != (size_t)sz) { free(p); p = NULL; }
    fclose(f);
    *n = p ? (size_t)sz : 0;
    return p;
}

/* Review focus 4: past 1<<20 entries the accumulator is abandoned.  Each
 * random printable 24-byte string appears twice, so a chunk's dictionary
 * (32768 entries) beats its plain encodings until the cap: chunks 0..31
 * are STR_DICT, chunks 32 and 33 FSST or RAW. */
static void abandon_str(int64_t pair, char* b) {
    uint64_t x = 0x9E3779B97F4A7C15ull * (uint64_t)(pair + 1);
    for (int k = 0; k < 24; k++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; b[k] = (char)(33 + x % 94); }
}
static test_result_t test_abandonment(void) {
    const char* p = STP("/ab");
    int64_t n = 2 * ((int64_t)RAY_ENCW_SDICT_CAP + 65536);
    TEST_ASSERT_EQ_I(n, 2228224);
    ray_t* v = st_hold(ray_vec_new(RAY_STR, n));
    char b[24];
    for (int64_t i = 0; i < n; i++) {
        abandon_str(i / 2, b);
        ray_t* v2 = ray_str_vec_append(v, b, 24);
        st_unhold(v, v2); v = v2;
    }
    TEST_ASSERT_TRUE(v && !RAY_IS_ERR(v) && v->len == n);
    TEST_ASSERT_EQ_I(ray_col_save_bulk_gen(v, p, 2), RAY_OK);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 0, NULL), RAY_ENC_STR_DICT);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 31 * 64, NULL), RAY_ENC_STR_DICT);
    TEST_ASSERT_EQ_I(st_desc_enc(p, 31 * 64 + 63, NULL), RAY_ENC_STR_DICT);
    TEST_ASSERT_TRUE(st_desc_enc(p, 32 * 64, NULL) != RAY_ENC_STR_DICT);
    TEST_ASSERT_TRUE(st_desc_enc(p, ray_enc_nvecs(n) - 1, NULL) != RAY_ENC_STR_DICT);
    ray_t* c = st_hold(ray_col_mmap(p));
    TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c));
    const ray_enc_sdict_t* sd;
    TEST_ASSERT_NULL(ray_enccol_strdict(ray_enccol_of(c), &sd));
    TEST_ASSERT_TRUE(sd && sd->n == RAY_ENCW_SDICT_CAP);
    TEST_ASSERT_FALSE(ray_enccol_may_have_index(c));       /* a bare file: no recorded kind, no UNIQUE (P6b) */
    ray_t* m = ray_enccol_materialize(c);                  /* borrowed: the column's cache */
    TEST_ASSERT_TRUE(m && !RAY_IS_ERR(m) && st_same(m, v));
    TEST_ASSERT_EQ_I(ray_index_kind(m), RAY_IDX_NONE);
    PASS();
}

/* Review focus 5: equal long strings at distinct pool offsets with differing
 * cached hashes are one value for CONST and for STR_DICT. */
static test_result_t test_representation_not_value(void) {
    ray_t* v = st_hold(ray_vec_new(RAY_STR, 2048));
    ray_t* u = st_hold(ray_vec_new(RAY_STR, 2048));        /* the same strings, untouched hashes */
    for (int i = 0; i < 2048; i++) {
        ray_t* v2 = ray_str_vec_append(v, "the same long string value", 26);
        st_unhold(v, v2); v = v2;
        ray_t* u2 = ray_str_vec_append(u, "the same long string value", 26);
        st_unhold(u, u2); u = u2;
    }
    ray_str_t* s = (ray_str_t*)ray_data(v);
    TEST_ASSERT_TRUE(s[0].pool_off != s[1].pool_off);
    s[1].hash32 = s[0].hash32 ^ 0x5A5A;                    /* a different cached hash */
    TEST_ASSERT_TRUE(s[1].hash32 != s[0].hash32);
    static const struct { const char* rel; int enc; } fs[] = {
        { "/rc", RAY_ENC_CONST }, { "/rd", RAY_ENC_STR_DICT }, { "/uc", RAY_ENC_CONST }, { "/ud", RAY_ENC_STR_DICT } };
    for (int k = 0; k < 4; k++) {
        char rel[64]; snprintf(rel, sizeof rel, ST_TMP "%s", fs[k].rel);
        ray_encw_test_force_str(fs[k].enc);
        ray_err_t e = ray_col_save_gen(k < 2 ? v : u, ray_test_tmp(rel), 2);
        ray_encw_test_force_str(-1);
        TEST_ASSERT_EQ_I(e, RAY_OK);
    }
    TEST_ASSERT_EQ_I(st_desc_enc(STP("/rc"), 0, NULL), RAY_ENC_CONST);
    TEST_ASSERT_EQ_I(st_desc_enc(STP("/rc"), 1, NULL), RAY_ENC_CONST);
    TEST_ASSERT_EQ_I(st_desc_enc(STP("/rd"), 0, NULL), RAY_ENC_STR_DICT);
    /* the cached hash is representation: the files equal the untouched ones */
    size_t na, nb;
    uint8_t* fa = slurp_file(STP("/rc"), &na); uint8_t* fb = slurp_file(STP("/uc"), &nb);
    bool same = fa && fb && na == nb && memcmp(fa, fb, na) == 0;
    free(fa); free(fb);
    TEST_ASSERT_TRUE(same);
    fa = slurp_file(STP("/rd"), &na); fb = slurp_file(STP("/ud"), &nb);
    same = fa && fb && na == nb && memcmp(fa, fb, na) == 0;
    free(fa); free(fb);
    TEST_ASSERT_TRUE(same);
    ray_t* c = st_hold(ray_col_mmap(STP("/rd")));
    TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c));
    const ray_enc_sdict_t* sd;
    TEST_ASSERT_NULL(ray_enccol_strdict(ray_enccol_of(c), &sd));
    TEST_ASSERT_TRUE(sd && sd->n == 1);
    ray_t* m = ray_enccol_materialize(c);
    TEST_ASSERT_TRUE(m && !RAY_IS_ERR(m) && st_same(m, v));
    c = st_hold(ray_col_mmap(STP("/rc")));
    TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c));
    m = ray_enccol_materialize(c);
    TEST_ASSERT_TRUE(m && !RAY_IS_ERR(m) && st_same(m, v));
    PASS();
}

/* The stream writer (.csv.splayed) and the resident writer write the same
 * STR file, dictionary and FSST table included: the stream, the resave of
 * the encoded source (range reads), and the plain in-memory vector through
 * ray_col_save_gen and ray_col_save_bulk_gen (the converters' path).  Order
 * 0 is the brief's (low cardinality first: 64 STR_DICT, 4 FSST, 69 RAW
 * vectors); order 1 puts the URLs first (an FSST table trained on them:
 * 64 FSST vectors, then 73 STR_DICT). */
static const char* se_row(int o, int64_t i, char* b) {
    return (i < 70000) == (o == 0) ? gen_lowcard(i, b) : gen_urls(i, b);
}
static test_result_t test_stream_equals_resident(void) {
    char b[256], q[600], csv[64], cs[64], rs[64];
    for (int o = 0; o < 2; o++) {
        snprintf(csv, sizeof csv, ST_TMP "/in%d.csv", o);
        snprintf(cs, sizeof cs, "/cs%d", o); snprintf(rs, sizeof rs, "/rs%d", o);
        FILE* f = fopen(ray_test_tmp(csv), "w");
        TEST_ASSERT_NOT_NULL(f);
        fprintf(f, "s,v\n");
        for (int64_t i = 0; i < 140000; i++) fprintf(f, "%s,%lld\n", se_row(o, i, b), (long long)i);
        fclose(f);
        snprintf(q, sizeof q, "(.csv.splayed {compress: true} [STR I64] \"%s\" \"" ST_TMP "%s/\")", csv, cs);
        ST_Q_OK(q);
        ray_enc_counters_reset();
        snprintf(q, sizeof q, "(.db.splayed.set \"" ST_TMP "%s/\" (.db.splayed.get \"" ST_TMP "%s/\") {compress: true})", rs, cs);
        ST_Q_OK(q);
        ray_enc_counters_t kc; ray_enc_counters_get(&kc);
        /* the encoded source is re-encoded by range reads: nothing materialized */
        TEST_ASSERT_FMT(kc.materialized == 0, "order %d: the resave materialized %llu columns", o,
                        (unsigned long long)kc.materialized);
        ray_t* v = st_hold(ray_vec_new(RAY_STR, 140000));
        for (int64_t i = 0; i < 140000; i++) {
            const char* sv = se_row(o, i, b);
            ray_t* v2 = ray_str_vec_append(v, sv, strlen(sv));
            st_unhold(v, v2); v = v2;
        }
        TEST_ASSERT_EQ_I(ray_col_save_gen(v, STP("/pl"), 2), RAY_OK);
        TEST_ASSERT_EQ_I(ray_col_save_bulk_gen(v, STP("/pb"), 2), RAY_OK);
        st_unhold(v, NULL); ray_release(v);
        char pc[600], pr[600];
        TEST_ASSERT_TRUE(st_live(cs, "s", pc, sizeof pc));
        TEST_ASSERT_TRUE(st_live(rs, "s", pr, sizeof pr));
        /* the subject: the dictionary and the FSST table both in use */
        TEST_ASSERT_EQ_I(st_desc_enc(pc, o ? 64 : 0, NULL), RAY_ENC_STR_DICT);
        TEST_ASSERT_EQ_I(st_desc_enc(pc, o ? 0 : 64, NULL), RAY_ENC_FSST);
        if (o == 0) TEST_ASSERT_EQ_I(st_desc_enc(pc, 96, NULL), RAY_ENC_RAW);
        size_t na;
        uint8_t* pa = slurp_file(pc, &na);
        TEST_ASSERT_NOT_NULL(pa);
        free(st_mem); st_mem = pa;                         /* freed in teardown */
        /* the stream and the resave both carry the DICT (P6b): byte identity in full */
        size_t nr; uint8_t* pr2 = slurp_file(pr, &nr);
        const bool rsame = pr2 && nr == na && memcmp(pa, pr2, na) == 0;
        free(pr2);
        TEST_ASSERT_FMT(rsame, "order %d: resave differs from the stream", o);
        ray_enc_hdr_t eh; memcpy(&eh, pa + RAY_ENC_HDR_OFF, sizeof eh);
        /* the DICT is kept while the file with it is no larger than
         * generation 0's (#1094): order 1's FSST-coded URLs leave room for
         * it, order 0's RAW URL vectors (70000 distinct strings) do not, and
         * every writer decides alike */
        TEST_ASSERT_EQ_I(eh.index_kind, o ? RAY_IDX_DICT : 0);
        if (o == 0) TEST_ASSERT_EQ_U(eh.index_off, 0);
        else TEST_ASSERT_TRUE(eh.index_off > 96 && eh.index_off < na);
        /* the bare files carry none: each is the stream's bytes before its
         * region's 32-alignment padding (order 0: the whole file), its
         * header without the region (index_kind 0, index_off 0, end_off the
         * bare file's size) */
        const uint64_t cut = o ? eh.index_off : na;
        const char* const bare[2] = { STP("/pl"), STP("/pb") };
        for (int k = 0; k < 2; k++) {
            size_t nb; uint8_t* pb = slurp_file(bare[k], &nb);
            bool same = pb && nb >= RAY_ENC_DIR_OFF && nb <= cut && (o ? ray_enc_pad32(nb) == cut : nb == cut);
            if (same) {
                uint8_t* norm = malloc(nb);
                same = norm != NULL;
                if (same) {
                    memcpy(norm, pa, nb);
                    ray_enc_hdr_t nh = eh; nh.index_kind = 0; nh.index_off = 0; nh.end_off = nb;
                    memcpy(norm + RAY_ENC_HDR_OFF, &nh, sizeof nh);
                    same = memcmp(pb, norm, nb) == 0;
                    for (uint64_t i = nb; same && i < cut; i++) same = pa[i] == 0;
                }
                free(norm);
            }
            free(pb);
            TEST_ASSERT_FMT(same, "order %d bare writer %d differs from the stream outside the region", o, k);
        }
    }
    PASS();
}

/* ---- P6b: the persisted DICT (spec "Writing the index", "STR dictionary index") ---- */

/* The live file's region view of column `col` of the table at ST_TMP `rel`:
 * NULL with *v filled (ray_enc_dict_parse), or the error.
 * *m (owned) holds the file bytes, 32-aligned. */
static ray_t* st_dict_view(const char* rel, const char* col, uint8_t** m, ray_enc_dict_view_t* v) {
    char p[600];
    *m = NULL;
    if (!st_live(rel, col, p, sizeof p)) return ray_error("io", "no live file");
    ray_enc_hdr_t eh = st_hdr(p);
    if (eh.index_kind != RAY_IDX_DICT) return ray_error("domain", "index_kind %u", eh.index_kind);
    size_t n = 0; uint8_t* raw = slurp_file(p, &n);
    if (!raw) return ray_error("io", "read");
    *m = aligned_alloc(32, (n + 31) & ~(size_t)31);
    if (!*m) { free(raw); return ray_error("oom", "copy"); }
    memcpy(*m, raw, n); free(raw);
    ray_enc_dict_parse(*m + eh.index_off, v);
    return NULL;
}

/* Generation 0's condition, per write path: 65535 rows (none), 65536
 * (DICT), a HASH column (HASH), a bare file (none), a staged save (none on
 * both generations: it builds no indexes), the test hook (none); the
 * region's codes equal generation 0's. */
static test_result_t test_idict_build_condition(void) {
    ST_Q_OK("(set S (as 'STR (map (fn [j] (format \"value % of the domain\" (% (* j 7919) 300))) (til 65536))))");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/c65536/\" (table [s] (list S)) {compress: true})");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/c65535/\" (table [s] (list (take S 65535))) {compress: true})");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/ch/\" (table [s] (list (.idx.hash S))) {compress: true})");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/c0/\" (table [s] (list S)) {compress: false})");
    char p[600];
    TEST_ASSERT_TRUE(st_live("/c65535", "s", p, sizeof p)); TEST_ASSERT_EQ_I(st_hdr(p).index_kind, 0);
    TEST_ASSERT_TRUE(st_live("/ch", "s", p, sizeof p));     TEST_ASSERT_EQ_I(st_hdr(p).index_kind, RAY_IDX_HASH);
    uint8_t* m = NULL; ray_enc_dict_view_t v;
    ray_t* e = st_dict_view("/c65536", "s", &m, &v);
    free(st_mem); st_mem = m;                          /* freed in teardown */
    if (e) st_hold(e);
    TEST_ASSERT_NULL(e);
    TEST_ASSERT_EQ_I(v.n_distinct, 300);
    /* generation 0's passenger DICT over the same data */
    ray_t* t0 = st_hold(ray_eval_str(ray_test_tmp("(.db.splayed.get \"" ST_TMP "/c0/\")")));
    TEST_ASSERT_TRUE(t0 && !RAY_IS_ERR(t0));
    ray_t* a = ray_table_col(t0, ray_sym_intern("s", 1));
    TEST_ASSERT_TRUE(a && !RAY_IS_ERR(a));
    TEST_ASSERT_EQ_I(ray_index_kind(a), RAY_IDX_DICT);
    ray_index_t* x = ray_index_payload(ray_vec_index(a));
    TEST_ASSERT_EQ_I(x->u.dict.n_distinct, v.n_distinct);
    TEST_ASSERT_TRUE(memcmp(ray_data(x->u.dict.codes), v.codes, 65536 * 4) == 0);
    TEST_ASSERT_TRUE(memcmp(ray_data(x->u.dict.first_occ), v.first_occ, 300 * 4) == 0);
    /* a bare file: no DICT */
    ray_t* sv = st_hold(ray_eval_str("S"));
    TEST_ASSERT_EQ_I(ray_col_save_gen(sv, STP("/bare"), 2), RAY_OK);
    TEST_ASSERT_EQ_I(st_hdr(STP("/bare")).index_kind, 0);
    /* a staged save (the parted converter's leaf save): generation 0
     * attaches no DICT there, so generation 2 records none */
    ray_t* tb = st_hold(ray_eval_str("(table [s] (list S))"));
    TEST_ASSERT_TRUE(tb && !RAY_IS_ERR(tb));
    TEST_ASSERT_EQ_I(ray_splay_save_staged_bulk_mode(tb, STP("/sg0"), NULL, RAY_COMPRESS_OFF), RAY_OK);
    TEST_ASSERT_EQ_I(ray_splay_save_staged_bulk_mode(tb, STP("/sg2"), NULL, RAY_COMPRESS_ON), RAY_OK);
    ray_t* s0 = st_hold(ray_eval_str(ray_test_tmp("(.db.splayed.get \"" ST_TMP "/sg0/\")")));
    TEST_ASSERT_TRUE(s0 && !RAY_IS_ERR(s0));
    ray_t* a0 = ray_table_col(s0, ray_sym_intern("s", 1));
    TEST_ASSERT_TRUE(a0 && !RAY_IS_ERR(a0));
    TEST_ASSERT_EQ_I(ray_index_kind(a0), RAY_IDX_NONE);
    TEST_ASSERT_TRUE(st_live("/sg2", "s", p, sizeof p));
    const ray_enc_hdr_t sh = st_hdr(p);
    TEST_ASSERT_TRUE(memcmp(sh.magic, "RENC", 4) == 0);   /* a generation-2 file */
    TEST_ASSERT_EQ_I(sh.index_kind, 0);
    /* the hook suppresses the build */
    ray_col_test_no_dict(true);
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/cn/\" (table [s] (list S)) {compress: true})");
    ray_col_test_no_dict(false);
    TEST_ASSERT_TRUE(st_live("/cn", "s", p, sizeof p)); TEST_ASSERT_EQ_I(st_hdr(p).index_kind, 0);
    PASS();
}

/* A generation-2 table whose column records a DICT, resaved through a
 * path without index building, records none; resaved with index building,
 * it records the same region bytes. */
static test_result_t test_idict_not_inherited(void) {
    ST_Q_OK("(set S (as 'STR (map (fn [j] (format \"value % of the domain\" (% (* j 7919) 300))) (til 70000))))");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/n1/\" (table [s] (list S)) {compress: true})");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/n2/\" (.db.splayed.get \"" ST_TMP "/n1/\") {compress: true})");
    char p1[600], p2[600];
    TEST_ASSERT_TRUE(st_live("/n1", "s", p1, sizeof p1));
    TEST_ASSERT_TRUE(st_live("/n2", "s", p2, sizeof p2));
    TEST_ASSERT_EQ_I(st_hdr(p1).index_kind, RAY_IDX_DICT);
    size_t a = 0, b = 0;
    uint8_t* fa = slurp_file(p1, &a); uint8_t* fb = slurp_file(p2, &b);
    const bool same = fa && fb && a == b && memcmp(fa, fb, a) == 0;
    free(fa); free(fb);
    TEST_ASSERT_TRUE(same);
    /* the column writer without the save's decision: ray_col_save_ctx with kind 0 */
    ray_t* t = st_hold(ray_eval_str(ray_test_tmp("(.db.splayed.get \"" ST_TMP "/n1/\")")));
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    ray_t* enc = ray_table_get_col_enc(t, ray_sym_intern("s", 1));
    TEST_ASSERT_NOT_NULL(enc);
    ray_col_write_t w; memset(&w, 0, sizeof w);
    TEST_ASSERT_NULL(ray_col_src_bind(enc, &w.src));
    w.name = "s"; w.gen = 2;
    const ray_err_t se = ray_col_save_ctx(&w, STP("/inh"));
    ray_col_src_release(&w.src);
    TEST_ASSERT_EQ_I(se, RAY_OK);
    TEST_ASSERT_EQ_I(st_hdr(STP("/inh")).index_kind, 0);
    TEST_ASSERT_EQ_U(st_hdr(STP("/inh")).index_off, 0);
    PASS();
}

/* ---- P6b Task 3: the persisted DICT's reader ---- */

/* Real text's shape: all-"" vectors (CONST), FSST vectors, STR_DICT
 * vectors and "" rows in one column, over 3 chunks.  P6's runtime DICT
 * never covered it; the persisted DICT equals generation 0's.  Chunk 1
 * is high-cardinality text (FSST: not a dictionary chunk by the 7/8 gain
 * rule) but for its all-"" vectors; chunks 0 and 2 are dictionary chunks. */
static const char* gen_realtext(int64_t i, char* b) {
    const int64_t v = i / 1024;
    if (v % 7 == 3) return "";                                          /* an all-"" vector */
    if (i % 13 == 0) return "";
    return v / 64 == 1 ? gen_hc(i, b) : gen_lowcard(i, b);
}
static test_result_t test_idict_mixed_encodings(void) {
    ray_t* v = st_hold(str_col(3 * 65536, gen_realtext));
    ray_t* tb = st_hold(ray_table_new(1));
    ray_t* tb2 = ray_table_add_col(tb, ray_sym_intern("s", 1), v);
    st_unhold(tb, tb2); tb = tb2;
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("W", 1), tb), RAY_OK);
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/mx0/\" W {compress: false})");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/mx2/\" W {compress: true})");
    char p[600]; TEST_ASSERT_TRUE(st_live("/mx2", "s", p, sizeof p));
    int encs[16] = { 0 };
    for (int64_t vv = 0; vv < 3 * 64; vv++) encs[st_desc_enc(p, vv, NULL) & 15]++;
    TEST_ASSERT_FMT(encs[RAY_ENC_CONST] > 0 && encs[RAY_ENC_FSST] > 0 && encs[RAY_ENC_STR_DICT] > 0,
                    "CONST %d FSST %d STR_DICT %d", encs[RAY_ENC_CONST], encs[RAY_ENC_FSST], encs[RAY_ENC_STR_DICT]);
    ray_t* t0 = st_hold(ray_eval_str(ray_test_tmp("(.db.splayed.get \"" ST_TMP "/mx0/\")")));
    ray_t* t2 = st_hold(ray_eval_str(ray_test_tmp("(.db.splayed.get \"" ST_TMP "/mx2/\")")));
    TEST_ASSERT_TRUE(t0 && !RAY_IS_ERR(t0) && t2 && !RAY_IS_ERR(t2));
    int64_t sym = ray_sym_intern("s", 1);
    ray_t* a = ray_table_col(t0, sym);
    TEST_ASSERT_TRUE(a && !RAY_IS_ERR(a) && ray_index_kind(a) == RAY_IDX_DICT);
    ray_index_t* x = ray_index_payload(ray_vec_index(a));
    ray_enccol_t* e = ray_enccol_of(ray_table_get_col_enc(t2, sym));
    TEST_ASSERT_NOT_NULL(e);
    const ray_enc_idict_t* d = NULL;
    TEST_ASSERT_NULL(ray_enccol_idict(e, &d));
    TEST_ASSERT_TRUE(d && d->n_distinct == x->u.dict.n_distinct);
    TEST_ASSERT_TRUE(memcmp(d->first_occ, ray_data(x->u.dict.first_occ), (size_t)d->n_distinct * 4) == 0);
    ray_t* cv = NULL;
    TEST_ASSERT_NULL(ray_enccol_idict_codes_vec(e, &cv));
    TEST_ASSERT_TRUE(memcmp(ray_data(cv), ray_data(x->u.dict.codes), (size_t)3 * 65536 * 4) == 0);
    TEST_ASSERT_TRUE(d->ent->null_code != UINT32_MAX);                  /* "" is an entry */
    PASS();
}

/* ---- P6b Task 4: group-by on DICT codes ---- */

/* q on the in-memory table M (no index: the plain STR answer) and on the
 * load `load2` (generation 2, or generation 0 with its DICT): equal
 * formatted results.  The reference the DICT routes answer to. */
static test_result_t st_same_mem(const char* load2, const char* q) {
    ray_t* out[2] = { NULL, NULL };
    for (int g = 0; g < 2; g++) {
        if (g) ST_Q_OK_N(load2); else ST_Q_OK_N("(set T M)");
        out[g] = st_q_fmt(q);
        TEST_ASSERT_FMT(out[g] != NULL, "%s %s: %s", q, g ? "gen 2" : "in memory", st_msg);
        st_hold(out[g]);
    }
    TEST_ASSERT_FMT(ray_str_len(out[0]) == ray_str_len(out[1]) &&
                    memcmp(ray_str_ptr(out[0]), ray_str_ptr(out[1]), ray_str_len(out[0])) == 0,
                    "%s: in memory %.*s vs gen 2 %.*s", q, (int)ray_str_len(out[0]), ray_str_ptr(out[0]),
                    (int)ray_str_len(out[1]), ray_str_ptr(out[1]));
    for (int g = 0; g < 2; g++) { st_unhold(out[g], NULL); ray_release(out[g]); }
    PASS();
}
#define ST_SAME_MEM(load2, q) do { test_result_t r_ = st_same_mem((load2), (q)); \
    if (r_.status != TEST_PASS) return r_; } while (0)

/* s's own decoded bytes (the per-column counter) on the loaded table T */
static uint64_t st_col_decoded(const char* col) {
    ray_t* t = ray_eval_str("T");
    if (!t || RAY_IS_ERR(t)) { if (t) ray_error_free(t); return UINT64_MAX; }
    ray_enccol_t* e = ray_enccol_of(ray_table_get_col_enc(t, ray_sym_intern(col, strlen(col))));
    uint64_t n = e ? atomic_load(&e->decoded_bytes) : UINT64_MAX;
    ray_release(t);
    return n;
}

/* q18 / q34 / q35 / composite / selection shapes on a DICT column: the
 * answers equal generation 0 (by asc: unordered group output is
 * unspecified), nothing materialized.  Decoded bytes: the shapes that read
 * no value decode nothing at all; the composite key reads u (I64) by range,
 * decoding its vectors; for every shape the key column's own counter
 * (e->decoded_bytes) stays 0. */
#define ST_GB_TABLE "(table [s u f] (list (as 'STR (map (fn [j] (if (== 3 (% (div j 1024) 7)) \"\" " \
    "(if (== 1 (% (div j 1024) 5)) (format \"https://e.org/%/%\" j (* j 31)) (format \"category number % long\" (% j 37))))) (til 140000))) " \
    "(% (til 140000) 11) (as 'U8 (% (til 140000) 3))))"
#define ST_GB_LOAD2 "(set T (.db.splayed.get \"" ST_TMP "/gb2/\"))"
#define ST_GB_LOAD0 "(set T (.db.splayed.get \"" ST_TMP "/gb0/\"))"
static test_result_t test_idict_groupby(void) {
    ST_SAVE2("gb", ST_GB_TABLE);
    ST_Q_OK_N("(set M W)");                                /* the saved in-memory table (no index), built once */
    ST_Q_TRUE("(nil? (.idx.info (at M 's)))");
    char p[600]; TEST_ASSERT_TRUE(st_live("/gb2", "s", p, sizeof p));
    TEST_ASSERT_EQ_I(st_hdr(p).index_kind, RAY_IDX_DICT);
    static const struct { const char* q; bool key_only; } qs[] = {
        { "(select {n: (count s) from: T by: s asc: s})", true },                     /* count s by s (q34) */
        { "(select {one: 1 s: s n: (count s) from: T by: s asc: s})", true },         /* q35's shape */
        { "(select {n: (count u) from: T by: s asc: s})", true },                     /* count reads no u value */
        { "(select {n: (count u) from: T by: {u: u s: s} asc: [u s]})", false },      /* composite (q18) */
        /* under a selection: count reads no u value, and the where compares
         * on f's encoded vectors, so nothing decodes */
        { "(select {n: (count u) from: T where: (== f 1) by: s asc: s})", true },
    };
    for (size_t i = 0; i < sizeof qs / sizeof qs[0]; i++) {
        st_fk_t k = { 0 };
        ST_SAME("gb", qs[i].q, &k);
        TEST_ASSERT_FMT(k.mat == 0, "%s: materialized %llu", qs[i].q, (unsigned long long)k.mat);
        if (qs[i].key_only)
            TEST_ASSERT_FMT(k.dec == 0, "%s: decoded %llu", qs[i].q, (unsigned long long)k.dec);
        else
            TEST_ASSERT_FMT(k.dec > 0, "%s: u / f read without a decode", qs[i].q);
        const uint64_t sd = st_col_decoded("s");
        TEST_ASSERT_FMT(sd == 0, "%s: s decoded %llu", qs[i].q, (unsigned long long)sd);
        ST_SAME_MEM(ST_GB_LOAD2, qs[i].q);
    }
    /* an aggregate over an expression of the key, or of the key itself
     * other than a plain count: the swap rule declines the codes and the
     * column is read as strings.  Compared with the in-memory table (no
     * index), from generation 2 and from generation 0 (its DICT arm). */
    static const char* const decl[] = {
        "(select {m: (max (strlen s)) from: T by: s asc: s})",
        "(select {m: (sum (strlen s)) from: T by: s asc: s})",
        "(select {m: (sum (strlen s)) n: (count s) from: T where: (== f 1) by: s asc: s})",
        "(select {m: (first s) from: T by: s asc: s})",
        "(select {n: (count u) from: T by: {s: s l: (strlen s)} asc: [s l]})",
    };
    {   /* generation 0 keeps its DICT (the arm under test) */
        ST_Q_OK_N(ST_GB_LOAD0);
        ray_t* kd = ray_eval_str("(at (.idx.info (at T 's)) 'kind)");
        TEST_ASSERT_TRUE(kd && !RAY_IS_ERR(kd) && kd->type == -RAY_SYM && kd->i64 == ray_sym_intern("dict", 4));
        ray_release(kd);
    }
    for (size_t i = 0; i < sizeof decl / sizeof decl[0]; i++) {
        ST_SAME_MEM(ST_GB_LOAD2, decl[i]);
        ST_SAME_MEM(ST_GB_LOAD0, decl[i]);
    }
    ST_SAME("gb", "(select {m: (first s) from: T by: s asc: s})", NULL);
    /* a count-distinct beside the key: the stashed result codes' consumer */
    ST_SAME("gb", "(select {d: (count (distinct u)) from: T by: s asc: s})", NULL);
    ST_SAME_MEM(ST_GB_LOAD2, "(select {d: (count (distinct u)) from: T by: s asc: s})");
    /* nothing of s is decoded for one matched row: the filter reads the
     * DICT codes (P6b Task 5), and the output's gather reads the matched
     * cell of the URL vector (not STR_DICT) where the file has it */
    ST_SAME("gb", "(select {s: s from: T where: (== s \"https://e.org/1024/31744\")})", NULL);
    TEST_ASSERT_EQ_I((int64_t)st_col_decoded("s"), 0);
    /* Task 3 review Minor 5: by: s and distinct on the DICT column equal
     * generation 0 and the in-memory table (sorted) */
    static const char* const par[] = {
        "(select {from: T by: s asc: s})", "(asc (distinct (at T 's)))", "(count (distinct (at T 's)))",
    };
    for (size_t i = 0; i < sizeof par / sizeof par[0]; i++) {
        ST_SAME("gb", par[i], NULL);
        ST_SAME_MEM(ST_GB_LOAD2, par[i]);
    }
    PASS();
}

/* Parted: segments with conflicting codes (the same string, different
 * codes; the same code, different strings), one segment below 65536 rows
 * (no DICT, STR_DICT vectors): the answers of generation 0 and of the
 * in-memory concatenation (no index), nothing materialized where the swap
 * admits the key (a plain count of it included). */
#define ST_GP_LOAD2 "(set T (.db.parted.get \"" ST_TMP "/gp2\" 't))"
static test_result_t test_idict_groupby_parted(void) {
    ST_Q_OK("(set P0 (table [s v] (list (as 'STR (map (fn [j] (format \"k%\" (% j 50))) (til 70000))) (til 70000))))");
    ST_Q_OK("(set P1 (table [s v] (list (as 'STR (map (fn [j] (format \"k%\" (- 49 (% j 50)))) (til 70000))) (til 70000))))");
    ST_Q_OK("(set P2 (table [s v] (list (as 'STR (map (fn [j] (format \"z%\" (% j 7))) (til 1000))) (til 1000))))");
    ST_Q_OK("(set M (concat P0 (concat P1 P2)))");
    for (int g = 0; g <= 2; g += 2)
        for (int p = 0; p < 3; p++) {
            char q[512];
            snprintf(q, sizeof q, "(.db.splayed.set \"" ST_TMP "/gp%d/2024.01.0%d/t/\" P%d {compress: %s})",
                     g, p + 1, p, g ? "true" : "false");
            ST_Q_OK(q);
        }
    char p[600];
    TEST_ASSERT_TRUE(st_live("/gp2/2024.01.01/t", "s", p, sizeof p)); TEST_ASSERT_EQ_I(st_hdr(p).index_kind, RAY_IDX_DICT);
    TEST_ASSERT_TRUE(st_live("/gp2/2024.01.02/t", "s", p, sizeof p)); TEST_ASSERT_EQ_I(st_hdr(p).index_kind, RAY_IDX_DICT);
    TEST_ASSERT_TRUE(st_live("/gp2/2024.01.03/t", "s", p, sizeof p)); TEST_ASSERT_EQ_I(st_hdr(p).index_kind, 0);
    static const struct { const char* q; bool key_only; } qs[] = {
        { "(select {n: (count s) from: T by: s asc: s})", true },                     /* the brief's q34 shape */
        { "(select {one: 1 s: s n: (count s) from: T by: s asc: s})", true },         /* q35's */
        { "(select {n: (count v) from: T by: s asc: s})", true },
        { "(select {n: (count s) from: T where: (!= s \"k3\") by: s asc: s})", false },
        { "(select {n: (count v) from: T where: (> v 500) by: s asc: s})", false },
    };
    for (size_t i = 0; i < sizeof qs / sizeof qs[0]; i++) {
        st_fk_t k = { 0 };
        ST_SAME_P("gp", qs[i].q, &k);
        TEST_ASSERT_FMT(k.mat == 0, "%s: materialized %llu", qs[i].q, (unsigned long long)k.mat);
        if (qs[i].key_only) TEST_ASSERT_FMT(k.dec == 0, "%s: decoded %llu", qs[i].q, (unsigned long long)k.dec);
        ST_SAME_MEM(ST_GP_LOAD2, qs[i].q);
    }
    /* an aggregate over an expression of the key: declined, read as strings */
    static const char* const decl[] = {
        "(select {m: (max (strlen s)) from: T by: s asc: s})",
        "(select {m: (sum (strlen s)) from: T by: s asc: s})",
        "(select {m: (sum (strlen s)) from: T where: (> v 500) by: s asc: s})",
    };
    for (size_t i = 0; i < sizeof decl / sizeof decl[0]; i++) {
        ST_SAME_P("gp", decl[i], NULL);
        ST_SAME_MEM(ST_GP_LOAD2, decl[i]);
    }
    PASS();
}

/* ---- P6b Task 5: equality on DICT codes ---- */

/* The answer of q on T as loaded by `load` (st_q_fmt's text), or NULL with
 * st_msg set. */
static ray_t* st_ans(const char* load, const char* q) {
    if (load && !st_q_run(load)) return NULL;
    return st_q_fmt(q);
}

/* vectors cycling through "" (the in-band null), URL-like strings (FSST)
 * and 37 categories (STR_DICT vectors); the DICT records them all; f a U8
 * flag (a conjunct on it ranks before the STR one) */
#define ST_FD_TABLE "(table [s v f] (list (as 'STR (map (fn [j] (if (== 3 (% (div j 1024) 7)) \"\" " \
    "(if (== 1 (% (div j 1024) 5)) (format \"https://e.org/%/%\" j (* j 31)) (format \"category number % long\" (% j 37))))) (til 140000))) " \
    "(til 140000) (as 'U8 (% (til 140000) 3))))"
#define ST_FD_LOAD2 "(set T (.db.splayed.get \"" ST_TMP "/fe2/\"))"
/* s's published materialization on the loaded table T */
static bool st_col_mat(const char* col) {
    ray_t* t = ray_eval_str("T");
    if (!t || RAY_IS_ERR(t)) { if (t) ray_error_free(t); return true; }
    ray_t* ec = ray_table_get_col_enc(t, ray_sym_intern(col, strlen(col)));
    bool m = !ec || ray_enccol_decoded_peek(ec) != NULL;
    ray_release(t);
    return m;
}
static test_result_t test_idict_filter(void) {
    ST_SAVE2("fe", ST_FD_TABLE);
    ST_Q_OK_N("(set M " ST_FD_TABLE ")");
    char p[600]; TEST_ASSERT_TRUE(st_live("/fe2", "s", p, sizeof p));
    TEST_ASSERT_EQ_I(st_hdr(p).index_kind, RAY_IDX_DICT);
    /* how each shape is answered: 1 the STR selection as the first
     * conjunct, 2 as a refinement, 3 either (the optimizer ranks an STR
     * equality beside a U8 one), 0 the fused top-k predicate.  Every
     * shape: s neither materialized nor decoded, answers equal to
     * generation 0 and to the in-memory table.  The count shapes'
     * whole query materializes nothing; a top-k materializes its key v
     * (as with a predicate on v alone: not the filter's doing), and its
     * output is projected to v so no s value is gathered. */
    static const struct { const char* q; int how; } qs[] = {
        { "(count (select {from: T where: (== s \"category number 5 long\")}))", 1 },
        { "(count (select {from: T where: (!= s \"category number 5 long\")}))", 1 },
        { "(count (select {from: T where: (!= s \"\")}))", 1 },                          /* q24-q27, q31 */
        { "(count (select {from: T where: (== s \"\")}))", 1 },                          /* "" is the null */
        { "(count (select {from: T where: (== s \"absent\")}))", 1 },
        { "(count (select {from: T where: (!= s \"absent\")}))", 1 },
        { "(count (select {from: T where: (== s \"https://e.org/1024/31744\")}))", 1 },  /* a row of an FSST vector */
        { "(count (select {v: v from: T where: (and (> v 1000) (!= s \"\"))}))", 1 },   /* the STR conjunct ranks first */
        { "(count (select {v: v from: T where: (and (== f 1) (!= s \"\"))}))", 2 },          /* a later conjunct */
        { "(count (select {v: v from: T where: (and (== f 1) (== s \"\"))}))", 1 },        /* ranks first */
        { "(count (select {v: v from: T where: (and (== f 2) (== s \"category number 5 long\"))}))", 3 },
        { "(count (select {v: v from: T where: (and (== f 0) (!= s \"category number 5 long\"))}))", 2 },
        { "(count (select {v: v from: T where: (and (== f 0) (== s \"absent\"))}))", 3 },
        { "(select {v: v from: T where: (!= s \"\") asc: v take: 10})", 0 },             /* top-k predicate (q25) */
        { "(select {v: v from: T where: (!= s \"\") desc: v take: 10})", 0 },
        { "(select {v: v from: T where: (== s \"\") desc: v take: 10})", 0 },
        { "(select {v: v from: T where: (== s \"category number 5 long\") desc: v take: 10})", 0 },
        { "(select {v: v from: T where: (!= s \"category number 5 long\") asc: v take: 10})", 0 },
        { "(select {v: v from: T where: (and (> v 1000) (!= s \"\")) asc: v take: 10})", 0 },   /* a later child */
        { "(select {v: v from: T where: (and (< v 100000) (== s \"\")) desc: v take: 10})", 0 },
        { "(select {v: v from: T where: (== s \"absent\") asc: v take: 10})", 0 },
        { "(select {v: v from: T where: (!= s \"absent\") asc: v take: 10})", 0 },
    };
    for (size_t i = 0; i < sizeof qs / sizeof qs[0]; i++) {
        st_fk_t k = { 0 };
        ST_SAME("fe", qs[i].q, &k);
        const uint64_t sd = st_col_decoded("s");
        TEST_ASSERT_FMT(sd == 0, "%s: s decoded %llu", qs[i].q, (unsigned long long)sd);
        TEST_ASSERT_FMT(!st_col_mat("s"), "%s: s materialized", qs[i].q);
        if (qs[i].how) TEST_ASSERT_FMT(k.mat == 0, "%s: materialized %llu", qs[i].q, (unsigned long long)k.mat);
        if (qs[i].how == 1) TEST_ASSERT_FMT(k.sel == 1 && k.refine == 0, "%s: sel %llu refine %llu", qs[i].q,
                                            (unsigned long long)k.sel, (unsigned long long)k.refine);
        if (qs[i].how == 2) TEST_ASSERT_FMT(k.refine == 1, "%s: refine %llu", qs[i].q, (unsigned long long)k.refine);
        if (qs[i].how == 3) TEST_ASSERT_FMT(k.sel + k.refine == 1, "%s: no STR selection", qs[i].q);
        if (qs[i].how == 0) TEST_ASSERT_FMT(k.sel == 0 && k.refine == 0, "%s: not the fused predicate", qs[i].q);
        ST_SAME_MEM(ST_FD_LOAD2, qs[i].q);
    }
    /* the brief's shapes whose output keeps s (an output gather, not the
     * filter, reads s): answers only */
    static const char* const ans[] = {
        "(count (select {from: T where: (and (> v 1000) (!= s \"\"))}))",
        "(count (select {from: T where: (and (== f 1) (== s \"\"))}))",
        "(at (select {from: T where: (!= s \"\") asc: v take: 10}) 'v)",
        "(at (select {from: T where: (== s \"\") asc: v take: 10}) 's)",
    };
    for (size_t i = 0; i < sizeof ans / sizeof ans[0]; i++) {
        ST_SAME("fe", ans[i], NULL);
        ST_SAME_MEM(ST_FD_LOAD2, ans[i]);
    }
    /* nothing decoded at all: the filter alone */
    st_fk_t k = { 0 };
    ST_SAME("fe", "(count (select {from: T where: (!= s \"\")}))", &k);
    TEST_ASSERT_EQ_U(k.dec, 0);
    /* materialized first: the same answers, the DICT still serves (the
     * STR selection takes the materialized single file on its codes) */
    static const char* const mq[] = {
        "(count (select {from: T where: (== s \"category number 5 long\")}))",
        "(count (select {from: T where: (!= s \"\")}))",
        "(count (select {from: T where: (== s \"\")}))",
        "(select {v: v from: T where: (== s \"\") desc: v take: 10})",
    };
    for (size_t i = 0; i < sizeof mq / sizeof mq[0]; i++) {
        ray_t* want = st_ans("(set T M)", mq[i]);
        TEST_ASSERT_FMT(want != NULL, "%s in memory: %s", mq[i], st_msg);
        st_hold(want);
        ray_t* want0 = st_ans("(set T (.db.splayed.get \"" ST_TMP "/fe0/\"))", mq[i]);
        TEST_ASSERT_FMT(want0 != NULL, "%s gen 0: %s", mq[i], st_msg);
        st_hold(want0);
        TEST_ASSERT_FMT(ray_str_len(want) == ray_str_len(want0) &&
                        memcmp(ray_str_ptr(want), ray_str_ptr(want0), ray_str_len(want)) == 0,
                        "%s: in memory %.*s vs gen 0 %.*s", mq[i], (int)ray_str_len(want), ray_str_ptr(want),
                        (int)ray_str_len(want0), ray_str_ptr(want0));
        st_unhold(want0, NULL); ray_release(want0);
        ST_Q_OK(ST_FD_LOAD2);
        ST_Q_OK("(set Z (at T 's))");
        TEST_ASSERT_TRUE(st_col_mat("s"));
        const uint64_t s0 = ray_exec_test_str_sel(0);
        ray_t* got = st_q_fmt(mq[i]);
        TEST_ASSERT_FMT(got != NULL, "%s materialized: %s", mq[i], st_msg);
        st_hold(got);
        /* the top-k shape takes the fused predicate, the others the STR selection */
        const uint64_t want_sel = strstr(mq[i], "take:") ? 0 : 1;
        TEST_ASSERT_FMT(ray_exec_test_str_sel(0) - s0 == want_sel, "%s: the materialized DICT column declined", mq[i]);
        TEST_ASSERT_FMT(ray_str_len(want) == ray_str_len(got) &&
                        memcmp(ray_str_ptr(want), ray_str_ptr(got), ray_str_len(want)) == 0,
                        "%s: in memory and gen 0 %.*s vs materialized %.*s", mq[i], (int)ray_str_len(want), ray_str_ptr(want),
                        (int)ray_str_len(got), ray_str_ptr(got));
        st_unhold(got, NULL); ray_release(got);
        st_unhold(want, NULL); ray_release(want);
        ST_Q_OK("(set Z 0)");
    }
    PASS();
}

/* Parted: segments with conflicting codes (the same string, different
 * codes), "" rows at different codes, and one segment below 65536 rows (no
 * DICT, STR_DICT vectors): generation 0 and the in-memory concatenation
 * (no index) agree; a forged code in a DICT segment proves its codes are
 * what the selection reads. */
#define ST_FPT_LOAD2 "(set T (.db.parted.get \"" ST_TMP "/fpt2\" 't))"
static test_result_t test_idict_filter_parted(void) {
    ST_Q_OK("(set P0 (table [s] (list (as 'STR (map (fn [j] (if (== 7 (% j 50)) \"\" (format \"k%\" (% j 50)))) (til 70000))))))");
    ST_Q_OK("(set P1 (table [s] (list (as 'STR (map (fn [j] (if (== 20 (% j 50)) \"\" (format \"k%\" (- 49 (% j 50))))) (til 70000))))))");
    ST_Q_OK("(set P2 (table [s] (list (as 'STR (map (fn [j] (if (== 3 (% j 9)) \"\" (format \"z%\" (% j 7)))) (til 1000))))))");
    ST_Q_OK("(set M (concat P0 (concat P1 P2)))");
    for (int g = 0; g <= 2; g += 2)
        for (int p = 0; p < 3; p++) {
            char q[512];
            snprintf(q, sizeof q, "(.db.splayed.set \"" ST_TMP "/fpt%d/2024.01.0%d/t/\" P%d {compress: %s})",
                     g, p + 1, p, g ? "true" : "false");
            ST_Q_OK(q);
        }
    char p[600];
    TEST_ASSERT_TRUE(st_live("/fpt2/2024.01.01/t", "s", p, sizeof p)); TEST_ASSERT_EQ_I(st_hdr(p).index_kind, RAY_IDX_DICT);
    TEST_ASSERT_TRUE(st_live("/fpt2/2024.01.02/t", "s", p, sizeof p)); TEST_ASSERT_EQ_I(st_hdr(p).index_kind, RAY_IDX_DICT);
    TEST_ASSERT_TRUE(st_live("/fpt2/2024.01.03/t", "s", p, sizeof p)); TEST_ASSERT_EQ_I(st_hdr(p).index_kind, 0);
    static const char* const qs[] = {
        "(count (select {from: T where: (== s \"k3\")}))",
        "(count (select {from: T where: (!= s \"k3\")}))",
        "(count (select {from: T where: (!= s \"z1\")}))",
        "(count (select {from: T where: (== s \"z1\")}))",
        "(count (select {from: T where: (== s \"absent\")}))",
        "(count (select {from: T where: (!= s \"absent\")}))",
        "(count (select {from: T where: (== s \"\")}))",
        "(count (select {from: T where: (!= s \"\")}))",
        "(count (select {from: T where: (and (!= s \"k3\") (!= s \"\"))}))",
    };
    for (size_t i = 0; i < sizeof qs / sizeof qs[0]; i++) {
        st_fk_t k = { 0 };
        ST_SAME_P("fpt", qs[i], &k);
        TEST_ASSERT_FMT(k.mat == 0, "%s: materialized %llu", qs[i], (unsigned long long)k.mat);
        TEST_ASSERT_FMT(k.sel == 1, "%s: sel %llu", qs[i], (unsigned long long)k.sel);
        ST_SAME_MEM(ST_FPT_LOAD2, qs[i]);
    }
    PASS();
}

/* Parted beside other segment kinds (review Minor 4): two DICT segments
 * with conflicting codes, a generation-0 partition in the encoded store and
 * a ragged partition without s (a synthetic all-null segment): the answers
 * of the all-generation-0 store and of the in-memory concatenation (the
 * ragged rows as ""). */
#define ST_FPM_LOAD2 "(set T (.db.parted.get \"" ST_TMP "/fpm2\" 't))"
static test_result_t test_idict_filter_parted_mixed(void) {
    ST_Q_OK("(set P0 (table [v s] (list (til 70000) (as 'STR (map (fn [j] (if (== 7 (% j 50)) \"\" (format \"k%\" (% j 50)))) (til 70000))))))");
    ST_Q_OK("(set P1 (table [v s] (list (til 3000) (as 'STR (map (fn [j] (if (== 0 (% j 7)) \"\" (format \"g%\" (% j 41)))) (til 3000))))))");
    ST_Q_OK("(set P2 (table [v] (list (til 2000))))");
    ST_Q_OK("(set P2M (table [v s] (list (til 2000) (as 'STR (map (fn [j] \"\") (til 2000))))))");
    ST_Q_OK("(set P3 (table [v s] (list (til 70000) (as 'STR (map (fn [j] (if (== 20 (% j 50)) \"\" (format \"k%\" (- 49 (% j 50))))) (til 70000))))))");
    ST_Q_OK("(set M (concat P0 (concat P1 (concat P2M P3))))");
    for (int g = 0; g <= 2; g += 2)
        for (int p = 0; p < 4; p++) {
            char q[512];
            /* the second partition (p == 1, 2024.01.02) stays generation 0 in the encoded store */
            const bool enc = g == 2 && p != 1;
            snprintf(q, sizeof q, "(.db.splayed.set \"" ST_TMP "/fpm%d/2024.01.0%d/t/\" P%d {compress: %s})",
                     g, p + 1, p, enc ? "true" : "false");
            ST_Q_OK(q);
        }
    char p[600];
    TEST_ASSERT_TRUE(st_live("/fpm2/2024.01.01/t", "s", p, sizeof p)); TEST_ASSERT_EQ_I(st_hdr(p).index_kind, RAY_IDX_DICT);
    TEST_ASSERT_TRUE(st_live("/fpm2/2024.01.04/t", "s", p, sizeof p)); TEST_ASSERT_EQ_I(st_hdr(p).index_kind, RAY_IDX_DICT);
    static const char* const qs[] = {
        "(count (select {from: T where: (== s \"k3\")}))",
        "(count (select {from: T where: (!= s \"k3\")}))",
        "(count (select {from: T where: (== s \"g5\")}))",             /* the generation-0 partition only */
        "(count (select {from: T where: (!= s \"g5\")}))",
        "(count (select {from: T where: (== s \"\")}))",               /* the ragged rows included */
        "(count (select {from: T where: (!= s \"\")}))",
        "(count (select {from: T where: (== s \"absent\")}))",
        "(count (select {from: T where: (!= s \"absent\")}))",
        "(sum (at (select {from: T where: (== s \"k3\")}) 'v))",
        "(count (select {from: T where: (and (> v 1000) (== s \"\"))}))",
        "(count (select {from: T where: (and (== v 7) (!= s \"k3\"))}))",
    };
    for (size_t i = 0; i < sizeof qs / sizeof qs[0]; i++) {
        st_fk_t k = { 0 };
        ST_SAME_P("fpm", qs[i], &k);
        TEST_ASSERT_FMT(k.mat == 0, "%s: materialized %llu", qs[i], (unsigned long long)k.mat);
        TEST_ASSERT_FMT(k.sel + k.refine == 1, "%s: no STR selection", qs[i]);
        ST_SAME_MEM(ST_FPM_LOAD2, qs[i]);
    }
    PASS();
}

/* An out-of-range code in the rows a filter reads: corrupt naming the
 * file, in the STR selection and in a top-k predicate; rows the filter
 * skips are not read.  STR `in` on a DICT column answers in both
 * generations (ruling Q1 predates string membership). */
#define ST_FF_TABLE "(table [s v w] (list (as 'STR (map (fn [j] (format \"value % of the domain\" (% (* j 7919) 300))) (til 70000))) (til 70000) " \
    "(as 'U8 (map (fn [j] (if (< j 1000) 1 0)) (til 70000)))))"
#define ST_FF_LOAD2 "(set T (.db.splayed.get \"" ST_TMP "/ff2/\"))"
static test_result_t test_idict_filter_in(void) {
    ST_SAVE2("ff", ST_FF_TABLE);
    ST_Q_OK_N("(set M " ST_FF_TABLE ")");
    /* STR `in` on a DICT column answers as over the in-memory table, in both
     * generations (string membership, dev #789: no longer nyi) */
    static const char* const inq[] = {
        "(count (select {from: T where: (in s [\"a\" \"b\"])}))",
        "(count (select {from: T where: (in s [\"value 3 of the domain\" \"b\"])}))",
    };
    for (size_t i = 0; i < sizeof inq / sizeof inq[0]; i++) {
        ST_SAME("ff", inq[i], NULL);
        ST_SAME_MEM(ST_FF_LOAD2, inq[i]);
    }
    PASS();
}

/* The runtime DICT is gone: a bare all-STR_DICT file of 70000 rows (no
 * recorded kind) materializes without a DICT, as generation 0's bare
 * ray_col_save does, and ray_enccol_may_have_index is false. */
static test_result_t test_idict_runtime_gone(void) {
    ST_Q_OK("(set S (as 'STR (map (fn [j] (format \"value % of the domain\" (% (* j 7919) 300))) (til 70000))))");
    ray_t* sv = st_hold(ray_eval_str("S"));
    TEST_ASSERT_TRUE(sv && !RAY_IS_ERR(sv));
    TEST_ASSERT_EQ_I(ray_col_save_gen(sv, STP("/rt"), 2), RAY_OK);
    for (int k = 0; k < 2; k++) TEST_ASSERT_FALSE(st_dirent(STP("/rt"), k).flags & RAY_ENC_STAT_ABSENT);  /* all STR_DICT */
    TEST_ASSERT_EQ_I(st_hdr(STP("/rt")).index_kind, 0);
    ray_t* c = st_hold(ray_col_mmap(STP("/rt")));
    TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c));
    TEST_ASSERT_FALSE(ray_enccol_may_have_index(c));
    const ray_enc_idict_t* d = (const ray_enc_idict_t*)1;
    TEST_ASSERT_NULL(ray_enccol_idict(ray_enccol_of(c), &d));
    TEST_ASSERT_NULL(d);
    int64_t code = 0;
    TEST_ASSERT_NULL(ray_enccol_idict_code(ray_enccol_of(c), "x", 1, &code));
    TEST_ASSERT_EQ_I(code, -2);
    ray_t* m = ray_enccol_materialize(c);
    TEST_ASSERT_TRUE(m && !RAY_IS_ERR(m));
    TEST_ASSERT_EQ_I(ray_index_kind(m), RAY_IDX_NONE);
    PASS();
}

/* Review fix 4: pool workers race the first touch of both tiers on a fresh
 * column.  Sound file: every racer sees the one entry-tier blob, the one
 * code-tier vector and the right codes (code of row i is i % 300), and the
 * racers' heaps together keep exactly what one serial first touch keeps
 * (the published blob and vector; no loser keeps a copy).  Forged files (a
 * duplicate entry: the entry tier; a late code: the code tier): every racer
 * gets the one cached corrupt verdict, and no racer's heap keeps anything
 * of the failed attempt.  Every iteration requires every racer to have
 * left the barrier with all racers arrived, so a barrier timeout (racers
 * run one after another) fails instead of passing serially. */
#define IR_SLOTS 64
typedef struct {
    ray_enccol_t*      e;
    int                mode;                   /* 0 sound, 1 entry tier forged, 2 code tier forged */
    _Atomic(int)       arrived;
    int                want;                   /* soft barrier: the pool's worker count */
    _Atomic(int)       next;
    const void*        d[IR_SLOTS];
    const void*        cv[IR_SLOTS];
    char               msg[IR_SLOTS][128];
    int                bad[IR_SLOTS];
    int64_t            leak[IR_SLOTS];         /* the racer's heap delta over its window */
    int                met[IR_SLOTS];          /* the racer left the barrier with every racer arrived */
    uint32_t           wid[IR_SLOTS];
} ir_race_t;
static void ir_race_task(void* ctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)lo; (void)hi;
    ir_race_t* x = ctx;
    const int k = atomic_fetch_add(&x->next, 1);
    if (k >= IR_SLOTS) return;
    x->wid[k] = wid;
    atomic_fetch_add(&x->arrived, 1);
    /* bounded by wall clock, not a spin count: a late wake-up (a loaded
     * machine, sanitizers) still meets the barrier; only "never arrived"
     * times out, and met[k] makes that fail the test */
    const int64_t deadline = ray_time_now_ms() + 2000;
    for (unsigned spin = 1; atomic_load(&x->arrived) < x->want; spin++)
        if (!(spin & 4095) && ray_time_now_ms() > deadline) break;
    x->met[k] = atomic_load(&x->arrived) >= x->want;   /* else a timeout: the racers ran serially */
    ray_mem_stats_t m0, m1;
    const ray_enc_idict_t* d = NULL;
    ray_t* cv = NULL;
    if (x->mode == 2) {                        /* the entry tier holds: measure the code tier alone */
        ray_t* err = ray_enccol_idict(x->e, &d);
        if (err) { x->bad[k] = 1; ray_error_free(err); return; }
        x->d[k] = d;
    }
    ray_mem_stats(&m0);
    ray_t* err = x->mode == 2 ? NULL : ray_enccol_idict(x->e, &d);
    if (!err && x->mode != 2) x->d[k] = d;
    if (!err) err = ray_enccol_idict_codes_vec(x->e, &cv);
    if (!err) {
        ray_mem_stats(&m1);
        x->leak[k] = (int64_t)m1.bytes_allocated - (int64_t)m0.bytes_allocated;
    }
    if (err) {
        snprintf(x->msg[k], sizeof x->msg[k], "%s: %s", ray_err_code(err), ray_error_msg() ? ray_error_msg() : "");
        ray_error_free(err);
        ray_mem_stats(&m1);
        x->leak[k] = (int64_t)m1.bytes_allocated - (int64_t)m0.bytes_allocated;
        return;
    }
    x->cv[k] = cv;
    const int32_t* all = (const int32_t*)ray_data(cv);
    for (int64_t i = 0; i < cv->len; i++) if (all[i] != (int32_t)(i % 300)) { x->bad[k] = 1; break; }
    const int64_t r0 = ((int64_t)k * 1000) % 69000;
    const int32_t* cd = NULL;
    ray_t* re = ray_enccol_idict_codes(x->e, r0, 1000, &cd);
    if (re) { ray_error_free(re); x->bad[k] = 1; return; }
    for (int64_t i = 0; i < 1000; i++) if (cd[i] != (int32_t)((r0 + i) % 300)) { x->bad[k] = 1; break; }
}

static test_result_t test_idict_first_touch_race(void) {
    ST_Q_OK("(set S (as 'STR (map (fn [j] (format \"value % of the domain\" (% (* j 7919) 300))) (til 70000))))");
    ST_Q_OK("(.db.splayed.set \"" ST_TMP "/ra/\" (table [s] (list S)) {compress: true})");
    char p[600]; TEST_ASSERT_TRUE(st_live("/ra", "s", p, sizeof p));
    ray_enc_hdr_t eh = st_hdr(p);
    TEST_ASSERT_EQ_I(eh.index_kind, RAY_IDX_DICT);
    ray_pool_t* pool = ray_pool_get();
    TEST_ASSERT_NOT_NULL(pool);
    const uint32_t nw = ray_pool_total_workers(pool);
    const uint32_t ntask = nw * 2 < IR_SLOTS ? nw * 2 : IR_SLOTS;
    /* What one serial first touch keeps: on this thread's buddy heap (kept)
     * and in direct mappings (kept_direct, process-wide).  The racers' per-
     * thread bytes_allocated deltas are compared with `kept`, which assumes
     * every heap rounds a block alike (true: one buddy policy for all
     * threads); direct mappings are process-wide, so they are compared once
     * per iteration around the whole dispatch (the main thread allocates
     * nothing else meanwhile). */
    int64_t kept = 0, kept_direct = 0;
    {
        ray_t* c = ray_col_mmap(p);
        TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c));
        ray_mem_stats_t m0, m1;
        const ray_enc_idict_t* d = NULL; ray_t* cv = NULL;
        ray_mem_stats(&m0);
        ray_t* err = ray_enccol_idict(ray_enccol_of(c), &d);
        if (!err) err = ray_enccol_idict_codes_vec(ray_enccol_of(c), &cv);
        ray_mem_stats(&m1);
        ray_release(c);
        if (err) ray_error_free(err);
        TEST_ASSERT_TRUE(err == NULL && d && cv);
        kept = (int64_t)m1.bytes_allocated - (int64_t)m0.bytes_allocated;
        kept_direct = (int64_t)m1.direct_bytes - (int64_t)m0.direct_bytes;
        TEST_ASSERT_TRUE(kept > 0);
    }
    static ir_race_t x;
    bool workers_seen = false;
    {
        const int mode = 0;
        for (int it = 0; it < 40; it++) {
            ray_t* c = ray_col_mmap(p);
            TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c));
            memset(&x, 0, sizeof x);
            x.e = ray_enccol_of(c); x.mode = mode; x.want = (int)nw;
            ray_mem_stats_t dm0, dm1;
            ray_mem_stats(&dm0);
            ray_pool_dispatch_n(pool, ir_race_task, &x, ntask);
            ray_mem_stats(&dm1);
            const int64_t held_direct = (int64_t)dm1.direct_bytes - (int64_t)dm0.direct_bytes;
            const int n = atomic_load(&x.next) < (int)ntask ? atomic_load(&x.next) : (int)ntask;
            bool ok = n == (int)ntask;
            int64_t held = 0;
            for (int k = 0; k < n && ok; k++) {
                ok = !x.bad[k] && x.met[k] && x.leak[k] >= 0;
                held += x.leak[k];
                ok = ok && x.msg[k][0] == 0 && x.d[k] == x.d[0] && x.cv[k] == x.cv[0] &&
                     x.cv[k] == (const void*)x.e->icodes && x.d[k] != NULL;
            }
            if (ok) ok = held == kept && held_direct == kept_direct;   /* the one blob and vector, nothing else */
            for (int k = 1; k < n; k++) if (x.wid[k] != x.wid[0]) { workers_seen = true; break; }
            ray_release(c);
            TEST_ASSERT_FMT(ok, "mode %d iteration %d (%d tasks, held %lld of %lld, direct %lld of %lld): %s", mode, it, n,
                            (long long)held, (long long)kept, (long long)held_direct,
                            (long long)kept_direct, n ? x.msg[0] : "");
        }
    }
    if (pool->n_workers > 0) TEST_ASSERT_TRUE(workers_seen);   /* the racers ran on more than one worker */
    PASS();
}

/* The automatic DICT is kept exactly when the file with it is no larger
 * than the generation-0 file of the same column with its DICT (#1094), as
 * generation 0 writes it: ray_col_save(_bulk), then ray_col_append_index of
 * ray_index_dict_compute, headers and padding included.  Each column is
 * written twice through the column writer, once keeping the DICT whatever
 * it costs (that file's size) and once deciding.  The sweep (inline and
 * pooled strings, a null every 7th row, 1 to 250 distinct; 250 rows, so
 * the code block does not end 32-aligned) crosses the bound in steps
 * smaller than either file's padding, so an estimate that leaves out the
 * padding or generation 0's headers keeps a DICT that does not fit or
 * leaves out one that does. */
static uint64_t st_file_size(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    long end = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    fclose(f);
    return end > 0 ? (uint64_t)end : 0;
}

static uint64_t st_kif_gen0(ray_t* v) {
    char path[1024];
    snprintf(path, sizeof path, "%s", STP("/kif0"));
    if (ray_col_save_bulk(v, path) != RAY_OK) return 0;        /* ray_col_save without the fsync */
    ray_t* ix = ray_index_dict_compute(v);
    if (!ix || RAY_IS_ERR(ix)) { if (ix) ray_error_free(ix); return 0; }
    ray_err_t e = ray_col_append_index(path, ray_index_payload(ix), v->len, RAY_STR);
    ray_release(ix);
    return e == RAY_OK ? st_file_size(path) : 0;
}

static uint64_t st_kif_write(ray_t* v, bool keep, uint8_t* kind) {
    FILE* f = fopen(STP("/kif"), "wb+");
    if (!f) return 0;
    ray_encw_t w; memset(&w, 0, sizeof w);
    const char* pool = v->str_pool ? (const char*)ray_data(v->str_pool) : NULL;
    ray_err_t e = ray_encw_begin(&w, f, RAY_STR, 0, 0, v->len, 0, RAY_IDX_DICT, 0);
    w.keep_dict = keep;                                    /* the save's index: true */
    if (e == RAY_OK) e = ray_encw_chunk(&w, ray_data(v), pool, v->len);
    if (e == RAY_OK) e = ray_encw_finish(&w);
    uint64_t size = 0;
    ray_enc_hdr_t eh;
    if (e == RAY_OK && fseek(f, 32, SEEK_SET) == 0 && fread(&eh, 1, sizeof eh, f) == sizeof eh &&
        fseek(f, 0, SEEK_END) == 0) {
        long end = ftell(f);
        if (end > 0) { size = (uint64_t)end; *kind = eh.index_kind; }
    }
    ray_encw_free(&w);
    fclose(f);
    return size;
}

static test_result_t test_idict_kept_iff_fits(void) {
    static const int lens[] = { 5, 13, 20, 33 };
    int kept = 0, dropped = 0;
    for (int li = 0; li < 4; li++) {
        for (int k = 1; k <= 250; k++) {
            const int L = lens[li];
            ray_t* v = ray_vec_new(RAY_STR, 250);
            for (int i = 0; i < 250 && v && !RAY_IS_ERR(v); i++) {
                char b[40];
                int m = i % 7 ? L : 0;                     /* "" is the null */
                snprintf(b, sizeof b, "%0*d", L, i % k);
                v = ray_str_vec_append(v, b, (size_t)m);
            }
            TEST_ASSERT_TRUE(v && !RAY_IS_ERR(v));
            const uint64_t gen0 = st_kif_gen0(v);          /* the real generation-0 file */
            uint8_t kind_with = 0, kind = 0;
            uint64_t with = st_kif_write(v, true, &kind_with);
            uint64_t size = st_kif_write(v, false, &kind);
            ray_release(v);
            TEST_ASSERT_TRUE(with > 0 && size > 0 && gen0 > 0);
            TEST_ASSERT_EQ_I(kind_with, RAY_IDX_DICT);
            const bool fits = with <= gen0;
            TEST_ASSERT_FMT(kind == (fits ? RAY_IDX_DICT : 0),
                            "%d-byte strings, %d distinct: %llu bytes with the DICT against %llu, index kind %d",
                            L, k, (unsigned long long)with, (unsigned long long)gen0, kind);
            TEST_ASSERT_TRUE(size <= gen0 || !fits);
            if (fits) { TEST_ASSERT_EQ_U(size, with); kept++; }
            else { TEST_ASSERT_TRUE(size < with); dropped++; }
        }
    }
    TEST_ASSERT_TRUE(kept > 0 && dropped > 0);            /* the sweep crosses the bound */
    PASS();
}

/* #1646: a whole decode of an FSST STR column measures each cell's expanded
 * length once: the pool sizing (run a chunk per pool task) measures every
 * FSST cell, and the decode expands each once into a buffer (on the
 * stack, or from the heap for a vector holding a longer cell).  Several chunks, cells inline (12 bytes or
 * less) and pooled, nulls and a few cells of 6000 bytes: the materialized
 * column equals the one saved. */
static const char* gen_1646(int64_t i, char* b) {
    if (i % 101 == 0) return "";
    if (i % 7 == 0) { snprintf(b, 64, "k%lld", (long long)(i % 9999)); return b; }
    snprintf(b, 64, "category number %lld long", (long long)i);
    return b;
}
static test_result_t test_fsst_measured_once(void) {
    const int64_t n = 3 * 65536 + 777;
    ray_t* v = ray_vec_new(RAY_STR, n);
    char b[64];
    static char big[6001];
    int64_t longs = 0;
    for (int64_t i = 0; i < n; i++) {
        if (i % 50000 == 3) {
            for (int k = 0; k < 6000; k++) big[k] = (char)('!' + (k * 7919 + i) % 90);
            v = ray_str_vec_append(v, big, 6000);
            longs++;
            continue;
        }
        const char* x = gen_1646(i, b);
        v = ray_str_vec_append(v, x, strlen(x));
    }
    TEST_ASSERT_EQ_I(ray_col_save_gen(v, STP("/m1646"), 2), RAY_OK);
    int64_t fsst_rows = 0;
    for (int64_t vec = 0; vec < ray_enc_nvecs(n); vec++)
        if (st_desc_enc(STP("/m1646"), vec, NULL) == RAY_ENC_FSST) fsst_rows += ray_enc_vec_len(n, vec);
    TEST_ASSERT_TRUE(fsst_rows > n / 2);
    ray_t* c = ray_col_mmap(STP("/m1646"));
    TEST_ASSERT_TRUE(c && !RAY_IS_ERR(c));
    uint64_t before = ray_enccol_test_fsst_measured();
    ray_t* m = ray_enccol_materialize(c);
    uint64_t measured = ray_enccol_test_fsst_measured() - before;
    TEST_ASSERT_TRUE(m && !RAY_IS_ERR(m));
    TEST_ASSERT_EQ_I(m->len, n);
    int64_t diff = 0;
    for (int64_t i = 0; i < n; i++) {
        size_t la = 0, lb = 0;
        const char* pa = ray_str_vec_get(v, i, &la);
        const char* pb = ray_str_vec_get(m, i, &lb);
        if (la != lb || (la && memcmp(pa, pb, la) != 0)) diff++;
    }
    ray_release(c);
    ray_release(v);
    TEST_ASSERT_EQ_I(diff, 0);
    /* once per FSST cell: the long ones expand into a heap buffer */
    TEST_ASSERT_FMT((int64_t)measured == fsst_rows && longs > 0,
                    "measured %llu FSST cells, the column has %lld", (unsigned long long)measured, (long long)fsst_rows);
    PASS();
}

/* #1645: which segments of a generation-2 STR column a like reads by
 * vector.  A segment of STR_DICT vectors always (no string is decoded);
 * one of FSST / RAW vectors is materialized as before when its decode
 * fits the decode cache's budget, read in place once cached, and read by
 * vector only when it does not fit.  Every answer equals the plain one. */
#define LK_DIR ST_TMP "/lk"
#define LK_MK \
    "(set lc (fn [o] (table [k s] (list (+ o (til 70000)) (map (fn [j] (if (== 0 (% j 13)) \"\" (format \"category number % long\" (% j 37)))) (til 70000))))))" \
    "(set un (fn [o] (table [k s] (list (+ o (til 70000)) (map (fn [j] (format \"order number %\" (+ o j))) (til 70000))))))"
#define LK_SUM(T, PAT) "(sum (at (select {from: " T " where: (like s \"" PAT "\")}) 'k))"
#define LK_SAME(T, R, PAT) "(== " LK_SUM(T, PAT) " " LK_SUM(R, PAT) ")"
static test_result_t test_like_policy(void) {
    ST_Q_OK(LK_MK);
    const char* saves[] = {
        "(.db.splayed.set \"" LK_DIR "/d/2026.01.01/t/\" (lc 0) \"" LK_DIR "/d/.sym\" {compress: true})",
        "(.db.splayed.set \"" LK_DIR "/d/2026.01.02/t/\" (lc 70000) \"" LK_DIR "/d/.sym\" {compress: true})",
        "(.db.splayed.set \"" LK_DIR "/u/2026.01.01/t/\" (un 0) \"" LK_DIR "/u/.sym\" {compress: true})",
        "(.db.splayed.set \"" LK_DIR "/u/2026.01.02/t/\" (un 70000) \"" LK_DIR "/u/.sym\" {compress: true})",
        "(.db.splayed.set \"" LK_DIR "/m/2026.01.01/t/\" (lc 0) \"" LK_DIR "/m/.sym\" {compress: true})",
        "(.db.splayed.set \"" LK_DIR "/m/2026.01.02/t/\" (un 70000) \"" LK_DIR "/m/.sym\" {compress: true})",
        "(.db.splayed.set \"" LK_DIR "/p/2026.01.01/t/\" (lc 0) \"" LK_DIR "/p/.sym\" {compress: false})",
        "(.db.splayed.set \"" LK_DIR "/p/2026.01.02/t/\" (lc 70000) \"" LK_DIR "/p/.sym\" {compress: false})",
        "(.db.splayed.set \"" LK_DIR "/q/2026.01.01/t/\" (un 0) \"" LK_DIR "/q/.sym\" {compress: false})",
        "(.db.splayed.set \"" LK_DIR "/q/2026.01.02/t/\" (un 70000) \"" LK_DIR "/q/.sym\" {compress: false})",
        "(.db.splayed.set \"" LK_DIR "/r/2026.01.01/t/\" (lc 0) \"" LK_DIR "/r/.sym\" {compress: false})",
        "(.db.splayed.set \"" LK_DIR "/r/2026.01.02/t/\" (un 70000) \"" LK_DIR "/r/.sym\" {compress: false})",
    };
    for (size_t i = 0; i < sizeof saves / sizeof saves[0]; i++) ST_Q_OK(saves[i]);
    ST_Q_OK("(set D (.db.parted.get \"" LK_DIR "/d\" 't))");
    ST_Q_OK("(set U (.db.parted.get \"" LK_DIR "/u\" 't))");
    ST_Q_OK("(set P (.db.parted.get \"" LK_DIR "/p\" 't))");
    ST_Q_OK("(set Q (.db.parted.get \"" LK_DIR "/q\" 't))");
    ST_Q_OK("(set R (.db.parted.get \"" LK_DIR "/r\" 't))");

    /* dictionary vectors: by vector, nothing decoded */
    uint64_t bv = ray_like_test_by_vector();
    int64_t cache0 = ray_enccol_cache_bytes();
    ST_Q_TRUE(LK_SAME("D", "P", "*number 1? long"));
    ST_Q_TRUE(LK_SAME("D", "P", ""));
    TEST_ASSERT_EQ_U(ray_like_test_by_vector() - bv, 4);
    TEST_ASSERT_EQ_I(ray_enccol_cache_bytes(), cache0);

    /* FSST / RAW vectors whose decode fits the budget: decoded whole, as before */
    bv = ray_like_test_by_vector();
    ST_Q_TRUE(LK_SAME("U", "Q", "order number 1*"));
    TEST_ASSERT_EQ_U(ray_like_test_by_vector() - bv, 0);
    int64_t cache1 = ray_enccol_cache_bytes();
    TEST_ASSERT_TRUE(cache1 > cache0);

    /* already cached: read in place, nothing decoded again */
    ST_Q_TRUE(LK_SAME("U", "Q", "*7?"));
    TEST_ASSERT_EQ_U(ray_like_test_by_vector() - bv, 0);
    TEST_ASSERT_TRUE(ray_enccol_cache_bytes() <= cache1);   /* no decode added */

    /* a budget the decode does not fit: by vector, nothing decoded; the
     * dictionary partition by vector as always */
    int64_t prev = ray_heap_anon_watermark();
    ray_heap_set_anon_watermark(ray_enccol_cache_bytes() * 4 + (1 << 20));
    ST_Q_OK("(set M (.db.parted.get \"" LK_DIR "/m\" 't))");
    bv = ray_like_test_by_vector();
    bool same = st_q_true(LK_SAME("M", "R", "*1*"));
    uint64_t got = ray_like_test_by_vector() - bv;
    int64_t cache2 = ray_enccol_cache_bytes();
    ray_heap_set_anon_watermark(prev);
    TEST_ASSERT_FMT(same, "%s", st_msg);
    TEST_ASSERT_EQ_U(got, 2);
    TEST_ASSERT_TRUE(cache2 <= cache1);                     /* no decode added */
    PASS();
}

const test_entry_t encstr_entries[] = {
    { "encstr/strdict_body",       test_strdict_body,       st_setup, st_teardown },
    { "encstr/fsst_body",          test_fsst_body,          st_setup, st_teardown },
    { "encstr/fsst_train_verdict", test_fsst_train_verdict, st_setup, st_teardown },
    { "encstr/fsst_measured_once", test_fsst_measured_once, st_setup, st_teardown },
    { "encstr/writer_strdict",     test_writer_strdict,     st_setup, st_teardown },
    { "encstr/writer_fsst",        test_writer_fsst,        st_setup, st_teardown },
    { "encstr/writer_two_entries", test_writer_two_entries, st_setup, st_teardown },
    { "encstr/range_reads_str",    test_range_reads_str,    st_setup, st_teardown },
    { "encstr/range_shared_entry", test_range_shared_entry, st_setup, st_teardown },
    { "encstr/strdict_lookup",     test_strdict_lookup,       st_setup, st_teardown },
    { "encstr/force_str_wins",     test_force_str_wins,     st_setup, st_teardown },
    { "encstr/stats_chokepoint",   test_stats_chokepoint,   st_q_setup, st_q_teardown },
    { "encstr/like_policy",        test_like_policy,        st_q_setup, st_q_teardown },
    { "encstr/stats_chokepoint_pooled", test_stats_chokepoint_pooled, st_q_setup, st_q_teardown },
    { "encstr/dict_slot_spread",   test_dict_slot_spread,   st_setup, st_teardown },
    { "encstr/pool_order",         test_pool_order,         st_setup, st_teardown },
    { "encstr/dict_equals_gen0",   test_dict_equals_gen0,   st_q_setup, st_q_teardown },
    { "encstr/dict_variants",      test_dict_variants,      st_q_setup, st_q_teardown },
    { "encstr/fsst_scopes_query",  test_fsst_scopes_query,  st_q_setup, st_q_teardown },
    { "encstr/dict_inband_nulls",  test_dict_inband_nulls,  st_q_setup, st_q_teardown },
    { "encstr/dict_oom_retry",     test_dict_oom_retry,     st_q_setup, st_q_teardown },
    { "encstr/filter_strdict",     test_filter_strdict,     st_q_setup, st_q_teardown },
    { "encstr/filter_decided",     test_filter_decided,     st_q_setup, st_q_teardown },
    { "encstr/filter_chained",     test_filter_chained,     st_q_setup, st_q_teardown },
    { "encstr/filter_parted",      test_filter_parted,      st_q_setup, st_q_teardown },
    { "encstr/filter_mixed_chunks", test_filter_mixed_chunks, st_q_setup, st_q_teardown },
    { "encstr/filter_materialized", test_filter_materialized, st_q_setup, st_q_teardown },
    { "encstr/remap_hash_parity",  test_remap_hash_parity,  st_q_setup, st_q_teardown },
    { "encstr/cross_segment_codes", test_cross_segment_codes, st_q_setup, st_q_teardown },
    { "encstr/groupby_selection",  test_groupby_selection,  st_q_setup, st_q_teardown },
    { "encstr/mixed_str_groupby",  test_mixed_str_groupby,  st_q_setup, st_q_teardown },
    { "encstr/groupby_remap_oom",  test_groupby_remap_oom,  st_q_setup, st_q_teardown },
    { "encstr/abandonment",               test_abandonment,               st_setup,   st_teardown },
    { "encstr/representation_not_value",  test_representation_not_value,  st_setup,   st_teardown },
    { "encstr/stream_equals_resident",    test_stream_equals_resident,    st_q_setup, st_q_teardown },
    { "encstr/idict_build_condition", test_idict_build_condition, st_q_setup, st_q_teardown },
    { "encstr/idict_not_inherited",   test_idict_not_inherited,   st_q_setup, st_q_teardown },
    { "encstr/idict_mixed_encodings", test_idict_mixed_encodings, st_q_setup, st_q_teardown },
    { "encstr/idict_runtime_gone",    test_idict_runtime_gone,    st_q_setup, st_q_teardown },
    { "encstr/idict_first_touch_race", test_idict_first_touch_race, st_q_setup, st_q_teardown },
    { "encstr/idict_groupby",        test_idict_groupby,        st_q_setup, st_q_teardown },
    { "encstr/idict_groupby_parted", test_idict_groupby_parted, st_q_setup, st_q_teardown },
    { "encstr/idict_filter",        test_idict_filter,        st_q_setup, st_q_teardown },
    { "encstr/idict_filter_parted", test_idict_filter_parted, st_q_setup, st_q_teardown },
    { "encstr/idict_filter_in",   test_idict_filter_in, st_q_setup, st_q_teardown },
    { "encstr/idict_filter_parted_mixed", test_idict_filter_parted_mixed, st_q_setup, st_q_teardown },
    { "encstr/idict_kept_iff_fits",  test_idict_kept_iff_fits,  st_setup,   st_teardown },
    { NULL, NULL, NULL, NULL },
};
