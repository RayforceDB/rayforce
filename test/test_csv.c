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

#if !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L  /* setenv / unsetenv */
#endif
#include "test.h"
#include "table/table.h"
#include <rayforce.h>
#include <rayforce.h>
#include "mem/heap.h"
#include "core/qstats.h"
#include "io/csv.h"
#include "store/splay.h"
#include "table/sym.h"
#include "ops/idxop.h"
#include "core/runtime.h"
#include "core/pool.h"      /* the cancelled column finish needs the pool */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

static char tmp_csv_path[64];
static const char* tmp_csv(void) {
    if (!tmp_csv_path[0])
        snprintf(tmp_csv_path, sizeof(tmp_csv_path),
                 "/tmp/rayforce_test_%d.csv", (int)getpid());
    return tmp_csv_path;
}
#define TMP_CSV tmp_csv()

static test_result_t test_csv_roundtrip_i64(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t vals[] = {10, 20, 30};
    ray_t* vec = ray_vec_from_raw(RAY_I64, vals, 3);
    int64_t name = ray_sym_intern("x", 1);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, name, vec);
    ray_release(vec);

    ray_err_t err = ray_write_csv(tbl, TMP_CSV);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(loaded->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 3);
    TEST_ASSERT_EQ_I(ray_table_ncols(loaded), 1);

    /* Verify actual data values survived the roundtrip */
    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_NOT_NULL(col);
    int64_t* loaded_data = (int64_t*)ray_data(col);
    TEST_ASSERT_EQ_I(loaded_data[0], 10);
    TEST_ASSERT_EQ_I(loaded_data[1], 20);
    TEST_ASSERT_EQ_I(loaded_data[2], 30);

    ray_release(loaded);
    ray_release(tbl);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_roundtrip_f64(void) {
    ray_heap_init();
    (void)ray_sym_init();

    double vals[] = {1.5, 2.5, 3.5};
    ray_t* vec = ray_vec_from_raw(RAY_F64, vals, 3);
    int64_t name = ray_sym_intern("price", 5);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, name, vec);
    ray_release(vec);

    ray_err_t err = ray_write_csv(tbl, TMP_CSV);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(loaded->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 3);

    /* Verify F64 values survived the roundtrip */
    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_NOT_NULL(col);
    TEST_ASSERT_EQ_I(col->type, RAY_F64);
    double* loaded_data = (double*)ray_data(col);
    TEST_ASSERT_EQ_F(loaded_data[0], 1.5, 1e-6);
    TEST_ASSERT_EQ_F(loaded_data[1], 2.5, 1e-6);
    TEST_ASSERT_EQ_F(loaded_data[2], 3.5, 1e-6);

    ray_release(loaded);
    ray_release(tbl);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_roundtrip_f32(void) {
    ray_heap_init();
    (void)ray_sym_init();

    float vals[] = {41.87f, -0.125f, 0.0f};
    ray_t* vec = ray_vec_from_raw(RAY_F32, vals, 3);
    int64_t name = ray_sym_intern("price", 5);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, name, vec);
    ray_release(vec);

    ray_err_t err = ray_write_csv(tbl, TMP_CSV);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    int8_t schema[] = {RAY_F32};
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, ',', true, schema, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 3);

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_NOT_NULL(col);
    TEST_ASSERT_EQ_I(col->type, RAY_F32);
    float* loaded_data = (float*)ray_data(col);
    TEST_ASSERT_EQ_F(loaded_data[0], vals[0], 1e-6);
    TEST_ASSERT_EQ_F(loaded_data[1], vals[1], 1e-6);
    TEST_ASSERT_EQ_F(loaded_data[2], vals[2], 1e-6);

    ray_release(loaded);
    ray_release(tbl);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_multi_column(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t ids[] = {1, 2, 3};
    double vals[] = {10.5, 20.5, 30.5};
    ray_t* id_v = ray_vec_from_raw(RAY_I64, ids, 3);
    ray_t* val_v = ray_vec_from_raw(RAY_F64, vals, 3);
    int64_t n_id = ray_sym_intern("id", 2);
    int64_t n_val = ray_sym_intern("val", 3);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, n_id, id_v);
    tbl = ray_table_add_col(tbl, n_val, val_v);
    ray_release(id_v);
    ray_release(val_v);

    ray_err_t err = ray_write_csv(tbl, TMP_CSV);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_ncols(loaded), 2);
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 3);

    /* Verify both columns' data values */
    ray_t* id_col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_NOT_NULL(id_col);
    int64_t* id_data = (int64_t*)ray_data(id_col);
    TEST_ASSERT_EQ_I(id_data[0], 1);
    TEST_ASSERT_EQ_I(id_data[1], 2);
    TEST_ASSERT_EQ_I(id_data[2], 3);
    ray_t* val_col = ray_table_get_col_idx(loaded, 1);
    TEST_ASSERT_NOT_NULL(val_col);
    double* val_data = (double*)ray_data(val_col);
    TEST_ASSERT_EQ_F(val_data[0], 10.5, 1e-6);
    TEST_ASSERT_EQ_F(val_data[1], 20.5, 1e-6);
    TEST_ASSERT_EQ_F(val_data[2], 30.5, 1e-6);

    ray_release(loaded);
    ray_release(tbl);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_empty_table(void) {
    ray_heap_init();
    (void)ray_sym_init();

    ray_t* tbl = ray_table_new(0);
    ray_err_t err = ray_write_csv(tbl, TMP_CSV);
    /* Empty table (0 cols) should return RAY_ERR_TYPE */
    TEST_ASSERT_EQ_I(err, RAY_ERR_TYPE);

    ray_release(tbl);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_null_i64(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "x\n10\n\n30\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 3);

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_NOT_NULL(col);

    TEST_ASSERT_FALSE(ray_vec_is_null(col, 0));
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(col))[0], 10);

    /* Empty I64 cell must report null and carry NULL_I64 in the slot. */
    TEST_ASSERT_TRUE(ray_vec_is_null(col, 1));
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(col))[1], NULL_I64);

    TEST_ASSERT_FALSE(ray_vec_is_null(col, 2));
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(col))[2], 30);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_null_i64_unparseable(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "x\n10\nN/A\n30\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 0));
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(col))[0], 10);

    /* Unparseable I64 cell must report null and carry NULL_I64 in the slot. */
    TEST_ASSERT_TRUE(ray_vec_is_null(col, 1));
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(col))[1], NULL_I64);

    TEST_ASSERT_FALSE(ray_vec_is_null(col, 2));
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(col))[2], 30);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_null_f64(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "x\n1.5\n\n3.5\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 0));
    TEST_ASSERT_EQ_F(((double*)ray_data(col))[0], 1.5, 1e-6);

    /* Empty F64 cell must report null and carry NaN in the slot. */
    TEST_ASSERT_TRUE(ray_vec_is_null(col, 1));
    double slot1 = ((double*)ray_data(col))[1];
    TEST_ASSERT_TRUE(slot1 != slot1);            /* NaN check */

    TEST_ASSERT_FALSE(ray_vec_is_null(col, 2));
    TEST_ASSERT_EQ_F(((double*)ray_data(col))[2], 3.5, 1e-6);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Empty I16 cell must report null and carry NULL_I16 in the slot. */
static test_result_t test_csv_null_i16(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "x\n10\n\n30\n");
    fclose(f);

    int8_t schema[1] = { RAY_I16 };
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, 0, true, schema, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_I16);
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 0));
    TEST_ASSERT_EQ_I(((int16_t*)ray_data(col))[0], 10);

    TEST_ASSERT_TRUE(ray_vec_is_null(col, 1));
    TEST_ASSERT_EQ_I(((int16_t*)ray_data(col))[1], NULL_I16);

    TEST_ASSERT_FALSE(ray_vec_is_null(col, 2));
    TEST_ASSERT_EQ_I(((int16_t*)ray_data(col))[2], 30);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Empty I32 cell must report null and carry NULL_I32 in the slot. */
static test_result_t test_csv_null_i32(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "x\n10\n\n30\n");
    fclose(f);

    int8_t schema[1] = { RAY_I32 };
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, 0, true, schema, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_I32);
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 0));
    TEST_ASSERT_EQ_I(((int32_t*)ray_data(col))[0], 10);

    TEST_ASSERT_TRUE(ray_vec_is_null(col, 1));
    TEST_ASSERT_EQ_I(((int32_t*)ray_data(col))[1], NULL_I32);

    TEST_ASSERT_FALSE(ray_vec_is_null(col, 2));
    TEST_ASSERT_EQ_I(((int32_t*)ray_data(col))[2], 30);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Empty DATE cell must report null and carry NULL_I32 in the slot. */
static test_result_t test_csv_null_date(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "d\n2025-01-02\n\n2026-12-31\n");
    fclose(f);

    int8_t schema[1] = { RAY_DATE };
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, 0, true, schema, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_DATE);
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 0));

    TEST_ASSERT_TRUE(ray_vec_is_null(col, 1));
    TEST_ASSERT_EQ_I(((int32_t*)ray_data(col))[1], NULL_I32);

    TEST_ASSERT_FALSE(ray_vec_is_null(col, 2));

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Empty TIME cell must report null and carry NULL_I32 in the slot. */
static test_result_t test_csv_null_time(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "t\n12:34:56\n\n23:59:59\n");
    fclose(f);

    int8_t schema[1] = { RAY_TIME };
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, 0, true, schema, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_TIME);
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 0));

    TEST_ASSERT_TRUE(ray_vec_is_null(col, 1));
    TEST_ASSERT_EQ_I(((int32_t*)ray_data(col))[1], NULL_I32);

    TEST_ASSERT_FALSE(ray_vec_is_null(col, 2));

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Empty TIMESTAMP cell must report null and carry NULL_I64 in the slot. */
static test_result_t test_csv_null_timestamp(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "ts\n2025-01-02T03:04:05\n\n2026-12-31T23:59:59\n");
    fclose(f);

    int8_t schema[1] = { RAY_TIMESTAMP };
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, 0, true, schema, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_TIMESTAMP);
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 0));

    TEST_ASSERT_TRUE(ray_vec_is_null(col, 1));
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(col))[1], NULL_I64);

    TEST_ASSERT_FALSE(ray_vec_is_null(col, 2));

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_null_bool(void) {
    /* BOOL is non-nullable.  Empty cells materialize as `false`, not
     * as a null — the BOOL column has no HAS_NULLS attribute. */
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "flag\ntrue\n\nfalse\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 0));
    TEST_ASSERT_EQ_I((int)((uint8_t*)ray_data(col))[0], 1);
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 1));         /* empty → false */
    TEST_ASSERT_EQ_I((int)((uint8_t*)ray_data(col))[1], 0);
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 2));
    TEST_ASSERT_EQ_I((int)((uint8_t*)ray_data(col))[2], 0);
    TEST_ASSERT_FALSE(col->attrs & RAY_ATTR_HAS_NULLS);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_null_sym(void) {
    /* CSV format conflates "empty field" and "missing field" — both
     * appear as a zero-length cell.  Empty SYM is the canonical null. */
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "name\nalice\n\nbob\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 0));
    TEST_ASSERT_TRUE(ray_vec_is_null(col, 1));   /* empty → canonical SYM null */
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 2));

    /* Row 1's SYM ID resolves to a zero-length string — the empty SYM.
     * The CSV loader narrows SYM columns to W8/W16/W32 based on max ID,
     * so use ray_read_sym instead of a fixed-width cast. */
    int64_t id1 = ray_read_sym(ray_data(col), 1, col->type, col->attrs);
    ray_t* s = ray_sym_str(id1);
    TEST_ASSERT_FALSE(s == NULL);
    TEST_ASSERT_EQ_I((int64_t)ray_str_len(s), 0);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_no_nulls_no_null_bitmap(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "x\n10\n20\n30\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    /* No nulls → HAS_NULLS flag should be stripped */
    TEST_ASSERT_FALSE(col->attrs & RAY_ATTR_HAS_NULLS);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_null_mixed_columns(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "id,val,name\n1,1.5,alice\n,2.5,\n3,,bob\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 3);
    TEST_ASSERT_EQ_I(ray_table_ncols(loaded), 3);

    ray_t* id_col = ray_table_get_col_idx(loaded, 0);
    ray_t* val_col = ray_table_get_col_idx(loaded, 1);
    ray_t* name_col = ray_table_get_col_idx(loaded, 2);

    /* id column: 1, NULL, 3 */
    TEST_ASSERT_FALSE(ray_vec_is_null(id_col, 0));
    TEST_ASSERT_TRUE(ray_vec_is_null(id_col, 1));
    TEST_ASSERT_FALSE(ray_vec_is_null(id_col, 2));

    /* val column: 1.5, 2.5, NULL */
    TEST_ASSERT_FALSE(ray_vec_is_null(val_col, 0));
    TEST_ASSERT_FALSE(ray_vec_is_null(val_col, 1));
    TEST_ASSERT_TRUE(ray_vec_is_null(val_col, 2));

    /* name column: alice, canonical empty/null SYM, bob. */
    TEST_ASSERT_FALSE(ray_vec_is_null(name_col, 0));
    TEST_ASSERT_TRUE(ray_vec_is_null(name_col, 1));
    TEST_ASSERT_FALSE(ray_vec_is_null(name_col, 2));

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Explicit RAY_STR schema must yield a RAY_STR vector, not a sym column.
 * Regression: csv loader used to funnel all string-parsed columns through
 * the sym intern table, silently corrupting RAY_STR-typed outputs. */
static test_result_t test_csv_explicit_str_schema(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    /* Mix inline (<=12B), pooled (>12B), empty/null, and a short */
    fprintf(f, "id,note\n"
               "1,hi\n"
               "2,this-is-a-long-string-over-12-bytes\n"
               "3,\n"
               "4,tiny\n");
    fclose(f);

    int8_t schema[2] = { RAY_I64, RAY_STR };
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, 0, true, schema, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 4);

    ray_t* note = ray_table_get_col_idx(loaded, 1);
    TEST_ASSERT_EQ_I(note->type, RAY_STR);

    size_t l;
    const char* s;
    s = ray_str_vec_get(note, 0, &l);
    TEST_ASSERT_EQ_I((int)l, 2);
    TEST_ASSERT_MEM_EQ(2, s, "hi");
    s = ray_str_vec_get(note, 1, &l);
    TEST_ASSERT_EQ_I((int)l, 35);
    TEST_ASSERT_MEM_EQ(35, s, "this-is-a-long-string-over-12-bytes");
    /* A blank CSV field is the canonical empty/null STR. */
    TEST_ASSERT_TRUE(ray_vec_is_null(note, 2));
    s = ray_str_vec_get(note, 2, &l);
    TEST_ASSERT_EQ_I((int)l, 0);
    s = ray_str_vec_get(note, 3, &l);
    TEST_ASSERT_EQ_I((int)l, 4);
    TEST_ASSERT_MEM_EQ(4, s, "tiny");

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Round-trip for strings containing commas, quotes, and newlines.
 * Regression test: escaped fields (with "") were stored as pointers into
 * a stack-local esc_buf that died before csv_fill_str_cols could read them,
 * causing use-after-return. */
static test_result_t test_csv_escaped_str_roundtrip(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* Write a CSV with fields that require quoting/escaping */
    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "s\n"
               "\"he,llo\"\n"
               "\"wo\"\"rld\"\n"
               "plain\n"
               "\"line1\nline2\"\n");
    fclose(f);

    /* Read back as RAY_STR */
    int8_t schema[1] = { RAY_STR };
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, 0, true, schema, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 4);

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_STR);

    size_t l;
    const char* s;

    s = ray_str_vec_get(col, 0, &l);
    TEST_ASSERT_EQ_I((int)l, 6);
    TEST_ASSERT_MEM_EQ(6, s, "he,llo");

    s = ray_str_vec_get(col, 1, &l);
    TEST_ASSERT_EQ_I((int)l, 6);
    TEST_ASSERT_MEM_EQ(6, s, "wo\"rld");

    s = ray_str_vec_get(col, 2, &l);
    TEST_ASSERT_EQ_I((int)l, 5);
    TEST_ASSERT_MEM_EQ(5, s, "plain");

    s = ray_str_vec_get(col, 3, &l);
    TEST_ASSERT_EQ_I((int)l, 11);
    TEST_ASSERT_MEM_EQ(11, s, "line1\nline2");

    /* Write it back out and verify byte-identical CSV */
    const char* tmp2 = ray_test_tmp("/tmp/rayforce_test_esc2.csv");
    ray_err_t err = ray_write_csv(loaded, tmp2);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Re-read and compare */
    ray_t* loaded2 = ray_read_csv_opts(tmp2, 0, true, schema, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded2));
    ray_t* col2 = ray_table_get_col_idx(loaded2, 0);
    for (int64_t r = 0; r < 4; r++) {
        size_t l1, l2;
        const char* s1 = ray_str_vec_get(col, r, &l1);
        const char* s2 = ray_str_vec_get(col2, r, &l2);
        TEST_ASSERT_EQ_I((int)l1, (int)l2);
        TEST_ASSERT_MEM_EQ(l1, s1, s2);
    }

    ray_release(loaded2);
    unlink(tmp2);
    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Regression: GUID columns used to fall through the schema map to the SYM
 * pipeline, so a round-trip through CSV produced a column filled with sym
 * IDs reinterpreted as 16-byte GUIDs (see flips.rfl example).  After the
 * dedicated CSV_TYPE_GUID path, a written GUID must read back identically. */
