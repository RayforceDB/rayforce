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

#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* pipe2 */
#endif

#include "core/ipc_par.h"
#include "core/ipc.h"
#include "core/runtime.h"
#include "core/sock.h"
#include "core/platform.h"
#include "core/qlog.h"
#include "mem/heap.h"
#include "mem/cow.h"
#include "mem/qsbr.h"
#include "mem/sys.h"
#include "store/enccol.h"
#include "ops/ops.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#ifndef RAY_OS_WINDOWS
#include <unistd.h>
#include <fcntl.h>
#endif

/* ===== State =====
 *
 * A job is one request: made by the event-loop thread when its frame is in,
 * queued on its connection, moved to the run queue when the connection has
 * nothing running, run by an executor, moved to the done queue with its
 * reply, and written and freed by the event-loop thread.  A connection's
 * queue and busy flag are the event-loop thread's alone; executors see a
 * job's connection only through the peer copy and the two atomics below. */

typedef struct par_job {
    struct par_job*     next;
    ray_ipc_par_conn_t* conn;
    ray_ipc_header_t    hdr;
    ray_poll_buf_t*     payload;
    ray_poll_buf_t*     reply;
} par_job_t;

struct ray_ipc_par_conn {
    ray_ipc_par_peer_t peer;
    par_job_t*         head;
    par_job_t*         tail;
    bool               busy;     /* a job of it is queued to run or running */
    bool               closed;   /* its selector is gone */
    _Atomic(bool)      gone;     /* the same, for the executor that takes its job */
};

/* An executor: its thread, its pool and VM, and what it runs now, read by
 * the cancel paths (SIGURG, a closed connection). */
typedef struct par_exec_s {
    ray_thread_t tid;
    int          idx;
    int          qslot;
    bool         ok;
    ray_vm_t*    vm;
    ray_pool_t   pool;
    _Atomic(int) fd;                          /* socket of the running request, -1 */
    _Atomic(ray_ipc_par_conn_t*) conn;        /* its connection, NULL */
    ray_sem_t    wsem;                        /* admission: a request ended, or it is first */
} par_exec_t;

static struct {
    _Atomic(bool)  on;
    int            k;
    int            cores;
    par_exec_t*    ex;               /* [k], ray_sys_alloc */
    ray_sem_t      started;
    _Atomic(bool)  stop;

    atomic_flag    qlock;
    par_job_t*     qhead;
    par_job_t*     qtail;
    ray_sem_t      qsem;

    atomic_flag    dlock;
    par_job_t*     dhead;
    par_job_t*     dtail;

    int            wake_rd, wake_wr;
    ray_poll_t*    poll;
    int64_t        wake_id;
    int            loop_qslot;       /* the event-loop thread's reclamation slot */

    atomic_flag    alock;            /* admission */
    int            running;          /* requests started and not yet ended */
    struct par_exec_s** q;           /* [k]: executors holding a request back, oldest first */
    int            qh, qn;
    _Atomic(int)   waiting;          /* qn, for (.sys.mem) */
} P = { .qlock = ATOMIC_FLAG_INIT, .dlock = ATOMIC_FLAG_INIT, .alock = ATOMIC_FLAG_INIT,
        .wake_rd = -1, .wake_wr = -1 };

/* Cancellers (SIGURG, a closed connection) between their read of an
 * executor's running request and their cancel of it: an executor ending a
 * request waits them out before the next one starts, so a late cancel never
 * lands on the next request, and before the socket may close. */
static _Atomic(int) g_cancel_busy;

static void lock_(atomic_flag* f)   { while (atomic_flag_test_and_set_explicit(f, memory_order_acquire)) RAY_CPU_RELAX(); }
static void unlock_(atomic_flag* f) { atomic_flag_clear_explicit(f, memory_order_release); }

bool ray_ipc_par_on(void) { return atomic_load_explicit(&P.on, memory_order_relaxed); }
int  ray_ipc_par_executors(void) { return ray_ipc_par_on() ? P.k : 0; }
int  ray_ipc_par_waiting(void)   { return ray_ipc_par_on() ? atomic_load(&P.waiting) : 0; }

/* ===== Cancel ===== */

