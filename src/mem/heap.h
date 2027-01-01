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

#ifndef RAY_HEAP_H
#define RAY_HEAP_H

/*
 * heap.h -- Rayforce-style per-thread heap allocator (zero-prefix layout).
 *
 * Each thread owns one ray_heap_t. Blocks are allocated from self-aligned
 * mmap'd pools via buddy splitting. ray_t IS the block — no prefix.
 *
 * Pool metadata (heap_id, pool_order) is stored in a pool header at
 * offset 0 of each self-aligned pool (first min-block reserved).
 * Pool base is derived in O(1): ptr & ~(pool_size - 1).
 *
 * Free-list prev/next overlay aux bytes 0-15 of ray_t (unused when free).
 * A free block has rc == 0 and the free type RAY_FREE_TYPE beside its
 * order; rc == 0 alone is also a block another thread is releasing
 * (heap_block_free in heap.c, #2133).
 *
 * Cross-thread free uses a foreign_blocks list (checked via pool heap_id).
 */

#include <rayforce.h>
#include "core/platform.h"
#include "ops/ops.h"
#include <stdint.h>

/* ===== Attribute Flags =====
 *
 * The `attrs` byte in ray_t is type-namespaced: the same bit positions carry
 * different meanings depending on the object's type tag.
 *
 *   Bits 0x01-0x03  RAY_SYM vectors:  sym index width (RAY_SYM_W8/W16/W32/W64)
 *   Bits 0x01-0x10  function objects (RAY_UNARY/BINARY/VARY): RAY_FN_* flags
 *   Bit  0x01       -RAY_STR atoms:  RAY_ATTR_STR_CELL (a string column's cell bound for a row)
 *   Bit  0x02       -RAY_STR atoms:  RAY_ATTR_STR_COLCELL (that cell's column is a STR vector)
 *   Bit  0x01       -RAY_SYM atoms:  RAY_ATTR_SYM_COLCELL (a SYM column's cell bound for a row)
 *   Bit  0x02       internal RAY_LIST expressions: FV_LATE_ENLIST (query.c)
 *   Bit  0x02       -RAY_I64 atoms:  RAY_ATTR_GRAPH (ray_rel_t* CSR handle in .i64)
 *   Bit  0x04       -RAY_I64 atoms:  RAY_ATTR_HNSW (HNSW handle in .i64)
 *   Bit  0x08       vectors:         RAY_ATTR_HAS_INDEX (index ray_t* in aux[0..7])
 *   Bit  0x08       -RAY_I64 atoms:  RAY_ATTR_EMBMODEL (embedding model handle in .i64)
 *   Bit  0x10       vectors:         RAY_ATTR_SLICE
 *   Bit  0x20       -RAY_SYM:        ATTR_QUOTED (quoted/literal symbol; default = name reference)
 *   Bit  0x20       -RAY_I64 atoms:  RAY_ATTR_DLPROG (Datalog program handle in .i64)
 *   Bit  0x20       vectors:         RAY_ATTR_SORTED (non-descending order marker)
 *   Bit  0x40       vectors:         RAY_ATTR_HAS_NULLS (sentinel-encoded; payload is truth;
 *                                    a slice inherits its parent's bit)
 *   Bit  0x80       all types:       RAY_ATTR_ARENA (arena-allocated, no refcount)
 *
 * Overlapping bit values are safe because consumers always check the type tag
 * before interpreting attrs.
 *
 * Bit 0x20 on vectors is now RAY_ATTR_SORTED (see below).
 */

/* RAY_ATTR_SORTED (vectors): the vector's elements are known to be in
 * non-descending order.  A pure marker — no backing structure, no
 * allocation.  Set only via (.attr.set 'sorted v) after an O(n) verify
 * scan, so it never lies.  0x20 is free for vectors (on -RAY_SYM atoms
 * the same bit is ATTR_QUOTED).  Order-aware operators (asof-join) may trust it. */
#define RAY_ATTR_SORTED  0x20

#ifndef RAY_ATTR_SLICE
#define RAY_ATTR_SLICE        0x10
#endif
#define RAY_ATTR_HAS_NULLS    0x40
#define RAY_ATTR_ARENA        0x80

/* I64 atom carries an owning ray_rel_t* (CSR graph) in its .i64 slot.
 * Checked by .graph.* builtins before dereferencing.  User may call
 * (.graph.free h) explicitly; the heap finalizer also frees the underlying
 * ray_rel_t when the atom's rc drops to zero so rebindings/scope-exit
 * never leak the graph. */
/* RAY_ATTR_STR_CELL (-RAY_STR atoms): the atom is one cell of a string
 * column, bound by a query that evaluates an expression row by row.  `in`
 * answers it as one value, as it answers a string element of a collection,
 * not character by character as it answers a lone string literal. */
#define RAY_ATTR_STR_CELL     0x01

/* RAY_ATTR_STR_COLCELL (-RAY_STR atoms, beside RAY_ATTR_STR_CELL): the
 * cell's column is a STR vector, not a LIST of strings.  A comparison
 * reads it as the column it stands for: against a symbol it is the type
 * error a STR column gives, where a written or computed string atom, or a
 * LIST cell, is read as the symbol it spells (ray_cmp_sym_text, #1973).
 * The mark is on the object, not on the text: the cell handed on as it is,
 * as a lambda's argument, still stands for its column and raises against
 * a symbol, while a new string made from it, (concat s ""), is a string
 * the query computed and reads as the symbol it spells.  That is
 * intended. */
#define RAY_ATTR_STR_COLCELL  0x02

/* RAY_ATTR_SYM_COLCELL (-RAY_SYM atoms): the atom is one cell of a SYM
 * column, bound by a query that evaluates an expression row by row.  As
 * the pattern of str-find whose text is a symbol atom it stands for its
 * column: the type error str-find gives a vector pattern, as the same call
 * gives over the whole column and outside a query (#2023).  Cleared once
 * the row is evaluated. */
#define RAY_ATTR_SYM_COLCELL  0x01