static test_result_t test_csv_guid_roundtrip(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* 4 deterministic 16-byte GUIDs, written canonical 8-4-4-4-12 form. */
    uint8_t guids[4][16];
    for (int r = 0; r < 4; r++)
        for (int b = 0; b < 16; b++)
            guids[r][b] = (uint8_t)(0x10 + r * 16 + b);

    ray_t* vec = ray_vec_from_raw(RAY_GUID, guids, 4);
    int64_t name = ray_sym_intern("g", 1);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, name, vec);
    ray_release(vec);

    ray_err_t err = ray_write_csv(tbl, TMP_CSV);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    int8_t schema[1] = { RAY_GUID };
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, 0, true, schema, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 4);

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_GUID);
    const uint8_t* d = (const uint8_t*)ray_data(col);
    for (int r = 0; r < 4; r++) {
        for (int b = 0; b < 16; b++) {
            TEST_ASSERT_FMT(d[r * 16 + b] == guids[r][b],
                "row %d byte %d: got 0x%02x, want 0x%02x",
                r, b, d[r * 16 + b], guids[r][b]);
        }
    }

    ray_release(loaded);
    ray_release(tbl);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ------------------------------------------------------------------
 * Coverage extension tests (pass-7+): exercise type-specific parse
 * paths, error returns, header inference, and write-side branches
 * to lift csv.c above 80% line coverage.
 * ------------------------------------------------------------------ */

/* Date-only inference path (exactly 10 chars, YYYY-MM-DD). */
static test_result_t test_csv_infer_date(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "d\n2025-01-02\n2026-12-31\n2000-03-15\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_DATE);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Time-only inference path: HH:MM:SS plus optional fraction. */
static test_result_t test_csv_infer_time(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "t\n12:34:56\n00:00:00\n23:59:59.123\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_TIME);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Timestamp inference (YYYY-MM-DD{T| }HH:MM:SS). DATE+TIMESTAMP -> TIMESTAMP. */
static test_result_t test_csv_infer_timestamp_promotion(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* Mix of full timestamps with both 'T' and ' ' separators, plus a
     * date-only sentinel that should be promoted to TIMESTAMP. */
    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "ts\n2025-01-02T03:04:05\n2025-06-07 08:09:10.123456\n2024-12-31\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_TIMESTAMP);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Bool inference path (pure true/false rows -> RAY_BOOL). */
static test_result_t test_csv_infer_bool(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "b\ntrue\nfalse\nTRUE\nFALSE\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_BOOL);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* F64 inference via NaN, Inf, exponential, signed-inf literals. */
static test_result_t test_csv_infer_f64_specials(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "v\n1.0\n2e10\n-3.5E-2\nnan\nInf\n+inf\n-INF\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_F64);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Null-sentinel forms recognised by detect_type: N/A, NA, null, None, ".". */
static test_result_t test_csv_infer_null_sentinels(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* Sentinel rows alternating with i64 values; column should infer I64. */
    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "x\n10\nN/A\nNA\nnull\nNULL\nNone\nnone\nn/a\nna\n.\n42\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_I64);
    /* Most rows should be null. */
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 0));   /* 10 */
    TEST_ASSERT_TRUE(ray_vec_is_null(col, 1));    /* N/A */
    TEST_ASSERT_TRUE(ray_vec_is_null(col, 9));    /* . */
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 10));  /* 42 */

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Promotion: I64 + F64 -> F64; BOOL + I64 -> I64. */
static test_result_t test_csv_infer_promotions(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "n,b\n1,true\n2,0\n3.5,1\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_t* n = ray_table_get_col_idx(loaded, 0);
    ray_t* b = ray_table_get_col_idx(loaded, 1);
    TEST_ASSERT_EQ_I(n->type, RAY_F64);   /* I64 + F64 -> F64 */
    TEST_ASSERT_EQ_I(b->type, RAY_I64);   /* BOOL + I64 -> I64 */

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Tab-delimiter auto-detection (more tabs than commas in header). */
static test_result_t test_csv_tab_delimiter(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "a\tb\tc\n1\t2\t3\n4\t5\t6\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_ncols(loaded), 3);
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 2);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* header=false path: synthetic V1, V2, ... names. */
static test_result_t test_csv_no_header(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "10,20\n30,40\n50,60\n");
    fclose(f);

    ray_t* loaded = ray_read_csv_opts(TMP_CSV, ',', false, NULL, 0);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_ncols(loaded), 2);
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 3);
    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_I64);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Read of a non-existent path returns an error. */
static test_result_t test_csv_read_missing_file(void) {
    ray_heap_init();
    (void)ray_sym_init();

    ray_t* loaded = ray_read_csv(ray_test_tmp("/tmp/__rf_csv_does_not_exist_xyz__.csv"));
    TEST_ASSERT_TRUE(RAY_IS_ERR(loaded));

    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ray_write_csv to an unwritable path returns RAY_ERR_IO. */
static test_result_t test_csv_write_bad_path(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t vals[] = {1, 2};
    ray_t* vec = ray_vec_from_raw(RAY_I64, vals, 2);
    int64_t nm = ray_sym_intern("x", 1);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, nm, vec);
    ray_release(vec);

    /* Directory that doesn't exist -> fopen of tmp_path fails. */
    ray_err_t err = ray_write_csv(tbl, ray_test_tmp("/tmp/__nonexistent_dir__/out.csv"));
    TEST_ASSERT_EQ_I(err, RAY_ERR_IO);

    /* NULL table / empty path -> RAY_ERR_TYPE. */
    TEST_ASSERT_EQ_I(ray_write_csv(NULL, TMP_CSV), RAY_ERR_TYPE);
    TEST_ASSERT_EQ_I(ray_write_csv(tbl, ""),       RAY_ERR_TYPE);

    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Explicit schema with an invalid type code returns an error. */
static test_result_t test_csv_invalid_schema_type(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "x\n1\n2\n");
    fclose(f);

    int8_t bad[1] = { (int8_t)RAY_TABLE };  /* table not allowed as col type */
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, ',', true, bad, 1);
    TEST_ASSERT_TRUE(RAY_IS_ERR(loaded));

    int8_t bad2[1] = { 99 };  /* >= RAY_TYPE_COUNT */
    ray_t* loaded2 = ray_read_csv_opts(TMP_CSV, ',', true, bad2, 1);
    TEST_ASSERT_TRUE(RAY_IS_ERR(loaded2));

    /* Schema too short for ncols also errors out. */
    int8_t one_only[1] = { RAY_I64 };
    FILE* g = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(g != NULL);
    fprintf(g, "a,b\n1,2\n");
    fclose(g);
    ray_t* loaded3 = ray_read_csv_opts(TMP_CSV, ',', true, one_only, 1);
    TEST_ASSERT_TRUE(RAY_IS_ERR(loaded3));

    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* CRLF line endings are accepted and trailing \r stripped from last field. */
static test_result_t test_csv_crlf_line_endings(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "a,b\r\n1,2\r\n3,4\r\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 2);
    ray_t* b = ray_table_get_col_idx(loaded, 1);
    TEST_ASSERT_EQ_I(b->type, RAY_I64);
    int64_t* bd = (int64_t*)ray_data(b);
    TEST_ASSERT_EQ_I(bd[0], 2);
    TEST_ASSERT_EQ_I(bd[1], 4);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Truncated row (fewer fields than columns) -> remaining columns null. */
static test_result_t test_csv_truncated_row(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "a,b,c\n1,2,3\n4\n7,8,9\n");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 3);
    ray_t* b = ray_table_get_col_idx(loaded, 1);
    ray_t* c = ray_table_get_col_idx(loaded, 2);
    /* Row 1: only 'a' supplied -> b and c are null. */
    TEST_ASSERT_TRUE(ray_vec_is_null(b, 1));
    TEST_ASSERT_TRUE(ray_vec_is_null(c, 1));
    /* Other rows intact. */
    TEST_ASSERT_FALSE(ray_vec_is_null(b, 0));
    TEST_ASSERT_FALSE(ray_vec_is_null(c, 2));

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Roundtrip RAY_DATE / RAY_TIME / RAY_TIMESTAMP via write -> read. */
static test_result_t test_csv_roundtrip_date_time_ts(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* DATE: int32 days since 2000-01-01 */
    int32_t dates[3] = { 0, 366, 9000 };
    /* TIME: int32 ms since midnight; one with fractional, one negative. */
    int32_t times[3] = { 12 * 3600000, -3600000, 23 * 3600000 + 59 * 60000 + 59 * 1000 + 250 };
    /* TIMESTAMP: int64 ns since 2000-01-01. */
    int64_t tss[3] = { 0, 86400000000000LL, 86400000000000LL + 12345LL };

    ray_t* d_v  = ray_vec_from_raw(RAY_DATE, dates, 3);
    ray_t* t_v  = ray_vec_from_raw(RAY_TIME, times, 3);
    ray_t* ts_v = ray_vec_from_raw(RAY_TIMESTAMP, tss, 3);
    int64_t n_d  = ray_sym_intern("d",  1);
    int64_t n_t  = ray_sym_intern("t",  1);
    int64_t n_ts = ray_sym_intern("ts", 2);

    ray_t* tbl = ray_table_new(3);
    tbl = ray_table_add_col(tbl, n_d,  d_v);
    tbl = ray_table_add_col(tbl, n_t,  t_v);
    tbl = ray_table_add_col(tbl, n_ts, ts_v);
    ray_release(d_v); ray_release(t_v); ray_release(ts_v);

    ray_err_t werr = ray_write_csv(tbl, TMP_CSV);
    TEST_ASSERT_EQ_I(werr, RAY_OK);

    int8_t schema[3] = { RAY_DATE, RAY_TIME, RAY_TIMESTAMP };
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, ',', true, schema, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));

    ray_t* dc  = ray_table_get_col_idx(loaded, 0);
    ray_t* tc  = ray_table_get_col_idx(loaded, 1);
    ray_t* tsc = ray_table_get_col_idx(loaded, 2);
    TEST_ASSERT_EQ_I(dc->type,  RAY_DATE);
    TEST_ASSERT_EQ_I(tc->type,  RAY_TIME);
    TEST_ASSERT_EQ_I(tsc->type, RAY_TIMESTAMP);

    /* DATE values must round-trip exactly. */
    int32_t* d2 = (int32_t*)ray_data(dc);
    for (int i = 0; i < 3; i++) TEST_ASSERT_EQ_I(d2[i], dates[i]);

    /* All TIME values must round-trip exactly, including negative durations:
     * csv_write_time renders a signed ms-of-day as "-HH:MM:SS" / "HH:MM:SS"
     * with an unbounded hour field, and fast_time now parses that same shape
     * back (previously the signed cell was a known limitation, read as null). */
    int32_t* t2 = (int32_t*)ray_data(tc);
    TEST_ASSERT_EQ_I(t2[0], times[0]);
    TEST_ASSERT_FALSE(ray_vec_is_null(tc, 1));  /* negative time now round-trips */
    TEST_ASSERT_EQ_I(t2[1], times[1]);
    TEST_ASSERT_EQ_I(t2[2], times[2]);

    ray_release(loaded);
    ray_release(tbl);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Write-side: RAY_I32 / RAY_I16 / RAY_U8 / RAY_F64 (NaN, +inf, -inf). */
static test_result_t test_csv_write_int_widths_and_floats(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int32_t i32v[3] = { -1, 0, 100000 };
    int16_t i16v[3] = { -1, 0, 32000 };
    uint8_t u8v[3]  = { 0, 1, 255 };
    double  fv[3]   = { 0.0/0.0,  1.0/0.0, -1.0/0.0 };  /* nan, +inf, -inf */

    ray_t* a = ray_vec_from_raw(RAY_I32, i32v, 3);
    ray_t* b = ray_vec_from_raw(RAY_I16, i16v, 3);
    ray_t* c = ray_vec_from_raw(RAY_U8,  u8v,  3);
    ray_t* d = ray_vec_from_raw(RAY_F64, fv,   3);

    int64_t na = ray_sym_intern("a", 1);
    int64_t nb = ray_sym_intern("b", 1);
    int64_t nc = ray_sym_intern("c", 1);
    int64_t nd = ray_sym_intern("d", 1);

    ray_t* tbl = ray_table_new(4);
    tbl = ray_table_add_col(tbl, na, a);
    tbl = ray_table_add_col(tbl, nb, b);
    tbl = ray_table_add_col(tbl, nc, c);
    tbl = ray_table_add_col(tbl, nd, d);
    ray_release(a); ray_release(b); ray_release(c); ray_release(d);

    ray_err_t werr = ray_write_csv(tbl, TMP_CSV);
    TEST_ASSERT_EQ_I(werr, RAY_OK);

    /* Re-read; explicit F64 schema ensures the nan/inf strings parse. */
    int8_t schema[4] = { RAY_I64, RAY_I64, RAY_I64, RAY_F64 };
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, ',', true, schema, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 3);

    ray_release(loaded);
    ray_release(tbl);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Write-side null cells -> empty fields (csv_write_cell early return). */
static test_result_t test_csv_write_null_cells(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t vals[3] = { 10, 0, 30 };
    ray_t* vec = ray_vec_from_raw(RAY_I64, vals, 3);
    /* Mark middle cell null. */
    ray_vec_set_null(vec, 1, true);

    int64_t nm = ray_sym_intern("x", 1);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, nm, vec);
    ray_release(vec);

    ray_err_t err = ray_write_csv(tbl, TMP_CSV);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Read it back, verify nullness preserved. */
    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 0));
    TEST_ASSERT_TRUE(ray_vec_is_null(col, 1));
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 2));

    ray_release(loaded);
    ray_release(tbl);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Slice column on the write side: csv_col_info_init exercises the
 * slice branch (data_owner = parent, base_row = offset). */
static test_result_t test_csv_write_sliced_column(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t vals[5] = { 100, 200, 300, 400, 500 };
    ray_t* parent = ray_vec_from_raw(RAY_I64, vals, 5);
    ray_t* sl = ray_vec_slice(parent, 1, 3);   /* 200, 300, 400 */

    int64_t nm = ray_sym_intern("x", 1);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, nm, sl);
    ray_release(sl); ray_release(parent);

    ray_err_t err = ray_write_csv(tbl, TMP_CSV);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    int64_t* d = (int64_t*)ray_data(ray_table_get_col_idx(loaded, 0));
    TEST_ASSERT_EQ_I(d[0], 200);
    TEST_ASSERT_EQ_I(d[1], 300);
    TEST_ASSERT_EQ_I(d[2], 400);

    ray_release(loaded);
    ray_release(tbl);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Header field whose name itself needs quoting (contains a comma).
 * Exercises csv_write_str's quote/escape branch on the header row. */
static test_result_t test_csv_header_needs_quoting(void) {
    ray_heap_init();
    (void)ray_sym_init();

    /* Build a column whose intern'd name contains a comma + quote. */
    int64_t v[2] = { 1, 2 };
    ray_t* vec = ray_vec_from_raw(RAY_I64, v, 2);
    int64_t nm = ray_sym_intern("a,\"b", 4);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, nm, vec);
    ray_release(vec);

    ray_err_t err = ray_write_csv(tbl, TMP_CSV);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Round-trip: header name is treated as a sym; the parser will
     * unescape the quoted header field. We just assert the file
     * loads back with two rows. */
    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 2);

    ray_release(loaded);
    ray_release(tbl);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Force the parallel parse path: > 8192 rows triggers ray_pool_dispatch.
 * This covers csv_parse_fn (vs. the serial fallback already exercised). */
