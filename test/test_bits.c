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

/* The Bits encoding (vec/bits.h): representation, the pinned decode, COW,
 * slices, memory accounting, and the in-place consumers against the byte
 * vector they replace. */

#include "test.h"
#include <rayforce.h>
#include "mem/heap.h"
#include "mem/cow.h"
#include "core/block.h"
#include "ops/ops.h"
#include "ops/rowsel.h"
#include "vec/bits.h"
#include "table/sym.h"
#include <string.h>

static void bits_setup(void)    { ray_heap_init(); (void)ray_sym_init(); }
static void bits_teardown(void) { ray_sym_destroy(); ray_heap_destroy(); }

static const int64_t LENS[] = { 0, 1, 63, 64, 65, 1023, 1024, 1025, 3000 };
#define NLENS ((int)(sizeof(LENS) / sizeof(LENS[0])))
#define NPATS 5

/* Pattern p at row i: all true, all false, alternating, segmented (a true
 * segment, a false segment, then every third row), sparse (row 7 mod 997)
 * with non-canonical true bytes (2, 0xFF) mixed in. */
static uint8_t pat(int p, int64_t i) {
    switch (p) {
    case 0: return 1;
    case 1: return 0;
    case 2: return (uint8_t)(i & 1);
    case 3: return i < 1024 ? 1 : i < 2048 ? 0 : (uint8_t)(i % 3 == 0);
    default: return (uint8_t)(i % 997 == 7 ? (i & 1 ? 0xFF : 2) : 0);
    }
}

static ray_t* bytes_vec(int p, int64_t n) {
    ray_t* v = ray_vec_new(RAY_BOOL, n);
    uint8_t* d = (uint8_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) d[i] = pat(p, i);
    v->len = n;
    return v;
}

/* The representation: words, tail, segment flags / popcounts, total. */
static bool check_layout(ray_t* b, int p, int64_t n) {
    if (!ray_is_bits(b) || b->type != RAY_BOOL || b->len != n) return false;
    const uint64_t* w = ray_bits_words(b);
    int64_t total = 0;
    for (int64_t i = 0; i < n; i++) {
        bool want = pat(p, i) != 0;
        if (ray_bits_get(b, i) != want) return false;
        total += want;
    }
    if ((n & 63) && (w[n >> 6] >> (n & 63)) != 0) return false;   /* tail bits zero */
    if (ray_bits_count(b) != total) return false;
    for (int64_t s = 0; s < ray_bits_nsegs(n); s++) {
        int64_t rows = ray_bits_seg_rows(n, s), c = 0;
        for (int64_t i = 0; i < rows; i++) c += pat(p, s * 1024 + i) != 0;
        if (ray_bits_popcnt(b)[s] != c) return false;
        uint8_t f = c == 0 ? RAY_SEL_NONE : c == rows ? RAY_SEL_ALL : RAY_SEL_MIX;
        if (ray_bits_flags(b)[s] != f) return false;
    }
    return true;
}

