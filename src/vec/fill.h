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
 * Readers of the encodings whose rows are generated for the reader
 * (RAY_VENC_FILL: Range, Const, Packed, Dict, Gather, Delta, Dict sub-byte, Runs): one call per operation, whichever
 * of them the vector is.  A reader that only needs rows (a morsel, a scan's
 * range, one element, a gather, a serialized payload) uses these instead of
 * ray_data, which would decode the whole vector and pin it.
 */

#ifndef RAY_FILL_H
#define RAY_FILL_H

#include "vec/gen.h"
#include "vec/packed.h"
#include "vec/vdict.h"
#include "vec/gather.h"
#include "vec/delta.h"
#include "vec/runs.h"

/* Rows [start, start + n) of v (in range) as element bytes into out. */
static inline void ray_fill_rows(ray_t* v, int64_t start, int64_t n, void* out) {
    if (ray_is_packed(v)) ray_packed_fill(v, start, n, out);
    else if (ray_is_dict_any(v)) ray_vdict_fill(v, start, n, out);
    else if (ray_is_gather(v)) ray_gather_fill(v, start, n, out);
    else if (ray_is_delta(v)) ray_delta_fill(v, start, n, out);
    else if (ray_is_runs(v)) ray_runs_fill(v, start, n, out);
    else ray_gen_fill(v, start, n, out);
}
/* Row i (in range) as an atom (a typed null for a null row). */
static inline ray_t* ray_fill_atom(ray_t* v, int64_t i) {
    return ray_is_packed(v) ? ray_packed_atom(v, i) : ray_is_dict_any(v) ? ray_vdict_atom(v, i) :
           ray_is_gather(v) ? ray_gather_atom(v, i) : ray_is_delta(v) ? ray_delta_atom(v, i) :
           ray_is_runs(v) ? ray_runs_atom(v, i) : ray_gen_atom(v, i);
}
/* Whether row i (in range) is null. */
static inline bool ray_fill_is_null(ray_t* v, int64_t i) {
    return ray_is_lanes(v) ? ray_packed_is_null(v, i) :   /* a Dict's null code is all-ones too */
           ray_is_gather(v) ? ray_gather_is_null(v, i) : ray_is_delta(v) ? ray_delta_is_null(v, i) :
           ray_is_vdictb(v) ? ray_vdictb_code(v, i) >= (uint32_t)ray_vdict_n(v) :
           ray_is_runs(v) ? ray_runs_is_null(v, i) : ray_gen_is_null(v, i);
}
/* A fresh plain vector with v's rows (not pinned, not counted). */
static inline ray_t* ray_fill_decode(ray_t* v) {
    return ray_is_packed(v) ? ray_packed_decode(v) : ray_is_dict_any(v) ? ray_vdict_decode(v) :
           ray_is_gather(v) ? ray_gather_decode(v) : ray_is_delta(v) ? ray_delta_decode(v) :
           ray_is_runs(v) ? ray_runs_decode(v) : ray_gen_decode(v);
}
/* The same, generated across the pool for a long v (a transient copy for
 * one operation: never pinned, not counted); a SYM Dict's or file-domain
 * Runs' cells at the width its domain needs, as a plain loaded column holds
 * them. */
ray_t* ray_fill_decode_par(ray_t* v);
/* Rows idx[0..n) of v (each in range): Packed, Dict of either code kind
 * (its dictionary shared) and Const keep their encoding, a Range's or
 * Delta's rows are computed, Runs gives the rows plain or as Runs, a Gather
 * composes its positions (or compacts: ray_gather_gather). */
static inline ray_t* ray_fill_gather(ray_t* v, const int64_t* idx, int64_t n) {
    return ray_is_lanes(v) ? ray_packed_gather(v, idx, n, false) :
           ray_is_gather(v) ? ray_gather_gather(v, idx, n) :
           ray_is_delta(v) ? ray_delta_gather(v, idx, n) : ray_is_vdictb(v) ? ray_vdictb_gather(v, idx, n) :
           ray_is_runs(v) ? ray_runs_gather(v, idx, n) : ray_gen_gather(v, idx, n);
}
/* Rows [off, off + len) (range checked by the caller), in v's encoding. */
static inline ray_t* ray_fill_slice(ray_t* v, int64_t off, int64_t len) {
    return ray_is_lanes(v) ? ray_packed_slice(v, off, len) :
           ray_is_gather(v) ? ray_gather_slice(v, off, len) :
           ray_is_delta(v) ? ray_delta_slice(v, off, len) : ray_is_vdictb(v) ? ray_vdictb_slice(v, off, len) :
           ray_is_runs(v) ? ray_runs_slice(v, off, len) : ray_gen_slice(v, off, len);
}

#endif /* RAY_FILL_H */
