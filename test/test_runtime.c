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

#define _DEFAULT_SOURCE   /* mkdtemp, strdup */

#include "test.h"
#include <rayforce.h>
#include <rayforce.h>
#include "core/runtime.h"   /* ray_runtime_t, ray_runtime_create*, __RUNTIME */
#include "core/qlog.h"      /* ray_qlog_begin */
#include "store/enccol.h"   /* ray_enccol_cache_bytes */
#include "core/pool.h"      /* ray_pool_get: the process-wide worker pool */
#include "core/sock.h"      /* ray_sock_* */
#include "core/poll.h"      /* ray_poll_t, ray_poll_create/destroy */
#include "core/timer.h"     /* ray_timers_t, ray_timers_pump_for */
#include "core/platform.h"  /* ray_os_cgroup_mem_limit */
#include "mem/heap.h"       /* ray_heap_anon_watermark */
#include "mem/cow.h"        /* ray_rc_sync */
#include "lang/format.h"    /* ray_fmt for eval_err */
#include "lang/eval.h"      /* ray_raise_render */
#include "lang/env.h"       /* ray_fn_unary */
#include "core/termesc.h"   /* ray_esc_write: error lines escaped (#1935) */
#include <stdatomic.h>
#include <stdio.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#ifdef RAY_OS_WINDOWS
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#endif
#ifdef RAY_OS_MACOS
#include <pthread.h>
#endif

static char* make_tmpdir(void) {
    /* under the runner's per-process root, which follows TMPDIR; a test
     * removes it whole with ray_test_rm_rf, as a saved sym file leaves a .lk */
    char* tmpl = strdup(ray_test_tmp("/tmp/rayforce-rt-test-XXXXXX"));
    if (!tmpl) return NULL;
    if (!mkdtemp(tmpl)) { free(tmpl); return NULL; }
    return tmpl;
}

/* Absent sym file: stat fails with ENOENT, which is the "first run"
 * normal case.  out_sym_err must stay RAY_OK and runtime must come up. */
static test_result_t test_create_with_sym_absent_is_ok(void) {
    char* dir = make_tmpdir();
    TEST_ASSERT_NOT_NULL(dir);
    char path[1024];
    TEST_PATHF(path, "%s/missing.sym", dir);

    ray_err_t err = RAY_ERR_OOM;  /* poison — should be overwritten */
    ray_runtime_t* rt = ray_runtime_create_with_sym_err(path, &err);
    TEST_ASSERT_NOT_NULL(rt);
    TEST_ASSERT_EQ_I((int)err, (int)RAY_OK);

    ray_runtime_destroy(rt);
    (void)ray_test_rm_rf(dir);
    free(dir);
    PASS();
}

/* Non-ENOENT stat failure must surface as RAY_ERR_IO.  We hit this by
 * passing a path whose parent exists but isn't a directory (ENOTDIR) —
 * portable across Linux/macOS without needing root or chmod games. */
static test_result_t test_create_with_sym_io_error_surfaces(void) {
#if defined(_WIN32)
    /* Win32 reports a path through a regular file as "path not found"
     * (ENOENT, the missing-file case), never ENOTDIR. */
    SKIP("no ENOTDIR on Windows");
#endif
    char* dir = make_tmpdir();
    TEST_ASSERT_NOT_NULL(dir);

    /* Create a regular file, then ask to stat a path that treats it as a
     * directory prefix — POSIX returns ENOTDIR. */
    char blocker[1024], path[1024];
    TEST_PATHF(blocker, "%s/not-a-dir", dir);
    TEST_PATHF(path, "%s/not-a-dir/sym", dir);
    FILE* f = fopen(blocker, "w");
    TEST_ASSERT_NOT_NULL(f);
    fclose(f);

    ray_err_t err = RAY_OK;
    ray_runtime_t* rt = ray_runtime_create_with_sym_err(path, &err);
    TEST_ASSERT_NOT_NULL(rt);
    /* Pin the exact error code — the contract maps every non-ENOENT
     * stat failure to RAY_ERR_IO, so drift in the mapping should fail
     * this test loudly. */
    TEST_ASSERT_EQ_I((int)err, (int)RAY_ERR_IO);

    ray_runtime_destroy(rt);
    unlink(blocker);
    (void)ray_test_rm_rf(dir);
    free(dir);
    PASS();
}

/* The plain (non-_err) variant discards load result; runtime still comes
 * up cleanly regardless of sym-file state. */
static test_result_t test_create_with_sym_plain_variant_absent(void) {
    char* dir = make_tmpdir();
    TEST_ASSERT_NOT_NULL(dir);
    char path[1024];
    TEST_PATHF(path, "%s/also-missing.sym", dir);

    ray_runtime_t* rt = ray_runtime_create_with_sym(path);
    TEST_ASSERT_NOT_NULL(rt);

    ray_runtime_destroy(rt);
    (void)ray_test_rm_rf(dir);
    free(dir);
    PASS();
}

/* Corrupt sym file must surface as RAY_ERR_CORRUPT via the _err variant
 * (not silently downgraded to RAY_OK).  We fake a corrupt file by
 * writing random bytes — ray_sym_load expects a serialized RAY_LIST of
 * -RAY_STR entries, so arbitrary bytes will fail its header validation. */
static test_result_t test_create_with_sym_corrupt_file(void) {
    char* dir = make_tmpdir();
    TEST_ASSERT_NOT_NULL(dir);

    char path[1024];
    TEST_PATHF(path, "%s/corrupt.sym", dir);
    FILE* f = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    /* Write STR_LIST_MAGIC ("STRL" little-endian) followed by a truncated
     * payload — header-count byte count=999 but no body — ray_col_load
     * will hit col_load_str_list's "corrupt" path, which maps to
     * RAY_ERR_CORRUPT via ray_err_from_obj. */
    uint32_t magic = 0x4C525453U;  /* STR_LIST_MAGIC */
    int64_t count = 999;           /* claims 999 strings, none present */
    fwrite(&magic, sizeof(magic), 1, f);
    fwrite(&count, sizeof(count), 1, f);
    fclose(f);

    ray_err_t err = RAY_OK;
    ray_runtime_t* rt = ray_runtime_create_with_sym_err(path, &err);
    TEST_ASSERT_NOT_NULL(rt);
    /* Pin the exact error code: the contract maps corrupted sym data
     * to RAY_ERR_CORRUPT, distinct from I/O or OOM, so callers can
     * decide recovery policy. */
    TEST_ASSERT_EQ_I((int)err, (int)RAY_ERR_CORRUPT);

    ray_runtime_destroy(rt);
    unlink(path);
    (void)ray_test_rm_rf(dir);
    free(dir);
    PASS();
}

/* Load-before-builtins ordering is the whole reason
 * ray_runtime_create_with_sym exists: after a save/destroy/load cycle,
 * user-interned sym IDs must occupy exactly the slots they had before,
 * while builtins append afterwards.  Intern a distinctive name, save,
 * tear down, reload via the persistent-consumer entrypoint, and verify
 * the same string interns to the same ID. */
static test_result_t test_create_with_sym_load_preserves_user_ids(void) {
    char* dir = make_tmpdir();
    TEST_ASSERT_NOT_NULL(dir);

    char path[1024];
    TEST_PATHF(path, "%s/ids.sym", dir);

    /* Pass 1: intern a name then persist the sym table. */
    ray_runtime_t* rt1 = ray_runtime_create(0, NULL);
    TEST_ASSERT_NOT_NULL(rt1);
    int64_t id_before = ray_sym_intern("rayforce-user-marker", 20);
    TEST_ASSERT_EQ_I((int)ray_sym_save(path), (int)RAY_OK);
    ray_runtime_destroy(rt1);

    /* Pass 2: bring up a fresh runtime via the _with_sym variant so the
     * persisted table is loaded before builtins register. */
    ray_err_t err = RAY_ERR_OOM;
    ray_runtime_t* rt2 = ray_runtime_create_with_sym_err(path, &err);
    TEST_ASSERT_NOT_NULL(rt2);
    TEST_ASSERT_EQ_I((int)err, (int)RAY_OK);

    /* Same string must re-intern to the same ID (not shift because of
     * builtins claiming the low slots first). */
    int64_t id_after = ray_sym_intern("rayforce-user-marker", 20);
    TEST_ASSERT_EQ_I((int)id_after, (int)id_before);

    ray_runtime_destroy(rt2);
    unlink(path);
    /* ray_sym_save may also create a lock file. */
    char lock_path[1100];
    TEST_PATHF(lock_path, "%s.lk", path);
    unlink(lock_path);
    (void)ray_test_rm_rf(dir);
    free(dir);
    PASS();
}

/* A tree-walked lambda call binds `self` under the interned sym ID of
 * "self".  That ID must belong to the runtime doing the call: the destroy
 * path tears the sym table down, and a fresh runtime that interns names in
 * a different order gives "self" a different ID.  An ID cached from an
 * earlier runtime binds the lambda under a name that is no longer "self" —
 * shadowing whatever variable owns it — and `self` in the body no longer
 * names the call's own lambda (without the fix, the second runtime below
 * fails with a stack-limit error instead of returning 42).
 *
 * The inner fn is built inside a lambda body, so it captures a closure and
 * is never compiled: every call map makes to it takes the tree walker.  Two
 * runtimes pad the sym table by different amounts before "self" is first
 * interned, so "self" gets two different IDs; one process-wide cached ID
 * cannot match both, whichever runtime (or an earlier test) filled it. */
static test_result_t test_lambda_self_sym_per_runtime(void) {
    int64_t self_ids[2];
    for (int pass = 0; pass < 2; pass++) {
        ray_runtime_t* rt = ray_runtime_create(0, NULL);
        TEST_ASSERT_NOT_NULL(rt);
        for (int i = 0; i < pass * 7; i++) {
            char name[32];
            int n = snprintf(name, sizeof(name), "self_sym_pad_%d", i);
            ray_sym_intern(name, (size_t)n);
        }
        ray_t* r = ray_eval_str(
            "((fn [n] (first (map (fn [k] (if (== k 0) n (self (- k 1)))) [3]))) 42)");
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I((int)r->type, -RAY_I64);
        TEST_ASSERT_EQ_I((int)r->i64, 42);
        ray_release(r);
        self_ids[pass] = ray_sym_intern("self", 4);
        ray_runtime_destroy(rt);
    }
    /* Guard the premise: with equal IDs a stale cache would go unnoticed. */
    TEST_ASSERT(self_ids[0] != self_ids[1],
                "padding must give \"self\" a different ID in each runtime");
    PASS();
}

/* What a builtin set in one runtime is not there in the next (#2341). */
static test_result_t state_is(const char* expr, const char* want) {
    ray_t* r = ray_eval_str(expr);
    TEST_ASSERT_NOT_NULL(r);
    ray_t* s = ray_fmt(r, 0);
    bool same = s && !RAY_IS_ERR(s) && ray_str_len(s) == strlen(want) && memcmp(ray_str_ptr(s), want, strlen(want)) == 0;
    if (!same) fprintf(stderr, "%s: %.*s, not %s\n", expr, s ? (int)ray_str_len(s) : 0, s ? ray_str_ptr(s) : "", want);
    if (s) ray_release(s);
    if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r);
    TEST_ASSERT(same, "a setting differs");
    PASS();
}
#define STATE_IS(e, w) do { test_result_t t_ = state_is(e, w); if (t_.status != TEST_PASS) return t_; } while (0)
static test_result_t test_settings_per_runtime(void) {
    char log[1024], open[1024], save[2048];
    TEST_PATHF(log, "%s", ray_test_tmp("/tmp/rf_settings_2341"));
    TEST_PATHF(open, "(do (.log.open 'async \"%s\") 1)", log);
    TEST_PATHF(save, "(do (.db.splayed.set \"%s_t/\" (table [v] (list (%% (til 200000) 7))) {compress: true}) "
             "(set D (.db.splayed.get \"%s_t/\")) (count (reverse (at D 'v))) D)", log, log);
    for (int pass = 0; pass < 3; pass++) {
        ray_runtime_t* rt = ray_runtime_create(0, NULL);
        TEST_ASSERT_NOT_NULL(rt);
        TEST_ASSERT_FALSE(ray_interrupted());
        TEST_ASSERT_FALSE(ray_qlog_enabled());
        TEST_ASSERT_EQ_I(ray_enccol_cache_bytes(), 0);
        /* not counting: the first call answers no use of the index */
        STATE_IS("(do (set T (table [k] (list (.idx.hash (% (til 100000) 977))))) (set S (select {from: T where: (== k 5)})) (count S))", "103");
        STATE_IS("(count (.idx.uses T))", "0");
        STATE_IS("(do (set S (select {from: T where: (== k 5)})) (count S))", "103");
        STATE_IS("(at (.sys.querylog.stats) 'next)", "1");
        STATE_IS("(.ipc.txlimit)", "{bytes:268435456 frames:0}");
        STATE_IS("(.ipc.transport)", "auto");
        STATE_IS("(.log.posts)", "0");
        STATE_IS("(at (.log.status) 'open)", "false");
        STATE_IS("(at (.log.status) 'opened_ok)", "false");
        STATE_IS("(nil? (at (.log.status) 'path))", "true");
        STATE_IS("(try (do (.log.purge) 0) (fn [e] 1))", "1");
        STATE_IS("(.sys.join.par.min)", "8193");
        STATE_IS("(count (.sys.querylog))", "0");
        STATE_IS("(count (.sys.prof))", "0");
        STATE_IS("(do (.ipc.txlimit 2097152 7) (.ipc.transport 'tcp) 1)", "1");
        STATE_IS("(do (.log.posts 1) (.sys.join.par.min 65536) (.sys.profile.enable 1) 1)", "1");
        STATE_IS(open, "1");
        STATE_IS("(.sys.querylog.enable 1)", "1");
        ray_qlog_ctx_t qc;
        ray_qlog_begin(&qc);
        ray_qlog_end(&qc, "1", 1, RAY_NULL_OBJ, NULL);
        STATE_IS("(count (.sys.querylog))", "1");
        STATE_IS("(.ipc.txlimit)", "{bytes:2097152 frames:7}");
        STATE_IS("(at (.log.status) 'open)", "true");
        /* a compressed table still held, its column decoded */
        ray_t* held = ray_eval_str(save);
        TEST_ASSERT_FALSE(RAY_IS_ERR(held));
        ray_t* col = ray_table_col_idx(held, 0);
        TEST_ASSERT(col && !RAY_IS_ERR(col), "no column");
        TEST_ASSERT(ray_enccol_cache_bytes() > 0, "the column is not decoded");
        ray_request_interrupt();
        ray_runtime_destroy(rt);
    }
    PASS();
}

/* The membership rule asks whether a head is the name in or not-in itself
 * by symbol id, and those ids belong to the runtime: a sym file loaded
 * before the builtins register moves them.  Over a table with a column
 * named in, an alias of in whose id shares in's mask bit makes the head in
 * ask that question; with an id kept from an earlier runtime it would read
 * the column as hiding in, and (in 1 n) would give one row instead of the
 * membership spread over the rows (#2065). */
static bool member_reinit_round(int64_t* in_id) {
    *in_id = ray_sym_intern("in", 2);
    char alias[32];
    for (int i = 0; i < 4096; i++) {
        int n = snprintf(alias, sizeof(alias), "member_alias_%d", i);
        if (ray_sym_intern(alias, (size_t)n) % 64 == *in_id % 64) break;
    }
    char src[512];
    snprintf(src, sizeof(src),
             "(do (set %s in) (set ui (table [in n] (list [1 2 3] [1 2 3])))"
             " (at (select {r: (in 1 n) from: ui}) 'r))", alias);
    ray_t* r = ray_eval_str(src);
    bool ok = r && !RAY_IS_ERR(r) && r->type == RAY_BOOL && ray_len(r) == 3;
    for (int64_t i = 0; ok && i < 3; i++) ok = ((const uint8_t*)ray_data(r))[i] == 1;
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    return ok;
}
static test_result_t test_member_own_name_per_runtime(void) {
    char* dir = make_tmpdir();
    TEST_ASSERT_NOT_NULL(dir);
    char path[1024];
    TEST_PATHF(path, "%s/pad.sym", dir);
    FILE* f = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    uint32_t magic = 0x4C525453U;  /* STR_LIST_MAGIC */
    int64_t count = 37;
    fwrite(&magic, sizeof(magic), 1, f);
    fwrite(&count, sizeof(count), 1, f);
    for (int64_t i = 0; i < count; i++) {
        char name[32];   /* id 0 is the empty symbol in every runtime */
        uint32_t len = i ? (uint32_t)snprintf(name, sizeof(name), "member_pad_%d", (int)i) : 0;
        fwrite(&len, sizeof(len), 1, f);
        fwrite(name, 1, len, f);
    }
    fclose(f);

    int64_t ids[2];
    bool ok[2];
    for (int pass = 0; pass < 2; pass++) {
        ray_err_t err = RAY_OK;
        ray_runtime_t* rt = pass ? ray_runtime_create_with_sym_err(path, &err)
                                 : ray_runtime_create(0, NULL);
        TEST_ASSERT_NOT_NULL(rt);
        TEST_ASSERT_EQ_I((int)err, (int)RAY_OK);
        ok[pass] = member_reinit_round(&ids[pass]);
        ray_runtime_destroy(rt);
    }
    unlink(path);
    char lock_path[1100];
    TEST_PATHF(lock_path, "%s.lk", path);
    unlink(lock_path);
    (void)ray_test_rm_rf(dir);
    free(dir);
    TEST_ASSERT_TRUE(ids[0] != ids[1]);
    TEST_ASSERT_TRUE(ok[0]);
    TEST_ASSERT_TRUE(ok[1]);
    PASS();
}

