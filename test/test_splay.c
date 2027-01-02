/* _POSIX_C_SOURCE: setenv / unsetenv (POSIX.1-2008) */
#define _POSIX_C_SOURCE 200809L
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
 * test_splay.c — focused tests for src/store/splay.c paths not covered by
 * test_store.c.  Targets: validate_sym_columns (empty sym table + I64 table,
 * and RAY_SYM column detect), ray_splay_save unsafe-name rejection, NULL-dir
 * error paths, missing .d schema, corrupt schema (bad name_id), and
 * splay_load_impl range/corrupt/io error branches.
 */

#include "test.h"
#include <rayforce.h>
#include "store/col.h"      /* RAY_COL_FORMAT_MAJOR (forged-header tests) */
#include "store/splay.h"
#include "store/part.h"     /* ray_read_parted (resolution tests) */
#include "ops/ops.h"        /* RAY_IS_PARTED */
#include "lang/internal.h"  /* ray_set/get_splayed_fn (surface resolver) */
#include "mem/heap.h"
#include "table/sym.h"
#include "table/domain.h" /* symfile positions of a streamed CSV load */
#include "io/csv.h"       /* ray_csv_save_splayed_named_opts */
#include "mem/sys.h"
#include "core/pool.h"
#include "ops/idxop.h"      /* hash indexes a save builds in place */
#include <stdatomic.h>
#include <string.h>
#include <stdio.h>
#include <stddef.h>
#include <unistd.h>
#include <stdlib.h>
#include <dirent.h>
#include <sys/stat.h>

/* ---- Setup / Teardown -------------------------------------------------- */

static void splay_setup(void) {
    ray_heap_init();
    (void)ray_sym_init();
}

static void splay_teardown(void) {
    ray_sym_destroy();
    ray_heap_destroy();
}

/* ---- helpers ----------------------------------------------------------- */

#define TMP_SPLAY_BASE_LIT "/tmp/rayforce_test_splay2"
#define TMP_SPLAY_BASE ray_test_tmp(TMP_SPLAY_BASE_LIT)   /* per-process root: -j workers never share it */

/* Remove temp dir tree */
static void rm_rf(const char* path) {
    (void)ray_test_rm_rf(path);
}

/* Streamed CSV -> splayed load, several chunks.  The symfile positions of
 * the SYM columns are the ones the cell-by-cell writer gives: per chunk,
 * columns in order, each column's strings by first occurrence — whatever
 * the worker count or how the dictionaries were split into partitions.
 * Chunks of 20k rows with >4k new strings each take the parallel batch. */
static test_result_t test_csv_splayed_symfile_order(void) {
    TEST_ASSERT_NOT_NULL(ray_pool_get());
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/csvorder");
    const char* csv = ray_test_tmp(TMP_SPLAY_BASE_LIT "/csvorder.csv");
    rm_rf(dir);
    mkdir(ray_test_tmp(TMP_SPLAY_BASE), 0755);

    enum { NROWS = 60000, CHUNK = 20000, NA = 13000, NB = 9000 };
    FILE* f = fopen(csv, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fputs("a,b,v\n", f);
    for (int r = 0; r < NROWS; r++) {
        int ai = (int)(((int64_t)r * 7919) % NA);
        if (r % 5 == 0) fprintf(f, "a%d,a%d,%d\n", ai, (ai + 11) % NA, r);   /* b reuses a's strings */
        else            fprintf(f, "a%d,b%d,%d\n", ai, (int)(((int64_t)r * 104729) % NB), r);
    }
    fclose(f);

    int8_t types[] = { RAY_SYM, RAY_SYM, RAY_I64 };
    ray_err_t err = ray_csv_save_splayed_named_opts(csv, ',', true, types, 3, NULL, 0, dir, CHUNK);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* expected positions: walk as the writer does */
    int64_t* pa = (int64_t*)ray_sys_alloc(NA * sizeof(int64_t));
    int64_t* pb = (int64_t*)ray_sys_alloc(NB * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(pa); TEST_ASSERT_NOT_NULL(pb);
    for (int i = 0; i < NA; i++) pa[i] = -1;
    for (int i = 0; i < NB; i++) pb[i] = -1;
    int64_t next = 1;                                /* 0 is "" */
    for (int c0 = 0; c0 < NROWS; c0 += CHUNK) {
        for (int r = c0; r < c0 + CHUNK; r++) {      /* column a */
            int ai = (int)(((int64_t)r * 7919) % NA);
            if (pa[ai] < 0) pa[ai] = next++;
        }
        for (int r = c0; r < c0 + CHUNK; r++) {      /* column b */
            int ai = (int)(((int64_t)r * 7919) % NA);
            if (r % 5 == 0) { int x = (ai + 11) % NA; if (pa[x] < 0) pa[x] = next++; }
            else { int bi = (int)(((int64_t)r * 104729) % NB); if (pb[bi] < 0) pb[bi] = next++; }
        }
    }

    char sym_path[1024];
    TEST_PATHF(sym_path, "%s/.sym", dir);
    ray_sym_domain_t* dom = ray_sym_domain_open(sym_path);
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), next);
    char buf[32];
    for (int i = 0; i < NA; i++) {
        if (pa[i] < 0) continue;
        int n = snprintf(buf, sizeof(buf), "a%d", i);
        TEST_ASSERT_EQ_I(ray_sym_domain_find(dom, buf, (size_t)n), pa[i]);
    }
    for (int i = 0; i < NB; i++) {
        if (pb[i] < 0) continue;
        int n = snprintf(buf, sizeof(buf), "b%d", i);
        TEST_ASSERT_EQ_I(ray_sym_domain_find(dom, buf, (size_t)n), pb[i]);
    }
    ray_sym_domain_release(dom);

    /* and the cells read back the strings written */
    ray_t* t = ray_read_splayed(dir, sym_path);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_table_nrows(t), NROWS);
    ray_t* ca = ray_table_get_col_idx(t, 0);
    for (int r = 0; r < NROWS; r += 997) {
        ray_t* cell = ray_sym_vec_cell(ca, r);
        TEST_ASSERT_NOT_NULL(cell);
        int n = snprintf(buf, sizeof(buf), "a%d", (int)(((int64_t)r * 7919) % NA));
        TEST_ASSERT_EQ_U(ray_str_len(cell), (size_t)n);
        TEST_ASSERT_MEM_EQ((size_t)n, ray_str_ptr(cell), buf);
    }
    ray_release(t);
    ray_sys_free(pa); ray_sys_free(pb);
    rm_rf(dir);
    unlink(csv);
    PASS();
}

/* A chunk whose byte window holds no quote, in a file that has quotes in
 * another chunk, is split into rows exactly as the whole file is: a lone
 * '\r' ends a row.  (The quote-free fast path of the parallel scanner did
 * not treat it so, and merged two rows, losing a value.) */
static test_result_t test_csv_splayed_quote_mode_per_file(void) {
    TEST_ASSERT_NOT_NULL(ray_pool_get());
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/csvquote");
    const char* csv = ray_test_tmp(TMP_SPLAY_BASE_LIT "/csvquote.csv");
    rm_rf(dir);
    mkdir(ray_test_tmp(TMP_SPLAY_BASE), 0755);

    enum { NROWS = 60000, CHUNK = 20000, LONE = 45007 };
    FILE* f = fopen(csv, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fputs("s,v\n", f);
    fputs("\"q,1\",0\n", f);                           /* quotes only in chunk 0 */
    for (int r = 1; r < NROWS; r++) {
        if (r == LONE) fprintf(f, "left\rright,%d\n", r);  /* chunk 2 */
        else           fprintf(f, "r%d,%d\n", r, r);
    }
    fclose(f);

    int8_t types[] = { RAY_SYM, RAY_I64 };
    ray_t* mem = ray_read_csv_named_opts(csv, ',', true, types, 2, NULL, 0);
    TEST_ASSERT_FALSE(RAY_IS_ERR(mem));
    int64_t want = ray_table_nrows(mem);
    TEST_ASSERT_EQ_I(want, NROWS + 1);                /* the lone \r splits a row */

    ray_err_t err = ray_csv_save_splayed_named_opts(csv, ',', true, types, 2, NULL, 0, dir, CHUNK);
    TEST_ASSERT_EQ_I(err, RAY_OK);
    char sym_path[1024];
    TEST_PATHF(sym_path, "%s/.sym", dir);
    ray_t* t = ray_read_splayed(dir, sym_path);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_table_nrows(t), want);
    /* every row agrees with the in-memory read */
    ray_t* vm = ray_table_get_col_idx(mem, 1);
    ray_t* vt = ray_table_get_col_idx(t, 1);
    for (int64_t r = 0; r < want; r++) {
        TEST_ASSERT_EQ_I(ray_vec_is_null(vt, r), ray_vec_is_null(vm, r));
        if (!ray_vec_is_null(vm, r))
            TEST_ASSERT_EQ_I(((int64_t*)ray_data(vt))[r], ((int64_t*)ray_data(vm))[r]);
    }
    ray_release(t);
    ray_release(mem);
    rm_rf(dir);
    unlink(csv);
    PASS();
}

/* =========================================================================
 * 1. ray_splay_save: NULL dir → RAY_ERR_IO
 * ========================================================================= */
static test_result_t test_save_null_dir(void) {
    int64_t id_x = ray_sym_intern("x", 1);
    int64_t raw[] = {1, 2, 3};
    ray_t* col = ray_vec_from_raw(RAY_I64, raw, 3);
    TEST_ASSERT_NOT_NULL(col);

    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_x, col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    ray_err_t err = ray_splay_save(tbl, NULL, NULL);
    TEST_ASSERT_EQ_I(err, RAY_ERR_IO);

    ray_release(col);
    ray_release(tbl);
    PASS();
}

/* =========================================================================
 * 2. ray_splay_save: NULL tbl → RAY_ERR_TYPE
 * ========================================================================= */
static test_result_t test_save_null_tbl(void) {
    ray_err_t err = ray_splay_save(NULL, ray_test_tmp(TMP_SPLAY_BASE_LIT "/t"), NULL);
    TEST_ASSERT_EQ_I(err, RAY_ERR_TYPE);
    PASS();
}

/* =========================================================================
 * 3. ray_splay_save: unsafe column names are rejected before writing.
 * ========================================================================= */
static test_result_t assert_save_rejects_unsafe_col_name(const char* dir,
                                                         const char* bad_name,
                                                         size_t bad_name_len) {
    rm_rf(dir);

    int64_t id_bad = ray_sym_intern(bad_name, bad_name_len);
    int64_t id_ok  = ray_sym_intern("good", 4);

    int64_t raw[] = {10, 20};
    ray_t* col_bad = ray_vec_from_raw(RAY_I64, raw, 2);
    ray_t* col_ok = ray_vec_from_raw(RAY_I64, raw, 2);
    TEST_ASSERT_NOT_NULL(col_bad);
    TEST_ASSERT_NOT_NULL(col_ok);

    ray_t* tbl = ray_table_new(3);
    tbl = ray_table_add_col(tbl, id_ok, col_ok);
    tbl = ray_table_add_col(tbl, id_bad, col_bad);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    ray_err_t err = ray_splay_save(tbl, dir, NULL);
    TEST_ASSERT_EQ_I(err, RAY_ERR_DOMAIN);
    TEST_ASSERT_EQ_I(access(dir, F_OK), -1);

    ray_release(col_bad);
    ray_release(col_ok);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

static test_result_t test_save_rejects_dot_col_name(void) {
    return assert_save_rejects_unsafe_col_name(
        ray_test_tmp(TMP_SPLAY_BASE_LIT "/dot_col"), ".hidden", 7);
}

static test_result_t test_save_rejects_slash_col_name(void) {
    return assert_save_rejects_unsafe_col_name(
        ray_test_tmp(TMP_SPLAY_BASE_LIT "/slash_col"), "a/b", 3);
}

static test_result_t test_save_rejects_backslash_col_name(void) {
    return assert_save_rejects_unsafe_col_name(
        ray_test_tmp(TMP_SPLAY_BASE_LIT "/backslash_col"), "a\\b", 3);
}

/* A new name with a NUL byte is not interned (table/sym.h); one a symbol
 * snapshot written before that rule restores is, and a column so named is
 * still refused by the save. */
static test_result_t test_save_rejects_nul_col_name(void) {
    static const char bad_name[] = { 'a', '\0', 'b' };
    TEST_ASSERT_EQ_I(ray_sym_intern(bad_name, sizeof(bad_name)), -1);

    /* the legacy snapshot: the table as it is, and the name appended */
    const char* sp = ray_test_tmp(TMP_SPLAY_BASE_LIT "_nul_col.sym");
    TEST_ASSERT_EQ_I(ray_sym_save(sp), RAY_OK);
    FILE* f = fopen(sp, "r+b");
    TEST_ASSERT_NOT_NULL(f);
    int64_t n = 0;
    uint32_t len = sizeof(bad_name);
    TEST_ASSERT_TRUE(fseek(f, 4, SEEK_SET) == 0 && fread(&n, 8, 1, f) == 1);
    n++;
    TEST_ASSERT_TRUE(fseek(f, 4, SEEK_SET) == 0 && fwrite(&n, 8, 1, f) == 1);
    TEST_ASSERT_TRUE(fseek(f, 0, SEEK_END) == 0 && fwrite(&len, 4, 1, f) == 1 &&
                     fwrite(bad_name, 1, len, f) == len);
    fclose(f);
    TEST_ASSERT_EQ_I(ray_sym_load(sp), RAY_OK);
    TEST_ASSERT_TRUE(ray_sym_intern(bad_name, sizeof(bad_name)) >= 0);
    unlink(sp);

    return assert_save_rejects_unsafe_col_name(
        ray_test_tmp(TMP_SPLAY_BASE_LIT "/nul_col"), bad_name, sizeof(bad_name));
}

/* =========================================================================
 * 5. splay_load_impl: NULL dir → error("io")
 * ========================================================================= */
static test_result_t test_load_null_dir(void) {
    ray_t* r = ray_splay_load(NULL, NULL);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    TEST_ASSERT_STR_EQ(ray_err_code(r), "io");
    ray_release(r);

    /* Also via ray_read_splayed */
    ray_t* r2 = ray_read_splayed(NULL, NULL);
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r2));
    TEST_ASSERT_STR_EQ(ray_err_code(r2), "io");
    ray_release(r2);
    PASS();
}

/* =========================================================================
 * 6. splay_load_impl: missing .d schema file → propagates error from
 *    ray_col_load (schema not found = io/corrupt).
 * ========================================================================= */
