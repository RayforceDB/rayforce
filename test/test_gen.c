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

/* The Range and Const encodings (vec/gen.h): construction and its bounds,
 * the rows readers generate, the pinned decode, COW, slices, header-only
 * memory, and the Bits runs comparisons build. */

#include "test.h"
#include <rayforce.h>
#include "mem/heap.h"
#include "mem/cow.h"
#include "core/block.h"
#include "ops/ops.h"
#include "vec/bits.h"
#include "vec/gen.h"
#include "table/sym.h"
#include <string.h>

static void gen_setup(void)    { ray_heap_init(); (void)ray_sym_init(); }
static void gen_teardown(void) { ray_sym_destroy(); ray_heap_destroy(); }

/* Construction: the narrowest encoding, NULL where a row leaves the type
 * or meets its null, header stats and attrs. */
static test_result_t test_gen_construct(void) {
    ray_t* r = ray_range_try(RAY_I64, 5, -3, 1000);
    TEST_ASSERT_TRUE(r && ray_is_range(r));
    TEST_ASSERT_EQ_I(r->len, 1000);
    TEST_ASSERT_EQ_I(r->stat_lo, 5 - 3 * 999);
    TEST_ASSERT_EQ_I(r->stat_hi, 5);
    TEST_ASSERT_FALSE(r->attrs & RAY_ATTR_SORTED);
    TEST_ASSERT_FALSE(r->attrs & RAY_ATTR_HAS_NULLS);
    TEST_ASSERT_EQ_U(ray_block_size(r), RAY_HDR_SIZE);   /* the header is the vector */
    ray_release(r);
    r = ray_range_try(RAY_I32, 0, 1, 10);
    TEST_ASSERT_TRUE(ray_is_range(r) && r->stat_lo == 0 && r->stat_hi == 9);
    ray_release(r);
    /* step 0 and one row: a Const */
    r = ray_range_try(RAY_I16, 7, 0, 5);
    TEST_ASSERT_TRUE(ray_is_const(r) && r->stat_lo == 7 && r->stat_hi == 7);
    ray_release(r);
    r = ray_range_try(RAY_I64, 9, 4, 1);
    TEST_ASSERT_TRUE(ray_is_const(r));
    ray_release(r);
    /* zero rows: a plain empty vector */
    r = ray_range_try(RAY_I64, 0, 1, 0);
    TEST_ASSERT_TRUE(r && r->enc == RAY_VENC_PLAIN && r->len == 0);
    ray_release(r);
    /* rows outside the type or on its null sentinel: no Range */
    TEST_ASSERT_NULL(ray_range_try(RAY_U8, 250, 1, 7));
    TEST_ASSERT_NULL(ray_range_try(RAY_U8, 0, -1, 2));
    TEST_ASSERT_NULL(ray_range_try(RAY_I16, INT16_MIN + 5, -1, 6));
    TEST_ASSERT_NULL(ray_range_try(RAY_I32, INT32_MAX - 2, 1, 4));
    TEST_ASSERT_NULL(ray_range_try(RAY_I64, INT64_MIN + 3, -1, 4));
    TEST_ASSERT_NULL(ray_range_try(RAY_F64, 0, 1, 4));
    r = ray_range_try(RAY_U8, 250, 1, 6);
    TEST_ASSERT_TRUE(r && ray_is_range(r) && r->stat_hi == 255);
    ray_release(r);
    r = ray_range_try(RAY_I64, INT64_MIN + 4, -1, 4);   /* last row INT64_MIN + 1 */
    TEST_ASSERT_TRUE(r && ray_is_range(r));
    ray_release(r);
    /* a null Const is a null vector */
    int64_t nul = NULL_I64;
    ray_t* c = ray_const_new(RAY_I64, &nul, 3);
    TEST_ASSERT_TRUE(ray_is_const(c) && (c->attrs & RAY_ATTR_HAS_NULLS));
    TEST_ASSERT_TRUE(ray_vec_is_null(c, 2));
    ray_release(c);
    double f = 1.5;
    c = ray_const_new(RAY_F64, &f, 3);
    TEST_ASSERT_TRUE(ray_is_const(c) && !(c->attrs & RAY_ATTR_HAS_NULLS));
    ray_release(c);
    uint8_t one = 1;
    c = ray_const_new(RAY_BOOL, &one, 70);                /* a B8 constant is Bits */
    TEST_ASSERT_TRUE(ray_is_bits(c) && ray_bits_count(c) == 70);
    ray_release(c);
    PASS();
}