/* A lambda written in place whose body calls in is told by the name fn at
 * its head, by symbol id, and that id belongs to the runtime: a sym file
 * loaded before the builtins register moves it.  With an id kept from an
 * earlier runtime the select would not see the lambda, and
 * ((fn [v] (in v s)) 'x) would give one row instead of its twin's
 * membership spread over the rows (#2054). */
static bool in_twin_reinit_round(int64_t* fn_id) {
    *fn_id = ray_sym_intern("fn", 2);
    ray_t* r = ray_eval_str("(at (select {r: ((fn [v] (in v s)) 'x)"
                            " from: (table [s] (list ['x 'b 'ax]))}) 'r)");
    bool ok = r && !RAY_IS_ERR(r) && r->type == RAY_BOOL && ray_len(r) == 3;
    for (int64_t i = 0; ok && i < 3; i++) ok = ((const uint8_t*)ray_data(r))[i] == 1;
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    return ok;
}
static test_result_t test_in_twin_fn_id_per_runtime(void) {
    char* dir = make_tmpdir();
    TEST_ASSERT_NOT_NULL(dir);
    char path[1024];
    TEST_PATHF(path, "%s/pad.sym", dir);
    FILE* f = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    uint32_t magic = 0x4C525453U;  /* STR_LIST_MAGIC */
    int64_t count = 37;
    fwrite(&magic, sizeof(magic), 1, f);
    fwrite(&count, sizeof(count), 1, f);
    for (int64_t i = 0; i < count; i++) {
        char name[32];   /* id 0 is the empty symbol in every runtime */
        uint32_t len = i ? (uint32_t)snprintf(name, sizeof(name), "twin_pad_%d", (int)i) : 0;
        fwrite(&len, sizeof(len), 1, f);
        fwrite(name, 1, len, f);
    }
    fclose(f);

    int64_t ids[2];
    bool ok[2];
    for (int pass = 0; pass < 2; pass++) {
        ray_err_t err = RAY_OK;
        ray_runtime_t* rt = pass ? ray_runtime_create_with_sym_err(path, &err)
                                 : ray_runtime_create(0, NULL);
        TEST_ASSERT_NOT_NULL(rt);
        TEST_ASSERT_EQ_I((int)err, (int)RAY_OK);
        ok[pass] = in_twin_reinit_round(&ids[pass]);
        ray_runtime_destroy(rt);
    }
    unlink(path);
    char lock_path[1100];
    TEST_PATHF(lock_path, "%s.lk", path);
    unlink(lock_path);
    (void)ray_test_rm_rf(dir);
    free(dir);
    TEST_ASSERT_TRUE(ids[0] != ids[1]);
    TEST_ASSERT_TRUE(ok[0]);
    TEST_ASSERT_TRUE(ok[1]);
    PASS();
}

/* A compiled call runs in an exec area its thread's VM owns: the first call
 * allocates it, every outermost call after it reuses it, and the VM frees it
 * when the runtime goes.  A call nested through a builtin (a lambda mapping
 * a lambda) takes a heap block while the area is in use, and an error that
 * unwinds through calls, caught or not, leaves the area free for the next
 * call: that call allocates exactly what the same call did before. */
static int64_t exec_area_allocs(const char* src, int64_t want) {
    ray_mem_stats_t st;
    ray_mem_stats(&st);
    size_t a0 = st.alloc_count;
    ray_t* r = ray_eval_str(src);
    bool ok = r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == want;
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    ray_mem_stats(&st);
    return ok ? (int64_t)(st.alloc_count - a0) : -1;
}
/* Anonymous pool bytes the calling thread's heap holds. */
static int64_t own_heap_anon_pools(void) {
    ray_heap_t* h = ray_tl_heap;
    int64_t n = 0;
    if (h)
        for (uint32_t i = 0; i < h->pool_count; i++)
            if (!h->pools[i].backed) n += (int64_t)BSIZEOF(h->pools[i].pool_order);
    return n;
}
/* Of those, the ones that held no live block of an ended thread's when the
 * thread adopted the heap: the pools a destroy gives back.  A pool that
 * held one stays mapped through the destroy, the heap handed on idle again
 * (#2114); earlier tests in the process leave such blocks. */
static int64_t own_heap_anon_pools_returned(void) {
    ray_heap_t* h = ray_tl_heap;
    int64_t n = 0;
    if (h)
        for (uint32_t i = 0; i < h->pool_count; i++)
            if (!h->pools[i].backed && !h->pools[i].adopted)
                n += (int64_t)BSIZEOF(h->pools[i].pool_order);
    return n;
}
/* Is the block at a in the calling thread's heap's record of the blocks an
 * ended thread left live (#2114)? */
static bool own_heap_records(const void* a) {
    ray_heap_t* h = ray_tl_heap;
    if (!h) return false;
    for (uint64_t k = 0; k < h->adopt_n; k++)
        if (h->adopt_live[k] == (uintptr_t)a) return true;
    return false;
}
static test_result_t exec_area_cycles(bool adopts) {
    /* The worker pool is process-wide: the first kernel that may dispatch
     * creates it (task ring, worker slots, thread table: sys blocks) and
     * every runtime after it reuses it, so it stays when a runtime goes.
     * It is made before the first measurement. */
    (void)ray_test_pool_settle(ray_pool_get());   /* its workers up, their heaps taken */
    for (int pass = 0; pass < 3; pass++) {
        /* A thread with no heap adopts an idle one (a heap an ended thread
         * handed on) with the pools it still has, counted since before this
         * pass, and destroying the runtime unmaps those that hold no block
         * the ended thread left live.  Read before the heap is taken (the
         * adoption's record of such blocks goes with the destroy), then
         * take it, so the pools it brings are known: the runtime must leave
         * exactly the ones it gives back less. */
        int64_t base = ray_heap_anon_committed();
        ray_heap_init();
        int64_t held = own_heap_anon_pools_returned();
        /* the case set up for it: pass 0 takes the idle heap and its pool */
        if (adopts && pass == 0) TEST_ASSERT_TRUE(own_heap_anon_pools() > 0);
        ray_runtime_t* rt = ray_runtime_create(0, NULL);
        TEST_ASSERT_NOT_NULL(rt);
        ray_t* r = ray_eval_str(
            "(do (set f (fn [x] (+ x 1)))"
            "    (set inner (fn [x] (if (== x 3) (+ x 'a) (* x 2))))"
            "    (set outer (fn [v] (sum (map inner v))))"
            "    (set mid (fn [y] (+ (f y) (outer [1 2]))))"
            "    (set nest (fn [v] (sum (map mid v)))) 0)");
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        ray_release(r);
        TEST_ASSERT_TRUE(exec_area_allocs("(f 1)", 2) >= 0);   /* compiles f */
        int64_t d0 = exec_area_allocs("(f 1)", 2);
        int64_t d1 = exec_area_allocs("(f 1)", 2);
        TEST_ASSERT_FMT(d0 >= 0 && d0 == d1, "%lld then %lld allocations", (long long)d0, (long long)d1);
        /* lambda -> map -> lambda -> map -> lambda */
        TEST_ASSERT_TRUE(exec_area_allocs("(nest [1 2 3])", 27) >= 0);
        /* errors unwinding through nested calls, uncaught and caught */
        r = ray_eval_str("(outer [1 2 3])");
        TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
        ray_error_free(r);
        r = ray_eval_str("(nest [5 6])");
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->i64 == 25);
        ray_release(r);
        r = ray_eval_str("(map outer (list [1] [3]))");
        TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
        ray_error_free(r);
        TEST_ASSERT_EQ_I(exec_area_allocs("(try (outer [3]) (fn [e] -1))", -1) >= 0, 1);
        TEST_ASSERT_EQ_I(exec_area_allocs("(f 1)", 2), d0);
        ray_runtime_destroy(rt);
        TEST_ASSERT_FMT(ray_heap_anon_committed() == base - held,
                        "pass %d: %lld bytes left committed",
                        pass, (long long)(ray_heap_anon_committed() - (base - held)));
    }
    PASS();
}
static test_result_t test_vm_exec_area_freed_with_runtime(void) {
    (void)ray_test_pool_settle(ray_pool_get());   /* its workers up, their heaps taken */
    /* Whatever heap an earlier test left this thread is handed on idle and
     * taken back with a fresh record, so the measure does not depend on
     * what that test did with it since (a recorded block it freed itself
     * no longer keeps its pool). */
    ray_heap_abandon();
    return exec_area_cycles(false);
}

/* A heap an ended thread handed on keeps a pool while a block of it is
 * live, and the pool stays counted.  The block is released on this thread,
 * which has no heap, so it is left live (ray_free_block) and the runtime
 * that adopts the heap next keeps its pool through the destroy: memory
 * counted before the pass, which the check must not take for the
 * runtime's own. */
static ray_t* g_idle_heap_blk;
static int64_t g_idle_heap_pools;
static void idle_heap_alloc(void* arg) {
    (void)arg;
    g_idle_heap_blk = ray_vec_new(RAY_I64, 16);
    g_idle_heap_pools = own_heap_anon_pools();
}
static test_result_t test_vm_exec_area_freed_with_adopted_heap(void) {
    /* Workers starting after the thread ends would adopt its heap first. */
    (void)ray_test_pool_settle(ray_pool_get());   /* its workers up, their heaps taken */
    ray_heap_abandon();   /* no heap on this thread: the runtime adopts */
    ray_thread_t t;
    TEST_ASSERT_TRUE(ray_thread_create(&t, idle_heap_alloc, NULL) == RAY_OK);
    TEST_ASSERT_TRUE(ray_thread_join(t) == RAY_OK);
    TEST_ASSERT_NOT_NULL(g_idle_heap_blk);
    /* the ended thread's heap is idle with a counted pool */
    TEST_ASSERT_TRUE(g_idle_heap_pools > 0);
    ray_release(g_idle_heap_blk);   /* no heap here: left live, the pool stays */
    g_idle_heap_blk = NULL;
    return exec_area_cycles(true);
}

/* A block an ended thread made and kept stays valid when a runtime that
 * adopted the thread's idle heap is destroyed: the destroy unmaps the
 * runtime's own pools and every empty one, frees the runtime's blocks in the
 * pool it keeps, and hands the heap on idle again, as the heap stood before
 * the runtime took it (#2114).  Once the block is released, the next
 * runtime to adopt the heap gives the pool back with the rest.  Committed
 * memory is read before the thread takes the heap, so the adoption's record
 * of the live blocks, gone with the destroy, is not counted. */
static ray_t* g_kept_blk;
static void kept_heap_alloc(void* arg) {
    (void)arg;
    g_kept_blk = ray_vec_new(RAY_I64, 16);
    if (!g_kept_blk || RAY_IS_ERR(g_kept_blk)) return;
    for (int64_t i = 0; i < 16; i++) ((int64_t*)ray_data(g_kept_blk))[i] = i * 7;
    g_kept_blk->len = 16;
}
static bool kept_blk_intact(ray_t* v) {
    if (v->len != 16) return false;
    for (int64_t i = 0; i < 16; i++)
        if (((int64_t*)ray_data(v))[i] != i * 7) return false;
    return true;
}
/* A runtime on this thread, from an adopted heap, that allocates and
 * computes and is destroyed. */
static bool adopted_runtime_cycle(void) {
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    if (!rt) return false;
    ray_t* r = ray_eval_str("(do (set big (til 100000)) (set f (fn [x] (+ x 1))) (sum (map f (til 1000))))");
    bool ok = r && !RAY_IS_ERR(r) && r->i64 == 500500;
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    ray_runtime_destroy(rt);
    return ok;
}
static test_result_t test_runtime_destroy_keeps_adopted_live_block(void) {
    (void)ray_test_pool_settle(ray_pool_get());   /* its workers up, their heaps taken */
    ray_heap_abandon();   /* no heap on this thread: the runtime adopts */
    ray_thread_t t;
    TEST_ASSERT_TRUE(ray_thread_create(&t, kept_heap_alloc, NULL) == RAY_OK);
    TEST_ASSERT_TRUE(ray_thread_join(t) == RAY_OK);
    TEST_ASSERT_TRUE(g_kept_blk && !RAY_IS_ERR(g_kept_blk));
    uint64_t recorded = 0;
    for (int pass = 0; pass < 3; pass++) {
        int64_t base = ray_heap_anon_committed();
        ray_heap_init();
        TEST_ASSERT_TRUE(own_heap_anon_pools() > 0);   /* the ended thread's heap */
        TEST_ASSERT_TRUE(own_heap_records(g_kept_blk));
        /* the runtime's own blocks die with it, in the kept pool too: the
         * next adoption records what the ended thread left, no more */
        if (pass == 0) recorded = ray_tl_heap->adopt_n;
        TEST_ASSERT_FMT(ray_tl_heap->adopt_n == recorded, "pass %d: %llu blocks recorded, %llu at first",
                        pass, (unsigned long long)ray_tl_heap->adopt_n, (unsigned long long)recorded);
        TEST_ASSERT_TRUE(adopted_runtime_cycle());
        /* the block, read after the destroy */
        TEST_ASSERT_TRUE(kept_blk_intact(g_kept_blk));
        /* its pool stays, the runtime's own are gone */
        TEST_ASSERT_FMT(ray_heap_anon_committed() == base,
                        "pass %d: %lld bytes left committed",
                        pass, (long long)(ray_heap_anon_committed() - base));
    }
    /* released under a new runtime, which took the heap again */
    int64_t base = ray_heap_anon_committed();
    ray_heap_init();
    /* every pool the heap brings but those an earlier ended thread's blocks
     * keep; the block's own among them when no other such block is in it,
     * as the block is released next */
    int64_t held = own_heap_anon_pools_returned();
    {
        ray_heap_t* h = ray_tl_heap;
        uintptr_t a = (uintptr_t)g_kept_blk;
        for (uint32_t i = 0; i < h->pool_count; i++) {
            uintptr_t pb = (uintptr_t)h->pools[i].base;
            uintptr_t pe = pb + BSIZEOF(h->pools[i].pool_order);
            if (a < pb || a >= pe || !h->pools[i].adopted || h->pools[i].backed) continue;
            uint64_t others = 0;
            for (uint64_t k = 0; k < h->adopt_n; k++)
                if (h->adopt_live[k] >= pb && h->adopt_live[k] < pe && h->adopt_live[k] != a) others++;
            if (others == 0) held += (int64_t)BSIZEOF(h->pools[i].pool_order);
        }
    }
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    TEST_ASSERT_NOT_NULL(rt);
    ray_release(g_kept_blk);
    g_kept_blk = NULL;
    ray_runtime_destroy(rt);
    /* nothing of the heap is live now: the destroy gives back all of it */
    TEST_ASSERT_FMT(ray_heap_anon_committed() == base - held,
                    "%lld bytes left committed",
                    (long long)(ray_heap_anon_committed() - (base - held)));
    PASS();
}

/* The bound of #2114's record: a block the ended thread left, which the
 * adopting runtime frees and allocates again at the same address, reads as
 * the ended thread's.  Its destroy keeps it and its pool mapped (the block
 * reads as written), and runtimes created and destroyed after it keep
 * exactly that pool: committed memory does not grow. */
static test_result_t test_runtime_destroy_adopted_reuse_bounded(void) {
    (void)ray_test_pool_settle(ray_pool_get());   /* its workers up, their heaps taken */
    ray_heap_abandon();
    ray_thread_t t;
    TEST_ASSERT_TRUE(ray_thread_create(&t, kept_heap_alloc, NULL) == RAY_OK);
    TEST_ASSERT_TRUE(ray_thread_join(t) == RAY_OK);
    TEST_ASSERT_TRUE(g_kept_blk && !RAY_IS_ERR(g_kept_blk));
    int64_t base = ray_heap_anon_committed();
    ray_heap_init();
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    TEST_ASSERT_NOT_NULL(rt);
    ray_t* old = g_kept_blk;
    ray_release(g_kept_blk);
    g_kept_blk = NULL;
    ray_t* v = ray_vec_new(RAY_I64, 16);
    TEST_ASSERT_TRUE(v == old);   /* the same address: the corner */
    for (int64_t i = 0; i < 16; i++) ((int64_t*)ray_data(v))[i] = i * 7;
    v->len = 16;
    ray_runtime_destroy(rt);
    TEST_ASSERT_TRUE(kept_blk_intact(v));   /* mapped, as written */
    int64_t kept = ray_heap_anon_committed();
    TEST_ASSERT_TRUE(kept == base);         /* the pool the block is in */
    for (int cycle = 0; cycle < 5; cycle++) {
        ray_heap_init();
        TEST_ASSERT_TRUE(adopted_runtime_cycle());
        TEST_ASSERT_TRUE(kept_blk_intact(v));
        TEST_ASSERT_FMT(ray_heap_anon_committed() == kept,
                        "cycle %d: %lld bytes more committed",
                        cycle, (long long)(ray_heap_anon_committed() - kept));
    }
    PASS();
}

/* A block released on a thread with no heap goes back to its owner, as a
 * release on any other thread does (#2132): onto the foreign list of the
 * heap the ended thread left, which the next thread to take that heap
 * drains.  That thread does not record the block as live, and its
 * runtime's destroy keeps nothing of it. */
