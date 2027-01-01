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
 * Focused unit tests for src/ops/sort.c coverage push (pass-7).
 *
 * Targets uncovered functions / regions:
 *   - ray_xrank_fn: first C-level call
 *   - sort_table_by_keys: list-of-sym-atoms path (is_list branch)
 *   - sort_table_by_keys: error paths (wrong type, missing column)
 *   - radix_decode_into: I32/I16/U8/desc and I64-desc via non-packed
 *     path (key_nbytes > 3, use_packed=false)
 *   - detect_sortedness parallel path (n > SMALL_POOL_THRESHOLD=8192,
 *     key_nbytes > 3 → use_packed=false)
 *   - xrank edge cases: n_groups=0, empty vec, non-numeric first arg
 *   - xasc/xdesc with list-of-sym-atoms key
 */

#include "test.h"
#include <rayforce.h>
#include "mem/heap.h"
#include "ops/ops.h"
#include "ops/internal.h"
#include "table/sym.h"
#include "table/domain.h"
#include <unistd.h>
#include "lang/internal.h"
#include "lang/env.h"     /* ray_env_set */
#include "core/pool.h"    /* ray_pool_test_cancel_at */
#include <string.h>
#include <stdint.h>
#include <stdlib.h>

/* ─── Helpers ────────────────────────────────────────────────────── */

/* Make a single sym-atom ray_t* (type=-RAY_SYM, i64=id).
 * Note: i64 and len share the same union slot; set i64 AFTER len. */
static ray_t* make_sym_atom(int64_t id) {
    ray_t* a = ray_alloc(0);
    if (!a) return NULL;
    a->type  = -RAY_SYM;
    a->attrs = 0;
    a->i64   = id;   /* Must be LAST: i64 aliases len in the union */
    return a;
}

/* ══════════════════════════════════════════════════════════════════
 * ray_xrank_fn tests (via lang/internal.h declaration)
 * ══════════════════════════════════════════════════════════════════ */

