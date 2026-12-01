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

#include "core/pool.h"
extern _Atomic(uint64_t) g_pool_windows;
extern _Atomic(int32_t) g_pool_windows_armed;
#include "core/platform.h"   /* RAY_CPU_RELAX */
#include "core/qstats.h"     /* per-worker query-stats slab */
#include "mem/cow.h"
#include "mem/heap.h"
#include "mem/sys.h"
#ifdef DEBUG
#include "rayforce.h"       /* ray_request_interrupt: the cancel-at test hook */
#endif
#include "ops/ops.h"        /* ray_cancel_dispatch, ray_pool_on_worker */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <sched.h>

uint32_t ray_pool_default_total(void) {
    uint32_t n = ray_cpu_set_count();
    int64_t q = ray_os_cgroup_cpu_quota();   /* millicpus, 0 = none */
    if (q > 0 && (q + 999) / 1000 < (int64_t)n) n = (uint32_t)((q + 999) / 1000);
    return n > 0 ? n : 1;
}

/* Spawned workers of a default pool.  The RAYFORCE_CORES env var overrides
 * the size — the test harness sets it (see the Makefile `test` target) so
 * neither the in-process runtime nor the server children it spawns via
 * .sys.exec each create a thread per CPU on a many-core box.  An explicit
 * positive -c uses ray_pool_init_total() with exact sizing and bypasses
 * this entirely.  Otherwise every CPU the process may run on (its affinity
 * mask: every online CPU unless taskset or a cpuset narrowed it), or fewer
 * under a cgroup CPU quota; individual operations may bound their task
 * count to their workload or memory budget. */
static uint32_t pool_default_workers(void) {
    const char* env = getenv("RAYFORCE_CORES");
    if (env && *env) {
        long v = strtol(env, NULL, 10);
        return (v > 0) ? (uint32_t)v : 0;
    }
    uint32_t ncpu = ray_pool_default_total();
    return (ncpu > 1) ? ncpu - 1 : 0;
}

/* Per-worker query-statistics slab (see core/qstats.h).  Zero-initialised;
 * disabled (mode == 0) until a profiling/progress consumer turns it on. */
ray_qstats_t g_qstats;

/* Task granularity: RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS elements per task */
#define TASK_GRAIN  ((int64_t)RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS)
/* Workers that keep a slot per morsel (the if split's counts) rely on task
 * ranges starting on morsel boundaries. */
_Static_assert(TASK_GRAIN % RAY_MORSEL_ELEMS == 0, "TASK_GRAIN is a whole number of morsels");

/* Maximum ring capacity (power of 2) — mirrors RAY_POOL_MAX_TASKS in pool.h */
#define MAX_RING_CAP  RAY_POOL_MAX_TASKS

/* --------------------------------------------------------------------------
 * Worker thread entry
 * -------------------------------------------------------------------------- */

typedef struct {
    ray_pool_t* pool;
    uint32_t   worker_id;   /* 1-based (0 = main thread) */
} worker_ctx_t;

/* Claim the next ticket in the current window via a bounded CAS.  Returns true
 * and sets *out_idx when a ticket in [.., task_limit) was claimed; false when
 * the window is exhausted.  The CAS never advances task_claim past task_limit,
 * so the cursor stays EXACT across dispatches (no fetch_add overshoot) — this
 * is what lets the next dispatch carve its window off the high-water mark
 * without a reset, closing the cross-dispatch claim race.  The acquire on
 * task_limit pairs with the publishing store-release so a claimer that sees
 * the new window also sees the freshly-filled ring slots and `pending`. */
static inline bool pool_claim(ray_pool_t* pool, uint64_t* out_idx) {
    uint64_t cur = atomic_load_explicit(&pool->task_claim, memory_order_relaxed);
    for (;;) {
        uint64_t lim = atomic_load_explicit(&pool->task_limit, memory_order_acquire);
        if (cur >= lim) return false;
        if (atomic_compare_exchange_weak_explicit(&pool->task_claim, &cur, cur + 1,
                memory_order_acq_rel, memory_order_relaxed)) {
            *out_idx = cur;
            return true;
        }
        /* CAS failed: `cur` now holds the current value — retry. */
    }
}

/* --------------------------------------------------------------------------
 * Range + steal claiming (pool->steal, RAY_POOL_STEAL=1 — the default)
 *
 * The dispatcher splits every window [base, base+n) into W contiguous ticket
 * ranges, one per worker (main is worker 0), and stores each as a head:tail
 * word in slots[w].range (see ray_pool_slot_t for the encoding and why the
 * halves are absolute tickets).  Owner and thieves agree through that one
 * word only:
 *
 *   owner  CAS (h, t) -> (h+1, t)        claims ticket h, keeps running in order
 *   thief  CAS (h, t) -> (h, t-k)        takes [t-k, t), k = ceil((t-h)/2) >= 1
 *
 * Both compare the whole pair, so when owner and thief race on the last
 * ticket exactly one CAS lands and the other sees an empty range.  Half-
 * at-least-one guarantees a range nobody runs — a worker that was not woken
 * (only n-1 helpers are signalled), is still starting, or is simply slow —
 * is drained entirely by thieves.
 *
 * The word is stored without a CAS in two places only, both when it is
 * provably empty and uncontended: by the dispatcher at window open (pending
 * == 0 means every range is head == tail, and a thief never CASes an empty
 * word), and by a thief installing the chunk it has just cut into its own
 * slot (nobody but the owner adds to an owner's word).  Those two can race
 * with each other: a worker still scanning for victims when the next window
 * opens may cut a chunk before the dispatcher has reached ITS slot, and the
 * dispatcher's share store would then overwrite the installed chunk — or
 * the install would overwrite the share.  win_state closes it: it is odd
 * from before the first range store until after the last one; a thief that
 * reads it odd after its cut runs the chunk privately (no install), and a
 * thief that reads it even has, by that acquire, seen its own share land.
 * A chunk pins its window (pending > 0), so the parity it reads can only be
 * that of the window the chunk came from.
 *
 * Publish order: ring fill, pending, range words (release each), then the
 * even win_state.  A claim CAS acquires the word, so whoever runs a ticket
 * — however late it woke — sees the ring slots and pending of that window.
 * Nothing is ever reset, so the cross-dispatch reset race of pool_claim's
 * predecessor cannot reappear here either.
 * -------------------------------------------------------------------------- */

#define RANGE_PACK(h, t)  (((uint64_t)(uint32_t)(t) << 32) | (uint32_t)(h))
#define RANGE_HEAD(w)     ((uint32_t)(w))
#define RANGE_TAIL(w)     ((uint32_t)((w) >> 32))

/* Run one claimed ticket (or skip it when cancelled) and retire it. */
static inline void pool_exec(ray_pool_t* pool, uint32_t worker_id, uint32_t ticket) {
    if (RAY_UNLIKELY(atomic_load_explicit(&pool->cancelled, memory_order_relaxed))) {
        atomic_fetch_sub_explicit(&pool->pending, 1, memory_order_acq_rel);
        return;
    }
    ray_pool_task_t* t = &pool->tasks[ticket & (pool->task_cap - 1)];
    int64_t _qs_t0; uint32_t _qs_m = ray_qstats_task_begin(&_qs_t0);
#ifdef DEBUG
    ray_test_in_pool_task++;
#endif
    t->fn(t->ctx, worker_id, t->start, t->end);
#ifdef DEBUG
    ray_test_in_pool_task--;
#endif
    ray_qstats_task_end(_qs_m, worker_id, t->end - t->start, _qs_t0);
    atomic_fetch_sub_explicit(&pool->pending, 1, memory_order_acq_rel);
}

/* Owner claim: the head of own range, in order.  False when it is empty. */
static inline bool pool_range_take(ray_pool_slot_t* s, uint32_t* out) {
    uint64_t cur = atomic_load_explicit(&s->range, memory_order_acquire);
    for (;;) {
        uint32_t h = RANGE_HEAD(cur), t = RANGE_TAIL(cur);
        if (h == t) return false;
        if (atomic_compare_exchange_weak_explicit(&s->range, &cur, RANGE_PACK(h + 1, t),
                memory_order_acq_rel, memory_order_acquire)) {
            *out = h;
            return true;
        }
        /* CAS failed: a thief cut the tail — `cur` is current, retry. */
    }
}

/* Victim order hook: the k-th victim (k in [1, W)) of worker w.  Plain
 * round-robin from w+1 for now; a NUMA-aware order (same-node workers
 * first, then the rest) plugs in here without touching the protocol. */
static inline uint32_t pool_victim(const ray_pool_t* pool, uint32_t w, uint32_t k) {
    uint32_t W = ray_pool_total_workers(pool);
    uint32_t v = w + k;
    return v >= W ? v - W : v;
}

/* Cut the upper half (at least one ticket) off the first non-empty victim
 * range in victim order.  Two passes: a chunk that is between its cut and
 * its install is invisible for a moment, and a worker that goes to sleep on
 * that moment would leave the thief alone with it. */
static bool pool_steal(ray_pool_t* pool, uint32_t w, uint32_t* c0, uint32_t* c1) {
    uint32_t W = ray_pool_total_workers(pool);
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t k = 1; k < W; k++) {
            ray_pool_slot_t* v = &pool->slots[pool_victim(pool, w, k)];
            uint64_t cur = atomic_load_explicit(&v->range, memory_order_relaxed);
            for (;;) {
                uint32_t h = RANGE_HEAD(cur), t = RANGE_TAIL(cur);
                uint32_t rem = t - h;
                if (rem == 0) break;
                uint32_t take = (rem + 1) >> 1;
                if (atomic_compare_exchange_weak_explicit(&v->range, &cur,
                        RANGE_PACK(h, t - take), memory_order_acq_rel,
                        memory_order_relaxed)) {
                    *c0 = t - take;
                    *c1 = t;
                    return true;
                }
            }
        }
        RAY_CPU_RELAX();
    }
    return false;
}

/* Drain own range, then steal until a full victim scan finds nothing.
 * `prog` is the main thread's progress pump (false on workers).  Tickets
 * are attributed when they run: those inside the chunk last installed here
 * (or run privately) count as stolen, the rest came with the share — so
 * own + stolen over all slots is exactly the tickets executed. */
/* --------------------------------------------------------------------------
 * Scan read-ahead
 *
 * A mapped column is read on first touch, one page fault at a time per
 * worker (plus the kernel's own read-ahead), so a scan over storage with a
 * high per-request latency runs at a couple of requests in flight per
 * worker whatever the storage could serve in parallel.  A query registers
 * the mapped columns it reads (ray_pool_scan_set); while one of its
 * dispatches runs, each thread keeps the next `scan_bytes` of every
 * registered column, from the row it is at, requested (MADV_WILLNEED,
 * window by window), topping the request up once half of it is used.  A
 * window stops where the thread's own run of rows does: the rows past it
 * are another thread's to ask for, and asking twice costs on fast storage.
 *
 * The row comes from the ticket for a dispatch over exactly the registered
 * rows (ticket base+i holds rows [i*grain, (i+1)*grain)), and from the task
 * itself (ray_pool_scan_at) for dispatch_n tasks that walk a row range, or
 * (ray_pool_scan_col_at) for tasks that know the one column they read.
 * Rows of zone chunks the query's filter rules out (scan->gate) are never
 * requested.  RAY_SCAN_PREFETCH sets the window in KiB (default 4096, 0
 * turns read-ahead off); it is read when the pool is created.
 * -------------------------------------------------------------------------- */
static RAY_TLS const ray_pool_scan_t* t_scan;

/* Dispatch generations, process-wide: a pool made again after
 * ray_pool_destroy (which zeroes it) must not meet per-thread state left
 * by a dispatch of the old one under the same number. */
