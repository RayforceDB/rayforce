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

#if defined(__APPLE__)

#include "core/poll.h"
#include "core/mcast.h"
#include "core/timer.h"
#include "mem/sys.h"
#include "mem/heap.h"   /* idle decay: bound the wait, sweep after wakeup */
#include <sys/event.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <string.h>

#define RAY_POLL_MAX_EVENTS 64
#define RAY_POLL_INITIAL_CAP 16

static void kqueue_set_write(ray_poll_t* poll, ray_selector_t* sel, int flags)
{
    if (!poll || !sel) return;
    struct kevent kev;
    EV_SET(&kev, (uintptr_t)sel->fd, EVFILT_WRITE, flags, 0, 0,
           (void*)(uintptr_t)sel->id);
    kevent((int)poll->fd, &kev, 1, NULL, 0, NULL);
}

ray_poll_t* ray_poll_create(void)
{
    int fd = kqueue();
    if (fd < 0) return NULL;

    ray_poll_t* poll = (ray_poll_t*)ray_sys_alloc(sizeof(ray_poll_t));
    if (!poll) { close(fd); return NULL; }

    memset(poll, 0, sizeof(*poll));
    poll->fd      = fd;
    poll->code    = -1;
    poll->sel_cap = RAY_POLL_INITIAL_CAP;
    poll->sels    = (ray_selector_t**)ray_sys_alloc(
                        poll->sel_cap * sizeof(ray_selector_t*));
    if (!poll->sels) {
        close(fd);
        ray_sys_free(poll);
        return NULL;
    }
    memset(poll->sels, 0, poll->sel_cap * sizeof(ray_selector_t*));
    return poll;
}

void ray_poll_destroy(ray_poll_t* poll)
{
    if (!poll) return;
    ray_poll_empty(poll);
    if (poll->sels) ray_sys_free(poll->sels);
    close((int)poll->fd);
    ray_poll_detach(poll);
    ray_wipe_secret("auth_secret", poll->auth_secret, sizeof poll->auth_secret);
    ray_sys_free(poll);
}

void ray_poll_tx_request(ray_poll_t* poll, ray_selector_t* sel)
{
    kqueue_set_write(poll, sel, EV_ADD | EV_ENABLE);
}

void ray_poll_tx_cancel(ray_poll_t* poll, ray_selector_t* sel)
{
    kqueue_set_write(poll, sel, EV_DELETE);
}

/* The read filter is disabled, not deleted, while paused: nothing of the
 * socket is reported meanwhile (no spin on a level-triggered EOF), and a FIN
 * or reset that comes after the pause is noticed on resume -- at the reply
 * or at the deferral's deadline.  One reported in the same event as the
 * request that paused it is sorted in ray_poll_run_for. */
void ray_poll_rx_pause(ray_poll_t* poll, ray_selector_t* sel, bool paused)
{
    if (!poll || !sel || sel->rx_paused == paused) return;
    sel->rx_paused = paused;
    struct kevent kev;
    EV_SET(&kev, (uintptr_t)sel->fd, EVFILT_READ, paused ? EV_DISABLE : EV_ENABLE, 0, 0,
           (void*)(uintptr_t)sel->id);
    kevent((int)poll->fd, &kev, 1, NULL, 0, NULL);
}

