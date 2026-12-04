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
 * Range and Const — vectors whose rows are computed from the header
 * (RAY_VENC_RANGE, RAY_VENC_CONST; together RAY_VENC_GEN).  No payload.
 *
 * Range: row i = start + i * step (enc_a = start, enc_b = step, step != 0),
 * for U8 / I16 / I32 / I64 and DATE / TIME / TIMESTAMP.  Every row fits the
 * type and none is the type's null sentinel: a Range has no nulls.  stat_lo /
 * stat_hi are min / max; the step's sign is the order (RAY_ATTR_SORTED, the
 * verified marker of `.attr.set`, is not set: writers and planners key
 * storage choices on it).
 *
 * Const: len copies of one value, whose element bytes sit at enc_a (a GUID
 * spills into enc_b), for every fixed-width type except BOOL (a constant
 * BOOL is Bits) — SYM at 8 bytes, a cell of its domain (ctx): a runtime
 * symbol id for one made in memory, the symfile position for one loaded
 * from a splayed / parted column.  A null value makes a null vector: RAY_ATTR_HAS_NULLS is set
 * exactly then.  stat_lo / stat_hi are the value for the integer types.
 *
 * Both are immutable.  Code that knows them reads the header: closed forms
 * (sum, min, max, avg, first, last, distinct, find, sort, comparisons
 * against an atom as Bits, arithmetic with a constant as Range / Const) or
 * the rows a reader asks for (ray_gen_fill: a morsel, a scan's range, one
 * element).  Anything else calls ray_data and gets a plain decode made once
 * and pinned in the sidecar for the vector's lifetime (ray_gen_data, the
 * shared ray_side_pin).  A write (ray_cow) yields a plain copy.  A slice is
 * a Range / Const of the window (ray_gen_slice), never a View.
 */

#ifndef RAY_GEN_H
#define RAY_GEN_H

#include <rayforce.h>
#include "mem/heap.h"   /* RAY_ATTR_HAS_NULLS */
#include <stdbool.h>
#include <stdint.h>

/* Range start / step, Const element bytes. */
static inline int64_t ray_range_start(const ray_t* v) { return v->enc_a; }
static inline int64_t ray_range_step(const ray_t* v)  { return v->enc_b; }
static inline const void* ray_const_elem(const ray_t* v) { return (const void*)&v->enc_a; }

/* Row i of a Range (in range) as int64. */
static inline int64_t ray_range_at(const ray_t* v, int64_t i) {
    return (int64_t)((uint64_t)v->enc_a + (uint64_t)i * (uint64_t)v->enc_b);
}

/* Types a Range can hold / a Const can hold. */
bool ray_range_type_ok(int8_t type);
bool ray_const_type_ok(int8_t type);

/* An n-row Range of `type` from start by step, the narrowest encoding the
 * sequence admits: a Const when step is 0 (or n is 1), a Range otherwise.
 * NULL (no error) when a row falls outside the type or on its null
 * sentinel, or the type holds no Range: the caller makes a plain vector.
 * An owned error on oom. */
ray_t* ray_range_try(int8_t type, int64_t start, int64_t step, int64_t n);

/* An n-row Const of `type` holding the element bytes at `elem` (a SYM
 * element is a runtime symbol id).  BOOL gives a Bits constant.  NULL when
 * the type holds no Const; an owned error on oom. */
ray_t* ray_const_new(int8_t type, const void* elem, int64_t n);
/* An n-row Const of an atom's value (its vector type), as ray_const_new. */
ray_t* ray_const_of_atom(ray_t* atom, int64_t n);
/* x (a vector of any encoding) as a Range (range) or a Const, any length,
 * the zero-length one included (.sys.encode); NULL when x's rows are not
 * one sequence / one value or its type holds neither. */
ray_t* ray_gen_encode(ray_t* x, bool range);
/* The element bytes of an atom of vector type `type` into out (8 or 16
 * bytes); false when the atom's type is not -type. */
bool   ray_atom_elem(ray_t* atom, int8_t type, void* out);

/* Rows [start, start + n) of v (in range) as element bytes into out. */
void   ray_gen_fill(ray_t* v, int64_t start, int64_t n, void* out);
/* Row i of v (in range) as an atom (a typed null for a null Const). */
ray_t* ray_gen_atom(ray_t* v, int64_t i);
/* Whether row i is null: a null Const's rows; never a Range's. */
static inline bool ray_gen_is_null(const ray_t* v, int64_t i) {
    (void)i;
    return (v->attrs & RAY_ATTR_HAS_NULLS) != 0;
}
/* A fresh plain vector with v's rows (not pinned, not counted). */
ray_t* ray_gen_decode(ray_t* v);