static test_result_t test_csv_parallel_parse(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "i,s\n");
    /* 9000 rows so n_rows > 8192. */
    for (int i = 0; i < 9000; i++)
        fprintf(f, "%d,row%d\n", i, i);
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 9000);
    ray_t* ic = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(ic->type, RAY_I64);
    int64_t* id = (int64_t*)ray_data(ic);
    TEST_ASSERT_EQ_I(id[0], 0);
    TEST_ASSERT_EQ_I(id[8999], 8999);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Symbol-column narrowing: a small distinct-value count should narrow
 * the underlying vector to RAY_SYM_W8 (uint8_t indices). */
static test_result_t test_csv_sym_narrowing(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "k\n");
    /* Only three distinct values across many rows. */
    for (int i = 0; i < 200; i++)
        fprintf(f, "%s\n", (i % 3 == 0) ? "alpha" : (i % 3 == 1) ? "beta" : "gamma");
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_SYM);
    /* Width is encoded in the lower 2 bits of attrs (RAY_SYM_W8 == 0). */
    TEST_ASSERT_EQ_I((int)(col->attrs & RAY_SYM_W_MASK), RAY_SYM_W8);
    TEST_ASSERT_FALSE(col->attrs & RAY_ATTR_HAS_NULLS);
    /* Just sanity: rows exist and aren't null. */
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 200);
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 0));
    TEST_ASSERT_FALSE(ray_vec_is_null(col, 199));

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Explicit narrow-int schema: regression for the parse_types map that
 * silently routed RAY_U8/RAY_I16/RAY_I32 to CSV_TYPE_STR.  In that
 * state csv_intern_strings would write 4-byte sym IDs into the smaller
 * column buffer, overflowing the heap for U8/I16 (eventual SIGSEGV in
 * later allocators) and producing sym IDs instead of integers for I32. */

static test_result_t test_csv_explicit_u8_schema(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "v\n");
    /* 10 000 rows ⇒ parallel parse path; values 0..255 cycling so the
     * truncated bytes fully exercise the U8 range. */
    const int N = 10000;
    for (int i = 0; i < N; i++) fprintf(f, "%d\n", (i + 1) % 256);
    fclose(f);

    int8_t schema[1] = { RAY_U8 };
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, 0, true, schema, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), N);

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_U8);
    const uint8_t* d = (const uint8_t*)ray_data(col);
    TEST_ASSERT_EQ_I((int)d[0], 1);
    TEST_ASSERT_EQ_I((int)d[N - 1], (int)((N) % 256));
    /* Spot-check a mid value to make sure we didn't get sym IDs. */
    TEST_ASSERT_EQ_I((int)d[100], (int)(101 % 256));
    /* No null sentinels expected; column must not advertise nulls. */
    TEST_ASSERT_FALSE(col->attrs & RAY_ATTR_HAS_NULLS);

    /* Sort it — without the fix this segfaults inside packed_radix_sort_run
     * on the corrupted heap. */
    ray_t* col_arg = col;
    uint8_t desc = 0, nf = 1;
    ray_t* idx = ray_sort_indices(&col_arg, &desc, &nf, 1, N);
    TEST_ASSERT_FALSE(RAY_IS_ERR(idx));
    ray_release(idx);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_explicit_i16_schema_with_nulls(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "v\n");
    const int N = 1500;
    for (int i = 0; i < N; i++) {
        if (i % 200 == 0) fprintf(f, "\n");          /* empty → null */
        else fprintf(f, "%d\n", (i % 17) - 8);       /* range -8..8 */
    }
    fclose(f);

    int8_t schema[1] = { RAY_I16 };
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, 0, true, schema, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), N);

    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_I16);
    TEST_ASSERT_TRUE(col->attrs & RAY_ATTR_HAS_NULLS);

    /* Every 200th row must be null, others must hold the parsed integer. */
    const int16_t* d = (const int16_t*)ray_data(col);
    int null_count = 0;
    for (int i = 0; i < N; i++) {
        if (i % 200 == 0) {
            TEST_ASSERT_TRUE(ray_vec_is_null(col, i));
            null_count++;
        } else {
            TEST_ASSERT_FALSE(ray_vec_is_null(col, i));
            TEST_ASSERT_EQ_I((int)d[i], (i % 17) - 8);
        }
    }
    TEST_ASSERT_EQ_I(null_count, (N + 199) / 200);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_explicit_i32_schema(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "v\n");
    const int N = 500;
    for (int i = 0; i < N; i++) fprintf(f, "%d\n", -100000 + i * 137);
    fclose(f);

    int8_t schema[1] = { RAY_I32 };
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, 0, true, schema, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_EQ_I(col->type, RAY_I32);

    /* Without the fix this column would hold sym IDs (1, 2, 3, …) instead
     * of the actual integers. */
    const int32_t* d = (const int32_t*)ray_data(col);
    for (int i = 0; i < N; i++)
        TEST_ASSERT_EQ_I((int)d[i], -100000 + i * 137);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_explicit_u8_schema_serial(void) {
    /* U8 is non-nullable.  Truncated rows still fill defaults (0), but
     * no null is set and HAS_NULLS is stripped post-parse.  Exercises
     * the serial parse path (n_rows ≤ 8192) plus the past-row-boundary
     * fill branch. */
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "a,b\n");
    /* 200 rows; second column missing on every 50th row → triggers
     * past-row-boundary fill in the parser. */
    for (int i = 0; i < 200; i++) {
        if (i % 50 == 0) fprintf(f, "%d\n", i);
        else fprintf(f, "%d,%d\n", i, i + 1);
    }
    fclose(f);

    int8_t schema[2] = { RAY_U8, RAY_U8 };
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, 0, true, schema, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 200);

    ray_t* a = ray_table_get_col_idx(loaded, 0);
    ray_t* b = ray_table_get_col_idx(loaded, 1);
    TEST_ASSERT_EQ_I(a->type, RAY_U8);
    TEST_ASSERT_EQ_I(b->type, RAY_U8);
    TEST_ASSERT_FALSE(b->attrs & RAY_ATTR_HAS_NULLS);

    const uint8_t* ad = (const uint8_t*)ray_data(a);
    const uint8_t* bd = (const uint8_t*)ray_data(b);
    for (int i = 0; i < 200; i++) {
        TEST_ASSERT_EQ_I((int)ad[i], i % 256);
        TEST_ASSERT_FALSE(ray_vec_is_null(b, i));
        int expected_b = (i % 50 == 0) ? 0 : ((i + 1) % 256);
        TEST_ASSERT_EQ_I((int)bd[i], expected_b);
    }

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_infer_high_cardinality_str(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fprintf(f, "payload\n");
    for (int i = 0; i < 100; i++)
        fprintf(f, "unique_payload_%03d\n", i);
    fclose(f);

    ray_t* loaded = ray_read_csv(TMP_CSV);
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    ray_t* col = ray_table_get_col_idx(loaded, 0);
    TEST_ASSERT_NOT_NULL(col);
    TEST_ASSERT_EQ_I(col->type, RAY_STR);
    TEST_ASSERT_EQ_I(ray_table_nrows(loaded), 100);

    ray_release(loaded);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_resolve_int_width(void) {
    /* non-nullable: floor is I16 (U8/BOOL intentionally excluded — render hex/bool) */
    TEST_ASSERT(csv_resolve_int_width(0, 1, false)        == CSV_TYPE_I16,  "[0,1] non-null -> I16 (not BOOL; integers stay decimal)");
    TEST_ASSERT(csv_resolve_int_width(0, 255, false)      == CSV_TYPE_I16,  "[0,255] non-null -> I16 (not U8; integers stay decimal)");
    TEST_ASSERT(csv_resolve_int_width(0, 256, false)      == CSV_TYPE_I16,  "[0,256] non-null -> I16");
    TEST_ASSERT(csv_resolve_int_width(-1, 52, false)      == CSV_TYPE_I16,  "[-1,52] non-null -> I16 (negative excludes U8)");
    TEST_ASSERT(csv_resolve_int_width(0, 131069, false)   == CSV_TYPE_I32,  "[0,131069] non-null -> I32");
    TEST_ASSERT(csv_resolve_int_width(0, 5000000000LL, false) == CSV_TYPE_I64, "[0,5e9] non-null -> I64");
    /* nullable: BOOL/U8 forbidden, sentinel (INT_MIN) excluded from data */
    TEST_ASSERT(csv_resolve_int_width(0, 52, true)        == CSV_TYPE_I16,  "[0,52] nullable -> I16 (NOT U8)");
    TEST_ASSERT(csv_resolve_int_width(0, 1, true)         == CSV_TYPE_I16,  "[0,1] nullable -> I16 (NOT BOOL)");
    TEST_ASSERT(csv_resolve_int_width(0, 70000, true)     == CSV_TYPE_I32,  "[0,70000] nullable -> I32");
    TEST_ASSERT(csv_resolve_int_width((int64_t)INT16_MIN, 5, true) == CSV_TYPE_I32, "min==sentinel -> widen to I32");
    TEST_ASSERT(csv_resolve_int_width((int64_t)INT32_MIN, 5, true) == CSV_TYPE_I64,
                "min==NULL_I32 sentinel -> widen to I64");
    /* edges */
    TEST_ASSERT(csv_resolve_int_width(INT64_MAX, INT64_MIN, false) == CSV_TYPE_I64, "min>max (empty/all-null) -> I64");
    PASS();
}

typedef struct {
    int calls;
    bool cancel_on_first;
    bool went_backwards;
    uint64_t last_done;
    uint64_t last_total;
} csv_progress_probe_t;

static void csv_progress_probe_cb(const ray_progress_t* p, void* user) {
    csv_progress_probe_t* probe = (csv_progress_probe_t*)user;
    if (p->final || p->rows_total == 0) return;
    if (probe->last_total != 0 &&
        p->rows_done * probe->last_total < probe->last_done * p->rows_total)
        probe->went_backwards = true;
    probe->last_done = p->rows_done;
    probe->last_total = p->rows_total;
    probe->calls++;
    if (probe->cancel_on_first && probe->calls == 1)
        ray_request_interrupt();
}

/* Cancellation must be observed while pool workers are inside the CSV row
 * loop, and cleanup must free the escaped copies the workers kept (#1890).
 * Sparse escaped fields exercise that cleanup without turning the fixture
 * into an allocation benchmark. */
static test_result_t test_csv_interrupt_mid_parse(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    TEST_ASSERT_NOT_NULL(f);
    fputs("id,payload\n", f);
    for (int i = 0; i < 200000; i++) {
        if ((i % 1000) == 0)
            fprintf(f, "%d,\"escaped \"\"value\"\" %d\"\n", i, i);
        else
            fprintf(f, "%d,payload_%06d\n", i, i);
    }
    fclose(f);

    csv_progress_probe_t probe = {.cancel_on_first = true};
    ray_progress_set_callback(csv_progress_probe_cb, &probe, 1, 1);
    ray_qstats_set_mode(RAY_QS_PROGRESS);
    int8_t schema[] = {RAY_I32, RAY_STR};
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, ',', true, schema, 2);
    bool got_cancel = loaded && RAY_IS_ERR(loaded) &&
                      strcmp(ray_err_code(loaded), "cancel") == 0;

    if (loaded) ray_release(loaded);
    ray_progress_end();
    ray_progress_set_callback(NULL, NULL, 0, 0);
    ray_qstats_set_mode(0);
    ray_clear_interrupt();
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();

    TEST_ASSERT_TRUE(probe.calls > 0);
    TEST_ASSERT_TRUE(got_cancel);
    PASS();
}

/* The row parser is followed by a two-task text finalizer.  That internal
 * dispatch must not replace n_rows progress with 0/2 and make the visible
 * percentage jump from complete back to 50%. */
static test_result_t test_csv_progress_never_goes_backwards(void) {
    ray_heap_init();
    (void)ray_sym_init();

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    TEST_ASSERT_NOT_NULL(f);
    fputs("payload,symbol\n", f);
    for (int i = 0; i < 100000; i++)
        fprintf(f, "long_payload_%06d_for_progress,unique_symbol_%06d\n", i, i);
    fclose(f);

    csv_progress_probe_t probe = {0};
    ray_progress_set_callback(csv_progress_probe_cb, &probe, 1, 1);
    ray_qstats_set_mode(RAY_QS_PROGRESS);
    int8_t schema[] = {RAY_STR, RAY_SYM};
    ray_t* loaded = ray_read_csv_opts(TMP_CSV, ',', true, schema, 2);
    bool read_ok = loaded && !RAY_IS_ERR(loaded);

    if (loaded) ray_release(loaded);
    ray_progress_end();
    ray_progress_set_callback(NULL, NULL, 0, 0);
    ray_qstats_set_mode(0);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();

    TEST_ASSERT_TRUE(read_ok);
    TEST_ASSERT_TRUE(probe.calls > 0);
    TEST_ASSERT_FALSE(probe.went_backwards);
    PASS();
}

/* --------------------------------------------------------------------------
 * Parallel row-offset scan — chunk-boundary stitching.
 *
 * build_row_offsets_par splits the file into chunks and reconciles quote
 * parity across them, so its entire risk surface is what a boundary lands in
 * the middle of: a quoted field carrying a newline, a "" escape run, or the
 * two bytes of a "\r\n".  A test build shrinks the chunking (see
 * CSV_SCAN_CHUNKS in csv.c) to RAY_POOL_INIT_TASKS chunks, which over these
 * ~20 KB fixtures puts a boundary every ~20 bytes — i.e. essentially every
 * position in the file is tried as a split point across the matrix.
 *
 * The oracle is exact and catches all three failure modes at once: every row
 * begins with its own index, so a dropped row, a duplicated row or a row
 * split in the wrong place all show up as either a wrong row count or a gap
 * in column 0.
 * -------------------------------------------------------------------------- */

static uint32_t bmx_rand(uint32_t* s) {   /* xorshift32, reproducible */
    uint32_t x = *s;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return (*s = x);
}

/* One randomized fixture + full verification.  `quoted` picks the state
 * machine under test: the quote-parity one, or the quote-free fast path
 * (whose terminator grammar differs — only '\n' ends a row and a following
 * '\r' is absorbed — so it gets its own terminator menu). */
static bool bmx_one_case(uint32_t* seed, bool quoted, int n_rows) {
    /* Hazards for the quoted machine.  Odd and even "" runs both appear, so
     * a boundary can land on either parity inside a run. */
    static const char* const q_fields[] = {
        "\"a\nb\"", "\"a\r\nb\"", "\"a\rb\"", "\"x\"\"y\"",
        "\"x\"\"\"\"y\"", "\"\"\"\"", "\"p,q\"", "\"\"",
        "\"pad0123456789abcdef\"", "plain", "", "\"z\nz\r\nz\rz\"",
    };
    static const char* const p_fields[] = {
        "plain", "", "abc", "pad0123456789", "0", "-12", "long_field_value",
    };
    static const char* const q_terms[] = { "\n", "\r\n", "\r" };
    static const char* const p_terms[] = { "\n", "\n\r" };

    FILE* f = fopen(TMP_CSV, "wb");
    if (!f) return false;
    fputs("i,a,b\n", f);
    for (int r = 0; r < n_rows; r++) {
        const char* a;
        const char* b;
        const char* t;
        if (quoted) {
            a = q_fields[bmx_rand(seed) % (sizeof(q_fields) / sizeof(*q_fields))];
            b = q_fields[bmx_rand(seed) % (sizeof(q_fields) / sizeof(*q_fields))];
            t = q_terms[bmx_rand(seed) % (sizeof(q_terms) / sizeof(*q_terms))];
        } else {
            a = p_fields[bmx_rand(seed) % (sizeof(p_fields) / sizeof(*p_fields))];
            b = p_fields[bmx_rand(seed) % (sizeof(p_fields) / sizeof(*p_fields))];
            t = p_terms[bmx_rand(seed) % (sizeof(p_terms) / sizeof(*p_terms))];
        }
        fprintf(f, "%d,%s,%s%s", r, a, b, t);
    }
    fclose(f);

    int8_t schema[] = {RAY_I64, RAY_STR, RAY_STR};
    ray_t* t = ray_read_csv_opts(TMP_CSV, ',', true, schema, 3);
    bool ok = t && !RAY_IS_ERR(t) && t->type == RAY_TABLE &&
              ray_table_nrows(t) == n_rows;
    if (ok) {
        /* Column 0 must be exactly 0..n_rows-1: any mis-stitch either shifts
         * a row start into the middle of a field (index parses as null) or
         * changes how many rows there are. */
        const int64_t* idx = (const int64_t*)ray_data(ray_table_get_col_idx(t, 0));
        for (int r = 0; r < n_rows; r++)
            if (idx[r] != r) { ok = false; break; }
    }
    if (t) ray_release(t);
    unlink(TMP_CSV);
    return ok;
}

