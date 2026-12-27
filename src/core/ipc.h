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

/* RAY_IPC_COMPRESS_NEVER and RAY_IPC_COMPRESS_AUTO are public
 * (include/rayforce.h, #2602).  NEVER is a threshold no payload length can
 * exceed, so a link carrying it never compresses.  Compression is a
 * sender-side, per-frame decision signalled by RAY_IPC_FLAG_COMPRESSED, so
 * a link may skip it unilaterally without any negotiation — a peer on any
 * build still reads the frame.  AUTO means "not specified": it is never
 * stored on a connection, but resolved to a concrete threshold from peer
 * locality (ray_ipc_link_threshold) when the connection is established. */

/* ===== Dead-peer detection (#589) =====
 *
 * Outbound connections get kernel keepalive by default, so a peer that
 * vanishes without closing (suspended host, NAT/firewall that silently
 * drops the flow) is torn down and `.ipc.on.close` fires, instead of the
 * connection hanging forever.  See ray_sock_set_keepalive for how the
 * budget maps onto the socket options.  RAY_IPC_KEEPALIVE_DEFAULT_MS,
 * RAY_IPC_KEEPALIVE_AUTO, RAY_IPC_KEEPALIVE_OFF and what a budget n > 0
 * means are public: include/rayforce.h (#2602). */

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

/* RAY_IPC_XPORT_AUTO/_TCP/_SHM/_RDMA, ray_ipc_xport_policy_get and
 * ray_ipc_xport_policy_set are public: include/rayforce.h (#2602). */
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

/* Deferred sync replies (#2334).  ray_ipc_defer, called while
 * `.ipc.on.sync` handles a sync request, defers that request's reply: the
 * hook's value is not sent and the connection's reads pause until
 * ray_ipc_defer_reply sends the reply for the token it answered (an i64
 * atom), the timeout passes (a `limit` error is sent), or the connection
 * closes (nothing is sent).  Errors otherwise: outside such a hook, a second
 * defer of the same request, a timeout out of 1..RAY_IPC_DEFER_MAX_MS, a
 * sync send still waiting for its response on the same connection (`io`), or
 * an open still negotiating that connection's transport (`io`).
 * ray_ipc_defer_reply borrows `val` (an error object is sent as the error
 * reply) and answers true, or an error when the token names no outstanding
 * deferral.  A request read inside an earlier request's hook on the same
 * connection that ends first has its reply held, with reads paused, until the
 * earlier one is answered; it is not outstanding any more.  Both act on this
 * thread's connections only.  ray_ipc_deferred_count is how many
 * are outstanding on this thread. */
#define RAY_IPC_DEFER_DEFAULT_MS 30000
#define RAY_IPC_DEFER_MAX_MS     (24LL * 60 * 60 * 1000)
ray_t*  ray_ipc_defer(int64_t timeout_ms);
ray_t*  ray_ipc_defer_reply(int64_t token, ray_t* val);
int64_t ray_ipc_deferred_count(void);
#ifdef DEBUG
/* Test hook: let a sync send through on a handle with a deferred reply
 * outstanding, which .ipc.send refuses, to show what the refusal prevents.
 * Use it only with a send timeout: without one the send never returns. */
void    ray_ipc_defer_send_guard_off_for_test(bool off);
#endif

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

/* ray_ipc_open_opts_t (every option of .ipc.open in one place) and
 * ray_ipc_connect_with, which the two connects above call, are public:
 * include/rayforce.h (#2602). */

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
/* Test hook: write out connection `id`'s queued frames as a blocking send
 * does before its own, bounded by deadline_ms (-1: none) and by each
 * timed frame's deadline (tx.timed).  0, or -1 with errno (ETIMEDOUT for a deadline). */
int       ray_ipc_tx_drain_for_test(ray_poll_t* poll, int64_t id, int64_t deadline_ms);
/* Test hook: what a callback of .ipc.send.cb is given for a reply with this
 * payload and these header flags: the decoded value (the null object for a
 * null), an error reply, or an `io` error when it cannot be decoded. */