int64_t ray_poll_register(ray_poll_t* poll, ray_poll_reg_t* reg)
{
    if (!poll || !reg) return -1;

    /* Find free slot or grow */
    int64_t id = -1;
    for (uint32_t i = 0; i < poll->n_sels; i++) {
        if (!poll->sels[i]) { id = (int64_t)i; break; }
    }
    if (id < 0) {
        if (poll->n_sels >= poll->sel_cap) {
            uint32_t new_cap = poll->sel_cap * 2;
            ray_selector_t** ns = (ray_selector_t**)ray_sys_alloc(
                new_cap * sizeof(ray_selector_t*));
            if (!ns) return -1;
            memcpy(ns, poll->sels, poll->n_sels * sizeof(ray_selector_t*));
            memset(ns + poll->n_sels, 0,
                   (new_cap - poll->n_sels) * sizeof(ray_selector_t*));
            ray_sys_free(poll->sels);
            poll->sels    = ns;
            poll->sel_cap = new_cap;
        }
        id = (int64_t)poll->n_sels;
        poll->n_sels++;
    }

    ray_selector_t* sel = (ray_selector_t*)ray_sys_alloc(sizeof(ray_selector_t));
    if (!sel) return -1;
    memset(sel, 0, sizeof(*sel));

    sel->fd       = reg->fd;
    sel->id       = id;
    sel->round    = poll->round;
    sel->serial   = ray_poll_next_serial();
    sel->type     = reg->type;
    sel->data     = reg->data;
    sel->open_fn  = reg->open_fn;
    sel->close_fn = reg->close_fn;
    sel->error_fn = reg->error_fn;
    sel->data_fn  = reg->data_fn;
    sel->rx.recv_fn = reg->recv_fn;
    sel->rx.read_fn = reg->read_fn;
    sel->tx.send_fn = reg->send_fn;

    poll->sels[id] = sel;

    /* Register with kqueue */
    struct kevent kev;
    EV_SET(&kev, (uintptr_t)reg->fd, EVFILT_READ, EV_ADD, 0, 0,
           (void*)(uintptr_t)id);

    if (kevent((int)poll->fd, &kev, 1, NULL, 0, NULL) < 0) {
        poll->sels[id] = NULL;
        ray_sys_free(sel);
        return -1;
    }

    poll->n_live++;
    if (sel->open_fn) sel->open_fn(poll, sel);
    return id;
}

