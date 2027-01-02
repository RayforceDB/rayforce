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
#  define _DARWIN_C_SOURCE
#elif !defined(_WIN32)
#  define _GNU_SOURCE       /* ftruncate, MAP_SHARED, etc. */
#endif

#include "heap.h"
#include "cow.h"
#include "sys.h"
#include "core/platform.h"
#include "core/timer.h"   /* ray_time_now_ms — idle-decay clock */
#include "core/pool.h"    /* ray_pool_each_worker_heap — maintenance targets */
#include "core/runtime.h" /* ray_sys_mem_flush — a cgroup's statistics flushed */
#include "table/sym.h"
#include "table/domain.h"
#include "lang/eval.h"
#include "store/hnsw.h"
#include "store/embmodel.h"
#include "store/csr.h"
#include "store/part.h"
#include "ops/datalog.h"
#include "ops/idxop.h"
#include "store/enccol.h"
#include <string.h>
#include <stdlib.h>     /* getenv */
#include <stdio.h>      /* snprintf */
#include <sched.h>      /* sched_yield: a waiter on the registry lock */
#include <unistd.h>     /* getpid, close, ftruncate, unlink */
#include <fcntl.h>      /* open, fcntl, F_PREALLOCATE on macOS */
#include <errno.h>
#include <sys/stat.h>   /* O_*  modes */
#include <sys/types.h>
#include <stdatomic.h>
#if defined(RAY_OS_LINUX)
#include <sys/resource.h>   /* RLIMIT_MEMLOCK — heap_lock */
#endif

/* File-backed spill (a pool or direct block mapped over a preallocated temp
 * file when the anonymous mapping is refused) is POSIX-only.  Windows pools
 * take only the anonymous VirtualAlloc path (docs/architecture/memory.md):
 * the spill helpers are compiled out and swap_fd stays -1 there. */
#if defined(RAY_OS_WINDOWS)
#  define RAY_HEAP_FILE_SPILL 0
#else
#  define RAY_HEAP_FILE_SPILL 1
#  include <sys/mman.h>   /* mmap, munmap */
#endif

#ifdef DEBUG
/* =====================================================================
 * Debug-only stale-pointer detector (issue #240 investigation).
 *
 * Shadow set of block addresses that are currently FREE (sitting on a
 * freelist, in a slab cache, or queued on a foreign list).  Any
 * ray_free / ray_release / ray_retain that touches an address in this
 * set is a use-after-free; report with a backtrace and abort before
 * the allocator state is corrupted.
 *
 * Opt-in: set RAY_DFD=1 (debug builds only).  ASan cannot see
 * use-after-free inside the pool allocator, so this is the tool of
 * choice for chasing double releases (found while debugging #240).
 * RAY_DFD_NO_ABORT=1 reports without aborting.
 * ===================================================================== */
#if !defined(RAY_OS_WINDOWS)
#include <execinfo.h>
#endif

/* The set is an open-addressing table with linear probing.  A removal
 * shifts the entries after it back into the hole (no tombstones), and the
 * table doubles before it is half full, so every probe stops at an empty
 * slot after a few steps however many blocks come and go.  (A fixed table
 * that left a tombstone per removal filled with them: once no slot was
 * empty, each lookup walked the whole table, #2029.)  The table comes from
 * the system allocator, never from the heap it watches; when it cannot
 * grow it keeps filling up to one free slot, then stops adding. */
#define DFD_INIT_BITS 16

static const void** dfd_slots;      /* NULL until the first add */
static uint32_t     dfd_bits;
static uint32_t     dfd_count;
static atomic_flag  dfd_lock_flag = ATOMIC_FLAG_INIT;

/* A cache of the environment's answer: threads that ask first at the same
 * time each read it and store the same value, so the reads and the store
 * are atomic and need no ordering (#2532). */
static bool dfd_enabled(void) {
    static _Atomic(int) on = -1;
    int v = atomic_load_explicit(&on, memory_order_relaxed);
    if (v < 0) {
        v = ray_env_flag("RAY_DFD") ? 1 : 0;
        atomic_store_explicit(&on, v, memory_order_relaxed);
    }
    return v == 1;
}

static void dfd_lock(void)   { while (atomic_flag_test_and_set_explicit(&dfd_lock_flag, memory_order_acquire)) {} }
static void dfd_unlock(void) { atomic_flag_clear_explicit(&dfd_lock_flag, memory_order_release); }

static inline uint32_t dfd_hash(const void* p, uint32_t bits) {
    uint64_t x = (uint64_t)(uintptr_t)p >> 5;
    x *= 0x9E3779B97F4A7C15ull;
    return (uint32_t)(x >> (64 - bits));
}

/* The slot holding p, or the empty slot that ends its probe. */
static uint32_t dfd_find(const void** slots, uint32_t bits, const void* p) {
    uint32_t mask = (1u << bits) - 1;
    uint32_t i = dfd_hash(p, bits);
    while (slots[i] && slots[i] != p) i = (i + 1) & mask;
    return i;
}

/* Twice the slots, the entries moved over; false when there is no room. */
static bool dfd_grow(void) {
    uint32_t bits = dfd_slots ? dfd_bits + 1 : DFD_INIT_BITS;
    if (bits > 31) return false;
    const void** slots = (const void**)calloc((size_t)1 << bits, sizeof(void*));
    if (!slots) return false;
    if (dfd_slots) {
        for (uint32_t i = 0; i < (1u << dfd_bits); i++)
            if (dfd_slots[i]) slots[dfd_find(slots, bits, dfd_slots[i])] = dfd_slots[i];
        free((void*)dfd_slots);
    }
    dfd_slots = slots;
    dfd_bits = bits;
    return true;
}

/* Empty slot i, moving back every entry after it in its run that the
 * hole would cut off from its home slot. */
static void dfd_delete_at(uint32_t i) {
    uint32_t mask = (1u << dfd_bits) - 1;
    uint32_t hole = i;
    for (uint32_t j = (i + 1) & mask; dfd_slots[j]; j = (j + 1) & mask) {
        uint32_t home = dfd_hash(dfd_slots[j], dfd_bits);
        /* j's entry stays when its home lies cyclically in (hole, j] */
        if (((j - home) & mask) < ((j - hole) & mask)) continue;
        dfd_slots[hole] = dfd_slots[j];
        hole = j;
    }
    dfd_slots[hole] = NULL;
    dfd_count--;
}

static void dfd_add(const void* p) {
    if (!dfd_enabled()) return;
    dfd_lock();
    uint64_t cap = dfd_slots ? (uint64_t)1 << dfd_bits : 0;
    if ((uint64_t)(dfd_count + 1) * 2 > cap && !dfd_grow() && (uint64_t)dfd_count + 2 > cap) {
        dfd_unlock();   /* no room: the detector degrades, never blocks */
        return;
    }
    uint32_t i = dfd_find(dfd_slots, dfd_bits, p);
    if (!dfd_slots[i]) { dfd_slots[i] = p; dfd_count++; }
    dfd_unlock();
}

static void dfd_remove(const void* p) {
    if (!dfd_enabled()) return;
    dfd_lock();
    if (dfd_slots) {
        uint32_t i = dfd_find(dfd_slots, dfd_bits, p);
        if (dfd_slots[i]) dfd_delete_at(i);
    }
    dfd_unlock();
}

static bool dfd_contains(const void* p) {
    if (!dfd_enabled()) return false;
    dfd_lock();
    bool found = dfd_slots && dfd_slots[dfd_find(dfd_slots, dfd_bits, p)] != NULL;
    dfd_unlock();
    return found;
}

/* Forget every tracked address inside [lo, hi).  Must run whenever a
 * pool is munmapped (heap destroy, oversized-pool reclaim): tests
 * destroy and recreate heaps, and a new pool mapped at a recycled
 * address would otherwise alias stale "free" entries and report
 * phantom stale-retains on legitimately live blocks.  A deletion fills
 * its slot from later in the run, so the slot is looked at again.  An
 * entry moved into a slot already passed (a run wrapping past the end)
 * comes from a slot already passed, so it was kept there. */
static void dfd_purge_range(uintptr_t lo, uintptr_t hi) {
    if (!dfd_enabled()) return;
    dfd_lock();
    if (dfd_slots) {
        for (uint32_t i = 0; i < (1u << dfd_bits); i++) {
            while (dfd_slots[i] && (uintptr_t)dfd_slots[i] >= lo && (uintptr_t)dfd_slots[i] < hi)
                dfd_delete_at(i);
        }
    }
    dfd_unlock();
}

static void dfd_report(const char* who, const void* p) {
    fprintf(stderr, "\n=== DFD: %s on FREED block %p ===\n", who, p);
#if !defined(RAY_OS_WINDOWS)
    void* frames[64];
    int n = backtrace(frames, 64);
    backtrace_symbols_fd(frames, n, 2);
#endif
    fflush(stderr);
    if (!ray_env_flag("RAY_DFD_NO_ABORT")) abort();
}

/* Called from cow.c (ray_release / ray_retain). */
void ray_dfd_check_live(const void* p, const char* who);
void ray_dfd_check_live(const void* p, const char* who) {
    if (p && dfd_contains(p)) dfd_report(who, p);
}

#else
#define dfd_add(p)              ((void)0)
#define dfd_remove(p)           ((void)0)
#define dfd_purge_range(lo, hi) ((void)0)
#endif

/* A spill mapping is MAP_SHARED over its file, so a fork()ed child that
 * inherited it would write the parent's pages: its frees, allocations and
 * reference counts would rewrite blocks and freelist links the parent still
 * reads (#1138).  The runtime's contract is that a forked child execs (the
 * process's own children do, through system() and popen()), so a spill
 * mapping is not inherited at all: the child of a fork() has no mapping
 * there, and a child that breaks the contract and reaches spilled memory
 * faults at once instead of corrupting the parent.  Copying the spilled
 * bytes into the child instead would put them back in RAM in every child,
 * a fork()+exec() one included, which is what spilling avoids.  Linux
 * marks the range MADV_DONTFORK; macOS and the BSDs give it no inheritance
 * with minherit (VM_INHERIT_NONE from <mach/vm_inherit.h> on macOS,
 * INHERIT_NONE or MAP_INHERIT_NONE from <sys/mman.h> on the BSDs).  A
 * POSIX platform with none of these fails to compile rather than keep the
 * shared inheritance silently; WebAssembly has no fork().  A call the
 * kernel refuses is reported once on stderr: the mapping stays usable, only
 * the guard is missing. */
#if RAY_HEAP_FILE_SPILL
#if defined(__APPLE__)
#  include <mach/vm_inherit.h>   /* VM_INHERIT_NONE, for minherit */
#endif
#if defined(MADV_DONTFORK)
#  define RAY_SPILL_NO_FORK(p, len)  madvise((p), (len), MADV_DONTFORK)
#  define RAY_SPILL_NO_FORK_CALL     "madvise(MADV_DONTFORK)"
#elif defined(__linux__)
#  error "MADV_DONTFORK is needed: spill mappings must not be inherited by fork() (#1138)"
#elif defined(__APPLE__) && defined(VM_INHERIT_NONE)
#  define RAY_SPILL_NO_FORK(p, len)  minherit((p), (len), VM_INHERIT_NONE)
#  define RAY_SPILL_NO_FORK_CALL     "minherit(VM_INHERIT_NONE)"
#elif defined(INHERIT_NONE)
#  define RAY_SPILL_NO_FORK(p, len)  minherit((p), (len), INHERIT_NONE)
#  define RAY_SPILL_NO_FORK_CALL     "minherit(INHERIT_NONE)"
#elif defined(MAP_INHERIT_NONE)
#  define RAY_SPILL_NO_FORK(p, len)  minherit((p), (len), MAP_INHERIT_NONE)
#  define RAY_SPILL_NO_FORK_CALL     "minherit(MAP_INHERIT_NONE)"
#elif defined(RAY_OS_WASM) || defined(__EMSCRIPTEN__)
#  define RAY_SPILL_NO_FORK(p, len)  ((void)(p), (void)(len), 0)   /* no fork() */
#  define RAY_SPILL_NO_FORK_CALL     "none"
#else
#  error "no way to keep spill mappings from being inherited by fork() on this platform (#1138)"
#endif
static void heap_spill_no_fork(void* p, size_t len) {
    if (RAY_SPILL_NO_FORK(p, len) != 0) {
        static _Atomic(bool) warned = false;
        if (!atomic_exchange_explicit(&warned, true, memory_order_relaxed))
            fprintf(stderr, "rayforce: %s on a spill mapping failed (errno %d %s): "
                            "a forked child would share spilled memory\n",
                    RAY_SPILL_NO_FORK_CALL, errno, strerror(errno));
    }
}
#endif

/* Portable disk-block preallocation.  Returns 0 on success, errno-style
 * code on failure (matching posix_fallocate's contract).  Linux has
 * posix_fallocate natively.  macOS uses fcntl(F_PREALLOCATE) — try
 * contiguous first, fall back to non-contiguous, then ftruncate to
 * extend the file size if needed (F_PREALLOCATE doesn't grow the file
 * beyond its current size). */
#if RAY_HEAP_FILE_SPILL
static int heap_preallocate(int fd, off_t offset, off_t len) {
#if defined(__APPLE__)
    fstore_t fs = {
        .fst_flags    = F_ALLOCATECONTIG | F_ALLOCATEALL,
        .fst_posmode  = F_PEOFPOSMODE,
        .fst_offset   = 0,
        .fst_length   = offset + len,
        .fst_bytesalloc = 0,
    };
    if (fcntl(fd, F_PREALLOCATE, &fs) == -1) {
        /* Retry without contiguous-only constraint. */
        fs.fst_flags = F_ALLOCATEALL;
        if (fcntl(fd, F_PREALLOCATE, &fs) == -1) return errno ? errno : -1;
    }
    /* F_PREALLOCATE reserves blocks but doesn't grow the logical file
     * size — extend with ftruncate so mmap'd pages past the old size
     * can actually be written without SIGBUS. */
    if (ftruncate(fd, offset + len) != 0) return errno ? errno : -1;
    return 0;
#else
    return posix_fallocate(fd, offset, len);
#endif
}
#endif /* RAY_HEAP_FILE_SPILL */

/* --------------------------------------------------------------------------
 * Static asserts
 * -------------------------------------------------------------------------- */
_Static_assert(sizeof(ray_pool_hdr_t) <= 16,
               "ray_pool_hdr_t must fit in aux (16 bytes)");

/* --------------------------------------------------------------------------
 * Thread-local state
 * -------------------------------------------------------------------------- */
RAY_TLS ray_heap_t*     ray_tl_heap  = NULL;
/* The heap a thread with none frees through: it holds no pool, so every
 * block it frees misses the local search and goes to its owner's foreign
 * list, as any other thread's free of a block it does not own does (#2132).
 * Never registered, never drained.  ray_tl_free_heap is ray_tl_heap, or
 * this one while that is NULL (ray_heap_set_tl keeps the two together), so
 * the free path reads one pointer and tests nothing. */
static ray_heap_t g_heap_none;
RAY_TLS ray_heap_t*     ray_tl_free_heap = &g_heap_none;
void ray_heap_set_tl(ray_heap_t* h) {
    ray_tl_heap = h;
    ray_tl_free_heap = h ? h : &g_heap_none;
}

/* Stats tracking — gated by RAY_MEM_STATS (1 in DEBUG builds, 0 in release).
 * All stats go through the per-heap struct (ray_tl_heap->stats) so that
 * heap merges keep bytes_allocated accurate.
 *
 * bytes_allocated is only modified by the owning thread (alloc/local-free)
 * or by the main thread during GC flush (return_to_owner=true, workers idle).
 * No atomics needed. */
#if RAY_MEM_STATS
#  define RAY_STAT(x) (x)
#else
#  define RAY_STAT(x) ((void)0)
#endif

/* --------------------------------------------------------------------------
 * Bitmap-based heap ID allocator (atomic CAS, reusable IDs)
 *
 * Each bit in the bitmap represents one heap ID. Acquiring sets a bit,
 * releasing clears it. IDs are reused after release (unlike a monotonic
 * counter). Cursor rotates to spread contention across words.
 * -------------------------------------------------------------------------- */
static _Atomic(uint64_t) g_heap_id_bitmap[RAY_HEAP_ID_WORDS] = { [0] = 1ULL };
static _Atomic(uint64_t) g_heap_id_cursor = 0;

/* Direct large-allocation counters (process-wide, exact).  Direct blocks are
 * standalone mmaps not owned by any per-thread heap, so their bytes live here
 * rather than in a per-thread stats slot; ray_mem_stats surfaces them. */
static _Atomic(int64_t) g_direct_bytes = 0;
static _Atomic(int64_t) g_direct_count = 0;

/* One process-wide, explicitly-scoped allocation trace for `.mem.ts`.
 * The inactive hot-path cost is one relaxed load plus a predicted-not-taken
 * branch in ray_alloc/ray_free.  While active, atomics make allocations from
 * the main and every worker heap contribute to the same query measurement. */
static _Atomic(uint32_t) g_mem_trace_active = 0;
static _Atomic(uint64_t) g_mem_trace_alloc_count = 0;
static _Atomic(uint64_t) g_mem_trace_free_count = 0;
static _Atomic(uint64_t) g_mem_trace_allocated = 0;
static _Atomic(uint64_t) g_mem_trace_freed = 0;
static _Atomic(int64_t)  g_mem_trace_live = 0;
static _Atomic(uint64_t) g_mem_trace_peak = 0;

/* --query-mem: the bytes the request being evaluated has allocated less
 * those it freed, over every thread.  Counted only between ray_query_mem_begin
 * and ray_query_mem_end, and only while a limit is set: one relaxed load
 * otherwise.  The first allocation past the limit requests an interrupt, so
 * the request stops at its next cancel checkpoint. */
static _Atomic(int64_t)  g_query_limit = 0;   /* 0 = none */
static _Atomic(uint32_t) g_query_armed = 0;
static _Atomic(int64_t)  g_query_live  = 0;
static _Atomic(int64_t)  g_query_over  = 0;   /* live bytes at the trip; 0 = none */

__attribute__((noinline)) static void query_mem_note_alloc(int64_t bytes) {
    int64_t live = atomic_fetch_add_explicit(&g_query_live, bytes,
                                             memory_order_relaxed) + bytes;
    int64_t none = 0;
    if (live > atomic_load_explicit(&g_query_limit, memory_order_relaxed) &&
        atomic_compare_exchange_strong_explicit(&g_query_over, &none, live,
                                                memory_order_relaxed,
                                                memory_order_relaxed))
        ray_request_interrupt();
}

void ray_query_mem_set_limit(int64_t bytes) {
    atomic_store_explicit(&g_query_limit, bytes < 0 ? 0 : bytes, memory_order_relaxed);
}
int64_t ray_query_mem_limit(void) {
    return atomic_load_explicit(&g_query_limit, memory_order_relaxed);
}
/* shortcut: one scope, not a stack: a request served while another waits in a
 * sync send restarts the count and ends the limit for the outer one; nest
 * the scopes if that case has to be bounded. */
void ray_query_mem_begin(void) {
    if (!ray_query_mem_limit()) return;
    atomic_store_explicit(&g_query_live, 0, memory_order_relaxed);
    atomic_store_explicit(&g_query_over, 0, memory_order_relaxed);
    atomic_store_explicit(&g_query_armed, 1, memory_order_release);
}
int64_t ray_query_mem_end(void) {
    atomic_store_explicit(&g_query_armed, 0, memory_order_release);
    return atomic_exchange_explicit(&g_query_over, 0, memory_order_relaxed);
}
void ray_query_mem_suspend(ray_query_mem_save_t* save) {
    save->armed = atomic_exchange_explicit(&g_query_armed, 0, memory_order_acq_rel) != 0;
    save->live  = atomic_load_explicit(&g_query_live, memory_order_relaxed);
    save->over  = atomic_load_explicit(&g_query_over, memory_order_relaxed);
}
void ray_query_mem_resume(const ray_query_mem_save_t* save) {
    if (!save->armed) return;
    /* a request served meanwhile (a sync send's wait) counted its own */
    atomic_store_explicit(&g_query_live, save->live, memory_order_relaxed);
    atomic_store_explicit(&g_query_over, save->over, memory_order_relaxed);
    atomic_store_explicit(&g_query_armed, 1, memory_order_release);
}

static inline void mem_trace_note_alloc(size_t bytes) {
    if (RAY_UNLIKELY(atomic_load_explicit(&g_query_armed, memory_order_relaxed)))
        query_mem_note_alloc((int64_t)bytes);
    if (RAY_LIKELY(atomic_load_explicit(&g_mem_trace_active,
                                        memory_order_relaxed) != 1)) return;
    atomic_fetch_add_explicit(&g_mem_trace_alloc_count, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_mem_trace_allocated, (uint64_t)bytes,
                              memory_order_relaxed);
    int64_t live = atomic_fetch_add_explicit(&g_mem_trace_live, (int64_t)bytes,
                                             memory_order_relaxed) + (int64_t)bytes;
    uint64_t candidate = live > 0 ? (uint64_t)live : 0;
    uint64_t peak = atomic_load_explicit(&g_mem_trace_peak, memory_order_relaxed);
    while (candidate > peak &&
           !atomic_compare_exchange_weak_explicit(&g_mem_trace_peak, &peak,
                                                   candidate,
                                                   memory_order_relaxed,
                                                   memory_order_relaxed)) {}
}

static inline void mem_trace_note_free(size_t bytes) {
    if (RAY_UNLIKELY(atomic_load_explicit(&g_query_armed, memory_order_relaxed)))
        atomic_fetch_sub_explicit(&g_query_live, (int64_t)bytes, memory_order_relaxed);
    if (RAY_LIKELY(atomic_load_explicit(&g_mem_trace_active,
                                        memory_order_relaxed) != 1)) return;
    atomic_fetch_add_explicit(&g_mem_trace_free_count, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_mem_trace_freed, (uint64_t)bytes,
                              memory_order_relaxed);
    atomic_fetch_sub_explicit(&g_mem_trace_live, (int64_t)bytes,
                              memory_order_relaxed);
}

bool ray_mem_trace_begin(void) {
    uint32_t expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&g_mem_trace_active, &expected, 2,
                                                  memory_order_acq_rel,
                                                  memory_order_relaxed))
        return false;
    atomic_store_explicit(&g_mem_trace_alloc_count, 0, memory_order_relaxed);
    atomic_store_explicit(&g_mem_trace_free_count, 0, memory_order_relaxed);
    atomic_store_explicit(&g_mem_trace_allocated, 0, memory_order_relaxed);
    atomic_store_explicit(&g_mem_trace_freed, 0, memory_order_relaxed);
    atomic_store_explicit(&g_mem_trace_live, 0, memory_order_relaxed);
    atomic_store_explicit(&g_mem_trace_peak, 0, memory_order_relaxed);
    atomic_store_explicit(&g_mem_trace_active, 1, memory_order_release);
    return true;
}

void ray_mem_trace_end(ray_mem_trace_t* out) {
    /* Freeze first: state 2 makes allocation hooks ignore the scope while
     * preventing another caller from resetting the counters mid-snapshot. */
    atomic_store_explicit(&g_mem_trace_active, 2, memory_order_release);
    if (out) {
        out->alloc_count = atomic_load_explicit(&g_mem_trace_alloc_count,
                                                memory_order_relaxed);
        out->free_count = atomic_load_explicit(&g_mem_trace_free_count,
                                               memory_order_relaxed);
        out->allocated_bytes = atomic_load_explicit(&g_mem_trace_allocated,
                                                    memory_order_relaxed);
        out->freed_bytes = atomic_load_explicit(&g_mem_trace_freed,
                                                memory_order_relaxed);
        out->net_bytes = atomic_load_explicit(&g_mem_trace_live,
                                              memory_order_relaxed);
        out->peak_live_bytes = atomic_load_explicit(&g_mem_trace_peak,
                                                    memory_order_relaxed);
    }
    atomic_store_explicit(&g_mem_trace_active, 0, memory_order_release);
}

/* Anonymous (RAM-resident) pool, direct and sys bytes we have committed.
 * File-backed spill mappings are NOT counted (they can be evicted to disk,
 * never OOM-kill).  When a new anon mapping would push this past the
 * watermark, it is routed to a spill file instead — or, when no spill file can
 * be made, to RAM anyway: this never rejects work, it just picks disk over
 * RAM.  A spill mapping is MAP_SHARED, and a fork()ed child does not inherit
 * it (heap_spill_no_fork): a child that keeps running rayforce code faults on
 * spilled memory rather than writing the parent's pages. */
static _Atomic(int64_t) g_anon_committed = 0;
static _Atomic(int64_t) g_anon_watermark = 0;   /* 0 = the default (heap_anon_watermark) */
static _Atomic(int64_t) g_anon_peak      = 0;   /* high-water of g_anon_committed */

/* What has been mapped, for ray_heap_relieve to learn what a statement did:
 * the number of anonymous mappings and the bytes of the direct and sys blocks
 * among them — sys blocks too small to spill (RAY_SYS_SPILL_MIN) left out —
 * and the number of mappings that went past RAM — a pool, direct or sys
 * block mapped over a spill file (the watermark's call, or a refused
 * anonymous mapping), or taken from RAM past the watermark because no spill
 * file could be made. */
static _Atomic(int64_t) g_anon_maps   = 0;
static _Atomic(int64_t) g_anon_large  = 0;
static _Atomic(int64_t) g_anon_spills = 0;
static _Atomic(int64_t) g_anon_stmt_peak = 0;   /* high-water since the last boundary */
static _Atomic(int64_t) g_spill_pools = 0;      /* spill pools mapped, all heaps */

static void heap_anon_spilled(void) {
    atomic_fetch_add_explicit(&g_anon_spills, 1, memory_order_relaxed);
}

/* Commit `bytes` of anonymous (RAM-resident) footprint and advance the peak
 * high-water.  Called from the anon-commit sites (pools, direct blocks, sys
 * blocks); file-backed spill mappings never call this (they must not count
 * toward the RAM watermark).  `mapped`: a mapping ray_heap_relieve counts —
 * a pool, a direct block, a sys block that could spill; `large`: one of the
 * last two. */
static void heap_anon_commit(int64_t bytes, bool mapped, bool large) {
    if (mapped) atomic_fetch_add_explicit(&g_anon_maps, 1, memory_order_relaxed);
    if (large) atomic_fetch_add_explicit(&g_anon_large, bytes, memory_order_relaxed);
    int64_t nv = atomic_fetch_add_explicit(&g_anon_committed, bytes,
                                            memory_order_relaxed) + bytes;
    int64_t pk = atomic_load_explicit(&g_anon_peak, memory_order_relaxed);
    while (nv > pk &&
           !atomic_compare_exchange_weak_explicit(&g_anon_peak, &pk, nv,
                                                   memory_order_relaxed,
                                                   memory_order_relaxed)) {
        /* pk reloaded with the current value on failure; retry. */
    }
    pk = atomic_load_explicit(&g_anon_stmt_peak, memory_order_relaxed);
    while (nv > pk &&
           !atomic_compare_exchange_weak_explicit(&g_anon_stmt_peak, &pk, nv,
                                                   memory_order_relaxed,
                                                   memory_order_relaxed)) {}
}

/* Threshold above which anon allocations spill to disk.  Default keeps our
 * anon footprint below the RAM the process may actually use — physical RAM,
 * or the container's cgroup limit when that is smaller (#688) — by a quarter
 * of it, at least 3 GiB and at most half.  That room is for the page cache:
 * the mapped inputs, the dirty pages of the files being written and those of
 * the spill files themselves.  Without it spilling would start only once
 * nothing was left, and under a cgroup the page cache is charged to the same
 * limit (#712). */
static int64_t heap_anon_watermark(void) {
    int64_t wm = atomic_load_explicit(&g_anon_watermark, memory_order_relaxed);
    if (wm > 0) return wm;
    int64_t lim = ray_sys_ram_limit();
    if (lim <= 0) return lim;
    int64_t room = lim / 4;
    if (room < (INT64_C(3) << 30)) room = INT64_C(3) << 30;
    if (room > lim / 2) room = lim / 2;
    return lim - room;
}
/* True if committing `bytes` more anonymous RAM would cross the watermark. */
static bool heap_anon_would_exceed(size_t bytes) {
    int64_t wm = heap_anon_watermark();
    if (wm <= 0) return false;   /* unknown RAM → keep the fast anon path */
    int64_t cur = atomic_load_explicit(&g_anon_committed, memory_order_relaxed);
    return cur + (int64_t)bytes > wm;
}

/* Locking the heap against swap.  Anonymous memory the heap maps under the
 * watermark — pools, direct blocks, large sys blocks — is locked against
 * swap-out (ray_vm_lock: mlock2 MLOCK_ONFAULT, so a page is locked as it is
 * faulted in and nothing is faulted in ahead): on a machine with swap and
 * the default swappiness the kernel otherwise moves it to swap to make room
 * for page cache — the mapped columns a query reads — and the next touch of
 * that memory waits for a swap-in, at disk speed, wherever it falls in a
 * query.  Memory past the watermark, spill files, and a process with no
 * known RAM budget are never locked.
 *
 * The bound: the bytes locked (g_locked, the mappings' sizes — what the
 * kernel charges to RLIMIT_MEMLOCK too) stay within the smaller of the
 * watermark and half the RAM limit (heap_lock_bound).  The watermark alone
 * is not enough: it is half the limit on a small machine but three quarters
 * of it on a large one, and -m may set it past physical RAM — locked, the
 * OOM killer would replace the swap.  The bound is checked and taken with
 * one atomic add, so threads mapping at once cannot overshoot it together.
 * A bound lowered later (ray_heap_set_anon_watermark) is met at the next
 * boundary, which unlocks pools until the locked bytes fit (heap_lock_trim).
 *
 * Dead memory is not kept locked where it would stay: a pool parked at a
 * boundary is unlocked, and the direct-block cache's blocks are unlocked by
 * (.sys.gc) and the idle decay (heap_unlock_idle); either is locked again
 * when it comes back into service — taken from the cache, unparked for an
 * allocation, or put back by the decay, a release or a merge
 * (heap_relock_pools).  A free block in a locked pool stays locked until its
 * pages go (pass 5, the decay), which keeps the pool one locked mapping.
 *
 * Best effort: RLIMIT_MEMLOCK — 8 or 64 MB for a user, as little as 64 KB
 * in a container, unlimited for root outside one (CAP_IPC_LOCK) — bounds it
 * too, checked here before the system call: a lock refused by the kernel is
 * not tried again until the locked bytes fall or the limit changes, since
 * each mlock2 takes the mapping lock and walks every mapping of the process.
 * What is left unlocked is counted (ray_heap_lock_skipped), refusals too
 * (ray_heap_lock_failures).  RAY_HEAP_MLOCK=0 turns locking off, read at
 * the first lock.  The RAM limit is the one read at startup: a cgroup limit
 * lowered later is not seen.  Linux
 * only: plain mlock elsewhere would fault in and wire a whole pool at once. */
#if defined(RAY_OS_LINUX)
static _Atomic(int64_t) g_locked = 0;
static _Atomic(int64_t) g_lock_failed = 0;
static _Atomic(int64_t) g_lock_skipped = 0;
static _Atomic(int64_t) g_lock_refused_at = -1;   /* g_locked at a refusal, -1: none */
static _Atomic(int64_t) g_lock_refused_lim = -1;  /* RLIMIT_MEMLOCK then */
static _Atomic(int)     g_lock_cap = -1;          /* CAP_IPC_LOCK: -1 not asked yet */

/* The most the heap locks: the smaller of the watermark and half the RAM
 * limit; 0 — nothing — where the RAM limit is not known (no runtime), and
 * the default watermark with it. */
/* Whether to lock: RAY_HEAP_MLOCK=0 turns it off, read at the first lock
 * rather than per mapping (a worker's, racing .sys.setenv). */
static _Atomic(int) g_lock_on = -1;
static bool heap_lock_enabled(void) {
    int on = atomic_load_explicit(&g_lock_on, memory_order_relaxed);
    if (on < 0) {
        const char* env = getenv("RAY_HEAP_MLOCK");
        on = (env && env[0] == '0') ? 0 : 1;
        int unset = -1;
        if (!atomic_compare_exchange_strong_explicit(&g_lock_on, &unset, on,
                                                     memory_order_relaxed,
                                                     memory_order_relaxed))
            on = unset;
    }
    return on != 0;
}

static int64_t heap_lock_bound(void) {
    int64_t lim = ray_sys_ram_limit();
    if (lim <= 0) return 0;
    int64_t wm = heap_anon_watermark();
    return wm < lim / 2 ? wm : lim / 2;
}

static void heap_lock_skip(size_t size) {
    atomic_fetch_add_explicit(&g_lock_skipped, (int64_t)size, memory_order_relaxed);
}
#endif

/* Lock anonymous mapping [p, p+size), mapped under the watermark; true if
 * it is locked now (the caller keeps that, for heap_unlocked). */