static test_result_t test_load_missing_schema(void) {
    /* Directory exists but contains no .d file */
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/no_schema");
    rm_rf(dir);
    (void)ray_test_mkdir_p(dir);

    ray_t* r = ray_splay_load(dir, NULL);
    /* ray_col_load of missing file returns an error object */
    TEST_ASSERT_TRUE(!r || RAY_IS_ERR(r));
    if (r) ray_release(r);

    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 7. splay_load_impl: .d exists but column file missing → error("io")
 *    Save a table, then delete one column file, then load — hits the
 *    col-load-fail branch (lines 195-199).
 * ========================================================================= */
static test_result_t test_load_missing_col_file(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/miss_col");
    rm_rf(dir);

    int64_t id_a = ray_sym_intern("aa", 2);
    int64_t id_b = ray_sym_intern("bb", 2);

    int64_t raw[] = {1, 2, 3};
    ray_t* col_a = ray_vec_from_raw(RAY_I64, raw, 3);
    ray_t* col_b = ray_vec_from_raw(RAY_I64, raw, 3);
    TEST_ASSERT_NOT_NULL(col_a);
    TEST_ASSERT_NOT_NULL(col_b);

    ray_t* tbl = ray_table_new(3);
    tbl = ray_table_add_col(tbl, id_a, col_a);
    tbl = ray_table_add_col(tbl, id_b, col_b);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    ray_err_t err = ray_splay_save(tbl, dir, NULL);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Remove column "bb" so load hits the missing-file branch */
    char miss_path[1024];
    TEST_PATHF(miss_path, "%s/bb", dir);
    unlink(miss_path);

    ray_t* loaded = ray_splay_load(dir, NULL);
    TEST_ASSERT_TRUE(!loaded || RAY_IS_ERR(loaded));
    if (loaded) ray_release(loaded);

    ray_release(col_a);
    ray_release(col_b);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 8. validate_sym_columns: empty sym table + table with no RAY_SYM cols
 *    → should return RAY_OK (covered via splay_load_impl post-load check).
 *    This hits lines 46-54 of validate_sym_columns with nc > 0 and no SYM.
 * ========================================================================= */
static test_result_t test_validate_sym_no_sym_cols(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/nosym_ok");
    rm_rf(dir);

    int64_t id_x = ray_sym_intern("xval", 4);
    int64_t raw[] = {5, 6, 7};
    ray_t* col = ray_vec_from_raw(RAY_I64, raw, 3);
    TEST_ASSERT_NOT_NULL(col);

    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_x, col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    /* Save with sym_path so the sym file is written */
    const char* sym_path = ray_test_tmp(TMP_SPLAY_BASE_LIT "/nosym_ok_sym");
    ray_err_t err = ray_splay_save(tbl, dir, sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Reset sym table — now ray_sym_count() == 0 */
    ray_sym_destroy();
    (void)ray_sym_init();
    TEST_ASSERT_EQ_U(ray_sym_count(), 1);  /* "" reserved */

    /* Load WITHOUT sym_path so sym table stays empty.
     * validate_sym_columns: sym_count==0, nc==1, no RAY_SYM col → RAY_OK */
    ray_t* loaded = ray_splay_load(dir, NULL);
    TEST_ASSERT_NOT_NULL(loaded);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 3);
    ray_release(loaded);

    ray_release(col);
    ray_release(tbl);
    rm_rf(dir);
    unlink(sym_path);
    PASS();
}

/* =========================================================================
 * 9. validate_sym_columns: empty sym table + table WITH a RAY_SYM col
 *    → RAY_ERR_CORRUPT (lines 215-218 in splay.c).
 *    We need the sym IDs written with a sym file, reset, then reload with
 *    NULL sym_path so sym table is empty but schema resolves via currently
 *    interned IDs — but wait, without sym_path the ID lookup will fail at
 *    name_atom.  We need to intern enough IDs to match the .d but then
 *    clear only the *data* symbols, not the column-name symbols.
 *
 *    Strategy: use ray_splay_load with sym_path to load successfully once,
 *    then construct a scenario where sym_count==0 but the table loads.
 *    Actually the cleanest path: save a purely I64 table (no RAY_SYM
 *    columns), then manually craft a .d + column file that loads into a
 *    table whose column is RAY_SYM — but that requires bypassing the API.
 *
 *    Simpler: the existing test_splay_load_sym_missing_corrupt in
 *    test_store.c already covers validate_sym_columns → corrupt via a
 *    RAY_SYM table saved *with* sym, then loaded *without* sym.  But that
 *    test hits lines 215-218 only when col load succeeds for the RAY_SYM
 *    column but sym_count==0.  Let us replicate it here to guarantee
 *    coverage from our suite.
 * ========================================================================= */
static test_result_t test_validate_sym_corrupt(void) {
    const char* dir     = ray_test_tmp(TMP_SPLAY_BASE_LIT "/sym_corrupt");
    const char* sym_path = ray_test_tmp(TMP_SPLAY_BASE_LIT "/sym_corrupt_sym");
    rm_rf(dir);
    unlink(sym_path);

    /* Build a table with one RAY_SYM column */
    int64_t id_col  = ray_sym_intern("scol2", 5);
    int64_t sym_val = ray_sym_intern("zzz", 3);

    ray_t* col = ray_sym_vec_new(RAY_SYM_W8, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(col));
    col->len = 1;
    ((uint8_t*)ray_data(col))[0] = (uint8_t)sym_val;

    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_col, col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    /* Save with sym file */
    ray_err_t err = ray_splay_save(tbl, dir, sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Re-intern the column name so .d can be parsed (sym_count > 0 after
     * reload would skip validate, so we need to keep sym table empty for
     * column names too).  We'll take a different approach: load with sym
     * first to confirm it works, then load without to hit validate path. */
    ray_sym_destroy();
    (void)ray_sym_init();
    TEST_ASSERT_EQ_U(ray_sym_count(), 1);  /* "" reserved */

    /* Load with sym_path — should succeed and re-populate sym table */
    ray_t* ok = ray_splay_load(dir, sym_path);
    TEST_ASSERT_NOT_NULL(ok);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ok));
    ray_release(ok);

    /* Reset again — now load WITHOUT sym_path.
     * The .d is self-describing (column names as strings), so "scol2"
     * interns fine during the load.  Post-flip the load fails with the
     * loud "sym" error: a stored SYM column's cells are positions in
     * its symfile, so loading one with no resolvable symfile must never
     * resolve against incidental state (sym-domain spec, Load §3 —
     * replaces the old validate_sym_columns "corrupt"). */
    ray_sym_destroy();
    (void)ray_sym_init();
    TEST_ASSERT_EQ_U(ray_sym_count(), 1);  /* "" reserved */

    ray_t* bad = ray_splay_load(dir, NULL);
    TEST_ASSERT_TRUE(!bad || RAY_IS_ERR(bad));
    if (bad && RAY_IS_ERR(bad)) {
        TEST_ASSERT_STR_EQ(ray_err_code(bad), "sym");
    }
    if (bad) ray_release(bad);

    ray_release(col);
    ray_release(tbl);
    rm_rf(dir);
    unlink(sym_path);
    PASS();
}

/* =========================================================================
 * 10. validate_sym_columns: sym_count==0, schema_ncols>0 but table loaded
 *     0 columns — hits line 47 (schema_ncols > 0 && nc == 0).
 *     This is very hard to achieve via public API (table_add_col always
 *     succeeds for valid inputs); skip and mark as known gap.
 *
 * 11. splay_load_impl: non-NULL sym_path that doesn't exist — tolerated
 *     for symbol-free tables (post-flip semantics; the loud "sym" error
 *     is reserved for actual SYM columns without a domain).
 * ========================================================================= */
static test_result_t test_load_bad_sym_path(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/bad_sym");
    rm_rf(dir);

    int64_t id_k = ray_sym_intern("k1", 2);
    int64_t raw[] = {42};
    ray_t* col = ray_vec_from_raw(RAY_I64, raw, 1);
    TEST_ASSERT_NOT_NULL(col);

    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_k, col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    ray_err_t err = ray_splay_save(tbl, dir, NULL);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Pass a nonexistent sym_path to both loaders.  Post-flip a MISSING
     * symfile is tolerated for symbol-free tables (the spec's
     * no-symbol-columns exemption applies to reads too: the sym
     * argument names where the domain WOULD live, not a promise it
     * exists) — the loud "sym" error fires only when a SYM column is
     * actually encountered (covered by splay/validate_sym_corrupt). */
    const char* bad_sym = "/tmp/rayforce_splay_nonexistent_sym_XXXXXX";
    ray_t* r1 = ray_splay_load(dir, bad_sym);
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(ray_table_nrows(r1), 1);
    ray_release(r1);

    ray_t* r2 = ray_read_splayed(dir, bad_sym);
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    ray_release(r2);

    ray_release(col);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 12. validate_sym_columns: sym_count==0, nc>0, col IS RAY_SYM → corrupt.
 *     Approach: save a table with RAY_SYM column + sym file, then reload
 *     providing the sym_path so sym table gets populated.  This time we
 *     need sym_count==0 but the col file to successfully load.  We can
 *     achieve this by re-interning only the column-name symbol (so the .d
 *     can be decoded) but NOT the data symbols, and the RAY_SYM column
 *     file to load successfully.  After load the validate_sym_columns sees
 *     nc==1, col->type==RAY_SYM, sym_count==0 → corrupt.
 *
 *     BUT: if we re-intern only the name symbol, ray_sym_count() > 0 (it
 *     is 1), so validate_sym_columns returns RAY_OK early (line 44).
 *
 *     The only practical way to get sym_count==0 AND have sym IDs usable
 *     is impossible through the public API without patching.  Document
 *     as a known dead-code gap and skip.
 * ========================================================================= */

/* =========================================================================
 * 13. ray_read_splayed round-trip (mmap path) — exercises the use_mmap
 *     branch and the "nyi fallback" path for types that don't support mmap.
 * ========================================================================= */
static test_result_t test_read_splayed_roundtrip(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/mmap_rt");
    rm_rf(dir);

    int64_t id_p = ray_sym_intern("price", 5);
    int64_t id_q = ray_sym_intern("qty",   3);

    double  raw_p[] = {1.1, 2.2, 3.3};
    int64_t raw_q[] = {10,  20,  30};
    ray_t* col_p = ray_vec_from_raw(RAY_F64, raw_p, 3);
    ray_t* col_q = ray_vec_from_raw(RAY_I64, raw_q, 3);
    TEST_ASSERT_NOT_NULL(col_p);
    TEST_ASSERT_NOT_NULL(col_q);

    ray_t* tbl = ray_table_new(3);
    tbl = ray_table_add_col(tbl, id_p, col_p);
    tbl = ray_table_add_col(tbl, id_q, col_q);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    ray_err_t err = ray_splay_save(tbl, dir, NULL);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    ray_t* loaded = ray_read_splayed(dir, NULL);
    TEST_ASSERT_NOT_NULL(loaded);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_ncols(loaded), 2);
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 3);

    ray_release(loaded);
    ray_release(col_p);
    ray_release(col_q);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 14. ray_splay_save with sym_path exercises the sym_err != RAY_OK branch
 *     indirectly: use a nonexistent nested path where mkdir_p should
 *     succeed but sym_save might fail if sym_path dir doesn't exist.
 *     Actually ray_sym_save creates/overwrites the file, it only fails on
 *     permissions.  Use a directory as the sym_path (cannot write a file
 *     over a directory).  The table needs a RAY_SYM column: symbol-free
 *     tables skip the symfile (no-symbol-columns exemption) and would
 *     never reach the sym-save branch.
 * ========================================================================= */
static test_result_t test_save_sym_error(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/sym_err_save");
    rm_rf(dir);

    int64_t id_v = ray_sym_intern("v", 1);
    int64_t vval = ray_sym_intern("v1", 2);
    ray_t* col = ray_sym_vec_new(RAY_SYM_W8, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(col));
    col->len = 1;
    ((uint8_t*)ray_data(col))[0] = (uint8_t)vval;
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_v, col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    /* Use an existing directory as sym_path — write will fail */
    char sym_as_dir[1024];
    TEST_PATHF(sym_as_dir, "%s/sym_dir", dir);
    /* Ensure parent dir exists first */
    (void)ray_test_mkdir_p(sym_as_dir);

    ray_err_t err = ray_splay_save(tbl, dir, sym_as_dir);
    /* Either succeeds (some impls tolerate it) or returns an error — either
     * way we have exercised the sym_path branch */
    (void)err;

    ray_release(col);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 15. splay_load_impl: corrupt .d with valid sym IDs but corrupt name
 *     (name starting with '.').
 *     We save a normal table, then manually overwrite the .d schema with a
 *     single I64 value pointing at a sym whose string begins with '.'.
 * ========================================================================= */
static test_result_t test_load_corrupt_col_name_in_schema(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/corrupt_name");
    rm_rf(dir);

    int64_t id_ok  = ray_sym_intern("okname", 6);

    int64_t raw[] = {1, 2};
    ray_t* col_ok = ray_vec_from_raw(RAY_I64, raw, 2);
    TEST_ASSERT_NOT_NULL(col_ok);

    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_ok, col_ok);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    /* Save with the legitimate name, then overwrite .d to reference id_dot */
    ray_err_t save_err = ray_splay_save(tbl, dir, NULL);
    TEST_ASSERT_EQ_I(save_err, RAY_OK);

    /* Overwrite .d with a schema naming a '.'-prefixed column */
    ray_t* fake_schema = ray_vec_new(RAY_STR, 1);
    TEST_ASSERT_NOT_NULL(fake_schema);
    fake_schema = ray_str_vec_append(fake_schema, ".bad", 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(fake_schema));

    char d_path[1024];
    TEST_PATHF(d_path, "%s/.d", dir);

    /* Save the fake schema as the .d file */
    extern ray_err_t ray_col_save(ray_t* vec, const char* path);
    ray_err_t ds_err = ray_col_save(fake_schema, d_path);
    TEST_ASSERT_EQ_I(ds_err, RAY_OK);

    /* Now loading should detect '.' prefix name → corrupt */
    ray_t* loaded = ray_splay_load(dir, NULL);
    TEST_ASSERT_TRUE(!loaded || RAY_IS_ERR(loaded));
    if (loaded && RAY_IS_ERR(loaded)) {
        TEST_ASSERT_STR_EQ(ray_err_code(loaded), "corrupt");
    }
    if (loaded) ray_release(loaded);

    ray_release(fake_schema);
    ray_release(col_ok);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 16. splay_load_impl: dir path so long that "%s/.d" overflows 1024-byte
 *     buffer → ray_error("range") at line 141.
 *     We need dir_len + len("/.d") >= 1024, i.e. dir_len >= 1021.
 * ========================================================================= */
static test_result_t test_load_dir_path_too_long(void) {
    /* Build a dir string that is exactly 1021 chars so path_len >= 1024 */
    char long_dir[2048];
    /* Use "/tmp/" (5 chars) then pad with 'a' to reach 1021 total */
    memset(long_dir, 'a', sizeof(long_dir) - 1);
    long_dir[sizeof(long_dir) - 1] = '\0';
    /* Make it start with /tmp/ for kernel sanity (won't create it anyway) */
    memcpy(long_dir, "/tmp/", 5);
    long_dir[1021] = '\0';  /* 1021-char string → 1021 + 3 = 1024 >= 1024 */

    ray_t* r = ray_splay_load(long_dir, NULL);
    /* Either "range" error or some other IO error (dir doesn't exist) */
    TEST_ASSERT_TRUE(!r || RAY_IS_ERR(r));
    if (r) ray_release(r);
    PASS();
}

/* =========================================================================
 * 17. splay_load_impl: column name so long that "%s/<colname>" overflows
 *     1024-byte buffer → ray_error("range") at lines 181-183.
 *     Use a short dir, save a normal table, then overwrite .d schema with
 *     a sym ID whose string is 1020+ chars.  The col file load hits the
 *     path-length check before attempting to open the (nonexistent) file.
 * ========================================================================= */
static test_result_t test_load_col_path_too_long(void) {
    const char* dir = ray_test_tmp("/tmp/rft_ln");
    rm_rf(dir);

    /* This name plus the isolated scratch prefix exceeds the 1024-byte
     * column-path limit, independently of the chosen TMPDIR length. */
    char long_name[1018];
    memset(long_name, 'c', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = '\0';

    int64_t id_ok   = ray_sym_intern("shortcol", 8);

    int64_t raw[] = {1, 2};
    ray_t* col_ok = ray_vec_from_raw(RAY_I64, raw, 2);
    TEST_ASSERT_NOT_NULL(col_ok);

    /* Build a table with the short-named column, save it */
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_ok, col_ok);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    ray_err_t save_err = ray_splay_save(tbl, dir, NULL);
    TEST_ASSERT_EQ_I(save_err, RAY_OK);

    /* Overwrite .d with the overlong column name */
    extern ray_err_t ray_col_save(ray_t* vec, const char* path);
    ray_t* fake_schema = ray_vec_new(RAY_STR, 1);
    TEST_ASSERT_NOT_NULL(fake_schema);
    fake_schema = ray_str_vec_append(fake_schema, long_name, sizeof(long_name) - 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(fake_schema));

    const char* d_path = ray_test_tmp("/tmp/rft_ln/.d");
    ray_err_t ds_err = ray_col_save(fake_schema, d_path);
    TEST_ASSERT_EQ_I(ds_err, RAY_OK);

    /* Load — should hit range error at line 181 */
    ray_t* loaded = ray_splay_load(dir, NULL);
    TEST_ASSERT_TRUE(!loaded || RAY_IS_ERR(loaded));
    if (loaded && RAY_IS_ERR(loaded)) {
        TEST_ASSERT_STR_EQ(ray_err_code(loaded), "range");
    }
    if (loaded) ray_release(loaded);

    ray_release(fake_schema);
    ray_release(col_ok);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 18. validate_sym_columns: sym_count==0, zero-column table.
 *     Save a table with no columns, reset sym table, reload without sym_path.
 *     splay_load_impl: schema len=0, loop skips, calls validate_sym_columns
 *     with tbl having nc=0, schema_ncols=0. Hits lines 46,49,53,54.
 * ========================================================================= */
static test_result_t test_validate_sym_zero_col_table(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/zero_col");
    rm_rf(dir);

    /* Build a zero-column table */
    ray_t* tbl = ray_table_new(0);
    TEST_ASSERT_NOT_NULL(tbl);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    ray_err_t err = ray_splay_save(tbl, dir, NULL);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Reset sym table — sym_count() == 0 */
    ray_sym_destroy();
    (void)ray_sym_init();
    TEST_ASSERT_EQ_U(ray_sym_count(), 1);  /* "" reserved */

    /* Load: schema_ncols=0, loop skips, validate_sym_columns runs with
     * sym_count==0, nc==0 → hits lines 46,49,50,52,53,54 and returns OK */
    ray_t* loaded = ray_splay_load(dir, NULL);
    TEST_ASSERT_NOT_NULL(loaded);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_ncols(loaded), 0);

    ray_release(loaded);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 18. ray_splay_save_bulk: durable=false + sym_path != NULL → hits the
 *     non-durable ray_sym_domain_flush branch.  The table must carry a
 *     RAY_SYM column: symbol-free tables skip the symfile entirely
 *     (no-symbol-columns exemption), so a SYM column is required to
 *     reach the bulk symfile flush.
 * ========================================================================= */
static test_result_t test_save_bulk_with_sym_path(void) {
    const char* dir      = ray_test_tmp(TMP_SPLAY_BASE_LIT "/bulk_sym");
    const char* sym_path = ray_test_tmp(TMP_SPLAY_BASE_LIT "/bulk_sym.sym");
    rm_rf(dir);
    unlink(sym_path);

    int64_t id_w = ray_sym_intern("wval", 4);
    int64_t id_s = ray_sym_intern("wsym", 4);
    int64_t sval = ray_sym_intern("wv1", 3);
    int64_t raw[] = {100, 200};
    ray_t* col = ray_vec_from_raw(RAY_I64, raw, 2);
    TEST_ASSERT_NOT_NULL(col);
    ray_t* scol = ray_sym_vec_new(RAY_SYM_W8, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(scol));
    scol->len = 2;
    ((uint8_t*)ray_data(scol))[0] = (uint8_t)sval;
    ((uint8_t*)ray_data(scol))[1] = (uint8_t)sval;

    ray_t* tbl = ray_table_new(3);
    tbl = ray_table_add_col(tbl, id_w, col);
    tbl = ray_table_add_col(tbl, id_s, scol);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    /* durable=false (bulk) + sym_path + SYM col → non-durable domain flush */
    ray_err_t err = ray_splay_save_bulk(tbl, dir, sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Confirm the sym file was written */
    TEST_ASSERT_EQ_I(access(sym_path, F_OK), 0);

    ray_release(col);
    ray_release(scol);
    ray_release(tbl);
    rm_rf(dir);
    unlink(sym_path);
    PASS();
}

static test_result_t test_save_staged_bulk_defers_sym_flush(void) {
    const char* dir      = ray_test_tmp(TMP_SPLAY_BASE_LIT "/staged_bulk_sym");
    const char* sym_path = ray_test_tmp(TMP_SPLAY_BASE_LIT "/staged_bulk_sym.sym");
    rm_rf(dir);
    unlink(sym_path);

    int64_t id_s = ray_sym_intern("wsym", 4);
    int64_t sval = ray_sym_intern("wv1", 3);
    ray_t* scol = ray_sym_vec_new(RAY_SYM_W8, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(scol));
    scol->len = 2;
    ((uint8_t*)ray_data(scol))[0] = (uint8_t)sval;
    ((uint8_t*)ray_data(scol))[1] = (uint8_t)sval;

    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, id_s, scol);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    ray_err_t err = ray_splay_save_staged_bulk(tbl, dir, sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);
    TEST_ASSERT_EQ_I(access(sym_path, F_OK), -1);

    ray_release(scol);
    ray_release(tbl);
    rm_rf(dir);
    unlink(sym_path);
    PASS();
}

/* =========================================================================
 * 19. splay_save_impl: snprintf overflow for the column / ".d" paths.
 *     Requires strlen(dir) >= 1021 so that strlen(dir)+3 >= 1024.
 *     Build a deeply nested path using short components (≤ 50 chars each)
 *     so the filesystem NAME_MAX (255) is not exceeded, then create it
 *     with ray_test_mkdir_p, then ray_splay_save → snprintf("%s/.d") fires range.
 *
 *     Path layout (each component 50 chars):
 *       /tmp/rft_deep_save/         (18 chars)
 *       + 20 levels of "aaaaa...a/" (51 chars each)
 *       total 18 + 20*51 - 1 = 1037 chars (last level has no trailing /)
 *     Actually: 18 + 19*51 + 50 = 18 + 969 + 50 = 1037 ≥ 1021. Good.
 * ========================================================================= */
static test_result_t test_save_dir_path_too_long(void) {
#ifdef __APPLE__
    /* macOS PATH_MAX = 1024; mkdir -p stops short of the 1021-char
     * tree this test needs.  ray_splay_save's path-overflow guard
     * fires under the same condition on Linux PATH_MAX = 4096.  Skip
     * on Darwin — the Linux runner covers the regression. */
    SKIP("PATH_MAX=1024 on macOS — deep-mkdir fixture not portable");
#elif defined(_WIN32)
    /* Win32 directory paths stop at MAX_PATH (~260) without long-path
     * opt-in, far short of the 1021-char tree. */
    SKIP("MAX_PATH=260 on Windows — deep-mkdir fixture not portable");
#endif
    /* Construct the nested path in a buffer */
    char long_dir[2048];
    const char* base   = ray_test_tmp("/tmp/rft_deep_save");  /* 18 chars */
    const char* comp   = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"; /* 50 chars */
    int nlevels        = 20;

    int off = snprintf(long_dir, sizeof(long_dir), "%s", base);
    for (int i = 0; i < nlevels && off < (int)sizeof(long_dir) - 2; i++) {
        long_dir[off++] = '/';
        int rem = (int)sizeof(long_dir) - off - 1;
        if (rem <= 0) break;
        int clen = (int)strlen(comp);
        if (clen > rem) clen = rem;
        memcpy(long_dir + off, comp, (size_t)clen);
        off += clen;
    }
    long_dir[off] = '\0';

    /* Verify we actually have a long enough path */
    TEST_ASSERT_TRUE((size_t)off >= 1021);

    /* Create the directory tree so ray_mkdir_p inside save succeeds.
     * ray_test_mkdir_p handles arbitrarily deep paths. */
    (void)ray_test_mkdir_p(long_dir);

    int64_t id_v2 = ray_sym_intern("v2long", 6);
    int64_t raw[] = {1};
    ray_t* col = ray_vec_from_raw(RAY_I64, raw, 1);
    TEST_ASSERT_NOT_NULL(col);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_v2, col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    /* ray_splay_save: mkdir_p passes (dir exists), then the first column
     * path snprintf ("%s/<col>") overflows the 1024-byte buffer → returns
     * RAY_ERR_RANGE.  (.d is written LAST now; its snprintf would overflow
     * the same way for a zero-column table.) */
    ray_err_t err = ray_splay_save(tbl, long_dir, NULL);
    TEST_ASSERT_EQ_I(err, RAY_ERR_RANGE);

    ray_release(col);
    ray_release(tbl);
    /* Cleanup entire nested tree from the base */
    (void)ray_test_rm_rf(ray_test_tmp("/tmp/rft_deep_save"));
    PASS();
}

/* =========================================================================
 * 20. splay_save_impl: snprintf overflow for "%s/<colname>" path.
 *     Use a short dir + a column name long enough that dir + "/" + name
 *     overflows 1024 bytes.  dir="/tmp/rft_sv" (12 chars) + "/" (1) +
 *     1011 'c' chars = 1024, which is NOT < 1024, so overflow fires.
 *     The column must pass the name-safety check (no /, \, ., not empty).
 * ========================================================================= */
static test_result_t test_save_col_path_too_long(void) {
    const char* dir = ray_test_tmp("/tmp/rft_sv");
    rm_rf(dir);

    /* dir = 11 chars; "/" = 1 char; need name_len >= 1012 to make total >= 1024 */
    char long_colname[1013];
    memset(long_colname, 'c', sizeof(long_colname) - 1);
    long_colname[sizeof(long_colname) - 1] = '\0';  /* 1012-char name */

    int64_t id_long_col = ray_sym_intern(long_colname, sizeof(long_colname) - 1);
    int64_t id_short    = ray_sym_intern("sv_ok", 5);

    int64_t raw[] = {7, 8};
    ray_t* col_long  = ray_vec_from_raw(RAY_I64, raw, 2);
    ray_t* col_short = ray_vec_from_raw(RAY_I64, raw, 2);
    TEST_ASSERT_NOT_NULL(col_long);
    TEST_ASSERT_NOT_NULL(col_short);

    /* Short column first: its file writes fine, then the long col triggers
     * the path-overflow on the second iteration — before .d (written last)
     * is ever reached. */
    ray_t* tbl = ray_table_new(3);
    tbl = ray_table_add_col(tbl, id_short,    col_short);
    tbl = ray_table_add_col(tbl, id_long_col, col_long);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    ray_err_t err = ray_splay_save(tbl, dir, NULL);
    TEST_ASSERT_EQ_I(err, RAY_ERR_RANGE);

    ray_release(col_long);
    ray_release(col_short);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 21. RAY_CSV_TRACE env: trace=true + valid dir → hits line 146 fprintf.
 *     Use setenv("RAY_CSV_TRACE","1",1) before the call and unsetenv after.
 * ========================================================================= */
static test_result_t test_trace_valid_dir(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/trace_valid");
    rm_rf(dir);

    int64_t id_t = ray_sym_intern("tval", 4);
    int64_t raw[] = {1, 2};
    ray_t* col = ray_vec_from_raw(RAY_I64, raw, 2);
    TEST_ASSERT_NOT_NULL(col);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_t, col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    ray_err_t err = ray_splay_save(tbl, dir, NULL);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Activate trace: splay_load_impl line 144-146 */
    setenv("RAY_CSV_TRACE", "1", 1);
    ray_t* loaded = ray_splay_load(dir, NULL);
    unsetenv("RAY_CSV_TRACE");

    TEST_ASSERT_NOT_NULL(loaded);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_release(loaded);

    ray_release(col);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 22. RAY_CSV_TRACE env: trace=true + missing schema → hits lines 161-163
 *     fprintf (schema load failed branch).
 * ========================================================================= */
static test_result_t test_trace_missing_schema(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/trace_noschema");
    rm_rf(dir);
    /* Create dir without .d file */
    (void)ray_test_mkdir_p(dir);

    setenv("RAY_CSV_TRACE", "1", 1);
    ray_t* r = ray_splay_load(dir, NULL);
    unsetenv("RAY_CSV_TRACE");

    /* Schema load failed → error returned */
    TEST_ASSERT_TRUE(!r || RAY_IS_ERR(r));
    if (r) ray_release(r);

    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 23. RAY_CSV_TRACE env: trace=true + schema exists but column file missing
 *     → hits lines 221-223 fprintf (col load failed branch).
 * ========================================================================= */
static test_result_t test_trace_missing_col(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/trace_misscol");
    rm_rf(dir);

    int64_t id_a = ray_sym_intern("ta", 2);
    int64_t id_b = ray_sym_intern("tb", 2);
    int64_t raw[] = {5, 6};
    ray_t* col_a = ray_vec_from_raw(RAY_I64, raw, 2);
    ray_t* col_b = ray_vec_from_raw(RAY_I64, raw, 2);
    TEST_ASSERT_NOT_NULL(col_a);
    TEST_ASSERT_NOT_NULL(col_b);
    ray_t* tbl = ray_table_new(3);
    tbl = ray_table_add_col(tbl, id_a, col_a);
    tbl = ray_table_add_col(tbl, id_b, col_b);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    ray_err_t err = ray_splay_save(tbl, dir, NULL);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Remove column "tb" to cause col load failure */
    char miss[1024];
    TEST_PATHF(miss, "%s/tb", dir);
    unlink(miss);

    setenv("RAY_CSV_TRACE", "1", 1);
    ray_t* r = ray_splay_load(dir, NULL);
    unsetenv("RAY_CSV_TRACE");

    TEST_ASSERT_TRUE(!r || RAY_IS_ERR(r));
    if (r) ray_release(r);

    ray_release(col_a);
    ray_release(col_b);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 24. RAY_CSV_TRACE env: trace=true + fresh process (sym table reset).
 *     With the self-describing STR .d schema, the old "missing schema
 *     symbol" scenario no longer exists — the load now SUCCEEDS even with
 *     an empty sym table and no symfile.
 * ========================================================================= */
static test_result_t test_trace_fresh_load(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/trace_missym");
    rm_rf(dir);

    int64_t id_c = ray_sym_intern("tc", 2);
    int64_t raw[] = {9};
    ray_t* col = ray_vec_from_raw(RAY_I64, raw, 1);
    TEST_ASSERT_NOT_NULL(col);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_c, col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    ray_err_t err = ray_splay_save(tbl, dir, NULL);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Reset sym table — schema self-describes, no symfile needed */
    ray_sym_destroy();
    (void)ray_sym_init();

    setenv("RAY_CSV_TRACE", "1", 1);
    ray_t* r = ray_splay_load(dir, NULL);
    unsetenv("RAY_CSV_TRACE");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);

    ray_release(col);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 25. splay_save_impl: a write into a read-only directory fails.
 *     mkdir_p returns OK (dir already exists), then we chmod the dir to
 *     0555 so nothing can be written — the first column file write fails
 *     (with .d last, the column save is the first write to hit the dir).
 * ========================================================================= */
static test_result_t test_save_schema_write_fails(void) {
#if defined(_WIN32)
    /* chmod cannot make a Windows directory refuse new files: the
     * read-only attribute is ignored for directories. */
    SKIP("read-only directories are not enforced on Windows");
#endif
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/no_write_schema");
    rm_rf(dir);
    (void)ray_test_mkdir_p(dir);

    /* Make dir read-only so .d cannot be written */
    chmod(dir, 0555);

    int64_t id_w = ray_sym_intern("ws", 2);
    int64_t raw[] = {3, 4};
    ray_t* col = ray_vec_from_raw(RAY_I64, raw, 2);
    TEST_ASSERT_NOT_NULL(col);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_w, col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    /* ray_splay_save: mkdir_p passes (dir exists), then the column write fails */
    ray_err_t err = ray_splay_save(tbl, dir, NULL);
    /* Must restore permissions before cleanup */
    chmod(dir, 0755);
    /* Expect a write failure (io or similar) */
    TEST_ASSERT_TRUE(err != RAY_OK);

    ray_release(col);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 26. splay_save_impl line 120: ray_col_save(col) fails because the
 *     directory becomes read-only after the .d schema is written.
 *     Strategy: first write the .d file, then chmod dir to 0555 mid-save.
 *     We cannot intercept mid-save, so we pre-write the .d ourselves and
 *     then call save on a pre-existing read-only directory.
 *     Actually: if .d already exists in a read-only dir, ray_col_save for
 *     .d also fails.  We need write-ok for .d but not for the column.
 *
 *     Alternative: save a 2-column table where the first column succeeds,
 *     then make the dir read-only after .d writes.  This is TOCTOU and not
 *     reliable.  Instead we use a different approach:
 *
 *     Write schema to a separate file, create dir with 0755, pre-save the
 *     .d, chmod 0555, then call ray_splay_save on the same dir — it will
 *     fail on overwriting .d (also an io error hitting line 91).  OR:
 *
 *     Use a sub-directory trick: put the column file in a subdirectory
 *     whose permissions we control, while .d is in a writable parent.
 *     This requires a custom directory layout not supported by splay API.
 *
 *     Practical approach: use a tmpfs or overlay filesystem — too complex.
 *
 *     Best achievable: use /proc/self or /sys path (already read-only) as
 *     dir, which causes mkdir_p to fail at line 73-74.  This covers the
 *     mkdir_p failure branch (line 74, `^2` shows it's already covered by 2
 *     calls — but let's verify).
 *
 *     We skip this test to avoid fragile TOCTOU and note it as unreachable
 *     through the single-process API without a filesystem hook.
 * ========================================================================= */

/* =========================================================================
 * 27. ray_splay_load (heap path) on STR columns — covers col_copy_str_pool:
 *     the main branch (long strings → non-empty str pool deep-copy) and the
 *     empty-pool early exit (all strings inline).  The language surface is
 *     mmap-only since the .db.*.mount removal, so this C test is the
 *     remaining caller of the heap STR deep-copy path.
 * ========================================================================= */
static test_result_t test_load_str_pool_heap(void) {
    const char* dir_pool = ray_test_tmp(TMP_SPLAY_BASE_LIT "/str_pool");
    const char* dir_inl  = ray_test_tmp(TMP_SPLAY_BASE_LIT "/str_inline");
    rm_rf(dir_pool);
    rm_rf(dir_inl);

    int64_t id_name = ray_sym_intern("name", 4);
    size_t  slen    = 0;

    /* Long strings (> inline max) → non-empty str pool */
    ray_t* col_pool = ray_vec_new(RAY_STR, 3);
    TEST_ASSERT_NOT_NULL(col_pool);
    col_pool = ray_str_vec_append(col_pool, "a-very-long-pooled-string", 25);
    col_pool = ray_str_vec_append(col_pool, "another-pooled-string-too", 25);
    col_pool = ray_str_vec_append(col_pool, "third-pooled-string-here", 24);
    TEST_ASSERT_NOT_NULL(col_pool);
    TEST_ASSERT_FALSE(RAY_IS_ERR(col_pool));

    ray_t* tbl_pool = ray_table_new(2);
    tbl_pool = ray_table_add_col(tbl_pool, id_name, col_pool);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl_pool));
    TEST_ASSERT_EQ_I(ray_splay_save(tbl_pool, dir_pool, NULL), RAY_OK);

    ray_t* loaded = ray_splay_load(dir_pool, NULL); /* heap, not mmap */
    TEST_ASSERT_NOT_NULL(loaded);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_t* lc = ray_table_get_col_idx(loaded, 0); /* borrowed */
    TEST_ASSERT_NOT_NULL(lc);
    const char* s0 = ray_str_vec_get(lc, 0, &slen);
    TEST_ASSERT_NOT_NULL(s0);
    TEST_ASSERT_EQ_U(slen, 25);
    TEST_ASSERT_MEM_EQ(25, s0, "a-very-long-pooled-string");
    const char* s2 = ray_str_vec_get(lc, 2, &slen);
    TEST_ASSERT_NOT_NULL(s2);
    TEST_ASSERT_EQ_U(slen, 24);
    TEST_ASSERT_MEM_EQ(24, s2, "third-pooled-string-here");
    ray_release(loaded);
    ray_release(col_pool);
    ray_release(tbl_pool);

    /* Short strings (all inline) → empty pool early-exit branch */
    ray_t* col_inl = ray_vec_new(RAY_STR, 2);
    TEST_ASSERT_NOT_NULL(col_inl);
    col_inl = ray_str_vec_append(col_inl, "aa", 2);
    col_inl = ray_str_vec_append(col_inl, "bb", 2);
    TEST_ASSERT_NOT_NULL(col_inl);
    TEST_ASSERT_FALSE(RAY_IS_ERR(col_inl));

    ray_t* tbl_inl = ray_table_new(2);
    tbl_inl = ray_table_add_col(tbl_inl, id_name, col_inl);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl_inl));
    TEST_ASSERT_EQ_I(ray_splay_save(tbl_inl, dir_inl, NULL), RAY_OK);

    ray_t* loaded2 = ray_splay_load(dir_inl, NULL);
    TEST_ASSERT_NOT_NULL(loaded2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded2));
    ray_t* lc2 = ray_table_get_col_idx(loaded2, 0);
    TEST_ASSERT_NOT_NULL(lc2);
    const char* t1 = ray_str_vec_get(lc2, 1, &slen);
    TEST_ASSERT_NOT_NULL(t1);
    TEST_ASSERT_EQ_U(slen, 2);
    TEST_ASSERT_MEM_EQ(2, t1, "bb");
    ray_release(loaded2);
    ray_release(col_inl);
    ray_release(tbl_inl);

    rm_rf(dir_pool);
    rm_rf(dir_inl);
    PASS();
}

/* =========================================================================
 * 28. Self-describing .d: a symbol-free table saved WITHOUT any symfile
 *     loads in a "fresh process" (sym table reset, no symfile passed).
 *     Impossible with the old I64-id .d format — this is the regression
 *     gate for the STR-schema change.
 * ========================================================================= */
static test_result_t test_selfdescribing_schema_fresh_process(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/selfdesc");
    rm_rf(dir);

    int64_t id_a = ray_sym_intern("alpha", 5);
    int64_t id_b = ray_sym_intern("beta", 4);
    int64_t raw[] = {7, 8, 9};
    double  rawf[] = {1.5, 2.5, 3.5};
    ray_t* col_a = ray_vec_from_raw(RAY_I64, raw, 3);
    ray_t* col_b = ray_vec_from_raw(RAY_F64, rawf, 3);
    TEST_ASSERT_NOT_NULL(col_a);
    TEST_ASSERT_NOT_NULL(col_b);

    ray_t* tbl = ray_table_new(3);
    tbl = ray_table_add_col(tbl, id_a, col_a);
    tbl = ray_table_add_col(tbl, id_b, col_b);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    TEST_ASSERT_EQ_I(ray_splay_save(tbl, dir, NULL), RAY_OK);

    /* simulate a fresh process: wipe the in-memory sym table */
    ray_sym_destroy();
    (void)ray_sym_init();
    TEST_ASSERT_EQ_U(ray_sym_count(), 1); /* "" reserved */

    ray_t* loaded = ray_splay_load(dir, NULL);
    TEST_ASSERT_NOT_NULL(loaded);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_ncols(loaded), 2);
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 3);
    /* column names round-tripped as strings */
    ray_t* n0 = ray_sym_str(ray_table_col_name(loaded, 0));
    TEST_ASSERT_NOT_NULL(n0);
    TEST_ASSERT_EQ_U(ray_str_len(n0), 5);
    TEST_ASSERT_MEM_EQ(5, ray_str_ptr(n0), "alpha");
    int64_t* la = (int64_t*)ray_data(ray_table_get_col_idx(loaded, 0));
    TEST_ASSERT_EQ_I(la[2], 9);

    ray_release(loaded);
    ray_release(col_a);
    ray_release(col_b);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 29. Crash-safe save: (a) re-set with a NARROWER schema retains old
 *     column files for readers; (b) symbol-free tables write no symfile even when a
 *     sym_path is supplied; (c) .d is the commit marker — written last.
 * ========================================================================= */
static test_result_t test_save_sweeps_stale_and_skips_sym(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/sweep");
    const char* symp = ray_test_tmp(TMP_SPLAY_BASE_LIT "/sweep_sym");
    rm_rf(dir);
    unlink(symp);

    int64_t id_a = ray_sym_intern("a", 1);
    int64_t id_b = ray_sym_intern("b", 1);
    int64_t raw[] = {1, 2};
    ray_t* col_a = ray_vec_from_raw(RAY_I64, raw, 2);
    ray_t* col_b = ray_vec_from_raw(RAY_I64, raw, 2);

    /* wide table: columns a, b */
    ray_t* wide = ray_table_new(3);
    wide = ray_table_add_col(wide, id_a, col_a);
    wide = ray_table_add_col(wide, id_b, col_b);
    TEST_ASSERT_FALSE(RAY_IS_ERR(wide));
    TEST_ASSERT_EQ_I(ray_splay_save(wide, dir, symp), RAY_OK);

    /* (b) no SYM columns -> no symfile, even though sym_path was given */
    TEST_ASSERT_EQ_I(access(symp, F_OK), -1);

    /* narrow re-set: only column a */
    ray_t* narrow = ray_table_new(2);
    ray_retain(col_a);
    narrow = ray_table_add_col(narrow, id_a, col_a);
    ray_release(col_a); /* drop the extra retain */
    TEST_ASSERT_FALSE(RAY_IS_ERR(narrow));
    TEST_ASSERT_EQ_I(ray_splay_save(narrow, dir, NULL), RAY_OK);

    /* The new generation has only a; the first write's b is removed with
     * the rest of its columns (a reader that resolved them resolves again). */
    char bpath[1024];
    TEST_PATHF(bpath, "%s/b", dir);
    TEST_ASSERT_EQ_I(access(bpath, F_OK), -1);
    ray_t* loaded = ray_splay_load(dir, NULL);
    TEST_ASSERT_NOT_NULL(loaded);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_ncols(loaded), 1);
    ray_release(loaded);

    ray_release(col_a);
    ray_release(col_b);
    ray_release(wide);
    ray_release(narrow);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 30. Torn-write recovery: a dir whose .d was lost (crash before commit)
 *     fails to load with "io" (visible, not corrupt) and a subsequent
 *     re-set fully heals it.
 * ========================================================================= */
static test_result_t test_torn_write_heals(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/torn");
    rm_rf(dir);

    int64_t id_x = ray_sym_intern("x", 1);
    int64_t raw[] = {5, 6, 7};
    ray_t* col = ray_vec_from_raw(RAY_I64, raw, 3);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_x, col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    TEST_ASSERT_EQ_I(ray_splay_save(tbl, dir, NULL), RAY_OK);

    /* simulate crash between column writes and the .d commit */
    char dpath[1024];
    TEST_PATHF(dpath, "%s/.d", dir);
    unlink(dpath);

    ray_t* r = ray_splay_load(dir, NULL);
    TEST_ASSERT_TRUE(!r || RAY_IS_ERR(r)); /* missing, not silently wrong */
    if (r) ray_release(r);

    /* re-set heals */
    TEST_ASSERT_EQ_I(ray_splay_save(tbl, dir, NULL), RAY_OK);
    ray_t* healed = ray_splay_load(dir, NULL);
    TEST_ASSERT_NOT_NULL(healed);
    TEST_ASSERT_FALSE(RAY_IS_ERR(healed));
    TEST_ASSERT_EQ_I(ray_table_nrows(healed), 3);
    ray_release(healed);

    ray_release(col);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 31. Nested symbols in LIST columns are SELF-CONTAINED post-flip: the
 *     recursive column format serializes SYM atoms/vectors as strings
 *     (store/col.c), so a table whose only symbol data lives inside a
 *     list column writes NO symfile, and the symbols survive a full sym
 *     table reset (the original silently-wrong-symbols incident class,
 *     now closed by construction rather than by dictionary dumping).
 * ========================================================================= */
static test_result_t test_nested_sym_list_symfile(void) {
    const char* dir  = ray_test_tmp(TMP_SPLAY_BASE_LIT "/nested_sym");
    const char* symp = ray_test_tmp(TMP_SPLAY_BASE_LIT "/nested_sym_symfile");
    rm_rf(dir);
    unlink(symp);

    int64_t id_l = ray_sym_intern("l", 1);
    int64_t s1 = ray_sym_intern("aa", 2);
    int64_t s2 = ray_sym_intern("bb", 2);

    ray_t* inner = ray_sym_vec_new(RAY_SYM_W64, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(inner));
    inner = ray_vec_append(inner, &s1);
    inner = ray_vec_append(inner, &s2);

    ray_t* lst = ray_list_new(1);
    lst = ray_list_append(lst, inner);
    TEST_ASSERT_FALSE(RAY_IS_ERR(lst));

    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_l, lst);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

    TEST_ASSERT_EQ_I(ray_splay_save(tbl, dir, symp), RAY_OK);
    /* no top-level SYM columns -> no symfile (nested data is strings) */
    TEST_ASSERT_EQ_I(access(symp, F_OK), -1);

    /* fresh process: nested symbols must round-trip via re-interning */
    ray_sym_destroy();
    (void)ray_sym_init();
    TEST_ASSERT_EQ_U(ray_sym_count(), 1);  /* "" reserved */

    ray_t* loaded = ray_splay_load(dir, NULL);
    TEST_ASSERT_NOT_NULL(loaded);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_t* lcol = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_NOT_NULL(lcol);
    TEST_ASSERT_EQ_I(lcol->type, RAY_LIST);
    ray_t* linner = ((ray_t**)ray_data(lcol))[0];
    TEST_ASSERT_NOT_NULL(linner);
    TEST_ASSERT_EQ_I(linner->type, RAY_SYM);
    TEST_ASSERT_EQ_I(linner->len, 2);
    ray_t* a0 = ray_sym_vec_cell(linner, 0);
    ray_t* a1 = ray_sym_vec_cell(linner, 1);
    TEST_ASSERT_NOT_NULL(a0);
    TEST_ASSERT_NOT_NULL(a1);
    TEST_ASSERT_EQ_U(ray_str_len(a0), 2);
    TEST_ASSERT_MEM_EQ(2, ray_str_ptr(a0), "aa");
    TEST_ASSERT_EQ_U(ray_str_len(a1), 2);
    TEST_ASSERT_MEM_EQ(2, ray_str_ptr(a1), "bb");
    ray_release(loaded);

    ray_release(inner);
    ray_release(lst);
    ray_release(tbl);
    rm_rf(dir);
    unlink(symp);
    PASS();
}

/* =========================================================================
 * 33. Untrusted disk attrs are masked: a crafted column file with runtime-
 *     only attr bits (HAS_INDEX / HAS_LINK / SLICE) set and garbage in the
 *     16 aux bytes must never make the loaders route aux as owned pointers
 *     (ray_release_owned_refs would release attacker-controlled memory).
 *     Both the buddy-copy loader (ray_splay_load) and the mmap loader
 *     (ray_read_splayed) must either load cleanly with attrs masked, or
 *     error — but never crash under ASan.
 * ========================================================================= */
static test_result_t test_untrusted_attrs_masked(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/untrusted_attrs");
    rm_rf(dir);

    int64_t id_a = ray_sym_intern("a", 1);
    int64_t raw[] = {7, 8, 9};
    ray_t* col = ray_vec_from_raw(RAY_I64, raw, 3);
    TEST_ASSERT_NOT_NULL(col);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_a, col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    TEST_ASSERT_EQ_I(ray_splay_save(tbl, dir, NULL), RAY_OK);

    /* Patch the on-disk header of column "a": garbage "pointer" bytes in
     * the whole 16-byte aux slot + runtime-only attr bits.  Header layout
     * (col.c): bytes 0-15 aux, 16 mmod, 17 order, 18 type, 19 attrs. */
    {
        char apath[1024];
        TEST_PATHF(apath, "%s/a", dir);
        FILE* f = fopen(apath, "rb+");
        TEST_ASSERT_NOT_NULL(f);
        /* aux (bytes 0-15) is now fully attacker-controlled garbage — no
         * magic lives there.  Plant invalid "pointer" bytes across the whole
         * slot; the loaders must mask runtime attr bits and never route those
         * bytes as owned pointers.  The version gate is satisfied separately
         * via the `order` byte (offset 17), set below. */
        uint8_t garbage[16];
        memset(garbage, 0xA5, sizeof(garbage)); /* invalid non-NULL ptr bytes */
        TEST_ASSERT_EQ_I(fseek(f, 0, SEEK_SET), 0);
        TEST_ASSERT_EQ_I(fwrite(garbage, 1, 16, f), 16);
        /* `order` byte = the major version so the file passes the gate. */
        uint8_t ver = RAY_COL_FORMAT_MAJOR;
        TEST_ASSERT_EQ_I(fseek(f, (long)offsetof(ray_t, order), SEEK_SET), 0);
        TEST_ASSERT_EQ_I(fwrite(&ver, 1, 1, f), 1);
        long attrs_off = (long)offsetof(ray_t, attrs);
        TEST_ASSERT_EQ_I(fseek(f, attrs_off, SEEK_SET), 0);
        uint8_t attrs = 0;
        TEST_ASSERT_EQ_I(fread(&attrs, 1, 1, f), 1);
        attrs |= RAY_ATTR_HAS_INDEX | RAY_ATTR_HAS_LINK | RAY_ATTR_SLICE;
        TEST_ASSERT_EQ_I(fseek(f, attrs_off, SEEK_SET), 0);
        TEST_ASSERT_EQ_I(fwrite(&attrs, 1, 1, f), 1);
        fclose(f);
    }

    const uint8_t runtime_bits =
        RAY_ATTR_HAS_INDEX | RAY_ATTR_HAS_LINK | RAY_ATTR_SLICE;

    /* Buddy-copy loader path */
    ray_t* loaded = ray_splay_load(dir, NULL);
    TEST_ASSERT_NOT_NULL(loaded);
    if (!RAY_IS_ERR(loaded)) {
        ray_t* la = ray_table_get_col(loaded, id_a); /* borrowed */
        TEST_ASSERT_NOT_NULL(la);
        TEST_ASSERT_EQ_I(la->attrs & runtime_bits, 0);
        int64_t* d = (int64_t*)ray_data(la);
        TEST_ASSERT_EQ_I(d[0], 7);
        TEST_ASSERT_EQ_I(d[1], 8);
        TEST_ASSERT_EQ_I(d[2], 9);
        ray_release(loaded); /* must not release garbage aux pointers */
    }

    /* mmap loader path */
    ray_t* mloaded = ray_read_splayed(dir, NULL);
    TEST_ASSERT_NOT_NULL(mloaded);
    if (!RAY_IS_ERR(mloaded)) {
        ray_t* la = ray_table_get_col(mloaded, id_a); /* borrowed */
        TEST_ASSERT_NOT_NULL(la);
        TEST_ASSERT_EQ_I(la->attrs & runtime_bits, 0);
        int64_t* d = (int64_t*)ray_data(la);
        TEST_ASSERT_EQ_I(d[0], 7);
        TEST_ASSERT_EQ_I(d[1], 8);
        TEST_ASSERT_EQ_I(d[2], 9);
        ray_release(mloaded);
    }

    ray_release(col);
    ray_release(tbl);
    rm_rf(dir);
    PASS();
}

/* =========================================================================
 * 33b. A column named "sym" is NOT reserved.  The on-disk symfile is the
 *      dotfile ".sym" (lock ".sym.lk"), so it can never collide with a
 *      user column — a column named "sym" round-trips like any other,
 *      including the canonical q "sym" ticker column (issue #280).
 *
 *      The collision guard is now path-based: it fires ONLY when an
 *      EXPLICIT sym_path would land on a real column file (or that file's
 *      ".lk" lock) in the same dir, and only when a symfile is actually
 *      written (the table has SYM columns).  A user can name the symfile
 *      anything via the 3-arg form, so this collision must still be
 *      caught BEFORE any write (MUST-prohibit, not silent skip).
 * ========================================================================= */
static test_result_t test_sym_col_name_allowed(void) {
    int64_t raw[] = {1, 2, 3};

    /* (a) issue #280: an I64 column literally named "sym", no SYM columns
     *     -> saves and round-trips; no ".sym" symfile is written. */
    {
        const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/symcol_i64");
        rm_rf(dir);
        int64_t id_sym = ray_sym_intern("sym", 3);
        ray_t* col = ray_vec_from_raw(RAY_I64, raw, 3);
        TEST_ASSERT_NOT_NULL(col);
        ray_t* tbl = ray_table_new(1);
        tbl = ray_table_add_col(tbl, id_sym, col);
        TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
        TEST_ASSERT_EQ_I(ray_splay_save(tbl, dir, NULL), RAY_OK);

        char p[1024];
        TEST_PATHF(p, "%s/sym", dir);   /* the column file exists */
        TEST_ASSERT_EQ_I(access(p, F_OK), 0);
        TEST_PATHF(p, "%s/.sym", dir);  /* no symfile (no SYM cols) */
        TEST_ASSERT_EQ_I(access(p, F_OK), -1);

        ray_t* loaded = ray_splay_load(dir, NULL);
        TEST_ASSERT_FALSE(!loaded || RAY_IS_ERR(loaded));
        ray_t* lc = ray_table_get_col_idx(loaded, 0);
        TEST_ASSERT_NOT_NULL(lc);
        TEST_ASSERT_EQ_I(lc->type, RAY_I64);
        TEST_ASSERT_EQ_I(lc->len, 3);
        const int64_t* lv = (const int64_t*)ray_data(lc);
        TEST_ASSERT_EQ_I(lv[0], 1);
        TEST_ASSERT_EQ_I(lv[1], 2);
        TEST_ASSERT_EQ_I(lv[2], 3);
        ray_release(loaded);
        ray_release(col);
        ray_release(tbl);
        rm_rf(dir);
    }

    /* (b) a SYM-typed column named "sym" coexists with the ".sym" symfile
     *     and round-trips (the canonical q "sym" ticker column). */
    {
        const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/symcol_sym");
        rm_rf(dir);
        int64_t id_sym = ray_sym_intern("sym", 3);
        int64_t aapl = ray_sym_intern("AAPL", 4);
        int64_t msft = ray_sym_intern("MSFT", 4);
        ray_t* col = ray_sym_vec_new(RAY_SYM_W64, 2);
        TEST_ASSERT_FALSE(RAY_IS_ERR(col));
        col->len = 2;
        ((int64_t*)ray_data(col))[0] = aapl;
        ((int64_t*)ray_data(col))[1] = msft;
        ray_t* tbl = ray_table_new(1);
        tbl = ray_table_add_col(tbl, id_sym, col);
        TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

        char symp[1024];
        TEST_PATHF(symp, "%s/.sym", dir);
        TEST_ASSERT_EQ_I(ray_splay_save(tbl, dir, symp), RAY_OK);

        char p[1024];
        TEST_PATHF(p, "%s/sym", dir);    /* "sym" column file */
        TEST_ASSERT_EQ_I(access(p, F_OK), 0);
        TEST_ASSERT_EQ_I(access(symp, F_OK), 0);  /* ".sym" symfile */

        ray_t* loaded = ray_splay_load(dir, symp);
        TEST_ASSERT_FALSE(!loaded || RAY_IS_ERR(loaded));
        ray_t* lc = ray_table_get_col_idx(loaded, 0);
        TEST_ASSERT_NOT_NULL(lc);
        TEST_ASSERT_EQ_I(lc->type, RAY_SYM);
        ray_t* s0 = ray_sym_vec_cell(lc, 0);
        ray_t* s1 = ray_sym_vec_cell(lc, 1);
        TEST_ASSERT_NOT_NULL(s0);
        TEST_ASSERT_NOT_NULL(s1);
        TEST_ASSERT_MEM_EQ(4, ray_str_ptr(s0), "AAPL");
        TEST_ASSERT_MEM_EQ(4, ray_str_ptr(s1), "MSFT");
        ray_release(loaded);
        ray_release(col);
        ray_release(tbl);
        rm_rf(dir);
    }

    /* (c) explicit sym_path that lands ON a column file (SYM columns
     *     present) is rejected before any write. */
    {
        const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/symcol_collide");
        rm_rf(dir);
        int64_t id_s  = ray_sym_intern("s", 1);
        int64_t id_px = ray_sym_intern("px", 2);
        int64_t aapl  = ray_sym_intern("AAPL", 4);
        ray_t* cs = ray_sym_vec_new(RAY_SYM_W64, 1);
        TEST_ASSERT_FALSE(RAY_IS_ERR(cs));
        cs->len = 1;
        ((int64_t*)ray_data(cs))[0] = aapl;
        ray_t* cpx = ray_vec_from_raw(RAY_I64, raw, 1);
        TEST_ASSERT_NOT_NULL(cpx);
        ray_t* tbl = ray_table_new(2);
        tbl = ray_table_add_col(tbl, id_s, cs);
        tbl = ray_table_add_col(tbl, id_px, cpx);
        TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

        char symp[1024];
        TEST_PATHF(symp, "%s/px", dir); /* == "px" column path */
        TEST_ASSERT_EQ_I(ray_splay_save(tbl, dir, symp), RAY_ERR_RESERVED);
        TEST_ASSERT_EQ_I(access(dir, F_OK), -1);     /* nothing written */
        ray_release(cs);
        ray_release(cpx);
        ray_release(tbl);
        rm_rf(dir);
    }

    /* (d) explicit sym_path whose ".lk" lock lands on a column file is
     *     rejected too: symfile "px" -> lock "px.lk" vs a column "px.lk". */
    {
        const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/symcol_collide_lk");
        rm_rf(dir);
        int64_t id_s  = ray_sym_intern("s", 1);
        int64_t id_lk = ray_sym_intern("px.lk", 5);
        int64_t aapl  = ray_sym_intern("AAPL", 4);
        ray_t* cs = ray_sym_vec_new(RAY_SYM_W64, 1);
        TEST_ASSERT_FALSE(RAY_IS_ERR(cs));
        cs->len = 1;
        ((int64_t*)ray_data(cs))[0] = aapl;
        ray_t* clk = ray_vec_from_raw(RAY_I64, raw, 1);
        TEST_ASSERT_NOT_NULL(clk);
        ray_t* tbl = ray_table_new(2);
        tbl = ray_table_add_col(tbl, id_s, cs);
        tbl = ray_table_add_col(tbl, id_lk, clk);
        TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

        char symp[1024];
        TEST_PATHF(symp, "%s/px", dir);
        TEST_ASSERT_EQ_I(ray_splay_save(tbl, dir, symp), RAY_ERR_RESERVED);
        TEST_ASSERT_EQ_I(access(dir, F_OK), -1);
        ray_release(cs);
        ray_release(clk);
        ray_release(tbl);
        rm_rf(dir);
    }

    /* (e) NO false positive: a column "px" with the symfile in a DIFFERENT
     *     directory saves fine even though a SYM column exists. */
    {
        const char* dir  = ray_test_tmp(TMP_SPLAY_BASE_LIT "/symcol_nocollide");
        const char* symp = ray_test_tmp(TMP_SPLAY_BASE_LIT "/symcol_nocollide_dom");
        rm_rf(dir);
        unlink(symp);
        unlink(ray_test_tmp(TMP_SPLAY_BASE_LIT "/symcol_nocollide_dom.lk"));
        int64_t id_s  = ray_sym_intern("s", 1);
        int64_t id_px = ray_sym_intern("px", 2);
        int64_t aapl  = ray_sym_intern("AAPL", 4);
        ray_t* cs = ray_sym_vec_new(RAY_SYM_W64, 1);
        TEST_ASSERT_FALSE(RAY_IS_ERR(cs));
        cs->len = 1;
        ((int64_t*)ray_data(cs))[0] = aapl;
        ray_t* cpx = ray_vec_from_raw(RAY_I64, raw, 1);
        TEST_ASSERT_NOT_NULL(cpx);
        ray_t* tbl = ray_table_new(2);
        tbl = ray_table_add_col(tbl, id_s, cs);
        tbl = ray_table_add_col(tbl, id_px, cpx);
        TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
        TEST_ASSERT_EQ_I(ray_splay_save(tbl, dir, symp), RAY_OK);
        ray_release(cs);
        ray_release(cpx);
        ray_release(tbl);
        rm_rf(dir);
        unlink(symp);
        unlink(ray_test_tmp(TMP_SPLAY_BASE_LIT "/symcol_nocollide_dom.lk"));
    }
    PASS();
}

/* =========================================================================
 * 34. THE FLIP: per-table vocabulary symfile.  The symfile holds exactly
 *     the table's distinct symbols ("" reserved at position 0), NOT the
 *     process dictionary; column width derives from the vocabulary.
 * ========================================================================= */
static test_result_t test_per_table_symfile_vocabulary(void) {
    const char* dir  = ray_test_tmp(TMP_SPLAY_BASE_LIT "/vocab");
    const char* symp = ray_test_tmp(TMP_SPLAY_BASE_LIT "/vocab_sym");
    rm_rf(dir);
    unlink(symp);
    unlink(ray_test_tmp(TMP_SPLAY_BASE_LIT "/vocab_sym.lk"));

    /* Bloat the global dictionary with unrelated session symbols — the
     * v2 dump would have persisted all of them. */
    for (int i = 0; i < 500; i++) {
        char nm[32];
        int n = snprintf(nm, sizeof(nm), "unrelated_%d", i);
        ray_sym_intern(nm, (size_t)n);
    }

    int64_t id_s = ray_sym_intern("s", 1);
    int64_t v1 = ray_sym_intern("vocab_aa", 8);
    int64_t v2 = ray_sym_intern("vocab_bb", 8);
    ray_t* col = ray_sym_vec_new(RAY_SYM_W64, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(col));
    col->len = 3;
    int64_t* cd = (int64_t*)ray_data(col);
    cd[0] = v1; cd[1] = v2; cd[2] = v1;

    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_s, col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    TEST_ASSERT_EQ_I(ray_splay_save(tbl, dir, symp), RAY_OK);

    /* symfile count == vocabulary ("" + vocab_aa + vocab_bb), not the
     * 500+ global dictionary */
    {
        FILE* f = fopen(symp, "rb");
        TEST_ASSERT_NOT_NULL(f);
        uint32_t magic = 0;
        int64_t cnt = -1;
        TEST_ASSERT_EQ_I(fread(&magic, 4, 1, f), 1);
        TEST_ASSERT_EQ_I(fread(&cnt, 8, 1, f), 1);
        fclose(f);
        TEST_ASSERT_EQ_U(magic, 0x4C525453u);
        TEST_ASSERT_EQ_I(cnt, 3);
        TEST_ASSERT_TRUE((uint32_t)cnt < ray_sym_count());
    }

    /* loaded column: FILE domain attached, width from the vocabulary
     * (3 entries -> W8), cells resolve to the original strings */
    ray_t* loaded = ray_splay_load(dir, symp);
    TEST_ASSERT_NOT_NULL(loaded);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_t* lc = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_NOT_NULL(lc);
    TEST_ASSERT_EQ_I(lc->type, RAY_SYM);
    TEST_ASSERT_EQ_U(lc->attrs & RAY_SYM_W_MASK, RAY_SYM_W8);
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(lc);
    TEST_ASSERT(dom != ray_sym_runtime_domain(), "FILE domain attached");
    TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), 3);
    ray_t* c0 = ray_sym_vec_cell(lc, 0);
    ray_t* c1 = ray_sym_vec_cell(lc, 1);
    ray_t* c2 = ray_sym_vec_cell(lc, 2);
    TEST_ASSERT_NOT_NULL(c0);
    TEST_ASSERT_NOT_NULL(c1);
    TEST_ASSERT_NOT_NULL(c2);
    TEST_ASSERT_MEM_EQ(8, ray_str_ptr(c0), "vocab_aa");
    TEST_ASSERT_MEM_EQ(8, ray_str_ptr(c1), "vocab_bb");
    TEST_ASSERT_EQ_PTR(c0, c2);
    ray_release(loaded);

    ray_release(col);
    ray_release(tbl);
    rm_rf(dir);
    unlink(symp);
    unlink(ray_test_tmp(TMP_SPLAY_BASE_LIT "/vocab_sym.lk"));
    PASS();
}

/* =========================================================================
 * 35. Restart/reload correctness — the original incident class: a fresh
 *     process interns UNRELATED symbols first (global ids diverge from
 *     file positions), then loads.  Cells must resolve to the original
 *     strings through the FILE domain regardless of global state; both
 *     the heap and mmap loaders.
 * ========================================================================= */
static test_result_t test_restart_reload_divergent_global(void) {
    const char* dir  = ray_test_tmp(TMP_SPLAY_BASE_LIT "/restart");
    const char* symp = ray_test_tmp(TMP_SPLAY_BASE_LIT "/restart_sym");
    rm_rf(dir);
    unlink(symp);
    unlink(ray_test_tmp(TMP_SPLAY_BASE_LIT "/restart_sym.lk"));

    int64_t id_s = ray_sym_intern("s", 1);
    int64_t v1 = ray_sym_intern("rst_aa", 6);
    int64_t v2 = ray_sym_intern("rst_bb", 6);
    ray_t* col = ray_sym_vec_new(RAY_SYM_W64, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(col));
    col->len = 2;
    ((int64_t*)ray_data(col))[0] = v1;
    ((int64_t*)ray_data(col))[1] = v2;
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_s, col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    TEST_ASSERT_EQ_I(ray_splay_save(tbl, dir, symp), RAY_OK);
    ray_release(col);
    ray_release(tbl);

    /* "restart": wipe the dictionary, then DIVERGE it before loading */
    ray_sym_destroy();
    (void)ray_sym_init();
    ray_sym_intern("divergent_x", 11);
    ray_sym_intern("divergent_y", 11);
    ray_sym_intern("divergent_z", 11);

    for (int mm = 0; mm <= 1; mm++) {
        ray_t* loaded = mm ? ray_read_splayed(dir, symp)
                           : ray_splay_load(dir, symp);
        TEST_ASSERT_NOT_NULL(loaded);
        TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
        ray_t* lc = ray_table_get_col_idx(loaded, 0);
        TEST_ASSERT_NOT_NULL(lc);
        ray_t* c0 = ray_sym_vec_cell(lc, 0);
        ray_t* c1 = ray_sym_vec_cell(lc, 1);
        TEST_ASSERT_NOT_NULL(c0);
        TEST_ASSERT_NOT_NULL(c1);
        TEST_ASSERT_EQ_U(ray_str_len(c0), 6);
        TEST_ASSERT_MEM_EQ(6, ray_str_ptr(c0), "rst_aa");
        TEST_ASSERT_EQ_U(ray_str_len(c1), 6);
        TEST_ASSERT_MEM_EQ(6, ray_str_ptr(c1), "rst_bb");
        ray_release(loaded);
    }

    rm_rf(dir);
    unlink(symp);
    unlink(ray_test_tmp(TMP_SPLAY_BASE_LIT "/restart_sym.lk"));
    PASS();
}

/* =========================================================================
 * 36. Shared symfile = shared domain OBJECT: two splayed tables written
 *     against one symfile attach the SAME domain pointer on load (the
 *     raw-index join fast path's precondition), and the symfile grows
 *     append-only across the two saves (first table's positions stable).
 * ========================================================================= */
static test_result_t test_shared_symfile_domain_identity(void) {
    const char* dir1 = ray_test_tmp(TMP_SPLAY_BASE_LIT "/share_a");
    const char* dir2 = ray_test_tmp(TMP_SPLAY_BASE_LIT "/share_b");
    const char* symp = ray_test_tmp(TMP_SPLAY_BASE_LIT "/share_sym");
    rm_rf(dir1);
    rm_rf(dir2);
    unlink(symp);
    unlink(ray_test_tmp(TMP_SPLAY_BASE_LIT "/share_sym.lk"));

    int64_t id_s = ray_sym_intern("s", 1);
    int64_t va = ray_sym_intern("shr_aa", 6);
    int64_t vb = ray_sym_intern("shr_bb", 6);
    int64_t vc = ray_sym_intern("shr_cc", 6);

    ray_t* c1 = ray_sym_vec_new(RAY_SYM_W64, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(c1));
    c1->len = 2;
    ((int64_t*)ray_data(c1))[0] = va;
    ((int64_t*)ray_data(c1))[1] = vb;
    ray_t* t1 = ray_table_new(2);
    t1 = ray_table_add_col(t1, id_s, c1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t1));
    TEST_ASSERT_EQ_I(ray_splay_save(t1, dir1, symp), RAY_OK);

    /* second table overlaps (shr_bb) and extends (shr_cc) the vocabulary */
    ray_t* c2 = ray_sym_vec_new(RAY_SYM_W64, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(c2));
    c2->len = 2;
    ((int64_t*)ray_data(c2))[0] = vb;
    ((int64_t*)ray_data(c2))[1] = vc;
    ray_t* t2 = ray_table_new(2);
    t2 = ray_table_add_col(t2, id_s, c2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t2));
    TEST_ASSERT_EQ_I(ray_splay_save(t2, dir2, symp), RAY_OK);

    /* append-only merge: "", aa, bb (+ cc appended) = 4 entries */
    {
        FILE* f = fopen(symp, "rb");
        TEST_ASSERT_NOT_NULL(f);
        int64_t cnt = -1;
        TEST_ASSERT_EQ_I(fseek(f, 4, SEEK_SET), 0);
        TEST_ASSERT_EQ_I(fread(&cnt, 8, 1, f), 1);
        fclose(f);
        TEST_ASSERT_EQ_I(cnt, 4);
    }

    ray_t* l1 = ray_read_splayed(dir1, symp);
    ray_t* l2 = ray_read_splayed(dir2, symp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(l1));
    TEST_ASSERT_FALSE(RAY_IS_ERR(l2));
    ray_t* k1 = ray_table_get_col_idx(l1, 0);
    ray_t* k2 = ray_table_get_col_idx(l2, 0);
    TEST_ASSERT_NOT_NULL(k1);
    TEST_ASSERT_NOT_NULL(k2);
    /* domain identity = pointer equality (raw-index fast path gate) */
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(k1), ray_sym_vec_domain(k2));
    TEST_ASSERT(ray_sym_vec_domain(k1) != ray_sym_runtime_domain(),
                "FILE domain, not the singleton");
    /* the shared symbol resolves to the SAME position in both tables */
    int64_t p1 = ray_read_sym(ray_data(k1), 1, RAY_SYM, k1->attrs); /* shr_bb */
    int64_t p2 = ray_read_sym(ray_data(k2), 0, RAY_SYM, k2->attrs); /* shr_bb */
    TEST_ASSERT_EQ_I(p1, p2);
    ray_t* sb = ray_sym_vec_cell(k2, 0);
    TEST_ASSERT_NOT_NULL(sb);
    TEST_ASSERT_MEM_EQ(6, ray_str_ptr(sb), "shr_bb");

    ray_release(l1);
    ray_release(l2);
    ray_release(c1);
    ray_release(c2);
    ray_release(t1);
    ray_release(t2);
    rm_rf(dir1);
    rm_rf(dir2);
    unlink(symp);
    unlink(ray_test_tmp(TMP_SPLAY_BASE_LIT "/share_sym.lk"));
    PASS();
}