static _Atomic(uint64_t) pool_scan_gens;

/* Where residency cannot be queried (ray_vm_resident is always false) the
 * probe below would never see a column read: there every column counts as
 * read, as before the probe. */
#if defined(RAY_OS_WINDOWS)
#define POOL_SCAN_PROBED 0
#else
#define POOL_SCAN_PROBED 1
#endif

/* What this thread has requested for the current dispatch: rows
 * [lo[c], hi[c]) of column c.  Stale (gen differs) at a new dispatch.
 *
 * A dispatch reads only some of the registered columns (a filter its
 * predicate's, a counting pass its keys).  Requesting the others too
 * interleaves streams the dispatch does not need, which a spinning disk pays
 * for in seeks.  So a column is requested only once the dispatch is seen to
 * read it: its page in the middle of the rows this thread went through since
 * its previous call is in the page cache (`active`).  A column the dispatch
 * does not read, or reads only sparsely, stays out of the page cache there. */
typedef struct {
    uint64_t gen;
    uint32_t active;   /* columns this dispatch reads, by bit */
    int64_t  last;     /* row of the previous call in this dispatch; -1 none */
    uint8_t  miss[RAY_POOL_SCAN_MAX];   /* probes that found column c not read */
    int64_t  lo[RAY_POOL_SCAN_MAX];
    int64_t  hi[RAY_POOL_SCAN_MAX];
} pool_scan_tls_t;
static RAY_TLS pool_scan_tls_t t_pf;

const ray_pool_scan_t* ray_pool_scan_set(const ray_pool_scan_t* scan) {
    const ray_pool_scan_t* prev = t_scan;
    t_scan = scan;
    return prev;
}

const ray_pool_scan_t* ray_pool_scan_get(void) { return t_scan; }

/* Requested so far (all pools), for the RAY_POOL_TRACE summary. */
static _Atomic(uint64_t) pool_scan_req_bytes, pool_scan_req_ranges;

static void pool_scan_willneed(const ray_pool_scan_t* s, uint32_t c, int64_t a, int64_t b) {
    size_t bytes = (size_t)(b - a) * s->esz[c];
    void* p = (void*)(s->base[c] + (size_t)a * s->esz[c]);
    /* Rows an earlier dispatch of the query requested are in the page cache
     * already (or on their way in): asking again only walks those pages. */
    if (ray_vm_resident(p, bytes)) return;
    ray_vm_advise_willneed(p, bytes);
    atomic_fetch_add_explicit(&pool_scan_req_bytes, bytes, memory_order_relaxed);
    atomic_fetch_add_explicit(&pool_scan_req_ranges, 1, memory_order_relaxed);
}

/* Request rows [a, b) of column c, skipping the chunks the gate rules out. */
static void pool_scan_request(const ray_pool_scan_t* s, uint32_t c, int64_t a, int64_t b) {
    if (!s->gate) { pool_scan_willneed(s, c, a, b); return; }
    uint8_t lg = s->gate_log2;
    int64_t run = -1;
    for (int64_t ch = a >> lg; (ch << lg) < b; ch++) {
        int64_t c0 = ch << lg;
        if (c0 < a) c0 = a;
        if ((s->gate[ch >> 6] >> (ch & 63)) & 1) {
            if (run < 0) run = c0;
        } else if (run >= 0) {
            pool_scan_willneed(s, c, run, c0);
            run = -1;
        }
    }
    if (run >= 0) pool_scan_willneed(s, c, run, b);
}

/* This thread is about to read row r and goes on towards `end`.  `reads`:
 * the columns the caller says it reads, by bit (0 when it does not say, and
 * the probe finds them). */
static void pool_scan_ahead(ray_pool_t* pool, int64_t r, int64_t end, uint32_t reads) {
    const ray_pool_scan_t* s = pool->scan;
    if (end > s->rows) end = s->rows;
    if (r < 0 || r >= end) return;
    pool_scan_tls_t* t = &t_pf;
    if (t->gen != pool->scan_gen) {
        t->gen = pool->scan_gen;
        t->active = POOL_SCAN_PROBED ? 0 : UINT32_MAX;
        t->last = -1;
        memset(t->miss, 0, sizeof(t->miss));
        for (uint32_t c = 0; c < s->n; c++) t->lo[c] = t->hi[c] = r;
    }
    /* Rows the filter's zones rule out are skipped by the pass: nothing to
     * learn or request there, and the run starts again past them. */
    if (s->gate) {
        int64_t ch = r >> s->gate_log2;
        if (!((s->gate[ch >> 6] >> (ch & 63)) & 1)) { t->last = -1; return; }
    }
    /* Which columns were read over the rows behind this one; the rows a
     * column had resident when registered tell nothing (scan->warm).  A
     * column found unread a few times is one this pass reads sparsely or
     * not at all: this thread stops probing it for the rest of the
     * dispatch.  A caller that names its columns needs no probe, from its
     * first call. */
    if (reads) {
        t->active |= reads;
    } else if (t->last >= 0 && t->last != r) {
        int64_t mid = (t->last < r ? t->last + r : r + t->last) / 2;
        for (uint32_t c = 0; c < s->n && c < 32; c++) {
            if ((t->active >> c & 1) || t->miss[c] >= 4 || mid < s->warm[c]) continue;
            if (ray_vm_resident(s->base[c] + (size_t)mid * s->esz[c], 1))
                t->active |= UINT32_C(1) << c;
            else
                t->miss[c]++;
        }
    }
    t->last = r;
    for (uint32_t c = 0; c < s->n; c++) {
        if (c >= 32 || !(t->active >> c & 1)) continue;
        /* A jump outside what was requested starts a new run. */
        if (r < t->lo[c] || r > t->hi[c]) t->lo[c] = t->hi[c] = r;
        int64_t win = (int64_t)(pool->scan_bytes / s->esz[c]);
        if (win < 1) win = 1;
        if (t->hi[c] - r > win / 2) continue;
        int64_t want = end - r > win ? r + win : end;
        if (want <= t->hi[c]) continue;
        pool_scan_request(s, c, t->hi[c], want);
        t->hi[c] = want;
    }
}

/* Ticket tk is next, and this thread's run of tickets goes on to `until`
 * (to the tail of own range `s` when given): past it are other threads'
 * rows, which they ask for themselves. */
static inline void pool_scan_ticket(ray_pool_t* pool, uint32_t tk, uint32_t until,
                                    ray_pool_slot_t* s) {
    if (!pool->scan_auto) return;
    if (s) until = RANGE_TAIL(atomic_load_explicit(&s->range, memory_order_relaxed));
    uint32_t base = (uint32_t)pool->scan_base;
    pool_scan_ahead(pool, (int64_t)(uint32_t)(tk - base) * pool->scan_grain,
                    (int64_t)(uint32_t)(until - base) * pool->scan_grain, 0);
}

/* Core sharing (the shared worker set, see "Core sharing" below).  `rebal`
 * is set while an open window is below its share or the busy threads
 * outnumber the cores; `share` is cores / requests running.  A worker of a
 * window above its share then asks, between two tickets, whether it is to
 * leave (ws_preempt).  One relaxed load per ticket otherwise, and nothing
 * on a pool of its own (`virt` clear). */
static struct {
    _Alignas(64) _Atomic(uint32_t) rebal;
    _Atomic(uint32_t) share;
} g_shr;

static bool ws_preempt(ray_pool_t* pool, uint32_t w);

static inline bool ws_leave_now(ray_pool_t* pool, uint32_t w) {
    if (RAY_LIKELY(!pool->virt) || !w) return false;
    if (RAY_LIKELY(!atomic_load_explicit(&g_shr.rebal, memory_order_relaxed))) return false;
    return ws_preempt(pool, w);
}

/* True when worker w left the window for another (or for idle) at a ticket
 * boundary; false once the window had nothing left for it.  A worker
 * leaves only between two tickets of its own range: what is left of the
 * range stays in its slot, where the window's other participants steal it
 * as they do the range of a worker that was never woken.  A chunk run
 * privately (cut while the window was being published) is run to its end
 * first, as nobody else can see it. */
static bool pool_run_steal(ray_pool_t* pool, uint32_t w, bool prog) {
    ray_pool_slot_t* s = &pool->slots[w];
    uint32_t ch0 = 0, ch1 = 0;    /* installed chunk [ch0, ch1), empty at entry */
    for (;;) {
        uint32_t tk;
        for (;;) {
            if (RAY_UNLIKELY(ws_leave_now(pool, w))) return true;
            if (!pool_range_take(s, &tk)) break;
            if ((uint32_t)(tk - ch0) < (uint32_t)(ch1 - ch0)) s->stolen++; else s->own++;
            pool_scan_ticket(pool, tk, 0, s);
            pool_exec(pool, w, tk);
            if (prog) ray_progress_pump();
        }

        uint32_t c0, c1;
        if (!pool_steal(pool, w, &c0, &c1)) return false;
        s->steals++;

        /* Install the chunk as own range so others can halve it in turn —
         * unless the window is still being published (odd win_state: the
         * dispatcher may be about to store this worker's share here) or
         * own range is not empty (that share already landed after the scan
         * started).  win_state is read FIRST: its acquire is what makes a
         * share the dispatcher stored visible to the own-range load, so an
         * even value and an empty word together mean no share is coming.
         * Either way the chunk is run privately, in order, and the loop
         * comes back to own range afterwards. */
        if (!(atomic_load_explicit(&pool->win_state, memory_order_acquire) & 1)) {
            uint64_t mine = atomic_load_explicit(&s->range, memory_order_acquire);
            if (RANGE_HEAD(mine) == RANGE_TAIL(mine)) {
                ch0 = c0; ch1 = c1;
                atomic_store_explicit(&s->range, RANGE_PACK(c0, c1), memory_order_release);
                continue;
            }
        }
        s->stolen += c1 - c0;
        for (; c0 != c1; c0++) {
            pool_scan_ticket(pool, c0, c1, NULL);
            pool_exec(pool, w, c0);
            if (prog) ray_progress_pump();
        }
    }
}

/* Split tickets [base, base+n) into W contiguous ranges — the first n % W
 * workers take one ticket more — and publish them.  Caller has filled the
 * ring and stored `pending`; see the ordering note above. */
static void pool_publish_ranges(ray_pool_t* pool, uint64_t base, uint32_t n) {
    uint32_t W = ray_pool_total_workers(pool);
    uint32_t q = n / W, r = n % W;
    atomic_fetch_add_explicit(&pool->win_state, 1, memory_order_release);   /* odd */
    uint64_t at = base;
    for (uint32_t w = 0; w < W; w++) {
        uint64_t len = q + (w < r ? 1u : 0u);
        atomic_store_explicit(&pool->slots[w].range,
                              RANGE_PACK((uint32_t)at, (uint32_t)(at + len)),
                              memory_order_release);
        at += len;
    }
    atomic_fetch_add_explicit(&pool->win_state, 1, memory_order_release);   /* even */
}

/* Main thread in steal mode: own range, steal, and keep stealing while it
 * waits — a worker that was not woken has its range drained from here, so
 * completion never depends on a signal count.  Progress is pumped as in the
 * cursor path: per ticket, and once per 1024 spins. */
static void pool_main_run_steal(ray_pool_t* pool, bool prog) {
    unsigned spin_count = 0;
    for (;;) {
        pool_run_steal(pool, 0, prog);
        /* Nothing left unclaimed: no worker is to come for this round. */
        if (pool->virt) atomic_store_explicit(&pool->ws_work, false, memory_order_relaxed);
        if (atomic_load_explicit(&pool->pending, memory_order_acquire) == 0) break;
        for (int i = 0; i < 16; i++) {
            RAY_CPU_RELAX();
            if (++spin_count % 1024 == 0) { sched_yield(); if (prog) ray_progress_pump(); }
        }
    }
}

