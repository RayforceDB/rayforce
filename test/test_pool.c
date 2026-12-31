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

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* CPU_SET / sched_setaffinity: the CPU-set sizing test */
#endif
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "test.h"
#include <rayforce.h>
#include <rayforce.h>
#include "core/pool.h"
#include "core/poll.h"
#include "core/platform.h"
#include "page_cache.h"   /* ray_test_file_refaults: the fault budget */
#include "core/timer.h"
#include "core/profile.h"   /* ray_profile_now_ns: bounded waits */
#include "mem/heap.h"
#include "ops/ops.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#if defined(__linux__) || defined(__APPLE__)
#include <unistd.h>
#include <sys/socket.h>
#include <time.h>
#endif

#if defined(__linux__)
static void epoll_sleep_ms(long ms) {
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif

/* --------------------------------------------------------------------------
 * Test: parallel sum via executor (ray_sum on large vector)
 *
 * 100k elements above RAY_PARALLEL_THRESHOLD (65536) triggers the parallel
 * reduction path in exec.c.
 * -------------------------------------------------------------------------- */

static test_result_t test_parallel_sum(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n = 100000;
    ray_t* vec = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_NOT_NULL(vec);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vec));
    vec->len = n;

    int64_t* vals = (int64_t*)ray_data(vec);
    for (int64_t i = 0; i < n; i++) vals[i] = i + 1;  /* 1..n */

    int64_t expected = n * (n + 1) / 2;

    int64_t col_name = ray_sym_intern("val", 3);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, col_name, vec);

    ray_graph_t* g = ray_graph_new(tbl);
    ray_op_t* scan = ray_scan(g, "val");
    ray_op_t* sum_op = ray_sum(g, scan);

    ray_t* result = ray_execute(g, sum_op);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    TEST_ASSERT_EQ_I(result->i64, expected);

    ray_release(result);
    ray_graph_free(g);
    ray_release(tbl);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: parallel binary add via executor
 * -------------------------------------------------------------------------- */

static test_result_t test_parallel_add(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n = 100000;
    ray_t* a_vec = ray_vec_new(RAY_I64, n);
    ray_t* b_vec = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_FALSE(RAY_IS_ERR(a_vec));
    TEST_ASSERT_FALSE(RAY_IS_ERR(b_vec));
    a_vec->len = n;
    b_vec->len = n;

    int64_t* a = (int64_t*)ray_data(a_vec);
    int64_t* b = (int64_t*)ray_data(b_vec);
    for (int64_t i = 0; i < n; i++) { a[i] = i; b[i] = n - i; }

    int64_t name_a = ray_sym_intern("a", 1);
    int64_t name_b = ray_sym_intern("b", 1);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, name_a, a_vec);
    tbl = ray_table_add_col(tbl, name_b, b_vec);

    ray_graph_t* g = ray_graph_new(tbl);
    ray_op_t* sa = ray_scan(g, "a");
    ray_op_t* sb = ray_scan(g, "b");
    ray_op_t* add = ray_add(g, sa, sb);

    ray_t* result = ray_execute(g, add);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_I64);
    TEST_ASSERT_EQ_I(ray_len(result), n);

    /* Every element should be n (i + (n - i)) */
    int64_t* rdata = (int64_t*)ray_data(result);
    for (int64_t i = 0; i < n; i++) {
        TEST_ASSERT_EQ_I(rdata[i], n);
    }

    ray_release(result);
    ray_graph_free(g);
    ray_release(tbl);
    ray_release(a_vec);
    ray_release(b_vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: parallel group-by sum via executor
 * -------------------------------------------------------------------------- */

static test_result_t test_parallel_group_sum(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n = 100000;
    ray_t* id_vec = ray_vec_new(RAY_I64, n);
    ray_t* v_vec  = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_FALSE(RAY_IS_ERR(id_vec));
    TEST_ASSERT_FALSE(RAY_IS_ERR(v_vec));
    id_vec->len = n;
    v_vec->len = n;

    int64_t* ids = (int64_t*)ray_data(id_vec);
    int64_t* vs  = (int64_t*)ray_data(v_vec);

    /* 4 groups: ids 0,1,2,3 cycling. v = group_id + 1 */
    for (int64_t i = 0; i < n; i++) {
        ids[i] = i % 4;
        vs[i] = ids[i] + 1;
    }

    /* Expected sums: each group has n/4=25000 elements
     * group 0: 25000 * 1 = 25000
     * group 1: 25000 * 2 = 50000
     * group 2: 25000 * 3 = 75000
     * group 3: 25000 * 4 = 100000
     */

    int64_t name_id = ray_sym_intern("id", 2);
    int64_t name_v  = ray_sym_intern("v", 1);
    ray_t* tbl = ray_table_new(2);
    tbl = ray_table_add_col(tbl, name_id, id_vec);
    tbl = ray_table_add_col(tbl, name_v, v_vec);

    ray_graph_t* g = ray_graph_new(tbl);

    /* Build group-by using the same API as test_graph.c */
    ray_op_t* key = ray_scan(g, "id");
    ray_op_t* val = ray_scan(g, "v");

    ray_op_t* key_arr[] = { key };
    ray_op_t* agg_ins[] = { val };
    uint16_t agg_ops[] = { OP_SUM };

    ray_op_t* grp = ray_group(g, key_arr, 1, agg_ops, agg_ins, 1);
    TEST_ASSERT_NOT_NULL(grp);

    ray_t* result = ray_execute(g, grp);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, RAY_TABLE);

    /* Result should have 4 groups */
    int64_t nrows = ray_table_nrows(result);
    TEST_ASSERT_EQ_I(nrows, 4);

    /* Extract key and sum columns by index (0=key, 1=agg) */
    ray_t* res_ids = ray_table_get_col_idx(result, 0);
    ray_t* res_sums = ray_table_get_col_idx(result, 1);
    TEST_ASSERT_NOT_NULL(res_ids);
    TEST_ASSERT_NOT_NULL(res_sums);

    int64_t* rids = (int64_t*)ray_data(res_ids);
    int64_t* rsums = (int64_t*)ray_data(res_sums);

    /* Verify sums (order may vary, so match by group id) */
    int64_t expected_sums[] = {25000, 50000, 75000, 100000};
    for (int64_t i = 0; i < 4; i++) {
        int64_t gid = rids[i];
        TEST_ASSERT_TRUE(gid >= 0 && gid <= 3);
        TEST_ASSERT_EQ_I(rsums[i], expected_sums[gid]);
    }

    ray_release(result);
    ray_graph_free(g);
    ray_release(tbl);
    ray_release(id_vec);
    ray_release(v_vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: parallel min/max via executor
 * -------------------------------------------------------------------------- */

static test_result_t test_parallel_min_max(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n = 100000;
    ray_t* vec = ray_vec_new(RAY_F64, n);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vec));
    vec->len = n;

    double* vals = (double*)ray_data(vec);
    for (int64_t i = 0; i < n; i++) vals[i] = (double)(i - 50000);
    /* Range: -50000.0 to 49999.0 */

    int64_t col_name = ray_sym_intern("x", 1);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, col_name, vec);

    /* Test min */
    ray_graph_t* g = ray_graph_new(tbl);
    ray_op_t* scan = ray_scan(g, "x");
    ray_op_t* min_op = ray_min_op(g, scan);

    ray_t* min_result = ray_execute(g, min_op);
    TEST_ASSERT_FALSE(RAY_IS_ERR(min_result));
    TEST_ASSERT_EQ_I(min_result->type, -RAY_F64);
    TEST_ASSERT_EQ_F(min_result->f64, -50000.0, 1e-6);

    ray_release(min_result);
    ray_graph_free(g);

    /* Test max (new graph, since execute consumes the graph) */
    g = ray_graph_new(tbl);
    scan = ray_scan(g, "x");
    ray_op_t* max_op = ray_max_op(g, scan);

    ray_t* max_result = ray_execute(g, max_op);
    TEST_ASSERT_FALSE(RAY_IS_ERR(max_result));
    TEST_ASSERT_EQ_I(max_result->type, -RAY_F64);
    TEST_ASSERT_EQ_F(max_result->f64, 49999.0, 1e-6);

    ray_release(max_result);
    ray_graph_free(g);
    ray_release(tbl);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: ray_cancel() causes ray_execute() to return RAY_ERR_CANCEL
 * -------------------------------------------------------------------------- */

static test_result_t test_cancel(void) {
    ray_heap_init();
    (void)ray_sym_init();

    int64_t n = 100000;
    ray_t* vec = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vec));
    vec->len = n;
    int64_t* vals = (int64_t*)ray_data(vec);
    for (int64_t i = 0; i < n; i++) vals[i] = i + 1;

    int64_t col_name = ray_sym_intern("val", 3);
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, col_name, vec);

    /* Set cancel before execute — query should return RAY_ERR_CANCEL */
    ray_cancel();

    ray_graph_t* g = ray_graph_new(tbl);
    ray_op_t* scan = ray_scan(g, "val");
    ray_op_t* sum_op = ray_sum(g, scan);
    ray_t* result = ray_execute(g, sum_op);
    /* ray_execute() resets cancel flag at start — first query may succeed */
    if (result) { if (RAY_IS_ERR(result)) ray_error_free(result); else ray_release(result); }

    /* ray_execute() resets the flag, so this tests that the next query works */
    ray_graph_free(g);

    /* Now verify normal execution works after cancel was consumed */
    g = ray_graph_new(tbl);
    scan = ray_scan(g, "val");
    sum_op = ray_sum(g, scan);
    result = ray_execute(g, sum_op);
    TEST_ASSERT_FALSE(RAY_IS_ERR(result));
    TEST_ASSERT_EQ_I(result->type, -RAY_I64);
    int64_t expected = n * (n + 1) / 2;
    TEST_ASSERT_EQ_I(result->i64, expected);

    ray_release(result);
    ray_graph_free(g);
    ray_release(tbl);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* A cancel request must reach BOTH the eval/VM interrupt flag and the pool's
 * worker-cancel flag through the single ray_request_interrupt() entry point,
 * and the clear path must reset both.  Before unification ray_cancel() had no
 * caller, so Ctrl-C set only the eval flag and never stopped parallel workers. */
static test_result_t test_interrupt_sets_both_flags(void) {
    ray_heap_init();
    (void)ray_sym_init();
    ray_pool_t* pool = ray_pool_get();     /* ensure the pool is live (state 2) */
    TEST_ASSERT_NOT_NULL(pool);

    ray_clear_interrupt();
    TEST_ASSERT_FALSE(ray_interrupted());
    TEST_ASSERT_EQ_I((int)atomic_load_explicit(&pool->cancelled, memory_order_relaxed), 0);

    ray_request_interrupt();               /* the unified trigger */
    TEST_ASSERT_TRUE(ray_interrupted());   /* main-thread eval/VM flag */
    TEST_ASSERT_EQ_I((int)atomic_load_explicit(&pool->cancelled, memory_order_relaxed), 1); /* worker flag too */

    ray_clear_interrupt();                  /* the unified reset */
    TEST_ASSERT_FALSE(ray_interrupted());
    TEST_ASSERT_EQ_I((int)atomic_load_explicit(&pool->cancelled, memory_order_relaxed), 0);

    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Direct ray_pool_dispatch / ray_pool_dispatch_n coverage
 *
 * These tests exercise the pool API directly with a private pool, hitting
 * code paths the high-level ray_execute() tests do not reach:
 *   - ray_pool_dispatch with total_elems <= 0 (early return)
 *   - ray_pool_dispatch_n with n_tasks == 0 (early return)
 *   - ray_pool_dispatch_n small n (the entire dispatch_n body)
 *   - cancellation observed mid-dispatch by main + worker threads
 *   - ring growth (n_tasks > initial task_cap=1024)
 *   - single-worker pool create/free
 * -------------------------------------------------------------------------- */

/* Per-task counter incremented by every callback invocation.  Each task
 * increments once for each (start, end) range claim regardless of element
 * count — sufficient to verify dispatch coverage without per-element work. */
typedef struct {
    _Atomic(int64_t) calls;          /* number of fn invocations            */
    _Atomic(int64_t) elem_sum;       /* total elements processed across all */
    _Atomic(uint32_t) saw_worker;    /* bitmask of distinct worker_ids seen */
} pool_count_ctx_t;

static void pool_count_fn(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    pool_count_ctx_t* c = (pool_count_ctx_t*)ctx;
    atomic_fetch_add_explicit(&c->calls, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&c->elem_sum, end - start, memory_order_relaxed);
    if (worker_id < 32) {
        atomic_fetch_or_explicit(&c->saw_worker, 1u << worker_id,
                                 memory_order_relaxed);
    }
}

/* --------------------------------------------------------------------------
 * Test: blocks a worker allocated inside a dispatch and the main thread freed
 * after it are back with their owners by the end of the next dispatch — no
 * registered heap carries a foreign list across a parallel region (issue
 * #619: a stream of parallel joins grew the process by a pool per worker
 * while the freed per-task buffers waited on those lists).
 * -------------------------------------------------------------------------- */

typedef struct {
    ray_t*   blocks[64];
    uint32_t owner[64];      /* worker_id that allocated blocks[i]; 0 = main */
    ray_sem_t worker_started;
    _Atomic(bool) worker_seen;
} pool_alloc_ctx_t;

static void pool_alloc_fn(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    pool_alloc_ctx_t* c = (pool_alloc_ctx_t*)ctx;
    /* Main cannot drain every task before a worker wakes. At least one
     * worker must allocate, regardless of scheduler timing. */
    if (worker_id == 0) {
        if (!atomic_load_explicit(&c->worker_seen, memory_order_acquire))
            ray_sem_wait(&c->worker_started);
    } else if (!atomic_exchange_explicit(&c->worker_seen, true, memory_order_acq_rel)) {
        ray_sem_signal(&c->worker_started);
    }
    for (int64_t i = start; i < end && i < 64; i++) {
        c->blocks[i] = ray_alloc(256u << 10);    /* 256 KB from the caller's heap */
        c->owner[i]  = worker_id;
    }
}

static test_result_t test_dispatch_reclaims_worker_blocks(void) {
    ray_heap_init();

    ray_pool_t pool;
    ray_err_t err = ray_pool_create(&pool, 3);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* A worker publishes its heap once it has run ray_heap_init (and
     * ray_pool_create waits for that).  Wait for all three on that
     * published state, so every slot below is a real heap; one that never
     * shows (its heap init failed) fails the test within a bound rather
     * than hanging it. */
    int64_t until = ray_profile_now_ns() + (int64_t)30 * 1000000000;
    for (uint32_t w = 0; w < pool.n_workers; w++)
        while (!atomic_load(&pool.worker_heaps[w])) {
            if (ray_profile_now_ns() > until) { ray_pool_free(&pool); FAIL("a worker published no heap"); }
            RAY_CPU_RELAX();
        }

    pool_alloc_ctx_t ctx = {0};
    err = ray_sem_init(&ctx.worker_started, 0);
    if (err != RAY_OK) ray_pool_free(&pool);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    int worker_blocks = 0;
    bool all_allocated = true;
    ray_pool_dispatch_n(&pool, pool_alloc_fn, &ctx, 64);
    for (int i = 0; i < 64; i++) {
        if (!ctx.blocks[i]) { all_allocated = false; continue; }
        if (ctx.owner[i] != 0) worker_blocks++;
        ray_free(ctx.blocks[i]);                 /* cross-thread for worker blocks */
    }

    /* Those frees happened after the dispatch ended, so the blocks sit
     * on their owners' foreign lists now; the next dispatch hands them back. */
    pool_count_ctx_t cctx = {0};
    ray_pool_dispatch_n(&pool, pool_count_fn, &cctx, 4);
    bool have_heaps = true, foreign_empty = true;
    for (uint32_t w = 0; w < pool.n_workers; w++) {
        ray_heap_t* wh = (ray_heap_t*)atomic_load(&pool.worker_heaps[w]);
        if (!wh) have_heaps = false;
        else if (atomic_load(&wh->foreign)) foreign_empty = false;
    }

    /* Assertions return from the test: join workers before any can fail,
     * so no live worker retains a pointer to this stack's pool/context. */
    ray_pool_free(&pool);
    ray_sem_destroy(&ctx.worker_started);
    TEST_ASSERT(all_allocated, "all task blocks were allocated");
    TEST_ASSERT(worker_blocks > 0, "some blocks were allocated by workers");
    TEST_ASSERT(have_heaps, "all worker heaps were published");
    TEST_ASSERT(foreign_empty, "dispatch reclaimed every worker foreign list");
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: dispatch with total_elems <= 0 returns immediately, no calls fire
 * -------------------------------------------------------------------------- */

static test_result_t test_dispatch_zero_elems(void) {
    ray_heap_init();

    ray_pool_t pool;
    ray_err_t err = ray_pool_create(&pool, 1);  /* 1 worker thread */
    TEST_ASSERT_EQ_I(err, RAY_OK);

    pool_count_ctx_t ctx = {0};

    /* total_elems == 0 → early return, no dispatch */
    ray_pool_dispatch(&pool, pool_count_fn, &ctx, 0);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), 0);

    /* total_elems negative → also early return */
    ray_pool_dispatch(&pool, pool_count_fn, &ctx, -1);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), 0);

    /* dispatch_n with 0 → early return */
    ray_pool_dispatch_n(&pool, pool_count_fn, &ctx, 0);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), 0);

    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: dispatch over a small range produces exactly 1 task and processes
 * all elements (covers single-task fast path on private pool).
 * -------------------------------------------------------------------------- */

static test_result_t test_dispatch_small(void) {
    ray_heap_init();

    ray_pool_t pool;
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 2), RAY_OK);

    pool_count_ctx_t ctx = {0};
    int64_t n = 100;  /* well below TASK_GRAIN (8192) → 1 task */
    ray_pool_dispatch(&pool, pool_count_fn, &ctx, n);

    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), 1);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.elem_sum), n);

    /* Dispatch again on same pool — verifies pending counter resets cleanly */
    pool_count_ctx_t ctx2 = {0};
    ray_pool_dispatch(&pool, pool_count_fn, &ctx2, n);
    TEST_ASSERT_EQ_I(atomic_load(&ctx2.calls), 1);
    TEST_ASSERT_EQ_I(atomic_load(&ctx2.elem_sum), n);

    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: ray_pool_dispatch_n with small n (covers the dispatch_n body
 * including task ring fill, semaphore signal, main-thread participation,
 * spin-wait for completion).
 * -------------------------------------------------------------------------- */

/* --------------------------------------------------------------------------
 * Test: a dispatch NARROWER than the pool still runs every task, and leaves
 * the pool fully usable for a later wide one (#599).
 *
 * ray_pool_dispatch/_n now signal only min(n_tasks-1, n_workers) workers
 * instead of the whole pool, so the under-signalled workers stay asleep.  The
 * risks that buys are (a) a task nobody claims and (b) signal accounting that
 * drifts across dispatches, starving a later wide window.  Alternating narrow
 * and wide dispatches over one pool catches both: every window is verified for
 * exact task and element counts.
 * -------------------------------------------------------------------------- */
