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
 * The exact sum stat of an encoded integer vector.
 *
 * A producer that writes every row of an integer Packed, Dict, Dict
 * sub-byte, Runs or Delta vector and keeps a running total for free (the
 * column writer's pass, a builder's code loop) records the sum of the
 * non-null rows when it fits an int64 without overflow; sum and avg then
 * answer from the header in O(1) (avg when the vector has no null hint:
 * the non-null count is its length).  The stat lives in a word the
 * encoding leaves free:
 *   Packed          enc_a (opA);                     0 = none recorded
 *   Dict / sub-byte opB (enc_dict_pad) in memory;    0 = none recorded
 *                   on disk opB keeps the dictionary's size and the sum
 *                   rides in ctx (bytes 32-39), moved back by the loader
 *   Runs            opB;                             0 = none recorded
 *   Delta           the 8-byte tail pad past the lanes, flagged by
 *                   RAY_DELTA_HSUM in enc_a (a window never has one)
 * A sum of exactly 0 is simply not recorded (the reduction computes it).
 * Encodings are immutable, so a recorded stat never goes stale: producers
 * that derive one encoded vector from another start from a fresh header
 * (no stat) unless they compute the new sum exactly.
 */

#ifndef RAY_ESUM_H
#define RAY_ESUM_H

#include <rayforce.h>
#include <stdbool.h>
#include <stdint.h>
#include "vec/delta.h"

static inline bool ray_esum_type_ok(int8_t t) {
    return t == RAY_I16 || t == RAY_I32 || t == RAY_I64 || t == RAY_DATE ||
           t == RAY_TIME || t == RAY_TIMESTAMP;
}

/* v's recorded sum of its non-null rows into *s; false when none. */
static inline bool ray_enc_sum(const ray_t* v, int64_t* s) {
    if (!ray_esum_type_ok(v->type)) return false;
    switch (RAY_VENC_KIND(v->enc)) {
    case RAY_VENC_PACKED: *s = v->enc_a; return *s != 0;
    case RAY_VENC_DICT: case RAY_VENC_DICTB: *s = v->enc_dict_pad; return *s != 0;
    case RAY_VENC_RUNS:   *s = (int64_t)v->op_b; return *s != 0;
    case RAY_VENC_DELTA:
        if (!(v->enc_a & RAY_DELTA_HSUM) || ray_delta_is_win(v)) return false;
        memcpy(s, ray_delta_lanes(v) + (size_t)v->enc_b, 8);
        return true;
    default: return false;
    }
}

/* Running total helper for producers: adds x to *s, clearing *ok on
 * overflow. */
static inline void ray_esum_add(int64_t* s, bool* ok, int64_t x) {
    *ok &= !__builtin_add_overflow(*s, x, s);
}

/* Record sum s on v (an integer Packed / Dict / sub-byte Dict / Runs; for
 * Delta use ray_delta_set_sum) when ok. */
static inline void ray_enc_sum_set(ray_t* v, int64_t s, bool ok) {
    if (!ok || !ray_esum_type_ok(v->type)) return;
    switch (RAY_VENC_KIND(v->enc)) {
    case RAY_VENC_PACKED: v->enc_a = s; break;
    case RAY_VENC_DICT: case RAY_VENC_DICTB: v->enc_dict_pad = s; break;
    case RAY_VENC_RUNS:   v->op_b = (uint64_t)s; break;
    default: break;
    }
}

/* sum / avg (OP_SUM / OP_AVG) of v answered from its recorded sum s as the
 * plain reductions type them; NULL when it does not apply (sum of a DATE /
 * TIMESTAMP: the caller's type error; avg with a null hint). */
ray_t* ray_enc_sum_reduce(uint16_t op, ray_t* v, int64_t s);

#endif /* RAY_ESUM_H */
