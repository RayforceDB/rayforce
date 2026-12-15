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

#ifndef RAY_IPC_H
#define RAY_IPC_H

#include <rayforce.h>
#include "core/poll.h"
#include "core/sock.h"
#include "store/serde.h"

/* ===== Compression ===== */

#define RAY_IPC_COMPRESS_THRESHOLD 2000

/* Sentinel threshold: no payload length can exceed it, so a link carrying
 * it never compresses.  Compression is a sender-side, per-frame decision
 * signalled by RAY_IPC_FLAG_COMPRESSED, so a link may skip it unilaterally
 * without any negotiation — a peer on any build still reads the frame. */
#define RAY_IPC_COMPRESS_NEVER ((size_t)-1)

/* "Not specified": the link decides from peer locality
 * (ray_ipc_link_threshold).  Never stored on a connection — resolved to a
 * concrete threshold when the connection is established. */
#define RAY_IPC_COMPRESS_AUTO  ((size_t)-2)

/* ===== Dead-peer detection (#589) =====
 *
 * Outbound connections get kernel keepalive by default, so a peer that
 * vanishes without closing (suspended host, NAT/firewall that silently
 * drops the flow) is torn down and `.ipc.on.close` fires, instead of the
 * connection hanging forever.  See ray_sock_set_keepalive for how the
 * budget maps onto the socket options.
 *
 *   RAY_IPC_KEEPALIVE_AUTO  keepalive at RAY_IPC_KEEPALIVE_DEFAULT_MS, no
 *                           unacknowledged-data bound
 *   RAY_IPC_KEEPALIVE_OFF   no keepalive
 *   n > 0                   keepalive at budget n ms, plus the
 *                           unacknowledged-data bound (TCP_USER_TIMEOUT) —
 *                           the caller asked for n, so a peer that stops
 *                           reading for n ms counts as dead too. */
#define RAY_IPC_KEEPALIVE_DEFAULT_MS 60000
#define RAY_IPC_KEEPALIVE_AUTO       0
#define RAY_IPC_KEEPALIVE_OFF        (-1)

/* Compression policy for one link: loopback and UNIX-domain peers never
 * compress (no bandwidth to buy with the CPU), everything else keeps the
 * compiled-in default.  An unknown peer keeps the default. */
size_t ray_ipc_link_threshold(ray_sock_t fd);

size_t ray_ipc_compress(const uint8_t* src, size_t len,
                        uint8_t* dst, size_t dst_cap);
/* As ray_ipc_compress, with an explicit threshold instead of the default. */
size_t ray_ipc_compress_at(const uint8_t* src, size_t len,
                           uint8_t* dst, size_t dst_cap, size_t threshold);
size_t ray_ipc_decompress(const uint8_t* src, size_t clen,
                          uint8_t* dst, size_t dst_len);

/* ===== Message types ===== */

#define RAY_IPC_MSG_ASYNC  0
#define RAY_IPC_MSG_SYNC   1
#define RAY_IPC_MSG_RESP   2
/* An upgrade record (below): the payload is the record's bytes, not a
 * serialized value, and is never evaluated or journaled. */
#define RAY_IPC_MSG_UPGRADE 3
/* A journal note: written by the server after a journaled restricted
 * request whose trusted calls ran lifted, never sent on the wire.  Its
 * payload is an I64 vector of those lambdas' identities, in call order;
 * replay pairs it with the frame right before it (ray_lift_log_t). */
#define RAY_IPC_MSG_JNOTE   4

/* ===== Transports =====
 *
 * A connection opens on TCP as it always has.  The second byte of the
 * client's greeting, zero until now, carries its capabilities; a server
 * that understands them answers with the capabilities both share in the
 * high bits of its own second byte (the low bit stays the auth flag), and
 * only when the client advertised any, so an older client never sees a
 * byte it would refuse.  With RAY_IPC_CAP_XPORT agreed, the client may
 * then ask, in an UPGRADE frame, to move the connection: to shared-memory
 * rings when both are on one host (core/shm.c), to remote memory across
 * hosts with RDMA (core/rdma.c).  The server answers with an UPGRADE
 * frame of its own: an offer, its record, or a refusal, after which the
 * connection either moves or stays on TCP.  Both sides keep speaking the
 * same frames; only the bytes' road changes.  The socket stays open to
 * tell of the peer's going.
 *
 * The policy says what this process offers and asks for: AUTO (shared
 * memory on one host, RDMA across hosts, else TCP), TCP (never upgrade),
 * SHM or RDMA (that one, else refuse / fail the open). */
