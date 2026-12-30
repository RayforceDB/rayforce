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

#ifndef RAY_POLL_H
#define RAY_POLL_H

#include <rayforce.h>

/* Forward declarations */
typedef struct ray_poll     ray_poll_t;
typedef struct ray_selector ray_selector_t;
typedef struct ray_poll_auth ray_poll_auth_t;

/* ===== Selector types ===== */

#define RAY_SEL_STDIN   0
#define RAY_SEL_SOCKET  3
/* The wake-up descriptor of an upgraded connection's transport (below):
 * readable when bytes landed in its ring or ring space came back.  Its
 * selector carries no rx/tx state of its own; `data` names the
 * connection selector it serves (as an id cast to a pointer). */
#define RAY_SEL_XPORT   4

/* ===== Callbacks ===== */

typedef int64_t (*ray_io_fn)(int64_t fd, uint8_t* buf, int64_t len);
typedef ray_t*  (*ray_read_fn)(ray_poll_t* poll, ray_selector_t* sel);
typedef void    (*ray_event_fn)(ray_poll_t* poll, ray_selector_t* sel);
typedef ray_t*  (*ray_poll_data_fn)(ray_poll_t* poll, ray_selector_t* sel, void* data);

/* ===== Buffer ===== */

/* Immutable, reference-counted bytes.  A frame built once for a multicast
 * publication is shared by every subscriber's transmit queue; each queue
 * holds its own ray_poll_buf_t node (offset, link) pointing at the same
 * frame, and the frame is freed when the last node is done with it. */
typedef struct ray_poll_frame {
    int32_t rc;
    int64_t size;
    uint8_t data[];
} ray_poll_frame_t;

/* A queue node.  `data` points either at the node's own trailing storage
 * (ray_poll_buf_new: rx buffers, one-off tx frames) or into a shared
 * ray_poll_frame_t (ray_poll_buf_from_frame), which `frame` then owns a
 * reference to.  Readers use data/size/offset the same way either way. */
typedef struct ray_poll_buf {
    struct ray_poll_buf* next;
    int64_t              size;
    int64_t              offset;
    uint8_t*             data;
    ray_poll_frame_t*    frame;
    uint8_t              storage[];
} ray_poll_buf_t;

/* ===== Transport — where an upgraded connection's bytes go =====
 *
 * A connection starts on its socket.  Once both peers agree (core/ipc.c),
 * its frames move to a faster transport: shared-memory rings on one host
 * (core/shm.c), remote memory across hosts with RDMA (core/rdma.c).  The
 * socket stays open, carrying nothing but the peer's going.  A transport
 * is a reliable byte stream the poll loop drives like a socket, with one
 * difference it has to know about: bytes can land without any descriptor
 * becoming readable, so the loop asks `pending` before it sleeps and tells
 * the transport that it sleeps (`prepare_sleep`), at which point the peer
 * starts writing to `event_fd`. */
typedef struct ray_xport ray_xport_t;

typedef struct ray_xport_ops {
    /* Bytes copied out: > 0, or 0 when none has arrived, -1 when the link
     * failed. */
    int64_t (*read)(ray_xport_t* x, uint8_t* buf, int64_t len);
    /* Bytes taken now: > 0, or 0 when nothing fits (never with `block`,
     * which waits for room until all are taken), -1 when the link failed. */
    int64_t (*write)(ray_xport_t* x, const uint8_t* buf, int64_t len, bool block);
    /* Bytes wait to be read (or the link failed).  Takes what the peer
     * announced first, so it is also the loop's "progress" step. */
    bool    (*pending)(ray_xport_t* x);
    /* At least one byte can be written now. */
    bool    (*room)(ray_xport_t* x);
    /* About to sleep on event_fd: the peer will ring it from now on when
     * bytes arrive if `want_data`, when ring space returns if `want_room`.
     * False when what is waited for arrived between the last look and the
     * flag: do not sleep. */
    bool    (*prepare_sleep)(ray_xport_t* x, bool want_data, bool want_room);
    /* Awake again: the peer stops ringing, the bell is quietened. */
    void    (*woke)(ray_xport_t* x);
    void    (*destroy)(ray_xport_t* x);
} ray_xport_ops_t;

#define RAY_XPORT_TCP   0
#define RAY_XPORT_SHM   1
#define RAY_XPORT_RDMA  2