static test_result_t test_runtime_heapless_release_returned(void) {
    (void)ray_test_pool_settle(ray_pool_get());   /* its workers up, their heaps taken */
    ray_heap_abandon();
    ray_thread_t t;
    TEST_ASSERT_TRUE(ray_thread_create(&t, kept_heap_alloc, NULL) == RAY_OK);
    TEST_ASSERT_TRUE(ray_thread_join(t) == RAY_OK);
    TEST_ASSERT_TRUE(g_kept_blk && !RAY_IS_ERR(g_kept_blk));
    ray_t* blk = g_kept_blk;
    ray_release(g_kept_blk);   /* no heap on this thread */
    g_kept_blk = NULL;
    ray_heap_init();
    TEST_ASSERT_FALSE(own_heap_records(blk));   /* freed, not live */
    TEST_ASSERT_TRUE(adopted_runtime_cycle());
    ray_heap_init();
    TEST_ASSERT_FALSE(own_heap_records(blk));
    PASS();
}

/* The moment the race below can only hit by chance, held still.  A block
 * an ended thread left, released on another thread, reads a count of 0
 * before it is on any list: ray_release_last took the count to 0 and
 * ray_free_node has not yet stored 1 (#2114).  A destroy that reads it as
 * free unmaps its pool, and the releasing thread then writes into memory
 * that is gone.  The block here is the only one its pool holds and its
 * buddy is free, so nothing but the count could keep that pool. */
#define INFLIGHT_N (((int64_t)1 << 21) - 4)   /* one block of half a pool */
#define INFLIGHT_HOLDS 64
static ray_t*  g_if_blk;
static ray_t*  g_if_hold[INFLIGHT_HOLDS + 1];
static int64_t g_if_nhold;
/* Is blk in one of the n pools the heap had, [b[i], e[i])?  Told by its
 * address, not its pool's header: gcc 12 at -O3, seeing the block just
 * allocated, reads ray_pool_of's header load through it as a write into
 * zero bytes (-Werror=stringop-overflow). */
static bool inflight_in_old_pool(const ray_t* blk, const uintptr_t* b, const uintptr_t* e,
                                 uint32_t n) {
    uintptr_t a = (uintptr_t)blk;
    for (uint32_t i = 0; i < n; i++)
        if (a >= b[i] && a < e[i]) return true;
    return false;
}
static void inflight_alloc(void* arg) {
    (void)arg;
    g_if_nhold = 0;
    g_if_hold[g_if_nhold++] = ray_vec_new(RAY_I64, 16);   /* a pool for the rest */
    /* The heap this thread took may be one earlier tests left, its pools
     * holding their live blocks.  Fill the free halves of the pools it has,
     * so the block lands in a pool of its own. */
    static uintptr_t old_b[RAY_MAX_POOLS], old_e[RAY_MAX_POOLS];
    uint32_t nold = ray_tl_heap->pool_count;
    for (uint32_t i = 0; i < nold; i++) {
        old_b[i] = (uintptr_t)ray_tl_heap->pools[i].base;
        old_e[i] = old_b[i] + BSIZEOF(ray_tl_heap->pools[i].pool_order);
    }
    g_if_blk = NULL;
    while (g_if_nhold <= INFLIGHT_HOLDS) {
        ray_t* v = ray_vec_new(RAY_I64, INFLIGHT_N);
        if (!v || RAY_IS_ERR(v)) return;
        if (!inflight_in_old_pool(v, old_b, old_e, nold)) { g_if_blk = v; break; }
        g_if_hold[g_if_nhold++] = v;
    }
    if (!g_if_blk) return;
    ray_t* buddy = ray_vec_new(RAY_I64, INFLIGHT_N);
    if (!buddy || RAY_IS_ERR(buddy)) return;
    g_if_blk->len = 3;
    ray_release(buddy);
}
static ray_heap_t* g_if_heap;
static size_t      g_if_bytes;
static void inflight_finish(void* arg) {
    (void)arg;
    ray_heap_init();   /* the idle heap the destroy handed on */
    ray_release(g_if_blk);
    for (int64_t i = 0; i < g_if_nhold; i++) ray_release(g_if_hold[i]);
    g_if_blk   = NULL;
    g_if_nhold = 0;
    ray_mem_stats_t st;
    ray_mem_stats(&st);
    g_if_heap  = ray_tl_heap;
    g_if_bytes = st.bytes_allocated;
}
/* A failed run returns before inflight_finish: release what it still
 * holds, up to INFLIGHT_HOLDS + 1 blocks of half a pool and a small one,
 * so the tests after it in this process do not take a heap that holds them.  On a thread with
 * a heap: a release on one with none leaves the block live (#2132). */
static void inflight_teardown(void) {
    if (!g_if_blk && g_if_nhold == 0) return;
    ray_heap_init();
    if (g_if_blk) {
        /* stopped between the two stores: as ray_free_node, then the free */
        if (ray_atomic_load(&g_if_blk->rc) == 0) ray_atomic_store(&g_if_blk->rc, 1);
        ray_release(g_if_blk);
    }
    for (int64_t i = 0; i < g_if_nhold; i++)
        if (g_if_hold[i] && !RAY_IS_ERR(g_if_hold[i])) ray_release(g_if_hold[i]);
    g_if_blk   = NULL;
    g_if_nhold = 0;
}
static test_result_t test_runtime_destroy_adopted_inflight_keeps_pool(void) {
    (void)ray_test_pool_settle(ray_pool_get());   /* its workers up, their heaps taken */
    ray_heap_abandon();
    ray_thread_t t;
    TEST_ASSERT_TRUE(ray_thread_create(&t, inflight_alloc, NULL) == RAY_OK);
    TEST_ASSERT_TRUE(ray_thread_join(t) == RAY_OK);
    TEST_ASSERT_FMT(g_if_blk != NULL, "no fresh pool after %lld half-pool blocks",
                    (long long)(g_if_nhold - 1));
    TEST_ASSERT_TRUE(g_if_blk->len == 3);
    ray_heap_init();
    TEST_ASSERT_TRUE(own_heap_records(g_if_blk));
    /* The setup holds: nothing else recorded in the block's pool. */
    uintptr_t pb = (uintptr_t)ray_pool_of(g_if_blk);
    uintptr_t pe = pb + BSIZEOF(ray_pool_of(g_if_blk)->pool_order);
    int64_t others = 0;
    for (uint64_t k = 0; k < ray_tl_heap->adopt_n; k++) {
        uintptr_t a = ray_tl_heap->adopt_live[k];
        others += a >= pb && a < pe && a != (uintptr_t)g_if_blk;
    }
    TEST_ASSERT_FMT(others == 0, "%lld other recorded blocks in its pool", (long long)others);
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    TEST_ASSERT_NOT_NULL(rt);
    ray_heap_t* held = ray_tl_heap;
    ray_atomic_store(&g_if_blk->rc, 0);   /* mid-release on another thread */
    ray_runtime_destroy(rt);
    TEST_ASSERT_TRUE(g_if_blk->len == 3);  /* its pool is still mapped */
    ray_atomic_store(&g_if_blk->rc, 1);   /* ray_free_node's store, then the free */
    TEST_ASSERT_TRUE(ray_thread_create(&t, inflight_finish, NULL) == RAY_OK);
    TEST_ASSERT_TRUE(ray_thread_join(t) == RAY_OK);
    /* The destroy counted the block in flight as held, so its free takes it
     * off once: the books do not wrap below zero. */
    TEST_ASSERT_TRUE(g_if_heap == held);   /* the heap the destroy handed on */
    TEST_ASSERT_FMT(g_if_bytes < ((size_t)1 << 40), "%zu bytes allocated", g_if_bytes);
    PASS();
}

/* Another thread releases the blocks an ended thread left while the
 * runtime that adopted their heap is destroyed (#2114).  A block on its way
 * to being freed (its count already 0, on no list yet) keeps its pool: the
 * destroy counts a recorded block as gone only when a freelist holds it,
 * so the releasing thread never writes into a pool unmapped under it.  The
 * releases then land on the idle heap's foreign list, and the next thread
 * to take that heap takes them back.
 *
 * The blocks come in buddy pairs, and only the first of each pair is
 * released during the destroy; the second goes after it.  A free merges a
 * block with a buddy whose count reads 0, and one being released reads 0
 * before it is free, so a free next to it can take it while the releasing
 * thread still writes it.  That holds for any free racing a release on
 * another thread, not for the destroy alone (#2133).  With the buddy held
 * live the destroy frees nothing next to a block in flight, so this runs
 * the destroy against real releases, clean under the sanitizers; the
 * moment itself, a pool whose only recorded block is in flight, is held
 * still by the test above. */
#define RACE_PAIRS 256
static ray_t* g_race_a[RACE_PAIRS];
static ray_t* g_race_b[RACE_PAIRS];
static _Atomic int g_race_go;
static void race_alloc(void* arg) {
    (void)arg;
    for (int i = 0; i < RACE_PAIRS; i++) {
        g_race_a[i] = ray_vec_new(RAY_I64, 4);
        g_race_b[i] = ray_vec_new(RAY_I64, 4);
    }
}
static void race_release(void* arg) {
    (void)arg;
    ray_heap_init();      /* its frees go to the owner's foreign list: a
                           * thread with no heap leaves the block */
    ray_rc_sync = true;   /* counts another thread reads: atomic, as a worker's */
    while (atomic_load_explicit(&g_race_go, memory_order_acquire) < 1) {}
    for (int i = RACE_PAIRS; i-- > 0; ) ray_release(g_race_a[i]);
    while (atomic_load_explicit(&g_race_go, memory_order_acquire) < 2) {}
    for (int i = RACE_PAIRS; i-- > 0; ) ray_release(g_race_b[i]);
}
static test_result_t test_runtime_destroy_adopted_release_race(void) {
    (void)ray_test_pool_settle(ray_pool_get());   /* its workers up, their heaps taken */
    for (int iter = 0; iter < 16; iter++) {
        ray_heap_abandon();
        ray_thread_t t;
        TEST_ASSERT_TRUE(ray_thread_create(&t, race_alloc, NULL) == RAY_OK);
        TEST_ASSERT_TRUE(ray_thread_join(t) == RAY_OK);
        for (int i = 0; i < RACE_PAIRS; i++)
            TEST_ASSERT_TRUE(g_race_a[i] && !RAY_IS_ERR(g_race_a[i]) &&
                             g_race_b[i] && !RAY_IS_ERR(g_race_b[i]));
        ray_heap_init();
        ray_runtime_t* rt = ray_runtime_create(0, NULL);
        TEST_ASSERT_NOT_NULL(rt);
        atomic_store_explicit(&g_race_go, 0, memory_order_relaxed);
        ray_thread_t r;
        TEST_ASSERT_TRUE(ray_thread_create(&r, race_release, NULL) == RAY_OK);
        atomic_store_explicit(&g_race_go, 1, memory_order_release);
        ray_runtime_destroy(rt);
        atomic_store_explicit(&g_race_go, 2, memory_order_release);
        TEST_ASSERT_TRUE(ray_thread_join(r) == RAY_OK);
    }
    PASS();
}

/* A heap that adopted an ended thread's blocks and is merged into another
 * (ray_heap_merge) brings its record along: the destroy of the heap it
 * joined keeps the block, as its own destroy would have (#2114). */
static test_result_t test_runtime_merge_carries_adopted_record(void) {
    (void)ray_test_pool_settle(ray_pool_get());   /* its workers up, their heaps taken */
    ray_heap_abandon();
    ray_thread_t t;
    TEST_ASSERT_TRUE(ray_thread_create(&t, kept_heap_alloc, NULL) == RAY_OK);
    TEST_ASSERT_TRUE(ray_thread_join(t) == RAY_OK);
    TEST_ASSERT_TRUE(g_kept_blk && !RAY_IS_ERR(g_kept_blk));
    ray_heap_init();                       /* takes the ended thread's heap */
    ray_heap_t* adopted = ray_tl_heap;
    TEST_ASSERT_TRUE(own_heap_records(g_kept_blk));
    ray_heap_set_tl(NULL);
    ray_heap_init();                       /* another heap for this thread */
    TEST_ASSERT_TRUE(ray_tl_heap != adopted);
    ray_heap_push_pending(adopted);
    ray_heap_drain_pending();              /* merged into it */
    TEST_ASSERT_TRUE(own_heap_records(g_kept_blk));
    ray_runtime_t* rt = ray_runtime_create(0, NULL);
    TEST_ASSERT_NOT_NULL(rt);
    ray_runtime_destroy(rt);
    TEST_ASSERT_TRUE(kept_blk_intact(g_kept_blk));
    ray_heap_init();   /* released on a thread with no heap, it would be left */
    ray_release(g_kept_blk);
    g_kept_blk = NULL;
    PASS();
}

/* Sym file whose stat st_size exceeds half of physical RAM must trigger the
 * pre-flight OOM guard and surface RAY_ERR_OOM through out_sym_err.
 * We use ftruncate to create a SPARSE file (no backing bytes), sized from
 * the same total physical RAM the runtime detects so it lands just over the
 * half-RAM ceiling on any host — and stays ~RAM-sized (~tens of GB), well
 * under every real filesystem's max-file limit.  The earlier fixed 4 EB
 * (1<<62) size exceeded ext4's 16 TB cap → EFBIG → the test silently skipped
 * on every Linux dev/CI host. */
