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
 * Bits — a RAY_BOOL vector stored one bit per row (RAY_VENC_BITS).
 *
 * Header: type RAY_BOOL, enc RAY_VENC_BITS, len = rows, attrs 0, stat_lo =
 * the number of true rows (stat_hi 0).  BOOL is non-nullable, so there is
 * no null plane.
 *
 * Payload (owned, at the payload start, 64-byte aligned):
 *
 *   uint64_t words[ceil(len/64)]     bit r is row r; bits past len are 0
 *   uint8_t  seg_flags[n_segs]       RAY_SEL_NONE / ALL / MIX per segment of
 *                                    RAY_BITS_SEG_ROWS (= RAY_MORSEL_ELEMS)
 *                                    rows, padded to 8 bytes
 *   uint16_t seg_popcnt[n_segs]      true rows per segment, padded to 8 bytes
 *
 * The segment summaries mirror the RAY_SEL bitmap (ops/ops.h): a reader
 * skips a NONE segment, takes an ALL segment whole, and tests bits only in a
 * MIX one.  A segment is 16 whole words, so segment boundaries are word
 * boundaries.
 *
 * Bits is immutable.  Producers build it zeroed (ray_bits_new), write the
 * words, then ray_bits_finish computes the tail mask, the summaries and the
 * total.  Code that knows the encoding reads the words in place; anything
 * else calls ray_data and gets a byte decode made once and pinned in the
 * sidecar for the vector's lifetime (ray_bits_data, the shared
 * ray_side_pin).  A write (ray_cow) yields a plain byte BOOL copy.  A slice
 * is a Bits copy of the window (ray_bits_slice), never a View.
 *
 * Accessors read the payload through v->data, never ray_data (which would
 * decode).
 */

#ifndef RAY_BITS_H
#define RAY_BITS_H

#include <rayforce.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RAY_BITS_SEG_ROWS   1024    /* == RAY_MORSEL_ELEMS (static-asserted in bits.c) */
#define RAY_BITS_SEG_WORDS  (RAY_BITS_SEG_ROWS / 64)

/* Segment flags: the RAY_SEL_NONE / ALL / MIX values (ops/ops.h). */
#define RAY_BITS_NONE 0
#define RAY_BITS_ALL  1
#define RAY_BITS_MIX  2

static inline int64_t ray_bits_nwords(int64_t n) { return n > 0 ? (n + 63) >> 6 : 0; }
static inline int64_t ray_bits_nsegs(int64_t n)  { return n > 0 ? (n + RAY_BITS_SEG_ROWS - 1) / RAY_BITS_SEG_ROWS : 0; }

/* Bytes the payload of an n-row Bits vector occupies. */
static inline size_t ray_bits_payload_bytes(int64_t n) {
    size_t s = (size_t)ray_bits_nsegs(n);
    return (size_t)ray_bits_nwords(n) * 8 + ((s + 7u) & ~(size_t)7u) + ((s * 2u + 7u) & ~(size_t)7u);
}

static inline uint64_t* ray_bits_words(ray_t* v) { return (uint64_t*)(void*)v->data; }
static inline uint8_t*  ray_bits_flags(ray_t* v) {
    return v->data + (size_t)ray_bits_nwords(v->len) * 8;
}
static inline uint16_t* ray_bits_popcnt(ray_t* v) {
    size_t s = (size_t)ray_bits_nsegs(v->len);
    return (uint16_t*)(void*)(ray_bits_flags(v) + ((s + 7u) & ~(size_t)7u));
}
/* True rows (header stat_lo). */
static inline int64_t ray_bits_count(const ray_t* v) { return v->stat_lo; }
/* Row i (in range). */
static inline bool ray_bits_get(const ray_t* v, int64_t i) {
    return (((const uint64_t*)(const void*)v->data)[i >> 6] >> (i & 63)) & 1u;
}
/* Row i (in range) of a RAY_BOOL vector of any encoding: a bit test for
 * Bits, the byte otherwise (never a decode). */