static test_result_t test_dispatch_narrower_than_pool(void) {
    ray_heap_init();

    ray_pool_t pool;
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 4), RAY_OK);

    /* n_tasks below the worker count: 1 wakes nobody, 2 wakes one, etc. */
    for (uint32_t n = 1; n <= 4; n++) {
        pool_count_ctx_t ctx = {0};
        ray_pool_dispatch_n(&pool, pool_count_fn, &ctx, n);
        TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), n);
        TEST_ASSERT_EQ_I(atomic_load(&ctx.elem_sum), n);
    }

    /* The element form, sized to a single task. */
    {
        pool_count_ctx_t ctx = {0};
        ray_pool_dispatch(&pool, pool_count_fn, &ctx, 1);
        TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), 1);
        TEST_ASSERT_EQ_I(atomic_load(&ctx.elem_sum), 1);
    }

    /* Alternating narrow/wide over the same pool: a wide window must still be
     * fully served after windows that signalled fewer workers than exist. */
    for (int rep = 0; rep < 25; rep++) {
        pool_count_ctx_t narrow = {0};
        ray_pool_dispatch_n(&pool, pool_count_fn, &narrow, 1);
        TEST_ASSERT_EQ_I(atomic_load(&narrow.calls), 1);

        pool_count_ctx_t wide = {0};
        ray_pool_dispatch_n(&pool, pool_count_fn, &wide, 32);
        TEST_ASSERT_EQ_I(atomic_load(&wide.calls), 32);
        TEST_ASSERT_EQ_I(atomic_load(&wide.elem_sum), 32);
    }

    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

static test_result_t test_dispatch_n_small(void) {
    ray_heap_init();

    ray_pool_t pool;
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 2), RAY_OK);

    pool_count_ctx_t ctx = {0};
    uint32_t n = 16;
    ray_pool_dispatch_n(&pool, pool_count_fn, &ctx, n);

    /* Each task is [i, i+1) → exactly n calls, each processing 1 element */
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), n);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.elem_sum), n);

    /* Reuse pool: second dispatch_n */
    pool_count_ctx_t ctx2 = {0};
    ray_pool_dispatch_n(&pool, pool_count_fn, &ctx2, 4);
    TEST_ASSERT_EQ_I(atomic_load(&ctx2.calls), 4);
    TEST_ASSERT_EQ_I(atomic_load(&ctx2.elem_sum), 4);

    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: ray_pool_dispatch_n with n_tasks > task_cap forces ring growth.
 * Initial task_cap = 1024; 2000 tasks → grow to 2048.
 * -------------------------------------------------------------------------- */

static test_result_t test_dispatch_n_ring_growth(void) {
    ray_heap_init();

    ray_pool_t pool;
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 2), RAY_OK);

    /* Sanity: initial cap is 1024 */
    TEST_ASSERT_EQ_U(pool.task_cap, 1024u);

    pool_count_ctx_t ctx = {0};
    uint32_t n = 2000;  /* > 1024 → ring must grow */
    ray_pool_dispatch_n(&pool, pool_count_fn, &ctx, n);

    /* Capacity should have at least doubled (next power of 2 >= 2000) */
    TEST_ASSERT_TRUE(pool.task_cap >= 2048);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), n);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.elem_sum), n);

    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: ray_pool_dispatch with total_elems large enough to require ring
 * growth.  TASK_GRAIN = 8192, initial cap = 1024 → need > 1024 * 8192
 * elements (~8.4M) for n_tasks > task_cap.
 * -------------------------------------------------------------------------- */

static test_result_t test_dispatch_ring_growth(void) {
    ray_heap_init();

    ray_pool_t pool;
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 2), RAY_OK);
    TEST_ASSERT_EQ_U(pool.task_cap, 1024u);

    pool_count_ctx_t ctx = {0};
    /* 1100 tasks worth of elements: 1100 * 8192 = 9,011,200 */
    int64_t n = 1100LL * 8192LL;
    ray_pool_dispatch(&pool, pool_count_fn, &ctx, n);

    /* Cap should have grown */
    TEST_ASSERT_TRUE(pool.task_cap >= 2048);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), 1100);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.elem_sum), n);

    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

/* A graph executed from a task (a per-row expression on a worker) is at
 * depth 0 of ray_execute's per-thread nesting, yet inside the query: it
 * must not reset the pool's cancel flag, which only the outermost call,
 * with no dispatch in flight, may do.  The cancel lands in the task, right
 * before the graph runs; the flag must still be set when the task is done
 * and when the dispatch returns. */
typedef struct { ray_graph_t* g; ray_op_t* op; int flag_after; } exec_in_task_ctx_t;
static void exec_in_task_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)start; (void)end;
    exec_in_task_ctx_t* c = raw;
    ray_cancel();
    ray_t* r = ray_execute(c->g, c->op);
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    c->flag_after = (int)atomic_load_explicit(&ray_pool_get()->cancelled, memory_order_relaxed);
}

static test_result_t test_exec_in_task_keeps_cancel(void) {
    ray_heap_init();
    (void)ray_sym_init();
    ray_pool_t* pool = ray_pool_get();
    int64_t n = 1000;
    ray_t* vec = ray_vec_new(RAY_I64, n);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vec));
    vec->len = n;
    for (int64_t i = 0; i < n; i++) ((int64_t*)ray_data(vec))[i] = i;
    ray_t* tbl = ray_table_new(1);
    tbl = ray_table_add_col(tbl, ray_sym_intern("val", 3), vec);
    ray_graph_t* g = ray_graph_new(tbl);
    ray_op_t* op = ray_sum(g, ray_scan(g, "val"));
    exec_in_task_ctx_t c = { .g = g, .op = op, .flag_after = -1 };
    ray_cancel_reset();
    ray_pool_dispatch_n(pool, exec_in_task_fn, &c, 1);
    int flag_end = (int)atomic_load_explicit(&pool->cancelled, memory_order_relaxed);
    ray_cancel_reset();
    ray_graph_free(g);
    ray_release(tbl);
    ray_release(vec);
    ray_sym_destroy();
    ray_heap_destroy();
    TEST_ASSERT_FMT(c.flag_after == 1, "cancel flag after a graph run in a task: %d", c.flag_after);
    TEST_ASSERT_EQ_I(flag_end, 1);
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: cancel-mid-dispatch path on dispatch_n.
 *
 * Set pool->cancelled before dispatching; every task should be skipped.
 * Hits the RAY_UNLIKELY cancelled-skip branch on both worker + main threads
 * (lines 71-76 and 287-291 in pool.c).
 * -------------------------------------------------------------------------- */

static test_result_t test_dispatch_n_cancelled(void) {
    ray_heap_init();

    ray_pool_t pool;
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 2), RAY_OK);

    pool_count_ctx_t ctx = {0};
    /* Pre-set cancelled so every task hits the RAY_UNLIKELY skip branch */
    atomic_store_explicit(&pool.cancelled, 1, memory_order_release);

    uint32_t n = 64;
    ray_pool_dispatch_n(&pool, pool_count_fn, &ctx, n);

    /* All tasks should have been skipped — pool drained to 0 pending,
     * but fn must NOT have been called. */
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), 0);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.elem_sum), 0);

    /* Reset and verify a normal dispatch works again */
    atomic_store_explicit(&pool.cancelled, 0, memory_order_release);
    pool_count_ctx_t ctx2 = {0};
    ray_pool_dispatch_n(&pool, pool_count_fn, &ctx2, 8);
    TEST_ASSERT_EQ_I(atomic_load(&ctx2.calls), 8);

    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: cancel-mid-dispatch on ray_pool_dispatch (range-partitioned variant).
 * Mirrors test_dispatch_n_cancelled but for the dispatch() entry point.
 * -------------------------------------------------------------------------- */

static test_result_t test_dispatch_cancelled(void) {
    ray_heap_init();

    ray_pool_t pool;
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 2), RAY_OK);

    pool_count_ctx_t ctx = {0};
    atomic_store_explicit(&pool.cancelled, 1, memory_order_release);

    /* Use enough elements to produce multiple tasks across workers */
    int64_t n = 8192LL * 4;  /* 4 tasks */
    ray_pool_dispatch(&pool, pool_count_fn, &ctx, n);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), 0);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.elem_sum), 0);

    /* Clear and verify normal dispatch still works */
    atomic_store_explicit(&pool.cancelled, 0, memory_order_release);
    pool_count_ctx_t ctx2 = {0};
    ray_pool_dispatch(&pool, pool_count_fn, &ctx2, n);
    TEST_ASSERT_EQ_I(atomic_load(&ctx2.calls), 4);
    TEST_ASSERT_EQ_I(atomic_load(&ctx2.elem_sum), n);

    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: pool with zero workers — main thread executes all tasks alone.
 * Exercises the n_workers==0 branch in ray_pool_create (no thread spawn,
 * no semaphore signals) and validates dispatch correctness without workers.
 * -------------------------------------------------------------------------- */

static test_result_t test_pool_zero_workers(void) {
    ray_heap_init();

    ray_pool_t pool;
    /* Explicitly pass 1 here — passing 0 triggers auto-detect (nproc-1).
     * To force "main only", we manually create with 0 by skipping the
     * thread alloc path: but ray_pool_create's contract uses 0 = autodetect.
     * Use create with n_workers=1 for now and separately drive the
     * "main does work" code path via cancel. */
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 1), RAY_OK);
    TEST_ASSERT_EQ_U(pool.n_workers, 1u);

    pool_count_ctx_t ctx = {0};
    ray_pool_dispatch(&pool, pool_count_fn, &ctx, 8192LL * 3);  /* 3 tasks */
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), 3);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.elem_sum), 8192LL * 3);

    /* No per-id participation assert, for the reason workers_participate
     * gives: which claimant wins is pure scheduling.  With one worker and
     * three tasks the worker can drain all three before main enters its
     * claim loop, leaving bit 0 unset — observed on macOS CI.  Completion
     * is asserted exactly above; some bit is necessarily set once
     * calls == 3. */
    TEST_ASSERT_TRUE(atomic_load(&ctx.saw_worker) != 0);

    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: ray_pool_total_workers() macro
 * -------------------------------------------------------------------------- */

static test_result_t test_pool_total_workers(void) {
    ray_heap_init();

    ray_pool_t pool;
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 3), RAY_OK);
    TEST_ASSERT_EQ_U(ray_pool_total_workers(&pool), 4u);  /* 3 + main = 4 */
    ray_pool_free(&pool);

    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 1), RAY_OK);
    TEST_ASSERT_EQ_U(ray_pool_total_workers(&pool), 2u);
    ray_pool_free(&pool);

    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: total-worker initialization used by the CLI.
 *
 * The pool API normally accepts a background-worker count and reserves worker
 * 0 for the calling thread. The CLI's -c contract is different: it counts all
 * participants. In particular, total=1 must create an exact zero-background
 * pool rather than taking ray_pool_init(0)'s auto-size path.
 * -------------------------------------------------------------------------- */

static test_result_t test_pool_init_total(void) {
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(1), RAY_OK);
    ray_pool_t* pool = ray_pool_get();
    TEST_ASSERT_NOT_NULL(pool);
    TEST_ASSERT_EQ_U(pool->n_workers, 0u);
    TEST_ASSERT_EQ_U(ray_pool_total_workers(pool), 1u);

    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    pool = ray_pool_get();
    TEST_ASSERT_NOT_NULL(pool);
    TEST_ASSERT_EQ_U(pool->n_workers, 3u);
    TEST_ASSERT_EQ_U(ray_pool_total_workers(pool), 4u);

    /* Restore the lazy/default configuration for later tests. */
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init(0), RAY_OK);
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: a new pool's workers read nothing from the environment as they start.
 *
 * The pool is handed out before its workers are up.  A worker reading the
 * environment then (a heap's start reads its spill directory and slab
 * budget) could race a caller's setenv — glibc may free the environment
 * array under a getenv.  So each worker's heap starts from what the creator
 * read: a setenv right after the pool is made reaches no worker, pool after
 * pool, fresh heaps and adopted ones alike.
 * -------------------------------------------------------------------------- */

static test_result_t test_pool_workers_started(void) {
#if defined(__linux__) || defined(__APPLE__)
    int wrong = 0, missing = 0;
    for (int round = 0; round < 20; round++) {
        ray_pool_destroy();
        setenv("RAY_HEAP_SWAP", "/tmp/rf_pool_env_a", 1);
        ray_err_t err = ray_pool_init_total(8);
        setenv("RAY_HEAP_SWAP", "/tmp/rf_pool_env_b", 1);
        TEST_ASSERT_EQ_I(err, RAY_OK);
        ray_pool_t* pool = ray_pool_get();
        TEST_ASSERT_NOT_NULL(pool);
        int64_t until = ray_profile_now_ns() + (int64_t)30 * 1000000000;
        for (uint32_t i = 0; i < pool->n_workers; i++) {
            ray_heap_t* h;
            while (!(h = atomic_load_explicit(&pool->worker_heaps[i], memory_order_acquire))
                   && ray_profile_now_ns() < until)
                RAY_CPU_RELAX();
            if (!h) missing++;
            else if (strcmp(h->swap_path, "/tmp/rf_pool_env_a/") != 0) wrong++;
        }
    }
    unsetenv("RAY_HEAP_SWAP");
    TEST_ASSERT_EQ_I(missing, 0);
    TEST_ASSERT_EQ_I(wrong, 0);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init(0), RAY_OK);
#endif
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: an abandoned heap a new pool's worker takes is readied before the
 * pool is handed out.
 *
 * A pool's workers start after it is returned, and a worker adopting an
 * abandoned heap walks that heap's blocks (their counts and orders).  The
 * heaps an earlier pool's workers left hold blocks the caller still owns:
 * here 32768 small vectors allocated on the workers, released by the caller
 * right after the new pool is made, for longer than a worker takes to
 * start.  Were the walk on the worker it would overlap those releases
 * (ThreadSanitizer reports it); the creator does it first.
 *
 * The calling thread takes tasks of a dispatch too (as worker 0), and may
 * legally run all 64 before a starved worker wakes, leaving no block on a
 * worker's heap.  So its tasks wait until a worker has entered one (or a
 * single deadline, 30 s after the dispatch starts, passes): some task then
 * runs on a worker; the caller may still run others after it.
 * -------------------------------------------------------------------------- */

#include <sched.h>   /* sched_yield: the caller's task waiting for a worker */

#define POOL_ADOPT_PER 512
typedef struct {
    ray_t* v[64][POOL_ADOPT_PER];
    uint32_t owner[64];
    _Atomic(int) worker_in;    /* a worker (id > 0) has entered a task */
    int64_t until;             /* the caller's wait ends here, for all its tasks */
} pool_adopt_ctx_t;
static void pool_adopt_alloc_fn(void* raw, uint32_t worker_id, int64_t start, int64_t end) {
    pool_adopt_ctx_t* c = raw;
    if (worker_id != 0) {
        atomic_store_explicit(&c->worker_in, 1, memory_order_release);
    } else {
        while (!atomic_load_explicit(&c->worker_in, memory_order_acquire)
               && ray_profile_now_ns() < c->until)
            sched_yield();
    }
    for (int64_t i = start; i < end && i < 64; i++) {
        for (int k = 0; k < POOL_ADOPT_PER; k++) c->v[i][k] = ray_vec_new(RAY_I64, 16);
        c->owner[i] = worker_id;
    }
}

static test_result_t test_pool_start_adopts_before_handout(void) {
    ray_heap_init();
    uint32_t prev = ray_pool_live() ? ray_pool_size() : 0;
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(5), RAY_OK);
    TEST_ASSERT_TRUE(ray_test_pool_settle(ray_pool_get()));
    static pool_adopt_ctx_t c;
    memset(&c, 0, sizeof c);
    c.until = ray_profile_now_ns() + (int64_t)30 * 1000000000;
    ray_pool_dispatch_n(ray_pool_get(), pool_adopt_alloc_fn, &c, 64);
    int on_workers = 0, made = 0;
    for (int i = 0; i < 64; i++) {
        for (int k = 0; k < POOL_ADOPT_PER; k++) made += c.v[i][k] && !RAY_IS_ERR(c.v[i][k]);
        on_workers += c.owner[i] != 0;
    }
    ray_pool_destroy();                       /* the workers' heaps go idle, blocks live */
    ray_err_t err = ray_pool_init_total(5);   /* its workers take those heaps */
    for (int i = 0; i < 64; i++)              /* released while they start */
        for (int k = 0; k < POOL_ADOPT_PER; k++)
            if (c.v[i][k] && !RAY_IS_ERR(c.v[i][k])) ray_release(c.v[i][k]);
    bool up = err == RAY_OK && ray_test_pool_settle(ray_pool_get());
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(prev ? ray_pool_init_total(prev) : ray_pool_init(0), RAY_OK);
    TEST_ASSERT_EQ_I(err, RAY_OK);
    TEST_ASSERT_EQ_I(made, 64 * POOL_ADOPT_PER);
    TEST_ASSERT(on_workers > 0, "some vectors were allocated on workers");
    TEST_ASSERT_TRUE(up);
    PASS();
}

#if defined(__linux__)
#include <sys/resource.h>
#include <sys/wait.h>
/* Skeptic probe (round 3): a pool whose worker threads cannot be created
 * (RLIMIT_NPROC below the user's thread count, in a child) fails to come
 * up and returns — the creator's wait for the workers' start is not
 * reached for threads that never ran — and a pool of one thread still
 * comes up after it.  The child is a fresh process (it used to be a forked
 * copy of this multi-threaded one, which ThreadSanitizer refuses to start
 * threads in). */
/* Child (test_child_spawn): RLIMIT_NPROC at 1, then a pool of 16 workers,
 * and one of 1; 0 when both came back, 12 when the limit was not enforced. */
int pool_child_spawn_fails(int argc, char** argv) {
    (void)argc; (void)argv;
    ray_heap_init();
    struct rlimit rl;
    if (getrlimit(RLIMIT_NPROC, &rl) != 0) return 10;
    rl.rlim_cur = 1;
    if (setrlimit(RLIMIT_NPROC, &rl) != 0) return 11;
    ray_pool_t pool;
    ray_err_t e = ray_pool_create(&pool, 16);
    if (e == RAY_OK) { ray_pool_free(&pool); return 12; }   /* not limited (root?) */
    ray_pool_t one;
    if (ray_pool_create(&one, 1) != RAY_OK) return 0;        /* still refused: fine */
    ray_pool_free(&one);
    return 0;
}

static test_result_t test_pool_sk_spawn_fails(void) {
    /* A child process of its own (test_child_spawn): the limit dies with it. */
    int rc = test_child_run("pool/spawn_fails", NULL);
    if (rc == 12) SKIP("RLIMIT_NPROC not enforced here");
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}
#endif
#if !defined(_WIN32) && !defined(__linux__)
int pool_child_spawn_fails(int argc, char** argv) { (void)argc; (void)argv; return 125; }
#endif

/* --------------------------------------------------------------------------
 * Test: a collection right after a pool is made, before its workers are up,
 * under the freed-block detector (RAY_DFD=1, debug builds).
 *
 * The pool is handed out before its workers start, and a worker starting on
 * a fresh heap used to register it before its freelists were set up, while
 * the detector's freelist walk at GC entry visited every registered heap:
 * a collection in that window read a zeroed freelist head and reported a
 * NULL link.  A heap is registered once initialised now, and the walk keeps
 * to the heaps the collection works on: this thread's, and the workers'
 * once they are published.
 * -------------------------------------------------------------------------- */

#if !defined(_WIN32)
/* Child (test_child_spawn, RAY_DFD=1): rounds of a global pool whose workers
 * start on fresh heaps (the heaps the last round's workers left go to a pool
 * held to the end), collected again and again from the moment it is made
 * until every worker has published its heap.  0 when nothing was reported
 * (a report aborts), 25 when a worker's thread was not made. */
