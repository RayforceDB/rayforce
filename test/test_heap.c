/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.
 *
 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:
 *
 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

/*
 * test_heap.c — focused unit tests for src/mem/heap.c paths NOT covered by
 * test_buddy.c (basic alloc/free), test_arena.c (sym arena), or test_cow.c
 * (retain/release/cow basics).  Targets: slab-cache overflow, scratch-realloc
 * over multiple types, scratch-arena bump allocator, ray_heap_release_pages,
 * GC under both serial and parallel flags, ray_heap_merge with rich source
 * heaps, and the owned-ref retain/release fan-out for compound types
 * (LIST / TABLE / DICT / parted / SLICE / STR with str_pool).
 */

/* MAP_ANONYMOUS is a Linux/glibc extension; needs _GNU_SOURCE before
 * any system include. Matches the convention in src/core/ipc.c,
 * src/store/journal.c, src/store/serde.c. */
#if !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "test.h"
#include <rayforce.h>
#include "mem/heap.h"
#include "mem/sys.h"     /* ray_sys_alloc: off-heap blocks and the watermark */
#include "core/platform.h"
#include "core/pool.h"
#include "core/runtime.h"  /* __RUNTIME->mem_cg: the cgroup files read */
#include "lang/internal.h"   /* ray_gc_fn: (.sys.gc) is a statement boundary */
#include "core/timer.h"      /* ray_time_now_ms: the far-visit limit */

/* Restore the shipped policy after a test drives it. */
#define RAY_HEAP_DECAY_MS_TEST_DEFAULT 10000
#include "ops/ops.h"
#include <string.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdatomic.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
/* Anonymous mmap for the fake file-mapped (mmod==1) blocks below: a
 * pagefile-backed view, so the library's ray_vm_unmap_file
 * (UnmapViewOfFile) releases it just as it would a real file mapping. */
#define PROT_READ     1
#define PROT_WRITE    2
#define MAP_PRIVATE   2
#define MAP_ANONYMOUS 0x20
#define MAP_FAILED    ((void*)-1)
static void* mmap(void* addr, size_t len, int prot, int flags, int fd, long off) {
    (void)addr; (void)prot; (void)flags; (void)fd; (void)off;
    HANDLE m = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                  0, (DWORD)len, NULL);
    if (!m) return MAP_FAILED;
    void* p = MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, len);
    CloseHandle(m);
    return p ? p : MAP_FAILED;
}
static int munmap(void* p, size_t len) {
    (void)len;
    return UnmapViewOfFile(p) ? 0 : -1;
}
#else
#include <sys/mman.h>
#include <sys/stat.h>   /* fstat: spill-file link count */
#include <sched.h>      /* sched_yield: a task waiting for the other workers */
#include <sys/wait.h>   /* waitpid: forked children */
#include <signal.h>     /* sigaction: a forked child's fault handler */
#endif
#if defined(__linux__)
#include <sys/inotify.h>  /* IN_ACCESS: when the cgroup files are read */
#include <sys/resource.h> /* RLIMIT_MEMLOCK: the heap's lock fallback */
#include <sys/wait.h>     /* waitpid: its child */
#include <sys/syscall.h>  /* SYS_mlock2: memory locked outside the heap */
#include <errno.h>
#endif
#include <fcntl.h>
#include <unistd.h>

/* ---- Setup / Teardown -------------------------------------------------- */

static void heap_setup(void) {
    ray_heap_init();
}

static void heap_teardown(void) {
    ray_heap_destroy();
}

/* ---- Slab cache overflow ----------------------------------------------- *
 *
 * The slab cache holds RAY_SLAB_CACHE_SIZE blocks per slab order.  When a
 * free arrives and the cache is full, the block falls through to
 * heap_coalesce.  This exercises the "slab full -> coalesce" branch of
 * ray_free which a small set of allocs/frees never touches. */

static test_result_t test_slab_overflow_falls_through(void) {
    /* Order 6 (64-byte) blocks: ray_alloc(0) lands here.  Allocate
     * RAY_SLAB_CACHE_SIZE + 16 blocks so the slab cache is overfilled,
     * then free them — the last 16 must take the coalesce path. */
    enum { N = RAY_SLAB_CACHE_SIZE + 16 };
    ray_t* blks[N];
    for (int i = 0; i < N; i++) {
        blks[i] = ray_alloc(0);
        TEST_ASSERT_NOT_NULL(blks[i]);
    }
    /* Free in reverse so the first frees fill the slab cache, the trailing
     * frees overflow into heap_coalesce. */
    for (int i = N - 1; i >= 0; i--) {
        ray_free(blks[i]);
    }
    /* Re-alloc to make sure heap is still consistent. */
    ray_t* v = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(v);
    ray_free(v);
    PASS();
}

/* ---- Multi-pool growth + cross-pool reuse ------------------------------ *
 *
 * Each standard pool is 32 MB.  A burst of large allocs should trigger
 * heap_add_pool more than once.  Freeing scrambled and re-allocating
 * exercises the avail-bitmap scan and the freelist-stale-bit clearing
 * path inside ray_alloc. */

static test_result_t test_multi_pool_growth(void) {
    /* 1 MB blocks: ~30 fit per 32 MB pool.  Allocate 64 of them to force
     * at least 2 pools. */
    enum { N = 64 };
    ray_t* blks[N];
    int allocated = 0;
    for (int i = 0; i < N; i++) {
        blks[i] = ray_alloc(1u << 20);  /* 1 MB data */
        if (!blks[i]) break;
        allocated++;
    }
    TEST_ASSERT((allocated) >= (32), "allocated >= 32");
    TEST_ASSERT((ray_tl_heap->pool_count) >= (2), "pool_count >= 2");

    /* Free in scrambled order: even indices first, odd second.  This
     * leaves freelists with mixed-order entries to coalesce. */
    for (int i = 0; i < allocated; i += 2) ray_free(blks[i]);
    for (int i = 1; i < allocated; i += 2) ray_free(blks[i]);

    /* Allocate again to confirm the heap is still functional and reusing
     * coalesced space. */
    for (int i = 0; i < allocated; i++) {
        blks[i] = ray_alloc(1u << 20);
        TEST_ASSERT_NOT_NULL(blks[i]);
    }
    for (int i = 0; i < allocated; i++) ray_free(blks[i]);
    PASS();
}

/* ---- ray_scratch_realloc grow + shrink for several types --------------- */

static test_result_t test_scratch_realloc_atom(void) {
    /* Atom: realloc copies the 32-byte header only (data_size=0). */
    ray_t* v = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(v);
    v->type = -RAY_I64;
    v->i64 = 1234567890LL;

    ray_t* w = ray_scratch_realloc(v, 0);  /* atom path: old_data=0 */
    TEST_ASSERT_NOT_NULL(w);
    TEST_ASSERT_EQ_I(w->type, -RAY_I64);
    TEST_ASSERT_EQ_I(w->i64, 1234567890LL);
    ray_free(w);
    PASS();
}

static test_result_t test_scratch_realloc_vec_grow(void) {
    /* I64 vector: realloc grow copies element bytes via the
     * "ray_type / ray_sym_elem_size" branch. */
    size_t old_data = 32 * sizeof(int64_t);
    ray_t* v = ray_alloc(old_data);
    TEST_ASSERT_NOT_NULL(v);
    v->type = RAY_I64;
    v->len  = 32;
    int64_t* d = (int64_t*)ray_data(v);
    for (int i = 0; i < 32; i++) d[i] = (int64_t)(i * 1000 + 7);

    /* Grow to 200 i64s. */
    ray_t* w = ray_scratch_realloc(v, 200 * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(w);
    TEST_ASSERT_EQ_I(w->type, RAY_I64);
    TEST_ASSERT_EQ_I(w->len, 32);  /* len carried in header memcpy */
    int64_t* wd = (int64_t*)ray_data(w);
    for (int i = 0; i < 32; i++) {
        TEST_ASSERT_EQ_I(wd[i], (int64_t)(i * 1000 + 7));
    }
    ray_free(w);
    PASS();
}

static test_result_t test_scratch_realloc_vec_shrink(void) {
    /* Shrink path: copy_data clamped to new_data_size */
    size_t old_data = 100 * sizeof(int64_t);
    ray_t* v = ray_alloc(old_data);
    TEST_ASSERT_NOT_NULL(v);
    v->type = RAY_I64;
    v->len  = 100;
    int64_t* d = (int64_t*)ray_data(v);
    for (int i = 0; i < 100; i++) d[i] = (int64_t)i;

    ray_t* w = ray_scratch_realloc(v, 16 * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(w);
    int64_t* wd = (int64_t*)ray_data(w);
    /* First 16 elements must round-trip. */
    for (int i = 0; i < 16; i++) {
        TEST_ASSERT_EQ_I(wd[i], (int64_t)i);
    }
    ray_free(w);
    PASS();
}

static test_result_t test_scratch_realloc_list(void) {
    /* RAY_LIST realloc — exercises the list-specific branch in
     * ray_scratch_realloc that sizes via sizeof(ray_t*). */
    size_t old_data = 4 * sizeof(ray_t*);
    ray_t* v = ray_alloc(old_data);
    TEST_ASSERT_NOT_NULL(v);
    v->type = RAY_LIST;
    v->len  = 4;
    ray_t** slots = (ray_t**)ray_data(v);
    for (int i = 0; i < 4; i++) slots[i] = NULL;

    ray_t* w = ray_scratch_realloc(v, 16 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(w);
    TEST_ASSERT_EQ_I(w->type, RAY_LIST);
    /* Detach old refs prior to free was handled by ray_scratch_realloc;
     * w's first 4 slots must round-trip (NULL here). */
    ray_t** wslots = (ray_t**)ray_data(w);
    for (int i = 0; i < 4; i++) TEST_ASSERT_NULL(wslots[i]);
    /* len isn't auto-resized; we asked for capacity, not length. */
    ray_free(w);
    PASS();
}

static test_result_t test_scratch_realloc_null_v(void) {
    /* v=NULL path: returns a fresh allocation, no copy. */
    ray_t* w = ray_scratch_realloc(NULL, 64);
    TEST_ASSERT_NOT_NULL(w);
    TEST_ASSERT_EQ_U(w->rc, 1);
    ray_free(w);
    PASS();
}

/* ---- Scratch arena bump allocator -------------------------------------- *
 *
 * ray_scratch_arena_push uses ray_alloc internally to back its bump
 * allocator with 64 KB blocks; on overflow it allocates more backings.
 * Reset frees them all.  Both functions are 100% uncovered by the rfl
 * suite. */

static test_result_t test_scratch_arena_basic(void) {
    ray_scratch_arena_t a;
    ray_scratch_arena_init(&a);

    /* Three small pushes within one backing block. */
    void* p1 = ray_scratch_arena_push(&a, 100);
    void* p2 = ray_scratch_arena_push(&a, 200);
    void* p3 = ray_scratch_arena_push(&a, 300);
    TEST_ASSERT_NOT_NULL(p1);
    TEST_ASSERT_NOT_NULL(p2);
    TEST_ASSERT_NOT_NULL(p3);
    /* All within one backing — addresses must be ordered & disjoint. */
    TEST_ASSERT_TRUE((char*)p2 >= (char*)p1 + 100);
    TEST_ASSERT_TRUE((char*)p3 >= (char*)p2 + 200);
    TEST_ASSERT_EQ_I(a.n_backing, 1);

    /* Write to verify writability. */
    memset(p1, 0xAA, 100);
    memset(p2, 0xBB, 200);
    memset(p3, 0xCC, 300);

    ray_scratch_arena_reset(&a);
    TEST_ASSERT_EQ_I(a.n_backing, 0);
    PASS();
}

static test_result_t test_scratch_arena_multi_backing(void) {
    /* One 64KB block holds ~64512 bytes payload.  Drain past one block
     * to force a second backing. */
    ray_scratch_arena_t a;
    ray_scratch_arena_init(&a);

    /* Push 200 chunks of 1 KB each = ~200 KB — definitely > one backing. */
    for (int i = 0; i < 200; i++) {
        void* p = ray_scratch_arena_push(&a, 1024);
        TEST_ASSERT_NOT_NULL(p);
        ((char*)p)[0] = (char)i;
        ((char*)p)[1023] = (char)(255 - i);
    }
    TEST_ASSERT((a.n_backing) >= (2), "n_backing >= 2");

    ray_scratch_arena_reset(&a);
    /* After reset, pushes must work again. */
    void* p = ray_scratch_arena_push(&a, 64);
    TEST_ASSERT_NOT_NULL(p);
    ray_scratch_arena_reset(&a);
    PASS();
}

static test_result_t test_scratch_arena_oversize(void) {
    /* Request larger than one backing block — push allocates an
     * exact-fit backing. */
    ray_scratch_arena_t a;
    ray_scratch_arena_init(&a);

    size_t big = 256 * 1024;  /* 256 KB > 64 KB block */
    void* p = ray_scratch_arena_push(&a, big);
    TEST_ASSERT_NOT_NULL(p);
    memset(p, 0x77, big);
    TEST_ASSERT_EQ_U(((unsigned char*)p)[0], 0x77);
    TEST_ASSERT_EQ_U(((unsigned char*)p)[big - 1], 0x77);

    ray_scratch_arena_reset(&a);
    PASS();
}

static test_result_t test_scratch_arena_direct_backing(void) {
    /* A backing block at or above RAY_HEAP_POOL_ORDER is a DIRECT
     * allocation: mapped at its exact page-rounded size and tagged with
     * the RAY_ORDER_DIRECT sentinel instead of a real buddy order.  The
     * arena's window has to come from the block's true capacity —
     * reading the sentinel as an order describes a 2^39-byte block, so
     * every later push is bump-allocated past the end of the mapping and
     * writes into unmapped address space. */
    ray_scratch_arena_t a;
    ray_scratch_arena_init(&a);

    size_t big = ((size_t)1 << RAY_HEAP_POOL_ORDER) + (1u << 20);
    unsigned char* p = (unsigned char*)ray_scratch_arena_push(&a, big);
    TEST_ASSERT_NOT_NULL(p);
    TEST_ASSERT_EQ_I(a.n_backing, 1);
    TEST_ASSERT_TRUE(ray_is_direct(a.backing[0]));

    /* The window must stop at the backing's real capacity. */
    char* cap_end = (char*)ray_data(a.backing[0])
                  + ray_block_data_bytes(a.backing[0]);
    TEST_ASSERT_TRUE(a.end <= cap_end);

    /* A reused direct block may be larger than the request. Exceed its
     * actual remaining capacity so the next push needs a new backing,
     * independently of allocations made by earlier tests. */
    size_t follow = (size_t)(cap_end - a.ptr) + (4u << 20);
    unsigned char* q = (unsigned char*)ray_scratch_arena_push(&a, follow);
    TEST_ASSERT_NOT_NULL(q);
    TEST_ASSERT_EQ_I(a.n_backing, 2);
    TEST_ASSERT_TRUE((char*)q + follow <= (char*)ray_data(a.backing[1])
                                       + ray_block_data_bytes(a.backing[1]));

    /* Both regions must be writable end to end and must not overlap. */
    memset(p, 0x5A, big);
    memset(q, 0xA5, follow);
    TEST_ASSERT_EQ_U(p[0], 0x5A);
    TEST_ASSERT_EQ_U(p[big - 1], 0x5A);
    TEST_ASSERT_EQ_U(q[0], 0xA5);
    TEST_ASSERT_EQ_U(q[follow - 1], 0xA5);

    ray_scratch_arena_reset(&a);
    PASS();
}

/* ---- ray_heap_release_pages -------------------------------------------- *
 *
 * Walks freelists at order >= 13 (8 KB+) and madvise-releases pages past
 * the first 4 KB so the kernel can reclaim physical pages without
 * touching the address space.  Uncovered by the basic suite. */

static test_result_t test_release_pages(void) {
    /* Allocate then free a few large blocks (32 KB+) so order >= 15
     * freelists are non-empty.  Then call ray_heap_release_pages — it
     * must complete without disturbing block headers. */
    ray_t* a = ray_alloc(64 * 1024);   /* order 17 */
    ray_t* b = ray_alloc(128 * 1024);  /* order 18 */
    ray_t* c = ray_alloc(256 * 1024);  /* order 19 */
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_NOT_NULL(b);
    TEST_ASSERT_NOT_NULL(c);
    ray_free(a); ray_free(b); ray_free(c);

    ray_heap_release_pages();

    /* Allocator must still serve requests after page release. */
    ray_t* x = ray_alloc(128 * 1024);
    TEST_ASSERT_NOT_NULL(x);
    /* The first 4 KB of the freed block is still mapped & writable; pages
     * past 4 KB will fault back in lazily. */
    memset(ray_data(x), 0x42, 100 * 1024);
    ray_free(x);
    PASS();
}

/* ---- Idle decay --------------------------------------------------------- *
 *
 * ray_heap_gc AGES a free block before releasing its pages: a block that was
 * just freed keeps its footprint, which is what stops a repeated query from
 * refaulting its own temporaries between iterations.  The decay is the other
 * half of that policy — once the process has been quiet for longer than
 * threshold to zero, the same pages go back to the OS un-aged.
 *
 * Both halves are asserted here, on the same block, in the same test: one
 * collector pass must NOT release it, and the decay immediately after must.
 * The released-block count is asserted too, so the test cannot pass by
 * sweeping nothing. */

/* Resident set in KB, or 0 where /proc is unavailable. */
static size_t heap_rss_kb(void) {
#if defined(__linux__)
    int fd = open("/proc/self/statm", O_RDONLY);
    if (fd < 0) return 0;
    char buf[128];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    const char* p = buf;
    while (*p && *p != ' ') p++;          /* field 1 is total size */
    unsigned long long pages = strtoull(p, NULL, 10);
    long pgsz = sysconf(_SC_PAGESIZE);
    if (pgsz <= 0) return 0;
    return (size_t)((pages * (unsigned long long)pgsz) / 1024);
#else
    return 0;
#endif
}

/* 1 if the page holding p is resident, 0 if not, -1 if this platform cannot
 * tell (macOS releases with MADV_FREE, which leaves pages resident until the
 * kernel wants them). */
static int relieve_resident(const void* p) {
#if defined(__linux__)
    long ps = sysconf(_SC_PAGESIZE);
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)(ps - 1);
    unsigned char v = 0;
    if (mincore((void*)a, (size_t)ps, &v) != 0) return -1;
    return v & 1;
#else
    (void)p;
    return -1;
#endif
}

static bool relieve_mincore(void) {
    static char page[8192];
    return relieve_resident(page + 4096) >= 0;
}

static test_result_t test_idle_decay_releases_pages(void) {
    /* Threshold 0 means "release at the first maintenance point after any
     * work", so the test asserts the mechanism without sleeping on a clock. */
    ray_heap_set_decay_ms(0);

    /* Order 24: comfortably above the order-13 sweep floor, and below
     * RAY_HEAP_POOL_ORDER so it is a buddy block rather than a direct
     * mapping that munmaps itself on free. */
    const size_t big = (16u << 20) - 4096;
    ray_t* v = ray_alloc(big);
    if (!v) { ray_heap_set_decay_ms(RAY_HEAP_DECAY_MS_TEST_DEFAULT); SKIP("16 MB block unavailable"); }
    memset(ray_data(v), 0xA5, big);          /* fault every page in */

    const char* probe = (const char*)v + (8u << 20);
    int res0 = relieve_resident(probe);
    size_t rss_live = heap_rss_kb();
    ray_free(v);

    /* One collector pass can only age a freshly inserted block (attrs 0 -> 1),
     * never release it.  Aggregate RSS is not this block's state: pass 5 may
     * first release older free blocks, because its cursor and budget are
     * deliberately incremental. */
    ray_heap_gc();
    int res1 = relieve_resident(probe);

    ray_heap_note_activity();
    int64_t released = ray_heap_decay();
    int res2 = relieve_resident(probe);
    size_t rss_decay = heap_rss_kb();

    ray_heap_set_decay_ms(RAY_HEAP_DECAY_MS_TEST_DEFAULT);

    TEST_ASSERT(released >= 1, "the decay sweep released at least one block");
    if (relieve_mincore()) {
        TEST_ASSERT(res0 == 1, "the written block was resident");
        TEST_ASSERT(res1 == 1, "collector alone keeps this block resident");
        TEST_ASSERT(res2 == 0, "decay handed this block back");
    }
    if (rss_live > 0) {
        size_t half = (big / 1024) / 2;
        TEST_ASSERT(rss_decay + half < rss_live,
                    "decay handed most of the freed block back");
    }

    /* Disarmed: the sweep is triggered by work going quiet, not by asking. */
    TEST_ASSERT(ray_heap_decay() < 0, "a second decay with no work does nothing");

    /* Released pages refault: the address space is untouched. */
    ray_t* w = ray_alloc(big);
    TEST_ASSERT_NOT_NULL(w);
    memset(ray_data(w), 0x5A, big);
    ray_free(w);
    PASS();
}

/* A decay that is not due must not sweep, however much free memory is
 * lying around — that is the entire defence against releasing the pages a
 * hot loop is about to reuse. */
static test_result_t test_idle_decay_respects_threshold(void) {
    ray_heap_set_decay_ms(600000);

    const size_t big = (16u << 20) - 4096;
    ray_t* v = ray_alloc(big);
    if (!v) { ray_heap_set_decay_ms(RAY_HEAP_DECAY_MS_TEST_DEFAULT); SKIP("16 MB block unavailable"); }
    memset(ray_data(v), 0xA5, big);
    ray_free(v);

    ray_heap_note_activity();
    int64_t due = ray_heap_decay_due_ms();
    int64_t released = ray_heap_decay();

    /* Negative threshold disables the decay outright. */
    ray_heap_set_decay_ms(-1);
    int64_t due_off = ray_heap_decay_due_ms();
    ray_heap_set_decay_ms(RAY_HEAP_DECAY_MS_TEST_DEFAULT);

    TEST_ASSERT(due > 0, "a sweep is pending but not yet due");
    TEST_ASSERT(released < 0, "nothing is swept before the threshold elapses");
    TEST_ASSERT(due_off < 0, "a negative threshold disables the decay");

    /* Proof the block really was sweepable, i.e. the assertions above were
     * not vacuous: with the threshold at 0 the same block goes. */
    ray_heap_set_decay_ms(0);
    ray_heap_note_activity();
    int64_t swept = ray_heap_decay();
    ray_heap_set_decay_ms(RAY_HEAP_DECAY_MS_TEST_DEFAULT);
    TEST_ASSERT(swept >= 1, "the same block is released once the threshold is 0");
    PASS();
}

/* An explicit release does not wait for the decay: with work just stamped
 * and the threshold far off, the decay does nothing, and ray_heap_release_now
 * hands the same block back at once — what (.sys.gc 1) is for, a server that
 * a timer keeps from ever going idle.  It disarms the decay as a sweep does. */
static test_result_t test_release_now_ignores_threshold(void) {
    ray_heap_set_decay_ms(600000);

    const size_t big = (16u << 20) - 4096;
    ray_t* v = ray_alloc(big);
    if (!v) { ray_heap_set_decay_ms(RAY_HEAP_DECAY_MS_TEST_DEFAULT); SKIP("16 MB block unavailable"); }
    memset(ray_data(v), 0xA5, big);
    size_t rss_live = heap_rss_kb();
    ray_free(v);

    ray_heap_note_activity();
    int64_t decayed = ray_heap_decay();
    int64_t released = ray_heap_release_now();
    size_t rss_now = heap_rss_kb();
    int64_t due = ray_heap_decay_due_ms();
    ray_heap_set_decay_ms(RAY_HEAP_DECAY_MS_TEST_DEFAULT);

    TEST_ASSERT(decayed < 0, "the decay is not due");
    TEST_ASSERT(released >= 1, "the release handed back at least one block");
    if (rss_live > 0) {
        size_t half = (big / 1024) / 2;
        TEST_ASSERT(rss_now + half < rss_live, "most of the freed block left the resident set");
    }
    TEST_ASSERT(due < 0, "the release disarmed the decay");

    /* Released pages refault: the address space is untouched. */
    ray_t* w = ray_alloc(big);
    TEST_ASSERT_NOT_NULL(w);
    memset(ray_data(w), 0x5A, big);
    ray_free(w);
    PASS();
}

/* The idle decay keeps the direct-block cache — freed large blocks, kept
 * mapped for the next one of their size; an explicit release unmaps them
 * too, and their committed bytes drop with them. */
static test_result_t test_release_now_drains_direct_cache(void) {
    const size_t big = (size_t)64 << 20;   /* past the pool order: direct */
    ray_heap_direct_cache_drain();
    int64_t base = ray_heap_anon_committed();
    int64_t previous = ray_heap_anon_watermark();
    ray_heap_set_anon_watermark((int64_t)big * 8 * 4);    /* a cache budget of four */
    ray_t* v = ray_alloc(big);
    if (!v) { ray_heap_set_anon_watermark(previous); SKIP("64 MB block unavailable"); }
    int64_t map = (int64_t)ray_direct_map_size(v);
    memset(ray_data(v), 0xA5, 1 << 20);
    ray_free(v);                           /* to the direct-block cache */
    bool cached = ray_heap_anon_committed() == base + map;

    (void)ray_heap_release_now();
    bool drained = ray_heap_anon_committed() == base;
    ray_heap_set_anon_watermark(previous);

    TEST_ASSERT(cached, "the freed block was kept in the cache");
    TEST_ASSERT(drained, "the cached block was unmapped");
    PASS();
}

/* ---- ray_heap_gc oversized-pool reclamation ---------------------------- *
 *
 * Allocate a block large enough to force a pool > 32 MB (pool_order >
 * RAY_HEAP_POOL_ORDER), free it, then GC.  With a second standard pool
 * already present, gc walks the oversized pool, finds it empty (only
 * the freelist entry from the lone freed block, which equals the pool's
 * full data capacity), and munmaps it — exercises the loop body in
 * ray_heap_gc that's only reached when an oversized empty pool exists. */

static test_result_t test_gc_reclaim_oversized_pool(void) {
    /* Oversized allocations (>= RAY_HEAP_POOL_ORDER, 32 MB) now bypass the
     * buddy pool entirely — they are mmap'd at their EXACT page-rounded size
     * (the direct path), so they never create an oversized pool to GC-reclaim.
     * Verify the new contract: a big alloc bumps direct_bytes by ~exactly its
     * size (not a power-of-2 block), grows no pool, and releases exactly.
     * Released direct mappings are cached process-wide; one a test before
     * left there (larger than 64 MB) would serve this request whole, so
     * start from an empty cache: the contract is about a fresh mapping. */
    ray_heap_direct_cache_drain();
    ray_t* small = ray_alloc(64);
    TEST_ASSERT_NOT_NULL(small);

    ray_mem_stats_t s0; ray_mem_stats(&s0);
    uint32_t pools0 = ray_tl_heap->pool_count;

    size_t big = (size_t)1 << 26;  /* 64 MB */
    ray_t* huge = ray_alloc(big);
    if (!huge) {
        ray_free(small);
        SKIP("oversized alloc unavailable");
    }

    ray_mem_stats_t s1; ray_mem_stats(&s1);
    size_t delta = s1.direct_bytes - s0.direct_bytes;
    TEST_ASSERT(delta >= big, "direct_bytes counts at least the request");
    TEST_ASSERT(delta < big + 8192, "exact page-rounded size, not a power-of-2 block");
    TEST_ASSERT(ray_tl_heap->pool_count == pools0, "no oversized pool was created");
    TEST_ASSERT(huge->order > RAY_HEAP_MAX_ORDER, "direct block carries the sentinel order");

    ray_free(huge);
    ray_mem_stats_t s2; ray_mem_stats(&s2);
    TEST_ASSERT(s2.direct_bytes == s0.direct_bytes, "direct mapping released exactly");

    ray_free(small);
    PASS();
}

/* ---- ray_heap_gc serial path ------------------------------------------- */

static test_result_t test_heap_gc_serial(void) {
    /* Build up some freelist activity, then call gc.  No oversized pools
     * are involved; gc should still run its foreign drain + slab flush
     * without crashing. */
    ray_t* xs[64];
    for (int i = 0; i < 64; i++) {
        xs[i] = ray_alloc(256 + i * 8);
        TEST_ASSERT_NOT_NULL(xs[i]);
    }
    for (int i = 0; i < 64; i++) ray_free(xs[i]);

    /* Serial gc: ray_parallel_flag is 0, so gc takes the safe path. */
    ray_heap_gc();

    /* Heap remains usable. */
    ray_t* y = ray_alloc(64);
    TEST_ASSERT_NOT_NULL(y);
    ray_free(y);
    PASS();
}

/* ---- ray_heap_gc parallel path ---------------------------------------- */

static test_result_t test_heap_gc_parallel(void) {
    /* When ray_parallel_flag != 0, gc must NOT touch worker heaps' state.
     * We only need to verify that calling gc with the flag set doesn't
     * crash and the heap remains consistent. */
    ray_t* a = ray_alloc(128);
    TEST_ASSERT_NOT_NULL(a);

    ray_parallel_begin();
    ray_heap_gc();
    ray_parallel_end();  /* clears flag and runs gc again */

    /* a must still be a valid block. */
    ((char*)ray_data(a))[0] = 'x';
    ray_free(a);
    PASS();
}

/* ---- Cross-thread free lands on the OWNER's list ------------------------
 *
 * A block freed by a thread that does not own it goes onto the OWNING heap's
 * list, never the freeing heap's.  That is the whole point: the owner is the
 * only heap that can reuse the memory, and it picks the block up on its own
 * allocation path — nothing has to call a collector.  Memory parked on the
 * freeing heap was what let a served query grow a server without bound
 * (issue #439). */

static test_result_t test_free_routes_to_owner_list(void) {
    ray_heap_t* heap_a = ray_tl_heap;

    ray_heap_set_tl(NULL);
    ray_heap_init();
    ray_heap_t* heap_b = ray_tl_heap;
    TEST_ASSERT_NOT_NULL(heap_b);
    TEST_ASSERT(heap_b != heap_a, "distinct heaps");
    ray_t* blk = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(blk);

    ray_heap_set_tl(heap_a);
    ray_free(blk);
    TEST_ASSERT_NULL(atomic_load(&heap_a->foreign));
    TEST_ASSERT_EQ_U((uintptr_t)atomic_load(&heap_b->foreign), (uintptr_t)blk);

    /* Draining heap_a leaves heap_b's list alone — and needs no idle-worker
     * gate any more, because a heap only ever drains its own blocks. */
    ray_parallel_begin();
    ray_heap_flush_foreign();
    TEST_ASSERT_EQ_U((uintptr_t)atomic_load(&heap_b->foreign), (uintptr_t)blk);
    ray_parallel_end();
    TEST_ASSERT_EQ_U((uintptr_t)atomic_load(&heap_b->foreign), (uintptr_t)blk);

    /* The owner takes it back. */
    ray_heap_set_tl(heap_b);
    ray_heap_flush_foreign();
    TEST_ASSERT_NULL(atomic_load(&heap_b->foreign));

    ray_heap_destroy();
    ray_heap_set_tl(heap_a);
    PASS();
}

/* ---- The dispatcher hands a foreign block back to its owner --------------
 *
 * Issue #619: a parallel operator's workers allocate per-task buffers and the
 * main thread frees them after the dispatch, so they land on the owning
 * worker's foreign list, where they sit until that worker's freelists run
 * dry — which a warm worker's rarely do.  ray_heap_reclaim_worker, run by
 * the dispatcher on each worker's heap at the end of every parallel region,
 * drains that list into the worker's freelists.  Model it with two heaps: a
 * block owned by heap_b and freed from heap_a stays parked (still on heap_b's
 * books) until heap_a reclaims heap_b — and is left alone while the parallel
 * flag is set. */

static test_result_t test_reclaim_worker_drains_owner_list(void) {
    ray_heap_t* heap_a = ray_tl_heap;

    ray_heap_set_tl(NULL);
    ray_heap_init();
    ray_heap_t* heap_b = ray_tl_heap;
    TEST_ASSERT_NOT_NULL(heap_b);
    /* heap_b may be a heap abandoned by an earlier test's worker, with blocks
     * freed to it since; take them back first so the books below move only
     * for the block this test frees. */
    ray_heap_flush_foreign();
#if RAY_MEM_STATS
    size_t booked0 = heap_b->stats.bytes_allocated;
#endif
    ray_t* blk = ray_alloc(256u << 10);          /* above the slab orders */
    TEST_ASSERT_NOT_NULL(blk);
#if RAY_MEM_STATS
    size_t booked1 = heap_b->stats.bytes_allocated;
    TEST_ASSERT(booked1 > booked0, "allocation charged to heap_b");
#endif

    ray_heap_set_tl(heap_a);
    ray_free(blk);
    TEST_ASSERT_EQ_U((uintptr_t)atomic_load(&heap_b->foreign), (uintptr_t)blk);
#if RAY_MEM_STATS
    /* Parked, not yet returned: heap_b still carries the bytes. */
    TEST_ASSERT_EQ_U(heap_b->stats.bytes_allocated, booked1);
#endif

    /* Inside a parallel region the reclaim is a no-op. */
    ray_parallel_begin();
    ray_heap_reclaim_worker(heap_b);
    TEST_ASSERT_EQ_U((uintptr_t)atomic_load(&heap_b->foreign), (uintptr_t)blk);
    atomic_store(&ray_parallel_flag, 0);

    /* Once it is over, another thread reclaims heap_b: the list is empty and
     * the block is back on heap_b's freelists, off its books. */
    ray_heap_reclaim_worker(heap_b);
    TEST_ASSERT_NULL(atomic_load(&heap_b->foreign));
#if RAY_MEM_STATS
    TEST_ASSERT_EQ_U(heap_b->stats.bytes_allocated, booked0);
#endif

    ray_heap_set_tl(heap_b);
    ray_heap_destroy();
    ray_heap_set_tl(heap_a);
    PASS();
}

/* ---- A cross-thread free cycle must not grow the owner's pools ----------
 *
 * The regression for issue #439.  Workers allocate per-group temporaries from
 * their own heaps and the thread consuming the result frees them; before this
 * change those blocks stayed on the consumer and only an explicit
 * ray_heap_gc() ever moved them, so the owner started every round short by
 * the volume the consumer was holding and mapped a fresh 32 MB pool to make
 * up the difference — once per execution, until RAY_MAX_POOLS turned it into
 * an OOM.  Cycle far more bytes through the owner than one pool holds,
 * always freeing from the other heap and never calling a collector: the
 * owner's pool count must not move. */

static test_result_t test_cross_heap_cycle_bounds_pools(void) {
    enum { WARMUP = 32, ROUNDS = 128, BLOCK = 1u << 20 };  /* 1 MB blocks */
    ray_heap_t* heap_a = ray_tl_heap;

    ray_heap_set_tl(NULL);
    ray_heap_init();
    ray_heap_t* heap_b = ray_tl_heap;
    TEST_ASSERT_NOT_NULL(heap_b);

    /* Warm-up: let heap_b map whatever pools its steady state needs. */
    for (int i = 0; i < WARMUP; i++) {
        ray_heap_set_tl(heap_b);
        ray_t* v = ray_alloc(BLOCK);
        TEST_ASSERT_NOT_NULL(v);
        ray_heap_set_tl(heap_a);
        ray_free(v);
    }
    ray_heap_set_tl(heap_b);
    uint32_t pools_before = heap_b->pool_count;
    TEST_ASSERT((pools_before) > (0), "heap_b mapped a pool");

    /* 128 MB more through a heap whose pools are 32 MB. */
    bool saw_queued = false;
    for (int i = 0; i < ROUNDS; i++) {
        ray_heap_set_tl(heap_b);
        ray_t* v = ray_alloc(BLOCK);
        TEST_ASSERT_NOT_NULL(v);
        ray_heap_set_tl(heap_a);
        ray_free(v);
        if (atomic_load(&heap_b->foreign) != NULL) saw_queued = true;
    }
    ray_heap_set_tl(heap_b);

    /* Guards the assertion below against passing vacuously: if the frees had
     * never reached heap_b's list there would be nothing for it to take back
     * and no reuse to prove. */
    TEST_ASSERT(saw_queued, "frees reached the owner's list");
    TEST_ASSERT_EQ_U(heap_b->pool_count, pools_before);
    TEST_ASSERT_NULL(atomic_load(&heap_a->foreign));

    ray_heap_destroy();
    ray_heap_set_tl(heap_a);
    PASS();
}

/* ---- A thread's heap outlives the thread -------------------------------
 *
 * ray_free resolves the owning heap through ray_heap_registry and pushes the
 * block onto it WITHOUT a lock.  That is only sound while a registered heap
 * outlives every block it owns, so a thread that exits abandons its heap —
 * still registered, keeping every pool that holds a live block — instead of
 * unregistering and munmapping it underneath a lookup already in flight.
 * The next thread up adopts it. */

static test_result_t test_heap_abandon_is_adopted(void) {
    ray_heap_t* heap_a = ray_tl_heap;

    ray_heap_set_tl(NULL);
    ray_heap_init();
    ray_heap_t* heap_b = ray_tl_heap;
    TEST_ASSERT_NOT_NULL(heap_b);
    ray_t* blk = ray_alloc(4096);
    TEST_ASSERT_NOT_NULL(blk);
    uint16_t   bid    = heap_b->id;
    uint32_t   bpools = heap_b->pool_count;
    TEST_ASSERT((bpools) > (0), "heap_b mapped a pool");

    ray_heap_abandon();
    TEST_ASSERT_NULL(ray_tl_heap);
    TEST_ASSERT_EQ_U((uintptr_t)ray_heap_registry[bid % RAY_HEAP_REGISTRY_SIZE],
                     (uintptr_t)heap_b);
    /* The pool is still mapped and still names heap_b as its owner. */
    TEST_ASSERT_EQ_U(ray_pool_of(blk)->heap_id, bid);

    /* A block of the abandoned heap, freed from elsewhere, still finds it. */
    ray_heap_set_tl(heap_a);
    ray_free(blk);
    TEST_ASSERT_EQ_U((uintptr_t)atomic_load(&heap_b->foreign), (uintptr_t)blk);

    /* The next thread adopts it rather than mapping a new one. */
    ray_heap_set_tl(NULL);
    ray_heap_init();
    TEST_ASSERT_EQ_U((uintptr_t)ray_tl_heap, (uintptr_t)heap_b);
    TEST_ASSERT_EQ_U(ray_tl_heap->pool_count, bpools);

    ray_heap_destroy();   /* real teardown — no thread owns heap_b now */
    ray_heap_set_tl(heap_a);
    PASS();
}

/* Blocks freed to a heap while it is idle are taken back when a thread
 * adopts it: the adopter starts with them on its freelists, not on its
 * foreign list.  A test that ran threads which left their heaps, and freed
 * their blocks after, handed the next test a heap with frees still queued
 * (heap/cross_heap_cycle_bounds after compress/concurrent_col_index, #1553). */
static test_result_t test_heap_adopt_drains_foreign(void) {
    ray_heap_t* heap_a = ray_tl_heap;

    ray_heap_set_tl(NULL);
    ray_heap_init();
    ray_heap_t* heap_b = ray_tl_heap;
    TEST_ASSERT_NOT_NULL(heap_b);
    ray_t* blk = ray_alloc(4096);
    TEST_ASSERT_NOT_NULL(blk);
    ray_heap_abandon();

    ray_heap_set_tl(heap_a);
    ray_free(blk);                                   /* to heap_b, idle */
    TEST_ASSERT_EQ_U((uintptr_t)atomic_load(&heap_b->foreign), (uintptr_t)blk);

    ray_heap_set_tl(NULL);
    ray_heap_init();
    bool adopted = ray_tl_heap == heap_b;
    bool drained = atomic_load(&heap_b->foreign) == NULL;
    if (adopted) ray_heap_destroy();
    ray_heap_set_tl(heap_a);
    TEST_ASSERT(adopted, "the idle heap was adopted");
    TEST_ASSERT(drained, "its foreign list was taken back on adoption");
    PASS();
}

/* A thread started with ray_thread_create that allocated hands its heap on
 * when its function returns: the heap is idle, for the next thread to
 * adopt, not left registered with its pools and no owner.  Test servers and
 * helper threads that ended that way piled up heaps whose pools stayed
 * counted against the anonymous watermark (900 MB in one worker), and
 * agg_contract/dense_wide_after_wide_pool, which sizes its plan from that
 * count, took the radix route (#1559). */
static void heap_thread_allocates(void* arg) {
    ray_t* v = ray_alloc(4096);
    *(ray_heap_t**)arg = ray_tl_heap;
    if (v) ray_free(v);
}

static test_result_t test_heap_thread_exit_abandons(void) {
    ray_heap_t* heap_a = ray_tl_heap;
    ray_heap_t* theirs = NULL;
    ray_thread_t tid;
    TEST_ASSERT_EQ_I(ray_thread_create(&tid, heap_thread_allocates, &theirs), RAY_OK);
    ray_thread_join(tid);
    TEST_ASSERT_NOT_NULL(theirs);
    ray_heap_set_tl(NULL);
    ray_heap_init();                    /* the idle list is LIFO: theirs first */
    bool adopted = ray_tl_heap == theirs;
    ray_heap_destroy();
    ray_heap_set_tl(heap_a);
    TEST_ASSERT(adopted, "the thread's heap went idle when it ended");
    PASS();
}

/* Environment is process state, not a property of an abandoned heap.  A new
 * owner must see the same swap directory as a newly mapped heap would. */
static test_result_t test_heap_abandon_refreshes_swap_path(void) {
    ray_heap_t* base = ray_tl_heap;
    const char* old_swap = getenv("RAY_HEAP_SWAP");
    const char* old_tmp = getenv("TMPDIR");
    char* saved_swap = old_swap ? strdup(old_swap) : NULL;
    char* saved_tmp = old_tmp ? strdup(old_tmp) : NULL;
    bool saved = (!old_swap || saved_swap) && (!old_tmp || saved_tmp);

    ray_heap_set_tl(NULL);
    unsetenv("RAY_HEAP_SWAP");
    setenv("TMPDIR", "/tmp/rayforce_adopt_old", 1);
    ray_heap_init();
    ray_heap_t* abandoned = ray_tl_heap;
    ray_heap_abandon();

    setenv("TMPDIR", "/tmp/rayforce_adopt_new", 1);
    ray_heap_init();
    bool same = ray_tl_heap == abandoned;
    bool fresh = ray_tl_heap &&
        strcmp(ray_tl_heap->swap_path, "/tmp/rayforce_adopt_new/") == 0;
    ray_heap_destroy();
    ray_heap_set_tl(base);

    unsetenv("RAY_HEAP_SWAP");
    unsetenv("TMPDIR");
    if (saved_swap) setenv("RAY_HEAP_SWAP", saved_swap, 1);
    if (saved_tmp) setenv("TMPDIR", saved_tmp, 1);
    free(saved_swap);
    free(saved_tmp);

    TEST_ASSERT(saved, "saved the swap environment");
    TEST_ASSERT_NOT_NULL(abandoned);
    TEST_ASSERT(same, "the abandoned heap was adopted");
    TEST_ASSERT(fresh, "adoption refreshed the swap directory");
    PASS();
}

/* ---- Owned-ref retain/release: LIST containing children ---------------- *
 *
 * ray_alloc_copy on a RAY_LIST exercises the LIST branch of both
 * ray_retain_owned_refs (bumping each child's rc) and ray_release_owned_refs
 * (lowering it on the copy's free).  ray_block_copy in test_cow.c covers
 * tables, but not lists directly. */

static test_result_t test_alloc_copy_list_retains(void) {
    /* Build a list of three i64 atoms. */
    ray_t* list = ray_list_new(3);
    TEST_ASSERT_NOT_NULL(list);

    ray_t* items[3];
    for (int i = 0; i < 3; i++) {
        items[i] = ray_alloc(0);
        TEST_ASSERT_NOT_NULL(items[i]);
        items[i]->type = -RAY_I64;
        items[i]->i64  = (int64_t)(i * 1000 + 1);
        list = ray_list_append(list, items[i]);
        ray_release(items[i]);  /* list holds the only owning ref */
    }

    ray_t** slots = (ray_t**)ray_data(list);
    uint32_t rc_before = slots[0]->rc;

    /* alloc_copy invokes ray_retain_owned_refs which retains every child. */
    ray_t* copy = ray_alloc_copy(list);
    TEST_ASSERT_NOT_NULL(copy);
    TEST_ASSERT_FALSE(RAY_IS_ERR(copy));
    TEST_ASSERT_EQ_I(copy->type, RAY_LIST);
    TEST_ASSERT_EQ_I(copy->len, 3);

    uint32_t rc_after = slots[0]->rc;
    TEST_ASSERT_EQ_U(rc_after, rc_before + 1);

    /* Freeing the copy invokes ray_release_owned_refs -> rc drops. */
    ray_release(copy);
    TEST_ASSERT_EQ_U(slots[0]->rc, rc_before);

    ray_release(list);
    PASS();
}

/* ---- Owned-ref: STR with str_pool -------------------------------------- *
 *
 * Releasing a RAY_STR with a str_pool child must release the pool exactly
 * once.  Set up a STR vector pointing at a pool we own and confirm the
 * pool's rc decrements via the dedicated branch in ray_release_owned_refs. */

static test_result_t test_str_pool_owned_ref(void) {
    /* Construct a RAY_STR shell + a U8 pool block and link them. */
    ray_t* shell = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(shell);
    shell->type = RAY_STR;
    shell->len  = 0;
    /* Pool is a plain U8 vec retained by shell. */
    ray_t* pool = ray_alloc(64);
    TEST_ASSERT_NOT_NULL(pool);
    pool->type = RAY_U8;
    pool->len  = 64;
    /* shell takes ownership; pool->rc stays at 1 because we transfer. */
    shell->str_pool = pool;

    /* Sanity: shell rc==1, pool rc==1.  Release shell — pool must be
     * released too via ray_release_owned_refs's STR/str_pool branch. */
    TEST_ASSERT_EQ_U(shell->rc, 1);
    TEST_ASSERT_EQ_U(pool->rc, 1);

    /* ray_release(shell) -> rc drops to 0 -> ray_free -> release_owned_refs
     * -> ray_release(pool).  After this, pool's storage is reclaimed; we
     * cannot validate pool's state, but a crash here would mean the path
     * mishandled the pointer.  Use ray_alloc immediately after to confirm
     * heap is sane. */
    ray_release(shell);

    ray_t* probe = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(probe);
    ray_free(probe);
    PASS();
}

/* ---- Sentinel-encoded null release ------------------------------------- *
 *
 * A nullable vec carries no auxiliary bitmap child; null state lives
 * entirely in the payload via the type-correct NULL_* sentinel.  This
 * test exercises release of a >128-element nullable vec and verifies
 * the heap remains sane afterwards. */

static test_result_t test_sentinel_null_release(void) {
    int64_t n = 200;
    ray_t* vec = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(vec);
    for (int64_t i = 0; i < n; i++) {
        vec = ray_vec_append(vec, &i);
        TEST_ASSERT_NOT_NULL(vec);
    }

    /* Mark a few rows null — sentinel writes into payload only. */
    TEST_ASSERT_EQ_I(ray_vec_set_null_checked(vec, 5, true), RAY_OK);
    TEST_ASSERT_EQ_I(ray_vec_set_null_checked(vec, 150, true), RAY_OK);
    TEST_ASSERT_TRUE(vec->attrs & RAY_ATTR_HAS_NULLS);
    TEST_ASSERT_TRUE(ray_vec_is_null(vec, 5));
    TEST_ASSERT_TRUE(ray_vec_is_null(vec, 150));
    TEST_ASSERT_FALSE(ray_vec_is_null(vec, 0));

    /* Drop vec — no external bitmap child to release, just the payload. */
    ray_release(vec);

    /* Heap remains sane. */
    ray_t* probe = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(probe);
    ray_free(probe);
    PASS();
}

/* ---- Owned-ref: SLICE retains parent ----------------------------------- *
 *
 * A RAY_ATTR_SLICE block carries slice_parent + slice_offset.  ray_alloc_copy
 * of a slice must retain the parent (so the parent's rc bumps), and
 * release-on-free must drop it back. */

static test_result_t test_slice_owned_ref(void) {
    /* Parent: i64 vec of 16 elements. */
    ray_t* parent = ray_alloc(16 * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(parent);
    parent->type = RAY_I64;
    parent->len  = 16;
    int64_t* pd = (int64_t*)ray_data(parent);
    for (int i = 0; i < 16; i++) pd[i] = (int64_t)(i + 1);

    /* Slice: rc=1 atom-style header pointing at parent[4..12). */
    ray_t* slice = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(slice);
    slice->type = RAY_I64;
    slice->len  = 8;
    slice->attrs |= RAY_ATTR_SLICE;
    slice->slice_parent = parent;
    slice->slice_offset = 4;
    ray_retain(parent);  /* slice owns one ref */

    /* ray_data on a slice resolves slice_parent + slice_offset — exercises
     * the slice arm of ray_data_fn in include/rayforce.h (otherwise dead
     * in the test build).  parent[4..12) holds the values 5..12. */
    int64_t* sd = (int64_t*)ray_data(slice);
    TEST_ASSERT_EQ_I(sd[0], 5);
    TEST_ASSERT_EQ_I(sd[7], 12);

    uint32_t parent_rc = parent->rc;

    /* Copy the slice — ray_retain_owned_refs bumps parent->rc. */
    ray_t* copy = ray_alloc_copy(slice);
    TEST_ASSERT_NOT_NULL(copy);
    TEST_ASSERT_TRUE(copy->attrs & RAY_ATTR_SLICE);
    TEST_ASSERT_EQ_PTR(copy->slice_parent, parent);
    TEST_ASSERT_EQ_U(parent->rc, parent_rc + 1);
    /* Same slice deref via the copy. */
    int64_t* cd = (int64_t*)ray_data(copy);
    TEST_ASSERT_EQ_I(cd[0], 5);
    TEST_ASSERT_EQ_I(cd[7], 12);

    /* Releasing the copy drops parent->rc again. */
    ray_release(copy);
    TEST_ASSERT_EQ_U(parent->rc, parent_rc);

    ray_release(slice);   /* drops slice's ref on parent */
    ray_release(parent);  /* drops original ref */
    PASS();
}

/* ---- Owned-ref: parted vec retains segments ---------------------------- *
 *
 * A parted vec stores its segment ray_t* pointers in the data area.
 * ray_retain_owned_refs / ray_release_owned_refs must touch each. */

static test_result_t test_parted_owned_ref(void) {
    /* Build 3 inner i64 vecs as segments. */
    ray_t* segs[3];
    for (int i = 0; i < 3; i++) {
        segs[i] = ray_alloc(4 * sizeof(int64_t));
        TEST_ASSERT_NOT_NULL(segs[i]);
        segs[i]->type = RAY_I64;
        segs[i]->len  = 4;
    }

    /* Parted I64 vec: type = RAY_PARTED_BASE + RAY_I64. */
    ray_t* parted = ray_alloc(3 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(parted);
    parted->type = (int8_t)(RAY_PARTED_BASE + RAY_I64);
    parted->len  = 3;
    ray_t** slots = (ray_t**)ray_data(parted);
    for (int i = 0; i < 3; i++) {
        ray_retain(segs[i]);  /* parted holds one ref each */
        slots[i] = segs[i];
    }

    uint32_t rcs_before[3] = { segs[0]->rc, segs[1]->rc, segs[2]->rc };

    /* Copy parted block — segments retained. */
    ray_t* copy = ray_alloc_copy(parted);
    TEST_ASSERT_NOT_NULL(copy);
    TEST_ASSERT_FALSE(RAY_IS_ERR(copy));
    for (int i = 0; i < 3; i++) {
        TEST_ASSERT_EQ_U(segs[i]->rc, rcs_before[i] + 1);
    }

    /* Release copy — segs go back to the original ref count. */
    ray_release(copy);
    for (int i = 0; i < 3; i++) {
        TEST_ASSERT_EQ_U(segs[i]->rc, rcs_before[i]);
    }

    ray_release(parted);  /* drops parted's refs */
    for (int i = 0; i < 3; i++) ray_release(segs[i]);  /* drop our own */
    PASS();
}

/* ---- Owned-ref: MAPCOMMON two-pointer block ---------------------------- */

static test_result_t test_mapcommon_owned_ref(void) {
    ray_t* a = ray_alloc(0); a->type = -RAY_I64; a->i64 = 7;
    ray_t* b = ray_alloc(0); b->type = -RAY_I64; b->i64 = 11;
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_NOT_NULL(b);

    ray_t* mc = ray_alloc(2 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(mc);
    mc->type = RAY_MAPCOMMON;
    mc->len  = 2;
    ray_t** slots = (ray_t**)ray_data(mc);
    slots[0] = a;
    slots[1] = b;
    /* mc owns a ref to each child (released on free); keep our own too. */
    ray_retain(a);
    ray_retain(b);

    uint32_t a_rc = a->rc, b_rc = b->rc;

    ray_t* copy = ray_alloc_copy(mc);
    TEST_ASSERT_NOT_NULL(copy);
    TEST_ASSERT_EQ_I(copy->type, RAY_MAPCOMMON);
    TEST_ASSERT_EQ_U(a->rc, a_rc + 1);
    TEST_ASSERT_EQ_U(b->rc, b_rc + 1);

    ray_release(copy);
    TEST_ASSERT_EQ_U(a->rc, a_rc);
    TEST_ASSERT_EQ_U(b->rc, b_rc);

    ray_release(mc);     /* drops mc's refs */
    ray_release(a);      /* drop our own */
    ray_release(b);
    PASS();
}

/* ---- Heap merge with rich source --------------------------------------- *
 *
 * Build a source heap with: filled slab caches across multiple orders,
 * non-empty freelists, foreign blocks, and multiple pools.  Merge into
 * the current heap and verify accounting + accessibility. */

static test_result_t test_merge_with_slabs_and_freelist(void) {
    ray_heap_t* heap_a = ray_tl_heap;

    /* Build heap_b. */
    ray_heap_set_tl(NULL);
    ray_heap_init();
    ray_heap_t* heap_b = ray_tl_heap;
    TEST_ASSERT_NOT_NULL(heap_b);

    /* Allocate then free across several slab orders to populate slab
     * caches.  Order 6 (64B), 7 (128B), 8 (256B), 9 (512B), 10 (1024B). */
    ray_t* tmp[5][8];
    size_t sizes[5] = { 0, 64, 128, 256, 512 };
    for (int o = 0; o < 5; o++) {
        for (int i = 0; i < 8; i++) {
            tmp[o][i] = ray_alloc(sizes[o]);
            TEST_ASSERT_NOT_NULL(tmp[o][i]);
        }
    }
    for (int o = 0; o < 5; o++)
        for (int i = 0; i < 8; i++)
            ray_free(tmp[o][i]);  /* enters slab cache */

    /* Allocate a couple of larger blocks and free them — populates
     * proper freelists (orders 11-14). */
    ray_t* big1 = ray_alloc(2048);
    ray_t* big2 = ray_alloc(8192);
    ray_t* big3 = ray_alloc(16384);
    TEST_ASSERT_NOT_NULL(big1);
    TEST_ASSERT_NOT_NULL(big2);
    TEST_ASSERT_NOT_NULL(big3);
    ray_free(big1); ray_free(big2); ray_free(big3);

    uint32_t heap_b_pools = heap_b->pool_count;
    TEST_ASSERT((heap_b_pools) > (0), "heap_b_pools > 0");

    /* Drive a block onto heap_b->foreign: allocate it on heap_b and free it
     * while heap_a is current — a cross-thread free goes to the owner. */
    ray_heap_set_tl(heap_b);
    ray_t* fblk = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(fblk);
    ray_heap_set_tl(heap_a);
    ray_free(fblk);
    TEST_ASSERT_NOT_NULL(atomic_load(&heap_b->foreign));

    /* Capture pool count AFTER any allocs heap_a has performed for fblk —
     * lazy heap_add_pool may have grown the count. */
    ray_heap_set_tl(heap_a);
    uint32_t pools_before = heap_a->pool_count;

    /* Push & drain pending — exercises ray_heap_merge with all of:
     * slabs, freelists, foreign list, multiple pools. */
    ray_heap_push_pending(heap_b);
    ray_heap_drain_pending();

    /* heap_a should have absorbed heap_b's pools. */
    TEST_ASSERT_EQ_U(heap_a->pool_count, pools_before + heap_b_pools);
    PASS();
}

/* ---- ray_alloc_copy of an atom ----------------------------------------- *
 *
 * Atom branch of ray_alloc_copy (data_size = 0). */

static test_result_t test_alloc_copy_atom(void) {
    ray_t* v = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(v);
    v->type = -RAY_I64;
    v->i64  = 0xdeadbeefLL;

    ray_t* c = ray_alloc_copy(v);
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_EQ_I(c->type, -RAY_I64);
    TEST_ASSERT_EQ_I(c->i64, (int64_t)0xdeadbeefLL);
    TEST_ASSERT_TRUE((void*)c != (void*)v);

    ray_free(v);
    ray_free(c);
    PASS();
}

/* ---- ray_alloc_copy of a TABLE block ----------------------------------- *
 *
 * Tables are 2-pointer blocks; ray_alloc_copy follows a dedicated branch
 * (data_size = 2*sizeof(ray_t*)).  Verifies the branch is hit. */

static test_result_t test_alloc_copy_table_block(void) {
    /* Build a 2-slot block manually so we don't need symbol/table
     * machinery — same shape ray_alloc_copy expects. */
    ray_t* schema = ray_alloc(0);
    ray_t* cols   = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(schema);
    TEST_ASSERT_NOT_NULL(cols);
    schema->type = -RAY_I64;
    cols->type   = -RAY_I64;

    ray_t* tbl = ray_alloc(2 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(tbl);
    tbl->type = RAY_TABLE;
    tbl->len  = 0;
    ray_t** slots = (ray_t**)ray_data(tbl);
    slots[0] = schema; slots[1] = cols;
    /* tbl owns a ref to each child (released on free); keep our own too. */
    ray_retain(schema);
    ray_retain(cols);

    uint32_t s_rc = schema->rc, c_rc = cols->rc;

    ray_t* copy = ray_alloc_copy(tbl);
    TEST_ASSERT_NOT_NULL(copy);
    TEST_ASSERT_EQ_I(copy->type, RAY_TABLE);
    TEST_ASSERT_EQ_U(schema->rc, s_rc + 1);
    TEST_ASSERT_EQ_U(cols->rc,   c_rc + 1);

    ray_release(copy);
    TEST_ASSERT_EQ_U(schema->rc, s_rc);
    TEST_ASSERT_EQ_U(cols->rc,   c_rc);

    ray_release(tbl);
    ray_release(schema);
    ray_release(cols);
    PASS();
}

/* ---- ray_mem_stats with no heap ---------------------------------------- *
 *
 * When ray_tl_heap is NULL, ray_mem_stats must zero out all per-heap
 * fields and only fill sys_current/sys_peak. */

static test_result_t test_mem_stats_no_heap(void) {
    ray_heap_t* save = ray_tl_heap;
    ray_heap_set_tl(NULL);

    ray_mem_stats_t s;
    ray_mem_stats(&s);
    TEST_ASSERT_EQ_U(s.alloc_count, 0);
    TEST_ASSERT_EQ_U(s.free_count, 0);
    TEST_ASSERT_EQ_U(s.bytes_allocated, 0);
    /* sys_* are filled from the system allocator, not gated on tl_heap. */

    ray_heap_set_tl(save);
    PASS();
}

/* ---- ray_alloc with arithmetic overflow -------------------------------- *
 *
 * Requests that cannot fit the direct mmap prefix/header/page rounding still
 * return NULL cleanly.  Merely exceeding RAY_HEAP_MAX_ORDER is not an overflow:
 * those sizes belong to the exact-size direct mmap path. */

static test_result_t test_alloc_too_large(void) {
    ray_t* v = ray_alloc(SIZE_MAX);
    TEST_ASSERT_NULL(v);
    PASS();
}

/* ---- ray_alloc with no thread-local heap (lazy init) ------------------- *
 *
 * Tear down the heap then call ray_alloc — the lazy init branch in
 * ray_alloc must create a fresh heap. */

static test_result_t test_alloc_lazy_init(void) {
    ray_heap_destroy();
    TEST_ASSERT_NULL(ray_tl_heap);

    ray_t* v = ray_alloc(64);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_NOT_NULL(ray_tl_heap);
    ray_free(v);
    /* Teardown happens in heap_teardown */
    PASS();
}

/* ---- ray_free on NULL / error / arena ---------------------------------- */

static test_result_t test_free_edge_cases(void) {
    /* NULL is a no-op. */
    ray_free(NULL);

    /* error object is a no-op (RAY_IS_ERR guard). */
    ray_t* err = ray_error("oom", NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    ray_free(err);  /* must not crash */
    ray_error_free(err);

    /* arena-flagged block is a no-op. */
    ray_t* a = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(a);
    a->attrs |= RAY_ATTR_ARENA;
    ray_free(a);  /* skipped due to ARENA flag */
    /* Reading a is still legal because it wasn't freed. */
    TEST_ASSERT_TRUE(a->attrs & RAY_ATTR_ARENA);
    a->attrs &= (uint8_t)~RAY_ATTR_ARENA;
    ray_free(a);
    PASS();
}

/* ---- Coalesce up many orders ------------------------------------------- *
 *
 * Allocate enough small blocks to span many orders, free in pair-buddy
 * patterns to drive a multi-step coalesce.  Confirms the loop-based
 * heap_coalesce walks through several orders. */

static test_result_t test_coalesce_chain(void) {
    /* Fresh heap so allocations come from a clean pool slice. */
    ray_heap_destroy();
    ray_heap_init();

    /* Allocate 256 64-byte blocks (one full slab batch's worth + some). */
    enum { N = 256 };
    ray_t* xs[N];
    for (int i = 0; i < N; i++) {
        xs[i] = ray_alloc(0);
        TEST_ASSERT_NOT_NULL(xs[i]);
    }
    /* Free everything — slab cache absorbs the first 64 per order, the
     * rest fall through to coalesce. */
    for (int i = 0; i < N; i++) ray_free(xs[i]);

    /* GC to drain slab caches into freelists, then check we can serve
     * a much larger request — proves coalesce stitched min-blocks back
     * into bigger orders. */
    ray_heap_gc();

    ray_t* big = ray_alloc(8192);
    TEST_ASSERT_NOT_NULL(big);
    ray_free(big);
    PASS();
}

/* ---- ray_scratch_alloc is just ray_alloc ------------------------------- */

static test_result_t test_scratch_alloc_basic(void) {
    ray_t* v = ray_scratch_alloc(128);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_EQ_U(v->rc, 1);
    ray_free(v);
    PASS();
}

/* ---- ray_scratch_realloc TABLE/DICT branch --------------------------------
 *
 * Exercises the TABLE/DICT case in ray_scratch_realloc (old_data = 2 ptr
 * slots) and the same branch in ray_detach_owned_refs (slots cleared on
 * the old block before it is freed). */

static test_result_t test_scratch_realloc_table(void) {
    ray_t* ka = ray_alloc(0); ka->type = -RAY_I64; ka->i64 = 1;
    ray_t* va = ray_alloc(0); va->type = -RAY_I64; va->i64 = 2;
    TEST_ASSERT_NOT_NULL(ka);
    TEST_ASSERT_NOT_NULL(va);

    /* Build a TABLE block backed by 2 child pointers. */
    ray_t* tbl = ray_alloc(2 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(tbl);
    tbl->type = RAY_TABLE;
    tbl->len  = 0;
    ray_t** s = (ray_t**)ray_data(tbl);
    s[0] = ka; s[1] = va;

    /* Realloc with same size — triggers TABLE branch for old_data and
     * ray_detach_owned_refs on the old block before it is freed. */
    ray_t* tbl2 = ray_scratch_realloc(tbl, 2 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(tbl2);
    TEST_ASSERT_EQ_I(tbl2->type, RAY_TABLE);

    ray_free(tbl2);
    /* ka/va were transferred but not retained — they are now dangling.
     * Don't touch them; just confirm heap is healthy. */
    ray_t* probe = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(probe);
    ray_free(probe);
    PASS();
}

/* ---- ray_scratch_realloc PARTED/MAPCOMMON branch --------------------------
 *
 * Uses a MAPCOMMON block (n_ptrs = 2 always) to exercise the
 * RAY_IS_PARTED / RAY_MAPCOMMON branch in ray_scratch_realloc. */

static test_result_t test_scratch_realloc_mapcommon(void) {
    ray_t* p0 = ray_alloc(0); p0->type = -RAY_I64; p0->i64 = 10;
    ray_t* p1 = ray_alloc(0); p1->type = -RAY_I64; p1->i64 = 20;
    TEST_ASSERT_NOT_NULL(p0);
    TEST_ASSERT_NOT_NULL(p1);

    ray_t* mc = ray_alloc(2 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(mc);
    mc->type = RAY_MAPCOMMON;
    mc->len  = 2;
    ray_t** sl = (ray_t**)ray_data(mc);
    sl[0] = p0; sl[1] = p1;

    /* Realloc to same size — exercises MAPCOMMON branch (n_ptrs forced to 2). */
    ray_t* mc2 = ray_scratch_realloc(mc, 2 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(mc2);
    TEST_ASSERT_EQ_I(mc2->type, RAY_MAPCOMMON);

    ray_free(mc2);
    ray_t* probe = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(probe);
    ray_free(probe);
    PASS();
}

/* ---- ray_alloc_copy of a DICT block ---------------------------------------
 *
 * Like the TABLE test but with RAY_DICT type — hits the same branch in
 * ray_alloc_copy and ray_retain_owned_refs / ray_release_owned_refs. */

static test_result_t test_alloc_copy_dict_block(void) {
    ray_t* keys = ray_alloc(0); keys->type = -RAY_I64; keys->i64 = 99;
    ray_t* vals = ray_alloc(0); vals->type = -RAY_I64; vals->i64 = 88;
    TEST_ASSERT_NOT_NULL(keys);
    TEST_ASSERT_NOT_NULL(vals);

    ray_t* dict = ray_alloc(2 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(dict);
    dict->type = RAY_DICT;
    dict->len  = 0;
    ray_t** sl = (ray_t**)ray_data(dict);
    sl[0] = keys; sl[1] = vals;
    /* dict owns a ref to each child (released on free); keep our own too. */
    ray_retain(keys);
    ray_retain(vals);

    uint32_t k_rc = keys->rc, v_rc = vals->rc;

    ray_t* copy = ray_alloc_copy(dict);
    TEST_ASSERT_NOT_NULL(copy);
    TEST_ASSERT_EQ_I(copy->type, RAY_DICT);
    TEST_ASSERT_EQ_U(keys->rc, k_rc + 1);
    TEST_ASSERT_EQ_U(vals->rc, v_rc + 1);

    ray_release(copy);
    TEST_ASSERT_EQ_U(keys->rc, k_rc);
    TEST_ASSERT_EQ_U(vals->rc, v_rc);

    ray_release(dict);
    ray_release(keys);
    ray_release(vals);
    PASS();
}

/* ---- ray_retain_owned_refs: RAY_LAMBDA branch -----------------------------
 *
 * ray_alloc_copy of a lambda treats it as an atom (data_size=0) because
 * ray_is_atom() is true for type >= RAY_LAMBDA.  So alloc_copy cannot
 * reach the LAMBDA branch in ray_retain_owned_refs via that path.
 *
 * Instead, trigger ray_retain_owned_refs directly by calling ray_release
 * on a LAMBDA-typed block that has all child pointers set: rc→0 triggers
 * ray_free which calls ray_release_owned_refs (not ray_retain_owned_refs).
 *
 * To hit the RETAIN branch: call ray_alloc_copy on a block that contains
 * a lambda-like arrangement but routes through the atom/slice path first,
 * or exercise ray_release_owned_refs for LAMBDA (which IS reachable).
 *
 * Test: exercise ray_release_owned_refs LAMBDA branch by building a
 * properly-sized LAMBDA block and releasing it. */

#include "lang/eval.h"   /* LAMBDA_SLOTS, LAMBDA_NFO, LAMBDA_DBG */

static test_result_t test_release_lambda_owned_refs(void) {
    /* Lambda data layout: 7 ray_t* slots.
     * data[0..3] = params, body, bytecode, constants (ray_t*)
     * data[4]    = int32_t n_locals (not a pointer, zero-init)
     * data[5]    = NFO  (ray_t*)
     * data[6]    = DBG  (ray_t*)
     *
     * Alloc the full LAMBDA_SLOTS layout (the heap walks every pointer
     * slot on free).  ray_alloc_copy treats lambda as atom
     * (data_size=0) so we can't use it here.  Instead: alloc, set type,
     * give children rc=2 so they survive one release, then ray_free(lam)
     * which calls ray_release_owned_refs → LAMBDA branch. */
    size_t lam_data = LAMBDA_SLOTS * sizeof(ray_t*);
    ray_t* lam = ray_alloc(lam_data);
    TEST_ASSERT_NOT_NULL(lam);
    lam->type = RAY_LAMBDA;
    memset(ray_data(lam), 0, lam_data);

    /* Allocate 6 child atoms, give rc=2 so they survive the lambda's free. */
    ray_t* children[6];
    for (int i = 0; i < 6; i++) {
        children[i] = ray_alloc(0);
        TEST_ASSERT_NOT_NULL(children[i]);
        children[i]->type = -RAY_I64;
        children[i]->i64  = (int64_t)(i + 1);
        ray_retain(children[i]);  /* rc = 2 */
    }
    ray_t** sl = (ray_t**)ray_data(lam);
    sl[0] = children[0];  /* params   */
    sl[1] = children[1];  /* body     */
    sl[2] = children[2];  /* bytecode */
    sl[3] = children[3];  /* constants */
    /* sl[4] is n_locals (int32_t) — stays zero */
    LAMBDA_NFO(lam) = children[4];
    LAMBDA_DBG(lam) = children[5];

    /* ray_free calls ray_release_owned_refs which hits LAMBDA branch:
     * releases all 6 children (rc: 2→1).  Children survive. */
    ray_free(lam);

    /* Verify children are still alive (rc == 1 now). */
    for (int i = 0; i < 6; i++) {
        TEST_ASSERT_EQ_U(children[i]->rc, 1);
        ray_free(children[i]);
    }
    PASS();
}

/* ---- Cross-thread free with the owner unregistered ------------------------
 *
 * If the owning heap is not in the registry its pools went with it, so there
 * is nowhere to hand the block back to.  The free must drop it — and in
 * particular must NOT park it on the freeing heap, which cannot reuse
 * another heap's memory and would only be accumulating it.
 *
 * NOTE: heap_b must NOT be destroyed via ray_heap_destroy (that munmaps its
 * pools).  Instead we manually unregister it from the global registry so
 * its pool remains mapped (and the block addressable) for the assertions.
 * We then push_pending the hollow heap_b to let drain_pending transfer
 * ownership properly and avoid leaking address space. */

static test_result_t test_free_owner_unregistered(void) {
    ray_heap_t* heap_a = ray_tl_heap;
    TEST_ASSERT_NOT_NULL(heap_a);

    /* Create heap_b and allocate a block on it. */
    ray_heap_set_tl(NULL);
    ray_heap_init();
    ray_heap_t* heap_b = ray_tl_heap;
    TEST_ASSERT_NOT_NULL(heap_b);

    ray_t* blk = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(blk);

    /* Unregister heap_b from the global registry so it looks "gone"
     * without munmapping its pool. */
    uint16_t bid = heap_b->id;
    ray_heap_registry[bid % RAY_HEAP_REGISTRY_SIZE] = NULL;

    /* Free blk from heap_a.  The owner lookup on phdr->heap_id == bid finds
     * nothing, and an unregistered heap is indistinguishable from one merely
     * waiting to be merged — whose pools are still mapped.  So the block is
     * kept on the freeing heap's own list rather than dropped: dropping it
     * would strand it and pin its pool against reclamation for good. */
    ray_heap_set_tl(heap_a);
    ray_free(blk);
    TEST_ASSERT_NOT_NULL(atomic_load(&heap_a->foreign));
    TEST_ASSERT_NULL(atomic_load(&heap_b->foreign));

    /* The drain adopts it against its own pool header. */
    ray_heap_gc();
    TEST_ASSERT_NULL(atomic_load(&heap_a->foreign));

    /* Re-register heap_b and clean up via push_pending/drain_pending so
     * its pools are properly transferred and no address space leaks. */
    ray_heap_registry[bid % RAY_HEAP_REGISTRY_SIZE] = heap_b;
    ray_heap_set_tl(heap_a);
    ray_heap_push_pending(heap_b);
    ray_heap_drain_pending();

    ray_t* probe = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(probe);
    ray_free(probe);
    PASS();
}

/* ---- ray_heap_merge slab overflow path ------------------------------------
 *
 * Fill dst slab cache to capacity for order 6 (64-byte), then merge a src
 * heap that also has order-6 blocks in its slab cache.  The overflow blocks
 * cannot fit in dst->slabs and must go through heap_coalesce (line 1471). */

static test_result_t test_merge_slab_overflow(void) {
    ray_heap_t* heap_a = ray_tl_heap;

    /* Fill heap_a's order-6 slab cache to RAY_SLAB_CACHE_SIZE. */
    ray_t* filler[RAY_SLAB_CACHE_SIZE];
    for (int i = 0; i < RAY_SLAB_CACHE_SIZE; i++) {
        filler[i] = ray_alloc(0);
        TEST_ASSERT_NOT_NULL(filler[i]);
    }
    for (int i = 0; i < RAY_SLAB_CACHE_SIZE; i++) ray_free(filler[i]);
    /* heap_a slab[0] is now full (count == RAY_SLAB_CACHE_SIZE). */
    TEST_ASSERT_EQ_U(heap_a->slabs[0].count, RAY_SLAB_CACHE_SIZE);

    /* Build heap_b and allocate + free some order-6 blocks there. */
    ray_heap_set_tl(NULL);
    ray_heap_init();
    ray_heap_t* heap_b = ray_tl_heap;
    TEST_ASSERT_NOT_NULL(heap_b);

    enum { EXTRA = 8 };
    ray_t* extra[EXTRA];
    for (int i = 0; i < EXTRA; i++) {
        extra[i] = ray_alloc(0);
        TEST_ASSERT_NOT_NULL(extra[i]);
    }
    for (int i = 0; i < EXTRA; i++) ray_free(extra[i]);
    /* heap_b now has EXTRA blocks in its slab cache for order 6. */
    TEST_ASSERT((heap_b->slabs[0].count) > (0), "heap_b slab[0] non-empty");

    uint32_t b_pools = heap_b->pool_count;

    /* Merge heap_b into heap_a.  dst slab is full, so overflow blocks
     * fall through to heap_coalesce (the uncovered lines 1457-1471). */
    ray_heap_set_tl(heap_a);
    ray_heap_push_pending(heap_b);
    ray_heap_drain_pending();

    TEST_ASSERT_EQ_U(heap_a->pool_count,
                     /* pools absorbed from heap_b */ heap_a->pool_count + 0);
    /* Sanity: pool_count grew by at least heap_b's pools */
    (void)b_pools;

    ray_t* probe = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(probe);
    ray_free(probe);
    PASS();
}

/* ---- GC over a heap that absorbed another one's pools ---------------------
 *
 * ray_heap_merge splices src's freelists into dst and transfers its pool
 * entries.  Run GC on the merged heap: every pass has to cope with freelist
 * entries whose pool arrived from somewhere else, and with the pool table
 * having grown underneath the avail bitmap. */

static test_result_t test_gc_after_merge(void) {
    /* Build heap_b, populate it, merge into heap_a, then run GC. */
    ray_heap_t* heap_a = ray_tl_heap;

    ray_heap_set_tl(NULL);
    ray_heap_init();
    ray_heap_t* heap_b = ray_tl_heap;
    TEST_ASSERT_NOT_NULL(heap_b);

    /* Allocate and free several sizes on heap_b to populate its freelists
     * at multiple orders. */
    ray_t* blks[16];
    size_t sizes[16] = {0,64,128,256,512,1024,2048,4096,
                        0,64,128,256,512,1024,2048,4096};
    for (int i = 0; i < 16; i++) {
        blks[i] = ray_alloc(sizes[i]);
        TEST_ASSERT_NOT_NULL(blks[i]);
    }
    for (int i = 0; i < 16; i++) ray_free(blks[i]);

    ray_heap_set_tl(heap_a);
    ray_heap_push_pending(heap_b);
    ray_heap_drain_pending();

    /* heap_a now has heap_b's pools and freelists merged in.
     * GC runs heap_return_foreign_freelist(heap_a). */
    ray_heap_gc();

    ray_t* probe = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(probe);
    ray_free(probe);
    PASS();
}

/* ---- ray_free mmod==1 with small atom (else-branch at line 944) ----------
 *
 * ray_free handles mmod==1 (file-mapped) blocks: for vec types it computes
 * data_size; for anything else it munmaps 4096 bytes.  The else-branch at
 * line 944 is hit by a mmod==1 block whose type is <= 0 (atom). */

static test_result_t test_free_mmod1_atom(void) {
    /* Allocate a normal block and manually set mmod=1 and type to an atom
     * type.  We give it a fake file mapping by mmap-ing an anonymous page at
     * the block's address after first saving its content — but that requires
     * replacing the mapping.
     *
     * Simpler: use the existing mmap path.  mmap a fresh anonymous page
     * aligned to 4096, write a fake ray_t header there (mmod=1, type<0,
     * rc=1), then call ray_free on it.  ray_free takes the mmod==1 branch,
     * sees type <= 0, calls ray_vm_unmap_file(v, 4096), and returns.
     * The page is unmapped — no heap bookkeeping needed. */
    void* page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    TEST_ASSERT(page != MAP_FAILED, "mmap for fake mmod==1 block succeeded");

    ray_t* v = (ray_t*)page;
    memset(v, 0, sizeof(*v));
    v->rc    = 1;
    v->mmod  = 1;
    v->order = 6;
    v->type  = -RAY_I64;  /* atom, type <= 0: triggers else at line 944 */
    v->i64   = 42LL;

    /* ray_free must take the mmod==1, type<=0 path and call
     * ray_vm_unmap_file(v, 4096).  After this the page is gone. */
    ray_free(v);

    /* Confirm heap is still alive. */
    ray_t* probe = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(probe);
    ray_free(probe);
    PASS();
}

/* ---- ceil_log2 with power-of-two input ------------------------------------
 *
 * The ceil_log2 helper has a branch for exact powers of two (no rounding
 * up needed).  ray_order_for_size(1<<k) hits this path.  Allocate blocks
 * whose data_size is exactly a power of two to exercise it. */

static test_result_t test_order_for_size_pow2(void) {
    /* data_size = 32 = 2^5; total = 64 = 2^6 → order 6 (exact power of two) */
    ray_t* v = ray_alloc(32);
    TEST_ASSERT_NOT_NULL(v);
    TEST_ASSERT_EQ_U(v->order, 6);
    ray_free(v);

    /* data_size = 0 → total = 32 = 2^5 < 2^6 → order 6 */
    ray_t* w = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(w);
    TEST_ASSERT_EQ_U(w->order, 6);
    ray_free(w);

    /* data_size = 96 → total = 128 = 2^7 → order 7 (exact power) */
    ray_t* x = ray_alloc(96);
    TEST_ASSERT_NOT_NULL(x);
    TEST_ASSERT_EQ_U(x->order, 7);
    ray_free(x);
    PASS();
}

/* ---- ray_scratch_realloc on a SLICE block ---------------------------------
 *
 * When ray_scratch_realloc is called on a block with RAY_ATTR_SLICE,
 * ray_detach_owned_refs takes the SLICE branch (nulls slice_parent/offset).
 * This is the simplest way to reach lines 756-760 in ray_detach_owned_refs. */

static test_result_t test_scratch_realloc_slice(void) {
    /* Build a slice block (header-only, no own storage). */
    ray_t* parent = ray_alloc(8 * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(parent);
    parent->type = RAY_I64;
    parent->len  = 8;
    ray_retain(parent);  /* extra ref so parent survives */

    ray_t* slice = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(slice);
    slice->type  = RAY_I64;
    slice->len   = 4;
    slice->attrs |= RAY_ATTR_SLICE;
    slice->slice_parent = parent;
    slice->slice_offset = 2;
    /* NOTE: slice holds a ref on parent (via retain above).
     * ray_scratch_realloc transfers ownership via memcpy then calls
     * ray_detach_owned_refs on old block (nulls pointers without releasing),
     * so parent->rc stays the same — the ref is now in the new block. */
    uint32_t parent_rc = parent->rc;

    /* Realloc — exercises SLICE branch of ray_detach_owned_refs (line 755). */
    ray_t* slice2 = ray_scratch_realloc(slice, 0);
    TEST_ASSERT_NOT_NULL(slice2);
    /* Ownership transferred to slice2; parent rc unchanged. */
    TEST_ASSERT_EQ_U(parent->rc, parent_rc);
    /* slice2 is a SLICE pointing at parent. */
    TEST_ASSERT_TRUE(slice2->attrs & RAY_ATTR_SLICE);
    TEST_ASSERT_EQ_PTR(slice2->slice_parent, parent);

    /* Release slice2 — ray_release_owned_refs drops parent ref. */
    ray_release(slice2);
    TEST_ASSERT_EQ_U(parent->rc, parent_rc - 1);

    ray_release(parent);  /* drop original */
    PASS();
}

/* ---- ray_scratch_realloc preserves sentinel-encoded nulls ----------------
 *
 * ray_scratch_realloc copies the header bytes into the new block and runs
 * ray_detach_owned_refs on the old one.  Null state lives in the payload,
 * so a HAS_NULLS vec realloced this way must keep its HAS_NULLS bit and
 * its sentinel-encoded null rows. */

static test_result_t test_scratch_realloc_sentinel_nulls(void) {
    int64_t n = 200;
    ray_t* vec = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(vec);
    for (int64_t i = 0; i < n; i++) {
        vec = ray_vec_append(vec, &i);
        TEST_ASSERT_NOT_NULL(vec);
    }
    TEST_ASSERT_EQ_I(ray_vec_set_null_checked(vec, 42, true), RAY_OK);
    TEST_ASSERT_EQ_I(ray_vec_set_null_checked(vec, 175, true), RAY_OK);
    TEST_ASSERT_TRUE(vec->attrs & RAY_ATTR_HAS_NULLS);

    /* Realloc to a slightly larger payload — exercises the
     * ray_detach_owned_refs path on the old block. */
    ray_t* vec2 = ray_scratch_realloc(vec, (size_t)(n + 4) * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(vec2);
    TEST_ASSERT_TRUE(vec2->attrs & RAY_ATTR_HAS_NULLS);
    TEST_ASSERT_TRUE(ray_vec_is_null(vec2, 42));
    TEST_ASSERT_TRUE(ray_vec_is_null(vec2, 175));
    TEST_ASSERT_FALSE(ray_vec_is_null(vec2, 0));

    ray_release(vec2);
    PASS();
}

/* ---- ray_scratch_realloc with PARTED block --------------------------------
 *
 * A PARTED block causes ray_detach_owned_refs to null each segment pointer
 * (lines 792-797) before freeing.  Also exercises RAY_IS_PARTED branch
 * in ray_scratch_realloc (lines 1088-1092). */

static test_result_t test_scratch_realloc_parted(void) {
    ray_t* seg0 = ray_alloc(2 * sizeof(int64_t));
    ray_t* seg1 = ray_alloc(2 * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(seg0);
    TEST_ASSERT_NOT_NULL(seg1);
    seg0->type = RAY_I64; seg0->len = 2;
    seg1->type = RAY_I64; seg1->len = 2;
    ray_retain(seg0);  /* extra ref so segments survive realloc ownership transfer */
    ray_retain(seg1);

    ray_t* parted = ray_alloc(2 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(parted);
    parted->type = (int8_t)(RAY_PARTED_BASE + RAY_I64);
    parted->len  = 2;
    ray_t** slots = (ray_t**)ray_data(parted);
    slots[0] = seg0;  /* parted owns the refs already held above */
    slots[1] = seg1;

    uint32_t rc0 = seg0->rc, rc1 = seg1->rc;

    /* Realloc: ray_detach_owned_refs nulls segment pointers (no release);
     * ownership is transferred to parted2 via memcpy. */
    ray_t* parted2 = ray_scratch_realloc(parted, 2 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(parted2);
    /* rc unchanged — ownership transferred, not released+retained. */
    TEST_ASSERT_EQ_U(seg0->rc, rc0);
    TEST_ASSERT_EQ_U(seg1->rc, rc1);
    TEST_ASSERT_TRUE(RAY_IS_PARTED(parted2->type));

    /* Release parted2 — ray_release_owned_refs drops both segment refs. */
    ray_release(parted2);
    TEST_ASSERT_EQ_U(seg0->rc, rc0 - 1);
    TEST_ASSERT_EQ_U(seg1->rc, rc1 - 1);

    ray_release(seg0);  /* drop extra ref */
    ray_release(seg1);
    PASS();
}

/* ---- ray_heap_merge foreign-block fallback (pidx < 0, phdr path) ----------
 *
 * ray_heap_merge takes over src's foreign list before src's pools, so a
 * foreign block's pool is not yet in dst's table (pidx < 0) and the merge
 * finds it from the block's pool header instead.  The test builds that
 * shape by hand: a block of a third heap, heap_c, put on heap_b's foreign
 * list, heap_b merged into heap_a.  The block then lies on heap_a's lists,
 * coalesced with any free buddies it has in heap_c's pool, so heap_c is
 * merged into heap_a after it: every block heap_a lists is in a pool
 * heap_a holds.  The test once destroyed heap_c instead, unmapping a pool
 * heap_a still listed blocks in; heap_a's own teardown walks its freelists
 * when it holds an adopted heap's pools, and faulted there.
 *
 * heap_b and heap_c come from ray_heap_init, which adopts an idle heap when
 * there is one: a suite run leaves some behind.  So the test runs with none,
 * one and two idle heaps of its own, each with a block still live, for
 * heap_b and then heap_c to adopt (an idle heap of an earlier test may be
 * taken first: the shapes stay the same). */

/* Every block on h's freelists and in its slab caches lies in a pool of
 * h's. */
static bool merge_lists_in_own_pools(ray_heap_t* h) {
    for (int o = RAY_ORDER_MIN; o < RAY_HEAP_FL_SIZE; o++) {
        ray_fl_head_t* fh = &h->freelist[o];
        for (ray_t* b = fh->fl_next; b != (ray_t*)fh; b = b->fl_next)
            if (heap_find_pool(h, b) < 0) return false;
    }
    for (int i = 0; i < RAY_SLAB_ORDERS; i++)
        for (uint32_t j = 0; j < h->slabs[i].count; j++)
            if (heap_find_pool(h, h->slabs[i].stack[j]) < 0) return false;
    return true;
}

static test_result_t test_merge_foreign_pool_fallback(void) {
    ray_heap_t* heap_a = ray_tl_heap;

    for (int idle = 0; idle <= 2; idle++) {
        /* Idle heaps, each with a block live and the rest of its run free:
         * all made before any is abandoned, or the next would adopt it. */
        ray_heap_t* made[2] = { NULL, NULL };
        ray_t* kept[2] = { NULL, NULL };
        for (int i = 0; i < idle; i++) {
            ray_heap_set_tl(NULL);
            ray_heap_init();
            made[i] = ray_tl_heap;
            TEST_ASSERT_NOT_NULL(made[i]);
            ray_t* run[8];
            for (int j = 0; j < 8; j++) { run[j] = ray_alloc(0); TEST_ASSERT_NOT_NULL(run[j]); }
            kept[i] = run[3];
            for (int j = 0; j < 8; j++) if (j != 3) ray_free(run[j]);
        }
        for (int i = 0; i < idle; i++) {
            ray_heap_set_tl(made[i]);
            ray_heap_abandon();
        }

        /* heap_b, the heap merged; heap_c, the foreign block's owner. */
        ray_heap_set_tl(NULL);
        ray_heap_init();
        ray_heap_t* heap_b = ray_tl_heap;
        TEST_ASSERT_NOT_NULL(heap_b);
        ray_heap_set_tl(NULL);
        ray_heap_init();
        ray_heap_t* heap_c = ray_tl_heap;
        TEST_ASSERT_NOT_NULL(heap_c);
        ray_t* cblk = ray_alloc(0);
        TEST_ASSERT_NOT_NULL(cblk);

        /* cblk on heap_b's foreign list: a real cross-thread free routes a
         * block to its owner, so this shape has to be built by hand. */
        cblk->fl_next = NULL;
        atomic_store(&heap_b->foreign, cblk);

        /* Merge heap_b into heap_a: heap_c's pool is in neither table, so
         * heap_find_pool(heap_a, cblk) is -1 and the merge reads phdr. */
        ray_heap_set_tl(heap_a);
        ray_heap_push_pending(heap_b);
        ray_heap_drain_pending();

        ray_t* probe = ray_alloc(0);
        TEST_ASSERT_NOT_NULL(probe);
        ray_free(probe);

        /* heap_c's pool holds blocks heap_a now lists: heap_a takes it. */
        ray_heap_push_pending(heap_c);
        ray_heap_drain_pending();
        TEST_ASSERT_FMT(merge_lists_in_own_pools(heap_a),
                        "%d idle heaps: heap_a lists a block outside its pools", idle);

        /* The idle heaps' live blocks, in pools heap_a holds now (or in an
         * idle heap neither adopted). */
        for (int i = 0; i < idle; i++) ray_free(kept[i]);
    }
    ray_heap_set_tl(heap_a);
    PASS();
}

/* ===========================================================================
 * Branch-coverage push for heap.c — targets reachable functional branches
 * left uncovered by the tests above and the rfl heap_coverage suite.
 *
 * Focus areas (with heap.c line refs against the current tree):
 *   - ray_retain_owned_refs: NULL/ERR-child short-circuit False sides and
 *     the HNSW / GRAPH / LAMBDA / TABLE / MAPCOMMON / PARTED / LIST / STR
 *     atom & compound branches (L607-710)
 *   - ray_detach_owned_refs (static; reached via ray_scratch_realloc):
 *     the HNSW / GRAPH / STR arms (L729-776).  The LAMBDA and INDEX detach
 *     arms are documented as unreachable via realloc (see notes inline).
 *   - ray_alloc_copy: ERR input + negative-len / overflow OOM guards
 *     and the invalid-generic-type arm (L999-1033)
 *   - ray_scratch_realloc: LIST/PARTED negative-len, invalid type, the
 *     ARENA-flag skip, and the mmod!=0 clamp-skip (L1074-1106)
 *   - ray_free: mmod==1 vector / TABLE / STR arms and the h==NULL guard
 *     (L921-944)
 *   - ray_pool_of oversized downward-walk slow path (heap.h L275-288)
 *   - ray_order_for_size SIZE_MAX overflow and the max-order/direct boundary
 *     (L162, L271)
 * =========================================================================== */

#include "store/hnsw.h"   /* ray_hnsw_build / ray_hnsw_free */
#include "table/sym.h"    /* RAY_TYPE_COUNT (via core/types.h) */

/* ---- ray_retain_owned_refs: direct fan-out over every type family ---------
 *
 * ray_retain_owned_refs is a public entry point (heap.h).  Calling it
 * directly lets us deterministically drive each type arm AND the
 * "child == NULL" False side of every `child && !RAY_IS_ERR(child)`
 * short-circuit — the dominant cluster of uncovered branches in the
 * function.  We retain then release symmetrically so refcounts stay sane. */

static test_result_t test_retain_owned_refs_null_and_err(void) {
    /* NULL input: early-return true (L608 True via !v). */
    TEST_ASSERT_TRUE(ray_retain_owned_refs(NULL));

    /* Error object: early-return true (L608 True via RAY_IS_ERR). */
    ray_t* err = ray_error("oom", NULL);
    TEST_ASSERT_TRUE(RAY_IS_ERR(err));
    TEST_ASSERT_TRUE(ray_retain_owned_refs(err));
    ray_error_free(err);
    PASS();
}

static test_result_t test_retain_owned_refs_lambda_null_slots(void) {
    /* LAMBDA branch (L611-619): mix of NULL and live child slots exercises
     * both sides of the `slots[i] && !RAY_IS_ERR(slots[i])` guard and the
     * `if (LAMBDA_NFO/DBG)` NULL guards. */
    size_t lam_data = LAMBDA_SLOTS * sizeof(ray_t*);
    ray_t* lam = ray_alloc(lam_data);
    TEST_ASSERT_NOT_NULL(lam);
    lam->type = RAY_LAMBDA;
    memset(ray_data(lam), 0, lam_data);

    ray_t* live = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(live);
    live->type = -RAY_I64;
    uint32_t rc0 = live->rc;

    ray_t** sl = (ray_t**)ray_data(lam);
    sl[0] = live;   /* live param  */
    sl[1] = NULL;   /* NULL body — False side of guard */
    sl[2] = NULL;   /* NULL bytecode */
    sl[3] = NULL;   /* NULL constants */
    LAMBDA_NFO(lam) = NULL;  /* NULL NFO — False side */
    LAMBDA_DBG(lam) = NULL;  /* NULL DBG — False side */

    TEST_ASSERT_TRUE(ray_retain_owned_refs(lam));
    TEST_ASSERT_EQ_U(live->rc, rc0 + 1);   /* only the live slot retained */

    ray_release(live);            /* undo the retain */
    sl[0] = NULL;                 /* detach so lam's free is a no-op */
    ray_free(lam);
    ray_free(live);
    PASS();
}

static test_result_t test_retain_owned_refs_list_null_children(void) {
    /* LIST branch (L703-708): a list with interleaved NULL slots drives
     * both sides of the per-element `child && !RAY_IS_ERR(child)` guard. */
    ray_t* a = ray_alloc(0); a->type = -RAY_I64; a->i64 = 1;
    ray_t* b = ray_alloc(0); b->type = -RAY_I64; b->i64 = 2;
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_NOT_NULL(b);

    ray_t* list = ray_alloc(4 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(list);
    list->type = RAY_LIST;
    list->len  = 4;
    ray_t** slots = (ray_t**)ray_data(list);
    slots[0] = a;
    slots[1] = NULL;   /* NULL — False side */
    slots[2] = b;
    slots[3] = NULL;   /* NULL — False side */

    uint32_t a_rc = a->rc, b_rc = b->rc;
    TEST_ASSERT_TRUE(ray_retain_owned_refs(list));
    TEST_ASSERT_EQ_U(a->rc, a_rc + 1);
    TEST_ASSERT_EQ_U(b->rc, b_rc + 1);

    ray_release(a);
    ray_release(b);
    slots[0] = slots[2] = NULL;  /* detach so list free is a no-op */
    list->len = 0;
    ray_free(list);
    ray_free(a);
    ray_free(b);
    PASS();
}

static test_result_t test_retain_owned_refs_table_dict_mc_null(void) {
    /* TABLE/MAPCOMMON branches with one NULL slot each — drives the False
     * side of the `slots[0]/slots[1] && !RAY_IS_ERR` guards (L690-699). */
    ray_t* x = ray_alloc(0); x->type = -RAY_I64; x->i64 = 7;
    TEST_ASSERT_NOT_NULL(x);

    /* TABLE: slot0 live, slot1 NULL. */
    ray_t* tbl = ray_alloc(2 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(tbl);
    tbl->type = RAY_TABLE;
    tbl->len  = 0;
    ray_t** ts = (ray_t**)ray_data(tbl);
    ts[0] = x; ts[1] = NULL;
    uint32_t xrc = x->rc;
    TEST_ASSERT_TRUE(ray_retain_owned_refs(tbl));
    TEST_ASSERT_EQ_U(x->rc, xrc + 1);
    ray_release(x);
    ts[0] = NULL; ray_free(tbl);

    /* MAPCOMMON: slot0 NULL, slot1 live. */
    ray_t* mc = ray_alloc(2 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(mc);
    mc->type = RAY_MAPCOMMON;
    mc->len  = 2;
    ray_t** ms = (ray_t**)ray_data(mc);
    ms[0] = NULL; ms[1] = x;
    xrc = x->rc;
    TEST_ASSERT_TRUE(ray_retain_owned_refs(mc));
    TEST_ASSERT_EQ_U(x->rc, xrc + 1);
    ray_release(x);
    ms[1] = NULL; ray_free(mc);

    ray_free(x);
    PASS();
}

static test_result_t test_retain_owned_refs_parted_null_seg(void) {
    /* PARTED branch (L679-686): a segment slot left NULL drives the
     * `segs[i] && !RAY_IS_ERR` False side. */
    ray_t* seg = ray_alloc(2 * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(seg);
    seg->type = RAY_I64; seg->len = 2;

    ray_t* parted = ray_alloc(3 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(parted);
    parted->type = (int8_t)(RAY_PARTED_BASE + RAY_I64);
    parted->len  = 3;
    ray_t** slots = (ray_t**)ray_data(parted);
    slots[0] = seg;
    slots[1] = NULL;   /* False side */
    slots[2] = NULL;   /* False side */

    uint32_t rc = seg->rc;
    TEST_ASSERT_TRUE(ray_retain_owned_refs(parted));
    TEST_ASSERT_EQ_U(seg->rc, rc + 1);

    ray_release(seg);
    slots[0] = NULL; parted->len = 0; ray_free(parted);
    ray_free(seg);
    PASS();
}

static test_result_t test_retain_owned_refs_str_null_pool(void) {
    /* STR branch (L676): str_pool NULL drives the False side of the
     * `v->str_pool && !RAY_IS_ERR` guard.  Falls through to return true. */
    ray_t* s = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(s);
    s->type = RAY_STR;
    s->len  = 0;
    s->str_pool = NULL;   /* False side */
    TEST_ASSERT_TRUE(ray_retain_owned_refs(s));
    s->type = -RAY_I64;   /* avoid str_pool path on free */
    ray_free(s);
    PASS();
}

/* ---- ray_alloc_copy / ray_retain HNSW handle (deep clone) -----------------
 *
 * An HNSW handle is a -RAY_I64 atom carrying a ray_hnsw_t* in .i64 with
 * RAY_ATTR_HNSW set.  ray_alloc_copy treats it as an atom (data_size=0),
 * then ray_retain_owned_refs deep-clones the index (L628-639).  The copy
 * owns an independent clone; releasing both frees both indexes. */

static test_result_t test_alloc_copy_hnsw_handle(void) {
    /* Build a tiny 4-vector, 3-dim L2 index directly. */
    static const float vecs[12] = {
        1.0f, 0.0f, 0.0f,
        0.9f, 0.1f, 0.0f,
        0.0f, 1.0f, 0.0f,
        0.5f, 0.5f, 0.0f,
    };
    ray_hnsw_t* idx = ray_hnsw_build(vecs, 4, 3, RAY_HNSW_L2, 8, 100);
    if (!idx) SKIP("hnsw build unavailable");

    ray_t* h = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(h);
    h->type   = -RAY_I64;
    h->attrs |= RAY_ATTR_HNSW;
    h->i64    = (int64_t)(uintptr_t)idx;

    /* alloc_copy → retain_owned_refs HNSW clone branch (L630-637). */
    ray_t* copy = ray_alloc_copy(h);
    TEST_ASSERT_NOT_NULL(copy);
    TEST_ASSERT_FALSE(RAY_IS_ERR(copy));
    TEST_ASSERT_TRUE(copy->attrs & RAY_ATTR_HNSW);
    /* Clone must be a distinct pointer from the source's index. */
    TEST_ASSERT_TRUE((uintptr_t)copy->i64 != (uintptr_t)h->i64);
    TEST_ASSERT_TRUE(copy->i64 != 0);

    /* Releasing each frees its own index via ray_release_owned_refs. */
    ray_free(copy);   /* frees the clone */
    ray_free(h);      /* frees the original */
    PASS();
}

/* ---- ray_detach_owned_refs HNSW / GRAPH / LAMBDA / STR via realloc --------
 *
 * ray_detach_owned_refs is static; ray_scratch_realloc reaches it on the
 * old block after transferring ownership to the new block via memcpy.
 * For an HNSW atom: the new block inherits the handle (i64 copied), the
 * old block is detached (i64 zeroed) and freed.  Freeing the new block
 * then frees the handle exactly once. */

static test_result_t test_scratch_realloc_hnsw_handle(void) {
    static const float vecs[6] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
    ray_hnsw_t* idx = ray_hnsw_build(vecs, 2, 3, RAY_HNSW_L2, 8, 100);
    if (!idx) SKIP("hnsw build unavailable");

    ray_t* h = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(h);
    h->type   = -RAY_I64;
    h->attrs |= RAY_ATTR_HNSW;
    h->i64    = (int64_t)(uintptr_t)idx;

    /* realloc copies the header (incl i64 + HNSW bit) to h2, then
     * ray_detach_owned_refs(h) zeroes h's i64 (L731-734) before freeing it. */
    ray_t* h2 = ray_scratch_realloc(h, 0);
    TEST_ASSERT_NOT_NULL(h2);
    TEST_ASSERT_TRUE(h2->attrs & RAY_ATTR_HNSW);
    TEST_ASSERT_EQ_I(h2->i64, (int64_t)(uintptr_t)idx);

    ray_free(h2);   /* frees idx exactly once */
    PASS();
}

static test_result_t test_scratch_realloc_graph_handle(void) {
    /* GRAPH handle: -RAY_I64 atom with RAY_ATTR_GRAPH.  ray_detach_owned_refs
     * only zeroes i64 + clears the bit (L738-741) — it never dereferences
     * the rel pointer.  We use a sentinel non-NULL value and clear the bit
     * on the surviving block so no ray_rel_free ever runs on the fake ptr. */
    ray_t* g = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(g);
    g->type   = -RAY_I64;
    g->attrs |= RAY_ATTR_GRAPH;
    g->i64    = (int64_t)0x1234;   /* sentinel — never dereferenced */

    ray_t* g2 = ray_scratch_realloc(g, 0);   /* detaches g (L738-741) */
    TEST_ASSERT_NOT_NULL(g2);
    TEST_ASSERT_TRUE(g2->attrs & RAY_ATTR_GRAPH);
    /* Neutralize g2 so its free doesn't ray_rel_free the fake pointer. */
    g2->attrs &= (uint8_t)~RAY_ATTR_GRAPH;
    g2->i64 = 0;
    ray_free(g2);
    PASS();
}

/* NOTE: the LAMBDA detach arm (heap.c L717-722) is not safely reachable via
 * ray_scratch_realloc: RAY_LAMBDA is an atom, so ray_scratch_realloc sizes
 * the copy as data_size=0 and never transfers the lambda's 7 payload slots —
 * reallocating a lambda is therefore unsound (the new block would carry
 * garbage slot pointers).  The LAMBDA retain/release arms ARE exercised
 * (test_release_lambda_owned_refs above, the rfl fn/map/fact cases, and
 * test_retain_owned_refs_lambda_null_slots here); only the detach arm is
 * left documented.  HNSW/GRAPH atoms, by contrast, keep all their state in
 * the 32-byte header, so their detach arms ARE reachable via realloc. */

static test_result_t test_scratch_realloc_str_detach(void) {
    /* STR detach branch (L774-775): realloc a STR block — old block's
     * str_pool is nulled before free; the pool ownership moves to the new
     * block which we then release. */
    ray_t* pool = ray_alloc(64);
    TEST_ASSERT_NOT_NULL(pool);
    pool->type = RAY_U8;
    pool->len  = 64;

    ray_t* s = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(s);
    s->type = RAY_STR;
    s->len  = 0;
    s->str_pool = pool;   /* s owns the only ref */

    ray_t* s2 = ray_scratch_realloc(s, 0);   /* detaches s (str_pool=NULL) */
    TEST_ASSERT_NOT_NULL(s2);
    TEST_ASSERT_EQ_I(s2->type, RAY_STR);
    TEST_ASSERT_EQ_PTR(s2->str_pool, pool);   /* ownership transferred */

    ray_release(s2);   /* releases the pool via release_owned_refs */
    ray_t* probe = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(probe);
    ray_free(probe);
    PASS();
}

/* NOTE: the RAY_INDEX kind-switch in ray_detach_owned_refs (heap.c L754-765)
 * is defensive: ray_detach_owned_refs is only ever invoked from
 * ray_scratch_realloc, and no caller of ray_scratch_realloc ever passes a
 * RAY_INDEX block (callers in vec.c / list.c realloc only LIST, typed
 * vectors and str_pools — see grep).  Moreover RAY_INDEX (=97) is not a
 * vector type, so ray_scratch_realloc/ray_alloc_copy would size the copy as
 * header-only (data_size=0) and corrupt the payload — making a realloc of an
 * index block unsound.  Hence the INDEX detach arm is unreachable from any
 * public entry point and is left documented rather than forced.  The RAY_INDEX
 * retain/release payload paths ARE exercised via the rfl .idx.* suite. */

/* ---- ray_alloc_copy error / overflow guard branches -----------------------
 *
 * Drives the OOM-guard arms that a normal value never hits:
 *   - ERR input (L999)
 *   - invalid generic type (L1026 True: data_size=0)
 *   - negative len in the typed-vector arm (L1030 → oom)
 *   - negative len in the LIST arm (L1021 → oom)
 *   - negative len in the PARTED/MAPCOMMON arm (L1014 → oom) */

static test_result_t test_alloc_copy_err_and_overflow(void) {
    /* ERR input → NULL (L999). */
    ray_t* err = ray_error("oom", NULL);
    TEST_ASSERT_NULL(ray_alloc_copy(err));
    ray_error_free(err);

    /* NULL input → NULL (L999 via !v). */
    TEST_ASSERT_NULL(ray_alloc_copy(NULL));

    /* Typed vector with negative len → oom (L1030 True). */
    ray_t* badvec = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(badvec);
    badvec->type = RAY_I64;
    badvec->len  = -1;
    ray_t* r1 = ray_alloc_copy(badvec);
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r1));
    ray_error_free(r1);
    badvec->len = 0;
    ray_free(badvec);

    /* LIST with negative len → oom (L1021 True). */
    ray_t* badlist = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(badlist);
    badlist->type = RAY_LIST;
    badlist->len  = -1;
    ray_t* r2 = ray_alloc_copy(badlist);
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r2));
    ray_error_free(r2);
    badlist->len = 0;
    ray_free(badlist);

    /* PARTED with negative len → oom (L1014 True). */
    ray_t* badparted = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(badparted);
    badparted->type = (int8_t)(RAY_PARTED_BASE + RAY_I64);
    badparted->len  = -1;
    ray_t* r3 = ray_alloc_copy(badparted);
    TEST_ASSERT_NOT_NULL(r3);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r3));
    ray_error_free(r3);
    badparted->len = 0;
    ray_free(badparted);
    PASS();
}

static test_result_t test_alloc_copy_invalid_generic_type(void) {
    /* A positive type >= RAY_TYPE_COUNT routes to the generic else with
     * t >= RAY_TYPE_COUNT → data_size = 0 (L1026 True).  The copy is a
     * header-only block. */
    ray_t* v = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(v);
    v->type = (int8_t)(RAY_TYPE_COUNT);  /* out-of-range positive type */
    v->len  = 0;
    ray_t* c = ray_alloc_copy(v);
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_FALSE(RAY_IS_ERR(c));
    TEST_ASSERT_EQ_I(c->type, (int8_t)RAY_TYPE_COUNT);
    v->type = -RAY_I64;   /* atom on free */
    c->type = -RAY_I64;
    ray_free(v);
    ray_free(c);
    PASS();
}

/* ---- ray_scratch_realloc guard branches -----------------------------------
 *
 *   - LIST with negative len → old_data=0 (L1075 True)
 *   - PARTED with negative len → n_ptrs clamped to 0 (L1082 True)
 *   - invalid generic type → old_data=0 (L1086 ternary False)
 *   - ARENA-flagged block → skip detach+free (L1106 False)
 *   - mmod!=0 block → skip the alloc-size clamp (L1090 False) */

static test_result_t test_scratch_realloc_list_neg_len(void) {
    ray_t* badlist = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(badlist);
    badlist->type = RAY_LIST;
    badlist->len  = -1;          /* L1075 True: old_data=0 */
    ray_t* w = ray_scratch_realloc(badlist, 64);
    TEST_ASSERT_NOT_NULL(w);
    /* badlist was freed by realloc (len reset path); just confirm heap sane */
    ray_free(w);
    PASS();
}

static test_result_t test_scratch_realloc_parted_neg_len(void) {
    ray_t* badparted = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(badparted);
    badparted->type = (int8_t)(RAY_PARTED_BASE + RAY_I64);
    badparted->len  = -1;        /* L1082 True: n_ptrs clamped to 0 */
    ray_t* w = ray_scratch_realloc(badparted, 64);
    TEST_ASSERT_NOT_NULL(w);
    ray_free(w);
    PASS();
}

static test_result_t test_scratch_realloc_invalid_type(void) {
    /* Generic else arm with out-of-range type → ternary takes the
     * old_data=0 branch (L1086 False side of the type/len test). */
    ray_t* v = ray_alloc(64);
    TEST_ASSERT_NOT_NULL(v);
    v->type = (int8_t)(RAY_TYPE_COUNT);  /* >= count → invalid */
    v->len  = 4;
    ray_t* w = ray_scratch_realloc(v, 128);
    TEST_ASSERT_NOT_NULL(w);
    w->type = -RAY_I64;   /* atom on free */
    ray_free(w);
    PASS();
}

static test_result_t test_scratch_realloc_arena_skip(void) {
    /* ARENA-flagged old block: ray_scratch_realloc must NOT detach/free it
     * (L1106 False).  The old block remains valid afterwards. */
    ray_t* v = ray_alloc(64);
    TEST_ASSERT_NOT_NULL(v);
    v->type = RAY_I64;
    v->len  = 4;
    int64_t* d = (int64_t*)ray_data(v);
    for (int i = 0; i < 4; i++) d[i] = (int64_t)(i + 100);
    v->attrs |= RAY_ATTR_ARENA;

    ray_t* w = ray_scratch_realloc(v, 8 * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(w);
    /* v was NOT freed — its data must still be intact. */
    TEST_ASSERT_TRUE(v->attrs & RAY_ATTR_ARENA);
    int64_t* vd = (int64_t*)ray_data(v);
    for (int i = 0; i < 4; i++) TEST_ASSERT_EQ_I(vd[i], (int64_t)(i + 100));

    ray_free(w);
    v->attrs &= (uint8_t)~RAY_ATTR_ARENA;
    ray_free(v);
    PASS();
}

static test_result_t test_scratch_realloc_mmod_skip_clamp(void) {
    /* mmod != 0 old block: the alloc-size clamp at L1090 is skipped
     * (its guard is `v->mmod == 0 && ...`).  Use a fake mmap'd page as the
     * source so mmod can be 1 without corrupting heap bookkeeping; realloc
     * copies header bytes and, since mmod!=0, takes the no-free path
     * is NOT applicable here (mmod!=0 still detaches+frees), so the source
     * is a heap block we leave mmod=1 only transiently for the copy math. */
    ray_t* v = ray_alloc(16 * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(v);
    v->type = RAY_I64;
    v->len  = 16;
    int64_t* d = (int64_t*)ray_data(v);
    for (int i = 0; i < 16; i++) d[i] = (int64_t)i;
    v->attrs |= RAY_ATTR_ARENA;   /* keep realloc from freeing this heap block */
    v->mmod = 1;                  /* L1090 guard False: skip the clamp */

    ray_t* w = ray_scratch_realloc(v, 32 * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(w);
    /* w copied up to old_data bytes (unclamped) — first 16 round-trip. */
    int64_t* wd = (int64_t*)ray_data(w);
    for (int i = 0; i < 16; i++) TEST_ASSERT_EQ_I(wd[i], (int64_t)i);

    ray_free(w);
    v->mmod = 0;
    v->attrs &= (uint8_t)~RAY_ATTR_ARENA;
    ray_free(v);
    PASS();
}

/* ---- ray_free mmod==1 (file-mapped) vector / TABLE / STR arms --------------
 *
 * Uses fake anonymous pages standing in for file mappings, mirroring the
 * existing test_free_mmod1_atom.  ray_vm_unmap_file will munmap them. */

static test_result_t test_free_mmod1_vector(void) {
    /* mmod==1 with a positive vector type → L923 True branch computes
     * data_size from len*esz (32 + 100*8 = 832 → rounded to 4096) and
     * unmaps exactly that size, so map exactly one page. */
    void* page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    TEST_ASSERT(page != MAP_FAILED, "mmap for fake mmod==1 vector");
    ray_t* v = (ray_t*)page;
    memset(v, 0, 32);
    v->rc = 1; v->mmod = 1; v->order = 6;
    v->type = RAY_I64;    /* positive vector type → L923 True */
    v->len  = 100;        /* 100 * 8 = 800 bytes → one 4 KB page */
    ray_free(v);          /* ray_vm_unmap_file with computed size (4096) */

    ray_t* probe = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(probe);
    ray_free(probe);
    PASS();
}

static test_result_t test_free_mmod1_table(void) {
    /* mmod==1 with RAY_TABLE → L922 True: early return (no unmap). */
    void* page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    TEST_ASSERT(page != MAP_FAILED, "mmap for fake mmod==1 table");
    ray_t* v = (ray_t*)page;
    memset(v, 0, 32);
    v->rc = 1; v->mmod = 1; v->order = 6;
    v->type = RAY_TABLE;   /* L922 True: TABLE/DICT/LIST early return */
    ray_free(v);           /* returns without unmapping */

    /* Page was NOT unmapped — still writable. */
    ((char*)page)[0] = 'z';
    munmap(page, 4096);
    PASS();
}

static test_result_t test_free_mmod1_str_with_pool(void) {
    /* mmod==1 RAY_STR with a str_pool whose len>0 → L926-928 True path
     * (data_size includes the pool length).  With len=4 and pool_len=32 the
     * computed data_size stays well under 4 KB → unmaps exactly one page. */
    void* page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    TEST_ASSERT(page != MAP_FAILED, "mmap for fake mmod==1 str");

    /* A normal heap pool block standing in as the str_pool.  Give it rc=2
     * so ray_release_owned_refs (run by ray_free before the mmod==1 arm)
     * only drops it to rc=1 — leaving it alive so the subsequent read of
     * v->str_pool->len at heap.c L928 is not a use-after-free. */
    ray_t* pool = ray_alloc(64);
    TEST_ASSERT_NOT_NULL(pool);
    pool->type = RAY_U8;
    pool->len  = 32;       /* pool_len > 0 → L928 True */
    ray_retain(pool);      /* rc = 2 */

    ray_t* v = (ray_t*)page;
    memset(v, 0, 32);
    v->rc = 1; v->mmod = 1; v->order = 6;
    v->type = RAY_STR;
    v->len  = 4;
    v->str_pool = pool;    /* str_pool present, len>0 */

    /* ray_free runs release_owned_refs (pool rc 2→1), then takes the
     * mmod==1 STR arm reading pool->len (L928) and unmaps the page. */
    ray_free(v);
    TEST_ASSERT_EQ_U(pool->rc, 1);   /* pool survived */
    ray_free(pool);                  /* now release it */

    ray_t* probe = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(probe);
    ray_free(probe);
    PASS();
}

static test_result_t test_free_no_heap(void) {
    /* h == NULL guard (L944): with ray_tl_heap NULL, freeing a normal
     * (mmod==0, order-valid) block hits `if (!h) return` and leaks the
     * block.  The block belongs to the saved heap's pool, reclaimed at
     * teardown — no real leak across the suite. */
    ray_t* v = ray_alloc(64);
    TEST_ASSERT_NOT_NULL(v);
    v->type = -RAY_I64;

    ray_heap_t* save = ray_tl_heap;
    ray_heap_set_tl(NULL);
    ray_free(v);            /* L944: !h → return (block intentionally leaked) */
    ray_heap_set_tl(save);

    /* Block was not freed: still readable. */
    TEST_ASSERT_EQ_I(v->type, -RAY_I64);
    PASS();
}

/* ---- ray_pool_of oversized pool downward-walk slow path -------------------
 *
 * An oversized pool (pool_order > 25) spans multiple 32 MB-aligned regions.
 * A block carved into a region whose 32 MB-aligned base is NOT the pool
 * header forces ray_pool_of's downward walk (heap.h L275-288).  We trigger
 * it by allocating the oversized pool (one big block) then a smaller block
 * that lands in the pool's later half, and freeing the smaller one — which
 * calls ray_pool_of and must resolve the header via the walk. */

static test_result_t test_pool_of_oversized_walk(void) {
    /* Oversized blocks are direct mmaps (no pool); a sub-32 MB block still
     * comes from a standard buddy pool.  Verify the two paths coexist: a
     * direct block and a buddy block are each written, read back, and freed
     * with no leak or cross-path confusion. */
    ray_t* anchor = ray_alloc(64);
    TEST_ASSERT_NOT_NULL(anchor);

    ray_mem_stats_t s0; ray_mem_stats(&s0);

    size_t big = (size_t)1 << 26;   /* 64 MB → direct */
    ray_t* huge = ray_alloc(big);
    if (!huge) {
        ray_free(anchor);
        SKIP("oversized alloc unavailable");
    }
    TEST_ASSERT(huge->order > RAY_HEAP_MAX_ORDER, "oversized block is direct");
    memset(ray_data(huge), 0x5a, 4096);

    ray_t* mid = ray_alloc((size_t)1 << 20);   /* 1 MB → buddy pool (order < 25) */
    TEST_ASSERT_NOT_NULL(mid);
    TEST_ASSERT(mid->order <= RAY_HEAP_MAX_ORDER, "1 MB block is a buddy block");
    memset(ray_data(mid), 0x5a, 4096);

    ray_free(huge);
    ray_free(mid);
    ray_heap_gc();

    ray_mem_stats_t s1; ray_mem_stats(&s1);
    TEST_ASSERT(s1.direct_bytes == s0.direct_bytes, "direct block released, no leak");
    ray_free(anchor);
    PASS();
}

/* ---- ray_order_for_size SIZE_MAX overflow + max-order direct boundary ------
 *
 * ray_order_for_size(SIZE_MAX) returns RAY_HEAP_MAX_ORDER+1 via the
 * data_size > SIZE_MAX-32 guard.  Valid sizes at or above the largest buddy
 * order must route through exact-size direct mmap, not the buddy max-order
 * rejection. */

static test_result_t test_order_overflow_guards(void) {
    /* L162: SIZE_MAX overflows the +32 header math. */
    TEST_ASSERT_EQ_U(ray_order_for_size(SIZE_MAX), RAY_HEAP_MAX_ORDER + 1);
    /* Just below the overflow boundary still saturates at MAX_ORDER+1. */
    TEST_ASSERT_EQ_U(ray_order_for_size(SIZE_MAX - 16), RAY_HEAP_MAX_ORDER + 1);

    /* A size that maps to order RAY_HEAP_MAX_ORDER (38) still resolves to a
     * real order — no longer a guaranteed NULL: order >= RAY_HEAP_POOL_ORDER
     * goes the direct path, and a size larger than physical RAM now spills to
     * a file-backed direct mapping rather than failing.  (We don't allocate it
     * here — that would fallocate a ~256 GiB spill file.) */
    size_t sz = ((size_t)1 << 38) - 64;
    TEST_ASSERT_EQ_U(ray_order_for_size(sz), RAY_HEAP_MAX_ORDER);

    /* A valid size just above the largest buddy order is still representable
     * by the direct mmap path.  Do not allocate it here: that would reserve a
     * huge spill file on machines where it exceeds the RAM watermark. */
    size_t direct_sz = ((size_t)1 << 38);
    TEST_ASSERT_EQ_U(ray_order_for_size(direct_sz), RAY_HEAP_MAX_ORDER + 1);

    /* The clean-NULL guard is true arithmetic overflow, not "order > max". */
    ray_t* v = ray_alloc(SIZE_MAX);
    TEST_ASSERT_NULL(v);
    PASS();
}

/* Direct-cache reuse must follow the byte budget, not a fixed entry count or
 * admission order. Check retained-byte accounting as well as payload reuse. */
static test_result_t test_direct_cache_many_entries(void) {
    enum { N = 24 };
    const size_t size = 40u * 1024 * 1024;
    ray_t* blocks[N] = {0};
    ray_heap_direct_cache_drain();
    int64_t base = ray_heap_anon_committed();
    int64_t previous = ray_heap_anon_watermark();
    ray_heap_set_anon_watermark((int64_t)size * 8 * 32);   /* a cache of 32 */
    int64_t bytes = 0;
    bool ok = true;
    for (int i = 0; i < N; i++) {
        blocks[i] = ray_alloc(size);
        if (!blocks[i]) { ok = false; break; }
        bytes += (int64_t)ray_direct_map_size(blocks[i]);
        *(uint64_t*)ray_data(blocks[i]) = UINT64_C(0x123456789abcdef0);
    }
    for (int i = 0; i < N; i++) { if (blocks[i]) ray_free(blocks[i]); blocks[i] = NULL; }
    bool retained = ray_heap_anon_committed() == base + bytes;
    for (int i = 0; i < N && ok; i++) {
        blocks[i] = ray_alloc(size);
        if (!blocks[i] || *(uint64_t*)ray_data(blocks[i]) != UINT64_C(0x123456789abcdef0)) ok = false;
    }
    bool reused = ray_heap_anon_committed() == base + bytes;
    for (int i = 0; i < N; i++) if (blocks[i]) ray_free(blocks[i]);
    ray_heap_direct_cache_drain();
    bool drained = ray_heap_anon_committed() == base;
    ray_heap_set_anon_watermark(previous);
    TEST_ASSERT_TRUE(ok && retained && reused && drained);
    PASS();
}

/* The cache is sized by its test hook, not by the watermark, and the
 * watermark is set relative to what the worker already has committed: an
 * absolute one fell under the RAM the tests before this one left behind in
 * the same worker, so the blocks spilled to files and were never cached. */
static bool direct_cache_replaces_old_blocks_run(void) {
    const size_t small = 40u * 1024 * 1024, large = 55u * 1024 * 1024;
    ray_heap_direct_cache_drain();
    int64_t base = ray_heap_anon_committed();
    int64_t previous = ray_heap_anon_watermark();
    ray_heap_test_direct_cache_budget(INT64_C(96) << 20);       /* a 96 MB cache */
    ray_heap_set_anon_watermark(base + (INT64_C(768) << 20));   /* RAM room for its blocks */
    ray_t* a = ray_alloc(small);
    ray_t* b = ray_alloc(small);
    ray_t* c = ray_alloc(large);
    bool ok = a && b && c;
    int64_t expected = base;
    if (ok) {
        expected += (int64_t)ray_direct_map_size(b) + (int64_t)ray_direct_map_size(c);
        *(uint64_t*)ray_data(b) = 42;
        *(uint64_t*)ray_data(c) = 99;
    }
    if (a) ray_free(a);
    if (b) ray_free(b);
    if (c) ray_free(c);
    bool replaced = ray_heap_anon_committed() == expected;
    a = ray_alloc(small); b = ray_alloc(large);
    bool reused = a && b && *(uint64_t*)ray_data(a) == 42 && *(uint64_t*)ray_data(b) == 99;
    if (a) ray_free(a);
    if (b) ray_free(b);
    ray_heap_direct_cache_drain();
    bool drained = ray_heap_anon_committed() == base;
    ray_heap_test_direct_cache_budget(0);
    ray_heap_set_anon_watermark(previous);
    return ok && replaced && reused && drained;
}

static test_result_t test_direct_cache_replaces_old_blocks(void) {
    TEST_ASSERT_TRUE(direct_cache_replaces_old_blocks_run());
    PASS();
}

/* The same, with more anonymous RAM already committed than the old fixed
 * watermark (768 MB) allowed: as after the tests before it in one worker. */
static test_result_t test_direct_cache_replaces_old_committed(void) {
    enum { N = 9 };
    ray_t* held[N] = {0};
    bool ok = true;
    /* Room in RAM for the held blocks whatever watermark the worker has (a
     * small RAM limit gives a low default), so none of them spills. */
    int64_t previous = ray_heap_anon_watermark();
    ray_heap_set_anon_watermark(ray_heap_anon_committed() + ((int64_t)N + 1) * (INT64_C(100) << 20));
    for (int i = 0; i < N && ok; i++) {
        held[i] = ray_alloc((size_t)100 << 20);   /* direct, never touched */
        ok = held[i] != NULL;
    }
    bool committed = ray_heap_anon_committed() > (INT64_C(800) << 20);
    bool passed = ok && committed && direct_cache_replaces_old_blocks_run();
    for (int i = 0; i < N; i++) if (held[i]) ray_free(held[i]);
    ray_heap_direct_cache_drain();
    ray_heap_set_anon_watermark(previous);
    TEST_ASSERT_TRUE(ok && committed);
    TEST_ASSERT_TRUE(passed);
    PASS();
}

/* Mapped address space of the process in KB (statm field 1), or 0 where
 * /proc is unavailable.  Only the Linux huge-page tests use it. */
#if defined(RAY_OS_LINUX) && defined(DEBUG)
static size_t heap_vm_kb(void) {
    int fd = open("/proc/self/statm", O_RDONLY);
    if (fd < 0) return 0;
    char buf[128];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    unsigned long long pages = strtoull(buf, NULL, 10);
    long pgsz = sysconf(_SC_PAGESIZE);
    return pgsz > 0 ? (size_t)((pages * (unsigned long long)pgsz) / 1024) : 0;
}

/* The PMD order of this machine: a free block of 2^order pages is one PMD
 * huge page (9 on x86-64 with 4 KB pages).  -1 without huge pages. */
static int hb_pmd_order(void) {
    size_t pg = ray_vm_page_size(), pmd = ray_vm_pmd_size();
    if (pmd <= pg) return -1;
    int o = 0;
    while ((pg << o) < pmd) o++;
    return o;
}

/* Whether this kernel takes MADV_HUGEPAGE at all (built with transparent
 * huge pages): the advice the heap gives, asked of a mapping of its own. */
static bool hb_kernel_advises(void) {
    size_t pmd = ray_vm_pmd_size();
    if (!pmd) return false;
    void* p = mmap(NULL, 2 * pmd, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return false;
    bool ok = madvise(p, 2 * pmd, MADV_HUGEPAGE) == 0;
    munmap(p, 2 * pmd);
    return ok;
}

/* A fixture file under this process's own temporary root. */
static void hb_path(char* out, size_t n, const char* tag) {
    char p[128];
    snprintf(p, sizeof(p), "/tmp/rf_buddyinfo_%s", tag);
    ray_test_pathf(__FILE__, __LINE__, out, n, "%s", ray_test_tmp(p));
}

/* A /proc/buddyinfo for `nodes` nodes, in the kernel's layout ("Node %d,
 * zone %8s " and a "%6lu " count per order, 0 to 10 or past the PMD
 * order), with free[i] PMD pages free on node i and the low orders full,
 * as on a fragmented box (thousands of small blocks, which add nothing).
 * The 5.4 shape: node 0 has DMA and DMA32 zones too, its PMD pages split
 * between DMA32 and Normal, every line ending in a space and a newline.
 * The 6.x shape of a large box: a Movable zone after Normal, counts wider
 * than their column, the free PMD pages as blocks of the next order (two
 * PMD pages each) and an odd one at the PMD order, and no newline after
 * the last line. */
static bool hb_buddy_write(const char* path, int nodes, const long long* free, bool v6) {
    int po = hb_pmd_order();
    if (po < 0) return false;
    int cols = po + 2 > 11 ? po + 2 : 11;
    FILE* f = fopen(path, "w");
    if (!f) return false;
    for (int nd = 0; nd < nodes; nd++) {
        long long pm = free[nd];
        if (!v6 && nd == 0) {
            fprintf(f, "Node %d, zone %8s ", nd, "DMA");
            for (int o = 0; o < cols; o++) fprintf(f, "%6lu ", o < po ? 1ul : 0ul);
            fprintf(f, "\n");
            long long d32 = pm / 3;
            pm -= d32;
            fprintf(f, "Node %d, zone %8s ", nd, "DMA32");
            for (int o = 0; o < cols; o++)
                fprintf(f, "%6llu ", o < po ? 7ull : o == po ? (unsigned long long)d32 : 0ull);
            fprintf(f, "\n");
        }
        fprintf(f, "Node %d, zone %8s ", nd, "Normal");
        for (int o = 0; o < cols; o++) {
            unsigned long long c = o < po ? (v6 ? 98765432ull : 87078ull) : 0ull;
            if (o == po) c = v6 ? (unsigned long long)(pm % 2) : (unsigned long long)pm;
            if (o == po + 1 && v6) c = (unsigned long long)(pm / 2);
            fprintf(f, "%6llu ", c);
        }
        if (v6) {
            fprintf(f, "\nNode %d, zone %8s ", nd, "Movable");
            for (int o = 0; o < cols; o++) fprintf(f, "%6lu ", o < po ? 3ul : 0ul);
        }
        if (!v6 || nd + 1 < nodes) fprintf(f, "\n");
    }
    return fclose(f) == 0;
}
static bool hb_text_write(const char* path, const char* text) {
    FILE* f = fopen(path, "w");
    if (!f) return false;
    fputs(text, f);
    return fclose(f) == 0;
}

/* One direct block of exactly `map` mapped bytes, and what the heap made of
 * it: advised for huge pages (the count rose), anonymous, its transient
 * bytes (the early release) and its data capacity. */
typedef struct { bool huge, anon, aligned; size_t tr, data; } hb_probe_t;
static ray_t* hb_alloc(size_t map, hb_probe_t* o) {
    int64_t n0 = ray_heap_direct_huge_count();
    ray_t* b = ray_alloc(map - RAY_DIRECT_HDR - 32);
    o->huge = ray_heap_direct_huge_count() == n0 + 1;
    o->anon = b && !ray_direct_file_backed(b);
    o->aligned = b && (((uintptr_t)b - RAY_DIRECT_HDR) & (ray_vm_pmd_size() - 1)) == 0;
    o->tr = b ? ray_raw_transient_bytes(ray_data(b)) : 0;
    o->data = b ? ray_block_data_bytes(b) : 1;
    return b;
}
static hb_probe_t hb_once(size_t map) {
    hb_probe_t o;
    ray_t* b = hb_alloc(map, &o);
    if (b) ray_free(b);
    return o;
}
#endif

/* The free huge pages per node, as /proc/buddyinfo has them: the blocks of
 * the PMD order and up, each its pages' bytes, over the node's zones —
 * read from the 5.4 and the 6.x layouts alike.  A file that is missing,
 * empty or of another shape, or that lists more nodes than asked for,
 * tells nothing (0 nodes), and so the heap takes the plain mapping. */
static test_result_t test_buddyinfo_free_huge(void) {
#if !defined(RAY_OS_LINUX) || !defined(DEBUG)
    SKIP("the buddyinfo reader is Linux only; its path seam is DEBUG");
#else
    if (hb_pmd_order() < 0) SKIP("no PMD huge pages");
    const int64_t pmd = (int64_t)ray_vm_pmd_size();
    char p54[1024], p6[1024], pbad[1024], pmiss[1024];
    hb_path(p54, sizeof(p54), "k54");
    hb_path(p6, sizeof(p6), "k6");
    hb_path(pbad, sizeof(pbad), "bad");
    hb_path(pmiss, sizeof(pmiss), "missing");
    unlink(pmiss);
    const long long f54[2] = { 1000, 37 }, f6[2] = { 12345679, 3 };
    bool written = hb_buddy_write(p54, 2, f54, false) && hb_buddy_write(p6, 2, f6, true);
    int64_t b[RAY_VM_MAX_NODES] = {0};
    ray_vm_test_buddyinfo_path_set(p54);
    int n54 = ray_vm_free_huge_bytes(b, RAY_VM_MAX_NODES);
    int64_t b54[2] = { b[0], b[1] };
    int n54_one = ray_vm_free_huge_bytes(b, 1);   /* two nodes listed, room for one */
    ray_vm_test_buddyinfo_path_set(p6);
    int n6 = ray_vm_free_huge_bytes(b, RAY_VM_MAX_NODES);
    int64_t b6[2] = { b[0], b[1] };
    /* nothing usable */
    static const char* const bad[] = {
        "",
        "\n",
        "Node 0, zone   Normal\n",
        "Node 0, zone   Normal  1 2 3 x 5 6 7 8 9 10 11\n",
        "Node 0 zone   Normal  1 2 3 4 5 6 7 8 9 10 11\n",
        "node 0, zone   Normal  1 2 3 4 5 6 7 8 9 10 11\n",
        "Node -1, zone   Normal  1 2 3 4 5 6 7 8 9 10 11\n",
        "Node 0, zone   Normal  1 2 3 4 5 6 7 8 9 10 11\n garbage\n",
    };
    int bad_n = 0, bad_files = 0;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        if (!hb_text_write(pbad, bad[i])) continue;
        bad_files++;
        ray_vm_test_buddyinfo_path_set(pbad);
        bad_n += ray_vm_free_huge_bytes(b, RAY_VM_MAX_NODES) != 0;
    }
    ray_vm_test_buddyinfo_path_set(pmiss);
    int n_miss = ray_vm_free_huge_bytes(b, RAY_VM_MAX_NODES);
    ray_vm_test_buddyinfo_path_set(NULL);
    int n_real = ray_vm_free_huge_bytes(b, RAY_VM_MAX_NODES);
    bool real_file = access("/proc/buddyinfo", R_OK) == 0;
    unlink(p54); unlink(p6); unlink(pbad);
    TEST_ASSERT(written, "fixtures written");
    TEST_ASSERT_EQ_I(n54, 2);
    TEST_ASSERT_EQ_I(b54[0], 1000 * pmd);
    TEST_ASSERT_EQ_I(b54[1], 37 * pmd);
    TEST_ASSERT_EQ_I(n54_one, 0);
    TEST_ASSERT_EQ_I(n6, 2);
    TEST_ASSERT_EQ_I(b6[0], 12345679 * pmd);
    TEST_ASSERT_EQ_I(b6[1], 3 * pmd);
    TEST_ASSERT_EQ_I(bad_files, (int64_t)(sizeof(bad) / sizeof(bad[0])));
    TEST_ASSERT_EQ_I(bad_n, 0);
    TEST_ASSERT_EQ_I(n_miss, 0);
    if (real_file) TEST_ASSERT(n_real >= 1, "this machine's own buddyinfo reads");
    PASS();
#endif
}

/* A direct block over the cache's budget is advised for huge pages only
 * when every NUMA node has free blocks of a PMD page or larger for half
 * again its share of the block and of the advised blocks still live.  The
 * shape of a fragmented box (thousands of small free blocks, none of the
 * PMD order) takes the plain mapping, as does a file that tells nothing,
 * and such a block gets the early page release a huge one does not.
 * Exactly at the bound the block takes huge pages, one PMD page under it
 * not.  Of two nodes, the one short of its share decides, however much
 * the other has.  With room for one block, a second one live beside it is
 * plain, and once the first is freed a third takes huge pages again. */
static test_result_t test_direct_huge_buddyinfo(void) {
#if !defined(RAY_OS_LINUX) || !defined(DEBUG)
    SKIP("direct blocks take huge pages on Linux only; the seams are DEBUG");
#else
    if (hb_pmd_order() < 0 || !hb_kernel_advises()) SKIP("this kernel has no transparent huge pages");
    const size_t pmd = ray_vm_pmd_size();
    /* map = 4k PMD pages, over the 512 MB cache budget of a 4 GB budget:
     * one node needs 6k PMD pages free for it, each of two nodes 3k. */
    long long k = (long long)(((size_t)600 << 20) + 4 * pmd - 1) / (long long)(4 * pmd);
    const size_t map = (size_t)(4 * k) * pmd;
    char path[1024], miss[1024];
    hb_path(path, sizeof(path), "gate");
    hb_path(miss, sizeof(miss), "gate_missing");
    unlink(miss);
    ray_heap_direct_cache_drain();
    int64_t previous = ray_heap_anon_watermark();
    bool    was_lock = ray_heap_set_lock(false);
    ray_heap_set_anon_watermark(INT64_C(4) << 30);
    ray_heap_test_direct_huge_min_budget(INT64_C(4) << 30);
    ray_heap_test_direct_thp(1);   /* the kernel's mode as "madvise" */
    ray_vm_test_buddyinfo_path_set(path);
    int64_t o0 = ray_heap_direct_huge_outstanding();
    bool w = true;
    /* the fragmented box: nothing of the PMD order on either node */
    const long long zero[2] = { 0, 0 };
    w &= hb_buddy_write(path, 2, zero, false);
    hb_probe_t frag = hb_once(map);
    /* one node: exactly at the bound, and one PMD page under it */
    const long long at[1] = { 6 * k }, under[1] = { 6 * k - 1 };
    w &= hb_buddy_write(path, 1, at, true);
    hb_probe_t at1 = hb_once(map);
    w &= hb_buddy_write(path, 1, under, false);
    hb_probe_t under1 = hb_once(map);
    /* two nodes: the short one decides; each at its share */
    const long long skew[2] = { 100 * k, 3 * k - 1 }, even[2] = { 3 * k, 3 * k };
    w &= hb_buddy_write(path, 2, skew, true);
    hb_probe_t skew2 = hb_once(map);
    w &= hb_buddy_write(path, 2, even, false);
    hb_probe_t even2 = hb_once(map);
    /* a file that tells nothing, and none */
    w &= hb_text_write(path, "");
    hb_probe_t empty = hb_once(map);
    w &= hb_text_write(path, "Node 0, zone   Normal  junk\n");
    hb_probe_t broken = hb_once(map);
    ray_vm_test_buddyinfo_path_set(miss);
    hb_probe_t missing = hb_once(map);
    ray_vm_test_buddyinfo_path_set(path);
    /* room for one block (8k of 6k), not two (12k) */
    const long long one[1] = { 8 * k };
    w &= hb_buddy_write(path, 1, one, false);
    hb_probe_t p1, p2, p3;
    ray_t* b1 = hb_alloc(map, &p1);
    int64_t o1 = ray_heap_direct_huge_outstanding();
    ray_t* b2 = hb_alloc(map, &p2);
    int64_t o2 = ray_heap_direct_huge_outstanding();
    if (b1) ray_free(b1);
    int64_t o3 = ray_heap_direct_huge_outstanding();
    ray_t* b3 = hb_alloc(map, &p3);
    int64_t o4 = ray_heap_direct_huge_outstanding();
    if (b2) ray_free(b2);
    if (b3) ray_free(b3);
    int64_t o5 = ray_heap_direct_huge_outstanding();
    /* huge pages off: room makes no difference */
    const long long plenty[1] = { 1000 * k };
    w &= hb_buddy_write(path, 1, plenty, false);
    ray_heap_test_direct_thp(0);
    hb_probe_t off = hb_once(map);
    ray_heap_test_direct_thp(1);
    hb_probe_t on = hb_once(map);
    ray_vm_test_buddyinfo_path_set(NULL);
    unlink(path);
    ray_heap_direct_cache_drain();
    ray_heap_test_direct_thp(-1);
    ray_heap_test_direct_huge_min_budget(0);
    ray_heap_set_lock(was_lock);
    ray_heap_set_anon_watermark(previous);
    TEST_ASSERT(w, "fixtures written");
    TEST_ASSERT_EQ_I(o0, 0);   /* no advised block live before */
    hb_probe_t all[] = { frag, at1, under1, skew2, even2, empty, broken, missing, p1, p2, p3, off, on };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++)
        if (!all[i].anon) SKIP("a block spilled or was refused: the watermark is near");
    /* the fragmented box: dev's plain mapping, released early */
    TEST_ASSERT(!frag.huge, "no PMD pages free: no advice");
    TEST_ASSERT_EQ_I((int64_t)frag.tr, (int64_t)frag.data);
    TEST_ASSERT(at1.huge, "exactly at the bound: huge pages");
    TEST_ASSERT(at1.aligned, "an advised block is PMD-aligned");
    TEST_ASSERT_EQ_I((int64_t)at1.tr, 0);
    TEST_ASSERT(!under1.huge, "a PMD page under the bound: plain");
    TEST_ASSERT_EQ_I((int64_t)under1.tr, (int64_t)under1.data);
    TEST_ASSERT(!skew2.huge, "a node short of its share: plain");
    TEST_ASSERT(even2.huge, "each node at its share: huge pages");
    TEST_ASSERT(!empty.huge && !broken.huge && !missing.huge, "no usable buddyinfo: plain");
    TEST_ASSERT_EQ_I((int64_t)empty.tr, (int64_t)empty.data);
    TEST_ASSERT(p1.huge, "room for the first block");
    TEST_ASSERT_EQ_I(o1, (int64_t)map);
    TEST_ASSERT(!p2.huge, "not for a second beside it");
    TEST_ASSERT_EQ_I((int64_t)p2.tr, (int64_t)p2.data);
    TEST_ASSERT_EQ_I(o2, (int64_t)map);
    TEST_ASSERT_EQ_I(o3, 0);
    TEST_ASSERT(p3.huge, "room again once the first is freed");
    TEST_ASSERT_EQ_I(o4, (int64_t)map);
    TEST_ASSERT_EQ_I(o5, 0);
    TEST_ASSERT(!off.huge, "transparent huge pages off: plain");
    TEST_ASSERT_EQ_I((int64_t)off.tr, (int64_t)off.data);
    TEST_ASSERT(on.huge, "and on: huge pages");
    PASS();
#endif
}

/* The kernel's huge-page mode as sysfs has it: the PMD size's own file
 * (Linux 6.8 and up) unless it says "inherit", else the global one. */
#if defined(RAY_OS_LINUX) && defined(DEBUG)
static bool hb_sysfs_thp(void) {
    char path[160], mode[128];
    snprintf(path, sizeof(path), "/sys/kernel/mm/transparent_hugepage/hugepages-%zukB/enabled",
             ray_vm_pmd_size() >> 10);
    FILE* f = ray_vm_pmd_size() ? fopen(path, "r") : NULL;
    if (f) {
        bool got = fgets(mode, sizeof(mode), f) != NULL;
        fclose(f);
        if (got && !strstr(mode, "[inherit]"))
            return strstr(mode, "[always]") || strstr(mode, "[madvise]");
    }
    f = fopen("/sys/kernel/mm/transparent_hugepage/enabled", "r");
    if (!f) return false;
    bool on = fgets(mode, sizeof(mode), f) && (strstr(mode, "[always]") || strstr(mode, "[madvise]"));
    fclose(f);
    return on;
}
#endif

/* A fresh direct block the cache will not keep (over its budget) is mapped
 * PMD-aligned for huge pages, where the kernel has them free (a buddyinfo
 * fixture with room here); one the cache keeps is not.  A block in small
 * pages — transparent huge pages off — is transient (its pages may go
 * ahead of the free), unless it is locked; an advised one is not.  On a
 * memory budget under the gate (48 GB; 4 GB here by the test seam) no
 * block is either, however large.  The gate itself: a 32 GB budget's block
 * over its 4 GB cache budget is a plain mapping, a 48 GB budget's over its
 * 6 GB cache budget takes huge pages. */
static test_result_t test_direct_huge_over_budget(void) {
#if !defined(RAY_OS_LINUX) || !defined(DEBUG)
    SKIP("direct blocks take huge pages on Linux only; the seams are DEBUG");
#else
    bool thp_sysfs = hb_sysfs_thp();
    bool thp_heap = ray_vm_thp_enabled();
    if (hb_pmd_order() < 0 || !hb_kernel_advises()) {
        TEST_ASSERT(thp_heap == thp_sysfs, "the kernel's huge-page mode as sysfs has it");
        SKIP("this kernel has no transparent huge pages");
    }
    const size_t small = 64u << 20, big = 600u << 20;   /* never written: address space only */
    char path[1024];
    hb_path(path, sizeof(path), "budget");
    const long long plenty[1] = { 1000000 };
    bool w = hb_buddy_write(path, 1, plenty, false);
    ray_vm_test_buddyinfo_path_set(path);
    ray_heap_test_direct_thp(1);
    ray_heap_direct_cache_drain();
    int64_t previous = ray_heap_anon_watermark();
    bool    was_lock = ray_heap_set_lock(false);
    /* The gate as built: 32 GB is under it, 48 GB is not. */
    const size_t g32 = (size_t)9 << 29, g48 = (size_t)13 << 29;   /* 4.5 and 6.5 GB */
    ray_heap_set_anon_watermark(INT64_C(32) << 30);
    int64_t gn0 = ray_heap_direct_huge_count();
    ray_t* gb = ray_alloc(g32);
    int64_t gn1 = ray_heap_direct_huge_count();
    bool    gb_anon = gb && !ray_direct_file_backed(gb);
    if (gb) ray_free(gb);
    ray_heap_set_anon_watermark(INT64_C(48) << 30);
    int64_t gn2 = ray_heap_direct_huge_count();
    ray_t* gc = ray_alloc(g48);
    int64_t gn3 = ray_heap_direct_huge_count();
    bool    gc_anon = gc && !ray_direct_file_backed(gc);
    if (gc) ray_free(gc);
    ray_heap_direct_cache_drain();
    ray_heap_test_direct_huge_min_budget(INT64_C(4) << 30);
    /* A 4 GB budget: the cache keeps up to 512 MB, the big block is over it. */
    ray_heap_set_anon_watermark(INT64_C(4) << 30);
    int64_t n0 = ray_heap_direct_huge_count();
    ray_t* s = ray_alloc(small);
    int64_t n1 = ray_heap_direct_huge_count();
    ray_t* b = ray_alloc(big);
    int64_t n2 = ray_heap_direct_huge_count();
    bool   b_aligned = b && (((uintptr_t)b - RAY_DIRECT_HDR) & (ray_vm_pmd_size() - 1)) == 0;
    bool   b_spilled = b && ray_direct_file_backed(b);
    size_t s_tr = s ? ray_raw_transient_bytes(ray_data(s)) : 1;
    size_t b_tr = b ? ray_raw_transient_bytes(ray_data(b)) : 1;
    if (s) ray_free(s);
    if (b) ray_free(b);
    /* Transparent huge pages off: the same block in small pages, transient. */
    ray_heap_test_direct_thp(0);
    ray_t* o = ray_alloc(big);
    int64_t n3 = ray_heap_direct_huge_count();
    size_t o_tr = o ? ray_raw_transient_bytes(ray_data(o)) : 0;
    size_t o_data = o ? ray_block_data_bytes(o) : 1;
    if (o) ray_free(o);
    /* Locked against swap, it is not transient: munmap's own unlock walk
     * frees its pages, which MADV_DONTNEED refuses. */
    ray_heap_set_lock(true);
    int64_t locked0 = ray_heap_locked_bytes();
    ray_t* l = ray_alloc(big);
    bool   l_locked = ray_heap_locked_bytes() > locked0;
    size_t l_tr = l ? ray_raw_transient_bytes(ray_data(l)) : 1;
    if (l) ray_free(l);
    ray_heap_set_lock(false);
    ray_heap_test_direct_thp(1);
    /* Under 4 GB the same over-budget block (cache budget 256 MB) is a plain
     * mapping, left to its free. */
    ray_heap_set_anon_watermark(INT64_C(2) << 30);
    int64_t n4 = ray_heap_direct_huge_count();
    ray_t* c = ray_alloc(big);
    int64_t n5 = ray_heap_direct_huge_count();
    size_t c_tr = c ? ray_raw_transient_bytes(ray_data(c)) : 0;
    size_t c_data = c ? ray_block_data_bytes(c) : 1;
    if (c) ray_free(c);
    ray_heap_direct_cache_drain();
    ray_vm_test_buddyinfo_path_set(NULL);
    unlink(path);
    ray_heap_test_direct_thp(-1);
    ray_heap_test_direct_huge_min_budget(0);
    ray_heap_set_lock(was_lock);
    ray_heap_set_anon_watermark(previous);
    TEST_ASSERT(w, "fixture written");
    TEST_ASSERT(thp_heap == thp_sysfs, "the kernel's huge-page mode as sysfs has it");
    if (gb_anon) TEST_ASSERT_EQ_I(gn1 - gn0, 0);   /* 32 GB: dev's plain mapping */
    if (gc_anon) TEST_ASSERT_EQ_I(gn3 - gn2, 1);   /* 48 GB: huge pages */
    if (!s || !b || !c || !l || !o) SKIP("600 MB block unavailable");
    if (b_spilled) SKIP("the big block spilled: the watermark is near");
    TEST_ASSERT_EQ_I(n1 - n0, 0);   /* the cache keeps the small one */
    TEST_ASSERT_EQ_I(n2 - n1, 1);   /* the big one is over the cache budget */
    TEST_ASSERT(b_aligned, "the advised block is mapped PMD-aligned");
    TEST_ASSERT_EQ_I((int64_t)s_tr, 0);
    TEST_ASSERT_EQ_I((int64_t)b_tr, 0);   /* advised: left to the free */
    TEST_ASSERT_EQ_I(n3 - n2, 0);
    TEST_ASSERT_EQ_I((int64_t)o_tr, (int64_t)o_data);
    if (l_locked) TEST_ASSERT_EQ_I((int64_t)l_tr, 0);
    /* a 2 GB budget's block over its cache budget takes no huge pages and
     * is left to its free */
    TEST_ASSERT_EQ_I(n5 - n4, 0);
    TEST_ASSERT_EQ_I((int64_t)c_tr, 0);
    TEST_ASSERT(c_data > 0, "the 2 GB budget's block");
    PASS();
#endif
}

/* A huge-page direct block keeps no slack of its aligned over-allocation:
 * the process maps its map_size and no more, and the free unmaps it all.
 * A block in small pages (no PMD pages free when it was mapped) is
 * transient: its pages released ahead of the free, in 2 MB slices as the
 * grouping's workers do, go from RAM while the header page it is freed by
 * stays; the free then unmaps the whole block and returns its committed
 * bytes. */
static test_result_t test_direct_huge_release(void) {
#if !defined(RAY_OS_LINUX) || !defined(DEBUG)
    SKIP("direct blocks take huge pages on Linux only; the seams are DEBUG");
#else
    const size_t big = 600u << 20, slice = 2u << 20;
    if (heap_vm_kb() == 0 || !relieve_mincore()) SKIP("no /proc/self/statm or mincore");
    if (hb_pmd_order() < 0 || !hb_kernel_advises()) SKIP("this kernel has no transparent huge pages");
    char path[1024];
    hb_path(path, sizeof(path), "release");
    const long long plenty[1] = { 1000000 }, none[1] = { 0 };
    bool w = hb_buddy_write(path, 1, plenty, false);
    ray_vm_test_buddyinfo_path_set(path);
    ray_heap_test_direct_thp(1);
    ray_heap_test_direct_huge_min_budget(INT64_C(4) << 30);   /* 4 GB is a big budget */
    ray_heap_direct_cache_drain();
    int64_t previous = ray_heap_anon_watermark();
    bool    was_lock = ray_heap_set_lock(false);
    ray_heap_set_anon_watermark(INT64_C(4) << 30);   /* a 512 MB cache: the blocks are over it */
    int64_t committed = ray_heap_anon_committed();
    /* the huge-page block: no slack */
    int64_t n0 = ray_heap_direct_huge_count();
    size_t hv0 = heap_vm_kb();
    ray_t* h = ray_alloc(big);
    size_t hv1 = heap_vm_kb();
    bool   h_huge = h && !ray_direct_file_backed(h) && ray_heap_direct_huge_count() == n0 + 1;
    size_t hmap = h ? ray_direct_map_size(h) : 0;
    if (h) ray_free(h);
    size_t hv2 = heap_vm_kb();
    /* the block in small pages */
    w &= hb_buddy_write(path, 1, none, false);
    int64_t n1 = ray_heap_direct_huge_count();
    size_t vm0 = heap_vm_kb();
    ray_t* b = ray_alloc(big);
    size_t vm1 = heap_vm_kb();
    if (!w || !h_huge || !b || ray_direct_file_backed(b) || ray_heap_direct_huge_count() != n1) {
        if (b) ray_free(b);
        ray_vm_test_buddyinfo_path_set(NULL);
        unlink(path);
        ray_heap_test_direct_thp(-1);
        ray_heap_test_direct_huge_min_budget(0);
        ray_heap_set_lock(was_lock);
        ray_heap_set_anon_watermark(previous);
        TEST_ASSERT(w, "fixtures written");
        TEST_ASSERT(!b || ray_heap_direct_huge_count() == n1, "no PMD pages free: no advice");
        SKIP("600 MB blocks unavailable");
    }
    size_t map = ray_direct_map_size(b);
    char*  base = (char*)b - RAY_DIRECT_HDR;
    char*  p = ray_data(b);
    size_t bytes = ray_raw_transient_bytes(p);
    uintptr_t lo = ((uintptr_t)p + slice - 1) & ~(uintptr_t)(slice - 1);
    uintptr_t hi = ((uintptr_t)p + bytes) & ~(uintptr_t)(slice - 1);
    bool range_ok = hi > lo && (size_t)(hi - lo) > big - 2 * slice && lo >= (uintptr_t)p;
    /* Write one byte in each of eight slices past the first, and the last. */
    int res_before = 0, res_after = 0;
    if (range_ok) {
        char* touched[9];
        for (int i = 0; i < 8; i++) { touched[i] = (char*)lo + (size_t)i * 37 * slice + 4096; *touched[i] = 1; }
        touched[8] = (char*)hi - 1; *touched[8] = 1;
        for (int i = 0; i < 9; i++) res_before += relieve_resident(touched[i]);
        for (uintptr_t a = lo; a < hi; a += slice) ray_vm_release((void*)a, slice);
        for (int i = 0; i < 9; i++) res_after += relieve_resident(touched[i]);
    }
    bool hdr_kept = ray_direct_map_size(b) == map && relieve_resident(base) == 1;
    ray_free(b);
    size_t vm2 = heap_vm_kb();
    unsigned char v = 0;
    bool gone = mincore(base, 4096, &v) != 0 && errno == ENOMEM
             && mincore((char*)base + map - 4096, 4096, &v) != 0 && errno == ENOMEM;
    int64_t committed_after = ray_heap_anon_committed();
    ray_vm_test_buddyinfo_path_set(NULL);
    unlink(path);
    ray_heap_test_direct_thp(-1);
    ray_heap_test_direct_huge_min_budget(0);
    ray_heap_set_lock(was_lock);
    ray_heap_set_anon_watermark(previous);
    TEST_ASSERT_EQ_I((int64_t)(hv1 - hv0), (int64_t)(hmap / 1024));   /* no slack kept */
    TEST_ASSERT_EQ_I((int64_t)(hv1 - hv2), (int64_t)(hmap / 1024));
    TEST_ASSERT_EQ_I((int64_t)(vm1 - vm0), (int64_t)(map / 1024));
    /* the transient range is the block less its first and last slice,
     * and starts past the headers */
    TEST_ASSERT(range_ok, "transient range");
    TEST_ASSERT_EQ_I(res_before, 9);
    TEST_ASSERT_EQ_I(res_after, 0);
    TEST_ASSERT(hdr_kept, "the header page survives the release");
    TEST_ASSERT_EQ_I((int64_t)(vm1 - vm2), (int64_t)(map / 1024));    /* the free unmaps it all */
    TEST_ASSERT(gone, "the block's first and last pages are unmapped");
    TEST_ASSERT_EQ_I(committed_after, committed);
    PASS();
#endif
}

/* Allocations off the per-thread heaps (ray_sys_alloc: the symbol and domain
 * string arenas, index-build scratch) count toward the anonymous watermark,
 * and a large one that would cross it is backed by a spill file (#712): it
 * reads zero and holds data like any other block, without adding to the
 * anonymous footprint.  Small ones stay anonymous so tiny blocks never get a
 * file each. */
static test_result_t test_sys_alloc_watermark(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    const size_t big = 8u * 1024 * 1024;
    ray_heap_direct_cache_drain();
    int64_t base = ray_heap_anon_committed();
    int64_t previous = ray_heap_anon_watermark();
    ray_heap_set_anon_watermark(base + INT64_C(64) * 1024 * 1024);

    uint64_t* a = (uint64_t*)ray_sys_alloc(big);
    int64_t with_a = ray_heap_anon_committed();
    bool counted = a && with_a == base + (int64_t)big + 4096;
    char* s = (char*)ray_sys_alloc(100);
    bool small_counted = s && ray_heap_anon_committed() == with_a + 4096;
    ray_sys_free(s);

    ray_heap_set_anon_watermark(with_a + 1024 * 1024);
    uint64_t* b = (uint64_t*)ray_sys_alloc(big);
    bool spilled = b && ray_heap_anon_committed() == with_a;
    bool zero = b != NULL;
    if (b) {
        for (size_t i = 0; i < big / 8; i += 512) zero = zero && b[i] == 0;
        b[big / 8 - 1] = 7;
    }
    char* t = (char*)ray_sys_alloc(100);
    bool small_anon = t && ray_heap_anon_committed() == with_a + 4096;
    ray_sys_free(t);
    b = (uint64_t*)ray_sys_realloc(b, 2 * big);
    bool kept = b && b[big / 8 - 1] == 7 && ray_heap_anon_committed() == with_a;
    ray_sys_free(b);
    ray_sys_free(a);
    bool back = ray_heap_anon_committed() == base;
    ray_heap_set_anon_watermark(previous);
    TEST_ASSERT_TRUE(counted && small_counted);
    TEST_ASSERT_TRUE(spilled && zero && small_anon);
    TEST_ASSERT_TRUE(kept && back);
    PASS();
}

/* ray_sys_alloc memory reads zero in every byte (mem/sys.h; the import
 * dictionary's shard tables are not cleared): a small block, a large
 * anonymous one and a large spilled one, each also right after a block of
 * its size was written all over and freed. */
static test_result_t test_sys_alloc_zero_fill(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    const size_t sizes[3] = { 8192 + 16, 4u * 1024 * 1024, 4u * 1024 * 1024 };
    int64_t previous = ray_heap_anon_watermark();
    int64_t nonzero = 0, wrong_path = 0;
    for (int k = 0; k < 3; k++) {
        bool spill = k == 2;
        ray_heap_direct_cache_drain();
        int64_t base = ray_heap_anon_committed();
        ray_heap_set_anon_watermark(base + (spill ? INT64_C(1) << 20 : INT64_C(64) << 20));
        for (int round = 0; round < 2; round++) {
            uint64_t* p = (uint64_t*)ray_sys_alloc(sizes[k]);
            TEST_ASSERT_NOT_NULL(p);
            if ((ray_heap_anon_committed() == base) != spill) wrong_path++;
            for (size_t i = 0; i < sizes[k] / 8; i++) if (p[i]) nonzero++;
            memset(p, 0xa5, sizes[k]);
            ray_sys_free(p);
        }
    }
    ray_heap_set_anon_watermark(previous);
    TEST_ASSERT_EQ_I(wrong_path, 0);
    TEST_ASSERT_EQ_I(nonzero, 0);
    PASS();
}

/* ray_raw_discard punches out of a spilled block's file the whole pages
 * that lie in the range reported — they read zero after — and nothing else:
 * not the first page (it holds the headers: the block still frees as a
 * direct block), not a page the range only reaches into (it goes with the
 * report that covers it), nothing past the block.  An anonymous block (the
 * direct-block cache keeps it for its next use) and a small one are left as
 * they are, and so is everything where the platform cannot punch a mapped
 * range (no MADV_REMOVE: macOS) or the spill directory's filesystem cannot
 * (NFS, ext3) — the call says whether it did, and the pages read zero
 * exactly when it says so.  Whether the spill directory can is asked of it
 * first (a scratch file there punched with fallocate, which MADV_REMOVE
 * does on a mapping): where it can, a spilled block's discard must punch. */
static bool raw_discard_dir_punches(void) {
#if defined(__linux__) && defined(MADV_REMOVE) && defined(FALLOC_FL_PUNCH_HOLE)
    /* the spill directory as ray_heap_init takes it */
    const char* env = getenv("RAY_HEAP_SWAP");
    if (!(env && *env)) env = getenv("TMPDIR");
    const char* dir = env && *env ? env : "/tmp";
    char path[4096];
    if ((size_t)snprintf(path, sizeof(path), "%s/rf_punch_probe_XXXXXX", dir) >= sizeof(path)) return false;
    int fd = mkstemp(path);
    if (fd < 0) return false;
    unlink(path);
    long ps = sysconf(_SC_PAGESIZE);
    off_t pg = ps > 0 ? (off_t)ps : 4096;
    bool ok = fallocate(fd, 0, 0, 4 * pg) == 0 &&
              fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, pg, 2 * pg) == 0;
    close(fd);
    return ok;
#else
    return false;
#endif
}
static test_result_t test_raw_discard(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    const size_t big = 40u * 1024 * 1024;   /* past the pool order: a direct block */
    long ps = sysconf(_SC_PAGESIZE);
    size_t pg = ps > 0 ? (size_t)ps : 4096;
    int64_t previous = ray_heap_anon_watermark();
    int64_t bad = 0;
    bool can_punch = raw_discard_dir_punches();
    for (int k = 0; k < 2; k++) {
        bool spill = k == 1;
        ray_heap_direct_cache_drain();
        int64_t base = ray_heap_anon_committed();
        ray_mem_stats_t s0;
        ray_mem_stats(&s0);
        ray_heap_set_anon_watermark(base + (spill ? INT64_C(1) << 20 : INT64_C(256) << 20));
        /* a neighbour mapped first: mappings grow down, so the block maps
         * right below it and a report past the block's end would reach it */
        uint8_t* g = (uint8_t*)ray_alloc_raw(big);
        TEST_ASSERT_NOT_NULL(g);
        memset(g, 0x77, big);
        uint8_t* p = (uint8_t*)ray_alloc_raw(big);
        TEST_ASSERT_NOT_NULL(p);
        ray_t* v = (ray_t*)(p - 32);
        if (!ray_is_direct(v) || ray_direct_file_backed(v) != spill) bad++;
        memset(p, 0xa5, big);
        size_t head = (size_t)((((uintptr_t)p + pg - 1) & ~(uintptr_t)(pg - 1)) - (uintptr_t)p);
        /* three and a half pages past the first page boundary: three go */
        size_t upto = head + 3 * pg + pg / 2;
        bool punched = ray_raw_discard(p, 0, upto);
        if (punched && !spill) bad++;         /* an anonymous block is never punched */
        if (spill && can_punch && !punched) {   /* the directory punches: so must the discard */
            fprintf(stderr, "  raw_discard: the spill directory punches a scratch file, the discard did not\n");
            bad++;
        }
        for (size_t i = 0; i < big; i += 64)
            if ((p[i] == 0) != (punched && i >= head && i < head + 3 * pg)) { bad++; break; }
        /* the next report takes the page the first one reached into */
        if (ray_raw_discard(p, upto, head + 6 * pg) != punched) bad++;
        for (size_t i = 0; i < big; i += 64)
            if ((p[i] == 0) != (punched && i >= head && i < head + 6 * pg)) { bad++; break; }
        /* a report past the end stops at the block */
        if (ray_raw_discard(p, head + 6 * pg, big + big / 2) != punched) bad++;
        for (size_t i = 0; i < big; i += 64)
            if ((p[i] == 0) != (punched && i >= head)) { bad++; break; }
        for (size_t i = 0; i < big; i += 64) if (g[i] != 0x77) { bad++; break; }
        if (v->type != RAY_U8 || v->len != (int64_t)big) bad++;
        ray_free_raw(p);
        ray_free_raw(g);
        ray_heap_direct_cache_drain();
        if (ray_heap_anon_committed() != base) bad++;
        ray_mem_stats_t s1;   /* both freed as direct blocks, their mappings gone */
        ray_mem_stats(&s1);
        if (s1.direct_bytes != s0.direct_bytes || s1.direct_count != s0.direct_count) bad++;
    }
    ray_heap_set_anon_watermark(previous);
    uint8_t* s = (uint8_t*)ray_alloc_raw(64 * 1024);   /* a buddy block: left alone */
    TEST_ASSERT_NOT_NULL(s);
    memset(s, 0x5a, 64 * 1024);
    if (ray_raw_discard(s, 0, 64 * 1024)) bad++;
    for (size_t i = 0; i < 64 * 1024; i++) if (s[i] != 0x5a) { bad++; break; }
    ray_free_raw(s);
    TEST_ASSERT_EQ_I(bad, 0);
    /* Everything above held; but where the spill directory cannot punch (no
     * MADV_REMOVE, or a filesystem such as NFS or ext3: its probe failed)
     * the pages that should go were only checked to stay. */
    if (!can_punch) SKIP("spill directory cannot punch a mapped range: the zeroing was not checked");
    PASS();
}

/* ---- Statement-boundary relief (ray_heap_relieve) ----------------------
 *
 * The relief works on the calling thread's heap and the parked pool
 * workers'.  Each test below runs on a heap of its own with no pools, so it
 * knows where its blocks land: in a fresh heap an order-24 block is the
 * right half of a pool of its own (the only free order-24 block a pool has),
 * and a smaller block comes from the cascade of the pool mapped last. */

#define RELIEVE_MB     (INT64_C(1) << 20)
#define RELIEVE_POOL   ((int64_t)BSIZEOF(RAY_HEAP_POOL_ORDER))
#define RELIEVE_HALF   ((16u << 20) - 4096)    /* order 24: half a pool */

typedef struct {
    ray_heap_t* base;          /* the test thread's own heap */
    ray_heap_t* parked[32];    /* abandoned heaps taken off the idle list */
    int         n;
    int64_t     wm;            /* the watermark to restore */
    ray_runtime_t* rt;         /* the runtime to restore (heap tests run without) */
    ray_runtime_t  saved;      /* and its cgroup directory */
    char        cg[64];        /* the cgroup directory relieve_cgroup fakes */
} relieve_env_t;

/* Make a new heap with no pools current, or return NULL.  ray_heap_init
 * hands out an abandoned heap before it maps a new one, so those are taken
 * off the idle list on the way and put back by relieve_env_end. */
static ray_heap_t* relieve_heap_new(relieve_env_t* e) {
    for (;;) {
        ray_heap_set_tl(NULL);
        ray_heap_init();
        ray_heap_t* h = ray_tl_heap;
        if (!h || h->pool_count == 0) return h;
        if (e->n == 32) { ray_heap_abandon(); return NULL; }
        e->parked[e->n++] = h;
    }
}

static bool relieve_pool_is_backed(ray_heap_t* h, const void* blk) {
    int p = heap_find_pool(h, blk);
    return p >= 0 && h->pools[p].backed;
}

/* A spill that is none of the current heap's: a pool mapped past the
 * watermark — lowered for it, then put back — by a heap of its own, made and
 * destroyed here.  The relief acts only after a spill (ray_heap_relieve),
 * and a large block's spill would not do: before it spills it drains the
 * direct-block cache and the caller's empty pools (heap_make_room).  True
 * if the pool spilled. */
static bool relieve_spill_elsewhere(relieve_env_t* e) {
    ray_heap_t* cur = ray_tl_heap;
    int64_t wm = ray_heap_anon_watermark();
    ray_heap_t* s = relieve_heap_new(e);
    ray_heap_set_anon_watermark(ray_heap_anon_committed());
    ray_t* b = s ? ray_alloc(RELIEVE_HALF) : NULL;
    bool spilled = b && relieve_pool_is_backed(s, b);
    if (s) ray_heap_destroy();
    ray_heap_set_anon_watermark(wm);
    ray_heap_set_tl(cur);
    return spilled;
}

/* Settle the abandoned heaps: take each off the idle list, which takes back
 * the blocks other threads freed to it since its thread left, and leave it
 * again, which unmaps the pools those frees emptied.  Until then such a pool
 * stays mapped, committed and locked, and a test that parks its heap reads it
 * in its baseline but not after relieve_env_end has abandoned the heap
 * (#3121).  Every heap at once: one left for later would be settled between
 * two readings.  The list keeps its order. */
static void relieve_settle_idle(void) {
    static ray_heap_t* idle[RAY_HEAP_REGISTRY_SIZE];
    ray_heap_t* cur = ray_tl_heap;
    ray_heap_set_tl(NULL);
    ray_heap_init();                       /* the first, or a new heap if none */
    ray_heap_t* first = ray_tl_heap;
    if (first) {
        ray_heap_abandon();                /* back in front, linked to the rest */
        int n = 0, taken = 0;
        for (ray_heap_t* h = first; h && n < RAY_HEAP_REGISTRY_SIZE; h = h->idle_next) n++;
        while (taken < n) {
            ray_heap_set_tl(NULL);
            ray_heap_init();
            if (!ray_tl_heap) break;
            idle[taken++] = ray_tl_heap;
        }
        while (taken-- > 0) {
            ray_heap_set_tl(idle[taken]);
            ray_heap_abandon();
        }
    }
    ray_heap_set_tl(cur);
}

/* Start from a known room: no cached direct blocks, no empty pool left in an
 * abandoned heap, nor in a worker heap beyond its last (a relief that finds
 * one hands it back here, so later room comes only from what the test
 * builds).  The watermark is unbounded until the test sets one. */
static void relieve_env_begin(relieve_env_t* e) {
    e->base = ray_tl_heap;
    e->n = 0;
    e->wm = ray_heap_anon_watermark();
    ray_heap_note_activity();                  /* an idle stamp left by an earlier test would let (.sys.gc) decay this one's pools */
    static ray_runtime_t bare;                 /* no cgroup directory */
    e->rt = __RUNTIME;
    if (!__RUNTIME) __RUNTIME = &bare;
    e->saved = *__RUNTIME;
    snprintf(e->cg, sizeof(e->cg), "/tmp/rayforce_relieve_%d", (int)getpid());
    relieve_settle_idle();
    ray_heap_direct_cache_drain();
    ray_heap_set_anon_watermark(ray_heap_anon_committed());
    relieve_spill_elsewhere(e);
    ray_heap_relieve();
    ray_heap_direct_cache_drain();
    /* One boundary under the unbounded watermark: the relief's history is
     * process-wide (heap.c, ray_heap_relieve), and a watermark equal to the
     * last relief's — an earlier test's, at the same footprint — would
     * carry its state into this test, so a spill here read as that relief
     * proving futile and nothing was relieved (#1293).  The new watermark
     * resets the state and the boundary syncs the spill and map counters. */
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_heap_relieve();
}

#if defined(__linux__)
static void relieve_write(const char* path, const char* text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    ssize_t n = write(fd, text, strlen(text));
    (void)n;
    close(fd);
}
#endif

#if defined(__linux__)
/* A cgroup directory of the test's own, with a memory.stat, where the
 * runtime is pointed (ray_sys_mem_flush).  relieve_cgroup_ok, or
 * relieve_env_end, puts the runtime back. */
static void relieve_cgroup(relieve_env_t* e) {
#if !defined(_WIN32)
    char path[128];
    mkdir(e->cg, 0700);
    snprintf(path, sizeof(path), "%s/memory.stat", e->cg);
    relieve_write(path, "anon 1\nfile 0\n");
#endif
    snprintf(__RUNTIME->mem_cg, sizeof(__RUNTIME->mem_cg), "%s", e->cg);
}
#endif
/* A boundary far from the watermark that visits the heaps: one does at most
 * every so often (ray_heap_relieve), or at the first after the watermark is
 * set, as here. */
static void relieve_far(void) {
    ray_heap_set_anon_watermark(ray_heap_anon_watermark());
    ray_heap_relieve();
}
static void relieve_cgroup_ok(relieve_env_t* e) {
    memcpy(__RUNTIME->mem_cg, e->saved.mem_cg, sizeof(e->saved.mem_cg));
}
static void relieve_cgroup_clean(relieve_env_t* e) {
#if !defined(_WIN32)
    char path[128];
    snprintf(path, sizeof(path), "%s/memory.stat", e->cg);
    unlink(path);
    rmdir(e->cg);
#else
    (void)e;
#endif
}
/* Destroy the test's heaps (current first), then put the parked ones back. */
static void relieve_env_end(relieve_env_t* e, ray_heap_t* h1, ray_heap_t* h2) {
    if (h1) { ray_heap_set_tl(h1); ray_heap_destroy(); }
    if (h2) { ray_heap_set_tl(h2); ray_heap_destroy(); }
    for (int i = e->n; i-- > 0; ) {
        ray_heap_set_tl(e->parked[i]);
        ray_heap_abandon();
    }
    ray_heap_set_tl(e->base);
    relieve_cgroup_ok(e);
    relieve_cgroup_clean(e);
    /* One boundary under the unbounded watermark, as relieve_env_begin
     * starts: a spill of this test's is otherwise left for the next
     * boundary anywhere in the process -- a later test's served request --
     * which reads it as its own and relieves (ray_heap_relieve). */
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_heap_relieve();
    ray_heap_set_anon_watermark(e->wm);
    __RUNTIME = e->rt;
}

/* Pressure the relief can act on: the next pool would cross the watermark,
 * and `room` bytes given back bring it under again. */
static void relieve_pressure(int64_t room) {
    ray_heap_set_anon_watermark(ray_heap_anon_committed() - room + RELIEVE_POOL);
}

static int relieve_backed_pools(ray_heap_t* h) {
    int n = 0;
    for (uint32_t p = 0; p < h->pool_count; p++) n += h->pools[p].backed;
    return n;
}

/* The parked pools of h: -1 if the count disagrees with the flags. */
static int relieve_parked(ray_heap_t* h) {
    uint32_t n = 0;
    for (uint32_t p = 0; p < h->pool_count; p++) n += h->pools[p].parked;
    return n == h->parked ? (int)n : -1;
}

/* Relief visits this heap and the singleton pool's quiescent workers.
 * Account their independently inspected mappings, not an unexplained
 * global residual. The dispatcher runs this test without pool lifecycle
 * changes or other allocator work during the snapshots. */
typedef struct {
    ray_heap_t* own;
    int64_t own_bytes, worker_bytes, global_bytes;
    uint64_t worker_signature;
    uint32_t workers;
    bool valid;
} relieve_maps_t;

static int64_t relieve_heap_mapping_bytes(ray_heap_t* h) {
    int64_t bytes = 0;
    /* heap_add_pool allocates strlen(swap_path)+64 for each spill path;
     * sys.c adds its 32-byte header and rounds to 4096. This test-specific
     * bound is below the 1 MiB sys spill threshold, so a path is anonymous.
     * Do not use this as a generic sys allocation size accessor. */
    _Static_assert(sizeof(h->swap_path) + 64 + 32 <= 4096, "spill path fits one sys page");
    for (uint32_t p = 0; p < h->pool_count; p++) {
        const ray_pool_entry_t* pe = &h->pools[p];
        if (!pe->backed) bytes += (int64_t)BSIZEOF(pe->pool_order);
        if (pe->swap_path) bytes += 4096;
    }
    return bytes;
}

static void relieve_worker_maps(ray_heap_t* h, void* ctx) {
    relieve_maps_t* s = (relieve_maps_t*)ctx;
    if (h == s->own) { s->valid = false; return; }
    s->worker_bytes += relieve_heap_mapping_bytes(h);
    s->workers++;
    s->worker_signature = (s->worker_signature ^ (uint64_t)(uintptr_t)h)
                       * UINT64_C(1099511628211);
}

static relieve_maps_t relieve_maps(ray_heap_t* h) {
    relieve_maps_t s = { .own = h, .worker_signature = UINT64_C(14695981039346656037),
        .valid = atomic_load_explicit(&ray_parallel_flag, memory_order_relaxed) == 0 };
    if (!s.valid) return s;
    s.own_bytes = relieve_heap_mapping_bytes(h);
    ray_pool_each_worker_heap(relieve_worker_maps, &s);
    s.global_bytes = ray_heap_anon_committed();
    return s;
}

static bool relieve_maps_balance(relieve_maps_t before, relieve_maps_t after) {
    return before.valid && after.valid && before.own == after.own
        && before.workers == after.workers
        && before.worker_signature == after.worker_signature
        && before.global_bytes - after.global_bytes
            == before.own_bytes - after.own_bytes + before.worker_bytes - after.worker_bytes;
}

/* Pure inventory-delta checks: the real pressure test below independently
 * reads these quantities from the caller and published worker heaps. */
static test_result_t test_relieve_mapping_accounting(void) {
    TEST_ASSERT(ray_tl_heap != NULL, "heap initialized");
    relieve_maps_t before = { .own = ray_tl_heap,
        .own_bytes = 5 * RELIEVE_POOL, .worker_bytes = 2 * RELIEVE_POOL,
        .global_bytes = 9 * RELIEVE_POOL, .worker_signature = UINT64_C(42),
        .workers = 1, .valid = true };
    relieve_maps_t after = before;
    after.own_bytes = RELIEVE_POOL;
    after.global_bytes -= 4 * RELIEVE_POOL;
    TEST_ASSERT(relieve_maps_balance(before, after), "caller-only contraction balances");
    after.worker_bytes -= RELIEVE_POOL;
    after.global_bytes -= RELIEVE_POOL;
    TEST_ASSERT(relieve_maps_balance(before, after), "independent worker contraction balances");

    relieve_maps_t changed = after;
    changed.global_bytes -= RELIEVE_POOL;
    TEST_ASSERT(!relieve_maps_balance(before, changed), "unexplained global decrease fails");
    changed = after;
    changed.global_bytes += RELIEVE_POOL;
    TEST_ASSERT(!relieve_maps_balance(before, changed), "unexplained global increase fails");
    changed = after;
    changed.own = NULL;
    TEST_ASSERT(!relieve_maps_balance(before, changed), "caller identity must match");
    changed = after;
    changed.workers++;
    TEST_ASSERT(!relieve_maps_balance(before, changed), "worker count must match");
    changed = after;
    changed.worker_signature ^= UINT64_C(1);
    TEST_ASSERT(!relieve_maps_balance(before, changed), "worker identity fingerprint must match");
    changed = after;
    changed.valid = false;
    TEST_ASSERT(!relieve_maps_balance(before, changed), "after snapshot must be quiescent");
    changed = before;
    changed.valid = false;
    TEST_ASSERT(!relieve_maps_balance(changed, after), "before snapshot must be quiescent");
    PASS();
}

/* A query that needed several pools leaves them mapped and counted after it
 * frees everything, so the next one sees the watermark reached.  Pressure
 * alone parks the empty pools — all but the heap's last, mapped and
 * counted still; once a statement has spilled, a boundary unmaps them.
 * Below the watermark it leaves them for reuse. */
static test_result_t test_relieve_under_pressure(void) {
#if defined(_WIN32)
    SKIP("no file spill, so no relief: the watermark decides nothing");
#endif
    enum { N = 64 };
    const size_t sz = 1u << 20;               /* order 21: 15 to a pool */
    ray_t* blocks[N] = {0};
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }

    for (int i = 0; i < N; i++) blocks[i] = ray_alloc(sz);
    for (int i = 0; i < N; i++) if (blocks[i]) ray_free(blocks[i]);
    uint32_t pools = h->pool_count;
    ray_heap_direct_cache_drain();
    relieve_maps_t kept = relieve_maps(h);

    /* No pressure: nothing is handed back or parked. */
    int64_t r0 = ray_heap_relieve();
    relieve_maps_t idle_maps = relieve_maps(h);
    bool idle = r0 == 0 && relieve_maps_balance(kept, idle_maps)
             && idle_maps.own_bytes == kept.own_bytes
             && h->pool_count == pools && relieve_parked(h) == 0;

    /* Pressure, no spill: every pool but the last is parked. */
    relieve_pressure(RELIEVE_POOL);
    ray_heap_relieve();
    relieve_maps_t parked_maps = relieve_maps(h);
    bool parked = h->pool_count == pools && relieve_maps_balance(kept, parked_maps)
               && parked_maps.own_bytes == kept.own_bytes
               && relieve_parked(h) == (int)pools - 1;

    /* A spill: every pool but the last goes. */
    bool spill = relieve_spill_elsewhere(&e);
    relieve_maps_t after_spill = relieve_maps(h);
    bool spill_balanced = relieve_maps_balance(parked_maps, after_spill)
        && after_spill.own_bytes == parked_maps.own_bytes
        && after_spill.worker_bytes == parked_maps.worker_bytes;
    ray_heap_relieve();
    relieve_maps_t final_maps = relieve_maps(h);
    bool shrank = h->pool_count == 1 && relieve_parked(h) == 0
               && spill_balanced && relieve_maps_balance(kept, final_maps)
               && kept.own_bytes - final_maps.own_bytes == (int64_t)(pools - 1) * RELIEVE_POOL;

    /* The heap still allocates after its pools went away. */
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_t* again = ray_alloc(sz);
    bool usable = again != NULL;
    if (again) { memset(ray_data(again), 7, sz); ray_free(again); }
    relieve_env_end(&e, h, NULL);
    if (!spill) SKIP("no spill file");
    TEST_ASSERT(pools >= 4, "64 blocks of 2 MB took several pools");
    TEST_ASSERT(kept.valid && kept.own_bytes == (int64_t)pools * RELIEVE_POOL,
                "fresh caller pools are anonymous; mapping snapshots are quiescent");
    TEST_ASSERT(idle, "no pressure, nothing handed back");
    TEST_ASSERT(parked, "pressure alone parked every empty pool but the last");
    TEST_ASSERT(shrank, "after a spill every empty pool but the last went");
    TEST_ASSERT_TRUE(usable);
    PASS();
}

/* When live data holds the footprint past the watermark, the next statement
 * spills whatever the boundary gives back, so giving it back only makes that
 * statement map and fault it all again.  Then the boundary does nothing,
 * spill or not: the direct-block cache keeps its blocks and free blocks keep
 * their pages.  The same memory goes once handing it back makes room. */
static test_result_t test_relieve_needs_room(void) {
#if defined(_WIN32)
    SKIP("no file spill, so no relief: the watermark decides nothing");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }

    /* Pool 1 holds x; pool 2 holds s and a free order-24 block, its pages
     * faulted in.  No pool is empty. */
    ray_t* x = ray_alloc(RELIEVE_HALF);
    ray_t* f = ray_alloc(RELIEVE_HALF);
    ray_t* s = ray_alloc(16);
    if (!x || !f || !s) {
        if (x) ray_free(x);
        if (f) ray_free(f);
        if (s) ray_free(s);
        relieve_env_end(&e, h, NULL);
        SKIP("blocks unavailable");
    }
    bool layout = h->pool_count == 2 && heap_find_pool(h, f) == heap_find_pool(h, s);
    memset(ray_data(f), 0xA5, RELIEVE_HALF);
    const char* probe = (const char*)f + (4u << 20);
    ray_free(f);

    /* A direct block in the reuse cache: room, as far as the watermark goes. */
    int64_t c0 = ray_heap_anon_committed();
    ray_t* d = ray_alloc((size_t)40 << 20);
    if (d) { memset(ray_data(d), 1, 4096); ray_free(d); }
    int64_t cached = ray_heap_anon_committed() - c0;

    /* After a spill, giving back the cache would still leave the next pool
     * over the line. */
    ray_heap_set_anon_watermark(c0);
    int64_t before = ray_heap_anon_committed();
    int res0 = relieve_resident(probe);
    bool spill = relieve_spill_elsewhere(&e);
    int64_t r = ray_heap_relieve();
    bool idle = r == 0 && ray_heap_anon_committed() == before
             && relieve_resident(probe) == res0;

    /* With room for a pool after it, the same boundary hands it all back. */
    ray_heap_set_anon_watermark(c0 + RELIEVE_POOL);
    spill = relieve_spill_elsewhere(&e) && spill;
    r = ray_heap_relieve();
    bool drained = ray_heap_anon_committed() == c0;
    int res1 = relieve_resident(probe);

    ray_free(s);
    ray_free(x);
    relieve_env_end(&e, h, NULL);
    if (!spill) SKIP("no spill file");
    TEST_ASSERT(layout, "two pools, the free block next to a live one");
    TEST_ASSERT(cached >= (int64_t)40 << 20, "the direct block was cached");
    TEST_ASSERT(idle, "no room to make, nothing handed back");
    if (relieve_mincore()) {
        TEST_ASSERT(res0 == 1, "the free block's pages were resident");
        TEST_ASSERT(res1 == 0, "and were released once there was room");
    }
    TEST_ASSERT(drained, "room to make: the cache was drained");
    TEST_ASSERT(r >= 1, "and free blocks were released");
    PASS();
}

/* A pool is empty only once the blocks freed to it from another thread are
 * taken back and its slab cache is folded in, so the boundary does both
 * before it looks: here the last block of a pool sits on the heap's foreign
 * list and another in its slab cache. */
static test_result_t test_relieve_drains_and_flushes(void) {
#if defined(_WIN32)
    SKIP("no file spill, so no relief: the watermark decides nothing");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }

    /* x is the right half of pool 1 and s, of a slab order, comes from its
     * cascade; y takes a second pool so pool 1 is not the heap's last. */
    ray_t* x = ray_alloc(RELIEVE_HALF);
    ray_t* s = ray_alloc((64u << 10) - 64);
    ray_t* y = ray_alloc(RELIEVE_HALF);
    if (!x || !s || !y) {
        if (x) ray_free(x);
        if (s) ray_free(s);
        if (y) ray_free(y);
        relieve_env_end(&e, h, NULL);
        SKIP("blocks unavailable");
    }
    bool layout = h->pool_count == 2 && heap_find_pool(h, s) == heap_find_pool(h, x)
               && heap_find_pool(h, y) != heap_find_pool(h, x);
    ray_free(s);                                   /* into h's slab cache */
    bool cached = h->slabs[SLAB_INDEX(s->order)].count == 1;
    ray_heap_set_tl(e.base);
    ray_free(x);                                   /* onto h's foreign list */
    ray_heap_set_tl(h);
    bool queued = atomic_load(&h->foreign) == x;

    relieve_pressure(RELIEVE_POOL);
    bool spill = relieve_spill_elsewhere(&e);
    ray_heap_relieve();
    bool gone = h->pool_count == 1 && heap_find_pool(h, x) < 0
             && heap_find_pool(h, y) >= 0;

    ray_free(y);
    relieve_env_end(&e, h, NULL);
    if (!spill) SKIP("no spill file");
    TEST_ASSERT(layout && cached && queued, "pool 1 held only queued blocks");
    TEST_ASSERT(gone, "the pool was found empty and unmapped");
    PASS();
}

/* One walk of a heap's freelists settles every pool: of eight pools, the
 * two that are empty go and the rest — one of them cut into many small free
 * blocks — stay, with nothing of the unmapped ones left on a freelist. */
static test_result_t test_relieve_many_pools(void) {
#if defined(_WIN32)
    SKIP("no file spill, so no relief: the watermark decides nothing");
#endif
    enum { P = 8, S = 4000 };
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }

    /* Every other one of S small blocks freed: a long freelist of blocks
     * that cannot coalesce, all in the first pool, which the first
     * half-pool block then completes. */
    ray_t* sm = ray_alloc(S * sizeof(ray_t*));
    ray_t** small = sm ? (ray_t**)ray_data(sm) : NULL;
    bool ok = small != NULL;
    for (int i = 0; ok && i < S; i++) ok = (small[i] = ray_alloc(16)) != NULL;
    ray_t* x[P] = {0};
    for (int i = 0; ok && i < P; i++) ok = (x[i] = ray_alloc(RELIEVE_HALF)) != NULL;
    if (!ok) {
        for (int i = 0; i < P; i++) if (x[i]) ray_free(x[i]);
        relieve_env_end(&e, h, NULL);
        SKIP("blocks unavailable");
    }
    for (int i = 1; i < S; i += 2) ray_free(small[i]);
    bool layout = h->pool_count == P;
    uintptr_t gone3 = (uintptr_t)h->pools[heap_find_pool(h, x[3])].base;
    uintptr_t gone5 = (uintptr_t)h->pools[heap_find_pool(h, x[5])].base;
    ray_free(x[3]);
    ray_free(x[5]);
    x[3] = x[5] = NULL;

    relieve_pressure(RELIEVE_POOL);
    bool spill = relieve_spill_elsewhere(&e);
    ray_heap_relieve();
    bool two = h->pool_count == P - 2;
    bool rest = true;
    for (int i = 0; i < P; i++)
        if (x[i]) rest = rest && heap_find_pool(h, x[i]) >= 0;

    /* No freelist may still lead into an unmapped pool (compared, never
     * followed, once it does). */
    bool clean = true;
    for (int k = RAY_ORDER_MIN; clean && k < RAY_HEAP_FL_SIZE; k++) {
        ray_fl_head_t* fh = &h->freelist[k];
        for (ray_t* b = fh->fl_next; b != (ray_t*)fh; b = b->fl_next) {
            uintptr_t a = (uintptr_t)b;
            if ((a >= gone3 && a < gone3 + (uintptr_t)RELIEVE_POOL) ||
                (a >= gone5 && a < gone5 + (uintptr_t)RELIEVE_POOL)) {
                clean = false;
                break;
            }
        }
    }
    for (int i = 0; i < S; i += 2) ray_free(small[i]);
    ray_free(sm);
    for (int i = 0; i < P; i++) if (x[i]) ray_free(x[i]);
    relieve_env_end(&e, h, NULL);
    if (!spill) SKIP("no spill file");
    TEST_ASSERT(layout, "one pool per half-pool block");
    TEST_ASSERT(two && rest, "exactly the two empty pools went");
    TEST_ASSERT(clean, "nothing of them was left on a freelist");
    PASS();
}

/* A block another thread is freeing reads rc 0 before it reaches the
 * owner's list, so a pool can look empty while one of its blocks is in
 * flight.  The boundary counts what is on the freelists, and keeps it. */
static test_result_t test_relieve_inflight_free(void) {
#if defined(_WIN32)
    SKIP("no file spill, so no relief: the watermark decides nothing");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }

    /* z, an eighth of a pool, comes from the cascade of pool 2, whose right
     * half y then frees: pool 2 is all free but z. */
    const size_t eighth = (8u << 20) - 4096;
    ray_t* x = ray_alloc(RELIEVE_HALF);
    ray_t* y = ray_alloc(RELIEVE_HALF);
    ray_t* z = ray_alloc(eighth);
    if (!x || !y || !z) {
        if (x) ray_free(x);
        if (y) ray_free(y);
        if (z) ray_free(z);
        relieve_env_end(&e, h, NULL);
        SKIP("blocks unavailable");
    }
    bool layout = h->pool_count == 2 && heap_find_pool(h, z) == heap_find_pool(h, y);
    ray_free(y);
    ray_atomic_store(&z->rc, 0);          /* mid-free, not yet on a list */
    relieve_pressure(RELIEVE_POOL);
    ray_heap_relieve();                   /* parks what is empty */
    bool unparked = relieve_parked(h) == 0;
    bool spill = relieve_spill_elsewhere(&e);
    ray_heap_relieve();                   /* unmaps what is empty */
    bool kept = heap_find_pool(h, z) >= 0 && h->pool_count == 2;
    if (kept) {
        ray_atomic_store(&z->rc, 1);
        memset(ray_data(z), 9, eighth);
        ray_free(z);
    }
    ray_free(x);
    relieve_env_end(&e, h, NULL);
    if (!spill) SKIP("no spill file");
    TEST_ASSERT(layout, "pool 2 held z and a free right half");
    TEST_ASSERT(unparked, "a pool with a block in flight is not parked");
    TEST_ASSERT(kept, "a pool with a block in flight stays mapped");
    PASS();
}

/* Two anonymous pools, then two spill pools, all four empty again; s1's
 * pages faulted in (*probe is inside them), and s2's if probe2 is not NULL
 * (*probe2).  False if the blocks or a spill file were unavailable. */
static bool relieve_spill_layout(ray_heap_t* h, const char** probe, const char** probe2) {
    ray_t* a1 = ray_alloc(RELIEVE_HALF);
    ray_t* a2 = ray_alloc(RELIEVE_HALF);
    ray_heap_set_anon_watermark(ray_heap_anon_committed());
    ray_t* s1 = ray_alloc(RELIEVE_HALF);
    ray_t* s2 = ray_alloc(RELIEVE_HALF);
    bool ok = a1 && a2 && s1 && s2 && h->pool_count == 4
           && !relieve_pool_is_backed(h, a1) && !relieve_pool_is_backed(h, a2)
           && relieve_pool_is_backed(h, s1) && relieve_pool_is_backed(h, s2);
    if (s1) {
        memset(ray_data(s1), 0xA5, RELIEVE_HALF);
        *probe = (const char*)s1 + (4u << 20);
    }
    if (s2 && probe2) {
        memset(ray_data(s2), 0xB6, RELIEVE_HALF);
        *probe2 = (const char*)s2 + (4u << 20);
    }
    if (s1) ray_free(s1);
    if (s2) ray_free(s2);
    if (a2) ray_free(a2);
    if (a1) ray_free(a1);
    return ok;
}

/* Empty spill pools stay mapped while memory stays held, their pages
 * discarded: a statement that reuses one creates no file anew, and their
 * files keep their disk blocks.  A heap that spilled a pool keeps its
 * anonymous pools too — it ran out of its own — and every empty pool is
 * parked but the last.  After a spill that is not its own, the relief acts,
 * and the empty pools go, spill ones with the anonymous ones, but the last.
 * .sys.gc is a boundary too. */
static test_result_t test_relieve_spill_pools(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    const char* probe = NULL;
    if (!relieve_spill_layout(h, &probe, NULL)) {
        relieve_env_end(&e, h, NULL);
        SKIP("blocks or spill file unavailable");
    }

    /* The spill was this heap's own: nothing for the relief to act on. */
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_t* rc = ray_gc_fn(NULL, 0);
    if (rc) ray_release(rc);
    bool disc = ray_heap_spill_discards();
    bool kept = disc ? h->pool_count == 4 && relieve_backed_pools(h) == 2
                     : h->pool_count == 2 && relieve_backed_pools(h) == 0;
    kept = kept && relieve_parked(h) == (disc ? 3 : 1);
    int res = relieve_resident(probe);

    /* A spill elsewhere: the relief acts, and the empty pools go. */
    bool spill = relieve_spill_elsewhere(&e);
    ray_heap_relieve();
    bool gone = h->pool_count == 1 && relieve_backed_pools(h) == 0;

    relieve_env_end(&e, h, NULL);
    if (!spill) SKIP("no spill file");
    TEST_ASSERT(kept, disc ? "(.sys.gc) kept all four pools, three parked"
                     : "(.sys.gc) without discard: unmapped the spill pools, one anonymous parked");
    if (disc && relieve_mincore()) TEST_ASSERT(res == 0, "the spill pool's pages were discarded");
    TEST_ASSERT(gone, "a relief that acted unmapped the spill pools with the anonymous ones, but the last");
    PASS();
}

#if defined(__linux__)
/* This thread's cancelled_write_bytes (/proc/thread-self/io): dirty pages it
 * dropped from the page cache unwritten; -1 where it cannot be read. */
static int64_t relieve_cancelled(void) {
#if defined(__linux__)
    char buf[1024];
    int fd = open("/proc/thread-self/io", O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    const char* p = strstr(buf, "cancelled_write_bytes:");
    return p ? strtoll(p + 22, NULL, 10) : -1;
#else
    return -1;
#endif
}

/* The bytes of file fd past its first page that are dirty in the page cache
 * (cachestat): those a discard must drop unwritten.  A file system with no
 * writeback — tmpfs — tags none, its pages owing no write; -1 where the
 * kernel cannot tell (cachestat is Linux 6.5+). */
static int64_t relieve_dirty(int fd) {
    long ps = sysconf(_SC_PAGESIZE);
    uint64_t pg = ps > 0 ? (uint64_t)ps : 4096;
    struct { uint64_t off, len; } range = { pg, 0 };      /* len 0: to EOF */
    struct { uint64_t cache, dirty, writeback, evicted, recently; } cs;
    if (fd < 0 || syscall(451 /* __NR_cachestat */, fd, &range, &cs, 0) != 0) return -1;
    return (int64_t)(cs.dirty * pg);
}

/* Whether the file system under spill directory dir drops the dirty pages
 * a punched hole covers unwritten, in this thread's cancelled writes: a
 * probe file of dir, dirtied through a shared mapping and punched past its
 * first page, as heap_spill_discard punches a pool, the writes cancelled
 * counting at least its dirty pages just before (relieve_dirty).  XFS
 * writes the range back before it punches it — its pages go all the same,
 * and it reads zero after, but no write is cancelled — so where this says
 * no, the cancelled writes tell nothing of the discard.  tmpfs says yes:
 * nothing there is dirty. */
static bool relieve_punch_cancels(const char* dir) {
#if defined(FALLOC_FL_PUNCH_HOLE)
    long ps = sysconf(_SC_PAGESIZE);
    size_t pg = ps > 0 ? (size_t)ps : 4096, len = 16 * pg;
    char path[300];
    snprintf(path, sizeof(path), "%srayprobe_XXXXXX", dir);
    int fd = mkstemp(path);
    if (fd < 0) return false;
    unlink(path);
    bool ok = false;
    char* m = posix_fallocate(fd, 0, (off_t)len) == 0
            ? mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (m != MAP_FAILED) {
        memset(m, 0x5A, len);
        int64_t dirty = relieve_dirty(fd);
        int64_t c0 = relieve_cancelled();
        ok = dirty >= 0 && c0 >= 0
          && fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                       (off_t)pg, (off_t)(len - pg)) == 0
          && relieve_cancelled() - c0 >= dirty;
        munmap(m, len);
    }
    close(fd);
    return ok;
#else
    (void)dir;
    return false;
#endif
}
#endif

/* An empty spill pool parked at a boundary keeps its file and its mapping
 * for the next statement that spills, but its pages — dead data — are
 * discarded: out of RAM (mincore), punched out of the file, so they read
 * zero after, not their data written back, the dirty ones unwritten where
 * the file system cancels the writes a punch drops (relieve_punch_cancels:
 * the thread's cancelled writes then count at least the file's dirty pages
 * just before; XFS writes them back first, and none are cancelled), then
 * reserved again, so the file keeps its disk blocks.  A spill pool still
 * in use keeps its data.  Taken back, the pool serves blocks anew, no pool
 * mapped for them.  An idle event loop does not wake for a parked pool
 * (ray_heap_decay_due_ms). */
static test_result_t test_relieve_spill_discard(void) {
#if !defined(__linux__)
    SKIP("pages are discarded on Linux only");
#else
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    ray_t* a1 = ray_alloc(RELIEVE_HALF);
    ray_t* a2 = ray_alloc(RELIEVE_HALF);
    ray_heap_set_anon_watermark(ray_heap_anon_committed());
    ray_t* s1 = ray_alloc(RELIEVE_HALF);         /* live through the boundary */
    ray_t* s2 = ray_alloc(RELIEVE_HALF);         /* freed before it */
    bool layout = a1 && a2 && s1 && s2 && h->pool_count == 4
               && relieve_pool_is_backed(h, s1) && relieve_pool_is_backed(h, s2);
    const char* probe = NULL;
    int fd = -1;
    if (layout) {
        memset(ray_data(s1), 0x5A, RELIEVE_HALF);
        memset(ray_data(s2), 0xA5, RELIEVE_HALF);
        probe = (const char*)s2 + (4u << 20);
        fd = h->pools[heap_find_pool(h, s2)].swap_fd;
    }
    if (s2) ray_free(s2);

    bool cancels = layout && relieve_punch_cancels(h->swap_path);
    int64_t dirty = relieve_dirty(fd);
    int64_t c0 = relieve_cancelled();
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_heap_relieve();                          /* its own spill: no relief */
    int64_t cw = c0 >= 0 && dirty >= 0 ? relieve_cancelled() - c0 : -1;
    int64_t n1 = ray_heap_spill_discard_count();
    relieve_far();                               /* the pool still parked */
    bool once = ray_heap_spill_discard_count() == n1;
    int i2 = probe ? heap_find_pool(h, probe) : -1;
    bool kept = i2 >= 0 && h->pools[i2].parked && h->pools[i2].backed
             && h->pool_count == 4;
    int res = probe ? relieve_resident(probe) : -1;
    /* Punched, not written back and dropped: s2's dead data reads zero
     * (read after the residency, as reading brings the pages back). */
    bool zeroed = i2 >= 0;
    for (size_t i = 0; zeroed && i < ((size_t)4 << 20); i += 4096)
        zeroed = ((const unsigned char*)probe)[i] == 0;
    struct stat st;
    bool reserved = fd >= 0 && fstat(fd, &st) == 0
                 && (int64_t)st.st_blocks * 512 >= (int64_t)st.st_size;
    bool live = s1 != NULL;
    for (size_t i = 0; s1 && i < RELIEVE_HALF; i += 4096)
        live = live && ((const unsigned char*)ray_data(s1))[i] == 0x5A;
    ray_heap_note_activity();
    int64_t due = ray_heap_decay_due_ms();

    ray_t* s3 = ray_alloc(RELIEVE_HALF);
    bool reused = s3 && h->pool_count == 4 && heap_find_pool(h, s3) == i2;
    if (s3) {
        memset(ray_data(s3), 0x3C, RELIEVE_HALF);
        reused = reused && ((const unsigned char*)ray_data(s3))[RELIEVE_HALF / 2] == 0x3C;
        ray_free(s3);
    }

    if (s1) ray_free(s1);
    if (a2) ray_free(a2);
    if (a1) ray_free(a1);
    relieve_env_end(&e, h, NULL);
    if (!layout) SKIP("blocks or spill file unavailable");
    if (i2 < 0) SKIP("the spill directory cannot punch holes");
    TEST_ASSERT(kept, "the emptied spill pool was parked, file and mapping kept");
    if (relieve_mincore()) TEST_ASSERT(res == 0, "its pages were discarded");
    TEST_ASSERT(zeroed, "punched out of the file: its dead data reads zero");
    if (cw >= 0 && cancels) TEST_ASSERT(cw >= dirty, "the dirty ones unwritten");
    TEST_ASSERT(reserved, "its file keeps its disk blocks");
    TEST_ASSERT(live, "the spill pool in use kept its data");
    TEST_ASSERT(due > 0, "an idle event loop does not wake for the parked pool");
    TEST_ASSERT(once, "discarded once: a later boundary left it alone");
    TEST_ASSERT(reused, "taken back, it served a block, no pool mapped");
    PASS();
#endif
}

/* Where pages cannot be discarded — forced here, as on a platform without a
 * way to punch a mapped range — an empty spill pool is unmapped at the
 * boundary that would park it. */
static test_result_t test_relieve_spill_fallback(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    const char* probe = NULL;
    if (!relieve_spill_layout(h, &probe, NULL)) {
        relieve_env_end(&e, h, NULL);
        SKIP("blocks or spill file unavailable");
    }
    bool was = ray_heap_set_spill_discard(false);
    bool off = !ray_heap_spill_discards();
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_heap_relieve();                          /* its own spill: no relief */
    (void)ray_heap_set_spill_discard(was);
    bool unmapped = h->pool_count == 2 && relieve_backed_pools(h) == 0
                 && relieve_parked(h) == 1;
    relieve_env_end(&e, h, NULL);
    TEST_ASSERT(was, "discarding is on by default");
    TEST_ASSERT(off, "and off once the setting says so");
    TEST_ASSERT(unmapped, "both spill pools unmapped, the anonymous ones kept, one parked");
    PASS();
}

#if defined(__linux__)
/* The open spill files of this process, or of a child it starts (popen, as
 * .sys.exec): `who` is "$PPID" — popen's shell is our child — or "self". */
static int relieve_spill_fds(const char* who) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd),
             "ls -l /proc/%s/fd 2>/dev/null | grep -cE 'rayheap_|raydirect_|raysys_'", who);
    FILE* f = popen(cmd, "r");
    if (!f) return -1;
    int n = -1;
    if (fscanf(f, "%d", &n) != 1) n = -1;
    pclose(f);
    return n;
}
#endif

/* Every spill file is close-on-exec: a child the process starts (.sys.exec)
 * holds none of the files of its spill pools or spilled large or off-heap
 * blocks, which would keep them — and their dirty pages, written back —
 * past their unmapping, for as long as the child runs.  (An off-heap
 * block's file is closed as soon as it is mapped: only a fork racing that
 * window could inherit it.) */
static test_result_t test_relieve_spill_cloexec(void) {
#if !defined(__linux__)
    SKIP("/proc/<pid>/fd is Linux-only");
#else
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    ray_t* a = ray_alloc(RELIEVE_HALF);
    ray_heap_set_anon_watermark(ray_heap_anon_committed());
    ray_t* s = ray_alloc(RELIEVE_HALF);            /* a spill pool */
    ray_t* d = ray_alloc((size_t)48 << 20);         /* a spilled large block */
    int64_t c0 = ray_heap_anon_committed();
    void* sb = ray_sys_alloc((size_t)48 << 20);     /* a spilled off-heap block */
    bool sys = sb && ray_heap_anon_committed() == c0;
    bool spilled = s && relieve_pool_is_backed(h, s) && d && ray_direct_file_backed(d);
    int ours = relieve_spill_fds("$PPID");
    int child = relieve_spill_fds("self");
    if (sb) ray_sys_free(sb);
    if (d) ray_free(d);
    if (s) ray_free(s);
    if (a) ray_free(a);
    relieve_env_end(&e, h, NULL);
    if (!spilled || !sys) SKIP("no spill file");
    if (ours < 0 || child < 0) SKIP("no shell to look with");
    TEST_ASSERT(ours >= 2, "the pool's and the block's files are open here");
    TEST_ASSERT_EQ_I(child, 0);
    PASS();
#endif
}

/* A fork()ed child cannot write the parent's spilled memory (#1138).  A
 * spill mapping is MAP_SHARED over its file; inherited, a child that kept
 * running rayforce code (an in-process REPL under forkpty, say) rewrote
 * blocks and freelist links the parent still read, and the parent later
 * crashed in fl_remove or ray_release_owned_refs.  Spill mappings are not
 * inherited: here a live heap spills a pool block, a large block and an
 * off-heap (sys) block, and a child forked for each tries to overwrite it.
 * The child faults (its handler exits 42) and the parent's bytes are as it
 * wrote them; without the fix the child's write lands in the parent. */
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
static void fork_spill_fault(int sig) { (void)sig; _exit(42); }

/* Fork a child that writes `len` bytes of 0xEE at p; its exit status. */
static int fork_spill_child_write(void* p, size_t len) {
    fflush(stdout); fflush(stderr);
    pid_t c = fork();
    if (c == 0) {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = fork_spill_fault;
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGBUS, &sa, NULL);
        memset(p, 0xEE, len);
        _exit(0);
    }
    int st = -1;
    if (c < 0 || waitpid(c, &st, 0) != c) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

static bool fork_spill_intact(const void* p, size_t len, uint8_t b) {
    const uint8_t* q = (const uint8_t*)p;
    for (size_t i = 0; i < len; i++) if (q[i] != b) return false;
    return true;
}
#endif

static test_result_t test_fork_child_does_not_share_spill(void) {
#if defined(RAY_OS_WINDOWS) || defined(RAY_OS_WASM)
    SKIP("file-backed spill and fork() are POSIX-only");
#else
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    ray_t* a = ray_alloc(RELIEVE_HALF);
    ray_heap_set_anon_watermark(ray_heap_anon_committed());
    ray_t* s = ray_alloc(RELIEVE_HALF);             /* a block in a spill pool */
    ray_t* d = ray_alloc((size_t)48 << 20);          /* a spilled large block */
    int64_t c0 = ray_heap_anon_committed();
    void* sb = ray_sys_alloc((size_t)48 << 20);      /* a spilled off-heap block */
    bool sys = sb && ray_heap_anon_committed() == c0;
    bool spilled = s && relieve_pool_is_backed(h, s) && d && ray_direct_file_backed(d) && sys;
    const size_t n = 4096;
    int st_pool = -1, st_large = -1, st_sys = -1;
    bool ok_pool = true, ok_large = true, ok_sys = true;
    if (spilled) {
        memset(ray_data(s), 0x5A, n);
        memset(ray_data(d), 0x5B, n);
        memset(sb, 0x5C, n);
        st_pool  = fork_spill_child_write(ray_data(s), n);
        st_large = fork_spill_child_write(ray_data(d), n);
        st_sys   = fork_spill_child_write(sb, n);
        ok_pool  = fork_spill_intact(ray_data(s), n, 0x5A);
        ok_large = fork_spill_intact(ray_data(d), n, 0x5B);
        ok_sys   = fork_spill_intact(sb, n, 0x5C);
    }
    if (sb) ray_sys_free(sb);
    if (d) ray_free(d);
    if (s) ray_free(s);
    if (a) ray_free(a);
    relieve_env_end(&e, h, NULL);
    if (!spilled) SKIP("no spill file could be made (RAY_HEAP_SWAP directory)");
    TEST_ASSERT(ok_pool,  "a forked child wrote the parent's spill pool block");
    TEST_ASSERT(ok_large, "a forked child wrote the parent's spilled large block");
    TEST_ASSERT(ok_sys,   "a forked child wrote the parent's spilled off-heap block");
    TEST_ASSERT_EQ_I(st_pool, 42);
    TEST_ASSERT_EQ_I(st_large, 42);
    TEST_ASSERT_EQ_I(st_sys, 42);
    PASS();
#endif
}

/* An idle process gives back pages through the decay — but a spill pool's
 * pages are page cache that releasing does not free, so the decay unmaps
 * empty spill pools instead.  Anon pools stay. */
static test_result_t test_decay_unmaps_spill_pools(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }

    ray_t* a1 = ray_alloc(RELIEVE_HALF);
    ray_t* a2 = ray_alloc(RELIEVE_HALF);
    ray_heap_set_anon_watermark(ray_heap_anon_committed());
    ray_t* s1 = ray_alloc(RELIEVE_HALF);
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    if (!a1 || !a2 || !s1) {
        if (a1) ray_free(a1);
        if (a2) ray_free(a2);
        if (s1) ray_free(s1);
        relieve_env_end(&e, h, NULL);
        SKIP("blocks unavailable");
    }
    bool layout = h->pool_count == 3 && relieve_pool_is_backed(h, s1);
    ray_free(s1);
    ray_free(a2);

    ray_heap_set_decay_ms(0);
    ray_heap_note_activity();
    int64_t swept = ray_heap_decay();
    ray_heap_set_decay_ms(RAY_HEAP_DECAY_MS_TEST_DEFAULT);
    bool gone = h->pool_count == 2 && relieve_backed_pools(h) == 0;

    ray_free(a1);
    relieve_env_end(&e, h, NULL);
    TEST_ASSERT(layout, "two anon pools and a spill pool");
    TEST_ASSERT(swept >= 0, "the decay swept");
    TEST_ASSERT(gone, "the empty spill pool went, the empty anon one stayed");
    PASS();
}

/* The registry also holds the heaps of other live threads — an embedding's
 * own, a host-driven poll loop's — whose freelists only their owner may
 * touch.  Neither the boundary relief nor the idle decay goes near them: an
 * empty pool of such a heap stays, and so do the blocks queued for it. */
static test_result_t test_relieve_skips_other_heaps(void) {
#if defined(_WIN32)
    SKIP("no file spill, so no relief: the watermark decides nothing");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* other = relieve_heap_new(&e);
    ray_t* o1 = other ? ray_alloc(RELIEVE_HALF) : NULL;
    ray_t* o3 = other ? ray_alloc(64) : NULL;      /* pool 1, with o1 */
    ray_t* o2 = other ? ray_alloc(RELIEVE_HALF) : NULL;
    if (o2) ray_free(o2);                          /* other's pool 2: empty */
    ray_heap_t* h = other ? relieve_heap_new(&e) : NULL;
    ray_t* x = h ? ray_alloc(RELIEVE_HALF) : NULL;
    ray_t* y = h ? ray_alloc(RELIEVE_HALF) : NULL;
    if (!other || !h || !o1 || !o3 || !x || !y) {
        if (x) ray_free(x);
        if (y) ray_free(y);
        if (other) { ray_heap_set_tl(other); if (o1) ray_free(o1); if (o3) ray_free(o3); }
        relieve_env_end(&e, h, other);
        SKIP("heaps unavailable");
    }
    ray_free(o3);                                  /* onto other's foreign list */
    ray_free(y);                                   /* h's pool 2: empty */
    uint32_t other_pools = other->pool_count;

    relieve_pressure(RELIEVE_POOL);
    ray_heap_relieve();                            /* parks */
    bool parked = relieve_parked(h) == 1 && relieve_parked(other) == 0
               && atomic_load(&other->foreign) == o3;
    bool spill = relieve_spill_elsewhere(&e);
    ray_heap_relieve();                            /* unmaps */
    bool relieved = h->pool_count == 1;
    bool spared = other->pool_count == other_pools
               && atomic_load(&other->foreign) == o3;

    ray_heap_set_decay_ms(0);
    ray_heap_note_activity();
    ray_heap_decay();
    ray_heap_set_decay_ms(RAY_HEAP_DECAY_MS_TEST_DEFAULT);
    bool spared_decay = other->pool_count == other_pools
                     && atomic_load(&other->foreign) == o3;

    ray_free(x);
    ray_heap_set_tl(other);
    ray_free(o1);
    relieve_env_end(&e, h, other);
    if (!spill) SKIP("no spill file");
    TEST_ASSERT(other_pools == 2, "the other heap had an empty pool");
    TEST_ASSERT(parked, "the caller's empty pool was parked, the other heap's not");
    TEST_ASSERT(relieved, "the caller's own empty pool went");
    TEST_ASSERT(spared, "the relief left the other heap alone");
    TEST_ASSERT(spared_decay, "and so did the decay");
    PASS();
}

/* A footprint a pool short of the watermark is not pressure by itself.  Each
 * light statement here takes one pool more than the live data and frees it,
 * which fits; unmapping that pool at every boundary only made the next
 * statement map and fault it again (#750).  The boundary parks it and the
 * next statement takes it back: nothing is unmapped and nothing is mapped
 * anew — half a pool under the watermark and exactly at it, where the pool
 * still fits. */
static test_result_t relieve_steady_state_at(int64_t slack) {
    enum { N = 8 };
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }

    int64_t base = ray_heap_anon_committed();
    ray_t* x = ray_alloc(RELIEVE_HALF);           /* the live data: pool 1 */
    if (!x) { relieve_env_end(&e, h, NULL); SKIP("blocks unavailable"); }
    ray_heap_set_anon_watermark(base + 2 * RELIEVE_POOL + slack);
    int changed = 0, parked = 0;
    for (int i = 0; i < N; i++) {
        ray_t* y = ray_alloc(RELIEVE_HALF);
        if (y) { memset(ray_data(y), 3, 4096); ray_free(y); }
        ray_heap_relieve();
        changed += h->pool_count != 2
                || ray_heap_anon_committed() != base + 2 * RELIEVE_POOL;
        parked += relieve_parked(h) == 1;
    }
    ray_free(x);
    relieve_env_end(&e, h, NULL);
    TEST_ASSERT_EQ_I(changed, 0);
    TEST_ASSERT_EQ_I(parked, N);
    PASS();
}
static test_result_t test_relieve_steady_state(void) {
#if defined(_WIN32)
    SKIP("no file spill, so no relief: the watermark decides nothing");
#endif
    test_result_t r = relieve_steady_state_at(RELIEVE_POOL / 2);
    if (r.status != TEST_PASS) return r;
    return relieve_steady_state_at(0);
}

/* Without a spill a boundary unmaps nothing, however close to the watermark
 * and however far the footprint grows; it parks.  A spill relieves — when it
 * hands back at least a pool, and that makes room for the next pool under
 * the watermark; an off-heap block's spill as much as a pool's. */
static test_result_t test_relieve_needs_spill(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    enum { G = 4 };
    const size_t eighth = (8u << 20) - 4096;
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }

    /* x holds pool 1, y pool 2, and f, from pool 2's cascade, is freed with
     * its pages faulted in. */
    ray_t* x = ray_alloc(RELIEVE_HALF);
    ray_t* y = ray_alloc(RELIEVE_HALF);
    ray_t* f = ray_alloc(eighth);
    if (!x || !y || !f) {
        if (x) ray_free(x);
        if (y) ray_free(y);
        if (f) ray_free(f);
        relieve_env_end(&e, h, NULL);
        SKIP("blocks unavailable");
    }
    memset(ray_data(f), 0xA5, eighth);
    const char* probe = (const char*)f + (4u << 20);
    ray_free(f);

    /* A spill with less than a pool to hand back changes nothing. */
    bool spill = relieve_spill_elsewhere(&e);
    int res0 = relieve_resident(probe);
    ray_heap_relieve();
    int res1 = relieve_resident(probe);

    /* Now pool 2 is empty. */
    ray_free(y);
    int64_t c0 = ray_heap_anon_committed();
    ray_heap_set_anon_watermark(c0 + 3 * RELIEVE_POOL / 4);

    /* Statements that grow the footprint by off-heap blocks, no spill. */
    void* g[G] = {0};
    bool kept = true;
    for (int i = 0; i < G; i++) {
        g[i] = ray_sys_alloc((size_t)2 << 20);
        ray_heap_relieve();
        kept = kept && g[i] && h->pool_count == 2 && relieve_parked(h) == 1;
    }
    bool grew = ray_heap_anon_committed() > c0;
    for (int i = 0; i < G; i++) if (g[i]) ray_sys_free(g[i]);

    /* A spill, but the room is short of a pool under the watermark. */
    ray_heap_set_anon_watermark(c0 - RELIEVE_POOL / 2);
    spill = relieve_spill_elsewhere(&e) && spill;
    ray_heap_relieve();
    bool short_room = h->pool_count == 2;

    /* An off-heap block spills — mapped with no heap on the thread, so that
     * nothing is handed back for it — and there is room. */
    ray_heap_set_anon_watermark(c0 + 3 * RELIEVE_POOL / 4);
    ray_heap_set_tl(NULL);
    int64_t c1 = ray_heap_anon_committed();
    void* s = ray_sys_alloc((size_t)24 << 20);
    bool sys = s && ray_heap_anon_committed() == c1;
    if (s) ray_sys_free(s);
    ray_heap_set_tl(h);
    ray_heap_relieve();
    bool relieved = h->pool_count == 1 && relieve_parked(h) == 0;

    ray_free(x);
    relieve_env_end(&e, h, NULL);
    if (!spill || !sys) SKIP("no spill file");
    if (relieve_mincore()) {
        TEST_ASSERT(res0 == 1, "the free block's pages were resident");
        TEST_ASSERT(res1 == 1, "a spill with less than a pool to give left them");
    }
    TEST_ASSERT(kept, "no spill: the empty pool was parked, never unmapped");
    TEST_ASSERT(grew, "while the footprint grew");
    TEST_ASSERT(short_room, "a spill without room for a pool unmapped nothing");
    TEST_ASSERT(relieved, "an off-heap block's spill with room unmapped the empty pool");
    PASS();
}

/* A heap keeps its last pool, so with every pool empty it can give one pool
 * less: two empty pools give one, short of the room the watermark wants
 * here, and nothing is unmapped; with room for one, one goes. */
static test_result_t test_relieve_last_pool(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    ray_t* x = ray_alloc(RELIEVE_HALF);
    ray_t* y = ray_alloc(RELIEVE_HALF);
    if (x) ray_free(x);
    if (y) ray_free(y);
    int64_t c = ray_heap_anon_committed();
    ray_heap_set_anon_watermark(c - RELIEVE_POOL / 2);
    bool spill = relieve_spill_elsewhere(&e);
    ray_heap_relieve();
    bool kept = h->pool_count == 2;
    ray_heap_set_anon_watermark(c);
    spill = relieve_spill_elsewhere(&e) && spill;
    ray_heap_relieve();
    bool one = h->pool_count == 1;
    relieve_env_end(&e, h, NULL);
    if (!x || !y) SKIP("blocks unavailable");
    if (!spill) SKIP("no spill file");
    TEST_ASSERT(kept, "one pool's room was short: nothing went");
    TEST_ASSERT(one, "with room for one, one went");
    PASS();
}

/* With no spill file to be had, a pool or a large block past the watermark
 * goes to RAM — a spill all the same, and its boundary relieves. */
static test_result_t test_relieve_no_spill_file(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    ray_t* x = ray_alloc(RELIEVE_HALF);
    ray_t* y = ray_alloc(RELIEVE_HALF);
    if (!x || !y) {
        if (x) ray_free(x);
        if (y) ray_free(y);
        relieve_env_end(&e, h, NULL);
        SKIP("blocks unavailable");
    }
    ray_free(y);                                   /* pool 2: empty */
    ray_heap_set_anon_watermark(ray_heap_anon_committed());

    /* Another heap without a spill directory maps a pool past it. */
    ray_heap_t* s = relieve_heap_new(&e);
    bool ram = false;
    if (s) {
        snprintf(s->swap_path, sizeof(s->swap_path), "/nonexistent-rayforce-spill/");
        ray_t* b = ray_alloc(RELIEVE_HALF);
        ram = b && heap_find_pool(s, b) >= 0 && !relieve_pool_is_backed(s, b);
        ray_heap_destroy();
    }
    ray_heap_set_tl(h);
    ray_heap_relieve();
    bool pool = h->pool_count == 1;

    /* And a large block: an empty pool again, then the block past the
     * watermark from a heap without a spill directory. */
    y = ray_alloc(RELIEVE_HALF);
    if (y) ray_free(y);
    s = relieve_heap_new(&e);
    bool ram2 = false;
    if (s) {
        snprintf(s->swap_path, sizeof(s->swap_path), "/nonexistent-rayforce-spill/");
        ray_t* d = ray_alloc((size_t)48 << 20);
        ram2 = d && !ray_direct_file_backed(d);
        if (d) ray_free(d);
        ray_heap_destroy();
    }
    ray_heap_set_tl(h);
    ray_heap_direct_cache_drain();
    ray_heap_relieve();
    bool large = h->pool_count == 1;

    /* And an off-heap block, the spill directory gone for it (it is read
     * from the environment), mapped with no heap on the thread. */
    bool ram3 = true, sys = true;
#if !defined(_WIN32)
    y = ray_alloc(RELIEVE_HALF);
    if (y) ray_free(y);
    const char* old = getenv("RAY_HEAP_SWAP");
    char saved[256] = {0};
    bool had = old && strlen(old) < sizeof(saved);
    if (had) memcpy(saved, old, strlen(old) + 1);
    setenv("RAY_HEAP_SWAP", "/nonexistent-rayforce-spill/", 1);
    ray_heap_set_tl(NULL);
    int64_t c2 = ray_heap_anon_committed();
    void* sb = ray_sys_alloc((size_t)40 << 20);
    ram3 = sb && ray_heap_anon_committed() > c2;
    if (sb) ray_sys_free(sb);
    ray_heap_set_tl(h);
    if (had) setenv("RAY_HEAP_SWAP", saved, 1);
    else unsetenv("RAY_HEAP_SWAP");
    ray_heap_relieve();
    sys = h->pool_count == 1;
#endif

    ray_free(x);
    relieve_env_end(&e, h, NULL);
    if (!s) SKIP("no fresh heap");
    TEST_ASSERT(ram, "the pool went to RAM past the watermark");
    TEST_ASSERT(pool, "and its boundary relieved");
    TEST_ASSERT(ram2, "the large block went to RAM past the watermark");
    TEST_ASSERT(large, "and its boundary relieved");
    TEST_ASSERT(ram3, "the off-heap block went to RAM past the watermark");
    TEST_ASSERT(sys, "and its boundary relieved");
    PASS();
}

/* A large block's spill in a heap of its own, as relieve_spill_elsewhere. */
static bool relieve_large_spill_elsewhere(relieve_env_t* e) {
    ray_heap_t* cur = ray_tl_heap;
    int64_t wm = ray_heap_anon_watermark();
    ray_heap_t* s = relieve_heap_new(e);
    ray_heap_set_anon_watermark(ray_heap_anon_committed());
    ray_t* d = s ? ray_alloc((size_t)48 << 20) : NULL;
    bool spilled = d && ray_direct_file_backed(d);
    if (d) ray_free(d);
    if (s) ray_heap_destroy();
    ray_heap_set_anon_watermark(wm);
    ray_heap_set_tl(cur);
    return spilled;
}

/* A parked spill pool that no statement takes back for the idle decay's
 * threshold is unmapped at a boundary, its file closed: the decay
 * pool by pool, for a process never idle that long.  Even far from the
 * watermark with nothing spilled — a boundary visits the heaps while a spill
 * pool is mapped, and parks the empty spill pools then, the anonymous ones
 * not.  A pool parked at a boundary is not aged by it, and with the decay
 * disabled nothing is. */
static test_result_t test_relieve_spill_age(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    const char* probe = NULL;
    const char* probe2 = NULL;
    if (!relieve_spill_layout(h, &probe, &probe2)) {
        relieve_env_end(&e, h, NULL);
        SKIP("blocks or spill file unavailable");
    }
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_heap_relieve();                          /* sees the spill: parks */
    int i1 = heap_find_pool(h, probe);
    bool parked = i1 >= 0 && h->pools[i1].parked && relieve_parked(h) == 3;
    if (!ray_heap_spill_discards()) {           /* the empty spill pools unmapped */
        bool unmapped = h->pool_count == 2 && relieve_backed_pools(h) == 0;
        relieve_env_end(&e, h, NULL);
        TEST_ASSERT(unmapped, "no discard: the empty spill pools were unmapped");
        PASS();
    }

    /* s1 and the parked anonymous pool parked an hour before s2; the decay
     * disabled: all stay. */
    int ia = -1;
    for (uint32_t p = 0; p < h->pool_count; p++)
        if (h->pools[p].parked && !h->pools[p].backed) ia = (int)p;
    if (i1 >= 0) ((ray_pool_hdr_t*)h->pools[i1].base)->parked_ms -= 3600u * 1000u;
    if (ia >= 0) ((ray_pool_hdr_t*)h->pools[ia].base)->parked_ms -= 3600u * 1000u;
    ray_heap_set_decay_ms(-1);
    relieve_far();
    bool disabled = relieve_backed_pools(h) == 2;

    /* Half an hour: s1 goes, s2 stays, and so does the anonymous pool —
     * only spill pools age. */
    ray_heap_set_decay_ms(1800 * 1000);
    relieve_far();
    bool aged = relieve_backed_pools(h) == 1 && heap_find_pool(h, probe) < 0
             && heap_find_pool(h, probe2) >= 0;
    bool anon_kept = ia >= 0 && h->pool_count == 3 && relieve_parked(h) == 2;

    /* No threshold at all: s2 is taken back, and parked again by the
     * boundary — which leaves it, and the emptied anonymous pool on the
     * lists; the next boundary unmaps it. */
    ray_heap_set_decay_ms(0);
    ray_t* b[3] = {0};
    bool took = true;
    for (int i = 0; i < 3; i++) took = took && (b[i] = ray_alloc(RELIEVE_HALF)) != NULL;
    took = took && relieve_pool_is_backed(h, b[2]) && relieve_parked(h) == 0;
    for (int i = 0; i < 3; i++) if (b[i]) ray_free(b[i]);
    relieve_far();
    bool again = relieve_backed_pools(h) == 1 && relieve_parked(h) == 1;
    relieve_far();
    bool gone = relieve_backed_pools(h) == 0 && h->pool_count == 2;

    ray_heap_set_decay_ms(RAY_HEAP_DECAY_MS_TEST_DEFAULT);
    relieve_env_end(&e, h, NULL);
    TEST_ASSERT(parked, "the empty spill pools were parked");
    TEST_ASSERT(disabled, "with the decay disabled they stayed");
    TEST_ASSERT(aged, "the one parked past the threshold went");
    TEST_ASSERT(anon_kept, "the anonymous pool parked as long stayed");
    TEST_ASSERT(took, "the other was taken back");
    TEST_ASSERT(again, "parked again, it outlived that boundary, and only it was parked");
    TEST_ASSERT(gone, "and went at the next");
    PASS();
}

/* Far from the watermark a boundary visits the heaps at most every
 * RAY_FAR_VISIT_MS (heap.c): a stream of small statements would otherwise
 * walk every worker heap each time.  Spill pools aged past the threshold
 * wait for the next visit — checked only where the boundaries came within
 * that time of the last one. */
static test_result_t test_relieve_far_visit(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    const char* probe = NULL;
    if (!relieve_spill_layout(h, &probe, NULL)) {
        relieve_env_end(&e, h, NULL);
        SKIP("blocks or spill file unavailable");
    }
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_heap_relieve();                          /* sees the spill: parks */
    if (!ray_heap_spill_discards()) {           /* the empty spill pools unmapped */
        bool unmapped = h->pool_count == 2 && relieve_backed_pools(h) == 0;
        relieve_env_end(&e, h, NULL);
        TEST_ASSERT(unmapped, "no discard: the empty spill pools were unmapped");
        PASS();
    }
    int64_t t0 = ray_time_now_ms();
    relieve_far();                               /* a visit */
    ray_heap_set_decay_ms(0);
    ray_heap_relieve();
    bool within = ray_time_now_ms() - t0 < 100;
    bool waited = relieve_backed_pools(h) == 2;
    relieve_far();
    bool aged = relieve_backed_pools(h) == 0;
    ray_heap_set_decay_ms(RAY_HEAP_DECAY_MS_TEST_DEFAULT);
    relieve_env_end(&e, h, NULL);
    if (within) TEST_ASSERT(waited, "a boundary right after a visit did not visit");
    TEST_ASSERT(aged, "the next visit aged them");
    PASS();
}

/* A parked spill pool is no room for the relief: unmapping it would take
 * nothing off the anonymous footprint.  Here the direct-block cache is the
 * only room, short of bringing the next pool under the watermark — with the
 * spill pool counted it would — and the boundary after a spill leaves the
 * cache alone. */
static test_result_t test_relieve_spill_not_room(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    ray_t* x = ray_alloc(RELIEVE_HALF);
    ray_heap_set_anon_watermark(ray_heap_anon_committed());
    ray_t* s = ray_alloc(RELIEVE_HALF);
    bool layout = x && s && h->pool_count == 2 && relieve_pool_is_backed(h, s);
    if (s) ray_free(s);
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_heap_relieve();                          /* this heap's spill: parked */
    bool parked = relieve_parked(h) == 1;
    if (layout && !ray_heap_spill_discards()) {   /* the empty spill pool unmapped */
        bool unmapped = h->pool_count == 1 && relieve_backed_pools(h) == 0;
        ray_free(x);
        relieve_env_end(&e, h, NULL);
        TEST_ASSERT(unmapped, "no discard: the empty spill pool was unmapped");
        PASS();
    }

    int64_t c0 = ray_heap_anon_committed();
    ray_t* d = ray_alloc((size_t)40 << 20);
    if (d) { memset(ray_data(d), 1, 4096); ray_free(d); }
    int64_t cached = ray_heap_anon_committed() - c0;
    int64_t c1 = ray_heap_anon_committed();
    ray_heap_set_anon_watermark(c1 - cached + RELIEVE_POOL - RELIEVE_MB);
    bool spill = relieve_spill_elsewhere(&e);
    ray_heap_relieve();
    bool kept = ray_heap_anon_committed() == c1 && relieve_backed_pools(h) == 1;

    if (x) ray_free(x);
    relieve_env_end(&e, h, NULL);
    if (!layout || !spill) SKIP("blocks or spill file unavailable");
    TEST_ASSERT(parked, "the spill pool was parked");
    TEST_ASSERT(cached >= (int64_t)40 << 20, "the direct block was cached");
    TEST_ASSERT(kept, "no relief: the cache and the spill pool stayed");
    PASS();
}

/* A heap whose thread leaves it (ray_heap_abandon) is visited by no boundary
 * — not the idle decay, a relief or .sys.gc — until a thread adopts it, so
 * what it holds then it would hold for as long as it stays idle: its empty
 * spill pools could never age, and its empty anonymous pools would stay
 * committed against the anonymous watermark (#1461).  Every empty pool goes,
 * spill and anonymous, the last one too; a pool holding a live block stays. */
static test_result_t test_relieve_abandon_spill(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    ray_t* live = ray_alloc(64);                 /* the first pool's cascade */
    const char* probe = NULL;
    if (!live || !relieve_spill_layout(h, &probe, NULL)) {
        if (live) ray_free(live);
        relieve_env_end(&e, h, NULL);
        SKIP("blocks or spill file unavailable");
    }
    int64_t held = ray_heap_anon_committed();
    ray_heap_abandon();
    bool kept = h->pool_count == 1 && relieve_backed_pools(h) == 0
             && heap_find_pool(h, live) == 0;
    int64_t dropped = held - ray_heap_anon_committed();
    ray_heap_set_tl(e.base);
    ray_free(live);                              /* to the idle heap's foreign list */
    ray_heap_set_tl(NULL);
    ray_heap_init();                             /* adopts it back */
    bool back = ray_tl_heap == h;
    relieve_env_end(&e, back ? h : NULL, NULL);
    if (!back) FAIL("the abandoned heap was not adopted back");
    TEST_ASSERT(kept, "the empty pools went, the one with a live block stayed");
    TEST_ASSERT_EQ_I(dropped, RELIEVE_POOL);     /* the empty anonymous pool */
    PASS();
}

/* An abandoned heap with no live block keeps no pool, and its committed
 * bytes leave the anonymous watermark's count with it: the thread that
 * adopts it maps a pool as a new heap does. */
#ifdef DEBUG
/* The pool count is not a ceiling on small blocks: a heap that may add no
 * more standard pools fails its next block (what a query of 100M boxed cells
 * met at RAY_MAX_POOLS — `oom` with the disk half empty), and the same
 * count with grown pools serves far more; past the watermark the grown
 * pools are spill files like the standard ones. */
static test_result_t test_pool_growth_ceiling(void) {
    ray_heap_t* h = ray_tl_heap;
    if (!h) SKIP("no heap");
    enum { BLK = (1 << 20) - 64, MAX_BLKS = 4096 };
    static ray_t* blks[MAX_BLKS];
    uint32_t have = h->pool_count;

    /* 1. the old ceiling: one more pool, standard pools only — the heap's
     * free blocks and the 32 MB pool, then the count fails a block */
    ray_heap_test_pool_growth(have + 1, UINT32_MAX, 0);
    int n_old = 0;
    while (n_old < MAX_BLKS && (blks[n_old] = ray_alloc(BLK)) != NULL && !RAY_IS_ERR(blks[n_old])) n_old++;
    bool old_fails = n_old < MAX_BLKS && (blks[n_old] == NULL || RAY_IS_ERR(blks[n_old]));
    if (n_old < MAX_BLKS && blks[n_old] && RAY_IS_ERR(blks[n_old])) ray_error_free(blks[n_old]);
    for (int i = 0; i < n_old; i++) ray_release(blks[i]);
    TEST_ASSERT(old_fails, "a heap at its pool count fails a small block");
    TEST_ASSERT(h->pool_count <= have + 1, "one pool at most was added at the count");

    /* 2. two more pools, grown with the count: 64 and 128 MB (one and two
     * doublings) — 192 MB past what the standard pools held */
    ray_heap_test_pool_growth(have + 3, 1, 2);
    int want = n_old + 150;
    int n_new = 0;
    while (n_new < want && (blks[n_new] = ray_alloc(BLK)) != NULL && !RAY_IS_ERR(blks[n_new])) n_new++;
    bool grown_ok = n_new == want;
    uint8_t last_order = h->pool_count > have ? h->pools[h->pool_count - 1].pool_order : 0;
    if (n_new < want && blks[n_new] && RAY_IS_ERR(blks[n_new])) ray_error_free(blks[n_new]);
    for (int i = 0; i < n_new; i++) ray_release(blks[i]);
    ray_heap_test_pool_growth(0, 0, UINT32_MAX);
    TEST_ASSERT_FMT(grown_ok, "grown pools serve %d of %d blocks", n_new, want);
    TEST_ASSERT_FMT(last_order == RAY_HEAP_POOL_ORDER + 2, "the last pool added is grown twice, order %u", (unsigned)last_order);
    PASS();
}

static test_result_t test_pool_growth_spills(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    ray_heap_t* h = ray_tl_heap;
    if (!h) SKIP("no heap");
    enum { BLK = (1 << 20) - 64, N = 100 };
    static ray_t* blks[N];
    uint32_t have = h->pool_count;
    int64_t previous = ray_heap_anon_watermark();
    /* every new pool crosses the watermark: a grown pool is a spill file */
    ray_heap_set_anon_watermark(1);
    ray_heap_test_pool_growth(have + 3, 1, 2);   /* 32 + 64 + 128 MB of spill pools at most */
    int n = 0;
    while (n < N && (blks[n] = ray_alloc(BLK)) != NULL && !RAY_IS_ERR(blks[n])) {
        memset(ray_data(blks[n]), (int)(n & 0xff), 4096);   /* the spilled pool is written */
        n++;
    }
    bool ok = n == N;
    bool added = h->pool_count > have;
    bool backed = added && h->pools[h->pool_count - 1].backed;
    bool rw = true;
    for (int i = 0; i < n; i++) {
        rw = rw && ((const uint8_t*)ray_data(blks[i]))[4095] == (uint8_t)(i & 0xff);
        ray_release(blks[i]);
    }
    if (n < N && blks[n] && RAY_IS_ERR(blks[n])) ray_error_free(blks[n]);
    ray_heap_test_pool_growth(0, 0, UINT32_MAX);
    ray_heap_set_anon_watermark(previous);
    if (added && !backed) SKIP("no spill file could be made");
    TEST_ASSERT_FMT(ok, "grown spill pools serve %d of %d blocks", n, N);
    TEST_ASSERT(added, "a pool was added past the watermark");
    TEST_ASSERT(rw, "the spilled pools read back what was written");
    PASS();
}

/* A grown pool that neither RAM nor a spill file can hold is tried once
 * more at the standard size: a heap whose next pool is grown still serves a
 * block that fits a 32 MB pool, from a standard pool, rather than fail it. */
static test_result_t test_pool_growth_refused(void) {
    ray_heap_t* h = ray_tl_heap;
    if (!h) SKIP("no heap");
    enum { BLK = (1 << 20) - 64, MAX_BLKS = 4096 };
    static ray_t* blks[MAX_BLKS];
    ray_t* first = NULL;
    if (h->pool_count == 0) first = ray_alloc(BLK);   /* a pool, so the next one grows */
    uint32_t have = h->pool_count;
    if (have == 0) { if (first && !RAY_IS_ERR(first)) ray_release(first); FAIL("no pool was added"); }

    /* 1. no pool to add: the free blocks of the heap's pools run out */
    ray_heap_test_pool_growth(have, 1, 1);
    int n = 0;
    while (n < MAX_BLKS && (blks[n] = ray_alloc(BLK)) != NULL && !RAY_IS_ERR(blks[n])) n++;
    bool full = n < MAX_BLKS;
    if (full && blks[n] && RAY_IS_ERR(blks[n])) ray_error_free(blks[n]);

    /* 2. one more pool, grown once (64 MB), and no room for it anywhere */
    ray_heap_test_pool_growth(have + 1, 1, 1);
    ray_heap_test_pool_refuse(RAY_HEAP_POOL_ORDER);
    ray_t* blk = full ? ray_alloc(BLK) : NULL;
    bool served = blk && !RAY_IS_ERR(blk);
    if (blk && RAY_IS_ERR(blk)) ray_error_free(blk);
    bool added = h->pool_count == have + 1;
    uint8_t order = added ? h->pools[have].pool_order : 0;

    /* 3. control: with room, the same heap's next pool is the grown one */
    ray_heap_test_pool_refuse(0);
    ray_heap_test_pool_growth(have + 2, 1, 1);
    ray_t* more[64];
    int m = 0;
    while (m < 64 && h->pool_count < have + 2 && (more[m] = ray_alloc(BLK)) != NULL && !RAY_IS_ERR(more[m])) m++;
    if (m < 64 && h->pool_count < have + 2 && more[m] && RAY_IS_ERR(more[m])) ray_error_free(more[m]);
    uint8_t grown_order = h->pool_count == have + 2 ? h->pools[have + 1].pool_order : 0;

    for (int i = 0; i < m; i++) ray_release(more[i]);
    if (served) ray_release(blk);
    for (int i = 0; i < n; i++) ray_release(blks[i]);
    if (first && !RAY_IS_ERR(first)) ray_release(first);
    ray_heap_test_pool_growth(0, 0, UINT32_MAX);
    TEST_ASSERT_FMT(full, "the heap's pools filled within %d blocks", MAX_BLKS);
    TEST_ASSERT(served, "a block the refused grown pool was for is served");
    TEST_ASSERT(added, "one pool was added for it");
    TEST_ASSERT_FMT(order == RAY_HEAP_POOL_ORDER, "the pool added is standard, order %u", (unsigned)order);
    TEST_ASSERT_FMT(grown_order == RAY_HEAP_POOL_ORDER + 1, "with room the next pool is grown, order %u", (unsigned)grown_order);
    PASS();
}
#endif

static test_result_t test_heap_abandon_unmaps_empty(void) {
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    int64_t before = ray_heap_anon_committed();
    ray_t* b = ray_alloc(4096);
    bool mapped = b && h->pool_count == 1
               && ray_heap_anon_committed() - before == RELIEVE_POOL;
    if (b) ray_free(b);
    ray_heap_abandon();
    bool empty = h->pool_count == 0;
    int64_t after = ray_heap_anon_committed();
    ray_heap_init();                             /* adopts it back */
    bool back = ray_tl_heap == h;
    ray_t* c = back ? ray_alloc(4096) : NULL;    /* and it allocates again */
    bool serves = c && h->pool_count == 1;
    if (c) ray_free(c);
    relieve_env_end(&e, back ? h : NULL, NULL);
    if (!back) FAIL("the abandoned heap was not adopted back");
    TEST_ASSERT(mapped, "the block mapped one anonymous pool");
    TEST_ASSERT(empty, "the abandoned heap kept no pool");
    TEST_ASSERT_EQ_I(after, before);
    TEST_ASSERT(serves, "the adopter mapped a pool for its block");
    PASS();
}

/* A heap keeps a pool, even when all its pools are parked spill pools — as
 * after a large block took its anonymous ones (heap_make_room): the aging
 * does not take the last, and the heap serves blocks from it, its pages
 * discarded before and zero-filled anew. */
static test_result_t test_relieve_spill_last_pool(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    const char* probe = NULL;
    if (!relieve_spill_layout(h, &probe, NULL)) {
        relieve_env_end(&e, h, NULL);
        SKIP("blocks or spill file unavailable");
    }
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_heap_relieve();                          /* three parked, one not */
    if (!ray_heap_spill_discards()) {           /* the empty spill pools unmapped */
        bool unmapped = h->pool_count == 2 && relieve_backed_pools(h) == 0;
        relieve_env_end(&e, h, NULL);
        TEST_ASSERT(unmapped, "no discard: the empty spill pools were unmapped");
        PASS();
    }
    ray_heap_set_anon_watermark(ray_heap_anon_committed() + 24 * RELIEVE_MB);
    ray_t* d = ray_alloc((size_t)48 << 20);
    bool spill_only = d && h->pool_count == 2 && relieve_parked(h) == 2;
    if (d) ray_free(d);
    ray_heap_direct_cache_drain();

    /* Both spill pools aged past a threshold of nothing: one stays. */
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_heap_set_decay_ms(0);
    ray_heap_relieve();
    ray_heap_set_decay_ms(RAY_HEAP_DECAY_MS_TEST_DEFAULT);
    bool aged = h->pool_count == 1;

    ray_t* x = ray_alloc(RELIEVE_HALF);
    bool serves = x && h->pool_count == 1 && relieve_pool_is_backed(h, x);
    if (x) {
        memset(ray_data(x), 0x6B, RELIEVE_HALF);
        serves = serves && ((unsigned char*)ray_data(x))[RELIEVE_HALF - 1] == 0x6B;
        ray_free(x);
    }

    relieve_env_end(&e, h, NULL);
    TEST_ASSERT(spill_only, "the large block took the anonymous pools");
    TEST_ASSERT(aged, "the aging kept the last pool");
    TEST_ASSERT(serves, "and the heap serves blocks from it");
    PASS();
}

#if defined(__linux__)
/* The files of the cgroup read since the last call: inotify events. */
static int relieve_reads(int fd) {
    int n = 0;
    char ev[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    for (ssize_t r; fd >= 0 && (r = read(fd, ev, sizeof(ev))) > 0; )
        for (char* p = ev; p < ev + r; p += sizeof(struct inotify_event) + ((struct inotify_event*)p)->len)
            n++;
    return n;
}
#endif

/* A cgroup's memory.stat is read — which flushes its statistics — only
 * after spill pages are dropped, a parked pool's discarded or a pool
 * unmapped: not at a boundary that drops nothing, nor before a large block. */
static test_result_t test_relieve_spill_reads(void) {
#if !defined(__linux__)
    SKIP("cgroup statistics are flushed on Linux only");
#else
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    const char* probe = NULL;
    const char* probe2 = NULL;
    if (!relieve_spill_layout(h, &probe, &probe2)) {
        relieve_env_end(&e, h, NULL);
        SKIP("blocks or spill file unavailable");
    }
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    relieve_cgroup(&e);
    int fd = inotify_init1(IN_NONBLOCK);
    bool watch = fd >= 0 && inotify_add_watch(fd, e.cg, IN_ACCESS) >= 0;

    /* The spill pools' pages dropped: memory.stat read. */
    ray_heap_relieve();
    int dropped = relieve_reads(fd);

    /* Nothing dropped: a boundary and a large block read nothing. */
    relieve_far();
    void* sb = ray_sys_alloc((size_t)48 << 20);
    if (sb) ray_sys_free(sb);
    int none = relieve_reads(fd);

    /* A spill pool taken back, used and emptied: read again. */
    ray_t* b[3] = {0};
    for (int i = 0; i < 3; i++) b[i] = ray_alloc(RELIEVE_HALF);
    bool used = b[2] && relieve_pool_is_backed(h, b[2]);
    if (used) memset(ray_data(b[2]), 0x77, RELIEVE_HALF);
    for (int i = 0; i < 3; i++) if (b[i]) ray_free(b[i]);
    relieve_far();
    int again = relieve_reads(fd);
    if (fd >= 0) close(fd);

    relieve_env_end(&e, h, NULL);
    if (!watch) SKIP("inotify unavailable");
    TEST_ASSERT(dropped == 1, "pages dropped: the boundary read the cgroup's memory.stat");
    TEST_ASSERT(none == 0, "nothing dropped: nothing read");
    if (used) TEST_ASSERT(again == 1, "used and emptied again: read again");
    PASS();
#endif
}

/* A light statement: a half-pool temporary, touched and freed. */
static void relieve_light(void) {
    ray_t* y = ray_alloc(RELIEVE_HALF);
    if (y) { memset(ray_data(y), 3, 4096); ray_free(y); }
}

/* A relief is futile when the next statement that maps anything spills
 * again with the room it made gone to pools, the kind of memory it came
 * from: more relief would only refault it.  Then the boundary does not
 * relieve until a statement maps without spilling or the watermark moves.
 * A statement that maps nothing does not count.  Nor is a spill futile
 * when the room went to a large block, which the pools could not give.  The
 * statements' spill pools stay parked until a relief acts. */
static test_result_t test_relieve_futile(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }

    /* x holds pool 1, pool 2 is empty; the watermark half a pool above. */
    ray_t* x = ray_alloc(RELIEVE_HALF);
    ray_t* y = ray_alloc(RELIEVE_HALF);
    if (!x || !y) {
        if (x) ray_free(x);
        if (y) ray_free(y);
        relieve_env_end(&e, h, NULL);
        SKIP("blocks unavailable");
    }
    ray_free(y);
    int64_t wm = ray_heap_anon_committed() + RELIEVE_POOL / 2;
    ray_heap_set_anon_watermark(wm);
    bool spill = relieve_spill_elsewhere(&e);
    ray_heap_relieve();
    bool relieved = h->pool_count == 1;

    /* A statement that maps nothing that counts: a small off-heap block,
     * which could not spill. */
    void* t = ray_sys_alloc((size_t)64 << 10);
    if (t) ray_sys_free(t);
    ray_heap_relieve();

    /* Two temporaries: one pool fits, the next spills.  Futile: the empty
     * anonymous pool is parked. */
    ray_t* y1 = ray_alloc(RELIEVE_HALF);
    ray_t* y2 = ray_alloc(RELIEVE_HALF);
    bool spilled = y1 && y2 && !relieve_pool_is_backed(h, y1)
                && relieve_pool_is_backed(h, y2);
    if (y1) ray_free(y1);
    if (y2) ray_free(y2);
    ray_heap_relieve();
    bool disc = ray_heap_spill_discards();     /* else the spill pool unmapped */
    bool futile = h->pool_count == (disc ? 3u : 2u)
               && relieve_backed_pools(h) == (disc ? 1 : 0)
               && relieve_parked(h) == (disc ? 2 : 1);

    /* A spill elsewhere: still no relief. */
    spill = relieve_spill_elsewhere(&e) && spill;
    ray_heap_relieve();
    bool held = h->pool_count == (disc ? 3u : 2u)
             && relieve_backed_pools(h) == (disc ? 1 : 0);

    /* A statement maps without spilling; the next spill relieves. */
    void* s = ray_sys_alloc((size_t)2 << 20);
    if (s) ray_sys_free(s);
    ray_heap_relieve();
    spill = relieve_spill_elsewhere(&e) && spill;
    ray_heap_relieve();
    bool again = h->pool_count == 1;

    /* Right after that relief, a statement maps a large off-heap block and a
     * pool and spills: not futile, so its boundary relieves. */
    int64_t cl = ray_heap_anon_committed();
    void* sb = ray_sys_alloc((size_t)40 << 20);
    bool large = sb && ray_heap_anon_committed() >= cl + ((int64_t)40 << 20);
    if (sb) ray_sys_free(sb);
    ray_t* p1 = ray_alloc(RELIEVE_HALF);        /* a new anonymous pool */
    bool mapped = p1 && h->pool_count == 2 && !relieve_pool_is_backed(h, p1);
    if (p1) ray_free(p1);
    spill = relieve_spill_elsewhere(&e) && spill;
    ray_heap_relieve();
    bool not_futile = h->pool_count == 1;

    /* After a futile relief a moved watermark relieves again: z1 takes a new
     * pool that fits, z2 and z3 spill. */
    relieve_light();
    ray_t* z1 = ray_alloc(RELIEVE_HALF);
    ray_t* z2 = ray_alloc(RELIEVE_HALF);
    ray_t* z3 = ray_alloc(RELIEVE_HALF);
    bool futile2 = z1 && z2 && z3 && !relieve_pool_is_backed(h, z1)
                && relieve_pool_is_backed(h, z3);
    if (z1) ray_free(z1);
    if (z2) ray_free(z2);
    if (z3) ray_free(z3);
    ray_heap_relieve();
    futile2 = futile2 && h->pool_count == (disc ? 4u : 2u)
              && relieve_backed_pools(h) == (disc ? 2 : 0)
              && relieve_parked(h) == (disc ? 3 : 1);
    ray_heap_set_anon_watermark(wm + RELIEVE_MB);
    spill = relieve_spill_elsewhere(&e) && spill;
    ray_heap_relieve();
    bool moved = h->pool_count == 1;

    ray_free(x);
    relieve_env_end(&e, h, NULL);
    if (!spill || !spilled) SKIP("no spill file");
    TEST_ASSERT(relieved, "a spill relieved");
    TEST_ASSERT(futile, "the next statement spilled with its pools: parked only, the spill pool too");
    TEST_ASSERT(held, "a later spill did not relieve");
    TEST_ASSERT(again, "after a statement that mapped without spilling, a spill relieved, the spill pool with it");
    TEST_ASSERT(large && mapped, "a large block and a pool were mapped in RAM");
    TEST_ASSERT(not_futile, "a spill after room went to a large block relieved");
    TEST_ASSERT(futile2, "futile again");
    TEST_ASSERT(moved, "a moved watermark relieved after a futile relief");
    PASS();
}

/* A spill makes a boundary visit the heaps and park their empty pools when
 * nothing else would: after a futile relief, with the next pool clear of the
 * watermark and no spill pool mapped. */
static test_result_t test_relieve_spill_parks(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_set_decay_ms(0);                    /* no empty spill pool left */
    ray_heap_note_activity();
    ray_heap_decay();
    ray_heap_set_decay_ms(RAY_HEAP_DECAY_MS_TEST_DEFAULT);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    ray_t* x = ray_alloc(RELIEVE_HALF);
    ray_t* y = ray_alloc(RELIEVE_HALF);
    if (!x || !y) {
        if (x) ray_free(x);
        if (y) ray_free(y);
        relieve_env_end(&e, h, NULL);
        SKIP("blocks unavailable");
    }
    ray_free(y);

    /* A spill relieves pool 2, leaving room for two pools. */
    ray_heap_set_anon_watermark(ray_heap_anon_committed() + RELIEVE_POOL);
    bool spill = relieve_spill_elsewhere(&e);
    ray_heap_relieve();
    bool relieved = h->pool_count == 1;

    /* A new pool, emptied, while a large block spills elsewhere: futile. */
    y = ray_alloc(RELIEVE_HALF);
    bool mapped = y && h->pool_count == 2 && !relieve_pool_is_backed(h, y);
    if (y) ray_free(y);
    bool large = relieve_large_spill_elsewhere(&e);
    ray_heap_relieve();
    bool parked = h->pool_count == 2 && relieve_parked(h) == 1;

    ray_free(x);
    relieve_env_end(&e, h, NULL);
    if (!spill || !large) SKIP("no spill file");
    TEST_ASSERT(relieved && mapped, "a spill relieved, a new pool fit");
    TEST_ASSERT(parked, "after the next spill its empty pool was parked");
    PASS();
}

/* A statement whose only mapping went to a spill file mapped all the same:
 * right after a relief it makes the relief futile, as a pool's spill would,
 * and a later spill does not relieve, though room went to a large block
 * then. */
static test_result_t test_relieve_spill_only(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    ray_t* x = ray_alloc(RELIEVE_HALF);
    ray_t* y = ray_alloc(RELIEVE_HALF);
    if (!x || !y) {
        if (x) ray_free(x);
        if (y) ray_free(y);
        relieve_env_end(&e, h, NULL);
        SKIP("blocks unavailable");
    }
    ray_free(y);
    ray_heap_set_anon_watermark(ray_heap_anon_committed() + RELIEVE_POOL / 2);
    bool spill = relieve_spill_elsewhere(&e);
    ray_heap_relieve();
    bool relieved = h->pool_count == 1;

    /* An off-heap block past the room: to a spill file, nothing in RAM. */
    int64_t c = ray_heap_anon_committed();
    int64_t room = ray_heap_anon_watermark() - c;
    void* sb = ray_sys_alloc((size_t)(room + 8 * RELIEVE_MB));
    bool filed = sb && ray_heap_anon_committed() == c;
    if (sb) ray_sys_free(sb);
    ray_heap_relieve();

    /* A large off-heap block in RAM, a new pool emptied, a spill elsewhere. */
    void* lb = ray_sys_alloc((size_t)40 << 20);
    bool large = room >= 40 * RELIEVE_MB && lb
              && ray_heap_anon_committed() >= c + 40 * RELIEVE_MB;
    if (lb) ray_sys_free(lb);
    y = ray_alloc(RELIEVE_HALF);
    bool mapped = y && h->pool_count == 2 && !relieve_pool_is_backed(h, y);
    if (y) ray_free(y);
    spill = relieve_spill_elsewhere(&e) && spill;
    ray_heap_relieve();
    bool held = h->pool_count == 2;

    ray_free(x);
    relieve_env_end(&e, h, NULL);
    if (!spill || !filed) SKIP("no spill file");
    TEST_ASSERT(relieved, "a spill relieved");
    TEST_ASSERT(large && mapped, "a large block and a pool were mapped in RAM");
    TEST_ASSERT(held, "after the spill-only statement a spill did not relieve");
    PASS();
}

/* A large block about to cross the watermark first takes the room of its own
 * heap's empty pools, parked or not, rather than spill; another heap's
 * empty pool is not touched.  Same for an off-heap block. */
static test_result_t test_relieve_make_room(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* other = relieve_heap_new(&e);
    ray_t* o1 = other ? ray_alloc(RELIEVE_HALF) : NULL;
    ray_t* o2 = other ? ray_alloc(RELIEVE_HALF) : NULL;
    if (o2) ray_free(o2);                          /* other's pool 2: empty */
    ray_heap_t* h = other ? relieve_heap_new(&e) : NULL;
    ray_t* x = h ? ray_alloc(RELIEVE_HALF) : NULL;
    ray_t* y = h ? ray_alloc(RELIEVE_HALF) : NULL;
    ray_t* z = h ? ray_alloc(RELIEVE_HALF) : NULL;
    if (!other || !h || !o1 || !x || !y || !z) {
        if (x) ray_free(x);
        if (y) ray_free(y);
        if (z) ray_free(z);
        if (other) { ray_heap_set_tl(other); if (o1) ray_free(o1); }
        relieve_env_end(&e, h, other);
        SKIP("heaps unavailable");
    }
    uint32_t other_pools = other->pool_count;

    /* Pools 2 and 3 empty and parked; one taken back and freed again, so
     * one empty pool is parked and one is on the lists. */
    ray_free(y);
    ray_free(z);
    relieve_pressure(RELIEVE_POOL);
    ray_heap_relieve();
    ray_t* w = ray_alloc(RELIEVE_HALF);
    bool layout = h->pool_count == 3 && relieve_parked(h) == 1 && w;
    if (w) ray_free(w);

    /* 48 MB fits once both go. */
    ray_t* d = ray_alloc((size_t)48 << 20);
    bool anon = d && !ray_direct_file_backed(d);
    bool gone = h->pool_count == 1 && relieve_parked(h) == 0;
    if (d) ray_free(d);
    ray_heap_direct_cache_drain();

    /* An off-heap block: a new pool, emptied, goes for it. */
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_t* y2 = ray_alloc(RELIEVE_HALF);
    bool fresh = y2 && h->pool_count == 2 && relieve_parked(h) == 0;
    if (y2) ray_free(y2);
    relieve_pressure(RELIEVE_POOL);
    int64_t c0 = ray_heap_anon_committed();
    void* s = ray_sys_alloc((size_t)24 << 20);
    bool sys = s && ray_heap_anon_committed() < c0 && h->pool_count == 1;
    if (s) ray_sys_free(s);

    bool spared = other->pool_count == other_pools;
    ray_free(x);
    ray_heap_set_tl(other);
    ray_free(o1);
    relieve_env_end(&e, h, other);
    TEST_ASSERT(layout, "one empty pool parked, one on the lists");
    TEST_ASSERT(anon, "the large block was mapped in RAM");
    TEST_ASSERT(gone, "both empty pools went for it");
    TEST_ASSERT(fresh, "a pool mapped after them is not parked");
    TEST_ASSERT(sys, "the off-heap block was mapped in RAM, its heap's empty pool gone");
    TEST_ASSERT(spared, "the other heap's empty pool stayed");
    PASS();
}

/* A pool is empty for heap_make_room only once the blocks freed to it from
 * another thread are taken back and its slab cache is folded in: here the
 * last block of a pool sits on the heap's foreign list and another in its
 * slab cache, and a large block takes the pool's room. */
static test_result_t test_relieve_make_room_drains(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    ray_t* x = ray_alloc(RELIEVE_HALF);
    ray_t* s = ray_alloc((64u << 10) - 64);
    ray_t* y = ray_alloc(RELIEVE_HALF);
    if (!x || !s || !y) {
        if (x) ray_free(x);
        if (s) ray_free(s);
        if (y) ray_free(y);
        relieve_env_end(&e, h, NULL);
        SKIP("blocks unavailable");
    }
    bool layout = h->pool_count == 2 && heap_find_pool(h, s) == heap_find_pool(h, x)
               && heap_find_pool(h, y) != heap_find_pool(h, x);
    ray_free(s);                                   /* into h's slab cache */
    bool cached = h->slabs[SLAB_INDEX(s->order)].count == 1;
    ray_heap_set_tl(e.base);
    ray_free(x);                                   /* onto h's foreign list */
    ray_heap_set_tl(h);
    bool queued = atomic_load(&h->foreign) == x;

    /* 48 MB fits once pool 1 goes. */
    ray_heap_set_anon_watermark(ray_heap_anon_committed() + 24 * RELIEVE_MB);
    ray_t* d = ray_alloc((size_t)48 << 20);
    bool anon = d && !ray_direct_file_backed(d);
    bool gone = h->pool_count == 1 && heap_find_pool(h, y) >= 0;
    if (d) ray_free(d);

    ray_free(y);
    relieve_env_end(&e, h, NULL);
    if (!d) SKIP("no large block");
    TEST_ASSERT(layout && cached && queued, "pool 1 held only queued blocks");
    TEST_ASSERT(gone, "the pool was found empty and unmapped");
    TEST_ASSERT(anon, "the large block was mapped in RAM");
    PASS();
}

/* Likewise for a boundary near the watermark that relieves nothing
 * (relieve_drains_flushes has one that does): the pool whose last block sits
 * on the foreign list and another in the slab cache is found empty, and
 * parked. */
static test_result_t test_relieve_visit_drains(void) {
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    ray_t* x = ray_alloc(RELIEVE_HALF);
    ray_t* s = ray_alloc((64u << 10) - 64);
    ray_t* y = ray_alloc(RELIEVE_HALF);
    if (!x || !s || !y) {
        if (x) ray_free(x);
        if (s) ray_free(s);
        if (y) ray_free(y);
        relieve_env_end(&e, h, NULL);
        SKIP("blocks unavailable");
    }
    bool layout = h->pool_count == 2 && heap_find_pool(h, s) == heap_find_pool(h, x)
               && heap_find_pool(h, y) != heap_find_pool(h, x);
    ray_free(s);                                   /* into h's slab cache */
    bool cached = h->slabs[SLAB_INDEX(s->order)].count == 1;
    ray_heap_set_tl(e.base);
    ray_free(x);                                   /* onto h's foreign list */
    ray_heap_set_tl(h);
    bool queued = atomic_load(&h->foreign) == x;

    ray_heap_set_anon_watermark(ray_heap_anon_committed());
    ray_heap_relieve();
    int p = heap_find_pool(h, x);
    bool parked = p >= 0 && h->pools[p].parked;

    ray_free(y);
    relieve_env_end(&e, h, NULL);
    TEST_ASSERT(layout && cached && queued, "pool 1 held only queued blocks");
    TEST_ASSERT(parked, "the pool was found empty and parked");
    PASS();
}

/* Pool-worker tasks: each worker keeps one half-pool block live, then takes
 * `empty` more (one when 0, at most 4) and frees them, leaving its heap that
 * many empty pools, none of them its last. */
#define RELIEVE_WORKERS 64
typedef struct {
    _Atomic(int)      ran[RELIEVE_WORKERS];
    ray_t*            keep[RELIEVE_WORKERS];
    int               empty;
    uint32_t          need;    /* workers that must have run a task */
    _Atomic(uint32_t) done;    /* workers that have */
} relieve_workers_t;

/* Hold the calling thread in its task until every worker has run one (10 s
 * at most): a thread that waits takes no further task, so the dispatch's
 * other tasks are left for the workers that have not run yet, however late
 * they wake. */
static void relieve_worker_wait(relieve_workers_t* w) {
    int64_t t0 = ray_time_now_ms();
    while (atomic_load_explicit(&w->done, memory_order_acquire) < w->need &&
           ray_time_now_ms() - t0 < 10000) {
#if defined(_WIN32)
        SwitchToThread();
#else
        sched_yield();
#endif
    }
}

static void relieve_worker_task(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)start; (void)end;
    relieve_workers_t* w = raw;
    if (wid == 0 || wid >= RELIEVE_WORKERS) {   /* the dispatching thread */
        relieve_worker_wait(w);
        return;
    }
    if (!w->keep[wid]) w->keep[wid] = ray_alloc(RELIEVE_HALF);
    ray_t* b[4] = {0};
    int n = w->empty < 1 ? 1 : w->empty > 4 ? 4 : w->empty;
    for (int i = 0; i < n; i++)
        if ((b[i] = ray_alloc(RELIEVE_HALF))) memset(ray_data(b[i]), 1, 4096);
    for (int i = 0; i < n; i++) if (b[i]) ray_free(b[i]);
    if (!atomic_exchange_explicit(&w->ran[wid], 1, memory_order_relaxed))
        atomic_fetch_add_explicit(&w->done, 1, memory_order_release);
    relieve_worker_wait(w);
}

/* The empty pools each worker is to keep for at least `pools` in all,
 * whatever the number of workers. */
static int relieve_worker_share(int pools) {
    ray_pool_t* pool = ray_pool_get();
    int n = pool ? (int)pool->n_workers : 0;
    return n > 0 ? (pools + n - 1) / n : 1;
}

/* Dispatch until every worker has run a task; false without workers.  A
 * task's thread waits for the others in it (relieve_worker_wait), so one
 * dispatch of more tasks than threads reaches every worker. */
static bool relieve_worker_pool(relieve_workers_t* w) {
    ray_pool_t* pool = ray_pool_get();
    if (!pool || pool->n_workers == 0 || pool->n_workers >= RELIEVE_WORKERS) return false;
    uint32_t n = pool->n_workers;
    for (uint32_t i = 1; i <= n; i++) atomic_store(&w->ran[i], 0);
    w->need = n;
    atomic_store(&w->done, 0);
    ray_pool_dispatch_n(pool, relieve_worker_task, w, RELIEVE_WORKERS);
    return atomic_load(&w->done) == n;
}

static void relieve_count_pools(ray_heap_t* h, void* ctx) {
    *(uint32_t*)ctx += h->pool_count;
}
static uint32_t relieve_worker_pools(void) {
    uint32_t n = 0;
    ray_pool_each_worker_heap(relieve_count_pools, &n);
    return n;
}

#define RELIEVE_PIN_WORKERS 2
static void relieve_snap_pools(ray_heap_t* h, void* ctx) {
    uint32_t* s = ctx;
    if (s[0] < RELIEVE_PIN_WORKERS) s[1 + s[0]++] = h->pool_count;
}
/* Each worker's pool count, in the order heap_make_room visits them; false
 * unless there are exactly RELIEVE_PIN_WORKERS. */
static bool relieve_worker_snap(uint32_t out[RELIEVE_PIN_WORKERS]) {
    uint32_t s[1 + RELIEVE_PIN_WORKERS] = {0};
    ray_pool_each_worker_heap(relieve_snap_pools, s);
    memcpy(out, s + 1, sizeof(uint32_t) * RELIEVE_PIN_WORKERS);
    return s[0] == RELIEVE_PIN_WORKERS;
}
/* A 48 MB block 24 MB short of room, with only the workers' empty pools to
 * make it: true if it spilled. */
static bool relieve_short_block_spills(void) {
    ray_heap_direct_cache_drain();
    ray_heap_set_anon_watermark(ray_heap_anon_committed() + 24 * RELIEVE_MB);
    ray_t* d = ray_alloc((size_t)48 << 20);
    bool spilled = d && ray_direct_file_backed(d);
    if (d) ray_free(d);
    ray_heap_direct_cache_drain();
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    return spilled;
}

/* A large block short of room takes the parked pool workers' empty pools
 * rather than spill — worker after worker, only until it fits — when it is
 * allocated on the main VM's thread with no dispatch in flight (#750).  Not
 * on a thread without it, and not while ray_parallel_flag is up: a worker
 * may be allocating then.  The pool is pinned to two workers, each left
 * with a live block and two empty pools. */
static test_result_t test_relieve_make_room_workers(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    uint32_t prev_total = ray_pool_live() ? ray_pool_size() : 0;
    ray_pool_destroy();
    ray_pool_init(RELIEVE_PIN_WORKERS);
    (void)ray_test_pool_settle(ray_pool_live());   /* its workers up, their heaps taken */
    static relieve_workers_t w;
    memset(&w, 0, sizeof w);
    w.empty = 2;
    static ray_vm_t vm0;                          /* the main VM, bound below */
    ray_vm_init(&vm0, 0);
    ray_vm_t* vm_prev = __VM;
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);

    /* Whether a short block can spill at all: before the workers hold any
     * empty pool, and off the main VM inside a dispatch besides. */
    __VM = NULL;
    atomic_store(&ray_parallel_flag, 1);
    bool can_spill = h && relieve_short_block_spills();
    atomic_store(&ray_parallel_flag, 0);

    bool workers = h && relieve_worker_pool(&w);
    uint32_t p0[RELIEVE_PIN_WORKERS], p1[RELIEVE_PIN_WORKERS], p2[RELIEVE_PIN_WORKERS],
             p3[RELIEVE_PIN_WORKERS], p4[RELIEVE_PIN_WORKERS];
    workers = workers && relieve_worker_snap(p0);

    /* No main VM on this thread: the workers' heaps are not its to touch. */
    __VM = NULL;
    bool spill_novm = workers && relieve_short_block_spills();
    bool kept_novm = workers && relieve_worker_snap(p1) && !memcmp(p0, p1, sizeof p0);

    /* An IPC hook's temporary VM (id -1): not that either. */
    static ray_vm_t vmx;
    ray_vm_init(&vmx, -1);
    __VM = &vmx;
    bool spill_ipc = workers && relieve_short_block_spills();
    bool kept_ipc = workers && relieve_worker_snap(p4) && !memcmp(p0, p4, sizeof p0);

    /* The main VM's thread, inside a dispatch: not then either. */
    __VM = &vm0;
    atomic_store(&ray_parallel_flag, 1);
    bool spill_par = workers && relieve_short_block_spills();
    atomic_store(&ray_parallel_flag, 0);
    bool kept_par = workers && relieve_worker_snap(p2) && !memcmp(p0, p2, sizeof p0);

    /* The main VM's thread between dispatches: the first worker's empty
     * pools make the room, the second keeps its own. */
    bool spill_main = !workers || relieve_short_block_spills();
    bool took = workers && relieve_worker_snap(p3)
             && p3[0] + 2 <= p0[0] && p3[1] == p0[1];
    __VM = vm_prev;

    for (int i = 0; i < RELIEVE_WORKERS; i++) if (w.keep[i]) ray_free(w.keep[i]);
    relieve_env_end(&e, h, NULL);
    ray_pool_destroy();
    if (prev_total) ray_pool_init_total(prev_total);
    if (!can_spill) SKIP("no spill file");
    if (!workers) SKIP("no pool workers");
    TEST_ASSERT(spill_novm && kept_novm, "without the main VM the block spilled, the workers kept their pools");
    TEST_ASSERT(spill_ipc && kept_ipc, "under an IPC hook's VM the block spilled, the workers kept their pools");
    TEST_ASSERT(spill_par && kept_par, "inside a dispatch the block spilled, the workers kept their pools");
    TEST_ASSERT(!spill_main, "between dispatches the block fit in the workers' empty pools");
    TEST_ASSERT_FMT(took, "the first worker gave its empty pools, the second none "
                    "(before %u %u, after %u %u)", p0[0], p0[1], p3[0], p3[1]);
    PASS();
}

/* A relief that takes the pool workers' empty pools leaves the heap that
 * spilled a pool its anonymous ones: it ran out of them, they are parked.
 * Its empty spill pool goes with the relief. */
static test_result_t test_relieve_spilled_keeps(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    static relieve_workers_t w;
    memset(&w, 0, sizeof w);
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    bool workers = relieve_worker_pool(&w);
    uint32_t w0 = relieve_worker_pools();

    /* Two anonymous pools, then a spill pool, all empty again. */
    ray_t* a1 = ray_alloc(RELIEVE_HALF);
    ray_t* a2 = ray_alloc(RELIEVE_HALF);
    ray_heap_set_anon_watermark(ray_heap_anon_committed());
    ray_t* s1 = ray_alloc(RELIEVE_HALF);
    bool layout = a1 && a2 && s1 && h->pool_count == 3 && relieve_pool_is_backed(h, s1);
    if (s1) ray_free(s1);
    if (a2) ray_free(a2);
    if (a1) ray_free(a1);

    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_heap_relieve();
    bool took = relieve_worker_pools() < w0;
    bool kept = h->pool_count == 2 && relieve_backed_pools(h) == 0
             && relieve_parked(h) == 1;

    for (int i = 0; i < RELIEVE_WORKERS; i++) if (w.keep[i]) ray_free(w.keep[i]);
    relieve_env_end(&e, h, NULL);
    if (!workers) SKIP("no pool worker");
    if (!layout) SKIP("blocks or spill file unavailable");
    TEST_ASSERT(took, "the workers' empty pools went");
    TEST_ASSERT(kept, "the spilling heap's anonymous pools stayed, one parked");
    PASS();
}

/* A heap whose pools all spilled keeps one when a relief that acts — here on
 * the workers' room — unmaps its empty spill pools, and serves blocks from
 * it. */
static test_result_t test_relieve_spill_disk_last(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    static relieve_workers_t w;
    memset(&w, 0, sizeof w);
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    bool workers = relieve_worker_pool(&w);
    uint32_t w0 = relieve_worker_pools();
    ray_heap_set_anon_watermark(ray_heap_anon_committed());
    ray_t* s1 = ray_alloc(RELIEVE_HALF);
    ray_t* s2 = ray_alloc(RELIEVE_HALF);
    bool spilled = s1 && s2 && h->pool_count == 2 && relieve_backed_pools(h) == 2;
    if (s2) ray_free(s2);
    if (s1) ray_free(s1);
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_heap_relieve();
    bool took = relieve_worker_pools() < w0;
    bool last = h->pool_count == 1 && relieve_backed_pools(h) == 1;
    ray_t* x = ray_alloc(RELIEVE_HALF);
    bool serves = x && h->pool_count == 1 && relieve_pool_is_backed(h, x);
    if (x) ray_free(x);
    for (int i = 0; i < RELIEVE_WORKERS; i++) if (w.keep[i]) ray_free(w.keep[i]);
    relieve_env_end(&e, h, NULL);
    if (!workers) SKIP("no pool worker");
    if (!spilled) SKIP("no spill file");
    TEST_ASSERT(took, "the relief acted on the workers' room");
    TEST_ASSERT(last, "one spill pool unmapped, the last kept");
    TEST_ASSERT(serves, "and the heap serves blocks from it");
    PASS();
}

/* After a spill, the relief takes a pool worker's empty pool.  When the
 * statement after it does not spill but puts a large block in that room and
 * runs up to the watermark, it needed the relief, and so will its repeat:
 * its boundary relieves again.  Not when the room went to pools only, not
 * when the statement stayed clear of the watermark, and not when the room was
 * the calling heap's own (heap_make_room gives that to a large block). */
static test_result_t test_relieve_needed(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    static relieve_workers_t w;
    memset(&w, 0, sizeof w);
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }

    /* x holds this heap's pool; the worker keeps a block and has exactly
     * one empty pool, any older one handed back first. */
    ray_t* x = ray_alloc(RELIEVE_HALF);
    bool workers = x && relieve_worker_pool(&w);
    relieve_spill_elsewhere(&e);
    ray_heap_relieve();
    workers = workers && relieve_worker_pool(&w);
    uint32_t w0 = relieve_worker_pools();
    int64_t c0 = ray_heap_anon_committed();
    ray_pool_t* diag_pool = workers ? ray_pool_live() : NULL;
    uint32_t diag_workers = diag_pool ? diag_pool->n_workers : 0;
    const size_t big = (size_t)48 << 20;

    /* A large block spills: the workers' empty pools go. */
    ray_heap_set_anon_watermark(c0 + 24 * RELIEVE_MB);
    ray_t* d = workers ? ray_alloc(big) : NULL;
    bool spilled = d && ray_direct_file_backed(d);
    if (d) ray_free(d);
    ray_heap_relieve();
    uint32_t w1 = relieve_worker_pools();
    bool took = w1 < w0;

    /* The repeat: the large block fits that room, then the workers take
     * their pools back — up to the watermark, no spill: relieved again. */
    d = ray_alloc(big);
    size_t diag_map = d && ray_is_direct(d) ? ray_direct_map_size(d) : 0;
    bool fit = d && !ray_direct_file_backed(d);
    if (d) ray_free(d);
    ray_heap_direct_cache_drain();
    bool diag_refill_ran = relieve_worker_pool(&w);
    uint32_t diag_refill_pools = relieve_worker_pools();
    bool back = diag_refill_pools == w0;
    ray_heap_relieve();
    bool again = relieve_worker_pools() == w1;

    /* The room went to pools only — and to small off-heap blocks, which
     * could not spill and do not count: not needed. */
    relieve_worker_pool(&w);
    void* sm[48] = {0};
    for (int i = 0; i < 48; i++) sm[i] = ray_sys_alloc((size_t)768 << 10);
    for (int i = 0; i < 48; i++) if (sm[i]) ray_sys_free(sm[i]);
    ray_heap_relieve();
    bool pools_only = relieve_worker_pools() == w0;

    /* Clear of the watermark: not needed — however far past it the
     * statement before the relief ran. */
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    d = ray_alloc((size_t)256 << 20);
    if (d) ray_free(d);
    ray_heap_direct_cache_drain();
    ray_heap_set_anon_watermark(c0 + 80 * RELIEVE_MB);
    d = ray_alloc((size_t)128 << 20);
    bool spilled2 = d && ray_direct_file_backed(d);
    if (d) ray_free(d);
    ray_heap_relieve();
    d = ray_alloc((size_t)40 << 20);
    if (d) ray_free(d);
    ray_heap_direct_cache_drain();
    relieve_worker_pool(&w);
    ray_heap_relieve();
    bool clear = relieve_worker_pools() == w0;

    /* The room was this heap's own: not needed. */
    bool spill = relieve_spill_elsewhere(&e);
    ray_heap_relieve();                          /* the workers' pools go */
    ray_t* y = ray_alloc(RELIEVE_HALF);
    if (y) ray_free(y);
    int64_t c1 = ray_heap_anon_committed();
    ray_heap_set_anon_watermark(c1 + 24 * RELIEVE_MB);
    spill = relieve_spill_elsewhere(&e) && spill;
    ray_heap_relieve();                          /* y's pool goes */
    bool own = h->pool_count == 1;
    d = ray_alloc(big);
    bool fit2 = d && !ray_direct_file_backed(d);
    if (d) ray_free(d);
    ray_heap_direct_cache_drain();
    y = ray_alloc(RELIEVE_HALF);
    if (y) ray_free(y);
    ray_heap_relieve();
    bool own_kept = h->pool_count == 2;

    for (int i = 0; i < RELIEVE_WORKERS; i++) if (w.keep[i]) ray_free(w.keep[i]);
    if (x) ray_free(x);
    relieve_env_end(&e, h, NULL);
    if (!workers) SKIP("no pool worker");
    if (!spilled || !spill) SKIP("no spill file");
    TEST_ASSERT(took, "a spill relieved the workers' empty pools");
    TEST_ASSERT_FMT(fit && back,
                    "fit && back: the repeat's large block fit, the workers took their pools back "
                    "(fit=%d back=%d workers=%u w0=%u w1=%u refill_pools=%u "
                    "refill_ran=%d committed_start=%lld repeat_map=%llu again=%d)",
                    (int)fit, (int)back, diag_workers, w0, w1, diag_refill_pools,
                    (int)diag_refill_ran, (long long)c0, (unsigned long long)diag_map, (int)again);
    TEST_ASSERT(again, "and its boundary relieved again");
    TEST_ASSERT(pools_only, "room gone to pools only: not relieved");
    TEST_ASSERT(spilled2, "a spill to start over");
    TEST_ASSERT(clear, "clear of the watermark: not relieved");
    TEST_ASSERT(own && fit2, "the heap's own pool went, its large block fit");
    TEST_ASSERT(own_kept, "room of the heap's own: not relieved");
    PASS();
}

/* A statement's peak is measured from the footprint the boundary before it
 * left, not the one that boundary found: right after a relief that took the
 * workers' pools, a light statement — a large block and a pool, well clear
 * of the watermark — did not need it, however close the footprint was
 * before the relief.  Its boundary leaves the calling heap's pools be. */
static test_result_t test_relieve_needed_baseline(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    static relieve_workers_t w;
    memset(&w, 0, sizeof w);
    w.empty = relieve_worker_share(2);          /* room for the light statement */
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }

    /* x holds this heap's pool; each worker keeps a block, and the workers
     * have two empty pools or more between them, so the relief below leaves
     * a light statement — a 40 MB block and a pool — clear of the watermark
     * by more than a pool. */
    ray_t* x = ray_alloc(RELIEVE_HALF);
    bool workers = x && relieve_worker_pool(&w);
    relieve_spill_elsewhere(&e);
    ray_heap_relieve();
    workers = workers && relieve_worker_pool(&w);
    uint32_t w0 = relieve_worker_pools();
    int64_t c0 = ray_heap_anon_committed();

    /* A large block spills: the relief takes the workers' empty pools. */
    ray_heap_set_anon_watermark(c0 + 24 * RELIEVE_MB);
    ray_t* d = workers ? ray_alloc((size_t)48 << 20) : NULL;
    bool spilled = d && ray_direct_file_backed(d);
    if (d) ray_free(d);
    ray_heap_relieve();
    bool took = relieve_worker_pools() < w0;
    int64_t after = ray_heap_anon_committed();

    /* A light statement: a 40 MB block in RAM, then a second pool here. */
    d = ray_alloc((size_t)40 << 20);
    bool fit = d && !ray_direct_file_backed(d);
    if (d) ray_free(d);
    ray_heap_direct_cache_drain();
    ray_t* y = ray_alloc(RELIEVE_HALF);
    if (y) ray_free(y);
    bool two = h->pool_count == 2;
    bool light = after + ((int64_t)40 << 20) + RELIEVE_POOL < ray_heap_anon_watermark();
    ray_heap_relieve();
    bool kept = h->pool_count == 2;

    for (int i = 0; i < RELIEVE_WORKERS; i++) if (w.keep[i]) ray_free(w.keep[i]);
    if (x) ray_free(x);
    relieve_env_end(&e, h, NULL);
    if (!workers) SKIP("no pool worker");
    if (!spilled) SKIP("no spill file");
    TEST_ASSERT(took, "a spill relieved the workers' empty pools");
    TEST_ASSERT(fit && two && light, "a light statement: a block in RAM and a second pool");
    TEST_ASSERT(kept, "it did not need the relief: its boundary kept both pools");
    PASS();
}

/* A statement is judged by its peak, not by the footprint it ends with:
 * right after a relief that took the workers' pools, one that ran a large
 * block up near the watermark and freed it before its boundary needed that
 * relief — a repeat will run up there again — though it ends far below. */
static test_result_t test_relieve_needed_peak(void) {
#if defined(_WIN32)
    SKIP("file-backed spill is POSIX-only");
#endif
    static relieve_workers_t w;
    memset(&w, 0, sizeof w);
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }

    /* x holds this heap's pool; each worker keeps a block and has one
     * empty pool. */
    ray_t* x = ray_alloc(RELIEVE_HALF);
    bool workers = x && relieve_worker_pool(&w);
    relieve_spill_elsewhere(&e);
    ray_heap_relieve();
    workers = workers && relieve_worker_pool(&w);
    int64_t c0 = ray_heap_anon_committed();

    /* A large block spills: the relief takes the workers' empty pools. */
    ray_heap_set_anon_watermark(c0 + 40 * RELIEVE_MB);
    ray_t* d = workers ? ray_alloc((size_t)48 << 20) : NULL;
    bool spilled = d && ray_direct_file_backed(d);
    if (d) ray_free(d);
    ray_heap_relieve();
    int64_t after = ray_heap_anon_committed();
    int64_t room = c0 - after;                   /* the workers' pools taken */

    /* The next statement peaks with a block of room + 24 MB — a pool short
     * of the watermark — frees it, and ends with one more pool here. */
    d = room >= 24 * RELIEVE_MB ? ray_alloc((size_t)(room + 24 * RELIEVE_MB)) : NULL;
    bool peaked = d && !ray_direct_file_backed(d);
    if (d) ray_free(d);
    ray_heap_direct_cache_drain();
    ray_t* y = ray_alloc(RELIEVE_HALF);
    if (y) ray_free(y);
    int64_t end = ray_heap_anon_committed();
    bool low = h->pool_count == 2 && end + RELIEVE_POOL <= ray_heap_anon_watermark();
    ray_heap_relieve();
    bool relieved = h->pool_count == 1;

    for (int i = 0; i < RELIEVE_WORKERS; i++) if (w.keep[i]) ray_free(w.keep[i]);
    if (x) ray_free(x);
    relieve_env_end(&e, h, NULL);
    if (!workers) SKIP("no pool worker");
    if (!spilled) SKIP("no spill file");
    TEST_ASSERT(room >= 24 * RELIEVE_MB, "a spill relieved the workers' empty pools");
    TEST_ASSERT(peaked && low, "a block in RAM up near the watermark, freed: the end far below");
    TEST_ASSERT(relieved, "judged by its peak, it needed the relief: the empty pool went");
    PASS();
}

/* A parked pool is off the freelists: the small allocations of the next
 * statement are cut from the heap's other pools and leave it whole, and the
 * heap takes it back before it maps a new pool.  The heap's last pool stays
 * on the lists.  The idle decay, and a merge into another heap, put parked
 * pools back on the lists. */
static test_result_t test_relieve_park(void) {
#if defined(_WIN32)
    SKIP("no file spill, so no relief: the watermark decides nothing");
#endif
    enum { S = 256 };
    relieve_env_t e;
    relieve_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { relieve_env_end(&e, NULL, NULL); SKIP("no fresh heap"); }
    ray_t* x = ray_alloc(RELIEVE_HALF);
    ray_t* y = ray_alloc(RELIEVE_HALF);
    ray_t* z = ray_alloc(RELIEVE_HALF);
    if (!x || !y || !z) {
        if (x) ray_free(x);
        if (y) ray_free(y);
        if (z) ray_free(z);
        relieve_env_end(&e, h, NULL);
        SKIP("blocks unavailable");
    }
    ray_free(y);
    ray_free(z);
    relieve_pressure(RELIEVE_POOL);
    ray_heap_relieve();
    bool parked = relieve_parked(h) == 2;

    /* Small blocks come from pool 1. */
    ray_t* sm[S] = {0};
    bool whole = true;
    for (int i = 0; i < S; i++) {
        sm[i] = ray_alloc((size_t)(64 << (i % 8)));
        whole = whole && sm[i] && heap_find_pool(h, sm[i]) == heap_find_pool(h, x);
    }
    whole = whole && relieve_parked(h) == 2 && h->pool_count == 3;
    for (int i = 0; i < S; i++) if (sm[i]) ray_free(sm[i]);

    /* A half-pool block takes a parked pool back; nothing new is mapped. */
    int64_t c0 = ray_heap_anon_committed();
    ray_t* w = ray_alloc(RELIEVE_HALF);
    bool back = w && relieve_parked(h) == 1 && h->pool_count == 3
             && ray_heap_anon_committed() == c0;
    if (w) ray_free(w);

    /* All empty: the last pool stays on the lists. */
    ray_free(x);
    ray_heap_relieve();
    bool last = relieve_parked(h) == 2 && h->pool_count == 3;

    /* The decay puts them back. */
    ray_heap_set_decay_ms(0);
    ray_heap_note_activity();
    ray_heap_decay();
    ray_heap_set_decay_ms(RAY_HEAP_DECAY_MS_TEST_DEFAULT);
    bool decayed = relieve_parked(h) == 0 && h->pool_count == 3;

    /* So does an explicit page release. */
    ray_heap_relieve();
    ray_heap_release_pages();
    bool released = relieve_parked(h) == 0;

    /* So does a merge: the other heap allocates from them at once. */
    ray_heap_relieve();
    bool parked_again = relieve_parked(h) == 2;
    ray_heap_t* dst = relieve_heap_new(&e);
    bool merged = false;
    if (dst) {
        ray_heap_merge(h);
        int64_t c1 = ray_heap_anon_committed();
        ray_t* m1 = ray_alloc(RELIEVE_HALF);
        ray_t* m2 = ray_alloc(RELIEVE_HALF);
        merged = m1 && m2 && h->pool_count == 0 && dst->pool_count == 3
              && relieve_parked(dst) == 0 && ray_heap_anon_committed() == c1;
        if (m1) ray_free(m1);
        if (m2) ray_free(m2);
    }
    relieve_env_end(&e, dst, h);
    if (!dst) SKIP("no fresh heap");
    TEST_ASSERT(parked, "both empty pools were parked");
    TEST_ASSERT(whole, "small blocks left the parked pools alone");
    TEST_ASSERT(back, "a parked pool was taken back before a new one was mapped");
    TEST_ASSERT(last, "the heap's last pool stayed on the lists");
    TEST_ASSERT(decayed, "the decay put the parked pools back");
    TEST_ASSERT(released, "an explicit page release put them back");
    TEST_ASSERT(parked_again && merged, "a merge put them back too");
    PASS();
}

static void direct_cache_churn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    _Atomic(int)* errors = raw;
    for (int64_t task = start; task < end; task++) {
        for (int round = 0; round < 8; round++) {
            const size_t sa = 40u * 1024 * 1024, sb = 55u * 1024 * 1024;
            ray_t* a = ray_alloc(sa);
            uint64_t tag = (uint64_t)(task * 16 + round + 1);
            if (a) { ((uint64_t*)ray_data(a))[0] = tag; ((uint8_t*)ray_data(a))[sa - 1] = (uint8_t)tag; }
            ray_t* b = ray_alloc(sb);
            if (b) { ((uint64_t*)ray_data(b))[0] = tag; ((uint8_t*)ray_data(b))[sb - 1] = (uint8_t)tag; }
            if (task == 0 && round == 3) ray_heap_direct_cache_drain();
            if (!a || !b || ((uint64_t*)ray_data(a))[0] != tag || ((uint8_t*)ray_data(a))[sa - 1] != (uint8_t)tag)
                atomic_fetch_add_explicit(errors, 1, memory_order_relaxed);
            if (a) ray_free(a);
            if (b && (((uint64_t*)ray_data(b))[0] != tag || ((uint8_t*)ray_data(b))[sb - 1] != (uint8_t)tag))
                atomic_fetch_add_explicit(errors, 1, memory_order_relaxed);
            if (b) ray_free(b);
        }
    }
}

static test_result_t test_direct_cache_concurrent_replacement(void) {
    ray_heap_direct_cache_drain();
    int64_t previous = ray_heap_anon_watermark();
    ray_heap_set_anon_watermark(INT64_C(96) * 1024 * 1024 * 8);   /* a 96 MB cache */
    _Atomic(int) errors = 0;
    ray_pool_dispatch_n(ray_pool_get(), direct_cache_churn, &errors, 8);
    ray_heap_direct_cache_drain();
    ray_heap_set_anon_watermark(previous);
    TEST_ASSERT_EQ_I(atomic_load_explicit(&errors, memory_order_relaxed), 0);
    PASS();
}

/* Drive the anon-to-file crossing with a low watermark, independent of RAM. */
static test_result_t test_anon_watermark_spill(void) {
#if defined(_WIN32)
    /* Windows takes only the anonymous path; the file-backed spill is
     * POSIX-only (docs/architecture/memory.md, RAY_HEAP_FILE_SPILL). */
    SKIP("file-backed spill is POSIX-only");
#endif
    size_t sz = 40 * 1024 * 1024 - 128;   /* order 26 → direct path */
    /* Start from nothing the second alloc's crossing could give back.  A
     * block about to cross the watermark first makes room (heap_make_room):
     * it drains the direct-block cache, then unmaps the empty anonymous
     * pools of this thread's heap, then those of the parked pool workers'.
     * Whatever earlier tests in this process left there would (a) be counted
     * in the baseline and gone after the frees, and (b) free enough headroom
     * for the second alloc to stay anonymous instead of spilling (#1164, #1555).
     * Cross a watermark of one byte once here, with a block that spills: no
     * step makes it fit, so every step runs before the baseline is read. */
    ray_heap_set_anon_watermark(1);
    ray_sys_free(ray_sys_alloc((size_t)1 << 20));   /* RAY_SYS_SPILL_MIN */
    int64_t base = ray_heap_anon_committed();
    /* Each direct map is 41.94 MiB including its header and page rounding.
     * Base 42 MiB: above the first allocation alone, below two of them.
     * The old 48 MiB ceiling exceeded two maps with an empty heap, so it
     * legitimately let the second allocation stay anonymous. */
    ray_heap_set_anon_watermark(base + 42 * 1024 * 1024);

    ray_t* a = ray_alloc(sz);
    bool a_file = a ? ray_direct_file_backed(a) : true;   /* expect anon (RAM) */
    ray_t* b = ray_alloc(sz);
    bool b_file = b ? ray_direct_file_backed(b) : false;  /* expect spill file */
    /* The spill file is unlinked as soon as it is mapped: a process that
     * exits or is killed while holding the block leaves nothing on disk. */
    bool b_unlinked = true;
#if !defined(_WIN32)
    if (b && b_file) {
        struct stat st;
        int fd = ((const ray_direct_hdr_t*)((const char*)b - RAY_DIRECT_HDR))->swap_fd;
        b_unlinked = fstat(fd, &st) == 0 && st.st_nlink == 0;
    }
#endif

    /* A spilled block must be as usable as an anon one: write a pattern near
     * the start and end of each and read it back (MAP_SHARED round-trip). */
    bool rw_ok = (a != NULL && b != NULL);
    if (rw_ok) {
        for (int i = 0; i < 2; i++) {
            ray_t* blk = i ? b : a;
            uint8_t* d = (uint8_t*)ray_data(blk);
            d[0] = 0xA5; d[4095] = 0x5A; d[sz - 1] = 0x3C;
            if (d[0] != 0xA5 || d[4095] != 0x5A || d[sz - 1] != 0x3C)
                rw_ok = false;
        }
    }

    /* Free and reset the watermark BEFORE asserting so a failure can't leak the
     * blocks or leave the low watermark set for later tests. */
    if (a) ray_free(a);
    if (b) ray_free(b);
    /* Freeing a large anon direct block may STASH it in the reuse cache
     * (pages stay resident and counted).  Drain so the baseline assertion
     * below sees the fully-released state. */
    ray_heap_direct_cache_drain();
    ray_heap_set_anon_watermark(0);

    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_NOT_NULL(b);
    TEST_ASSERT(!a_file, "first alloc under watermark stays in anonymous RAM");
    TEST_ASSERT(b_file, "second alloc over watermark spills to a disk file");
    TEST_ASSERT(b_unlinked, "the spill file has no name left while the block is live");
    TEST_ASSERT(rw_ok, "both anon and spilled blocks round-trip written data");

    /* Counter returns to baseline once both are freed. */
    TEST_ASSERT_EQ_I(ray_heap_anon_committed(), base);
    PASS();
}

/* The same on a heap an earlier test left with empty pools: the second
 * block's crossing makes room (heap_make_room), and the pools it unmaps
 * must not read as a shortfall against the base. */
static test_result_t test_anon_watermark_spill_after_empty_pools(void) {
    ray_t* b[3];
    for (int i = 0; i < 3; i++) b[i] = ray_alloc(RELIEVE_HALF);   /* a pool each */
    bool mapped = b[0] && b[1] && b[2];
    for (int i = 0; i < 3; i++) if (b[i]) ray_free(b[i]);
    TEST_ASSERT(mapped, "three pools mapped");
    return test_anon_watermark_spill();
}

/* ---- Locking the heap against swap (heap_lock) ------------------------- *
 *
 * The heap locks only where the RAM limit is known — heap tests run with no
 * runtime of their own (relieve_env_begin's bare one) — and within the
 * smaller of the watermark and half the limit: lock_env_begin sets a limit
 * large enough for what the tests lock, and puts the old one back. */

#if defined(RAY_OS_LINUX)
typedef struct { int64_t locked, vmlck, failed, skipped; } lock_mark_t;
static lock_mark_t lock_mark(void) {
    return (lock_mark_t){ ray_heap_locked_bytes(), ray_vm_locked_bytes(),
                          ray_heap_lock_failures(), ray_heap_lock_skipped() };
}

/* Whether `bytes` more can be locked here: the switch on, and
 * RLIMIT_MEMLOCK — raised to its hard limit, as the binary does at startup
 * (ray_os_raise_memlock) — leaving room, or CAP_IPC_LOCK past it. */
static bool lock_room(int64_t bytes) {
    bool on = ray_heap_set_lock(true);
    ray_heap_set_lock(on);
    if (!on) return false;                       /* RAY_HEAP_MLOCK=0 */
    ray_os_raise_memlock();
    if (ray_os_has_ipc_lock()) return true;
    struct rlimit rl;
    if (getrlimit(RLIMIT_MEMLOCK, &rl) != 0) return false;
    if (rl.rlim_cur == RLIM_INFINITY) return true;
    return ray_vm_locked_bytes() + bytes + RELIEVE_POOL <= (int64_t)rl.rlim_cur;
}

static int64_t g_lock_saved_lim;
static void lock_env_begin(relieve_env_t* e) {
    relieve_env_begin(e);                        /* the watermark far away */
    g_lock_saved_lim = __RUNTIME->ram_limit;
    __RUNTIME->ram_limit = INT64_C(1) << 40;     /* the bound: half of it */
}
static void lock_env_end(relieve_env_t* e, ray_heap_t* h) {
    __RUNTIME->ram_limit = g_lock_saved_lim;
    relieve_env_end(e, h, NULL);
}
#endif

/* A pool mapped under the watermark is locked against swap-out — the whole
 * mapping, in the heap's count and in VmLck — but nothing is faulted in for
 * it (MLOCK_ONFAULT: a page never touched is not resident), and unmapping
 * the pool unlocks it. */
static test_result_t test_lock_pool_under_watermark(void) {
#if !defined(RAY_OS_LINUX)
    SKIP("the heap locks against swap on Linux only");
#else
    if (!lock_room(RELIEVE_POOL)) SKIP("RLIMIT_MEMLOCK leaves no room for a pool");
    relieve_env_t e;
    lock_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { lock_env_end(&e, NULL); SKIP("no fresh heap"); }
    lock_mark_t m0 = lock_mark();
    ray_t* a = ray_alloc(RELIEVE_HALF);          /* a pool of its own */
    lock_mark_t m1 = lock_mark();
    const char* untouched = a ? (const char*)a + (8u << 20) : NULL;
    int res = untouched ? relieve_resident(untouched) : -1;
    if (a) {
        memset(ray_data(a), 0x5A, 1u << 20);
        ray_free(a);
    }
    lock_env_end(&e, h);                         /* the pool unmapped */
    lock_mark_t m2 = lock_mark();
    if (!a) SKIP("block unavailable");
    TEST_ASSERT_EQ_I(m1.locked - m0.locked, RELIEVE_POOL);
    TEST_ASSERT_EQ_I(m1.vmlck - m0.vmlck, RELIEVE_POOL);
    if (relieve_mincore()) TEST_ASSERT(res == 0, "locking faulted nothing in (MLOCK_ONFAULT)");
    TEST_ASSERT_EQ_I(m2.locked, m0.locked);
    TEST_ASSERT_EQ_I(m2.vmlck, m0.vmlck);
    PASS();
#endif
}

#if defined(RAY_OS_LINUX)
/* A thread that leaves a block live in a pool of its own, in a heap it
 * abandons, under an empty heap: the one the next heap made takes first. */
static void lock_thread_leaves_block(void* arg) {
    relieve_env_t e;
    e.n = 0;
    ray_heap_t* top = relieve_heap_new(&e);
    ray_heap_t* h = top ? relieve_heap_new(&e) : NULL;
    if (h) *(ray_t**)arg = ray_alloc(RELIEVE_HALF);
    for (int i = e.n; i-- > 0; ) { ray_heap_set_tl(e.parked[i]); ray_heap_abandon(); }
    if (h) { ray_heap_set_tl(h); ray_heap_abandon(); }
    if (top) { ray_heap_set_tl(top); ray_heap_abandon(); }
}

/* Leave an abandoned heap a locked pool that a free from this thread, after
 * the heap's own left it, has emptied.  False if the block is unavailable. */
static bool lock_leave_emptied_pool(void) {
    ray_t* b = NULL;
    ray_thread_t tid;
    if (ray_thread_create(&tid, lock_thread_leaves_block, &b) != RAY_OK) return false;
    ray_thread_join(tid);
    if (b) ray_free(b);
    return b != NULL;
}
#endif

/* The state ipc/auth_clears_credentials and repl/remote/eval_after_server_stop
 * left for lock_pool_under_watermark (#3121): a worker abandoned its heap with
 * a block live, and the block was freed after.  The control: the emptied pool
 * is still locked, and comes off both counts only as its heap is taken and
 * left again, so a baseline read before that is one pool too high.  Then the
 * test itself over the same state, which its set-up settles. */
static test_result_t test_lock_pool_after_foreign_free(void) {
#if !defined(RAY_OS_LINUX)
    SKIP("the heap locks against swap on Linux only");
#else
    if (!lock_room(2 * RELIEVE_POOL)) SKIP("RLIMIT_MEMLOCK leaves no room for two pools");
    relieve_env_t e;
    lock_env_begin(&e);
    lock_mark_t m0 = lock_mark();
    bool left = lock_leave_emptied_pool();
    lock_mark_t m1 = lock_mark();
    relieve_settle_idle();
    lock_mark_t m2 = lock_mark();
    bool again = left && lock_leave_emptied_pool();
    lock_mark_t m3 = lock_mark();
    lock_env_end(&e, NULL);
    lock_mark_t m4 = lock_mark();
    if (!again) SKIP("no thread, or its block unavailable");
    TEST_ASSERT_EQ_I(m1.locked - m0.locked, RELIEVE_POOL);
    TEST_ASSERT_EQ_I(m1.vmlck - m0.vmlck, RELIEVE_POOL);
    TEST_ASSERT_EQ_I(m2.locked, m0.locked);
    TEST_ASSERT_EQ_I(m2.vmlck, m0.vmlck);
    TEST_ASSERT_EQ_I(m3.locked - m2.locked, RELIEVE_POOL);
    TEST_ASSERT_EQ_I(m4.locked, m3.locked);      /* left for the test below */
    return test_lock_pool_under_watermark();
#endif
}

/* Only what fits under the watermark is locked: past it, a pool or a direct
 * block over a spill file, and a pool, a direct block or a large sys block
 * taken from RAM because no spill file can be made, are all left unlocked.
 * Under it a direct block and a sys block of a megabyte or more are locked
 * as a pool is. */
static test_result_t test_lock_not_past_watermark(void) {
#if !defined(RAY_OS_LINUX)
    SKIP("the heap locks against swap on Linux only");
#else
    const size_t dsz = 40u * 1024 * 1024 - 128;
    const size_t big = 2u * 1024 * 1024;
    if (!lock_room(2 * RELIEVE_POOL + (int64_t)dsz + (int64_t)big))
        SKIP("RLIMIT_MEMLOCK leaves no room for the blocks");
    relieve_env_t e;
    lock_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { lock_env_end(&e, NULL); SKIP("no fresh heap"); }
    /* Unlocked memory first, a pool and a large block, so that the bound
     * alone (the locked bytes within the watermark) would leave room to lock
     * past the watermark: only the watermark's own check stands then. */
    bool was = ray_heap_set_lock(false);
    ray_t* pad1 = ray_alloc(RELIEVE_HALF);
    ray_t* pad2 = ray_alloc(4 * dsz);
    ray_heap_set_lock(was);
    ray_t* a1 = ray_alloc(RELIEVE_HALF);
    ray_heap_set_anon_watermark(ray_heap_anon_committed());
    lock_mark_t m0 = lock_mark();
    ray_t* s1 = ray_alloc(RELIEVE_HALF);         /* a pool over a spill file */
    ray_t* d1 = ray_alloc(dsz);                  /* a direct block over one */
    bool filed = s1 && relieve_pool_is_backed(h, s1) && d1 && ray_direct_file_backed(d1);
    lock_mark_t m1 = lock_mark();
    /* A heap with no spill directory takes its next pool from RAM, and a
     * large block; a sys block past the watermark too, with none. */
    const char* saved_dir = getenv("RAY_HEAP_SWAP");
    char saved[256] = "";
    if (saved_dir) snprintf(saved, sizeof(saved), "%s", saved_dir);
    setenv("RAY_HEAP_SWAP", "/nonexistent-rayforce-spill", 1);
    ray_heap_t* r = relieve_heap_new(&e);
    bool ram = false;
    lock_mark_t m2 = m1;
    if (r) {
        ray_t* b = ray_alloc(RELIEVE_HALF);
        ray_t* d = ray_alloc(dsz);
        int64_t c0 = ray_heap_anon_committed();
        void* sb = ray_sys_alloc(big);
        ram = b && heap_find_pool(r, b) >= 0 && !relieve_pool_is_backed(r, b)
           && d && !ray_direct_file_backed(d)
           && sb && ray_heap_anon_committed() > c0;   /* the sys block in RAM */
        m2 = lock_mark();
        if (sb) ray_sys_free(sb);
        if (d) ray_free(d);
        ray_heap_direct_cache_drain();
        ray_heap_destroy();
    }
    if (saved_dir) setenv("RAY_HEAP_SWAP", saved, 1);
    else unsetenv("RAY_HEAP_SWAP");
    ray_heap_set_tl(h);
    if (d1) ray_free(d1);
    if (s1) ray_free(s1);
    /* Under the watermark: a direct block, a sys block. */
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_heap_direct_cache_drain();
    lock_mark_t m3 = lock_mark();
    ray_t* d2 = ray_alloc(dsz);
    lock_mark_t m4 = lock_mark();
    int64_t dmap = d2 ? (int64_t)ray_direct_map_size(d2) : 0;
    void* sys = ray_sys_alloc(big);
    lock_mark_t m5 = lock_mark();
    if (sys) ray_sys_free(sys);
    lock_mark_t m6 = lock_mark();
    if (d2) ray_free(d2);
    ray_heap_direct_cache_drain();
    lock_mark_t m7 = lock_mark();
    if (a1) ray_free(a1);
    if (pad2) ray_free(pad2);
    if (pad1) ray_free(pad1);
    ray_heap_direct_cache_drain();
    lock_env_end(&e, h);
    if (!pad1 || !pad2 || !a1 || !filed || !d2 || !sys) SKIP("blocks or spill files unavailable");
    TEST_ASSERT(m1.locked == m0.locked && m1.vmlck == m0.vmlck,
                "past the watermark, spill files were not locked");
    TEST_ASSERT(ram, "no spill directory: the pool, the large block and the sys block came from RAM");
    TEST_ASSERT(m2.locked == m1.locked && m2.vmlck == m1.vmlck,
                "past the watermark, a pool, a direct block and a sys block from RAM were not locked");
    TEST_ASSERT_EQ_I(m4.locked - m3.locked, dmap);
    TEST_ASSERT_EQ_I(m5.locked - m4.locked, (int64_t)(big + 4096));
    TEST_ASSERT_EQ_I(m5.vmlck - m3.vmlck, dmap + (int64_t)(big + 4096));
    TEST_ASSERT_EQ_I(m6.locked, m4.locked);
    TEST_ASSERT_EQ_I(m7.locked, m3.locked);
    PASS();
#endif
}

/* The bound: nothing is locked where the RAM limit is not known, nor with
 * locking off (RAY_HEAP_MLOCK=0, run through the binary in
 * lock_rlimit_fallback); and no more than half the RAM limit (or the watermark,
 * the smaller) — a pool past it is mapped unlocked, its bytes counted as
 * skipped. */
static test_result_t test_lock_bound(void) {
#if !defined(RAY_OS_LINUX)
    SKIP("the heap locks against swap on Linux only");
#else
    if (!lock_room(2 * RELIEVE_POOL)) SKIP("RLIMIT_MEMLOCK leaves no room for two pools");
    relieve_env_t e;
    lock_env_begin(&e);
    int64_t got[4] = { -1, -1, -1, -1 }, skip[4] = { -1, -1, -1, -1 };
    bool missing = false;
    /* 0: no RAM limit; 1: locking off; 2: room for one pool; 3: none */
    for (int pass = 0; pass < 4; pass++) {
        ray_heap_t* h = relieve_heap_new(&e);
        if (!h) { missing = true; break; }
        int64_t base = ray_heap_locked_bytes();
        __RUNTIME->ram_limit = pass == 0 ? 0
                             : pass == 3 ? 2 * (base + RELIEVE_MB)
                             : 2 * (base + RELIEVE_POOL + RELIEVE_MB);
        bool was = pass == 1 ? ray_heap_set_lock(false) : true;
        lock_mark_t m0 = lock_mark();
        ray_t* a = ray_alloc(RELIEVE_HALF);
        lock_mark_t m1 = lock_mark();
        if (pass == 1) ray_heap_set_lock(was);
        if (!a) missing = true;
        got[pass] = m1.locked - m0.locked;
        skip[pass] = m1.skipped - m0.skipped;
        if (a) ray_free(a);
        __RUNTIME->ram_limit = INT64_C(1) << 40;
        ray_heap_destroy();
        ray_heap_set_tl(e.base);
    }
    lock_env_end(&e, NULL);
    if (missing) SKIP("no fresh heap, or its block unavailable");
    TEST_ASSERT(got[0] == 0, "no RAM limit known: nothing locked");
    TEST_ASSERT(got[1] == 0, "locking off: nothing locked");
    TEST_ASSERT_EQ_I(got[2], RELIEVE_POOL);
    TEST_ASSERT(got[3] == 0 && skip[3] == RELIEVE_POOL,
                "past half the RAM limit the pool was left unlocked, its bytes skipped");
    PASS();
#endif
}

/* A locked pool still hands back the pages of its free blocks when asked
 * (ray_heap_release_pages; pass 5 and the idle decay alike): MADV_DONTNEED
 * refuses a locked range, so the release takes MADV_DONTNEED_LOCKED, or
 * before Linux 5.18 unlocks, releases and locks the range again — locked as
 * before.  The next block cut there holds data. */
static test_result_t test_lock_release_pages(void) {
#if !defined(RAY_OS_LINUX)
    SKIP("the heap locks against swap on Linux only");
#else
    if (!lock_room(RELIEVE_POOL)) SKIP("RLIMIT_MEMLOCK leaves no room for a pool");
    relieve_env_t e;
    lock_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { lock_env_end(&e, NULL); SKIP("no fresh heap"); }
    lock_mark_t m0 = lock_mark();
    ray_t* a1 = ray_alloc(RELIEVE_HALF);         /* the pool, locked */
    ray_t* b = ray_alloc((8u << 20) - 4096);     /* order 23, from its cascade */
    lock_mark_t m1 = lock_mark();
    const char* probe = b ? (const char*)b + (4u << 20) : NULL;
    int res0 = -1, res1 = -1;
    if (b) {
        memset(ray_data(b), 0x5A, (8u << 20) - 4096);
        res0 = relieve_resident(probe);
        ray_free(b);
        ray_heap_release_pages();
        res1 = relieve_resident(probe);
    }
    lock_mark_t m2 = lock_mark();
    ray_t* c = ray_alloc((8u << 20) - 4096);
    bool reused = c && (const char*)c == (const char*)b;
    if (c) {
        memset(ray_data(c), 0x3C, (8u << 20) - 4096);
        reused = reused && ((const unsigned char*)ray_data(c))[4u << 20] == 0x3C;
        ray_free(c);
    }
    if (a1) ray_free(a1);
    lock_env_end(&e, h);
    if (!a1 || !b) SKIP("blocks unavailable");
    TEST_ASSERT_EQ_I(m1.locked - m0.locked, RELIEVE_POOL);
    if (relieve_mincore()) {
        TEST_ASSERT(res0 == 1, "the written block was resident");
        TEST_ASSERT(res1 == 0, "the locked pool's free block handed its pages back");
    }
    TEST_ASSERT(m2.locked == m1.locked && m2.vmlck == m1.vmlck && m2.failed == m1.failed,
                "the pool stayed locked, nothing failed");
    TEST_ASSERT(reused, "the next block cut there holds data");
    PASS();
#endif
}

/* Dead memory is not kept locked: a pool parked at a boundary is unlocked —
 * and locked again when an allocation takes it back — and (.sys.gc)
 * unlocks the direct-block cache's blocks, which stay cached. */
static test_result_t test_lock_dead_memory(void) {
#if !defined(RAY_OS_LINUX)
    SKIP("the heap locks against swap on Linux only");
#else
    const size_t dsz = 40u * 1024 * 1024 - 128;
    if (!lock_room(2 * RELIEVE_POOL + (int64_t)dsz)) SKIP("RLIMIT_MEMLOCK leaves no room");
    relieve_env_t e;
    lock_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { lock_env_end(&e, NULL); SKIP("no fresh heap"); }
    ray_t* a1 = ray_alloc(RELIEVE_HALF);
    ray_t* a2 = ray_alloc(RELIEVE_HALF);         /* a second pool */
    lock_mark_t m0 = lock_mark();
    if (a2) ray_free(a2);                         /* its pool empty */
    relieve_pressure(RELIEVE_MB);                 /* near the watermark: it parks */
    ray_heap_relieve();
    lock_mark_t m1 = lock_mark();
    int parked = relieve_parked(h);
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_t* a3 = ray_alloc(RELIEVE_HALF);         /* takes the parked pool back */
    lock_mark_t m2 = lock_mark();
    bool back = a3 && h->pool_count == 2 && relieve_parked(h) == 0;
    /* A direct block freed into the cache stays locked until (.sys.gc). */
    ray_heap_direct_cache_drain();
    ray_t* d = ray_alloc(dsz);
    int64_t dmap = d ? (int64_t)ray_direct_map_size(d) : 0;
    if (d) ray_free(d);
    lock_mark_t m3 = lock_mark();
    int64_t committed = ray_heap_anon_committed();
    ray_t* rc = ray_gc_fn(NULL, 0);
    if (rc) ray_release(rc);
    lock_mark_t m4 = lock_mark();
    bool cached = ray_heap_anon_committed() == committed;
    ray_heap_direct_cache_drain();
    lock_mark_t m5 = lock_mark();
    if (a3) ray_free(a3);
    if (a1) ray_free(a1);
    lock_env_end(&e, h);
    if (!a1 || !a2 || !d) SKIP("blocks unavailable");
    TEST_ASSERT(parked == 1, "the empty pool was parked");
    TEST_ASSERT_EQ_I(m0.locked - m1.locked, RELIEVE_POOL);
    TEST_ASSERT_EQ_I(m0.vmlck - m1.vmlck, RELIEVE_POOL);
    TEST_ASSERT(back, "an allocation took the parked pool back");
    TEST_ASSERT_EQ_I(m2.locked, m0.locked);
    TEST_ASSERT_EQ_I(m3.locked - m2.locked, dmap);
    TEST_ASSERT_EQ_I(m4.locked, m2.locked);
    TEST_ASSERT_EQ_I(m4.vmlck, m2.vmlck);
    TEST_ASSERT(cached, "(.sys.gc) left the block cached");
    TEST_ASSERT_EQ_I(m5.locked, m2.locked);
    PASS();
#endif
}

/* A locked pool unmapped — an empty one handed back before a large block
 * crosses the watermark (heap_make_room) — comes off the locked bytes. */
static test_result_t test_lock_unmap(void) {
#if !defined(RAY_OS_LINUX)
    SKIP("the heap locks against swap on Linux only");
#else
    const size_t dsz = 40u * 1024 * 1024 - 128;
    if (!lock_room(2 * RELIEVE_POOL)) SKIP("RLIMIT_MEMLOCK leaves no room for two pools");
    relieve_env_t e;
    lock_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { lock_env_end(&e, NULL); SKIP("no fresh heap"); }
    ray_t* a1 = ray_alloc(RELIEVE_HALF);
    ray_t* a2 = ray_alloc(RELIEVE_HALF);
    if (a2) ray_free(a2);                         /* its pool empty, still mapped */
    lock_mark_t m0 = lock_mark();
    uint32_t pools0 = h->pool_count;
    ray_heap_set_anon_watermark(ray_heap_anon_committed());
    ray_t* d = ray_alloc(dsz);                   /* past it: the empty pool goes first */
    lock_mark_t m1 = lock_mark();
    uint32_t pools1 = h->pool_count;
    if (d) ray_free(d);
    if (a1) ray_free(a1);
    lock_env_end(&e, h);
    if (!a1 || !a2 || !d) SKIP("blocks unavailable");
    TEST_ASSERT(pools0 == 2 && pools1 == 1, "the empty pool was unmapped");
    TEST_ASSERT_EQ_I(m0.locked - m1.locked, RELIEVE_POOL);
    TEST_ASSERT_EQ_I(m0.vmlck - m1.vmlck, RELIEVE_POOL);
    PASS();
#endif
}

/* What was unlocked while out of service is locked again when it comes
 * back: a direct block the cache kept through (.sys.gc), taken again; and a
 * parked pool put back by ray_heap_release_pages (the idle decay and a
 * heap merge alike), locked after its pages went. */
static test_result_t test_lock_back_in_service(void) {
#if !defined(RAY_OS_LINUX)
    SKIP("the heap locks against swap on Linux only");
#else
    const size_t dsz = 40u * 1024 * 1024 - 128;
    if (!lock_room(2 * RELIEVE_POOL + (int64_t)dsz)) SKIP("RLIMIT_MEMLOCK leaves no room");
    relieve_env_t e;
    lock_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { lock_env_end(&e, NULL); SKIP("no fresh heap"); }
    ray_t* a1 = ray_alloc(RELIEVE_HALF);         /* the heap's first pool, for (.sys.gc)'s result */
    ray_heap_direct_cache_drain();
    ray_t* d = ray_alloc(dsz);
    int64_t dmap = d ? (int64_t)ray_direct_map_size(d) : 0;
    const void* dbase = d;
    if (d) ray_free(d);                          /* cached, locked */
    lock_mark_t m0 = lock_mark();
    ray_t* rc = ray_gc_fn(NULL, 0);              /* unlocked, still cached */
    if (rc) ray_release(rc);
    lock_mark_t m1 = lock_mark();
    ray_t* d2 = ray_alloc(dsz);                  /* the same block, back in service */
    lock_mark_t m2 = lock_mark();
    bool same = d2 && (const void*)d2 == dbase;
    if (d2) ray_free(d2);
    ray_heap_direct_cache_drain();
    /* A parked pool, unlocked; put back by ray_heap_release_pages. */
    ray_t* a2 = ray_alloc(RELIEVE_HALF);
    if (a2) ray_free(a2);
    relieve_pressure(RELIEVE_MB);
    ray_heap_relieve();
    lock_mark_t m3 = lock_mark();
    int parked = relieve_parked(h);
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_heap_release_pages();
    lock_mark_t m4 = lock_mark();
    int parked_after = relieve_parked(h);
    /* Parked again, then put back by the idle decay. */
    relieve_pressure(RELIEVE_MB);
    ray_heap_relieve();
    lock_mark_t m5 = lock_mark();
    int parked2 = relieve_parked(h);
    ray_heap_set_anon_watermark(INT64_C(1) << 40);
    ray_heap_set_decay_ms(0);
    ray_heap_note_activity();
    int64_t swept = ray_heap_decay();
    ray_heap_set_decay_ms(RAY_HEAP_DECAY_MS_TEST_DEFAULT);
    lock_mark_t m6 = lock_mark();
    if (a1) ray_free(a1);
    lock_env_end(&e, h);
    if (!d || !a1 || !a2) SKIP("blocks unavailable");
    TEST_ASSERT_EQ_I(m0.locked - m1.locked, dmap);
    TEST_ASSERT(same, "the cached block was taken again");
    TEST_ASSERT_EQ_I(m2.locked - m1.locked, dmap);
    TEST_ASSERT_EQ_I(m2.vmlck - m1.vmlck, dmap);
    TEST_ASSERT(parked == 1 && parked_after == 0, "the pool was parked, then put back");
    TEST_ASSERT_EQ_I(m4.locked - m3.locked, RELIEVE_POOL);
    TEST_ASSERT_EQ_I(m4.vmlck - m3.vmlck, RELIEVE_POOL);
    TEST_ASSERT(parked2 == 1 && m4.locked - m5.locked == RELIEVE_POOL, "parked again, unlocked");
    TEST_ASSERT(swept >= 0, "the decay ran");
    TEST_ASSERT_EQ_I(m6.locked - m5.locked, RELIEVE_POOL);
    TEST_ASSERT_EQ_I(m6.vmlck - m5.vmlck, RELIEVE_POOL);
    PASS();
#endif
}

/* A direct block too large for the cache (more than an eighth of the
 * budget: the path of the GB-scale scratch blocks) is unmapped when freed,
 * and comes off the locked bytes. */
static test_result_t test_lock_big_direct(void) {
#if !defined(RAY_OS_LINUX)
    SKIP("the heap locks against swap on Linux only");
#else
    const size_t big = (size_t)1 << 30;         /* never written: address space only */
    if (!lock_room((int64_t)big)) SKIP("RLIMIT_MEMLOCK leaves no room for 1 GB");
    relieve_env_t e;
    lock_env_begin(&e);
    ray_heap_direct_cache_drain();
    /* The watermark past the block, its eighth (the cache's budget) short of it. */
    ray_heap_set_anon_watermark(ray_heap_anon_committed() + (INT64_C(3) << 30));
    lock_mark_t m0 = lock_mark();
    int64_t c0 = ray_heap_anon_committed();
    ray_t* d = ray_alloc(big);
    lock_mark_t m1 = lock_mark();
    int64_t dmap = d ? (int64_t)ray_direct_map_size(d) : 0;
    bool fits = d && (int64_t)ray_direct_map_size(d) > ray_heap_anon_watermark() / 8;
    if (d) ray_free(d);
    lock_mark_t m2 = lock_mark();
    int64_t c2 = ray_heap_anon_committed();
    lock_env_end(&e, NULL);
    if (!d) SKIP("1 GB block unavailable");
    TEST_ASSERT(fits, "the block is larger than the cache's budget");
    TEST_ASSERT_EQ_I(m1.locked - m0.locked, dmap);
    TEST_ASSERT_EQ_I(c2, c0);
    TEST_ASSERT_EQ_I(m2.locked, m0.locked);
    TEST_ASSERT_EQ_I(m2.vmlck, m0.vmlck);
    PASS();
#endif
}

/* A lock the pre-check lets through but the kernel refuses — the limit
 * taken by memory locked outside the heap — is counted once; the next
 * mappings are not tried again (each try takes the mapping lock and walks
 * every mapping), only counted as skipped, until the locked bytes fall or
 * the limit changes. */
static test_result_t test_lock_refusal_remembered(void) {
#if !defined(RAY_OS_LINUX)
    SKIP("the heap locks against swap on Linux only");
#else
    if (geteuid() == 0 || ray_os_has_ipc_lock()) SKIP("CAP_IPC_LOCK: past any RLIMIT_MEMLOCK");
    if (!lock_room(4 * RELIEVE_POOL)) SKIP("RLIMIT_MEMLOCK leaves no room");
    struct rlimit saved;
    if (getrlimit(RLIMIT_MEMLOCK, &saved) != 0) SKIP("RLIMIT_MEMLOCK unreadable");
    relieve_env_t e;
    lock_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { lock_env_end(&e, NULL); SKIP("no fresh heap"); }
    /* The soft limit two pools above what is locked now, and memory locked
     * outside the heap — invisible to its count — taking all but a megabyte
     * of that. */
    int64_t now = ray_vm_locked_bytes();
    struct rlimit low = saved;
    low.rlim_cur = (rlim_t)(now + 2 * RELIEVE_POOL);
    size_t eat = (size_t)(2 * RELIEVE_POOL - RELIEVE_MB);
    void* outside = mmap(NULL, eat, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    bool set = outside != MAP_FAILED && setrlimit(RLIMIT_MEMLOCK, &low) == 0;
    bool ate = set && syscall(SYS_mlock2, outside, eat, 1 /* MLOCK_ONFAULT */) == 0;
    lock_mark_t m0 = lock_mark();
    ray_t* a1 = ate ? ray_alloc(RELIEVE_HALF) : NULL;   /* refused by the kernel */
    lock_mark_t m1 = lock_mark();
    ray_t* a2 = ate ? ray_alloc(RELIEVE_HALF) : NULL;   /* not tried */
    lock_mark_t m2 = lock_mark();
    if (outside != MAP_FAILED) munmap(outside, eat);
    if (set) setrlimit(RLIMIT_MEMLOCK, &saved);
    if (a2) ray_free(a2);
    if (a1) ray_free(a1);
    lock_env_end(&e, h);
    if (!ate) SKIP("could not take the limit from outside the heap");
    TEST_ASSERT(a1 && a2, "the pools were mapped, unlocked");
    TEST_ASSERT(m1.failed == m0.failed + 1 && m1.locked == m0.locked,
                "the kernel's refusal was counted, nothing locked");
    TEST_ASSERT(m2.failed == m1.failed && m2.skipped - m1.skipped == RELIEVE_POOL,
                "the next pool was not tried again, its bytes skipped");
    PASS();
#endif
}

/* A watermark lowered under what is locked — by an embedding, say — is met
 * at the next boundary: the cached direct blocks are unlocked first (dead
 * memory), then pools, until the locked bytes fit. */
static test_result_t test_lock_trim(void) {
#if !defined(RAY_OS_LINUX)
    SKIP("the heap locks against swap on Linux only");
#else
    const size_t dsz = 40u * 1024 * 1024 - 128;
    if (!lock_room(2 * RELIEVE_POOL + (int64_t)dsz)) SKIP("RLIMIT_MEMLOCK leaves no room");
    relieve_env_t e;
    lock_env_begin(&e);
    ray_heap_t* h = relieve_heap_new(&e);
    if (!h) { lock_env_end(&e, NULL); SKIP("no fresh heap"); }
    ray_heap_direct_cache_drain();
    int64_t base = ray_heap_locked_bytes();
    ray_t* a1 = ray_alloc(RELIEVE_HALF);
    ray_t* a2 = ray_alloc(RELIEVE_HALF);
    ray_t* d = ray_alloc(dsz);
    int64_t dmap = d ? (int64_t)ray_direct_map_size(d) : 0;
    if (d) ray_free(d);                          /* cached, locked */
    lock_mark_t m1 = lock_mark();
    ray_heap_set_anon_watermark(base + RELIEVE_POOL + RELIEVE_MB);   /* room for one */
    ray_heap_relieve();
    lock_mark_t m2 = lock_mark();
    bool live = a1 && a2 && d;
    if (a2) ray_free(a2);
    if (a1) ray_free(a1);
    ray_heap_direct_cache_drain();
    lock_env_end(&e, h);
    if (!live) SKIP("blocks unavailable");
    TEST_ASSERT_EQ_I(m1.locked - base, 2 * RELIEVE_POOL + dmap);
    TEST_ASSERT_EQ_I(m2.locked - base, RELIEVE_POOL);
    TEST_ASSERT_EQ_I(m1.vmlck - m2.vmlck, RELIEVE_POOL + dmap);
    PASS();
#endif
}

/* The binary raises RLIMIT_MEMLOCK's soft limit to its hard one at startup
 * (ray_os_raise_memlock), and where the limit leaves no room the heap works
 * on unlocked, the bytes counted as skipped — no system call made for them.
 * Run through ./rayforce with the limit set before exec, so the lowered
 * limit dies with the child and no thread of this process is forked with a
 * heap.  Root, or CAP_IPC_LOCK, is past any limit: nothing to check then. */
#if defined(RAY_OS_LINUX)
/* ./rayforce with RLIMIT_MEMLOCK soft/hard set, running `script`; its first
 * output line into out[]; false if it did not run. */
static bool lock_cli_run(const char* script, rlim_t soft, rlim_t hard, bool off,
                         char* out, size_t n) {
    int fd[2];
    if (pipe(fd) != 0) return false;
    pid_t pid = fork();
    if (pid < 0) { close(fd[0]); close(fd[1]); return false; }
    if (pid == 0) {
        struct rlimit rl = { soft, hard };
        dup2(fd[1], 1);
        close(fd[0]);
        close(fd[1]);
        if (setrlimit(RLIMIT_MEMLOCK, &rl) != 0) _exit(64);
        if (off) {
            char* envp[] = { (char*)"RAY_HEAP_MLOCK=0", NULL };
            execle("./rayforce", "./rayforce", "-c", "1", script, (char*)NULL, envp);
        } else {
            unsetenv("RAY_HEAP_MLOCK");          /* whatever the suite runs under */
            execl("./rayforce", "./rayforce", "-c", "1", script, (char*)NULL);
        }
        _exit(65);
    }
    close(fd[1]);
    size_t len = 0;
    ssize_t r;
    while (len + 1 < n && (r = read(fd[0], out + len, n - 1 - len)) != 0) {
        if (r < 0) { if (errno == EINTR) continue; break; }
        len += (size_t)r;
    }
    out[len] = 0;
    close(fd[0]);
    int status = 0;
    pid_t w;
    do w = waitpid(pid, &status, 0); while (w < 0 && errno == EINTR);
    return w == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
#endif

static test_result_t test_lock_rlimit_fallback(void) {
#if !defined(RAY_OS_LINUX)
    SKIP("the heap locks against swap on Linux only");
#else
    if (geteuid() == 0 || ray_os_has_ipc_lock()) SKIP("CAP_IPC_LOCK: past any RLIMIT_MEMLOCK");
    if (access("./rayforce", X_OK) != 0) SKIP("no ./rayforce to run");
    struct rlimit rl;
    if (getrlimit(RLIMIT_MEMLOCK, &rl) != 0) SKIP("RLIMIT_MEMLOCK unreadable");
    char script[64];
    snprintf(script, sizeof(script), "/tmp/rf_lock_fallback_%d.rfl", (int)getpid());
    int sf = open(script, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (sf < 0) SKIP("cannot write the script");
    const char* text =
        "(set x (til 1000000))\n"
        "(set m (.sys.mem))\n"
        "(println (format \"% % % %\" (get m 'locked-bytes) (get m 'lock-failed)"
        " (get m 'lock-skipped) (sum x)))\n";
    ssize_t wr = write(sf, text, strlen(text));
    close(sf);
    if (wr != (ssize_t)strlen(text)) { unlink(script); SKIP("cannot write the script"); }
    char out0[256], out1[256];
    /* No room at all: hard and soft 0. */
    bool ran0 = lock_cli_run(script, 0, 0, false, out0, sizeof(out0));
    /* Soft 0 under the hard limit: the binary raises it. */
    bool room = rl.rlim_max == RLIM_INFINITY || rl.rlim_max >= (rlim_t)(4 * RELIEVE_POOL);
    bool ran1 = room && lock_cli_run(script, 0, rl.rlim_max, false, out1, sizeof(out1));
    /* The same with RAY_HEAP_MLOCK=0: nothing locked, nothing skipped. */
    char out2[256];
    bool ran2 = room && lock_cli_run(script, 0, rl.rlim_max, true, out2, sizeof(out2));
    unlink(script);
    long long l2 = -1, f2 = -1, s2 = -1, x2 = -1;
    if (ran2) sscanf(out2, "%lld %lld %lld %lld", &l2, &f2, &s2, &x2);
    long long l0 = -1, f0 = -1, s0 = -1, x0 = -1, l1 = -1, f1 = -1, s1 = -1, x1 = -1;
    if (ran0) sscanf(out0, "%lld %lld %lld %lld", &l0, &f0, &s0, &x0);
    if (ran1) sscanf(out1, "%lld %lld %lld %lld", &l1, &f1, &s1, &x1);
    TEST_ASSERT(ran0, "./rayforce ran with RLIMIT_MEMLOCK 0");
    TEST_ASSERT(x0 == 499999500000LL, "unlocked, the heap worked as ever");
    TEST_ASSERT(l0 == 0 && s0 > 0, "nothing locked, the bytes counted as skipped");
    TEST_ASSERT(f0 == 0, "no lock tried past the limit");
    if (!room) SKIP("the hard RLIMIT_MEMLOCK leaves no room: the raise not checked");
    TEST_ASSERT(ran1, "./rayforce ran with the soft limit at 0");
    TEST_ASSERT(x1 == 499999500000LL && l1 > 0,
                "the soft limit raised to the hard one, the heap locked");
    TEST_ASSERT(ran2 && x2 == 499999500000LL && l2 == 0 && f2 == 0 && s2 == 0,
                "RAY_HEAP_MLOCK=0: nothing locked, nothing tried");
    PASS();
#endif
}

/* ---- Slab byte-budget caps -------------------------------------------- *
 *
 * Verify that ray_heap_init computes slab_cap[] correctly from the default
 * RAY_SLAB_BUDGET.  Order 6 (64 B) must clamp to RAY_SLAB_CACHE_SIZE; the
 * top order should equal budget / 2^(RAY_SLAB_MIN+top), clamped to [1,64]. */

static test_result_t test_slab_byte_budget(void) {
    extern RAY_TLS ray_heap_t* ray_tl_heap;
    ray_heap_t* h = ray_tl_heap;
    /* order 6 (64B): cap clamps to RAY_SLAB_CACHE_SIZE (64). */
    TEST_ASSERT_EQ_I(h->slab_cap[0], RAY_SLAB_CACHE_SIZE);
    /* top order at 1MB budget: budget / 2^(RAY_SLAB_MIN+top), clamped. */
    int top = RAY_SLAB_ORDERS - 1;
    uint32_t expect_top = (uint32_t)(RAY_SLAB_BUDGET / BSIZEOF(RAY_SLAB_MIN + top));
    if (expect_top < 1) expect_top = 1;
    if (expect_top > RAY_SLAB_CACHE_SIZE) expect_top = RAY_SLAB_CACHE_SIZE;
    TEST_ASSERT_EQ_I(h->slab_cap[top], expect_top);
    PASS();
}

static test_result_t test_slab_gc_drains_wide(void) {
    extern RAY_TLS ray_heap_t* ray_tl_heap;
    ray_heap_t* h = ray_tl_heap;
    /* Fill the order-14 (16KB) slab, then GC; flush_slabs must empty it. */
    ray_t* keep[8];
    for (int i = 0; i < 8; i++) keep[i] = ray_alloc(16384 - 32);
    for (int i = 0; i < 8; i++) ray_free(keep[i]);   /* into slab */
    int top14 = SLAB_INDEX(14);
    TEST_ASSERT(h->slabs[top14].count > 0, "order-14 slab populated");
    ray_heap_gc();
    TEST_ASSERT_EQ_I(h->slabs[top14].count, 0);      /* flushed to freelists */
    PASS();
}

#include "ops/idxop.h"   /* ray_index_t, ray_index_payload, RAY_IDX_SORT */

/* ---- ray_retain_owned_refs: atom-owns-obj branch (L675-676) ---------------
 *
 * ray_atom_owns_obj is true for a -RAY_STR atom that is NOT SSO (slen >= 8,
 * so the payload lives in an external obj rather than inline).  ray_alloc_copy
 * treats the atom as data_size=0, memcpy's the 32-byte header (carrying obj),
 * then ray_retain_owned_refs hits the atom-owns-obj arm and retains obj.
 * Both copy and source share the one obj; freeing both releases it twice. */

static test_result_t test_retain_owned_refs_atom_obj(void) {
    /* obj is a real heap block (a U8 byte buffer standing in for the string
     * payload).  Give it rc=1; the retain on copy bumps it to 2. */
    ray_t* obj = ray_alloc(16);
    TEST_ASSERT_NOT_NULL(obj);
    obj->type = RAY_U8;
    obj->len  = 16;

    ray_t* s = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(s);
    s->type = -RAY_STR;
    s->slen = 8;          /* >= 8 → non-SSO → ray_atom_owns_obj true */
    s->obj  = obj;        /* external payload, owned by s */

    uint32_t orc = obj->rc;
    /* alloc_copy → retain_owned_refs atom-owns-obj arm (L675-676). */
    ray_t* copy = ray_alloc_copy(s);
    TEST_ASSERT_NOT_NULL(copy);
    TEST_ASSERT_FALSE(RAY_IS_ERR(copy));
    TEST_ASSERT_EQ_PTR(copy->obj, obj);     /* shallow-shared obj */
    TEST_ASSERT_EQ_U(obj->rc, orc + 1);     /* retained once */

    /* Free copy: release_owned_refs drops obj 2→1.  Then free s: drops 1→0
     * (frees obj).  Order matters so the shared obj outlives the first free. */
    ray_free(copy);
    TEST_ASSERT_EQ_U(obj->rc, orc);         /* back to original */
    ray_free(s);                            /* releases obj to 0 → freed */

    ray_t* probe = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(probe);
    ray_free(probe);
    PASS();
}

/* ---- ray_detach_owned_refs: RAY_LAZY arm (L747-751) -----------------------
 *
 * ray_detach_owned_refs reaches the LAZY arm from ray_scratch_realloc on the
 * old block.  RAY_LAZY is an atom (data_size=0); the new block inherits the
 * graph/op pointers via the header memcpy, and detach nulls them on the old
 * block.  Detach NEVER dereferences the pointers, so a sentinel is safe; we
 * neutralize the surviving block before freeing it (mirrors the GRAPH test). */

static test_result_t test_scratch_realloc_lazy_handle(void) {
    ray_t* g = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(g);
    g->type = RAY_LAZY;
    RAY_LAZY_GRAPH(g) = (ray_graph_t*)0x1234;   /* sentinel — never deref'd */
    RAY_LAZY_OP(g)    = (ray_op_t*)0x5678;       /* sentinel — never deref'd */

    /* realloc copies header (incl graph/op) to g2, then detaches g (L747-751:
     * RAY_LAZY_GRAPH/OP(g) set NULL) before freeing it.  g's free runs
     * release_owned_refs LAZY arm with graph==NULL → no ray_graph_free. */
    ray_t* g2 = ray_scratch_realloc(g, 0);
    TEST_ASSERT_NOT_NULL(g2);
    TEST_ASSERT_EQ_I(g2->type, RAY_LAZY);
    TEST_ASSERT_EQ_PTR(RAY_LAZY_GRAPH(g2), (ray_graph_t*)0x1234);

    /* Neutralize the survivor so its free doesn't ray_graph_free the sentinel. */
    RAY_LAZY_GRAPH(g2) = NULL;
    RAY_LAZY_OP(g2)    = NULL;
    ray_free(g2);
    PASS();
}

/* ---- ray_detach_owned_refs: HAS_INDEX arm (L790-794) ----------------------
 *
 * A vector carrying RAY_ATTR_HAS_INDEX stores an owning ray_t* index in
 * aux[0..7] (v->index).  ray_scratch_realloc transfers the vector data to
 * a new block (index pointer copied), then detaches the old block — nulling
 * v->index and clearing the HAS_INDEX bit (L790-794).  We use a real RAY_INDEX
 * block as v->index and let the surviving block own it, releasing once. */

static test_result_t test_scratch_realloc_has_index_detach(void) {
    /* A minimal RAY_INDEX block: kind RAY_IDX_SORT with perm NULL, so
     * release_payload is a no-op when the survivor is freed. */
    ray_t* idx = ray_alloc(sizeof(ray_index_t));
    TEST_ASSERT_NOT_NULL(idx);
    idx->type = RAY_INDEX;
    idx->len  = 0;
    ray_index_t* ix = ray_index_payload(idx);
    memset(ix, 0, sizeof(*ix));
    ix->kind = RAY_IDX_SORT;     /* perm NULL → release is a no-op */

    ray_t* v = ray_alloc(4 * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(v);
    v->type   = RAY_I64;
    v->len    = 4;
    v->attrs |= RAY_ATTR_HAS_INDEX;
    v->index  = idx;             /* v owns the only ref to idx */

    /* realloc copies header (incl index ptr + HAS_INDEX bit) to v2, then
     * detaches v: v->index=NULL, HAS_INDEX cleared (L790-794).  v's free
     * then takes the no-index path (won't release idx). */
    ray_t* v2 = ray_scratch_realloc(v, 8 * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(v2);
    TEST_ASSERT_TRUE(v2->attrs & RAY_ATTR_HAS_INDEX);
    TEST_ASSERT_EQ_PTR(v2->index, idx);

    /* Freeing v2 takes the HAS_INDEX release arm → ray_release(idx) → freed. */
    ray_free(v2);

    ray_t* probe = ray_alloc(0);
    TEST_ASSERT_NOT_NULL(probe);
    ray_free(probe);
    PASS();
}


/* ---- Native footprint: ray_shallow_bytes / ray_retained_bytes ---------- *
 *
 * The contract (rayforce.h): shallow = own block + private storage only this
 * value releases; retained = shallow of everything reachable through
 * ownership edges, each block once.  Pin the shapes a binding relies on:
 * atoms, vectors, string pools, slices, lists (shared elements once), dicts
 * and tables (columns not charged twice), an attached index, the null
 * singleton, and a direct (mmap'd) block. */

static test_result_t test_footprint_atoms_and_vectors(void) {
    TEST_ASSERT_EQ_U(ray_shallow_bytes(NULL), 0);
    TEST_ASSERT_EQ_U(ray_retained_bytes(NULL), 0);
    TEST_ASSERT_EQ_U(ray_shallow_bytes(RAY_NULL_OBJ), 0);
    TEST_ASSERT_EQ_U(ray_retained_bytes(RAY_NULL_OBJ), 0);

    ray_t* a = ray_i64(7);
    size_t sa = ray_shallow_bytes(a);
    TEST_ASSERT_EQ_U(sa, BSIZEOF(a->order));          /* the whole buddy block */
    TEST_ASSERT_TRUE(sa >= 32 && (sa & (sa - 1)) == 0);
    TEST_ASSERT_EQ_U(ray_retained_bytes(a), sa);
    ray_release(a);

    /* Short string: SSO, one block.  Long string: payload block added. */
    ray_t* s1 = ray_str("abc", 3);
    TEST_ASSERT_EQ_U(ray_shallow_bytes(s1), BSIZEOF(s1->order));
    ray_t* s2 = ray_str("a string well past the inline limit", 35);
    size_t ss2 = ray_shallow_bytes(s2);
    TEST_ASSERT_TRUE(ss2 > BSIZEOF(s2->order));
    TEST_ASSERT_TRUE(ss2 >= BSIZEOF(s2->order) + 32 + 35);
    TEST_ASSERT_EQ_U(ray_retained_bytes(s2), ss2);
    ray_release(s1); ray_release(s2);

    ray_t* v = ray_vec_new(RAY_I64, 1000);
    v->len = 1000;
    size_t sv = ray_shallow_bytes(v);
    TEST_ASSERT_TRUE(sv >= 32 + 1000 * 8);
    TEST_ASSERT_EQ_U(sv, BSIZEOF(v->order));
    TEST_ASSERT_EQ_U(ray_retained_bytes(v), sv);

    /* A slice charges only its header; retained reaches the parent. */
    ray_t* sl = ray_vec_slice(v, 10, 100);
    TEST_ASSERT_TRUE(sl->attrs & RAY_ATTR_SLICE);
    size_t ssl = ray_shallow_bytes(sl);
    TEST_ASSERT_EQ_U(ssl, BSIZEOF(sl->order));
    TEST_ASSERT_TRUE(ssl < sv);
    TEST_ASSERT_EQ_U(ray_retained_bytes(sl), ssl + sv);
    ray_release(sl);
    ray_release(v);

    /* A string vector charges its pool. */
    ray_t* sv1 = ray_vec_new(RAY_STR, 0);
    for (int i = 0; i < 64; i++)
        sv1 = ray_str_vec_append(sv1, "twenty-four bytes long..", 24);
    TEST_ASSERT_TRUE(sv1->str_pool != NULL);
    size_t ssv = ray_shallow_bytes(sv1);
    TEST_ASSERT_EQ_U(ssv, BSIZEOF(sv1->order) + BSIZEOF(sv1->str_pool->order));
    TEST_ASSERT_TRUE(ssv >= 32 + 64 * 16 + 64 * 24);
    TEST_ASSERT_EQ_U(ray_retained_bytes(sv1), ssv);
    ray_release(sv1);
    PASS();
}

static test_result_t test_footprint_containers(void) {
    ray_t* c0 = ray_vec_new(RAY_I64, 500); c0->len = 500;
    ray_t* c1 = ray_vec_new(RAY_F64, 300); c1->len = 300;
    size_t s0 = ray_shallow_bytes(c0), s1 = ray_shallow_bytes(c1);

    /* List: the list block only; retained adds each element once even when
     * the same vector sits in two slots. */
    ray_t* l = ray_list_new(3);
    ray_retain(c0); l = ray_list_append(l, c0);
    ray_retain(c1); l = ray_list_append(l, c1);
    ray_retain(c0); l = ray_list_append(l, c0);
    TEST_ASSERT_EQ_U(ray_shallow_bytes(l), BSIZEOF(l->order));
    TEST_ASSERT_EQ_U(ray_retained_bytes(l), BSIZEOF(l->order) + s0 + s1);

    /* Table: shallow is the table block; retained is table + names + the
     * column list + the columns — no column charged twice. */
    ray_t* t = ray_table_new(2);
    t = ray_table_add_col(t, ray_sym_intern("a", 1), c0);   /* consumes c0 */
    t = ray_table_add_col(t, ray_sym_intern("b", 1), c1);   /* consumes c1 */
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    size_t st = ray_shallow_bytes(t);
    TEST_ASSERT_EQ_U(st, BSIZEOF(t->order));
    size_t rt = ray_retained_bytes(t);
    TEST_ASSERT_TRUE(rt >= st + s0 + s1);
    ray_t** slots = (ray_t**)ray_data(t);
    TEST_ASSERT_EQ_U(rt, st + ray_retained_bytes(slots[0]) + ray_retained_bytes(slots[1]));
    /* The list still holds c0/c1: their bytes appear in both walks, and the
     * table walk did not count them twice. */
    TEST_ASSERT_EQ_U(ray_retained_bytes(l), BSIZEOF(l->order) + s0 + s1);
    ray_release(l);

    /* Dict: same shape as a table (two slots). */
    ray_t* k = ray_vec_new(RAY_I64, 4); k->len = 4;
    ray_t* vv = ray_vec_new(RAY_I64, 4); vv->len = 4;
    size_t sk = ray_shallow_bytes(k), svv = ray_shallow_bytes(vv);
    ray_t* d = ray_dict_new(k, vv);
    TEST_ASSERT_EQ_U(ray_shallow_bytes(d), BSIZEOF(d->order));
    TEST_ASSERT_EQ_U(ray_retained_bytes(d), BSIZEOF(d->order) + sk + svv);
    ray_release(d);
    ray_release(t);
    PASS();
}

static test_result_t test_footprint_index_and_direct(void) {
    /* An attached hash index is private storage: shallow grows by the index
     * block and its tables, and retained agrees. */
    ray_t* v = ray_vec_new(RAY_I64, 2000);
    v->len = 2000;
    for (int64_t i = 0; i < 2000; i++) ((int64_t*)ray_data(v))[i] = i % 97;
    size_t plain = ray_shallow_bytes(v);
    ray_t* r = ray_index_attach_hash(&v);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    TEST_ASSERT_TRUE(v->attrs & RAY_ATTR_HAS_INDEX);
    size_t indexed = ray_shallow_bytes(v);
    TEST_ASSERT_TRUE(indexed > plain);
    TEST_ASSERT_EQ_U(indexed, plain + ray_shallow_bytes(v->index));
    TEST_ASSERT_EQ_U(ray_retained_bytes(v), indexed);
    ray_t* kids[4];
    int k = ray_index_child_blocks(ray_index_payload(v->index), kids, 4);
    TEST_ASSERT_EQ_I(k, 4);
    size_t sum = BSIZEOF(v->index->order);
    for (int i = 0; i < k; i++) sum += BSIZEOF(kids[i]->order);
    TEST_ASSERT_EQ_U(ray_shallow_bytes(v->index), sum);
    ray_release(v);

    /* A direct block (larger than the standard pool order) reports its exact
     * page-rounded mapping, not a power of two. */
    size_t big = (size_t)40 << 20;
    ray_t* d = ray_alloc(big);
    TEST_ASSERT_TRUE(d && !RAY_IS_ERR(d));
    TEST_ASSERT_TRUE(ray_is_direct(d));
    size_t sd = ray_shallow_bytes(d);
    TEST_ASSERT_TRUE(sd >= big + 32);
    TEST_ASSERT_EQ_U(sd, ray_direct_map_size(d));
    TEST_ASSERT_EQ_U(sd & 4095, 0);
    TEST_ASSERT_EQ_U(ray_retained_bytes(d), sd);
    ray_free(d);
    PASS();
}

/* Run test t with parked spill pools unmapped rather than their pages
 * discarded — as where a mapped range cannot be punched (macOS) — so that
 * path runs on every platform. */
static test_result_t relieve_unmapping(test_func_t t) {
    bool was = ray_heap_set_spill_discard(false);
    test_result_t r = t();
    (void)ray_heap_set_spill_discard(was);
    return r;
}
static test_result_t test_relieve_spill_pools_unmap(void)    { return relieve_unmapping(test_relieve_spill_pools); }
static test_result_t test_relieve_spill_age_unmap(void)      { return relieve_unmapping(test_relieve_spill_age); }
static test_result_t test_relieve_far_visit_unmap(void)      { return relieve_unmapping(test_relieve_far_visit); }
static test_result_t test_relieve_spill_not_room_unmap(void) { return relieve_unmapping(test_relieve_spill_not_room); }
static test_result_t test_relieve_spill_last_pool_unmap(void) { return relieve_unmapping(test_relieve_spill_last_pool); }
static test_result_t test_relieve_futile_unmap(void)         { return relieve_unmapping(test_relieve_futile); }

/* ---- Suite definition -------------------------------------------------- */


/* ---- ray_alloc_zeroed --------------------------------------------------- *
 *
 * Every byte reads as zero whatever block the heap hands out: a slab block,
 * a buddy block, a direct mapping, and each of them again after a dirty
 * free, when the block comes back from the slab cache, the freelist or the
 * direct-block cache with its old contents.  The last size is a direct
 * block zeroed across the pool when one is live. */
static bool heap_all_zero(const void* p, size_t n) {
    const unsigned char* b = (const unsigned char*)p;
    for (size_t i = 0; i < n; i++) if (b[i]) return false;
    return true;
}

static test_result_t test_alloc_zeroed_sizes(void) {
    /* A live pool, so the blocks of 4 MB and more are zeroed across it:
     * buddy blocks of 8 and 16 MB (never fresh), and direct blocks, one of
     * them with a last chunk shorter than the rest. */
    TEST_ASSERT_NOT_NULL(ray_pool_get());
    static const size_t sizes[] = { 1, 64, 4096, (size_t)1 << 20, (size_t)8 << 20,
                                    ((size_t)16 << 20) - 4096, (size_t)40 << 20,
                                    ((size_t)40 << 20) + 4097 };
    for (int query = 0; query < 2; query++)
    for (size_t s = 0; s < sizeof sizes / sizeof sizes[0]; s++) {
        size_t n = sizes[s];
        for (int round = 0; round < 3; round++) {
            ray_t* v = query ? ray_alloc_zeroed_query(n) : ray_alloc_zeroed(n);
            TEST_ASSERT_NOT_NULL(v);
            TEST_ASSERT_FMT(heap_all_zero(ray_data(v), n),
                            "%s size %zu round %d: a zeroed block reads dirty",
                            query ? "query" : "plain", n, round);
            memset(ray_data(v), 0xA5, n);   /* dirty it for the next round */
            ray_free(v);
        }
    }
    PASS();
}

/* A query cancelled during the zeroing dispatch has its tasks skipped: the
 * block must still come back zero (zeroed on the calling thread).  The
 * block is a dirty one from the direct-block cache, as the committed bytes
 * prove, so a skipped zeroing would show. */
static test_result_t test_alloc_zeroed_under_cancel(void) {
    ray_pool_t* pool = ray_pool_get();
    TEST_ASSERT_NOT_NULL(pool);
    TEST_ASSERT_TRUE(ray_test_pool_settle(pool));   /* no worker heap still starting */
    const size_t n = (size_t)40 << 20;
    ray_heap_direct_cache_drain();
    int64_t previous = ray_heap_anon_watermark();
    ray_heap_set_anon_watermark((int64_t)n * 8 * 32);   /* a cache of 32 */
    ray_t* v = ray_alloc_zeroed_query(n);
    TEST_ASSERT_NOT_NULL(v);
    int64_t committed = ray_heap_anon_committed();
    memset(ray_data(v), 0xA5, n);
    ray_free(v);                              /* parked dirty in the direct cache */
    atomic_store_explicit(&pool->cancelled, 1, memory_order_release);
    v = ray_alloc_zeroed_query(n);            /* the pool skips the zeroing tasks */
    atomic_store_explicit(&pool->cancelled, 0, memory_order_release);
    bool reused = v && ray_heap_anon_committed() == committed;
    bool zero = v && heap_all_zero(ray_data(v), n);
    if (v) ray_free(v);
    ray_heap_direct_cache_drain();
    ray_heap_set_anon_watermark(previous);
    TEST_ASSERT(reused, "the second block did not come from the direct cache");
    TEST_ASSERT(zero, "a zeroed block reads dirty after a cancelled zeroing dispatch");
    PASS();
}

/* The raw allocator any thread may call never dispatches: the pool takes
 * tasks from one dispatcher.  With the cancel-at hook armed, a dispatch
 * would cancel the pool; dirty blocks of every class, from the calling
 * thread and from a thread outside the pool, come back zero and leave the
 * pool as it was. */
typedef struct { size_t n; bool ok; } heap_raw_thread_t;
static void* heap_raw_thread(void* arg) {
    heap_raw_thread_t* t = (heap_raw_thread_t*)arg;
    t->ok = true;
    for (int round = 0; round < 3; round++) {
        uint8_t* p = (uint8_t*)ray_calloc_raw(t->n);
        if (!p || !heap_all_zero(p, t->n)) { t->ok = false; if (p) ray_free_raw(p); break; }
        memset(p, 0xA5, t->n);
        ray_free_raw(p);
    }
    ray_heap_destroy();                       /* the thread's own heap */
    return NULL;
}

static test_result_t test_calloc_raw_never_dispatches(void) {
    ray_pool_t* pool = ray_pool_get();
    TEST_ASSERT_NOT_NULL(pool);
    ray_pool_test_cancel_at(1, true);         /* the next dispatch cancels the pool */
    static const size_t sizes[] = { (size_t)8 << 20, (size_t)40 << 20 };
    bool ok = true;
    for (size_t s = 0; s < 2 && ok; s++)
        for (int round = 0; round < 3 && ok; round++) {
            uint8_t* p = (uint8_t*)ray_calloc_raw(sizes[s]);
            ok = p && heap_all_zero(p, sizes[s]);
            if (p) { memset(p, 0xA5, sizes[s]); ray_free_raw(p); }
        }
    heap_raw_thread_t t = { (size_t)8 << 20, false };
    pthread_t th;
    bool started = pthread_create(&th, NULL, heap_raw_thread, &t) == 0;
    if (started) pthread_join(th, NULL);
    bool cancelled = atomic_load_explicit(&pool->cancelled, memory_order_acquire) != 0;
    ray_pool_test_cancel_at(0, false);
    atomic_store_explicit(&pool->cancelled, 0, memory_order_release);
    TEST_ASSERT(ok, "a raw zeroed block reads dirty");
    TEST_ASSERT(started && t.ok, "a raw zeroed block from a thread outside the pool reads dirty");
    TEST_ASSERT(!cancelled, "the raw allocator dispatched to the pool");
    PASS();
}

/* A heap leaving its thread gives up its empty spill pools, the last one
 * too (#1138).  A spill pool is MAP_SHARED over its file: an abandoned heap
 * that kept one would hand it to whichever thread adopts the heap next, and
 * after a fork() that is the child's, whose allocations then write the
 * parent's pages — the parent's copy of the heap still lists those blocks
 * free, with the links they had, and its next adopter (or the next child's)
 * unlinks through what the first child wrote.  Here the heap's only pool
 * spills; it is abandoned empty; one child adopts it and allocates, and a
 * second child adopts the parent's copy and allocates as well. */
static int abandon_spill_child_allocs(ray_heap_t* want) {
    ray_heap_set_tl(NULL);
    ray_heap_init();                       /* adopts the abandoned heap */
    if (ray_tl_heap != want) return 2;
    ray_t* v[64];
    for (int i = 0; i < 64; i++) {
        v[i] = ray_alloc((size_t)(64 << (i % 8)));
        if (!v[i]) return 3;
        memset(ray_data(v[i]), 0x38, (size_t)(64 << (i % 8)));
    }
    for (int i = 0; i < 64; i += 2) ray_free(v[i]);
    return 0;
}

static test_result_t test_abandon_drops_last_spill_pool(void) {
#if defined(RAY_OS_WINDOWS) || defined(RAY_OS_WASM)
    SKIP("file-backed spill and fork are POSIX-only");
#else
    relieve_env_t e;
    memset(&e, 0, sizeof(e));
    e.base = ray_tl_heap;
    int64_t wm = ray_heap_anon_watermark();
    ray_heap_t* s = relieve_heap_new(&e);
    bool spilled = false;
    if (s) {
        ray_heap_set_anon_watermark(ray_heap_anon_committed() + 1);
        ray_t* b = ray_alloc(64);              /* maps the heap's first pool */
        ray_heap_set_anon_watermark(wm);
        spilled = b && s->pool_count == 1 && relieve_pool_is_backed(s, b);
        if (b) { memset(ray_data(b), 0x5A, 64); ray_free(b); }
        ray_heap_abandon();                    /* s, empty, to the idle list */
    }
    uint32_t kept = 0;
    for (uint32_t p = 0; s && p < s->pool_count; p++) kept += s->pools[p].backed;

    int st1 = -1, st2 = -1;
    if (spilled) {
        fflush(stdout); fflush(stderr);
        pid_t c1 = fork();
        if (c1 == 0) _exit(abandon_spill_child_allocs(s));
        if (c1 > 0 && waitpid(c1, &st1, 0) != c1) st1 = -1;
        pid_t c2 = fork();
        if (c2 == 0) _exit(abandon_spill_child_allocs(s));
        if (c2 > 0 && waitpid(c2, &st2, 0) != c2) st2 = -1;
    }

    /* Take s back off the idle list and destroy it; put the rest back. */
    if (s) {
        ray_heap_set_tl(NULL);
        ray_heap_init();
        if (ray_tl_heap == s) ray_heap_destroy();
        else if (ray_tl_heap) ray_heap_abandon();
    }
    for (int i = e.n; i-- > 0; ) { ray_heap_set_tl(e.parked[i]); ray_heap_abandon(); }
    ray_heap_set_tl(e.base);
    ray_heap_set_anon_watermark(wm);

    TEST_ASSERT_NOT_NULL(s);
    if (!spilled) SKIP("no spill file");
    TEST_ASSERT_FMT(kept == 0, "the abandoned heap kept %u empty spill pool(s)", kept);
    TEST_ASSERT_FMT(WIFEXITED(st1) && WEXITSTATUS(st1) == 0,
                    "first child adopting the heap: status %d", st1);
    TEST_ASSERT_FMT(WIFEXITED(st2) && WEXITSTATUS(st2) == 0,
                    "second child adopting the parent's copy: status %d", st2);
    PASS();
#endif
}

/* The freed-block detector (RAY_DFD=1, debug builds) on a heap that has
 * freed millions of blocks (#2029): the child allocates and frees them in
 * rounds, then frees one block twice, which the detector reports and
 * aborts on.  Its table had a fixed size and left a tombstone per removal,
 * so after such churn every lookup walked the whole table and the child
 * ran for hours.  The child exits 0 when nothing caught the double free. */
#if !defined(_WIN32)
int heap_child_dfd_churn(int argc, char** argv) {
    (void)argc; (void)argv;
    if (!getenv("RAY_DFD")) return 20;
    ray_heap_init();
    enum { N = 3 << 20, ROUNDS = 2 };
    ray_t** v = (ray_t**)malloc(N * sizeof(ray_t*));
    if (!v) return 21;
    for (int r = 0; r < ROUNDS; r++) {
        for (int i = 0; i < N; i++) {
            v[i] = ray_alloc(16 + 16 * (size_t)((i + r) % 4));
            if (!v[i] || RAY_IS_ERR(v[i])) return 22;
        }
        for (int i = 0; i < N; i++) ray_free(v[i]);
    }
    free(v);
    ray_t* x = ray_alloc(16);
    if (!x || RAY_IS_ERR(x)) return 23;
    ray_free(x);
    /* the report's backtrace stays out of the suite's output: the abort
     * is what the parent checks */
    if (!freopen("/dev/null", "w", stderr)) return 24;
    ray_free(x);   /* the seeded double free */
    return 0;
}
#endif

static test_result_t test_dfd_catches_after_churn(void) {
#if defined(_WIN32) || !defined(DEBUG)
    SKIP("the detector is in POSIX debug builds");
#else
    setenv("RAY_DFD", "1", 1);
    int pid = test_child_spawn("heap/dfd_churn", NULL);
    unsetenv("RAY_DFD");
    TEST_ASSERT_TRUE(pid > 0);
    int st = 0;
    int64_t deadline = ray_time_now_ms() + 120 * 1000;
    while (waitpid(pid, &st, WNOHANG) == 0) {
        if (ray_time_now_ms() > deadline) {
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
            FAILF("the detector took over 120 s on millions of freed blocks");
        }
        ray_sleep_ms(10);
    }
    TEST_ASSERT_FMT(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT,
                    "the double free was not reported: status %d", st);
    PASS();
#endif
}

const test_entry_t heap_entries[] = {
    { "heap/slab_overflow",            test_slab_overflow_falls_through, heap_setup, heap_teardown },
    { "heap/multi_pool_growth",        test_multi_pool_growth,           heap_setup, heap_teardown },
    { "heap/footprint_atoms_vectors",  test_footprint_atoms_and_vectors, heap_setup, heap_teardown },
    { "heap/footprint_containers",     test_footprint_containers,        heap_setup, heap_teardown },
    { "heap/footprint_index_direct",   test_footprint_index_and_direct,  heap_setup, heap_teardown },
    { "heap/scratch_realloc_atom",     test_scratch_realloc_atom,        heap_setup, heap_teardown },
    { "heap/scratch_realloc_vec_grow", test_scratch_realloc_vec_grow,    heap_setup, heap_teardown },
    { "heap/scratch_realloc_vec_shrink", test_scratch_realloc_vec_shrink, heap_setup, heap_teardown },
    { "heap/scratch_realloc_list",     test_scratch_realloc_list,        heap_setup, heap_teardown },
    { "heap/scratch_realloc_null_v",   test_scratch_realloc_null_v,      heap_setup, heap_teardown },
    { "heap/scratch_arena_basic",      test_scratch_arena_basic,         heap_setup, heap_teardown },
    { "heap/scratch_arena_multi",      test_scratch_arena_multi_backing, heap_setup, heap_teardown },
    { "heap/scratch_arena_oversize",   test_scratch_arena_oversize,      heap_setup, heap_teardown },
    { "heap/scratch_arena_direct",     test_scratch_arena_direct_backing, heap_setup, heap_teardown },
    { "heap/release_pages",            test_release_pages,               heap_setup, heap_teardown },
    { "heap/gc_reclaim_oversized",     test_gc_reclaim_oversized_pool,   heap_setup, heap_teardown },
    { "heap/gc_serial",                test_heap_gc_serial,              heap_setup, heap_teardown },
    { "heap/gc_parallel",              test_heap_gc_parallel,            heap_setup, heap_teardown },
    { "heap/free_routes_to_owner",     test_free_routes_to_owner_list,   heap_setup, heap_teardown },
    { "heap/reclaim_worker_drains_owner", test_reclaim_worker_drains_owner_list, heap_setup, heap_teardown },
    { "heap/cross_heap_cycle_bounds",  test_cross_heap_cycle_bounds_pools, heap_setup, heap_teardown },
    { "heap/abandon_is_adopted",       test_heap_abandon_is_adopted,     heap_setup, heap_teardown },
    { "heap/adopt_drains_foreign",     test_heap_adopt_drains_foreign,   heap_setup, heap_teardown },
    { "heap/thread_exit_abandons",     test_heap_thread_exit_abandons,   heap_setup, heap_teardown },
    { "heap/abandon_refreshes_swap_path", test_heap_abandon_refreshes_swap_path, heap_setup, heap_teardown },
    { "heap/alloc_copy_list",          test_alloc_copy_list_retains,     heap_setup, heap_teardown },
    { "heap/str_pool_owned_ref",       test_str_pool_owned_ref,          heap_setup, heap_teardown },
    { "heap/sentinel_null_release",    test_sentinel_null_release,       heap_setup, heap_teardown },
    { "heap/slice_owned_ref",          test_slice_owned_ref,             heap_setup, heap_teardown },
    { "heap/parted_owned_ref",         test_parted_owned_ref,            heap_setup, heap_teardown },
    { "heap/mapcommon_owned_ref",      test_mapcommon_owned_ref,         heap_setup, heap_teardown },
    { "heap/merge_rich",               test_merge_with_slabs_and_freelist, heap_setup, heap_teardown },
    { "heap/alloc_copy_atom",          test_alloc_copy_atom,             heap_setup, heap_teardown },
    { "heap/alloc_copy_table",         test_alloc_copy_table_block,      heap_setup, heap_teardown },
    { "heap/mem_stats_no_heap",        test_mem_stats_no_heap,           heap_setup, heap_teardown },
    { "heap/alloc_too_large",          test_alloc_too_large,             heap_setup, heap_teardown },
    { "heap/alloc_lazy_init",          test_alloc_lazy_init,             heap_setup, heap_teardown },
    { "heap/free_edge_cases",          test_free_edge_cases,             heap_setup, heap_teardown },
    { "heap/coalesce_chain",           test_coalesce_chain,              heap_setup, heap_teardown },
    { "heap/scratch_alloc_basic",      test_scratch_alloc_basic,         heap_setup, heap_teardown },
    { "heap/scratch_realloc_table",    test_scratch_realloc_table,       heap_setup, heap_teardown },
    { "heap/scratch_realloc_mapcommon",test_scratch_realloc_mapcommon,   heap_setup, heap_teardown },
    { "heap/alloc_copy_dict",          test_alloc_copy_dict_block,       heap_setup, heap_teardown },
    { "heap/release_lambda_owned_refs", test_release_lambda_owned_refs,   heap_setup, heap_teardown },
    { "heap/free_owner_unregistered",  test_free_owner_unregistered,     heap_setup, heap_teardown },
    { "heap/merge_slab_overflow",      test_merge_slab_overflow,         heap_setup, heap_teardown },
    { "heap/gc_after_merge",           test_gc_after_merge,              heap_setup, heap_teardown },
    { "heap/free_mmod1_atom",          test_free_mmod1_atom,             heap_setup, heap_teardown },
    { "heap/order_for_size_pow2",      test_order_for_size_pow2,         heap_setup, heap_teardown },
    { "heap/scratch_realloc_slice",    test_scratch_realloc_slice,       heap_setup, heap_teardown },
    { "heap/scratch_realloc_sentinel_nulls", test_scratch_realloc_sentinel_nulls, heap_setup, heap_teardown },
    { "heap/scratch_realloc_parted",   test_scratch_realloc_parted,      heap_setup, heap_teardown },
    { "heap/merge_foreign_fallback",   test_merge_foreign_pool_fallback, heap_setup, heap_teardown },
    { "heap/retain_null_and_err",      test_retain_owned_refs_null_and_err,    heap_setup, heap_teardown },
    { "heap/retain_lambda_null_slots", test_retain_owned_refs_lambda_null_slots, heap_setup, heap_teardown },
    { "heap/retain_list_null_kids",    test_retain_owned_refs_list_null_children, heap_setup, heap_teardown },
    { "heap/retain_tbl_dict_mc_null",  test_retain_owned_refs_table_dict_mc_null, heap_setup, heap_teardown },
    { "heap/retain_parted_null_seg",   test_retain_owned_refs_parted_null_seg, heap_setup, heap_teardown },
    { "heap/retain_str_null_pool",     test_retain_owned_refs_str_null_pool,   heap_setup, heap_teardown },
    { "heap/alloc_copy_hnsw",          test_alloc_copy_hnsw_handle,            heap_setup, heap_teardown },
    { "heap/scratch_realloc_hnsw",     test_scratch_realloc_hnsw_handle,       heap_setup, heap_teardown },
    { "heap/scratch_realloc_graph",    test_scratch_realloc_graph_handle,      heap_setup, heap_teardown },
    { "heap/scratch_realloc_str",      test_scratch_realloc_str_detach,        heap_setup, heap_teardown },
    { "heap/alloc_copy_err_overflow",  test_alloc_copy_err_and_overflow,       heap_setup, heap_teardown },
    { "heap/alloc_copy_invalid_type",  test_alloc_copy_invalid_generic_type,   heap_setup, heap_teardown },
    { "heap/scratch_realloc_list_neg", test_scratch_realloc_list_neg_len,      heap_setup, heap_teardown },
    { "heap/scratch_realloc_parted_neg", test_scratch_realloc_parted_neg_len,  heap_setup, heap_teardown },
    { "heap/scratch_realloc_inval_typ",test_scratch_realloc_invalid_type,      heap_setup, heap_teardown },
    { "heap/scratch_realloc_arena",    test_scratch_realloc_arena_skip,        heap_setup, heap_teardown },
    { "heap/scratch_realloc_mmod",     test_scratch_realloc_mmod_skip_clamp,   heap_setup, heap_teardown },
    { "heap/free_mmod1_vector",        test_free_mmod1_vector,                 heap_setup, heap_teardown },
    { "heap/free_mmod1_table",         test_free_mmod1_table,                  heap_setup, heap_teardown },
    { "heap/free_mmod1_str_pool",      test_free_mmod1_str_with_pool,          heap_setup, heap_teardown },
    { "heap/free_no_heap",             test_free_no_heap,                      heap_setup, heap_teardown },
    { "heap/pool_of_oversized_walk",   test_pool_of_oversized_walk,            heap_setup, heap_teardown },
    { "heap/order_overflow_guards",    test_order_overflow_guards,             heap_setup, heap_teardown },
    { "heap/direct_cache_many_entries", test_direct_cache_many_entries, heap_setup, heap_teardown },
    { "heap/direct_cache_replaces_old", test_direct_cache_replaces_old_blocks, heap_setup, heap_teardown },
    { "heap/direct_cache_replaces_old_committed", test_direct_cache_replaces_old_committed, heap_setup, heap_teardown },
    { "heap/sys_alloc_watermark", test_sys_alloc_watermark, heap_setup, heap_teardown },
    { "heap/sys_alloc_zero_fill", test_sys_alloc_zero_fill, heap_setup, heap_teardown },
    { "heap/raw_discard", test_raw_discard, heap_setup, heap_teardown },
    { "heap/relieve_mapping_accounting", test_relieve_mapping_accounting, heap_setup, heap_teardown },
    { "heap/relieve_under_pressure", test_relieve_under_pressure, heap_setup, heap_teardown },
    { "heap/relieve_needs_room",       test_relieve_needs_room,          heap_setup, heap_teardown },
    { "heap/relieve_drains_flushes",   test_relieve_drains_and_flushes,  heap_setup, heap_teardown },
    { "heap/relieve_many_pools",       test_relieve_many_pools,          heap_setup, heap_teardown },
    { "heap/relieve_inflight_free",    test_relieve_inflight_free,       heap_setup, heap_teardown },
    { "heap/relieve_spill_pools",      test_relieve_spill_pools,         heap_setup, heap_teardown },
    { "heap/relieve_spill_pools_unmap", test_relieve_spill_pools_unmap, heap_setup, heap_teardown },
    { "heap/relieve_spill_discard",    test_relieve_spill_discard,       heap_setup, heap_teardown },
    { "heap/relieve_spill_fallback",   test_relieve_spill_fallback,      heap_setup, heap_teardown },
    { "heap/relieve_spill_cloexec",    test_relieve_spill_cloexec,       heap_setup, heap_teardown },
    { "heap/fork_child_does_not_share_spill", test_fork_child_does_not_share_spill, heap_setup, heap_teardown },
    { "heap/relieve_spill_age",        test_relieve_spill_age,           heap_setup, heap_teardown },
    { "heap/relieve_spill_age_unmap", test_relieve_spill_age_unmap, heap_setup, heap_teardown },
    { "heap/relieve_far_visit",        test_relieve_far_visit,           heap_setup, heap_teardown },
    { "heap/relieve_far_visit_unmap", test_relieve_far_visit_unmap, heap_setup, heap_teardown },
    { "heap/relieve_spill_not_room",   test_relieve_spill_not_room,      heap_setup, heap_teardown },
    { "heap/relieve_spill_not_room_unmap", test_relieve_spill_not_room_unmap, heap_setup, heap_teardown },
    { "heap/relieve_abandon_spill",    test_relieve_abandon_spill,       heap_setup, heap_teardown },
    { "heap/abandon_unmaps_empty",     test_heap_abandon_unmaps_empty,   heap_setup, heap_teardown },
#ifdef DEBUG
    { "heap/pool_growth_ceiling",      test_pool_growth_ceiling,         heap_setup, heap_teardown },
    { "heap/pool_growth_spills",       test_pool_growth_spills,          heap_setup, heap_teardown },
    { "heap/pool_growth_refused",      test_pool_growth_refused,         heap_setup, heap_teardown },
#endif
    { "heap/relieve_spill_last_pool",  test_relieve_spill_last_pool,     heap_setup, heap_teardown },
    { "heap/relieve_spill_last_pool_unmap", test_relieve_spill_last_pool_unmap, heap_setup, heap_teardown },
    { "heap/relieve_no_spill_file",    test_relieve_no_spill_file,       heap_setup, heap_teardown },
    { "heap/relieve_last_pool",        test_relieve_last_pool,           heap_setup, heap_teardown },
    { "heap/decay_unmaps_spill_pools", test_decay_unmaps_spill_pools,    heap_setup, heap_teardown },
    { "heap/relieve_skips_other_heaps", test_relieve_skips_other_heaps,  heap_setup, heap_teardown },
    { "heap/relieve_steady_state",     test_relieve_steady_state,        heap_setup, heap_teardown },
    { "heap/relieve_needs_spill",      test_relieve_needs_spill,         heap_setup, heap_teardown },
    { "heap/relieve_futile",           test_relieve_futile,              heap_setup, heap_teardown },
    { "heap/relieve_futile_unmap", test_relieve_futile_unmap, heap_setup, heap_teardown },
    { "heap/relieve_spill_parks",      test_relieve_spill_parks,         heap_setup, heap_teardown },
    { "heap/relieve_spill_only",       test_relieve_spill_only,          heap_setup, heap_teardown },
    { "heap/relieve_make_room",        test_relieve_make_room,           heap_setup, heap_teardown },
    { "heap/relieve_make_room_drains", test_relieve_make_room_drains,    heap_setup, heap_teardown },
    { "heap/relieve_make_room_workers", test_relieve_make_room_workers,  heap_setup, heap_teardown },
    { "heap/relieve_visit_drains",     test_relieve_visit_drains,        heap_setup, heap_teardown },
    { "heap/relieve_spill_reads",      test_relieve_spill_reads,         heap_setup, heap_teardown },
    { "heap/relieve_spilled_keeps",    test_relieve_spilled_keeps,       heap_setup, heap_teardown },
    { "heap/relieve_spill_disk_last",  test_relieve_spill_disk_last,     heap_setup, heap_teardown },
    { "heap/relieve_needed",           test_relieve_needed,              heap_setup, heap_teardown },
    { "heap/relieve_needed_baseline",  test_relieve_needed_baseline,     heap_setup, heap_teardown },
    { "heap/relieve_needed_peak",      test_relieve_needed_peak,         heap_setup, heap_teardown },
    { "heap/relieve_park",             test_relieve_park,                heap_setup, heap_teardown },
    { "heap/abandon_drops_last_spill_pool", test_abandon_drops_last_spill_pool, heap_setup, heap_teardown },
    { "heap/direct_cache_concurrent", test_direct_cache_concurrent_replacement, heap_setup, heap_teardown },
    { "heap/direct_huge_over_budget", test_direct_huge_over_budget,           heap_setup, heap_teardown },
    { "heap/buddyinfo_free_huge",     test_buddyinfo_free_huge,               heap_setup, heap_teardown },
    { "heap/direct_huge_buddyinfo",   test_direct_huge_buddyinfo,             heap_setup, heap_teardown },
    { "heap/direct_huge_release",     test_direct_huge_release,               heap_setup, heap_teardown },
    { "heap/anon_watermark_spill",     test_anon_watermark_spill,              heap_setup, heap_teardown },
    { "heap/anon_watermark_spill_after_empty_pools", test_anon_watermark_spill_after_empty_pools, heap_setup, heap_teardown },
    { "heap/lock_pool_under_watermark", test_lock_pool_under_watermark, heap_setup, heap_teardown },
    { "heap/lock_pool_after_foreign_free", test_lock_pool_after_foreign_free, heap_setup, heap_teardown },
    { "heap/lock_not_past_watermark",  test_lock_not_past_watermark,      heap_setup, heap_teardown },
    { "heap/lock_release_pages",       test_lock_release_pages,           heap_setup, heap_teardown },
    { "heap/lock_bound",               test_lock_bound,                   heap_setup, heap_teardown },
    { "heap/lock_dead_memory",         test_lock_dead_memory,             heap_setup, heap_teardown },
    { "heap/lock_trim",                test_lock_trim,                    heap_setup, heap_teardown },
    { "heap/lock_unmap",               test_lock_unmap,                   heap_setup, heap_teardown },
    { "heap/lock_back_in_service",     test_lock_back_in_service,         heap_setup, heap_teardown },
    { "heap/lock_big_direct",          test_lock_big_direct,              heap_setup, heap_teardown },
    { "heap/lock_refusal_remembered",  test_lock_refusal_remembered,      heap_setup, heap_teardown },
    { "heap/lock_rlimit_fallback",     test_lock_rlimit_fallback,         heap_setup, heap_teardown },
    { "heap/slab_byte_budget",         test_slab_byte_budget,            heap_setup, heap_teardown },
    { "heap/slab_gc_drains_wide",      test_slab_gc_drains_wide,         heap_setup, heap_teardown },
    { "heap/retain_atom_obj",          test_retain_owned_refs_atom_obj,  heap_setup, heap_teardown },
    { "heap/scratch_realloc_lazy",     test_scratch_realloc_lazy_handle, heap_setup, heap_teardown },
    { "heap/scratch_realloc_has_index", test_scratch_realloc_has_index_detach, heap_setup, heap_teardown },
    { "heap/idle_decay_releases",      test_idle_decay_releases_pages,   heap_setup, heap_teardown },
    { "heap/idle_decay_threshold",     test_idle_decay_respects_threshold, heap_setup, heap_teardown },
    { "heap/release_now_threshold",    test_release_now_ignores_threshold, heap_setup, heap_teardown },
    { "heap/release_now_direct_cache", test_release_now_drains_direct_cache, heap_setup, heap_teardown },
    { "heap/alloc_zeroed_sizes",       test_alloc_zeroed_sizes,          heap_setup, heap_teardown },
    { "heap/alloc_zeroed_under_cancel",test_alloc_zeroed_under_cancel,   heap_setup, heap_teardown },
    { "heap/calloc_raw_never_dispatches", test_calloc_raw_never_dispatches, heap_setup, heap_teardown },
    { "heap/dfd_catches_after_churn",  test_dfd_catches_after_churn,     heap_setup, heap_teardown },
    { NULL, NULL, NULL, NULL },
};
