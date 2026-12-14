/* Multi-thread allocator stress.  Each worker owns its heap and only frees
 * its OWN blocks (no cross-thread reference), so destroy is race-free.  Runs
 * under the global parallel flag to exercise the same-pool coalescing path in
 * heap_coalesce.  TSan/ASan target for the parallel-coalescing change. */
#define _POSIX_C_SOURCE 200809L
#include "test.h"
#include <rayforce.h>
#include "mem/heap.h"
#include "core/timer.h"        /* the waits' deadline */
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

extern void ray_parallel_begin(void);
extern void ray_parallel_end(void);
extern RAY_TLS bool ray_rc_sync;

#define HP_WORKERS 4
#define HP_ROUNDS  4000
#define HP_LIVE    64

static void* hp_worker(void* _) {
    (void)_;
    ray_heap_init();
    ray_rc_sync = true;
    ray_t* live[HP_LIVE] = {0};
    for (long r = 0; r < HP_ROUNDS; r++) {
        for (int i = 0; i < HP_LIVE; i++) {
            /* mix slab-range (96B) and morsel-range (8KB) sizes */
            size_t sz = (i & 1) ? 8192 : 96;
            if (live[i]) ray_free(live[i]);
            live[i] = ray_alloc(sz);
        }
    }
    for (int i = 0; i < HP_LIVE; i++)
        if (live[i]) ray_free(live[i]);
    ray_heap_destroy();
    return NULL;
}

/* N workers churn their own blocks concurrently under the parallel flag. */
static test_result_t test_parallel_concurrent_churn(void) {
    ray_parallel_begin();
    pthread_t th[HP_WORKERS];
    for (int i = 0; i < HP_WORKERS; i++)
        pthread_create(&th[i], NULL, hp_worker, NULL);
    for (int i = 0; i < HP_WORKERS; i++)
        pthread_join(th[i], NULL);
    ray_parallel_end();
    PASS();   /* success = no crash, no sanitizer report */
}

/* Single thread: alloc then free a batch of small blocks while the parallel
 * flag is set; the frees take the same-pool coalescing path.  parallel_end
 * runs GC.  No crash = pass. */
static test_result_t test_parallel_same_pool_coalesce(void) {
    ray_parallel_begin();
    ray_t* b[128];
    for (int i = 0; i < 128; i++) b[i] = ray_alloc(96);
    for (int i = 0; i < 128; i++) ray_free(b[i]);
    ray_parallel_end();
    PASS();
}

/* One thread frees its blocks while another releases their buddies (#2133).
 * The owner allocates pairs of buddy blocks too large for the slab caches,
 * so each free merges with its buddy when that reads free, and hands the
 * second of each pair to a releaser thread.  Then both let go at once: the
 * owner frees the first blocks, the releaser drops the last reference to
 * the second ones, which go back to the owner's foreign list.  A block
 * being released reads a count of 0 for a moment before it is freed; a
 * merge that took that for free would hand out memory the releaser still
 * writes, then free it a second time when the release lands.  Every round
 * ends with the owner taking all its memory back and checking that no two
 * blocks it holds overlap.  Each thread waits for the other with a
 * deadline, so a regression that crashes or wedges one of them fails the
 * test instead of hanging it. */
#define CR_PAIRS  64
#define CR_ROUNDS 300
#define CR_SIZE   (100 * 1024)          /* order 17: past the slab orders */
static ray_t* cr_second[CR_PAIRS];
static _Atomic int cr_round;           /* round the releaser may start */
static _Atomic int cr_done;            /* rounds the releaser finished */
static _Atomic int cr_stop;            /* the owner gave up: releaser exits */
#define CR_WAIT_MS 30000               /* longest wait for the other thread */
/* Spin until *v reaches r.  False when the deadline passes or the owner
 * stops the run first. */
static bool cr_wait(_Atomic int* v, int r) {
    int64_t deadline = ray_time_now_ms() + CR_WAIT_MS;
    for (unsigned spin = 1; atomic_load_explicit(v, memory_order_acquire) < r; spin++) {
        if (atomic_load_explicit(&cr_stop, memory_order_relaxed)) return false;
        if (!(spin & 4095) && ray_time_now_ms() > deadline) return false;
    }
    return true;
}
static void* cr_releaser(void* _) {
    (void)_;
    ray_heap_init();
    ray_rc_sync = true;
    for (int r = 1; r <= CR_ROUNDS; r++) {
        if (!cr_wait(&cr_round, r)) break;
        for (int i = 0; i < CR_PAIRS; i++) ray_release(cr_second[i]);
        atomic_store_explicit(&cr_done, r, memory_order_release);
    }
    ray_heap_destroy();
    return NULL;
}
static int cr_cmp(const void* x, const void* y) {
    uintptr_t a = (uintptr_t)*(ray_t* const*)x, b = (uintptr_t)*(ray_t* const*)y;
    return (a > b) - (a < b);
}
static test_result_t test_parallel_coalesce_vs_release(void) {
    ray_rc_sync = true;
    atomic_store(&cr_round, 0);
    atomic_store(&cr_done, 0);
    atomic_store(&cr_stop, 0);
    pthread_t th;
    TEST_ASSERT_EQ_I(pthread_create(&th, NULL, cr_releaser, NULL), 0);
    ray_t* first[CR_PAIRS];
    ray_t* all[2 * CR_PAIRS];
    int bad = 0, stuck = 0;
    for (int r = 1; r <= CR_ROUNDS && !stuck; r++) {
        for (int i = 0; i < CR_PAIRS; i++) {
            first[i] = ray_alloc(CR_SIZE);
            cr_second[i] = ray_alloc(CR_SIZE);
        }
        atomic_store_explicit(&cr_round, r, memory_order_release);
        for (int i = 0; i < CR_PAIRS; i++) ray_release(first[i]);
        if (!cr_wait(&cr_done, r)) {
            /* The releaser never finished the round: its blocks are not
             * ours to take back, and it may never return to be joined. */
            stuck = r;
            break;
        }
        /* Take everything back: the releases are on the foreign list, and
         * an allocation that runs dry drains it. */
        for (int i = 0; i < 2 * CR_PAIRS; i++) all[i] = ray_alloc(CR_SIZE);
        qsort(all, 2 * CR_PAIRS, sizeof(ray_t*), cr_cmp);
        for (int i = 1; i < 2 * CR_PAIRS; i++)
            if ((uintptr_t)all[i - 1] + BSIZEOF(all[i - 1]->order) > (uintptr_t)all[i]) bad++;
        for (int i = 0; i < 2 * CR_PAIRS; i++) ray_free(all[i]);
    }
    ray_rc_sync = false;
    if (stuck) {
        atomic_store(&cr_stop, 1);
        pthread_detach(th);
        FAILF("the releaser did not finish round %d within %d ms", stuck, CR_WAIT_MS);
    }
    pthread_join(th, NULL);
    TEST_ASSERT_FMT(bad == 0, "%d blocks handed out overlap the next", bad);
    PASS();
}

const test_entry_t heap_parallel_entries[] = {
    { "heap_parallel/concurrent_churn",   test_parallel_concurrent_churn,  NULL, NULL },
    { "heap_parallel/same_pool_coalesce", test_parallel_same_pool_coalesce, NULL, NULL },
    { "heap_parallel/coalesce_vs_release", test_parallel_coalesce_vs_release, NULL, NULL },
    { NULL, NULL, NULL, NULL },
};