int pool_child_early_gc(int argc, char** argv) {
    (void)argc; (void)argv;
    if (!getenv("RAY_DFD")) return 20;
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    if (!rt) return 21;
    enum { ROUNDS = 48, W = 8 };
    static ray_pool_t held[ROUNDS];
    int made = 0, rc = 0;
    for (int r = 0; r < ROUNDS && rc == 0; r++) {
        ray_pool_destroy();
        if (ray_pool_create(&held[made], W) != RAY_OK) { rc = 22; break; }
        made++;
        if (ray_pool_init_total(W + 1) != RAY_OK) { rc = 23; break; }
        ray_pool_t* p = ray_pool_get();
        /* Until every worker's heap is published (n_up).  A worker whose
         * thread was not made never publishes; which ones those are is the
         * pool's own (worker_ctx_t), so the wait ends 30 s after every spawn
         * has settled (`spawned`) and the parent skips. */
        int64_t settled_at = 0;
        while (atomic_load_explicit(&p->n_up, memory_order_acquire) < p->n_workers) {
            ray_heap_gc();
            if (!settled_at) {
                if (atomic_load_explicit(&p->spawned, memory_order_acquire) == p->n_workers)
                    settled_at = ray_profile_now_ns();
            } else if (ray_profile_now_ns() - settled_at > (int64_t)30 * 1000000000) {
                rc = 25;
                break;
            }
        }
        ray_heap_gc();
    }
    ray_pool_destroy();
    for (int i = 0; i < made; i++) ray_pool_free(&held[i]);
    ray_runtime_destroy(rt);
    return rc;
}
#endif

static test_result_t test_pool_early_gc(void) {
#if defined(_WIN32) || !defined(DEBUG)
    SKIP("the detector is in POSIX debug builds");
#else
    setenv("RAY_DFD", "1", 1);
    int rc = test_child_run("pool/early_gc", NULL);
    unsetenv("RAY_DFD");
    if (rc == 25) SKIP("a pool worker's thread was not made");
    TEST_ASSERT_FMT(rc == 0, "early collection: child status %d (134: the detector aborted)", rc);
    PASS();
#endif
}

/* --------------------------------------------------------------------------
 * Test: ray_pool_free(NULL) is a no-op (covers the early-return guard).
 * -------------------------------------------------------------------------- */

static test_result_t test_pool_free_null(void) {
    ray_pool_free(NULL);  /* must not crash */
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: ray_pool_init() when global pool already initialized is a no-op.
 *
 * The global pool is auto-initialized by the first parallel test above
 * (state == 2).  Calling ray_pool_init() again should observe the CAS
 * failure path and return RAY_OK without altering n_workers.
 * -------------------------------------------------------------------------- */

static test_result_t test_pool_init_idempotent(void) {
    /* First call: pool may already be initialized (state==2) from earlier
     * tests using ray_pool_get() via ray_execute(). */
    ray_pool_t* p_before = ray_pool_get();
    TEST_ASSERT_NOT_NULL(p_before);
    uint32_t n_before = p_before->n_workers;

    /* Re-init request should be silently ignored (state already 2) */
    ray_err_t err = ray_pool_init(99);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    ray_pool_t* p_after = ray_pool_get();
    TEST_ASSERT_EQ_PTR(p_before, p_after);
    TEST_ASSERT_EQ_U(p_after->n_workers, n_before);

    PASS();
}

/* --------------------------------------------------------------------------
 * Test: full ray_pool_destroy → ray_pool_init → ray_pool_get round-trip.
 *
 * Exercises the destroy CAS (state 2→3→0), the init CAS-acquired branch
 * (state 0→1→2 with successful create), and post-init pool_get (state 2
 * fast path).  After this, the global pool is left re-initialized for
 * subsequent tests that depend on ray_pool_get() returning non-NULL.
 * -------------------------------------------------------------------------- */

static test_result_t test_pool_destroy_and_reinit(void) {
    /* Make sure the pool is initialized first (state==2). */
    ray_pool_t* p1 = ray_pool_get();
    TEST_ASSERT_NOT_NULL(p1);

    /* Destroy: state 2 → 3 → 0 */
    ray_pool_destroy();

    /* Second destroy is a no-op (CAS fails because state==0) */
    ray_pool_destroy();

    /* ray_pool_get() after destroy should re-initialize: state 0 → 1 → 2 */
    ray_pool_t* p2 = ray_pool_get();
    TEST_ASSERT_NOT_NULL(p2);
    /* Pool struct is the same global, but contents reset */
    TEST_ASSERT_EQ_PTR(p1, p2);

    /* Destroy and use ray_pool_init() instead to re-initialize */
    ray_pool_destroy();
    ray_err_t err = ray_pool_init(2);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    ray_pool_t* p3 = ray_pool_get();
    TEST_ASSERT_NOT_NULL(p3);
    TEST_ASSERT_EQ_U(p3->n_workers, 2u);

    /* Restore the pool to a stable state for subsequent tests: rebuild
     * with default worker count.  ray_pool_init() is idempotent on
     * state==2 — safe to call repeatedly. */
    ray_pool_destroy();
    err = ray_pool_init(0);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    PASS();
}

/* --------------------------------------------------------------------------
 * Test: ray_cancel() pokes pool->cancelled and a subsequent dispatch
 * observes it.  Calling ray_cancel() routes through ray_pool_get(), so
 * this also exercises the state==2 fast path of pool_get.
 * -------------------------------------------------------------------------- */

static test_result_t test_ray_cancel_global(void) {
    ray_pool_t* pool = ray_pool_get();
    TEST_ASSERT_NOT_NULL(pool);

    /* Reset cancel state defensively (other tests may have left it dirty,
     * though ray_execute clears it on entry). */
    atomic_store_explicit(&pool->cancelled, 0, memory_order_release);

    ray_cancel();
    TEST_ASSERT_EQ_I(atomic_load_explicit(&pool->cancelled, memory_order_acquire), 1);

    /* Reset before exiting so we don't poison the global pool for later
     * tests. */
    atomic_store_explicit(&pool->cancelled, 0, memory_order_release);
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: dispatch with workers that participate (force workers to claim
 * tasks by adding a small spin in the callback).  Drives line 73-76
 * (worker cancelled-skip path) by setting cancelled mid-flight on a large
 * task batch — workers will observe it on at least some iterations.
 * -------------------------------------------------------------------------- */

static void pool_count_with_spin_fn(void* ctx, uint32_t worker_id,
                                    int64_t start, int64_t end) {
    (void)worker_id;
    pool_count_ctx_t* c = (pool_count_ctx_t*)ctx;
    /* Light spin to give workers time to claim tasks before main drains.
     * 1k busy iterations per task ≈ a few microseconds — enough to ensure
     * workers wake from sem_wait and start consuming. */
    volatile int sink = 0;
    for (int i = 0; i < 1000; i++) sink += i;
    (void)sink;
    atomic_fetch_add_explicit(&c->calls, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&c->elem_sum, end - start, memory_order_relaxed);
    if (worker_id < 32) {
        atomic_fetch_or_explicit(&c->saw_worker, 1u << worker_id,
                                 memory_order_relaxed);
    }
}

static test_result_t test_dispatch_workers_participate(void) {
    ray_heap_init();

    ray_pool_t pool;
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 3), RAY_OK);

    pool_count_ctx_t ctx = {0};
    /* Many tasks so workers + main race to claim them */
    uint32_t n = 256;
    ray_pool_dispatch_n(&pool, pool_count_with_spin_fn, &ctx, n);

    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), n);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.elem_sum), n);
    /* No per-id participation assert: WHICH claimants win is pure
     * scheduling.  Workers 1+ may never wake on a loaded runner — and
     * the inverse race is just as real: on a fast box the workers can
     * drain all 256 tasks before main enters its claim loop, leaving
     * bit 0 (main) unset — observed on macOS CI.  The test's value is
     * driving the multi-claimant contention paths; completion is
     * asserted above, and some bit is necessarily set once calls == n. */
    TEST_ASSERT_TRUE(atomic_load(&ctx.saw_worker) != 0);

    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: ray_pool_dispatch_n with n_tasks exceeding MAX_RING_CAP (1<<16).
 *
 * The ring grows to MAX_RING_CAP and stops; the tasks past it must still run,
 * in further rounds, each with its absolute index.  Until the rounds were
 * added the pool clamped n_tasks to the ring and silently dropped the rest
 * (a window with more partitions than the ring lost every partition past
 * 65536).
 * -------------------------------------------------------------------------- */
typedef struct {
    _Atomic(int64_t) calls;
    _Atomic(int64_t) start_sum;    /* sum of every task's absolute index */
    _Atomic(int64_t) start_max;
} pool_index_ctx_t;

static void pool_index_fn(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    pool_index_ctx_t* c = (pool_index_ctx_t*)ctx;
    if (end != start + 1) return;   /* a range would break the [i, i+1) contract: leave calls short */
    atomic_fetch_add_explicit(&c->calls, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&c->start_sum, start, memory_order_relaxed);
    int64_t seen = atomic_load_explicit(&c->start_max, memory_order_relaxed);
    while (start > seen && !atomic_compare_exchange_weak_explicit(&c->start_max, &seen, start,
                memory_order_relaxed, memory_order_relaxed)) {}
}

static test_result_t test_dispatch_n_max_ring_cap_clamp(void) {
    ray_heap_init();
    ray_pool_t pool;
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 1), RAY_OK);
    pool_index_ctx_t ctx = {0};
    uint32_t requested = 70000;
    ray_pool_dispatch_n(&pool, pool_index_fn, &ctx, requested);
    /* the ring grows to MAX_RING_CAP exactly ... */
    TEST_ASSERT_EQ_U(pool.task_cap, 65536u);
    /* ... and every requested task still runs, once, with its own index */
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), (int64_t)requested);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.start_max), (int64_t)requested - 1);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.start_sum), (int64_t)requested * (requested - 1) / 2);
    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: ray_pool_dispatch with total_elems large enough that n_tasks would
 * exceed MAX_RING_CAP: the ring stops growing at the ceiling and the tasks
 * past it run in a further round of the SAME grain (a widened grain would
 * move task starts off the TASK_GRAIN boundaries callers index by).
 *
 * total_elems = 70000 * TASK_GRAIN (= 70000 * 8192 = 573M).  We pass a
 * no-op fn so the cost is just the dispatch overhead.
 * -------------------------------------------------------------------------- */

static test_result_t test_dispatch_max_ring_rounds(void) {
    ray_heap_init();

    ray_pool_t pool;
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 1), RAY_OK);

    pool_count_ctx_t ctx = {0};
    /* TASK_GRAIN = 8 * 1024 = 8192.  70000 * 8192 = 573_440_000 elements
     * want 70000 tasks: 65536 in the first round, 4464 in the second. */
    int64_t grain = 8192;
    int64_t total = 70000LL * grain;
    ray_pool_dispatch(&pool, pool_count_fn, &ctx, total);

    /* Ring should grow to MAX_RING_CAP and stop there */
    TEST_ASSERT_EQ_U(pool.task_cap, 65536u);
    /* One call per TASK_GRAIN, none dropped or widened */
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), 70000);
    /* All elements covered */
    TEST_ASSERT_EQ_I(atomic_load(&ctx.elem_sum), total);

    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: a cancelled multi-round dispatch stops at the round boundary.
 *
 * Every ticket of a cancelled window is skipped, so the rounds past the
 * cancel point would be pure publish/wake/skip overhead (over a hundred
 * rounds when the ring is stuck at RAY_POOL_INIT_TASKS).  The round loop
 * checks the flag before each round: with it set at entry no window is
 * published at all, so the ticket high-water mark does not move and fn
 * never runs.  Covers both ray_pool_dispatch and ray_pool_dispatch_n.
 * -------------------------------------------------------------------------- */

static test_result_t test_dispatch_cancelled_skips_rounds(void) {
    ray_heap_init();

    ray_pool_t pool;
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 1), RAY_OK);

    pool_count_ctx_t ctx = {0};
    uint64_t limit0 = atomic_load(&pool.task_limit);
    atomic_store(&pool.cancelled, 1);

    ray_pool_dispatch(&pool, pool_count_fn, &ctx, 70000LL * 8192);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), 0);
    TEST_ASSERT_EQ_U(atomic_load(&pool.task_limit), limit0);

    ray_pool_dispatch_n(&pool, pool_count_fn, &ctx, 70000u);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), 0);
    TEST_ASSERT_EQ_U(atomic_load(&pool.task_limit), limit0);

    /* Cleared again, the same dispatch runs every task once. */
    atomic_store(&pool.cancelled, 0);
    ray_pool_dispatch(&pool, pool_count_fn, &ctx, 70000LL * 8192);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), 70000);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.elem_sum), 70000LL * 8192);

    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: ray_pool_destroy on uninitialized state is a no-op.
 *
 * Already partly covered by test_pool_destroy_and_reinit (calling destroy
 * twice in a row), but this isolates the "state == 0" branch on entry to
 * destroy by destroying first to drop to 0, then calling destroy again
 * without any intervening init/get.
 * -------------------------------------------------------------------------- */

static test_result_t test_destroy_when_uninit(void) {
    /* Make sure we are at state==0 by destroying any existing pool first.
     * If the pool is currently at state==2, this drops it to 0; if it's
     * already 0 (no prior get/init), the CAS fails inside and it's a no-op. */
    ray_pool_destroy();
    /* Now in state==0: this destroy must hit the CAS-fail branch and return
     * without touching the pool. */
    ray_pool_destroy();

    /* Re-init for subsequent tests. */
    ray_err_t err = ray_pool_init(0);
    TEST_ASSERT_EQ_I(err, RAY_OK);
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: ray_pool_dispatch_n with ring growth to a power-of-2 < MAX_RING_CAP.
 *
 * Existing test_dispatch_n_ring_grow uses 2000 → grows to 2048.  This test
 * pushes higher (5000 → grows to 8192) so the growth-loop runs multiple
 * iterations (1024 → 2048 → 4096 → 8192), strengthening coverage of the
 * `while (new_cap < n_tasks && new_cap < MAX_RING_CAP)` loop body.
 * -------------------------------------------------------------------------- */

static test_result_t test_dispatch_n_multi_grow(void) {
    ray_heap_init();

    ray_pool_t pool;
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 2), RAY_OK);
    TEST_ASSERT_EQ_U(pool.task_cap, 1024u);

    pool_count_ctx_t ctx = {0};
    uint32_t n = 5000;
    ray_pool_dispatch_n(&pool, pool_count_fn, &ctx, n);

    /* 1024 → 2048 → 4096 → 8192 (next power of 2 ≥ 5000) */
    TEST_ASSERT_EQ_U(pool.task_cap, 8192u);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), n);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.elem_sum), n);

    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: dispatch with n_tasks exactly equal to task_cap (no growth).
 *
 * Boundary case for the `n_tasks > pool->task_cap` check — when equal,
 * growth is skipped and the existing ring is used as-is.  Picks 1024
 * tasks (= initial cap) using dispatch_n so we don't multiply by grain.
 * -------------------------------------------------------------------------- */

static test_result_t test_dispatch_n_exact_cap(void) {
    ray_heap_init();

    ray_pool_t pool;
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 2), RAY_OK);
    TEST_ASSERT_EQ_U(pool.task_cap, 1024u);

    pool_count_ctx_t ctx = {0};
    ray_pool_dispatch_n(&pool, pool_count_fn, &ctx, 1024);

    /* No growth — task_cap unchanged */
    TEST_ASSERT_EQ_U(pool.task_cap, 1024u);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.calls), 1024);

    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

/* ==========================================================================
 * Claim-protocol tests: every ticket exactly once, under both claiming modes
 *
 * RAY_POOL_STEAL selects, at pool creation, the shared bounded-CAS cursor (0)
 * or per-worker contiguous ranges with tail stealing (1).  The pool has had
 * cross-dispatch claim races before, so each mode is driven through thousands
 * of back-to-back windows of every awkward shape — tiny n, n below / at /
 * above the worker count, n far above it through both entry points, and a
 * dispatch_n wider than the ring (several rounds) — with uneven per-ticket
 * work so that owners and thieves really meet on the words.  A ticket hit
 * twice or never is the failure; a lost ticket would also hang the dispatch,
 * which the harness watchdog reports as a hung test.
 * ========================================================================== */

#if defined(__linux__) || defined(__APPLE__)

/* Create a pool under a given RAY_POOL_STEAL value, restoring the variable
 * afterwards (the switch is read once, at creation). */
static ray_err_t pool_create_mode(ray_pool_t* pool, uint32_t n_workers, bool steal) {
    const char* cur = getenv("RAY_POOL_STEAL");
    char* saved = cur ? strdup(cur) : NULL;
    setenv("RAY_POOL_STEAL", steal ? "1" : "0", 1);
    ray_err_t rc = ray_pool_create(pool, n_workers);
    if (saved) { setenv("RAY_POOL_STEAL", saved, 1); free(saved); }
    else unsetenv("RAY_POOL_STEAL");
    return rc;
}

#define POOL_ONCE_MAX   70000u
#define POOL_ONCE_GRAIN ((int64_t)RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS)   /* = TASK_GRAIN */

static _Atomic(uint32_t) pool_once_hits[POOL_ONCE_MAX];   /* per-ticket hit count */

typedef struct {
    int64_t  grain;              /* elements per ticket: 1 (dispatch_n) or TASK_GRAIN */
    int64_t  total;              /* elements in the window (last ticket may be short) */
    uint32_t n;                  /* tickets in the window */
    uint32_t block;              /* ticket that waits for every other one; UINT32_MAX = none */
    _Atomic(uint32_t) done;      /* tickets finished */
} pool_once_ctx_t;

static void pool_once_fn(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    pool_once_ctx_t* c = (pool_once_ctx_t*)ctx;
    uint32_t t = (uint32_t)(start / c->grain);
    /* Uneven, deterministic per-ticket work (0..16k iterations; 0..1k in
     * the windows past the ring, whose point is the number of tickets, not
     * their length) so claims and steals interleave instead of every
     * ticket finishing at once. */
    volatile uint32_t sink = 0;
    uint32_t spin = ((t * 2654435761u) >> 24) << (c->n > RAY_POOL_MAX_TASKS ? 2 : 6);
    for (uint32_t i = 0; i < spin; i++) sink += i;
    (void)sink;
    /* The blocking ticket finishes last: it waits on observable state (every
     * other ticket done), never on a timer. */
    if (t == c->block)
        while (atomic_load_explicit(&c->done, memory_order_acquire) + 1 < c->n) RAY_CPU_RELAX();
    /* A ticket counts only as its exact range [t*grain, min((t+1)*grain,
     * total)): callers index per-task state by start / TASK_GRAIN (fused
     * WHERE rowsel builders, per-task histograms) and rely on it. */
    int64_t want_end = start + c->grain < c->total ? start + c->grain : c->total;
    if (t < POOL_ONCE_MAX && start % c->grain == 0 && end == want_end)
        atomic_fetch_add_explicit(&pool_once_hits[t], 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&c->done, 1, memory_order_release);
}

static void pool_once_reset(pool_once_ctx_t* c, uint32_t n, int64_t grain, int64_t total) {
    for (uint32_t t = 0; t < n; t++)
        atomic_store_explicit(&pool_once_hits[t], 0, memory_order_relaxed);
    c->grain = grain;
    c->total = total;
    c->n = n;
    atomic_store_explicit(&c->done, 0, memory_order_relaxed);
}

/* First ticket in [0, n) whose hit count is not exactly one, or -1. */
static int64_t pool_once_bad(uint32_t n) {
    for (uint32_t t = 0; t < n; t++)
        if (atomic_load_explicit(&pool_once_hits[t], memory_order_relaxed) != 1) return t;
    return -1;
}

