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

#include "core/poll.h"
#include "core/mcast.h"
#include "core/runtime.h"   /* ray_runtime_get_poll */
#include "core/sock.h"
#include "core/timer.h"
#include "core/platform.h"   /* ray_secure_zero */
#include "mem/sys.h"
#include <errno.h>
#include <string.h>

/* ===== Shared (platform-independent) poll helpers ===== */

void ray_poll_exit(ray_poll_t* poll, int64_t code)
{
    if (poll) poll->code = code;
}

int ray_poll_listener_port(ray_poll_t* poll, int64_t id)
{
    ray_selector_t* sel = ray_poll_get(poll, id);
    if (!sel || sel->closing || sel->type != RAY_SEL_SOCKET || !sel->listener) return -1;
    return ray_sock_listen_name((ray_sock_t)sel->fd, NULL, 0);
}

void ray_poll_listener_close(ray_poll_t* poll, int64_t id)
{
    /* The accepted connections are selectors of their own: closing the
     * listening socket leaves them as they are. */
    if (ray_poll_listener_port(poll, id) >= 0) ray_poll_deregister(poll, id);
}

void ray_poll_set_restricted(ray_poll_t* poll, bool restricted)
{
    if (poll) poll->restricted = restricted;
}

/* A password into `secret` (zeroed first), or none for NULL; one past
 * RAY_POLL_PASSWORD_MAX can never be sent, and a prefix must not stand in
 * for it: *unmatchable is set, authentication stays required and nothing
 * matches. */
static void auth_store(char secret[256], bool* unmatchable, const char* password)
{
    memset(secret, 0, 256);
    *unmatchable = false;
    if (!password) return;
    size_t n = strlen(password);
    if (n > RAY_POLL_PASSWORD_MAX) *unmatchable = true;
    else memcpy(secret, password, n);
}

/* A poll has one optional password and an evaluation role. Native IPC and
 * embedders with another wire protocol must use this same verifier rather
 * than grow subtly different password rules. */
void ray_poll_auth_set(ray_poll_t* poll, const char* password, bool restricted)
{
    if (!poll) return;
    auth_store(poll->auth_secret, &poll->auth_unmatchable, password);
    poll->restricted = restricted;
}

/* Credentials are "user:password" (or a bare password), with no terminating
 * NUL included. Compare a fixed-size zero-padded buffer, as the native path
 * has always done, and the two lengths with it: no password-length-dependent
 * timing or secret output, and only the exact password matches. */
static bool auth_match(const char secret[256], bool unmatchable,
                       const uint8_t* credentials, size_t len)
{
    if (unmatchable) return false;
    if (secret[0] == '\0') return true;
    if (!credentials || len == 0) return false;
    const uint8_t* colon = memchr(credentials, ':', len);
    const uint8_t* password = colon ? colon + 1 : credentials;
    size_t n = len - (size_t)(password - credentials);
    if (n && password[n - 1] == '\0') n--;
    /* Compared whole: one longer than any secret can be never matches
     * (the bound is public, so refusing it early tells nothing). */
    if (n > RAY_POLL_PASSWORD_MAX) return false;
    uint8_t supplied[256] = {0};
    memcpy(supplied, password, n);
    const volatile uint8_t* a = supplied;
    const volatile uint8_t* b = (const volatile uint8_t*)secret;
    /* Over the whole fixed buffer, the bytes and the lengths both: a
     * password with NULs after the secret's bytes (zero padding alone
     * would match them) has another length and is refused.  The secret's
     * length is found by the same walk, with no early exit and no branch
     * on its bytes, so the time is the same whatever either holds. */
    uint8_t different = 0;
    size_t  secret_len = 0;
    uint8_t ended = 0;
    for (size_t i = 0; i < sizeof supplied; i++) {
        different |= a[i] ^ b[i];
        ended |= (uint8_t)(b[i] == 0);
        secret_len += (size_t)(1 - ended);
    }
    size_t dl = n ^ secret_len;
    different |= (uint8_t)(dl != 0);
    ray_wipe_secret("supplied", supplied, sizeof supplied);
    return different == 0;
}