/* ray_data's arm: the pinned plain decode's payload (decoded and pinned on
 * first use, counted in ray_enc_decodes); NULL when that decode fails, the
 * message left in ray_error_msg.  ray_gen_pin: the pinned decode itself,
 * borrowed, or an owned error.  ray_gen_cow: ray_cow's arm: consumes v,
 * returns a fresh plain copy (or an owned error, v kept). */
void*  ray_gen_data(ray_t* v);
ray_t* ray_gen_pin(ray_t* v);
ray_t* ray_gen_cow(ray_t* v);

/* Debug builds: abort when v's pinned decode no longer holds v's rows — a
 * writer wrote through ray_data into the decode instead of making a plain
 * copy (ray_cow); checked when v is freed. */
void   ray_gen_check_pin(ray_t* v);

/* ---- Shape ops (Range / Const out) ---- */
/* Rows [off, off + len) (range checked by the caller). */
ray_t* ray_gen_slice(ray_t* v, int64_t off, int64_t len);
/* Rows last to first. */
ray_t* ray_gen_reverse(ray_t* v);
/* (take n v): |n| rows from the front (n >= 0) or the back, cycling past
 * len; a Range / Const while no row repeats or the vector is a Const, else
 * plain rows generated in place. */
ray_t* ray_gen_take(ray_t* v, int64_t n);
/* Rows idx[0..n) of v (each in range): a Const stays Const, a Range's rows
 * are computed (plain out). */
ray_t* ray_gen_gather(ray_t* v, const int64_t* idx, int64_t n);
/* v ascending (desc: descending), and its stable sort permutation. */
ray_t* ray_gen_sort(ray_t* v, bool desc);
ray_t* ray_gen_sort_idx(ray_t* v, bool desc);
/* The distinct rows in first-occurrence order. */
ray_t* ray_gen_distinct(ray_t* v);
/* v and b (b of v's type, any encoding) end to end as a Range / Const when
 * the rows continue one sequence; NULL otherwise. */
ray_t* ray_gen_concat(ray_t* a, ray_t* b);
/* v's rows as `type` when every row converts exactly (integer widths and
 * the integer temporals of the same width class; any Const whose value
 * converts through `conv`); NULL otherwise. */
ray_t* ray_gen_cast(ray_t* v, int8_t type);

/* ---- Closed forms ---- */
/* sum / min / max / avg / first / last (OP_SUM, OP_MIN, OP_MAX, OP_AVG,
 * OP_FIRST, OP_LAST) of v as the plain reduction answers them; NULL when
 * the closed form does not apply (the caller reduces as usual). */
ray_t* ray_gen_reduce(uint16_t op, ray_t* v);
/* Rows [s, e) of an integer Range / non-null Const: min, max and the exact
 * 128-bit sum (hi, lo); false for any other vector. */
bool ray_gen_window_i64(ray_t* v, int64_t s, int64_t e, int64_t* mn, int64_t* mx,
                        int64_t* sum_hi, uint64_t* sum_lo);
/* The first row equal to the atom x, as an I64 atom (a null when absent);
 * NULL when x is not comparable in place. */
ray_t* ray_gen_find(ray_t* v, ray_t* x);

/* A binary element-wise op (opcode: OP_ADD .. OP_GE, or 0 for one no DAG
 * kernel takes) on a Range / Const operand and an atom or another Range /
 * Const vector of the same length.  `apply` runs the element-wise op itself
 * on plain samples (the first and last rows): its answer fixes the result
 * type and the values the closed form must reproduce.  Comparisons of a
 * Range with an atom give Bits (one run of rows), + - * of Ranges, integer
 * Consts and integer atoms a Range, anything on Consts and atoms a Const of
 * the one answer.  NULL when no closed form applies. */
typedef ray_t* (*ray_gen_apply2_fn)(void* ctx, ray_t* left, ray_t* right);
ray_t* ray_gen_binop(uint16_t opcode, ray_gen_apply2_fn apply, void* ctx, ray_t* left, ray_t* right);
/* A unary element-wise op on a Range / Const (apply runs it on plain
 * samples): any op on a Const is a Const of its one answer, neg of a Range
 * a Range.  NULL when none applies. */
typedef ray_t* (*ray_gen_apply1_fn)(void* ctx, ray_t* x);
ray_t* ray_gen_unop(ray_gen_apply1_fn apply, void* ctx, bool is_neg, ray_t* x);

#endif /* RAY_GEN_H */