/* RAY_ATTR_ORDER_NOTES (RAY_TABLE): the order notes this table's columns
 * carry hold for this table.  A HASH or PART index may note that the rows
 * of each group are ordered by another column, named by symbol
 * (idxop.h order_sym); the note travels with the column vector, and a
 * column moves freely between tables, so it is only true of the table it
 * was made for.  The sort that writes a note marks its result, a splayed
 * load marks the table it returns, and xcol, xcols, select, update and
 * left-join carry the mark from the table they read when each noted column
 * and the column its note names are the same objects there
 * (ray_table_carry_order_notes).  Any other table lacks it, an in-place
 * column edit clears it, and asof-join trusts a note only on a right table
 * that has it.  A save of a table without it writes no note.
 * Never on the wire (RAY_SERDE_ATTR_WIRE_MASK). */
#define RAY_ATTR_ORDER_NOTES  0x01
#define RAY_ATTR_GRAPH        0x02

/* I64 atom carries an owning ray_hnsw_t* in its .i64 slot.
 * Checked by HNSW builtins before dereferencing.  User must (.emb.hnsw.free h). */
#define RAY_ATTR_HNSW         0x04

/* I64 atom carries a counted reference to a ray_embmodel_t (an embedding
 * model: its tokenizer and weights) in its .i64 slot.  A model never changes
 * once opened, so every handle shares the one object: a copy of the atom
 * takes a reference of its own and the last release frees the model.
 * Reuses 0x08 (RAY_ATTR_HAS_INDEX on vectors); the -RAY_I64 type tag
 * disambiguates. */
#define RAY_ATTR_EMBMODEL     0x08

/* I64 atom carries an owning dl_program_t* (a Datalog program) in its .i64
 * slot.  Checked by the dl-* builtins before dereferencing, so a forged/plain
 * integer or an arithmetic copy (which drops attrs) is rejected with a type
 * error instead of being reinterpreted as a pointer — see dl_unwrap_program.
 * Reuses 0x20 (RAY_ATTR_SORTED on vectors / ATTR_QUOTED on -RAY_SYM); the
 * -RAY_I64 type tag disambiguates.  The heap finalizer frees the program when
 * its owning atom is released; users may call (dl-free h) for early release. */
#define RAY_ATTR_DLPROG       0x20

/* The attrs that mark an I64 atom as a process-local handle (a graph, a
 * vector index, an embedding model or a Datalog program): its .i64 slot is
 * a pointer into this process.  Such an atom has no wire form and must
 * never be copied into a plain I64 cell, where it would read as an
 * ordinary integer.
 *
 * This mask is the one list of handle kinds.  A new kind of handle is
 * added here and nowhere else: the serializer, the journal snapshot, the
 * table builder, the vector builders and the query planner all test this
 * mask (or ray_is_handle_atom), never the bits one by one. */
#define RAY_HANDLE_ATTRS (RAY_ATTR_GRAPH | RAY_ATTR_HNSW | RAY_ATTR_EMBMODEL | RAY_ATTR_DLPROG)

static inline bool ray_is_handle_atom(const ray_t* x) {
    return x && x->type == -RAY_I64 && (x->attrs & RAY_HANDLE_ATTRS);
}

/* Vector is a linked column.  The 8 bytes of the aux union at offset
 * 8 (i.e. parent->_idx_pad / parent->slice_offset / parent->str_pool
 * slot, depending on which arm is in use) hold an int64
 * sym ID naming the target table.  Resolved against the global env at
 * deref time.  Restricted to RAY_I32 / RAY_I64 vectors — STR/SYM/SLICE
 * already use bytes 8-15 for their own pointers/data so HAS_LINK on
 * those types would alias.
 *
 * Coexists with HAS_INDEX: bytes 0-7 carry the index pointer (or saved
 * aux), bytes 8-15 carry the link sym; both bits can be set on the
 * same column.
 *
 * Same numeric value as RAY_ATTR_HNSW (HNSW handles are -RAY_I64 atoms,
 * the type tag disambiguates). */
#define RAY_ATTR_HAS_LINK     0x04

/* Vector carries an attached accelerator index in aux[0..7] (a ray_t*
 * of type RAY_INDEX).  The original 16-byte aux union content
 * (slice_offset, str_pool, link_target) is preserved inside the
 * index ray_t and restored on detach.
 *
 * HAS_NULLS is preserved on the parent across attach/detach; many call
 * sites use it as a cheap "do I need null-aware logic?" gate.  Null state
 * itself is sentinel-encoded in the payload (see src/vec/vec.c) so the
 * index pointer overlay at bytes 0-7 does not affect ray_vec_is_null. */
#define RAY_ATTR_HAS_INDEX    0x08

/* ===== Internal Allocator Variants ===== */

/* ray_free for a block whose last reference was just dropped: v is not
 * NULL, not an error and not arena-owned, the checks ray_release_last
 * already made.  ray_release frees through it. */
void      ray_free_last_ref(ray_t* v);

ray_t*    ray_alloc_copy(ray_t* v);
ray_t*    ray_scratch_alloc(size_t data_size);
ray_t*    ray_scratch_realloc(ray_t* v, size_t new_data_size);
/* Resize direct block v (plain bytes, one holder) to data_size without a
 * copy (mremap); the block answered replaces v.  NULL, v untouched, where
 * it cannot be done in place (heap.c). */
ray_t*    ray_block_resize(ray_t* v, size_t data_size);

/* ===== COW (Copy-on-Write) ===== */

ray_t*    ray_cow(ray_t* v);

#ifdef DEBUG
/* Test seam: ray_alloc on this thread returns NULL for `count` calls,
 * starting with the nth from now; nth 0 disarms. */
void ray_alloc_fail_set_for_test(int64_t nth, int64_t count);
/* How many allocations on this thread are still to come before the armed
 * failure (0: it fired, or none is armed). */
int64_t ray_alloc_fail_armed_for_test(void);
/* Pool tasks running on this thread (raised by pool.c), and: the armed
 * failure skips allocations made inside one (true) or counts them. */
extern _Thread_local int ray_test_in_pool_task;
void ray_alloc_fail_skip_tasks_for_test(bool skip);
/* Test seam: the pools a heap may hold (0: RAY_MAX_POOLS), how many pools
 * share a size before the next ones double (0: the default), and the most
 * doublings (UINT32_MAX: the default; 0: standard pools only, the old
 * ceiling).  See heap_add_pool. */
void ray_heap_test_pool_growth(uint32_t max_pools, uint32_t grow_every, uint32_t grow_max);
/* Test seam: a pool of an order above `max_order` is refused by RAM and
 * spill file alike, as on a box with room for neither (0 disarms).
 * Disarmed by ray_test_hooks_off. */