static test_result_t test_create_with_sym_oversized_file(void) {
    char* dir = make_tmpdir();
    TEST_ASSERT_NOT_NULL(dir);

    /* Mirror runtime.c's guard: total physical RAM.  half + 1 MB just trips
     * the > total_ram/2 guard.  Sparse, so those bytes are never backed and
     * the pre-flight stat check short-circuits before any read. */
    long pages = sysconf(_SC_PHYS_PAGES);
    long psize = sysconf(_SC_PAGE_SIZE);
    TEST_ASSERT((pages) > (0), "sysconf(_SC_PHYS_PAGES)");
    TEST_ASSERT((psize) > (0), "sysconf(_SC_PAGE_SIZE)");
    int64_t total_ram = (int64_t)((double)pages * (double)psize);
    off_t huge = (off_t)(total_ram / 2 + (1 << 20));

    char path[1024];
    TEST_PATHF(path, "%s/huge.sym", dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    TEST_ASSERT((fd) >= (0), "fd >= 0");
    int rc = ftruncate(fd, huge);
    close(fd);
    /* A ~RAM-sized sparse ftruncate succeeds on every mainstream FS; a
     * failure here is a genuine, hard error, not a reason to skip. */
    TEST_ASSERT_EQ_I(rc, 0);

    ray_err_t err = RAY_OK;
    ray_runtime_t* rt = ray_runtime_create_with_sym_err(path, &err);
    TEST_ASSERT_NOT_NULL(rt);
    TEST_ASSERT_EQ_I((int)err, (int)RAY_ERR_OOM);

    ray_runtime_destroy(rt);
    unlink(path);
    (void)ray_test_rm_rf(dir);
    free(dir);
    PASS();
}

/* Test bodies run in a row in one process, as a worker of the suite runs
 * them: each must leave the thread and its heap in a state the next can
 * start from.  These orders failed every time once, a test's state
 * reaching the next (#2114): the exec-area measure counted a pool whose
 * recorded block the merge test had freed since, and the next order hands
 * the streaming test a block an earlier test wrote. */
#define RUNTIME_STEP(f) do { test_result_t r_ = (f)(); if (r_.status != TEST_PASS) return r_; } while (0)
static test_result_t test_runtime_merge_then_exec_area(void) {
    RUNTIME_STEP(test_runtime_merge_carries_adopted_record);
    RUNTIME_STEP(test_vm_exec_area_freed_with_runtime);
    PASS();
}
/* The adoption tests whose state the exec test that runs this follows
 * (test_exec.c). */
test_result_t ray_test_runtime_adoption_steps(void);
test_result_t ray_test_runtime_adoption_steps(void) {
    RUNTIME_STEP(test_runtime_destroy_adopted_reuse_bounded);
    RUNTIME_STEP(test_runtime_merge_carries_adopted_record);
    RUNTIME_STEP(test_create_with_sym_oversized_file);
    PASS();
}

/* ---- OOM sentinel correctness ---------------------------------------
 *
 * RAY_OOM_OBJ is the static fallback ray_error returns when its own
 * ray_alloc fails (deep OOM).  It must satisfy three contracts:
 *   1. RAY_IS_ERR(RAY_OOM_OBJ) == true        — upstream guards work
 *   2. ray_err_code(RAY_OOM_OBJ) == "oom"     — diagnostics work
 *   3. ray_error_free(RAY_OOM_OBJ) is a no-op — won't corrupt the heap
 * Without all three, deep OOM regresses to silent NULL or a free-of-BSS
 * crash. */
static test_result_t test_oom_sentinel_is_well_formed(void) {
    TEST_ASSERT_NOT_NULL(RAY_OOM_OBJ);
    TEST_ASSERT_TRUE(RAY_IS_ERR(RAY_OOM_OBJ));
    const char* code = ray_err_code(RAY_OOM_OBJ);
    TEST_ASSERT_NOT_NULL(code);
    TEST_ASSERT_EQ_I(strcmp(code, "oom"), 0);

    /* Must not corrupt anything when "freed" — the sentinel lives in BSS
     * and is shared by every deep-OOM caller; any one freeing it would
     * unlink the shared object. */
    ray_error_free(RAY_OOM_OBJ);
    /* Re-check: still well-formed after a "free" attempt. */
    TEST_ASSERT_TRUE(RAY_IS_ERR(RAY_OOM_OBJ));
    TEST_ASSERT_EQ_I(strcmp(ray_err_code(RAY_OOM_OBJ), "oom"), 0);
    PASS();
}

/* The default anon watermark is the RAM this process may actually use:
 * physical RAM, capped by a container / cgroup limit when one is set
 * (#688).  It must be positive and never above physical RAM, and the heap's
 * default watermark must resolve to it less the page-cache room: a quarter,
 * at least 3 GiB, at most half (#712). */
static test_result_t test_ram_limit_caps_total_ram(void) {
    ray_err_t err = RAY_OK;
    ray_runtime_t* rt = ray_runtime_create_with_sym_err(NULL, &err);
    TEST_ASSERT_NOT_NULL(rt);
    int64_t phys  = ray_sys_total_ram();
    int64_t limit = ray_sys_ram_limit();
    TEST_ASSERT(phys > 0, "physical RAM detected");
    TEST_ASSERT(limit > 0, "ram limit detected");
    TEST_ASSERT(limit <= phys, "ram limit never exceeds physical RAM");
    int64_t cg = ray_os_cgroup_mem_limit();
    TEST_ASSERT_EQ_I(limit, (cg > 0 && cg < phys) ? cg : phys);
    int64_t previous = ray_heap_anon_watermark();
    ray_heap_set_anon_watermark(0);                /* 0 = default */
    int64_t room = limit / 4;
    if (room < (INT64_C(3) << 30)) room = INT64_C(3) << 30;
    if (room > limit / 2) room = limit / 2;
    int64_t want = limit - room;
    TEST_ASSERT_EQ_I(ray_heap_anon_watermark(), want);
    ray_heap_set_anon_watermark(previous == want ? 0 : previous);
    ray_runtime_destroy(rt);
    PASS();
}

/* ---- sock.c coverage helpers ---------------------------------------- */

/* ray_sock_close must silently ignore RAY_INVALID_SOCK without crashing.
 * Covers the early-return region at line 180 of sock.c. */
static test_result_t test_sock_close_invalid(void) {
    ray_sock_close(RAY_INVALID_SOCK);   /* must not crash */
    ray_sock_close(RAY_INVALID_SOCK);   /* idempotent */
    PASS();
}

/* ray_sock_listen with a port already in the LISTEN state must fail and
 * return RAY_INVALID_SOCK (EADDRINUSE bind path, lines 65-67 of sock.c).
 *
 * We occupy the port with a raw socket that has SO_REUSEPORT disabled
 * (never set) and is actively listening.  ray_sock_listen sets
 * SO_REUSEADDR on its own socket which allows rebinding a TIME_WAIT
 * address but NOT a currently-listening one when SO_REUSEPORT is absent.
 * Using INADDR_ANY (same as ray_sock_listen) ensures the conflict. */
static test_result_t test_sock_listen_bind_fails_eaddrinuse(void) {
    int raw = socket(AF_INET, SOCK_STREAM, 0);
    TEST_ASSERT(raw >= 0, "raw socket");
    /* Do NOT set SO_REUSEPORT — leave the port exclusively owned. */

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = 0; /* OS assigns */
    TEST_ASSERT(bind(raw, (struct sockaddr*)&addr, sizeof(addr)) == 0, "first bind");
    TEST_ASSERT(listen(raw, 1) == 0, "first listen");

    socklen_t alen = sizeof(addr);
    getsockname(raw, (struct sockaddr*)&addr, &alen);
    uint16_t port = ntohs(addr.sin_port);

    /* ray_sock_listen sets SO_REUSEADDR but NOT SO_REUSEPORT, so binding
     * INADDR_ANY on a port already in LISTEN must return EADDRINUSE. */
    ray_sock_t srv = ray_sock_listen(port);

    close(raw);

    TEST_ASSERT_EQ_I((int)srv, (int)RAY_INVALID_SOCK);
    PASS();
}

#ifndef RAY_OS_WINDOWS
/* A listener of our own on addr (host order) and a port the kernel picks,
 * with SO_REUSEADDR as most servers set it.  Its fd, or -1. */
static int sock_raw_listener(uint32_t addr, uint16_t* port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family      = AF_INET;
    sa.sin_addr.s_addr = htonl(addr);
    socklen_t alen = sizeof(sa);
    if (bind(fd, (struct sockaddr*)&sa, sizeof(sa)) < 0 || listen(fd, 8) < 0 ||
        getsockname(fd, (struct sockaddr*)&sa, &alen) < 0) {
        close(fd);
        return -1;
    }
    *port = ntohs(sa.sin_port);
    return fd;
}

/* A blocking connection to 127.0.0.1:port.  Its fd, or -1. */
static int sock_raw_client(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family      = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port        = htons(port);
    if (connect(fd, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static uint16_t sock_port_of(int fd) {
    struct sockaddr_in sa;
    socklen_t alen = sizeof(sa);
    memset(&sa, 0, sizeof(sa));
    if (getsockname(fd, (struct sockaddr*)&sa, &alen) < 0) return 0;
    return ntohs(sa.sin_port);
}
#endif

/* A specific address on a port another socket listens on through the
 * wildcard is in use: the listen fails with EADDRINUSE.  On macOS
 * SO_REUSEADDR alone let it bind, and the two split the clients (#2612). */
static test_result_t test_sock_listen_refused_under_wildcard(void) {
#ifdef RAY_OS_WINDOWS
    SKIP("POSIX sockets");
#else
    uint16_t port = 0;
    int raw = sock_raw_listener(INADDR_ANY, &port);
    TEST_ASSERT(raw >= 0, "wildcard listener");
    ray_sock_t srv = ray_sock_listen_at("127.0.0.1", port);
    int err = errno;
    if (srv != RAY_INVALID_SOCK) ray_sock_close(srv);
    close(raw);
    TEST_ASSERT(srv == RAY_INVALID_SOCK, "127.0.0.1 bound under a wildcard listener");
    TEST_ASSERT_EQ_I(err, EADDRINUSE);
    PASS();
#endif
}

/* The reverse order: the wildcard on a port a specific address listens on
 * is in use too (#2612). */
static test_result_t test_sock_listen_wildcard_refused_under_specific(void) {
#ifdef RAY_OS_WINDOWS
    SKIP("POSIX sockets");
#else
    uint16_t port = 0;
    int raw = sock_raw_listener(INADDR_LOOPBACK, &port);
    TEST_ASSERT(raw >= 0, "127.0.0.1 listener");
    ray_sock_t srv = ray_sock_listen(port);
    int err = errno;
    if (srv != RAY_INVALID_SOCK) ray_sock_close(srv);
    close(raw);
    TEST_ASSERT(srv == RAY_INVALID_SOCK, "wildcard bound under a 127.0.0.1 listener");
    TEST_ASSERT_EQ_I(err, EADDRINUSE);
    PASS();
#endif
}

#ifndef RAY_OS_WINDOWS
/* Whether a socket that is not a connection holds port on 127.0.0.1 or the
 * wildcard: a bind with SO_REUSEADDR there is refused. */
static bool sock_port_held(uint16_t port) {
    uint32_t addrs[2] = { INADDR_LOOPBACK, INADDR_ANY };
    bool held = false;
    for (int i = 0; i < 2 && !held; i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) continue;
        int yes = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family      = AF_INET;
        sa.sin_addr.s_addr = htonl(addrs[i]);
        sa.sin_port        = htons(port);
        held = bind(fd, (struct sockaddr*)&sa, sizeof(sa)) < 0 && errno == EADDRINUSE;
        close(fd);
    }
    return held;
}

/* One restart: listen on host, take a connection, close the listener (and,
 * when closed, the connection, server side first so the server's end sits
 * in TIME_WAIT), then listen on the same port again.  NULL when the second
 * listen succeeds and takes a new client, else what went wrong, with *err
 * the errno of a refused second listen and *taken set when another socket
 * holds the port by then: once the listener is closed, the kernel may hand
 * the port to another process's bind to port 0 (another test worker's),
 * and the refusal is then right. */
static const char* sock_restart_case(const char* host, bool closed,
                                     int* err, bool* taken) {
    const char* why = NULL;
    *err = 0;
    *taken = false;
    int cli = -1, cli2 = -1;
    ray_sock_t conn = RAY_INVALID_SOCK, conn2 = RAY_INVALID_SOCK;
    ray_sock_t srv2 = RAY_INVALID_SOCK;

    ray_sock_t srv = ray_sock_listen_at(host, 0);
    if (srv == RAY_INVALID_SOCK) return "first listen";
    uint16_t port = sock_port_of((int)srv);
    if (port == 0) { why = "first listen's port"; goto out; }
    cli = sock_raw_client(port);
    if (cli < 0) { why = "first connect"; goto out; }
    conn = ray_sock_accept(srv);
    if (conn == RAY_INVALID_SOCK) { why = "first accept"; goto out; }
    if (closed) {
        ray_sock_close(conn);
        conn = RAY_INVALID_SOCK;
        char b;
        if (recv(cli, &b, 1, 0) != 0) { why = "client saw no EOF"; goto out; }
        close(cli);
        cli = -1;
    }
    ray_sock_close(srv);
    srv = RAY_INVALID_SOCK;

#ifdef RAY_OS_MACOS
    /* The old connection must still hold the port against a bind without
     * SO_REUSEADDR, or this would not test the rebind after a refusal. */
    {
        int probe = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family      = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port        = htons(port);
        int rc = probe < 0 ? 0 : bind(probe, (struct sockaddr*)&sa, sizeof(sa));
        int err = errno;
        if (probe >= 0) close(probe);
        if (probe < 0 || rc == 0 || err != EADDRINUSE) {
            why = "the old connection did not hold the port";
            goto out;
        }
    }
#endif

    srv2 = ray_sock_listen_at(host, port);
    if (srv2 == RAY_INVALID_SOCK) {
        *err = errno;
        *taken = *err == EADDRINUSE && sock_port_held(port);
        why = "listen right after a restart";
        goto out;
    }
    cli2 = sock_raw_client(port);
    if (cli2 < 0) { why = "connect after the restart"; goto out; }
    conn2 = ray_sock_accept(srv2);
    if (conn2 == RAY_INVALID_SOCK) why = "accept after the restart";

out:
    if (conn2 != RAY_INVALID_SOCK) ray_sock_close(conn2);
    if (cli2 >= 0) close(cli2);
    if (srv2 != RAY_INVALID_SOCK) ray_sock_close(srv2);
    if (conn != RAY_INVALID_SOCK) ray_sock_close(conn);
    if (cli >= 0) close(cli);
    if (srv != RAY_INVALID_SOCK) ray_sock_close(srv);
    return why;
}
#endif

/* A restarted server listens again at once: the connections the old one
 * left behind, still open or in TIME_WAIT, do not hold the port against
 * it, on a specific address or the wildcard (#2612). */
static test_result_t test_sock_listen_rebinds_over_old_connections(void) {
#ifdef RAY_OS_WINDOWS
    SKIP("POSIX sockets");
#else
    const char* hosts[2] = { "127.0.0.1", NULL };
    for (int h = 0; h < 2; h++) {
        for (int closed = 0; closed < 2; closed++) {
            /* A port another socket took meanwhile is tried again on a
             * fresh one, a few times. */
            for (int attempt = 1; ; attempt++) {
                int err;
                bool taken;
                const char* why = sock_restart_case(hosts[h], closed != 0, &err, &taken);
                if (!why) break;
                if (!taken || attempt == 5)
                    FAILF("%s (host %s, connection %s, attempt %d, errno %d%s)",
                          why, hosts[h] ? hosts[h] : "*",
                          closed ? "closed" : "open", attempt, err,
                          taken ? ", port taken by another socket" : "");
            }
        }
    }
    PASS();
#endif
}

#ifdef RAY_OS_MACOS
static void* sock_close_soon(void* arg) {
    struct timespec ts = { 0, 500000 };     /* 0.5 ms */
    nanosleep(&ts, NULL);
    close(*(int*)arg);
    return NULL;
}
#endif

/* On macOS a listen refused at first (here by a socket bound to the
 * wildcard) is bound again with SO_REUSEADDR and the overlap probed.  Two
 * processes doing that at once for different addresses of one port see
 * each other's probe, a socket bound to the wildcard for microseconds; a
 * probe hit is checked again 1, 2 and 3 ms later, so a holder gone within
 * that does not refuse the listen.  Here the holder is released 0.5 ms
 * after the listen starts.  Measured on a 12-core Mac, idle and with every
 * core twice oversubscribed, 30 rounds of 20: with the re-checks 18 to 20
 * listens of 20 were taken, without them 0 to 2; at least 10 must be. */
static test_result_t test_sock_listen_outlasts_a_transient_probe(void) {
#ifndef RAY_OS_MACOS
    SKIP("the probe fallback is macOS only");
#else
    int taken = 0;
    for (int i = 0; i < 20; i++) {
        int holder = socket(AF_INET, SOCK_STREAM, 0);
        TEST_ASSERT(holder >= 0, "holder socket");
        int yes = 1;
        setsockopt(holder, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family      = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_ANY);
        socklen_t alen = sizeof(sa);
        if (bind(holder, (struct sockaddr*)&sa, sizeof(sa)) < 0 ||
            getsockname(holder, (struct sockaddr*)&sa, &alen) < 0) {
            close(holder);
            FAIL("holder bind");
        }
        uint16_t port = ntohs(sa.sin_port);
        pthread_t t;
        if (pthread_create(&t, NULL, sock_close_soon, &holder) != 0) {
            close(holder);
            FAIL("pthread_create");
        }
        ray_sock_t srv = ray_sock_listen_at("127.0.0.1", port);
        pthread_join(t, NULL);
        if (srv != RAY_INVALID_SOCK) {
            taken++;
            ray_sock_close(srv);
        }
    }
    TEST_ASSERT_FMT(taken >= 10, "a holder gone after 0.5 ms refused %d of 20 listens",
                    20 - taken);
    PASS();
#endif
}

/* ray_sock_connect with an unresolvable hostname must return
 * RAY_INVALID_SOCK (getaddrinfo failure region, line 100 of sock.c). */
static test_result_t test_sock_connect_bad_host(void) {
    /* .invalid TLD is IANA-reserved to never resolve. */
    ray_sock_t fd = ray_sock_connect("this.host.is.invalid", 9999, 500);
    TEST_ASSERT_EQ_I((int)fd, (int)RAY_INVALID_SOCK);
    PASS();
}

/* ray_sock_connect with timeout_ms == 0 must take the else-branch of the
 * "if (timeout_ms > 0)" guard (line 110 of sock.c).  We connect to a
 * listener on localhost so the connect itself succeeds and we exercise
 * the code past that branch. */
static test_result_t test_sock_connect_no_timeout(void) {
    ray_sock_t srv = ray_sock_listen(0);
    if (srv == RAY_INVALID_SOCK) SKIP("could not open listen socket");

    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    getsockname((int)srv, (struct sockaddr*)&addr, &alen);
    uint16_t port = ntohs(addr.sin_port);

    /* timeout_ms == 0: must NOT enter the timeout-setup block */
    ray_sock_t client = ray_sock_connect("127.0.0.1", port, 0);

    ray_sock_close(srv);
    if (client != RAY_INVALID_SOCK) ray_sock_close(client);
    TEST_ASSERT((int)client != (int)RAY_INVALID_SOCK, "connect with timeout=0 should succeed");
    PASS();
}

/* ─── system.c (sys_*) builtin coverage (S8) ───────────────── */

static int eval_eq(const char* src, const char* expected) {
    ray_t* le = ray_eval_str(src);
    if (!le || RAY_IS_ERR(le)) { if (le) ray_error_free(le); return 0; }
    ray_t* re = ray_eval_str(expected);
    if (!re || RAY_IS_ERR(re)) { ray_release(le); if (re) ray_error_free(re); return 0; }
    ray_t* ls = ray_fmt(le, 0);
    ray_t* rs = ray_fmt(re, 0);
    int same = ls && rs && ray_str_len(ls) == ray_str_len(rs) &&
               memcmp(ray_str_ptr(ls), ray_str_ptr(rs), ray_str_len(rs)) == 0;
    if (ls) ray_release(ls);
    if (rs) ray_release(rs);
    ray_release(le);
    ray_release(re);
    return same;
}

static int eval_err(const char* src, const char* substr) {
    ray_t* le = ray_eval_str(src);
    if (!le || !RAY_IS_ERR(le)) { if (le) ray_release(le); return 0; }
    ray_t* s = ray_fmt(le, 0);
    int hit = s && ray_str_ptr(s) && strstr(ray_str_ptr(s), substr) != NULL;
    if (s) ray_release(s);
    ray_error_free(le);
    return hit;
}

static void sys_setup(void)    { ray_runtime_create(0, NULL); }
static void sys_teardown(void) { ray_runtime_destroy(__RUNTIME); }

/* Variant that also wires up a poll loop — required by .time.timer.*
 * tests, since `ray_runtime_create` doesn't allocate one (only main.c
 * does in production).  Without it, .time.timer.set returns
 * `"no poll loop active"`. */
static ray_poll_t* g_test_poll = NULL;
static void sys_setup_with_poll(void) {
    ray_runtime_create(0, NULL);
    g_test_poll = ray_poll_create();
    ray_runtime_set_poll(g_test_poll);
}
static void sys_teardown_with_poll(void) {
    ray_runtime_set_poll(NULL);
    if (g_test_poll) ray_poll_destroy(g_test_poll);
    g_test_poll = NULL;
    ray_runtime_destroy(__RUNTIME);
}

static test_result_t test_syscov_eval_builtin(void) {
    /* (eval (parse "42")) -> 42 */
    TEST_ASSERT_TRUE(eval_eq("(eval (parse \"42\"))", "42"));
    /* parse type error: non-string */
    TEST_ASSERT_TRUE(eval_err("(parse 99)", "type"));
    /* parse domain error: NULL src shouldn't happen via normal path but
     * the identity path (parse a valid string) must work */
    TEST_ASSERT_TRUE(eval_eq("(parse \"true\")", "(parse \"true\")"));
    PASS();
}

/* quote special form (ray_quote_fn) */
static test_result_t test_syscov_quote(void) {
    /* (quote 42) -> 42 unevaluated */
    TEST_ASSERT_TRUE(eval_eq("(quote 42)", "42"));
    /* (quote (+ 1 2)) -> unevaluated list, not 3 */
    ray_t* r = ray_eval_str("(quote (+ 1 2))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    /* quote with zero args -> domain error */
    TEST_ASSERT_TRUE(eval_err("(quote)", "domain"));
    PASS();
}

/* return builtin (ray_return_fn) — runtime variadic + compiled early-exit */
static test_result_t test_syscov_return(void) {
    /* ── Runtime builtin path (no enclosing compiled lambda) ── */
    TEST_ASSERT_TRUE(eval_eq("(return 7)", "7"));
    TEST_ASSERT_TRUE(eval_eq("(return \"hello\")", "\"hello\""));
    {
        ray_t* r = ray_eval_str("(return)");
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_TRUE(RAY_IS_NULL(r));
        ray_release(r);
    }
    TEST_ASSERT_TRUE(eval_err("(return 1 2)", "domain"));

    /* ── Compile-time early-return inside (fn ...) ── */
    /* Plain early return overrides trailing expressions. */
    TEST_ASSERT_TRUE(eval_eq("((fn [] (return 7) 99))", "7"));
    /* Zero-arg form returns null. */
    {
        ray_t* r = ray_eval_str("((fn [] (return)))");
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_TRUE(RAY_IS_NULL(r));
        ray_release(r);
    }
    /* Early return from a conditional branch. */
    TEST_ASSERT_TRUE(eval_eq("((fn [x] (if (> x 0) (return 1)) 0) 5)",  "1"));
    TEST_ASSERT_TRUE(eval_eq("((fn [x] (if (> x 0) (return 1)) 0) -1)", "0"));
    /* return inside (try ...) — must emit OP_TRAP_END before OP_RET. */
    TEST_ASSERT_TRUE(eval_eq("((fn [] (try (return 42) (fn [e] e))))", "42"));
    /* return inside nested (try ...) — must emit two OP_TRAP_ENDs. */
    TEST_ASSERT_TRUE(eval_eq(
        "((fn [] (try (try (return 42) (fn [e] e)) (fn [e] e))))", "42"));
    /* (return) nested in a partially-evaluated expression — must return
     * null rather than the stale 1 already on the stack when OP_RET fires. */
    {
        ray_t* r = ray_eval_str("((fn [] (+ 1 (return))))");
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_TRUE(RAY_IS_NULL(r));
        ray_release(r);
    }
    /* return bound to a local and called as a value still hits the
     * variadic builtin (identity for one arg). Note: (map return xs)
     * is not viable here — call_fn1 doesn't dispatch RAY_VARY, which
     * is a pre-existing limitation across all vary builtins, not
     * something introduced by this change. */
    TEST_ASSERT_TRUE(eval_eq("((fn [] (let f return) (f 7)))", "7"));

    PASS();
}

/* runtime sys_args storage: set/get round-trips, destroy releases it */
static test_result_t test_sys_args_storage(void) {
    /* unset → NULL */
    TEST_ASSERT_NULL(ray_runtime_get_sys_args());

    /* build a tiny dict, store it, read it back (same pointer) */
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 1);
    int64_t s = ray_sym_intern("k", 1);
    keys = ray_vec_append(keys, &s);
    ray_t* vals = ray_list_new(1);
    ray_t* one = ray_i64(1);
    vals = ray_list_append(vals, one); ray_release(one);
    ray_t* d = ray_dict_new(keys, vals);

    ray_runtime_set_sys_args(d);                 /* runtime takes ownership */
    TEST_ASSERT_EQ_PTR(ray_runtime_get_sys_args(), d);
    /* teardown (ray_runtime_destroy) must release it without leaking */
    PASS();
}

/* helper: fetch a top-level value from a built args dict (owned) */
static ray_t* args_top(ray_t* d, const char* name) {
    ray_t* k = ray_sym(ray_sym_intern(name, strlen(name)));
    ray_t* v = ray_dict_get(d, k);
    ray_release(k);
    return v;
}

static test_result_t test_build_sys_args_defaults(void) {
    char* argv[] = { "rayforce" };
    ray_t* d = ray_build_sys_args(1, argv);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQ_I(d->type, RAY_DICT);

    ray_t* port = args_top(d, "port");
    TEST_ASSERT_EQ_I(port->type, -RAY_I64);
    TEST_ASSERT_EQ_I(port->i64, 0);
    ray_release(port);

    ray_t* cores = args_top(d, "cores");
    TEST_ASSERT_EQ_I(cores->type, -RAY_I64);
    TEST_ASSERT_EQ_I(cores->i64, 0);
    ray_release(cores);

    ray_t* timeit = args_top(d, "timeit");
    TEST_ASSERT_EQ_I(timeit->type, -RAY_BOOL);
    TEST_ASSERT_EQ_I(timeit->b8, 0);
    ray_release(timeit);

    ray_t* file = args_top(d, "file");
    TEST_ASSERT_EQ_I(file->type, -RAY_STR);
    TEST_ASSERT_EQ_I(ray_str_len(file), 0);
    ray_release(file);

    ray_t* user = args_top(d, "user");
    TEST_ASSERT_EQ_I(user->type, RAY_DICT);
    TEST_ASSERT_EQ_I(ray_dict_len(user), 0);
    ray_release(user);

    ray_release(d);
    PASS();
}

static test_result_t test_build_sys_args_flags_and_user(void) {
    char* argv[] = { "rayforce", "-p", "5000", "-c", "4", "-i",
                     "--", "-opt", "123", "--verbose", "--name", "ray" };
    ray_t* d = ray_build_sys_args(12, argv);

    ray_t* port = args_top(d, "port");
    TEST_ASSERT_EQ_I(port->type, -RAY_I64);
    TEST_ASSERT_EQ_I(port->i64, 5000);
    ray_release(port);

    ray_t* cores = args_top(d, "cores");
    TEST_ASSERT_EQ_I(cores->i64, 4);
    ray_release(cores);

    ray_t* inter = args_top(d, "interactive");
    TEST_ASSERT_EQ_I(inter->type, -RAY_BOOL);
    TEST_ASSERT_EQ_I(inter->b8, 1);
    ray_release(inter);

    ray_t* user = args_top(d, "user");
    TEST_ASSERT_EQ_I(user->type, RAY_DICT);
    TEST_ASSERT_EQ_I(ray_dict_len(user), 3);     /* opt, verbose, name */

    ray_t* ko = ray_sym(ray_sym_intern("opt", 3));
    ray_t* vo = ray_dict_get(user, ko);
    TEST_ASSERT_EQ_I(vo->type, -RAY_STR);
    TEST_ASSERT_EQ_I(strcmp(ray_str_ptr(vo), "123"), 0);
    ray_release(vo); ray_release(ko);

    ray_t* kv = ray_sym(ray_sym_intern("verbose", 7));
    ray_t* vv = ray_dict_get(user, kv);
    TEST_ASSERT_EQ_I(vv->type, -RAY_STR);
    TEST_ASSERT_EQ_I(ray_str_len(vv), 0);         /* bare flag → "" */
    ray_release(vv); ray_release(kv);

    ray_release(user);
    ray_release(d);
    PASS();
}

static test_result_t test_build_sys_args_edges(void) {
    /* adjacent flags, dup key (last wins), no auth leakage */
    char* argv[] = { "rayforce", "-u", "secret",
                     "--", "-a", "-b", "-k", "v1", "-k", "v2" };
    ray_t* d = ray_build_sys_args(10, argv);

    ray_t* auth = args_top(d, "auth");
    TEST_ASSERT_NULL(auth);

    ray_t* user = args_top(d, "user");
    TEST_ASSERT_EQ_I(ray_dict_len(user), 3);      /* a, b, k */

    ray_t* ka = ray_sym(ray_sym_intern("a", 1));
    ray_t* va = ray_dict_get(user, ka);
    TEST_ASSERT_EQ_I(ray_str_len(va), 0);          /* -a -b → a:"" */
    ray_release(va); ray_release(ka);

    ray_t* kk = ray_sym(ray_sym_intern("k", 1));
    ray_t* vk = ray_dict_get(user, kk);
    TEST_ASSERT_EQ_I(strcmp(ray_str_ptr(vk), "v2"), 0);  /* last wins */
    ray_release(vk); ray_release(kk);

    ray_release(user);
    ray_release(d);
    PASS();
}

static test_result_t test_build_sys_args_mem_flag(void) {
    char* cases[][4] = {
        { "rayforce", "script.rfl", "-m", "4G" },
        { "rayforce", "script.rfl", "--mem", "512M" },
        { "rayforce", "-m", "4G", "script.rfl" },
        { "rayforce", "--mem", "512M", "script.rfl" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        ray_t* d = ray_build_sys_args(4, cases[i]);
        TEST_ASSERT_FALSE(RAY_IS_ERR(d));
        ray_t* file = args_top(d, "file");
        TEST_ASSERT_EQ_I(file->type, -RAY_STR);
        TEST_ASSERT_EQ_I(strcmp(ray_str_ptr(file), "script.rfl"), 0);
        ray_release(file);
        ray_release(d);
    }
    PASS();
}

static test_result_t test_build_sys_args_rejects_malformed_numbers(void) {
    char* cases[][3] = {
        { "rayforce", "-c", "2abc" },
        { "rayforce", "-c", "999999999999999999999999" },
        { "rayforce", "-c", "1024" },
        { "rayforce", "-t", "1abc" },
        { "rayforce", "-Q", "0abc" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        ray_t* d = ray_build_sys_args(3, cases[i]);
        TEST_ASSERT_TRUE(RAY_IS_ERR(d));
        ray_error_free(d);
    }
    PASS();
}

/* .sys.args builtin: only `source` when unset; reflects stored dict when set */
static test_result_t test_sys_args_builtin(void) {
    /* unset → a dict holding just `source` (empty here: ray_eval_str is
     * no file, #506), never NULL */
    ray_t* e = ray_eval_str("(.sys.args)");
    TEST_ASSERT_NOT_NULL(e);
    TEST_ASSERT_FALSE(RAY_IS_ERR(e));
    TEST_ASSERT_EQ_I(e->type, RAY_DICT);
    TEST_ASSERT_EQ_I(ray_dict_len(e), 1);
    ray_release(e);
    ray_t* src = ray_eval_str("(count (at (.sys.args) 'source))");
    TEST_ASSERT_NOT_NULL(src);
    TEST_ASSERT_FALSE(RAY_IS_ERR(src));
    TEST_ASSERT_EQ_I(src->i64, 0);
    ray_release(src);

    /* set, then read back through the builtin */
    char* argv[] = { "rayforce", "-p", "5000", "--", "-opt", "123" };
    ray_runtime_set_sys_args(ray_build_sys_args(6, argv));

    ray_t* d = ray_eval_str("(.sys.args)");
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQ_I(d->type, RAY_DICT);
    ray_t* pk = ray_sym(ray_sym_intern("port", 4));
    ray_t* pv = ray_dict_get(d, pk);
    TEST_ASSERT_EQ_I(pv->type, -RAY_I64);
    TEST_ASSERT_EQ_I(pv->i64, 5000);
    ray_release(pv); ray_release(pk);
    ray_release(d);

    /* arity error */
    TEST_ASSERT_TRUE(eval_err("(.sys.args 0)", "domain"));
    PASS();
}

/* rc builtin (ray_rc_fn) */
static test_result_t test_syscov_rc(void) {
    /* rc of a freshly created atom is at least 1 */
    ray_t* r = ray_eval_str("(rc 42)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    /* rc should be a non-negative integer */
    TEST_ASSERT_EQ_I(r->type, -RAY_I64);
    TEST_ASSERT_TRUE(r->i64 >= 0);
    ray_release(r);
    PASS();
}

/* .time.mono */
static test_result_t test_syscov_time_mono(void) {
    ray_t* r = ray_eval_str("(.time.mono)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_I64);
    TEST_ASSERT_TRUE(r->i64 > 0);
    ray_release(r);
    TEST_ASSERT_TRUE(eval_err("(.time.mono 1)", "domain"));
    PASS();
}

/* .time.timer.set / .time.timer.del — argument validation + idempotent delete */
static test_result_t test_syscov_time_timer_set_del(void) {
    TEST_ASSERT_TRUE(eval_err("(.time.timer.set)",              "domain"));
    TEST_ASSERT_TRUE(eval_err("(.time.timer.set 1000)",         "domain"));
    TEST_ASSERT_TRUE(eval_err("(.time.timer.set 1000 0)",       "domain"));
    TEST_ASSERT_TRUE(eval_err("(.time.timer.set \"x\" 0 (fn [t] t))", "type"));
    TEST_ASSERT_TRUE(eval_err("(.time.timer.set 1000 \"x\" (fn [t] t))", "type"));
    TEST_ASSERT_TRUE(eval_err("(.time.timer.set -1 0 (fn [t] t))",      "domain"));
    TEST_ASSERT_TRUE(eval_err("(.time.timer.set 1000 -1 (fn [t] t))",   "domain"));
    TEST_ASSERT_TRUE(eval_err("(.time.timer.set 1000 0 42)",            "type"));
    TEST_ASSERT_TRUE(eval_err("(.time.timer.set 1000 0 (fn [a b] a))",  "domain"));

    /* Schedule then cancel — del returns null. */
    {
        ray_t* id = ray_eval_str("(.time.timer.set 100000 1 (fn [t] t))");
        TEST_ASSERT_NOT_NULL(id);
        TEST_ASSERT_FALSE(RAY_IS_ERR(id));
        TEST_ASSERT_EQ_I(id->type, -RAY_I64);
        char src[128];
        snprintf(src, sizeof src, "(.time.timer.del %lld)", (long long)id->i64);
        ray_t* r = ray_eval_str(src);
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_TRUE(RAY_IS_NULL(r));
        ray_release(id);
        ray_release(r);
    }

    /* Del of bogus id returns null (idempotent). */
    {
        ray_t* r = ray_eval_str("(.time.timer.del 999999)");
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_TRUE(RAY_IS_NULL(r));
        ray_release(r);
    }

    TEST_ASSERT_TRUE(eval_err("(.time.timer.del \"x\")", "type"));
    PASS();
}

/* Integration: schedule, pump the heap for 100 ms, verify N fires happened. */
static test_result_t test_syscov_time_timer_fires(void) {
    /* Reach the runtime's active poll directly. */
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);

    /* Set up a counter and schedule a 3-shot timer that increments it. */
    ray_t* setup_counter = ray_eval_str("(set tcounter 0)");
    if (setup_counter) ray_release(setup_counter);
    ray_t* setup_timer = ray_eval_str(
        "(.time.timer.set 5 3 (fn [t] (set tcounter (+ tcounter 1))))");
    TEST_ASSERT_NOT_NULL(setup_timer);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup_timer));
    ray_release(setup_timer);

    /* Pump for 100 ms — enough for 3 fires at 5 ms each, with slack. */
    ray_timers_pump_for((ray_timers_t*)poll->timers, 100);

    /* Verify the counter advanced. */
    ray_t* c = ray_eval_str("tcounter");
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_FALSE(RAY_IS_ERR(c));
    TEST_ASSERT_EQ_I(c->type, -RAY_I64);
    TEST_ASSERT_EQ_I(c->i64, 3);
    ray_release(c);
    PASS();
}

/* The production poll driver must also service Rayfall timers while an
 * embedder lends it the thread for a bounded slice. */
static test_result_t test_poll_run_for_fires_timer(void) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);

    ray_t* setup_counter = ray_eval_str("(set bounded_timer_fired 0)");
    TEST_ASSERT_NOT_NULL(setup_counter);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup_counter));
    ray_release(setup_counter);

    ray_t* setup_timer = ray_eval_str(
        "(.time.timer.set 5 1 (fn [t] (set bounded_timer_fired 1)))");
    TEST_ASSERT_NOT_NULL(setup_timer);
    TEST_ASSERT_FALSE(RAY_IS_ERR(setup_timer));
    ray_release(setup_timer);

    TEST_ASSERT_EQ_I(ray_poll_run_for(poll, 30), 0);

    ray_t* fired = ray_eval_str("bounded_timer_fired");
    TEST_ASSERT_NOT_NULL(fired);
    TEST_ASSERT_FALSE(RAY_IS_ERR(fired));
    TEST_ASSERT_EQ_I(fired->type, -RAY_I64);
    TEST_ASSERT_EQ_I(fired->i64, 1);
    ray_release(fired);
    PASS();
}