static test_result_t test_csv_scan_boundary_matrix(void) {
    ray_heap_init();
    (void)ray_sym_init();

    uint32_t seed = 0x9e3779b9u;
    bool ok = true;
    /* ~700 rows keeps each fixture around 20 KB — comfortably past the test
     * build's parallel-scan threshold, small enough that 120 of them cost a
     * fraction of a second even under ASan. */
    for (int i = 0; i < 60 && ok; i++) ok = bmx_one_case(&seed, true, 700);
    for (int i = 0; i < 60 && ok; i++) ok = bmx_one_case(&seed, false, 900);

    ray_sym_destroy();
    ray_heap_destroy();
    TEST_ASSERT_TRUE(ok);
    PASS();
}

/* --------------------------------------------------------------------------
 * SYM interning — id assignment order.
 *
 * The intern is parallelized as: per-column local dedupe (threads) -> serial
 * intern of only the distinct strings -> per-column code->id remap (threads).
 * That is only sound because it reproduces the id assignment of a plain
 * row-by-row walk, and a symbol's id IS its first-encounter order, so the
 * property to pin is: ids are allocated column by column (ascending), and
 * within a column row by row, first occurrence only.
 *
 * The fixture makes that order fully predictable and then reads the ids back
 * with ray_sym_find:
 *   col a  "a<k>" for k = 0..NA-1, cycling  -> first occurrences in k order
 *   col b  the same vocabulary REVERSED     -> must reuse col a's ids, not
 *                                              allocate new ones in b's order
 *   col c  "c<r>", one per row              -> allocated after all of a's
 *   col d  MIXED, cycling every 3 rows:
 *            r%3==0  "a<(7r) mod ND>"  already interned by col a
 *            r%3==1  "d<r/3>"          NEW, must be allocated in d's ROW
 *                                      order, after every id col c allocated
 *            r%3==2  ""                empty -> local code 0 -> empty sym id
 * col d is the case the whole argument leans on hardest: one column that both
 * reuses ids from an earlier column AND allocates its own, so a step that
 * replayed dictionaries in the wrong order, or that mixed up which entries
 * were new, would land visibly wrong ids.  Its empties also cover the code-0
 * remap, which is the one value step C does not read out of the dictionary.
 *
 * Path coverage in the one fixture: cols a, b, d are under the test build's
 * CSV_DEDUP_MAX_ENTS (8192) so they take the local-dictionary path; col c's
 * distinct count is over it so it takes the overflow fallback.  One expected
 * id sequence spans both.
 * -------------------------------------------------------------------------- */
static test_result_t test_csv_sym_id_order(void) {
    ray_heap_init();
    (void)ray_sym_init();

    const int NA = 5000;      /* col a distinct — under the dedupe ceiling */
    const int NROWS = 30000;  /* col c distinct — over it */
    /* col d: ND reused strings + ND new ones = 8000 distinct, still under the
     * ceiling.  ND divides into NA and 7 is coprime with it, so (7r) mod ND
     * scrambles the reuse order without ever naming a string col a missed. */
    const int ND = 4000;
    const int NDNEW = 4000;   /* "d0".."d3999", first seen at rows 1,4,7,... */

    FILE* f = fopen(TMP_CSV, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    TEST_ASSERT_NOT_NULL(f);
    fputs("a,b,c,d\n", f);
    for (int r = 0; r < NROWS; r++) {
        char d[32];
        switch (r % 3) {
            case 0:  snprintf(d, sizeof(d), "a%d", (7 * r) % ND); break;
            case 1:  snprintf(d, sizeof(d), "d%d", (r / 3) % NDNEW); break;
            default: d[0] = '\0'; break;      /* empty field */
        }
        fprintf(f, "a%d,a%d,c%d,%s\n", r % NA, NA - 1 - (r % NA), r, d);
    }
    fclose(f);

    int8_t schema[] = {RAY_SYM, RAY_SYM, RAY_SYM, RAY_SYM};
    ray_t* t = ray_read_csv_opts(TMP_CSV, ',', true, schema, 4);
    bool ok = t && !RAY_IS_ERR(t) && t->type == RAY_TABLE &&
              ray_table_nrows(t) == NROWS;

    char buf[32];
    int64_t a0 = -1;
    if (ok) {
        int n = snprintf(buf, sizeof(buf), "a%d", 0);
        a0 = ray_sym_find(buf, (size_t)n);
        ok = a0 > 0;
    }
    /* col a: consecutive ids in first-occurrence (k ascending) order. */
    for (int k = 0; ok && k < NA; k++) {
        int n = snprintf(buf, sizeof(buf), "a%d", k);
        if (ray_sym_find(buf, (size_t)n) != a0 + k) ok = false;
    }
    /* col b reused those strings; had b been interned in ITS own order the
     * "a<NA-1>" end of the range would hold the lower ids. */
    /* col c: allocated strictly after every a<k>, in row order. */
    for (int r = 0; ok && r < NROWS; r++) {
        int n = snprintf(buf, sizeof(buf), "c%d", r);
        if (ray_sym_find(buf, (size_t)n) != a0 + NA + r) ok = false;
    }
    /* col d's NEW strings: allocated after every id col c allocated, and in
     * d's own row order — "d<k>" is first seen at row 3k+1, so k ascending.
     * The reused "a<...>" values interleaved between them must have consumed
     * no ids at all, or these would not be consecutive. */
    for (int k = 0; ok && k < NDNEW; k++) {
        int n = snprintf(buf, sizeof(buf), "d%d", k);
        if (ray_sym_find(buf, (size_t)n) != a0 + NA + NROWS + k) ok = false;
    }
    /* And the id actually STORED in a cell is that symbol's id — the remap
     * step has to land the right value in the row, not just intern the right
     * string.  Row 0 of col b is "a<NA-1>", the LAST id col a allocated. */
    if (ok) {
        ray_t* cb = ray_table_get_col_idx(t, 1);
        int64_t pos = ray_read_sym(ray_data(cb), 0, RAY_SYM, cb->attrs);
        int n = snprintf(buf, sizeof(buf), "a%d", NA - 1);
        ok = (pos == a0 + NA - 1) && (ray_sym_find(buf, (size_t)n) == pos);
    }
    /* Col d's three row shapes, read out of the column: a reused id, a newly
     * allocated one, and the empty-field code-0 remap (the only value step C
     * does not take from the dictionary). */
    if (ok) {
        ray_t* cd = ray_table_get_col_idx(t, 3);
        const void* dd = ray_data(cd);
        int64_t empty_id = ray_sym_find("", 0);
        int64_t p0 = ray_read_sym(dd, 0, RAY_SYM, cd->attrs);   /* "a0"  */
        int64_t p1 = ray_read_sym(dd, 1, RAY_SYM, cd->attrs);   /* "d0"  */
        int64_t p2 = ray_read_sym(dd, 2, RAY_SYM, cd->attrs);   /* ""    */
        int64_t p3 = ray_read_sym(dd, 3, RAY_SYM, cd->attrs);   /* "a21" */
        ok = empty_id >= 0 &&
             p0 == a0 &&
             p1 == a0 + NA + NROWS &&
             p2 == empty_id &&
             p3 == a0 + ((7 * 3) % ND);
    }

    if (t) ray_release(t);
    unlink(TMP_CSV);
    ray_sym_destroy();
    ray_heap_destroy();
    TEST_ASSERT_TRUE(ok);
    PASS();
}

static test_result_t test_csv_native_pooled_batches(void) {
    ray_heap_init(); (void)ray_sym_init();
    FILE* fp = fopen(TMP_CSV,"wb"); TEST_ASSERT_NOT_NULL(fp);
    fprintf(fp,"id,text\n1,first long pooled string\n2,second long pooled string\n3,\n4,fourth long pooled string\n5,last long pooled string\n"); fclose(fp);
    char dir[128]; snprintf(dir,sizeof(dir),"/tmp/rayforce-csv-stream-%d",(int)getpid());
    const int8_t types[] = {RAY_I32,RAY_STR};
    TEST_ASSERT_EQ_I(ray_csv_save_splayed_named_opts(TMP_CSV,',',true,types,2,NULL,0,dir,2),RAY_OK);
    ray_t* table = ray_read_splayed(dir,NULL); TEST_ASSERT_FALSE(RAY_IS_ERR(table));
    TEST_ASSERT_EQ_I(ray_table_nrows(table),5);
    const char* expected[] = {"first long pooled string","second long pooled string","","fourth long pooled string","last long pooled string"};
    for (int i = 0; i < 5; i++) {
        size_t len; const char* text = ray_str_vec_get(ray_table_get_col_idx(table,1),i,&len);
        TEST_ASSERT_EQ_I(len,strlen(expected[i])); TEST_ASSERT_TRUE(!memcmp(text,expected[i],len));
        TEST_ASSERT_EQ_I(((int32_t*)ray_data(ray_table_get_col_idx(table,0)))[i],i+1);
    }
    ray_release(table);
    const char* files[] = {"id","text",".d"}; char path[160];
    for (int i = 0; i < 3; i++) { snprintf(path,sizeof(path),"%s/%s",dir,files[i]); unlink(path); }
    rmdir(dir); unlink(TMP_CSV); ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* Recursive remove for the import tests' output trees. */
static void csv_test_rm_rf(const char* path) {
    DIR* d = opendir(path);
    if (d) {
        struct dirent* ent;
        char sub[1024];
        while ((ent = readdir(d)) != NULL) {
            if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..")) continue;
            snprintf(sub, sizeof(sub), "%s/%s", path, ent->d_name);
            csv_test_rm_rf(sub);
        }
        closedir(d);
        rmdir(path);
    } else {
        unlink(path);
    }
}

/* The streaming importers must infer the same column types as .csv.read.
 * SYM vs STR is decided from a sample's cardinality, so it depends on
 * which rows are sampled: here the first 4096 notes are all distinct
 * (a leading-rows sample says STR) while the file as a whole has ~4100
 * distinct notes over 200k rows (.csv.read's file-wide sample says SYM). */
static test_result_t test_csv_streaming_infers_like_read(void) {
    ray_heap_init(); (void)ray_sym_init();
    FILE* f = fopen(TMP_CSV, "wb"); TEST_ASSERT_NOT_NULL(f);
    fputs("id,note\n", f);
    for (int i = 0; i < 200000; i++) {
        if (i < 4096) fprintf(f, "%d,unique note %d\n", i, i);
        else          fprintf(f, "%d,repeat %d\n", i, i % 10);
    }
    fclose(f);

    ray_t* mem = ray_read_csv_named_opts(TMP_CSV, ',', true, NULL, 0, NULL, 0);
    TEST_ASSERT_TRUE(mem && !RAY_IS_ERR(mem));
    int8_t want = ray_table_get_col_idx(mem, 1)->type;
    ray_release(mem);
    TEST_ASSERT_EQ_I(want, RAY_SYM);

    char dir[128];
    snprintf(dir, sizeof(dir), "/tmp/rayforce-csv-infer-%d", (int)getpid());
    csv_test_rm_rf(dir);
    TEST_ASSERT_EQ_I(ray_csv_save_splayed_named_opts(TMP_CSV, ',', true, NULL, 0,
                                                     NULL, 0, dir, 0), RAY_OK);
    char sym[160];
    snprintf(sym, sizeof(sym), "%s/.sym", dir);
    ray_t* t = ray_read_splayed(dir, sym);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_table_get_col_idx(t, 1)->type, want);
    ray_release(t);
    csv_test_rm_rf(dir);

    char leaf[192];
    TEST_ASSERT_EQ_I(ray_csv_save_parted_named_opts(TMP_CSV, ',', true, NULL, 0,
                                                    NULL, 0, dir, "t", 150000), RAY_OK);
    snprintf(leaf, sizeof(leaf), "%s/1/t", dir);
    t = ray_read_splayed(leaf, sym);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_table_get_col_idx(t, 1)->type, want);
    ray_release(t);
    csv_test_rm_rf(dir);

    unlink(TMP_CSV); ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_parted_zones(void) {
    ray_heap_init(); (void)ray_sym_init();
    char root[128],leaf[160],path[200];
    snprintf(root,sizeof(root),"/tmp/rayforce-csv-zones-%d",(int)getpid());
    FILE* f=fopen(TMP_CSV,"w"); TEST_ASSERT_TRUE(f != NULL);
    fputs("x,y,s\n",f);
    for(int i=0;i<65539;i++) fprintf(f,"%d,%d,value-%d\n",i,65538-i,i%257);
    fclose(f);
    int8_t types[]={RAY_I32,RAY_I64,RAY_SYM};
    TEST_ASSERT_EQ_I(ray_csv_save_parted_named_opts(TMP_CSV,',',true,types,3,NULL,0,root,"hits",65536),RAY_OK);
    for(int p=0;p<2;p++) {
        snprintf(leaf,sizeof(leaf),"%s/%d/hits",root,p);
        snprintf(path,sizeof(path),"%s/.sym",root);
        ray_t* t=ray_read_splayed(leaf,path); TEST_ASSERT_FALSE(RAY_IS_ERR(t));
        TEST_ASSERT_EQ_I(ray_table_nrows(t),p ? 3 : 65536);
        for(int c=0;c<2;c++) {
            ray_t* v=ray_table_get_col_idx(t,c);
            TEST_ASSERT_TRUE(v->attrs & RAY_ATTR_HAS_INDEX);
            const ray_index_t* ix=ray_index_payload(v->index); TEST_ASSERT_TRUE(ix != NULL);
            TEST_ASSERT_EQ_I(ix->kind,p ? RAY_IDX_ZONE : RAY_IDX_CHUNK_ZONE);
            int64_t lo=c ? (p ? 0 : 3) : (p ? 65536 : 0);
            int64_t hi=c ? (p ? 2 : 65538) : (p ? 65538 : 65535);
            TEST_ASSERT_EQ_I(p ? ix->u.zone.min_i : ((int64_t*)ray_data(ix->u.chunk_zone.mins))[0],lo);
            TEST_ASSERT_EQ_I(p ? ix->u.zone.max_i : ((int64_t*)ray_data(ix->u.chunk_zone.maxs))[0],hi);
        }
        ray_t* x=ray_table_get_col_idx(t,0);
        TEST_ASSERT_EQ_I(((int32_t*)ray_data(x))[0],p ? 65536 : 0);
        TEST_ASSERT_EQ_I(((int32_t*)ray_data(x))[x->len-1],p ? 65538 : 65535);
        ray_t* s=ray_table_get_col_idx(t,2);
        for(int64_t i=0;i<s->len;i++) {
            char expected[32]; snprintf(expected,sizeof(expected),"value-%lld",(long long)((i+p*65536)%257));
            ray_t* cell=ray_sym_vec_cell(s,i);
            TEST_ASSERT_TRUE(cell != NULL);
            TEST_ASSERT_TRUE(!strcmp(ray_str_ptr(cell),expected));
        }
        ray_release(t);
        const char* names[]={"x","y","s",".d"};
        for(int c=0;c<4;c++) { snprintf(path,sizeof(path),"%s/%s",leaf,names[c]); unlink(path); }
        rmdir(leaf); snprintf(path,sizeof(path),"%s/%d",root,p); rmdir(path);
    }
    snprintf(path,sizeof(path),"%s/.sym",root); unlink(path); rmdir(root); unlink(TMP_CSV);
    ray_sym_destroy(); ray_heap_destroy(); PASS();
}

/* Index policy: a parted conversion never persists a segment HASH, even for
 * an unclustered I64 column spanning four chunks in every partition (the
 * shape the splayed converter hashes).  Two partitions of 262144 rows,
 * converted twice: into a fresh root (staged path) and again into the now
 * existing root (non-staged path, which runs ray_splay_build_indexes).
 * A guard that passes today; it cannot go red until the policy changes. */
static test_result_t csv_parted_assert_no_hash(const char* root) {
    char leaf[200], sym[200];
    snprintf(sym, sizeof(sym), "%s/.sym", root);
    for (int p = 0; p < 2; p++) {
        snprintf(leaf, sizeof(leaf), "%s/%d/t", root, p);
        ray_t* t = ray_read_splayed(leaf, sym);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        for (int c = 0; c < 2; c++) {
            ray_t* v = ray_table_get_col_idx(t, c);
            TEST_ASSERT_TRUE(v != NULL);
            TEST_ASSERT_FMT(ray_index_kind(v) != RAY_IDX_HASH, "%s partition %d column %d", root, p, c);
        }
        ray_release(t);
    }
    PASS();
}
static test_result_t test_csv_parted_no_segment_hash(void) {
    ray_heap_init(); (void)ray_sym_init();
    char root[160];
    snprintf(root, sizeof(root), "%s", ray_test_tmp("/tmp/rayforce-csv-nohash"));
    (void)ray_test_rm_rf(root);
    FILE* f = fopen(TMP_CSV, "w"); TEST_ASSERT_TRUE(f != NULL);
    fputs("u,c\n", f);
    for (long long i = 0; i < 524288; i++) fprintf(f, "%lld,%lld\n", (i * 7919) % 1000003, i);
    fclose(f);
    int8_t types[] = { RAY_I64, RAY_I64 };
    for (int pass = 0; pass < 2; pass++) {            /* 0: fresh root (staged); 1: existing root */
        if (pass) TEST_ASSERT_TRUE(access(root, F_OK) == 0);
        TEST_ASSERT_EQ_I(ray_csv_save_parted_named_opts(TMP_CSV, ',', true, types, 2, NULL, 0,
                                                        root, "t", 262144), RAY_OK);
        test_result_t r = csv_parted_assert_no_hash(root);
        if (r.status != TEST_PASS) return r;
    }
    (void)ray_test_rm_rf(root);
    unlink(TMP_CSV); ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

static test_result_t test_csv_parted_staging(void) {
    ray_heap_init(); (void)ray_sym_init();
    char root[160],partial[200],path[240];
    snprintf(root,sizeof(root),"/tmp/rayforce-csv-staging-%d",(int)getpid());
    snprintf(partial,sizeof(partial),"%s.csv-partial",root);
    FILE* f = fopen(TMP_CSV,"w"); TEST_ASSERT_TRUE(f != NULL);
    fputs("s\nfirst\nsecond\nthird\n",f); fclose(f);
    int8_t invalid[] = {RAY_TABLE}, types[] = {RAY_SYM};
    TEST_ASSERT_EQ_I(ray_csv_save_parted_named_opts(TMP_CSV,',',true,types,1,NULL,0,root,"../escape",2),RAY_ERR_DOMAIN);
    TEST_ASSERT_TRUE(access(partial,F_OK) != 0);
    /* A failure before the first partition leaves no staging behind. */
    TEST_ASSERT_EQ_I(ray_csv_save_parted_named_opts(TMP_CSV,',',true,invalid,1,NULL,0,root,"hits",2),RAY_ERR_TYPE);
    TEST_ASSERT_TRUE(access(root,F_OK) != 0);
    TEST_ASSERT_TRUE(access(partial,F_OK) != 0);
    /* Retained staging (an import that failed mid-write) blocks the root. */
    TEST_ASSERT_EQ_I(mkdir(partial,0755),0);
    TEST_ASSERT_EQ_I(ray_csv_save_parted_named_opts(TMP_CSV,',',true,types,1,NULL,0,root,"hits",2),RAY_ERR_IO);
    TEST_ASSERT_EQ_I(rmdir(partial),0);
    /* A trailing slash still stages beside the requested destination. */
    snprintf(path,sizeof(path),"%s/",root);
    TEST_ASSERT_EQ_I(ray_csv_save_parted_named_opts(TMP_CSV,',',true,types,1,NULL,0,path,"hits",2),RAY_OK);
    TEST_ASSERT_TRUE(access(partial,F_OK) != 0);
    /* Existing-root saves must persist new symbols before replacing columns. */
    f = fopen(TMP_CSV,"w"); TEST_ASSERT_TRUE(f != NULL);
    fputs("s\nlater-a\nlater-b\nlater-c\n",f); fclose(f);
    TEST_ASSERT_EQ_I(ray_csv_save_parted_named_opts(TMP_CSV,',',true,types,1,NULL,0,root,"hits",2),RAY_OK);
    for (int p = 0; p < 2; p++) {
        char sym[200],leaf[200];
        snprintf(sym,sizeof(sym),"%s/.sym",root); snprintf(leaf,sizeof(leaf),"%s/%d/hits",root,p);
        ray_t* t = ray_read_splayed(leaf,sym); TEST_ASSERT_FALSE(RAY_IS_ERR(t));
        ray_t* col = ray_table_get_col_idx(t,0);
        for (int64_t i = 0; i < col->len; i++) {
            char expected[] = "later-a"; expected[6] += (char)(p*2+i);
            TEST_ASSERT_TRUE(!strcmp(ray_str_ptr(ray_sym_vec_cell(col,i)),expected));
        }
        ray_release(t);
    }
    TEST_ASSERT_EQ_I(ray_test_rm_rf(root),0);
    unlink(TMP_CSV); ray_sym_destroy(); ray_heap_destroy(); PASS();
}

static bool csv_vec_bytes_eq(ray_t* a, ray_t* b, size_t esz) {
    return a && b && a->len == b->len && !memcmp(ray_data(a), ray_data(b), (size_t)a->len * esz);
}
/* index kind of a slot read from the column metadata (generation-explicit:
 * the equivalence pass saves compressed, where the slot is not resident) */
static int csv_slot_index_kind(ray_t* t, int64_t c) {
    ray_col_meta_t m;
    return ray_table_col_meta_idx(t, c, &m) ? (int)m.index_kind : -1;
}
/* 300000 rows streamed in chunks of 100000 (not a multiple of 65536): both
 * integer columns carry a 5-chunk zone (the converters persist no HASH of
 * their own: index policy, compressed-columns PI), the STR column a dict,
 * and the nullable column a zone whose null bits come from the parse chunks. */
static test_result_t test_csv_splayed_inline_indexes(void) {
    ray_heap_init(); (void)ray_sym_init();
    char dir[128]; snprintf(dir,sizeof(dir),"/tmp/rayforce-csv-inline-%d",(int)getpid());
    FILE* f=fopen(TMP_CSV,"w"); TEST_ASSERT_TRUE(f != NULL);
    fputs("a,b,s,n\n",f);
    for(long long i=0;i<300000;i++) {
        if (i%13==0) fprintf(f,"%lld,%lld,v%lld,\n",i,(i*7919)%1000003,i%500);
        else fprintf(f,"%lld,%lld,v%lld,%lld\n",i,(i*7919)%1000003,i%500,i);
    }
    fclose(f);
    int8_t types[]={RAY_I64,RAY_I64,RAY_STR,RAY_I64};
    TEST_ASSERT_EQ_I(ray_csv_save_splayed_named_opts(TMP_CSV,',',true,types,4,NULL,0,dir,100000),RAY_OK);
    ray_t* t=ray_read_splayed(dir,NULL); TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_table_nrows(t),300000);
    ray_t* a=ray_table_get_col_idx(t,0);
    TEST_ASSERT_EQ_I(ray_index_kind(a),RAY_IDX_CHUNK_ZONE);
    const ray_index_t* ix=ray_index_payload(a->index);
    TEST_ASSERT_EQ_I(ix->u.chunk_zone.n_chunks,5);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ix->u.chunk_zone.mins))[1],65536);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ix->u.chunk_zone.maxs))[4],299999);
    /* the unclustered column keeps its zone (no longer sacrificed for a hash) */
    TEST_ASSERT_EQ_I(csv_slot_index_kind(t,1),RAY_IDX_CHUNK_ZONE);
    ray_t* b=ray_table_get_col_idx(t,1);
    ray_t* bplain=ray_vec_from_raw(RAY_I64,ray_data(b),b->len);
    ray_t* bref=ray_index_chunk_zone_compute(bplain,16);
    TEST_ASSERT_TRUE(bref && !RAY_IS_ERR(bref));
    const ray_index_t* bz=ray_index_payload(b->index);
    const ray_index_t* brz=ray_index_payload(bref);
    TEST_ASSERT_TRUE(csv_vec_bytes_eq(bz->u.chunk_zone.mins,brz->u.chunk_zone.mins,8));
    TEST_ASSERT_TRUE(csv_vec_bytes_eq(bz->u.chunk_zone.maxs,brz->u.chunk_zone.maxs,8));
    TEST_ASSERT_TRUE(csv_vec_bytes_eq(bz->u.chunk_zone.aggs,brz->u.chunk_zone.aggs,8));
    ray_release(bref); ray_release(bplain);
    ray_t* s=ray_table_get_col_idx(t,2);
    TEST_ASSERT_EQ_I(ray_index_kind(s),RAY_IDX_DICT);
    TEST_ASSERT_EQ_I(ray_index_payload(s->index)->u.dict.n_distinct,500);
    /* nullable column: zone equals a from-scratch compute over the loaded data */
    ray_t* nc=ray_table_get_col_idx(t,3);
    TEST_ASSERT_EQ_I(ray_index_kind(nc),RAY_IDX_CHUNK_ZONE);
    const ray_index_t* nz=ray_index_payload(nc->index);
    TEST_ASSERT_TRUE(((uint8_t*)ray_data(nz->u.chunk_zone.null_bits))[0] & 1);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(nz->u.chunk_zone.mins))[0],1);
    ray_t* plain=ray_vec_from_raw(RAY_I64,ray_data(nc),nc->len);
    TEST_ASSERT_TRUE(plain && !RAY_IS_ERR(plain));
    ray_t* ref=ray_index_chunk_zone_compute(plain,16);
    TEST_ASSERT_TRUE(ref && !RAY_IS_ERR(ref));
    const ray_index_t* rz=ray_index_payload(ref);
    TEST_ASSERT_EQ_I(nz->u.chunk_zone.n_chunks,rz->u.chunk_zone.n_chunks);
    TEST_ASSERT_TRUE(csv_vec_bytes_eq(nz->u.chunk_zone.mins,rz->u.chunk_zone.mins,8));
    TEST_ASSERT_TRUE(csv_vec_bytes_eq(nz->u.chunk_zone.maxs,rz->u.chunk_zone.maxs,8));
    TEST_ASSERT_TRUE(csv_vec_bytes_eq(nz->u.chunk_zone.null_bits,rz->u.chunk_zone.null_bits,1));
    TEST_ASSERT_TRUE(csv_vec_bytes_eq(nz->u.chunk_zone.aggs,rz->u.chunk_zone.aggs,8));
    ray_release(ref); ray_release(plain);
    ray_release(t);
    csv_test_rm_rf(dir);
    unlink(TMP_CSV); ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* Four unclustered I64 columns and one clustered column, converted twice:
 * with the runtime RAM limit as is, and with it lowered to 4 * 58 B * rows.
 * Every column carries its chunk zone (no auto HASH) and both conversions
 * publish identical column files.  Since the hash waves are gone nothing in
 * a conversion reads the RAM limit: this guards that non-dependency. */
