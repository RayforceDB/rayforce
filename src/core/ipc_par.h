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

#ifndef RAY_IPC_PAR_H
#define RAY_IPC_PAR_H

/*
 * ipc_par.h -- the parallel read server (`-r K`).
 *
 * The event-loop thread does I/O only: it reads frames, hands each request
 * to one of K executor threads, and writes the replies they send back.
 * The executors share one set of worker threads (core/pool.c): each has a
 * window descriptor of its own bound to its thread, and they share the
 * machine's cores through core tokens: a request holds one while it runs,
 * and each parallel stage takes as many more as are free and is served by
 * that many idle workers of the set.  A connection's requests run one at a time, in
 * order: the next starts once the previous one has replied.  Requests are
 * evaluated read-only: what restricted evaluation (-U) refuses is refused,
 * except a `set` (or top-level `let`) of a plain global name.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "core/poll.h"
#include "core/pool.h"
#include "store/serde.h"   /* ray_ipc_header_t */

/* Start the mode on `poll` (the server's loop, before it runs): `executors`
 * threads over one shared set of `cores` - 1 workers; the core tokens are
 * `cores`.  0 = the defaults (RAYFORCE_READERS or 4
 * executors; the pool size, ray_pool_size, for cores). */
ray_err_t ray_ipc_par_start(ray_poll_t* poll, int executors, int cores);
/* Stop the executors (after the loop has returned). */
void      ray_ipc_par_stop(void);
bool      ray_ipc_par_on(void);
/* The executor count and core tokens of the running mode (0 when off). */
int       ray_ipc_par_executors(void);
/* Requests held back because memory is at the watermark (see the
 * admission in ipc_par.c): (.sys.mem) 'requests-waiting.  0 when off. */
int       ray_ipc_par_waiting(void);

/* What an executor needs of the connection a request came on, copied when
 * the frame is read: the executor never touches the selector. */
typedef struct {
    int64_t     id;          /* selector id (.ipc.handle) */
    int         fd;          /* socket: the cancel byte is read from it */
    const void* cd;          /* the connection's data, as identity only */
    bool        restricted;  /* -U connection: `set` refused as well */
    uint8_t     peer_caps;
    size_t      threshold;   /* compression threshold of the link */
} ray_ipc_par_peer_t;

typedef struct ray_ipc_par_conn ray_ipc_par_conn_t;

/* Event-loop side (core/ipc.c).  Queue one request (SYNC or ASYNC) of the
 * connection; *connp is the connection's state, made on its first request.
 * Takes the payload buffer. */
void ray_ipc_par_submit(ray_poll_t* poll, ray_ipc_par_conn_t** connp,
                        const ray_ipc_par_peer_t* peer, const ray_ipc_header_t* hdr,
                        ray_poll_buf_t* payload);
/* The connection's selector is going: its queued requests are dropped and
 * a running one is cancelled.  True when a request still runs: the socket
 * is then closed here once it has ended (the caller must not close it). */
bool ray_ipc_par_conn_close(ray_ipc_par_conn_t* c);
/* The event-loop thread runs user code of its own (hooks, timers) between
 * these: what it reads through borrowed pointers stays alive meanwhile. */
void ray_ipc_par_loop_begin(void);
void ray_ipc_par_loop_end(void);
/* SIGURG: take a cancel byte waiting on any running request's socket and
 * cancel that request alone.  Async-signal-safe. */
void ray_ipc_par_sigurg(void);

/* Executor side, in core/ipc.c: evaluate one request as the read-only
 * server does and build its reply frame (header and body; NULL for an
 * async request or one whose reply cannot be built).  `cancelled`: answer
 * `cancel` without evaluating. */
ray_poll_buf_t* ray_ipc_par_eval(const ray_ipc_par_peer_t* peer, const ray_ipc_header_t* hdr,
                                 uint8_t* payload, size_t len, bool cancelled);

#endif /* RAY_IPC_PAR_H */
