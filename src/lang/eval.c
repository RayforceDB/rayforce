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

#include "lang/eval.h"
#include "table/dict.h"
#include "core/runtime.h"
#include "core/platform.h"   /* ray_stack_short: the depth guard */
#include "core/timer.h"      /* ray_time_now_ns: the --query-time deadline */
#include "lang/internal.h"
#include "app/repl.h"
#include "lang/env.h"
#include "lang/sig.h"
#include "lang/inspect.h"
#include "lang/nfo.h"
#include "lang/parse.h"
#include "core/types.h"
#include "ops/ops.h"
#include "ops/walkmemo.h"
#include "ops/temporal.h"
#include "ops/datalog.h"
#include "ops/idxop.h"
#include "io/json.h"
#include "ops/linkop.h"
#include "table/sym.h"
#include "vec/vec.h"
#include "core/profile.h"
#include "core/qstats.h"   /* per-worker parallelism counters for eval-path spans */
#include "core/qmeasure.h" /* shared per-query worker lifecycle */
#include "core/qlog.h"     /* ray_qlog_enabled — arm capture for query logging */
#include "lang/callprof.h" /* per-call-site profiler */
#include "store/serde.h"   /* ray_serde_size — result footprint for spans */
#include "table/sym.h"
#include "table/domain.h"   /* ray_sym_domain_xlat: SYM compare across domains */
#include "store/col.h"    /* ray_col_want_rows — gather read-ahead */
#include "store/enccol.h" /* ray_enccol_cache_trim_form between a script's forms */
#include "mem/heap.h"
#include "core/pool.h"
#include "mem/sys.h"
#include "lang/env.h"      /* ray_fn_name — stable builtin label for spans */
/* store/serde.h, store/splay.h, store/part.h moved to system.c */
/* ray_lang_print, ray_cast_fn, etc. moved to ops/builtins.c */
/* ray_error() is declared in <rayforce.h> (included via eval.h) */

#include <string.h>
#include <stdatomic.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

/* Row provenance of the value the most recent ray_eval returned: 1 derived
 * from the active query's rows (a query frame's column binding, a helper's
 * source column, a row-wise builtin over one, a compiled helper's result),
 * 0 not, -1 unknown (an interpreted closure's result).  Read by the caller
 * right after the ray_eval that produced it. */
static _Thread_local int8_t g_eval_rows = -1;
/* A scalar selected by a row condition still represents one cell per
 * group row. Carry this through the selected arm, row-wise calls and the
 * names such a value is bound to (RAY_ROWS_IF) only. */
static _Thread_local bool g_eval_row_if;
/* The last value was made of no row's data: one vector for every row, not a
 * vector a row's list cell holds or one computed from a row (#3041).  Known
 * only in a grouped update's row pass; false when in doubt. */
static _Thread_local bool g_eval_free;
/* The last value was taken out of one a row holds, by at or an aggregate:
 * an atom of the row's alone, not the row's share of a group's vector. */
static _Thread_local bool g_eval_own;
static inline void eval_marks_clear(void) { g_eval_row_if = g_eval_free = g_eval_own = false; }
/* The arithmetic call around what a grouped update's row pass evaluates now,
 * the outermost with no `if` or aggregate in between; RAY_UPDATE_NO_OUTER in
 * that pass outside one, NULL in any other evaluation (#3041). */
_Thread_local const ray_t* ray_update_row_outer;
static inline uint8_t eval_marks(void) {
    return (g_eval_row_if ? RAY_ROWS_IF : 0) | (g_eval_free ? RAY_ROWS_FREE : 0) | (g_eval_own ? RAY_ROWS_OWN : 0);
}
/* A call's value is free when its operands are, unless one could name data
 * or code to read. */
static inline bool free_operand(ray_t* v) {
    return g_eval_free && v && !RAY_IS_ERR(v) && v->type != RAY_LIST &&
           v->type != RAY_SYM && v->type != -RAY_SYM && (ray_is_vec(v) || ray_is_atom(v) || ray_is_lazy(v));
}
/* The two calls whose symbol names neither: a cast's type, and the key of a
 * table or a dict. */
static inline bool free_name_operand(ray_binary_fn fn, ray_t* left, bool left_free, ray_t* right, bool right_free) {
    if (fn == ray_cast_fn) return left_free && right_free && left && left->type == -RAY_SYM;
    return fn == ray_at_fn && left_free && right_free && left && (left->type == RAY_TABLE || left->type == RAY_DICT) &&
           right && right->type == -RAY_SYM;
}

/* Tri-state combination: a row operand makes the result rows; otherwise an
 * unknown operand makes it unknown. */
static inline int8_t rows_join(int8_t a, int8_t b) {
    if (a == 1 || b == 1) return 1;
    if (a < 0 || b < 0) return -1;
    return 0;
}
/* The VM's encoding of the same: 0 no, 1 rows, 2 unknown. */
static inline uint8_t vrows_join(uint8_t a, uint8_t b) {
    if (a == 1 || b == 1) return 1;
    if (a == 2 || b == 2) return 2;
    return 0;
}
static inline uint8_t vrows_from(int8_t r) { return r < 0 ? 2 : (uint8_t)r; }
static inline int8_t  vrows_to(uint8_t r)  { return r == 2 ? -1 : (int8_t)r; }

/* The provenance of the value the last ray_eval returned, in the VM's
 * encoding (0 no, 1 rows, 2 unknown): what a local bound to it keeps, as
 * `let` keeps it.  For a caller that evaluates a query's arguments itself
 * (query.c rw_eval_call). */
uint8_t ray_eval_last_rows(void) { return vrows_from(g_eval_rows); }

/* The same in the tree walker's encoding (1 rows, 0 not, -1 unknown), and
 * its setter: for a special form that builds its value from several of its
 * operands, so the value's provenance is theirs joined, not the last one's
 * (cmp.c `and` / `or`). */
int8_t ray_eval_rows(void) { return g_eval_rows; }
void ray_eval_set_rows(int8_t rows) { g_eval_rows = rows; }

#include <math.h>
#include <signal.h>
#include <time.h>

int32_t g_closures_made;
static bool text_makes_lambda(ray_t* e, int depth) {
    if (!e || e->type != RAY_LIST || e->len == 0 || (e->attrs & ATTR_QUOTED)) return false;
    if (depth > 256) return true;
    ray_t** es = (ray_t**)ray_data(e);
    ray_t* f = es[0] && es[0]->type == -RAY_SYM ? ray_env_get_global(es[0]->i64) : es[0];
    if (f && ((f->type == RAY_VARY && (void*)(uintptr_t)f->i64 == (void*)ray_fn) ||
              (f->type == RAY_UNARY && (void*)(uintptr_t)f->i64 == (void*)ray_eval_builtin_fn))) return true;
    for (int64_t i = 0; i < e->len; i++) if (text_makes_lambda(es[i], depth + 1)) return true;
    return false;
}
void ray_closure_note_text(ray_t* e) { if (!ray_closures_made() && text_makes_lambda(e, 0)) ray_closure_note(); }

/* Maximum recursion depth for ray_eval() to prevent stack overflow.
 * The depth counter lives on the per-thread VM (__VM->eval_depth).  The
 * evaluation also stops, with the same error, once the thread's stack is
 * down to its reserve (ray_stack_short, read every fourth level): what a
 * level costs depends on the build (over 11 KB a frame under ASan at -O0),
 * and a secondary thread's stack can be far smaller than the main one's. */
#define RAY_EVAL_MAX_DEPTH 512
#define EVAL_REFUSED (1 << 24)   /* added to the depth: past the maximum */

typedef struct {
    ray_t* vec;  /* owned until this evaluation root finishes */
    const void* data;
    int64_t len;
    int8_t type;
    uint8_t attrs;
    int64_t sum_i;
    int64_t lo, hi;  /* integer vector bounds; lo > hi for empty */
} affine_sum_cache_entry_t;

#define AFFINE_SUM_CACHE_N 16
static _Thread_local affine_sum_cache_entry_t affine_sum_cache[AFFINE_SUM_CACHE_N];
static _Thread_local uint8_t affine_sum_cache_n = 0;

static void affine_sum_cache_clear(void) {
    /* Detach before releasing: completed roots must not leave borrowed
     * identities that can match a later allocation at the same address. */
    ray_t* owners[AFFINE_SUM_CACHE_N];
    uint8_t n = affine_sum_cache_n;
    for (uint8_t i = 0; i < n; i++) owners[i] = affine_sum_cache[i].vec;
    affine_sum_cache_n = 0;
    for (uint8_t i = 0; i < n; i++) ray_release(owners[i]);
}

/* Eval-context nfo (source locations) and the error trace (list of
 * [span_i64, filename, fn_name, source] frames) live on the per-thread
 * VM — __VM->nfo / __VM->trace — so they survive across bytecode
 * invocations and stay one-per-thread, per the runtime/VM state model. */

/* Cancel state (#1623).  Two cancels, each addressed to its own target:
 *
 *  - the PROCESS cancel: the SIGINT handler, ray_request_interrupt from
 *    any thread, the test hooks.  It is the user's Ctrl-C, for the local
 *    evaluation, or for the sync request a client thread is waiting on,
 *    which forwards it to its server and consumes it (ray_take_interrupt);
 *  - the REQUEST cancel: the SIGURG handler, when a client's cancel byte
 *    arrives for the IPC request the server is evaluating.  It belongs to
 *    that request only, so it is honoured only on the thread evaluating
 *    it (and by the pool workers running that thread's dispatch).
 *
 * In a process that is an IPC server on one thread and a client on
 * another, neither can take or clear the other's cancel: a client never
 * consumes the server's request cancel, and a server request starting
 * clears only its own cancel, and the process cancel only while no sync
 * send waits for it.  While a sync send waits, the process cancel is that
 * client's to forward, so the request being evaluated does not act on it
 * either.  In separate processes (the supported setup for a client and a
 * server) nothing changes.
 *
 * Both live in one word, so a checkpoint still costs one relaxed load and
 * a branch; only a pending cancel takes the slow path that asks whether it
 * is addressed to the calling thread.  Every access is a lock-free atomic:
 * the signal handlers set the bits and read the request owner.
 *
 * The same word carries the request deadline (--query-time, #2505):
 * ARMED while a request with a time limit runs, LIMIT once its deadline
 * has passed.  Both are for the thread evaluating that request and the
 * pool workers running its dispatch.  With no limit set neither bit is
 * ever set, so a checkpoint reads no clock; with one, the checkpoints take
 * the slow path, which reads the monotonic clock (see query_time_due). */
#define CANCEL_PROCESS 1u
#define CANCEL_REQUEST 2u
#define CANCEL_ARMED   4u
#define CANCEL_LIMIT   8u
#define CANCEL_DEADLINE (CANCEL_ARMED | CANCEL_LIMIT)
/* WATCH: a request whose client's hang-up stops it is running (#2505, off
 * unless ray_ipc_hangup_cancel_set turned it on).  Like ARMED it is no
 * cancel: it only sends the checkpoints to the slow path, where the
 * thread evaluating that request looks at its client's socket now and
 * then (see hangup_due). */
#define CANCEL_WATCH  16u
#define CANCEL_PASSIVE (CANCEL_ARMED | CANCEL_WATCH)
static _Atomic unsigned g_eval_interrupted = 0;
_Static_assert(ATOMIC_INT_LOCK_FREE == 2,
               "the interrupt flag is set from signal handlers: it must be lock-free");
_Static_assert(ATOMIC_POINTER_LOCK_FREE == 2,
               "the request owner is read in a signal handler: it must be lock-free");

/* A thread's identity: the address of a thread-local, unique among live
 * threads and never NULL. */
static _Thread_local char t_cancel_self;
#define CANCEL_SELF() ((const void*)&t_cancel_self)
/* The thread evaluating the IPC request the request cancel is for (NULL
 * when none is), the thread whose pool dispatch is in flight (NULL when
 * none is), and how many sync sends are waiting for a reply. */
static _Atomic(const void*) g_cancel_req_thread = NULL;
static _Atomic(const void*) g_cancel_dispatcher = NULL;
static _Atomic int          g_cancel_waiters = 0;

/* Whether the calling thread works for the request being evaluated: it is
 * the thread evaluating it, or a pool worker running that thread's
 * dispatch. */
static bool cancel_on_request_thread(void) {
    const void* rq = atomic_load_explicit(&g_cancel_req_thread, memory_order_acquire);
    if (!rq) return false;
    if (rq == CANCEL_SELF()) return true;
    return ray_pool_on_worker() &&
           atomic_load_explicit(&g_cancel_dispatcher, memory_order_acquire) == rq;
}

/* ── The request deadline (--query-time, #2505) ──
 * The limit in ms (0 = none), and for the request it is armed for: its
 * thread, the monotonic ns it started at and its deadline, the limit it
 * started with, and the ns it had run when a checkpoint found the deadline
 * passed.  Written by that thread at the request's begin and end only,
 * with the ARMED bit clear; read by its checkpoints and its dispatch's
 * workers while the bit is set. */
static _Atomic int64_t      g_qt_limit_ms     = 0;
static _Atomic(const void*) g_qt_thread       = NULL;
static _Atomic int64_t      g_qt_start_ns     = 0;
static _Atomic int64_t      g_qt_deadline_ns  = 0;
static _Atomic int64_t      g_qt_req_limit_ms = 0;
static _Atomic int64_t      g_qt_elapsed_ns   = 0;
/* The interpreter's checkpoints (a compiled call, a backward jump) come
 * every few nanoseconds: they read the clock at every QT_SPARSE-th visit
 * only (the #2505 benchmark: about 0.3 ns a call, against about 11 ns for
 * a read at each).  Row-block and worker checkpoints (ray_interrupted)
 * read it at each visit. */
#define QT_SPARSE 64u
static _Thread_local uint32_t t_qt_skip;

/* Whether the deadline armed is the calling thread's: it evaluates the
 * request, or it is a worker running that thread's dispatch. */
static bool query_time_on_thread(void) {
    const void* dt = atomic_load_explicit(&g_qt_thread, memory_order_acquire);
    if (!dt) return false;
    if (dt == CANCEL_SELF()) return true;
    return ray_pool_on_worker() &&
           atomic_load_explicit(&g_cancel_dispatcher, memory_order_acquire) == dt;
}

/* The deadline bits in `w` stop the calling thread: the deadline has
 * passed, or, read now, it is past.  The first to find it past sets LIMIT
 * and records the time run; the pool is cancelled, so the workers of a
 * dispatch in flight stop at their next ticket as at a cancel. */
static bool query_time_due(unsigned w, bool sparse) {
    if (!(w & CANCEL_DEADLINE) || !query_time_on_thread()) return false;
    if (w & CANCEL_LIMIT) return true;
    if (sparse && (t_qt_skip++ % QT_SPARSE) != 0) return false;
    int64_t now = ray_time_now_ns();
    if (now < atomic_load_explicit(&g_qt_deadline_ns, memory_order_acquire)) return false;
    int64_t none = 0;
    atomic_compare_exchange_strong_explicit(
        &g_qt_elapsed_ns, &none,
        now - atomic_load_explicit(&g_qt_start_ns, memory_order_relaxed),
        memory_order_relaxed, memory_order_relaxed);
    atomic_fetch_or_explicit(&g_eval_interrupted, CANCEL_LIMIT, memory_order_acq_rel);
    ray_cancel();
    return true;
}

/* ── The hang-up watch (#2505, opt-in) ──
 * While a sync IPC request runs with ray_ipc_hangup_cancel on, the thread
 * evaluating it holds a probe (src/core/ipc.c) that answers whether that
 * request's client has gone: it peeks at the socket published for the
 * request, never reads from it.  All of it is the thread's own, so a pool
 * worker, which never begins a watch, has none and never probes; neither
 * does a client thread of the same process.  The probe runs at most once
 * every HANGUP_PROBE_NS on a checkpoint (interpreter ones look at the
 * clock every QT_SPARSE-th visit), and a hang-up found raises the request
 * cancel, which stops the request and its dispatch as a client's cancel
 * byte does.  Saved and given back around a nested request, as the
 * request cancel is. */
#define HANGUP_PROBE_NS (10 * 1000000LL)
static _Thread_local bool    (*t_hu_probe)(void);   /* NULL: no watch */
static _Thread_local bool    t_hu_fired;
static _Thread_local int64_t t_hu_next_ns;
static _Thread_local uint32_t t_hu_skip;

static void hangup_fire(void) {
    t_hu_fired = true;
    ray_cancel_request();
}

/* The calling thread's watch found, or finds now, its client gone. */
static bool hangup_due(unsigned w, bool sparse) {
    if (!(w & CANCEL_WATCH) || !t_hu_probe || ray_pool_on_worker()) return false;
    if (t_hu_fired) return true;
    if (sparse && (t_hu_skip++ % QT_SPARSE) != 0) return false;
    int64_t now = ray_time_now_ns();
    if (now < t_hu_next_ns) return false;
    t_hu_next_ns = now + HANGUP_PROBE_NS;
    if (!t_hu_probe()) return false;
    hangup_fire();
    return true;
}

/* Whether a pending request or process cancel is for the calling thread. */
static bool cancel_pending_for_thread(unsigned w) {
    bool req = cancel_on_request_thread();
    if ((w & CANCEL_REQUEST) && req) return true;
    if ((w & CANCEL_PROCESS) &&
        !(req && atomic_load_explicit(&g_cancel_waiters, memory_order_acquire) > 0))
        return true;
    return false;
}

/* `sparse`: an interpreter checkpoint, which reads the clock less often. */
static bool cancel_applies_at(unsigned w, bool sparse) {
    if (cancel_pending_for_thread(w)) return true;
    if (query_time_due(w, sparse)) return true;
    return hangup_due(w, sparse);
}
static bool cancel_applies(unsigned w) { return cancel_applies_at(w, false); }

/* The checkpoint's slow path, taken only while some cancel is pending, a
 * deadline is armed or a hang-up watched. */
__attribute__((noinline, cold)) static bool cancel_applies_now(void) {
    unsigned w = atomic_load_explicit(&g_eval_interrupted, memory_order_acquire);
    /* An armed deadline or a watch and nothing else, the case of every
     * checkpoint of a limited or watched request: only every QT_SPARSE-th
     * visit looks further. */
    bool passive = !(w & ~CANCEL_PASSIVE);
    if (passive && (t_qt_skip++ % QT_SPARSE) != 0) return false;
    return cancel_applies_at(w, !passive);
}

/* The hot-path read: a plain load on every target, ordering nothing; a
 * checkpoint only needs to see the flag eventually. */
#define EVAL_INTERRUPTED() \
    (RAY_UNLIKELY(atomic_load_explicit(&g_eval_interrupted, memory_order_relaxed) != 0) && \
     cancel_applies_now())

/* A cancel request must reach BOTH the main-thread eval/VM loops (this flag)
 * and any in-flight parallel workers (the pool's cancel flag, via ray_cancel).
 * Unifying them here means every trigger — the SIGINT handler today, an IPC
 * cancel message later — stops the whole query, not just the serial half.
 * ray_cancel/ray_cancel_reset are async-signal-safe, so this stays callable
 * from the signal handler.  Zero hot-path cost: only runs when a cancel is
 * actually requested.  The pool is left alone while a sync send waits and
 * a request is being evaluated: the cancel is the client's then, and the
 * dispatch in flight would be the request's. */
void ray_request_interrupt(void) {
    atomic_fetch_or_explicit(&g_eval_interrupted, CANCEL_PROCESS, memory_order_release);
    if (!(atomic_load_explicit(&g_cancel_req_thread, memory_order_acquire) &&
          atomic_load_explicit(&g_cancel_waiters, memory_order_acquire) > 0))
        ray_cancel();
}
/* Clears the process cancel.  The pool's flag is reset with it unless a
 * request cancel or a passed deadline is pending, which may be what set it. */
void ray_clear_interrupt(void) {
    unsigned old = atomic_fetch_and_explicit(&g_eval_interrupted, ~CANCEL_PROCESS,
                                             memory_order_acq_rel);
    if (!(old & (CANCEL_REQUEST | CANCEL_LIMIT))) ray_cancel_reset();
}
bool ray_interrupted(void) {
    unsigned w = atomic_load_explicit(&g_eval_interrupted, memory_order_acquire);
    return w && cancel_applies(w);
}
#ifdef DEBUG
/* The block poll of serial row loops (ops/internal.h) with its test seam:
 * DEBUG only; release polls ray_interrupted() directly. */
static _Atomic(uint32_t) g_cancel_poll_at;
void ray_test_cancel_at_poll(uint32_t nth) {
    atomic_store_explicit(&g_cancel_poll_at, nth, memory_order_relaxed);
}
/* Test seam (#2505): put the calling thread's interpreter-checkpoint
 * counter at `n`, as earlier requests leave it. */
void ray_test_checkpoint_skip_set(uint32_t n) { t_qt_skip = n; }
bool ray_cancel_poll(void) {
    if (RAY_UNLIKELY(atomic_load_explicit(&g_cancel_poll_at, memory_order_relaxed)) &&
        atomic_fetch_sub_explicit(&g_cancel_poll_at, 1, memory_order_relaxed) == 1)
        ray_request_interrupt();
    return ray_interrupted();
}
#endif
/* Consume a pending process cancel: true, and the bit cleared, when one was
 * set; false otherwise.  One atomic read-modify-write, so a second request
 * that lands between a look and a clear is not swallowed with the first:
 * it stays set for the next take.  The one place a cancel is consumed (the
 * IPC client forwarding a Ctrl-C to its server).  It never touches the
 * request cancel: that one is the server's. */
bool ray_take_interrupt(void) {
    unsigned old = atomic_fetch_and_explicit(&g_eval_interrupted, ~CANCEL_PROCESS,
                                             memory_order_acq_rel);
    if (!(old & CANCEL_PROCESS)) return false;
    if (!(old & (CANCEL_REQUEST | CANCEL_LIMIT))) ray_cancel_reset();
    return true;
}
bool ray_interrupt_pending(void) {
    return (atomic_load_explicit(&g_eval_interrupted, memory_order_acquire) & CANCEL_PROCESS) != 0;
}

/* ── The request cancel (src/core/ipc.c) ── */

/* Async-signal-safe: cancel the request being evaluated.  The pool's flag
 * is set only when the dispatch in flight is that request's. */
void ray_cancel_request(void) {
    atomic_fetch_or_explicit(&g_eval_interrupted, CANCEL_REQUEST, memory_order_release);
    const void* rq = atomic_load_explicit(&g_cancel_req_thread, memory_order_acquire);
    if (rq && atomic_load_explicit(&g_cancel_dispatcher, memory_order_acquire) == rq)
        ray_cancel();
}
bool ray_request_cancelled(void) {
    return (atomic_load_explicit(&g_eval_interrupted, memory_order_acquire) & CANCEL_REQUEST) &&
           cancel_on_request_thread();
}

/* A request starts on the calling thread: it owns the request cancel, which
 * starts clear (a stale one would fail it spuriously), and so does the
 * pool's flag.  The process cancel is cleared too, as before, but only
 * while no sync send waits: a waiting client's Ctrl-C is not this
 * request's to erase.  *save keeps the cancel of an outer request this one
 * runs nested in. */
void ray_cancel_request_begin(ray_cancel_save_t* save) {
    save->thread = atomic_load_explicit(&g_cancel_req_thread, memory_order_acquire);
    unsigned old = atomic_fetch_and_explicit(&g_eval_interrupted, ~CANCEL_REQUEST,
                                             memory_order_acq_rel);
    save->cancelled = (old & CANCEL_REQUEST) != 0;
    atomic_store_explicit(&g_cancel_req_thread, CANCEL_SELF(), memory_order_release);
    save->process = atomic_load_explicit(&g_cancel_waiters, memory_order_acquire) == 0 &&
                    (atomic_fetch_and_explicit(&g_eval_interrupted, ~CANCEL_PROCESS,
                                               memory_order_acq_rel) & CANCEL_PROCESS) != 0;
    ray_cancel_reset();
}
/* The request has returned: its cancel ends with it, and an outer
 * request's comes back.  A pool flag the request cancel set is reset unless
 * a process cancel is pending, which may want it. */
void ray_cancel_request_end(const ray_cancel_save_t* save) {
    unsigned old;
    if (save->cancelled)
        old = atomic_fetch_or_explicit(&g_eval_interrupted, CANCEL_REQUEST, memory_order_acq_rel);
    else
        old = atomic_fetch_and_explicit(&g_eval_interrupted, ~CANCEL_REQUEST, memory_order_acq_rel);
    atomic_store_explicit(&g_cancel_req_thread, save->thread, memory_order_release);
    if ((old & CANCEL_REQUEST) && !save->cancelled && !(old & (CANCEL_PROCESS | CANCEL_LIMIT)))
        ray_cancel_reset();
}

/* A sync send starts (+1) or stops (-1) waiting for its reply. */
void ray_cancel_waiter(int delta) {
    atomic_fetch_add_explicit(&g_cancel_waiters, delta, memory_order_acq_rel);
}

/* The calling thread opens (or, with false, closes) a pool dispatch.
 * Opening one when a cancel addressed to this thread is pending marks the
 * pool cancelled, and one pending for another thread only is not this
 * dispatch's: the pool's flag is cleared for it. */
void ray_cancel_dispatch(bool open) {
    if (!open) {
        atomic_store_explicit(&g_cancel_dispatcher, NULL, memory_order_release);
        return;
    }
    atomic_store_explicit(&g_cancel_dispatcher, CANCEL_SELF(), memory_order_release);
    unsigned w = atomic_load_explicit(&g_eval_interrupted, memory_order_acquire);
    if (!w) return;
    if (cancel_applies(w)) ray_cancel();
    else if (w & ~CANCEL_PASSIVE) ray_cancel_reset();   /* a deadline or a watch alone is no cancel */
}

/* ── --query-time (#2505) ── */

void ray_query_time_set_limit(int64_t ms) {
    atomic_store_explicit(&g_qt_limit_ms, ms < 0 ? 0 : ms, memory_order_relaxed);
}
int64_t ray_query_time_limit(void) {
    return atomic_load_explicit(&g_qt_limit_ms, memory_order_relaxed);
}

/* A request starts on the calling thread.  The deadline of an outer
 * request it runs nested in (served while that one waits in a sync send)
 * is saved whole: absolute, and passed or not.  It keeps running
 * meanwhile and comes back at the end.  The new request gets a fresh
 * budget, or none with no limit set or limited false: then, with no outer
 * deadline either, this is two atomic loads, and no clock is read. */
void ray_query_time_begin(ray_query_time_save_t* save, bool limited) {
    save->thread = atomic_load_explicit(&g_qt_thread, memory_order_acquire);
    save->bits = 0;
    int64_t lim = limited ? atomic_load_explicit(&g_qt_limit_ms, memory_order_relaxed) : 0;
    if (!save->thread && !lim) return;
    save->bits = atomic_fetch_and_explicit(&g_eval_interrupted, ~CANCEL_DEADLINE,
                                           memory_order_acq_rel) & CANCEL_DEADLINE;
    save->start_ns    = atomic_load_explicit(&g_qt_start_ns, memory_order_relaxed);
    save->deadline_ns = atomic_load_explicit(&g_qt_deadline_ns, memory_order_relaxed);
    save->limit_ms    = atomic_load_explicit(&g_qt_req_limit_ms, memory_order_relaxed);
    save->elapsed_ns  = atomic_load_explicit(&g_qt_elapsed_ns, memory_order_relaxed);
    atomic_store_explicit(&g_qt_thread, NULL, memory_order_release);
    if (!lim) return;
    int64_t now  = ray_time_now_ns();
    int64_t span = lim > INT64_MAX / 1000000 ? INT64_MAX : lim * 1000000;
    atomic_store_explicit(&g_qt_start_ns, now, memory_order_relaxed);
    atomic_store_explicit(&g_qt_deadline_ns, now > INT64_MAX - span ? INT64_MAX : now + span,
                          memory_order_relaxed);
    atomic_store_explicit(&g_qt_req_limit_ms, lim, memory_order_relaxed);
    atomic_store_explicit(&g_qt_elapsed_ns, 0, memory_order_relaxed);
    atomic_store_explicit(&g_qt_thread, CANCEL_SELF(), memory_order_release);
    t_qt_skip = 0;
    atomic_fetch_or_explicit(&g_eval_interrupted, CANCEL_ARMED, memory_order_release);
}

/* The request has returned.  Its deadline ends with it and the outer
 * request's comes back (one that passed meanwhile stops that request at
 * its first checkpoint back).  A pool cancel the deadline raised is reset
 * unless another cancel is pending, which may want it.  When the deadline
 * passed, whatever the request answered is released and a limit error
 * returned in its place; else `result`. */
ray_t* ray_query_time_end(const ray_query_time_save_t* save, ray_t* result) {
    if (!save->thread && !atomic_load_explicit(&g_qt_thread, memory_order_relaxed))
        return result;
    /* The last builtin may have run past the deadline without a poll.
     * Check before restoring the outer deadline. Only a cancel error
     * from this request's own cancellation takes precedence (#3070). */
    unsigned w = atomic_load_explicit(&g_eval_interrupted, memory_order_acquire);
    bool cancelled = (w & (CANCEL_PROCESS | CANCEL_REQUEST)) && RAY_IS_ERR(result) &&
                     cancel_pending_for_thread(w) && strcmp(ray_err_code(result), "cancel") == 0;
    if (!cancelled) (void)query_time_due(w, false);
    unsigned old = atomic_fetch_and_explicit(&g_eval_interrupted, ~CANCEL_DEADLINE,
                                             memory_order_acq_rel);
    int64_t elapsed = atomic_load_explicit(&g_qt_elapsed_ns, memory_order_relaxed);
    int64_t lim     = atomic_load_explicit(&g_qt_req_limit_ms, memory_order_relaxed);
    atomic_store_explicit(&g_qt_thread, NULL, memory_order_release);
    if (save->thread) {
        atomic_store_explicit(&g_qt_start_ns, save->start_ns, memory_order_relaxed);
        atomic_store_explicit(&g_qt_deadline_ns, save->deadline_ns, memory_order_relaxed);
        atomic_store_explicit(&g_qt_req_limit_ms, save->limit_ms, memory_order_relaxed);
        atomic_store_explicit(&g_qt_elapsed_ns, save->elapsed_ns, memory_order_relaxed);
        atomic_store_explicit(&g_qt_thread, save->thread, memory_order_release);
        t_qt_skip = 0;   /* the outer request's first checkpoint back reads the clock */
        if (save->bits)
            atomic_fetch_or_explicit(&g_eval_interrupted, save->bits, memory_order_release);
    }
    if (!(old & CANCEL_LIMIT)) return result;
    if (!(old & (CANCEL_PROCESS | CANCEL_REQUEST)) && !(save->bits & CANCEL_LIMIT))
        ray_cancel_reset();
    if (result && !RAY_IS_ERR(result)) ray_release(result);
    else if (result && result != RAY_OOM_OBJ) ray_error_free(result);
    return ray_error("limit", "query time %lld ms exceeds --query-time %lld ms",
                     (long long)(elapsed / 1000000), (long long)lim);
}

/* The calling thread's request deadline has passed, the clock read now:
 * for a wait no checkpoint bounds, as a sync send's for its reply. */
bool ray_query_time_expired(void) {
    unsigned w = atomic_load_explicit(&g_eval_interrupted, memory_order_acquire);
    return (w & CANCEL_DEADLINE) && query_time_due(w, false);
}

/* ── The hang-up watch (#2505) ── */

/* A request starts on the calling thread: it is watched with `probe`, or
 * not at all with NULL.  The watch of an outer request it is nested in is
 * saved whole (watched or not, and whether it found its client gone): the
 * nested request neither inherits nor clears it. */
void ray_hangup_watch_begin(ray_hangup_save_t* save, bool (*probe)(void)) {
    save->probe   = t_hu_probe;
    save->fired   = t_hu_fired;
    t_hu_probe    = probe;
    t_hu_fired    = false;
    t_hu_next_ns  = 0;
    t_hu_skip     = 0;
    /* The passive slow path picks its visits by t_qt_skip, which earlier
     * requests left anywhere: realign it so the first interpreter
     * checkpoint probes, with or without a deadline armed. */
    if (probe) {
        t_qt_skip = 0;
        atomic_fetch_or_explicit(&g_eval_interrupted, CANCEL_WATCH, memory_order_release);
    } else if (save->probe)
        atomic_fetch_and_explicit(&g_eval_interrupted, ~CANCEL_WATCH, memory_order_acq_rel);
}

/* The request being evaluated is no longer watched (a journaled one: replay
 * runs it to its end).  Its begin's save still gives the outer watch back. */
void ray_hangup_watch_stop(void) {
    if (!t_hu_probe) return;
    t_hu_probe = NULL;
    atomic_fetch_and_explicit(&g_eval_interrupted, ~CANCEL_WATCH, memory_order_acq_rel);
}

/* The request has returned: its watch ends with it and an outer one comes
 * back.  The outer one's first checkpoint back probes at once, so a client
 * that left while the nested request ran stops it there. */
void ray_hangup_watch_end(const ray_hangup_save_t* save) {
    t_hu_probe   = save->probe;
    t_hu_fired   = save->fired;
    t_hu_next_ns = 0;
    t_hu_skip    = 0;
    if (save->probe) {
        t_qt_skip = 0;   /* as at begin: the first checkpoint back probes */
        atomic_fetch_or_explicit(&g_eval_interrupted, CANCEL_WATCH, memory_order_release);
    } else
        atomic_fetch_and_explicit(&g_eval_interrupted, ~CANCEL_WATCH, memory_order_acq_rel);
}

/* The calling thread's request was stopped because its client hung up. */
bool ray_hangup_fired(void) { return t_hu_fired; }

/* For a wait no checkpoint bounds (a sync send's for its reply): probe now,
 * whatever the time since the last probe, and raise the request cancel if
 * the client has gone. */
bool ray_hangup_check(void) {
    if (!t_hu_probe || ray_pool_on_worker()) return false;
    if (t_hu_fired) return true;
    if (!t_hu_probe()) return false;
    t_hu_next_ns = ray_time_now_ns() + HANGUP_PROBE_NS;
    hangup_fire();
    return true;
}

/* Test hook: no request owner, no waiter, no cancel, no deadline, no watch
 * (on any thread: the calling thread's own is cleared). */
void ray_cancel_state_reset_for_test(void) {
    atomic_store_explicit(&g_cancel_req_thread, NULL, memory_order_release);
    atomic_store_explicit(&g_cancel_dispatcher, NULL, memory_order_release);
    atomic_store_explicit(&g_cancel_waiters, 0, memory_order_release);
    atomic_store_explicit(&g_qt_thread, NULL, memory_order_release);
    atomic_fetch_and_explicit(&g_eval_interrupted,
                              ~(CANCEL_REQUEST | CANCEL_DEADLINE | CANCEL_WATCH),
                              memory_order_acq_rel);
    t_hu_probe = NULL;
    t_hu_fired = false;
}

/* Legacy internal names — thin wrappers kept for existing callers. */
void ray_eval_request_interrupt(void) { ray_request_interrupt(); }
void ray_eval_clear_interrupt(void)   { ray_clear_interrupt(); }
int  ray_eval_is_interrupted(void)    { return ray_interrupted(); }
int  ray_eval_depth(void)             { return __VM ? (int)__VM->eval_depth : 0; }
void ray_eval_refuse(bool on) { if (__VM) __VM->eval_depth += on ? EVAL_REFUSED : -EVAL_REFUSED; }

ray_t* ray_eval_get_nfo(void) { return __VM ? __VM->nfo : NULL; }
void   ray_eval_set_nfo(ray_t* nfo) { if (__VM) __VM->nfo = nfo; }

ray_t* ray_get_error_trace(void) { return __VM ? __VM->trace : NULL; }
void   ray_clear_error_trace(void) {
    if (__VM && __VM->trace) { ray_release(__VM->trace); __VM->trace = NULL; }
}

/* A (raise x) value is consumed by `try`.  An uncaught one stays in
 * __VM->raise_val until the next raise; clearing it at every top-level
 * boundary keeps a value from one evaluation from being reported against
 * an error in a later one. */
void ray_raise_clear(void) {
    if (__VM && __VM->raise_val) { ray_release(__VM->raise_val); __VM->raise_val = NULL; }
}

/* Render the pending uncaught raise value into buf (cap > 0, always
 * NUL-terminated) for an error printer.  Returns false when nothing is
 * pending.  Only error printers call this, so `raise` itself stays O(1),
 * and the cost here is bounded: a string is copied up to cap, a table is
 * summarised as "<table RxC>" (as println does), and anything else is
 * formatted in the REPL's display-limited mode.  Text cut at cap ends in
 * "..". */
bool ray_raise_render(char* buf, size_t cap) {
    if (!buf || cap == 0) return false;
    buf[0] = '\0';
    ray_t* val = __VM ? __VM->raise_val : NULL;
    if (!val) return false;
    if (val->type == RAY_TABLE) {
        snprintf(buf, cap, "<table %" PRId64 "x%" PRId64 ">",
                 ray_table_nrows(val), ray_table_ncols(val));
        return true;
    }
    ray_t* text = NULL;
    const char* p;
    size_t n;
    if (val->type == -RAY_STR) {
        p = ray_str_ptr(val);
        n = ray_str_len(val);
    } else {
        text = ray_fmt(val, 1);
        if (!text || RAY_IS_ERR(text)) { if (text) ray_error_free(text); return false; }
        p = ray_str_ptr(text);
        n = ray_str_len(text);
    }
    if (n >= cap) {
        /* Keep what fits, leaving room for ".." and the NUL. */
        n = cap > 3 ? cap - 3 : cap - 1;
        memcpy(buf, p, n);
        if (cap > 3) { buf[n++] = '.'; buf[n++] = '.'; }
    } else {
        memcpy(buf, p, n);
    }
    buf[n] = '\0';
    if (text) ray_release(text);
    return true;
}

/* ══════════════════════════════════════════
 * Restricted-mode check
 * ══════════════════════════════════════════ */

/* The flag alone; the frames a request may bind in are recorded by
 * ray_eval_restrict_enter, which is how a request is evaluated. */
void ray_eval_set_restricted(bool on) { if (__VM) __VM->restricted = on; }
bool ray_eval_get_restricted(void)    { return __VM && __VM->restricted; }

/* The refusals of the request being served (#1962), see rayforce.h. */
int64_t ray_eval_refused(void) { return __VM ? __VM->refused : 0; }

/* A request is evaluated in the restriction of the connection it came on.
 * It may arrive while server code is inside a frame (a request a peer
 * pushes back during a sync send), so the frames already open are recorded
 * as not the request's own: env.c refuses a restricted binding into them
 * as it does into the global frame.  Its refusals (#1962) are counted
 * from 0, apart from those of the request it may be nested in, and none
 * of an earlier request carries over.  Restores all three on leave.
 *
 * A refusal is counted only while restricted (runtime.c), so where neither
 * the request nor what it is nested in is restricted the count stays as it
 * is entered.  That is 0 at top level and in any request entered from a
 * restricted one, and then nothing is saved, zeroed or restored: a server
 * with no -U never touches the count.  It is not 0 in a request a peer
 * pushes back while a trusted lambda, lifted out of a restricted request
 * that already refused, waits on a sync send: that count is the outer
 * request's, so it is saved and zeroed there too. */
void ray_eval_restrict_enter(bool on, ray_restrict_save_t* s) {
    s->restricted = __VM && __VM->restricted;
    s->base = __VM ? __VM->restricted_base : 0;
    s->counted = false;
    if (!__VM) return;
    __VM->restricted = on;
    __VM->restricted_base = __VM->scope_depth;
    if (on || s->restricted || __VM->refused) {
        s->counted = true;
        s->refused = __VM->refused;
        __VM->refused = 0;
    }
}
void ray_eval_restrict_leave(const ray_restrict_save_t* s) {
    if (!__VM) return;
    __VM->restricted = s->restricted;
    __VM->restricted_base = s->base;
    if (s->counted) __VM->refused = s->refused;
}

/* The lift log of the request in progress on this thread (see eval.h),
 * NULL when none: then every trusted call runs lifted. */
static _Thread_local ray_lift_log_t* g_lift_log;

void ray_eval_lift_record(ray_lift_log_t* log) {
    *log = (ray_lift_log_t){ .ids = log->inline_ids, .cap = 8, .prev = g_lift_log };
    g_lift_log = log;
}

void ray_eval_lift_check(ray_lift_log_t* log, const int64_t* ids, int64_t n) {
    *log = (ray_lift_log_t){ .check = true, .ids = (int64_t*)ids, .n = n, .prev = g_lift_log };
    g_lift_log = log;
}

void ray_eval_lift_done(ray_lift_log_t* log) {
    g_lift_log = log->prev;
    if (!log->check && log->ids != log->inline_ids) ray_sys_free(log->ids);
    log->ids = log->inline_ids;
}

static uint64_t trust_hash(uint64_t h, const void* bytes, int64_t n) {
    const uint8_t* p = (const uint8_t*)bytes;
    for (int64_t i = 0; i < n; i++) { h ^= p[i]; h *= UINT64_C(0x100000001b3); }
    return h;
}

/* The identity `lambda` has when trusted under `name` (-1: as a value),
 * or 0 when a part of it cannot be serialized: it then has none, since two
 * lambdas differing only in that part would share one. */
static uint64_t trust_identity(ray_t* lambda, int64_t name) {
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    ray_t* ns = name >= 0 ? ray_sym_str(name) : NULL;   /* borrowed */
    if (ns) h = trust_hash(h, ray_str_ptr(ns), (int64_t)ray_str_len(ns));
    h = trust_hash(h, "", 1);   /* the name ends here */
    /* The captures too: closures of one factory differ only in them. */
    ray_t* parts[3] = { LAMBDA_PARAMS(lambda), LAMBDA_BODY(lambda), LAMBDA_CLOSURE(lambda) };
    /* Without the snapshot's trust bits, whoever asks: a captured trusted
     * lambda hashes the same live and while a snapshot loads. */
    bool keep = ray_serde_keep_marks(false);
    bool ok = true;
    for (int i = 0; i < 3 && ok; i++) {
        ray_t* bytes = parts[i] ? ray_ser(parts[i]) : NULL;
        if (bytes && !RAY_IS_ERR(bytes)) {
            h = trust_hash(h, ray_data(bytes), bytes->len);
            ray_release(bytes);
        } else if (parts[i]) {
            if (bytes) ray_error_free(bytes);
            ok = false;
        }
        h = trust_hash(h, &i, sizeof i);   /* the part ends here */
    }
    ray_serde_keep_marks(keep);
    if (!ok) return 0;
    /* Never 0, which means untrusted; bit 0 is "trusted by name". */
    return (h << 2) | 2 | (name >= 0 ? 1 : 0);
}

bool ray_eval_lambda_trust(ray_t* lambda, int64_t name) {
    LAMBDA_TRUSTED(lambda) = trust_identity(lambda, name);
    return LAMBDA_TRUSTED(lambda) != 0;
}

/* Whether a trusted call of restricted code may run lifted, given the
 * request's lift log: recording keeps its identity (and refuses the lift
 * when it cannot, so that replay, which will find no record, agrees);
 * checking lets it run lifted only as the next call recorded live. */
static bool lift_permitted(ray_t* lambda) {
    ray_lift_log_t* log = g_lift_log;
    if (!log) return true;
    int64_t id = (int64_t)LAMBDA_TRUSTED(lambda);
    if (log->check) {
        if (log->next < log->n && log->ids[log->next] == id) { log->next++; return true; }
        return false;
    }
    if (log->n == log->cap) {
        int64_t cap = log->cap * 2;
        int64_t* ids = (int64_t*)ray_sys_alloc((size_t)cap * sizeof(int64_t));
        if (!ids) { log->failed = true; return false; }
        memcpy(ids, log->ids, (size_t)log->n * sizeof(int64_t));
        if (log->ids != log->inline_ids) ray_sys_free(log->ids);
        log->ids = ids;
        log->cap = cap;
    }
    log->ids[log->n++] = id;
    return true;
}

bool ray_fn_is_local_mutator(const ray_t* fn) {
    if (!fn || fn->type != RAY_VARY) return false;
    ray_vary_fn f = (ray_vary_fn)(uintptr_t)fn->i64;
    return f == ray_insert || f == ray_insert_fn || f == ray_alter_fn;
}

/* The head `hd` of a call, which evaluated to the mutator `head`, is the
 * literal insert or alter or a global alias of one: an unquoted symbol bound
 * in no local frame, whose global binding is that mutator.  Any other head
 * (a parameter, a let, a dotted head, a computed head) makes the mutator an
 * ordinary callee, as compile_call treats it. */
static bool mutator_head_is_global(const ray_t* hd, const ray_t* head) {
    if (!hd || hd->type != -RAY_SYM || (hd->attrs & ATTR_QUOTED)) return false;
    return !ray_env_get_local(hd->i64) && ray_env_get_global(hd->i64) == head;
}

/* update, delete, insert and upsert keep RAY_FN_RESTRICTED (each can
 * rebind a global, and the planner reads the flag as "may write"), but a
 * restricted request may call them: each refuses itself at the one point it
 * would write, when its target evaluates to a symbol naming a binding.  The
 * value spellings, which answer a new table and bind nothing, run (#1878).
 * Judged by the function object, and only once restricted.  The same
 * predicate tells .repl.signature and :h which of the two a builtin is. */
bool ray_fn_restricted_named(const ray_t* fn_obj) {
    if (!fn_obj || fn_obj->type != RAY_VARY || !(fn_obj->attrs & RAY_FN_RESTRICTED)) return false;
    ray_vary_fn f = (ray_vary_fn)(uintptr_t)fn_obj->i64;
    return f == ray_update || f == ray_delete || f == ray_insert || f == ray_upsert;
}

static inline bool fn_is_restricted(ray_t* fn_obj) {
    return __VM->restricted && (fn_obj->attrs & RAY_FN_RESTRICTED) && !ray_fn_restricted_named(fn_obj);
}

bool ray_fn_refused(ray_t* fn) { return fn_is_restricted(fn); }

/* A lambda the server marked with .sys.trust, called by restricted code:
 * its body runs with the restriction lifted, isolated from the caller's
 * scope frames and query.  call_lambda_impl lifts and isolates it, and
 * puts both back, around a call it runs to completion in a C frame of its
 * own, so they are back however the body ended (an error, a raise, a
 * return); the VM never pushes such a call as a frame of its own
 * executor. */
static inline bool lambda_lifts(ray_t* lambda) {
    return LAMBDA_TRUSTED(lambda) && __VM->restricted;
}

static inline ray_binary_fn unary_binary_overload(ray_unary_fn fn) {
    if (fn == ray_min_fn) return ray_min2_fn;
    if (fn == ray_max_fn) return ray_max2_fn;
    return NULL;
}

/* Builtins that map over a vector element by element in some argument but
 * are not registered atomic (they do not auto-map over lists): the argument
 * positions that are row-shaped (bit i: argument i+1; these builtins take
 * at most three).  An argument a builtin consumes whole -- in's set,
 * within's bounds, bin's breaks, at's source -- is not listed.  like's
 * pattern is row-shaped: a string column matches row by row (#1615).  The conformance test (lang/builtin_row_shape) measures every
 * entry, and every pure builtin's undeclared positions. */
static const struct { void* fn; uint8_t nargs; uint8_t mask; } g_row_args[] = {
    { (void*)ray_not_fn,             1, 1 }, { (void*)ray_nil_fn,             1, 1 },
    { (void*)ray_sin_fn,             1, 1 }, { (void*)ray_cos_fn,             1, 1 },
    { (void*)ray_tan_fn,             1, 1 }, { (void*)ray_asin_fn,            1, 1 },
    { (void*)ray_acos_fn,            1, 1 }, { (void*)ray_atan_fn,            1, 1 },
    { (void*)ray_reciprocal_fn,      1, 1 }, { (void*)ray_signum_fn,          1, 1 },
    { (void*)ray_extract_ss_fn,      1, 1 }, { (void*)ray_extract_minute_fn,  1, 1 },
    { (void*)ray_extract_hh_fn,      1, 1 }, { (void*)ray_extract_dd_fn,      1, 1 },
    { (void*)ray_extract_mm_fn,      1, 1 }, { (void*)ray_extract_yyyy_fn,    1, 1 },
    { (void*)ray_extract_dow_fn,     1, 1 }, { (void*)ray_extract_doy_fn,     1, 1 },
    { (void*)ray_sym_name_fn,        1, 1 }, { (void*)ray_strlen_fn,          1, 1 },
    { (void*)ray_cast_fn,            2, 2 }, { (void*)ray_xbar_fn,            2, 3 },
    { (void*)ray_in_eval_fn,         2, 1 }, { (void*)ray_not_in_fn,          2, 1 },
    { (void*)ray_like_fn,            2, 3 }, { (void*)ray_str_find_fn,        2, 1 },
    { (void*)ray_within_fn,          2, 1 },
    { (void*)ray_upper_fn,           1, 1 }, { (void*)ray_lower_fn,           1, 1 },
    { (void*)ray_trim_fn,            1, 1 }, { (void*)ray_substr_fn,          3, 1 },
    { (void*)ray_replace_fn,         3, 1 },
    /* a timestamp vector's dates and times, a truncation's values, a text
     * vector split row by row, each text's tokens (#1755) */
    { (void*)ray_date_fn,            1, 1 }, { (void*)ray_time_fn,            1, 1 },
    { (void*)ray_trunc_fn,           2, 2 }, { (void*)ray_split_fn,           2, 1 },
    { (void*)ray_emb_tokens_fn,      2, 2 },
};

/* Positions that do map element by element but a query reads whole by
 * decision, each with its reason.  Not row-shaped: ray_fn_row_arg leaves
 * them out; the conformance test measures that each still maps, so the
 * list cannot go stale or grow unseen. */
static const struct { void* fn; uint8_t nargs; uint8_t mask; const char* why; } g_row_args_whole[] = {
    /* lookups: neither side of a lookup is sliced unless it is a column */
    { (void*)ray_at_fn,     2, 2, "at's index is a lookup: read whole, as its source" },
    { (void*)ray_find_fn,   2, 2, "find's needles are a lookup: read whole, as its list" },
    { (void*)ray_bin_fn,    2, 2, "bin's values are a lookup: read whole, as its breaks" },
    { (void*)ray_binr_fn,   2, 2, "binr's values are a lookup: read whole, as its breaks" },
    { (void*)ray_raze_fn,   1, 1, "raze is the identity on a flat vector; on a list it changes length" },
    { (void*)ray_concat_fn, 2, 3, "a query concatenates a bound collection operand as a collection" },
};

bool ray_fn_row_arg_whole(ray_t* fn, int64_t nargs, int64_t pos, const char** why) {
    if (why) *why = NULL;
    if (!fn || fn->type < RAY_UNARY || fn->type > RAY_VARY || pos < 1 || pos > nargs)
        return false;
    void* f = (void*)(uintptr_t)fn->i64;
    for (size_t i = 0; i < sizeof g_row_args_whole / sizeof g_row_args_whole[0]; i++)
        if (g_row_args_whole[i].fn == f && g_row_args_whole[i].nargs == nargs &&
            ((g_row_args_whole[i].mask >> (pos - 1)) & 1)) {
            if (why) *why = g_row_args_whole[i].why;
            return true;
        }
    return false;
}

int64_t ray_fn_row_arity(ray_t* fn) {
    if (!fn) return 0;
    if (fn->type == RAY_UNARY) return 1;
    if (fn->type == RAY_BINARY) return 2;
    if (fn->type != RAY_VARY) return 0;
    void* f = (void*)(uintptr_t)fn->i64;
    if (f == (void*)ray_and_vary_fn || f == (void*)ray_or_vary_fn || ray_is_cond_fn(f))
        return 2;
    for (size_t i = 0; i < sizeof g_row_args / sizeof g_row_args[0]; i++)
        if (g_row_args[i].fn == f) return g_row_args[i].nargs;
    return 0;
}

bool ray_fn_row_arg(ray_t* fn, int64_t nargs, int64_t pos) {
    if (!fn || nargs < 1 || pos < 1 || pos > nargs) return false;
    void* f = (void*)(uintptr_t)fn->i64;
    switch (fn->type) {
    case RAY_UNARY:
        /* (min a b) / (max a b): the binary overload maps elementwise */
        if (nargs == 2 && unary_binary_overload((ray_unary_fn)f)) return true;
        if (nargs != 1) return false;
        if (fn->attrs & RAY_FN_ATOMIC) return true;
        break;
    case RAY_BINARY:
        if (nargs != 2) return false;
        if (fn->attrs & RAY_FN_ATOMIC) return true;
        if (pos == 1 && (fn->attrs & RAY_FN_LEFT_ATOMIC)) return true;
        if (pos == 2 && (fn->attrs & RAY_FN_RIGHT_ATOMIC)) return true;
        break;
    case RAY_VARY:
        /* and / or / if test and pick element by element, every operand
         * however many: an if as a query evaluates one whose test reads
         * rows (outside a query a vector test is one truth value) */
        if (f == (void*)ray_and_vary_fn || f == (void*)ray_or_vary_fn ||
            ray_is_cond_fn(f)) return nargs >= 2;
        if (fn->attrs & RAY_FN_ATOMIC) return true;
        break;
    default:
        return false;
    }
    /* a declared builtin: pos <= nargs <= 3, inside its mask */
    for (size_t i = 0; i < sizeof g_row_args / sizeof g_row_args[0]; i++)
        if (g_row_args[i].fn == f && g_row_args[i].nargs == nargs)
            return (g_row_args[i].mask >> (pos - 1)) & 1;
    return false;
}

/* The cells e[0..n) as a new vector of their type when they are all atoms of
 * one numeric or temporal type; NULL when they are not, an error on oom.
 * The aggregates of a LIST use it (agg.c, sort.c); list_collapse_uniform
 * below keeps its own copy of the checks, since two-argument min and max run
 * it on every LIST result and a call here cost them (#2018). */
ray_t* ray_atoms_uniform_vec(ray_t** e, int64_t n) {
    if (n <= 0 || !e[0]) return NULL;
    int8_t t = e[0]->type;
    switch (t) {
    case -RAY_BOOL: case -RAY_U8: case -RAY_I16: case -RAY_I32: case -RAY_I64:
    case -RAY_TIMESPAN: case -RAY_F32: case -RAY_F64: case -RAY_DATE: case -RAY_TIME: case -RAY_TIMESTAMP:
        break;
    default:
        return NULL;
    }
    for (int64_t i = 1; i < n; i++)
        if (!e[i] || e[i]->type != t) return NULL;
    ray_t* vec = ray_vec_new((int8_t)-t, n);
    if (!vec || RAY_IS_ERR(vec)) return vec ? vec : ray_error("oom", NULL);
    vec->len = n;
    for (int64_t i = 0; i < n; i++) store_typed_elem(vec, i, e[i]);
    return vec;
}

/* A LIST whose elements are all atoms of one numeric or temporal type, as
 * a vector of that type (the list is released); any other list as it is. */
static ray_t* list_collapse_uniform(ray_t* list) {
    if (!list || RAY_IS_ERR(list) || list->type != RAY_LIST || ray_len(list) == 0)
        return list;
    ray_t** e = (ray_t**)ray_data(list);
    int8_t t = e[0] ? e[0]->type : 0;
    switch (t) {
    case -RAY_BOOL: case -RAY_U8: case -RAY_I16: case -RAY_I32: case -RAY_I64:
    case -RAY_TIMESPAN: case -RAY_F32: case -RAY_F64: case -RAY_DATE: case -RAY_TIME: case -RAY_TIMESTAMP:
        break;
    default:
        return list;
    }
    int64_t n = ray_len(list);
    for (int64_t i = 1; i < n; i++)
        if (!e[i] || e[i]->type != t) return list;
    ray_t* vec = ray_vec_new((int8_t)-t, n);
    if (!vec || RAY_IS_ERR(vec)) return list;
    vec->len = n;
    for (int64_t i = 0; i < n; i++) store_typed_elem(vec, i, e[i]);
    ray_release(list);
    return vec;
}

/* (min a b) / (max a b) over collections.  Two collections must have the
 * same length, an error named for the call; and over a LIST the results,
 * when they share one type, make a vector of it. */
static ray_t* minmax_map(ray_binary_fn f2, ray_t* a, ray_t* b) {
    if (is_collection(a) && is_collection(b) && ray_len(a) != ray_len(b))
        return ray_error("length", "%s: operand lengths must match, got %lld and %lld",
                         f2 == ray_min2_fn ? "min" : "max",
                         (long long)ray_len(a), (long long)ray_len(b));
    /* a TIMESPAN against numbers: one vector kernel, one TIMESPAN result */
    if (ray_minmax_span_number(a, b)) return f2(a, b);
    return list_collapse_uniform(atomic_map_binary(f2, a, b));
}

static ray_t* materialize_owned_args(ray_t** args, int64_t n) {
    for (int64_t i = 0; i < n; i++) {
        if (!args[i] || !ray_is_lazy(args[i])) continue;

        args[i] = ray_lazy_materialize(args[i]); /* consumes owned ref */
        if (!args[i] || RAY_IS_ERR(args[i])) {
            ray_t* err = args[i] ? args[i] : ray_error("type", "call: an argument answered no value");
            args[i] = NULL;
            for (int64_t j = 0; j < n; j++) {
                if (args[j]) ray_release(args[j]);
                args[j] = NULL;
            }
            return err;
        }
    }
    return NULL;
}

static ray_t* materialize_owned_value(ray_t* x) {
    if (x && ray_is_lazy(x))
        x = ray_lazy_materialize(x);
    return x;
}

static int affine_sum_cache_lookup(ray_t* vec, affine_sum_cache_entry_t* out) {
    const void* data = ray_data(vec);
    for (uint8_t i = 0; i < affine_sum_cache_n; i++) {
        affine_sum_cache_entry_t* e = &affine_sum_cache[i];
        if (e->vec == vec && e->data == data && e->len == vec->len &&
            e->type == vec->type && e->attrs == vec->attrs) {
            *out = *e;
            return 1;
        }
    }
    return 0;
}

static void affine_sum_cache_store(ray_t* vec, const affine_sum_cache_entry_t* in) {
    /* Arena values cannot acquire an independent owner via ray_retain. */
    if (affine_sum_cache_n >= AFFINE_SUM_CACHE_N || (vec->attrs & RAY_ATTR_ARENA)) return;
    ray_retain(vec);
    affine_sum_cache[affine_sum_cache_n++] = *in;
}

/* Can evaluating `e` leave a name bound to another value?  False only when
 * every call in it is of a builtin that runs no code it is handed: an
 * operator with an opcode, an atomic or aggregate builtin, `and`, `or`,
 * `if` or `select`.  Anything else, a lambda, or a builtin that may call a
 * function value (map, fold, apply, ...) however that value was reached,
 * may run a `set`. */
static bool expr_rebinds_nothing(ray_t* e, int depth) {
    if (!e) return true;
    if (depth > 64) return false;
    if (e->type == RAY_DICT) {                           /* a query dict: its values */
        ray_t* vals = ray_dict_vals(e);
        if (!vals || vals->type != RAY_LIST) return true;
        ray_t** vv = (ray_t**)ray_data(vals);
        for (int64_t i = 0; i < ray_len(vals); i++)
            if (!expr_rebinds_nothing(vv[i], depth + 1)) return false;
        return true;
    }
    if (e->type != RAY_LIST) {                           /* a name or a literal */
        /* A dotted name that no binding or container path answers is
         * resolved by the evaluator as a method call on the container
         * (`x.eval` runs eval over x), so it may run anything: decline it.
         * ray_env_get probes bindings and containers only, never a method. */
        if (e->type == -RAY_SYM && !(e->attrs & ATTR_QUOTED) &&
            ray_sym_is_dotted(e->i64) && !ray_env_get(e->i64)) return false;
        return true;
    }
    int64_t n = ray_len(e);
    if (n == 0) return true;
    ray_t** el = (ray_t**)ray_data(e);
    ray_t* h = el[0];
    if (!h || h->type != -RAY_SYM || (h->attrs & ATTR_QUOTED)) return false;
    ray_t* fn = ray_env_get(h->i64);
    if (!fn || (fn->attrs & RAY_FN_RESTRICTED)) return false;
    if (fn->type != RAY_UNARY && fn->type != RAY_BINARY && fn->type != RAY_VARY)
        return false;
    bool pure = RAY_FN_OPCODE(fn) != 0 ||
                (fn->attrs & (RAY_FN_ATOMIC | RAY_FN_LEFT_ATOMIC |
                              RAY_FN_RIGHT_ATOMIC | RAY_FN_AGGR));
    if (!pure && fn->type == RAY_VARY) {
        ray_vary_fn vf = (ray_vary_fn)(uintptr_t)fn->i64;
        pure = vf == ray_and_vary_fn || vf == ray_or_vary_fn ||
               vf == ray_lag_fn || vf == ray_lead_fn ||
               ray_is_cond_fn((const void*)vf) || vf == ray_select;
    }
    if (!pure) return false;
    for (int64_t i = 1; i < n; i++)
        if (!expr_rebinds_nothing(el[i], depth + 1)) return false;
    return true;
}

/* The count of (take x n) when it is known before x is evaluated: n an
 * integer literal, or a name bound to an integer atom that evaluating x
 * cannot rebind (expr_rebinds_nothing), above zero.  A dotted name that no
 * binding or container path answers is a method call, so it is not read
 * here.  An owned atom, else NULL (x first, then n, as any call). */
static ray_t* take_count_arg(ray_t* e, ray_t* x) {
    if (!e) return NULL;
    ray_t* v = NULL;
    if (e->type == -RAY_I64 || e->type == -RAY_I32 || e->type == -RAY_I16) {
        v = e;
        ray_retain(v);
    } else if (e->type == -RAY_SYM && !(e->attrs & ATTR_QUOTED)) {
        if (ray_sym_is_dotted(e->i64) && !ray_env_get(e->i64)) return NULL;
        if (!expr_rebinds_nothing(x, 0)) return NULL;
        v = ray_eval(e);
        if (!v) return NULL;
        if (RAY_IS_ERR(v)) { ray_error_free(v); return NULL; }
    } else {
        return NULL;
    }
    if ((v->type == -RAY_I64 || v->type == -RAY_I32 || v->type == -RAY_I16) &&
        !RAY_IS_NULL(v) && as_i64(v) > 0)
        return v;
    ray_release(v);
    return NULL;
}

/* One partial per task, not per worker: tasks may be stolen. */
typedef struct { uint64_t sum; int64_t lo, hi; } affine_part_t;
typedef struct {
    const int64_t* data;
    int64_t len, grain;
    affine_part_t* parts;
} affine_scan_t;

static void affine_part_fn(void* ctx, uint32_t wid, int64_t start, int64_t end) {
    affine_scan_t* s = ctx;
    int64_t off = start * s->grain, n = s->len - off;
    if (n > s->grain) n = s->grain;
    const int64_t* data = s->data + off;
    affine_part_t p = { 0, INT64_MAX, INT64_MIN };
    for (int64_t i = 0; i < n; i++) {
        int64_t x = data[i];
        p.sum += (uint64_t)x;
        if (x < p.lo) p.lo = x;
        if (x > p.hi) p.hi = x;
    }
    s->parts[start] = p;
}

static bool affine_i64_scan(affine_sum_cache_entry_t* ce) {
    affine_part_t parts[64];
    affine_scan_t s = { ce->data, ce->len, ce->len, parts };
    ray_pool_t* pool = ce->len >= RAY_PARALLEL_THRESHOLD ? ray_pool_get() : NULL;
    uint32_t nt = 1;
    if (ray_pool_par_dispatch_ok(pool, ce->len, RAY_PARALLEL_THRESHOLD)) {
        nt = ray_pool_total_workers(pool);
        if (nt > sizeof(parts)/sizeof(parts[0])) nt = sizeof(parts)/sizeof(parts[0]);
        s.grain = 1 + (ce->len - 1) / nt;
        nt = (uint32_t)(1 + (ce->len - 1) / s.grain);
        ray_pool_dispatch_n(pool, affine_part_fn, &s, nt);
        if (ray_interrupted() || atomic_load_explicit(&pool->cancelled, memory_order_acquire))
            return false;
    } else {
        affine_part_fn(&s, 0, 0, 1);
    }
    affine_part_t total = parts[0];
    for (uint32_t i = 1; i < nt; i++) {
        total.sum += parts[i].sum;
        if (parts[i].lo < total.lo) total.lo = parts[i].lo;
        if (parts[i].hi > total.hi) total.hi = parts[i].hi;
    }
    ce->sum_i = (int64_t)total.sum;
    ce->lo = total.lo;
    ce->hi = total.hi;
    return true;
}

/* Borrow the ordinary addition's evaluated operands; only a syntactic
 * integer literal qualifies. NULL declines without consuming either ref. */
static bool affine_literal(ray_t* x) {
    return (x->type == -RAY_I64 || x->type == -RAY_I32 ||
            x->type == -RAY_I16 || x->type == -RAY_U8) && !RAY_ATOM_IS_NULL(x);
}

static ray_t* try_sum_affine(ray_t* vec, ray_t* literal) {
    if (vec->type != RAY_I64 || ray_vec_may_have_nulls(vec) ||
        ray_arith_type(vec->type, -literal->type) != RAY_I64)
        return NULL;
    affine_sum_cache_entry_t ce;
    if (!affine_sum_cache_lookup(vec, &ce)) {
        memset(&ce, 0, sizeof(ce));
        ce.vec = vec;
        ce.data = ray_data(vec);
        ce.len = vec->len;
        ce.type = vec->type;
        ce.attrs = vec->attrs;
        if (!ray_idx_int_bounds(vec, &ce.lo, &ce.hi)) {
            if (!affine_i64_scan(&ce)) {
                return ray_error("cancel", "interrupted");
            }
        } else {
            ray_t* sum = ray_sum_fn(vec);
            if (!sum || RAY_IS_ERR(sum)) {
                return sum ? sum : ray_error("type", "sum: answered no value");
            }
            sum = materialize_owned_value(sum);
            if (!sum || RAY_IS_ERR(sum)) {
                return sum ? sum : ray_error("type", "sum: answered no value");
            }
            ce.sum_i = sum->i64;
            ray_release(sum);
        }
        affine_sum_cache_store(vec, &ce);
    }

    {
        /* Only MIN - c (mod 2^64) adds to the null sentinel. Ordinary
         * wrap is safe, but sum must skip rows that produce MIN. */
        int64_t c = as_i64(literal);
        int64_t hit = (int64_t)((uint64_t)INT64_MIN - (uint64_t)c);
        if (ce.lo <= hit && hit <= ce.hi) {
            int64_t total = 0;
            for (int64_t i = 0; i < vec->len; i++) {
                int64_t x = ray_vec_get_i64(vec, i);
                if (x != hit) total = wrap_add_i64(total, wrap_add_i64(x, c));
            }
            return make_i64(total);
        }
    }
    int64_t n = vec->len;
    int64_t out = wrap_add_i64(ce.sum_i, wrap_mul_i64(as_i64(literal), n));
    return make_i64(out);
}

/* ══════════════════════════════════════════
 * Error handling: try / raise
 * ══════════════════════════════════════════ */

/* The pending (raise x) value lives on the per-thread VM
 * (__VM->raise_val) — it must survive the unwind across any number of
 * bytecode invocations on this thread's stack. */

/* The marker ray_return_fn raises: an error whose code is "return".  The
 * value travels in __VM->return_val; ray_take_return turns both back into
 * the value at a lambda's call boundary. */
static inline bool is_return_marker(ray_t* e) {
    return e && RAY_IS_ERR(e) && e->slen == 6 && memcmp(e->sdata, "return", 6) == 0;
}
static ray_t* ray_take_return(ray_t* marker) {
    ray_error_free(marker);
    ray_t* val = __VM->return_val;
    __VM->return_val = NULL;
    if (!val) { val = RAY_NULL_OBJ; ray_retain(val); }
    return val;
}

/* (raise value) — raise an error with the given value */
ray_t* ray_raise_fn(ray_t* val) {
    /* Retain before release (#1946): re-raising the value the VM holds, its
     * only reference, would free it first. */
    ray_t* old = __VM->raise_val;
    if (old != val) {
        __VM->raise_val = val;
        ray_retain(val);
        if (old) ray_release(old);
    }
    return ray_error("domain", NULL);
}

/* The errors both engines raise for the same mistake, so that their text,
 * which a `try` handler reads as msg, doesn't depend on whether the code
 * was compiled. */
static ray_t* undefined_name_error(int64_t sym) {
    ray_t* s = ray_sym_str(sym);   /* borrowed */
    if (!s) return ray_error("name", "name: undefined name with no text (symbol %lld)", (long long)sym);
    return ray_error("name", "'%.*s' undefined", (int)ray_str_len(s), ray_str_ptr(s));
}

static ray_t* head_not_callable_error(int8_t type) {
    return ray_error("type", "head is not callable, got %s", ray_type_name(type));
}

/* A call whose head is a name holding a symbol (#2012): the symbol is not
 * looked up again as a name on either route. */
static ray_t* head_holds_symbol_error(int64_t name, int64_t sym) {
    ray_t* n = ray_sym_str(name);   /* borrowed */
    ray_t* s = ray_sym_str(sym);    /* borrowed */
    return ray_error("type", "head %.*s holds the symbol '%.*s, which is not callable",
                     n ? (int)ray_str_len(n) : 1, n ? ray_str_ptr(n) : "?",
                     s ? (int)ray_str_len(s) : 1, s ? ray_str_ptr(s) : "?");
}

/* An interpreted call of obj whose head, h as written, evaluated to the
 * symbol sym (owned, consumed): the function the symbol names, owned, or
 * NULL with *ret set to the answer.  A name holding a symbol is refused, as
 * compiled code refuses it (#2012); a symbol the head computes otherwise
 * (`(list 'f 1)`, `('f 1)`), or a dotted path reaches, names the function.
 * Under the literal fallback (a request's argument list, live or replayed
 * from a journal) the name's symbol is resolved as before, so a request
 * rebuilds the state it built when it ran, and an unknown name answers obj
 * itself. */
static ray_t* symbol_head_fn(ray_t* obj, ray_t* sym, ray_t** ret) {
    int literal_fallback = (obj->attrs & RAY_EVAL_LITERAL_FALLBACK) != 0;
    ray_t* h = ((ray_t**)ray_data(obj))[0];
    if (!literal_fallback && !(h->attrs & ATTR_QUOTED) && h->type == -RAY_SYM &&
        !ray_sym_is_dotted(h->i64)) {
        *ret = head_holds_symbol_error(h->i64, sym->i64);
        ray_release(sym);
        return NULL;
    }
    ray_env_widen_windows();   /* a name given at run time (#2757) */
    ray_t* fn = ray_env_resolve(sym->i64);
    if (!fn) fn = ray_env_query_only_head(sym->i64);   /* a call head (#1970) */
    if (!fn) {
        if (literal_fallback) {
            ray_release(sym);
            ray_retain(obj);
            *ret = obj; return NULL;
        }
        *ret = undefined_name_error(sym->i64);
        ray_release(sym);
        return NULL;
    }
    /* env_resolve may also surface a real error (e.g. nyi from a
     * dotted-target deref) — propagate it directly. */
    if (RAY_IS_ERR(fn)) {
        const char* code = ray_err_code(fn);
        if (literal_fallback && code && strcmp(code, "name") == 0) {
            ray_release(sym);
            ray_error_free(fn);
            ray_retain(obj);
            *ret = obj; return NULL;
        }
        ray_release(sym); *ret = fn; return NULL;
    }
    ray_release(sym);
    return fn;   /* env_resolve hands back an owned ref; no extra retain. */
}

/* OP_SYMHEAD's call: the AST of a compiled call whose head gave the symbol
 * sym, with sym as its literal head, so the tree walker calls what the
 * symbol names (symbol_head_fn) with the arguments as written (#2026).
 * Owned. */
static __attribute__((noinline, cold)) ray_t* vm_symbol_call(ray_t* sym, ray_t* ast) {
    ray_t* q = ray_sym(sym->i64);
    if (!q || RAY_IS_ERR(q)) return q;
    q->attrs |= ATTR_QUOTED;
    ray_t** es = (ray_t**)ray_data(ast);
    ray_t* call = ray_list_new(ast->len);
    if (call && !RAY_IS_ERR(call)) call = ray_list_append(call, q);
    for (int64_t i = 1; i < ast->len && call && !RAY_IS_ERR(call); i++)
        call = ray_list_append(call, es[i]);
    ray_release(q);
    return call;
}

static ray_t* vm_prof_eval(ray_t* ast, ray_t* self, int32_t ip);


/* OP_CLEARENV: the n slots from *slots are released and emptied, a scoped
 * `do`'s locals as it ends, or as it starts again in a loop (#2060). */
static __attribute__((noinline, cold)) void vm_clear_slots(ray_t** slots, uint8_t n) {
    if (RAY_UNLIKELY(n == 0)) {   /* a spill end (#2081) */
        ray_env_spill_end(slots);
        return;
    }
    for (uint8_t i = 0; i < n; i++) {
        if (slots[i]) ray_release(slots[i]);
        slots[i] = NULL;
    }
}

/* OP_LOADENVC: spec is the name then its visible slots, innermost first
 * (#2060), among them, as 256 + its slot, the spill slot of each open `do`
 * whose window may bind the name (#2081).  The first bound one is the
 * value, as the tree walker finds the innermost frame binding the name:
 * a spill slot's binding is the name's in the spill frame it records
 * (ray_env_spill_get).  With none bound, the name resolves as an empty
 * `let` slot's does, or, for a closure's capture (the name given as
 * -1 - name), is NULL.  The value goes in *out, its row flag in
 * *out_rows, and NULL is returned; or the error, owned. */
static __attribute__((noinline, cold)) ray_t* vm_load_shadowed(ray_t* spec, ray_t** slots,
                                                               uint8_t* rows, ray_t** out,
                                                               uint8_t* out_rows) {
    const int64_t* ids = (const int64_t*)ray_data(spec);
    for (int64_t i = 1; i < spec->len; i++) {
        if (ids[i] >= 256) {
            ray_t* sv = NULL;
            int got = ray_env_spill_get(slots[ids[i] - 256], ids[0] < 0 ? -1 - ids[0] : ids[0],
                                        &sv, out_rows);
            if (got < 0) return sv;
            if (got == 0) continue;
            *out = sv;
            return NULL;
        }
        ray_t* val = slots[ids[i]];
        if (!val) continue;
        if (ray_is_lazy(val)) {
            val = ray_lazy_materialize(val);
            slots[ids[i]] = NULL;
            if (!val || RAY_IS_ERR(val))
                return val ? val : ray_error("type", "lambda: a lazy local answered no value");
            slots[ids[i]] = val;
        }
        ray_retain(val);
        *out = val;
        *out_rows = rows[ids[i]];
        return NULL;
    }
    if (ids[0] < 0) {   /* a capture's: the slot stays empty */
        *out = NULL;
        *out_rows = 0;
        return NULL;
    }
    uint8_t val_rows = 0;
    ray_t* val = ray_env_resolve_compiled(ids[0], &val_rows);
    if (!val) return undefined_name_error(ids[0]);
    if (RAY_IS_ERR(val)) return val;
    *out = val;
    *out_rows = val_rows;
    return NULL;
}

/* A window's sync failed (#2081): the call's result, a value or an error,
 * is let go, and the sync's error (owned) is the window's. */
static __attribute__((noinline, cold)) ray_t* vm_window_sync_failed(ray_t* err, ray_t* res) {
    if (res && RAY_IS_ERR(res)) ray_error_free(res);
    else if (res) ray_release(res);
    return err;
}

/* OP_SYMHEAD once the head, *top on the stack, gave a symbol (#2026): ops
 * are its operands, slots and rows the frame's locals, at the opcode's
 * offset.  The call runs on the tree walker in a window binding the locals,
 * as an OP_SCOPE_EVAL window does, and the locals take back what it left in
 * them.  The result replaces the head in *top, its row flag in *top_rows,
 * and NULL is returned; or the error, owned, with *top cleared. */
/* Does `fn` read names given at run time: eval, resolve (#2785)? */
static inline bool vm_fn_reads_names(const ray_t* fn) {
    if (fn->type == RAY_UNARY) return (void*)(uintptr_t)fn->i64 == (void*)ray_eval_builtin_fn;
    return fn->type == RAY_VARY && (void*)(uintptr_t)fn->i64 == (void*)ray_resolve_fn;
}

/* Does the value `v` a closure's call head reaches hold eval or resolve
 * (#2785)?  A name held as a symbol ({e: eval}) is called by that name
 * (#2026). */
static __attribute__((noinline)) bool closure_value_reads_names(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return false;
    if (v->type == -RAY_SYM) {
        if (v->i64 == ray_sym_intern("eval", 4) || v->i64 == ray_sym_intern("resolve", 7)) return true;
        v = ray_env_get_global(v->i64);
        if (!v || RAY_IS_ERR(v)) return false;
    }
    return vm_fn_reads_names(v);
}

/* Is the global of the plain name `sym` a builtin other than eval or
 * resolve?  It stays one, so need not be looked at again, while
 * g_builtin_epoch stands: rebinding a global that holds a builtin moves
 * it. */
bool ray_closure_head_stable(int64_t sym) {
    ray_t* v = ray_env_get_global(sym);
    return v && !RAY_IS_ERR(v) && (v->type == RAY_UNARY || v->type == RAY_BINARY || v->type == RAY_VARY) &&
           !vm_fn_reads_names(v);
}

/* Does the name `sym` a closure's body calls hold eval or resolve as the
 * closure is made (#2785)?  `local` is the local of that name (of its first
 * segment, for a dotted name: `flags` RAY_CLO_HEAD_DOTTED) the closure can
 * see then, NULL for none: the name is then a global, passed over when it
 * is a builtin that stays one (RAY_CLO_HEAD_STABLE, `stable`).  A closure
 * made beside such a name keeps every local it can see, as eval by its own
 * name makes it do. */
static inline bool closure_head_reads_names(ray_t* local, int64_t sym, int64_t flags, bool stable) {
    if (!(flags & RAY_CLO_HEAD_DOTTED)) {
        if (local) return closure_value_reads_names(local);
        if (stable && (flags & RAY_CLO_HEAD_STABLE)) return false;
        ray_t* v = ray_env_get_global(sym);
        /* only a builtin or a name can be eval or resolve */
        return v && (v->type == RAY_UNARY || v->type == RAY_VARY || v->type == -RAY_SYM) &&
               closure_value_reads_names(v);
    }
    const int64_t* segs = NULL;
    int nseg = ray_sym_segs(sym, &segs);
    ray_t* v;
    if (!local) v = ray_env_global_path(sym);
    else {
        v = local;
        for (int i = 1; v && i < nseg; i++) {
            ray_t* next = ray_container_probe_sym(v, segs[i]);
            if (next && RAY_IS_ERR(next)) { ray_error_free(next); return false; }
            v = next;
        }
    }
    return closure_value_reads_names(v);
}

/* The names a closure's body calls (`heads`, I64), as the table
 * closure_calls_reader reads (RAY_CLO_HEAD_STABLE), its slots -1.
 * NULL on allocation failure. */
static ray_t* closure_heads_table(ray_t* heads) {
    ray_t* t = ray_vec_new(RAY_I64, 2 + heads->len * 3);
    if (!t || RAY_IS_ERR(t)) { ray_error_free(t); return NULL; }   /* its error, ours */
    int64_t* o = (int64_t*)ray_data(t);
    o[0] = (int64_t)atomic_load_explicit(&g_builtin_epoch, memory_order_acquire);
    o[1] = 0;
    const int64_t* hs = (const int64_t*)ray_data(heads);
    for (int64_t i = 0; i < heads->len; i++) {
        int64_t h = hs[i];
        const int64_t* segs = NULL;
        bool dotted = ray_sym_is_dotted(h) && ray_sym_segs(h, &segs) > 1;
        int64_t fl = dotted ? RAY_CLO_HEAD_DOTTED : ray_closure_head_stable(h) ? RAY_CLO_HEAD_STABLE : 0;
        o[2 + i * 3] = -1;
        o[3 + i * 3] = h;
        o[4 + i * 3] = fl;
        o[1] += fl != RAY_CLO_HEAD_STABLE;
    }
    t->len = 2 + heads->len * 3;
    return t;
}

/* A head table (RAY_CLO_HEAD_STABLE) whose epoch `now` has moved past and
 * whose heads hold no eval or resolve: stamped `now` again when every head
 * it marks a builtin still is one, so the next closure need not look.  The
 * table may be a constant shared by threads: the stamp is written
 * atomically, and a lost write only costs a later closure another look. */
static __attribute__((noinline, cold)) void closure_heads_restamp(ray_t* heads, int64_t now) {
    int64_t* hs = (int64_t*)ray_data(heads);
    for (int64_t i = 2; i + 2 < heads->len; i += 3)
        if (hs[i + 2] == RAY_CLO_HEAD_STABLE && !ray_closure_head_stable(hs[i + 1])) return;
    __atomic_store_n(&hs[0], now, __ATOMIC_RELAXED);
}

/* The window (a constant of `fn`) the call opcode at `at` recorded for eval
 * or resolve reached through a name (compile.c win_append), or NULL. */
static __attribute__((noinline, cold)) ray_t* vm_call_window(ray_t* fn, int32_t at, ray_t** cpool) {
    if (!fn || !LAMBDA_BC(fn)) return NULL;
    int32_t idx = ray_bc_window(LAMBDA_BC(fn), at);
    if (idx < 0 || idx >= ray_len(LAMBDA_CONSTS(fn))) return NULL;
    ray_t* w = cpool[idx];
    return w && w->type == RAY_I64 ? w : NULL;
}

static __attribute__((noinline, cold)) ray_t* vm_symhead_call(const uint8_t* ops, ray_t** cpool,
                                                              ray_t** slots, uint8_t* rows, ray_t* self,
                                                              int32_t at, ray_t** top, uint8_t* top_rows) {
    ray_t* ast = cpool[(ops[0] << 8) | ops[1]];
    ray_t* syms = cpool[(ops[2] << 8) | ops[3]];
    ray_t* h = *top;
    ray_t* call = vm_symbol_call(h, ast);   /* the literal head and the arguments */
    *top = NULL;
    ray_release(h);
    if (!call || RAY_IS_ERR(call)) return call ? call : ray_error("oom", NULL);
    const int64_t* ids = (const int64_t*)ray_data(syms);
    int32_t n = (int32_t)syms->len;
    if (ray_env_scope_bind(ids, n, slots, rows, self) != RAY_OK) {
        ray_release(call);
        return ray_error("limit", "stack overflow");
    }
    ray_env_mark_eval_window();
    ray_t* res = RAY_UNLIKELY(ray_callprof_on()) ? vm_prof_eval(call, self, at) : ray_eval(call);
    uint8_t res_rows = vrows_from(g_eval_rows);
    ray_release(call);
    ray_t* before[256];
    int32_t nsync = n < 256 ? n : 256;
    for (int32_t i = 0; i < nsync; i++) before[i] = slots[i];
    ray_t* serr = ray_env_scope_sync(ids, n, slots);
    /* the window's names could not be kept: its error stands */
    if (RAY_UNLIKELY(serr != NULL)) return vm_window_sync_failed(serr, res);
    /* a local rebound in the window has unknown provenance */
    for (int32_t i = 0; i < nsync; i++) if (slots[i] != before[i]) rows[i] = 2;
    if (!res || RAY_IS_ERR(res)) return res ? res : ray_error("oom", NULL);
    *top = res;
    *top_rows = res_rows;
    return NULL;
}

/* OP_LOADB's check once g_builtin_epoch has moved past the site's stamp:
 * site is {stamp, builtin, name}.  While the name's global still holds the
 * builtin, and no `let` in a frame still on a stack binds the name, the
 * site is restamped with the epoch read before the global (a write, or such
 * a `let`, moves the epoch after its value is in place) and the builtin is
 * the head.  Otherwise the name was rebound, deleted or shadowed, and the
 * head is what it resolves to now, as a name bound to anything else
 * resolves (OP_RESOLVEH); the site stays unstamped, so every run reads it
 * again (#2038).
 * Owned; an error when the name is bound nowhere. */
static ray_t* vm_baked_head(int64_t* site, uint8_t* rows) {
    int64_t epoch = (int64_t)atomic_load_explicit(&g_builtin_epoch, memory_order_acquire);
    ray_t* baked = (ray_t*)(uintptr_t)site[1];
    if (ray_env_global_path(site[2]) == baked && !ray_env_shadowed(site[2])) {
        __atomic_store_n(&site[0], epoch, __ATOMIC_RELAXED);
        ray_retain(baked);
        return baked;
    }
    ray_t* val = ray_env_resolve_compiled(site[2], rows);
    if (!val) val = ray_env_query_only_head(site[2]);
    if (!val) return undefined_name_error(site[2]);
    return val;
}

/* A compiled call's head, at the call opcode at ip, gave a value no call
 * takes: when the head is a name (the compiler kept it against the opcode)
 * that found a query's column, the builtin of that name, owned, which wins
 * over the column in head position (ray_env_head_builtin, #2072); NULL
 * otherwise.  Reached only past every callable head. */
static __attribute__((noinline, cold)) ray_t* vm_head_builtin(ray_t* fn, int32_t ip) {
    int kind = RAY_BC_HEAD_NAME;
    int64_t name = fn && fn->type == RAY_LAMBDA ? ray_bc_head(LAMBDA_BC(fn), ip, &kind) : 0;
    if (!name || kind == RAY_BC_HEAD_LOCAL) return NULL;   /* a parameter or a `let` is what it holds */
    if (kind == RAY_BC_HEAD_NAME) return ray_env_head_builtin(name, true);
    /* a capture: only one of a query's column, while that query is the
     * innermost one, as the tree walker's frame holds it (colcap) */
    ray_t* cap = LAMBDA_CLOSURE(fn);
    ray_t* flags = LAMBDA_CAPROWS(fn);
    ray_t* keys = cap && cap->type == RAY_DICT ? ray_dict_keys(cap) : NULL;
    if (!keys || keys->type != RAY_SYM || !flags || flags->type != RAY_U8 || flags->len != keys->len ||
        !LAMBDA_CAPQ(fn) || LAMBDA_CAPQ(fn) != ray_env_query_serial())
        return NULL;
    for (int64_t k = 0; k < keys->len; k++)
        if (ray_read_sym(ray_data(keys), k, RAY_SYM, keys->attrs) == name)
            return (((const uint8_t*)ray_data(flags))[k] & RAY_CAP_COLUMN) ? ray_env_builtin_global(name) : NULL;
    return NULL;
}

/* A compiled call's head is not callable.  The compiler kept the name the
 * head was against the call opcode at ip: a name holding a symbol says so
 * (#2012). */
static ray_t* vm_head_not_callable(ray_t* head, ray_t* fn, int32_t ip) {
    int64_t name = head->type == -RAY_SYM && fn && fn->type == RAY_LAMBDA
        ? ray_bc_head_name(LAMBDA_BC(fn), ip) : 0;
    return name ? head_holds_symbol_error(name, head->i64)
                : head_not_callable_error(head->type);
}

/* (.sys.trust f), (.sys.trust 'name), (.sys.trust ['a 'b]): mark lambdas
 * trusted.  A call to one from restricted code (-U) runs its body, and
 * whatever the body calls, with the restriction lifted and isolated from
 * the caller's scope frames and query (lambda_lifts).
 * The builtin is restricted itself, so only unrestricted code, a boot
 * script, can mark.  The mark lives on the lambda object: ser/de and IPC
 * do not carry it (a journal snapshot does, ray_serde_keep_marks), a
 * closure the body makes does not get it, and a lambda a request builds
 * has none.  A name means the global bound to it, as at
 * the top level, never a local of the caller, and is not dotted; each
 * must hold a lambda, or none is marked.  Returns its
 * argument. */
ray_t* ray_sys_trust_fn(ray_t* x) {
    if (x->type == RAY_LAMBDA) {
        /* Already trusted under a name: it keeps that identity. */
        if (!(LAMBDA_TRUSTED(x) & 1)) {
            uint64_t ident = trust_identity(x, -1);
            if (!ident) return ray_error("domain", ".sys.trust: the lambda cannot be serialized, so it has no identity");
            LAMBDA_TRUSTED(x) = ident;
        }
        ray_retain(x);
        return x;
    }
    if (x->type != -RAY_SYM && x->type != RAY_SYM)
        return ray_error("type", ".sys.trust: expected a lambda or the names of lambdas, got %s",
                         ray_type_name(x->type));
    int64_t n = x->type == -RAY_SYM ? 1 : x->len;
    /* Look the names up with every frame hidden, as at the top level. */
    int32_t scope_base = ray_env_isolate_begin();
    ray_t* err = NULL;
    uint64_t ident_buf[16];
    uint64_t* idents = n <= 16 ? ident_buf : (uint64_t*)ray_sys_alloc((size_t)n * sizeof(uint64_t));
    if (!idents) { ray_env_isolate_end(scope_base); return ray_error("oom", NULL); }
    for (int pass = 0; pass < 2 && !err; pass++) {
        for (int64_t i = 0; i < n; i++) {
            int64_t id = x->type == -RAY_SYM ? x->i64
                                             : ray_read_sym(ray_data(x), i, RAY_SYM, x->attrs);
            ray_t* fn = ray_env_get(id);   /* borrowed */
            if (pass == 1) { LAMBDA_TRUSTED(fn) = idents[i]; continue; }
            if (!fn) { err = undefined_name_error(id); break; }
            if (fn->type != RAY_LAMBDA) {
                ray_t* s = ray_sym_str(id);   /* borrowed */
                err = ray_error("type", ".sys.trust: '%.*s' is %s, not a lambda",
                                s ? (int)ray_str_len(s) : 0, s ? ray_str_ptr(s) : "",
                                ray_type_name(fn->type));
                break;
            }
            /* One object, one name: its identity includes the name, and
             * recovery gives each binding the identity of its own name, so
             * a second name would not replay. */
            /* A dotted name's lambda sits in a dict, which a snapshot loads
             * without the name: its identity would not survive recovery.
             * Such a lambda is trusted as a value. */
            if (ray_sym_is_dotted(id)) {
                ray_t* s = ray_sym_str(id);   /* borrowed */
                err = ray_error("domain", ".sys.trust: '%.*s' is a dotted name; trust the lambda as a value",
                                s ? (int)ray_str_len(s) : 0, s ? ray_str_ptr(s) : "");
                break;
            }
            idents[i] = trust_identity(fn, id);
            if (!idents[i]) {
                ray_t* s = ray_sym_str(id);   /* borrowed */
                err = ray_error("domain", ".sys.trust: the lambda '%.*s' holds cannot be serialized, so it has no identity",
                                s ? (int)ray_str_len(s) : 0, s ? ray_str_ptr(s) : "");
                break;
            }
            bool second = (LAMBDA_TRUSTED(fn) & 1) && LAMBDA_TRUSTED(fn) != idents[i];
            for (int64_t k = 0; k < i && !second; k++) {
                int64_t prev = ray_read_sym(ray_data(x), k, RAY_SYM, x->attrs);
                second = prev != id && ray_env_get(prev) == fn;
            }
            if (second) {
                ray_t* s = ray_sym_str(id);   /* borrowed */
                err = ray_error("domain", ".sys.trust: the lambda '%.*s' holds is trusted under another name",
                                s ? (int)ray_str_len(s) : 0, s ? ray_str_ptr(s) : "");
                break;
            }
        }
    }
    ray_env_isolate_end(scope_base);
    if (idents != ident_buf) ray_sys_free(idents);
    if (err) return err;
    ray_retain(x);
    return x;
}

/* Dispose of a construction temporary that was not handed on: an error is
 * freed (errors are not refcounted, so ray_release would leave it
 * allocated), anything else released. */
static void try_drop(ray_t* v) {
    if (RAY_IS_ERR(v)) ray_error_free(v);
    else ray_release(v);
}

/* ===== A caught error's frames: the try dict's `trace` =====
 *
 * The frames the uncaught report would have printed for the error, from
 * its point up to the `try`, innermost first: the frames inner unwinds
 * recorded on the VM (lambdas a builtin called back, call sites the tree
 * walker saw), then, at a compiled trap, the trapping body's own frame
 * and the calls made inside the `try`.  Each is the dict
 * {file: "f.rfl" line: 3 col: 12}, located as the report locates it
 * (ray_nfo_locate); at most TRY_TRACE_MAX of them, and then {more: n} for
 * the n left out.  Built only for a handler that is a function: nothing
 * runs before an error, and a plain-value handler reads no error value. */
#define TRY_TRACE_MAX 16

/* The keys' ids hold for the symbol table's lifetime: one lookup each per
 * table, not per catch.  An epoch of 0 is no table yet. */
static _Thread_local struct {
    uint64_t epoch;
    int64_t code, msg, usage, trace, remote, file, line, col, more, hidden;
} try_keys;

static bool try_key_id(int64_t* id, const char* name) {
    *id = ray_sym_intern(name, strlen(name));
    return *id >= 0;
}

static bool try_keys_ready(void) {
    uint64_t epoch = ray_sym_epoch();
    if (try_keys.epoch == epoch && epoch) return true;
    bool ok = try_key_id(&try_keys.code, "code") && try_key_id(&try_keys.msg, "msg") &&
              try_key_id(&try_keys.usage, "usage") && try_key_id(&try_keys.trace, "trace") &&
              try_key_id(&try_keys.file, "file") && try_key_id(&try_keys.line, "line") &&
              try_key_id(&try_keys.col, "col") && try_key_id(&try_keys.more, "more") &&
              try_key_id(&try_keys.remote, "remote") && try_key_id(&try_keys.hidden, "hidden");
    try_keys.epoch = ok ? epoch : 0;
    return ok;
}

/* The keys [file line col] every frame dict shares: one vector per thread,
 * made again when the symbol table is (its ids change), and dropped when
 * the thread's heap is handed on or torn down (ray_try_trace_keys_clear).
 * A reference to it, owned, or NULL. */
static _Thread_local ray_t*   try_frame_keys_vec;
static _Thread_local uint64_t try_frame_keys_epoch;

void ray_try_trace_keys_clear(void) {
    if (try_frame_keys_vec) ray_release(try_frame_keys_vec);
    try_frame_keys_vec = NULL;
    try_frame_keys_epoch = 0;
}

static ray_t* try_frame_keys(void) {
    if (!try_keys_ready()) return NULL;
    if (!try_frame_keys_vec || try_frame_keys_epoch != try_keys.epoch) {
        ray_t* k = ray_sym_vec_new(RAY_SYM_W64, 3);
        if (RAY_IS_ERR(k)) { ray_error_free(k); return NULL; }
        int64_t* id = (int64_t*)ray_data(k);
        id[0] = try_keys.file; id[1] = try_keys.line; id[2] = try_keys.col;
        k->len = 3;
        ray_try_trace_keys_clear();
        try_frame_keys_vec = k;
        try_frame_keys_epoch = try_keys.epoch;
    }
    ray_retain(try_frame_keys_vec);
    return try_frame_keys_vec;
}

typedef struct {
    ray_t*  frames;   /* RAY_LIST of up to TRY_TRACE_MAX + 2 dicts, NULL before the first */
    ray_t*  keys;     /* [file line col], shared by the frame dicts */
    int64_t more;     /* frames past TRY_TRACE_MAX */
    int64_t hidden;   /* frames a restricted server leaves out (ray_error_reply_trace) */
    int64_t hidden_at;/* where their marker goes: the first one's place */
    bool    failed;   /* an allocation failed: the error goes without a trace */
} try_trace_t;

/* A dict of `n` keys and values, the values taken over; NULL (everything
 * released) on a failure. */
static ray_t* try_trace_dict(ray_t* keys, ray_t** v, int n) {
    ray_t* vals = ray_list_new(n);
    bool ok = vals && !RAY_IS_ERR(vals);
    for (int i = 0; i < n; i++) ok = ok && v[i] && !RAY_IS_ERR(v[i]);
    if (!ok) {
        for (int i = 0; i < n; i++) try_drop(v[i]);
        try_drop(vals);
        ray_release(keys);
        return NULL;
    }
    for (int i = 0; i < n; i++) ((ray_t**)ray_data(vals))[i] = v[i];
    vals->len = n;
    ray_t* d = ray_dict_new(keys, vals);   /* consumes keys and vals, failing too */
    if (RAY_IS_ERR(d)) { ray_error_free(d); return NULL; }
    return d;
}

/* Add the frame at `loc`.  `file` (borrowed) is its file name's string
 * when there is one, which the frame then holds a reference to; else the
 * name is copied from loc. */
static void try_trace_add(try_trace_t* t, ray_t* file, const ray_frame_loc_t* loc) {
    if (t->failed) return;
    int64_t n = t->frames ? t->frames->len : 0;
    if (n >= TRY_TRACE_MAX) { t->more++; return; }
    if (!t->frames) {
        t->frames = ray_list_new(TRY_TRACE_MAX + 2);
        t->keys = try_frame_keys();
        if (RAY_IS_ERR(t->frames) || !t->keys) { t->failed = true; return; }
    }
    ray_t* v[3];
    if (file && !RAY_IS_ERR(file) && file->type == -RAY_STR) { ray_retain(file); v[0] = file; }
    else v[0] = ray_str(loc->file, loc->file_len);
    v[1] = ray_i64(loc->line + 1);
    v[2] = ray_i64(loc->col + 1);
    ray_retain(t->keys);
    ray_t* d = try_trace_dict(t->keys, v, 3);
    if (!d) { t->failed = true; return; }
    ((ray_t**)ray_data(t->frames))[n] = d;
    t->frames->len = n + 1;
}

/* Add the frames an unwind recorded (__VM->trace, borrowed). */
static void try_trace_add_recorded(try_trace_t* t, ray_t* trace) {
    if (!trace || trace->type != RAY_LIST) return;
    ray_t** fs = (ray_t**)ray_data(trace);
    for (int64_t i = 0; i < trace->len && !t->failed; i++) {
        ray_t* f = fs[i];
        if (!f || f->type != RAY_LIST || ray_len(f) < 4) continue;
        ray_t** fe = (ray_t**)ray_data(f);   /* not-a-table: a frame */
        if (!fe[0] || fe[0]->i64 == 0) continue;
        /* Past the cap only the count is wanted. */
        if (t->frames && t->frames->len >= TRY_TRACE_MAX) { t->more++; continue; }
        ray_frame_loc_t loc;
        if (ray_error_frame_locate(f, &loc)) try_trace_add(t, fe[1], &loc);
    }
}

/* Add the frame of lambda `fn` stopped at bytecode `ip`, as add_error_frame
 * would record it for the report. */
static void try_trace_add_fn(try_trace_t* t, ray_t* fn, int32_t ip) {
    if (t->failed || !fn || fn->type != RAY_LAMBDA) return;
    ray_t* dbg = LAMBDA_DBG(fn);
    ray_t* nfo = LAMBDA_NFO(fn);
    if (!dbg && !nfo) return;
    ray_span_t span = {0};
    if (dbg) span = ray_bc_dbg_get(dbg, ip);
    if (span.id == 0) return;
    if (t->frames && t->frames->len >= TRY_TRACE_MAX) { t->more++; return; }
    ray_t* file = nfo ? NFO_FILENAME(nfo) : NULL;
    bool has_file = file && !RAY_IS_ERR(file);
    ray_frame_loc_t loc;
    ray_nfo_locate(has_file ? ray_str_ptr(file) : "<unknown>", has_file ? ray_str_len(file) : 9,
                   nfo ? NFO_SOURCE(nfo) : NULL, span, -1, &loc);
    try_trace_add(t, has_file ? file : NULL, &loc);
}

/* The trace list, owned, or NULL when there is no frame (or no memory for
 * one: the handler then gets the error without it). */
/* A one-key marker {key: n}, or NULL. */
static ray_t* try_trace_marker(int64_t key, int64_t n) {
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 1);
    ray_t* v[1] = { ray_i64(n) };
    if (RAY_IS_ERR(keys)) {
        try_drop(v[0]);
        ray_error_free(keys);
        return NULL;
    }
    ((int64_t*)ray_data(keys))[0] = key;
    keys->len = 1;
    return try_trace_dict(keys, v, 1);
}

static ray_t* try_trace_finish(try_trace_t* t) {
    ray_t* frames = t->frames;
    if (!frames && t->hidden > 0 && !t->failed) {
        /* Only hidden frames: the list holds just their marker. */
        frames = t->frames = ray_list_new(TRY_TRACE_MAX + 2);
        if (RAY_IS_ERR(frames) || !try_keys_ready()) t->failed = true;
    }
    if (!t->failed && frames && t->hidden > 0) {
        ray_t* d = try_trace_marker(try_keys.hidden, t->hidden);
        if (d) {
            ray_t** fs = (ray_t**)ray_data(frames);
            int64_t at = t->hidden_at < frames->len ? t->hidden_at : frames->len;
            memmove(fs + at + 1, fs + at, (size_t)(frames->len - at) * sizeof(ray_t*));
            fs[at] = d;
            frames->len++;
        } else t->failed = true;
    }
    if (!t->failed && frames && t->more > 0) {
        ray_t* d = try_trace_marker(try_keys.more, t->more);
        if (d) {
            ((ray_t**)ray_data(frames))[frames->len] = d;
            frames->len++;
        } else t->failed = true;
    }
    if (t->keys) try_drop(t->keys);
    if (t->failed || !frames || RAY_IS_ERR(frames) || frames->len == 0) {
        if (frames) try_drop(frames);
        return NULL;
    }
    return frames;
}

/* The frames a server sends back with the error a request raised (#1789):
 * the error trace its evaluation recorded, as `try` would hand them over.
 * A restricted server keeps only the frames in the request's own text and
 * puts one {hidden: n} in place of the rest, with no file, line or name of
 * the server's own code.  A frame is the request's own when its source is
 * `own`, the very object made for the request's text when it was parsed
 * (ray_eval_str_source; NULL for a request that was no text): by
 * identity, never by comparing text, so server-side text equal to the
 * request's stays hidden.  NULL when there is no frame. */
ray_t* ray_error_reply_trace(ray_t* own, bool restricted) {
    ray_t* trace = __VM ? __VM->trace : NULL;
    if (!trace || trace->type != RAY_LIST) return NULL;
    try_trace_t tt = {0};
    ray_t** fs = (ray_t**)ray_data(trace);
    for (int64_t i = 0; i < trace->len && !tt.failed; i++) {
        ray_t* f = fs[i];
        if (!f || f->type != RAY_LIST || ray_len(f) < 4) continue;
        ray_t** fe = (ray_t**)ray_data(f);   /* not-a-table: a frame */
        if (!fe[0] || fe[0]->i64 == 0) continue;
        if (restricted) {
            /* fe[3] holds a reference to the frame's source, and `own` is
             * held by the caller: two live objects, so equal addresses are
             * the same object. */
            if (!own || fe[3] != own) {
                if (tt.hidden++ == 0) tt.hidden_at = tt.frames ? tt.frames->len : 0;
                continue;
            }
        }
        if (tt.frames && tt.frames->len >= TRY_TRACE_MAX) { tt.more++; continue; }
        ray_frame_loc_t loc;
        if (ray_error_frame_locate(f, &loc)) try_trace_add(&tt, fe[1], &loc);
    }
    return try_trace_finish(&tt);
}

/* The value a `try` handler receives for an error the engine raised
 * itself (a (raise x) hands it x): the dict
 * {code: 'type msg: "cannot add i64 and sym"}, the code and message the
 * REPL prints for the error, msg "" when it carries none.  An error from a
 * builtin called with the wrong arguments also has `usage`, the call shape,
 * "(take <collection: ...> <count: ...>)": a field of its own, so that the
 * message is what the builtin wrote and nobody matches on a suffix.  An
 * error raised inside a function has `trace`, its frames (try_trace_t):
 * `trace`, owned, is taken over, and released if the dict cannot be built.
 * An error received from a server over IPC has `remote`, the server's
 * frames (ray_err_trace; borrowed, the dict takes a reference).
 * Called before the error is freed or the handler runs, since msg is
 * usually ray_error_msg(), the thread's last error message.  null, which
 * takes no allocation, if the dict cannot be built. */
static ray_t* try_error_value(const char* code, const char* msg, const char* usage,
                              ray_t* trace, ray_t* remote) {
    if (!code) code = "error";
    if (!msg) msg = "";
    if (usage && !*usage) usage = NULL;
    int nkeys = 2 + (usage ? 1 : 0) + (trace ? 1 : 0) + (remote ? 1 : 0);
    ray_t *sm, *su = NULL, *sc = NULL, *keys = NULL, *vals = NULL, *d;
    int64_t kv;
    /* The message first: a failure below makes an error of its own,
     * which overwrites the thread's last message. */
    sm = ray_str(msg, strlen(msg));
    if (RAY_IS_ERR(sm)) goto fail;
    if (usage) {
        su = ray_str(usage, strlen(usage));
        if (RAY_IS_ERR(su)) goto fail;   /* try_drop frees the error */
    }
    if (!try_keys_ready()) goto fail;
    kv = ray_sym_intern(code, strlen(code));
    if (kv < 0) goto fail;
    sc = ray_sym(kv);
    if (RAY_IS_ERR(sc)) goto fail;
    keys = ray_sym_vec_new(RAY_SYM_W64, nkeys);
    if (RAY_IS_ERR(keys)) goto fail;
    vals = ray_list_new(nkeys);
    if (RAY_IS_ERR(vals)) goto fail;
    /* Filled in place, vals taking sc, sm, su and trace over: nothing
     * between the allocations above and the dict's own can fail. */
    int64_t* kd = (int64_t*)ray_data(keys);
    ray_t** vd = (ray_t**)ray_data(vals);
    int k = 0;
    kd[k] = try_keys.code; vd[k++] = sc;
    kd[k] = try_keys.msg;  vd[k++] = sm;   /* not-a-table */
    if (usage) { kd[k] = try_keys.usage; vd[k++] = su; su = NULL; }
    if (trace) { kd[k] = try_keys.trace; vd[k++] = trace; trace = NULL; }
    if (remote) { kd[k] = try_keys.remote; vd[k++] = remote; ray_retain(remote); }
    keys->len = nkeys;
    vals->len = nkeys;
    d = ray_dict_new(keys, vals);   /* consumes keys and vals, failing too */
    if (!RAY_IS_ERR(d)) return d;
    ray_error_free(d);
    return RAY_NULL_OBJ;
fail:
    try_drop(sm);
    try_drop(su);
    try_drop(sc);
    try_drop(keys);
    try_drop(vals);
    if (trace) ray_release(trace);
    return RAY_NULL_OBJ;
}

#ifdef DEBUG
ray_t* ray_try_error_value_for_test(const char* code, const char* msg) {
    return try_error_value(code, msg, NULL, NULL, NULL);
}
#endif

ray_t* ray_error_value(ray_t* err) {
    if (!err || !RAY_IS_ERR(err)) return RAY_NULL_OBJ;
    return try_error_value(ray_err_code(err), ray_err_msg(err), NULL, NULL, ray_err_trace(err));
}

/* True when a `try` handler expression is a plain value: not a name or a
 * symbol (either can resolve to a function), not a call, not a function.
 * Such a handler is the result as it stands, so the error value it would
 * be handed is never read and need not be built.  Shared with the
 * compiler, which gives it a trap that pushes none (OP_TRAPV). */
bool ray_try_handler_is_value(ray_t* h) {
    if (!h || RAY_IS_ERR(h)) return false;
    return h->type != -RAY_SYM && h->type != RAY_LIST &&
           h->type != RAY_LAMBDA && h->type != RAY_UNARY;
}

/* Dispatch a `try` handler value against the error value.  A *callable*
 * handler (a lambda or a unary builtin) is invoked with the error and its
 * result returned; ANY other value is returned as-is as a fallback result.
 *
 * The fallback form exists because Rayfall lambdas do not capture closures,
 * so a handler lambda `(fn [e] outer)` cannot see an outer binding.  Passing
 * the value directly — evaluated in the current scope — is the only way to
 * surface an outer variable from the failure branch:
 *     ((fn [data] (try (raise "x") data)) 123)  ->  123
 *
 * Borrows both `handler` and `err_val`; returns a new owned ref. */
static ray_t* call_lambda_impl(ray_t* lambda, ray_t** call_args, int64_t argc,
                               bool query, uint64_t row_args, const uint8_t* marks, bool named,
                               int8_t* out_rows);

ray_t* ray_try_handle(ray_t* handler, ray_t* err_val) {
    if (handler->type == RAY_LAMBDA || handler->type == RAY_UNARY)
        return call_fn1(handler, err_val);   /* borrows err_val */
    ray_retain(handler);
    return handler;                          /* fallback value */
}

/* ray_try_handle that also reports the handler value's row provenance:
 * a lambda handler's result flag, -1 (unknown) for a builtin, and
 * `fallback_rows` for a plain fallback value. */
static ray_t* try_handle_rows(ray_t* handler, ray_t* err_val, int8_t fallback_rows, int8_t* rows) {
    *rows = -1;
    if (handler->type == RAY_LAMBDA) {
        ray_t* args[1] = { err_val };
        return call_lambda_impl(handler, args, 1, ray_active_query_table() != NULL, 0, NULL, true, rows);
    }
    if (handler->type == RAY_UNARY) {
        ray_t* v = call_fn1(handler, err_val);
        eval_marks_clear();
        return v;
    }
    g_eval_free = false;
    *rows = fallback_rows;
    ray_retain(handler);
    return handler;
}

/* The reads a compiled `try`'s failed body made, kept from its trap's
 * unwind (vm_error_cleanup) to its handler's call (OP_TRYH), which drops
 * them unless the handler reads the error (#3164). */
static _Thread_local uint64_t g_vm_try_drop;
static void try_drop_body_reads(ray_t* handler, uint64_t drop);
/* The VM's part, kept out of line so its dispatch loop touches none of
 * this thread-local state.  OP_TRAP's mark: the count and the global epoch,
 * their 32 low bits. */
static __attribute__((noinline)) uint64_t vm_trap_mark(void) {
    return (uint64_t)(uint32_t)ray_env_row_reads |
           (uint64_t)(uint32_t)atomic_load_explicit(&g_global_epoch, memory_order_relaxed) << 32;
}
/* vm_error_cleanup's: what the failed body read since `mark`
 * (ray_try_body_reads); a plain value handler (`value`) drops it at once,
 * any other at OP_TRYH. */
static __attribute__((noinline, cold)) void vm_trap_drop(uint64_t mark, bool value) {
    g_vm_try_drop = 0;
    if (RAY_LIKELY(ray_env_row_track_frame < 0)) return;
    if ((uint32_t)atomic_load_explicit(&g_global_epoch, memory_order_relaxed) != (uint32_t)(mark >> 32)) return;
    uint64_t drop = (uint32_t)((uint32_t)ray_env_row_reads - (uint32_t)mark);
    if (drop > ray_env_row_reads) return;
    if (value) ray_env_row_reads -= drop;
    else g_vm_try_drop = drop;
}
/* OP_TRYH's: `handler` drops the reads kept unless it reads the error. */
static __attribute__((noinline)) void vm_tryh_drop(ray_t* handler) {
    uint64_t drop = g_vm_try_drop;
    if (RAY_LIKELY(drop == 0)) return;
    g_vm_try_drop = 0;
    try_drop_body_reads(handler, drop);
}

/* (try expr handler) — evaluate expr; on error, dispatch the (evaluated)
 * handler via ray_try_handle (callable → invoked with the error value;
 * otherwise returned as a fallback value).
 * Special form: receives unevaluated args. */
ray_t* ray_try_fn(ray_t* expr, ray_t* handler_expr) {
    uint64_t reads = ray_env_row_reads;
    uint64_t ge = atomic_load_explicit(&g_global_epoch, memory_order_relaxed);
    ray_t* r = ray_eval(expr);
    if (RAY_UNLIKELY(r && RAY_IS_ERR(r)) && !is_return_marker(r))
        return ray_try_finish_reads(r, handler_expr, ray_try_body_reads(reads, ge));
    return ray_try_finish(r, handler_expr);
}

/* What a failed `try` body read of the counted frame (ray_env_row_reads,
 * #3164), given the count and the global epoch when it began: the reads
 * its handler drops when it never sees what the body raised
 * (try_drop_body_reads).  None when nothing is counted, or when the body
 * wrote a global: a value it kept there, (set N (sum (eval 'v))), carries
 * what it read on to the handler. */
uint64_t ray_try_body_reads(uint64_t reads, uint64_t ge) {
    if (RAY_LIKELY(ray_env_row_track_frame < 0)) return 0;
    if (atomic_load_explicit(&g_global_epoch, memory_order_relaxed) != ge) return 0;
    return ray_env_row_reads > reads ? ray_env_row_reads - reads : 0;
}

/* What try_body_scan finds in a handler lambda's body: one of its
 * parameters named, quoted or not (or a parameter it cannot read, or a
 * body deeper than it goes); text, a string or a symbol vector, which code
 * reading names at run time may turn into a parameter's name; and a name
 * that may be such code: one bound to eval or resolve (vm_fn_reads_names),
 * to a lambda, or to nothing the walk sees (a local of the body). */
enum { TRY_NAMES = 1, TRY_TEXT = 2, TRY_EVALS = 4 };
static int try_body_scan(ray_t* e, ray_t* params, int depth) {
    if (!e) return 0;
    if (depth > 64) return TRY_NAMES;
    if (e->type == -RAY_SYM) {
        for (int64_t i = 0; i < ray_len(params); i++) {
            int64_t p = params->type == RAY_SYM ? ray_read_sym(ray_data(params), i, RAY_SYM, params->attrs)
                      : ((ray_t**)ray_data(params))[i] && ((ray_t**)ray_data(params))[i]->type == -RAY_SYM
                      ? ((ray_t**)ray_data(params))[i]->i64 : -1;
            if (p == e->i64 || p < 0) return TRY_NAMES;
        }
        if (e->attrs & ATTR_QUOTED) return 0;
        ray_t* v = ray_env_get(e->i64);
        if (!v || RAY_IS_ERR(v) || v->type == RAY_LAMBDA) return TRY_EVALS;
        return (v->type == RAY_UNARY || v->type == RAY_VARY) && vm_fn_reads_names(v) ? TRY_EVALS : 0;
    }
    if (e->type == -RAY_STR || e->type == RAY_STR || e->type == RAY_SYM) return TRY_TEXT;
    if (e->type != RAY_LIST) return 0;
    int r = 0;
    for (int64_t i = 0; i < e->len && !(r & TRY_NAMES); i++)
        r |= try_body_scan(((ray_t**)ray_data(e))[i], params, depth + 1);
    return r;
}

/* Does `e`, a handler lambda's body, read one of `params`: name it, or
 * hold text that code reading names at run time may read it by,
 * (fn [x] (eval (parse "x")))?  Text no such code reads is data:
 * (fn [x] (count "hello")) never sees the error.  Unsure is yes. */
static bool try_body_names(ray_t* e, ray_t* params, int depth) {
    int r = try_body_scan(e, params, depth);
    return (r & TRY_NAMES) || ((r & TRY_TEXT) && (r & TRY_EVALS));
}

/* A failed `try` body's reads `drop` (ray_try_body_reads) are dropped once
 * its handler `handler` (the value) is known not to see what the body
 * raised: a plain fallback value, or a lambda whose body never names its
 * parameter.  The handler's own value is then the answer, so what the body
 * read decides nothing: (try (+ (eval 'v) (raise 'z)) (fn [x] 5)) reads no
 * row (#3164).  A builtin handler, or a lambda that reads its parameter,
 * (fn [x] (fold + x)) of (raise (eval 'v)), takes the body's value: its
 * reads stand. */
static void try_drop_body_reads(ray_t* handler, uint64_t drop) {
    if (RAY_LIKELY(drop == 0) || !handler) return;
    if (handler->type == RAY_UNARY || handler->type == RAY_BINARY || handler->type == RAY_VARY) return;
    if (handler->type == RAY_LAMBDA) {
        ray_t* params = LAMBDA_PARAMS(handler);
        if (!params || (params->type != RAY_SYM && params->type != RAY_LIST) ||
            try_body_names(LAMBDA_BODY(handler), params, 0))
            return;
    }
    ray_env_row_reads = ray_env_row_reads > drop ? ray_env_row_reads - drop : 0;
}

/* The rest of `(try expr handler)` once `expr` has been evaluated to
 * `result`: the value itself, or the handler's answer to its error.  A
 * query's per-row pass evaluates `expr` its own way and finishes here, so
 * the two agree on what is caught and how (query.c rw_eval_try). */
ray_t* ray_try_finish(ray_t* result, ray_t* handler_expr) {
    return ray_try_finish_reads(result, handler_expr, 0);
}

/* ray_try_finish of a body whose failure read `drop` (ray_try_body_reads):
 * dropped when the handler does not see the error (try_drop_body_reads). */
ray_t* ray_try_finish_reads(ray_t* result, ray_t* handler_expr, uint64_t drop) {
    /* A lazy value (lag, sums, mavg ...) checks its input when it runs:
     * it runs here, so its error is this try's to catch (#2053). */
    if (RAY_UNLIKELY(ray_is_lazy(result))) {
        result = ray_lazy_materialize(result);   /* consumes the handle */
        if (!result) result = ray_error("oom", NULL);
    }
    if (!RAY_IS_ERR(result)) return result;
    if (is_return_marker(result)) return result;   /* a `return` is not an error */

    /* Get error value (set by raise, or the engine error's code and
     * message, which a plain-value handler never reads) */
    ray_t* err_val = __VM->raise_val;
    __VM->raise_val = NULL;
    if (!err_val && ray_try_handler_is_value(handler_expr))
        err_val = RAY_NULL_OBJ;
    else if (!err_val) {
        /* The frames are the ones its unwind recorded: the lambdas it
         * left, the call sites the walk saw. */
        const char* usage = ray_error_usage();   /* a failure below would clear it */
        try_trace_t tt = {0};
        try_trace_add_recorded(&tt, __VM->trace);
        err_val = try_error_value(ray_err_code(result), ray_err_msg(result), usage,
                                  try_trace_finish(&tt), ray_err_trace(result));
    }
    /* The caught error itself goes no further: errors are not refcounted,
     * so ray_release would leave it allocated.  Nor does the trace its
     * unwind recorded, which the handler's value holds its own copy of. */
    ray_error_free(result);
    ray_clear_error_trace();

    /* Evaluate handler expression (in the current scope) */
    ray_t* handler = ray_eval(handler_expr);
    if (RAY_IS_ERR(handler)) {
        ray_release(err_val);
        return handler;
    }
    try_drop_body_reads(handler, drop);

    /* A lambda handler reports its result's provenance; a fallback value
     * keeps the one its expression had (g_eval_rows after evaluating it). */
    int8_t handler_rows = -1;
    ray_t* handler_result = try_handle_rows(handler, err_val, g_eval_rows, &handler_rows);
    ray_release(err_val);
    ray_release(handler);
    g_eval_rows = handler_rows;
    return handler_result;
}

/* ══════════════════════════════════════════
 * FN_ATOMIC auto-mapping helpers
 * ══════════════════════════════════════════ */

/* Convert a typed vector to a boxed list.  If already a list, retains
 * and returns it directly.  Caller owns the returned object. */
ray_t* to_boxed_list(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x;
    if (x->type == RAY_LIST) { ray_retain(x); return x; }
    if (!ray_is_vec(x)) return ray_error("type", "to_boxed_list: expected a vector or list, got %s", ray_type_name(x->type));

    int64_t len = ray_len(x);
    ray_t* list = ray_alloc(len * sizeof(ray_t*));
    if (!list) return ray_error("oom", NULL);
    list->type = RAY_LIST;
    list->len = len;
    ray_t** dst = (ray_t**)ray_data(list);

    for (int64_t i = 0; i < len; i++) {
        int alloc = 0;
        dst[i] = collection_elem(x, i, &alloc);
        if (RAY_IS_ERR(dst[i])) {
            /* Trim len to the initialized prefix so the list free
             * releases exactly dst[0..i) — leaving len at the full
             * length would re-release them and then touch the
             * uninitialized tail. */
            ray_t* err = dst[i];
            list->len = i;
            ray_release(list);
            return err;
        }
        /* collection_elem always allocates for typed vecs, so ownership transfers */
    }
    return list;
}

/* Unbox a typed vector argument to a boxed list for use in builtins.
 * Sets *_bx to the allocated boxed list (caller must release) or NULL.
 * Returns the (possibly converted) argument, or an error. */
ray_t* unbox_vec_arg(ray_t* x, ray_t** _bx) {
    *_bx = NULL;
    if (x && !RAY_IS_ERR(x) && ray_is_vec(x)) {
        *_bx = to_boxed_list(x);
        return *_bx;
    }
    return x;
}

/* Construct a zero-valued owned atom matching the element type of a
 * vector (typed or RAY_LIST).  Used only for empty-collection type
 * probing by the atomic-map helpers: it lets us invoke a binary or
 * unary `fn` with a representative scalar so the result's output
 * type is observable even when the input has no elements.
 *
 * Symbol / string / GUID columns must produce atoms of their own
 * element type — falling back to i64(0) for those would make, e.g.,
 * `(== empty_sym_col 'foo)` probe an integer comparison and return
 * I64 instead of the BOOL a non-empty input would yield.  Unknown
 * element types still fall back to ray_i64(0). */
static ray_t* zero_atom_for_elem_type(ray_t* coll) {
    if (!coll) return ray_i64(0);
    if (coll->type == RAY_LIST) return ray_i64(0);
    switch (coll->type) {
        case RAY_I64:       return ray_i64(0);
        case RAY_I32:       return ray_i32(0);
        case RAY_I16:       return ray_i16(0);
        case RAY_U8:        return ray_u8(0);
        case RAY_BOOL:      return make_bool(0);
        case RAY_F64:       return make_f64(0.0);
        case RAY_F32:       return ray_f32(0.0f);
        case RAY_DATE:      return ray_date(0);
        case RAY_TIME:      return ray_time(0);
        case RAY_TIMESPAN: return ray_timespan(0);
        case RAY_TIMESTAMP: return ray_timestamp(0);
        case RAY_SYM:       return ray_sym(0);
        case RAY_STR:       return ray_str("", 0);
        case RAY_GUID: {
            static const uint8_t zero_guid[16] = {0};
            return ray_guid(zero_guid);
        }
        default:            return ray_i64(0);
    }
}

/* An empty collection whose zero atom (zero_atom_for_elem_type) is of its
 * cells' type, so a probe's type error is the one a cell raises: not a
 * LIST or a string vector.  An operand that is not a collection is the
 * caller's own. */
static inline bool empty_probe_typed(ray_t* x, int coll) {
    return !coll || (x->type != RAY_LIST && x->type != RAY_STR);
}

/* The zero atom of a SYM or GUID vector is that type's null, which most
 * builtins pass through whatever its type; a cell that is not null is
 * what the type check sees.  NULL for every other operand. */
static ray_t* nonnull_atom_for_elem_type(ray_t* x, int coll) {
    if (!coll) return NULL;
    /* id 1: a name the runtime interns when it registers its builtins, so
     * it always exists.  Interning one here would add a symbol (#2085),
     * and fails while the table is frozen for a run over no rows. */
    if (x->type == RAY_SYM) return ray_sym(1);
    if (x->type == RAY_GUID) {
        static const uint8_t one_guid[16] = {1};
        return ray_guid(one_guid);
    }
    return NULL;
}

static void probe_free(ray_t* x) {
    if (!x) return;
    if (RAY_IS_ERR(x)) ray_error_free(x); else ray_release(x);
}

/* A probe's type error, which an empty vector raises as one element does
 * (#2096), or NULL: (+ empty_I64 "a") raises as (+ [1] "a").  When the
 * zero atoms answer, a SYM or GUID operand is probed again with a cell
 * that is not null: (neg empty_SYM) raises as (neg ['x]). */
static __attribute__((noinline, cold)) ray_t*
empty_probe_type_error(ray_binary_fn bfn, ray_unary_fn ufn, ray_t* probe,
                       ray_t* l, int lc, ray_t* r, int rc) {
    if (!empty_probe_typed(l, lc) || (bfn && !empty_probe_typed(r, rc)))
        return NULL;
    if (probe && RAY_IS_ERR(probe))
        return ray_err_from_obj(probe) == RAY_ERR_TYPE ? probe : NULL;
    if (!probe) return NULL;
    ray_t* nl = nonnull_atom_for_elem_type(l, lc);
    ray_t* nr = bfn ? nonnull_atom_for_elem_type(r, rc) : NULL;
    if (!nl && !nr) return NULL;
    ray_t* e = NULL;
    /* an atom that could not be made (oom) runs no probe; its message is
     * cleared below with the rest */
    bool err = (nl && RAY_IS_ERR(nl)) || (nr && RAY_IS_ERR(nr));
    if (bfn) {
        ray_t* pl = nl ? nl : lc ? zero_atom_for_elem_type(l) : l;
        ray_t* pr = nr ? nr : rc ? zero_atom_for_elem_type(r) : r;
        err = err || (pl && RAY_IS_ERR(pl)) || (pr && RAY_IS_ERR(pr));
        if (!err && pl && pr) e = bfn(pl, pr);
        if (lc && pl != nl) probe_free(pl);
        if (rc && pr != nr) probe_free(pr);
    } else if (nl && !err) {
        e = ufn(nl);
    }
    probe_free(nl); probe_free(nr);
    if (e && RAY_IS_ERR(e) && ray_err_from_obj(e) == RAY_ERR_TYPE) return e;
    err = err || (e && RAY_IS_ERR(e));
    probe_free(e);
    if (err) ray_error_clear();
    return NULL;
}

static bool str_cells_repeat(ray_t* const* cells, int64_t n);

/* The scalar fill/min/max results for wide cells have a common type, but the
 * generic atomic mapper boxes them.  Collapse only homogeneous wide results;
 * mixed-type LIST operands keep their existing boxed shape. */
static ray_t* atomic_collapse_wide(ray_t* list) {
    if (!list || RAY_IS_ERR(list) || list->type != RAY_LIST || list->len == 0)
        return list;
    ray_t** cells = (ray_t**)ray_data(list);
    int8_t t = cells[0] ? cells[0]->type : 0;
    if (t != -RAY_SYM && t != -RAY_STR && t != -RAY_GUID) return list;
    for (int64_t i = 1; i < list->len; i++)
        if (!cells[i] || cells[i]->type != t) return list;

    if (t == -RAY_STR && str_cells_repeat(cells, list->len)) {
        ray_release(list);
        return ray_error("limit", "a string vector repeats shared strings beyond 1 GiB of extra data");
    }
    ray_t* vec = ray_vec_new((int8_t)-t, t == -RAY_STR ? 0 : list->len);
    if (!vec || RAY_IS_ERR(vec)) {
        ray_release(list);
        return vec ? vec : ray_error("oom", NULL);
    }
    if (t == -RAY_STR) {
        for (int64_t i = 0; i < list->len; i++) {
            ray_t* next = ray_str_vec_append(vec, ray_str_ptr(cells[i]), ray_str_len(cells[i]));
            if (!next || RAY_IS_ERR(next)) {
                ray_release(vec);
                ray_release(list);
                return next ? next : ray_error("oom", NULL);
            }
            vec = next;
        }
    } else {
        vec->len = list->len;
        for (int64_t i = 0; i < list->len; i++)
            if (store_typed_elem(vec, i, cells[i]) != 0) {
                ray_release(vec);
                return list;
            }
    }
    ray_release(list);
    return vec;
}

/* ── fill / dyadic min / max over a fixed-width vector ─────────────────
 *
 * (fill r v), (min a b) and (max a b) have no DAG opcode, so the mapper
 * below built one atom per cell: an allocation, a scalar call and a
 * release each, ~50 ns a row (1.2 s over a 24M-row column, as long as the
 * join that produced it).  These kernels answer the shapes the mapper's
 * probe types the same way it would, cell by cell in the result's width,
 * and decline (NULL) every other shape, which keeps its boxed route:
 *
 *   fill   an int-family or F64 vector with a non-null replacement of
 *          the vector's type (one of another type is cast to it first,
 *          fill_other_type);
 *   min/max  int-family cells (I64 I32 I16 DATE TIME TIMESTAMP) against
 *          int-family cells of the same or a promotable type, or F64
 *          against F64 / an integer, as a vector against an atom or two
 *          vectors of one length.
 *
 * Null is the payload sentinel, as the atom predicates read it
 * (ray_atom_is_null_fn), whatever the vector's HAS_NULLS flag says; a null
 * written to the result sets that flag, as store_typed_elem did.  min/max
 * order null lowest (ray_lte_fn / ray_gte_fn): min of a null and a value
 * is the null, max is the value.  DATE cells compare their days, as the
 * atom comparison of two dates does (#1998). */
static inline bool fastmap_int_type(int8_t t) {
    return t == RAY_I64 || t == RAY_I32 || t == RAY_I16 ||
           t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP;
}

/* cell i as int64 with its null state */
static inline int64_t fastmap_read_i64(const void* d, int8_t t, int64_t i, bool* null) {
    switch (t) {
    case RAY_I64: case RAY_TIMESTAMP: {
        int64_t v = ((const int64_t*)d)[i]; *null = v == NULL_I64; return v;
    }
    case RAY_I32: case RAY_DATE: case RAY_TIME: {
        int32_t v = ((const int32_t*)d)[i]; *null = v == NULL_I32; return v;
    }
    default: {
        int16_t v = ((const int16_t*)d)[i]; *null = v == NULL_I16; return v;
    }
    }
}

static inline void fastmap_write_i64(void* d, int8_t t, int64_t i, int64_t v, bool null) {
    switch (t) {
    case RAY_I64: case RAY_TIMESTAMP: ((int64_t*)d)[i] = null ? NULL_I64 : v; break;
    case RAY_I32: case RAY_DATE: case RAY_TIME: ((int32_t*)d)[i] = null ? NULL_I32 : (int32_t)v; break;
    default: ((int16_t*)d)[i] = null ? NULL_I16 : (int16_t)v; break;
    }
}

/* fill's cells [start, end): a null cell takes the atom.  A range task, so
 * a long vector fills over the pool (fastmap_run). */
typedef struct {
    const void* src;
    void*       dst;
    int8_t      type;
    int64_t     ri;     /* the atom (int family) */
    double      rf;     /* the atom (F64) */
} fastmap_fill_ctx_t;

static void fastmap_fill_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    const fastmap_fill_ctx_t* c = raw;
    switch (c->type) {
    case RAY_I64: case RAY_TIMESTAMP: {
        const int64_t* s = (const int64_t*)c->src; int64_t* d = (int64_t*)c->dst;
        for (int64_t i = start; i < end; i++) d[i] = s[i] == NULL_I64 ? c->ri : s[i];
        break;
    }
    case RAY_I32: case RAY_DATE: case RAY_TIME: {
        const int32_t* s = (const int32_t*)c->src; int32_t* d = (int32_t*)c->dst;
        int32_t r32 = (int32_t)c->ri;
        for (int64_t i = start; i < end; i++) d[i] = s[i] == NULL_I32 ? r32 : s[i];
        break;
    }
    case RAY_F64: {
        const double* s = (const double*)c->src; double* d = (double*)c->dst;
        for (int64_t i = start; i < end; i++) d[i] = s[i] != s[i] ? c->rf : s[i];
        break;
    }
    default: {
        const int16_t* s = (const int16_t*)c->src; int16_t* d = (int16_t*)c->dst;
        int16_t r16 = (int16_t)c->ri;
        for (int64_t i = start; i < end; i++) d[i] = s[i] == NULL_I16 ? r16 : s[i];
        break;
    }
    }
}

/* fn over [0, n): over the pool from RAY_PARALLEL_THRESHOLD cells, else on
 * this thread (and inside another dispatch, whose worker runs it whole).
 * False when a cancel skipped a task (the output is short). */
static bool fastmap_run(ray_pool_fn fn, void* ctx, int64_t n) {
    ray_pool_t* pool = ray_pool_get();
    if (ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD)) {
        ray_pool_dispatch(pool, fn, ctx, n);
        ray_profile_tick("eval: fill / min / max over the pool");
        return !(ray_interrupted() || atomic_load_explicit(&pool->cancelled, memory_order_relaxed));
    }
    fn(ctx, 0, 0, n);
    return true;
}

static ray_t* fastmap_fill(ray_t* r, ray_t* v) {
    if (!r || !v || r->type >= 0 || !ray_is_vec(v) || v->len == 0) return NULL;
    if (RAY_ATOM_IS_NULL(r)) return NULL;
    int8_t vt = v->type, rt = (int8_t)-r->type;
    /* another type is cast to the vector's first (fill_other_type) */
    if (rt != vt) return NULL;
    if (!fastmap_int_type(vt) && vt != RAY_F64) return NULL;
    int64_t n = v->len;
    ray_t* out = ray_vec_new(vt, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    fastmap_fill_ctx_t c = { .src = ray_data(v), .dst = ray_data(out), .type = vt,
                             .ri = vt == RAY_F64 ? 0 : elem_as_i64(r), .rf = vt == RAY_F64 ? r->f64 : 0 };
    if (!fastmap_run(fastmap_fill_fn, &c, n)) {
        ray_release(out);
        return ray_error("cancel", "interrupted");
    }
    return out;
}

/* one operand of min/max: a vector's cells or an atom broadcast */
typedef struct {
    const void* data;      /* vector cells, or NULL for an atom */
    int8_t      type;      /* cell / atom type (positive) */
    int64_t     ai;        /* the atom as int64 (int family) */
    double      af;        /* the atom as double (F64 result) */
    bool        anull;
} fastmap_side_t;

static bool fastmap_side(ray_t* x, fastmap_side_t* s) {
    if (!x) return false;
    if (x->type < 0) {
        s->type = (int8_t)-x->type;
        s->data = NULL;
        s->anull = RAY_ATOM_IS_NULL(x);
        if (fastmap_int_type(s->type)) { s->ai = elem_as_i64(x); s->af = (double)s->ai; }
        else if (s->type == RAY_F64) { s->af = x->f64; s->ai = 0; }
        else return false;
        return true;
    }
    if (!ray_is_vec(x)) return false;
    s->type = x->type;
    if (!fastmap_int_type(s->type) && s->type != RAY_F64) return false;
    s->data = ray_data(x);
    s->ai = 0; s->af = 0; s->anull = false;
    return true;
}

static inline int64_t fastmap_side_i64(const fastmap_side_t* s, int64_t i, bool* null) {
    if (!s->data) { *null = s->anull; return s->ai; }
    return fastmap_read_i64(s->data, s->type, i, null);
}

static inline double fastmap_side_f64(const fastmap_side_t* s, int64_t i, bool* null) {
    if (!s->data) { *null = s->anull; return s->af; }
    if (s->type == RAY_F64) { double v = ((const double*)s->data)[i]; *null = v != v; return v; }
    int64_t v = fastmap_read_i64(s->data, s->type, i, null);
    return (double)v;
}


/* min / max of two temporal types whose winners can have either type: a
 * TIME against a DATE, a TIMESTAMP or a TIMESPAN, and a TIMESTAMP against a
 * TIMESPAN (a DATE against a TIMESTAMP is a TIMESTAMP, against a TIMESPAN a
 * type error: NULL, the map's).  Each cell is its winner in its own type,
 * as for two atoms (#2003): a vector when every winner has one type, the
 * LIST of the cells, as select gives, when they have two. */
__attribute__((noinline, cold))
static ray_t* minmax_temporal_mix(bool is_min, ray_t* a, ray_t* b) {
    if (!a || !b || RAY_IS_ERR(a) || RAY_IS_ERR(b)) return NULL;
    bool av = a->type > 0, bv = b->type > 0;
    if ((av && !ray_is_vec(a)) || (bv && !ray_is_vec(b)) || (!av && !bv)) return NULL;
    if (av && bv && a->len != b->len) return NULL;
    int64_t n = av ? a->len : b->len;
    if (n == 0) return NULL;
    int8_t ta = av ? a->type : (int8_t)-a->type, tb = bv ? b->type : (int8_t)-b->type;
    if (ta == tb) return NULL;
    bool time = ta == RAY_TIME || tb == RAY_TIME;
    bool stamp_span = (ta == RAY_TIMESTAMP && tb == RAY_TIMESPAN) ||
                      (ta == RAY_TIMESPAN && tb == RAY_TIMESTAMP);
    if (!(time ? (ta == RAY_DATE || ta == RAY_TIMESTAMP || ta == RAY_TIMESPAN ||
                  tb == RAY_DATE || tb == RAY_TIMESTAMP || tb == RAY_TIMESPAN)
               : stamp_span))
        return NULL;
    ray_binary_fn fn = is_min ? ray_min2_fn : ray_max2_fn;
    ray_t* list = ray_alloc(n * sizeof(ray_t*));
    if (!list) return ray_error("oom", NULL);
    list->type = RAY_LIST;
    list->len = 0;
    ray_t** cells = (ray_t**)ray_data(list);
    int8_t t = 0;
    bool one = true;
    for (int64_t i = 0; i < n; i++) {
        if ((i & 0xFFFF) == 0xFFFF && EVAL_INTERRUPTED()) {
            ray_release(list);
            return ray_error("cancel", "interrupted");
        }
        int la = 0, lb = 0;
        ray_t* x = av ? collection_elem(a, i, &la) : a;
        ray_t* y = bv ? collection_elem(b, i, &lb) : b;
        if (RAY_IS_ERR(x) || RAY_IS_ERR(y)) {   /* a cell it could not read */
            if (RAY_IS_ERR(x) && RAY_IS_ERR(y)) ray_error_free(y);
            else if (lb && !RAY_IS_ERR(y)) ray_release(y);
            else if (la && !RAY_IS_ERR(x)) ray_release(x);
            ray_release(list);
            return RAY_IS_ERR(x) ? x : y;
        }
        ray_t* c = fn(x, y);
        if (la) ray_release(x);
        if (lb) ray_release(y);
        if (!c || RAY_IS_ERR(c)) { ray_release(list); return c ? c : ray_error("oom", NULL); }
        cells[i] = c;
        list->len = i + 1;
        if (!t) t = c->type;
        else if (c->type != t) one = false;
    }
    if (!one) return list;
    ray_t* vec = ray_vec_new((int8_t)-t, n);
    if (!vec || RAY_IS_ERR(vec)) { ray_release(list); return vec ? vec : ray_error("oom", NULL); }
    vec->len = n;
    for (int64_t i = 0; i < n; i++) store_typed_elem(vec, i, cells[i]);
    ray_release(list);
    return vec;
}

/* min / max of cells [start, end), the integer and the F64 forms; a task
 * that writes a null raises any_null. */
typedef struct {
    const fastmap_side_t* sa;
    const fastmap_side_t* sb;
    void*        dst;
    int8_t       ot;
    bool         is_min;
    _Atomic bool any_null;
} fastmap_minmax_ctx_t;

static void fastmap_minmax_int_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    fastmap_minmax_ctx_t* c = raw;
    bool any_null = false;
    for (int64_t i = start; i < end; i++) {
        bool na, nb;
        int64_t x = fastmap_side_i64(c->sa, i, &na);
        int64_t y = fastmap_side_i64(c->sb, i, &nb);
        /* null orders lowest */
        int64_t key_x = na ? INT64_MIN : x;
        int64_t key_y = nb ? INT64_MIN : y;
        bool pick_a = c->is_min ? key_x <= key_y : key_x >= key_y;
        bool nv = pick_a ? na : nb;
        fastmap_write_i64(c->dst, c->ot, i, pick_a ? x : y, nv);
        any_null |= nv;
    }
    if (any_null) atomic_store_explicit(&c->any_null, true, memory_order_relaxed);
}

static void fastmap_minmax_f64_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    fastmap_minmax_ctx_t* c = raw;
    double* d = (double*)c->dst;
    bool any_null = false;
    for (int64_t i = start; i < end; i++) {
        bool na, nb;
        double x = fastmap_side_f64(c->sa, i, &na);
        double y = fastmap_side_f64(c->sb, i, &nb);
        bool pick_a, nv;
        if (c->is_min) { pick_a = na || (!nb && x <= y); nv = na || nb; }
        else           { pick_a = !na && (nb || x >= y); nv = na && nb; }
        d[i] = nv ? NULL_F64 : pick_a ? x : y;
        any_null |= nv;
    }
    if (any_null) atomic_store_explicit(&c->any_null, true, memory_order_relaxed);
}

static ray_t* fastmap_minmax(bool is_min, ray_t* a, ray_t* b) {
    fastmap_side_t sa, sb;
    /* a TIMESPAN is no fastmap side: its pairs with a TIME or a TIMESTAMP */
    if (!fastmap_side(a, &sa) || !fastmap_side(b, &sb)) return minmax_temporal_mix(is_min, a, b);
    if (!sa.data && !sb.data) return NULL;
    if (sa.data && sb.data && a->len != b->len) return NULL;
    int64_t n = sa.data ? a->len : b->len;
    if (n == 0) return NULL;
    if (fastmap_int_type(sa.type) && fastmap_int_type(sb.type)) {
        int8_t ot = sa.type;
        if (sa.type != sb.type) {
            ot = ray_num_type(sa.type, sb.type);   /* 0 for a temporal against another type */
            if (!ot) return minmax_temporal_mix(is_min, a, b);
        }
        ray_t* out = ray_vec_new(ot, n);
        if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
        out->len = n;
        fastmap_minmax_ctx_t c = { .sa = &sa, .sb = &sb, .dst = ray_data(out), .ot = ot,
                                   .is_min = is_min, .any_null = false };
        if (!fastmap_run(fastmap_minmax_int_fn, &c, n)) {
            ray_release(out);
            return ray_error("cancel", "interrupted");
        }
        if (atomic_load_explicit(&c.any_null, memory_order_relaxed)) out->attrs |= RAY_ATTR_HAS_NULLS;
        return out;
    }
    /* F64 against F64 or an integer (I64 I32 I16): an F64 result */
    bool a_ok = sa.type == RAY_F64 || sa.type == RAY_I64 || sa.type == RAY_I32 || sa.type == RAY_I16;
    bool b_ok = sb.type == RAY_F64 || sb.type == RAY_I64 || sb.type == RAY_I32 || sb.type == RAY_I16;
    if (!a_ok || !b_ok) return NULL;
    ray_t* out = ray_vec_new(RAY_F64, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    fastmap_minmax_ctx_t c = { .sa = &sa, .sb = &sb, .dst = ray_data(out), .ot = RAY_F64,
                               .is_min = is_min, .any_null = false };
    if (!fastmap_run(fastmap_minmax_f64_fn, &c, n)) {
        ray_release(out);
        return ray_error("cancel", "interrupted");
    }
    if (atomic_load_explicit(&c.any_null, memory_order_relaxed)) out->attrs |= RAY_ATTR_HAS_NULLS;
    return out;
}

/* Map a binary function element-wise over collections.
 * Both args can be collections (zip-map) or one scalar (broadcast).
 * Produces typed vectors when output is numeric/bool, boxed lists otherwise. */
static ray_t* atomic_map_binary_parted(ray_binary_fn fn, uint16_t dag_opcode,
                                       ray_t* left, ray_t* right) {
    int left_parted = left && !RAY_IS_ERR(left) && RAY_IS_PARTED(left->type);
    int right_parted = right && !RAY_IS_ERR(right) && RAY_IS_PARTED(right->type);
    int64_t nseg = left_parted ? left->len : right->len;
    if (left_parted && right_parted && right->len < nseg) nseg = right->len;

    ray_t* out = ray_alloc((size_t)nseg * sizeof(ray_t*));
    if (!out) return ray_error("oom", NULL);
    out->type = RAY_LIST;
    out->len = 0;
    out->attrs = 0;
    memset(out->aux, 0, sizeof(out->aux));
    ray_t** dst = (ray_t**)ray_data(out);
    ray_t** lsegs = left_parted ? (ray_t**)ray_data(left) : NULL;
    ray_t** rsegs = right_parted ? (ray_t**)ray_data(right) : NULL;
    int8_t out_base = 0;

    for (int64_t s = 0; s < nseg; s++) {
        ray_t* l = left_parted ? lsegs[s] : left;
        ray_t* r = right_parted ? rsegs[s] : right;
        if (!l || !r) {
            ray_release(out);
            return ray_error("type", "parted: a partition has no segment for this operation");
        }
        ray_t* seg = atomic_map_binary_op(fn, dag_opcode, l, r);
        if (!seg || RAY_IS_ERR(seg)) {
            ray_release(out);
            return seg ? seg : ray_error("domain", "parted: a partition's segment answered no value");
        }
        if (!ray_is_vec(seg)) {
            int8_t st = seg->type;
            ray_release(seg);
            ray_release(out);
            return ray_error("type", "parted map: segment result must be a vector, got %s", ray_type_name(st));
        }
        if (s == 0) out_base = seg->type;
        if (seg->type != out_base) {
            int8_t st = seg->type;
            ray_release(seg);
            ray_release(out);
            return ray_error("type", "parted map: segment result types must match, got %s and %s", ray_type_name(out_base), ray_type_name(st));
        }
        dst[s] = seg;
        out->len = s + 1;
    }
    out->type = RAY_PARTED_BASE + out_base;
    return out;
}

/* Map a comparison opcode and a three-way compare result to the BOOL the
 * scalar cmp fns produce. */
static inline bool cmp_apply(uint16_t opc, int c) {
    switch (opc) {
    case OP_EQ: return c == 0;
    case OP_NE: return c != 0;
    case OP_LT: return c < 0;
    case OP_LE: return c <= 0;
    case OP_GT: return c > 0;
    default:    return c >= 0;   /* OP_GE */
    }
}

/* Union-rank LUTs for SYM ordering compares: sort the domain vocabularies
 * (one or two) with the canonical string comparator (memcmp over the
 * common prefix, then length — build_enum_rank / char_str_cmp order) and
 * assign EQUAL strings EQUAL ranks, so per-element ordering reduces to an
 * integer rank compare that pool workers can run without touching the
 * domains.  Returns 0 on success; fills rankL (size dl) and, when rdom
 * differs, rankR (size dr). */
typedef struct { const char* p; uint32_t l; int64_t id; int from_r; } symrank_ent_t;

static int sym_union_ranks(struct ray_sym_domain_s* ldom, int64_t dl,
                           struct ray_sym_domain_s* rdom, int64_t dr,
                           int64_t* rankL, int64_t* rankR) {
    int64_t total = dl + ((rdom && rankR) ? dr : 0);
    if (total <= 0) return 0;
    ray_t* ents_hdr = ray_alloc(total * (int64_t)sizeof(symrank_ent_t));
    ray_t* tmp_hdr  = ray_alloc(total * (int64_t)sizeof(symrank_ent_t));
    if (!ents_hdr || !tmp_hdr) {
        if (ents_hdr) ray_release(ents_hdr);
        if (tmp_hdr)  ray_release(tmp_hdr);
        return -1;
    }
    symrank_ent_t* e   = (symrank_ent_t*)ray_data(ents_hdr);
    symrank_ent_t* tmp = (symrank_ent_t*)ray_data(tmp_hdr);
    int64_t n = 0;
    for (int64_t i = 0; i < dl; i++) {
        ray_t* str = ray_sym_domain_str(ldom, i);
        e[n].p = str ? ray_str_ptr(str) : NULL;
        e[n].l = str ? (uint32_t)ray_str_len(str) : 0;
        e[n].id = i; e[n].from_r = 0; n++;
    }
    if (rdom && rankR) {
        for (int64_t i = 0; i < dr; i++) {
            ray_t* str = ray_sym_domain_str(rdom, i);
            e[n].p = str ? ray_str_ptr(str) : NULL;
            e[n].l = str ? (uint32_t)ray_str_len(str) : 0;
            e[n].id = i; e[n].from_r = 1; n++;
        }
    }
    /* Bottom-up merge sort by (string) — no comparator context needed. */
    for (int64_t width = 1; width < n; width *= 2) {
        for (int64_t lo = 0; lo < n; lo += 2 * width) {
            int64_t mid = lo + width;    if (mid > n) mid = n;
            int64_t hi  = lo + 2 * width; if (hi > n) hi = n;
            int64_t a = lo, b = mid, t = lo;
            while (a < mid && b < hi) {
                uint32_t ml = e[a].l < e[b].l ? e[a].l : e[b].l;
                int c = ml ? memcmp(e[a].p, e[b].p, ml) : 0;
                if (c == 0) c = (e[a].l > e[b].l) - (e[a].l < e[b].l);
                tmp[t++] = (c <= 0) ? e[a++] : e[b++];
            }
            while (a < mid) tmp[t++] = e[a++];
            while (b < hi)  tmp[t++] = e[b++];
            for (int64_t cpy = lo; cpy < hi; cpy++) e[cpy] = tmp[cpy];
        }
    }
    /* Equal strings share a rank so cross-domain equality holds. */
    int64_t rank = 0;
    for (int64_t i = 0; i < n; i++) {
        if (i > 0) {
            uint32_t ml = e[i].l < e[i-1].l ? e[i].l : e[i-1].l;
            int c = ml ? memcmp(e[i].p, e[i-1].p, ml) : 0;
            if (c == 0) c = (e[i].l > e[i-1].l) - (e[i].l < e[i-1].l);
            if (c != 0) rank++;
        }
        if (e[i].from_r) rankR[e[i].id] = rank;
        else             rankL[e[i].id] = rank;
    }
    ray_release(ents_hdr);
    ray_release(tmp_hdr);
    return 0;
}

/* Pool worker: SYM ordering compare via rank LUTs (vec-vec) or a verdict
 * LUT (vec-vs-atom: verdict[id] = three-way cmp of the id's string against
 * the atom, orientation already folded in).  Pure integer reads — no
 * domain access from workers. */
typedef struct {
    const void* ld; uint8_t lattrs;
    const void* rd; uint8_t rattrs;      /* NULL for vec-vs-atom */
    const int64_t* rankL;
    const int64_t* rankR;
    const int8_t*  verdict;              /* vec-vs-atom path */
    bool*    obuf;
    uint16_t opc;
} symord_ctx_t;

static void symord_cmp_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    symord_ctx_t* c = (symord_ctx_t*)raw;
    if (!c->rd) {
        for (int64_t i = start; i < end; i++) {
            int64_t lid = ray_read_sym(c->ld, i, RAY_SYM, c->lattrs);
            c->obuf[i] = cmp_apply(c->opc, (int)c->verdict[lid]);
        }
        return;
    }
    for (int64_t i = start; i < end; i++) {
        int64_t la = c->rankL[ray_read_sym(c->ld, i, RAY_SYM, c->lattrs)];
        int64_t rb = c->rankR[ray_read_sym(c->rd, i, RAY_SYM, c->rattrs)];
        c->obuf[i] = cmp_apply(c->opc, (la > rb) - (la < rb));
    }
}

/* Pool worker: STR compare — vec-vec or vec-vs-atom, canonical bytes
 * comparator, no boxing.  ray_str_vec_get is a read-only view. */
typedef struct {
    ray_t*      lv;                       /* NULL when left is the atom */
    ray_t*      rv;                       /* NULL when right is the atom */
    const char* ap; size_t al;            /* the atom side, when present */
    bool*       obuf;
    uint16_t    opc;
} strcmp_ctx_t;

static void strvec_cmp_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    strcmp_ctx_t* c = (strcmp_ctx_t*)raw;
    for (int64_t i = start; i < end; i++) {
        const char *lp, *rp; size_t ll, rl;
        if (c->lv) { lp = ray_str_vec_get(c->lv, i, &ll); }
        else       { lp = c->ap; ll = c->al; }
        if (c->rv) { rp = ray_str_vec_get(c->rv, i, &rl); }
        else       { rp = c->ap; rl = c->al; }
        size_t ml = ll < rl ? ll : rl;
        int cv = ml ? memcmp(lp, rp, ml) : 0;
        if (cv == 0) cv = (ll > rl) - (ll < rl);
        c->obuf[i] = cmp_apply(c->opc, cv);
    }
}

/* Pool worker: GUID compare — vec-vec or vec-vs-atom over 16-byte cells.
 * The atom side has stride 0, so one loop serves every shape.  Equality
 * compares the two 8-byte halves; ordering is the memcmp the scalar cmp
 * fns apply to two guid atoms. */
typedef struct {
    const uint8_t* lp; int64_t lstride;
    const uint8_t* rp; int64_t rstride;
    bool*    obuf;
    uint16_t opc;
} guidcmp_ctx_t;

static void guidvec_cmp_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    guidcmp_ctx_t* c = (guidcmp_ctx_t*)raw;
    const uint8_t* lp = c->lp;
    const uint8_t* rp = c->rp;
    int64_t ls = c->lstride, rs = c->rstride;
    if (c->opc == OP_EQ || c->opc == OP_NE) {
        bool inv = c->opc == OP_NE;
        for (int64_t i = start; i < end; i++) {
            uint64_t l0, l1, r0, r1;
            memcpy(&l0, lp + i * ls, 8); memcpy(&l1, lp + i * ls + 8, 8);
            memcpy(&r0, rp + i * rs, 8); memcpy(&r1, rp + i * rs + 8, 8);
            c->obuf[i] = ((l0 == r0) & (l1 == r1)) ^ inv;
        }
        return;
    }
    for (int64_t i = start; i < end; i++)
        c->obuf[i] = cmp_apply(c->opc, memcmp(lp + i * ls, rp + i * rs, 16));
}

/* Pool worker for the R7/R8 SYM compare fast paths.  rd == NULL means the
 * right side is a scalar target id (R7); otherwise element-wise vec-vec
 * (R8), optionally translating left ids through a vocabulary LUT when the
 * domains differ.  Canonical SYM null is raw id 0, so the same value compare
 * handles it without a separate bitmap. */
typedef struct {
    const void* ld;
    const void* rd;         /* NULL for the vec-vs-atom shape */
    uint8_t     lattrs;
    uint8_t     rattrs;
    int64_t     target;     /* vec-vs-atom: right id in the LEFT domain */
    const int64_t* lut;     /* vec-vec cross-domain: left pos -> right pos */
    int64_t     lcount;
    bool*       obuf;
    bool        invert;
} symcmp_ctx_t;

static void symcmp_eq_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    symcmp_ctx_t* c = (symcmp_ctx_t*)raw;
    const void* ld = c->ld;
    uint8_t la = c->lattrs;
    bool inv = c->invert;
    bool* obuf = c->obuf;
    if (!c->rd) {
        /* vec vs scalar: width-specialized loops (R7). */
        uint8_t w = (uint8_t)(la & RAY_SYM_W_MASK);
        int64_t target = c->target;
        if (w == RAY_SYM_W8) {
            const uint8_t* d = (const uint8_t*)ld;
            uint8_t t8 = (uint8_t)target;
            for (int64_t i = start; i < end; i++) obuf[i] = (d[i] == t8) ^ inv;
        } else if (w == RAY_SYM_W16) {
            const uint16_t* d = (const uint16_t*)ld;
            uint16_t t16 = (uint16_t)target;
            for (int64_t i = start; i < end; i++) obuf[i] = (d[i] == t16) ^ inv;
        } else if (w == RAY_SYM_W32) {
            const uint32_t* d = (const uint32_t*)ld;
            uint32_t t32 = (uint32_t)target;
            for (int64_t i = start; i < end; i++) obuf[i] = (d[i] == t32) ^ inv;
        } else {
            const int64_t* d = (const int64_t*)ld;
            for (int64_t i = start; i < end; i++) obuf[i] = (d[i] == c->target) ^ inv;
        }
        return;
    }
    const void* rd = c->rd;
    uint8_t ra = c->rattrs;
    if (!c->lut) {
        for (int64_t i = start; i < end; i++)
            obuf[i] = (ray_read_sym(ld, i, RAY_SYM, la) ==
                       ray_read_sym(rd, i, RAY_SYM, ra)) ^ inv;
    } else {
        const int64_t* lut = c->lut;
        int64_t lcount = c->lcount;
        for (int64_t i = start; i < end; i++) {
            int64_t lid = ray_read_sym(ld, i, RAY_SYM, la);
            int64_t tl = (lid >= 0 && lid < lcount) ? lut[lid] : -1;
            int64_t rid = ray_read_sym(rd, i, RAY_SYM, ra);
            obuf[i] = (tl >= 0 && tl == rid) ^ inv;
        }
    }
}

/* Run the SYM compare worker over [0,n): pool-parallel above the shared
 * morsel threshold, serial otherwise. */
static void symcmp_eq_run(symcmp_ctx_t* ctx, int64_t n) {
    ray_pool_t* pool = ray_pool_get();
    if (pool && n >= RAY_PARALLEL_THRESHOLD)
        ray_pool_dispatch(pool, symcmp_eq_fn, ctx, n);
    else
        symcmp_eq_fn(ctx, 0, 0, n);
}

/* B8 comparison (== <> < <= > >=) of two B8 vectors, or a B8 vector and a B8
 * atom.  A byte is truthy when non-zero, as in and / or / not.  The typed DAG
 * path does not take BOOL, so without this the comparison fell to the boxed
 * per-element loop (a BOOL atom allocated per row).  `b` is NULL when the
 * right operand is the atom `bv`; the caller mirrors the operator when the
 * atom is on the left. */
typedef struct {
    const uint8_t* a;
    const uint8_t* b;
    uint8_t*       out;
    uint8_t        bv;
    uint16_t       op;
} boolcmp_ctx_t;

static void boolcmp_fn(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    const boolcmp_ctx_t* c = (const boolcmp_ctx_t*)vctx;
    const uint8_t* a = c->a;
    const uint8_t* b = c->b;
    uint8_t* o = c->out;
    uint8_t bv = c->bv;
#define BOOLCMP_CASE(OPC, CMP)                                                     \
    case OPC:                                                                      \
        if (b) for (int64_t i = lo; i < hi; i++)                                   \
                   o[i] = (uint8_t)((a[i] != 0) CMP (b[i] != 0));                  \
        else   for (int64_t i = lo; i < hi; i++)                                   \
                   o[i] = (uint8_t)((a[i] != 0) CMP bv);                           \
        break;
    switch (c->op) {
        BOOLCMP_CASE(OP_EQ, ==)
        BOOLCMP_CASE(OP_NE, !=)
        BOOLCMP_CASE(OP_LT, <)
        BOOLCMP_CASE(OP_LE, <=)
        BOOLCMP_CASE(OP_GT, >)
        BOOLCMP_CASE(OP_GE, >=)
    default: break;
    }
#undef BOOLCMP_CASE
}

/* The operator that gives the same answer with its operands swapped. */
static uint16_t boolcmp_mirror(uint16_t op) {
    switch (op) {
    case OP_LT: return OP_GT;
    case OP_LE: return OP_GE;
    case OP_GT: return OP_LT;
    case OP_GE: return OP_LE;
    default:    return op;
    }
}

/* NULL when the operands are not a B8 vector against a B8 vector or a non-null
 * B8 atom; otherwise the BOOL result vector (possibly an error). */
static ray_t* bool_cmp_fast(uint16_t op, ray_t* left, ray_t* right) {
    bool lv = ray_is_vec(left)  && left->type  == RAY_BOOL;
    bool rv = ray_is_vec(right) && right->type == RAY_BOOL;
    bool la = left->type  == -RAY_BOOL && !RAY_ATOM_IS_NULL(left);
    bool ra = right->type == -RAY_BOOL && !RAY_ATOM_IS_NULL(right);
    if (!((lv && rv) || (lv && ra) || (la && rv))) return NULL;
    ray_t* vec  = lv ? left : right;
    int64_t n = vec->len;
    ray_t* out = ray_vec_new(RAY_BOOL, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    boolcmp_ctx_t c = { .out = (uint8_t*)ray_data(out), .b = NULL, .bv = 0, .op = op };
    if (lv && rv) {
        c.a = (const uint8_t*)ray_data(left);
        c.b = (const uint8_t*)ray_data(right);
    } else if (lv) {
        c.a = (const uint8_t*)ray_data(left);
        c.bv = right->b8 != 0;
    } else {
        c.a = (const uint8_t*)ray_data(right);
        c.bv = left->b8 != 0;
        c.op = boolcmp_mirror(op);
    }
    ray_pool_t* pool = ray_pool_get();
    if (pool && n >= RAY_PARALLEL_THRESHOLD)
        ray_pool_dispatch(pool, boolcmp_fn, &c, n);
    else
        boolcmp_fn(&c, 0, 0, n);
    out->len = n;
    return out;
}

/* ---- Temporal +/- integer (#1302) ----
 *
 * DATE / TIME / TIMESTAMP plus or minus a B8 / U8 / I16 / I32 / I64 operand,
 * either order for +, and int - TIME (the builtin's one int-minus-temporal
 * pair).  ray_add_fn / ray_sub_fn answer each cell as the temporal count
 * plus the integer, wrapped to the temporal lane (ray_date / ray_time keep
 * the low 32 bits, TIMESTAMP wraps in 64), and a null on either side is the
 * temporal null; a result that wraps onto the sentinel reads as null too.
 * The DAG below cannot carry that (promote() types DATE + I64 as I64 and
 * the narrow lane is lost), so the pair ran the boxed per-element loop at
 * ~27 ns a cell.  Here it is one typed pass over the raw counts: the same
 * wrap, the same nulls, the temporal type.  (A query lowers the same pairs
 * to the DAG itself: dag_temporal_int_arith, src/ops/query.c.) */
enum { TI_ADD, TI_SUB, TI_RSUB };          /* t + x, t - x, x - t */
enum { TI_VV, TI_VA, TI_AV };              /* t vec x vec, t vec x atom, t atom x vec */

typedef struct {
    const void* t;  const void* x;  void* out;
    int64_t tc, xc;                        /* the atom side's value */
    int8_t  tw, xt;                        /* temporal lane bytes, int type */
    uint8_t op, shape;
    _Atomic(uint8_t) has_null;             /* some cell is the sentinel */
} tempint_ctx_t;

static inline __attribute__((always_inline))
void tempint_span(tempint_ctx_t* c, int64_t lo, int64_t hi,
                  const int tw, const int8_t xt, const int op, const int shape) {
    const int32_t* t32 = (const int32_t*)c->t;
    const int64_t* t64 = (const int64_t*)c->t;
    bool any = false;
    for (int64_t j = lo; j < hi; j++) {
        int64_t tv = shape == TI_AV ? c->tc : tw == 4 ? (int64_t)t32[j] : t64[j];
        int64_t xv;
        bool xn = false;
        if (shape == TI_VA) xv = c->xc;
        else switch (xt) {
        case RAY_BOOL: case RAY_U8: xv = ((const uint8_t*)c->x)[j]; break;
        case RAY_I16: xv = ((const int16_t*)c->x)[j]; xn = xv == NULL_I16; break;
        case RAY_I32: xv = ((const int32_t*)c->x)[j]; xn = xv == NULL_I32; break;
        default:      xv = ((const int64_t*)c->x)[j]; xn = xv == NULL_I64; break;
        }
        if (tw == 4) {
            bool tn = shape != TI_AV && tv == NULL_I32;
            uint32_t a = (uint32_t)tv, b = (uint32_t)xv;
            uint32_t r = op == TI_ADD ? a + b : op == TI_SUB ? a - b : b - a;
            int32_t o = (tn || xn) ? NULL_I32 : (int32_t)r;
            ((int32_t*)c->out)[j] = o;
            any |= o == NULL_I32;
        } else {
            bool tn = shape != TI_AV && tv == NULL_I64;
            uint64_t a = (uint64_t)tv, b = (uint64_t)xv;
            uint64_t r = op == TI_ADD ? a + b : op == TI_SUB ? a - b : b - a;
            int64_t o = (tn || xn) ? NULL_I64 : (int64_t)r;
            ((int64_t*)c->out)[j] = o;
            any |= o == NULL_I64;
        }
    }
    /* a wrap onto the sentinel is a null too, as the boxed store reads it */
    if (any) atomic_store_explicit(&c->has_null, 1, memory_order_relaxed);
}

#define TEMPINT_SHAPES(TW, XT, OP)                                             \
    switch (c->shape) {                                                        \
    case TI_VV: tempint_span(c, lo, hi, TW, XT, OP, TI_VV); break;             \
    case TI_VA: tempint_span(c, lo, hi, TW, XT, OP, TI_VA); break;             \
    default:    tempint_span(c, lo, hi, TW, XT, OP, TI_AV); break;             \
    }
#define TEMPINT_OPS(TW, XT)                                                    \
    switch (c->op) {                                                           \
    case TI_ADD: TEMPINT_SHAPES(TW, XT, TI_ADD) break;                         \
    case TI_SUB: TEMPINT_SHAPES(TW, XT, TI_SUB) break;                         \
    default:     TEMPINT_SHAPES(TW, XT, TI_RSUB) break;                        \
    }
/* an atom offset is read once (xc): one instantiation serves every type */
#define TEMPINT_XTYPES(TW)                                                     \
    switch (c->shape == TI_VA ? RAY_I64 : c->xt) {                             \
    case RAY_BOOL: case RAY_U8: TEMPINT_OPS(TW, RAY_U8) break;                 \
    case RAY_I16: TEMPINT_OPS(TW, RAY_I16) break;                              \
    case RAY_I32: TEMPINT_OPS(TW, RAY_I32) break;                              \
    default:      TEMPINT_OPS(TW, RAY_I64) break;                              \
    }

static void tempint_fn(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    tempint_ctx_t* c = (tempint_ctx_t*)vctx;
    if (c->tw == 4) { TEMPINT_XTYPES(4) }
    else            { TEMPINT_XTYPES(8) }
}
#undef TEMPINT_XTYPES
#undef TEMPINT_OPS
#undef TEMPINT_SHAPES

_Atomic(uint64_t) ray_tempint_routes;

static bool tempint_is_int(int8_t t) {
    return t == RAY_BOOL || t == RAY_U8 || t == RAY_I16 || t == RAY_I32 || t == RAY_I64;
}

/* NULL when the operands are not a temporal-vs-integer +/- pair the typed
 * pass answers (the caller then takes its usual route); otherwise the
 * result vector of type `out_type` (the probe's), or an error.  Plain
 * vectors and atoms only: parted, LIST and the rest keep their paths. */
static ray_t* tempint_arith(uint16_t dag_opcode, ray_t* left, ray_t* right,
                            int8_t out_type, int64_t len) {
    if (dag_opcode != OP_ADD && dag_opcode != OP_SUB) return NULL;
    if (out_type != RAY_DATE && out_type != RAY_TIME && out_type != RAY_TIMESTAMP)
        return NULL;
    bool lvec = ray_is_vec(left), rvec = ray_is_vec(right);
    if (!lvec && !ray_is_atom(left)) return NULL;
    if (!rvec && !ray_is_atom(right)) return NULL;
    if (!lvec && !rvec) return NULL;
    int8_t lt = lvec ? left->type : (int8_t)-left->type;
    int8_t rt = rvec ? right->type : (int8_t)-right->type;
    ray_t *tv, *xv;
    uint8_t op;
    if (lt == out_type && tempint_is_int(rt)) {
        tv = left; xv = right; op = dag_opcode == OP_ADD ? TI_ADD : TI_SUB;
    } else if (rt == out_type && tempint_is_int(lt) &&
               (dag_opcode == OP_ADD || out_type == RAY_TIME)) {
        tv = right; xv = left; op = dag_opcode == OP_ADD ? TI_ADD : TI_RSUB;
    } else {
        return NULL;
    }
    bool tvec = tv == left ? lvec : rvec;
    bool xvec = xv == left ? lvec : rvec;
    ray_t* out = ray_vec_new(out_type, len);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = len;
    atomic_fetch_add_explicit(&ray_tempint_routes, 1, memory_order_relaxed);
    int tw = out_type == RAY_TIMESTAMP ? 8 : 4;
    /* A null atom is a null for every cell, as the builtin answers it. */
    if ((!tvec && RAY_ATOM_IS_NULL(tv)) || (!xvec && RAY_ATOM_IS_NULL(xv))) {
        if (tw == 4) { int32_t* d = (int32_t*)ray_data(out); for (int64_t j = 0; j < len; j++) d[j] = NULL_I32; }
        else         { int64_t* d = (int64_t*)ray_data(out); for (int64_t j = 0; j < len; j++) d[j] = NULL_I64; }
        out->attrs |= RAY_ATTR_HAS_NULLS;
        return out;
    }
    tempint_ctx_t c = {
        .t = tvec ? ray_data(tv) : NULL, .x = xvec ? ray_data(xv) : NULL,
        .out = ray_data(out),
        .tc = tvec ? 0 : tv->i64, .xc = xvec ? 0 : as_i64(xv),
        .tw = (int8_t)tw, .xt = xvec ? xv->type : (int8_t)-xv->type,
        .op = op, .shape = tvec && xvec ? TI_VV : tvec ? TI_VA : TI_AV,
    };
    ray_pool_t* pool = ray_pool_get();
    if (pool && len >= RAY_PARALLEL_THRESHOLD) {
        ray_pool_dispatch(pool, tempint_fn, &c, len);
        if (ray_interrupted() ||
            atomic_load_explicit(&pool->cancelled, memory_order_relaxed)) {
            ray_release(out);
            return ray_error("cancel", "interrupted");
        }
    } else {
        tempint_fn(&c, 0, 0, len);
    }
    if (atomic_load_explicit(&c.has_null, memory_order_relaxed))
        out->attrs |= RAY_ATTR_HAS_NULLS;
    return out;
}

/* ---- DATE / TIMESTAMP +/- TIME ----
 *
 * DATE + TIME, TIME + DATE, DATE - TIME, and the same with a TIMESTAMP: a
 * TIMESTAMP.  ray_add_fn / ray_sub_fn answer a cell as the point plus the
 * TIME's milliseconds in nanoseconds; a null on either side is null; a DATE
 * sum is exact and the null outside the TIMESTAMP range (date_shift_ns), a
 * TIMESTAMP sum wraps in 64 bits and reads as null when it lands on the
 * sentinel.  No DAG opcode carries the pair, so it ran the boxed
 * per-element loop; here it is one typed pass with the same answers. */
enum { TM_VV, TM_VA, TM_AV };              /* point vec time vec, point vec time atom, point atom time vec */

typedef struct {
    const void* p;  const int32_t* t;  int64_t* out;
    int64_t pc, tc;                        /* the atom side's value (tc in ns) */
    bool date, sub;
    uint8_t shape;
    _Atomic(uint8_t) has_null;
} tempms_ctx_t;

static inline __attribute__((always_inline))
void tempms_span(tempms_ctx_t* c, int64_t lo, int64_t hi,
                 const bool date, const bool sub, const int shape) {
    const int32_t* p32 = (const int32_t*)c->p;
    const int64_t* p64 = (const int64_t*)c->p;
    bool any = false;
    for (int64_t j = lo; j < hi; j++) {
        int64_t pv = shape == TM_AV ? c->pc : date ? (int64_t)p32[j] : p64[j];
        bool pn = shape != TM_AV && (date ? pv == NULL_I32 : pv == NULL_I64);
        int64_t tv;
        bool tn = false;
        if (shape == TM_VA) tv = c->tc;
        else { int32_t t = c->t[j]; tn = t == NULL_I32; tv = (int64_t)t * 1000000; }
        int64_t o;
        if (date) o = date_shift_ns(pv, false, tv, sub);
        else o = (int64_t)(sub ? (uint64_t)pv - (uint64_t)tv : (uint64_t)pv + (uint64_t)tv);
        o = pn || tn ? NULL_I64 : o;
        c->out[j] = o;
        any |= o == NULL_I64;
    }
    if (any) atomic_store_explicit(&c->has_null, 1, memory_order_relaxed);
}

#define TEMPMS_SHAPES(D, S)                                                    \
    switch (c->shape) {                                                        \
    case TM_VV: tempms_span(c, lo, hi, D, S, TM_VV); break;                    \
    case TM_VA: tempms_span(c, lo, hi, D, S, TM_VA); break;                    \
    default:    tempms_span(c, lo, hi, D, S, TM_AV); break;                    \
    }

static void tempms_fn(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    tempms_ctx_t* c = (tempms_ctx_t*)vctx;
    if (c->date) { if (c->sub) { TEMPMS_SHAPES(true, true) } else { TEMPMS_SHAPES(true, false) } }
    else         { if (c->sub) { TEMPMS_SHAPES(false, true) } else { TEMPMS_SHAPES(false, false) } }
}
#undef TEMPMS_SHAPES

_Atomic(uint64_t) ray_tempms_routes;

/* NULL when the operands are not a DATE or TIMESTAMP +/- TIME pair of plain
 * vectors and atoms (the caller then takes its usual route); otherwise the
 * TIMESTAMP result vector, or an error. */
static ray_t* tempms_arith(uint16_t dag_opcode, ray_t* left, ray_t* right, int64_t len) {
    if (dag_opcode != OP_ADD && dag_opcode != OP_SUB) return NULL;
    bool lvec = ray_is_vec(left), rvec = ray_is_vec(right);
    if (!lvec && !ray_is_atom(left)) return NULL;
    if (!rvec && !ray_is_atom(right)) return NULL;
    if (!lvec && !rvec) return NULL;
    int8_t lt = lvec ? left->type : (int8_t)-left->type;
    int8_t rt = rvec ? right->type : (int8_t)-right->type;
    ray_t *pv, *tv;
    if ((lt == RAY_DATE || lt == RAY_TIMESTAMP) && rt == RAY_TIME) { pv = left; tv = right; }
    else if (dag_opcode == OP_ADD && lt == RAY_TIME && (rt == RAY_DATE || rt == RAY_TIMESTAMP)) { pv = right; tv = left; }
    else return NULL;
    bool pvec = pv == left ? lvec : rvec, tvec = tv == left ? lvec : rvec;
    ray_t* out = ray_vec_new(RAY_TIMESTAMP, len);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = len;
    atomic_fetch_add_explicit(&ray_tempms_routes, 1, memory_order_relaxed);
    int64_t* d = (int64_t*)ray_data(out);
    if ((!pvec && RAY_ATOM_IS_NULL(pv)) || (!tvec && RAY_ATOM_IS_NULL(tv))) {
        for (int64_t j = 0; j < len; j++) d[j] = NULL_I64;
        if (len) out->attrs |= RAY_ATTR_HAS_NULLS;
        return out;
    }
    bool date = (pv == left ? lt : rt) == RAY_DATE;
    tempms_ctx_t c = {
        .p = pvec ? ray_data(pv) : NULL, .t = tvec ? (const int32_t*)ray_data(tv) : NULL,
        .out = d,
        .pc = pvec ? 0 : date ? (int64_t)pv->i32 : pv->i64,
        .tc = tvec ? 0 : (int64_t)tv->i32 * 1000000,
        .date = date, .sub = dag_opcode == OP_SUB,
        .shape = pvec && tvec ? TM_VV : pvec ? TM_VA : TM_AV,
    };
    ray_pool_t* pool = ray_pool_get();
    if (pool && len >= RAY_PARALLEL_THRESHOLD) {
        ray_pool_dispatch(pool, tempms_fn, &c, len);
        if (ray_interrupted() ||
            atomic_load_explicit(&pool->cancelled, memory_order_relaxed)) {
            ray_release(out);
            return ray_error("cancel", "interrupted");
        }
    } else {
        tempms_fn(&c, 0, 0, len);
    }
    if (atomic_load_explicit(&c.has_null, memory_order_relaxed))
        out->attrs |= RAY_ATTR_HAS_NULLS;
    return out;
}

/* The pass for a planned DATE or TIMESTAMP +/- TIME node (the executor,
 * src/ops/expr.c): two vectors of one length, or a vector and an atom. */
ray_t* ray_date_time_arith(uint16_t opcode, ray_t* left, ray_t* right) {
    bool lvec = ray_is_vec(left), rvec = ray_is_vec(right);
    if (lvec && rvec && left->len != right->len)
        return ray_error("length", "expr eval: binary op operand lengths must match, got %lld and %lld",
                         (long long)left->len, (long long)right->len);
    int64_t len = lvec ? left->len : rvec ? right->len : 1;
    ray_t* r = tempms_arith(opcode, left, right, len);
    return r ? r : ray_error("nyi", "expr eval: not a DATE or TIMESTAMP +/- TIME pair");
}

/* An element-wise op over a value that holds one list at several positions
 * maps that list once (#1627): the result for a shared list (and the
 * other operand, and the op) is kept for the rest of the outermost map and
 * reused, so the result shares as the operand does and the work is linear
 * in the distinct lists, not in the paths through them.  The memo holds a
 * reference to each kept result and drops it when the outermost map ends. */
static _Thread_local ray_walk_memo_t g_map_memo;
static inline bool map_memo_wanted(const ray_t* x) {
    return x && RAY_UNLIKELY(ray_wm_reused(x)) && !RAY_IS_ERR(x) &&
           (x->type == RAY_LIST || x->type == RAY_DICT || x->type == RAY_TABLE);
}
typedef struct { ray_binary_fn fn2; ray_unary_fn fn1; uint16_t op; ray_t* l; ray_t* r; } map_ctx_t;

/* atomic_map_binary_op_c over an empty operand: out of line, so the
 * mapper's own code is the same whatever the empty case does. */
static __attribute__((noinline)) ray_t*
atomic_map_binary_empty(ray_binary_fn fn, ray_t* left, int left_coll, ray_t* right, int right_coll) {
    /* Empty collection — no first element to probe, so fabricate a
     * zero-valued atom of each operand's element type and run `fn`
     * on it to learn the output type.  Without this the result was
     * hardcoded to I64 and lost the semantics of type-preserving
     * ops (e.g. `(xbar empty_TIME_col 10000)` returned an I64 empty
     * vector instead of a TIME one). */
    ray_t* la = left_coll  ? zero_atom_for_elem_type(left)  : left;
    ray_t* ra = right_coll ? zero_atom_for_elem_type(right) : right;
    ray_t* probe = (la && ra && !RAY_IS_ERR(la) && !RAY_IS_ERR(ra))
                   ? fn(la, ra) : NULL;
    /* The probe and the fabricated operands are ours.  A failed
     * probe — `(/ empty_DATE 2)`: ray_div_fn rejects the fabricated
     * DATE — that is not a type error, or a failed fabrication, is
     * freed and its message cleared; the empty result keeps its I64
     * fallback type.  A caller's own operand (not fabricated) is not
     * touched. */
    bool fab_failed = (left_coll  && la && RAY_IS_ERR(la)) ||
                      (right_coll && ra && RAY_IS_ERR(ra));
    bool failed = fab_failed || (probe && RAY_IS_ERR(probe));
    if (left_coll  && la) { if (RAY_IS_ERR(la)) ray_error_free(la); else ray_release(la); }
    if (right_coll && ra) { if (RAY_IS_ERR(ra)) ray_error_free(ra); else ray_release(ra); }
    /* the type error one element raises (#2096): the probe's, or a
     * second probe's (empty_probe_type_error) */
    ray_t* te = fab_failed ? NULL
              : empty_probe_type_error(fn, NULL, probe, left, left_coll, right, right_coll);
    if (te) { if (te != probe) probe_free(probe); return te; }
    if (probe && !RAY_IS_ERR(probe) && probe->type < 0) {
        int8_t t = (int8_t)(-probe->type);
        ray_release(probe);
        return ray_vec_new(t, 0);
    }
    if (probe) { if (RAY_IS_ERR(probe)) ray_error_free(probe); else ray_release(probe); }
    if (failed) ray_error_clear();
    return ray_vec_new(RAY_I64, 0);
}

/* atomic_map_unary_c over an empty collection: out of line, as
 * atomic_map_binary_empty. */
static __attribute__((noinline)) ray_t* atomic_map_unary_empty(ray_unary_fn fn, ray_t* arg) {
    /* Empty — fabricate a zero atom of the element type and run
     * `fn` to learn the output type; fall back to I64 if the
     * probe can't resolve a typed atom.  The probe is ours: a
     * failed one (or a failed fabricated operand) is freed and its
     * message cleared, since only the type is wanted from it. */
    ray_t* z = zero_atom_for_elem_type(arg);
    ray_t* probe = (z && !RAY_IS_ERR(z)) ? fn(z) : NULL;
    bool fab_failed = z && RAY_IS_ERR(z);
    bool failed = fab_failed || (probe && RAY_IS_ERR(probe));
    if (z) { if (RAY_IS_ERR(z)) ray_error_free(z); else ray_release(z); }
    /* the type error one element raises (#2096) */
    ray_t* te = fab_failed ? NULL
              : empty_probe_type_error(NULL, fn, probe, arg, 1, NULL, 0);
    if (te) { if (te != probe) probe_free(probe); return te; }
    if (probe && !RAY_IS_ERR(probe) && probe->type < 0) {
        int8_t t = (int8_t)(-probe->type);
        ray_release(probe);
        return ray_vec_new(t, 0);
    }
    if (probe) { if (RAY_IS_ERR(probe)) ray_error_free(probe); else ray_release(probe); }
    if (failed) ray_error_clear();
    return ray_vec_new(RAY_I64, 0);
}

static inline __attribute__((always_inline)) ray_t* atomic_map_binary_op_c(ray_binary_fn fn, uint16_t dag_opcode, ray_t* left, ray_t* right);
static inline __attribute__((always_inline)) ray_t* atomic_map_unary_c(ray_unary_fn fn, ray_t* arg);
static ray_t* map_binary_run(void* p) {
    map_ctx_t* c = p;
    return atomic_map_binary_op_c(c->fn2, c->op, c->l, c->r);
}
static ray_t* map_unary_run(void* p) {
    map_ctx_t* c = p;
    return atomic_map_unary_c(c->fn1, c->l);
}
/* The shortest typed vector a builtin's vector kernel runs on from the
 * per-element maps below (#1756).  The kernel's graph costs about 4 800
 * instructions to build and run whatever the length, the boxed map about
 * 720 per element, so they cross at six or seven elements. */
#define MAP_KERNEL_MIN_LEN 8

__attribute__((noinline))
static ray_t* atomic_map_binary_op_memo(ray_binary_fn fn, uint16_t dag_opcode, ray_t* left, ray_t* right) {
    /* user-space pointers are below 2^48: the opcode fits above fn */
    uint64_t tag = (uint64_t)(uintptr_t)fn ^ ((uint64_t)dag_opcode << 48);
    map_ctx_t c = { fn, NULL, dag_opcode, left, right };
    return ray_wm_result(&g_map_memo, left, right, tag, map_binary_run, &c);
}
/* Let go of a vector a fast path allocated and will not answer with: a
 * failed ray_vec_new is an owned error, freed (ray_release leaves errors
 * alone), so falling back to the slow path keeps nothing. */
static inline void map_drop_vec(ray_t* v) {
    if (!v) return;
    if (RAY_IS_ERR(v)) ray_error_free(v); else ray_release(v);
}

/* A pair of cells the binary map read with collection_elem, one of them an
 * error: the error the map answers, with what it read released.  An error
 * read from a typed vector is the map's own (the oom of the cell's atom, or
 * the type error of a cell it cannot read) and is the answer; a LIST holds
 * its cells, so an error there is the list's, not the map's, and the
 * answer is a type error as before. */
static ray_t* map_cell_error(ray_t* left, int left_coll, ray_t* a, int la,
                             ray_t* right, int right_coll, ray_t* b, int ra) {
    bool own_a = left_coll && left->type != RAY_LIST && RAY_IS_ERR(a);
    bool own_b = right_coll && right->type != RAY_LIST && RAY_IS_ERR(b);
    if (la && !RAY_IS_ERR(a)) ray_release(a);
    if (ra && !RAY_IS_ERR(b)) ray_release(b);
    if (own_a && own_b) ray_error_free(b);
    if (own_a) return a;
    if (own_b) return b;
    return ray_error("type", "map: an element's call answered no value");
}

/* Whether a cell's result is a number a typed numeric or temporal vector
 * holds as itself: store_typed_elem reads any other atom (a GUID, symbol or
 * string) through its integer field. */
static inline bool map_cell_is_number(ray_t* x) {
    switch (x->type) {
    case -RAY_BOOL: case -RAY_U8: case -RAY_I16: case -RAY_I32: case -RAY_I64:
    case -RAY_F32: case -RAY_F64: case -RAY_DATE: case -RAY_TIME:
    case -RAY_TIMESTAMP: case -RAY_TIMESPAN:
        return true;
    default:
        return false;
    }
}

/* The numeric and temporal types: a value of one casts to any other. */
static inline bool fill_num_type(int8_t t) {
    switch (t) {
    case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
    case RAY_F32: case RAY_F64: case RAY_DATE: case RAY_TIME:
    case RAY_TIMESTAMP: case RAY_TIMESPAN:
        return true;
    default:
        return false;
    }
}

/* fill_cast_replacement's answer for a cast `as` refuses (a TIMESPAN and a
 * DATE, TIME or TIMESTAMP): not an object, never released. */
static ray_t g_fill_cast_refused;

/* fill's replacement cast to the type of the vector it fills, when both are
 * numeric or temporal and of different types: (as 'T replacement).  NULL
 * when there is nothing to cast, &g_fill_cast_refused when `as` refuses the
 * cast; an allocation failure is its error. */
static ray_t* fill_cast_replacement(ray_t* r, ray_t* v) {
    if (!r || !v || RAY_IS_ERR(r) || RAY_IS_ERR(v) || !ray_is_vec(v)) return NULL;
    int8_t vt = v->type;
    int8_t rt = ray_is_vec(r) ? r->type : r->type < 0 ? (int8_t)-r->type : 0;
    if (rt == vt || !fill_num_type(vt) || !fill_num_type(rt)) return NULL;
    const char* tn = ray_type_name(vt);
    ray_t* tsym = ray_sym(ray_sym_intern(tn, strlen(tn)));
    if (!tsym || RAY_IS_ERR(tsym)) return tsym ? tsym : ray_error("oom", NULL);
    ray_t* c = ray_cast_fn(tsym, r);
    ray_release(tsym);
    if (!c) return NULL;
    if (RAY_IS_ERR(c)) {
        if (strcmp(ray_err_code(c), "oom") == 0) return c;
        ray_error_free(c);
        ray_error_clear();
        return &g_fill_cast_refused;
    }
    int8_t ct = ray_is_vec(c) ? c->type : (int8_t)-c->type;
    if (ct != vt) { ray_release(c); return &g_fill_cast_refused; }
    return c;
}

/* whether fill's replacement and vector are of different types: the cheap
 * test before fill_other_type */
static inline bool fill_types_differ(ray_t* r, ray_t* v) {
    /* an atom of the vector's type has the negated tag, a vector its tag */
    return r->type != -v->type && r->type != v->type;
}

/* fill over a vector with a replacement of another type (the rule above
 * atomic_map_binary_op_c's call); NULL when the general path answers. */
static __attribute__((noinline)) ray_t* fill_other_type(uint16_t dag_opcode, ray_t* left, ray_t* right) {
    ray_binary_fn fn = ray_fill_fn;

    ray_t* cast = fill_cast_replacement(left, right);
    if (cast == &g_fill_cast_refused) {
        /* the LIST of each cell, null or not first: the vector's cells
         * mapped as a list's.  With no null nothing is replaced, and
         * the vector answers as itself below. */
        bool any_null = false;
        for (int64_t i = 0; i < right->len && !any_null; i++)
            any_null = ray_vec_is_null(right, i);
        if (any_null) {
            ray_t* cells = ray_list_new(right->len);
            for (int64_t i = 0; i < right->len && cells && !RAY_IS_ERR(cells); i++) {
                int a = 0;
                ray_t* e = collection_elem(right, i, &a);
                if (RAY_IS_ERR(e)) { ray_release(cells); return e; }
                cells = ray_list_append_take(cells, e);
                if (a) ray_release(e);
            }
            if (!cells || RAY_IS_ERR(cells)) return cells ? cells : ray_error("oom", NULL);
            ray_t* r = atomic_map_binary_op(fn, dag_opcode, left, cells);
            ray_release(cells);
            return r;
        }
        return NULL;
    }
    if (cast) {
        if (RAY_IS_ERR(cast)) return cast;
        ray_t* r = atomic_map_binary_op(fn, dag_opcode, cast, right);
        ray_release(cast);
        return r;
    }
    return NULL;
}


/* == or != of a SYM vector and the string "": one cell against "" is
 * equal when the cell is the null symbol (ray_eq_fn / ray_neq_fn read both
 * atoms as null), as against the null SYM atom.  So the pair is mapped as
 * the vector against that atom, which the SYM-atom fast path (R7) answers
 * on the vector's raw ids, pool-parallel, instead of a boxed atom a row.
 * Outside a query a non-null cell against any other string is a type
 * error.  The caller passes a SYM vector and a string atom (two atoms
 * were answered before); NULL when the string is not "".  Kept out of
 * line: the common SYM-atom compare does not pay for it. */
__attribute__((noinline))
static ray_t* map_sym_vec_empty_str(ray_binary_fn fn, uint16_t dag_opcode, ray_t* left, ray_t* right) {
    bool lv = left->type == RAY_SYM;
    if (!RAY_ATOM_IS_NULL(lv ? right : left)) return NULL;
    ray_t* ns = ray_sym(0);
    if (RAY_IS_ERR(ns)) return ns;
    ray_t* r = lv ? atomic_map_binary_op(fn, dag_opcode, left, ns)
                  : atomic_map_binary_op(fn, dag_opcode, ns, right);
    ray_release(ns);
    return r;
}

static bool map_memo_dict_op(ray_binary_fn fn) {
    return fn == ray_add_fn || fn == ray_sub_fn || fn == ray_mul_fn ||
           fn == ray_div_fn || fn == ray_idiv_fn || fn == ray_mod_fn;
}

static bool map_memo_wanted_binary(ray_binary_fn fn, const ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return false;
    if (map_memo_wanted(x)) return true;
    if (map_memo_dict_op(fn)) {
        if (x->type == RAY_DICT) {
            if (g_map_memo.active) return ray_wm_rc(x) > 1;
            return ray_dict_vals((ray_t*)x)->type == RAY_LIST;
        }
    }
    return false;
}

bool ray_map_memo_active(void) {
    return g_map_memo.active;
}

ray_t* atomic_map_binary_op_memo_run(ray_binary_fn fn, uint16_t dag_opcode, ray_t* left, ray_t* right) {
    return atomic_map_binary_op_memo(fn, dag_opcode, left, right);
}

ray_t* atomic_map_binary_op(ray_binary_fn fn, uint16_t dag_opcode, ray_t* left, ray_t* right) {
    if (RAY_UNLIKELY(map_memo_wanted_binary(fn, left) || map_memo_wanted_binary(fn, right)))
        return atomic_map_binary_op_memo(fn, dag_opcode, left, right);
    return atomic_map_binary_op_c(fn, dag_opcode, left, right);
}
static inline __attribute__((always_inline)) ray_t* atomic_map_binary_op_c(ray_binary_fn fn, uint16_t dag_opcode, ray_t* left, ray_t* right) {
    if ((fn == ray_add_fn || fn == ray_sub_fn || fn == ray_mul_fn ||
         fn == ray_div_fn || fn == ray_idiv_fn || fn == ray_mod_fn) &&
        left && right && !RAY_IS_ERR(left) && !RAY_IS_ERR(right) &&
        left->type != RAY_LIST && right->type != RAY_LIST &&
        (left->type == RAY_DICT || right->type == RAY_DICT))
        return fn(left, right);
    if (fn == ray_eq_fn && left && right && !RAY_IS_ERR(left) && !RAY_IS_ERR(right) &&
        (left->type == RAY_DICT || right->type == RAY_DICT ||
                            left->type == RAY_TABLE || right->type == RAY_TABLE))
        return fn(left, right);
    if ((left && !RAY_IS_ERR(left) && RAY_IS_PARTED(left->type)) ||
        (right && !RAY_IS_ERR(right) && RAY_IS_PARTED(right->type)))
        return atomic_map_binary_parted(fn, dag_opcode, left, right);

    /* fill of a numeric or temporal vector with a replacement of another
     * such type: the replacement is cast to the vector's type, as (as 'T r)
     * would, so the result is the vector's type whichever cell comes first
     * (#1778).  A replacement the cast refuses keeps the LIST of each cell
     * (#1777). */
    /* fill / dyadic min / max over a fixed-width vector: one typed pass
     * (fastmap_fill, fastmap_minmax); NULL keeps the shape on the mapper */
    if (fn == ray_fill_fn || fn == ray_min2_fn || fn == ray_max2_fn) {
        ray_t* r = fn == ray_fill_fn ? fastmap_fill(left, right)
                                     : fastmap_minmax(fn == ray_min2_fn, left, right);
        if (r) return r;
        if (fn == ray_fill_fn && fill_types_differ(left, right)) {
            r = fill_other_type(dag_opcode, left, right);
            if (r) return r;
        }
    }

    bool duration_binary = fn == ray_add_fn || fn == ray_sub_fn || fn == ray_mul_fn ||
        fn == ray_div_fn || fn == ray_idiv_fn || fn == ray_mod_fn || fn == ray_xbar_fn ||
        fn == ray_eq_fn || fn == ray_neq_fn || fn == ray_lt_fn || fn == ray_lte_fn ||
        fn == ray_gt_fn || fn == ray_gte_fn;
    if (duration_binary && left->type != RAY_LIST && right->type != RAY_LIST &&
        (ray_has_timespan(left) || ray_has_timespan(right) ||
         (fn == ray_sub_fn && ray_point_diff(left, right))))
        return fn(left, right);

    int left_coll = is_collection(left);
    int right_coll = is_collection(right);

    if (!left_coll && !right_coll) return fn(left, right);
    /* A SYM value against a string in a query: the whole operand at once, by
     * the symbol the string spells (ray_cmp_sym_text, #1936) */
    if (RAY_UNLIKELY(left->type == RAY_SYM || right->type == RAY_SYM ||
                     left->type == -RAY_SYM || right->type == -RAY_SYM)) {
        uint16_t sop = fn == ray_eq_fn ? OP_EQ : fn == ray_neq_fn ? OP_NE :
                       fn == ray_lt_fn ? OP_LT : fn == ray_lte_fn ? OP_LE :
                       fn == ray_gt_fn ? OP_GT : fn == ray_gte_fn ? OP_GE : 0;
        if (sop) {
            ray_t* r = ray_cmp_sym_text(sop, left, right);
            if (r) return r;
            if ((sop == OP_EQ || sop == OP_NE) && (left->type == -RAY_STR || right->type == -RAY_STR)) {
                r = map_sym_vec_empty_str(fn, dag_opcode, left, right);
                if (r) return r;
            }
        }
    }
    /* A list's cells are mapped through here again (atomic_map_unary). */
    if ((left->type == RAY_LIST || right->type == RAY_LIST) && RAY_UNLIKELY(ray_stack_short()))
        return ray_error("limit", "value nested too deep for this thread's stack");

    int64_t len;
    if (left_coll && right_coll) {
        /* Both operands are vectors: lengths MUST match.  Silently
         * truncating to the shorter (the prior behaviour) hid a real
         * error and diverged from the compiled/VM path, which already
         * rejects the mismatch (src/ops/expr.c).  A 1-element vector
         * does NOT broadcast (only a true atom does — see the
         * !left_coll/!right_coll branch). */
        if (ray_len(left) != ray_len(right)) {
            const char* opn = dag_opcode ? ray_opcode_name(dag_opcode) : NULL;
            return ray_error("length", "%s: operand lengths must match, got %lld and %lld",
                             opn ? opn : "binary op",
                             (long long)ray_len(left), (long long)ray_len(right));
        }
        len = ray_len(left);
    } else {
        len = left_coll ? ray_len(left) : ray_len(right);
    }

    if (len == 0) return atomic_map_binary_empty(fn, left, left_coll, right, right_coll);

    /* Probe first element to determine output type */
    int la0 = 0, ra0 = 0;
    ray_t* a0 = left_coll  ? collection_elem(left, 0, &la0)  : left;
    ray_t* b0 = right_coll ? collection_elem(right, 0, &ra0) : right;
    ray_t* e0;
    if (RAY_IS_ERR(a0) || RAY_IS_ERR(b0))
        return map_cell_error(left, left_coll, a0, la0, right, right_coll, b0, ra0);
    if (is_collection(a0) || is_collection(b0)) {
        e0 = atomic_map_binary(fn, a0, b0);
    } else {
        e0 = fn(a0, b0);
    }
    if (la0) ray_release(a0);
    if (ra0) ray_release(b0);
    if (RAY_IS_ERR(e0)) return e0;

    int8_t out_type = -(e0->type);  /* atom type (-RAY_I64) → vector type (RAY_I64) */

    /* If either input is a boxed list (mixed types), always use boxed list output
     * to preserve type heterogeneity */
    int force_boxed = (left_coll && left->type == RAY_LIST) ||
                      (right_coll && right->type == RAY_LIST);

    /* The probe's type is the result type: the builtins take it from the
     * promotion table (ray_num_type, core/types.h), the same for either
     * operand order and for atoms as for vectors (#972), and the DAG below
     * plans the same one.  The one adjustment left is for a left vector
     * outside the numeric table (temporal, TIMESPAN, ...): an I32 probe
     * answers I64 there, as it always has (DATE - DATE days, (min span 5i)). */
    if (out_type == RAY_I32 && left_coll && ray_is_vec(left) &&
        !ray_num_type(left->type, left->type) && !RAY_ATOM_IS_NULL(e0))
        out_type = RAY_I64;

    /* `div` is registered without its opcode (the query compiler maps the
     * name itself); here, past the checks whose messages name the opcode,
     * it is what lets a typed vector reach the floor-division kernel
     * instead of the boxed per-element loop (#1756), from the length where
     * the kernel is the cheaper (MAP_KERNEL_MIN_LEN).  A B8 operand has no
     * kernel there (the DAG path takes no BOOL) and would only pay for
     * the attempt, so it keeps the boxed loop as it was */
    if (RAY_UNLIKELY(dag_opcode == 0) && fn == ray_idiv_fn && len >= MAP_KERNEL_MIN_LEN &&
        left->type != RAY_BOOL && left->type != -RAY_BOOL &&
        right->type != RAY_BOOL && right->type != -RAY_BOOL) dag_opcode = OP_IDIV;

    if (!force_boxed) {
        ray_t* r = tempint_arith(dag_opcode, left, right, out_type, len);
        if (r) { ray_release(e0); return r; }
        if (out_type == RAY_TIMESTAMP) {
            r = tempms_arith(dag_opcode, left, right, len);
            if (r) { ray_release(e0); return r; }
        }
    }

    /* DAG executor — for F64 and comparisons */
    if (!force_boxed && dag_opcode > 0) {
        int is_idiv = (dag_opcode == OP_MOD);
        int is_cmp  = (dag_opcode >= OP_EQ && dag_opcode <= OP_GE);
        int is_pow  = (dag_opcode == OP_POW);

        /* Classify operands: numeric/temporal vectors or scalars */
        int8_t lt = left_coll ? left->type : -(left->type);
        int8_t rt = right_coll ? right->type : -(right->type);
        #define IS_NUM_TYPE(t) ((t)==RAY_I64||(t)==RAY_F64||(t)==RAY_F32||(t)==RAY_I32||(t)==RAY_I16|| \
                                (t)==RAY_U8||(t)==RAY_DATE||(t)==RAY_TIME||(t)==RAY_TIMESTAMP)
        #define IS_POW_TYPE(t) ((t)==RAY_BOOL||(t)==RAY_U8||(t)==RAY_I16||(t)==RAY_I32|| \
                                (t)==RAY_I64||(t)==RAY_F64)
        int l_num_vec = left_coll && ray_is_vec(left) && (is_pow ? IS_POW_TYPE(lt) : IS_NUM_TYPE(lt));
        int r_num_vec = right_coll && ray_is_vec(right) && (is_pow ? IS_POW_TYPE(rt) : IS_NUM_TYPE(rt));
        int l_num_scalar = !left_coll && (is_pow ? IS_POW_TYPE(lt) : IS_NUM_TYPE(lt));
        int r_num_scalar = !right_coll && (is_pow ? IS_POW_TYPE(rt) : IS_NUM_TYPE(rt));
        #undef IS_POW_TYPE
        #undef IS_NUM_TYPE

        int can_dag = (l_num_vec || r_num_vec) &&
                      (l_num_vec || l_num_scalar) && (r_num_vec || r_num_scalar);
        /* Null scalar atoms lose their null bit in DAG constants — use slow path */
        if (l_num_scalar && RAY_ATOM_IS_NULL(left)) can_dag = 0;
        if (r_num_scalar && RAY_ATOM_IS_NULL(right)) can_dag = 0;
        /* Null-bearing vectors route through the DAG too: the null model is
         * sentinel-based end to end (bitmap decommissioned), and expr.c's
         * kernels are sentinel-aware (null-fusion) — the old bail predated
         * that and silently degraded every nullable-vector op to the boxed
         * per-element loop. */

        /* Div/mod: only I64×I64 (executor has floor-div semantics for I64) */
        if (is_idiv && !(lt == RAY_I64 && rt == RAY_I64)) can_dag = 0;
        /* Comparisons of different numeric types run through the DAG as well:
         * the result is a BOOL, so there is no type tag to lose, and the
         * kernels compare integer-family operands as int64 and anything with a
         * float as double, as ray_eq_fn and friends do.  A temporal operand of
         * a different type is still refused just below.  (Same-type-only
         * sent (== u8vec 7), an integer literal against a narrower or float
         * vector, to the boxed per-element loop: 24 - 37 ms per million rows.) */
        /* Cross-type temporal: DAG promote() loses type tag (int+TIMESTAMP→I64 not TIMESTAMP).
         * POW rejects temporals entirely; its scalar builtin treats power as
         * a numeric-only operation and returns F64. */
        {   int lt_temp = (lt==RAY_DATE||lt==RAY_TIME||lt==RAY_TIMESTAMP);
            int rt_temp = (rt==RAY_DATE||rt==RAY_TIME||rt==RAY_TIMESTAMP);
            if (is_pow && (lt_temp || rt_temp)) can_dag = 0;
            else if ((lt_temp || rt_temp) && lt != rt) can_dag = 0;
        }

        if (can_dag) {
                ray_graph_t* g = ray_graph_new_small(NULL);
                if (g) {
                    /* A scalar on the left of a comparison with a vector is
                     * the mirrored comparison with the scalar on the right
                     * ((< 7 v) is (> v 7)), the shape the typed kernels
                     * broadcast.  Null-as-minimum is symmetric, so the
                     * answer is the same. */
                    ray_t* dl = left;
                    ray_t* dr = right;
                    int dl_scalar = l_num_scalar, dr_scalar = r_num_scalar;
                    uint16_t dop = dag_opcode;
                    if (is_cmp && l_num_scalar && r_num_vec) {
                        dl = right; dr = left;
                        dl_scalar = r_num_scalar; dr_scalar = l_num_scalar;
                        switch (dag_opcode) {
                        case OP_LT: dop = OP_GT; break;
                        case OP_LE: dop = OP_GE; break;
                        case OP_GT: dop = OP_LT; break;
                        case OP_GE: dop = OP_LE; break;
                        default: break;
                        }
                    }
                    /* Build left operand node */
                    ray_op_t* lop = NULL;
                    if (dl_scalar) {
                        if (dl->type == -RAY_F64)
                            lop = ray_const_f64(g, dl->f64);
                        /* The exact-width scalar-left kernel checks the literal's
                         * runtime tag, not just the DAG node's out_type. */
                        else if (dl->type == -RAY_F32 ||
                                 ((dop == OP_ADD || dop == OP_SUB || dop == OP_MUL) &&
                                  (lt == RAY_I16 || lt == RAY_I32) && lt == rt))
                            lop = ray_const_atom(g, dl);
                        else {
                            int64_t sv = as_i64(dl);
                            lop = ray_const_i64(g, sv);
                            if (lop) lop->out_type = -(dl->type);
                        }
                    } else {
                        lop = ray_const_vec(g, dl);
                    }
                    ray_op_t* rop = NULL;
                    if (dr_scalar) {
                        if (dr->type == -RAY_F64)
                            rop = ray_const_f64(g, dr->f64);
                        else if (dr->type == -RAY_F32)
                            rop = ray_const_atom(g, dr);
                        else {
                            int64_t sv = as_i64(dr);
                            rop = ray_const_i64(g, sv);
                            if (rop) rop->out_type = -(dr->type);
                        }
                    } else {
                        rop = ray_const_vec(g, dr);
                    }
                    if (lop && rop) {
                        ray_op_t* root = ray_binop(g, dop, lop, rop);
                        if (root) {
                            if (is_idiv) root->out_type = RAY_I64;
                            ray_t* result = ray_execute(g, root);
                            ray_graph_free(g);
                            /* a cancelled query stays cancelled: the
                             * per-element loop below is not its answer */
                            if (result && RAY_IS_ERR(result)) {
                                if (strcmp(ray_err_code(result), "cancel") == 0) { ray_release(e0); return result; }
                                ray_error_free(result);
                                result = NULL;
                            }
                            if (result && !RAY_IS_ERR(result)) {
                                /* Restore temporal type tag if promote() collapsed it */
                                if (ray_is_vec(result) && result->type != out_type &&
                                    ray_elem_size(result->type) == ray_elem_size(out_type))
                                    result->type = out_type;
                                ray_release(e0);
                                return result;
                            }
                        } else { ray_graph_free(g); }
                    } else { ray_graph_free(g); }
                }
            }
        }
    /* B8 comparisons: both operands B8 (the DAG path above takes no BOOL). */
    if (!force_boxed && dag_opcode >= OP_EQ && dag_opcode <= OP_GE && out_type == RAY_BOOL) {
        ray_t* r = bool_cmp_fast(dag_opcode, left, right);
        if (r) { ray_release(e0); return r; }
    }
    /* R7 fast path: (== or !=) of SYM-vec against a SYM atom.
     *
     * The DAG path above doesn't handle SYM (IS_NUM_TYPE excludes it),
     * so without this, ray_neq_fn / ray_eq_fn fan out to one allocation
     * per row in the slow loop.  At 5M rows the per-element bool atom
     * thrash dominates: `(!= URL nu)` standalone takes 113 ms when the
     * raw work is one i64 lookup + N width-truncated cmpneq.
     *
     * Handles either operand order; output is RAY_BOOL.  Canonical empty SYM
     * uses id 0, so value comparison also preserves empty/null equality. */
    if (!force_boxed && (dag_opcode == OP_EQ || dag_opcode == OP_NE) &&
        out_type == RAY_BOOL) {
        int l_is_sym_vec = left_coll  && ray_is_vec(left)  && left->type  == RAY_SYM;
        int r_is_sym_vec = right_coll && ray_is_vec(right) && right->type == RAY_SYM;
        int l_is_sym_atom = !left_coll  && left  && left->type  == -RAY_SYM;
        int r_is_sym_atom = !right_coll && right && right->type == -RAY_SYM;
        if ((l_is_sym_vec && r_is_sym_atom) || (r_is_sym_vec && l_is_sym_atom)) {
            ray_t* vv  = l_is_sym_vec ? left  : right;
            ray_t* atom = l_is_sym_vec ? right : left;
            int64_t n = vv->len;

            ray_t* out = ray_vec_new(RAY_BOOL, n);
            if (out && !RAY_IS_ERR(out)) {
                out->len = n;
                bool*    obuf = (bool*)ray_data(out);
                const void* src = ray_data(vv);
                uint8_t va = vv->attrs;
                int64_t target = atom->i64;
                bool    invert = (dag_opcode == OP_NE);

                /* sym-domain Phase 2: the loops below compare RAW cell
                 * ids, which are positions in the COLUMN's domain.  The
                 * atom carries a runtime id — re-express it in the
                 * column's domain once before the loops.  Runtime-domain
                 * columns keep the raw id (byte-identical fast path).
                 * Literal absent from the domain ⇒ equals no cell: ==
                 * all-false, != all-true. */
                int target_absent = 0;
                struct ray_sym_domain_s* dom = ray_sym_vec_domain(vv);
                if (dom != ray_sym_runtime_domain()) {
                    ray_t* ts = ray_sym_str(atom->i64);
                    int64_t pos = ts ? ray_sym_domain_find_one(dom,
                                          ray_str_ptr(ts),
                                          ray_str_len(ts))
                                     : -1;
                    if (pos >= 0) target = pos;
                    else          target_absent = 1;
                }

                if (target_absent) {
                    bool fill = invert; /* != absent → true; == absent → false */
                    for (int64_t i = 0; i < n; i++) obuf[i] = fill;
                } else {
                    /* Canonical null is raw id 0, so the compare remains a
                     * tight per-width raw-id loop, pool-parallel above the
                     * shared morsel threshold (symcmp_eq_fn). */
                    symcmp_ctx_t sctx = {
                        .ld = src, .rd = NULL, .lattrs = va, .rattrs = 0,
                        .target = target, .lut = NULL, .lcount = 0,
                        .obuf = obuf, .invert = invert,
                    };
                    symcmp_eq_run(&sctx, n);
                }
                ray_release(e0);
                return out;
            }
            map_drop_vec(out);   /* a failed ray_vec_new is an owned error */
            /* Fall through to slow path on allocation failure. */
        }
    }

    /* R8 fast path: (== or !=) of SYM-vec against SYM-vec.
     *
     * Same rationale as R7 — the DAG path excludes SYM, so without this a
     * vector-vector symbol compare fans out to one boxed compare per row
     * (measured 53 ms for 596k rows when the raw work is an id compare).
     * Same-domain vectors (including both-runtime, the common case)
     * compare raw cell ids width-aware.  Cross-domain pairs translate the
     * LEFT vocabulary into the RIGHT domain once — positions, not rows —
     * then compare in the right id space; an untranslatable left id
     * matches nothing.  Canonical null is raw id 0 and needs no side bitmap. */
    if (!force_boxed && (dag_opcode == OP_EQ || dag_opcode == OP_NE) &&
        out_type == RAY_BOOL &&
        left_coll && right_coll && ray_is_vec(left) && ray_is_vec(right) &&
        left->type == RAY_SYM && right->type == RAY_SYM) {
        int64_t n = left->len;  /* lengths verified equal above */
        struct ray_sym_domain_s* ldom = ray_sym_vec_domain(left);
        struct ray_sym_domain_s* rdom = ray_sym_vec_domain(right);
        int64_t lcount = (ldom == rdom) ? 0 : ray_sym_domain_count(ldom);
        if (ldom == rdom || (lcount >= 0 && lcount <= (int64_t)1 << 22)) {
            ray_t* out = ray_vec_new(RAY_BOOL, n);
            ray_t* lut_hdr = NULL;
            int64_t* lut = NULL;
            /* Fewer rows than half the left vocabulary: the left CELLS are
             * translated instead (each distinct one once, through the
             * pair's translation cache), so the cost follows the rows. */
            ray_t* lpos_hdr = NULL;
            if (ldom != rdom && lcount > 0 && n < lcount / 2 && out && !RAY_IS_ERR(out)) {
                lpos_hdr = ray_alloc(n * (int64_t)sizeof(int64_t));
                if (lpos_hdr) {
                    int64_t* lp = (int64_t*)ray_data(lpos_hdr);
                    for (int64_t i = 0; i < n; i++)
                        lp[i] = ray_read_sym(ray_data(left), i, RAY_SYM, left->attrs);
                    if (ray_sym_domain_xlat(ldom, rdom, lp, n, lp) < 0) {
                        ray_release(lpos_hdr);
                        lpos_hdr = NULL;
                    }
                }
            } else if (ldom != rdom && lcount > 0 && out && !RAY_IS_ERR(out)) {
                lut_hdr = ray_alloc(lcount * (int64_t)sizeof(int64_t));
                if (lut_hdr) {
                    lut = (int64_t*)ray_data(lut_hdr);
                    for (int64_t p = 0; p < lcount; p++) {
                        ray_t* sstr = ray_sym_domain_str(ldom, p);
                        lut[p] = sstr ? ray_sym_domain_find(rdom,
                                                            ray_str_ptr(sstr),
                                                            ray_str_len(sstr))
                                      : -1;
                    }
                }
            }
            if (out && !RAY_IS_ERR(out) && (ldom == rdom || lcount == 0 || lut || lpos_hdr)) {
                out->len = n;
                bool* obuf = (bool*)ray_data(out);
                const void* ld = lpos_hdr ? ray_data(lpos_hdr) : ray_data(left);
                const void* rd = ray_data(right);
                uint8_t lattrs = lpos_hdr ? (uint8_t)RAY_SYM_W64 : left->attrs, rattrs = right->attrs;
                bool invert = (dag_opcode == OP_NE);
                symcmp_ctx_t sctx = {
                    .ld = ld, .rd = rd, .lattrs = lattrs, .rattrs = rattrs,
                    .target = 0,
                    .lut = (ldom == rdom) ? NULL : lut,
                    .lcount = lcount,
                    .obuf = obuf, .invert = invert,
                };
                symcmp_eq_run(&sctx, n);
                if (lut_hdr) ray_release(lut_hdr);
                if (lpos_hdr) ray_release(lpos_hdr);
                ray_release(e0);
                return out;
            }
            if (lut_hdr) ray_release(lut_hdr);
            if (lpos_hdr) ray_release(lpos_hdr);
            map_drop_vec(out);   /* a failed ray_vec_new is an owned error */
            /* Fall through to slow path on allocation failure. */
        }
    }

    /* R9 fast path: SYM ordering compares (< <= > >=), vec-vec and
     * vec-vs-atom.  Lexicographic order (the char_str_cmp / build_enum_rank
     * comparator) is precomputed once over the domain VOCABULARY — a rank
     * LUT for vec-vec (union-ranked across two domains so equal strings
     * rank equal), a three-way verdict LUT for vec-vs-atom — then the row
     * loop is pure integer reads, pool-parallel; canonical null is id 0. */
    if (!force_boxed && out_type == RAY_BOOL &&
        (dag_opcode == OP_LT || dag_opcode == OP_LE ||
         dag_opcode == OP_GT || dag_opcode == OP_GE)) {
        int l_sym_vec = left_coll  && ray_is_vec(left)  && left->type  == RAY_SYM;
        int r_sym_vec = right_coll && ray_is_vec(right) && right->type == RAY_SYM;
        int l_sym_atom = !left_coll  && left  && left->type  == -RAY_SYM;
        int r_sym_atom = !right_coll && right && right->type == -RAY_SYM;

        if (l_sym_vec && r_sym_vec) {
            struct ray_sym_domain_s* ldom = ray_sym_vec_domain(left);
            struct ray_sym_domain_s* rdom = ray_sym_vec_domain(right);
            int64_t dl = ray_sym_domain_count(ldom);
            int64_t dr = (rdom == ldom) ? 0 : ray_sym_domain_count(rdom);
            if (dl >= 0 && dl + dr <= (int64_t)1 << 22) {
                int64_t n = left->len;
                ray_t* out = ray_vec_new(RAY_BOOL, n);
                ray_t* rl_hdr = (dl > 0)
                    ? ray_alloc(dl * (int64_t)sizeof(int64_t)) : NULL;
                ray_t* rr_hdr = (rdom != ldom && dr > 0)
                    ? ray_alloc(dr * (int64_t)sizeof(int64_t)) : NULL;
                int64_t* rankL = rl_hdr ? (int64_t*)ray_data(rl_hdr) : NULL;
                int64_t* rankR = rr_hdr ? (int64_t*)ray_data(rr_hdr) : NULL;
                bool built = out && !RAY_IS_ERR(out) && (dl == 0 || rankL) &&
                             (rdom == ldom || dr == 0 || rankR) &&
                    sym_union_ranks(ldom, dl,
                                    (rdom == ldom) ? NULL : rdom, dr,
                                    rankL, rankR) == 0;
                if (built) {
                    out->len = n;
                    symord_ctx_t sctx = {
                        .ld = ray_data(left),  .lattrs = left->attrs,
                        .rd = ray_data(right), .rattrs = right->attrs,
                        .rankL = rankL,
                        .rankR = (rdom == ldom) ? rankL : rankR,
                        .verdict = NULL,
                        .obuf = (bool*)ray_data(out), .opc = dag_opcode,
                    };
                    ray_pool_t* pool = ray_pool_get();
                    if (pool && n >= RAY_PARALLEL_THRESHOLD)
                        ray_pool_dispatch(pool, symord_cmp_fn, &sctx, n);
                    else
                        symord_cmp_fn(&sctx, 0, 0, n);
                    if (rl_hdr) ray_release(rl_hdr);
                    if (rr_hdr) ray_release(rr_hdr);
                    ray_release(e0);
                    return out;
                }
                if (rl_hdr) ray_release(rl_hdr);
                if (rr_hdr) ray_release(rr_hdr);
                map_drop_vec(out);   /* a failed ray_vec_new is an owned error */
                /* fall through on OOM */
            }
        } else if ((l_sym_vec && r_sym_atom) || (r_sym_vec && l_sym_atom)) {
            ray_t* vv   = l_sym_vec ? left  : right;
            ray_t* atom = l_sym_vec ? right : left;
            struct ray_sym_domain_s* dom = ray_sym_vec_domain(vv);
            int64_t d = ray_sym_domain_count(dom);
            ray_t* as = ray_sym_str(atom->i64);
            if (as && d > 0 && d <= (int64_t)1 << 22) {
                const char* ap = ray_str_ptr(as);
                uint32_t    al = (uint32_t)ray_str_len(as);
                int64_t n = vv->len;
                ray_t* out = ray_vec_new(RAY_BOOL, n);
                ray_t* vd_hdr = ray_alloc(d);
                if (out && !RAY_IS_ERR(out) && vd_hdr) {
                    int8_t* verdict = (int8_t*)ray_data(vd_hdr);
                    for (int64_t idp = 0; idp < d; idp++) {
                        ray_t* es = ray_sym_domain_str(dom, idp);
                        const char* ep = es ? ray_str_ptr(es) : NULL;
                        uint32_t    el = es ? (uint32_t)ray_str_len(es) : 0;
                        uint32_t ml = el < al ? el : al;
                        int cv = ml ? memcmp(ep, ap, ml) : 0;
                        if (cv == 0) cv = (el > al) - (el < al);
                        /* fold orientation: verdict is cmp(LEFT, RIGHT) */
                        if (!l_sym_vec) cv = -cv;
                        verdict[idp] = (int8_t)((cv > 0) - (cv < 0));
                    }
                    out->len = n;
                    symord_ctx_t sctx = {
                        .ld = ray_data(vv), .lattrs = vv->attrs,
                        .rd = NULL, .rattrs = 0,
                        .rankL = NULL, .rankR = NULL,
                        .verdict = verdict,
                        .obuf = (bool*)ray_data(out), .opc = dag_opcode,
                    };
                    ray_pool_t* pool = ray_pool_get();
                    if (pool && n >= RAY_PARALLEL_THRESHOLD)
                        ray_pool_dispatch(pool, symord_cmp_fn, &sctx, n);
                    else
                        symord_cmp_fn(&sctx, 0, 0, n);
                    ray_release(vd_hdr);
                    ray_release(e0);
                    return out;
                }
                if (vd_hdr) ray_release(vd_hdr);
                map_drop_vec(out);   /* a failed ray_vec_new is an owned error */
            }
        }
    }

    /* R10 fast path: STR compares (== != < <= > >=), vec-vec and
     * vec-vs-atom — canonical bytes comparator per element, pool-parallel,
     * no boxing.  Gated off null-bearing operands: null compare semantics
     * (null matches nothing, null==null is true) belong to the scalar fns. */
    if (!force_boxed && out_type == RAY_BOOL &&
        (dag_opcode == OP_EQ || dag_opcode == OP_NE ||
         dag_opcode == OP_LT || dag_opcode == OP_LE ||
         dag_opcode == OP_GT || dag_opcode == OP_GE)) {
        int l_str_vec = left_coll  && ray_is_vec(left)  && left->type  == RAY_STR &&
                        !ray_vec_has_nulls(left);
        int r_str_vec = right_coll && ray_is_vec(right) && right->type == RAY_STR &&
                        !ray_vec_has_nulls(right);
        int l_str_atom = !left_coll  && left  && left->type  == -RAY_STR &&
                         !RAY_ATOM_IS_NULL(left);
        int r_str_atom = !right_coll && right && right->type == -RAY_STR &&
                         !RAY_ATOM_IS_NULL(right);
        int vv_shape = l_str_vec && r_str_vec;
        int va_shape = (l_str_vec && r_str_atom) || (r_str_vec && l_str_atom);
        if (vv_shape || va_shape) {
            int64_t n = l_str_vec ? left->len : right->len;
            ray_t* out = ray_vec_new(RAY_BOOL, n);
            if (out && !RAY_IS_ERR(out)) {
                out->len = n;
                ray_t* atom = vv_shape ? NULL : (l_str_vec ? right : left);
                strcmp_ctx_t sctx = {
                    .lv = (vv_shape || l_str_vec) ? left  : NULL,
                    .rv = (vv_shape || r_str_vec) ? right : NULL,
                    .ap = atom ? ray_str_ptr(atom) : NULL,
                    .al = atom ? ray_str_len(atom) : 0,
                    .obuf = (bool*)ray_data(out), .opc = dag_opcode,
                };
                if (sctx.lv && !ray_is_vec(sctx.lv)) sctx.lv = NULL;
                if (sctx.rv && !ray_is_vec(sctx.rv)) sctx.rv = NULL;
                ray_pool_t* pool = ray_pool_get();
                if (pool && n >= RAY_PARALLEL_THRESHOLD)
                    ray_pool_dispatch(pool, strvec_cmp_fn, &sctx, n);
                else
                    strvec_cmp_fn(&sctx, 0, 0, n);
                ray_release(e0);
                return out;
            }
            map_drop_vec(out);   /* a failed ray_vec_new is an owned error */
        }
    }

    /* R11 fast path: GUID compares (== != < <= > >=), vec-vec and
     * vec-vs-atom.  The DAG path declines GUID, so without this every cell
     * of both operands was boxed into an atom for the scalar fn: ~7 ms for
     * 140k rows against ~0.2 ms for SYM.  A null guid is all-zero bytes, so
     * comparing the bytes gives the scalar fns' answers for nulls too:
     * null == null, and a null below every other value. */
    if (!force_boxed && out_type == RAY_BOOL &&
        dag_opcode >= OP_EQ && dag_opcode <= OP_GE) {
        int l_guid_vec  = left_coll  && left->type  == RAY_GUID;
        int r_guid_vec  = right_coll && right->type == RAY_GUID;
        int l_guid_atom = !left_coll  && left->type  == -RAY_GUID;
        int r_guid_atom = !right_coll && right->type == -RAY_GUID;
        if ((l_guid_vec || l_guid_atom) && (r_guid_vec || r_guid_atom)) {
            static const uint8_t null_guid[16] = {0};
            ray_t* out = ray_vec_new(RAY_BOOL, len);
            /* The slow path would ask for the same vector: hand back this
             * failure rather than retry it there. */
            if (!out || RAY_IS_ERR(out)) {
                ray_release(e0);
                return out ? out : ray_error("oom", NULL);
            }
            out->len = len;
            guidcmp_ctx_t gctx = {
                .lp = l_guid_vec ? (const uint8_t*)ray_data(left)
                    : left->obj  ? (const uint8_t*)ray_data(left->obj) : null_guid,
                .lstride = l_guid_vec ? 16 : 0,
                .rp = r_guid_vec ? (const uint8_t*)ray_data(right)
                    : right->obj ? (const uint8_t*)ray_data(right->obj) : null_guid,
                .rstride = r_guid_vec ? 16 : 0,
                .obuf = (bool*)ray_data(out), .opc = dag_opcode,
            };
            ray_pool_t* pool = ray_pool_get();
            if (pool && len >= RAY_PARALLEL_THRESHOLD) {
                ray_pool_dispatch(pool, guidvec_cmp_fn, &gctx, len);
                /* A cancel skips the tasks not yet started: no answer. */
                if (ray_interrupted() ||
                    atomic_load_explicit(&pool->cancelled, memory_order_relaxed)) {
                    ray_release(out);
                    ray_release(e0);
                    return ray_error("cancel", "interrupted");
                }
            } else {
                guidvec_cmp_fn(&gctx, 0, 0, len);
            }
            ray_release(e0);
            return out;
        }
    }

    /* SLOW PATH: per-element scalar loop (fallback for mixed types, temporal, etc.) */
    if (!force_boxed &&
        (out_type == RAY_I64 || out_type == RAY_F64 || out_type == RAY_F32 || out_type == RAY_I32 ||
         out_type == RAY_I16 || out_type == RAY_BOOL || out_type == RAY_U8 ||
         out_type == RAY_DATE || out_type == RAY_TIME || out_type == RAY_TIMESTAMP || out_type == RAY_TIMESPAN)) {
        ray_t* vec = ray_vec_new(out_type, len);
        if (RAY_IS_ERR(vec)) { ray_release(e0); return vec; }
        vec->len = len;
        store_typed_elem(vec, 0, e0);

        for (int64_t i = 1; i < len; i++) {
            if ((i & 0xFFFF) == 0 && EVAL_INTERRUPTED()) { ray_release(vec); ray_release(e0); return ray_error("cancel", "interrupted"); }
            int la = 0, ra = 0;
            ray_t* a = left_coll  ? collection_elem(left, i, &la)  : left;
            ray_t* b = right_coll ? collection_elem(right, i, &ra) : right;
            if (RAY_IS_ERR(a) || RAY_IS_ERR(b)) {
                ray_release(vec);
                ray_release(e0);
                return map_cell_error(left, left_coll, a, la, right, right_coll, b, ra);
            }
            ray_t* elem = fn(a, b);
            if (la) ray_release(a);
            if (ra) ray_release(b);
            if (RAY_IS_ERR(elem)) { ray_release(vec); ray_release(e0); return elem; }
            if (RAY_UNLIKELY(!map_cell_is_number(elem))) {
                /* A cell whose result is not a number (a GUID, symbol or
                 * string fill keeps, a nested result): the typed vector
                 * would hold it through the integer field, the GUID's
                 * pointer, the symbol's id or the string's bytes as a
                 * number.  The result is the LIST of the cells, as it is
                 * when that cell comes first. */
                ray_release(elem);
                ray_release(vec);
                goto boxed_cells;
            }
            store_typed_elem(vec, i, elem);
            ray_release(elem);
        }
        ray_release(e0);
        return vec;
    }
boxed_cells:;

    /* Determine scalar int type for list+scalar coercion.
     * When a boxed list is combined with a scalar, integer results
     * are coerced to the scalar's integer type (integer-promotion convention). */
    int8_t scalar_int_type = 0;
    if (force_boxed) {
        ray_t* scalar = (!left_coll) ? left : (!right_coll ? right : NULL);
        if (scalar && ray_is_atom(scalar)) {
            int8_t st = scalar->type;
            if (st == -RAY_I16 || st == -RAY_I32 || st == -RAY_I64 || st == -RAY_U8)
                scalar_int_type = st;
        }
    }

    /* Coerce an integer atom to the scalar's integer type */
    #define COERCE_TO_SCALAR(elem) do { \
        if (scalar_int_type && ray_is_atom(elem) && elem->type != scalar_int_type && \
            elem->type != -RAY_F64 && elem->type != -RAY_BOOL && is_numeric(elem)) { \
            int64_t _v = as_i64(elem); \
            ray_t* _coerced = make_typed_int(scalar_int_type, _v); \
            ray_release(elem); \
            elem = _coerced; \
        } \
    } while(0)

    /* Fallback: boxed list for non-numeric output or mixed-type input */
    COERCE_TO_SCALAR(e0);
    ray_t* result = ray_alloc(len * sizeof(ray_t*));
    if (!result) { ray_release(e0); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    result->len = len;
    ray_t** out = (ray_t**)ray_data(result);
    out[0] = e0;  /* first element already computed */

    for (int64_t i = 1; i < len; i++) {
        if ((i & 0xFFFF) == 0 && EVAL_INTERRUPTED()) {
            result->len = i;                 /* the filled prefix only */
            ray_release(result);
            return ray_error("cancel", "interrupted");
        }
        int la = 0, ra = 0;
        ray_t* a = left_coll  ? collection_elem(left, i, &la)  : left;
        ray_t* b = right_coll ? collection_elem(right, i, &ra) : right;
        ray_t* elem;
        if (RAY_IS_ERR(a) || RAY_IS_ERR(b)) {
            elem = map_cell_error(left, left_coll, a, la, right, right_coll, b, ra);
            la = ra = 0;   /* released with the error */
        } else if (is_collection(a) || is_collection(b)) {
            /* Recursive auto-map when list element is itself a collection */
            elem = atomic_map_binary(fn, a, b);
        } else {
            elem = fn(a, b);
        }
        if (la) ray_release(a);
        if (ra) ray_release(b);
        if (RAY_IS_ERR(elem)) {
            /* Only out[0..i) are initialized.  Trim len so the list free
             * releases exactly the filled prefix — with len still at the
             * full length it would re-release those children after this
             * path already had (double free) and then "release" the
             * uninitialized garbage pointers in out[i..len). */
            result->len = i;
            ray_release(result);
            return elem;
        }
        COERCE_TO_SCALAR(elem);
        out[i] = elem;
    }
    #undef COERCE_TO_SCALAR
    if (!force_boxed && (fn == ray_fill_fn || fn == ray_min2_fn || fn == ray_max2_fn))
        return atomic_collapse_wide(result);
    return ray_list_collapse_bool(result);
}

ray_t* ray_list_collapse_bool(ray_t* list) {
    if (!list || RAY_IS_ERR(list) || list->type != RAY_LIST) return list;
    int64_t n = ray_len(list);
    ray_t** e = (ray_t**)ray_data(list);
    for (int64_t i = 0; i < n; i++)
        if (!e[i] || e[i]->type != -RAY_BOOL) return list;
    ray_t* vec = ray_vec_new(RAY_BOOL, n);
    /* a B8 vector it could not allocate is the call's oom: the list of
     * cells is not the answer (and the failure is an owned error) */
    if (RAY_IS_ERR(vec)) { ray_release(list); return vec; }
    uint8_t* d = (uint8_t*)ray_data(vec);
    for (int64_t i = 0; i < n; i++) d[i] = e[i]->b8 ? 1 : 0;
    vec->len = n;
    ray_release(list);
    return vec;
}

/* One element of a collection mapped by an atomic unary function.  A nested
 * collection (the rows of a list of vectors) is mapped in turn, as the binary
 * atomic path does, instead of being handed whole to a function that only
 * takes atoms. */
static ray_t* atomic_unary_elem(ray_unary_fn fn, ray_t* e) {
    return is_collection(e) ? atomic_map_unary(fn, e) : fn(e);
}

/* Map a unary function element-wise over a collection.
 * Produces typed vectors when output is numeric/bool, boxed lists otherwise;
 * a nested collection maps to a collection of the same shape. */
typedef struct { ray_t* x; int64_t i; } nest_frame_t;
static _Thread_local ray_walk_memo_t g_nest_memo;
bool ray_nests_deeper_than(ray_t* x, int64_t limit) {
    ray_walk_memo_t* m = NULL;   /* the thread-local memo's address only when wanted */
    bool own = false;
    if (!x || RAY_IS_ERR(x) || (x->type != RAY_LIST && x->type != RAY_DICT)) return limit < 1;
    nest_frame_t local[64];
    nest_frame_t* st = local;
    int64_t cap = 64, top = 0;
    bool deeper = false;
    st[top++] = (nest_frame_t){ x, 0 };
    while (top > 0 && !deeper) {
        nest_frame_t* f = &st[top - 1];
        ray_t* c;
        if (f->x->type == RAY_DICT) {               /* its keys, then its values */
            if (f->i >= 2) { top--; continue; }
            c = f->i == 0 ? ray_dict_keys(f->x) : ray_dict_vals(f->x);
        } else {
            if (f->i >= f->x->len) { top--; continue; }
            c = ((ray_t**)ray_data(f->x))[f->i];
        }
        f->i++;
        if (!c || RAY_IS_ERR(c) || (c->type != RAY_LIST && c->type != RAY_DICT)) {
            if (top + 1 > limit) deeper = true;
            continue;
        }
        if (top + 1 > limit) { deeper = true; break; }
        /* A shared container already walked from this depth or deeper
         * holds nothing deeper from here (#1627): not walked again. */
        if (RAY_UNLIKELY(ray_wm_reused(c))) {
            if (!m) m = &g_nest_memo;
            if (!m->active) own = ray_wm_begin(m);
            uint64_t at;
            if (m->active && ray_wm_get(m, c, NULL, 0, &at) && at >= (uint64_t)(top + 1)) continue;
            if (m->active) ray_wm_put(m, c, NULL, 0, (uint64_t)(top + 1));
        }
        if (top == cap) {
            nest_frame_t* grown = (nest_frame_t*)ray_alloc_raw((size_t)cap * 2 * sizeof *grown);
            if (!grown) { deeper = true; break; }   /* cannot measure it: refuse */
            memcpy(grown, st, (size_t)top * sizeof *grown);
            if (st != local) ray_free_raw(st);
            st = grown;
            cap *= 2;
        }
        st[top++] = (nest_frame_t){ c, 0 };
    }
    if (st != local) ray_free_raw(st);
    if (own) ray_wm_end(m);
    return deeper;
}

__attribute__((noinline)) static ray_t* atomic_map_unary_memo(ray_unary_fn fn, ray_t* arg) {
    uint64_t tag = (uint64_t)(uintptr_t)fn | (UINT64_C(1) << 63);   /* apart from a binary op's */
    map_ctx_t c = { NULL, fn, 0, arg, NULL };
    return ray_wm_result(&g_map_memo, arg, NULL, tag, map_unary_run, &c);
}
ray_t* atomic_map_unary(ray_unary_fn fn, ray_t* arg) {
    if (RAY_UNLIKELY(map_memo_wanted(arg))) return atomic_map_unary_memo(fn, arg);
    return atomic_map_unary_c(fn, arg);
}
/* A copy of an integer-family vector (B8, U8, I16, I32, I64) as the boxed
 * map builds it: the same cells, and HAS_NULLS when a cell is the type's
 * null sentinel (store_typed_elem flags each null it stores).  An oom is
 * returned as the error it is. */
static ray_t* int_vec_copy(ray_t* v, int64_t len) {
    ray_t* r = ray_vec_new(v->type, len);
    /* an allocation failure is the boxed map's answer too (its own
     * ray_vec_new): the owned oom goes back to the caller */
    if (RAY_IS_ERR(r)) return r;
    r->len = len;
    const void* src = ray_data(v);
    memcpy(ray_data(r), src, (size_t)len * ray_elem_size(v->type));
    bool nulls = false;
    switch (v->type) {
    case RAY_I16: { const int16_t* p = src; for (int64_t i = 0; i < len; i++) nulls |= p[i] == NULL_I16; break; }
    case RAY_I32: { const int32_t* p = src; for (int64_t i = 0; i < len; i++) nulls |= p[i] == NULL_I32; break; }
    case RAY_I64: { const int64_t* p = src; for (int64_t i = 0; i < len; i++) nulls |= p[i] == NULL_I64; break; }
    default: break;   /* B8 and U8 hold no null */
    }
    if (nulls) r->attrs |= RAY_ATTR_HAS_NULLS;
    return r;
}

/* A unary atomic builtin over a typed vector through the vector kernel the
 * query path runs (#1756): the boxed map below costs two allocations and
 * two frees per element around a one-instruction operation.  Taken only for
 * the builtins with a kernel, and its result kept only when it is what the
 * boxed map gives: a vector of the first cell's result type (`out_type`)
 * and the input's length.  Anything else (a type whose kernel answers
 * another type, a kernel's error other than a cancel, a graph that could
 * not be built) is dropped, freed, and the boxed map answers as before.
 * The integer floor / ceil copy's oom is returned, as the boxed map's own
 * allocation would return it.  NULL when not taken. */
__attribute__((noinline)) static ray_t* unary_kernel_vec(ray_unary_fn fn, ray_t* v, int8_t out_type, int64_t len) {
    ray_op_t* (*mk)(ray_graph_t*, ray_op_t*) =
        fn == ray_neg_fn   ? ray_neg       :
        fn == ray_abs_fn   ? ray_abs       :
        fn == ray_floor_fn ? ray_floor_op  :
        fn == ray_ceil_fn  ? ray_ceil_op   :
        fn == ray_round_fn ? ray_round_op  :
        fn == ray_sqrt_fn  ? ray_sqrt_op   :
        fn == ray_log_fn   ? ray_log_op    :
        fn == ray_exp_fn   ? ray_exp_op    : NULL;
    if (!mk) return NULL;
    /* Numbers only.  A temporal atom's answer depends on its value (`neg` of
     * a null TIMESTAMP is a null, of any other a type error), so the first
     * cell's type does not settle a temporal vector's: the boxed map keeps
     * them, and every other type the kernels do not read */
    if (v->type != RAY_BOOL && v->type != RAY_U8 && v->type != RAY_I16 &&
        v->type != RAY_I32 && v->type != RAY_I64 && v->type != RAY_F32 &&
        v->type != RAY_F64) return NULL;
    /* floor and ceil of an integer are the integer (ray_floor_fn hands the
     * atom back, a null included): the vector's copy, its nulls flagged as
     * the boxed map's stores flag them.  No kernel, no cast. */
    if ((fn == ray_floor_fn || fn == ray_ceil_fn) &&
        v->type != RAY_F64 && v->type != RAY_F32)
        return out_type == v->type ? int_vec_copy(v, len) : NULL;
    ray_graph_t* g = ray_graph_new_small(NULL);
    if (!g) return NULL;
    ray_op_t* in = ray_const_vec(g, v);
    /* round answers a float for an integer cell (as it does for an atom):
     * the kernel keeps the integer type, so an integer vector is cast to
     * F64 first — rounding an exact integer changes nothing */
    if (in && fn == ray_round_fn && out_type == RAY_F64 && v->type != RAY_F64)
        in = ray_cast(g, in, RAY_F64);
    ray_op_t* root = in ? mk(g, in) : NULL;
    ray_t* r = root ? ray_execute(g, root) : NULL;
    ray_graph_free(g);
    if (!r) return NULL;
    if (RAY_IS_ERR(r)) {
        /* a cancelled query stays cancelled: the boxed map is not its answer */
        if (strcmp(ray_err_code(r), "cancel") == 0) return r;
        ray_error_free(r);
        ray_error_clear();
        return NULL;
    }
    if (!ray_is_vec(r) || r->type != out_type || r->len != len) { ray_release(r); return NULL; }
    return r;
}

/* The builtin over a collection's first cell: its result's type is the
 * map's (atomic_map_unary_c below) */
static inline __attribute__((always_inline)) ray_t* atomic_unary_first(ray_unary_fn fn, ray_t* arg) {
    int alloc0 = 0;
    ray_t* e0_in = collection_elem(arg, 0, &alloc0);
    ray_t* e0 = RAY_IS_ERR(e0_in) ? e0_in : atomic_unary_elem(fn, e0_in);
    if (alloc0) ray_release(e0_in);
    return e0;
}

static inline __attribute__((always_inline)) ray_t* atomic_map_unary_c(ray_unary_fn fn, ray_t* arg) {
    if (!is_collection(arg)) return fn(arg);
    /* A list's cells are mapped through here again: one C frame per level
     * of nesting, and a value can be nested arbitrarily deep at run time
     * (#1591).  Stop at the thread's stack reserve, as the evaluator does. */
    if (arg->type == RAY_LIST && RAY_UNLIKELY(ray_stack_short()))
        return ray_error("limit", "value nested too deep for this thread's stack");

    int64_t len = ray_len(arg);
    ray_t* e0;
    int8_t out_type;

    /* One test sends both the empty collection and a vector long enough
     * for its builtin's vector kernel (MAP_KERNEL_MIN_LEN) off the path of
     * a short one, so a short call pays nothing for the kernel */
    if (RAY_UNLIKELY((uint64_t)len - 1 >= (uint64_t)MAP_KERNEL_MIN_LEN - 1)) {
        if (len == 0) return atomic_map_unary_empty(fn, arg);
        e0 = atomic_unary_first(fn, arg);
        if (RAY_IS_ERR(e0)) return e0;
        out_type = -(e0->type);
        /* A typed vector: its builtin's vector kernel, when it has one */
        if (arg->type != RAY_LIST && ray_is_vec(arg)) {
            ray_t* r = unary_kernel_vec(fn, arg, out_type, len);
            if (r) { ray_release(e0); return r; }
        }
    } else {
        /* Probe first element to determine output type */
        e0 = atomic_unary_first(fn, arg);
        if (RAY_IS_ERR(e0)) return e0;
        out_type = -(e0->type);
    }

    /* Try typed vector path for numeric/bool/temporal output */
    if (out_type == RAY_I64 || out_type == RAY_F64 || out_type == RAY_F32 || out_type == RAY_I32 ||
        out_type == RAY_I16 || out_type == RAY_BOOL || out_type == RAY_U8 ||
        out_type == RAY_DATE || out_type == RAY_TIME || out_type == RAY_TIMESTAMP || out_type == RAY_TIMESPAN) {
        ray_t* vec = ray_vec_new(out_type, len);
        if (RAY_IS_ERR(vec)) { ray_release(e0); return vec; }
        vec->len = len;
        store_typed_elem(vec, 0, e0);
        ray_release(e0);
        /* A boxed list's cells may answer different types ((neg (list 1
         * 2.5)) is an I64 and an F64): stored into the first one's vector
         * the others would be converted, 2.5 truncated to 2 (#1749).  The
         * result is then the boxed list of the cells' own results, what
         * (map f x) gives.  A typed vector's cells share one type: its loop
         * is the one without the test (unswitched, so it pays nothing). */
#define MAP_UNARY_TYPED_LOOP(CHECK_MIXED)                                       \
        for (int64_t i = 1; i < len; i++) {                                     \
            int alloc = 0;                                                      \
            ray_t* e = collection_elem(arg, i, &alloc);                         \
            ray_t* elem = RAY_IS_ERR(e) ? e : atomic_unary_elem(fn, e);         \
            if (alloc) ray_release(e);                                          \
            if (RAY_IS_ERR(elem)) { ray_release(vec); return elem; }            \
            if (elem->type >= 0 || (CHECK_MIXED && elem->type != -out_type)) {  \
                /* A nested collection after an atom, or a cell of another     \
                 * type: the typed vector cannot hold it.  Start over as a     \
                 * boxed list. */                                               \
                ray_release(elem);                                              \
                ray_release(vec);                                               \
                int alloc_r = 0;                                                \
                ray_t* e_r = collection_elem(arg, 0, &alloc_r);                 \
                e0 = RAY_IS_ERR(e_r) ? e_r : atomic_unary_elem(fn, e_r);        \
                if (alloc_r) ray_release(e_r);                                  \
                if (RAY_IS_ERR(e0)) return e0;                                  \
                goto boxed;                                                     \
            }                                                                   \
            store_typed_elem(vec, i, elem);                                     \
            ray_release(elem);                                                  \
        }
        if (arg->type == RAY_LIST) { MAP_UNARY_TYPED_LOOP(1) }
        else                       { MAP_UNARY_TYPED_LOOP(0) }
#undef MAP_UNARY_TYPED_LOOP
        return vec;
    }

boxed:;
    /* Fallback: boxed list for non-numeric output */
    ray_t* result = ray_alloc(len * sizeof(ray_t*));
    if (!result) { ray_release(e0); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    result->len = len;
    ray_t** out = (ray_t**)ray_data(result);
    out[0] = e0;

    for (int64_t i = 1; i < len; i++) {
        int alloc = 0;
        ray_t* e = collection_elem(arg, i, &alloc);
        ray_t* elem = RAY_IS_ERR(e) ? e : atomic_unary_elem(fn, e);
        if (alloc) ray_release(e);
        if (RAY_IS_ERR(elem)) {
            /* Trim to the initialized prefix — see atomic_map_binary_op:
             * the list free releases len children, so leaving len at the
             * full length double-freed out[0..i) and released garbage
             * pointers from the uninitialized tail. */
            result->len = i;
            ray_release(result);
            return elem;
        }
        out[i] = elem;
    }
    return result;
}

/* ══════════════════════════════════════════
 * Higher-order functions: map, pmap, fold, scan, filter, apply
 * ══════════════════════════════════════════ */

/* Calling a variadic builtin or a special form with values (map, fold, scan,
 * apply, ... hand their function its arguments already evaluated).
 *
 * An ordinary variadic builtin takes values: the same call the evaluator
 * makes for (f x y).  A special form takes its argument expressions and
 * evaluates them itself, so handed values it would evaluate them again (a
 * boxed list value would run as a call); `and` and `or` are the exceptions,
 * because the evaluator's own element-wise binary forms, ray_and_fn and
 * ray_or_fn, give the same answer for values that are already evaluated, and
 * a single value is their identity. */
static bool fn_is_vary(const ray_t* fn, ray_vary_fn f) {
    return fn->type == RAY_VARY && (ray_vary_fn)(uintptr_t)fn->i64 == f;
}

static ray_t* special_form_value_error(const ray_t* fn) {
    return ray_error("type", "call: '%s' is a special form: it takes its arguments unevaluated, "
                             "so it cannot be applied to values", ray_fn_name(fn));
}

ray_t* ray_check_value_callback(ray_t* fn) {
    if (!fn || fn->type < RAY_LAMBDA || fn->type > RAY_VARY)
        return ray_error("type", "call: expected a callable function, got %s",
                         ray_type_name(fn ? fn->type : 0));
    if (fn->type != RAY_LAMBDA && (fn->attrs & RAY_FN_SPECIAL_FORM) &&
        !fn_is_vary(fn, ray_and_vary_fn) && !fn_is_vary(fn, ray_or_vary_fn))
        return special_form_value_error(fn);
    return NULL;
}

/* An ordinary variadic builtin applied to `n` borrowed values. */
static ray_t* call_vary_values(ray_t* fn, ray_t* const* args, int64_t n) {
    if (fn->attrs & RAY_FN_SPECIAL_FORM) return special_form_value_error(fn);
    ray_t* own[2];
    for (int64_t i = 0; i < n; i++) { ray_retain(args[i]); own[i] = args[i]; }
    if (!(fn->attrs & RAY_FN_LAZY_AWARE)) {
        ray_t* err = materialize_owned_args(own, n);   /* releases them all on error */
        if (err) return err;
    }
    ray_t* r = ((ray_vary_fn)(uintptr_t)fn->i64)(own, n);
    for (int64_t i = 0; i < n; i++) ray_release(own[i]);
    return ray_sig_note(ray_fn_name(fn), r);
}

/* Helper: call a function object with 1 arg, returning result.
 * Handles UNARY, BINARY, LAMBDA types. Does not release fn or arg. */
ray_t* call_fn1(ray_t* fn, ray_t* arg) {
    if (fn_is_restricted(fn)) return ray_error("access", "restricted");
    if (fn->type == RAY_UNARY) {
        ray_unary_fn f = (ray_unary_fn)(uintptr_t)fn->i64;
        ray_t* a = arg;
        bool owned = false;
        if (!(fn->attrs & RAY_FN_LAZY_AWARE) && ray_is_lazy(a)) {
            ray_retain(a);               /* give materialise its own ref; arg is borrowed */
            a = ray_lazy_materialize(a); /* consumes the retain we just added */
            if (!a || RAY_IS_ERR(a)) return a ? a : ray_error("type", "call: a lazy argument answered no value");
            owned = true;
        }
        ray_t* r;
        if ((fn->attrs & RAY_FN_ATOMIC) && is_collection(a))
            r = atomic_map_unary(f, a);
        else
            r = f(a);
        if (owned) ray_release(a);
        return ray_sig_note(ray_fn_name(fn), r);
    }
    if (fn->type == RAY_LAMBDA) {
        ray_t* args[1] = { arg };
        return call_lambda(fn, args, 1);
    }
    if (fn->type == RAY_BINARY)
        return ray_sig_note(ray_fn_name(fn),
                            ray_error("arity", "call: '%s' expects 2 arguments, got 1", ray_fn_name(fn)));
    if (fn->type == RAY_VARY) {
        if (fn_is_vary(fn, ray_and_vary_fn) || fn_is_vary(fn, ray_or_vary_fn)) {
            /* (and x) is (or x) is x */
            ray_t* a = arg;
            ray_retain(a);
            if (ray_is_lazy(a)) a = ray_lazy_materialize(a);   /* consumes our ref */
            return a ? a : ray_error("type", "call: a lazy argument answered no value");
        }
        return call_vary_values(fn, &arg, 1);
    }
    return ray_error("type", "call: expected a callable function, got %s", ray_type_name(fn->type));
}

/* Helper: call a function object with 2 args. Does not release fn or args. */
static ray_t* call_fn2_impl(ray_t* fn, ray_t* a, ray_t* b, bool strict) {
    if (fn_is_restricted(fn)) return ray_error("access", "restricted");
    ray_binary_fn bin = NULL;
    uint16_t dag_op = 0;
    if (fn->type == RAY_BINARY)                  { bin = (ray_binary_fn)(uintptr_t)fn->i64; dag_op = RAY_FN_OPCODE(fn); }
    else if (fn_is_vary(fn, ray_and_vary_fn))    { bin = ray_and_fn; dag_op = OP_AND; }
    else if (fn_is_vary(fn, ray_or_vary_fn))     { bin = ray_or_fn;  dag_op = OP_OR; }
    if (bin) {
        ray_t* la = a;
        ray_t* lb = b;
        bool owned_a = false, owned_b = false;
        if (!(fn->attrs & RAY_FN_LAZY_AWARE)) {
            if (ray_is_lazy(la)) {
                ray_retain(la);               /* give materialise its own ref; a is borrowed */
                la = ray_lazy_materialize(la); /* consumes the retain we just added */
                if (!la || RAY_IS_ERR(la)) return la ? la : ray_error("type", "call: a lazy argument answered no value");
                owned_a = true;
            }
            if (ray_is_lazy(lb)) {
                ray_retain(lb);               /* give materialise its own ref; b is borrowed */
                lb = ray_lazy_materialize(lb); /* consumes the retain we just added */
                if (!lb || RAY_IS_ERR(lb)) {
                    if (owned_a) ray_release(la);
                    return lb ? lb : ray_error("type", "call: a lazy argument answered no value");
                }
                owned_b = true;
            }
        }
        ray_t* r;
        if ((fn->attrs & RAY_FN_ATOMIC) && (is_collection(la) || is_collection(lb)))
            r = atomic_map_binary_op(bin, dag_op, la, lb);
        else
            r = bin(la, lb);
        if (owned_a) ray_release(la);
        if (owned_b) ray_release(lb);
        return ray_sig_note(ray_fn_name(fn), r);
    }
    if (fn->type == RAY_LAMBDA) {
        ray_t* args[2] = { a, b };
        return call_lambda(fn, args, 2);
    }
    if (fn->type == RAY_UNARY) {
        ray_unary_fn f = (ray_unary_fn)(uintptr_t)fn->i64;
        ray_binary_fn f2 = unary_binary_overload(f);
        if (f2) {
            ray_t* la = a;
            ray_t* lb = b;
            bool owned_a = false, owned_b = false;
            if (ray_is_lazy(la)) {
                ray_retain(la);
                la = ray_lazy_materialize(la);
                if (!la || RAY_IS_ERR(la)) return la ? la : ray_error("type", "call: a lazy argument answered no value");
                owned_a = true;
            }
            if (ray_is_lazy(lb)) {
                ray_retain(lb);
                lb = ray_lazy_materialize(lb);
                if (!lb || RAY_IS_ERR(lb)) {
                    if (owned_a) ray_release(la);
                    return lb ? lb : ray_error("type", "call: a lazy argument answered no value");
                }
                owned_b = true;
            }
            ray_t* out = (is_collection(la) || is_collection(lb))
                       ? minmax_map(f2, la, lb) : f2(la, lb);
            if (owned_a) ray_release(la);
            if (owned_b) ray_release(lb);
            return out;
        }
        if (strict) return ray_error("arity", "call: unary function expects one argument");
        /* Legacy helper behavior for unary functions without an overload. */
        return f(a);
    }
    if (fn->type == RAY_VARY) {
        ray_t* args[2] = { a, b };
        return call_vary_values(fn, args, 2);
    }
    return ray_error("type", "call: expected a callable function, got %s", ray_type_name(fn->type));
}


ray_t* call_fn2(ray_t* fn, ray_t* a, ray_t* b) {
    return call_fn2_impl(fn, a, b, false);
}

ray_t* call_fn2_strict(ray_t* fn, ray_t* a, ray_t* b) {
    return call_fn2_impl(fn, a, b, true);
}


/* ══════════════════════════════════════════
 * Sorting builtins
 * ══════════════════════════════════════════ */

/* Parallel fixed-width index gather for gather_by_idx: value memcpy loops
 * split across the worker pool.  Null-bit propagation stays serial (bit
 * writes within a shared word would race across range boundaries).
 *
 * gather_by_idx is a LEAF utility with 35+ call sites; unlike op-level
 * dispatch points it cannot know its execution context — the shared
 * ray_pool_par_dispatch_ok reentrancy check (core/pool.h) is what makes
 * dispatching from here safe. */
static inline bool gbi_par_ok(ray_pool_t* p, int64_t n) {
    return ray_pool_par_dispatch_ok(p, n, RAY_PARALLEL_THRESHOLD);
}

typedef struct {
    const char*    src;
    char*          dst;
    const int64_t* idx;
    uint8_t        esz;
    int64_t        rows;      /* src's rows when each task reads ahead (gbi_want); 0 otherwise */
    int64_t        row_end;   /* one past the last row idx lists */
} gbi_ctx_t;

static void gbi_fill_fn(void* ctxp, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    gbi_ctx_t* c = (gbi_ctx_t*)ctxp;
    const char* src = c->src;
    char* dst = c->dst;
    const int64_t* idx = c->idx;
    /* the task's rows may span more than one read-ahead window: report
     * them as the copy goes */
    for (int64_t lo = start; lo < end; lo += 1024) {
        int64_t hi = end - lo < 1024 ? end : lo + 1024;
        if (c->rows) ray_pool_scan_col_at(src, c->rows, idx[lo], c->row_end);
        switch (c->esz) {
        case 8: for (int64_t i = lo; i < hi; i++) memcpy(dst + i*8, src + idx[i]*8, 8); break;
        case 4: for (int64_t i = lo; i < hi; i++) memcpy(dst + i*4, src + idx[i]*4, 4); break;
        case 2: for (int64_t i = lo; i < hi; i++) memcpy(dst + i*2, src + idx[i]*2, 2); break;
        case 1: for (int64_t i = lo; i < hi; i++) dst[i] = src[idx[i]]; break;
        case 16: for (int64_t i = lo; i < hi; i++) memcpy(dst + i*16, src + idx[i]*16, 16); break;
        default: for (int64_t i = lo; i < hi; i++) memcpy(dst + i*c->esz, src + idx[i]*c->esz, c->esz); break;
        }
    }
}

/* Reading a cold mapped column at scattered rows waits on one page fault
 * at a time.  When `idx` lists rows of a column registered for scan
 * read-ahead (core/pool.c) in order, with about a row per page of their
 * stretch or more, each task of the parallel gather keeps the rows past its
 * own requested, paced with the gather; else the pages of the rows are
 * requested up front (ray_col_want_rows). */
static void gbi_want(gbi_ctx_t* gc, ray_t* vec, const int64_t* idx, int64_t n, bool par) {
    if (!ray_pool_scan_on()) return;
    int64_t lo = n > 0 ? idx[0] : -1, hi = n > 0 ? idx[n - 1] : -1;
    if (par && lo >= 0 && lo <= hi && hi < vec->len &&
        (hi - lo + 1) * gc->esz / 4096 <= n && ray_pool_scan_holds(gc->src, vec->len)) {
        gc->rows = vec->len;
        gc->row_end = hi + 1;
        return;
    }
    ray_col_want_rows(vec, idx, n);
}

/* STR gather in two parallel passes.  A STR cell is a 16-byte descriptor
 * (inline up to 12 bytes, else an offset into the vector's immutable pool),
 * so the tasks first count the pooled bytes of their rows, a prefix sum over
 * the tasks places each task's region of the output pool, then every task
 * copies its descriptors and pooled bytes into disjoint ranges.  The
 * per-cell ray_str_vec_set it replaces (a copy-on-write check and a pool
 * growth per cell, serial) was the whole cost of compacting a STR key over
 * millions of rows.  NULL when the pooled bytes pass the u32 offsets, the
 * per-cell path then reports it. */
typedef struct {
    const ray_str_t* src;
    const char*      spool;
    const int64_t*   idx;
    ray_str_t*       dst;
    char*            dpool;
    int64_t          n;
    uint32_t         tasks;
    uint64_t*        bytes;     /* [tasks + 1]: pooled bytes per task, then their prefix */
    _Atomic(bool)    empty;     /* a zero-length cell: the output is marked HAS_NULLS */
} gbi_str_ctx_t;

static void gbi_str_count_fn(void* ctxp, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    gbi_str_ctx_t* c = (gbi_str_ctx_t*)ctxp;
    bool empty = false;
    for (int64_t t = start; t < end; t++) {
        int64_t lo = c->n * t / c->tasks, hi = c->n * (t + 1) / c->tasks;
        uint64_t b = 0;
        for (int64_t i = lo; i < hi; i++) {
            uint32_t l = c->src[c->idx[i]].len;
            if (l > RAY_STR_INLINE_MAX) b += l;
            else if (l == 0) empty = true;
        }
        c->bytes[t] = b;
    }
    if (empty) atomic_store_explicit(&c->empty, true, memory_order_relaxed);
}

static void gbi_str_fill_fn(void* ctxp, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    const gbi_str_ctx_t* c = (const gbi_str_ctx_t*)ctxp;
    for (int64_t t = start; t < end; t++) {
        int64_t lo = c->n * t / c->tasks, hi = c->n * (t + 1) / c->tasks;
        uint64_t off = c->bytes[t];
        for (int64_t i = lo; i < hi; i++) {
            const ray_str_t* s = &c->src[c->idx[i]];
            ray_str_t* d = &c->dst[i];
            if (ray_str_is_inline(s)) { *d = *s; continue; }
            memcpy(c->dpool + off, c->spool + s->pool_off, s->len);
            *d = *s;                      /* len, prefix and the content hash */
            d->pool_off = (uint32_t)off;
            off += s->len;
        }
    }
}

static ray_t* gbi_str(ray_t* vec, const int64_t* idx, int64_t n) {
    ray_t* owner = (vec->attrs & RAY_ATTR_SLICE) ? vec->slice_parent : vec;
    int64_t base = (vec->attrs & RAY_ATTR_SLICE) ? vec->slice_offset : 0;
    gbi_str_ctx_t c;
    memset(&c, 0, sizeof c);
    c.src = (const ray_str_t*)ray_data(owner) + base;
    c.spool = owner->str_pool ? (const char*)ray_data(owner->str_pool) : NULL;
    c.idx = idx;
    c.n = n;
    atomic_store_explicit(&c.empty, false, memory_order_relaxed);
    ray_pool_t* gpool = ray_pool_get();
    bool par = n > 0 && gbi_par_ok(gpool, n);
    /* tasks of at least a morsel: the prefix sum below is over them */
    c.tasks = par ? ray_pool_total_workers(gpool) * 4 : 1;
    if (c.tasks > RAY_POOL_INIT_TASKS) c.tasks = RAY_POOL_INIT_TASKS;
    while (c.tasks > 1 && n / c.tasks < RAY_MORSEL_ELEMS) c.tasks /= 2;
    ray_t* bytes_hdr = ray_alloc(((size_t)c.tasks + 1) * sizeof(uint64_t));
    if (!bytes_hdr || RAY_IS_ERR(bytes_hdr)) return bytes_hdr ? bytes_hdr : ray_error("oom", NULL);
    c.bytes = (uint64_t*)ray_data(bytes_hdr);
    ray_t* result = ray_vec_new(RAY_STR, n);
    if (!result || RAY_IS_ERR(result)) { ray_free(bytes_hdr); return result ? result : ray_error("oom", NULL); }
    result->len = n;
    if (n > 0) {
        if (c.tasks > 1) ray_pool_dispatch_n(gpool, gbi_str_count_fn, &c, c.tasks);
        else gbi_str_count_fn(&c, 0, 0, 1);
        uint64_t total = 0;
        for (uint32_t t = 0; t < c.tasks; t++) { uint64_t b = c.bytes[t]; c.bytes[t] = total; total += b; }
        c.bytes[c.tasks] = total;
        if (total > UINT32_MAX) { ray_release(result); ray_free(bytes_hdr); return NULL; }
        if (total > 0) {
            ray_t* sp = ray_alloc((size_t)total);
            if (!sp || RAY_IS_ERR(sp)) { ray_release(result); ray_free(bytes_hdr); return ray_error("oom", NULL); }
            sp->type = RAY_U8;
            sp->len = (int64_t)total;
            result->str_pool = sp;
            c.dpool = (char*)ray_data(sp);
        }
        c.dst = (ray_str_t*)ray_data(result);
        if (c.tasks > 1) ray_pool_dispatch_n(gpool, gbi_str_fill_fn, &c, c.tasks);
        else gbi_str_fill_fn(&c, 0, 0, 1);
        /* the pool skips the tasks of a cancelled query: their cells are unwritten */
        if (c.tasks > 1 && (ray_interrupted() ||
                            atomic_load_explicit(&gpool->cancelled, memory_order_acquire))) {
            ray_release(result); ray_free(bytes_hdr);
            return ray_error("cancel", NULL);
        }
        if (atomic_load_explicit(&c.empty, memory_order_relaxed)) result->attrs |= RAY_ATTR_HAS_NULLS;
    }
    ray_free(bytes_hdr);
    return result;
}

/* Reorder vector elements by an index array */
ray_t* gather_by_idx(ray_t* vec, int64_t* idx, int64_t n) {
    int8_t type = vec->type;

    /* Check nulls once — resolve through slices */
    bool has_nulls = ray_vec_may_have_nulls(vec);

    if (type == RAY_STR) {
        ray_t* result = gbi_str(vec, idx, n);
        if (result) return result;
        /* the pooled bytes pass UINT32_MAX: the per-cell path's error */
        result = ray_vec_new(type, n);
        if (RAY_IS_ERR(result)) return result;
        result->len = n;
        for (int64_t i = 0; i < n; i++) {
            if (has_nulls && ray_vec_is_null(vec, idx[i])) {
                result = ray_str_vec_set_take(result, i, "", 0);
                ray_vec_set_null(result, i, true);
            } else {
                size_t slen;
                const char* s = ray_str_vec_get(vec, idx[i], &slen);
                result = ray_str_vec_set_take(result, i, s ? s : "", s ? slen : 0);
            }
        }
        return result;
    }

    /* RAY_SYM: use adaptive width, create with matching width */
    if (type == RAY_SYM) {
        uint8_t w = vec->attrs & RAY_SYM_W_MASK;
        ray_t* result = ray_sym_vec_new(w, n);
        if (RAY_IS_ERR(result)) return result;
        result->len = n;
        uint8_t esz = (uint8_t)RAY_SYM_ELEM(w);
        gbi_ctx_t gc = { .src = (const char*)ray_data(vec),
                         .dst = (char*)ray_data(result),
                         .idx = idx, .esz = esz };
        ray_pool_t* gpool = ray_pool_get();
        bool par = gbi_par_ok(gpool, n);
        gbi_want(&gc, vec, idx, n, par);   /* scattered rows of a cold mapped column */
        if (par)
            ray_pool_dispatch(gpool, gbi_fill_fn, &gc, n);
        else
            gbi_fill_fn(&gc, 0, 0, n);
        if (has_nulls) {
            for (int64_t i = 0; i < n; i++)
                if (ray_vec_is_null(vec, idx[i]))
                    ray_vec_set_null(result, i, true);
        }
        /* Output-vec rule (Task-3 review): the gather raw-copies cell ids
         * from a single source vec, so the output must resolve over the
         * source's dictionary.  No-op while every domain is the runtime
         * singleton. */
        ray_sym_vec_adopt_domain(result, vec);
        return result;
    }

    /* LIST: pointer gather with retain */
    if (type == RAY_LIST) {
        ray_t* result = ray_alloc(n * sizeof(ray_t*));
        if (!result || RAY_IS_ERR(result)) return result ? result : ray_error("oom", NULL);
        result->type = type;
        result->len = n;
        ray_t** src_ptrs = (ray_t**)ray_data(vec);
        ray_t** dst_ptrs = (ray_t**)ray_data(result);
        for (int64_t i = 0; i < n; i++) {
            dst_ptrs[i] = src_ptrs[idx[i]];
            if (dst_ptrs[i]) ray_retain(dst_ptrs[i]);
        }
        return result;
    }

    ray_t* result = ray_vec_new(type, n);
    if (RAY_IS_ERR(result)) return result;
    result->len = n;
    uint8_t esz = ray_type_sizes[type];
    /* Typed gather — compiler constant esz enables vectorization, alias-safe;
     * pool-parallel over disjoint output ranges for large gathers. */
    gbi_ctx_t gc = { .src = (const char*)ray_data(vec),
                     .dst = (char*)ray_data(result),
                     .idx = idx, .esz = esz };
    ray_pool_t* gpool = ray_pool_get();
    bool par = gbi_par_ok(gpool, n);
    gbi_want(&gc, vec, idx, n, par);   /* scattered rows of a cold mapped column */
    if (par)
        ray_pool_dispatch(gpool, gbi_fill_fn, &gc, n);
    else
        gbi_fill_fn(&gc, 0, 0, n);

    /* Propagate null bitmap */
    if (has_nulls) {
        for (int64_t i = 0; i < n; i++)
            if (ray_vec_is_null(vec, idx[i]))
                ray_vec_set_null(result, i, true);
    }

    return result;
}

/* ══════════════════════════════════════════
 * Table construction and access
 * ══════════════════════════════════════════ */

/* (list v1 v2 ...) — package args into a list */
ray_t* ray_list_fn(ray_t** args, int64_t n) {
    ray_t* result = ray_alloc(n * sizeof(ray_t*));
    if (!result) return ray_error("oom", NULL);
    result->type = RAY_LIST;
    result->len = n;
    ray_t** out = (ray_t**)ray_data(result);
    for (int64_t i = 0; i < n; i++) {
        ray_retain(args[i]);
        out[i] = args[i];
    }
    return result;
}

static bool table_widens_atom(int8_t t) {
    return t <= -RAY_BOOL && t >= -RAY_F64;
}

/* (table [col_names] (list col1 col2 ...)) — build a RAY_TABLE */
/* Do the string atoms of a would-be string column, some held by several
 * cells, copy more than RAY_DUP_BUDGET bytes of text again (#1627)?  A
 * table's string column and a mapped result collapsed to a string vector
 * (atomic_collapse_wide) both ask. */
static bool str_cells_repeat(ray_t* const* cells, int64_t n) {
    return ray_str_cells_repeat_over(cells, n);
}

ray_t* ray_table_fn(ray_t* names, ray_t* cols) {
    ray_t *_bxn = NULL, *_bxc = NULL;
    names = unbox_vec_arg(names, &_bxn);
    if (RAY_IS_ERR(names)) return names;
    cols = unbox_vec_arg(cols, &_bxc);
    if (RAY_IS_ERR(cols)) { if (_bxn) ray_release(_bxn); return cols; }
    if (!is_list(names) || !is_list(cols)) { int8_t nt = names->type, ct = cols->type; if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return ray_error("type", "table: names and columns must be lists, got %s and %s", ray_type_name(nt), ray_type_name(ct)); }
    int64_t ncols = ray_len(names);
    if (ray_len(cols) != ncols) { int64_t ncols_got = ray_len(cols); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return ray_error("domain", "table: column count must match name count %lld, got %lld", (long long)ncols, (long long)ncols_got); }

    ray_t** name_elems = (ray_t**)ray_data(names);
    ray_t** col_elems = (ray_t**)ray_data(cols);
    int64_t expected_rows = -1;

    ray_t* tbl = ray_table_new(ncols);
    if (RAY_IS_ERR(tbl)) { if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return tbl; }

    for (int64_t i = 0; i < ncols; i++) {
        if (name_elems[i]->type != -RAY_SYM)
            { int8_t nt = name_elems[i]->type; ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return ray_error("type", "table: column name must be a symbol, got %s", ray_type_name(nt)); }
        int64_t name_id = name_elems[i]->i64;

        /* Convert Rayfall list (or typed vec) to typed column vector */
        ray_t* col_src = col_elems[i];

        /* Single atom → wrap in a 1-element vector.  A process-local
         * handle is wrapped in a 1-cell LIST instead: an I64 cell would
         * keep its pointer as a plain integer and drop what marks it. */
        ray_t* atom_wrap = NULL;
        if (ray_is_handle_atom(col_src)) {
            ray_t* one = ray_list_new(1);
            if (RAY_IS_ERR(one)) { ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return one; }
            ray_t* prev = one;
            one = ray_list_append(one, col_src);   /* plain: keeps the input for its own failure path (#1864) */
            if (RAY_IS_ERR(one)) { ray_release(prev); ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return one; }
            if (expected_rows < 0) expected_rows = 1;
            else if (expected_rows != 1)
                { ray_release(one); ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return ray_error("domain", "table: all columns must have %lld rows, got 1", (long long)expected_rows); }
            tbl = ray_table_add_col(tbl, name_id, one);
            ray_release(one);
            if (RAY_IS_ERR(tbl)) { if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return tbl; }
            continue;
        }
        if (ray_is_atom(col_src) && col_src->type != -RAY_SYM) {
            int8_t atype = -col_src->type;
            if (atype == RAY_GUID) {
                atom_wrap = ray_vec_new(RAY_GUID, 1);
                if (!RAY_IS_ERR(atom_wrap) && col_src->obj)
                    memcpy(ray_data(atom_wrap), ray_data(col_src->obj), 16);
                if (!RAY_IS_ERR(atom_wrap)) atom_wrap->len = 1;
            } else if (atype == RAY_TIMESTAMP || atype == RAY_I64 || atype == RAY_SYM) {
                atom_wrap = ray_vec_new(atype, 1);
                if (!RAY_IS_ERR(atom_wrap)) { ((int64_t*)ray_data(atom_wrap))[0] = col_src->i64; atom_wrap->len = 1; }
            } else if (atype == RAY_F64) {
                atom_wrap = ray_vec_new(RAY_F64, 1);
                if (!RAY_IS_ERR(atom_wrap)) { ((double*)ray_data(atom_wrap))[0] = col_src->f64; atom_wrap->len = 1; }
            } else if (atype == RAY_DATE || atype == RAY_TIME || atype == RAY_I32) {
                atom_wrap = ray_vec_new(atype, 1);
                if (!RAY_IS_ERR(atom_wrap)) { ((int32_t*)ray_data(atom_wrap))[0] = col_src->i32; atom_wrap->len = 1; }
            } else if (atype == RAY_BOOL) {
                atom_wrap = ray_vec_new(RAY_BOOL, 1);
                if (!RAY_IS_ERR(atom_wrap)) { ((uint8_t*)ray_data(atom_wrap))[0] = col_src->b8; atom_wrap->len = 1; }
            }
            if (atom_wrap && RAY_IS_ERR(atom_wrap)) {   /* never the atom read as a column (#1864) */
                ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc);
                return atom_wrap;   /* its error, ours */
            }
            if (atom_wrap && !RAY_IS_ERR(atom_wrap)) {
                /* A lone typed-null atom wrapped into a 1-element column
                 * carries its sentinel; flag it.  SYM is no-null by design. */
                if (RAY_ATOM_IS_NULL(col_src) && atom_wrap->type != RAY_SYM)
                    atom_wrap->attrs |= RAY_ATTR_HAS_NULLS;
                col_src = atom_wrap;
            }
        }

        /* If the column is already a typed vector, use it directly */
        if (ray_is_vec(col_src)) {
            /* A wrapped atom is owned by this function: the table takes its
             * own reference below, and ours is dropped with the call. */
            bool wrapped = atom_wrap && !RAY_IS_ERR(atom_wrap);
            int64_t nrows = ray_len(col_src);
            if (expected_rows < 0) expected_rows = nrows;
            else if (nrows != expected_rows)
                { if (wrapped) ray_release(atom_wrap); ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return ray_error("domain", "table: all columns must have %lld rows, got %lld", (long long)expected_rows, (long long)nrows); }
            ray_retain(col_src);
            tbl = ray_table_add_col(tbl, name_id, col_src);
            ray_release(col_src);
            if (wrapped) ray_release(atom_wrap);
            if (RAY_IS_ERR(tbl)) { if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return tbl; }
            continue;
        }

        if (!is_list(col_src))
            { int8_t ct = col_src->type; ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return ray_error("type", "table: column must be a vector or list, got %s", ray_type_name(ct)); }
        int64_t nrows = ray_len(col_src);

        /* Validate all columns have consistent row count */
        if (expected_rows < 0) expected_rows = nrows;
        else if (nrows != expected_rows)
            { ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return ray_error("domain", "table: all columns must have %lld rows, got %lld", (long long)expected_rows, (long long)nrows); }

        /* Empty generic list → typeless empty column: keep it as a RAY_LIST
         * so its storage type is adopted from the first inserted value,
         * rather than defaulting to I64. */
        if (nrows == 0) {
            ray_retain(col_src);
            tbl = ray_table_add_col(tbl, name_id, col_src);
            ray_release(col_src);
            if (RAY_IS_ERR(tbl)) { if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return tbl; }
            continue;
        }

        ray_t** row_elems = (ray_t**)ray_data(col_src);

        /* If the LIST contains non-atom values (e.g. nested vectors for an
         * embedding column), store the LIST as the column directly rather
         * than trying to build a typed vector from non-atomic elements. */
        if (nrows > 0 && row_elems[0] && !ray_is_atom(row_elems[0])) {
            ray_retain(col_src);
            tbl = ray_table_add_col(tbl, name_id, col_src);
            ray_release(col_src);
            if (RAY_IS_ERR(tbl)) { if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return tbl; }
            continue;
        }

        int8_t first = row_elems[0]->type;
        bool numeric = table_widens_atom(first);
        int8_t col_type = -first;
        if (numeric) {
            for (int64_t j = 1; j < nrows; j++) {
                int8_t t = row_elems[j]->type;
                if (table_widens_atom(t)) col_type = ray_num_type(col_type, -t);
            }
        } else if (col_type != RAY_BOOL && col_type != RAY_SYM && col_type != RAY_STR &&
                   col_type != RAY_GUID && col_type != RAY_TIMESTAMP && col_type != RAY_DATE &&
                   col_type != RAY_TIME && col_type != RAY_TIMESPAN) {
            col_type = RAY_I64; /* unsupported first atom: report element mismatch below */
        }

        /* A string column copies each cell's text: a string atom held by
         * many cells is written out again for each (#1627).  Up to 1 GiB of
         * such copies, as for every writer that writes a value out in full. */
        if (col_type == RAY_STR && str_cells_repeat(row_elems, nrows))
            { ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc);
              return ray_error("limit", "table: a string column repeats shared strings beyond 1 GiB of extra data"); }

        ray_t* col_vec = ray_vec_new(col_type, nrows);
        if (RAY_IS_ERR(col_vec))
            { ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return col_vec; }

        if (numeric) col_vec->len = nrows; /* fixed-width cells are written in place */

        /* ray_vec_append copies the atom payload raw and never sets HAS_NULLS,
         * so track typed null atoms and flip the column flag after the loop. */
        bool col_has_nulls = false;
        /* A process-local handle met while filling: the column stays the
         * source LIST, since a typed I64 cell would turn the handle into
         * its pointer as a plain integer (#802). */
        bool has_handle = false;

        for (int64_t j = 0; j < nrows; j++) {
            /* Promotion preserves logical nulls, not the source sentinel's
             * numeric value. Publish the column flag after filling it. */
            bool cell_is_null = RAY_ATOM_IS_NULL(row_elems[j]);
            if (cell_is_null && col_type != RAY_BOOL && col_type != RAY_U8) col_has_nulls = true;
            if (col_type == RAY_STR) {
                if (row_elems[j]->type != -RAY_STR) {
                    int8_t et = row_elems[j]->type;
                    ray_release(col_vec); ray_release(tbl);
                    if (_bxn) ray_release(_bxn);
                    if (_bxc) ray_release(_bxc);
                    return ray_error("type", "table: string column element must be a string, got %s", ray_type_name(et));
                }
                const char *sptr = ray_str_ptr(row_elems[j]);
                size_t slen = ray_str_len(row_elems[j]);
                col_vec = ray_str_vec_append_take(col_vec, sptr, slen);
            } else if (col_type == RAY_GUID) {
                if (row_elems[j]->type != -RAY_GUID || !row_elems[j]->obj) {
                    int8_t et = row_elems[j]->type;
                    ray_release(col_vec); ray_release(tbl);
                    if (_bxn) ray_release(_bxn);
                    if (_bxc) ray_release(_bxc);
                    return ray_error("type", "table: guid column element must be a guid, got %s", ray_type_name(et));
                }
                col_vec = ray_vec_append_take(col_vec, ray_data(row_elems[j]->obj));
            } else {
                ray_t* cell = row_elems[j];
                if (numeric ? !table_widens_atom(cell->type) : cell->type != -col_type) {
                    int8_t et = row_elems[j]->type;
                    ray_release(col_vec); ray_release(tbl);
                    if (_bxn) ray_release(_bxn);
                    if (_bxc) ray_release(_bxc);
                    return ray_error("type", "table: %s column element type mismatch, got %s", ray_type_name(col_type), ray_type_name(et));
                }
                if (numeric) {
                    if (RAY_UNLIKELY(cell->attrs & RAY_HANDLE_ATTRS) && cell->type == -RAY_I64)
                        { has_handle = true; break; }
                    if (cell_is_null && (col_type == RAY_BOOL || col_type == RAY_U8))
                        ((uint8_t*)ray_data(col_vec))[j] = 0;
                    else if (cell_is_null) ray_vec_set_null(col_vec, j, true);
                    else if (col_type == RAY_F64) ((double*)ray_data(col_vec))[j] = (cell->type == -RAY_F64 ? cell->f64 : as_f64(cell));
                    else if (cell->type == -RAY_BOOL && col_type != RAY_BOOL) {
                        ray_t n = { .type = -RAY_I64, .i64 = cell->b8 ? 1 : 0 };
                        store_typed_elem(col_vec, j, &n);
                    } else store_typed_elem(col_vec, j, cell);
                } else {
                    const void* payload = col_type == RAY_BOOL ? (void*)&cell->b8 : (void*)&cell->i64;
                    col_vec = ray_vec_append_take(col_vec, payload);
                }
            }
            if (RAY_IS_ERR(col_vec))
                { ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return col_vec; }
        }

        if (RAY_UNLIKELY(has_handle)) {
            ray_release(col_vec);
            col_vec = col_src;
            ray_retain(col_vec);
        } else if (col_has_nulls && col_vec->type != RAY_SYM)
            col_vec->attrs |= RAY_ATTR_HAS_NULLS;

        tbl = ray_table_add_col(tbl, name_id, col_vec);
        ray_release(col_vec);
        if (RAY_IS_ERR(tbl)) { if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return tbl; }
    }

    if (_bxn) ray_release(_bxn);
    if (_bxc) ray_release(_bxc);
    ray_t* bad = ray_table_names_check(tbl, "table");
    if (bad) { ray_release(tbl); return bad; }
    return tbl;
}

/* (key dict/table) — return keys vector */
ray_t* ray_key_fn(ray_t* x) {
    if (x->type == RAY_DICT) {
        ray_t* keys = ray_dict_keys(x);
        if (!keys) return ray_error("type", "key: the dict has no keys");
        ray_retain(keys);
        return keys;
    }
    if (x->type != RAY_TABLE) return ray_error("type", "key: expected a dict or table, got %s", ray_type_name(x->type));
    int64_t ncols = ray_table_ncols(x);
    ray_t* vec = ray_vec_new(RAY_SYM, ncols);
    if (RAY_IS_ERR(vec)) return vec;
    vec->len = ncols;
    int64_t* out = (int64_t*)ray_data(vec);
    for (int64_t i = 0; i < ncols; i++)
        out[i] = ray_table_col_name(x, i);
    return vec;
}

/* (value dict/table) — extract values */
ray_t* ray_value_fn(ray_t* x) {
    /* Table: return list of column vectors */
    if (x->type == RAY_TABLE) {
        /* Table cols slot is a RAY_LIST already — return a fresh copy. */
        int64_t ncols = ray_table_ncols(x);
        ray_t* result = ray_list_new(ncols);
        if (!result || RAY_IS_ERR(result)) return result ? result : ray_error("oom", NULL);
        for (int64_t i = 0; i < ncols; i++) {
            ray_t* c = ray_table_col_idx(x, i);
            if (c && RAY_IS_ERR(c)) { ray_release(result); return c; }
            result = ray_list_append_take(result, c);
            if (RAY_IS_ERR(result)) return result;
        }
        return result;
    }
    if (x->type != RAY_DICT) return ray_error("type", "value: expected a dict or table, got %s", ray_type_name(x->type));
    ray_t* vals = ray_dict_vals(x);
    if (!vals) return ray_error("type", "value: the dict has no values");
    ray_retain(vals);
    return vals;
}



/* ray_lang_print, fmt_interpolate, ray_println_fn, ray_show_fn, ray_format_fn,
 * ray_resolve_fn, ray_timeit_fn, ray_exit_fn, resolve_type_name,
 * ray_read_csv_fn, ray_write_csv_fn, cast_match, ray_cast_fn, ray_type_fn,
 * ray_read_file_fn, ray_load_file_fn, ray_write_file_fn
 * moved to ops/builtins.c */

/* ══════════════════════════════════════════
 * Special forms: set, let, if, do
 * ══════════════════════════════════════════ */

/* (set name value) — bind in global env. Receives unevaluated args. */
ray_t* ray_set_fn(ray_t* name_obj, ray_t* val_expr) {
    if (name_obj->type != -RAY_SYM)
        return ray_error("type", "set: name must be a symbol, got %s", ray_type_name(name_obj->type));
    ray_t* val = ray_eval(val_expr);
    if (RAY_IS_ERR(val)) return val;
    /* Materialize lazy handles before binding */
    if (ray_is_lazy(val))
        val = ray_lazy_materialize(val);
    if (RAY_IS_ERR(val)) return val;
    ray_err_t err = ray_env_set(name_obj->i64, val);
    if (err != RAY_OK) {
        ray_release(val);
        return ray_error(ray_err_code_str(err), "set: cannot bind '%.*s' (%s)", (int)(ray_sym_str(name_obj->i64) ? ray_str_len(ray_sym_str(name_obj->i64)) : 1), ray_sym_str(name_obj->i64) ? ray_str_ptr(ray_sym_str(name_obj->i64)) : "?", ray_err_code_str(err));
    }
    return val;  /* set returns the value */
}

/* Is `b` what `a` is, for g_let_epoch: the same object, or an atom of the
 * same type, attributes and bits.  Anything else counts as another value. */
static bool let_same_value(const ray_t* a, const ray_t* b) {
    if (a == b) return true;
    if (!a || !b || a->type != b->type || a->attrs != b->attrs) return false;
    switch (a->type) {
    case -RAY_I64: case -RAY_SYM: case -RAY_TIMESTAMP: case -RAY_TIMESPAN: return a->i64 == b->i64;
    case -RAY_F64: return memcmp(&a->f64, &b->f64, sizeof a->f64) == 0;
    case -RAY_I32: case -RAY_DATE: case -RAY_TIME: return a->i32 == b->i32;
    case -RAY_I16: return a->i16 == b->i16;
    case -RAY_U8: return a->u8 == b->u8;
    case -RAY_BOOL: return (a->b8 != 0) == (b->b8 != 0);
    default: return false;
    }
}
/* A `let` (or a `times` index) is about to bind `name` to `val`: while a
 * query keeps what an `eval` gave, g_let_epoch moves if that is another
 * value than the name holds (#3175). */
static inline void let_note(int64_t name, const ray_t* val) {
    if (RAY_LIKELY(!g_let_watch) || ray_env_scope_depth() > g_let_watch) return;
    ray_t* was = ray_env_get(name);
    if (!let_same_value(was && !RAY_IS_ERR(was) ? was : NULL, val)) g_let_epoch++;
}

/* (let name value) — bind in local scope. Receives unevaluated args. */
ray_t* ray_let_fn(ray_t* name_obj, ray_t* val_expr) {
    if (name_obj->type != -RAY_SYM)
        return ray_error("type", "let: name must be a symbol, got %s", ray_type_name(name_obj->type));
    ray_t* val = ray_eval(val_expr);
    if (RAY_IS_ERR(val)) return val;
    /* the local keeps its value's provenance */
    uint8_t rows = vrows_from(g_eval_rows) | (ray_update_row_outer ? eval_marks() : 0);
    /* Materialize lazy handles before binding */
    if (ray_is_lazy(val))
        val = ray_lazy_materialize(val);
    if (RAY_IS_ERR(val)) return val;
    let_note(name_obj->i64, val);
    ray_err_t err = ray_env_let_local_rows(name_obj->i64, val, rows);
    if (err != RAY_OK) {
        ray_release(val);
        return err == RAY_ERR_ACCESS ? ray_error("access", "restricted")
                                     : ray_error(ray_err_code_str(err), "let: cannot bind '%.*s' (%s)", (int)(ray_sym_str(name_obj->i64) ? ray_str_len(ray_sym_str(name_obj->i64)) : 1), ray_sym_str(name_obj->i64) ? ray_str_ptr(ray_sym_str(name_obj->i64)) : "?", ray_err_code_str(err));
    }
    return val;
}

/* A `while` condition inside a query that is a vector as long as the rows
 * being evaluated (the group's under a per-group evaluation, the active
 * table's otherwise; ray_query_rows_len) (#1630, #1647).  This is the
 * condition of a compiled `while`'s jump (vm_cond_test; a `times` count is
 * normalized to an atom first, and `if` chooses per row for a boolean
 * vector, ray_cond_rows) or of the tree walker's (ray_while_fn).  Tested
 * whole, any non-empty vector is true, so a loop over the rows ran on the
 * first row's say, and one false on every row never ended: a server could
 * be held by one query.
 *
 * Every such vector is tested, whatever computed it.  Row provenance is not
 * consulted: a value computed from the rows is reported as such only where
 * each route that builds one says so (an `if`'s result took its arms'
 * provenance, `and`'s its last operand's), and one route that does not
 * would loop forever.  A BOOL vector true on every row is true and one
 * false on every row false (no rows: false, there being no row to loop
 * for); one true on some rows and false on others, or a vector of another
 * type, is an error, since a loop cannot take a different number of passes
 * for each row.  *truth is set to 1 or 0; a vector of another length, or
 * an atom, leaves it at -1, tested whole as outside a query.  NULL unless
 * an error. */
static __attribute__((noinline)) ray_t* cond_rows_test(ray_t* cond, int* truth) {
    *truth = -1;
    if (!(ray_is_vec(cond) || cond->type == RAY_LIST)) return NULL;
    int64_t len = ray_query_rows_len();
    if (len < 0 || len != ray_len(cond)) return NULL;
    if (len == 0) { *truth = 0; return NULL; }
    if (cond->type != RAY_BOOL)
        return ray_error("nyi", "while: its condition is a vector of %s over the query's rows, "
                         "and a loop tests it whole, not row by row; "
                         "see Iteration: while in language/control-flow.md",
                         ray_type_name(cond->type));
    const uint8_t* b = (const uint8_t*)ray_data(cond);
    bool first = b[0] != 0;
    /* Eight cells a word: a BOOL cell is 0 or 1, so a word of cells all
     * like the first is 0 or 0x0101...; any other word is read a cell at a
     * time, which also accepts a true cell stored as another non-zero. */
    const uint64_t want = first ? 0x0101010101010101ULL : 0;
    bool mixed = false;
    int64_t k = 0;
    for (; k + 8 <= len && !mixed; k += 8) {
        uint64_t w;
        memcpy(&w, b + k, sizeof w);
        if (w == want) continue;
        for (int j = 0; j < 8; j++) mixed |= (b[k + j] != 0) != first;
    }
    for (; k < len && !mixed; k++) mixed = (b[k] != 0) != first;
    if (mixed)
        return ray_error("nyi", "while: its condition differs between the query's rows, "
                         "and a loop tests it whole, not row by row; "
                         "see Iteration: while in language/control-flow.md");
    *truth = first ? 1 : 0;
    return NULL;
}

/* The bytecode jump's test of a vector condition (op_jmpf, the jumps other than
 * `if`'s, which takes OP_JMPFV): counted toward rows_cond, and inside a query a
 * condition over its rows goes through cond_rows_test.  Consumes `cond`; an
 * error goes to *err. */
static __attribute__((noinline)) int vm_cond_test(ray_t* cond, ray_t** err) {
    __VM->rows_cond++;   /* a vector tested whole */
    int truth = -1;
    ray_t* mixed = cond_rows_test(cond, &truth);
    if (mixed) { ray_release(cond); *err = mixed; return 0; }
    int t = truth >= 0 ? truth : is_truthy(cond);
    ray_release(cond);
    return t;
}

/* (if c1 r1 c2 r2 ... else?) — conditional chain.  Receives unevaluated
 * args.  Conditions are tried in order and the result paired with the
 * first truthy one is evaluated; an odd trailing arg is the fallback.  No
 * fallback: return 0. */
/* Elementwise choice for a boolean-vector condition: `mask` picks per row
 * between `then_v` and `else_v`, both already evaluated and materialized,
 * none consumed.  The arms are vectors of the mask's length or atoms that
 * broadcast.  The result type follows the promotion `if` has inside a
 * query, because the choice runs through the same OP_IF kernel. */
ray_t* ray_cond_rows(ray_t* mask, ray_t* then_v, ray_t* else_v) {
    int64_t len = mask->len;
    ray_t* arms[2] = { then_v, else_v };
    for (int k = 0; k < 2; k++) {
        ray_t* a = arms[k];
        if (a->type >= RAY_LAMBDA && a->type <= RAY_VARY) {
            /* a function has no cell to give a row: a row that takes it is
             * the type error a dict or a table is; when none does, the
             * answer is the other arm's */
            const uint8_t* b = (const uint8_t*)ray_data(mask);
            int64_t i = 0;
            while (i < len && (b[i] != 0) == (k == 1)) i++;
            if (i < len)
                return ray_error("type", "if: an arm of a vector condition must be a vector or an atom, got %s",
                                 ray_type_name(a->type));
            ray_t* o = arms[1 - k];
            if (o->type >= RAY_LAMBDA && o->type <= RAY_VARY) continue;   /* both: as before */
            return ray_cond_rows(mask, o, o);
        }
        if (ray_is_atom(a)) continue;
        if (!ray_is_vec(a))
            return ray_error("type", "if: an arm of a vector condition must be a vector or an atom, got %s",
                             ray_type_name(a->type));
        if (a->len != len)
            return ray_error("length", "if: condition has %lld rows, %s arm has %lld",
                             (long long)len, k ? "else" : "then", (long long)a->len);
    }
    ray_graph_t* g = ray_graph_new_small(NULL);
    if (!g) return ray_error("oom", NULL);
    ray_op_t* ops[3] = { ray_const_vec(g, mask), NULL, NULL };
    for (int k = 0; k < 2 && ops[0]; k++)
        ops[k + 1] = ray_is_atom(arms[k]) ? ray_const_atom(g, arms[k])
                                          : ray_const_vec(g, arms[k]);
    ray_op_t* root = (ops[0] && ops[1] && ops[2]) ? ray_if(g, ops[0], ops[1], ops[2]) : NULL;
    if (!root) {
        ray_t* e = g->compile_err;
        g->compile_err = NULL;
        ray_graph_free(g);
        return e ? e : ray_error("type", "if: cannot choose between %s and %s rows",
                                 ray_type_name(then_v->type), ray_type_name(else_v->type));
    }
    ray_t* r = ray_execute(g, root);
    ray_graph_free(g);
    return r ? r : ray_error("oom", NULL);
}

/* A lambda written in a query is query text and runs on the tree walker
 * (lambda_wants_compile); called directly, or by a name, it runs compiled.
 * Compiled, an `if` whose condition is a boolean vector runs the rest of
 * its chain in a window over the body's slots (OP_IFTREE), which takes
 * back only the names that had a slot before that condition
 * (ray_env_scope_sync): a `let` there of a name with none binds nothing
 * past the `if`, and a read after it reaches the name's global.  The tree
 * walker bound the name in the body's frame, so the lambda written in a
 * query read the arm's value where its direct call read the global.
 * g_tw_body and g_tw_depth: the body of the query lambda the tree walker
 * runs and the scope depth of its frame (-1: none); g_tw_dos: the frames
 * of the `do`s open in it above that one (ray_do_fn).  A vector `if`
 * evaluated in that frame, or in such a `do`'s, drops after it the names a
 * `let` in its later arms or tests bound there, when the compiled body
 * gives them no slot before its condition: bound in none of those frames
 * nor in the call frame (save to a column of the query's source table,
 * which the compiled body reads there too; an alias of the query is
 * bound), no `let` of the query's do of the name (ray_query_let_hoisted),
 * no `let` of the name written before, and no form
 * in the body that keeps such a name past a window (eval, times, a quoted
 * let: a spill frame, #2081).  Any other name, or a body the scan cannot
 * read, binds as before. */
static _Thread_local ray_t* g_tw_body;
static _Thread_local int32_t g_tw_depth = -1;
static _Thread_local int32_t g_tw_dos;

/* At most this many names a `let` in the arms binds: past it the scan
 * bails and the body keeps its earlier reading (a test pins it). */
enum { TW_NAMES = 8 };
typedef struct {
    ray_t** post;            /* the arms after the vector condition */
    int64_t names[TW_NAMES];
    int     nn;
    uint32_t kept;           /* bit k: a let of names[k] is written before */
    bool    found, bail;
} tw_scan_t;

static _Thread_local int64_t g_tw_let = -1, g_tw_fn, g_tw_quote, g_tw_eval, g_tw_times;

/* The names a `let` binds in `e`, an arm or a later test, outside a
 * lambda literal and a quoted form. */
static void tw_arm_lets(ray_t* e, tw_scan_t* s, int depth) {
    if (s->bail || !e || e->type != RAY_LIST || (e->attrs & ATTR_QUOTED) || e->len < 1) return;
    if (depth > 64) { s->bail = true; return; }
    ray_t** es = (ray_t**)ray_data(e);
    ray_t* h = es[0];
    if (h && h->type == -RAY_SYM && !(h->attrs & ATTR_QUOTED)) {
        if (h->i64 == g_tw_fn || h->i64 == g_tw_quote) return;
        if (h->i64 == g_tw_let && e->len == 3 && es[1] && es[1]->type == -RAY_SYM &&
            !ray_sym_is_dotted(es[1]->i64)) {
            int k = 0;
            while (k < s->nn && s->names[k] != es[1]->i64) k++;
            if (k == s->nn) {
                if (s->nn == TW_NAMES) { s->bail = true; return; }
                s->names[s->nn++] = es[1]->i64;
            }
        }
    }
    for (int64_t i = 0; i < e->len; i++) tw_arm_lets(es[i], s, depth + 1);
}

/* The body's text in the order the compiler reads it: a `let` of a name
 * before the arms (s->post) gives it a slot there (kept); eval, times, or
 * let anywhere but at the head of a form, keeps a name with none (bail). */
static void tw_scan_body(ray_t* e, tw_scan_t* s, int depth) {
    if (s->bail || !e) return;
    if (depth > 64) { s->bail = true; return; }
    if (e->type == -RAY_SYM) {
        if (e->i64 == g_tw_eval || e->i64 == g_tw_times || (e->i64 == g_tw_let && (e->attrs & ATTR_QUOTED)))
            s->bail = true;
        return;
    }
    if (e->type != RAY_LIST || e->len < 1) return;
    ray_t** es = (ray_t**)ray_data(e);
    if (!s->found && es[0] && es[0]->type == -RAY_SYM && es[0]->i64 == g_tw_let && e->len == 3 && es[1] &&
        es[1]->type == -RAY_SYM)
        for (int k = 0; k < s->nn; k++)
            if (s->names[k] == es[1]->i64) s->kept |= 1u << k;
    uintptr_t lo = (uintptr_t)es, hi = (uintptr_t)(es + e->len), at = (uintptr_t)s->post;
    bool site = !s->found && lo <= at && at < hi;
    for (int64_t i = 0; i < e->len && !s->bail; i++) {
        if (site && es + i == s->post) s->found = true;
        if (i > 0 && es[i] && es[i]->type == -RAY_SYM && es[i]->i64 == g_tw_let) { s->bail = true; return; }
        tw_scan_body(es[i], s, depth + 1);
    }
}

/* What the text alone says for the vector `if` whose later arms and tests
 * are the `na` forms at `post` in the body `body`: the names a `let` in
 * them binds, those of them a `let` written before the condition keeps
 * (kept), and whether the body holds a form that keeps every such name
 * (bail, or the `if` not found where the compiler reads it).  It depends
 * on the text only, so it is kept per body and `if` (g_tw_cache): a body
 * called once a group or a row is read once.  A lambda written in a query
 * is made again for each call, its body a new list of the same forms, so
 * an entry is keyed by those forms and holds them: no address in it names
 * another text while it is kept, and the cache is emptied when a
 * top-level evaluation starts and ends. */
enum { TW_CACHE = 8, TW_BODY = 8 };
typedef struct {
    int64_t blen;            /* 0: the entry is empty */
    ray_t* bx[TW_BODY];
    ray_t** post;
    int64_t na;
    tw_scan_t s;
} tw_cache_t;
static _Thread_local tw_cache_t g_tw_cache[TW_CACHE];
static _Thread_local int g_tw_cache_next;

static void tw_cache_drop(tw_cache_t* c) {
    int64_t n = c->blen;
    c->blen = 0;
    for (int64_t i = 0; i < n; i++) if (c->bx[i]) ray_release(c->bx[i]);
}

static void tw_cache_clear(void) {
    for (int i = 0; i < TW_CACHE; i++) tw_cache_drop(&g_tw_cache[i]);
    g_tw_cache_next = 0;
}

static void tw_scan_text(ray_t* body, ray_t** post, int64_t na, tw_scan_t* s) {
    s->post = post; s->nn = 0; s->kept = 0; s->found = s->bail = false;
    for (int64_t i = 0; i < na; i++) tw_arm_lets(post[i], s, 0);
    if (s->bail || s->nn == 0) return;
    ray_t** bs = (ray_t**)ray_data(body);
    for (int64_t i = 0; i < body->len && !s->bail; i++) tw_scan_body(bs[i], s, 0);
    if (!s->found) s->bail = true;
}

/* The text part for the `if` at `post`, from the cache when the body's
 * forms and the `if` were read before. */
static void tw_scan_cached(ray_t* body, ray_t** post, int64_t na, tw_scan_t* s) {
    int64_t blen = body->len;
    ray_t** bs = (ray_t**)ray_data(body);
    if (blen < 1 || blen > TW_BODY) { tw_scan_text(body, post, na, s); return; }
    for (int i = 0; i < TW_CACHE; i++) {
        tw_cache_t* c = &g_tw_cache[i];
        if (c->blen == blen && c->post == post && c->na == na &&
            memcmp(c->bx, bs, (size_t)blen * sizeof(ray_t*)) == 0) {
            *s = c->s;
            return;
        }
    }
    tw_cache_t* c = &g_tw_cache[g_tw_cache_next];
    g_tw_cache_next = (g_tw_cache_next + 1) % TW_CACHE;
    tw_cache_drop(c);
    tw_scan_text(body, post, na, &c->s);
    for (int64_t i = 0; i < blen; i++) { c->bx[i] = bs[i]; if (bs[i]) ray_retain(bs[i]); }
    c->post = post;
    c->na = na;
    c->blen = blen;
    *s = c->s;
}

/* The names to drop after the vector `if` whose later arms and tests are
 * the `na` forms at `post`, evaluated in the frame at depth `at` (the
 * body's at g_tw_depth, or a `do`'s above it): s->nn of them in s->names,
 * none when any is in doubt. */
static __attribute__((noinline, cold)) void tw_drop_names(ray_t** post, int64_t na, int32_t at, tw_scan_t* s) {
    if (g_tw_let < 0) {
        g_tw_fn = ray_sym_intern("fn", 2);
        g_tw_quote = ray_sym_intern("quote", 5);
        g_tw_eval = ray_sym_intern("eval", 4);
        g_tw_times = ray_sym_intern("times", 5);
        g_tw_let = ray_sym_intern("let", 3);
    }
    tw_scan_cached(g_tw_body, post, na, s);
    if (s->bail) { s->nn = 0; return; }
    /* bound before: a parameter, an earlier let, a capture, an alias or
     * a `let` of the query (its do's, hoisted); a column of the source
     * table the call frame holds is read again after the `if`, as by the
     * compiled body; a `let` written before the condition keeps a slot */
    int keep = 0;
    for (int k = 0; k < s->nn; k++) {
        if (s->kept >> k & 1) continue;
        bool bound = false;
        for (int32_t d = at - 1; d >= g_tw_depth - 2 && !bound; d--)
            bound = ray_env_frame_binds_local(d, s->names[k]);
        if (!bound) bound = ray_query_let_hoisted(g_tw_body, s->names[k]);
        if (!bound) s->names[keep++] = s->names[k];
    }
    s->nn = keep;
}

/* The `if` after its argument count is checked.  rowif: the per-row pass
 * has `if`s with an arm of the wrong length registered (#1991), asked
 * before the arm a row takes is evaluated; the plain instance has no
 * check at all. */
static inline __attribute__((always_inline))
ray_t* cond_body(ray_t** args, int64_t n, bool rowif) {
    bool row_cond = false;
    int64_t i = 0;
    for (; i + 1 < n; i += 2) {
        ray_t* cond = ray_eval(args[i]);
        if (RAY_IS_ERR(cond)) return cond;
        row_cond |= g_eval_rows == 1 || g_eval_row_if;
        /* Materialize lazy handles before testing truthiness */
        if (ray_is_lazy(cond))
            cond = ray_lazy_materialize(cond);
        if (RAY_IS_ERR(cond)) return cond;
        if (cond->type == RAY_BOOL) {
            /* A boolean vector chooses per row, so both the then arm and
             * the rest of the chain are evaluated, then merged.  It still
             * counts as a vector condition for the opaque by: key, whose
             * row-by-row route is unchanged. */
            __VM->rows_cond++;
            if (i + 2 >= n) {
                ray_release(cond);
                return ray_error("domain", "if: a boolean-vector condition needs an else arm");
            }
            /* in the frame of a query lambda's body: the names its arms
             * bind with no slot compiled go after it (g_tw_body); an `if`
             * in its arms is this one's */
            int32_t tw_at = g_tw_depth, tw_in = tw_at + g_tw_dos;
            tw_scan_t tws;
            tws.nn = 0;
            if (RAY_UNLIKELY(tw_at >= 0) && ray_env_scope_depth() == tw_in) {
                tw_drop_names(args + i + 1, n - i - 1, tw_in, &tws);
                g_tw_depth = -1;
            }
            /* the choice is per row: its value is of the rows when the
             * condition or an arm is (#2347) */
            int8_t rows = g_eval_rows;
            ray_t* tv = ray_eval(args[i + 1]);
            rows = rows_join(rows, g_eval_rows);
            if (tv && !RAY_IS_ERR(tv) && ray_is_lazy(tv)) tv = ray_lazy_materialize(tv);
            if (!tv || RAY_IS_ERR(tv)) {
                g_tw_depth = tw_at;
                ray_release(cond);
                return tv ? tv : ray_error("oom", NULL);
            }
            ray_t* ev = (n - i - 2 == 1) ? ray_eval(args[i + 2])
                                            : ray_cond_fn(args + i + 2, n - i - 2);
            rows = rows_join(rows, g_eval_rows);
            if (ev && !RAY_IS_ERR(ev) && ray_is_lazy(ev)) ev = ray_lazy_materialize(ev);
            ray_t* out = (!ev || RAY_IS_ERR(ev)) ? (ev ? ev : ray_error("oom", NULL))
                                                 : ray_cond_rows(cond, tv, ev);
            ray_release(cond);
            ray_release(tv);
            if (ev && !RAY_IS_ERR(ev)) ray_release(ev);
            g_eval_rows = rows;
            g_tw_depth = tw_at;
            for (int k = 0; k < tws.nn; k++) (void)ray_env_set_local_rows(tws.names[k], NULL, 0);
            return out;
        }
        /* A non-boolean vector condition is still tested whole: the
         * expression may have needed row-by-row evaluation (see the
         * opaque by: key). */
        if (!ray_is_atom(cond)) __VM->rows_cond++;
        int truthy = is_truthy(cond);
        ray_release(cond);
        if (truthy) {
            if (rowif) {
                ray_t* e = ray_query_rowif_check(args, i + 1);
                if (e) return e;
            }
            ray_t* arm = ray_eval(args[i + 1]);
            g_eval_row_if |= row_cond;
            g_eval_free &= !row_cond;
            return arm;
        }
    }
    if (i < n) {
        if (rowif) {
            ray_t* e = ray_query_rowif_check(args, i);
            if (e) return e;
        }
        ray_t* arm = ray_eval(args[i]);
        g_eval_row_if |= row_cond;
        g_eval_free &= !row_cond;
        return arm;
    }
    /* No else branch: return 0 */
    eval_marks_clear();
    g_eval_row_if = row_cond;
    return make_i64(0);
}

ray_t* ray_cond_fn(ray_t** args, int64_t n) {
    if (n < 2) return ray_error("domain", "if: expected at least 2 args (cond then), got %lld", (long long)n);
    const ray_t* outer = ray_update_row_outer;
    if (RAY_UNLIKELY(outer != NULL)) {
        ray_update_row_outer = RAY_UPDATE_NO_OUTER;
        ray_t* r = cond_body(args, n, false);
        ray_update_row_outer = outer;
        return r;
    }
    return cond_body(args, n, false);
}

/* The `if` builtin's entry while a per-row pass has `if`s with an arm of
 * the wrong length registered (#1991, ray_cond_rowif_hook): on the thread
 * running that pass it asks ray_query_rowif_check; elsewhere it is the
 * plain `if`.  Outside such a pass the builtin is ray_cond_fn itself, so
 * an ordinary `if` runs no check at all. */
static ray_t* cond_rowif_fn(ray_t** args, int64_t n) {
    if (n < 2 || !ray_rowif_active) return ray_cond_fn(args, n);
    ray_t* e = ray_query_rowif_check(args, -1);
    if (e) return e;
    const ray_t* outer = ray_update_row_outer;
    if (outer) ray_update_row_outer = RAY_UPDATE_NO_OUTER;
    ray_t* r = cond_body(args, n, true);
    ray_update_row_outer = outer;
    return r;
}

bool ray_is_cond_fn(const void* f) {
    return f == (const void*)ray_cond_fn || f == (const void*)cond_rowif_fn;
}

static ray_t* g_if_builtin;        /* the `if` builtin's object */
/* The `at` builtin's object as registered, held whatever the global `at`
 * is later bound to: a rewrite the planner makes calls it (#2548). */
static ray_t* g_at_builtin;
ray_t* ray_at_builtin(void) { return g_at_builtin; }
/* The objects ray_registered_builtin hands out, held from registration on
 * (#2553). */
static ray_t* g_registered_builtins[RAY_BI_N];
ray_t* ray_registered_builtin(ray_builtin_id_t id) {
    return (unsigned)id < RAY_BI_N ? g_registered_builtins[id] : NULL;
}
static int    g_cond_hooks;        /* passes that asked for the hook */
static volatile int g_cond_hook_lock;

/* A per-row pass runs on the main thread only (pmap refuses a lambda that
 * runs a query, IPC dispatch is single-threaded): the store below races
 * with no evaluation of an `if` on another thread.  Keep it so. */
void ray_cond_rowif_hook(bool on) {
    if (!g_if_builtin) return;
    while (__atomic_exchange_n(&g_cond_hook_lock, 1, __ATOMIC_ACQUIRE)) {}
    int n = on ? ++g_cond_hooks : --g_cond_hooks;
    if (on ? n == 1 : n == 0)
        __atomic_store_n(&g_if_builtin->i64,
                         (int64_t)(uintptr_t)(on ? cond_rowif_fn : ray_cond_fn),
                         __ATOMIC_RELEASE);
    __atomic_store_n(&g_cond_hook_lock, 0, __ATOMIC_RELEASE);
}

static ray_t* eval_seq_in_scope(ray_t** args, int64_t n, bool trim_between_forms) {
    if (ray_env_push_scope() != RAY_OK) return ray_env_scope_limit();
    /* in the frame of a query lambda's body, or of a `do` open in it: its
     * frame is one of them (g_tw_body) */
    bool tw = RAY_UNLIKELY(g_tw_depth >= 0) && ray_env_scope_depth() == g_tw_depth + g_tw_dos + 1;
    g_tw_dos += tw;
    ray_t* result = NULL;
    for (int64_t i = 0; i < n; i++) {
        if (result) {
            ray_release(result);
        }
        result = ray_eval(args[i]);
        if (RAY_IS_ERR(result)) {
            g_tw_dos -= tw;
            ray_env_pop_scope();
            return result;
        }
        if (trim_between_forms && i + 1 < n) {
            /* the inputs the affine sums kept for this form's root, which
             * a REPL line's next root would release, before the trim: a
             * decoded column among them is then the cache's alone */
            affine_sum_cache_clear();
            ray_enccol_cache_trim_form();
        }
    }
    g_tw_dos -= tw;
    ray_env_pop_scope();
    return result;
}

/* (do expr1 expr2 ...) — evaluate in sequence, return last. Pushes local scope. */
ray_t* ray_do_fn(ray_t** args, int64_t n) {
    if (n == 0) return make_i64(0);
    return eval_seq_in_scope(args, n, false);
}

/* (export spec...) — only intercepted at the top level of a loaded file
 * (ray_eval_file_forms); calling it anywhere else is an error. */
ray_t* ray_export_fn(ray_t** args, int64_t n) {
    (void)args;
    (void)n;
    return ray_error("domain", "export: only valid at the top level of a loaded file");
}

static bool form_is_export(ray_t* f, int64_t sym_export) {
    if (!f || f->type != RAY_LIST || f->len < 1) return false;
    ray_t* h = ((ray_t**)ray_data(f))[0];
    return h && h->type == -RAY_SYM && !(h->attrs & ATTR_QUOTED) && h->i64 == sym_export;
}

typedef struct {
    int64_t* pub;
    int64_t* loc;
    int64_t  n;
    int64_t  cap;
} lib_export_vec_t;

static void lib_export_vec_free(lib_export_vec_t* ev) {
    ray_sys_free(ev->pub);
    ray_sys_free(ev->loc);
    ev->pub = NULL;
    ev->loc = NULL;
    ev->n = ev->cap = 0;
}

static ray_t* lib_sym_name_err(const char* code, const char* fmt, int64_t sym) {
    ray_t* s = ray_sym_str(sym);
    int len = s ? (int)ray_str_len(s) : 1;
    const char* ptr = s ? ray_str_ptr(s) : "?";
    return ray_error(code, fmt, len, ptr);
}

static ray_t* lib_validate_export_sym(int64_t sym) {
    ray_t* s = ray_sym_str(sym);
    if (!s || ray_str_len(s) == 0)
        return ray_error("domain", "export: empty symbol is not a valid export name");
    if (ray_sym_is_reserved(sym))
        return lib_sym_name_err("reserve", "export: '%.*s' is in the reserved namespace", sym);
    if (ray_sym_is_dotted(sym))
        return lib_sym_name_err("domain", "export: name must be a single identifier, got '%.*s'", sym);
    return NULL;
}

static ray_t* lib_export_vec_push(lib_export_vec_t* ev, int64_t pub, int64_t loc) {
    for (int64_t i = 0; i < ev->n; i++) {
        if (ev->pub[i] == pub)
            return lib_sym_name_err("domain", "export: duplicate export '%.*s'", pub);
    }
    if (ev->n == ev->cap) {
        int64_t cap = ev->cap ? ev->cap * 2 : 16;
        int64_t* np = (int64_t*)ray_sys_realloc(ev->pub, (size_t)cap * sizeof(int64_t));
        if (!np) return ray_error("oom", NULL);
        ev->pub = np;
        int64_t* nl = (int64_t*)ray_sys_realloc(ev->loc, (size_t)cap * sizeof(int64_t));
        if (!nl) return ray_error("oom", NULL);
        ev->loc = nl;
        ev->cap = cap;
    }
    ev->pub[ev->n] = pub;
    ev->loc[ev->n] = loc;
    ev->n++;
    return NULL;
}

static ray_t* lib_parse_export_form(ray_t* form, lib_export_vec_t* ev) {
    int64_t flen = form->len;
    if (flen < 2)
        return ray_sig_arity("export", "at least 1", 0);
    ray_t** fe = (ray_t**)ray_data(form);
    for (int64_t i = 1; i < flen; i++) {
        ray_t* a = fe[i];
        if (!a) return ray_error("type", "export: expected a symbol vector or {public: local} dict, got null");
        if (a->type == RAY_I64 && a->len == 0) {
            continue; /* empty [] literal */
        } else if (a->type == RAY_SYM) {
            for (int64_t k = 0; k < a->len; k++) {
                int64_t sym = ray_read_sym(ray_data(a), k, RAY_SYM, a->attrs);
                ray_t* err = lib_validate_export_sym(sym);
                if (err) return err;
                err = lib_export_vec_push(ev, sym, sym);
                if (err) return err;
            }
        } else if (a->type == RAY_DICT) {
            ray_t* keys = ray_dict_keys(a);
            ray_t* vals = ray_dict_vals(a);
            if (!keys || ray_len(keys) == 0) continue; /* empty {} */
            if (keys->type != RAY_SYM || !vals || vals->type != RAY_LIST || keys->len != vals->len)
                return ray_error("type", "export: alias dict must have symbol keys");
            ray_t** ve = (ray_t**)ray_data(vals);
            for (int64_t k = 0; k < keys->len; k++) {
                int64_t pub = ray_read_sym(ray_data(keys), k, RAY_SYM, keys->attrs);
                ray_t* err = lib_validate_export_sym(pub);
                if (err) return err;
                ray_t* tv = ve[k];
                if (!tv || tv->type != -RAY_SYM)
                    return lib_sym_name_err("type", "export: alias target for '%.*s' must be a symbol", pub);
                int64_t loc = tv->i64;
                err = lib_validate_export_sym(loc);
                if (err) return err;
                err = lib_export_vec_push(ev, pub, loc);
                if (err) return err;
            }
        } else {
            return ray_error("type", "export: expected a symbol vector or {public: local} dict, got %s",
                             ray_type_name(a->type));
        }
    }
    return NULL;
}

ray_t* ray_eval_file_forms(ray_t* forms, bool trim_between_forms) {
    if (!forms || forms->type != RAY_LIST)
        return ray_error("type", "eval-file: expected form list");
    int64_t n = forms->len;
    ray_t** elems = (ray_t**)ray_data(forms);
    int64_t sym_export = ray_sym_intern("export", 6);

    bool is_lib = false;
    for (int64_t i = 0; i < n; i++) {
        if (form_is_export(elems[i], sym_export)) {
            is_lib = true;
            break;
        }
    }

    bool prev_clean = __VM->lib_clean;
    if (!is_lib) {
        __VM->lib_clean = false;
        ray_t* result = NULL;
        if (n == 0) {
            result = ray_i64(0);
        } else if (n == 1) {
            ray_t* f0 = elems[0];
            int64_t sym_do = trim_between_forms ? ray_sym_intern("do", 2) : -1;
            if (trim_between_forms && f0 && f0->type == RAY_LIST && f0->len >= 3) {
                ray_t** de = (ray_t**)ray_data(f0);
                if (de[0] && de[0]->type == -RAY_SYM && !(de[0]->attrs & ATTR_QUOTED) &&
                    de[0]->i64 == sym_do &&
                    ray_env_get_head(sym_do) == ray_env_registered_builtin(sym_do)) {
                    result = eval_seq_in_scope(de + 1, f0->len - 1, true);
                }
            }
            if (!result) result = ray_eval(f0);
        } else {
            result = eval_seq_in_scope(elems, n, trim_between_forms);
        }
        __VM->lib_clean = prev_clean;
        return result;
    }

    /* Library path: parse & validate all top-level (export ...) forms first. */
    lib_export_vec_t ev = { 0 };
    for (int64_t i = 0; i < n; i++) {
        if (!form_is_export(elems[i], sym_export)) continue;
        ray_t* err = lib_parse_export_form(elems[i], &ev);
        if (err) {
            lib_export_vec_free(&ev);
            return err;
        }
    }

    /* Evaluate in a single isolated lib_frame with __VM->lib_clean enabled:
     * unshadowed free names resolve to registered builtins before globals
     * without materializing builtins as closure captures. */
    ray_query_state_t query_state;
    ray_query_suspend(&query_state);
    int32_t saved_base = ray_env_isolate_begin();
    if (ray_env_push_scope() != RAY_OK) {
        ray_env_isolate_end(saved_base);
        ray_query_resume(&query_state);
        lib_export_vec_free(&ev);
        return ray_env_scope_limit();
    }
    int32_t lib_depth = ray_env_scope_depth() - 1;
    __VM->lib_clean = true;

    for (int64_t i = 0; i < n; i++) {
        if (form_is_export(elems[i], sym_export)) continue;
        ray_t* v = ray_eval(elems[i]);
        if (!v || RAY_IS_ERR(v)) {
            __VM->lib_clean = prev_clean;
            ray_env_isolate_end(saved_base);
            ray_query_resume(&query_state);
            lib_export_vec_free(&ev);
            return v ? v : ray_error("type", "export: form evaluated to no value");
        }
        ray_release(v);
        if (trim_between_forms && i + 1 < n) {
            affine_sum_cache_clear();
            ray_enccol_cache_trim_form();
        }
    }

    /* Assemble export dict strictly from lib_frame. */
    ray_t* keys = ev.n > 0 ? ray_sym_vec_new(RAY_SYM_W64, ev.n) : ray_vec_new(RAY_SYM, 0);
    ray_t* vals = ray_list_new(ev.n > 0 ? ev.n : 0);
    if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals)) {
        if (keys && RAY_IS_ERR(keys)) ray_error_free(keys); else if (keys) ray_release(keys);
        if (vals && RAY_IS_ERR(vals)) ray_error_free(vals); else if (vals) ray_release(vals);
        __VM->lib_clean = prev_clean;
        ray_env_isolate_end(saved_base);
        ray_query_resume(&query_state);
        lib_export_vec_free(&ev);
        return ray_error("oom", NULL);
    }
    keys->len = 0;
    for (int64_t i = 0; i < ev.n; i++) {
        ray_t* v = ray_env_frame_value(lib_depth, ev.loc[i]);
        if (!v) {
            ray_release(keys);
            ray_release(vals);
            __VM->lib_clean = prev_clean;
            ray_env_isolate_end(saved_base);
            ray_query_resume(&query_state);
            ray_t* err = lib_sym_name_err("name", "export: '%.*s' is not bound in library", ev.loc[i]);
            lib_export_vec_free(&ev);
            return err;
        }
        ray_t* owned = NULL;
        if (ray_is_lazy(v)) {
            ray_retain(v);
            owned = ray_lazy_materialize(v);
            if (!owned || RAY_IS_ERR(owned)) {
                ray_release(keys);
                ray_release(vals);
                __VM->lib_clean = prev_clean;
                ray_env_isolate_end(saved_base);
                ray_query_resume(&query_state);
                lib_export_vec_free(&ev);
                return owned ? owned : ray_error("type", "export: lazy binding answered no value");
            }
            v = owned;
        }
        ((int64_t*)ray_data(keys))[keys->len++] = ev.pub[i];
        ray_t* grown = ray_list_append(vals, v);
        if (owned) ray_release(owned);
        if (!grown || RAY_IS_ERR(grown)) {
            ray_release(keys);
            ray_release(vals);
            __VM->lib_clean = prev_clean;
            ray_env_isolate_end(saved_base);
            ray_query_resume(&query_state);
            lib_export_vec_free(&ev);
            return grown ? grown : ray_error("oom", NULL);
        }
        vals = grown;
    }

    __VM->lib_clean = prev_clean;
    ray_env_isolate_end(saved_base);
    ray_query_resume(&query_state);
    lib_export_vec_free(&ev);
    return ray_dict_new(keys, vals);
}

/* (while cond body...) — iterate while cond is truthy.  Receives
 * unevaluated args.  Always returns null: it is a statement form run for
 * effect, and a never-taken loop has no last value to report.
 *
 * Zero body expressions is legal — a condition with side effects is then
 * the whole loop, which is the shape a "repeat until done" drain wants
 * (issue 588): there is no sequence to iterate, so folding over a range
 * was only ever scaffolding.
 *
 * Unlike ray_do_fn this pushes NO scope around the body.  `let` binds in
 * the top frame only (env_bind_local), so a per-iteration frame would
 * discard loop-carried `let` state here while the compiled path — whose
 * `let` writes a function-level bytecode slot — kept it, and the two
 * evaluators would disagree on the same source.  A caller wanting a fresh
 * frame per pass writes (while cond (do ...)), which composes.
 *
 * No interrupt check is needed: the condition goes through ray_eval on
 * every pass, whose entry guard raises `cancel` when a Ctrl-C has landed.
 * The compiled form is emitted by the bytecode compiler — see compile.c. */
ray_t* ray_while_fn(ray_t** args, int64_t n) {
    if (n < 1) return ray_error("domain", "while: expected at least 1 arg (cond), got %lld", (long long)n);
    for (;;) {
        ray_t* cond = ray_eval(args[0]);
        if (RAY_IS_ERR(cond)) return cond;
        /* Materialize lazy handles before testing truthiness — the
         * truthiness belongs to the value, not to the non-NULL handle
         * that happens to contain it (same rule as ray_cond_fn). */
        if (ray_is_lazy(cond))
            cond = ray_lazy_materialize(cond);
        if (RAY_IS_ERR(cond)) return cond;
        /* Inside a query a condition over its rows is tested as the
         * compiled `while`'s is (cond_rows_test): tested whole, a
         * non-empty vector false on every row stayed true and the loop
         * never ended (#1647). */
        int truth = -1;
        if (!ray_is_atom(cond)) {
            ray_t* mixed = cond_rows_test(cond, &truth);
            if (mixed) { ray_release(cond); return mixed; }
        }
        int truthy = truth >= 0 ? truth : is_truthy(cond);
        ray_release(cond);
        if (!truthy) return RAY_NULL_OBJ;
        for (int64_t i = 1; i < n; i++) {
            ray_t* val = ray_eval(args[i]);
            if (RAY_IS_ERR(val)) return val;
            ray_release(val);
        }
    }
}

/* Read a loop count from an evaluated atom.  Integers only: floats are
 * rejected rather than truncated, because as_i64 on an F64 reads the bit
 * pattern, and a silent (times 1.5 ...) meaning "once" hides a mistake
 * either way.  Returns 0 on success, or fills *err. */
static int loop_count(ray_t* x, int64_t* out, const char* who, ray_t** err) {
    if (ray_is_atom(x)) {
        switch (x->type) {
        case -RAY_I64: case -RAY_I32: case -RAY_I16: case -RAY_U8:
            *out = as_i64(x);
            return 0;
        default: break;
        }
    }
    *err = ray_error("type", "%s: count must be an integer, got %s", who, ray_type_name(x->type));
    return -1;
}

/* The compiled `times` loop drives its counter through these two, held
 * as constant-pool objects rather than bound in the env — so they carry
 * no name a user could write, and the loop's arithmetic cannot be
 * changed out from under it by a `(set - ...)` style override.
 *
 * Normalizing once on entry (type-check, and clamp a negative bound to
 * zero) is what lets the loop test the raw counter for truthiness: 0 is
 * falsy, every other count is truthy, so no comparison call is needed
 * per pass and a negative bound cannot run away. */
ray_t* ray_times_norm_fn(ray_t* x) {
    int64_t reps = 0;
    ray_t* err = NULL;
    if (loop_count(x, &reps, "times", &err)) return err;
    return make_i64(reps < 0 ? 0 : reps);
}

ray_t* ray_times_dec_fn(ray_t* x) {
    return make_i64(as_i64(x) - 1);
}

/* The index of the pass about to run, from the normalized bound and the
 * passes still to go (counter > 0 when this is called). */
ray_t* ray_times_idx_fn(ray_t* lim, ray_t* ctr) {
    return make_i64(as_i64(lim) - as_i64(ctr));
}

/* If `ast` is the binding of an indexed `times`, as the parser builds it
 * from [name count], fill the name's sym and the count expression. */
bool ray_times_binding(ray_t* ast, int64_t* name, ray_t** count) {
    if (!ast || ast->type != RAY_LIST || ast->len != 3) return false;
    ray_t** e = (ray_t**)ray_data(ast);
    if (!e[0] || e[0]->type != -RAY_SYM || (e[0]->attrs & ATTR_QUOTED) ||
        e[0]->i64 != ray_sym_intern(RAY_TIMES_BIND, sizeof(RAY_TIMES_BIND) - 1))
        return false;
    if (!e[1] || e[1]->type != -RAY_SYM) return false;
    *name = e[1]->i64;
    *count = e[2];
    return true;
}

/* (times n body...) — evaluate the body exactly n times.  Receives
 * unevaluated args.  Always returns null, like `while`.
 *
 * (times [i n] body...) also binds i to 0, 1, ..., n-1, one per pass.
 * The name is bound like a `let`, in the current frame, and stays bound
 * after the loop to the last index (untouched when no pass runs).  The
 * index is assigned at the top of each pass from the loop's own counter,
 * so a body that rebinds i changes it for the rest of that pass only.
 *
 * `n` is evaluated ONCE, up front: the count is a bound fixed on entry,
 * so a body that mutates whatever produced it cannot change how many
 * passes remain.  A count of zero or less runs the body zero times
 * rather than trapping — a bound computed as empty is a no-op, not an
 * error.
 *
 * Pushes no scope, for the reason given on ray_while_fn: `let` binds in
 * the top frame only, so a per-pass frame would discard loop-carried
 * state here while the compiled path kept it.
 *
 * The compiled form is emitted by the bytecode compiler — see compile.c. */
ray_t* ray_times_fn(ray_t** args, int64_t n) {
    if (n < 1) return ray_error("domain", "times: expected at least 1 arg (count), got %lld", (long long)n);
    int64_t name = -1;
    ray_t* cexpr = args[0];
    if (ray_times_binding(args[0], &name, &cexpr) &&
        ray_sym_is_reserved(name) && !ray_sym_is_ipc_hook(name))
        return ray_error(ray_err_code_str(RAY_ERR_RESERVED), "times: '%.*s' is a reserved name", (int)(ray_sym_str(name) ? ray_str_len(ray_sym_str(name)) : 1), ray_sym_str(name) ? ray_str_ptr(ray_sym_str(name)) : "?");
    ray_t* cnt = ray_eval(cexpr);
    if (RAY_IS_ERR(cnt)) return cnt;
    if (ray_is_lazy(cnt))
        cnt = ray_lazy_materialize(cnt);
    if (RAY_IS_ERR(cnt)) return cnt;
    int64_t reps = 0;
    ray_t* err = NULL;
    int bad = loop_count(cnt, &reps, "times", &err);
    ray_release(cnt);
    if (bad) return err;
    for (int64_t r = 0; r < reps; r++) {
        if (name >= 0) {
            ray_t* idx = make_i64(r);
            if (RAY_IS_ERR(idx)) return idx;
            let_note(name, idx);
            ray_err_t e = ray_env_let_local_rows(name, idx, 0);
            ray_release(idx);
            if (e == RAY_ERR_ACCESS) return ray_error("access", "restricted");
            if (e != RAY_OK) return ray_error(ray_err_code_str(e), "times: cannot bind '%.*s' (%s)", (int)(ray_sym_str(name) ? ray_str_len(ray_sym_str(name)) : 1), ray_sym_str(name) ? ray_str_ptr(ray_sym_str(name)) : "?", ray_err_code_str(e));
        }
        for (int64_t i = 1; i < n; i++) {
            ray_t* val = ray_eval(args[i]);
            if (RAY_IS_ERR(val)) return val;
            ray_release(val);
        }
    }
    return RAY_NULL_OBJ;
}

/* ══════════════════════════════════════════
 * Lambda functions
 * ══════════════════════════════════════════ */

/* (fn [params...] body...) — create a lambda object.
 * Stores params list and body expressions in data area. */
/* Sym ID of "self" for call_lambda's frame.  It belongs to the current sym
 * table: runtime destroy tears the table down and the next runtime can give
 * "self" a different ID, so ray_lang_destroy resets it, as ray_compile_reset
 * does for the compiler's special-form IDs.  A stale ID bound the lambda under
 * a name that was no longer "self", shadowing whatever variable owned it. */
static int64_t g_call_self_sym = -1;

/* Closures made by interpreted code (the top level, a lambda that could not
 * compile, a literal inside a special form the compiler hands to the tree
 * walker) share one compiled template per literal and capture set, as
 * closures made by compiled code share theirs (OP_MKCLOSURE): the body's
 * bytecode depends only on which captured names it mentions.  The entry
 * retains the literal's parameter and body nodes, so their addresses stay
 * its own while it lives; a literal is matched by them and by its capture
 * names.  A lambda that is query text (LAMBDA_CAPQ) stays interpreted and
 * never comes here. */
enum { CLOSURE_TMPL_SLOTS = 256, CLOSURE_TMPL_MAX_BODY = 8 };
typedef struct {
    ray_t*  params;    /* the literal's parameter node */
    ray_t*  body[CLOSURE_TMPL_MAX_BODY];   /* every body node: a literal built
                       * for eval can share first and last nodes with another
                       * and differ in the middle */
    int64_t nbody;
    ray_t*  mentioned; /* the symbols the body mentions (I64 vector) */
    bool    dynamic;   /* the body uses eval or resolve, or a mutator with a
                        * computed target: every capture counts */
    bool    failed;    /* the body did not compile: its closures stay interpreted */
    bool    lib_clean; /* compiled under __VM->lib_clean (RAY_FN_LIB_CLEAN) */
    ray_t*  names;     /* capture names (SYM vector) or NULL */
    ray_t*  tmpl;      /* the compiled template, or NULL when `failed` */
    int64_t bytes;     /* what the literal's text holds (ray_closure_mentioned_syms) */
    ray_t*  deps;      /* a definition's entry (nothing captured, builtins
                        * baked on its first call): the call heads its code
                        * depends on (ray_compile_definition); NULL for a
                        * closure's */
} closure_tmpl_t;
/* The entries keep their literals' text alive after every closure made
 * from them is gone, so the table is bounded by bytes: a literal holding
 * more than CLOSURE_TMPL_MAX_BYTES is not kept, and older entries make
 * room once the table holds CLOSURE_TMPL_BUDGET. */
enum { CLOSURE_TMPL_MAX_BYTES = RAY_CLOSURE_TMPL_MAX_BYTES, CLOSURE_TMPL_BUDGET = 1024 * 1024 };
static _Thread_local closure_tmpl_t g_closure_tmpl[CLOSURE_TMPL_SLOTS];
static _Thread_local uint32_t g_closure_tmpl_next;
static _Thread_local uint64_t g_closure_tmpl_epoch;
static _Thread_local int64_t g_closure_tmpl_bytes;   /* sum of the entries' bytes */
static _Thread_local uint32_t g_closure_tmpl_made;   /* entries made since the last
                                                      * request-end sweep */

static void closure_tmpl_drop(closure_tmpl_t* e) {
    g_closure_tmpl_bytes -= e->bytes;
    if (e->params) ray_release(e->params);
    for (int64_t i = 0; i < e->nbody && i < CLOSURE_TMPL_MAX_BODY; i++) if (e->body[i]) ray_release(e->body[i]);
    if (e->mentioned) ray_release(e->mentioned);
    if (e->names) ray_release(e->names);
    if (e->tmpl) ray_release(e->tmpl);
    if (e->deps) ray_release(e->deps);
    memset(e, 0, sizeof *e);
}

static void closure_prune_reset(void);
static void closure_prune_sweep(void);
/* The runtime is going away with everything the entries retain: release
 * them (called by the thread destroying it, before the heap goes). */
static void closure_tmpl_reset(void) {
    closure_prune_reset();
    for (int i = 0; i < CLOSURE_TMPL_SLOTS; i++) closure_tmpl_drop(&g_closure_tmpl[i]);
    g_closure_tmpl_next = 0;
    g_closure_tmpl_epoch = 0;
    g_closure_tmpl_bytes = 0;
    g_closure_tmpl_made = 0;
}

/* Another thread's table after the runtime it filled it under was
 * destroyed and a new one created: its objects are gone with that
 * runtime's heap, so the entries are forgotten, not released. */
static void closure_tmpl_forget(void) {
    memset(g_closure_tmpl, 0, sizeof g_closure_tmpl);
    g_closure_tmpl_next = 0;
    g_closure_tmpl_bytes = 0;
    g_closure_tmpl_made = 0;
}

/* An entry is dead once the table alone holds its literal's parameter
 * node (the entry and its template each hold one): the text the literal
 * was read from is gone, a finished ray_eval_str request or a function
 * since rebound, so the literal cannot be evaluated again and the entry
 * cannot be hit.  It would still pin its template, and through it the
 * nfo of that text: a request's whole source and a span record per node,
 * which the entry's bytes do not count.  Dead entries go before a new
 * entry is made and when a top-level request ends (ray_eval_request_end),
 * so they never pile up behind live ones. */
static void closure_tmpl_sweep(void) {
    if (g_closure_tmpl_epoch != ray_sym_epoch()) return;   /* not this runtime's */
    for (int i = 0; i < CLOSURE_TMPL_SLOTS; i++) {
        closure_tmpl_t* e = &g_closure_tmpl[i];
        if (!e->params) continue;
        uint32_t held = 1 + (e->tmpl && LAMBDA_PARAMS(e->tmpl) == e->params);
        if (ray_atomic_load(&e->params->rc) <= held) closure_tmpl_drop(e);
    }
}

/* A top-level request (a ray_eval_str string, a REPL line, a script file,
 * an IPC message) has ended and released its text: the entries its
 * literals made are dead unless a function that outlives it holds them.
 * A request that made no entry leaves nothing to sweep, so it pays for
 * no scan of the table.  An entry another request's rebinding left dead
 * goes at the next sweep, which the next new entry makes in any case.
 * Inside an evaluation (a nested load or string eval) the enclosing
 * request still holds its text, and its own end sweeps. */
ray_t* ray_query_mem_result(ray_t* result) {
    int64_t over = ray_query_mem_end();
    if (!over) return result;
    ray_clear_interrupt();
    /* Whatever it answered: a request that met no checkpoint past the limit
     * finished, and its result is refused all the same. */
    if (result && !RAY_IS_ERR(result)) ray_release(result);
    else if (result && result != RAY_OOM_OBJ) ray_error_free(result);
    return ray_error("limit", "query memory %lld exceeds --query-mem %lld",
                     (long long)over, (long long)ray_query_mem_limit());
}

void ray_eval_request_end(void) {
    if (!__VM || __VM->eval_depth > 0) return;
    if (g_closure_tmpl_made) {
        g_closure_tmpl_made = 0;
        closure_tmpl_sweep();
    }
    closure_prune_sweep();   /* after: an entry of the table holds a body too */
}

/* Is any of a literal's body nodes recorded in `nfo`? */
static bool nfo_records_literal(ray_t* nfo, ray_t* body) {
    if (!nfo) return false;
    ray_t** bn = (ray_t**)ray_data(body);
    for (int64_t k = 0; k < body->len; k++)
        if (ray_nfo_get(nfo, bn[k]).id) return true;
    return false;
}

/* The nfo a literal's nodes were recorded in, for an entry that outlives
 * the request evaluating it: that request's when it parsed them (the
 * lambda's own nfo), else the function the tree walker is running the
 * literal in (bound as `self`), else none.  A long-lived function's inner
 * literal first evaluated by a large request would otherwise pin that
 * request's source and span records for as long as the entry lives,
 * though they record none of its nodes.  Looked up once per new entry,
 * next to a compile that looks up every node. */
static ray_t* literal_nfo(ray_t* lambda) {
    ray_t* body = LAMBDA_BODY(lambda);
    ray_t* own = LAMBDA_NFO(lambda);
    if (nfo_records_literal(own, body)) return own;
    if (g_call_self_sym < 0) g_call_self_sym = ray_sym_intern("self", 4);
    ray_t* self = ray_env_get_local(g_call_self_sym);
    if (self && self != lambda && self->type == RAY_LAMBDA && LAMBDA_NFO(self) != own &&
        nfo_records_literal(LAMBDA_NFO(self), body))
        return LAMBDA_NFO(self);
    return NULL;
}

/* Give `lambda` the nfo `nfo` (NULL for none) in place of its own. */
static void lambda_set_nfo(ray_t* lambda, ray_t* nfo) {
    if (LAMBDA_NFO(lambda) == nfo) return;
    if (nfo) ray_retain(nfo);
    if (LAMBDA_NFO(lambda)) ray_release(LAMBDA_NFO(lambda));
    LAMBDA_NFO(lambda) = nfo;
}

/* Does `closure`'s capture set, filtered by the entry's mentioned symbols,
 * spell the entry's names?  Walks the dict keys once, allocating nothing. */
static bool closure_entry_names_match(const closure_tmpl_t* e, ray_t* closure, bool capall) {
    int64_t want = e->names ? e->names->len : 0;
    if (!closure) return want == 0;
    ray_t* keys = ray_dict_keys(closure);
    if (!keys) return want == 0;
    const int64_t* ment = e->mentioned ? (const int64_t*)ray_data(e->mentioned) : NULL;
    int64_t nment = e->mentioned ? e->mentioned->len : 0;
    int64_t at = 0;
    for (int64_t i = 0; i < keys->len; i++) {
        int64_t id = ray_read_sym(ray_data(keys), i, RAY_SYM, keys->attrs);
        if (id == g_call_self_sym) continue;
        bool counts = e->dynamic || capall;
        for (int64_t k = 0; !counts && k < nment; k++) counts = ment[k] == id;
        if (!counts) continue;
        if (at >= want || ray_read_sym(ray_data(e->names), at, RAY_SYM, e->names->attrs) != id) return false;
        at++;
    }
    return at == want;
}

static void closure_share_from(ray_t* lambda, ray_t* tmpl) {
    if (LAMBDA_BC(tmpl))     { ray_retain(LAMBDA_BC(tmpl));     LAMBDA_BC(lambda)     = LAMBDA_BC(tmpl); }
    if (LAMBDA_CONSTS(tmpl)) { ray_retain(LAMBDA_CONSTS(tmpl)); LAMBDA_CONSTS(lambda) = LAMBDA_CONSTS(tmpl); }
    if (LAMBDA_DBG(tmpl))    { ray_retain(LAMBDA_DBG(tmpl));    LAMBDA_DBG(lambda)    = LAMBDA_DBG(tmpl); }
    /* The spans in the shared debug table are the template's nfo's: an
     * error in this lambda reports them against that text, and the lambda
     * does not hold the text of whichever request evaluated it. */
    lambda_set_nfo(lambda, LAMBDA_NFO(tmpl));
    LAMBDA_NLOCALS(lambda) = LAMBDA_NLOCALS(tmpl);
    lambda->attrs |= RAY_FN_COMPILED;
}

static void closure_share_template(ray_t* lambda) {
    ray_t* body = LAMBDA_BODY(lambda);
    ray_t* params = LAMBDA_PARAMS(lambda);
    /* A lambda with nothing captured is a definition: it compiles on its
     * first call and bakes the builtins it names then, so a function
     * rebound between its evaluation and that call, or a dict it reaches
     * a function through, is the one it calls.  A shared template would
     * have baked them when the literal was evaluated. */
    if (!LAMBDA_CLOSURE(lambda)) return;
    if (!body || body->type != RAY_LIST || body->len == 0 || !params) return;
    if (body->len > CLOSURE_TMPL_MAX_BODY) return;   /* compiles when called */
    if (g_closure_tmpl_epoch != ray_sym_epoch()) {
        if (g_closure_tmpl_epoch) closure_tmpl_forget();
        g_closure_tmpl_epoch = ray_sym_epoch();
    }
    ray_t** bn = (ray_t**)ray_data(body);
    /* The literal's nodes first: a known literal's mentioned symbols are
     * in its entries, so the capture names cost a pass over the dict keys
     * rather than a walk of the body. */
    if (g_call_self_sym < 0) g_call_self_sym = ray_sym_intern("self", 4);
    /* a closure keeping every capture binds every one (#2785) */
    bool capall = (lambda->attrs & RAY_FN_CAPALL) != 0;
    bool lc = (lambda->attrs & RAY_FN_LIB_CLEAN) != 0;
    for (int i = 0; i < CLOSURE_TMPL_SLOTS; i++) {
        closure_tmpl_t* e = &g_closure_tmpl[i];
        if ((!e->tmpl && !e->failed) || e->deps || e->lib_clean != lc || e->params != params || e->nbody != body->len) continue;
        bool same = true;
        for (int64_t k = 0; k < body->len && same; k++) same = e->body[k] == bn[k];
        if (same && closure_entry_names_match(e, LAMBDA_CLOSURE(lambda), capall)) {
            if (e->failed) LAMBDA_NLOCALS(lambda) = -1;   /* known not to compile */
            else closure_share_from(lambda, e->tmpl);
            return;
        }
    }
    /* A new literal, or a known one with another capture set. */
    bool dynamic = false;
    int64_t weight = 0;
    ray_t* mentioned = ray_closure_mentioned_syms(body, &dynamic, &weight);
    if (!mentioned) return;
    if (weight > CLOSURE_TMPL_MAX_BYTES) {
        /* A literal built around a large constant is not kept: the table
         * would hold the constant alive after its closures are gone. */
        ray_release(mentioned);
        return;
    }
    dynamic = dynamic || capall;
    ray_t* names = ray_closure_names_from(LAMBDA_CLOSURE(lambda), mentioned, dynamic);
    ray_t* tmpl = ray_alloc(LAMBDA_SLOTS * sizeof(ray_t*));
    if (!tmpl || RAY_IS_ERR(tmpl)) { if (names) ray_release(names); ray_release(mentioned); return; }
    tmpl->type = RAY_LAMBDA;
    tmpl->attrs = lc ? RAY_FN_LIB_CLEAN : 0;
    tmpl->len = 0;
    memset(ray_data(tmpl), 0, LAMBDA_SLOTS * sizeof(ray_t*));
    ray_retain(params); LAMBDA_PARAMS(tmpl) = params;
    ray_retain(body);   LAMBDA_BODY(tmpl) = body;
    ray_t* nfo = literal_nfo(lambda);
    if (nfo) { ray_retain(nfo); LAMBDA_NFO(tmpl) = nfo; }
    /* A closure body: its free names resolve when it runs, as the tree
     * walker resolves them, so one template serves every closure of the
     * literal whatever is rebound in between. */
    bool prev_lc = __VM->lib_clean;
    __VM->lib_clean = lc;
    bool compiled = ray_compile_with_captures(tmpl, names, true);
    __VM->lib_clean = prev_lc;
    if (!compiled) {
        /* Not compilable: the closure stays interpreted, and the entry
         * remembers that so later closures from the literal skip the
         * attempt. */
        ray_release(tmpl);
        tmpl = NULL;
        LAMBDA_NLOCALS(lambda) = -1;
    }
    closure_tmpl_sweep();
    closure_tmpl_t* e = &g_closure_tmpl[g_closure_tmpl_next++ % CLOSURE_TMPL_SLOTS];
    closure_tmpl_drop(e);
    /* Make room within the budget, oldest entries first. */
    for (uint32_t k = 0; k < CLOSURE_TMPL_SLOTS && g_closure_tmpl_bytes + weight > CLOSURE_TMPL_BUDGET; k++)
        closure_tmpl_drop(&g_closure_tmpl[(g_closure_tmpl_next + k) % CLOSURE_TMPL_SLOTS]);
    ray_retain(params); e->params = params;
    for (int64_t k = 0; k < body->len; k++) { ray_retain(bn[k]); e->body[k] = bn[k]; }
    e->nbody = body->len;
    e->mentioned = mentioned;   /* owned */
    e->dynamic = dynamic;
    e->failed = !compiled;
    e->lib_clean = lc;
    e->bytes = weight;
    g_closure_tmpl_bytes += weight;
    e->names = names;   /* owned, may be NULL */
    e->tmpl = tmpl;     /* owned, NULL when failed */
    g_closure_tmpl_made++;
    if (compiled) closure_share_from(lambda, tmpl);
}

/* A lambda with nothing captured compiles on its first call and bakes the
 * builtins it names then.  Another lambda of the same literal reuses that
 * bytecode when, at its own first call, every call head the code was
 * shaped by still names the builtin it named (or still names none):
 * compiling afresh would produce the same code.  The table bounds what
 * it keeps as for closures. */
static bool definition_deps_hold(ray_t* deps) {
    const int64_t* d = (const int64_t*)ray_data(deps);
    for (int64_t i = 0; i + 1 < deps->len; i += 2) {
        ray_t* fn = ray_env_get_compiled(d[i]);
        bool builtin = fn && (fn->type == RAY_UNARY || fn->type == RAY_BINARY || fn->type == RAY_VARY);
        if ((builtin ? (int64_t)(uintptr_t)fn : 0) != d[i + 1]) return false;
    }
    return true;
}

static void definition_compile(ray_t* lambda) {
    ray_t* body = LAMBDA_BODY(lambda);
    ray_t* params = LAMBDA_PARAMS(lambda);
    if (!body || body->type != RAY_LIST || body->len == 0 || !params ||
        body->len > CLOSURE_TMPL_MAX_BODY) { ray_compile(lambda); return; }
    if (g_closure_tmpl_epoch != ray_sym_epoch()) {
        if (g_closure_tmpl_epoch) closure_tmpl_forget();
        g_closure_tmpl_epoch = ray_sym_epoch();
    }
    bool lc = (lambda->attrs & RAY_FN_LIB_CLEAN) != 0;
    ray_t** bn = (ray_t**)ray_data(body);
    for (int i = 0; i < CLOSURE_TMPL_SLOTS; i++) {
        closure_tmpl_t* e = &g_closure_tmpl[i];
        if (!e->deps || e->lib_clean != lc || e->params != params || e->nbody != body->len) continue;
        bool same = true;
        for (int64_t k = 0; k < body->len && same; k++) same = e->body[k] == bn[k];
        if (!same) continue;
        if (definition_deps_hold(e->deps)) { closure_share_from(lambda, e->tmpl); return; }
        closure_tmpl_drop(e);   /* a head was rebound: this literal compiles afresh */
        break;
    }
    bool dynamic = false;
    int64_t weight = 0;
    ray_t* mentioned = ray_closure_mentioned_syms(body, &dynamic, &weight);
    if (!mentioned || weight > CLOSURE_TMPL_MAX_BYTES) {
        if (mentioned) ray_release(mentioned);
        ray_compile(lambda);
        return;
    }
    /* The entry keeps this lambda as its template, nfo and all. */
    lambda_set_nfo(lambda, literal_nfo(lambda));
    ray_t* deps = NULL;
    if (!ray_compile_definition(lambda, &deps)) { ray_release(mentioned); return; }
    closure_tmpl_sweep();
    closure_tmpl_t* e = &g_closure_tmpl[g_closure_tmpl_next++ % CLOSURE_TMPL_SLOTS];
    closure_tmpl_drop(e);
    for (uint32_t k = 0; k < CLOSURE_TMPL_SLOTS && g_closure_tmpl_bytes + weight > CLOSURE_TMPL_BUDGET; k++)
        closure_tmpl_drop(&g_closure_tmpl[(g_closure_tmpl_next + k) % CLOSURE_TMPL_SLOTS]);
    ray_retain(params); e->params = params;
    for (int64_t k = 0; k < body->len; k++) { ray_retain(bn[k]); e->body[k] = bn[k]; }
    e->nbody = body->len;
    e->mentioned = mentioned;   /* owned */
    e->bytes = weight;
    e->lib_clean = lc;
    g_closure_tmpl_bytes += weight;
    ray_retain(lambda); e->tmpl = lambda;   /* its bytecode is the template's */
    e->deps = deps;             /* owned */
    g_closure_tmpl_made++;
}

/* Compile a lambda on its first call (see lambda_wants_compile). */
static void lambda_compile(ray_t* lambda) {
    bool prev_lc = __VM->lib_clean;
    __VM->lib_clean = (lambda->attrs & RAY_FN_LIB_CLEAN) != 0;
    if (LAMBDA_CLOSURE(lambda)) ray_compile(lambda);
    else definition_compile(lambda);
    __VM->lib_clean = prev_lc;
}

/* `closure` (a captures dict, consumed) with only the keys `body` (a lambda's
 * statements) can reach, and *caprows, its row flags in key order, cut to
 * match.  NULL when none is left; `closure` itself when every key is
 * reachable, or when the walk cannot tell (eval or resolve in the body, a
 * body too deep or too large). */
/* The symbols a literal's body mentions, kept per literal (its body
 * nodes, held) while the symbol table's epoch stands, so a
 * closure made again from the same text does not walk it again.  A small
 * direct-mapped table; a literal past CLOSURE_PRUNE_MAX_BODY statements or
 * RAY_CLOSURE_TMPL_MAX_BYTES of text is walked each time. */
enum { CLOSURE_PRUNE_SLOTS = 32, CLOSURE_PRUNE_MAX_BODY = 8 };
typedef struct {
    ray_t*   body[CLOSURE_PRUNE_MAX_BODY];
    int64_t  nbody;
    ray_t*   mentioned;
    ray_t*   heads;      /* the names it calls (I64), or NULL for none */
    bool     dynamic;
    uint64_t epoch;
} closure_prune_memo_t;
static _Thread_local closure_prune_memo_t g_closure_prune[CLOSURE_PRUNE_SLOTS];
static _Thread_local bool g_closure_prune_made;   /* an entry since the last sweep */

/* Release an entry of this runtime; one of a runtime since destroyed is
 * forgotten, its objects gone with that runtime's heap. */
static void closure_prune_memo_drop(closure_prune_memo_t* e) {
    if (e->mentioned && e->epoch == ray_sym_epoch()) {
        for (int64_t i = 0; i < e->nbody; i++) if (e->body[i]) ray_release(e->body[i]);
        ray_release(e->mentioned);
        if (e->heads) ray_release(e->heads);
    }
    memset(e, 0, sizeof *e);
}
static void closure_prune_reset(void) {
    for (int i = 0; i < CLOSURE_PRUNE_SLOTS; i++) closure_prune_memo_drop(&g_closure_prune[i]);
    g_closure_prune_made = false;
}
/* A top-level request has ended: an entry whose literal only the memo
 * holds now can never be hit again, and would pin that request's text. */
static void closure_prune_sweep(void) {
    if (!g_closure_prune_made) return;
    g_closure_prune_made = false;
    for (int i = 0; i < CLOSURE_PRUNE_SLOTS; i++) {
        closure_prune_memo_t* e = &g_closure_prune[i];
        if (!e->mentioned) continue;
        if (e->epoch != ray_sym_epoch() || ray_atomic_load(&e->body[0]->rc) <= 1) closure_prune_memo_drop(e);
    }
}

/* The mentioned symbols of the literal whose statements are `body`, and in
 * *heads the names it calls (NULL for none), both borrowed from the memo
 * (*owned false) or owned by the caller (*owned true); NULL when the walk
 * fails. */
static ray_t* closure_prune_mentioned(ray_t* body, bool* dynamic, ray_t** heads, bool* owned) {
    *owned = false;
    *heads = NULL;
    ray_t** bn = (ray_t**)ray_data(body);
    uint64_t epoch = ray_sym_epoch();
    bool keep = body->len >= 1 && body->len <= CLOSURE_PRUNE_MAX_BODY;
    closure_prune_memo_t* e = keep ? &g_closure_prune[((uintptr_t)bn[0] >> 4) % CLOSURE_PRUNE_SLOTS] : NULL;
    if (e && e->mentioned && e->epoch == epoch && e->nbody == body->len) {
        bool same = true;
        for (int64_t k = 0; k < body->len && same; k++) same = e->body[k] == bn[k];
        if (same) { *dynamic = e->dynamic; *heads = e->heads; return e->mentioned; }
    }
    int64_t weight = 0;
    ray_t* raw = NULL;
    ray_t* m = ray_closure_mentioned_heads(body, dynamic, &weight, &raw);
    if (!m) return NULL;
    if (raw) {
        *heads = closure_heads_table(raw);
        ray_release(raw);
        if (!*heads) { ray_release(m); return NULL; }
    }
    if (!e || weight > RAY_CLOSURE_TMPL_MAX_BYTES) { *owned = true; return m; }
    closure_prune_memo_drop(e);
    for (int64_t k = 0; k < body->len; k++) { ray_retain(bn[k]); e->body[k] = bn[k]; }
    e->nbody = body->len;
    e->mentioned = m;
    e->heads = *heads;
    e->dynamic = *dynamic;
    e->epoch = epoch;
    g_closure_prune_made = true;
    return m;
}

/* Is `id` one of the parameters `params` (a SYM vector or a list of
 * symbols) names? */
static bool params_name(ray_t* params, int64_t id) {
    if (!params) return false;
    if (params->type == RAY_SYM) {
        for (int64_t i = 0; i < params->len; i++)
            if (ray_read_sym(ray_data(params), i, RAY_SYM, params->attrs) == id) return true;
    } else if (params->type == RAY_LIST) {
        ray_t** pe = (ray_t**)ray_data(params);
        for (int64_t i = 0; i < params->len; i++)
            if (pe[i] && pe[i]->type == -RAY_SYM && pe[i]->i64 == id) return true;
    }
    return false;
}

/* Does a name the body calls (`heads`, a closure_heads_table), other
 * than its own parameters, hold eval or resolve now, as the closure
 * capturing `keys` / `vals` (the locals it can see) is made (#2785)? */
static bool closure_calls_reader(ray_t* keys, ray_t* vals, ray_t* heads, ray_t* params) {
    const int64_t* hs = (const int64_t*)ray_data(heads);
    ray_t** vs = (ray_t**)ray_data(vals);
    /* the captures' keys are W64 (ray_env_capture_locals_rows) */
    const int64_t* ks = (keys->attrs & RAY_SYM_W_MASK) == RAY_SYM_W64 ? (const int64_t*)ray_data(keys) : NULL;
    int64_t now = (int64_t)atomic_load_explicit(&g_builtin_epoch, memory_order_acquire);
    bool stable = __atomic_load_n(&hs[0], __ATOMIC_RELAXED) == now;
    for (int64_t i = 2; i + 2 < heads->len; i += 3) {
        int64_t h = hs[i + 1], fl = hs[i + 2];
        int64_t base = h;
        const int64_t* segs = NULL;
        if ((fl & RAY_CLO_HEAD_DOTTED) && ray_sym_segs(h, &segs) > 1) base = segs[0];
        ray_t* local = NULL;
        for (int64_t k = keys->len - 1; k >= 0 && !local; k--)
            if ((ks ? ks[k] : ray_read_sym(ray_data(keys), k, RAY_SYM, keys->attrs)) == base) local = vs[k];
        if (closure_head_reads_names(local, h, fl, stable) && !params_name(params, h)) return true;
    }
    if (!stable) closure_heads_restamp(heads, now);
    return false;
}

/* *capall is set when the closure keeps every capture because a name its
 * body calls holds eval or resolve as it is made (#2785). */
static ray_t* closure_prune_unread(ray_t* closure, ray_t** caprows, ray_t* body, ray_t* params, bool* capall) {
    ray_t* keys = ray_dict_keys(closure);
    ray_t* vals = ray_dict_vals(closure);
    if (!keys || keys->type != RAY_SYM || !vals || vals->type != RAY_LIST || keys->len != vals->len) return closure;
    bool dynamic = false, owned = false;
    ray_t* heads = NULL;
    ray_t* m = closure_prune_mentioned(body, &dynamic, &heads, &owned);
    if (!m) return closure;
    if (!dynamic && heads && closure_calls_reader(keys, vals, heads, params)) *capall = true;
    if (owned && heads) ray_release(heads);
    if (dynamic || *capall) { if (owned) ray_release(m); return closure; }
    const int64_t* ms = (const int64_t*)ray_data(m);
    int64_t n = keys->len, kept = 0, nm = m->len;
    uint8_t keep[256];
    if (n > (int64_t)sizeof keep) { if (owned) ray_release(m); return closure; }
    /* the captures' keys are W64 (ray_env_capture_locals_rows) */
    const int64_t* ks = (keys->attrs & RAY_SYM_W_MASK) == RAY_SYM_W64 ? (const int64_t*)ray_data(keys) : NULL;
    for (int64_t i = 0; i < n; i++) {
        int64_t id = ks ? ks[i] : ray_read_sym(ray_data(keys), i, RAY_SYM, keys->attrs);
        uint8_t k = 0;
        for (int64_t j = 0; j < nm; j++) k |= ms[j] == id;
        keep[i] = k;
        kept += k;
    }
    if (owned) ray_release(m);
    if (kept == n) return closure;
    ray_t* fl = *caprows;
    if (fl && (fl->type != RAY_U8 || fl->len != n)) return closure;
    ray_t* nk = kept ? ray_sym_vec_new(RAY_SYM_W64, kept) : NULL;
    ray_t* nv = kept ? ray_list_new((int32_t)kept) : NULL;
    ray_t* nf = kept && fl ? ray_vec_new(RAY_U8, kept) : NULL;
    if (kept && (!nk || RAY_IS_ERR(nk) || !nv || RAY_IS_ERR(nv) || (fl && (!nf || RAY_IS_ERR(nf))))) {
        if (nk && !RAY_IS_ERR(nk)) ray_release(nk); else if (nk) ray_error_free(nk);
        if (nv && !RAY_IS_ERR(nv)) ray_release(nv); else if (nv) ray_error_free(nv);
        if (nf && !RAY_IS_ERR(nf)) ray_release(nf); else if (nf) ray_error_free(nf);
        return closure;   /* out of memory: every capture, as before */
    }
    if (nk) nk->len = 0;
    if (nf) nf->len = 0;
    bool any_flag = false;
    for (int64_t i = 0; i < n && kept; i++) {
        if (!keep[i]) continue;
        ((int64_t*)ray_data(nk))[nk->len++] = ray_read_sym(ray_data(keys), i, RAY_SYM, keys->attrs);
        nv = ray_list_append(nv, ((ray_t**)ray_data(vals))[i]);
        if (!nv || RAY_IS_ERR(nv)) {
            ray_release(nk); if (nf) ray_release(nf);
            if (nv) ray_error_free(nv);
            return closure;
        }
        if (nf) { uint8_t r = ((uint8_t*)ray_data(fl))[i]; ((uint8_t*)ray_data(nf))[nf->len++] = r; any_flag |= r != 0; }
    }
    ray_t* out = kept ? ray_dict_new(nk, nv) : NULL;   /* consumes both */
    if (kept && (!out || RAY_IS_ERR(out))) { if (nf) ray_release(nf); return closure; }
    ray_release(closure);
    if (fl) { ray_release(fl); *caprows = any_flag ? nf : NULL; if (nf && !any_flag) ray_release(nf); }
    return out;
}

ray_t* ray_fn(ray_t** args, int64_t n) {
    if (n < 2) return ray_error("domain", "fn: expected at least 2 args (params body), got %lld", (long long)n);
    /* args[0] = param vector (list of name symbols), args[1..n-1] = body exprs */
    ray_t* params_list = args[0];

    /* Reject lambda parameters named under the reserved `.` namespace.
     * Even though the bytecode VM resolves them to slot indices rather
     * than env entries, a user-defined fn with `.sys.gc` as a parameter
     * would silently override the builtin inside the body via the
     * compile-time name→slot map — that counts as shadowing and is
     * disallowed for the same reason `(let .sys.gc ...)` is.  Lambda
     * param lists are SYM *vectors* (not RAY_LISTs): `[a b c]` of all
     * syms is stored as a flat i64 sym-id array. */
    if (params_list) {
        int64_t nparams = ray_len(params_list);
        if (params_list->type == RAY_SYM) {
            /* name-ids: stays global — param lists are parser-built
             * runtime SYM vecs of BINDING names, not data cells. */
            int64_t* ids = (int64_t*)ray_data(params_list);
            for (int64_t i = 0; i < nparams; i++)
                if (ray_sym_is_reserved(ids[i]))
                    return ray_error("reserve",
                        "lambda parameter '%s' is in the reserved namespace",
                        ray_str_ptr(ray_sym_str(ids[i])));
        } else if (params_list->type == RAY_LIST) {
            ray_t** pelems = (ray_t**)ray_data(params_list);
            for (int64_t i = 0; i < nparams; i++) {
                ray_t* p = pelems[i];
                if (p && p->type == -RAY_SYM && ray_sym_is_reserved(p->i64))
                    return ray_error("reserve",
                        "lambda parameter '%s' is in the reserved namespace",
                        ray_str_ptr(ray_sym_str(p->i64)));
            }
        }
    }

    /* A body that reads names given at run time (eval, resolve, a computed
     * mutator target) captures every local: a narrow window binds them all
     * first (#2757) */
    if (RAY_UNLIKELY(ray_env_narrow_window_open())) {
        bool dyn = false;
        for (int64_t i = 1; i < n && !dyn; i++) {
            int64_t weight = 0;
            ray_t* m = ray_closure_mentioned_syms(args[i], &dyn, &weight);
            if (!m) dyn = true; else ray_release(m);
        }
        if (dyn) ray_env_widen_windows();
    }
    ray_t* caprows = NULL;
    uint32_t capq = 0;
    ray_t* source = RAY_UNLIKELY(g_active_query_table != NULL) ? ray_query_do_literal(args, n) : NULL;
    if (source && RAY_IS_ERR(source)) return source;
    if (source) args = (ray_t**)ray_data(source) + 1;
    ray_t* closure = ray_env_capture_locals_rows(&caprows, &capq, args + 1, n - 1);
    if (source) ray_env_pop_scope();
    if (closure && RAY_IS_ERR(closure)) return closure;
    /* The query frame's serial marks query text. The original stays
     * interpreted for query literal rules. An iterator may compile a
     * private copy of a body independent of those rules (#3418). */
    if (!capq) capq = ray_env_query_serial();
    /* it captures every local it can see, those a narrow window has not
     * bound included, as a window binding them all gave it (#2757) */
    if (capq && RAY_UNLIKELY(ray_env_narrow_window_open())) {
        closure = ray_env_capture_narrow(closure, &caprows);
        if (closure && RAY_IS_ERR(closure)) { if (caprows) ray_release(caprows); return closure; }
    }

    /* Create lambda object (layout in eval.h): params, body, bytecode,
     * constants, n_locals, nfo, dbg, closure, capture row flags, query. */
    ray_t* lambda = ray_alloc(LAMBDA_SLOTS * sizeof(ray_t*));
    if (!lambda) { ray_release(closure); if (caprows) ray_release(caprows); return ray_error("oom", NULL); }
    lambda->type = RAY_LAMBDA;
    lambda->attrs = (__VM && __VM->lib_clean) ? RAY_FN_LIB_CLEAN : 0;
    lambda->len = 0;
    memset(ray_data(lambda), 0, LAMBDA_SLOTS * sizeof(ray_t*));
    LAMBDA_CAPROWS(lambda) = caprows;   /* owned */
    LAMBDA_CAPQ(lambda) = capq;

    /* Store params list */
    ray_retain(params_list);
    LAMBDA_PARAMS(lambda) = params_list;

    /* Build body list: wrap body expressions in a RAY_LIST */
    int64_t body_count = n - 1;
    ray_t* body = ray_alloc(body_count * sizeof(ray_t*));
    if (!body) {
        ray_release(lambda);
        ray_release(closure);
        return ray_error("oom", NULL);
    }
    body->type = RAY_LIST;
    body->len = body_count;
    ray_t** body_elems = (ray_t**)ray_data(body);
    for (int64_t i = 0; i < body_count; i++) {
        ray_retain(args[i + 1]);
        body_elems[i] = args[i + 1];
    }
    LAMBDA_BODY(lambda) = body;

    /* Clear compiled slots */
    LAMBDA_BC(lambda) = NULL;
    LAMBDA_CONSTS(lambda) = NULL;
    LAMBDA_NLOCALS(lambda) = 0;

    /* Attach source location info from current eval context */
    if (__VM->nfo) {
        LAMBDA_NFO(lambda) = __VM->nfo;
        ray_retain(__VM->nfo);
    } else {
        LAMBDA_NFO(lambda) = NULL;
    }
    LAMBDA_DBG(lambda) = NULL;
    /* Only the captures the body can reach, as a compiled template captures
     * (compile_fn_template_at): a local the body never names, with no eval
     * or resolve in it, is no capture, and a lambda that reaches none is no
     * closure, as the same literal compiled is (#2750).  A lambda made in
     * a query is query text, read by the query's rules: as it was. */
    bool capall = false;
    if (closure && !capq) closure = closure_prune_unread(closure, &LAMBDA_CAPROWS(lambda), body, params_list, &capall);
    if (capall) lambda->attrs |= RAY_FN_CAPALL;
    LAMBDA_CLOSURE(lambda) = closure;
    if (closure) ray_closure_note();
    else if (!capq) ray_closure_note_text(body);

    /* Share the literal's compiled template unless the lambda is query text
     * or has a closure the compiler cannot bind (the compiler's own gate). */
    if (!capq && ray_closure_shape_ok(closure))
        closure_share_template(lambda);

    return lambda;
}

/* OP_MKCLOSURE's choice, *tmpl a LIST [template, every name, every slot,
 * heads, template binding every local] (compile_fn_template_at), *names
 * and *slots the closure's own captures, `locals` the frame's n_locals
 * slots.  *tmpl becomes the
 * template, borrowed from the choice the caller still holds, and when a
 * head holds eval or resolve now (its local, else its global), *names and
 * *slots every local's, and true is returned.  The names and slots popped
 * are the caller's, as are those put in their place. */
static __attribute__((noinline, cold)) bool vm_mkclosure_pick(ray_t** tmpl, ray_t** names, ray_t** slots,
                                                             ray_t** locals, int32_t n_locals) {
    ray_t* pick = *tmpl;
    if (pick->len != 5) return false;   /* refused by the caller's check */
    ray_t** pe = (ray_t**)ray_data(pick);
    ray_t* heads = pe[3];
    bool reads = false;
    if (heads && heads->type == RAY_I64 && heads->len >= 2) {
        int64_t* hs = (int64_t*)ray_data(heads);
        int64_t now = (int64_t)atomic_load_explicit(&g_builtin_epoch, memory_order_acquire);
        bool stable = __atomic_load_n(&hs[0], __ATOMIC_RELAXED) == now;
        /* every head a global builtin that stays one: nothing to look at */
        for (int64_t i = 2; i + 2 < heads->len && !reads && !(stable && hs[1] == 0); i += 3) {
            int64_t at = hs[i];
            if (stable && at < 0 && hs[i + 2] == RAY_CLO_HEAD_STABLE) continue;
            ray_t* local = at >= 0 && at < n_locals ? locals[at] : NULL;
            if (local && ray_is_lazy(local)) local = NULL;   /* data, never a function */
            reads = closure_head_reads_names(local, hs[i + 1], hs[i + 2], stable);
        }
        if (!stable && !reads) closure_heads_restamp(heads, now);
    }
    ray_t* t = pe[0];
    if (reads && pe[1] && pe[2]) {
        ray_retain(pe[1]); ray_retain(pe[2]);
        ray_release(*names); ray_release(*slots);
        *names = pe[1]; *slots = pe[2];
    }
    *tmpl = t;
    return reads && t;
}

/* A closure OP_MKCLOSURE made keeping every local (vm_mkclosure_pick)
 * from the choice `pick`: born compiled, binding every local, sharing the
 * template the choice keeps for that, compiled by the first such closure
 * (on any thread: one is kept, as for a lazily compiled lambda).  When it
 * does not compile, the closure compiles as one the tree walker makes. */
static __attribute__((noinline, cold)) void vm_mkclosure_compile(ray_t* lam, ray_t* pick) {
    ray_t** pe = (ray_t**)ray_data(pick);
    ray_t* all = __atomic_load_n(&pe[4], __ATOMIC_ACQUIRE);
    if (!all && pe[1] && pe[1]->type == RAY_SYM) {
        ray_t* t = ray_alloc(LAMBDA_SLOTS * sizeof(ray_t*));
        if (t && !RAY_IS_ERR(t)) {
            t->type = RAY_LAMBDA;
            t->attrs = lam->attrs & RAY_FN_LIB_CLEAN;
            t->len = 0;
            memset(ray_data(t), 0, LAMBDA_SLOTS * sizeof(ray_t*));
            ray_retain(LAMBDA_PARAMS(lam)); LAMBDA_PARAMS(t) = LAMBDA_PARAMS(lam);
            ray_retain(LAMBDA_BODY(lam));   LAMBDA_BODY(t)   = LAMBDA_BODY(lam);
            if (LAMBDA_NFO(lam)) { ray_retain(LAMBDA_NFO(lam)); LAMBDA_NFO(t) = LAMBDA_NFO(lam); }
            bool prev_lc = __VM->lib_clean;
            __VM->lib_clean = (lam->attrs & RAY_FN_LIB_CLEAN) != 0;
            bool ok = ray_compile_with_captures(t, pe[1]->len ? pe[1] : NULL, true);
            __VM->lib_clean = prev_lc;
            if (ok) {
                ray_t* none = NULL;
                if (__atomic_compare_exchange_n(&pe[4], &none, t, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) all = t;
                else { ray_release(t); all = none; }
            } else {
                ray_release(t);
            }
        } else if (t) {
            ray_error_free(t);
        }
    }
    if (all) {
        if (LAMBDA_BC(all))     { ray_retain(LAMBDA_BC(all));     LAMBDA_BC(lam)     = LAMBDA_BC(all); }
        if (LAMBDA_CONSTS(all)) { ray_retain(LAMBDA_CONSTS(all)); LAMBDA_CONSTS(lam) = LAMBDA_CONSTS(all); }
        if (LAMBDA_DBG(all))    { ray_retain(LAMBDA_DBG(all));    LAMBDA_DBG(lam)    = LAMBDA_DBG(all); }
        LAMBDA_NLOCALS(lam) = LAMBDA_NLOCALS(all);
        lam->attrs |= RAY_FN_COMPILED;
        return;
    }
    if (ray_closure_shape_ok(LAMBDA_CLOSURE(lam))) closure_share_template(lam);
    if (!LAMBDA_IS_COMPILED(lam) && LAMBDA_NLOCALS(lam) != -1) ray_compile(lam);
}

/* A frame element that failed to allocate is left out (NULL), and its
 * error object freed: frames are released as ordinary lists, and a release
 * does not free an error object. */
static ray_t* frame_elem(ray_t* v) {
    if (v && RAY_IS_ERR(v)) { ray_error_free(v); return NULL; }
    return v;
}

/* Build a [span_i64, filename, fn_name, source] frame from a resolved span
 * and append it to __VM->trace.  Shared by the bytecode and eval paths, and
 * by the parser (ray_error_frame_add), which names its frame and adds the
 * failing byte's offset as a fifth element (see ray_error_frame_add).
 * Best effort: a frame that cannot be built is dropped.  The error being
 * traced owns its kind and message, which nothing here can change; the
 * thread's usage hint, which an allocation failure here would clear, is
 * put back. */
static void append_error_frame_named(ray_t* nfo, ray_span_t span, const char* name,
                                     int64_t offset) {
    if (span.id == 0 || !__VM) return;

    const char* saved_usage = ray_error_usage();

    int64_t n = offset >= 0 ? 5 : 4;
    ray_t* frame = ray_alloc((size_t)n * sizeof(ray_t*));
    if (!frame || RAY_IS_ERR(frame)) goto restore;
    frame->type = RAY_LIST;
    frame->len = n;
    ray_t** fe = (ray_t**)ray_data(frame);

    fe[0] = frame_elem(ray_i64(span.id));
    if (nfo && NFO_FILENAME(nfo)) {
        fe[1] = NFO_FILENAME(nfo);
        ray_retain(fe[1]);
    } else {
        fe[1] = frame_elem(ray_str("<unknown>", 9));
    }
    fe[2] = name ? frame_elem(ray_str(name, strlen(name))) : NULL;
    if (nfo && NFO_SOURCE(nfo)) {
        fe[3] = NFO_SOURCE(nfo);
        ray_retain(fe[3]);
    } else {
        fe[3] = frame_elem(ray_str("", 0));
    }
    if (n == 5) fe[4] = frame_elem(ray_i64(offset));
    if (!fe[0]) { ray_release(frame); goto restore; }

    if (!__VM->trace) {
        __VM->trace = ray_alloc(sizeof(ray_t*));
        if (!__VM->trace || RAY_IS_ERR(__VM->trace)) {
            __VM->trace = NULL;
            ray_release(frame);
            goto restore;
        }
        __VM->trace->type = RAY_LIST;
        __VM->trace->len = 1;
        ((ray_t**)ray_data(__VM->trace))[0] = frame;
    } else {
        /* The trace is the VM's own (never shared), so a failed append
         * leaves it as it was. */
        ray_t* t = ray_list_append(__VM->trace, frame);
        if (t && !RAY_IS_ERR(t)) __VM->trace = t;
        else ray_error_free(t);
        ray_release(frame);
    }

restore:
    ray_error_usage_set(saved_usage);
}

static void append_error_frame(ray_t* nfo, ray_span_t span) {
    append_error_frame_named(nfo, span, NULL, -1);
}

void ray_error_frame_add(ray_t* nfo, ray_span_t span, const char* name, int64_t offset) {
    append_error_frame_named(nfo, span, name, offset);
}

/* Build a single error trace frame from a lambda's debug/nfo info at the given
 * bytecode IP. */
static void add_error_frame(ray_t* fn, int32_t ip) {
    if (!fn || fn->type != RAY_LAMBDA) return;
    ray_t* dbg = LAMBDA_DBG(fn);
    ray_t* nfo = LAMBDA_NFO(fn);
    if (!dbg && !nfo) return;

    ray_span_t span = {0};
    if (dbg) span = ray_bc_dbg_get(dbg, ip);
    append_error_frame(nfo, span);
}

/* Add error frame from eval context (nfo + AST node) for call-site errors. */
static void add_eval_error_frame(ray_t* nfo, ray_t* node) {
    if (!nfo || !node) return;
    append_error_frame(nfo, ray_nfo_get(nfo, node));
}

/* Execute compiled bytecode for a lambda. */
static ray_t* vm_exec(ray_t* lambda, ray_t** call_args, int64_t argc);
static ray_t* vm_exec_counted(ray_t* lambda, ray_t** call_args, int64_t argc,
                              uint64_t row_args, uint8_t* out_rows);
static ray_t* vm_exec_rows(ray_t* lambda, ray_t** call_args, int64_t argc,
                           uint64_t row_args, uint8_t* out_rows);


/* Inside a helper called from a query (a call frame above the query's
 * frames).  Literal symbols keep bytecode's meaning in a helper called by
 * name; a lambda written inline in the query is query text and follows the
 * column rule. */
bool ray_eval_query_helper_active(void) {
    return ray_env_in_query_helper(NULL);
}

bool ray_eval_query_helper_literals(void) {
    bool named = false;
    return ray_env_in_query_helper(&named) && named;
}

/* Ordinary calls use bytecode; query fallback interprets the retained AST
 * so concat can distinguish column parameters from bound collections. */
/* Whether a call should compile the lambda first.  A lambda made inside a
 * query (LAMBDA_CAPQ set and no bytecode) is query text and keeps the
 * query's literal rule on the tree walker, so it never compiles; a closure
 * made by compiled code (OP_MKCLOSURE) is born compiled, sharing its
 * literal's bytecode.  Everything else compiles on its first call. */
static inline bool lambda_wants_compile(ray_t* lambda) {
    /* NLOCALS -1 marks a body that did not compile: it stays on the tree
     * walker without another attempt per call. */
    return !LAMBDA_IS_COMPILED(lambda) && !LAMBDA_CAPQ(lambda) && LAMBDA_NLOCALS(lambda) != -1;
}

static ray_t* call_lambda_body(ray_t* lambda, ray_t** call_args, int64_t argc,
                               bool query, uint64_t row_args, const uint8_t* marks, bool named,
                               int8_t* out_rows);

static ray_t* call_lambda_impl(ray_t* lambda, ray_t** call_args, int64_t argc,
                               bool query, uint64_t row_args, const uint8_t* marks, bool named,
                               int8_t* out_rows) {
    bool prev_lib_clean = __VM->lib_clean;
    __VM->lib_clean = (lambda->attrs & RAY_FN_LIB_CLEAN) != 0;
    ray_t* result = call_lambda_body(lambda, call_args, argc, query, row_args, marks, named, out_rows);
    __VM->lib_clean = prev_lib_clean;
    return result;
}

static ray_t* call_lambda_body(ray_t* lambda, ray_t** call_args, int64_t argc,
                               bool query, uint64_t row_args, const uint8_t* marks, bool named,
                               int8_t* out_rows) {
    if (out_rows) *out_rows = -1;
    if (RAY_UNLIKELY(lambda_lifts(lambda)) && lift_permitted(lambda)) {
        /* Isolated as well as lifted: the body sees its arguments, its
         * captures and the globals, as it would called at the top level.
         * The caller's locals, eval windows and query stay hidden, so a
         * restricted caller cannot rebind a name the body reads. */
        ray_query_state_t query_state;
        ray_query_suspend(&query_state);
        int32_t scope_base = ray_env_isolate_begin();
        bool restricted = __VM->restricted;
        __VM->restricted = false;
        ray_t* result = call_lambda_impl(lambda, call_args, argc, false, 0, NULL, false, NULL);
        __VM->restricted = restricted;
        ray_env_isolate_end(scope_base);
        ray_query_resume(&query_state);
        return result;
    }
    /* A lambda called inside a named helper's body is that body's text. */
    if (query && !named) named = ray_eval_query_helper_literals();
    /* Lazy compilation (see lambda_wants_compile); a closure's captures
     * become locals of its body (OP_BINDCAPS). */
    if (lambda_wants_compile(lambda))
        lambda_compile(lambda);
    /* The VM carries row bits but cannot distinguish a selected if cell.
     * Keep row arguments and captures on the tree walker during grouped row
     * fallback.  Collection callbacks (map) receive ordinary cells without
     * row bits. */
    bool walk = query && (row_args || marks || LAMBDA_CAPROWS(lambda)) && ray_update_group_row_active();
    if (LAMBDA_IS_COMPILED(lambda) && !walk) {
        if (!query) {
            ray_t* result = vm_exec(lambda, call_args, argc);
            eval_marks_clear();
            return result;
        }
        /* Row provenance rides on the VM stack.  The call frame hides the
         * query's aliases and locals; source columns stay visible through
         * its table, then the globals, as in a body the planner inlines. */
        if (ray_env_push_call_scope(ray_query_helper_table(), named) != RAY_OK)
            return ray_env_scope_limit();
        uint8_t result_rows = 0;
        ray_t* result = vm_exec_counted(lambda, call_args, argc, row_args, &result_rows);
        ray_env_pop_scope();
        eval_marks_clear();
        if (out_rows) *out_rows = vrows_to(result_rows);
        return result;
    }

    /* Fallback: tree-walking interpreter */
    ray_t* params_list = LAMBDA_PARAMS(lambda);
    ray_t* body = LAMBDA_BODY(lambda);

    int64_t param_count = ray_len(params_list);

    if (argc != param_count)
        return ray_error("arity", "expected %" PRId64 " args, got %" PRId64, param_count, argc);

    bool has_closure = LAMBDA_CLOSURE(lambda) != NULL;
    /* A query helper's call frame caches source columns on demand, above
     * its table_from.  It sits below the frame that binds self, the
     * parameters and the body's lets, so none of those is ever taken for
     * a column: the captures' frame for a closure, an empty call frame
     * otherwise, as a compiled helper keeps its locals in VM slots. */
    bool call_frame = has_closure || query;
    ray_err_t captured = has_closure ? ray_env_push_capture(LAMBDA_CLOSURE(lambda), LAMBDA_CAPROWS(lambda),
                                                          LAMBDA_CAPQ(lambda)) : RAY_OK;
    if (captured != RAY_OK)
        return captured == RAY_ERR_LIMIT ? ray_env_scope_limit() : ray_error("oom", NULL);
    if (query && has_closure) ray_env_mark_call_scope(ray_query_helper_table(), named);
    if (query && !has_closure &&
        ray_env_push_call_scope(ray_query_helper_table(), named) != RAY_OK)
        return ray_env_scope_limit();
    if (ray_env_push_scope() != RAY_OK) {
        if (call_frame) ray_env_pop_scope();
        return ray_env_scope_limit();
    }
    /* Closures made inside the body capture down to this call's frames
     * (its captures or columns, and its parameters), never the caller's
     * locals. */
    ray_env_mark_lexical_scope(call_frame ? 1 : 0);

    /* Bind 'self' to the current lambda for recursion */
    if (g_call_self_sym < 0) g_call_self_sym = ray_sym_intern("self", 4);
    ray_env_set_local(g_call_self_sym, lambda);

    int64_t* param_ids = (int64_t*)ray_data(params_list);
    for (int64_t i = 0; i < param_count && i < argc; i++) {
        ray_t* arg = call_args[i];
        if (arg && ray_is_lazy(arg)) {
            /* A lazy handle is single-use: bind the concrete value, as the
             * bytecode VM does when it loads a lazy parameter. */
            ray_retain(arg);
            arg = ray_lazy_materialize(arg);
            if (!arg || RAY_IS_ERR(arg)) {
                ray_env_pop_scope();
                if (call_frame) ray_env_pop_scope();
                return arg ? arg : ray_error("type", "lambda: a lazy argument answered no value");
            }
        }
        /* Parameters carry the arguments' row provenance into the body. */
        uint8_t rows = query && i < 64 ? (uint8_t)((row_args >> i) & 1) : 0;
        if (query && marks && i < 64) rows |= marks[i];
        (void)ray_env_set_local_rows(param_ids[i], arg, rows);
        if (arg != call_args[i]) ray_release(arg);
    }

    int64_t body_count = ray_len(body);
    ray_t** body_exprs = (ray_t**)ray_data(body);
    ray_t* result = NULL;
    /* a query lambda's body: a vector `if` in its frame binds as compiled
     * (g_tw_body) */
    ray_t* tw_body = g_tw_body;
    int32_t tw_depth = g_tw_depth, tw_dos = g_tw_dos;
    bool tw = LAMBDA_CAPQ(lambda) && body->type == RAY_LIST;
    g_tw_body = tw ? body : NULL;
    g_tw_depth = tw ? ray_env_scope_depth() : -1;
    g_tw_dos = 0;
    __VM->lambda_depth++;
    for (int64_t i = 0; i < body_count; i++) {
        if (result) ray_release(result);
        result = ray_eval(body_exprs[i]);
        if (RAY_IS_ERR(result)) {
            if (is_return_marker(result)) {
                /* (return x) somewhere in this statement: the body ends here
                 * with x, as it does when compiled. */
                result = ray_take_return(result);
                g_eval_rows = -1;
                break;
            }
            g_tw_body = tw_body;
            g_tw_depth = tw_depth;
            g_tw_dos = tw_dos;
            __VM->lambda_depth--;
            ray_env_pop_scope();
            if (call_frame) ray_env_pop_scope();
            return result;
        }
    }
    g_tw_body = tw_body;
    g_tw_depth = tw_depth;
    g_tw_dos = tw_dos;
    __VM->lambda_depth--;
    if (out_rows) *out_rows = g_eval_rows;   /* the body's last value's provenance */

    ray_env_pop_scope();
    if (call_frame) ray_env_pop_scope();
    return result;
}

/* Compile `lambda` now if its first call would (lambda_wants_compile):
 * pmap does so on the calling thread before workers call it, so no two
 * threads compile one lambda. */
void ray_lambda_ready(ray_t* lambda) {
    if (lambda && lambda->type == RAY_LAMBDA && lambda_wants_compile(lambda)) lambda_compile(lambda);
}

/* Does `e`, a lambda body, name nothing but the lambda's parameters (as
 * data, never called) and global unary or binary builtins that are neither
 * special forms nor restricted nor eval?  Such a body reads no column, calls
 * no function it was given and reaches no name at run time, so it needs no
 * query call frame.  Anything else (a let, an if, a variadic or higher-order
 * builtin, a helper, an unbound name, a quoted form) may. */
static bool lambda_body_plain(ray_t* e, ray_t* params, int depth) {
    if (!e) return true;
    if (depth > 64) return false;
    if (e->type == -RAY_SYM) {
        if (e->attrs & ATTR_QUOTED) return true;   /* in a helper, the symbol itself */
        for (int64_t i = 0; i < ray_len(params); i++)
            if (((int64_t*)ray_data(params))[i] == e->i64) return true;
        ray_t* g = ray_env_get_global(e->i64);
        if (!g || (g->type != RAY_UNARY && g->type != RAY_BINARY)) return false;
        if (g->attrs & (RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED)) return false;
        return !(g->type == RAY_UNARY && (ray_unary_fn)(uintptr_t)g->i64 == ray_eval_builtin_fn);
    }
    if (e->type == RAY_LIST) {
        if (e->attrs & ATTR_QUOTED) return false;
        ray_t** el = (ray_t**)ray_data(e);
        if (ray_len(e) > 0 && el[0] && el[0]->type == -RAY_SYM && !(el[0]->attrs & ATTR_QUOTED))
            for (int64_t i = 0; i < ray_len(params); i++)
                if (((int64_t*)ray_data(params))[i] == el[0]->i64) return false;   /* a parameter called */
        for (int64_t i = 0; i < ray_len(e); i++)
            if (!lambda_body_plain(el[i], params, depth + 1)) return false;
        return true;
    }
    if (e->type < 0) return true;                    /* a non-symbol atom */
    return ray_is_vec(e) && e->type != RAY_LIST;      /* a literal vector */
}

/* Does `e` name a column of `tbl` (a builtin's name may be one: date,
 * count, first)?  A source column shadows the builtin in a helper. */
static bool lambda_body_names_col(ray_t* e, ray_t* tbl, int depth) {
    if (!e || depth > 64) return depth > 64;
    if (e->type == -RAY_SYM) {
        if (e->attrs & ATTR_QUOTED) return false;
        for (int64_t i = 0, n = ray_table_ncols(tbl); i < n; i++)
            if (ray_table_col_name(tbl, i) == e->i64) return true;
        return false;
    }
    if (e->type == RAY_LIST)
        for (int64_t i = 0; i < ray_len(e); i++)
            if (lambda_body_names_col(((ray_t**)ray_data(e))[i], tbl, depth + 1)) return true;
    return false;
}

/* Can a call of the closure-free `lambda` inside the query on `tbl` skip
 * the query's call frame: its body names only parameters and first-order
 * builtins (lambda_body_plain, cached for the current global epoch, since
 * a global rebound may change the answer), none of them a column of `tbl`
 * (cached for the last table checked)? */
static inline uint32_t lambda_query_epoch(void) {
    return (uint32_t)atomic_load_explicit(&g_global_epoch, memory_order_relaxed) & 0x3fffffffu;
}
static inline uint32_t lambda_query_tag(const ray_t* tbl) {
    return ((uint32_t)((uintptr_t)tbl >> 4) << 2) | 2u;
}
static __attribute__((noinline)) bool lambda_query_plain(ray_t* lambda, ray_t* tbl) {
    if (LAMBDA_CLOSURE(lambda) || !tbl || tbl->type != RAY_TABLE) return false;
    uint32_t ge = lambda_query_epoch();
    uint32_t c = LAMBDA_QPLAIN(lambda);
    if (!(c & 2u) || (c >> 2) != ge) {
        bool plain = LAMBDA_PARAMS(lambda) && LAMBDA_PARAMS(lambda)->type == RAY_SYM &&
                     lambda_body_plain(LAMBDA_BODY(lambda), LAMBDA_PARAMS(lambda), 0);
        c = LAMBDA_QPLAIN(lambda) = (ge << 2) | 2u | (plain ? 1u : 0u);
        LAMBDA_QTBL(lambda) = 0;
    }
    if (!(c & 1u)) return false;
    uint32_t tag = lambda_query_tag(tbl);
    uint32_t t = LAMBDA_QTBL(lambda);
    if ((t & ~1u) == tag) return t & 1u;
    bool ok = !lambda_body_names_col(LAMBDA_BODY(lambda), tbl, 0);
    LAMBDA_QTBL(lambda) = tag | (ok ? 1u : 0u);
    return ok;
}

/* Query text has different literal and name rules. Admit only parameters,
 * scalar constants and calls of first-order atomic operators. In particular
 * a builtin-looking head can be a parameter, a capture or a source column. */
typedef struct {
    int64_t names[8];
    int count;
    int eval_depth;
} callback_ops_t;

static bool callback_expr(ray_t* e, ray_t* params, ray_t* cap, callback_ops_t* ops, int depth) {
    if (!e || depth > 64 || (e->attrs & ATTR_QUOTED)) return false;
    /* The walker calls ray_eval on the root and each nested operand. */
    if (ops->eval_depth < depth + 1) ops->eval_depth = depth + 1;
    int64_t* ids = ray_data(params);
    if (e->type == -RAY_SYM) {
        for (int64_t i = 0; i < params->len; i++)
            if (ids[i] == e->i64) return true;
        return false;
    }
    if (e->type != RAY_LIST) return e->type < 0;
    if (e->len != 2 && e->len != 3) return false;
    ray_t** el = ray_data(e);
    ray_t* h = el[0];
    if (!h || h->type != -RAY_SYM || (h->attrs & ATTR_QUOTED)) return false;
    int64_t id = h->i64;
    if (ray_compile_special_name(id) || ray_sym_is_dotted(id)) return false;
    for (int64_t i = 0; i < params->len; i++)
        if (ids[i] == id) return false;
    if ((cap && ray_dict_find_sym(cap, id) >= 0) || ray_env_get_local(id)) return false;
    ray_t* op = ray_env_get_global(id);
    if (!op || op->type != (e->len == 2 ? RAY_UNARY : RAY_BINARY) ||
        !(op->attrs & RAY_FN_ATOMIC) || !RAY_FN_OPCODE(op) ||
        (op->attrs & (RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED)) ||
        ray_env_get_compiled(id) != op) return false;
    int j = 0;
    while (j < ops->count && ops->names[j] != id) j++;
    if (j == ops->count) {
        if (j == (int)(sizeof ops->names / sizeof *ops->names)) return false;
        ops->names[ops->count++] = id;
    }
    for (int64_t i = 1; i < e->len; i++)
        if (!callback_expr(el[i], params, cap, ops, depth + 1)) return false;
    return true;
}

/* Only the private copy carries this trailer. No table or parent reference:
 * frame changes invalidate even a table address reused in a later query. */
typedef struct {
    uint64_t globals, frames;
    uintptr_t table;
    int max_entry_depth;
} callback_key_t;

static inline callback_key_t* callback_key(ray_t* copy) {
    return (callback_key_t*)((ray_t**)ray_data(copy) + LAMBDA_SLOTS);
}

static inline bool callback_current(ray_t* copy, ray_t* tbl) {
    callback_key_t* key = callback_key(copy);
    return key->frames == g_frame_epoch && key->table == (uintptr_t)tbl &&
           key->globals == atomic_load_explicit(&g_global_epoch, memory_order_relaxed);
}

/* Once per iterator, before the first call. Budget for schema lookup as
 * well as compilation: a wide source can dwarf a small group's work. */
bool ray_prepare_query_callback(ray_t* lambda, int64_t calls) {
    if (!g_active_query_table || lambda_lifts(lambda) || LAMBDA_IS_COMPILED(lambda)) return false;
    ray_t* tbl = g_query_source_table ? g_query_source_table : g_active_query_table;
    ray_t* copy = LAMBDA_CONSTS(lambda);
    if (copy) {
        if (callback_current(copy, tbl)) return true;
        LAMBDA_CONSTS(lambda) = NULL;
        ray_release(copy);
    }
    if (tbl->type != RAY_TABLE || calls < QUERY_CALLBACK_MIN_CALLS + ray_table_ncols(tbl) / 32) return false;
    uint64_t ge = atomic_load_explicit(&g_global_epoch, memory_order_relaxed);
    ray_t* params = LAMBDA_PARAMS(lambda);
    ray_t* body = LAMBDA_BODY(lambda);
    if (!params || params->type != RAY_SYM || (params->len != 1 && params->len != 2) ||
        !body || body->type != RAY_LIST || body->len != 1) return false;
    /* In particular, null is a keyword even in parameter position. */
    int64_t* ids = ray_data(params);
    for (int64_t i = 0; i < params->len; i++) {
        if (ray_compile_special_name(ids[i]) || ray_sym_is_dotted(ids[i])) return false;
        for (int64_t j = 0; j < i; j++) if (ids[i] == ids[j]) return false;
    }
    callback_ops_t ops = {0};
    if (!callback_expr(*(ray_t**)ray_data(body), params, LAMBDA_CLOSURE(lambda), &ops, 0)) return false;
    /* A source column shadows even a builtin. Check each distinct head
     * only once, without fetching or decoding any columns. */
    ray_t* schema = ray_table_schema(tbl);
    if (!schema) return false;
    int64_t* names = ray_data(schema);
    for (int j = 0; j < ops.count; j++)
        for (int64_t i = 0; i < schema->len; i++)
            if (names[i] == ops.names[j]) return false;

    copy = ray_alloc(LAMBDA_SLOTS * sizeof(ray_t*) + sizeof(callback_key_t));
    if (!copy) return false;
    copy->type = RAY_LAMBDA;
    copy->attrs = 0;
    copy->len = 0;
    memset(ray_data(copy), 0, LAMBDA_SLOTS * sizeof(ray_t*));
    ray_retain(params);
    ray_retain(body);
    LAMBDA_PARAMS(copy) = params;
    LAMBDA_BODY(copy) = body;
    ray_compile(copy);
    if (!LAMBDA_IS_COMPILED(copy)) { ray_release(copy); return false; }
    *callback_key(copy) = (callback_key_t){ge, g_frame_epoch, (uintptr_t)tbl,
                                           RAY_EVAL_MAX_DEPTH - ops.eval_depth};
    LAMBDA_CONSTS(lambda) = copy;
    return true;
}

ray_t* call_lambda(ray_t* lambda, ray_t** call_args, int64_t argc) {
    if (RAY_UNLIKELY(lambda_lifts(lambda)))
        return call_lambda_impl(lambda, call_args, argc, false, 0, NULL, false, NULL);
    /* A helper a builtin calls inside a query, (map f ..), (fold g ..),
     * however it was reached (a name, (at (env 0) ..)), sees the source
     * columns as the direct call (f a) does: through the query's call
     * frame (#1762).  The arguments are the builtin's elements, not the
     * query's rows.  A lambda made inside the query is query text and
     * keeps its own path, which already sees the columns; a body that can
     * reach no column (lambda_query_plain) needs no frame. */
    if (RAY_UNLIKELY(g_active_query_table != NULL)) {
        if (LAMBDA_CAPQ(lambda)) {
            if (LAMBDA_IS_COMPILED(lambda)) return vm_exec(lambda, call_args, argc);
            /* The walker forces even unused lazy arguments and reports
             * generic nulls differently from the VM. Check on cache hits too. */
            ray_t* copy = LAMBDA_CONSTS(lambda);
            if (copy && (argc == 1 || argc == 2) &&
                !RAY_IS_NULL(call_args[0]) && !ray_is_lazy(call_args[0]) &&
                (argc == 1 || (!RAY_IS_NULL(call_args[1]) && !ray_is_lazy(call_args[1]))) &&
                argc == ray_len(LAMBDA_PARAMS(lambda)) && __VM->scope_depth <= RAY_SCOPE_CAP - 2 &&
                __VM->eval_depth <= callback_key(copy)->max_entry_depth &&
                callback_current(copy, g_query_source_table ? g_query_source_table : g_active_query_table))
                return vm_exec(copy, call_args, argc);
            return call_lambda_impl(lambda, call_args, argc, false, 0, NULL, false, NULL);
        }
        ray_t* tbl = g_query_source_table ? g_query_source_table : g_active_query_table;
        /* The cached answer first, inline: a plain body checked against
         * this table under this global epoch (lambda_query_plain). */
        bool plain = LAMBDA_QPLAIN(lambda) == ((lambda_query_epoch() << 2) | 3u) &&
                     LAMBDA_QTBL(lambda) == (lambda_query_tag(tbl) | 1u);
        if (!plain && !lambda_query_plain(lambda, tbl))
            return call_lambda_impl(lambda, call_args, argc, true, 0, NULL, true, NULL);
    }
    if (lambda_wants_compile(lambda)) lambda_compile(lambda);
    if (LAMBDA_IS_COMPILED(lambda)) return vm_exec(lambda, call_args, argc);
    return call_lambda_impl(lambda, call_args, argc, false, 0, NULL, false, NULL);
}

/* ══════════════════════════════════════════
 * Stack-based VM executor (computed goto, frame-based)
 * ══════════════════════════════════════════ */

/* Shared thread-local with runtime.c (declared extern in core/runtime.h).
 * Defining it locally here would shadow runtime.c's symbol, leaving
 * ray_error_msg() reading a NULL pointer on any thread that ran an eval
 * without going through ray_runtime_create — which is every tokio worker
 * thread in ray-exomem. */
/* __VM (per-thread VM) comes from core/runtime.h — the executor below
 * allocates a private ray_exec_t per invocation and leaves __VM alone. */

/* A backstop count of compiled bodies open on this stack (vm_reentry):
 * ray_stack_short stops a body recursing through a builtin's callback at
 * the thread's stack reserve, but where the platform gives no bound (the
 * main thread under `ulimit -s unlimited`, whose reported stack runs to
 * the next mapping) nothing would, until memory ran out.  An optimized
 * build reaches about 1,700 levels on an 8 MB stack, so the count never
 * binds first there. */
#define RAY_VM_REENTRY_MAX 10000
static ray_t* vm_exec_counted(ray_t* lambda, ray_t** call_args, int64_t argc,
                              uint64_t row_args, uint8_t* out_rows) {
    if (RAY_UNLIKELY(__VM->vm_reentry >= RAY_VM_REENTRY_MAX))
        return ray_error("limit", "stack overflow");
    bool prev_lib_clean = __VM->lib_clean;
    __VM->lib_clean = (lambda->attrs & RAY_FN_LIB_CLEAN) != 0;
    __VM->vm_reentry++;
    ray_t* r = vm_exec_rows(lambda, call_args, argc, row_args, out_rows);
    __VM->vm_reentry--;
    __VM->lib_clean = prev_lib_clean;
    return r;
}

static ray_t* vm_exec(ray_t* lambda, ray_t** call_args, int64_t argc) {
    return vm_exec_counted(lambda, call_args, argc, 0, NULL);
}

/* An element-wise builtin (RAY_FN_ROWWISE) called inside a query with an
 * argument that is a column's rows (row flag 1, a vector or list) is
 * applied once per row: each such argument gives that row's cell, any
 * other argument is passed whole, and the row results, strings, form a
 * string vector (a list when they are not all strings; an empty string
 * vector over no rows).  So update, by:
 * outputs and keys, and a whole-column projection answer row by row as the
 * per-row projection does (#1594).  Not while a per-row evaluation is in
 * progress, where a column is already its cell; not outside a query.
 * `fn_type` is the builtin's type and `fnp` its function; `rows` the
 * arguments' flags in the VM encoding.  NULL when it does not apply. */
/* Is the builtin function pointer `fp` first or last, whose query reading
 * skips nulls (ray_query_edge_value, #1673)? */
static inline bool vm_fn_is_edge(int64_t fp) {
    return (void*)(uintptr_t)fp == (void*)ray_first_fn || (void*)(uintptr_t)fp == (void*)ray_last_fn;
}

#define ROWWISE_MAX_ARGS 64   /* a builtin call takes at most 64 arguments */
static ray_t* rowwise_apply(int8_t fn_type, void* fnp, ray_t** args, const uint8_t* rows,
                            int64_t argc) {
    /* The per-row arrays below hold one slot per argument: more than they
     * hold is refused, never written past (callers refuse such a call
     * before it gets here). */
    if (argc > ROWWISE_MAX_ARGS)
        return ray_error("limit", "row-wise call: at most %d arguments, got %lld",
                         ROWWISE_MAX_ARGS, (long long)argc);
    if (argc < 1 || !ray_active_query_table() || ray_query_row_active()) return NULL;
    int64_t nrows = -1;
    bool map[ROWWISE_MAX_ARGS] = { false };
    for (int64_t j = 0; j < argc; j++) {
        map[j] = rows[j] == 1 && args[j] && !RAY_IS_ERR(args[j]) && !ray_is_atom(args[j]) &&
                 (ray_is_vec(args[j]) || args[j]->type == RAY_LIST);
        if (!map[j]) continue;
        if (nrows < 0) nrows = ray_len(args[j]);
        else if (ray_len(args[j]) != nrows)
            return ray_error("length", "row-wise call: arguments of %lld and %lld rows",
                             (long long)nrows, (long long)ray_len(args[j]));
    }
    if (nrows < 0) return NULL;
    ray_t* out = ray_list_new(nrows > 0 ? nrows : 1);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    bool all_str = true;
    for (int64_t i = 0; i < nrows; i++) {
        ray_t* cargs[ROWWISE_MAX_ARGS] = { NULL };
        int alloc[ROWWISE_MAX_ARGS] = { 0 };
        bool boxed_ok = true;
        for (int64_t j = 0; j < argc; j++) {
            alloc[j] = 0;
            cargs[j] = map[j] ? collection_elem(args[j], i, &alloc[j]) : args[j];
            if (RAY_UNLIKELY(alloc[j] && (!cargs[j] || RAY_IS_ERR(cargs[j])))) {   /* never an argument (#1854) */
                ray_error_free(cargs[j]);   /* boxed here, owned here */
                alloc[j] = 0; cargs[j] = NULL;
                boxed_ok = false;
                break;
            }
        }
        if (RAY_UNLIKELY(!boxed_ok)) {
            for (int64_t j = 0; j < argc; j++) if (alloc[j]) ray_release(cargs[j]);   /* the cells boxed so far */
            ray_release(out);   /* owned here, with the rows made */
            return ray_error("oom", NULL);
        }
        ray_t* r = fn_type == RAY_UNARY ? ((ray_unary_fn)fnp)(cargs[0])
                 : fn_type == RAY_BINARY ? ((ray_binary_fn)fnp)(cargs[0], cargs[1])
                 : ((ray_vary_fn)fnp)(cargs, argc);
        for (int64_t j = 0; j < argc; j++) if (alloc[j]) ray_release(cargs[j]);
        if (!r || RAY_IS_ERR(r)) { ray_release(out); return r ? r : ray_error("oom", NULL); }
        all_str = all_str && r->type == -RAY_STR;
        out = ray_list_append_take(out, r);
        ray_release(r);
        if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    }
    if (nrows == 0) {   /* no rows: no string, the marked builtins render text */
        ray_release(out);
        return ray_vec_new(RAY_STR, 0);
    }
    if (!all_str) return out;
    ray_t* sv = ray_vec_new(RAY_STR, nrows);
    ray_t** cells = (ray_t**)ray_data(out);
    for (int64_t i = 0; i < nrows && sv && !RAY_IS_ERR(sv); i++)
        sv = ray_str_vec_append_take(sv, ray_str_ptr(cells[i]), ray_str_len(cells[i]));
    ray_release(out);
    return sv ? sv : ray_error("oom", NULL);
}

/* Whether a builtin keeps row provenance: the planner lowers it row by
 * row, so its result over a column-derived operand is column-derived.
 * The builtin's own flag, set where it is registered (#2115). */
static inline bool vm_fn_rowwise(const ray_t* fn_obj) {
    return ray_fn_query_rowwise(fn_obj);
}

/* Control forms return one of their operands, so the operand's provenance
 * is the form's; every other special form builds a new value.  A form is
 * the core's by its own name: an embedder's carrying one of these names
 * is not (#2580). */
static bool form_inherits_rows(const ray_t* head) {
    static const char* const forms[] = { "if", "do", "let", "set", "and", "or", "try" };
    const char* name = ray_fn_core_name(head);
    for (size_t i = 0; i < sizeof forms / sizeof *forms; i++)
        if (strcmp(name, forms[i]) == 0) return true;
    return false;
}

/* Set by compiled code around a step of a query's concat of three or more
 * operands, folded left to right. */
static _Thread_local bool g_concat_fold_step;

/* The text a query's concat joins row by row: strings, and symbols too in a
 * step of a fold of three or more operands.  A symbol operand of a
 * two-operand concat makes it the direct call on the values, which appends
 * symbols and refuses a string beside them (#2051). */
static bool vm_text_value(const ray_t* v, bool sym_ok) {
    return v->type == RAY_STR || v->type == -RAY_STR ||
           (sym_ok && (v->type == RAY_SYM || v->type == -RAY_SYM));
}

/* A unary builtin applied by compiled code to `arg` (borrowed). */
static inline ray_t* vm_apply_unary_raw(ray_t* fn_obj, ray_t* arg) {
    ray_unary_fn fn = (ray_unary_fn)(uintptr_t)fn_obj->i64;
    if (RAY_UNLIKELY(RAY_IS_NULL(arg)))
        return (fn == (ray_unary_fn)ray_nil_fn || fn == (ray_unary_fn)ray_type_fn)
               ? fn(arg) : ray_error("type", "%s: the generic null is not an argument; only nil?, type and ser take it", ray_fn_name(fn_obj));
    if ((fn_obj->attrs & RAY_FN_ATOMIC) && arg->type >= 0)
        return atomic_map_unary(fn, arg);
    return fn(arg);
}

static inline ray_t* vm_apply_unary(ray_t* fn_obj, ray_t* arg) {
    return ray_sig_note(ray_fn_name(fn_obj), vm_apply_unary_raw(fn_obj, arg));
}

/* A binary builtin applied by compiled code.  Consumes `left` and `right`;
 * `left_rows`/`right_rows` are their row-provenance flags and `*out_rows`
 * receives the result's.  Returns an owned result or error. */
static ray_t* vm_call_binary_raw(ray_t* fn_obj, ray_t* left, ray_t* right,
                                 uint8_t left_rows, uint8_t right_rows, uint8_t* out_rows) {
    ray_binary_fn fn = (ray_binary_fn)(uintptr_t)fn_obj->i64;
    ray_t *result;
    *out_rows = 0;
    /* Materialise lazy args for non-lazy-aware fns; ray_lazy_materialize
     * consumes the owned ref it is given. */
    if (!(fn_obj->attrs & RAY_FN_LAZY_AWARE)) {
        if (left && ray_is_lazy(left)) {
            left = ray_lazy_materialize(left);
            if (!left || RAY_IS_ERR(left)) { ray_release(right); return left ? left : ray_error("type", "call: a lazy argument answered no value"); }
        }
        if (right && ray_is_lazy(right)) {
            right = ray_lazy_materialize(right);
            if (!right || RAY_IS_ERR(right)) { ray_release(left); return right ? right : ray_error("type", "call: a lazy argument answered no value"); }
        }
    }
    RAY_ASSERT_VALUE(left); RAY_ASSERT_VALUE(right);
    if (RAY_UNLIKELY(RAY_IS_NULL(left) || RAY_IS_NULL(right))) {
        result = (fn == ray_identical_fn || fn == (ray_binary_fn)ray_eq_fn || fn == (ray_binary_fn)ray_neq_fn)
                 ? fn(left, right) : ray_error("type", "%s: the generic null is not an argument; only identical, == and != take it", ray_fn_name(fn_obj));
    } else if (fn == ray_concat_fn && (left_rows == 1 || right_rows == 1) &&
               vm_text_value(left, g_concat_fold_step) && vm_text_value(right, g_concat_fold_step) &&
               (left_rows == 1 || ray_is_atom(left)) && (right_rows == 1 || ray_is_atom(right))) {
        /* Query text concat: a column's cells joined row by row, as the
         * planner does for the query's own expressions.  Without row data
         * among the operands, a call inside a function keeps ordinary
         * collection semantics; a bound vector never has row provenance. */
        result = ray_concat_text_fn(left, right,
                                    (left->type == -RAY_STR && left_rows == 1) ||
                                    (right->type == -RAY_STR && right_rows == 1));
        *out_rows = 1;
    /* Fast path: atoms have negative type — skip collection check entirely.
     * Only call is_collection when at least one arg has type >= 0 (vector/list). */
    } else {
        uint8_t joined = vrows_join(left_rows, right_rows);
        if ((fn_obj->attrs & RAY_FN_ATOMIC) && (left->type >= 0 || right->type >= 0))
            result = atomic_map_binary_op(fn, RAY_FN_OPCODE(fn_obj), left, right);
        else
            result = fn(left, right);
        *out_rows = joined && vm_fn_rowwise(fn_obj) ? joined : 0;
    }
    ray_release(left);
    ray_release(right);
    return result;
}

static ray_t* vm_call_binary(ray_t* fn_obj, ray_t* left, ray_t* right,
                             uint8_t left_rows, uint8_t right_rows, uint8_t* out_rows) {
    return ray_sig_note(ray_fn_name(fn_obj),
                        vm_call_binary_raw(fn_obj, left, right, left_rows, right_rows, out_rows));
}

/* A query's concat of three or more operands in compiled code, joined left
 * to right with the binary step (#1592); takes fn_args[0..n-1].  Out of line,
 * so the dispatch loop does not carry it. */
static __attribute__((noinline)) ray_t* vm_concat_fold(ray_t* fn_obj, ray_t** fn_args, int32_t n,
                                                     uint64_t args_bits, uint8_t* rows_out) {
    ray_t* acc = fn_args[0];
    uint8_t acc_rows = (uint8_t)(args_bits & 1);
    fn_args[0] = NULL;
    for (int32_t i = 1; i < n; i++) {
        uint8_t step_rows = 0;
        ray_t* next = fn_args[i];
        fn_args[i] = NULL;
        if (!acc || RAY_IS_ERR(acc)) { ray_release(next); continue; }
        g_concat_fold_step = true;
        acc = vm_call_binary(fn_obj, acc, next, acc_rows,
                             (uint8_t)((args_bits >> i) & 1), &step_rows);
        g_concat_fold_step = false;
        acc_rows = step_rows ? 1 : 0;
    }
    *rows_out = acc_rows;
    return acc;
}

/* The calls above, timed by the call profiler under the running lambda
 * `self` and the call's offset `ip`.  Out of line: the dispatch loop pays
 * only the test of the profiler flag. */
static __attribute__((noinline))
ray_t* vm_prof_unary(ray_t* fn_obj, ray_t* arg, ray_t* self, int32_t ip) {
    int32_t frame = ray_callprof_enter_vm(self, ip);
    ray_t* result = vm_apply_unary(fn_obj, arg);
    ray_callprof_exit(frame);
    return result;
}

static __attribute__((noinline))
ray_t* vm_prof_binary(ray_t* fn_obj, ray_t* left, ray_t* right, uint8_t left_rows,
                      uint8_t right_rows, uint8_t* out_rows, ray_t* self, int32_t ip) {
    int32_t frame = ray_callprof_enter_vm(self, ip);
    ray_t* result = vm_call_binary(fn_obj, left, right, left_rows, right_rows, out_rows);
    ray_callprof_exit(frame);
    return result;
}

static __attribute__((noinline))
ray_t* vm_prof_vary(ray_vary_fn fn, ray_t** args, int64_t n, ray_t* self, int32_t ip) {
    int32_t frame = ray_callprof_enter_vm(self, ip);
    ray_t* result = fn(args, n);
    ray_callprof_exit(frame);
    return result;
}

static __attribute__((noinline))
ray_t* vm_prof_eval(ray_t* ast, ray_t* self, int32_t ip) {
    int32_t frame = ray_callprof_enter_vm(self, ip);
    ray_t* result = ray_eval(ast);
    ray_callprof_exit(frame);
    return result;
}

/* The executor's retain and release, inlined into its dispatch loop: the
 * out-of-line pair in cow.c cost a call on every load, pop and call of a
 * compiled body.  They are the steps ray_retain / ray_release take
 * (mem/cow.h), the DEBUG stale-block checks included.  Not in an unoptimized
 * build: there each copy keeps its own stack slots, and the executor's frame
 * grew from 80 KB to 128 KB (clang, ASan), more than a small thread has. */
#ifdef __OPTIMIZE__
#define ray_retain(v)  ray_retain_inline(v)
#define ray_release(v) ray_release_inline(v)
#endif

/* The exec state of a compiled call returns to where it came from: the
 * VM's own area (vm_block NULL) is marked free again, a heap block is
 * freed. */
static inline void vm_exec_put(ray_t* vm_block) {
    if (vm_block) ray_free(vm_block);
    else __VM->exec_busy = false;
}

/* `row_args` bit i: parameter i is derived from the rows of the active
 * query.  The flag rides on vm.rows beside every stack slot: loads and
 * stores copy it, a builtin the planner lowers row by row keeps it,
 * anything else clears it, and `concat` consults it to choose between
 * text and collection semantics.  `out_rows` receives the result's flag.
 *
 * The dispatch loop starts on a page boundary: where its handlers fall
 * relative to fetch and branch-predictor boundaries moved its speed when
 * code in an unrelated object grew or shrank.  How much depends on the
 * machine: on one box an 896-byte shift cost 5-10% on VM-bound loops; a
 * second measurement saw under 2% on the same loops and 4-6% on others. */
/* What vm_call_not_callable answers: the value, and whether it carries the
 * query's rows.  Two registers, no memory. */
typedef struct { ray_t* val; uint8_t rows; } vm_head_call_t;

static __attribute__((noinline, cold)) vm_head_call_t vm_call_not_callable(ray_t* head, ray_t* fn, int32_t ip,
                                                                          ray_t** args, const uint8_t* rows,
                                                                          int32_t n) {
    bool out_rows = false;
    ray_t* b = vm_head_builtin(fn, ip);
    if (!b) {
        for (int32_t i = 0; i < n; i++) ray_release(args[i]);
        return (vm_head_call_t){ vm_head_not_callable(head, fn, ip), 0 };
    }
    ray_t* r = NULL;
    uint8_t any = 0;
    for (int32_t i = 0; i < n; i++) any = vrows_join(any, rows[i]);
    /* the arms of the general call (op_callf_n), counts included */
    if (fn_is_restricted(b)) {
        for (int32_t i = 0; i < n; i++) ray_release(args[i]);
        r = ray_error("access", "restricted");
    } else if (b->type == RAY_UNARY && n == 2 &&
               unary_binary_overload((ray_unary_fn)(uintptr_t)b->i64)) {
        ray_binary_fn binary = unary_binary_overload((ray_unary_fn)(uintptr_t)b->i64);
        for (int32_t i = 0; i < 2; i++) {
            if (args[i] && ray_is_lazy(args[i])) {
                args[i] = ray_lazy_materialize(args[i]);   /* consumes the argument */
                if (!args[i] || RAY_IS_ERR(args[i])) {
                    r = args[i] ? args[i] : ray_error("type", "call: an argument answered no value");
                    ray_release(args[1 - i]);
                    ray_release(b);
                    return (vm_head_call_t){ r, 0 };
                }
            }
        }
        r = (is_collection(args[0]) || is_collection(args[1]))
            ? minmax_map(binary, args[0], args[1]) : binary(args[0], args[1]);
        ray_release(args[0]);
        ray_release(args[1]);
    } else if ((b->type == RAY_UNARY && n != 1) ||
               (b->type == RAY_BINARY && n != 2 &&
                !(n > 2 && (ray_binary_fn)(uintptr_t)b->i64 == (ray_binary_fn)ray_concat_fn &&
                  ray_active_query_table()))) {
        for (int32_t i = 0; i < n; i++) ray_release(args[i]);
        r = ray_sig_arity(ray_fn_name(b), b->type == RAY_UNARY ? "1" : "2", n);
    } else if (b->type == RAY_BINARY && n > 2) {
        /* a query's concat of several operands, left to right (#1592) */
        uint8_t acc_rows = rows[0] == 1;
        r = args[0];
        for (int32_t i = 1; i < n; i++) {
            uint8_t step_rows = 0;
            if (!r || RAY_IS_ERR(r)) { ray_release(args[i]); continue; }
            r = vm_call_binary(b, r, args[i], acc_rows, rows[i] == 1, &step_rows);
            acc_rows = step_rows ? 1 : 0;
        }
        out_rows = acc_rows == 1;
    } else if (b->type == RAY_BINARY && n == 2) {
        uint8_t out = 0;
        r = vm_call_binary(b, args[0], args[1], rows[0], rows[1], &out);   /* consumes both */
        out_rows = out == 1;
    } else if (b->type == RAY_UNARY && n == 1) {
        ray_t* a = args[0];
        if (!(b->attrs & RAY_FN_LAZY_AWARE) && a && ray_is_lazy(a)) {
            a = ray_lazy_materialize(a);   /* consumes the argument */
            if (!a || RAY_IS_ERR(a)) { ray_release(b); return (vm_head_call_t){ a ? a : ray_error("type", "lambda: a lazy argument answered no value"), 0 }; }
        }
        uint8_t ar[1] = { rows[0] };
        r = (b->attrs & RAY_FN_ROWWISE) ? rowwise_apply(RAY_UNARY, (void*)(uintptr_t)b->i64, &a, ar, 1) : NULL;
        bool done = r != NULL;
        if (!r && rows[0] == 1 && vm_fn_is_edge(b->i64))
            r = ray_query_edge_value((void*)(uintptr_t)b->i64, a, rows[0]);
        if (!r) r = vm_apply_unary(b, a);
        ray_release(a);
        out_rows = done || (rows[0] && vm_fn_rowwise(b));
    } else if (b->type == RAY_VARY) {
        ray_t* own[64];
        for (int32_t i = 0; i < n; i++) own[i] = args[i];
        if (!(b->attrs & RAY_FN_LAZY_AWARE)) {
            r = materialize_owned_args(own, n);   /* releases them all on error */
            if (r) { ray_release(b); return (vm_head_call_t){ r, 0 }; }
        }
        r = (b->attrs & RAY_FN_ROWWISE) ? rowwise_apply(RAY_VARY, (void*)(uintptr_t)b->i64, own, rows, n) : NULL;
        bool done = r != NULL;
        if (!r) r = ((ray_vary_fn)(uintptr_t)b->i64)(own, n);
        for (int32_t i = 0; i < n; i++) ray_release(own[i]);
        out_rows = done || (any && vm_fn_rowwise(b));
    }
    ray_release(b);
    return (vm_head_call_t){ r, out_rows };
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((aligned(4096)))
#endif
static ray_t* vm_exec_rows(ray_t* lambda, ray_t** call_args, int64_t argc,
                           uint64_t row_args, uint8_t* out_rows) {
    /* Computed goto dispatch table */
    static void *dispatch[OP__COUNT] = {
        [OP_RET]        = &&op_ret,
        [OP_JMP]        = &&op_jmp,
        [OP_JMPF]       = &&op_jmpf,
        [OP_LOADCONST]  = &&op_loadconst,
        [OP_LOADENV]    = &&op_loadenv,
        [OP_STOREENV]   = &&op_storeenv,
        [OP_POP]        = &&op_pop,
        [OP_RESOLVE]    = &&op_resolve,
        [OP_CALL1]      = &&op_call1,
        [OP_CALL2]      = &&op_call2,
        [OP_CALLN]      = &&op_calln,
        [OP_CALLF]      = &&op_callf,
        [OP_CALLS]      = &&op_calls,
        [OP_CALLD]      = &&op_calld,
        [OP_DUP]        = &&op_dup,
        [OP_LOADCONST_W] = &&op_loadconst_w,
        [OP_RESOLVE_W]  = &&op_resolve_w,
        [OP_TRAP]       = &&op_trap,
        [OP_TRAPV]      = &&op_trapv,
        [OP_TRAP_END]   = &&op_trap_end,
        [OP_STOREGLOBAL]   = &&op_storeglobal,
        [OP_STOREGLOBAL_W] = &&op_storeglobal_w,
        [OP_SCOPE_BEGIN]   = &&op_scope_begin,
        [OP_SCOPE_END]     = &&op_scope_end,
        [OP_TRYH]          = &&op_tryh,
        [OP_FORCE]         = &&op_force,
        [OP_BINDCAPS]      = &&op_bindcaps,
        [OP_LOADSELF]      = &&op_loadself,
        [OP_MKCLOSURE]     = &&op_mkclosure,
        [OP_LOADENVG]      = &&op_loadenvg,
        [OP_SCOPE_EVAL]    = &&op_scope_eval,
        [OP_CALL1R]        = &&op_call1r,
        [OP_CALL2R]        = &&op_call2r,
        [OP_CALLNR]        = &&op_callnr,
        [OP_PATHGET]       = &&op_pathget,
        [OP_JMPFV]         = &&op_jmpfv,
        [OP_IFTREE]        = &&op_iftree,
        [OP_RESOLVEH]      = &&op_resolveh,
        [OP_LOADB]         = &&op_loadb,
        [OP_LOADB_W]       = &&op_loadb_w,
        [OP_SYMHEAD]       = &&op_symhead,
        [OP_CLEARENV]      = &&op_clearenv,
        [OP_LOADENVC]      = &&op_loadenvc,
        [OP_PATHGETB]      = &&op_pathgetb,
    };

    /* Arity check before allocating VM state */
    {
        int64_t param_count = ray_len(LAMBDA_PARAMS(lambda));
        if (argc != param_count)
            return ray_error("arity", "expected %" PRId64 " args, got %" PRId64, param_count, argc);
    }

    if (RAY_UNLIKELY(!__VM))
        return ray_error("state", "no VM bound to this thread");

    /* Calls between compiled bodies stay on this frame (the VM's own
     * return stack, bounded by VM_STACK_SIZE), but a builtin that calls a
     * lambda back (map, fold, a sort key...) re-enters here on the C stack,
     * a frame per level with no count of its own: a body recursing through
     * one stops at the thread's stack reserve, as the evaluator does. */
    if (RAY_UNLIKELY(ray_stack_short() || __VM->eval_depth >= EVAL_REFUSED))
        return ray_error("limit", "stack overflow");

    /* Scope-stack baseline: OP_SCOPE_BEGIN windows that error out before
     * their OP_SCOPE_END leave materialized frames behind — the error
     * paths unwind back to this depth. */
    int32_t scope_base = ray_env_scope_depth();

    /* The outermost compiled call on this thread runs in the VM's own exec
     * area, allocated on first use and freed with the VM, so a builtin that
     * calls a lambda per element (map, fold, a sort key) allocates and
     * frees no ~26 KB block per call.  A call nested through a builtin
     * while the area is in use takes a heap block. */
    ray_t *vm_block = NULL;
    ray_exec_t *vmp;
    if (RAY_LIKELY(!__VM->exec_busy)) {
        if (RAY_UNLIKELY(!__VM->exec_area)) {
            __VM->exec_area = ray_sys_alloc(sizeof(ray_exec_t));
            if (!__VM->exec_area) return ray_error("oom", NULL);
        }
        vmp = (ray_exec_t *)__VM->exec_area;
        __VM->exec_busy = true;
    } else {
        vm_block = ray_alloc(sizeof(ray_exec_t));
        if (!vm_block || RAY_IS_ERR(vm_block)) return ray_error("oom", NULL);
        vmp = (ray_exec_t *)ray_data(vm_block);
    }
    /* Only the header needs clearing: every stack, return and trap slot is
     * written before it is read, and the locals are set below.  Zeroing
     * the whole block cost more than a small call's body. */
    vmp->sp = 0; vmp->fp = 0; vmp->rp = 0; vmp->tp = 0; vmp->fn = NULL;
    __VM->lambda_depth++;

#define vm (*vmp)

    /* Set up initial frame */
    vm.fn = lambda;
    ray_retain(lambda);
    int32_t n_locals = LAMBDA_NLOCALS(lambda);
    vm.fp = 0;
    vm.sp = n_locals;

    /* Bind parameters into local slots; the other locals start empty */
    int64_t param_count = ray_len(LAMBDA_PARAMS(lambda));
    for (int64_t i = 0; i < param_count && i < argc; i++) {
        ray_retain(call_args[i]);
        vm.ps[i] = call_args[i];
        vm.rows[i] = i < 64 ? (uint8_t)((row_args >> i) & 1) : 0;
    }
    for (int32_t i = (int32_t)(param_count < argc ? param_count : argc); i < n_locals; i++) {
        vm.ps[i] = NULL;
        vm.rows[i] = 0;
    }

    uint8_t *code = (uint8_t *)ray_data(LAMBDA_BC(lambda));
    ray_t **cpool = (ray_t **)ray_data(LAMBDA_CONSTS(lambda));
    int32_t ip = 0;
    ray_t *vm_err_obj = NULL;
    uint8_t cf_n = 0;     /* the general call's argument count (op_callf_n) */
    int32_t cf_at = 0;    /* and the offset of the call opcode it serves */
    int32_t c1_at = 0;    /* the offset of the OP_CALL1 or OP_CALL1R running */
    uint32_t self_calls = 1;

#define DISPATCH() goto *dispatch[code[ip++]]
#define PUSH(v)    do { if (vm.sp >= VM_STACK_SIZE) goto vm_error_limit; vm.rows[vm.sp] = 0; vm.ps[vm.sp++] = (v); } while(0)
#define PUSHR(v,r) do { if (vm.sp >= VM_STACK_SIZE) goto vm_error_limit; vm.rows[vm.sp] = (uint8_t)(r); vm.ps[vm.sp++] = (v); } while(0)
#define POP()      (vm.ps[--vm.sp])
#define POPPED_ROWS() (vm.rows[vm.sp])   /* flag of the value POP() just returned */
#define PEEK()     (vm.ps[vm.sp - 1])
#define LOCAL(s)   (vm.ps[vm.fp + (s)])
#define LROWS(s)   (vm.rows[vm.fp + (s)])

    DISPATCH();

op_loadconst: {
    uint8_t idx = code[ip++];
    ray_t *val = cpool[idx];
    ray_retain(val);
    PUSH(val);
    DISPATCH();
}

op_loadconst_w: {
    uint16_t idx = (uint16_t)(code[ip] << 8) | code[ip + 1];
    ip += 2;
    ray_t *val = cpool[idx];
    ray_retain(val);
    PUSH(val);
    DISPATCH();
}

op_loadenv: {
    uint8_t slot = code[ip++];
    ray_t *val = LOCAL(slot);
    if (val && ray_is_lazy(val)) {
        /* Force a lazy local to a concrete, reusable value on first read,
         * storing it back into the slot.  A lazy handle is single-use
         * (materialization consumes its deferred graph), so a second read
         * would otherwise see a dead handle — e.g. a lazy first/last bound
         * to a lambda PARAM (which, unlike `let`, is not forced at bind)
         * and then used twice: `((fn [v] (if (> v 0) v 0)) (first xs))`. */
        val = ray_lazy_materialize(val);   /* consumes the slot's ref */
        if (!val || RAY_IS_ERR(val)) {
            vm_err_obj = val ? val : ray_error("type", "lambda: a lazy local answered no value");
            LOCAL(slot) = NULL;            /* ref already consumed */
            goto vm_error;
        }
        LOCAL(slot) = val;                 /* slot now owns the concrete */
    }
    if (val) ray_retain(val);
    else val = make_i64(0);
    PUSHR(val, LROWS(slot));
    DISPATCH();
}

op_storeenv: {
    uint8_t slot = code[ip++];
    ray_t *val = POP();
    uint8_t val_rows = POPPED_ROWS();
    if (LOCAL(slot)) ray_release(LOCAL(slot));
    LOCAL(slot) = val;
    LROWS(slot) = val_rows;
    DISPATCH();
}

op_pop: {
    if (vm.sp > vm.fp + n_locals) {
        ray_t *val = POP();
        if (val) ray_release(val);
    }
    DISPATCH();
}

op_dup: {
    ray_t *val = PEEK();
    ray_retain(val);
    PUSHR(val, vm.rows[vm.sp - 1]);
    DISPATCH();
}

op_resolve: {
    uint8_t idx = code[ip++];
    ray_t *name_obj = cpool[idx];
    uint8_t val_rows = 0;   /* set when a query helper reads a source column */
    if (RAY_LIKELY(!__VM->lib_clean)) {
        /* The answer cached for this name while nothing it was read from
         * has moved (ray_env_resolve_compiled). */
        ray_resolve_cache_t *e = &g_resolve_cache[ray_resolve_cache_slot(name_obj->i64)];
        if (e->sym == name_obj->i64 && e->fe == g_frame_epoch && e->val &&
            e->ge == atomic_load_explicit(&g_global_epoch, memory_order_relaxed)) {
            ray_retain(e->val);
            PUSHR(e->val, e->rows);
            DISPATCH();
        }
    }
    ray_t *val = ray_env_resolve_compiled(name_obj->i64, &val_rows);
    if (!val) { vm_err_obj = undefined_name_error(name_obj->i64); goto vm_error; }
    /* env_resolve returns an owned ref (rc >= 1); no extra retain needed.
     * It can also return a real error (e.g. nyi from a parted-target link
     * deref inside the dotted walker) — surface that as a VM error rather
     * than pushing it onto the stack as if it were a normal value. */
    if (RAY_IS_ERR(val)) { vm_err_obj = val; goto vm_error; }
    PUSHR(val, val_rows);
    DISPATCH();
}

op_resolve_w: {
    uint16_t idx = (uint16_t)((code[ip] << 8) | code[ip + 1]);
    ip += 2;
    ray_t *name_obj = cpool[idx];
    uint8_t val_rows = 0;
    ray_t *val = ray_env_resolve_compiled(name_obj->i64, &val_rows);
    if (!val) { vm_err_obj = undefined_name_error(name_obj->i64); goto vm_error; }
    if (RAY_IS_ERR(val)) { vm_err_obj = val; goto vm_error; }
    PUSHR(val, val_rows);
    DISPATCH();
}

op_resolveh: {
    uint16_t idx = (uint16_t)((code[ip] << 8) | code[ip + 1]);
    ip += 2;
    ray_t *name_obj = cpool[idx];
    uint8_t val_rows = 0;
    ray_t *val = ray_env_resolve_compiled(name_obj->i64, &val_rows);
    if (!val) val = ray_env_query_only_head(name_obj->i64);
    if (!val) { vm_err_obj = undefined_name_error(name_obj->i64); goto vm_error; }
    if (RAY_IS_ERR(val)) { vm_err_obj = val; goto vm_error; }
    PUSHR(val, val_rows);
    DISPATCH();
}

/* OP_LOADB / OP_LOADB_W: the site's stamp against g_builtin_epoch, then
 * the builtin baked into the site; vm_baked_head when the epoch moved. */
#define VM_LOADB(SITE_OBJ) {                                                \
    int64_t *site = (int64_t *)(SITE_OBJ)->data;   /* never a slice */      \
    if (RAY_UNLIKELY(__atomic_load_n(&site[0], __ATOMIC_RELAXED) !=         \
                     (int64_t)atomic_load_explicit(&g_builtin_epoch,        \
                                                   memory_order_relaxed))) {\
        uint8_t val_rows = 0;                                               \
        ray_t *val = vm_baked_head(site, &val_rows);                        \
        if (RAY_IS_ERR(val)) { vm_err_obj = val; goto vm_error; }           \
        PUSHR(val, val_rows);                                               \
        DISPATCH();                                                         \
    }                                                                       \
    ray_t *val = (ray_t *)(uintptr_t)site[1];                               \
    ray_retain(val);                                                        \
    PUSH(val);                                                              \
    DISPATCH();                                                             \
}

op_loadb: {
    uint8_t idx = code[ip++];
    VM_LOADB(cpool[idx])
}

op_loadb_w: {
    uint16_t idx = (uint16_t)((code[ip] << 8) | code[ip + 1]);
    ip += 2;
    VM_LOADB(cpool[idx])
}
#undef VM_LOADB

op_storeglobal: {
    uint8_t idx = code[ip++];
    ray_t *name_obj = cpool[idx];
    /* `set` returns its value, so the result must stay on the stack;
     * PEEK rather than POP.  ray_env_set retains its own ref. */
    if (RAY_UNLIKELY(__VM->restricted)) {
        ray_release(POP());
        vm_err_obj = ray_error("access", "restricted");
        goto vm_error;
    }
    ray_t *val = PEEK();
    ray_err_t err = ray_env_set(name_obj->i64, val);
    if (err != RAY_OK) {
        ray_release(POP());
        vm_err_obj = ray_error(ray_err_code_str(err), "set: cannot bind '%.*s' (%s)", (int)(ray_sym_str(name_obj->i64) ? ray_str_len(ray_sym_str(name_obj->i64)) : 1), ray_sym_str(name_obj->i64) ? ray_str_ptr(ray_sym_str(name_obj->i64)) : "?", ray_err_code_str(err));
        goto vm_error;
    }
    DISPATCH();
}

op_storeglobal_w: {
    uint16_t idx = (uint16_t)((code[ip] << 8) | code[ip + 1]);
    ip += 2;
    ray_t *name_obj = cpool[idx];
    if (RAY_UNLIKELY(__VM->restricted)) {
        ray_release(POP());
        vm_err_obj = ray_error("access", "restricted");
        goto vm_error;
    }
    ray_t *val = PEEK();
    ray_err_t err = ray_env_set(name_obj->i64, val);
    if (err != RAY_OK) {
        ray_release(POP());
        vm_err_obj = ray_error(ray_err_code_str(err), "set: cannot bind '%.*s' (%s)", (int)(ray_sym_str(name_obj->i64) ? ray_str_len(ray_sym_str(name_obj->i64)) : 1), ray_sym_str(name_obj->i64) ? ray_str_ptr(ray_sym_str(name_obj->i64)) : "?", ray_err_code_str(err));
        goto vm_error;
    }
    DISPATCH();
}

op_jmp: {
    int16_t offset = (int16_t)((code[ip] << 8) | code[ip + 1]);
    ip += 2;
    ip += offset;
    if (offset < 0 && EVAL_INTERRUPTED()) goto vm_error_cancel;
    DISPATCH();
}

op_jmpfv: {
    /* An `if` condition: a boolean vector chooses per row (OP_IFTREE, the
     * second offset) and stays on the stack; anything else is OP_JMPF. */
    int16_t off_false = (int16_t)((code[ip] << 8) | code[ip + 1]);
    int16_t off_vec = (int16_t)((code[ip + 2] << 8) | code[ip + 3]);
    ip += 4;
    ray_t *cond = PEEK();
    if (cond && cond->type == RAY_BOOL) { ip += off_vec; DISPATCH(); }
    cond = POP();
    if (cond && !ray_is_atom(cond)) __VM->rows_cond++;   /* a vector tested whole */
    int truthy = is_truthy(cond);
    ray_release(cond);
    if (!truthy) ip += off_false;
    DISPATCH();
}

op_iftree: {
    uint16_t site = (uint16_t)((code[ip] << 8) | code[ip + 1]);
    uint8_t start = code[ip + 2];
    int16_t offset = (int16_t)((code[ip + 3] << 8) | code[ip + 4]);
    ip += 5;
    ray_t *pool = LAMBDA_CONSTS(vm.fn);
    ray_t *table = ((ray_t **)ray_data(pool))[pool->len - 1];
    ray_t **te = (ray_t **)ray_data(table);
    ray_t *form = te[2 * (size_t)site];
    ray_t *syms = te[2 * (size_t)site + 1];
    ray_t **fe = (ray_t **)ray_data(form);
    int64_t nargs = form->len - start;   /* the chain: its condition and the rest */
    ray_t *targs_stack[64];
    ray_t **targs = targs_stack;
    ray_t *targs_obj = NULL;
    if (nargs > 64) {
        targs_obj = ray_alloc((size_t)nargs * sizeof(ray_t *));
        if (!targs_obj || RAY_IS_ERR(targs_obj)) { vm_err_obj = ray_error("oom", NULL); goto vm_error; }
        targs = (ray_t **)ray_data(targs_obj);
    }
    ray_t *cond = POP();
    targs[0] = cond;
    for (int64_t i = 1; i < nargs; i++) targs[i] = fe[start + i];
    /* The window binds the locals for the arms, as OP_SCOPE_EVAL does. */
    if (ray_env_scope_bind((const int64_t*)ray_data(syms), (int32_t)syms->len,
                           &vm.ps[vm.fp], &vm.rows[vm.fp], vm.fn) != RAY_OK) {
        ray_release(cond);
        if (targs_obj) ray_release(targs_obj);
        goto vm_error_limit;
    }
    ray_env_mark_eval_window();
    ray_t *res = ray_cond_fn(targs, nargs);
    ray_release(cond);
    if (targs_obj) ray_release(targs_obj);
    if (!res || RAY_IS_ERR(res)) { vm_err_obj = res ? res : ray_error("oom", NULL); goto vm_error; }
    ray_t *before[256];
    int64_t nsync = syms->len < 256 ? syms->len : 256;
    for (int64_t i = 0; i < nsync; i++) before[i] = LOCAL(i);
    ray_t *serr = ray_env_scope_sync((const int64_t*)ray_data(syms), (int32_t)syms->len, &vm.ps[vm.fp]);
    if (RAY_UNLIKELY(serr != NULL)) { vm_err_obj = vm_window_sync_failed(serr, res); goto vm_error; }
    for (int64_t i = 0; i < nsync; i++) if (LOCAL(i) != before[i]) LROWS(i) = 2;
    PUSHR(res, 0);
    ip += offset;
    DISPATCH();
}

op_symhead: {
    if (RAY_LIKELY(!PEEK() || PEEK()->type != -RAY_SYM)) { ip += 6; DISPATCH(); }
    /* out of line: the call replaces the head on the stack */
    ray_t *err = vm_symhead_call(code + ip, cpool, &vm.ps[vm.fp], &vm.rows[vm.fp], vm.fn,
                                 ip - 1, &vm.ps[vm.sp - 1], &vm.rows[vm.sp - 1]);
    if (RAY_UNLIKELY(err != NULL)) { vm.sp--; vm_err_obj = err; goto vm_error; }
    ip += 6 + (int16_t)((code[ip + 4] << 8) | code[ip + 5]);
    DISPATCH();
}

op_clearenv: {
    vm_clear_slots(&vm.ps[vm.fp + code[ip]], code[ip + 1]);
    ip += 2;
    DISPATCH();
}

op_loadenvc: {
    uint16_t idx = (uint16_t)((code[ip] << 8) | code[ip + 1]);
    ip += 2;
    if (vm.sp >= VM_STACK_SIZE) goto vm_error_limit;
    ray_t *err = vm_load_shadowed(cpool[idx], &vm.ps[vm.fp], &vm.rows[vm.fp],
                                  &vm.ps[vm.sp], &vm.rows[vm.sp]);
    if (RAY_UNLIKELY(err != NULL)) { vm_err_obj = err; goto vm_error; }
    vm.sp++;
    DISPATCH();
}

op_jmpf: {
    int16_t offset = (int16_t)((code[ip] << 8) | code[ip + 1]);
    ip += 2;
    ray_t *cond = POP();
    if (cond && !ray_is_atom(cond)) {
        /* a vector tested whole, or a condition over a query's rows
         * (vm_cond_test, out of line) */
        ray_t* err = NULL;
        int t = vm_cond_test(cond, &err);   /* consumes cond */
        if (err) { vm_err_obj = err; goto vm_error; }
        if (!t) ip += offset;
        DISPATCH();
    }
    int truthy = is_truthy(cond);
    ray_release(cond);
    if (!truthy) ip += offset;
    DISPATCH();
}

/* The builtin call handlers, as macros: each opcode's handler and its
 * profiled twin (the *_prof labels below, reached when the call profiler
 * is on) differ only in how they apply the builtin.  The twin's entry is
 * the handler's first test, so the hot handler keeps its own registers. */
#define VM_CALL1(APPLY) {                                                   \
    ray_t *arg = POP();                                                     \
    /* an array of one: rowwise_apply reads one flag per argument */        \
    uint8_t arg_rows_v[1] = { POPPED_ROWS() };                              \
    uint8_t arg_rows = arg_rows_v[0];                                       \
    ray_t *fn_obj = POP();                                                  \
    if (RAY_UNLIKELY(fn_is_restricted(fn_obj))) {                           \
        ray_release(arg);                                                   \
        ray_release(fn_obj);                                                \
        vm_err_obj = ray_error("access", "restricted");                     \
        goto vm_error;                                                      \
    }                                                                       \
    /* Materialise lazy args for non-lazy-aware fns.  arg is an owned ref   \
     * (POPped from VM stack); ray_lazy_materialize consumes it. */         \
    if (!(fn_obj->attrs & RAY_FN_LAZY_AWARE) && arg && ray_is_lazy(arg)) {  \
        arg = ray_lazy_materialize(arg);                                    \
        if (!arg || RAY_IS_ERR(arg)) {                                      \
            ray_release(fn_obj);                                            \
            vm_err_obj = arg ? arg : ray_error("type", "lambda: a lazy argument answered no value");               \
            goto vm_error;                                                  \
        }                                                                   \
    }                                                                       \
    RAY_ASSERT_VALUE(arg);                                                  \
    ray_t *result = RAY_UNLIKELY(fn_obj->type == RAY_UNARY &&               \
                                 (fn_obj->attrs & RAY_FN_ROWWISE))          \
        ? rowwise_apply(RAY_UNARY, (void*)(uintptr_t)fn_obj->i64, &arg,     \
                        arg_rows_v, 1) : NULL;   /* per row in a query */    \
    bool rowwise_done = result != NULL;                                     \
    if (!result && arg_rows == 1 && fn_obj->type == RAY_UNARY &&            \
        vm_fn_is_edge(fn_obj->i64))   /* first / last (#1673) */            \
        result = ray_query_edge_value((void*)(uintptr_t)fn_obj->i64, arg,   \
                                      arg_rows);                            \
    if (!result) result = APPLY;                                            \
    uint8_t result_rows = rowwise_done ? 1                                  \
        : arg_rows && vm_fn_rowwise(fn_obj) ? arg_rows : 0;                 \
    ray_release(arg);                                                       \
    ray_release(fn_obj);                                                    \
    if (RAY_IS_ERR(result)) { vm_err_obj = result; goto vm_error; }        \
    PUSHR(result, result_rows);                                             \
    DISPATCH();                                                             \
}

#define VM_CALL2(APPLY) {                                                   \
    ray_t *right = POP();                                                   \
    uint8_t right_rows = POPPED_ROWS();                                     \
    ray_t *left = POP();                                                    \
    uint8_t left_rows = POPPED_ROWS();                                      \
    ray_t *fn_obj = POP();                                                  \
    if (RAY_UNLIKELY(fn_is_restricted(fn_obj))) {                           \
        ray_release(left);                                                  \
        ray_release(right);                                                 \
        ray_release(fn_obj);                                                \
        vm_err_obj = ray_error("access", "restricted");                     \
        goto vm_error;                                                      \
    }                                                                       \
    uint8_t result_rows = 0;                                                \
    ray_t *result = APPLY;                                                  \
    ray_release(fn_obj);                                                    \
    if (RAY_IS_ERR(result)) { vm_err_obj = result; goto vm_error; }        \
    PUSHR(result, result_rows);                                             \
    DISPATCH();                                                             \
}

#define VM_CALLN(APPLY) {                                                   \
    uint8_t n = code[ip++];                                                 \
    if (n > 64) goto vm_error;                                              \
    ray_t *fn_args[64];                                                     \
    uint8_t args_rows = 0;                                                  \
    uint8_t argn_rows[64];                                                  \
    for (int32_t i = n - 1; i >= 0; i--) {                                  \
        fn_args[i] = POP();                                                 \
        argn_rows[i] = POPPED_ROWS();                                       \
        args_rows = vrows_join(args_rows, argn_rows[i]);                    \
    }                                                                       \
    ray_t *fn_obj = POP();                                                  \
    if (RAY_UNLIKELY(fn_is_restricted(fn_obj))) {                           \
        for (int32_t i = 0; i < n; i++) ray_release(fn_args[i]);            \
        ray_release(fn_obj);                                                \
        vm_err_obj = ray_error("access", "restricted");                     \
        goto vm_error;                                                      \
    }                                                                       \
    ray_vary_fn fn = (ray_vary_fn)(uintptr_t)fn_obj->i64;                   \
    if (!(fn_obj->attrs & RAY_FN_LAZY_AWARE)) {                             \
        ray_t* err = materialize_owned_args(fn_args, n);                    \
        if (err) { ray_release(fn_obj); vm_err_obj = err; goto vm_error; }  \
    }                                                                       \
    ray_t *result = RAY_UNLIKELY(fn_obj->attrs & RAY_FN_ROWWISE)            \
        ? rowwise_apply(RAY_VARY, (void*)fn, fn_args, argn_rows, n) : NULL; \
    bool rowwise_done = result != NULL;   /* per row in a query (#1594) */  \
    if (!result) result = ray_sig_note(ray_fn_name(fn_obj), APPLY);        \
    uint8_t result_rows = rowwise_done ? 1                                  \
        : args_rows && vm_fn_rowwise(fn_obj) ? args_rows : 0;               \
    for (int32_t i = 0; i < n; i++)                                         \
        ray_release(fn_args[i]);                                            \
    ray_release(fn_obj);                                                    \
    if (RAY_IS_ERR(result)) { vm_err_obj = result; goto vm_error; }        \
    PUSHR(result, result_rows);                                             \
    DISPATCH();                                                             \
}

op_call1r:
    /* A builtin a closure body resolved when it ran: OP_CALL1 while the
     * name still holds a unary builtin, the general call (which reads
     * the argument count operand) otherwise, the generic null included,
     * since the general call applies the tree walker's null rule. */
    if (RAY_UNLIKELY(!vm.ps[vm.sp - 2] || vm.ps[vm.sp - 2]->type != RAY_UNARY ||
                     RAY_IS_NULL(vm.ps[vm.sp - 1])))
        goto op_callf;
    c1_at = ip - 1;
    ip++;
    goto op_call1_run;
op_call1:
    c1_at = ip - 1;
op_call1_run:
    /* The head was a unary builtin when the body compiled (OP_LOADB, or a
     * closure's OP_CALL1R); a name rebound since then to anything else
     * takes the general call. */
    if (RAY_UNLIKELY(vm.ps[vm.sp - 2]->type != RAY_UNARY)) { cf_n = 1; cf_at = ip - 1; goto op_callf_n; }
    /* eval reached through a name (#2785): the general call, which opens
     * the window the call site recorded */
    if (RAY_UNLIKELY((void*)(uintptr_t)vm.ps[vm.sp - 2]->i64 == (void*)ray_eval_builtin_fn) &&
        ray_bc_window(LAMBDA_BC(vm.fn), c1_at) >= 0) { cf_n = 1; cf_at = c1_at; goto op_callf_n; }
    if (RAY_UNLIKELY(ray_callprof_on())) goto op_call1_prof;
    VM_CALL1(vm_apply_unary(fn_obj, arg))

op_call2r:
    /* OP_CALL2 for a resolved binary builtin, with the same rows in and
     * out as a baked call; the general call when the name holds anything
     * else. */
    if (RAY_UNLIKELY(!vm.ps[vm.sp - 3] || vm.ps[vm.sp - 3]->type != RAY_BINARY)) goto op_callf;
    ip++;
    if (RAY_UNLIKELY(ray_callprof_on())) goto op_call2_prof;
    VM_CALL2(vm_call_binary(fn_obj, left, right, left_rows, right_rows, &result_rows))

op_call2:
    if (RAY_UNLIKELY(vm.ps[vm.sp - 3]->type != RAY_BINARY)) { cf_n = 2; cf_at = ip - 1; goto op_callf_n; }
    if (RAY_UNLIKELY(ray_callprof_on())) goto op_call2_prof;
    {
        /* A baked + - * < > == on two plain, non-null I64 atoms is computed
         * here, without the builtin's dispatch.  The exact function pointer
         * is tested, so a rebound name takes the general call.  An operand
         * carrying a query's rows (a column's first in a helper the query
         * calls) takes the general call too: the result keeps the rows
         * there, and a row-wise builtin after it (format) renders row by
         * row.  + - * write the result into the left operand when this
         * stack slot holds its only reference: nothing else can see the
         * atom, and its block is reused instead of a new one.  Not while
         * counts are atomic (pool workers and the thread dispatching to
         * them): workers count a shared atom, a global say, at the same
         * time, and a plain read of its count would race their updates. */
        ray_t *r_ = vm.ps[vm.sp - 1], *l_ = vm.ps[vm.sp - 2], *f_ = vm.ps[vm.sp - 3];
        if ((uintptr_t)l_ > 31 && (uintptr_t)r_ > 31 && !RAY_IS_NULL(l_) && !RAY_IS_NULL(r_) &&
            l_->type == -RAY_I64 && r_->type == -RAY_I64 && !(l_->attrs | r_->attrs) &&
            l_->i64 != NULL_I64 && r_->i64 != NULL_I64 &&
            !(vm.rows[vm.sp - 1] | vm.rows[vm.sp - 2]) && !(f_->attrs & RAY_FN_RESTRICTED)) {
            ray_binary_fn bf_ = (ray_binary_fn)(uintptr_t)f_->i64;
            /* uint64 wrap, as ray_add_fn / ray_sub_fn / ray_mul_fn compute it */
            uint64_t a_ = (uint64_t)l_->i64, b_ = (uint64_t)r_->i64;
            int kind_ = 0;   /* 1: an I64 result, 2: a BOOL result */
            int64_t v_ = 0;
            if      (bf_ == ray_add_fn) { kind_ = 1; v_ = (int64_t)(a_ + b_); }
            else if (bf_ == ray_sub_fn) { kind_ = 1; v_ = (int64_t)(a_ - b_); }
            else if (bf_ == ray_mul_fn) { kind_ = 1; v_ = (int64_t)(a_ * b_); }
            else if (bf_ == ray_lt_fn)  { kind_ = 2; v_ = l_->i64 < r_->i64; }
            else if (bf_ == ray_gt_fn)  { kind_ = 2; v_ = l_->i64 > r_->i64; }
            else if (bf_ == (ray_binary_fn)ray_eq_fn) { kind_ = 2; v_ = l_->i64 == r_->i64; }
            if (kind_) {
                ray_t *res_;
                if (kind_ == 1 && !ray_rc_sync && l_->rc == 1) {
                    l_->i64 = v_;
                    res_ = l_;
                    ray_release(r_);
                } else {
                    res_ = kind_ == 1 ? make_i64(v_) : make_bool((uint8_t)v_);
                    if (!res_ || RAY_IS_ERR(res_)) {
                        if (res_) ray_error_free(res_);
                        goto op_call2_slow;
                    }
                    ray_release(l_);
                    ray_release(r_);
                }
                ray_release(f_);
                vm.sp -= 3;
                PUSH(res_);
                DISPATCH();
            }
        }
    }
op_call2_slow:
    VM_CALL2(vm_call_binary(fn_obj, left, right, left_rows, right_rows, &result_rows))

op_callnr: {
    /* OP_CALLN for a resolved variadic builtin; the general call when the
     * name holds anything else. */
    uint8_t nr = code[ip];
    if (RAY_UNLIKELY(nr > 64 || !vm.ps[vm.sp - 1 - nr] || vm.ps[vm.sp - 1 - nr]->type != RAY_VARY)) goto op_callf;
    goto op_calln;
}

op_calln:
    if (RAY_UNLIKELY(code[ip] > 64 || vm.ps[vm.sp - 1 - code[ip]]->type != RAY_VARY)) goto op_callf;
    if (RAY_UNLIKELY(ray_callprof_on())) goto op_calln_prof;
    VM_CALLN(fn(fn_args, n))

op_pathget: {
    /* A dotted name whose head is a local: the head was loaded as the name
     * alone loads (compile_dotted_local); walk the rest. */
    uint16_t pidx = (uint16_t)((code[ip] << 8) | code[ip + 1]);
    ip += 2;
    ray_t *phead = POP();
    ray_t *pname = cpool[pidx];
    ray_t *pv = ray_env_path_get(phead, pname->i64);
    ray_release(phead);
    if (RAY_UNLIKELY(!pv)) {
        vm_err_obj = undefined_name_error(pname->i64);
        goto vm_error;
    }
    if (RAY_IS_ERR(pv)) { vm_err_obj = pv; goto vm_error; }
    PUSHR(pv, 0);
    DISPATCH();
}

op_pathgetb: {
    uint16_t pidx = (uint16_t)((code[ip] << 8) | code[ip + 1]);
    ip += 2;
    ray_t *spec = cpool[pidx];
    const int64_t *sp = (const int64_t *)ray_data(spec);
    int ns = (int)spec->len - 2;
    ray_t *bv[PATHGETB_MAX];
    int64_t bi[PATHGETB_MAX];
    int nb = 0;
    for (int k = ns - 1; k >= 0; k--) bv[k] = POP();
    for (int k = 0; k < ns; k++)   /* an unbound slot: no binding */
        if (bv[k]) { bi[nb] = sp[2 + k]; bv[nb] = bv[k]; nb++; }
    ray_t *ph = sp[1] ? POP() : NULL;
    uint8_t prows = 0;   /* the head's row flag, as OP_RESOLVE pushes it */
    /* no binding: no table is passed, none of which is read */
    const int64_t *pbi = nb ? bi : NULL;
    ray_t *pv = sp[1] ? ray_env_path_get_bound(ph, sp[0], pbi, bv, nb)
                      : ray_env_resolve_bound(sp[0], &prows, pbi, bv, nb);
    if (ph) ray_release(ph);
    for (int k = 0; k < nb; k++) ray_release(bv[k]);
    if (RAY_UNLIKELY(!pv)) {
        vm_err_obj = undefined_name_error(sp[0]);
        goto vm_error;
    }
    if (RAY_IS_ERR(pv)) { vm_err_obj = pv; goto vm_error; }
    PUSHR(pv, prows);
    DISPATCH();
}

op_callf:
    cf_n = code[ip++];
    cf_at = ip - 2;
op_callf_n: {
    uint8_t n = cf_n;
    if (n > 64) goto vm_error;
    ray_t *fn_args[64];
    uint8_t arg_rows[64];
    uint8_t args_any = 0;
    uint64_t args_bits = 0;
    for (int32_t i = n - 1; i >= 0; i--) {
        fn_args[i] = POP();
        arg_rows[i] = POPPED_ROWS();
        args_any = vrows_join(args_any, arg_rows[i]);
        if (arg_rows[i] == 1) args_bits |= UINT64_C(1) << i;
    }
    ray_t *fn_obj = POP();

    /* Compiled lambda: push frame, switch to callee bytecode.  A lambda
     * made inside a query stays on the tree walker (see call_lambda_impl),
     * and a trusted one called by restricted code goes there too, to run
     * lifted in a frame of its own (lambda_lifts). */
    if (fn_obj->type == RAY_LAMBDA && !lambda_lifts(fn_obj)) {
        if (lambda_wants_compile(fn_obj))
            lambda_compile(fn_obj);

        if (LAMBDA_IS_COMPILED(fn_obj)) {
            /* All checks before any VM state mutation.
             * Stack limits take priority over arity (safety first). */
            int64_t pcnt = ray_len(LAMBDA_PARAMS(fn_obj));
            int32_t callee_locals = LAMBDA_NLOCALS(fn_obj);
            if (vm.rp >= VM_STACK_SIZE ||
                vm.sp + callee_locals >= VM_STACK_SIZE) {
                for (int32_t i = 0; i < n; i++)
                    if (fn_args[i]) ray_release(fn_args[i]);
                ray_release(fn_obj);
                goto vm_error_limit;
            }
            if (n != pcnt) {
                for (int32_t i = 0; i < n; i++)
                    if (fn_args[i]) ray_release(fn_args[i]);
                ray_release(fn_obj);
                vm_err_obj = ray_error("arity", "expected %" PRId64 " args, got %d", pcnt, n);
                goto vm_error;
            }

            /* Push return frame */
            vm.rs[vm.rp++] = (vm_ctx_t){ .fn = vm.fn, .fp = vm.fp, .ip = ip };

            /* Set up new frame */
            vm.fn = fn_obj;  /* takes ownership of stack ref */
            __VM->lib_clean = (fn_obj->attrs & RAY_FN_LIB_CLEAN) != 0;
            vm.fp = vm.sp;
            vm.sp += callee_locals;
            n_locals = callee_locals;

            /* Bind parameters */
            int64_t bind = pcnt < n ? pcnt : n;
            for (int64_t i = 0; i < bind; i++) {
                LOCAL(i) = fn_args[i];  /* transfer ownership from args */
                LROWS(i) = arg_rows[i];
            }
            for (int32_t i = (int32_t)bind; i < callee_locals; i++) {
                LOCAL(i) = NULL;
                LROWS(i) = 0;
            }
            for (int64_t i = bind; i < n; i++)
                ray_release(fn_args[i]);  /* excess args */

            /* Check for Ctrl-C interrupt on each compiled call */
            if (EVAL_INTERRUPTED()) goto vm_error_cancel;

            /* Switch to callee bytecode */
            code = (uint8_t *)ray_data(LAMBDA_BC(fn_obj));
            cpool = (ray_t **)ray_data(LAMBDA_CONSTS(fn_obj));
            ip = 0;
            DISPATCH();
        }
    }

    /* Non-lambda or uncompiled: dispatch by type */
    {
        ray_t *result;
        int8_t lambda_rows = -1;
        bool rowwise_done = false;   /* an element-wise builtin applied per row (#1594) */
        int32_t prof_frame = -1;
        if (RAY_UNLIKELY(ray_callprof_on())) prof_frame = ray_callprof_enter_vm(vm.fn, ip - 1);
        /* eval or resolve reached through a name (#2785): the window of
         * this frame's locals the call site recorded, as eval by its own
         * name opens (OP_SCOPE_EVAL) */
        ray_t *cwin = RAY_UNLIKELY(vm_fn_reads_names(fn_obj)) ? vm_call_window(vm.fn, cf_at, cpool) : NULL;
        if (RAY_UNLIKELY(cwin != NULL)) {
            if (ray_env_scope_bind((const int64_t*)ray_data(cwin), (int32_t)cwin->len,
                                   &vm.ps[vm.fp], &vm.rows[vm.fp], vm.fn) != RAY_OK) {
                for (int32_t i = 0; i < n; i++) ray_release(fn_args[i]);
                ray_release(fn_obj);
                goto vm_error_limit;
            }
            /* not marked as an eval window: what lies below stays visible
             * to the text, as it was with no window, so a lambda made in a
             * form still reads that form's locals (#2785) */
        }
        switch (fn_obj->type) {
        case RAY_UNARY:
            if (fn_is_restricted(fn_obj)) { for (int32_t i = 0; i < n; i++) ray_release(fn_args[i]); result = ray_error("access", "restricted"); break; }
            {
            ray_unary_fn unary = (ray_unary_fn)(uintptr_t)fn_obj->i64;
            ray_binary_fn binary = unary_binary_overload(unary);
            if (n == 2 && binary) {
                for (int32_t i = 0; i < 2; i++) {
                    if (fn_args[i] && ray_is_lazy(fn_args[i])) {
                        fn_args[i] = ray_lazy_materialize(fn_args[i]);
                        if (!fn_args[i] || RAY_IS_ERR(fn_args[i])) {
                            result = fn_args[i] ? fn_args[i] : ray_error("type", "call: an argument answered no value");
                            fn_args[i] = NULL;
                            ray_release(fn_args[1 - i]);
                            goto unary_done;
                        }
                    }
                }
                result = (is_collection(fn_args[0]) || is_collection(fn_args[1]))
                       ? minmax_map(binary, fn_args[0], fn_args[1])
                       : binary(fn_args[0], fn_args[1]);
                ray_release(fn_args[0]);
                ray_release(fn_args[1]);
                goto unary_done;
            }
            if (n != 1) { for (int32_t i = 0; i < n; i++) ray_release(fn_args[i]); result = ray_sig_arity(ray_fn_name(fn_obj), "1", n); break; }
            /* fn_args[0] is an owned ref (POPped from VM stack); materialise
             * consumes it — no extra ray_release after the call. */
            if (!(fn_obj->attrs & RAY_FN_LAZY_AWARE) && fn_args[0] && ray_is_lazy(fn_args[0])) {
                fn_args[0] = ray_lazy_materialize(fn_args[0]); /* consumes owned ref */
                if (!fn_args[0] || RAY_IS_ERR(fn_args[0])) { result = fn_args[0] ? fn_args[0] : ray_error("type", "call: a lazy argument answered no value"); fn_args[0] = NULL; break; }
            }
            if (RAY_UNLIKELY(fn_obj->attrs & RAY_FN_ROWWISE) &&
                (result = rowwise_apply(RAY_UNARY, (void*)(uintptr_t)unary, fn_args, arg_rows, 1)) != NULL) {
                ray_release(fn_args[0]);
                rowwise_done = true;
                break;
            }
            /* first / last of the query's rows skip nulls (#1673) */
            if (arg_rows[0] == 1 && vm_fn_is_edge((int64_t)(uintptr_t)unary) &&
                (result = ray_query_edge_value((void*)(uintptr_t)unary, fn_args[0], arg_rows[0])) != NULL) {
                ray_release(fn_args[0]);
                break;
            }
            /* The generic null: only nil?, type and ser take it, as on the
             * tree walker and in OP_CALL1. */
            if (RAY_UNLIKELY(RAY_IS_NULL(fn_args[0])))
                result = (unary == (ray_unary_fn)ray_nil_fn || unary == (ray_unary_fn)ray_type_fn ||
                          unary == (ray_unary_fn)ray_ser_fn) ? unary(fn_args[0]) : ray_error("type", "%s: the generic null is not an argument; only nil?, type and ser take it", ray_fn_name(fn_obj));
            else if ((fn_obj->attrs & RAY_FN_ATOMIC) && fn_args[0] && fn_args[0]->type >= 0)
                result = atomic_map_unary(unary, fn_args[0]);
            else
                result = unary(fn_args[0]);
            ray_release(fn_args[0]);
unary_done:
            break;
            }
        case RAY_BINARY:
            if (fn_is_restricted(fn_obj)) { for (int32_t i = 0; i < n; i++) ray_release(fn_args[i]); result = ray_error("access", "restricted"); break; }
            if (n > 2 && n <= 64 && (ray_binary_fn)(uintptr_t)fn_obj->i64 == (ray_binary_fn)ray_concat_fn &&
                ray_active_query_table()) {
                /* A query's concat takes several operands: compiled code
                 * joins them left to right with the binary step, as the
                 * interpreter does (#1592). */
                uint8_t acc_rows = 0;
                result = vm_concat_fold(fn_obj, fn_args, n, args_bits, &acc_rows);
                lambda_rows = acc_rows;
                break;
            }
            if (n != 2) { for (int32_t i = 0; i < n; i++) ray_release(fn_args[i]); result = ray_sig_arity(ray_fn_name(fn_obj), "2", n); break; }
            /* fn_args[0/1] are owned refs (POPped from VM stack); materialise
             * consumes them — no extra ray_release after each call. */
            if (!(fn_obj->attrs & RAY_FN_LAZY_AWARE)) {
                if (fn_args[0] && ray_is_lazy(fn_args[0])) {
                    fn_args[0] = ray_lazy_materialize(fn_args[0]); /* consumes owned ref */
                    if (!fn_args[0] || RAY_IS_ERR(fn_args[0])) { result = fn_args[0] ? fn_args[0] : ray_error("type", "call: a lazy argument answered no value"); fn_args[0] = NULL; ray_release(fn_args[1]); fn_args[1] = NULL; break; }
                }
                if (fn_args[1] && ray_is_lazy(fn_args[1])) {
                    fn_args[1] = ray_lazy_materialize(fn_args[1]); /* consumes owned ref */
                    if (!fn_args[1] || RAY_IS_ERR(fn_args[1])) { result = fn_args[1] ? fn_args[1] : ray_error("type", "call: a lazy argument answered no value"); ray_release(fn_args[0]); fn_args[0] = NULL; fn_args[1] = NULL; break; }
                }
            }
            /* The same path as OP_CALL2: the elementwise map for an atomic
             * builtin, the query text rule for concat, the row provenance
             * join.  A closure body reaches here for every builtin it names,
             * since it resolves them when it runs. */
            {
                uint8_t bin_rows = 0;
                result = vm_call_binary(fn_obj, fn_args[0], fn_args[1],
                                        (uint8_t)(args_bits & 1), (uint8_t)((args_bits >> 1) & 1), &bin_rows);
                fn_args[0] = fn_args[1] = NULL;   /* consumed */
                lambda_rows = bin_rows ? 1 : 0;   /* reported below as the result's flag */
            }
            break;
        case RAY_VARY:
            if (fn_is_restricted(fn_obj)) { for (int32_t i = 0; i < n; i++) ray_release(fn_args[i]); result = ray_error("access", "restricted"); break; }
            if (!(fn_obj->attrs & RAY_FN_LAZY_AWARE)) {
                result = materialize_owned_args(fn_args, n);
                if (result) break;
            }
            result = RAY_UNLIKELY(fn_obj->attrs & RAY_FN_ROWWISE)
                ? rowwise_apply(RAY_VARY, (void*)(uintptr_t)fn_obj->i64, fn_args, arg_rows, n) : NULL;
            rowwise_done = result != NULL;
            if (!result) result = ((ray_vary_fn)(uintptr_t)fn_obj->i64)(fn_args, n);
            for (int32_t i = 0; i < n; i++) ray_release(fn_args[i]);
            break;
        case RAY_LAMBDA: {
            /* An uncompiled lambda (a closure): interpreted, with the
             * arguments' row provenance when a query is active.  A trusted
             * lambda under restriction also comes here, compiled or not. */
            bool in_query = ray_active_query_table() != NULL;
            result = call_lambda_impl(fn_obj, fn_args, n, in_query, args_bits, NULL, true, &lambda_rows);
            for (int32_t i = 0; i < n; i++) ray_release(fn_args[i]);
            break;
        }
        default: {
            /* no function: the builtin a column's name hides, or the error */
            vm_head_call_t hc = vm_call_not_callable(fn_obj, vm.fn, cf_at, fn_args, arg_rows, n);
            result = hc.val;
            rowwise_done = hc.rows;
            break;
        }
        }
        if (RAY_UNLIKELY(prof_frame >= 0)) ray_callprof_exit(prof_frame);
        if (RAY_UNLIKELY(cwin != NULL)) {
            /* the window's names synced back into the slots, as
             * OP_SCOPE_END does */
            ray_t *before[256];
            int64_t nsync = cwin->len < 256 ? cwin->len : 256;
            for (int64_t i = 0; i < nsync; i++) before[i] = LOCAL(i);
            ray_t *serr = ray_env_scope_sync((const int64_t*)ray_data(cwin), (int32_t)cwin->len, &vm.ps[vm.fp]);
            if (RAY_UNLIKELY(serr != NULL)) {
                if (result && !RAY_IS_ERR(result)) ray_release(result);
                else if (result) ray_error_free(result);
                result = serr;
            }
            for (int64_t i = 0; i < nsync; i++) if (LOCAL(i) != before[i]) LROWS(i) = 2;
        }
        uint8_t result_rows = rowwise_done ? 1
            : fn_obj->type == RAY_LAMBDA ? vrows_from(lambda_rows)
            : fn_obj->type == RAY_BINARY ? (uint8_t)(lambda_rows == 1)
            : args_any && (fn_obj->type == RAY_UNARY || fn_obj->type == RAY_VARY) &&
              vm_fn_rowwise(fn_obj) ? args_any : 0;
        ray_release(fn_obj);
        if (RAY_IS_ERR(result)) { vm_err_obj = result; goto vm_error; }
        PUSHR(result, result_rows);
        DISPATCH();
    }
}

op_calls: {
    /* Pure self-recursion can bypass every other checkpoint. Check the
     * first call and every 64th thereafter, counting calls so even a
     * shallow tree checks regularly. Args are still on the caller's stack. */
    if (RAY_UNLIKELY(--self_calls == 0)) {
        self_calls = 64;
        if (EVAL_INTERRUPTED()) goto vm_error_cancel;
    }

    /* Self-recursive call — lean path matching rayforce 1.
     * No fn object on stack. Args are already at sp-argc..sp.
     * Push return frame, set fp so args become locals, extend for extra locals. */
    uint8_t argc = code[ip++];

    /* Stack overflow guard */
    if (RAY_UNLIKELY(vm.rp >= VM_STACK_SIZE)) goto vm_error_limit;
    if (RAY_UNLIKELY(vm.sp + n_locals >= VM_STACK_SIZE)) goto vm_error_limit;

    /* Push return frame (fn=NULL signals self-call to OP_RET) */
    vm.rs[vm.rp++] = (vm_ctx_t){ .fn = NULL, .fp = vm.fp, .ip = ip };

    /* Args on stack become the new frame's first locals.
     * Compiler guarantees argc == param count, so argc <= n_locals. */
    vm.fp = vm.sp - argc;

    /* Extend stack for extra locals beyond params (let bindings etc.) */
    for (int32_t i = argc; i < n_locals; i++) {
        vm.rows[vm.sp] = 0;
        vm.ps[vm.sp++] = NULL;
    }

    ip = 0;
    DISPATCH();
}

op_calld: {
    /* Dynamic dispatch: evaluate AST directly via ray_eval */
    uint8_t n = code[ip++];
    if (n == 0) {
        /* n=0: the AST itself is on the stack, eval it directly */
        ray_t *ast = POP();
        ray_t *result = RAY_UNLIKELY(ray_callprof_on()) ? vm_prof_eval(ast, vm.fn, ip - 1) : ray_eval(ast);
        ray_release(ast);
        if (RAY_IS_ERR(result)) { vm_err_obj = result; goto vm_error; }
        PUSHR(result, vrows_from(g_eval_rows));
        DISPATCH();
    }
    /* n>0: build call list and eval */
    ray_t *fn_args[64];
    for (int32_t i = n - 1; i >= 0; i--)
        fn_args[i] = POP();
    ray_t *fn_obj = POP();

    ray_t *call_list = ray_alloc((n + 1) * sizeof(ray_t *));
    if (!call_list || RAY_IS_ERR(call_list)) {
        for (int32_t i = 0; i < n; i++) ray_release(fn_args[i]);
        ray_release(fn_obj);
        goto vm_error;
    }
    call_list->type = RAY_LIST;
    call_list->len = n + 1;
    ray_t **elems = (ray_t **)ray_data(call_list);
    elems[0] = fn_obj;
    for (int32_t i = 0; i < n; i++)
        elems[i + 1] = fn_args[i];

    ray_t *result = RAY_UNLIKELY(ray_callprof_on()) ? vm_prof_eval(call_list, vm.fn, ip - 1)
                                                    : ray_eval(call_list);
    ray_release(call_list);
    if (RAY_IS_ERR(result)) { vm_err_obj = result; goto vm_error; }
    PUSHR(result, vrows_from(g_eval_rows));
    DISPATCH();
}

op_ret: {
    ray_t *result;
    uint8_t result_rows = 0;
    bool from_stack = (vm.sp > vm.fp + n_locals);
    if (from_stack) {
        result = POP();
        result_rows = POPPED_ROWS();
        ray_retain(result);  /* prevent free during cleanup if aliased in locals */
    } else {
        result = RAY_NULL_OBJ;
    }

    /* Clean up current frame — release all locals and leftover stack slots */
    while (vm.sp > vm.fp) {
        ray_t *v = vm.ps[--vm.sp];
        if (v) ray_release(v);
    }
    /* Undo protective retain — POP's reference is the caller's ownership */
    if (from_stack) ray_release(result);

    if (vm.rp == 0) {
        /* Top-level return */
        if (out_rows) *out_rows = result_rows;
        ray_release(vm.fn);
        __VM->lambda_depth--;
#undef vm
        vm_exec_put(vm_block);
        return result;  /* caller owns the POP'd reference */
#define vm (*vmp)
    }

    /* Pop return frame */
    vm.rp--;
    vm.fp = vm.rs[vm.rp].fp;
    ip = vm.rs[vm.rp].ip;
    if (vm.rs[vm.rp].fn) {
        /* Normal call: restore caller's function */
        ray_release(vm.fn);
        vm.fn = vm.rs[vm.rp].fn;
        __VM->lib_clean = (vm.fn->attrs & RAY_FN_LIB_CLEAN) != 0;
        code = (uint8_t *)ray_data(LAMBDA_BC(vm.fn));
        cpool = (ray_t **)ray_data(LAMBDA_CONSTS(vm.fn));
        n_locals = LAMBDA_NLOCALS(vm.fn);
    }
    /* Self-call (fn==NULL): vm.fn/code/cpool/n_locals are already correct */
    PUSHR(result, result_rows);
    DISPATCH();
}

op_trapv:   /* the handler is a plain value: it reads no error value */
op_trap: {
    bool value = code[ip - 1] == OP_TRAPV;
    int16_t offset = (int16_t)((code[ip] << 8) | code[ip + 1]);
    ip += 2;
    if (vm.tp >= VM_TRAP_SIZE) goto vm_error_limit;
    vm.ts[vm.tp++] = (vm_trap_t){
        .rp = vm.rp, .sp = vm.sp, .handler_ip = ip + offset,
        .fn = vm.fn, .fp = vm.fp, .n_locals = n_locals,
        .scope_depth = ray_env_scope_depth(), .value = value,
        .row_reads = vm_trap_mark()
    };
    ray_retain(vm.fn);
    DISPATCH();
}

op_trap_end: {
    /* The body's value runs under the trap when it is lazy, as
     * ray_try_finish runs it (#2053). */
    if (RAY_UNLIKELY((uintptr_t)PEEK() > 31 && PEEK()->type == RAY_LAZY)) {
        ray_t* lazy = POP();
        uint8_t lazy_rows = POPPED_ROWS();
        ray_t* v = ray_lazy_materialize(lazy);   /* consumes the handle */
        if (!v) v = ray_error("oom", NULL);
        if (RAY_IS_ERR(v)) { vm_err_obj = v; goto vm_error; }
        PUSHR(v, lazy_rows);
    }
    if (vm.tp > 0) {
        vm.tp--;
        ray_release(vm.ts[vm.tp].fn);
    }
    DISPATCH();
}

op_tryh: {
    /* Stack: [.., handler, err_val] (err_val on top).  A callable handler
     * is invoked with the error; any other value is the fallback result. */
    ray_t* err_val = POP();
    ray_t* handler = POP();
    uint8_t handler_rows = POPPED_ROWS();
    int8_t result_rows = -1;
    /* the failed body's reads, dropped when the handler does not see the
     * error (vm_error_cleanup) */
    vm_tryh_drop(handler);
    ray_t* result = try_handle_rows(handler, err_val, vrows_to(handler_rows), &result_rows);  /* borrows both */
    ray_release(err_val);
    ray_release(handler);
    if (RAY_IS_ERR(result)) { vm_err_obj = result; goto vm_error; }
    PUSHR(result, vrows_from(result_rows));
    DISPATCH();
}

op_bindcaps: {
    /* The closure's captures become local slots (the compiled closure's
     * prologue): cpool[idx] holds (name, slot) pairs; each name is looked
     * up in the closure dict.  A name the dict lacks (a `let` that had not
     * run when the closure was made) leaves its slot empty, so a read of
     * it falls back to the global, as on the tree walker.  The capture's
     * row flag applies while the query frame the closure was made under
     * is the innermost one. */
    uint8_t idx = code[ip++];
    ray_t *pairs = cpool[idx];
    ray_t *cap = LAMBDA_CLOSURE(vm.fn);
    ray_t *ckeys = cap && cap->type == RAY_DICT ? ray_dict_keys(cap) : NULL;
    ray_t *cvals = cap && cap->type == RAY_DICT ? ray_dict_vals(cap) : NULL;
    if (!pairs || pairs->type != RAY_I64) goto vm_error_name;
    if (cap && (!ckeys || !cvals || ckeys->type != RAY_SYM || cvals->type != RAY_LIST || ckeys->len != cvals->len))
        goto vm_error_name;
    int64_t ncap = ckeys ? ckeys->len : 0;
    ray_t *flags = LAMBDA_CAPROWS(vm.fn);
    bool live = flags && flags->len == ncap && LAMBDA_CAPQ(vm.fn) &&
                LAMBDA_CAPQ(vm.fn) == ray_env_query_serial();
    const int64_t *pv = (const int64_t*)ray_data(pairs);
    for (int64_t i = 0, guess = 0; i + 1 < pairs->len; i += 2, guess++) {
        int64_t name = pv[i], slot = pv[i + 1];
        int64_t at = -1;
        if (guess < ncap && ray_read_sym(ray_data(ckeys), guess, RAY_SYM, ckeys->attrs) == name) at = guess;
        for (int64_t k = 0; at < 0 && k < ncap; k++)
            if (ray_read_sym(ray_data(ckeys), k, RAY_SYM, ckeys->attrs) == name) at = k;
        if (LOCAL(slot)) { ray_release(LOCAL(slot)); LOCAL(slot) = NULL; }
        LROWS(slot) = 0;
        if (at < 0) continue;
        ray_t *val = ((ray_t**)ray_data(cvals))[at];
        if (!val) continue;
        ray_retain(val);
        LOCAL(slot) = val;
        LROWS(slot) = live ? ((uint8_t*)ray_data(flags))[at] & (uint8_t)~RAY_CAP_COLUMN : 0;
    }
    DISPATCH();
}

op_mkclosure: {
    /* Stack: [.., template, names, slots].  A closure of the template:
     * it shares the template's bytecode, constants, debug map and locals
     * count, and captures the current frame's slots named by `names`, with
     * their row flags, which apply while the innermost query frame is the
     * one of now.  A slot still empty (its `let` has not run) is not
     * captured, as the tree walker would not bind it either; a lazy slot
     * is materialized first, into the slot too: a lazy handle is single-use
     * (materializing frees its graph in place), and the dict would hold a
     * dead handle after the closure's first call.  Rayfall text does not
     * reach here with one (call sites materialize lazy arguments), but a
     * caller of the C API can. */
    ray_t *slots = POP();
    ray_t *names = POP();
    ray_t *tmpl  = POP();
    /* A choice (compile_fn_template_at): when a name the body calls holds
     * eval or resolve now, the closure keeps every local, as eval by its
     * own name makes it (#2785), and binds them all (RAY_FN_CAPALL). */
    bool capall = false;
    ray_t *tmpl_ref = tmpl;   /* the reference popped: the choice's, if one */
    if (tmpl && tmpl->type == RAY_LIST) {
        /* every head a global builtin that stays one: the template, no look */
        ray_t **pe = (ray_t **)ray_data(tmpl);
        ray_t *hd = tmpl->len == 5 ? pe[3] : NULL;
        const int64_t *hs = hd && hd->type == RAY_I64 && hd->len >= 2 ? (const int64_t *)ray_data(hd) : NULL;
        if (hs && hs[1] == 0 &&
            __atomic_load_n(&hs[0], __ATOMIC_RELAXED) ==
                (int64_t)atomic_load_explicit(&g_builtin_epoch, memory_order_acquire))
            tmpl = pe[0];
        else
            capall = vm_mkclosure_pick(&tmpl, &names, &slots, &LOCAL(0), n_locals);
    }
    if (!tmpl || tmpl->type != RAY_LAMBDA || !names || names->type != RAY_SYM ||
        !slots || slots->type != RAY_I64 || names->len != slots->len) {
        ray_release(slots); ray_release(names); ray_release(tmpl_ref);
        goto vm_error;
    }
    int64_t ncap = names->len;
    ray_t *keys = ray_sym_vec_new(RAY_SYM_W64, ncap > 0 ? ncap : 1);
    ray_t *vals = ray_list_new(ncap > 0 ? ncap : 1);
    ray_t *flags = ray_vec_new(RAY_U8, ncap > 0 ? ncap : 1);
    ray_t *lam = ray_alloc(LAMBDA_SLOTS * sizeof(ray_t*));
    if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals) || !flags || RAY_IS_ERR(flags) || !lam || RAY_IS_ERR(lam)) {
        if (keys && RAY_IS_ERR(keys)) ray_error_free(keys); else if (keys) ray_release(keys);
        if (vals && RAY_IS_ERR(vals)) ray_error_free(vals); else if (vals) ray_release(vals);
        if (flags && RAY_IS_ERR(flags)) ray_error_free(flags); else if (flags) ray_release(flags);
        if (lam && RAY_IS_ERR(lam)) ray_error_free(lam); else if (lam) { lam->type = -RAY_I64; ray_release(lam); }
        ray_release(slots); ray_release(names); ray_release(tmpl_ref);
        vm_err_obj = ray_error("oom", NULL);
        goto vm_error;
    }
    keys->len = 0; flags->len = 0;
    bool any_flag = false;
    for (int64_t i = 0; i < ncap; i++) {
        int64_t slot = ((const int64_t*)ray_data(slots))[i];
        if (slot < 0 || slot >= n_locals) continue;
        ray_t *v = LOCAL(slot);
        if (!v) continue;
        if (ray_is_lazy(v)) {
            v = ray_lazy_materialize(v);   /* consumes the slot's ref */
            LOCAL(slot) = v && !RAY_IS_ERR(v) ? v : NULL;
            if (!v || RAY_IS_ERR(v)) {
                ray_release(keys); ray_release(vals); ray_release(flags);
                lam->type = -RAY_I64; ray_release(lam);
                ray_release(slots); ray_release(names); ray_release(tmpl_ref);
                vm_err_obj = v ? v : ray_error("type", "lambda: a captured local answered no value");
                goto vm_error;
            }
        }
        ((int64_t*)ray_data(keys))[keys->len++] = ray_read_sym(ray_data(names), i, RAY_SYM, names->attrs);
        vals = ray_list_append_take(vals, v);
        uint8_t r = LROWS(slot) == 1 ? 1 : 0;
        ((uint8_t*)ray_data(flags))[flags->len++] = r;
        if (r) any_flag = true;
    }
    lam->type = RAY_LAMBDA;
    lam->attrs = (capall ? RAY_FN_CAPALL : tmpl->attrs) | (tmpl->attrs & RAY_FN_LIB_CLEAN);
    if (__VM && __VM->lib_clean) lam->attrs |= RAY_FN_LIB_CLEAN;
    lam->len = 0;
    memset(ray_data(lam), 0, LAMBDA_SLOTS * sizeof(ray_t*));
    ray_retain(LAMBDA_PARAMS(tmpl)); LAMBDA_PARAMS(lam) = LAMBDA_PARAMS(tmpl);
    ray_retain(LAMBDA_BODY(tmpl));   LAMBDA_BODY(lam)   = LAMBDA_BODY(tmpl);
    if (LAMBDA_NFO(tmpl))    { ray_retain(LAMBDA_NFO(tmpl));    LAMBDA_NFO(lam)    = LAMBDA_NFO(tmpl); }
    if (!capall) {
        if (LAMBDA_BC(tmpl))     { ray_retain(LAMBDA_BC(tmpl));     LAMBDA_BC(lam)     = LAMBDA_BC(tmpl); }
        if (LAMBDA_CONSTS(tmpl)) { ray_retain(LAMBDA_CONSTS(tmpl)); LAMBDA_CONSTS(lam) = LAMBDA_CONSTS(tmpl); }
        if (LAMBDA_DBG(tmpl))    { ray_retain(LAMBDA_DBG(tmpl));    LAMBDA_DBG(lam)    = LAMBDA_DBG(tmpl); }
        LAMBDA_NLOCALS(lam) = LAMBDA_NLOCALS(tmpl);
    }
    if (keys->len > 0) {
        LAMBDA_CLOSURE(lam) = ray_dict_new(keys, vals);   /* consumes both */
        if (!LAMBDA_CLOSURE(lam) || RAY_IS_ERR(LAMBDA_CLOSURE(lam))) {
            ray_t* cerr = LAMBDA_CLOSURE(lam);   /* its error, ours */
            LAMBDA_CLOSURE(lam) = NULL; ray_release(flags); ray_release(lam);
            ray_release(slots); ray_release(names); ray_release(tmpl_ref);
            vm_err_obj = cerr ? cerr : ray_error("oom", NULL);
            goto vm_error;
        }
        ray_closure_note();
    } else { ray_release(keys); ray_release(vals); }
    if (any_flag) { LAMBDA_CAPROWS(lam) = flags; LAMBDA_CAPQ(lam) = ray_env_query_serial(); }
    else ray_release(flags);
    /* Every capture bound: the choice's template for that, born compiled
     * as the template's closures are */
    if (capall) vm_mkclosure_compile(lam, tmpl_ref);
    ray_release(slots); ray_release(names); ray_release(tmpl_ref);
    PUSHR(lam, 0);
    DISPATCH();
}

op_loadenvg: {
    /* A `let` slot that may still be empty: the local when bound, else
     * the global of that name (a name error when there is none), as the
     * tree walker resolves a name whose `let` has not run. */
    uint8_t slot = code[ip++];
    uint16_t idx = (uint16_t)((code[ip] << 8) | code[ip + 1]);
    ip += 2;
    ray_t *val = LOCAL(slot);
    if (val) {
        if (ray_is_lazy(val)) {
            val = ray_lazy_materialize(val);
            if (!val || RAY_IS_ERR(val)) { vm_err_obj = val ? val : ray_error("type", "lambda: a lazy local answered no value"); LOCAL(slot) = NULL; goto vm_error; }
            LOCAL(slot) = val;
        }
        ray_retain(val);
        PUSHR(val, LROWS(slot));
        DISPATCH();
    }
    ray_t *name_obj = cpool[idx];
    uint8_t val_rows = 0;
    val = ray_env_resolve_compiled(name_obj->i64, &val_rows);
    if (!val) { vm_err_obj = undefined_name_error(name_obj->i64); goto vm_error; }
    if (RAY_IS_ERR(val)) { vm_err_obj = val; goto vm_error; }
    PUSHR(val, val_rows);
    DISPATCH();
}

op_loadself: {
    ray_retain(vm.fn);
    PUSHR(vm.fn, 0);
    DISPATCH();
}

op_force: {
    /* Materialize a lazy TOS so a let-bound local holds a concrete,
     * reusable value (a lazy handle is single-use). */
    ray_t* v = POP();
    uint8_t v_rows = POPPED_ROWS();
    if (v && ray_is_lazy(v)) {
        v = ray_lazy_materialize(v);   /* consumes; concrete or error */
        if (!v || RAY_IS_ERR(v)) { vm_err_obj = v ? v : ray_error("type", "lambda: a lazy local answered no value"); goto vm_error; }
    }
    PUSHR(v, v_rows);
    DISPATCH();
}

op_scope_eval:
op_scope_begin: {
    /* Stack: [.., syms_vec] — materialize the live locals (slot i holds
     * the value of syms[i]) plus self into a fresh scope frame so the
     * OP_CALLD that follows can resolve them via the tree walker. */
    bool eval_window = code[ip - 1] == OP_SCOPE_EVAL;
    ray_t *syms = POP();
    /* a narrow window (compile.c window_plan, #2757): only the locals the
     * text names are bound; the frame keeps the whole window's names, so a
     * builtin that reaches a name given at run time binds the rest from the
     * slots when it runs (ray_env_widen_windows) */
    const int64_t *full = NULL;
    if (RAY_UNLIKELY(syms->type == RAY_LIST)) {
        ray_t *plan = syms;
        syms = ((ray_t**)ray_data(plan))[0];
        full = (const int64_t*)ray_data(((ray_t**)ray_data(plan))[1]);   /* not-a-table */
        ray_retain(syms);
        ray_release(plan);   /* the code's constant: the names stay alive */
    }
    /* The locals' row provenance travels with the bindings, so the tree
     * walker inside the window sees it as it sees any local's. */
    ray_err_t err = ray_env_scope_bind((const int64_t*)ray_data(syms),
                                       (int32_t)syms->len,
                                       &vm.ps[vm.fp], &vm.rows[vm.fp], vm.fn);
    ray_release(syms);
    if (err != RAY_OK) goto vm_error_limit;
    if (full) ray_env_window_link(full);
    /* An eval window serves the evaluated text: a lambda that text calls
     * resolves its free names past it (ray_env_resolve_compiled). */
    if (eval_window) ray_env_mark_eval_window();
    /* A closure's captures sit in local slots (bound by the prologue), so
     * the window binds them with the other locals, and nothing from the
     * caller's frames can stand in for one. */
    DISPATCH();
}

op_scope_end: {
    /* Stack: [.., calld_result, syms_vec] — sync the frame back into the
     * slots and pop it; the dynamic eval's result stays on the stack. */
    ray_t *syms = POP();
    /* A local rebound inside the window has unknown provenance: clear its
     * flag, as for any value the VM did not derive itself. */
    ray_t *before[256];   /* a frame has at most 256 slots (compile.c add_local) */
    int64_t nsync = syms->len < 256 ? syms->len : 256;
    for (int64_t i = 0; i < nsync; i++) before[i] = LOCAL(i);
    ray_t *serr = ray_env_scope_sync((const int64_t*)ray_data(syms),
                                     (int32_t)syms->len, &vm.ps[vm.fp]);
    if (RAY_UNLIKELY(serr != NULL)) { ray_release(syms); vm_err_obj = serr; goto vm_error; }
    for (int64_t i = 0; i < nsync; i++) if (LOCAL(i) != before[i]) LROWS(i) = 2;
    ray_release(syms);
    DISPATCH();
}

/* The call handlers' profiled twins (the call profiler is on).  `ip`
 * is inside the call instruction, which is all the site key needs. */
op_call1_prof:
    VM_CALL1(vm_prof_unary(fn_obj, arg, vm.fn, ip - 1))
op_call2_prof:
    VM_CALL2(vm_prof_binary(fn_obj, left, right, left_rows, right_rows, &result_rows, vm.fn, ip - 1))
op_calln_prof:
    VM_CALLN(vm_prof_vary(fn, fn_args, n, vm.fn, ip - 1))
#undef VM_CALL1
#undef VM_CALL2
#undef VM_CALLN

    const char *vm_err_str = "domain";
    const char *vm_err_detail = NULL;
    goto vm_error_cleanup;

vm_error_limit:
    vm_err_str = "limit";
    vm_err_detail = "stack overflow";
    goto vm_error_cleanup;

vm_error_cancel:
    vm_err_str = "cancel";
    vm_err_detail = "interrupted";
    goto vm_error_cleanup;

vm_error_name:
    vm_err_str = "name";
    vm_err_detail = NULL;
    goto vm_error_cleanup;

vm_error:
    vm_err_str = "domain";
    vm_err_detail = NULL;

vm_error_cleanup: {
    /* A `return` evaluated by the tree walker inside this frame (a window
     * around a special form) arrives as the return marker: it is this
     * frame's return, not an error.  Traps armed in this frame and the
     * window's scope frames go with it. */
    if (vm_err_obj && is_return_marker(vm_err_obj)) {
        ray_t *rv = ray_take_return(vm_err_obj);
        vm_err_obj = NULL;
        while (vm.tp > 0 && vm.ts[vm.tp - 1].rp >= vm.rp) {
            vm.tp--;
            ray_release(vm.ts[vm.tp].fn);
        }
        ray_env_unwind_return(&vm.ps[vm.fp], scope_base);
        PUSHR(rv, 0);
        goto op_ret;
    }
    /* Check for trap frame */
    if (vm.tp > 0) {
        vm.tp--;
        vm_trap_t trap = vm.ts[vm.tp];

        /* The frames the handler sees, taken before the calls made inside
         * the `try` are let go: those an inner unwind recorded, this
         * body's own, then each call above the trap's, innermost first,
         * as the untrapped exit below would record them.  Only for a
         * handler that is a function and an error the engine raised. */
        ray_t *trace_val = NULL;
        const char *usage = ray_error_usage();   /* a failure below would clear it */
        if (!trap.value && !__VM->raise_val) {
            try_trace_t tt = {0};
            try_trace_add_recorded(&tt, __VM->trace);
            try_trace_add_fn(&tt, vm.fn, ip > 0 ? ip - 1 : 0);
            for (int32_t i = vm.rp - 1; i >= trap.rp; i--)
                if (vm.rs[i].fn)
                    try_trace_add_fn(&tt, vm.rs[i].fn, vm.rs[i].ip > 0 ? vm.rs[i].ip - 1 : 0);
            trace_val = try_trace_finish(&tt);
        }

        /* Clean up return frames above trap point */
        while (vm.rp > trap.rp) {
            vm.rp--;
            if (vm.rs[vm.rp].fn) ray_release(vm.rs[vm.rp].fn);
        }

        /* Clean up stack above trap point */
        while (vm.sp > trap.sp) {
            ray_t *v = vm.ps[--vm.sp];
            if (v) ray_release(v);
        }

        /* Unwind scope frames materialized after the trap was armed
         * (an error inside an OP_SCOPE_BEGIN..END window skips its
         * OP_SCOPE_END) */
        while (ray_env_scope_depth() > trap.scope_depth)
            ray_env_pop_scope();
        /* What the failed body read: dropped at once for a plain fallback
         * value, which sees no error; a handler that is a function drops
         * it at OP_TRYH, once it is known not to read the error
         * (try_drop_body_reads, #3164). */
        vm_trap_drop(trap.row_reads, trap.value);

        /* Get error value.  If __VM->raise_val is set, a user (raise x)
         * just ran — its value is the real payload the handler must
         * see.  Otherwise the handler gets the error's code and message,
         * as ray_try_fn gives it: vm_err_obj's when there is one, else
         * the VM's own (vm_err_str, vm_err_detail), the error an untrapped
         * exit would make.  A trap armed by OP_TRAPV, whose handler is a
         * plain value, takes none.  vm_err_obj, the error itself (the
         * sentinel ray_raise_fn returns, or a builtin's or the VM's own),
         * goes no further: errors are not refcounted, so ray_release would
         * leave it allocated. */
        ray_t *err_val = __VM->raise_val;
        __VM->raise_val = NULL;
        if (trap.value) {
            ray_release(err_val);
            err_val = NULL;
        } else if (!err_val)
            err_val = vm_err_obj && RAY_IS_ERR(vm_err_obj)
                ? try_error_value(ray_err_code(vm_err_obj), ray_err_msg(vm_err_obj), usage, trace_val,
                                  ray_err_trace(vm_err_obj))
                : try_error_value(vm_err_str, vm_err_detail, NULL, trace_val, NULL);
        else if (trace_val)
            ray_release(trace_val);
        if (vm_err_obj) {
            if (RAY_IS_ERR(vm_err_obj)) ray_error_free(vm_err_obj);
            else ray_release(vm_err_obj);
        }
        vm_err_obj = NULL;
        ray_clear_error_trace();   /* frames an inner call's unwind recorded */

        /* Restore context and push error value */
        ray_release(vm.fn);
        vm.fn = trap.fn;  /* takes ownership from trap frame */
        __VM->lib_clean = (vm.fn->attrs & RAY_FN_LIB_CLEAN) != 0;
        vm.fp = trap.fp;
        n_locals = trap.n_locals;
        code = (uint8_t *)ray_data(LAMBDA_BC(vm.fn));
        cpool = (ray_t **)ray_data(LAMBDA_CONSTS(vm.fn));
        ip = trap.handler_ip;
        if (!trap.value) PUSH(err_val);
        DISPATCH();
    }

    /* No trap frame — regular error cleanup */

    /* Unwind any scope frames this exec materialized and didn't end */
    while (ray_env_scope_depth() > scope_base)
        ray_env_pop_scope();

    /* Build error trace: current frame + callers from return stack */
    add_error_frame(vm.fn, ip > 0 ? ip - 1 : 0);
    for (int32_t i = vm.rp - 1; i >= 0; i--) {
        if (vm.rs[i].fn)
            add_error_frame(vm.rs[i].fn, vm.rs[i].ip > 0 ? vm.rs[i].ip - 1 : 0);
    }

    for (int32_t i = 0; i < vm.sp; i++)
        if (vm.ps[i]) ray_release(vm.ps[i]);
    ray_release(vm.fn);
    for (int32_t i = 0; i < vm.rp; i++)
        if (vm.rs[i].fn) ray_release(vm.rs[i].fn);
    for (int32_t i = 0; i < vm.tp; i++)
        ray_release(vm.ts[i].fn);
    __VM->lambda_depth--;
#undef vm
    vm_exec_put(vm_block);
    if (vm_err_obj)
        return vm_err_obj;
    if (vm_err_detail)
        return ray_error(vm_err_str, "%s", vm_err_detail);
    return ray_error(vm_err_str, "lambda: %s error in compiled code", vm_err_str);
}

#undef DISPATCH
#undef PUSH
#undef PUSHR
#undef POP
#undef POPPED_ROWS
#undef PEEK
#undef LOCAL
#undef LROWS
#undef vm
}
#undef ray_retain
#undef ray_release


/* ray_enlist_fn, ray_dict_fn, ray_nil_fn, ray_where_fn, ray_group_indices_fn,
 * ray_concat_fn, ray_raze_fn, ray_within_fn
 * moved to ops/builtins.c */

/* ══════════════════════════════════════════
 * Builtin registration
 * ══════════════════════════════════════════ */

/* Bind `obj` under `name` in the global env.  For reserved-namespace
 * names like `.sys.gc`:
 *
 *   - `.sys` itself is a RAY_DICT in the env (keys SYM vec + vals
 *     LIST).  Typing `.sys` at the REPL returns the whole dict for
 *     introspection.
 *   - `.sys.gc` is ALSO bound flat in the env, pointing at the same
 *     function object.  This keeps direct lookup O(1), surfaces the
 *     full name to `ray_env_lookup_prefix` (so tab completion and
 *     REPL highlighting continue to see every reserved builtin),
 *     and lets error messages cite the fully-qualified name.
 *
 * The two bindings are created at startup and kept in sync — writes
 * to any `.`-prefixed name are refused by ray_env_set, so user code
 * can't drift them apart.  Only 2-level namespaces are in use; the
 * assert below guards against silent breakage if that changes. */
/* Builtin registration runs once at startup with no caller to report to, so
 * a failure is fatal.  It is checked explicitly and never inside assert():
 * an -DNDEBUG build compiles an assert away, work and all — the binds below
 * once lived inside one, and such a build started with no builtins (#652). */
static void reg_check(bool ok, const char* name, const char* what) {
    if (ok) return;
    fprintf(stderr, "rayforce: cannot register builtin %s: %s\n",
            name ? name : "(namespace)", what);
    abort();
}

/* Get-or-create a child dict by key on `parent`.  ray_dict_get
 * returns an owned ref (or NULL if missing), so we either reuse it
 * (after type-checking) or build a fresh subdict and upsert it.
 * Returns the (possibly-COWd) parent; the child is handed back via
 * `*out_child`, owned by the caller. */
static ray_t* dict_get_or_create_subdict(ray_t* parent, ray_t* key,
                                         ray_t** out_child) {
    ray_t* existing = ray_dict_get(parent, key);
    if (existing && !RAY_IS_ERR(existing) && existing->type == RAY_DICT) {
        *out_child = existing;
        return parent;
    }
    if (existing) ray_release(existing);
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 4);
    ray_t* vals = ray_list_new(4);
    reg_check(keys && !RAY_IS_ERR(keys) && vals && !RAY_IS_ERR(vals),
              NULL, "out of memory");
    ray_t* child = ray_dict_new(keys, vals);
    reg_check(child && !RAY_IS_ERR(child), NULL, "out of memory");
    ray_retain(child);  /* caller retains; dict_upsert below also retains */
    parent = ray_dict_upsert(parent, key, child);
    *out_child = child;
    return parent;
}

/* A registration bit beside the RAY_FN_* attrs byte: the builtin is one the
 * planner lowers row by row, its RAY_FNQ_ROWWISE flag (#2115).  The flag
 * shares aux[15] with the end of a name of RAY_FN_NAME_INLINE bytes, so
 * such a builtin's name is shorter. */
#define RAY_REG_ROWWISE 0x100u
/* The builtin's place in the planner's lowering tables (RAY_DAGB_* for a
 * binary or variadic builtin, RAY_DAGU_* for a unary one), its
 * RAY_FNQ_LOWER mark: a query lowers a head by the function its name
 * holds (#2140).  Every lowered builtin is lowered row by row too. */
#define RAY_REG_LOWER(i) ((uint32_t)(i) << 9)
#define RAY_REG_LOWER_MASK (0x3fu << 9)
/* With RAY_REG_LOWER(RAY_DAGU_*) on a variadic builtin: its place is in the
 * unary table, its call of one argument lowered there (RAY_FNQ_LOWER_UNARY).
 * The place and this bit sit 8 bits above their aux[15] marks, so one shift
 * moves both. */
#define RAY_REG_LOWER_UNARY 0x8000u
_Static_assert((RAY_REG_LOWER_MASK >> 8) == RAY_FNQ_LOWER && (RAY_REG_LOWER_UNARY >> 8) == RAY_FNQ_LOWER_UNARY,
               "a registration's lowering bits sit 8 bits above their aux[15] marks");
static void reg_set_flags(const char* name, ray_t* obj, uint32_t attrs) {
    if (!(attrs & RAY_REG_ROWWISE)) return;
    reg_check(strlen(name) < RAY_FN_NAME_INLINE, name,
              "a builtin lowered row by row needs a name shorter than the inline name");
    obj->aux[15] |= RAY_FNQ_ROWWISE |
                    (uint8_t)((attrs & (RAY_REG_LOWER_MASK | RAY_REG_LOWER_UNARY)) >> 8);
}

static void reg_bind(const char* name, ray_t* obj) {
    int64_t sym = ray_sym_intern(name, strlen(name));
    if (obj->type >= RAY_UNARY && obj->type <= RAY_VARY) ray_fn_set_own_sym(obj, sym);
    if (name[0] == '.' && ray_sym_is_dotted(sym)) {
        const int64_t* segs;
        int nsegs = ray_sym_segs(sym, &segs);
        assert(nsegs >= 2 && "reg_bind: dotted reserved name must have ≥ 2 segments");

        int64_t root_sym = segs[0];      /* e.g. `.sys` or `.db` */
        int64_t leaf_sym = segs[nsegs-1];/* leaf action sym */

        /* 1. Get-or-create the root dict bound at `.<ns>`. */
        ray_t* root = ray_env_get(root_sym);
        if (root) {
            ray_retain(root);
        } else {
            ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 4);
            ray_t* vals = ray_list_new(4);
            reg_check(keys && !RAY_IS_ERR(keys) && vals && !RAY_IS_ERR(vals),
                      name, "out of memory");
            root = ray_dict_new(keys, vals);
            reg_check(root && !RAY_IS_ERR(root), name, "out of memory");
        }

        /* 2. For each intermediate segment, descend into (or create)
         *    a sub-dict.  Two-level names skip this loop entirely
         *    and fall through to the leaf upsert below.  After the
         *    walk, `cur` points at the dict that should hold the
         *    leaf; `chain[]` records the parents we still need to
         *    write back so a COW upsert at the deepest level
         *    propagates upward through every parent. */
        enum { MAX_DEPTH = 4 };
        ray_t* chain[MAX_DEPTH] = { root };
        int64_t chain_keys[MAX_DEPTH] = { 0 };
        int chain_len = 1;
        ray_t* cur = root;
        for (int i = 1; i < nsegs - 1; i++) {
            assert(chain_len < MAX_DEPTH);
            ray_t* mid_key = ray_sym(segs[i]);
            ray_t* child = NULL;
            cur = dict_get_or_create_subdict(cur, mid_key, &child);
            ray_release(mid_key);
            chain[chain_len - 1] = cur;
            chain_keys[chain_len - 1] = segs[i];
            chain[chain_len++] = child;
            cur = child;
        }

        /* 3. Upsert the leaf into the deepest dict, then walk back up
         *    re-upserting any COWd parents into their parents. */
        ray_t* leaf_key = ray_sym(leaf_sym);
        ray_t* deepest = ray_dict_upsert(cur, leaf_key, obj);
        ray_release(leaf_key);
        chain[chain_len - 1] = deepest;
        for (int i = chain_len - 1; i > 0; i--) {
            ray_t* parent_key = ray_sym(chain_keys[i - 1]);
            chain[i - 1] = ray_dict_upsert(chain[i - 1], parent_key, chain[i]);
            ray_release(parent_key);
            ray_release(chain[i]);  /* dict_upsert retained */
        }

        /* 4. Bind the (possibly-COWd) root and the flat fully-qualified
         *    name so ray_env_lookup_prefix (REPL completion / syntax
         *    highlighting) enumerates every reserved builtin by name.
         *    ray_env_bind_flat skips the dotted-walk so this doesn't
         *    re-upsert into the same dict we just built. */
        reg_check(ray_env_bind(root_sym, chain[0]) == RAY_OK, name,
                  "binding its namespace root failed");
        ray_release(chain[0]);
        reg_check(ray_env_bind_flat(sym, obj) == RAY_OK, name, "binding failed");
        return;
    }
    reg_check(ray_env_bind(sym, obj) == RAY_OK, name, "binding failed");
    if (obj->type >= RAY_UNARY && obj->type <= RAY_VARY && (obj->aux[15] & RAY_FNQ_LOWER))
        ray_query_lowered_own(obj, sym);
    else
        ray_query_named_own(obj, sym);
#ifdef DEBUG
    /* the flag is the planner's rule for the name that now holds it */
    assert(ray_fn_query_rowwise(obj) == (obj->type >= RAY_UNARY && obj->type <= RAY_VARY &&
                                         ray_query_rowwise_at_registration(sym)) &&
           "RAY_REG_ROWWISE differs from the planner's rule");
#endif
}

static void register_binary(const char* name, uint32_t attrs, ray_binary_fn fn) {
    ray_t* obj = ray_fn_binary(name, (uint8_t)attrs, fn);   /* registered: reg_bind names it */
    reg_set_flags(name, obj, attrs);
    reg_bind(name, obj);
    ray_release(obj);
}

/* Register binary with a DAG opcode for vectorized execution */
static void register_binary_op(const char* name, uint32_t attrs, ray_binary_fn fn, uint16_t opcode) {
    ray_t* obj = ray_fn_binary(name, (uint8_t)attrs, fn);   /* registered: reg_bind names it */
    RAY_FN_SET_OPCODE(obj, opcode);
    reg_set_flags(name, obj, attrs);
    reg_bind(name, obj);
    ray_release(obj);
}

static void register_unary(const char* name, uint32_t attrs, ray_unary_fn fn) {
    ray_t* obj = ray_fn_unary(name, (uint8_t)attrs, fn);   /* registered: reg_bind names it */
    reg_set_flags(name, obj, attrs);
    reg_bind(name, obj);
    ray_release(obj);
}

static void register_unary_op(const char* name, uint32_t attrs, ray_unary_fn fn, uint16_t opcode) {
    ray_t* obj = ray_fn_unary(name, (uint8_t)attrs, fn);   /* registered: reg_bind names it */
    RAY_FN_SET_OPCODE(obj, opcode);
    reg_set_flags(name, obj, attrs);
    reg_bind(name, obj);
    ray_release(obj);
}

static void register_vary(const char* name, uint32_t attrs, ray_vary_fn fn) {
    ray_t* obj = ray_fn_vary(name, (uint8_t)attrs, fn);   /* registered: reg_bind names it */
    reg_set_flags(name, obj, attrs);
    reg_bind(name, obj);
    ray_release(obj);
}

static void ray_register_builtins(void) {
    register_binary_op("+",   RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_ADD), ray_add_fn, OP_ADD);
    register_binary_op("-",   RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_SUB), ray_sub_fn, OP_SUB);
    register_binary_op("*",   RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_MUL), ray_mul_fn, OP_MUL);
    register_binary_op("/",   RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_DIV), ray_div_fn, OP_DIV);
    register_binary_op("%",   RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_MOD), ray_mod_fn, OP_MOD);
    register_binary_op(">",   RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_GT), ray_gt_fn,  OP_GT);
    register_binary_op("<",   RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_LT), ray_lt_fn,  OP_LT);
    register_binary_op(">=",  RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_GE), ray_gte_fn,    OP_GE);
    register_binary_op("<=",  RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_LE), ray_lte_fn,    OP_LE);
    register_binary_op("==",  RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_EQ), ray_eq_fn,  OP_EQ);
    register_binary_op("!=",  RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_NE), ray_neq_fn,    OP_NE);
    /* Special-form so args are passed unevaluated and the kernel can
     * short-circuit on the first determining scalar (matches v1 and the
     * Lisp/Clojure convention). */
    register_vary("and", RAY_FN_SPECIAL_FORM | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_AND), ray_and_vary_fn);
    register_vary("or",  RAY_FN_SPECIAL_FORM | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_OR), ray_or_vary_fn);
    register_unary_op("not",  RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_NOT),   ray_not_fn, OP_NOT);
    register_unary_op("neg",  RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_NEG), ray_neg_fn, OP_NEG);
    register_unary("round",   RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_ROUND), ray_round_fn);
    register_unary_op("floor", RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_FLOOR), ray_floor_fn, OP_FLOOR);
    register_unary_op("ceil",  RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_CEIL), ray_ceil_fn,  OP_CEIL);
    register_unary_op("abs",   RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_ABS), ray_abs_fn,  OP_ABS);
    register_unary_op("sqrt",  RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_SQRT), ray_sqrt_fn, OP_SQRT);
    register_unary_op("log",   RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_LOG), ray_log_fn,  OP_LOG);
    register_unary_op("exp",   RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_EXP), ray_exp_fn,  OP_EXP);
    register_unary_op("sin",        RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_SIN), ray_sin_fn,        OP_SIN);
    register_unary_op("asin",       RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_ASIN), ray_asin_fn,       OP_ASIN);
    register_unary_op("cos",        RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_COS), ray_cos_fn,        OP_COS);
    register_unary_op("acos",       RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_ACOS), ray_acos_fn,       OP_ACOS);
    register_unary_op("tan",        RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_TAN), ray_tan_fn,        OP_TAN);
    register_unary_op("atan",       RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_ATAN), ray_atan_fn,       OP_ATAN);
    register_unary_op("reciprocal", RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_RECIPROCAL), ray_reciprocal_fn, OP_RECIPROCAL);
    register_unary_op("signum",     RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_SIGNUM), ray_signum_fn,     OP_SIGNUM);
    register_binary_op("pow", RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_POW), ray_pow_fn, OP_POW);
    /* Partial-sort top/bottom-N (topk_take_vec): O(N + K log K) via the
     * selection topk_indices_single runs, on the pool for long vectors (a
     * comparator heap for SYM/STR/GUID); falls back to full sort + take
     * when it declines (K >= N, unsupported types).  Per-group usage
     * works through the eval-level scatter. */
    register_binary("top", RAY_FN_AGGR | RAY_REG_ROWWISE, ray_top_fn);
    register_binary("bot", RAY_FN_AGGR | RAY_REG_ROWWISE, ray_bot_fn);
    /* pearson_corr: 2-input scalar reducer.  Marked AGGR + LAZY_AWARE so
     * the planner picks it up via is_streaming_aggr_binary_call and lowers
     * a `(pearson_corr x y)` reference inside `(select ... by ...)` to an
     * OP_PEARSON_CORR DAG node — single-pass vectorized hash-agg.  The
     * ray_pearson_corr_fn body remains the fallback for non-vectorizable
     * shapes (LIST inputs, eval-level scatter on unsupported key types). */
    /* NOT lazy-aware: ray_pearson_corr_fn has no lazy branch (no
     * lazy_append shell), so the flag made eval hand it raw lazy handles
     * that it rejected with a bogus "expects two vectors" type error.
     * Without the flag eval materializes lazy args before the call. */
    register_binary("pearson_corr", RAY_FN_AGGR | RAY_REG_ROWWISE, ray_pearson_corr_fn);
    register_binary("cov",  RAY_FN_AGGR | RAY_REG_ROWWISE, ray_cov_fn);
    register_binary("scov", RAY_FN_AGGR | RAY_REG_ROWWISE, ray_scov_fn);
    register_binary("wsum", RAY_FN_AGGR | RAY_REG_ROWWISE, ray_wsum_fn);
    register_binary("wavg", RAY_FN_AGGR | RAY_REG_ROWWISE, ray_wavg_fn);
    register_binary("quantile",   RAY_FN_AGGR | RAY_REG_ROWWISE, ray_quantile_fn);
    register_binary("percentile", RAY_FN_AGGR | RAY_REG_ROWWISE, ray_percentile_fn);

    /* Special forms */
    register_binary("set", RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED, ray_set_fn);
    register_binary("let", RAY_FN_SPECIAL_FORM, ray_let_fn);
    register_vary("if",    RAY_FN_SPECIAL_FORM | RAY_REG_ROWWISE, ray_cond_fn);
    g_if_builtin = ray_env_get(ray_sym_intern("if", 2));
    if (g_if_builtin) ray_retain(g_if_builtin);
    register_vary("do",    RAY_FN_SPECIAL_FORM, ray_do_fn);
    register_vary("while", RAY_FN_SPECIAL_FORM, ray_while_fn);
    register_vary("times", RAY_FN_SPECIAL_FORM, ray_times_fn);
    register_vary("fn",    RAY_FN_SPECIAL_FORM, ray_fn);

    /* Aggregation builtins */
    /* RAY_FN_LAZY_AWARE: these fns have 'if (ray_is_lazy(x)) return ray_lazy_append(...)' shells
     * and must NOT have their args materialised by the dispatcher. */
    register_unary("sum",   RAY_FN_AGGR | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE, ray_sum_fn);
    register_unary("prod",  RAY_FN_AGGR | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE, ray_prod_fn);
    register_unary("all",   RAY_FN_AGGR | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE, ray_all_fn);
    register_unary("any",   RAY_FN_AGGR | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE, ray_any_fn);
    register_unary("count", RAY_FN_AGGR | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE, ray_count_fn);
    register_unary("avg",   RAY_FN_AGGR | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE, ray_avg_fn);
    register_unary("min",   RAY_FN_AGGR | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE, ray_min_fn);
    register_unary("max",   RAY_FN_AGGR | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE, ray_max_fn);
    register_unary("first", RAY_FN_AGGR | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE, ray_first_fn);
    /* first's private name, for the query planner's rewrites (#2718) */
    ray_env_set_first_head(ray_env_get_global(ray_sym_intern("first", 5)));
    register_unary("last",  RAY_FN_AGGR | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE, ray_last_fn);
    /* med/dev/stddev/var materialise inline (no ray_lazy_append shell) — not LAZY_AWARE */
    register_unary("med",   RAY_FN_AGGR | RAY_REG_ROWWISE, ray_med_fn);
    register_unary("mode",  RAY_FN_AGGR | RAY_REG_ROWWISE, ray_mode_fn);
    register_unary("dev",        RAY_FN_AGGR | RAY_REG_ROWWISE, ray_dev_fn);
    register_unary("stddev",     RAY_FN_AGGR | RAY_REG_ROWWISE, ray_stddev_fn);
    register_unary("var",        RAY_FN_AGGR | RAY_REG_ROWWISE, ray_var_fn);
    register_unary("var_pop",    RAY_FN_AGGR | RAY_REG_ROWWISE, ray_var_pop_fn);

    /* Error handling */
    register_unary("raise", RAY_FN_NONE, ray_raise_fn);
    register_binary("try",  RAY_FN_SPECIAL_FORM, ray_try_fn);

    /* Higher-order functions */
    register_vary("map",    RAY_FN_NONE, ray_map_fn);
    register_vary("pmap",   RAY_FN_NONE, ray_pmap_fn);
    register_vary("fold",   RAY_FN_NONE, ray_fold_fn);
    register_vary("scan",   RAY_FN_NONE, ray_scan_fn);
    register_vary("prior",  RAY_FN_NONE, ray_prior_fn);
    register_binary("filter", RAY_FN_NONE, ray_filter_fn);
    register_vary("apply",  RAY_FN_NONE, ray_apply_fn);

    /* Collection operations */
    register_binary("identical", RAY_FN_NONE, ray_identical_fn);
    register_unary("distinct", RAY_FN_NONE | RAY_FN_LAZY_AWARE, ray_distinct_fn);
    register_binary("in",      RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_IN), ray_in_eval_fn);
    register_binary("not-in",  RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_NOT_IN), ray_not_in_fn);
    register_binary("except",  RAY_FN_NONE, ray_except_fn);
    register_binary("union",   RAY_FN_NONE, ray_union_fn);
    register_binary("sect",    RAY_FN_NONE, ray_sect_fn);
    register_binary("take",    RAY_FN_NONE, ray_take_fn);
    register_binary("drop",    RAY_FN_NONE, ray_drop_fn);
    register_binary("rotate",  RAY_FN_NONE, ray_rotate_fn);
    register_binary("cut",     RAY_FN_NONE, ray_cut_fn);
    register_binary("cross",   RAY_FN_NONE, ray_cross_fn);
    register_binary("at",      RAY_REG_ROWWISE, ray_at_fn);
    g_at_builtin = ray_env_get(ray_sym_intern("at", 2));
    if (g_at_builtin) ray_retain(g_at_builtin);
    register_binary("find",    RAY_FN_NONE, ray_find_fn);
    register_binary("fill",    RAY_FN_ATOMIC, ray_fill_fn);
    register_unary("reverse",  RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE, ray_reverse_fn);
    register_unary("til",      RAY_FN_NONE, ray_til_fn);
    register_vary("lag",    RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_LAG) | RAY_REG_LOWER_UNARY, ray_lag_fn);
    register_vary("lead",   RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_LEAD) | RAY_REG_LOWER_UNARY, ray_lead_fn);
    register_unary_op("deltas", RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_DELTAS), ray_deltas_fn, OP_DELTAS);
    register_unary_op("ratios", RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_RATIOS), ray_ratios_fn, OP_RATIOS);
    register_unary_op("fills",  RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_FILLS), ray_fills_fn,  OP_FILLS);
    register_unary_op("sums",   RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_SUMS), ray_sums_fn,   OP_SUMS);
    register_unary_op("avgs",   RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_AVGS), ray_avgs_fn,   OP_AVGS);
    register_unary_op("mins",   RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_MINS), ray_mins_fn,   OP_MINS);
    register_unary_op("maxs",   RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_MAXS), ray_maxs_fn,   OP_MAXS);
    register_unary_op("prds",   RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_PRDS), ray_prds_fn,   OP_PRDS);
    register_unary_op("differ", RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_DIFFER), ray_differ_fn, OP_DIFFER);
    register_binary("msum",   RAY_FN_NONE | RAY_FN_LAZY_AWARE, ray_msum_fn);
    register_binary("mavg",   RAY_FN_NONE | RAY_FN_LAZY_AWARE, ray_mavg_fn);
    register_binary("mmin",   RAY_FN_NONE | RAY_FN_LAZY_AWARE, ray_mmin_fn);
    register_binary("mmax",   RAY_FN_NONE | RAY_FN_LAZY_AWARE, ray_mmax_fn);
    register_binary("mcount", RAY_FN_NONE | RAY_FN_LAZY_AWARE, ray_mcount_fn);
    register_binary("mvar",   RAY_FN_NONE | RAY_FN_LAZY_AWARE, ray_mvar_fn);
    register_binary("mdev",   RAY_FN_NONE | RAY_FN_LAZY_AWARE, ray_mdev_fn);

    /* Sorting operations */
    register_unary("asc",      RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE, ray_asc_fn);
    register_unary("desc",     RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE, ray_desc_fn);
    register_unary("iasc",     RAY_FN_NONE, ray_iasc_fn);
    register_unary("idesc",    RAY_FN_NONE, ray_idesc_fn);
    register_unary("rank",     RAY_FN_NONE, ray_rank_fn);
    register_binary("xasc",    RAY_FN_NONE, ray_xasc_fn);
    register_binary("xdesc",   RAY_FN_NONE, ray_xdesc_fn);

    /* Table operations */
    register_vary("list",      RAY_FN_NONE, ray_list_fn);
    register_binary("table",   RAY_FN_NONE, ray_table_fn);
    register_unary("key",      RAY_FN_NONE, ray_key_fn);
    register_unary("value",    RAY_FN_NONE, ray_value_fn);
    register_unary("cols",     RAY_FN_NONE, ray_cols_fn);
    register_binary("xcol",    RAY_FN_NONE, ray_xcol_fn);
    register_binary("hconcat", RAY_FN_NONE, ray_hconcat_fn);
    register_binary("xcols",   RAY_FN_NONE, ray_xcols_fn);
    register_binary("xkey",    RAY_FN_NONE, ray_xkey_fn);
    register_binary("xgroup",  RAY_FN_NONE, ray_xgroup_fn);
    register_unary("fkeys",    RAY_FN_NONE, ray_fkeys_fn);
    register_binary("union-all",      RAY_FN_NONE, ray_union_all_fn);
    /* table-distinct removed — distinct dispatches on type */

    /* Query operations */
    register_vary("select",    RAY_FN_SPECIAL_FORM, ray_select);
    register_vary("window",    RAY_FN_SPECIAL_FORM, ray_window_fn);
    register_vary("update",    RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED, ray_update);
    register_vary("insert",    RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED, ray_insert);
    register_vary("upsert",    RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED, ray_upsert);
    register_vary("delete",    RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED, ray_delete);
    /* xbar is registered NON-atomic so the call path lands in
     * ray_xbar_fn(VEC, scalar) directly.  ray_xbar_fn handles the
     * vector fast path itself (tight per-element loop, no per-atom
     * allocation) and recurses through atomic_map_binary for the rare
     * (collection, collection) zip case. */
    register_binary("xbar",    RAY_REG_ROWWISE,   ray_xbar_fn);
    register_binary("trunc",   RAY_FN_NONE,   ray_trunc_fn);

    /* Join operations */
    register_vary("left-join",   RAY_FN_NONE, ray_left_join_fn);
    register_vary("inner-join",  RAY_FN_NONE, ray_inner_join_fn);
    register_vary("full-join",   RAY_FN_NONE, ray_full_join_fn);
    register_vary("anti-join",   RAY_FN_NONE, ray_anti_join_fn);
    register_vary("semi-mask",   RAY_FN_NONE, ray_semi_mask_fn);
    register_vary("anti-mask",   RAY_FN_NONE, ray_anti_mask_fn);
    register_vary("window-join", RAY_FN_SPECIAL_FORM, ray_window_join_fn);
    register_vary("window-join1", RAY_FN_SPECIAL_FORM, ray_window_join1_fn);
    /* Special form: asof-join inspects its operand ASTs (parted-select
     * detection) before evaluating them so a parted (select … from:PARTED)
     * pair can stream per-partition instead of flattening both histories. */
    register_vary("asof-join",   RAY_FN_SPECIAL_FORM, ray_asof_join_fn);

    /* I/O builtins */
    register_vary("println",    RAY_FN_NONE, ray_println_fn);
    register_vary("show",       RAY_FN_NONE, ray_show_fn);
    register_vary("format",     RAY_FN_ROWWISE, ray_format_fn);
    register_vary("repr",      RAY_FN_ROWWISE, ray_repr_fn);
    register_vary("read-value",  RAY_FN_NONE, ray_read_value_fn);
    register_vary("read-limits", RAY_FN_NONE, ray_read_limits_fn);
    register_vary(".json.parse", RAY_FN_NONE, ray_json_parse_fn);
    register_vary(".json.get", RAY_FN_NONE, ray_json_get_fn);
    register_unary(".json.format", RAY_FN_ROWWISE, ray_json_format_fn);
    register_vary(".csv.read",         RAY_FN_RESTRICTED, ray_read_csv_fn);
    register_vary(".csv.splayed",      RAY_FN_RESTRICTED, ray_read_csv_splayed_fn);
    register_vary(".csv.parted",       RAY_FN_RESTRICTED, ray_read_csv_parted_fn);
    register_vary(".csv.write",        RAY_FN_RESTRICTED, ray_write_csv_fn);
    register_vary(".parquet.scan",     RAY_FN_RESTRICTED, ray_parquet_scan_fn);
    register_unary(".parquet.meta",    RAY_FN_RESTRICTED, ray_parquet_metadata_fn);
    register_vary(".parquet.read",     RAY_FN_RESTRICTED, ray_parquet_read_fn);
    register_vary(".parquet.each",     RAY_FN_RESTRICTED, ray_parquet_each_fn);
    register_vary(".parquet.write",    RAY_FN_RESTRICTED, ray_parquet_write_fn);
    register_vary(".parquet.splayed",  RAY_FN_RESTRICTED, ray_parquet_splayed_fn);
    register_vary(".parquet.parted",   RAY_FN_RESTRICTED, ray_parquet_parted_fn);
    register_binary("as",       RAY_REG_ROWWISE, ray_cast_fn);
    register_unary("type",      RAY_FN_NONE, ray_type_fn);
    register_unary("read",      RAY_FN_RESTRICTED, ray_read_file_fn);
    register_unary("read-bytes", RAY_FN_RESTRICTED, ray_read_bytes_fn);
    register_binary("write",    RAY_FN_RESTRICTED, ray_write_file_fn);
    register_binary("write-bytes", RAY_FN_RESTRICTED, ray_write_bytes_fn);
    register_unary("load",      RAY_FN_RESTRICTED, ray_load_file_fn);
    register_unary("require",   RAY_FN_RESTRICTED, ray_require_fn);
    register_vary("export",     RAY_FN_SPECIAL_FORM, ray_export_fn);
    register_unary("exit",      RAY_FN_RESTRICTED, ray_exit_fn);
    register_vary("resolve",    RAY_FN_SPECIAL_FORM, ray_resolve_fn);
    register_vary("timeit",     RAY_FN_SPECIAL_FORM, ray_timeit_fn);

    /* Additional builtins (ported from rayforce) */
    register_vary("enlist",     RAY_FN_NONE, ray_enlist_fn);
    register_binary("dict",     RAY_FN_NONE, ray_dict_fn);
    register_unary("nil?",      RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_ISNULL), ray_nil_fn);
    register_unary("where",     RAY_FN_NONE, ray_where_fn);
    register_unary("group",     RAY_FN_NONE, ray_group_indices_fn);
    register_binary("concat",   RAY_FN_NONE, ray_concat_fn);
    register_unary("raze",      RAY_FN_NONE, ray_raze_fn);
    register_unary("ungroup",   RAY_FN_NONE, ray_ungroup_fn);
    register_binary("within",   RAY_REG_ROWWISE, ray_within_fn);
    register_binary("div",      RAY_FN_ATOMIC | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_IDIV), ray_idiv_fn);
    register_binary("rand",     RAY_FN_NONE, ray_rand_fn);
    register_binary("bin",      RAY_FN_NONE, ray_bin_fn);
    register_binary("binr",     RAY_FN_NONE, ray_binr_fn);
    register_vary("map-left",   RAY_FN_NONE, ray_map_left_fn);
    register_vary("map-right",  RAY_FN_NONE, ray_map_right_fn);

    /* String operations */
    register_binary("split",     RAY_FN_NONE, ray_split_fn);
    register_binary("str-find",  RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_STR_FIND), ray_str_find_fn);
    register_binary("str-join",  RAY_FN_NONE, ray_str_join_fn);
    register_unary ("upper",     RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_UPPER), ray_upper_fn);
    register_unary ("lower",     RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_LOWER), ray_lower_fn);
    register_unary ("trim",      RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_TRIM), ray_trim_fn);
    register_vary  ("substr",    RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE, ray_substr_fn);
    register_vary  ("replace",   RAY_FN_NONE | RAY_FN_LAZY_AWARE | RAY_REG_ROWWISE, ray_replace_fn);

    /* Serialization */
    register_unary("ser",        RAY_FN_NONE, ray_ser_fn);
    register_unary("de",         RAY_FN_NONE, ray_de_fn);

    /* Splayed / partitioned table I/O */
    /* Database storage — splayed and parted table I/O.  Kept under a
     * dedicated `.db.*` namespace so format-specific siblings stay
     * grouped (set/get per format) and there's room to grow
     * without polluting the top-level builtin namespace. */
    register_vary(".db.splayed.set",   RAY_FN_RESTRICTED, ray_set_splayed_fn);
    register_vary(".db.splayed.append", RAY_FN_RESTRICTED, ray_append_splayed_fn);
    register_vary(".db.splayed.get",   RAY_FN_NONE,       ray_get_splayed_fn);
    register_vary(".db.parted.get",    RAY_FN_NONE,       ray_get_parted_fn);
    register_vary(".db.parted.tables", RAY_FN_NONE,       ray_get_parted_tables_fn);
    register_vary(".db.parted.fill",   RAY_FN_RESTRICTED, ray_fill_parted_fn);
    register_vary(".db.parted.append", RAY_FN_RESTRICTED, ray_append_parted_fn);

    /* GUID generation */
    register_unary("guid",       RAY_FN_NONE, ray_guid_fn);

    /* In-place mutation */
    register_vary("alter",       RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED, ray_alter_fn);

    /* Pattern matching */
    register_binary("like",      RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_LIKE), ray_like_fn);
    /* ilike is query-only (#1826): bound by no global name, it is the
     * function a query's evaluator calls for a clause the planner
     * declines, the kernel the planned OP_ILIKE runs (#1970). */
    {
        ray_t* obj = ray_fn_binary("ilike", RAY_FN_NONE, ray_ilike_fn);   /* registered: named below */
        reg_check(obj && !RAY_IS_ERR(obj), "ilike", "out of memory");
        reg_set_flags("ilike", obj, RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGB_ILIKE));
        ray_fn_set_own_sym(obj, ray_sym_intern("ilike", 5));
        ray_env_bind_query_only(ray_sym_intern("ilike", 5), obj);
        ray_query_lowered_own(obj, ray_sym_intern("ilike", 5));
#ifdef DEBUG
        assert(ray_query_rowwise_at_registration(ray_sym_intern("ilike", 5)) &&
               "RAY_REG_ROWWISE differs from the planner's rule");
#endif
        ray_release(obj);
    }

    /* date and time of a temporal value */
    register_unary("date",       RAY_FN_NONE, ray_date_fn);
    register_unary("time",       RAY_FN_NONE, ray_time_fn);

    /* Temporal field accessors: unary builtins that map 1:1 onto
     * ray_temporal_extract.  Registered here so `(ss ts)` / `(dd d)`
     * participate in the normal call machinery and `ts.ss` / `d.dd`
     * resolve through env_resolve's "is segment a callable" lookup
     * instead of a bespoke sym→field table. */
    register_unary("ss",         RAY_REG_ROWWISE, ray_extract_ss_fn);
    register_unary("hh",         RAY_REG_ROWWISE, ray_extract_hh_fn);
    register_unary("minute",     RAY_REG_ROWWISE, ray_extract_minute_fn);
    register_unary("yyyy",       RAY_REG_ROWWISE, ray_extract_yyyy_fn);
    register_unary("mm",         RAY_REG_ROWWISE, ray_extract_mm_fn);
    register_unary("dd",         RAY_REG_ROWWISE, ray_extract_dd_fn);
    register_unary("dow",        RAY_REG_ROWWISE, ray_extract_dow_fn);
    register_unary("doy",        RAY_REG_ROWWISE, ray_extract_doy_fn);

    /* Eval, parse, print, meta */
    register_unary("eval",       RAY_FN_NONE, ray_eval_builtin_fn);
    register_unary("parse",      RAY_FN_NONE, ray_parse_builtin_fn);
    register_vary("print",       RAY_FN_NONE, ray_print_fn);
    register_unary("meta",       RAY_FN_NONE, ray_meta_fn);

    /* System builtins — bound under the reserved `.sys.*` namespace so
     * user code can't shadow them and a glance at the name identifies
     * the category. */
    register_vary (".sys.gc",   RAY_FN_NONE,        ray_gc_fn);
    register_vary (".sys.exec", RAY_FN_RESTRICTED,  ray_system_fn);
    register_unary(".mem.objsize", RAY_FN_NONE,      ray_mem_objsize_fn);
    register_vary (".mem.ts",      RAY_FN_SPECIAL_FORM, ray_mem_ts_fn);
    /* Registry-dispatched system commands.  `.sys.cmd "name args"` is
     * the colon-command entry point; the per-command direct builtins below
     * skip the string parse for callers that already have a typed arg
     * in hand.  All share the table in lang/syscmd.c. */
    register_unary(".sys.cmd",    RAY_FN_RESTRICTED, ray_syscmd_string_dispatch_fn);
    register_vary (".sys.timeit", RAY_FN_NONE,       ray_sys_timeit_fn);
    register_unary(".sys.listen", RAY_FN_RESTRICTED, ray_sys_listen_fn);
    register_vary (".sys.listeners", RAY_FN_RESTRICTED, ray_sys_listeners_fn);
    register_unary(".sys.trust",  RAY_FN_RESTRICTED, ray_sys_trust_fn);
    register_vary (".sys.env",    RAY_FN_NONE,       ray_sys_env_fn);
    register_vary (".sys.args",   RAY_FN_NONE,       ray_sys_args_fn);

    /* OS env / process interaction under `.os.*` */
    register_unary( ".os.getenv", RAY_FN_RESTRICTED,  ray_getenv_fn);
    register_binary(".os.setenv", RAY_FN_RESTRICTED,  ray_setenv_fn);

    /* Filesystem metadata under `.fs.*` (issue #36): size + listing.
     * Predicates (exists / is-file / is-dir) are reachable via `try` on
     * these or via shell fallback through `.sys.cmd`. */
    register_unary( ".fs.size",   RAY_FN_NONE,        ray_fs_size_fn);
    register_unary( ".fs.list",   RAY_FN_NONE,        ray_fs_list_fn);

    /* IPC client primitives under `.ipc.*` */
    register_vary(  ".ipc.open",  RAY_FN_RESTRICTED,  ray_hopen_fn);
    register_unary( ".ipc.close", RAY_FN_RESTRICTED,  ray_hclose_fn);
    register_vary(  ".ipc.send",  RAY_FN_RESTRICTED,  ray_hsend_fn);
    /* A sync request whose reply goes to a callback from the poll loop
     * (#3167): restricted, as .ipc.send is. */
    register_vary(  ".ipc.send.cb", RAY_FN_RESTRICTED, ray_hsend_cb_fn);
    register_binary(".ipc.post",  RAY_FN_RESTRICTED,  ray_hpost_fn);
    /* Current connection handle inside any `.ipc.on.*` hook or .ipc.send.cb
     * callback, -1 otherwise.
     * Variadic for the `(.ipc.handle)` / `(.ipc.handle 0)` convention. */
    register_vary(  ".ipc.handle", RAY_FN_NONE,       ray_ipc_handle_fn);
    /* Every open connection as a table: read-only, so allowed under -U. */
    register_vary(  ".ipc.handles", RAY_FN_NONE,      ray_ipc_handles_fn);
    /* Deferred sync replies (#2334): defer the reply of the request
     * `.ipc.on.sync` handles, answer it later.  Privileged, as .ipc.send is:
     * a reply speaks for the server on another client's connection. */
    register_vary(  ".ipc.defer",  RAY_FN_RESTRICTED, ray_ipc_defer_fn);
    register_binary(".ipc.reply",  RAY_FN_RESTRICTED, ray_ipc_reply_fn);
    register_binary(".ipc.reply.err", RAY_FN_RESTRICTED, ray_ipc_reply_err_fn);
    /* How many are outstanding: read-only, allowed under -U. */
    register_vary(  ".ipc.deferred", RAY_FN_NONE,     ray_ipc_deferred_fn);
    /* True while evaluating inside an auto-journaled IPC request, where
     * the request itself is the journal entry and `.log.write` refuses. */
    register_vary(  ".ipc.auto_journal_eval", RAY_FN_NONE, ray_ipc_auto_journal_eval_fn);
    /* Transmit backlog policy: read, set the process default, or override
     * one connection.  Privileged — it decides when a peer is dropped. */
    register_vary(  ".ipc.txlimit", RAY_FN_RESTRICTED, ray_ipc_txlimit_fn);
    /* Transport policy: which faster road a connection may move to.
     * Privileged — it decides what this process offers its peers. */
    register_vary(  ".ipc.transport", RAY_FN_RESTRICTED, ray_ipc_transport_fn);
    /* Receive timing (#2810): privileged to set; the arrival of the request
     * being served is anyone's to read. */
    register_vary(  ".ipc.rxtime", RAY_FN_RESTRICTED, ray_ipc_rxtime_fn);
    register_vary(  ".ipc.hangup", RAY_FN_RESTRICTED, ray_ipc_hangup_fn);
    register_vary(  ".ipc.arrived", RAY_FN_NONE, ray_ipc_arrived_fn);

    /* Multicast/pub-sub over IPC.  Subscriptions are allowed under
     * restricted IPC; publishing stays privileged. */
    register_vary(  ".mc.sub",   RAY_FN_NONE,       ray_mc_sub_fn);
    register_unary( ".mc.unsub", RAY_FN_NONE,       ray_mc_unsub_fn);
    register_binary(".mc.pub",   RAY_FN_RESTRICTED, ray_mc_pub_fn);
    register_vary(  ".mc.stats", RAY_FN_NONE,       ray_mc_stats_fn);

    /* Remote-REPL session control under `.repl.*`.  Once .repl.connect
     * succeeds, the local REPL line-loop reroutes each subsequent input
     * through ray_ipc_send_verbose() until .repl.disconnect.  See
     * src/app/repl_remote.c for the state model. */
    register_unary(".repl.connect",    RAY_FN_RESTRICTED, ray_repl_connect_fn);
    register_vary( ".repl.disconnect", RAY_FN_RESTRICTED, ray_repl_disconnect_fn);
    register_unary(".repl.search",     RAY_FN_NONE,       ray_repl_search_fn);
    /* Read-only namespace completion (issue #441): builtins + keywords +
     * user bindings whose name begins with the given prefix.  RAY_FN_NONE
     * so remote editor clients can query it over IPC. */
    register_unary(".repl.complete",   RAY_FN_NONE,       ray_repl_complete_fn);
    /* Read-only metadata of a named global for editor tooling (#947):
     * calls and evaluates nothing, names only, so allowed under -U. */
    register_unary(".repl.signature",  RAY_FN_NONE,       ray_repl_signature_fn);
    /* Where the function a named global holds was written (#946): server
     * file paths and loaded source, so refused under -U. */
    register_unary(".repl.definition", RAY_FN_RESTRICTED, ray_repl_definition_fn);
    /* Read-only members and schema of a named global path (#945): reads
     * headers only, never rows or decoded columns; allowed under -U. */
    register_vary(".repl.inspect",     RAY_FN_NONE,       ray_repl_inspect_fn);

    /* Transaction-log journaling under `.log.*` — the -l/-L feature.
     * The CLI flags -l <base> / -L <base> call ray_journal_open() at
     * startup; these builtins expose the same machinery to Rayfall code
     * for manual control (open from a script, snapshot on demand, etc). */
    register_vary(".log.open",     RAY_FN_RESTRICTED, ray_log_open_fn);
    register_vary(  ".log.status", RAY_FN_NONE,       ray_log_status_fn);
    register_unary(".log.write",   RAY_FN_RESTRICTED, ray_log_write_fn);
    register_unary(".log.replay",  RAY_FN_RESTRICTED, ray_log_replay_fn);
    register_unary(".log.replay_report", RAY_FN_RESTRICTED, ray_log_replay_report_fn);
    register_unary(".log.validate",RAY_FN_NONE,       ray_log_validate_fn);
    register_vary(".log.roll",     RAY_FN_RESTRICTED, ray_log_roll_fn);
    register_vary(".log.snapshot", RAY_FN_RESTRICTED, ray_log_snapshot_fn);
    register_vary(".log.sync",     RAY_FN_NONE,       ray_log_sync_fn);
    register_vary(".log.posts",    RAY_FN_RESTRICTED, ray_log_posts_fn);
    register_vary(".log.close",    RAY_FN_RESTRICTED, ray_log_close_fn);
    register_vary(".log.purge",    RAY_FN_RESTRICTED, ray_log_purge_fn);

    /* quote — special form (unevaluated argument) */
    register_vary("quote",       RAY_FN_SPECIAL_FORM, ray_quote_fn);

    /* return — early exit from compiled lambda (0 args → null, 1 arg → value) */
    register_vary("return",      RAY_FN_NONE, ray_return_fn);

    /* rc — reference count */
    register_unary("rc",         RAY_FN_NONE, ray_rc_fn);

    /* diverse — check if all elements unique */
    register_unary("diverse",    RAY_FN_NONE, ray_diverse_fn);

    /* get — dictionary/table lookup (alias for at) */
    register_binary("get",       RAY_FN_NONE, ray_get_fn);

    /* remove — remove key from dict */
    register_binary("remove",    RAY_FN_NONE, ray_remove_fn);

    /* row — single row from table */
    register_binary("row",       RAY_FN_NONE, ray_row_fn);

    /* .time.* — monotonic clock, scheduled timers and sleep */
    register_vary (".time.mono",      RAY_FN_NONE,       ray_time_mono_fn);
    register_vary (".time.utc",       RAY_FN_NONE,       ray_time_utc_fn);
    register_vary (".time.local",     RAY_FN_NONE,       ray_time_local_fn);
    register_vary (".time.timer.set", RAY_FN_RESTRICTED, ray_time_timer_set_fn);
    register_unary(".time.timer.del", RAY_FN_RESTRICTED, ray_time_timer_del_fn);
    /* Restricted: a sleep stops the whole single-threaded server, and a
     * restricted peer may not occupy it at will (as with .sys.exec). */
    register_unary(".time.sleep",     RAY_FN_RESTRICTED, ray_time_sleep_fn);
    /* .time.tz.* — a UTC instant on a zone's wall clock */
    register_binary(".time.tz.local",   RAY_FN_NONE, ray_tz_local_fn);
    register_binary(".time.tz.offset",  RAY_FN_NONE, ray_tz_offset_fn);
    register_vary  (".time.tz.utc",     RAY_FN_NONE, ray_tz_utc_fn);
    register_vary  (".time.tz.version", RAY_FN_NONE, ray_tz_version_fn);

    /* env — list all global environment bindings */
    register_unary("env",        RAY_FN_NONE, ray_env_fn);

    /* Directional fold/scan variants */
    register_vary("fold-left",   RAY_FN_NONE, ray_fold_left_fn);
    register_vary("fold-while",  RAY_FN_NONE, ray_fold_while_fn);
    register_vary("converge",    RAY_FN_NONE, ray_converge_fn);
    register_vary("fold-right",  RAY_FN_NONE, ray_fold_right_fn);
    register_vary("scan-left",   RAY_FN_NONE, ray_scan_left_fn);
    register_vary("scan-right",  RAY_FN_NONE, ray_scan_right_fn);

    /* del, modify, pivot remain top-level language primitives.
     * Runtime/heap introspection moves under `.sys.*`. */
    register_vary("del",          RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED, ray_del_fn);
    register_vary(".sys.build", RAY_FN_NONE, ray_internals_fn);
    register_vary(".sys.mem",   RAY_FN_NONE, ray_memstat_fn);
    register_unary(".idx.uses", RAY_FN_NONE, ray_idx_uses_fn);
    register_vary(".sys.prof",  RAY_FN_NONE, ray_prof_fn);
    register_vary(".sys.querylog",        RAY_FN_NONE,       ray_qlog_fn);
    register_vary(".sys.querylog.stats",  RAY_FN_NONE,       ray_qlog_stats_fn);
    register_vary(".sys.querylog.timing", RAY_FN_NONE,       ray_qlog_timing_fn);
    register_vary(".sys.querylog.refusals", RAY_FN_NONE,     ray_qlog_refusals_fn);
    register_vary(".sys.querylog.enable", RAY_FN_RESTRICTED, ray_qlog_enable_fn);
    register_vary(".sys.join.par.min",    RAY_FN_RESTRICTED, ray_join_par_min_fn);
    register_vary(".sys.profile",         RAY_FN_NONE,       ray_callprof_fn);
    register_vary(".sys.profile.enable",  RAY_FN_RESTRICTED, ray_callprof_enable_fn);
    register_vary(".sys.profile.reset",   RAY_FN_RESTRICTED, ray_callprof_reset_fn);
    register_vary("modify",     RAY_FN_RESTRICTED, ray_modify_fn);
    register_vary("pivot",      RAY_FN_NONE, ray_pivot_fn);
    register_vary(".sys.info",  RAY_FN_NONE, ray_sysinfo_fn);
    register_unary("sym-name",   RAY_FN_NONE, ray_sym_name_fn);
    register_binary("unify",     RAY_FN_NONE, ray_unify_fn);
    register_binary("xrank",     RAY_FN_NONE, ray_xrank_fn);

    /* EAV triple storage */
    register_vary("datoms",        RAY_FN_NONE, ray_datoms_fn);
    register_vary("assert-fact",   RAY_FN_NONE, ray_assert_fact_fn);
    register_vary("retract-fact",  RAY_FN_NONE, ray_retract_fact_fn);
    register_vary("scan-eav",      RAY_FN_NONE, ray_scan_eav_fn);
    register_vary("pull",          RAY_FN_NONE, ray_pull_fn);

    /* Datalog */
    register_vary("rule",         RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED, ray_rule_fn);
    register_vary("query",        RAY_FN_SPECIAL_FORM, ray_query_fn);

    /* Programmatic Datalog API */
    register_vary("dl-program",    RAY_FN_NONE, ray_dl_program_fn);
    register_vary("dl-add-edb",    RAY_FN_RESTRICTED, ray_dl_add_edb_fn);
    register_unary("dl-stratify",  RAY_FN_RESTRICTED, ray_dl_stratify_fn);
    register_unary("dl-eval",      RAY_FN_RESTRICTED, ray_dl_eval_fn);
    register_binary("dl-query",    RAY_FN_NONE, ray_dl_query_fn);
    register_binary("dl-provenance", RAY_FN_NONE, ray_dl_provenance_fn);
    register_unary("dl-free",      RAY_FN_RESTRICTED, ray_dl_free_fn);

    /* Vector similarity / embeddings / HNSW */
    register_binary(".emb.cos-dist",    RAY_FN_NONE, ray_cos_dist_fn);
    register_binary(".emb.inner-prod",  RAY_FN_NONE, ray_inner_prod_fn);
    register_binary(".emb.l2-dist",     RAY_FN_NONE, ray_l2_dist_fn);
    register_unary ("norm",        RAY_FN_NONE, ray_norm_fn);
    register_binary("mmu",         RAY_FN_NONE, ray_mmu_fn);
    register_binary("lsq",         RAY_FN_NONE, ray_lsq_fn);
    register_unary ("inv",         RAY_FN_NONE, ray_inv_fn);
    register_unary ("flip",        RAY_FN_NONE, ray_flip_mat_fn);
    register_unary ("gram",        RAY_FN_NONE, ray_gram_fn);
    register_vary  (".emb.knn",         RAY_FN_NONE, ray_knn_fn);
    register_vary  (".emb.hnsw.build",  RAY_FN_NONE, ray_hnsw_build_fn);
    register_vary  (".emb.ann",         RAY_FN_NONE, ray_ann_fn);
    register_unary (".emb.hnsw.free",   RAY_FN_RESTRICTED, ray_hnsw_free_fn);
    register_binary(".emb.hnsw.set",   RAY_FN_RESTRICTED, ray_hnsw_save_fn);
    register_unary (".emb.hnsw.get",   RAY_FN_RESTRICTED, ray_hnsw_load_fn);
    register_unary (".emb.hnsw.info",   RAY_FN_NONE, ray_hnsw_info_fn);
    register_unary (".emb.model.get",   RAY_FN_RESTRICTED, ray_emb_model_get_fn);
    register_unary (".emb.model.info",  RAY_FN_NONE, ray_emb_model_info_fn);
    register_binary(".emb.tokens",      RAY_FN_NONE, ray_emb_tokens_fn);
    register_vary  (".emb.encode",      RAY_FN_NONE, ray_emb_encode_fn);

    /* Per-vector accelerator indices (see src/ops/idxop.h) */
    register_unary (".idx.zone",   RAY_FN_NONE, ray_idx_zone_fn);
    register_unary (".idx.hash",   RAY_FN_NONE, ray_idx_hash_fn);
    register_unary (".idx.sort",   RAY_FN_NONE, ray_idx_sort_fn);
    register_unary (".idx.bloom",  RAY_FN_NONE, ray_idx_bloom_fn);
    register_unary (".idx.drop",   RAY_FN_NONE, ray_idx_drop_fn);
    register_unary (".idx.has?",   RAY_FN_NONE, ray_idx_has_fn);
    register_vary  (".idx.info",   RAY_FN_NONE, ray_idx_info_vary_fn);

    /* Semantic attributes (see src/ops/idxop.c: (.attr.*) family) */
    register_binary(".attr.set",   RAY_FN_NONE, ray_attr_set_fn);
    register_unary (".attr.get",   RAY_FN_NONE, ray_attr_get_fn);
    register_unary (".attr.drop",  RAY_FN_NONE, ray_attr_drop_fn);

    /* Linked columns (see src/ops/linkop.h) */
    register_binary(".col.link",   RAY_FN_NONE, ray_col_link_fn);
    register_unary (".col.unlink", RAY_FN_NONE, ray_col_unlink_fn);
    register_unary (".col.link?",  RAY_FN_NONE, ray_col_link_p_fn);
    register_unary (".col.target", RAY_FN_NONE, ray_col_target_fn);

    /* Graph algorithms (see src/ops/graph_builtin.c, src/ops/traverse.c).
     * Build a CSR handle from an edge table, then dispatch any of the 18
     * algorithms in src/ops/traverse.c.  All wrappers are vary-arity so
     * the underlying algorithm's optional parameters surface uniformly.
     * Lifecycle handles auto-free on rc→0 (see RAY_ATTR_GRAPH branch in
     * src/mem/heap.c). */
    register_vary (".graph.build",         RAY_FN_NONE, ray_graph_build_fn);
    register_unary(".graph.free",          RAY_FN_RESTRICTED, ray_graph_free_fn);
    register_unary(".graph.info",          RAY_FN_NONE, ray_graph_info_fn);
    register_vary (".graph.pagerank",      RAY_FN_NONE, ray_graph_pagerank_fn);
    register_vary (".graph.connected",     RAY_FN_NONE, ray_graph_connected_fn);
    register_vary (".graph.dijkstra",      RAY_FN_NONE, ray_graph_dijkstra_fn);
    register_vary (".graph.louvain",       RAY_FN_NONE, ray_graph_louvain_fn);
    register_vary (".graph.degree",        RAY_FN_NONE, ray_graph_degree_fn);
    register_vary (".graph.topsort",       RAY_FN_NONE, ray_graph_topsort_fn);
    register_vary (".graph.dfs",           RAY_FN_NONE, ray_graph_dfs_fn);
    register_vary (".graph.cluster",       RAY_FN_NONE, ray_graph_cluster_fn);
    register_vary (".graph.betweenness",   RAY_FN_NONE, ray_graph_betweenness_fn);
    register_vary (".graph.closeness",     RAY_FN_NONE, ray_graph_closeness_fn);
    register_vary (".graph.mst",           RAY_FN_NONE, ray_graph_mst_fn);
    register_vary (".graph.random-walk",   RAY_FN_NONE, ray_graph_random_walk_fn);
    register_vary (".graph.k-shortest",    RAY_FN_NONE, ray_graph_k_shortest_fn);
    register_vary (".graph.shortest-path", RAY_FN_NONE, ray_graph_shortest_path_fn);
    register_vary (".graph.expand",        RAY_FN_NONE, ray_graph_expand_fn);
    register_vary (".graph.var-expand",    RAY_FN_NONE, ray_graph_var_expand_fn);
    /* NOT lazy-aware: ray_strlen_fn has no lazy branch and there is no
     * OP_STRLEN chain opcode — the flag made eval pass raw lazy handles
     * that fell through to the eager paths and errored.  Without the
     * flag eval materializes lazy args before the call. */
    register_unary("strlen",               RAY_REG_ROWWISE | RAY_REG_LOWER(RAY_DAGU_STRLEN), ray_strlen_fn);
    static const char* const registered_names[RAY_BI_N] = {
        [RAY_BI_ENLIST] = "enlist", [RAY_BI_COUNT] = "count", [RAY_BI_TAKE] = "take",
        [RAY_BI_FIRST] = "first", [RAY_BI_LAST] = "last", [RAY_BI_ADD] = "+",
        [RAY_BI_DO] = "do", [RAY_BI_LET] = "let",
    };
    for (int i = 0; i < RAY_BI_N; i++) {
        ray_t* f = ray_env_get(ray_sym_intern(registered_names[i], strlen(registered_names[i])));
        if (f && !RAY_IS_ERR(f)) ray_retain(f); else f = NULL;
        g_registered_builtins[i] = f;
    }
#ifdef DEBUG
    ray_query_check_lowered();
#endif
}

/* ══════════════════════════════════════════
 * Runtime lifecycle
 * ══════════════════════════════════════════ */

ray_err_t ray_lang_init(void) {
    ray_err_t err = ray_env_init();
    if (err != RAY_OK) return err;
    ray_register_builtins();
    return RAY_OK;
}

void ray_lang_destroy(void) {
    if (__VM && __VM->raise_val) { ray_release(__VM->raise_val); __VM->raise_val = NULL; }
    closure_tmpl_reset();
    tw_cache_clear();
    ray_callprof_destroy();
    ray_temporal_tz_reset();
    /* Reset global Datalog rule storage */
    ray_dl_reset_rules();
    if (g_at_builtin) { ray_release(g_at_builtin); g_at_builtin = NULL; }
    if (g_if_builtin) { ray_release(g_if_builtin); g_if_builtin = NULL; }
    for (int i = 0; i < RAY_BI_N; i++)
        if (g_registered_builtins[i]) { ray_release(g_registered_builtins[i]); g_registered_builtins[i] = NULL; }
    ray_env_destroy();
    ray_compile_reset();
    g_call_self_sym = -1;
}

/* ══════════════════════════════════════════
 * Tree-walking evaluator
 * ══════════════════════════════════════════ */

/* Fill a profiler span's payload — memory (sys_cur) and parallelism (qstats)
 * — from the live counters.  Mirrors exec_node's capture so direct-builtin
 * ops (arithmetic, aggregation, generators that run OUTSIDE the DAG) report
 * the same columns as DAG operators.  `result` is NULL at span START (no
 * row count to size yet). */
static inline void eval_span_payload(ray_prof_span_t* s, ray_t* result) {
    if (!s) return;
    int64_t cur = 0; ray_sys_get_stat(&cur, NULL);
    s->sys_cur = cur;
    s->qs_rows = ray_qstats_sum_rows();
    uint64_t sum = 0; uint32_t used = 0;
    ray_query_workers_snapshot(&used, &sum);
    s->qs_busy_ns = sum;
    s->qs_workers = used;
    if (result && !RAY_IS_ERR(result) && !RAY_IS_NULL(result)) {
        /* ray_len on a scalar atom returns the stored VALUE (the len field
         * aliases i64), not an element count — so a `(sum …)` result would
         * masquerade as a billion-row output.  A scalar is one row. */
        s->rows_out  = (result->type == RAY_TABLE) ? ray_table_nrows(result)
                     : ray_is_atom(result)         ? 1
                     :                                (int64_t)ray_len(result);
    }
}

/* Only the direct argument of ordinary SUM gets a fusion request. Nested
 * evaluations (including special forms) enter through ray_eval as usual. */
static ray_t* eval_impl(ray_t* obj, bool* summed);

#ifdef DEBUG
_Thread_local uint64_t ray_eval_lists_for_test;
#endif
struct ray_eval_share_s {
    ray_walk_memo_t   m;      /* tag 0: a form given; 1: its value; 2: its rows */
    int32_t           scope;  /* the scope depth of the begin */
    ray_eval_share_t* up;
};
static _Thread_local ray_eval_share_t* g_eval_share;

ray_eval_share_t* ray_eval_share_begin(void) {
    if (!__VM) return NULL;
    ray_eval_share_t* s = (ray_eval_share_t*)ray_calloc_raw(sizeof *s);
    if (!s) return NULL;
    s->m.active = true;
    s->scope = ray_env_scope_depth();
    s->up = g_eval_share;
    g_eval_share = s;
    return s;
}
bool ray_eval_share_form(ray_eval_share_t* s, ray_t* form) {
    uint64_t v;
    if (!s || !form || form->type != RAY_LIST || ray_wm_get(&s->m, form, NULL, 0, &v)) return false;
    return ray_wm_put(&s->m, form, NULL, 0, 1);
}
void ray_eval_share_end(ray_eval_share_t* s) {
    if (!s) return;
    for (uint64_t i = 0; i < s->m.cap; i++)
        if (s->m.slots[i].a && s->m.slots[i].tag == 1) ray_release((ray_t*)(uintptr_t)s->m.slots[i].val);
    g_eval_share = s->up;
    ray_wm_end(&s->m);
    ray_free_raw(s);
}
static __attribute__((noinline)) ray_t* eval_share(ray_t* obj) {
    ray_eval_share_t* s = g_eval_share;
    uint64_t v, r;
    /* a per-row pass's `if` notes the rows it meets (cond_rowif_fn) */
    if (!obj || obj->type != RAY_LIST || ray_wm_rc(obj) <= 1 ||
        s->scope != ray_env_scope_depth() || ray_rowif_active || g_ray_profile.active || ray_callprof_on() ||
        __VM->eval_depth >= RAY_EVAL_MAX_DEPTH || !ray_wm_get(&s->m, obj, NULL, 0, &v))
        return eval_impl(obj, NULL);
    if (ray_wm_get(&s->m, obj, NULL, 1, &v) && ray_wm_get(&s->m, obj, NULL, 2, &r)) {
        if (EVAL_INTERRUPTED()) return ray_error("cancel", "interrupted");
#ifdef DEBUG
        ray_eval_lists_for_test--;   /* counted by ray_eval, not evaluated */
#endif
        ray_retain((ray_t*)(uintptr_t)v);
        g_eval_rows = (int8_t)r;
        return (ray_t*)(uintptr_t)v;
    }
    ray_t* ret = eval_impl(obj, NULL);
    int8_t rows = g_eval_rows;
    if (ret && !RAY_IS_ERR(ret) && !ray_is_lazy(ret) &&
        ray_wm_put(&s->m, obj, NULL, 2, (uint8_t)rows) && ray_wm_put(&s->m, obj, NULL, 1, (uintptr_t)ret))
        ray_retain(ret);
    g_eval_rows = rows;
    return ret;
}

#ifdef DEBUG
/* out of line: ray_eval's frame is one of every level of the evaluator */
static __attribute__((noinline)) void eval_count_list(const ray_t* obj) {
    if (obj && obj->type == RAY_LIST) ray_eval_lists_for_test++;
}
#endif
ray_t* ray_eval(ray_t* obj) {
#ifdef DEBUG
    eval_count_list(obj);
#endif
    if (RAY_UNLIKELY(g_eval_share != NULL)) return eval_share(obj);
    return eval_impl(obj, NULL);
}

/* The interpreter's query concat of three or more operands, elems[1..n-1],
 * joined left to right as the binary concat below joins two (#1592): each
 * step joins text row by row, symbols as well as strings (#2051), and is
 * otherwise the call.  The result's provenance is left in g_eval_rows, as
 * ray_eval leaves it. */
static ray_t* eval_concat_fold_steps(ray_t* head, ray_t** elems, int64_t n, int8_t* rows_out) {
    if (fn_is_restricted(head)) return ray_error("access", "restricted");
    char nm[16];
    memcpy(nm, ray_fn_name(head), 14); nm[14] = '\0';   /* inline name: 13 characters and a NUL */
    bool rowwise = vm_fn_rowwise(head);
    ray_t* acc = ray_eval(elems[1]);
    int8_t acc_rows = g_eval_rows;
    if (acc && RAY_IS_ERR(acc)) return acc;
    for (int64_t i = 2; i < n; i++) {
        ray_t* right = ray_eval(elems[i]);
        int8_t right_rows = g_eval_rows;
        if (right && RAY_IS_ERR(right)) { if (acc) ray_release(acc); return right; }
        if (acc && ray_is_lazy(acc)) {
            acc = ray_lazy_materialize(acc);
            if (!acc || RAY_IS_ERR(acc)) {
                if (right) ray_release(right);
                return acc ? acc : ray_error("type", "call: an argument answered no value");
            }
        }
        if (right && ray_is_lazy(right)) {
            right = ray_lazy_materialize(right);
            if (!right || RAY_IS_ERR(right)) {
                ray_release(acc);
                return right ? right : ray_error("type", "call: an argument answered no value");
            }
        }
        RAY_ASSERT_VALUE(acc); RAY_ASSERT_VALUE(right);
        if (RAY_IS_NULL(acc) || RAY_IS_NULL(right)) {
            int8_t lt = acc->type, rt = right->type;
            ray_release(acc);
            ray_release(right);
            return ray_error("type", "binary op: null operand not supported, got %s and %s", ray_type_name(lt), ray_type_name(rt));
        }
        int8_t rows = rowwise ? rows_join(acc_rows, right_rows) : 0;
        ray_t* result;
        if (vm_text_value(acc, true) && vm_text_value(right, true)) {
            bool lr = acc_rows >= 0 ? acc_rows > 0 : ray_query_expr_reads_rows(elems[1]);
            bool rr = right_rows >= 0 ? right_rows > 0 : ray_query_expr_reads_rows(elems[i]);
            bool scalar_ok = !ray_eval_query_helper_active() || lr || rr;
            if (scalar_ok && (ray_is_atom(acc) || lr) && (ray_is_atom(right) || rr)) {
                result = ray_concat_text_fn(acc, right,
                                            (acc->type == -RAY_STR && lr) ||
                                            (right->type == -RAY_STR && rr));
                rows = lr || rr;
            } else {
                result = ray_concat_fn(acc, right);
                rows = 0;
            }
        } else {
            result = ray_concat_fn(acc, right);
        }
        result = ray_sig_note(nm, result);
        ray_release(acc);
        ray_release(right);
        acc = result;
        acc_rows = rows;
        if (!acc || RAY_IS_ERR(acc)) break;
    }
    *rows_out = acc_rows;
    return acc;
}

/* Takes `head`. */
static __attribute__((noinline)) ray_t* eval_concat_fold(ray_t* head, ray_t** elems, int64_t n) {
    int8_t rows = 0;
    ray_t* ret = n - 1 > 255
        ? ray_error("arity", "concat: expected 2 to 255 arguments, got %lld", (long long)(n - 1))
        : eval_concat_fold_steps(head, elems, n, &rows);
    ray_release(head);
    eval_marks_clear();
    g_eval_rows = rows;
    return ret;
}

static ray_t* eval_impl(ray_t* obj, bool* summed) {

    if (!obj || RAY_IS_ERR(obj)) return obj;

    /* All eval-context state (depth, scope, restricted, nfo/trace) lives
     * on the per-thread VM — a thread must bind one before evaluating. */
    if (RAY_UNLIKELY(!__VM))
        return ray_error("state", "no VM bound to this thread");

    if (__VM->eval_depth == 0) {
        affine_sum_cache_clear();
        tw_cache_clear();
        /* Scope the parallelism counters to THIS top-level query.  The
         * slots are process-cumulative otherwise, so a serial op would
         * inherit the worker count of whatever ran before it (e.g. table
         * construction), reading as "28 workers, 0 busy".  Resetting at the
         * query boundary — and setting PROF mode here rather than only in
         * ray_execute — also means non-DAG paths (the select special form,
         * direct builtins) get their pool dispatches measured, and keeps
         * capture strictly off (mode 0) when the profiler is disabled. */
        bool capture  = g_ray_profile.active || ray_qlog_enabled();
        bool progress = ray_progress_active();
        ray_query_workers_begin(capture, progress);
    }

    /* Check for external interrupt (e.g. Ctrl-C from REPL) */
    if (EVAL_INTERRUPTED()) return ray_error("cancel", "interrupted");

    /* The stack is read every fourth level: four levels are far below
     * the reserve in any build, and the hot path skips the read. */
    int32_t depth_now = ++__VM->eval_depth;
    if (RAY_UNLIKELY(depth_now > RAY_EVAL_MAX_DEPTH ||
                     ((depth_now & 3) == 0 && ray_stack_short()))) {
        __VM->eval_depth--;
        return ray_error("limit", "eval depth exceeded");
    }

    ray_t* ret;
    bool row_if = false, free_v = false, own = false;   /* published as g_eval_row_if, g_eval_free, g_eval_own */
    int8_t rows = -1;   /* provenance of ret; published as g_eval_rows at out: */

    /* Direct-builtin profiling span: opened just before the head-dispatch
     * switch below (for UNARY/BINARY/VARY builtins), closed at `out:`.
     * Extends the profiler's coverage to ops that run outside the DAG —
     * generators (`til`), arithmetic (`+`), aggregation (`count`/`sum`) —
     * which otherwise leave the whole query opaque in a single `eval` tick.
     * NULL/-1 on every path that never reaches the switch (atoms, errors). */
    ray_prof_span_t* ev_span = NULL;
    const char*      ev_name = NULL;
    int64_t          ev_idx  = -1;
    int32_t          cp_frame = -1;   /* call profiler frame (lang/callprof.h) */

    /* Atoms: return themselves (retain) */
    if (ray_is_atom(obj)) {
        /* Name reference: resolve from env (unflagged default; ATTR_QUOTED clear) */
        if (obj->type == -RAY_SYM && !(obj->attrs & ATTR_QUOTED)) {
            /* Check for null keyword — compare by string, not cached sym_id,
             * because sym table may be reinitialized between test runs */
            {
                ray_t* name_str = ray_sym_str(obj->i64);
                if (name_str && ray_str_len(name_str) == 4 &&
                    memcmp(ray_str_ptr(name_str), "null", 4) == 0) {
                    ray_release(name_str);
                    ret = RAY_NULL_OBJ; goto out;
                }
                if (name_str) ray_release(name_str);
            }

            uint8_t val_rows = 0;   /* a query's column binding, or a helper's */
            ray_t* val = ray_env_resolve_rows(obj->i64, &val_rows);
            if (!val) {
                ret = undefined_name_error(obj->i64);
                goto out;
            }
            /* env_resolve may also return a real error (e.g. nyi from a
             * parted-target link deref inside the dotted walker) — surface
             * it directly rather than treating it as a found value. */
            if (RAY_IS_ERR(val)) { ret = val; goto out; }
            /* env_resolve hands back an owned ref; no extra retain. */
            row_if = (val_rows & RAY_ROWS_IF) != 0;
            free_v = (val_rows & RAY_ROWS_FREE) != 0;
            own = (val_rows & RAY_ROWS_OWN) != 0;
            rows = vrows_to(val_rows & (uint8_t)~RAY_ROWS_MARKS);
            if (RAY_UNLIKELY(ray_update_row_outer && (val_rows & RAY_ROWS_OUTER)))
                free_v = ray_update_group_row_active();
            ret = val; goto out;
        }
        /* Literal symbol (ATTR_QUOTED set).  Inside a query, a literal that
         * names a from-table COLUMN resolves to that column (B3 Part 2).  We
         * consult ONLY the active query table's column set — never the env
         * scope chain — so a literal never captures a lambda/let local, and
         * the rule fires only while a query is active (ray_active_query_table
         * is NULL otherwise).  A literal naming no column returns itself.
         * Named helper bodies keep bytecode's literal semantics; an inline
         * lambda is query text, and a nested query re-enables its own
         * column-name interpretation. */
        if (obj->type == -RAY_SYM && !ray_eval_query_helper_literals()) {
            /* The column — or, during a per-row evaluation, its cell in the
             * current row (ray_active_query_literal). */
            ray_t* v = ray_active_query_literal(obj->i64);
            if (v) { ret = v; rows = 1; goto out; }
        }
        ray_retain(obj);
        free_v = true;
        ret = obj; rows = 0; goto out;
    }

    /* Non-list vectors (incl. RAY_DICT/RAY_TABLE): return themselves —
     * dict literals are self-evaluating; values stay unevaluated.  Use
     * the (dict ...) builtin for evaluated construction. */
    if (obj->type != RAY_LIST) {
        /* A dict built as a value holds distinct keys (#2607).  A query's
         * clause dict is no value: the query reads it unevaluated, and its
         * asc: and desc: may repeat. */
        if (obj->type == RAY_DICT) {
            ray_t* bad = ray_dict_keys_check(ray_dict_slots(obj)[0], "dict");
            if (bad) { ret = bad; rows = 0; goto out; }
        }
        free_v = true;
        ray_retain(obj); ret = obj; rows = 0; goto out;
    }

    /* Empty list */
    if (ray_len(obj) == 0) { ray_retain(obj); ret = obj; rows = 0; goto out; }

    /* List: evaluate first element, dispatch by type */
    ray_t** elems = (ray_t**)ray_data(obj);
    int literal_fallback = (obj->attrs & RAY_EVAL_LITERAL_FALLBACK) != 0;
    ray_t* head;
    if (RAY_UNLIKELY(ray_eval_text_depth > 0) && elems[0]->type == -RAY_SYM) {
        /* a call head in eval's text: a column it would lose to the
         * builtin of its name is not loaded for it (#3184) */
        int64_t was = ray_eval_head_sym;
        ray_eval_head_sym = elems[0]->i64;
        head = ray_eval(elems[0]);
        ray_eval_head_sym = was;
    } else {
        head = ray_eval(elems[0]);
    }
    if (RAY_IS_ERR(head) && elems[0]->type == -RAY_SYM && !(elems[0]->attrs & ATTR_QUOTED)) {
        /* a query-only builtin is reached as a call head only (#1970) */
        ray_t* q = ray_env_query_only_head(elems[0]->i64);
        if (q) { ray_error_free(head); head = q; }
    }
    if (RAY_IS_ERR(head)) {
        const char* code = ray_err_code(head);
        if (literal_fallback && code && strcmp(code, "name") == 0) {
            ray_error_free(head);
            ray_retain(obj);
            ret = obj; goto out;
        }
        ret = head; goto out;
    }

    if (RAY_UNLIKELY((uint8_t)(head->type - RAY_LAMBDA) > RAY_VARY - RAY_LAMBDA)) {
        /* A name that found a query's column, which no call can take: the
         * builtin of that name wins in head position (#2072). */
        if (elems[0]->type == -RAY_SYM && !(elems[0]->attrs & ATTR_QUOTED)) {
            ray_t* b = ray_env_head_builtin(elems[0]->i64, false);
            if (b) { ray_release(head); head = b; }
        }
        /* A head that evaluated to a symbol: the function it names, or the
         * refusal of a name holding one (symbol_head_fn). */
        if (head->type == -RAY_SYM) {
            ray_t* r = NULL;
            head = symbol_head_fn(obj, head, &r);
            if (!head) { ret = r; goto out; }
        }
    }

    int64_t n = ray_len(obj);

    /* Open a profiling span around the builtin invocation.  Gated on the
     * profiler flag FIRST so the disabled path is a single predicted branch
     * per call — nothing else runs (pillar-4 zero-cost-off).  ray_fn_name
     * reads the label inline from the fn object's aux bytes — stable for
     * as long as `head` lives, but NOT beyond: a builtin's env slot can be
     * rebound (e.g. `(set + ...)`), dropping the object's refcount to zero
     * and freeing those bytes.  The span outlives this call (read later by
     * `.sys.prof`, possibly after such a rebind), so the raw aux pointer
     * must not be stored directly.  Intern it instead: the sym table's
     * arena never frees or relocates an interned string once allocated, so
     * ray_str_ptr(ray_sym_str(...)) is valid for the rest of the process,
     * independent of `head`'s lifetime. */
    if (g_ray_profile.active &&
        (head->type == RAY_UNARY || head->type == RAY_BINARY ||
         head->type == RAY_VARY)) {
        const char* raw_name = ray_fn_name(head);
        ray_t* name_atom = ray_sym_str(ray_sym_intern(raw_name, strlen(raw_name)));
        ev_name = name_atom ? ray_str_ptr(name_atom) : raw_name;
        ev_span = ray_profile_span_start(ev_name);
        if (ev_span) {
            ev_idx = (int64_t)g_ray_profile.n - 1;   /* index of this START */
            eval_span_payload(ev_span, NULL);
        }
    }

    /* The call profiler times top-level calls by their parsed list. */
    if (RAY_UNLIKELY(ray_callprof_on())) cp_frame = ray_callprof_enter_node(obj);

    switch (head->type) {
        case RAY_UNARY: {
            if (fn_is_restricted(head)) { ray_release(head); ret = ray_error("access", "restricted"); goto out; }
            ray_unary_fn fn = (ray_unary_fn)(uintptr_t)head->i64;
            ray_binary_fn fn2 = unary_binary_overload(fn);
            /* Row provenance follows a builtin the planner lowers row by row. */
            bool rowwise = ray_active_query_table() && vm_fn_rowwise(head);
            if (n == 3 && fn2) {
                ray_t* left = ray_eval(elems[1]);
                int8_t left_rows = g_eval_rows;
                if (!left || RAY_IS_ERR(left)) { ray_release(head); ret = left ? left : ray_error("type", "call: an argument answered no value"); goto out; }
                ray_t* right = ray_eval(elems[2]);
                int8_t right_rows = g_eval_rows;
                rows = rowwise ? rows_join(left_rows, right_rows) : 0;
                ray_release(head);
                if (!right || RAY_IS_ERR(right)) { ray_release(left); ret = right ? right : ray_error("type", "call: an argument answered no value"); goto out; }
                if (ray_is_lazy(left)) {
                    left = ray_lazy_materialize(left);
                    if (!left || RAY_IS_ERR(left)) { ray_release(right); ret = left ? left : ray_error("type", "call: a lazy argument answered no value"); goto out; }
                }
                if (ray_is_lazy(right)) {
                    right = ray_lazy_materialize(right);
                    if (!right || RAY_IS_ERR(right)) { ray_release(left); ret = right ? right : ray_error("type", "call: a lazy argument answered no value"); goto out; }
                }
                ret = (is_collection(left) || is_collection(right))
                    ? minmax_map(fn2, left, right) : fn2(left, right);
                ray_release(left);
                ray_release(right);
                goto out;
            }
            if (n != 2) {
                ray_t* arity_err = ray_sig_arity(ray_fn_name(head), "1", (int)(n-1));
                ray_release(head); ret = arity_err; goto out;
            }
            char nm[16];
            memcpy(nm, ray_fn_name(head), 14); nm[14] = '\0';   /* inline name: 13 characters and a NUL */
            uint8_t fn_attrs = head->attrs;
            if (fn == (ray_unary_fn)ray_count_fn) {
                int handled = 0;
                ray_t* fast = ray_try_count_select_expr(elems[1], &handled);
                if (handled) {
                    ray_release(head);
                    ret = fast ? fast : ray_error("type", "call: the fused form answered no value");
                    rows = 0; goto out;
                }
            }
            if (fn == (ray_unary_fn)ray_first_fn) {
                /* (first (select ...)): the select's first row alone */
                int handled = 0;
                ray_t* top = ray_try_select_head_expr(elems[1], 1, &handled);
                if (handled) {
                    ray_release(head);
                    ret = top && !RAY_IS_ERR(top) ? ray_first_fn(top) : top;
                    if (top && !RAY_IS_ERR(top)) ray_release(top);
                    rows = 0; goto out;
                }
            }
            bool fused = false;
            const ray_t* outer = ray_update_row_outer;
            if (RAY_UNLIKELY(outer && (fn_attrs & RAY_FN_AGGR))) ray_update_row_outer = RAY_UPDATE_NO_OUTER;
            ray_t* arg = eval_impl(elems[1], fn == (ray_unary_fn)ray_sum_fn ? &fused : NULL);
            ray_update_row_outer = outer;
            if (fused) { ray_release(head); ret = arg; rows = 0; goto out; }
            int8_t arg_rows = g_eval_rows;
            row_if = rowwise && g_eval_row_if;
            free_v = free_operand(arg);
            own = g_eval_own || ((fn_attrs & RAY_FN_AGGR) && !g_eval_free);
            rows = rowwise ? g_eval_rows : 0;
            ray_release(head);
            if (arg && RAY_IS_ERR(arg)) { ret = arg; goto out; }
            /* Materialise lazy arg for non-lazy-aware fns.
             * arg is an owned ref (returned from ray_eval); materialise
             * consumes it — no extra ray_release needed after the call. */
            if (!(fn_attrs & RAY_FN_LAZY_AWARE) && arg && ray_is_lazy(arg)) {
                arg = ray_lazy_materialize(arg); /* consumes owned ref */
                if (!arg || RAY_IS_ERR(arg)) { ret = arg ? arg : ray_error("type", "call: a lazy argument answered no value"); goto out; }
            }
            ray_t* result;
            RAY_ASSERT_VALUE(arg);
            if (RAY_UNLIKELY(fn_attrs & RAY_FN_ROWWISE)) {   /* applied per row in a query (#1594) */
                uint8_t r1 = vrows_from(arg_rows);
                ray_t* rw = rowwise_apply(RAY_UNARY, (void*)(uintptr_t)fn, &arg, &r1, 1);
                if (rw) {
                    if (arg) ray_release(arg);
                    rows = RAY_IS_ERR(rw) ? 0 : 1;
                    ret = rw; goto out;
                }
            }
            /* first / last of the query's rows skip nulls (#1673) */
            ray_t* edge = vm_fn_is_edge((int64_t)(uintptr_t)fn)
                ? ray_query_edge_value((void*)(uintptr_t)fn, arg, vrows_from(arg_rows)) : NULL;
            if (edge) {
                if (arg) ray_release(arg);
                ret = edge; goto out;
            }
            if (RAY_IS_NULL(arg)) {
                /* Only nil?/type/ser safely handle null */
                result = (fn == (ray_unary_fn)ray_nil_fn || fn == (ray_unary_fn)ray_type_fn ||
                          fn == (ray_unary_fn)ray_ser_fn) ? fn(arg) : ray_error("type", "%s: the generic null is not an argument; only nil?, type and ser take it", nm);
            } else if ((fn_attrs & RAY_FN_ATOMIC) && is_collection(arg))
                result = atomic_map_unary(fn, arg);
            else
                result = fn(arg);
            result = ray_sig_note(nm, result);
            if (arg) ray_release(arg);
            ret = result; goto out;
        }
        case RAY_BINARY: {
            if (n > 3 && (ray_binary_fn)(uintptr_t)head->i64 == (ray_binary_fn)ray_concat_fn &&
                !(head->attrs & RAY_FN_SPECIAL_FORM) && ray_active_query_table()) {
                /* A query's concat takes up to 255 operands (OP_CONCAT).  Where
                 * the interpreter evaluates it, a by: projection or a fallback,
                 * join them left to right: (concat a b c) is
                 * (concat (concat a b) c) (#1592). */
                ret = eval_concat_fold(head, elems, n);
                rows = g_eval_rows;
                goto out;
            }
            if (n != 3) {
                ray_t* arity_err = ray_sig_arity(ray_fn_name(head), "2", (int)(n-1));
                ray_release(head); ret = arity_err; goto out;
            }
            if (fn_is_restricted(head)) { ray_release(head); ret = ray_error("access", "restricted"); goto out; }
            char nm[16];
            memcpy(nm, ray_fn_name(head), 14); nm[14] = '\0';   /* inline name: 13 characters and a NUL */
            ray_binary_fn fn = (ray_binary_fn)(uintptr_t)head->i64;
            uint8_t fn_attrs = head->attrs;
            if (fn_attrs & RAY_FN_SPECIAL_FORM) {
                bool inherits = form_inherits_rows(head);
                ray_release(head);
                ret = ray_sig_note(nm, fn(elems[1], elems[2]));
                row_if = inherits && g_eval_row_if;
                own = inherits && g_eval_own;
                free_v = inherits && g_eval_free;
                rows = inherits ? g_eval_rows : 0;
                goto out;
            }
            if (fn == (ray_binary_fn)ray_take_fn && ray_select_form_whole(elems[1])) {
                /* (take (select ...) n), n > 0 a literal or a name the
                 * select cannot rebind: the select's first n rows alone; a select of fewer rows is
                 * its whole result, which take then repeats as for any table.  The shape is
                 * checked first, so no other take reads its count early. */
                ray_t* nv = take_count_arg(elems[2], elems[1]);
                int handled = 0;
                ray_t* top = nv ? ray_try_select_head_expr(elems[1], as_i64(nv), &handled) : NULL;
                if (handled) {
                    ray_release(head);
                    if (top && !RAY_IS_ERR(top) && top->type == RAY_TABLE &&
                        ray_table_nrows(top) < as_i64(nv)) {
                        ret = ray_take_fn(top, nv);
                        ray_release(top);
                    } else {
                        ret = top;
                    }
                    ray_release(nv);
                    rows = 0; goto out;
                }
                if (nv) ray_release(nv);
            }
            bool rowwise = ray_active_query_table() && vm_fn_rowwise(head);
            uint16_t fn_opcode = RAY_FN_OPCODE(head);
            bool arith = (fn_opcode >= OP_ADD && fn_opcode <= OP_MOD) || fn_opcode == OP_POW || fn == ray_idiv_fn;
            const ray_t* outer0 = ray_update_row_outer, *outer = outer0;
            if (RAY_UNLIKELY(outer != NULL)) {
                if (fn_attrs & RAY_FN_AGGR) outer = RAY_UPDATE_NO_OUTER;
                else if (arith && outer == RAY_UPDATE_NO_OUTER) outer = obj;
                ray_update_row_outer = outer;
            }
            ray_t* left = ray_eval(elems[1]);
            int8_t left_rows = g_eval_rows;
            bool left_if = g_eval_row_if, left_given = g_eval_free, left_free = free_operand(left), left_own = g_eval_own;
            if (left && RAY_IS_ERR(left)) {
                ray_update_row_outer = outer0;
                ray_release(head);
                ret = left; goto out;
            }
            ray_t* right = ray_eval(elems[2]);
            int8_t right_rows = g_eval_rows;
            bool right_if = g_eval_row_if, right_free = free_operand(right), right_own = g_eval_own;
            /* at reads the place, the row's own when the index is the row's */
            own = left_own || right_own || (!left_given && ((fn_attrs & RAY_FN_AGGR) || fn == ray_at_fn));
            ray_update_row_outer = outer0;
            free_v = (left_free && right_free) ||
                     (RAY_UNLIKELY(outer != NULL) && free_name_operand(fn, left, left_given, right, g_eval_free));
            row_if = rowwise && (left_if || right_if);
            if (right && RAY_IS_ERR(right)) {
                ray_release(head); if (left) ray_release(left);
                ret = right; goto out;
            }
            /* Materialise lazy args for non-lazy-aware fns.
             * left/right are owned refs (returned from ray_eval); materialise
             * consumes them — no extra ray_release needed after each call. */
            if (!(fn_attrs & RAY_FN_LAZY_AWARE)) {
                if (left && ray_is_lazy(left)) {
                    left = ray_lazy_materialize(left); /* consumes owned ref */
                    if (!left || RAY_IS_ERR(left)) {
                        ray_release(head); if (right) ray_release(right);
                        ret = left ? left : ray_error("type", "call: an argument answered no value"); goto out;
                    }
                }
                if (right && ray_is_lazy(right)) {
                    right = ray_lazy_materialize(right); /* consumes owned ref */
                    if (!right || RAY_IS_ERR(right)) {
                        ray_release(head); if (left) ray_release(left);
                        ret = right ? right : ray_error("type", "call: an argument answered no value"); goto out;
                    }
                }
            }
            /* If either arg is NULL/void, only == and != can handle it */
            RAY_ASSERT_VALUE(left); RAY_ASSERT_VALUE(right);
            if (RAY_IS_NULL(left) || RAY_IS_NULL(right)) {
                if (fn == ray_identical_fn || fn == (ray_binary_fn)ray_eq_fn || fn == (ray_binary_fn)ray_neq_fn) {
                    ray_release(head);
                    ray_t* result = fn(left, right);
                    ray_release(left);
                    ray_release(right);
                    ret = result; goto out;
                }
                int8_t lt = left->type, rt = right->type;
                ray_release(head);
                ray_release(left);
                ray_release(right);
                ret = ray_error("type", "binary op: null operand not supported, got %s and %s", ray_type_name(lt), ray_type_name(rt)); goto out;
            }
            ray_release(head);
            ray_t* result;
            rows = rowwise ? rows_join(left_rows, right_rows) : 0;
            if (summed && fn == ray_add_fn) {
                result = affine_literal(elems[1]) ? try_sum_affine(right, left) :
                         affine_literal(elems[2]) ? try_sum_affine(left, right) : NULL;
                if (result) {
                    *summed = true;
                    ray_release(left);
                    ray_release(right);
                    ret = result; goto out;
                }
            }
            /* a row's atom against one vector for every row: selected by an
             * `if`, or a column's inside arithmetic that holds one */
            if (RAY_UNLIKELY(outer != NULL) && arith &&
                ((ray_is_atom(left) && right_free && ray_is_vec(right) && !left_own && (left_if || left_rows == 1)) ||
                 (ray_is_atom(right) && left_free && ray_is_vec(left) && !right_own && (right_if || right_rows == 1)))) {
                ret = ray_update_group_arith_error(left, right, left_if || right_if ? NULL : outer);
                if (ret) {
                    ray_release(left);
                    ray_release(right);
                    goto out;
                }
            }
            if ((fn_attrs & RAY_FN_ATOMIC) && (is_collection(left) || is_collection(right)))
                result = atomic_map_binary_op(fn, fn_opcode, left, right);
            else if (fn == ray_concat_fn && ray_active_query_table() &&
                     (left->type == RAY_STR || left->type == -RAY_STR) &&
                     (right->type == RAY_STR || right->type == -RAY_STR)) {
                /* Row by row, a column's cell is an atom: it still carries
                 * the column's row provenance, and a STR cell its type.  An
                 * interpreted helper's result has unknown provenance; its
                 * syntax decides.  In the query's own expression two scalar
                 * text operands join; inside a function a call without row
                 * data among its operands keeps collection semantics. */
                bool lr = left_rows >= 0 ? left_rows > 0 : ray_query_expr_reads_rows(elems[1]);
                bool rr = right_rows >= 0 ? right_rows > 0 : ray_query_expr_reads_rows(elems[2]);
                bool scalar_ok = !ray_eval_query_helper_active() || lr || rr;
                if (scalar_ok && (ray_is_atom(left) || lr) && (ray_is_atom(right) || rr)) {
                    result = ray_concat_text_fn(left, right,
                                                (left->type == -RAY_STR && lr) ||
                                                (right->type == -RAY_STR && rr));
                    rows = lr || rr;
                } else {
                    result = fn(left, right);
                    rows = 0;
                }
            }
            else
                result = fn(left, right);
            result = ray_sig_note(nm, result);
            ray_release(left);
            ray_release(right);
            ret = result; goto out;
        }
        case RAY_VARY: {
            if (fn_is_restricted(head)) { ray_release(head); ret = ray_error("access", "restricted"); goto out; }
            ray_vary_fn fn = (ray_vary_fn)(uintptr_t)head->i64;
            char nm[16];
            memcpy(nm, ray_fn_name(head), 14); nm[14] = '\0';   /* inline name: 13 characters and a NUL */
            /* insert or alter reached through any head but the literal name
             * or a global alias: an ordinary call, its operands evaluated
             * first, and its quoted target is no binding of this function. */
            bool callee_mutator = (head->attrs & RAY_FN_SPECIAL_FORM) &&
                                  ray_fn_is_local_mutator(head) &&
                                  !mutator_head_is_global(elems[0], head);
            if ((head->attrs & RAY_FN_SPECIAL_FORM) && !callee_mutator) {
                /* A control form returns one of its operands; any other
                 * form (a query, a table op) builds a new value. */
                bool inherits = form_inherits_rows(head);
                /* data, as a global an inlined helper reads is written */
                bool quoted = ray_update_group_row_active() && strcmp(ray_fn_core_name(head), "quote") == 0;
                ray_release(head);
                ret = ray_sig_note(nm, fn(elems + 1, n - 1));
                row_if = inherits && g_eval_row_if;
                own = inherits && g_eval_own;
                free_v = quoted || (inherits && g_eval_free);
                rows = inherits ? g_eval_rows : 0;
                goto out;
            }
            int64_t argc = n - 1;
            /* A printed LIST can contain arbitrarily many cells.  Keep the
             * usual stack path and arity guard for other variadic calls. */
            if (argc > 64 && fn != ray_list_fn) { ray_release(head); ret = ray_error("domain", "call: too many args, max 64, got %lld", (long long)argc); goto out; }
            ray_t* stack_args[64];
            ray_t** args = stack_args;
            if (argc > 64) {
                if ((uint64_t)argc > SIZE_MAX / sizeof(ray_t*)) { ray_release(head); ret = ray_error("limit", "call: %lld arguments overflow the argument array", (long long)argc); goto out; }
                args = ray_alloc_raw((size_t)argc * sizeof(ray_t*));
                if (!args) { ray_release(head); ret = ray_error("oom", NULL); goto out; }
            }
            int8_t any_rows = 0;
            free_v = argc > 0;
            uint8_t argv_rows[64];   /* each argument's flag, for a row-wise builtin */
            for (int64_t i = 0; i < argc; i++) {
                /* .json.get's type, a quoted symbol after the path, names a
                 * type, never a column a query would read it as */
                ray_t* ai = elems[i + 1];
                if (i == 2 && fn == ray_json_get_fn && ai && ai->type == -RAY_SYM &&
                    (ai->attrs & ATTR_QUOTED)) {
                    ray_retain(ai);
                    args[i] = ai;
                    argv_rows[i] = 0;
                    continue;
                }
                args[i] = ray_eval(ai);
                free_v = free_v && free_operand(args[i]);
                any_rows = rows_join(any_rows, g_eval_rows);
                if (i < 64) argv_rows[i] = vrows_from(g_eval_rows);
                if (!args[i] || RAY_IS_ERR(args[i])) {
                    ray_t* err = (!args[i]) ? ray_error("type", "call: an argument answered no value") : args[i];
                    for (int64_t j = 0; j < i; j++) ray_release(args[j]);
                    if (args != stack_args) ray_free_raw(args);
                    ray_release(head);
                    ret = err; goto out;
                }
            }
            rows = fn == ray_return_fn ? any_rows
                 : any_rows && ray_active_query_table() && vm_fn_rowwise(head) ? any_rows : 0;
            if (!(head->attrs & RAY_FN_LAZY_AWARE)) {
                ray_t* err = materialize_owned_args(args, argc);
                if (err) { if (args != stack_args) ray_free_raw(args); ray_release(head); ret = err; goto out; }
            }
            uint8_t vary_attrs = head->attrs;
            ray_release(head);
            if (callee_mutator) ray_env_mutator_callee_arm();
            ray_t* result = NULL;
            if (RAY_UNLIKELY(vary_attrs & RAY_FN_ROWWISE) && argc <= 64) {   /* per row in a query (#1594) */
                result = rowwise_apply(RAY_VARY, (void*)(uintptr_t)fn, args, argv_rows, argc);
                if (result) rows = RAY_IS_ERR(result) ? 0 : 1;
            }
            if (!result) result = ray_sig_note(nm, fn(args, argc));
            for (int64_t i = 0; i < argc; i++) ray_release(args[i]);
            if (args != stack_args) ray_free_raw(args);
            ret = result; goto out;
        }
        case RAY_LAMBDA: {
            int64_t argc = n - 1;
            if (argc > 64) { ray_release(head); ret = ray_error("domain", "call: too many args, max 64, got %lld", (long long)argc); goto out; }
            ray_t* args[64];
            int8_t arg_rows[64];
            uint8_t marks[64];
            bool by_if = false;
            bool named = elems[0]->type == -RAY_SYM && !(elems[0]->attrs & ATTR_QUOTED);
            for (int64_t i = 0; i < argc; i++) {
                /* an update's output hands a named helper a literal symbol
                 * as the symbol, as the direct call does (#2517) */
                ray_t* ai = elems[i + 1];
                if (named && ai && ai->type == -RAY_SYM && (ai->attrs & ATTR_QUOTED) &&
                    ray_query_update_named_syms()) {
                    ray_retain(ai);
                    args[i] = ai;
                    arg_rows[i] = 0;
                    marks[i] = 0;
                    continue;
                }
                args[i] = ray_eval(ai);
                arg_rows[i] = g_eval_rows;
                marks[i] = eval_marks();
                by_if |= g_eval_row_if;
                if (!args[i] || RAY_IS_ERR(args[i])) {
                    ray_t* err = (!args[i]) ? ray_error("type", "call: an argument answered no value") : args[i];
                    for (int64_t j = 0; j < i; j++) ray_release(args[j]);
                    ray_release(head);
                    ret = err; goto out;
                }
            }
            bool query = ray_active_query_table() != NULL;
            uint64_t row_args = 0;
            /* The arguments' evaluation says whether they are row data; only
             * an interpreted helper's result needs the syntactic analysis. */
            if (query) for (int64_t i = 0; i < argc; i++) {
                bool r = arg_rows[i] >= 0 ? arg_rows[i] > 0 : ray_query_expr_reads_rows(elems[i + 1]);
                if (r) row_args |= UINT64_C(1) << i;
            }
            int8_t result_rows = -1;
            ray_t* result = call_lambda_impl(head, args, argc, query, row_args,
                                             ray_update_row_outer && argc && (row_args || by_if || LAMBDA_CAPROWS(head)) ? marks : NULL,
                                             named, &result_rows);
            row_if = query && g_eval_row_if;
            free_v = query && g_eval_free;
            own = query && g_eval_own;
            rows = result_rows;
            for (int64_t i = 0; i < argc; i++) ray_release(args[i]);
            ray_release(head);
            if (RAY_IS_ERR(result))
                add_eval_error_frame(__VM->nfo, obj);
            ret = result; goto out;
        }
        default: {
            int8_t head_type = head->type;
            ray_release(head);
            if (obj->attrs & RAY_EVAL_LITERAL_FALLBACK) {
                ray_retain(obj);
                ret = obj; goto out;
            }
            ret = head_not_callable_error(head_type); goto out;
        }
    }

out:
    if (RAY_UNLIKELY(cp_frame >= 0)) ray_callprof_exit(cp_frame);
    /* Close the direct-builtin span opened before the dispatch switch.
     * ev_span is non-NULL only when profiling is active and we opened one,
     * so error/atom paths (which never reach the switch) skip this. */
    if (ev_span) {
        ray_prof_span_t* ep = ray_profile_span_end(ev_name);
        if (ep) {
            eval_span_payload(ep, ret);
            /* Noise gate: retract a trivial LEAF span so scalar ops
             * (`(+ 1 2)`, `(count 'x)`) don't flood the log.  A leaf has
             * its START and END adjacent (no child spans appended between);
             * keep it only if it moved bulk data (>1 row) or took real time
             * (≥50µs).  Ops with nested children are always kept — they
             * carry the tree structure. */
            if (ev_idx >= 0 && (int64_t)g_ray_profile.n == ev_idx + 2) {
                ray_prof_span_t* sp = &g_ray_profile.spans[ev_idx];
                int64_t dur_ns = ep->ts - sp->ts;
                if (ep->rows_out <= 1 && dur_ns < 50000)
                    g_ray_profile.n = (uint32_t)ev_idx;   /* drop START+END */
            }
        }
    }
    g_eval_row_if = row_if;
    g_eval_free = free_v;
    g_eval_own = own;
    g_eval_rows = rows;
    __VM->eval_depth--;
    /* End-of-top-level-expression cleanup hook. Every path that
     * entered ray_eval — REPL, IPC, ray_eval_str, file mode — exits
     * through here; firing ray_progress_end exactly when the depth
     * returns to 0 guarantees the progress bar is cleared no matter
     * which builtin drove the update (including ray_group_indices_fn etc.
     * that bypass ray_execute). */
    if (__VM->eval_depth == 0) {
        /* Release pins before a final progress callback can start more work,
         * and before a caller is allowed to destroy its runtime. */
        affine_sum_cache_clear();
        tw_cache_clear();
        /* a pool worker's own VM (pmap, #1248) ends no progress: the bar
         * is the dispatching thread's */
        if (!ray_pool_on_worker()) ray_progress_end();
    }
    return ret;
}

ray_t* ray_eval_str(const char* source) {
    return ray_eval_str_source(source, NULL);
}

ray_t* ray_eval_str_source(const char* source, ray_t** source_out) {
    if (source_out) *source_out = NULL;
    ray_clear_error_trace();
    ray_raise_clear();
    ray_t* nfo = ray_nfo_create(RAY_NFO_REPL_NAME, strlen(RAY_NFO_REPL_NAME), source, strlen(source));
    if (source_out && nfo && NFO_SOURCE(nfo) && !RAY_IS_ERR(NFO_SOURCE(nfo))) {
        *source_out = NFO_SOURCE(nfo);
        ray_retain(*source_out);
    }
    ray_t* parsed = ray_parse_with_nfo(source, nfo);
    if (RAY_IS_ERR(parsed)) { ray_release(nfo); return parsed; }

    ray_t* prev_nfo = __VM->nfo;
    __VM->nfo = nfo;
    ray_t* result = ray_eval(parsed);
    __VM->nfo = prev_nfo;

    ray_release(parsed);
    ray_release(nfo);
    ray_eval_request_end();   /* the request's literals are gone with its text */
    /* ray_eval_str is the public top-level boundary — materialise any lazy
     * chain before returning to callers who expect a concrete value. */
    if (ray_is_lazy(result))
        result = ray_lazy_materialize(result);
    return result;
}
