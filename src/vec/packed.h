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
 * Packed — an integer vector stored as narrow unsigned lanes
 * (RAY_VENC_PACKED8 / 16 / 32: enc low 2 bits = 0 / 1 / 2 for 1 / 2 / 4-byte
 * lanes).
 *
 * Header: the logical type (I16, I32, I64, DATE, TIME, TIMESTAMP) with lanes
 * narrower than its elements; enc_b (opB) = base, enc_a unused; stat_lo /
 * stat_hi bound the non-null rows (exact or conservative: every non-null row
 * lies in [stat_lo, stat_hi], and base <= stat_lo); RAY_ATTR_HAS_NULLS is the
 * usual hint (set when a null row may exist).
 *
 * Payload (owned): len lanes of 1, 2 or 4 bytes.  Row i = base + lane[i];
 * the all-ones lane is null, so a lane holds 0 .. lane max - 1.
 *
 * Packed is immutable.  Producers allocate it (ray_packed_new), write the
 * lanes and set the stats (ray_packed_set_stats).  Code that knows the
 * encoding reads the lanes in place (reductions, comparisons as lane-range
 * tests, base moves, sorts and distinct over narrow lanes, gathers); readers
 * generate the rows they read (ray_packed_fill: a morsel, a scan's range, one
 * element); anything else calls ray_data and gets a plain decode made once
 * and pinned in the sidecar for the vector's lifetime (ray_packed_data, the
 * shared ray_side_pin).  A write (ray_cow) yields a plain copy.  A slice is a
 * Packed copy of the window (ray_packed_slice), never a View.
 *
 * Accessors read the payload through v->data, never ray_data (which would
 * decode).
 *
 * The lane kernels below that only move, compare or count lanes (slice,
 * reverse, take, gather, sort, sort_idx, distinct, group) also take a Dict
 * vector (vec/vdict.h): its codes are lanes in value order with the same
 * all-ones null, and the output is a Dict over the same dictionary.
 */

#ifndef RAY_PACKED_H
#define RAY_PACKED_H

#include <rayforce.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Lane bytes (1, 2 or 4), base, null lane. */
static inline uint8_t ray_packed_lw(const ray_t* v)    { return (uint8_t)(1u << (v->enc & 3u)); }
static inline int64_t ray_packed_base(const ray_t* v)  { return v->enc_b; }
static inline uint32_t ray_packed_null_lane(uint8_t lw) {
    return (uint32_t)((1ull << (8u * lw)) - 1u);
}
/* Lane i (in range). */
static inline uint32_t ray_packed_lane(const ray_t* v, int64_t i) {
    switch (v->enc & 3u) {
    case 0:  return ((const uint8_t*)(const void*)v->data)[i];
    case 1:  return ((const uint16_t*)(const void*)v->data)[i];
    default: return ((const uint32_t*)(const void*)v->data)[i];
    }
}
/* Whether row i (in range) is null. */
static inline bool ray_packed_is_null(const ray_t* v, int64_t i) {
    return ray_packed_lane(v, i) == ray_packed_null_lane(ray_packed_lw(v));
}
/* Row i (in range, not null) as int64. */
static inline int64_t ray_packed_at(const ray_t* v, int64_t i) {
    return (int64_t)((uint64_t)v->enc_b + ray_packed_lane(v, i));
}

/* Types Packed can hold. */
bool    ray_packed_type_ok(int8_t type);
/* The narrowest lane width (1, 2, 4) holding non-null rows in [lo, hi] of
 * `type` (narrower than its elements); 0 when none does. */
uint8_t ray_packed_width(int8_t type, int64_t lo, int64_t hi);

/* An n-row Packed vector of `type`, lane width lw (narrower than the type's
 * elements), base `base`: lanes not written, stats [base, base], no null
 * hint.  An owned error on oom. */