static test_result_t test_xrank_basic(void) {
    ray_heap_init();
    ray_sym_init();

    /* Build an I64 atom for n_groups */
    ray_t* n3 = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(n3);
    n3->type = -RAY_I64;
    n3->i64  = 3;

    /* Build a 9-element I64 vector: [9 3 6 1 7 2 8 4 5] */
    int64_t data[] = {9, 3, 6, 1, 7, 2, 8, 4, 5};
    ray_t* vec = ray_vec_from_raw(RAY_I64, data, 9);
    TEST_ASSERT_NOT_NULL(vec);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vec));

    ray_t* result = ray_xrank_fn(n3, vec);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_len(result), 9);

    /* Verify: sum of all group ids should be <= 3*(n-1) and groups in [0,2] */
    const int64_t* rd = (const int64_t*)ray_data(result);
    for (int64_t i = 0; i < 9; i++) {
        TEST_ASSERT_FMT(rd[i] >= 0 && rd[i] < 3,
                        "xrank group %lld out of range [0,3)", (long long)rd[i]);
    }

    ray_release(result);
    ray_release(vec);
    ray_release(n3);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_xrank_single_group(void) {
    ray_heap_init();
    ray_sym_init();

    ray_t* n1 = ray_alloc(0);
    n1->type = -RAY_I64; n1->i64 = 1;
    int64_t data[] = {5, 3, 1, 4, 2};
    ray_t* vec = ray_vec_from_raw(RAY_I64, data, 5);

    ray_t* result = ray_xrank_fn(n1, vec);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    const int64_t* rd = (const int64_t*)ray_data(result);
    for (int64_t i = 0; i < 5; i++)
        TEST_ASSERT_EQ_I(rd[i], 0);

    ray_release(result);
    ray_release(vec);
    ray_release(n1);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_xrank_zero_groups(void) {
    ray_heap_init();
    ray_sym_init();

    ray_t* n0 = ray_alloc(0);
    n0->type = -RAY_I64; n0->i64 = 0;
    int64_t data[] = {1, 2, 3};
    ray_t* vec = ray_vec_from_raw(RAY_I64, data, 3);

    /* n_groups=0 → empty result */
    ray_t* result = ray_xrank_fn(n0, vec);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_len(result), 0);

    ray_release(result);
    ray_release(vec);
    ray_release(n0);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_xrank_empty_vec(void) {
    ray_heap_init();
    ray_sym_init();

    ray_t* n3 = ray_alloc(0);
    n3->type = -RAY_I64; n3->i64 = 3;
    ray_t* vec = ray_vec_new(RAY_I64, 0);
    vec->len = 0;

    ray_t* result = ray_xrank_fn(n3, vec);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_len(result), 0);

    ray_release(result);
    ray_release(vec);
    ray_release(n3);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_xrank_non_numeric_first_arg(void) {
    ray_heap_init();
    ray_sym_init();

    /* Pass a string atom as first arg → type error */
    int64_t col_id = ray_sym_intern("x", 1);
    ray_t* sym_atom = make_sym_atom(col_id);
    int64_t data[] = {1, 2, 3};
    ray_t* vec = ray_vec_from_raw(RAY_I64, data, 3);

    ray_t* result = ray_xrank_fn(sym_atom, vec);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_TRUE(RAY_IS_ERR(result));

    /* sym_atom is released by caller */
    ray_release(sym_atom);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_xrank_non_vec_second_arg(void) {
    ray_heap_init();
    ray_sym_init();

    ray_t* n3 = ray_alloc(0);
    n3->type = -RAY_I64; n3->i64 = 3;

    /* Pass an atom as second arg → type error */
    ray_t* atom = ray_alloc(0);
    atom->type = -RAY_I64; atom->i64 = 42;

    ray_t* result = ray_xrank_fn(n3, atom);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_TRUE(RAY_IS_ERR(result));

    ray_release(n3);
    ray_release(atom);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_xrank_f64(void) {
    ray_heap_init();
    ray_sym_init();

    ray_t* n2 = ray_alloc(0);
    n2->type = -RAY_I64; n2->i64 = 2;

    double data[] = {3.0, 1.0, 4.0, 1.0, 5.0};
    ray_t* vec = ray_vec_from_raw(RAY_F64, data, 5);

    ray_t* result = ray_xrank_fn(n2, vec);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_len(result), 5);

    /* groups should be in [0,1] */
    const int64_t* rd = (const int64_t*)ray_data(result);
    for (int64_t i = 0; i < 5; i++)
        TEST_ASSERT_FMT(rd[i] == 0 || rd[i] == 1,
                        "xrank f64 group %lld not 0 or 1", (long long)rd[i]);

    ray_release(result);
    ray_release(vec);
    ray_release(n2);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 * sort_table_by_keys: list-of-sym-atoms branch (is_list path)
 * ══════════════════════════════════════════════════════════════════ */

static test_result_t test_xasc_list_of_sym_atoms(void) {
    ray_heap_init();
    ray_sym_init();

    /* Build table: a=[3,1,2], b=[30,10,20] */
    int64_t name_a = ray_sym_intern("a", 1);
    int64_t name_b = ray_sym_intern("b", 1);

    int64_t adata[] = {3, 1, 2};
    int64_t bdata[] = {30, 10, 20};
    ray_t* acol = ray_vec_from_raw(RAY_I64, adata, 3);
    ray_t* bcol = ray_vec_from_raw(RAY_I64, bdata, 3);

    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, name_a, acol);
    tbl = ray_table_add_col(tbl, name_b, bcol);
    ray_release(acol); ray_release(bcol);

    /* Build a LIST of sym atoms: (list 'a) — passes through is_list branch */
    ray_t* sym_a = make_sym_atom(name_a);
    ray_t* keys_list = ray_list_new(1);
    keys_list = ray_list_append(keys_list, sym_a);
    /* sym_a is now retained by the list */
    ray_release(sym_a);

    ray_t* sorted = ray_xasc_fn(tbl, keys_list);
    TEST_ASSERT_NOT_NULL(sorted);
    TEST_ASSERT_FALSE(RAY_IS_ERR(sorted));
    TEST_ASSERT_EQ_I(ray_table_nrows(sorted), 3);

    /* First row should have a=1 */
    ray_t* sorted_a = ray_table_get_col(sorted, name_a);
    TEST_ASSERT_NOT_NULL(sorted_a);
    const int64_t* sa = (const int64_t*)ray_data(sorted_a);
    TEST_ASSERT_EQ_I(sa[0], 1);
    TEST_ASSERT_EQ_I(sa[1], 2);
    TEST_ASSERT_EQ_I(sa[2], 3);

    ray_release(sorted);
    ray_release(keys_list);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_xdesc_list_of_sym_atoms(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t name_x = ray_sym_intern("x", 1);
    int32_t xdata[] = {1, 3, 2};
    ray_t* xcol = ray_vec_from_raw(RAY_I32, xdata, 3);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, name_x, xcol);
    ray_release(xcol);

    /* list-of-sym-atoms key for xdesc */
    ray_t* sym_x = make_sym_atom(name_x);
    ray_t* keys_list = ray_list_new(1);
    keys_list = ray_list_append(keys_list, sym_x);
    ray_release(sym_x);

    ray_t* sorted = ray_xdesc_fn(tbl, keys_list);
    TEST_ASSERT_FALSE(RAY_IS_ERR(sorted));
    ray_t* sorted_x = ray_table_get_col(sorted, name_x);
    const int32_t* sx = (const int32_t*)ray_data(sorted_x);
    TEST_ASSERT_EQ_I(sx[0], 3);
    TEST_ASSERT_EQ_I(sx[1], 2);
    TEST_ASSERT_EQ_I(sx[2], 1);

    ray_release(sorted);
    ray_release(keys_list);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_xasc_list_non_sym_atom_error(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t name_a = ray_sym_intern("a", 1);
    int64_t adata[] = {1, 2, 3};
    ray_t* acol = ray_vec_from_raw(RAY_I64, adata, 3);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, name_a, acol);
    ray_release(acol);

    /* Build a list with a non-sym element to trigger type error in is_list path */
    ray_t* bad_elem = ray_alloc(0);
    bad_elem->type = -RAY_I64;
    bad_elem->i64  = 42;
    ray_t* keys_list = ray_list_new(1);
    keys_list = ray_list_append(keys_list, bad_elem);
    ray_release(bad_elem);

    ray_t* result = ray_xasc_fn(tbl, keys_list);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_TRUE(RAY_IS_ERR(result));

    ray_release(keys_list);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_xasc_wrong_key_type_error(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t name_a = ray_sym_intern("a", 1);
    int64_t adata[] = {1, 2, 3};
    ray_t* acol = ray_vec_from_raw(RAY_I64, adata, 3);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, name_a, acol);
    ray_release(acol);

    /* Pass an I64 atom as key — should trigger the else/error branch */
    ray_t* bad_key = ray_alloc(0);
    bad_key->type = -RAY_I64;
    bad_key->i64 = 42;

    ray_t* result = ray_xasc_fn(tbl, bad_key);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_TRUE(RAY_IS_ERR(result));

    ray_release(bad_key);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_xasc_missing_column_error(void) {
    ray_heap_init();
    ray_sym_init();

    /* Intern two syms; only add 'a' to the table, then sort by 'b'. */
    int64_t name_a = ray_sym_intern("sortcov_a", 9);
    int64_t name_b = ray_sym_intern("sortcov_b", 9);
    /* Verify they are different IDs */
    TEST_ASSERT_FMT(name_a != name_b,
                    "sym IDs must differ: a=%lld b=%lld",
                    (long long)name_a, (long long)name_b);

    int64_t adata[] = {1, 2, 3};
    ray_t* acol = ray_vec_from_raw(RAY_I64, adata, 3);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, name_a, acol);
    ray_release(acol);

    /* Sort by 'b which is not in the table → domain error */
    ray_t* sym_b = make_sym_atom(name_b);
    ray_t* result = ray_xasc_fn(tbl, sym_b);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_TRUE(RAY_IS_ERR(result));

    ray_release(sym_b);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_xasc_wrong_first_arg_type(void) {
    ray_heap_init();
    ray_sym_init();

    /* Pass non-table as first arg to xasc */
    int64_t data[] = {1, 2, 3};
    ray_t* vec = ray_vec_from_raw(RAY_I64, data, 3);
    int64_t name_a = ray_sym_intern("a", 1);
    ray_t* sym_a = make_sym_atom(name_a);

    ray_t* result = ray_xasc_fn(vec, sym_a);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_TRUE(RAY_IS_ERR(result));

    ray_release(sym_a);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 * radix_decode_into non-packed paths
 * (key_nbytes > 3 → use_packed=false → sorted_keys returned)
 * ══════════════════════════════════════════════════════════════════ */

/* I64 with large range forces key_nbytes=5+, non-packed, and
 * radix_decode_into for I64-desc. */
static test_result_t test_sort_i64_large_range_desc(void) {
    ray_heap_init();
    ray_sym_init();

    /* Create 8193 I64 values with spread > 2^32 to force key_nbytes=5 */
    int64_t n = 8193;
    ray_t* vec = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(vec);
    int64_t* d = (int64_t*)ray_data(vec);
    /* Alternating large and small values */
    int64_t base[] = {10000000000LL, 1LL, 5000000000LL, 2LL,
                      9999999999LL, 3LL, 7500000000LL, 4LL,
                      2500000000LL, 5LL};
    for (int64_t i = 0; i < n; i++)
        d[i] = base[i % 10];
    vec->len = n;

    uint8_t desc = 1;
    ray_t* result = ray_sort(&vec, &desc, NULL, 1, n);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_len(result), n);

    /* First element should be the largest */
    int64_t* res = (int64_t*)ray_data(result);
    TEST_ASSERT_FMT(res[0] >= res[1],
                    "desc sort: first %lld should >= second %lld",
                    (long long)res[0], (long long)res[1]);
    TEST_ASSERT_EQ_I(res[0], 10000000000LL);

    ray_release(result);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* I32 with large range (spread > 2^24) forces key_nbytes=4, non-packed. */
static test_result_t test_sort_i32_large_range_asc(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t n = 8193;
    ray_t* vec = ray_vec_new(RAY_I32, n);
    int32_t* d = (int32_t*)ray_data(vec);
    int32_t base[] = {20000000, 1, 10000000, 2, 19999999, 3, 15000000, 4, 5000000, 5};
    for (int64_t i = 0; i < n; i++)
        d[i] = base[i % 10];
    vec->len = n;

    uint8_t desc = 0;
    ray_t* result = ray_sort(&vec, &desc, NULL, 1, n);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_len(result), n);

    int32_t* res = (int32_t*)ray_data(result);
    TEST_ASSERT_EQ_I(res[0], 1);
    /* Verify sorted */
    for (int64_t i = 1; i < n; i++)
        TEST_ASSERT_FMT(res[i] >= res[i-1],
                        "asc sort broken at idx %lld: %d > %d",
                        (long long)i, (int)res[i-1], (int)res[i]);

    ray_release(result);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_sort_i32_large_range_desc(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t n = 8193;
    ray_t* vec = ray_vec_new(RAY_I32, n);
    int32_t* d = (int32_t*)ray_data(vec);
    int32_t base[] = {20000000, 1, 10000000, 2, 19999999, 3, 15000000, 4, 5000000, 5};
    for (int64_t i = 0; i < n; i++)
        d[i] = base[i % 10];
    vec->len = n;

    uint8_t desc = 1;
    ray_t* result = ray_sort(&vec, &desc, NULL, 1, n);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    int32_t* res = (int32_t*)ray_data(result);
    TEST_ASSERT_EQ_I(res[0], 20000000);
    for (int64_t i = 1; i < n; i++)
        TEST_ASSERT_FMT(res[i] <= res[i-1],
                        "desc sort broken at idx %lld", (long long)i);

    ray_release(result);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* I64 asc with large range, non-packed path for radix_decode_into I64-asc */
static test_result_t test_sort_i64_large_range_asc(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t n = 8193;
    ray_t* vec = ray_vec_new(RAY_I64, n);
    int64_t* d = (int64_t*)ray_data(vec);
    int64_t base[] = {10000000000LL, 1LL, 5000000000LL, 2LL,
                      9999999999LL, 3LL, 7500000000LL, 4LL,
                      2500000000LL, 5LL};
    for (int64_t i = 0; i < n; i++)
        d[i] = base[i % 10];
    vec->len = n;

    uint8_t desc = 0;
    ray_t* result = ray_sort(&vec, &desc, NULL, 1, n);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    int64_t* res = (int64_t*)ray_data(result);
    TEST_ASSERT_EQ_I(res[0], 1LL);
    for (int64_t i = 1; i < n; i++)
        TEST_ASSERT_FMT(res[i] >= res[i-1],
                        "asc sort broken at idx %lld", (long long)i);

    ray_release(result);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 * detect_sortedness parallel path
 * (n > 8192 AND key_nbytes > 3 → sk_pool → parallel sortedness)
 * ══════════════════════════════════════════════════════════════════ */

static test_result_t test_sort_i64_parallel_sortedness(void) {
    ray_heap_init();
    ray_sym_init();

    /* 8193 rows with large-range I64 → key_nbytes=5, use_packed=false,
     * detect_sortedness called with sk_pool (nrows >= 8192),
     * n > SMALL_POOL_THRESHOLD → parallel sortedness_fn branch */
    int64_t n = 8193;
    ray_t* vec = ray_vec_new(RAY_I64, n);
    int64_t* d = (int64_t*)ray_data(vec);
    /* Unsorted large values */
    for (int64_t i = 0; i < n; i++)
        d[i] = ((i * 1234567891LL + 987654321LL) % 100000000LL) * 100LL;
    vec->len = n;

    uint8_t desc = 0;
    ray_t* result = ray_sort_indices(&vec, &desc, NULL, 1, n);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_len(result), n);

    /* Verify indices are a valid permutation */
    const int64_t* idx = (const int64_t*)ray_data(result);
    /* First few should be ascending by original value */
    int64_t prev = d[idx[0]];
    for (int64_t i = 1; i < n; i++) {
        int64_t cur = d[idx[i]];
        TEST_ASSERT_FMT(cur >= prev, "sort permutation not ascending at %lld",
                        (long long)i);
        prev = cur;
    }

    ray_release(result);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 * ray_sort / ray_sort_indices edge cases
 * ══════════════════════════════════════════════════════════════════ */

static test_result_t test_sort_indices_zero_cols(void) {
    ray_heap_init();
    ray_sym_init();

    /* n_cols=0 → empty indices */
    ray_t* result = ray_sort_indices(NULL, NULL, NULL, 0, 10);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_len(result), 0);

    ray_release(result);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_sort_indices_zero_rows(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t data[] = {3, 1, 2};
    ray_t* vec = ray_vec_from_raw(RAY_I64, data, 3);
    uint8_t desc = 0;

    /* nrows=0 → empty indices */
    ray_t* result = ray_sort_indices(&vec, &desc, NULL, 1, 0);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_len(result), 0);

    ray_release(result);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_sort_indices_many_cols(void) {
    ray_heap_init();
    ray_sym_init();

    /* n_cols=17 (one past the fixed 16-key radix fast path):
     * sort_indices_ex has no n_cols limit of its own — the fixed
     * 16-key radix_encode_ctx_t fast path just gates itself off above 16
     * and falls through to the n_cols-unbounded comparator merge sort.
     * 16 constant columns (every row ties) + one discriminator column
     * last: ascending order is fully decided by the discriminator. */
    int64_t n = 2;
    ray_t* cols[17];
    int64_t zeros[2] = {0, 0};
    int64_t disc[2]  = {2, 1};
    for (int i = 0; i < 16; i++) {
        cols[i] = ray_vec_from_raw(RAY_I64, zeros, n);
        TEST_ASSERT_NOT_NULL(cols[i]);
    }
    cols[16] = ray_vec_from_raw(RAY_I64, disc, n);
    TEST_ASSERT_NOT_NULL(cols[16]);

    uint8_t descs[17];
    for (int i = 0; i < 17; i++) descs[i] = 0;

    ray_t* result = ray_sort_indices(cols, descs, NULL, 17, n);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_len(result), n);
    const int64_t* idx = (const int64_t*)ray_data(result);
    /* disc = [2, 1] ascending → row 1 (disc=1) before row 0 (disc=2) */
    TEST_ASSERT_EQ_I(idx[0], 1);
    TEST_ASSERT_EQ_I(idx[1], 0);

    ray_release(result);
    for (int i = 0; i < 17; i++) ray_release(cols[i]);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 * xasc/xdesc multi-column list-of-sym-atoms
 * ══════════════════════════════════════════════════════════════════ */

static test_result_t test_xasc_two_sym_atoms_list(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t name_a = ray_sym_intern("a", 1);
    int64_t name_b = ray_sym_intern("b", 1);

    /* Table: 6 rows with clear (a,b) ordering */
    int64_t adata[] = {3, 1, 3, 1, 2, 2};
    int64_t bdata[] = {30, 10, 10, 20, 20, 10};
    ray_t* acol = ray_vec_from_raw(RAY_I64, adata, 6);
    ray_t* bcol = ray_vec_from_raw(RAY_I64, bdata, 6);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, name_a, acol);
    tbl = ray_table_add_col(tbl, name_b, bcol);
    ray_release(acol); ray_release(bcol);

    /* Build list ['a 'b] of sym atoms — exercises is_list branch */
    ray_t* sym_a = make_sym_atom(name_a);
    ray_t* sym_b = make_sym_atom(name_b);
    ray_t* keys_list = ray_list_new(2);
    keys_list = ray_list_append(keys_list, sym_a);
    keys_list = ray_list_append(keys_list, sym_b);
    ray_release(sym_a);
    ray_release(sym_b);

    ray_t* sorted = ray_xasc_fn(tbl, keys_list);
    TEST_ASSERT_FALSE(RAY_IS_ERR(sorted));
    TEST_ASSERT_EQ_I(ray_table_nrows(sorted), 6);

    /* Sorted by (a,b) asc:
     * (1,10), (1,20), (2,10), (2,20), (3,10), (3,30) */
    ray_t* sorted_a = ray_table_get_col(sorted, name_a);
    ray_t* sorted_b = ray_table_get_col(sorted, name_b);
    const int64_t* sa = (const int64_t*)ray_data(sorted_a);
    const int64_t* sb = (const int64_t*)ray_data(sorted_b);

    /* Verify first row */
    TEST_ASSERT_EQ_I(sa[0], 1);
    TEST_ASSERT_EQ_I(sb[0], 10);
    /* Verify last row */
    TEST_ASSERT_EQ_I(sa[5], 3);

    /* Verify overall ordering: a is non-decreasing */
    for (int i = 1; i < 6; i++)
        TEST_ASSERT_FMT(sa[i] >= sa[i-1],
                        "xasc two-sym: a[%d]=%lld < a[%d]=%lld",
                        i, (long long)sa[i], i-1, (long long)sa[i-1]);

    ray_release(sorted);
    ray_release(keys_list);
    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 * ray_asc_fn / ray_desc_fn edge cases
 * ══════════════════════════════════════════════════════════════════ */

static test_result_t test_asc_atom_passthrough(void) {
    ray_heap_init();
    ray_sym_init();

    /* Atom input: should be returned as-is (retained) */
    ray_t* atom = ray_alloc(0);
    atom->type = -RAY_I64;
    atom->i64  = 42;
    ray_retain(atom);  /* retain before passing to asc */

    ray_t* result = ray_asc_fn(atom);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->i64, 42);

    ray_release(result);
    ray_release(atom);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_asc_single_element(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t data[] = {42};
    ray_t* vec = ray_vec_from_raw(RAY_I64, data, 1);

    ray_t* result = ray_asc_fn(vec);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_len(result), 1);

    ray_release(result);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_asc_not_vec_error(void) {
    ray_heap_init();
    ray_sym_init();

    /* Pass non-vec/non-atom: a table → type error */
    int64_t name_a = ray_sym_intern("a", 1);
    int64_t data[] = {1, 2, 3};
    ray_t* col = ray_vec_from_raw(RAY_I64, data, 3);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, name_a, col);
    ray_release(col);

    ray_t* result = ray_asc_fn(tbl);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_TRUE(RAY_IS_ERR(result));

    ray_release(tbl);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 * Null-aware sort: ray_sort_indices with nulls
 * ══════════════════════════════════════════════════════════════════ */

static test_result_t test_sort_nulls_first(void) {
    ray_heap_init();
    ray_sym_init();

    /* Create a 5-element I64 vec with nulls at positions 1 and 3 */
    int64_t data[] = {3, 0, 1, 0, 2};
    ray_t* vec = ray_vec_from_raw(RAY_I64, data, 5);
    ray_vec_set_null(vec, 1, true);
    ray_vec_set_null(vec, 3, true);

    uint8_t desc = 0;
    uint8_t nf = 1;  /* nulls first */
    ray_t* idx = ray_sort_indices(&vec, &desc, &nf, 1, 5);
    TEST_ASSERT_FALSE(RAY_IS_ERR(idx));

    const int64_t* idxd = (const int64_t*)ray_data(idx);
    /* First two positions should be null rows */
    TEST_ASSERT_TRUE(ray_vec_is_null(vec, idxd[0]));
    TEST_ASSERT_TRUE(ray_vec_is_null(vec, idxd[1]));
    /* Remaining should be ascending: 1, 2, 3 */
    TEST_ASSERT_EQ_I(data[idxd[2]], 1);
    TEST_ASSERT_EQ_I(data[idxd[3]], 2);
    TEST_ASSERT_EQ_I(data[idxd[4]], 3);

    ray_release(idx);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 * ray_sort multi-column path (n_cols > 1, lines 3104-3109)
 * ══════════════════════════════════════════════════════════════════ */

static test_result_t test_sort_multi_col(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t n = 12;
    /* col0: primary key [3,1,3,1,2,2,3,1,2,3,1,2] */
    int64_t d0[] = {3, 1, 3, 1, 2, 2, 3, 1, 2, 3, 1, 2};
    /* col1: secondary key [30,10,10,20,20,10,20,30,30,10,40,40] */
    int64_t d1[] = {30, 10, 10, 20, 20, 10, 20, 30, 30, 10, 40, 40};
    ray_t* col0 = ray_vec_from_raw(RAY_I64, d0, n);
    ray_t* col1 = ray_vec_from_raw(RAY_I64, d1, n);
    TEST_ASSERT_NOT_NULL(col0);
    TEST_ASSERT_NOT_NULL(col1);

    ray_t* cols[2] = { col0, col1 };
    uint8_t descs[2] = { 0, 0 };

    /* ray_sort with n_cols=2 → multi-column path (lines 3104-3109) */
    ray_t* result = ray_sort(cols, descs, NULL, 2, n);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    /* Result is the sorted col0 (primary key) */
    TEST_ASSERT_EQ_I(ray_len(result), n);

    const int64_t* rd = (const int64_t*)ray_data(result);
    /* Verify col0 values are non-decreasing */
    for (int64_t i = 1; i < n; i++)
        TEST_ASSERT_FMT(rd[i] >= rd[i-1],
                        "multi-col sort: col0[%lld]=%lld < col0[%lld]=%lld",
                        (long long)i, (long long)rd[i],
                        (long long)(i-1), (long long)rd[i-1]);

    ray_release(result);
    ray_release(col0);
    ray_release(col1);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 * Narrow-int single-key sort with nulls — regression for
 * radix_encode_fn (I16, BOOL, U8) which previously did not consult
 * the column's null bitmap and aliased nulls onto whatever the
 * underlying byte data happened to be.  Each test forces nrows above
 * the comparison-merge threshold (64) so we exercise the radix path,
 * and seeds non-null values around the encoded null sentinel so the
 * underlying byte data cannot mask the bug.
 * ══════════════════════════════════════════════════════════════════ */

/* Build an I16 vec with `data` and mark `null_pos` rows null. */
static ray_t* build_i16_with_nulls(const int16_t* data, int64_t n,
                                    const int64_t* null_pos, int64_t n_nulls) {
    ray_t* vec = ray_vec_from_raw(RAY_I16, data, n);
    for (int64_t i = 0; i < n_nulls; i++)
        ray_vec_set_null(vec, null_pos[i], true);
    return vec;
}

static test_result_t test_sort_i16_nulls_first_with_negatives(void) {
    ray_heap_init();
    ray_sym_init();

    /* 96 rows: span includes negatives so the encoded null sentinel
     * (0 ASC) cannot land "by accident" between negatives and positives.
     * Without the fix, nulls land where the underlying data byte (here
     * zeroed by the helper) happens to encode, i.e. between -1 and 0. */
    enum { N = 96 };
    int16_t data[N];
    for (int i = 0; i < N; i++) data[i] = (int16_t)(i - 48); /* -48..47 */
    int64_t null_pos[] = {3, 17, 50, 80};
    ray_t* vec = build_i16_with_nulls(data, N, null_pos, 4);

    uint8_t desc = 0, nf = 1;
    ray_t* idx = ray_sort_indices(&vec, &desc, &nf, 1, N);
    TEST_ASSERT_FALSE(RAY_IS_ERR(idx));
    const int64_t* idxd = (const int64_t*)ray_data(idx);

    /* First 4 must be null rows */
    for (int i = 0; i < 4; i++)
        TEST_ASSERT_FMT(ray_vec_is_null(vec, idxd[i]),
                        "i16 nulls-first: position %d is not null", i);
    /* Remaining must be non-decreasing and non-null */
    for (int64_t i = 5; i < N; i++) {
        TEST_ASSERT_FALSE(ray_vec_is_null(vec, idxd[i]));
        TEST_ASSERT_FMT(data[idxd[i]] >= data[idxd[i-1]],
                        "i16 asc: out of order at %lld", (long long)i);
    }

    ray_release(idx);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_sort_i16_nulls_last_desc(void) {
    ray_heap_init();
    ray_sym_init();

    enum { N = 96 };
    int16_t data[N];
    for (int i = 0; i < N; i++) data[i] = (int16_t)(i - 48);
    int64_t null_pos[] = {1, 9, 60, 95};
    ray_t* vec = build_i16_with_nulls(data, N, null_pos, 4);

    uint8_t desc = 1, nf = 0;  /* DESC, nulls LAST */
    ray_t* idx = ray_sort_indices(&vec, &desc, &nf, 1, N);
    TEST_ASSERT_FALSE(RAY_IS_ERR(idx));
    const int64_t* idxd = (const int64_t*)ray_data(idx);

    /* Last 4 must be null rows */
    for (int i = 0; i < 4; i++)
        TEST_ASSERT_FMT(ray_vec_is_null(vec, idxd[N - 1 - i]),
                        "i16 nulls-last: position %d from end is not null", i);
    /* Leading non-null prefix must be non-increasing */
    for (int64_t i = 1; i < N - 4; i++) {
        TEST_ASSERT_FALSE(ray_vec_is_null(vec, idxd[i]));
        TEST_ASSERT_FMT(data[idxd[i]] <= data[idxd[i-1]],
                        "i16 desc: out of order at %lld", (long long)i);
    }

    ray_release(idx);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_sort_i16_nulls_first_desc(void) {
    /* DESC × nulls-first: encoded null sentinel UINT64_MAX, must beat
     * even INT16_MIN at the leading edge. */
    ray_heap_init();
    ray_sym_init();

    enum { N = 96 };
    int16_t data[N];
    for (int i = 0; i < N; i++) data[i] = (int16_t)(i - 48);
    int64_t null_pos[] = {0, 47, 70};
    ray_t* vec = build_i16_with_nulls(data, N, null_pos, 3);

    uint8_t desc = 1, nf = 1;
    ray_t* idx = ray_sort_indices(&vec, &desc, &nf, 1, N);
    TEST_ASSERT_FALSE(RAY_IS_ERR(idx));
    const int64_t* idxd = (const int64_t*)ray_data(idx);

    for (int i = 0; i < 3; i++)
        TEST_ASSERT_TRUE(ray_vec_is_null(vec, idxd[i]));

    ray_release(idx);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_sort_u8_nulls_last_asc(void) {
    /* Post-Phase-1: U8 is non-nullable; ray_vec_set_null returns
     * RAY_ERR_TYPE.  Sort still works on non-null U8 columns. */
    ray_heap_init();
    ray_sym_init();

    ray_t* vec = ray_vec_new(RAY_U8, 4);
    uint8_t z = 0;
    for (int i = 0; i < 4; i++) vec = ray_vec_append(vec, &z);
    TEST_ASSERT_EQ_I(ray_vec_set_null_checked(vec, 1, true), RAY_ERR_TYPE);

    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_sort_u8_nulls_first_desc(void) {
    ray_heap_init();
    ray_sym_init();

    ray_t* vec = ray_vec_new(RAY_U8, 4);
    uint8_t z = 0;
    for (int i = 0; i < 4; i++) vec = ray_vec_append(vec, &z);
    TEST_ASSERT_EQ_I(ray_vec_set_null_checked(vec, 0, true), RAY_ERR_TYPE);

    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_sort_bool_nulls_first(void) {
    /* See test_sort_u8_nulls_last_asc — BOOL is non-nullable. */
    ray_heap_init();
    ray_sym_init();

    ray_t* vec = ray_vec_new(RAY_BOOL, 4);
    uint8_t b = 1;
    for (int i = 0; i < 4; i++) vec = ray_vec_append(vec, &b);
    TEST_ASSERT_EQ_I(ray_vec_set_null_checked(vec, 0, true), RAY_ERR_TYPE);

    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 * top / bot (partial top-N / bottom-N) — happy path
 *
 * Targets ray_top_fn / ray_bot_fn (sort.c:3448, 3453) which dispatch
 * through topk_take_vec → topk_indices_single → either the radix-
 * encoded heap path (numeric types) or topk_indices_cmp_single +
 * topk_indices_cmp + topk_cmp_sift_down (SYM type, sort.c:3173).
 *
 * Happy-path only: correct-type / correct-shape inputs.  Null /
 * wrong-type / K-edge cases are covered elsewhere (top_bot.rfl).
 * ══════════════════════════════════════════════════════════════════ */

/* (top vec K) over an I64 vec with K < N — exercises the numeric
 * radix-encoded bounded-heap path inside topk_indices_single. */
static test_result_t test_top_i64_k_lt_n(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t data[] = {3, 1, 5, 2, 7, 4, 9, 6, 8};
    ray_t* v = ray_vec_from_raw(RAY_I64, data, 9);
    TEST_ASSERT_NOT_NULL(v);

    ray_t* k = ray_i64(3);
    ray_t* res = ray_top_fn(v, k);
    TEST_ASSERT_NOT_NULL(res);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(ray_len(res), 3);
    TEST_ASSERT_EQ_I(res->type, RAY_I64);

    /* Top 3 of {3,1,5,2,7,4,9,6,8} desc = {9,8,7}. */
    const int64_t* r = (const int64_t*)ray_data(res);
    TEST_ASSERT_EQ_I(r[0], 9);
    TEST_ASSERT_EQ_I(r[1], 8);
    TEST_ASSERT_EQ_I(r[2], 7);

    ray_release(res); ray_release(k); ray_release(v);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* (top vec 1) — degenerate K=1 path: heap-of-one == max. */
static test_result_t test_top_i64_k_eq_one(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t data[] = {3, 1, 5, 2, 7, 4, 9, 6, 8};
    ray_t* v = ray_vec_from_raw(RAY_I64, data, 9);
    ray_t* k = ray_i64(1);
    ray_t* res = ray_top_fn(v, k);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(ray_len(res), 1);
    TEST_ASSERT_EQ_I(((const int64_t*)ray_data(res))[0], 9);

    ray_release(res); ray_release(k); ray_release(v);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* (bot vec K) — mirror path with desc=0; verifies bot's heap orientation. */
static test_result_t test_bot_i64_k_lt_n(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t data[] = {3, 1, 5, 2, 7, 4, 9, 6, 8};
    ray_t* v = ray_vec_from_raw(RAY_I64, data, 9);
    ray_t* k = ray_i64(3);
    ray_t* res = ray_bot_fn(v, k);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(ray_len(res), 3);

    /* Bot 3 asc = {1,2,3}. */
    const int64_t* r = (const int64_t*)ray_data(res);
    TEST_ASSERT_EQ_I(r[0], 1);
    TEST_ASSERT_EQ_I(r[1], 2);
    TEST_ASSERT_EQ_I(r[2], 3);

    ray_release(res); ray_release(k); ray_release(v);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* (top vec K) over F64 — exercises the F64 branch of the radix encode
 * inside the bounded-heap path. */
static test_result_t test_top_f64_k_lt_n(void) {
    ray_heap_init();
    ray_sym_init();

    double data[] = {1.5, 2.5, 0.5, 3.5, -1.0, 4.5, 2.0};
    ray_t* v = ray_vec_from_raw(RAY_F64, data, 7);
    ray_t* k = ray_i64(3);
    ray_t* res = ray_top_fn(v, k);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(ray_len(res), 3);
    TEST_ASSERT_EQ_I(res->type, RAY_F64);

    /* Top 3 desc of {1.5,2.5,0.5,3.5,-1.0,4.5,2.0} = {4.5, 3.5, 2.5}. */
    const double* r = (const double*)ray_data(res);
    TEST_ASSERT_EQ_F(r[0], 4.5, 1e-9);
    TEST_ASSERT_EQ_F(r[1], 3.5, 1e-9);
    TEST_ASSERT_EQ_F(r[2], 2.5, 1e-9);

    ray_release(res); ray_release(k); ray_release(v);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* (bot vec K) over F64 — F64 branch with desc=0. */
static test_result_t test_bot_f64_k_lt_n(void) {
    ray_heap_init();
    ray_sym_init();

    double data[] = {1.5, 2.5, 0.5, 3.5, -1.0, 4.5, 2.0};
    ray_t* v = ray_vec_from_raw(RAY_F64, data, 7);
    ray_t* k = ray_i64(2);
    ray_t* res = ray_bot_fn(v, k);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(ray_len(res), 2);

    const double* r = (const double*)ray_data(res);
    TEST_ASSERT_EQ_F(r[0], -1.0, 1e-9);
    TEST_ASSERT_EQ_F(r[1], 0.5, 1e-9);

    ray_release(res); ray_release(k); ray_release(v);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* (top vec K=N) — k>=len → falls through to ray_desc_fn (full sort),
 * which returns a lazy chain that must be materialized.  Exercises
 * the K==N short-circuit in topk_take_vec. */
static test_result_t test_top_i64_k_eq_n(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t data[] = {3, 1, 5, 2, 7};
    ray_t* v = ray_vec_from_raw(RAY_I64, data, 5);
    ray_t* k = ray_i64(5);
    ray_t* res = ray_top_fn(v, k);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    if (ray_is_lazy(res)) res = ray_lazy_materialize(res);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(ray_len(res), 5);

    /* Full desc = {7,5,3,2,1}. */
    const int64_t* r = (const int64_t*)ray_data(res);
    TEST_ASSERT_EQ_I(r[0], 7);
    TEST_ASSERT_EQ_I(r[4], 1);
    for (int64_t i = 1; i < 5; i++)
        TEST_ASSERT_FMT(r[i] <= r[i-1],
                        "top k==n not desc-sorted at %lld", (long long)i);

    ray_release(res); ray_release(k); ray_release(v);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* (bot vec K=N) mirror. */
static test_result_t test_bot_i64_k_eq_n(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t data[] = {3, 1, 5, 2, 7};
    ray_t* v = ray_vec_from_raw(RAY_I64, data, 5);
    ray_t* k = ray_i64(5);
    ray_t* res = ray_bot_fn(v, k);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    if (ray_is_lazy(res)) res = ray_lazy_materialize(res);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(ray_len(res), 5);

    const int64_t* r = (const int64_t*)ray_data(res);
    TEST_ASSERT_EQ_I(r[0], 1);
    TEST_ASSERT_EQ_I(r[4], 7);

    ray_release(res); ray_release(k); ray_release(v);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* (top symvec K) — RAY_SYM dispatches to topk_indices_cmp_single
 * (sort.c:3173), which calls topk_indices_cmp + topk_cmp_sift_down.
 * Exercises the comparator-heap branch of the top-K fast path that
 * the numeric radix encoding doesn't cover. */
static test_result_t test_top_sym_k_lt_n(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t s_apple  = ray_sym_intern("apple",  5);
    int64_t s_banana = ray_sym_intern("banana", 6);
    int64_t s_cherry = ray_sym_intern("cherry", 6);
    int64_t s_date   = ray_sym_intern("date",   4);
    int64_t s_elder  = ray_sym_intern("elder",  5);
    int64_t s_fig    = ray_sym_intern("fig",    3);

    /* SYM_W64 width: index slot is int64_t */
    int64_t N = 12;
    ray_t* sv = ray_sym_vec_new(RAY_SYM_W64, N);
    TEST_ASSERT_NOT_NULL(sv);
    sv->len = N;
    int64_t syms[6] = { s_apple, s_banana, s_cherry, s_date, s_elder, s_fig };
    int64_t* sd = (int64_t*)ray_data(sv);
    for (int64_t i = 0; i < N; i++) sd[i] = syms[i % 6];

    /* (top sv 3) → top 3 lex-desc symbols.  Lex order:
     *   apple < banana < cherry < date < elder < fig
     * Each symbol appears twice (N=12, 6 syms), so the desc top 3 must
     * draw from the {fig, fig, elder} multiset (two fig + one elder)
     * since fig and elder are the two highest symbols. */
    ray_t* k = ray_i64(3);
    ray_t* res = ray_top_fn(sv, k);
    TEST_ASSERT_NOT_NULL(res);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(ray_len(res), 3);
    TEST_ASSERT_TRUE(RAY_IS_SYM(res->type));

    /* Read all three sym ids — the result is desc-sorted so r0 ≥ r1 ≥ r2
     * in lex order.  Expected (with stable tie-break): fig, fig, elder. */
    const int64_t r0 = ray_read_sym(ray_data(res), 0, res->type, res->attrs);
    const int64_t r1 = ray_read_sym(ray_data(res), 1, res->type, res->attrs);
    const int64_t r2 = ray_read_sym(ray_data(res), 2, res->type, res->attrs);
    TEST_ASSERT_EQ_I(r0, s_fig);
    TEST_ASSERT_EQ_I(r1, s_fig);
    TEST_ASSERT_EQ_I(r2, s_elder);

    ray_release(res); ray_release(k); ray_release(sv);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* (bot symvec K) — mirror direction over SYM, exercising
 * topk_indices_cmp_single with desc=0. */
static test_result_t test_bot_sym_k_lt_n(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t s_apple  = ray_sym_intern("apple",  5);
    int64_t s_banana = ray_sym_intern("banana", 6);
    int64_t s_cherry = ray_sym_intern("cherry", 6);
    int64_t s_date   = ray_sym_intern("date",   4);
    int64_t s_elder  = ray_sym_intern("elder",  5);

    int64_t N = 10;
    ray_t* sv = ray_sym_vec_new(RAY_SYM_W64, N);
    sv->len = N;
    int64_t syms[5] = { s_apple, s_banana, s_cherry, s_date, s_elder };
    int64_t* sd = (int64_t*)ray_data(sv);
    for (int64_t i = 0; i < N; i++) sd[i] = syms[i % 5];

    ray_t* k = ray_i64(2);
    ray_t* res = ray_bot_fn(sv, k);
    TEST_ASSERT_NOT_NULL(res);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(ray_len(res), 2);

    /* Bot 2 asc = {apple, apple}: 'apple' appears at rows 0 and 5. */
    const int64_t r0 = ray_read_sym(ray_data(res), 0, res->type, res->attrs);
    const int64_t r1 = ray_read_sym(ray_data(res), 1, res->type, res->attrs);
    TEST_ASSERT_EQ_I(r0, s_apple);
    TEST_ASSERT_EQ_I(r1, s_apple);

    ray_release(res); ray_release(k); ray_release(sv);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* (top symvec K=N) — K==N → falls through to ray_desc_fn (full sort
 * over SYM), still a happy-path traverse. */
static test_result_t test_top_sym_k_eq_n(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t s_a = ray_sym_intern("aa", 2);
    int64_t s_b = ray_sym_intern("bb", 2);
    int64_t s_c = ray_sym_intern("cc", 2);

    int64_t N = 3;
    ray_t* sv = ray_sym_vec_new(RAY_SYM_W64, N);
    sv->len = N;
    int64_t* sd = (int64_t*)ray_data(sv);
    sd[0] = s_b; sd[1] = s_a; sd[2] = s_c;

    ray_t* k = ray_i64(3);
    ray_t* res = ray_top_fn(sv, k);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    if (ray_is_lazy(res)) res = ray_lazy_materialize(res);
    TEST_ASSERT_FALSE(RAY_IS_ERR(res));
    TEST_ASSERT_EQ_I(ray_len(res), 3);
    /* desc lex: cc, bb, aa */
    TEST_ASSERT_EQ_I(ray_read_sym(ray_data(res), 0, res->type, res->attrs), s_c);
    TEST_ASSERT_EQ_I(ray_read_sym(ray_data(res), 1, res->type, res->attrs), s_b);
    TEST_ASSERT_EQ_I(ray_read_sym(ray_data(res), 2, res->type, res->attrs), s_a);

    ray_release(res); ray_release(k); ray_release(sv);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* ══════════════════════════════════════════════════════════════════
 * MSD bucket sort — msd_radix_sort_run dispatches to
 * msd_bucket_sort_fn + bucket_lsb_sort only when both
 *   nrows  > 1,000,000   AND
 *   key_nbytes > 5       (range needs ≥6 bytes)
 * apply (sort.c:810).  Build a 1.1M-row I64 vec with a 56-bit value
 * range that ensures compute_key_nbytes returns ≥6, so we drop into
 * the MSD path with 256 buckets and per-bucket LSB radix.
 * ══════════════════════════════════════════════════════════════════ */

static test_result_t test_sort_msd_bucket_i64(void) {
    ray_heap_init();
    ray_sym_init();

    /* Just over 1M rows so we exceed the `n > 1000000` gate. */
    const int64_t N = 1000001;
    ray_t* vec = ray_vec_new(RAY_I64, N);
    TEST_ASSERT_NOT_NULL(vec);
    int64_t* d = (int64_t*)ray_data(vec);

    /* Spread values across ~2^56 so the encoded key_nbytes is 7,
     * tripping the n_bytes > 5 gate.  Use a simple deterministic
     * pseudo-random pattern that's neither sorted nor reverse-sorted. */
    const int64_t big = (int64_t)1 << 56;
    for (int64_t i = 0; i < N; i++) {
        /* Mix bits in the upper 7 bytes so every key_nbytes byte is
         * non-uniform → no MSD-uniform fallback. */
        uint64_t m = (uint64_t)(i * 2654435761ULL);
        d[i] = (int64_t)(m % (uint64_t)big);
    }
    vec->len = N;

    uint8_t desc = 0;
    ray_t* result = ray_sort(&vec, &desc, NULL, 1, N);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_len(result), N);

    /* Verify ascending order at sparse checkpoints; full O(n) scan is
     * also fine but costly.  Walk every 137th element (coprime with
     * 64 / 128 / 256) so we land on every bucket boundary class. */
    const int64_t* r = (const int64_t*)ray_data(result);
    int64_t prev = r[0];
    for (int64_t i = 137; i < N; i += 137) {
        TEST_ASSERT_FMT(r[i] >= prev,
                        "msd asc out of order at %lld: %lld < %lld",
                        (long long)i, (long long)r[i], (long long)prev);
        prev = r[i];
    }
    /* Sanity: adjacent pairs at start and end. */
    TEST_ASSERT_TRUE(r[1] >= r[0]);
    TEST_ASSERT_TRUE(r[N-1] >= r[N-2]);

    ray_release(result);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* MSD bucket sort, descending — same path, exercises the desc branch
 * of radix_encode_fn that feeds the bucketed sort.  Smaller checks
 * keep runtime moderate. */
static test_result_t test_sort_msd_bucket_i64_desc(void) {
    ray_heap_init();
    ray_sym_init();

    const int64_t N = 1000001;
    ray_t* vec = ray_vec_new(RAY_I64, N);
    int64_t* d = (int64_t*)ray_data(vec);

    /* Same big spread as asc test, different seed. */
    const int64_t big = (int64_t)1 << 56;
    for (int64_t i = 0; i < N; i++) {
        uint64_t m = (uint64_t)((i + 17) * 2246822519ULL);
        d[i] = (int64_t)(m % (uint64_t)big);
    }
    vec->len = N;

    uint8_t desc = 1;
    ray_t* result = ray_sort(&vec, &desc, NULL, 1, N);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_len(result), N);

    const int64_t* r = (const int64_t*)ray_data(result);
    int64_t prev = r[0];
    for (int64_t i = 211; i < N; i += 211) {
        TEST_ASSERT_FMT(r[i] <= prev,
                        "msd desc out of order at %lld: %lld > %lld",
                        (long long)i, (long long)r[i], (long long)prev);
        prev = r[i];
    }

    ray_release(result);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* gather_by_idx W8 SYM path (eval.c line 1146, case 1)
 * A RAY_SYM_W8 vec (IDs stored as uint8_t) sorted via ray_sort forces
 * the SYM branch of gather_by_idx to take the esz==1 / case-1 path.
 * A fresh sym table keeps all IDs ≤ 3 so ray_sym_dict_width returns W8. */
static test_result_t test_sort_sym_w8_gather(void) {
    ray_heap_init();
    ray_sym_init();

    int64_t s_a = ray_sym_intern("ga", 2);
    int64_t s_b = ray_sym_intern("gb", 2);
    int64_t s_c = ray_sym_intern("gc", 2);

    /* IDs 1, 2, 3 — all ≤ 255 → W8 storage */
    const int64_t N = 6;
    ray_t* sv = ray_sym_vec_new(RAY_SYM_W8, N);
    TEST_ASSERT_NOT_NULL(sv);
    sv->len = N;
    uint8_t* d = (uint8_t*)ray_data(sv);
    /* Unsorted: c, a, b, c, a, b */
    d[0] = (uint8_t)s_c;
    d[1] = (uint8_t)s_a;
    d[2] = (uint8_t)s_b;
    d[3] = (uint8_t)s_c;
    d[4] = (uint8_t)s_a;
    d[5] = (uint8_t)s_b;

    uint8_t asc_flag = 0;
    ray_t* result = ray_sort(&sv, &asc_flag, NULL, 1, N);
    TEST_ASSERT_NOT_NULL(result);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(ray_len(result), N);
    TEST_ASSERT_TRUE(RAY_IS_SYM(result->type));

    /* Sorted asc: a, a, b, b, c, c */
    const uint8_t* r = (const uint8_t*)ray_data(result);
    TEST_ASSERT_EQ_I(r[0], (uint8_t)s_a);
    TEST_ASSERT_EQ_I(r[1], (uint8_t)s_a);
    TEST_ASSERT_EQ_I(r[2], (uint8_t)s_b);
    TEST_ASSERT_EQ_I(r[3], (uint8_t)s_b);
    TEST_ASSERT_EQ_I(r[4], (uint8_t)s_c);
    TEST_ASSERT_EQ_I(r[5], (uint8_t)s_c);

    ray_release(result);
    ray_release(sv);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Both sides of the comparison budget must retain the typed SYM-first
 * route. Signed secondary values and a late secondary inversion exercise
 * its raw-i64 compare and the borrowed-rank path after many symbol runs. */
static test_result_t test_sorted_sym_i64_probe(void) {
    ray_heap_init(); ray_sym_init();
    int64_t* ids = calloc(2048, sizeof(*ids));
    TEST_ASSERT_NOT_NULL(ids);
    for (int i = 2047; i >= 0; i--) {
        char name[32]; int len = snprintf(name, sizeof(name), "typed-%04d", i);
        ids[i] = ray_sym_intern(name, (size_t)len);
    }
    int64_t sn = ray_sym_intern("s", 1), tn = ray_sym_intern("t", 1);
    int64_t rn = ray_sym_intern("row", 3);
    int64_t key_ids[] = {sn, tn};
    ray_t* keys = ray_vec_from_raw(RAY_SYM, key_ids, 2);
    const int8_t types[] = {RAY_I64, RAY_TIMESTAMP};
    for (int type = 0; type < 2; type++) {
        for (int busy = 0; busy < 2; busy++) {
            int64_t runs = busy ? 2048 : 100, run_rows = busy ? 100 : 2000;
            int64_t n = runs * run_rows;
            for (int inversion = 0; inversion < 2; inversion++) {
                ray_t* sym = ray_vec_new(RAY_SYM, n);
                ray_t* time = ray_vec_new(types[type], n);
                ray_t* row = ray_vec_new(RAY_I64, n);
                sym->len = time->len = row->len = n;
                for (int64_t i = 0; i < n; i++) {
                    ((int64_t*)ray_data(sym))[i] = ids[i / run_rows];
                    ((int64_t*)ray_data(time))[i] = (i % run_rows - run_rows / 2) * 1000000;
                    ((int64_t*)ray_data(row))[i] = i;
                }
                if (inversion) ((int64_t*)ray_data(time))[n - 1] = ((int64_t*)ray_data(time))[n - 2] - 1;
                ray_t* table = ray_table_new(3);
                table = ray_table_add_col(table, sn, sym);
                table = ray_table_add_col(table, tn, time);
                table = ray_table_add_col(table, rn, row);
                ray_t* result = ray_xasc_fn(table, keys);
                TEST_ASSERT_NOT_NULL(result);
                TEST_ASSERT_FALSE(RAY_IS_ERR(result));
                TEST_ASSERT_EQ_I(ray_table_nrows(result), n);
                ray_t* os = ray_table_get_col(result, sn);
                ray_t* ot = ray_table_get_col(result, tn);
                ray_t* orow = ray_table_get_col(result, rn);
                for (int64_t i = 0; i < n; i++) {
                    int64_t r = inversion && i >= n - 2 ? (i == n - 2 ? n - 1 : n - 2) : i;
                    TEST_ASSERT_EQ_I(((int64_t*)ray_data(orow))[i], r);
                    TEST_ASSERT_EQ_I(ray_read_sym(ray_data(os), i, os->type, os->attrs), ids[r / run_rows]);
                    TEST_ASSERT_EQ_I(((int64_t*)ray_data(ot))[i], ((int64_t*)ray_data(time))[r]);
                }
                ray_release(result); ray_release(table);
                ray_release(sym); ray_release(time); ray_release(row);
            }
        }
    }
    free(ids); ray_release(keys);
    ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* A large late-used constant/low-transition key must finish the probe,
 * rather than resolving an entire intern prefix merely for passing 64K. */
static test_result_t test_sorted_large_constant_symbols(void) {
    ray_heap_init(); ray_sym_init();
    for (int i = 0; i < 70000; i++) {
        char name[40]; int len = snprintf(name, sizeof(name), "constant-padding-%d", i);
        ray_sym_intern(name, (size_t)len);
    }
    int64_t z = ray_sym_intern("constant-z", 10);
    int64_t a = ray_sym_intern("constant-a", 10);
    TEST_ASSERT_TRUE(a > 65536);
    int64_t sn = ray_sym_intern("s", 1), tn = ray_sym_intern("t", 1);
    int64_t rn = ray_sym_intern("row", 3);
    int64_t key_ids[] = {tn, sn};
    ray_t* one_key = make_sym_atom(sn);
    ray_t* two_keys = ray_vec_from_raw(RAY_SYM, key_ids, 2);
    const int64_t n = RAY_PARALLEL_THRESHOLD + 1;
    for (int desc = 0; desc < 2; desc++) {
        for (int kind = 0; kind < 3; kind++) {
            ray_t* sym = ray_vec_new(RAY_SYM, n);
            ray_t* time = ray_vec_new(RAY_I64, n);
            ray_t* row = ray_vec_new(RAY_I64, n);
            sym->len = time->len = row->len = n;
            for (int64_t i = 0; i < n; i++) {
                bool first = kind == 2 ? i % 2 == 0 : i < n / 2;
                ((int64_t*)ray_data(sym))[i] = kind == 0 ? a : (first ? (desc ? z : a) : (desc ? a : z));
                ((int64_t*)ray_data(time))[i] = desc ? n - 1 - i : i;
                ((int64_t*)ray_data(row))[i] = i;
            }
            ray_t* table = ray_table_new(3);
            table = ray_table_add_col(table, sn, sym);
            table = ray_table_add_col(table, tn, time);
            table = ray_table_add_col(table, rn, row);
            ray_t* keys = kind == 2 ? two_keys : one_key;
            ray_t* result = desc ? ray_xdesc_fn(table, keys) : ray_xasc_fn(table, keys);
            TEST_ASSERT_NOT_NULL(result);
            TEST_ASSERT_FALSE(RAY_IS_ERR(result));
            if (kind != 2) TEST_ASSERT_TRUE(result == table);
            TEST_ASSERT_EQ_I(ray_table_nrows(result), n);
            ray_t* result_rows = ray_table_get_col(result, rn);
            ray_t* result_syms = ray_table_get_col(result, sn);
            for (int64_t i = 0; i < n; i++) {
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(result_rows))[i], i);
                TEST_ASSERT_EQ_I(ray_read_sym(ray_data(result_syms), i, result_syms->type, result_syms->attrs), ((int64_t*)ray_data(sym))[i]);
            }
            ray_release(result); ray_release(table);
            ray_release(sym); ray_release(time); ray_release(row);
        }
    }
    ray_release(one_key); ray_release(two_keys);
    ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* The query/partition helper is also callable with an unbounded key
 * count. All keys tie, forcing it to visit the entire heap-backed list. */
static test_result_t test_sorted_many_repeated_keys(void) {
    ray_heap_init(); ray_sym_init();
    const int64_t n_keys = 300000;
    int64_t id = ray_sym_intern("repeated-key", 12);
    int64_t values[] = {id, id};
    ray_t* sym = ray_vec_from_raw(RAY_SYM, values, 2);
    ray_t** cols = calloc((size_t)n_keys, sizeof(*cols));
    TEST_ASSERT_NOT_NULL(cols);
    for (int64_t k = 0; k < n_keys; k++) cols[k] = sym;
    TEST_ASSERT_TRUE(ray_key_cols_sorted(cols, n_keys, 0, 2));
    TEST_ASSERT_TRUE(ray_key_cols_sorted(cols, n_keys, 1, 2));
    free(cols); ray_release(sym);
    ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* A late inversion must lend prepared ranks to the real sort without
 * freeing them too early; early/small cases avoid precheck rank setup.
 * Row identities independently verify stability of the repeated keys. */
static test_result_t test_unsorted_symbol_rank_reuse(void) {
    ray_heap_init(); ray_sym_init();
    int64_t z = ray_sym_intern("reuse-z", 7);
    int64_t a = ray_sym_intern("reuse-a", 7);
    int64_t ts_name = ray_sym_intern("reuse-time", 10);
    int64_t sym_name = ray_sym_intern("reuse-sym", 9);
    int64_t row_name = ray_sym_intern("reuse-row", 9);
    int64_t key_ids[] = {ts_name, sym_name};
    ray_t* keys = ray_vec_from_raw(RAY_SYM, key_ids, 2);
    for (int desc = 0; desc < 2; desc++) {
        for (int kind = 0; kind < 3; kind++) {
            int64_t n = kind == 0 ? 8 : 200000;
            int64_t block = kind == 0 ? n : 100;
            int64_t inversion = (kind == 2 ? n - block : 0) + block / 2 - 1;
            ray_t* sym = ray_vec_new(RAY_SYM, n);
            ray_t* time = ray_vec_new(RAY_I64, n);
            ray_t* row = ray_vec_new(RAY_I64, n);
            sym->len = time->len = row->len = n;
            for (int64_t i = 0; i < n; i++) {
                bool first = i % block < block / 2;
                ((int64_t*)ray_data(sym))[i] = first ? (desc ? z : a) : (desc ? a : z);
                ((int64_t*)ray_data(time))[i] = (desc ? n - 1 - i : i) / block;
                ((int64_t*)ray_data(row))[i] = i;
            }
            int64_t* sv = ray_data(sym);
            int64_t swap = sv[inversion];
            sv[inversion] = sv[inversion + 1]; sv[inversion + 1] = swap;
            ray_t* table = ray_table_new(3);
            table = ray_table_add_col(table, ts_name, time);
            table = ray_table_add_col(table, sym_name, sym);
            table = ray_table_add_col(table, row_name, row);
            ray_t* result = desc ? ray_xdesc_fn(table, keys) : ray_xasc_fn(table, keys);
            TEST_ASSERT_NOT_NULL(result);
            TEST_ASSERT_FALSE(RAY_IS_ERR(result));
            TEST_ASSERT_EQ_I(ray_table_nrows(result), n);
            ray_t* out_sym = ray_table_get_col(result, sym_name);
            ray_t* out_row = ray_table_get_col(result, row_name);
            for (int64_t i = 0; i < n; i++) {
                bool first = i % block < block / 2;
                int64_t expected_sym = first ? (desc ? z : a) : (desc ? a : z);
                int64_t expected_row = i == inversion ? i + 1 : (i == inversion + 1 ? i - 1 : i);
                TEST_ASSERT_EQ_I(ray_read_sym(ray_data(out_sym), i, out_sym->type, out_sym->attrs), expected_sym);
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(out_row))[i], expected_row);
            }
            ray_release(result); ray_release(table);
            ray_release(sym); ray_release(time); ray_release(row);
        }
    }
    ray_release(keys);
    ray_sym_destroy(); ray_heap_destroy();
    PASS();
}

/* A column holding two ids high in a large vocabulary: the ranks cover
 * the two ids alone (no vocabulary-sized LUT, no density refusal), and the
 * sortedness shortcut still holds. Intern padding BEFORE the used names. */
static test_result_t test_sorted_symbol_sparse_fallback(void) {
    ray_heap_init();
    ray_sym_init();
    for (int i = 0; i < 70000; i++) {
        char name[40];
        int len = snprintf(name, sizeof(name), "unused-rank-padding-%d", i);
        ray_sym_intern(name, (size_t)len);
    }
    int64_t z = ray_sym_intern("late-z", 6);
    int64_t a = ray_sym_intern("late-a", 6);
    TEST_ASSERT_TRUE(a > 65536 && z > 65536);
    int64_t values[] = {a, a, a, a, z, z, z, z};
    ray_t* sym = ray_vec_from_raw(RAY_SYM, values, 8);
    ray_t* hdr = NULL;
    const ray_sym_rank_t* rk = build_sym_rank(sym, 8, &hdr);
    TEST_ASSERT_NOT_NULL(rk);
    TEST_ASSERT_NOT_NULL(hdr);
    TEST_ASSERT_EQ_I(rk->n, 2);
    TEST_ASSERT_EQ_I(ray_sym_rank_of(rk, (uint32_t)a), 0);   /* "late-a" < "late-z" */
    TEST_ASSERT_EQ_I(ray_sym_rank_of(rk, (uint32_t)z), 1);
    scratch_free(hdr);
    TEST_ASSERT_TRUE(ray_key_cols_sorted(&sym, 1, 0, 8));
    TEST_ASSERT_FALSE(ray_key_cols_sorted(&sym, 1, 1, 8));
    int64_t name = ray_sym_intern("sparse-key", 10);
    ray_t* keys = make_sym_atom(name);
    ray_t* table = ray_table_new(1);
    table = ray_table_add_col(table, name, sym);
    ray_t* result = ray_xasc_fn(table, keys);
    TEST_ASSERT_TRUE(result == table); /* shortcut retained, not a full sort */
    ray_release(result);
    int64_t* data = ray_data(sym);
    for (int i = 0; i < 8; i++) data[i] = i < 4 ? z : a;
    TEST_ASSERT_TRUE(ray_key_cols_sorted(&sym, 1, 1, 8));
    result = ray_xdesc_fn(table, keys);
    TEST_ASSERT_TRUE(result == table);
    ray_release(result);
    data[7] = z;
    TEST_ASSERT_FALSE(ray_key_cols_sorted(&sym, 1, 1, 8));
    ray_release(table);
    ray_release(keys);
    ray_release(sym);

    /* Within the LUT budget, repeated constant segments still need only
     * the equal-ID scan; ray_key_cols_sorted must not build dense ranks. */
    ray_t* constant = ray_vec_new(RAY_SYM, 10000);
    constant->len = 10000;
    data = ray_data(constant);
    for (int i = 0; i < 10000; i++) data[i] = a;
    for (int i = 0; i < 20; i++)
        TEST_ASSERT_TRUE(ray_key_cols_sorted(&constant, 1, i % 2, 10000));
    ray_release(constant);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* Lexical rank checks must not compare raw intern order. Exercise the
 * generic and specialized key orders, both directions, and a late inversion
 * beyond a dispatch boundary. The runner's pool supplies parallel coverage. */
static test_result_t test_sorted_symbol_rank_check(void) {
    ray_heap_init();
    ray_sym_init();
    int64_t z = ray_sym_intern("rank-z", 6);
    int64_t a = ray_sym_intern("rank-a", 6);
    TEST_ASSERT_TRUE(z < a);
    const int64_t n = 200000;
    ray_t* sym = ray_vec_new(RAY_SYM, n);
    ray_t* time = ray_vec_new(RAY_I64, n);
    sym->len = time->len = n;
    int64_t* sv = ray_data(sym);
    int64_t* tv = ray_data(time);
    ray_t* cols[] = {time, sym};
    for (int direction = 0; direction < 2; direction++) {
        for (int64_t i = 0; i < n; i++) {
            int64_t j = direction ? n - 1 - i : i;
            tv[i] = j / 2;
            sv[i] = j % 2 ? z : a;
        }
        TEST_ASSERT_TRUE(ray_key_cols_sorted(cols, 2, direction, n));
        TEST_ASSERT_FALSE(ray_key_cols_sorted(cols, 2, !direction, n));
        /* Swap a same-time symbol pair late in the column. */
        int64_t v = sv[n - 2]; sv[n - 2] = sv[n - 1]; sv[n - 1] = v;
        TEST_ASSERT_FALSE(ray_key_cols_sorted(cols, 2, direction, n));
        cols[0] = sym; cols[1] = time;
        for (int64_t i = 0; i < n; i++) {
            int64_t j = direction ? n - 1 - i : i;
            sv[i] = j < n / 2 ? a : z;
            tv[i] = j % (n / 2);
        }
        TEST_ASSERT_TRUE(ray_key_cols_sorted(cols, 2, direction, n));
        tv[n - 1] = direction ? n : -1;
        TEST_ASSERT_FALSE(ray_key_cols_sorted(cols, 2, direction, n));
        cols[0] = time; cols[1] = sym;
    }
    /* Symbol nulls must still decline the shortcut, even for one row. */
    int64_t null_id = 0;
    ray_t* nullable = ray_vec_from_raw(RAY_SYM, &null_id, 1);
    TEST_ASSERT_FALSE(ray_key_cols_sorted(&nullable, 1, 0, 1));
    ray_release(nullable);
    ray_release(time);
    ray_release(sym);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* A valid TIME slice makes the incorrect 64-bit read reproducible without
 * relying on allocation padding: packed adjacent backing pairs look ordered,
 * while the two logical 32-bit TIME cells are descending. Exercise both users
 * of sorted_check_fn, and aligned/non-8-byte-aligned zero-copy views. */
static test_result_t test_time_key_width(void) {
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    TEST_ASSERT_NOT_NULL(rt);
    for (int negative = 0; negative < 2; negative++) {
        for (int64_t offset = 0; offset < 2; offset++) {
            int32_t raw[5] = {42, 42, 42, 42, 42};
            raw[offset] = negative ? -1000 : 2000;
            raw[offset + 1] = negative ? -2000 : 1000;
            raw[offset + 2] = negative ? -1000 : 3000;
            raw[offset + 3] = negative ? -1000 : 2000;
            ray_t* parent = ray_vec_from_raw(RAY_TIME, raw, offset + 4);
            TEST_ASSERT_TRUE(parent && !RAY_IS_ERR(parent));
            ray_t* times = ray_vec_slice(parent, offset, 2);
            TEST_ASSERT_TRUE(times && !RAY_IS_ERR(times));
            TEST_ASSERT_TRUE((times->attrs & RAY_ATTR_SLICE) != 0);
            ray_t* syms = ray_eval_str("[a a]");
            TEST_ASSERT_TRUE(syms && !RAY_IS_ERR(syms) && syms->type == RAY_SYM && syms->len == 2);
            ray_t* cols[] = {syms, times};
            TEST_ASSERT_FALSE(ray_key_cols_sorted(cols, 2, 0, 2));
            TEST_ASSERT_TRUE(ray_key_cols_sorted(cols, 2, 1, 2));
            ray_t* table = ray_table_new(2);
            TEST_ASSERT_TRUE(table && !RAY_IS_ERR(table));
            table = ray_table_add_col(table, ray_sym_intern("s", 1), syms);
            TEST_ASSERT_TRUE(table && !RAY_IS_ERR(table));
            table = ray_table_add_col(table, ray_sym_intern("t", 1), times);
            TEST_ASSERT_TRUE(table && !RAY_IS_ERR(table));
            ray_t* keys = ray_eval_str("[s t]");
            TEST_ASSERT_TRUE(keys && !RAY_IS_ERR(keys));
            ray_t* out = ray_xasc_fn(table, keys);
            TEST_ASSERT_TRUE(out && !RAY_IS_ERR(out));
            ray_t* got = ray_table_col(out, ray_sym_intern("t", 1));
            TEST_ASSERT_TRUE(got && !RAY_IS_ERR(got) && got->type == RAY_TIME && got->len == 2);
            TEST_ASSERT_EQ_I(((int32_t*)ray_data(got))[0], raw[offset + 1]);
            TEST_ASSERT_EQ_I(((int32_t*)ray_data(got))[1], raw[offset]);
            ray_t* sorted_cols[] = {syms, got};
            TEST_ASSERT_TRUE(ray_key_cols_sorted(sorted_cols, 2, 0, 2));
            TEST_ASSERT_FALSE(ray_key_cols_sorted(sorted_cols, 2, 1, 2));
            TEST_ASSERT_TRUE(memcmp(ray_data(parent), raw, (size_t)(offset + 4) * sizeof(int32_t)) == 0);
            ray_release(out); ray_release(keys); ray_release(table);
            ray_release(syms); ray_release(times); ray_release(parent);
        }
    }
    ray_runtime_destroy(rt);
    PASS();
}

/* The sole logical inversion straddles the usual 8192-row morsel edge.
 * Every adjacent pair in the wider backing view still looks increasing.
 * The test also runs correctly without background workers; eligibility does
 * not claim that every configured worker physically participated. */
static test_result_t test_time_key_width_parallel(void) {
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    TEST_ASSERT_NOT_NULL(rt);
    const int64_t n = RAY_PARALLEL_THRESHOLD + 1;
    const int64_t edge = (int64_t)RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS;
    TEST_ASSERT_TRUE(edge > 0 && edge < n);
    int32_t* raw = malloc((size_t)(2 * n) * sizeof(int32_t));
    TEST_ASSERT_NOT_NULL(raw);
    for (int64_t i = 0; i < 2 * n; i++) raw[i] = (int32_t)i;
    raw[edge - 1] = (int32_t)edge; raw[edge] = (int32_t)(edge - 1);
    ray_t* parent = ray_vec_from_raw(RAY_TIME, raw, 2 * n);
    free(raw);
    TEST_ASSERT_TRUE(parent && !RAY_IS_ERR(parent));
    ray_t* times = ray_vec_slice(parent, 0, n);
    TEST_ASSERT_TRUE(times && !RAY_IS_ERR(times) && (times->attrs & RAY_ATTR_SLICE));
    char expr[64];
    snprintf(expr, sizeof(expr), "(take [a] %lld)", (long long)n);
    ray_t* syms = ray_eval_str(expr);
    TEST_ASSERT_TRUE(syms && !RAY_IS_ERR(syms) && syms->type == RAY_SYM && syms->len == n);
    ray_t* cols[] = {syms, times};
    TEST_ASSERT_FALSE(ray_key_cols_sorted(cols, 2, 0, n));
    ray_t* table = ray_table_new(2);
    TEST_ASSERT_TRUE(table && !RAY_IS_ERR(table));
    table = ray_table_add_col(table, ray_sym_intern("s", 1), syms);
    TEST_ASSERT_TRUE(table && !RAY_IS_ERR(table));
    table = ray_table_add_col(table, ray_sym_intern("t", 1), times);
    TEST_ASSERT_TRUE(table && !RAY_IS_ERR(table));
    ray_t* keys = ray_eval_str("[s t]");
    TEST_ASSERT_TRUE(keys && !RAY_IS_ERR(keys));
    ray_t* out = ray_xasc_fn(table, keys);
    TEST_ASSERT_TRUE(out && !RAY_IS_ERR(out));
    ray_t* got = ray_table_col(out, ray_sym_intern("t", 1));
    TEST_ASSERT_TRUE(got && !RAY_IS_ERR(got) && got->type == RAY_TIME && got->len == n);
    const int32_t* data = ray_data(got);
    for (int64_t i = 0; i < n; i++) TEST_ASSERT_EQ_I(data[i], i);
    ray_t* sorted_cols[] = {syms, got};
    TEST_ASSERT_TRUE(ray_key_cols_sorted(sorted_cols, 2, 0, n));
    TEST_ASSERT_FALSE(ray_key_cols_sorted(sorted_cols, 2, 1, n));
    const int32_t* input = ray_data(parent);
    for (int64_t i = 0; i < 2 * n; i++) {
        int32_t expected = i == edge - 1 ? (int32_t)edge :
                           i == edge ? (int32_t)(edge - 1) : (int32_t)i;
        TEST_ASSERT_EQ_I(input[i], expected);
    }
    ray_release(out); ray_release(keys); ray_release(table);
    ray_release(syms); ray_release(times); ray_release(parent);
    ray_runtime_destroy(rt);
    PASS();
}

/* More than one morsel of unequal symbol boundaries spends the table
 * preparation budget. A late within-run TIME inversion must still reach
 * the same width-correct worker scan after ranks are prepared. */
static test_result_t test_time_key_width_rank_budget(void) {
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    TEST_ASSERT_NOT_NULL(rt);
    const int64_t n = RAY_PARALLEL_THRESHOLD + 1;
    ray_t* syms = ray_vec_new(RAY_SYM, n);
    ray_t* times = ray_vec_new(RAY_TIME, n);
    ray_t* rows = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_TRUE(syms && !RAY_IS_ERR(syms));
    TEST_ASSERT_TRUE(times && !RAY_IS_ERR(times));
    TEST_ASSERT_TRUE(rows && !RAY_IS_ERR(rows));
    syms->len = times->len = rows->len = n;
    int64_t* sd = ray_data(syms);
    int32_t* td = ray_data(times);
    int64_t* rd = ray_data(rows);
    int64_t sid = 0;
    for (int64_t i = 0; i < n; i++) {
        if ((i % 32) == 0) {
            char name[32];
            int len = snprintf(name, sizeof(name), "time-width-%04lld", (long long)(i / 32));
            sid = ray_sym_intern(name, (size_t)len);
        }
        sd[i] = sid; td[i] = (int32_t)((i % 32 - 16) * 1000); rd[i] = i;
    }
    ray_t* cols[] = {syms, times};
    TEST_ASSERT_TRUE(ray_key_cols_sorted(cols, 2, 0, n));
    int32_t tmp = td[n - 3]; td[n - 3] = td[n - 2]; td[n - 2] = tmp;
    TEST_ASSERT_FALSE(ray_key_cols_sorted(cols, 2, 0, n));
    ray_t* table = ray_table_new(3);
    TEST_ASSERT_TRUE(table && !RAY_IS_ERR(table));
    table = ray_table_add_col(table, ray_sym_intern("s", 1), syms);
    TEST_ASSERT_TRUE(table && !RAY_IS_ERR(table));
    table = ray_table_add_col(table, ray_sym_intern("t", 1), times);
    TEST_ASSERT_TRUE(table && !RAY_IS_ERR(table));
    table = ray_table_add_col(table, ray_sym_intern("r", 1), rows);
    TEST_ASSERT_TRUE(table && !RAY_IS_ERR(table));
    ray_t* keys = ray_eval_str("[s t]");
    TEST_ASSERT_TRUE(keys && !RAY_IS_ERR(keys));
    ray_t* out = ray_xasc_fn(table, keys);
    TEST_ASSERT_TRUE(out && !RAY_IS_ERR(out));
    ray_t* os = ray_table_col(out, ray_sym_intern("s", 1));
    ray_t* ot = ray_table_col(out, ray_sym_intern("t", 1));
    ray_t* rr = ray_table_col(out, ray_sym_intern("r", 1));
    TEST_ASSERT_TRUE(os && !RAY_IS_ERR(os) && os->len == n);
    TEST_ASSERT_TRUE(ot && !RAY_IS_ERR(ot) && ot->type == RAY_TIME && ot->len == n);
    TEST_ASSERT_TRUE(rr && !RAY_IS_ERR(rr) && rr->type == RAY_I64 && rr->len == n);
    for (int64_t i = 0; i < n; i++) {
        int64_t id = i == n - 3 ? n - 2 : i == n - 2 ? n - 3 : i;
        TEST_ASSERT_EQ_I(((int32_t*)ray_data(ot))[i], (i % 32 - 16) * 1000);
        TEST_ASSERT_EQ_I(((int64_t*)ray_data(rr))[i], id);
        TEST_ASSERT_EQ_I(ray_read_sym(ray_data(os), i, RAY_SYM, os->attrs), sd[i]);
        TEST_ASSERT_EQ_I(td[i], (id % 32 - 16) * 1000);
        TEST_ASSERT_EQ_I(rd[i], i);
    }
    ray_t* sorted[] = {os, ot};
    TEST_ASSERT_TRUE(ray_key_cols_sorted(sorted, 2, 0, n));
    ray_release(out); ray_release(keys); ray_release(table);
    ray_release(syms); ray_release(times); ray_release(rows);
    ray_runtime_destroy(rt);
    PASS();
}

/* A FILE-domain SYM key over a vocabulary larger than the column, from a
 * plain and from an FSST-compressed symfile: the ranks are read straight
 * from the file (no entry becomes a retained atom), and the order is the
 * strings' order — checked against the strings the test interned, not
 * through the domain — with equal ids in row order.  Shape 0 holds ~150k
 * distinct ids (parallel ranking), 1 holds 300 ids spread over the file,
 * 2 the first 200 ids only: few ids against the rows, so every id up to
 * the largest is ranked without the marking pass. */
#define SYMRANK_VOCAB 200000
#define SYMRANK_ROWS  150000
static int symrank_gen(int64_t i, char* buf) {
    /* intern order unrelated to string order; odd entries share a
     * 40-byte prefix, past the 32 bytes a sort key packs */
    int64_t x = (i * 7919) % 200003;
    return (i & 1) ? snprintf(buf, 96, "shared-prefix-longer-than-the-packed-key-%lld", (long long)x)
                   : snprintf(buf, 96, "w%lld", (long long)x);
}
static void symrank_clean(const char* p) {
    char b[512];
    unlink(p);
    snprintf(b, sizeof(b), "%s.lk", p); unlink(b);
    snprintf(b, sizeof(b), "%s.ix", p); unlink(b);
    snprintf(b, sizeof(b), "%s.ixh", p); unlink(b);
}
/* position -> the string interned there ("" at 0) */
static int symrank_at(int64_t pos, char* buf) {
    if (pos == 0) { buf[0] = 0; return 0; }
    return symrank_gen(pos - 1, buf);
}
static int symrank_cmp_pos(int64_t a, int64_t b) {
    char ba[96], bb[96];
    int la = symrank_at(a, ba), lb = symrank_at(b, bb);
    int m = la < lb ? la : lb;
    int c = memcmp(ba, bb, (size_t)m);
    return c ? c : (la > lb) - (la < lb);
}
static test_result_t test_sym_rank_file_vocab(void) {
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    TEST_ASSERT_NOT_NULL(rt);
    const char* p = ray_test_tmp("/tmp/rayforce_test_sort_symrank");
    char buf[96];
    for (int z = 0; z < 2; z++) {
        symrank_clean(p);
        ray_sym_domain_t* d = ray_sym_domain_open_or_create(p);
        TEST_ASSERT_NOT_NULL(d);
        for (int64_t i = 0; i < SYMRANK_VOCAB; i++) {
            int l = symrank_gen(i, buf);
            TEST_ASSERT_EQ_I(ray_sym_domain_intern(d, buf, (size_t)l), i + 1);
        }
        TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, false), RAY_OK);
        ray_sym_domain_release(d);
        if (z) {
            TEST_ASSERT_EQ_I(ray_sym_domain_compress(p), RAY_OK);
            FILE* f = fopen(p, "rb");
            char magic[4] = {0};
            TEST_ASSERT_NOT_NULL(f);
            TEST_ASSERT_EQ_I(fread(magic, 1, 4, f), 4);
            fclose(f);
            TEST_ASSERT_TRUE(memcmp(magic, "STRZ", 4) == 0);
        }
        d = ray_sym_domain_open(p);
        TEST_ASSERT_NOT_NULL(d);
        for (int few = 0; few < 3; few++) {
            ray_t* k = ray_sym_vec_new(RAY_SYM_W64, SYMRANK_ROWS);
            ray_t* r = ray_vec_new(RAY_I64, SYMRANK_ROWS);
            TEST_ASSERT_TRUE(k && !RAY_IS_ERR(k) && r && !RAY_IS_ERR(r));
            k->len = r->len = SYMRANK_ROWS;
            int64_t* kd = (int64_t*)ray_data(k);
            int64_t* rd = (int64_t*)ray_data(r);
            for (int64_t i = 0; i < SYMRANK_ROWS; i++) {
                int64_t pos = few == 2 ? 1 + (i * 7) % 200
                            : few ? 1 + ((i % 300) * 661) % SYMRANK_VOCAB
                                  : 1 + (i * 48271) % SYMRANK_VOCAB;
                kd[i] = i % 53 == 0 ? 0 : pos;
                rd[i] = i % 5;
            }
            ray_sym_domain_retain(d);
            k->sym_domain = d;
            int64_t m0 = ray_sym_domain_test_materialized();
            for (int desc = 0; desc < 2; desc++) {
                /* the SYM key alone, then (r, k): composite radix */
                for (int multi = 0; multi < 2; multi++) {
                    ray_t* cols[2] = { multi ? r : k, k };
                    uint8_t descs[2] = { (uint8_t)desc, (uint8_t)desc };
                    ray_t* idx = ray_sort_indices(cols, descs, NULL, (uint8_t)(1 + multi),
                                                  SYMRANK_ROWS);
                    TEST_ASSERT_TRUE(idx && !RAY_IS_ERR(idx));
                    const int64_t* ix = (const int64_t*)ray_data(idx);
                    for (int64_t i = 1; i < SYMRANK_ROWS; i++) {
                        int64_t a = ix[i - 1], b = ix[i];
                        int c = multi ? (rd[a] > rd[b]) - (rd[a] < rd[b]) : 0;
                        if (c == 0) c = symrank_cmp_pos(kd[a], kd[b]);
                        if (desc) c = -c;
                        TEST_ASSERT_TRUE(c < 0 || (c == 0 && a < b));
                    }
                    ray_release(idx);
                }
            }
            TEST_ASSERT_EQ_I(ray_sym_domain_test_materialized(), m0);
            ray_release(k);
            ray_release(r);
        }
        ray_sym_domain_release(d);
    }
    symrank_clean(p);
    ray_runtime_destroy(rt);
    PASS();
}

/* Cancellation inside a parallel string sort (STR) and a SYM rank build.
 * A cancelled query's pool skips every later dispatch, so per-task output
 * (histograms, offsets, common-prefix lengths, per-chunk counts and string
 * statistics) is never written.  (iasc W) runs once per dispatch it makes,
 * the cancel landing right before that dispatch, over blocks filled with
 * garbage (ray_heap_test_scribble): every run answers `cancel` until the
 * one armed past the sort's last dispatch, which answers the reference.
 * Under the pool's flag alone every one of those runs answers `cancel`.
 * The strings run past the packed key and fall in two heads, so the
 * string sort partitions its large buckets again. */
static test_result_t test_sort_strings_cancel_at_dispatch(void) {
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    TEST_ASSERT_NOT_NULL(rt);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    static const char* const mk[2] = {
        "(set W (as 'STR (map (fn [x] (format \"%%\" (if (== 0 (% x 2)) \"the-very-long-shared-prefix-of-forty-bytes-\" \"tho-very-long-shared-prefix-of-forty-bytes-\") x)) (% (* (til 200000) 7919) 1000003))))",
        "(set W (as 'SYM (map (fn [x] (format \"%%\" (if (== 0 (% x 2)) \"the-very-long-shared-prefix-of-forty-bytes-\" \"tho-very-long-shared-prefix-of-forty-bytes-\") x)) (% (* (til 200000) 7919) 1000003))))",
    };
    for (int s = 0; s < 2; s++) {
        ray_t* w = ray_eval_str(mk[s]);
        TEST_ASSERT_TRUE(w && !RAY_IS_ERR(w));
        ray_release(w);
        ray_t* ref = ray_eval_str("(iasc W)");
        TEST_ASSERT_TRUE(ref && !RAY_IS_ERR(ref) && ref->len == 200000);
        ray_heap_test_scribble(true);
        int last = 0;
        for (int mode = 0; mode < 2; mode++) {
            for (int k = 1; k <= 400 && (mode == 0 ? last == 0 : k < last); k++) {
                ray_pool_test_cancel_at((uint32_t)k, mode == 1);
                ray_t* r = ray_eval_str("(iasc W)");
                ray_pool_test_cancel_at(0, false);
                ray_clear_interrupt();
                bool err = r && RAY_IS_ERR(r);
                bool is_cancel = err && strcmp(ray_err_code(r), "cancel") == 0;
                bool same = r && !err && r->len == ref->len &&
                            memcmp(ray_data(r), ray_data(ref), (size_t)r->len * 8) == 0;
                if (r) ray_release(r);
                if (!(is_cancel || (mode == 0 && same))) ray_heap_test_scribble(false);
                TEST_ASSERT_FMT(is_cancel || (mode == 0 && same),
                                "shape %d mode %d, cancel before dispatch %d: %s",
                                s, mode, k, err ? "an error other than cancel"
                                                : "an answer that is not the sort's");
                if (mode == 0 && same) last = k;
            }
            if (mode == 0) {
                if (last <= 1) ray_heap_test_scribble(false);
                /* the sort dispatched (several times), and a cancel before
                 * each dispatch answered cancel within the bound */
                TEST_ASSERT_FMT(last > 1, "shape %d: no run answered within 400 dispatches (%d)", s, last);
            }
        }
        ray_heap_test_scribble(false);
        ray_release(ref);
    }
    ray_runtime_destroy(rt);
    PASS();
}

/* ─── Entry table ────────────────────────────────────────────────── */


/* ---- A cancel landing at any dispatch of a sort --------------------------
 * The pool skips every task of a cancelled dispatch, so a sort's histogram,
 * scatter, key build or encode leaves its output unwritten.  The sort used
 * to answer the permutation anyway: iasc and idesc a wrong one, rank wrote
 * through it, the string sort read strings through rows it never wrote, the
 * multi-key rank compose wrote through an inner permutation, and the gather
 * of a sorted select added up counts it never wrote.  Each query here is
 * cancelled at its k-th dispatch, by a cancel request and by the pool's
 * flag alone, with fresh blocks scribbled, and must answer either cancel or
 * the right result, leaving no block behind.  A GUID key and a window over
 * a string key take the merge sort, whose rounds after a cancelled one
 * merged through its unwritten output. */
#define SC_N 300000
#define SC_M 20000    /* the merge sort's rows: past its parallel threshold */
static int64_t g_sc_keys[SC_N];
static uint64_t g_sc_word;   /* the scribble's word, 0 for 0xA5 */

/* Blocks live over every heap: a worker's block the main thread frees
 * counts its alloc on one heap and its free on another. */
static int64_t sc_live_blocks(void) {
    int64_t live = 0;
    for (int h = 0; h < RAY_HEAP_REGISTRY_SIZE; h++) {
        ray_heap_t* hp = ray_heap_registry[h];
        if (hp) live += (int64_t)hp->stats.alloc_count - (int64_t)hp->stats.free_count;
    }
    return live;
}

static bool sc_perm_ok(ray_t* idx, int64_t n, bool desc) {
    if (!idx || RAY_IS_ERR(idx) || idx->type != RAY_I64 || idx->len != n) return false;
    const int64_t* d = (const int64_t*)ray_data(idx);
    uint8_t* seen = calloc((size_t)n, 1);
    bool ok = seen != NULL;
    for (int64_t i = 0; ok && i < n; i++) {
        if (d[i] < 0 || d[i] >= n || seen[d[i]]) { ok = false; break; }
        seen[d[i]] = 1;
        if (i && (desc ? g_sc_keys[d[i - 1]] < g_sc_keys[d[i]]
                       : g_sc_keys[d[i - 1]] > g_sc_keys[d[i]])) ok = false;
    }
    free(seen);
    return ok;
}

/* rank is the inverse of iasc: its inverse must be an ascending permutation */
static bool sc_rank_ok(ray_t* r, int64_t n) {
    if (!r || RAY_IS_ERR(r) || r->type != RAY_I64 || r->len != n) return false;
    ray_t* inv = ray_vec_new(RAY_I64, n);
    if (!inv || RAY_IS_ERR(inv)) return false;
    inv->len = n;
    int64_t* p = (int64_t*)ray_data(inv);
    for (int64_t i = 0; i < n; i++) p[i] = -1;
    const int64_t* d = (const int64_t*)ray_data(r);
    bool ok = true;
    for (int64_t i = 0; ok && i < n; i++) {
        if (d[i] < 0 || d[i] >= n || p[d[i]] >= 0) ok = false;
        else p[d[i]] = i;
    }
    ok = ok && sc_perm_ok(inv, n, false);
    ray_release(inv);
    return ok;
}

static bool sc_col_sorted(ray_t* tbl, const char* name, int64_t n) {
    if (!tbl || RAY_IS_ERR(tbl)) return false;
    ray_t* c = ray_table_col(tbl, ray_sym_intern(name, strlen(name)));
    if (!c || c->type != RAY_F64 || c->len != n) return false;
    const double* d = (const double*)ray_data(c);
    for (int64_t i = 1; i < n; i++) if (d[i - 1] > d[i]) return false;
    return true;
}

/* the window's max of v over each (k, g) partition, row by row */
static bool sc_win_ok(ray_t* r, int64_t n) {
    if (!r || RAY_IS_ERR(r)) return false;
    ray_t* c = ray_table_col(r, ray_sym_intern("mx", 2));
    if (!c || c->type != RAY_I64 || c->len != n) return false;
    static int64_t mx[1000][7];
    for (int a = 0; a < 1000; a++) for (int b = 0; b < 7; b++) mx[a][b] = -1;
    for (int64_t i = 0; i < n; i++) {
        int64_t* m = &mx[g_sc_keys[i] % 1000][i % 7];
        if (i > *m) *m = i;
    }
    const int64_t* d = (const int64_t*)ray_data(c);
    for (int64_t i = 0; i < n; i++)
        if (d[i] != mx[g_sc_keys[i] % 1000][i % 7]) return false;
    return true;
}

/* the window's max of v over each partition of the string key k1, the
 * text of the key mod 1000 */
static bool sc_win1_ok(ray_t* r, int64_t n) {
    if (!r || RAY_IS_ERR(r)) return false;
    ray_t* c = ray_table_col(r, ray_sym_intern("mx", 2));
    if (!c || c->type != RAY_I64 || c->len != n) return false;
    static int64_t mx[1000];
    for (int a = 0; a < 1000; a++) mx[a] = -1;
    for (int64_t i = 0; i < n; i++)
        if (i > mx[g_sc_keys[i] % 1000]) mx[g_sc_keys[i] % 1000] = i;
    const int64_t* d = (const int64_t*)ray_data(c);
    for (int64_t i = 0; i < n; i++)
        if (d[i] != mx[g_sc_keys[i] % 1000]) return false;
    return true;
}

/* The table T sorted by a (its keys are distinct): a is 0.5 times the
 * keys in ascending order and b is -0.25 times each row's original
 * position, cell for cell.  A gather a cancel skipped leaves the block's
 * scribble, which a test of order alone takes for a sorted column. */
static bool sc_tbl_exact(ray_t* tbl, int64_t n) {
    if (!tbl || RAY_IS_ERR(tbl)) return false;
    ray_t* a = ray_table_col(tbl, ray_sym_intern("a", 1));
    ray_t* b = ray_table_col(tbl, ray_sym_intern("b", 1));
    if (!a || !b || a->type != RAY_F64 || b->type != RAY_F64 || a->len != n || b->len != n)
        return false;
    int64_t* pos = malloc((size_t)300007 * sizeof(int64_t));
    if (!pos) return false;
    for (int64_t i = 0; i < 300007; i++) pos[i] = -1;
    for (int64_t i = 0; i < n; i++) pos[g_sc_keys[i]] = i;
    const double* da = (const double*)ray_data(a);
    const double* db = (const double*)ray_data(b);
    bool ok = true;
    int64_t j = 0;
    for (int64_t key = 0; ok && key < 300007; key++) {
        if (pos[key] < 0) continue;
        if (da[j] != 0.5 * (double)key || db[j] != -0.25 * (double)pos[key]) ok = false;
        j++;
    }
    free(pos);
    return ok && j == n;
}

/* (like S "key-00*"): the rows whose key is below 100000 */
static bool sc_like_ok(ray_t* r, int64_t n) {
    if (!r || RAY_IS_ERR(r) || r->type != RAY_BOOL || r->len != n) return false;
    const uint8_t* d = (const uint8_t*)ray_data(r);
    for (int64_t i = 0; i < n; i++)
        if (d[i] != (g_sc_keys[i] < 100000 ? 1 : 0)) return false;
    return true;
}

/* the window's max of v over each partition of k alone */
static bool sc_win_k_ok(ray_t* r, int64_t n) {
    if (!r || RAY_IS_ERR(r)) return false;
    ray_t* c = ray_table_col(r, ray_sym_intern("mx", 2));
    if (!c || c->type != RAY_I64 || c->len != n) return false;
    static int64_t mx[1000];
    for (int a = 0; a < 1000; a++) mx[a] = -1;
    for (int64_t i = 0; i < n; i++)
        if (i > mx[g_sc_keys[i] % 1000]) mx[g_sc_keys[i] % 1000] = i;
    const int64_t* d = (const int64_t*)ray_data(c);
    for (int64_t i = 0; i < n; i++)
        if (d[i] != mx[g_sc_keys[i] % 1000]) return false;
    return true;
}

/* xasc of X by k: k ascending, each row's v naming the row it came from */
static bool sc_xasc_ok(ray_t* r, int64_t n) {
    if (!r || RAY_IS_ERR(r)) return false;
    ray_t* k = ray_table_col(r, ray_sym_intern("k", 1));
    ray_t* v = ray_table_col(r, ray_sym_intern("v", 1));
    if (!k || !v || k->type != RAY_I64 || v->type != RAY_I64 || k->len != n || v->len != n)
        return false;
    const int64_t* kd = (const int64_t*)ray_data(k);
    const int64_t* vd = (const int64_t*)ray_data(v);
    for (int64_t j = 0; j < n; j++) {
        if (j > 0 && kd[j] <= kd[j - 1]) return false;
        if (vd[j] < 0 || vd[j] >= n || g_sc_keys[vd[j]] != kd[j]) return false;
    }
    return true;
}

/* like over a parted column of two segments, each the keys' text */
static bool sc_like2_ok(ray_t* r, int64_t n) {
    if (!r || RAY_IS_ERR(r) || r->type != RAY_BOOL || r->len != 2 * n) return false;
    const uint8_t* d = (const uint8_t*)ray_data(r);
    for (int64_t i = 0; i < 2 * n; i++)
        if (d[i] != (g_sc_keys[i % n] < 100000 ? 1 : 0)) return false;
    return true;
}

/* a parted column of two segments, both `seg` */
static ray_t* sc_parted2(ray_t* seg) {
    ray_t* col = ray_alloc(2 * sizeof(ray_t*));
    if (!col || RAY_IS_ERR(col)) return col;
    col->type = (int8_t)(RAY_PARTED_BASE + seg->type);
    col->len = 2;
    col->attrs = 0;
    memset(col->aux, 0, sizeof(col->aux));
    ray_t** ptrs = (ray_t**)ray_data(col);
    ray_retain(seg); ray_retain(seg);
    ptrs[0] = seg; ptrs[1] = seg;
    return col;
}

static ray_t* sc_f64(double scale, bool rev) {
    ray_t* v = ray_vec_new(RAY_F64, SC_N);
    if (!v || RAY_IS_ERR(v)) return v;
    v->len = SC_N;
    double* d = (double*)ray_data(v);
    for (int64_t i = 0; i < SC_N; i++) d[i] = scale * (double)(rev ? -i : g_sc_keys[i]);
    return v;
}

static test_result_t sc_run(int q0, int q1) {
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    TEST_ASSERT_NOT_NULL(rt);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    for (int64_t i = 0; i < SC_N; i++) g_sc_keys[i] = (i * 7919) % 300007;
    ray_t* w = ray_vec_new(RAY_I64, SC_N);
    TEST_ASSERT_TRUE(w && !RAY_IS_ERR(w));
    w->len = SC_N;
    memcpy(ray_data(w), g_sc_keys, sizeof g_sc_keys);
    ray_t* s = ray_vec_new(RAY_STR, SC_N);   /* the keys as text, in key order */
    TEST_ASSERT_TRUE(s && !RAY_IS_ERR(s));
    for (int64_t i = 0; i < SC_N; i++) {
        char b[32];
        int l = snprintf(b, sizeof b, "key-%07lld-of-the-string-sort", (long long)g_sc_keys[i]);
        s = ray_str_vec_append(s, b, (size_t)l);
        TEST_ASSERT_TRUE(s && !RAY_IS_ERR(s));
    }
    ray_t* a = sc_f64(0.5, false);
    ray_t* b = sc_f64(0.25, true);
    ray_t* t = ray_table_new(2);
    t = ray_table_add_col(t, ray_sym_intern("a", 1), a);
    t = ray_table_add_col(t, ray_sym_intern("b", 1), b);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    ray_release(a); ray_release(b);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("T", 1), t), RAY_OK);
    ray_t* wk = ray_vec_new(RAY_I64, SC_N);
    ray_t* wg = ray_vec_new(RAY_I64, SC_N);
    ray_t* wv = ray_vec_new(RAY_I64, SC_N);
    TEST_ASSERT_TRUE(wk && wg && wv && !RAY_IS_ERR(wk) && !RAY_IS_ERR(wg) && !RAY_IS_ERR(wv));
    wk->len = wg->len = wv->len = SC_N;
    for (int64_t i = 0; i < SC_N; i++) {
        ((int64_t*)ray_data(wk))[i] = g_sc_keys[i] % 1000;
        ((int64_t*)ray_data(wg))[i] = i % 7;
        ((int64_t*)ray_data(wv))[i] = i;
    }
    ray_t* wt = ray_table_new(3);
    wt = ray_table_add_col(wt, ray_sym_intern("k", 1), wk);
    wt = ray_table_add_col(wt, ray_sym_intern("g", 1), wg);
    wt = ray_table_add_col(wt, ray_sym_intern("v", 1), wv);
    TEST_ASSERT_TRUE(wt && !RAY_IS_ERR(wt));
    ray_release(wk); ray_release(wg); ray_release(wv);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("W", 1), wt), RAY_OK);
    ray_release(wt);
    ray_t* keys = ray_eval_str("[a b]");
    TEST_ASSERT_TRUE(keys && !RAY_IS_ERR(keys));
    /* the keys as GUIDs, in key order (big-endian in the last bytes) */
    ray_t* gu = ray_vec_new(RAY_GUID, SC_M);
    TEST_ASSERT_TRUE(gu && !RAY_IS_ERR(gu));
    gu->len = SC_M;
    for (int64_t i = 0; i < SC_M; i++) {
        uint8_t* g = (uint8_t*)ray_data(gu) + 16 * i;
        memset(g, 0, 16);
        g[0] = 1;   /* not the null GUID */
        for (int j = 0; j < 8; j++) g[15 - j] = (uint8_t)((uint64_t)g_sc_keys[i] >> (8 * j));
    }
    /* a window partitioned by a string key */
    ray_t* ks = ray_vec_new(RAY_STR, SC_M);
    TEST_ASSERT_TRUE(ks && !RAY_IS_ERR(ks));
    for (int64_t i = 0; i < SC_M; i++) {
        char kb[16];
        int l = snprintf(kb, sizeof kb, "p%03lld", (long long)(g_sc_keys[i] % 1000));
        ks = ray_str_vec_append(ks, kb, (size_t)l);
        TEST_ASSERT_TRUE(ks && !RAY_IS_ERR(ks));
    }
    ray_t* wsv = ray_vec_new(RAY_I64, SC_M);
    TEST_ASSERT_TRUE(wsv && !RAY_IS_ERR(wsv));
    wsv->len = SC_M;
    for (int64_t i = 0; i < SC_M; i++) ((int64_t*)ray_data(wsv))[i] = i;
    ray_t* ws = ray_table_new(2);
    ws = ray_table_add_col(ws, ray_sym_intern("k1", 2), ks);
    ws = ray_table_add_col(ws, ray_sym_intern("v", 1), wsv);
    TEST_ASSERT_TRUE(ws && !RAY_IS_ERR(ws));
    ray_release(ks); ray_release(wsv);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("WS", 2), ws), RAY_OK);
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("S", 1), s), RAY_OK);
    ray_release(ws);
    /* xasc over one unsorted integer key, and like over parted columns */
    ray_t *xt = NULL, *xk = NULL, *pstr = NULL, *psym = NULL, *pat = NULL;
    if (q1 >= 14) {
        ray_t* xkc = ray_vec_new(RAY_I64, SC_N);
        ray_t* xvc = ray_vec_new(RAY_I64, SC_N);
        TEST_ASSERT_TRUE(xkc && xvc && !RAY_IS_ERR(xkc) && !RAY_IS_ERR(xvc));
        xkc->len = xvc->len = SC_N;
        memcpy(ray_data(xkc), g_sc_keys, sizeof g_sc_keys);
        for (int64_t i = 0; i < SC_N; i++) ((int64_t*)ray_data(xvc))[i] = i;
        xt = ray_table_new(2);
        xt = ray_table_add_col(xt, ray_sym_intern("k", 1), xkc);
        xt = ray_table_add_col(xt, ray_sym_intern("v", 1), xvc);
        TEST_ASSERT_TRUE(xt && !RAY_IS_ERR(xt));
        ray_release(xkc); ray_release(xvc);
        xk = ray_eval_str("[k]");
        TEST_ASSERT_TRUE(xk && !RAY_IS_ERR(xk));
        pstr = sc_parted2(s);
        TEST_ASSERT_TRUE(pstr && !RAY_IS_ERR(pstr));
        ray_t* sy = ray_eval_str("(as 'SYMBOL S)");
        TEST_ASSERT_TRUE(sy && !RAY_IS_ERR(sy) && RAY_IS_SYM(sy->type) && sy->len == SC_N);
        psym = sc_parted2(sy);
        ray_release(sy);
        TEST_ASSERT_TRUE(psym && !RAY_IS_ERR(psym));
        pat = ray_str("key-00*", 7);
        TEST_ASSERT_TRUE(pat && !RAY_IS_ERR(pat));
    }
    ray_heap_test_scribble(true);
    ray_heap_test_scribble_word(g_sc_word);
    int cancelled = 0;
#define SC_QUERY(q) ( \
    q == 0 ? ray_iasc_fn(w) \
    : q == 1 ? ray_idesc_fn(w) \
    : q == 2 ? ray_rank_fn(w) \
    : q == 3 ? ray_iasc_fn(s) \
    : q == 4 ? ray_idesc_fn(s) \
    : q == 5 ? ray_xasc_fn(t, keys) \
    : q == 6 ? ray_eval_str("(select {from: T asc: a})") \
    : q == 7 ? ray_eval_str("(window {from: W part: [k g] funcs: {mx: (max v)}})") \
    : q == 8 ? ray_iasc_fn(gu) \
    : q == 9 ? ray_eval_str("(window {from: WS part: [k1] funcs: {mx: (max v)}})") \
    : q == 10 ? ray_eval_str("(select {from: T asc: [a b]})") \
    : q == 11 ? ray_xasc_fn(t, keys) \
    : q == 12 ? ray_eval_str("(window {from: W part: [k] funcs: {mx: (max v)}})") \
    : q == 13 ? ray_eval_str("(like S \"key-00*\")") \
    : q == 14 ? ray_xasc_fn(xt, xk) \
    : q == 15 ? ray_like_vec(pstr, pat, NULL) \
    : ray_like_vec(psym, pat, NULL))
    for (int q = q0; q <= q1; q++) {
        /* A query of many dispatches (q >= 10) is cancelled at each up to
         * its last, found by halving: a run whose interrupt came at
         * dispatch k skipped a task iff the query made k dispatches.  The
         * two sorts by two keys, at their first ones and their last three,
         * where they gather: the radix passes between are q 5's. */
        uint32_t last = 24;
        if (q >= 10) {
            uint32_t lo = 1, hi = 64;   /* lo made, hi + 1 not */
            ray_pool_t* pool = ray_pool_get();
            while (lo < hi) {
                uint32_t mid = (lo + hi + 1) / 2;
                uint64_t skips = ray_pool_skips(pool);
                ray_pool_test_cancel_at(mid, false);
                ray_t* got = SC_QUERY(q);
                ray_pool_test_cancel_at(0, false);
                ray_clear_interrupt();
                TEST_ASSERT_NOT_NULL(got);
                if (RAY_IS_ERR(got)) ray_error_free(got); else ray_release(got);
                if (ray_pool_skipped(pool, skips)) lo = mid; else hi = mid - 1;
            }
            last = lo;
        }
        /* mode 2: the cancel lands as dispatch k returns, its tasks all run
         * (a single-key sort gathers by passes that must see it) */
        int modes = q == 6 || q == 14 ? 3 : 2;
        for (int mode = 0; mode < modes; mode++)
            for (uint32_t k = 1; k <= last; k++) {
                if ((q == 10 || q == 11) && k > 8 && k + 3 <= last) continue;
                int64_t live0 = sc_live_blocks();
                if (mode == 2) ray_pool_test_cancel_after(k, true);
                else ray_pool_test_cancel_at(k, mode == 1);
                ray_t* got = SC_QUERY(q);
                ray_pool_test_cancel_at(0, false);
                ray_clear_interrupt();
                TEST_ASSERT_NOT_NULL(got);
                if (RAY_IS_ERR(got)) {
                    bool is_cancel = strcmp(ray_err_code(got), "cancel") == 0;
                    ray_error_free(got);
                    TEST_ASSERT_FMT(is_cancel, "query %d, mode %d, cancel at dispatch %u: an error other than cancel", q, mode, k);
                    int64_t left = sc_live_blocks() - live0;
                    TEST_ASSERT_FMT(left == 0, "query %d, mode %d, cancel at dispatch %u: %lld blocks left", q, mode, k, (long long)left);
                    cancelled++;
                    continue;
                }
                bool ok = q == 0 || q == 3 ? sc_perm_ok(got, SC_N, false)
                        : q == 1 || q == 4 ? sc_perm_ok(got, SC_N, true)
                        : q == 2 ? sc_rank_ok(got, SC_N)
                        : q == 7 ? sc_win_ok(got, SC_N)
                        : q == 8 ? sc_perm_ok(got, SC_M, false)
                        : q == 9 ? sc_win1_ok(got, SC_M)
                        : q == 10 || q == 11 ? sc_tbl_exact(got, SC_N)
                        : q == 12 ? sc_win_k_ok(got, SC_N)
                        : q == 13 ? sc_like_ok(got, SC_N)
                        : q == 14 ? sc_xasc_ok(got, SC_N)
                        : q == 15 || q == 16 ? sc_like2_ok(got, SC_N)
                        : sc_col_sorted(got, "a", SC_N);
                ray_release(got);
                TEST_ASSERT_FMT(ok, "query %d, mode %d, cancel at dispatch %u: not the answer", q, mode, k);
            }
    }
#undef SC_QUERY
    ray_heap_test_scribble(false);
    ray_heap_test_scribble_word(0);
    TEST_ASSERT_TRUE(cancelled > 0);
    if (xt) ray_release(xt);
    if (xk) ray_release(xk);
    if (pstr) ray_release(pstr);
    if (psym) ray_release(psym);
    if (pat) ray_release(pat);
    ray_release(gu);
    ray_release(keys); ray_release(t); ray_release(s); ray_release(w);
    ray_runtime_destroy(rt);
    PASS();
}
/* iasc / idesc: sort_indices_ex's own answer */
static test_result_t test_sort_cancel_iasc(void)     { return sc_run(0, 1); }
/* rank writes through the permutation */
static test_result_t test_sort_cancel_rank(void)     { return sc_run(2, 2); }
/* the string sort reads strings through its keys' rows */
static test_result_t test_sort_cancel_str(void)      { return sc_run(3, 4); }
/* two float keys: the rank compose writes through each key's permutation */
static test_result_t test_sort_cancel_multikey(void) { return sc_run(5, 5); }
/* a sorted select gathers through partitioned_gather's counts */
static test_result_t test_sort_cancel_gather(void)   { return sc_run(6, 6); }
/* a window over two 64-bit partition keys compares them through the sort's
 * indices, row by row */
static test_result_t test_sort_cancel_window(void)   { return sc_run(7, 7); }
/* the string sort's key build skipped, its block holding one key over and
 * over: a key of 8 bytes at row 0xFFFFFFF0, which reads as one ascending
 * run, so the descending sort would read each string through that row */
static test_result_t test_sort_cancel_str_one_run(void) {
    g_sc_word = 0x00000008FFFFFFF0ull;   /* row 0xFFFFFFF0, length 8 */
    test_result_t r = sc_run(4, 4);
    g_sc_word = 0;
    return r;
}
/* a GUID key takes the merge sort: a round after a cancelled one merged
 * through its unwritten output */
static test_result_t test_sort_cancel_merge(void)    { return sc_run(8, 8); }
/* the window's merge sort over a string partition key */
static test_result_t test_sort_cancel_window_merge(void) { return sc_run(9, 9); }
/* two sort keys: xasc gathers every column through the permutation by one
 * dispatch, whose output a cancel leaves unwritten (#2210); the sorted
 * select gathers so inside a query, which answers cancel at its end.  Each
 * answer is checked cell for cell. */
static test_result_t test_sort_cancel_multi_gather(void) { return sc_run(10, 11); }
/* a window over one packable partition key gathers the keys, then runs
 * the partitions, each by a dispatch a cancel skips: the query answers
 * cancel at its end, never the rows read after it (#2210) */
static test_result_t test_sort_cancel_window_parts(void) { return sc_run(12, 12); }
/* like over a string column: its rows' booleans by one dispatch (#2210) */
static test_result_t test_sort_cancel_like(void) { return sc_run(13, 13); }
/* xasc over one unsorted integer key first asks whether the rows are in
 * order, by one dispatch: a check a cancel skipped found no row out of
 * order, so xasc answered the rows unsorted (#2210) */
/* ...and then gathers by partitioned_gather, whose histogram ran whole
 * before a cancel: it left on the flag with nothing skipped, so xasc
 * stamped the key sorted over unwritten columns (#2210) */
static test_result_t test_sort_cancel_xasc_check(void) { return sc_run(14, 14); }
/* like over a parted string column and a parted symbol column: each
 * segment's booleans by a dispatch of its own (#2210) */
static test_result_t test_sort_cancel_like_parted(void) { return sc_run(15, 16); }
/* a failed assertion leaves the cancel hook and the scribble armed */
static void sc_teardown(void) { g_sc_word = 0; ray_test_hooks_off(); }

const test_entry_t sort_entries[] = {
    { "sort/cancel_iasc",               test_sort_cancel_iasc,          NULL, sc_teardown },
    { "sort/cancel_rank",               test_sort_cancel_rank,          NULL, sc_teardown },
    { "sort/cancel_str",                test_sort_cancel_str,           NULL, sc_teardown },
    { "sort/cancel_multikey",           test_sort_cancel_multikey,      NULL, sc_teardown },
    { "sort/cancel_gather",             test_sort_cancel_gather,        NULL, sc_teardown },
    { "sort/cancel_window",             test_sort_cancel_window,        NULL, sc_teardown },
    { "sort/cancel_str_one_run",        test_sort_cancel_str_one_run,   NULL, sc_teardown },
    { "sort/cancel_merge",              test_sort_cancel_merge,         NULL, sc_teardown },
    { "sort/cancel_window_merge",       test_sort_cancel_window_merge,  NULL, sc_teardown },
    { "sort/cancel_multi_gather",       test_sort_cancel_multi_gather,  NULL, sc_teardown },
    { "sort/cancel_window_parts",       test_sort_cancel_window_parts,  NULL, sc_teardown },
    { "sort/cancel_like",               test_sort_cancel_like,          NULL, sc_teardown },
    { "sort/cancel_xasc_check",         test_sort_cancel_xasc_check,    NULL, sc_teardown },
    { "sort/cancel_like_parted",        test_sort_cancel_like_parted,   NULL, sc_teardown },
    { "sort/time_key_width_rank_budget", test_time_key_width_rank_budget, NULL, NULL },
    { "sort/time_key_width_parallel", test_time_key_width_parallel, NULL, NULL },
    { "sort/time_key_width", test_time_key_width, NULL, NULL },
    { "sort/sorted_sym_i64_probe", test_sorted_sym_i64_probe, NULL, NULL },
    { "sort/sorted_large_constant_symbols", test_sorted_large_constant_symbols, NULL, NULL },
    { "sort/sorted_many_repeated_keys", test_sorted_many_repeated_keys, NULL, NULL },
    { "sort/unsorted_symbol_rank_reuse", test_unsorted_symbol_rank_reuse, NULL, NULL },
    { "sort/sorted_symbol_sparse_fallback", test_sorted_symbol_sparse_fallback, NULL, NULL },
    { "sort/sym_rank_file_vocab", test_sym_rank_file_vocab, NULL, NULL },
    { "sort/strings_cancel_at_dispatch", test_sort_strings_cancel_at_dispatch, NULL, NULL },
    { "sort/sorted_symbol_rank_check", test_sorted_symbol_rank_check, NULL, NULL },
    /* xrank tests */
    { "sort/xrank_basic",               test_xrank_basic,               NULL, NULL },
    { "sort/xrank_single_group",        test_xrank_single_group,        NULL, NULL },
    { "sort/xrank_zero_groups",         test_xrank_zero_groups,         NULL, NULL },
    { "sort/xrank_empty_vec",           test_xrank_empty_vec,           NULL, NULL },
    { "sort/xrank_non_numeric_first",   test_xrank_non_numeric_first_arg, NULL, NULL },
    { "sort/xrank_non_vec_second",      test_xrank_non_vec_second_arg,  NULL, NULL },
    { "sort/xrank_f64",                 test_xrank_f64,                 NULL, NULL },
    /* sort_table_by_keys list-of-sym-atoms */
    { "sort/xasc_list_of_sym_atoms",    test_xasc_list_of_sym_atoms,    NULL, NULL },
    { "sort/xdesc_list_of_sym_atoms",   test_xdesc_list_of_sym_atoms,   NULL, NULL },
    { "sort/xasc_two_sym_atoms_list",   test_xasc_two_sym_atoms_list,   NULL, NULL },
    { "sort/xasc_list_non_sym_error",   test_xasc_list_non_sym_atom_error, NULL, NULL },
    { "sort/xasc_wrong_key_type",       test_xasc_wrong_key_type_error, NULL, NULL },
    { "sort/xasc_missing_column",       test_xasc_missing_column_error, NULL, NULL },
    { "sort/xasc_wrong_first_arg",      test_xasc_wrong_first_arg_type, NULL, NULL },
    /* radix_decode_into non-packed paths */
    { "sort/i64_large_range_asc",       test_sort_i64_large_range_asc,  NULL, NULL },
    { "sort/i64_large_range_desc",      test_sort_i64_large_range_desc, NULL, NULL },
    { "sort/i32_large_range_asc",       test_sort_i32_large_range_asc,  NULL, NULL },
    { "sort/i32_large_range_desc",      test_sort_i32_large_range_desc, NULL, NULL },
    /* detect_sortedness parallel path */
    { "sort/i64_parallel_sortedness",   test_sort_i64_parallel_sortedness, NULL, NULL },
    /* edge cases */
    { "sort/indices_zero_cols",         test_sort_indices_zero_cols,    NULL, NULL },
    { "sort/indices_zero_rows",         test_sort_indices_zero_rows,    NULL, NULL },
    { "sort/indices_many_cols",         test_sort_indices_many_cols,    NULL, NULL },
    { "sort/asc_atom_passthrough",      test_asc_atom_passthrough,      NULL, NULL },
    { "sort/asc_single_element",        test_asc_single_element,        NULL, NULL },
    { "sort/asc_not_vec_error",         test_asc_not_vec_error,         NULL, NULL },
    { "sort/nulls_first",               test_sort_nulls_first,          NULL, NULL },
    /* ray_sort multi-column path */
    { "sort/multi_col",                 test_sort_multi_col,            NULL, NULL },
    /* Narrow-int single-key null encoding (regression for radix_encode_fn
     * I16/BOOL/U8 cases that ignored the null bitmap). */
    { "sort/i16_nulls_first_negs",      test_sort_i16_nulls_first_with_negatives, NULL, NULL },
    { "sort/i16_nulls_last_desc",       test_sort_i16_nulls_last_desc,  NULL, NULL },
    { "sort/i16_nulls_first_desc",      test_sort_i16_nulls_first_desc, NULL, NULL },
    { "sort/u8_nulls_last_asc",         test_sort_u8_nulls_last_asc,    NULL, NULL },
    { "sort/u8_nulls_first_desc",       test_sort_u8_nulls_first_desc,  NULL, NULL },
    { "sort/bool_nulls_first",          test_sort_bool_nulls_first,     NULL, NULL },
    /* top / bot — partial top-N / bottom-N happy paths.  Drive
     * ray_top_fn / ray_bot_fn over numeric and SYM vectors with
     * K<N, K=1, K=N to cover topk_indices_single (radix path) and
     * topk_indices_cmp_single (SYM comparator-heap path). */
    { "sort/top_i64_k_lt_n",            test_top_i64_k_lt_n,            NULL, NULL },
    { "sort/top_i64_k_eq_one",          test_top_i64_k_eq_one,          NULL, NULL },
    { "sort/bot_i64_k_lt_n",            test_bot_i64_k_lt_n,            NULL, NULL },
    { "sort/top_f64_k_lt_n",            test_top_f64_k_lt_n,            NULL, NULL },
    { "sort/bot_f64_k_lt_n",            test_bot_f64_k_lt_n,            NULL, NULL },
    { "sort/top_i64_k_eq_n",            test_top_i64_k_eq_n,            NULL, NULL },
    { "sort/bot_i64_k_eq_n",            test_bot_i64_k_eq_n,            NULL, NULL },
    { "sort/top_sym_k_lt_n",            test_top_sym_k_lt_n,            NULL, NULL },
    { "sort/bot_sym_k_lt_n",            test_bot_sym_k_lt_n,            NULL, NULL },
    { "sort/top_sym_k_eq_n",            test_top_sym_k_eq_n,            NULL, NULL },
    /* MSD bucket sort — 1M+ rows × 7-byte key range triggers the
     * msd_bucket_sort_fn / bucket_lsb_sort path in msd_radix_sort_run. */
    { "sort/msd_bucket_i64_asc",        test_sort_msd_bucket_i64,       NULL, NULL },
    { "sort/msd_bucket_i64_desc",       test_sort_msd_bucket_i64_desc,  NULL, NULL },
    /* gather_by_idx W8 SYM path (eval.c line 1146) */
    { "sort/sym_w8_gather",             test_sort_sym_w8_gather,        NULL, NULL },
    { NULL, NULL, NULL, NULL },
};