bool ray_poll_auth_check(const ray_poll_t* poll, const uint8_t* credentials, size_t len)
{
    if (!poll) return true;
    return auth_match(poll->auth_secret, poll->auth_unmatchable, credentials, len);
}

bool ray_poll_auth_required(const ray_poll_t* poll)
{
    return poll && (poll->auth_secret[0] != '\0' || poll->auth_unmatchable);
}

bool ray_poll_auth_restricted(const ray_poll_t* poll)
{
    return poll && poll->restricted;
}

/* ===== Per-listener authentication ===== */

void ray_poll_auth_release(ray_poll_auth_t* a)
{
    if (!a || --a->rc > 0) return;
    ray_wipe_secret("listener auth_secret", a->secret, sizeof a->secret);
    ray_sys_free(a);
}

bool ray_poll_auth_obj_required(const ray_poll_auth_t* a)
{
    return a->secret[0] != '\0' || a->unmatchable;
}

bool ray_poll_auth_obj_check(const ray_poll_auth_t* a, const uint8_t* credentials, size_t len)
{
    return auth_match(a->secret, a->unmatchable, credentials, len);
}

ray_poll_auth_t* ray_poll_auth_for_accept(const ray_selector_t* listener, bool* refuse)
{
    *refuse = listener && listener->auth_refuse;
    if (!listener || !listener->auth) return NULL;
    listener->auth->rc++;
    return listener->auth;
}

/* The listener `id` names, as ray_poll_listener_port finds it: a TCP
 * listener of poll that is not being closed and carries the listener mark
 * ray_ipc_listen_at sets (rayforce.h offers no other way to set it). */
static ray_selector_t* listener_sel(const ray_poll_t* poll, int64_t id)
{
    ray_selector_t* sel = ray_poll_get((ray_poll_t*)poll, id);
    if (!sel || sel->closing || sel->type != RAY_SEL_SOCKET || !sel->listener) return NULL;
    return sel;
}

ray_err_t ray_poll_listener_auth_set(ray_poll_t* poll, int64_t listener_id,
                                     const char* password, bool restricted)
{
    ray_selector_t* sel = listener_sel(poll, listener_id);
    if (!sel) return RAY_ERR_DOMAIN;
    ray_poll_auth_t* a = (ray_poll_auth_t*)ray_sys_alloc(sizeof *a);
    if (!a) {
        /* The setting asked for is not in force, and the one before may be
         * weaker: refuse every login on this listener instead. */
        ray_poll_auth_release(sel->auth);
        sel->auth = NULL;
        sel->auth_refuse = true;
        return RAY_ERR_OOM;
    }
    a->rc = 1;
    a->restricted = restricted;
    auth_store(a->secret, &a->unmatchable, password);
    /* Connections accepted before keep the reference they took. */
    ray_poll_auth_release(sel->auth);
    sel->auth = a;
    sel->auth_refuse = false;
    return a->unmatchable ? RAY_ERR_LIMIT : RAY_OK;
}

bool ray_poll_listener_auth_required(const ray_poll_t* poll, int64_t listener_id)
{
    const ray_selector_t* sel = listener_sel(poll, listener_id);
    if (!sel) return true;                  /* no such listener: fails closed */
    if (sel->auth_refuse) return true;
    if (sel->auth) return ray_poll_auth_obj_required(sel->auth);
    return ray_poll_auth_required(poll);
}

bool ray_poll_listener_auth_check(const ray_poll_t* poll, int64_t listener_id,
                                  const uint8_t* credentials, size_t len)
{
    const ray_selector_t* sel = listener_sel(poll, listener_id);
    if (!sel) return false;                 /* no such listener: fails closed */
    if (sel->auth_refuse) return false;
    if (sel->auth) return ray_poll_auth_obj_check(sel->auth, credentials, len);
    return ray_poll_auth_check(poll, credentials, len);
}

bool ray_poll_listener_restricted(const ray_poll_t* poll, int64_t listener_id)
{
    const ray_selector_t* sel = listener_sel(poll, listener_id);
    if (!sel) return true;                  /* no such listener: fails closed */
    if (sel->auth_refuse) return true;
    if (sel->auth) return sel->auth->restricted;
    return ray_poll_auth_restricted(poll);
}