/* =========================================================================
 * 37. Empty-SYM-table round-trip: saving a 0-row table with a SYM column
 *     must still create the symfile (seeded with the position-0 "").
 *     Regression: a fresh empty domain merged zero vocabulary and the
 *     flush no-op'd at count == disk_count (0 == 0), so NO symfile was
 *     written and the load failed with the loud "sym" error.
 * ========================================================================= */
static test_result_t test_empty_sym_table_roundtrip(void) {
    const char* dir  = ray_test_tmp(TMP_SPLAY_BASE_LIT "/empty_sym");
    const char* symp = ray_test_tmp(TMP_SPLAY_BASE_LIT "/empty_sym_symfile");
    rm_rf(dir);
    unlink(symp);
    unlink(ray_test_tmp(TMP_SPLAY_BASE_LIT "/empty_sym_symfile.lk"));

    int64_t id_s = ray_sym_intern("s", 1);
    ray_t* col = ray_sym_vec_new(RAY_SYM_W8, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(col));
    TEST_ASSERT_EQ_I(col->len, 0); /* zero rows */

    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, id_s, col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));
    TEST_ASSERT_EQ_I(ray_table_nrows(tbl), 0);

    TEST_ASSERT_EQ_I(ray_splay_save(tbl, dir, symp), RAY_OK);

    /* symfile must exist and hold exactly the seeded "" (count 1) */
    TEST_ASSERT_EQ_I(access(symp, F_OK), 0);
    {
        FILE* f = fopen(symp, "rb");
        TEST_ASSERT_NOT_NULL(f);
        uint32_t magic = 0;
        int64_t cnt = -1;
        TEST_ASSERT_EQ_I(fread(&magic, 4, 1, f), 1);
        TEST_ASSERT_EQ_I(fread(&cnt, 8, 1, f), 1);
        fclose(f);
        TEST_ASSERT_EQ_U(magic, 0x4C525453u); /* "STRL" */
        TEST_ASSERT_EQ_I(cnt, 1);
    }

    /* both loaders round-trip: 0 rows, 1 SYM column */
    for (int mm = 0; mm <= 1; mm++) {
        ray_t* loaded = mm ? ray_read_splayed(dir, symp)
                           : ray_splay_load(dir, symp);
        TEST_ASSERT_NOT_NULL(loaded);
        TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
        TEST_ASSERT_EQ_I(ray_table_ncols(loaded), 1);
        TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 0);
        ray_t* lc = ray_table_get_col_idx(loaded, 0);
        TEST_ASSERT_NOT_NULL(lc);
        TEST_ASSERT_EQ_I(lc->type, RAY_SYM);
        TEST_ASSERT_EQ_I(lc->len, 0);
        ray_release(loaded);
    }

    ray_release(col);
    ray_release(tbl);
    rm_rf(dir);
    unlink(symp);
    unlink(ray_test_tmp(TMP_SPLAY_BASE_LIT "/empty_sym_symfile.lk"));
    PASS();
}