struct ray_xport {
    const ray_xport_ops_t* ops;
    int     event_fd;
    uint8_t kind;           /* RAY_XPORT_SHM / RAY_XPORT_RDMA */
    /* Whether event_fd also announces returned ring space; a sleeper with
     * queued output on a transport without it looks again soon. */
    bool    fd_tells_room;
};

/* ===== Selector — one per registered fd ===== */

struct ray_selector {
    int64_t          fd;
    int64_t          id;
    uint8_t          type;
    void*            data;
    ray_event_fn     open_fn;
    ray_event_fn     close_fn;
    ray_event_fn     error_fn;
    ray_poll_data_fn      data_fn;
    struct { ray_poll_buf_t* buf; ray_io_fn recv_fn; ray_read_fn read_fn; } rx;
    struct {
        ray_poll_buf_t* buf;
        ray_io_fn       send_fn;
        /* A publication behind a standing queue on a socket tries the queue
         * again only once `retry_skip` later ones have passed; the gap
         * doubles on each try that moves nothing, up to a bound, and is
         * zero again once one does (ray_ipc_try_send_frame). */
        uint16_t        retry_gap;
        uint16_t        retry_skip;
        int64_t         limit_bytes;   /* per-connection backlog override; 0 = process default */
        int64_t         limit_frames;  /* idem; 0 = process default (which may be unlimited) */
        int64_t         hwm_bytes;     /* largest backlog ever queued on this connection */
        /* Kept with the queue so admitting a frame need not walk it: the
         * last node (valid while buf is set), the bytes still to be
         * written across the queue, and the number of queued nodes. */
        ray_poll_buf_t* tail;
        int64_t         queued_bytes;
        int64_t         queued_frames;
        /* The one queued node written under a deadline (core/ipc.c: the
         * request of .ipc.send.cb on the wire), NULL for none: from
         * `timed_until` (monotonic ms) nothing more of it is written
         * (ray_poll_tx_expired).  Kept here rather than in every node, so
         * an ordinary buffer is no larger for it. */
        ray_poll_buf_t* timed;
        int64_t         timed_until;
    } tx;
    /* The transport this connection moved to, or NULL while on its socket.
     * Owned by the selector: deregistering it destroys the transport and
     * the RAY_SEL_XPORT selector (`xport_id`) that waits on its event_fd. */
    ray_xport_t*     xport;
    int64_t          xport_id;
    /* Moved, but still reading the socket: each direction switches on its
     * own, and a connection that already writes to its transport reads TCP
     * until the peer's last TCP frame (core/ipc.c, XP_SWITCHED) has come.
     * Bytes the peer puts on the transport meanwhile wait in it. */
    bool             rx_on_sock;
    /* A TCP listener the runtime opened (ray_ipc_listen_at), marked when it
     * is registered: an accepted connection is never one.  Whether a
     * socket listens is read from this mark, not asked of the socket:
     * macOS refuses SO_ACCEPTCONN, and a socket's state alone does not
     * tell a listener from a connection being made or one reset. */
    bool             listener;
    /* A listener's own password and role (ray_poll_listener_auth_set), or
     * NULL: its connections then use the poll's.  Shared with the
     * connections it accepted while their login is pending, so a new
     * setting or the listener's close does not change it under them;
     * released by ray_poll_close_end.  `auth_refuse`: a setting could not
     * be stored (out of memory), so the listener refuses every login and
     * its connections are restricted (it fails closed). */
    ray_poll_auth_t* auth;
    bool             auth_refuse;
    /* Being deregistered: its close_fn runs, and what that calls still finds
     * the selector in the table.  `gone` once it was deregistered again
     * meanwhile (a write or a read on it failed): ray_poll_get no longer
     * answers it.  Released once, when close_fn is back. */
    bool             closing;
    bool             gone;
    /* A frame may have gone out in part and its rest never will: the peer
     * would take the next bytes for that rest, so nothing is written any
     * more.  Set by whatever stops writing a frame before its end, and looked
     * at by every writer: ray_poll_sel_send, and in core/ipc.c conn_send_all,
     * upgrade_send and ray_ipc_try_send_frame. */
    bool             tx_cut;
    bool             peer_gone;        /* a write on its socket found the peer gone: the loop gets the hangup */
    /* Closed by ray_ipc_close or ray_poll_empty.  Every other close leaves it
     * false: the peer's doing, and local failures (a sync deadline, a refused
     * cancel, a failed write, a malformed frame) alike. */
    bool             by_us;
    bool             rx_cut;           /* its last turn ended before its input did */
    /* The receive phases it has had in pass `rx_round` of the loop
     * (poll->round), over every read of it in that pass, partial turns
     * included: ray_poll_serve_rx_left reads no more than what is left of
     * one turn (RAY_POLL_RX_TURN) after them. */
    uint64_t         rx_round;
    int64_t          rx_used;
    /* Reads stopped by its owner (core/ipc.c: a deferred sync reply is
     * outstanding): the loop asks for none of its input until resumed, and
     * the rx pump reads nothing.  A peer's half-close (SHUT_WR, a FIN with
     * no socket error) is not a hangup: its reply can still be written
     * (ray_poll_hangup_spared).  What each backend sees while paused:
     *   epoll   a reset or socket error (EPOLLERR/EPOLLHUP) at once;
     *   kqueue  a FIN or reset reported in the same event as the request
     *           that paused it, sorted by the event's error (fflags); after
     *           that the read filter is disabled, so a later FIN or reset
     *           is seen only when reads resume (the reply or the deadline);
     *   WSAPoll whatever it reports as POLLHUP/POLLERR ends the connection
     *           at once: a half-close is not told apart from a reset there.
     * Every case is bounded by the deferral's deadline. */
    bool             rx_paused;
    /* Called, while set, by whatever wrote some of the transmit queue
     * (ray_poll_tx_flush, conn_tx_drain_blocking): its owner (core/ipc.c)
     * paused reads while the queue is past its backlog limit, and resumes
     * them as it drains. */
    ray_event_fn     tx_room_fn;
    uint64_t         round;            /* poll->round when it was registered */
    uint64_t         serial;           /* this selector's alone, 1.. : its id and its memory are used again */
    uint64_t         xport_serial;     /* of the selector at xport_id */
};