void ray_heap_test_pool_refuse(uint8_t max_order);
#endif

/* ===== Memory Statistics ===== */

typedef struct {
    size_t alloc_count;      /* ray_alloc calls */
    size_t free_count;       /* ray_free calls */
    size_t bytes_allocated;  /* currently allocated */
    size_t peak_bytes;       /* high-water mark */
    size_t slab_hits;        /* slab cache hits */
    size_t direct_count;     /* active direct mmaps */
    size_t direct_bytes;     /* bytes in direct mmaps */
    size_t sys_current;      /* committed RAM: buddy pools + sys allocs (bytes) */
    size_t sys_peak;         /* committed RAM high-water mark */
    size_t sys_mapped;       /* file-backed bytes mapped (columns, sym, CSV) */
    size_t sys_mapped_peak;  /* file-backed mapping high-water mark */
} ray_mem_stats_t;

/* Query-scoped allocation trace.  Unlike ray_mem_stats_t (a lifetime snapshot
 * of one heap), this aggregates allocation/free activity from every thread
 * while active.  Only one scope may be active process-wide. */
typedef struct {
    uint64_t alloc_count;
    uint64_t free_count;
    uint64_t allocated_bytes;
    uint64_t freed_bytes;
    int64_t  net_bytes;
    uint64_t peak_live_bytes;
} ray_mem_trace_t;

/* One file mapping that more than one block lives in.
 *
 * A splayed string column and its pool are written contiguously and mapped
 * together, so the region cannot end when either one of them does: a
 * selection may hold the pool after the column it was gathered from is
 * gone.  The descriptor lives on the heap rather than inside the mapping —
 * it has to outlive it to unmap it — and the pool holds it (mmod 3) while
 * the column merely references the pool.
 *
 * Kept off the buddy heap (ray_sys_alloc) so a block being freed can drop
 * the last reference without re-entering the allocator it is inside. */
typedef struct ray_file_map_s {
    void*    base;   /* what to hand back to ray_vm_unmap_file */
    size_t   len;
    /* Blocks still living in the region.  Both of them take one at map
     * time — the column as well as the pool — so a path that swaps the
     * column's pool pointer (str_pool_cow deep-copies a mapped pool
     * before mutating it) drops the pool's reference without pulling the
     * region out from under the column that is mid-mutation.
     *
     * Atomic because a column and a result sharing its pool can be freed
     * on different threads. */
    uint32_t rc;
    struct ray_file_map_s* next;   /* chain within its registry bucket */
} ray_file_map_t;

/* Make a mapping findable by the address it was mapped at.  Only needed
 * once a block inside it loses its own route to the descriptor — see
 * str_pool_cow — so the table holds mutated mapped columns only. */
void ray_file_map_register(const void* base, ray_file_map_t* m);
/* The mapping that starts at `base`, or NULL.  A mapped column's header is
 * the start of its region, so a column passes itself. */
ray_file_map_t* ray_file_map_lookup(const void* base);
void ray_file_map_release(ray_file_map_t* m);

/* ===== Forward Declarations (internal types) ===== */

typedef struct ray_heap      ray_heap_t;
typedef struct ray_sym_table ray_sym_table_t;
typedef struct ray_sym_map   ray_sym_map_t;
typedef struct ray_task      ray_task_t;
typedef struct ray_dispatch  ray_dispatch_t;

/* ===== Heap Lifecycle ===== */

void     ray_heap_init(void);
void     ray_heap_destroy(void);

/* What a heap's start takes from the environment (the slab budget,
 * RAY_SLAB_BUDGET; the spill directory, RAY_HEAP_SWAP / TMPDIR), read once
 * by ray_heap_env_read.  A thread pool reads it as it is made and starts
 * each worker's heap from it (ray_heap_init_env), so a worker coming up
 * after the pool is handed out calls no getenv a caller's setenv could
 * race.  ray_heap_take_idle pops an abandoned heap and makes it ready for
 * adoption (on the calling thread); ray_heap_init_env binds it to the
 * calling thread, or maps a fresh heap when `taken` is NULL;
 * ray_heap_give_back returns a taken heap nobody bound.  ray_heap_init()
 * is all of it for the calling thread. */
typedef struct {
    size_t slab_budget;
    char   swap_path[256];
} ray_heap_env_t;
void     ray_heap_env_read(ray_heap_env_t* env);
ray_heap_t* ray_heap_take_idle(const ray_heap_env_t* env);
void     ray_heap_init_env(const ray_heap_env_t* env, ray_heap_t* taken);
void     ray_heap_give_back(ray_heap_t* h);

/* Detach the calling thread from its heap WITHOUT tearing the heap down:
 * the heap stays registered and is handed to the next thread that calls
 * ray_heap_init().  It keeps the pools that hold a live block; its empty
 * pools are unmapped and the pages of its other free blocks given back,
 * since no maintenance point visits an idle heap.
 *
 * This is what a thread that exits must use.  A cross-thread free resolves
 * the owning heap through ray_heap_registry and pushes the block onto it
 * without taking a lock — that lookup is only sound while every registered
 * heap outlives the blocks it owns, so a thread may never unregister and
 * munmap a heap that another thread might still be freeing into.
 * ray_heap_destroy remains the real teardown, for process shutdown. */
void     ray_heap_abandon(void);
void     ray_heap_merge(ray_heap_t* src);
void     ray_heap_flush_foreign(void);
/* Give a parked worker's heap the blocks other threads freed to it.  For the
 * dispatcher, once a parallel region has ended: a worker only drains its own
 * list when its freelists run dry, so between dispatches the blocks the main
 * thread freed sit unused while the worker keeps cutting fresh pool space.
 * The caller vouches that the owning thread is idle (a pool worker on its
 * semaphore); must run with ray_parallel_flag clear, does nothing otherwise. */
void     ray_heap_reclaim_worker(ray_heap_t* h);
void     ray_heap_push_pending(ray_heap_t* heap);
void     ray_heap_drain_pending(void);
uint8_t  ray_order_for_size(size_t data_size);
/* Explicit reader admission path. Charges include headers exactly once.
 * Direct blocks use exact-size cache matches only; ordinary ray_alloc is unchanged. */