void ray_ipc_par_sigurg(void) {
    if (!atomic_load_explicit(&P.on, memory_order_acquire)) return;
    atomic_fetch_add(&g_cancel_busy, 1);
    for (int i = 0; i < P.k; i++) {
        int fd = atomic_load(&P.ex[i].fd);
        if (fd >= 0 && ray_sock_take_oob((ray_sock_t)fd)) ray_cancel_exec(&P.ex[i].pool);
    }
    atomic_fetch_sub(&g_cancel_busy, 1);
}

static void cancel_conn(ray_ipc_par_conn_t* c) {
    atomic_fetch_add(&g_cancel_busy, 1);
    for (int i = 0; i < P.k; i++)
        if (atomic_load(&P.ex[i].conn) == c) ray_cancel_exec(&P.ex[i].pool);
    atomic_fetch_sub(&g_cancel_busy, 1);
}

/* ===== Queues ===== */

static void run_push(par_job_t* j) {
    j->next = NULL;
    lock_(&P.qlock);
    if (P.qtail) P.qtail->next = j; else P.qhead = j;
    P.qtail = j;
    unlock_(&P.qlock);
    ray_sem_signal(&P.qsem);
}

static par_job_t* run_pop(void) {
    lock_(&P.qlock);
    par_job_t* j = P.qhead;
    if (j) { P.qhead = j->next; if (!P.qhead) P.qtail = NULL; j->next = NULL; }
    unlock_(&P.qlock);
    return j;
}

static void done_push(par_job_t* j) {
    j->next = NULL;
    lock_(&P.dlock);
    if (P.dtail) P.dtail->next = j; else P.dhead = j;
    P.dtail = j;
    unlock_(&P.dlock);
    /* A byte per completion (a full pipe already holds a wakeup): the loop
     * drains the pipe, then takes the queue whole, so a completion pushed
     * after its take has a byte of its own still to come. */
    char b = 1;
    ssize_t w;
    do { w = write(P.wake_wr, &b, 1); } while (w < 0 && errno == EINTR);
}

static void job_free(par_job_t* j) {
    if (j->payload) ray_poll_buf_free(j->payload);
    if (j->reply) ray_poll_buf_free(j->reply);
    ray_free_raw(j);
}

/* ===== Admission =====
 *
 * Requests share one anonymous watermark (-m).  One that grows past it
 * spills, as alone; but several started while the footprint is already
 * past it each spill what the others hold, and all of them crawl.  So a
 * request is not started while the footprint is at the watermark (the next
 * pool would go to a spill file: ray_heap_anon_full) and another request
 * runs: first what is free goes back (the decodes no
 * running request reads, the empty pools of every heap that can be taken
 * for it), and if that is not enough the executor waits until a request
 * ends, and looks again.  It only decides when a request starts: a running
 * one is never stopped or changed, and a request alone always starts, so
 * one larger than memory runs and spills as before.  A connection's next
 * request is queued only once its last one has ended, so the order of a
 * connection's requests stands. */
static bool adm_room(void) {                  /* under alock */
    return P.running == 0 || !ray_heap_anon_full();
}

static void adm_begin(par_exec_t* x) {
    lock_(&P.alock);
    if (P.qn == 0 && adm_room()) {
        P.running++;
        unlock_(&P.alock);
        return;
    }
    /* In the order they came: one held back is not overtaken. */
    P.q[(P.qh + P.qn++) % P.k] = x;
    atomic_store(&P.waiting, P.qn);
    unlock_(&P.alock);
    for (bool gave = false;;) {
        lock_(&P.alock);
        bool head = P.q[P.qh] == x;
        if (head && adm_room()) {
            P.qh = (P.qh + 1) % P.k;
            P.qn--;
            atomic_store(&P.waiting, P.qn);
            P.running++;
            if (P.qn) ray_sem_signal(&P.q[P.qh]->wsem);   /* the next may fit too */
            unlock_(&P.alock);
            return;
        }
        unlock_(&P.alock);
        if (head && !gave) {
            /* What is free first: the decodes no running request reads,
             * then the empty pools (the decodes' blocks among them). */
            ray_enccol_cache_shed(ray_heap_anon_committed() + (int64_t)BSIZEOF(RAY_HEAP_POOL_ORDER)
                                  - ray_heap_anon_watermark());
            ray_heap_give_back();
            gave = true;
            continue;
        }
        gave = false;
        ray_sem_wait(&x->wsem);   /* a request ended, or this one became the first */
    }
}