/* RAY_POOL_TRACE: how the tickets split between own ranges and steals. */
static void pool_trace_dump(const ray_pool_t* pool) {
    uint32_t W = ray_pool_total_workers(pool);
    uint64_t own = 0, stolen = 0, steals = 0;
    for (uint32_t w = 0; w < W; w++) {
        own += pool->slots[w].own;
        stolen += pool->slots[w].stolen;
        steals += pool->slots[w].steals;
    }
    fprintf(stderr, "pool: steal=%u workers=%u windows=%llu tickets=%llu own=%llu stolen=%llu steals=%llu\n",
            pool->steal, W,
            (unsigned long long)(atomic_load_explicit(&pool->win_state, memory_order_relaxed) / 2),
            (unsigned long long)(own + stolen), (unsigned long long)own,
            (unsigned long long)stolen, (unsigned long long)steals);
    fprintf(stderr, "pool: scan read-ahead %llu KiB per column, requested %llu MiB in %llu ranges, %llu MiB asked for in all\n",
            (unsigned long long)(pool->scan_bytes >> 10),
            (unsigned long long)(atomic_load_explicit(&pool_scan_req_bytes, memory_order_relaxed) >> 20),
            (unsigned long long)atomic_load_explicit(&pool_scan_req_ranges, memory_order_relaxed),
            (unsigned long long)(ray_vm_willneed_bytes() >> 20));
    for (uint32_t w = 0; w < W; w++) {
        const ray_pool_slot_t* s = &pool->slots[w];
        fprintf(stderr, "pool:  w%-3u own %12llu  stolen %12llu  steals %8llu\n", w,
                (unsigned long long)s->own, (unsigned long long)s->stolen,
                (unsigned long long)s->steals);
    }
}

/* Set on the pool's worker threads: a request's cancel reaches the workers
 * running its dispatch (src/lang/eval.c). */
static RAY_TLS bool t_pool_worker = false;

/* The pool bound to this thread (ray_pool_bind): an executor's own, or the
 * pool a worker belongs to; NULL elsewhere (the singleton then). */
static RAY_TLS ray_pool_t* t_pool = NULL;

/* --------------------------------------------------------------------------
 * Core tokens (parallel read server, see pool.h; the scheduler that hands
 * them out is "Core sharing" below)
 * -------------------------------------------------------------------------- */
static _Atomic(bool)    g_tokens_on;
static _Atomic(int32_t) g_tokens_free;

bool    ray_pool_tokens_on(void)   { return atomic_load_explicit(&g_tokens_on, memory_order_relaxed); }
int32_t ray_pool_tokens_free(void) { return atomic_load(&g_tokens_free); }

ray_pool_t* ray_pool_bind(ray_pool_t* pool) {
    ray_pool_t* prev = t_pool;
    t_pool = pool;
    return prev;
}

bool ray_pool_dispatcher_here(void) { return t_pool && !t_pool_worker; }

/* Pools whose dispatchers evaluate requests, for ray_pool_any_req_cancel:
 * append-only, never freed while the process serves. */
#define POOL_DISPATCHERS_MAX 256
static ray_pool_t* _Atomic g_dispatchers[POOL_DISPATCHERS_MAX];
static _Atomic(int) g_n_dispatchers;

void ray_pool_register_dispatcher(ray_pool_t* pool) {
    pool->owner_heap = ray_tl_heap;
    atomic_store(&pool->owner_state, 1);
    int i = atomic_fetch_add(&g_n_dispatchers, 1);
    if (i < POOL_DISPATCHERS_MAX) atomic_store(&g_dispatchers[i], pool);
}
void ray_pool_dispatcher_busy(ray_pool_t* pool) {
    for (;;) {
        int idle = 0;
        if (atomic_compare_exchange_weak(&pool->owner_state, &idle, 1)) return;
        RAY_CPU_RELAX();   /* another thread works on the heap for a moment */
    }
}
void ray_pool_dispatcher_idle(ray_pool_t* pool) { atomic_store(&pool->owner_state, 0); }

bool ray_pool_any_req_cancel(void) {
    int n = atomic_load(&g_n_dispatchers);
    if (n > POOL_DISPATCHERS_MAX) n = POOL_DISPATCHERS_MAX;
    for (int i = 0; i < n; i++) {
        ray_pool_t* p = atomic_load(&g_dispatchers[i]);
        if (p && atomic_load(&p->req_cancel)) return true;
    }
    return false;
}
bool ray_pool_req_cancelled_here(void) {
    ray_pool_t* p = t_pool;
    return p && atomic_load_explicit(&p->req_cancel, memory_order_acquire) != 0;
}
bool ray_pool_req_cancelled(ray_pool_t* pool) {
    return pool && atomic_load_explicit(&pool->req_cancel, memory_order_acquire) != 0;
}
bool ray_pool_on_worker(void) { return t_pool_worker; }

/* Windows that woke at least one worker, counted only while a pmap probe
 * is timing its first calls (armed, #1248): pmap asks whether those calls
 * used the pool themselves.  Other dispatches pay a plain load. */
_Atomic(uint64_t) g_pool_windows;
_Atomic(int32_t) g_pool_windows_armed;
uint64_t ray_pool_windows(void) { return atomic_load_explicit(&g_pool_windows, memory_order_relaxed); }
void ray_pool_windows_arm(bool on) {
    atomic_fetch_add_explicit(&g_pool_windows_armed, on ? 1 : -1, memory_order_relaxed);
}

/* Claim and execute tasks of the window until it is drained (the shared
 * cursor, RAY_POOL_STEAL=0).  True when the worker left the window between
 * two tasks (core sharing, see pool_run_steal), false once it was drained. */
static bool pool_cursor_run(ray_pool_t* pool, uint32_t worker_id) {
    uint64_t idx;
    for (;;) {
        if (RAY_UNLIKELY(ws_leave_now(pool, worker_id))) return true;
        if (!pool_claim(pool, &idx)) return false;
        /* Skip execution if query was cancelled */
        if (RAY_UNLIKELY(atomic_load_explicit(&pool->cancelled,
                                              memory_order_relaxed))) {
            atomic_fetch_sub_explicit(&pool->pending, 1,
                                      memory_order_acq_rel);
            continue;
        }

        ray_pool_task_t* t = &pool->tasks[idx & (pool->task_cap - 1)];
        int64_t _qs_t0; uint32_t _qs_m = ray_qstats_task_begin(&_qs_t0);
        t->fn(t->ctx, worker_id, t->start, t->end);
        ray_qstats_task_end(_qs_m, worker_id, t->end - t->start, _qs_t0);

        atomic_fetch_sub_explicit(&pool->pending, 1,
                                  memory_order_acq_rel);
    }
}

/* --------------------------------------------------------------------------
 * The shared worker set (parallel read server, see pool.h)
 *
 * One set of n worker threads serves every dispatching thread.  Each such
 * thread dispatches on a pool of its own that has no threads (`virt`): the
 * pool is only the window state -- ring, ranges, pending, cancel flag --
 * and its W = n + 1 slots, so worker ids (1..n, the dispatcher 0) index the
 * per-worker arrays of a window exactly as on a pool of its own.  A worker
 * serves one window at a time.  It is IDLE, BUSY (serving a window: `win`,
 * woken on its own semaphore) or MAINT (heap maintenance has taken it, see
 * ws_claim).  A busy worker holds a core token.  The ranges of the workers
 * a window does not have are drained by its participants, as for any
 * unsignalled worker.
 *
 * Core sharing.  Which window a worker serves follows from counts alone,
 * nothing timed:
 *
 *   share  S = max(1, cores / requests running): a request's fair part of
 *          the machine, its own thread one of them.
 *   parts  a window's participants: its dispatcher and the workers serving
 *          it (1 + ws_nw).
 *   wants  an open window whose round may have unclaimed tickets (ws_work)
 *          and fewer parts than it can use (ws_cap = min(tasks, W)).
 *   below  a window that wants, with fewer parts than min(S, ws_cap).
 *
 *   1. A free token goes to an IDLE worker for the window that wants with
 *      the fewest parts (sch_fill): when a window opens, when a request
 *      ends, when a worker goes IDLE and when maintenance gives one back.
 *   2. A worker whose window has nothing left for it moves straight to the
 *      window that wants with the fewest parts, its token with it; when
 *      none wants, it goes IDLE and gives the token back (ws_after).
 *   3. While some window is below its share, a worker of a window with
 *      more than S parts leaves it between two tickets for the window most
 *      below (ws_preempt).  Only a window above its share gives and only
 *      one below it takes, so no worker goes back and forth between two.
 *   4. While the busy threads outnumber the cores (a request started with
 *      every token out: free < 0), a worker of a window above its share
 *      goes IDLE at its next ticket and gives its token back.
 *
 * So no core idles while an open window has a ticket nobody claimed (1, 2),
 * a window that opens while the others hold every worker reaches its share
 * at the next ticket boundary of theirs (3), and one request alone has
 * every core.  The decisions run under one lock, held for a walk of the
 * open windows and at most one pass over the workers, never across a
 * wakeup: a worker assigned under it is flagged (`kick`), and whoever
 * flagged it signals it once the lock is released (ws_signal).
 *
 * A worker leaving a window between two tickets holds nothing of it: what
 * is left of its range stays in its slot for the other participants to
 * steal (pool_run_steal), t_pool is rebound to the window it joins (its
 * cancel flags, its worker arrays under the same id), and its heap's
 * foreign list is drained and its empty pools handed back as when it goes
 * IDLE.  The tasks it runs next are the other request's, inside that
 * request's evaluation (and reclamation section) as any of its tasks.  A
 * window's descriptor is not freed while a worker may still be in it
 * (ray_pool_free waits ws_nw out).
 * -------------------------------------------------------------------------- */
enum { WS_IDLE = 0, WS_BUSY = 1, WS_MAINT = 2 };
typedef struct {
    _Alignas(64) _Atomic(int) state;
    _Atomic(ray_pool_t*) win;
    _Atomic(void*)       heap;
    _Atomic(bool)        kick;    /* assigned under the lock, not yet signalled */
    uint64_t             round;   /* the round of `win` it joined (the lock's) */
    ray_sem_t            sem;
} ws_worker_t;

static struct {
    _Atomic(bool)  on;
    uint32_t       n;
    ray_thread_t*  threads;
    ws_worker_t*   w;          /* [n]: worker id i + 1 */
    void*          w_raw;
    _Atomic(bool)  shutdown;
    ray_sem_t      started;
} g_ws;

static inline bool ws_on(void) { return atomic_load_explicit(&g_ws.on, memory_order_relaxed); }

/* Rule 3 moves so far (ray_pool_shared_moves). */
static _Atomic(uint64_t) g_ws_moves;
uint64_t ray_pool_shared_moves(void) { return atomic_load_explicit(&g_ws_moves, memory_order_relaxed); }

/* The scheduler: its lock and what only the lock's holder touches, but
 * `want` (open windows that want a part more), which a worker going IDLE
 * reads to know whether anything could use it. */
static struct {
    atomic_flag        lock;
    ray_pool_t*        open;      /* open windows, linked by ws_link */
    int32_t            total;     /* cores */
    int32_t            held;      /* requests running */
    _Atomic(uint32_t)  want;
} g_sch = { .lock = ATOMIC_FLAG_INIT };

static inline void sch_lock(void) {
    while (atomic_flag_test_and_set_explicit(&g_sch.lock, memory_order_acquire)) RAY_CPU_RELAX();
}
static inline void sch_unlock(void) { atomic_flag_clear_explicit(&g_sch.lock, memory_order_release); }

