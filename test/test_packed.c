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

/* The Packed encoding (vec/packed.h): lane widths and their bounds, the
 * rows readers generate, the pinned decode, COW, slices, owned-lane memory,
 * the in-place reductions and the Bits lane tests. */

#include "test.h"
#include <rayforce.h>
#include "mem/heap.h"
#include "mem/cow.h"
#include "core/block.h"
#include "ops/ops.h"
#include "vec/bits.h"
#include "vec/packed.h"
#include "table/sym.h"
#include <string.h>

static void packed_setup(void)    { ray_heap_init(); (void)ray_sym_init(); }
static void packed_teardown(void) { ray_sym_destroy(); ray_heap_destroy(); }

/* A plain I64 vector: row i = lo + (i * 7919) % (span + 1), a null every
 * `nul` rows (0: none). */
static ray_t* plain_i64(int64_t n, int64_t lo, int64_t span, int64_t nul) {
    ray_t* v = ray_vec_new(RAY_I64, n);
    v->len = n;
    int64_t* d = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) {
        d[i] = lo + (int64_t)(((uint64_t)i * 7919u) % (uint64_t)(span + 1));
        if (nul && i % nul == 3) { d[i] = NULL_I64; v->attrs |= RAY_ATTR_HAS_NULLS; }
    }
    return v;
}

/* Widths: the narrowest lane, the all-ones lane reserved, never as wide as
 * the type. */
static test_result_t test_packed_width(void) {
    TEST_ASSERT_EQ_I(ray_packed_width(RAY_I64, 0, 254), 1);
    TEST_ASSERT_EQ_I(ray_packed_width(RAY_I64, 0, 255), 2);
    TEST_ASSERT_EQ_I(ray_packed_width(RAY_I64, -5, 65529), 2);
    TEST_ASSERT_EQ_I(ray_packed_width(RAY_I64, -5, 65530), 4);
    TEST_ASSERT_EQ_I(ray_packed_width(RAY_I64, 0, 4294967294LL), 4);
    TEST_ASSERT_EQ_I(ray_packed_width(RAY_I64, 0, 4294967295LL), 0);
    TEST_ASSERT_EQ_I(ray_packed_width(RAY_I64, INT64_MIN + 1, INT64_MAX), 0);
    TEST_ASSERT_EQ_I(ray_packed_width(RAY_I32, 0, 70000), 0);   /* no lane narrower than 4 holds it */
    TEST_ASSERT_EQ_I(ray_packed_width(RAY_I16, 0, 300), 0);
    TEST_ASSERT_EQ_I(ray_packed_width(RAY_I16, -100, 100), 1);
    TEST_ASSERT_EQ_I(ray_packed_width(RAY_DATE, 0, 1000), 2);
    TEST_ASSERT_EQ_I(ray_packed_width(RAY_U8, 0, 10), 0);
    TEST_ASSERT_EQ_I(ray_packed_width(RAY_F64, 0, 10), 0);
    TEST_ASSERT_FALSE(ray_packed_type_ok(RAY_U8));
    TEST_ASSERT_TRUE(ray_packed_type_ok(RAY_TIMESTAMP));
    PASS();
}