ray_selector_t* ray_poll_get(ray_poll_t* poll, int64_t id)
{
    /* the whole id: its low 32 bits alone pass for a handle of 2^32 + 1 */
    if (!poll || id < 0 || id >= (int64_t)poll->n_sels)
        return NULL;
    ray_selector_t* sel = poll->sels[id];
    return sel && !sel->gone ? sel : NULL;
}

ray_selector_t* ray_poll_still(ray_poll_t* poll, int64_t id, uint64_t serial)
{
    ray_selector_t* sel = ray_poll_get(poll, id);
    return sel && sel->serial == serial ? sel : NULL;
}

bool ray_poll_hangup_spared(const ray_selector_t* sel, bool fault)
{
    return sel && sel->rx_paused && !fault;
}

uint64_t ray_poll_next_serial(void)
{
    static _Atomic uint64_t last;
    return ++last;
}

ray_selector_t* ray_poll_event_sel(ray_poll_t* poll, uint64_t id)
{
    ray_selector_t* sel = id < poll->n_sels ? poll->sels[id] : NULL;
    return sel && !sel->closing && sel->round != poll->round ? sel : NULL;
}

ray_selector_t* ray_poll_close_begin(ray_poll_t* poll, int64_t id)
{
    if (!poll || id < 0 || id >= (int64_t)poll->n_sels) return NULL;
    ray_selector_t* sel = poll->sels[id];
    if (!sel) return NULL;
    if (sel->closing) { sel->gone = true; return NULL; }
    sel->closing = true;
    return sel;
}

void ray_poll_close_end(ray_poll_t* poll, ray_selector_t* sel)
{
    poll->sels[sel->id] = NULL;
    if (poll->n_live > 0) poll->n_live--;
    if (sel->rx.buf) ray_poll_buf_free(sel->rx.buf);
    ray_poll_buf_free(sel->tx.buf);
    ray_poll_auth_release(sel->auth);
    ray_sys_free(sel);
}

bool ray_poll_idle(ray_poll_t* poll)
{
    if (!poll) return true;
    if (poll->n_live > 0) return false;
    if (!poll->timers) return true;
    return ray_timers_next_deadline_ms((ray_timers_t*)poll->timers) == INT64_MAX;
}

void ray_poll_empty(ray_poll_t* poll)
{
    if (!poll) return;
    /* A close hook may open connections: the first pass closes what was
     * there, the second the rest, with the hooks off. */
    poll->round++;
    bool was = poll->emptying;
    poll->emptying = true;
    for (int pass = 0; pass < 2; pass++) {
        poll->hooks_off = pass > 0;
        uint32_t n = poll->n_sels;
        for (uint32_t i = 0; i < n; i++)
            if (pass > 0 || ray_poll_event_sel(poll, i)) {
                if (poll->sels[i]) poll->sels[i]->by_us = true;
                ray_poll_deregister(poll, i);
            }
    }
    poll->hooks_off = false;
    poll->emptying = was;
    ray_timers_destroy((ray_timers_t*)poll->timers);
    poll->timers = NULL;
    poll->cb_timer = 0;   /* its id went with the heap */
    ray_mcast_destroy((ray_mcast_t*)poll->mcast);
    poll->mcast = NULL;
}

void ray_poll_detach(const ray_poll_t* poll)
{
    if (ray_runtime_get_poll() == (const void*)poll) ray_runtime_set_poll(NULL);
}

void ray_poll_drain_timers(ray_poll_t* poll)
{
    if (!poll) return;
    while (poll->code < 0 &&
           (poll->cb_pending > 0 ||
            (poll->timers &&
             ray_timers_next_deadline_ms((ray_timers_t*)poll->timers) != INT64_MAX))) {
        /* One bounded pass: wakes for the next deadline (the loop trims
         * the wait to it) or for any selector event, fires what is due. */
        if (ray_poll_run_for(poll, 1000) < 0) break;
    }
    ray_poll_finish_turns(poll);   /* no pass follows to read the rest */
}