static inline uint32_t ws_parts(const ray_pool_t* p) {
    return 1 + atomic_load_explicit(&p->ws_nw, memory_order_relaxed);
}
static inline uint32_t sch_share(void) { return atomic_load_explicit(&g_shr.share, memory_order_relaxed); }

/* The parts a window can take: min(S, cap) for `below`, else cap. */
static inline uint32_t ws_limit(const ray_pool_t* p, uint32_t S, bool below) {
    return below && S < p->ws_cap ? S : p->ws_cap;
}

/* The open window that wants a part more with the fewest parts, among
 * those below their share with `below`; NULL when none.  Under the lock. */
static ray_pool_t* sch_pick(bool below) {
    uint32_t S = sch_share();
    ray_pool_t* best = NULL;
    uint32_t bp = 0;
    for (ray_pool_t* p = g_sch.open; p; p = p->ws_link) {
        if (!atomic_load_explicit(&p->ws_work, memory_order_relaxed)) continue;
        uint32_t parts = ws_parts(p);
        if (parts >= ws_limit(p, S, below)) continue;
        if (!best || parts < bp) { best = p; bp = parts; }
    }
    return best;
}

/* The share, the windows that want, and whether workers are to look at
 * their window between tickets (rules 3, 4), from the counts as they are.
 * Under the lock, after every change of them; stores only what changed:
 * workers read `rebal` per ticket. */
static void sch_update(void) {
    int32_t r = g_sch.held > 0 ? g_sch.held : 1;
    uint32_t S = (uint32_t)(g_sch.total / r);
    if (S < 1) S = 1;
    if (sch_share() != S) atomic_store(&g_shr.share, S);
    uint32_t want = 0;
    bool below = false;
    for (ray_pool_t* p = g_sch.open; p; p = p->ws_link) {
        if (!atomic_load_explicit(&p->ws_work, memory_order_relaxed)) continue;
        uint32_t parts = ws_parts(p);
        if (parts < ws_limit(p, S, false)) want++;
        if (parts < ws_limit(p, S, true)) below = true;
    }
    if (atomic_load(&g_sch.want) != want) atomic_store(&g_sch.want, want);
    uint32_t rebal = below || atomic_load(&g_tokens_free) < 0;
    if (atomic_load_explicit(&g_shr.rebal, memory_order_relaxed) != rebal)
        atomic_store(&g_shr.rebal, rebal);
}

/* Rule 1: free tokens to IDLE workers, each for the window that wants with
 * the fewest parts at that moment.  Under the lock, the counts updated
 * (sch_update) before: a worker that went IDLE meanwhile reads them in
 * ws_kick, and one of the two sees the other (seq_cst both sides).  The
 * workers are flagged, not signalled (ws_signal, after the lock); *any is
 * set when one was.  Returns how many went to `mine`. */
static uint32_t sch_fill(ray_pool_t* mine, bool* any) {
    uint32_t got = 0, i = 0;
    while (atomic_load(&g_tokens_free) > 0) {
        ray_pool_t* p = sch_pick(false);
        if (!p) break;
        for (; i < g_ws.n; i++) {
            int idle = WS_IDLE;
            if (atomic_compare_exchange_strong(&g_ws.w[i].state, &idle, WS_BUSY)) break;
        }
        if (i == g_ws.n) break;
        ws_worker_t* w = &g_ws.w[i++];
        atomic_store_explicit(&w->win, p, memory_order_release);
        w->round = p->ws_round;
        atomic_fetch_add(&p->ws_nw, 1);
        atomic_fetch_sub(&g_tokens_free, 1);
        atomic_store_explicit(&w->kick, true, memory_order_release);
        *any = true;
        if (p == mine) got++;
    }
    return got;
}

/* Wake the workers flagged under the lock, by this thread or another: each
 * flag is taken once, so each assignment is one signal. */
static void ws_signal(void) {
    for (uint32_t i = 0; i < g_ws.n; i++) {
        ws_worker_t* w = &g_ws.w[i];
        if (atomic_load_explicit(&w->kick, memory_order_relaxed) &&
            atomic_exchange_explicit(&w->kick, false, memory_order_acq_rel))
            ray_sem_signal(&w->sem);
    }
}

/* A worker became IDLE (its windows let it go, or maintenance gave it
 * back): a free token may be waiting for a window that found no IDLE worker
 * a moment ago (rule 1).  The caller's IDLE store comes first. */
static void ws_kick(void) {
    if (atomic_load(&g_tokens_free) <= 0 || atomic_load(&g_sch.want) == 0) return;
    bool any = false;
    sch_lock();
    sch_update();
    sch_fill(NULL, &any);
    sch_update();
    sch_unlock();
    if (any) ws_signal();
}

void ray_pool_tokens_init(int32_t total) {
    sch_lock();
    g_sch.total = total > 0 ? total : 0;
    g_sch.held = 0;
    atomic_store(&g_tokens_free, g_sch.total);
    atomic_store(&g_tokens_on, total > 0);
    sch_update();
    sch_unlock();
}

/* A request starts: one core is its thread's, and the share shrinks. */
void ray_pool_tokens_hold(void) {
    if (!ray_pool_tokens_on()) return;
    sch_lock();
    g_sch.held++;
    atomic_fetch_sub(&g_tokens_free, 1);
    sch_update();
    sch_unlock();
}

/* A request ends: its core goes to a window that wants (rule 1), and the
 * share grows. */
void ray_pool_tokens_unhold(void) {
    if (!ray_pool_tokens_on()) return;
    bool any = false;
    sch_lock();
    g_sch.held--;
    atomic_fetch_add(&g_tokens_free, 1);
    sch_update();
    if (ws_on()) sch_fill(NULL, &any);
    sch_update();
    sch_unlock();
    if (any) ws_signal();
}

/* The dispatcher of `pool` has published a round of n_tasks tickets: the
 * window is open, and free tokens go out (rule 1, to this window first
 * when it has the fewest parts).  Returns the workers it got. */
static uint32_t ws_open(ray_pool_t* pool, uint32_t n_tasks) {
    uint32_t W = ray_pool_total_workers(pool);
    bool any = false;
    sch_lock();
    pool->ws_round++;
    pool->ws_cap = n_tasks < W ? n_tasks : W;
    atomic_store_explicit(&pool->ws_work, true, memory_order_relaxed);
    if (!pool->ws_open) {
        pool->ws_open = true;
        pool->ws_link = g_sch.open;
        g_sch.open = pool;
    }
    sch_update();
    uint32_t got = sch_fill(pool, &any);
    sch_update();
    sch_unlock();
    if (any) ws_signal();
    return got;
}

/* The round has drained: the window takes no one any more.  Workers still
 * in it find nothing and leave by rule 2. */
static void ws_close(ray_pool_t* pool) {
    sch_lock();
    for (ray_pool_t** pp = &g_sch.open; *pp; pp = &(*pp)->ws_link)
        if (*pp == pool) { *pp = pool->ws_link; break; }
    pool->ws_link = NULL;
    pool->ws_open = false;
    atomic_store_explicit(&pool->ws_work, false, memory_order_relaxed);
    sch_update();
    sch_unlock();
}

/* Rule 2: worker `me` found nothing left in `from`.  Returns the window it
 * moves to (`win`), or NULL: it is out of every window and its token is
 * back (it goes IDLE next).  Its last touch of `from` is here, under the
 * lock. */
static ray_pool_t* ws_after(ws_worker_t* me, ray_pool_t* from) {
    sch_lock();
    atomic_fetch_sub(&from->ws_nw, 1);
    /* Only the round it joined: a newer one it never looked at may have
     * tickets nobody claimed. */
    if (from->ws_round == me->round)
        atomic_store_explicit(&from->ws_work, false, memory_order_relaxed);
    sch_update();
    ray_pool_t* to = atomic_load(&g_tokens_free) >= 0 ? sch_pick(false) : NULL;
    if (to) {
        atomic_fetch_add(&to->ws_nw, 1);
        me->round = to->ws_round;
    } else {
        atomic_fetch_add(&g_tokens_free, 1);
    }
    atomic_store_explicit(&me->win, to, memory_order_relaxed);
    sch_update();
    sch_unlock();
    return to;
}

/* Rules 3 and 4, between two tickets of worker w in `pool` while `rebal`
 * is set: leave a window above its share for the window most below its
 * own, or for IDLE while the busy threads outnumber the cores.  True when
 * it left (`win` is where to, NULL for IDLE, the token then back); the
 * caller touches nothing of `pool` after that. */
static bool ws_preempt(ray_pool_t* pool, uint32_t w) {
    if (ws_parts(pool) <= sch_share()) return false;
    ws_worker_t* me = &g_ws.w[w - 1];
    bool left = false;
    sch_lock();
    if (ws_parts(pool) > sch_share()) {
        ray_pool_t* to = NULL;
        if (atomic_load(&g_tokens_free) < 0 || (to = sch_pick(true)) != NULL) {
            atomic_fetch_sub(&pool->ws_nw, 1);
            if (to) {
                atomic_fetch_add(&to->ws_nw, 1);
                me->round = to->ws_round;
                atomic_fetch_add_explicit(&g_ws_moves, 1, memory_order_relaxed);
            } else {
                atomic_fetch_add(&g_tokens_free, 1);
            }
            atomic_store_explicit(&me->win, to, memory_order_relaxed);
            sch_update();
            left = true;
        }
    }
    sch_unlock();
    return left;
}

/* Take an IDLE worker for heap maintenance (its heap is then this thread's
 * to work on: the worker touches nothing of it until it is assigned, and
 * no window can assign it meanwhile); ws_release gives it back. */
static inline ray_heap_t* ws_claim(uint32_t i) {
    int idle = WS_IDLE;
    if (!atomic_compare_exchange_strong(&g_ws.w[i].state, &idle, WS_MAINT)) return NULL;
    ray_heap_t* h = (ray_heap_t*)atomic_load_explicit(&g_ws.w[i].heap, memory_order_acquire);
    if (!h) { atomic_store(&g_ws.w[i].state, WS_IDLE); ws_kick(); }
    return h;
}
static inline void ws_release(uint32_t i) {
    atomic_store(&g_ws.w[i].state, WS_IDLE);
    ws_kick();
}

static void ws_worker_loop(void* arg) {
    uint32_t id = (uint32_t)(uintptr_t)arg;   /* 1-based */
    ws_worker_t* me = &g_ws.w[id - 1];
    t_pool_worker = true;
    ray_tl_dispatch = true;
    ray_heap_init();
    ray_rc_sync = true;
    atomic_store_explicit(&me->heap, ray_tl_heap, memory_order_release);
    ray_sem_signal(&g_ws.started);
    for (;;) {
        ray_sem_wait(&me->sem);
        if (atomic_load_explicit(&g_ws.shutdown, memory_order_acquire)) break;
        ray_pool_t* p = atomic_load_explicit(&me->win, memory_order_acquire);
        while (p) {
            t_pool = p;
            /* What other threads freed to this heap meanwhile. */
            ray_heap_flush_foreign();
            bool left = p->steal ? pool_run_steal(p, id, false) : pool_cursor_run(p, id);
            t_pool = NULL;
            ray_heap_flush_foreign();
            /* Past the watermark: this heap's empty pools back, by the one
             * thread that may touch it (the walks of others skip a busy
             * one). */
            ray_heap_give_back_own();
            p = left ? atomic_load_explicit(&me->win, memory_order_relaxed) : ws_after(me, p);
        }
        /* Out of every window, its token back: IDLE, and a token that is
         * free for a window that found no IDLE worker meanwhile comes here
         * (seq_cst store, then the loads in ws_kick). */
        atomic_store(&me->state, WS_IDLE);
        ws_kick();
    }
    atomic_store_explicit(&me->heap, NULL, memory_order_release);
    ray_heap_abandon();
}

