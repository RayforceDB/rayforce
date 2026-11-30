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
 * Gather — the rows of a source vector at a vector of positions
 * (RAY_VENC_GATHER).  No payload.
 *
 * Header: the source's logical type (F32, F64, I16, I32, I64, DATE, TIME,
 * TIMESTAMP, SYM); enc_src (opA) = the source, enc_pos (opB) = the
 * positions, one reference held on each; len = the positions' length;
 * RAY_ATTR_HAS_NULLS is the source's hint; stats unused (zero).  A SYM's
 * rows are cells of the source's domain, which the Gather shares in ctx.
 *
 * The positions are an I64 vector in any encoding but Gather (plain,
 * Range, Packed: the narrowest the producer finds for free), each in
 * [0, source len).  One positions vector is shared by every column a
 * producer gathers with it (a filtered table, one side of a join).
 *
 * The source is any vector of those types: plain, a View, Codes, Range,
 * Const, Packed, Dict or Stored (read through its pinned decode), mapped or
 * not.  Never a Gather: a Gather of a Gather composes the positions at
 * construction.  Row i = source row pos[i]; reads go through the source's
 * encoding (a Dict source's rows come from its codes, a mapped column's
 * from its pages).
 *
 * Gather is immutable.  Readers generate the rows they read
 * (ray_gather_fill: a morsel, a scan's range, one element; vec/fill.h
 * dispatches it with Range, Const, Packed and Dict); anything else calls
 * ray_data and gets a plain decode made once and pinned in the sidecar (the
 * shared ray_side_pin; a SYM's at 8 bytes).  A write (ray_cow) yields a
 * plain copy.  A slice is a Gather over the sliced positions.
 *
 * Policy (ray_gather_want): a producer hands out a Gather only when it is
 * worth it; otherwise it materialises as before.  It is not worth it for a
 * short result (fewer than RAY_GATHER_MIN_ROWS rows), for a BOOL (Bits is
 * an eighth of a byte a row), a STR / GUID / LIST or a parted column, for
 * a source whose rows are one byte wide (1-byte lanes, codes or a Codes8
 * SYM copy cheaper than they read through positions), and when
 * the result keeps fewer than 1 / RAY_GATHER_KEEP_RATIO of the source's
 * rows: a Gather keeps its whole source alive (a ten-row answer would pin a
 * gigabyte column), so a small answer over a big source is compacted.
 * Positions that are one ascending run give a View of the source (a slice)
 * instead, a Const source a Const.
 */

#ifndef RAY_GATHER_H
#define RAY_GATHER_H

#include <rayforce.h>
#include <stdbool.h>
#include <stdint.h>
#include "vec/delta.h"

#define RAY_GATHER_MIN_ROWS   4096
#define RAY_GATHER_KEEP_RATIO 8

static inline ray_t* ray_gather_src(const ray_t* v) { return v->enc_src; }
static inline ray_t* ray_gather_pos(const ray_t* v) { return v->enc_pos; }

/* Types a Gather can hold. */
bool    ray_gather_type_ok(int8_t type);
/* Whether a producer emitting n rows of src should hand out a Gather (the
 * policy above); false sends it down its materialising path. */
bool    ray_gather_want(ray_t* src, int64_t n);

/* positions idx[0..n) into a src_len-row vector as the narrowest
 * positions vector: a Range for one evenly stepped run, Packed lanes over
 * their minimum, plain I64 when no lane fits.  An owned error on oom. */
ray_t*  ray_gather_positions(const int64_t* idx, int64_t n, int64_t src_len);
/* The rows of src at pos (an I64 positions vector, each in range; both
 * retained): a View / Range slice for one ascending run of positions, a
 * Const for a Const source, the composed positions for a Gather source, a
 * Gather otherwise.  No policy: the caller decided (ray_gather_want).  NULL
 * when src cannot be gathered (its type, a parted column); an owned error
 * on oom. */
ray_t*  ray_gather_new(ray_t* src, ray_t* pos);
/* The same for positions idx[0..n), built once (ray_gather_positions). */
ray_t*  ray_gather_idx(ray_t* src, const int64_t* idx, int64_t n);

/* Whether ray_gather_compact materialises src's rows itself (the
 * fixed-width types in any encoding but Stored, BOOL plain or Bits). */
bool    ray_gather_compact_ok(ray_t* src);
/* The rows of src at pos (an I64 positions vector of any encoding, each
 * in range) materialised in src's encoding where it keeps one: Bits out
 * of Bits, Packed / Dict lanes (the dictionary shared), a Const, a narrow
 * SYM at its width over its domain, plain rows otherwise; the null hint
 * is the source's.  Read across the pool for a long pos.  NULL when
 * ray_gather_compact_ok does not hold; an owned error on oom. */
ray_t*  ray_gather_compact(ray_t* src, ray_t* pos);

/* Position i of a positions vector (in range). */
int64_t ray_gather_pos_at(ray_t* pos, int64_t i);
/* Rows [start, start + n) of v (in range) as element bytes into out (a
 * null row as the type's null, a SYM row an 8-byte cell of v's domain). */
void    ray_gather_fill(ray_t* v, int64_t start, int64_t n, void* out);
/* Row i of v (in range) as an atom (a typed null for a null row). */
ray_t*  ray_gather_atom(ray_t* v, int64_t i);
/* Whether row i (in range) is null. */
bool    ray_gather_is_null(ray_t* v, int64_t i);
/* A SYM v's row i as a cell of its domain. */
int64_t ray_gather_sym_cell(ray_t* v, int64_t i);
/* A fresh plain vector with v's rows (not pinned, not counted). */
ray_t*  ray_gather_decode(ray_t* v);
/* Rows idx[0..n) of v (each in range): a Gather over the composed
 * positions when ray_gather_want holds for the source, the rows
 * materialised otherwise. */
ray_t*  ray_gather_gather(ray_t* v, const int64_t* idx, int64_t n);
/* The same rows materialised (never a Gather): the source's rows at the
 * composed positions, in its encoding where it keeps one.  A table sort
 * uses it: its columns are read again and again in their new order, which
 * a Gather would turn into scattered reads. */
ray_t*  ray_gather_rows(ray_t* v, const int64_t* idx, int64_t n);
/* Rows [off, off + len) (range checked by the caller): a Gather over the
 * window of the positions. */
ray_t*  ray_gather_slice(ray_t* v, int64_t off, int64_t len);

/* A whole-vector kernel that reads its argument's rows in one pass (a
 * sort, a hash, a scan) takes a Gather or Delta argument (vec/delta.h) as a
 * plain copy made for this call, never ray_data's pinned decode: the call
 * runs again on the copy (FN(..) with ARG replaced) and the copy is
 * released.  ARG must be a plain name; the enclosing function returns FN's
 * result. */
#define RAY_GATHER_CALL_PLAIN(ARG, CALL) do {                                  \
        if (RAY_UNLIKELY((ARG) && !RAY_IS_ERR(ARG) && ray_is_vec(ARG) &&      \
                         (ray_is_gather(ARG) || ray_is_delta(ARG)))) {         \
            ray_t* gp_orig_ = (ARG);                                           \
            ray_t* gp_copy_ = ray_is_gather(gp_orig_) ? ray_gather_decode(gp_orig_) \
                                                      : ray_delta_decode(gp_orig_); \
            if (!gp_copy_ || RAY_IS_ERR(gp_copy_)) return gp_copy_ ? gp_copy_ : ray_error("oom", NULL); \
            (ARG) = gp_copy_;                                                  \
            ray_t* gp_r_ = (CALL);                                             \
            (ARG) = gp_orig_;                                                  \
            ray_release(gp_copy_);                                             \
            return gp_r_;                                                      \
        }                                                                      \
    } while (0)

/* ray_data's arm (decoded and pinned on first use, counted), the pinned
 * decode itself, ray_cow's arm and the debug check, as for Packed. */
void*   ray_gather_data(ray_t* v);
ray_t*  ray_gather_pin(ray_t* v);
ray_t*  ray_gather_cow(ray_t* v);
void    ray_gather_check_pin(ray_t* v);

#endif /* RAY_GATHER_H */