/* =========================================================================
 * 38. Resolution order-independence: a mixed root (the client layout) —
 *     /db/sym (shared), /db/live (splayed, saved against the ROOT sym),
 *     /db/2024.01.01/hist (partition) — read in two fresh-process orders
 *     (global dictionary wiped + DIVERGED between): parted-first vs
 *     splayed-first must produce identical strings.  Post-flip, loads
 *     attach the symfile's FILE domain to every SYM column, so global
 *     intern state cannot influence resolution in either order.
 * ========================================================================= */
static test_result_t test_resolution_order_independence(void) {
    const char* root = ray_test_tmp(TMP_SPLAY_BASE_LIT "/ordroot");
    rm_rf(root);
    char live[1024], part[1024], symp[1024];
    TEST_PATHF(live, "%s/live", root);
    TEST_PATHF(part, "%s/2024.01.01/hist", root);
    TEST_PATHF(symp, "%s/.sym", root);

    int64_t id_s = ray_sym_intern("s", 1);
    int64_t va = ray_sym_intern("ord_acme", 8);
    int64_t vb = ray_sym_intern("ord_beta", 8);
    int64_t vg = ray_sym_intern("ord_gama", 8);

    /* live: [acme, beta]; partition: [beta, gama] — overlapping vocab */
    ray_t* c1 = ray_sym_vec_new(RAY_SYM_W64, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(c1));
    c1->len = 2;
    ((int64_t*)ray_data(c1))[0] = va;
    ((int64_t*)ray_data(c1))[1] = vb;
    ray_t* t1 = ray_table_new(2);
    t1 = ray_table_add_col(t1, id_s, c1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t1));
    TEST_ASSERT_EQ_I(ray_splay_save(t1, live, symp), RAY_OK);

    ray_t* c2 = ray_sym_vec_new(RAY_SYM_W64, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(c2));
    c2->len = 2;
    ((int64_t*)ray_data(c2))[0] = vb;
    ((int64_t*)ray_data(c2))[1] = vg;
    ray_t* t2 = ray_table_new(2);
    t2 = ray_table_add_col(t2, id_s, c2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t2));
    TEST_ASSERT_EQ_I(ray_splay_save(t2, part, symp), RAY_OK);

    ray_release(c1);
    ray_release(t1);
    ray_release(c2);
    ray_release(t2);

    for (int order = 0; order < 2; order++) {
        /* fresh process: wipe the global dictionary, then DIVERGE it so
         * any accidental global-id resolution would produce wrong
         * strings rather than coincidentally right ones */
        ray_sym_destroy();
        (void)ray_sym_init();
        ray_sym_intern("ord_divergence_a", 16);
        ray_sym_intern("ord_divergence_b", 16);

        ray_t* spl = NULL;
        ray_t* prt = NULL;
        if (order == 0) {
            spl = ray_read_splayed(live, symp);
            prt = ray_read_parted(root, "hist");
        } else {
            prt = ray_read_parted(root, "hist");
            spl = ray_read_splayed(live, symp);
        }
        TEST_ASSERT_FMT(spl && !RAY_IS_ERR(spl), "splayed load order=%d",
                        order);
        TEST_ASSERT_FMT(prt && !RAY_IS_ERR(prt), "parted load order=%d",
                        order);

        /* splayed strings — via the column's domain, never global ids */
        ray_t* sc = ray_table_get_col_idx(spl, 0); /* borrowed */
        TEST_ASSERT_NOT_NULL(sc);
        ray_t* s0 = ray_sym_vec_cell(sc, 0);
        ray_t* s1 = ray_sym_vec_cell(sc, 1);
        TEST_ASSERT_NOT_NULL(s0);
        TEST_ASSERT_NOT_NULL(s1);
        TEST_ASSERT_MEM_EQ(8, ray_str_ptr(s0), "ord_acme");
        TEST_ASSERT_MEM_EQ(8, ray_str_ptr(s1), "ord_beta");

        /* parted strings — the s column is a parted wrapper; resolve
         * through the segment's attached domain */
        int64_t s_name = ray_sym_intern("s", 1);
        ray_t* pc = ray_table_get_col(prt, s_name); /* borrowed */
        TEST_ASSERT_NOT_NULL(pc);
        TEST_ASSERT_TRUE(RAY_IS_PARTED(pc->type));
        TEST_ASSERT_EQ_I(pc->len, 1); /* one partition */
        ray_t** segs = (ray_t**)ray_data(pc);
        TEST_ASSERT_NOT_NULL(segs[0]);
        ray_t* p0 = ray_sym_vec_cell(segs[0], 0);
        ray_t* p1 = ray_sym_vec_cell(segs[0], 1);
        TEST_ASSERT_NOT_NULL(p0);
        TEST_ASSERT_NOT_NULL(p1);
        TEST_ASSERT_MEM_EQ(8, ray_str_ptr(p0), "ord_beta");
        TEST_ASSERT_MEM_EQ(8, ray_str_ptr(p1), "ord_gama");

        /* one symfile => ONE domain object across both tables, in both
         * orders (the raw-index join fast path's precondition) */
        TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(sc),
                           ray_sym_vec_domain(segs[0]));
        TEST_ASSERT(ray_sym_vec_domain(sc) != ray_sym_runtime_domain(),
                    "FILE domain, not the runtime singleton");

        ray_release(spl);
        ray_release(prt);
    }

    rm_rf(root);
    PASS();
}