#define RAY_IPC_CAP_XPORT 0x10
/* The client takes errors with the server's frames (#1789): a reply that
 * is an error then carries a trace record (store/serde.h), which `try`
 * hands a handler as `remote` and the REPL prints.  Every client asks for
 * it; a server that does not know the bit leaves it out of its answer, and
 * then sends errors as before. */
#define RAY_IPC_CAP_ETRACE 0x20
#define RAY_IPC_CAP_MASK  0xF0

#define RAY_IPC_XPORT_AUTO 0
#define RAY_IPC_XPORT_TCP  1
#define RAY_IPC_XPORT_SHM  2
#define RAY_IPC_XPORT_RDMA 3

int         ray_ipc_xport_policy_get(void);
bool        ray_ipc_xport_policy_set(int policy);
/* The transport policy and the transmit limits back to their defaults
 * (ray_runtime_destroy). */
void        ray_ipc_settings_reset(void);
/* "auto" / "tcp" / "shm" / "rdma" for a policy; "tcp" / "shm" / "rdma"
 * for a transport kind (RAY_XPORT_*).  NULL for anything else. */
const char* ray_ipc_xport_policy_name(int policy);
const char* ray_ipc_xport_kind_name(int kind);
/* Parses "auto" / "tcp" / "shm" / "rdma"; -1 for anything else. */
int         ray_ipc_xport_policy_parse(const char* s, size_t n);

#define RAY_IPC_FLAG_COMPRESSED 0x01
/* Set by the journal hook in core/ipc.c eval_payload when the inbound
 * IPC message arrived on a `-U` restricted connection.  Used ONLY for
 * persisted log frames; the live IPC path ignores it (the connection's
 * restricted state is the source of truth there).  Replay reads the
 * bit to re-impose the original sender's restrictions, otherwise a
 * crash + restart silently elevates restricted commands to full
 * privilege. */
#define RAY_IPC_FLAG_RESTRICTED 0x02
/* Set by clients that want a "verbose" eval response: the server
 * captures whatever the eval wrote to stdout/stderr and returns a
 * 2-element list [captured_str, result] instead of bare result.
 * Used by the remote-REPL client wrapper so a `(println x)` from
 * the connected client produces output on the *client's* terminal,
 * not on the server's.  Default sync messages still get the bare
 * result, so existing IPC clients are unaffected. */
#define RAY_IPC_FLAG_VERBOSE    0x04
/* Set by a server on a reply over a moved (shared-memory or RDMA)
 * connection when it has taken a cancel byte from that connection's
 * socket since its last reply.  The client keeps at most one cancel
 * byte unconfirmed; this is what confirms it (see send_cancel in
 * core/ipc.c).  Never set on TCP, where reading the stream past a
 * cancel byte discards it. */
#define RAY_IPC_FLAG_CANCEL_SEEN 0x08
#define RAY_IPC_MAX_CONNS 256

/* ===== Connection hooks (.ipc.on.*) ===== */

/* Current connection handle, readable from Rayfall via the `.ipc.handle`
 * builtin while a `.ipc.on.*` hook is on the stack.  Set/restored by the
 * server around every hook invocation; defaults to -1 outside any hook.
 * Thread-local — IPC dispatch is single-threaded today, but the storage
 * class keeps the value scoped to the dispatch thread should that ever
 * change. */
int64_t ray_ipc_current_handle(void);
/* Whether the connection ray_ipc_current_handle names is still open: a
 * request may have closed its own. */
bool ray_ipc_current_open(void);
ray_poll_t* ray_ipc_active_poll(void);
ray_poll_t* ray_ipc_context_poll(void);
bool ray_ipc_auto_journal_eval(void);
/* Enter (true) or leave (false) the auto-journaled evaluation scope: while it
 * is set `.log.write` is refused, because the frame being evaluated is already
 * in the journal and a nested synthetic record would make a replay diverge
 * from the live run.  Returns the previous value; a caller that evaluates a
 * request it has just journaled itself (a transport other than the native
 * IPC listener) saves it, sets true, evaluates, and restores the saved value,
 * exactly as eval_payload does for a native SYNC frame.  Thread-local. */