static bool heap_lock(void* p, size_t size) {
#if defined(RAY_OS_LINUX)
    if (!heap_lock_enabled()) return false;
    int64_t bound = heap_lock_bound();
    if (bound <= 0) return false;
    struct rlimit rl;
    int64_t soft = INT64_MAX;
    if (getrlimit(RLIMIT_MEMLOCK, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY)
        soft = (int64_t)rl.rlim_cur;
    int cap = atomic_load_explicit(&g_lock_cap, memory_order_relaxed);
    if (cap < 0) {
        cap = ray_os_has_ipc_lock() ? 1 : 0;
        atomic_store_explicit(&g_lock_cap, cap, memory_order_relaxed);
    }
    int64_t cur = atomic_load_explicit(&g_locked, memory_order_relaxed);
    int64_t refused = atomic_load_explicit(&g_lock_refused_at, memory_order_relaxed);
    if (refused >= 0 && cur >= refused
        && atomic_load_explicit(&g_lock_refused_lim, memory_order_relaxed) == soft) {
        heap_lock_skip(size);
        return false;
    }
    if (!cap && cur + (int64_t)size > soft) { heap_lock_skip(size); return false; }
    if (atomic_fetch_add_explicit(&g_locked, (int64_t)size, memory_order_relaxed)
        + (int64_t)size > bound) {
        atomic_fetch_sub_explicit(&g_locked, (int64_t)size, memory_order_relaxed);
        heap_lock_skip(size);
        return false;
    }
    if (!ray_vm_lock(p, size)) {
        int err = errno;
        int64_t now = atomic_fetch_sub_explicit(&g_locked, (int64_t)size,
                                                memory_order_relaxed) - (int64_t)size;
        atomic_fetch_add_explicit(&g_lock_failed, 1, memory_order_relaxed);
        heap_lock_skip(size);
        if (err == ENOMEM || err == EPERM || err == EAGAIN || err == ENOSYS) {
            atomic_store_explicit(&g_lock_refused_lim, soft, memory_order_relaxed);
            atomic_store_explicit(&g_lock_refused_at, err == ENOSYS ? 0 : now,
                                  memory_order_relaxed);
        }
        return false;
    }
    return true;
#else
    (void)p; (void)size;
    return false;
#endif
}

/* A mapping heap_lock locked is unmapped (munmap unlocks it) or unlocked:
 * take it off the books. */
static void heap_unlocked(size_t size) {
#if defined(RAY_OS_LINUX)
    atomic_fetch_sub_explicit(&g_locked, (int64_t)size, memory_order_relaxed);
#else
    (void)size;
#endif
}

/* Unlock a locked mapping that stays mapped. */
static void heap_unlock(void* p, size_t size) {
    ray_vm_unlock(p, size);
    heap_unlocked(size);
}

/* Hand back the pages of free block blk (bsize bytes) of h's pool pidx (-1:
 * a pool h does not track).  A locked pool's go through
 * ray_vm_release_block_locked, the lock kept; where that fails part way —
 * the range unlocked, or not released — the pool is unlocked whole, which
 * merges its mapping back into one rather than leaving it split, counted,
 * and the pages released plainly. */
static void heap_release_block(ray_heap_t* h, int pidx, ray_t* blk, size_t bsize) {
    if (pidx < 0) {   /* a pool h does not track: its lock unknown */
        (void)ray_vm_release_block_any(blk, bsize);
        return;
    }
    ray_pool_entry_t* pe = &h->pools[pidx];
    if (!pe->locked) { ray_vm_release_block(blk, bsize); return; }
    int r = ray_vm_release_block_locked(blk, bsize);
    if (r == 0) return;
#if defined(RAY_OS_LINUX)
    atomic_fetch_add_explicit(&g_lock_failed, 1, memory_order_relaxed);
#endif
    heap_unlock(pe->base, BSIZEOF(pe->pool_order));
    pe->locked = 0;
    if (r < 0) ray_vm_release_block(blk, bsize);
}

static void direct_cache_unlock_all(void);

/* A bound lowered under what is locked (a watermark set lower, by -m or an
 * embedding): unlock h's pools, the last mapped first, until the locked
 * bytes fit again.  Called at the boundary and by the idle decay. */
static void heap_lock_trim(ray_heap_t* h) {
#if defined(RAY_OS_LINUX)
    /* No known RAM budget: nothing is bound, so nothing is over it (bytes a
     * gone runtime's leaked heap left locked are not). */
    if (ray_sys_ram_limit() <= 0) return;
    int64_t bound = heap_lock_bound();
    if (atomic_load_explicit(&g_locked, memory_order_relaxed) <= bound) return;
    /* The cache's blocks first: dead memory.  What live direct and sys
     * blocks hold stays locked until they are freed — the heap keeps no list
     * of them to unlock. */
    direct_cache_unlock_all();
    for (uint32_t p = h->pool_count; p-- > 0; ) {
        if (atomic_load_explicit(&g_locked, memory_order_relaxed) <= bound) return;
        ray_pool_entry_t* pe = &h->pools[p];
        if (!pe->locked) continue;
        heap_unlock(pe->base, BSIZEOF(pe->pool_order));
        pe->locked = 0;
    }
#else
    (void)h;
#endif
}

bool ray_heap_set_lock(bool on) {
#if defined(RAY_OS_LINUX)
    bool was = heap_lock_enabled();
    atomic_store_explicit(&g_lock_on, on ? 1 : 0, memory_order_relaxed);
    return was;
#else
    (void)on;
    return false;
#endif
}

int64_t ray_heap_locked_bytes(void) {
#if defined(RAY_OS_LINUX)
    return atomic_load_explicit(&g_locked, memory_order_relaxed);
#else
    return 0;
#endif
}

int64_t ray_heap_lock_failures(void) {
#if defined(RAY_OS_LINUX)
    return atomic_load_explicit(&g_lock_failed, memory_order_relaxed);
#else
    return 0;
#endif
}

int64_t ray_heap_lock_skipped(void) {
#if defined(RAY_OS_LINUX)
    return atomic_load_explicit(&g_lock_skipped, memory_order_relaxed);
#else
    return 0;
#endif
}

/* A boundary far from the watermark visits the heaps for the spill pools
 * alone (ray_heap_relieve) — to park the empty ones, discard their pages and
 * age them — so at most this often: a stream of small statements (a
 * server's) would otherwise walk every worker heap each time, 13-14 µs a
 * statement at 16 workers.  A new watermark visits at the next boundary. */
#define RAY_FAR_VISIT_MS 100
static _Atomic(int64_t) g_far_visit_ms = INT64_MIN / 2;

int64_t ray_heap_anon_committed(void) {
    return atomic_load_explicit(&g_anon_committed, memory_order_relaxed);
}
int64_t ray_heap_anon_peak(void) {
    return atomic_load_explicit(&g_anon_peak, memory_order_relaxed);
}
int64_t ray_heap_anon_watermark(void) {
    return heap_anon_watermark();
}
int64_t ray_heap_mem_budget(void) {
    int64_t wm = atomic_load_explicit(&g_anon_watermark, memory_order_relaxed);
    return wm > 0 ? wm : ray_sys_ram_limit();
}
/* A new budget: the next boundary visits the heaps. */
void ray_heap_set_anon_watermark(int64_t bytes) {
    atomic_store_explicit(&g_anon_watermark, bytes < 0 ? 0 : bytes,
                          memory_order_relaxed);
    atomic_store_explicit(&g_far_visit_ms, INT64_MIN / 2, memory_order_relaxed);
}

static size_t direct_cache_bytes_now(void);

/* Committed anonymous bytes the calling thread can allocate again without
 * committing more: the free blocks on its heap's freelists that lie in
 * anonymous pools (a spill pool's are not RAM), and the blocks the direct
 * cache holds, which it gives up under watermark pressure.  Walks the
 * freelists: for a planner sizing a working set, not for hot paths. */
int64_t ray_heap_anon_reusable(void) {
    int64_t bytes = (int64_t)direct_cache_bytes_now();
    ray_heap_t* h = ray_tl_heap;
    if (!h) return bytes;
    bool backed = false;
    for (uint32_t i = 0; i < h->pool_count; i++)
        if (h->pools[i].backed) { backed = true; break; }
    for (int ord = RAY_ORDER_MIN; ord <= RAY_HEAP_MAX_ORDER; ord++) {
        if (!(h->avail & (1ULL << ord))) continue;
        ray_fl_head_t* fh = &h->freelist[ord];
        for (ray_t* blk = fh->fl_next; blk != (ray_t*)fh; blk = blk->fl_next) {
            if (backed) {
                int pi = heap_find_pool(h, blk);
                if (pi < 0 || h->pools[pi].backed) continue;
            }
            bytes += (int64_t)BSIZEOF(ord);
        }
    }
    return bytes;
}

ray_heap_t* ray_heap_registry[RAY_HEAP_REGISTRY_SIZE];

/* Serializes registry slot writes (register / unregister) and the
 * abandoned-heap LIFO.  Workers wake on the shutdown signal together and
 * leave their heaps CONCURRENTLY, so those two structures need one owner at
 * a time.  Spinlock matches the dfd_lock pattern above; held only across the
 * short critical sections, never across munmap or syscalls.
 *
 * The free path deliberately does NOT take this lock: it only READS a
 * registry slot, and a heap in the registry is never freed while a thread
 * could still be freeing into it (see ray_heap_abandon). */
/* Every worker of a pool takes it as the pool is freed (ray_heap_abandon),
 * all at once.  A waiter retries the exchange only once a plain read sees
 * the lock free, with a CPU pause between reads and a yield every 1024: a
 * waiter that kept exchanging would keep the holder's release from landing
 * on a busy machine (under ThreadSanitizer it never landed, #2518).
 * Acquire on the exchange that takes it, release on the store that frees
 * it, as before; the reads in between order nothing. */
static _Atomic(int) ray_registry_lock_flag = 0;
static void ray_registry_lock(void) {
    while (atomic_exchange_explicit(&ray_registry_lock_flag, 1, memory_order_acquire)) {
        uint32_t spins = 0;
        while (atomic_load_explicit(&ray_registry_lock_flag, memory_order_relaxed)) {
            RAY_CPU_RELAX();
            if (++spins % 1024 == 0) sched_yield();
        }
    }
}
static void ray_registry_unlock(void) { atomic_store_explicit(&ray_registry_lock_flag, 0, memory_order_release); }

/* Pending-merge queue head (lock-free LIFO) */
_Atomic(ray_heap_t*) ray_heap_pending_merge = NULL;

static int heap_id_acquire(void) {
    uint64_t start = atomic_fetch_add_explicit(&g_heap_id_cursor, 1,
                                                memory_order_relaxed);
    for (uint64_t off = 0; off < RAY_HEAP_ID_WORDS; off++) {
        uint64_t idx = (start + off) % RAY_HEAP_ID_WORDS;
        uint64_t word = atomic_load_explicit(&g_heap_id_bitmap[idx],
                                              memory_order_relaxed);
        while (~word != 0ULL) {
            uint64_t free_bits = ~word;
            uint64_t bit = (uint64_t)__builtin_ctzll(free_bits);
            uint64_t mask = 1ULL << bit;
            uint64_t new_word = word | mask;
            if (atomic_compare_exchange_weak_explicit(
                    &g_heap_id_bitmap[idx], &word, new_word,
                    memory_order_acq_rel, memory_order_relaxed)) {
                return (int)(idx * 64 + bit);
            }
            /* CAS failed — word updated, retry with new value */
        }
    }
    return -1;  /* pool exhausted */
}

static void heap_id_release(int id) {
    if (id < 0 || id >= (int)RAY_HEAP_ID_BITS) return;
    uint64_t idx = (uint64_t)id >> 6;
    uint64_t bit = (uint64_t)id & 63ULL;
    uint64_t mask = ~(1ULL << bit);
    atomic_fetch_and_explicit(&g_heap_id_bitmap[idx], mask,
                               memory_order_release);
}

/* --------------------------------------------------------------------------
 * Parallel flag
 * -------------------------------------------------------------------------- */
_Atomic(uint32_t) ray_parallel_flag = 0;

/* --------------------------------------------------------------------------
 * Helpers
 * -------------------------------------------------------------------------- */

static uint8_t ceil_log2(size_t n) {
    if (n <= 1) return 0;
    return (uint8_t)(64 - __builtin_clzll(n - 1));
}

uint8_t ray_order_for_size(size_t data_size) {
    if (data_size > SIZE_MAX - 32) return RAY_HEAP_MAX_ORDER + 1;
    size_t total = data_size + 32;  /* 32B ray_t header (no prefix) */
    uint8_t k = ceil_log2(total);
    if (k < RAY_ORDER_MIN) k = RAY_ORDER_MIN;
    return k;
}

/* --------------------------------------------------------------------------
 * Pool management
 *
 * Self-aligned pools: pool base = ptr & ~(pool_size - 1).
 * First min-block (64B at offset 0) reserved for pool header.
 * Remaining space split via cascading buddy split.
 *
 * For oversized blocks (order > POOL_ORDER), pool_order = order + 1
 * so the cascading split produces a right-half block of the needed order.
 * -------------------------------------------------------------------------- */

static bool heap_add_pool(ray_heap_t* h, uint8_t order);
static bool heap_unpark(ray_heap_t* h, bool spill, bool relock);
static void heap_unpark_all(ray_heap_t* h);
static bool heap_make_room(size_t bytes);
static int64_t heap_decay_threshold_ms(void);
static void heap_abandon_pools(ray_heap_t* h);
static int64_t heap_release_free_pages(ray_heap_t* h);

/* --------------------------------------------------------------------------
 * Freelist operations (circular sentinel via fl_prev/fl_next)
 *
 * Each freelist[order] is a ray_fl_head_t sentinel. fl_remove() unlinks a
 * block from ANY circular list without needing the head pointer — enabling
 * safe cross-heap buddy coalescing.
 * -------------------------------------------------------------------------- */

/* The type a block carries while a freelist holds it (#2133).  A count of 0
 * does not say a block is free: one whose last reference another thread is
 * dropping reads 0 between ray_release_last and ray_free_node's store of 1,
 * while that thread still reads and writes it, and it then goes to its
 * owner's foreign list.  Merging it there corrupted the freelists and
 * handed the block out twice.  No object has this type (an atom's is a
 * negated vector type, -127 at the least), heap_insert_block sets it beside
 * the order, and a block leaves a freelist only to be allocated, which
 * clears the header, or to merge into a free block, inside which nothing
 * reads it.  The pool header block has type 0.  So the type alone tells a
 * free block, and the order and type are read as one 16-bit field: one
 * load and compare where the count and the order took two. */
#define RAY_FREE_TYPE ((int8_t)INT8_MIN)
_Static_assert(offsetof(ray_t, type) == offsetof(ray_t, order) + 1,
               "order and type are one 16-bit field for the free check");

/* Is b a block of `order` on a freelist?  b is a block's start: a buddy
 * address always is.  Only the heap's own thread inserts blocks, and no
 * thread writes the order or type of a block it is releasing. */
RAY_INLINE bool heap_block_free(const ray_t* b, uint8_t order) {
    const uint8_t want[2] = { order, (uint8_t)RAY_FREE_TYPE };
    uint16_t got, w;
    memcpy(&got, &b->order, sizeof got);
    memcpy(&w, want, sizeof w);
    return got == w;
}

RAY_INLINE void heap_insert_block(ray_heap_t* h, ray_t* blk, uint8_t order) {
    dfd_add(blk);
    ray_fl_head_t* head = &h->freelist[order];
    ray_t* first = head->fl_next;
    blk->fl_prev = (ray_t*)head;
    blk->fl_next = first;
    first->fl_prev = blk;
    head->fl_next = blk;
    ray_atomic_store(&blk->rc, 0);  /* free marker */
    blk->order = order;
    blk->type  = RAY_FREE_TYPE;     /* on a freelist: see heap_block_free */
    /* Free-block AGE (page-release aging, see GC pass 5).  `attrs` is dead
     * state while a block is free — splits already leave garbage here and
     * every allocation rewrites the header — so it carries the number of
     * GC passes this block has survived on a freelist.  Reset on every
     * insert (fresh free, coalesce, split). */
    blk->attrs = 0;
    h->avail |= (1ULL << order);
}

RAY_INLINE void heap_split_block(ray_heap_t* h, ray_t* blk,
                                uint8_t target_order, uint8_t block_order) {
    while (block_order > target_order) {
        block_order--;
        ray_t* buddy = (ray_t*)((char*)blk + BSIZEOF(block_order));
        buddy->mmod  = 0;
        buddy->order = block_order;
        heap_insert_block(h, buddy, block_order);
    }
}

/* --------------------------------------------------------------------------
 * Coalescing: merge block with buddies up to pool_order
 *
 * The pool header at offset 0 has type 0, never RAY_FREE_TYPE, so the
 * buddy check (heap_block_free) always fails at the header. Safe sentinel.
 * -------------------------------------------------------------------------- */

static void heap_coalesce(ray_heap_t* h, ray_t* blk,
                          uintptr_t pool_base, uint8_t pool_order) {
    dfd_remove(blk);
    uint8_t order = blk->order;

    /* During parallel execution, coalesce only same-pool buddies owned by
     * THIS heap.  blk is local (this path runs only for local frees), and
     * buddies stay in-pool (ray_buddy_of XORs within the pool), so a free
     * buddy lives only on our own freelist — which only we touch during
     * parallel.  heap_block_free excludes in-flight cross-thread frees.  The
     * heap_id guard is belt-and-suspenders against unexpected aliasing. */
    if (atomic_load_explicit(&ray_parallel_flag, memory_order_relaxed) != 0) {
        for (;; order++) {
            if (order >= pool_order) break;
            ray_t* buddy = ray_buddy_of(blk, order, pool_base);
            if (!heap_block_free(buddy, order)) break;
            ray_pool_hdr_t* bphdr = ray_pool_of(buddy);
            if (!bphdr || bphdr->heap_id != h->id) break;
            fl_remove(buddy);
            dfd_remove(buddy);
            if (fl_empty(&h->freelist[order]))
                h->avail &= ~(1ULL << order);
            blk = (buddy < blk) ? buddy : blk;
        }
        heap_insert_block(h, blk, order);
        return;
    }

    for (;; order++) {
        if (order >= pool_order) break;

        ray_t* buddy = ray_buddy_of(blk, order, pool_base);
        __builtin_prefetch(buddy, 0, 1);

        if (!heap_block_free(buddy, order)) break;

        fl_remove(buddy);
        if (fl_empty(&h->freelist[order]))
            h->avail &= ~(1ULL << order);

        blk = (buddy < blk) ? buddy : blk;
    }

    heap_insert_block(h, blk, order);
}

/* --------------------------------------------------------------------------
 * heap_add_pool implementation
 * -------------------------------------------------------------------------- */

/* The pools of a heap grow with it.  A heap holds at most RAY_MAX_POOLS
 * pools, and with every pool the standard 32 MB that count was a ceiling of
 * 16 GB of small blocks per heap, whatever RAM and disk had left: a query
 * whose small blocks outgrew it (a boxed cell per row over 100M rows)
 * spilled pool after pool and then failed a 16-byte allocation at the
 * count, an `oom` with the disk half empty.  Now the first
 * HEAP_POOL_GROW_EVERY pools are standard, the next that many twice the
 * size, and so on for HEAP_POOL_GROW_MAX doublings (512 MB): the count then
 * holds ~158 GB.  The doublings stop there because ray_pool_of finds a
 * block's pool by walking 32 MB strides down to the header — up to 16 for
 * a 512 MB pool, a fast path for the standard pool only — and because a
 * pool past the watermark is a spill file of its size, preallocated.
 * Nothing on the allocation or free path changes: the orders are read when
 * a pool is added.  The test seam sets the count and the growth. */
#define HEAP_POOL_GROW_EVERY 64u
#define HEAP_POOL_GROW_MAX   4u
static _Atomic(uint32_t) g_pool_max        = RAY_MAX_POOLS;
static _Atomic(uint32_t) g_pool_grow_every = HEAP_POOL_GROW_EVERY;
static _Atomic(uint32_t) g_pool_grow_max   = HEAP_POOL_GROW_MAX;
#ifdef DEBUG
void ray_heap_test_pool_growth(uint32_t max_pools, uint32_t grow_every, uint32_t grow_max) {
    atomic_store_explicit(&g_pool_max, max_pools ? max_pools : RAY_MAX_POOLS, memory_order_relaxed);
    atomic_store_explicit(&g_pool_grow_every, grow_every ? grow_every : HEAP_POOL_GROW_EVERY, memory_order_relaxed);
    atomic_store_explicit(&g_pool_grow_max, grow_max == UINT32_MAX ? HEAP_POOL_GROW_MAX : grow_max, memory_order_relaxed);
}
static _Atomic(uint32_t) g_pool_refuse_over = 0;   /* 0: off */
void ray_heap_test_pool_refuse(uint8_t max_order) {
    atomic_store_explicit(&g_pool_refuse_over, max_order, memory_order_relaxed);
}
static bool heap_pool_refused_for_test(uint8_t pool_order) {
    uint32_t max = atomic_load_explicit(&g_pool_refuse_over, memory_order_relaxed);
    return max && pool_order > max;
}
#else
#define heap_pool_refused_for_test(pool_order) ((void)(pool_order), false)
#endif
/* The order of the pool a heap of pool_count pools adds for a block of
 * `order`: a block of a pool's own order or more takes a pool one order
 * larger (its header and the block), a smaller one a standard pool grown by
 * the heap's doublings so far. */
static uint8_t heap_pool_order_for(const ray_heap_t* h, uint8_t order) {
    if (order >= RAY_HEAP_POOL_ORDER) return (uint8_t)(order + 1);
    uint32_t every = atomic_load_explicit(&g_pool_grow_every, memory_order_relaxed);
    uint32_t k = h->pool_count / (every ? every : 1);
    uint32_t cap = atomic_load_explicit(&g_pool_grow_max, memory_order_relaxed);
    if (k > cap) k = cap;
    return (uint8_t)(RAY_HEAP_POOL_ORDER + k);
}

static bool heap_add_pool(ray_heap_t* h, uint8_t order) {
    if (h->pool_count >= atomic_load_explicit(&g_pool_max, memory_order_relaxed)) return false;

    uint8_t pool_order = heap_pool_order_for(h, order);

    if (pool_order > RAY_HEAP_MAX_ORDER) return false;
    size_t pool_size = BSIZEOF(pool_order);

    void* mem = NULL;
    int   swap_fd  = -1;
    char* swap_path = NULL;
    /* A grown pool that neither RAM nor a spill file can hold is tried
     * once more at the standard size: a block that fits a 32 MB pool is not
     * refused for the 512 MB one the heap's growth asked for. */
    bool grown = order < RAY_HEAP_POOL_ORDER && pool_order > RAY_HEAP_POOL_ORDER;
    bool over;
retry:
    /* Proactively back this pool with a disk spill file if an anon mapping
     * would push our RAM footprint past the watermark — a file-backed pool
     * can't be OOM-killed.  Otherwise take the fast anon path (and still fall
     * back to a spill file below if the kernel refuses the mapping). */
    over = heap_anon_would_exceed(pool_size);
    if (heap_pool_refused_for_test(pool_order)) goto refused;
    if (!over)
        mem = ray_vm_alloc_aligned(pool_size, pool_size);

#if !RAY_HEAP_FILE_SPILL
    /* No spill files here: past the watermark the pool comes from RAM. */
    if (!mem && over) mem = ray_vm_alloc_aligned(pool_size, pool_size);
refused:
    if (!mem && grown) {
        grown = false;
        pool_order = RAY_HEAP_POOL_ORDER;
        pool_size = BSIZEOF(pool_order);
        goto retry;
    }
    if (!mem) return false;
#else
    if (!mem) do {
        /* Anonymous mmap refused — usually means RAM+swap can't satisfy
         * pool_size right now.  Fall back to file-backed mmap: create a
         * tempfile in h->swap_path, reserve `pool_size` bytes of disk
         * blocks (so writes won't SIGBUS later on disk-full), then map
         * the file at a self-aligned address using the anonymous-VM
         * reservation trick — no over-allocation of file or disk. */
        static _Atomic uint64_t swap_counter = 0;
        uint64_t cnt = atomic_fetch_add_explicit(&swap_counter, 1, memory_order_relaxed);

        size_t plen = strlen(h->swap_path);
        size_t need = plen + 64;  /* room for "rayheap_<pid>_<heap>_<cnt>.dat" */
        swap_path = (char*)ray_sys_alloc(need);
        if (!swap_path) break;
        snprintf(swap_path, need, "%srayheap_%d_%u_%llu.dat",
                 h->swap_path, (int)getpid(), (unsigned)h->id,
                 (unsigned long long)cnt);

        /* Close-on-exec, as every spill file: a child of .sys.exec would
         * otherwise hold the unlinked file — its pages, dirty ones written
         * back — for as long as it runs, past the pool's unmapping. */
        swap_fd = open(swap_path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (swap_fd < 0) {
            ray_sys_free(swap_path);
            swap_path = NULL;
            break;
        }

        /* Reserve EXACTLY pool_size bytes of disk blocks AND grow the
         * file to pool_size.  Crucial that the file is empty (EOF=0)
         * when this runs: macOS F_PREALLOCATE with F_PEOFPOSMODE
         * extends past the current EOF, so doing this before any other
         * ftruncate keeps the reservation == pool_size, not 2x.  ENOSPC
         * here surfaces as a clean false return -> ray_alloc NULL ->
         * ray_error("oom") at the wrapper layer. */
        if (heap_preallocate(swap_fd, 0, (off_t)pool_size) != 0) {
            close(swap_fd);
            unlink(swap_path);
            ray_sys_free(swap_path);
            swap_fd = -1;
            swap_path = NULL;
            break;
        }

        /* Reserve 2*pool_size of address space anonymously to guarantee
         * a self-aligned subrange exists.  PROT_NONE is enough — we
         * never read/write the anon mapping; it just holds the address
         * range so the kernel won't hand it out to a concurrent mmap.
         * After computing the aligned subrange, free the slack and
         * MAP_FIXED the file-backed mapping over the kept region. */
        size_t reserve_size = pool_size + pool_size;
        void* anon = mmap(NULL, reserve_size, PROT_NONE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (anon == MAP_FAILED) {
            close(swap_fd);
            unlink(swap_path);
            ray_sys_free(swap_path);
            swap_fd = -1;
            swap_path = NULL;
            break;
        }

        uintptr_t addr    = (uintptr_t)anon;
        uintptr_t aligned = (addr + pool_size - 1) & ~(pool_size - 1);
        if (aligned > addr)
            munmap(anon, aligned - addr);
        uintptr_t end         = addr + reserve_size;
        uintptr_t aligned_end = aligned + pool_size;
        if (end > aligned_end)
            munmap((void*)aligned_end, end - aligned_end);

        /* MAP_FIXED replaces the kept anon mapping atomically with the
         * file-backed one.  No address-space race since the kept range
         * is still anon-reserved at this point. */
        void* mapped = mmap((void*)aligned, pool_size,
                            PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_FIXED, swap_fd, 0);
        if (mapped == MAP_FAILED) {
            munmap((void*)aligned, pool_size);
            close(swap_fd);
            unlink(swap_path);
            ray_sys_free(swap_path);
            swap_fd = -1;
            swap_path = NULL;
            break;
        }
        heap_spill_no_fork(mapped, pool_size);

        /* Count the swap-backed pool as committed working set — it is a RAM
         * substitute with preallocated blocks, not an evictable file cache.
         * The PROT_NONE reserve + slack trims above are transient and stay
         * uncounted.  Freed via ray_vm_free (which subtracts) at pool teardown. */
        ray_sys_track_add((int64_t)pool_size);
        mem = (void*)aligned;

        /* Unlink now that the mapping holds the inode: the file keeps its
         * blocks until the last mapping goes away, and the kernel reclaims
         * them on munmap or on process exit, whichever comes first.  Doing
         * it here rather than at teardown means no path out of this heap
         * can strand the file — a worker that abandons its heap for reuse
         * never runs a teardown at all. */
        unlink(swap_path);
        ray_sys_free(swap_path);
        swap_path = NULL;
    } while (0);
    /* No spill file (no writable spill directory, disk full): RAM past the
     * watermark rather than failing the allocation. */
    if (!mem && over) mem = ray_vm_alloc_aligned(pool_size, pool_size);
refused:
    if (!mem && grown) {
        grown = false;
        pool_order = RAY_HEAP_POOL_ORDER;
        pool_size = BSIZEOF(pool_order);
        goto retry;
    }
    if (!mem) return false;
#endif /* RAY_HEAP_FILE_SPILL */

    /* --- Write pool header at offset 0 --- */
    ray_t* hdr_block = (ray_t*)mem;
    memset(hdr_block, 0, BSIZEOF(RAY_ORDER_MIN));
    hdr_block->mmod  = 0;
    hdr_block->order = RAY_ORDER_MIN;
    hdr_block->len   = RAY_POOL_HDR_LEN;  /* the signature's length (ray_pool_hdr_valid) */
    ray_atomic_store(&hdr_block->rc, 1);  /* sentinel: never free */

    ray_pool_hdr_t* hdr = (ray_pool_hdr_t*)hdr_block;  /* overlay on aux */
    hdr->heap_id    = h->id;
    hdr->pool_order = pool_order;
    hdr->magic      = RAY_POOL_HDR_MAGIC;
    hdr->vm_base    = mem;  /* on POSIX, same as aligned base */

    /* --- Cascading split: split from pool_order down to RAY_ORDER_MIN.
     *     Right half of each split → freelist.
     *     Leftmost min-block = pool header (already set, rc=1). --- */
    for (uint8_t o = pool_order; o > RAY_ORDER_MIN; o--) {
        ray_t* right = (ray_t*)((char*)mem + BSIZEOF(o - 1));
        right->mmod  = 0;
        right->order = (uint8_t)(o - 1);
        heap_insert_block(h, right, (uint8_t)(o - 1));
    }

    /* --- Track pool --- */
    h->pools[h->pool_count] = (ray_pool_entry_t){
        .base       = mem,
        .pool_order = pool_order,
        .backed     = (swap_fd >= 0) ? 1 : 0,
        .swap_fd    = swap_fd,
        .swap_path  = swap_path,  /* NULL when not backed */
    };
    if (swap_fd < 0 && !over)   /* under the watermark: locked against swap-out */
        h->pools[h->pool_count].locked = heap_lock(mem, pool_size) ? 1 : 0;
    h->pool_count++;

    if (swap_fd < 0)   /* anonymous pool: counts toward the RAM watermark */
        heap_anon_commit((int64_t)pool_size, true, false);
    else
        atomic_fetch_add_explicit(&g_spill_pools, 1, memory_order_relaxed);
    if (over || swap_fd >= 0) {
        heap_anon_spilled();
        h->spilled = 1;
    }

    return true;
}

/* --------------------------------------------------------------------------
 * Slab cache flush (with coalescing for GC effectiveness)
 * -------------------------------------------------------------------------- */

static void heap_flush_slabs(ray_heap_t* h) {
    for (int i = 0; i < RAY_SLAB_ORDERS; i++) {
        while (h->slabs[i].count > 0) {
            ray_t* blk = h->slabs[i].stack[--h->slabs[i].count];
            dfd_remove(blk);
            int pidx = heap_find_pool(h, blk);
            uintptr_t pb;
            uint8_t po;
            if (pidx >= 0) {
                pb = (uintptr_t)h->pools[pidx].base;
                po = h->pools[pidx].pool_order;
            } else {
                ray_pool_hdr_t* phdr = ray_pool_of(blk);
                if (!phdr) continue;
                pb = (uintptr_t)phdr;
                po = phdr->pool_order;
            }
            heap_coalesce(h, blk, pb, po);
        }
    }
}

/* --------------------------------------------------------------------------
 * Foreign-list drain (owner side)
 *
 * Every block on h->foreign is OWNED BY h: a cross-thread free routes the
 * block to its owner rather than parking it on the freeing heap (see the
 * foreign path in ray_free).  So the drain needs no pool-header lookup for
 * ownership, no registry access, and no "are the workers idle?" gate — it
 * takes the whole list with one exchange and coalesces into its own
 * freelists, which no other thread touches.
 *
 * The acquire on the exchange pairs with the release on the pusher's CAS,
 * so the block contents written before the push are visible here.
 * -------------------------------------------------------------------------- */

static void heap_drain_foreign(ray_heap_t* h) {
    ray_t* blk = atomic_exchange_explicit(&h->foreign, NULL,
                                          memory_order_acquire);
    while (blk) {
        ray_t* next = blk->fl_next;
        int pidx = heap_find_pool(h, blk);
        uintptr_t pb;
        uint8_t po;
        if (pidx >= 0) {
            pb = (uintptr_t)h->pools[pidx].base;
            po = h->pools[pidx].pool_order;
        } else {
            /* h owns the block but does not track its pool — only reachable
             * through ray_heap_merge's RAY_MAX_POOLS overflow, which rewrites
             * the header's heap_id without room for the pool entry. */
            ray_pool_hdr_t* phdr = ray_pool_of(blk);
            if (!phdr) { blk = next; continue; }
            pb = (uintptr_t)phdr;
            po = phdr->pool_order;
            /* Adopted from a heap that left the registry while its pools
             * were still mapped (ray_heap_push_pending).  We never charged
             * the allocation, so there is nothing to take off our books —
             * unlike the merge-overflow case above, where the header was
             * rewritten to name us. */
            if (phdr->heap_id != h->id) {
                heap_coalesce(h, blk, pb, po);
                blk = next;
                continue;
            }
        }
        RAY_STAT(h->stats.bytes_allocated -= BSIZEOF(blk->order));
        heap_coalesce(h, blk, pb, po);
        blk = next;
    }
}

/* --------------------------------------------------------------------------
 * Owned-reference helpers
 * -------------------------------------------------------------------------- */

static bool ray_atom_str_is_sso(const ray_t* s) {
    if (s->slen >= 1 && s->slen <= 7) return true;
    if (s->slen == 0 && s->obj == NULL) return true;
    return false;
}

static bool ray_atom_owns_obj(const ray_t* v) {
    if (v->type == -RAY_GUID) return v->obj != NULL;
    if (v->type == -RAY_STR) return !ray_atom_str_is_sso(v);
    return false;
}

/* Forced inline: ray_free_node has two inlined copies (the per-node free
 * and the free walk's leaf child), and a leaf free must not pay a call
 * here to learn it owns nothing. */
RAY_INLINE void ray_release_owned_refs(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return;

    if (ray_is_atom(v)) {
        if (v->type == RAY_LAMBDA) {
            /* Lambda stores params/body/bytecode/constants plus optional
             * nfo/debug/closure owned references in ray_data. */
            ray_t** slots = (ray_t**)ray_data(v);
            for (int i = 0; i < 4; i++) {
                if (slots[i] && !RAY_IS_ERR(slots[i]))
                    ray_release(slots[i]);
            }
            /* Release optional debug info slots */
            if (LAMBDA_NFO(v)) ray_release(LAMBDA_NFO(v));
            if (LAMBDA_DBG(v)) ray_release(LAMBDA_DBG(v));
            if (LAMBDA_CLOSURE(v)) ray_release(LAMBDA_CLOSURE(v));
            if (LAMBDA_CAPROWS(v)) ray_release(LAMBDA_CAPROWS(v));
            return;
        }
        if (v->type == RAY_LAZY) {
            ray_graph_t* g = RAY_LAZY_GRAPH(v);
            if (g == RAY_LAZY_G_SETTLED && RAY_LAZY_OP(v))       /* its kept result (graph.c) */
                ray_release((ray_t*)RAY_LAZY_OP(v));
            else if (g == RAY_LAZY_G_FAILED && RAY_LAZY_OP(v))   /* its kept error */
                ray_error_free((ray_t*)RAY_LAZY_OP(v));
            else if (g && !RAY_LAZY_G_STATE(g))
                ray_graph_free(g);
            if (RAY_LAZY_G_STATE(g)) RAY_LAZY_OP(v) = NULL;
            RAY_LAZY_GRAPH(v) = NULL;
            if (v->attrs & RAY_LAZY_COLREF) {           /* a column reference holds its table */
                ray_t** tp = (ray_t**)ray_data(v);
                if (*tp) { ray_release(*tp); *tp = NULL; }
            }
            return;
        }
        /* I64 atom tagged as an HNSW handle owns a ray_hnsw_t — free it
         * when the atom's rc drops to zero so rebindings and scope-exit
         * don't leak the (potentially large) index graph. */
        if (v->type == -RAY_I64 && (v->attrs & RAY_ATTR_HNSW)) {
            ray_hnsw_t* idx = (ray_hnsw_t*)(uintptr_t)v->i64;
            if (idx) ray_hnsw_free(idx);
            v->i64 = 0;
            v->attrs &= (uint8_t)~RAY_ATTR_HNSW;
            return;
        }
        /* I64 atom tagged as a graph handle owns a ray_rel_t (CSR) — free
         * it on rc→0 so users don't leak when rebinding or going out of
         * scope without an explicit (.graph.free h). */
        if (v->type == -RAY_I64 && (v->attrs & RAY_ATTR_GRAPH)) {
            ray_rel_t* rel = (ray_rel_t*)(uintptr_t)v->i64;
            if (rel) ray_rel_free(rel);
            v->i64 = 0;
            v->attrs &= (uint8_t)~RAY_ATTR_GRAPH;
            return;
        }
        /* I64 atom tagged as an embedding model holds one reference to it. */
        if (v->type == -RAY_I64 && (v->attrs & RAY_ATTR_EMBMODEL)) {
            ray_embmodel_release((ray_embmodel_t*)(uintptr_t)v->i64);
            v->i64 = 0;
            v->attrs &= (uint8_t)~RAY_ATTR_EMBMODEL;
            return;
        }
        /* I64 atom tagged as a Datalog program owns the program block.  The
         * explicit dl-free path clears the tag and pointer after early
         * release, so scope cleanup does not free the program a second time. */
        if (v->type == -RAY_I64 && (v->attrs & RAY_ATTR_DLPROG)) {
            dl_program_free((dl_program_t*)(uintptr_t)v->i64);
            v->i64 = 0;
            v->attrs &= (uint8_t)~RAY_ATTR_DLPROG;
            return;
        }
        if (ray_atom_owns_obj(v) && v->obj && !RAY_IS_ERR(v->obj))
            ray_release(v->obj);
        return;
    }

    if (v->attrs & RAY_ATTR_SLICE) {
        if (v->slice_parent && !RAY_IS_ERR(v->slice_parent))
            ray_release(v->slice_parent);
        return;
    }

    /* RAY_INDEX block: release per-kind payload children + saved-aux
     * pointers.  Must run before the LIST/TABLE compound checks below
     * (which would mistreat the data[] payload as child pointers). */
    if (v->type == RAY_INDEX) {
        ray_index_t* ix = ray_index_payload(v);
        ray_index_release_payload(ix);
        ray_index_release_saved(ix);
        return;
    }

    if (v->type == RAY_ENCCOL) {
        ray_enccol_payload_release(v);
        return;
    }

    /* Vector with attached index: aux[0..7] holds an owning ref to the
     * index ray_t.  Bytes 8-15 are NOT displaced into the index for a
     * STR or SYM parent — attach_finalize leaves the pool or domain
     * pointer in place there (ops/idxop.c, and the layout note in
     * rayforce.h), and ray_index_release_saved is a no-op.  So the ref
     * taken when that pool or domain was attached is still this
     * vector's to drop, exactly as for an unindexed one. */
    if (v->attrs & RAY_ATTR_HAS_INDEX) {
        /* A mmap-resident index (mmod==1) is a PASSENGER in this column's file
         * mapping — the column's single munmap frees it.  Releasing it here
         * would ray_free it and munmap a sub-region of the mapping.  Only a
         * heap-built index (mmod==0) is released by pointer. */
        if (v->index && !RAY_IS_ERR(v->index) && v->index->mmod != 1)
            ray_release(v->index);
        /* Fall through to the STR / SYM arms below rather than repeating
         * them: the pool or domain is still at bytes 8-15 either way, and a
         * second copy of this dispatch is the drift this whole change is
         * about. */
    }

    if (v->type == RAY_STR && v->str_pool && !RAY_IS_ERR(v->str_pool)) {
        /* Return rather than fall through, the way the SYM arm below does:
         * a mapped column's pool owns the region they share, so this
         * release can be the one that unmaps the page `v` sits on.  None
         * of the checks after this one apply to a STR vec anyway. */
        ray_release(v->str_pool);
        return;
    }

    /* RAY_SYM vec: drop the resolution-domain ref (aux bytes 8-15).
     * No-op for the immortal runtime singleton — the common case. */
    if (v->type == RAY_SYM && v->sym_domain) {
        ray_sym_domain_release(v->sym_domain);
        return;
    }

    if (RAY_IS_PARTED(v->type)) {
        int64_t n_segs = v->len;
        ray_t** segs = (ray_t**)ray_data(v);
        for (int64_t i = 0; i < n_segs; i++) {
            if (segs[i] && !RAY_IS_ERR(segs[i]))
                ray_release(segs[i]);
        }
        return;
    }

    if (v->type == RAY_MAPCOMMON) {
        ray_t** ptrs = (ray_t**)ray_data(v);
        if (ptrs[0] && !RAY_IS_ERR(ptrs[0])) ray_release(ptrs[0]);
        if (ptrs[1] && !RAY_IS_ERR(ptrs[1])) ray_release(ptrs[1]);
        return;
    }

    if (v->type == RAY_TABLE || v->type == RAY_DICT) {
        ray_t** slots = (ray_t**)ray_data(v);
        if (slots[0] && !RAY_IS_ERR(slots[0])) ray_release(slots[0]);
        if (slots[1] && !RAY_IS_ERR(slots[1])) ray_release(slots[1]);   /* plain-table */
        return;
    }

    if (v->type == RAY_LIST) {
        ray_t** ptrs = (ray_t**)ray_data(v);
        for (int64_t i = 0; i < v->len; i++) {
            ray_t* child = ptrs[i];
            if (child && !RAY_IS_ERR(child)) ray_release(child);
        }
    }
}

bool ray_retain_owned_refs(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return true;

    if (ray_is_atom(v)) {
        if (v->type == RAY_LAMBDA) {
            ray_t** slots = (ray_t**)ray_data(v);
            for (int i = 0; i < 4; i++) {
                if (slots[i] && !RAY_IS_ERR(slots[i]))
                    ray_retain(slots[i]);
            }
            if (LAMBDA_NFO(v)) ray_retain(LAMBDA_NFO(v));
            if (LAMBDA_DBG(v)) ray_retain(LAMBDA_DBG(v));
            if (LAMBDA_CLOSURE(v)) ray_retain(LAMBDA_CLOSURE(v));
            if (LAMBDA_CAPROWS(v)) ray_retain(LAMBDA_CAPROWS(v));
            return true;
        }
        /* Lazy handles own their graph uniquely — no retain on copy; a
         * column reference shares its table */
        if (v->type == RAY_LAZY) {
            if (v->attrs & RAY_LAZY_COLREF) {
                ray_t* t = *(ray_t**)ray_data(v);
                if (t) ray_retain(t);
            }
#ifdef DEBUG
            /* A copy taken while another owner settles the handle would keep
             * the SETTLING sentinel, and a read of it would wait for a
             * publication that goes to the original only.  No path copies a
             * lazy handle; this keeps one from doing so silently. */
            if (RAY_LAZY_GRAPH(v) == RAY_LAZY_G_SETTLING) {
                fprintf(stderr, "ray_retain_owned_refs: copy of a lazy handle while it settles\n");
                abort();
            }
#endif
            if (RAY_LAZY_OP(v) && RAY_LAZY_GRAPH(v) == RAY_LAZY_G_SETTLED)
                ray_retain((ray_t*)RAY_LAZY_OP(v));      /* the copy keeps the result too */
            if (RAY_LAZY_OP(v) && RAY_LAZY_GRAPH(v) == RAY_LAZY_G_FAILED) {   /* and its own error */
                ray_t* e = (ray_t*)RAY_LAZY_OP(v);
                const char* m = ray_err_msg(e);
                RAY_LAZY_OP(v) = (ray_op_t*)(m ? ray_error(ray_err_code(e), "%s", m) : ray_error(ray_err_code(e), NULL));
            }
            return true;
        }
        /* HNSW handle owns its ray_hnsw_t uniquely.  Deep-clone the index
         * so the copy is an independent owner with the same semantics as
         * the source.  On clone-OOM, detach the copy (so caller can free
         * it cleanly) and signal failure — the caller must not treat the
         * copy as a valid handle. */
        if (v->type == -RAY_I64 && (v->attrs & RAY_ATTR_HNSW)) {
            ray_hnsw_t* src = (ray_hnsw_t*)(uintptr_t)v->i64;
            if (src) {
                ray_hnsw_t* dup = ray_hnsw_clone(src);
                if (!dup) {
                    v->i64 = 0;
                    v->attrs &= (uint8_t)~RAY_ATTR_HNSW;
                    return false;
                }
                v->i64 = (int64_t)(uintptr_t)dup;
            }
            return true;
        }
        /* Graph handle (ray_rel_t*).  No deep-clone API exists for CSR
         * (could be GBs), and the user's mental model is "the handle is
         * the graph" — like a file descriptor.  On block-copy we detach
         * the COPY (the source keeps ownership) so a later free of the
         * duplicate doesn't touch the source's CSR.  This matches the
         * lazy-graph (RAY_LAZY) policy above. */
        if (v->type == -RAY_I64 && (v->attrs & RAY_ATTR_GRAPH)) {
            v->i64 = 0;
            v->attrs &= (uint8_t)~RAY_ATTR_GRAPH;
            return true;
        }
        /* An embedding model is shared by count: the copy is an owner of
         * its own, of the same model. */
        if (v->type == -RAY_I64 && (v->attrs & RAY_ATTR_EMBMODEL)) {
            ray_embmodel_retain((ray_embmodel_t*)(uintptr_t)v->i64);
            return true;
        }
        /* Datalog program handles follow the graph handle policy: the
         * shallow block copy is not a second owner, so detach its pointer. */
        if (v->type == -RAY_I64 && (v->attrs & RAY_ATTR_DLPROG)) {
            v->i64 = 0;
            v->attrs &= (uint8_t)~RAY_ATTR_DLPROG;
            return true;
        }
        if (ray_atom_owns_obj(v) && v->obj && !RAY_IS_ERR(v->obj))
            ray_retain(v->obj);
        return true;
    }

    if (v->attrs & RAY_ATTR_SLICE) {
        if (v->slice_parent && !RAY_IS_ERR(v->slice_parent))
            ray_retain(v->slice_parent);
        return true;
    }

    if (v->type == RAY_INDEX) {
        ray_index_t* ix = ray_index_payload(v);
        ray_index_retain_payload(ix);
        ray_index_retain_saved(ix);
        return true;
    }

    if (v->type == RAY_ENCCOL) {
        ray_enccol_payload_retain(v);
        return true;
    }

    if (v->attrs & RAY_ATTR_HAS_INDEX) {
        /* Mirror ray_release_owned_refs: a mmap-resident passenger index
         * (mmod==1) is owned by the column's mapping, not refcounted here,
         * and the pool or domain at bytes 8-15 is this copy's to take a
         * ref on — skipping it is what let a copy that later sheds its
         * index release a reference it never held. */
        if (v->index && !RAY_IS_ERR(v->index) && v->index->mmod != 1)
            ray_retain(v->index);
        /* Falls through to the STR / SYM arms below — see the mirror of
         * this comment in ray_release_owned_refs. */
    }

    if (v->type == RAY_STR && v->str_pool && !RAY_IS_ERR(v->str_pool))
        ray_retain(v->str_pool);

    /* RAY_SYM vec: the header copy carried the domain pointer — take a
     * ref.  No-op for the immortal runtime singleton. */
    if (v->type == RAY_SYM && v->sym_domain) {
        ray_sym_domain_retain(v->sym_domain);
        return true;
    }

    if (RAY_IS_PARTED(v->type)) {
        int64_t n_segs = v->len;
        ray_t** segs = (ray_t**)ray_data(v);
        for (int64_t i = 0; i < n_segs; i++) {
            if (segs[i] && !RAY_IS_ERR(segs[i]))
                ray_retain(segs[i]);
        }
        return true;
    }

    if (v->type == RAY_MAPCOMMON) {
        ray_t** ptrs = (ray_t**)ray_data(v);
        if (ptrs[0] && !RAY_IS_ERR(ptrs[0])) ray_retain(ptrs[0]);
        if (ptrs[1] && !RAY_IS_ERR(ptrs[1])) ray_retain(ptrs[1]);
        return true;
    }

    if (v->type == RAY_TABLE || v->type == RAY_DICT) {
        ray_t** slots = (ray_t**)ray_data(v);
        if (slots[0] && !RAY_IS_ERR(slots[0])) ray_retain(slots[0]);
        if (slots[1] && !RAY_IS_ERR(slots[1])) ray_retain(slots[1]);   /* plain-table */
        return true;
    }

    if (v->type == RAY_LIST) {
        ray_t** ptrs = (ray_t**)ray_data(v);
        for (int64_t i = 0; i < v->len; i++) {
            ray_t* child = ptrs[i];
            if (child && !RAY_IS_ERR(child)) ray_retain(child);
        }
    }
    return true;
}

static void ray_detach_owned_refs(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return;

    if (ray_is_atom(v)) {
        if (v->type == RAY_LAMBDA) {
            ray_t** slots = (ray_t**)ray_data(v);
            for (int i = 0; i < 4; i++) slots[i] = NULL;
            LAMBDA_NFO(v) = NULL;
            LAMBDA_DBG(v) = NULL;
            LAMBDA_CLOSURE(v) = NULL;
            LAMBDA_CAPROWS(v) = NULL;
            LAMBDA_CAPQ(v) = 0;
            return;
        }
        if (v->type == RAY_LAZY) {
            RAY_LAZY_GRAPH(v) = NULL;
            RAY_LAZY_OP(v)    = NULL;
            if (v->attrs & RAY_LAZY_COLREF) *(ray_t**)ray_data(v) = NULL;
            return;
        }
        /* HNSW handle: ownership has been transferred elsewhere; stop the
         * rc→0 cleanup hook from freeing the (now-foreign) index. */
        if (v->type == -RAY_I64 && (v->attrs & RAY_ATTR_HNSW)) {
            v->i64 = 0;
            v->attrs &= (uint8_t)~RAY_ATTR_HNSW;
            return;
        }
        /* Graph handle: same semantics as HNSW — ownership has moved,
         * clear the bit so rc→0 doesn't ray_rel_free a foreign pointer. */
        if (v->type == -RAY_I64 && (v->attrs & RAY_ATTR_GRAPH)) {
            v->i64 = 0;
            v->attrs &= (uint8_t)~RAY_ATTR_GRAPH;
            return;
        }
        /* The reference to an embedding model moved with the memcpy. */
        if (v->type == -RAY_I64 && (v->attrs & RAY_ATTR_EMBMODEL)) {
            v->i64 = 0;
            v->attrs &= (uint8_t)~RAY_ATTR_EMBMODEL;
            return;
        }
        /* Datalog program ownership moved with the memcpy; keep the old
         * block's finalizer from freeing the program now owned by new_v. */
        if (v->type == -RAY_I64 && (v->attrs & RAY_ATTR_DLPROG)) {
            v->i64 = 0;
            v->attrs &= (uint8_t)~RAY_ATTR_DLPROG;
            return;
        }
        if (ray_atom_owns_obj(v)) v->obj = NULL;
        return;
    }

    if (v->attrs & RAY_ATTR_SLICE) {
        v->slice_parent = NULL;
        v->slice_offset = 0;
        v->attrs &= (uint8_t)~RAY_ATTR_SLICE;
        return;
    }

    if (v->type == RAY_INDEX) {
        ray_index_t* ix = ray_index_payload(v);
        switch ((ray_idx_kind_t)ix->kind) {
        case RAY_IDX_HASH:
            ix->u.hash.table = ix->u.hash.gkeys = NULL;
            ix->u.hash.offs  = ix->u.hash.rows  = NULL;
            /* the delta moved with the header (ray_index_delta_slot) */
            v->index = NULL;
            ix->markers &= (uint8_t)~RAY_MARK_HASH_DELTA;
            break;
        case RAY_IDX_SORT:  ix->u.sort.perm = NULL; break;
        case RAY_IDX_BLOOM: ix->u.bloom.bits = NULL; break;
        default: break;
        }
        memset(ix->saved_aux, 0, 16);
        ix->saved_attrs = 0;
        return;
    }

    if (v->type == RAY_ENCCOL) {
        ray_enccol_payload_detach(v);
        return;
    }

    if (v->attrs & RAY_ATTR_HAS_INDEX) {
        v->index    = NULL;
        v->_idx_pad = NULL;
        v->attrs   &= (uint8_t)~RAY_ATTR_HAS_INDEX;
        return;
    }

    if (v->type == RAY_STR) {
        v->str_pool = NULL;
    }

    /* RAY_SYM vec: domain ref transferred elsewhere (e.g. the header
     * memcpy in ray_scratch_realloc) — clear so ray_free won't drop it.
     * The defensive ray_sym_vec_domain fallback covers any reader that
     * sees the detached header. */
    if (v->type == RAY_SYM) {
        v->sym_domain = NULL;
        return;
    }

    if (RAY_IS_PARTED(v->type)) {
        int64_t n_segs = v->len;
        ray_t** segs = (ray_t**)ray_data(v);
        for (int64_t i = 0; i < n_segs; i++)
            segs[i] = NULL;
        return;
    }

    if (v->type == RAY_MAPCOMMON) {
        ray_t** ptrs = (ray_t**)ray_data(v);
        ptrs[0] = NULL;
        ptrs[1] = NULL;
        return;
    }

    if (v->type == RAY_TABLE || v->type == RAY_DICT) {
        ray_t** slots = (ray_t**)ray_data(v);
        slots[0] = NULL;
        slots[1] = NULL;   /* plain-table */
        v->len = 0;
        return;
    }

    if (v->type == RAY_LIST) {
        v->len = 0;
    }
}

/* --------------------------------------------------------------------------
 * ray_alloc
 * -------------------------------------------------------------------------- */

/* File-backed direct mapping: a disk-spilled standalone allocation, used when
 * an allocation cannot be RAM-resident (larger than physical RAM) or when the
 * anonymous mmap was refused.  Mirrors heap_add_pool's swap fallback but at the
 * exact size — a direct block needs no pool alignment (it is located by its
 * stored map_size, not by pool-base masking), so a plain mmap suffices.
 * Returns the mapped base and the fd to close at free (*out_path is NULL: the
 * file is already unlinked); NULL on failure. */
static void* heap_direct_map_file(ray_heap_t* h, size_t map_size,
                                  int* out_fd, char** out_path) {
#if !RAY_HEAP_FILE_SPILL
    (void)h; (void)map_size; (void)out_fd; (void)out_path;
    return NULL;
#else
    static _Atomic uint64_t direct_swap_counter = 0;
    uint64_t cnt = atomic_fetch_add_explicit(&direct_swap_counter, 1,
                                             memory_order_relaxed);
    size_t plen = strlen(h->swap_path);
    size_t need = plen + 64;  /* room for "raydirect_<pid>_<heap>_<cnt>.dat" */
    char*  path = (char*)ray_sys_alloc(need);
    if (!path) return NULL;
    snprintf(path, need, "%sraydirect_%d_%u_%llu.dat", h->swap_path,
             (int)getpid(), (unsigned)h->id, (unsigned long long)cnt);

    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) { ray_sys_free(path); return NULL; }

    /* Reserve real disk blocks up front so later stores can't SIGBUS on a
     * disk-full condition.  ENOSPC here surfaces as a clean NULL -> "oom". */
    if (heap_preallocate(fd, 0, (off_t)map_size) != 0) {
        close(fd); unlink(path); ray_sys_free(path); return NULL;
    }
    void* mapped = mmap(NULL, map_size, PROT_READ | PROT_WRITE,
                        MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        close(fd); unlink(path); ray_sys_free(path); return NULL;
    }
    heap_spill_no_fork(mapped, map_size);
    /* Count as committed working set — a RAM substitute with preallocated
     * blocks (matches heap_add_pool's swap-pool accounting). */
    ray_sys_track_add((int64_t)map_size);
    /* Unlink now that the mapping holds the inode, as heap_add_pool does:
     * the kernel reclaims the blocks on munmap or at process exit.  Left
     * until ray_free, a process that exited or was killed holding the block
     * left the whole file on disk. */
    unlink(path);
    ray_sys_free(path);
    *out_fd   = fd;
    *out_path = NULL;
    return mapped;
#endif /* RAY_HEAP_FILE_SPILL */
}

/* --------------------------------------------------------------------------
 * Direct-block reuse cache
 *
 * Analytical queries allocate the same few large scratch/result blocks
 * every run (radix payload maps, order maps, result columns) and freed
 * them straight back to the kernel: ~330MB of anon mmap+munmap round-trip
 * per 10M-row group query, with the kernel re-zeroing every page on the
 * next fault (kernel_init_pages was ~8% of ClickBench q17).  Keep a small
 * global stash of recently freed ANON direct blocks and serve size-matched
 * requests from it.
 *
 * Accounting: a cached block's pages stay resident, so it remains counted
 * in both the committed-RAM tracker and the g_anon_committed watermark;
 * only the live-block stats (g_direct_bytes/count) drop on stash and rise
 * again on reuse.  Under watermark pressure the cache is drained before
 * new memory is committed.  File-backed spill blocks are never cached.
 *
 * Fit: best block with map_size in [need, need + max(need/4, 2MB)] — the
 * repeat-query case hits exactly; the bound keeps waste at <= 25%.
 * Concurrency: any thread may alloc or free a direct block. A global lock
 * guards an intrusive FIFO of recently freed blocks. Its links reuse the dead
 * allocation's prefix, so entry count needs no allocation or arbitrary cap.
 * Replacement evicts the oldest cached blocks to admit newly freed scratch;
 * obsolete CSV buffers cannot monopolize the byte budget indefinitely.
 * Detached mappings are returned to the OS outside the cache lock. */
typedef struct ray_direct_cache_node {
    struct ray_direct_cache_node* next;
    struct ray_direct_cache_node* prev;
    size_t map_size;
    int    locked;     /* the block is locked against swap-out (heap_lock) */
} ray_direct_cache_node_t;
_Static_assert(sizeof(ray_direct_cache_node_t) <= RAY_DIRECT_HDR,
               "cached links must fit in the dead direct-allocation prefix");
static ray_direct_cache_node_t* g_direct_cache_head;
static ray_direct_cache_node_t* g_direct_cache_tail;
static size_t g_direct_cache_bytes;
static _Atomic(int)    g_direct_cache_spin = 0;

static inline void direct_cache_lock(void) {
    while (atomic_exchange_explicit(&g_direct_cache_spin, 1,
                                    memory_order_acquire)) { /* spin */ }
}
static inline void direct_cache_unlock(void) {
    atomic_store_explicit(&g_direct_cache_spin, 0, memory_order_release);
}

#ifdef DEBUG
static _Atomic(int64_t) g_direct_cache_budget_test;   /* test seam: > 0 replaces the budget */
void ray_heap_test_direct_cache_budget(int64_t bytes) {
    atomic_store_explicit(&g_direct_cache_budget_test, bytes > 0 ? bytes : 0, memory_order_relaxed);
}
#endif
static size_t direct_cache_budget(void) {
#ifdef DEBUG
    int64_t tb = atomic_load_explicit(&g_direct_cache_budget_test, memory_order_relaxed);
    if (tb > 0) return (size_t)tb;
#endif
    int64_t wm = ray_heap_mem_budget();
    size_t b = (wm > 0) ? (size_t)wm / 8 : 0;
    /* 1/8 of the memory budget is the sole bound (2GB on a 16GB box, 16GB
     * on 128GB).  A sixteenth was too little once the server's request
     * boundary hands free pool pages back (ray_heap_gc after a request):
     * on a 32 GB box a 30-query replay of analytical requests then spent
     * 199 s of system CPU, 55M page faults, in unmapping and refaulting
     * its large scratch; an eighth cut that to 160 s and 45M and the
     * replay's wall by 3%, at 3 GB more resident at its end.  Earlier
     * absolute caps (512MB, then 4GB) each turned
     * out to exclude exactly the blocks whose kernel re-zeroing cost the
     * most at the next data scale: a 100M-row group query cycles several
     * GB-scale scratch blocks (order map ~800MB, per-partition gather
     * arrays ~1.6GB, result columns ~500MB) per execution, and every
     * cache miss is an mmap + munmap + full page-zeroing round trip
     * (measured 14-17% of q17/q18 wall as kernel_init_pages). */
    return b;
}

static size_t direct_cache_bytes_now(void) {
    direct_cache_lock();
    size_t b = g_direct_cache_bytes;
    direct_cache_unlock();
    return b;
}

/* Caller holds the lock. Ownership transfers from the cache to the caller. */
static void direct_cache_unlink(ray_direct_cache_node_t* node) {
    if (node->prev) node->prev->next = node->next;
    else g_direct_cache_head = node->next;
    if (node->next) node->next->prev = node->prev;
    else g_direct_cache_tail = node->prev;
    g_direct_cache_bytes -= node->map_size;
}

/* Only detached nodes are passed here. No cache lock is held across munmap. */
static void direct_cache_release(ray_direct_cache_node_t* node) {
    while (node) {
        ray_direct_cache_node_t* next = node->next;
        size_t bytes = node->map_size;
        if (node->locked) heap_unlocked(bytes);
        atomic_fetch_sub_explicit(&g_anon_committed, (int64_t)bytes, memory_order_relaxed);
        ray_vm_free(node, bytes);
        node = next;
    }
}

/* Best fitting cached block within the existing waste bound. Exact matches
 * stop the search; similar-sized analytical scratch is the common case. */
static void* direct_cache_take(size_t need, size_t maximum, size_t* out_size, bool* out_locked) {
    direct_cache_lock();
    size_t slack = need / 4;
    if (slack < (2u << 20)) slack = (2u << 20);
    ray_direct_cache_node_t* best = NULL;
    for (ray_direct_cache_node_t* node = g_direct_cache_head; node; node = node->next) {
        size_t bytes = node->map_size;
        if (bytes >= need && bytes <= maximum && bytes - need <= slack && (!best || bytes < best->map_size)) {
            best = node;
            if (bytes == need) break;
        }
    }
    if (best) {
        *out_size = best->map_size;
        *out_locked = best->locked != 0;
        direct_cache_unlink(best);
    }
    direct_cache_unlock();
    return best;
}

/* Recently freed blocks replace the oldest cached blocks within the unchanged
 * byte budget. The caller has already removed this block from live statistics. */
static bool direct_cache_put(void* base, size_t map_size, bool locked) {
    size_t budget = direct_cache_budget();
    if (map_size > budget) return false;
    ray_direct_cache_node_t* evicted = NULL;
    direct_cache_lock();
    while (g_direct_cache_bytes > budget - map_size) {
        ray_direct_cache_node_t* old = g_direct_cache_head;
        direct_cache_unlink(old);
        old->next = evicted;
        evicted = old;
    }
    ray_direct_cache_node_t* node = base;
    node->map_size = map_size;
    node->locked = locked;
    node->next = NULL;
    node->prev = g_direct_cache_tail;
    if (g_direct_cache_tail) g_direct_cache_tail->next = node;
    else g_direct_cache_head = node;
    g_direct_cache_tail = node;
    g_direct_cache_bytes += map_size;
    direct_cache_unlock();
    direct_cache_release(evicted);
    return true;
}

/* Detach under the lock; return mappings to the OS without blocking alloc/free
 * callers on kernel unmapping and TLB invalidation. */
static void direct_cache_drain(void) {
    direct_cache_lock();
    ray_direct_cache_node_t* nodes = g_direct_cache_head;
    g_direct_cache_head = g_direct_cache_tail = NULL;
    g_direct_cache_bytes = 0;
    direct_cache_unlock();
    direct_cache_release(nodes);
}

void ray_heap_direct_cache_drain(void) {
    direct_cache_drain();
}

static void direct_cache_unlock_all(void);

void ray_heap_unlock_idle(void) {
    direct_cache_unlock_all();
}

/* Unlock the blocks the direct-block cache keeps: dead memory, kept for its
 * pages rather than its lock.  They stay cached.  Detached under the lock,
 * unlocked outside it — an munlock can take milliseconds, as an munmap — and
 * put back as the oldest; whatever that leaves past the budget (blocks put
 * meanwhile) is evicted as a put would. */
static void direct_cache_unlock_all(void) {
    direct_cache_lock();
    ray_direct_cache_node_t* head = g_direct_cache_head;
    ray_direct_cache_node_t* tail = g_direct_cache_tail;
    size_t bytes = g_direct_cache_bytes;
    g_direct_cache_head = g_direct_cache_tail = NULL;
    g_direct_cache_bytes = 0;
    direct_cache_unlock();
    if (!head) return;
    for (ray_direct_cache_node_t* node = head; node; node = node->next)
        if (node->locked) {
            heap_unlock(node, node->map_size);
            node->locked = 0;
        }
    size_t budget = direct_cache_budget();
    ray_direct_cache_node_t* evicted = NULL;
    direct_cache_lock();
    tail->next = g_direct_cache_head;
    if (g_direct_cache_head) g_direct_cache_head->prev = tail;
    else g_direct_cache_tail = tail;
    g_direct_cache_head = head;
    g_direct_cache_bytes += bytes;
    while (g_direct_cache_bytes > budget && g_direct_cache_head) {
        ray_direct_cache_node_t* old = g_direct_cache_head;
        direct_cache_unlink(old);
        old->next = evicted;
        evicted = old;
    }
    direct_cache_unlock();
    direct_cache_release(evicted);
}

/* Bytes a drain would hand back now. */
static int64_t direct_cache_bytes(void) {
    direct_cache_lock();
    size_t b = g_direct_cache_bytes;
    direct_cache_unlock();
    return (int64_t)b;
}

/* Transparent huge pages for the direct blocks the cache will not keep.
 *
 * A block over the cache's budget is mapped and unmapped by every query
 * that needs it, and at that size the kernel's share of the query is page
 * work: a fault per 4 KB page, each zeroing its page, and one
 * single-threaded munmap walking every page-table entry — 3.5 s of a 13 s
 * query for the 23 GB radix payload of a 1B-row grouping (6M faults, 5.6M
 * entries).  Mapped PMD-aligned and advised MADV_HUGEPAGE, the same block
 * takes 512 times fewer faults and entries; that query ran 13.1 → 8.5 s.
 * A block the cache keeps pays its faults once and is never unmapped, so
 * the advice is not given there — and not everywhere, as THP on every
 * direct block was once a loss (compaction stalls on a fragmented box):
 * the blocks here are few and large.  Only on a memory budget of 48 GB and
 * up, whose cache budget is 3 GB at least: a smaller box keeps its direct
 * blocks as they were, huge pages and early page release
 * (ray_raw_transient_bytes) alike.  A 32 GB box ran the 100M-row random
 * query set (4 clients) the same with the advice and without (165 s), so
 * it gains nothing there for the risk it takes.
 *
 * And only where the kernel has the huge pages free now.  With THP defrag
 * at "madvise" each fault of an advised range the kernel cannot give a
 * huge page compacts synchronously first, in the faulting thread, and then
 * falls back to small pages: on a 62 GB box whose free memory was
 * fragmented the kernel refused ~10,400 of a grouping's huge pages and
 * granted ~900, the process's system time rose 21 → 58 s and the query
 * ran 15-40% slower than with no advice.  So the block is advised only if
 * every NUMA node holds, in free blocks of a PMD page or larger
 * (/proc/buddyinfo), half again its share of the block and of the advised
 * blocks still live (g_direct_huge_outstanding) — the workers that fault
 * the block in run on every node.  Read for each such block (a few per
 * query, tens of microseconds each).  Whatever cannot be read, or an
 * advice the kernel refuses, leaves the plain mapping.
 *
 * The alignment costs no memory — the surplus of the mapping is unmapped
 * (ray_vm_alloc_aligned) and map_size stays page-rounded, so the cache
 * fits such a block as any other should the budget rise before it is
 * freed.  Linux only. */
#define RAY_DIRECT_HUGE_MIN_BUDGET  (INT64_C(48) << 30)
/* Bytes of the live direct blocks advised for huge pages. */
static _Atomic(int64_t) g_direct_huge_outstanding;
#ifdef DEBUG
static _Atomic(int64_t) g_direct_huge_count, g_direct_transient_count;
static _Atomic(int64_t) g_direct_huge_min_budget = RAY_DIRECT_HUGE_MIN_BUDGET;
int64_t ray_heap_direct_huge_count(void) {
    return atomic_load_explicit(&g_direct_huge_count, memory_order_relaxed);
}
int64_t ray_heap_direct_huge_outstanding(void) {
    return atomic_load_explicit(&g_direct_huge_outstanding, memory_order_relaxed);
}
int64_t ray_heap_direct_transient_count(void) {
    return atomic_load_explicit(&g_direct_transient_count, memory_order_relaxed);
}
void ray_heap_test_direct_huge_min_budget(int64_t bytes) {
    atomic_store_explicit(&g_direct_huge_min_budget,
                          bytes > 0 ? bytes : RAY_DIRECT_HUGE_MIN_BUDGET, memory_order_relaxed);
}
#define DIRECT_HUGE_MIN_BUDGET() atomic_load_explicit(&g_direct_huge_min_budget, memory_order_relaxed)
static _Atomic(int) g_direct_thp_test = -1;   /* -1: the kernel's answer */
void ray_heap_test_direct_thp(int on) {
    atomic_store_explicit(&g_direct_thp_test, on < 0 ? -1 : on != 0, memory_order_relaxed);
}
#if defined(RAY_OS_LINUX)   /* its one caller, direct_huge_wanted, is Linux only */
static bool direct_thp_enabled(void) {
    int t = atomic_load_explicit(&g_direct_thp_test, memory_order_relaxed);
    return t >= 0 ? t == 1 : ray_vm_thp_enabled();
}
#endif
#else
#define DIRECT_HUGE_MIN_BUDGET() RAY_DIRECT_HUGE_MIN_BUDGET
#define direct_thp_enabled() ray_vm_thp_enabled()
#endif
/* A memory budget whose direct blocks over the cache budget take huge
 * pages and an early page release. */
static bool direct_big_budget(void) {
    return ray_heap_mem_budget() >= DIRECT_HUGE_MIN_BUDGET();
}
/* A block that would take huge pages, should the kernel have them free. */
static bool direct_huge_wanted(size_t map_size) {
#if defined(RAY_OS_LINUX)
    if (!direct_big_budget() || map_size <= direct_cache_budget()) return false;
    return direct_thp_enabled() && ray_vm_pmd_size() != 0;
#else
    (void)map_size;
    return false;
#endif
}
#if defined(RAY_OS_LINUX)
/* Whether every node's free blocks of a PMD page or larger hold half again
 * its share of `want` bytes: 2·n·free >= 3·want.  False when buddyinfo
 * cannot tell.  Out of line: its node array stays off the allocator's
 * frame. */
static __attribute__((noinline)) bool direct_huge_room(int64_t want) {
    int64_t free_b[RAY_VM_MAX_NODES];
    int n = ray_vm_free_huge_bytes(free_b, RAY_VM_MAX_NODES);
    if (n <= 0 || want < 0) return false;
    for (int i = 0; i < n; i++)
        if ((unsigned __int128)free_b[i] * 2u * (unsigned)n < (unsigned __int128)want * 3u)
            return false;
    return true;
}
#endif

/* Direct large allocation: mmap the exact page-rounded size instead of a
 * power-of-2 oversized buddy pool.  Returns a marked ray_t or NULL on failure. */
static ray_t* heap_alloc_direct(ray_heap_t* h, size_t data_size, bool exact_cache) {
    if (data_size > SIZE_MAX - RAY_DIRECT_HDR - 32 - 4095) return NULL;
    size_t map_size = (RAY_DIRECT_HDR + 32 + data_size + 4095) & ~(size_t)4095;

    void* base      = NULL;
    int   swap_fd   = -1;
    char* swap_path = NULL;

    /* Reuse cache first: a hit hands back resident, already-committed
     * pages — no mmap, no watermark commit (the block never left the
     * committed totals while cached), no kernel page-zeroing on fault. */
    size_t cached_size = 0;
    bool locked = false;
    bool fresh = true;
    bool hdr_huge = false;
    base = direct_cache_take(map_size, exact_cache ? map_size : SIZE_MAX, &cached_size, &locked);
    if (base) {
        map_size = cached_size;
        fresh = false;
        /* Unlocked while cached (ray_heap_unlock_idle): back in service it
         * is locked again, under the watermark and within the bound. */
        if (!locked && !heap_anon_would_exceed(0)) locked = heap_lock(base, map_size);
    } else {
        /* If keeping this in anonymous RAM would push our footprint past the
         * watermark (default: physical RAM), back it with a disk file from the
         * start so it spills instead of being OOM-killed as its pages fault in.
         * (Under lenient overcommit an anon mmap the kernel can't actually back
         * SUCCEEDS, then kills us at fault time — so a fallback-on-failure alone
         * would not catch it.)  Otherwise use anonymous RAM, and fall back to a
         * spill file only if the kernel refuses the mapping.
         * Under pressure, give back what is free before deciding
         * (heap_make_room). */
        bool force_file = heap_anon_would_exceed(map_size) && heap_make_room(map_size);
        bool huge = !force_file && direct_huge_wanted(map_size);
#if defined(RAY_OS_LINUX)
        if (huge) {
            /* Counted before the kernel is asked, so blocks mapped at once
             * see each other; given back below unless the advice is taken. */
            int64_t want = atomic_fetch_add_explicit(&g_direct_huge_outstanding, (int64_t)map_size,
                                                     memory_order_relaxed) + (int64_t)map_size;
            /* anon RW, PMD-aligned, counted.  Refused the alignment's extra
             * address space: the plain mapping below. */
            if (direct_huge_room(want)) base = ray_vm_alloc_aligned(map_size, ray_vm_pmd_size());
            if (!base) {
                huge = false;
                atomic_fetch_sub_explicit(&g_direct_huge_outstanding, (int64_t)map_size, memory_order_relaxed);
            }
        }
#endif
        if (!base && !force_file)
            base = ray_vm_alloc(map_size);   /* anon RW, page-aligned, counted */
        if (!base) {
            base = heap_direct_map_file(h, map_size, &swap_fd, &swap_path);
            /* No spill file (no writable spill directory, disk full): RAM
             * past the watermark rather than failing the allocation. */
            if (!base && force_file) base = ray_vm_alloc(map_size);
            if (!base) return NULL;
        }
        if (huge) {   /* the aligned anonymous mapping */
            huge = ray_vm_hugepage(base, map_size);
            if (!huge)
                atomic_fetch_sub_explicit(&g_direct_huge_outstanding, (int64_t)map_size, memory_order_relaxed);
#ifdef DEBUG
            else
                atomic_fetch_add_explicit(&g_direct_huge_count, 1, memory_order_relaxed);
#endif
        }
        hdr_huge = huge;
        if (swap_fd < 0 && !force_file)   /* under the watermark */
            locked = heap_lock(base, map_size);
        if (swap_fd < 0)   /* anonymous: counts toward the RAM watermark */
            heap_anon_commit((int64_t)map_size, true, true);
        if (force_file || swap_fd >= 0)
            heap_anon_spilled();
    }

    ray_direct_hdr_t* hdr = (ray_direct_hdr_t*)base;
    hdr->map_size  = map_size;
    hdr->swap_fd   = swap_fd;
    hdr->locked    = locked;
    hdr->swap_path = swap_path;
    hdr->fresh     = fresh;
    hdr->huge      = hdr_huge;

    ray_t* v = (ray_t*)((char*)base + RAY_DIRECT_HDR);
    memset(v, 0, 32);
    v->mmod  = 0;
    v->order = RAY_ORDER_DIRECT;
    if (RAY_UNLIKELY(ray_rc_sync))
        ray_atomic_store(&v->rc, 1);
    else
        v->rc = 1;

    atomic_fetch_add_explicit(&g_direct_bytes, (int64_t)map_size, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_direct_count, 1, memory_order_relaxed);
    RAY_STAT(h->stats.alloc_count++);
    return v;
}

#ifdef DEBUG
/* Test seam: ray_alloc on this thread returns NULL, as an exhausted heap
 * does, for `count` calls starting with the nth from now, so a test can
 * fail each allocation of a construction in turn.  nth 0 disarms. */
static _Thread_local int64_t g_alloc_fail_at, g_alloc_fail_count;
void ray_alloc_fail_set_for_test(int64_t nth, int64_t count) {
    g_alloc_fail_at    = count > 0 && nth > 0 ? nth : 0;
    g_alloc_fail_count = count;
}
int64_t ray_alloc_fail_armed_for_test(void) { return g_alloc_fail_at > 0 ? g_alloc_fail_at : 0; }
/* Pool tasks the calling thread is running (pool.c raises it around each),
 * and whether the armed failure skips their allocations: which tasks the
 * calling thread steals varies from run to run, its own code does not. */
_Thread_local int ray_test_in_pool_task;
static _Thread_local bool g_alloc_fail_skip_tasks;
void ray_alloc_fail_skip_tasks_for_test(bool skip) { g_alloc_fail_skip_tasks = skip; }
static bool alloc_fails_for_test(void) {
    if (--g_alloc_fail_at > 0) return false;
    if (--g_alloc_fail_count > 0) g_alloc_fail_at = 1;   /* the next one too */
    return true;
}
#endif
bool ray_alloc_charge(size_t data_size, size_t* charge) {
    if (data_size > SIZE_MAX - RAY_DIRECT_HDR - 32 - 4095) return false;
    uint8_t order = ray_order_for_size(data_size);
    *charge = order >= RAY_HEAP_POOL_ORDER
        ? (RAY_DIRECT_HDR + 32 + data_size + 4095) & ~(size_t)4095
        : BSIZEOF(order);
    return true;
}

ray_t* ray_alloc_admitted(size_t data_size, size_t limit, size_t* charge) {
    size_t bytes;
    if (!ray_alloc_charge(data_size, &bytes) || bytes > limit) return NULL;
    ray_t* value;
    if (ray_order_for_size(data_size) < RAY_HEAP_POOL_ORDER) {
        value = ray_alloc(data_size);
    } else {
        /* No buddy fallback: its different charge was not admitted. */
        ray_heap_t* h = ray_tl_heap;
        if (!h) { ray_heap_init(); h = ray_tl_heap; }
        if (!h) return NULL;
        value = heap_alloc_direct(h, data_size, true);
        if (value) mem_trace_note_alloc(bytes);
    }
    if (value) *charge = bytes;
    return value;
}


/* Test hook (ray_heap_test_scribble): fresh blocks filled with 0xA5, or
 * with the 8-byte word ray_heap_test_scribble_word set (0: 0xA5 again).
 * Test/debug objects only: a release ray_alloc carries no trace of it. */
#ifdef DEBUG
static _Atomic(bool) g_heap_test_scribble;
static _Atomic(uint64_t) g_heap_test_scribble_word;
void ray_heap_test_scribble(bool on) { atomic_store_explicit(&g_heap_test_scribble, on, memory_order_relaxed); }
void ray_heap_test_scribble_word(uint64_t w) { atomic_store_explicit(&g_heap_test_scribble_word, w, memory_order_relaxed); }
static inline void heap_test_scribble(ray_t* v, size_t data_size) {
    if (RAY_UNLIKELY(atomic_load_explicit(&g_heap_test_scribble, memory_order_relaxed)) && v && data_size) {
        uint64_t w = atomic_load_explicit(&g_heap_test_scribble_word, memory_order_relaxed);
        memset(ray_data(v), 0xA5, data_size);
        if (w) {
            uint8_t* p = (uint8_t*)ray_data(v);
            for (size_t i = 0; i + 8 <= data_size; i += 8) memcpy(p + i, &w, 8);
        }
    }
}
#else
static inline void heap_test_scribble(ray_t* v, size_t data_size) { (void)v; (void)data_size; }
#endif

/* The allocation behind ray_alloc and ray_alloc_zeroed; *fresh tells whether
 * the block was mapped for this call (its data reads as zero). */
static ray_t* heap_alloc_impl(size_t data_size, bool* fresh) {
    *fresh = false;
    ray_heap_t* h = ray_tl_heap;
    if (RAY_UNLIKELY(!h)) {
        ray_heap_init();
        h = ray_tl_heap;
        if (!h) return NULL;
    }

    uint8_t order = ray_order_for_size(data_size);
    if (order >= RAY_HEAP_BIG_ORDER) h->big_allocs++;

    /* Anything that would need a dedicated oversized pool goes direct — exact
     * size, no power-of-2 rounding, no order+1 pool.  This includes sizes
     * above the largest buddy order: direct blocks carry their exact map_size
     * in a prefix header, so they are not bounded by RAY_HEAP_MAX_ORDER.  On
     * mmap failure, fall through to the buddy pool only when the buddy model
     * can still represent the request. */
    if (RAY_UNLIKELY(order >= RAY_HEAP_POOL_ORDER)) {
        ray_t* v = heap_alloc_direct(h, data_size, false);
        if (v) {
            ray_direct_hdr_t* hdr = (ray_direct_hdr_t*)((char*)v - RAY_DIRECT_HDR);
            mem_trace_note_alloc(hdr->map_size);
            *fresh = hdr->fresh != 0;
            return v;
        }
        if (order > RAY_HEAP_MAX_ORDER) return NULL;
    }

    if (order > RAY_HEAP_MAX_ORDER) return NULL;

    /* Slab fast path */
    if (RAY_LIKELY(IS_SLAB_ORDER(order))) {
        int idx = SLAB_INDEX(order);
        if (RAY_LIKELY(h->slabs[idx].count > 0)) {
            ray_t* v = h->slabs[idx].stack[--h->slabs[idx].count];
            dfd_remove(v);

            /* Zero full 32-byte header (hot path).
             * Null bitmap (bytes 0-15) must be cleared for null-bit correctness. */
            memset(v, 0, 32);
            v->order = order;
            if (RAY_UNLIKELY(ray_rc_sync))
                ray_atomic_store(&v->rc, 1);
            else
                v->rc = 1;

            RAY_STAT(h->stats.alloc_count++);
            RAY_STAT(h->stats.slab_hits++);
            RAY_STAT(h->stats.bytes_allocated += BSIZEOF(order));
            RAY_STAT(h->stats.peak_bytes = h->stats.bytes_allocated > h->stats.peak_bytes
                ? h->stats.bytes_allocated : h->stats.peak_bytes);
            mem_trace_note_alloc(BSIZEOF(order));
            return v;
        }
    }

    /* Find free block via avail bitmask.
     * Avail bits can be stale from cross-heap fl_remove, so we loop
     * to find a genuinely non-empty freelist. */
    uint64_t candidates = h->avail & (UINT64_MAX << order);

    /* Scan past stale avail bits (cross-heap fl_remove may have emptied lists) */
    uint8_t found_order;
    for (;;) {
        if (RAY_UNLIKELY(candidates == 0)) {
            /* Out of blocks at this order.  Take back everything other
             * threads have freed to us BEFORE asking the OS for another
             * pool: those blocks are already ours, and mapping fresh memory
             * while our own sits on the list is how a repeated query grew a
             * server by a pool per execution (issue #439).  This ordering is
             * the invariant — no pool is ever added without a drain first. */
            heap_drain_foreign(h);
            candidates = h->avail & (UINT64_MAX << order);
            /* Then a pool the heap parked (heap_park_empty_pools), an
             * anonymous one first. */
            if (candidates == 0 && h->parked
                && (heap_unpark(h, false, true) || heap_unpark(h, true, true)))
                candidates = h->avail & (UINT64_MAX << order);
            if (candidates == 0) {
                if (!heap_add_pool(h, order)) return NULL;
                candidates = h->avail & (UINT64_MAX << order);
                if (candidates == 0) return NULL;
            }
        }
        found_order = (uint8_t)__builtin_ctzll(candidates);
        if (!fl_empty(&h->freelist[found_order])) break;
        /* Clear stale bit and try next */
        h->avail &= ~(1ULL << found_order);
        candidates &= ~(1ULL << found_order);
    }

    /* Pop from circular sentinel freelist */
    ray_fl_head_t* head = &h->freelist[found_order];
    ray_t* blk = head->fl_next;
    fl_remove(blk);
    dfd_remove(blk);
    if (fl_empty(head))
        h->avail &= ~(1ULL << found_order);

    /* Split down to requested order */
    heap_split_block(h, blk, order, found_order);

    /* Zero ray_t header and set metadata */
    memset(blk, 0, 32);
    blk->mmod  = 0;
    blk->order = order;
    if (RAY_UNLIKELY(ray_rc_sync))
        ray_atomic_store(&blk->rc, 1);
    else
        blk->rc = 1;

    RAY_STAT(h->stats.alloc_count++);
    RAY_STAT(h->stats.bytes_allocated += BSIZEOF(order));
    RAY_STAT(h->stats.peak_bytes = h->stats.bytes_allocated > h->stats.peak_bytes
        ? h->stats.bytes_allocated : h->stats.peak_bytes);

    mem_trace_note_alloc(BSIZEOF(order));

    return blk;
}

ray_t* ray_alloc(size_t data_size) {
#ifdef DEBUG
    if (RAY_UNLIKELY(g_alloc_fail_at > 0) &&
        !(g_alloc_fail_skip_tasks && ray_test_in_pool_task) && alloc_fails_for_test()) return NULL;
#endif
    bool fresh;
    ray_t* v = heap_alloc_impl(data_size, &fresh);
    if (v) heap_test_scribble(v, data_size);
    return v;
}

/* Zeroing a block that is not fresh: across the pool when the block is
 * large and the caller is outside a dispatch (a serial memset of hundreds
 * of megabytes is a query's single-threaded stage), else here.  A cancelled
 * query skips the tasks of a dispatch, so the block is zeroed here then. */
#define HEAP_PAR_ZERO_MIN   ((size_t)4 << 20)
#define HEAP_PAR_ZERO_CHUNK ((size_t)1 << 20)

typedef struct { char* p; size_t n; size_t chunk; } heap_zero_ctx_t;

static void heap_zero_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    heap_zero_ctx_t* c = (heap_zero_ctx_t*)raw;
    for (int64_t t = start; t < end; t++) {
        size_t off = (size_t)t * c->chunk;
        if (off >= c->n) break;
        size_t len = c->n - off < c->chunk ? c->n - off : c->chunk;
        memset(c->p + off, 0, len);
    }
}

static void heap_zero(void* p, size_t n, bool pool_ok) {
    if (pool_ok && n >= HEAP_PAR_ZERO_MIN) {
        ray_pool_t* pool = ray_pool_live();
        if (ray_pool_par_dispatch_ok(pool, 2, 2)) {
            size_t chunk = n / ((size_t)ray_pool_total_workers(pool) * 2);
            if (chunk < HEAP_PAR_ZERO_CHUNK) chunk = HEAP_PAR_ZERO_CHUNK;
            heap_zero_ctx_t c = { .p = (char*)p, .n = n, .chunk = chunk };
            ray_pool_dispatch_n(pool, heap_zero_fn, &c, (uint32_t)((n + chunk - 1) / chunk));
            if (!atomic_load_explicit(&pool->cancelled, memory_order_acquire)) return;
        }
    }
    memset(p, 0, n);
}

ray_t* ray_alloc_zeroed(size_t data_size) {
    bool fresh;
    ray_t* v = heap_alloc_impl(data_size, &fresh);
    if (v && !fresh && data_size) heap_zero(ray_data(v), data_size, false);
    return v;
}

ray_t* ray_alloc_zeroed_query(size_t data_size) {
    bool fresh;
    ray_t* v = heap_alloc_impl(data_size, &fresh);
    if (v && !fresh && data_size) heap_zero(ray_data(v), data_size, true);
    return v;
}

/* --------------------------------------------------------------------------
 * ray_free
 * -------------------------------------------------------------------------- */

/* Drop one reference to a shared file mapping; the last one unmaps it.
 *
 * Not atomic: every reference is taken and dropped while building or
 * freeing a block, both of which already run under the owning heap's
 * single-threaded discipline.  If a mapped column ever becomes shareable
 * across heaps this needs the same treatment as ray_t's own rc. */
/* Live shared mappings, keyed by base address.
 *
 * A block inside the region has to reach its own reference without going
 * through a pointer somebody may swap: the pool keeps the descriptor in its
 * header, but the column's only link to it would be str_pool, and that is
 * exactly what str_pool_cow replaces when a mapped column is mutated.  What
 * never changes is the column's address, and the column header IS the start
 * of the mapping — so the column looks its reference up by that.
 *
 * Touched once when a column is mapped and once when it is freed, never per
 * query, so a spin lock over a small bucket array is enough.  The
 * descriptors are their own chain nodes. */
#define RAY_FMAP_BUCKETS 256
static ray_file_map_t*  g_fmap[RAY_FMAP_BUCKETS];
static _Atomic(int)     g_fmap_lock = 0;

static inline void fmap_lock(void) {
    while (atomic_exchange_explicit(&g_fmap_lock, 1, memory_order_acquire))
        RAY_CPU_RELAX();
}
static inline void fmap_unlock(void) {
    atomic_store_explicit(&g_fmap_lock, 0, memory_order_release);
}
/* Bucket by the LOW bits of the page number, deliberately.  The kernel
 * hands out consecutive file mappings a few pages apart, so those bits are
 * what actually varies between columns — measured over forty mapped string
 * columns, forty distinct buckets and no chain longer than one.  Hashing
 * the high bits instead would put every column of a table in one chain. */
static inline size_t fmap_bucket(const void* base) {
    return ((uintptr_t)base >> 12) & (RAY_FMAP_BUCKETS - 1);
}

void ray_file_map_register(const void* base, ray_file_map_t* m) {
    if (!m) return;
    size_t b = fmap_bucket(base);
    fmap_lock();
    m->next = g_fmap[b];
    g_fmap[b] = m;
    fmap_unlock();
}

ray_file_map_t* ray_file_map_lookup(const void* base) {
    size_t b = fmap_bucket(base);
    fmap_lock();
    ray_file_map_t* m = g_fmap[b];
    while (m && m->base != base) m = m->next;
    fmap_unlock();
    return m;
}

void ray_file_map_release(ray_file_map_t* m) {
    if (!m) return;
    if (ray_atomic_dec(&m->rc) > 1) return;   /* returns the value BEFORE */
    /* Unlink if it was ever registered; a mapping nobody mutated never
     * entered the table and the walk simply finds nothing. */
    size_t b = fmap_bucket(m->base);
    fmap_lock();
    ray_file_map_t** pp = &g_fmap[b];
    while (*pp && *pp != m) pp = &(*pp)->next;
    if (*pp) *pp = m->next;
    fmap_unlock();
    ray_vm_unmap_file(m->base, m->len);
    ray_sys_free(m);
}

/* Unmap direct block v, or keep it in the direct-block cache when `cache`
 * is set and the cache takes it.  h is the freeing thread's heap, for the
 * statistics. */
RAY_INLINE void heap_free_direct(ray_heap_t* h, ray_t* v, bool cache) {
    char*             base = (char*)v - RAY_DIRECT_HDR;
    ray_direct_hdr_t* hdr  = (ray_direct_hdr_t*)base;
    size_t map_size  = hdr->map_size;
    int    swap_fd   = hdr->swap_fd;
    bool   locked    = hdr->locked != 0;
    char*  swap_path = hdr->swap_path;
    if (hdr->huge)   /* read before the cache's links overlay the header */
        atomic_fetch_sub_explicit(&g_direct_huge_outstanding, (int64_t)map_size,
                                  memory_order_relaxed);
    mem_trace_note_free(map_size);
    if (h != &g_heap_none) RAY_STAT(h->stats.free_count++);
    atomic_fetch_sub_explicit(&g_direct_bytes, (int64_t)map_size, memory_order_relaxed);
    atomic_fetch_sub_explicit(&g_direct_count, 1, memory_order_relaxed);
#if RAY_HEAP_FILE_SPILL
    if (swap_fd >= 0) {
        /* File-backed spill: mapped directly (not via ray_vm_alloc), so
         * unmap + uncount by hand, then close and unlink the spill file. */
        munmap(base, map_size);
        ray_sys_track_sub((int64_t)map_size);
        close(swap_fd);
        if (swap_path) { unlink(swap_path); ray_sys_free(swap_path); }
    } else
#else
    (void)swap_fd; (void)swap_path;
#endif
    if (cache && direct_cache_put(base, map_size, locked)) {
        /* Stashed for reuse: pages stay resident, so the block keeps
         * its committed-RAM and watermark accounting; only the live
         * stats above dropped.  Eviction (direct_cache_drain) performs
         * the deferred un-commit + munmap. */
    } else {
        if (locked) heap_unlocked(map_size);
        atomic_fetch_sub_explicit(&g_anon_committed, (int64_t)map_size,
                                  memory_order_relaxed);
        ray_vm_free(base, map_size);   /* munmap + committed-RAM counter -= */
    }
}

/* Return the block of a dying v to wherever it came from, once its owned
 * references are gone.  The tail of the per-node free below, and all the
 * free walk needs: the walk only takes heap blocks (mmod 0), for which the
 * mapped-block arms of ray_free_node have nothing to do. */
RAY_INLINE void ray_free_block(ray_t* v) {
    ray_heap_t* h = ray_tl_free_heap;

    /* Legacy mmod==2 guard */
    if (v->mmod == 2) return;

    /* Direct large allocation: standalone mmap, freed by munmap.  Checked
     * BEFORE any pool masking (a direct block is not a pool member).  Any
     * thread may free it; the counter is a global atomic. */
    if (RAY_UNLIKELY(v->order > RAY_HEAP_MAX_ORDER)) {
        heap_free_direct(h, v, true);
        return;
    }

    uint8_t order = v->order;

    if (order < RAY_ORDER_MIN || order > RAY_HEAP_MAX_ORDER) return;

    mem_trace_note_free(BSIZEOF(order));

#if RAY_MEM_STATS
    size_t block_size = BSIZEOF(order);
#endif

    /* Warm-first ownership check: probe the MRU pool, then scan the warm
     * h->pools[] array.  A hit proves the block is local and yields
     * pool base+order WITHOUT reading the cold pool header 32MB away.
     * Only a full miss falls through to the foreign path.  heap_find_pool
     * returning >=0 is equivalent to the old phdr->heap_id == h->id check. */
    int pidx = -1;
    if (h->last_pool_idx < h->pool_count) {
        uintptr_t pb = (uintptr_t)h->pools[h->last_pool_idx].base;
        uintptr_t pe = pb + BSIZEOF(h->pools[h->last_pool_idx].pool_order);
        if ((uintptr_t)v >= pb && (uintptr_t)v < pe)
            pidx = (int)h->last_pool_idx;
    }
    if (pidx < 0) pidx = heap_find_pool(h, v);

    if (pidx >= 0) {
        /* Local block — base+order from the warm pools array. */
        h->last_pool_idx = (uint32_t)pidx;
        uintptr_t pool_base  = (uintptr_t)h->pools[pidx].base;
        uint8_t   pool_order = h->pools[pidx].pool_order;

        /* Slab fast path */
        if (IS_SLAB_ORDER(order)) {
            int idx = SLAB_INDEX(order);
            if (h->slabs[idx].count < h->slab_cap[idx]) {
                /* rc=1 marks the block held. Coalescing skips it because
                 * its type is never RAY_FREE_TYPE (heap_block_free). */
                ray_atomic_store(&v->rc, 1);
                dfd_add(v);
                h->slabs[idx].stack[h->slabs[idx].count++] = v;
                RAY_STAT(h->stats.free_count++);
                RAY_STAT(h->stats.bytes_allocated -= block_size);
                return;
            }
        }

        heap_coalesce(h, v, pool_base, pool_order);
        RAY_STAT(h->stats.free_count++);
        RAY_STAT(h->stats.bytes_allocated -= block_size);
        return;
    }

    /* Foreign: not in any of our pools.  Push it onto the OWNER's list, not
     * ours.  A block parked here is memory only the owner can reuse, and
     * until this changed nothing but an explicit ray_heap_gc() ever moved it
     * — so a server that never called one had every worker start each query
     * short by the volume the consuming thread was sitting on, and map a
     * fresh pool to make up the difference, forever (issue #439).  Handing
     * the block back at free time makes the growth impossible instead of
     * merely collectable.
     *
     * The registry lookup is unlocked, which is sound because a registered
     * heap outlives every block it owns: threads abandon their heaps rather
     * than destroying them (ray_heap_abandon).
     *
     * Do NOT adjust bytes_allocated: the block stays counted on the owning
     * heap until IT drains and coalesces. */
    ray_pool_hdr_t* phdr = ray_pool_of(v);
    if (RAY_UNLIKELY(!phdr)) return;      /* not inside any live pool */
    uint16_t owner_id = phdr->heap_id;
    ray_heap_t* owner = ray_heap_registry[owner_id % RAY_HEAP_REGISTRY_SIZE];
    /* Not in the registry.  Either the owner was destroyed — its pools went
     * with it and the mapping is gone — or it is merely waiting to be merged
     * (ray_heap_push_pending unregisters first, while the pools stay mapped).
     * The two are indistinguishable from here, so keep the block on our own
     * list: the drain coalesces it against its own pool header and adopts it.
     * Dropping it instead would strand the block and pin its pool against
     * reclamation for the life of the process. */
    if (RAY_UNLIKELY(!owner || owner->id != owner_id)) owner = h;
    /* On a thread with no heap h is g_heap_none, whose list nothing
     * drains: such a block stays live, its pool kept, as no owner is left
     * to take it. */

    dfd_add(v);
    ray_t* head = atomic_load_explicit(&owner->foreign, memory_order_relaxed);
    do {
        v->fl_next = head;
    } while (!atomic_compare_exchange_weak_explicit(
                 &owner->foreign, &head, v,
                 memory_order_release, memory_order_relaxed));
    if (h != &g_heap_none) RAY_STAT(h->stats.free_count++);
}

/* The one-node free: v's owned references through ray_release_owned_refs,
 * then its block.  Everything except the containers ray_free_walks accepts
 * comes through here. */
RAY_INLINE void ray_free_node(ray_t* v) {
#ifdef DEBUG
    if (dfd_contains(v)) dfd_report("ray_free (double free)", v);
#endif

    /* Guard: keep rc=1 while releasing children.  Coalescing also wants
     * the free type (heap_block_free), so the moment ray_release_last left
     * the count at 0 is no opening either. */
    ray_atomic_store(&v->rc, 1);

    /* A mapped block owning a shared region takes its descriptor now: aux
     * lives inside the region it describes. */
    ray_file_map_t* owned_map = (v->mmod == 3) ? v->file_map : NULL;

    /* A mapped string column reaches its own reference through its pool,
     * which is the cheap path and needs no lock — but only while that
     * pointer still leads to the mapped pool.  Read it before the children
     * go, since releasing the pool may be what drops it. */
    ray_file_map_t* col_map = NULL;
    if (v->mmod == 1 && v->type == RAY_STR &&
        v->str_pool && !RAY_IS_ERR(v->str_pool) && v->str_pool->mmod == 3)
        col_map = v->str_pool->file_map;

    ray_release_owned_refs(v);

    ray_heap_t* h = ray_tl_free_heap;

    if (owned_map) {
        ray_file_map_release(owned_map);
        if (h != &g_heap_none) RAY_STAT(h->stats.free_count++);
        return;
    }

    /* File-mapped: munmap */
    if (v->mmod == 1) {
        if (v->type == RAY_TABLE || v->type == RAY_DICT || v->type == RAY_LIST) return;
        /* A column mapped by the store registered its region and holds one
         * of its references.  Looking that up by address rather than through
         * str_pool is the point: a mutated column's pool pointer no longer
         * leads anywhere useful, while its address is what the region was
         * registered under.  The descriptor also carries the true mapped
         * length, so nothing has to re-derive it from a header that the
         * children release may already have taken away. */
        /* col_map is the answer whenever the pool pointer still led to the
         * region, which is every column that was not mutated.  Only one
         * that had its pool swapped — str_pool_cow deep-copies a mapped
         * pool before appending — has to ask the registry, and only a
         * string column was ever registered.  So the lock stays off the
         * ordinary free entirely, and a mutated column pays it once. */
        /* A column loaded with an inline index registered its region too
         * (col.c): the index may have been detached since, and only the
         * descriptor still knows the mapped length. */
        ray_file_map_t* m = col_map;
        if (!m) m = ray_file_map_lookup(v);
        if (m) {
            ray_file_map_release(m);
            if (h != &g_heap_none) RAY_STAT(h->stats.free_count++);
            return;
        }
        if (v->type > 0 && v->type < RAY_TYPE_COUNT) {
            uint8_t esz = ray_sym_elem_size(v->type, v->attrs);
            size_t data_size = 32 + (size_t)v->len * esz;
            if (v->type == RAY_STR) {
                size_t pool_len = 0;
                if (v->str_pool && !RAY_IS_ERR(v->str_pool) && v->str_pool->len > 0)
                    pool_len = (size_t)v->str_pool->len;
                data_size += 32 + pool_len;
            }
            /* Inline index region: a mmap-resident (passenger) index extends the
             * mapping past the payload by its 32-aligned inline region.  Derive
             * that size from the index itself (ray_index_inline_size) rather than
             * stashing it in aux — str_pool occupies _idx_pad on STR columns, and
             * the payload size above already accounts for descriptors + pool.
             * Heap-resident indexes (RAY_MARK_MMAP clear) keep the payload-only
             * formula. */
            if ((v->attrs & RAY_ATTR_HAS_INDEX) && v->index && !RAY_IS_ERR(v->index)) {
                ray_index_t* ix = ray_index_payload(v->index);
                if (ix->markers & RAY_MARK_MMAP) {
                    int64_t region_off = ((int64_t)data_size + 31) & ~(int64_t)31;
                    data_size = (size_t)(region_off + ray_index_inline_size(ix));
                }
            }
            size_t mapped_size = (data_size + 4095) & ~(size_t)4095;
            ray_vm_unmap_file(v, mapped_size);
        } else {
            ray_vm_unmap_file(v, 4096);
        }
        if (h != &g_heap_none) RAY_STAT(h->stats.free_count++);
        return;
    }

    ray_free_block(v);
}

/* --------------------------------------------------------------------------
 * The free walk: nested containers without C recursion
 *
 * Releasing a container drops each child through ray_release, and a child
 * whose count reaches zero is freed through ray_free, which drops ITS
 * children — one ray_free / ray_release_owned_refs / ray_release chain of
 * C frames per level of nesting.  A parse tree a few thousand levels deep
 * (a nested fn literal built for eval) overflowed an 8 MB stack under
 * ASan, and a list nested a million deep overflows it in any build.
 *
 * The kinds that nest without bound — lists, dicts, tables and lambdas —
 * are freed by one loop instead.  A dying container is its own stack frame:
 * to descend into a child the walk parks the parent, writing into the
 * parent's aux bytes the container to resume after it (slice_parent) and
 * the next slot to release (slice_offset).  Nothing reads those bytes
 * again: the parent's count has reached zero so no one else holds it, its
 * rc stays 1 so a buddy free does not coalesce it, and freeing a heap block
 * (ray_free_block) reads its order and pool, or a direct block's header,
 * never its aux.  The walk takes no memory and no stack beyond its own
 * frame, whatever the depth — nothing to run out of inside a free.
 *
 * The order is the recursive one: children in slot order, each subtree
 * freed whole before the next sibling, a container's block after all of
 * its children.  Every other kind is still freed per node; a container it
 * owns (a slice's parent, say) starts a walk of its own, so C frames grow
 * only where the nesting alternates through such a kind, never along a
 * chain of containers.
 * -------------------------------------------------------------------------- */

/* The containers the walk frees.  Heap blocks only: a mapped or borrowed
 * one keeps the per-node path and its mmod arms.  A slice owns just its
 * parent, and an index bit sends ray_release_owned_refs down its own arm
 * first, so both stay per-node too. */
RAY_INLINE bool ray_free_walks(const ray_t* v) {
    if (v->type == RAY_LAMBDA) return v->mmod == 0;
    if (v->type != RAY_LIST && v->type != RAY_DICT && v->type != RAY_TABLE)
        return false;
    return v->mmod == 0 && !(v->attrs & (RAY_ATTR_SLICE | RAY_ATTR_HAS_INDEX));
}

/* How many leading data slots of a walked container are owned references:
 * the ones ray_release_owned_refs drops for its kind. */
_Static_assert(LAMBDA_SLOT_TRUSTED == LAMBDA_SLOTS - 1 &&
               LAMBDA_SLOT_CAPQ == LAMBDA_SLOT_TRUSTED - 1 &&
               LAMBDA_SLOT_CAPROWS == LAMBDA_SLOT_CAPQ - 1 &&
               LAMBDA_SLOT_NLOCALS < LAMBDA_SLOT_CAPROWS,
               "the free walk drops lambda slots 0..CAPROWS except NLOCALS, "
               "the references ray_release_owned_refs drops; the slots after "
               "CAPROWS hold none");

RAY_INLINE int64_t ray_free_walk_width(const ray_t* v) {
    if (v->type == RAY_LIST)   return v->len;
    if (v->type == RAY_LAMBDA) return LAMBDA_SLOT_CAPROWS + 1;  /* NLOCALS cleared */
    return 2;                               /* dict / table: keys, values */
}

/* Claim v for the walk, as ray_free_node claims a block. */
RAY_INLINE void ray_free_walk_enter(ray_t* v) {
#ifdef DEBUG
    if (dfd_contains(v)) dfd_report("ray_free (double free)", v);
#endif
    /* rc=1 while the children go.  Coalescing skips the block anyway: its
     * type is not RAY_FREE_TYPE until heap_insert_block sets it. */
    ray_atomic_store(&v->rc, 1);
    /* A lambda's n_locals slot is not a reference.  The lambda is dying,
     * so clear it and let the loop take slots 0..CAPROWS as one run. */
    if (v->type == RAY_LAMBDA) ((ray_t**)ray_data(v))[LAMBDA_SLOT_NLOCALS] = NULL;
}

static void ray_free_walk(ray_t* v) {
    ray_t*  up = NULL;   /* parked container to resume once v is done */
    int64_t i  = 0;      /* v's next slot to release */
    ray_free_walk_enter(v);
    for (;;) {
        ray_t** slots = (ray_t**)ray_data(v);
        int64_t n     = ray_free_walk_width(v);
        ray_t*  down  = NULL;
        while (i < n) {
            ray_t* c = slots[i++];
            if (!ray_release_last(c)) continue;
            if (!ray_free_walks(c)) { ray_free_node(c); continue; }
            /* A container with no slots has nothing to park the walk for. */
            if (ray_free_walk_width(c) == 0) {
                ray_free_walk_enter(c);
                ray_free_block(c);
                continue;
            }
            down = c;
            break;
        }
        if (down) {
            v->slice_parent = up;
            v->slice_offset = i;
            up = v;
            v  = down;
            i  = 0;
            ray_free_walk_enter(v);
            continue;
        }
        ray_free_block(v);
        if (!up) return;
        v  = up;
        up = v->slice_parent;
        i  = v->slice_offset;
    }
}

void ray_free_last_ref(ray_t* v) {
    if (ray_free_walks(v)) ray_free_walk(v);
    else                   ray_free_node(v);
}

void ray_free(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return;
    if (v->attrs & RAY_ATTR_ARENA) return;  /* arena-owned, bulk-freed */
    ray_free_last_ref(v);
}

/* --------------------------------------------------------------------------
 * Raw buffer allocator: malloc/calloc/realloc/free for plain byte buffers that
 * are NOT ray_t values, backed by the buddy heap (no libc malloc).  The block
 * is a real ray_t header + data; we stamp type=RAY_U8 (no owned children) so
 * ray_free reclaims it without walking elements, and hand back ray_data().  The
 * header sits 32 bytes before the returned pointer; ray_free_raw recovers it.
 * -------------------------------------------------------------------------- */

void* ray_alloc_raw(size_t n) {
    ray_t* v = ray_alloc(n);
    if (!v || RAY_IS_ERR(v)) return NULL;
    v->type = RAY_U8;          /* plain byte vec: ray_free reclaims, no child walk */
    v->len  = (int64_t)n;
    return ray_data(v);
}

void* ray_calloc_raw(size_t n) {
    ray_t* v = ray_alloc_zeroed(n);
    if (!v || RAY_IS_ERR(v)) return NULL;
    v->type = RAY_U8;
    v->len  = (int64_t)n;
    return ray_data(v);
}

void ray_free_raw(void* p) {
    if (!p) return;
    ray_free((ray_t*)((char*)p - 32));   /* 32 = ray_t header before the data */
}

size_t ray_raw_transient_bytes(const void* p) {
    if (!p) return 0;
    const ray_t* v = (const ray_t*)((const char*)p - 32);
    if (!ray_is_direct(v) || ray_direct_file_backed(v)) return 0;
    const ray_direct_hdr_t* hdr = (const ray_direct_hdr_t*)((const char*)v - RAY_DIRECT_HDR);
    /* A locked block's pages go with munmap's own unlock walk, which a
     * madvise cannot shorten (MADV_DONTNEED refuses a locked range).  A
     * small budget's blocks are left to the free (direct_huge_wanted).
     * A block advised for huge pages has its munmap short already (a 4 GB
     * block: 18 ms) and the release would only add its dispatch (30-37 ms
     * in all; a 1B-row grouping ran the same either way), so the release
     * is for a block in small pages — transparent huge pages off, or too
     * few free when it was mapped: there it cut a 4 GB block's free from
     * 440 to 295 ms and the 1B-row grouping from 13.2 to 11 s. */
    if (hdr->locked || hdr->huge || hdr->map_size <= direct_cache_budget() || !direct_big_budget())
        return 0;
#ifdef DEBUG
    atomic_fetch_add_explicit(&g_direct_transient_count, 1, memory_order_relaxed);
#endif
    return ray_block_data_bytes(v);
}

bool ray_raw_discard(void* p, size_t from, size_t upto) {
#if RAY_HEAP_FILE_SPILL && defined(MADV_REMOVE)
    if (!p || upto <= from) return false;
    ray_t* v = (ray_t*)((char*)p - 32);
    /* An anonymous block is below the watermark, and the direct-block
     * cache keeps it resident for its next use: left alone. */
    if (!ray_is_direct(v) || !ray_direct_file_backed(v)) return false;
    size_t room = ray_block_data_bytes(v);
    if (upto > room) upto = room;
    long ps = sysconf(_SC_PAGESIZE);
    uintptr_t pg = ps > 0 ? (uintptr_t)ps : 4096;
    /* whole pages only, and never the first: it holds the headers */
    uintptr_t first = ((uintptr_t)p + pg - 1) & ~(pg - 1);
    uintptr_t lo = ((uintptr_t)p + from) & ~(pg - 1);
    uintptr_t hi = ((uintptr_t)p + upto) & ~(pg - 1);
    if (lo < first) lo = first;
    if (hi <= lo) return false;
    /* punched out of the spill file: a dirty page is dropped, not written */
    return madvise((void*)lo, hi - lo, MADV_REMOVE) == 0;
#else
    /* No way to punch a mapped range here (macOS has no MADV_REMOVE, and
     * F_PUNCHHOLE does not say what it does to pages mapped shared): the
     * pages stay until the block is freed, as before. */
    (void)p; (void)from; (void)upto;
    return false;
#endif
}

/* Resize direct block v in place: the kernel moves its pages (mremap), so
 * nothing is copied and no second block is held while it grows.  A locked
 * block is unlocked around the move and locked again at its new size, under
 * the bound (heap_lock): locked on fault, so the capacity it has not written
 * yet takes no memory.  NULL, with v untouched, where that
 * cannot be done — not a direct block, a spill file or huge pages behind it,
 * growth past the watermark (the caller's fresh block may spill), or no
 * mremap (not Linux).  For a block of plain bytes that has one holder. */
ray_t* ray_block_resize(ray_t* v, size_t data_size) {
#if defined(RAY_OS_LINUX)
    if (!v || v->mmod != 0 || !ray_is_direct(v)) return NULL;
    if (data_size > SIZE_MAX - RAY_DIRECT_HDR - 32 - 4095) return NULL;
    ray_direct_hdr_t* hdr = (ray_direct_hdr_t*)((char*)v - RAY_DIRECT_HDR);
    if (hdr->swap_fd >= 0 || hdr->huge) return NULL;
    size_t old_size = hdr->map_size;
    size_t map_size = (RAY_DIRECT_HDR + 32 + data_size + 4095) & ~(size_t)4095;
    if (map_size == old_size) return v;
    if (map_size > old_size && heap_anon_would_exceed(map_size - old_size)) return NULL;
    bool was_locked = hdr->locked != 0;
    if (was_locked) { heap_unlock(hdr, old_size); hdr->locked = 0; }
    void* base = mremap(hdr, old_size, map_size, MREMAP_MAYMOVE);
    if (base == MAP_FAILED) {
        if (was_locked) hdr->locked = heap_lock(hdr, old_size);
        return NULL;
    }
    hdr = (ray_direct_hdr_t*)base;
    hdr->map_size = map_size;
    if (map_size > old_size) {
        int64_t d = (int64_t)(map_size - old_size);
        ray_sys_track_add(d);
        heap_anon_commit(d, false, true);
        atomic_fetch_add_explicit(&g_direct_bytes, d, memory_order_relaxed);
    } else {
        int64_t d = (int64_t)(old_size - map_size);
        ray_sys_track_sub(d);
        atomic_fetch_sub_explicit(&g_anon_committed, d, memory_order_relaxed);
        atomic_fetch_sub_explicit(&g_direct_bytes, d, memory_order_relaxed);
    }
    if (was_locked && !heap_anon_would_exceed(0)) hdr->locked = heap_lock(base, map_size);
    mem_trace_note_free(old_size);
    mem_trace_note_alloc(map_size);
    return (ray_t*)((char*)base + RAY_DIRECT_HDR);
#else
    (void)v; (void)data_size;
    return NULL;
#endif
}

/* ray_realloc_raw past the capacity of direct block v: in place, or copied
 * once into a new block and the old one unmapped at once.  Kept in the
 * direct-block cache, every block of a doubling buffer stayed resident
 * beside its successor (#3550). */
static __attribute__((noinline)) void* raw_grow_direct(ray_t* v, size_t n, size_t cur) {
    ray_t* nv = ray_block_resize(v, n);
    if (nv) { nv->len = (int64_t)n; return ray_data(nv); }
    void* np = ray_alloc_raw(n);
    if (!np) return NULL;
    memcpy(np, ray_data(v), cur);
    heap_free_direct(ray_tl_free_heap, v, false);
    return np;
}

void* ray_realloc_raw(void* p, size_t n) {
    if (!p) return ray_alloc_raw(n);
    ray_t* v = (ray_t*)((char*)p - 32);
    size_t cur = ray_block_data_bytes(v);   /* data capacity (buddy or direct) */
    if (n <= cur) { v->len = (int64_t)n; return p; }
    if (RAY_UNLIKELY(ray_is_direct(v))) return raw_grow_direct(v, n, cur);
    void* np = ray_alloc_raw(n);
    if (!np) return NULL;
    memcpy(np, p, cur);                     /* copy the whole old block (>= valid bytes) */
    ray_free_raw(p);
    return np;
}

/* --------------------------------------------------------------------------
 * ray_alloc_copy
 * -------------------------------------------------------------------------- */

ray_t* ray_alloc_copy(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return NULL;
    size_t data_size;
    if (v->type >= RAY_UNARY && v->type <= RAY_VARY) {
        /* A builtin's registered name (ray_fn_own_sym).  Told by the type
         * before the flags: a special form's is the slice's bit. */
        data_size = sizeof(int64_t);
    } else if (v->attrs & RAY_ATTR_SLICE) {
        /* Slice blocks are header-only views; their .len reflects the
         * slice extent on the parent, not their own storage.  A naive
         * len*esz would overrun the 32-byte header.  ray_retain_owned_refs
         * then bumps slice_parent's rc, keeping the view valid. */
        data_size = 0;
    } else if (ray_is_atom(v)) {
        data_size = 0;
    } else if (v->type == RAY_TABLE || v->type == RAY_DICT) {
        data_size = 2 * sizeof(ray_t*);
    } else if (RAY_IS_PARTED(v->type) || v->type == RAY_MAPCOMMON) {
        int64_t n_ptrs = v->len;
        if (v->type == RAY_MAPCOMMON) n_ptrs = 2;
        if (n_ptrs < 0) return ray_error("oom", NULL);
        data_size = (size_t)n_ptrs * sizeof(ray_t*);
    } else if (v->type == RAY_ENCCOL) {
        data_size = sizeof(void*);          /* the payload pointer; payload is refcounted */
    } else if (v->type == RAY_LIST) {
        /* RAY_LIST has type==0, which the generic branch below (t <= 0)
         * would route to data_size=0, silently producing a header-only copy
         * whose item-pointer area is uninitialised — a shallow COW of a
         * shared list would then lose every element.  Handle explicitly. */
        if (v->len < 0 || (uint64_t)v->len > SIZE_MAX / sizeof(ray_t*))
            return ray_error("oom", NULL);
        data_size = (size_t)ray_len(v) * sizeof(ray_t*);
    } else {
        int8_t t = ray_type(v);
        if (t <= 0 || t >= RAY_TYPE_COUNT)
            data_size = 0;
        else {
            uint8_t esz = ray_sym_elem_size(t, v->attrs);
            if (v->len < 0 || (esz > 0 && (uint64_t)v->len > SIZE_MAX / esz))
                return ray_error("oom", NULL);
            data_size = (size_t)ray_len(v) * esz;
        }
    }
    ray_t* copy = ray_alloc(data_size);
    if (!copy) return NULL;

    /* The header is copied around v's rc word, never through it: the other
     * holders of a block shared across threads move its count atomically
     * while this copy runs, and a plain read of it is a data race.  mmod
     * and order stay the new block's own (allocator metadata). */
    if (v->type == RAY_LIST) {
        /* Private table column lists can publish classification concurrently. */
        for (size_t i = 0; i < sizeof copy->aux; i++)
            copy->aux[i] = __atomic_load_n(&v->aux[i], __ATOMIC_RELAXED);
    } else {
        memcpy(copy->aux, v->aux, sizeof copy->aux);
    }
    copy->type  = v->type;
    copy->attrs = v->attrs;
    _Static_assert(offsetof(ray_t, mmod) == sizeof(((ray_t*)0)->aux) &&
                   offsetof(ray_t, rc) == offsetof(ray_t, attrs) + 1 &&
                   offsetof(ray_t, len) == offsetof(ray_t, rc) + sizeof(uint32_t) &&
                   offsetof(ray_t, data) == offsetof(ray_t, len) + sizeof(int64_t),
                   "the header copy skips exactly mmod, order and rc");
    memcpy((char*)copy + offsetof(ray_t, len), (const char*)v + offsetof(ray_t, len),
           sizeof copy->len + data_size);
    if (RAY_UNLIKELY(ray_rc_sync))
        ray_atomic_store(&copy->rc, 1);
    else
        copy->rc = 1;
    /* A table's key map (RAY_IDX_UKEY, ops/idxop.h) describes the rows of the
     * table it was built for and upsert mutates it in place, recording the
     * row count it now covers.  Two tables sharing one would each be writing
     * their own count into it, so a copy starts without it and builds its own
     * on demand.  Nothing else attaches an index to a RAY_TABLE, so clearing
     * the bit here cannot discard anything else.  Before retain, so the copy
     * never takes a reference it does not keep. */
    if (copy->type == RAY_TABLE && (copy->attrs & RAY_ATTR_HAS_INDEX)) {
        copy->index    = NULL;
        copy->_idx_pad = NULL;
        copy->attrs   &= (uint8_t)~RAY_ATTR_HAS_INDEX;
    }

    if (!ray_retain_owned_refs(copy)) {
        /* Deep-clone of an owned resource failed (e.g. HNSW index OOM).
         * The copy's owned state has already been neutralized, so a plain
         * ray_free won't touch the source's resources. */
        ray_free(copy);
        return ray_error("oom", NULL);
    }
    return copy;
}

/* --------------------------------------------------------------------------
 * ray_scratch_alloc / ray_scratch_realloc
 * -------------------------------------------------------------------------- */

ray_t* ray_scratch_alloc(size_t data_size) {
    return ray_alloc(data_size);
}

ray_t* ray_scratch_realloc(ray_t* v, size_t new_data_size) {
    ray_t* new_v = ray_alloc(new_data_size);
    if (!new_v) return NULL;
    if (v && !RAY_IS_ERR(v)) {
        size_t old_data;
        if (v->attrs & RAY_ATTR_SLICE)
            old_data = 0;  /* slice blocks are header-only — no own storage */
        else if (ray_is_atom(v))
            old_data = 0;
        else if (v->type == RAY_LIST) {
            if (v->len < 0) { old_data = 0; }
            else old_data = (size_t)ray_len(v) * sizeof(ray_t*);
        } else if (v->type == RAY_TABLE || v->type == RAY_DICT) {
            old_data = 2 * sizeof(ray_t*);
        } else if (RAY_IS_PARTED(v->type) || v->type == RAY_MAPCOMMON) {
            int64_t n_ptrs = v->len;
            if (v->type == RAY_MAPCOMMON) n_ptrs = 2;
            if (n_ptrs < 0) n_ptrs = 0;
            old_data = (size_t)n_ptrs * sizeof(ray_t*);
        } else {
            int8_t t = ray_type(v);
            old_data = (t > 0 && t < RAY_TYPE_COUNT && v->len >= 0) ?
                       (size_t)ray_len(v) * ray_sym_elem_size(t, v->attrs) : 0;
        }
        /* Clamp old_data to actual allocation size */
        if (v->mmod == 0 && v->order >= RAY_ORDER_MIN) {
            size_t alloc_data = ray_block_data_bytes(v);  /* buddy or direct */
            if (old_data > alloc_data) old_data = alloc_data;
        }
        size_t copy_data = old_data < new_data_size ? old_data : new_data_size;
        uint8_t new_mmod = new_v->mmod;
        uint8_t new_order = new_v->order;
        memcpy(new_v, v, 32 + copy_data);
        new_v->mmod = new_mmod;
        new_v->order = new_order;
        if (RAY_UNLIKELY(ray_rc_sync))
            ray_atomic_store(&new_v->rc, 1);
        else
            new_v->rc = 1;
        /* Ownership transfers via memcpy — no retain needed on new_v.
         * Detach nulls old pointers so ray_free won't double-release. */
        if (!(v->attrs & RAY_ATTR_ARENA)) {
            ray_detach_owned_refs(v);
            ray_free(v);
        }
    }
    return new_v;
}

/* --------------------------------------------------------------------------
 * ray_mem_stats
 * -------------------------------------------------------------------------- */

void ray_mem_peak_reset_for_test(void) {
    if (ray_tl_heap) RAY_STAT(ray_tl_heap->stats.peak_bytes = ray_tl_heap->stats.bytes_allocated);
}

void ray_mem_stats(ray_mem_stats_t* out) {
    if (ray_tl_heap)
        *out = ray_tl_heap->stats;
    else
        memset(out, 0, sizeof(*out));
    int64_t sc = 0, sp = 0;
    ray_sys_get_stat(&sc, &sp);
    out->sys_current = (size_t)sc;
    out->sys_peak    = (size_t)sp;
    int64_t mc = 0, mp = 0;
    ray_sys_get_mapped(&mc, &mp);
    out->sys_mapped      = (size_t)mc;
    out->sys_mapped_peak = (size_t)mp;
    /* Direct large allocations are process-wide (not per-thread) — overlay the
     * global counters so bytes_allocated + direct_bytes is the true live
     * object footprint (buddy blocks + exact direct mmaps). */
    out->direct_bytes = (size_t)atomic_load_explicit(&g_direct_bytes, memory_order_relaxed);
    out->direct_count = (size_t)atomic_load_explicit(&g_direct_count, memory_order_relaxed);
}

/* --------------------------------------------------------------------------
 * Heap lifecycle
 * -------------------------------------------------------------------------- */


/* Heaps whose thread exited: still registered, keeping the pools that hold a
 * live or queued block (ray_heap_abandon unmaps the empty ones), waiting for
 * the next thread to adopt them.  Guarded by the registry lock — pushed and
 * popped once per thread lifetime, never on an allocation path. */
static ray_heap_t* g_heap_idle = NULL;

/* The spill directory, as ray_heap_init resolves it (see there). */
static void heap_swap_dir(char* out, size_t cap) {
    const char* env = getenv("RAY_HEAP_SWAP");
    if (!(env && *env)) env = getenv("TMPDIR");
    const char* sp = (env && *env && strlen(env) < cap - 16) ? env : "/tmp";
    size_t sp_len = strlen(sp);
    memcpy(out, sp, sp_len);
    out[sp_len] = '\0';
    if (sp_len > 0 && out[sp_len - 1] != '/' && sp_len < cap - 1) {
        out[sp_len] = '/';
        out[sp_len + 1] = '\0';
    }
}

/* --------------------------------------------------------------------------
 * Off-heap system blocks
 *
 * ray_sys_alloc serves storage that lives outside the per-thread heaps: the
 * string arenas of the symbol table and the column domains, their hash
 * tables, index-build scratch.  It counts toward the anonymous watermark like
 * pools and direct blocks, so -m (or the default) bounds it too, and a block
 * of RAY_SYS_SPILL_MIN bytes or more that would cross the watermark is mapped
 * over a spill file instead (#712), or taken from RAM when no spill file can be
 * made.  The file is unlinked and its descriptor closed at once — the mapping
 * keeps it — so spilled blocks hold no fds.  Either way the block reads zero
 * (fresh anonymous memory, or a new file created O_EXCL and preallocated),
 * which ray_sys_alloc promises its callers (mem/sys.h): it never comes from
 * the direct-block cache.
 * -------------------------------------------------------------------------- */
#define RAY_SYS_SPILL_MIN ((size_t)1 << 20)

#if RAY_HEAP_FILE_SPILL
static void* heap_sys_map_file(size_t size) {
    static _Atomic uint64_t sys_swap_counter = 0;
    char path[320];
    heap_swap_dir(path, 256);
    size_t plen = strlen(path);
    snprintf(path + plen, sizeof(path) - plen, "raysys_%d_%llu.dat", (int)getpid(),
             (unsigned long long)atomic_fetch_add_explicit(&sys_swap_counter, 1,
                                                           memory_order_relaxed));
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return NULL;
    void* p = NULL;
    if (heap_preallocate(fd, 0, (off_t)size) == 0) {
        p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) p = NULL;
        else heap_spill_no_fork(p, size);
    }
    unlink(path);
    close(fd);
    if (p) ray_sys_track_add((int64_t)size);   /* committed working set, as a spilled pool */
    return p;
}
#endif