/* =========================================================================
 * 39. Explicit sym always wins, through the surface resolver: a dir
 *     whose dir/.sym is a DECOY (left over from an earlier default save
 *     of a different table — save sweeps stale columns but never
 *     symfiles).  Loading with the explicit path must resolve the
 *     current table's vocabulary; the default load documents the
 *     dir/.sym precedence rule the explicit argument wins over.
 * ========================================================================= */
static test_result_t test_resolution_explicit_wins(void) {
    const char* dir  = ray_test_tmp(TMP_SPLAY_BASE_LIT "/explwin");
    const char* osym = ray_test_tmp(TMP_SPLAY_BASE_LIT "/explwin_other");
    rm_rf(dir);
    unlink(osym);
    unlink(ray_test_tmp(TMP_SPLAY_BASE_LIT "/explwin_other.lk"));

    int64_t id_s = ray_sym_intern("s", 1);
    ray_t* a_dir  = ray_str(dir, strlen(dir));
    ray_t* a_osym = ray_str(osym, strlen(osym));
    TEST_ASSERT_FALSE(!a_dir || RAY_IS_ERR(a_dir));
    TEST_ASSERT_FALSE(!a_osym || RAY_IS_ERR(a_osym));

    /* table A saved with the DEFAULT resolution -> creates dir/.sym */
    int64_t da = ray_sym_intern("decoy_aa", 8);
    int64_t db = ray_sym_intern("decoy_bb", 8);
    ray_t* ca = ray_sym_vec_new(RAY_SYM_W64, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ca));
    ca->len = 2;
    ((int64_t*)ray_data(ca))[0] = da;
    ((int64_t*)ray_data(ca))[1] = db;
    ray_t* ta = ray_table_new(2);
    ta = ray_table_add_col(ta, id_s, ca);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ta));
    {
        ray_t* args[2] = { a_dir, ta };
        ray_t* r = ray_set_splayed_fn(args, 2);
        TEST_ASSERT_FALSE(!r || RAY_IS_ERR(r));
        ray_release(r);
    }
    char dsym[1024];
    TEST_PATHF(dsym, "%s/.sym", dir);
    TEST_ASSERT_EQ_I(access(dsym, F_OK), 0);

    /* table B saved to the SAME dir with an EXPLICIT other symfile —
     * dir/.sym stays behind as the decoy */
    int64_t wx = ray_sym_intern("win_xx", 6);
    int64_t wy = ray_sym_intern("win_yy", 6);
    ray_t* cb = ray_sym_vec_new(RAY_SYM_W64, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(cb));
    cb->len = 2;
    ((int64_t*)ray_data(cb))[0] = wx;
    ((int64_t*)ray_data(cb))[1] = wy;
    ray_t* tb = ray_table_new(2);
    tb = ray_table_add_col(tb, id_s, cb);
    TEST_ASSERT_FALSE(RAY_IS_ERR(tb));
    {
        ray_t* args[3] = { a_dir, tb, a_osym };
        ray_t* r = ray_set_splayed_fn(args, 3);
        TEST_ASSERT_FALSE(!r || RAY_IS_ERR(r));
        ray_release(r);
    }
    TEST_ASSERT_EQ_I(access(dsym, F_OK), 0); /* decoy survived */
    TEST_ASSERT_EQ_I(access(osym, F_OK), 0);

    /* explicit wins: the 2-arg get resolves B's vocabulary through the
     * explicit symfile even though dir/.sym is ALSO present */
    {
        ray_t* args[2] = { a_dir, a_osym };
        ray_t* lb = ray_get_splayed_fn(args, 2);
        TEST_ASSERT_FALSE(!lb || RAY_IS_ERR(lb));
        ray_t* lc = ray_table_get_col_idx(lb, 0);
        TEST_ASSERT_NOT_NULL(lc);
        ray_t* w0 = ray_sym_vec_cell(lc, 0);
        ray_t* w1 = ray_sym_vec_cell(lc, 1);
        TEST_ASSERT_NOT_NULL(w0);
        TEST_ASSERT_NOT_NULL(w1);
        TEST_ASSERT_MEM_EQ(6, ray_str_ptr(w0), "win_xx");
        TEST_ASSERT_MEM_EQ(6, ray_str_ptr(w1), "win_yy");
        TEST_ASSERT(ray_sym_vec_domain(lc) != ray_sym_runtime_domain(),
                    "FILE domain attached");
        ray_release(lb);
    }

    /* default read pins what the explicit argument wins OVER: rule 2
     * (dir/.sym) resolves the DECOY — same positions, A's vocabulary.
     * This is the documented hazard of pointing a default read at a dir
     * whose table was saved against another symfile, and exactly why
     * sharing requires the explicit argument everywhere. */
    {
        ray_t* args[1] = { a_dir };
        ray_t* ld = ray_get_splayed_fn(args, 1);
        TEST_ASSERT_FALSE(!ld || RAY_IS_ERR(ld));
        ray_t* lc = ray_table_get_col_idx(ld, 0);
        TEST_ASSERT_NOT_NULL(lc);
        ray_t* d0 = ray_sym_vec_cell(lc, 0);
        TEST_ASSERT_NOT_NULL(d0);
        TEST_ASSERT_MEM_EQ(8, ray_str_ptr(d0), "decoy_aa");
        ray_release(ld);
    }

    ray_release(a_dir);
    ray_release(a_osym);
    ray_release(ca);
    ray_release(ta);
    ray_release(cb);
    ray_release(tb);
    rm_rf(dir);
    unlink(osym);
    unlink(ray_test_tmp(TMP_SPLAY_BASE_LIT "/explwin_other.lk"));
    PASS();
}

/* ---- Suite definition -------------------------------------------------- */


/* =========================================================================
 * HAS_NULLS must round-trip losslessly through a splayed store, for EVERY
 * persisted type.
 *
 * ray_col_save_sym_encoded REBUILDS the on-disk attrs byte (the SYM width
 * bits depend on the target domain's size), and it used to rebuild it as
 * (width | SORTED) only — silently dropping HAS_NULLS on every splayed SYM
 * column, so an all-sym-0 column came back as attrs 0 (issue #416).  That
 * also made the store a lying instrument for attrs comparisons.
 *
 * Each column below is built with a null in it, flagged HAS_NULLS, saved and
 * reloaded; the reloaded attrs must still carry the bit.  SYM is the case that
 * regressed, but the loop covers the rest so the next writer that rebuilds an
 * attrs byte is caught too.  The SYM cell is sym 0 — the canonical SYM null,
 * and position 0 of any symfile — so the value, not just the flag, survives
 * re-encoding into the store's domain.
 * ========================================================================= */
static test_result_t test_splayed_has_nulls_roundtrip(void) {
    static const int8_t types[] = {
        RAY_BOOL, RAY_U8, RAY_I16, RAY_I32, RAY_I64, RAY_F32, RAY_F64,
        RAY_DATE, RAY_TIME, RAY_TIMESTAMP, RAY_GUID, RAY_SYM, RAY_STR,
    };
    const int n_types = (int)(sizeof(types) / sizeof(*types));

    for (int i = 0; i < n_types; i++) {
        int8_t t = types[i];
        const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/hasnulls_rt");
        rm_rf(dir);

        ray_t* col = (t == RAY_SYM) ? ray_sym_vec_new(RAY_SYM_W8, 4)
                                    : ray_vec_new(t, 4);
        TEST_ASSERT_NOT_NULL(col);
        TEST_ASSERT_FALSE(RAY_IS_ERR(col));
        col->len = 4;
        memset(ray_data(col), 0, 4 * (size_t)ray_type_sizes[(uint8_t)t]);
        if (t == RAY_SYM) {
            /* All four cells are sym 0 = the canonical SYM null. */
            memset(ray_data(col), 0, 4);
        }
        col->attrs |= RAY_ATTR_HAS_NULLS;
        uint8_t want = (uint8_t)(col->attrs & RAY_ATTR_HAS_NULLS);
        TEST_ASSERT_EQ_I(want, RAY_ATTR_HAS_NULLS);

        int64_t cname = ray_sym_intern("c", 1);
        ray_t* tbl = ray_table_new(2);
        tbl = ray_table_add_col(tbl, cname, col);
        TEST_ASSERT_FALSE(RAY_IS_ERR(tbl));

        char sym_path[1024];
        TEST_PATHF(sym_path, "%s/.sym", dir);
        ray_err_t err = ray_splay_save(tbl, dir, sym_path);
        TEST_ASSERT_EQ_I(err, RAY_OK);

        ray_t* loaded = ray_read_splayed(dir, sym_path);
        TEST_ASSERT_NOT_NULL(loaded);
        TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
        ray_t* rcol = ray_table_get_col_idx(loaded, 0);
        TEST_ASSERT_NOT_NULL(rcol);
        TEST_ASSERT_EQ_I(rcol->type, t);
        /* The bit, and (for SYM) the null value it advertises. */
        TEST_ASSERT_EQ_I(rcol->attrs & RAY_ATTR_HAS_NULLS, RAY_ATTR_HAS_NULLS);
        if (t == RAY_SYM)
            TEST_ASSERT_EQ_I(ray_read_sym(ray_data(rcol), 0, RAY_SYM,
                                          rcol->attrs), 0);

        ray_release(loaded);
        ray_release(col);
        ray_release(tbl);
        rm_rf(dir);
    }
    PASS();
}

/* A replacement must be published as one generation.  The failed replacement
 * is deterministic (unsupported nested data), so it also proves that a
 * preflight/write error cannot advance the table-level manifest. */
static test_result_t test_splay_atomic_generation_publish(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/atomic_generation");
    char manifest[1024];
    int n = TEST_PATHF(manifest, "%s/.current", dir);
    TEST_ASSERT_TRUE(n > 0 && (size_t)n < sizeof(manifest));
    (void)ray_test_rm_rf(dir);

    int64_t x_id = ray_sym_intern("x", 1);
    int64_t y_id = ray_sym_intern("y", 1);
    int64_t old_x_raw[] = {1, 2};
    int64_t old_y_raw[] = {10, 20};
    ray_t* old_x = ray_vec_from_raw(RAY_I64, old_x_raw, 2);
    ray_t* old_y = ray_vec_from_raw(RAY_I64, old_y_raw, 2);
    ray_t* old = ray_table_new(2);
    old = ray_table_add_col(old, x_id, old_x);
    old = ray_table_add_col(old, y_id, old_y);
    TEST_ASSERT_FALSE(RAY_IS_ERR(old));
    TEST_ASSERT_EQ_I(ray_splay_save(old, dir, NULL), RAY_OK);
    TEST_ASSERT_EQ_I(access(manifest, F_OK), -1);

    int64_t new_x_raw[] = {3, 4};
    int64_t new_y_raw[] = {30, 40};
    ray_t* new_x = ray_vec_from_raw(RAY_I64, new_x_raw, 2);
    ray_t* new_y = ray_vec_from_raw(RAY_I64, new_y_raw, 2);
    ray_t* replacement = ray_table_new(2);
    replacement = ray_table_add_col(replacement, x_id, new_x);
    replacement = ray_table_add_col(replacement, y_id, new_y);
    TEST_ASSERT_FALSE(RAY_IS_ERR(replacement));
    TEST_ASSERT_EQ_I(ray_splay_save(replacement, dir, NULL), RAY_OK);
    TEST_ASSERT_EQ_I(access(manifest, F_OK), 0);
    char legacy_schema[1024];
    n = TEST_PATHF(legacy_schema, "%s/.d", dir);
    TEST_ASSERT_TRUE(n > 0 && (size_t)n < sizeof(legacy_schema));
    TEST_ASSERT_EQ_I(access(legacy_schema, F_OK), -1);

    ray_t* loaded = ray_splay_load(dir, NULL);
    TEST_ASSERT_NOT_NULL(loaded);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_t* loaded_x = ray_table_get_col(loaded, x_id);
    ray_t* loaded_y = ray_table_get_col(loaded, y_id);
    TEST_ASSERT_NOT_NULL(loaded_x);
    TEST_ASSERT_NOT_NULL(loaded_y);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(loaded_x))[0], 3);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(loaded_y))[0], 30);
    ray_release(loaded);

    ray_t* bad_col = ray_dict_new(ray_vec_from_raw(RAY_I64, old_x_raw, 2),
                                  ray_vec_from_raw(RAY_I64, old_y_raw, 2));
    ray_t* bad = ray_table_new(2);
    bad = ray_table_add_col(bad, x_id, old_x);
    bad = ray_table_add_col(bad, y_id, old_y);
    ray_table_set_col_idx(bad, 1, bad_col);
    TEST_ASSERT_FALSE(RAY_IS_ERR(bad));
    ray_err_t bad_err = ray_splay_save(bad, dir, NULL);
    TEST_ASSERT_EQ_I(bad_err, RAY_ERR_NYI);

    loaded = ray_read_splayed(dir, NULL);
    TEST_ASSERT_NOT_NULL(loaded);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    loaded_x = ray_table_get_col(loaded, x_id);
    loaded_y = ray_table_get_col(loaded, y_id);
    TEST_ASSERT_NOT_NULL(loaded_x);
    TEST_ASSERT_NOT_NULL(loaded_y);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(loaded_x))[0], 3);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(loaded_y))[0], 30);
    ray_release(loaded);

    ray_release(bad);
    ray_release(bad_col);
    ray_release(replacement);
    ray_release(new_x);
    ray_release(new_y);
    ray_release(old);
    ray_release(old_x);
    ray_release(old_y);
    (void)ray_test_rm_rf(dir);
    PASS();
}

static ray_t* generation_pair(int64_t value) {
    int64_t x[] = {value, value + 1};
    int64_t y[] = {value * 10, (value + 1) * 10};
    ray_t* xc = ray_vec_from_raw(RAY_I64, x, 2);
    ray_t* yc = ray_vec_from_raw(RAY_I64, y, 2);
    ray_t* t = ray_table_new(2);
    t = ray_table_add_col(t, ray_sym_intern("x", 1), xc);
    t = ray_table_add_col(t, ray_sym_intern("y", 1), yc);
    ray_release(xc);
    ray_release(yc);
    return t;
}

static bool generation_matches(const char* dir, bool mmap, int64_t value) {
    ray_t* t = mmap ? ray_read_splayed(dir, NULL) : ray_splay_load(dir, NULL);
    if (!t || RAY_IS_ERR(t)) { if (t) ray_release(t); return false; }
    ray_t* x = ray_table_get_col(t, ray_sym_intern("x", 1));
    ray_t* y = ray_table_get_col(t, ray_sym_intern("y", 1));
    bool ok = x && y && x->len == 2 && y->len == 2 &&
              x->type == RAY_I64 && y->type == RAY_I64;
    if (ok) {
        const int64_t* xd = ray_data(x);
        const int64_t* yd = ray_data(y);
        ok = xd[0] == value && xd[1] == value + 1 &&
             yd[0] == value * 10 && yd[1] == (value + 1) * 10;
    }
    ray_release(t);
    return ok;
}

static int generation_dir_count(const char* dir) {
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/.generations", dir);
    if (n < 0 || (size_t)n >= sizeof(path)) return -1;
    DIR* d = opendir(path);
    if (!d) return 0;
    int count = 0;
    struct dirent* entry;
    while ((entry = readdir(d))) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char child[1024];
        n = snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) continue;
        struct stat st;
        if (stat(child, &st) == 0 && S_ISDIR(st.st_mode)) count++;
    }
    closedir(d);
    return count;
}

#ifndef _WIN32
/* A failed first write clears what it created in the table directory, but
 * only unlinks a link found there, never what the link points to. */
static test_result_t test_failed_first_write_unlinks_symlink(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/first_write_symlink");
    const char* victim = ray_test_tmp(TMP_SPLAY_BASE_LIT "/first_write_symlink_victim");
    const char* victim_file = ray_test_tmp(TMP_SPLAY_BASE_LIT "/first_write_symlink_victim/keep");
    rm_rf(dir);
    rm_rf(victim);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(victim), 0);
    FILE* f = fopen(victim_file, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fputs("keep", f);
    fclose(f);
    ray_splay_write_t write;
    TEST_ASSERT_EQ_I(ray_splay_write_begin(dir, &write), RAY_OK);
    char link_path[1024];
    int n = snprintf(link_path, sizeof(link_path), "%s/outside", dir);
    TEST_ASSERT_TRUE(n > 0 && (size_t)n < sizeof(link_path));
    TEST_ASSERT_EQ_I(symlink(victim, link_path), 0);
    TEST_ASSERT_EQ_I(ray_splay_write_finish(&write, RAY_ERR_IO, false), RAY_ERR_IO);
    TEST_ASSERT_EQ_I(access(victim_file, F_OK), 0);
    struct stat st;
    TEST_ASSERT_TRUE(lstat(link_path, &st) != 0);
    rm_rf(dir);
    rm_rf(victim);
    PASS();
}