bool ray_alloc_charge(size_t data_size, size_t* charge);
ray_t* ray_alloc_admitted(size_t data_size, size_t limit, size_t* charge);
void     ray_mem_stats(ray_mem_stats_t* out);
/* Test driver: restart this thread's heap peak (peak_bytes) at its current
 * footprint.  Heaps are recycled and merged, so without it a test's
 * peak-bytes would carry whatever ran earlier in the same process. */
void     ray_mem_peak_reset_for_test(void);
bool     ray_mem_trace_begin(void);
void     ray_mem_trace_end(ray_mem_trace_t* out);

/* --query-mem: the most heap one request (a REPL line, an IPC message) may
 * hold above what it started with; 0 = no limit.  begin starts the count,
 * end stops it and returns the live bytes at the allocation that crossed
 * the limit (0 when none did); that allocation requested an interrupt. */
void    ray_query_mem_set_limit(int64_t bytes);
int64_t ray_query_mem_limit(void);
void    ray_query_mem_begin(void);
int64_t ray_query_mem_end(void);
/* suspend stops the count of the request being evaluated, if one is counted,
 * for code that runs inside it and is not part of it (a callback of
 * .ipc.send.cb run by a close); resume gives it back as it was: the bytes,
 * and the crossing if it had crossed the limit. */
typedef struct { bool armed; int64_t live, over; } ray_query_mem_save_t;
void    ray_query_mem_suspend(ray_query_mem_save_t* save);
void    ray_query_mem_resume(const ray_query_mem_save_t* save);

void ray_heap_gc(void);
/* Whether a statement boundary is one for the aging of free blocks
 * (ray_heap_gc's pass 5): the heaps it works on took a block of
 * RAY_HEAP_BIG_ORDER or more since the last boundary that was.  A run of
 * small requests (pings, a few rows inserted, a result fetched) then ages
 * nothing, and a heavy query's scratch is not released before the next
 * heavy query could take it again. */
bool ray_heap_boundary_due(void);
void ray_heap_release_pages(void);

/* ===== Idle decay =====
 *
 * Free blocks keep their pages so the next query reuses them without
 * faulting.  That makes a process hold its peak footprint forever, which
 * costs nothing to the process and everything to whatever shares the
 * machine with it.  The decay gives those pages back once the process has
 * been quiet for longer than a threshold, without a background thread:
 * work stamps a timestamp, maintenance points compare it.
 *
 * ray_heap_note_activity  — stamp; call at the START of a unit of work (a
 *   statement, an IPC request).  A stamp at the end would zero the elapsed
 *   time seen by the boundary check that immediately follows it.
 * ray_heap_decay_due_ms   — ms until a sweep is due, 0 if due now, -1 if
 *   none is pending (nothing to release, or decay disabled).  An event loop
 *   uses it to bound a wait it would otherwise make indefinite.
 * ray_heap_decay          — sweep if due and if the worker pool is
 *   quiescent: release the pages of free blocks and unmap empty spill pools
 *   of the caller's heap and the workers'; returns the number of blocks
 *   released, or -1 if it did nothing.  Safe to call from any maintenance
 *   point.
 * ray_heap_release_now    — the same sweep, due or not, and the
 *   direct-block cache drained: for a caller that knows it has finished
 *   with a peak ((.sys.gc 1)).  Disarms the decay.  Returns the number of
 *   blocks released, as ray_heap_decay, or -1 inside parallel work.
 *
 * The threshold is fixed policy, reachable only through
 * ray_heap_set_decay_ms: negative disables the decay, 0 releases at the
 * next maintenance point after any work. */
void    ray_heap_note_activity(void);
int64_t ray_heap_decay_due_ms(void);
int64_t ray_heap_decay(void);
int64_t ray_heap_release_now(void);
/* At a statement boundary: after a statement that spilled (or one that,
 * right after such a relief, needed its room for large blocks), unmap the
 * empty pools of the heaps that did not spill a pool when that makes room
 * for the next pool under the anon watermark, drain the direct-block cache
 * and release the pages of free blocks — unless the last relief was
 * followed by a spill all the same.  Otherwise, near the watermark, park
 * empty pools.  Empty spill pools are parked too, their files and mappings
 * kept for the next spill but their pages discarded, a dirty one unwritten
 * (where the platform cannot discard them, unmapped instead), and unmapped
 * when the relief acts, from every heap but for a heap's last pool, or at
 * the decay threshold.
 * No-op inside parallel work and without file spill (Windows). */
int64_t ray_heap_relieve(void);

/* Set the threshold directly; negative disables.  The environment is read
 * once on first use, so this exists to let a test drive the policy without
 * re-exec — not as a runtime knob. */
void ray_heap_set_decay_ms(int64_t ms);

/* Whether an empty parked spill pool's pages are discarded at the boundary
 * (true) or the pool is unmapped, as where the platform cannot discard
 * them (false).  Policy; it exists for tests, as ray_heap_set_decay_ms. */
bool ray_heap_set_spill_discard(bool on);   /* returns the setting it replaced */
/* Whether a parked spill pool's pages are discarded here and now: the
 * platform can punch a mapped range, and the setting allows it. */
bool ray_heap_spill_discards(void);
/* How many parked spill pools a boundary has set out to discard so far —
 * each once per use (ray_heap_relieve).  For tests. */
int64_t ray_heap_spill_discard_count(void);
/* Test hook (C tests only): every block ray_alloc hands out is filled with
 * 0xA5 first, so a word a task never wrote reads as garbage rather than as
 * what the block's previous user left there.  Disarmed by ray_test_hooks_off.
 * Compiled only under DEBUG, as the test objects are. */
#ifdef DEBUG
void ray_heap_test_scribble(bool on);
void ray_heap_test_scribble_word(uint64_t w);
/* Direct blocks advised for transparent huge pages so far (the advice
 * taken): a fresh anonymous block over the direct cache's budget, on a
 * memory budget of 48 GB and up, where every NUMA node has the free huge
 * pages for it (Linux).  And the bytes of those still live.  For tests. */
int64_t ray_heap_direct_huge_count(void);
int64_t ray_heap_direct_huge_outstanding(void);
/* ray_raw_transient_bytes calls that found a transient block.  For tests. */
int64_t ray_heap_direct_transient_count(void);
/* The memory budget from which direct blocks take huge pages and an early
 * page release (48 GB; 0 restores it).  For tests. */