void* ray_heap_sys_map(size_t size, bool* spilled, bool* locked) {
    *spilled = false;
    *locked = false;
    void* p = NULL;
    bool big = size >= RAY_SYS_SPILL_MIN;   /* could spill, so ray_heap_relieve counts it */
#if RAY_HEAP_FILE_SPILL
    bool to_file = big && heap_anon_would_exceed(size) && heap_make_room(size);
    if (!to_file) p = ray_vm_alloc(size);
    if (p && big) *locked = heap_lock(p, size);   /* under the watermark: to_file is false */
    if (!p && big) {
        p = heap_sys_map_file(size);
        if (p) { *spilled = true; heap_anon_spilled(); return p; }
    }
    /* No spill file (no writable spill directory, disk full): RAM rather
     * than failing — callers of ray_sys_alloc grow core tables with it. */
    if (!p && to_file) {
        p = ray_vm_alloc(size);
        if (p) heap_anon_spilled();
    }
#else
    p = ray_vm_alloc(size);
#endif
    if (p) heap_anon_commit((int64_t)size, big, big);
    return p;
}

void ray_heap_sys_unmap(void* p, size_t size, bool spilled, bool locked) {
    if (!p) return;
    if (locked) heap_unlocked(size);
#if RAY_HEAP_FILE_SPILL
    if (spilled) {
        munmap(p, size);
        ray_sys_track_sub((int64_t)size);
        return;
    }
#else
    (void)spilled;
#endif
    atomic_fetch_sub_explicit(&g_anon_committed, (int64_t)size, memory_order_relaxed);
    ray_vm_free(p, size);
}