ray_poll_buf_t* ray_poll_buf_new(int64_t size)
{
    ray_poll_buf_t* buf = (ray_poll_buf_t*)ray_alloc_raw(
        sizeof(ray_poll_buf_t) + (size_t)size);
    if (!buf) return NULL;
    buf->next   = NULL;
    buf->size   = size;
    buf->offset = 0;
    buf->data   = buf->storage;
    buf->frame  = NULL;
    return buf;
}

bool ray_poll_tx_expired(const ray_selector_t* sel, const ray_poll_buf_t* buf)
{
    return buf == sel->tx.timed && ray_time_now_ms() >= sel->tx.timed_until;
}

void ray_poll_buf_free(ray_poll_buf_t* buf)
{
    while (buf) {
        ray_poll_buf_t* next = buf->next;
        if (buf->frame) ray_poll_frame_release(buf->frame);
        ray_free_raw(buf);
        buf = next;
    }
}

ray_poll_frame_t* ray_poll_frame_new(int64_t size)
{
    ray_poll_frame_t* f = (ray_poll_frame_t*)ray_alloc_raw(
        sizeof(ray_poll_frame_t) + (size_t)size);
    if (!f) return NULL;
    f->rc   = 1;
    f->size = size;
    return f;
}

void ray_poll_frame_retain(ray_poll_frame_t* f)
{
    if (f) f->rc++;
}

void ray_poll_frame_release(ray_poll_frame_t* f)
{
    if (f && --f->rc == 0) ray_free_raw(f);
}

ray_poll_buf_t* ray_poll_buf_from_frame(ray_poll_frame_t* f)
{
    if (!f) return NULL;
    ray_poll_buf_t* buf = (ray_poll_buf_t*)ray_alloc_raw(sizeof(ray_poll_buf_t));
    if (!buf) return NULL;
    buf->next   = NULL;
    buf->size   = f->size;
    buf->offset = 0;
    buf->data   = f->data;
    buf->frame  = f;
    ray_poll_frame_retain(f);
    return buf;
}

void ray_poll_rx_request(ray_poll_t* poll, ray_selector_t* sel, int64_t size)
{
    (void)poll;
    if (sel->rx.buf) {
        /* Reuse if large enough, otherwise reallocate */
        if (sel->rx.buf->size >= size) {
            sel->rx.buf->offset = 0;
            sel->rx.buf->size   = size;
            return;
        }
        ray_poll_buf_free(sel->rx.buf);
    }
    sel->rx.buf = ray_poll_buf_new(size);
}

/* ===== The connection's byte stream: transport or socket ===== */

int64_t ray_poll_sel_recv(ray_selector_t* sel, uint8_t* buf, int64_t len)
{
    if (sel->xport && !sel->rx_on_sock) {
        int64_t n = sel->xport->ops->read(sel->xport, buf, len);
        if (n < 0) { errno = ECONNRESET; return -1; }
        if (n == 0) { errno = EAGAIN; return -1; }
        return n;
    }
    if (!sel->rx.recv_fn) { errno = EAGAIN; return -1; }
    return sel->rx.recv_fn(sel->fd, buf, len);
}

int64_t ray_poll_sel_send(ray_selector_t* sel, const uint8_t* buf, int64_t len)
{
    if (sel->tx_cut) { errno = EPIPE; return -1; }
    if (sel->xport) {
        int64_t n = sel->xport->ops->write(sel->xport, buf, len, false);
        if (n < 0) { sel->tx_cut = true; errno = EPIPE; return -1; }
        if (n == 0) { errno = EAGAIN; return -1; }
        return n;
    }
    if (!sel->tx.send_fn) { errno = EPIPE; return -1; }
    int64_t n = sel->tx.send_fn(sel->fd, (uint8_t*)buf, len);
    if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) sel->tx_cut = true;
    if (n < 0 && (errno == EPIPE || errno == ECONNRESET)) sel->peer_gone = true;
    return n;
}