static void adm_end(void) {
    lock_(&P.alock);
    P.running--;
    if (P.qn) ray_sem_signal(&P.q[P.qh]->wsem);
    unlock_(&P.alock);
}

/* ===== Executors ===== */

static void exec_run(par_exec_t* x, par_job_t* j) {
    ray_ipc_par_conn_t* c = j->conn;
    adm_begin(x);
    ray_qsbr_begin(x->qslot);
    ray_pool_tokens_hold();
    /* Published before the look at the socket: a byte that comes after the
     * look raises a SIGURG that finds this request. */
    atomic_store(&x->conn, c);
    atomic_store(&x->fd, c->peer.fd);
    if (ray_sock_take_oob((ray_sock_t)c->peer.fd)) ray_cancel_exec(&x->pool);
    /* A job whose client left while it waited for an executor answers
     * nobody: not evaluated (one that leaves now is cancelled, cancel_conn). */
    bool cancelled = ray_pool_req_cancelled(&x->pool) || atomic_load(&c->gone);
    j->reply = ray_ipc_par_eval(&c->peer, &j->hdr, j->payload->data,
                                (size_t)j->payload->offset, cancelled);
    atomic_store(&x->fd, -1);
    atomic_store(&x->conn, NULL);
    while (atomic_load(&g_cancel_busy) > 0) RAY_CPU_RELAX();
    ray_cancel_exec_clear(&x->pool);
    ray_pool_tokens_unhold();
    ray_poll_buf_free(j->payload);
    j->payload = NULL;
    ray_qsbr_end(x->qslot);
    /* The end of this executor's unit of work: what the single-request
     * server does after each request, on this thread's heap and pool. */
    ray_heap_note_activity();
    ray_enccol_cache_trim();
    ray_qsbr_reclaim();
    ray_heap_relieve();
    ray_heap_give_back_own();
    /* Its memory is back where it can be had: the waiters look again. */
    adm_end();
}

static void exec_main(void* arg) {
    par_exec_t* x = (par_exec_t*)arg;
    ray_heap_init();
    /* Objects are shared with the other executors at any time. */
    ray_rc_sync = true;
    x->vm = (ray_vm_t*)ray_sys_alloc(sizeof(ray_vm_t));
    if (x->vm) {
        ray_vm_init(x->vm, 1 + x->idx);
        __VM = x->vm;
        /* A window of the shared worker set: no threads of its own. */
        if (ray_pool_create_virtual(&x->pool) == RAY_OK) {
            ray_pool_bind(&x->pool);
            ray_pool_register_dispatcher(&x->pool);
            x->qslot = ray_qsbr_register();
            x->ok = true;
        }
    }
    if (x->ok) ray_pool_dispatcher_idle(&x->pool);
    ray_sem_signal(&P.started);
    if (!x->ok) return;
    for (;;) {
        ray_sem_wait(&P.qsem);
        if (atomic_load(&P.stop)) break;
        /* Busy from here: the heap walks of other threads leave this
         * thread's heap alone until it is idle again. */
        ray_pool_dispatcher_busy(&x->pool);
        par_job_t* j = run_pop();
        if (j) {
            exec_run(x, j);
            done_push(j);
        }
        ray_pool_dispatcher_idle(&x->pool);
    }
    ray_pool_bind(NULL);
    __VM = NULL;
    ray_sys_free(x->vm);
    ray_heap_abandon();
}

/* ===== Event-loop side ===== */

static void conn_next(ray_ipc_par_conn_t* c) {
    par_job_t* j = c->head;
    if (!j) { c->busy = false; return; }
    c->head = j->next;
    if (!c->head) c->tail = NULL;
    c->busy = true;
    run_push(j);
}

static void conn_drop_queue(ray_ipc_par_conn_t* c) {
    while (c->head) {
        par_job_t* j = c->head;
        c->head = j->next;
        job_free(j);
    }
    c->tail = NULL;
}