/* ===== Per-listener authentication ===== */

/* One password and role.  Reference-counted: a listener holds one
 * reference, and each connection it accepted holds one until its login is
 * decided.  The secret is wiped when the last reference goes.  Used on the
 * poll's thread only. */
struct ray_poll_auth {
    uint32_t         rc;
    bool             unmatchable;  /* the password was past RAY_POLL_PASSWORD_MAX */
    bool             restricted;
    char             secret[256];  /* empty = no password */
};

/* What a connection accepted by `listener` uses, read at accept: the
 * listener's own setting (a new reference), or NULL with *refuse set when
 * the listener fails closed, or NULL and *refuse clear for the poll's. */
ray_poll_auth_t* ray_poll_auth_for_accept(const ray_selector_t* listener, bool* refuse);
void             ray_poll_auth_release(ray_poll_auth_t* a);
bool             ray_poll_auth_obj_required(const ray_poll_auth_t* a);
bool             ray_poll_auth_obj_check(const ray_poll_auth_t* a,
                                         const uint8_t* credentials, size_t len);

/* ===== Registration ===== */

typedef struct ray_poll_reg {
    int64_t          fd;
    uint8_t          type;
    ray_event_fn     open_fn;
    ray_event_fn     close_fn;
    ray_event_fn     error_fn;
    ray_poll_data_fn      data_fn;
    ray_io_fn        recv_fn;
    ray_io_fn        send_fn;
    ray_read_fn      read_fn;
    void*            data;
} ray_poll_reg_t;

/* ===== Poll ===== */