bool ray_ipc_set_auto_journal_eval(bool enabled);

/* Mark the arguments of a request list `(f arg ...)` with
 * RAY_EVAL_LITERAL_FALLBACK, recursively: an argument list whose head does
 * not resolve, or resolves to a value that is not callable, evaluates to
 * itself.  A live request is evaluated so, and journal replay marks a
 * journaled request the same way, so it rebuilds the same state (#1006). */
void ray_ipc_mark_request_args(ray_t* msg);
#define RAY_IPC_HAS_SET_AUTO_JOURNAL_EVAL 1
#ifdef DEBUG
void ray_ipc_set_auto_journal_eval_for_test(bool enabled);
#endif

/* ===== Poll-based IPC (new API) ===== */

/* Register IPC listener on poll. Returns selector id or -1. */
int64_t ray_ipc_listen(ray_poll_t* poll, uint16_t port);
/* ray_ipc_listen_at: include/rayforce.h. */

/* ===== Connection-handle API =====
 *
 * One handle namespace: a handle is the poll selector id of an IPC
 * connection, inbound or outbound.  ray_ipc_connect registers the new
 * connection in the active poll (the poll dispatching the current
 * hook/eval, else the runtime's main poll) and returns its selector
 * id; send/close resolve handles the same way, so server-side hooks
 * can write back through the handles they receive.  Sync sends pump
 * the connection's rx machinery while waiting, dispatching any
 * interleaved async/sync frames from the peer. */

/* timeout_ms > 0 bounds the TCP connect and the handshake I/O; <= 0 uses
 * the default budget.  Returns the handle (>= 0) or a negative code, one
 * of RAY_IPC_ERR_* (-1 .. -12): the table is next to ray_ipc_connect in
 * include/rayforce.h, the public header, and every connect below returns
 * only those. */
int64_t   ray_ipc_connect(const char* host, uint16_t port,
                           const char* user, const char* password,
                           int timeout_ms);
/* As ray_ipc_connect, with an explicit compression threshold and
 * keepalive budget for the new link.  RAY_IPC_COMPRESS_AUTO keeps the
 * locality-derived default; keepalive_ms is RAY_IPC_KEEPALIVE_AUTO,
 * RAY_IPC_KEEPALIVE_OFF, or a budget in ms (see above). */
int64_t   ray_ipc_connect_opts(const char* host, uint16_t port,
                           const char* user, const char* password,
                           int timeout_ms, size_t compress_threshold,
                           int keepalive_ms);

/* Every option of .ipc.open in one place.  `transport` is a
 * RAY_IPC_XPORT_* policy for this one connection: AUTO takes the
 * process policy. */
typedef struct {
    int    timeout_ms;
    size_t compress_threshold;
    int    keepalive_ms;
    int    transport;
} ray_ipc_open_opts_t;

/* As ray_ipc_connect_opts, with every option.  RAY_IPC_ERR_TRANSPORT (-7)
 * when the connection's transport policy names a transport the link
 * cannot take (the peer refused it, or it is not available here): the
 * connection is then closed rather than silently left on TCP. */
int64_t   ray_ipc_connect_with(const char* host, uint16_t port,
                               const char* user, const char* password,
                               const ray_ipc_open_opts_t* opts);

/* Parse .ipc.open's optional second argument: an integer timeout in
 * milliseconds, or a dict with optional `timeout`, `compress` and
 * `keepalive`.  `compress` is a threshold in bytes — 0N never
 * compresses, 0 always does, n compresses payloads larger than n; absent
 * leaves RAY_IPC_COMPRESS_AUTO.  `keepalive` is a dead-peer budget in
 * ms — 0N turns it off, n > 0 sets it; absent leaves
 * RAY_IPC_KEEPALIVE_AUTO.  Returns NULL on success, or an error object
 * the caller returns as-is. */
ray_t*    ray_ipc_parse_open_opts(ray_t* arg, int* timeout_ms,
                                  size_t* compress_threshold,
                                  int* keepalive_ms);
/* The same, with the `transport` option too (a symbol: `auto`, `tcp`,
 * `shm` or `rdma`; absent leaves RAY_IPC_XPORT_AUTO). */