/* ray_gen_fill: any window, every width. */
static test_result_t test_gen_fill(void) {
    static const int8_t types[] = { RAY_U8, RAY_I16, RAY_I32, RAY_I64, RAY_DATE, RAY_TIME, RAY_TIMESTAMP };
    for (size_t t = 0; t < sizeof types; t++) {
        int64_t start = types[t] == RAY_U8 ? 3 : -40, step = types[t] == RAY_U8 ? 1 : 3;
        int64_t n = types[t] == RAY_U8 ? 200 : 3000;
        ray_t* r = ray_range_try(types[t], start, step, n);
        TEST_ASSERT_TRUE(r && ray_is_range(r));
        uint8_t buf[3000 * 8];
        ray_gen_fill(r, 17, n - 17, buf);
        for (int64_t i = 17; i < n; i++) {
            int64_t want = start + i * step, got;
            switch (ray_elem_size(types[t])) {
            case 1:  got = ((uint8_t*)buf)[i - 17]; break;
            case 4:  got = ((int32_t*)buf)[i - 17]; break;
            case 8:  got = ((int64_t*)buf)[i - 17]; break;
            default: got = ((int16_t*)buf)[i - 17]; break;
            }
            TEST_ASSERT_EQ_I(got, want);
        }
        ray_release(r);
    }
    uint8_t g[16];
    for (int i = 0; i < 16; i++) g[i] = (uint8_t)(i * 7 + 1);
    ray_t* c = ray_const_new(RAY_GUID, g, 5);
    uint8_t out[5 * 16];
    ray_gen_fill(c, 0, 5, out);
    for (int i = 0; i < 5; i++) TEST_ASSERT_MEM_EQ(16, out + i * 16, g);
    ray_release(c);
    PASS();
}

/* ray_data decodes once and pins; a write (ray_cow) copies to plain. */
static test_result_t test_gen_pin_cow(void) {
    ray_mem_stats_t s0, s1;
    ray_mem_stats(&s0);
    ray_t* r = ray_range_try(RAY_I64, 10, 2, 2000);
    int64_t c0 = ray_enc_decodes(RAY_VENC_RANGE);
    const int64_t* d = (const int64_t*)ray_data(r);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQ_I(d[1999], 10 + 2 * 1999);
    TEST_ASSERT_EQ_PTR(ray_data(r), d);
    TEST_ASSERT_EQ_I(ray_enc_decodes(RAY_VENC_RANGE), c0 + 1);
    TEST_ASSERT_TRUE(ray_is_range(r));
    TEST_ASSERT_FALSE(ray_cow_can_reuse_header(r));
    ray_retain(r);
    ray_t* w = ray_cow(r);
    TEST_ASSERT_TRUE(w != r && w->enc == RAY_VENC_PLAIN && w->len == 2000);
    int64_t z = -1;
    w = ray_vec_set(w, 0, &z);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(w))[0], -1);
    TEST_ASSERT_EQ_I(d[0], 10);                         /* the pin is untouched */
    ray_release(w);
    /* an append on the Range itself copies */
    ray_retain(r);
    ray_t* a = ray_vec_append(r, &z);
    TEST_ASSERT_TRUE(!RAY_IS_ERR(a) && a != r && a->enc == RAY_VENC_PLAIN && a->len == 2001);
    ray_release(a);
    ray_release(r);
    int64_t v = 42;
    ray_t* c = ray_const_new(RAY_I64, &v, 100);
    int64_t k0 = ray_enc_decodes(RAY_VENC_CONST);
    TEST_ASSERT_EQ_I(((const int64_t*)ray_data(c))[99], 42);
    TEST_ASSERT_EQ_I(ray_enc_decodes(RAY_VENC_CONST), k0 + 1);
    ray_release(c);
    ray_mem_stats(&s1);
    TEST_ASSERT_EQ_U(s1.bytes_allocated, s0.bytes_allocated);
    PASS();
}