void ray_heap_test_direct_huge_min_budget(int64_t bytes);
/* The direct-block cache's budget, in bytes, in place of an eighth of the
 * memory budget (0 restores it).  For tests. */
void ray_heap_test_direct_cache_budget(int64_t bytes);
/* Take transparent huge pages as on (1) or off (0) in the kernel, or ask
 * the kernel again (-1: ray_vm_thp_enabled).  For tests. */
void ray_heap_test_direct_thp(int on);
#endif

/* ray_alloc whose data bytes read as zero, on the calling thread: a block
 * mapped for this call is zero already and is handed out as is, any other
 * is zeroed here.  Any thread may call it (ray_calloc_raw does). */
ray_t* ray_alloc_zeroed(size_t data_size);
/* ray_alloc_zeroed for the engine's query paths (scratch_calloc): a large
 * block that is not fresh is zeroed across the pool when the caller is
 * outside a dispatch.  The pool takes tasks from one dispatcher only, so
 * only the thread that evaluates queries may call it. */
ray_t* ray_alloc_zeroed_query(size_t data_size);

/* --------------------------------------------------------------------------
 * Constants
 * -------------------------------------------------------------------------- */
#define RAY_HEAP_POOL_ORDER  25      /* 32 MB standard pool */
#define RAY_HEAP_MAX_ORDER   38      /* 256 GB max pool */
#define RAY_HEAP_FL_SIZE     (RAY_HEAP_MAX_ORDER + 1)
#define RAY_MAX_POOLS        512

/* --------------------------------------------------------------------------
 * Block size helper
 * -------------------------------------------------------------------------- */
#define BSIZEOF(o)    ((size_t)1 << (o))

/* --------------------------------------------------------------------------
 * Direct large allocation
 *
 * An allocation that would otherwise need a dedicated OVERSIZED buddy pool
 * (order >= RAY_HEAP_POOL_ORDER) is instead mmap'd at its EXACT page-rounded
 * size — no power-of-2 block rounding, no order+1 pool doubling.  Layout:
 * [ray_direct_hdr_t (32B) | ray_t header (32B) | data], page-rounded.  The
 * ray_t is marked with an order ABOVE the max real order, so every buddy path
 * (freelist indexing, coalescing, pool masking, capacity) skips it, and it is
 * freed by a standalone munmap from any thread (address space is
 * process-wide); its bytes live in a single global atomic.
 * -------------------------------------------------------------------------- */
#define RAY_ORDER_DIRECT   (RAY_HEAP_MAX_ORDER + 1)   /* sentinel order */
#define RAY_DIRECT_HDR     32                          /* prefix before ray_t */

typedef struct {
    size_t map_size;      /* total mmap'd bytes */
    int    swap_fd;       /* -1 = anonymous (ray_vm_free); >=0 = file-backed spill */
    int    locked;        /* locked against swap-out (heap_lock) */
    char*  swap_path;     /* spill file to unlink+free on release; NULL if anon */
    uint8_t fresh;        /* mapped for this allocation (its pages read as zero),
                             not taken from the reuse cache */
    uint8_t huge;         /* advised for transparent huge pages (the advice
                             taken: heap_alloc_direct), counted in the bytes
                             outstanding until freed */
    char   _pad1[RAY_DIRECT_HDR - sizeof(size_t) - 2 * sizeof(int) - sizeof(char*) - 2];
} ray_direct_hdr_t;
_Static_assert(sizeof(ray_direct_hdr_t) == RAY_DIRECT_HDR, "direct hdr must be 32B");

static inline bool ray_is_direct(const ray_t* v) {
    return v->order > RAY_HEAP_MAX_ORDER;
}
static inline size_t ray_direct_map_size(const ray_t* v) {
    return ((const ray_direct_hdr_t*)((const char*)v - RAY_DIRECT_HDR))->map_size;
}
/* Usable data bytes (block minus the 32-byte ray_t header).  Handles both
 * buddy blocks and direct blocks, so capacity math is uniform. */
static inline size_t ray_block_data_bytes(const ray_t* v) {
    return ray_is_direct(v)
        ? ray_direct_map_size(v) - RAY_DIRECT_HDR - 32
        : ((size_t)1 << v->order) - 32;
}
/* True if a direct block is backed by a disk spill file (vs anonymous RAM). */
static inline bool ray_direct_file_backed(const ray_t* v) {
    return ((const ray_direct_hdr_t*)((const char*)v - RAY_DIRECT_HDR))->swap_fd >= 0;
}

/* Bytes [0, upto) of ray_alloc_raw block `p` are not read again, and [0,
 * from) of them were reported before.  When `p` is spilled (a direct block
 * over a spill file), the whole pages among them are punched out of the
 * file now: a dirty one is never written back, and the page cache it held
 * is free for what comes next.  They read zero after.  A no-op for every
 * other block, and where the platform cannot punch a mapped range.  True
 * when pages were punched out. */
bool ray_raw_discard(void* p, size_t from, size_t upto);

/* The data capacity of ray_alloc_raw block `p` when ray_free_raw will unmap
 * it at once and its pages may go first — an anonymous direct block over
 * the direct cache's budget, not locked against swap, on a memory budget
 * of 48 GB and up, not advised for huge pages (transparent huge pages off,
 * or too few free on some node when it was mapped) — else 0.
 * Such a block's pages may be released ahead of the free (ray_vm_release,
 * from any thread, in parallel), which leaves the single-threaded munmap
 * nothing to walk. */
size_t ray_raw_transient_bytes(const void* p);

/* Anonymous (RAM-resident, OOM-killable) pool, direct and sys bytes currently
 * committed.  Allocations that would push this past the anon watermark
 * (default: ray_sys_ram_limit — physical RAM, or the container's cgroup
 * memory limit when that is smaller — less a quarter of it, at least 3 GiB
 * and at most half, left to the page cache) are backed by a disk spill file
 * instead — file-backed pages are always reclaimable, so they cannot trigger
 * the OOM killer.  ray_heap_set_anon_watermark overrides the threshold (0
 * restores the default).  It, ray_heap_anon_watermark and
 * ray_heap_anon_peak are public: include/rayforce.h. */