/* ray_poll_run_for is a single pass that returns after the first timer
 * fires; keep stepping it until the whole budget has elapsed. */
static int poll_run_for_ms(ray_poll_t* poll, int64_t budget_ms) {
    int64_t end = ray_time_now_ms() + budget_ms;
    while (ray_time_now_ms() < end) {
        int64_t left = end - ray_time_now_ms();
        if (left <= 0) break;
        if (ray_poll_run_for(poll, (int)left) != 0) return -1;
    }
    return 0;
}

/* A timer deleting itself from inside its own callback must stop: the
 * firing timer is out of the heap while the callback runs, so the delete
 * has to be honoured when the callback returns.  A different timer deleted
 * from a callback, and a self-delete of a one-shot, stay correct. */
static test_result_t test_timer_self_delete_in_callback(void) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);
    ray_t* r;

    r = ray_eval_str(
        "(do (set sd_id 0N) (set sd_count 0)"
        "    (set sd_id (.time.timer.set 5 0 (fn [t] (do"
        "        (set sd_count (+ sd_count 1))"
        "        (.time.timer.del sd_id))))))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    /* the heap is allocated lazily by the first .time.timer.set */
    ray_timers_t* timers = (ray_timers_t*)poll->timers;
    TEST_ASSERT_NOT_NULL(timers);
    TEST_ASSERT_EQ_I(timers->n, 1);

    TEST_ASSERT_EQ_I(poll_run_for_ms(poll, 60), 0);

    r = ray_eval_str("sd_count");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 1);
    ray_release(r);
    TEST_ASSERT_EQ_I(timers->n, 0);

    /* a second delete of the now-gone id is still an idempotent no-op */
    r = ray_eval_str("(.time.timer.del sd_id)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);

    /* a repeating timer B-one-shot deletes repeating timer A: A stops */
    r = ray_eval_str(
        "(do (set oa_count 0)"
        "    (set oa_id (.time.timer.set 5 0 (fn [t] (set oa_count (+ oa_count 1)))))"
        "    (.time.timer.set 40 1 (fn [t] (.time.timer.del oa_id))))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    TEST_ASSERT_EQ_I(poll_run_for_ms(poll, 100), 0);
    TEST_ASSERT_EQ_I(timers->n, 0);
    r = ray_eval_str("oa_count");
    TEST_ASSERT_NOT_NULL(r);
    int64_t frozen = r->i64;
    ray_release(r);
    TEST_ASSERT_TRUE(frozen > 0);
    TEST_ASSERT_EQ_I(poll_run_for_ms(poll, 40), 0);
    r = ray_eval_str("oa_count");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_EQ_I(r->i64, frozen);
    ray_release(r);

    /* a one-shot that deletes itself is freed exactly once */
    r = ray_eval_str(
        "(do (set os_id 0N) (set os_count 0)"
        "    (set os_id (.time.timer.set 5 1 (fn [t] (do"
        "        (set os_count (+ os_count 1)) (.time.timer.del os_id))))))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    TEST_ASSERT_EQ_I(poll_run_for_ms(poll, 40), 0);
    r = ray_eval_str("os_count");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_EQ_I(r->i64, 1);
    ray_release(r);
    TEST_ASSERT_EQ_I(timers->n, 0);
    PASS();
}

/* Nested dispatch: a callback that re-enters ray_timers_fire_expired must
 * not lose a cancellation made by itself or by the inner timer.  C unary
 * callbacks and forced deadlines, no sleeping. */
typedef struct {
    ray_timers_t* t;
    int64_t a_id, b_id;
    int a_calls, b_calls, first_delete, second_delete;
    int mode;   /* 0: A del self then nest; 1: B dels suspended A; 2: A nests then dels self */
} nest_ctx_t;
static nest_ctx_t g_nest;

static ray_t* nest_cb_a(ray_t* arg) {
    (void)arg;
    g_nest.a_calls++;
    if (g_nest.mode == 0) {
        g_nest.first_delete = ray_timers_del(g_nest.t, g_nest.a_id);
        ray_timers_fire_expired(g_nest.t);
    } else if (g_nest.mode == 1) {
        ray_timers_fire_expired(g_nest.t);
    } else {
        ray_timers_fire_expired(g_nest.t);
        g_nest.first_delete = ray_timers_del(g_nest.t, g_nest.a_id);
        g_nest.second_delete = ray_timers_del(g_nest.t, g_nest.a_id);
    }
    return NULL;
}

static ray_t* nest_cb_b(ray_t* arg) {
    (void)arg;
    g_nest.b_calls++;
    if (g_nest.mode == 1) {
        g_nest.first_delete = ray_timers_del(g_nest.t, g_nest.a_id);
        g_nest.second_delete = ray_timers_del(g_nest.t, g_nest.a_id);
    }
    return NULL;
}

static int nest_run(int mode) {
    memset(&g_nest, 0, sizeof g_nest);
    g_nest.mode = mode;
    g_nest.t = ray_timers_create(4);
    if (!g_nest.t) return -1;
    ray_t* fa = ray_fn_unary("nest_a", RAY_FN_NONE, nest_cb_a);
    ray_t* fb = ray_fn_unary("nest_b", RAY_FN_NONE, nest_cb_b);
    g_nest.a_id = ray_timers_add(g_nest.t, 1000, 3, fa);
    g_nest.b_id = ray_timers_add(g_nest.t, 1000, 1, fb);
    ray_release(fa);
    ray_release(fb);
    /* force both due: A first, then B */
    for (int64_t i = 0; i < g_nest.t->n; i++)
        g_nest.t->heap[i]->exp_ms = g_nest.t->heap[i]->id == g_nest.a_id ? 1 : 2;
    ray_timers_fire_expired(g_nest.t);
    return 0;
}

static test_result_t test_timer_self_delete_nested_dispatch(void) {
    /* (a) A deletes itself, then nested-dispatches one-shot B */
    TEST_ASSERT_EQ_I(nest_run(0), 0);
    TEST_ASSERT_EQ_I(g_nest.first_delete, 1);
    TEST_ASSERT_EQ_I(g_nest.a_calls, 1);
    TEST_ASSERT_EQ_I(g_nest.b_calls, 1);
    TEST_ASSERT_EQ_I(g_nest.t->n, 0);
    TEST_ASSERT_NULL(g_nest.t->firing);
    ray_timers_destroy(g_nest.t);

    /* (b) B deletes the suspended A: marked once, then idempotent, not re-armed */
    TEST_ASSERT_EQ_I(nest_run(1), 0);
    TEST_ASSERT_EQ_I(g_nest.first_delete, 1);
    TEST_ASSERT_EQ_I(g_nest.second_delete, 0);
    TEST_ASSERT_EQ_I(g_nest.a_calls, 1);
    TEST_ASSERT_EQ_I(g_nest.b_calls, 1);
    TEST_ASSERT_EQ_I(g_nest.t->n, 0);
    TEST_ASSERT_NULL(g_nest.t->firing);
    ray_timers_destroy(g_nest.t);

    /* (c) A deletes itself after the nested call returns */
    TEST_ASSERT_EQ_I(nest_run(2), 0);
    TEST_ASSERT_EQ_I(g_nest.first_delete, 1);
    TEST_ASSERT_EQ_I(g_nest.second_delete, 0);
    TEST_ASSERT_EQ_I(g_nest.a_calls, 1);
    TEST_ASSERT_EQ_I(g_nest.b_calls, 1);
    TEST_ASSERT_EQ_I(g_nest.t->n, 0);
    ray_timers_destroy(g_nest.t);
    PASS();
}

/* A timer of the runtime's own is not the user's to delete, neither waiting
 * in the heap nor while its callback runs; the runtime's delete takes it, and
 * a user's timer beside it goes as before. */
static struct { ray_timers_t* t; int64_t id; int calls, user_delete, own_delete;
                void* ctx_seen; void* user_ctx_seen; int user_calls; } g_internal;
static ray_t* internal_cb(ray_t* arg) {
    (void)arg;
    g_internal.calls++;
    g_internal.ctx_seen = ray_timers_firing_ctx();
    g_internal.user_delete = ray_timers_del_user(g_internal.t, g_internal.id);
    if (g_internal.calls == 2) g_internal.own_delete = ray_timers_del(g_internal.t, g_internal.id);
    return NULL;
}

static ray_t* internal_user_cb(ray_t* arg) {
    (void)arg;
    g_internal.user_calls++;
    g_internal.user_ctx_seen = ray_timers_firing_ctx();
    return NULL;
}

static test_result_t test_timer_internal_protected(void) {
    memset(&g_internal, 0, sizeof g_internal);
    ray_timers_t* t = g_internal.t = ray_timers_create(4);
    TEST_ASSERT_NOT_NULL(t);
    ray_t* f = ray_fn_unary("internal_cb", RAY_FN_NONE, internal_cb);
    int64_t before = ray_timers_add(t, 1000, 1, f);
    /* an internal timer needs its owner: none, none added */
    TEST_ASSERT_EQ_I(ray_timers_add_internal(t, 2000, 0, f, NULL), -1);
    g_internal.id  = ray_timers_add_internal(t, 2000, 0, f, &g_internal);
    int64_t after  = ray_timers_add(t, 3000, 1, f);
    ray_release(f);
    TEST_ASSERT_FALSE(ray_timers_del_user(NULL, 0));
    TEST_ASSERT_FALSE(ray_timers_del_user(t, g_internal.id));
    TEST_ASSERT_EQ_I(t->n, 3);
    TEST_ASSERT_TRUE(ray_timers_del_user(t, before));
    TEST_ASSERT_TRUE(ray_timers_del_user(t, after));
    TEST_ASSERT_FALSE(ray_timers_del_user(t, after));
    TEST_ASSERT_EQ_I(t->n, 1);
    /* fired twice: still there after the user's delete, gone after its own */
    t->heap[0]->exp_ms = 1;
    ray_timers_fire_expired(t);
    TEST_ASSERT_EQ_I(g_internal.user_delete, 0);
    TEST_ASSERT_EQ_I(t->n, 1);
    t->heap[0]->exp_ms = 1;
    ray_timers_fire_expired(t);
    TEST_ASSERT_EQ_I(g_internal.calls, 2);
    TEST_ASSERT_EQ_I(g_internal.user_delete, 0);
    TEST_ASSERT_EQ_I(g_internal.own_delete, 1);
    TEST_ASSERT_EQ_I(t->n, 0);
    TEST_ASSERT_TRUE(g_internal.ctx_seen == &g_internal);
    /* a user's timer has no owner, and leaves none behind */
    ray_t* u = ray_fn_unary("internal_user_cb", RAY_FN_NONE, internal_user_cb);
    g_internal.user_ctx_seen = &g_internal;
    ray_timers_add(t, 0, 1, u);
    ray_release(u);
    t->heap[0]->exp_ms = 1;
    ray_timers_fire_expired(t);
    TEST_ASSERT_EQ_I(g_internal.user_calls, 1);
    TEST_ASSERT_TRUE(g_internal.user_ctx_seen == NULL);
    TEST_ASSERT_TRUE(ray_timers_firing_ctx() == NULL);
    ray_timers_destroy(t);
    PASS();
}

/* An unbounded ray_poll_run with nothing registered and nothing scheduled
 * returns instead of blocking forever, and one that has only a pending
 * timer returns once the timer has fired (#493: a script or a piped
 * session stays for its timers, then ends).  ray_poll_drain_timers is the
 * bounded form used by main.c and the piped REPL. */
static test_result_t test_poll_run_returns_when_idle(void) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);
    TEST_ASSERT_EQ_U(poll->n_live, 0u);
    TEST_ASSERT_TRUE(ray_poll_idle(poll));

    int64_t t0 = ray_time_now_ms();
    TEST_ASSERT_EQ_I(ray_poll_run(poll), 0);        /* nothing to wait for */
    TEST_ASSERT_TRUE(ray_time_now_ms() - t0 < 500);

    ray_t* r = ray_eval_str("(set idle_timer_fired 0)"
                            "(.time.timer.set 20 1 (fn [t] (set idle_timer_fired 1)))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    TEST_ASSERT_FALSE(ray_poll_idle(poll));

    t0 = ray_time_now_ms();
    TEST_ASSERT_EQ_I(ray_poll_run(poll), 0);        /* fires, then idle */
    TEST_ASSERT_TRUE(ray_time_now_ms() - t0 < 2000);
    ray_t* f = ray_eval_str("idle_timer_fired");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQ_I(f->i64, 1);
    ray_release(f);
    TEST_ASSERT_TRUE(ray_poll_idle(poll));

    r = ray_eval_str("(set idle_timer_fired 0)"
                     "(.time.timer.set 20 1 (fn [t] (set idle_timer_fired 2)))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    ray_poll_drain_timers(poll);
    f = ray_eval_str("idle_timer_fired");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQ_I(f->i64, 2);
    ray_release(f);
    TEST_ASSERT_TRUE(ray_poll_idle(poll));
    PASS();
}

/* ─── timer.c deep coverage (heap helpers + edge paths) ───────
 *
 * The static heap helpers (heap_less, heap_swap, heap_up sift body,
 * heap_down, heap_grow) and ray_timers_next_deadline_ms only run when
 * the heap has multiple entries, when sift directions actually fire,
 * and when growth past the initial cap (16) happens.  The existing
 * .time.timer tests only schedule one timer at a time.  These tests
 * push every static branch via the public timer API. */

/* heap_grow: schedule >16 timers in one go (initial cap is 16). */
static test_result_t test_timer_heap_grow_past_initial_cap(void) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);

    /* 20 one-shot timers with very long delays — they won't fire during
     * the test.  Cleanup is via .time.timer.del in this test (and the
     * teardown will free anything that slips through). */
    int64_t ids[20];
    for (int i = 0; i < 20; i++) {
        /* Use varying tic_ms so we also exercise the heap_up sift body:
         * each new timer can be cheaper than its parent, forcing swaps. */
        char src[128];
        snprintf(src, sizeof src,
                 "(.time.timer.set %d 1 (fn [t] t))", 100000 - i * 1000);
        ray_t* r = ray_eval_str(src);
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        TEST_ASSERT_EQ_I(r->type, -RAY_I64);
        ids[i] = r->i64;
        ray_release(r);
    }

    /* Heap should be tracking 20 timers now (grew at least once). */
    TEST_ASSERT_EQ_I(((ray_timers_t*)poll->timers)->n, 20);
    TEST_ASSERT_TRUE(((ray_timers_t*)poll->timers)->cap >= 20);

    /* Cancel them all.  Deleting in original-id order is NOT same as
     * heap-array order — for ids beyond the smallest exp, the matching
     * entry sits in the middle of the array and triggers the rebalance
     * (sift up/down) branch in ray_timers_del. */
    for (int i = 0; i < 20; i++) {
        char src[64];
        snprintf(src, sizeof src, "(.time.timer.del %lld)",
                 (long long)ids[i]);
        ray_t* r = ray_eval_str(src);
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_TRUE(RAY_IS_NULL(r));
        ray_release(r);
    }

    TEST_ASSERT_EQ_I(((ray_timers_t*)poll->timers)->n, 0);
    PASS();
}