static bool csv_files_equal(const char* a, const char* b) {
    FILE* fa = fopen(a, "rb"); FILE* fb = fopen(b, "rb");
    bool ok = fa && fb;
    while (ok) {
        char x[65536], y[65536];
        size_t nx = fread(x, 1, sizeof(x), fa), ny = fread(y, 1, sizeof(y), fb);
        if (nx != ny || memcmp(x, y, nx)) ok = false;
        if (nx == 0) break;
    }
    if (fa) fclose(fa);
    if (fb) fclose(fb);
    return ok;
}
static test_result_t test_csv_splayed_ram_independent(void) {
    /* a runtime supplies the RAM limit the old wave width was derived from */
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    TEST_ASSERT_NOT_NULL(rt);
    char dirs[2][128];
    snprintf(dirs[0],sizeof(dirs[0]),"/tmp/rayforce-csv-wave0-%d",(int)getpid());
    snprintf(dirs[1],sizeof(dirs[1]),"/tmp/rayforce-csv-wave1-%d",(int)getpid());
    FILE* f=fopen(TMP_CSV,"w"); TEST_ASSERT_TRUE(f != NULL);
    fputs("a,b,c,d,k\n",f);
    for(long long i=0;i<300000;i++)
        fprintf(f,"%lld,%lld,%lld,%lld,%lld\n",(i*7919)%1000003,(i*7919+104729)%1000003,
                (i*7919+2*104729)%1000003,(i*7919+3*104729)%1000003,i);
    fclose(f);
    int8_t types[]={RAY_I64,RAY_I64,RAY_I64,RAY_I64,RAY_I64};
    int64_t saved = __RUNTIME->ram_limit;
    for (int run=0; run<2; run++) {
        /* 4 * 58 B * 300000 rows: the limit the hash waves used to read */
        if (run) __RUNTIME->ram_limit = 4LL*58*300000;
        ray_err_t e=ray_csv_save_splayed_named_opts(TMP_CSV,',',true,types,5,NULL,0,dirs[run],100000);
        __RUNTIME->ram_limit = saved;
        TEST_ASSERT_EQ_I(e,RAY_OK);
        ray_t* t=ray_read_splayed(dirs[run],NULL); TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        for (int c=0;c<4;c++) TEST_ASSERT_EQ_I(csv_slot_index_kind(t,c),RAY_IDX_CHUNK_ZONE);
        TEST_ASSERT_EQ_I(csv_slot_index_kind(t,4),RAY_IDX_CHUNK_ZONE);
        ray_release(t);
    }
    const char* names[]={"a","b","c","d","k"};
    for (int c=0;c<5;c++) {
        char p0[200], p1[200];
        snprintf(p0,sizeof(p0),"%s/%s",dirs[0],names[c]);
        snprintf(p1,sizeof(p1),"%s/%s",dirs[1],names[c]);
        TEST_ASSERT_TRUE(csv_files_equal(p0,p1));
    }
    csv_test_rm_rf(dirs[0]); csv_test_rm_rf(dirs[1]);
    unlink(TMP_CSV); ray_runtime_destroy(rt);
    PASS();
}

/* A literal INT64_MIN in a parse chunk without empty cells is a number to the
 * parser (no HAS_NULLS on that slice) but a null once the column header ORs
 * the slice flags; the streamed zone must follow the loaded column (#495). */