static inline bool ray_bool_at(ray_t* v, int64_t i) {
    if (v->enc == RAY_VENC_BITS) return ray_bits_get(v, i);
    return ((const uint8_t*)ray_data(v))[i] != 0;
}
/* Set row i of a Bits vector under construction (built zeroed by
 * ray_bits_new) when b: a producer's loop writes the words directly, then
 * calls ray_bits_finish once. */
static inline void ray_bits_put(ray_t* v, int64_t i, bool b) {
    ((uint64_t*)(void*)v->data)[i >> 6] |= (uint64_t)b << (i & 63);
}
/* Rows in segment s of an n-row vector. */
static inline int64_t ray_bits_seg_rows(int64_t n, int64_t s) {
    int64_t r = n - s * RAY_BITS_SEG_ROWS;
    return r < RAY_BITS_SEG_ROWS ? r : RAY_BITS_SEG_ROWS;
}

/* An n-row Bits vector, every row false (summaries consistent: NONE, 0). */
ray_t* ray_bits_new(int64_t n);
/* An n-row Bits vector with every row `val`. */
ray_t* ray_bits_const(int64_t n, bool val);
/* Clear the bits past len, then compute the segment flags, popcounts and
 * the total from the words. */
void   ray_bits_finish(ray_t* v);
/* A Bits copy of a RAY_BOOL vector of any encoding (a nonzero byte is
 * true); a Bits input is returned retained. */
ray_t* ray_bits_from_bool(ray_t* b);
/* Rows [start, start+n) as bytes 0/1 into out. */
void   ray_bits_decode_range(ray_t* v, int64_t start, int64_t n, uint8_t* out);
/* A fresh plain byte RAY_BOOL vector with v's rows (not pinned, not counted). */
ray_t* ray_bits_decode(ray_t* v);

/* ray_data's arm: the pinned byte decode's payload (decoded and pinned on
 * first use, counted in ray_enc_decodes); NULL when that decode fails, the
 * message left in ray_error_msg.  ray_bits_pin: the pinned decode itself,
 * borrowed, or an owned error.  ray_bits_cow: ray_cow's arm: consumes v,
 * returns a fresh plain copy (or an owned error, v kept). */
void*  ray_bits_data(ray_t* v);
ray_t* ray_bits_pin(ray_t* v);
ray_t* ray_bits_cow(ray_t* v);

/* Debug builds: abort when v's pinned decode no longer holds v's rows —
 * a writer wrote through ray_data into the decode instead of making a
 * plain copy (ray_cow); checked when v is freed. */
void   ray_bits_check_pin(ray_t* v);

/* Rows [off, off+len) of v as a fresh Bits vector (range checked by the
 * caller). */
ray_t* ray_bits_slice(ray_t* v, int64_t off, int64_t len);

/* Word-wise boolean operations. */
typedef enum { RAY_BITS_AND, RAY_BITS_OR, RAY_BITS_XOR, RAY_BITS_XNOR } ray_bits_op_t;

/* ---- Producing Bits in the producing loop ----
 *
 * A producer computes a morsel's rows as bytes (nonzero = true) into a
 * buffer of at most RAY_BITS_SEG_ROWS, then packs them into the words right
 * there, in cache: never a whole byte vector plus a second pass.
 *
 * ray_bits_pack_seg: segment s's `rows` bytes into its words, its flag and
 * popcount (the segment's words beyond `rows` are left as zero).
 * ray_bits_seal: stat_lo from the popcounts, once
 * every segment is packed by ray_bits_pack_seg.
 *
 * ray_bits_build: an n-row Bits vector whose rows `fill` writes as bytes,
 * one block at a time (start a multiple of RAY_BITS_BUILD_ROWS, rows <=
 * RAY_BITS_BUILD_ROWS: a few segments, still in cache when packed), across
 * the pool when n is large and `par` holds (fill must then be safe to run
 * concurrently on distinct ranges).  fill returns false to stop (an error
 * the caller recorded in ctx): the result is then an owned "cancel" error
 * unless the caller replaces it. */