/* ray_timers_next_deadline_ms: empty and populated. */
static test_result_t test_timer_next_deadline_ms(void) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);

    /* timers ptr is lazily allocated by .time.timer.set; force its
     * existence by scheduling+deleting one.  Then deadline of empty
     * heap is INT64_MAX. */
    ray_t* id0 = ray_eval_str("(.time.timer.set 1000 1 (fn [t] t))");
    TEST_ASSERT_NOT_NULL(id0);
    char src[64];
    snprintf(src, sizeof src, "(.time.timer.del %lld)", (long long)id0->i64);
    ray_release(ray_eval_str(src));
    ray_release(id0);

    ray_timers_t* timers = (ray_timers_t*)poll->timers;
    TEST_ASSERT_NOT_NULL(timers);
    TEST_ASSERT_EQ_I(ray_timers_next_deadline_ms(timers), INT64_MAX);
    /* NULL ptr path. */
    TEST_ASSERT_EQ_I(ray_timers_next_deadline_ms(NULL), INT64_MAX);

    /* Populated: deadline is now+tic_ms within the next few seconds. */
    int64_t before = ray_time_now_ms();
    ray_t* id = ray_eval_str("(.time.timer.set 50000 1 (fn [t] t))");
    TEST_ASSERT_NOT_NULL(id);
    int64_t after = ray_time_now_ms();
    int64_t dl = ray_timers_next_deadline_ms(timers);
    TEST_ASSERT_TRUE(dl >= before + 50000);
    TEST_ASSERT_TRUE(dl <= after  + 50000);

    /* Cleanup. */
    snprintf(src, sizeof src, "(.time.timer.del %lld)", (long long)id->i64);
    ray_release(ray_eval_str(src));
    ray_release(id);
    PASS();
}

/* heap_up sift body + heap_down via ray_timers_del rebalance:
 * schedule a slow timer then a fast one (forcing the new entry to sift
 * up past its parent), then delete the slow one from the middle/tail
 * to force the rebalance branch. */
static test_result_t test_timer_heap_sift_paths(void) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);

    /* Slow timer goes in first at index 0. */
    ray_t* slow = ray_eval_str("(.time.timer.set 90000 1 (fn [t] t))");
    TEST_ASSERT_NOT_NULL(slow);
    TEST_ASSERT_FALSE(RAY_IS_ERR(slow));

    /* Fast timer must sift past it (smaller exp_ms wins the heap top). */
    ray_t* fast = ray_eval_str("(.time.timer.set 100   1 (fn [t] t))");
    TEST_ASSERT_NOT_NULL(fast);
    TEST_ASSERT_FALSE(RAY_IS_ERR(fast));

    /* Add a third so there's something to sift after delete. */
    ray_t* mid = ray_eval_str("(.time.timer.set 50000 1 (fn [t] t))");
    TEST_ASSERT_NOT_NULL(mid);

    /* Delete the first (slow) timer.  Its current heap slot is the tail
     * or near-tail; the loop swaps in the tail and runs heap_down+up to
     * rebalance — that's the i < t->n branch (rebalance) of ray_timers_del. */
    char src[64];
    snprintf(src, sizeof src, "(.time.timer.del %lld)", (long long)slow->i64);
    ray_t* r1 = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_TRUE(RAY_IS_NULL(r1));
    ray_release(r1);

    /* Drop the remaining timers. */
    snprintf(src, sizeof src, "(.time.timer.del %lld)", (long long)mid->i64);
    ray_release(ray_eval_str(src));
    snprintf(src, sizeof src, "(.time.timer.del %lld)", (long long)fast->i64);
    ray_release(ray_eval_str(src));

    ray_release(slow); ray_release(fast); ray_release(mid);
    PASS();
}

