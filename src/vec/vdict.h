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
 * Dict — a low-cardinality vector as codes into a dictionary
 * (RAY_VENC_DICT8 / 16 / 32: enc low 2 bits = 0 / 1 / 2 for 1 / 2 / 4-byte
 * codes).
 *
 * Header: the logical type (F32, F64, I16, I32, I64, DATE, TIME, TIMESTAMP,
 * SYM, STR) with codes narrower than its elements; enc_dict (opA) = the
 * dictionary, a plain resident vector of the type (SYM: 8-byte cells of its
 * domain, a loaded column's symfile or the runtime table, which the vector
 * shares in ctx; STR: a plain STR vector of its own pool, which the vector
 * shares in ctx, so its rows are the dictionary's descriptors over the
 * vector's pool) holding the distinct non-null values strictly ascending
 * (SYM and STR: by string bytes, the order `<` and `asc` give them), one
 * reference held; opB unused.  A STR's null is the empty string: its rows
 * hold the null code and its dictionary has no "" (a fill writes an empty
 * descriptor).  stat_lo / stat_hi (integers) or stat_flo / stat_fhi (floats) are
 * the dictionary's first and last values: bounds of the non-null rows,
 * possibly conservative.  RAY_ATTR_HAS_NULLS is the usual hint.
 *
 * Payload (owned): len codes of 1, 2 or 4 bytes; row i = dict[code[i]], the
 * all-ones code is null (a dictionary holds at most that many - 1 values).
 * Code order is value order and code equality is value equality: a float
 * dictionary never holds both zeros, nor a NaN (a null row is the null
 * code, written back as the type's null).
 *
 * The codes are lanes as Packed's are (vec/packed.h): the lane kernels
 * there (slice, reverse, take, gather, sort, distinct, group) take a Dict
 * and give one back over the same dictionary, shared by reference — a
 * gather or sort never decodes.  Comparisons, within and in answer once
 * per dictionary entry (the plain kernel over the dictionary) and look the
 * rows up by code; min / max from the codes used; integer sums from code
 * counts.  Readers generate the rows they read (ray_vdict_fill); anything
 * else calls ray_data and gets a plain decode pinned in the sidecar (the
 * shared ray_side_pin; a SYM's at 8 bytes).  A write (ray_cow) yields a
 * plain copy (a SYM's at the width its domain's cells need, as a plain
 * loaded column).
 */

#ifndef RAY_VDICT_H
#define RAY_VDICT_H

#include <rayforce.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Code bytes (1, 2 or 4), the dictionary and its size, the null code. */
static inline uint8_t ray_vdict_cw(const ray_t* v)    { return (uint8_t)(1u << (v->enc & 3u)); }
static inline ray_t*  ray_vdict_dict(const ray_t* v)  { return v->enc_dict; }
static inline int64_t ray_vdict_n(const ray_t* v)     { return v->enc_dict->len; }
static inline uint32_t ray_vdict_null_code(uint8_t cw) {
    return (uint32_t)((1ull << (8u * cw)) - 1u);
}
/* Code i (in range). */
static inline uint32_t ray_vdict_code(const ray_t* v, int64_t i) {
    switch (v->enc & 3u) {
    case 0:  return ((const uint8_t*)(const void*)v->data)[i];
    case 1:  return ((const uint16_t*)(const void*)v->data)[i];
    default: return ((const uint32_t*)(const void*)v->data)[i];
    }
}
static inline bool ray_vdict_is_null(const ray_t* v, int64_t i) {
    return ray_vdict_code(v, i) == ray_vdict_null_code(ray_vdict_cw(v));
}

/* ---- Sub-byte codes (RAY_VENC_DICTB1 / 2 / 4) ----
 * A Dict whose codes are 1, 2 or 4 bits, packed little-endian in 64-bit
 * words (a code never straddles a word); the payload is whole words.  The
 * null is the code equal to the dictionary's size (so 2 / 4 / 16 values
 * without a null, 1 / 3 / 15 with one), the dictionary as for any Dict.
 * The column writer picks it for a column of at most 16 values; readers
 * generate rows (ray_vdict_fill and the fill.h dispatch take it), the
 * per-code answers (ray_vdict_map_bool), gathers, slices and the fused
 * register loads read the codes in place; the remaining Dict kernels run
 * on ray_vdictb_widen's transient byte codes (a byte per row, never the
 * rows). */
static inline uint8_t ray_vdictb_bits(const ray_t* v) { return (uint8_t)(1u << (v->enc & 3u)); }
static inline size_t  ray_vdictb_bytes(int64_t n, uint8_t bits) {
    return (size_t)(((uint64_t)n * bits + 63u) >> 6) * 8u;
}
static inline uint32_t ray_vdictb_code(const ray_t* v, int64_t i) {
    uint8_t b = ray_vdictb_bits(v);
    uint64_t bit = (uint64_t)i * b;
    return (uint32_t)((((const uint64_t*)(const void*)v->data)[bit >> 6] >> (bit & 63u)) & ((1u << b) - 1u));
}
/* Code of row i of a Dict of either code kind; a null row's code is >=
 * the dictionary's size (the all-ones byte code, the sub-byte null). */
static inline uint32_t ray_dict_code_any(const ray_t* v, int64_t i) {
    return RAY_VENC_KIND(v->enc) == RAY_VENC_DICTB ? ray_vdictb_code(v, i) : ray_vdict_code(v, i);
}
/* The narrowest sub-byte width (1, 2, 4) for `ndict` values (and a null
 * code when `nulls`); 0 when none. */
uint8_t ray_vdictb_width(int64_t ndict, bool nulls);
/* An n-row sub-byte Dict over `dict` (retained), codes zero. */
ray_t*  ray_vdictb_new(int8_t type, uint8_t bits, ray_t* dict, int64_t n);
/* A byte-code Dict v as sub-byte codes over its dictionary when they fit
 * (a null code reserved when v may hold one); NULL otherwise. */
ray_t*  ray_vdictb_narrow(ray_t* v);
/* A sub-byte Dict as one-byte codes over the same dictionary (a
 * transient for the byte-code kernels; the null code all-ones). */
ray_t*  ray_vdictb_widen(ray_t* v);
/* Rows idx[0..n) / [off, off + len) of a sub-byte Dict, sub-byte out. */
ray_t*  ray_vdictb_gather(ray_t* v, const int64_t* idx, int64_t n);
ray_t*  ray_vdictb_slice(ray_t* v, int64_t off, int64_t len);
/* Rows at positions pos (an I64 vector of any encoding, none null). */
ray_t*  ray_vdictb_gather_pos(ray_t* v, ray_t* pos);
/* A SYM sub-byte Dict's row as a cell of its domain. */
int64_t ray_vdictb_sym_cell(ray_t* v, int64_t i);

/* Types a Dict can hold. */
bool    ray_vdict_type_ok(int8_t type);
/* The narrowest code width (1, 2, 4) for a dictionary of `ndict` values of
 * `type` (narrower than its elements); 0 when none. */
uint8_t ray_vdict_width(int8_t type, int64_t ndict);

/* An n-row Dict of `type` over `dict` (retained; plain, strictly ascending,
 * no null), code width cw: codes not written, stats from the dictionary, no
 * null hint.  An owned error on oom. */
ray_t*  ray_vdict_new(int8_t type, uint8_t cw, ray_t* dict, int64_t n);
/* A Dict like v (type, width, dictionary, stats, null hint) of n rows,
 * codes not written. */
ray_t*  ray_vdict_like(ray_t* v, int64_t n);

/* n rows of `type` at `rows` (element bytes; a SYM row an 8-byte runtime
 * id) as a Dict when they hold at most `max_dict` distinct non-null values
 * and a code width fits: the dictionary sorted, the codes written.  NULL
 * when it does not apply (too many values, a float holding both zeros or a
 * NaN that is not the null); an owned error on oom. */
ray_t*  ray_vdict_build(int8_t type, const void* rows, int64_t n, int64_t max_dict);
/* x (a vector of any encoding) as a Dict at the narrowest width
 * (.sys.encode); NULL when its type or values hold none. */
ray_t*  ray_vdict_encode(ray_t* x);
/* A STR vector (any encoding) as a Dict over its distinct strings sorted by
 * their bytes (the dictionary a STR vector of its own pool, shared with
 * the result in ctx), when there are at most max_dict of them; NULL
 * otherwise. */
ray_t*  ray_vdict_build_str(ray_t* x, int64_t max_dict);

/* Rows [start, start + n) of v (in range) as element bytes into out (a null
 * row as the type's null).  Takes either code kind, as do atom, decode,
 * data, pin, cow, check_pin and reduce below. */
void    ray_vdict_fill(ray_t* v, int64_t start, int64_t n, void* out);
/* Row i of v (in range) as an atom (a typed null for a null row). */
ray_t*  ray_vdict_atom(ray_t* v, int64_t i);
/* A fresh plain vector with v's rows (not pinned, not counted). */
ray_t*  ray_vdict_decode(ray_t* v);

/* ray_data's arm (decoded and pinned on first use, counted), the pinned
 * decode itself, ray_cow's arm and the debug check, as for Packed. */
void*   ray_vdict_data(ray_t* v);
ray_t*  ray_vdict_pin(ray_t* v);
ray_t*  ray_vdict_cow(ray_t* v);
void    ray_vdict_check_pin(ray_t* v);

/* a then b, both Dict over one dictionary, as a Dict; NULL otherwise. */
ray_t*  ray_vdict_concat(ray_t* a, ray_t* b);

/* ---- In place ---- */
/* sum / avg (integer types: code counts times values) and min / max (the
 * codes used) of v as the plain reductions answer them; NULL when it does
 * not apply (the caller reduces as usual: a float sum is decoded a morsel
 * at a time in row order, as the plain kernel adds). */
ray_t*  ray_vdict_reduce(uint16_t op, ray_t* v);
/* The rows of v answering a boolean element-wise op, as Bits (`bits`) or
 * a plain BOOL vector (an interior DAG node's bytes): `apply` evaluates the
 * op on a plain vector (the dictionary followed by one null row) and
 * returns a BOOL vector of its answers; each row takes its code's answer.
 * NULL when apply gives no BOOL vector of that length. */
typedef ray_t* (*ray_vdict_apply_fn)(void* ctx, ray_t* plain);
ray_t*  ray_vdict_map_bool(ray_t* v, ray_vdict_apply_fn apply, void* ctx, bool bits);
/* An element-wise op of v alone (or with an atom): `apply` evaluates it on
 * a plain vector (the dictionary followed by one null row) and returns the
 * answers; when their type holds a Dict and they fit one, the result is a
 * Dict over them, each row's code remapped in one pass (a SYM answer's
 * cells as runtime ids).  NULL when it does not apply. */
ray_t*  ray_vdict_map(ray_t* v, ray_vdict_apply_fn apply, void* ctx);
/* (if cond v atom) / (if cond atom v) for a Dict v and an atom of its type,
 * cond a byte mask of v's length: a Dict over v's dictionary with the atom
 * added (a SYM's as runtime ids), the rows' codes remapped in one pass;
 * NULL when it does not apply. */
ray_t*  ray_vdict_select_atom(const uint8_t* cond, ray_t* v, ray_t* atom, bool v_on_true);
/* The distinct rows as the plain kernel orders them: ascending (a null
 * first) for the numeric types, first occurrence for SYM; Dict out.  NULL
 * for a float vector holding a null (the plain kernel's order then depends
 * on its sort's ties). */
ray_t*  ray_vdict_distinct(ray_t* v);

#endif /* RAY_VDICT_H */
