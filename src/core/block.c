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

#include "block.h"
#include "core/platform.h"
#include "../mem/heap.h"
#include "../ops/ops.h"
#include "../table/sym.h"
#include "../vec/bits.h"
#include "../vec/packed.h"
#include "../vec/delta.h"
#include "../vec/vdict.h"
#include "../vec/runs.h"

/* ray_alloc weak fallback lives in block_alloc_stub.c so this file can
 * be cleanly measured for coverage — the stub is dead-by-link in any
 * build that includes the buddy allocator (the normal case). */

size_t ray_block_size(ray_t* v) {
    if (ray_is_atom(v)) return RAY_HDR_SIZE;
    /* LIST (type=0) stores child pointers */
    if (v->type == RAY_LIST) return RAY_HDR_SIZE + (size_t)ray_len(v) * sizeof(ray_t*);
    /* TABLE / DICT: 2-pointer block [keys, vals] */
    if (v->type == RAY_TABLE || v->type == RAY_DICT) return RAY_HDR_SIZE + 2 * sizeof(ray_t*);
    /* RAY_SEL: variable layout — meta + seg_flags + seg_popcnt + bits */
    if (v->type == RAY_SEL) {
        int64_t nrows = ray_len(v);
        if (nrows < 0) return RAY_HDR_SIZE;
        uint32_t n_segs = (uint32_t)((nrows + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS);
        uint32_t n_words = (uint32_t)((nrows + 63) / 64);
        size_t dsz = sizeof(ray_sel_meta_t);
        dsz += (n_segs + 7u) & ~(size_t)7;           /* seg_flags, 8-aligned */
        dsz += ((size_t)n_segs * 2 + 7u) & ~(size_t)7; /* seg_popcnt, 8-aligned */
        dsz += (size_t)n_words * 8;                   /* bits */
        return RAY_HDR_SIZE + dsz;
    }
    /* Bits: the header and its bit payload, not len bytes. */
    if (RAY_UNLIKELY(ray_is_bits(v))) return RAY_HDR_SIZE + ray_bits_payload_bytes(v->len);
    /* Range / Const: the header is the whole vector */
    if (RAY_UNLIKELY(ray_is_gen(v) || ray_is_gather(v))) return RAY_HDR_SIZE;   /* a Gather references its rows */
    if (RAY_UNLIKELY(ray_is_lanes(v))) return RAY_HDR_SIZE + (size_t)v->len * ray_packed_lw(v);   /* Packed lanes, Dict codes */
    if (RAY_UNLIKELY(ray_is_delta(v))) return RAY_HDR_SIZE + ray_delta_size(v);
    if (RAY_UNLIKELY(ray_is_vdictb(v))) return RAY_HDR_SIZE + ray_vdictb_bytes(v->len, ray_vdictb_bits(v));
    if (RAY_UNLIKELY(ray_is_runs(v))) return RAY_HDR_SIZE + ray_runs_bytes(v->type, ray_runs_n(v));
    /* Vectors: header (RAY_HDR_SIZE bytes) + len * elem_size.
     * Use ray_sym_elem_size for SYM columns to respect narrow widths. */
    int8_t t = ray_type(v);
    if (t <= 0 || t >= RAY_TYPE_COUNT) return RAY_HDR_SIZE;
    return RAY_HDR_SIZE + (size_t)ray_len(v) * ray_sym_elem_size(t, ray_sym_w(v));
}

ray_t* ray_block_copy(ray_t* src) {
    size_t sz = ray_block_size(src);
    ray_t* dst = ray_alloc(sz);
    if (!dst) return ray_error("oom", NULL);
    /* Save allocator metadata before memcpy overwrites the header */
    uint8_t new_mmod = dst->mmod;
    uint8_t new_order = dst->order;
    memcpy(dst, src, sz);
    dst->mmod = new_mmod;
    dst->order = new_order;
    ray_atomic_store(&dst->rc, 1);
    if (!ray_retain_owned_refs(dst)) {
        ray_free(dst);
        return ray_error("oom", NULL);
    }
    return dst;
}
