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

#ifndef RAY_VEC_H
#define RAY_VEC_H

/*
 * vec.h -- Vector operations.
 *
 * Vectors are ray_t blocks with positive type tags. Data follows the 32-byte
 * header. Supports append, get, set, slice (zero-copy), concat. Null state
 * is encoded in-band via type-correct NULL_* sentinels (see vec.c).
 */

#include <rayforce.h>
#include "mem/heap.h"

/* Conservative null-check gate, not an exact count of nulls. SYM/STR encode
 * null as id 0 / length 0 independently of metadata, including old persisted
 * columns and raw gathers. Other vectors retain their HAS_NULLS fast path.
 * Resolve slices here so callers never interpret their view attrs as proof
 * that the underlying payload is null-free. This is a row-kernel gate, not
 * a reason to reject a text optimization: equality can compare canonical
 * payloads directly; paths requiring null-free data use has_nulls below. */
static inline bool ray_vec_may_have_nulls(const ray_t* v) {
    if (!v) return false;
    if (v->type == RAY_SYM || v->type == RAY_STR) return true;
    while ((v->attrs & RAY_ATTR_SLICE) && v->slice_parent)
        v = v->slice_parent;
    return (v->attrs & RAY_ATTR_HAS_NULLS) != 0;
}

/* An empty untyped LIST where a builtin takes a typed vector (#1790): map
 * over an empty collection answers one.  A builtin calls these only where it
 * raises its vector-type error, so a typed input or a non-empty list never
 * reaches them.  ray_empty_list_as gives the empty vector of type t (a new
 * reference) for the builtin to answer as it answers for that vector, when
 * every type it takes gives the same answer; NULL for any other value.  A
 * builtin whose vector answer would depend on a type answers the empty list
 * itself (ray_is_empty_list). */
static inline bool ray_is_empty_list(const ray_t* x) {
    return x && x->type == RAY_LIST && x->len == 0;
}
static inline ray_t* ray_empty_list_as(const ray_t* x, int8_t t) {
    return ray_is_empty_list(x) ? ray_vec_new(t, 0) : NULL;
}

/* Exact admission check for optimizations which require null-free input.
 * Text columns cannot prove that from attrs; inspect their payload instead.
 * Keep this out of per-row loops (use may_have_nulls + is_null there). */
bool ray_vec_text_has_nulls(const ray_t* v);
static inline bool ray_vec_has_nulls(const ray_t* v) {
    if (!ray_vec_may_have_nulls(v)) return false;
    if (v->type == RAY_SYM || v->type == RAY_STR)
        return ray_vec_text_has_nulls(v);
    for (int64_t i = 0; i < v->len; i++)
        if (ray_vec_is_null((ray_t*)v, i)) return true;
    return false;
}

/* Sentinel null test on a raw generation-0 element array (range views,
 * scan pieces); SYM at the width class in `attrs`. */
bool ray_raw_is_null(int8_t type, uint8_t attrs, const void* base, int64_t idx);
/* ray_vec_append without raising HAS_NULLS for a written sentinel (#2520).
 * Internal only, never in the public header: it may skip the per-cell
 * check only for a caller that scans its finished vector and raises the
 * flag itself before anyone reads it, as the JSON parser does when an
 * array ends.  A vector built with it and left unscanned reads a sentinel
 * as a value, the bug the check fixes. */
ray_t* ray_vec_append_unmarked(ray_t* vec, const void* elem);

/* As ray_vec_append_raw without its sentinel scan (#2594).  Internal only,
 * never in the public header: for a caller whose cells cannot hold a null
 * the flag does not already cover, such as one that raises the flag from
 * its source itself or appends row ids and records that hold no sentinel.
 * Any other caller uses ray_vec_append_raw, which raises the flag. */
ray_t* ray_vec_append_raw_unmarked(ray_t* vec, const void* src, int64_t count);
/* The consuming form, as ray_vec_append_raw_take. */
static inline ray_t* ray_vec_append_raw_unmarked_take(ray_t* v, const void* src, int64_t n) {
    ray_t* r = ray_vec_append_raw_unmarked(v, src, n);
    if (RAY_TAKE_FAILED_(v, r)) ray_release(v);
    return r ? r : ray_error("oom", NULL);
}

/* Room for len more bytes in the STR pool *pool, created on first use and
 * grown as ray_str_vec_append grows it: RAY_OK with the bytes' offset in
 * *off (the caller copies them and advances (*pool)->len), RAY_ERR_RANGE
 * when the end would pass UINT32_MAX, RAY_ERR_OOM (*pool unchanged). */
ray_err_t ray_str_pool_reserve(ray_t** pool, size_t len, int64_t* off);

/* Room for len more pool bytes in the STR vector vec, its pool its own:
 * ray_str_vec_set of strings totalling len bytes then allocates nothing.
 * A growing write (#1942): takes vec and answers it or its copy; on an oom
 * or range error (the range checked first, with ray_str_vec_set's message)
 * the caller keeps vec as it was. */
ray_t* ray_str_vec_reserve(ray_t* vec, size_t len);

/* v[0] ++ ... ++ v[n-1] (n >= 2) in one pass: the result of folding
 * ray_vec_concat over them left to right, each vector copied once.  Borrows
 * the vectors; an owned new vector or an error. */
ray_t* ray_vec_concat_n(ray_t* const* v, int64_t n);

/* Copy null bits from src to dst (sentinel-based). dst and src must have
 * the same length. Internal helper. */
ray_err_t ray_vec_copy_nulls(ray_t* dst, const ray_t* src);

/* A raw infinity in cells [off, off+n) of an F64 or F32 vector becomes the
 * type's null, as the engine has no infinity value (#1769); HAS_NULLS is set
 * when one did.  Called where float data enters: the deserializer (de, IPC,
 * the journal, object files) and the Parquet reader.  Every other cell keeps
 * its bits.  Returns whether one was found.  Other types: no-op. */
bool ray_vec_float_noinf(ray_t* v, int64_t off, int64_t n);

#endif /* RAY_VEC_H */
