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

#include "cow.h"
#include "heap.h"
#include "vec/bits.h"
#include "vec/packed.h"
#include "vec/vdict.h"
#include "vec/gather.h"
#include "vec/delta.h"
#include "vec/runs.h"
#include "vec/gen.h"

/* Thread-local flag: when false (default), refcount uses plain inc/dec.
 * The thread pool sets this to true before dispatching parallel work.
 * Mirrors rayforce 1's VM->rc_sync fast path. */
RAY_TLS bool ray_rc_sync = false;

/* --------------------------------------------------------------------------
 * ray_retain
 * -------------------------------------------------------------------------- */

void ray_retain(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return;
    if (v->attrs & RAY_ATTR_ARENA) return;
#ifdef DEBUG
    ray_dfd_check_live(v, "ray_retain (stale retain of freed block)");
#endif
    if (RAY_LIKELY(!ray_rc_sync))
        v->rc++;
    else
        ray_atomic_inc(&v->rc);
}

/* --------------------------------------------------------------------------
 * ray_release
 * -------------------------------------------------------------------------- */

void ray_release(ray_t* v) {
    if (ray_release_last(v)) ray_free_last_ref(v);
}

/* --------------------------------------------------------------------------
 * ray_cow
 * -------------------------------------------------------------------------- */

ray_t* ray_cow(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return v;
    if (RAY_UNLIKELY(RAY_VENC_DECODES(v->enc)))                       /* a plain copy */
        return ray_is_bits(v) ? ray_bits_cow(v) : ray_is_gen(v) ? ray_gen_cow(v) :
               ray_is_packed(v) ? ray_packed_cow(v) : ray_is_vdict(v) ? ray_vdict_cow(v) :
               ray_is_gather(v) ? ray_gather_cow(v) : ray_is_delta(v) ? ray_delta_cow(v) :
               ray_is_vdictb(v) ? ray_vdict_cow(v) : ray_is_runs(v) ? ray_runs_cow(v) : ray_stored_cow(v);
    if (ray_cow_can_reuse_header(v)) return v;
    ray_t* copy = ray_alloc_copy(v);
    if (!copy || RAY_IS_ERR(copy)) return copy;
    /* L3: ray_alloc_copy() already sets copy->rc = 1, so no redundant store needed. */
    ray_release(v);
    return copy;
}