/* Defined with the pool reclaim below. */
static void heap_adopt_record(ray_heap_t* h);
static void heap_adopt_forget(ray_heap_t* h);
static void heap_adopt_carry(ray_heap_t* dst, ray_heap_t* src);
static bool heap_destroy_hand_on(ray_heap_t* h);

void ray_heap_env_read(ray_heap_env_t* env) {
    env->slab_budget = RAY_SLAB_BUDGET;
    const char* b = getenv("RAY_SLAB_BUDGET");
    if (b && *b) {
        char* end = NULL;
        unsigned long long bv = strtoull(b, &end, 10);
        if (end && *end == '\0' && bv > 0) env->slab_budget = (size_t)bv;
    }
    _Static_assert(sizeof(env->swap_path) == sizeof(((ray_heap_t*)0)->swap_path),
                   "the snapshot holds a heap's swap path");
    heap_swap_dir(env->swap_path, sizeof(env->swap_path));
}

void ray_heap_init(void) {
    if (ray_tl_heap) return;
    ray_heap_env_t env;
    ray_heap_env_read(&env);
    ray_heap_init_env(&env, ray_heap_take_idle(&env));
}

/* Adopt an abandoned heap before mapping a new one: a heap that is never
 * destroyed can be looked up on the lock-free cross-thread free path
 * without racing a munmap.  It comes with only the pools that still hold a
 * live block (heap_abandon_pools).  Made ready here, on the taker's thread,
 * whichever thread binds it after: its walk of the old owner's blocks must
 * not overlap work that frees into them on the taker's side (a pool's
 * workers are handed theirs by the pool's creator for that reason). */