ray_t*    ray_ipc_parse_open_opts_full(ray_t* arg, ray_ipc_open_opts_t* out);

/* The compression threshold in force on an open handle, or
 * RAY_IPC_COMPRESS_AUTO if the handle does not resolve. */
size_t    ray_ipc_handle_threshold(int64_t handle);
void      ray_ipc_close(int64_t handle);
/* A handle kept for later, told from a later connection with the same
 * number: the serial of the open connection at `handle`, 0 for none, and a
 * close that does nothing when the handle has another serial by now. */
uint64_t  ray_ipc_handle_serial(int64_t handle);
void      ray_ipc_close_serial(int64_t handle, uint64_t serial);
/* The same for a peer that does not keep up: a post in the close hook does
 * not wait for it.  One that has gone with messages unread is left to the
 * poll loop, which runs them and then ends the connection. */
void      ray_ipc_drop(int64_t handle, uint64_t serial);
ray_t*    ray_ipc_send(int64_t handle, ray_t* msg);
/* Sends the cancel a client sends on Ctrl-C for the sync request
 * outstanding on `handle` (one urgent byte; see ipc.c).  0; -1 for a
 * handle that is not a connection; -2 when nothing was sent because a
 * cancel for an earlier request on this moved connection is still
 * unconfirmed (close the handle to stop the request).  Call it on the
 * thread that uses the handle: it updates the connection's cancel state,
 * which that thread's sync send reads (#1758). */
int       ray_ipc_send_cancel(int64_t handle);
/* Test hooks (C tests only).  hold: a moved connection's cancel is
 * recorded as sent but its byte is kept back, as one held up in the
 * network would be.  unconfirmed: the request number of the cancel on
 * `handle` the server has not confirmed yet, or -1. */
void      ray_ipc_hold_cancel_for_test(bool hold);
int       ray_ipc_cancel_unconfirmed_for_test(int64_t handle);
/* Clear the process-wide cancel state (the connection being evaluated,
 * its cancel number, a taken byte).  The rule is one serving thread per
 * process; a test that runs a client and a server on two threads of one
 * process breaks it, and their save/restore of this state can interleave
 * and leave a stale descriptor behind for the next test (#1265). */
void      ray_ipc_cancel_state_reset_for_test(void);
/* Test hook: name `fd` as the connection whose request is being evaluated,
 * as a request's dispatch does, so a SIGURG acts on it. */
void      ray_ipc_cancel_active_fd_for_test(int fd);
#ifdef DEBUG
/* Test hooks for a request's cancel scope (DEBUG builds).  enter/leave:
 * start a request on `fd` answering to cancel number `seq` (-1: any byte)
 * and end it, as a dispatch does around its eval, nesting up to 4 deep;
 * leave says whether the request's byte was taken.  gate: the next SIGURG
 * handler that reads a published fd holds there (holding answers true)
 * until a request on the serving thread waits it out, as a handler
 * descheduled on another thread would.  sigurg: run the SIGURG handler on
 * the calling thread.  taken: the running request's byte-taken flag. */
void      ray_ipc_request_enter_for_test(int fd, int seq);
bool      ray_ipc_request_leave_for_test(void);
void      ray_ipc_oob_gate_for_test(bool on);
bool      ray_ipc_oob_gate_holding_for_test(void);
bool      ray_ipc_oob_taken_for_test(void);
void      ray_ipc_sigurg_for_test(void);
#endif
/* The message type of the IPC request being evaluated on this server:
 * RAY_IPC_MSG_SYNC or RAY_IPC_MSG_ASYNC, or -1 when none is running. */
int       ray_ipc_request_kind(void);
/* Whether the client of the SYNC request being evaluated on this server has
 * hung up, or shut down its sending side, which reads the same (false for an
 * async message, and when no request is running).  A builtin that only waits
 * (.time.sleep) checks it: nobody is left to receive the answer.  An async
 * message has no answer to wait for, so its sender leaving changes nothing. */
bool      ray_ipc_request_peer_gone(void);
/* As ray_ipc_send, bounded: timeout_ms > 0 caps the whole round trip.
 * On expiry the connection is closed (on.close fires) and an `io` error
 * is returned; timeout_ms <= 0 waits indefinitely, like ray_ipc_send. */
