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

#ifndef RAY_COW_H
#define RAY_COW_H

/*
 * cow.h -- COW (Copy-on-Write) ref counting.
 *
 * ray_retain: increment reference count
 * ray_release: decrement reference count, free when it reaches zero
 * ray_cow: copy-on-write — return same pointer if sole owner, else copy
 */

#include <rayforce.h>
#include "core/platform.h"
#include "heap.h"

/* Thread-local flag: plain (false) vs atomic (true) refcount ops.
 * Default is false (fast single-threaded path).
 * The thread pool sets true before parallel dispatch. */
extern RAY_TLS bool ray_rc_sync;

/* Whether ray_cow may reuse a valid, non-NULL, non-error HEADER. Arena
 * headers follow their existing non-refcounted policy. A unique slice header
 * does NOT establish writable backing data; mutators must detach views first. */
RAY_INLINE bool ray_cow_can_reuse_header(ray_t* v) {
    if (v->attrs & RAY_ATTR_ARENA) return true;
    uint32_t rc = RAY_LIKELY(!ray_rc_sync) ? v->rc : ray_atomic_load(&v->rc);
    return rc == 1;
}

/* A write that copied `original` (ray_cow, which releases one reference of
 * the original when it copies) and then failed: the copy goes, and the
 * reference ray_cow released is taken back, so the caller's `original` is as
 * it was and still the caller's (#1857).  ray_cow copies only a shared block,
 * so the original is alive.  No-op when no copy was made. */
static inline void ray_cow_abandon(ray_t* copy, ray_t* original) {
    if (copy == original) return;
    ray_retain(original);
    ray_release(copy);
}

#ifdef DEBUG
/* Debug stale-pointer detector — see src/mem/heap.c (issue #240). */
void ray_dfd_check_live(const void* p, const char* who);
#endif

/* Drop one reference to v.  True when that was the last one: the caller
 * now owns the block and must free it.  ray_release is this plus
 * ray_free_last_ref; the free walk in heap.c drops a dying container's
 * children through it directly, so it frees them without nesting a
 * ray_free per level. */
RAY_INLINE bool ray_release_last(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return false;
    if (v->attrs & RAY_ATTR_ARENA) return false;
#ifdef DEBUG
    ray_dfd_check_live(v, "ray_release (stale release of freed block)");
#endif
    uint32_t prev;
    if (RAY_LIKELY(!ray_rc_sync)) {
        prev = v->rc--;
    } else {
        prev = ray_atomic_dec(&v->rc);
    }
    if (prev != 1) return false;
    if (RAY_UNLIKELY(ray_rc_sync))
        ray_atomic_fence_acquire();
    return true;
}

/* The steps of ray_retain and ray_release, inline, for a caller where the
 * out-of-line call costs: the bytecode executor counts on every load, pop
 * and call of a compiled body.  ray_retain and ray_release (cow.c) are
 * these two.  NULL, errors and arena blocks are left as they are; DEBUG
 * builds check that a counted block is still live. */
RAY_INLINE void ray_retain_inline(ray_t* v) {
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

RAY_INLINE void ray_release_inline(ray_t* v) {
    if (ray_release_last(v)) ray_free_last_ref(v);
}

#endif /* RAY_COW_H */