static test_result_t test_bits_layout(void) {
    for (int li = 0; li < NLENS; li++) {
        for (int p = 0; p < NPATS; p++) {
            int64_t n = LENS[li];
            ray_t* m = bytes_vec(p, n);
            ray_t* b = ray_bits_from_bool(m);
            TEST_ASSERT_FMT(!RAY_IS_ERR(b) && check_layout(b, p, n), "layout n=%lld p=%d", (long long)n, p);
            /* sizes come from the bit payload, never len bytes */
            TEST_ASSERT_EQ_U(ray_block_size(b), RAY_HDR_SIZE + ray_bits_payload_bytes(n));
            TEST_ASSERT_TRUE(ray_block_data_bytes(b) >= ray_bits_payload_bytes(n));
            /* the decode is the canonical bytes */
            ray_t* d = ray_bits_decode(b);
            TEST_ASSERT_EQ_I(d->enc, RAY_VENC_PLAIN);
            for (int64_t i = 0; i < n; i++)
                TEST_ASSERT_FMT(((uint8_t*)ray_data(d))[i] == (pat(p, i) != 0), "decode n=%lld p=%d i=%lld",
                                (long long)n, p, (long long)i);
            if (n > 70) {
                uint8_t buf[70];
                ray_bits_decode_range(b, 5, 70, buf);
                for (int64_t i = 0; i < 70; i++) TEST_ASSERT_TRUE(buf[i] == (pat(p, 5 + i) != 0));
            }
            /* a Bits input to ray_bits_from_bool comes back retained */
            ray_t* b2 = ray_bits_from_bool(b);
            TEST_ASSERT_EQ_PTR(b2, b);
            ray_release(b2);
            ray_release(d);
            ray_release(b);
            ray_release(m);
        }
    }
    /* constants and the zeroed constructor */
    ray_t* z = ray_bits_new(3000);
    TEST_ASSERT_EQ_I(ray_bits_count(z), 0);
    TEST_ASSERT_EQ_I(ray_bits_flags(z)[2], RAY_SEL_NONE);
    ray_release(z);
    ray_t* t = ray_bits_const(1025, true);
    TEST_ASSERT_EQ_I(ray_bits_count(t), 1025);
    TEST_ASSERT_EQ_I(ray_bits_flags(t)[0], RAY_SEL_ALL);
    TEST_ASSERT_EQ_I(ray_bits_flags(t)[1], RAY_SEL_ALL);
    TEST_ASSERT_EQ_U(ray_bits_words(t)[16] >> 1, 0u);
    ray_release(t);
    PASS();
}

/* ray_data decodes once, pins the decode in the sidecar, counts it once;
 * header copies share the pin; release returns every byte. */
static test_result_t test_bits_pin(void) {
    ray_t* m = bytes_vec(3, 3000);
    ray_mem_stats_t s0, s1;
    ray_mem_stats(&s0);
    ray_t* b = ray_bits_from_bool(m);
    int64_t c0 = ray_enc_decodes(RAY_VENC_BITS);
    TEST_ASSERT_NULL(ray_side_decoded(b));
    const uint8_t* p1 = (const uint8_t*)ray_data(b);
    TEST_ASSERT_NOT_NULL(p1);
    TEST_ASSERT_EQ_I(ray_enc_decodes(RAY_VENC_BITS), c0 + 1);
    const uint8_t* p2 = (const uint8_t*)ray_data(b);
    TEST_ASSERT_EQ_PTR(p1, p2);
    TEST_ASSERT_EQ_I(ray_enc_decodes(RAY_VENC_BITS), c0 + 1);
    TEST_ASSERT_MEM_EQ(3000, p1, ray_data(m));
    TEST_ASSERT_TRUE(ray_is_bits(b));                 /* still Bits: the decode lives aside */
    ray_t* pin = ray_side_decoded(b);
    TEST_ASSERT_NOT_NULL(pin);
    TEST_ASSERT_EQ_I(pin->enc, RAY_VENC_PLAIN);
    /* a header copy carries the payload and shares the sidecar */
    ray_t* c = ray_alloc_copy(b);
    TEST_ASSERT_TRUE(ray_is_bits(c));
    TEST_ASSERT_TRUE(check_layout(c, 3, 3000));
    TEST_ASSERT_EQ_PTR(ray_data(c), p1);
    TEST_ASSERT_EQ_I(ray_enc_decodes(RAY_VENC_BITS), c0 + 1);
    ray_release(c);
    /* a block copy too */
    ray_t* bc = ray_block_copy(b);
    TEST_ASSERT_TRUE(check_layout(bc, 3, 3000));
    ray_release(bc);
    /* an empty Bits vector needs no decode */
    ray_t* e = ray_bits_new(0);
    TEST_ASSERT_NOT_NULL(ray_data(e));
    TEST_ASSERT_NULL(ray_side_decoded(e));
    ray_release(e);
    ray_release(b);
    ray_mem_stats(&s1);
    TEST_ASSERT_EQ_U(s1.bytes_allocated, s0.bytes_allocated);
    ray_release(m);
    PASS();
}