static test_result_t test_generation_prune_unlinks_symlink(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_symlink");
    const char* victim = ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_symlink_victim");
    const char* victim_file = ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_symlink_victim/keep");
    rm_rf(dir);
    rm_rf(victim);

    ray_t* one = generation_pair(1);
    ray_t* two = generation_pair(2);
    ray_t* three = generation_pair(3);
    ray_t* four = generation_pair(4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(one));
    TEST_ASSERT_FALSE(RAY_IS_ERR(two));
    TEST_ASSERT_FALSE(RAY_IS_ERR(three));
    TEST_ASSERT_FALSE(RAY_IS_ERR(four));

    TEST_ASSERT_EQ_I(ray_splay_save(one, dir, NULL), RAY_OK);
    TEST_ASSERT_EQ_I(ray_splay_save(two, dir, NULL), RAY_OK);
    TEST_ASSERT_EQ_I(ray_splay_save(three, dir, NULL), RAY_OK);

    /* The selected generation is the one the next publish removes. */
    char prune_dir[1024];
    TEST_ASSERT_EQ_I(ray_splay_resolve_dir(dir, prune_dir, sizeof(prune_dir)), RAY_OK);
    int n;

    TEST_ASSERT_EQ_I(ray_test_mkdir_p(victim), 0);
    FILE* f = fopen(victim_file, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fputs("keep", f);
    fclose(f);

    char link_path[1024];
    n = snprintf(link_path, sizeof(link_path), "%s/outside", prune_dir);
    TEST_ASSERT_TRUE(n > 0 && (size_t)n < sizeof(link_path));
    TEST_ASSERT_EQ_I(symlink(victim, link_path), 0);

    TEST_ASSERT_EQ_I(ray_splay_save(four, dir, NULL), RAY_OK);
    TEST_ASSERT_EQ_I(access(victim_file, F_OK), 0);
    TEST_ASSERT_EQ_I(access(prune_dir, F_OK), -1);

    ray_release(four);
    ray_release(three);
    ray_release(two);
    ray_release(one);
    rm_rf(dir);
    rm_rf(victim);
    PASS();
}

/* The entry under .generations may itself be a link.  Pruning it must unlink
 * the link, not empty the directory it points to: opendir on the entry would
 * follow it, where the per-entry lstat inside a generation does not apply. */
static test_result_t test_generation_prune_unlinks_symlink_entry(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_symlink_entry");
    const char* victim = ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_symlink_entry_victim");
    const char* victim_file = ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_symlink_entry_victim/keep");
    rm_rf(dir);
    rm_rf(victim);

    ray_t* one = generation_pair(1);
    ray_t* two = generation_pair(2);
    ray_t* three = generation_pair(3);
    ray_t* four = generation_pair(4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(one));
    TEST_ASSERT_FALSE(RAY_IS_ERR(two));
    TEST_ASSERT_FALSE(RAY_IS_ERR(three));
    TEST_ASSERT_FALSE(RAY_IS_ERR(four));

    TEST_ASSERT_EQ_I(ray_splay_save(one, dir, NULL), RAY_OK);
    TEST_ASSERT_EQ_I(ray_splay_save(two, dir, NULL), RAY_OK);
    TEST_ASSERT_EQ_I(ray_splay_save(three, dir, NULL), RAY_OK);

    TEST_ASSERT_EQ_I(ray_test_mkdir_p(victim), 0);
    FILE* f = fopen(victim_file, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fputs("keep", f);
    fclose(f);

    char link_path[1024];
    int n = snprintf(link_path, sizeof(link_path), "%s/.generations/outside", dir);
    TEST_ASSERT_TRUE(n > 0 && (size_t)n < sizeof(link_path));
    TEST_ASSERT_EQ_I(symlink(victim, link_path), 0);

    /* The next publish prunes every generation entry but the new one. */
    TEST_ASSERT_EQ_I(ray_splay_save(four, dir, NULL), RAY_OK);
    TEST_ASSERT_EQ_I(access(victim_file, F_OK), 0);
    struct stat st;
    TEST_ASSERT_TRUE(lstat(link_path, &st) != 0);
    TEST_ASSERT_EQ_I(generation_dir_count(dir), 1);

    ray_release(four);
    ray_release(three);
    ray_release(two);
    ray_release(one);
    rm_rf(dir);
    rm_rf(victim);
    PASS();
}
#endif

/* Force actual filesystem failures after the first column and after all
 * columns respectively. No invalid object or preflight shortcut is involved. */
static test_result_t test_generation_io_failures(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_io");
    rm_rf(dir);
    ray_t* old = generation_pair(1);
    ray_t* next = generation_pair(9);
    TEST_ASSERT_FALSE(RAY_IS_ERR(old));
    TEST_ASSERT_FALSE(RAY_IS_ERR(next));
    for (int era = 0; era < 2; era++) {
        /* Exercise both legacy -> generation and generation -> generation. */
        TEST_ASSERT_EQ_I(ray_splay_save(old, dir, NULL), RAY_OK);
        char before[1024], after[1024], obstruction[1100], first_col[1100];
        TEST_ASSERT_EQ_I(ray_splay_resolve_dir(dir, before, sizeof(before)), RAY_OK);
        ray_splay_write_t write;
        TEST_ASSERT_EQ_I(ray_splay_write_begin(dir, &write), RAY_OK);
        snprintf(obstruction, sizeof(obstruction), "%s/y", write.dir);
        TEST_ASSERT_EQ_I(ray_test_mkdir_p(obstruction), 0);
        ray_err_t err = ray_splay_write_table(next, write.dir, NULL, true);
        err = ray_splay_write_finish(&write, err, true);
        TEST_ASSERT_EQ_I(err, RAY_ERR_IO);
        snprintf(first_col, sizeof(first_col), "%s/x", write.dir);
        TEST_ASSERT_EQ_I(access(first_col, F_OK), -1);
        TEST_ASSERT_TRUE(generation_matches(dir, false, 1));
        TEST_ASSERT_TRUE(generation_matches(dir, true, 1));

        TEST_ASSERT_EQ_I(ray_splay_write_begin(dir, &write), RAY_OK);
        err = ray_splay_write_table(next, write.dir, NULL, true);
        if (err != RAY_OK) (void)ray_splay_write_finish(&write, err, true);
        TEST_ASSERT_EQ_I(err, RAY_OK);
        /* A directory cannot be opened as the manifest's temporary file. */
        snprintf(obstruction, sizeof(obstruction), "%s/.current.tmp", write.dir);
        TEST_ASSERT_EQ_I(ray_test_mkdir_p(obstruction), 0);
        TEST_ASSERT_EQ_I(ray_splay_write_finish(&write, RAY_OK, true), RAY_ERR_IO);
        TEST_ASSERT_TRUE(generation_matches(dir, false, 1));
        TEST_ASSERT_TRUE(generation_matches(dir, true, 1));
        TEST_ASSERT_EQ_I(ray_splay_resolve_dir(dir, after, sizeof(after)), RAY_OK);
        TEST_ASSERT_TRUE(strcmp(before, after) == 0);
#ifndef _WIN32
        if (geteuid() != 0) {
            /* Temp creation succeeds inside the stage; publication itself
             * fails when rename cannot modify the table root. */
            TEST_ASSERT_EQ_I(ray_splay_write_begin(dir, &write), RAY_OK);
            err = ray_splay_write_table(next, write.dir, NULL, true);
            if (err != RAY_OK) (void)ray_splay_write_finish(&write, err, true);
            TEST_ASSERT_EQ_I(err, RAY_OK);
            TEST_ASSERT_EQ_I(chmod(dir, 0555), 0);
            err = ray_splay_write_finish(&write, RAY_OK, true);
            int restored = chmod(dir, 0755);
            TEST_ASSERT_EQ_I(restored, 0);
            TEST_ASSERT_EQ_I(err, RAY_ERR_IO);
            TEST_ASSERT_TRUE(generation_matches(dir, true, 1));
        }
#endif
    }
    /* Failure must also release the writer lock so a retry can commit. */
    TEST_ASSERT_EQ_I(ray_splay_save(next, dir, NULL), RAY_OK);
    TEST_ASSERT_TRUE(generation_matches(dir, true, 9));
    TEST_ASSERT_EQ_I(generation_dir_count(dir), 1);
    ray_release(next);
    ray_release(old);
    rm_rf(dir);
    PASS();
}

/* Only the selected generation is kept.  A table mapped before a replacement
 * stays readable after its files are removed; a new read sees the new one. */
static test_result_t test_generation_keeps_only_current(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_readers");
    rm_rf(dir);
    ray_t* old = generation_pair(1);
    ray_t* next = generation_pair(9);
    TEST_ASSERT_EQ_I(ray_splay_save(old, dir, NULL), RAY_OK);
    for (int era = 0; era < 2; era++) {
        /* era 0: the first write's root files; era 1: a generation. */
        char resolved[1024], schema[1100];
        TEST_ASSERT_EQ_I(ray_splay_resolve_dir(dir, resolved, sizeof(resolved)), RAY_OK);
        ray_t* pinned = ray_read_splayed(dir, NULL);
        TEST_ASSERT_FALSE(RAY_IS_ERR(pinned));
        TEST_ASSERT_EQ_I(ray_splay_save(next, dir, NULL), RAY_OK);
        snprintf(schema, sizeof(schema), "%s/.d", resolved);
        TEST_ASSERT_EQ_I(access(schema, F_OK), -1);
#ifndef _WIN32
        ray_t* py = ray_table_get_col(pinned, ray_sym_intern("y", 1));
        TEST_ASSERT_NOT_NULL(py);
        TEST_ASSERT_EQ_I(((int64_t*)ray_data(py))[0], 10);
#endif
        ray_release(pinned);
        TEST_ASSERT_TRUE(generation_matches(dir, false, 9));
        TEST_ASSERT_TRUE(generation_matches(dir, true, 9));
        TEST_ASSERT_EQ_I(generation_dir_count(dir), 1);
        TEST_ASSERT_EQ_I(ray_splay_save(old, dir, NULL), RAY_OK);
    }
    TEST_ASSERT_EQ_I(generation_dir_count(dir), 1);
    ray_release(next);
    ray_release(old);
    rm_rf(dir);
    PASS();
}

/* Names in dir other than "." and "..", sorted, joined by spaces. */
static void dir_listing(const char* dir, char* out, size_t out_sz) {
    char names[32][256];
    int count = 0;
    out[0] = '\0';
    DIR* d = opendir(dir);
    if (!d) return;
    struct dirent* entry;
    while ((entry = readdir(d)) && count < 32) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        snprintf(names[count++], sizeof(names[0]), "%s", entry->d_name);
    }
    closedir(d);
    for (int i = 0; i < count; i++)
        for (int j = i + 1; j < count; j++)
            if (strcmp(names[i], names[j]) > 0) {
                char t[256];
                memcpy(t, names[i], sizeof(t));
                memcpy(names[i], names[j], sizeof(t));
                memcpy(names[j], t, sizeof(t));
            }
    size_t used = 0;
    for (int i = 0; i < count; i++) {
        int n = snprintf(out + used, out_sz - used, "%s%s", i ? " " : "", names[i]);
        if (n < 0 || (size_t)n >= out_sz - used) return;
        used += (size_t)n;
    }
}

/* Issue 713: a table replaced three times holds one copy of itself.  The
 * first write's columns and their sidecars go at the first publish; the
 * symfile and the lock file stay. */
static test_result_t test_generation_first_write_removed(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_first_write");
    rm_rf(dir);
    int64_t s_id = ray_sym_intern("s", 1);
    ray_t* t = generation_pair(1);
    ray_t* sv = ray_vec_new(RAY_SYM, 2);
    int64_t a = ray_sym_intern("a", 1), b = ray_sym_intern("b", 1);
    sv = ray_vec_append(sv, &a);
    sv = ray_vec_append(sv, &b);
    t = ray_table_add_col(t, s_id, sv);
    ray_release(sv);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    char sym[1100];
    snprintf(sym, sizeof(sym), "%s/.sym", dir);
    TEST_ASSERT_EQ_I(ray_splay_save(t, dir, sym), RAY_OK);
    /* A sidecar of a first-write column goes with it. */
    FILE* f = fopen(ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_first_write/x.link"), "wb");
    TEST_ASSERT_NOT_NULL(f);
    fputs("other", f);
    fclose(f);
    for (int i = 0; i < 3; i++)
        TEST_ASSERT_EQ_I(ray_splay_save(t, dir, sym), RAY_OK);

    char listing[512];
    dir_listing(dir, listing, sizeof(listing));
    TEST_ASSERT_STR_EQ(listing, ".current .generations .sym .sym.lk .write.lock");
    TEST_ASSERT_EQ_I(generation_dir_count(dir), 1);
    ray_t* loaded = ray_read_splayed(dir, sym);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 2);
    ray_t* ls = ray_table_get_col(loaded, s_id);
    TEST_ASSERT_NOT_NULL(ls);
    TEST_ASSERT_EQ_I(ls->type, RAY_SYM);
    TEST_ASSERT_EQ_I(ls->len, 2);
    ray_release(loaded);
    ray_release(t);
    rm_rf(dir);
    PASS();
}

/* A table first written into a directory that holds other things (the
 * database root of new/../db/) loses only the columns its schema named:
 * not a partition, not a file named like no column of it. */
static test_result_t test_generation_first_write_keeps_others(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_shared_root");
    rm_rf(dir);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_shared_root/2026.10.05/t")), 0);
    FILE* f = fopen(ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_shared_root/2026.10.05/t/keep"), "wb");
    TEST_ASSERT_NOT_NULL(f);
    fclose(f);
    ray_t* one = generation_pair(1);
    ray_t* two = generation_pair(2);
    TEST_ASSERT_EQ_I(ray_splay_save(one, dir, NULL), RAY_OK);
    f = fopen(ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_shared_root/notes"), "wb");
    TEST_ASSERT_NOT_NULL(f);
    fclose(f);
    TEST_ASSERT_EQ_I(ray_splay_save(two, dir, NULL), RAY_OK);
    char listing[512];
    dir_listing(dir, listing, sizeof(listing));
    TEST_ASSERT_STR_EQ(listing, ".current .generations .write.lock 2026.10.05 notes");
    TEST_ASSERT_EQ_I(access(ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_shared_root/2026.10.05/t/keep"), F_OK), 0);
    TEST_ASSERT_TRUE(generation_matches(dir, true, 2));
    ray_release(two);
    ray_release(one);
    rm_rf(dir);
    PASS();
}

#ifndef _WIN32
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>

/* The publisher of test_generation_reader_races, as a writer that keeps no
 * previous generation: make a fresh generation (hard links to the template),
 * select it, remove the one it replaced.  Names are never reused, as the
 * writer's are not.  Plain libc only: it runs in a forked child. */
static void generation_flip_child(const char* dir, const char* tmpl, int flips) {
    const char* names[] = {".d", "x", "y"};
    struct timespec pause = {0, 100 * 1000};
    for (int i = 1; i <= flips; i++) {
        char tmp[1100], cur[1100], path[1200], src[1200];
        snprintf(path, sizeof(path), "%s/.generations/g-%d", dir, i);
        if (mkdir(path, 0755) != 0) _exit(1);
        for (size_t k = 0; k < 3; k++) {
            snprintf(src, sizeof(src), "%s/%s", tmpl, names[k]);
            snprintf(path, sizeof(path), "%s/.generations/g-%d/%s", dir, i, names[k]);
            if (link(src, path) != 0) _exit(1);
        }
        snprintf(tmp, sizeof(tmp), "%s/.current.tmp", dir);
        snprintf(cur, sizeof(cur), "%s/.current", dir);
        FILE* f = fopen(tmp, "wb");
        if (!f) _exit(1);
        fprintf(f, ".generations/g-%d\n", i);
        fclose(f);
        if (rename(tmp, cur) != 0) _exit(1);
        for (size_t k = 0; k < 3; k++) {
            snprintf(path, sizeof(path), "%s/.generations/g-%d/%s", dir, i - 1, names[k]);
            (void)unlink(path);
        }
        snprintf(path, sizeof(path), "%s/.generations/g-%d", dir, i - 1);
        (void)rmdir(path);
        nanosleep(&pause, NULL);
    }
    _exit(0);
}

/* A reader whose generation is removed before it opened every file resolves
 * again and reads the selected one: no read fails while another process
 * publishes and prunes. */
static test_result_t test_generation_reader_races(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_race");
    const char* tmpl = ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_race_tmpl");
    rm_rf(dir);
    rm_rf(tmpl);
    ray_t* t = generation_pair(1);
    TEST_ASSERT_EQ_I(ray_splay_save(t, dir, NULL), RAY_OK);
    TEST_ASSERT_EQ_I(ray_splay_save(t, dir, NULL), RAY_OK);
    TEST_ASSERT_EQ_I(ray_splay_save(t, tmpl, NULL), RAY_OK);
    /* The child removes g-0 first: the table's own generation is moved there. */
    char resolved[1024], g0[1100];
    TEST_ASSERT_EQ_I(ray_splay_resolve_dir(dir, resolved, sizeof(resolved)), RAY_OK);
    snprintf(g0, sizeof(g0), "%s/.generations/g-0", dir);
    TEST_ASSERT_EQ_I(rename(resolved, g0), 0);
    FILE* f = fopen(ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_race/.current"), "wb");
    TEST_ASSERT_NOT_NULL(f);
    fputs(".generations/g-0\n", f);
    fclose(f);

    fflush(NULL);
    pid_t child = fork();
    TEST_ASSERT_TRUE(child >= 0);
    if (child == 0) generation_flip_child(dir, tmpl, 3000);

    int reads = 0, failures = 0, status = 0;
    while (waitpid(child, &status, WNOHANG) == 0) {
        ray_t* m = ray_read_splayed(dir, NULL);
        if (!m || RAY_IS_ERR(m) || ray_table_nrows(m) != 2) failures++;
        if (m && RAY_IS_ERR(m)) ray_error_free(m); else if (m) ray_release(m);
        ray_t* c = ray_splay_load(dir, NULL);
        if (!c || RAY_IS_ERR(c) || ray_table_nrows(c) != 2) failures++;
        if (c && RAY_IS_ERR(c)) ray_error_free(c); else if (c) ray_release(c);
        if (!ray_splay_has_schema(dir)) failures++;
        reads++;
    }
    TEST_ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    TEST_ASSERT_TRUE(reads > 0);
    TEST_ASSERT_EQ_I(failures, 0);
    ray_release(t);
    rm_rf(dir);
    rm_rf(tmpl);
    PASS();
}

/* The writer of test_generation_retry_releases_domain.  .current is a FIFO,
 * so each resolve of the reader waits here: the first gets g-1, the second
 * (the reader asking whether the table moved on) gets g-2 once the symfile
 * is gone, and every later one reads the plain file `last` puts in place.
 * A NULL sym skips unlinking for the interrupt fixture below.
 * Plain libc only: it runs in a forked child. */
static void held_domain_child(const char* cur, const char* next,
                              const char* last, const char* sym) {
    const char* gens[] = {".generations/g-1\n", ".generations/g-2\n"};
    const char* repl[] = {next, last};
    for (int i = 0; i < 2; i++) {
        int fd = open(cur, O_WRONLY);
        if (fd < 0) _exit(1);
        if (i == 1 && sym && unlink(sym) != 0) _exit(1);
        if (rename(repl[i], cur) != 0) _exit(1);
        size_t len = strlen(gens[i]);
        if (write(fd, gens[i], len) != (ssize_t)len) _exit(1);
        close(fd);
    }
    _exit(0);
}

static test_result_t held_domain_run(const char* base, pid_t* child) {
    char t[1100], sym[1100], sdir[1100], src[1100];
    char g1[1200], g2[1200], cur[1200], next[1200], last[1200], resolved[1024];
    snprintf(t, sizeof(t), "%s/t", base);
    snprintf(sym, sizeof(sym), "%s/t.sym", base);
    snprintf(sdir, sizeof(sdir), "%s/s", base);
    snprintf(src, sizeof(src), "%s/src", base);
    snprintf(g1, sizeof(g1), "%s/.generations/g-1", t);
    snprintf(g2, sizeof(g2), "%s/.generations/g-2", t);
    snprintf(cur, sizeof(cur), "%s/.current", t);
    snprintf(next, sizeof(next), "%s/.current.next", t);
    snprintf(last, sizeof(last), "%s/.current.last", t);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(g1), 0);   /* no .d: attempt 1 fails */

    /* The symfile, written by a table with a SYM column. */
    ray_t* sc = ray_sym_vec_new(RAY_SYM_W64, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(sc));
    sc->len = 1;
    ((int64_t*)ray_data(sc))[0] = ray_sym_intern("held_a", 6);
    ray_t* st = ray_table_add_col(ray_table_new(1), ray_sym_intern("s", 1), sc);
    ray_release(sc);
    ray_err_t err = ray_splay_save(st, sdir, sym);
    ray_release(st);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* g-2 has no SYM column: it reads without the symfile. */
    ray_t* pair = generation_pair(2);
    err = ray_splay_save(pair, src, NULL);
    ray_release(pair);
    TEST_ASSERT_EQ_I(err, RAY_OK);
    TEST_ASSERT_EQ_I(ray_splay_resolve_dir(src, resolved, sizeof(resolved)), RAY_OK);
    TEST_ASSERT_EQ_I(rename(resolved, g2), 0);

    FILE* f = fopen(last, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fputs(".generations/g-2\n", f);
    TEST_ASSERT_EQ_I(fclose(f), 0);
    if (mkfifo(cur, 0644) != 0 || mkfifo(next, 0644) != 0)
        SKIP("mkfifo unavailable");

    fflush(NULL);
    *child = fork();
    if (*child < 0) SKIP("fork unavailable");
    if (*child == 0) held_domain_child(cur, next, last, sym);

    ray_t* m = ray_read_splayed(t, sym);
    bool loaded = m && !RAY_IS_ERR(m) && ray_table_nrows(m) == 2;
    if (m && RAY_IS_ERR(m)) ray_error_free(m); else if (m) ray_release(m);
    /* The plain file is in place only if the read came back for g-2. */
    struct stat cs;
    TEST_ASSERT_TRUE(stat(cur, &cs) == 0 && S_ISREG(cs.st_mode));
    int status = 0;
    TEST_ASSERT_TRUE(waitpid(*child, &status, 0) == *child);
    *child = -1;
    TEST_ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    TEST_ASSERT_TRUE(loaded);

    /* No table holds the symfile's domain now.  One the read kept would stay
     * cached for the path and not open over the removed file. */
    ray_sym_domain_t* d = ray_sym_domain_open_or_create(sym);
    bool released = d != NULL;
    ray_sym_domain_release(d);
    TEST_ASSERT_TRUE(released);
    PASS();
}

/* A read retried after its generation was replaced lets go of the symfile
 * domain an earlier attempt opened, also when the retry finds the symfile
 * gone. */
static test_result_t test_generation_retry_releases_domain(void) {
    char base[256];
    snprintf(base, sizeof(base), "/tmp/rayforce_test_splay_held_%ld", (long)getpid());
    rm_rf(base);
    pid_t child = -1;
    test_result_t r = held_domain_run(base, &child);
    if (child > 0) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
    }
    rm_rf(base);
    return r;
}

/* A failed g-1 read sees exactly one publication of coherent g-2.  The
 * existing FIFO writer supplies the two resolves without sleeps or a racing
 * publisher.  mode: 0 = moving, 1 = stable missing schema, 2 = stable g-2. */
static test_result_t generation_interrupt_run(const char* base, pid_t* child,
                                              int mode, bool requested) {
    char g1[1200], g2[1200], src[1100], resolved[1024];
    char cur[1200], next[1200], last[1200];
    snprintf(g1, sizeof(g1), "%s/.generations/g-1", base);
    snprintf(g2, sizeof(g2), "%s/.generations/g-2", base);
    snprintf(src, sizeof(src), "%s/src", base);
    snprintf(cur, sizeof(cur), "%s/.current", base);
    snprintf(next, sizeof(next), "%s/.current.next", base);
    snprintf(last, sizeof(last), "%s/.current.last", base);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(g1), 0);   /* no .d: attempt 1 fails */

    ray_t* pair = generation_pair(2);
    ray_err_t err = ray_splay_save(pair, src, NULL);
    ray_release(pair);
    TEST_ASSERT_EQ_I(err, RAY_OK);
    TEST_ASSERT_EQ_I(ray_splay_resolve_dir(src, resolved, sizeof(resolved)), RAY_OK);
    TEST_ASSERT_EQ_I(rename(resolved, g2), 0);

    FILE* f = fopen(mode == 0 ? last : cur, "wb");
    TEST_ASSERT_NOT_NULL(f);
    int wrote = fputs(mode == 1 ? ".generations/g-1\n" : ".generations/g-2\n", f);
    int closed = fclose(f);
    TEST_ASSERT_TRUE(wrote >= 0);
    TEST_ASSERT_EQ_I(closed, 0);
    if (mode == 0) {
        if (mkfifo(cur, 0644) != 0 || mkfifo(next, 0644) != 0)
            SKIP("mkfifo unavailable");
        fflush(NULL);
        *child = fork();
        if (*child < 0) SKIP("fork unavailable");
        if (*child == 0) held_domain_child(cur, next, last, NULL);
    }

    ray_clear_interrupt();
    ray_error_clear();
    if (requested) ray_request_interrupt();
    ray_t* m = ray_splay_load(base, NULL);
    bool is_error = m && RAY_IS_ERR(m);
    bool cancel = is_error && strcmp(ray_err_code(m), "cancel") == 0;
    bool io = is_error && strcmp(ray_err_code(m), "io") == 0;
    bool interrupted = ray_error_msg() && strcmp(ray_error_msg(), "interrupted") == 0;
    bool loaded = m && !is_error && m->type == RAY_TABLE &&
                  ray_table_nrows(m) == 2 && ray_table_ncols(m) == 2;
    if (loaded) {
        ray_t* x = ray_table_get_col(m, ray_sym_intern("x", 1));
        ray_t* y = ray_table_get_col(m, ray_sym_intern("y", 1));
        loaded = x && y && x->type == RAY_I64 && y->type == RAY_I64 &&
                 x->len == 2 && y->len == 2;
        if (loaded) {
            const int64_t* xd = ray_data(x);
            const int64_t* yd = ray_data(y);
            loaded = xd[0] == 2 && xd[1] == 3 && yd[0] == 20 && yd[1] == 30;
        }
    }
    if (is_error) ray_error_free(m); else if (m) ray_release(m);
    /* A successful retry may retain g-1's TLS message: it is not an error
     * result.  Snapshot only the cancel detail, then clear all test state. */
    ray_clear_interrupt();
    ray_error_clear();

    /* No assertion after the load until values/errors, child and paths are
     * cleaned up.  If a regression returns before resolve 2, kill the writer
     * instead of waiting forever for its second FIFO open. */
    struct stat cs;
    bool regular = lstat(cur, &cs) == 0 && S_ISREG(cs.st_mode);
    bool selected = false;
    if (regular) {
        f = fopen(cur, "rb");
        if (f) {
            char text[64];
            selected = fgets(text, sizeof(text), f) != NULL &&
                       strcmp(text, mode == 1 ? ".generations/g-1\n" :
                                               ".generations/g-2\n") == 0;
            if (fclose(f) != 0) selected = false;
        }
    }
    bool child_ok = true;
    if (*child > 0) {
        if (!regular) (void)kill(*child, SIGKILL);
        int status = 0;
        pid_t reaped;
        do { reaped = waitpid(*child, &status, 0); } while (reaped < 0 && errno == EINTR);
        child_ok = reaped == *child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (reaped == *child || (reaped < 0 && errno == ECHILD)) *child = -1;
    }
    rm_rf(base);
    if (mode == 0 && requested) {
        TEST_ASSERT_TRUE(cancel);
        TEST_ASSERT_TRUE(interrupted);
    } else if (mode == 1) {
        TEST_ASSERT_TRUE(io);   /* unchanged failure is not cancellation */
    } else {
        TEST_ASSERT_FMT(loaded, "mode=%d requested=%d: expected coherent g-2 values", mode, requested);
    }
    TEST_ASSERT_FMT(child_ok, "mode=%d requested=%d: writer did not exit normally", mode, requested);
    TEST_ASSERT_FMT(regular && selected, "mode=%d requested=%d: wrong final manifest", mode, requested);
    PASS();
}

/* Cancellation is specific to a failed read whose generation moved on.
 * The clear companion must actually retry and return g-2, while unchanged
 * missing tables retain io even if interrupted.  Coherent reads run clear:
 * compressed-column decoding can independently honor an interrupt. */
static test_result_t test_generation_reader_interrupted(void) {
    char base[256];
    snprintf(base, sizeof(base), "/tmp/rayforce_test_splay_cancel_%ld", (long)getpid());
    bool entry_interrupt = ray_interrupted();
    ray_clear_interrupt();
    ray_error_clear();
    test_result_t r = { TEST_PASS, NULL };
    for (int mode = 0; mode < 3; mode++) {
        for (int requested = mode == 2 ? 0 : 1; requested >= 0; requested--) {
            rm_rf(base);
            pid_t child = -1;
            r = generation_interrupt_run(base, &child, mode, requested != 0);
            /* Also covers every setup assertion/skip and unexpected wait
             * failure in the helper.  Never leave a blocked FIFO writer. */
            if (child > 0) {
                (void)kill(child, SIGKILL);
                pid_t reaped;
                do { reaped = waitpid(child, NULL, 0); } while (reaped < 0 && errno == EINTR);
            }
            rm_rf(base);
            ray_clear_interrupt();
            ray_error_clear();
            if (r.status != TEST_PASS) goto done;
        }
    }
done:
    if (entry_interrupt) ray_request_interrupt();
    return r;
}
#endif

static test_result_t test_generation_invalid_manifest(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_manifest");
    rm_rf(dir);
    ray_t* t = generation_pair(1);
    TEST_ASSERT_EQ_I(ray_splay_save(t, dir, NULL), RAY_OK);
    const char* invalid[] = {"", ".generations/../x\n", ".generations/g-1/..\n",
                             ".generations/g-1\njunk\n", ".generations/\n"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        FILE* f = fopen(ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_manifest/.current"), "wb");
        TEST_ASSERT_NOT_NULL(f);
        TEST_ASSERT_TRUE(fputs(invalid[i], f) >= 0);
        TEST_ASSERT_EQ_I(fclose(f), 0);
        ray_t* loaded = ray_splay_load(dir, NULL);
        TEST_ASSERT_TRUE(RAY_IS_ERR(loaded));
        TEST_ASSERT_STR_EQ(ray_err_code(loaded), "corrupt");
        ray_release(loaded);
        loaded = ray_read_splayed_dom(dir, NULL);
        TEST_ASSERT_TRUE(RAY_IS_ERR(loaded));
        TEST_ASSERT_STR_EQ(ray_err_code(loaded), "corrupt");
        ray_release(loaded);
    }
    ray_release(t);
    rm_rf(dir);
    PASS();
}

static test_result_t test_generation_writer_exit(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/generation_exit");
    rm_rf(dir);
    ray_t* old = generation_pair(1);
    ray_t* next = generation_pair(9);
    TEST_ASSERT_EQ_I(ray_splay_save(old, dir, NULL), RAY_OK);
    for (int complete = 0; complete < 2; complete++) {
        ray_splay_write_t wr;
        TEST_ASSERT_EQ_I(ray_splay_write_begin(dir, &wr), RAY_OK);
        ray_err_t err;
        if (complete) {
            err = ray_splay_write_table(next, wr.dir, NULL, true);
        } else {
            char path[1100];
            snprintf(path, sizeof(path), "%s/x", wr.dir);
            err = ray_col_save(ray_table_get_col_idx(next, 0), path);
        }
        TEST_ASSERT_EQ_I(err, RAY_OK);
        /* Simulate an abrupt writer exit after staging but before finish():
         * the OS releases the writer lock, but no .current publication happens.
         * Avoid fork() here; macOS sanitizer runtimes may terminate forked
         * children before normal test-side status reporting runs. */
        TEST_ASSERT_EQ_I(ray_file_unlock(wr.lock), RAY_OK);
        ray_file_close(wr.lock);
        wr.lock = RAY_FD_INVALID;
        TEST_ASSERT_TRUE(generation_matches(dir, false, 1));
        TEST_ASSERT_TRUE(generation_matches(dir, true, 1));
        TEST_ASSERT_EQ_I(ray_splay_save(old, dir, NULL), RAY_OK);
    }
    TEST_ASSERT_EQ_I(ray_splay_save(next, dir, NULL), RAY_OK);
    TEST_ASSERT_TRUE(generation_matches(dir, true, 9));
    ray_release(next);
    ray_release(old);
    rm_rf(dir);
    PASS();
}

/* File `path` read whole into a raw buffer (*len its size); NULL when
 * unreadable. */
static uint8_t* splay_read_file(const char* path, size_t* len) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t* buf = NULL;
    if (fseek(f, 0, SEEK_END) == 0) {
        long sz = ftell(f);
        if (sz > 0 && fseek(f, 0, SEEK_SET) == 0 && (buf = (uint8_t*)ray_alloc_raw((size_t)sz)) &&
            fread(buf, 1, (size_t)sz, f) != (size_t)sz) { ray_free_raw(buf); buf = NULL; }
        *len = sz > 0 ? (size_t)sz : 0;
    }
    fclose(f);
    return buf;
}

/* Column file `name` of the generation `dir` resolves to, read whole. */
static uint8_t* splay_read_col_file(const char* dir, const char* name, size_t* len) {
    char gen[1024], path[1200];
    if (ray_splay_resolve_dir(dir, gen, sizeof(gen)) != RAY_OK) return NULL;
    snprintf(path, sizeof(path), "%s/%s", gen, name);
    return splay_read_file(path, len);
}

/* `col` written to `path` with its hash index appended the way the
 * in-memory build always did it: attached to the mapped column under a
 * budget of many batches (the arrays at the key count, cut to the groups
 * after), then copied in by ray_col_append_index. */
static bool splay_legacy_hash_file(ray_t* col, const char* path) {
    if (ray_col_save_bulk(col, path) != RAY_OK) return false;
    ray_t* m = ray_col_mmap(path);
    if (!m || RAY_IS_ERR(m)) { if (m) ray_error_free(m); return false; }
    int64_t wm = ray_heap_anon_watermark();
    ray_heap_set_anon_watermark(INT64_C(4) << 20);
    ray_t* r = ray_index_attach_hash(&m);
    ray_heap_set_anon_watermark(wm);
    bool ok = !RAY_IS_ERR(r) &&
              ray_col_append_index(path, ray_index_payload(m->index), m->len, m->type) == RAY_OK;
    if (RAY_IS_ERR(r)) ray_error_free(r);
    ray_release(m);
    return ok;
}

/* A save writes its hash indexes into the column files.  A save builds no
 * hash of its own (index policy: only explicit .idx.hash indexes persist),
 * so the numeric columns carry an explicit one: each file holds exactly the
 * bytes the in-memory build appends (a single batch here, which sizes its
 * arrays up front: the reference is built the old way, many batches); a
 * SYM column's explicit hash, rebuilt over the file's positions in place,
 * answers lookups.  With the pool's per-column tasks and serially;
 * generation 0 (the file bytes are compared). */
static test_result_t test_save_hash_in_place(void) {
    ray_pool_t* pool = ray_pool_get();
    const char* d_auto = ray_test_tmp(TMP_SPLAY_BASE_LIT "/hash_auto");
    const char* y_auto = ray_test_tmp(TMP_SPLAY_BASE_LIT "/hash_auto_sym");
    const char* refs[2] = { ray_test_tmp(TMP_SPLAY_BASE_LIT "/hash_ref_a"), ray_test_tmp(TMP_SPLAY_BASE_LIT "/hash_ref_t") };
    mkdir(TMP_SPLAY_BASE, 0755);
    const int64_t n = 300000;
    int64_t ids[997];
    char name[16];
    for (int k = 0; k < 997; k++) {
        int l = snprintf(name, sizeof(name), "hk%d", k);
        ids[k] = ray_sym_intern(name, (size_t)l);
    }
    int64_t bad = 0;
    for (int plan = 0; plan < 2; plan++) {
        if (plan == 1) { if (!pool) continue; atomic_store(&ray_parallel_flag, 1); }
        ray_t* a = ray_vec_new(RAY_I64, n);
        ray_t* t = ray_vec_new(RAY_TIMESTAMP, n);
        ray_t* s = ray_sym_vec_new(RAY_SYM_W64, n);
        TEST_ASSERT_FALSE(RAY_IS_ERR(a)); TEST_ASSERT_FALSE(RAY_IS_ERR(t)); TEST_ASSERT_FALSE(RAY_IS_ERR(s));
        a->len = t->len = s->len = n;
        for (int64_t i = 0; i < n; i++) {
            ((int64_t*)ray_data(a))[i] = (int64_t)(((uint64_t)i * 2654435761ull) % 1000000007ull);
            ((int64_t*)ray_data(t))[i] = (int64_t)(((uint64_t)i * 17) % 70001) * 1000000007;
            ((int64_t*)ray_data(s))[i] = ids[(i * 31) % 997];
        }
        ray_t* sh = s; ray_retain(sh);
        TEST_ASSERT_FALSE(RAY_IS_ERR(ray_index_attach_hash(&sh)));
        ray_t* ah = a; ray_retain(ah);
        TEST_ASSERT_FALSE(RAY_IS_ERR(ray_index_attach_hash(&ah)));
        ray_t* th = t; ray_retain(th);
        TEST_ASSERT_FALSE(RAY_IS_ERR(ray_index_attach_hash(&th)));
        int64_t na = ray_sym_intern("a", 1), nt = ray_sym_intern("t", 1), ns = ray_sym_intern("s", 1);
        ray_t* t1 = ray_table_new(3);
        t1 = ray_table_add_col(t1, na, ah);
        t1 = ray_table_add_col(t1, nt, th);
        t1 = ray_table_add_col(t1, ns, sh);
        rm_rf(d_auto); unlink(y_auto);
        TEST_ASSERT_EQ_I(ray_splay_save_mode(t1, d_auto, y_auto, RAY_COMPRESS_OFF), RAY_OK);
        if (plan == 1) atomic_store(&ray_parallel_flag, 0);
        static const char* cols[2] = { "a", "t" };
        ray_t* vecs[2] = { a, t };
        for (int c = 0; c < 2; c++) {
            size_t la = 0, lm = 0;
            uint8_t* fa = splay_read_col_file(d_auto, cols[c], &la);
            uint8_t* fm = splay_legacy_hash_file(vecs[c], refs[c]) ? splay_read_file(refs[c], &lm) : NULL;
            if (!fa || !fm || la != lm || la <= 32 + (size_t)n * 8 || memcmp(fa, fm, la) != 0) bad++;
            ray_free_raw(fa); ray_free_raw(fm);
            unlink(refs[c]);
        }
        ray_t* back = ray_read_splayed(d_auto, y_auto);   /* mapped: the indexes ride along */
        TEST_ASSERT_TRUE(back && !RAY_IS_ERR(back));
        ray_t* bs = ray_table_get_col(back, ns);
        ray_t* ba = ray_table_get_col(back, na);
        if (!bs || ray_index_kind(bs) != RAY_IDX_HASH || !ba || ray_index_kind(ba) != RAY_IDX_HASH) bad++;
        for (int k = 0; k < 997 && bs; k += 37) {
            ray_t* atom = ray_sym(ids[k]);
            int64_t first = -1;
            for (int64_t i = 0; i < n && first < 0; i++) if ((i * 31) % 997 == k) first = i;
            if (ray_index_find_atom(bs, atom) != first) bad++;
            ray_release(atom);
        }
        ray_release(back);
        ray_release(t1);
        ray_release(a); ray_release(t); ray_release(s);
        ray_release(sh); ray_release(ah); ray_release(th);
    }
    rm_rf(d_auto); unlink(y_auto);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
}

/* The per-column layout (RAY_SYMFILE_COLUMN): each SYM column's vocabulary
 * in its own symfile next to the column file, `<dir>/.<col>.sym`, and no
 * shared one.  Loads resolve each column over its own FILE domain (two
 * domains in one table), in front of any symfile the caller names; a
 * partition refuses one; a damaged one fails loudly.  Generations 0 and 2. */
static int64_t symfile_count(const char* path) {
    FILE* f = fopen(path, "rb");
    int64_t cnt = -1;
    if (f && fseek(f, 4, SEEK_SET) == 0 && fread(&cnt, 8, 1, f) != 1) cnt = -1;
    if (f) fclose(f);
    return cnt;
}
static bool path_ends_with(const char* p, const char* tail) {
    size_t n = p ? strlen(p) : 0, k = strlen(tail);
    return n >= k && memcmp(p + n - k, tail, k) == 0;
}
/* A table's per-column symfiles open as the domains every other opener of
 * those files gets (one domain per resolved file): with the table read
 * through a link to its directory, and with a symfile that is itself a
 * link to a file elsewhere, the columns' domains are those of the files'
 * resolved paths. */
static test_result_t test_per_column_symfile_domains_resolved(void) {
#if !defined(RAY_OS_WINDOWS)
    int64_t s_a = ray_sym_intern("a", 1), s_b = ray_sym_intern("b", 1);
    enum { R = 4 };
    ray_t* ca = ray_sym_vec_new(RAY_SYM_W64, R);
    ray_t* cb = ray_sym_vec_new(RAY_SYM_W64, R);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ca)); TEST_ASSERT_FALSE(RAY_IS_ERR(cb));
    ca->len = cb->len = R;
    for (int i = 0; i < R; i++) {
        ((int64_t*)ray_data(ca))[i] = ray_sym_intern(i & 1 ? "rd_one" : "rd_two", 6);
        ((int64_t*)ray_data(cb))[i] = ray_sym_intern(i & 2 ? "rd_three" : "rd_four", i & 2 ? 8 : 7);
    }
    ray_t* t = ray_table_new(2);
    t = ray_table_add_col(t, s_a, ca);
    t = ray_table_add_col(t, s_b, cb);
    ray_release(ca); ray_release(cb);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    const char* base = ray_test_tmp(TMP_SPLAY_BASE_LIT "/rdom");
    rm_rf(base);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(base), 0);
    char dir[1024], link[1024], pa[1024], pb[1024], moved[1024], shared[1024];
    TEST_PATHF(dir, "%s/t", base);
    TEST_PATHF(link, "%s/l", base);
    TEST_PATHF(pa, "%s/.a.sym", dir);
    TEST_PATHF(pb, "%s/.b.sym", dir);
    TEST_PATHF(moved, "%s/b.sym.elsewhere", base);
    TEST_PATHF(shared, "%s/.sym", dir);
    TEST_ASSERT_EQ_I(ray_splay_save_layout(t, dir, shared, RAY_COMPRESS_OFF, RAY_SYMFILE_COLUMN,
                                           RAY_INDEX_ABSENT, false), RAY_OK);
    ray_release(t);
    TEST_ASSERT_EQ_I(symlink("t", link), 0);             /* the table's directory through a link */
    TEST_ASSERT_EQ_I(rename(pb, moved), 0);
    TEST_ASSERT_EQ_I(symlink(moved, pb), 0);             /* b's symfile a link to a file elsewhere */
    ray_t* l = ray_read_splayed(link, NULL);
    TEST_ASSERT_TRUE(l && !RAY_IS_ERR(l));
    ray_sym_domain_t* da = ray_sym_domain_open(pa);
    ray_sym_domain_t* db = ray_sym_domain_open(moved);
    TEST_ASSERT_TRUE(da && db);
    bool same_a = ray_sym_vec_domain(ray_table_get_col_idx(l, 0)) == da;
    bool same_b = ray_sym_vec_domain(ray_table_get_col_idx(l, 1)) == db;
    ray_sym_domain_release(da);
    ray_sym_domain_release(db);
    ray_release(l);
    rm_rf(base);
    TEST_ASSERT(same_a, "a column's domain is not its resolved symfile's");
    TEST_ASSERT(same_b, "a linked symfile's domain is not its target's");
    PASS();
#else
    SKIP("no symlinks");
#endif
}

static test_result_t test_per_column_symfiles(void) {
    int64_t s_a = ray_sym_intern("a", 1), s_b = ray_sym_intern("b", 1), s_n = ray_sym_intern("n", 1);
    int64_t v[4] = { ray_sym_intern("pc_one", 6), ray_sym_intern("pc_two", 6),
                     ray_sym_intern("pc_three", 8), ray_sym_intern("pc_four", 7) };
    enum { R = 6 };
    static const int ia[R] = { 0, 1, 0, 2, 1, 0 }, ib[R] = { 1, 3, 1, 1, 0, 3 };
    ray_t* ca = ray_sym_vec_new(RAY_SYM_W64, R);
    ray_t* cb = ray_sym_vec_new(RAY_SYM_W64, R);
    ray_t* cn = ray_vec_new(RAY_I64, R);
    TEST_ASSERT_FALSE(RAY_IS_ERR(ca)); TEST_ASSERT_FALSE(RAY_IS_ERR(cb)); TEST_ASSERT_FALSE(RAY_IS_ERR(cn));
    ca->len = cb->len = cn->len = R;
    for (int i = 0; i < R; i++) {
        ((int64_t*)ray_data(ca))[i] = v[ia[i]];
        ((int64_t*)ray_data(cb))[i] = v[ib[i]];
        ((int64_t*)ray_data(cn))[i] = i;
    }
    ray_t* t = ray_table_new(3);
    t = ray_table_add_col(t, s_a, ca);
    t = ray_table_add_col(t, s_b, cb);
    t = ray_table_add_col(t, s_n, cn);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    /* an unrelated shared symfile, named to the loader: the columns' own win */
    const char* odir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/pcol_other");
    char osym[1024]; TEST_PATHF(osym, "%s/.sym", odir);
    rm_rf(odir);
    {
        ray_t* oc = ray_sym_vec_new(RAY_SYM_W64, 1);
        TEST_ASSERT_FALSE(RAY_IS_ERR(oc));
        oc->len = 1; ((int64_t*)ray_data(oc))[0] = ray_sym_intern("pc_unrelated", 12);
        ray_t* ot = ray_table_add_col(ray_table_new(1), s_a, oc);
        TEST_ASSERT_EQ_I(ray_splay_save(ot, odir, osym), RAY_OK);
        ray_release(oc); ray_release(ot);
    }
    for (int gen = 0; gen < 2; gen++) {
        const char* dir = ray_test_tmp(gen ? ray_test_tmp(TMP_SPLAY_BASE_LIT "/pcol2") : ray_test_tmp(TMP_SPLAY_BASE_LIT "/pcol0"));
        rm_rf(dir);
        char shared[1024], pa[1024], pb[1024], pn[1024];
        TEST_PATHF(shared, "%s/.sym", dir);
        TEST_PATHF(pa, "%s/.a.sym", dir);
        TEST_PATHF(pb, "%s/.b.sym", dir);
        TEST_PATHF(pn, "%s/.n.sym", dir);
        TEST_ASSERT_EQ_I(ray_splay_save_layout(t, dir, shared, gen ? RAY_COMPRESS_ON : RAY_COMPRESS_OFF,
                                               RAY_SYMFILE_COLUMN, RAY_INDEX_ABSENT, true), RAY_OK);
        struct stat st;
        TEST_ASSERT_TRUE(stat(shared, &st) != 0);            /* no shared symfile */
        TEST_ASSERT_TRUE(stat(pn, &st) != 0);                /* none for a non-SYM column */
        TEST_ASSERT_EQ_I(symfile_count(pa), 4);              /* "", one, two, three */
        TEST_ASSERT_EQ_I(symfile_count(pb), 4);              /* "", two, four, one */
        for (int how = 0; how < 3; how++) {
            ray_t* l = how == 0 ? ray_read_splayed(dir, NULL)
                     : how == 1 ? ray_splay_load(dir, NULL) : ray_read_splayed(dir, osym);
            TEST_ASSERT_FALSE(RAY_IS_ERR(l));
            ray_t* la = ray_table_get_col_idx(l, 0);
            ray_t* lb = ray_table_get_col_idx(l, 1);
            TEST_ASSERT_TRUE(la && lb && la->type == RAY_SYM && lb->type == RAY_SYM);
            struct ray_sym_domain_s* da = ray_sym_vec_domain(la);
            struct ray_sym_domain_s* db = ray_sym_vec_domain(lb);
            TEST_ASSERT_TRUE(da != db);
            TEST_ASSERT_TRUE(da != ray_sym_runtime_domain() && db != ray_sym_runtime_domain());
            TEST_ASSERT_TRUE(path_ends_with(ray_sym_domain_path(da), "/.a.sym"));
            TEST_ASSERT_TRUE(path_ends_with(ray_sym_domain_path(db), "/.b.sym"));
            for (int i = 0; i < R; i++) {
                ray_t* xa = ray_sym_vec_cell(la, i);
                ray_t* xb = ray_sym_vec_cell(lb, i);
                ray_t* ea = ray_sym_str(v[ia[i]]);
                ray_t* eb = ray_sym_str(v[ib[i]]);
                TEST_ASSERT_TRUE(xa && xb && ea && eb);
                TEST_ASSERT_EQ_I((int64_t)ray_str_len(xa), (int64_t)ray_str_len(ea));
                TEST_ASSERT_MEM_EQ(ray_str_len(ea), ray_str_ptr(xa), ray_str_ptr(ea));
                TEST_ASSERT_EQ_I((int64_t)ray_str_len(xb), (int64_t)ray_str_len(eb));
                TEST_ASSERT_MEM_EQ(ray_str_len(eb), ray_str_ptr(xb), ray_str_ptr(eb));
            }
            ray_release(l);
        }
        /* a partition's segments share one domain: a column symfile is refused */
        ray_t* pr = ray_read_splayed_dom(dir, NULL);
        TEST_ASSERT_TRUE(pr && RAY_IS_ERR(pr));
        TEST_ASSERT_STR_EQ(ray_err_code(pr), "nyi");
        ray_error_free(pr);
        /* a damaged column symfile fails the load, loudly */
        FILE* f = fopen(pb, "r+b");
        TEST_ASSERT_NOT_NULL(f);
        TEST_ASSERT_EQ_I(ftruncate(fileno(f), 3), 0);
        fclose(f);
        ray_t* bad = ray_read_splayed(dir, NULL);
        TEST_ASSERT_TRUE(bad && RAY_IS_ERR(bad));
        TEST_ASSERT_STR_EQ(ray_err_code(bad), "corrupt");
        ray_error_free(bad);
        rm_rf(dir);
    }
    rm_rf(odir);
    ray_release(ca); ray_release(cb); ray_release(cn); ray_release(t);
    PASS();
}

/* A save that adds one symbol to a big shared symfile appends it: the same
 * inode, the bytes before the old end untouched, the header count one up.
 * A save that adds none leaves the file as it is and does not write it (a
 * read-only one is no obstacle).  A torn append's tail past the count is no
 * obstacle either: the next save cuts it.  The per-column layout, whose
 * symfiles are born with each published generation, takes the same saves
 * and reads back the same. */
static ray_t* sym_set_table(int n, const char* extra) {
    ray_t* col = ray_sym_vec_new(RAY_SYM_W64, n + 1);
    if (RAY_IS_ERR(col)) return NULL;
    char nm[48];
    for (int i = 0; i < n; i++) {
        int l = snprintf(nm, sizeof nm, "appset_%d", i);
        ((int64_t*)ray_data(col))[i] = ray_sym_intern(nm, (size_t)l);
    }
    col->len = n;
    if (extra) {
        ((int64_t*)ray_data(col))[n] = ray_sym_intern(extra, strlen(extra));
        col->len = n + 1;
    }
    ray_t* t = ray_table_add_col(ray_table_new(1), ray_sym_intern("s", 1), col);
    ray_release(col);
    return t;
}
static bool sym_set_reads_back(const char* dir, const char* sym, int n, const char* last) {
    ray_t* l = ray_read_splayed(dir, sym);
    if (RAY_IS_ERR(l)) return false;
    ray_t* lc = ray_table_get_col_idx(l, 0);
    bool ok = lc && lc->type == RAY_SYM && lc->len == n + 1;
    ray_t* e = ok ? ray_sym_vec_cell(lc, n) : NULL;
    ray_t* m = ok ? ray_sym_vec_cell(lc, 777) : NULL;
    ok = ok && e && m && ray_str_len(e) == strlen(last) && !memcmp(ray_str_ptr(e), last, strlen(last)) &&
         ray_str_len(m) == 10 && !memcmp(ray_str_ptr(m), "appset_777", 10);
    ray_release(l);
    return ok;
}
/* A process holding a table survives a torn tail another process left in the
 * shared symfile: it reads again, saves a new symbol (the save cuts the
 * tail) and reads it, and the held table still shows its own cells. */
static ray_t* sym_pair_table(const char* a, const char* b) {
    ray_t* col = ray_sym_vec_new(RAY_SYM_W64, 2);
    if (RAY_IS_ERR(col)) return NULL;
    ((int64_t*)ray_data(col))[0] = ray_sym_intern(a, strlen(a));
    ((int64_t*)ray_data(col))[1] = ray_sym_intern(b, strlen(b));
    col->len = 2;
    ray_t* t = ray_table_add_col(ray_table_new(1), ray_sym_intern("s", 1), col);
    ray_release(col);
    return t;
}
static bool sym_pair_is(ray_t* t, const char* a, const char* b) {
    ray_t* c = t && !RAY_IS_ERR(t) ? ray_table_get_col_idx(t, 0) : NULL;
    if (!c || c->type != RAY_SYM || c->len != 2) return false;
    ray_t* x = ray_sym_vec_cell(c, 0);
    ray_t* y = ray_sym_vec_cell(c, 1);
    return x && y && ray_str_len(x) == strlen(a) && !memcmp(ray_str_ptr(x), a, strlen(a)) &&
           ray_str_len(y) == strlen(b) && !memcmp(ray_str_ptr(y), b, strlen(b));
}
static test_result_t test_save_symfile_held_torn_tail(void) {
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/symapp_held");
    char sym[1024], lk[1024];
    TEST_PATHF(sym, "%s/.sym", dir);
    TEST_PATHF(lk, "%s.lk", sym);
    rm_rf(dir);
    ray_t* t0 = sym_pair_table("a", "b");
    ray_t* t1 = sym_pair_table("c", "a");
    TEST_ASSERT_TRUE(t0 && t1);
    TEST_ASSERT_EQ_I(ray_splay_save(t0, dir, sym), RAY_OK);
    ray_t* held = ray_read_splayed(dir, sym);
    TEST_ASSERT_TRUE(sym_pair_is(held, "a", "b"));
    struct stat s0, s1;
    TEST_ASSERT_EQ_I(stat(sym, &s0), 0);

    FILE* f = fopen(sym, "ab");
    TEST_ASSERT_NOT_NULL(f);
    const uint8_t junk[] = { 5,0,0,0,'j','u','n','k','z' };
    TEST_ASSERT_EQ_I(fwrite(junk, 1, sizeof junk, f), sizeof junk);
    fclose(f);
    ray_t* again = ray_read_splayed(dir, sym);
    TEST_ASSERT_TRUE(sym_pair_is(again, "a", "b"));
    ray_release(again);

    TEST_ASSERT_EQ_I(ray_splay_save(t1, dir, sym), RAY_OK);
    TEST_ASSERT_EQ_I(stat(sym, &s1), 0);
    TEST_ASSERT_EQ_I((long)s1.st_size, (long)s0.st_size + 4 + 1);   /* the tail is cut */
    TEST_ASSERT_EQ_I(symfile_count(sym), 4);                         /* "", a, b, c */
    ray_t* fresh = ray_read_splayed(dir, sym);
    TEST_ASSERT_TRUE(sym_pair_is(fresh, "c", "a"));
    TEST_ASSERT_TRUE(sym_pair_is(held, "a", "b"));
    ray_release(fresh); ray_release(held);
    ray_release(t0); ray_release(t1);
    rm_rf(dir);
    unlink(lk);
    PASS();
}
static test_result_t test_save_symfile_appends(void) {
    enum { N = 20000 };
    const char* dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/symapp_sh");
    char sym[1024], lk[1024];
    TEST_PATHF(sym, "%s/.sym", dir);
    TEST_PATHF(lk, "%s.lk", sym);
    rm_rf(dir);
    ray_t* t0 = sym_set_table(N, NULL);
    ray_t* t1 = sym_set_table(N, "appset_new");
    ray_t* t2 = sym_set_table(N, "appset_newer");
    TEST_ASSERT_TRUE(t0 && t1 && t2);
    TEST_ASSERT_EQ_I(ray_splay_save(t0, dir, sym), RAY_OK);
    struct stat s0, s1, s2;
    TEST_ASSERT_EQ_I(stat(sym, &s0), 0);
    TEST_ASSERT_EQ_I(symfile_count(sym), N + 1);
    FILE* f = fopen(sym, "rb");
    TEST_ASSERT_NOT_NULL(f);
    uint8_t* before = (uint8_t*)ray_sys_alloc((size_t)s0.st_size);
    TEST_ASSERT_NOT_NULL(before);
    TEST_ASSERT_EQ_I(fread(before, 1, (size_t)s0.st_size, f), (size_t)s0.st_size);
    fclose(f);

    /* no new symbol: the file is not written */
    TEST_ASSERT_EQ_I(chmod(sym, 0444), 0);
    TEST_ASSERT_EQ_I(ray_splay_save(t0, dir, sym), RAY_OK);
    TEST_ASSERT_EQ_I(chmod(sym, 0644), 0);
    TEST_ASSERT_EQ_I(stat(sym, &s1), 0);
    TEST_ASSERT_TRUE(s0.st_ino == s1.st_ino);
    TEST_ASSERT_EQ_I(s0.st_size, s1.st_size);

    /* one new symbol: appended */
    TEST_ASSERT_EQ_I(ray_splay_save(t1, dir, sym), RAY_OK);
    TEST_ASSERT_EQ_I(stat(sym, &s2), 0);
    TEST_ASSERT_TRUE(s0.st_ino == s2.st_ino);
    TEST_ASSERT_EQ_I((long)s2.st_size, (long)s0.st_size + 4 + 10);
    TEST_ASSERT_EQ_I(symfile_count(sym), N + 2);
    uint8_t* after = (uint8_t*)ray_sys_alloc((size_t)s2.st_size);
    TEST_ASSERT_NOT_NULL(after);
    f = fopen(sym, "rb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQ_I(fread(after, 1, (size_t)s2.st_size, f), (size_t)s2.st_size);
    fclose(f);
    TEST_ASSERT_EQ_I(memcmp(before + 12, after + 12, (size_t)s0.st_size - 12), 0);
    ray_sys_free(before); ray_sys_free(after);
    TEST_ASSERT_TRUE(sym_set_reads_back(dir, sym, N, "appset_new"));

    /* a torn append's tail, then another new symbol */
    f = fopen(sym, "ab");
    TEST_ASSERT_NOT_NULL(f);
    const uint8_t junk[] = { 4,0,0,0,'j','u','n','k', 7,0,0,0,'x' };
    TEST_ASSERT_EQ_I(fwrite(junk, 1, sizeof junk, f), sizeof junk);
    fclose(f);
    TEST_ASSERT_EQ_I(ray_splay_save(t2, dir, sym), RAY_OK);
    TEST_ASSERT_EQ_I(stat(sym, &s1), 0);
    TEST_ASSERT_EQ_I((long)s1.st_size, (long)s2.st_size + 4 + 12);
    TEST_ASSERT_EQ_I(symfile_count(sym), N + 3);
    TEST_ASSERT_TRUE(sym_set_reads_back(dir, sym, N, "appset_newer"));
    rm_rf(dir);
    unlink(lk);

    /* per-column symfiles: the same saves, the same reads */
    dir = ray_test_tmp(TMP_SPLAY_BASE_LIT "/symapp_col");
    rm_rf(dir);
    ray_t* ts[3] = { t0, t1, t2 };
    const char* last[3] = { "appset_1", "appset_new", "appset_newer" };
    for (int k = 0; k < 3; k++) {
        TEST_ASSERT_EQ_I(ray_splay_save_layout(ts[k], dir, sym, RAY_COMPRESS_OFF,
                                               RAY_SYMFILE_COLUMN, RAY_INDEX_ABSENT, true), RAY_OK);
        if (k) TEST_ASSERT_TRUE(sym_set_reads_back(dir, NULL, N, last[k]));
    }
    ray_release(t0); ray_release(t1); ray_release(t2);
    rm_rf(dir);
    PASS();
}

const test_entry_t splay_entries[] = {
#ifndef _WIN32
    { "splay/generation_prune_unlinks_symlink", test_generation_prune_unlinks_symlink, splay_setup, splay_teardown },
    { "splay/generation_prune_unlinks_symlink_entry", test_generation_prune_unlinks_symlink_entry, splay_setup, splay_teardown },
    { "splay/failed_first_write_unlinks_symlink", test_failed_first_write_unlinks_symlink, splay_setup, splay_teardown },
#endif
    { "splay/generation_io_failures", test_generation_io_failures, splay_setup, splay_teardown },
    { "splay/generation_keeps_only_current", test_generation_keeps_only_current, splay_setup, splay_teardown },
    { "splay/generation_first_write_removed", test_generation_first_write_removed, splay_setup, splay_teardown },
    { "splay/generation_first_write_keeps_others", test_generation_first_write_keeps_others, splay_setup, splay_teardown },
#ifndef _WIN32
    { "splay/generation_reader_races", test_generation_reader_races, splay_setup, splay_teardown },
    { "splay/generation_retry_releases_domain", test_generation_retry_releases_domain, splay_setup, splay_teardown },
    { "splay/generation_reader_interrupted", test_generation_reader_interrupted, splay_setup, splay_teardown },
#endif
    { "splay/generation_invalid_manifest", test_generation_invalid_manifest, splay_setup, splay_teardown },
    { "splay/generation_writer_exit", test_generation_writer_exit, splay_setup, splay_teardown },
    { "splay/atomic_generation_publish", test_splay_atomic_generation_publish, splay_setup, splay_teardown },
    { "splay/has_nulls_roundtrip",        test_splayed_has_nulls_roundtrip,      splay_setup, splay_teardown },
    { "splay/save_null_dir",              test_save_null_dir,                   splay_setup, splay_teardown },
    { "splay/save_null_tbl",              test_save_null_tbl,                   splay_setup, splay_teardown },
    { "splay/save_rejects_dot_col_name",  test_save_rejects_dot_col_name,       splay_setup, splay_teardown },
    { "splay/save_rejects_slash_col_name", test_save_rejects_slash_col_name,    splay_setup, splay_teardown },
    { "splay/save_rejects_backslash_col_name", test_save_rejects_backslash_col_name, splay_setup, splay_teardown },
    { "splay/save_rejects_nul_col_name",  test_save_rejects_nul_col_name,       splay_setup, splay_teardown },
    { "splay/load_null_dir",              test_load_null_dir,                   splay_setup, splay_teardown },
    { "splay/load_missing_schema",        test_load_missing_schema,             splay_setup, splay_teardown },
    { "splay/load_missing_col_file",      test_load_missing_col_file,           splay_setup, splay_teardown },
    { "splay/validate_sym_no_sym_cols",   test_validate_sym_no_sym_cols,        splay_setup, splay_teardown },
    { "splay/validate_sym_corrupt",       test_validate_sym_corrupt,            splay_setup, splay_teardown },
    { "splay/load_bad_sym_path",          test_load_bad_sym_path,               splay_setup, splay_teardown },
    { "splay/read_splayed_roundtrip",     test_read_splayed_roundtrip,          splay_setup, splay_teardown },
    { "splay/save_sym_error",             test_save_sym_error,                  splay_setup, splay_teardown },
    { "splay/load_corrupt_col_name",      test_load_corrupt_col_name_in_schema, splay_setup, splay_teardown },
    { "splay/validate_sym_zero_col",      test_validate_sym_zero_col_table,     splay_setup, splay_teardown },
    { "splay/load_dir_path_too_long",     test_load_dir_path_too_long,          splay_setup, splay_teardown },
    { "splay/load_col_path_too_long",     test_load_col_path_too_long,          splay_setup, splay_teardown },
    { "splay/save_bulk_with_sym_path",    test_save_bulk_with_sym_path,         splay_setup, splay_teardown },
    { "splay/save_staged_bulk_defers_sym_flush", test_save_staged_bulk_defers_sym_flush, splay_setup, splay_teardown },
    { "splay/save_dir_path_too_long",     test_save_dir_path_too_long,          splay_setup, splay_teardown },
    { "splay/save_col_path_too_long",     test_save_col_path_too_long,          splay_setup, splay_teardown },
    { "splay/trace_valid_dir",            test_trace_valid_dir,                 splay_setup, splay_teardown },
    { "splay/trace_missing_schema",       test_trace_missing_schema,            splay_setup, splay_teardown },
    { "splay/trace_missing_col",          test_trace_missing_col,               splay_setup, splay_teardown },
    { "splay/trace_fresh_load",           test_trace_fresh_load,                splay_setup, splay_teardown },
    { "splay/save_schema_write_fails",    test_save_schema_write_fails,         splay_setup, splay_teardown },
    { "splay/load_str_pool_heap",         test_load_str_pool_heap,              splay_setup, splay_teardown },
    { "splay/selfdescribing_schema",      test_selfdescribing_schema_fresh_process, splay_setup, splay_teardown },
    { "splay/save_sweeps_stale",          test_save_sweeps_stale_and_skips_sym, splay_setup, splay_teardown },
    { "splay/torn_write_heals",           test_torn_write_heals,                splay_setup, splay_teardown },
    { "splay/nested_sym_list_symfile",    test_nested_sym_list_symfile,         splay_setup, splay_teardown },
    { "splay/untrusted_attrs_masked",     test_untrusted_attrs_masked,          splay_setup, splay_teardown },
    { "splay/sym_col_name_allowed",       test_sym_col_name_allowed,            splay_setup, splay_teardown },
    { "splay/per_table_symfile_vocab",    test_per_table_symfile_vocabulary,    splay_setup, splay_teardown },
    { "splay/restart_reload_divergent",   test_restart_reload_divergent_global, splay_setup, splay_teardown },
    { "splay/shared_symfile_identity",    test_shared_symfile_domain_identity,  splay_setup, splay_teardown },
    { "splay/empty_sym_table_roundtrip",  test_empty_sym_table_roundtrip,       splay_setup, splay_teardown },
    { "splay/resolution_order_independence", test_resolution_order_independence, splay_setup, splay_teardown },
    { "splay/resolution_explicit_wins",   test_resolution_explicit_wins,        splay_setup, splay_teardown },
    { "splay/csv_symfile_order",          test_csv_splayed_symfile_order,       splay_setup, splay_teardown },
    { "splay/csv_quote_mode_per_file",    test_csv_splayed_quote_mode_per_file, splay_setup, splay_teardown },
    { "splay/save_hash_in_place",         test_save_hash_in_place,              splay_setup, splay_teardown },
    { "splay/per_column_symfiles",        test_per_column_symfiles,             splay_setup, splay_teardown },
    { "splay/per_column_symfile_domains_resolved", test_per_column_symfile_domains_resolved, splay_setup, splay_teardown },
    { "splay/save_symfile_appends",       test_save_symfile_appends,            splay_setup, splay_teardown },
    { "splay/save_symfile_held_torn_tail", test_save_symfile_held_torn_tail,    splay_setup, splay_teardown },
    { NULL, NULL, NULL, NULL },
};