ray_heap_t* ray_heap_take_idle(const ray_heap_env_t* env) {
    ray_registry_lock();
    ray_heap_t* reuse = g_heap_idle;
    if (reuse) g_heap_idle = reuse->idle_next;
    ray_registry_unlock();
    if (!reuse) return NULL;
    reuse->idle_next = NULL;
    /* Environment belongs to the adopting thread, not the old owner. */
    memcpy(reuse->swap_path, env->swap_path, sizeof(reuse->swap_path));
    /* Blocks of this heap freed by other threads while it was idle sat on
     * its foreign list, which only an owner drains: take them back now, as
     * its thread did when it left, so the adopter starts with that memory
     * on its freelists rather than queued (and with nothing of the old
     * owner's pending, for code that reads the list). */
    heap_drain_foreign(reuse);
    heap_adopt_record(reuse);
    return reuse;
}

void ray_heap_give_back(ray_heap_t* h) {
    ray_registry_lock();
    h->idle_next = g_heap_idle;
    g_heap_idle = h;
    ray_registry_unlock();
}

void ray_heap_init_env(const ray_heap_env_t* env, ray_heap_t* taken) {
    if (ray_tl_heap) return;
    if (taken) {
        ray_heap_set_tl(taken);
        return;
    }

    size_t heap_sz = (sizeof(ray_heap_t) + 4095) & ~(size_t)4095;
    ray_heap_t* h = (ray_heap_t*)ray_vm_alloc(heap_sz);
    /* A silent return here leaves ray_tl_heap NULL, so every later
     * ray_alloc on this thread fails and the caller sees a baffling
     * downstream error (e.g. a save returning IO) with no hint that the
     * heap never came up.  Make both init failure modes loud. */
    if (!h) {
        fprintf(stderr, "ray_heap_init: ray_vm_alloc(%zu) failed (errno=%d %s) "
                        "— heap not initialized\n",
                heap_sz, errno, strerror(errno));
        return;
    }
    memset(h, 0, heap_sz);

    /* Bitmap-based ID: acquire reusable ID via atomic CAS */
    int id = heap_id_acquire();
    if (id < 0) {
        fprintf(stderr, "ray_heap_init: heap-ID pool exhausted "
                        "— heap not initialized\n");
        ray_vm_free(h, heap_sz);
        return;  /* ID pool exhausted */
    }
    h->id = (uint16_t)id;

    /* Initialize circular sentinel freelists */
    for (int i = 0; i < RAY_HEAP_FL_SIZE; i++)
        fl_init(&h->freelist[i]);

    /* Register in global heap registry once the freelists are set up (lock:
     * serialize the slot write against a concurrent register / unregister;
     * its release makes the initialised heap what a reader that takes it
     * sees). */
    ray_registry_lock();
    ray_heap_registry[h->id % RAY_HEAP_REGISTRY_SIZE] = h;
    ray_registry_unlock();

    /* Per-order slab push caps from the byte budget (env-overridable).
     * cap[o] = clamp(budget / 2^o, 1, RAY_SLAB_CACHE_SIZE): large orders
     * keep fewer entries, giving a predictable per-thread RSS ceiling. */
    {
        size_t budget = env->slab_budget;
        for (int i = 0; i < RAY_SLAB_ORDERS; i++) {
            size_t bsize = BSIZEOF(RAY_SLAB_MIN + i);
            size_t cap = budget / bsize;
            if (cap < 1) cap = 1;
            if (cap > RAY_SLAB_CACHE_SIZE) cap = RAY_SLAB_CACHE_SIZE;
            h->slab_cap[i] = (uint32_t)cap;
        }
    }

    /* Resolve swap directory for the file-backed pool fallback.  Order:
     * RAY_HEAP_SWAP override → TMPDIR → /tmp.  /tmp is the default rather
     * than the working directory, which may be read-only or shared (the old
     * "./" default littered CWD with large sparse files or failed outright);
     * swap files carry the pid so they never collide.  A trailing slash is
     * always ensured so heap_add_pool can concatenate `<swap_path><filename>`
     * unconditionally.  An empty / over-long value is rejected in favour of
     * the next option (heap_swap_dir, via ray_heap_env_read). */
    memcpy(h->swap_path, env->swap_path, sizeof(h->swap_path));

    ray_heap_set_tl(h);
}