static test_result_t test_csv_splayed_sentinel_literal(void) {
    ray_heap_init(); (void)ray_sym_init();
    char dir[128]; snprintf(dir,sizeof(dir),"/tmp/rayforce-csv-sent-%d",(int)getpid());
    FILE* f=fopen(TMP_CSV,"w"); TEST_ASSERT_TRUE(f != NULL);
    fputs("lit2\n",f);
    for(long long i=0;i<300000;i++) {
        if (i==7) fputs("-9223372036854775808\n",f);
        else if (i>=200000 && i%50==0) fputs("\n",f);
        else fprintf(f,"%lld\n",i/1000);
    }
    fclose(f);
    int8_t types[]={RAY_I64};
    TEST_ASSERT_EQ_I(ray_csv_save_splayed_named_opts(TMP_CSV,',',true,types,1,NULL,0,dir,100000),RAY_OK);
    ray_t* t=ray_read_splayed(dir,NULL); TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    ray_t* c=ray_table_get_col_idx(t,0);
    TEST_ASSERT_EQ_I(c->len,300000);
    TEST_ASSERT_TRUE(c->attrs & RAY_ATTR_HAS_NULLS);
    TEST_ASSERT_EQ_I(ray_index_kind(c),RAY_IDX_CHUNK_ZONE);
    ray_t* plain=ray_vec_from_raw(RAY_I64,ray_data(c),c->len);
    TEST_ASSERT_TRUE(plain && !RAY_IS_ERR(plain));
    plain->attrs |= RAY_ATTR_HAS_NULLS;
    ray_t* ref=ray_index_chunk_zone_compute(plain,16);
    TEST_ASSERT_TRUE(ref && !RAY_IS_ERR(ref));
    const ray_index_t* nz=ray_index_payload(c->index);
    const ray_index_t* rz=ray_index_payload(ref);
    TEST_ASSERT_EQ_I(nz->u.chunk_zone.n_chunks,rz->u.chunk_zone.n_chunks);
    TEST_ASSERT_TRUE(csv_vec_bytes_eq(nz->u.chunk_zone.mins,rz->u.chunk_zone.mins,8));
    TEST_ASSERT_TRUE(csv_vec_bytes_eq(nz->u.chunk_zone.maxs,rz->u.chunk_zone.maxs,8));
    TEST_ASSERT_TRUE(csv_vec_bytes_eq(nz->u.chunk_zone.null_bits,rz->u.chunk_zone.null_bits,1));
    TEST_ASSERT_TRUE(csv_vec_bytes_eq(nz->u.chunk_zone.aggs,rz->u.chunk_zone.aggs,8));
    int64_t zs=0, znn=0, ws=0, wnn=0;
    TEST_ASSERT_TRUE(ray_zone_int_sum(c,&zs,&znn));
    const int64_t* d=(const int64_t*)ray_data(c);
    for (int64_t i=0;i<c->len;i++) { if (ray_vec_is_null(c,i)) continue; ws+=d[i]; wnn++; }
    TEST_ASSERT_EQ_I(zs,ws);
    TEST_ASSERT_EQ_I(znn,wnn);
    TEST_ASSERT_EQ_I(wnn,300000-1-(100000/50));
    ray_release(ref); ray_release(plain);
    ray_release(t);
    csv_test_rm_rf(dir);
    unlink(TMP_CSV); ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* A cancel skips the pool tasks not yet started and the dispatch returns
 * normally (#716): a .csv.splayed load cancelled while it appends or
 * finishes its columns must fail with a cancel and leave the previous
 * generation current, never publish one whose columns missed a chunk or
 * were never finished.  RAY_CSV_SPLAYED_INJECT places the cancel. */
static void csv_cancel_write(int64_t rows, int ncols) {
    FILE* f = fopen(TMP_CSV, "w");
    if (!f) return;
    fputs(ncols == 1 ? "a\n" : "a,b,s,n\n", f);
    for (int64_t i = 0; i < rows; i++) {
        if (ncols == 1) fprintf(f, "%lld\n", (long long)i);
        else fprintf(f, "%lld,%lld,text %lld,%lld\n", (long long)i, (long long)(i * 7),
                     (long long)i, (long long)(rows - i));
    }
    fclose(f);
}
static test_result_t test_csv_splayed_cancel(void) {
    ray_heap_init(); (void)ray_sym_init();
    char dir[128]; snprintf(dir,sizeof(dir),"/tmp/rayforce-csv-cancel-%d",(int)getpid());
    csv_test_rm_rf(dir);
    int8_t types[] = {RAY_I64,RAY_I64,RAY_STR,RAY_I64};
    csv_cancel_write(10, 4);
    TEST_ASSERT_EQ_I(ray_csv_save_splayed_named_opts(TMP_CSV,',',true,types,4,NULL,0,dir,100000),RAY_OK);
    /* "append": cancelled from column 0's task, the others run or are
     * skipped; "skip": the last column misses the chunk; "close": every
     * finish task is skipped (needs the pool); the single column appends
     * and finishes in line, so only the load's own checks see the cancel. */
    ray_pool_t* pool = ray_pool_get();
    bool par = pool && pool->n_workers > 0;
    struct { const char* step; int ncols; } cases[] = {
        {"append",4}, {"skip",4}, {"close",4}, {"append",1},
    };
    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        if (!strcmp(cases[k].step, "close") && !par) continue;
        csv_cancel_write(5000, cases[k].ncols);
        setenv("RAY_CSV_SPLAYED_INJECT", cases[k].step, 1);
        ray_err_t e = ray_csv_save_splayed_named_opts(TMP_CSV,',',true,types,cases[k].ncols,
                                                      NULL,0,dir,100000);
        unsetenv("RAY_CSV_SPLAYED_INJECT");
        ray_clear_interrupt();
        TEST_ASSERT_FMT(e == RAY_ERR_CANCEL, "%s over %d columns: got %d, expected a cancel",
                        cases[k].step, cases[k].ncols, (int)e);
        ray_t* t = ray_read_splayed(dir, NULL);
        TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
        TEST_ASSERT_EQ_I(ray_table_ncols(t), 4);
        for (int c = 0; c < 4; c++) TEST_ASSERT_EQ_I(ray_table_get_col_idx(t, c)->len, 10);
        TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(t, 3)))[0], 10);
        ray_release(t);
    }
    /* an uncancelled load still replaces it */
    csv_cancel_write(5000, 4);
    TEST_ASSERT_EQ_I(ray_csv_save_splayed_named_opts(TMP_CSV,',',true,types,4,NULL,0,dir,100000),RAY_OK);
    ray_t* t = ray_read_splayed(dir, NULL);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    for (int c = 0; c < 4; c++) TEST_ASSERT_EQ_I(ray_table_get_col_idx(t, c)->len, 5000);
    ray_release(t);
    csv_test_rm_rf(dir);
    /* a first write commits in place with its .d: cancelled before it,
     * it leaves no table behind */
    csv_cancel_write(5000, 1);
    setenv("RAY_CSV_SPLAYED_INJECT", "append", 1);
    ray_err_t e = ray_csv_save_splayed_named_opts(TMP_CSV,',',true,types,1,NULL,0,dir,100000);
    unsetenv("RAY_CSV_SPLAYED_INJECT");
    ray_clear_interrupt();
    TEST_ASSERT_EQ_I(e, RAY_ERR_CANCEL);
    char schema[160]; snprintf(schema, sizeof(schema), "%s/.d", dir);
    TEST_ASSERT_TRUE(access(schema, F_OK) != 0);
    csv_test_rm_rf(dir);
    unlink(TMP_CSV); ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* A cancel that lands once every column is finished (debug builds raise
 * one inside the first hash build, RAY_HASH_INJECT=build) still stops the
 * load: over an existing table the previous generation stays current, and
 * a first write leaves no table (a directory made beforehand keeps what
 * else it holds). */
static test_result_t test_csv_splayed_cancel_hash(void) {
    ray_heap_init(); (void)ray_sym_init();
    char dir[128]; snprintf(dir,sizeof(dir),"/tmp/rayforce-csv-hcancel-%d",(int)getpid());
    csv_test_rm_rf(dir);
    int8_t types[] = {RAY_I64,RAY_I64};
    FILE* f = fopen(TMP_CSV, "w"); TEST_ASSERT_NOT_NULL(f);
    fputs("a,b\n1,2\n3,4\n5,6\n", f); fclose(f);
    TEST_ASSERT_EQ_I(ray_csv_save_splayed_named_opts(TMP_CSV,',',true,types,2,NULL,0,dir,100000),RAY_OK);
    f = fopen(TMP_CSV, "w"); TEST_ASSERT_NOT_NULL(f);
    fputs("a,b\n", f);
    for (long long i = 0; i < 300000; i++)
        fprintf(f, "%lld,%lld\n", (i * 7919) % 1000003, (i * 104729 + 7) % 1000003);
    fclose(f);
    setenv("RAY_HASH_INJECT", "build", 1);
    ray_err_t e = ray_csv_save_splayed_named_opts(TMP_CSV,',',true,types,2,NULL,0,dir,100000);
    unsetenv("RAY_HASH_INJECT");
    bool cancelled = ray_interrupted();
    ray_clear_interrupt();
    if (!cancelled) {
        csv_test_rm_rf(dir); unlink(TMP_CSV); ray_sym_destroy(); ray_heap_destroy();
        SKIP("no in-place hash build on this filesystem");
    }
    TEST_ASSERT_EQ_I(e, RAY_ERR_CANCEL);
    ray_t* t = ray_read_splayed(dir, NULL);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_table_nrows(t), 3);
    ray_release(t);
    csv_test_rm_rf(dir);
    char schema[160], keep[160];
    snprintf(schema, sizeof(schema), "%s/.d", dir);
    snprintf(keep, sizeof(keep), "%s/keep.txt", dir);
    for (int premade = 0; premade < 2; premade++) {
        if (premade) {
            TEST_ASSERT_EQ_I(mkdir(dir, 0755), 0);
            f = fopen(keep, "w"); TEST_ASSERT_NOT_NULL(f); fputs("foreign\n", f); fclose(f);
        }
        setenv("RAY_HASH_INJECT", "build", 1);
        e = ray_csv_save_splayed_named_opts(TMP_CSV,',',true,types,2,NULL,0,dir,100000);
        unsetenv("RAY_HASH_INJECT");
        ray_clear_interrupt();
        TEST_ASSERT_EQ_I(e, RAY_ERR_CANCEL);
        TEST_ASSERT_TRUE(access(schema, F_OK) != 0);
        if (premade) {
            TEST_ASSERT_TRUE(access(keep, F_OK) == 0);
            char col[160]; snprintf(col, sizeof(col), "%s/a", dir);
            TEST_ASSERT_TRUE(access(col, F_OK) != 0);
        } else {
            TEST_ASSERT_TRUE(access(dir, F_OK) != 0);
        }
    }
    csv_test_rm_rf(dir);
    unlink(TMP_CSV); ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* A cancel during the last chunk's appends stops the load before the
 * symfile flush: the root .sym a staged load shares with the current
 * generation does not take the cancelled load's vocabulary. */
static int64_t csv_file_size(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 ? (int64_t)st.st_size : -1;
}
static test_result_t test_csv_splayed_cancel_symfile(void) {
    ray_heap_init(); (void)ray_sym_init();
    char dir[128], sym[160];
    snprintf(dir,sizeof(dir),"/tmp/rayforce-csv-scancel-%d",(int)getpid());
    snprintf(sym,sizeof(sym),"%s/.sym",dir);
    csv_test_rm_rf(dir);
    int8_t types[] = {RAY_SYM};
    FILE* f = fopen(TMP_CSV, "w"); TEST_ASSERT_NOT_NULL(f);
    fputs("s\nalpha\nbeta\nalpha\n", f); fclose(f);
    for (int run = 0; run < 2; run++)
        TEST_ASSERT_EQ_I(ray_csv_save_splayed_named_opts(TMP_CSV,',',true,types,1,NULL,0,dir,100000),RAY_OK);
    int64_t before = csv_file_size(sym);
    TEST_ASSERT_TRUE(before > 0);
    f = fopen(TMP_CSV, "w"); TEST_ASSERT_NOT_NULL(f);
    fputs("s\n", f);
    for (int i = 0; i < 5000; i++) fprintf(f, "word%05d\n", i);
    fclose(f);
    setenv("RAY_CSV_SPLAYED_INJECT", "append", 1);
    ray_err_t e = ray_csv_save_splayed_named_opts(TMP_CSV,',',true,types,1,NULL,0,dir,100000);
    unsetenv("RAY_CSV_SPLAYED_INJECT");
    ray_clear_interrupt();
    TEST_ASSERT_EQ_I(e, RAY_ERR_CANCEL);
    TEST_ASSERT_EQ_I(csv_file_size(sym), before);
    ray_t* t = ray_read_splayed(dir, sym);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_table_nrows(t), 3);
    ray_release(t);
    csv_test_rm_rf(dir);
    unlink(TMP_CSV); ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* Strict mode (#1885): every rule, for every column type, on the first row,
 * a middle row and the last one, in a file the serial parse reads and one
 * the parallel parse reads, with a header and without.  Each case swaps one
 * line of a valid file for a bad one and expects the error to name its line
 * and say why; the valid file itself must read. */
typedef struct {
    int8_t      type;
    const char* good;
    const char* not_type;    /* text that is not the type; NULL: any text is */
    const char* range;       /* a value past the type's range, or NULL */
    const char* nullv;       /* text that reads as the type's null, or NULL */
    const char* precision;   /* digits past the type's precision, or NULL */
    const char* underflow;   /* a non-zero text that stores as zero, and */
    const char* underflow_neg; /* its negative, or NULL */
} csv_strict_case_t;

static const csv_strict_case_t csv_strict_cases[] = {
    { RAY_BOOL,      "true", "yes", NULL, NULL, NULL, NULL, NULL },
    { RAY_U8,        "7", "x", "300", NULL, NULL, NULL, NULL },
    { RAY_I16,       "7", "x", "40000", "-32768", NULL, NULL, NULL },
    { RAY_I32,       "7", "x", "3000000000", "-2147483648", NULL, NULL, NULL },
    { RAY_I64,       "7", "x", "9223372036854775808", "-9223372036854775808", NULL, NULL, NULL },
    { RAY_F32,       "1.5", "x", "1e39", NULL, NULL, "1e-50", "-1e-46" },
    { RAY_F64,       "1.5", "x", "1e400", NULL, NULL, "1e-400", "-2e-324" },
    { RAY_DATE,      "2024-01-02", "2024-13-01", NULL, NULL, NULL, NULL, NULL },
    { RAY_TIME,      "10:00:00", "10:99:00", NULL, "-596:31:23.648", "10:00:00.1234", NULL, NULL },
    { RAY_TIMESPAN,  "0D00:00:01", "1", "106752D00:00:00", "0Nn", "0D00:00:01.1234567891", NULL, NULL },
    { RAY_TIMESTAMP, "2024-01-02T10:00:00", "noon", "9999-01-01T00:00:00",
                     "1707-09-22T00:12:43.145224192", "2024-01-02T10:00:00.1234567891", NULL, NULL },
    { RAY_SYM,       "s", NULL, NULL, NULL, NULL, NULL, NULL },
    { RAY_STR,       "s", NULL, NULL, NULL, NULL, NULL, NULL },
    { RAY_GUID,      "0a0b0c0d-0102-0304-0506-0708090a0b0c", "0a0b", NULL,
                     "00000000-0000-0000-0000-000000000000", NULL, NULL, NULL },
};

/* Write `rows` rows "<i>,<good>" (after a "k,v" header when `header`), with
 * row `bad_row` replaced by `bad` (no replacement when bad is NULL). */
static bool csv_strict_write(const char* path, bool header, int rows,
                             const char* good, int bad_row, const char* bad) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    if (header) fputs("k,v\n", f);
    for (int i = 0; i < rows; i++) {
        if (bad && i == bad_row) fprintf(f, "%s\n", bad);
        else fprintf(f, "%d,%s\n", i, good);
    }
    return fclose(f) == 0;
}