/* A write makes a plain copy; the Bits original keeps its rows. */
static test_result_t test_bits_cow(void) {
    ray_t* m = bytes_vec(2, 1025);
    ray_t* b = ray_bits_from_bool(m);
    TEST_ASSERT_FALSE(ray_cow_can_reuse_header(b));
    /* sole owner, unpinned */
    ray_retain(b);
    ray_t* w = ray_cow(b);
    TEST_ASSERT_TRUE(w != b);
    TEST_ASSERT_EQ_I(w->enc, RAY_VENC_PLAIN);
    TEST_ASSERT_EQ_I(w->len, 1025);
    TEST_ASSERT_MEM_EQ(1025, ray_data(w), ray_data(m));
    uint8_t one = 1;
    w = ray_vec_set(w, 0, &one);
    TEST_ASSERT_TRUE(!RAY_IS_ERR(w) && ((uint8_t*)ray_data(w))[0] == 1);
    TEST_ASSERT_FALSE(ray_bits_get(b, 0));            /* row 0 of the alternating mask */
    ray_release(w);
    /* pinned: the copy comes from the pin, the pin is untouched */
    const uint8_t* pd = (const uint8_t*)ray_data(b);
    ray_retain(b);
    ray_t* w2 = ray_cow(b);
    TEST_ASSERT_TRUE(w2 != b && (const uint8_t*)ray_data(w2) != pd);
    w2 = ray_vec_append(w2, &one);
    TEST_ASSERT_EQ_I(w2->len, 1026);
    TEST_ASSERT_EQ_I(pd[0], 0);
    ray_release(w2);
    /* an append on the Bits value itself copies too */
    ray_retain(b);
    ray_t* w3 = ray_vec_append(b, &one);
    TEST_ASSERT_TRUE(!RAY_IS_ERR(w3) && w3 != b && w3->enc == RAY_VENC_PLAIN && w3->len == 1026);
    ray_release(w3);
    TEST_ASSERT_TRUE(check_layout(b, 2, 1025));
    ray_release(b);
    ray_release(m);
    PASS();
}

/* A slice is a Bits copy of the window. */
static test_result_t test_bits_slice(void) {
    ray_t* m = bytes_vec(3, 3000);
    ray_t* b = ray_bits_from_bool(m);
    static const int64_t offs[] = { 0, 1, 63, 64, 65, 1000, 2047 };
    static const int64_t lens[] = { 0, 1, 64, 65, 900, 953 };
    for (size_t i = 0; i < sizeof(offs) / sizeof(offs[0]); i++) {
        for (size_t j = 0; j < sizeof(lens) / sizeof(lens[0]); j++) {
            int64_t o = offs[i], l = lens[j];
            if (o + l > 3000) continue;
            ray_t* s = ray_vec_slice(b, o, l);
            TEST_ASSERT_TRUE(!RAY_IS_ERR(s) && ray_is_bits(s) && s->len == l);
            int64_t c = 0;
            for (int64_t r = 0; r < l; r++) {
                TEST_ASSERT_FMT(ray_bits_get(s, r) == (pat(3, o + r) != 0), "slice %lld+%lld row %lld",
                                (long long)o, (long long)l, (long long)r);
                c += ray_bits_get(s, r);
            }
            TEST_ASSERT_EQ_I(ray_bits_count(s), c);
            if (l & 63) TEST_ASSERT_EQ_U(ray_bits_words(s)[l >> 6] >> (l & 63), 0u);
            ray_release(s);
        }
    }
    TEST_ASSERT_NULL(ray_side_decoded(b));            /* slicing decoded nothing */
    ray_release(b);
    ray_release(m);
    PASS();
}