static void worker_loop(void* arg) {
    worker_ctx_t wctx = *(worker_ctx_t*)arg;
    t_pool_worker = true;
    ray_tl_dispatch = true;   /* a worker only ever runs inside a dispatch */
    ray_sys_free(arg);

    ray_pool_t* pool = wctx.pool;
    t_pool = pool;

    /* Each worker thread gets its own heap — a fresh one, or one abandoned
     * by an earlier worker (pools and slab caches intact). */
    ray_heap_init();
    ray_rc_sync = true;  /* workers always use atomic refcounting */
    /* Publish the heap for the dispatcher's post-dispatch reclaim (release
     * pairs with its acquire: the heap is fully initialised when seen). */
    atomic_store_explicit(&pool->worker_heaps[wctx.worker_id - 1], ray_tl_heap,
                          memory_order_release);
    /* started: no getenv of this thread's start runs after this (the
     * creator waits for it, ray_pool_create_impl) */
    ray_sem_signal(&pool->started);

    for (;;) {
        ray_sem_wait(&pool->work_ready);

        if (atomic_load_explicit(&pool->shutdown, memory_order_acquire))
            break;

        if (pool->steal) {
            pool_run_steal(pool, wctx.worker_id, false);
            continue;
        }

        pool_cursor_run(pool, wctx.worker_id);

        /* No ray_heap_gc() here — a worker that neither allocates nor frees
         * between its last pending-- and sem_wait is what lets the
         * dispatcher drain worker foreign lists (ray_heap_reclaim_workers)
         * and the idle decay walk worker heaps once the flag is clear. */
    }

    /* Abandon, do not destroy.  Another thread may still hold — and later
     * free — a block that came out of this heap, and the cross-thread free
     * path resolves the owning heap through the registry without a lock, so
     * a heap that could be unregistered and munmapped underneath that lookup
     * would be a use-after-free.  The heap stays registered with its pools
     * and is adopted by the next worker thread that starts. */
    atomic_store_explicit(&pool->worker_heaps[wctx.worker_id - 1], NULL,
                          memory_order_release);
    ray_heap_abandon();
}

/* End of a parallel region: hand every worker the blocks other threads
 * freed to it since the last dispatch, so the next round reuses them
 * instead of cutting fresh pool space (issue #619).  Workers only — they
 * are parked on the semaphore and touch nothing of their own until the
 * next dispatch; any other registered heap may belong to a live thread.
 * The dispatcher's own list is drained too, on its own thread. */
static void pool_reclaim_worker_heaps(ray_pool_t* pool) {
    if (pool->virt) {
        /* The shared set: only the workers idle now, each taken while its
         * list is drained (another window may be using the others). */
        for (uint32_t i = 0; i < g_ws.n; i++) {
            ray_heap_t* h = ws_claim(i);
            if (!h) continue;
            ray_heap_reclaim_worker(h);
            ws_release(i);
        }
        ray_heap_flush_foreign();
        return;
    }
    for (uint32_t i = 0; i < pool->n_workers; i++) {
        ray_heap_t* h = (ray_heap_t*)atomic_load_explicit(&pool->worker_heaps[i],
                                                          memory_order_acquire);
        if (h) ray_heap_reclaim_worker(h);
    }
    ray_heap_flush_foreign();
}

/* --------------------------------------------------------------------------
 * ray_pool_create
 * -------------------------------------------------------------------------- */

static ray_err_t ray_pool_create_impl(ray_pool_t* pool, uint32_t n_workers,
                                      bool auto_size, bool virt) {
    /* conc-L7: memset zeroes all fields including the `cancelled` atomic,
     * which resets any cancellation state from a prior pool instance. */
    memset(pool, 0, sizeof(*pool));
    /* H3: Re-initialize atomic fields after memset — memset produces a
     * valid zero bit pattern on all supported platforms, but C11 requires
     * atomic_init for well-defined atomic semantics. */
    atomic_init(&pool->shutdown, 0);
    atomic_init(&pool->task_claim, 0);
    atomic_init(&pool->task_limit, 0);
    atomic_init(&pool->pending, 0);
    atomic_init(&pool->cancelled, 0);
    atomic_init(&pool->win_state, 0);
    atomic_init(&pool->req_cancel, 0);
    atomic_init(&pool->owner_state, 0);
    atomic_init(&pool->ws_nw, 0);
    atomic_init(&pool->ws_work, false);

    /* Claiming mode and tracing, read once here so one binary can be A/B'd:
     * RAY_POOL_STEAL=0 keeps the shared cursor, anything else (or unset)
     * selects per-worker ranges with stealing. */
    {
        const char* e = getenv("RAY_POOL_STEAL");
        pool->steal = (e && *e) ? (strtol(e, NULL, 10) != 0) : 1;
        e = getenv("RAY_SCAN_PREFETCH");
        long kib = (e && *e) ? strtol(e, NULL, 10) : 4096;
        pool->scan_bytes = kib > 0 ? (size_t)(kib > (1L << 20) ? (1L << 20) : kib) << 10 : 0;
        e = getenv("RAY_POOL_TRACE");
        pool->trace = (e && *e && strtol(e, NULL, 10) != 0);
    }

    if (auto_size) {
        n_workers = pool_default_workers();
    }
    /* A window of the shared worker set: its slots for every worker of the
     * set, no threads of its own. */
    if (virt) n_workers = g_ws.n;
    pool->virt = virt;

    pool->n_workers = n_workers;
    atomic_store_explicit(&pool->shutdown, 0, memory_order_relaxed);

    /* Allocate task ring */
    _Static_assert(RAY_POOL_INIT_TASKS <= RAY_POOL_MAX_TASKS,
                   "initial ring capacity must fit the ring ceiling");
    pool->task_cap = RAY_POOL_INIT_TASKS;
    if (pool->task_cap < MAX_RING_CAP) {
        /* Will grow if needed in dispatch */
    }
    pool->tasks = (ray_pool_task_t*)ray_sys_alloc(pool->task_cap * sizeof(ray_pool_task_t));
    if (!pool->tasks) return RAY_ERR_OOM;

    /* One claim slot per worker, main included, each on its own cache line
     * (ray_sys_alloc only guarantees its header alignment, hence the manual
     * round-up).  Allocated in both modes so the trace and tests can read
     * the counters regardless of the switch. */
    {
        size_t W = (size_t)n_workers + 1;
        pool->slots_raw = ray_sys_alloc(W * sizeof(ray_pool_slot_t) + 64);
        if (!pool->slots_raw) {
            ray_sys_free(pool->tasks);
            return RAY_ERR_OOM;
        }
        pool->slots = (ray_pool_slot_t*)(((uintptr_t)pool->slots_raw + 63) & ~(uintptr_t)63);
        for (size_t w = 0; w < W; w++) {
            atomic_init(&pool->slots[w].range, 0);
            pool->slots[w].own = pool->slots[w].stolen = pool->slots[w].steals = 0;
        }
    }

    atomic_store_explicit(&pool->task_claim, 0, memory_order_relaxed);
    atomic_store_explicit(&pool->task_limit, 0, memory_order_relaxed);
    atomic_store_explicit(&pool->pending, 0, memory_order_relaxed);

    ray_err_t err = ray_sem_init(&pool->work_ready, 0);
    if (err != RAY_OK) {
        ray_sys_free(pool->slots_raw);
        ray_sys_free(pool->tasks);
        return err;
    }
    err = ray_sem_init(&pool->started, 0);
    if (err != RAY_OK) {
        ray_sem_destroy(&pool->work_ready);
        ray_sys_free(pool->slots_raw);
        ray_sys_free(pool->tasks);
        return err;
    }

    /* Spawn worker threads */
    if (n_workers > 0 && !virt) {
        pool->threads = (ray_thread_t*)ray_sys_alloc(n_workers * sizeof(ray_thread_t));
        if (!pool->threads) {
            ray_sem_destroy(&pool->work_ready); ray_sem_destroy(&pool->started);
            ray_sys_free(pool->slots_raw);
            ray_sys_free(pool->tasks);
            return RAY_ERR_OOM;
        }
        pool->worker_heaps = ray_sys_alloc(n_workers * sizeof(*pool->worker_heaps));
        if (!pool->worker_heaps) {
            ray_sys_free(pool->threads);
            ray_sem_destroy(&pool->work_ready); ray_sem_destroy(&pool->started);
            ray_sys_free(pool->slots_raw);
            ray_sys_free(pool->tasks);
            return RAY_ERR_OOM;
        }
        for (uint32_t i = 0; i < n_workers; i++)
            atomic_store_explicit(&pool->worker_heaps[i], NULL, memory_order_relaxed);

        for (uint32_t i = 0; i < n_workers; i++) {
            worker_ctx_t* wctx = (worker_ctx_t*)ray_sys_alloc(sizeof(worker_ctx_t));
            if (!wctx) {
                /* Partial cleanup: shut down already-started threads */
                atomic_store_explicit(&pool->shutdown, 1, memory_order_release);
                for (uint32_t j = 0; j < i; j++) {
                    ray_sem_signal(&pool->work_ready);
                }
                for (uint32_t j = 0; j < i; j++) {
                    ray_thread_join(pool->threads[j]);
                }
                ray_sys_free(pool->worker_heaps);
                ray_sys_free(pool->threads);
                ray_sem_destroy(&pool->work_ready); ray_sem_destroy(&pool->started);
                ray_sys_free(pool->slots_raw);
                ray_sys_free(pool->tasks);
                return RAY_ERR_OOM;
            }
            wctx->pool = pool;
            wctx->worker_id = i + 1;  /* 0 = main thread */

            err = ray_thread_create(&pool->threads[i], worker_loop, wctx);
            if (err != RAY_OK) {
                ray_sys_free(wctx);
                atomic_store_explicit(&pool->shutdown, 1, memory_order_release);
                for (uint32_t j = 0; j < i; j++) {
                    ray_sem_signal(&pool->work_ready);
                }
                for (uint32_t j = 0; j < i; j++) {
                    ray_thread_join(pool->threads[j]);
                }
                ray_sys_free(pool->worker_heaps);
                ray_sys_free(pool->threads);
                ray_sem_destroy(&pool->work_ready); ray_sem_destroy(&pool->started);
                ray_sys_free(pool->slots_raw);
                ray_sys_free(pool->tasks);
                return err;
            }
        }
        /* Every worker through its start before the pool is handed out:
         * ray_heap_init reads the environment (getenv), and a caller's
         * setenv right after this returns could otherwise free the
         * environment array under one of those reads. */
        for (uint32_t i = 0; i < n_workers; i++) ray_sem_wait(&pool->started);
    }

    return RAY_OK;
}

ray_err_t ray_pool_create(ray_pool_t* pool, uint32_t n_workers) {
    return ray_pool_create_impl(pool, n_workers, n_workers == 0, false);
}

ray_err_t ray_pool_create_virtual(ray_pool_t* pool) {
    if (!ws_on()) return RAY_ERR_DOMAIN;
    return ray_pool_create_impl(pool, 0, false, true);
}

/* --------------------------------------------------------------------------
 * ray_pool_free
 * -------------------------------------------------------------------------- */