/* One window through the chosen entry point, then the exactly-once check
 * and the cross-dispatch invariant (window fully claimed: cursors equal). */
static test_result_t pool_once_window(ray_pool_t* pool, pool_once_ctx_t* c, uint32_t n,
                                      bool elem_form, uint64_t* tickets) {
    /* element windows end ragged on every third shape (short last ticket) */
    int64_t total = elem_form ? (int64_t)n * POOL_ONCE_GRAIN - (int64_t)(n % 3) * 1000 : n;
    pool_once_reset(c, n, elem_form ? POOL_ONCE_GRAIN : 1, total);
    if (elem_form) ray_pool_dispatch(pool, pool_once_fn, c, total);
    else           ray_pool_dispatch_n(pool, pool_once_fn, c, n);
    *tickets += n;
    TEST_ASSERT_EQ_U(atomic_load(&c->done), n);
    int64_t bad = pool_once_bad(n);
    TEST_ASSERT_FMT(bad < 0, "ticket %lld of %u hit %u times (steal=%u, workers=%u, %s)",
                    (long long)bad, n, bad < 0 ? 0u : atomic_load(&pool_once_hits[bad]),
                    pool->steal, pool->n_workers, elem_form ? "dispatch" : "dispatch_n");
    TEST_ASSERT_EQ_U(atomic_load(&pool->task_claim), atomic_load(&pool->task_limit));
    PASS();
}

#define POOL_ONCE_RUN(pool, c, n, elem, tk) do {                              \
        test_result_t _r = pool_once_window((pool), (c), (n), (elem), (tk)); \
        if (_r.status != TEST_PASS) return _r;                                \
    } while (0)

/* The window battery over one pool: every awkward shape, many times over. */
static test_result_t pool_once_battery(ray_pool_t* pool) {
    uint32_t W = ray_pool_total_workers(pool);
    pool_once_ctx_t c = { .block = UINT32_MAX };
    uint64_t tickets = 0;

    /* thousands of back-to-back tiny windows: the cross-dispatch race bed */
    for (uint32_t i = 0; i < 3000; i++)
        POOL_ONCE_RUN(pool, &c, 1 + i % 3, false, &tickets);

    /* n below, at and just above the worker count, and a few multiples */
    for (uint32_t i = 0; i < 300; i++) {
        if (W > 1) POOL_ONCE_RUN(pool, &c, W - 1, false, &tickets);
        POOL_ONCE_RUN(pool, &c, W, false, &tickets);
        POOL_ONCE_RUN(pool, &c, W + 1, false, &tickets);
        POOL_ONCE_RUN(pool, &c, 2 * W + 1, i & 1, &tickets);
    }

    /* n far above the worker count, both entry points */
    for (uint32_t i = 0; i < 20; i++) {
        POOL_ONCE_RUN(pool, &c, 1000, false, &tickets);
        POOL_ONCE_RUN(pool, &c, 1000, true, &tickets);
    }

    /* more tasks than the ring can ever hold: several rounds through both
     * entry points.  An element dispatch must still hand out whole
     * TASK_GRAIN tickets, never a re-derived wider grain (#792). */
    POOL_ONCE_RUN(pool, &c, POOL_ONCE_MAX, false, &tickets);
    POOL_ONCE_RUN(pool, &c, POOL_ONCE_MAX, true, &tickets);

    /* Accounting: in steal mode every ticket was claimed from an own range
     * or stolen, nothing else; the cursor path never touches the counters. */
    uint64_t own = 0, stolen = 0;
    for (uint32_t w = 0; w < W; w++) { own += pool->slots[w].own; stolen += pool->slots[w].stolen; }
    if (pool->steal) TEST_ASSERT_EQ_U(own + stolen, tickets);
    else             TEST_ASSERT_EQ_U(own + stolen, 0u);
    PASS();
}

static test_result_t pool_once_mode(bool steal) {
    ray_heap_init();
    static const uint32_t workers[] = { 3, 0, 6 };   /* W = 4, 1 (main only), 7 */
    for (size_t i = 0; i < sizeof(workers) / sizeof(workers[0]); i++) {
        ray_pool_t pool;
        TEST_ASSERT_EQ_I(pool_create_mode(&pool, workers[i], steal), RAY_OK);
        TEST_ASSERT_EQ_U(pool.steal, steal ? 1u : 0u);
        test_result_t r = pool_once_battery(&pool);
        ray_pool_free(&pool);
        if (r.status != TEST_PASS) return r;
    }
    ray_heap_destroy();
    PASS();
}

static test_result_t test_claim_once_cursor(void) { return pool_once_mode(false); }
static test_result_t test_claim_once_steal(void)  { return pool_once_mode(true); }

/* --------------------------------------------------------------------------
 * Test: stealing is forced, not left to scheduling luck.
 *
 * Ticket 0 heads main's own range and waits until every other ticket is
 * done.  Main is stuck in it, so the rest of main's share can only run if
 * the workers cut it from the tail — with ranges the window cannot complete
 * otherwise (a hang the watchdog would report).  Should a worker beat main
 * to ticket 0 instead, it did so by stealing it, so `stolen` is positive
 * either way.  The cursor mode runs the same window as a control: there the
 * remaining tickets are simply claimed from the shared cursor.
 * -------------------------------------------------------------------------- */
static test_result_t pool_steal_forced_mode(bool steal) {
    ray_heap_init();
    ray_pool_t pool;
    TEST_ASSERT_EQ_I(pool_create_mode(&pool, 3, steal), RAY_OK);

    pool_once_ctx_t c = { .block = 0 };
    uint64_t tickets = 0;
    for (int rep = 0; rep < 8; rep++)
        POOL_ONCE_RUN(&pool, &c, 4000, rep & 1, &tickets);

    uint64_t own = 0, stolen = 0, steals = 0;
    for (uint32_t w = 0; w < ray_pool_total_workers(&pool); w++) {
        own += pool.slots[w].own; stolen += pool.slots[w].stolen; steals += pool.slots[w].steals;
    }
    if (steal) {
        TEST_ASSERT_EQ_U(own + stolen, tickets);
        TEST_ASSERT_FMT(stolen > 0 && steals > 0, "no steal in %llu windows", (unsigned long long)8);
    } else {
        TEST_ASSERT_EQ_U(own + stolen + steals, 0u);
    }

    ray_pool_free(&pool);
    ray_heap_destroy();
    PASS();
}

static test_result_t test_steal_forced(void)        { return pool_steal_forced_mode(true); }
static test_result_t test_steal_forced_cursor(void) { return pool_steal_forced_mode(false); }

/* --------------------------------------------------------------------------
 * Diagnostic (opt-in): where a pooled call waits, apart from its work (#3322)
 *
 * On macOS CI the typed 500k fill of wide_atomic_results.rfl took 10.18-10.24
 * ms in all six samples of two runs.  One hypothesis: the dispatcher's drain
 * spin (pool_main_run_steal / pool_run_window) calls sched_yield, which on
 * Darwin defaults to swtch_pri(0) and may depress the caller for one
 * scheduler quantum (~10 ms) when another thread is runnable.
 * This test measures; it asserts only that the work it times was done.
 * It runs only with RAY_POOL_WAIT_DIAG=<file> and appends its report to that file (not to the
 * runner's output, where it would split the result line):
 *
 *   RAY_POOL_WAIT_DIAG=$TMPDIR/wd.txt ./rayforce.test.fast -f pool/wait_diag
 *
 * (under the suite's parallel load as well, -j N with other tests).  It is
 * meant for native macOS under that load: Linux sched_yield does not
 * depress the caller, so a Linux run shows the controls, not the symptom.
 *
 * sched_yield below is defined in the test binary, so the library's calls,
 * linked statically into it, bind here (Linux and macOS alike), for every
 * test of the binary.  It follows Darwin's startup yield policy or uses the
 * plain syscall on Linux. Only the arming thread counts and times calls.
 *
 * Windows of W tickets, one per participant, each a clock spin (no yield):
 *   waits   - main's ticket is short and the helpers' are 300 us longer, so
 *             main enters the drain spin for about that long;
 *   last    - the matched control: the same work, the long ticket on main,
 *             so main finishes last and hardly spins;
 *   untimed - `waits` with the counter disarmed (no clock reads in the
 *             yield): whether the instrumentation shifts the baseline.
 * Arms alternate window by window, so they share the machine's load.  Per
 * window: lag = dispatcher return - end of the last ticket (the dispatcher's
 * own delay; the tickets' work is not in it), work = longest ticket.
 *
 * Then the fill itself on the runtime's pool: (fill 0 BIG) pooled, the same
 * fill on a pool of 1 (serial: kernel + allocation, no dispatch), and the
 * boxed fill the .rfl compares against.  A pooled fill near 10 ms with as
 * much time inside main's yields, against a serial fill well under 1 ms,
 * puts the delay in the dispatcher's yield; no yields with the same 10 ms
 * puts it in the work, the allocator or the timer.
 * Limits: the ticket end is read before the pool's pending-- (a few ns early);
 * a yield's time includes whatever the OS ran meanwhile, not only a depress;
 * the clock is CLOCK_MONOTONIC, its resolution is in the report.
 * -------------------------------------------------------------------------- */
#include <pthread.h>
#if defined(__APPLE__)
#include <mach/mach_traps.h>
#include <mach/thread_switch.h>

/* Like libpthread, sample the environment at startup, not in the hot path
 * (or after a test has changed the environment). */
static bool wd_yield_to_zero = true;
__attribute__((constructor)) static void wd_init_yield_mode(void) {
    const char* v = getenv("PTHREAD_YIELD_TO_ZERO");
    wd_yield_to_zero = !v || v[0] == '1';
}

static const char* wd_yield_mode(void) {
    return wd_yield_to_zero ? "swtch_pri(0) (priority drop)"
                            : "thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0) (no priority drop)";
}
#else
#include <sys/syscall.h>       /* SYS_sched_yield: what glibc's sched_yield is */
static const char* wd_yield_mode(void) { return "SYS_sched_yield"; }
#endif

/* No shared owner to race with a worker still in a previous window. */
static _Thread_local bool wd_armed;
static _Thread_local int64_t wd_yields, wd_yield_ns, wd_yield_max_ns;

int sched_yield(void) {
    bool mine = wd_armed;
    int64_t t0 = mine ? ray_profile_now_ns() : 0;
#if defined(__APPLE__)
    if (wd_yield_to_zero) (void)swtch_pri(0);
    else (void)thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
#else
    (void)syscall(SYS_sched_yield);
#endif
    if (mine) {
        int64_t dt = ray_profile_now_ns() - t0;
        wd_yields++;
        wd_yield_ns += dt;
        if (dt > wd_yield_max_ns) wd_yield_max_ns = dt;
    }
    return 0;
}

/* Arm for the calling thread, counters zeroed. */
static void wd_arm(bool on) {
    if (on) wd_yields = wd_yield_ns = wd_yield_max_ns = 0;
    wd_armed = on;
}

typedef struct {
    pthread_t        main;
    bool             long_on_main;
    int64_t          work_ns, extra_ns;
    _Atomic(int64_t) last_end, longest, calls;
} wd_ctx_t;

static void wd_task(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id; (void)start; (void)end;
    wd_ctx_t* c = (wd_ctx_t*)ctx;
    bool on_main = pthread_equal(pthread_self(), c->main);
    int64_t t0 = ray_profile_now_ns();
    int64_t dur = c->work_ns + (on_main == c->long_on_main ? c->extra_ns : 0);
    int64_t t;
    while ((t = ray_profile_now_ns()) - t0 < dur) RAY_CPU_RELAX();
    int64_t seen = atomic_load_explicit(&c->last_end, memory_order_relaxed);
    while (t > seen && !atomic_compare_exchange_weak(&c->last_end, &seen, t)) {}
    seen = atomic_load_explicit(&c->longest, memory_order_relaxed);
    while (t - t0 > seen && !atomic_compare_exchange_weak(&c->longest, &seen, t - t0)) {}
    atomic_fetch_add_explicit(&c->calls, 1, memory_order_relaxed);
}

#define WD_WINDOWS 60
typedef struct {
    int64_t lag[WD_WINDOWS], work[WD_WINDOWS];
    int64_t yields, yield_ns, yield_max_ns;
    int     yielded;                /* windows with at least one main yield */
    int     slow, slow_yielded;     /* windows with lag > 5 ms; of those, with a yield */
} wd_arm_t;

static int wd_cmp(const void* a, const void* b) {
    int64_t x = *(const int64_t*)a, y = *(const int64_t*)b;
    return (x > y) - (x < y);
}
static int64_t wd_pct(int64_t* v, int n, int pct) {
    qsort(v, (size_t)n, sizeof *v, wd_cmp);
    return v[(n - 1) * pct / 100];
}

static void wd_report_arm(FILE* f, const char* name, wd_arm_t* a, bool counted) {
    int64_t lag50 = wd_pct(a->lag, WD_WINDOWS, 50), lag_max = wd_pct(a->lag, WD_WINDOWS, 100);
    int64_t work50 = wd_pct(a->work, WD_WINDOWS, 50);
    fprintf(f, "  %-8s lag ms p50 %.3f max %.3f | work ms p50 %.3f | windows lag>5ms %d",
            name, lag50 / 1e6, lag_max / 1e6, work50 / 1e6, a->slow);
    if (counted)
        fprintf(f, " (with a main yield %d) | windows with main yields %d/%d"
                   " | main yields %lld, in them %.3f ms, longest %.3f ms",
                a->slow_yielded, a->yielded, WD_WINDOWS, (long long)a->yields,
                a->yield_ns / 1e6, a->yield_max_ns / 1e6);
    fprintf(f, "\n");
}

/* Time `form` n times (ms), main's yields counted. */
static bool wd_time_form(const char* form, int n, double* ms, int64_t* yields,
                         int64_t* yield_ns, int64_t* yield_max_ns, int8_t* type, int64_t* len) {
    *yields = *yield_ns = *yield_max_ns = 0;
    for (int i = 0; i < n; i++) {
        wd_arm(true);
        int64_t t0 = ray_profile_now_ns();
        ray_t* r = ray_eval_str(form);
        int64_t t1 = ray_profile_now_ns();
        wd_arm(false);
        ms[i] = (t1 - t0) / 1e6;
        *yields += wd_yields;
        *yield_ns += wd_yield_ns;
        if (wd_yield_max_ns > *yield_max_ns) *yield_max_ns = wd_yield_max_ns;
        bool ok = r && !RAY_IS_ERR(r);
        if (ok) { *type = r->type; *len = r->len; }
        if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
        if (!ok) return false;
    }
    return true;
}

static void wd_report_form(FILE* f, const char* name, const double* ms, int n,
                           int64_t yields, int64_t yield_ns, int64_t yield_max_ns) {
    fprintf(f, "  %-14s ms [", name);
    for (int i = 0; i < n; i++) fprintf(f, "%s%.3f", i ? " " : "", ms[i]);
    fprintf(f, "] | main yields %lld, in them %.3f ms, longest %.3f ms\n",
            (long long)yields, yield_ns / 1e6, yield_max_ns / 1e6);
}

static test_result_t test_pool_wait_diag(void) {
    const char* out = getenv("RAY_POOL_WAIT_DIAG");
    if (!out || !*out) SKIP("set RAY_POOL_WAIT_DIAG=<file> to run this diagnostic");
    FILE* f = fopen(out, "a");
    if (!f) FAIL("RAY_POOL_WAIT_DIAG: cannot open the report file");

    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    if (!rt) {
        fclose(f);
        FAIL("could not create the runtime");
    }
    test_result_t res = { TEST_PASS, NULL };
    static char msg[160];

    /* Clock resolution: smallest nonzero step of the clock the report uses. */
    int64_t res_ns = INT64_MAX;
    for (int i = 0; i < 1000; i++) {
        int64_t a = ray_profile_now_ns(), b;
        while ((b = ray_profile_now_ns()) == a) {}
        if (b - a < res_ns) res_ns = b - a;
    }

    /* Use the very same pool as the fill, including serial configurations. */
    ray_pool_t* pool = ray_pool_get();
    if (!pool) { res = (test_result_t){ TEST_FAIL, "runtime pool" }; goto done; }
    uint32_t W = ray_pool_total_workers(pool);
    static wd_arm_t arms[3];   /* waits, last, untimed */
    memset(arms, 0, sizeof arms);
    for (int w = 0; w < WD_WINDOWS; w++) {
        for (int k = 0; k < 3; k++) {
            wd_ctx_t c = { .main = pthread_self(), .long_on_main = k == 1,
                           .work_ns = 200000, .extra_ns = 300000 };
            wd_arm(k != 2);
            ray_pool_dispatch_n(pool, wd_task, &c, W);
            int64_t ret = ray_profile_now_ns();
            wd_arm(false);
            if (atomic_load(&c.calls) != (int64_t)W) {
                snprintf(msg, sizeof msg, "window %d arm %d: %lld of %u tickets ran",
                         w, k, (long long)atomic_load(&c.calls), W);
                res = (test_result_t){ TEST_FAIL, msg };
                goto done;
            }
            wd_arm_t* a = &arms[k];
            a->lag[w] = ret - atomic_load(&c.last_end);
            a->work[w] = atomic_load(&c.longest);
            int64_t y = k != 2 ? wd_yields : 0;
            if (y) a->yielded++;
            a->yields += y;
            a->yield_ns += k != 2 ? wd_yield_ns : 0;
            if (k != 2 && wd_yield_max_ns > a->yield_max_ns)
                a->yield_max_ns = wd_yield_max_ns;
            if (a->lag[w] > 5000000) { a->slow++; if (y) a->slow_yielded++; }
        }
    }

    /* The fill of wide_atomic_results.rfl, pooled and serial. */
    enum { NF = 9, NB = 3 };
    double typed[NF], serial[NF], boxed[NB];
    int64_t ty[3], sy[3], by[3];
    int8_t tt = 0, st = 0, bt = 0;
    int64_t tl = 0, sl = 0, bl = 0;
    ray_t* r = ray_eval_str("(do (set BIG (% (* (til 500000) 7919) 100000))"
                            " (set BIGL (as 'LIST (fill 0Nl BIG))) 0)");
    bool ok = r && !RAY_IS_ERR(r);
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ok = ok && wd_time_form("(fill 0 BIG)", NF, typed, &ty[0], &ty[1], &ty[2], &tt, &tl) &&
               wd_time_form("(fill 0 BIGL)", NB, boxed, &by[0], &by[1], &by[2], &bt, &bl);
    ray_pool_destroy();
    ok = ok && ray_pool_init_total(1) == RAY_OK &&
               wd_time_form("(fill 0 BIG)", NF, serial, &sy[0], &sy[1], &sy[2], &st, &sl);
    /* The fill reads the runtime's pool (ray_pool_get), so it cannot run on a
     * private one; restore the size it had, as fill_timing_routes does, and
     * fail this test by name if that does not work. */
    ray_pool_destroy();
    if (ray_pool_init_total(W) != RAY_OK || ray_pool_size() != W) {
        res = (test_result_t){ TEST_FAIL, "could not restore the runtime pool" };
        goto done;
    }
    r = ray_eval_str("(do (set BIG 0) (set BIGL 0) 0)");
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_error_clear();
    if (!ok || tt != RAY_I64 || tl != 500000 || st != RAY_I64 || sl != 500000 ||
        bt != RAY_LIST || bl != 500000) {
        res = (test_result_t){ TEST_FAIL, "fill: a form failed or returned the wrong shape" };
        goto done;
    }

    fprintf(f, "pool wait diag (#3322): #3329 Darwin dispatcher bypasses yield counters; remaining sched_yield: %s; clock step %lld ns; synthetic pool %u participants, "
               "%d windows an arm, tickets 200 us + 300 us on one side\n",
            wd_yield_mode(), (long long)res_ns, W, WD_WINDOWS);
    wd_report_arm(f, "waits", &arms[0], true);
    wd_report_arm(f, "last", &arms[1], true);
    wd_report_arm(f, "untimed", &arms[2], false);
    fprintf(f, "  fill over 500000 cells, runtime pool %u participants:\n", W);
    wd_report_form(f, "typed pooled", typed, NF, ty[0], ty[1], ty[2]);
    wd_report_form(f, "typed serial", serial, NF, sy[0], sy[1], sy[2]);
    wd_report_form(f, "boxed", boxed, NB, by[0], by[1], by[2]);
    fflush(f);

done:
    fclose(f);
    ray_runtime_destroy(rt);
    return res;
}