/* Slices, reverse, take and concat stay Range / Const. */
static test_result_t test_gen_shape(void) {
    ray_t* r = ray_range_try(RAY_I32, 100, -7, 500);
    ray_t* s = ray_vec_slice(r, 10, 20);
    TEST_ASSERT_TRUE(ray_is_range(s) && s->len == 20 && ray_range_start(s) == 100 - 70);
    ray_t* v = ray_gen_reverse(r);
    TEST_ASSERT_TRUE(ray_is_range(v) && ray_range_step(v) == 7 && ray_range_start(v) == 100 - 7 * 499);
    ray_t* t = ray_gen_take(r, -3);
    TEST_ASSERT_TRUE(ray_is_range(t) && t->len == 3 && ray_range_start(t) == 100 - 7 * 497);
    ray_t* a = ray_vec_slice(r, 0, 250);
    ray_t* b = ray_vec_slice(r, 250, 250);
    ray_t* ab = ray_vec_concat(a, b);
    TEST_ASSERT_TRUE(ray_is_range(ab) && ab->len == 500 && ray_range_step(ab) == -7);
    ray_t* ba = ray_vec_concat(b, a);                   /* not one sequence: plain */
    TEST_ASSERT_TRUE(!RAY_IS_ERR(ba) && ba->enc == RAY_VENC_PLAIN && ba->len == 500);
    ray_release(s); ray_release(v); ray_release(t); ray_release(a); ray_release(b);
    ray_release(ab); ray_release(ba); ray_release(r);
    PASS();
}

/* Bits runs: every [lo, hi) and its complement against a bit loop. */
static test_result_t test_gen_bits_run(void) {
    static const int64_t ns[] = { 0, 1, 63, 64, 65, 1023, 1024, 1025, 3000 };
    for (size_t k = 0; k < sizeof ns / sizeof ns[0]; k++) {
        int64_t n = ns[k];
        int64_t cuts[] = { 0, 1, n / 3, n / 2, n - 1, n };
        for (int i = 0; i < 6; i++) for (int j = i; j < 6; j++) for (int o = 0; o < 2; o++) {
            int64_t lo = cuts[i] < 0 ? 0 : cuts[i], hi = cuts[j] < lo ? lo : cuts[j];
            ray_t* b = ray_bits_run(n, lo, hi, o);
            int64_t cnt = 0;
            for (int64_t r = 0; r < n; r++) {
                bool want = (r >= lo && r < hi) != (o != 0);
                TEST_ASSERT_EQ_I(ray_bits_get(b, r), want);
                cnt += want;
            }
            TEST_ASSERT_EQ_I(ray_bits_count(b), cnt);
            ray_release(b);
        }
    }
    PASS();
}

const test_entry_t gen_entries[] = {
    { "gen/construct", test_gen_construct, gen_setup, gen_teardown },
    { "gen/fill",      test_gen_fill,      gen_setup, gen_teardown },
    { "gen/pin_cow",   test_gen_pin_cow,   gen_setup, gen_teardown },
    { "gen/shape",     test_gen_shape,     gen_setup, gen_teardown },
    { "gen/bits_run",  test_gen_bits_run,  gen_setup, gen_teardown },
    { NULL, NULL, NULL, NULL },
};