ray_t*  ray_packed_new(int8_t type, uint8_t lw, int64_t base, int64_t n);
/* Set the stats (the bounds of the non-null rows) and the null hint. */
void    ray_packed_set_stats(ray_t* v, int64_t lo, int64_t hi, bool nulls);
/* x (a vector of any encoding) as Packed at the narrowest width its rows
 * admit (.sys.encode); NULL when its type holds no Packed or no lane width
 * fits its values. */
ray_t*  ray_packed_encode(ray_t* x);

/* Rows [start, start + n) of v (in range) as element bytes into out (a null
 * row as the type's sentinel). */
void    ray_packed_fill(ray_t* v, int64_t start, int64_t n, void* out);
/* Row i of v (in range) as an atom (a typed null for a null row). */
ray_t*  ray_packed_atom(ray_t* v, int64_t i);
/* A fresh plain vector with v's rows (not pinned, not counted). */
ray_t*  ray_packed_decode(ray_t* v);
/* The same, widened across the pool for a long v (or v's pinned decode,
 * retained, when it has one: read it, never write it). */
ray_t*  ray_packed_decode_par(ray_t* v);

/* ray_data's arm: the pinned plain decode's payload (decoded and pinned on
 * first use, counted in ray_enc_decodes); NULL when that decode fails, the
 * message left in ray_error_msg.  ray_packed_pin: the pinned decode itself,
 * borrowed, or an owned error.  ray_packed_cow: ray_cow's arm: consumes v,
 * returns a fresh plain copy (or an owned error, v kept). */
void*   ray_packed_data(ray_t* v);
ray_t*  ray_packed_pin(ray_t* v);
ray_t*  ray_packed_cow(ray_t* v);
/* Debug builds: abort when v's pinned decode no longer holds v's rows — a
 * writer wrote through ray_data into the decode instead of making a plain
 * copy (ray_cow); checked when v is freed. */
void    ray_packed_check_pin(ray_t* v);

/* ---- Producers ---- */
/* n int64 values src (none null) as lw-byte lanes less base (lw 8: copied
 * as they are).  The producer's own copy step, not a second pass. */
void    ray_packed_narrow(void* dst, uint8_t lw, const int64_t* src, int64_t n, int64_t base);
/* n non-null int64 values of `type` known to lie in [lo, hi] as Packed at
 * the narrowest width over base lo, stats [lo, hi]; NULL when no lane width
 * fits (the caller writes plain). */
ray_t*  ray_packed_from_i64(int8_t type, const int64_t* src, int64_t n, int64_t lo, int64_t hi);
/* n positions into a len-row vector as Packed I64 over base 0 (the width
 * from len, stats [0, len - 1], no nulls), lanes not written; NULL when no
 * lane width holds len - 1. */
ray_t*  ray_packed_positions(int64_t n, int64_t len);

/* ---- Shape ops (Packed out, lanes copied) ---- */
/* Rows [off, off + len) (range checked by the caller). */
ray_t*  ray_packed_slice(ray_t* v, int64_t off, int64_t len);
/* Rows last to first. */
ray_t*  ray_packed_reverse(ray_t* v);
/* (take n v): |n| rows from the front (n >= 0) or the back, cycling past
 * len; NULL for an empty v (the caller's rule). */
ray_t*  ray_packed_take(ray_t* v, int64_t n);
/* Rows idx[0..n) of v; with `checked`, a position outside [0, len) gives a
 * null row (at's rule), else each is in range. */
ray_t*  ray_packed_gather(ray_t* v, const int64_t* idx, int64_t n, bool checked);
/* a then b (both Packed, one type) as Packed, rebased onto one base; NULL
 * when no lane width holds both. */
ray_t*  ray_packed_concat(ray_t* a, ray_t* b);
/* a then b, one Packed and the other a plain vector of the same type no
 * longer than it, as Packed over the bounds of both (the plain side's read
 * while its lanes are written); NULL when no lane width holds them. */
ray_t*  ray_packed_concat_plain(ray_t* a, ray_t* b);
/* v's rows as integer `type` (I16 / I32 / I64) when every non-null row fits
 * it and a lane is still narrower than its elements; NULL otherwise. */