void ray_pool_free(ray_pool_t* pool) {
    if (!pool) return;

    /* Signal shutdown and wake all workers (a window of the shared set has
     * none of its own) */
    atomic_store_explicit(&pool->shutdown, 1, memory_order_release);
    uint32_t own = pool->virt ? 0 : pool->n_workers;
    /* A window of the shared set: the workers still leaving it are done
     * with it first.  Each one's last touch of it is in the critical
     * section that takes it off ws_nw, so the count is read under the
     * same lock: once it reads 0 nothing of the set touches the window. */
    while (pool->virt && ws_on()) {
        sch_lock();
        uint32_t nw = atomic_load(&pool->ws_nw);
        sch_unlock();
        if (!nw) break;
        sched_yield();
    }
    for (uint32_t i = 0; i < own; i++) {
        ray_sem_signal(&pool->work_ready);
    }

    /* Join all worker threads */
    for (uint32_t i = 0; i < own; i++) {
        ray_thread_join(pool->threads[i]);
    }

    if (pool->trace && pool->slots) pool_trace_dump(pool);

    ray_sys_free(pool->worker_heaps);
    ray_sys_free(pool->threads);
    ray_sem_destroy(&pool->work_ready); ray_sem_destroy(&pool->started);
    ray_sys_free(pool->slots_raw);
    ray_sys_free(pool->tasks);
    memset(pool, 0, sizeof(*pool));
}

/* Read-ahead state for the dispatch about to start: a fresh generation, so
 * the per-thread run state (active columns, probe misses, requested window)
 * left by the previous dispatch is not taken for this one.  Once per
 * dispatch, not per round: the rounds of one dispatch walk one row space,
 * and a thread's run continues across them. */
static inline void pool_scan_dispatch_begin(ray_pool_t* pool) {
    pool->scan_gen = atomic_fetch_add_explicit(&pool_scan_gens, 1, memory_order_relaxed) + 1;
}

/* Arm read-ahead for the window about to be published: the caller's
 * registration, requested per ticket when the window covers exactly its
 * rows (`total` elements, `grain` per ticket from `base`). */
static void pool_scan_begin(ray_pool_t* pool, int64_t total, uint64_t base, int64_t grain) {
    const ray_pool_scan_t* sc = (pool->scan_bytes && t_scan && t_scan->n) ? t_scan : NULL;
    pool->scan = sc;
    pool->scan_auto = sc && pool->steal && grain > 0 && sc->rows == total;
    pool->scan_base = base;
    pool->scan_grain = grain;
}

/* The window has drained: nothing reads the registration any more. */
static inline void pool_scan_end(ray_pool_t* pool) {
    pool->scan = NULL;
    pool->scan_auto = false;
}

/* Grow the ring towards n_tasks slots, up to MAX_RING_CAP.  A dispatch that
 * needs more than the ring holds afterwards (the ceiling, or a realloc that
 * failed) runs its tasks in further rounds of task_cap each.
 *
 * conc-L6: Ring growth is safe without synchronization because dispatch is
 * single-producer: only the main thread (the dispatch caller) writes
 * tasks[] and task_cap, and only while the prior window is fully claimed
 * (no task pending).  Workers read tasks[]/task_cap only after acquiring
 * the new task_limit (store-release), which orders the growth before any
 * claim — so a late worker never reads a stale tasks pointer or task_cap. */
/* Test hook (ray_pool_test_ring_fail): ring growth fails (as when its
 * ray_sys_realloc returns NULL) and a round holds at most `cap` tasks, so a
 * dispatch of more tasks runs in several rounds at test sizes; 0 off. */
static _Atomic(uint32_t) g_pool_test_cap;
void ray_pool_test_ring_fail(uint32_t cap) { atomic_store_explicit(&g_pool_test_cap, cap, memory_order_relaxed); }

/* Test hook (ray_pool_test_cancel_at): the nth dispatch since arming finds
 * the query cancelled before its first round, as a cancel landing between
 * two dispatches leaves it: a cancel request (both flags), or the pool's
 * flag alone; 0 off.  Test/debug objects only: a release dispatch carries
 * no trace of it. */
#ifdef DEBUG
static _Atomic(uint32_t) g_pool_test_cancel_at, g_pool_test_dispatches;
static _Atomic(bool) g_pool_test_cancel_pool_only;
void ray_cancel_reset(void);   /* ops/ops.h; below */
void ray_pool_test_cancel_at(uint32_t nth, bool pool_only) {
    /* disarming ends the cancel: nothing else resets a pool-only flag (a
     * cancel request's is cleared with the interrupt) */
    if (!nth) ray_cancel_reset();
    atomic_store_explicit(&g_pool_test_dispatches, 0, memory_order_relaxed);
    atomic_store_explicit(&g_pool_test_cancel_pool_only, pool_only, memory_order_relaxed);
    atomic_store_explicit(&g_pool_test_cancel_at, nth, memory_order_relaxed);
}
static inline void pool_test_cancel_tick(ray_pool_t* pool) {
    uint32_t at = atomic_load_explicit(&g_pool_test_cancel_at, memory_order_relaxed);
    if (RAY_LIKELY(!at)) return;
    if (atomic_fetch_add_explicit(&g_pool_test_dispatches, 1, memory_order_relaxed) + 1 != at) return;
    if (atomic_load_explicit(&g_pool_test_cancel_pool_only, memory_order_relaxed))
        atomic_store_explicit(&pool->cancelled, 1, memory_order_release);
    else
        ray_request_interrupt();
}
#else
static inline void pool_test_cancel_tick(ray_pool_t* pool) { (void)pool; }
#endif

/* Tasks one round may take: the ring, or the test hook's smaller cap. */
static inline uint32_t pool_round_cap(const ray_pool_t* pool) {
    uint32_t test_cap = atomic_load_explicit(&g_pool_test_cap, memory_order_relaxed);
    return test_cap && test_cap < pool->task_cap ? test_cap : pool->task_cap;
}

static void pool_ring_grow(ray_pool_t* pool, int64_t n_tasks) {
    if (n_tasks <= (int64_t)pool->task_cap) return;
    uint32_t new_cap = pool->task_cap;
    while ((int64_t)new_cap < n_tasks && new_cap < MAX_RING_CAP) new_cap *= 2;
    if (new_cap > pool->task_cap) {
        ray_pool_task_t* new_tasks =
            RAY_UNLIKELY(atomic_load_explicit(&g_pool_test_cap, memory_order_relaxed)) ? NULL   /* the hook */
            : (ray_pool_task_t*)ray_sys_realloc(pool->tasks, new_cap * sizeof(ray_pool_task_t));
        if (new_tasks) {
            pool->tasks = new_tasks;
            pool->task_cap = new_cap;
        }
    }
}

/* The window the next round fills: tickets [base, base+n_tasks), carved off
 * the monotonic high-water mark.  The prior round is fully claimed, so
 * task_claim == task_limit == base here (in steal mode: every slots[].range
 * is head == tail and the cursors were advanced to base at publish); the
 * window's slots never alias a still-live slot. */
static inline uint64_t pool_window_base(const ray_pool_t* pool) {
    return atomic_load_explicit(&pool->task_limit, memory_order_relaxed);
}

/* Publish the window [base, base+n_tasks) whose ring slots the caller has
 * filled, run it with the main thread as worker 0, and wait for it to
 * drain.  Read-ahead for the window is armed by the caller (pool_scan_begin)
 * before this and disarmed here. */
static void pool_run_window(ray_pool_t* pool, uint64_t base, uint32_t n_tasks, bool prog) {
    /* Mark parallel region before the window opens: workers are about to
     * run, cross-heap freelist modification is unsafe until spin-wait
     * completes, and a graph executed from a task must see a dispatch in
     * flight (ray_execute resets the cancel flag at the outermost call
     * only).  A worker holding a surplus token from an earlier window may
     * claim a ticket the moment it is published, so the flag goes first. */
    /* With core tokens on (the parallel read server) every executor
     * dispatches on a pool of its own: the flag that stops every other
     * thread's dispatches is not raised, the thread's own is. */
    const bool shared = pool->virt;
    if (!shared) atomic_store_explicit(&ray_parallel_flag, 1, memory_order_release);
    const bool tl_prev = ray_tl_dispatch;
    ray_tl_dispatch = true;
    /* The dispatch is the calling thread's: a cancel addressed to it stops
     * the workers, one addressed elsewhere does not (#1623). */
    ray_cancel_dispatch(true);
    /* Main thread enters atomic refcount mode during parallel dispatch (an
     * executor of the read server is in it for good). */
    const bool rc_prev = ray_rc_sync;
    ray_rc_sync = true;

    /* pending must be visible before the window opens; the task_limit
     * store-release publishes the ring fill AND pending to claimers.  In
     * steal mode the range words are the publication (release each) and
     * the cursors only record the high-water mark. */
    atomic_store_explicit(&pool->pending, n_tasks, memory_order_relaxed);
    if (pool->steal) {
        atomic_store_explicit(&pool->task_claim, base + n_tasks, memory_order_relaxed);
        atomic_store_explicit(&pool->task_limit, base + n_tasks, memory_order_relaxed);
        pool_publish_ranges(pool, base, n_tasks);
    } else {
        atomic_store_explicit(&pool->task_limit, base + n_tasks, memory_order_release);
    }

    /* Wake worker threads — only as many as have something to claim.  Main
     * participates as worker 0, so at most n_tasks-1 helpers can be useful;
     * signalling the whole pool woke threads that raced to an already-drained
     * window and went straight back to sleep, which is pure overhead on any
     * dispatch narrower than the machine (#599).  Signalling FEWER is safe:
     * completion is governed by the `pending` spin-wait below, never by the
     * signal count, so an unsignalled worker simply stays asleep. */
    uint32_t wake = n_tasks > 0 ? n_tasks - 1 : 0;
    if (wake > pool->n_workers) wake = pool->n_workers;
    /* Shared cores: the window opens to the set, and takes free tokens as
     * it has the fewest parts (core sharing); more come as others leave. */
    if (shared) wake = ws_open(pool, n_tasks);
    pool->last_grant = wake;
    if (RAY_UNLIKELY(atomic_load_explicit(&g_pool_windows_armed, memory_order_relaxed)) && wake)
        atomic_fetch_add_explicit(&g_pool_windows, 1, memory_order_relaxed);
    for (uint32_t i = 0; i < wake && !shared; i++) {
        ray_sem_signal(&pool->work_ready);
    }

    /* Main thread participates as worker 0 */
    if (pool->steal) {
        pool_main_run_steal(pool, prog);
    } else {
        uint64_t idx;
        while (pool_claim(pool, &idx)) {
            pool_exec(pool, 0, (uint32_t)idx);
            if (prog) ray_progress_pump();
        }
        if (shared) atomic_store_explicit(&pool->ws_work, false, memory_order_relaxed);

        /* Spin-wait for workers to finish remaining tasks.
         * No semaphore — avoids surplus-signal bug between consecutive dispatches. */
        unsigned spin_count = 0;
        while (atomic_load_explicit(&pool->pending, memory_order_acquire) > 0) {
            RAY_CPU_RELAX();
            if (++spin_count % 1024 == 0) { sched_yield(); if (prog) ray_progress_pump(); }
        }
    }

    /* Drained: the window takes no worker any more (those still in it
     * leave as they find nothing). */
    if (shared) ws_close(pool);

    pool_scan_end(pool);

    /* All tasks done, workers heading to sem_wait (no GC in loop).
     * Safe for main to modify worker heaps between dispatches. */
    ray_cancel_dispatch(false);
    if (!shared) atomic_store_explicit(&ray_parallel_flag, 0, memory_order_release);
    ray_tl_dispatch = tl_prev;

    /* Memory fence ensures all worker RC operations are visible before
     * main thread switches to non-atomic refcounting.  Workers may still
     * be between pending-- and sem_wait. */
    atomic_thread_fence(memory_order_seq_cst);
    ray_rc_sync = rc_prev;

    pool_reclaim_worker_heaps(pool);
}

/* One round of ray_pool_dispatch: tasks [first, first+n_tasks) of the
 * element space, task i handed to fn as [i*grain, min((i+1)*grain,
 * total_elems)), n_tasks <= task_cap. */