int64_t ray_heap_anon_committed(void);
/* Locking against swap-out (heap_lock in heap.c): the bytes of the heap's
 * mappings locked now; the times the kernel refused a lock, or a release
 * could not lock a range again; and the bytes left unlocked — past the
 * bound, past RLIMIT_MEMLOCK, or refused.  All 0 where nothing is locked
 * (not Linux, RAY_HEAP_MLOCK=0). */
/* Locking on or off (RAY_HEAP_MLOCK=0 sets it off at the first lock); the
 * setter, for tests, returns what it was. */
bool    ray_heap_set_lock(bool on);
int64_t ray_heap_locked_bytes(void);
int64_t ray_heap_lock_failures(void);
int64_t ray_heap_lock_skipped(void);
/* The RAM a query may plan for (sizing gates, cache budgets): the watermark
 * when one was set (-m), else ray_sys_ram_limit().  Unlike the default
 * watermark it does not leave the page-cache room, which decides where new
 * memory goes, not how much a query may hold. */
int64_t ray_heap_mem_budget(void);
/* Committed anonymous bytes the calling thread's heap can reuse without
 * committing more (free blocks in its anonymous pools, the direct-block
 * cache): what a working-set planner adds back to the watermark's room. */
int64_t ray_heap_anon_reusable(void);
/* Give back the empty anonymous memory an allocation of `bytes` would
 * need under the watermark, as a block that large takes it before it
 * spills: the direct cache, this thread's empty anonymous pools, then the
 * parked pool workers' when they are this thread's to work on.  For a
 * planner sizing work the workers allocate for, which cannot take the
 * workers' pools back from inside the dispatch.  Returns whether `bytes`
 * still crosses the watermark. */
bool    ray_heap_make_room(int64_t bytes);
/* Release every block held by the direct-allocation reuse cache back to
 * the kernel (their committed-RAM accounting drops with them).  The cache
 * self-drains under watermark pressure; this is for tests and explicit
 * memory trimming. */
void    ray_heap_direct_cache_drain(void);
/* Unlock what the heap keeps locked but no longer uses: the direct-block
 * cache's blocks (they stay cached).  (.sys.gc) and the idle decay call it;
 * an empty pool is unlocked when it is parked. */
void    ray_heap_unlock_idle(void);

/* --------------------------------------------------------------------------
 * Pool header: first min-block (64B) of each self-aligned pool.
 *
 * Overlaid on bytes 0-15 of the ray_t at pool offset 0.
 * The ray_t at pool offset 0 has rc=1 (prevents coalescing) and
 * order=RAY_ORDER_MIN (correct for buddy math).
 * -------------------------------------------------------------------------- */
typedef struct {
    uint16_t heap_id;     /* owning heap ID (for cross-thread free) */
    uint8_t  pool_order;  /* pool's top order */
    uint8_t  magic;       /* RAY_POOL_HDR_MAGIC: part of the signature ray_pool_hdr_valid reads */
    uint32_t parked_ms;   /* when it was last parked, ms, wrapping (heap_park_empty_pools) */
    void*    vm_base;     /* original mmap base (for ray_vm_free on Windows) */
} ray_pool_hdr_t;
#define RAY_POOL_HDR_MAGIC 0xA5
/* The header block's len: no object has a negative length, so no live
 * block reads as a header, whatever its aux bytes hold. */
#define RAY_POOL_HDR_LEN   ((int64_t)0x9E3779B97F4A7C15ULL)

_Static_assert(sizeof(ray_pool_hdr_t) <= 16,
               "ray_pool_hdr_t must fit in ray_t aux (16 bytes)");

/* --------------------------------------------------------------------------
 * Circular sentinel freelist (Rayforce-style)
 *
 * Each freelist[order] is a sentinel node with prev/next pointers at
 * offsets 0/8 — same layout as ray_t.fl_prev/fl_next. This makes
 * fl_remove() work without knowing which freelist the block belongs to,
 * enabling safe cross-heap buddy coalescing.
 *
 * Empty list: sentinel.prev = sentinel.next = &sentinel.
 * -------------------------------------------------------------------------- */
typedef struct RAY_ALIGN(32) {
    ray_t* fl_prev;   /* offset 0 — same as ray_t.fl_prev */
    ray_t* fl_next;   /* offset 8 — same as ray_t.fl_next */
} ray_fl_head_t;

static inline void fl_init(ray_fl_head_t* h) {
    h->fl_prev = (ray_t*)h;
    h->fl_next = (ray_t*)h;
}

static inline bool fl_empty(const ray_fl_head_t* h) {
    return h->fl_next == (const ray_t*)h;
}

/* Unlink a block from whatever circular list it belongs to.
 * Works across heaps — no head pointer needed. */
static inline void fl_remove(ray_t* blk) {
    blk->fl_prev->fl_next = blk->fl_next;
    blk->fl_next->fl_prev = blk->fl_prev;
}

/* --------------------------------------------------------------------------
 * Pool tracking entry (in ray_heap_t)
 *
 * Pools are normally backed by anonymous mmap.  When anon mmap fails (the
 * OS refuses an N-byte allocation because RAM+swap can't satisfy it), the
 * allocator falls back to a file-backed mmap pointed at a tempfile in the
 * heap's swap directory — this lets fresh allocations exceed RAM, with
 * dirty pages flushed to disk by the kernel.
 *
 *   backed=0:  anonymous mmap (the common case).  swap_fd unused,
 *              swap_path NULL.
 *   backed=1:  file-backed mmap.  swap_fd holds the open fd and
 *              swap_path holds the absolute path; teardown closes the
 *              fd, unlinks the file, and ray_sys_frees the path string.
 * -------------------------------------------------------------------------- */
typedef struct {
    void*    base;         /* pool base address (self-aligned) */
    char*    swap_path;    /* tempfile path when backed=1; NULL otherwise (ray_sys_alloc'd) */
    int      swap_fd;      /* fd when backed=1; -1 otherwise */
    uint8_t  pool_order;   /* pool order for munmap sizing */
    uint8_t  backed;       /* 0 = anon mmap, 1 = file-backed swap */
    uint8_t  parked    : 1;  /* empty, its blocks off the freelists
                              * (heap_park_empty_pools) */
    uint8_t  discarded : 1;  /* parked spill pool whose pages were discarded
                              * since it was last in use
                              * (heap_spill_pools_discard) */
    uint8_t  locked    : 1;  /* locked against swap-out (heap_lock) */
    uint8_t  relock    : 1;  /* unlocked while parked; to be locked again
                              * once in service (heap_relock_pools) */
    uint8_t  adopted   : 1;  /* held a live block of an ended thread's
                              * when this heap's thread adopted it
                              * (ray_heap_init, heap_adopt_record) */
} ray_pool_entry_t;