struct ray_poll {
    int64_t          fd;       /* epoll/kqueue/iocp handle */
    /* Exit code / stop flag (-1 = running).  Atomic because ray_poll_exit
     * may set it from a different thread than the one spinning in
     * ray_poll_run's `while (code < 0)` loop (the production poll loop is
     * single-threaded, but the API permits — and tests exercise — a
     * cross-thread stop); a plain field there is a data race and lets the
     * compiler hoist the load out of the loop. */
    _Atomic int64_t  code;     /* exit code (-1 = running) */
    ray_selector_t** sels;     /* selector array */
    uint32_t         n_sels;   /* slots (deregistered slots stay NULL) */
    uint32_t         n_live;   /* registered selectors right now */
    uint32_t         sel_cap;
    char             auth_secret[256]; /* password from -u/-U, empty = no auth */
    bool             auth_unmatchable; /* a password past RAY_POLL_PASSWORD_MAX was set:
                                        * every login is refused (fails closed) */
    bool             restricted;       /* true if -U (read-only IPC mode) */
    void*            timers;           /* opaque ray_timers_t*; lazily allocated */
    void*            mcast;            /* opaque ray_mcast_t*; lazily allocated */
    int64_t          tx_hwm_bytes;     /* largest backlog ever queued on any connection */
    uint32_t         n_xport;          /* connections on a transport right now */
    uint64_t         round;            /* waits for events returned so far */
    bool             hooks_off;        /* ray_poll_empty: no close hook runs any more */
    bool             emptying;         /* ray_poll_empty runs: every connection is being
                                        * closed by this side, those not reached yet too */
    /* Outbound requests sent with a callback (core/ipc.c, .ipc.send.cb):
     * the connections of this poll that have some queued (its own list: the
     * deadline timer of one poll ends nothing of another's), how many wait
     * for their reply, how many of them have a deadline, and the one timer
     * that enforces those deadlines (its id + 1, 0 for none) with the
     * deadline it is armed for.  A script stays for the pending ones as for
     * its timers (ray_poll_drain_timers). */
    void*            cb_conns;
    int64_t          cb_pending;
    int64_t          cb_timed;
    int64_t          cb_timer;
    int64_t          cb_timer_at;
};

/* ===== API ===== */

ray_poll_t*     ray_poll_create(void);
/* True when the loop has nothing to wait for: no registered selector and
 * no pending timer.  ray_poll_run returns instead of blocking forever. */
bool            ray_poll_idle(ray_poll_t* poll);
/* Run bounded passes until no timer is pending and no request sent with a
 * callback waits for its reply (or the loop was told to exit).  Serves
 * whatever selectors exist meanwhile, but does not stay for them: a
 * script's lingering client handle must not keep the process alive once
 * its timers and requests are done. */
void            ray_poll_drain_timers(ray_poll_t* poll);
void            ray_poll_destroy(ray_poll_t* poll);
/* Close every connection and listener, running the close hooks, and drop
 * the timers and multicast state; the poll itself stays.  ray_poll_destroy,
 * and ray_runtime_destroy of a poll still attached. */
void            ray_poll_empty(ray_poll_t* poll);
/* The runtime no longer holds poll, if it did: the end of ray_poll_destroy. */
void            ray_poll_detach(const ray_poll_t* poll);
void            ray_poll_set_restricted(ray_poll_t* poll, bool restricted);
void            ray_poll_auth_set(ray_poll_t* poll, const char* password, bool restricted);
bool            ray_poll_auth_check(const ray_poll_t* poll, const uint8_t* credentials, size_t len);
/* Whether a login is asked for: a password is set (or one too long to
 * match, which refuses every login). */
bool            ray_poll_auth_required(const ray_poll_t* poll);
bool            ray_poll_auth_restricted(const ray_poll_t* poll);
int64_t         ray_poll_register(ray_poll_t* poll, ray_poll_reg_t* reg);
void            ray_poll_deregister(ray_poll_t* poll, int64_t id);
int64_t         ray_poll_run(ray_poll_t* poll);
int64_t         ray_poll_run_for(ray_poll_t* poll, int timeout_ms);
void            ray_poll_exit(ray_poll_t* poll, int64_t code);
/* The start and the end of every backend's deregister: the selector, marked
 * closing, or NULL when there is none or it is closing already; and its slot
 * emptied and its memory released. */
ray_selector_t* ray_poll_close_begin(ray_poll_t* poll, int64_t id);
void            ray_poll_close_end(ray_poll_t* poll, ray_selector_t* sel);
/* The selector an event of this round is for, or NULL: one registered since
 * the wait returned may have the id of one closed since. */
ray_selector_t* ray_poll_event_sel(ray_poll_t* poll, uint64_t id);
ray_selector_t* ray_poll_get(ray_poll_t* poll, int64_t id);
/* ray_poll_get for an id kept while other code ran (an evaluation, a hook):
 * NULL also when the id has gone to another selector since. */
ray_selector_t* ray_poll_still(ray_poll_t* poll, int64_t id, uint64_t serial);
uint64_t        ray_poll_next_serial(void);

ray_poll_buf_t* ray_poll_buf_new(int64_t size);
void            ray_poll_buf_free(ray_poll_buf_t* buf);
/* Whether `buf`, queued on `sel`, is its timed node (tx.timed) and its
 * deadline has come: the queue stops at it. */