static void dispatch_round(ray_pool_t* pool, ray_pool_fn fn, void* ctx,
                           int64_t total_elems, int64_t grain, int64_t first,
                           uint32_t n_tasks, bool prog) {
    uint64_t base = pool_window_base(pool);

    /* Fill task ring for tickets [base, base+n_tasks) */
    for (uint32_t i = 0; i < n_tasks; i++) {
        int64_t start = (first + (int64_t)i) * grain;
        int64_t end = start + grain;
        if (end > total_elems) end = total_elems;

        uint32_t slot = (uint32_t)((base + i) & (pool->task_cap - 1));
        pool->tasks[slot].fn = fn;
        pool->tasks[slot].ctx = ctx;
        pool->tasks[slot].start = start;
        pool->tasks[slot].end = end;
    }

    /* Scan read-ahead for this window, published with the ranges.  Ticket
     * base maps to task `first`, so the registration's ticket 0 is
     * base - first (ticket arithmetic wraps as uint32 there). */
    pool_scan_begin(pool, total_elems, base - (uint64_t)first, grain);
    pool_run_window(pool, base, n_tasks, prog);
}

/* --------------------------------------------------------------------------
 * ray_pool_dispatch
 * -------------------------------------------------------------------------- */

/* M2: Caller (ray_execute) must reset pool->cancelled before dispatching.
 * The cancelled flag is per-query state; failing to clear it causes all
 * subsequent dispatches to skip task execution.
 *
 * Every task is exactly [i*grain, min((i+1)*grain, total_elems)) (grain
 * TASK_GRAIN for ray_pool_dispatch): callers index per-task state by
 * start / grain (fused WHERE rowsel builders, per-task histograms) and rely
 * on grain-aligned starts. */
/* A dispatch made while another is in flight: from a task, on a worker
 * or on the dispatching thread (a lambda pmap runs calls a builtin that
 * dispatches, #1248).  The ring has one producer, so such a dispatch runs
 * its tasks here, in order, as worker 0 of its own; callers that pick a
 * parallel algorithm ask ray_pool_par_dispatch_ok first and never get
 * here. */
static inline bool pool_nested(void) {
    return ray_par_active();
}

static void pool_dispatch_at(ray_pool_t* pool, ray_pool_fn fn, void* ctx,
                             int64_t total_elems, int64_t grain) {
    if (total_elems <= 0) return;
    if (RAY_UNLIKELY(pool_nested())) {
        for (int64_t s0 = 0; s0 < total_elems; s0 += grain) {
            if (atomic_load_explicit(&pool->cancelled, memory_order_relaxed)) return;
            fn(ctx, 0, s0, total_elems - s0 < grain ? total_elems : s0 + grain);
        }
        return;
    }
    pool_test_cancel_tick(pool);

    /* Calculate number of tasks.
     * Overflow guard: total_elems + grain - 1 could wrap for extreme values. */
    if (RAY_UNLIKELY(total_elems > INT64_MAX - grain + 1))
        total_elems = INT64_MAX - grain + 1;
    int64_t n_tasks = (total_elems + grain - 1) / grain;

    pool_ring_grow(pool, n_tasks);

    /* Progress: when a callback is listening (PROGRESS bit armed), baseline the
     * row counter for this dispatch so the main thread can pump a 0→100% bar
     * from its claim/spin path.  One relaxed load; skipped entirely otherwise.
     * Baselined once for all rounds: the counter accumulates across them. */
    const bool prog = ray_qstats_mode() & RAY_QS_PROGRESS;
    if (prog) ray_progress_dispatch_begin((uint64_t)total_elems);
    pool_scan_dispatch_begin(pool);

    /* The ring holds task_cap tasks at a time (MAX_RING_CAP, or less when
     * growing it failed).  Anything past that runs in further rounds of the
     * same grain: widening the grain to fit the ring instead moved task
     * starts off the grain boundaries every caller indexes by (#792).
     * A cancelled query runs no further round: every ticket of one would be
     * skipped anyway, and the rounds left can number in the hundreds. */
    const uint32_t cap = pool_round_cap(pool);
    for (int64_t first = 0; first < n_tasks; ) {
        if (RAY_UNLIKELY(atomic_load_explicit(&pool->cancelled, memory_order_relaxed)))
            break;
        int64_t batch = n_tasks - first;
        if (batch > (int64_t)cap) batch = cap;
        dispatch_round(pool, fn, ctx, total_elems, grain, first, (uint32_t)batch, prog);
        first += batch;
    }
}

void ray_pool_dispatch(ray_pool_t* pool, ray_pool_fn fn, void* ctx,
                      int64_t total_elems) {
    pool_dispatch_at(pool, fn, ctx, total_elems, TASK_GRAIN);
}

void ray_pool_dispatch_grain(ray_pool_t* pool, ray_pool_fn fn, void* ctx,
                             int64_t total_elems, int64_t grain) {
    pool_dispatch_at(pool, fn, ctx, total_elems, grain);
}

void ray_pool_dispatch_geometry(ray_pool_t* pool, int64_t total_elems, int64_t grain,
                                uint32_t* n_tasks, int64_t* eff_grain) {
    (void)pool;   /* rounds keep the grain: the geometry is the arithmetic */
    *n_tasks = 0; *eff_grain = grain;
    if (total_elems <= 0) return;
    if (RAY_UNLIKELY(total_elems > INT64_MAX - grain + 1))
        total_elems = INT64_MAX - grain + 1;
    *n_tasks = (uint32_t)((total_elems + grain - 1) / grain);
}

/* One round of ray_pool_dispatch_n: tasks [first, first+n_tasks), each handed
 * to fn as [i, i+1) with its ABSOLUTE index, n_tasks <= task_cap. */
static void dispatch_n_round(ray_pool_t* pool, ray_pool_fn fn, void* ctx,
                             uint32_t first, uint32_t n_tasks, bool prog) {
    uint64_t base = pool_window_base(pool);

    /* Fill task ring: one task per partition, tickets [base, base+n_tasks) */
    for (uint32_t i = 0; i < n_tasks; i++) {
        uint32_t slot = (uint32_t)((base + i) & (pool->task_cap - 1));
        pool->tasks[slot].fn = fn;
        pool->tasks[slot].ctx = ctx;
        pool->tasks[slot].start = (int64_t)(first + i);
        pool->tasks[slot].end = (int64_t)(first + i) + 1;
    }

    pool_scan_begin(pool, -1, base, 0);   /* tasks are not row ranges */
    pool_run_window(pool, base, n_tasks, prog);
}

/* --------------------------------------------------------------------------
 * ray_pool_dispatch_n — dispatch exactly n_tasks tasks, each [i, i+1)
 * -------------------------------------------------------------------------- */

void ray_pool_dispatch_n(ray_pool_t* pool, ray_pool_fn fn, void* ctx,
                         uint32_t n_tasks) {
    if (n_tasks == 0) return;
    if (RAY_UNLIKELY(pool_nested())) {   /* see pool_dispatch_at */
        for (uint32_t i = 0; i < n_tasks; i++) {
            if (atomic_load_explicit(&pool->cancelled, memory_order_relaxed)) return;
            fn(ctx, 0, i, i + 1);
        }
        return;
    }
    pool_test_cancel_tick(pool);

    pool_ring_grow(pool, (int64_t)n_tasks);

    /* Progress: baseline this dispatch (one unit per task/partition), once
     * for all of its rounds. */
    const bool prog = ray_qstats_mode() & RAY_QS_PROGRESS;
    if (prog) ray_progress_dispatch_begin((uint64_t)n_tasks);
    pool_scan_dispatch_begin(pool);

    /* The ring holds task_cap tasks at a time.  Anything past that runs in
     * further rounds rather than being dropped: a window with more
     * partitions than the ring, or a join with more morsels, used to lose
     * every task past the cap silently.  A cancelled query runs no further
     * round (see ray_pool_dispatch). */
    for (uint32_t first = 0; first < n_tasks; ) {
        if (RAY_UNLIKELY(atomic_load_explicit(&pool->cancelled, memory_order_relaxed)))
            break;
        uint32_t batch = n_tasks - first;
        if (batch > pool->task_cap) batch = pool->task_cap;
        dispatch_n_round(pool, fn, ctx, first, batch, prog);
        first += batch;
    }
}

/* --------------------------------------------------------------------------
 * Global pool singleton (lazy init)
 * -------------------------------------------------------------------------- */

/* L4: Global singleton; not destroyed at program exit (OS reclaims resources).
 * May cause ASan leak reports — suppress via LSAN_OPTIONS=detect_leaks=0 or
 * an explicit ray_pool_destroy() call before exit. */
static ray_pool_t  g_pool;
static _Atomic(uint32_t) g_pool_init_state = 0;  /* 0=uninit, 1=initializing, 2=ready */

/* RAY_POOL_TRACE on the singleton: the CLI never destroys it, so the
 * histogram is printed from an atexit hook if the pool is still live then
 * (ray_pool_free prints it itself otherwise).  Workers may still be parked
 * at that point; they are idle, so the counters are quiescent. */
static void pool_trace_atexit(void) {
    if (atomic_load_explicit(&g_pool_init_state, memory_order_acquire) == 2)
        pool_trace_dump(&g_pool);
}

static void pool_trace_arm(void) {
    static bool armed = false;
    if (!armed && g_pool.trace) { armed = true; atexit(pool_trace_atexit); }
}

/* The pool the calling thread dispatches on: its own when one is bound,
 * else the singleton while it is up. */
static inline ray_pool_t* pool_cur(void) {
    if (t_pool) return t_pool;
    return atomic_load_explicit(&g_pool_init_state, memory_order_acquire) == 2 ? &g_pool : NULL;
}

uint32_t ray_pool_size(void) {
    if (t_pool) return ray_pool_total_workers(t_pool);
    if (ws_on()) return g_ws.n + 1;
    if (atomic_load_explicit(&g_pool_init_state, memory_order_acquire) == 2)
        return ray_pool_total_workers(&g_pool);
    return pool_default_workers() + 1;
}

ray_pool_t* ray_pool_live(void) {
    if (t_pool) return t_pool;
    return atomic_load_explicit(&g_pool_init_state, memory_order_acquire) == 2 ? &g_pool : NULL;
}

ray_pool_t* ray_pool_get(void) {
    if (t_pool) return t_pool;
    /* The shared set serves only threads with a window of their own. */
    if (ws_on()) return NULL;
    uint32_t state = atomic_load_explicit(&g_pool_init_state, memory_order_acquire);
    if (state == 2) return &g_pool;
    if (state == 0) {
        uint32_t expected = 0;
        if (atomic_compare_exchange_strong_explicit(&g_pool_init_state, &expected, 1,
                                                    memory_order_acq_rel,
                                                    memory_order_acquire)) {
            ray_err_t err = ray_pool_create(&g_pool, 0);
            if (err == RAY_OK) {
                pool_trace_arm();
                atomic_store_explicit(&g_pool_init_state, 2, memory_order_release);
                return &g_pool;
            }
            /* Failed — allow retry */
            atomic_store_explicit(&g_pool_init_state, 0, memory_order_release);
            return NULL;
        }
    }
    /* Spin while another thread initializes or destroys.
     * M7: state==3 means the pool is being destroyed — treat as unavailable
     * and wait for it to return to state 0 (then return NULL), or become
     * state 2 if re-initialized by another thread. */
    {
        unsigned spin_count = 0;
        for (;;) {
            uint32_t s = atomic_load_explicit(&g_pool_init_state, memory_order_acquire);
            if (s == 2) return &g_pool;
            if (s == 0) return NULL;  /* init failed, not started, or destroy completed */
            /* s == 1: still initializing, s == 3: destroying — spin */
            RAY_CPU_RELAX();
            if (++spin_count % 1024 == 0) sched_yield();
        }
    }
}