/* --------------------------------------------------------------------------
 * Pool derivation helpers
 *
 * ray_pool_of: derive pool header from any block pointer.
 *
 * All pools are self-aligned (pool base = multiple of pool_size). Standard
 * pools (32 MB) are derived in O(1) via a single AND mask. Oversized pools
 * (> 32 MB) use a downward walk at 32 MB stride to find the pool header.
 *
 * Pool header validation: order == RAY_ORDER_MIN, mmod == 0, rc == 1.
 * These conditions uniquely identify pool header blocks — cascade/split
 * blocks always have order > RAY_ORDER_MIN.
 * -------------------------------------------------------------------------- */

/* A pool header is the leftmost min-block of a self-aligned pool: it always
 * carries order==RAY_ORDER_MIN, mmod==0 and the sentinel rc==1 (it is never
 * freed, so it never coalesces — see the pool-init at heap.c).  These three
 * together uniquely identify a header: every cascade/split block has
 * order>RAY_ORDER_MIN, and live/free blocks never hold rc==1+order==MIN+mmod==0
 * at a 32 MB boundary.  ray_pool_of MUST gate EVERY header it returns on this
 * signature — pool_order alone is not enough. */
static inline bool ray_is_pool_hdr(ray_t* b) {
    return b->order == RAY_ORDER_MIN && b->mmod == 0 &&
           ray_atomic_load(&b->rc) == 1;
}

/* Whether the min-block at `base` (a 32 MB boundary) is the header of the
 * pool holding address v.  A block at an interior 32 MB boundary of a
 * larger pool — a live min-block of a grown pool (heap_add_pool), or bytes
 * of the one block of an oversized pool — lands at the same boundary, so
 * the block signature (order, mmod, rc) is not enough: the header also
 * has the length RAY_POOL_HDR_LEN (negative: no object's), carries
 * RAY_POOL_HDR_MAGIC, claims a pool order a pool can have, sits at
 * a base aligned to that pool's size (a 64 MB pool starts at a 64 MB
 * boundary: a candidate at the odd 32 MB boundary inside it is rejected),
 * covers v, and names the mapping it came from (vm_base: the base itself
 * on POSIX, at most a pool size below it where the mapping is trimmed to
 * alignment) — a live block's aux bytes there hold a pointer to another
 * object, never one into its own 32 MB.  A candidate that fails is passed
 * over and the walk goes on to the next boundary below. */
static inline bool ray_pool_hdr_valid(ray_t* b, uintptr_t base, uintptr_t v) {
    if (!ray_is_pool_hdr(b) || b->len != RAY_POOL_HDR_LEN) return false;
    const ray_pool_hdr_t* hdr = (const ray_pool_hdr_t*)b;
    uint8_t po = hdr->pool_order;
    if (hdr->magic != RAY_POOL_HDR_MAGIC || po < RAY_HEAP_POOL_ORDER || po > RAY_HEAP_MAX_ORDER)
        return false;
    uintptr_t size = BSIZEOF(po);
    if ((base & (size - 1)) != 0 || v < base || v >= base + size) return false;
    uintptr_t vm = (uintptr_t)hdr->vm_base;
    return vm <= base && base - vm < size;
}

static inline ray_pool_hdr_t* ray_pool_of(ray_t* v) {
    /* Standard pools (32 MB, self-aligned): one AND gives the base.  Larger
     * pools (grown, oversized) need a downward walk, one 32 MB stride at a
     * time: at most 2^k - 1 strides for a pool of 2^k standard sizes. */
    uintptr_t stride = BSIZEOF(RAY_HEAP_POOL_ORDER);  /* 32 MB */
    uintptr_t base = (uintptr_t)v & ~(stride - 1);

    /* Fast path: the pool header sits at this 32 MB boundary (99%+ of
     * calls).  ray_pool_hdr_valid, not the overlaid pool_order byte alone:
     * a block at an interior 32 MB boundary of a larger pool lands here too,
     * and trusting it would resolve the pool to that block — after which
     * heap_coalesce's buddy walk runs past the real mapping and faults at
     * pool_base+0x14 (the rc field). */
    if (RAY_LIKELY(ray_pool_hdr_valid((ray_t*)base, base, (uintptr_t)v)))
        return (ray_pool_hdr_t*)base;

    /* A larger pool: the header is one or more 32 MB strides below v. */
    for (;;) {
        if (base < stride) break;
        base -= stride;
        if (ray_pool_hdr_valid((ray_t*)base, base, (uintptr_t)v))
            return (ray_pool_hdr_t*)base;
    }

    /* No signature-valid header covers v.  Pool headers are always at a
     * 32 MB boundary, so the walk above sees every candidate; reaching here
     * means v is not inside any live pool.  Returning a pool_order-only
     * guess (the old fallback) reintroduces the very mis-resolution this
     * function now guards against — report NULL instead and let callers
     * (heap_flush_foreign etc.) drop the block. */
    return NULL;
}

/* --------------------------------------------------------------------------
 * Buddy derivation: uses self-aligned pool base
 * -------------------------------------------------------------------------- */
static inline ray_t* ray_buddy_of(ray_t* v, uint8_t order, uintptr_t pool_base) {
    return (ray_t*)(pool_base + (((uintptr_t)v - pool_base) ^ BSIZEOF(order)));
}

/* --------------------------------------------------------------------------
 * Slab cache for small blocks (orders 6-16, i.e., 64B-64KB)
 * -------------------------------------------------------------------------- */
typedef struct {
    uint32_t count;
    ray_t*    stack[RAY_SLAB_CACHE_SIZE];
} ray_slab_t;

#define RAY_SLAB_MIN       RAY_ORDER_MIN
#define RAY_SLAB_MAX       (RAY_ORDER_MIN + RAY_SLAB_ORDERS - 1)
#define IS_SLAB_ORDER(o)  ((o) >= RAY_SLAB_MIN && (o) <= RAY_SLAB_MAX)
#define SLAB_INDEX(o)     ((o) - RAY_SLAB_MIN)