/* Forward decl — released before this heap's pools are munmap'd so a
 * stale thread-local trace doesn't survive the destroy and crash a
 * subsequent ray_eval_str → ray_clear_error_trace call when the next
 * heap takes over.  Lives in src/lang/eval.c. */
extern void ray_clear_error_trace(void);
/* The line-start indexes hold references to texts: dropped with the trace
 * (src/lang/nfo.c). */
extern void ray_nfo_line_cache_clear(void);
/* And the keys a caught error's frames share (src/lang/eval.c). */
extern void ray_try_trace_keys_clear(void);
/* And the views of cells map gives its function (src/ops/collection.c). */
extern void ray_iter_views_clear(void);
/* And the node arrays kept for the next graphs (src/ops/graph.c). */
extern void ray_graph_nodes_clear(void);

void ray_heap_abandon(void) {
    ray_heap_t* h = ray_tl_heap;
    if (!h) return;

    /* Thread-local refs into this heap must go before another thread owns
     * it, or the next ray_eval_str on the adopting thread would release a
     * trace this thread already handed on. */
    ray_clear_error_trace();
    ray_nfo_line_cache_clear();
    ray_try_trace_keys_clear();
    ray_iter_views_clear();
    ray_parted_cache_clear();
    ray_graph_nodes_clear();

    /* Take back whatever was freed to us while we ran, so the heap is
     * handed on with its memory on its freelists rather than on a list the
     * adopter has to notice. */
    heap_drain_foreign(h);
    heap_abandon_pools(h);
    heap_adopt_forget(h);   /* the next adopter records its own */

    ray_registry_lock();
    h->idle_next = g_heap_idle;
    g_heap_idle = h;
    ray_registry_unlock();

    ray_heap_set_tl(NULL);
}

/* Real teardown: unregisters the heap and munmaps its pools.
 *
 * ONLY valid when no other thread can still be freeing blocks that belong to
 * this heap — process shutdown after the worker pool is joined, or a
 * single-threaded test.  A thread that merely exits must call
 * ray_heap_abandon instead; see the comment on that function. */
void ray_heap_destroy(void) {
    ray_heap_t* h = ray_tl_heap;
    if (!h) return;

    /* Drop any thread-local refs into THIS heap's memory before we
     * unmap its pools.  Ordering matters: release while the backing
     * memory is still mapped; once the for-loop below munmap's the
     * pools, dereferencing g_error_trace becomes UB. */
    ray_clear_error_trace();
    ray_nfo_line_cache_clear();
    ray_try_trace_keys_clear();
    ray_iter_views_clear();
    ray_parted_cache_clear();
    ray_graph_nodes_clear();

    /* FILE sym-domain string atoms used to live on the per-thread buddy
     * heap, requiring a drop here so the process-global cache never handed
     * out a domain backed by this heap's freed memory.  They now live in a
     * per-domain malloc arena (RAY_ATTR_ARENA, thread-independent), so the
     * cache safely outlives any heap teardown — no drop needed. */

    /* A live block an ended thread left in this heap outlives this
     * thread's own (#2114). */
    if (heap_destroy_hand_on(h)) return;
    heap_adopt_forget(h);

    uint16_t saved_id = h->id;

    /* Unregister first so a free that is still to resolve an owner cannot
     * pick this heap up.  The lock serializes the slot write against
     * ray_heap_init / ray_heap_abandon.
     *
     * The cross-heap foreign-list purge that used to live here is gone with
     * the design it belonged to: a block of h's can no longer be sitting on
     * some OTHER heap's foreign list, because a cross-thread free routes the
     * block to its owner.  With it goes the tearing hazard of walking a
     * neighbour's singly-linked list while its owner mutates it. */
    ray_registry_lock();
    ray_heap_registry[h->id % RAY_HEAP_REGISTRY_SIZE] = NULL;
    ray_registry_unlock();

    /* Anything queued for us dies with the pools it lives in — the blocks are
     * free memory inside mappings we are about to drop. */
    atomic_store_explicit(&h->foreign, NULL, memory_order_relaxed);

    /* Skip flush_slabs — all pools are about to be munmap'd. */

    /* Munmap all tracked pools.  File-backed pools also need their fd
     * closed and their tempfile unlinked so the swap directory doesn't
     * accumulate orphans. */
    for (uint32_t i = 0; i < h->pool_count; i++) {
        ray_pool_hdr_t* hdr = (ray_pool_hdr_t*)h->pools[i].base;
        dfd_purge_range((uintptr_t)h->pools[i].base,
                        (uintptr_t)h->pools[i].base + BSIZEOF(h->pools[i].pool_order));
        if (h->pools[i].locked) heap_unlocked(BSIZEOF(h->pools[i].pool_order));
        ray_vm_free(hdr->vm_base, BSIZEOF(h->pools[i].pool_order));
        if (h->pools[i].backed) {
            atomic_fetch_sub_explicit(&g_spill_pools, 1, memory_order_relaxed);
            if (h->pools[i].swap_fd >= 0) close(h->pools[i].swap_fd);
            if (h->pools[i].swap_path) {
                unlink(h->pools[i].swap_path);
                ray_sys_free(h->pools[i].swap_path);
            }
        } else {
            atomic_fetch_sub_explicit(&g_anon_committed,
                (int64_t)BSIZEOF(h->pools[i].pool_order), memory_order_relaxed);
        }
    }

    size_t heap_sz = (sizeof(ray_heap_t) + 4095) & ~(size_t)4095;
    ray_vm_free(h, heap_sz);
    ray_heap_set_tl(NULL);

    /* Release bitmap ID after all memory is freed */
    heap_id_release(saved_id);
}

/* heap_return_foreign_freelist used to walk this heap's freelists looking for
 * blocks that belong to somebody else and hand them back.  Nothing can put
 * such a block there any more — a cross-thread free goes straight to the
 * owner's list, and a drain only ever coalesces the draining heap's own
 * blocks — so the whole pass is gone. */

#ifdef DEBUG
/* Walk every freelist of `gh`; abort on NULL links or cycles.  Run at GC
 * entry on the heaps the collection works on (heap_each_owned), so
 * corruption is caught at the same point the release build crashes (issue
 * #240), but deterministically.  Not on every registered heap: another
 * may be its owner's to allocate from right now. */
static void dfd_validate_freelists(ray_heap_t* gh, void* ctx) {
    (void)ctx;
    for (int ord = RAY_ORDER_MIN; ord < RAY_HEAP_FL_SIZE; ord++) {
        ray_fl_head_t* fh = &gh->freelist[ord];
        ray_t* blk = fh->fl_next;
        int64_t steps = 0;
        while (blk != (ray_t*)fh) {
            if (!blk) {
                fprintf(stderr, "\n=== DFD: NULL link in heap %u freelist order %d ===\n",
                        gh->id, ord);
                dfd_report("freelist NULL link", NULL);
            }
            if (++steps > (int64_t)1e8) {
                fprintf(stderr, "\n=== DFD: cycle in heap %u freelist order %d ===\n",
                        gh->id, ord);
                dfd_report("freelist cycle", blk);
            }
            blk = blk->fl_next;
        }
    }
}
#endif

/* Number of maintenance visits a free block must survive on a freelist
 * before pass 5 hands its pages back; a block whose attrs exceed it has
 * already been released and must not be released again.  File scope
 * because the idle decay below shares the marker. */
#define RAY_FREE_AGE_RELEASE   3
/* Below this order a block has no whole page to give back once its first
 * page — which carries the freelist links — is kept, so every release walk
 * starts here. */
#define RAY_RELEASE_MIN_ORDER  13

/* Which pools a reclaim may unmap: oversized ones (gc pass 4), spill ones
 * (the idle decay, an abandoned heap, a relief that acts — releasing a
 * spill block's pages frees nothing, see heap_release_free_pages), or
 * anonymous ones (heap_make_room, ray_heap_relieve). */
#define RAY_RECLAIM_OVERSIZED  1u
#define RAY_RECLAIM_SPILL      2u
#define RAY_RECLAIM_ANON       4u
/* With the above: the heap's last pool too, which a heap otherwise keeps —
 * for a heap its thread is leaving (heap_abandon_pools), which may stay
 * idle for the rest of the process. */
#define RAY_RECLAIM_LAST       8u

static bool heap_reclaim_admits(const ray_pool_entry_t* pe, unsigned mode) {
    return ((mode & RAY_RECLAIM_OVERSIZED) && pe->pool_order > RAY_HEAP_POOL_ORDER)
        || ((mode & RAY_RECLAIM_SPILL) && pe->backed)
        || ((mode & RAY_RECLAIM_ANON) && !pe->backed);
}

/* The pools of h that `mode` admits and that may be entirely free, into
 * out[]; returns how many.  h's foreign list must have been drained and its
 * slab cache flushed: every free block is then coalesced as far as it goes,
 * so an empty pool holds exactly the cascade heap_add_pool cut it into — one
 * free block of each order k from RAY_ORDER_MIN to pool_order-1, at offset
 * 2^k.  No free block at order RAY_HEAP_POOL_ORDER-1 or above therefore rules
 * out every pool at once (a clear avail bit is exact; only a set one can be
 * stale), and otherwise one header per cascade offset settles a pool — the
 * offset is always the start of a block, never inside one, since only a
 * block starting at the pool header could span it.  A filter, not the test:
 * heap_find_empty_pools confirms.  A parked
 * pool is not a candidate: it is empty by construction, and its blocks are
 * on no list. */
static uint32_t heap_empty_pool_candidates(ray_heap_t* h, unsigned mode,
                                           uint32_t* out) {
    if (h->pool_count <= ((mode & RAY_RECLAIM_LAST) ? 0u : 1u)) return 0;
    if (!(h->avail & (UINT64_MAX << (RAY_HEAP_POOL_ORDER - 1)))) return 0;
    uint32_t n = 0;
    for (uint32_t p = 0; p < h->pool_count; p++) {
        if (h->pools[p].parked || !heap_reclaim_admits(&h->pools[p], mode)) continue;
        uintptr_t pb = (uintptr_t)h->pools[p].base;
        int k = h->pools[p].pool_order - 1;
        for (; k >= RAY_ORDER_MIN; k--) {
            ray_t* b = (ray_t*)(pb + BSIZEOF(k));
            if (!heap_block_free(b, (uint8_t)k)) break;
        }
        if (k < RAY_ORDER_MIN) out[n++] = p;
    }
    return n;
}

/* Set empty[p] for each unparked pool p of h that `mode` admits and whose
 * bytes are all free; returns how many.  empty[] has h->pool_count entries,
 * zeroed by the caller.  The caller vouches that h is quiescent — its own
 * heap, or a parked worker's with ray_parallel_flag clear — and has drained
 * h's foreign list and flushed its slab cache; a block in either is not on a
 * freelist, so its pool is not empty as far as this goes.
 *
 * Emptiness is "every byte of the pool but its header is on h's freelists".
 * A block of h's that is live, or queued anywhere, is by construction not
 * there, so it shows up as a shortfall — no cross-heap scan is needed, since
 * a free always routes a block to its owner.  One walk of h's freelists
 * sums the free bytes of every candidate at once: walking them once per
 * pool made a boundary O(pools x free blocks), a quarter of a second on a
 * fragmented heap of a few hundred MB.  The walk only runs when the
 * candidate filter above found something, and an empty pool's blocks are
 * the cascade, so they come off the lists by offset rather than by a second
 * walk (heap_pool_unlist). */
static uint32_t heap_find_empty_pools(ray_heap_t* h, unsigned mode, uint8_t* empty) {
    uint32_t cand[RAY_MAX_POOLS];
    uint32_t n = heap_empty_pool_candidates(h, mode, cand);
    if (n == 0) return 0;

    /* Candidates by base, so a block finds its pool by binary search. */
    uint8_t top = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = cand[i];
        uint32_t j = i;
        for (; j > 0 && (uintptr_t)h->pools[cand[j - 1]].base
                        > (uintptr_t)h->pools[c].base; j--)
            cand[j] = cand[j - 1];
        cand[j] = c;
        if (h->pools[c].pool_order > top) top = h->pools[c].pool_order;
    }
    size_t free_bytes[RAY_MAX_POOLS];
    memset(free_bytes, 0, n * sizeof(free_bytes[0]));
    for (int ord = RAY_ORDER_MIN; ord < top; ord++) {
        if (!(h->avail & (1ULL << ord))) continue;
        ray_fl_head_t* fh = &h->freelist[ord];
        for (ray_t* blk = fh->fl_next; blk != (ray_t*)fh; blk = blk->fl_next) {
            uintptr_t a = (uintptr_t)blk;
            uint32_t lo = 0, hi = n;   /* first candidate based above a */
            while (lo < hi) {
                uint32_t mid = (lo + hi) / 2;
                if ((uintptr_t)h->pools[cand[mid]].base <= a) lo = mid + 1;
                else hi = mid;
            }
            if (lo == 0) continue;
            const ray_pool_entry_t* pe = &h->pools[cand[lo - 1]];
            if (a < (uintptr_t)pe->base + BSIZEOF(pe->pool_order))
                free_bytes[lo - 1] += BSIZEOF(ord);
        }
    }

    uint32_t found = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t po = h->pools[cand[i]].pool_order;
        if (free_bytes[i] == BSIZEOF(po) - BSIZEOF(RAY_ORDER_MIN)) {
            empty[cand[i]] = 1;
            found++;
        }
    }
    return found;
}

/* Take empty pool p's blocks — the cascade heap_add_pool cut it into — off
 * h's freelists. */
static void heap_pool_unlist(ray_heap_t* h, uint32_t p) {
    uintptr_t pb = (uintptr_t)h->pools[p].base;
    for (uint8_t k = RAY_ORDER_MIN; k < h->pools[p].pool_order; k++) {
        fl_remove((ray_t*)(pb + BSIZEOF(k)));
        if (fl_empty(&h->freelist[k]))
            h->avail &= ~(1ULL << k);
    }
}

/* Unmap pool p of h, empty and off the freelists — unlisted, or parked — and
 * drop its entry, the last one moving into p; returns the anonymous bytes
 * unmapped. */
static int64_t heap_pool_unmap(ray_heap_t* h, uint32_t p) {
    ray_pool_entry_t* pe = &h->pools[p];
    uint8_t po = pe->pool_order;
    uintptr_t pb = (uintptr_t)pe->base;
    int64_t anon = 0;
    if (pe->parked) h->parked--;

    dfd_purge_range(pb, pb + BSIZEOF(po));
    if (pe->locked) heap_unlocked(BSIZEOF(po));
    ray_vm_free(((ray_pool_hdr_t*)pb)->vm_base, BSIZEOF(po));
    /* File-backed pools also need their fd closed and tempfile
     * unlinked, mirroring the heap_destroy path.  Unmapping drops the
     * unlinked file's pages without writing them back. */
    if (pe->backed) {
        atomic_fetch_sub_explicit(&g_spill_pools, 1, memory_order_relaxed);
        if (pe->swap_fd >= 0) close(pe->swap_fd);
        if (pe->swap_path) {
            unlink(pe->swap_path);
            ray_sys_free(pe->swap_path);
        }
    } else {
        atomic_fetch_sub_explicit(&g_anon_committed,
            (int64_t)BSIZEOF(po), memory_order_relaxed);
        anon = (int64_t)BSIZEOF(po);
    }
    h->pools[p] = h->pools[--h->pool_count];
    return anon;
}

/* Unmap the pools of h that `mode` admits and whose bytes are all free,
 * parked ones included, keeping h's last pool unless `mode` has
 * RAY_RECLAIM_LAST; returns the anonymous bytes unmapped.  Same conditions
 * as heap_find_empty_pools. */
static int64_t heap_reclaim_empty_pools(ray_heap_t* h, unsigned mode) {
    uint8_t empty[RAY_MAX_POOLS];
    memset(empty, 0, h->pool_count);
    uint32_t n = heap_find_empty_pools(h, mode, empty);
    for (uint32_t p = 0; h->parked && p < h->pool_count; p++)
        if (h->pools[p].parked && heap_reclaim_admits(&h->pools[p], mode)) {
            empty[p] = 1;
            n++;
        }
    if (n == 0) return 0;

    /* Highest index first: unmapping pool p moves the last entry into p, and
     * every entry above p has been dealt with by then. */
    int64_t anon = 0;
    for (uint32_t p = h->pool_count; p-- > 0; ) {
        if (!empty[p]) continue;
        if (h->pool_count <= 1 && !(mode & RAY_RECLAIM_LAST)) break;   /* a heap keeps its last pool */
        if (!h->pools[p].parked) heap_pool_unlist(h, p);
        anon += heap_pool_unmap(h, p);
    }
    return anon;
}

/* Parking.  An empty pool kept for the next statement does not stay empty
 * through it: every pool holds one free block of each small order (the
 * cascade), so the first small allocations — the statement's own parsing
 * and environment — take a block from each in turn, and by the time the
 * statement wants a large block that the empty pools could make room for,
 * none of them is empty.  A parked pool keeps its mapping and its pages but
 * its blocks are off the freelists: nothing is cut from it until the heap
 * has no free block left of the order it needs (heap_unpark, on the
 * allocation slow path before a new pool is mapped), and heap_make_room can
 * still unmap it for a large block, an anonymous one.  A spill one has its
 * pages discarded at the boundary that parks it (heap_spill_pools_discard).
 * The heap's last unparked pool stays on the lists.  Parks the empty pools
 * `mode` admits; the pool header keeps when (`now`, ms) the pool was parked
 * (heap_spill_pools_age). */
static void heap_park_empty_pools(ray_heap_t* h, unsigned mode, uint32_t now) {
    uint8_t empty[RAY_MAX_POOLS];
    memset(empty, 0, h->pool_count);
    if (heap_find_empty_pools(h, mode, empty) == 0)
        return;
    for (uint32_t p = h->pool_count; p-- > 0; ) {
        if (!empty[p]) continue;
        if (h->pool_count - h->parked <= 1) break;
        heap_pool_unlist(h, p);
        h->pools[p].parked = 1;
        ((ray_pool_hdr_t*)h->pools[p].base)->parked_ms = now;
        h->parked++;
        /* An empty pool is dead memory: kept for its pages, not its lock
         * (heap_lock).  Taken back, it is locked again (heap_unpark). */
        if (h->pools[p].locked) {
            heap_unlock(h->pools[p].base, BSIZEOF(h->pools[p].pool_order));
            h->pools[p].locked = 0;
            h->pools[p].relock = 1;
        }
    }
}

/* Put one parked pool's blocks back on the freelists — a spill one if
 * `spill`, else an anonymous one; false if h has none.  With `relock` —
 * taken back for an allocation — an anonymous pool is locked again as it
 * was before it was parked, if the footprint is under the watermark. */
static bool heap_unpark(ray_heap_t* h, bool spill, bool relock) {
    for (uint32_t p = h->pool_count; p-- > 0; ) {
        ray_pool_entry_t* pe = &h->pools[p];
        if (!pe->parked || pe->backed != spill) continue;
        uintptr_t pb = (uintptr_t)pe->base;
        for (uint8_t o = pe->pool_order; o > RAY_ORDER_MIN; o--)
            heap_insert_block(h, (ray_t*)(pb + BSIZEOF(o - 1)), (uint8_t)(o - 1));
        pe->parked = 0;
        pe->discarded = 0;   /* its pages are in use again */
        h->parked--;
        if (relock && pe->relock) {
            pe->relock = 0;
            if (!heap_anon_would_exceed(0))
                pe->locked = heap_lock(pe->base, BSIZEOF(pe->pool_order)) ? 1 : 0;
        }
        return true;
    }
    return false;
}

static void heap_unpark_all(ray_heap_t* h) {
    while (h->parked && (heap_unpark(h, false, false) || heap_unpark(h, true, false))) {}
}

/* Lock again the pools heap_unpark_all put back in service unlocked — after
 * the caller is done handing their pages back, which a locked range makes
 * dearer before Linux 5.18 — under the watermark, within the bound. */
static void heap_relock_pools(ray_heap_t* h) {
    for (uint32_t p = 0; p < h->pool_count; p++) {
        ray_pool_entry_t* pe = &h->pools[p];
        if (!pe->relock || pe->parked) continue;
        pe->relock = 0;
        if (!pe->backed && !pe->locked && !heap_anon_would_exceed(0))
            pe->locked = heap_lock(pe->base, BSIZEOF(pe->pool_order)) ? 1 : 0;
    }
}

/* An abandoned heap is visited by no boundary (heap_each_quiescent) — not
 * by the idle decay, a relief or (.sys.gc 1) — until a thread adopts it, so
 * what it holds as its thread leaves it, which still owns it then, it holds
 * for as long as the pool runs smaller: its empty spill pools would never age
 * (heap_spill_pools_age), and its empty anonymous pools, the last one
 * included, would stay committed and count against the anonymous watermark,
 * every planner's room (#1461).  Unmap every empty pool, and give back the
 * pages of the free blocks of the pools still holding a live block.  The
 * adopter maps a pool as it allocates, as a fresh heap does. */
static void heap_abandon_pools(ray_heap_t* h) {
    heap_flush_slabs(h);
    (void)heap_reclaim_empty_pools(h, RAY_RECLAIM_ANON | RAY_RECLAIM_SPILL | RAY_RECLAIM_LAST);
    (void)heap_release_free_pages(h);
}

/* Unmap pools p of h with doomed[p] set — any pool, empty or not, parked or
 * not — after taking their free blocks off h's freelists, which link through
 * the pools kept as well.  doomed[] has h->pool_count entries. */
static void heap_unmap_doomed_pools(ray_heap_t* h, const uint8_t* doomed) {
    for (int ord = RAY_ORDER_MIN; ord < RAY_HEAP_FL_SIZE; ord++) {
        if (!(h->avail & (1ULL << ord))) continue;
        ray_fl_head_t* fh = &h->freelist[ord];
        for (ray_t* blk = fh->fl_next; blk != (ray_t*)fh; ) {
            ray_t* next = blk->fl_next;
            uintptr_t a = (uintptr_t)blk;
            for (uint32_t p = 0; p < h->pool_count; p++) {
                uintptr_t pb = (uintptr_t)h->pools[p].base;
                if (a >= pb && a < pb + BSIZEOF(h->pools[p].pool_order)) {
                    if (doomed[p]) fl_remove(blk);
                    break;
                }
            }
            blk = next;
        }
        if (fl_empty(fh)) h->avail &= ~(1ULL << ord);
    }
    /* Highest index first: unmapping pool p moves the last entry into p, and
     * every entry above p has been dealt with by then. */
    for (uint32_t p = h->pool_count; p-- > 0; )
        if (doomed[p]) (void)heap_pool_unmap(h, p);
}

/* --------------------------------------------------------------------------
 * An adopted heap's ended-thread blocks (#2114)
 *
 * A thread with no heap adopts an idle one (ray_heap_init), with the pools
 * that still hold a block its ended thread left live: a value handed to
 * another thread or kept in a global.  Had the thread made a heap of its
 * own, that block would have stayed valid for as long as it is used; the
 * adopter's ray_heap_destroy must not unmap it either.  The adopter
 * allocates into the same pools, though, and at its destroy leaves live
 * blocks of its own there that nothing will free (a runtime's builtins,
 * which a destroy reclaims by unmapping), and a pool cannot tell the two
 * apart, nor can a block header, which has no bit to spare.
 *
 * So the adoption records the ended thread's live blocks by address, once,
 * off the allocation and free paths; an adoption that finds none records
 * nothing, and its destroy is the full teardown.  The destroy keeps the
 * pools where a recorded block is still live, frees every other live block
 * in them (the adopter's own: they die with the heap, as an unmapped pool's
 * do), unmaps every other pool as a full teardown does, and hands the heap
 * on idle again, as ray_heap_abandon does.
 *
 * The bound: a recorded block that the adopter frees and then allocates
 * again at the same address reads as the ended thread's.  The destroy
 * keeps it, and with it its pool, and as no one frees it the pool stays
 * mapped for the life of the process: at most the pools the ended thread
 * left a live block in, and never memory in use unmapped.  Every later
 * adoption records the block again, so repeated adoptions and destroys
 * keep those same pools and do not grow.
 * -------------------------------------------------------------------------- */

/* Walk the blocks of pool p of h, the header excepted, calling fn on each
 * live one; false when a header does not read as a block (the walk stops
 * there). */
typedef void (*heap_live_fn)(ray_heap_t* h, uint32_t p, ray_t* blk, void* ctx);
static bool heap_pool_walk_blocks(ray_heap_t* h, uint32_t p, heap_live_fn fn, void* ctx,
                                  bool all) {
    uintptr_t pb = (uintptr_t)h->pools[p].base;
    uintptr_t pe = pb + BSIZEOF(h->pools[p].pool_order);
    uintptr_t a  = pb + BSIZEOF(RAY_ORDER_MIN);   /* past the pool header */
    while (a < pe) {
        ray_t* blk = (ray_t*)a;
        uint8_t o = blk->order;
        if (o < RAY_ORDER_MIN || o >= h->pools[p].pool_order || (a - pb) % BSIZEOF(o) != 0 ||
            a + BSIZEOF(o) > pe)
            return false;
        uintptr_t next = a + BSIZEOF(o);   /* before fn, which may free blk */
        if (all || ray_atomic_load(&blk->rc) != 0) fn(h, p, blk, ctx);
        a = next;
    }
    return true;
}
static bool heap_pool_walk_live(ray_heap_t* h, uint32_t p, heap_live_fn fn, void* ctx) {
    return heap_pool_walk_blocks(h, p, fn, ctx, false);
}

typedef struct { uintptr_t* out; uint64_t n; } heap_adopt_ctx_t;
static void heap_adopt_count(ray_heap_t* h, uint32_t p, ray_t* blk, void* ctx) {
    (void)h; (void)p;
    heap_adopt_ctx_t* c = (heap_adopt_ctx_t*)ctx;
    if (c->out) c->out[c->n] = (uintptr_t)blk;
    c->n++;
}
static int heap_addr_cmp(const void* x, const void* y) {
    uintptr_t a = *(const uintptr_t*)x, b = *(const uintptr_t*)y;
    return (a > b) - (a < b);
}

static void heap_adopt_forget(ray_heap_t* h) {
    if (h->adopt_live) ray_sys_free(h->adopt_live);
    h->adopt_live = NULL;
    h->adopt_n = 0;
    for (uint32_t p = 0; p < h->pool_count; p++) h->pools[p].adopted = 0;
}

/* Record the live blocks of the heap h this thread just adopted, its foreign
 * list drained.  Its slab caches were flushed when its thread left it
 * (heap_abandon_pools), so a block with a reference count is live.  A pool
 * whose headers do not read as blocks is marked adopted with nothing
 * recorded in it, and its destroy keeps it whole. */
static void heap_adopt_record(ray_heap_t* h) {
    heap_adopt_forget(h);
    heap_adopt_ctx_t c = { NULL, 0 };
    for (uint32_t p = 0; p < h->pool_count; p++) {
        if (h->pools[p].parked) continue;
        uint64_t before = c.n;
        if (!heap_pool_walk_live(h, p, heap_adopt_count, &c) || c.n > before)
            h->pools[p].adopted = 1;
    }
    if (c.n == 0) return;
    c.out = (uintptr_t*)ray_sys_alloc(c.n * sizeof(uintptr_t));
    /* No memory for the record: every pool with a live block is kept whole
     * at the destroy, the adopter's blocks in it too — never unmapped. */
    if (!c.out) return;
    c.n = 0;
    for (uint32_t p = 0; p < h->pool_count; p++)
        if (h->pools[p].adopted) (void)heap_pool_walk_live(h, p, heap_adopt_count, &c);
    qsort(c.out, c.n, sizeof(uintptr_t), heap_addr_cmp);
    h->adopt_live = c.out;
    h->adopt_n = c.n;
}

static bool heap_adopt_marked(const ray_heap_t* h) {
    for (uint32_t p = 0; p < h->pool_count; p++)
        if (h->pools[p].adopted) return true;
    return false;
}

/* Join src's record of adopted blocks to dst's, for ray_heap_merge, which
 * moves src's pool entries, adoption marks and all, into dst.  A heap with
 * adopted pools and no record (no memory for one) keeps every adopted pool
 * whole at its destroy; so does dst once either side is such a heap, or
 * when there is no memory for the joined record: none is unmapped. */
static void heap_adopt_carry(ray_heap_t* dst, ray_heap_t* src) {
    bool dst_whole = !dst->adopt_live && heap_adopt_marked(dst);
    bool src_whole = !src->adopt_live && heap_adopt_marked(src);
    uintptr_t* out = NULL;
    uint64_t n = 0;
    if (src->adopt_live && dst->adopt_live) {
        n = dst->adopt_n + src->adopt_n;
        out = (uintptr_t*)ray_sys_alloc(n * sizeof(uintptr_t));
        if (out) {
            uint64_t i = 0, j = 0, k = 0;
            while (i < dst->adopt_n || j < src->adopt_n)
                out[k++] = (j >= src->adopt_n ||
                            (i < dst->adopt_n && dst->adopt_live[i] < src->adopt_live[j]))
                           ? dst->adopt_live[i++] : src->adopt_live[j++];
        }
    } else if (src->adopt_live && !dst_whole) {
        out = src->adopt_live;   /* dst has none: src's is the record */
        n = src->adopt_n;
        src->adopt_live = NULL;
    } else if (!src->adopt_live && !src_whole) {
        return;                  /* nothing of src's to join */
    }
    if (src->adopt_live) ray_sys_free(src->adopt_live);
    src->adopt_live = NULL;
    src->adopt_n = 0;
    if (out != dst->adopt_live && dst->adopt_live) ray_sys_free(dst->adopt_live);
    dst->adopt_live = out;
    dst->adopt_n = out ? n : 0;
}

static bool heap_adopt_recorded(const ray_heap_t* h, uintptr_t a) {
    uint64_t lo = 0, hi = h->adopt_n;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        if (h->adopt_live[mid] < a) lo = mid + 1;
        else hi = mid;
    }
    return lo < h->adopt_n && h->adopt_live[lo] == a;
}

/* The free blocks of h's adopted pools, as address ranges sorted by start,
 * read off the freelists — the only proof a block is free.  A reference
 * count of 0 is not: a block another thread is releasing reads 0 between
 * ray_release_last taking its count to 0 and ray_free_node storing 1 while
 * it drops the block's children, and that thread still writes the block.
 * NULL with *n 0 when there are none; NULL with *n UINT64_MAX when there is
 * no memory for them. */
typedef struct { uintptr_t a, e; } heap_range_t;
static int heap_range_cmp(const void* x, const void* y) {
    uintptr_t a = ((const heap_range_t*)x)->a, b = ((const heap_range_t*)y)->a;
    return (a > b) - (a < b);
}
static heap_range_t* heap_adopted_free_ranges(ray_heap_t* h, uint64_t* n) {
    /* The adopted pools by base, so a free block finds its pool by binary
     * search. */
    uintptr_t pb[RAY_MAX_POOLS], pe[RAY_MAX_POOLS];
    uint32_t np = 0;
    for (uint32_t p = 0; p < h->pool_count; p++) {
        if (!h->pools[p].adopted || h->pools[p].parked) continue;
        uintptr_t b = (uintptr_t)h->pools[p].base;
        uint32_t j = np++;
        for (; j > 0 && pb[j - 1] > b; j--) { pb[j] = pb[j - 1]; pe[j] = pe[j - 1]; }
        pb[j] = b;
        pe[j] = b + BSIZEOF(h->pools[p].pool_order);
    }
    heap_range_t* out = NULL;
    uint64_t cnt = 0;
    for (int pass = 0; pass < 2; pass++) {
        cnt = 0;
        for (int ord = RAY_ORDER_MIN; ord < RAY_HEAP_FL_SIZE; ord++) {
            if (!(h->avail & (1ULL << ord))) continue;
            ray_fl_head_t* fh = &h->freelist[ord];
            for (ray_t* blk = fh->fl_next; blk != (ray_t*)fh; blk = blk->fl_next) {
                uintptr_t a = (uintptr_t)blk;
                uint32_t lo = 0, hi = np;   /* first pool based above a */
                while (lo < hi) {
                    uint32_t mid = (lo + hi) / 2;
                    if (pb[mid] <= a) lo = mid + 1;
                    else hi = mid;
                }
                if (lo == 0 || a >= pe[lo - 1]) continue;
                if (out) out[cnt] = (heap_range_t){ a, a + BSIZEOF(ord) };
                cnt++;
            }
        }
        if (pass == 0) {
            if (cnt == 0) break;
            out = (heap_range_t*)ray_sys_alloc(cnt * sizeof(heap_range_t));
            if (!out) { *n = UINT64_MAX; return NULL; }
        }
    }
    if (out) qsort(out, cnt, sizeof(heap_range_t), heap_range_cmp);
    *n = cnt;
    return out;
}