/* Construction and rows: fill, atoms, the null lane, sizes from the lanes. */
static test_result_t test_packed_rows(void) {
    ray_t* v = ray_packed_new(RAY_I32, 2, -1000, 5);
    TEST_ASSERT_TRUE(v && ray_is_packed(v) && ray_packed_lw(v) == 2 && v->enc == RAY_VENC_PACKED16);
    uint16_t* l = (uint16_t*)(void*)v->data;
    l[0] = 0; l[1] = 1000; l[2] = 0xFFFF; l[3] = 65534; l[4] = 7;
    ray_packed_set_stats(v, -1000, 64534, true);
    TEST_ASSERT_EQ_U(ray_block_size(v), RAY_HDR_SIZE + 10);
    int32_t out[5];
    ray_packed_fill(v, 0, 5, out);
    TEST_ASSERT_EQ_I(out[0], -1000);
    TEST_ASSERT_EQ_I(out[1], 0);
    TEST_ASSERT_EQ_I(out[2], NULL_I32);
    TEST_ASSERT_EQ_I(out[3], 64534);
    TEST_ASSERT_EQ_I(out[4], -993);
    TEST_ASSERT_TRUE(ray_packed_is_null(v, 2));
    TEST_ASSERT_FALSE(ray_packed_is_null(v, 3));
    TEST_ASSERT_TRUE(ray_vec_is_null(v, 2));
    ray_t* a = ray_packed_atom(v, 3);
    TEST_ASSERT_TRUE(a->type == -RAY_I32 && a->i32 == 64534);
    ray_release(a);
    a = ray_packed_atom(v, 2);
    TEST_ASSERT_TRUE(a->type == -RAY_I32 && RAY_ATOM_IS_NULL(a));
    ray_release(a);
    ray_release(v);
    PASS();
}

/* ray_data pins one decode for the vector's lifetime; ray_cow gives a plain
 * copy and leaves the Packed vector as it was; the decode counter moves
 * once. */
static test_result_t test_packed_pin_cow(void) {
    ray_t* p = plain_i64(3000, -77, 200, 11);
    ray_t* v = ray_packed_encode(p);
    TEST_ASSERT_TRUE(v && ray_is_packed(v) && ray_packed_lw(v) == 1);
    TEST_ASSERT_EQ_U(ray_block_size(v), RAY_HDR_SIZE + 3000);
    int64_t c0 = ray_enc_decodes(RAY_VENC_PACKED);
    const int64_t* d = (const int64_t*)ray_data(v);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQ_I(memcmp(d, ray_data(p), 3000 * 8), 0);
    TEST_ASSERT_EQ_PTR(ray_data(v), d);              /* the same pin */
    TEST_ASSERT_EQ_I(ray_enc_decodes(RAY_VENC_PACKED) - c0, 1);
    ray_retain(v);
    ray_t* w = ray_cow(v);
    TEST_ASSERT_TRUE(w && w != v && w->enc == RAY_VENC_PLAIN && w->type == RAY_I64);
    TEST_ASSERT_EQ_I(memcmp(ray_data(w), ray_data(p), 3000 * 8), 0);
    TEST_ASSERT_TRUE(ray_is_packed(v));
    ray_release(w);
    ray_release(v);
    ray_release(p);
    PASS();
}

/* Shape ops keep the lanes: slice, reverse, take, gather (checked rows are
 * null lanes), concat rebases, cast keeps lanes when the rows fit. */
static test_result_t test_packed_shape(void) {
    ray_t* p = plain_i64(1025, 5000, 60000, 0);
    ray_t* v = ray_packed_encode(p);
    TEST_ASSERT_TRUE(ray_packed_lw(v) == 2);
    ray_t* s = ray_vec_slice(v, 1000, 25);
    TEST_ASSERT_TRUE(ray_is_packed(s) && s->len == 25);
    TEST_ASSERT_EQ_I(ray_packed_at(s, 0), ((int64_t*)ray_data(p))[1000]);
    ray_release(s);
    ray_t* r = ray_packed_reverse(v);
    TEST_ASSERT_EQ_I(ray_packed_at(r, 0), ((int64_t*)ray_data(p))[1024]);
    ray_release(r);
    int64_t idx[4] = { 3, -1, 1024, 99999 };
    ray_t* g = ray_packed_gather(v, idx, 4, true);
    TEST_ASSERT_TRUE(ray_is_packed(g) && (g->attrs & RAY_ATTR_HAS_NULLS));
    TEST_ASSERT_FALSE(ray_packed_is_null(g, 0));
    TEST_ASSERT_TRUE(ray_packed_is_null(g, 1));
    TEST_ASSERT_FALSE(ray_packed_is_null(g, 2));
    TEST_ASSERT_TRUE(ray_packed_is_null(g, 3));
    ray_release(g);
    ray_t* pq = plain_i64(10, -3, 2, 0);
    ray_t* q = ray_packed_encode(pq);
    ray_t* c = ray_packed_concat(v, q);
    TEST_ASSERT_TRUE(c && ray_is_packed(c) && c->len == 1035 && ray_packed_lw(c) == 2);
    TEST_ASSERT_EQ_I(ray_packed_base(c), -3);
    TEST_ASSERT_EQ_I(ray_packed_at(c, 1), ((int64_t*)ray_data(p))[1]);
    ray_release(c);
    ray_t* i32 = ray_packed_cast(v, RAY_I32);
    TEST_ASSERT_TRUE(i32 && ray_is_packed(i32) && i32->type == RAY_I32);
    ray_release(i32);
    TEST_ASSERT_NULL(ray_packed_cast(v, RAY_I16));  /* rows past I16 */
    ray_release(v);
    ray_release(p);
    ray_release(q);
    ray_release(pq);
    PASS();
}