ray_t*    ray_ipc_send_timeout(int64_t handle, ray_t* msg, int64_t timeout_ms);
ray_err_t ray_ipc_send_async(int64_t handle, ray_t* msg);
ray_err_t ray_ipc_try_send_async(int64_t handle, ray_t* msg);

/* Fan-out building blocks (#487): frame a message once into an immutable
 * reference-counted frame, then hand the same frame to any number of
 * connections.  ray_ipc_try_send_frame takes its own reference for the
 * queue; the caller releases the one it got from ray_ipc_frame_async when
 * it is done handing the frame out.  Same send-or-queue semantics and
 * return codes as ray_ipc_try_send_async, which is now the one-connection
 * composition of the two. */
ray_err_t ray_ipc_frame_async(ray_t* msg, ray_poll_frame_t** out);
/* As ray_ipc_frame_async, framing at an explicit compression threshold.
 * Multicast builds one framing per distinct subscriber policy with this, so
 * a topic whose subscribers are all local never compresses (#551). */
ray_err_t ray_ipc_frame_async_at(ray_t* msg, size_t compress_threshold,
                                 ray_poll_frame_t** out);
ray_err_t ray_ipc_try_send_frame(int64_t handle, ray_poll_frame_t* frame);

/* Transmit backlog (#486).  A connection's queue admits a frame only while
 * the bytes and frames already queued stay under its limit; a frame that
 * would exceed it is refused (RAY_ERR_IO), which multicast turns into an
 * explicit drop-and-close of that subscriber.  The process default applies
 * to every connection without an override.  frames == 0 means unlimited. */
#define RAY_IPC_TX_DEFAULT_BYTES  (256LL * 1024LL * 1024LL)
#define RAY_IPC_TX_MIN_BYTES      4096LL

typedef struct {
    int64_t limit_bytes;    /* effective limit on this connection */
    int64_t limit_frames;
    int64_t queued_bytes;   /* backlog right now */
    int64_t queued_frames;
    int64_t hwm_bytes;      /* largest backlog ever queued here */
    bool    inbound;        /* accepted by a listener here (true) or opened by .ipc.open (false) */
    uint8_t transport;      /* RAY_XPORT_TCP / RAY_XPORT_SHM / RAY_XPORT_RDMA: where its bytes go */
    int64_t opened_ns;      /* when it was accepted or opened (RAY_TIMESTAMP units) */
    /* The connection's identity (#2380): its selector's serial, the value
     * ray_ipc_handle_serial answers.  Never 0, the same for the connection's
     * whole life (a move to shared memory or RDMA keeps it), and never
     * handed to another connection in this process, on any poll.  A handle
     * is a slot that the next connection takes once this one closes: a
     * caller that kept conn_id from the open compares it before a send or
     * close (or closes with ray_ipc_close_serial) to know the slot still
     * holds its connection.  opened_ns cannot tell them apart: two
     * connections opened within one clock tick share it. */
    uint64_t conn_id;
} ray_ipc_tx_info_t;

void      ray_ipc_tx_limit_get(int64_t* bytes, int64_t* frames);
ray_err_t ray_ipc_tx_limit_set(int64_t bytes, int64_t frames);       /* process default */
ray_err_t ray_ipc_tx_limit_set_handle(int64_t handle, int64_t bytes, int64_t frames);
ray_err_t ray_ipc_tx_info(int64_t handle, ray_ipc_tx_info_t* out);   /* RAY_ERR_IO: not a live connection */
/* One past the largest handle that may be live in the active poll: every
 * connection's handle is below it (ray_ipc_tx_info answers which are). */
int64_t ray_ipc_handle_bound(void);
int64_t   ray_ipc_tx_hwm_bytes(ray_poll_t* poll);

/* Remote-REPL helper: send a SYNC message with RAY_IPC_FLAG_VERBOSE
 * set, returning a 2-element list [captured_str, result] where
 * captured_str is whatever the server's eval wrote to stdout/stderr
 * (combined) while running this request.  Used by the `-h` client
 * loop in main.c so output produced by the remote eval is shown on
 * the local user's terminal, not lost on the server. */
ray_t*    ray_ipc_send_verbose(int64_t handle, ray_t* msg);

#endif /* RAY_IPC_H */