ray_t*    ray_ipc_cb_reply_for_test(uint8_t* payload, size_t len, uint8_t flags);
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
/* Receive timing (#2810, .ipc.rxtime): off by default.  On, an inbound
 * plain-TCP connection is read with kernel receive stamps (Linux only) and
 * each request's arrival is the kernel's receive time of its final byte.
 * ray_ipc_rxtime_set answers the setting now in force (false where it is
 * not built).  ray_ipc_request_arrived: the arrival of the request being
 * served on this thread (RAY_TIMESTAMP units), 0 when unknown or none is;
 * a nested request's is its own, the outer one's comes back after it. */
bool      ray_ipc_rxtime_on(void);
bool      ray_ipc_rxtime_set(bool on);
int64_t   ray_ipc_request_arrived(void);
/* Debug builds: make every timed read on the server report no stamp, a
 * truncated control message, or a stamp an hour ahead (a clock that
 * stepped back). */
#define RAY_IPC_RXTIME_FAULT_NONE_SENT 1
#define RAY_IPC_RXTIME_FAULT_TRUNC     2
#define RAY_IPC_RXTIME_FAULT_FUTURE    3
#ifdef DEBUG
void     ray_ipc_rxtime_fault_for_test(int fault);
/* Debug builds: the next reply written the queueing way (a connection used
 * for .ipc.send.cb) cannot be framed (1) or gets no queue node (2). */
void     ray_ipc_reply_fault_for_test(int fault);
#endif
/* As ray_ipc_send, with a deadline: timeout_ms > 0 bounds writing the
 * request (after bytes already queued on the connection), cut off at the
 * deadline, and waiting for the reply, checked only after a receive turn
 * finds the connection empty.  A message from the peer being evaluated
 * meanwhile is not interrupted, so the call can return later than timeout_ms
 * (with the reply, if it arrived meanwhile); a peer that keeps every turn
 * full, reaching the turn's bound each time, leaves no wall-clock bound at
 * all.  On expiry the peer is sent a best-effort cancel, the connection is
 * closed (on.close fires) and an `io` error is returned; timeout_ms <= 0
 * waits indefinitely, like ray_ipc_send. */
ray_t*    ray_ipc_send_timeout(int64_t handle, ray_t* msg, int64_t timeout_ms);
/* A sync request whose reply is handed to `fn` later, from the poll loop
 * (.ipc.send.cb, #3167): the call returns at once with the null object.
 * One such request is on a connection's wire at a time: the frame is
 * written now if none is (what the stream does not take is queued for the
 * loop), else it waits, built, until the reply to the one before it.
 * `fn` (retained until then) is called exactly once with the reply, an
 * error reply as the {code msg} dict `try` gives; or with an `io` error dict
 * when timeout_ms > 0 passes first (the connection is closed, as a blocking
 * send's timeout closes it) or the connection closes first, its requests
 * then all taken off before any callback runs.  Refused, with nothing
 * written and no call, on a connection a blocking send waits on, that
 * `.ipc.open` still negotiates, that has a deferred reply outstanding, that
 * is closing, whose transmit backlog (.ipc.txlimit) cannot take the frame
 * whole, or that has RAY_IPC_SEND_CB_MAX requests waiting already (`limit`).
 * A blocking send and `.ipc.defer` are refused on a connection with any
 * waiting, or with the reply of one that ended at its close still due.  A
 * write that fails closes the connection, which fails it: when that write
 * is this call's own, `fn` runs (and the close hook) before it returns.
 * A reply that cannot be decoded is an `io` error to `fn`, never null.  A timeout too
 * large for the clock is none.  A request whose deadline passes before its
 * turn comes is never written, and nothing more of one is written once it
 * passes: a blocking write waiting on the queue (a post) ends there, `io`.
 * Its deadline is enforced by its poll's loop only.  What the peer does not take at once of a
 * reply this side owes on such a connection is queued; past the backlog the
 * connection is not read until the peer reads it back under.  A callback
 * run by a close inside a request is not part of that request: its limits,
 * its cancel and its accounting are set aside meanwhile and come back. */
#define RAY_IPC_SEND_CB_MAX 65536
ray_t*    ray_ipc_send_cb(int64_t handle, ray_t* msg, ray_t* fn, int64_t timeout_ms);
/* Blocks on its writes with no deadline, as the public ray_ipc_send_async
 * documents.  The queueing variant, ray_ipc_try_send_async, does not wait on
 * the socket: what it cannot write at once is queued, or refused if the
 * backlog is full. */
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