/* not / and / or / xor / xnor, where and the selections against bytes. */
static test_result_t test_bits_consumers(void) {
    for (int li = 0; li < NLENS; li++) {
        int64_t n = LENS[li];
        for (int p = 0; p < NPATS; p++) {
            ray_t* m = bytes_vec(p, n);
            ray_t* q = bytes_vec((p + 2) % NPATS, n);
            ray_t* b = ray_bits_from_bool(m);
            ray_t* bq = ray_bits_from_bool(q);
            ray_t* nb = ray_bits_not(b);
            for (int64_t i = 0; i < n; i++) TEST_ASSERT_TRUE(ray_bits_get(nb, i) == !pat(p, i));
            TEST_ASSERT_EQ_I(ray_bits_count(nb), n - ray_bits_count(b));
            ray_t* again = ray_bits_new(n);             /* the summaries NOT kept = a fresh finish */
            if (n) memcpy(ray_bits_words(again), ray_bits_words(nb), (size_t)ray_bits_nwords(n) * 8);
            ray_bits_finish(again);
            TEST_ASSERT_MEM_EQ(ray_bits_payload_bytes(n), again->data, nb->data);
            TEST_ASSERT_EQ_I(ray_bits_count(again), ray_bits_count(nb));
            ray_release(again);
            ray_release(nb);
            for (int op = RAY_BITS_AND; op <= RAY_BITS_XNOR; op++) {
                for (int plain_rhs = 0; plain_rhs < 2; plain_rhs++) {
                    ray_t* r = ray_bits_binop((ray_bits_op_t)op, b, plain_rhs ? q : bq);
                    TEST_ASSERT_TRUE(!RAY_IS_ERR(r) && ray_is_bits(r));
                    int64_t c = 0;
                    for (int64_t i = 0; i < n; i++) {
                        bool x = pat(p, i) != 0, y = pat((p + 2) % NPATS, i) != 0, z;
                        switch (op) {
                        case RAY_BITS_AND: z = x && y; break;
                        case RAY_BITS_OR:  z = x || y; break;
                        case RAY_BITS_XOR: z = x != y; break;
                        default:           z = x == y; break;
                        }
                        TEST_ASSERT_FMT(ray_bits_get(r, i) == z, "op %d n=%lld p=%d i=%lld", op,
                                        (long long)n, p, (long long)i);
                        c += z;
                    }
                    TEST_ASSERT_EQ_I(ray_bits_count(r), c);
                    ray_t* chk = ray_bits_from_bool(r);
                    TEST_ASSERT_EQ_PTR(chk, r);
                    ray_release(chk);
                    ray_t* rb = ray_bits_new(n);
                    if (n) memcpy(ray_bits_words(rb), ray_bits_words(r), (size_t)ray_bits_nwords(n) * 8);
                    ray_bits_finish(rb);
                    TEST_ASSERT_MEM_EQ(ray_bits_payload_bytes(n), rb->data, r->data);
                    ray_release(rb);
                    ray_release(r);
                }
            }
            /* where */
            ray_t* wb = ray_bits_where(b);
            int64_t j = 0;
            for (int64_t i = 0; i < n; i++)
                if (pat(p, i)) { TEST_ASSERT_EQ_I(((int64_t*)ray_data(wb))[j], i); j++; }
            TEST_ASSERT_EQ_I(wb->len, j);
            ray_release(wb);
            /* rowsel: byte-identical to the byte path, or both all-pass */
            ray_t* rs1 = ray_rowsel_from_pred(b);
            ray_t* rs2 = ray_rowsel_from_pred(m);
            TEST_ASSERT_TRUE((rs1 == NULL) == (rs2 == NULL));
            if (rs1) {
                ray_rowsel_t* m1 = ray_rowsel_meta(rs1);
                size_t sz = ray_rowsel_payload_bytes(m1->nrows, ray_rowsel_offsets(rs1)[m1->n_segs]);
                TEST_ASSERT_EQ_U(sz, ray_rowsel_payload_bytes(m1->nrows, ray_rowsel_offsets(rs2)[m1->n_segs]));
                TEST_ASSERT_MEM_EQ(sz, ray_data(rs1), ray_data(rs2));
                /* refine with Bits = refine with bytes */
                ray_t* f1 = ray_rowsel_refine(rs1, bq);
                ray_t* f2 = ray_rowsel_refine(rs1, q);
                TEST_ASSERT_TRUE((f1 == NULL) == (f2 == NULL));
                if (f1) {
                    ray_rowsel_t* fm = ray_rowsel_meta(f1);
                    TEST_ASSERT_EQ_I(fm->total_pass, ray_rowsel_meta(f2)->total_pass);
                    size_t fsz = ray_rowsel_payload_bytes(fm->nrows, ray_rowsel_offsets(f1)[fm->n_segs]);
                    TEST_ASSERT_MEM_EQ(fsz, ray_data(f1), ray_data(f2));
                    ray_rowsel_release(f1);
                    ray_rowsel_release(f2);
                }
            }
            if (rs1) ray_rowsel_release(rs1);
            if (rs2) ray_rowsel_release(rs2);
            /* RAY_SEL */
            ray_t* s1 = ray_sel_from_pred(b);
            ray_t* s2 = ray_sel_from_pred(m);
            TEST_ASSERT_EQ_I(ray_sel_meta(s1)->total_pass, ray_sel_meta(s2)->total_pass);
            TEST_ASSERT_EQ_U(ray_block_size(s1), ray_block_size(s2));
            TEST_ASSERT_MEM_EQ(ray_block_size(s1) - RAY_HDR_SIZE, ray_data(s1), ray_data(s2));
            ray_release(s1);
            ray_release(s2);
            TEST_ASSERT_NULL(ray_side_decoded(b));    /* none of the above decoded b */
            TEST_ASSERT_NULL(ray_side_decoded(bq));
            ray_release(bq);
            ray_release(b);
            ray_release(q);
            ray_release(m);
        }
    }
    /* scalar forms */
    ray_t* m = bytes_vec(3, 3000);
    ray_t* b = ray_bits_from_bool(m);
    ray_t* r = ray_bits_binop_scalar(RAY_BITS_AND, b, false);
    TEST_ASSERT_EQ_I(ray_bits_count(r), 0);
    ray_release(r);
    r = ray_bits_binop_scalar(RAY_BITS_OR, b, true);
    TEST_ASSERT_EQ_I(ray_bits_count(r), 3000);
    ray_release(r);
    r = ray_bits_binop_scalar(RAY_BITS_AND, b, true);
    TEST_ASSERT_EQ_PTR(r, b);
    ray_release(r);
    r = ray_bits_binop_scalar(RAY_BITS_XNOR, b, false);
    TEST_ASSERT_EQ_I(ray_bits_count(r), 3000 - ray_bits_count(b));
    ray_release(r);
    ray_t* short5 = bytes_vec(0, 5);
    r = ray_bits_binop(RAY_BITS_AND, b, short5);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_error_free(r);
    ray_release(short5);
    ray_release(b);
    ray_release(m);
    PASS();
}

const test_entry_t bits_entries[] = {
    { "bits/layout",    test_bits_layout,    bits_setup, bits_teardown },
    { "bits/pin",       test_bits_pin,       bits_setup, bits_teardown },
    { "bits/cow",       test_bits_cow,       bits_setup, bits_teardown },
    { "bits/slice",     test_bits_slice,     bits_setup, bits_teardown },
    { "bits/consumers", test_bits_consumers, bits_setup, bits_teardown },
    { NULL, NULL, NULL, NULL },
};
