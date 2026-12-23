#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L  /* setenv / unsetenv: the import dictionary's trace flag */
#endif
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

/*
 * test_domain.c -- SYM domain objects (src/table/domain.c), Phase 1.
 *
 * Covers: runtime-singleton identity + delegation to ray_sym_*; the
 * non-NULL domain invariant across every SYM vec constructor path
 * (vec_new, append growth, COW, slice, concat, serde round-trip,
 * col_save/col_load, col_mmap); FILE domain open/find/str/count/release
 * semantics over a real symfile; and that the domain pointer never
 * reaches disk.
 */

#include "test.h"
#include "ipc_harness.h"   /* an IPC reply of corrupt symbols */
#include "app/repl.h"      /* ray_repl_run_file: the REPL display */
#include <rayforce.h>
#include "mem/heap.h"
#include "core/runtime.h"   /* __RUNTIME->ram_limit: the memory the named reads leave */
#include "table/sym.h"
#include "table/domain.h"
#include "table/symimp.h"   /* ray_symimp_stats_t: the import dictionary's counts */
#include "store/col.h"
#include "store/serde.h"
#include "store/splay.h"   /* a table open leaves the symbol file unread */
#include "store/part.h"    /* ray_read_parted: like over a parted column */
#include "ops/agg_engine.h"  /* ray_agg_engine_v2: the grouping that takes the dense-array path */
#include "ops/fused_topk.h"   /* ray_fused_topk_counters: the query took the fused top-k */
#include "core/pool.h"   /* the batch intern probes on the pool */
#include "core/platform.h"   /* ray_thread_create: lookups against a reservation */
#include "core/profile.h"    /* ray_profile_now_ns: their bounded wait */
#include "ops/hash.h"    /* ray_hash_bytes: batch intern takes prehashed entries */
#include "mem/sys.h"
#include "ops/ops.h"   /* RAY_PARTED_BASE (parted-flatten adoption test) */
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>      /* utimensat: a modification time set back */
#include <sys/stat.h>   /* stat: the symfile size behind the mapping counters */
#include <stdlib.h>   /* setenv */
#include <stdatomic.h>
#ifndef _WIN32
#include <signal.h>        /* SIGXFSZ: a write past RLIMIT_FSIZE fails instead */
#include <sys/resource.h>  /* RLIMIT_FSIZE: a flush failing partway */
#include <sys/wait.h>
#endif
#include <time.h>       /* nanosleep: a later modification time */

#define TMP_DOM_SYM_PATH_LIT "/tmp/rayforce_test_domain_sym"
#define TMP_DOM_SYM_PATH ray_test_tmp(TMP_DOM_SYM_PATH_LIT)   /* per-process root: -j workers never share it */
#define TMP_DOM_COL_PATH "/tmp/rayforce_test_domain_col"

/* ---- Setup / Teardown -------------------------------------------------- */

static void domain_setup(void) {
    ray_heap_init();
    (void)ray_sym_init();
}

/* What an index test leaves when it fails early (its own cleanup is at its
 * end): the knob it set and its files, so the next test starts clean. */
static void domain_ix_cleanup(void) {
    unsetenv("RAY_SYM_INDEX_MIN");
    unlink(TMP_DOM_SYM_PATH);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".ix"));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".ixh"));
}

static void domain_teardown(void) {
    domain_ix_cleanup();
    unsetenv("RAY_SYM_COLD");      /* what test_domain_preload_on_need sets */
    unsetenv("RAY_SYM_PRELOAD");
    ray_sym_domain_test_hook(NULL);
    ray_clear_interrupt();
    ray_sym_domain_batch_cancel_for_test(0);   /* disarm a hook a test left armed */
    ray_sym_destroy();
    ray_heap_destroy();
}

/* ---- runtime singleton -------------------------------------------------- */

static test_result_t test_domain_runtime_identity(void) {
    ray_sym_domain_t* d1 = ray_sym_runtime_domain();
    ray_sym_domain_t* d2 = ray_sym_runtime_domain();
    TEST_ASSERT_NOT_NULL(d1);
    TEST_ASSERT_EQ_PTR(d1, d2);

    /* retain/release are no-ops on the singleton — must not crash and
     * must not change identity. */
    ray_sym_domain_retain(d1);
    ray_sym_domain_release(d1);
    ray_sym_domain_release(d1);
    TEST_ASSERT_EQ_PTR(ray_sym_runtime_domain(), d1);

    /* No backing file. */
    TEST_ASSERT_NULL(ray_sym_domain_path(d1));
    PASS();
}

static test_result_t test_domain_runtime_delegation(void) {
    ray_sym_domain_t* d = ray_sym_runtime_domain();

    int64_t id_a = ray_sym_intern("dom_alpha", 9);
    int64_t id_b = ray_sym_intern("dom_beta", 8);
    TEST_ASSERT(id_a >= 1 && id_b >= 1, "intern ids");

    /* count agrees */
    TEST_ASSERT_EQ_I(ray_sym_domain_count(d), (int64_t)ray_sym_count());

    /* find agrees: hit + miss */
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "dom_alpha", 9), id_a);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "dom_beta", 8), id_b);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "dom_missing", 11), -1);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "dom_missing", 11), ray_sym_find("dom_missing", 11));

    /* str agrees (borrowed atoms from the same table) */
    ray_t* s_dom = ray_sym_domain_str(d, id_a);
    ray_t* s_sym = ray_sym_str(id_a);
    TEST_ASSERT_EQ_PTR(s_dom, s_sym);

    /* intern delegates on the runtime domain */
    int64_t id_c = ray_sym_domain_intern(d, "dom_gamma", 9);
    TEST_ASSERT_EQ_I(id_c, ray_sym_find("dom_gamma", 9));

    /* flush is a no-op on the runtime domain (sym.c owns its own
     * persistence) — RAY_OK, never an error (post-flip semantics). */
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(d, false), RAY_OK);
    PASS();
}

/* ---- constructor paths all yield runtime-domain vecs -------------------- */

static test_result_t test_domain_vec_new_attach(void) {
    ray_sym_domain_t* rt = ray_sym_runtime_domain();

    ray_t* v8  = ray_sym_vec_new(RAY_SYM_W8, 4);
    ray_t* v64 = ray_sym_vec_new(RAY_SYM_W64, 0);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v8));
    TEST_ASSERT_FALSE(RAY_IS_ERR(v64));
    TEST_ASSERT_EQ_PTR(v8->sym_domain, rt);
    TEST_ASSERT_EQ_PTR(v64->sym_domain, rt);
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(v8), rt);

    /* ray_vec_new(RAY_SYM, …) delegates through the same chokepoint */
    ray_t* vg = ray_vec_new(RAY_SYM, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vg));
    TEST_ASSERT_EQ_PTR(vg->sym_domain, rt);

    ray_release(v8);
    ray_release(v64);
    ray_release(vg);
    PASS();
}

static test_result_t test_domain_append_growth_and_cow(void) {
    ray_sym_domain_t* rt = ray_sym_runtime_domain();

    /* Growth: start at capacity 0, append enough to force reallocs. */
    ray_t* v = ray_sym_vec_new(RAY_SYM_W64, 0);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    for (int64_t i = 0; i < 100; i++) {
        int64_t id = ray_sym_intern("grow_x", 6);
        v = ray_vec_append(v, &id);
        TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    }
    TEST_ASSERT_EQ_I(v->len, 100);
    TEST_ASSERT_EQ_PTR(v->sym_domain, rt);

    /* COW: share the vec, then append — the appended copy is a fresh
     * header copy via ray_alloc_copy and must carry the domain. */
    ray_retain(v);
    int64_t id = ray_sym_intern("cow_y", 5);
    ray_t* w = ray_vec_append(v, &id);
    TEST_ASSERT_FALSE(RAY_IS_ERR(w));
    TEST_ASSERT(w != v, "COW must copy a shared vec");
    TEST_ASSERT_EQ_PTR(w->sym_domain, rt);
    TEST_ASSERT_EQ_PTR(v->sym_domain, rt);

    /* ray_vec_append COW'd the shared vec and already dropped the extra
     * retain via ray_cow's release — one release here drops our ref. */
    ray_release(w);
    ray_release(v);
    PASS();
}

static test_result_t test_domain_slice_accessor(void) {
    ray_sym_domain_t* rt = ray_sym_runtime_domain();

    ray_t* v = ray_sym_vec_new(RAY_SYM_W64, 8);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    v->len = 8;
    int64_t* d = (int64_t*)ray_data(v);
    for (int i = 0; i < 8; i++) d[i] = 0;

    ray_t* s = ray_vec_slice(v, 2, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(s));
    TEST_ASSERT_TRUE(s->attrs & RAY_ATTR_SLICE);
    /* Slice header carries slice_parent/slice_offset in aux — the
     * accessor must resolve the domain through the parent. */
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(s), rt);

    /* Slice-of-slice resolves to the ultimate parent. */
    ray_t* s2 = ray_vec_slice(s, 1, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(s2));
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(s2), rt);

    ray_release(s2);
    ray_release(s);
    ray_release(v);
    PASS();
}

static test_result_t test_domain_concat_attach(void) {
    ray_sym_domain_t* rt = ray_sym_runtime_domain();

    int64_t ida = ray_sym_intern("cc_a", 4);
    int64_t idb = ray_sym_intern("cc_b", 4);

    ray_t* a = ray_sym_vec_new(RAY_SYM_W64, 2);
    ray_t* b = ray_sym_vec_new(RAY_SYM_W64, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(a));
    TEST_ASSERT_FALSE(RAY_IS_ERR(b));
    a->len = 2; b->len = 2;
    ((int64_t*)ray_data(a))[0] = ida; ((int64_t*)ray_data(a))[1] = idb;
    ((int64_t*)ray_data(b))[0] = idb; ((int64_t*)ray_data(b))[1] = ida;

    ray_t* c = ray_vec_concat(a, b);
    TEST_ASSERT_FALSE(RAY_IS_ERR(c));
    TEST_ASSERT_EQ_I(c->len, 4);
    TEST_ASSERT_EQ_PTR(c->sym_domain, rt);

    /* Mixed-width concat takes the widen loop — same contract. */
    ray_t* n8 = ray_sym_vec_new(RAY_SYM_W8, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(n8));
    n8->len = 2;
    ((uint8_t*)ray_data(n8))[0] = (uint8_t)ida;
    ((uint8_t*)ray_data(n8))[1] = (uint8_t)idb;
    ray_t* m = ray_vec_concat(n8, a);
    TEST_ASSERT_FALSE(RAY_IS_ERR(m));
    TEST_ASSERT_EQ_PTR(m->sym_domain, rt);

    /* Concat with a slice input resolves through the parent. */
    ray_t* sl = ray_vec_slice(a, 0, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(sl));
    ray_t* cs = ray_vec_concat(sl, b);
    TEST_ASSERT_FALSE(RAY_IS_ERR(cs));
    TEST_ASSERT_EQ_PTR(cs->sym_domain, rt);

    ray_release(cs);
    ray_release(sl);
    ray_release(m);
    ray_release(n8);
    ray_release(c);
    ray_release(b);
    ray_release(a);
    PASS();
}

static test_result_t test_domain_serde_roundtrip(void) {
    ray_sym_domain_t* rt = ray_sym_runtime_domain();

    int64_t ida = ray_sym_intern("ser_a", 5);
    ray_t* v = ray_sym_vec_new(RAY_SYM_W64, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    v->len = 3;
    int64_t* d = (int64_t*)ray_data(v);
    d[0] = ida; d[1] = ida; d[2] = 0;

    ray_t* bytes = ray_ser(v);
    TEST_ASSERT_FALSE(RAY_IS_ERR(bytes));

    /* The domain pointer must never appear in the wire bytes. */
    {
        ray_sym_domain_t* dom = v->sym_domain;
        const uint8_t* hay = (const uint8_t*)ray_data(bytes);
        int64_t n = bytes->len;
        int found = 0;
        for (int64_t i = 0; i + (int64_t)sizeof(dom) <= n; i++) {
            if (memcmp(hay + i, &dom, sizeof(dom)) == 0) { found = 1; break; }
        }
        TEST_ASSERT_FALSE(found);
    }

    ray_t* back = ray_de(bytes);
    TEST_ASSERT_FALSE(RAY_IS_ERR(back));
    TEST_ASSERT_EQ_I(back->type, RAY_SYM);
    TEST_ASSERT_EQ_I(back->len, 3);
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(back), rt);
    TEST_ASSERT_EQ_PTR(back->sym_domain, rt);

    ray_release(back);
    ray_release(bytes);
    ray_release(v);
    PASS();
}

static test_result_t test_domain_col_save_load_mmap(void) {
    ray_sym_domain_t* rt = ray_sym_runtime_domain();
    unlink(ray_test_tmp(TMP_DOM_COL_PATH));

    int64_t ida = ray_sym_intern("col_a", 5);
    int64_t idb = ray_sym_intern("col_b", 5);
    ray_t* v = ray_sym_vec_new(RAY_SYM_W16, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    v->len = 4;
    uint16_t* d = (uint16_t*)ray_data(v);
    d[0] = (uint16_t)ida; d[1] = (uint16_t)idb;
    d[2] = (uint16_t)ida; d[3] = (uint16_t)idb;
    /* HAS_NULLS exercises the save branch that previously preserved aux
     * verbatim — the on-disk header must still be pointer-free. */
    v->attrs |= RAY_ATTR_HAS_NULLS;

    TEST_ASSERT_EQ_I(ray_col_save(v, ray_test_tmp(TMP_DOM_COL_PATH)), RAY_OK);

    /* Domain pointer never serialized: scan the file bytes. */
    {
        ray_sym_domain_t* dom = v->sym_domain;
        FILE* f = fopen(ray_test_tmp(TMP_DOM_COL_PATH), "rb");
        TEST_ASSERT_NOT_NULL(f);
        uint8_t buf[4096];
        size_t n = fread(buf, 1, sizeof(buf), f);
        fclose(f);
        TEST_ASSERT(n >= 32, "column file too small");
        int found = 0;
        for (size_t i = 0; i + sizeof(dom) <= n; i++) {
            if (memcmp(buf + i, &dom, sizeof(dom)) == 0) { found = 1; break; }
        }
        TEST_ASSERT_FALSE(found);
    }

    ray_t* loaded = ray_col_load(ray_test_tmp(TMP_DOM_COL_PATH));
    TEST_ASSERT_FALSE(RAY_IS_ERR(loaded));
    TEST_ASSERT_EQ_I(loaded->type, RAY_SYM);
    TEST_ASSERT_EQ_PTR(loaded->sym_domain, rt);
    ray_release(loaded);

    ray_t* mapped = ray_col_mmap(ray_test_tmp(TMP_DOM_COL_PATH));
    TEST_ASSERT_FALSE(RAY_IS_ERR(mapped));
    TEST_ASSERT_EQ_I(mapped->type, RAY_SYM);
    TEST_ASSERT_EQ_PTR(mapped->sym_domain, rt);
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(mapped), rt);
    ray_release(mapped);

    ray_release(v);
    unlink(ray_test_tmp(TMP_DOM_COL_PATH));
    PASS();
}

/* ---- FILE domains over a real symfile ----------------------------------- */

static test_result_t test_domain_open_basic(void) {
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));

    int64_t id_h = ray_sym_intern("file_hello", 10);
    int64_t id_w = ray_sym_intern("file_world", 10);
    uint32_t count_at_save = ray_sym_count();
    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_DOM_SYM_PATH)), RAY_OK);

    ray_sym_domain_t* dom = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT(dom != ray_sym_runtime_domain(), "FILE domain is not the singleton");

    /* count matches the persisted dictionary */
    TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), (int64_t)count_at_save);

    /* find: hit + miss */
    TEST_ASSERT_EQ_I(ray_sym_domain_find(dom, "file_hello", 10), id_h);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(dom, "file_world", 10), id_w);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(dom, "file_absent", 11), -1);

    /* str round-trips: position resolves to the same bytes */
    ray_t* s = ray_sym_domain_str(dom, id_h);
    TEST_ASSERT_NOT_NULL(s);
    TEST_ASSERT_EQ_U(ray_str_len(s), 10);
    TEST_ASSERT_MEM_EQ(10, ray_str_ptr(s), "file_hello");
    /* borrowed: a second call returns the same atom */
    TEST_ASSERT_EQ_PTR(ray_sym_domain_str(dom, id_h), s);
    /* position 0 is the reserved empty string */
    ray_t* s0 = ray_sym_domain_str(dom, 0);
    TEST_ASSERT_NOT_NULL(s0);
    TEST_ASSERT_EQ_U(ray_str_len(s0), 0);
    /* out of range -> NULL */
    TEST_ASSERT_NULL(ray_sym_domain_str(dom, (int64_t)count_at_save));
    TEST_ASSERT_NULL(ray_sym_domain_str(dom, -1));

    /* path is the resolved file path */
    TEST_ASSERT_NOT_NULL(ray_sym_domain_path(dom));
    TEST_ASSERT(strstr(ray_sym_domain_path(dom), "rayforce_test_domain_sym") != NULL,
                "path mentions the symfile");

    /* The flip (Task 7b): FILE domains are writable — find-or-append
     * into the in-memory tail, persisted by flush (append-only:
     * existing positions never move). */
    int64_t new_pos = ray_sym_domain_intern(dom, "file_new", 8);
    TEST_ASSERT_EQ_I(new_pos, (int64_t)count_at_save);
    TEST_ASSERT_EQ_I(ray_sym_domain_intern(dom, "file_new", 8), new_pos);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), (int64_t)count_at_save + 1);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(dom, "file_new", 8), new_pos);
    ray_t* ns = ray_sym_domain_str(dom, new_pos);
    TEST_ASSERT_NOT_NULL(ns);
    TEST_ASSERT_EQ_U(ray_str_len(ns), 8);
    TEST_ASSERT_MEM_EQ(8, ray_str_ptr(ns), "file_new");
    /* append-only: prior positions and their borrowed atoms unchanged */
    TEST_ASSERT_EQ_PTR(ray_sym_domain_str(dom, id_h), s);

    /* flush persists base+tail; a fresh open sees the grown vocabulary */
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(dom, true), RAY_OK);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(dom, true), RAY_OK); /* idempotent */
    ray_sym_domain_release(dom);
    ray_sym_domain_t* re = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));
    TEST_ASSERT_NOT_NULL(re);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(re), (int64_t)count_at_save + 1);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(re, "file_new", 8), new_pos);
    ray_sym_domain_release(re);

    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    PASS();
}

/* ray_sym_domain_intern_batch: one batch with repeats spread over the hash
 * partitions, half the vocabulary already interned one by one.  Every
 * entry resolves to the position find() reports, repeats agree, the
 * pre-interned half keeps its positions, the count grows by exactly the
 * new distinct strings, a second identical batch changes nothing and ""
 * is position 0. */
static test_result_t test_domain_intern_batch(void) {
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    TEST_ASSERT_NOT_NULL(ray_pool_get());   /* parallel probe path */

    ray_sym_domain_t* dom = ray_sym_domain_open_or_create(ray_test_tmp(TMP_DOM_SYM_PATH));
    TEST_ASSERT_NOT_NULL(dom);

    enum { NV = 20000, NB = 60000, SL = 16 };
    char*        vocab  = (char*)ray_sys_alloc((size_t)NV * SL);
    int64_t*     pre    = (int64_t*)ray_sys_alloc((size_t)NV * sizeof(int64_t));
    int64_t*     seen   = (int64_t*)ray_sys_alloc((size_t)NV * sizeof(int64_t));
    const char** strs   = (const char**)ray_sys_alloc((size_t)NB * sizeof(char*));
    size_t*      lens   = (size_t*)ray_sys_alloc((size_t)NB * sizeof(size_t));
    uint32_t*    hashes = (uint32_t*)ray_sys_alloc((size_t)NB * sizeof(uint32_t));
    int64_t*     pos    = (int64_t*)ray_sys_alloc((size_t)NB * sizeof(int64_t));
    int64_t*     pos2   = (int64_t*)ray_sys_alloc((size_t)NB * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(vocab); TEST_ASSERT_NOT_NULL(pre); TEST_ASSERT_NOT_NULL(seen);
    TEST_ASSERT_NOT_NULL(strs); TEST_ASSERT_NOT_NULL(lens); TEST_ASSERT_NOT_NULL(hashes);
    TEST_ASSERT_NOT_NULL(pos); TEST_ASSERT_NOT_NULL(pos2);

    for (int v = 0; v < NV; v++) {
        snprintf(vocab + (size_t)v * SL, SL, "v%05d_%c", v, 'a' + v % 26);
        seen[v] = -1;
        pre[v] = -1;
    }
    for (int v = 0; v < NV / 2; v++) {
        const char* sv = vocab + (size_t)v * SL;
        pre[v] = ray_sym_domain_intern(dom, sv, strlen(sv));
        TEST_ASSERT(pre[v] > 0, "pre-intern gets a position");
    }
    int64_t count_before = ray_sym_domain_count(dom);
    TEST_ASSERT_EQ_I(count_before, NV / 2 + 1);   /* + reserved "" */

    for (int j = 0; j < NB; j++) {
        int v = (int)(((int64_t)j * 7919) % NV);   /* every string ~3 times */
        const char* sv = vocab + (size_t)v * SL;
        strs[j] = sv;
        lens[j] = strlen(sv);
        hashes[j] = (uint32_t)ray_hash_bytes(sv, lens[j]);
        pos[j] = -7;
    }
    TEST_ASSERT_TRUE(ray_sym_domain_intern_batch(dom, NB, strs, lens, hashes, pos));
    TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), NV + 1);

    for (int j = 0; j < NB; j++) {
        int v = (int)(((int64_t)j * 7919) % NV);
        TEST_ASSERT(pos[j] > 0 && pos[j] <= NV, "position in range, never 0");
        if (seen[v] < 0) seen[v] = pos[j];
        TEST_ASSERT_EQ_I(pos[j], seen[v]);                        /* repeats agree */
        if (pre[v] >= 0) TEST_ASSERT_EQ_I(pos[j], pre[v]);        /* hits keep their position */
        TEST_ASSERT_EQ_I(ray_sym_domain_find(dom, strs[j], lens[j]), pos[j]);
        ray_t* a = ray_sym_domain_str(dom, pos[j]);
        TEST_ASSERT_NOT_NULL(a);
        TEST_ASSERT_EQ_U(ray_str_len(a), lens[j]);
        TEST_ASSERT_MEM_EQ(lens[j], ray_str_ptr(a), strs[j]);
    }
    /* distinct positions: every vocabulary entry got exactly one */
    for (int v = 0; v < NV; v++) TEST_ASSERT(seen[v] > 0, "every string appeared");

    /* the same batch again: all hits, nothing appended */
    for (int j = 0; j < NB; j++) pos2[j] = -7;
    TEST_ASSERT_TRUE(ray_sym_domain_intern_batch(dom, NB, strs, lens, hashes, pos2));
    TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), NV + 1);
    for (int j = 0; j < NB; j++) TEST_ASSERT_EQ_I(pos2[j], pos[j]);

    /* "" resolves to the reserved position 0; a fresh string still appends */
    {
        const char* two[2] = { "", "brand_new_entry" };
        size_t tl[2] = { 0, strlen("brand_new_entry") };
        uint32_t th[2] = { (uint32_t)ray_hash_bytes("", 0), (uint32_t)ray_hash_bytes(two[1], tl[1]) };
        int64_t tp[2] = { -7, -7 };
        TEST_ASSERT_TRUE(ray_sym_domain_intern_batch(dom, 2, two, tl, th, tp));
        TEST_ASSERT_EQ_I(tp[0], 0);
        TEST_ASSERT_EQ_I(tp[1], NV + 1);
        TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), NV + 2);
    }

    /* the flushed file reopens with the same vocabulary */
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(dom, false), RAY_OK);
    ray_sym_domain_release(dom);
    ray_sym_domain_t* re = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));
    TEST_ASSERT_NOT_NULL(re);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(re), NV + 2);
    for (int j = 0; j < NB; j += 997)
        TEST_ASSERT_EQ_I(ray_sym_domain_find(re, strs[j], lens[j]), pos[j]);
    ray_sym_domain_release(re);

    ray_sys_free(vocab); ray_sys_free(pre); ray_sys_free(seen);
    ray_sys_free(strs); ray_sys_free(lens); ray_sys_free(hashes);
    ray_sys_free(pos); ray_sys_free(pos2);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    PASS();
}

/* A cancelled pool dispatch can skip tasks while still returning normally.
 * The batch intern must not classify misses or commit dedupe output from
 * arrays those skipped tasks never filled. */
static test_result_t test_domain_intern_batch_cancel(void) {
    unlink(TMP_DOM_SYM_PATH);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    ray_sym_domain_t* dom = ray_sym_domain_open_or_create(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT_EQ_I(ray_sym_domain_intern(dom, "seed", 4), 1);
    int64_t before = ray_sym_domain_count(dom);

    enum { N = 8192, SL = 24 };
    char* storage = ray_sys_alloc((size_t)N * SL);
    const char** strs = ray_sys_alloc((size_t)N * sizeof(*strs));
    size_t* lens = ray_sys_alloc((size_t)N * sizeof(*lens));
    uint32_t* hashes = ray_sys_alloc((size_t)N * sizeof(*hashes));
    int64_t* out = ray_sys_alloc((size_t)N * sizeof(*out));
    TEST_ASSERT_NOT_NULL(storage); TEST_ASSERT_NOT_NULL(strs);
    TEST_ASSERT_NOT_NULL(lens); TEST_ASSERT_NOT_NULL(hashes); TEST_ASSERT_NOT_NULL(out);
    for (int64_t i = 0; i < N; i++) {
        snprintf(storage + (size_t)i * SL, SL, "cancel-%07lld", (long long)i);
        strs[i] = storage + (size_t)i * SL;
        lens[i] = strlen(strs[i]);
        hashes[i] = (uint32_t)ray_hash_bytes(strs[i], lens[i]);
    }

    /* out is zero-filled: a skipped probe task then leaves "hits" at
     * position 0 behind, which the pre-fix code took as a complete probe
     * with no misses and returned true with those ids. */
    const int phases[] = {RAY_SYM_DOMAIN_CANCEL_PROBE, RAY_SYM_DOMAIN_CANCEL_DEDUPE};
    for (size_t p = 0; p < sizeof(phases) / sizeof(phases[0]); p++) {
        memset(out, 0, (size_t)N * sizeof(*out));
        ray_sym_domain_batch_cancel_for_test(phases[p]);
        TEST_ASSERT_FALSE(ray_sym_domain_intern_batch(dom, N, strs, lens, hashes, out));
        TEST_ASSERT_TRUE(ray_interrupted());
        ray_clear_interrupt();
        TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), before);
        for (int64_t i = 0; i < N; i += 257)
            TEST_ASSERT_EQ_I(ray_sym_domain_find(dom, strs[i], lens[i]), -1);
    }

    /* A cancel that lands once the commit has begun is too late to stop
     * it: the parallel insert skips tasks, the caller completes them, and
     * the batch is published whole. */
    ray_sym_domain_batch_cancel_for_test(RAY_SYM_DOMAIN_CANCEL_INSERT);
    TEST_ASSERT_TRUE(ray_sym_domain_intern_batch(dom, N, strs, lens, hashes, out));
    TEST_ASSERT_TRUE(ray_interrupted());
    ray_clear_interrupt();
    TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), before + N);
    for (int64_t i = 0; i < N; i++)
        TEST_ASSERT_EQ_I(ray_sym_domain_find(dom, strs[i], lens[i]), out[i]);
    for (int64_t i = 0; i < N; i += 257)
        TEST_ASSERT_EQ_I(out[i], before + i);

    /* And a second batch of new strings, uncancelled, lands after them. */
    for (int64_t i = 0; i < N; i++) {
        snprintf(storage + (size_t)i * SL, SL, "second-%07lld", (long long)i);
        lens[i] = strlen(strs[i]);
        hashes[i] = (uint32_t)ray_hash_bytes(strs[i], lens[i]);
    }
    TEST_ASSERT_TRUE(ray_sym_domain_intern_batch(dom, N, strs, lens, hashes, out));
    TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), before + 2 * N);
    for (int64_t i = 0; i < N; i += 257)
        TEST_ASSERT_EQ_I(ray_sym_domain_find(dom, strs[i], lens[i]), out[i]);

    ray_sym_domain_release(dom);
    ray_sys_free(storage); ray_sys_free(strs); ray_sys_free(lens);
    ray_sys_free(hashes); ray_sys_free(out);
    unlink(TMP_DOM_SYM_PATH);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    PASS();
}

enum { DOM_CONCURRENT_TASKS = 32, DOM_CONCURRENT_BATCH = 8192,
       DOM_CONCURRENT_VOCAB = 32768, DOM_CONCURRENT_STRING = 32 };
typedef struct {
    ray_sym_domain_t* domain;
    char* vocabulary;
    int64_t* positions;
    bool ok[DOM_CONCURRENT_TASKS];
} domain_concurrent_batch_t;

static void domain_concurrent_batch_task(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    domain_concurrent_batch_t* ctx = raw;
    const char* strings[DOM_CONCURRENT_BATCH];
    size_t lengths[DOM_CONCURRENT_BATCH];
    uint32_t hashes[DOM_CONCURRENT_BATCH];
    for (int64_t task = start; task < end; task++) {
        for (int i = 0; i < DOM_CONCURRENT_BATCH; i++) {
            int v = (task*1024 + i%4096)%DOM_CONCURRENT_VOCAB;
            strings[i] = ctx->vocabulary + v*DOM_CONCURRENT_STRING;
            lengths[i] = strlen(strings[i]);
            hashes[i] = (uint32_t)ray_hash_bytes(strings[i], lengths[i]);
        }
        ctx->ok[task] = ray_sym_domain_intern_batch(ctx->domain, DOM_CONCURRENT_BATCH,
            strings, lengths, hashes, ctx->positions + task*DOM_CONCURRENT_BATCH);
    }
}

/* Overlapping batches grow the shared index while other workers probe it.
 * Every task has repeats, and adjacent tasks share most of their vocabulary.
 * Check all returned positions and the persisted domain, including a second
 * all-hit pass after the concurrent growth. */
static test_result_t test_domain_intern_batch_concurrent(void) {
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH)); unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    domain_concurrent_batch_t ctx = {0};
    ctx.domain = ray_sym_domain_open_or_create(ray_test_tmp(TMP_DOM_SYM_PATH));
    ctx.vocabulary = ray_sys_alloc(DOM_CONCURRENT_VOCAB*DOM_CONCURRENT_STRING);
    ctx.positions = ray_sys_alloc(DOM_CONCURRENT_TASKS*DOM_CONCURRENT_BATCH*sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(ctx.domain); TEST_ASSERT_NOT_NULL(ctx.vocabulary); TEST_ASSERT_NOT_NULL(ctx.positions);
    for (int v = 0; v < DOM_CONCURRENT_VOCAB; v++)
        snprintf(ctx.vocabulary + v*DOM_CONCURRENT_STRING, DOM_CONCURRENT_STRING,
                 "parallel-%05d-%08x", v, (unsigned)v*7919u);
    for (int pass = 0; pass < 2; pass++) {
        ray_pool_dispatch_n(ray_pool_get(), domain_concurrent_batch_task, &ctx, DOM_CONCURRENT_TASKS);
        TEST_ASSERT_EQ_I(ray_sym_domain_count(ctx.domain), DOM_CONCURRENT_VOCAB+1);
        for (int task = 0; task < DOM_CONCURRENT_TASKS; task++) {
            TEST_ASSERT_TRUE(ctx.ok[task]);
            for (int i = 0; i < DOM_CONCURRENT_BATCH; i++) {
                int v = (task*1024 + i%4096)%DOM_CONCURRENT_VOCAB;
                const char* expected = ctx.vocabulary + v*DOM_CONCURRENT_STRING;
                int64_t pos = ctx.positions[task*DOM_CONCURRENT_BATCH+i];
                TEST_ASSERT(pos > 0 && pos <= DOM_CONCURRENT_VOCAB, "concurrent position in range");
                ray_t* actual = ray_sym_domain_str(ctx.domain, pos);
                TEST_ASSERT_NOT_NULL(actual);
                TEST_ASSERT_EQ_U(ray_str_len(actual), strlen(expected));
                TEST_ASSERT_MEM_EQ(strlen(expected), ray_str_ptr(actual), expected);
                TEST_ASSERT_EQ_I(ray_sym_domain_find(ctx.domain, expected, strlen(expected)), pos);
            }
        }
        TEST_ASSERT_EQ_I(ray_sym_domain_flush(ctx.domain, false), RAY_OK);
        ray_sym_domain_release(ctx.domain);
        ctx.domain = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));
        TEST_ASSERT_NOT_NULL(ctx.domain);
    }
    ray_sym_domain_release(ctx.domain);
    ray_sys_free(ctx.vocabulary); ray_sys_free(ctx.positions);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH)); unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    PASS();
}

/* Task 7b: open_or_create on a missing file yields an empty writable
 * domain; "" is seeded at position 0 by the first intern; flush creates
 * the file; verify-base-unchanged makes a racing writer LOUD. */
static test_result_t test_domain_create_flush_concurrent(void) {
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));

    /* plain open of a missing file still fails */
    TEST_ASSERT_NULL(ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH)));

    ray_sym_domain_t* dom = ray_sym_domain_open_or_create(ray_test_tmp(TMP_DOM_SYM_PATH));
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), 0);

    /* first intern of a real symbol seeds "" at position 0 */
    int64_t p = ray_sym_domain_intern(dom, "cre_a", 5);
    TEST_ASSERT_EQ_I(p, 1);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), 2);
    ray_t* s0 = ray_sym_domain_str(dom, 0);
    TEST_ASSERT_NOT_NULL(s0);
    TEST_ASSERT_EQ_U(ray_str_len(s0), 0);

    /* flush creates the file with "" first */
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(dom, false), RAY_OK);
    {
        FILE* f = fopen(ray_test_tmp(TMP_DOM_SYM_PATH), "rb");
        TEST_ASSERT_NOT_NULL(f);
        uint32_t magic = 0, len0 = 1;
        int64_t cnt = -1;
        TEST_ASSERT_EQ_I(fread(&magic, 4, 1, f), 1);
        TEST_ASSERT_EQ_I(fread(&cnt, 8, 1, f), 1);
        TEST_ASSERT_EQ_I(fread(&len0, 4, 1, f), 1);
        fclose(f);
        TEST_ASSERT_EQ_U(magic, 0x4C525453u);
        TEST_ASSERT_EQ_I(cnt, 2);
        TEST_ASSERT_EQ_U(len0, 0);
    }

    /* concurrent-writer detection: another writer replaces the file
     * under us; the next flush of OUR dirty tail must fail loudly. */
    TEST_ASSERT_EQ_I(ray_sym_domain_intern(dom, "cre_b", 5), 2);
    {
        FILE* f = fopen(ray_test_tmp(TMP_DOM_SYM_PATH), "wb");
        TEST_ASSERT_NOT_NULL(f);
        uint32_t magic = 0x4C525453u;
        int64_t cnt = 1;
        uint32_t len0 = 0;
        fwrite(&magic, 4, 1, f);
        fwrite(&cnt, 8, 1, f);
        fwrite(&len0, 4, 1, f);
        fclose(f);
    }
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(dom, false), RAY_ERR_CORRUPT);

    ray_sym_domain_release(dom);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".tmp"));
    PASS();
}

/* Heap-recycle isolation for the process-global FILE-domain cache.
 *
 * A domain's atoms are ray_str objects on the buddy heap, but the cache
 * (g_domains) is process-global and outlives a per-test
 * ray_heap_destroy.  Without the ray_sym_domain_drop_heap() hook the
 * cache keeps an entry whose atoms were freed with their heap, so the
 * next open of that path on a fresh heap reuses the stale domain — a
 * use-after-free that surfaces as the next open/extend reading freed
 * atoms (NULL/garbage domain, or a SEGV once the pages are reused).
 *
 * This exercises that path directly (own heap lifecycle, hence NULL
 * setup/teardown): open a FILE domain, leak it into the cache, recycle
 * the heap, churn allocations to reuse the freed region, then re-open
 * the same path with a divergent file.  Note: the UAF does not fault
 * deterministically (freed pages often stay mapped), so this is not a
 * hard pre/post oracle — it is an ASan-backed guard that the recycle +
 * reopen stays clean and the drop hook keeps the cache coherent. */
#define TMP_DOM_RECYCLE_PATH "/tmp/rayforce_test_domain_recycle_sym"
static test_result_t test_domain_survives_heap_recycle(void) {
    unlink(ray_test_tmp(TMP_DOM_RECYCLE_PATH));
    unlink(ray_test_tmp(TMP_DOM_RECYCLE_PATH ".lk"));

    /* --- heap A: open a domain with a SMALL vocabulary --- */
    ray_heap_init();
    (void)ray_sym_init();
    (void)ray_sym_intern("recyc_a", 7);
    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_DOM_RECYCLE_PATH)), RAY_OK);
    ray_sym_domain_t* d1 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_RECYCLE_PATH));
    TEST_ASSERT_NOT_NULL(d1);          /* atoms now live on heap A */
    /* Deliberately DO NOT release d1 — it stays in the global cache,
     * exactly the leak that exposed the dangling bug. */
    ray_sym_destroy();
    ray_heap_destroy();                /* must drop d1 from the cache */

    /* --- heap B (fresh): churn allocations to reuse heap A's freed
     * pages, then write a DIVERGENT (larger) file at the same path --- */
    ray_heap_init();
    (void)ray_sym_init();
    for (int i = 0; i < 256; i++) {    /* overwrite heap A's freed region */
        char b[32]; int n = snprintf(b, sizeof b, "churn_%d", i);
        ray_t* v = ray_str(b, (size_t)n);
        if (v && !RAY_IS_ERR(v)) ray_release(v);
    }
    (void)ray_sym_intern("recyc_a", 7);
    (void)ray_sym_intern("recyc_b", 7);     /* different vocabulary/size */
    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_DOM_RECYCLE_PATH)), RAY_OK);
    /* Re-open the SAME path.  Pre-fix: cache hit on the stale d1; the
     * size differs so dom_extend dereferences d1's atoms (freed, now
     * overwritten by the churn above) → SEGV or garbage.  Post-fix: the
     * stale entry is gone, so this builds a fresh domain. */
    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_RECYCLE_PATH));
    TEST_ASSERT_NOT_NULL(d2);
    ray_t* s0 = ray_sym_domain_str(d2, 0);  /* touch the atoms */
    TEST_ASSERT_NOT_NULL(s0);
    TEST_ASSERT_EQ_U(ray_str_len(s0), 0);   /* position 0 is "" */
    ray_sym_domain_release(d2);

    unlink(ray_test_tmp(TMP_DOM_RECYCLE_PATH));
    unlink(ray_test_tmp(TMP_DOM_RECYCLE_PATH ".lk"));
    ray_sym_destroy();
    ray_heap_destroy();
    PASS();
}

static test_result_t test_domain_open_identity_and_release(void) {
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));

    (void)ray_sym_intern("ident_x", 7);
    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_DOM_SYM_PATH)), RAY_OK);

    /* Same resolved path => same object (pointer equality = identity). */
    ray_sym_domain_t* d1 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));
    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));
    TEST_ASSERT_NOT_NULL(d1);
    TEST_ASSERT_EQ_PTR(d1, d2);

    /* retain/release are real on FILE domains */
    ray_sym_domain_retain(d1);
    ray_sym_domain_release(d1);

    ray_sym_domain_release(d1);
    ray_sym_domain_release(d2);

    /* Last release dropped the cache entry: a fresh open must build a
     * fresh, fully functional mapping (and not crash under ASan). */
    ray_sym_domain_t* d3 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));
    TEST_ASSERT_NOT_NULL(d3);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d3, "ident_x", 7),
                     ray_sym_find("ident_x", 7));
    ray_sym_domain_release(d3);

    /* Missing file -> NULL, no crash. */
    TEST_ASSERT_NULL(ray_sym_domain_open(ray_test_tmp("/tmp/rayforce_test_domain_nonexistent")));

    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    PASS();
}

/* ---- Phase 2 Task 1: resolution helpers + adopt-domain ------------------- */

/* ray_sym_vec_cell on a runtime-domain vec must be exactly equivalent to
 * the legacy two-step (ray_read_sym + ray_sym_str) — same borrowed atom. */
static test_result_t test_domain_vec_cell_runtime_equiv(void) {
    int64_t ida = ray_sym_intern("cell_a", 6);
    int64_t idb = ray_sym_intern("cell_b", 6);

    ray_t* v = ray_sym_vec_new(RAY_SYM_W64, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    v->len = 3;
    int64_t* d = (int64_t*)ray_data(v);
    d[0] = ida; d[1] = idb; d[2] = ida;

    for (int64_t i = 0; i < 3; i++) {
        int64_t id = ray_read_sym(ray_data(v), i, RAY_SYM, v->attrs);
        TEST_ASSERT_EQ_PTR(ray_sym_vec_cell(v, i), ray_sym_str(id));
    }

    /* narrow width takes the same path through ray_read_sym */
    ray_t* v8 = ray_sym_vec_new(RAY_SYM_W8, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v8));
    v8->len = 2;
    ((uint8_t*)ray_data(v8))[0] = (uint8_t)ida;
    ((uint8_t*)ray_data(v8))[1] = (uint8_t)idb;
    TEST_ASSERT_EQ_PTR(ray_sym_vec_cell(v8, 0), ray_sym_str(ida));
    TEST_ASSERT_EQ_PTR(ray_sym_vec_cell(v8, 1), ray_sym_str(idb));

    /* slices resolve data AND domain through the parent */
    ray_t* s = ray_vec_slice(v, 1, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(s));
    TEST_ASSERT_EQ_PTR(ray_sym_vec_cell(s, 0), ray_sym_str(idb));
    TEST_ASSERT_EQ_PTR(ray_sym_vec_cell(s, 1), ray_sym_str(ida));

    ray_release(s);
    ray_release(v8);
    ray_release(v);
    PASS();
}

/* ray_sym_vec_lookup on a runtime vec delegates to the global find:
 * hit returns the interned id, miss returns -1 (matches nothing). */
static test_result_t test_domain_vec_lookup_hit_miss(void) {
    int64_t ida = ray_sym_intern("lkp_hit", 7);

    ray_t* v = ray_sym_vec_new(RAY_SYM_W64, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    v->len = 1;
    ((int64_t*)ray_data(v))[0] = ida;

    TEST_ASSERT_EQ_I(ray_sym_vec_lookup(v, "lkp_hit", 7), ida);
    TEST_ASSERT_EQ_I(ray_sym_vec_lookup(v, "lkp_hit", 7),
                     ray_sym_find("lkp_hit", 7));
    TEST_ASSERT_EQ_I(ray_sym_vec_lookup(v, "lkp_missing", 11), -1);

    /* slice: domain through the parent */
    ray_t* s = ray_vec_slice(v, 0, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(s));
    TEST_ASSERT_EQ_I(ray_sym_vec_lookup(s, "lkp_hit", 7), ida);
    ray_release(s);
    ray_release(v);
    PASS();
}

/* adopt_domain: ref balance with a real FILE domain (ASan is the leak
 * oracle), plus cell/lookup resolution through the adopted domain. */
static test_result_t test_domain_adopt_domain_refcount(void) {
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));

    (void)ray_sym_intern("adopt_x", 7);
    (void)ray_sym_intern("adopt_y", 7);
    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_DOM_SYM_PATH)), RAY_OK);

    ray_sym_domain_t* dom = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));
    TEST_ASSERT_NOT_NULL(dom);

    int64_t pos_x = ray_sym_domain_find(dom, "adopt_x", 7);
    int64_t pos_y = ray_sym_domain_find(dom, "adopt_y", 7);
    TEST_ASSERT(pos_x >= 0 && pos_y >= 0, "positions resolve");

    /* a: heap vec manually attached to the FILE domain (simulates the
     * Task-7 load path; the vec holds its own ref, dropped on free). */
    ray_t* a = ray_sym_vec_new(RAY_SYM_W64, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(a));
    a->len = 2;
    ((int64_t*)ray_data(a))[0] = pos_x;
    ((int64_t*)ray_data(a))[1] = pos_y;
    ray_sym_domain_retain(dom);
    a->sym_domain = dom;

    /* helpers resolve through the FILE domain, not the global table */
    ray_t* sx = ray_sym_vec_cell(a, 0);
    TEST_ASSERT_NOT_NULL(sx);
    TEST_ASSERT_EQ_U(ray_str_len(sx), 7);
    TEST_ASSERT_MEM_EQ(7, ray_str_ptr(sx), "adopt_x");
    TEST_ASSERT_EQ_I(ray_sym_vec_lookup(a, "adopt_y", 7), pos_y);
    TEST_ASSERT_EQ_I(ray_sym_vec_lookup(a, "adopt_absent", 12), -1);

    /* b adopts a's domain: out's runtime ref is a no-op release, the FILE
     * domain is retained. */
    ray_t* b = ray_sym_vec_new(RAY_SYM_W64, 0);
    TEST_ASSERT_FALSE(RAY_IS_ERR(b));
    ray_sym_vec_adopt_domain(b, a);
    TEST_ASSERT_EQ_PTR(b->sym_domain, dom);
    TEST_ASSERT_EQ_PTR(a->sym_domain, dom);

    /* idempotent: adopting the same domain again must not unbalance */
    ray_sym_vec_adopt_domain(b, a);
    TEST_ASSERT_EQ_PTR(b->sym_domain, dom);

    /* adopting a runtime vec's domain over a FILE ref releases the FILE ref */
    ray_t* r = ray_sym_vec_new(RAY_SYM_W64, 0);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_sym_vec_adopt_domain(b, r);
    TEST_ASSERT_EQ_PTR(b->sym_domain, ray_sym_runtime_domain());

    /* non-SYM pairs are a no-op */
    ray_t* i64v = ray_vec_new(RAY_I64, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(i64v));
    ray_sym_vec_adopt_domain(i64v, a);
    TEST_ASSERT(i64v->sym_domain != dom, "non-SYM out untouched");
    ray_sym_vec_adopt_domain(b, i64v);
    TEST_ASSERT_EQ_PTR(b->sym_domain, ray_sym_runtime_domain());
    ray_release(i64v);

    /* re-adopt the FILE domain into b so b's FREE path (heap.c owned-ref
     * release) carries one of the outstanding refs. */
    ray_sym_vec_adopt_domain(b, a);
    TEST_ASSERT_EQ_PTR(b->sym_domain, dom);

    ray_release(r);
    ray_release(b);              /* drops b's adopt ref */
    ray_release(a);              /* drops a's manual attach ref */
    ray_sym_domain_release(dom); /* drops the open ref — last one */

    /* Balance proof: the cache entry must be gone; a fresh open builds a
     * fully functional mapping (ASan flags any leak/double-free). */
    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));
    TEST_ASSERT_NOT_NULL(d2);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d2, "adopt_x", 7), pos_x);
    ray_sym_domain_release(d2);

    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    PASS();
}

/* ---- Phase 2 Task 2: pivot output-vec adoption --------------------------- */

/* Pivot needs the full eval runtime, not just heap + sym table. */
static ray_runtime_t* pvt_rt;
static void domain_rt_setup(void)    { pvt_rt = ray_runtime_create(0, NULL); }
static void domain_rt_teardown(void) {
    domain_ix_cleanup();
    unsetenv("RAY_SYM_PRELOAD");   /* what test_domain_preload_readers sets */
    ray_clear_interrupt();
#ifdef DEBUG
    ray_sym_domain_batch_cancel_for_test(0);
#endif
    ray_agg_engine_v2 = true;
    ray_sym_domain_test_hook(NULL);
    ray_runtime_destroy(pvt_rt);
}

/* A SYM index column carrying a FILE domain must hand that domain to the
 * pivot output's index column (the output raw-copies cell ids, so it must
 * resolve over the same dictionary).  Meaningful even pre-flip: col_vec_new
 * attaches the runtime singleton, and only the adopt call at the pivot
 * scatter site transfers the FILE-domain pointer. */
static test_result_t test_domain_pivot_index_adopts(void) {
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));

    int64_t id_A = ray_sym_intern("pd_A", 4);
    int64_t id_B = ray_sym_intern("pd_B", 4);
    int64_t id_x = ray_sym_intern("pd_x", 4);
    int64_t id_y = ray_sym_intern("pd_y", 4);
    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_DOM_SYM_PATH)), RAY_OK);

    ray_sym_domain_t* dom = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));
    TEST_ASSERT_NOT_NULL(dom);

    /* Index col 'a': manually attached to the FILE domain (positions
     * coincide with global ids — the symfile was saved just above). */
    ray_t* a = ray_sym_vec_new(RAY_SYM_W64, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(a));
    a->len = 4;
    int64_t* ad = (int64_t*)ray_data(a);
    ad[0] = id_A; ad[1] = id_A; ad[2] = id_B; ad[3] = id_B;
    ray_sym_domain_retain(dom);
    a->sym_domain = dom;

    /* Pivot col 'c' and value col 'v' stay runtime-domain. */
    ray_t* cv = ray_sym_vec_new(RAY_SYM_W64, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(cv));
    cv->len = 4;
    int64_t* cd = (int64_t*)ray_data(cv);
    cd[0] = id_x; cd[1] = id_y; cd[2] = id_x; cd[3] = id_y;
    ray_t* v = ray_vec_new(RAY_I64, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    v->len = 4;
    int64_t* vd = (int64_t*)ray_data(v);
    vd[0] = 1; vd[1] = 2; vd[2] = 3; vd[3] = 4;

    ray_t* t = ray_table_new(3);
    t = ray_table_add_col(t, ray_sym_intern("a", 1), a);
    t = ray_table_add_col(t, ray_sym_intern("c", 1), cv);
    t = ray_table_add_col(t, ray_sym_intern("v", 1), v);
    ray_release(a); ray_release(cv); ray_release(v);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));

    int64_t tname = ray_sym_intern("pvtdom_t", 8);
    TEST_ASSERT_EQ_I(ray_env_set(tname, t), RAY_OK);

    ray_t* r = ray_eval_str("(pivot pvtdom_t ['a] 'c 'v sum)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 2);

    ray_t* out_a = ray_table_get_col(r, ray_sym_intern("a", 1));
    TEST_ASSERT_NOT_NULL(out_a);
    TEST_ASSERT_EQ_I(out_a->type, RAY_SYM);
    /* The adoption under test: the output index col resolves over the
     * SOURCE column's FILE domain, not the runtime singleton. */
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(out_a), dom);

    /* And its cells resolve through that domain to the right strings. */
    for (int64_t i = 0; i < 2; i++) {
        ray_t* s = ray_sym_vec_cell(out_a, i);
        TEST_ASSERT_NOT_NULL(s);
        TEST_ASSERT_EQ_U(ray_str_len(s), 4);
        TEST_ASSERT_TRUE(memcmp(ray_str_ptr(s), "pd_A", 4) == 0 ||
                         memcmp(ray_str_ptr(s), "pd_B", 4) == 0);
    }

    ray_release(r);

    /* Drop the env binding, our table ref, then the open ref: every
     * FILE-domain ref must be back before teardown (fresh open proves the
     * cache entry died; ASan flags any imbalance). */
    ray_release(ray_eval_str("(set pvtdom_t 0)"));
    ray_release(t);
    ray_sym_domain_release(dom);

    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));
    TEST_ASSERT_NOT_NULL(d2);
    ray_sym_domain_release(d2);

    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    PASS();
}

/* ---- Phase 2 Task 3: query.c resolution / re-expression ------------------ */

#define TMP_DOM_QSYM_PATH "/tmp/rayforce_test_domain_qsym"

/* Build a DIVERGENT file-domain fixture: a symfile in which the
 * positions of "dq_a"/"dq_b" are SWAPPED relative to the current
 * runtime's global ids.  Technique: intern a→b, save the whole global
 * table, then restart the runtime (fresh sym table, identical builtin
 * prefix) and intern b→a.  Now resolving a cell id through the global
 * table yields the WRONG symbol — only domain-aware code stays correct.
 *
 * On return: pvt_rt is a FRESH runtime, *out_dom is the opened FILE
 * domain (caller releases), pos_a / pos_b receive the FILE positions
 * of dq_a/dq_b.  Returns false if the fixture could not be built. */
static int build_divergent_qsym_fixture(ray_sym_domain_t** out_dom,
                                        int64_t* pos_a, int64_t* pos_b) {
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH ".lk"));

    (void)ray_sym_intern("dq_a", 4);
    (void)ray_sym_intern("dq_b", 4);
    if (ray_sym_save(ray_test_tmp(TMP_DOM_QSYM_PATH)) != RAY_OK) return 0;

    /* Restart: fresh global table, REVERSED intern order. */
    ray_runtime_destroy(pvt_rt);
    pvt_rt = ray_runtime_create(0, NULL);
    if (!pvt_rt) return 0;
    (void)ray_sym_intern("dq_b", 4);
    (void)ray_sym_intern("dq_a", 4);

    ray_sym_domain_t* dom = ray_sym_domain_open(ray_test_tmp(TMP_DOM_QSYM_PATH));
    if (!dom) return 0;
    *pos_a = ray_sym_domain_find(dom, "dq_a", 4);
    *pos_b = ray_sym_domain_find(dom, "dq_b", 4);
    *out_dom = dom;
    return *pos_a >= 0 && *pos_b >= 0;
}

/* Table {k: SYM FILE-domain cells [pos_a pos_b], v: I64 [v0 v1]} bound
 * to env name `tname`.  Returns the owned table (caller releases). */
static ray_t* build_qsym_table(ray_sym_domain_t* dom, int64_t pos_a,
                               int64_t pos_b, int64_t v0, int64_t v1,
                               const char* tname) {
    ray_t* k = ray_sym_vec_new(RAY_SYM_W64, 2);
    if (!k || RAY_IS_ERR(k)) return NULL;
    k->len = 2;
    ((int64_t*)ray_data(k))[0] = pos_a;
    ((int64_t*)ray_data(k))[1] = pos_b;
    ray_sym_domain_retain(dom);
    k->sym_domain = dom;

    ray_t* v = ray_vec_new(RAY_I64, 2);
    if (!v || RAY_IS_ERR(v)) { ray_release(k); return NULL; }
    v->len = 2;
    ((int64_t*)ray_data(v))[0] = v0;
    ((int64_t*)ray_data(v))[1] = v1;

    ray_t* t = ray_table_new(2);
    t = ray_table_add_col(t, ray_sym_intern("k", 1), k);
    t = ray_table_add_col(t, ray_sym_intern("v", 1), v);
    ray_release(k); ray_release(v);
    if (!t || RAY_IS_ERR(t)) return NULL;
    if (ray_env_set(ray_sym_intern(tname, strlen(tname)), t) != RAY_OK) {
        ray_release(t);
        return NULL;
    }
    return t;
}

static int sym_cell_is(ray_t* col, int64_t row, const char* want) {
    ray_t* s = ray_sym_vec_cell(col, row);
    size_t n = strlen(want);
    return s && ray_str_len(s) == n && memcmp(ray_str_ptr(s), want, n) == 0;
}

/* Upsert's literal-vs-column key match (query.c): the runtime literal
 * 'dq_a must be resolved into the KEY COLUMN'S domain before the raw
 * row scan, and the rebuilt SYM column must re-express the untouched
 * cells through that domain.  With the divergent fixture, the legacy
 * global-id compare matches the WRONG row (silent wrong-symbol bug). */
static test_result_t test_domain_query_upsert_key_lookup(void) {
    ray_sym_domain_t* dom = NULL;
    int64_t pos_a = -1, pos_b = -1;
    TEST_ASSERT_TRUE(build_divergent_qsym_fixture(&dom, &pos_a, &pos_b));
    /* discrimination precondition: file positions != runtime ids */
    TEST_ASSERT(pos_a != ray_sym_intern("dq_a", 4), "fixture diverges");

    ray_t* t = build_qsym_table(dom, pos_a, pos_b, 10, 20, "dmq_t");
    TEST_ASSERT_NOT_NULL(t);

    ray_t* r = ray_eval_str("(upsert dmq_t 'k (list 'dq_a 99))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    /* match found in the file domain → UPDATE, not insert */
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 2);

    /* …and the row whose file-domain string is "dq_a" (row 0) got the
     * new value.  The legacy global compare matched row 1 instead. */
    ray_t* out_v = ray_table_get_col(r, ray_sym_intern("v", 1));
    TEST_ASSERT_NOT_NULL(out_v);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(out_v))[0], 99);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(out_v))[1], 20);

    /* The rebuilt SYM column is runtime-domain (it mixes the replacement
     * atom with re-expressed cells) and resolves to the right strings. */
    ray_t* out_k = ray_table_get_col(r, ray_sym_intern("k", 1));
    TEST_ASSERT_NOT_NULL(out_k);
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(out_k), ray_sym_runtime_domain());
    TEST_ASSERT_TRUE(sym_cell_is(out_k, 0, "dq_a"));
    TEST_ASSERT_TRUE(sym_cell_is(out_k, 1, "dq_b"));

    ray_release(r);
    ray_release(ray_eval_str("(set dmq_t 0)"));
    ray_release(t);
    ray_sym_domain_release(dom);

    /* ref balance: the cache entry must be gone (fresh open rebuilds) */
    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_QSYM_PATH));
    TEST_ASSERT_NOT_NULL(d2);
    ray_sym_domain_release(d2);

    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH ".lk"));
    PASS();
}

/* Insert's cell-to-output materialization (query.c): the rebuilt SYM
 * column re-expresses every copied cell through the SOURCE column's
 * FILE domain before mixing in the appended runtime atom.  The legacy
 * raw copy produced swapped strings under the divergent fixture. */
static test_result_t test_domain_query_insert_cell_reexpress(void) {
    ray_sym_domain_t* dom = NULL;
    int64_t pos_a = -1, pos_b = -1;
    TEST_ASSERT_TRUE(build_divergent_qsym_fixture(&dom, &pos_a, &pos_b));
    TEST_ASSERT(pos_a != ray_sym_intern("dq_a", 4), "fixture diverges");

    ray_t* t = build_qsym_table(dom, pos_a, pos_b, 1, 2, "dmi_t");
    TEST_ASSERT_NOT_NULL(t);

    ray_t* r = ray_eval_str("(insert dmi_t (list 'dq_a 3))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 3);

    ray_t* out_k = ray_table_get_col(r, ray_sym_intern("k", 1));
    TEST_ASSERT_NOT_NULL(out_k);
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(out_k), ray_sym_runtime_domain());
    TEST_ASSERT_TRUE(sym_cell_is(out_k, 0, "dq_a"));   /* was "dq_b" raw */
    TEST_ASSERT_TRUE(sym_cell_is(out_k, 1, "dq_b"));   /* was "dq_a" raw */
    TEST_ASSERT_TRUE(sym_cell_is(out_k, 2, "dq_a"));   /* appended atom  */

    ray_t* out_v = ray_table_get_col(r, ray_sym_intern("v", 1));
    TEST_ASSERT_NOT_NULL(out_v);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(out_v))[2], 3);

    ray_release(r);
    ray_release(ray_eval_str("(set dmi_t 0)"));
    ray_release(t);
    ray_sym_domain_release(dom);

    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_QSYM_PATH));
    TEST_ASSERT_NOT_NULL(d2);
    ray_sym_domain_release(d2);

    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH ".lk"));
    PASS();
}

/* ---- Phase 2 Task 3 follow-up: gather + atom-materialization chokepoints - */

/* gather_by_idx (lang/eval.c) raw-copies SYM cell ids from ONE source vec
 * into a fresh output vec, so the output must adopt the source's domain.
 * Driven through the select-by per-group gather: `s: k` collects each
 * group's slice of the FILE-domain column via gather_by_idx.  Under the
 * divergent fixture the legacy runtime-domain output resolved to SWAPPED
 * strings.  Second assertion: collection_elem (lang/internal.h) — the
 * `(at col i)` atom materialization must re-express the cell id through
 * the column's domain into a runtime id. */
static test_result_t test_domain_gather_adopts_domain(void) {
    ray_sym_domain_t* dom = NULL;
    int64_t pos_a = -1, pos_b = -1;
    TEST_ASSERT_TRUE(build_divergent_qsym_fixture(&dom, &pos_a, &pos_b));
    /* discrimination precondition: file positions != runtime ids */
    TEST_ASSERT(pos_a != ray_sym_intern("dq_a", 4), "fixture diverges");

    /* Table {k: SYM FILE-domain [a b a b], g: I64 [1 1 2 2]}. */
    ray_t* k = ray_sym_vec_new(RAY_SYM_W64, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(k));
    k->len = 4;
    int64_t* kd = (int64_t*)ray_data(k);
    kd[0] = pos_a; kd[1] = pos_b; kd[2] = pos_a; kd[3] = pos_b;
    ray_sym_domain_retain(dom);
    k->sym_domain = dom;

    ray_t* g = ray_vec_new(RAY_I64, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(g));
    g->len = 4;
    int64_t* gd = (int64_t*)ray_data(g);
    gd[0] = 1; gd[1] = 1; gd[2] = 2; gd[3] = 2;

    ray_t* t = ray_table_new(2);
    t = ray_table_add_col(t, ray_sym_intern("k", 1), k);
    t = ray_table_add_col(t, ray_sym_intern("g", 1), g);
    ray_release(k); ray_release(g);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("dmg_t", 5), t), RAY_OK);

    /* Per-group gather: each group's cell is gather_by_idx(k, group_rows)
     * — a fresh SYM vec that must resolve over the FILE domain. */
    ray_t* r = ray_eval_str("(select {from: dmg_t by: g s: k})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 2);

    ray_t* out_s = ray_table_get_col(r, ray_sym_intern("s", 1));
    TEST_ASSERT_NOT_NULL(out_s);
    TEST_ASSERT_EQ_I(out_s->type, RAY_LIST);
    ray_t** cells = (ray_t**)ray_data(out_s);
    for (int64_t gi = 0; gi < 2; gi++) {
        ray_t* cell = cells[gi];
        TEST_ASSERT_NOT_NULL(cell);
        TEST_ASSERT_EQ_I(cell->type, RAY_SYM);
        TEST_ASSERT_EQ_I(cell->len, 2);
        /* The adoption under test: the gathered vec resolves over the
         * SOURCE column's FILE domain, not the runtime singleton. */
        TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(cell), dom);
        TEST_ASSERT_TRUE(sym_cell_is(cell, 0, "dq_a"));  /* was "dq_b" raw */
        TEST_ASSERT_TRUE(sym_cell_is(cell, 1, "dq_b"));  /* was "dq_a" raw */
    }
    ray_release(r);

    /* collection_elem atom rule: (at k 1) reads cell id pos_b and must
     * return the RUNTIME atom for "dq_b" (raw copy yielded "dq_a"). */
    ray_t* a = ray_eval_str("(at (at dmg_t 'k) 1)");
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_FALSE(RAY_IS_ERR(a));
    TEST_ASSERT_EQ_I(a->type, -RAY_SYM);
    TEST_ASSERT_EQ_I(a->i64, ray_sym_intern("dq_b", 4));
    ray_release(a);

    ray_release(ray_eval_str("(set dmg_t 0)"));
    ray_release(t);
    ray_sym_domain_release(dom);

    /* ref balance: the cache entry must be gone (fresh open rebuilds) */
    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_QSYM_PATH));
    TEST_ASSERT_NOT_NULL(d2);
    ray_sym_domain_release(d2);

    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH ".lk"));
    PASS();
}

/* ---- Phase 2 Task 4: group/agg sweep -------------------------------------- */

/* Group-by over FILE-domain SYM columns (ops/group.c): the key output
 * copies raw cell ids from the source column and must adopt its domain
 * (query.c's KEY_READ raw compares depend on this invariant); FIRST/MIN
 * SYM aggregates emit raw cell ids of the value column and must both
 * resolve lex MIN through the COLUMN's domain and adopt it on the
 * output.  Built on the divergent fixture, every partial conversion
 * fails: no adoption ⇒ swapped strings; adoption without the lex-domain
 * fix ⇒ MIN picks the wrong cell; legacy ⇒ runtime-domain outputs. */
static test_result_t test_domain_group_by_adopts_domain(void) {
    ray_sym_domain_t* dom = NULL;
    int64_t pos_a = -1, pos_b = -1;
    TEST_ASSERT_TRUE(build_divergent_qsym_fixture(&dom, &pos_a, &pos_b));
    /* discrimination precondition: file positions != runtime ids */
    TEST_ASSERT(pos_a != ray_sym_intern("dq_a", 4), "fixture diverges");

    /* Table {k: SYM FILE [a a b b], v: SYM FILE [b a a b], n: I64 [1 2 3 4]}.
     * Group dq_a: v = {dq_b, dq_a} → first dq_b, min dq_a, sum 3.
     * Group dq_b: v = {dq_a, dq_b} → first dq_a, min dq_a, sum 7. */
    ray_t* k = ray_sym_vec_new(RAY_SYM_W64, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(k));
    k->len = 4;
    int64_t* kd = (int64_t*)ray_data(k);
    kd[0] = pos_a; kd[1] = pos_a; kd[2] = pos_b; kd[3] = pos_b;
    ray_sym_domain_retain(dom);
    k->sym_domain = dom;

    ray_t* v = ray_sym_vec_new(RAY_SYM_W64, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    v->len = 4;
    int64_t* vd = (int64_t*)ray_data(v);
    vd[0] = pos_b; vd[1] = pos_a; vd[2] = pos_a; vd[3] = pos_b;
    ray_sym_domain_retain(dom);
    v->sym_domain = dom;

    ray_t* nv = ray_vec_new(RAY_I64, 4);
    TEST_ASSERT_FALSE(RAY_IS_ERR(nv));
    nv->len = 4;
    int64_t* nd = (int64_t*)ray_data(nv);
    nd[0] = 1; nd[1] = 2; nd[2] = 3; nd[3] = 4;

    ray_t* t = ray_table_new(3);
    t = ray_table_add_col(t, ray_sym_intern("k", 1), k);
    t = ray_table_add_col(t, ray_sym_intern("v", 1), v);
    t = ray_table_add_col(t, ray_sym_intern("n", 1), nv);
    ray_release(k); ray_release(v); ray_release(nv);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("dmgb_t", 6), t), RAY_OK);

    ray_t* r = ray_eval_str(
        "(select {from: dmgb_t by: k f: (first v) mn: (min v) s: (sum n)})");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 2);

    /* (a) the key output adopts the source column's FILE domain and
     *     resolves to the right strings */
    ray_t* out_k = ray_table_get_col(r, ray_sym_intern("k", 1));
    TEST_ASSERT_NOT_NULL(out_k);
    TEST_ASSERT_EQ_I(out_k->type, RAY_SYM);
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(out_k), dom);

    /* locate each group's row by the key's domain-resolved string */
    int64_t row_a = sym_cell_is(out_k, 0, "dq_a") ? 0
                  : sym_cell_is(out_k, 1, "dq_a") ? 1 : -1;
    TEST_ASSERT(row_a >= 0, "group dq_a present");
    int64_t row_b = 1 - row_a;
    TEST_ASSERT_TRUE(sym_cell_is(out_k, row_b, "dq_b"));

    /* (b) FIRST on a SYM column: raw cell ids of v — adopted + resolved */
    ray_t* out_f = ray_table_get_col(r, ray_sym_intern("f", 1));
    TEST_ASSERT_NOT_NULL(out_f);
    TEST_ASSERT_EQ_I(out_f->type, RAY_SYM);
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(out_f), dom);
    TEST_ASSERT_TRUE(sym_cell_is(out_f, row_a, "dq_b"));  /* swapped raw */
    TEST_ASSERT_TRUE(sym_cell_is(out_f, row_b, "dq_a"));

    /* (c) MIN on a SYM column: lex order comes from the COLUMN's domain
     *     ("dq_a" < "dq_b" by FILE strings) and the output adopts it.
     *     Adoption without the lex-domain fix resolves "dq_b" here. */
    ray_t* out_mn = ray_table_get_col(r, ray_sym_intern("mn", 2));
    TEST_ASSERT_NOT_NULL(out_mn);
    TEST_ASSERT_EQ_I(out_mn->type, RAY_SYM);
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(out_mn), dom);
    TEST_ASSERT_TRUE(sym_cell_is(out_mn, row_a, "dq_a"));
    TEST_ASSERT_TRUE(sym_cell_is(out_mn, row_b, "dq_a"));

    /* numeric agg sanity (group identity not scrambled by the sweep) */
    ray_t* out_s = ray_table_get_col(r, ray_sym_intern("s", 1));
    TEST_ASSERT_NOT_NULL(out_s);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(out_s))[row_a], 3);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(out_s))[row_b], 7);
    ray_release(r);

    /* Scalar (no-by) reduction: LAST over the FILE-domain column must
     * surface "dq_b" whichever emit path runs (atom re-expression or
     * column adoption).  Legacy raw handling surfaced "dq_a". */
    ray_t* r2 = ray_eval_str("(select {from: dmgb_t l: (last v)})");
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(ray_table_nrows(r2), 1);
    ray_t* out_l = ray_table_get_col(r2, ray_sym_intern("l", 1));
    TEST_ASSERT_NOT_NULL(out_l);
    TEST_ASSERT_EQ_I(out_l->type, RAY_SYM);
    TEST_ASSERT_TRUE(sym_cell_is(out_l, 0, "dq_b"));
    ray_release(r2);

    ray_release(ray_eval_str("(set dmgb_t 0)"));
    ray_release(t);
    ray_sym_domain_release(dom);

    /* ref balance: the cache entry must be gone (fresh open rebuilds) */
    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_QSYM_PATH));
    TEST_ASSERT_NOT_NULL(d2);
    ray_sym_domain_release(d2);

    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH ".lk"));
    PASS();
}

/* ---- Phase 2 Task 5: kernel sweep ----------------------------------------- */

/* The R7 SYM eq/ne fast path (lang/eval.c): `(== col 'lit)` compares the
 * literal atom's id RAW against the column's cell ids in tight per-width
 * loops.  Over a FILE-domain column the literal must first be re-expressed
 * as a position in the COLUMN's domain; a literal absent from the domain
 * matches nothing (== all-false, != all-true).  With the divergent fixture
 * the legacy raw runtime-id compare selects the WRONG rows. */
static test_result_t test_domain_r7_eq_fast_path(void) {
    ray_sym_domain_t* dom = NULL;
    int64_t pos_a = -1, pos_b = -1;
    TEST_ASSERT_TRUE(build_divergent_qsym_fixture(&dom, &pos_a, &pos_b));
    /* discrimination precondition: file positions != runtime ids */
    TEST_ASSERT(pos_a != ray_sym_intern("dq_a", 4), "fixture diverges");

    ray_t* v = ray_sym_vec_new(RAY_SYM_W64, 3);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    v->len = 3;
    int64_t* vd = (int64_t*)ray_data(v);
    vd[0] = pos_a; vd[1] = pos_a; vd[2] = pos_b;
    ray_sym_domain_retain(dom);
    v->sym_domain = dom;
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("dmr7v", 5), v), RAY_OK);

    /* present literal, == : exactly the dq_a cells */
    ray_t* r = ray_eval_str("(== dmr7v 'dq_a)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, RAY_BOOL);
    TEST_ASSERT_EQ_I(r->len, 3);
    {
        const bool* b = (const bool*)ray_data(r);
        TEST_ASSERT_TRUE(b[0]);
        TEST_ASSERT_TRUE(b[1]);
        TEST_ASSERT_FALSE(b[2]);
    }
    ray_release(r);

    /* present literal, != : complement */
    r = ray_eval_str("(!= dmr7v 'dq_b)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->len, 3);
    {
        const bool* b = (const bool*)ray_data(r);
        TEST_ASSERT_TRUE(b[0]);
        TEST_ASSERT_TRUE(b[1]);
        TEST_ASSERT_FALSE(b[2]);
    }
    ray_release(r);

    /* absent literal ('dq_zz interns into the RUNTIME at parse but is
     * not in the FILE domain): == matches nothing, != matches all */
    r = ray_eval_str("(== dmr7v 'dq_zz)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->len, 3);
    {
        const bool* b = (const bool*)ray_data(r);
        TEST_ASSERT_FALSE(b[0]);
        TEST_ASSERT_FALSE(b[1]);
        TEST_ASSERT_FALSE(b[2]);
    }
    ray_release(r);

    r = ray_eval_str("(!= dmr7v 'dq_zz)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->len, 3);
    {
        const bool* b = (const bool*)ray_data(r);
        TEST_ASSERT_TRUE(b[0]);
        TEST_ASSERT_TRUE(b[1]);
        TEST_ASSERT_TRUE(b[2]);
    }
    ray_release(r);

    ray_release(ray_eval_str("(set dmr7v 0)"));
    ray_release(v);
    ray_sym_domain_release(dom);

    /* ref balance: the cache entry must be gone (fresh open rebuilds) */
    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_QSYM_PATH));
    TEST_ASSERT_NOT_NULL(d2);
    ray_sym_domain_release(d2);

    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH ".lk"));
    PASS();
}

/* Sort over a FILE-domain SYM key (ops/sort.c): both the lex rank LUT
 * (build_enum_rank) and the multi-key comparator materialize strings,
 * which must come from the COLUMN's domain.  With the divergent fixture
 * the legacy global resolution ranks the two symbols in the WRONG order
 * (file cells resolve to the swapped global strings), leaving the rows
 * unsorted; the converted path reorders them lexicographically.  Also
 * proves the sorted output adopts the key column's domain, and that
 * `(upper k)` (sym_elem in ops/internal.h) materializes through it. */
static test_result_t test_domain_sort_and_upper_resolve_domain(void) {
    ray_sym_domain_t* dom = NULL;
    int64_t pos_a = -1, pos_b = -1;
    TEST_ASSERT_TRUE(build_divergent_qsym_fixture(&dom, &pos_a, &pos_b));
    TEST_ASSERT(pos_a != ray_sym_intern("dq_a", 4), "fixture diverges");

    /* k = ["dq_b" "dq_a"] by FILE strings; v = [1 2] tracks the rows */
    ray_t* t = build_qsym_table(dom, pos_b, pos_a, 1, 2, "dmsrt_t");
    TEST_ASSERT_NOT_NULL(t);

    ray_t* r = ray_eval_str("(xasc dmsrt_t 'k)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 2);

    ray_t* out_k = ray_table_get_col(r, ray_sym_intern("k", 1));
    TEST_ASSERT_NOT_NULL(out_k);
    TEST_ASSERT_EQ_I(out_k->type, RAY_SYM);
    /* lex order by the FILE domain's strings */
    TEST_ASSERT_TRUE(sym_cell_is(out_k, 0, "dq_a"));
    TEST_ASSERT_TRUE(sym_cell_is(out_k, 1, "dq_b"));
    /* sorted key output resolves over the key column's dictionary */
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(out_k), dom);

    /* the payload moved with its key row */
    ray_t* out_v = ray_table_get_col(r, ray_sym_intern("v", 1));
    TEST_ASSERT_NOT_NULL(out_v);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(out_v))[0], 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(out_v))[1], 1);
    ray_release(r);

    /* (upper k): exec_string_unary resolves each cell via sym_elem —
     * the strings must come from the FILE domain (legacy: swapped). */
    ray_t* r2 = ray_eval_str("(select {r: (upper k) from: dmsrt_t})");
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(ray_table_nrows(r2), 2);
    ray_t* out_r = ray_table_get_col(r2, ray_sym_intern("r", 1));
    TEST_ASSERT_NOT_NULL(out_r);
    TEST_ASSERT_EQ_I(out_r->type, RAY_SYM);
    TEST_ASSERT_TRUE(sym_cell_is(out_r, 0, "DQ_B"));  /* row order of t */
    TEST_ASSERT_TRUE(sym_cell_is(out_r, 1, "DQ_A"));
    ray_release(r2);

    ray_release(ray_eval_str("(set dmsrt_t 0)"));
    ray_release(t);
    ray_sym_domain_release(dom);

    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_QSYM_PATH));
    TEST_ASSERT_NOT_NULL(d2);
    ray_sym_domain_release(d2);

    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH ".lk"));
    PASS();
}

/* ---- Phase 2 Task 6: serde encode + join matching across domains --------- */

/* serde (store/serde.c): the wire format carries SYM cells as STRINGS, so
 * the encoder must resolve each cell through THE VEC's domain; the decoder
 * interns into the global table (runtime-domain output).  With the
 * divergent fixture the legacy global-resolution encoder wrote SWAPPED
 * strings onto the wire — the round-trip must preserve the FILE domain's
 * strings, re-expressed as runtime-domain output ids. */
static test_result_t test_domain_serde_sym_file_domain(void) {
    ray_sym_domain_t* dom = NULL;
    int64_t pos_a = -1, pos_b = -1;
    TEST_ASSERT_TRUE(build_divergent_qsym_fixture(&dom, &pos_a, &pos_b));
    TEST_ASSERT(pos_a != ray_sym_intern("dq_a", 4), "fixture diverges");

    ray_t* t = build_qsym_table(dom, pos_a, pos_b, 1, 2, "dser_t");
    TEST_ASSERT_NOT_NULL(t);

    ray_t* bytes = ray_ser(t);
    TEST_ASSERT_NOT_NULL(bytes);
    TEST_ASSERT_FALSE(RAY_IS_ERR(bytes));

    ray_t* back = ray_de(bytes);
    TEST_ASSERT_NOT_NULL(back);
    TEST_ASSERT_FALSE(RAY_IS_ERR(back));
    TEST_ASSERT_EQ_I(back->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(ray_table_nrows(back), 2);

    ray_t* out_k = ray_table_get_col(back, ray_sym_intern("k", 1));
    TEST_ASSERT_NOT_NULL(out_k);
    TEST_ASSERT_EQ_I(out_k->type, RAY_SYM);
    /* decode interns globally: the output is runtime-domain... */
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(out_k), ray_sym_runtime_domain());
    /* ...and carries the SAME STRINGS the file domain held — proving the
     * encoder resolved through the vec's domain, not the global table. */
    TEST_ASSERT_TRUE(sym_cell_is(out_k, 0, "dq_a"));
    TEST_ASSERT_TRUE(sym_cell_is(out_k, 1, "dq_b"));

    ray_t* out_v = ray_table_get_col(back, ray_sym_intern("v", 1));
    TEST_ASSERT_NOT_NULL(out_v);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(out_v))[0], 1);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(out_v))[1], 2);

    ray_release(back);
    ray_release(bytes);
    ray_release(ray_eval_str("(set dser_t 0)"));
    ray_release(t);
    ray_sym_domain_release(dom);

    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_QSYM_PATH));
    TEST_ASSERT_NOT_NULL(d2);
    ray_sym_domain_release(d2);

    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH ".lk"));
    PASS();
}

/* Hash join key MATCHING (ops/join.c): cells of the two key columns are
 * compared across the tables, and raw ids only compare within ONE domain.
 * hash_row_keys canonicalizes SYM cells to runtime ids and join_keys_eq
 * gates the raw compare on domain identity.  Under the divergent fixture
 * the runtime ids of dq_a/dq_b are exactly the SWAPPED file positions, so
 * the legacy raw compare paired every left row with the WRONG right row
 * (silent wrong-symbol bug); domain-aware matching pairs by string.  Also
 * pins the joined left SYM output adopting its source's FILE domain. */
static test_result_t test_domain_join_across_domains(void) {
    ray_sym_domain_t* dom = NULL;
    int64_t pos_a = -1, pos_b = -1;
    TEST_ASSERT_TRUE(build_divergent_qsym_fixture(&dom, &pos_a, &pos_b));
    TEST_ASSERT(pos_a != ray_sym_intern("dq_a", 4), "fixture diverges");

    /* Left: FILE-domain k ["dq_a" "dq_b"], v [1 2]. */
    ray_t* lt = build_qsym_table(dom, pos_a, pos_b, 1, 2, "djl_t");
    TEST_ASSERT_NOT_NULL(lt);

    /* Right: runtime-domain k ['dq_a 'dq_b], w [10 20]. */
    ray_t* rt = ray_eval_str(
        "(set djr_t (table [k w] (list [dq_a dq_b] [10 20])))");
    TEST_ASSERT_NOT_NULL(rt);
    TEST_ASSERT_FALSE(RAY_IS_ERR(rt));

    ray_t* r = ray_eval_str("(inner-join [k] djl_t djr_t)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 2);

    ray_t* out_k = ray_table_get_col(r, ray_sym_intern("k", 1));
    ray_t* out_v = ray_table_get_col(r, ray_sym_intern("v", 1));
    ray_t* out_w = ray_table_get_col(r, ray_sym_intern("w", 1));
    TEST_ASSERT_NOT_NULL(out_k);
    TEST_ASSERT_NOT_NULL(out_v);
    TEST_ASSERT_NOT_NULL(out_w);
    TEST_ASSERT_EQ_I(out_k->type, RAY_SYM);
    /* left gather output resolves over the left key column's dictionary */
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(out_k), dom);

    /* match by STRING, order-independent: dq_a↔(v 1, w 10), dq_b↔(2, 20).
     * The legacy raw compare produced (1, 20) / (2, 10). */
    for (int64_t i = 0; i < 2; i++) {
        int64_t v = ((int64_t*)ray_data(out_v))[i];
        int64_t w = ((int64_t*)ray_data(out_w))[i];
        if (sym_cell_is(out_k, i, "dq_a")) {
            TEST_ASSERT_EQ_I(v, 1);
            TEST_ASSERT_EQ_I(w, 10);
        } else {
            TEST_ASSERT_TRUE(sym_cell_is(out_k, i, "dq_b"));
            TEST_ASSERT_EQ_I(v, 2);
            TEST_ASSERT_EQ_I(w, 20);
        }
    }

    ray_release(r);
    ray_release(rt);
    ray_release(ray_eval_str("(set djl_t 0)"));
    ray_release(ray_eval_str("(set djr_t 0)"));
    ray_release(lt);
    ray_sym_domain_release(dom);

    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_QSYM_PATH));
    TEST_ASSERT_NOT_NULL(d2);
    ray_sym_domain_release(d2);

    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH ".lk"));
    PASS();
}

/* asof sort-merge eq-key matching (exec_window_join): when a SYM eq-key
 * pair spans two domains, the left side sorts and merges in the RIGHT
 * side's id space (asof_eq_lread).  Divergent fixture: the legacy raw
 * compare carried each left row to the WRONG right partition. */
static test_result_t test_domain_asof_join_across_domains(void) {
    ray_sym_domain_t* dom = NULL;
    int64_t pos_a = -1, pos_b = -1;
    TEST_ASSERT_TRUE(build_divergent_qsym_fixture(&dom, &pos_a, &pos_b));
    TEST_ASSERT(pos_a != ray_sym_intern("dq_a", 4), "fixture diverges");

    /* Left: FILE-domain k ["dq_a" "dq_b"], t TIME [2 2], p [1 2].
     * build_qsym_table gives {k v}; build the time column by hand. */
    ray_t* lt = build_qsym_table(dom, pos_a, pos_b, 1, 2, "dajl_t");
    TEST_ASSERT_NOT_NULL(lt);
    {
        ray_t* tv = ray_vec_new(RAY_TIME, 2);
        TEST_ASSERT_FALSE(RAY_IS_ERR(tv));
        tv->len = 2;
        ((int32_t*)ray_data(tv))[0] = 2;
        ((int32_t*)ray_data(tv))[1] = 2;
        ray_t* lt2 = ray_table_add_col(lt, ray_sym_intern("t", 1), tv);
        ray_release(tv);
        TEST_ASSERT_NOT_NULL(lt2);
        TEST_ASSERT_FALSE(RAY_IS_ERR(lt2));
        lt = lt2;
        TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("dajl_t", 6), lt), RAY_OK);
    }

    /* Right: runtime-domain k ['dq_a 'dq_b], t TIME [1 1], bid [10 20]. */
    ray_t* rt = ray_eval_str(
        "(set dajr_t (table [k t bid] "
        "(list [dq_a dq_b] [00:00:00.001 00:00:00.001] [10 20])))");
    TEST_ASSERT_NOT_NULL(rt);
    TEST_ASSERT_FALSE(RAY_IS_ERR(rt));

    ray_t* r = ray_eval_str("(asof-join [k t] dajl_t dajr_t)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(ray_table_nrows(r), 2);

    ray_t* out_k = ray_table_get_col(r, ray_sym_intern("k", 1));
    ray_t* out_b = ray_table_get_col(r, ray_sym_intern("bid", 3));
    TEST_ASSERT_NOT_NULL(out_k);
    TEST_ASSERT_NOT_NULL(out_b);
    /* output preserves left row order: ["dq_a" "dq_b"] by FILE strings */
    TEST_ASSERT_TRUE(sym_cell_is(out_k, 0, "dq_a"));
    TEST_ASSERT_TRUE(sym_cell_is(out_k, 1, "dq_b"));
    /* …each carrying the right row matched BY STRING (legacy: swapped) */
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(out_b))[0], 10);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(out_b))[1], 20);

    ray_release(r);
    ray_release(rt);
    ray_release(ray_eval_str("(set dajl_t 0)"));
    ray_release(ray_eval_str("(set dajr_t 0)"));
    ray_release(lt);
    ray_sym_domain_release(dom);

    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_QSYM_PATH));
    TEST_ASSERT_NOT_NULL(d2);
    ray_sym_domain_release(d2);

    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH ".lk"));
    PASS();
}

/* Parted-flatten / filter-compact materializers (ops/exec.c OP_SCAN cold
 * path + flatten_parted_col, ops/query.c query_materialize_parted_col,
 * ops/filter.c sel_compact): every one of them memcpy's SYM cell ids
 * verbatim out of the partition segments, so the flat output must adopt
 * the partitions' shared FILE domain.  Divergent fixture: without the
 * adopt, the raw ids resolve through the (swapped) runtime table and the
 * output names come back WRONG. */
static test_result_t test_domain_parted_flatten_adopts(void) {
    ray_sym_domain_t* dom = NULL;
    int64_t pos_a = -1, pos_b = -1;
    TEST_ASSERT_TRUE(build_divergent_qsym_fixture(&dom, &pos_a, &pos_b));
    TEST_ASSERT(pos_a != ray_sym_intern("dq_a", 4), "fixture diverges");

    /* PARTED SYM column k: 2 segments over the FILE domain.
     *   seg0 = ["dq_a" "dq_b"], seg1 = ["dq_b"]  (3 rows total) */
    ray_t* seg0 = ray_sym_vec_new(RAY_SYM_W64, 2);
    ray_t* seg1 = ray_sym_vec_new(RAY_SYM_W64, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(seg0));
    TEST_ASSERT_FALSE(RAY_IS_ERR(seg1));
    seg0->len = 2; seg1->len = 1;
    ((int64_t*)ray_data(seg0))[0] = pos_a;
    ((int64_t*)ray_data(seg0))[1] = pos_b;
    ((int64_t*)ray_data(seg1))[0] = pos_b;
    ray_sym_domain_retain(dom); seg0->sym_domain = dom;
    ray_sym_domain_retain(dom); seg1->sym_domain = dom;

    ray_t* k = ray_alloc(2 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(k);
    k->type = (int8_t)(RAY_PARTED_BASE + RAY_SYM);
    k->len = 2;
    k->attrs = 0;
    memset(k->aux, 0, 16);
    ((ray_t**)ray_data(k))[0] = seg0;   /* ownership moves to the carrier */
    ((ray_t**)ray_data(k))[1] = seg1;

    /* PARTED I64 column v: segments [1 2] and [3]. */
    ray_t* vs0 = ray_vec_new(RAY_I64, 2);
    ray_t* vs1 = ray_vec_new(RAY_I64, 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vs0));
    TEST_ASSERT_FALSE(RAY_IS_ERR(vs1));
    vs0->len = 2; vs1->len = 1;
    ((int64_t*)ray_data(vs0))[0] = 1;
    ((int64_t*)ray_data(vs0))[1] = 2;
    ((int64_t*)ray_data(vs1))[0] = 3;
    ray_t* v = ray_alloc(2 * sizeof(ray_t*));
    TEST_ASSERT_NOT_NULL(v);
    v->type = (int8_t)(RAY_PARTED_BASE + RAY_I64);
    v->len = 2;
    v->attrs = 0;
    memset(v->aux, 0, 16);
    ((ray_t**)ray_data(v))[0] = vs0;
    ((ray_t**)ray_data(v))[1] = vs1;

    ray_t* t = ray_table_new(2);
    t = ray_table_add_col(t, ray_sym_intern("k", 1), k);
    t = ray_table_add_col(t, ray_sym_intern("v", 1), v);
    ray_release(k); ray_release(v);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("dpf_t", 5), t), RAY_OK);

    /* (a) Projection over the parted column: the scan-side flatten
     * memcpy's segment cells into one flat vec.  All 3 rows pass. */
    ray_t* r1 = ray_eval_str("(select {k: k v: v from: dpf_t})");
    TEST_ASSERT_NOT_NULL(r1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(ray_table_nrows(r1), 3);
    ray_t* k1 = ray_table_get_col(r1, ray_sym_intern("k", 1));
    TEST_ASSERT_NOT_NULL(k1);
    TEST_ASSERT_EQ_I(k1->type, RAY_SYM);
    TEST_ASSERT_TRUE(sym_cell_is(k1, 0, "dq_a"));
    TEST_ASSERT_TRUE(sym_cell_is(k1, 1, "dq_b"));
    TEST_ASSERT_TRUE(sym_cell_is(k1, 2, "dq_b"));
    ray_release(r1);

    /* (b) Partial WHERE over the parted table: the filter installs a
     * rowsel and the boundary materializer (sel_compact / the parted
     * gather) compacts the SYM column row-by-row. */
    ray_t* r2 = ray_eval_str("(select {k: k v: v from: dpf_t where: (> v 1)})");
    TEST_ASSERT_NOT_NULL(r2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(ray_table_nrows(r2), 2);
    ray_t* k2 = ray_table_get_col(r2, ray_sym_intern("k", 1));
    ray_t* v2 = ray_table_get_col(r2, ray_sym_intern("v", 1));
    TEST_ASSERT_NOT_NULL(k2);
    TEST_ASSERT_NOT_NULL(v2);
    TEST_ASSERT_EQ_I(k2->type, RAY_SYM);
    TEST_ASSERT_TRUE(sym_cell_is(k2, 0, "dq_b"));
    TEST_ASSERT_TRUE(sym_cell_is(k2, 1, "dq_b"));
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(v2))[0], 2);
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(v2))[1], 3);
    ray_release(r2);

    ray_release(ray_eval_str("(set dpf_t 0)"));
    ray_release(t);
    ray_sym_domain_release(dom);

    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_QSYM_PATH));
    TEST_ASSERT_NOT_NULL(d2);
    ray_sym_domain_release(d2);

    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH ".lk"));
    PASS();
}

/* ---- Phase 2 Task 7a: flip preconditions ---------------------------------- */

/* Eager atom materialization: every position of a freshly opened FILE
 * domain resolves IMMEDIATELY (no lazy build dependency on find/first
 * touch), the borrowed atoms are pointer-stable across calls, and the
 * resolved bytes match the vocabulary — i.e. behavior is unchanged from
 * the lazy per-position cache, minus the per-call lock. */
static test_result_t test_domain_str_eager_lockfree(void) {
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));

    int64_t id_a = ray_sym_intern("eager_a", 7);
    int64_t id_b = ray_sym_intern("eager_b", 7);
    uint32_t count_at_save = ray_sym_count();
    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_DOM_SYM_PATH)), RAY_OK);

    ray_sym_domain_t* dom = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));
    TEST_ASSERT_NOT_NULL(dom);

    /* First touch after open: walk EVERY position before any find/LUT
     * call — all atoms must already be there and match the global
     * table's strings (positions coincide with ids in this fixture). */
    ray_t* first[2] = { NULL, NULL };
    for (int64_t p = 0; p < (int64_t)count_at_save; p++) {
        ray_t* s = ray_sym_domain_str(dom, p);
        TEST_ASSERT_NOT_NULL(s);
        ray_t* g = ray_sym_str(p);
        TEST_ASSERT_EQ_U(ray_str_len(s), ray_str_len(g));
        TEST_ASSERT_MEM_EQ(ray_str_len(s), ray_str_ptr(s), ray_str_ptr(g));
        if (p == id_a) first[0] = s;
        if (p == id_b) first[1] = s;
    }
    /* Pointer-stable borrowed atoms: identical on re-resolution. */
    TEST_ASSERT_EQ_PTR(ray_sym_domain_str(dom, id_a), first[0]);
    TEST_ASSERT_EQ_PTR(ray_sym_domain_str(dom, id_b), first[1]);
    /* Out of range still NULL. */
    TEST_ASSERT_NULL(ray_sym_domain_str(dom, (int64_t)count_at_save));
    TEST_ASSERT_NULL(ray_sym_domain_str(dom, -1));

    ray_sym_domain_release(dom);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    PASS();
}

/* Raw vocabulary access: a pinned FILE domain hands out each file entry's
 * bytes and length straight from the mapping, equal to the materialised
 * atom; the runtime singleton refuses; pins nest and release. */
static test_result_t test_domain_raw_pin(void) {
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    int64_t id_a = ray_sym_intern("raw_alpha", 9);
    int64_t id_b = ray_sym_intern("raw_beta_longer_entry", 21);
    (void)id_a; (void)id_b;
    uint32_t count_at_save = ray_sym_count();
    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_DOM_SYM_PATH)), RAY_OK);
    ray_sym_domain_t* dom = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));
    TEST_ASSERT_NOT_NULL(dom);
    ray_sym_domain_raw_t raw;
    TEST_ASSERT_FALSE(ray_sym_domain_raw_pin(ray_sym_runtime_domain(), &raw));
    TEST_ASSERT(ray_sym_domain_raw_pin(dom, &raw), "pin a file domain");
    TEST_ASSERT_EQ_I(raw.count, (int64_t)count_at_save);
    /* Nested pin from another reader is fine. */
    ray_sym_domain_raw_t raw2;
    TEST_ASSERT(ray_sym_domain_raw_pin(dom, &raw2), "second pin");
    for (int64_t p = 0; p < raw.count; p++) {
        size_t rl = 0;
        const char* rp = ray_sym_domain_raw_str(&raw, p, &rl);
        ray_t* s = ray_sym_domain_str(dom, p);
        TEST_ASSERT_NOT_NULL(s);
        TEST_ASSERT_EQ_U(rl, ray_str_len(s));
        TEST_ASSERT_MEM_EQ(rl, rp, ray_str_ptr(s));
    }
    ray_sym_domain_raw_unpin(dom);
    ray_sym_domain_raw_unpin(dom);
    /* An entry appended after open is past the file prefix: not raw. */
    int64_t pos_new = ray_sym_domain_intern(dom, "raw_appended", 12);
    TEST_ASSERT(pos_new >= raw.count, "appended entry sits past the mapped prefix");
    TEST_ASSERT(ray_sym_domain_raw_pin(dom, &raw), "pin again");
    TEST_ASSERT_EQ_I(raw.count, (int64_t)count_at_save);
    ray_sym_domain_raw_unpin(dom);
    ray_sym_domain_release(dom);
    /* The file grows under another writer: the reopen extends the domain
     * (new mapping, new offsets, the old ones freed), and a pin taken after
     * it covers the grown prefix and still reads every old position.  A pin
     * taken before the reopen is not readable after it (domain.h). */
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_DOM_SYM_PATH)), RAY_OK);
    ray_sym_domain_t* d1 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));
    TEST_ASSERT_NOT_NULL(d1);
    ray_sym_domain_raw_t held;
    TEST_ASSERT(ray_sym_domain_raw_pin(d1, &held), "pin before growth");
    int64_t before = held.count;
    for (int i = 0; i < 64; i++) {
        char buf[32]; int n = snprintf(buf, sizeof buf, "raw_grow_%d", i);
        (void)ray_sym_intern(buf, (size_t)n);
    }
    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_DOM_SYM_PATH)), RAY_OK);   /* grown image, same prefix */
    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));   /* cache hit → extend */
    TEST_ASSERT_EQ_PTR(d2, d1);
    TEST_ASSERT(ray_sym_domain_count(d1) > before, "reopen extended the domain");
    ray_sym_domain_raw_t fresh;
    TEST_ASSERT(ray_sym_domain_raw_pin(d1, &fresh), "pin after growth");
    TEST_ASSERT(fresh.count > before, "fresh snapshot covers the grown prefix");
    for (int64_t p = 0; p < before; p++) {
        size_t rl = 0;
        const char* rp = ray_sym_domain_raw_str(&fresh, p, &rl);
        ray_t* g = ray_sym_str(p);
        TEST_ASSERT_EQ_U(rl, ray_str_len(g));
        TEST_ASSERT_MEM_EQ(rl, rp, ray_str_ptr(g));
    }
    ray_sym_domain_raw_unpin(d1);
    ray_sym_domain_raw_unpin(d1);
    ray_sym_domain_release(d2);
    ray_sym_domain_release(d1);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    PASS();
}

/* #717: a reader that reopens a symfile another process grew must keep
 * memory proportional to the vocabulary, however many times it reopened.
 * Each reopen is a cache hit that extends the domain; the arrays it
 * replaces and the mapping it supersedes used to be retired until the
 * domain died — and a replica never lets it die. */
static test_result_t test_domain_extend_reopen_flat(void) {
    unlink(TMP_DOM_SYM_PATH);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    enum { VOCAB = 20000, WARM = 2, CYCLES = 30, PER_CYCLE = 10 };
    for (int i = 0; i < VOCAB; i++) {
        char b[32]; int n = snprintf(b, sizeof b, "flat_base_%d", i);
        (void)ray_sym_intern(b, (size_t)n);
    }
    TEST_ASSERT_EQ_I(ray_sym_save(TMP_DOM_SYM_PATH), RAY_OK);
    int64_t map_before_open = 0;
    ray_sys_get_mapped(&map_before_open, NULL);
    ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    int64_t base = ray_sym_domain_count(dom);

    int64_t sys0 = 0, next = 0;
    for (int c = 0; c < WARM + CYCLES; c++) {
        if (c == WARM) ray_sys_get_stat(&sys0, NULL);
        for (int j = 0; j < PER_CYCLE; j++, next++) {
            char b[32]; int n = snprintf(b, sizeof b, "flat_new_%lld", (long long)next);
            (void)ray_sym_intern(b, (size_t)n);
        }
        TEST_ASSERT_EQ_I(ray_sym_save(TMP_DOM_SYM_PATH), RAY_OK);   /* tmp + rename: a new inode */
        ray_sym_domain_t* again = ray_sym_domain_open(TMP_DOM_SYM_PATH);
        TEST_ASSERT_EQ_PTR(again, dom);                              /* cache hit → extend */
        TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), base + next);
        /* the grown tail resolves both ways: lazily materialised atom and
         * reverse index (rebuilt over the grown vocabulary) */
        char last[32]; int ln = snprintf(last, sizeof last, "flat_new_%lld", (long long)(next - 1));
        ray_t* s = ray_sym_domain_str(dom, base + next - 1);
        TEST_ASSERT_NOT_NULL(s);
        TEST_ASSERT_EQ_U(ray_str_len(s), (size_t)ln);
        TEST_ASSERT_MEM_EQ((size_t)ln, ray_str_ptr(s), last);
        TEST_ASSERT_EQ_I(ray_sym_domain_find(dom, last, (size_t)ln), base + next - 1);
        ray_sym_domain_release(again);
    }
    int64_t sys1 = 0, map1 = 0;
    ray_sys_get_stat(&sys1, NULL);
    ray_sys_get_mapped(&map1, NULL);
    struct stat st;
    TEST_ASSERT_EQ_I(stat(TMP_DOM_SYM_PATH, &st), 0);
    int64_t one_image = ((int64_t)st.st_size + 4095) & ~(int64_t)4095;
    /* a pin taken after the growth covers the whole grown prefix (a pin
     * taken before a reopen is not readable after it: see domain.h) */
    ray_sym_domain_raw_t fresh;
    TEST_ASSERT(ray_sym_domain_raw_pin(dom, &fresh), "pin after growth");
    TEST_ASSERT_EQ_I(fresh.count, base + next);
    for (int64_t p = 0; p < base + next; p += 997) {
        size_t rl = 0;
        const char* rp = ray_sym_domain_raw_str(&fresh, p, &rl);
        ray_t* g = ray_sym_str(p);
        TEST_ASSERT_EQ_U(rl, ray_str_len(g));
        TEST_ASSERT_MEM_EQ(rl, rp, ray_str_ptr(g));
    }
    ray_sym_domain_raw_unpin(dom);
    ray_sym_domain_release(dom);
    unlink(TMP_DOM_SYM_PATH);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    /* committed RAM: nothing per reopen (slack for the atoms materialised
     * above and arena growth); file mappings: exactly one image of the
     * current file, whatever the number of reopens.  Asserted once the
     * domain is released, so a failure leaves none cached behind it. */
    /* The leak was one generation per reopen: two pointer-sized arrays
     * over the vocabulary, about 320 KB each cycle here, 9.6 MB over the
     * run.  The bound leaves room for arena and hash-table growth. */
    TEST_ASSERT_FMT(sys1 - sys0 <= 1024 * 1024,
                    "sys-current grew by %lld bytes over %d reopens",
                    (long long)(sys1 - sys0), CYCLES);
    TEST_ASSERT_FMT(map1 - map_before_open == one_image,
                    "sys-mapped holds %lld bytes for a %lld-byte symfile",
                    (long long)(map1 - map_before_open), (long long)one_image);
    PASS();
}
/* Write `words` as the symfile at `path` the way another process's writer
 * does: a tmp file renamed over it (a new inode). */
static bool write_symfile_at(const char* path, const char* const* words, int n, bool in_place) {
    char tmp[1024];
    TEST_PATHF(tmp, "%s.ext", path);
    FILE* f = fopen(in_place ? path : tmp, "wb");
    if (!f) return false;
    uint32_t magic = 0x4C525453U;   /* "STRL" */
    int64_t count = n;
    bool ok = fwrite(&magic, 4, 1, f) == 1 && fwrite(&count, 8, 1, f) == 1;
    for (int i = 0; ok && i < n; i++) {
        uint32_t l = (uint32_t)strlen(words[i]);
        ok = fwrite(&l, 4, 1, f) == 1 && (l == 0 || fwrite(words[i], 1, l, f) == l);
    }
    ok = fclose(f) == 0 && ok;
    return ok && (in_place || rename(tmp, path) == 0);
}

/* As another process's flush leaves it: a new file renamed over the path. */
static bool write_symfile(const char* path, const char* const* words, int n) {
    return write_symfile_at(path, words, n, false);
}

/* Every position resolves to words[pos], by position and by string, and
 * a raw pin covers them all: the extend made them file positions. */
static bool dom_holds(ray_sym_domain_t* dom, const char* const* words, int n) {
    if (ray_sym_domain_count(dom) != n) return false;
    ray_sym_domain_raw_t raw;
    if (!ray_sym_domain_raw_pin(dom, &raw) || raw.count != n) return false;
    for (int p = 0; p < n; p++) {
        size_t l = strlen(words[p]), rl = 0;
        ray_t* s = ray_sym_domain_str(dom, p);
        const char* rp = ray_sym_domain_raw_str(&raw, p, &rl);
        if (!s || ray_str_len(s) != l || memcmp(ray_str_ptr(s), words[p], l) != 0 ||
            rl != l || memcmp(rp, words[p], l) != 0 ||
            ray_sym_domain_find(dom, words[p], l) != p)
            return false;
    }
    ray_sym_domain_raw_unpin(dom);
    return true;
}

/* A reopen after this process flushed its own appends: the positions the
 * flush wrote have atoms but no offset into the mapping (none at all when
 * the domain was created empty), yet the prefix check must still compare
 * them against the grown file — and the extend give them offsets. */
static test_result_t test_domain_extend_after_flush(void) {
    unlink(TMP_DOM_SYM_PATH);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));

    /* (i) created empty, interned, flushed: nothing is mapped */
    ray_sym_domain_t* dom = ray_sym_domain_open_or_create(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT_EQ_I(ray_sym_domain_intern(dom, "fa", 2), 1);
    TEST_ASSERT_EQ_I(ray_sym_domain_intern(dom, "fb", 2), 2);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(dom, false), RAY_OK);
    const char* grown1[] = { "", "fa", "fb", "fc", "fd" };
    TEST_ASSERT(write_symfile(TMP_DOM_SYM_PATH, grown1, 5), "external growth");
    ray_sym_domain_t* again = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_EQ_PTR(again, dom);
    TEST_ASSERT(dom_holds(dom, grown1, 5), "created-empty domain extended");
    ray_sym_domain_release(again);
    ray_sym_domain_release(dom);

    /* (ii) opened from 3 records, 2 interned and flushed: offsets cover 3 */
    const char* base[] = { "", "ga", "gb" };
    TEST_ASSERT(write_symfile(TMP_DOM_SYM_PATH, base, 3), "base file");
    dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT_EQ_I(ray_sym_domain_intern(dom, "gc", 2), 3);
    TEST_ASSERT_EQ_I(ray_sym_domain_intern(dom, "gd", 2), 4);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(dom, false), RAY_OK);
    /* the same file rewritten in place to disagree with the flushed tail
     * is refused, and leaves the domain as it was (another file at the
     * path is a new vocabulary, #1497: test_domain_replaced_file) */
    const char* wrong[] = { "", "ga", "gb", "gc", "gX", "ge" };
    TEST_ASSERT(write_symfile_at(TMP_DOM_SYM_PATH, wrong, 6, true), "diverging file");
    TEST_ASSERT_NULL(ray_sym_domain_open(TMP_DOM_SYM_PATH));
    const char* grown2[] = { "", "ga", "gb", "gc", "gd", "ge", "gf" };
    TEST_ASSERT(write_symfile(TMP_DOM_SYM_PATH, grown2, 7), "external growth");
    again = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_EQ_PTR(again, dom);
    TEST_ASSERT(dom_holds(dom, grown2, 7), "flushed tail extended");
    ray_sym_domain_release(again);
    ray_sym_domain_release(dom);

    unlink(TMP_DOM_SYM_PATH);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    PASS();
}

/* A reopen that extends the domain while a batch intern probes outside
 * the lock drops the reverse index the batch then commits against.  The
 * batch interns exactly what the external writer appends, so however the
 * two interleave — extend first (all hits), during the probe (the misses
 * found again in the current index), after the commit (appended in batch
 * order; the reopen then refuses the dirty domain) — every string lands
 * at the position the file gives it. */
enum { XB_BASE = 64, XB_N = 50000, XB_ROUNDS = 10, XB_W = 24 };
typedef struct {
    ray_sym_domain_t* dom;
    const char* const* strs;
    const size_t*   lens;
    const uint32_t* hashes;
    int64_t*        out;
    _Atomic(bool)   started;
    bool            ok;
} xbatch_ctx_t;

static void xbatch_run(void* arg) {
    xbatch_ctx_t* c = (xbatch_ctx_t*)arg;
    atomic_store(&c->started, true);
    c->ok = ray_sym_domain_intern_batch(c->dom, XB_N, c->strs, c->lens, c->hashes, c->out);
}

static test_result_t test_domain_extend_under_batch(void) {
    unlink(TMP_DOM_SYM_PATH);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    enum { ALL = XB_BASE + XB_N };
    char* buf = (char*)ray_sys_alloc((size_t)ALL * XB_W);
    const char** words = (const char**)ray_sys_alloc((size_t)ALL * sizeof(char*));
    size_t* lens = (size_t*)ray_sys_alloc((size_t)XB_N * sizeof(size_t));
    uint32_t* hashes = (uint32_t*)ray_sys_alloc((size_t)XB_N * sizeof(uint32_t));
    int64_t* out = (int64_t*)ray_sys_alloc((size_t)XB_N * sizeof(int64_t));
    TEST_ASSERT(buf && words && lens && hashes && out, "buffers");
    for (int r = 0; r < XB_ROUNDS; r++) {
        words[0] = "";
        for (int i = 1; i < ALL; i++) {
            snprintf(buf + (size_t)i * XB_W, XB_W, "xb%d_%d", r, i);
            words[i] = buf + (size_t)i * XB_W;
        }
        for (int i = 0; i < XB_N; i++) {
            lens[i] = strlen(words[XB_BASE + i]);
            hashes[i] = (uint32_t)ray_hash_bytes(words[XB_BASE + i], lens[i]);
        }
        TEST_ASSERT(write_symfile(TMP_DOM_SYM_PATH, words, XB_BASE), "base file");
        TEST_ASSERT(write_symfile(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".grown"), words, ALL), "grown file");
        ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
        TEST_ASSERT_NOT_NULL(dom);
        TEST_ASSERT_EQ_I(ray_sym_domain_find(dom, words[1], strlen(words[1])), 1);   /* index built */

        xbatch_ctx_t c = { dom, words + XB_BASE, lens, hashes, out, false, false };
        ray_thread_t th;
        TEST_ASSERT_EQ_I(ray_thread_create(&th, xbatch_run, &c), RAY_OK);
        while (!atomic_load(&c.started)) {}
        int moved = rename(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".grown"), TMP_DOM_SYM_PATH);
        ray_sym_domain_t* again = ray_sym_domain_open(TMP_DOM_SYM_PATH);
        ray_thread_join(th);

        TEST_ASSERT_EQ_I(moved, 0);
        TEST_ASSERT(c.ok, "batch interned");
        for (int i = 0; i < XB_N; i++) TEST_ASSERT_EQ_I(out[i], XB_BASE + i);
        if (again) ray_sym_domain_release(again);   /* NULL: the batch committed first */
        ray_sym_domain_release(dom);
    }
    ray_sys_free(buf);
    ray_sys_free(words);
    ray_sys_free(lens);
    ray_sys_free(hashes);
    ray_sys_free(out);
    unlink(TMP_DOM_SYM_PATH);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    PASS();
}

/* Runtime-id LUT: NULL for the runtime singleton; for a FILE domain a
 * position-indexed array of runtime intern ids (round-trips strings),
 * built once (idempotent: same pointer).  Divergent fixture proves the
 * entries are real translations, not identity copies. */
static test_result_t test_domain_runtime_lut(void) {
    /* runtime singleton: ids are already runtime ids — no LUT */
    TEST_ASSERT_NULL(ray_sym_domain_runtime_lut(ray_sym_runtime_domain()));

    ray_sym_domain_t* dom = NULL;
    int64_t pos_a = -1, pos_b = -1;
    TEST_ASSERT_TRUE(build_divergent_qsym_fixture(&dom, &pos_a, &pos_b));
    TEST_ASSERT(pos_a != ray_sym_intern("dq_a", 4), "fixture diverges");

    const int64_t* lut = ray_sym_domain_runtime_lut(dom);
    TEST_ASSERT_NOT_NULL(lut);

    /* Idempotence: built once, second request returns the same array. */
    TEST_ASSERT_EQ_PTR((const void*)ray_sym_domain_runtime_lut(dom),
                       (const void*)lut);

    /* Round-trip: every position's runtime id resolves to the same bytes
     * as the domain's own vocabulary entry. */
    int64_t cnt = ray_sym_domain_count(dom);
    TEST_ASSERT(cnt > 0, "non-empty vocabulary");
    for (int64_t p = 0; p < cnt; p++) {
        TEST_ASSERT(lut[p] >= 0, "translated id valid");
        ray_t* ds = ray_sym_domain_str(dom, p);
        ray_t* rs = ray_sym_str(lut[p]);
        TEST_ASSERT_NOT_NULL(ds);
        TEST_ASSERT_NOT_NULL(rs);
        TEST_ASSERT_EQ_U(ray_str_len(ds), ray_str_len(rs));
        TEST_ASSERT_MEM_EQ(ray_str_len(ds), ray_str_ptr(ds), ray_str_ptr(rs));
    }

    /* Real translation under divergence + the position-0 "" anchor. */
    TEST_ASSERT_EQ_I(lut[pos_a], ray_sym_intern("dq_a", 4));
    TEST_ASSERT_EQ_I(lut[pos_b], ray_sym_intern("dq_b", 4));
    TEST_ASSERT(lut[pos_a] != pos_a, "LUT translates, not identity");
    TEST_ASSERT_EQ_I(lut[0], 0);  /* "" reserves position 0 AND global id 0 */

    ray_sym_domain_release(dom);
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH ".lk"));
    PASS();
}

static test_result_t test_domain_concat_text_nulls(void) {
    ray_sym_domain_t* dom = NULL;
    int64_t pos_a = -1, pos_b = -1;
    TEST_ASSERT_TRUE(build_divergent_qsym_fixture(&dom, &pos_a, &pos_b));
    /* Fixture includes the builtin vocabulary, so its positions need W16. */
    const uint8_t widths[] = {RAY_SYM_W16, RAY_SYM_W32, RAY_SYM_W64};
    for (int w = 0; w < 3; w++) {
        ray_t* file = ray_sym_vec_new(widths[w], 4);
        ray_sym_domain_release(file->sym_domain);
        ray_sym_domain_retain(dom);
        file->sym_domain = dom;
        file->len = 4;
        const int64_t vals[] = {pos_b, pos_a, 0, pos_b};
        for (int i = 0; i < 4; i++) ray_write_sym(ray_data(file), i, vals[i], RAY_SYM, file->attrs);
        int64_t ids[] = {0, ray_sym_intern("dq_b", 4)};
        ray_t* runtime = ray_vec_from_raw(RAY_SYM, ids, 2);
        ray_t* slice = ray_vec_slice(file, 1, 2);
        for (int side = 0; side < 2; side++) {
            ray_t* out = ray_vec_concat(side ? runtime : slice, side ? slice : runtime);
            TEST_ASSERT_NOT_NULL(out);
            TEST_ASSERT_FALSE(RAY_IS_ERR(out));
            TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(out), ray_sym_runtime_domain());
            TEST_ASSERT_EQ_I(out->attrs & RAY_SYM_W_MASK, RAY_SYM_W64);
            TEST_ASSERT_TRUE(out->attrs & RAY_ATTR_HAS_NULLS);
            TEST_ASSERT_FALSE(out->attrs & (RAY_ATTR_SLICE | RAY_ATTR_HAS_INDEX));
            int64_t expected[] = {ray_sym_intern("dq_a", 4), 0, 0, ids[1]};
            for (int i = 0; i < 4; i++) {
                int64_t value = expected[(i + (side ? 2 : 0)) % 4];
                TEST_ASSERT_EQ_I(((int64_t*)ray_data(out))[i], value);
                TEST_ASSERT_EQ_I(ray_vec_is_null(out, i), value == 0);
            }
            ray_release(out);
        }
        ray_release(slice); ray_release(file); ray_release(runtime);
    }
    ray_sym_domain_release(dom);
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH ".lk"));
    PASS();
}

#define TMP_DOM_BADSYM_PATH "/tmp/rayforce_test_domain_badsym"

/* Position 0: ray_sym_save-produced files carry "" at position 0 (global
 * id 0) and open fine; an EMPTY vocabulary is fine. */
static test_result_t test_domain_open_position0_validation(void) {
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    unlink(ray_test_tmp(TMP_DOM_BADSYM_PATH));

    /* (a) the save path today: "" at position 0 — opens. */
    (void)ray_sym_intern("p0_ok", 5);
    TEST_ASSERT_EQ_I(ray_sym_save(ray_test_tmp(TMP_DOM_SYM_PATH)), RAY_OK);
    ray_sym_domain_t* good = ray_sym_domain_open(ray_test_tmp(TMP_DOM_SYM_PATH));
    TEST_ASSERT_NOT_NULL(good);
    ray_t* s0 = ray_sym_domain_str(good, 0);
    TEST_ASSERT_NOT_NULL(s0);
    TEST_ASSERT_EQ_U(ray_str_len(s0), 0);
    ray_sym_domain_release(good);

    /* (c) empty vocabulary (count 0): structurally fine. */
    {
        FILE* f = fopen(ray_test_tmp(TMP_DOM_BADSYM_PATH), "wb");
        TEST_ASSERT_NOT_NULL(f);
        uint32_t magic = 0x4C525453U;
        int64_t  count = 0;
        fwrite(&magic, 4, 1, f);
        fwrite(&count, 8, 1, f);
        fclose(f);
    }
    ray_sym_domain_t* empty = ray_sym_domain_open(ray_test_tmp(TMP_DOM_BADSYM_PATH));
    TEST_ASSERT_NOT_NULL(empty);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(empty), 0);
    TEST_ASSERT_NULL(ray_sym_domain_str(empty, 0));
    /* empty FILE domain still yields a non-NULL LUT marker (callers
     * branch on NULL == runtime domain) that is never indexable */
    TEST_ASSERT_NOT_NULL(ray_sym_domain_runtime_lut(empty));
    ray_sym_domain_release(empty);

    unlink(ray_test_tmp(TMP_DOM_BADSYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    PASS();
}

/* dict upsert mutation boundary: a dict whose SYM keys carry an injected
 * FILE domain re-expresses the keys to the runtime domain on upsert —
 * the existing-key probe matches by STRING (under the divergent fixture
 * the raw id compare hits the WRONG row), and the appended key is a
 * runtime id in a runtime-domain keys vec. */
static test_result_t test_domain_dict_upsert_file_keys(void) {
    ray_sym_domain_t* dom = NULL;
    int64_t pos_a = -1, pos_b = -1;
    TEST_ASSERT_TRUE(build_divergent_qsym_fixture(&dom, &pos_a, &pos_b));
    TEST_ASSERT(pos_a != ray_sym_intern("dq_a", 4), "fixture diverges");

    /* keys: FILE-domain [dq_a dq_b]; vals: (10 20) */
    ray_t* k = ray_sym_vec_new(RAY_SYM_W64, 2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(k));
    k->len = 2;
    ((int64_t*)ray_data(k))[0] = pos_a;
    ((int64_t*)ray_data(k))[1] = pos_b;
    ray_sym_domain_retain(dom);
    k->sym_domain = dom;

    ray_t* vals = ray_list_new(2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vals));
    ray_t* v10 = ray_i64(10);
    ray_t* v20 = ray_i64(20);
    vals = ray_list_append(vals, v10);
    vals = ray_list_append(vals, v20);
    ray_release(v10);
    ray_release(v20);
    TEST_ASSERT_FALSE(RAY_IS_ERR(vals));

    ray_t* d = ray_dict_new(k, vals);  /* consumes both */
    TEST_ASSERT_FALSE(RAY_IS_ERR(d));

    /* (a) upsert an EXISTING key: 'dq_a must UPDATE row 0 (string match
     * through the FILE domain; the raw runtime-id compare matched the
     * dq_b row under divergence). */
    {
        ray_t* ka = ray_sym(ray_sym_intern("dq_a", 4));
        ray_t* nv = ray_i64(99);
        d = ray_dict_upsert(d, ka, nv);
        ray_release(ka);
        ray_release(nv);
        TEST_ASSERT_FALSE(RAY_IS_ERR(d));
    }
    ray_t* keys = ray_dict_keys(d);
    ray_t* outv = ray_dict_vals(d);
    TEST_ASSERT_NOT_NULL(keys);
    TEST_ASSERT_NOT_NULL(outv);
    TEST_ASSERT_EQ_I(keys->len, 2);  /* update, not insert */
    /* keys were re-expressed to the runtime domain */
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(keys), ray_sym_runtime_domain());
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(keys))[0], ray_sym_intern("dq_a", 4));
    TEST_ASSERT_EQ_I(((int64_t*)ray_data(keys))[1], ray_sym_intern("dq_b", 4));
    TEST_ASSERT_TRUE(sym_cell_is(keys, 0, "dq_a"));
    TEST_ASSERT_TRUE(sym_cell_is(keys, 1, "dq_b"));
    TEST_ASSERT_EQ_I(((ray_t**)ray_data(outv))[0]->i64, 99);
    TEST_ASSERT_EQ_I(((ray_t**)ray_data(outv))[1]->i64, 20);

    /* (b) upsert a NEW key: appended as a runtime id. */
    {
        ray_t* kc = ray_sym(ray_sym_intern("dq_c", 4));
        ray_t* nv = ray_i64(7);
        d = ray_dict_upsert(d, kc, nv);
        ray_release(kc);
        ray_release(nv);
        TEST_ASSERT_FALSE(RAY_IS_ERR(d));
    }
    keys = ray_dict_keys(d);
    outv = ray_dict_vals(d);
    TEST_ASSERT_EQ_I(keys->len, 3);
    TEST_ASSERT_EQ_PTR(ray_sym_vec_domain(keys), ray_sym_runtime_domain());
    TEST_ASSERT_TRUE(sym_cell_is(keys, 0, "dq_a"));
    TEST_ASSERT_TRUE(sym_cell_is(keys, 1, "dq_b"));
    TEST_ASSERT_TRUE(sym_cell_is(keys, 2, "dq_c"));
    TEST_ASSERT_EQ_I(((ray_t**)ray_data(outv))[2]->i64, 7);

    ray_release(d);
    ray_sym_domain_release(dom);

    /* ref balance: the dict's converted keys dropped the FILE-domain ref
     * (fresh open rebuilds the cache entry). */
    ray_sym_domain_t* d2 = ray_sym_domain_open(ray_test_tmp(TMP_DOM_QSYM_PATH));
    TEST_ASSERT_NOT_NULL(d2);
    ray_sym_domain_release(d2);

    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH));
    unlink(ray_test_tmp(TMP_DOM_QSYM_PATH ".lk"));
    PASS();
}

/* ---- registration -------------------------------------------------------- */

static test_result_t test_domain_private(void) {
    ray_sym_domain_t* a = ray_sym_domain_new();
    ray_sym_domain_t* b = ray_sym_domain_new();
    TEST_ASSERT_NOT_NULL(a); TEST_ASSERT_NOT_NULL(b);
    TEST_ASSERT_TRUE(a != b);
    TEST_ASSERT_NULL(ray_sym_domain_path(a));
    TEST_ASSERT_EQ_I(ray_sym_domain_intern(a,"private-a",9),1);
    TEST_ASSERT_EQ_I(ray_sym_domain_intern(b,"private-b",9),1);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(b,"private-a",9),-1);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(a,true),RAY_ERR_DOMAIN);
    ray_t* v = ray_sym_vec_new(RAY_SYM_W32,1);
    TEST_ASSERT_NOT_NULL(v);
    v->len = 1; v->sym_domain = a; ray_sym_domain_retain(a);
    ((uint32_t*)ray_data(v))[0] = 1;
    ray_sym_domain_release(a); ray_sym_domain_release(b);
    TEST_ASSERT_TRUE(!strcmp(ray_str_ptr(ray_sym_vec_cell(v,0)),"private-a"));
    ray_release(v);
    PASS();
}

/* ray_sym_domain_flush_append: a symfile grown in three appends (the first
 * creating it, the last with nothing new but syncing) holds exactly the
 * bytes one ray_sym_domain_flush of the same vocabulary writes, reopens
 * with every position, and a file changed behind the domain's back is
 * refused as another writer. */
static bool dom_file_bytes(const char* path, uint8_t** out, long* n) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
    *out = (uint8_t*)ray_sys_alloc((size_t)*n + 1);
    bool ok = *out && fread(*out, 1, (size_t)*n, f) == (size_t)*n;
    fclose(f);
    return ok;
}
static test_result_t test_domain_flush_append(void) {
    const char* pa = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_app");
    const char* pb = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_one");
    char buf[1024];
    for (int k = 0; k < 2; k++) {
        const char* p = k ? pb : pa;
        unlink(p);
        TEST_PATHF(buf, "%s.lk", p); unlink(buf);
    }
    ray_sym_domain_t* a = ray_sym_domain_open_or_create(pa);
    ray_sym_domain_t* b = ray_sym_domain_open_or_create(pb);
    TEST_ASSERT_NOT_NULL(a); TEST_ASSERT_NOT_NULL(b);
    for (int round = 0; round < 3; round++) {
        int n = round == 2 ? 0 : 500 + 300 * round;
        for (int i = 0; i < n; i++) {
            int l = snprintf(buf, sizeof(buf), "r%d-%d%s", round, i, i % 7 ? "" : "-a-longer-string");
            TEST_ASSERT_TRUE(ray_sym_domain_intern(a, buf, (size_t)l) >= 0);
            TEST_ASSERT_TRUE(ray_sym_domain_intern(b, buf, (size_t)l) >= 0);
        }
        TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(a, round == 2), RAY_OK);
    }
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(b, true), RAY_OK);
    uint8_t *fa = NULL, *fb = NULL; long na = 0, nb = 0;
    TEST_ASSERT_TRUE(dom_file_bytes(pa, &fa, &na));
    TEST_ASSERT_TRUE(dom_file_bytes(pb, &fb, &nb));
    TEST_ASSERT_EQ_I(na, nb);
    TEST_ASSERT_EQ_I(memcmp(fa, fb, (size_t)na), 0);
    ray_sys_free(fa); ray_sys_free(fb);
    int64_t count = ray_sym_domain_count(a);

    /* another writer: the file is no longer the persisted prefix */
    FILE* f = fopen(pa, "ab");
    TEST_ASSERT_NOT_NULL(f);
    fputc(0, f); fclose(f);
    TEST_ASSERT_TRUE(ray_sym_domain_intern(a, "late", 4) >= 0);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(a, false), RAY_ERR_CORRUPT);
    ray_sym_domain_release(a);
    ray_sym_domain_release(b);

    ray_sym_domain_t* re = ray_sym_domain_open(pb);
    TEST_ASSERT_NOT_NULL(re);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(re), count);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(re, "r1-799", 6) >= 0, 1);
    ray_sym_domain_release(re);
    for (int k = 0; k < 2; k++) {
        const char* p = k ? pb : pa;
        unlink(p);
        TEST_PATHF(buf, "%s.lk", p); unlink(buf);
    }
    PASS();
}

/* A flush_append of one new symbol into a big symfile grows the file in
 * place: the same inode, the bytes before the old end untouched, the new
 * record after them and the header count updated.  A flush with nothing
 * new, durable or not, writes and syncs nothing: it succeeds on a file
 * made read-only. */
static void dom_app_clean(const char* p) {
    /* a name that does not fit fails the test (TEST_PATHF) rather than
     * unlinking a truncated one */
    char b[1024 + sizeof ".lk"];
    unlink(p);
    TEST_PATHF(b, "%s.lk", p); unlink(b);
    TEST_PATHF(b, "%s.ix", p); unlink(b);
}
static test_result_t test_domain_flush_append_in_place(void) {
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_inpl");
    dom_app_clean(p);
    char buf[64];
    ray_sym_domain_t* d = ray_sym_domain_open_or_create(p);
    TEST_ASSERT_NOT_NULL(d);
    for (int i = 0; i < 50000; i++) {
        int l = snprintf(buf, sizeof(buf), "base-%d", i);
        TEST_ASSERT_TRUE(ray_sym_domain_intern(d, buf, (size_t)l) >= 0);
    }
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
    ray_sym_domain_release(d);

    /* a later process: reopen, one new symbol, a durable append */
    d = ray_sym_domain_open(p);
    TEST_ASSERT_NOT_NULL(d);
    int64_t n0 = ray_sym_domain_count(d);
    uint8_t* before = NULL; long nb = 0;
    TEST_ASSERT_TRUE(dom_file_bytes(p, &before, &nb));
    struct stat s0, s1;
    TEST_ASSERT_EQ_I(stat(p, &s0), 0);
    TEST_ASSERT_TRUE(ray_sym_domain_intern(d, "brand-new", 9) >= 0);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
    TEST_ASSERT_EQ_I(stat(p, &s1), 0);
    TEST_ASSERT_TRUE(s0.st_ino == s1.st_ino);   /* no tmp + rename */
    uint8_t* after = NULL; long na = 0;
    TEST_ASSERT_TRUE(dom_file_bytes(p, &after, &na));
    TEST_ASSERT_EQ_I(na, nb + 4 + 9);
    TEST_ASSERT_EQ_I(memcmp(before + 12, after + 12, (size_t)nb - 12), 0);
    int64_t hc = 0;
    memcpy(&hc, after + 4, 8);
    TEST_ASSERT_EQ_I(hc, n0 + 1);
    ray_sys_free(before); ray_sys_free(after);

    /* nothing new: no write, no sync (a read-only file is no obstacle) */
    TEST_ASSERT_EQ_I(chmod(p, 0444), 0);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, false), RAY_OK);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
    TEST_ASSERT_EQ_I(chmod(p, 0644), 0);
    struct stat s2;
    TEST_ASSERT_EQ_I(stat(p, &s2), 0);
    TEST_ASSERT_TRUE(s1.st_ino == s2.st_ino);
    TEST_ASSERT_EQ_I(s1.st_size, s2.st_size);
    ray_sym_domain_release(d);

    d = ray_sym_domain_open(p);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(d), n0 + 1);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "brand-new", 9), n0);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "base-49999", 10), 50000);
    ray_sym_domain_release(d);
    dom_app_clean(p);
    PASS();
}

static int64_t ix_mtime_ns(const struct stat* st) {
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
    /* Darwin's POSIX namespace exposes seconds/nanoseconds separately. */
    return (int64_t)st->st_mtime * 1000000000 + st->st_mtimensec;
#elif defined(__APPLE__)
    return (int64_t)st->st_mtimespec.tv_sec * 1000000000 + st->st_mtimespec.tv_nsec;
#else
    return (int64_t)st->st_mtim.tv_sec * 1000000000 + st->st_mtim.tv_nsec;
#endif
}
static int64_t ix_ctime_ns(const struct stat* st) {
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
    return (int64_t)st->st_ctime * 1000000000 + st->st_ctimensec;
#elif defined(__APPLE__)
    return (int64_t)st->st_ctimespec.tv_sec * 1000000000 + st->st_ctimespec.tv_nsec;
#else
    return (int64_t)st->st_ctim.tv_sec * 1000000000 + st->st_ctim.tv_nsec;
#endif
}
/* The header count of the symfile at `p`, or -1. */
static int64_t dom_app_count(const char* p) {
    int64_t c = -1;
    FILE* f = fopen(p, "rb");
    if (f && (fseek(f, 4, SEEK_SET) != 0 || fread(&c, 8, 1, f) != 1)) c = -1;
    if (f) fclose(f);
    return c;
}
#ifndef _WIN32
/* Child half of test_domain_append_failed: 0, or the first failed check. */
static int dom_app_failed_child(const char* p, const char* q, long size0, int64_t n0) {
    struct rlimit lim, low;
    if (getrlimit(RLIMIT_FSIZE, &lim) != 0) return 1;
    if (signal(SIGXFSZ, SIG_IGN) == SIG_ERR) return 2;
    low = lim;
    char buf[64];
    /* an append that runs past the limit: the file as it was, and the
     * domain still takes the retry once the limit is lifted */
    ray_sym_domain_t* d = ray_sym_domain_open(p);
    if (!d) return 3;
    for (int i = 0; i < 20000; i++) {
        int l = snprintf(buf, sizeof(buf), "new-symbol-number-%d", i);
        if (ray_sym_domain_intern(d, buf, (size_t)l) < 0) return 4;
    }
    low.rlim_cur = (rlim_t)size0 + 4096;
    if (setrlimit(RLIMIT_FSIZE, &low) != 0) return 5;
    /* a later status-change time than the append that made the file: the
     * filesystem's clock past the file's (a probe file's time moved on) */
    {
        struct stat fs, ps;
        char tick[512];
        snprintf(tick, sizeof(tick), "%s.tick", p);
        if (stat(p, &fs) != 0) return 24;
        for (int i = 0; i < 100000; i++) {
            FILE* t = fopen(tick, "wb");
            if (t) fclose(t);
            if (stat(tick, &ps) == 0 && ix_ctime_ns(&ps) != ix_ctime_ns(&fs)) break;
        }
        (void)remove(tick);
    }
    if (ray_sym_domain_flush_append(d, true) == RAY_OK) return 6;
    struct stat st;
    if (stat(p, &st) != 0 || (long)st.st_size != size0) return 7;
    if (dom_app_count(p) != n0) return 8;
    /* the failure rewrote the header and cut the file back, moving its
     * times: the still-cached domain takes it as its own file, not a
     * replacement */
    ray_sym_domain_t* cached = ray_sym_domain_open(p);
    if (cached != d) return 23;
    ray_sym_domain_release(cached);
    if (setrlimit(RLIMIT_FSIZE, &lim) != 0) return 9;
    if (ray_sym_domain_flush_append(d, true) != RAY_OK) return 10;
    ray_sym_domain_release(d);
    d = ray_sym_domain_open(p);
    if (!d || ray_sym_domain_count(d) != n0 + 20000) return 11;
    if (ray_sym_domain_find(d, "new-symbol-number-19999", 23) != n0 + 19999) return 12;
    if (ray_sym_domain_find(d, "base-4999", 9) != 5000) return 13;
    ray_sym_domain_release(d);
    /* a new file that cannot be written whole leaves none behind, and a
     * later flush makes it */
    d = ray_sym_domain_open_or_create(q);
    if (!d) return 14;
    for (int i = 0; i < 20000; i++) {
        int l = snprintf(buf, sizeof(buf), "fresh-symbol-number-%d", i);
        if (ray_sym_domain_intern(d, buf, (size_t)l) < 0) return 15;
    }
    low.rlim_cur = 4096;
    if (setrlimit(RLIMIT_FSIZE, &low) != 0) return 16;
    if (ray_sym_domain_flush_append(d, true) == RAY_OK) return 17;
    if (stat(q, &st) == 0) return 18;
    if (setrlimit(RLIMIT_FSIZE, &lim) != 0) return 19;
    if (ray_sym_domain_flush_append(d, true) != RAY_OK) return 20;
    int64_t nq = ray_sym_domain_count(d);
    ray_sym_domain_release(d);
    d = ray_sym_domain_open(q);
    if (!d || ray_sym_domain_count(d) != nq) return 21;
    if (ray_sym_domain_find(d, "fresh-symbol-number-19999", 25) < 0) return 22;
    ray_sym_domain_release(d);
    return 0;
}

/* Child (test_child_spawn): dom_app_failed_child in a fresh process. */
int dom_child_append_failed(int argc, char** argv) {
    if (argc != 4) return 2;
    domain_setup();
    return dom_app_failed_child(argv[0], argv[1], atol(argv[2]), (int64_t)atoll(argv[3]));
}
#endif

/* An append that fails partway (here a write past RLIMIT_FSIZE, in a child
 * process) leaves the file as it was, the old count over the old records,
 * and the open domain takes the retry; a new file that fails leaves no file
 * behind (no file holding no count). */
static test_result_t test_domain_append_failed(void) {
#ifdef _WIN32
    SKIP("RLIMIT_FSIZE injection is POSIX only");
#else
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_afail");
    char q[1024]; TEST_PATHF(q, "%s_new", p);
    dom_app_clean(p); dom_app_clean(q);
    char buf[64];
    ray_sym_domain_t* d = ray_sym_domain_open_or_create(p);
    TEST_ASSERT_NOT_NULL(d);
    for (int i = 0; i < 5000; i++) {
        int l = snprintf(buf, sizeof(buf), "base-%d", i);
        TEST_ASSERT_TRUE(ray_sym_domain_intern(d, buf, (size_t)l) >= 0);
    }
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
    int64_t n0 = ray_sym_domain_count(d);
    ray_sym_domain_release(d);
    struct stat st;
    TEST_ASSERT_EQ_I(stat(p, &st), 0);
    char ss[32], ns[32];
    snprintf(ss, sizeof ss, "%ld", (long)st.st_size);
    snprintf(ns, sizeof ns, "%lld", (long long)n0);
    const char* args[] = { p, q, ss, ns, NULL };
    int rc = test_child_run("domain/append_failed", args);
    dom_app_clean(p); dom_app_clean(q);
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
#endif
}

/* A torn append: records written past the header count (the count never
 * reached the file).  An open ignores them, the next append writes over
 * them, and the result reads back; records missing before the count are
 * still corruption. */
static test_result_t test_domain_torn_append(void) {
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_torn");
    dom_app_clean(p);
    char buf[64];
    ray_sym_domain_t* d = ray_sym_domain_open_or_create(p);
    TEST_ASSERT_NOT_NULL(d);
    for (int i = 0; i < 20000; i++) {
        int l = snprintf(buf, sizeof(buf), "base-%d", i);
        TEST_ASSERT_TRUE(ray_sym_domain_intern(d, buf, (size_t)l) >= 0);
    }
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, false), RAY_OK);
    int64_t n0 = ray_sym_domain_count(d);
    ray_sym_domain_release(d);
    struct stat st;
    TEST_ASSERT_EQ_I(stat(p, &st), 0);
    long good = (long)st.st_size;

    /* two records and half of a third past the count */
    FILE* f = fopen(p, "ab");
    TEST_ASSERT_NOT_NULL(f);
    const uint8_t junk[] = { 5,0,0,0,'j','u','n','k','1',  4,0,0,0,'j','k','2','3',  9,0,0,0,'p' };
    TEST_ASSERT_EQ_I(fwrite(junk, 1, sizeof junk, f), sizeof junk);
    fclose(f);

    d = ray_sym_domain_open(p);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(d), n0);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "junk1", 5), -1);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "base-19999", 10), 20000);
    /* a flush with nothing new leaves the tail alone; the next append cuts it */
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
    TEST_ASSERT_EQ_I(stat(p, &st), 0);
    TEST_ASSERT_EQ_I((long)st.st_size, good + (long)sizeof junk);
    TEST_ASSERT_TRUE(ray_sym_domain_intern(d, "after-tear", 10) >= 0);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
    TEST_ASSERT_EQ_I(stat(p, &st), 0);
    TEST_ASSERT_EQ_I((long)st.st_size, good + 4 + 10);
    ray_sym_domain_release(d);

    d = ray_sym_domain_open(p);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(d), n0 + 1);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "after-tear", 10), n0);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "base-0", 6), 1);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "junk1", 5), -1);
    ray_sym_domain_release(d);

    /* a tail on a full-rewrite flush is dropped as well */
    f = fopen(p, "ab");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQ_I(fwrite(junk, 1, sizeof junk, f), sizeof junk);
    fclose(f);
    d = ray_sym_domain_open(p);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_TRUE(ray_sym_domain_intern(d, "rewritten", 9) >= 0);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(d, false), RAY_OK);
    TEST_ASSERT_EQ_I(stat(p, &st), 0);
    TEST_ASSERT_EQ_I((long)st.st_size, good + 4 + 10 + 4 + 9);
    ray_sym_domain_release(d);

    /* records short of the count are corruption, not a tail to ignore */
    TEST_ASSERT_EQ_I(truncate(p, st.st_size - 3), 0);
    TEST_ASSERT_NULL(ray_sym_domain_open(p));
    dom_app_clean(p);
    PASS();
}

/* What another process's append does to the symfile at `p`: the file is cut
 * to `keep` bytes when keep >= 0 (a torn tail goes), the records of `strs`
 * are written after the last one, and the header count follows. */
static bool dom_raw_append(const char* p, const char* const* strs, int k, long keep) {
    int64_t c = dom_app_count(p);
    FILE* f = fopen(p, "rb+");
    if (!f || c < 0) { if (f) fclose(f); return false; }
    bool ok = true;
    if (keep >= 0) ok = fflush(f) == 0 && ftruncate(fileno(f), (off_t)keep) == 0;
    ok = ok && fseek(f, 0, SEEK_END) == 0;
    for (int i = 0; ok && i < k; i++) {
        uint32_t l = (uint32_t)strlen(strs[i]);
        ok = fwrite(&l, 4, 1, f) == 1 && fwrite(strs[i], 1, l, f) == l;
    }
    c += k;
    ok = ok && fseek(f, 4, SEEK_SET) == 0 && fwrite(&c, 8, 1, f) == 1;
    return fclose(f) == 0 && ok;
}

/* A reader that opens (or catches up) a symfile while another process
 * appends gets one whole version of it: the count of the file as it was
 * when the reader took the file's size, never a later count over a mapping
 * that stops short of its records.  The hook appends and counts three
 * (then two) records right after the mapping is taken. */
static const char* g_race_strs[3];
static int g_race_k, g_race_armed;
static void dom_race_hook(int ev, const char* path) {
    if (ev != RAY_SYM_DOMAIN_EV_MAPPED || !g_race_armed) return;
    g_race_armed = 0;
    (void)dom_raw_append(path, g_race_strs, g_race_k, -1);
}
static test_result_t test_domain_append_during_map(void) {
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_race");
    dom_app_clean(p);
    char buf[64];
    ray_sym_domain_t* d = ray_sym_domain_open_or_create(p);
    TEST_ASSERT_NOT_NULL(d);
    for (int i = 0; i < 1000; i++) {
        int l = snprintf(buf, sizeof(buf), "base-%d", i);
        TEST_ASSERT_TRUE(ray_sym_domain_intern(d, buf, (size_t)l) >= 0);
    }
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
    int64_t n0 = ray_sym_domain_count(d);
    ray_sym_domain_release(d);

    /* open: the appended records are not in this reader's version */
    g_race_strs[0] = "race-a"; g_race_strs[1] = "race-b"; g_race_strs[2] = "race-c";
    g_race_k = 3; g_race_armed = 1;
    ray_sym_domain_test_hook(dom_race_hook);
    d = ray_sym_domain_open(p);
    ray_sym_domain_test_hook(NULL);
    TEST_ASSERT_EQ_I(g_race_armed, 0);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(d), n0);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "base-999", 8), 1000);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "race-a", 6), -1);

    /* catching up with growth, while more is appended: the growth that
     * was counted when the file was mapped, not the later one */
    const char* ext[1] = { "ext-a" };
    TEST_ASSERT_TRUE(dom_raw_append(p, ext, 1, -1));
    g_race_strs[0] = "late-a"; g_race_strs[1] = "late-b";
    g_race_k = 2; g_race_armed = 1;
    ray_sym_domain_test_hook(dom_race_hook);
    ray_sym_domain_t* d2 = ray_sym_domain_open(p);
    ray_sym_domain_test_hook(NULL);
    TEST_ASSERT_EQ_I(g_race_armed, 0);
    TEST_ASSERT_TRUE(d2 == d);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(d), n0 + 4);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "race-c", 6), n0 + 2);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "ext-a", 5), n0 + 3);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "late-a", 6), -1);
    ray_sym_domain_release(d2);

    /* the next reader has all of it */
    d2 = ray_sym_domain_open(p);
    TEST_ASSERT_TRUE(d2 == d);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(d), n0 + 6);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "late-b", 6), n0 + 5);
    ray_sym_domain_release(d2);
    ray_sym_domain_release(d);
    dom_app_clean(p);
    PASS();
}

/* An open that reads the count before another process's append and maps
 * after it (the hook below appends there) takes the appended records in as
 * bytes past its count.  They are that process's committed records: the
 * next reopen here takes them in, an append from here goes after them, and
 * an append made before any reopen fails instead of cutting them.  Mode 1
 * appends whole between the count read and the map; mode 2 writes the
 * records there and their count right after the map. */
static int g_hdr_mode;
static void dom_hdr_hook(int ev, const char* path) {
    static const char* strs[3] = { "race-a", "race-b", "race-c" };
    if (ev == RAY_SYM_DOMAIN_EV_HEADER && g_hdr_mode == 1) {
        g_hdr_mode = 0;
        (void)dom_raw_append(path, strs, 3, -1);
    } else if (ev == RAY_SYM_DOMAIN_EV_HEADER && g_hdr_mode == 2) {
        g_hdr_mode = 3;
        FILE* f = fopen(path, "ab");
        if (!f) return;
        for (int i = 0; i < 3; i++) {
            uint32_t l = (uint32_t)strlen(strs[i]);
            (void)fwrite(&l, 4, 1, f);
            (void)fwrite(strs[i], 1, l, f);
        }
        fclose(f);
    } else if (ev == RAY_SYM_DOMAIN_EV_MAPPED && g_hdr_mode == 3) {
        g_hdr_mode = 0;
        int64_t c = dom_app_count(path) + 3;
        FILE* f = fopen(path, "rb+");
        if (!f) return;
        if (fseek(f, 4, SEEK_SET) == 0) (void)fwrite(&c, 8, 1, f);
        fclose(f);
    }
}
static test_result_t test_domain_append_before_map(void) {
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_hdrrace");
    char buf[64];
    for (int phase = 0; phase < 3; phase++) {
        dom_app_clean(p);
        ray_sym_domain_t* d = ray_sym_domain_open_or_create(p);
        TEST_ASSERT_NOT_NULL(d);
        for (int i = 0; i < 1000; i++) {
            int l = snprintf(buf, sizeof(buf), "base-%d", i);
            TEST_ASSERT_TRUE(ray_sym_domain_intern(d, buf, (size_t)l) >= 0);
        }
        TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
        int64_t n0 = ray_sym_domain_count(d);
        ray_sym_domain_release(d);

        g_hdr_mode = phase == 1 ? 2 : 1;
        ray_sym_domain_test_hook(dom_hdr_hook);
        d = ray_sym_domain_open(p);
        ray_sym_domain_test_hook(NULL);
        TEST_ASSERT_EQ_I(g_hdr_mode, 0);
        TEST_ASSERT_NOT_NULL(d);
        TEST_ASSERT_EQ_I(ray_sym_domain_count(d), n0);
        TEST_ASSERT_EQ_I(dom_app_count(p), n0 + 3);

        if (phase < 2) {
            /* the next reopen takes the other process's records in */
            ray_sym_domain_t* d2 = ray_sym_domain_open(p);
            TEST_ASSERT_TRUE(d2 == d);
            ray_sym_domain_release(d2);
            TEST_ASSERT_EQ_I(ray_sym_domain_count(d), n0 + 3);
            TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "race-a", 6), n0);
            TEST_ASSERT_TRUE(ray_sym_domain_intern(d, "own", 3) >= 0);
            TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
        } else {
            /* an append before any reopen: refused, the file untouched */
            TEST_ASSERT_TRUE(ray_sym_domain_intern(d, "own", 3) >= 0);
            TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_ERR_CORRUPT);
        }
        ray_sym_domain_release(d);

        d = ray_sym_domain_open(p);
        TEST_ASSERT_NOT_NULL(d);
        TEST_ASSERT_EQ_I(ray_sym_domain_count(d), phase < 2 ? n0 + 4 : n0 + 3);
        TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "race-a", 6), n0);
        TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "race-c", 6), n0 + 2);
        TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "own", 3), phase < 2 ? n0 + 3 : -1);
        ray_sym_domain_release(d);
    }
    dom_app_clean(p);
    PASS();
}

/* A process holding a domain opened over a torn tail survives what another
 * process does to the file next: it cuts the tail and appends a record
 * longer or shorter than the tail, or replaces the file by a whole one; or
 * this process appends first (cutting the tail itself).  And it survives a
 * tail left while it holds the domain, whose own next append cuts it.  The
 * opened image ends at its counted records, not at its file size. */
static test_result_t test_domain_held_torn_tail(void) {
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_heldtorn");
    char buf[64], tp[1024];
    TEST_PATHF(tp, "%s.new", p);
    const uint8_t junk[] = { 5,0,0,0,'j','u','n','k','z' };
    const char* longer[1] = { "a-record-longer-than-the-torn-tail" };
    const char* shorter[1] = { "x" };
    for (int phase = 0; phase < 5; phase++) {
        dom_app_clean(p);
        ray_sym_domain_t* d = ray_sym_domain_open_or_create(p);
        TEST_ASSERT_NOT_NULL(d);
        for (int i = 0; i < 1000; i++) {
            int l = snprintf(buf, sizeof(buf), "base-%d", i);
            TEST_ASSERT_TRUE(ray_sym_domain_intern(d, buf, (size_t)l) >= 0);
        }
        TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
        int64_t n0 = ray_sym_domain_count(d);
        ray_sym_domain_release(d);
        struct stat st;
        TEST_ASSERT_EQ_I(stat(p, &st), 0);
        long good = (long)st.st_size;
        FILE* f;
        if (phase < 4) {   /* opened with a tail */
            f = fopen(p, "ab");
            TEST_ASSERT_NOT_NULL(f);
            TEST_ASSERT_EQ_I(fwrite(junk, 1, sizeof junk, f), sizeof junk);
            fclose(f);
        }
        d = ray_sym_domain_open(p);
        TEST_ASSERT_NOT_NULL(d);
        TEST_ASSERT_EQ_I(ray_sym_domain_count(d), n0);
        const char* added = NULL;
        int64_t cnt = n0;
        if (phase == 0 || phase == 1) {          /* another process cuts the tail and appends */
            added = phase ? shorter[0] : longer[0];
            TEST_ASSERT_TRUE(dom_raw_append(p, phase ? shorter : longer, 1, good));
            cnt = n0 + 1;
        } else if (phase == 2) {                 /* this process appends (cuts), then another */
            TEST_ASSERT_TRUE(ray_sym_domain_intern(d, "own", 3) >= 0);
            TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
            added = "other";
            const char* o[1] = { added };
            TEST_ASSERT_TRUE(dom_raw_append(p, o, 1, -1));
            cnt = n0 + 2;
        } else if (phase == 3) {                 /* another process replaces the file by a whole one */
            added = "r3";
            uint8_t* img = NULL; long n = 0;
            TEST_ASSERT_TRUE(dom_file_bytes(p, &img, &n));
            f = fopen(tp, "wb");
            TEST_ASSERT_NOT_NULL(f);
            TEST_ASSERT_EQ_I(fwrite(img, 1, (size_t)good, f), (size_t)good);
            fclose(f);
            ray_sys_free(img);
            const char* o[1] = { added };
            TEST_ASSERT_TRUE(dom_raw_append(tp, o, 1, -1));
            TEST_ASSERT_EQ_I(rename(tp, p), 0);
            cnt = n0 + 1;
        } else {                                 /* a tail left while it is held */
            f = fopen(p, "ab");
            TEST_ASSERT_NOT_NULL(f);
            TEST_ASSERT_EQ_I(fwrite(junk, 1, sizeof junk, f), sizeof junk);
            fclose(f);
        }
        ray_sym_domain_t* d2 = ray_sym_domain_open(p);
        TEST_ASSERT_TRUE(d2 == d);
        TEST_ASSERT_EQ_I(ray_sym_domain_count(d), cnt);
        if (added) TEST_ASSERT_EQ_I(ray_sym_domain_find(d, added, strlen(added)), cnt - 1);
        TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "junkz", 5), -1);
        ray_sym_domain_release(d2);

        /* its own next append, which cuts a tail that is left */
        TEST_ASSERT_TRUE(ray_sym_domain_intern(d, "after", 5) >= 0);
        TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
        TEST_ASSERT_EQ_I(stat(p, &st), 0);
        if (phase == 4) TEST_ASSERT_EQ_I((long)st.st_size, good + 4 + 5);
        ray_sym_domain_release(d);
        d = ray_sym_domain_open(p);
        TEST_ASSERT_NOT_NULL(d);
        TEST_ASSERT_EQ_I(ray_sym_domain_count(d), cnt + 1);
        TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "after", 5), cnt);
        TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "junkz", 5), -1);
        ray_sym_domain_release(d);
    }
    dom_app_clean(p);
    char z[1024];
    TEST_PATHF(z, "%s.new", p);
    unlink(z);
    PASS();
}

/* The sync calls of a flush_append, in order (the hook's record). */
static int g_sync_ev[16], g_sync_n;
static void dom_sync_hook(int ev, const char* path) {
    (void)path;
    if (ev != RAY_SYM_DOMAIN_EV_MAPPED && g_sync_n < 16) g_sync_ev[g_sync_n++] = ev;
}
static bool dom_sync_seq(int n, const int* want) {
    bool ok = g_sync_n == n;
    for (int i = 0; ok && i < n; i++) ok = g_sync_ev[i] == want[i];
    g_sync_n = 0;
    return ok;
}

/* The durability of an append: a durable one syncs the records before the
 * count is written and the file again after (the directory too, once: the
 * first durable one after a file that nothing has synced); a non-durable
 * one syncs nothing, and a later durable flush with nothing new, on the
 * same open domain, syncs what it left. */
static test_result_t test_domain_append_sync_order(void) {
    enum { SF = RAY_SYM_DOMAIN_EV_SYNC_FILE, CT = RAY_SYM_DOMAIN_EV_COUNT, SD = RAY_SYM_DOMAIN_EV_SYNC_DIR };
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_sync");
    dom_app_clean(p);
    char buf[64];
    ray_sym_domain_t* d = ray_sym_domain_open_or_create(p);
    TEST_ASSERT_NOT_NULL(d);
    for (int i = 0; i < 100; i++) {
        int l = snprintf(buf, sizeof(buf), "base-%d", i);
        TEST_ASSERT_TRUE(ray_sym_domain_intern(d, buf, (size_t)l) >= 0);
    }
    /* a file made non-durably: nothing synced yet */
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, false), RAY_OK);
    g_sync_n = 0;
    ray_sym_domain_test_hook(dom_sync_hook);

    /* a non-durable append writes the count and syncs nothing */
    TEST_ASSERT_TRUE(ray_sym_domain_intern(d, "nd-1", 4) >= 0);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, false), RAY_OK);
    TEST_ASSERT_TRUE(dom_sync_seq(1, (const int[]){ CT }));
    /* nothing new, durable: the unsynced bytes and the directory entry */
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
    TEST_ASSERT_TRUE(dom_sync_seq(2, (const int[]){ SF, SD }));
    /* now there is nothing left to sync */
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
    TEST_ASSERT_TRUE(dom_sync_seq(0, NULL));
    /* a durable append: records, count, file; the directory is not touched */
    TEST_ASSERT_TRUE(ray_sym_domain_intern(d, "d-1", 3) >= 0);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
    TEST_ASSERT_TRUE(dom_sync_seq(3, (const int[]){ SF, CT, SF }));
    ray_sym_domain_test_hook(NULL);
    ray_sym_domain_release(d);

    /* a durable append to a file nothing had synced: the directory as well */
    dom_app_clean(p);
    d = ray_sym_domain_open_or_create(p);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_TRUE(ray_sym_domain_intern(d, "x-0", 3) >= 0);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, false), RAY_OK);
    g_sync_n = 0;
    ray_sym_domain_test_hook(dom_sync_hook);
    TEST_ASSERT_TRUE(ray_sym_domain_intern(d, "x-1", 3) >= 0);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
    TEST_ASSERT_TRUE(dom_sync_seq(4, (const int[]){ SF, CT, SF, SD }));
    ray_sym_domain_test_hook(NULL);
    ray_sym_domain_release(d);
    dom_app_clean(p);
    PASS();
}

/* A table open reads none of its symbol file: the first reader that reads
 * many of its entries (ray_sym_domain_raw_want, the one trigger) and finds
 * the file mostly not in the page cache reads it whole, once per open, by
 * the memory rule (RAY_SYM_PRELOAD: 0 never, 1 always).
 * ray_sym_domain_raw_cold only answers whether the file is resident. */
static int g_preload_ev;
static void dom_preload_hook(int ev, const char* path) {
    (void)path;
    if (ev == RAY_SYM_DOMAIN_EV_PRELOAD) g_preload_ev++;
}
/* A table of n rows: symbols (s, each repeated over dup rows in a row),
 * the row numbers (g) and 16 keys (k), saved uncompressed to dir with its
 * symbols in the symfile sym. */
static ray_err_t dom_preload_save_dup(const char* dir, const char* sym, int n, const char* tag, int dup) {
    ray_t* v = ray_sym_vec_new(RAY_SYM_W32, n);
    if (RAY_IS_ERR(v)) return RAY_ERR_OOM;
    v->len = n;
    uint32_t* ids = (uint32_t*)ray_data(v);
    char buf[64];
    for (int i = 0; i < n; i++) {
        unsigned u = (unsigned)(i / dup);
        int l = snprintf(buf, sizeof buf, "%s-%u-%08x-%08x", tag, u,
                         u * 2654435761u, u * 40503u + 7u);
        ids[i] = (uint32_t)ray_sym_intern(buf, (size_t)l);
    }
    ray_t* gv = ray_vec_new(RAY_I64, n);
    if (RAY_IS_ERR(gv)) { ray_release(v); return RAY_ERR_OOM; }
    gv->len = n;
    for (int i = 0; i < n; i++) ((int64_t*)ray_data(gv))[i] = i;
    ray_t* kv = ray_vec_new(RAY_I64, n);
    if (RAY_IS_ERR(kv)) { ray_release(v); ray_release(gv); return RAY_ERR_OOM; }
    kv->len = n;
    for (int i = 0; i < n; i++) ((int64_t*)ray_data(kv))[i] = i % 16;
    ray_t* tb = ray_table_add_col(ray_table_new(3), ray_sym_intern("s", 1), v);
    tb = ray_table_add_col(tb, ray_sym_intern("g", 1), gv);
    tb = ray_table_add_col(tb, ray_sym_intern("k", 1), kv);
    ray_release(v);
    ray_release(gv);
    ray_release(kv);
    if (RAY_IS_ERR(tb)) return RAY_ERR_OOM;
    ray_err_t err = ray_splay_save_mode(tb, dir, sym, RAY_COMPRESS_OFF);
    ray_release(tb);
    return err;
}
/* The same at dir, its symfile dir/.sym (named in sym). */
static ray_err_t dom_preload_table(const char* dir, char* sym, size_t cap, int n, const char* tag,
                                   int dup) {
    (void)ray_test_rm_rf(dir);
    snprintf(sym, cap, "%s/.sym", dir);
    return dom_preload_save_dup(dir, sym, n, tag, dup);
}
static bool dom_preload_pin(ray_t* t, ray_sym_domain_raw_t* raw) {
    ray_t* col = t && !RAY_IS_ERR(t) ? ray_table_get_col(t, ray_sym_intern("s", 1)) : NULL;
    return col && ray_sym_domain_raw_pin(ray_sym_vec_domain(col), raw) && raw->ib;
}
static test_result_t test_domain_preload_on_need(void) {
#if defined(_WIN32)
    PASS();   /* no whole read there */
#else
    enum { N = 70000 };   /* ~2.5 MB: past the smallest file read whole and RAY_SYM_WANT_MIN */
    const char* dir = ray_test_tmp("/tmp/rayforce_test_domain_preload");
    char sym[1100];
    TEST_ASSERT_EQ_I(dom_preload_table(dir, sym, sizeof sym, N, "cold", 1), RAY_OK);
    g_preload_ev = 0;
    ray_sym_domain_test_hook(dom_preload_hook);
    ray_sym_domain_raw_t raw;

    ray_t* t1 = ray_splay_load(dir, sym);
    TEST_ASSERT_EQ_I(g_preload_ev, 0);   /* the open reads nothing */
    TEST_ASSERT_TRUE(dom_preload_pin(t1, &raw));
    setenv("RAY_SYM_PRELOAD", "1", 1);
    setenv("RAY_SYM_COLD", "0", 1);      /* resident: nothing to read */
    ray_sym_domain_raw_want(&raw, N);
    setenv("RAY_SYM_COLD", "1", 1);
    ray_sym_domain_raw_want(&raw, RAY_SYM_WANT_MIN - 1);   /* a few rows */
    TEST_ASSERT_TRUE(ray_sym_domain_raw_cold(&raw));       /* the answer reads nothing */
    TEST_ASSERT_EQ_I(g_preload_ev, 0);
    setenv("RAY_SYM_PRELOAD", "0", 1);   /* refused: it stays due */
    ray_sym_domain_raw_want(&raw, N);
    TEST_ASSERT_EQ_I(g_preload_ev, 0);
    setenv("RAY_SYM_PRELOAD", "1", 1);
    ray_sym_domain_raw_want(&raw, N);
    TEST_ASSERT_EQ_I(g_preload_ev, 1);
    ray_sym_domain_raw_want(&raw, N);     /* once */
    TEST_ASSERT_EQ_I(g_preload_ev, 1);
    ray_sym_domain_raw_unpin(raw.dom);
    /* read whole once: a later open of the same file leaves nothing to read */
    ray_t* t2 = ray_splay_load(dir, sym);
    TEST_ASSERT_TRUE(dom_preload_pin(t2, &raw));
    ray_sym_domain_raw_want(&raw, N);
    TEST_ASSERT_EQ_I(g_preload_ev, 1);
    ray_sym_domain_raw_unpin(raw.dom);

    unsetenv("RAY_SYM_COLD");
    unsetenv("RAY_SYM_PRELOAD");
    ray_sym_domain_test_hook(NULL);
    ray_release(t2); ray_release(t1);
    (void)ray_test_rm_rf(dir);
    PASS();
#endif
}

#if defined(__linux__)
/* The pages of a loaded table's symfile out of the page cache: the
 * domain's mapping let go of them, then the file's dropped. */
static bool dom_preload_evict(ray_t* t, const char* sym) {
    ray_sym_domain_raw_t raw;
    struct stat st;
    if (!dom_preload_pin(t, &raw) || stat(sym, &st) != 0) return false;
    ray_vm_release((void*)raw.map, (size_t)st.st_size);
    int fd = open(sym, O_RDONLY);
    bool ok = fd >= 0 && fdatasync(fd) == 0 &&
              posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED) == 0;
    if (fd >= 0) close(fd);
    ok = ok && ray_sym_domain_raw_cold(&raw);   /* as the readers will find it */
    ray_sym_domain_raw_unpin(raw.dom);
    return ok;
}

/* The query reads the column's strings broadly (reads = 1): its table,
 * opened and its symfile out of the page cache, is read whole by it, once.
 * reads = 0: it reads only lengths or few entries, and leaves it unread.
 * check (or NULL), evaluated after each run, must answer true. */
static test_result_t dom_preload_check(const char* tag, const char* name, const char* q, int reads,
                                       int rows, const char* check, int dup) {
    char path[256], sym[1100];
    snprintf(path, sizeof path, "/tmp/rayforce_test_domain_preload_%s", tag);
    const char* dir = ray_test_tmp(path);
    TEST_ASSERT_EQ_I(dom_preload_table(dir, sym, sizeof sym, rows, tag, dup), RAY_OK);
    ray_t* t = ray_splay_load(dir, sym);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern(name, strlen(name)), t), RAY_OK);
    TEST_ASSERT_TRUE(dom_preload_evict(t, sym));
    ray_release(t);
    g_preload_ev = 0;
    for (int run = 0; run < 2; run++) {   /* the cold run and the one after */
        ray_t* r = ray_eval_str(q);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        ray_release(r);
        TEST_ASSERT_EQ_I(g_preload_ev, reads);
        if (check) {
            r = ray_eval_str(check);
            TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8);
            ray_release(r);
        }
    }
    char unset[64];
    snprintf(unset, sizeof unset, "(set %s 0)", name);
    ray_release(ray_eval_str(unset));
    (void)ray_test_rm_rf(dir);
    PASS();
}
static test_result_t dom_preload_query(const char* tag, const char* name, const char* q, int reads,
                                       int rows) {
    return dom_preload_check(tag, name, q, reads, rows, NULL, 1);
}

/* like over a parted SYM column: two partitions share root/.sym, which a
 * splayed open of one of them leaves due (a parted open does not). */
static test_result_t dom_preload_parted_like(void) {
    const char* root = ray_test_tmp("/tmp/rayforce_test_domain_preload_parted");
    char sym[1100], d1[1100], d2[1100];
    (void)ray_test_rm_rf(root);
    snprintf(sym, sizeof sym, "%s/.sym", root);
    snprintf(d1, sizeof d1, "%s/2024.01.01/t", root);
    snprintf(d2, sizeof d2, "%s/2024.01.02/t", root);
    TEST_ASSERT_EQ_I(dom_preload_save_dup(d1, sym, 40000, "pa", 1), RAY_OK);
    TEST_ASSERT_EQ_I(dom_preload_save_dup(d2, sym, 40000, "pb", 1), RAY_OK);
    ray_t* t = ray_splay_load(d1, sym);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    ray_t* pt = ray_read_parted(root, "t");
    TEST_ASSERT_TRUE(pt && !RAY_IS_ERR(pt));
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("ppt_t", 5), pt), RAY_OK);
    ray_release(pt);
    TEST_ASSERT_TRUE(dom_preload_evict(t, sym));
    g_preload_ev = 0;
    const char* q = "(count (select {from: ppt_t where: (like s \"*-7*\")}))";
    for (int i = 0; i < 2; i++) {
        ray_t* r = ray_eval_str(q);
        TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
        ray_release(r);
        TEST_ASSERT_EQ_I(g_preload_ev, 1);
    }
    ray_release(ray_eval_str("(set ppt_t 0)"));
    ray_release(t);
    (void)ray_test_rm_rf(root);
    PASS();
}
#endif

/* A string function of the column over the rows a where: keeps
 * (sym_map_by_code, string.c) reads, of the cold symfile, the pages of the
 * entries those rows name (EV_NAMED) and no others; when they are most of
 * the file, its whole read; once the file is resident, nothing. */
#if defined(__linux__)
static int g_named_ev;
static void dom_named_hook(int ev, const char* path) {
    (void)path;
    if (ev == RAY_SYM_DOMAIN_EV_PRELOAD) g_preload_ev++;
    if (ev == RAY_SYM_DOMAIN_EV_NAMED) g_named_ev++;
}
static bool dom_named_count(const char* q, int64_t want) {
    ray_t* r = ray_eval_str(q);
    bool ok = r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == want;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    return ok;
}
#endif
static test_result_t test_domain_preload_named(void) {
#if defined(__linux__)
    enum { N = 300000 };   /* ~11 MB of entries */
    setenv("RAY_SYM_PRELOAD", "1", 1);
    unsetenv("RAY_SYM_COLD");
    ray_sym_domain_test_hook(dom_named_hook);
    const char* dir = ray_test_tmp("/tmp/rayforce_test_domain_preload_named");
    char sym[1100];
    TEST_ASSERT_EQ_I(dom_preload_table(dir, sym, sizeof sym, N, "nm", 1), RAY_OK);
    ray_t* t = ray_splay_load(dir, sym);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("pnm_t", 5), t), RAY_OK);
    ray_sym_domain_raw_t raw;
    TEST_ASSERT_TRUE(dom_preload_pin(t, &raw));
    size_t sl = 0;
    const char* far = ray_sym_domain_raw_str(&raw, raw.count - 1000, &sl);
    TEST_ASSERT_TRUE(far != NULL);
    /* rows g < 20000 name the entries of nm-0 .. nm-19999: their prefixes
     * of 4 bytes are nm-0 .. nm-9 */
    const char* few = "(count (select {from: pnm_t by: {p: (substr s 0 4)} c: (count s) where: (< g 20000)}))";
    const char* most = "(count (select {from: pnm_t by: {p: (substr s 0 4)} c: (count s) where: (< g 290000)}))";
    TEST_ASSERT_TRUE(dom_preload_evict(t, sym));
    g_preload_ev = 0; g_named_ev = 0;
    TEST_ASSERT_TRUE(dom_named_count(few, 10));
    TEST_ASSERT_EQ_I(g_named_ev, 1);
    TEST_ASSERT_EQ_I(g_preload_ev, 0);
    TEST_ASSERT_FALSE(ray_vm_resident(far, 1));   /* an entry no row names: not read */
    TEST_ASSERT_TRUE(dom_preload_evict(t, sym));
    TEST_ASSERT_TRUE(dom_named_count(most, 10));
    TEST_ASSERT_EQ_I(g_named_ev, 1);
    TEST_ASSERT_EQ_I(g_preload_ev, 1);            /* most of the file: read whole */
    TEST_ASSERT_TRUE(ray_vm_resident(far, 1));
    TEST_ASSERT_TRUE(dom_named_count(few, 10));   /* resident: nothing to read */
    TEST_ASSERT_EQ_I(g_named_ev, 1);
    TEST_ASSERT_EQ_I(g_preload_ev, 1);
    ray_sym_domain_raw_unpin(raw.dom);
    ray_release(ray_eval_str("(set pnm_t 0)"));
    ray_release(t);
    unsetenv("RAY_SYM_PRELOAD");
    ray_sym_domain_test_hook(NULL);
    (void)ray_test_rm_rf(dir);
#endif
    PASS();
}

/* The named read stays within half the memory the heap leaves: the RAM
 * limit less the committed heap, or the anonymous watermark less it when
 * that is less (an instance's -m share).  With less room than that the
 * reader faults its entries (no EV_NAMED); with room, they are read.
 * RAY_SYM_PRELOAD=0 reads none, =1 reads them whatever the room. */
#if defined(__linux__)
/* The heap's own watermark setting: an explicit one reads back the same
 * from both accessors; the default (0) leaves the budget at the RAM limit. */
static int64_t dom_named_wm_setting(void) {
    int64_t wm = ray_heap_anon_watermark();
    return ray_heap_mem_budget() == wm ? wm : 0;
}
/* q run over the evicted file with the RAM limit lim and the watermark wm
 * (0: left as they are), both put back after; the named reads it took
 * must number want. */
static bool dom_named_room_run(ray_t* t, const char* sym, const char* q, int64_t lim, int64_t wm,
                               int want) {
    if (!dom_preload_evict(t, sym)) return false;
    int64_t lim0 = __RUNTIME->ram_limit, wm0 = dom_named_wm_setting();
    g_named_ev = 0;
    if (lim) __RUNTIME->ram_limit = lim;
    if (wm) ray_heap_set_anon_watermark(wm);
    bool ok = dom_named_count(q, 10);
    __RUNTIME->ram_limit = lim0;
    if (wm) ray_heap_set_anon_watermark(wm0);
    return ok && g_named_ev == want;
}
#endif
static test_result_t test_domain_preload_named_room(void) {
#if defined(__linux__)
    enum { N = 300000 };   /* ~11 MB of entries; rows g < 20000 name ~0.7 MB of them */
    unsetenv("RAY_SYM_PRELOAD");
    unsetenv("RAY_SYM_COLD");
    ray_sym_domain_test_hook(dom_named_hook);
    const char* dir = ray_test_tmp("/tmp/rayforce_test_domain_named_room");
    char sym[1100];
    TEST_ASSERT_EQ_I(dom_preload_table(dir, sym, sizeof sym, N, "nr", 1), RAY_OK);
    ray_t* t = ray_splay_load(dir, sym);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("pnr_t", 5), t), RAY_OK);
    const char* few = "(count (select {from: pnr_t by: {p: (substr s 0 4)} c: (count s) where: (< g 20000)}))";
    const int64_t little = (int64_t)256 << 10;   /* room under twice the named bytes */
    const int64_t high = INT64_C(1) << 40;       /* a watermark that bounds nothing */
    /* the RAM limit's room alone: the default watermark would follow the
     * lowered limit and bound it first */
    bool by_lim = dom_named_room_run(t, sym, few, ray_heap_anon_committed() + little, high, 0);
    bool by_wm  = dom_named_room_run(t, sym, few, 0, ray_heap_anon_committed() + little, 0);
    bool room   = dom_named_room_run(t, sym, few, 0, 0, 1);
    setenv("RAY_SYM_PRELOAD", "1", 1);
    bool always = dom_named_room_run(t, sym, few, ray_heap_anon_committed() + little, high, 1);
    setenv("RAY_SYM_PRELOAD", "0", 1);
    bool never  = dom_named_room_run(t, sym, few, 0, 0, 0);
    unsetenv("RAY_SYM_PRELOAD");
    ray_release(ray_eval_str("(set pnr_t 0)"));
    ray_release(t);
    ray_sym_domain_test_hook(NULL);
    (void)ray_test_rm_rf(dir);
    /* The queries under the lowered watermark spilled, and no boundary
     * followed them: one under the unbounded watermark, as the heap tests
     * end, so no relief is left due for a later test's boundary. */
    int64_t wm0 = dom_named_wm_setting();
    ray_heap_set_anon_watermark(high);
    ray_heap_relieve();
    ray_heap_set_anon_watermark(wm0);
    TEST_ASSERT(by_lim, "named entries read past half the room the RAM limit leaves");
    TEST_ASSERT(by_wm, "named entries read past half the room the watermark leaves");
    TEST_ASSERT(room, "named entries not read with room for them");
    TEST_ASSERT(always, "RAY_SYM_PRELOAD=1: named entries not read");
    TEST_ASSERT(never, "RAY_SYM_PRELOAD=0: named entries read");
#endif
    PASS();
}

/* One symbol file under two columns, as a table's shared file holds every
 * string column's strings: s (n strings "sa-...") then t (n others), and
 * the row numbers g; saved with `mode` (under RAY_COMPRESS_ON, opened
 * mapped: s encoded).  A like over s in a where: reads s's entries,
 * about half the file: their pages (EV_NAMED), not the whole file, nor
 * t's last entry; run again, finds them resident and reads nothing.  (The
 * where: of a top-k reads none ahead: preload_named_fused.) */
#if defined(__linux__)
static ray_err_t dom_named_save2(const char* dir, const char* sym, int n, ray_compress_t mode) {
    ray_t* v = ray_sym_vec_new(RAY_SYM_W32, n);
    ray_t* w = ray_sym_vec_new(RAY_SYM_W32, n);
    ray_t* gv = ray_vec_new(RAY_I64, n);
    if (RAY_IS_ERR(v) || RAY_IS_ERR(w) || RAY_IS_ERR(gv)) return RAY_ERR_OOM;
    v->len = w->len = gv->len = n;
    char buf[64];
    for (int i = 0; i < n; i++) {
        int l = snprintf(buf, sizeof buf, "sa-%d-%08x", i, (unsigned)i * 2654435761u);
        ((uint32_t*)ray_data(v))[i] = (uint32_t)ray_sym_intern(buf, (size_t)l);
        ((int64_t*)ray_data(gv))[i] = i;
    }
    for (int i = 0; i < n; i++) {
        int l = snprintf(buf, sizeof buf, "tb-%d-%08x", i, (unsigned)i * 40503u);
        ((uint32_t*)ray_data(w))[i] = (uint32_t)ray_sym_intern(buf, (size_t)l);
    }
    ray_t* tb = ray_table_add_col(ray_table_new(3), ray_sym_intern("s", 1), v);
    tb = ray_table_add_col(tb, ray_sym_intern("t", 1), w);
    tb = ray_table_add_col(tb, ray_sym_intern("g", 1), gv);
    ray_release(v); ray_release(w); ray_release(gv);
    if (RAY_IS_ERR(tb)) return RAY_ERR_OOM;
    ray_err_t err = ray_splay_save_mode(tb, dir, sym, mode);
    ray_release(tb);
    return err;
}
static test_result_t dom_named_shared(ray_compress_t mode) {
    enum { N = 150000 };
    const char* dir = ray_test_tmp(mode == RAY_COMPRESS_ON ? "/tmp/rayforce_test_domain_named_z"
                                                           : "/tmp/rayforce_test_domain_named_p");
    char sym[1100];
    (void)ray_test_rm_rf(dir);
    snprintf(sym, sizeof sym, "%s/.sym", dir);
    TEST_ASSERT_EQ_I(dom_named_save2(dir, sym, N, mode), RAY_OK);
    /* mapped: an encoded s stays encoded */
    ray_t* t = mode == RAY_COMPRESS_ON ? ray_read_splayed(dir, sym) : ray_splay_load(dir, sym);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("pns_t", 5), t), RAY_OK);
    ray_sym_domain_raw_t raw;
    TEST_ASSERT_TRUE(dom_preload_pin(t, &raw));
    size_t sl = 0;
    const char* last = ray_sym_domain_raw_str(&raw, raw.count - 1, &sl);   /* t's last string */
    TEST_ASSERT_TRUE(last != NULL && sl > 3 && memcmp(last, "tb-", 3) == 0);
    TEST_ASSERT_TRUE(dom_preload_evict(t, sym));
    g_preload_ev = 0; g_named_ev = 0;
    /* the rows whose i (sa-<i>-...) has a 7: 150000 less the 9^5 + 5*9^4
     * without one */
    TEST_ASSERT_TRUE(dom_named_count("(count (select {from: pns_t where: (like s \"sa-*7*-*\")}))", 58146));
    TEST_ASSERT_EQ_I(g_named_ev, 1);
    TEST_ASSERT_EQ_I(g_preload_ev, 0);
    TEST_ASSERT_FALSE(ray_vm_resident(last, 1));
    /* again: s's entries are resident, though half the file is not --
     * nothing is read */
    TEST_ASSERT_TRUE(dom_named_count("(count (select {from: pns_t where: (like s \"sa-*7*-*\")}))", 58146));
    TEST_ASSERT_EQ_I(g_named_ev, 1);
    TEST_ASSERT_EQ_I(g_preload_ev, 0);
    TEST_ASSERT_TRUE(ray_sym_domain_raw_cold(&raw));   /* the file as a whole: cold */
    ray_sym_domain_raw_unpin(raw.dom);
    ray_release(ray_eval_str("(set pns_t 0)"));
    ray_release(t);
    (void)ray_test_rm_rf(dir);
    PASS();
}
#endif
static test_result_t test_domain_preload_named_shared(void) {
#if defined(__linux__)
    setenv("RAY_SYM_PRELOAD", "1", 1);
    unsetenv("RAY_SYM_COLD");
    ray_sym_domain_test_hook(dom_named_hook);
    test_result_t r = dom_named_shared(RAY_COMPRESS_OFF);
    if (r.status == TEST_PASS) r = dom_named_shared(RAY_COMPRESS_ON);
    unsetenv("RAY_SYM_PRELOAD");
    ray_sym_domain_test_hook(NULL);
    return r;
#else
    PASS();
#endif
}

/* The fused like of a top-k's where: over an encoded SYM column (a table
 * saved compressed and opened mapped, s generation 2 and not decoded)
 * reads no entries ahead: the top-k evaluates it on the rows its pruning
 * leaves (here the first ones by g), whose entries it faults; the cold
 * file stays cold. */
static test_result_t test_domain_preload_named_fused(void) {
#if defined(__linux__)
    setenv("RAY_SYM_PRELOAD", "1", 1);
    unsetenv("RAY_SYM_COLD");
    ray_sym_domain_test_hook(dom_named_hook);
    const char* dir = ray_test_tmp("/tmp/rayforce_test_domain_named_f");
    (void)ray_test_rm_rf(dir);
    char sym[1100], q[4096];
    snprintf(sym, sizeof sym, "%s/c.sym", dir);
    /* u, after t, puts the file's last entry ~10 MB past s's: beyond any
     * read-ahead or read-around window of s's faults */
    const char* pad = "0123456789012345678901234567890123456789012345678901234567890123";
    snprintf(q, sizeof q,
             "(do (set n 150000)"
             " (set T (table [s t u g] (list (as 'SYMBOL (map (fn [i] (format \"sa-%%-x\" i)) (til n)))"
             " (as 'SYMBOL (map (fn [i] (format \"tb-%%-y\" i)) (til n)))"
             " (as 'SYMBOL (map (fn [i] (format \"uc-%%-%s\" i)) (til n))) (til n))))"
             " (.db.splayed.set \"%s/c/\" T \"%s\" {compress: true})"
             " (set T 0) (set pnf_t (.db.splayed.get \"%s/c/\" \"%s\")) 0)", pad, dir, sym, dir, sym);
    ray_t* r = ray_eval_str(q);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    /* s is encoded and not decoded: the fused predicate reads it by range */
    r = ray_eval_str("(and (== (at (.idx.info pnf_t 's) 'gen) 2) (not (at (.idx.info pnf_t 's) 'materialized)))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8);
    ray_release(r);
    ray_sym_domain_t* dom = ray_sym_domain_open(sym);
    TEST_ASSERT_TRUE(dom != NULL);
    ray_sym_domain_raw_t raw;
    TEST_ASSERT_TRUE(ray_sym_domain_raw_pin(dom, &raw) && raw.ib);
    size_t sl = 0;
    const char* last = ray_sym_domain_raw_str(&raw, raw.count - 1, &sl);   /* u's last string */
    TEST_ASSERT_TRUE(last != NULL && sl > 3 && memcmp(last, "uc-", 3) == 0);
    struct stat st;
    TEST_ASSERT_EQ_I(stat(sym, &st), 0);
    ray_vm_release((void*)raw.map, (size_t)st.st_size);
    int fd = open(sym, O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0 && fdatasync(fd) == 0 && posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED) == 0);
    close(fd);
    TEST_ASSERT_TRUE(ray_sym_domain_raw_cold(&raw));
    g_preload_ev = 0; g_named_ev = 0;
    uint64_t ran = 0, declined = 0;
    ray_fused_topk_counters_reset();
    /* i with a 7 (sa-<i>-x), first five by g: 7 17 27 37 47 */
    TEST_ASSERT_TRUE(dom_named_count("(sum (at (select {from: pnf_t where: (like s \"sa-*7*-*\") asc: g take: 5}) 'g))", 135));
    ray_fused_topk_counters(&ran, &declined);
    TEST_ASSERT_EQ_I(ran, 1);
    TEST_ASSERT_EQ_I(declined, 0);
    TEST_ASSERT_EQ_I(g_named_ev, 0);
    TEST_ASSERT_EQ_I(g_preload_ev, 0);
    TEST_ASSERT_FALSE(ray_vm_resident(last, 1));
    TEST_ASSERT_TRUE(ray_sym_domain_raw_cold(&raw));
    /* no row passes: the heaps never fill, nothing is pruned and the like
     * runs over every row of s, faulting s's entries as it goes -- still
     * nothing read ahead, u's entries left cold */
    ray_fused_topk_counters_reset();
    TEST_ASSERT_TRUE(dom_named_count("(count (select {from: pnf_t where: (like s \"sa-*nosuch*\") asc: g take: 5}))", 0));
    ray_fused_topk_counters(&ran, &declined);
    TEST_ASSERT_EQ_I(ran, 1);
    TEST_ASSERT_EQ_I(declined, 0);
    TEST_ASSERT_EQ_I(g_named_ev, 0);
    TEST_ASSERT_EQ_I(g_preload_ev, 0);
    TEST_ASSERT_FALSE(ray_vm_resident(last, 1));
    r = ray_eval_str("(not (at (.idx.info pnf_t 's) 'materialized))");   /* still read by range */
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8);
    ray_release(r);
    ray_sym_domain_raw_unpin(dom);
    ray_sym_domain_release(dom);
    ray_release(ray_eval_str("(set pnf_t 0)"));
    unsetenv("RAY_SYM_PRELOAD");
    ray_sym_domain_test_hook(NULL);
    (void)ray_test_rm_rf(dir);
#endif
    PASS();
}

/* A cancel during the whole read: the chunks after it are left, the file
 * does not count as read, and the read stays due -- the query answers the
 * cancel, the next one reads the file again and answers the strings' own. */
static test_result_t test_domain_preload_cancel(void) {
#if defined(__linux__) && defined(DEBUG)
    setenv("RAY_SYM_PRELOAD", "1", 1);
    unsetenv("RAY_SYM_COLD");
    ray_sym_domain_test_hook(dom_preload_hook);
    const char* dir = ray_test_tmp("/tmp/rayforce_test_domain_preload_cancel");
    char sym[1100];
    /* rows past the parallel like's threshold: the cancelled run's like
     * tasks are skipped, so only the whole read could bring the file in */
    TEST_ASSERT_EQ_I(dom_preload_table(dir, sym, sizeof sym, 120000, "cn", 1), RAY_OK);
    ray_t* t = ray_splay_load(dir, sym);
    TEST_ASSERT_TRUE(t && !RAY_IS_ERR(t));
    TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern("pcn_t", 5), t), RAY_OK);
    TEST_ASSERT_TRUE(dom_preload_evict(t, sym));
    const char* q = "(sum (like (at pcn_t 's) \"*-7*\"))";
    g_preload_ev = 0;
    ray_sym_domain_batch_cancel_for_test(RAY_SYM_DOMAIN_CANCEL_PRELOAD);
    ray_t* r = ray_eval_str(q);
    bool cancelled = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "cancel") == 0;
    if (r && RAY_IS_ERR(r)) ray_error_free(r); else if (r) ray_release(r);
    ray_clear_interrupt();
    TEST_ASSERT_TRUE(cancelled);
    TEST_ASSERT_EQ_I(g_preload_ev, 1);
    /* the read stopped at its first chunk: the file is still cold.  With
     * no pool workers (TEST_CORES=0) the like runs serially and reads the
     * strings itself, so only a pool can show it. */
    if (ray_pool_get() && ray_pool_get()->n_workers > 0) {
        ray_sym_domain_raw_t raw;
        TEST_ASSERT_TRUE(dom_preload_pin(t, &raw));
        bool cold = ray_sym_domain_raw_cold(&raw);
        ray_sym_domain_raw_unpin(raw.dom);
        TEST_ASSERT(cold, "the cancelled read left the file cold");
    }
    TEST_ASSERT_TRUE(dom_preload_evict(t, sym));   /* anything the cancelled run read: out again */
    r = ray_eval_str(q);
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    TEST_ASSERT_EQ_I(g_preload_ev, 2);   /* due again: read whole this time */
    r = ray_eval_str("(== (sum (like (at pcn_t 's) \"*-7*\")) (sum (like (as 'STR (at pcn_t 's)) \"*-7*\")))");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8);
    ray_release(r);
    ray_release(ray_eval_str("(set pcn_t 0)"));
    ray_release(t);
    unsetenv("RAY_SYM_PRELOAD");
    ray_sym_domain_test_hook(NULL);
    (void)ray_test_rm_rf(dir);
#endif
    PASS();
}

/* Broad readers of a cold symfile read it whole: like, a key derived from
 * the column (decided over its distinct values), a string function over
 * every row, a like in a top-k's where:.  Lengths per group and a dict
 * keyed by the column read none of it. */
static test_result_t test_domain_preload_readers(void) {
#if defined(__linux__)
    setenv("RAY_SYM_PRELOAD", "1", 1);
    unsetenv("RAY_SYM_COLD");
    ray_sym_domain_test_hook(dom_preload_hook);
    test_result_t r = dom_preload_query("like", "plk_t", "(sum (like (at plk_t 's) \"*-7*\"))", 1, 70000);
    if (r.status == TEST_PASS)
        r = dom_preload_query("dkey", "pdk_t",
                              "(count (select {from: pdk_t by: (substr s 0 9) c: (count s)}))", 1, 70000);
    if (r.status == TEST_PASS)
        r = dom_preload_query("find", "pfd_t",
                              "(sum (at (select {from: pfd_t f: (str-find s \"-7\")}) 'f))", 1, 70000);
    /* a top-k's where: evaluated on the rows its pruning leaves, often a
     * few: nothing read whole (preload_named_fused) */
    if (r.status == TEST_PASS)
        r = dom_preload_query("fpred", "pfp_t",
                              "(count (select {from: pfp_t where: (like s \"*-7*\") asc: g take: 10}))", 0, 70000);
    /* the lengths of the index only: nothing read whole */
    if (r.status == TEST_PASS)
        r = dom_preload_query("slen", "psl_t",
                              "(count (select {from: psl_t by: k l: (avg (strlen s))}))", 0, 70000);
    if (r.status == TEST_PASS)
        r = dom_preload_query("slen1", "ps1_t", "(count (select {from: ps1_t l: (avg (strlen s))}))", 0, 70000);
    if (r.status == TEST_PASS)
        r = dom_preload_query("dict", "pdc_t", "(count (dict (at pdc_t 's) (at pdc_t 'g)))", 0, 70000);
    /* a where keeping 70000 of 600000 rows, an if over the SYM column
     * among the keys: those rows name under an eighth of the dictionary */
    if (r.status == TEST_PASS)
        r = dom_preload_query("ifkey", "pif_t",
                              "(count (select {from: pif_t by: {k: k src: (if (== k 0) s \"\") dst: s}"
                              " c: (count s) where: (< g 70000) desc: c take: 10}))", 0, 600000);
    /* like over a parted column (string.c, its segments) */
    if (r.status == TEST_PASS) r = dom_preload_parted_like();
    /* a key derived from the column beside another key: the derived key's
     * distinct values, read in chunks (each symbol on two rows, so the
     * column is not near-unique) */
    if (r.status == TEST_PASS)
        r = dom_preload_check("chunk", "pch_t",
                              "(count (select {from: pch_t by: {kk: k p: (substr s 0 9)} c: (count g)}))",
                              1, 140000, NULL, 2);
    /* the same key under a cut on its count (an enclosing where: > c over
     * each symbol on two rows): the two-pass grouping of the distinct
     * values, as test/rfl/group/derived_key_vocab_aggs.rfl's enclosing where */
    if (r.status == TEST_PASS)
        r = dom_preload_check("dk2", "pd2_t",
                              "(count ((fn [t] (select {from: (select {from: t by: (substr s 0 9)"
                              " l: (avg (strlen s)) c: (count s) mn: (min s) where: (!= s \"\")})"
                              " where: (> c 1)})) pd2_t))", 1, 140000, NULL, 2);
    if (r.status == TEST_PASS)
        r = dom_preload_query("ilike", "pil_t",
                              "(count (select {from: pil_t where: (ilike s \"*-7*\")}))", 1, 70000);
    /* if over the whole column: a SYM result, a text result */
    if (r.status == TEST_PASS)
        r = dom_preload_query("ifsym", "pis_t",
                              "(count (distinct (at (select {from: pis_t r: (if (> g 5) s 'zz)}) 'r)))", 1, 70000);
    if (r.status == TEST_PASS)
        r = dom_preload_query("iftxt", "pit_t",
                              "(count (distinct (at (select {from: pit_t r: (if (== k 0) s \"\")}) 'r)))", 1, 70000);
    /* the text if as a key only the grouping reads: the column's codes,
     * the texts of its few thousand groups read at the answer, not the
     * whole */
    if (r.status == TEST_PASS)
        r = dom_preload_query("ifcode", "pic_t",
                              "(count (select {from: pic_t by: {kk: k src: (if (== k 0) s \"\")} c: (count g)}))",
                              0, 70000);
    /* a grouped min over the cold column: read whole, or with the read
     * refused the entries the rows name ranked in position order; the
     * answer is the strings' own either way */
    if (r.status == TEST_PASS)
        r = dom_preload_check("rank", "prk_t", "(set R (xasc (select {from: prk_t by: k mn: (min s)}) 'k))", 1, 70000,
                              "(all (== (as 'STR (at R 'mn)) (at (xasc (select {from: (table [k s] (list (at prk_t 'k)"
                              " (as 'STR (at prk_t 's)))) by: k mn: (min s)}) 'k) 'mn)))", 1);
    if (r.status == TEST_PASS) {
        setenv("RAY_SYM_PRELOAD", "0", 1);
        r = dom_preload_check("rank0", "pr0_t", "(set R (xasc (select {from: pr0_t by: k mx: (max s)}) 'k))", 0, 70000,
                              "(all (== (as 'STR (at R 'mx)) (at (xasc (select {from: (table [k s] (list (at pr0_t 'k)"
                              " (as 'STR (at pr0_t 's)))) by: k mx: (max s)}) 'k) 'mx)))", 1);
        setenv("RAY_SYM_PRELOAD", "1", 1);
    }
    /* the dense-array grouping (the engine that otherwise takes these off):
     * a min reads the entries, a length aggregate only the index */
    if (r.status == TEST_PASS) {
        ray_agg_engine_v2 = false;
        r = dom_preload_check("damin", "pdm_t", "(set R (xasc (select {from: pdm_t by: k mn: (min s)}) 'k))", 1, 70000,
                              "(all (== (as 'STR (at R 'mn)) (at (xasc (select {from: (table [k s] (list (at pdm_t 'k)"
                              " (as 'STR (at pdm_t 's)))) by: k mn: (min s)}) 'k) 'mn)))", 1);
        if (r.status == TEST_PASS)
            r = dom_preload_query("dalen", "pdl_t",
                                  "(count (select {from: pdl_t by: k l: (avg (strlen s))}))", 0, 70000);
        ray_agg_engine_v2 = true;
    }
    unsetenv("RAY_SYM_PRELOAD");
    ray_sym_domain_test_hook(NULL);
    return r;
#else
    PASS();   /* residency is asked on Linux only */
#endif
}

/* ray_sym_domain_compress over a symfile with a torn tail: the bytes past
 * the counted records are ignored, the file is compressed and reads back
 * with exactly its counted entries. */
static test_result_t test_domain_compress_torn_tail(void) {
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_zctorn");
    dom_app_clean(p);
    char buf[64];
    ray_sym_domain_t* d = ray_sym_domain_open_or_create(p);
    TEST_ASSERT_NOT_NULL(d);
    for (int i = 0; i < 5000; i++) {
        int l = snprintf(buf, sizeof(buf), "compress-me-please-%d", i);
        TEST_ASSERT_TRUE(ray_sym_domain_intern(d, buf, (size_t)l) >= 0);
    }
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
    int64_t n0 = ray_sym_domain_count(d);
    ray_sym_domain_release(d);
    FILE* f = fopen(p, "ab");
    TEST_ASSERT_NOT_NULL(f);
    const uint8_t junk[] = { 5,0,0,0,'j','u','n','k','z', 9,0,0,0,'p' };
    TEST_ASSERT_EQ_I(fwrite(junk, 1, sizeof junk, f), sizeof junk);
    fclose(f);

    TEST_ASSERT_EQ_I(ray_sym_domain_compress(p), RAY_OK);
    uint8_t* img = NULL; long n = 0;
    TEST_ASSERT_TRUE(dom_file_bytes(p, &img, &n));
    TEST_ASSERT_TRUE(n >= 4 && !memcmp(img, "STRZ", 4));
    ray_sys_free(img);
    d = ray_sym_domain_open(p);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(d), n0);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "compress-me-please-4999", 23), 5000);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(d, "junkz", 5), -1);
    ray_sym_domain_release(d);
    dom_app_clean(p);
    PASS();
}

/* ray_sym_domain_compress with a cancel landing at any of its dispatches.
 * The coding of each window of records runs on the pool, and a cancelled
 * dispatch skips its tasks: their records are never coded.  The function
 * used to write the window anyway, from lengths of zero, and rename the
 * file over the domain, so the domain kept its count and lost its records.
 * It now answers RAY_ERR_CANCEL and leaves the plain file in place; or,
 * with no cancel, compresses it whole.  Both kinds of cancel.  On two
 * workers a window is four chunks of some 2 MiB, so the 600,000 strings
 * here take three windows, and a cancel lands on each of their dispatches.
 * Neither answer leaves the temporary file behind. */
#define ZC_N 600000
static uint32_t g_zc_total;   /* the pool the test found, threads with main; 0 for none */
static bool g_zc_saved;
#define ZC_PATH 1024      /* p and q hold ZC_PATH bytes, tp 2 * ZC_PATH */
static void dom_zc_paths(char* p, char* q, char* tp) {
    ray_test_pathf(__FILE__, __LINE__, p, ZC_PATH, "%s", ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_zccan"));
    ray_test_pathf(__FILE__, __LINE__, q, ZC_PATH, "%s", ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_zccan_run"));
    /* the temporary file ray_sym_domain_compress writes beside the domain */
    ray_test_pathf(__FILE__, __LINE__, tp, 2 * ZC_PATH, "%s.z.%llu.tmp", q, (unsigned long long)getpid());
}
/* What the test leaves when it fails early: its files, and the pool it
 * replaced, put back as it found it. */
static void domain_zc_teardown(void) {
    char p[ZC_PATH], q[ZC_PATH], tp[2 * ZC_PATH];
    dom_zc_paths(p, q, tp);
    dom_app_clean(p);
    dom_app_clean(q);
    unlink(tp);
    ray_pool_test_cancel_at(0, false);
    if (g_zc_saved) {
        ray_pool_destroy();
        if (g_zc_total) (void)ray_pool_init_total(g_zc_total);
        g_zc_saved = false;
    }
    domain_teardown();
}
static test_result_t test_domain_compress_cancel(void) {
    char p[ZC_PATH], q[ZC_PATH], tp[2 * ZC_PATH];
    dom_zc_paths(p, q, tp);
    dom_app_clean(p);
    ray_pool_t* found = ray_pool_live();
    g_zc_total = found ? ray_pool_total_workers(found) : 0;
    g_zc_saved = true;
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(2), RAY_OK);
    char buf[64];
    ray_sym_domain_t* d = ray_sym_domain_open_or_create(p);
    TEST_ASSERT_NOT_NULL(d);
    for (int i = 0; i < ZC_N; i++) {   /* some 21 MiB: three windows */
        int l = snprintf(buf, sizeof(buf), "compress-cancel-%06d-some-text", i);
        TEST_ASSERT_TRUE(ray_sym_domain_intern(d, buf, (size_t)l) >= 0);
    }
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d, true), RAY_OK);
    int64_t n0 = ray_sym_domain_count(d);
    ray_sym_domain_release(d);
    uint8_t* img = NULL; long n = 0;
    TEST_ASSERT_TRUE(dom_file_bytes(p, &img, &n));
    for (int mode = 0; mode < 2; mode++) {
        uint32_t last = 0;   /* the last dispatch a cancel stopped */
        for (uint32_t k = 1; k <= 8; k++) {
            dom_app_clean(q);
            FILE* f = fopen(q, "wb");
            TEST_ASSERT_NOT_NULL(f);
            TEST_ASSERT_EQ_I(fwrite(img, 1, (size_t)n, f), (size_t)n);
            fclose(f);
            ray_pool_test_cancel_at(k, mode == 1);
            ray_err_t e = ray_sym_domain_compress(q);
            ray_pool_test_cancel_at(0, false);
            ray_clear_interrupt();
            TEST_ASSERT_FMT(access(tp, F_OK) != 0, "mode %d, cancel at dispatch %u: the temporary file is left", mode, k);
            uint8_t* now = NULL; long nn = 0;
            TEST_ASSERT_TRUE(dom_file_bytes(q, &now, &nn));
            bool coded = nn >= 4 && !memcmp(now, "STRZ", 4);
            bool same = nn == n && !memcmp(now, img, (size_t)n);
            ray_sys_free(now);
            if (e != RAY_OK) {
                TEST_ASSERT_FMT(e == RAY_ERR_CANCEL, "mode %d, cancel at dispatch %u: error %d, not cancel", mode, k, (int)e);
                TEST_ASSERT_FMT(same, "mode %d, cancel at dispatch %u: the file changed", mode, k);
                last = k;
            } else {
                TEST_ASSERT_FMT(coded, "mode %d, cancel at dispatch %u: not compressed", mode, k);
            }
            d = ray_sym_domain_open(q);
            TEST_ASSERT_FMT(d != NULL, "mode %d, cancel at dispatch %u (answer %d, %s): the domain does not open",
                            mode, k, (int)e, coded ? "compressed" : same ? "unchanged" : "changed");
            TEST_ASSERT_EQ_I(ray_sym_domain_count(d), n0);
            for (int i = 0; i < ZC_N; i += 9973) {
                int l = snprintf(buf, sizeof(buf), "compress-cancel-%06d-some-text", i);
                TEST_ASSERT_FMT(ray_sym_domain_find(d, buf, (size_t)l) == i + 1,
                                "mode %d, cancel at dispatch %u: %s not found", mode, k, buf);
            }
            ray_sym_domain_release(d);
        }
        /* a cancel stopped a window past the first */
        TEST_ASSERT_FMT(last >= 2, "mode %d: a cancel stopped dispatch %u at most", mode, last);
    }
    ray_sys_free(img);
    PASS();
}

/* A file of n entries ("few-entry-<i>" at position i + 1), plain or
 * compressed (each record FSST-coded): the domain open on it. */
static ray_sym_domain_t* dom_few_file_n(const char* p, bool z, int n) {
    dom_app_clean(p);
    char buf[64];
    ray_sym_domain_t* d = ray_sym_domain_open_or_create(p);
    if (!d) return NULL;
    for (int i = 0; i < n; i++) {
        int l = snprintf(buf, sizeof(buf), "few-entry-%d", i);
        if (ray_sym_domain_intern(d, buf, (size_t)l) < 0) { ray_sym_domain_release(d); return NULL; }
    }
    if (ray_sym_domain_flush_append(d, true) != RAY_OK) { ray_sym_domain_release(d); return NULL; }
    ray_sym_domain_release(d);
    if (z && ray_sym_domain_compress(p) != RAY_OK) return NULL;
    return ray_sym_domain_open(p);
}
static ray_sym_domain_t* dom_few_file(const char* p, bool z) { return dom_few_file_n(p, z, 10000); }

/* Cells resolved one at a time count towards building the runtime-id LUT
 * from when it was last absent: once they build it and the vocabulary then
 * grows (the LUT dropped), the count starts over, and one more vector of
 * the cells builds nothing. */
static test_result_t test_domain_rt_asks_reset(void) {
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_asks");
    ray_sym_domain_t* d = dom_few_file_n(p, false, 6000);
    TEST_ASSERT_NOT_NULL(d);
    uint16_t cells[1000];
    int64_t got[1000];
    for (int k = 0; k < 1000; k++) cells[k] = (uint16_t)(1 + (k * 7) % 6000);
    int calls = 0;
    while (!ray_sym_domain_runtime_lut_built(d) && calls < 20) {
        TEST_ASSERT_TRUE(ray_sym_domain_runtime_ids(d, cells, RAY_SYM_W16, 1000, got, NULL));
        calls++;
    }
    TEST_ASSERT_TRUE(calls >= 2 && calls < 20);
    TEST_ASSERT_TRUE(ray_sym_domain_intern(d, "few-entry-new", 13) == 6001);
    TEST_ASSERT_TRUE(ray_sym_domain_runtime_lut_built(d) == NULL);
    TEST_ASSERT_TRUE(ray_sym_domain_runtime_ids(d, cells, RAY_SYM_W16, 1000, got, NULL));
    TEST_ASSERT_TRUE(ray_sym_domain_runtime_lut_built(d) == NULL);
    ray_sym_domain_release(d);
    dom_app_clean(p);
    PASS();
}

/* ray_sym_domain_runtime_id / _ids over a vocabulary past the small size,
 * plain and compressed: a cell's runtime id names its entry's string, the
 * null stays 0, a position past the vocabulary gives -1, and the cells of
 * a narrow vector get the ids one lookup each gives, before and after the
 * vocabulary's LUT is built. */
static test_result_t test_domain_runtime_ids_cells(void) {
    for (int z = 0; z < 2; z++) {
        const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_rtids");
        ray_sym_domain_t* d = dom_few_file(p, z);
        TEST_ASSERT_NOT_NULL(d);
        if (z) {
            uint8_t* img = NULL; long n = 0;
            TEST_ASSERT_TRUE(dom_file_bytes(p, &img, &n));
            TEST_ASSERT_TRUE(n >= 4 && !memcmp(img, "STRZ", 4));
            ray_sys_free(img);
        }
        char buf[64];
        const int64_t pos[6] = { 1, 60, 0, 6000, 600, 60 };
        int64_t one[6];
        for (int k = 0; k < 6; k++) {
            one[k] = ray_sym_domain_runtime_id(d, pos[k]);
            if (pos[k] == 0) { TEST_ASSERT_EQ_I(one[k], 0); continue; }
            ray_t* s = ray_sym_str(one[k]);
            TEST_ASSERT_NOT_NULL(s);
            int l = snprintf(buf, sizeof(buf), "few-entry-%lld", (long long)(pos[k] - 1));
            TEST_ASSERT_EQ_I((int64_t)ray_str_len(s), l);
            TEST_ASSERT_TRUE(memcmp(ray_str_ptr(s), buf, (size_t)l) == 0);
        }
        TEST_ASSERT_EQ_I(ray_sym_domain_runtime_id(d, 10001), -1);
        uint16_t cells[6];
        for (int k = 0; k < 6; k++) cells[k] = (uint16_t)pos[k];
        int64_t got[6];
        TEST_ASSERT_TRUE(ray_sym_domain_runtime_ids(d, cells, RAY_SYM_W16, 6, got, NULL));
        for (int k = 0; k < 6; k++) TEST_ASSERT_EQ_I(got[k], one[k]);
        /* the first cell out of range is named in the same pass */
        const uint16_t out_cells[4] = { 1, 10001, 0, 10002 };
        int64_t bad = 7;
        TEST_ASSERT_TRUE(ray_sym_domain_runtime_ids(d, out_cells, RAY_SYM_W16, 4, got, &bad));
        TEST_ASSERT_EQ_I(bad, 1);
        TEST_ASSERT_EQ_I(got[0], one[0]);
        TEST_ASSERT_EQ_I(got[1], -1);
        TEST_ASSERT_EQ_I(got[3], -1);
        TEST_ASSERT_TRUE(ray_sym_domain_runtime_ids(d, cells, RAY_SYM_W16, 6, got, &bad));
        TEST_ASSERT_EQ_I(bad, -1);
        const int64_t* lut = ray_sym_domain_runtime_lut(d);
        TEST_ASSERT_NOT_NULL(lut);
        for (int k = 0; k < 6; k++) TEST_ASSERT_EQ_I(lut[pos[k]], one[k]);
        TEST_ASSERT_TRUE(ray_sym_domain_runtime_ids(d, cells, RAY_SYM_W16, 6, got, NULL));
        for (int k = 0; k < 6; k++) TEST_ASSERT_EQ_I(got[k], one[k]);
        bad = 7;
        TEST_ASSERT_TRUE(ray_sym_domain_runtime_ids(d, out_cells, RAY_SYM_W16, 4, got, &bad));
        TEST_ASSERT_EQ_I(bad, 1);
        TEST_ASSERT_EQ_I(got[2], 0);
        TEST_ASSERT_EQ_I(got[3], -1);
        ray_sym_domain_release(d);
        dom_app_clean(p);
    }
    PASS();
}

/* ray_sym_domain_find_few / _find_one over a file without its reverse
 * index, plain and compressed: a present string, an absent one, "", and a
 * string whose shorter prefix is an entry in the same block of records are
 * found where ray_sym_domain_find finds them, by passes over the records
 * and, once the passes have read as much as building the index does,
 * through the index; more strings than one pass compares go through the
 * index. */
static test_result_t test_domain_find_few_passes(void) {
    for (int z = 0; z < 2; z++) {
        const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_findfew");
        ray_sym_domain_t* d = dom_few_file(p, z);
        TEST_ASSERT_NOT_NULL(d);
        /* few-entry-999 (position 1000) shares its block with entries as
         * long as few-entry-9990 (position 9991) */
        const char* s[5] = { "few-entry-9990", "few-entry-599", "few-entry-999x", "", "few-entry-59" };
        const int64_t want[5] = { 9991, 600, -1, 0, 60 };
        size_t l[5];
        for (int k = 0; k < 5; k++) l[k] = strlen(s[k]);
        int64_t got[RAY_SYM_FIND_FEW + 1];
        for (int round = 0; round < 40; round++) {
            TEST_ASSERT_TRUE(ray_sym_domain_find_few(d, 5, s, l, got));
            for (int k = 0; k < 5; k++) TEST_ASSERT_EQ_I(got[k], want[k]);
            TEST_ASSERT_EQ_I(ray_sym_domain_find_one(d, s[round % 5], l[round % 5]), want[round % 5]);
        }
        const char* m[RAY_SYM_FIND_FEW + 1];
        size_t ml[RAY_SYM_FIND_FEW + 1];
        for (int k = 0; k <= RAY_SYM_FIND_FEW; k++) { m[k] = s[k % 5]; ml[k] = l[k % 5]; }
        TEST_ASSERT_TRUE(ray_sym_domain_find_few(d, RAY_SYM_FIND_FEW + 1, m, ml, got));
        for (int k = 0; k <= RAY_SYM_FIND_FEW; k++) TEST_ASSERT_EQ_I(got[k], want[k % 5]);
        for (int k = 0; k < 5; k++) TEST_ASSERT_EQ_I(ray_sym_domain_find(d, s[k], l[k]), want[k]);
        ray_sym_domain_release(d);
        dom_app_clean(p);
    }
    PASS();
}

/* ray_sym_domain_create_import: on an 8-worker pool, 32 tasks intern the
 * same 100K strings in the same order at once (every miss is raced), then
 * each its own slice of 800K more, so shard tables and the mapped file both
 * grow past their first size.  A string gets one position whoever adds it,
 * "" is position 0, the count is the distinct strings plus one, and after
 * the durable flush the file reopens as an ordinary domain with every
 * string at its position.  Run twice: with no bound on the file (its 1 GiB
 * first mapping), and with a 1 MiB bound that falls short, so the file is
 * mapped again, 4 times larger, three times while the lookups and appends
 * run. */
#define IMP_SHARED 100000
#define IMP_OWN    800000
#define IMP_N      (IMP_SHARED + IMP_OWN)
#define IMP_TASKS  32
typedef struct { ray_sym_domain_t* dom; int64_t* pos; _Atomic(int) bad; } imp_ctx_t;
static int imp_str(int64_t i, char* buf) { return snprintf(buf, 32, "import-%lld-%c", (long long)i, (char)('a' + i % 26)); }
static void imp_range(imp_ctx_t* c, int64_t s, int64_t e) {
    enum { B = 512 };
    char bufs[B][32]; const char* strs[B]; size_t lens[B]; uint32_t hs[B]; int64_t out[B];
    for (int64_t i = s; i < e; i += B) {
        int64_t n = e - i < B ? e - i : B;
        for (int64_t j = 0; j < n; j++) {
            lens[j] = (size_t)imp_str(i + j, bufs[j]); strs[j] = bufs[j];
            hs[j] = (uint32_t)ray_hash_bytes(strs[j], lens[j]);
        }
        if (!ray_sym_domain_intern_batch(c->dom, n, strs, lens, hs, out)) { atomic_store(&c->bad, 1); return; }
        for (int64_t j = 0; j < n; j++) {
            int64_t prev = 0;
            if (!atomic_compare_exchange_strong((_Atomic(int64_t)*)&c->pos[i + j], &prev, out[j]) && prev != out[j])
                atomic_store(&c->bad, 1);
        }
    }
}
static void imp_task(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    imp_ctx_t* c = (imp_ctx_t*)raw;
    imp_range(c, 0, IMP_SHARED);
    int64_t per = IMP_OWN / IMP_TASKS;
    imp_range(c, IMP_SHARED + start * per, IMP_SHARED + (start + 1) * per);
}
/* The mappings of file `path` the process holds (Linux: /proc/self/maps;
 * -1 elsewhere). */
static int imp_file_maps(const char* path) {
#if defined(__linux__)
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return -1;
    char line[4352];
    size_t pl = strlen(path);
    int n = 0;
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == ' ')) line[--l] = 0;
        if (l >= pl && !strcmp(line + l - pl, path) && (l == pl || line[l - pl - 1] == ' ')) n++;
    }
    fclose(f);
    return n;
#else
    (void)path;
    return -1;
#endif
}
static test_result_t import_dict_run(int64_t bytes) {
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_imp");
    unlink(p);
    ray_pool_destroy();
    TEST_ASSERT_EQ_I(ray_pool_init_total(8), RAY_OK);
    ray_pool_t* pool = ray_pool_get();
    ray_sym_domain_t* dom = ray_sym_domain_create_import(p, bytes);
    if (!dom) { ray_pool_destroy(); SKIP("import dictionary unsupported here"); }
    TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), 1);
    TEST_ASSERT_EQ_I(ray_sym_domain_intern(dom, "", 0), 0);
    imp_ctx_t ctx = { dom, (int64_t*)ray_sys_alloc((size_t)IMP_N * sizeof(int64_t)), 0 };
    TEST_ASSERT_NOT_NULL(ctx.pos);
    memset(ctx.pos, 0, (size_t)IMP_N * sizeof(int64_t));
    if (pool && pool->n_workers > 0) ray_pool_dispatch_n(pool, imp_task, &ctx, IMP_TASKS);
    else for (int t = 0; t < IMP_TASKS; t++) imp_task(&ctx, 0, t, t + 1);
    TEST_ASSERT_EQ_I(atomic_load(&ctx.bad), 0);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), IMP_N + 1);
    /* one more append and its single-string intern agree */
    int64_t z = ray_sym_domain_intern(dom, "late-one", 8);
    TEST_ASSERT_EQ_I(z, IMP_N + 1);
    TEST_ASSERT_EQ_I(ray_sym_domain_intern(dom, "late-one", 8), z);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(dom, true), RAY_OK);
    /* a file past its bound mapped again: the first mapping and the later
     * (none found: the maps name it by another path) */
    int maps = imp_file_maps(p);
    if (bytes > 0 && maps > 0) TEST_ASSERT_TRUE(maps >= 2);
    ray_sym_domain_release(dom);

    ray_sym_domain_t* re = ray_sym_domain_open(p);
    TEST_ASSERT_NOT_NULL(re);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(re), IMP_N + 2);
    int64_t bad = 0;
    char buf[32];
    for (int64_t i = 0; i < IMP_N; i += 997) {
        int l = imp_str(i, buf);
        ray_t* s = ray_sym_domain_str(re, ctx.pos[i]);
        if (!s || ray_str_len(s) != (size_t)l || memcmp(ray_str_ptr(s), buf, (size_t)l)) bad++;
        if (ray_sym_domain_find(re, buf, (size_t)l) != ctx.pos[i]) bad++;
    }
    TEST_ASSERT_EQ_I(bad, 0);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(re, "", 0), 0);
    TEST_ASSERT_EQ_I(ray_sym_domain_find(re, "late-one", 8), IMP_N + 1);
    ray_sym_domain_release(re);
    ray_sys_free(ctx.pos);
    ray_pool_destroy();
    unlink(p);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_imp.lk"));
    PASS();
}
static test_result_t test_domain_import_dict(void) {
    test_result_t r = import_dict_run(0);
    return r.status != TEST_PASS ? r : import_dict_run((int64_t)1 << 20);
}
/* An import holds one import dictionary a symbol column (.parquet.splayed's
 * per-column symbol files): none keeps a descriptor open, so a wide import
 * needs no more descriptors than its column writers.  16 dictionaries, each
 * interning and flushed durably, leave the process's open descriptors as
 * they were, and every file reopens with its strings. */
static int imp_open_fds(void) {
    /* the write-behind thread closes the descriptors earlier writers
     * handed it: waited for, so none of theirs is counted here */
    (void)ray_file_writeback_errors();
    int n = 0;
    for (int fd = 0; fd < 4096; fd++) if (fcntl(fd, F_GETFD) != -1) n++;
    return n;
}
static test_result_t test_domain_import_dict_fds(void) {
    enum { K = 16 };
    char path[K][256];
    ray_sym_domain_t* d[K];
    int fds = imp_open_fds();
    for (int k = 0; k < K; k++) {
        TEST_PATHF(path[k], "%s%d", ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_impfd"), k);
        unlink(path[k]);
        d[k] = ray_sym_domain_create_import(path[k], 4096);
        if (!d[k]) { for (int j = 0; j < k; j++) ray_sym_domain_release(d[j]); SKIP("import dictionary unsupported here"); }
    }
    TEST_ASSERT_EQ_I(imp_open_fds(), fds);
    char buf[32];
    for (int k = 0; k < K; k++) {
        int l = snprintf(buf, sizeof(buf), "column-%d", k);
        TEST_ASSERT_EQ_I(ray_sym_domain_intern(d[k], buf, (size_t)l), 1);
        TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(d[k], true), RAY_OK);
    }
    TEST_ASSERT_EQ_I(imp_open_fds(), fds);
    for (int k = 0; k < K; k++) ray_sym_domain_release(d[k]);
    for (int k = 0; k < K; k++) {
        ray_sym_domain_t* re = ray_sym_domain_open(path[k]);
        TEST_ASSERT_NOT_NULL(re);
        int l = snprintf(buf, sizeof(buf), "column-%d", k);
        TEST_ASSERT_EQ_I(ray_sym_domain_count(re), 2);
        TEST_ASSERT_EQ_I(ray_sym_domain_find(re, buf, (size_t)l), 1);
        ray_sym_domain_release(re);
        char side[300];
        unlink(path[k]);
        TEST_PATHF(side, "%s.lk", path[k]); unlink(side);
        TEST_PATHF(side, "%s.ix", path[k]); unlink(side);
        TEST_PATHF(side, "%s.ixh", path[k]); unlink(side);
    }
    PASS();
}
/* A wide import: 200 import dictionaries open at once, one a symbol column,
 * each mapping the address space its file's bound asks (4 KiB here, so the
 * 1 MiB least).  A terabyte each would pass the 128 TiB a process can map
 * after some 120 of them, and then their mappings and the heap's fail.  Every one interns and flushes, and every
 * file reopens with its string. */
static test_result_t test_domain_import_dict_many(void) {
    enum { K = 200 };
    char (*path)[256] = (char (*)[256])ray_sys_alloc((size_t)K * 256);
    ray_sym_domain_t** d = (ray_sym_domain_t**)ray_sys_alloc((size_t)K * sizeof(*d));
    TEST_ASSERT_TRUE(path && d);
    int made = 0, bad = 0;
    for (int k = 0; k < K; k++) {
        TEST_PATHF(path[k], "%s%d", ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_impmany"), k);
        unlink(path[k]);
        d[k] = ray_sym_domain_create_import(path[k], 4096);
        if (!d[k]) break;
        made++;
    }
    char buf[32];
    for (int k = 0; k < made; k++) {
        int l = snprintf(buf, sizeof(buf), "column-%d", k);
        if (ray_sym_domain_intern(d[k], buf, (size_t)l) != 1 ||
            ray_sym_domain_flush_append(d[k], true) != RAY_OK) bad++;
    }
    for (int k = 0; k < made; k++) ray_sym_domain_release(d[k]);
    for (int k = 0; k < made; k++) {
        ray_sym_domain_t* re = ray_sym_domain_open(path[k]);
        int l = snprintf(buf, sizeof(buf), "column-%d", k);
        if (!re || ray_sym_domain_count(re) != 2 || ray_sym_domain_find(re, buf, (size_t)l) != 1) bad++;
        if (re) ray_sym_domain_release(re);
        char side[300];
        unlink(path[k]);
        TEST_PATHF(side, "%s.lk", path[k]); unlink(side);
        TEST_PATHF(side, "%s.ix", path[k]); unlink(side);
        TEST_PATHF(side, "%s.ixh", path[k]); unlink(side);
    }
    ray_sys_free(path);
    ray_sys_free(d);
    if (made == 0) SKIP("import dictionary unsupported here");
    TEST_ASSERT_EQ_I(made, K);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
}
/* The import dictionary maps the bytes its caller bounds once: the file
 * grows ahead of its tail inside that mapping, and a second mapping (4
 * times the first) is made only when the records themselves pass it.  With
 * the bound of an import that wrote 1,397,136 bytes of records under a
 * 1,573,692-byte bound, the growth slack past the bound once mapped the
 * file again at 6,294,768 bytes.  Here the records fill the file to that
 * size: one mapping of the bound; then records past the bound: the second,
 * and every string reads back after a reopen. */
#define IMPB_BOUND 1573692
#define IMPB_N     21830    /* 64-byte records: 12 + 4 ("") + 21830 * 64 = 1397136 */
#define IMPB_MORE  3000     /* then 192,000 bytes more: past the bound */
static int imp_bound_str(int64_t i, char* buf) {
    return snprintf(buf, 64, "bound-%054lld", (long long)i);   /* 60 bytes */
}
static bool imp_bound_intern(ray_sym_domain_t* dom, int64_t lo, int64_t hi) {
    enum { B = 512 };
    char bufs[B][64]; const char* strs[B]; size_t lens[B]; uint64_t hs[B]; int64_t out[B];
    for (int64_t i = lo; i < hi; i += B) {
        int64_t n = hi - i < B ? hi - i : B;
        for (int64_t j = 0; j < n; j++) {
            lens[j] = (size_t)imp_bound_str(i + j, bufs[j]); strs[j] = bufs[j];
            hs[j] = ray_hash_bytes(strs[j], lens[j]);
        }
        if (!ray_sym_domain_intern_batch64(dom, n, strs, lens, hs, out)) return false;
        for (int64_t j = 0; j < n; j++) if (out[j] != i + j + 1) return false;
    }
    return true;
}
static test_result_t test_domain_import_dict_bound_map(void) {
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_impb");
    unlink(p);
    ray_sym_domain_t* dom = ray_sym_domain_create_import(p, IMPB_BOUND);
    if (!dom) SKIP("import dictionary unsupported here");
    ray_symimp_stats_t st;
    TEST_ASSERT_TRUE(ray_sym_domain_import_stats(dom, &st));
    TEST_ASSERT_EQ_I(st.map_bytes, IMPB_BOUND);
    TEST_ASSERT_TRUE(imp_bound_intern(dom, 0, IMPB_N));
    TEST_ASSERT_TRUE(ray_sym_domain_import_stats(dom, &st));
    TEST_ASSERT_EQ_I(st.count, IMPB_N + 1);
    TEST_ASSERT_EQ_I(st.rec_bytes, 1397136);
    TEST_ASSERT_EQ_I(st.map_bytes, IMPB_BOUND);   /* no second mapping */
    TEST_ASSERT_TRUE(imp_bound_intern(dom, IMPB_N, IMPB_N + IMPB_MORE));
    TEST_ASSERT_TRUE(ray_sym_domain_import_stats(dom, &st));
    TEST_ASSERT_EQ_I(st.rec_bytes, 1397136 + (int64_t)IMPB_MORE * 64);
    TEST_ASSERT_EQ_I(st.map_bytes, (int64_t)IMPB_BOUND * 5);   /* past it: one more, 4x */
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(dom, true), RAY_OK);
    ray_sym_domain_release(dom);
    ray_sym_domain_t* re = ray_sym_domain_open(p);
    TEST_ASSERT_NOT_NULL(re);
    TEST_ASSERT_EQ_I(ray_sym_domain_count(re), IMPB_N + IMPB_MORE + 1);
    char buf[64];
    for (int64_t i = 0; i < IMPB_N + IMPB_MORE; i += 997) {
        int l = imp_bound_str(i, buf);
        TEST_ASSERT_EQ_I(ray_sym_domain_find(re, buf, (size_t)l), i + 1);
    }
    ray_sym_domain_release(re);
    char side[300];
    unlink(p);
    TEST_PATHF(side, "%s.lk", p); unlink(side);
    TEST_PATHF(side, "%s.ix", p); unlink(side);
    TEST_PATHF(side, "%s.ixh", p); unlink(side);
    PASS();
}
/* The import dictionary frees a shard table it replaced once no lookup can
 * hold it.  Serially, 300K strings leave every one of the 1024 shard tables
 * at its first size, and 900K at twice that (a shard's share of 900K stays
 * under the next growth); between the two, committed memory grows by the
 * new tables less the old ones, not by the new tables whole.  A table is
 * cap 8-byte slots plus a header, counted in 4 KiB units as ray_sys_get_stat
 * counts every allocation whatever the page size. */
static int64_t imp_tab_bytes(int64_t cap) {
    return (cap * 8 + 64 + 4095) / 4096 * 4096;
}
static bool imp_intern_serial(ray_sym_domain_t* dom, int64_t lo, int64_t hi) {
    imp_ctx_t c = { dom, NULL, 0 };
    enum { B = 512 };
    char bufs[B][32]; const char* strs[B]; size_t lens[B]; uint32_t hs[B]; int64_t out[B];
    for (int64_t i = lo; i < hi; i += B) {
        int64_t n = hi - i < B ? hi - i : B;
        for (int64_t j = 0; j < n; j++) {
            lens[j] = (size_t)imp_str(i + j, bufs[j]); strs[j] = bufs[j];
            hs[j] = (uint32_t)ray_hash_bytes(strs[j], lens[j]);
        }
        if (!ray_sym_domain_intern_batch(c.dom, n, strs, lens, hs, out)) return false;
    }
    return true;
}
static test_result_t test_domain_import_dict_reclaim(void) {
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_impr");
    unlink(p);
    ray_sym_domain_t* dom = ray_sym_domain_create_import(p, 0);
    if (!dom) SKIP("import dictionary unsupported here");
    TEST_ASSERT_TRUE(imp_intern_serial(dom, 0, 300000));
    /* one more new string: the last batch's replaced tables are freed by
     * the next batch that adds */
    TEST_ASSERT_TRUE(ray_sym_domain_intern(dom, "flush-a", 7) > 0);
    int64_t a = 0, b = 0;
    ray_sys_get_stat(&a, NULL);
    TEST_ASSERT_TRUE(imp_intern_serial(dom, 300000, 900000));
    TEST_ASSERT_TRUE(ray_sym_domain_intern(dom, "flush-b", 7) > 0);
    ray_sys_get_stat(&b, NULL);
    int64_t grew = b - a, small = imp_tab_bytes(1024), big = imp_tab_bytes(2048);
    TEST_ASSERT_TRUE(grew >= 1024 * (big - small) - (1 << 20));   /* every shard grew */
    TEST_ASSERT_TRUE(grew < 1024 * (big - small / 2));            /* and gave its old table back */
    TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), 900003);
    ray_sym_domain_release(dom);
    unlink(p);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_impr.lk"));
    PASS();
}
/* The import dictionary takes the shard from the 64-bit hash's top bits and
 * keeps its low 32 as the slot tag.  Crafted hashes (the dictionary trusts
 * the caller's): 1024 strings whose hashes share the low 32 bits but not
 * the top 10 land in 1024 shards, and are added and found again without a
 * single tag matching another string; 64 strings sharing one whole hash all
 * get positions of their own and are found by their bytes.  Every position
 * survives a re-intern, and the 32-bit entry point, which hashes again,
 * finds strings the 64-bit one added under their real hashes.  The counts
 * are kept for a dictionary made under the converters' trace (RAY_CSV_TRACE
 * at create, set here for it); one made without it keeps none, its
 * positions the same. */
static void imp_trace_env(bool on) {
#if defined(_WIN32)
    _putenv_s("RAY_CSV_TRACE", on ? "1" : "");
#else
    if (on) setenv("RAY_CSV_TRACE", "1", 1); else unsetenv("RAY_CSV_TRACE");
#endif
}
#define IMP_SPREAD 1024
#define IMP_SAME   64
static test_result_t test_domain_import_dict_tags(void) {
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_impt");
    unlink(p);
    imp_trace_env(true);
    ray_sym_domain_t* dom = ray_sym_domain_create_import(p, 0);
    imp_trace_env(false);
    if (!dom) SKIP("import dictionary unsupported here");
    enum { N = IMP_SPREAD + IMP_SAME };
    static char bufs[N][32];
    const char* strs[N]; size_t lens[N]; uint64_t hs[N]; int64_t pos[N], again[N];
    for (int i = 0; i < N; i++) {
        lens[i] = (size_t)snprintf(bufs[i], sizeof(bufs[i]), "tag-%d", i); strs[i] = bufs[i];
        hs[i] = i < IMP_SPREAD ? ((uint64_t)i << 54) | UINT64_C(0x5a5a5a5a)
                               : UINT64_C(0x0123456789abcdef);
    }
    ray_symimp_stats_t st;
    ray_sym_domain_import_stats(dom, &st);   /* from zero */
    TEST_ASSERT_TRUE(ray_sym_domain_intern_batch64(dom, IMP_SPREAD, strs, lens, hs, pos));
    TEST_ASSERT_TRUE(ray_sym_domain_intern_batch64(dom, IMP_SPREAD, strs, lens, hs, again));
    TEST_ASSERT_TRUE(ray_sym_domain_import_stats(dom, &st));
    TEST_ASSERT_EQ_I(st.added, IMP_SPREAD);
    TEST_ASSERT_EQ_I(st.hits, IMP_SPREAD);
    TEST_ASSERT_EQ_I(st.false_tags, 0);
    /* one at a time, so each is looked up in the shard the others fill */
    for (int i = IMP_SPREAD; i < N; i++)
        TEST_ASSERT_TRUE(ray_sym_domain_intern_batch64(dom, 1, strs + i, lens + i, hs + i, pos + i));
    for (int i = IMP_SPREAD; i < N; i++)
        TEST_ASSERT_TRUE(ray_sym_domain_intern_batch64(dom, 1, strs + i, lens + i, hs + i, again + i));
    TEST_ASSERT_TRUE(ray_sym_domain_import_stats(dom, &st));
    TEST_ASSERT_EQ_I(st.added, IMP_SAME);
    TEST_ASSERT_TRUE(st.false_tags > 0);
    for (int i = 0; i < N; i++) {
        TEST_ASSERT_EQ_I(pos[i], i + 1);   /* "" is position 0 */
        TEST_ASSERT_EQ_I(again[i], pos[i]);
    }
    TEST_ASSERT_EQ_I(ray_sym_domain_count(dom), N + 1);
    /* real hashes: added through the 64-bit entry, found through the 32-bit */
    const char* real = "a real hash";
    size_t rl = strlen(real);
    uint64_t rh = ray_hash_bytes(real, rl);
    uint32_t rh32 = (uint32_t)rh;
    int64_t r64 = -1, r32 = -2;
    TEST_ASSERT_TRUE(ray_sym_domain_intern_batch64(dom, 1, &real, &rl, &rh, &r64));
    TEST_ASSERT_TRUE(ray_sym_domain_intern_batch(dom, 1, &real, &rl, &rh32, &r32));
    TEST_ASSERT_EQ_I(r64, N + 1);
    TEST_ASSERT_EQ_I(r32, r64);
    TEST_ASSERT_EQ_I(ray_sym_domain_intern(dom, real, rl), r64);
    ray_sym_domain_release(dom);
    unlink(p);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_impt.lk"));
    /* made without the trace: the same positions, no counts */
    dom = ray_sym_domain_create_import(p, 0);
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT_TRUE(ray_sym_domain_intern_batch64(dom, IMP_SPREAD, strs, lens, hs, again));
    for (int i = IMP_SPREAD; i < N; i++)
        TEST_ASSERT_TRUE(ray_sym_domain_intern_batch64(dom, 1, strs + i, lens + i, hs + i, again + i));
    TEST_ASSERT_TRUE(ray_sym_domain_intern_batch64(dom, N, strs, lens, hs, again));
    for (int i = 0; i < N; i++) TEST_ASSERT_EQ_I(again[i], pos[i]);
    TEST_ASSERT_TRUE(ray_sym_domain_import_stats(dom, &st));
    TEST_ASSERT_EQ_I(st.strings + st.probes + st.hits + st.added + st.slots + st.false_tags + st.grows, 0);
    TEST_ASSERT_EQ_I(st.count, N + 1);
    ray_sym_domain_release(dom);
    unlink(p);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_impt.lk"));
    PASS();
}
/* The first reservation (ray_symimp_reserve: the grouped import's records)
 * ends the dictionary's interning: from it on a lookup is refused and no
 * string is added, and the shard tables go back at once unless a lookup is
 * in flight (which keeps them to the end).  Serially: the tables go, the
 * counts and the index bytes read none, the reserved positions follow the
 * interned ones, and a lookup is refused.  Then rounds of lookup threads
 * against a reservation the main thread makes once every thread has got a
 * batch through: 64K strings already there, found batch after batch (eight
 * chunks, between which a thread holds no table), on one thread and on
 * four; and on two, the same with one new string a chunk (a lookup of the
 * chunk then adds it under the lock).  Every batch gets every position
 * right or is refused; none reads a table freed under it (a reservation
 * that frees regardless of a lookup in flight, or a lookup that reads the
 * reservation before it registers, faults here) and none adds a string past
 * the reservation (as an add that does not check it under the lock does). */
#define IMPR_N     65536
#define IMPR_EVERY 8192   /* the new strings' spacing: one a chunk (SI_BATCH) */
typedef struct {
    ray_symimp_t* imp;
    const char* const* strs; const size_t* lens; const uint64_t* hs; const int64_t* want;
    int fresh;                  /* 0: the known strings; else this thread's tag for its new ones */
    char (*buf)[32]; const char** fs; size_t* fl; uint64_t* fh;   /* fresh: the batch */
    int64_t* out;
    _Atomic(int64_t) found;     /* batches got through */
    _Atomic(int) done, bad;
} impr_ctx_t;
static void impr_lookups(void* raw) {
    impr_ctx_t* c = (impr_ctx_t*)raw;
    const char* const* s = c->strs; const size_t* l = c->lens; const uint64_t* h = c->hs;
    if (c->fresh) {
        memcpy(c->fs, c->strs, (size_t)IMPR_N * sizeof(char*));
        memcpy(c->fl, c->lens, (size_t)IMPR_N * sizeof(size_t));
        memcpy(c->fh, c->hs, (size_t)IMPR_N * sizeof(uint64_t));
        s = c->fs; l = c->fl; h = c->fh;
    }
    for (int64_t k = 0;; k++) {
        for (int64_t i = 0; c->fresh && i < IMPR_N; i += IMPR_EVERY) {
            char* b = c->buf[i / IMPR_EVERY];
            c->fl[i] = (size_t)snprintf(b, 32, "fresh-%d-%lld", c->fresh, (long long)(k * IMPR_N + i));
            c->fs[i] = b;
            c->fh[i] = ray_hash_bytes(b, c->fl[i]);
        }
        if (!ray_symimp_intern_batch(c->imp, IMPR_N, s, l, h, c->out)) break;
        for (int64_t i = 0; i < IMPR_N; i++) {
            bool ok = c->out[i] == c->want[i];
            if (c->fresh && i % IMPR_EVERY == 0) {
                uint32_t len = 0;
                const char* r = ray_symimp_get(c->imp, c->out[i], &len);
                ok = len == l[i] && !memcmp(r, s[i], len);
            }
            if (!ok) { atomic_store(&c->bad, 1); break; }
        }
        atomic_fetch_add(&c->found, 1);
    }
    atomic_store(&c->done, 1);
}
static test_result_t test_domain_import_dict_reserve(void) {
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_imps");
    char (*bufs)[32] = (char (*)[32])ray_sys_alloc((size_t)IMPR_N * 32);
    const char** strs = (const char**)ray_sys_alloc((size_t)IMPR_N * sizeof(char*));
    size_t* lens = (size_t*)ray_sys_alloc((size_t)IMPR_N * sizeof(size_t));
    uint64_t* hs = (uint64_t*)ray_sys_alloc((size_t)IMPR_N * sizeof(uint64_t));
    int64_t* want = (int64_t*)ray_sys_alloc((size_t)IMPR_N * sizeof(int64_t));
    int64_t* outs = (int64_t*)ray_sys_alloc((size_t)4 * IMPR_N * sizeof(int64_t));
    char (*fbuf)[32] = (char (*)[32])ray_sys_alloc((size_t)2 * (IMPR_N / IMPR_EVERY) * 32);
    const char** fs = (const char**)ray_sys_alloc((size_t)2 * IMPR_N * sizeof(char*));
    size_t* fl = (size_t*)ray_sys_alloc((size_t)2 * IMPR_N * sizeof(size_t));
    uint64_t* fh = (uint64_t*)ray_sys_alloc((size_t)2 * IMPR_N * sizeof(uint64_t));
    TEST_ASSERT_TRUE(bufs && strs && lens && hs && want && outs && fbuf && fs && fl && fh);
    for (int64_t i = 0; i < IMPR_N; i++) {
        lens[i] = (size_t)imp_str(i, bufs[i]); strs[i] = bufs[i];
        hs[i] = ray_hash_bytes(strs[i], lens[i]);
    }
    /* round 0 serial; 1-8 one thread finding, 9-12 four, 13-16 two adding too */
    int timeouts = 0, bad = 0;
    for (int round = 0; round <= 16; round++) {
        unlink(p);
        ray_sym_domain_t* dom = ray_sym_domain_create_import(p, 0);
        if (!dom) {
            ray_sys_free(bufs); ray_sys_free(strs); ray_sys_free(lens); ray_sys_free(hs); ray_sys_free(want);
            ray_sys_free(outs); ray_sys_free(fbuf); ray_sys_free(fs); ray_sys_free(fl); ray_sys_free(fh);
            SKIP("import dictionary unsupported here");
        }
        ray_symimp_t* imp = ray_sym_domain_import(dom);
        TEST_ASSERT_NOT_NULL(imp);
        TEST_ASSERT_TRUE(ray_symimp_intern_batch(imp, IMPR_N, strs, lens, hs, want));
        int64_t count = ray_symimp_count(imp), p0 = -1, o0 = -1, again = -1;
        TEST_ASSERT_EQ_I(count, IMPR_N + 1);   /* "" is position 0 */
        if (round == 0) {
            TEST_ASSERT_TRUE(ray_symimp_index_bytes(imp) > 0);
            TEST_ASSERT_TRUE(ray_symimp_reserve(imp, 2, 16, &p0, &o0));
            TEST_ASSERT_EQ_I(p0, count);
            TEST_ASSERT_EQ_I(ray_symimp_count(imp), count + 2);
            TEST_ASSERT_EQ_I(ray_symimp_index_bytes(imp), 0);
            ray_symimp_stats_t st;
            ray_symimp_stats(imp, &st);
            TEST_ASSERT_EQ_I(st.tab_bytes, 0);
            TEST_ASSERT_EQ_I(st.count, count + 2);
            TEST_ASSERT_FALSE(ray_symimp_intern_batch(imp, 1, strs, lens, hs, &again));
            ray_symimp_put(imp, p0, o0, "res0", 4); ray_symimp_put(imp, p0 + 1, o0 + 8, "res1", 4);
            TEST_ASSERT_TRUE(ray_symimp_reserve(imp, 1, 8, &p0, &o0));   /* a later one: nothing more to free */
            TEST_ASSERT_EQ_I(p0, count + 2);
            ray_symimp_put(imp, p0, o0, "res2", 4);
        } else {
            int nt = round <= 8 ? 1 : round <= 12 ? 4 : 2, fresh = round > 12;
            impr_ctx_t ctx[4];
            ray_thread_t th[4];
            int started = 0;
            for (int t = 0; t < nt; t++) {
                ctx[t] = (impr_ctx_t){ imp, strs, lens, hs, want, fresh ? t + 1 : 0,
                                       fbuf + t * (IMPR_N / IMPR_EVERY), fs + (int64_t)t * IMPR_N, fl + (int64_t)t * IMPR_N, fh + (int64_t)t * IMPR_N,
                                       outs + (int64_t)t * IMPR_N, 0, 0, 0 };
                if (ray_thread_create(&th[t], impr_lookups, &ctx[t]) == RAY_OK) started++;
                else break;
            }
            /* every thread through a batch (or out), within a bound */
            int64_t until = ray_profile_now_ns() + (int64_t)30 * 1000000000;
            for (int t = 0; t < started; t++)
                while (!atomic_load(&ctx[t].found) && !atomic_load(&ctx[t].done)) {
                    if (ray_profile_now_ns() > until) { timeouts++; break; }
                    RAY_CPU_RELAX();
                }
            bool reserved = ray_symimp_reserve(imp, 1, 8, &p0, &o0);
            for (int t = 0; t < started; t++) ray_thread_join(th[t]);
            TEST_ASSERT_EQ_I(started, nt);
            TEST_ASSERT_TRUE(reserved);
            for (int t = 0; t < nt; t++) {
                if (atomic_load(&ctx[t].bad) || !atomic_load(&ctx[t].found)) bad++;
            }
            /* nothing added past the reservation */
            if (ray_symimp_count(imp) != p0 + 1) {
                fprintf(stderr, "  reserve round %d: %lld strings, the reservation at %lld\n", round,
                        (long long)ray_symimp_count(imp), (long long)p0);
                bad++;
            }
            TEST_ASSERT_FALSE(ray_symimp_intern_batch(imp, 1, strs, lens, hs, &again));
            ray_symimp_put(imp, p0, o0, "res0", 4);
        }
        ray_sym_domain_release(dom);
        unlink(p);
        unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_imps.lk"));
    }
    ray_sys_free(bufs); ray_sys_free(strs); ray_sys_free(lens); ray_sys_free(hs); ray_sys_free(want);
    ray_sys_free(outs); ray_sys_free(fbuf); ray_sys_free(fs); ray_sys_free(fl); ray_sys_free(fh);
    TEST_ASSERT_EQ_I(timeouts, 0);
    TEST_ASSERT_EQ_I(bad, 0);
    PASS();
}
/* ray_symimp_write past the file's length: through pwrite (a store through
 * the mapping there would fault), the file grown to hold it; inside the
 * length, through the mapping.  Both read back from the file. */
static test_result_t test_domain_import_write_past_size(void) {
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_impw");
    unlink(p);
    ray_sym_domain_t* dom = ray_sym_domain_create_import(p, 0);
    if (!dom) SKIP("import dictionary unsupported here");
    ray_symimp_t* imp = ray_sym_domain_import(dom);
    TEST_ASSERT_NOT_NULL(imp);
    struct stat st;
    TEST_ASSERT_EQ_I(stat(p, &st), 0);
    int64_t in = (int64_t)st.st_size - 64, past = (int64_t)st.st_size + 4096;
    TEST_ASSERT_TRUE(in > 64);
    TEST_ASSERT_TRUE(ray_symimp_write(imp, in, "inside", 6));
    TEST_ASSERT_TRUE(ray_symimp_write(imp, past, "past-size", 9));
    TEST_ASSERT_EQ_I(stat(p, &st), 0);
    TEST_ASSERT_EQ_I((long)st.st_size, (long)(past + 9));
    char a[8] = {0}, b[16] = {0};
    int fd = open(p, O_RDONLY);
    TEST_ASSERT_TRUE(fd >= 0);
    ssize_t ra = pread(fd, a, 6, (off_t)in), rb = pread(fd, b, 9, (off_t)past);
    close(fd);
    TEST_ASSERT_EQ_I(ra, 6);
    TEST_ASSERT_EQ_I(rb, 9);
    TEST_ASSERT_STR_EQ(a, "inside");
    TEST_ASSERT_STR_EQ(b, "past-size");
    ray_sym_domain_release(dom);
    unlink(p);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_impw.lk"));
    PASS();
}
/* Skeptic probe (pqio round 4).  Rounds of the reservation against lookups
 * in flight (two threads finding the 64K strings batch after batch), as in
 * import_dict_reserve: how often the reservation kept the shard tables (a
 * lookup was in flight, so ray_symimp_index_bytes still reads them right
 * after it), and that a kept set goes back with the dictionary: the
 * committed memory (ray_heap_anon_committed, which every ray_sys_alloc
 * counts) the same after a round as before it.  The tables are 1024
 * mappings of 12 KB each: a kept set never freed shows as 12 MB. */
static test_result_t test_domain_sk4_reserve_kept_freed(void) {
    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_imk");
    char (*bufs)[32] = (char (*)[32])ray_sys_alloc((size_t)IMPR_N * 32);
    const char** strs = (const char**)ray_sys_alloc((size_t)IMPR_N * sizeof(char*));
    size_t* lens = (size_t*)ray_sys_alloc((size_t)IMPR_N * sizeof(size_t));
    uint64_t* hs = (uint64_t*)ray_sys_alloc((size_t)IMPR_N * sizeof(uint64_t));
    int64_t* want = (int64_t*)ray_sys_alloc((size_t)IMPR_N * sizeof(int64_t));
    int64_t* outs = (int64_t*)ray_sys_alloc((size_t)2 * IMPR_N * sizeof(int64_t));
    TEST_ASSERT_TRUE(bufs && strs && lens && hs && want && outs);
    for (int64_t i = 0; i < IMPR_N; i++) {
        lens[i] = (size_t)imp_str(i, bufs[i]); strs[i] = bufs[i];
        hs[i] = ray_hash_bytes(strs[i], lens[i]);
    }
    int kept = 0, freed = 0, leaks = 0, timeouts = 0, bad = 0, measured = 0;
    for (int round = 0; round < 17; round++) {
        unlink(p);
        int64_t c0 = ray_heap_anon_committed();
        ray_sym_domain_t* dom = ray_sym_domain_create_import(p, 0);
        if (!dom) {
            ray_sys_free(bufs); ray_sys_free(strs); ray_sys_free(lens); ray_sys_free(hs); ray_sys_free(want); ray_sys_free(outs);
            SKIP("import dictionary unsupported here");
        }
        ray_symimp_t* imp = ray_sym_domain_import(dom);
        TEST_ASSERT_NOT_NULL(imp);
        TEST_ASSERT_TRUE(ray_symimp_intern_batch(imp, IMPR_N, strs, lens, hs, want));
        impr_ctx_t ctx[2];
        ray_thread_t th[2];
        int started = 0;
        for (int t = 0; t < 2; t++) {
            ctx[t] = (impr_ctx_t){ imp, strs, lens, hs, want, 0, NULL, NULL, NULL, NULL, outs + (int64_t)t * IMPR_N, 0, 0, 0 };
            if (ray_thread_create(&th[t], impr_lookups, &ctx[t]) == RAY_OK) started++;
            else break;
        }
        int64_t until = ray_profile_now_ns() + (int64_t)30 * 1000000000;
        for (int t = 0; t < started; t++)
            while (!atomic_load(&ctx[t].found) && !atomic_load(&ctx[t].done)) {
                if (ray_profile_now_ns() > until) { timeouts++; break; }
                RAY_CPU_RELAX();
            }
        int64_t p0 = -1, o0 = -1;
        bool reserved = ray_symimp_reserve(imp, 1, 8, &p0, &o0);
        int64_t ib = ray_symimp_index_bytes(imp);
        for (int t = 0; t < started; t++) ray_thread_join(th[t]);
        TEST_ASSERT_EQ_I(started, 2);
        TEST_ASSERT_TRUE(reserved);
        for (int t = 0; t < 2; t++) if (atomic_load(&ctx[t].bad) || !atomic_load(&ctx[t].found)) bad++;
        if (ib > 0) kept++; else freed++;
        ray_symimp_put(imp, p0, o0, "res0", 4);
        ray_sym_domain_release(dom);
        unlink(p);
        unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_imk.lk"));
        int64_t c1 = ray_heap_anon_committed();
        if (round > 0) {   /* the first warms whatever stays */
            measured++;
            if (c1 - c0 >= ((int64_t)8 << 20)) {
                leaks++;
                fprintf(stderr, "  sk4 reserve round %d (%s): %lld bytes more committed after the dictionary went\n", round,
                        ib > 0 ? "kept" : "freed", (long long)(c1 - c0));
            }
        }
    }
    fprintf(stderr, "  sk4 reserve: tables kept (a lookup in flight) in %d rounds, freed at once in %d; %d of %d measured rounds leaked\n",
            kept, freed, leaks, measured);
    ray_sys_free(bufs); ray_sys_free(strs); ray_sys_free(lens); ray_sys_free(hs); ray_sys_free(want); ray_sys_free(outs);
    TEST_ASSERT_EQ_I(timeouts, 0);
    TEST_ASSERT_EQ_I(bad, 0);
    TEST_ASSERT_EQ_I(leaks, 0);
    PASS();
}
/* ---- the symfile's record index (<symfile>.ix) --------------------------- */

#define TMP_IX_PATH ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".ix")
#define IX_MAXN 16384

/* A test vocabulary: "" at 0, then strings of varying length, so the
 * checkpoints fall at irregular offsets; entries may be replaced. */
typedef struct {
    int64_t n;
    char    s[IX_MAXN][48];
    uint8_t l[IX_MAXN];
} ix_vocab_t;
static ix_vocab_t ix_va, ix_vb;

static void ix_gen(ix_vocab_t* v, const char* tag, int64_t n) {
    v->n = n;
    for (int64_t i = 0; i < n; i++) {
        int l = i == 0 ? 0 : snprintf(v->s[i], sizeof v->s[i], "%s_%lld_%.*s", tag,
                                       (long long)i, (int)(i % 11), "xxxxxxxxxxx");
        if (i == 0) v->s[i][0] = 0;
        v->l[i] = (uint8_t)l;
    }
}
static void ix_set(ix_vocab_t* v, int64_t i, const char* s) {
    size_t l = strlen(s);
    memcpy(v->s[i], s, l + 1);
    v->l[i] = (uint8_t)l;
}

/* The symfile bytes of a vocabulary (the format every writer leaves) and
 * the offset of each record. */
static size_t ix_strl(const ix_vocab_t* v, int64_t n, uint8_t* out, uint64_t* offs) {
    uint32_t magic = 0x4C525453U;
    memcpy(out, &magic, 4);
    memcpy(out + 4, &n, 8);
    size_t o = 12;
    for (int64_t i = 0; i < n; i++) {
        if (offs) offs[i] = o;
        uint32_t l = v->l[i];
        memcpy(out + o, &l, 4);
        memcpy(out + o + 4, v->s[i], l);
        o += 4 + l;
    }
    return o;
}

static bool ix_write(const char* path, const uint8_t* buf, size_t n) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(buf, 1, n, f) == n;
    return fclose(f) == 0 && ok;
}
static long ix_read(const char* path, uint8_t* buf, size_t cap) {
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    size_t n = fread(buf, 1, cap, f);
    fclose(f);
    return (long)n;
}
static bool ix_exists(const char* path) { struct stat st; return stat(path, &st) == 0; }

static uint8_t ix_sym[1 << 20], ix_sym2[1 << 20], ix_buf[1 << 16], ix_buf2[1 << 16];   /* ix_sym: up to IX_MAXN records of 48 bytes */
static uint64_t ix_offs[IX_MAXN];

static bool ix_write_vocab(const char* path, const ix_vocab_t* v, int64_t n) {
    size_t sz = ix_strl(v, n, ix_sym, ix_offs);
    return ix_write(path, ix_sym, sz);
}

/* An index (the format of domain.c: a 128-byte header, the blocks in
 * `cap` 64-byte blocks of an offset and 28 u16 lengths) of `count` entries of the image
 * `img` (record offsets `offs`) whose records end at `end`; claimed for the
 * file at `path` as it is now (its inode, modification and status-change
 * times), or for none (NULL).  Returns its size. */
#define IXH 128
#define IXS 28   /* entries in a block of 64 bytes */
static uint8_t ix_sym3[4 << 20];   /* a symfile of long strings */
static inline int64_t ix_nblk(int64_t count) { return (count + IXS - 1) / IXS; }
static inline int64_t ix_cap(int64_t count) { int64_t n = ix_nblk(count); return n + n / 4 + 64; }

static inline size_t ix_bytes(int64_t count) { return IXH + 64 * (size_t)ix_cap(count); }
/* A file's modification and status-change times in nanoseconds. */
/* Claim an index for a file's current identity, as one written for that
 * very file is. */
static void ix_stamp(uint8_t* ix, const char* path) {
    struct stat st;
    uint64_t ino = 0, stamp = 0;
    if (path && stat(path, &st) == 0) {
        ino = (uint64_t)st.st_ino;
        int64_t mt = ix_mtime_ns(&st);
        int64_t ct = ix_ctime_ns(&st);
        stamp = (uint64_t)mt ^ ((uint64_t)ct * UINT64_C(0x9E3779B97F4A7C15));
    }
    memcpy(ix + 32, &ino, 8);
    memcpy(ix + 40, &stamp, 8);
}
static size_t ix_make(uint8_t* out, const uint8_t* img, const uint64_t* offs, int64_t count,
                      uint64_t end, const char* path) {
    int64_t n = ix_nblk(count), cap = ix_cap(count);
    size_t bytes = ix_bytes(count);
    memset(out, 0, bytes);
    uint32_t w = 0x58525453U; memcpy(out, &w, 4);
    w = 5; memcpy(out + 4, &w, 4);
    w = IXS; memcpy(out + 8, &w, 4);
    memcpy(out + 16, &count, 8);
    memcpy(out + 24, &end, 8);
    uint64_t last = offs[IXS * (n - 1)];
    memcpy(out + 48, &last, 8);
    (void)img;
    uint64_t c64 = (uint64_t)cap; memcpy(out + 72, &c64, 8);
    for (int64_t k = 0; k < n; k++) memcpy(out + IXH + 64 * (size_t)k, &offs[IXS * k], 8);
    for (int64_t i = 0; i < count; i++) {
        uint64_t l = (i + 1 < count ? offs[i + 1] : end) - offs[i] - 4;
        uint16_t l16 = l < 65535 ? (uint16_t)l : 65535;
        memcpy(out + IXH + 64 * (size_t)(i / IXS) + 8 + 2 * (size_t)(i % IXS), &l16, 2);
    }
    ix_stamp(out, path);
    return bytes;
}
/* The checkpoint of block k, and the length byte of entry i, in an index of
 * `count` entries. */
static uint16_t* ix_len_at(uint8_t* ix, int64_t count, int64_t i) {
    (void)count;
    return (uint16_t*)(ix + IXH + 64 * (size_t)(i / IXS) + 8 + 2 * (size_t)(i % IXS));
}

/* Wait until the file system's clock is past `path`'s change time: a file
 * written now gets a later one.  Some kernels move timestamps only by the
 * scheduler tick, and a rewrite in the same tick keeps them (domain.h). */
static void ix_wait_fs_tick(const char* path) {
    struct stat st, pr;
    if (stat(path, &st) != 0) return;
    const char* probe = ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".tick");
    for (int i = 0; i < 5000; i++) {
        FILE* f = fopen(probe, "wb");
        if (f) { fputc('t', f); fclose(f); }
        if (stat(probe, &pr) == 0 &&
            ix_ctime_ns(&pr) > ix_ctime_ns(&st))
            break;
        struct timespec ts = { 0, 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    unlink(probe);
}

/* Every entry of `dom` is the vocabulary's: first through the raw snapshot
 * (the mapped prefix; lock-free, so it checks blocks itself), then the
 * atoms, then the reverse index (a pass over the whole vocabulary). */
static bool ix_check_all(ray_sym_domain_t* dom, const ix_vocab_t* v, int64_t n) {
    if (ray_sym_domain_count(dom) != n) return false;
    ray_sym_domain_raw_t raw;
    if (!ray_sym_domain_raw_pin(dom, &raw) || raw.count > n) return false;
    for (int64_t i = 0; i < raw.count; i++) {
        size_t l = v->l[i], rl = 0;
        const char* rp = ray_sym_domain_raw_str(&raw, i, &rl);
        if (!rp || rl != l || (l && memcmp(rp, v->s[i], l) != 0)) return false;
    }
    for (int64_t i = 0; i < n; i++) {
        size_t l = v->l[i];
        ray_t* s = ray_sym_domain_str(dom, i);
        if (!s || ray_str_len(s) != l || (l && memcmp(ray_str_ptr(s), v->s[i], l) != 0))
            return false;
    }
    for (int64_t i = 1; i < n; i += 97)
        if (ray_sym_domain_find(dom, v->s[i], v->l[i]) != i) return false;
    return true;
}

static ray_sym_domain_ix_info_t ix_info(ray_sym_domain_t* dom) {
    ray_sym_domain_ix_info_t in;
    memset(&in, 0, sizeof in);
    (void)ray_sym_domain_ix_info(dom, &in);
    return in;
}

static void ix_unlink_all(void) {
    unlink(TMP_DOM_SYM_PATH);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    unlink(TMP_IX_PATH);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".ixh"));
}

/* Open, check every entry, report what the index did, release. */
static bool ix_open_check(const ix_vocab_t* v, int64_t n, ray_sym_domain_ix_info_t* out) {
    ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    if (!dom) return false;
    bool ok = ix_check_all(dom, v, n);
    *out = ix_info(dom);
    ray_sym_domain_release(dom);
    return ok;
}

/* The length of every entry, through the raw snapshot and the domain. */
static bool ix_check_lens(ray_sym_domain_t* dom, const ix_vocab_t* v, int64_t n) {
    ray_sym_domain_raw_t raw;
    if (!ray_sym_domain_raw_pin(dom, &raw)) return false;
    for (int64_t i = 0; i < n; i++) {
        if (i < raw.count && ray_sym_domain_raw_len(&raw, i) != v->l[i]) return false;
        if (ray_sym_domain_strlen(dom, i) != v->l[i]) return false;
    }
    return true;
}

/* An old symfile (no index) opens with one walk and leaves an index; the
 * next open takes the table from it — the lengths mapped from it — and
 * does not rewrite it. */
static test_result_t test_domain_index_build_and_use(void) {
    ix_unlink_all();
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    enum { N = 1000 };
    ix_gen(&ix_va, "ix", N);
    TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, N), "write symfile");
    ray_sym_domain_ix_info_t in;
    TEST_ASSERT(ix_open_check(&ix_va, N, &in), "old symfile resolves");
    TEST_ASSERT_FALSE(in.from_index);
    long n1 = ix_read(TMP_IX_PATH, ix_buf, sizeof ix_buf);
    TEST_ASSERT_EQ_I(n1, (long)ix_bytes(N));
    /* what the writer wrote is what the format says, for this very file */
    size_t ib = ix_make(ix_buf2, ix_sym, ix_offs, N, ix_strl(&ix_va, N, ix_sym, ix_offs),
                        TMP_DOM_SYM_PATH);
    TEST_ASSERT_EQ_U(ib, (size_t)n1);
    TEST_ASSERT_MEM_EQ(ib, ix_buf, ix_buf2);
    TEST_ASSERT(ix_open_check(&ix_va, N, &in), "indexed open resolves");
    TEST_ASSERT_TRUE(in.from_index);
    TEST_ASSERT_TRUE(in.lens_mapped);
    TEST_ASSERT_EQ_I(in.covered, N);
    ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT(ix_check_lens(dom, &ix_va, N), "lengths from the index");
    ray_sym_domain_release(dom);
    TEST_ASSERT_EQ_I(ix_read(TMP_IX_PATH, ix_buf2, sizeof ix_buf2), n1);
    TEST_ASSERT_MEM_EQ((size_t)n1, ix_buf2, ix_buf);   /* used, not rewritten */
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* Strings of 255 bytes and longer, before the entries read in their block:
 * their length is in the index (two bytes) and no record is read for it, and
 * those of 65535 bytes and longer (the escape) take it from the record; every
 * entry and every length is the file's. */
static test_result_t test_domain_index_long_strings(void) {
    ix_unlink_all();
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    enum { N = 200 };
    static const int64_t lens[] = { 254, 255, 256, 300, 1000, 4095, 65534, 65535, 70000 };
    /* the records by hand: the vocabulary type holds short strings only */
    uint64_t offs[N];
    int64_t want[N];
    size_t o = 12;
    for (int64_t i = 0; i < N; i++) {
        int64_t l = i == 0 ? 0 : (i % IXS >= 3 && i % IXS < 10) ? lens[(i / IXS + i) % 9] : i % 23;
        want[i] = l;
        offs[i] = o;
        uint32_t l32 = (uint32_t)l;
        memcpy(ix_sym3 + o, &l32, 4);
        for (int64_t c = 0; c < l; c++) ix_sym3[o + 4 + c] = (uint8_t)('a' + (i + c) % 26);
        o += 4 + (size_t)l;
    }
    uint32_t magic = 0x4C525453U;
    int64_t cnt = N;
    memcpy(ix_sym3, &magic, 4);
    memcpy(ix_sym3 + 4, &cnt, 8);
    TEST_ASSERT(ix_write(TMP_DOM_SYM_PATH, ix_sym3, o), "symfile");
    for (int pass = 0; pass < 2; pass++) {   /* walked, then from the index */
        ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
        TEST_ASSERT_NOT_NULL(dom);
        TEST_ASSERT_EQ_I(ix_info(dom).from_index, pass == 1);
        ray_sym_domain_raw_t raw;
        TEST_ASSERT(ray_sym_domain_raw_pin(dom, &raw), "pin");
        for (int64_t i = N - 1; i >= 0; i--) {   /* the later entries of a block first */
            size_t rl = 0;
            const char* rp = ray_sym_domain_raw_str(&raw, i, &rl);
            if (!rp || (int64_t)rl != want[i] || memcmp(rp, ix_sym3 + offs[i] + 4, rl) != 0)
                FAILF("pass %d entry %lld", pass, (long long)i);
            if (ray_sym_domain_raw_len(&raw, i) != want[i] || ray_sym_domain_strlen(dom, i) != want[i])
                FAILF("pass %d length of %lld", pass, (long long)i);
        }
        ray_sym_domain_release(dom);
    }
    long nb = ix_read(TMP_IX_PATH, ix_buf, sizeof ix_buf);
    TEST_ASSERT_EQ_I(nb, (long)ix_bytes(N));
    for (int64_t i = 0; i < N; i++)
        if (*ix_len_at(ix_buf, N, i) != (want[i] < 65535 ? want[i] : 65535)) FAILF("length %lld", (long long)i);
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* The index is taken for the very file it was written for only: the same
 * bytes written again (a new modification and status-change time), a chmod
 * (the status-change time alone), another vocabulary of the same shape —
 * each opens by one walk, every entry the file's, and the index is written
 * again for it, so the open after takes it. */
static test_result_t test_domain_index_identity(void) {
    ix_unlink_all();
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    enum { N = 900 };
    ix_gen(&ix_va, "id", N);
    TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, N), "write symfile");
    ray_sym_domain_ix_info_t in;
    TEST_ASSERT(ix_open_check(&ix_va, N, &in), "first open");
    TEST_ASSERT(ix_open_check(&ix_va, N, &in), "indexed open");
    TEST_ASSERT_TRUE(in.from_index);
    ix_vb = ix_va;
    for (int64_t i = 400; i < 420; i++) ix_vb.s[i][0] = 'J';
    for (int v = 0; v < 3; v++) {
        ix_wait_fs_tick(TMP_IX_PATH);
        const ix_vocab_t* now = v == 2 ? &ix_vb : &ix_va;
        if (v == 0) TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, N), "the same bytes again");
        if (v == 1) TEST_ASSERT_EQ_I(chmod(TMP_DOM_SYM_PATH, 0640), 0);
        if (v == 2) TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_vb, N), "same-shape vocabulary");
        if (!ix_open_check(now, N, &in)) FAILF("case %d: does not resolve", v);
        if (in.from_index) FAILF("case %d: the index was taken", v);
        if (!ix_open_check(now, N, &in) || !in.from_index) FAILF("case %d: not rewritten", v);
    }
    TEST_ASSERT_EQ_I(chmod(TMP_DOM_SYM_PATH, 0644), 0);
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* An index that fails a check made at open is not used: the records are
 * walked and the index written again for the file.  One per check. */
static test_result_t test_domain_index_rejects_bad(void) {
    ix_unlink_all();
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    enum { N = 777, CASES = 13 };
    ix_gen(&ix_va, "rj", N);
    size_t sz = ix_strl(&ix_va, N, ix_sym, ix_offs);
    static uint8_t good[1 << 14];
    for (int v = 0; v < CASES; v++) {
        TEST_ASSERT(ix_write(TMP_DOM_SYM_PATH, ix_sym, sz), "write symfile");
        size_t gb = ix_make(good, ix_sym, ix_offs, N, sz, TMP_DOM_SYM_PATH);
        size_t len = gb;
        memcpy(ix_buf, good, gb);
        uint64_t u;
        int64_t c;
        switch (v) {
        case 0: case 2: case 3: case 4: continue;                                    /* (no checksums) */
        case 1: ix_buf[4] = 3; break;                                /* earlier format */
        case 5: len = gb - 5; break;                                                 /* lengths cut short */
        case 6: c = N - 1; memcpy(ix_buf + 16, &c, 8); break;        /* count */
        case 7: u = sz - 1; memcpy(ix_buf + 24, &u, 8); break;      /* end */
        case 8: ix_buf[32] ^= 1; break;                             /* inode */
        case 9: ix_buf[40] ^= 1; break;                             /* times */
        case 10: memset(ix_buf + 32, 0, 16); break;                  /* claimed for none */
        case 11: u = 3; memcpy(ix_buf + 72, &u, 8); break;           /* fewer slots than blocks */
        case 12: len = 40; break;                                                    /* the header cut short */
        }
        TEST_ASSERT(ix_write(TMP_IX_PATH, ix_buf, len), "write bad index");
        ray_sym_domain_ix_info_t in;
        if (!ix_open_check(&ix_va, N, &in)) FAILF("case %d: does not resolve", v);
        if (in.from_index) FAILF("case %d: the index was used", v);
        if (ix_read(TMP_IX_PATH, ix_buf2, sizeof ix_buf2) != (long)gb ||
            memcmp(ix_buf2, good, gb) != 0)
            FAILF("case %d: not written again", v);
    }
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* A symfile of IXL_N records in `img` — a quarter of them 254 to 70000 bytes
 * (those of 65535 and longer the escape), one a multi-byte UTF-8 string —
 * with their lengths in `want` and offsets in `offs`; returns its size. */
enum { IXL_N = 200 };
static size_t ix_long_image(uint8_t* img, uint64_t* offs, int64_t* want) {
    static const int64_t lens[] = { 254, 255, 256, 300, 1000, 4095, 65534, 65535, 70000 };
    size_t o = 12;
    for (int64_t i = 0; i < IXL_N; i++) {
        int64_t l = i == 0 ? 0 : (i % 8 >= 2 && i % 8 < 4) ? lens[(i / 8) % 9] : i % 23;
        want[i] = l;
        offs[i] = o;
        uint32_t l32 = (uint32_t)l;
        memcpy(img + o, &l32, 4);
        for (int64_t c = 0; c < l; c++)
            img[o + 4 + c] = (uint8_t)(i == 77 ? (c & 1 ? 0xA9 : 0xC3) : 'a' + (i + c) % 26);
        o += 4 + (size_t)l;
    }
    uint32_t magic = 0x4C525453U;
    int64_t cnt = IXL_N;
    memcpy(img, &magic, 4);
    memcpy(img + 4, &cnt, 8);
    return o;
}

/* The length of every id through the domain (any order), against `want`;
 * with `only_right`, an id may also be refused (-1) but never wrong. */
static bool ix_long_lens_ok(ray_sym_domain_t* dom, const int64_t* want, bool only_right) {
    for (int64_t j = 0; j < IXL_N; j++) {
        int64_t i = (j * 37) % IXL_N, l = ray_sym_domain_strlen(dom, i);
        if (l != want[i] && !(only_right && l == -1)) return false;
    }
    return true;
}

/* On a domain just opened, every record's header overwritten with 0xFF —
 * except the empty first record, and the escape entries' (65535 bytes and
 * longer: their header is their length) — and every string's bytes: each
 * length, of the short entries and of those of 255 to 65534 bytes alike,
 * comes out exact, in any order, from the index alone, and no read is
 * counted corrupt.  Reading the string of such an entry finds the record
 * gone and counts. */
static test_result_t test_domain_index_cold_long_no_headers(void) {
    ix_unlink_all();
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    int64_t want[IXL_N];
    size_t sz = ix_long_image(ix_sym3, ix_offs, want);
    int64_t nlong = 0, nesc = 0;
    for (int64_t i = 1; i < IXL_N; i++) {
        nlong += want[i] >= 255 && want[i] < 65535;
        nesc += want[i] >= 65535;
        if (want[i] >= 65535) memset(ix_sym3 + ix_offs[i] + 4, 0xFF, (size_t)want[i]);   /* the escape keeps its header */
        else memset(ix_sym3 + ix_offs[i], 0xFF, 4 + (size_t)want[i]);
    }
    TEST_ASSERT(nlong > 15 && nesc > 3, "long and escape entries");
    TEST_ASSERT(ix_write(TMP_DOM_SYM_PATH, ix_sym3, sz), "write symfile");
    size_t ib = ix_make(ix_buf, ix_sym3, ix_offs, IXL_N, sz, TMP_DOM_SYM_PATH);
    TEST_ASSERT(ix_write(TMP_IX_PATH, ix_buf, ib), "write index");
    ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT_TRUE(ix_info(dom).from_index);
    TEST_ASSERT(ix_long_lens_ok(dom, want, false), "exact lengths");
    ray_sym_domain_release(dom);
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* A length is read from the index and the record is left alone: with the
 * record header of one entry overwritten (the index byte intact), its
 * length still comes out of the index, no read is counted corrupt, and no
 * other entry is affected; reading the same entry's string finds the record
 * does not say what the index does — it is not answered and counts.  The
 * bytes of another entry's string overwritten in place change what its
 * string reads as and nothing about its length. */
static test_result_t test_domain_index_len_skips_record(void) {
    ix_unlink_all();
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    enum { N = 3000 };
    ix_gen(&ix_va, "ls", N);
    size_t sz = ix_strl(&ix_va, N, ix_sym, ix_offs);
    const int64_t hd = 1500, by = 2200;
    TEST_ASSERT(ix_va.l[by] > 0, "entry with bytes");
    memcpy(ix_sym2, ix_sym, sz);
    uint32_t bad = 4000;
    memcpy(ix_sym2 + ix_offs[hd], &bad, 4);                      /* its header only */
    memset(ix_sym2 + ix_offs[by] + 4, '#', (size_t)ix_va.l[by]); /* its bytes only */
    TEST_ASSERT(ix_write(TMP_DOM_SYM_PATH, ix_sym2, sz), "write symfile");
    size_t ib = ix_make(ix_buf, ix_sym, ix_offs, N, sz, TMP_DOM_SYM_PATH);
    TEST_ASSERT(ix_write(TMP_IX_PATH, ix_buf, ib), "write index");
    ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT_TRUE(ix_info(dom).from_index);
    ray_sym_domain_raw_t raw;
    TEST_ASSERT(ray_sym_domain_raw_pin(dom, &raw), "pin");
    TEST_ASSERT_EQ_I(ray_sym_domain_raw_len(&raw, hd), ix_va.l[hd]);
    TEST_ASSERT_EQ_I(ray_sym_domain_raw_len(&raw, by), ix_va.l[by]);
    TEST_ASSERT_EQ_I(ray_sym_domain_strlen(dom, hd), ix_va.l[hd]);
    size_t rl = 0;
    const char* rp = ray_sym_domain_raw_str(&raw, by, &rl);
    TEST_ASSERT_NOT_NULL(rp);
    TEST_ASSERT_EQ_U(rl, (size_t)ix_va.l[by]);
    for (size_t c = 0; c < rl; c++) TEST_ASSERT(rp[c] == '#', "bytes are the file's");
    ray_sym_domain_release(dom);
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* On a domain just opened (no earlier read), the string bytes of every record
 * overwritten, and the headers of the odd short ones (the index intact): the
 * length of every id comes
 * out right, in any order, and no read is counted corrupt — the lengths
 * come from the index and its blocks' own check, which reads no string
 * bytes.  The strings read at the same ids are the overwritten ones. */
static test_result_t test_domain_index_cold_len_no_bytes(void) {
    ix_unlink_all();
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    enum { N = 3000 };
    ix_gen(&ix_va, "cl", N);
    size_t sz = ix_strl(&ix_va, N, ix_sym, ix_offs);
    memcpy(ix_sym2, ix_sym, sz);
    for (int64_t i = 0; i < N; i++)
    {
        memset(ix_sym2 + ix_offs[i] + 4, '#', (size_t)ix_va.l[i]);
        if (i % 2) memset(ix_sym2 + ix_offs[i], 0xFF, 4);   /* odd short records: header too */
    }
    TEST_ASSERT(ix_write(TMP_DOM_SYM_PATH, ix_sym2, sz), "write symfile");
    size_t ib = ix_make(ix_buf, ix_sym2, ix_offs, N, sz, TMP_DOM_SYM_PATH);
    TEST_ASSERT(ix_write(TMP_IX_PATH, ix_buf, ib), "write index");
    ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT_TRUE(ix_info(dom).from_index);
    for (int64_t j = 0; j < N; j++) {
        int64_t i = (j * 1237) % N;
        if (ray_sym_domain_strlen(dom, i) != ix_va.l[i]) FAILF("length of %lld", (long long)i);
    }
    ray_sym_domain_raw_t raw;
    TEST_ASSERT(ray_sym_domain_raw_pin(dom, &raw), "pin");
    size_t rl = 0;
    const char* rp = ray_sym_domain_raw_str(&raw, 1000, &rl);
    TEST_ASSERT_NOT_NULL(rp);
    TEST_ASSERT_EQ_U(rl, (size_t)ix_va.l[1000]);
    for (size_t c = 0; c < rl; c++) TEST_ASSERT(rp[c] == '#', "string read is the file's bytes");
    ray_sym_domain_release(dom);
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* Records appended by a writer that left the index as it was (an older
 * binary, another tool): the file is not the one the index was written for
 * (its size and times moved), so the open walks it and writes the index
 * again; the open after takes it whole. */
static test_result_t test_domain_index_append_unindexed(void) {
    ix_unlink_all();
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    enum { N = 500, M = 300 };
    ix_gen(&ix_va, "au", N + M);
    TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, N), "write symfile");
    ray_sym_domain_ix_info_t in;
    TEST_ASSERT(ix_open_check(&ix_va, N, &in), "writes the index");
    ix_wait_fs_tick(TMP_IX_PATH);
    TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, N + M), "appended behind the index");
    TEST_ASSERT(ix_open_check(&ix_va, N + M, &in), "walked");
    TEST_ASSERT_FALSE(in.from_index);
    TEST_ASSERT(ix_open_check(&ix_va, N + M, &in), "the new index taken");
    TEST_ASSERT_TRUE(in.from_index);
    TEST_ASSERT_EQ_I(in.covered, N + M);
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* A truncated symbol file (a partial copy) does not open, whether its
 * index is there or not: the index is not this file's (the size moved),
 * and the walk of its records does not end at its end.  A cut through the
 * last record, through a middle one and inside the header. */
static test_result_t test_domain_index_truncated_fails(void) {
    ix_unlink_all();
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    enum { N = 500 };
    ix_gen(&ix_va, "tf", N);
    size_t full = ix_strl(&ix_va, N, ix_sym, ix_offs);
    const long cuts[] = { (long)full - 1, (long)ix_offs[N / 2] + 2, 8 };
    for (size_t k = 0; k < sizeof cuts / sizeof cuts[0]; k++) {
        for (int with_ix = 0; with_ix < 2; with_ix++) {
            ix_unlink_all();
            TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, N), "write symfile");
            ray_sym_domain_ix_info_t in;
            if (with_ix) TEST_ASSERT(ix_open_check(&ix_va, N, &in), "writes the index");
            TEST_ASSERT_EQ_I(truncate(TMP_DOM_SYM_PATH, cuts[k]), 0);
            ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
            if (dom) {
                ray_sym_domain_release(dom);
                FAILF("cut at %ld of %zu (index %d): opened", cuts[k], full, with_ix);
            }
        }
    }
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* The writers' indexes describe the files they wrote: a full flush, appends
 * (some durable) and the import dictionary's final sync each leave an index
 * the next open takes whole — its lengths those of the strings — with no
 * block failing its check. */
static test_result_t test_domain_index_writers(void) {
    ix_unlink_all();
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    enum { N = 700, M = 333 };
    ix_gen(&ix_va, "wr", N + M);
    ray_sym_domain_t* dom = ray_sym_domain_open_or_create(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    for (int64_t i = 1; i < N; i++)
        TEST_ASSERT_EQ_I(ray_sym_domain_intern(dom, ix_va.s[i], ix_va.l[i]), i);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush(dom, true), RAY_OK);
    ray_sym_domain_release(dom);
    ray_sym_domain_ix_info_t in;
    TEST_ASSERT(ix_open_check(&ix_va, N, &in), "after a full flush");
    TEST_ASSERT_TRUE(in.from_index);
    TEST_ASSERT_EQ_I(in.covered, N);

    dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    for (int64_t i = N; i < N + M; i++) {
        TEST_ASSERT_EQ_I(ray_sym_domain_intern(dom, ix_va.s[i], ix_va.l[i]), i);
        if (i % 50 == 0) TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(dom, false), RAY_OK);
    }
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(dom, true), RAY_OK);
    ray_sym_domain_release(dom);
    TEST_ASSERT(ix_open_check(&ix_va, N + M, &in), "after appends");
    TEST_ASSERT_TRUE(in.from_index);
    TEST_ASSERT_EQ_I(in.covered, N + M);
    dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT(ix_check_lens(dom, &ix_va, N + M), "the lengths the appends wrote");
    ray_sym_domain_release(dom);
    ix_unlink_all();

    const char* p = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_ixi");
    char pix[1024];
    TEST_PATHF(pix, "%s.ix", p);
    unlink(p);
    unlink(pix);
    dom = ray_sym_domain_create_import(p, 0);
    if (dom) {
        for (int64_t i = 1; i < N; i++)
            TEST_ASSERT_EQ_I(ray_sym_domain_intern(dom, ix_va.s[i], ix_va.l[i]), i);
        TEST_ASSERT_EQ_I(ray_sym_domain_flush(dom, true), RAY_OK);
        ray_sym_domain_release(dom);
        /* the import's index as it left it (an open that does not take it
         * writes its own) */
        memset(ix_buf, 0, sizeof ix_buf);
        FILE* fx = fopen(pix, "rb");
        size_t got = fx ? fread(ix_buf, 1, sizeof ix_buf, fx) : 0;
        if (fx) fclose(fx);
        ray_sym_domain_t* re = ray_sym_domain_open(p);
        TEST_ASSERT_NOT_NULL(re);
        TEST_ASSERT(ix_check_all(re, &ix_va, N), "after the import's sync");
        TEST_ASSERT(ix_check_lens(re, &ix_va, N), "the import's lengths");
        in = ix_info(re);
        if (!in.from_index) {
            /* its claim against the file, each check of the open */
            const uint8_t* h = ix_buf;
            int64_t cnt = 0;
            uint64_t end = 0, ino = 0, stamp = 0, cap = 0;
            memcpy(&cnt, h + 16, 8); memcpy(&end, h + 24, 8);
            memcpy(&ino, h + 32, 8); memcpy(&stamp, h + 40, 8);
            memcpy(&cap, h + 72, 8);
            struct stat st;
            memset(&st, 0, sizeof st);
            (void)stat(p, &st);
            uint64_t now = (uint64_t)ix_mtime_ns(&st) ^
                           ((uint64_t)ix_ctime_ns(&st) * UINT64_C(0x9E3779B97F4A7C15));
            ray_sym_domain_release(re);
            FAILF("the import's index is not taken: index (%zu B, needs %llu) count %lld "
                  "end %llu ino %llu stamp %llx; file size %lld ino %llu stamp %llx; covered %lld",
                  got, (unsigned long long)(IXH + 8 * cap + (uint64_t)cnt), (long long)cnt, (unsigned long long)end, (unsigned long long)ino,
                  (unsigned long long)stamp, (long long)st.st_size, (unsigned long long)st.st_ino,
                  (unsigned long long)now, (long long)in.covered);
        }
        TEST_ASSERT_EQ_I(in.covered, N);
        ray_sym_domain_release(re);
    }
    unlink(p);
    unlink(pix);
    char plk[1024];
    TEST_PATHF(plk, "%s.lk", p);
    unlink(plk);
    unsetenv("RAY_SYM_INDEX_MIN");
    PASS();
}

/* Every flush brings the index up to the file, in place while its slots
 * last: the new blocks' checkpoints and the new entries' lengths are
 * written into it (the index keeps its inode), so the next open walks
 * nothing; past its slots it is written whole, with room again. */
static test_result_t test_domain_index_refresh_in_place(void) {
    ix_unlink_all();
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    enum { N = 1000, M = 100, L = 2990 };   /* 36 blocks, 109 slots; then 146 blocks */
    ix_gen(&ix_va, "rp", N + M + L);
    TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, N), "write symfile");
    ray_sym_domain_ix_info_t in;
    TEST_ASSERT(ix_open_check(&ix_va, N, &in), "first open writes the index");
    struct stat s0, s1;
    TEST_ASSERT_EQ_I(stat(TMP_IX_PATH, &s0), 0);
    ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    for (int64_t i = N; i < N + M; i++)
        TEST_ASSERT_EQ_I(ray_sym_domain_intern(dom, ix_va.s[i], ix_va.l[i]), i);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(dom, false), RAY_OK);
    TEST_ASSERT_EQ_I(stat(TMP_IX_PATH, &s1), 0);
    TEST_ASSERT_EQ_U(s1.st_ino, s0.st_ino);   /* written into, not rewritten */
    TEST_ASSERT_EQ_I(s1.st_size, (long)ix_bytes(N));
    for (int64_t i = N + M; i < N + M + L; i++)
        TEST_ASSERT_EQ_I(ray_sym_domain_intern(dom, ix_va.s[i], ix_va.l[i]), i);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(dom, false), RAY_OK);
    ray_sym_domain_release(dom);
    TEST_ASSERT_EQ_I(stat(TMP_IX_PATH, &s1), 0);
    TEST_ASSERT_EQ_I(s1.st_size, (long)ix_bytes(N + M + L));   /* past its slots: whole */
    TEST_ASSERT(ix_open_check(&ix_va, N + M + L, &in), "after the appends");
    TEST_ASSERT_TRUE(in.from_index);
    TEST_ASSERT_EQ_I(in.covered, N + M + L);
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* Every writer that makes a new file under a name first removes the index
 * a file of that name left; and an index write sweeps the temporary files
 * of writers that no longer run. */
static test_result_t test_domain_index_new_file_removes(void) {
    ix_unlink_all();
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    ix_gen(&ix_va, "nf", 64);
    size_t sz = ix_strl(&ix_va, 64, ix_sym, ix_offs);
    size_t ib = ix_make(ix_buf, ix_sym, ix_offs, 64, sz, NULL);
    for (int w = 0; w < 4; w++) {
        ix_unlink_all();
        TEST_ASSERT(ix_write(TMP_IX_PATH, ix_buf, ib), "an index left behind");
        if (w <= 1) {
            ray_sym_domain_t* dom = ray_sym_domain_open_or_create(TMP_DOM_SYM_PATH);
            TEST_ASSERT_NOT_NULL(dom);
            TEST_ASSERT(ray_sym_domain_intern(dom, "only", 4) > 0, "intern");
            TEST_ASSERT_EQ_I(w == 0 ? ray_sym_domain_flush(dom, false)
                                    : ray_sym_domain_flush_append(dom, false), RAY_OK);
            ray_sym_domain_release(dom);
        } else if (w == 2) {
            ray_sym_domain_t* dom = ray_sym_domain_create_import(TMP_DOM_SYM_PATH, 0);
            if (!dom) continue;
            ray_sym_domain_release(dom);
        } else {
            TEST_ASSERT_EQ_I(ray_sym_save(TMP_DOM_SYM_PATH), RAY_OK);
        }
        if (w <= 1) {
            /* a flush writes the new file's index: never the old one */
            int64_t cnt = 0;
            TEST_ASSERT(ix_read(TMP_IX_PATH, ix_buf2, sizeof ix_buf2) >= IXH, "index written");
            memcpy(&cnt, ix_buf2 + 16, 8);
            if (cnt != 2) FAILF("writer %d left the old index", w);
        } else if (ix_exists(TMP_IX_PATH)) FAILF("writer %d left the old index", w);
    }
    /* a dead writer's temporary file */
    ix_unlink_all();
    const char* tmp = ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".ix.999999999.tmp");
    TEST_ASSERT(ix_write(tmp, ix_buf, 16), "temporary file");
    TEST_ASSERT(ix_write(TMP_DOM_SYM_PATH, ix_sym, sz), "symfile");
    ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    ray_sym_domain_release(dom);
    TEST_ASSERT_TRUE(ix_exists(TMP_IX_PATH));
    TEST_ASSERT_FALSE(ix_exists(tmp));
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* #1730: a file rewritten in place (same inode) and grown is an append
 * only when the records the domain read are still there: whatever their
 * lengths, and in the last, partial block too.  The domain's own mapping
 * shows the rewritten bytes, so only the hashes taken of what it read
 * tell.  With the index and its sidecar (RAY_SYM_INDEX_MIN 0) and
 * without (a small file: every open walks). */
static test_result_t test_domain_inplace_rewrite(void) {
    static const char* const base[] = {
        "", "w01", "w02", "w03", "w04", "w05", "w06", "w07", "w08", "w09", "w10",
        "w11", "w12", "w13", "w14", "w15", "w16", "w17", "w18", "w19", "w20",
        "w21", "w22", "w23", "w24", "w25", "w26", "w27", "w28", "w29" };   /* 30: a full block and 2 */
    enum { NB = 30 };
    const char* grown[NB + 1];
    for (int mode = 0; mode < 2; mode++) {
        if (mode) setenv("RAY_SYM_INDEX_MIN", "0", 1); else unsetenv("RAY_SYM_INDEX_MIN");
        for (int v = 0; v < 4; v++) {
            ix_unlink_all();
            TEST_ASSERT(write_symfile(TMP_DOM_SYM_PATH, base, NB), "base file");
            ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
            TEST_ASSERT_NOT_NULL(dom);
            TEST_ASSERT(dom_holds(dom, base, NB), "base read");
            if (mode) {   /* the open after the walk takes the index and the sidecar */
                ray_sym_domain_release(dom);
                int64_t h0 = ray_sym_domain_test_ixh_hashed();
                dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
                TEST_ASSERT_NOT_NULL(dom);
                TEST_ASSERT_EQ_I(ray_sym_domain_test_ixh_hashed(), h0);
            }
            static const char* const same_len[] = {
                "", "x01", "x02", "x03", "x04", "x05", "x06", "x07", "x08", "x09", "x10",
                "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x18", "x19", "x20",
                "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28", "x29" };
            static const char* const other_len[] = {
                "", "y001", "y02", "y03", "y04", "y05", "y06", "y07", "y08", "y09", "y10",
                "y11", "y12", "y13", "y14", "y15", "y16", "y17", "y18", "y19", "y20",
                "y21", "y22", "y23", "y24", "y25", "y26", "y27", "y28", "y29" };
            for (int i = 0; i < NB; i++)
                grown[i] = v == 0 ? same_len[i] : v == 1 ? other_len[i] : base[i];
            if (v == 2) grown[29] = "z29";   /* only the last, partial block */
            grown[NB] = "w30";
            /* v 3: the same records and one more: an append */
            TEST_ASSERT(write_symfile_at(TMP_DOM_SYM_PATH, grown, NB + 1, true), "rewrite in place");
            ray_sym_domain_t* again = ray_sym_domain_open(TMP_DOM_SYM_PATH);
            if (v < 3) {
                TEST_ASSERT_FMT(again == NULL, "mode %d case %d: an in-place rewrite was taken", mode, v);
            } else {
                TEST_ASSERT_FMT(again == dom, "mode %d: an in-place append was refused", mode);
                TEST_ASSERT(dom_holds(dom, grown, NB + 1), "appended");
                ray_sym_domain_release(again);
            }
            ray_sym_domain_release(dom);
        }
    }
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

static uint8_t* slurp(const char* path, size_t* len) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    uint8_t* b = n > 0 ? (uint8_t*)malloc((size_t)n) : NULL;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f);
    *len = b ? (size_t)n : 0;
    return b;
}
static bool spit(const char* path, const uint8_t* b, size_t len) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(b, 1, len, f) == len;
    return fclose(f) == 0 && ok;
}

/* The sidecar `<symfile>.ixh` (#1730): an open that finds it this image's
 * hashes no record; one missing, truncated, with a hash changed, or left
 * by an image before an append (as a binary that does not know it leaves
 * it after appending) is not used and not an error: the open hashes the
 * records once and writes it anew; the index file is left as it is. */
static test_result_t test_domain_ixh_sidecar(void) {
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    ix_unlink_all();
    enum { N = 1000 };
    ix_gen(&ix_va, "sc", N + 10);
    TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, N), "symfile");
    const char* hp = ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".ixh");
    ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);   /* walks: index and sidecar */
    TEST_ASSERT_NOT_NULL(dom);
    ray_sym_domain_release(dom);
    TEST_ASSERT_EQ_I(access(hp, F_OK), 0);
    size_t ixl = 0, hl = 0;
    uint8_t* ix0 = slurp(TMP_IX_PATH, &ixl);
    uint8_t* h0 = slurp(hp, &hl);
    TEST_ASSERT_TRUE(ix0 && h0 && hl > 64);
    struct stat ixst0;
    TEST_ASSERT_EQ_I(stat(TMP_IX_PATH, &ixst0), 0);

    /* each sidecar the header does not claim for this image: not trusted,
     * hashed once, written anew; the index kept (a slot written over under
     * an intact header is the remount's to refuse: test_domain_ixh_lazy) */
    for (int v = 0; v < 3; v++) {
        if (v == 0) unlink(hp);
        if (v == 1) TEST_ASSERT_TRUE(spit(hp, h0, hl / 2));
        if (v == 2) { uint8_t* c = (uint8_t*)malloc(hl); memcpy(c, h0, hl); c[3] = 'X'; spit(hp, c, hl); free(c); }
        int64_t c0 = ray_sym_domain_test_ixh_hashed();
        dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
        TEST_ASSERT_FMT(dom != NULL, "case %d: a bad sidecar made the open fail", v);
        TEST_ASSERT(ix_check_all(dom, &ix_va, N), "read");
        ray_sym_domain_release(dom);
        TEST_ASSERT_FMT(ray_sym_domain_test_ixh_hashed() == c0 + 1, "case %d: hashed %lld times", v,
                        (long long)(ray_sym_domain_test_ixh_hashed() - c0));
        dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);   /* written anew: taken */
        TEST_ASSERT_NOT_NULL(dom);
        ray_sym_domain_release(dom);
        TEST_ASSERT_EQ_I(ray_sym_domain_test_ixh_hashed(), c0 + 1);
        size_t l2 = 0;
        uint8_t* ix2 = slurp(TMP_IX_PATH, &l2);
        struct stat ixst;
        TEST_ASSERT_EQ_I(stat(TMP_IX_PATH, &ixst), 0);
        TEST_ASSERT_FMT(ix2 && l2 == ixl && memcmp(ix2, ix0, ixl) == 0 && ixst.st_ino == ixst0.st_ino &&
                        ixst.st_mtime == ixst0.st_mtime, "case %d: the index was rewritten", v);
        free(ix2);
    }

    /* an append that leaves the sidecar of the image before it (as a binary
     * that does not know the sidecar does): the next open hashes once */
    size_t hbl = 0;
    uint8_t* before = slurp(hp, &hbl);
    TEST_ASSERT_NOT_NULL(before);
    dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    for (int i = N; i < N + 10; i++)
        TEST_ASSERT_TRUE(ray_sym_domain_intern(dom, ix_va.s[i], ix_va.l[i]) == i);
    TEST_ASSERT_EQ_I(ray_sym_domain_flush_append(dom, false), RAY_OK);
    ray_sym_domain_release(dom);
    size_t ixal = 0;
    uint8_t* ixa = slurp(TMP_IX_PATH, &ixal);   /* the index the append left */
    TEST_ASSERT_TRUE(spit(hp, before, hbl));
    int64_t c1 = ray_sym_domain_test_ixh_hashed();
    dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT(ix_check_all(dom, &ix_va, N + 10), "appended read");
    ray_sym_domain_release(dom);
    dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    ray_sym_domain_release(dom);
    TEST_ASSERT_EQ_I(ray_sym_domain_test_ixh_hashed(), c1 + 1);   /* once */
    size_t l3 = 0;
    uint8_t* ix3 = slurp(TMP_IX_PATH, &l3);
    TEST_ASSERT_TRUE(ixa && ix3 && l3 == ixal && memcmp(ix3, ixa, ixal) == 0);   /* index kept */

    /* the sidecar goes with the index */
    ray_sym_domain_index_remove(TMP_DOM_SYM_PATH);
    TEST_ASSERT_EQ_I(access(hp, F_OK), -1);
    free(ix0); free(h0); free(before); free(ixa); free(ix3);
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* A sidecar whose header claims the image (its count, size, inode and
 * file times) but holds another image's hashes: what is left when a file
 * is replaced by another of the same size at the same inode within one
 * tick of the file times, as the flushed ["", "fa", "fb"] and the next
 * ["", "ga", "gb"] of test_domain_extend_after_flush were about half the
 * time (#2200).  Made here by giving the first file's sidecar the second
 * file's header identity.  The open does not take it: it hashes the
 * records and writes the sidecar anew, so a later extend over the grown
 * file compares its prefix with this image's hashes and is accepted. */
static test_result_t test_domain_ixh_other_image(void) {
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    ix_unlink_all();
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    const char* hp = ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".ixh");
    const char* first[] = { "", "fa", "fb" };
    const char* base[]  = { "", "ga", "gb" };
    TEST_ASSERT(write_symfile(TMP_DOM_SYM_PATH, first, 3), "first file");
    ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);   /* its sidecar */
    TEST_ASSERT_NOT_NULL(dom);
    ray_sym_domain_release(dom);
    size_t la = 0, lb = 0;
    uint8_t* ha = slurp(hp, &la);
    TEST_ASSERT(write_symfile(TMP_DOM_SYM_PATH, base, 3), "base file");
    dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);                     /* the base's sidecar */
    TEST_ASSERT_NOT_NULL(dom);
    ray_sym_domain_release(dom);
    uint8_t* hb = slurp(hp, &lb);
    TEST_ASSERT_TRUE(ha && hb && la == lb && la > 48);
    memcpy(ha + 16, hb + 16, 32);   /* count, size, inode, file times: the base's */
    TEST_ASSERT_TRUE(spit(hp, ha, la));
    free(ha); free(hb);

    int64_t c0 = ray_sym_domain_test_ixh_hashed();
    dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT_EQ_I(ray_sym_domain_test_ixh_hashed(), c0 + 1);   /* not taken: hashed */
    TEST_ASSERT(dom_holds(dom, base, 3), "base read");
    const char* grown[] = { "", "ga", "gb", "gc", "gd" };
    TEST_ASSERT(write_symfile(TMP_DOM_SYM_PATH, grown, 5), "external growth");
    ray_sym_domain_t* again = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_EQ_PTR(again, dom);
    TEST_ASSERT(dom_holds(dom, grown, 5), "grown file extended");
    ray_sym_domain_release(again);
    ray_sym_domain_release(dom);

    /* The extend's side: the grown file's index and sidecar, those of
     * another file of the same lengths that differs only in the last block,
     * claimed for it.  The prefix agrees, so the extend's check passes
     * either way; a sidecar taken leaves that block's hash, another image's,
     * as the domain's, and the next growth is refused against it. */
    ix_unlink_all();
    char w[70][4];
    const char* bw[70];
    const char* xw[70];
    for (int i = 0; i < 70; i++) {
        snprintf(w[i], sizeof w[i], "k%02d", i);
        bw[i] = i ? w[i] : "";
        xw[i] = bw[i];
    }
    xw[58] = "x58";
    const char* other = ray_test_tmp(TMP_DOM_SYM_PATH_LIT "2");
    char oix[1024], oixh[1024], gix[1024];
    TEST_PATHF(oix, "%s.ix", other);
    TEST_PATHF(oixh, "%s.ixh", other);
    TEST_PATHF(gix, "%s.ix", TMP_DOM_SYM_PATH);
    TEST_ASSERT(write_symfile(other, xw, 60), "other file");
    ray_sym_domain_t* od = ray_sym_domain_open(other);   /* its index and sidecar */
    TEST_ASSERT_NOT_NULL(od);
    ray_sym_domain_release(od);
    TEST_ASSERT(write_symfile(TMP_DOM_SYM_PATH, bw, 40), "base of 40");
    dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT(write_symfile(TMP_DOM_SYM_PATH, bw, 60), "grown to 60");
    size_t gsz = 0;
    ray_file_id_t gid;
    void* gm = ray_vm_map_file_id(TMP_DOM_SYM_PATH, &gsz, &gid);
    TEST_ASSERT_TRUE(gm && gid.valid);
    ray_vm_unmap_file(gm, gsz);
    uint64_t gino = gid.ino;
    uint64_t gstamp = (uint64_t)gid.mtime_ns ^ ((uint64_t)gid.ctime_ns * UINT64_C(0x9E3779B97F4A7C15));
    const char* from[2] = { oix, oixh };
    const char* to[2] = { gix, hp };
    for (int f = 0; f < 2; f++) {   /* the grown file's identity: inode, then file times */
        size_t l = 0;
        uint8_t* c = slurp(from[f], &l);
        TEST_ASSERT_TRUE(c && l > 48);
        memcpy(c + 32, &gino, 8);
        memcpy(c + 40, &gstamp, 8);
        TEST_ASSERT_TRUE(spit(to[f], c, l));
        free(c);
    }
    again = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_EQ_PTR(again, dom);
    TEST_ASSERT(dom_holds(dom, bw, 60), "grown to 60, extended");
    ray_sym_domain_release(again);
    ix_unlink_all();
    TEST_ASSERT(write_symfile(TMP_DOM_SYM_PATH, bw, 70), "grown to 70");
    again = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_EQ_PTR(again, dom);
    TEST_ASSERT(dom_holds(dom, bw, 70), "grown to 70, extended");
    ray_sym_domain_release(again);
    ray_sym_domain_release(dom);
    unlink(other); unlink(oix); unlink(oixh);
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT "2.lk"));

    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    unlink(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".lk"));
    PASS();
}

/* An open takes the sidecar when its slots sum to its header (it reads no
 * records); a remount that sees growth sums them again:
 *  - a sidecar written over in place since the open, at its size, with
 *    slots that do not sum to what the open read (a half-copied one, or one
 *    of another format): the remount is refused, though the file is no
 *    sidecar by itself;
 *  - a sidecar written into since the open (a copy of a whole rebuilt root
 *    over the live one, `cp -r new/. root/`: no writer does that, they
 *    rename) refuses the remount, here on an old image that ends on a
 *    block boundary, where no partial block is left to differ. */
static test_result_t test_domain_ixh_lazy(void) {
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    enum { N = 56 };   /* two full blocks */
    const char* hp = ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".ixh");
    const char* ip = TMP_IX_PATH;
    for (int v = 0; v < 2; v++) {
        ix_unlink_all();
        ix_gen(&ix_va, "lz", N + 30);
        TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, N), "symfile");
        ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);   /* walks, writes .ix and .ixh */
        TEST_ASSERT_NOT_NULL(dom);
        ray_sym_domain_release(dom);
        int64_t c0 = ray_sym_domain_test_ixh_hashed();
        dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);   /* takes .ix and .ixh: reads no hashes */
        TEST_ASSERT_NOT_NULL(dom);
        TEST_ASSERT_EQ_I(ray_sym_domain_test_ixh_hashed(), c0);
        if (v == 0) {
            /* one slot written over in place, the size and header kept */
            size_t hl = 0;
            uint8_t* h = slurp(hp, &hl);
            TEST_ASSERT_TRUE(h && hl > 72);
            h[72] ^= 1;   /* the first block's slot */
            TEST_ASSERT_TRUE(spit(hp, h, hl));
            free(h);
            TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, N + 3), "appended in place");
#if defined(RAY_OS_MACOS)
            /* A private mapping is a copy-on-write snapshot on macOS: the
             * holder still reads the slots it summed at the open, the hashes
             * of the image it read, so the write cannot reach them, and the
             * records' append is taken against them.  Elsewhere the mapping
             * shows the file as it is now: the slot written over refuses it. */
            ray_sym_domain_t* again = ray_sym_domain_open(TMP_DOM_SYM_PATH);
            TEST_ASSERT_TRUE(again == dom);
            TEST_ASSERT(ix_check_all(dom, &ix_va, N + 3), "appended read");
            ray_sym_domain_release(again);
#else
            TEST_ASSERT_NULL(ray_sym_domain_open(TMP_DOM_SYM_PATH));
#endif
        } else {
            /* another root, of the same lengths, copied over this one in
             * place, its index and sidecar with it */
            char other[1024];
            TEST_PATHF(other, "%s", ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_other"));
            ix_gen(&ix_vb, "LZ", N + 30);   /* other strings, same lengths */
            TEST_ASSERT(ix_write_vocab(other, &ix_vb, N + 3), "other root");
            ray_sym_domain_t* od = ray_sym_domain_open(other);
            TEST_ASSERT_NOT_NULL(od);
            ray_sym_domain_release(od);
            char oix[1024], oixh[1024];
            TEST_PATHF(oix, "%s.ix", other);
            TEST_PATHF(oixh, "%s.ixh", other);
            size_t l1 = 0, l2 = 0, l3 = 0;
            uint8_t* a = slurp(other, &l1);
            uint8_t* b = slurp(oix, &l2);
            uint8_t* c = slurp(oixh, &l3);
            TEST_ASSERT_TRUE(a && b && c);
            TEST_ASSERT_TRUE(spit(TMP_DOM_SYM_PATH, a, l1) && spit(ip, b, l2) && spit(hp, c, l3));   /* in place */
            free(a); free(b); free(c);
            TEST_ASSERT_NULL(ray_sym_domain_open(TMP_DOM_SYM_PATH));
            unlink(other); unlink(oix); unlink(oixh);
            TEST_PATHF(oix, "%s.lk", other); unlink(oix);
        }
        ray_sym_domain_release(dom);
    }
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* Whether sidecar bytes a (la) and b (lb) hold the same hashes for the
 * same image: the header's count, end, inode, stamp, sum and last block's
 * hash, and the slots of the blocks before the last one (the rest of a
 * sidecar is room: unspecified). */
static bool ixh_same(const uint8_t* a, size_t la, const uint8_t* b, size_t lb) {
    if (!a || !b || la < 72 || lb < 72) return false;
    int64_t count;
    memcpy(&count, a + 16, 8);
    size_t slots = (size_t)((count + 27) / 28 - 1) * 8;
    return count > 0 && la >= 72 + slots && lb >= 72 + slots &&
           memcmp(a + 16, b + 16, 32) == 0 && memcmp(a + 56, b + 56, 16) == 0 &&
           memcmp(a + 72, b + 72, slots) == 0;
}
/* Whether the sidecar at `hp` is the one an open derives from the records
 * of the symfile: it is removed, the open hashes the image once and writes
 * it anew, and the two hold the same hashes. */
static bool ixh_is_images(const char* hp) {
    size_t la = 0, lb = 0;
    uint8_t* a = slurp(hp, &la);
    unlink(hp);
    int64_t c0 = ray_sym_domain_test_ixh_hashed();
    ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    bool ok = dom && ray_sym_domain_test_ixh_hashed() == c0 + 1;
    if (dom) ray_sym_domain_release(dom);
    uint8_t* b = slurp(hp, &lb);
    ok = ok && ixh_same(a, la, b, lb);
    free(a); free(b);
    return ok;
}
/* Entries [from, to) of `v` interned into `dom` and flushed as an append. */
static bool ixh_append(ray_sym_domain_t* dom, const ix_vocab_t* v, int64_t from, int64_t to) {
    for (int64_t i = from; i < to; i++)
        if (ray_sym_domain_intern(dom, v->s[i], v->l[i]) != i) return false;
    return ray_sym_domain_flush_append(dom, false) == RAY_OK;
}

/* An append writes into the sidecar, at the cost of what it appended: the
 * same few bytes whether the file holds a thousand entries or three
 * thousand, into the same file; out of slots it is written whole, once,
 * with room again.  Either way it holds the hashes of the file's records.
 * One that is not the image's this process last wrote is not appended
 * to: written whole from the records. */
static test_result_t test_domain_ixh_append(void) {
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    ix_unlink_all();
    enum { N = 1000, STEP = 10, BIG = 2100, TOP = 4000 };
    ix_gen(&ix_va, "ap", TOP);
    TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, N), "symfile");
    const char* hp = ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".ixh");
    ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);   /* walks: index and sidecar */
    TEST_ASSERT_NOT_NULL(dom);
    ray_sym_domain_release(dom);
    dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    struct stat st0, st1;
    TEST_ASSERT_EQ_I(stat(hp, &st0), 0);
    /* small appends: a header and the slots of the blocks they touch */
    int64_t at = N, small = 0;
    for (int r = 0; r < 3; r++, at += STEP) {
        int64_t w0 = ray_sym_domain_test_ixh_written();
        TEST_ASSERT(ixh_append(dom, &ix_va, at, at + STEP), "append");
        small = ray_sym_domain_test_ixh_written() - w0;
        TEST_ASSERT_FMT(small > 0 && small <= 72 + 2 * 8, "an append of %d entries wrote %lld sidecar bytes",
                        (int)STEP, (long long)small);
    }
    TEST_ASSERT_EQ_I(stat(hp, &st1), 0);
    TEST_ASSERT_TRUE(st1.st_ino == st0.st_ino && st1.st_size == st0.st_size);   /* the same file */
    /* a large one runs it out of slots: written whole, once */
    TEST_ASSERT(ixh_append(dom, &ix_va, at, at + BIG), "large append");
    at += BIG;
    TEST_ASSERT_EQ_I(stat(hp, &st0), 0);
    TEST_ASSERT_TRUE(st0.st_ino != st1.st_ino && st0.st_size > st1.st_size);
    size_t l1 = 0;
    uint8_t* s1 = slurp(hp, &l1);   /* this image's, with room */
    TEST_ASSERT_NOT_NULL(s1);
    /* and the small appends cost what they did, on a file three times the size */
    for (int r = 0; r < 3; r++, at += STEP) {
        int64_t w0 = ray_sym_domain_test_ixh_written();
        TEST_ASSERT(ixh_append(dom, &ix_va, at, at + STEP), "append");
        TEST_ASSERT_FMT(ray_sym_domain_test_ixh_written() - w0 <= 72 + 2 * 8,
                        "an append to the grown file wrote %lld sidecar bytes, %lld before",
                        (long long)(ray_sym_domain_test_ixh_written() - w0), (long long)small);
    }
    TEST_ASSERT_EQ_I(stat(hp, &st1), 0);
    TEST_ASSERT_TRUE(st1.st_ino == st0.st_ino);
    TEST_ASSERT(ix_check_all(dom, &ix_va, at), "appended read");
    /* appended to in place, it holds the hashes of the file's records, and
     * the next open takes it without hashing any */
    ray_sym_domain_release(dom);
    int64_t c0 = ray_sym_domain_test_ixh_hashed();
    dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    ray_sym_domain_release(dom);
    TEST_ASSERT_EQ_I(ray_sym_domain_test_ixh_hashed(), c0);
    TEST_ASSERT(ixh_is_images(hp), "the sidecar appended to in place does not hold the records' hashes");
    dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    /* a sidecar that is not the one this process last wrote is not
     * appended to, though it has the room: an earlier image's put back
     * (0), or one of these very entries written for another file (1) */
    for (int v = 0; v < 2; v++) {
        size_t lc = 0;
        uint8_t* cur = slurp(hp, &lc);
        TEST_ASSERT_NOT_NULL(cur);
        if (v == 1) {
            cur[32] ^= 1;   /* the inode */
        }
        TEST_ASSERT_TRUE(v == 0 ? spit(hp, s1, l1) : spit(hp, cur, lc));
        free(cur);
        TEST_ASSERT_EQ_I(stat(hp, &st0), 0);
        TEST_ASSERT(ixh_append(dom, &ix_va, at, at + STEP), "append over another sidecar");
        at += STEP;
        TEST_ASSERT_EQ_I(stat(hp, &st1), 0);
        TEST_ASSERT_FMT(st1.st_ino != st0.st_ino, "case %d: appended to a sidecar that is not this image's", v);
    }
    ray_sym_domain_release(dom);
    /* the next open takes it without a hash, and its hashes are the records' */
    c0 = ray_sym_domain_test_ixh_hashed();
    dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
    TEST_ASSERT_NOT_NULL(dom);
    TEST_ASSERT(ix_check_all(dom, &ix_va, at), "reopened read");
    ray_sym_domain_release(dom);
    TEST_ASSERT_EQ_I(ray_sym_domain_test_ixh_hashed(), c0);
    TEST_ASSERT(ixh_is_images(hp), "the appended sidecar's hashes are not the records'");
    free(s1);
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* A sidecar that is not the image's when a process opens it, under a
 * header that claims the image, is not trusted, and an append does not
 * write into it:
 *  0 a slot that does not sum to the header (left so by a crash: the
 *    header reached the disk, the slot did not): the open hashes the
 *    records once and writes the sidecar anew, and a later append by
 *    another writer and the holder's remount are taken;
 *  1 a sidecar cut short of the room its header claims under the holder:
 *    the holder's append writes it whole (another file), not into it. */
static test_result_t test_domain_ixh_stale_open(void) {
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    const char* hp = ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".ixh");
    for (int v = 0; v < 2; v++) {
        ix_unlink_all();
        ix_gen(&ix_va, "rv", 120);
        TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, 56), "symfile");
        ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);   /* writes .ix and .ixh */
        TEST_ASSERT_NOT_NULL(dom);
        ray_sym_domain_release(dom);
        size_t hl = 0;
        uint8_t* h = slurp(hp, &hl);
        TEST_ASSERT_TRUE(h && hl > 72 + 2 * 8);
        if (v == 0) {
            h[72] ^= 1;   /* slot 0 */
            TEST_ASSERT_TRUE(spit(hp, h, hl));
            h[72] ^= 1;   /* h: the sidecar as written */
        }
        int64_t c0 = ray_sym_domain_test_ixh_hashed();
        dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
        TEST_ASSERT_NOT_NULL(dom);
        struct stat st0, st1;
        if (v == 1) TEST_ASSERT_TRUE(spit(hp, h, 72 + 2 * 8));   /* cut in place, the header kept */
        TEST_ASSERT_EQ_I(stat(hp, &st0), 0);
        if (v == 0) {
            TEST_ASSERT_FMT(ray_sym_domain_test_ixh_hashed() == c0 + 1, "case 0: the open hashed %lld times",
                            (long long)(ray_sym_domain_test_ixh_hashed() - c0));
            size_t nl = 0;
            uint8_t* now = slurp(hp, &nl);
            bool same = ixh_same(h, hl, now, nl);
            free(now);
            TEST_ASSERT(same, "case 0: the open did not write the sidecar anew");
            TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, 59), "another writer appends");
            ray_sym_domain_t* again = ray_sym_domain_open(TMP_DOM_SYM_PATH);
            TEST_ASSERT_FMT(again == dom, "case 0: the holder's remount was refused");
            TEST_ASSERT(ix_check_all(dom, &ix_va, 59), "case 0: appended read");
            ray_sym_domain_release(again);
        } else {
            TEST_ASSERT(ixh_append(dom, &ix_va, 56, 60), "case 1: append");
            TEST_ASSERT_EQ_I(stat(hp, &st1), 0);
            TEST_ASSERT_FMT(st1.st_ino != st0.st_ino, "case 1: appended into a sidecar cut short");
        }
        ray_sym_domain_release(dom);
        free(h);
        if (v == 1) TEST_ASSERT(ixh_is_images(hp), "case 1: the sidecar written whole is not the records'");
    }
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* What a holder of the sidecar, mapped, makes of a file a writer appends
 * to in place:
 *  0 the slot of its image's last block holds anything (an append writes
 *    it): the header's copy is used, and a real append is taken;
 *  1 another root of as many blocks copied over this one in place, index
 *    and sidecar with it (the file keeps its size): refused, the slots no
 *    longer sum to what the holder read;
 *  2 the sidecar, over a page of slots, cut in place under the holder to
 *    its header and one slot: refused by its size before a slot past its
 *    end is read (a read there would fault). */
static test_result_t test_domain_ixh_held(void) {
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    const char* hp = ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".ixh");
    for (int v = 0; v < 3; v++) {
        const int64_t N = v == 2 ? 16000 : 100;   /* 571 full blocks and 12 (4.6 KB of slots); three and 16 */
        ix_unlink_all();
        ix_gen(&ix_va, "hd", N + 10);
        TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, N), "symfile");
        ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);   /* walks, writes .ix and .ixh */
        TEST_ASSERT_NOT_NULL(dom);
        ray_sym_domain_release(dom);
        size_t hl = 0;
        uint8_t* h = slurp(hp, &hl);
        TEST_ASSERT_TRUE(h && hl > 72 + 4 * 8);
        if (v == 0) {
            memset(h + 72 + 3 * 8, 0xA5, 8);   /* the last block's slot */
            TEST_ASSERT_TRUE(spit(hp, h, hl));
        }
        int64_t c0 = ray_sym_domain_test_ixh_hashed();
        dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
        TEST_ASSERT_NOT_NULL(dom);
        TEST_ASSERT_FMT(ray_sym_domain_test_ixh_hashed() == c0, "case %d: hashed %lld times", v,
                        (long long)(ray_sym_domain_test_ixh_hashed() - c0));
        if (v == 0 || v == 2) {
            if (v == 2) TEST_ASSERT_TRUE(spit(hp, h, 72 + 8));   /* cut in place */
            /* a real append, in place */
            TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, N + 3), "appended in place");
            ray_sym_domain_t* again = ray_sym_domain_open(TMP_DOM_SYM_PATH);
            if (v == 0) {
                TEST_ASSERT_FMT(again == dom, "an append refused over the last block's slot");
                TEST_ASSERT(ix_check_all(dom, &ix_va, N + 3), "appended read");
                ray_sym_domain_release(again);
            } else {
                TEST_ASSERT_FMT(again == NULL, "a remount over a sidecar cut in place was taken");
            }
        }
        if (v == 1) {
            char other[1024];
            TEST_PATHF(other, "%s", ray_test_tmp(TMP_DOM_SYM_PATH_LIT "_other"));
            ix_gen(&ix_vb, "HD", N + 10);   /* other strings, same lengths */
            TEST_ASSERT(ix_write_vocab(other, &ix_vb, N + 3), "other root");   /* as many blocks */
            ray_sym_domain_t* od = ray_sym_domain_open(other);
            TEST_ASSERT_NOT_NULL(od);
            ray_sym_domain_release(od);
            char oix[1024], oixh[1024];
            TEST_PATHF(oix, "%s.ix", other);
            TEST_PATHF(oixh, "%s.ixh", other);
            size_t l1 = 0, l2 = 0, l3 = 0;
            uint8_t* a = slurp(other, &l1);
            uint8_t* b = slurp(oix, &l2);
            uint8_t* c = slurp(oixh, &l3);
            TEST_ASSERT_TRUE(a && b && c);
            TEST_ASSERT_EQ_I((int64_t)l3, (int64_t)hl);   /* the sidecar keeps its size */
            TEST_ASSERT_TRUE(spit(TMP_DOM_SYM_PATH, a, l1) && spit(TMP_IX_PATH, b, l2) && spit(hp, c, l3));
            free(a); free(b); free(c);
            TEST_ASSERT_NULL(ray_sym_domain_open(TMP_DOM_SYM_PATH));
            unlink(other); unlink(oix); unlink(oixh);
            TEST_PATHF(oix, "%s.lk", other); unlink(oix);
        }
        free(h);
        ray_sym_domain_release(dom);
    }
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* A reopen after another process changed the file: growth that keeps every
 * published byte extends the domain — through the new file's index, or by
 * a walk — and a change inside the old records is refused, with the new
 * file's index or without: a length that moves the blocks after it, two in
 * one block that keep them, a byte in the last, partial block or in the
 * first records. */
static test_result_t test_domain_index_extend_prefix(void) {
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    enum { N = 1000, M = 50 };
    for (int v = 0; v < 10; v++) {
        ix_unlink_all();
        ix_gen(&ix_va, "ex", N + M);
        TEST_ASSERT(ix_write_vocab(TMP_DOM_SYM_PATH, &ix_va, N), "symfile");
        ray_sym_domain_t* dom = ray_sym_domain_open(TMP_DOM_SYM_PATH);
        TEST_ASSERT_NOT_NULL(dom);
        TEST_ASSERT_NOT_NULL(ray_sym_domain_str(dom, 5 * IXS + 1));
        /* the grown file, by another process: tmp + rename, as a flush */
        ix_vb = ix_va;
        if (v == 2 || v == 3) ix_set(&ix_vb, 5 * IXS + 1, "a_longer_string_in_a_whole_block");
        if (v == 4 || v == 5) ix_vb.s[N - 2][3] ^= 0x20;
        if (v == 6 || v == 7) {   /* one block's lengths: +3 and -3, its checkpoints kept */
            ix_set(&ix_vb, 335, "ex_335_xxxxxabc");
            ix_set(&ix_vb, 340, "ex_340_xxxxxxx");
        }
        if (v == 8 || v == 9) ix_vb.s[2][1] ^= 0x20;   /* a byte of the first records */
        size_t s2 = ix_strl(&ix_vb, N + M, ix_sym, ix_offs);
        TEST_ASSERT(ix_write(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".tmpx"), ix_sym, s2), "grown file");
        TEST_ASSERT_EQ_I(rename(ray_test_tmp(TMP_DOM_SYM_PATH_LIT ".tmpx"), TMP_DOM_SYM_PATH), 0);
        if (v % 2 == 0) {
            size_t ib = ix_make(ix_buf, ix_sym, ix_offs, N + M, s2, TMP_DOM_SYM_PATH);
            TEST_ASSERT(ix_write(TMP_IX_PATH, ix_buf, ib), "its index");
        } else {
            unlink(TMP_IX_PATH);
        }
        ray_sym_domain_t* again = ray_sym_domain_open(TMP_DOM_SYM_PATH);
        if (v <= 1) {
            TEST_ASSERT_EQ_PTR(again, dom);
            TEST_ASSERT(ix_check_all(dom, &ix_va, N + M), "extended");
            ray_sym_domain_ix_info_t in = ix_info(dom);
            if (in.from_index != (v == 0)) FAILF("case %d: from_index %d", v, (int)in.from_index);
            ray_sym_domain_release(again);
        } else if (again == dom) {
            ray_sym_domain_release(again);
            ray_sym_domain_release(dom);
            FAILF("case %d: a changed prefix was taken for growth", v);
        } else {
            /* another file at the path (renamed in): read afresh (#1497),
             * the held domain keeps the old records */
            if (!again) FAILF("case %d: the replaced file was not read", v);
            if (!ix_check_all(again, &ix_vb, N + M)) FAILF("case %d: the new file misread", v);
            if (!ix_check_all(dom, &ix_va, N)) FAILF("case %d: the held domain changed", v);
            ray_sym_domain_release(again);
        }
        ray_sym_domain_release(dom);
    }
    unsetenv("RAY_SYM_INDEX_MIN");
    ix_unlink_all();
    PASS();
}

/* The domain scenarios that reopen, extend, flush and build lookups, run
 * once more with every symfile indexed. */
static test_result_t test_domain_index_scenarios(void) {
    setenv("RAY_SYM_INDEX_MIN", "0", 1);
    test_result_t (*const runs[])(void) = {
        test_domain_open_basic, test_domain_raw_pin, test_domain_extend_reopen_flat,
        test_domain_extend_after_flush, test_domain_flush_append,
        test_domain_flush_append_in_place, test_domain_torn_append,
        test_domain_append_during_map, test_domain_append_before_map, test_domain_held_torn_tail,
        test_domain_open_position0_validation, test_domain_intern_batch,
    };
    for (size_t k = 0; k < sizeof runs / sizeof runs[0]; k++) {
        test_result_t r = runs[k]();
        if (r.status != TEST_PASS) { unsetenv("RAY_SYM_INDEX_MIN"); unlink(TMP_IX_PATH); return r; }
    }
    unsetenv("RAY_SYM_INDEX_MIN");
    unlink(TMP_IX_PATH);
    PASS();
}


const test_entry_t domain_entries[] = {
    { "domain/index_build_and_use",     test_domain_index_build_and_use,     domain_setup, domain_teardown },
    { "domain/index_long_strings",      test_domain_index_long_strings,      domain_setup, domain_teardown },
    { "domain/index_identity",          test_domain_index_identity,          domain_setup, domain_teardown },
    { "domain/index_rejects_bad",       test_domain_index_rejects_bad,       domain_setup, domain_teardown },
    { "domain/index_len_skips_record",   test_domain_index_len_skips_record,   domain_setup, domain_teardown },
    { "domain/index_cold_long_no_headers", test_domain_index_cold_long_no_headers, domain_setup, domain_teardown },
    { "domain/index_cold_len_no_bytes",  test_domain_index_cold_len_no_bytes,  domain_setup, domain_teardown },
    { "domain/index_append_unindexed",  test_domain_index_append_unindexed,  domain_setup, domain_teardown },
    { "domain/index_truncated_fails",   test_domain_index_truncated_fails,   domain_setup, domain_teardown },
    { "domain/index_writers",           test_domain_index_writers,           domain_setup, domain_teardown },
    { "domain/index_refresh_in_place",  test_domain_index_refresh_in_place,  domain_setup, domain_teardown },
    { "domain/index_new_file_removes",  test_domain_index_new_file_removes,  domain_setup, domain_teardown },
    { "domain/index_extend_prefix",     test_domain_index_extend_prefix,     domain_setup, domain_teardown },
    { "domain/inplace_rewrite",         test_domain_inplace_rewrite,         domain_setup, domain_teardown },
    { "domain/ixh_sidecar",             test_domain_ixh_sidecar,             domain_setup, domain_teardown },
    { "domain/ixh_lazy",                test_domain_ixh_lazy,                domain_setup, domain_teardown },
    { "domain/ixh_other_image",         test_domain_ixh_other_image,         domain_setup, domain_teardown },
    { "domain/ixh_append",              test_domain_ixh_append,              domain_setup, domain_teardown },
    { "domain/ixh_held",                test_domain_ixh_held,                domain_setup, domain_teardown },
    { "domain/ixh_stale_open",          test_domain_ixh_stale_open,          domain_setup, domain_teardown },
    { "domain/index_scenarios",         test_domain_index_scenarios,         domain_setup, domain_teardown },
    { "domain/private", test_domain_private, domain_setup, domain_teardown },
    { "domain/flush_append", test_domain_flush_append, domain_setup, domain_teardown },
    { "domain/flush_append_in_place", test_domain_flush_append_in_place, domain_setup, domain_teardown },
    { "domain/torn_append", test_domain_torn_append, domain_setup, domain_teardown },
    { "domain/append_during_map", test_domain_append_during_map, domain_setup, domain_teardown },
    { "domain/append_before_map", test_domain_append_before_map, domain_setup, domain_teardown },
    { "domain/held_torn_tail", test_domain_held_torn_tail, domain_setup, domain_teardown },
    { "domain/append_sync_order", test_domain_append_sync_order, domain_setup, domain_teardown },
    { "domain/preload_on_need", test_domain_preload_on_need, domain_setup, domain_teardown },
    { "domain/preload_readers", test_domain_preload_readers, domain_rt_setup, domain_rt_teardown },
    { "domain/preload_cancel", test_domain_preload_cancel, domain_rt_setup, domain_rt_teardown },
    { "domain/preload_named", test_domain_preload_named, domain_rt_setup, domain_rt_teardown },
    { "domain/preload_named_room", test_domain_preload_named_room, domain_rt_setup, domain_rt_teardown },
    { "domain/preload_named_shared", test_domain_preload_named_shared, domain_rt_setup, domain_rt_teardown },
    { "domain/preload_named_fused", test_domain_preload_named_fused, domain_rt_setup, domain_rt_teardown },
    { "domain/compress_torn_tail", test_domain_compress_torn_tail, domain_setup, domain_teardown },
    { "domain/compress_cancel", test_domain_compress_cancel, domain_setup, domain_zc_teardown },
    { "domain/rt_asks_reset", test_domain_rt_asks_reset, domain_setup, domain_teardown },
    { "domain/runtime_ids_cells", test_domain_runtime_ids_cells, domain_setup, domain_teardown },
    { "domain/find_few_passes", test_domain_find_few_passes, domain_setup, domain_teardown },
    { "domain/append_failed", test_domain_append_failed, domain_setup, domain_teardown },
    { "domain/import_dict", test_domain_import_dict, domain_setup, domain_teardown },
    { "domain/import_dict_fds", test_domain_import_dict_fds, domain_setup, domain_teardown },
    { "domain/import_dict_many", test_domain_import_dict_many, domain_setup, domain_teardown },
    { "domain/import_dict_bound_map", test_domain_import_dict_bound_map, domain_setup, domain_teardown },
    { "domain/import_dict_reclaim", test_domain_import_dict_reclaim, domain_setup, domain_teardown },
    { "domain/import_dict_tags", test_domain_import_dict_tags, domain_setup, domain_teardown },
    { "domain/import_dict_reserve", test_domain_import_dict_reserve, domain_setup, domain_teardown },
    { "domain/import_write_past_size", test_domain_import_write_past_size, domain_setup, domain_teardown },
    { "domain/sk4_reserve_kept_freed", test_domain_sk4_reserve_kept_freed, domain_setup, domain_teardown },
    { "domain/runtime_identity",        test_domain_runtime_identity,        domain_setup, domain_teardown },
    { "domain/runtime_delegation",      test_domain_runtime_delegation,      domain_setup, domain_teardown },
    { "domain/vec_new_attach",          test_domain_vec_new_attach,          domain_setup, domain_teardown },
    { "domain/append_growth_cow",       test_domain_append_growth_and_cow,   domain_setup, domain_teardown },
    { "domain/slice_accessor",          test_domain_slice_accessor,          domain_setup, domain_teardown },
    { "domain/concat_attach",           test_domain_concat_attach,           domain_setup, domain_teardown },
    { "domain/serde_roundtrip",         test_domain_serde_roundtrip,         domain_setup, domain_teardown },
    { "domain/col_save_load_mmap",      test_domain_col_save_load_mmap,      domain_setup, domain_teardown },
    { "domain/open_basic",              test_domain_open_basic,              domain_setup, domain_teardown },
    { "domain/create_flush_concurrent", test_domain_create_flush_concurrent, domain_setup, domain_teardown },
    { "domain/survives_heap_recycle",   test_domain_survives_heap_recycle,   NULL, NULL },
    { "domain/open_identity_release",   test_domain_open_identity_and_release, domain_setup, domain_teardown },
    { "domain/vec_cell_runtime_equiv",  test_domain_vec_cell_runtime_equiv,  domain_setup, domain_teardown },
    { "domain/vec_lookup_hit_miss",     test_domain_vec_lookup_hit_miss,     domain_setup, domain_teardown },
    { "domain/adopt_domain_refcount",   test_domain_adopt_domain_refcount,   domain_setup, domain_teardown },
    { "domain/pivot_index_adopts",      test_domain_pivot_index_adopts,      domain_rt_setup, domain_rt_teardown },
    { "domain/query_upsert_key_lookup", test_domain_query_upsert_key_lookup, domain_rt_setup, domain_rt_teardown },
    { "domain/query_insert_reexpress",  test_domain_query_insert_cell_reexpress, domain_rt_setup, domain_rt_teardown },
    { "domain/gather_adopts_domain",    test_domain_gather_adopts_domain,    domain_rt_setup, domain_rt_teardown },
    { "domain/group_by_adopts_domain",  test_domain_group_by_adopts_domain,  domain_rt_setup, domain_rt_teardown },
    { "domain/r7_eq_fast_path",         test_domain_r7_eq_fast_path,         domain_rt_setup, domain_rt_teardown },
    { "domain/sort_upper_resolve",      test_domain_sort_and_upper_resolve_domain, domain_rt_setup, domain_rt_teardown },
    { "domain/serde_sym_file_domain",   test_domain_serde_sym_file_domain,   domain_rt_setup, domain_rt_teardown },
    { "domain/join_across_domains",     test_domain_join_across_domains,     domain_rt_setup, domain_rt_teardown },
    { "domain/asof_join_across_domains", test_domain_asof_join_across_domains, domain_rt_setup, domain_rt_teardown },
    { "domain/parted_flatten_adopts",   test_domain_parted_flatten_adopts,   domain_rt_setup, domain_rt_teardown },
    { "domain/str_eager_lockfree",      test_domain_str_eager_lockfree,      domain_setup, domain_teardown },
    { "domain/raw_pin",                 test_domain_raw_pin,                 domain_setup, domain_teardown },
    { "domain/extend_reopen_flat",      test_domain_extend_reopen_flat,      domain_setup, domain_teardown },
    { "domain/extend_after_flush",      test_domain_extend_after_flush,      domain_setup, domain_teardown },
    { "domain/extend_under_batch",      test_domain_extend_under_batch,      domain_setup, domain_teardown },
    { "domain/concat_text_nulls",       test_domain_concat_text_nulls,       domain_rt_setup, domain_rt_teardown },
    { "domain/runtime_lut",             test_domain_runtime_lut,             domain_rt_setup, domain_rt_teardown },
    { "domain/open_position0_validation", test_domain_open_position0_validation, domain_setup, domain_teardown },
    { "domain/intern_batch",            test_domain_intern_batch,            domain_setup, domain_teardown },
    { "domain/intern_batch_cancel",     test_domain_intern_batch_cancel,     domain_setup, domain_teardown },
    { "domain/intern_batch_concurrent", test_domain_intern_batch_concurrent, domain_setup, domain_teardown },
    { "domain/dict_upsert_file_keys",   test_domain_dict_upsert_file_keys,   domain_rt_setup, domain_rt_teardown },
    { NULL, NULL, NULL, NULL },
};