void ray_poll_deregister(ray_poll_t* poll, int64_t id)
{
    ray_selector_t* sel = ray_poll_close_begin(poll, id);
    if (!sel) return;

    struct kevent kev;
    EV_SET(&kev, (uintptr_t)sel->fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    kevent((int)poll->fd, &kev, 1, NULL, 0, NULL);
    EV_SET(&kev, (uintptr_t)sel->fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
    kevent((int)poll->fd, &kev, 1, NULL, 0, NULL);

    if (sel->close_fn) sel->close_fn(poll, sel);
    ray_poll_close_end(poll, sel);
}

int64_t ray_poll_run_for(ray_poll_t* poll, int timeout_ms)
{
    if (!poll) return -1;

    struct kevent events[RAY_POLL_MAX_EVENTS];
    bool bounded = timeout_ms >= 0;
    int64_t end_ms = bounded ? ray_time_now_ms() + timeout_ms : INT64_MAX;

    while (poll->code < 0) {
        int64_t wait_ms = -1;
        if (bounded) {
            int64_t remaining = end_ms - ray_time_now_ms();
            if (remaining < 0) remaining = 0;
            wait_ms = remaining;
        }

        /* Nothing registered and nothing scheduled: an unbounded loop
         * would block here forever.  Return instead, so a process that
         * stayed only for its timers can end once they are spent. */
        if (!bounded && ray_poll_idle(poll)) return 0;

        if (poll->timers) {
            int64_t deadline = ray_timers_next_deadline_ms(
                (ray_timers_t*)poll->timers);
            if (deadline != INT64_MAX) {
                int64_t now = ray_time_now_ms();
                int64_t delta = deadline - now;
                if (delta < 0) delta = 0;
                if (wait_ms < 0 || delta < wait_ms)
                    wait_ms = delta;
            }
        }

        /* A process waiting here is a process doing nothing, and this is the
         * only moment it gets to notice.  Bound the wait by the allocator's
         * pending decay exactly as a timer would; once the decay has run
         * there is nothing pending and the wait goes back to indefinite.
         *
         * Only when the loop is unbounded.  ray_poll_run_for carries the
         * caller's own deadline and runs a single pass, so shortening its
         * wait here returns from it early with nothing done — a timer the
         * caller was waiting on would not have fired yet. */
        if (!bounded) {
            int64_t decay = ray_heap_decay_due_ms();
            if (decay >= 0 && (wait_ms < 0 || decay < wait_ms))
                wait_ms = decay;
        }

        struct timespec  ts;
        struct timespec* timeout = NULL;
        if (wait_ms >= 0) {
            ts.tv_sec  = (time_t)(wait_ms / 1000);
            ts.tv_nsec = (long)((wait_ms % 1000) * 1000000L);
            timeout = &ts;
        }

        int n = kevent((int)poll->fd, NULL, 0, events,
                       RAY_POLL_MAX_EVENTS, timeout);
        poll->round++;
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }

        for (int i = 0; i < n; i++) {
            uint64_t eid = (uint64_t)(uintptr_t)events[i].udata;
            ray_selector_t* sel = ray_poll_event_sel(poll, eid);
            if (!sel) continue;

            /* EV_ERROR without data — fatal, skip directly */
            if ((events[i].flags & EV_ERROR) && events[i].filter != EVFILT_READ) {
                if (sel->error_fn)
                    sel->error_fn(poll, sel);
                else
                    ray_poll_deregister(poll, sel->id);
                continue;
            }

            /* Process readable data first — even if EOF is also set.
             * A client may send a message and close simultaneously. */
            if (events[i].filter == EVFILT_READ) {
                if (ray_poll_serve_rx(poll, (int64_t)eid) != 0) goto next_event;   /* gone, or more to read first */
            }

            /* The peer may have written before it went, and that is an event
             * of its own, which can come after this one: read it before the
             * connection ends.  EV_EOF on the write filter says this side can
             * send no more: a deferred reply could not go out either, so it
             * ends the connection even while one is outstanding.  The peer's
             * half-close is the read filter's EOF, sorted below. */
            if (events[i].filter == EVFILT_WRITE) {
                if (ray_poll_tx_flush(poll, sel) >= 0 && !(events[i].flags & EV_EOF))
                    goto next_event;
                if (ray_poll_serve_rx(poll, (int64_t)eid) != 0) goto next_event;
                sel = ray_poll_event_sel(poll, eid);
                if (!sel) goto next_event;
                if (sel->error_fn) sel->error_fn(poll, sel);
                else ray_poll_deregister(poll, sel->id);
                goto next_event;
            }

            /* EOF / error — after data is drained */
            if (events[i].flags & (EV_EOF | EV_ERROR)) {
                sel = ray_poll_event_sel(poll, eid);
                /* The data read above paused the selector (its reply is
                 * deferred): an EOF with no socket error is the peer's
                 * half-close (SHUT_WR), and the peer may still read the
                 * reply, so it ends nothing.  The read filter is disabled
                 * now, so this EOF is not reported again until reads resume.
                 * A reset or socket error (EV_ERROR, or its errno in fflags)
                 * still ends the connection here. */
                if (ray_poll_hangup_spared(sel, (events[i].flags & EV_ERROR) || events[i].fflags != 0))
                    goto next_event;
                if (sel) {
                    if (sel->type == RAY_SEL_STDIN) goto next_event; /* Ctrl-D handled by read_fn */
                    if (sel->error_fn)
                        sel->error_fn(poll, sel);
                    else
                        ray_poll_deregister(poll, sel->id);
                }
            }

        next_event:;
        }

        if (timeout_ms == 0 || poll->code >= 0) ray_poll_finish_turns(poll);

        if (poll->timers) {
            /* A fired timer is work, and on a timer-driven server it is the
             * only work there is: without this stamp the decay sees an idle
             * process mid-workload, and — having disarmed itself — never
             * looks again.  It is also a unit of work ending, so the same
             * boundary relief as after an IPC request applies. */
            if (ray_timers_fire_expired((ray_timers_t*)poll->timers) > 0) {
                ray_heap_note_activity();
                ray_heap_relieve();
            }
        }
        /* After the events of this wakeup, not before: a request handled
         * above has just re-stamped the activity clock, so a busy loop
         * finds nothing due and pays one timestamp comparison. */
        ray_heap_decay();
        if (bounded) break;
    }

    if (poll->code < 0) return 0;
    ray_poll_finish_turns(poll);
    return poll->code;
}

int64_t ray_poll_run(ray_poll_t* poll)
{
    return ray_poll_run_for(poll, -1);
}

#endif /* __APPLE__ */
