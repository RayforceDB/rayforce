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

#ifndef RAY_QSBR_H
#define RAY_QSBR_H

/*
 * qsbr.h -- request-scoped reclamation for the parallel read server.
 *
 * With several requests evaluated at once (core/ipc_par.c), a request reads
 * shared objects through borrowed pointers: a global's value (lang/env.c),
 * a column's kept decode (store/enccol.c).  Another request may rebind that
 * global, or the decode cache may drop that decode, while the reader still
 * holds the pointer.  So in that mode neither is released at once:
 *
 *   - each participant (an executor, the event-loop thread) marks the span
 *     of a request: begin stamps it with a fresh epoch, end clears it;
 *   - a replaced global is retired with an epoch of its own and released
 *     only once every request that was running when it was retired has
 *     ended (min over the running requests' epochs > its epoch);
 *   - a decode is stamped with the current epoch each time it is handed
 *     out, and the cache drops only decodes stamped before every running
 *     request began (a peek of the published decode stamps it too); one
 *     a peek racing the drop may still read is retired as a global is.
 *
 * Off (the default, and always outside `-r`), nothing here runs: env and
 * the decode cache release as they always did.
 */

#include <stdbool.h>
#include <stdint.h>
#include <rayforce.h>

/* Turn the mode on for the rest of the process (before any participant
 * starts).  `slots`: the most participants that will register. */
void     ray_qsbr_enable(int slots);
bool     ray_qsbr_on(void);
/* A participant slot, or -1 when all are taken. */
int      ray_qsbr_register(void);
void     ray_qsbr_begin(int slot);
void     ray_qsbr_end(int slot);
/* The current epoch (a stamp for an object handed out now). */
uint64_t ray_qsbr_now(void);
/* The lowest begin epoch of the requests running now; UINT64_MAX when none
 * runs.  An object last handed out before it is no running request's. */
uint64_t ray_qsbr_min_active(void);
/* Release `v` once no request running now can still hold it. */
void     ray_qsbr_retire(ray_t* v);
/* The same, releasing it with `fin` (which then owns the reference). */
void     ray_qsbr_retire_fn(ray_t* v, void (*fin)(ray_t* v));
/* Release what has become safe; returns how many objects were released. */
int64_t  ray_qsbr_reclaim(void);
/* Objects waiting to be released (tests, reports). */
int64_t  ray_qsbr_pending(void);

#endif /* RAY_QSBR_H */