/* Is a inside one of the n free ranges fr? */
static bool heap_in_free_range(const heap_range_t* fr, uint64_t n, uintptr_t a) {
    uint64_t lo = 0, hi = n;   /* first range starting above a */
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        if (fr[mid].a <= a) lo = mid + 1;
        else hi = mid;
    }
    return lo > 0 && a < fr[lo - 1].e;
}

/* Does pool [pb, pe) hold a recorded block that is not free — still live,
 * or on its way to being freed by another thread? */
static bool heap_pool_holds_recorded(const ray_heap_t* h, uintptr_t pb, uintptr_t pe,
                                     const heap_range_t* fr, uint64_t nfr) {
    uint64_t lo = 0, hi = h->adopt_n;   /* first record at or above pb */
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        if (h->adopt_live[mid] < pb) lo = mid + 1;
        else hi = mid;
    }
    for (uint64_t i = lo; i < h->adopt_n && h->adopt_live[i] < pe; i++)
        if (!heap_in_free_range(fr, nfr, h->adopt_live[i])) return true;
    return false;
}

static void heap_walk_noop(ray_heap_t* h, uint32_t p, ray_t* blk, void* ctx) {
    (void)h; (void)p; (void)blk; (void)ctx;
}

/* Free a live block of a kept pool that is not recorded — the adopter's —
 * as the teardown would have by unmapping it: its block only, none of what
 * it references (gone with the unmapped pools, or the ended thread's). */
static void heap_free_unrecorded(ray_heap_t* h, uint32_t p, ray_t* blk, void* ctx) {
    (void)ctx;
    if (heap_adopt_recorded(h, (uintptr_t)blk)) return;
    mem_trace_note_free(BSIZEOF(blk->order));
    RAY_STAT(h->stats.free_count++);
    heap_coalesce(h, blk, (uintptr_t)h->pools[p].base, h->pools[p].pool_order);
}

/* What the kept pools still hold, after heap_free_unrecorded: the bytes of
 * the blocks no freelist holds.  A block another thread is
 * releasing reads a count of 0 before it is on a list, and its free takes
 * its size off these books when it lands: counting it by its count would
 * take it off twice. */
typedef struct { size_t live; const heap_range_t* fr; uint64_t nfr; } heap_sum_ctx_t;
static void heap_sum_live(ray_heap_t* h, uint32_t p, ray_t* blk, void* ctx) {
    (void)h; (void)p;
    heap_sum_ctx_t* c = (heap_sum_ctx_t*)ctx;
    if (c->nfr == UINT64_MAX ? ray_atomic_load(&blk->rc) != 0
                             : !heap_in_free_range(c->fr, c->nfr, (uintptr_t)blk))
        c->live += BSIZEOF(blk->order);
}

/* ray_heap_destroy of a heap its thread adopted with live blocks of an
 * ended thread's: see above.  Returns false, having changed nothing the
 * full teardown depends on, when every one of them is free. */
static bool heap_destroy_hand_on(ray_heap_t* h) {
    bool adopted = false;
    for (uint32_t p = 0; p < h->pool_count && !adopted; p++)
        adopted = h->pools[p].adopted && !h->pools[p].parked;
    if (!adopted) return false;

    /* Every free block on the freelists, so a block with a reference count
     * is live. */
    heap_drain_foreign(h);
    heap_flush_slabs(h);
    /* keep[p]: 0 unmapped, 1 kept for a recorded block that is not free, 2
     * kept whole — its headers do not read as blocks, or there is no record
     * or no memory to tell its free blocks.  A recorded block is gone only
     * when a freelist holds it (heap_adopted_free_ranges): one another
     * thread is releasing right now, its count 0 or 1 and on no list of
     * h's yet, keeps its pool, and its free then lands on h's foreign list,
     * h staying registered as it goes idle. */
    uint64_t nfr = 0;
    heap_range_t* fr = h->adopt_live ? heap_adopted_free_ranges(h, &nfr) : NULL;
    bool whole = !h->adopt_live || nfr == UINT64_MAX;
    uint8_t keep[RAY_MAX_POOLS];
    bool any = false;
    for (uint32_t p = 0; p < h->pool_count; p++) {
        keep[p] = 0;
        if (!h->pools[p].adopted || h->pools[p].parked) continue;
        uintptr_t pb = (uintptr_t)h->pools[p].base;
        if (whole || !heap_pool_walk_live(h, p, heap_walk_noop, NULL)) keep[p] = 2;
        else if (heap_pool_holds_recorded(h, pb, pb + BSIZEOF(h->pools[p].pool_order), fr, nfr))
            keep[p] = 1;
        any |= keep[p] != 0;
    }
    if (fr) ray_sys_free(fr);
    if (!any) return false;

    /* The adopter's blocks in the kept pools die with it, but for a pool
     * kept whole. */
    for (uint32_t p = 0; p < h->pool_count; p++)
        if (keep[p] == 1) (void)heap_pool_walk_live(h, p, heap_free_unrecorded, NULL);
    for (uint32_t p = 0; p < h->pool_count; p++) keep[p] = !keep[p];
    heap_unmap_doomed_pools(h, keep);

    /* The heap holds what the kept pools do, now. */
    heap_sum_ctx_t sum = { 0, NULL, 0 };
    sum.fr = heap_adopted_free_ranges(h, &sum.nfr);
    for (uint32_t p = 0; p < h->pool_count; p++)
        (void)heap_pool_walk_blocks(h, p, heap_sum_live, &sum, true);
    if (sum.fr) ray_sys_free((void*)sum.fr);
    h->stats.bytes_allocated = sum.live;
    if (h->last_pool_idx >= h->pool_count) h->last_pool_idx = 0;

    heap_adopt_forget(h);
    heap_abandon_pools(h);
    ray_registry_lock();
    h->idle_next = g_heap_idle;
    g_heap_idle = h;
    ray_registry_unlock();
    ray_heap_set_tl(NULL);
    return true;
}

/* The heaps a maintenance point may work on from this thread: its own, and
 * the parked workers' of the live pool.  Any other registered heap belongs
 * to a thread that may be allocating right now — an embedding's own threads,
 * a host-driven poll loop — or to none yet, and then may be adopted at any
 * moment; only its owner may touch its freelists.  Caller ensures
 * ray_parallel_flag is clear. */
static void heap_each_quiescent(void (*fn)(ray_heap_t* h, void* ctx), void* ctx) {
    if (ray_tl_heap) fn(ray_tl_heap, ctx);
    ray_pool_each_worker_heap(fn, ctx);
}

static bool heap_make_room_workers_ok(void);

/* The heaps the statement maintenance (ray_heap_gc) works on: this
 * thread's, and the parked workers' only when they are this thread's to
 * work on (heap_make_room_workers_ok: the runtime's main VM, no dispatch in
 * flight).  An IPC server on a thread of its own, beside a client thread of
 * the same process that dispatches (the IPC tests, an embedding), keeps to
 * its own heap: a dispatch opened after its look at the flag would wake
 * workers that allocate from the freelists it walks. */
static void heap_each_owned(bool workers, void (*fn)(ray_heap_t* h, void* ctx), void* ctx) {
    if (workers) heap_each_quiescent(fn, ctx);
    else if (ray_tl_heap) fn(ray_tl_heap, ctx);
}

/* The big blocks (RAY_HEAP_BIG_ORDER and up) the heaps of a statement
 * boundary have taken. */
static void heap_sum_big(ray_heap_t* h, void* ctx) {
    *(uint64_t*)ctx += h->big_allocs;
}

static RAY_TLS uint64_t t_boundary_big;   /* the sum at this thread's last boundary that counted */

bool ray_heap_boundary_due(void) {
    uint64_t big = 0;
    heap_each_owned(heap_make_room_workers_ok(), heap_sum_big, &big);
    if (big == t_boundary_big) return false;
    t_boundary_big = big;
    return true;
}

static void heap_reclaim_oversized(ray_heap_t* h, void* ctx) {
    (void)ctx;
    (void)heap_reclaim_empty_pools(h, RAY_RECLAIM_OVERSIZED);
}

static void heap_drain_foreign_each(ray_heap_t* h, void* ctx) {
    (void)ctx;
    heap_drain_foreign(h);
}

/* Registry slots of the quiescent heaps (heap_each_quiescent), by bit. */
static void heap_mark_quiescent(ray_heap_t* h, void* ctx) {
    uint64_t* q = (uint64_t*)ctx;
    uint32_t i = h->id % RAY_HEAP_REGISTRY_SIZE;
    q[i >> 6] |= (uint64_t)1 << (i & 63);
}

void ray_heap_gc(void) {
    ray_parted_cache_prune();
    ray_heap_t* h = ray_tl_heap;
    if (!h) return;

    bool safe = (atomic_load_explicit(&ray_parallel_flag, memory_order_relaxed) == 0);
    bool workers = safe && heap_make_room_workers_ok();
#ifdef DEBUG
    if (dfd_enabled()) heap_each_owned(workers, dfd_validate_freelists, NULL);
#endif

    /* Pass 1: take back whatever other threads freed to us, and fold the
     * slab caches back into the freelists.  The drain needs no idle-worker
     * gate: the list holds only our own blocks. */
    heap_drain_foreign(h);
    heap_flush_slabs(h);

    if (safe) {
        /* Pass 2 (return foreign blocks absorbed onto our freelists) is gone
         * — nothing absorbs a foreign block locally any more.
         *
         * Pass 3: Skip worker heaps.  Not for safety — ray_parallel_end
         * drains `pending` with acquire before clearing the flag, and a
         * worker allocates nothing between its last pending-- and sem_wait,
         * which is what lets the decay sweep below walk those very heaps.
         * It is a policy choice: folding a worker's slab cache back costs
         * it a freelist pop and a split on its next allocation of that
         * order, and the collection runs far more often than the caches
         * are worth reclaiming. */

        /* Pass 4: Reclaim empty pools larger than the standard size.
         * Standard pools (pool_order == RAY_HEAP_POOL_ORDER) are never
         * munmapped — physical pages released via madvise (phase 5)
         * re-fault cheaply on next query.
         * Only larger pools (pool_order > RAY_HEAP_POOL_ORDER) are
         * candidates: the one-off pool of an oversized block, and the grown
         * pools of a heap past its first 64 (heap_add_pool) — a peak of
         * small blocks that has passed gives its pools back here.
         *
         * Emptiness is computed from the owning heap's freelists (see
         * heap_reclaim_empty_pools).  This avoids atomic live_count
         * operations on the alloc/free hot path.  Only our own heap and the
         * parked workers' are visited (heap_each_owned); a worker's
         * slab cache is not flushed here (pass 3), so a pool with a block
         * still in it waits for a later pass.
         *
         * The blocks the parked workers own that other threads freed (the
         * results of a parallel query, freed by the caller) wait on their
         * foreign lists, where neither pass sees them: a worker drains its
         * list only when it next needs memory, which a warm heap never
         * does.  Taken onto the freelists first (one exchange where
         * empty). */
        heap_each_owned(workers, heap_drain_foreign_each, NULL);
        heap_each_owned(workers, heap_reclaim_oversized, NULL);

        /* The heaps pass 5 may walk: the same ones.  Any other registered
         * heap's freelists are its owner's, which may be allocating from
         * them right now (an IPC server's thread beside the thread of its
         * client, in one process). */
        uint64_t quiet[RAY_HEAP_REGISTRY_SIZE / 64] = {0};
        heap_each_owned(workers, heap_mark_quiescent, quiet);
        int nquiet = 0;
        for (int w = 0; w < RAY_HEAP_REGISTRY_SIZE / 64; w++) nquiet += __builtin_popcountll(quiet[w]);

        /* Pass 5: Release physical pages from free blocks in every
         * idle heap.  Pass 2 may have returned blocks to worker-owned
         * freelists; releasing only the caller heap leaves those worker
         * pages resident across large query repetitions.
         *
         * Use each heap's avail bitmap (set on insert, cleared on
         * remove) to skip the entire walk when no order >= 13 has any
         * free block.  Tiny-query workloads — where the per-statement
         * GC fires before any large allocation has been freed —
         * complete pass 5 without entering the body. */
        /* Aging: pages are released only after a block SURVIVES several
         * pass-5 VISITS on a freelist.  This routine runs per statement
         * and per parallel_end, so the per-query temporaries of a
         * repeated query used to be MADV_DONTNEEDed between every two
         * executions and refaulted from scratch — kernel page-fault
         * frames dominated repeated-query profiles while the freed block
         * was reused within milliseconds.  A block re-allocated before
         * reaching RAY_FREE_AGE_RELEASE keeps its pages; genuinely idle
         * memory still returns to the OS after a few maintenance points.
         * The released marker also stops re-madvising the same idle
         * block on every subsequent pass.
         *
         * INCREMENTAL CURSOR — bounded work at every maintenance point
         * (the design contract: heap maintenance must never turn into an
         * unpredictable pause).  The walk resumes at the (heap, order)
         * slot where the previous pass stopped and is capped by BOTH a
         * block-visit budget and a release budget: each madvise batch
         * costs cross-core TLB-shootdown IPIs, so releases are the
         * expensive unit, not visits.  The cursor advances BEFORE a slot
         * is processed, so a list interrupted mid-walk simply waits one
         * full cycle instead of being double-aged; the cursor never
         * stores a block pointer — blocks may be reallocated, split or
         * coalesced between passes, only (heap, order) is stable. */
        #define RAY_P5_VISIT_BUDGET    2048
        #define RAY_P5_RELEASE_BUDGET  64
        static int s_p5_hid = 0;
        static int s_p5_ord = RAY_RELEASE_MIN_ORDER;
        uint64_t large_orders_mask = ~((1ULL << 13) - 1);
        int64_t p5_visited = 0, p5_released = 0;
        /* the slots of the quiescent heaps only: a cursor on another heap
         * moves on to the next quiescent one */
        int p5_slots = nquiet * (RAY_HEAP_FL_SIZE - 13);
        for (int step = 0; step < p5_slots; step++) {
            if (p5_visited >= RAY_P5_VISIT_BUDGET ||
                p5_released >= RAY_P5_RELEASE_BUDGET) break;
            while (!((quiet[s_p5_hid >> 6] >> (s_p5_hid & 63)) & 1)) {
                s_p5_hid = (s_p5_hid + 1) % RAY_HEAP_REGISTRY_SIZE;
                s_p5_ord = RAY_RELEASE_MIN_ORDER;
            }
            int hid = s_p5_hid;
            int ord = s_p5_ord;
            if (++s_p5_ord >= RAY_HEAP_FL_SIZE) {
                s_p5_ord = RAY_RELEASE_MIN_ORDER;
                s_p5_hid = (s_p5_hid + 1) % RAY_HEAP_REGISTRY_SIZE;
            }
            ray_heap_t* gh = ray_heap_registry[hid];
            if (!gh) continue;
            if (!((gh->avail & large_orders_mask) & (1ULL << ord))) continue;
            ray_fl_head_t* head = &gh->freelist[ord];
            for (ray_t* blk = head->fl_next; blk != (ray_t*)head;
                 blk = blk->fl_next) {
                if (p5_visited++ >= RAY_P5_VISIT_BUDGET) break;
                if (blk->attrs < RAY_FREE_AGE_RELEASE) {
                    blk->attrs++;
                } else if (blk->attrs == RAY_FREE_AGE_RELEASE) {
                    size_t bsize = BSIZEOF(ord);
                    int rpidx = heap_find_pool(gh, blk);
                    heap_release_block(gh, rpidx, blk, bsize);
                    blk->attrs = RAY_FREE_AGE_RELEASE + 1;  /* released */
                    if (++p5_released >= RAY_P5_RELEASE_BUDGET) break;
                }
            }
        }
    }

}

/* Hand back the pages of every free block of `h` at or above the release
 * floor that has not already been released, and report how many.  The three
 * callers differ only in which heaps they visit and what they do first;
 * the walk itself is this.  A block of a spill pool is only marked: its
 * pages are the spill file's page cache, which madvise unmaps from us
 * without freeing — such memory goes back when its pool is unmapped. */
static int64_t heap_release_free_pages(ray_heap_t* h) {
    int64_t released = 0;
    for (int ord = RAY_RELEASE_MIN_ORDER; ord < RAY_HEAP_FL_SIZE; ord++) {
        if (!(h->avail & (1ULL << ord))) continue;
        ray_fl_head_t* head = &h->freelist[ord];
        for (ray_t* blk = head->fl_next; blk != (ray_t*)head;
             blk = blk->fl_next) {
            if (blk->attrs > RAY_FREE_AGE_RELEASE) continue;  /* released */
            int pidx = heap_find_pool(h, blk);
            blk->attrs = RAY_FREE_AGE_RELEASE + 1;
            if (pidx >= 0 && h->pools[pidx].backed) continue;
            heap_release_block(h, pidx, blk, BSIZEOF(ord));
            released++;
        }
    }
    return released;
}

/* Whether a parked spill pool's pages are discarded (heap_spill_discard) —
 * or the pool unmapped, as where the platform cannot discard them.  Policy:
 * the setter (ray_heap_set_spill_discard) is for tests. */
static _Atomic(bool) g_spill_discard = true;
static _Atomic(int64_t) g_spill_discard_calls = 0;   /* ray_heap_spill_discard_count */

bool ray_heap_set_spill_discard(bool on) {
    return atomic_exchange_explicit(&g_spill_discard, on, memory_order_relaxed);
}

/* Discard the pages of parked spill pool pe — dead data — and keep its file
 * and its mapping for the next statement that spills: from the pool's
 * second page to the end of its last page in RAM (ray_vm_resident_end: as
 * far as its use reached), the range is punched out of the file, each dirty
 * page with it, unwritten, and its memory free; then reserved again
 * (heap_preallocate), so a later store still finds its disk block.  The
 * first page — the pool header and the free headers of the cascade's
 * smallest blocks — stays as it is; the other cascade blocks' headers are
 * written anew when the pool is taken back (heap_unpark), and nothing reads
 * a parked pool's blocks before that.  Returns 1 if pages were punched, 0
 * if none past the first page were in RAM, and -1 where it cannot be done —
 * no way to punch a mapped range on this platform (macOS: F_PUNCHHOLE does
 * not say what it does to pages mapped shared), or the file system or the
 * disk refused: the pool is to be unmapped then.  With pe NULL, 0 where
 * pages would be discarded, -1 where not (ray_heap_spill_discards). */
static int heap_spill_discard(const ray_pool_entry_t* pe) {
#if RAY_HEAP_FILE_SPILL && defined(__linux__) && defined(FALLOC_FL_PUNCH_HOLE)
    if (!atomic_load_explicit(&g_spill_discard, memory_order_relaxed)) return -1;
    if (!pe) return 0;
    long ps = sysconf(_SC_PAGESIZE);
    size_t pg = ps > 0 ? (size_t)ps : 4096;
    size_t end = ray_vm_resident_end(pe->base, BSIZEOF(pe->pool_order));
    if (end <= pg) return 0;
    off_t off = (off_t)pg, len = (off_t)(end - pg);
    if (fallocate(pe->swap_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, len) != 0
        || heap_preallocate(pe->swap_fd, off, len) != 0)
        return -1;
    return 1;
#else
    (void)pe;
    return -1;
#endif
}

int64_t ray_heap_spill_discard_count(void) {
    return atomic_load_explicit(&g_spill_discard_calls, memory_order_relaxed);
}

bool ray_heap_spill_discards(void) {
    return heap_spill_discard(NULL) == 0;
}

/* Discard the pages of h's parked spill pools not discarded since they were
 * last in use — those parked at this boundary — or unmap a pool whose pages
 * cannot be (the boundary that parked it left h another pool, unparked).
 * Returns whether pages were dropped: the boundary then flushes the
 * cgroup's statistics (ray_sys_mem_flush). */
static bool heap_spill_pools_discard(ray_heap_t* h) {
    bool dropped = false;
    for (uint32_t p = h->pool_count; h->parked && p-- > 0; ) {
        ray_pool_entry_t* pe = &h->pools[p];
        if (!pe->parked || !pe->backed || pe->discarded) continue;
        atomic_fetch_add_explicit(&g_spill_discard_calls, 1, memory_order_relaxed);
        int got = heap_spill_discard(pe);
        if (got < 0) {
            (void)heap_pool_unmap(h, p);
            dropped = true;
            continue;
        }
        pe->discarded = 1;
        dropped |= got > 0;
    }
    return dropped;
}

/* A parked spill pool that no statement has taken back for the idle decay's
 * threshold is unmapped, its file closed — but not h's last pool: the decay
 * pool by pool, for a process never idle that long — a server — which would
 * otherwise keep the files, their disk blocks reserved, for good.  A negative
 * threshold — the decay disabled — is never reached, as unsigned.  `now` as
 * for heap_park_empty_pools. */
static void heap_spill_pools_age(ray_heap_t* h, uint32_t now) {
    int64_t thr = heap_decay_threshold_ms();
    for (uint32_t p = h->pool_count; h->parked && h->pool_count > 1 && p-- > 0; ) {
        const ray_pool_entry_t* pe = &h->pools[p];
        if (pe->parked && pe->backed
            && now - ((const ray_pool_hdr_t*)pe->base)->parked_ms >= (uint64_t)thr)
            (void)heap_pool_unmap(h, p);
    }
}

/* A direct or sys block of `bytes` is about to cross the watermark.  Before
 * it goes to a spill file, give back what the calling thread holds free: the
 * direct-block cache, then its own heap's empty anonymous pools — parked
 * ones above all (heap_park_empty_pools) — which no block of that size is
 * ever cut from.  A statement that freed its pool temporaries and goes on to
 * large blocks would otherwise spill those while the pools sit empty and
 * counted, and no rule at the boundary can tell that the next statement
 * wants large blocks rather than its pools back.
 *
 * Then, if that was not enough, the parked pool workers' empty anonymous
 * pools, one worker after another until the block fits — but only from the
 * dispatcher's thread with no dispatch in flight (heap_make_room_workers_ok).
 * A heavy query run again keeps its workers' pools from the run before,
 * empty and counted, and without this its large blocks spill against them
 * (#750): the boundary that could have given them back declines to, since
 * a heap that spilled wants its pools for the next run.  Any other heap
 * may be allocating right now: an embedding's own thread, a server's poll
 * thread, a helper thread of an import.  Returns whether `bytes` still
 * crosses the watermark. */
typedef struct { size_t bytes; int64_t got; } make_room_t;

static void heap_make_room_worker(ray_heap_t* h, void* ctx) {
    make_room_t* m = ctx;
    if (!heap_anon_would_exceed(m->bytes)) return;   /* fits: the rest keep theirs */
    heap_drain_foreign(h);
    heap_flush_slabs(h);
    m->got += heap_reclaim_empty_pools(h, RAY_RECLAIM_ANON);
}

/* Whether the workers' heaps are this thread's to work on: it is bound to
 * the runtime's main VM, and ray_parallel_flag is clear.
 *
 * Evaluation is single-threaded: the pool has one producer (see
 * ray_pool_par_dispatch_ok), the thread that runs queries, which is the main
 * VM's — so no dispatch opens while this thread is in here.  (A query run
 * on another thread at the same time — an IPC hook on an embedder's thread
 * under a temporary VM — is outside that rule, as for the pool itself.)
 * The flag is clear on this thread outside pool_run_window: it raises
 * it before it publishes a window and clears it only after an acquire of
 * pending == 0, which every worker's last pending-- (acq_rel, after its last
 * allocation and free of the window) is ordered before.  From there until
 * the next window a worker claims nothing — one woken by a surplus token
 * finds the window drained and waits again — so it allocates and frees
 * nothing; the same ground pool_reclaim_worker_heaps, the relief and the
 * decay stand on.  Inside a dispatch — this thread as worker 0, or any
 * worker — the flag is up, and a pool worker's thread, a VM-less thread or
 * an IPC hook's temporary VM (id -1) never qualifies.  What others may still
 * do to a worker heap meanwhile is push onto its foreign list, which the
 * drain takes in one exchange; a block on its way there is live in its pool
 * until it is on a freelist, so the pool is not found empty under it.  No
 * registry lock is needed: nothing here reads another heap's lists or the
 * registry. */
static bool heap_make_room_workers_ok(void) {
    return __VM && __VM->id == 0
        && atomic_load_explicit(&ray_parallel_flag, memory_order_acquire) == 0;
}

static bool heap_make_room(size_t bytes) {
    direct_cache_drain();
    if (!heap_anon_would_exceed(bytes)) return false;
#if RAY_HEAP_FILE_SPILL
    ray_heap_t* h = ray_tl_heap;
    if (!h) return true;
    heap_drain_foreign(h);
    heap_flush_slabs(h);
    make_room_t m = { bytes, heap_reclaim_empty_pools(h, RAY_RECLAIM_ANON) };
    if (heap_anon_would_exceed(bytes) && heap_make_room_workers_ok())
        ray_pool_each_worker_heap(heap_make_room_worker, &m);
    return m.got == 0 || heap_anon_would_exceed(bytes);
#else
    return true;   /* past the watermark the block comes from RAM all the same */
#endif
}

bool ray_heap_make_room(int64_t bytes) {
    if (bytes <= 0 || !heap_anon_would_exceed((size_t)bytes)) return false;
    return heap_make_room((size_t)bytes);
}

void ray_heap_release_pages(void) {
    /* Explicit release: callers asking for pages back get them NOW —
     * no aging — but still skip blocks already released. */
    ray_heap_t* h = ray_tl_heap;
    if (!h) return;
    heap_unpark_all(h);
    (void)heap_release_free_pages(h);
    heap_relock_pools(h);
}

/* --------------------------------------------------------------------------
 * Idle decay
 *
 * A free block keeps its physical pages so the next allocation of that size
 * reuses them without faulting; that is why pass 5 ages a block before
 * releasing it, and why a repeated query never pays to refault its own
 * temporaries.  The price of the policy is that a process which ran one
 * heavy query holds its peak footprint for the rest of its life even while
 * it does nothing.  The memory is free and reusable — it is simply not
 * available to anything else on the machine.
 *
 * The decay closes that gap with no background thread, no queue and no task
 * object.  Work stamps a coarse timestamp when it STARTS, and the two points
 * that already exist at the end of a unit of work — the statement boundary
 * and the event loop between wakeups — compare that stamp against a
 * threshold.  If the process has been quiet longer than the threshold, one
 * un-aged sweep releases the pages of every free block and unmaps every
 * empty spill pool (madvise frees nothing of a file mapping; see
 * heap_release_free_pages); otherwise the check is a relaxed load and a
 * subtraction.
 *
 * The threshold is the whole point: it is what separates "the workload has
 * stopped" from "we are between two iterations of a hot loop".  Releasing in
 * the second case drops exactly the pages the next iteration refaults, which
 * is why pass 5 ages blocks in the first place.
 *
 * The stamp is taken at the END of a unit of work, and the boundary check
 * reads the clock BEFORE the new stamp.  What it measures is therefore the
 * gap between one unit finishing and the next — the time the process
 * actually sat idle.  Stamping at the start would measure the unit's own
 * duration instead, so a loop of units longer than the threshold would
 * sweep after every one of them, discarding the working set the next is
 * about to fault back in.
 *
 * The sweep works on the pool workers' heaps as well as the caller's, and it
 * drains each one's foreign list and slab cache before walking its
 * freelists.  That is not incidental: in a server the main thread frees the
 * results of a parallel query, so the blocks land on the owning WORKER's
 * foreign list, and a worker only drains its own list when it next needs
 * memory — which a warm heap never does.  Freelist-only, the sweep sees a
 * small fraction of the free bytes; with the drain it sees nearly all of
 * them.  Draining also coalesces, so the pages come back in large runs
 * instead of scattered blocks below the order-13 floor.  No other heap is
 * visited: the registry also holds the heaps of other live threads, whose
 * freelists only their owners may touch (heap_each_quiescent).
 *
 * That is sound only because the sweep runs when ray_parallel_flag is 0.
 * The dispatcher clears the flag only after every worker's `pending--` is
 * visible, and a worker between `pending--` and sem_wait claims tasks and
 * waits — it neither allocates nor frees — so no other thread is touching
 * a worker heap's freelists or slab stack.  A concurrent cross-thread free
 * can still PUSH onto a foreign list at any moment, and that is safe on its
 * own terms: the drain takes the whole list with one atomic exchange, and
 * whatever arrives afterwards is simply left for the next sweep.
 *
 * Unlike ray_heap_gc's pass 5 this walk has no visit or release budget.
 * The budget exists there because gc runs inside a workload and must never
 * become an unpredictable pause; the decay by construction only runs when
 * there is no workload to pause.
 *
 * The armed flag makes this once per idle period.  After a sweep there is
 * nothing further to give back until new work dirties memory again, so a
 * long-idle process stops checking altogether and its event loop returns to
 * blocking indefinitely instead of waking on a timer.
 * -------------------------------------------------------------------------- */

#define RAY_HEAP_DECAY_MS_DEFAULT   10000
#define RAY_HEAP_DECAY_MS_MAX       ((int64_t)7 * 24 * 3600 * 1000)

static _Atomic int64_t g_heap_activity_ms;
static _Atomic bool    g_heap_decay_armed;

/* Read per check rather than cached at first use.  This is policy, not a
 * hot-path constant — it is consulted once per statement and once per event
 * loop wakeup — and caching it would make the value depend on which code
 * path happened to run first in the process. */
/* The policy, not a knob: there is no environment override.  Negative
 * disables the decay; the clamp keeps `activity + threshold` from wrapping,
 * and a week is already "never".  The setter exists so a test can drive the
 * policy — an operator-facing override, if one is ever wanted, belongs on an
 * existing surface rather than here. */
static int64_t g_heap_decay_ms = RAY_HEAP_DECAY_MS_DEFAULT;

void ray_heap_set_decay_ms(int64_t ms) {
    if (ms > RAY_HEAP_DECAY_MS_MAX) ms = RAY_HEAP_DECAY_MS_MAX;
    g_heap_decay_ms = (ms < 0) ? -1 : ms;
}

static int64_t heap_decay_threshold_ms(void) {
    return g_heap_decay_ms;
}

void ray_heap_note_activity(void) {
    atomic_store_explicit(&g_heap_activity_ms, ray_time_now_ms(),
                          memory_order_relaxed);
    atomic_store_explicit(&g_heap_decay_armed, true, memory_order_relaxed);
}

int64_t ray_heap_decay_due_ms(void) {
    if (!atomic_load_explicit(&g_heap_decay_armed, memory_order_relaxed))
        return -1;
    int64_t threshold = heap_decay_threshold_ms();
    if (threshold < 0) return -1;   /* decay disabled */
    int64_t due = atomic_load_explicit(&g_heap_activity_ms,
                                       memory_order_relaxed)
                + threshold - ray_time_now_ms();
    return due > 0 ? due : 0;
}

static void heap_decay_sweep(ray_heap_t* h, void* ctx) {
    /* Blocks freed to h by another thread, and h's own slab cache, are not
     * on a freelist and would be invisible to the walk below — in a server
     * that is where most of the free bytes are.  Nor are the blocks of a
     * parked pool. */
    heap_drain_foreign(h);
    heap_flush_slabs(h);
    heap_unpark_all(h);
    (void)heap_reclaim_empty_pools(h, RAY_RECLAIM_SPILL);
    heap_lock_trim(h);
    *(int64_t*)ctx += heap_release_free_pages(h);
    heap_relock_pools(h);
}

int64_t ray_heap_decay(void) {
    if (ray_heap_decay_due_ms() != 0) return -1;
    if (atomic_load_explicit(&ray_parallel_flag, memory_order_relaxed) != 0)
        return -1;

    /* Disarm before sweeping: what follows is everything this idle period
     * can return, so repeating it before work resumes finds nothing. */
    atomic_store_explicit(&g_heap_decay_armed, false, memory_order_relaxed);

    int64_t released = 0;
    heap_each_quiescent(heap_decay_sweep, &released);
    ray_heap_unlock_idle();
    return released;
}

/* The decay's sweep on request, due or not, and the direct-block cache with
 * it: the caller says the memory it freed will not be reused soon.  A server
 * that a timer or a client keeps busy is never idle for the threshold, so
 * without this it keeps its largest working set for the rest of its life.
 * It reaches what the sweep reaches and no more: the caller's heap and the
 * parked workers' (heap_each_quiescent), and of a free block the pages
 * heap_release_free_pages may release.  Disarms the decay as a sweep does:
 * until new work, another sweep has nothing more to give back. */