#define RAY_BITS_BUILD_ROWS (8 * RAY_BITS_SEG_ROWS)   /* == the pool's task grain */
typedef bool (*ray_bits_fill_fn)(void* ctx, int64_t start, int64_t rows, uint8_t* out);
void   ray_bits_pack_seg(ray_t* v, int64_t s, const uint8_t* bytes, int64_t rows);
void   ray_bits_seal(ray_t* v);
ray_t* ray_bits_build(int64_t n, ray_bits_fill_fn fill, void* ctx, bool par);
/* ray_bits_build into v, an existing zeroed Bits vector (ray_bits_new):
 * false when fill stopped (v is then incomplete). */
bool   ray_bits_build_into(ray_t* v, ray_bits_fill_fn fill, void* ctx, bool par);

/* Bytes a[0..n) (nonzero = true) as Bits, negated when `neg`; and
 * a op b of two byte arrays, as Bits: packed a word at a time with the
 * segment summaries in the same pass. */
ray_t* ray_bits_of_bytes(const uint8_t* a, int64_t n, bool neg);
ray_t* ray_bits_of_bytes2(ray_bits_op_t op, const uint8_t* a, const uint8_t* b, int64_t n);

/* ---- Shape ops (Bits out, read in place) ---- */
/* Rows idx[0..n) of v (each in range) as Bits. */
ray_t* ray_bits_gather(ray_t* v, const int64_t* idx, int64_t n);
/* a then b (RAY_BOOL vectors of any encoding) as Bits. */
ray_t* ray_bits_concat(ray_t* a, ray_t* b);
/* v's rows last to first, as Bits. */
ray_t* ray_bits_reverse(ray_t* v);
/* An n-row Bits vector true on rows [lo, hi) (0 <= lo <= hi <= n), or
 * everywhere else when `outside`: whole words set at once. */
ray_t* ray_bits_run(int64_t n, int64_t lo, int64_t hi, bool outside);
/* An n-row sorted Bits vector holding c true rows: false rows first
 * (ascending) or true rows first (desc). */
ray_t* ray_bits_sorted(int64_t n, int64_t c, bool desc);
/* The stable ascending (desc: descending) sort permutation of v as an I64
 * vector: a counting sort from the words. */
ray_t* ray_bits_sort_idx(ray_t* v, bool desc);
/* Each row of v widened to `type` (B8/U8/I16/I32/I64/F32/F64 and the
 * integer temporals: 0 / 1) into out, rows [start, start + n). */
void   ray_bits_widen(ray_t* v, int64_t start, int64_t n, int8_t type, void* out);

/* In-place consumers (no decode). */
/* NOT of a Bits vector, as Bits. */
ray_t* ray_bits_not(ray_t* v);
/* a op b, as Bits: a is Bits, b a RAY_BOOL vector of the same length in any
 * encoding (a Bits b is read in place, a plain one packed segment by
 * segment).  NONE / ALL segments short-circuit. */
ray_t* ray_bits_binop(ray_bits_op_t op, ray_t* a, ray_t* b);
/* a op an atom truth value, as Bits (a retained copy or a constant). */
ray_t* ray_bits_binop_scalar(ray_bits_op_t op, ray_t* a, bool s);
/* Whether v's true rows form one run [*lo, *lo + count): found from the
 * first and last nonzero words, no per-row loop. */
bool   ray_bits_run_of(ray_t* v, int64_t* lo);
/* The positions of the true rows, ascending, as an I64 vector. */
ray_t* ray_bits_where(ray_t* v);
/* The same positions as a user-visible `where` hands them out: a Range for
 * one run, Packed lanes over the first position (the width from the last
 * one, found from the words) otherwise, plain when no lane fits. */
ray_t* ray_bits_where_enc(ray_t* v);
/* The same positions written to out (room for ray_bits_count(v)); the
 * number written. */
int64_t ray_bits_fill_rows(ray_t* v, int64_t* out);
/* Whether a binary builtin's operands take the Bits arm: either operand is
 * a Bits vector, and the pair is two BOOL vectors or a BOOL vector and a
 * BOOL atom, in either order. */
bool   ray_bits_pair(ray_t* a, ray_t* b);

#endif /* RAY_BITS_H */