static void sel_fail(ray_poll_t* poll, ray_selector_t* sel)
{
    if (sel->error_fn) sel->error_fn(poll, sel);
    else ray_poll_deregister(poll, sel->id);
}

/* The receive phases `sel` has had in this pass of the loop. */
static int64_t rx_used_now(ray_poll_t* poll, ray_selector_t* sel)
{
    if (sel->rx_round != poll->round) {
        sel->rx_round = poll->round;
        sel->rx_used  = 0;
    }
    return sel->rx_used;
}

/* ray_poll_serve_rx with a turn of `limit` phases. */
static int serve_rx(ray_poll_t* poll, int64_t id, int64_t limit)
{
    /* Loop: read data → call read_fn → if state advanced, read more.
     * Handles multi-phase protocols (handshake → header → payload)
     * arriving in a single wakeup. */
    ray_selector_t* sel = ray_poll_get(poll, id);
    if (!sel) return -1;
    const uint64_t serial = sel->serial;
    (void)rx_used_now(poll, sel);
    sel->rx_cut = false;
    for (int64_t turn = 0;; turn++) {
        /* Paused (a deferred reply is outstanding, ray_poll_rx_pause): its
         * next frame waits in the socket until the owner resumes it. */
        if (sel->rx_paused) return 0;
        if (turn >= limit) {
            sel->rx_cut = true;
            return 1;
        }
        if (sel->rx.buf && (sel->rx.recv_fn || sel->xport)) {
            while (sel->rx.buf->offset < sel->rx.buf->size) {
                int64_t nr = ray_poll_sel_recv(sel,
                                               sel->rx.buf->data + sel->rx.buf->offset,
                                               sel->rx.buf->size - sel->rx.buf->offset);
                if (nr <= 0) {
                    if (nr < 0 && errno == EINTR) continue;
                    if (nr < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                        break;
                    /* Error or peer closed mid-read */
                    sel_fail(poll, sel);
                    return -1;
                }
                sel->rx.buf->offset += nr;
            }
        }

        /* Not enough data for the current phase */
        if (sel->rx.buf && sel->rx.buf->offset < sel->rx.buf->size)
            return 0;

        /* Call read_fn — may advance state and request a new buffer */
        if (!sel->rx.read_fn) return 0;
        sel->rx_used++;   /* rx_round is this pass: set above, and a pass ends in no read_fn */
        ray_t* obj = sel->rx.read_fn(poll, sel);

        /* Re-validate: read_fn may have deregistered this selector */
        sel = ray_poll_still(poll, id, serial);
        if (!sel) return -1;

        if (obj && sel->data_fn)
            sel->data_fn(poll, sel, obj);

        /* If data_fn deregistered the selector, stop */
        sel = ray_poll_still(poll, id, serial);
        if (!sel) return -1;

        /* No rx buffer (state machine done or not set): stop */
        if (!sel->rx.buf) return 0;
        /* The buffer already holds enough for the next phase: loop; else
         * try reading more (may EAGAIN → done for now). */
    }
}

int ray_poll_serve_rx(ray_poll_t* poll, int64_t id)
{
    return serve_rx(poll, id, RAY_POLL_RX_TURN);
}

int ray_poll_serve_rx_left(ray_poll_t* poll, int64_t id)
{
    ray_selector_t* sel = ray_poll_get(poll, id);
    if (!sel) return -1;
    int64_t left = RAY_POLL_RX_TURN - rx_used_now(poll, sel);
    if (left <= 0) {
        sel->rx_cut = true;
        return 1;
    }
    return serve_rx(poll, id, left);
}

void ray_poll_finish_turns(ray_poll_t* poll)
{
    for (bool more = true; more;) {
        more = false;
        for (uint32_t i = 0; i < poll->n_sels; i++) {
            ray_selector_t* sel = poll->sels[i];
            if (sel && sel->rx_cut && !sel->closing && ray_poll_serve_rx(poll, (int64_t)i) > 0) more = true;
        }
    }
}

int ray_poll_serve_tx(ray_poll_t* poll, int64_t id)
{
    ray_selector_t* sel = ray_poll_get(poll, id);
    if (!sel) return -1;
    if (ray_poll_tx_flush(poll, sel) < 0) {
        sel = ray_poll_get(poll, id);
        if (sel) sel_fail(poll, sel);
        return -1;
    }
    return 0;
}

/* The event_fd of a transport became readable: bytes landed or ring
 * space came back.  Serve the connection it belongs to both ways. */
static ray_t* xport_wake(ray_poll_t* poll, ray_selector_t* sel)
{
    int64_t id = (int64_t)(intptr_t)sel->data;
    ray_selector_t* conn = ray_poll_get(poll, id);
    if (!conn || !conn->xport) return NULL;
    conn->xport->ops->woke(conn->xport);
    if (conn->tx.buf && ray_poll_serve_tx(poll, id) < 0) return NULL;
    ray_poll_serve_rx(poll, id);
    return NULL;
}

int ray_poll_xport_attach(ray_poll_t* poll, ray_selector_t* sel, ray_xport_t* xport)
{
    if (!poll || !sel || !xport || sel->xport) return -1;
    ray_poll_reg_t reg = {0};
    reg.fd      = xport->event_fd;
    reg.type    = RAY_SEL_XPORT;
    reg.read_fn = xport_wake;
    reg.data    = (void*)(intptr_t)sel->id;
    int64_t id = ray_poll_register(poll, &reg);
    if (id < 0) return -1;
    sel->xport      = xport;
    sel->xport_id   = id;
    sel->xport_serial = poll->sels[id]->serial;
    sel->rx_on_sock = false;
    poll->n_xport++;
    /* The socket's write readiness means nothing now: room is announced
     * through event_fd.  Re-derive its interest set (drops EPOLLOUT). */
    ray_poll_tx_cancel(poll, sel);
    return 0;
}

/* Called by the connection's close_fn once its hook has run: the transport
 * and its wake selector go with the connection. */
void ray_poll_xport_detach(ray_poll_t* poll, ray_selector_t* sel)
{
    if (!sel->xport) return;
    ray_xport_t* x = sel->xport;
    sel->xport = NULL;
    if (poll->n_xport > 0) poll->n_xport--;
    if (ray_poll_still(poll, sel->xport_id, sel->xport_serial)) ray_poll_deregister(poll, sel->xport_id);
    x->ops->destroy(x);
}

int ray_poll_tx_flush(ray_poll_t* poll, ray_selector_t* sel)
{
    if (!poll || !sel || (!sel->tx.send_fn && !sel->xport)) return -1;

    const int64_t before = sel->tx.queued_bytes;
    while (sel->tx.buf) {
        ray_poll_buf_t* buf = sel->tx.buf;
        /* a frame past its deadline is where the queue stops, as at a full
         * socket, before it or between two short writes of it: its owner's
         * timer, due too, ends the connection */
        bool stop = false;
        while (buf->offset < buf->size) {
            if (ray_poll_tx_expired(sel, buf)) { stop = true; break; }
            int64_t nw = ray_poll_sel_send(sel,
                buf->data + buf->offset,
                buf->size - buf->offset);
            if (nw < 0) {
                if (errno == EINTR) continue;
                if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
                stop = true;
                break;
            }
            if (nw == 0) return -1;
            buf->offset += nw;
            sel->tx.queued_bytes -= nw;
        }
        if (stop) {
            if (sel->tx_room_fn && sel->tx.queued_bytes < before) sel->tx_room_fn(poll, sel);
            return 0;
        }

        ray_poll_tx_pop(sel);
    }

    ray_poll_tx_cancel(poll, sel);
    if (sel->tx_room_fn) sel->tx_room_fn(poll, sel);
    return 1;
}

void ray_poll_tx_pop(ray_selector_t* sel)
{
    ray_poll_buf_t* buf = sel->tx.buf;
    sel->tx.buf = buf->next;
    if (buf == sel->tx.timed) sel->tx.timed = NULL;
    sel->tx.queued_bytes -= buf->size - buf->offset;
    sel->tx.queued_frames--;
    buf->next = NULL;
    ray_poll_buf_free(buf);
}