/* Read-ahead from inside a task of the singleton's open dispatch (the only
 * pool the executor's kernels run on).  Outside a dispatch `scan` is NULL. */
void ray_pool_scan_at(int64_t nrows, int64_t r, int64_t end) {
    ray_pool_t* pool = t_pool ? t_pool : &g_pool;
    const ray_pool_scan_t* s = pool->scan;
    if (!s || s->rows != nrows) return;
    pool_scan_ahead(pool, r, end, 0);
}

/* The bit of the `nrows`-row column at `col` in registration `s`; 0 when
 * it is not registered there. */
static uint32_t pool_scan_col_bit(const ray_pool_scan_t* s, const void* col, int64_t nrows) {
    if (!s || s->rows != nrows) return 0;
    for (uint32_t c = 0; c < s->n && c < 32; c++)
        if (s->base[c] == (const uint8_t*)col) return UINT32_C(1) << c;
    return 0;
}

void ray_pool_scan_col_at(const void* col, int64_t nrows, int64_t r, int64_t end) {
    ray_pool_t* pool = t_pool ? t_pool : &g_pool;
    uint32_t bit = pool_scan_col_bit(pool->scan, col, nrows);
    if (bit) pool_scan_ahead(pool, r, end, bit);
}

bool ray_pool_scan_holds(const void* col, int64_t nrows) {
    return (t_pool ? t_pool : &g_pool)->scan_bytes && pool_scan_col_bit(t_scan, col, nrows);
}

bool ray_pool_scan_on(void) {
    if (t_pool) return t_pool->scan_bytes != 0;
    if (atomic_load_explicit(&g_pool_init_state, memory_order_acquire) == 2)
        return g_pool.scan_bytes != 0;
    /* no pool yet: the switch as the pool will read it */
    const char* e = getenv("RAY_SCAN_PREFETCH");
    return !(e && *e && strtol(e, NULL, 10) <= 0);
}

/* Asking for a range costs the caller about a microsecond a page: the
 * kernel allocates and queues each page before the call returns.  A large
 * range asked for outside a dispatch is split over the pool's threads. */
typedef struct {
    uintptr_t a, end;
    size_t    step;
} pool_want_ctx_t;

static void pool_want_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    const pool_want_ctx_t* c = raw;
    for (int64_t i = start; i < end; i++) {
        uintptr_t a = c->a + (uintptr_t)i * c->step;
        ray_vm_advise_willneed((void*)a, c->end - a < c->step ? c->end - a : c->step);
    }
}

void ray_pool_want(const void* p, size_t bytes) {
    ray_pool_t* pool = t_pool ? t_pool : &g_pool;
    size_t step = (size_t)1 << 20;
    if (bytes / step > RAY_POOL_INIT_TASKS) step = (bytes + RAY_POOL_INIT_TASKS - 1) / RAY_POOL_INIT_TASKS;
    uint32_t n = (uint32_t)((bytes + step - 1) / step);
    if (n < 4 || !ray_pool_par_dispatch_ok(pool, n, 4)) {
        ray_vm_advise_willneed((void*)p, bytes);
        return;
    }
    pool_want_ctx_t c = { (uintptr_t)p, (uintptr_t)p + bytes, step };
    ray_pool_dispatch_n(pool, pool_want_fn, &c, n);
}

/* --------------------------------------------------------------------------
 * Public API wrappers (declared in rayforce.h)
 * -------------------------------------------------------------------------- */

/* conc-L4: If an initializer is called when the pool is already initialized
 * (state==2), its requested size is silently ignored and the existing pool
 * configuration is preserved. This is by design — the pool is a singleton
 * and reconfiguration requires ray_pool_destroy() followed by initialization. */
static ray_err_t ray_pool_init_impl(uint32_t n_workers, bool auto_size) {
    uint32_t expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&g_pool_init_state, &expected, 1,
                                                 memory_order_acq_rel,
                                                 memory_order_acquire)) {
        /* Another thread is currently initializing (state==1); spin until ready */
        if (expected == 1) {
            while (atomic_load_explicit(&g_pool_init_state, memory_order_acquire) == 1) {
#if defined(__x86_64__) || defined(__i386__)
                __builtin_ia32_pause();
#elif defined(__aarch64__)
                __asm__ volatile("yield" ::: "memory");
#endif
            }
        }
        return RAY_OK;  /* already initialized or completed during our spin */
    }
    ray_err_t err = ray_pool_create_impl(&g_pool, n_workers, auto_size, false);
    if (err == RAY_OK) {
        pool_trace_arm();
        atomic_store_explicit(&g_pool_init_state, 2, memory_order_release);
    } else {
        atomic_store_explicit(&g_pool_init_state, 0, memory_order_release);
    }
    return err;
}

ray_err_t ray_pool_init(uint32_t n_workers) {
    return ray_pool_init_impl(n_workers, n_workers == 0);
}

ray_err_t ray_pool_init_total(uint32_t total_workers) {
    if (total_workers == 0)
        return ray_pool_init_impl(0, true);
    return ray_pool_init_impl(total_workers - 1, false);
}

void ray_pool_destroy(void) {
    uint32_t expected = 2;
    if (!atomic_compare_exchange_strong_explicit(&g_pool_init_state, &expected, 3,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire))
        return;  /* not ready, or another thread is already destroying */
    ray_pool_free(&g_pool);
    atomic_store_explicit(&g_pool_init_state, 0, memory_order_release);
}

/* Async-signal-safe: set the running query's worker-cancel flag.  Touches the
 * pool only when it is already live (state 2) — it must NOT run ray_pool_get's
 * lazy-init path (malloc/thread create) from a signal handler, and if no pool
 * exists there are no workers to stop.  Reached from ray_request_interrupt(),
 * including the SIGINT handler. */
void ray_cancel(void) {
    ray_pool_t* p = pool_cur();
    if (p) atomic_store_explicit(&p->cancelled, 1, memory_order_release);
}

/* Clear the worker-cancel flag at a query boundary — mirror of ray_cancel,
 * equally signal-safe.  ray_execute also resets it before each parallel
 * dispatch; this keeps the flag in sync when a query never dispatches. */
void ray_cancel_reset(void) {
    ray_pool_t* p = pool_cur();
    if (p) atomic_store_explicit(&p->cancelled, 0, memory_order_release);
}

/* The worker heaps of the live pool, for heap maintenance run from the
 * dispatcher's thread between dispatches (see pool_reclaim_worker_heaps for
 * why only these).  Like ray_cancel it touches the pool only when it is
 * already live, so maintenance never starts one. */
void ray_pool_each_worker_heap(void (*fn)(ray_heap_t* h, void* ctx), void* ctx) {
    if (ws_on()) {
        /* The shared set: the idle workers, each taken for the call. */
        for (uint32_t i = 0; i < g_ws.n; i++) {
            ray_heap_t* h = ws_claim(i);
            if (!h) continue;
            fn(h, ctx);
            ws_release(i);
        }
        /* And the heaps of the dispatchers between requests (an executor
         * asleep holds the memory of its last request otherwise for good:
         * no maintenance of its own runs until its next one). */
        int nd = atomic_load(&g_n_dispatchers);
        if (nd > POOL_DISPATCHERS_MAX) nd = POOL_DISPATCHERS_MAX;
        for (int i = 0; i < nd; i++) {
            ray_pool_t* d = atomic_load(&g_dispatchers[i]);
            if (!d || d == t_pool || !d->owner_heap || d->owner_heap == (void*)ray_tl_heap) continue;
            int idle = 0;
            if (!atomic_compare_exchange_strong(&d->owner_state, &idle, 2)) continue;
            fn((ray_heap_t*)d->owner_heap, ctx);
            atomic_store(&d->owner_state, 0);
        }
        return;
    }
    ray_pool_t* p = pool_cur();
    if (!p) return;
    for (uint32_t i = 0; i < p->n_workers; i++) {
        ray_heap_t* h = (ray_heap_t*)atomic_load_explicit(&p->worker_heaps[i],
                                                          memory_order_acquire);
        if (h) fn(h, ctx);
    }
}

/* --------------------------------------------------------------------------
 * Shared worker set: start / stop (see ws_worker_loop)
 * -------------------------------------------------------------------------- */
static ray_pool_t g_main_window;

ray_err_t ray_pool_shared_start(uint32_t cores) {
    if (ws_on()) return RAY_ERR_DOMAIN;
    if (cores < 1) cores = 1;
    /* The singleton's workers go: their heaps are abandoned whole and the
     * shared set's threads adopt them (ray_heap_init), so what a startup
     * script left in them is not kept twice. */
    ray_pool_destroy();
    uint32_t n = cores - 1;
    g_ws.n = n;
    atomic_store(&g_ws.shutdown, false);
    if (ray_sem_init(&g_ws.started, 0) != RAY_OK) return RAY_ERR_OOM;
    if (n) {
        g_ws.w_raw = ray_sys_alloc((size_t)n * sizeof(ws_worker_t) + 64);
        g_ws.threads = (ray_thread_t*)ray_sys_alloc((size_t)n * sizeof(ray_thread_t));
        if (!g_ws.w_raw || !g_ws.threads) return RAY_ERR_OOM;
        g_ws.w = (ws_worker_t*)(((uintptr_t)g_ws.w_raw + 63) & ~(uintptr_t)63);
        for (uint32_t i = 0; i < n; i++) {
            atomic_init(&g_ws.w[i].state, WS_IDLE);
            atomic_init(&g_ws.w[i].win, NULL);
            atomic_init(&g_ws.w[i].heap, NULL);
            atomic_init(&g_ws.w[i].kick, false);
            g_ws.w[i].round = 0;
            if (ray_sem_init(&g_ws.w[i].sem, 0) != RAY_OK) return RAY_ERR_OOM;
        }
        for (uint32_t i = 0; i < n; i++) {
            if (ray_thread_create(&g_ws.threads[i], ws_worker_loop, (void*)(uintptr_t)(i + 1)) != RAY_OK)
                return RAY_ERR_OOM;
            ray_sem_wait(&g_ws.started);
        }
    }
    ray_pool_tokens_init((int32_t)cores);
    atomic_store(&g_ws.on, true);
    /* The calling thread (the server's loop, a script) dispatches on a
     * window of its own too. */
    ray_err_t e = ray_pool_create_virtual(&g_main_window);
    if (e != RAY_OK) return e;
    ray_pool_bind(&g_main_window);
    return RAY_OK;
}

uint32_t ray_pool_shared_workers(void) { return ws_on() ? g_ws.n : 0; }
bool     ray_pool_shared_on(void) { return ws_on(); }

/* Every window must have ended (its dispatcher stopped). */
void ray_pool_shared_stop(void) {
    if (!ws_on()) return;
    if (t_pool == &g_main_window) ray_pool_bind(NULL);
    atomic_store(&g_ws.shutdown, true);
    for (uint32_t i = 0; i < g_ws.n; i++) ray_sem_signal(&g_ws.w[i].sem);
    for (uint32_t i = 0; i < g_ws.n; i++) ray_thread_join(g_ws.threads[i]);
    /* The workers are gone: a window's count of them means nothing now (one
     * assigned as the set stopped may have left without its decrement),
     * and ray_pool_free waits on that count only while the set is on. */
    atomic_store(&g_ws.on, false);
    for (uint32_t i = 0; i < g_ws.n; i++) ray_sem_destroy(&g_ws.w[i].sem);
    ray_sem_destroy(&g_ws.started);
    ray_pool_free(&g_main_window);
    if (g_ws.w_raw) ray_sys_free(g_ws.w_raw);
    if (g_ws.threads) ray_sys_free(g_ws.threads);
    g_ws.w_raw = NULL; g_ws.w = NULL; g_ws.threads = NULL; g_ws.n = 0;
    ray_pool_tokens_init(0);
}