void ray_ipc_par_submit(ray_poll_t* poll, ray_ipc_par_conn_t** connp,
                        const ray_ipc_par_peer_t* peer, const ray_ipc_header_t* hdr,
                        ray_poll_buf_t* payload) {
    (void)poll;
    ray_ipc_par_conn_t* c = *connp;
    if (!c) {
        c = (ray_ipc_par_conn_t*)ray_alloc_raw(sizeof(*c));
        if (!c) { ray_poll_buf_free(payload); return; }
        memset(c, 0, sizeof(*c));
        c->peer = *peer;
        *connp = c;
    }
    par_job_t* j = (par_job_t*)ray_alloc_raw(sizeof(*j));
    if (!j) { ray_poll_buf_free(payload); return; }
    memset(j, 0, sizeof(*j));
    j->conn = c;
    j->hdr = *hdr;
    j->payload = payload;
    if (c->tail) c->tail->next = j; else c->head = j;
    c->tail = j;
    if (!c->busy) conn_next(c);
}

bool ray_ipc_par_conn_close(ray_ipc_par_conn_t* c) {
    if (!c) return false;
    conn_drop_queue(c);
    if (!c->busy) { ray_free_raw(c); return false; }
    /* Its request runs (or waits in the run queue): it answers to nobody
     * now.  The completion closes the socket and frees the state. */
    c->closed = true;
    atomic_store(&c->gone, true);
    cancel_conn(c);
    return true;
}

/* Append a reply frame to the connection's queue and write what the socket
 * takes now; the loop's write readiness sends the rest. */
static void reply_send(ray_poll_t* poll, ray_ipc_par_conn_t* c, ray_poll_buf_t* frame) {
    ray_selector_t* sel = ray_poll_get(poll, c->peer.id);
    if (!sel || sel->data != c->peer.cd) { ray_poll_buf_free(frame); return; }
    frame->next = NULL;
    frame->offset = 0;
    if (!sel->tx.buf) sel->tx.buf = frame;
    else {
        ray_poll_buf_t* t = sel->tx.buf;
        while (t->next) t = t->next;
        t->next = frame;
    }
    int r = ray_poll_tx_flush(poll, sel);
    if (r == 0) ray_poll_tx_request(poll, sel);
    else if (r < 0) ray_poll_deregister(poll, c->peer.id);
}

static ray_t* wake_read(ray_poll_t* poll, ray_selector_t* sel) {
    (void)sel;
    char buf[64];
    while (read(P.wake_rd, buf, sizeof buf) > 0) { }
    lock_(&P.dlock);
    par_job_t* j = P.dhead;
    P.dhead = P.dtail = NULL;
    unlock_(&P.dlock);
    while (j) {
        par_job_t* next = j->next;
        ray_ipc_par_conn_t* c = j->conn;
        if (c->closed) {
            /* The selector went while this request ran: the socket was left
             * open for it (its cancel byte is read there), closed now. */
            ray_sock_close((ray_sock_t)c->peer.fd);
            ray_free_raw(c);
        } else {
            if (j->reply) { reply_send(poll, c, j->reply); j->reply = NULL; }
            /* reply_send may have deregistered the selector (a write error):
             * ray_ipc_par_conn_close then ran with the connection busy and
             * left it to this completion. */
            if (c->closed) {
                ray_sock_close((ray_sock_t)c->peer.fd);
                ray_free_raw(c);
            } else {
                conn_next(c);
            }
        }
        job_free(j);
        j = next;
    }
    return NULL;
}

static int64_t wake_recv(int64_t fd, uint8_t* buf, int64_t len) {
    (void)fd; (void)buf; (void)len;
    errno = EAGAIN;
    return -1;
}

/* ===== Start / stop ===== */