static test_result_t test_csv_strict_matrix(void) {
    ray_heap_init();
    (void)ray_sym_init();
    const char* path = TMP_CSV;
    int64_t names[2] = { ray_sym_intern("k", 1), ray_sym_intern("v", 1) };
    static const int sizes[2] = { 10, 8300 };   /* serial; parallel (> 8192 rows) */
    char bad[160], want[256], err[512];
    int checked = 0;
    for (size_t t = 0; t < sizeof csv_strict_cases / sizeof csv_strict_cases[0]; t++) {
        const csv_strict_case_t* tc = &csv_strict_cases[t];
        int8_t types[2] = { RAY_I64, tc->type };
        for (int hdr = 0; hdr < 2; hdr++) {
            for (int z = 0; z < 2; z++) {
                int rows = sizes[z];
                ray_csv_opts_t opts = { .strict = true, .op = ".csv.read" };
                /* the valid file reads */
                TEST_ASSERT_TRUE(csv_strict_write(path, hdr, rows, tc->good, -1, NULL));
                ray_t* ok = ray_read_csv_ex(path, ',', hdr, types, 2, hdr ? NULL : names, hdr ? 0 : 2, &opts);
                if (!ok || RAY_IS_ERR(ok)) {
                    snprintf(err, sizeof err, "type %d %s %d rows: the valid file fails: %s",
                             tc->type, hdr ? "header" : "headerless", rows,
                             ok ? ray_err_msg(ok) : "NULL");
                    ray_error_free(ok);
                    FAIL(strdup(err));
                }
                TEST_ASSERT_EQ_I(ray_table_nrows(ok), rows);
                ray_release(ok);
                /* each rule at each place */
                for (int rule = 0; rule < 11; rule++) {
                    const char* why = NULL;
                    switch (rule) {
                    case 0: if (!tc->not_type) continue;
                            snprintf(bad, sizeof bad, "%%d,%s", tc->not_type);
                            snprintf(want, sizeof want, "column v: \"%s\" is not ", tc->not_type); break;
                    case 1: if (!tc->range) continue;
                            snprintf(bad, sizeof bad, "%%d,%s", tc->range);
                            snprintf(want, sizeof want, "column v: \"%s\" is out of range for ", tc->range); break;
                    case 2: if (!tc->nullv) continue;
                            snprintf(bad, sizeof bad, "%%d,%s", tc->nullv);
                            snprintf(want, sizeof want, "column v: \"%s\" reads as a null ", tc->nullv); break;
                    case 3: if (!tc->precision) continue;
                            snprintf(bad, sizeof bad, "%%d,%s", tc->precision);
                            snprintf(want, sizeof want, "column v: \"%s\" has more fraction digits", tc->precision); break;
                    case 4: snprintf(bad, sizeof bad, "%%d");
                            why = ": expected 2 cells, got 1"; break;
                    case 5: snprintf(bad, sizeof bad, "%%d,%s,9", tc->good);
                            why = ": expected 2 cells, got 3"; break;
                    case 6: snprintf(bad, sizeof bad, "%%d,\"%s\"x", tc->good);
                            why = ", column v: text after the closing quote"; break;
                    case 7: snprintf(bad, sizeof bad, "%%d,\"%s", tc->good);
                            why = ", column v: a quoted cell with no closing quote"; break;
                    case 8: /* a lone CR ends the row (#1891): "junk" is the next, one cell */
                            snprintf(bad, sizeof bad, "%%d,%s\rjunk", tc->good);
                            why = ": expected 2 cells, got 1"; break;
                    case 9: case 10: {
                            const char* u = rule == 9 ? tc->underflow : tc->underflow_neg;
                            if (!u) continue;
                            snprintf(bad, sizeof bad, "%%d,%s", u);
                            snprintf(want, sizeof want, "column v: \"%s\" underflows to zero for ", u); break;
                    }
                    }
                    if (why) snprintf(want, sizeof want, "%s", why + (why[0] == ',' ? 2 : 0));
                    int places[3] = { 0, rows / 2, rows - 1 };
                    for (int pl = 0; pl < 3; pl++) {
                        int r = places[pl];
                        char line[200];
                        snprintf(line, sizeof line, bad, r);
                        TEST_ASSERT_TRUE(csv_strict_write(path, hdr, rows, tc->good, r, line));
                        ray_t* res = ray_read_csv_ex(path, ',', hdr, types, 2,
                                                     hdr ? NULL : names, hdr ? 0 : 2, &opts);
                        char head[128];
                        snprintf(head, sizeof head, ".csv.read \"%s\": line %d", path,
                                 r + 1 + hdr + (rule == 8));
                        const char* msg = res && RAY_IS_ERR(res) ? ray_err_msg(res) : NULL;
                        bool good = msg && strcmp(ray_err_code(res), "parse") == 0 &&
                                    strncmp(msg, head, strlen(head)) == 0 && strstr(msg, want);
                        if (!good) {
                            snprintf(err, sizeof err, "type %d %s %d rows, rule %d at row %d: got %s; want \"%s\" ... \"%s\"",
                                     tc->type, hdr ? "header" : "headerless", rows, rule, r,
                                     msg ? msg : "no error", head, want);
                            if (res && RAY_IS_ERR(res)) ray_error_free(res); else if (res) ray_release(res);
                            FAIL(strdup(err));
                        }
                        ray_error_free(res);
                        checked++;
                    }
                }
            }
        }
    }
    unlink(path);
    ray_sym_destroy();
    ray_heap_destroy();
    TEST_ASSERT_EQ_I(checked, 1248);
    PASS();
}

/* A failed allocation of a block for escaped text cells (#1894) fails the
 * load with oom, freeing what it kept, in every route: the serial and the
 * parallel parse, lenient and strict, and the splayed and parted imports.
 * Each shape is run once to count its block allocations, then once with
 * each of them failing in turn; after each run no block is live. */
static void csv_escoom_write(const char* path, int rows) {
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fputs("id,note\n", f);
    for (int i = 0; i < rows; i++) {
        if (i == 3 || i == rows / 2 || i == rows - 1) {
            /* a cell too big for the rest of a block: a block of its own */
            fprintf(f, "%d,\"", i);
            for (int k = 0; k < 350000; k++) fputs("ab", f);
            fputs("\"\"\"\n", f);
        } else {
            fprintf(f, "%d,\"n,%d\"\"x\"\n", i, i);
        }
    }
    fclose(f);
}

/* shape: 0 read, 1 splayed, 2 parted; returns the error code (NULL: ok) */
static const char* csv_escoom_run(int shape, bool strict, const char* path,
                                  const char* dir, char* code, size_t code_sz) {
    int8_t types[2] = { RAY_I64, RAY_STR };
    ray_csv_opts_t opts = { .strict = strict, .op = ".csv.read" };
    if (shape == 0) {
        ray_t* r = ray_read_csv_ex(path, ',', true, types, 2, NULL, 0, &opts);
        if (r && !RAY_IS_ERR(r)) { ray_release(r); return NULL; }
        snprintf(code, code_sz, "%s", r ? ray_err_code(r) : "null");
        ray_error_free(r);
        return code;
    }
    char rm[400];
    snprintf(rm, sizeof rm, "rm -rf '%s' '%s.csv-partial'", dir, dir);
    if (system(rm) != 0) { snprintf(code, code_sz, "rm"); return code; }
    ray_err_t e = shape == 1
        ? ray_csv_save_splayed_ex(path, ',', true, types, 2, NULL, 0, dir, 6000,
                                  RAY_COMPRESS_ABSENT, &opts)
        : ray_csv_save_parted_ex(path, ',', true, types, 2, NULL, 0, dir, "t", 6000,
                                 RAY_COMPRESS_ABSENT, &opts);
    if (opts.err) ray_error_free(opts.err);
    if (system(rm) != 0) { snprintf(code, code_sz, "rm"); return code; }
    if (e == RAY_OK) return NULL;
    snprintf(code, code_sz, "%s", ray_err_code_str(e));
    return code;
}

static test_result_t test_csv_escaped_alloc_fail(void) {
    ray_heap_init();
    (void)ray_sym_init();
    char path[96], dir[96], code[32], msg[256];
    snprintf(path, sizeof path, "/tmp/rayforce_escoom_%d.csv", (int)getpid());
    snprintf(dir, sizeof dir, "/tmp/rayforce_escoom_%d", (int)getpid());
    static const int sizes[2] = { 50, 20000 };          /* serial; parallel */
    int failed = 0;
    for (int z = 0; z < 2; z++) {
        csv_escoom_write(path, sizes[z]);
        for (int shape = 0; shape < 3; shape++) {
            for (int strict = 0; strict < 2; strict++) {
                /* armed past them: count the blocks, and a warm-up for the
                 * heap and the symbol table */
                ray_csv_esc_fail_for_test(INT64_MAX);
                const char* rc = csv_escoom_run(shape, strict, path, dir, code, sizeof code);
                int64_t total = ray_csv_esc_allocs_for_test();
                ray_csv_esc_fail_for_test(0);
                if (rc) { snprintf(msg, sizeof msg, "rows %d shape %d strict %d: unarmed run failed: %s", sizes[z], shape, strict, rc); FAIL(strdup(msg)); }
                if (total < 3) { snprintf(msg, sizeof msg, "rows %d shape %d: %lld blocks", sizes[z], shape, (long long)total); FAIL(strdup(msg)); }
                if (ray_csv_esc_live_for_test() != 0) {
                    snprintf(msg, sizeof msg, "rows %d shape %d strict %d: %lld blocks live after a success",
                             sizes[z], shape, strict, (long long)ray_csv_esc_live_for_test());
                    FAIL(strdup(msg));
                }
                for (int64_t n = 1; n <= total; n++) {
                    ray_csv_esc_fail_for_test(n);
                    rc = csv_escoom_run(shape, strict, path, dir, code, sizeof code);
                    ray_csv_esc_fail_for_test(0);
                    if (!rc || strcmp(rc, "oom") != 0) {
                        snprintf(msg, sizeof msg, "rows %d shape %d strict %d, block %lld of %lld fails: %s, not oom",
                                 sizes[z], shape, strict, (long long)n, (long long)total, rc ? rc : "success");
                        FAIL(strdup(msg));
                    }
                    /* every block kept is freed: the blocks are mapped pages,
                     * which the leak checker does not see, so they are counted */
                    int64_t live = ray_csv_esc_live_for_test();
                    if (live != 0) {
                        snprintf(msg, sizeof msg, "rows %d shape %d strict %d, block %lld of %lld fails: %lld blocks live",
                                 sizes[z], shape, strict, (long long)n, (long long)total, (long long)live);
                        FAIL(strdup(msg));
                    }
                    failed++;
                }
            }
        }
    }
    unlink(path);
    ray_sym_destroy();
    ray_heap_destroy();
    TEST_ASSERT_TRUE(failed > 30);
    PASS();
}

/* The strict error's line counts line ends as the reader splits rows (#1895
 * review): every pair and triple of LF, CRLF, CR and LFCR placed back to
 * back between a valid row and a bad one, in a one-column file where each
 * empty line is a row, so the bad row's line is the number of rows the
 * lenient reader finds; with quotes in the file and without. */
static test_result_t test_csv_strict_line_ends(void) {
    ray_heap_init();
    (void)ray_sym_init();
    static const char* const ends[4] = { "\n", "\r\n", "\r", "\n\r" };
    const char* path = TMP_CSV;
    int64_t name = ray_sym_intern("v", 1);
    int8_t i64[1] = { RAY_I64 }, str[1] = { RAY_STR };
    char msg[512];
    int checked = 0;
    for (int k = 2; k <= 3; k++) {
        int combos = k == 2 ? 16 : 64;
        for (int c = 0; c < combos; c++) {
            for (int quoted = 0; quoted < 2; quoted++) {
                char text[64];
                int o = snprintf(text, sizeof text, "%s", quoted ? "\"1\"" : "1");
                for (int j = 0, x = c; j < k; j++, x /= 4)
                    o += snprintf(text + o, sizeof text - (size_t)o, "%s", ends[x % 4]);
                snprintf(text + o, sizeof text - (size_t)o, "x");
                FILE* f = fopen(path, "wb");
                TEST_ASSERT_TRUE(f != NULL);
                fputs(text, f);
                fclose(f);
                ray_t* lenient = ray_read_csv_ex(path, ',', false, str, 1, &name, 1, NULL);
                TEST_ASSERT_TRUE(lenient && !RAY_IS_ERR(lenient));
                int64_t rows = ray_table_nrows(lenient);
                ray_release(lenient);
                ray_csv_opts_t opts = { .strict = true, .op = ".csv.read" };
                ray_t* res = ray_read_csv_ex(path, ',', false, i64, 1, &name, 1, &opts);
                char want[160];
                snprintf(want, sizeof want, ".csv.read \"%s\": line %lld, column v: \"x\"",
                         path, (long long)rows);
                const char* got = res && RAY_IS_ERR(res) ? ray_err_msg(res) : "no error";
                if (strncmp(got, want, strlen(want)) != 0) {
                    char shown[128]; size_t so = 0;
                    for (const char* q = text; *q && so + 4 < sizeof shown; q++)
                        so += (size_t)snprintf(shown + so, sizeof shown - so, *q == '\n' ? "\\n" : *q == '\r' ? "\\r" : "%c", *q);
                    snprintf(msg, sizeof msg, "%s: got %s; want %s", shown, got, want);
                    if (res && RAY_IS_ERR(res)) ray_error_free(res); else if (res) ray_release(res);
                    FAIL(strdup(msg));
                }
                ray_error_free(res);
                checked++;
            }
        }
    }
    unlink(path);
    ray_sym_destroy();
    ray_heap_destroy();
    TEST_ASSERT_EQ_I(checked, 160);
    PASS();
}

/* Line ends against a reference written from the rule (#1895): "line ends
 * are read greedily left to right, a CRLF or an LFCR whenever the byte at
 * the position starts one, else the one byte".  Files of cells (digits,
 * quoted digits, quoted text holding line ends) between runs of 1 to 4
 * line-end bytes, every such run among them; read as one STR column, rows
 * and cells must be the reference's, and a malformed last row must be
 * reported at the reference's line.  Small files take the serial scan,
 * larger ones the parallel one, whose 64-byte test chunks then split runs. */
static size_t le_ref_len(const char* t, size_t i, size_t n) {
    return (i + 1 < n && (t[i + 1] == '\n' || t[i + 1] == '\r') && t[i + 1] != t[i]) ? 2 : 1;
}

static uint32_t le_rand(uint32_t* s) { *s = *s * 1664525u + 1013904223u; return *s >> 8; }

static test_result_t test_csv_line_end_reference(void) {
    ray_heap_init();
    (void)ray_sym_init();
    const char* path = TMP_CSV;
    int64_t name = ray_sym_intern("v", 1);
    int8_t str[1] = { RAY_STR };
    size_t cap = 1 << 20;
    char* t = (char*)malloc(cap);
    size_t* rs = (size_t*)malloc(sizeof(size_t) * 200000);
    size_t* re = (size_t*)malloc(sizeof(size_t) * 200000);
    char msg[512];
    TEST_ASSERT_TRUE(t && rs && re);
    int checked = 0;
    /* big 0: serial; 1: parallel; 2: parallel with long runs (up to 3000
     * bytes, alternating, of one byte, or random), so that several chunk
     * boundaries fall inside one run */
    for (int big = 0; big < 3; big++) {
        for (int seed = 1; seed <= 20; seed++) {
            for (int strict = 0; strict < 2; strict++) {
                uint32_t st = (uint32_t)(seed * 7919 + big * 104729 + strict);
                int rows = big == 2 ? 120 : big ? 3000 : 60;
                size_t n = 0;
                for (int r = 0; r < rows; r++) {
                    uint32_t k = le_rand(&st) % 6;
                    if (k < 3) n += (size_t)snprintf(t + n, cap - n, "%u", le_rand(&st) % 100000);
                    else if (k < 5) n += (size_t)snprintf(t + n, cap - n, "\"%u\"", le_rand(&st) % 1000);
                    else {                       /* quoted text with line ends in it */
                        t[n++] = '"'; t[n++] = 'q';
                        for (uint32_t j = 1 + le_rand(&st) % 4; j > 0; j--) t[n++] = (le_rand(&st) & 1) ? '\n' : '\r';
                        t[n++] = 'q'; t[n++] = '"';
                    }
                    /* the run after the cell: each of the 30 runs of 1-4 bytes
                     * in turn, then random ones */
                    if (big == 2 && le_rand(&st) % 3 == 0) {
                        uint32_t len = 1 + le_rand(&st) % 3000, kind = le_rand(&st) % 3;
                        char first = (le_rand(&st) & 1) ? '\r' : '\n';
                        for (uint32_t j = 0; j < len; j++)
                            t[n++] = kind == 0 ? ((j & 1) ? (first == '\r' ? '\n' : '\r') : first)
                                   : kind == 1 ? first
                                   : ((le_rand(&st) & 1) ? '\r' : '\n');
                        continue;
                    }
                    uint32_t len, bits;
                    if (r < 30) { len = r < 2 ? 1 : r < 6 ? 2 : r < 14 ? 3 : 4;
                                  bits = (uint32_t)(r - (len == 1 ? 0 : len == 2 ? 2 : len == 3 ? 6 : 14)); }
                    else        { len = 1 + le_rand(&st) % 4; bits = le_rand(&st); }
                    for (uint32_t j = 0; j < len; j++) t[n++] = ((bits >> j) & 1) ? '\r' : '\n';
                }
                size_t bad_at = n;
                if (strict) n += (size_t)snprintf(t + n, cap - n, "\"x\"y");
                else        n += (size_t)snprintf(t + n, cap - n, "%u", 7u);
                /* the reference: rows, and the line of the last row */
                size_t nr = 0, i = 0, start = 0;
                bool inq = false;
                while (i < n) {
                    char c = t[i];
                    if (c == '"') { inq = !inq; i++; }
                    else if (!inq && (c == '\n' || c == '\r')) {
                        rs[nr] = start; re[nr] = i; nr++;
                        i += le_ref_len(t, i, n);
                        start = i;
                    } else i++;
                }
                if (start < n) { rs[nr] = start; re[nr] = n; nr++; }
                int64_t line = 1;
                for (size_t q = 0; q < bad_at; ) {
                    if (t[q] == '\n' || t[q] == '\r') { line++; q += le_ref_len(t, q, n); } else q++;
                }
                FILE* f = fopen(path, "wb");
                TEST_ASSERT_TRUE(f != NULL);
                fwrite(t, 1, n, f);
                fclose(f);
                if (!strict) {
                    ray_t* tb = ray_read_csv_ex(path, ',', false, str, 1, &name, 1, NULL);
                    TEST_ASSERT_TRUE(tb && !RAY_IS_ERR(tb));
                    bool same = ray_table_nrows(tb) == (int64_t)nr;
                    ray_t* col = ray_table_get_col_idx(tb, 0);
                    for (size_t r = 0; same && r < nr; r++) {
                        const char* a = t + rs[r]; size_t al = re[r] - rs[r];
                        if (al >= 2 && a[0] == '"' && a[al - 1] == '"') { a++; al -= 2; }
                        size_t bl = 0;
                        const char* b = ray_str_vec_get(col, (int64_t)r, &bl);
                        same = bl == al && (al == 0 || memcmp(a, b, al) == 0);
                        if (!same) {
                            snprintf(msg, sizeof msg, "%s seed %d: row %zu differs from the reference (%zu rows)",
                                     big == 2 ? "long runs" : big ? "parallel" : "serial", seed, r, nr);
                        }
                    }
                    if (ray_table_nrows(tb) != (int64_t)nr)
                        snprintf(msg, sizeof msg, "%s seed %d: %lld rows, reference %zu",
                                 big == 2 ? "long runs" : big ? "parallel" : "serial", seed, (long long)ray_table_nrows(tb), nr);
                    ray_release(tb);
                    if (!same) FAIL(strdup(msg));
                } else {
                    ray_csv_opts_t opts = { .strict = true, .op = ".csv.read" };
                    ray_t* res = ray_read_csv_ex(path, ',', false, str, 1, &name, 1, &opts);
                    char want[160];
                    snprintf(want, sizeof want, ".csv.read \"%s\": line %lld, column v: text after the closing quote",
                             path, (long long)line);
                    const char* got = res && RAY_IS_ERR(res) ? ray_err_msg(res) : "no error";
                    if (strcmp(got, want) != 0) {
                        snprintf(msg, sizeof msg, "%s seed %d: got %s; want %s", big == 2 ? "long runs" : big ? "parallel" : "serial", seed, got, want);
                        if (res && RAY_IS_ERR(res)) ray_error_free(res); else if (res) ray_release(res);
                        FAIL(strdup(msg));
                    }
                    ray_error_free(res);
                }
                checked++;
            }
        }
    }
    free(t); free(rs); free(re);
    unlink(path);
    ray_sym_destroy();
    ray_heap_destroy();
    TEST_ASSERT_EQ_I(checked, 120);
    PASS();
}