#endif /* __linux__ || __APPLE__ */

/* ==========================================================================
 * Bounded poll-step tests
 * ========================================================================== */

#if defined(__linux__) || defined(__APPLE__)

typedef struct {
    int calls;
} poll_run_for_ctx_t;

static int64_t poll_run_for_recv(int64_t fd, uint8_t* buf, int64_t len) {
    return (int64_t)read((int)fd, buf, (size_t)len);
}

static ray_t* poll_run_for_read(ray_poll_t* poll, ray_selector_t* sel) {
    poll_run_for_ctx_t* ctx = (poll_run_for_ctx_t*)sel->data;
    ctx->calls++;
    ray_poll_deregister(poll, sel->id);
    return NULL;
}

static test_result_t test_poll_run_for_zero_drains_ready_event(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);

    int pfd[2];
    TEST_ASSERT_EQ_I(pipe(pfd), 0);

    poll_run_for_ctx_t ctx = {0};
    ray_poll_reg_t reg;
    memset(&reg, 0, sizeof(reg));
    reg.fd      = pfd[0];
    reg.type    = RAY_SEL_SOCKET;
    reg.data    = &ctx;
    reg.recv_fn = poll_run_for_recv;
    reg.read_fn = poll_run_for_read;

    int64_t id = ray_poll_register(poll, &reg);
    TEST_ASSERT_TRUE(id >= 0);
    ray_selector_t* sel = ray_poll_get(poll, id);
    TEST_ASSERT_NOT_NULL(sel);
    ray_poll_rx_request(poll, sel, 1);

    TEST_ASSERT_EQ_I(write(pfd[1], "x", 1), 1);
    TEST_ASSERT_EQ_I(ray_poll_run_for(poll, 0), 0);
    TEST_ASSERT_EQ_I(ctx.calls, 1);

    close(pfd[0]);
    close(pfd[1]);
    ray_poll_destroy(poll);
    PASS();
}

static test_result_t test_poll_run_for_positive_timeout(void) {
    TEST_ASSERT_EQ_I(ray_poll_run_for(NULL, 10), -1);

    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);

    int64_t before = ray_time_now_ms();
    TEST_ASSERT_EQ_I(ray_poll_run_for(poll, 25), 0);
    int64_t elapsed = ray_time_now_ms() - before;

    TEST_ASSERT_FMT(elapsed >= 15,
                    "bounded poll returned too early (%lld ms)",
                    (long long)elapsed);
    TEST_ASSERT_FMT(elapsed < 500,
                    "bounded poll exceeded its budget (%lld ms)",
                    (long long)elapsed);

    ray_poll_destroy(poll);
    PASS();
}

#endif

/* ==========================================================================
 * epoll.c region-coverage tests
 *
 * These tests are Linux-only and exercise paths in src/core/epoll.c that
 * are not reached by the IPC/repl tests:
 *   (a) sel_cap growth: register > RAY_POLL_INITIAL_CAP (16) selectors so
 *       the selector array must be doubled (lines 91-101 in epoll.c).
 *   (b) EPOLLHUP/EPOLLERR branch: register a socket fd with no recv_fn/
 *       read_fn but with an error_fn; close the peer end so epoll fires
 *       EPOLLIN|EPOLLHUP; the EPOLLIN block exits without goto, so the
 *       hangup block at line 232 is reached (lines 234-241 in epoll.c).
 * ========================================================================== */

#if defined(__linux__)

/* --------------------------------------------------------------------------
 * Test: register more than RAY_POLL_INITIAL_CAP (16) selectors on a single
 * poll — forces the selector-array growth path (epoll.c lines 91-101).
 *
 * We create 20 anonymous pipes, register the read ends with no callbacks,
 * verify all return valid ids, then destroy the poll (which deregisters
 * everything).  The write ends are closed immediately after registration
 * to avoid fd leaks.
 * -------------------------------------------------------------------------- */

#define EPOLL_TEST_N_SELS 20   /* > RAY_POLL_INITIAL_CAP (16) */

static test_result_t test_epoll_sel_cap_growth(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);

    int write_ends[EPOLL_TEST_N_SELS];
    int64_t ids[EPOLL_TEST_N_SELS];

    for (int i = 0; i < EPOLL_TEST_N_SELS; i++) {
        int pfd[2];
        TEST_ASSERT_EQ_I(pipe(pfd), 0);
        write_ends[i] = pfd[1];

        ray_poll_reg_t reg;
        memset(&reg, 0, sizeof(reg));
        reg.fd   = pfd[0];
        reg.type = RAY_SEL_SOCKET;

        ids[i] = ray_poll_register(poll, &reg);
        TEST_ASSERT_FMT(ids[i] >= 0,
            "ray_poll_register failed for sel %d (id=%lld)", i, (long long)ids[i]);
    }

    /* Close write ends to avoid fd leaks; the read ends are owned by poll */
    for (int i = 0; i < EPOLL_TEST_N_SELS; i++)
        close(write_ends[i]);

    /* Verify the selector array grew past 16: n_sels should be 20 */
    TEST_ASSERT_EQ_U(poll->n_sels, (uint32_t)EPOLL_TEST_N_SELS);
    TEST_ASSERT_TRUE(poll->sel_cap >= (uint32_t)EPOLL_TEST_N_SELS);

    /* Manually close the read-end fds before destroy so they don't leak;
     * deregister each slot first (epoll_ctl DEL, free sel, NULL the slot). */
    for (int i = 0; i < EPOLL_TEST_N_SELS; i++) {
        ray_selector_t* sel = ray_poll_get(poll, ids[i]);
        if (sel) {
            int rfd = (int)sel->fd;
            ray_poll_deregister(poll, ids[i]);
            close(rfd);
        }
    }

    ray_poll_destroy(poll);
    PASS();
}

/* --------------------------------------------------------------------------
 * Context for the EPOLLHUP test thread.
 * -------------------------------------------------------------------------- */

typedef struct {
    ray_poll_t* poll;
} epoll_hup_ctx_t;

static void epoll_hup_poll_thread(void* arg) {
    epoll_hup_ctx_t* ctx = (epoll_hup_ctx_t*)arg;
    ray_poll_run(ctx->poll);
}

/* error_fn: called by epoll.c lines 237-239 when EPOLLHUP fires on a
 * selector with no recv_fn.  Calls ray_poll_exit so the poll loop stops. */
static void epoll_hup_error_fn(ray_poll_t* poll, ray_selector_t* sel) {
    (void)sel;
    ray_poll_exit(poll, 0);
}

/* --------------------------------------------------------------------------
 * Test: trigger EPOLLHUP/EPOLLERR branch (epoll.c lines 234-241).
 *
 * We use a socketpair.  Fd[0] is registered in the poll with no recv_fn/
 * read_fn but with an error_fn.  The poll runs in a background thread.
 * We then close fd[1] (the peer); epoll reports EPOLLIN|EPOLLHUP on fd[0].
 *
 *   EPOLLIN block (line 177): recv_fn==NULL → inner recv skipped; read_fn
 *   ==NULL → break at line 209.  Block exits normally (no goto next_event).
 *
 *   EPOLLHUP block (line 232): condition is true (EPOLLHUP set); sel is
 *   still registered; error_fn is non-NULL → error_fn called → poll exits.
 *
 * This covers lines 234-240 inclusive.
 * -------------------------------------------------------------------------- */

static test_result_t test_epoll_hup_branch(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);

    int sv[2];
    TEST_ASSERT_EQ_I(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);

    ray_poll_reg_t reg;
    memset(&reg, 0, sizeof(reg));
    reg.fd       = sv[0];
    reg.type     = RAY_SEL_SOCKET;
    reg.error_fn = epoll_hup_error_fn;
    /* recv_fn and read_fn intentionally left NULL so EPOLLIN block exits
     * without a goto, allowing the EPOLLHUP block to be reached. */

    int64_t id = ray_poll_register(poll, &reg);
    TEST_ASSERT_FMT(id >= 0, "ray_poll_register failed (id=%lld)", (long long)id);

    /* Run poll loop in background thread */
    epoll_hup_ctx_t ctx = { .poll = poll };
    ray_thread_t tid;
    ray_thread_create(&tid, epoll_hup_poll_thread, &ctx);

    /* Give the thread time to enter epoll_wait */
    epoll_sleep_ms(20);

    /* Close the peer — triggers EPOLLHUP (possibly also EPOLLIN with 0 bytes) */
    close(sv[1]);

    /* Wait for the poll thread to exit (error_fn sets poll->code = 0) */
    ray_thread_join(tid);

    /* sv[0] is still owned by the selector; deregister+close */
    ray_poll_deregister(poll, id);
    close(sv[0]);

    ray_poll_destroy(poll);
    PASS();
}

/* --------------------------------------------------------------------------
 * Test: trigger EPOLLHUP branch with no error_fn — default deregister path
 * (epoll.c lines 238-239).  After deregister the selector slot is NULL,
 * the poll still runs; we stop it by calling ray_poll_exit from a second
 * thread after the hangup fires.
 * -------------------------------------------------------------------------- */

typedef struct {
    ray_poll_t* poll;
    volatile int hup_fired;
} epoll_hup_noerrfn_ctx_t;

static void epoll_hup_noerrfn_poll_thread(void* arg) {
    epoll_hup_noerrfn_ctx_t* ctx = (epoll_hup_noerrfn_ctx_t*)arg;
    /* poll->code starts at -1; we expect error_fn==NULL path to deregister
     * the selector but not stop the loop.  We stop it with ray_poll_exit. */
    ray_poll_run(ctx->poll);
}

static test_result_t test_epoll_hup_no_errfn(void) {
    ray_poll_t* poll = ray_poll_create();
    TEST_ASSERT_NOT_NULL(poll);

    int sv[2];
    TEST_ASSERT_EQ_I(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);

    ray_poll_reg_t reg;
    memset(&reg, 0, sizeof(reg));
    reg.fd       = sv[0];
    reg.type     = RAY_SEL_SOCKET;
    /* No error_fn — hits the else branch at line 239 (ray_poll_deregister) */

    int64_t id = ray_poll_register(poll, &reg);
    TEST_ASSERT_FMT(id >= 0, "ray_poll_register failed (id=%lld)", (long long)id);

    /* Register the wake self-pipe BEFORE starting the poll thread.  The poll
     * selector array is single-owner by design — production only ever
     * registers/deregisters from the poll-loop thread — so registering here
     * (while no poll thread is running) keeps this test faithful to that
     * contract.  Later we only WRITE to wake_pipe[1], never touching the
     * selector array from the main thread. */
    int wake_pipe[2];
    bool have_wake = (pipe(wake_pipe) == 0);
    if (have_wake) {
        ray_poll_reg_t wake_reg;
        memset(&wake_reg, 0, sizeof(wake_reg));
        wake_reg.fd   = wake_pipe[0];
        wake_reg.type = RAY_SEL_SOCKET;
        ray_poll_register(poll, &wake_reg);
    }

    epoll_hup_noerrfn_ctx_t ctx = { .poll = poll, .hup_fired = 0 };
    ray_thread_t tid;
    ray_thread_create(&tid, epoll_hup_noerrfn_poll_thread, &ctx);

    epoll_sleep_ms(20);

    /* Close peer — triggers EPOLLHUP; default path deregisters sv[0] */
    close(sv[1]);

    /* Give the poll thread time to process the hangup, then stop the loop */
    epoll_sleep_ms(50);
    ray_poll_exit(poll, 0);

    /* Wake epoll_wait so the loop re-checks poll->code (>= 0) and exits.
     * Only a write to the pipe — no selector-array mutation from here. */
    if (have_wake) {
        char b = 'x';
        if (write(wake_pipe[1], &b, 1) != 1) { /* the loop then exits on its timeout */ }
        epoll_sleep_ms(30);
        close(wake_pipe[1]);
        /* wake_pipe[0] is owned by the poll selector; destroy will clean it */
    }

    ray_thread_join(tid);

    /* sv[0] was deregistered by the default hangup path; close our copy */
    close(sv[0]);

    ray_poll_destroy(poll);
    PASS();
}

#endif /* __linux__ */

/* --------------------------------------------------------------------------
 * Suite definition
 * -------------------------------------------------------------------------- */

/* Many workers start and leave at once: each adopts or creates a heap as
 * it starts and abandons it as it leaves, under the heap registry lock, so
 * a pool of 64 made and freed again has 64 threads contend for that lock
 * twice a round (#2518). */
static test_result_t test_registry_lock_churn(void) {
    for (int round = 0; round < 8; round++) {
        ray_pool_t local;
        ray_err_t rc = ray_pool_create(&local, 64);
        TEST_ASSERT_EQ_I(rc, RAY_OK);
        TEST_ASSERT_EQ_I(ray_pool_total_workers(&local), 65);
        ray_pool_free(&local);
    }
    PASS();
}

#if defined(__linux__) || defined(__APPLE__)
static test_result_t test_auto_all_logical_cpus(void) {
    const char* current = getenv("RAYFORCE_CORES");
    char* saved = current ? strdup(current) : NULL;
    TEST_ASSERT_TRUE(!current || saved);
    unsetenv("RAYFORCE_CORES");
    ray_pool_t local;
    ray_err_t rc = ray_pool_create(&local, 0);
    uint32_t total = rc == RAY_OK ? ray_pool_total_workers(&local) : 0;
    if (rc == RAY_OK) ray_pool_free(&local);
    if (saved) { setenv("RAYFORCE_CORES", saved, 1); free(saved); }
    TEST_ASSERT_EQ_I(rc, RAY_OK);
    /* every CPU the process may run on (taskset or a cpuset narrows the
     * set on Linux), or fewer under a cgroup CPU quota (millicpus) */
    int expect = (int)ray_cpu_set_count();
    int64_t quota = ray_os_cgroup_cpu_quota();
    if (quota > 0 && (quota + 999) / 1000 < expect) expect = (int)((quota + 999) / 1000);
    TEST_ASSERT_EQ_I(total, expect);
    PASS();
}
#endif

#if defined(__linux__)
/* "cores workers" from a child rayforce run under `prefix`, or false. */
static bool cq_child(const char* prefix, const char* script, long* cores, long* workers) {
    char cmd[512], out[512];
    snprintf(cmd, sizeof(cmd), "env -u RAYFORCE_CORES %s ./rayforce -f %s 2>/dev/null", prefix, script);
    FILE* p = popen(cmd, "r");
    if (!p) return false;
    size_t n = fread(out, 1, sizeof(out) - 1, p);
    out[n] = 0;
    if (pclose(p) != 0) return false;
    while (n && (out[n - 1] == '\n' || out[n - 1] == ' ')) out[--n] = 0;
    char* last = strrchr(out, '\n');
    return sscanf(last ? last + 1 : out, "%ld %ld", cores, workers) == 2;
}
#endif

/* A child under a CPU quota of 1.5 CPUs (a systemd user scope, as docker
 * --cpus would set) sizes its default pool to 2 threads, or fewer when a
 * quota above the scope is tighter: the same child in a scope without a
 * quota gives that bound.  cores still counts every allowed CPU.  Skipped
 * where no systemd user manager makes scopes or applies CPUQuota=, and without
 * ./rayforce (the TSan job builds only the test binary). */
static test_result_t test_cpu_quota_child(void) {
#if !defined(__linux__)
    SKIP("cgroup CPU quotas are Linux-only");
#else
    if (access("./rayforce", X_OK) != 0) SKIP("needs the ./rayforce binary");
    if (system("command -v systemd-run >/dev/null 2>&1 && "
               "systemd-run --user --scope -q -p CPUQuota=150% sh -c '"
               "f=/sys/fs/cgroup$(grep ^0:: /proc/self/cgroup | cut -d: -f3-)/cpu.max; "
               "test -r \"$f\" && ! grep -q \"^max\" \"$f\"' >/dev/null 2>&1") != 0)
        SKIP("the systemd user manager does not apply CPUQuota (cpu controller not delegated)");
    char script[128];
    snprintf(script, sizeof(script), "/tmp/rayforce_cq_%d.rfl", (int)getpid());
    FILE* f = fopen(script, "w");
    TEST_ASSERT_TRUE(f != NULL);
    fputs("(set i (.sys.info))\n(println (format \"% %\" (at i 'cores) (at i 'workers)))\n", f);
    fclose(f);
    long c0 = 0, w0 = 0, c1 = 0, w1 = 0;
    bool ok0 = cq_child("systemd-run --user --scope -q", script, &c0, &w0);
    bool ok1 = cq_child("systemd-run --user --scope -q -p CPUQuota=150%", script, &c1, &w1);
    unlink(script);
    TEST_ASSERT_TRUE(ok0);
    TEST_ASSERT_TRUE(ok1);
    TEST_ASSERT_EQ_I(c1, c0);
    TEST_ASSERT_EQ_I(w1, w0 < 2 ? w0 : 2);
    PASS();
#endif
}

#if defined(__linux__)
#include <sched.h>
/* The default pool follows the CPUs the process may run on: with the
 * calling thread narrowed to two of them (as taskset does for a process),
 * a default pool has two threads, main included.  Under a cgroup CPU quota
 * of less than two CPUs it has fewer. */
static test_result_t test_auto_follows_cpu_set(void) {
    cpu_set_t before, two;
    CPU_ZERO(&before);
    if (sched_getaffinity(0, sizeof(before), &before) != 0)
        SKIP("the kernel's CPU mask is wider than a cpu_set_t: no fixed-size snapshot");
    if (CPU_COUNT(&before) < 3) SKIP("needs at least 3 CPUs");
    CPU_ZERO(&two);
    for (int c = 0, k = 0; c < CPU_SETSIZE && k < 2; c++)
        if (CPU_ISSET(c, &before)) { CPU_SET(c, &two); k++; }
    const char* current = getenv("RAYFORCE_CORES");
    char* saved = current ? strdup(current) : NULL;
    TEST_ASSERT_TRUE(!current || saved);
    unsetenv("RAYFORCE_CORES");
    int set_rc = sched_setaffinity(0, sizeof(two), &two);
    uint32_t seen = ray_cpu_set_count();
    ray_pool_t local;
    ray_err_t rc = set_rc == 0 ? ray_pool_create(&local, 0) : RAY_ERR_IO;
    uint32_t total = rc == RAY_OK ? ray_pool_total_workers(&local) : 0;
    if (rc == RAY_OK) ray_pool_free(&local);
    (void)sched_setaffinity(0, sizeof(before), &before);
    if (saved) { setenv("RAYFORCE_CORES", saved, 1); free(saved); }
    TEST_ASSERT_EQ_I(set_rc, 0);
    TEST_ASSERT_EQ_I(seen, 2);
    TEST_ASSERT_EQ_I(rc, RAY_OK);
    int64_t quota = ray_os_cgroup_cpu_quota();
    int expect = (quota > 0 && (quota + 999) / 1000 < 2) ? 1 : 2;
    TEST_ASSERT_EQ_I(total, expect);
    PASS();
}
#endif