/* Reductions from the lanes; Bits lane tests (null below every value). */
static test_result_t test_packed_consumers(void) {
    ray_t* p = plain_i64(70000, -2000000000, 4000000000LL, 7);
    ray_t* v = ray_packed_encode(p);
    TEST_ASSERT_TRUE(ray_packed_lw(v) == 4);
    const int64_t* d = (const int64_t*)ray_data(p);
    __int128 s = 0;
    int64_t cnt = 0, mn = INT64_MAX, mx = INT64_MIN;
    for (int64_t i = 0; i < 70000; i++) {
        if (d[i] == NULL_I64) continue;
        s += d[i]; cnt++;
        if (d[i] < mn) mn = d[i];
        if (d[i] > mx) mx = d[i];
    }
    ray_t* r = ray_packed_reduce(OP_SUM, v);
    TEST_ASSERT_EQ_I(r->i64, (int64_t)(uint64_t)(unsigned __int128)s);
    ray_release(r);
    r = ray_packed_reduce(OP_MIN, v);
    TEST_ASSERT_EQ_I(r->i64, mn);
    ray_release(r);
    r = ray_packed_reduce(OP_MAX, v);
    TEST_ASSERT_EQ_I(r->i64, mx);
    ray_release(r);
    /* sorts: ascending lanes, nulls first, a stable permutation */
    ray_t* so = ray_packed_sort(v, false);
    TEST_ASSERT_TRUE(ray_is_packed(so));
    TEST_ASSERT_TRUE(ray_packed_is_null(so, 0));
    for (int64_t i = 70000 - cnt + 1; i < 70000; i++)
        TEST_ASSERT_TRUE(ray_packed_at(so, i - 1) <= ray_packed_at(so, i));
    ray_release(so);
    ray_t* ix = ray_packed_sort_idx(v, true);
    const int64_t* x = (const int64_t*)ray_data(ix);
    for (int64_t i = 1; i < cnt; i++) {
        TEST_ASSERT_TRUE(d[x[i - 1]] >= d[x[i]]);
        if (d[x[i - 1]] == d[x[i]]) TEST_ASSERT_TRUE(x[i - 1] < x[i]);
    }
    TEST_ASSERT_TRUE(d[x[69999]] == NULL_I64);
    ray_release(ix);
    ray_release(v);
    ray_release(p);
    PASS();
}

const test_entry_t packed_entries[] = {
    { "packed/width",     test_packed_width,     packed_setup, packed_teardown },
    { "packed/rows",      test_packed_rows,      packed_setup, packed_teardown },
    { "packed/pin_cow",   test_packed_pin_cow,   packed_setup, packed_teardown },
    { "packed/shape",     test_packed_shape,     packed_setup, packed_teardown },
    { "packed/consumers", test_packed_consumers, packed_setup, packed_teardown },
    { NULL, NULL, NULL, NULL },
};