/* --------------------------------------------------------------------------
 * Per-thread heap
 * -------------------------------------------------------------------------- */
/* Blocks from 1 MB: what a statement takes that makes it one for the
 * aging of free blocks (ray_heap_boundary_due); a parse, a small result
 * and a message buffer take less (a request of one small expression takes
 * blocks of 64 KB). */
#define RAY_HEAP_BIG_ORDER 20
typedef struct ray_heap {
    uint64_t        avail;                       /* bitmask: bit N set = freelist[N] non-empty */
    uint16_t        id;                          /* heap identity (for cross-thread free) */
    /* Blocks of THIS heap freed by another thread, waiting to be taken back.
     * A cross-thread free pushes onto the OWNER's list (CAS), and the owner
     * drains it with one atomic_exchange on its allocation slow path — so a
     * block always returns to the heap that has to reuse it, with no
     * collector in the loop.  Atomic because any thread may push while the
     * owner drains. */
    /* Remote CAS target: every cross-thread free of a block this heap owns
     * writes it.  On its own line so those writes do not bounce the line
     * carrying `avail` and the slab heads, which the owner touches on every
     * allocation. */
    _Alignas(64) _Atomic(ray_t*) foreign;
    ray_slab_t       slabs[RAY_SLAB_ORDERS];       /* small-block slab caches */
    uint32_t        slab_cap[RAY_SLAB_ORDERS];   /* runtime push cap per slab order (byte-budgeted) */
    ray_fl_head_t    freelist[RAY_HEAP_FL_SIZE];   /* circular sentinel per order */
    ray_mem_stats_t  stats;
    uint32_t        pool_count;                  /* number of tracked pools */
    uint32_t        last_pool_idx;               /* MRU pool index for warm-first ray_free */
    uint32_t        parked;                      /* pools parked among them */
    uint32_t        spilled;                     /* a pool spilled since a boundary looked */
    uint64_t        big_allocs;                  /* blocks of RAY_HEAP_BIG_ORDER or more taken (owner-written) */
    ray_pool_entry_t pools[RAY_MAX_POOLS];         /* pool tracking for destroy/merge */
    struct ray_heap* pending_next;                /* link for pending-merge LIFO queue */
    struct ray_heap* idle_next;                   /* link for the abandoned-heap LIFO */
    /* The blocks an ended thread left live in this heap when its thread
     * adopted it, by address, ascending (ray_sys_alloc'd; NULL when there
     * were none).  Read only by ray_heap_destroy, which keeps them (#2114),
     * and released by it or by ray_heap_abandon. */
    uintptr_t*      adopt_live;
    uint64_t        adopt_n;
    char            swap_path[256];              /* dir for file-backed pool fallback (RAY_HEAP_SWAP env, default "./") */
} ray_heap_t;

/* --------------------------------------------------------------------------
 * Bitmap-based heap ID allocator (atomic CAS, reusable IDs)
 * -------------------------------------------------------------------------- */
#define RAY_HEAP_ID_WORDS  16   /* 16 * 64 = 1024 IDs (matches registry size) */
#define RAY_HEAP_ID_BITS   (RAY_HEAP_ID_WORDS * 64)

/* Global pending-merge queue head (lock-free LIFO) */
extern _Atomic(ray_heap_t*) ray_heap_pending_merge;

/* --------------------------------------------------------------------------
 * Pool-list scan: find which pool a block belongs to without reading the
 * remote pool header (avoids cold cache line 32MB away on hot path).
 * Returns pool index in h->pools[], or -1 if block is foreign.
 * -------------------------------------------------------------------------- */
static inline int heap_find_pool(const ray_heap_t* h, const void* ptr) {
    uintptr_t addr = (uintptr_t)ptr;
    for (uint32_t i = 0; i < h->pool_count; i++) {
        uintptr_t pb = (uintptr_t)h->pools[i].base;
        if (addr >= pb && addr < pb + BSIZEOF(h->pools[i].pool_order))
            return (int)i;
    }
    return -1;
}

/* --------------------------------------------------------------------------
 * Thread-local state
 * -------------------------------------------------------------------------- */
extern RAY_TLS ray_heap_t*     ray_tl_heap;
/* Sets ray_tl_heap and the heap the free path reads with it (NULL: none). */
void ray_heap_set_tl(ray_heap_t* h);

/* --------------------------------------------------------------------------
 * Global heap registry: look up any heap by ID so foreign blocks can be
 * returned to their owning heap instead of accumulating on the freeing heap.
 * -------------------------------------------------------------------------- */
#define RAY_HEAP_REGISTRY_SIZE 1024
extern ray_heap_t* ray_heap_registry[RAY_HEAP_REGISTRY_SIZE];

/* --------------------------------------------------------------------------
 * Scratch arena: bump-allocator backed by buddy-allocated pages.
 * O(1) push (pointer bump), O(n_backing) reset (free all backing blocks).
 * -------------------------------------------------------------------------- */
#define RAY_ARENA_MAX_BACKING  64
#define RAY_ARENA_BLOCK_ORDER  16   /* 64 KB backing blocks */

typedef struct {
    ray_t*   backing[RAY_ARENA_MAX_BACKING];
    int     n_backing;
    char*   ptr;
    char*   end;
} ray_scratch_arena_t;

static inline void ray_scratch_arena_init(ray_scratch_arena_t* a) {
    a->n_backing = 0;
    a->ptr = NULL;
    a->end = NULL;
}

/* Retain all child/owned refs inside a compound block (STR/LIST/TABLE/etc.).
 * Used by ray_block_copy and ray_alloc_copy after shallow-copying a block.
 *
 * Returns true on success, false if a deep-clone of a uniquely-owned
 * resource (e.g. an HNSW index) failed.  On failure, any owned state that
 * was memcpy'd into the copy has been neutralized (attr flags cleared,
 * pointers zeroed) so the caller may safely ray_free(v) without leaks or
 * double-frees. */
bool ray_retain_owned_refs(ray_t* v);

void* ray_scratch_arena_push(ray_scratch_arena_t* a, size_t nbytes);
void  ray_scratch_arena_reset(ray_scratch_arena_t* a);

#endif /* RAY_HEAP_H */