bool            ray_poll_tx_expired(const ray_selector_t* sel, const ray_poll_buf_t* buf);
void            ray_poll_rx_request(ray_poll_t* poll, ray_selector_t* sel,
                                    int64_t size);
ray_poll_frame_t* ray_poll_frame_new(int64_t size);          /* rc = 1 */
void              ray_poll_frame_retain(ray_poll_frame_t* f);
void              ray_poll_frame_release(ray_poll_frame_t* f);
ray_poll_buf_t*   ray_poll_buf_from_frame(ray_poll_frame_t* f); /* node holding a new ref */
void            ray_poll_tx_request(ray_poll_t* poll, ray_selector_t* sel);
void            ray_poll_tx_cancel(ray_poll_t* poll, ray_selector_t* sel);
/* Stop (paused) or resume reading the selector: sets `rx_paused` and
 * tells the backend.  Bytes the peer sends meanwhile wait in its socket. */
void            ray_poll_rx_pause(ray_poll_t* poll, ray_selector_t* sel, bool paused);
/* A hangup reported for `sel`: true when it ends nothing because reads are
 * paused (a deferred reply is outstanding) and `fault` -- the backend's
 * reset or socket-error indication -- is clear, i.e. the peer only
 * half-closed and may still read its reply.  Shared by the epoll and kqueue
 * backends so the rule is one, and testable on any host. */
bool            ray_poll_hangup_spared(const ray_selector_t* sel, bool fault);
int             ray_poll_tx_flush(ray_poll_t* poll, ray_selector_t* sel);
/* Unlink and free the head of the transmit queue (which must not be
 * empty); whatever of it was not written leaves the queue's totals with it. */
void            ray_poll_tx_pop(ray_selector_t* sel);

/* ===== Transports ===== */

/* Move `sel` to `xport`: registers a RAY_SEL_XPORT selector on its
 * event_fd and routes the connection's bytes through it from now on.  The
 * transport is owned by the selector on success; on failure (-1) the
 * caller still owns it. */
int             ray_poll_xport_attach(ray_poll_t* poll, ray_selector_t* sel,
                                      ray_xport_t* xport);
/* The connection's byte stream, wherever it is: its transport once it
 * has one (for reading, once `rx_on_sock` is clear), else its socket
 * through recv_fn/send_fn.  Same contract as the
 * io callbacks: bytes moved, 0 for EOF (recv) or nothing taken (send with
 * errno EAGAIN), -1 with errno (EAGAIN when nothing is there yet). */
int64_t         ray_poll_sel_recv(ray_selector_t* sel, uint8_t* buf, int64_t len);
int64_t         ray_poll_sel_send(ray_selector_t* sel, const uint8_t* buf, int64_t len);
/* Connections take turns: one gets this many receive phases (a message is
 * two, its header and its body) before the others are looked at.  A phase
 * is counted per completed read_fn, not per recv call.  The rest waits in its
 * socket, whose event is raised again (no backend is edge-triggered), or in
 * its ring, which the loop looks into before it waits. */
#define RAY_POLL_RX_TURN 128
/* Fill the selector's rx buffer and run its read_fn for every phase it
 * completes, until the stream has nothing more right now.  Returns 0 then,
 * 1 when its turn was over first (the rest is served on the next round), or
 * -1 when the selector was deregistered (peer gone, protocol error).
 * The one rx pump: the poll backends and the sync-send wait share it. */
int             ray_poll_serve_rx(ray_poll_t* poll, int64_t id);
/* The same, for a read that shares the connection's turn with the loop's in
 * this pass (the deadline timer of .ipc.send.cb): it runs only the phases
 * the pass has not given it yet (rx_used), and returns 1 at once, with
 * nothing read, when the pass gave it a whole turn. */
int             ray_poll_serve_rx_left(ray_poll_t* poll, int64_t id);
/* Reads on the connections whose last turn was cut, in turns, until each has
 * been found empty once: what a run without a wait, and one that ends
 * (ray_poll_exit), still owe them.  Takes up no other connection's input, so
 * it ends when theirs does. */
void            ray_poll_finish_turns(ray_poll_t* poll);
/* Write what the queue holds and the stream takes; -1 when the selector
 * was deregistered on a write error. */
int             ray_poll_serve_tx(ray_poll_t* poll, int64_t id);
/* For the backends' deregister: tears the transport down with its
 * connection (no-op without one). */
void            ray_poll_xport_detach(ray_poll_t* poll, ray_selector_t* sel);

#endif /* RAY_POLL_H */