/* heap_less tie-break on equal exp_ms (id ordering).  We can't pin
 * exp_ms identically across two add calls without arena math, but we
 * can stuff a large batch of zero-delay timers in fast succession; many
 * will share an exp_ms millisecond and break ties on id. */
static test_result_t test_timer_heap_tie_break(void) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);

    int64_t ids[8];
    for (int i = 0; i < 8; i++) {
        ray_t* r = ray_eval_str(
            "(.time.timer.set 0 1 (fn [t] t))");
        TEST_ASSERT_NOT_NULL(r);
        TEST_ASSERT_FALSE(RAY_IS_ERR(r));
        ids[i] = r->i64;
        ray_release(r);
    }

    /* Pump briefly — all 8 fire in id order via heap_less tie-break. */
    ray_timers_pump_for((ray_timers_t*)poll->timers, 30);
    TEST_ASSERT_EQ_I(((ray_timers_t*)poll->timers)->n, 0);
    (void)ids;
    PASS();
}

/* Forever timer (num == 0): exercises the re-push branch of
 * ray_timers_fire_expired.  Also exercises the post-pop heap_down
 * (lines 180-181) when another timer is still pending. */
static test_result_t test_timer_forever_rearm(void) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);

    ray_t* setup = ray_eval_str("(set fcounter 0)");
    if (setup) ray_release(setup);

    /* A forever timer (num=0) firing every 3 ms. */
    ray_t* fid = ray_eval_str(
        "(.time.timer.set 3 0 (fn [t] (set fcounter (+ fcounter 1))))");
    TEST_ASSERT_NOT_NULL(fid);
    TEST_ASSERT_FALSE(RAY_IS_ERR(fid));

    /* A second longer-running timer so the heap holds >1 entry, forcing
     * the heap_down at the top of fire_expired's pop. */
    ray_t* gid = ray_eval_str(
        "(.time.timer.set 7 0 (fn [t] (set fcounter (+ fcounter 1))))");
    TEST_ASSERT_NOT_NULL(gid);

    /* Pump for ~60 ms; at 3 ms each we should see many fires. */
    ray_timers_pump_for((ray_timers_t*)poll->timers, 60);

    ray_t* c = ray_eval_str("fcounter");
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_FALSE(RAY_IS_ERR(c));
    TEST_ASSERT_EQ_I(c->type, -RAY_I64);
    /* Be lenient on a slow CI runner — at least a few fires. */
    TEST_ASSERT_TRUE(c->i64 >= 2);
    ray_release(c);

    /* Both timers still live (num=0 never decrements to zero); delete
     * both to free them and exercise del on a heap with >1 entries. */
    char src[64];
    snprintf(src, sizeof src, "(.time.timer.del %lld)", (long long)fid->i64);
    ray_release(ray_eval_str(src));
    snprintf(src, sizeof src, "(.time.timer.del %lld)", (long long)gid->i64);
    ray_release(ray_eval_str(src));
    ray_release(fid); ray_release(gid);
    PASS();
}

/* Timer callback returning an error: hits the RAY_IS_ERR branch
 * (lines 191-200) of ray_timers_fire_expired.  Multiplying an i64 by a
 * string is a type error returned as a ray error. */
static test_result_t test_timer_callback_error(void) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);

    /* Suppress the timer-error stderr noise during the test (the timer
     * runs ray_fmt + fprintf(stderr) when it sees an error). */
    fflush(stderr);
    int saved = dup(STDERR_FILENO);
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
        dup2(devnull, STDERR_FILENO);
        close(devnull);
    }

    /* One-shot timer whose body errors on multiplying i64 by string. */
    ray_t* id = ray_eval_str(
        "(.time.timer.set 1 1 (fn [t] (* t \"oops\")))");
    TEST_ASSERT_NOT_NULL(id);
    TEST_ASSERT_FALSE(RAY_IS_ERR(id));

    ray_timers_pump_for((ray_timers_t*)poll->timers, 30);

    /* Restore stderr. */
    if (saved >= 0) { dup2(saved, STDERR_FILENO); close(saved); }

    TEST_ASSERT_EQ_I(((ray_timers_t*)poll->timers)->n, 0);
    ray_release(id);
    PASS();
}

/* A callback that raises prints the raised value after the code, as the
 * REPL does; a value left pending by an earlier evaluation is not
 * reported against the callback's own error. */
static test_result_t test_timer_callback_raise(void) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);

    /* A stale uncaught raise from a "previous line". */
    ray_t* stale = ray_eval_str("(raise \"stale value\")");
    TEST_ASSERT_TRUE(RAY_IS_ERR(stale));
    ray_error_free(stale);

    char path[96];
    snprintf(path, sizeof path, "/tmp/ray_test_timer_err_%d", (int)getpid());
    fflush(stderr);
    int saved = dup(STDERR_FILENO);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    TEST_ASSERT_TRUE(fd >= 0);
    dup2(fd, STDERR_FILENO);

    ray_t* id = ray_eval_str(
        "(.time.timer.set 1 1 (fn [t] (raise \"order 7 rejected\")))");
    ray_t* id2 = ray_eval_str(
        "(.time.timer.set 2 1 (fn [t] (* t \"oops\")))");
    ray_timers_pump_for((ray_timers_t*)poll->timers, 60);

    fflush(stderr);
    if (saved >= 0) { dup2(saved, STDERR_FILENO); close(saved); }
    char out[2048];
    lseek(fd, 0, SEEK_SET);
    ssize_t n = read(fd, out, sizeof out - 1);
    out[n > 0 ? n : 0] = '\0';
    close(fd);
    unlink(path);

    TEST_ASSERT_FALSE(RAY_IS_ERR(id));
    TEST_ASSERT_FALSE(RAY_IS_ERR(id2));
    TEST_ASSERT_NOT_NULL(strstr(out, "error: domain: order 7 rejected"));
    TEST_ASSERT_NOT_NULL(strstr(out, "error: type"));
    TEST_ASSERT_NULL(strstr(out, "stale value"));
    /* The raised value does not linger past the report. */
    char buf[32];
    TEST_ASSERT_FALSE(ray_raise_render(buf, sizeof buf));
    ray_release(id);
    ray_release(id2);
    PASS();
}

/* What an error line may not pass to a terminal raw (#1935): no byte
 * below 0x20 but the line breaks (and tabs when `tabs`), no DEL, no C1
 * byte 0x80..0x9f standing alone or spelt as U+0080..U+009F, no byte that
 * is not part of well-formed UTF-8.  Checked byte by byte, independently
 * of the escaper. */
static bool esc_clean(const char* s, size_t n, bool tabs) {
    const unsigned char* u = (const unsigned char*)s;
    for (size_t i = 0; i < n; i++) {
        unsigned char b = u[i];
        if (b == '\n' || (tabs && b == '\t')) continue;
        if (b < 0x20 || b == 0x7f) return false;
        if (b < 0x80) continue;
        size_t k = b >= 0xF0 && b <= 0xF4 ? 4 : b >= 0xE0 && b <= 0xEF ? 3 : b >= 0xC2 && b <= 0xDF ? 2 : 0;
        if (k == 0 || i + k > n) return false;
        for (size_t j = 1; j < k; j++) if ((u[i + j] & 0xC0) != 0x80) return false;
        if (b == 0xC2 && u[i + 1] <= 0x9F) return false;
        i += k - 1;
    }
    return true;
}

/* Escape `in` into `out` unit by unit (ray_esc_unit, which
 * ray_esc_write writes with). */
static size_t esc_to(const char* in, size_t n, bool keep_tab, char* out, size_t cap) {
    size_t r = 0;
    for (const char* c = in; c < in + n; ) {
        char buf[RAY_ESC_UNIT_MAX];
        bool esc;
        size_t k = ray_esc_unit(c, in + n, keep_tab, buf, &esc);
        const char* p = esc ? buf : c;
        size_t len = esc ? strlen(buf) : k;
        if (r + len >= cap) break;
        memcpy(out + r, p, len);
        r += len;
        c += k;
    }
    out[r] = '\0';
    return r;
}

/* The escaper: control bytes as compact formatting spells them, stray and
 * C1 bytes as \NNN, valid text and backslashes unchanged. */
static test_result_t test_termesc_rules(void) {
    char out[512];
#define ESC_CASE(in, want) { in, sizeof in - 1, want }
    static const struct { const char* in; size_t n; const char* want; } cases[] = {
        ESC_CASE("plain text", "plain text"),
        ESC_CASE("back\\slash", "back\\slash"),
        ESC_CASE("a\033[31mb", "a\\033[31mb"),
        ESC_CASE("line\nnext\rret\ttab\001\177", "line\\nnext\\rret\\ttab\\001\\177"),
        ESC_CASE("x\233[2Jy", "x\\233[2Jy"),                  /* the 8-bit CSI, alone */
        ESC_CASE("x\302\233y", "x\\302\\233y"),                /* U+009B, spelt in UTF-8 */
        ESC_CASE("x\302\240y", "x\302\240y"),                  /* U+00A0 is text */
        ESC_CASE("\377\376", "\\377\\376"),                    /* never UTF-8 */
        ESC_CASE("\300\200", "\\300\\200"),                    /* overlong NUL */
        ESC_CASE("\355\240\200", "\\355\\240\\200"),           /* a surrogate */
        ESC_CASE("\364\220\200\200", "\\364\\220\\200\\200"),  /* past U+10FFFF */
        ESC_CASE("\344\270", "\\344\\270"),                    /* cut short */
        ESC_CASE("caf\303\251 \346\227\245 \360\237\232\200 e\314\201",
          "caf\303\251 \346\227\245 \360\237\232\200 e\314\201"),   /* é 日 🚀 e+accent */
    };
#undef ESC_CASE
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        size_t r = esc_to(cases[i].in, cases[i].n, false, out, sizeof out);
        TEST_ASSERT_FMT(r == strlen(cases[i].want) && memcmp(out, cases[i].want, r) == 0,
                        "case %zu: got \"%s\"", i, out);
        TEST_ASSERT_FMT(esc_clean(out, r, false), "case %zu passes a control byte", i);
    }
    /* A source line keeps its tabs, nothing else. */
    size_t r = esc_to("\tx\033", 3, true, out, sizeof out);
    TEST_ASSERT_EQ_I((int)r, 6);
    TEST_ASSERT_MEM_EQ(6, out, "\tx\\033");
    /* Every byte value, alone and after a lead byte: nothing gets through. */
    for (int b = 0; b < 256; b++) {
        char in[3] = { (char)b, (char)0xC2, (char)b };
        r = esc_to(in, 3, false, out, sizeof out);
        TEST_ASSERT_FMT(esc_clean(out, r, false), "byte %d gets through", b);
    }
    PASS();
}

/* What `print` writes to a file, read back into out (NUL-terminated). */
static size_t esc_capture(void (*print)(FILE*, const char*), const char* arg, char* out, size_t cap) {
    char path[96];
    snprintf(path, sizeof path, "/tmp/ray_test_escf_%d", (int)getpid());
    FILE* f = fopen(path, "w+b");
    if (!f) return 0;
    print(f, arg);
    fflush(f);
    rewind(f);
    size_t r = fread(out, 1, cap - 1, f);
    out[r] = '\0';
    fclose(f);
    remove(path);
    return r;
}
static void escf_plain(FILE* f, const char* s) {
    fprintf(f, "a %s|%-6s|%6s|%.3s|%.*s|%d %u %x %lld %zu %.1f %c %% %5.2f %-4d|%" PRId64 "\n",
            s, "ab", "cd", s, 2, s, -3, 7u, 255u, -9LL, (size_t)42, 2.25, 'q', 3.14159, 5, (int64_t)-77);
}
static void escf_ours(FILE* f, const char* s) {
    ray_esc_fprintf(f, "a %s|%-6s|%6s|%.3s|%.*s|%d %u %x %lld %zu %.1f %c %% %5.2f %-4d|%" PRId64 "\n",
            s, "ab", "cd", s, 2, s, -3, 7u, 255u, -9LL, (size_t)42, 2.25, 'q', 3.14159, 5, (int64_t)-77);
}
static void escf_long(FILE* f, const char* s) { ray_esc_fprintf(f, "cannot open %s: x\n", s); }

/* ray_esc_fprintf prints as fprintf does when nothing needs escaping,
 * every conversion the diagnostics use included, and a %s argument whole
 * at any length (#1935). */
static test_result_t test_termesc_fprintf(void) {
    static char want[8192], got[8192];
    size_t a = esc_capture(escf_plain, "path/to/file.rfl", want, sizeof want);
    size_t b = esc_capture(escf_ours, "path/to/file.rfl", got, sizeof got);
    TEST_ASSERT_TRUE(a > 0);
    TEST_ASSERT_FMT(a == b && memcmp(want, got, a) == 0, "fprintf wrote %zu bytes, ray_esc_fprintf %zu", a, b);
    /* A 3000-byte path, nothing to escape: whole. */
    static char path[3001];
    for (int i = 0; i < 3000; i++) path[i] = (char)('a' + i % 26);
    path[3000] = '\0';
    b = esc_capture(escf_long, path, got, sizeof got);
    TEST_ASSERT_EQ_I((int)b, (int)(strlen("cannot open ") + 3000 + strlen(": x\n")));
    TEST_ASSERT_MEM_EQ(3000, got + 12, path);
    /* And with an ESC in it: whole, escaped. */
    path[1500] = '\033';
    b = esc_capture(escf_long, path, got, sizeof got);
    TEST_ASSERT_EQ_I((int)b, (int)(strlen("cannot open ") + 3003 + strlen(": x\n")));
    TEST_ASSERT_NOT_NULL(strstr(got, "\\033"));
    TEST_ASSERT_NULL(strchr(got, '\033'));
    PASS();
}

/* %.*s over an exact-length heap buffer with no terminator: read up to the
 * precision and no further (ASan reports any byte past it). */
static const char* escf_unterminated;
static void escf_prec(FILE* f, const char* s) { (void)s; ray_esc_fprintf(f, "[%.*s]", 6, escf_unterminated); }

/* Formats ray_esc_fprintf does not take, through a variable so the
 * compiler's format check lets them by: each is written as it stands and
 * no argument is read, so none can be taken for another. */
static const char* escf_bad_fmt;
static void escf_bad(FILE* f, const char* s) {
    int n = 0;
    ray_esc_fprintf(f, escf_bad_fmt, &n, s, 7, s);
}

static test_result_t test_termesc_fprintf_bounds(void) {
    char got[512];
    char* buf = (char*)malloc(6);
    TEST_ASSERT_NOT_NULL(buf);
    memcpy(buf, "ab\033cde", 6);            /* six bytes, no terminator */
    escf_unterminated = buf;
    size_t b = esc_capture(escf_prec, "", got, sizeof got);
    free(buf);
    TEST_ASSERT_EQ_I((int)b, 11);
    TEST_ASSERT_MEM_EQ(11, got, "[ab\\033cde]");

    static const char* bad[] = {
        "x %n y %s\n",            /* %n */
        "x %1$s y\n",             /* a positional argument */
        "x %q y %s\n",            /* an unknown conversion */
        "x %Ld y %s\n",           /* L before an integer */
        "x %hs y %d\n",           /* a length before %s */
        "x %lllld y\n",           /* too long a length */
        "x %s y %",               /* ends in % */
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        escf_bad_fmt = bad[i];
        b = esc_capture(escf_bad, "arg", got, sizeof got);
        TEST_ASSERT_FMT(b == strlen(bad[i]) && memcmp(got, bad[i], b) == 0,
                        "format %zu written as \"%s\"", i, got);
    }
    PASS();
}

/* A timer callback's error line, from a raised string holding an escape
 * sequence, a bare CR, a C1 control and a stray byte: written escaped. */
static test_result_t test_timer_callback_error_escaped(void) {
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);
    char path[96];
    snprintf(path, sizeof path, "/tmp/ray_test_timer_esc_%d", (int)getpid());
    fflush(stderr);
    int saved = dup(STDERR_FILENO);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    TEST_ASSERT_TRUE(fd >= 0);
    dup2(fd, STDERR_FILENO);
    ray_t* id = ray_eval_str(
        "(.time.timer.set 1 1 (fn [t] (raise \"red\\033[31m\\rcsi\\302\\233 bad\\377\")))");
    ray_timers_pump_for((ray_timers_t*)poll->timers, 60);
    fflush(stderr);
    if (saved >= 0) { dup2(saved, STDERR_FILENO); close(saved); }
    char out[2048];
    lseek(fd, 0, SEEK_SET);
    ssize_t n = read(fd, out, sizeof out - 1);
    out[n > 0 ? n : 0] = '\0';
    close(fd);
    unlink(path);
    TEST_ASSERT_FALSE(RAY_IS_ERR(id));
    ray_release(id);
    TEST_ASSERT_NOT_NULL(strstr(out, "error: domain: red\\033[31m\\rcsi\\302\\233 bad\\377"));
    TEST_ASSERT_TRUE(esc_clean(out, (size_t)(n > 0 ? n : 0), false));
    PASS();
}

/* ray_timers_pump_for guard rails: NULL ptr + non-positive budget. */
static test_result_t test_timer_pump_for_guards(void) {
    /* Both early-return; nothing crashes. */
    ray_timers_pump_for(NULL, 100);
    ray_timers_pump_for(NULL, 0);
    ray_timers_pump_for(NULL, -1);

    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    TEST_ASSERT_NOT_NULL(poll);
    /* Initialize timers ptr by scheduling+cancelling one. */
    ray_t* id = ray_eval_str("(.time.timer.set 1000 1 (fn [t] t))");
    TEST_ASSERT_NOT_NULL(id);
    char src[64];
    snprintf(src, sizeof src, "(.time.timer.del %lld)", (long long)id->i64);
    ray_release(ray_eval_str(src));
    ray_release(id);

    ray_timers_t* timers = (ray_timers_t*)poll->timers;
    /* Non-positive budget returns immediately. */
    ray_timers_pump_for(timers, 0);
    ray_timers_pump_for(timers, -10);

    /* fire_expired guard rails: NULL and empty heap both return early. */
    ray_timers_fire_expired(NULL);
    ray_timers_fire_expired(timers);  /* empty heap branch */
    PASS();
}