#if defined(__linux__)
#include <dirent.h>
/* The threads of this process, by id, into tids (at most cap); the count. */
static int pool_task_ids(int* tids, int cap) {
    DIR* d = opendir("/proc/self/task");
    if (!d) return -1;
    int n = 0;
    struct dirent* e;
    while ((e = readdir(d)) && n < cap)
        if (e->d_name[0] != '.') tids[n++] = atoi(e->d_name);
    closedir(d);
    return n;
}
/* A pool's workers start spread (ray_thread_start_at) but unpinned: each
 * has the creator's affinity mask once it is up, here a mask narrowed to
 * two CPUs — the workers that start others included. */
static test_result_t test_workers_keep_creator_mask(void) {
    cpu_set_t before, two, got;
    CPU_ZERO(&before);
    if (sched_getaffinity(0, sizeof(before), &before) != 0)
        SKIP("the kernel's CPU mask is wider than a cpu_set_t: no fixed-size snapshot");
    if (CPU_COUNT(&before) < 2) SKIP("needs at least 2 CPUs");
    CPU_ZERO(&two);
    for (int c = 0, k = 0; c < CPU_SETSIZE && k < 2; c++)
        if (CPU_ISSET(c, &before)) { CPU_SET(c, &two); k++; }
    static int pre[4096], post[4096];
    int npre = pool_task_ids(pre, 4096);
    int set_rc = sched_setaffinity(0, sizeof(two), &two);
    ray_pool_t local;
    ray_err_t rc = set_rc == 0 ? ray_pool_create(&local, 4) : RAY_ERR_IO;
    bool up = rc == RAY_OK && ray_test_pool_settle(&local);   /* workers start after it returns */
    int npost = rc == RAY_OK ? pool_task_ids(post, 4096) : -1;
    int fresh = 0, same = 0;
    for (int i = 0; i < npost; i++) {
        bool old = false;
        for (int j = 0; j < npre && !old; j++) old = post[i] == pre[j];
        if (old) continue;
        fresh++;
        same += sched_getaffinity(post[i], sizeof(got), &got) == 0 && CPU_EQUAL(&got, &two);
    }
    if (rc == RAY_OK) ray_pool_free(&local);
    (void)sched_setaffinity(0, sizeof(before), &before);
    TEST_ASSERT_EQ_I(set_rc, 0);
    TEST_ASSERT_EQ_I(rc, RAY_OK);
    TEST_ASSERT_TRUE(up);
    TEST_ASSERT_TRUE(npre > 0);
    TEST_ASSERT_EQ_I(fresh, 4);
    TEST_ASSERT_EQ_I(same, 4);
    PASS();
}
#endif

#if defined(__linux__)
#include <dirent.h>
#include <errno.h>        /* the witness probe's failure (pf_witness_pages) */
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>

/* --------------------------------------------------------------------------
 * Test: scan read-ahead requests the registered rows from storage.
 *
 * A column file is evicted from the page cache, registered, and walked by
 * tasks that read a page of it here and there at most, with the kernel's
 * own read-ahead on faults off (MADV_RANDOM): the rest of its pages can
 * only become resident because the pool asked the kernel for them.  A
 * dispatch over exactly its rows is read ahead per ticket; a dispatch_n
 * task reports its position through ray_pool_scan_at; the chunks a gate
 * rules out are never requested.  Skipped where eviction has no effect
 * (tmpfs keeps its pages) or read-ahead is turned off (RAY_SCAN_PREFETCH=0).
 * -------------------------------------------------------------------------- */
#define PF_ROWS      ((int64_t)1 << 20)   /* 8 MiB of int64 */
#define PF_PAGES     (PF_ROWS * 8 / 4096)
#define PF_TASKS     8
#define PF_LOG2      16                   /* gate chunk: 64K rows, 512 KiB */
/* per process, so concurrent runs of the suite do not share the files */
static char pf_path_a[96], pf_path_b[96], pf_path_w[96];
static void pf_paths(void) {
    if (pf_path_a[0]) return;
    snprintf(pf_path_a, sizeof(pf_path_a), "/tmp/rayforce_test_scan_ahead.%d.col", (int)getpid());
    snprintf(pf_path_b, sizeof(pf_path_b), "/tmp/rayforce_test_scan_ahead_b.%d.col", (int)getpid());
    snprintf(pf_path_w, sizeof(pf_path_w), "/tmp/rayforce_test_scan_ahead_w.%d.col", (int)getpid());
}
#define PF_PATH      (pf_paths(), pf_path_a)
#define PF_PATH_B    (pf_paths(), pf_path_b)
#define PF_PATH_W    (pf_paths(), pf_path_w)
#define PF_WIT_PAGES 256                  /* the witness file (pf_witness_open): 1 MiB */

/* Ticket task: reads the middle row of its rows of column A (ctx), one
 * page of the sixteen a ticket spans — the one the next call of its thread
 * looks at to tell whether A is read. */
static _Atomic int64_t pf_sink;   /* read sink, written by every worker */
static void pf_touch(void* ctx, uint32_t w, int64_t s, int64_t e) {
    (void)w;
    pf_sink += ((const int64_t*)ctx)[s + (e - s) / 2];
}

/* dispatch_n task t walks rows [t*per, (t+1)*per) of column A (ctx),
 * reading only the first 8192 of them; the rest is left to read-ahead. */
static void pf_walk(void* ctx, uint32_t w, int64_t s, int64_t e) {
    (void)w;
    const int64_t* a = (const int64_t*)ctx;
    const int64_t per = PF_ROWS / PF_TASKS;
    for (int64_t t = s; t < e; t++)
        for (int64_t r = t * per; r < (t + 1) * per; r += 8192) {
            ray_pool_scan_at(PF_ROWS, r, (t + 1) * per);
            if (r == t * per) {
                int64_t sum = 0;
                for (int64_t i = r; i < r + 8192; i += 512) sum += a[i];
                pf_sink += sum;
            }
        }
}

/* As pf_walk over columns A and B (ctx: their bases), block by block: the
 * middle row of A in the first block, the middle row of B in each block
 * from the seventh on.  A block's call looks at the middle of the block
 * before, so B is found unread at the calls of blocks 1-4. */
static void pf_walk_late(void* ctx, uint32_t w, int64_t s, int64_t e) {
    (void)w;
    const int64_t* const* col = (const int64_t* const*)ctx;
    const int64_t per = PF_ROWS / PF_TASKS;
    for (int64_t t = s; t < e; t++)
        for (int64_t r = t * per, k = 0; r < (t + 1) * per; r += 8192, k++) {
            ray_pool_scan_at(PF_ROWS, r, (t + 1) * per);
            if (k == 0) pf_sink += col[0][r + 4096];
            if (k >= 6) pf_sink += col[1][r + 4096];
        }
}

/* As pf_walk, naming column A (ctx) as the one read and reading none of it. */
static void pf_walk_named(void* ctx, uint32_t w, int64_t s, int64_t e) {
    (void)w;
    const int64_t per = PF_ROWS / PF_TASKS;
    for (int64_t t = s; t < e; t++)
        for (int64_t r = t * per; r < (t + 1) * per; r += 8192)
            ray_pool_scan_col_at(ctx, PF_ROWS, r, (t + 1) * per);
}

/* One task over every gate chunk of column A (ctx) — even chunks pass the
 * gate: a call at each chunk's start; from the fifth gated-in chunk on, a
 * second call half way through, with the row between the two calls read. */
static void pf_walk_gaps(void* ctx, uint32_t w, int64_t s, int64_t e) {
    (void)w; (void)s; (void)e;
    const int64_t* a = (const int64_t*)ctx;
    const int64_t chunk = (int64_t)1 << PF_LOG2;
    int in = 0;
    for (int64_t c0 = 0; c0 < PF_ROWS; c0 += chunk) {
        ray_pool_scan_at(PF_ROWS, c0, PF_ROWS);
        if ((c0 / chunk) % 2 || in++ < 4) continue;
        pf_sink += a[c0 + chunk / 4];
        ray_pool_scan_at(PF_ROWS, c0 + chunk / 2, PF_ROWS);
    }
}

/* The file's length, not 0 ("to the end"): Linux 5.4 computes the pages a
 * whole-file FADV_DONTNEED covers as end - start + 1 with end = ~0, which
 * wraps to 0, so it never sees that pages were left and never drains the
 * other CPUs' LRU caches to drop them — the last pages each worker brought
 * in (up to a pagevec, 15, per CPU) stay cached. */
static bool pf_evict_one(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    struct stat st;
    bool ok = fstat(fd, &st) == 0 && fdatasync(fd) == 0 &&
              posix_fadvise(fd, 0, st.st_size, POSIX_FADV_DONTNEED) == 0;
    close(fd);
    return ok;
}
static bool pf_evict(void) { return pf_evict_one(PF_PATH) && pf_evict_one(PF_PATH_B); }

/* Map a column file with the kernel's read-ahead on faults off: a page
 * read through the mapping brings no neighbours in with it. */
static uint8_t* pf_map(const char* path, size_t* size) {
    uint8_t* p = (uint8_t*)ray_vm_map_file(path, size);
    if (p) posix_madvise(p, *size, POSIX_MADV_RANDOM);
    return p;
}

/* Resident pages of [p, p+n), probed one by one. */
static int64_t pf_resident_pages(const uint8_t* p, size_t n) {
    int64_t k = 0;
    for (size_t off = 0; off < n; off += 4096) k += ray_vm_resident(p + off, 1);
    return k;
}

/* The pages of a mapping an eviction left resident.  POSIX_FADV_DONTNEED is
 * best effort: a page the kernel holds at that moment (isolated by reclaim,
 * in another CPU's LRU batch, being read) is skipped, and under memory
 * pressure an eviction leaves a few pages here and there — 1 to 4 of 2048
 * with four suites and a reclaiming load running (#1578).  The tests take a
 * mark after each eviction and judge what a pass requested by the pages
 * resident outside it: those the pass, or nothing, brought in.  An eviction
 * that leaves more than an eighth of the pages is taken for one that has no
 * effect here (tmpfs), and the test skips. */
typedef struct { const uint8_t* base; size_t pages; uint8_t* left; int64_t count; } pf_mark_t;

static void pf_mark_free(pf_mark_t* m) { free(m->left); m->left = NULL; m->pages = 0; m->count = 0; }

static bool pf_mark(pf_mark_t* m, const uint8_t* p, size_t n) {
    pf_mark_free(m);
    m->base = p;
    m->pages = (n + 4095) / 4096;
    m->left = (uint8_t*)calloc(m->pages ? m->pages : 1, 1);
    if (!m->left) return false;
    for (size_t i = 0; i < m->pages; i++)
        if (ray_vm_resident(p + i * 4096, 1)) { m->left[i] = 1; m->count++; }
    return true;
}

/* Whether the eviction the mark follows had its effect: at most an eighth of
 * the pages left. */
static bool pf_mark_evicted(const pf_mark_t* m) { return m->count <= (int64_t)(m->pages / 8); }

static bool pf_mark_left(const pf_mark_t* m, const uint8_t* q) {
    size_t i = (size_t)(q - m->base) / 4096;
    return q >= m->base && i < m->pages && m->left[i];
}

/* Pages of [p, p+n) resident now that were not when the mark was taken. */
static int64_t pf_new_pages(const pf_mark_t* m, const uint8_t* p, size_t n) {
    int64_t k = 0;
    for (size_t off = 0; off < n; off += 4096)
        k += ray_vm_resident(p + off, 1) && !pf_mark_left(m, p + off);
    return k;
}

/* No sampled page of [p, p+n) is resident, past the pages the mark found
 * resident. */
static bool pf_none_new(const pf_mark_t* m, const uint8_t* p, size_t n) {
    for (size_t off = 0; off < n; off += n / 16)
        if (ray_vm_resident(p + off, 4096) && !pf_mark_left(m, p + off)) return false;
    return true;
}

/* Marks of columns A and B after the last eviction (pf_reset). */
static pf_mark_t pf_mark_a, pf_mark_b;

/* Evict both columns and mark what the eviction left of each: false when an
 * eviction failed or had no effect. */
static bool pf_evict_marked(const uint8_t* base, size_t size, const uint8_t* bbase, size_t bsize) {
    return pf_evict() && pf_mark(&pf_mark_a, base, size) && pf_mark(&pf_mark_b, bbase, bsize) &&
           pf_mark_evicted(&pf_mark_a) && pf_mark_evicted(&pf_mark_b);
}

/* Pages this process has read stay mapped and are not evicted: drop both
 * columns' mappings, evict the files, map them again and re-register. */
/* Finish every read before eviction. mincore reports an in-flight page as
 * absent until it is uptodate, so probing residency first can skip exactly
 * the reads that need draining. Fault every page, including those absent
 * from the residency snapshot, then unmap and evict before the next case. */
static void pf_settle(const uint8_t* p, size_t n) {
    /* This mapping is about to be discarded; allow read-ahead while draining
     * so cold pages do not each require a separate synchronous read. */
    posix_madvise((void*)p, n, POSIX_MADV_NORMAL);
    for (size_t off = 0; off < n; off += 4096)
        pf_sink += p[off];
}

static bool pf_reset(uint8_t** base, size_t* size, uint8_t** bbase, size_t* bsize,
                     ray_pool_scan_t* scan) {
    pf_settle(*base, *size);
    pf_settle(*bbase, *bsize);
    ray_vm_unmap_file(*base, *size);
    ray_vm_unmap_file(*bbase, *bsize);
    *base = *bbase = NULL;
    if (!pf_evict()) return false;
    *base = pf_map(PF_PATH, size);
    *bbase = pf_map(PF_PATH_B, bsize);
    if (!*base || !*bbase) return false;
    scan->base[0] = *base;
    scan->base[1] = *bbase;
    /* Every page: what an eviction leaves is a few pages here and there,
     * marked so that the checks after it look past them. */
    return pf_mark(&pf_mark_a, *base, *size) && pf_mark(&pf_mark_b, *bbase, *bsize) &&
           pf_mark_evicted(&pf_mark_a) && pf_mark_evicted(&pf_mark_b);
}

/* Bounded wait (~10 s) for `want` pages of [p, p+n) to be resident. */
static bool pf_wait_pages(const uint8_t* p, size_t n, int64_t want) {
    for (int i = 0; i < 2000; i++) {
        if (pf_resident_pages(p, n) >= want) return true;
        struct timespec ts = { 0, 5000000 };
        nanosleep(&ts, NULL);
    }
    return false;
}

/* Bounded wait for the kernel to finish the reads: every sampled page of
 * [p, p+n) resident.  Returns false after ~10 s. */
static bool pf_wait_resident(const void* p, size_t n) {
    for (int i = 0; i < 20000; i++) {
        if (ray_vm_resident(p, n)) return true;
        struct timespec ts = { 0, 500000 };
        nanosleep(&ts, NULL);
    }
    return false;
}

/* Host reclaim can drop pages the pool requested before the wait for them
 * sees them all resident (#3191): residency started high and fell to none
 * while the dispatch had asked for every page.  A timed-out wait is put down
 * to reclaim, not to the pool, only on evidence that it is not the pool's:
 * the requests the dispatch made (ray_vm_willneed_bytes over it) cover what
 * the wait wanted, less what the tasks read themselves, and stay within what
 * the step may request (a gate's pages it dropped again would hide a
 * gated-out chunk requested, not explain the timeout) — the byte count
 * cannot tell column A from B of the same size, so the checks that B and
 * gated-out chunks gain no pages still judge where the requests went — and
 * an independent witness lost residency meanwhile.  The witness is a file
 * of its own, evicted and requested right before the dispatch and seen
 * whole: its pages are then cached and unmapped like those the pool
 * requests, and older, so reclaim takes them first, while nothing in the
 * test drops them.  It is requested by ray_vm_advise_willneed, in the steps
 * the device reads per call (one call over its 1 MiB would leave part of it
 * unread on a device that reads less, and it would never be seen whole);
 * those bytes are counted, but before each step reads its baseline, so
 * `asked` holds the dispatch's requests alone.  A timeout so explained gets
 * one retry from a fresh eviction; a second makes the test skip, after the
 * rest of its checks ran.  Any other timeout fails as before.  The witness
 * is probed by mincore of its own (pf_witness_pages), not ray_vm_resident,
 * which reads a failed probe as a page gone: only a probe that succeeded
 * sees it whole or sees it lose pages. */
static uint8_t* pf_wit;
static size_t pf_wit_size;
static int64_t pf_wit_whole;      /* the witness's pages, of the system's size */
static int64_t pf_wit_held;       /* witness pages seen resident; 0: not seen whole */
static const char* pf_skip_why;   /* why a wait went unjudged twice; NULL none */
static char pf_skip_buf[256];

/* Resident pages of the witness, from one mincore over the whole mapping
 * (a page is PF_WIT_PAGES' 4 KiB or larger); -1, with *err set, when the
 * probe failed: it then shows nothing, kept or lost.  EAGAIN (the kernel
 * ran short of memory for the probe) is tried again a few times. */
static int64_t pf_witness_pages(int* err) {
    unsigned char vec[PF_WIT_PAGES];
    *err = 0;
    if (!pf_wit || pf_wit_whole < 1 || pf_wit_whole > PF_WIT_PAGES) { *err = EINVAL; return -1; }
    for (int i = 0; i < 4; i++) {
        if (mincore(pf_wit, pf_wit_size, vec) == 0) {
            int64_t k = 0;
            for (int64_t j = 0; j < pf_wit_whole; j++) k += vec[j] & 1;
            *err = 0;
            return k;
        }
        *err = errno;
        if (*err != EAGAIN) break;
    }
    return -1;
}

static bool pf_witness_open(void) {
    FILE* f = fopen(PF_PATH_W, "wb");
    if (!f) return false;
    static const uint8_t page[4096];
    bool ok = true;
    for (int i = 0; i < PF_WIT_PAGES; i++) ok &= fwrite(page, sizeof(page), 1, f) == 1;
    ok &= fclose(f) == 0;
    pf_wit = ok ? (uint8_t*)ray_vm_map_file(PF_PATH_W, &pf_wit_size) : NULL;
    long pg = sysconf(_SC_PAGESIZE);
    pf_wit_whole = pf_wit && pg >= 4096 ? (int64_t)((pf_wit_size + (size_t)pg - 1) / (size_t)pg) : 0;
    pf_wit_held = 0;
    pf_skip_why = NULL;
    return pf_wit && pf_wit_size == (size_t)PF_WIT_PAGES * 4096 && pf_wit_whole > 0;
}

static void pf_witness_close(void) {
    if (pf_wit) ray_vm_unmap_file(pf_wit, pf_wit_size);
    pf_wit = NULL;
    remove(PF_PATH_W);
}

/* Evict the witness, request it and wait (~10 s) for a probe to see all of
 * it: on a witness not seen whole no timeout is put down to reclaim. */
static void pf_witness_request(void) {
    pf_wit_held = 0;
    if (!pf_wit || !pf_evict_one(PF_PATH_W)) return;
    ray_vm_advise_willneed(pf_wit, pf_wit_size);
    for (int i = 0; i < 2000; i++) {
        int err;
        if (pf_witness_pages(&err) == pf_wit_whole) { pf_wit_held = pf_wit_whole; return; }
        struct timespec ts = { 0, 5000000 };
        nanosleep(&ts, NULL);
    }
}