int64_t ray_heap_release_now(void) {
    if (atomic_load_explicit(&ray_parallel_flag, memory_order_relaxed) != 0)
        return -1;
    atomic_store_explicit(&g_heap_decay_armed, false, memory_order_relaxed);

    direct_cache_drain();
    int64_t released = 0;
    heap_each_quiescent(heap_decay_sweep, &released);
    return released;
}

/* What a relief would hand back, as far as the candidate filter can tell:
 * the anonymous bytes of the heaps that did not spill a pool (room; of other
 * threads' heaps, room_other). */
typedef struct { int64_t room, room_other; } relieve_measure_t;

static void heap_relieve_measure(ray_heap_t* h, void* ctx) {
    relieve_measure_t* m = ctx;
    heap_drain_foreign(h);
    heap_flush_slabs(h);
    if (h->spilled) return;
    uint32_t cand[RAY_MAX_POOLS];
    uint32_t n = heap_empty_pool_candidates(h, RAY_RECLAIM_ANON, cand);
    uint8_t empty[RAY_MAX_POOLS];
    memset(empty, 0, h->pool_count);
    for (uint32_t i = 0; i < n; i++) empty[cand[i]] = 1;
    int64_t room = 0;
    uint32_t gone = 0;   /* pools the reclaim would take */
    for (uint32_t p = 0; p < h->pool_count; p++) {
        const ray_pool_entry_t* pe = &h->pools[p];
        if ((empty[p] || pe->parked) && !pe->backed) {
            room += (int64_t)BSIZEOF(pe->pool_order);
            gone++;
        }
    }
    /* With every pool empty, the reclaim keeps the first. */
    if (gone && gone == h->pool_count)
        room -= (int64_t)BSIZEOF(h->pools[0].pool_order);
    m->room += room;
    if (h != ray_tl_heap) m->room_other += room;
}

typedef struct { int64_t released; uint32_t now; bool near, act, dropped; } relieve_visit_t;

/* If the relief acts (act), a heap gives back its empty spill pools, and a
 * heap that did not spill a pool its empty anonymous ones too and the pages
 * of its other free blocks — one that did keeps those: it ran out of its
 * own.  What stays empty is parked, a parked spill pool's pages are
 * discarded, and a spill pool long unused is unmapped.  The heap has been
 * looked at: what it spilled is known now.  Far from the watermark (!near)
 * the visit is only for the spill pools: it parks the empty ones it finds on
 * the freelists as they are, without a drain or a slab flush — a pool with
 * a block still in either waits for a later visit, and the next statement
 * keeps its slab cache. */
static void heap_relieve_visit(ray_heap_t* h, void* ctx) {
    relieve_visit_t* v = ctx;
    heap_lock_trim(h);
    if (v->near) {
        heap_drain_foreign(h);
        heap_flush_slabs(h);
    }
    int64_t spills = atomic_load_explicit(&g_spill_pools, memory_order_relaxed);
    heap_spill_pools_age(h, v->now);
    if (v->act) {
        (void)heap_reclaim_empty_pools(h, h->spilled ? RAY_RECLAIM_SPILL
                                                     : RAY_RECLAIM_SPILL | RAY_RECLAIM_ANON);
        if (!h->spilled) v->released += heap_release_free_pages(h);
    }
    heap_park_empty_pools(h, v->near ? RAY_RECLAIM_ANON | RAY_RECLAIM_SPILL
                                     : RAY_RECLAIM_SPILL, v->now);
    v->dropped |= heap_spill_pools_discard(h);
    v->dropped |= atomic_load_explicit(&g_spill_pools, memory_order_relaxed) != spills;
    h->spilled = 0;
}

/* What the boundaries since the last relief have shown (ray_heap_relieve). */
enum {
    RELIEF_NONE,      /* nothing against relieving */
    RELIEF_JUST,      /* the last relief has not been put to the test yet */
    RELIEF_FUTILE,    /* the statement after it spilled all the same */
};
static _Atomic(int)     g_relieve_state  = RELIEF_NONE;
static _Atomic(int64_t) g_relieve_wm     = 0;   /* the watermark of the last relief */
static _Atomic(int64_t) g_relieve_maps   = 0;   /* g_anon_maps at the last boundary */
static _Atomic(int64_t) g_relieve_large  = 0;   /* g_anon_large at the last boundary */
static _Atomic(int64_t) g_relieve_spills = 0;   /* g_anon_spills at the last boundary */
static _Atomic(bool)    g_relieve_other  = false;   /* the last relief took others' pools */

/* Statement boundary.  A free block keeps its pages and a standard pool
 * stays mapped, so the next query reuses them without faulting (see the idle
 * decay above).  Where memory is short that can turn against the next query:
 * a kept pool still counts toward the watermark, so memory the next query
 * wants in another form — a large block, or a pool of another heap — goes to
 * spill files instead.  A repeated heavy query then ran far slower than its
 * first run.  Handing back at every boundary near the watermark was no
 * answer either: the next statement maps and faults it straight back
 * (#750).  So the boundary acts on evidence, not on the footprint alone.
 *
 * The evidence is a spill: a mapping of the statement that just ended went
 * past RAM (g_anon_spills).  Then a heap that spilled a pool ran out of its
 * own, so its empty pools are its working set and stay, parked; the empty
 * anonymous pools of the heaps that did not are memory the spilling one
 * could not reach.  Those are unmapped — the relief — when that hands back
 * at least a pool and brings the next pool under the watermark; the
 * direct-block cache goes with them, and the pages of those heaps' other
 * free blocks.
 *
 * A relief can be futile: when the next statement that maps anything spills
 * again although it took the room for pools only, the room went back to the
 * same kind of memory it came from — more relief only refaults it.  No relief
 * then until a statement maps without spilling, or the watermark moves.  A
 * statement that maps nothing says nothing either way.  The other way round,
 * when the statement after a relief that took other threads' pools does not
 * spill but puts large blocks in that room and runs up to the watermark, it
 * needed the relief, and a repeat of it will again (a heavy query run again
 * and again): its boundary relieves as a spill's would.
 *
 * Without the evidence, near the watermark (the next pool would not fit),
 * the empty pools are parked (heap_park_empty_pools): the next statement
 * takes them back without a fault, and its large blocks can still have them
 * (heap_make_room).
 *
 * An empty spill pool is parked like the rest, its file and its mapping
 * kept for the next statement that spills, but its pages — dead data — are
 * discarded at the boundary that parks it (heap_spill_pools_discard): a
 * dirty one is dropped unwritten, which the kernel would otherwise write
 * back for nothing, and its memory is free; the next statement that spills
 * takes the pool back, its pages zero-filled anew.  Where pages cannot be
 * discarded the pool is unmapped instead.
 * When the relief acts, the empty spill pools go with the anonymous ones,
 * from every heap the relief visits, the spilling one's too, and a parked
 * spill pool unused for the idle decay's threshold goes too
 * (heap_spill_pools_age), so a server that is never idle does not keep its
 * file for good.  After spill pages are dropped, the limiting cgroup's
 * statistics are flushed (ray_sys_mem_flush): the kernel updates them
 * lazily and holds writers to them, and the dirty pages just dropped would
 * otherwise throttle the next writes as if they were still there (measured:
 * a 64 MB spill right after dropping 137 MB of dirty pages, 1.2 s instead of
 * 0.1 s, 900 MB cgroup).  The boundary
 * visits the heaps while any spill pool is mapped — far from the watermark
 * at most every RAY_FAR_VISIT_MS, and only for the spill pools.
 *
 * Every check is a relaxed load or a counter comparison; the walks — a
 * drain and a slab flush per heap, a few header reads per possibly-empty
 * pool, one freelist walk where a pool may be empty — run only on a spill or
 * near the watermark (far from it, while a spill pool is mapped: the header
 * reads and the walk).  A spill pool parked at this boundary costs a
 * mincore, a hole punched and the range reserved again; one parked before,
 * nothing.
 *
 * Only this thread's heap and the parked workers' are visited
 * (heap_each_quiescent).  Without file spill (Windows) the watermark does not
 * decide where memory goes — past it a pool comes from RAM all the same — so
 * there is nothing to win, and the memory is left to the idle decay.
 * Returns the number of blocks whose pages were released. */
int64_t ray_heap_relieve(void) {
    if (!RAY_HEAP_FILE_SPILL) return 0;
    if (atomic_load_explicit(&ray_parallel_flag, memory_order_relaxed) != 0)
        return 0;
    const int64_t pool = (int64_t)BSIZEOF(RAY_HEAP_POOL_ORDER);
    int64_t wm = heap_anon_watermark();
    int64_t committed = atomic_load_explicit(&g_anon_committed, memory_order_relaxed);

    /* What the statement that just ended did, and what that says of the
     * last relief. */
    int64_t maps   = atomic_load_explicit(&g_anon_maps, memory_order_relaxed);
    int64_t large  = atomic_load_explicit(&g_anon_large, memory_order_relaxed);
    int64_t spills = atomic_load_explicit(&g_anon_spills, memory_order_relaxed);
    int64_t peak   = atomic_exchange_explicit(&g_anon_stmt_peak, committed,
                                              memory_order_relaxed);
    bool spilled = atomic_exchange_explicit(&g_relieve_spills, spills,
                                            memory_order_relaxed) != spills;
    bool mapped = atomic_exchange_explicit(&g_relieve_maps, maps,
                                           memory_order_relaxed) != maps || spilled;
    large -= atomic_exchange_explicit(&g_relieve_large, large, memory_order_relaxed);
    bool needed = false;
    int state = atomic_load_explicit(&g_relieve_state, memory_order_relaxed);
    if (wm != atomic_load_explicit(&g_relieve_wm, memory_order_relaxed))
        state = RELIEF_NONE;
    else if (mapped && state == RELIEF_JUST) {
        needed = large >= pool && peak + pool > wm
              && atomic_load_explicit(&g_relieve_other, memory_order_relaxed);
        state = (spilled && large < pool) ? RELIEF_FUTILE : RELIEF_NONE;
    } else if (mapped && state == RELIEF_FUTILE && !spilled)
        state = RELIEF_NONE;
    atomic_store_explicit(&g_relieve_state, state, memory_order_relaxed);
    if (wm <= 0) return 0;

    bool relieve = (spilled || needed) && state == RELIEF_NONE;
    bool near = relieve || spilled || committed + pool > wm;
    if (!near && atomic_load_explicit(&g_spill_pools, memory_order_relaxed) == 0)
        return 0;
    int64_t now = ray_time_now_ms();
    if (!near) {
        if (now - atomic_load_explicit(&g_far_visit_ms, memory_order_relaxed)
            < RAY_FAR_VISIT_MS)
            return 0;
        atomic_store_explicit(&g_far_visit_ms, now, memory_order_relaxed);
    }
    relieve_visit_t v = { 0, (uint32_t)now, near, false, false };
    if (relieve) {
        relieve_measure_t m = { direct_cache_bytes(), 0 };
        heap_each_quiescent(heap_relieve_measure, &m);
        v.act = m.room >= pool && committed - m.room + pool <= wm;
        if (v.act) {
            direct_cache_drain();
            atomic_store_explicit(&g_relieve_wm, wm, memory_order_relaxed);
            atomic_store_explicit(&g_relieve_state, RELIEF_JUST, memory_order_relaxed);
            atomic_store_explicit(&g_relieve_other, m.room_other >= pool,
                                  memory_order_relaxed);
        }
    }
    heap_each_quiescent(heap_relieve_visit, &v);
    /* The next statement's peak starts from the footprint this boundary
     * leaves, not the one it found: what the relief handed back is no part
     * of it (its peak decides whether it needed a relief). */
    atomic_store_explicit(&g_anon_stmt_peak,
                          atomic_load_explicit(&g_anon_committed, memory_order_relaxed),
                          memory_order_relaxed);
    if (v.dropped) ray_sys_mem_flush();
    return v.released;
}

void ray_heap_merge(ray_heap_t* src) {
    ray_heap_t* dst = ray_tl_heap;
    if (!dst || !src) return;
    /* A parked pool's blocks are on no list; the freelist splice below
     * carries only listed ones. */
    heap_unpark_all(src);

    /* Merge stats: dst inherits src's outstanding allocations so that
     * future local frees of those blocks correctly decrement dst. */
    dst->stats.alloc_count     += src->stats.alloc_count;
    dst->stats.free_count      += src->stats.free_count;
    dst->stats.bytes_allocated += src->stats.bytes_allocated;
    dst->stats.slab_hits       += src->stats.slab_hits;
    dst->stats.direct_count    += src->stats.direct_count;
    dst->stats.direct_bytes    += src->stats.direct_bytes;
    if (src->stats.peak_bytes > dst->stats.peak_bytes)
        dst->stats.peak_bytes = src->stats.peak_bytes;

    /* Transfer slabs: fit into dst cache, coalesce overflow */
    for (int i = 0; i < RAY_SLAB_ORDERS; i++) {
        while (src->slabs[i].count > 0 && dst->slabs[i].count < dst->slab_cap[i])
            dst->slabs[i].stack[dst->slabs[i].count++] =
                src->slabs[i].stack[--src->slabs[i].count];
        while (src->slabs[i].count > 0) {
            ray_t* blk = src->slabs[i].stack[--src->slabs[i].count];
            int pidx = heap_find_pool(dst, blk);
            uintptr_t pb;
            uint8_t po;
            if (pidx >= 0) {
                pb = (uintptr_t)dst->pools[pidx].base;
                po = dst->pools[pidx].pool_order;
            } else {
                ray_pool_hdr_t* phdr = ray_pool_of(blk);
                if (!phdr) continue;
                pb = (uintptr_t)phdr;
                po = phdr->pool_order;
            }
            heap_coalesce(dst, blk, pb, po);
        }
    }

    /* Blocks other threads freed back to src, taken over by dst along with
     * src's pools. */
    ray_t* fblk = atomic_exchange_explicit(&src->foreign, NULL,
                                           memory_order_acquire);
    while (fblk) {
        ray_t* next = fblk->fl_next;
        int pidx = heap_find_pool(dst, fblk);
        uintptr_t pb;
        uint8_t po;
        if (pidx >= 0) {
            pb = (uintptr_t)dst->pools[pidx].base;
            po = dst->pools[pidx].pool_order;
        } else {
            ray_pool_hdr_t* phdr = ray_pool_of(fblk);
            if (!phdr) { fblk = next; continue; }
            pb = (uintptr_t)phdr;
            po = phdr->pool_order;
        }
        /* dst inherited src's bytes_allocated above, and these blocks are
         * still charged in it — they were freed to their owner but never
         * drained.  Coalescing them without this leaves the charge standing
         * for good, so .sys.mem drifts up by every merged pending block. */
        RAY_STAT(dst->stats.bytes_allocated -= BSIZEOF(fblk->order));
        heap_coalesce(dst, fblk, pb, po);
        fblk = next;
    }

    /* Merge freelists: circular list splice (src chain into dst chain) */
    for (int i = RAY_ORDER_MIN; i < RAY_HEAP_FL_SIZE; i++) {
        if (fl_empty(&src->freelist[i])) continue;

        ray_fl_head_t* src_head = &src->freelist[i];
        ray_fl_head_t* dst_head = &dst->freelist[i];

        /* Splice: src's chain [src_first...src_last] into dst after sentinel */
        ray_t* src_first = src_head->fl_next;
        ray_t* src_last  = src_head->fl_prev;
        ray_t* dst_first = dst_head->fl_next;

        /* src_first goes after dst sentinel */
        dst_head->fl_next = src_first;
        src_first->fl_prev = (ray_t*)dst_head;

        /* src_last connects to old dst_first */
        src_last->fl_next = dst_first;
        dst_first->fl_prev = src_last;

        dst->avail |= (1ULL << i);

        /* Reset src sentinel to empty */
        fl_init(src_head);
    }

    src->avail = 0;

    /* src's pools come with their adoption marks, and its record joins
     * dst's: dst's destroy keeps an ended thread's block src adopted, as
     * src's would have (#2114). */
    heap_adopt_carry(dst, src);

    /* Update pool headers: set heap_id to dst, transfer pool entries.
     * Do NOT rewrite heap_id for pools that can't be tracked — that would
     * make coalescing reference a pool not in dst's pool table. */
    for (uint32_t i = 0; i < src->pool_count; i++) {
        if (dst->pool_count < RAY_MAX_POOLS) {
            ray_pool_hdr_t* hdr = (ray_pool_hdr_t*)src->pools[i].base;
            hdr->heap_id = dst->id;
            dst->pools[dst->pool_count++] = src->pools[i];
        } else {
            /* Pool overflow: only triggers at RAY_MAX_POOLS (512 pools = 16GB+).
             * dst cannot track the pool, so it could never be released —
             * fatal in every build.  Explicit rather than assert(0): under
             * -DNDEBUG that compiled away and the pool leaked silently (#652). */
            fprintf(stderr, "rayforce: ray_heap_merge: pool overflow at "
                            "RAY_MAX_POOLS (%d)\n", (int)RAY_MAX_POOLS);
            abort();
        }
    }
    src->pool_count = 0;
    heap_relock_pools(dst);   /* src's parked pools, unparked above */
}

/* --------------------------------------------------------------------------
 * Public foreign-blocks flush
 * -------------------------------------------------------------------------- */

void ray_heap_flush_foreign(void) {
    ray_heap_t* h = ray_tl_heap;
    if (!h) return;
    /* No ray_parallel_flag gate: the list holds only this heap's own blocks,
     * and only this thread coalesces into its own freelists. */
    heap_drain_foreign(h);
}

/* --------------------------------------------------------------------------
 * Post-dispatch reclaim (dispatcher side)
 *
 * A parallel operator's workers allocate their per-task buffers from their
 * own heaps and the main thread frees them once the dispatch has completed,
 * so every such block ends up on the owning worker's foreign list.  The
 * owner takes that list back only when an allocation finds its freelists
 * empty at the order it needs — and a warm worker with a partly cut pool
 * rarely does: it keeps splitting fresh pool space instead, touching new
 * pages every round while its own freed blocks wait on the list.  Under a
 * steady stream of such operators the process grows by one full pool per
 * worker before any block is reused, and nothing short of the idle decay
 * (which needs the process to sit quiet) drains it earlier.
 *
 * So the dispatcher drains each worker's list at the end of each parallel
 * region.  The conditions are the ones the decay sweep relies on: the flag
 * is clear, so every worker has done its last pending-- and is claiming
 * nothing, allocating nothing and freeing nothing until the next dispatch;
 * a concurrent push onto a foreign list from some other thread is safe
 * because the drain takes the whole list in one exchange and leaves later
 * arrivals for the next round.  Only pool workers qualify: the registry
 * also holds the heaps of other live threads (a server's poll thread, an
 * embedding's own threads), whose freelists only their owner may touch, so
 * the pool names the heaps rather than this walking the registry.  No
 * pages are released here — the blocks only go back to freelists, so the
 * next round reuses them without faulting.  Cost: one load per worker and
 * the coalescing of whatever was freed cross-thread since the last
 * dispatch, work the owner would otherwise do on its next dry allocation.
 * -------------------------------------------------------------------------- */

void ray_heap_reclaim_worker(ray_heap_t* h) {
    if (!h) return;
    if (atomic_load_explicit(&ray_parallel_flag, memory_order_acquire) != 0)
        return;
    if (!atomic_load_explicit(&h->foreign, memory_order_relaxed)) return;
    heap_drain_foreign(h);
}

/* --------------------------------------------------------------------------
 * Pending-merge queue (lock-free LIFO)
 *
 * Workers that are torn down push their heap onto this queue instead of
 * destroying it immediately. The main thread drains the queue, merging
 * each pending heap into its own and then destroying it.
 * -------------------------------------------------------------------------- */

void ray_heap_push_pending(ray_heap_t* heap) {
    if (!heap) return;
    /* Unregister so no new foreign blocks target this heap (lock: serialize
     * against concurrent destroyers walking the registry). */
    ray_registry_lock();
    ray_heap_registry[heap->id % RAY_HEAP_REGISTRY_SIZE] = NULL;
    ray_registry_unlock();
    /* Lock-free push: CAS loop on global LIFO head */
    heap->pending_next = atomic_load_explicit(&ray_heap_pending_merge, memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(
            &ray_heap_pending_merge,
            &heap->pending_next, heap,
            memory_order_release, memory_order_relaxed))
        ;
}

void ray_heap_drain_pending(void) {
    /* Atomically steal the entire pending list */
    ray_heap_t* pending = atomic_exchange_explicit(
        &ray_heap_pending_merge, NULL,
        memory_order_acquire);
    while (pending) {
        ray_heap_t* next = pending->pending_next;
        ray_heap_merge(pending);
        /* Free the heap struct (pools already transferred by merge) */
        uint16_t saved_id = pending->id;
        size_t heap_sz = (sizeof(ray_heap_t) + 4095) & ~(size_t)4095;
        ray_vm_free(pending, heap_sz);
        heap_id_release(saved_id);
        pending = next;
    }
}

/* --------------------------------------------------------------------------
 * Scratch arena: bump allocator backed by buddy-allocated 64KB blocks
 * -------------------------------------------------------------------------- */

void* ray_scratch_arena_push(ray_scratch_arena_t* a, size_t nbytes) {
    /* 16-byte alignment */
    nbytes = (nbytes + 15) & ~(size_t)15;

    if (RAY_LIKELY(a->ptr != NULL && a->ptr + nbytes <= a->end))
        goto bump;

    /* Need a new backing block */
    if (a->n_backing >= RAY_ARENA_MAX_BACKING) return NULL;

    size_t block_data = BSIZEOF(RAY_ARENA_BLOCK_ORDER) - 32;
    /* If request exceeds standard block, allocate exact-fit */
    size_t alloc_size = nbytes > block_data ? nbytes : block_data;
    ray_t* blk = ray_alloc(alloc_size);
    if (!blk) return NULL;
    a->backing[a->n_backing++] = blk;
    a->ptr = (char*)ray_data(blk);
    /* The window ends at the block's real capacity.  `order` describes the
     * block size only for buddy blocks: a request at or above
     * RAY_HEAP_POOL_ORDER comes back as a DIRECT block, mapped at its exact
     * page-rounded size and tagged with the RAY_ORDER_DIRECT sentinel.
     * Reading that sentinel as an order claims a 2^39-byte block, and every
     * push after the one that triggered it is then bump-allocated past the
     * end of the mapping — a write straight into unmapped address space.
     * ray_block_data_bytes covers both block kinds. */
    a->end = a->ptr + ray_block_data_bytes(blk);

bump:;
    void* ret = a->ptr;
    a->ptr += nbytes;
    return ret;
}

void ray_scratch_arena_reset(ray_scratch_arena_t* a) {
    for (int i = 0; i < a->n_backing; i++)
        ray_free(a->backing[i]);
    a->n_backing = 0;
    a->ptr = NULL;
    a->end = NULL;
}

/* --------------------------------------------------------------------------
 * Parallel begin / end
 * -------------------------------------------------------------------------- */

void ray_parallel_begin(void) { atomic_store(&ray_parallel_flag, 1); }
void ray_parallel_end(void) {
    atomic_store(&ray_parallel_flag, 0);
    ray_heap_gc();
}

/* --------------------------------------------------------------------------
 * Native footprint — ray_shallow_bytes / ray_retained_bytes (rayforce.h)
 *
 * Read-only mirrors of the ownership rules in ray_release_owned_refs and
 * of the mapping arithmetic in ray_free.  Keep the three in step: a new
 * owned child kind belongs in retained_walk, a new private-storage kind
 * (one only its holder releases and no API hands out) in shallow too.
 * -------------------------------------------------------------------------- */

/* Bytes of a file mapping owned by block v (mmod 1) — the size ray_free
 * hands to the unmap.  A string column reaches its region descriptor
 * through its pool (or the registry once the pool was swapped); anything
 * else is the page-rounded payload plus an inline passenger index. */
static size_t mapped_block_bytes(const ray_t* v) {
    if (v->type == RAY_TABLE || v->type == RAY_DICT || v->type == RAY_LIST) return 0;
    {
        /* Same route as ray_free: the pool's descriptor for a string
         * column, else the registry — which also holds every indexed
         * mapped column (col.c), whether or not its index is still
         * attached. */
        ray_file_map_t* m = NULL;
        if (v->type == RAY_STR && v->str_pool && !RAY_IS_ERR(v->str_pool) &&
            v->str_pool->mmod == 3)
            m = v->str_pool->file_map;
        if (!m) m = ray_file_map_lookup(v);
        if (m) return m->len;
    }
    if (v->type <= 0 || v->type >= RAY_TYPE_COUNT) return 0;
    uint8_t esz = ray_sym_elem_size(v->type, v->attrs);
    size_t data_size = 32 + (size_t)v->len * esz;
    if (v->type == RAY_STR) {
        size_t pool_len = 0;
        if (v->str_pool && !RAY_IS_ERR(v->str_pool) && v->str_pool->len > 0)
            pool_len = (size_t)v->str_pool->len;
        data_size += 32 + pool_len;
    }
    if ((v->attrs & RAY_ATTR_HAS_INDEX) && v->index && !RAY_IS_ERR(v->index)) {
        ray_index_t* ix = ray_index_payload(v->index);
        if (ix->markers & RAY_MARK_MMAP) {
            int64_t region_off = ((int64_t)data_size + 31) & ~(int64_t)31;
            data_size = (size_t)(region_off + ray_index_inline_size(ix));
        }
    }
    return (data_size + 4095) & ~(size_t)4095;
}

/* The allocation behind one block, and nothing it points at. */
static size_t block_own_bytes(const ray_t* v) {
    if (!v) return 0;
    if (v->attrs & RAY_ATTR_ARENA) return 0;          /* singletons, arena values */
    switch (v->mmod) {
    case 1:  return mapped_block_bytes(v);            /* owns its mapping */
    case 2:  return 0;                                /* borrowed */
    case 3:  return 0;                                /* pool inside a column's region */
    default: break;
    }
    if (ray_is_direct(v)) return ray_direct_map_size(v);
    if (v->order < RAY_ORDER_MIN || v->order > RAY_HEAP_MAX_ORDER) return 0;
    return BSIZEOF(v->order);
}

/* Heap-resident index: its block plus its tables.  A mapping passenger is
 * charged through the column's mapping. */
static size_t index_own_bytes(const ray_t* idx) {
    if (!idx || RAY_IS_ERR(idx) || idx->mmod == 1) return 0;
    ray_index_t* ix = ray_index_payload((ray_t*)idx);
    if (ix->markers & RAY_MARK_MMAP) return 0;
    size_t n = block_own_bytes(idx);
    ray_t* kids[5];
    int k = ray_index_child_blocks(ix, kids, 5);
    for (int i = 0; i < k; i++) n += block_own_bytes(kids[i]);
    return n;
}

size_t ray_shallow_bytes(const ray_t* v) {
    if (!v) return 0;
    size_t n = block_own_bytes(v);
    if (RAY_IS_ERR(v)) return n;
    if (ray_is_atom(v)) {
        if (ray_atom_owns_obj(v) && v->obj && !RAY_IS_ERR(v->obj))
            n += block_own_bytes(v->obj);
        return n;
    }
    if (v->attrs & RAY_ATTR_SLICE) return n;
    if (v->type == RAY_INDEX) return index_own_bytes(v);
    if (v->type == RAY_ENCCOL) return block_own_bytes(v) + ray_enccol_own_bytes((ray_t*)v);
    if (v->attrs & RAY_ATTR_HAS_INDEX) n += index_own_bytes(v->index);
    if (v->type == RAY_STR && v->str_pool && !RAY_IS_ERR(v->str_pool))
        n += block_own_bytes(v->str_pool);
    return n;
}

/* Pointer set for the retained walk: open addressing over ray_sys_alloc,
 * so the walk never touches the heap it is measuring.  On OOM the set stops
 * growing and add() answers "new" for everything — the walk then still
 * terminates (the value graph is acyclic) and can only over-count. */
typedef struct { const ray_t** slots; size_t cap; size_t n; } ptrset_t;

static bool ptrset_add(ptrset_t* s, const ray_t* p) {
    if (s->n * 2 >= s->cap) {
        size_t ncap = s->cap ? s->cap * 2 : 64;
        const ray_t** ns = (const ray_t**)ray_sys_alloc(ncap * sizeof(*ns));
        if (!ns) return true;
        memset(ns, 0, ncap * sizeof(*ns));
        for (size_t i = 0; i < s->cap; i++) {
            const ray_t* q = s->slots[i];
            if (!q) continue;
            size_t h = ((uintptr_t)q >> 5) & (ncap - 1);
            while (ns[h]) h = (h + 1) & (ncap - 1);
            ns[h] = q;
        }
        if (s->slots) ray_sys_free((void*)s->slots);
        s->slots = ns; s->cap = ncap;
    }
    size_t h = ((uintptr_t)p >> 5) & (s->cap - 1);
    while (s->slots[h]) {
        if (s->slots[h] == p) return false;
        h = (h + 1) & (s->cap - 1);
    }
    s->slots[h] = p; s->n++;
    return true;
}

/* The values still to visit: a sum does not depend on the order, so the
 * walk keeps them on a stack of its own instead of recursing per level (a
 * value can be nested arbitrarily deep at run time, #1591).  Over
 * ray_sys_alloc, as the set; a push that cannot grow skips that child,
 * the walk then under-counts rather than fails. */
typedef struct { const ray_t** v; size_t n, cap; const ray_t* local[64]; } rwstack_t;
static void rw_push(rwstack_t* st, const ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return;
    if (st->n == st->cap) {
        size_t ncap = st->cap * 2;
        const ray_t** g = (const ray_t**)ray_sys_alloc(ncap * sizeof *g);
        if (!g) return;
        memcpy(g, st->v, st->n * sizeof *g);
        if (st->v != st->local) ray_sys_free((void*)st->v);
        st->v = g;
        st->cap = ncap;
    }
    st->v[st->n++] = x;
}

static size_t retained_walk(const ray_t* root, ptrset_t* seen) {
    rwstack_t st;
    st.v = st.local; st.n = 0; st.cap = sizeof st.local / sizeof st.local[0];
    size_t n = 0;
    rw_push(&st, root);
    while (st.n > 0) {
        const ray_t* v = st.v[--st.n];
        if (!ptrset_add(seen, v)) continue;
        size_t own = block_own_bytes(v);

        if (ray_is_atom(v)) {
            n += own;
            if (v->type == RAY_LAMBDA) {
                ray_t*  lam   = (ray_t*)v;
                ray_t** slots = (ray_t**)ray_data(lam);
                for (int i = 0; i < 4; i++) rw_push(&st, slots[i]);
                rw_push(&st, LAMBDA_NFO(lam));
                rw_push(&st, LAMBDA_DBG(lam));
                rw_push(&st, LAMBDA_CLOSURE(lam));
                rw_push(&st, LAMBDA_CAPROWS(lam));
                continue;
            }
            if (ray_atom_owns_obj(v)) rw_push(&st, v->obj);
            continue;
        }
        if (v->attrs & RAY_ATTR_SLICE) { n += own; rw_push(&st, v->slice_parent); continue; }
        if (v->type == RAY_INDEX) {
            ray_index_t* ix = ray_index_payload((ray_t*)v);
            if (v->mmod == 1 || (ix->markers & RAY_MARK_MMAP)) continue;   /* a mapped index: none of it */
            n += own;
            ray_t* kids[5];
            int k = ray_index_child_blocks(ix, kids, 5);
            for (int i = 0; i < k; i++) rw_push(&st, kids[i]);
            continue;
        }
        n += own;
        if (v->type == RAY_ENCCOL) {
            ray_t* kids[3];
            int nk = ray_enccol_children((ray_t*)v, kids);
            for (int i = 0; i < nk; i++) rw_push(&st, kids[i]);
            continue;
        }
        if ((v->attrs & RAY_ATTR_HAS_INDEX) && v->index && !RAY_IS_ERR(v->index) &&
            v->index->mmod != 1)
            rw_push(&st, v->index);
        if (v->type == RAY_STR) {
            if (v->str_pool && !RAY_IS_ERR(v->str_pool)) rw_push(&st, v->str_pool);
            continue;
        }
        if (v->type == RAY_SYM) continue;   /* the domain is not a ray_t */
        if (RAY_IS_PARTED(v->type) || v->type == RAY_LIST) {
            ray_t** ptrs = (ray_t**)ray_data((ray_t*)v);
            for (int64_t i = 0; i < v->len; i++) rw_push(&st, ptrs[i]);
            continue;
        }
        if (v->type == RAY_MAPCOMMON || v->type == RAY_TABLE || v->type == RAY_DICT) {
            ray_t** slots = (ray_t**)ray_data((ray_t*)v);
            rw_push(&st, slots[0]);
            rw_push(&st, slots[1]);   /* plain-table */
        }
    }
    if (st.v != st.local) ray_sys_free((void*)st.v);
    return n;
}

size_t ray_retained_bytes(const ray_t* v) {
    ptrset_t seen = { NULL, 0, 0 };
    size_t n = retained_walk(v, &seen);
    if (seen.slots) ray_sys_free((void*)seen.slots);
    return n;
}