/* Cell i of column c of a table, as text, into buf: a symbol's or a
 * string's characters, an integer's digits. */
static const char* csv_cp_cell(ray_t* tbl, int64_t c, int64_t i, char* buf, size_t n, size_t* len) {
    ray_t* col = ray_table_get_col_idx(tbl, c);
    if (col->type == RAY_STR) return ray_str_vec_get(col, i, len);
    if (col->type == RAY_SYM) {
        ray_t* str = ray_sym_vec_cell(col, i);
        const char* p = str ? ray_str_ptr(str) : NULL;
        *len = p ? strlen(p) : 0;
        return p;
    }
    *len = (size_t)snprintf(buf, n, "%lld", (long long)((int64_t*)ray_data(col))[i]);
    return buf;
}

/* tbl holds ref's rows, of ref's column types, compared as text */
static bool csv_cp_same(ray_t* tbl, ray_t* ref) {
    if (!tbl || RAY_IS_ERR(tbl) || ray_table_ncols(tbl) != ray_table_ncols(ref) ||
        ray_table_nrows(tbl) != ray_table_nrows(ref))
        return false;
    for (int64_t c = 0; c < ray_table_ncols(ref); c++) {
        if (ray_table_get_col_idx(tbl, c)->type != ray_table_get_col_idx(ref, c)->type) return false;
        for (int64_t i = 0; i < ray_table_nrows(ref); i++) {
            char b1[32], b2[32];
            size_t l1, l2;
            const char* p1 = csv_cp_cell(tbl, c, i, b1, sizeof b1, &l1);
            const char* p2 = csv_cp_cell(ref, c, i, b2, sizeof b2, &l2);
            if (!p1 || !p2 || l1 != l2 || memcmp(p1, p2, l1)) return false;
        }
    }
    return true;
}

/* A load whose dispatches a cancel skips, by a cancel request or by the
 * pool's flag alone, answers cancel or the whole table (#2210): a column of
 * symbols, of strings compared as text, a file of numbers alone, and a
 * splayed save of symbols, whose skipped finish read the strings its
 * skipped parse never wrote, or answered out of memory.  A cancel flag left
 * from before a load that skips nothing leaves its table whole. */
static bool g_csv_pool_resized;
static test_result_t test_csv_read_cancel_pool(void) {
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    TEST_ASSERT_NOT_NULL(rt);
    ray_pool_destroy();
    g_csv_pool_resized = true;
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    char path[2][160], dir[128], sym[160];
    snprintf(path[0], sizeof path[0], "%s", TMP_CSV);
    snprintf(path[1], sizeof path[1], "%s.num", TMP_CSV);
    snprintf(dir, sizeof dir, "/tmp/rayforce-csv-cpool-%d", (int)getpid());
    snprintf(sym, sizeof sym, "%s/.sym", dir);
    csv_test_rm_rf(dir);
    FILE* f = fopen(path[0], "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("s,v\n", f);
    for (int64_t i = 0; i < 200000; i++)
        fprintf(f, "key-%05lld-of-the-csv,%lld\n", (long long)((i * 7919) % 200), (long long)i);
    fclose(f);
    f = fopen(path[1], "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("a,b\n", f);
    for (int64_t i = 0; i < 200000; i++)
        fprintf(f, "%lld,%lld\n", (long long)((i * 7919) % 200003), (long long)(i * 3));
    fclose(f);
    /* route: the file, the column types, splayed */
    static const struct { int file; int8_t t0, t1; bool splayed; } routes[] = {
        { 0, RAY_SYM, RAY_I64, false },
        { 0, RAY_STR, RAY_I64, false },
        { 1, RAY_I64, RAY_I64, false },
        { 0, RAY_SYM, RAY_I64, true  },
    };
    int cancelled = 0;
    for (size_t r = 0; r < sizeof routes / sizeof routes[0]; r++) {
        int8_t types[2] = { routes[r].t0, routes[r].t1 };
        const char* src = path[routes[r].file];
        ray_t* ref = ray_read_csv_ex(src, ',', true, types, 2, NULL, 0, NULL);
        TEST_ASSERT_TRUE(ref && !RAY_IS_ERR(ref) && ray_table_nrows(ref) == 200000);
        TEST_ASSERT_TRUE(ray_table_get_col_idx(ref, 0)->type == types[0]);
        ray_heap_test_scribble(true);
        /* mode 2: the pool's flag set as dispatch k returns, its tasks all
         * run, so the load's next step finds it with nothing skipped */
        for (int mode = 0; mode < 3; mode++)
            for (uint32_t k = 1; k <= 16; k++) {
                uint64_t skips = ray_pool_skips(ray_pool_get());
                if (mode == 2) ray_pool_test_cancel_after(k, true);
                else ray_pool_test_cancel_at(k, mode == 1);
                ray_t* got = NULL;
                ray_err_t e = RAY_OK;
                if (routes[r].splayed)
                    e = ray_csv_save_splayed_named_opts(src, ',', true, types, 2, NULL, 0, dir, 100000);
                else
                    got = ray_read_csv_ex(src, ',', true, types, 2, NULL, 0, NULL);
                ray_pool_test_cancel_at(0, false);
                ray_clear_interrupt();
                bool is_err = routes[r].splayed ? e != RAY_OK : (!got || RAY_IS_ERR(got));
                if (is_err) {
                    bool is_cancel = routes[r].splayed ? e == RAY_ERR_CANCEL
                                   : got && strcmp(ray_err_code(got), "cancel") == 0;
                    if (got) ray_error_free(got);
                    TEST_ASSERT_FMT(is_cancel, "route %zu, mode %d, cancel at dispatch %u: an error other than cancel",
                                    r, mode, k);
                    cancelled++;
                    continue;
                }
                if (routes[r].splayed) got = ray_read_splayed(dir, sym);
                bool ok = csv_cp_same(got, ref);
                if (got && !RAY_IS_ERR(got)) ray_release(got);
                else if (got) ray_error_free(got);
                TEST_ASSERT_FMT(ok, "route %zu, mode %d, cancel at dispatch %u: not the table", r, mode, k);
                /* no task skipped: the load made fewer than k dispatches
                 * (after its last, a cancel at its end skips nothing) */
                if (mode < 2 && !ray_pool_skipped(ray_pool_get(), skips)) break;
            }
        ray_heap_test_scribble(false);
        ray_release(ref);
        csv_test_rm_rf(dir);
    }
    TEST_ASSERT_TRUE(cancelled > 0);
    /* a flag left set by an earlier cancel: a load on a pool of the main
     * thread alone dispatches nothing, skips nothing, and answers its table */
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(1), RAY_OK);
    f = fopen(path[0], "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("s,v\nab,1\ncd,2\nab,3\n", f);
    fclose(f);
    ray_cancel();
    int8_t st[2] = { RAY_SYM, RAY_I64 };
    ray_t* small = ray_read_csv_ex(path[0], ',', true, st, 2, NULL, 0, NULL);
    ray_cancel_reset();
    TEST_ASSERT_TRUE(small && !RAY_IS_ERR(small));
    TEST_ASSERT_EQ_I(ray_table_nrows(small), 3);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ray_table_get_col_idx(small, 1)))[2], 3);
    ray_release(small);
    unlink(path[0]);
    unlink(path[1]);
    /* the tests after it in this process get the pool they would have had */
    ray_pool_destroy();
    g_csv_pool_resized = false;
    TEST_ASSERT_EQ_I(ray_pool_init_total(0), RAY_OK);
    ray_runtime_destroy(rt);
    PASS();
}

/* a failed assertion leaves the cancel hook and the scribble armed, and
 * the pool resized */
static void csv_cancel_pool_teardown(void) {
    ray_pool_test_cancel_at(0, false);
    ray_cancel_reset();
    ray_heap_test_scribble(false);
    if (g_csv_pool_resized) {
        ray_pool_destroy();
        (void)ray_pool_init_total(0);
        g_csv_pool_resized = false;
    }
}

const test_entry_t csv_entries[] = {
    { "csv/read_cancel_pool", test_csv_read_cancel_pool, NULL, csv_cancel_pool_teardown },
    { "csv/splayed_cancel", test_csv_splayed_cancel, NULL, NULL },
    { "csv/splayed_cancel_hash", test_csv_splayed_cancel_hash, NULL, NULL },
    { "csv/splayed_cancel_symfile", test_csv_splayed_cancel_symfile, NULL, NULL },
    { "csv/splayed_sentinel_literal", test_csv_splayed_sentinel_literal, NULL, NULL },
    { "csv/parted_staging", test_csv_parted_staging, NULL, NULL },
    { "csv/parted_zones", test_csv_parted_zones, NULL, NULL },
    { "csv/parted_no_segment_hash", test_csv_parted_no_segment_hash, NULL, NULL },
    { "csv/splayed_inline_indexes", test_csv_splayed_inline_indexes, NULL, NULL },
    { "csv/splayed_ram_independent", test_csv_splayed_ram_independent, NULL, NULL },
    { "csv/native_pooled_batches", test_csv_native_pooled_batches, NULL, NULL },
    { "csv/roundtrip_i64", test_csv_roundtrip_i64, NULL, NULL },
    { "csv/roundtrip_guid", test_csv_guid_roundtrip, NULL, NULL },
    { "csv/roundtrip_f64", test_csv_roundtrip_f64, NULL, NULL },
    { "csv/roundtrip_f32", test_csv_roundtrip_f32, NULL, NULL },
    { "csv/multi_column", test_csv_multi_column, NULL, NULL },
    { "csv/empty_table", test_csv_empty_table, NULL, NULL },
    { "csv/null_i64", test_csv_null_i64, NULL, NULL },
    { "csv/null_i64_unparseable", test_csv_null_i64_unparseable, NULL, NULL },
    { "csv/null_f64", test_csv_null_f64, NULL, NULL },
    { "csv/null_i16", test_csv_null_i16, NULL, NULL },
    { "csv/null_i32", test_csv_null_i32, NULL, NULL },
    { "csv/null_date", test_csv_null_date, NULL, NULL },
    { "csv/null_time", test_csv_null_time, NULL, NULL },
    { "csv/null_timestamp", test_csv_null_timestamp, NULL, NULL },
    { "csv/null_bool", test_csv_null_bool, NULL, NULL },
    { "csv/null_sym", test_csv_null_sym, NULL, NULL },
    { "csv/no_nulls_no_null_bitmap", test_csv_no_nulls_no_null_bitmap, NULL, NULL },
    { "csv/null_mixed_columns", test_csv_null_mixed_columns, NULL, NULL },
    { "csv/explicit_str_schema", test_csv_explicit_str_schema, NULL, NULL },
    { "csv/escaped_str_roundtrip", test_csv_escaped_str_roundtrip, NULL, NULL },
    { "csv/infer_date", test_csv_infer_date, NULL, NULL },
    { "csv/infer_time", test_csv_infer_time, NULL, NULL },
    { "csv/infer_timestamp_promotion", test_csv_infer_timestamp_promotion, NULL, NULL },
    { "csv/infer_bool", test_csv_infer_bool, NULL, NULL },
    { "csv/infer_f64_specials", test_csv_infer_f64_specials, NULL, NULL },
    { "csv/infer_null_sentinels", test_csv_infer_null_sentinels, NULL, NULL },
    { "csv/infer_promotions", test_csv_infer_promotions, NULL, NULL },
    { "csv/tab_delimiter", test_csv_tab_delimiter, NULL, NULL },
    { "csv/no_header", test_csv_no_header, NULL, NULL },
    { "csv/read_missing_file", test_csv_read_missing_file, NULL, NULL },
    { "csv/write_bad_path", test_csv_write_bad_path, NULL, NULL },
    { "csv/invalid_schema_type", test_csv_invalid_schema_type, NULL, NULL },
    { "csv/crlf_line_endings", test_csv_crlf_line_endings, NULL, NULL },
    { "csv/truncated_row", test_csv_truncated_row, NULL, NULL },
    { "csv/roundtrip_date_time_ts", test_csv_roundtrip_date_time_ts, NULL, NULL },
    { "csv/write_int_widths_and_floats", test_csv_write_int_widths_and_floats, NULL, NULL },
    { "csv/write_null_cells", test_csv_write_null_cells, NULL, NULL },
    { "csv/write_sliced_column", test_csv_write_sliced_column, NULL, NULL },
    { "csv/header_needs_quoting", test_csv_header_needs_quoting, NULL, NULL },
    { "csv/parallel_parse", test_csv_parallel_parse, NULL, NULL },
    { "csv/sym_narrowing", test_csv_sym_narrowing, NULL, NULL },
    { "csv/infer_high_cardinality_str", test_csv_infer_high_cardinality_str, NULL, NULL },
    /* Narrow-int explicit schema (regression for missing parse_types map
     * entries that routed U8/I16/I32 to STR and corrupted the heap). */
    { "csv/explicit_u8_schema",  test_csv_explicit_u8_schema,             NULL, NULL },
    { "csv/explicit_i16_schema_with_nulls",
                                  test_csv_explicit_i16_schema_with_nulls, NULL, NULL },
    { "csv/explicit_i32_schema", test_csv_explicit_i32_schema,            NULL, NULL },
    { "csv/explicit_u8_schema_serial",
                                  test_csv_explicit_u8_schema_serial,      NULL, NULL },
    { "csv/resolve_int_width",    test_csv_resolve_int_width,              NULL, NULL },
    { "csv/interrupt_mid_parse",  test_csv_interrupt_mid_parse,             NULL, NULL },
    { "csv/progress_monotonic",   test_csv_progress_never_goes_backwards,   NULL, NULL },
    { "csv/scan_boundary_matrix", test_csv_scan_boundary_matrix,            NULL, NULL },
    { "csv/sym_id_order",         test_csv_sym_id_order,                    NULL, NULL },
    { "csv/streaming_infers_like_read", test_csv_streaming_infers_like_read, NULL, NULL },
    { "csv/strict_matrix",        test_csv_strict_matrix,                   NULL, NULL },
    { "csv/escaped_alloc_fail",   test_csv_escaped_alloc_fail,              NULL, NULL },
    { "csv/strict_line_ends",     test_csv_strict_line_ends,                NULL, NULL },
    { "csv/line_end_reference",   test_csv_line_end_reference,              NULL, NULL },
    { NULL, NULL, NULL, NULL },
};