/* The wait for pages [p, p+n) of the dispatch that asked `asked` bytes
 * timed out: whether reclaim explains it (requests within [floor, ceil]
 * bytes, and a probe that succeeded found pages gone from the witness seen
 * whole).  If not, *res fails with `what` and the evidence. */
static bool pf_reclaimed(const char* what, uint64_t asked, uint64_t floor, uint64_t ceil,
                         const uint8_t* p, size_t n, test_result_t* res) {
    int err = 0;
    int64_t wit = pf_witness_pages(&err);
    if (asked >= floor && asked <= ceil && pf_wit_held && wit >= 0 && wit < pf_wit_held) return true;
    snprintf(ray_test_fail_buf, sizeof ray_test_fail_buf,
             "%s (asked %llu bytes, %llu to %llu expected; %lld of %zu pages resident; "
             "witness %lld of %lld pages resident%s%s)",
             what, (unsigned long long)asked, (unsigned long long)floor, (unsigned long long)ceil,
             (long long)pf_resident_pages(p, n), (n + 4095) / 4096, (long long)wit, (long long)pf_wit_held,
             wit < 0 ? ", probe failed: " : "", wit < 0 ? strerror(err) : "");
    *res = (test_result_t){ TEST_FAIL, ray_test_fail_buf };
    return false;
}

/* After a wait reclaim explained: true to retry (the first time); else the
 * wait is left unjudged, the test skips if nothing else fails. */
static bool pf_retry(int tries, const char* what) {
    if (tries == 0) return true;
    if (!pf_skip_why) {
        snprintf(pf_skip_buf, sizeof pf_skip_buf, "host reclaim dropped requested pages twice: %s", what);
        pf_skip_why = pf_skip_buf;
    }
    return false;
}

static test_result_t test_scan_read_ahead(void) {
    ray_heap_init();
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    ray_pool_t* pool = ray_pool_get();
    TEST_ASSERT_NOT_NULL(pool);
    test_result_t res = { TEST_PASS, NULL };
    uint8_t* base = NULL;
    uint8_t* bbase = NULL;
    size_t size = 0, bsize = 0;

    const char* paths[2] = { PF_PATH, PF_PATH_B };
    for (int k = 0; k < 2; k++) {
        FILE* f = fopen(paths[k], "wb");
        TEST_ASSERT_NOT_NULL(f);
        for (int64_t i = 0; i < PF_ROWS; i++) fwrite(&i, sizeof(i), 1, f);
        fclose(f);
    }
    base = pf_map(PF_PATH, &size);
    bbase = pf_map(PF_PATH_B, &bsize);
    TEST_ASSERT_NOT_NULL(base);
    TEST_ASSERT_NOT_NULL(bbase);
    TEST_ASSERT_EQ_U(size, (uint64_t)PF_ROWS * 8);
    if (!pf_witness_open()) { res = (test_result_t){ TEST_FAIL, "witness file" }; goto out; }

    if (!pool->scan_bytes) { res = (test_result_t){ TEST_SKIP, "RAY_SCAN_PREFETCH=0" }; goto out; }
    if (!pf_evict_marked(base, size, bbase, bsize)) {
        res = (test_result_t){ TEST_SKIP, "page cache eviction has no effect here" };
        goto out;
    }

    /* Column B is registered but no dispatch below reads it: it must never
     * be requested. */
    ray_pool_scan_t scan = { .base = { base, bbase }, .esz = { 8, 8 }, .n = 2, .rows = PF_ROWS };
    const ray_pool_scan_t* prev = ray_pool_scan_set(&scan);

    /* Per ticket: a dispatch over exactly the registered rows (range mode
     * only; the shared cursor hands consecutive tickets to different
     * threads, so there is no per-thread run to read ahead of).  A ticket
     * reads one page of A: enough for its thread to see A read, while the
     * other pages come in only by request — all but those of the first
     * ticket, before which nothing was seen read. */
    if (pool->steal) for (int tries = 0;; tries++) {
        const char* what = "per-ticket read-ahead left the rows unread";
        pf_witness_request();
        uint64_t asked = ray_vm_willneed_bytes();
        ray_pool_dispatch(pool, pf_touch, base, PF_ROWS);
        asked = ray_vm_willneed_bytes() - asked;
        /* The tickets read a page in sixteen themselves.  A thread's run
         * can ask again for rows another thread asked for: no ceiling. */
        bool got = pf_wait_pages(base, size, PF_PAGES * 7 / 8);
        if (!got && !pf_reclaimed(what, asked, size / 16 * 13, UINT64_MAX, base, size, &res)) goto restore;
        if (!pf_none_new(&pf_mark_b, bbase, bsize)) {
            res = (test_result_t){ TEST_FAIL, "per-ticket read-ahead requested a column no ticket read" };
            goto restore;
        }
        if (!pf_reset(&base, &size, &bbase, &bsize, &scan)) { res = (test_result_t){ TEST_FAIL, "evict" }; goto restore; }
        if (got || !pf_retry(tries, what)) break;
    }

    /* Reported positions: dispatch_n tasks walking row ranges, reading the
     * first rows of each; the rest of A is requested, B is not. */
    for (int tries = 0;; tries++) {
        const char* what = "task-reported read-ahead left the rows unread";
        pf_witness_request();
        uint64_t asked = ray_vm_willneed_bytes();
        ray_pool_dispatch_n(pool, pf_walk, base, PF_TASKS);
        asked = ray_vm_willneed_bytes() - asked;
        /* each task reads the first sixteenth of its rows itself */
        bool got = pf_wait_resident(base, size);
        if (!got && !pf_reclaimed(what, asked, size / 16 * 15, size, base, size, &res)) goto restore;
        if (!pf_none_new(&pf_mark_b, bbase, bsize)) {
            res = (test_result_t){ TEST_FAIL, "task-reported read-ahead requested a column no task read" };
            goto restore;
        }
        if (!pf_reset(&base, &size, &bbase, &bsize, &scan)) { res = (test_result_t){ TEST_FAIL, "evict" }; goto restore; }
        if (got || !pf_retry(tries, what)) break;
    }

    /* A column read sparsely: B is first read in the seventh block of each
     * task, after four probes found it unread.  It is never probed again,
     * so never requested; A, read in the first block, is. */
    for (int tries = 0;; tries++) {
        const char* what = "a column read from the first block was not requested";
        const uint8_t* cols[2] = { base, bbase };   /* pf_reset maps them anew */
        pf_witness_request();
        uint64_t asked = ray_vm_willneed_bytes();
        ray_pool_dispatch_n(pool, pf_walk_late, cols, PF_TASKS);
        asked = ray_vm_willneed_bytes() - asked;
        /* each task reads a page of A itself */
        bool got = pf_wait_pages(base, size, PF_PAGES * 7 / 8);
        if (!got && !pf_reclaimed(what, asked, ((uint64_t)PF_PAGES * 7 / 8 - PF_TASKS) * 4096, size, base, size, &res))
            goto restore;
        if (pf_new_pages(&pf_mark_b, bbase, bsize) > PF_PAGES / 8) {
            res = (test_result_t){ TEST_FAIL, "a column found unread four times was requested" };
            goto restore;
        }
        if (!pf_reset(&base, &size, &bbase, &bsize, &scan)) { res = (test_result_t){ TEST_FAIL, "evict" }; goto restore; }
        if (got || !pf_retry(tries, what)) break;
    }

    /* A task that names the column it reads has it requested from its first
     * call, without reading any of it: the dispatch asks for 15/16 of A at
     * least (all of it unless a range was resident already), and for no
     * more than A.  Which column it asked for, the count cannot tell (A and
     * B are the same size): A's pages and B's lack of them do. */
    for (int tries = 0;; tries++) {
        const char* what = "a named column was not requested";
        pf_witness_request();
        uint64_t asked = ray_vm_willneed_bytes();
        ray_pool_dispatch_n(pool, pf_walk_named, base, PF_TASKS);
        asked = ray_vm_willneed_bytes() - asked;
        if (asked < size / 16 * 15 || asked > size) {
            snprintf(ray_test_fail_buf, sizeof ray_test_fail_buf,
                     "%s (asked %llu bytes of a %zu-byte column)", asked < size / 16 * 15 ? what :
                     "a named column was requested past its rows", (unsigned long long)asked, size);
            res = (test_result_t){ TEST_FAIL, ray_test_fail_buf };
            goto restore;
        }
        bool got = pf_wait_pages(base, size, PF_PAGES * 15 / 16);
        if (!got && !pf_reclaimed(what, asked, size / 16 * 15, size, base, size, &res)) goto restore;
        if (!pf_none_new(&pf_mark_b, bbase, bsize)) {
            res = (test_result_t){ TEST_FAIL, "a column no task named was requested" };
            goto restore;
        }
        if (!pf_reset(&base, &size, &bbase, &bsize, &scan)) { res = (test_result_t){ TEST_FAIL, "evict" }; goto restore; }
        if (got || !pf_retry(tries, what)) break;
    }

    /* Gate: only even chunks may pass, so odd chunks are never requested. */
    uint64_t gate = 0;
    const int64_t n_chunks = PF_ROWS >> PF_LOG2;
    for (int64_t c = 0; c < n_chunks; c += 2) gate |= UINT64_C(1) << c;
    scan.gate = &gate;
    scan.gate_log2 = PF_LOG2;
    const size_t chunk = ((size_t)1 << PF_LOG2) * 8;
    for (int tries = 0;; tries++) {
        const char* what = "a gated-in chunk was not read";
        pf_witness_request();
        uint64_t asked = ray_vm_willneed_bytes();
        ray_pool_dispatch_n(pool, pf_walk, base, PF_TASKS);
        asked = ray_vm_willneed_bytes() - asked;
        /* Every gated-in chunk, less the first rows each task reads itself,
         * and no more than the gated-in chunks.  A timeout reclaim explains
         * ends the waits, not the checks of the gated-out chunks. */
        const uint64_t in = (uint64_t)(n_chunks / 2) * chunk;
        bool got = true;
        for (int64_t c = 0; c < n_chunks; c++) {
            const uint8_t* p = base + (size_t)c * chunk;
            if (c % 2 == 0 && got && !pf_wait_resident(p, chunk)) {
                got = false;
                if (!pf_reclaimed(what, asked, in - PF_TASKS * 8192 * 8, in, p, chunk, &res))
                    goto restore;
            }
            if (c % 2 == 1 && pf_new_pages(&pf_mark_a, p + chunk / 2, 4096)) {
                res = (test_result_t){ TEST_FAIL, "a gated-out chunk was read" };
                goto restore;
            }
        }
        if (!pf_reset(&base, &size, &bbase, &bsize, &scan)) { res = (test_result_t){ TEST_FAIL, "evict" }; goto restore; }
        if (got || !pf_retry(tries, what)) break;
    }

    /* A gated-out chunk ends the run: the first call past it does not probe
     * the rows the gate skipped (which nobody reads).  Single calls between
     * gaps there then cost the column no probes, and the run that reads it
     * gets it requested — the later gated-in chunks, past what was read. */
    for (int tries = 0;; tries++) {
        const char* what = "probes across gated-out chunks kept the column from being requested";
        pf_witness_request();
        uint64_t asked = ray_vm_willneed_bytes();
        ray_pool_dispatch_n(pool, pf_walk_gaps, base, 1);
        asked = ray_vm_willneed_bytes() - asked;
        bool got = true;
        for (int64_t c = 10; got && c < n_chunks; c += 2) {
            const uint8_t* p = base + (size_t)c * chunk + chunk / 2;
            if (!pf_wait_resident(p, chunk / 2)) {
                got = false;
                /* The halves waited for, none of them read by the task; no
                 * more than the gated-in chunks. */
                if (!pf_reclaimed(what, asked, (uint64_t)((n_chunks - 10) / 2) * (chunk / 2),
                                  (uint64_t)(n_chunks / 2) * chunk, p, chunk / 2, &res))
                    goto restore;
            }
        }
        if (got || !pf_retry(tries, what)) break;
        if (!pf_reset(&base, &size, &bbase, &bsize, &scan)) { res = (test_result_t){ TEST_FAIL, "evict" }; goto restore; }
    }

    /* Outside a dispatch the hooks have nothing registered to act on. */
    ray_pool_scan_at(PF_ROWS, 0, PF_ROWS);
    ray_pool_scan_col_at(base, PF_ROWS, 0, PF_ROWS);

restore:
    ray_pool_scan_set(prev);
    if (res.status == TEST_PASS && pf_skip_why) res = (test_result_t){ TEST_SKIP, pf_skip_why };
out:
    if (base) ray_vm_unmap_file(base, size);
    if (bbase) ray_vm_unmap_file(bbase, bsize);
    remove(PF_PATH);
    remove(PF_PATH_B);
    pf_witness_close();
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init(0), RAY_OK);
    ray_heap_destroy();
    (void)pf_sink;   /* read the sink once, or clang flags it set but never used */
    return res;
}

/* --------------------------------------------------------------------------
 * Test: what a thread saw of a dispatch does not outlive the pool.
 *
 * The main thread runs tasks of each dispatch and keeps, per thread, the
 * columns it saw read and the rows it requested, under the generation of
 * that dispatch.  ray_pool_destroy zeroes the pool, and the pool made after
 * it numbers its own dispatches: none of them may take that state for its
 * own.  Column B, read by the old pool's first dispatch and not by the new
 * pool's first, must not be requested by the latter.
 * -------------------------------------------------------------------------- */

/* As pf_walk over columns A and B (ctx: their bases): one page of each in
 * the first block of every task. */
static void pf_walk_both(void* ctx, uint32_t w, int64_t s, int64_t e) {
    (void)w;
    const int64_t* const* col = (const int64_t* const*)ctx;
    const int64_t per = PF_ROWS / PF_TASKS;
    for (int64_t t = s; t < e; t++)
        for (int64_t r = t * per; r < (t + 1) * per; r += 8192) {
            ray_pool_scan_at(PF_ROWS, r, (t + 1) * per);
            if (r == t * per) pf_sink += col[0][r + 4096] + col[1][r + 4096];
        }
}

static test_result_t test_scan_read_ahead_new_pool(void) {
    ray_heap_init();
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    ray_pool_t* pool = ray_pool_get();
    TEST_ASSERT_NOT_NULL(pool);
    test_result_t res = { TEST_PASS, NULL };
    uint8_t* base = NULL;
    uint8_t* bbase = NULL;
    size_t size = 0, bsize = 0;

    const char* paths[2] = { PF_PATH, PF_PATH_B };
    for (int k = 0; k < 2; k++) {
        FILE* f = fopen(paths[k], "wb");
        TEST_ASSERT_NOT_NULL(f);
        for (int64_t i = 0; i < PF_ROWS; i++) fwrite(&i, sizeof(i), 1, f);
        fclose(f);
    }
    base = pf_map(PF_PATH, &size);
    bbase = pf_map(PF_PATH_B, &bsize);
    TEST_ASSERT_NOT_NULL(base);
    TEST_ASSERT_NOT_NULL(bbase);
    if (!pf_witness_open()) { res = (test_result_t){ TEST_FAIL, "witness file" }; goto out; }

    if (!pool->scan_bytes) { res = (test_result_t){ TEST_SKIP, "RAY_SCAN_PREFETCH=0" }; goto out; }
    if (!pf_evict_marked(base, size, bbase, bsize)) {
        res = (test_result_t){ TEST_SKIP, "page cache eviction has no effect here" };
        goto out;
    }

    ray_pool_scan_t scan = { .base = { base, bbase }, .esz = { 8, 8 }, .n = 2, .rows = PF_ROWS };
    const ray_pool_scan_t* prev = ray_pool_scan_set(&scan);
    /* A retry (pf_reclaimed) starts over from a pool whose first dispatch
     * reads both columns, as the first attempt does. */
    for (int tries = 0;; tries++) {
        const char* what = "task-reported read-ahead left the rows unread";
        const uint8_t* cols[2] = { base, bbase };
        ray_pool_dispatch_n(pool, pf_walk_both, cols, PF_TASKS);

        ray_pool_destroy();
        if (ray_pool_init_total(4) != RAY_OK || !(pool = ray_pool_get())) {
            res = (test_result_t){ TEST_FAIL, "pool init" };
            goto restore;
        }
        if (!pf_reset(&base, &size, &bbase, &bsize, &scan)) { res = (test_result_t){ TEST_FAIL, "evict" }; goto restore; }
        pf_witness_request();
        uint64_t asked = ray_vm_willneed_bytes();
        ray_pool_dispatch_n(pool, pf_walk, base, PF_TASKS);
        asked = ray_vm_willneed_bytes() - asked;
        /* each task reads the first sixteenth of its rows itself */
        bool got = pf_wait_resident(base, size);
        if (!got && !pf_reclaimed(what, asked, size / 16 * 15, size, base, size, &res)) goto restore;
        if (!pf_none_new(&pf_mark_b, bbase, bsize)) {
            res = (test_result_t){ TEST_FAIL, "a column only the old pool's dispatch read was requested" };
            goto restore;
        }
        if (got || !pf_retry(tries, what)) break;
        ray_pool_destroy();
        if (ray_pool_init_total(4) != RAY_OK || !(pool = ray_pool_get())) {
            res = (test_result_t){ TEST_FAIL, "pool init" };
            goto restore;
        }
        if (!pf_reset(&base, &size, &bbase, &bsize, &scan)) { res = (test_result_t){ TEST_FAIL, "evict" }; goto restore; }
    }

restore:
    ray_pool_scan_set(prev);
    if (res.status == TEST_PASS && pf_skip_why) res = (test_result_t){ TEST_SKIP, pf_skip_why };
out:
    if (base) ray_vm_unmap_file(base, size);
    if (bbase) ray_vm_unmap_file(bbase, bsize);
    remove(PF_PATH);
    remove(PF_PATH_B);
    pf_witness_close();
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init(0), RAY_OK);
    ray_heap_destroy();
    return res;
}

/* --------------------------------------------------------------------------
 * Test: the passes of a query that first read a mapped column request it.
 *
 * A splayed table is written, evicted from the page cache and opened, and
 * the column under test gets the kernel's read-ahead on faults turned off
 * (MADV_RANDOM): each of its pages the query reads without having asked
 * for it first is a major fault of its own.  The pass that first reads the
 * column asks for it: the scatter of the dense partitioned route (`sum v
 * by k`, 256K key slots), the holistic reduce of the indexed route (`med w
 * by k`), the gathers of a filtered group that compacts its rows (`count
 * distinct x` and `med w` by g, where v > 30) and the pass of a filtered
 * group over the selected rows (`sum w` by g, where v > 30).  A column the select
 * names and no pass reads is not asked for, however much of its start the
 * kernel read along with its header.  A per-group count distinct over rows
 * a filter on a sorted column keeps together asks for the pages of those
 * rows only, not for the whole column.
 * -------------------------------------------------------------------------- */
static char pq_dir[96], pq_tbl[104];
static void pq_paths(void) {
    if (pq_dir[0]) return;
    snprintf(pq_dir, sizeof(pq_dir), "/tmp/rayforce_test_scan_q.%d", (int)getpid());
    snprintf(pq_tbl, sizeof(pq_tbl), "%s/t/", pq_dir);
}
#define PQ_DIR (pq_paths(), pq_dir)
#define PQ_TBL (pq_paths(), pq_tbl)

static bool pq_ok(const char* src) {
    ray_t* r = ray_eval_str(src);
    bool ok = r && !RAY_IS_ERR(r);
    if (r) ray_release(r);
    return ok;
}