/* ray_timers_create + ray_timers_destroy direct API.  Covers:
 *   - initial_cap < 1 normalization
 *   - destroy(NULL) early return
 *   - destroy with live entries (lines 73-74) by adding then destroying. */
static test_result_t test_timer_create_destroy_paths(void) {
    /* initial_cap < 1 path. */
    ray_timers_t* t0 = ray_timers_create(0);
    TEST_ASSERT_NOT_NULL(t0);
    TEST_ASSERT_EQ_I(t0->cap, 1);
    TEST_ASSERT_EQ_I(t0->n, 0);
    ray_timers_destroy(t0);

    /* Negative initial_cap also normalizes. */
    ray_timers_t* tn = ray_timers_create(-5);
    TEST_ASSERT_NOT_NULL(tn);
    TEST_ASSERT_EQ_I(tn->cap, 1);
    ray_timers_destroy(tn);

    /* NULL early-return. */
    ray_timers_destroy(NULL);

    /* Non-empty destroy: must release each timer's fn and free entries. */
    ray_timers_t* th = ray_timers_create(4);
    TEST_ASSERT_NOT_NULL(th);
    /* Two retained lambdas via ray_eval_str. */
    ray_t* f1 = ray_eval_str("(fn [t] t)");
    ray_t* f2 = ray_eval_str("(fn [t] (+ t 1))");
    TEST_ASSERT_NOT_NULL(f1);
    TEST_ASSERT_NOT_NULL(f2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(f1));
    TEST_ASSERT_FALSE(RAY_IS_ERR(f2));
    int64_t a = ray_timers_add(th, 10000, 1, f1);
    int64_t b = ray_timers_add(th, 20000, 1, f2);
    TEST_ASSERT_TRUE(a >= 0);
    TEST_ASSERT_TRUE(b >= 0);
    /* Drop our refs — the heap retains its own. */
    ray_release(f1);
    ray_release(f2);
    /* Destroy with live entries — exercises the for-loop body. */
    ray_timers_destroy(th);

    /* NULL/fn guards on ray_timers_add. */
    ray_t* f3 = ray_eval_str("(fn [t] t)");
    TEST_ASSERT_NOT_NULL(f3);
    TEST_ASSERT_EQ_I(ray_timers_add(NULL, 0, 1, f3), -1);
    ray_timers_t* tg = ray_timers_create(2);
    TEST_ASSERT_NOT_NULL(tg);
    TEST_ASSERT_EQ_I(ray_timers_add(tg, 0, 1, NULL), -1);
    ray_release(f3);
    ray_timers_destroy(tg);

    /* del guards: NULL ptr returns false; unknown id returns false. */
    TEST_ASSERT_FALSE(ray_timers_del(NULL, 0));
    ray_timers_t* td = ray_timers_create(2);
    TEST_ASSERT_FALSE(ray_timers_del(td, 99999));
    ray_timers_destroy(td);

    PASS();
}

/* env builtin (ray_env_fn) */
static test_result_t test_syscov_env(void) {
    ray_t* r = ray_eval_str("(env 0)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_DICT);
    ray_release(r);
    PASS();
}

/* setenv type errors (ray_setenv_fn) */
static test_result_t test_syscov_setenv_type_errors(void) {
    /* first arg not a string */
    TEST_ASSERT_TRUE(eval_err("(.os.setenv 42 \"val\")", "type"));
    /* second arg not a string */
    TEST_ASSERT_TRUE(eval_err("(.os.setenv \"key\" 42)", "type"));
    /* happy path: setenv/getenv round-trip (.os.* namespace) */
    TEST_ASSERT_TRUE(eval_eq("(.os.setenv \"RAY_TEST_COV_KEY\" \"hello\")", "\"hello\""));
    TEST_ASSERT_TRUE(eval_eq("(.os.getenv \"RAY_TEST_COV_KEY\")", "\"hello\""));
    PASS();
}

/* hopen type error (ray_hopen_fn) */
static test_result_t test_syscov_hopen_type_error(void) {
    /* non-string arg */
    TEST_ASSERT_TRUE(eval_err("(.ipc.open 42)", "type"));
    PASS();
}

/* hopen domain errors (ray_hopen_fn) */
static test_result_t test_syscov_hopen_domain_errors(void) {
    /* too few parts (no colon) */
    TEST_ASSERT_TRUE(eval_err("(.ipc.open \"localhost\")", "domain"));
    /* port out of range */
    TEST_ASSERT_TRUE(eval_err("(.ipc.open \"localhost:0\")", "domain"));
    TEST_ASSERT_TRUE(eval_err("(.ipc.open \"localhost:99999\")", "domain"));
    /* invalid port string */
    TEST_ASSERT_TRUE(eval_err("(.ipc.open \"localhost:abc\")", "domain"));
    PASS();
}

/* hopen with user:password parts (lines 799-807 of system.c) */
static test_result_t test_syscov_hopen_with_credentials(void) {
    /* connection to non-existent server; covers the user/password extraction
     * branch (lines 799-807) even though the connect attempt fails with io.
     * The port is one the kernel just handed out and took back, not a fixed
     * one another suite's server could hold (#1140). */
    ray_sock_t srv = ray_sock_listen(0);
    if (srv == RAY_INVALID_SOCK) SKIP("could not open listen socket");
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    getsockname((int)srv, (struct sockaddr*)&addr, &alen);
    ray_sock_close(srv);
    char q[96];
    snprintf(q, sizeof q, "(.ipc.open \"127.0.0.1:%u:user:pass\")", (unsigned)ntohs(addr.sin_port));
    TEST_ASSERT_TRUE(eval_err(q, "io"));
    PASS();
}

/* hclose type error (ray_hclose_fn) */
static test_result_t test_syscov_hclose_type_error(void) {
    /* non-integer arg */
    TEST_ASSERT_TRUE(eval_err("(.ipc.close \"nothandle\")", "type"));
    PASS();
}

/* .csv.parted into a new root whose <root>.csv-partial is left from an
 * earlier failed import: the error names the directory to remove. */
static test_result_t test_syscov_csv_parted_stale_staging(void) {
    char root[128], staging[160], csv[160], src[512];
    snprintf(root, sizeof(root), "/tmp/rfcov-pstage-%d", (int)getpid());
    snprintf(staging, sizeof(staging), "%s.csv-partial", root);
    snprintf(csv, sizeof(csv), "%s.csv", root);
    FILE* f = fopen(csv, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fputs("a,b\n1,x\n", f);
    fclose(f);
    TEST_ASSERT_EQ_I(mkdir(staging, 0755), 0);
    snprintf(src, sizeof(src), "(.csv.parted \"%s\" \"%s\" 'tbl)", csv, root);
    ray_t* e = ray_eval_str(src);
    TEST_ASSERT_TRUE(e && RAY_IS_ERR(e));
    TEST_ASSERT_STR_EQ(ray_err_code(e), "io");
    const char* msg = ray_error_msg();
    TEST_ASSERT_TRUE(msg && strstr(msg, staging) && strstr(msg, "remove it to retry"));
    ray_error_free(e);
    rmdir(staging);
    unlink(csv);
    PASS();
}

/* hsend type errors (ray_hsend_fn) */
static test_result_t test_syscov_hsend_type_errors(void) {
    /* handle not integer */
    TEST_ASSERT_TRUE(eval_err("(.ipc.send \"bad\" 42)", "type"));
    PASS();
}

/* .db.splayed.set with explicit sym_path (line 89 of system.c) */
static test_result_t test_syscov_splayed_set_with_sym_path(void) {
    char tmpl[] = "/tmp/rfcov-splay-XXXXXX";
    /* mkdtemp modifies tmpl in-place and returns a pointer to it (stack memory).
     * Do NOT free the returned pointer — it is just tmpl. */
    char* dir = mkdtemp(tmpl);
    if (!dir) SKIP("mkdtemp failed");

    char sym_path[512];
    snprintf(sym_path, sizeof(sym_path), "%s/mysym", dir);
    /* Transfer paths via environment so rfl code can read them. */
    setenv("RFCOV_SPLAY_DIR",  dir,      1);
    setenv("RFCOV_SPLAY_SYM",  sym_path, 1);

    /* Build the eval string: uses 3-arg .db.splayed.set to hit line 89. */
    char src[1024];
    snprintf(src, sizeof(src),
        "(let d (.os.getenv \"RFCOV_SPLAY_DIR\"))"
        "(let s (.os.getenv \"RFCOV_SPLAY_SYM\"))"
        "(let t (table (list 'x) (list (vec [1i 2i 3i]))))"
        "(.db.splayed.set d t s)");
    ray_t* r = ray_eval_str(src);
    /* Accept either success or any error — the goal is to exercise line 89. */
    if (r) {
        if (RAY_IS_ERR(r)) ray_error_free(r);
        else ray_release(r);
    }

    /* cleanup — no free(dir), it's a stack pointer */
    (void)ray_test_rm_rf(dir);
    PASS();
}

/* .db.splayed.get with explicit sym_path (line 110 of system.c) */
static test_result_t test_syscov_splayed_get_with_sym_path(void) {
    /* Pass a non-existent path to hit the 2-arg branch; it will error but
     * the branch at line 110 is still executed. */
    TEST_ASSERT_TRUE(eval_err(
        "(.db.splayed.get \"/tmp/no-such-dir-rfcov\" \"/tmp/no-such-sym\")",
        ""));  /* any error is fine */
    PASS();
}

const test_entry_t runtime_entries[] = {
    { "runtime/create_with_sym_absent_is_ok", test_create_with_sym_absent_is_ok, NULL, NULL },
    { "runtime/create_with_sym_io_error_surfaces", test_create_with_sym_io_error_surfaces, NULL, NULL },
    { "runtime/create_with_sym_plain_variant_absent", test_create_with_sym_plain_variant_absent, NULL, NULL },
    { "runtime/create_with_sym_corrupt_file", test_create_with_sym_corrupt_file, NULL, NULL },
    { "runtime/create_with_sym_load_preserves_user_ids", test_create_with_sym_load_preserves_user_ids, NULL, NULL },
    { "runtime/lambda_self_sym_per_runtime", test_lambda_self_sym_per_runtime, NULL, NULL },
    { "runtime/settings_per_runtime", test_settings_per_runtime, NULL, NULL },
    { "runtime/member_own_name_per_runtime", test_member_own_name_per_runtime, NULL, NULL },
    { "runtime/in_twin_fn_id_per_runtime", test_in_twin_fn_id_per_runtime, NULL, NULL },
    { "runtime/vm_exec_area_freed_with_runtime", test_vm_exec_area_freed_with_runtime, NULL, NULL },
    { "runtime/vm_exec_area_freed_with_adopted_heap", test_vm_exec_area_freed_with_adopted_heap, NULL, NULL },
    { "runtime/destroy_keeps_adopted_live_block", test_runtime_destroy_keeps_adopted_live_block, NULL, NULL },
    { "runtime/destroy_adopted_reuse_bounded", test_runtime_destroy_adopted_reuse_bounded, NULL, NULL },
    { "runtime/heapless_release_returned", test_runtime_heapless_release_returned, NULL, NULL },
    { "runtime/destroy_adopted_inflight_keeps_pool", test_runtime_destroy_adopted_inflight_keeps_pool, NULL, inflight_teardown },
    { "runtime/destroy_adopted_release_race", test_runtime_destroy_adopted_release_race, NULL, NULL },
    { "runtime/merge_carries_adopted_record", test_runtime_merge_carries_adopted_record, NULL, NULL },
    { "runtime/merge_then_exec_area", test_runtime_merge_then_exec_area, NULL, NULL },
    { "runtime/create_with_sym_oversized_file", test_create_with_sym_oversized_file, NULL, NULL },
    { "runtime/oom_sentinel_is_well_formed", test_oom_sentinel_is_well_formed, NULL, NULL },
    { "runtime/ram_limit_caps_total_ram", test_ram_limit_caps_total_ram, NULL, NULL },
    { "runtime/sock_close_invalid",                  test_sock_close_invalid,                  NULL, NULL },
    { "runtime/sock_listen_bind_fails_eaddrinuse",   test_sock_listen_bind_fails_eaddrinuse,   NULL, NULL },
    { "runtime/sock_listen_refused_under_wildcard",  test_sock_listen_refused_under_wildcard,  NULL, NULL },
    { "runtime/sock_listen_wildcard_refused_under_specific", test_sock_listen_wildcard_refused_under_specific, NULL, NULL },
    { "runtime/sock_listen_rebinds_over_old_connections", test_sock_listen_rebinds_over_old_connections, NULL, NULL },
    { "runtime/sock_listen_outlasts_a_transient_probe", test_sock_listen_outlasts_a_transient_probe, NULL, NULL },
    { "runtime/sock_connect_bad_host",               test_sock_connect_bad_host,               NULL, NULL },
    { "runtime/sock_connect_no_timeout",             test_sock_connect_no_timeout,             NULL, NULL },

    /* system.c builtins (S8) */
    { "runtime/syscov_eval_builtin",         test_syscov_eval_builtin,         sys_setup, sys_teardown },
    { "runtime/syscov_quote",                test_syscov_quote,                sys_setup, sys_teardown },
    { "runtime/syscov_return",               test_syscov_return,               sys_setup, sys_teardown },
    { "runtime/sys_args_storage",            test_sys_args_storage,            sys_setup, sys_teardown },
    { "runtime/build_sys_args_defaults",     test_build_sys_args_defaults,     sys_setup, sys_teardown },
    { "runtime/build_sys_args_flags_user",   test_build_sys_args_flags_and_user, sys_setup, sys_teardown },
    { "runtime/build_sys_args_edges",        test_build_sys_args_edges,        sys_setup, sys_teardown },
    { "runtime/build_sys_args_mem_flag",     test_build_sys_args_mem_flag,     sys_setup, sys_teardown },
    { "runtime/build_sys_args_rejects_malformed_numbers", test_build_sys_args_rejects_malformed_numbers, sys_setup, sys_teardown },
    { "runtime/sys_args_builtin",            test_sys_args_builtin,            sys_setup, sys_teardown },
    { "runtime/syscov_rc",                   test_syscov_rc,                   sys_setup, sys_teardown },
    { "runtime/syscov_time_mono",            test_syscov_time_mono,             sys_setup, sys_teardown },
    { "runtime/syscov_time_timer_set_del",   test_syscov_time_timer_set_del,   sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/syscov_time_timer_fires",     test_syscov_time_timer_fires,     sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/poll_run_for_fires_timer",    test_poll_run_for_fires_timer,    sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/timer_self_delete_in_callback", test_timer_self_delete_in_callback, sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/timer_self_delete_nested_dispatch", test_timer_self_delete_nested_dispatch, sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/poll_run_returns_when_idle",    test_poll_run_returns_when_idle,    sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/timer_heap_grow_past_initial_cap", test_timer_heap_grow_past_initial_cap, sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/timer_next_deadline_ms",      test_timer_next_deadline_ms,      sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/timer_heap_sift_paths",       test_timer_heap_sift_paths,       sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/timer_heap_tie_break",        test_timer_heap_tie_break,        sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/timer_forever_rearm",         test_timer_forever_rearm,         sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/timer_callback_error",        test_timer_callback_error,        sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/timer_callback_raise",        test_timer_callback_raise,        sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/timer_callback_error_escaped", test_timer_callback_error_escaped, sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/termesc_rules",               test_termesc_rules,               NULL, NULL },
    { "runtime/termesc_fprintf",             test_termesc_fprintf,             NULL, NULL },
    { "runtime/termesc_fprintf_bounds",      test_termesc_fprintf_bounds,      NULL, NULL },
    { "runtime/timer_pump_for_guards",       test_timer_pump_for_guards,       sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/timer_internal_protected",    test_timer_internal_protected,    sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/timer_create_destroy_paths",  test_timer_create_destroy_paths,  sys_setup_with_poll, sys_teardown_with_poll },
    { "runtime/syscov_env",                  test_syscov_env,                  sys_setup, sys_teardown },
    { "runtime/syscov_setenv_type_errors",   test_syscov_setenv_type_errors,   sys_setup, sys_teardown },
    { "runtime/syscov_hopen_type_error",     test_syscov_hopen_type_error,     sys_setup, sys_teardown },
    { "runtime/syscov_hopen_domain_errors",  test_syscov_hopen_domain_errors,  sys_setup, sys_teardown },
    { "runtime/syscov_hopen_with_credentials", test_syscov_hopen_with_credentials, sys_setup, sys_teardown },
    { "runtime/syscov_hclose_type_error",    test_syscov_hclose_type_error,    sys_setup, sys_teardown },
    { "runtime/syscov_hsend_type_errors",    test_syscov_hsend_type_errors,    sys_setup, sys_teardown },
    { "runtime/syscov_csv_parted_stale_staging", test_syscov_csv_parted_stale_staging, sys_setup, sys_teardown },
    { "runtime/syscov_splayed_set_sym_path", test_syscov_splayed_set_with_sym_path, sys_setup, sys_teardown },
    { "runtime/syscov_splayed_get_sym_path", test_syscov_splayed_get_with_sym_path, sys_setup, sys_teardown },

    { NULL, NULL, NULL, NULL },
};