ray_t*  ray_packed_cast(ray_t* v, int8_t type);

/* ---- In place ---- */
/* sum / min / max / avg / first / last (OP_SUM, OP_MIN, OP_MAX, OP_AVG,
 * OP_FIRST, OP_LAST) of v as the plain reduction answers them, from the
 * lanes and base * count; NULL when it does not apply (the caller reduces
 * as usual). */
ray_t*  ray_packed_reduce(uint16_t op, ray_t* v);
/* The first (last: the last) row of a non-empty v as an atom; with
 * `skip_nulls`, the first (last) non-null row, a typed null when none (the
 * DAG reductions' rule for I64). */
ray_t*  ray_packed_first_last(ray_t* v, bool last, bool skip_nulls);
/* v ascending (desc: descending; nulls first ascending, last descending) as
 * Packed, and its stable sort permutation (I64): counting sorts over 1 / 2
 * byte lanes, two 16-bit radix passes over 4-byte lanes. */
ray_t*  ray_packed_sort(ray_t* v, bool desc);
ray_t*  ray_packed_sort_idx(ray_t* v, bool desc);
/* The same permutation as Packed positions (ray_packed_positions) when a
 * lane holds len - 1 (iasc / idesc hand it out). */
ray_t*  ray_packed_sort_idx_enc(ray_t* v, bool desc);
/* The distinct rows, ascending (a null first), as Packed: 1 / 2-byte lanes
 * each their own slot, 4-byte lanes a bitmap of the lanes present when the
 * span is below 2^27; NULL past it (the caller's parallel kernel). */
ray_t*  ray_packed_distinct(ray_t* v);
/* (group v) over 1 / 2-byte lanes: each lane its own slot (no hash), keys
 * in first-occurrence order as Packed, each group's rows ascending (I64, or
 * with `enc` Packed positions over the group's first row); 4-byte lanes
 * find their group in a map over the lanes.  NULL for no rows. */
ray_t*  ray_packed_group(ray_t* v, bool enc);
/* (neg v) (`neg`) or (abs v) of an integer v as Packed (type kept), the
 * lanes rewritten from the new bounds; NULL when no lane width holds them. */
ray_t*  ray_packed_negabs(ray_t* v, bool neg);
/* (deltas v) as Packed when the differences fit a lane; NULL otherwise. */
ray_t*  ray_packed_deltas(ray_t* v, int8_t out_type);
/* Rows lo <= x <= hi as Bits (integer atoms, never null); NULL when the
 * bounds do not compare as integers. */
ray_t*  ray_packed_within(ray_t* v, ray_t* lo, ray_t* hi);
/* Rows equal to one of the atoms of `list` (a vector of an integer type, or
 * v's temporal type), as Bits; NULL when list does not compare in place. */
ray_t*  ray_packed_in(ray_t* v, ray_t* list);

/* A binary element-wise op on a Packed operand and an atom:
 *   comparisons (OP_EQ .. OP_GE) as a lane-range test, Bits out (a null row
 *   is below every value and equal to a null atom, as the plain kernels);
 *   + / - by an integer constant: the base moves, Packed out;
 *   div / mod / xbar by a positive integer constant: Packed out when the
 *   answers fit a lane.
 * `kind` names the op (RAY_PACKED_OP_*); `apply` runs the element-wise op on
 * a plain sample (the result type and the values the encoding must give).
 * NULL when nothing applies. */
enum { RAY_PACKED_OP_NONE = 0, RAY_PACKED_OP_DIV, RAY_PACKED_OP_MOD, RAY_PACKED_OP_XBAR };
typedef ray_t* (*ray_packed_apply2_fn)(void* ctx, ray_t* left, ray_t* right);
ray_t*  ray_packed_binop(uint16_t opcode, int kind, ray_packed_apply2_fn apply, void* ctx,
                         ray_t* left, ray_t* right);

#endif /* RAY_PACKED_H */