/* Evict every file of the table. */
static bool pq_evict(void) {
    DIR* d = opendir(PQ_TBL);
    if (!d) return false;
    bool ok = true;
    struct dirent* e;
    char path[512];
    while ((e = readdir(d))) {
        snprintf(path, sizeof(path), "%s%s", PQ_TBL, e->d_name);
        struct stat st;
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) ok &= pf_evict_one(path);
    }
    closedir(d);
    return ok;
}

/* Remove the tree at `path` (a table written again keeps generations). */
static void pq_rm(const char* path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR* d = opendir(path);
        if (d) {
            struct dirent* e;
            char sub[512];
            while ((e = readdir(d))) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
                pq_rm(sub);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        remove(path);
    }
}

/* What the eviction before the last pq_open_cold left of its column. */
static pf_mark_t pq_mark;

/* Open the table cold as M, with the kernel's read-ahead on faults off for
 * column `name`; its data through *p, *n.  1 when eviction has no effect
 * here, -1 on an error. */
static int pq_open_cold(const char* name, const uint8_t** p, size_t* n) {
    if (!pq_ok("(set M 0)") || !pq_evict()) return -1;
    char src[192];
    snprintf(src, sizeof(src), "(set M (.db.splayed.get \"%s\"))", PQ_TBL);
    if (!pq_ok(src)) return -1;
    snprintf(src, sizeof(src), "(at M '%s)", name);
    ray_t* col = ray_eval_str(src);
    if (!col || RAY_IS_ERR(col) || col->mmod != 1 || col->len < 2048) {
        if (col) ray_release(col);
        return -1;
    }
    *p = (const uint8_t*)ray_data(col);
    *n = (size_t)col->len * 8;
    ray_release(col);   /* M holds it */
    uintptr_t a = (uintptr_t)*p & ~(uintptr_t)4095;
    posix_madvise((void*)a, (uintptr_t)*p + *n - a, POSIX_MADV_RANDOM);
    /* Opening reads the header, and the kernel the pages after it, and the
     * last pages of the file.  Every page between is marked: an eviction
     * that falls short leaves a few pages here and there, which the checks
     * after it look past (pf_mark). */
    if (!pf_mark(&pq_mark, *p, *n)) return -1;
    return pf_resident_pages(*p + (512 << 10), *n - (1024 << 10)) > (int64_t)((*n - (1024 << 10)) / 4096 / 8) ? 1 : 0;
}

static long pq_majflt(void) {
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return u.ru_majflt;
}

static test_result_t test_scan_read_ahead_queries(void) {
    char prev_prefetch[32] = "";
    bool prefetch_off = false;
    {
        const char* e = getenv("RAY_SCAN_PREFETCH");
        if (e) snprintf(prev_prefetch, sizeof(prev_prefetch), "%s", e);
    }
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    TEST_ASSERT_NOT_NULL(rt);
    uint32_t cores = ray_pool_total_workers(ray_pool_get());
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(4), RAY_OK);
    test_result_t res = { TEST_PASS, NULL };
    static char msg[160];
    const uint8_t* p = NULL;
    size_t n = 0;
    int rc;

    if (!ray_pool_scan_on()) { res = (test_result_t){ TEST_SKIP, "RAY_SCAN_PREFETCH=0" }; goto out; }
    char pq_set_src[192];
    snprintf(pq_set_src, sizeof(pq_set_src), "(.db.splayed.set \"%s\" T)", PQ_TBL);
    pq_rm(PQ_DIR);
    if (!pq_ok("(set N 1048576)") ||
        !pq_ok("(set T (table [k v w g x d] (list (% (* (til N) 7919) 262144) (* (til N) 3)"
               " (* 0.5 (til N)) (% (til N) 100) (% (* (til N) 13) 50000) (/ (til N) 1024))))") ||
        !pq_ok(pq_set_src) || !pq_ok("(set T 0)")) {
        res = (test_result_t){ TEST_FAIL, "table" };
        goto out;
    }

    static const struct { const char* col; const char* query; const char* pass; } q[] = {
        { "v", "(count (select {from: M s: (sum v) by: k}))", "dense partition scatter" },
        { "w", "(count (select {from: M m: (med w) by: k}))", "indexed holistic reduce" },
        { "w", "(count (select {from: M c: (count (distinct x)) m: (med w) by: g where: (> v 30)}))",
          "filtered group gather" },
        { "w", "(count (select {from: M s: (sum w) by: g where: (> v 30)}))", "filtered dense group" },
    };
    for (size_t i = 0; i < sizeof(q) / sizeof(q[0]); i++) {
        if ((rc = pq_open_cold(q[i].col, &p, &n))) {
            res = rc > 0 ? (test_result_t){ TEST_SKIP, "page cache eviction has no effect here" }
                         : (test_result_t){ TEST_FAIL, "open" };
            goto out;
        }
        int64_t refaults = ray_test_file_refaults();
        long before = pq_majflt();
        if (!pq_ok(q[i].query)) { res = (test_result_t){ TEST_FAIL, q[i].query }; goto out; }
        long faults = pq_majflt() - before;
        /* the budget is raised by the reclaimed file pages read back over
         * the query (page_cache.h) and no more: reclaim may drop pages asked
         * for ahead (#1579), and refaults not the test's own cost slack,
         * not the check */
        int64_t r = ray_test_file_refaults();
        long excused = (refaults >= 0 && r > refaults) ? (long)(r - refaults) : 0;
        if (faults - excused > (long)(n / 4096 / 4)) {
            snprintf(msg, sizeof(msg), "%s: %ld major faults (%ld excused as refaults) over %zu pages of %s",
                     q[i].pass, faults, excused, n / 4096, q[i].col);
            res = (test_result_t){ TEST_FAIL, msg };
            goto out;
        }
    }

    /* `count w` reads none of w, which the select registers all the same:
     * the pages at its start the kernel read along with the header must not
     * pass for a pass reading it, or the thread over the first rows asks
     * for the next window of w. */
    if ((rc = pq_open_cold("w", &p, &n))) {
        res = rc > 0 ? (test_result_t){ TEST_SKIP, "page cache eviction has no effect here" }
                     : (test_result_t){ TEST_FAIL, "open" };
        goto out;
    }
    if (!pq_ok("(count (select {from: M c: (count w) s: (sum v) by: g}))")) {
        res = (test_result_t){ TEST_FAIL, "count w" };
        goto out;
    }
    if (pf_new_pages(&pq_mark, p + (512 << 10), n - (1024 << 10)) > 0) {
        res = (test_result_t){ TEST_FAIL, "a column no pass read was requested" };
        goto out;
    }

    /* d sorted, 1024 rows a value: the filter keeps the last 16K rows, the
     * last 128 KiB of x.  Nothing before them may be asked for (the start
     * of the file was read with its header). */
    if ((rc = pq_open_cold("x", &p, &n))) {
        res = rc > 0 ? (test_result_t){ TEST_SKIP, "page cache eviction has no effect here" }
                     : (test_result_t){ TEST_FAIL, "open" };
        goto out;
    }
    if (!pq_ok("(count (select {from: M c: (count (distinct x)) s: (sum v) by: g where: (within d [1008 1023])}))")) {
        res = (test_result_t){ TEST_FAIL, "clustered count distinct" };
        goto out;
    }
    if (pf_new_pages(&pq_mark, p + n / 4, n / 2) > 0) {
        res = (test_result_t){ TEST_FAIL, "count distinct over clustered rows asked for pages none of them is on" };
        goto out;
    }

    /* RAY_SCAN_PREFETCH=0: nothing is asked for, so each page a query reads
     * is faulted in by the query itself.  The filter keeps one row in 4096,
     * each on its own page of w, which w's held-back read would ask for; a
     * per-group distinct count samples 1024 rows of its value column first
     * (all of x but the 128 pages opening it read). */
    {
        static const struct { const char* col; const char* query; const char* pass; long pages; } off[] = {
            { "w", "(count (select {from: M s: (sum w) by: g where: (== (% v 4096) 7)}))",
              "held-back column", 256 },
            { "x", "(count (select {from: M c: (count (distinct x)) by: g}))",
              "distinct-count sample", 1920 },
        };
        setenv("RAY_SCAN_PREFETCH", "0", 1);
        prefetch_off = true;
        ray_pool_destroy();
        for (size_t i = 0; i < sizeof(off) / sizeof(off[0]); i++) {
            if ((rc = pq_open_cold(off[i].col, &p, &n))) {
                res = rc > 0 ? (test_result_t){ TEST_SKIP, "page cache eviction has no effect here" }
                             : (test_result_t){ TEST_FAIL, "open" };
                goto out;
            }
            long before = pq_majflt();
            if (!pq_ok(off[i].query)) { res = (test_result_t){ TEST_FAIL, off[i].query }; goto out; }
            long faults = pq_majflt() - before;
            if (faults < off[i].pages * 3 / 4) {
                snprintf(msg, sizeof(msg), "%s asked for pages with read-ahead off: %ld major faults over %ld pages read of %s",
                         off[i].pass, faults, off[i].pages, off[i].col);
                res = (test_result_t){ TEST_FAIL, msg };
                goto out;
            }
        }
    }

out:
    if (prefetch_off) {
        if (prev_prefetch[0]) setenv("RAY_SCAN_PREFETCH", prev_prefetch, 1);
        else unsetenv("RAY_SCAN_PREFETCH");
    }
    pq_ok("(set M 0)");
    pq_rm(PQ_DIR);
    ray_runtime_destroy(rt);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(cores), RAY_OK);
    return res;
}
#endif

#if defined(__linux__) || defined(__APPLE__)
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
/* --------------------------------------------------------------------------
 * The runner's --timeout without -j (test/main.c, watchdog_main).
 *
 * The hang/ tests never return; the runner lists them only when
 * RAY_TEST_HANG is set.  pool/watchdog_* runs one in a child process of
 * this binary, serially, under a 1 s limit, and expects the child to name
 * it and end with status 124.  Before the watchdog a serial run had no
 * limit at all, and the child never ended.
 * -------------------------------------------------------------------------- */
static _Atomic int hang_stuck;   /* a pool worker is in hang_task */

/* Workers stay in it for good; main (worker 0) returns to the pool once one
 * of them is in, and waits there for the window to end. */
static void hang_task(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)ctx; (void)start; (void)end;
    if (worker_id == 0) {
        while (!atomic_load(&hang_stuck)) {}
        return;
    }
    atomic_store(&hang_stuck, 1);
    for (;;) (void)atomic_load(&hang_stuck);
}

static test_result_t test_hang_pool_workers(void) {
    ray_heap_init();
    ray_pool_t pool;
    TEST_ASSERT_EQ_I(ray_pool_create(&pool, 3), RAY_OK);
    ray_pool_dispatch_n(&pool, hang_task, NULL, 64);
    ray_pool_free(&pool);
    PASS();
}

static _Atomic int hang_release;   /* never set */

static test_result_t test_hang_main_thread(void) {
    while (!atomic_load(&hang_release)) {}
    PASS();
}

/* Run `./rayforce.test --quick --timeout 1 -f <hang>` and check its end. */
static test_result_t watchdog_fires(const char* hang) {
    static char got[1024];   /* a FAIL message quotes it */
    char out[1024], tmp[1024];
    TEST_PATHF(out, "%s/watchdog.out", ray_test_tmp_root());
    TEST_PATHF(tmp, "%s/watchdog_tmp", ray_test_tmp_root());
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(tmp), 0);
    setenv("RAY_TEST_HANG", "1", 1);   /* the runner restores the environment */
    setenv("TMPDIR", tmp, 1);          /* the child's scratch, left behind by _exit */
    int fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    TEST_ASSERT(fd >= 0, "an output file for the child");
    const char* argv[] = { test_self_exe(), "--quick", "--timeout", "1", "-f", hang, NULL };
    fflush(stdout); fflush(stderr);
#if defined(__linux__)
    pid_t parent = getpid();
#endif
    pid_t pid = fork();
    if (pid == 0) {
#if defined(__linux__)
        /* should this worker be killed while the child spins, the child
         * goes with it; a parent already gone before prctl sends nothing */
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent) _exit(127);
#endif
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        execv(argv[0], (char* const*)argv);
        _exit(127);
    }
    close(fd);
    TEST_ASSERT(pid > 0, "fork");
    /* A wait of its own, far above the child's 1 s: should the watchdog not
     * fire, this run would otherwise wait on the child as long as it spins
     * (for good in a serial run, whose own watchdog is the one under test). */
    int st = 0;
    pid_t w;
    bool late = false;
    int64_t until = ray_profile_now_ns() + (int64_t)30 * 1000000000;
    for (;;) {
        w = waitpid(pid, &st, WNOHANG);
        if (w != 0 && !(w < 0 && errno == EINTR)) break;
        if (ray_profile_now_ns() > until) {
            late = true;
            kill(pid, SIGKILL);
            while ((w = waitpid(pid, &st, 0)) < 0 && errno == EINTR) {}
            break;
        }
        struct timespec nap = { 0, 10 * 1000000L };
        nanosleep(&nap, NULL);
    }
    got[0] = '\0';
    fd = open(out, O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, got, sizeof got - 1);
        got[n > 0 ? n : 0] = '\0';
        close(fd);
    }
    (void)ray_test_rm_rf(tmp);
    (void)unlink(out);
    TEST_ASSERT_EQ_I(w, pid);
    TEST_ASSERT(!late, "the child still ran 30 s after its start with --timeout 1 and was killed: the watchdog did not fire");
    TEST_ASSERT(WIFEXITED(st) && WEXITSTATUS(st) == 124, got);
    TEST_ASSERT(strstr(got, hang) && strstr(got, "ran past --timeout 1 s"), got);
    PASS();
}

static test_result_t test_watchdog_hung_workers(void) { return watchdog_fires("hang/pool_workers"); }
static test_result_t test_watchdog_hung_main(void)    { return watchdog_fires("hang/main_thread"); }
#endif

const test_entry_t pool_entries[] = {
    { "pool/registry_lock_churn", test_registry_lock_churn, NULL, NULL },
#if defined(__linux__) || defined(__APPLE__)
    { "pool/auto_all_logical_cpus", test_auto_all_logical_cpus, NULL, NULL },
#endif
#if defined(__linux__)
    { "pool/auto_follows_cpu_set",  test_auto_follows_cpu_set,  NULL, NULL },
    { "pool/workers_keep_creator_mask", test_workers_keep_creator_mask, NULL, NULL },
#endif
    { "pool/cpu_quota_child",       test_cpu_quota_child,       NULL, NULL },
    { "pool/parallel_sum", test_parallel_sum, NULL, NULL },
    { "pool/dispatch_reclaims_worker_blocks", test_dispatch_reclaims_worker_blocks, NULL, NULL },
    { "pool/parallel_add", test_parallel_add, NULL, NULL },
    { "pool/parallel_group_sum", test_parallel_group_sum, NULL, NULL },
    { "pool/parallel_min_max", test_parallel_min_max, NULL, NULL },
    { "pool/cancel", test_cancel, NULL, NULL },
    { "pool/interrupt_sets_both_flags", test_interrupt_sets_both_flags, NULL, NULL },
    { "pool/dispatch_zero_elems",   test_dispatch_zero_elems,   NULL, NULL },
    { "pool/dispatch_small",        test_dispatch_small,        NULL, NULL },
    { "pool/dispatch_n_small",      test_dispatch_n_small,      NULL, NULL },
    { "pool/dispatch_narrow",       test_dispatch_narrower_than_pool, NULL, NULL },
    { "pool/dispatch_n_ring_grow",  test_dispatch_n_ring_growth, NULL, NULL },
    { "pool/dispatch_ring_grow",    test_dispatch_ring_growth,  NULL, NULL },
    { "pool/dispatch_n_cancelled",  test_dispatch_n_cancelled,  NULL, NULL },
    { "pool/exec_in_task_keeps_cancel", test_exec_in_task_keeps_cancel, NULL, NULL },
    { "pool/dispatch_cancelled",    test_dispatch_cancelled,    NULL, NULL },
    { "pool/zero_workers",          test_pool_zero_workers,     NULL, NULL },
    { "pool/total_workers",         test_pool_total_workers,    NULL, NULL },
    { "pool/init_total",            test_pool_init_total,       NULL, NULL },
    { "pool/workers_started",       test_pool_workers_started,  NULL, NULL },
    { "pool/start_adopts_before_handout", test_pool_start_adopts_before_handout, NULL, NULL },
    { "pool/early_gc",              test_pool_early_gc,         NULL, NULL },
#if defined(__linux__)
    { "pool/sk_spawn_fails",        test_pool_sk_spawn_fails,   NULL, NULL },
#endif
    { "pool/free_null",             test_pool_free_null,        NULL, NULL },
    { "pool/init_idempotent",       test_pool_init_idempotent,  NULL, NULL },
    { "pool/destroy_reinit",        test_pool_destroy_and_reinit, NULL, NULL },
    { "pool/ray_cancel_global",     test_ray_cancel_global,     NULL, NULL },
    { "pool/workers_participate",   test_dispatch_workers_participate, NULL, NULL },
    { "pool/dispatch_n_max_ring",   test_dispatch_n_max_ring_cap_clamp, NULL, NULL },
    { "pool/dispatch_max_ring",     test_dispatch_max_ring_rounds, NULL, NULL },
    { "pool/dispatch_cancel_rounds", test_dispatch_cancelled_skips_rounds, NULL, NULL },
    { "pool/destroy_when_uninit",   test_destroy_when_uninit,   NULL, NULL },
    { "pool/dispatch_n_multi_grow", test_dispatch_n_multi_grow, NULL, NULL },
    { "pool/dispatch_n_exact_cap",  test_dispatch_n_exact_cap,  NULL, NULL },
#if defined(__linux__) || defined(__APPLE__)
    { "pool/claim_once_cursor",     test_claim_once_cursor,     NULL, NULL },
    { "pool/claim_once_steal",      test_claim_once_steal,      NULL, NULL },
    { "pool/steal_forced",          test_steal_forced,          NULL, NULL },
    { "pool/steal_forced_cursor",   test_steal_forced_cursor,   NULL, NULL },
    { "pool/wait_diag",             test_pool_wait_diag,        NULL, NULL },
    { "pool/poll_run_for_zero_drains_ready_event", test_poll_run_for_zero_drains_ready_event, NULL, NULL },
    { "pool/poll_run_for_positive_timeout", test_poll_run_for_positive_timeout, NULL, NULL },
    { "pool/watchdog_hung_workers", test_watchdog_hung_workers, NULL, NULL },
    { "pool/watchdog_hung_main",    test_watchdog_hung_main,    NULL, NULL },
    { "hang/pool_workers",          test_hang_pool_workers,     NULL, NULL },
    { "hang/main_thread",           test_hang_main_thread,      NULL, NULL },
#endif
#if defined(__linux__)
    { "pool/epoll_sel_cap_growth",  test_epoll_sel_cap_growth,  NULL, NULL },
    { "pool/epoll_hup_branch",      test_epoll_hup_branch,      NULL, NULL },
    { "pool/epoll_hup_no_errfn",    test_epoll_hup_no_errfn,    NULL, NULL },
    { "pool/scan_read_ahead",       test_scan_read_ahead,       NULL, NULL },
    { "pool/scan_read_ahead_new_pool", test_scan_read_ahead_new_pool, NULL, NULL },
    { "pool/scan_read_ahead_queries", test_scan_read_ahead_queries, NULL, NULL },
#endif
    { NULL, NULL, NULL, NULL },
};