ray_err_t ray_ipc_par_start(ray_poll_t* poll, int executors, int cores) {
    if (ray_ipc_par_on() || !poll) return RAY_ERR_DOMAIN;
    if (executors <= 0) {
        const char* e = getenv("RAYFORCE_READERS");
        executors = (e && *e) ? (int)strtol(e, NULL, 10) : 0;
        if (executors <= 0) executors = 4;
    }
    if (cores <= 0) cores = (int)ray_pool_size();
    if (cores < 1) cores = 1;
    /* Every executor and each worker of the one shared set holds a heap. */
    if ((int64_t)executors + cores + 8 > RAY_HEAP_REGISTRY_SIZE) {
        fprintf(stderr, "error: -r %d with %d cores needs %d heaps, more than the %d there are\n",
                executors, cores, executors + cores + 8, RAY_HEAP_REGISTRY_SIZE);
        return RAY_ERR_DOMAIN;
    }
#ifdef RAY_OS_WINDOWS
    return RAY_ERR_NYI;
#else
    int fds[2];
    if (pipe2(fds, O_NONBLOCK | O_CLOEXEC) != 0) return RAY_ERR_IO;
    P.wake_rd = fds[0];
    P.wake_wr = fds[1];
    P.k = executors;
    P.cores = cores;
    P.poll = poll;

    /* Requests and the loop's own user code (hooks, timers) take part in
     * deferred release; the loop's slot is the last. */
    ray_qsbr_enable(executors + 1);
    /* One set of cores - 1 workers for every executor, and the core tokens
     * they share; this thread keeps a window of its own. */
    ray_err_t se = ray_pool_shared_start((uint32_t)cores);
    if (se != RAY_OK) return se;
    /* The loop thread shares objects with the executors from now on. */
    ray_rc_sync = true;
    /* Only TCP: an upgraded connection's frames are read on the loop's
     * behalf by paths this mode does not hand off. */
    ray_ipc_xport_policy_set(RAY_IPC_XPORT_TCP);
    /* Per-query process state, which several queries at once would mix. */
    ray_qlog_set_enabled(false);

    ray_poll_reg_t reg = {0};
    reg.fd      = P.wake_rd;
    reg.type    = RAY_SEL_SOCKET;
    reg.recv_fn = wake_recv;
    reg.read_fn = wake_read;
    P.wake_id = ray_poll_register(poll, &reg);
    if (P.wake_id < 0) return RAY_ERR_IO;

    if (ray_sem_init(&P.qsem, 0) != RAY_OK || ray_sem_init(&P.started, 0) != RAY_OK)
        return RAY_ERR_OOM;
    P.ex = (par_exec_t*)ray_sys_alloc((size_t)executors * sizeof(par_exec_t));
    P.q = (par_exec_t**)ray_sys_alloc((size_t)executors * sizeof(par_exec_t*));
    if (!P.ex || !P.q) return RAY_ERR_OOM;
    memset(P.ex, 0, (size_t)executors * sizeof(par_exec_t));
    for (int i = 0; i < executors; i++) {
        P.ex[i].idx = i;
        P.ex[i].qslot = -1;
        atomic_init(&P.ex[i].fd, -1);
        atomic_init(&P.ex[i].conn, NULL);
        if (ray_sem_init(&P.ex[i].wsem, 0) != RAY_OK) return RAY_ERR_OOM;
    }
    /* Published before the threads start: the SIGURG path reads P.ex. */
    atomic_store(&P.on, true);
    P.loop_qslot = ray_qsbr_register();
    for (int i = 0; i < executors; i++) {
        if (ray_thread_create(&P.ex[i].tid, exec_main, &P.ex[i]) != RAY_OK) return RAY_ERR_OOM;
        ray_sem_wait(&P.started);
        if (!P.ex[i].ok) return RAY_ERR_OOM;
    }
    return RAY_OK;
#endif
}

void ray_ipc_par_loop_begin(void) { if (ray_ipc_par_on()) ray_qsbr_begin(P.loop_qslot); }
void ray_ipc_par_loop_end(void)   { if (ray_ipc_par_on()) ray_qsbr_end(P.loop_qslot); }

void ray_ipc_par_stop(void) {
    if (!ray_ipc_par_on()) return;
    atomic_store(&P.stop, true);
    for (int i = 0; i < P.k; i++) ray_sem_signal(&P.qsem);
    for (int i = 0; i < P.k; i++) if (P.ex[i].ok) ray_thread_join(P.ex[i].tid);
    /* The windows have all ended: the workers go, then the descriptors. */
    ray_pool_shared_stop();
    for (int i = 0; i < P.k; i++) if (P.ex[i].ok) ray_pool_free(&P.ex[i].pool);
}
