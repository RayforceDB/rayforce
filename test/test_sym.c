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

#include "test.h"
#include <rayforce.h>
#include <rayforce.h>
#include "mem/heap.h"
#include "mem/arena.h"
#include "table/sym.h"
#include "store/col.h"
#include "lang/internal.h"
#include "ops/hash.h"
#include "store/serde.h"
#include "vec/vec.h"
#include "ops/glob.h"
#include "core/pool.h"
#include "core/platform.h"
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- Setup / Teardown -------------------------------------------------- */

static void sym_setup(void) {
    ray_heap_init();
    (void)ray_sym_init();
}

static void sym_teardown(void) {
    ray_sym_destroy();
    ray_heap_destroy();
}

/* ---- sym_init_destroy -------------------------------------------------- */

static test_result_t test_sym_init_destroy(void) {
    /* After init, count is 1 — sym 0 is reserved for the empty
     * string ("" interned at startup as the canonical "missing"
     * value for SYM columns). */
    TEST_ASSERT_EQ_U(ray_sym_count(), 1);
    /* Sym 0 must resolve to the empty string. */
    ray_t* s = ray_sym_str(0);
    TEST_ASSERT_NOT_NULL(s);
    TEST_ASSERT_EQ_U(ray_str_len(s), 0);

    PASS();
}

/* ---- sym_intern_basic -------------------------------------------------- */

static test_result_t test_sym_intern_basic(void) {
    int64_t id = ray_sym_intern("hello", 5);
    TEST_ASSERT((id) >= (1), "id >= 1 (sym 0 is reserved for empty)");
    TEST_ASSERT_EQ_U(ray_sym_count(), 2);

    PASS();
}

/* ---- sym_intern_duplicate ---------------------------------------------- */

static test_result_t test_sym_intern_duplicate(void) {
    int64_t id1 = ray_sym_intern("hello", 5);
    int64_t id2 = ray_sym_intern("hello", 5);
    TEST_ASSERT_EQ_I(id1, id2);
    TEST_ASSERT_EQ_U(ray_sym_count(), 2);  /* "" + "hello" */

    PASS();
}

/* ---- sym_find_existing ------------------------------------------------- */

static test_result_t test_sym_find_existing(void) {
    int64_t id = ray_sym_intern("world", 5);
    int64_t found = ray_sym_find("world", 5);
    TEST_ASSERT_EQ_I(found, id);

    PASS();
}

/* ---- sym_find_missing -------------------------------------------------- */

static test_result_t test_sym_find_missing(void) {
    int64_t found = ray_sym_find("nonexistent", 11);
    TEST_ASSERT_EQ_I(found, -1);

    PASS();
}

/* ---- sym_str_roundtrip ------------------------------------------------- */

static test_result_t test_sym_str_roundtrip(void) {
    int64_t id = ray_sym_intern("roundtrip", 9);
    TEST_ASSERT((id) >= (0), "id >= 0");

    ray_t* s = ray_sym_str(id);
    TEST_ASSERT_NOT_NULL(s);
    TEST_ASSERT_EQ_U(ray_str_len(s), 9);
    TEST_ASSERT_MEM_EQ(9, ray_str_ptr(s), "roundtrip");

    PASS();
}

/* ---- sym_count --------------------------------------------------------- */

static test_result_t test_sym_count(void) {
    /* Init reserves sym 0 for the empty string, so count starts at 1. */
    TEST_ASSERT_EQ_U(ray_sym_count(), 1);

    ray_sym_intern("a", 1);
    TEST_ASSERT_EQ_U(ray_sym_count(), 2);

    ray_sym_intern("b", 1);
    TEST_ASSERT_EQ_U(ray_sym_count(), 3);

    ray_sym_intern("c", 1);
    TEST_ASSERT_EQ_U(ray_sym_count(), 4);

    /* Duplicate should not increase count */
    ray_sym_intern("a", 1);
    TEST_ASSERT_EQ_U(ray_sym_count(), 4);

    PASS();
}

/* ---- sym_many ---------------------------------------------------------- */

static test_result_t test_sym_many(void) {
    /* Intern 1000 unique symbols */
    int64_t ids[1000];
    char buf[32];
    for (int i = 0; i < 1000; i++) {
        int len = snprintf(buf, sizeof(buf), "sym_%d", i);
        ids[i] = ray_sym_intern(buf, (size_t)len);
        TEST_ASSERT((ids[i]) >= (0), "ids[i] >= 0");
    }

    TEST_ASSERT_EQ_U(ray_sym_count(), 1001);  /* "" + 1000 */

    /* Verify all are distinct IDs */
    for (int i = 0; i < 1000; i++) {
        for (int j = i + 1; j < 1000; j++) {
            TEST_ASSERT((ids[i]) != (ids[j]), "ids[i] != ids[j]");
        }
    }

    /* Verify all are retrievable with correct strings */
    for (int i = 0; i < 1000; i++) {
        int len = snprintf(buf, sizeof(buf), "sym_%d", i);
        ray_t* s = ray_sym_str(ids[i]);
        TEST_ASSERT_NOT_NULL(s);
        TEST_ASSERT_EQ_U(ray_str_len(s), (size_t)len);
        TEST_ASSERT_MEM_EQ((size_t)len, ray_str_ptr(s), buf);
    }

    /* Re-interning should return same IDs */
    for (int i = 0; i < 1000; i++) {
        int len = snprintf(buf, sizeof(buf), "sym_%d", i);
        int64_t id2 = ray_sym_intern(buf, (size_t)len);
        TEST_ASSERT_EQ_I(id2, ids[i]);
    }

    TEST_ASSERT_EQ_U(ray_sym_count(), 1001);  /* "" + 1000 */

    PASS();
}

/* ---- sym_bulk: intern 100K symbols and verify none are lost ------------ */

static test_result_t test_sym_bulk(void) {
    #define BULK_N 100000

    /* Pre-reserve capacity (tests ray_sym_ensure_cap) */
    bool cap_ok = ray_sym_ensure_cap(BULK_N);
    TEST_ASSERT_TRUE(cap_ok);

    /* Intern 100K unique symbols */
    char buf[32];
    for (int i = 0; i < BULK_N; i++) {
        int len = snprintf(buf, sizeof(buf), "bulk_%06d", i);
        int64_t id = ray_sym_intern(buf, (size_t)len);
        TEST_ASSERT((id) >= (0), "id >= 0");
    }

    TEST_ASSERT_EQ_U(ray_sym_count(), BULK_N + 1);  /* "" + BULK_N */

    /* Verify every symbol is retrievable with correct string */
    for (int i = 0; i < BULK_N; i++) {
        int len = snprintf(buf, sizeof(buf), "bulk_%06d", i);
        int64_t id = ray_sym_find(buf, (size_t)len);
        TEST_ASSERT((id) >= (0), "id >= 0");
        ray_t* s = ray_sym_str(id);
        TEST_ASSERT_NOT_NULL(s);
        TEST_ASSERT_EQ_U(ray_str_len(s), (size_t)len);
        TEST_ASSERT_MEM_EQ((size_t)len, ray_str_ptr(s), buf);
    }

    /* Re-interning must return same IDs (idempotent) */
    for (int i = 0; i < BULK_N; i++) {
        int len = snprintf(buf, sizeof(buf), "bulk_%06d", i);
        int64_t id1 = ray_sym_find(buf, (size_t)len);
        int64_t id2 = ray_sym_intern(buf, (size_t)len);
        TEST_ASSERT_EQ_I(id1, id2);
    }

    TEST_ASSERT_EQ_U(ray_sym_count(), BULK_N + 1);  /* "" + BULK_N */

    #undef BULK_N
    PASS();
}

/* ---- sym_save_load_roundtrip ------------------------------------------- */

static test_result_t test_sym_save_load_roundtrip(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_roundtrip.sym");

    /* Intern some symbols */
    int64_t id_hello = ray_sym_intern("hello", 5);
    int64_t id_world = ray_sym_intern("world", 5);
    int64_t id_foo   = ray_sym_intern("foo", 3);
    TEST_ASSERT((id_hello) >= (0), "id_hello >= 0");
    TEST_ASSERT((id_world) >= (0), "id_world >= 0");
    TEST_ASSERT((id_foo) >= (0), "id_foo >= 0");
    TEST_ASSERT_EQ_U(ray_sym_count(), 4);  /* "" + hello + world + foo */

    /* Save */
    ray_err_t err = ray_sym_save(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Destroy and re-init sym table */
    ray_sym_destroy();
    (void)ray_sym_init();
    TEST_ASSERT_EQ_U(ray_sym_count(), 1);  /* fresh init: just "" */

    /* Load */
    err = ray_sym_load(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);
    TEST_ASSERT_EQ_U(ray_sym_count(), 4);

    /* Verify all strings match */
    ray_t* s0 = ray_sym_str(id_hello);
    TEST_ASSERT_NOT_NULL(s0);
    TEST_ASSERT_EQ_U(ray_str_len(s0), 5);
    TEST_ASSERT_MEM_EQ(5, ray_str_ptr(s0), "hello");

    ray_t* s1 = ray_sym_str(id_world);
    TEST_ASSERT_NOT_NULL(s1);
    TEST_ASSERT_EQ_U(ray_str_len(s1), 5);
    TEST_ASSERT_MEM_EQ(5, ray_str_ptr(s1), "world");

    ray_t* s2 = ray_sym_str(id_foo);
    TEST_ASSERT_NOT_NULL(s2);
    TEST_ASSERT_EQ_U(ray_str_len(s2), 3);
    TEST_ASSERT_MEM_EQ(3, ray_str_ptr(s2), "foo");

    /* Cleanup */
    remove(sym_path);
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(lk_path);

    PASS();
}

/* ---- sym_save_rewrite_stable_ids --------------------------------------- */

/* Snapshot semantics: every ray_sym_save rewrites the file whole; ids are
 * stable across repeated save/load cycles because the table itself is
 * append-only (a later snapshot is always a superset of an earlier one). */
static test_result_t test_sym_save_rewrite_stable_ids(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_append.sym");

    /* Intern initial batch */
    int64_t id_a = ray_sym_intern("alpha", 5);
    int64_t id_b = ray_sym_intern("beta", 4);
    TEST_ASSERT((id_a) >= (0), "id_a >= 0");
    TEST_ASSERT((id_b) >= (0), "id_b >= 0");

    /* First save */
    ray_err_t err = ray_sym_save(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Second save with no changes -> rewrites the same snapshot */
    err = ray_sym_save(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Intern more symbols */
    int64_t id_c = ray_sym_intern("gamma", 5);
    int64_t id_d = ray_sym_intern("delta", 5);
    TEST_ASSERT((id_c) >= (0), "id_c >= 0");
    TEST_ASSERT((id_d) >= (0), "id_d >= 0");

    /* Save again — the snapshot now includes the new entries */
    err = ray_sym_save(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Destroy and reload */
    ray_sym_destroy();
    (void)ray_sym_init();
    err = ray_sym_load(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);
    TEST_ASSERT_EQ_U(ray_sym_count(), 5);  /* "" + alpha + beta + gamma + delta */

    /* Verify old IDs are stable */
    ray_t* sa = ray_sym_str(id_a);
    TEST_ASSERT_NOT_NULL(sa);
    TEST_ASSERT_MEM_EQ(5, ray_str_ptr(sa), "alpha");

    ray_t* sb = ray_sym_str(id_b);
    TEST_ASSERT_NOT_NULL(sb);
    TEST_ASSERT_MEM_EQ(4, ray_str_ptr(sb), "beta");

    /* Verify new IDs are present */
    ray_t* sc = ray_sym_str(id_c);
    TEST_ASSERT_NOT_NULL(sc);
    TEST_ASSERT_MEM_EQ(5, ray_str_ptr(sc), "gamma");

    ray_t* sd = ray_sym_str(id_d);
    TEST_ASSERT_NOT_NULL(sd);
    TEST_ASSERT_MEM_EQ(5, ray_str_ptr(sd), "delta");

    /* Cleanup */
    remove(sym_path);
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(lk_path);

    PASS();
}

/* ---- sym_load_corrupt -------------------------------------------------- */

static test_result_t test_sym_load_corrupt(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_corrupt.sym");

    /* Write garbage data */
    FILE* f = fopen(sym_path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    const char garbage[] = "this is not a valid sym file";
    fwrite(garbage, 1, sizeof(garbage), f);
    fclose(f);

    /* Load should fail with corrupt */
    ray_err_t err = ray_sym_load(sym_path);
    TEST_ASSERT((err) != (RAY_OK), "err != RAY_OK");

    /* Count unchanged */
    TEST_ASSERT_EQ_U(ray_sym_count(), 1);  /* "" only */

    /* Cleanup */
    remove(sym_path);
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(lk_path);

    PASS();
}

/* ---- sym_load_truncated ------------------------------------------------ */

static test_result_t test_sym_load_truncated(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_trunc.sym");

    /* Intern and save valid sym file */
    ray_sym_intern("abc", 3);
    ray_sym_intern("def", 3);
    ray_err_t err = ray_sym_save(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Truncate the file to 2 bytes */
    FILE* f = fopen(sym_path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fwrite("AB", 1, 2, f);
    fclose(f);

    /* Destroy and re-init */
    ray_sym_destroy();
    (void)ray_sym_init();

    /* Load should fail */
    err = ray_sym_load(sym_path);
    TEST_ASSERT((err) != (RAY_OK), "err != RAY_OK");
    TEST_ASSERT_EQ_U(ray_sym_count(), 1);  /* "" only */

    /* Cleanup */
    remove(sym_path);
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(lk_path);

    PASS();
}

/* A file mapped lazily whose first names differ from the ids already in
 * memory is refused, and it leaves the table as it was: the count stays, so
 * a save (which settles every id below the count) still finishes. */
static test_result_t test_sym_load_lazy_mismatch(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_lazy_mismatch.sym");
    const char* out_path = ray_test_tmp("/tmp/test_sym_lazy_mismatch_out.sym");
    for (int i = 0; i < 300; i++) {
        char nm[32];
        int n = snprintf(nm, sizeof nm, "lazy_file_%d", i);
        (void)ray_sym_intern(nm, (size_t)n);
    }
    TEST_ASSERT_EQ_I(ray_sym_save(sym_path), RAY_OK);
    ray_sym_destroy();
    (void)ray_sym_init();
    int64_t other = ray_sym_intern("not_in_the_file", 15);
    TEST_ASSERT_EQ_I(other, 1);

    ray_sym_test_set_lazy_min_bytes(1);
    ray_err_t err = ray_sym_load(sym_path);
    ray_sym_test_set_lazy_min_bytes(0);
    TEST_ASSERT_EQ_I(err, RAY_ERR_CORRUPT);
    TEST_ASSERT_EQ_U(ray_sym_count(), 2);
    TEST_ASSERT_EQ_I(ray_sym_save(out_path), RAY_OK);
    TEST_ASSERT_EQ_I(ray_sym_find("not_in_the_file", 15), 1);

    remove(sym_path);
    remove(out_path);
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(lk_path);
    snprintf(lk_path, sizeof(lk_path), "%s.lk", out_path);
    remove(lk_path);
    PASS();
}

/* ---- sym_dotted -------------------------------------------------------- */

static test_result_t test_sym_dotted_detect(void) {
    int64_t flat_id = ray_sym_intern("foo", 3);
    TEST_ASSERT((flat_id) >= (0), "flat_id >= 0");
    TEST_ASSERT_FALSE(ray_sym_is_dotted(flat_id));

    int64_t dotted_id = ray_sym_intern("foo.bar", 7);
    TEST_ASSERT((dotted_id) >= (0), "dotted_id >= 0");
    TEST_ASSERT_TRUE(ray_sym_is_dotted(dotted_id));

    /* foo.bar is a distinct sym_id from foo */
    TEST_ASSERT((dotted_id) != (flat_id), "dotted_id != flat_id");

    PASS();
}

static test_result_t test_sym_dotted_segments(void) {
    int64_t id = ray_sym_intern("math.pi", 7);
    TEST_ASSERT((id) >= (0), "id >= 0");
    TEST_ASSERT_TRUE(ray_sym_is_dotted(id));

    const int64_t* segs = NULL;
    int n = ray_sym_segs(id, &segs);
    TEST_ASSERT_EQ_I(n, 2);
    TEST_ASSERT_NOT_NULL(segs);

    /* Each segment must itself be interned and resolvable */
    int64_t math_id = ray_sym_find("math", 4);
    int64_t pi_id   = ray_sym_find("pi",   2);
    TEST_ASSERT_EQ_I(math_id, segs[0]);
    TEST_ASSERT_EQ_I(pi_id, segs[1]);

    /* Segments themselves are plain names (not dotted) */
    TEST_ASSERT_FALSE(ray_sym_is_dotted(segs[0]));
    TEST_ASSERT_FALSE(ray_sym_is_dotted(segs[1]));

    PASS();
}

static test_result_t test_sym_dotted_triple(void) {
    int64_t id = ray_sym_intern("a.b.c", 5);
    TEST_ASSERT((id) >= (0), "id >= 0");
    TEST_ASSERT_TRUE(ray_sym_is_dotted(id));

    const int64_t* segs = NULL;
    int n = ray_sym_segs(id, &segs);
    TEST_ASSERT_EQ_I(n, 3);
    TEST_ASSERT_EQ_I(ray_sym_find("a", 1), segs[0]);
    TEST_ASSERT_EQ_I(ray_sym_find("b", 1), segs[1]);
    TEST_ASSERT_EQ_I(ray_sym_find("c", 1), segs[2]);

    PASS();
}

static test_result_t test_sym_dotted_idempotent(void) {
    int64_t id1 = ray_sym_intern("lib.util", 8);
    int64_t id2 = ray_sym_intern("lib.util", 8);
    TEST_ASSERT_EQ_I(id1, id2);
    TEST_ASSERT_TRUE(ray_sym_is_dotted(id1));

    const int64_t* segs1 = NULL;
    const int64_t* segs2 = NULL;
    int n1 = ray_sym_segs(id1, &segs1);
    int n2 = ray_sym_segs(id2, &segs2);
    TEST_ASSERT_EQ_I(n1, n2);
    /* Same symbol so the cached segment pointer should be identical too */
    TEST_ASSERT_EQ_PTR((void*)segs1, (void*)segs2);

    PASS();
}

static test_result_t test_sym_dotted_rejects_empty_segment(void) {
    /* Leading / trailing dot, or double-dot: the name still interns (a plain
     * symbol with '.' in it), but is_dotted stays false so env-lookup
     * doesn't try to split it. */
    int64_t id1 = ray_sym_intern(".foo", 4);
    int64_t id2 = ray_sym_intern("foo.", 4);
    int64_t id3 = ray_sym_intern("a..b", 4);
    TEST_ASSERT((id1) >= (0), "id1 >= 0");
    TEST_ASSERT((id2) >= (0), "id2 >= 0");
    TEST_ASSERT((id3) >= (0), "id3 >= 0");
    TEST_ASSERT_FALSE(ray_sym_is_dotted(id1));
    TEST_ASSERT_FALSE(ray_sym_is_dotted(id2));
    TEST_ASSERT_FALSE(ray_sym_is_dotted(id3));

    PASS();
}

/* ---- sym_bytes_upper_covers_sym_str_arena ------------------------------ */

/* Directly validates ray_sym_bytes_upper against the actual arena
 * consumption of sym_str_arena's allocation pattern for every length
 * in a wide range.  The previous formula returned `chars_block` for
 * len>=7 but sym_str_arena's ray_arena_alloc actually charges
 * 32 + chars_block — an off-by-32 under-reservation that could still
 * cause the atomic-intern commit phase to trip a new-chunk allocation
 * and fail.  A regression would cause this test to fail for the first
 * long length (len=7) where actual > predicted.
 *
 * The test mirrors sym_str_arena's allocation pattern from sym.c:
 * short names (len<7) call ray_arena_alloc(_, 0); long names call
 * ray_arena_alloc(_, chars_block) where chars_block = ALIGN(32+len+1). */
static test_result_t test_sym_bytes_upper_covers_arena(void) {
    /* Local arena so we're isolated from g_sym's state. */
    ray_arena_t* a = ray_arena_new(1024 * 1024);
    TEST_ASSERT_NOT_NULL(a);

    for (size_t len = 0; len <= 128; len++) {
        size_t before = ray_arena_total_used(a);
        ray_t* v;
        if (len < 7) {
            v = ray_arena_alloc(a, 0);
        } else {
            size_t chars_block = ((size_t)32 + len + 1 + 31) & ~(size_t)31;
            v = ray_arena_alloc(a, chars_block);
        }
        TEST_ASSERT_NOT_NULL(v);
        size_t after = ray_arena_total_used(a);

        size_t actual    = after - before;
        size_t predicted = ray_sym_bytes_upper(len);
        /* Invariant: predicted must be a safe upper bound. */
        if (actual > predicted) {
            fprintf(stderr,
                "ray_sym_bytes_upper(%zu) = %zu but arena consumed %zu bytes\n",
                len, predicted, actual);
            FAIL("explicit MUNIT_FAIL");
        }
    }

    ray_arena_destroy(a);
    PASS();
}

/* ---- sym_intern_long_segments ------------------------------------------ */

/* Exercises the long-string arena path (segment name length >= 7) for
 * every commit inside a dotted intern.  sym_str_arena takes a different
 * allocation branch for names >= 7 bytes (fused CHAR+STR block) and the
 * pre-reservation formula has to account for the ARENA_ALIGN_UP(32 +
 * nbytes) overhead that ray_arena_alloc charges for each block —
 * previously under-reserved by 32 bytes per long string, so phase C
 * could trigger a new-chunk allocation and fail mid-commit.  Many deep
 * paths with long segments stress that repeatedly. */
static test_result_t test_sym_intern_long_segments(void) {
    /* 5-segment path, every segment >=7 bytes: forces the long-string
     * path for main + all segments in one atomic commit. */
    const char* name =
        "configuration.database.primary.connection.timeout_seconds";
    size_t len = strlen(name);
    int64_t id = ray_sym_intern(name, len);
    TEST_ASSERT((id) >= (0), "id >= 0");
    TEST_ASSERT_TRUE(ray_sym_is_dotted(id));

    const int64_t* segs = NULL;
    int n = ray_sym_segs(id, &segs);
    TEST_ASSERT_EQ_I(n, 5);
    TEST_ASSERT_EQ_I(ray_sym_find("configuration",    13), segs[0]);
    TEST_ASSERT_EQ_I(ray_sym_find("database",          8), segs[1]);
    TEST_ASSERT_EQ_I(ray_sym_find("primary",           7), segs[2]);
    TEST_ASSERT_EQ_I(ray_sym_find("connection",       10), segs[3]);
    TEST_ASSERT_EQ_I(ray_sym_find("timeout_seconds",  15), segs[4]);

    /* Repeat with a second long path that overlaps the first on one
     * segment to confirm re-use works under the atomic commit. */
    int64_t id2 = ray_sym_intern("configuration.logging.destination", 33);
    TEST_ASSERT((id2) >= (0), "id2 >= 0");
    TEST_ASSERT_TRUE(ray_sym_is_dotted(id2));
    segs = NULL;
    n = ray_sym_segs(id2, &segs);
    TEST_ASSERT_EQ_I(n, 3);
    TEST_ASSERT_EQ_I(segs[0], ray_sym_find("configuration",  13));

    PASS();
}

/* ---- sym_intern_atomic_no_orphans -------------------------------------- */

/* Interning a dotted name must commit the main sym BEFORE (or at least
 * in lockstep with) its segment syms — we must never observe a state
 * where the segments exist but the main name does not.  Previously,
 * prep sub-interned segments eagerly and only then attempted the main
 * commit; a failure between those steps would leave the segments as
 * orphans on the sym table.  The three-phase intern closes that gap:
 * all commits happen under a reservation that guarantees success. */
static test_result_t test_sym_intern_atomic_no_orphans(void) {
    /* Fresh table: no segments or main name yet. */
    TEST_ASSERT_EQ_I(ray_sym_find("cfg",      3), -1);
    TEST_ASSERT_EQ_I(ray_sym_find("host",     4), -1);
    TEST_ASSERT_EQ_I(ray_sym_find("cfg.host", 8), -1);

    /* Intern the dotted name.  After success, main + both segments exist
     * AND are linked through the segments cache. */
    int64_t id = ray_sym_intern("cfg.host", 8);
    TEST_ASSERT((id) >= (0), "id >= 0");

    int64_t host_id = ray_sym_find("host", 4);
    int64_t cfg_id  = ray_sym_find("cfg",  3);
    TEST_ASSERT((host_id) >= (0), "host_id >= 0");
    TEST_ASSERT((cfg_id) >= (0), "cfg_id >= 0");

    TEST_ASSERT_TRUE(ray_sym_is_dotted(id));
    const int64_t* segs = NULL;
    int n = ray_sym_segs(id, &segs);
    TEST_ASSERT_EQ_I(n, 2);
    TEST_ASSERT_EQ_I(segs[0], cfg_id);
    TEST_ASSERT_EQ_I(segs[1], host_id);

    /* Segments are marked as plain (scanned bit set, dotted bit clear). */
    TEST_ASSERT_FALSE(ray_sym_is_dotted(cfg_id));
    TEST_ASSERT_FALSE(ray_sym_is_dotted(host_id));

    /* Re-interning reuses the same ids — no duplicate commits. */
    TEST_ASSERT_EQ_I(ray_sym_intern("cfg.host", 8), id);
    TEST_ASSERT_EQ_I(ray_sym_intern("cfg",      3), cfg_id);
    TEST_ASSERT_EQ_I(ray_sym_intern("host",     4), host_id);

    PASS();
}

/* ---- sym_intern_atomic_cache ------------------------------------------- */

/* Invariant: if ray_sym_intern returns a valid id, the dotted/scanned
 * metadata for that id is already consistent with the name's structure.
 * If we ever regress to committing the sym first and caching after (a la
 * the previous "sym_intern_nolock_noseg then sym_cache_segments" split),
 * env_set/env_get would silently take the flat path for a dotted name
 * during the window before caching ran.  This test locks that shut. */
static test_result_t test_sym_intern_atomic_cache(void) {
    /* Dotted name: is_dotted + segments must be populated on return. */
    int64_t id = ray_sym_intern("ns.leaf", 7);
    TEST_ASSERT((id) >= (0), "id >= 0");
    TEST_ASSERT_TRUE(ray_sym_is_dotted(id));
    const int64_t* segs = NULL;
    int n = ray_sym_segs(id, &segs);
    TEST_ASSERT_EQ_I(n, 2);
    TEST_ASSERT_EQ_I(ray_sym_find("ns",   2), segs[0]);
    TEST_ASSERT_EQ_I(ray_sym_find("leaf", 4), segs[1]);

    /* Plain name: is_dotted is false immediately, segments empty. */
    int64_t pid = ray_sym_intern("plain_thing", 11);
    TEST_ASSERT((pid) >= (0), "pid >= 0");
    TEST_ASSERT_FALSE(ray_sym_is_dotted(pid));
    segs = NULL;
    TEST_ASSERT_EQ_I(ray_sym_segs(pid, &segs), 0);

    /* Deep path: all segments interned, all visible. */
    int64_t d = ray_sym_intern("a.b.c.d.e", 9);
    TEST_ASSERT((d) >= (0), "d >= 0");
    TEST_ASSERT_TRUE(ray_sym_is_dotted(d));
    segs = NULL;
    TEST_ASSERT_EQ_I(ray_sym_segs(d, &segs), 5);

    PASS();
}

/* ---- sym_dotted_reintern_retries_cache --------------------------------- */

/* If the very first intern of a dotted name fails to cache its segments
 * (e.g. transient arena OOM), the next intern of the same name must
 * retry the cache — otherwise a momentary OOM would permanently strip
 * the dotted semantics from that sym.  We simulate "first intern didn't
 * cache" with ray_sym_intern_no_split, then verify the normal intern
 * path picks up the missing cache. */
static test_result_t test_sym_dotted_reintern_retries_cache(void) {
    /* Seed the table with a dotted sym via the no-split path — this is
     * exactly the in-memory state after a transient cache failure:
     * the sym exists but its dotted bit is clear. */
    int64_t id = ray_sym_intern_no_split("math.pi", 7);
    TEST_ASSERT((id) >= (0), "id >= 0");
    TEST_ASSERT_FALSE(ray_sym_is_dotted(id));

    /* Re-intern through the normal path.  Must return the same id AND
     * retroactively populate the segment cache. */
    int64_t id2 = ray_sym_intern("math.pi", 7);
    TEST_ASSERT_EQ_I(id2, id);
    TEST_ASSERT_TRUE(ray_sym_is_dotted(id));

    const int64_t* segs = NULL;
    int n = ray_sym_segs(id, &segs);
    TEST_ASSERT_EQ_I(n, 2);
    TEST_ASSERT_EQ_I(ray_sym_find("math", 4), segs[0]);
    TEST_ASSERT_EQ_I(ray_sym_find("pi",   2), segs[1]);

    PASS();
}

/* A segment that repeats in a dotted name is one symbol: every copy in the
 * segment list carries the id the plain name interns to. */
static test_result_t test_sym_dotted_repeat_segment(void) {
    const int64_t* segs = NULL;

    uint32_t n0 = ray_sym_count();
    int64_t id = ray_sym_intern("zq.zq", 5);
    TEST_ASSERT((id) >= (0), "id >= 0");
    TEST_ASSERT_EQ_U(ray_sym_count(), n0 + 2);
    TEST_ASSERT_EQ_I(ray_sym_segs(id, &segs), 2);
    TEST_ASSERT_EQ_I(segs[0], segs[1]);
    TEST_ASSERT_EQ_I(ray_sym_intern("zq", 2), segs[0]);
    TEST_ASSERT_EQ_U(ray_sym_count(), n0 + 2);

    n0 = ray_sym_count();
    id = ray_sym_intern("a.a.a", 5);
    TEST_ASSERT_EQ_U(ray_sym_count(), n0 + 2);
    TEST_ASSERT_EQ_I(ray_sym_segs(id, &segs), 3);
    TEST_ASSERT_EQ_I(segs[0], segs[1]);
    TEST_ASSERT_EQ_I(segs[0], segs[2]);
    TEST_ASSERT_EQ_I(ray_sym_find("a", 1), segs[0]);

    n0 = ray_sym_count();
    id = ray_sym_intern("x.y.x", 5);
    TEST_ASSERT_EQ_U(ray_sym_count(), n0 + 3);
    TEST_ASSERT_EQ_I(ray_sym_segs(id, &segs), 3);
    TEST_ASSERT_EQ_I(segs[0], segs[2]);
    TEST_ASSERT((segs[0]) != (segs[1]), "segs[0] != segs[1]");
    TEST_ASSERT_EQ_I(ray_sym_find("x", 1), segs[0]);

    /* The head exists, the repeated segment is new. */
    int64_t p = ray_sym_intern("p", 1);
    n0 = ray_sym_count();
    id = ray_sym_intern("p.r.r", 5);
    TEST_ASSERT_EQ_U(ray_sym_count(), n0 + 2);
    TEST_ASSERT_EQ_I(ray_sym_segs(id, &segs), 3);
    TEST_ASSERT_EQ_I(segs[0], p);
    TEST_ASSERT_EQ_I(segs[1], segs[2]);
    TEST_ASSERT_EQ_I(ray_sym_find("r", 1), segs[1]);

    PASS();
}

/* The same for a name interned without its segments, which get built later:
 * by ray_sym_rebuild_segments, or by the next intern of the name. */
static test_result_t test_sym_cache_segs_repeat_segment(void) {
    const int64_t* segs = NULL;

    int64_t id = ray_sym_intern_no_split("rr.rr", 5);
    TEST_ASSERT((id) >= (0), "id >= 0");
    uint32_t n0 = ray_sym_count();
    TEST_ASSERT_EQ_I(ray_sym_rebuild_segments(), RAY_OK);
    TEST_ASSERT_EQ_U(ray_sym_count(), n0 + 1);
    TEST_ASSERT_EQ_I(ray_sym_segs(id, &segs), 2);
    TEST_ASSERT_EQ_I(segs[0], segs[1]);
    TEST_ASSERT_EQ_I(ray_sym_find("rr", 2), segs[0]);

    id = ray_sym_intern_no_split("ss.ss.ss", 8);
    TEST_ASSERT((id) >= (0), "id >= 0");
    n0 = ray_sym_count();
    TEST_ASSERT_EQ_I(ray_sym_intern("ss.ss.ss", 8), id);
    TEST_ASSERT_EQ_U(ray_sym_count(), n0 + 1);
    TEST_ASSERT_EQ_I(ray_sym_segs(id, &segs), 3);
    TEST_ASSERT_EQ_I(segs[0], segs[1]);
    TEST_ASSERT_EQ_I(segs[0], segs[2]);
    TEST_ASSERT_EQ_I(ray_sym_find("ss", 2), segs[0]);

    PASS();
}

/* A saved dictionary holds each string once, so it loads back. */
static test_result_t test_sym_save_load_repeat_segment(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_repeat_segment.sym");
    remove(sym_path);
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(lk_path);

    int64_t id = ray_sym_intern("tt.tt", 5);
    TEST_ASSERT((id) >= (0), "id >= 0");
    uint32_t n = ray_sym_count();
    TEST_ASSERT_EQ_I(ray_sym_save(sym_path), RAY_OK);

    ray_sym_destroy();
    (void)ray_sym_init();
    TEST_ASSERT_EQ_I(ray_sym_load(sym_path), RAY_OK);
    TEST_ASSERT_EQ_U(ray_sym_count(), n);
    TEST_ASSERT_EQ_I(ray_sym_find("tt.tt", 5), id);
    const int64_t* segs = NULL;
    TEST_ASSERT_EQ_I(ray_sym_segs(id, &segs), 2);
    TEST_ASSERT_EQ_I(segs[0], segs[1]);
    TEST_ASSERT_EQ_I(ray_sym_find("tt", 2), segs[0]);

    remove(sym_path);
    remove(lk_path);
    PASS();
}

/* ---- sym_rebuild_segments_contract ------------------------------------- */

/* Direct-call contract for ray_sym_rebuild_segments: returns RAY_OK on
 * success, is idempotent, and populates the dotted cache for entries
 * created via the no-split variant (which is what the persistence paths
 * use internally). */
static test_result_t test_sym_rebuild_segments_contract(void) {
    /* Empty table: rebuild is a no-op but still OK. */
    TEST_ASSERT_EQ_I(ray_sym_rebuild_segments(), RAY_OK);

    /* Insert a dotted name via the no-split path: segments are NOT cached
     * until rebuild runs. */
    int64_t id = ray_sym_intern_no_split("alpha.beta", 10);
    TEST_ASSERT((id) >= (0), "id >= 0");
    TEST_ASSERT_FALSE(ray_sym_is_dotted(id));   /* not yet cached */

    /* Rebuild: cache populated, succeeds. */
    TEST_ASSERT_EQ_I(ray_sym_rebuild_segments(), RAY_OK);
    TEST_ASSERT_TRUE(ray_sym_is_dotted(id));

    /* Idempotent: second call is still OK, doesn't re-cache. */
    const int64_t* segs1 = NULL;
    int n1 = ray_sym_segs(id, &segs1);
    TEST_ASSERT_EQ_I(ray_sym_rebuild_segments(), RAY_OK);
    const int64_t* segs2 = NULL;
    int n2 = ray_sym_segs(id, &segs2);
    TEST_ASSERT_EQ_I(n1, n2);
    TEST_ASSERT_EQ_PTR((void*)segs1, (void*)segs2);  /* same cached array */

    PASS();
}

/* ---- sym_load_legacy_dotted -------------------------------------------- */

/* Pre-feature sym files can contain dotted names like "user.name" (a CSV
 * column, a sym literal, etc.) *without* accompanying segment entries
 * because the old interner didn't split on '.'.  Loading must still
 * succeed: segment sub-interning during load would otherwise shift
 * subsequent disk positions and trip the id==pos check. */
static test_result_t test_sym_load_legacy_dotted(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_legacy_dotted.sym");
    remove(sym_path);
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(lk_path);

    /* Build a file-on-disk that contains ["", "alice", "user.name",
     * "charlie"] — id 0 is the reserved empty sym; the dotted name has
     * no "user" or "name" entries following it.  Temporarily disable
     * segment caching by interning via direct RAY_LIST build. */
    ray_t* list = ray_list_new(4);
    TEST_ASSERT_NOT_NULL(list);
    ray_t* se = ray_str("", 0);
    ray_t* s0 = ray_str("alice", 5);
    ray_t* s1 = ray_str("user.name", 9);
    ray_t* s2 = ray_str("charlie", 7);
    list = ray_list_append(list, se); ray_release(se);
    list = ray_list_append(list, s0); ray_release(s0);
    list = ray_list_append(list, s1); ray_release(s1);
    list = ray_list_append(list, s2); ray_release(s2);
    TEST_ASSERT_NOT_NULL(list);
    TEST_ASSERT_FALSE(RAY_IS_ERR(list));
    ray_err_t err = ray_col_save(list, sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);
    ray_release(list);

    /* Load must succeed even though the file has a dotted name but no
     * segment entries.  The load should re-intern the four disk entries
     * at ids 0,1,2,3; then separately cache segment info for
     * "user.name", placing "user" and "name" at whatever transient ids
     * follow. */
    err = ray_sym_load(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    TEST_ASSERT_EQ_I(ray_sym_find("",          0), 0);
    TEST_ASSERT_EQ_I(ray_sym_find("alice",     5), 1);
    TEST_ASSERT_EQ_I(ray_sym_find("user.name", 9), 2);
    TEST_ASSERT_EQ_I(ray_sym_find("charlie",   7), 3);
    TEST_ASSERT_TRUE(ray_sym_is_dotted(2));

    const int64_t* segs = NULL;
    int n = ray_sym_segs(2, &segs);
    TEST_ASSERT_EQ_I(n, 2);
    TEST_ASSERT_EQ_I(ray_sym_find("user", 4), segs[0]);
    TEST_ASSERT_EQ_I(ray_sym_find("name", 4), segs[1]);

    remove(sym_path);
    remove(lk_path);
    PASS();
}

/* ---- sym_save_load_dotted ---------------------------------------------- */

/* Persistence must be stable across dotted names.  This exercises the
 * interaction between segment sub-interning and the disk-position ==
 * sym_id invariant that ray_sym_load/ray_sym_save rely on. */
static test_result_t test_sym_save_load_dotted(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_dotted.sym");
    remove(sym_path);
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(lk_path);

    /* Intern a mix of plain and dotted names.  The dotted name triggers
     * segment sub-interning, appending "alpha" + "beta" at further ids. */
    int64_t id_plain      = ray_sym_intern("plain_one", 9);
    int64_t id_dotted     = ray_sym_intern("alpha.beta", 10);
    int64_t id_after      = ray_sym_intern("plain_two", 9);
    TEST_ASSERT((id_plain) >= (0), "id_plain >= 0");
    TEST_ASSERT((id_dotted) >= (0), "id_dotted >= 0");
    TEST_ASSERT((id_after) >= (0), "id_after >= 0");
    TEST_ASSERT_TRUE(ray_sym_is_dotted(id_dotted));

    /* Persist */
    ray_err_t err = ray_sym_save(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Tear down and reload from disk */
    ray_sym_destroy();
    (void)ray_sym_init();
    TEST_ASSERT_EQ_U(ray_sym_count(), 1);  /* "" only */

    err = ray_sym_load(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Every pre-save sym_id must still resolve to its original string.
     * If load's segment sub-intern shifted ids, this is where it breaks. */
    ray_t* sp = ray_sym_str(id_plain);
    TEST_ASSERT_NOT_NULL(sp);
    TEST_ASSERT_EQ_U(ray_str_len(sp), 9);
    TEST_ASSERT_MEM_EQ(9, ray_str_ptr(sp), "plain_one");

    ray_t* sd = ray_sym_str(id_dotted);
    TEST_ASSERT_NOT_NULL(sd);
    TEST_ASSERT_EQ_U(ray_str_len(sd), 10);
    TEST_ASSERT_MEM_EQ(10, ray_str_ptr(sd), "alpha.beta");

    ray_t* sa = ray_sym_str(id_after);
    TEST_ASSERT_NOT_NULL(sa);
    TEST_ASSERT_EQ_U(ray_str_len(sa), 9);
    TEST_ASSERT_MEM_EQ(9, ray_str_ptr(sa), "plain_two");

    /* And the dotted metadata must be reconstructed — otherwise env lookup
     * of a dotted name restored from disk would silently fall back to a
     * flat scan and fail. */
    TEST_ASSERT_TRUE(ray_sym_is_dotted(id_dotted));
    const int64_t* segs = NULL;
    int n = ray_sym_segs(id_dotted, &segs);
    TEST_ASSERT_EQ_I(n, 2);
    TEST_ASSERT_NOT_NULL(segs);
    TEST_ASSERT_EQ_I(ray_sym_find("alpha", 5), segs[0]);
    TEST_ASSERT_EQ_I(ray_sym_find("beta", 4), segs[1]);

    /* Cleanup */
    remove(sym_path);
    remove(lk_path);
    PASS();
}

/* ---- sym_load_missing_file --------------------------------------------- */

static test_result_t test_sym_load_missing(void) {
    ray_err_t err = ray_sym_load(ray_test_tmp("/tmp/nonexistent_sym_file_xyz.sym"));
    TEST_ASSERT((err) != (RAY_OK), "err != RAY_OK");
    TEST_ASSERT_EQ_U(ray_sym_count(), 1);  /* "" only */

    PASS();
}

/* ---- ray_sym_name_fn (src/ops/strop.c) -------------------------------- */

/* Atom RAY_I64 (sym ID) → RAY_SYM atom: line 254-258 of strop.c. */
static test_result_t test_sym_name_fn_atom_i64(void) {
    int64_t id = (int64_t)ray_sym_intern("hello", 5);
    ray_t* in  = ray_i64(id);
    ray_t* out = ray_sym_name_fn(in);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->type, -RAY_SYM);
    TEST_ASSERT_EQ_I(out->i64, id);
    ray_release(out);
    ray_release(in);
    PASS();
}

/* Atom RAY_I64 with negative ID → domain error (line 255). */
static test_result_t test_sym_name_fn_atom_negative_id(void) {
    ray_t* in  = ray_i64(-1);
    ray_t* out = ray_sym_name_fn(in);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_TRUE(RAY_IS_ERR(out));
    ray_release(out);
    ray_release(in);
    PASS();
}

/* Atom RAY_I64 with out-of-range ID → domain error (line 255). */
static test_result_t test_sym_name_fn_atom_unknown_id(void) {
    /* sym IDs start at 0 — pick a large id that hasn't been interned. */
    ray_t* in  = ray_i64(99999);
    ray_t* out = ray_sym_name_fn(in);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_TRUE(RAY_IS_ERR(out));
    ray_release(out);
    ray_release(in);
    PASS();
}

/* Vector RAY_I64 of valid IDs → RAY_SYM vector (lines 259-273). */
static test_result_t test_sym_name_fn_vec_i64(void) {
    int64_t a = (int64_t)ray_sym_intern("foo", 3);
    int64_t b = (int64_t)ray_sym_intern("bar", 3);
    int64_t c = (int64_t)ray_sym_intern("baz", 3);
    int64_t ids[3] = { a, b, c };
    ray_t* in  = ray_vec_from_raw(RAY_I64, ids, 3);
    ray_t* out = ray_sym_name_fn(in);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->type, RAY_SYM);
    TEST_ASSERT_EQ_I(out->len, 3);
    ray_release(out);
    ray_release(in);
    PASS();
}

/* Vector RAY_I64 with one invalid ID → domain error (lines 263-265). */
static test_result_t test_sym_name_fn_vec_invalid_id(void) {
    int64_t a = (int64_t)ray_sym_intern("ok", 2);
    int64_t ids[2] = { a, -7 };
    ray_t* in  = ray_vec_from_raw(RAY_I64, ids, 2);
    ray_t* out = ray_sym_name_fn(in);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_TRUE(RAY_IS_ERR(out));
    ray_release(out);
    ray_release(in);
    PASS();
}

/* Already a -RAY_SYM atom → passthrough with retain (line 276-278). */
static test_result_t test_sym_name_fn_passthrough_atom(void) {
    int64_t id = (int64_t)ray_sym_intern("alpha", 5);
    ray_t* in  = ray_sym(id);
    TEST_ASSERT_EQ_I(in->type, -RAY_SYM);
    ray_t* out = ray_sym_name_fn(in);
    TEST_ASSERT_EQ_PTR(out, in);
    ray_release(out);
    ray_release(in);
    PASS();
}

/* RAY_SYM vector → passthrough (line 276-278). */
static test_result_t test_sym_name_fn_passthrough_vec(void) {
    int64_t a = (int64_t)ray_sym_intern("p", 1);
    int64_t b = (int64_t)ray_sym_intern("q", 2);
    int64_t ids[2] = { a, b };
    ray_t* in = ray_vec_from_raw(RAY_SYM, ids, 2);
    ray_t* out = ray_sym_name_fn(in);
    TEST_ASSERT_EQ_PTR(out, in);
    ray_release(out);
    ray_release(in);
    PASS();
}

/* Empty RAY_I64 vector → fresh empty RAY_SYM vector (the second-`if` body
 * runs the validation loop zero times then ray_vec_new(RAY_SYM, 0)).
 * Note: the `x->len == 0` arm in the third `if` is dead code for
 * RAY_I64 because the RAY_I64 branch above already matched. */
static test_result_t test_sym_name_fn_empty_i64_vec(void) {
    ray_t* in  = ray_vec_new(RAY_I64, 0);
    ray_t* out = ray_sym_name_fn(in);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->type, RAY_SYM);
    TEST_ASSERT_EQ_I(out->len, 0);
    ray_release(out);
    ray_release(in);
    PASS();
}

/* Empty RAY_SYM vector → passthrough (the third `if` matches RAY_SYM). */
static test_result_t test_sym_name_fn_empty_sym_vec(void) {
    ray_t* in  = ray_vec_new(RAY_SYM, 0);
    ray_t* out = ray_sym_name_fn(in);
    TEST_ASSERT_EQ_PTR(out, in);
    ray_release(out);
    ray_release(in);
    PASS();
}

/* Wrong-type atom → type error (line 280). */
static test_result_t test_sym_name_fn_wrong_type(void) {
    /* Build an F64 atom — neither I64 nor SYM. */
    double v = 3.14;
    ray_t* in = ray_vec_from_raw(RAY_F64, &v, 1);
    in->type = -RAY_F64;
    ray_t* out = ray_sym_name_fn(in);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_TRUE(RAY_IS_ERR(out));
    ray_release(out);
    ray_release(in);
    PASS();
}

/* ---- Suite definition -------------------------------------------------- */

/* ─── src/table/sym.h inline-fn coverage ───────────────────────── */

static test_result_t test_sym_dict_width_w32_w64(void) {
    /* W8 boundary */
    TEST_ASSERT_EQ_U(ray_sym_dict_width(0),   RAY_SYM_W8);
    TEST_ASSERT_EQ_U(ray_sym_dict_width(255),  RAY_SYM_W8);
    /* W16 boundary */
    TEST_ASSERT_EQ_U(ray_sym_dict_width(256),    RAY_SYM_W16);
    TEST_ASSERT_EQ_U(ray_sym_dict_width(65535),  RAY_SYM_W16);
    /* W32 branch (line 57 — previously never hit) */
    TEST_ASSERT_EQ_U(ray_sym_dict_width(65536),      RAY_SYM_W32);
    TEST_ASSERT_EQ_U(ray_sym_dict_width(4294967295LL), RAY_SYM_W32);
    /* W64 fallthrough (line 58 — previously never hit) */
    TEST_ASSERT_EQ_U(ray_sym_dict_width(4294967296LL), RAY_SYM_W64);
    TEST_ASSERT_EQ_U(ray_sym_dict_width(INT64_MAX),    RAY_SYM_W64);

    PASS();
}

/* ---- sym_elem_size_non_sym -------------------------------------------- */

/* ray_sym_elem_size: non-RAY_SYM type must fall through to ray_elem_size
 * (line 64 in test_sym.c's instantiation — always 0 in that TU). */
static test_result_t test_sym_elem_size_non_sym(void) {
    /* RAY_BOOL = 1 byte, RAY_I32 = 4 bytes, RAY_I64 = 8 bytes, RAY_F64 = 8 */
    TEST_ASSERT_EQ_U(ray_sym_elem_size(RAY_BOOL, 0), 1);
    TEST_ASSERT_EQ_U(ray_sym_elem_size(RAY_I32,  0), 4);
    TEST_ASSERT_EQ_U(ray_sym_elem_size(RAY_I64,  0), 8);
    TEST_ASSERT_EQ_U(ray_sym_elem_size(RAY_F64,  0), 8);
    /* RAY_SYM path still works for completeness */
    TEST_ASSERT_EQ_U(ray_sym_elem_size(RAY_SYM, RAY_SYM_W8),  1);
    TEST_ASSERT_EQ_U(ray_sym_elem_size(RAY_SYM, RAY_SYM_W16), 2);
    TEST_ASSERT_EQ_U(ray_sym_elem_size(RAY_SYM, RAY_SYM_W32), 4);
    TEST_ASSERT_EQ_U(ray_sym_elem_size(RAY_SYM, RAY_SYM_W64), 8);

    PASS();
}

/* ---- sym_read_write_w32 ----------------------------------------------- */

/* ray_read_sym / ray_write_sym W32 case (lines 73/85 in test_sym.c TU).
 * Also exercises the W8/W16/W64 paths to keep the switch fully covered. */
static test_result_t test_sym_read_write_all_widths(void) {
    /* Buffers large enough for 4 elements at the widest (W64 = 8 bytes each) */
    uint8_t  buf8[4]  = {0};
    uint16_t buf16[4] = {0};
    uint32_t buf32[4] = {0};
    int64_t  buf64[4] = {0};

    /* W8 */
    ray_write_sym(buf8,  0, 42,  RAY_SYM, RAY_SYM_W8);
    ray_write_sym(buf8,  1, 200, RAY_SYM, RAY_SYM_W8);
    TEST_ASSERT_EQ_I(ray_read_sym(buf8, 0, RAY_SYM, RAY_SYM_W8), 42);
    TEST_ASSERT_EQ_I(ray_read_sym(buf8, 1, RAY_SYM, RAY_SYM_W8), 200);

    /* W16 */
    ray_write_sym(buf16, 0, 1000,  RAY_SYM, RAY_SYM_W16);
    ray_write_sym(buf16, 2, 65000, RAY_SYM, RAY_SYM_W16);
    TEST_ASSERT_EQ_I(ray_read_sym(buf16, 0, RAY_SYM, RAY_SYM_W16), 1000);
    TEST_ASSERT_EQ_I(ray_read_sym(buf16, 2, RAY_SYM, RAY_SYM_W16), 65000);

    /* W32 — previously uncovered in test_sym.c TU */
    ray_write_sym(buf32, 0, 70000,      RAY_SYM, RAY_SYM_W32);
    ray_write_sym(buf32, 3, 4000000000ULL, RAY_SYM, RAY_SYM_W32);
    TEST_ASSERT_EQ_I(ray_read_sym(buf32, 0, RAY_SYM, RAY_SYM_W32), 70000);
    TEST_ASSERT_EQ_I(ray_read_sym(buf32, 3, RAY_SYM, RAY_SYM_W32), (int64_t)4000000000ULL);

    /* W64 */
    ray_write_sym(buf64, 0, (uint64_t)5000000000LL, RAY_SYM, RAY_SYM_W64);
    ray_write_sym(buf64, 1, 7,                      RAY_SYM, RAY_SYM_W64);
    TEST_ASSERT_EQ_I(ray_read_sym(buf64, 0, RAY_SYM, RAY_SYM_W64), 5000000000LL);
    TEST_ASSERT_EQ_I(ray_read_sym(buf64, 1, RAY_SYM, RAY_SYM_W64), 7);

    PASS();
}

/* ---- Suite definition -------------------------------------------------- */


/* ─── src/table/sym.c body coverage ────────────────────────────── */

static test_result_t test_sym_cache_segs_trailing_dot(void) {
    /* Insert trailing-dot name without segment processing. */
    int64_t id = ray_sym_intern_no_split("foo.", 4);
    TEST_ASSERT((id) >= (0), "id >= 0");
    /* Not yet scanned. */
    TEST_ASSERT_FALSE(ray_sym_is_dotted(id));

    /* Rebuild must succeed and must NOT mark the trailing-dot sym as dotted. */
    TEST_ASSERT_EQ_I(ray_sym_rebuild_segments(), RAY_OK);
    TEST_ASSERT_FALSE(ray_sym_is_dotted(id));

    /* A normal intern of the same name also sees it as plain. */
    int64_t id2 = ray_sym_intern("foo.", 4);
    TEST_ASSERT_EQ_I(id2, id);
    TEST_ASSERT_FALSE(ray_sym_is_dotted(id2));

    PASS();
}

/* ---- sym_null_path ---------------------------------------------------- */

static test_result_t test_sym_save_null_path(void) {
    ray_err_t err = ray_sym_save(NULL);
    TEST_ASSERT((err) != (RAY_OK), "save(NULL) should fail");
    PASS();
}

static test_result_t test_sym_load_null_path(void) {
    ray_err_t err = ray_sym_load(NULL);
    TEST_ASSERT((err) != (RAY_OK), "load(NULL) should fail");
    PASS();
}

/* ---- sym_load_non_list ------------------------------------------------- */

/* ray_sym_load rejects a valid STRL file that contains something other than
 * a RAY_LIST (e.g. a RAY_I64 vector). */
static test_result_t test_sym_load_non_list(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_nonlist.sym");
    remove(sym_path);

    /* Write a RAY_I64 vector instead of a RAY_LIST. */
    ray_t* vec = ray_vec_new(RAY_I64, 3);
    TEST_ASSERT_NOT_NULL(vec);
    int64_t v0 = 1, v1 = 2, v2 = 3;
    vec = ray_vec_append(vec, &v0);
    vec = ray_vec_append(vec, &v1);
    vec = ray_vec_append(vec, &v2);
    TEST_ASSERT_NOT_NULL(vec);
    ray_err_t err = ray_col_save(vec, sym_path);
    ray_release(vec);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Loading must fail because type != RAY_LIST. */
    err = ray_sym_load(sym_path);
    TEST_ASSERT((err) != (RAY_OK), "load non-list should fail");
    TEST_ASSERT_EQ_U(ray_sym_count(), 1);  /* "" only */

    remove(sym_path);
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(lk_path);
    PASS();
}

/* ---- sym_load_stale_prefix -------------------------------------------- */

/* ray_sym_load rejects a file that has fewer entries than what was
 * previously persisted (stale / truncated on disk). */
static test_result_t test_sym_load_shorter_snapshot_ok(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_stale.sym");
    remove(sym_path);
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(lk_path);

    /* Intern 3 symbols and save the snapshot. */
    int64_t id_a = ray_sym_intern("aaa", 3);
    int64_t id_c = ray_sym_intern("bbb", 3);
    ray_sym_intern("ccc", 3);
    ray_err_t err = ray_sym_save(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Overwrite the file with a 2-entry prefix of the same dictionary —
     * an OLDER snapshot.  Note ray_col_save writes the runtime-domain
     * STRL format only because the entries here are plain strings. */
    ray_t* short_list = ray_list_new(3);
    TEST_ASSERT_NOT_NULL(short_list);
    ray_t* s_e = ray_str("", 0);
    ray_t* s0 = ray_str("aaa", 3);
    short_list = ray_list_append(short_list, s_e); ray_release(s_e);
    short_list = ray_list_append(short_list, s0); ray_release(s0);
    TEST_ASSERT_NOT_NULL(short_list);
    err = ray_col_save(short_list, sym_path);
    ray_release(short_list);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Loading an older snapshot of the same dictionary is fine: the
     * prefix validates position-for-position, nothing is lost from
     * memory, ids stay stable.  (The pre-domain "truncation floor"
     * rejection is gone — table symfiles no longer sync through the
     * runtime dictionary, so a shorter file is not corruption.) */
    err = ray_sym_load(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);
    TEST_ASSERT_EQ_U(ray_sym_count(), 4);  /* "" + aaa + bbb + ccc kept */
    ray_t* sa = ray_sym_str(id_a);
    TEST_ASSERT_NOT_NULL(sa);
    TEST_ASSERT_MEM_EQ(3, ray_str_ptr(sa), "aaa");
    ray_t* sc = ray_sym_str(id_c);
    TEST_ASSERT_NOT_NULL(sc);
    TEST_ASSERT_MEM_EQ(3, ray_str_ptr(sc), "bbb");

    remove(sym_path);
    remove(lk_path);
    PASS();
}

/* ---- sym_load_prefix_mismatch ----------------------------------------- */

/* ray_sym_load rejects a reload where the first (already-loaded) entry
 * has a different string than what is in memory. */
static test_result_t test_sym_load_prefix_mismatch(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_mismatch.sym");
    remove(sym_path);
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(lk_path);

    /* Intern and save 2 symbols. */
    ray_sym_intern("dog", 3);
    ray_sym_intern("cat", 3);
    ray_err_t err = ray_sym_save(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Reload of the identical snapshot is a validating no-op. */
    err = ray_sym_load(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Overwrite sym file with different strings at same positions. */
    ray_t* bad_list = ray_list_new(2);
    TEST_ASSERT_NOT_NULL(bad_list);
    ray_t* s0 = ray_str("fox", 3);   /* was "dog" */
    ray_t* s1 = ray_str("cat", 3);
    bad_list = ray_list_append(bad_list, s0); ray_release(s0);
    bad_list = ray_list_append(bad_list, s1); ray_release(s1);
    TEST_ASSERT_NOT_NULL(bad_list);
    err = ray_col_save(bad_list, sym_path);
    ray_release(bad_list);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Load must fail: prefix entry 0 has "fox" on disk but "dog" in memory. */
    err = ray_sym_load(sym_path);
    TEST_ASSERT((err) != (RAY_OK), "mismatched prefix should be rejected");

    remove(sym_path);
    remove(lk_path);
    PASS();
}

/* ---- sym_load_id_mismatch --------------------------------------------- */

/* ray_sym_load rejects a file when a disk entry would be assigned an
 * in-memory id != its disk position.  This happens when a transient
 * symbol already occupies the slot. */
static test_result_t test_sym_load_id_mismatch(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_idmismatch.sym");
    remove(sym_path);
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(lk_path);

    /* Write a file that has "" at id=0 (matches the runtime-reserved
     * empty sym) and "zebra" at id=1 — the file expects "zebra" to
     * land at id 1 in memory. */
    ray_t* file_list = ray_list_new(2);
    TEST_ASSERT_NOT_NULL(file_list);
    ray_t* s_empty = ray_str("", 0);
    file_list = ray_list_append(file_list, s_empty); ray_release(s_empty);
    ray_t* s0 = ray_str("zebra", 5);
    file_list = ray_list_append(file_list, s0); ray_release(s0);
    TEST_ASSERT_NOT_NULL(file_list);
    ray_err_t err = ray_col_save(file_list, sym_path);
    ray_release(file_list);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Intern a different symbol — it occupies id=1 (id=0 is reserved). */
    int64_t transient_id = ray_sym_intern("apple", 5);
    TEST_ASSERT_EQ_I(transient_id, 1);

    /* Now load the file: "zebra" would need id=1 but "apple" is already there. */
    err = ray_sym_load(sym_path);
    TEST_ASSERT((err) != (RAY_OK), "id mismatch should be rejected");

    remove(sym_path);
    remove(lk_path);
    PASS();
}

/* ---- sym_save_overwrites_foreign_file ---------------------------------- */

/* Snapshot semantics: ray_sym_save never reads the target — it replaces
 * whatever is at the path (single-writer contract).  A foreign/garbage
 * file is simply healed by the atomic rename. */
static test_result_t test_sym_save_overwrites_foreign_file(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_save_notlist.sym");
    remove(sym_path);
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(lk_path);

    /* Write a RAY_I64 vector at the sym path (not a STRL snapshot). */
    ray_t* vec = ray_vec_new(RAY_I64, 2);
    TEST_ASSERT_NOT_NULL(vec);
    int64_t v0 = 10, v1 = 20;
    vec = ray_vec_append(vec, &v0);
    vec = ray_vec_append(vec, &v1);
    TEST_ASSERT_NOT_NULL(vec);
    ray_err_t err = ray_col_save(vec, sym_path);
    ray_release(vec);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Intern a symbol and snapshot over the foreign file. */
    int64_t id_h = ray_sym_intern("hello", 5);
    err = ray_sym_save(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Round-trip proves the file was replaced with a valid snapshot. */
    ray_sym_destroy();
    (void)ray_sym_init();
    err = ray_sym_load(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);
    ray_t* sh = ray_sym_str(id_h);
    TEST_ASSERT_NOT_NULL(sh);
    TEST_ASSERT_MEM_EQ(5, ray_str_ptr(sh), "hello");

    remove(sym_path);
    remove(lk_path);
    PASS();
}

/* ---- sym_intern_prehashed_basic --------------------------------------- */

/* Verify that ray_sym_intern_prehashed works and is consistent with
 * ray_sym_intern. */
static test_result_t test_sym_intern_prehashed_basic(void) {
    int64_t id1 = ray_sym_intern("pretest", 7);
    TEST_ASSERT((id1) >= (0), "id1 >= 0");

    /* Using prehashed with the same string returns the same id. */
    uint32_t h = (uint32_t)ray_hash_bytes("pretest", 7);
    int64_t id2 = ray_sym_intern_prehashed(h, "pretest", 7);
    TEST_ASSERT_EQ_I(id1, id2);

    /* Prehashed with a new name creates it. */
    uint32_t h2 = (uint32_t)ray_hash_bytes("newpre", 6);
    int64_t id3 = ray_sym_intern_prehashed(h2, "newpre", 6);
    TEST_ASSERT((id3) >= (0), "id3 >= 0");
    TEST_ASSERT((id3) != (id1), "id3 != id1");

    PASS();
}

/* ---- sym_str_invalid_id ----------------------------------------------- */

/* ray_sym_str with out-of-range id should return NULL. */
static test_result_t test_sym_str_invalid_id(void) {
    /* After init, id 0 is reserved for "" — it's always valid. */
    ray_t* s = ray_sym_str(-1);
    TEST_ASSERT_NULL(s);

    ray_t* s2 = ray_sym_str(9999);
    TEST_ASSERT_NULL(s2);

    /* After one user intern, ids 0 ("") and 1 are valid but id 2 is not. */
    ray_sym_intern("x", 1);
    ray_t* s3 = ray_sym_str(0);
    TEST_ASSERT_NOT_NULL(s3);  /* "" */
    ray_t* s3b = ray_sym_str(1);
    TEST_ASSERT_NOT_NULL(s3b); /* "x" */
    ray_t* s4 = ray_sym_str(2);
    TEST_ASSERT_NULL(s4);

    PASS();
}

/* #2648: an id of 2^32 + 1 is past the table whatever its low 32 bits say,
 * so its string is unknown, not the string of id 1 (an out-of-bounds read
 * under ASan before), and a table schema of raw ids that carries it is
 * refused when decoded. */
static test_result_t test_sym_id_past_32_bits(void) {
    int64_t a = ray_sym_intern("a", 1);
    ray_sym_intern("b", 1);
    TEST_ASSERT_TRUE(ray_sym_count() > 1);
    int64_t big = ((int64_t)1 << 32) + 1;
    TEST_ASSERT_NULL(ray_sym_str(big));
    TEST_ASSERT_NULL(ray_sym_str(((int64_t)1 << 32) + a));
    TEST_ASSERT_NULL(ray_sym_str(INT64_MAX));
    TEST_ASSERT_NOT_NULL(ray_sym_str(a));

    int64_t ids[3] = { a, big, -1 };
    ray_t* out[3];
    ray_sym_str_batch(ids, 3, out);
    TEST_ASSERT_NOT_NULL(out[0]);
    TEST_ASSERT_NULL(out[1]);
    TEST_ASSERT_NULL(out[2]);

    /* [table][attr] [i64 vec: attr, len 1, id] [list: attr, len 1, [i64 vec: attr, len 1, 7]] */
    uint8_t wire[2 + 18 + 10 + 18];
    uint8_t* w = wire;
    int64_t one = 1, seven = 7;
    *w++ = (uint8_t)RAY_TABLE; *w++ = 0;
    *w++ = (uint8_t)RAY_I64;   *w++ = 0; memcpy(w, &one, 8); w += 8; memcpy(w, &big, 8); w += 8;
    *w++ = (uint8_t)RAY_LIST;  *w++ = 0; memcpy(w, &one, 8); w += 8;
    *w++ = (uint8_t)RAY_I64;   *w++ = 0; memcpy(w, &one, 8); w += 8; memcpy(w, &seven, 8); w += 8;
    TEST_ASSERT_EQ_I(w - wire, (int64_t)sizeof wire);

    int64_t len = (int64_t)sizeof wire;
    ray_t* back = ray_de_raw(wire, &len);
    TEST_ASSERT_TRUE(RAY_IS_ERR(back));
    TEST_ASSERT_STR_EQ(ray_err_code(back), "domain");
    ray_error_free(back);

    /* a negative id and one just past the count are refused the same way */
    int64_t bad[2] = { -5, (int64_t)ray_sym_count() };
    for (int k = 0; k < 2; k++) {
        memcpy(wire + 2 + 10, &bad[k], 8);
        len = (int64_t)sizeof wire;
        back = ray_de_raw(wire, &len);
        TEST_ASSERT_TRUE(RAY_IS_ERR(back));
        TEST_ASSERT_STR_EQ(ray_err_code(back), "domain");
        ray_error_free(back);
    }

    /* the id of a name decodes, as before */
    memcpy(wire + 2 + 10, &a, 8);
    len = (int64_t)sizeof wire;
    back = ray_de_raw(wire, &len);
    TEST_ASSERT_FALSE(RAY_IS_ERR(back));
    TEST_ASSERT_EQ_I(back->type, RAY_TABLE);
    TEST_ASSERT_EQ_I(len, 0);
    ray_release(back);
    PASS();
}

/* ---- sym_is_dotted_invalid_id ----------------------------------------- */

/* ray_sym_is_dotted with out-of-range ids returns false, not a crash. */
static test_result_t test_sym_is_dotted_invalid_id(void) {
    TEST_ASSERT_FALSE(ray_sym_is_dotted(-1));
    TEST_ASSERT_FALSE(ray_sym_is_dotted(9999));
    PASS();
}

/* ---- sym_segs_invalid_id ---------------------------------------------- */

/* ray_sym_segs with out-of-range id returns 0. */
static test_result_t test_sym_segs_invalid_id(void) {
    const int64_t* segs = NULL;
    TEST_ASSERT_EQ_I(ray_sym_segs(-1, &segs), 0);
    TEST_ASSERT_EQ_I(ray_sym_segs(9999, &segs), 0);
    PASS();
}

/* ---- sym_find_after_many ---------------------------------------------- */

/* Ensure that hash table linear probing works after many collisions:
 * intern 512 unique names (forces ht_grow) then verify all are findable. */
static test_result_t test_sym_find_after_grow(void) {
    char buf[32];
    for (int i = 0; i < 512; i++) {
        int len = snprintf(buf, sizeof(buf), "grow_%03d", i);
        int64_t id = ray_sym_intern(buf, (size_t)len);
        TEST_ASSERT((id) >= (0), "id >= 0");
    }
    /* Verify all 512 are findable. */
    for (int i = 0; i < 512; i++) {
        int len = snprintf(buf, sizeof(buf), "grow_%03d", i);
        int64_t id = ray_sym_find(buf, (size_t)len);
        TEST_ASSERT((id) >= (0), "found grow sym");
    }
    PASS();
}

/* ---- sym_ensure_cap_zero ---------------------------------------------- */

/* Calling ray_sym_ensure_cap(0) is a no-op that returns true. */
static test_result_t test_sym_ensure_cap_zero(void) {
    TEST_ASSERT_TRUE(ray_sym_ensure_cap(0));
    PASS();
}

/* ---- sym_ensure_cap_large --------------------------------------------- */

/* Pre-grow to a large capacity, then intern up to that capacity. */
static test_result_t test_sym_ensure_cap_large(void) {
    bool ok = ray_sym_ensure_cap(2000);
    TEST_ASSERT_TRUE(ok);
    /* After ensure_cap, str_cap >= 2000 — just verify we can intern that many. */
    char buf[32];
    for (int i = 0; i < 2000; i++) {
        int len = snprintf(buf, sizeof(buf), "ecap_%04d", i);
        int64_t id = ray_sym_intern(buf, (size_t)len);
        TEST_ASSERT((id) >= (0), "id >= 0");
    }
    TEST_ASSERT_EQ_U(ray_sym_count(), 2001);  /* "" + 2000 */
    PASS();
}

/* ---- sym_accessors_uninitialized -------------------------------------- *
 * Every public accessor must early-return safely when the sym table is not
 * initialized (g_sym_inited == false), rather than touching freed/NULL
 * globals.  Exercised by calling each one after ray_sym_destroy().  This
 * covers the `!inited` guard branch in ray_sym_find, ray_sym_str,
 * ray_sym_is_dotted, ray_sym_segs, ray_sym_count,
 * ray_sym_rebuild_segments, ray_sym_strings_borrow, and ray_sym_ensure_cap.
 *
 * sym_setup() already called ray_sym_init(); tear it down first, then probe.
 * sym_teardown() calls ray_sym_destroy() again, which is a no-op the second
 * time (its own !inited guard).
 * ----------------------------------------------------------------------- */
static test_result_t test_sym_accessors_uninitialized(void) {
    ray_sym_destroy();  /* g_sym_inited -> false */

    TEST_ASSERT_EQ_I(ray_sym_find("anything", 8), -1);
    TEST_ASSERT_NULL(ray_sym_str(0));
    TEST_ASSERT_FALSE(ray_sym_is_dotted(0));

    const int64_t* segs = NULL;
    TEST_ASSERT_EQ_I(ray_sym_segs(0, &segs), 0);

    TEST_ASSERT_EQ_U(ray_sym_count(), 0);

    /* rebuild_segments reports RAY_ERR_IO when the table is not initialized. */
    TEST_ASSERT_EQ_I(ray_sym_rebuild_segments(), RAY_ERR_IO);

    /* strings_borrow must null out its out-params and not dereference globals. */
    ray_t** out_strings = (ray_t**)0x1; /* poison: must be overwritten to NULL */
    uint32_t out_count = 99;            /* poison: must be overwritten to 0 */
    ray_sym_strings_borrow(&out_strings, &out_count);
    TEST_ASSERT_NULL(out_strings);
    TEST_ASSERT_EQ_U(out_count, 0);

    /* ensure_cap returns false when not initialized. */
    TEST_ASSERT_FALSE(ray_sym_ensure_cap(16));

    /* Re-init so sym_teardown()'s ray_sym_destroy has a consistent table to
     * tear down (and to match the setup/teardown contract). */
    (void)ray_sym_init();
    PASS();
}

/* ---- sym_dotted_leading_dot_with_second_dot ---------------------------- */

/* Leading dot followed by a second dot (`.sys.gc`) should be treated as
 * dotted, with segment 0 being `.sys` (including the leading dot). */
static test_result_t test_sym_dotted_leading_dot(void) {
    int64_t id = ray_sym_intern(".sys.gc", 7);
    TEST_ASSERT((id) >= (0), "id >= 0");
    TEST_ASSERT_TRUE(ray_sym_is_dotted(id));

    const int64_t* segs = NULL;
    int n = ray_sym_segs(id, &segs);
    TEST_ASSERT_EQ_I(n, 2);
    /* Segment 0 is `.sys` (4 bytes), segment 1 is `gc` (2 bytes). */
    int64_t seg0_id = ray_sym_find(".sys", 4);
    int64_t seg1_id = ray_sym_find("gc",   2);
    TEST_ASSERT((seg0_id) >= (0), "seg0_id >= 0");
    TEST_ASSERT((seg1_id) >= (0), "seg1_id >= 0");
    TEST_ASSERT_EQ_I(segs[0], seg0_id);
    TEST_ASSERT_EQ_I(segs[1], seg1_id);

    PASS();
}

/* ══════════════════════════════════════════
 * Additional ray_sym_load / sym_cache_segments coverage
 * Targets the remaining zero-hit regions in sym.c:
 *   — disk_count < 0 or > UINT32_MAX (lines 1327-1332)
 *   — slen > remaining in entry loop (lines 1418-1423)
 *   — prefix mismatch in validation loop (lines 1428-1434)
 *   — remaining != 0 after all entries parsed (lines 1455-1460)
 *   — lock_path snprintf overflow in ray_sym_load (lines 1284-1285)
 *   — lock_path snprintf overflow in ray_sym_save (lines 1057-1058)
 *   — sep_dots + 1 > 255 guard in sym_cache_segments (lines 417-420)
 * ══════════════════════════════════════════ */

/* Helper: write a raw STRL binary file.
 * STRL layout: [4B magic LE][8B count LE][for each: 4B len LE + data]
 * SYM_STRL_MAGIC = 0x4C525453 ("STRL" in memory on LE machines). */
static bool write_strl_raw(const char* path,
                            const uint8_t* data, size_t data_len) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    bool ok = (fwrite(data, 1, data_len, f) == data_len);
    fclose(f);
    return ok;
}

/* ---- sym_load_neg_disk_count ------------------------------------------- */

/* ray_sym_load rejects a STRL file whose 8-byte count field is negative
 * (disk_count < 0 check at sym.c line 1327).  Covers lines 1328-1332. */
static test_result_t test_sym_load_neg_disk_count(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_negcnt.sym");
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(sym_path); remove(lk_path);

    /* STRL magic (4B LE: 53 54 52 4C) + disk_count = -1 (8B LE: all 0xFF) */
    static const uint8_t buf[] = {
        0x53, 0x54, 0x52, 0x4C,              /* magic = "STRL" */
        0xFF, 0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF, 0xFF               /* int64_t -1 in LE */
    };
    TEST_ASSERT_TRUE(write_strl_raw(sym_path, buf, sizeof(buf)));

    ray_err_t err = ray_sym_load(sym_path);
    TEST_ASSERT((err) != (RAY_OK), "negative disk_count must be rejected");

    remove(sym_path); remove(lk_path);
    PASS();
}

/* ---- sym_load_slen_overflow -------------------------------------------- */

/* ray_sym_load rejects a STRL file where a declared entry length (slen)
 * exceeds the bytes remaining after the length prefix.
 * Covers sym.c lines 1418-1423.
 *
 * File layout: magic + count=1 + slen=99 + 0 bytes of string data.
 * After reading slen=99: remaining==0, which is < 99 → error. */
static test_result_t test_sym_load_slen_overflow(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_slen_ovf.sym");
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(sym_path); remove(lk_path);

    static const uint8_t buf[] = {
        0x53, 0x54, 0x52, 0x4C,              /* magic "STRL" */
        0x01, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,              /* disk_count = 1 */
        0x63, 0x00, 0x00, 0x00               /* entry 0: slen = 99, no data */
    };
    TEST_ASSERT_TRUE(write_strl_raw(sym_path, buf, sizeof(buf)));

    ray_err_t err = ray_sym_load(sym_path);
    TEST_ASSERT((err) != (RAY_OK), "slen > remaining must be rejected");

    remove(sym_path); remove(lk_path);
    PASS();
}

/* ---- sym_load_prefix_mismatch_strl ------------------------------------- */

/* ray_sym_load rejects a reload where an already-interned position holds a
 * different string in the new file: the file's "zzz" at position 1 interns
 * to a fresh id != 1 → divergence (RAY_ERR_CORRUPT).
 *
 * Strategy:
 *   1. Intern "" (id=0), "aaa" (id=1), "bbb" (id=2) and save.
 *   2. Load the file back (no-op, validates).
 *   3. Build a STRL with the same 3 entries but entry 1 changed ("zzz").
 *   4. Load again → position check at i=1 fails. */
static test_result_t test_sym_load_prefix_mismatch_strl(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_pfx_mm.sym");
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(sym_path); remove(lk_path);

    /* Step 1: intern and save. */
    ray_sym_intern("aaa", 3);
    ray_sym_intern("bbb", 3);
    ray_err_t err = ray_sym_save(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Step 2: reload of the identical snapshot is a validating no-op. */
    err = ray_sym_load(sym_path);
    TEST_ASSERT_EQ_I(err, RAY_OK);
    TEST_ASSERT_EQ_U(ray_sym_count(), 3);

    /* Step 3: craft a STRL with 3 entries where entry 1 is "zzz".
     * STRL format:  magic(4) + count=3(8) + [len=0 + ""][len=3 + "zzz"][len=3 + "bbb"] */
    static const uint8_t bad_strl[] = {
        0x53, 0x54, 0x52, 0x4C,              /* magic "STRL" */
        0x03, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,              /* disk_count = 3 */
        /* entry 0: "" (len=0) */
        0x00, 0x00, 0x00, 0x00,
        /* entry 1: "zzz" (len=3) — was "aaa" in memory */
        0x03, 0x00, 0x00, 0x00, 'z', 'z', 'z',
        /* entry 2: "bbb" (len=3) */
        0x03, 0x00, 0x00, 0x00, 'b', 'b', 'b'
    };
    TEST_ASSERT_TRUE(write_strl_raw(sym_path, bad_strl, sizeof(bad_strl)));

    /* Step 4: load → prefix mismatch at entry 1. */
    err = ray_sym_load(sym_path);
    TEST_ASSERT((err) != (RAY_OK), "prefix mismatch must be rejected");

    remove(sym_path); remove(lk_path);
    PASS();
}

/* ---- sym_load_trailing_junk -------------------------------------------- */

/* ray_sym_load rejects a STRL file that has extra bytes after all declared
 * entries have been parsed (remaining != 0 check, sym.c lines 1455-1460).
 *
 * File: magic + count=1 + entry[0]="" + one extra 0x00 byte at the end. */
static test_result_t test_sym_load_trailing_junk(void) {
    const char* sym_path = ray_test_tmp("/tmp/test_sym_trail.sym");
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", sym_path);
    remove(sym_path); remove(lk_path);

    static const uint8_t buf[] = {
        0x53, 0x54, 0x52, 0x4C,              /* magic "STRL" */
        0x01, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,              /* disk_count = 1 */
        0x00, 0x00, 0x00, 0x00,              /* entry 0: slen=0, "" */
        0x42                                 /* trailing junk byte */
    };
    TEST_ASSERT_TRUE(write_strl_raw(sym_path, buf, sizeof(buf)));

    ray_err_t err = ray_sym_load(sym_path);
    TEST_ASSERT((err) != (RAY_OK), "trailing junk must be rejected");

    remove(sym_path); remove(lk_path);
    PASS();
}

/* ---- sym_load_long_path ------------------------------------------------ */

/* ray_sym_load rejects a path so long that appending ".lk" overflows the
 * 1024-byte lock_path buffer (sym.c lines 1284-1285). */
static test_result_t test_sym_load_long_path(void) {
    /* The buffer is char lock_path[1024]; snprintf(lock_path, 1024, "%s.lk", path).
     * Overflow when strlen(path) + 3 >= 1024, i.e. strlen(path) >= 1021. */
    char long_path[2048];
    memset(long_path, 'a', 1021);
    long_path[1021] = '\0';

    ray_err_t err = ray_sym_load(long_path);
    TEST_ASSERT_EQ_I(err, RAY_ERR_IO);
    PASS();
}

/* ---- sym_save_long_path ------------------------------------------------ */

/* ray_sym_save similarly rejects an overlong path (lock_path overflow). */
static test_result_t test_sym_save_long_path(void) {
    ray_sym_intern("save_long_path_test", 19);

    char long_path[2048];
    memset(long_path, 'b', 1021);
    long_path[1021] = '\0';

    ray_err_t err = ray_sym_save(long_path);
    TEST_ASSERT_EQ_I(err, RAY_ERR_IO);
    PASS();
}

/* ---- sym_cache_segs_many_dots ------------------------------------------ */

/* sym_cache_segments rejects names with 256+ dot-separated segments
 * (sep_dots + 1 > 255, sym.c lines 417-420).
 * Build a name with exactly 255 dots (256 segments) using no-split intern,
 * then trigger rebuild_segments which calls sym_cache_segments. */
static test_result_t test_sym_cache_segs_many_dots(void) {
    /* Build a string like "a.a.a....a" with 255 dots (256 'a' segments).
     * Total length = 256 * 1 + 255 = 511 characters. */
    char name[512];
    for (int i = 0; i < 511; i++)
        name[i] = (i % 2 == 0) ? 'a' : '.';
    name[511] = '\0';
    size_t name_len = 511;

    /* Intern via no-split so segment caching is deferred. */
    int64_t id = ray_sym_intern_no_split(name, name_len);
    TEST_ASSERT((id) >= (0), "id >= 0");

    /* Not yet scanned. */
    TEST_ASSERT_FALSE(ray_sym_is_dotted(id));

    /* Rebuild triggers sym_cache_segments which detects 256 segments
     * (sep_dots + 1 = 256 > 255) and marks the sym as plain (not dotted). */
    ray_err_t err = ray_sym_rebuild_segments();
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Must NOT be marked dotted — the 256-segment name is treated as plain. */
    TEST_ASSERT_FALSE(ray_sym_is_dotted(id));

    PASS();
}

/* ---- sym_load_no_parent_dir -------------------------------------------- */

/* ray_sym_load with a path in a non-existent directory covers the inner
 * EROFS fallback in sym.c (lines 1294-1296).
 *
 * When the parent directory does not exist:
 *   - ray_file_open(path, READ) fails → errno = ENOENT → saved_errno = ENOENT
 *   - ray_file_open(path, READ|WRITE|CREATE) also fails → errno = ENOENT
 *   - saved_errno != EROFS && errno != EROFS is TRUE → returns RAY_ERR_IO
 */
static test_result_t test_sym_load_no_parent_dir(void) {
    ray_err_t err = ray_sym_load(ray_test_tmp("/tmp/no_such_dir_sym_xq7/sym.sym"));
    TEST_ASSERT_EQ_I(err, RAY_ERR_IO);
    PASS();
}

/* ---- sym_save_tmppath_overflow ----------------------------------------- */

/* ray_sym_save rejects a path that would overflow the internal tmp_path[]
 * buffer ("%s.tmp" overflow).
 * The lock_path[] buffer uses "%s.lk" (3-char suffix), which overflows at
 * strlen >= 1021.  The tmp_path[] buffer uses "%s.tmp" (4-char suffix),
 * which overflows at strlen >= 1020.  So a path of exactly 1020 chars
 * passes the lock_path check but fails the tmp_path check. */
static test_result_t test_sym_save_tmppath_overflow(void) {
    ray_sym_intern("tmppath_overflow_test", 21);

    char long_path[2048];
    memset(long_path, 'c', 1020);
    long_path[1020] = '\0';

    ray_err_t err = ray_sym_save(long_path);
    TEST_ASSERT_EQ_I(err, RAY_ERR_IO);
    PASS();
}

/* ---- sym_save_replaces_divergent_file ----------------------------------- */

/* Snapshot semantics: a file whose positions diverge from the in-memory
 * dictionary is NOT merged or position-checked on save — the snapshot
 * replaces it wholesale (the old merge position-rejection protected table
 * symfiles, which are now owned by the FILE domain layer).
 *
 * Setup: disk has ["", "apple"], memory interns "banana" at id 1.
 * Save replaces the file; reload restores "banana" at id 1. */
static test_result_t test_sym_save_replaces_divergent_file(void) {
    static const uint8_t strl_buf[] = {
        0x53, 0x54, 0x52, 0x4C,              /* magic "STRL" */
        0x02, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,              /* disk_count = 2 */
        0x00, 0x00, 0x00, 0x00,              /* entry 0: slen=0 "" */
        0x05, 0x00, 0x00, 0x00,              /* entry 1: slen=5 */
        'a', 'p', 'p', 'l', 'e'             /* "apple" */
    };
    const char* path = ray_test_tmp("/tmp/sym_test_diverge_id.sym");
    char lk_path[4096];
    snprintf(lk_path, sizeof(lk_path), "%s.lk", path);
    bool ok = write_strl_raw(path, strl_buf, sizeof(strl_buf));
    TEST_ASSERT_TRUE(ok);

    /* Intern "banana" — takes id=1, diverging from the file's "apple". */
    int64_t banana_id = ray_sym_intern("banana", 6);
    TEST_ASSERT_EQ_I(banana_id, 1);

    ray_err_t err = ray_sym_save(path);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    ray_sym_destroy();
    (void)ray_sym_init();
    err = ray_sym_load(path);
    TEST_ASSERT_EQ_I(err, RAY_OK);
    ray_t* sb = ray_sym_str(1);
    TEST_ASSERT_NOT_NULL(sb);
    TEST_ASSERT_MEM_EQ(6, ray_str_ptr(sb), "banana");

    remove(path);
    remove(lk_path);
    PASS();
}

/* ══════════════════════════════════════════
 * Lazy-load path coverage (sym.c lines 595-638, 248-254, 918-923, 974-975,
 * 1334-1385)
 * ══════════════════════════════════════════ */

/* Helper: write a 64MB sparse STRL file with two entries: ["", "abc"].
 * The file is sparse — only the first ~23 bytes and the last byte are
 * written; the rest is a hole. mapped_size will be SYM_LAZY_LOAD_MIN_BYTES
 * (64 MB), which triggers the lazy-load path in ray_sym_load.
 *
 * STRL layout used here:
 *   [4B magic=0x4C525453][8B disk_count=2][4B slen=0][4B slen=3][3B "abc"]
 */
static bool write_lazy_strl_64mb(const char* path) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    /* STRL magic "STRL" (LE) */
    static const uint8_t hdr[] = {
        0x53, 0x54, 0x52, 0x4C,              /* magic */
        0x02, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,              /* disk_count = 2 */
        0x00, 0x00, 0x00, 0x00,              /* entry 0: slen=0 "" */
        0x03, 0x00, 0x00, 0x00,              /* entry 1: slen=3 */
        0x61, 0x62, 0x63                     /* "abc" */
    };
    if (fwrite(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) { fclose(f); return false; }
    /* Extend to 64MB so mapped_size >= SYM_LAZY_LOAD_MIN_BYTES */
    long target = 64L * 1024L * 1024L - 1L;
    if (fseek(f, target, SEEK_SET) != 0) { fclose(f); return false; }
    uint8_t z = 0;
    if (fwrite(&z, 1, 1, f) != 1) { fclose(f); return false; }
    fclose(f);
    return true;
}

/* ---- sym_lazy_load_basic ------------------------------------------------
 * Exercises the lazy-load path in ray_sym_load (sym.c lines 1334-1384),
 * sym_lazy_unmap_locked (lines 595-603), sym_lazy_materialize_to_locked
 * (lines 605-637), ray_sym_str lazy-materialise path (lines 918-923),
 * ray_sym_strings_borrow lazy path (lines 973-975), and on teardown the
 * ray_sym_destroy lazy-unmap block (lines 248-254).
 *
 * Two loads are performed in the same test:
 *   - First load sets g_sym.lazy_map; sym_lazy_unmap_locked takes its early
 *     return (lazy_map was NULL before the call, line 596).
 *   - ray_sym_str(1) triggers lazy materialisation of "abc" (else branch at
 *     line 625 where strings[1] is NULL).
 *   - ray_sym_strings_borrow calls sym_lazy_materialize_to_locked for an
 *     already-materialised id, taking the fast-return path (line 608).
 *   - Second load calls sym_lazy_unmap_locked with a non-NULL lazy_map,
 *     executing the full unmap body (lines 597-603).
 *   - sym_teardown's ray_sym_destroy() sees lazy_map != NULL, covering
 *     lines 248-254.
 * ----------------------------------------------------------------------- */
static test_result_t test_sym_lazy_load_basic(void) {
    /* skip if running as root: 64MB sparse files need a writable /tmp */
    const char* path1 = ray_test_tmp("/tmp/test_sym_lazy1.sym");
    const char* path2 = ray_test_tmp("/tmp/test_sym_lazy2.sym");
    char lk1[4096], lk2[4096];
    snprintf(lk1, sizeof(lk1), "%s.lk", path1);
    snprintf(lk2, sizeof(lk2), "%s.lk", path2);
    remove(path1); remove(lk1);
    remove(path2); remove(lk2);

    TEST_ASSERT_TRUE(write_lazy_strl_64mb(path1));
    TEST_ASSERT_TRUE(write_lazy_strl_64mb(path2));

    /* First load: sym_lazy_unmap_locked is called with lazy_map==NULL (early
     * return at line 596), then lazy_map is set.  Materialises entry 0 ("")
     * during validation; strings[1] stays NULL (lazy). */
    ray_err_t err = ray_sym_load(path1);
    TEST_ASSERT_EQ_I(err, RAY_OK);
    TEST_ASSERT_EQ_U(ray_sym_count(), 2);

    /* ray_sym_str(1): strings[1]==NULL and id < lazy_count → triggers
     * sym_lazy_materialize_to_locked (lines 919, else branch at 625). */
    ray_t* s = ray_sym_str(1);
    TEST_ASSERT_NOT_NULL(s);
    TEST_ASSERT_EQ_U(ray_str_len(s), 3);

    /* ray_sym_strings_borrow: lazy_map!=NULL && lazy_count>0 → calls
     * sym_lazy_materialize_to_locked(1) on an already-materialised sym,
     * taking the fast-return path (line 608). */
    ray_t** out_strings = NULL;
    uint32_t out_count = 0;
    ray_sym_strings_borrow(&out_strings, &out_count);
    TEST_ASSERT(out_count >= 2, "sym table should have at least 2 entries");
    TEST_ASSERT_NOT_NULL(out_strings);

    /* Second load: sym_lazy_unmap_locked is called with lazy_map!=NULL,
     * executing the full unmap body (lines 597-603). */
    err = ray_sym_load(path2);
    TEST_ASSERT_EQ_I(err, RAY_OK);

    /* Cleanup files; sym_teardown will call ray_sym_destroy() which covers
     * the lazy-map block in ray_sym_destroy (lines 248-254). */
    remove(path1); remove(lk1);
    remove(path2); remove(lk2);
    PASS();
}

/* ---- sym_save_tmp_blocked -----------------------------------------------
 * ray_sym_save: when fopen(tmp_path, "wb") fails (e.g. because {path}.tmp
 * exists with mode 000), the function returns RAY_ERR_IO.
 *
 * Skipped when running as root.
 * ----------------------------------------------------------------------- */
static test_result_t test_sym_save_tmp_blocked(void) {
    if (geteuid() == 0) PASS(); /* root bypasses file permissions */

    const char* path = ray_test_tmp("/tmp/test_sym_tmpblk.sym");
    char tmp_path[4096], lk_path[4096];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    snprintf(lk_path, sizeof(lk_path), "%s.lk", path);
    remove(path); remove(tmp_path); remove(lk_path);

    /* path itself does not exist (ENOENT → no probe error, falls through).
     * Pre-create {path}.tmp with mode 000 so fopen("wb") fails. */
    FILE* f = fopen(tmp_path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fwrite("x", 1, 1, f);
    fclose(f);
    chmod(tmp_path, 0000);

    ray_err_t err = ray_sym_save(path);
    TEST_ASSERT_EQ_I(err, RAY_ERR_IO);

    chmod(tmp_path, 0644); /* restore so remove works */
    remove(path); remove(tmp_path); remove(lk_path);
    PASS();
}

/* ══════════════════════════════════════════
 * ray_like_fn (src/ops/strop.c) coverage
 * ══════════════════════════════════════════ */

/* --- like_fn: pattern type error (line 201) ----------------------------- */
static test_result_t test_like_fn_bad_pattern_type(void) {
    ray_t* x   = ray_str("hello", 5);
    ray_t* pat = ray_i64(42); /* not a string */
    ray_t* out = ray_like_fn(x, pat);
    TEST_ASSERT_TRUE(RAY_IS_ERR(out));
    ray_release(out);
    ray_release(x);
    ray_release(pat);
    PASS();
}

/* --- like_fn: str atom, exact match ------------------------------------ */
static test_result_t test_like_fn_str_atom_exact(void) {
    ray_t* x   = ray_str("hello", 5);
    ray_t* pat = ray_str("hello", 5);
    ray_t* out = ray_like_fn(x, pat);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->type, -RAY_BOOL);
    TEST_ASSERT_EQ_I(out->i64, 1);
    ray_release(out);
    ray_release(x);
    ray_release(pat);
    PASS();
}

/* --- like_fn: str atom, star wildcard match ----------------------------- */
static test_result_t test_like_fn_str_atom_star(void) {
    ray_t* x   = ray_str("foobar", 6);
    ray_t* pat = ray_str("foo*", 4);
    ray_t* out = ray_like_fn(x, pat);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->i64, 1);
    ray_release(out);

    /* no match */
    ray_t* x2   = ray_str("foobar", 6);
    ray_t* pat2 = ray_str("baz*", 4);
    ray_t* out2 = ray_like_fn(x2, pat2);
    TEST_ASSERT_NOT_NULL(out2);
    TEST_ASSERT_EQ_I(out2->i64, 0);
    ray_release(out2);
    ray_release(x2);
    ray_release(pat2);
    ray_release(x);
    ray_release(pat);
    PASS();
}

/* --- like_fn: str atom, question-mark wildcard ------------------------- */
static test_result_t test_like_fn_str_atom_question(void) {
    ray_t* x   = ray_str("cat", 3);
    ray_t* pat = ray_str("c?t", 3);
    ray_t* out = ray_like_fn(x, pat);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->i64, 1);
    ray_release(out);
    ray_release(x);
    ray_release(pat);
    PASS();
}

/* --- like_fn: str atom, char class [abc] -------------------------------- */
static test_result_t test_like_fn_str_atom_char_class(void) {
    ray_t* pat = ray_str("[abc]at", 7);

    ray_t* x1 = ray_str("bat", 3);
    ray_t* o1 = ray_like_fn(x1, pat);
    TEST_ASSERT_EQ_I(o1->i64, 1);
    ray_release(o1);
    ray_release(x1);

    ray_t* x2 = ray_str("dat", 3);
    ray_t* o2 = ray_like_fn(x2, pat);
    TEST_ASSERT_EQ_I(o2->i64, 0);
    ray_release(o2);
    ray_release(x2);

    ray_release(pat);
    PASS();
}

/* --- like_fn: str atom, negated char class [!abc] ---------------------- */
static test_result_t test_like_fn_str_atom_neg_class(void) {
    ray_t* pat = ray_str("[!abc]*", 7);

    ray_t* x1 = ray_str("dog", 3);
    ray_t* o1 = ray_like_fn(x1, pat);
    TEST_ASSERT_EQ_I(o1->i64, 1);
    ray_release(o1);
    ray_release(x1);

    ray_t* x2 = ray_str("apple", 5);
    ray_t* o2 = ray_like_fn(x2, pat);
    TEST_ASSERT_EQ_I(o2->i64, 0);
    ray_release(o2);
    ray_release(x2);

    ray_release(pat);
    PASS();
}

/* --- like_fn: sym atom, valid sym (lines 209-212) ---------------------- */
static test_result_t test_like_fn_sym_atom_match(void) {
    int64_t id = ray_sym_intern("hello", 5);
    ray_t* x   = ray_sym(id);
    ray_t* pat = ray_str("hel*", 4);
    ray_t* out = ray_like_fn(x, pat);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->type, -RAY_BOOL);
    TEST_ASSERT_EQ_I(out->i64, 1);
    ray_release(out);

    /* no match */
    ray_t* x2   = ray_sym(id);
    ray_t* pat2 = ray_str("xyz*", 4);
    ray_t* out2 = ray_like_fn(x2, pat2);
    TEST_ASSERT_EQ_I(out2->i64, 0);
    ray_release(out2);
    ray_release(x2);
    ray_release(pat2);

    ray_release(x);
    ray_release(pat);
    PASS();
}

/* --- like_fn: sym atom with unknown sym id (sym_str returns NULL) ------- */
static test_result_t test_like_fn_sym_atom_null_sym(void) {
    /* Use a sym ID that hasn't been interned — ray_sym_str returns NULL.
     * ray_like_fn must still succeed, treating it as empty string. */
    int64_t bad_id = 99998; /* not interned */
    ray_t* x   = ray_sym(bad_id);
    ray_t* pat = ray_str("*", 1);
    ray_t* out = ray_like_fn(x, pat);
    /* "*" matches empty string → should be 1 (true) */
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    ray_release(out);
    ray_release(x);
    ray_release(pat);
    PASS();
}

/* --- like_fn: SYM vector (lines 230-238) -------------------------------- */
static test_result_t test_like_fn_sym_vec(void) {
    int64_t id_foo = ray_sym_intern("foo", 3);
    int64_t id_bar = ray_sym_intern("bar", 3);
    int64_t id_baz = ray_sym_intern("baz", 3);
    int64_t ids[3] = { id_foo, id_bar, id_baz };
    ray_t* x   = ray_vec_from_raw(RAY_SYM, ids, 3);
    ray_t* pat = ray_str("ba*", 3);
    ray_t* out = ray_like_fn(x, pat);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->type, RAY_BOOL);
    TEST_ASSERT_EQ_I(out->len, 3);
    uint8_t* data = (uint8_t*)ray_data(out);
    TEST_ASSERT_EQ_I(data[0], 0); /* foo doesn't match ba* */
    TEST_ASSERT_EQ_I(data[1], 1); /* bar matches */
    TEST_ASSERT_EQ_I(data[2], 1); /* baz matches */
    ray_release(out);
    ray_release(x);
    ray_release(pat);
    PASS();
}

/* --- like_fn: SYM vector with unknown sym id (NULL from ray_sym_str) --- */
static test_result_t test_like_fn_sym_vec_null_sym(void) {
    int64_t id_foo = ray_sym_intern("foo", 3);
    /* Use one unknown id to force the sym_str==NULL branch */
    int64_t ids[2] = { id_foo, 99997 };
    ray_t* x   = ray_vec_from_raw(RAY_SYM, ids, 2);
    ray_t* pat = ray_str("*", 1);
    ray_t* out = ray_like_fn(x, pat);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->type, RAY_BOOL);
    TEST_ASSERT_EQ_I(out->len, 2);
    uint8_t* data = (uint8_t*)ray_data(out);
    TEST_ASSERT_EQ_I(data[0], 1); /* "foo" matches * */
    TEST_ASSERT_EQ_I(data[1], 1); /* NULL→"" also matches * */
    ray_release(out);
    ray_release(x);
    ray_release(pat);
    PASS();
}

/* --- like_fn: STR vector (lines 241-245) -------------------------------- */
static test_result_t test_like_fn_str_vec(void) {
    ray_t* x = ray_vec_new(RAY_STR, 4);
    x = ray_str_vec_append(x, "apple",  5);
    x = ray_str_vec_append(x, "apricot", 7);
    x = ray_str_vec_append(x, "banana",  6);
    x = ray_str_vec_append(x, "avocado", 7);
    TEST_ASSERT_NOT_NULL(x);
    TEST_ASSERT_FALSE(RAY_IS_ERR(x));
    ray_t* pat = ray_str("a*", 2);
    ray_t* out = ray_like_fn(x, pat);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->type, RAY_BOOL);
    TEST_ASSERT_EQ_I(out->len, 4);
    uint8_t* data = (uint8_t*)ray_data(out);
    TEST_ASSERT_EQ_I(data[0], 1); /* apple */
    TEST_ASSERT_EQ_I(data[1], 1); /* apricot */
    TEST_ASSERT_EQ_I(data[2], 0); /* banana */
    TEST_ASSERT_EQ_I(data[3], 1); /* avocado */
    ray_release(out);
    ray_release(x);
    ray_release(pat);
    PASS();
}

/* --- like_fn: STR vector with question-mark pattern -------------------- */
static test_result_t test_like_fn_str_vec_question(void) {
    ray_t* x = ray_vec_new(RAY_STR, 3);
    x = ray_str_vec_append(x, "cat", 3);
    x = ray_str_vec_append(x, "bat", 3);
    x = ray_str_vec_append(x, "cats", 4);
    TEST_ASSERT_NOT_NULL(x);
    TEST_ASSERT_FALSE(RAY_IS_ERR(x));
    ray_t* pat = ray_str("?at", 3);
    ray_t* out = ray_like_fn(x, pat);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->len, 3);
    uint8_t* data = (uint8_t*)ray_data(out);
    TEST_ASSERT_EQ_I(data[0], 1); /* cat */
    TEST_ASSERT_EQ_I(data[1], 1); /* bat */
    TEST_ASSERT_EQ_I(data[2], 0); /* cats (too long) */
    ray_release(out);
    ray_release(x);
    ray_release(pat);
    PASS();
}

/* --- like_fn: wrong-type atom → type error (line 250) ------------------ */
static test_result_t test_like_fn_wrong_type(void) {
    double v = 3.14;
    ray_t* x   = ray_vec_from_raw(RAY_F64, &v, 1);
    x->type = -RAY_F64; /* make it an atom of wrong type */
    ray_t* pat = ray_str("*", 1);
    ray_t* out = ray_like_fn(x, pat);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_TRUE(RAY_IS_ERR(out));
    ray_release(out);
    ray_release(x);
    ray_release(pat);
    PASS();
}

/* --- like_fn: empty pattern matches only empty string ------------------ */
static test_result_t test_like_fn_empty_pattern(void) {
    ray_t* pat  = ray_str("", 0);
    ray_t* x_empty = ray_str("", 0);
    ray_t* o1 = ray_like_fn(x_empty, pat);
    TEST_ASSERT_EQ_I(o1->i64, 1);
    ray_release(o1);
    ray_release(x_empty);

    ray_t* x_nonempty = ray_str("a", 1);
    ray_t* o2 = ray_like_fn(x_nonempty, pat);
    TEST_ASSERT_EQ_I(o2->i64, 0);
    ray_release(o2);
    ray_release(x_nonempty);

    ray_release(pat);
    PASS();
}

/* ══════════════════════════════════════════
 * SYM-LIKE width-matrix coverage (chunks 1, 2, 5)
 *
 * The dict-cached LIKE path in src/ops/strop.c::ray_like_fn dispatches
 * to width-specialised DICT_PASS/ROW_PASS for W8/W16/W32/W64. Default
 * `ray_vec_from_raw(RAY_SYM,…)` produces W64 only, leaving the W8/W16/W32
 * cases (lines 317-328) at zero coverage. These tests build the column
 * directly via ray_sym_vec_new(width, capacity) and drive ray_like_fn
 * across each width.
 *
 * `attrs & RAY_SYM_W_MASK` is asserted post-construction to confirm the
 * width bits actually took, otherwise the switch case under test wouldn't
 * fire.
 * ══════════════════════════════════════════ */

/* Helper: build a SYM vector at `width` whose i'th cell is sym_ids[i].
 * Caller-managed lifetime. */
static ray_t* build_sym_vec(uint8_t width, const int64_t* sym_ids, int64_t n) {
    ray_t* v = ray_sym_vec_new(width, n);
    if (!v || RAY_IS_ERR(v)) return v;
    v->len = n;
    void* d = ray_data(v);
    for (int64_t i = 0; i < n; i++)
        ray_write_sym(d, i, (uint64_t)sym_ids[i], RAY_SYM, width);
    return v;
}

/* --- like_fn: SYM-vec W8 width — DICT_PASS / ROW_PASS u8 case --------- */
static test_result_t test_like_fn_sym_vec_w8(void) {
    int64_t a = ray_sym_intern("alpha", 5);
    int64_t b = ray_sym_intern("beta", 4);
    int64_t c = ray_sym_intern("gamma", 5);
    int64_t ids[6] = { a, b, c, a, b, c };  /* repeats hit the seen-cache */
    ray_t* x   = build_sym_vec(RAY_SYM_W8, ids, 6);
    TEST_ASSERT_NOT_NULL(x);
    TEST_ASSERT_FALSE(RAY_IS_ERR(x));
    /* Verify width actually took (chunk-1/2 contract). */
    TEST_ASSERT_EQ_U(x->attrs & RAY_SYM_W_MASK, RAY_SYM_W8);

    ray_t* pat = ray_str("a*", 2);
    ray_t* out = ray_like_fn(x, pat);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->len, 6);
    uint8_t* d = (uint8_t*)ray_data(out);
    TEST_ASSERT_EQ_I(d[0], 1); /* alpha */
    TEST_ASSERT_EQ_I(d[1], 0); /* beta */
    TEST_ASSERT_EQ_I(d[2], 0); /* gamma */
    TEST_ASSERT_EQ_I(d[3], 1); /* alpha (lut[a] cached) */
    TEST_ASSERT_EQ_I(d[4], 0); /* beta */
    TEST_ASSERT_EQ_I(d[5], 0); /* gamma */
    ray_release(out);
    ray_release(x);
    ray_release(pat);
    PASS();
}

/* --- like_fn: SYM-vec W16 width — DICT_PASS / ROW_PASS u16 case ------- */
static test_result_t test_like_fn_sym_vec_w16(void) {
    int64_t a = ray_sym_intern("alpha", 5);
    int64_t b = ray_sym_intern("beta", 4);
    int64_t c = ray_sym_intern("gamma", 5);
    int64_t ids[5] = { a, b, c, a, b };
    ray_t* x   = build_sym_vec(RAY_SYM_W16, ids, 5);
    TEST_ASSERT_NOT_NULL(x);
    TEST_ASSERT_FALSE(RAY_IS_ERR(x));
    TEST_ASSERT_EQ_U(x->attrs & RAY_SYM_W_MASK, RAY_SYM_W16);

    ray_t* pat = ray_str("*a", 2);
    ray_t* out = ray_like_fn(x, pat);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    uint8_t* d = (uint8_t*)ray_data(out);
    TEST_ASSERT_EQ_I(d[0], 1); /* alpha */
    TEST_ASSERT_EQ_I(d[1], 1); /* beta */
    TEST_ASSERT_EQ_I(d[2], 1); /* gamma */
    TEST_ASSERT_EQ_I(d[3], 1);
    TEST_ASSERT_EQ_I(d[4], 1);
    ray_release(out);
    ray_release(x);
    ray_release(pat);
    PASS();
}

/* --- like_fn: SYM-vec W32 width — DICT_PASS / ROW_PASS u32 case ------- */
static test_result_t test_like_fn_sym_vec_w32(void) {
    int64_t a = ray_sym_intern("alpha", 5);
    int64_t b = ray_sym_intern("beta", 4);
    int64_t c = ray_sym_intern("gamma", 5);
    int64_t ids[4] = { a, b, c, a };
    ray_t* x   = build_sym_vec(RAY_SYM_W32, ids, 4);
    TEST_ASSERT_NOT_NULL(x);
    TEST_ASSERT_FALSE(RAY_IS_ERR(x));
    TEST_ASSERT_EQ_U(x->attrs & RAY_SYM_W_MASK, RAY_SYM_W32);

    ray_t* pat = ray_str("*am*", 4);
    ray_t* out = ray_like_fn(x, pat);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    uint8_t* d = (uint8_t*)ray_data(out);
    TEST_ASSERT_EQ_I(d[0], 0); /* alpha */
    TEST_ASSERT_EQ_I(d[1], 0); /* beta */
    TEST_ASSERT_EQ_I(d[2], 1); /* gamma */
    TEST_ASSERT_EQ_I(d[3], 0);
    ray_release(out);
    ray_release(x);
    ray_release(pat);
    PASS();
}

/* --- like_fn: SYM-vec W8 with empty-SYM (sym 0) mixed in --------------
 * Chunk 5: sym 0 is reserved as the canonical empty string post-`84d6f4dd`.
 * Mixing sid=0 with valid sids exercises the "small string" path inside
 * DICT_PASS where lut[0] is computed against the empty string. */
static test_result_t test_like_fn_sym_vec_w8_empty_sym(void) {
    int64_t alpha = ray_sym_intern("alpha", 5);
    int64_t ids[4] = { alpha, 0, alpha, 0 };  /* 0 = empty SYM */
    ray_t* x = build_sym_vec(RAY_SYM_W8, ids, 4);
    TEST_ASSERT_NOT_NULL(x);
    TEST_ASSERT_FALSE(RAY_IS_ERR(x));
    TEST_ASSERT_EQ_U(x->attrs & RAY_SYM_W_MASK, RAY_SYM_W8);

    /* "*" matches anything including empty → all rows true */
    ray_t* pat_any = ray_str("*", 1);
    ray_t* out_any = ray_like_fn(x, pat_any);
    TEST_ASSERT_NOT_NULL(out_any);
    uint8_t* da = (uint8_t*)ray_data(out_any);
    TEST_ASSERT_EQ_I(da[0], 1);
    TEST_ASSERT_EQ_I(da[1], 1);
    TEST_ASSERT_EQ_I(da[2], 1);
    TEST_ASSERT_EQ_I(da[3], 1);
    ray_release(out_any);
    ray_release(pat_any);

    /* "" pattern (SHAPE_EXACT, lit_len=0) matches only the empty string */
    ray_t* pat_empty = ray_str("", 0);
    ray_t* out_empty = ray_like_fn(x, pat_empty);
    TEST_ASSERT_NOT_NULL(out_empty);
    uint8_t* de = (uint8_t*)ray_data(out_empty);
    TEST_ASSERT_EQ_I(de[0], 0); /* alpha */
    TEST_ASSERT_EQ_I(de[1], 1); /* "" sym */
    TEST_ASSERT_EQ_I(de[2], 0);
    TEST_ASSERT_EQ_I(de[3], 1);
    ray_release(out_empty);
    ray_release(pat_empty);

    ray_release(x);
    PASS();
}

/* --- like_fn: SYM-atom — sym 0 (empty) match against "*" --------------
 * The atom path at strop.c:217-223 reads sym_str(0) which now returns the
 * empty interned string instead of NULL (post-84d6f4dd). */
static test_result_t test_like_fn_sym_atom_empty(void) {
    ray_t* x_empty = ray_sym(0);   /* empty SYM, valid atom */
    ray_t* pat_any = ray_str("*", 1);
    ray_t* out = ray_like_fn(x_empty, pat_any);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    TEST_ASSERT_EQ_I(out->i64, 1); /* "*" matches "" */
    ray_release(out);
    ray_release(pat_any);

    /* Empty pattern also matches empty atom */
    ray_t* pat_empty = ray_str("", 0);
    ray_t* out2 = ray_like_fn(x_empty, pat_empty);
    TEST_ASSERT_EQ_I(out2->i64, 1);
    ray_release(out2);
    ray_release(pat_empty);

    /* Non-empty pattern fails */
    ray_t* pat_x = ray_str("x", 1);
    ray_t* out3 = ray_like_fn(x_empty, pat_x);
    TEST_ASSERT_EQ_I(out3->i64, 0);
    ray_release(out3);
    ray_release(pat_x);

    ray_release(x_empty);
    PASS();
}

/* --- like_fn: SYM-vec W64 with sym 0 mixed in (formerly null_sym_vec) --
 * Re-exercises the rewritten W64 case where sid=0 is now valid (sym table
 * always returns a non-NULL string for sid=0 since b1de30cd). */
static test_result_t test_like_fn_sym_vec_w64_zero(void) {
    int64_t alpha = ray_sym_intern("alpha", 5);
    int64_t beta  = ray_sym_intern("beta",  4);
    int64_t ids[5] = { alpha, 0, beta, 0, alpha };
    ray_t* x = ray_vec_from_raw(RAY_SYM, ids, 5); /* default W64 */
    TEST_ASSERT_NOT_NULL(x);
    TEST_ASSERT_FALSE(RAY_IS_ERR(x));
    TEST_ASSERT_EQ_U(x->attrs & RAY_SYM_W_MASK, RAY_SYM_W64);

    /* "a*" matches alpha, not "" or beta */
    ray_t* pat = ray_str("a*", 2);
    ray_t* out = ray_like_fn(x, pat);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    uint8_t* d = (uint8_t*)ray_data(out);
    TEST_ASSERT_EQ_I(d[0], 1); /* alpha */
    TEST_ASSERT_EQ_I(d[1], 0); /* "" */
    TEST_ASSERT_EQ_I(d[2], 0); /* beta */
    TEST_ASSERT_EQ_I(d[3], 0); /* "" */
    TEST_ASSERT_EQ_I(d[4], 1); /* alpha (cached) */
    ray_release(out);
    ray_release(x);
    ray_release(pat);
    PASS();
}

/* --- like_fn: SYM-vec width matrix with out-of-range sid -------------
 * Forces the out-of-range branch in DICT_PASS (line 297) and ROW_PASS
 * (line 312, falling through to empty_match) for W8 (and by symmetry
 * the W16/W32/W64 paths via the macro expansion).  Out-of-range for W8
 * means sid >= dict_n in the global sym table; we set a sentinel byte
 * value 254 (255 reserved by some platforms; 254 is safely > all
 * interned ids in this test's setup). */
static test_result_t test_like_fn_sym_vec_w8_out_of_range(void) {
    int64_t a = ray_sym_intern("a", 1);
    /* Build manually with a raw out-of-range byte sid (254). */
    ray_t* x = ray_sym_vec_new(RAY_SYM_W8, 3);
    TEST_ASSERT_NOT_NULL(x);
    TEST_ASSERT_FALSE(RAY_IS_ERR(x));
    x->len = 3;
    uint8_t* d = (uint8_t*)ray_data(x);
    d[0] = (uint8_t)a;
    d[1] = 254;          /* sid >= dict_n */
    d[2] = (uint8_t)a;
    TEST_ASSERT_EQ_U(x->attrs & RAY_SYM_W_MASK, RAY_SYM_W8);
    /* Sanity: 254 must be out of dict range to drive the branch. */
    TEST_ASSERT((uint64_t)ray_sym_count() < 254ULL,
                "dict_n must be < 254 to drive the OOR branch");

    /* "*" matches anything → empty_match==1, OOR row falls through to
     * empty_match (line 314 in strop.c). */
    ray_t* pat_any = ray_str("*", 1);
    ray_t* out = ray_like_fn(x, pat_any);
    TEST_ASSERT_NOT_NULL(out);
    uint8_t* o = (uint8_t*)ray_data(out);
    TEST_ASSERT_EQ_I(o[0], 1);
    TEST_ASSERT_EQ_I(o[1], 1); /* OOR → empty_match=1 since "*" matches "" */
    TEST_ASSERT_EQ_I(o[2], 1);
    ray_release(out);
    ray_release(pat_any);

    /* Pattern that does NOT match empty: empty_match==0 → OOR row=0. */
    ray_t* pat_a = ray_str("a", 1);
    ray_t* out2 = ray_like_fn(x, pat_a);
    TEST_ASSERT_NOT_NULL(out2);
    uint8_t* o2 = (uint8_t*)ray_data(out2);
    TEST_ASSERT_EQ_I(o2[0], 1); /* "a" matches "a" */
    TEST_ASSERT_EQ_I(o2[1], 0); /* OOR → empty_match=0 since "a"!="" */
    TEST_ASSERT_EQ_I(o2[2], 1);
    ray_release(out2);
    ray_release(pat_a);

    ray_release(x);
    PASS();
}

/* --- like_fn: SYM-vec — long pattern forces general matcher (use_simple=false)
 * Triggers the `ray_glob_match` arm of DICT_PASS / ROW_PASS rather than
 * the compiled fast path.  Pattern with an interior wildcard (`a*b*c`) has
 * SHAPE_NONE → use_simple=false. */
static test_result_t test_like_fn_sym_vec_general_matcher(void) {
    int64_t s1 = ray_sym_intern("axbyc",   5);
    int64_t s2 = ray_sym_intern("a-b-c",   5);
    int64_t s3 = ray_sym_intern("nope",    4);
    int64_t ids[4] = { s1, s2, s3, s1 };
    ray_t* x = build_sym_vec(RAY_SYM_W8, ids, 4);
    TEST_ASSERT_NOT_NULL(x);
    TEST_ASSERT_FALSE(RAY_IS_ERR(x));
    TEST_ASSERT_EQ_U(x->attrs & RAY_SYM_W_MASK, RAY_SYM_W8);

    /* Interior `*` between literal a/b/c → SHAPE_NONE, exercises
     * ray_glob_match (general matcher) inside DICT_PASS. */
    ray_t* pat = ray_str("a*b*c", 5);
    ray_t* out = ray_like_fn(x, pat);
    TEST_ASSERT_NOT_NULL(out);
    TEST_ASSERT_FALSE(RAY_IS_ERR(out));
    uint8_t* d = (uint8_t*)ray_data(out);
    TEST_ASSERT_EQ_I(d[0], 1);
    TEST_ASSERT_EQ_I(d[1], 1);
    TEST_ASSERT_EQ_I(d[2], 0);
    TEST_ASSERT_EQ_I(d[3], 1);
    ray_release(out);
    ray_release(x);
    ray_release(pat);
    PASS();
}

/* ══════════════════════════════════════════
 * src/ops/glob.[ch] direct coverage — chunks 7-9
 *
 * These tests poke ray_glob_match{,_ci} and ray_glob_compile directly,
 * driving cases that the higher-level rfl tests cannot reach precisely:
 *   • RAY_GLOB_SHAPE_ANY through ray_glob_match_compiled
 *   • RAY_GLOB_SHAPE_NONE default fall-through (caller-contract guard)
 *   • match_class CI branches (line 36 ci=true)
 * ══════════════════════════════════════════ */

/* --- glob_match_compiled: SHAPE_ANY direct hit -----------------------
 * Note: `*` alone compiles to SHAPE_SUFFIX (the trailing-star flag is
 * suppressed when the same `*` is also the leading char — see
 * glob.c:121-123).  To trigger SHAPE_ANY we need both a leading and
 * trailing `*` with empty literal in between, i.e. `**`. */
static test_result_t test_glob_match_compiled_shape_any(void) {
    ray_glob_compiled_t pc = ray_glob_compile("**", 2);
    TEST_ASSERT_EQ_I(pc.shape, RAY_GLOB_SHAPE_ANY);
    /* SHAPE_ANY: every input matches, including empty. */
    TEST_ASSERT_TRUE(ray_glob_match_compiled(&pc, "anything", 8));
    TEST_ASSERT_TRUE(ray_glob_match_compiled(&pc, "", 0));

    /* SHAPE_SUFFIX with empty lit (single `*`) hits the lit_len==0
     * branch in case RAY_GLOB_SHAPE_SUFFIX (line 165 of glob.c). */
    ray_glob_compiled_t pc_star = ray_glob_compile("*", 1);
    TEST_ASSERT_EQ_I(pc_star.shape, RAY_GLOB_SHAPE_SUFFIX);
    TEST_ASSERT_TRUE(ray_glob_match_compiled(&pc_star, "anything", 8));
    TEST_ASSERT_TRUE(ray_glob_match_compiled(&pc_star, "", 0));
    PASS();
}

/* --- glob_match_compiled: SHAPE_NONE caller-contract guard ----------
 * Pattern with interior `*` → SHAPE_NONE.  Calling
 * ray_glob_match_compiled with such a shape is a contract violation;
 * the function must fall through to `return false` (line 196), not
 * silently match everything. */
static test_result_t test_glob_match_compiled_shape_none(void) {
    ray_glob_compiled_t pc = ray_glob_compile("a*b*c", 5);
    TEST_ASSERT_EQ_I(pc.shape, RAY_GLOB_SHAPE_NONE);
    TEST_ASSERT_FALSE(ray_glob_match_compiled(&pc, "axbyc", 5));
    TEST_ASSERT_FALSE(ray_glob_match_compiled(&pc, "anything", 8));
    PASS();
}

/* --- glob_match_compiled: SHAPE_EXACT empty / non-empty -------------- */
static test_result_t test_glob_match_compiled_shape_exact(void) {
    ray_glob_compiled_t pc_empty = ray_glob_compile("", 0);
    TEST_ASSERT_EQ_I(pc_empty.shape, RAY_GLOB_SHAPE_EXACT);
    TEST_ASSERT_TRUE(ray_glob_match_compiled(&pc_empty, "", 0));
    TEST_ASSERT_FALSE(ray_glob_match_compiled(&pc_empty, "x", 1));

    ray_glob_compiled_t pc = ray_glob_compile("hello", 5);
    TEST_ASSERT_EQ_I(pc.shape, RAY_GLOB_SHAPE_EXACT);
    TEST_ASSERT_TRUE(ray_glob_match_compiled(&pc, "hello", 5));
    TEST_ASSERT_FALSE(ray_glob_match_compiled(&pc, "hellx", 5));
    TEST_ASSERT_FALSE(ray_glob_match_compiled(&pc, "hell", 4));
    PASS();
}

/* --- glob_match_ci: case-insensitive class with mixed-case input ---
 * Drives match_class with ci=true (line 34/36 in glob.c).  The
 * ray_glob_match_compiled path skips classes (SHAPE_NONE forces general
 * matcher), so we use ray_glob_match_ci which routes through glob_impl
 * with ci=true. */
static test_result_t test_glob_match_ci_class_branches(void) {
    /* `[A-Z]ello` with ci=true must match lowercase 'h' too. */
    TEST_ASSERT_TRUE (ray_glob_match_ci("hello", 5, "[A-Z]ello", 9));
    TEST_ASSERT_TRUE (ray_glob_match_ci("Hello", 5, "[A-Z]ello", 9));
    TEST_ASSERT_FALSE(ray_glob_match_ci("3ello", 5, "[A-Z]ello", 9));

    /* Negated class with ci. */
    TEST_ASSERT_TRUE (ray_glob_match_ci("3ello", 5, "[!A-Z]ello", 10));
    TEST_ASSERT_FALSE(ray_glob_match_ci("hello", 5, "[!A-Z]ello", 10));
    TEST_ASSERT_FALSE(ray_glob_match_ci("Hello", 5, "[!A-Z]ello", 10));

    /* Single-char class — no range, ci-fold matters. */
    TEST_ASSERT_TRUE(ray_glob_match_ci("Apple", 5, "[a]pple", 7));
    TEST_ASSERT_TRUE(ray_glob_match_ci("apple", 5, "[A]pple", 7));

    /* Mixed-case inside `[]` with ci: both cases match either input. */
    TEST_ASSERT_TRUE(ray_glob_match_ci("Apple", 5, "[Aa]pple", 8));
    TEST_ASSERT_TRUE(ray_glob_match_ci("apple", 5, "[Aa]pple", 8));
    PASS();
}

/* --- glob_match: punctuation / digit / non-ascii classes ----------- */
static test_result_t test_glob_match_class_edge(void) {
    /* Digit range. */
    TEST_ASSERT_TRUE (ray_glob_match("5", 1, "[0-9]", 5));
    TEST_ASSERT_FALSE(ray_glob_match("a", 1, "[0-9]", 5));

    /* Single-char class containing meta-char. */
    TEST_ASSERT_TRUE (ray_glob_match("?", 1, "[?]", 3));
    TEST_ASSERT_TRUE (ray_glob_match("*", 1, "[*]", 3));

    /* Empty class-content — no chars between `[` and `]`.  After `[`
     * the matcher loops while `first || p[i] != ']'`, sees `]` after
     * first iteration… actually `[]` is the open bracket immediately
     * followed by `]` — the matcher accepts `]` first then fails to
     * find the closing `]`.  Documented behaviour: no match. */
    TEST_ASSERT_FALSE(ray_glob_match("a", 1, "[]", 2));

    /* ']' as first char of class is literal (allowed by spec). */
    TEST_ASSERT_TRUE(ray_glob_match("]", 1, "[]]", 3));

    /* Hyphen-trailing class `[a-]` — `-` is literal because there is
     * no third char.  Loop hits the else branch (not a range). */
    TEST_ASSERT_TRUE (ray_glob_match("-", 1, "[a-]", 4));
    TEST_ASSERT_TRUE (ray_glob_match("a", 1, "[a-]", 4));
    TEST_ASSERT_FALSE(ray_glob_match("b", 1, "[a-]", 4));

    /* Range that does not match — exercises i+=3 with no match. */
    TEST_ASSERT_FALSE(ray_glob_match("9", 1, "[a-z]", 5));

    /* Unterminated class — implementation accepts the partial class
     * up to end-of-pattern.  Documenting the behaviour, not enforcing
     * a stricter contract. */
    TEST_ASSERT_TRUE(ray_glob_match("a", 1, "[abc", 4));
    PASS();
}

/* ---- Suite definition -------------------------------------------------- */


/* ---- ray_sym_intern_batch (#542 fix 1) ---------------------------------- */

/* A batch intern must be indistinguishable from the same sequence of
 * ray_sym_intern calls: same ids, same dotted-segment caching, same
 * treatment of "" (the SYM null, id 0). */
static test_result_t test_sym_intern_batch_matches_intern(void) {
    static const char* names[] = { "batch_a", "batch_b", "batch_a", ".ns.batch_c", "" };
    static const size_t lens[] = { 7, 7, 7, 11, 0 };
    const char* strs[5];
    uint32_t    hashes[5];
    int64_t     got[5];

    for (int i = 0; i < 5; i++) {
        strs[i]   = names[i];
        hashes[i] = (uint32_t)ray_hash_bytes(names[i], lens[i]);
    }

    TEST_ASSERT_EQ_I(ray_sym_intern_batch(hashes, strs, lens, 5, got), 0);

    /* Re-interning through the single-cell path must return the same ids. */
    for (int i = 0; i < 5; i++)
        TEST_ASSERT_EQ_I(got[i], ray_sym_intern(names[i], lens[i]));

    TEST_ASSERT_EQ_I(got[0], got[2]);   /* duplicate -> same id */
    TEST_ASSERT_EQ_I(got[4], 0);        /* "" is the SYM null  */
    PASS();
}

/* Dotted names interned in a batch must get their segments cached, exactly
 * as ray_sym_intern does — env lookup depends on it. */
static test_result_t test_sym_intern_batch_caches_segments(void) {
    const char* strs[1]   = { ".ns.deep" };
    size_t      lens[1]   = { 8 };
    uint32_t    hashes[1] = { (uint32_t)ray_hash_bytes(".ns.deep", 8) };
    int64_t     got[1];

    TEST_ASSERT_EQ_I(ray_sym_intern_batch(hashes, strs, lens, 1, got), 0);
    TEST_ASSERT_TRUE(ray_sym_is_dotted(got[0]));

    const int64_t* segs = NULL;
    TEST_ASSERT_EQ_I(ray_sym_segs(got[0], &segs), 2);
    TEST_ASSERT_NOT_NULL(segs);
    TEST_ASSERT_EQ_I(segs[0], ray_sym_intern(".ns", 3));
    TEST_ASSERT_EQ_I(segs[1], ray_sym_intern("deep", 4));
    PASS();
}

static test_result_t test_sym_intern_batch_empty(void) {
    int64_t out[1] = { -7 };
    TEST_ASSERT_EQ_I(ray_sym_intern_batch(NULL, NULL, NULL, 0, out), 0);
    TEST_ASSERT_EQ_I(out[0], -7);   /* untouched */
    PASS();
}

/* ---- SYM vector deserialization (#542 fix 1, decode side) --------------- */

/* Build a RAY_SYM_W64 vector from names, round-trip it through ser/de, and
 * require the decoded ids to be identical to the originals. */
static test_result_t sym_serde_roundtrip_names(const char** names, int64_t n) {
    ray_t* v = ray_sym_vec_new(RAY_SYM_W64, n);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    v->len = n;
    int64_t* d = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++)
        d[i] = ray_sym_intern(names[i], strlen(names[i]));

    ray_t* bytes = ray_ser(v);
    TEST_ASSERT_FALSE(RAY_IS_ERR(bytes));
    ray_t* back = ray_de(bytes);
    TEST_ASSERT_FALSE(RAY_IS_ERR(back));
    TEST_ASSERT_EQ_I(back->type, RAY_SYM);
    TEST_ASSERT_EQ_I(back->len, n);

    const int64_t* b = (const int64_t*)ray_data(back);
    for (int64_t i = 0; i < n; i++) {
        TEST_ASSERT_EQ_I(b[i], d[i]);
        /* Borrowed atom — valid for the sym table's lifetime, not released. */
        ray_t* s = ray_sym_str(b[i]);
        TEST_ASSERT_NOT_NULL(s);
        TEST_ASSERT_EQ_U(ray_str_len(s), strlen(names[i]));
        if (strlen(names[i]))
            TEST_ASSERT_MEM_EQ(strlen(names[i]), ray_str_ptr(s), names[i]);
    }

    ray_release(back);
    ray_release(bytes);
    ray_release(v);
    PASS();
}

/* Heavy duplication is the tickerplant case: a 'side' column of two
 * distinct values repeated across the batch. */
static test_result_t test_sym_serde_vec_duplicates(void) {
    static const char* names[12] = {
        "B", "A", "B", "A", "B", "A", "B", "A", "B", "A", "B", "A"
    };
    return sym_serde_roundtrip_names(names, 12);
}

/* Duplicates mixed with "" (SYM null) and dotted names. */
static test_result_t test_sym_serde_vec_mixed(void) {
    static const char* names[8] = {
        "bfu", "", ".ns.deep", "bfu", "", "bfu", ".ns.deep", "zzz"
    };
    return sym_serde_roundtrip_names(names, 8);
}

/* All-distinct, past the dedupe table's initial capacity, so the decode's
 * open-addressing table has to grow/probe heavily. */
static test_result_t test_sym_serde_vec_high_cardinality(void) {
    enum { N = 500 };
    static char  bufs[N][24];
    const char*  names[N];
    for (int i = 0; i < N; i++) {
        snprintf(bufs[i], sizeof(bufs[i]), "BFU:BTCUSDT%d", i);
        names[i] = bufs[i];
    }
    return sym_serde_roundtrip_names(names, N);
}

/* A single-element vector exercises the smallest dedupe table. */
static test_result_t test_sym_serde_vec_single(void) {
    static const char* names[1] = { "solo" };
    return sym_serde_roundtrip_names(names, 1);
}

static test_result_t test_sym_serde_vec_empty(void) {
    ray_t* v = ray_sym_vec_new(RAY_SYM_W64, 0);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    v->len = 0;
    ray_t* bytes = ray_ser(v);
    TEST_ASSERT_FALSE(RAY_IS_ERR(bytes));
    ray_t* back = ray_de(bytes);
    TEST_ASSERT_FALSE(RAY_IS_ERR(back));
    TEST_ASSERT_EQ_I(back->type, RAY_SYM);
    TEST_ASSERT_EQ_I(back->len, 0);
    ray_release(back);
    ray_release(bytes);
    ray_release(v);
    PASS();
}

/* A SYM vector whose last cell has no NUL terminator: the decoder must
 * report a domain error rather than run off the end of the buffer.  Built
 * by hand — ray_de rejects a truncated envelope before the vector body. */
static test_result_t test_sym_serde_vec_unterminated(void) {
    /* [type][attrs][int64 count=2]["aa\0" "bb" with no trailing NUL] */
    uint8_t wire[1 + 1 + 8 + 5];
    wire[0] = (uint8_t)RAY_SYM;
    wire[1] = 0;
    int64_t count = 2;
    memcpy(wire + 2, &count, 8);
    memcpy(wire + 10, "aa\0bb", 5);

    int64_t len  = (int64_t)sizeof(wire);
    ray_t*  back = ray_de_raw(wire, &len);
    TEST_ASSERT_TRUE(RAY_IS_ERR(back));
    ray_error_free(back);
    PASS();
}

/* Pool workers that intern (a pure pmap body making symbols) grow the
 * table while other workers read a dotted name's data and strings without
 * the lock.  Every task interns names of its own and, between interns,
 * reads the dotted data of `grow.probe.path` and the string of an early id,
 * so the reads run while other tasks cross capacity boundaries (from 256
 * ids up past 2^15).  A table that moved or freed an array under its
 * readers crashed, or raced as TSan reports. */
#define SYM_GROW_PER_TASK 12000
typedef struct {
    int64_t dotted, early, head, tail;
    _Atomic(int64_t) bad;
} sym_grow_ctx_t;

static void sym_grow_task(void* arg, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id; (void)end;
    sym_grow_ctx_t* c = arg;
    char name[48];
    for (int64_t j = 0; j < SYM_GROW_PER_TASK; j++) {
        int n = snprintf(name, sizeof name, "grow_%lld_%lld", (long long)start, (long long)j);
        if (ray_sym_intern(name, (size_t)n) < 0) atomic_fetch_add(&c->bad, 1);
        for (int r = 0; r < 4; r++) {
            const int64_t* segs = NULL;
            if (!ray_sym_is_dotted(c->dotted) || ray_sym_segs(c->dotted, &segs) != 3 ||
                segs[0] != c->head || segs[2] != c->tail)
                atomic_fetch_add(&c->bad, 1);
            ray_t* s = ray_sym_str(c->early);
            if (!s || ray_str_len(s) != 5) atomic_fetch_add(&c->bad, 1);
        }
    }
}

static test_result_t test_sym_grow_under_readers(void) {
    ray_pool_t* pool = ray_pool_get();
    if (!pool || pool->n_workers == 0) SKIP("needs pool workers");
    sym_grow_ctx_t c = { .bad = 0 };
    c.early  = ray_sym_intern("early", 5);
    c.dotted = ray_sym_intern("grow.probe.path", 15);
    c.head   = ray_sym_find("grow", 4);
    c.tail   = ray_sym_find("path", 4);
    TEST_ASSERT_TRUE(c.early >= 0 && c.dotted >= 0 && c.head >= 0 && c.tail >= 0);
    uint32_t tasks = ray_pool_total_workers(pool);
    if (tasks > 8) tasks = 8;
    uint32_t before = ray_sym_count();
    ray_pool_dispatch_n(pool, sym_grow_task, &c, tasks);
    TEST_ASSERT_EQ_I(atomic_load(&c.bad), 0);
    TEST_ASSERT_EQ_U(ray_sym_count(), before + tasks * SYM_GROW_PER_TASK);
    /* every name the workers made resolves to its own string */
    char name[48];
    for (uint32_t t = 0; t < tasks; t++)
        for (int64_t j = 0; j < SYM_GROW_PER_TASK; j += 997) {
            int n = snprintf(name, sizeof name, "grow_%u_%lld", t, (long long)j);
            int64_t id = ray_sym_find(name, (size_t)n);
            TEST_ASSERT_TRUE(id >= 0);
            ray_t* s = ray_sym_str(id);
            TEST_ASSERT_TRUE(s && ray_str_len(s) == (size_t)n &&
                             memcmp(ray_str_ptr(s), name, (size_t)n) == 0);
        }
    PASS();
}

/* Threads outside the pool (an embedder's, an IPC server's) may read a
 * symbol's string and look names up while another thread interns
 * (include/rayforce.h on ray_sym_str).  Nothing they read is moved or
 * freed, so they take no lock: with the symbol lock held here (as a thread
 * loading a mapped file's names holds it), a reader thread's ray_sym_str,
 * ray_sym_find, ray_sym_intern (of a name the table has, and of a new one),
 * ray_sym_is_dotted and ray_sym_segs all return.  A reader that waited for
 * the lock would never set `done`, and the join below would not return. */
typedef struct {
    int64_t id, dotted;
    _Atomic(int) done;
    _Atomic(int) bad;
} sym_lockfree_t;

static void sym_lockfree_reader(void* arg) {
    sym_lockfree_t* w = arg;
    int bad = 0;
    ray_t* s = ray_sym_str(w->id);
    bad += !(s && ray_str_len(s) == 5);
    bad += ray_sym_find("watch", 5) != w->id;
    bad += ray_sym_intern("watch", 5) != w->id;
    int64_t fresh = ray_sym_intern("watch_new_name", 14);
    bad += fresh < 0 || ray_sym_find("watch_new_name", 14) != fresh;
    const int64_t* segs = NULL;
    bad += !ray_sym_is_dotted(w->dotted) || ray_sym_segs(w->dotted, &segs) != 2;
    atomic_store(&w->bad, bad);
    atomic_store_explicit(&w->done, 1, memory_order_release);
}

static test_result_t test_sym_thread_readers_lock_free(void) {
    sym_lockfree_t w = { .done = 0, .bad = 0 };
    w.id = ray_sym_intern("watch", 5);
    w.dotted = ray_sym_intern("watch.path", 10);
    TEST_ASSERT_TRUE(w.id >= 0 && w.dotted >= 0);
    _Atomic(int)* lock = (_Atomic(int)*)ray_sym_test_lock_addr();
    while (atomic_exchange_explicit(lock, 1, memory_order_acquire)) RAY_CPU_RELAX();
    ray_thread_t th;
    if (ray_thread_create(&th, sym_lockfree_reader, &w) != RAY_OK) {
        atomic_store_explicit(lock, 0, memory_order_release);
        SKIP("no thread");
    }
    while (!atomic_load_explicit(&w.done, memory_order_acquire)) RAY_CPU_RELAX();
    atomic_store_explicit(lock, 0, memory_order_release);
    ray_thread_join(th);
    TEST_ASSERT_EQ_I(atomic_load(&w.bad), 0);
    PASS();
}

/* Pool tasks and threads outside the pool intern at the same time: every
 * one of them the same new names (in the same order, so they race for each)
 * and names of its own in between.  A name gets one id whoever interns it
 * first, an id handed out has its string at once, and the ids stay dense:
 * the count grows by exactly the number of distinct names, every id below
 * it has a string, and that string interns back to the id. */
#define SYM_RACE_SHARED 6000
#define SYM_RACE_PARTS  10            /* 8 tasks and 2 threads at most */
static int64_t sym_race_ids[SYM_RACE_PARTS][SYM_RACE_SHARED];
typedef struct {
    _Atomic(int64_t) bad;
    _Atomic(uint32_t) next_slot;
    _Atomic(int) go;
    uint32_t parts;            /* participants expected */
    int64_t* ids;              /* per participant, SYM_RACE_SHARED each */
} sym_race_ctx_t;
/* Participants that have reached shared name j: each waits a moment for
 * the others before interning it, so that they intern it at once.  The
 * wait is bounded (two tasks may run on one thread, one after the other)
 * and nothing depends on it but how hard the name is raced for. */
static _Atomic(uint32_t) sym_race_arrived[SYM_RACE_SHARED];
static inline void sym_race_meet(sym_race_ctx_t* c, int j) {
    atomic_fetch_add(&sym_race_arrived[j], 1);
    for (int w = 0; w < 3000 && atomic_load_explicit(&sym_race_arrived[j], memory_order_relaxed) < c->parts; w++)
        RAY_CPU_RELAX();
}

static void sym_race_body(sym_race_ctx_t* c) {
    uint32_t me = atomic_fetch_add(&c->next_slot, 1);
    int64_t* ids = c->ids + (size_t)me * SYM_RACE_SHARED;
    char name[64];
    int64_t bad = 0;
    for (int j = 0; j < SYM_RACE_SHARED; j++) {
        int n = snprintf(name, sizeof name, "race_shared_name_%d", j);
        sym_race_meet(c, j);
        int64_t id = ray_sym_intern(name, (size_t)n);
        ids[j] = id;
        ray_t* s = id >= 0 ? ray_sym_str(id) : NULL;
        bad += !s || ray_str_len(s) != (size_t)n || memcmp(ray_str_ptr(s), name, (size_t)n) != 0;
        bad += ray_sym_find(name, (size_t)n) != id;
        if (j & 1) continue;
        n = snprintf(name, sizeof name, "race_own_%u_%d", me, j);
        id = ray_sym_intern(name, (size_t)n);
        s = id >= 0 ? ray_sym_str(id) : NULL;
        bad += !s || ray_str_len(s) != (size_t)n || memcmp(ray_str_ptr(s), name, (size_t)n) != 0;
    }
    atomic_fetch_add(&c->bad, bad);
}
static void sym_race_task(void* arg, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id; (void)start; (void)end;
    sym_race_body(arg);
}
static void sym_race_thread(void* arg) {
    sym_race_ctx_t* c = arg;
    while (!atomic_load_explicit(&c->go, memory_order_acquire)) RAY_CPU_RELAX();
    sym_race_body(c);
}

static test_result_t test_sym_intern_race_exact_ids(void) {
    ray_pool_t* pool = ray_pool_get();
    if (!pool || pool->n_workers == 0) SKIP("needs pool workers");
    enum { OUTSIDE = 2 };
    uint32_t tasks = ray_pool_total_workers(pool);
    if (tasks > 8) tasks = 8;
    sym_race_ctx_t c = { .bad = 0, .next_slot = 0, .go = 0, .parts = tasks + OUTSIDE };
    c.ids = &sym_race_ids[0][0];
    memset(sym_race_arrived, 0, sizeof sym_race_arrived);
    uint32_t before = ray_sym_count();
    ray_thread_t th[OUTSIDE];
    int started = 0;
    for (; started < OUTSIDE; started++)
        if (ray_thread_create(&th[started], sym_race_thread, &c) != RAY_OK) break;
    atomic_store_explicit(&c.go, 1, memory_order_release);
    ray_pool_dispatch_n(pool, sym_race_task, &c, tasks);
    for (int i = 0; i < started; i++) ray_thread_join(th[i]);
    uint32_t parts = tasks + (uint32_t)started;
    TEST_ASSERT_EQ_U(atomic_load(&c.next_slot), parts);
    TEST_ASSERT_EQ_I(atomic_load(&c.bad), 0);
    /* one id per shared name, the same in every participant's eyes */
    for (uint32_t p = 1; p < parts; p++)
        TEST_ASSERT_TRUE(memcmp(c.ids, c.ids + (size_t)p * SYM_RACE_SHARED,
                                SYM_RACE_SHARED * sizeof(int64_t)) == 0);
    uint32_t after = ray_sym_count();
    TEST_ASSERT_EQ_U(after, before + SYM_RACE_SHARED + parts * (SYM_RACE_SHARED / 2));
    for (uint32_t id = before; id < after; id++) {
        ray_t* s = ray_sym_str(id);
        TEST_ASSERT_NOT_NULL(s);
        TEST_ASSERT_EQ_I(ray_sym_find(ray_str_ptr(s), ray_str_len(s)), (int64_t)id);
        TEST_ASSERT_EQ_I(ray_sym_intern(ray_str_ptr(s), ray_str_len(s)), (int64_t)id);
    }
    TEST_ASSERT_EQ_U(ray_sym_count(), after);
    PASS();
}

/* The same with dotted names: every participant interns the same new
 * dotted names, whose segments are new too and shared between names.  A
 * dotted name's id is never seen without its dotted data: right after the
 * intern returns, on whichever thread, the name is dotted and its segments
 * are the ids of its parts. */
#define SYM_DOT_NAMES 3000
static void sym_dot_task(void* arg, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id; (void)start; (void)end;
    sym_race_ctx_t* c = arg;
    uint32_t me = atomic_fetch_add(&c->next_slot, 1);
    int64_t* ids = c->ids + (size_t)me * SYM_RACE_SHARED;
    char name[64], seg[32];
    int64_t bad = 0;
    for (int j = 0; j < SYM_DOT_NAMES; j++) {
        int n = snprintf(name, sizeof name, "dz%d.dm%d.dleaf", j % 7, j);
        sym_race_meet(c, j);
        int64_t id = ray_sym_intern(name, (size_t)n);
        ids[j] = id;
        const int64_t* segs = NULL;
        if (id < 0 || !ray_sym_is_dotted(id) || ray_sym_segs(id, &segs) != 3) { bad++; continue; }
        int sn = snprintf(seg, sizeof seg, "dz%d", j % 7);
        bad += segs[0] != ray_sym_find(seg, (size_t)sn);
        sn = snprintf(seg, sizeof seg, "dm%d", j);
        bad += segs[1] != ray_sym_find(seg, (size_t)sn);
        bad += segs[2] != ray_sym_find("dleaf", 5);
        bad += ray_sym_is_dotted(segs[1]);
        ray_t* s = ray_sym_str(segs[1]);
        bad += !s || ray_str_len(s) != (size_t)sn || memcmp(ray_str_ptr(s), seg, (size_t)sn) != 0;
    }
    atomic_fetch_add(&c->bad, bad);
}

static test_result_t test_sym_intern_race_dotted(void) {
    ray_pool_t* pool = ray_pool_get();
    if (!pool || pool->n_workers == 0) SKIP("needs pool workers");
    uint32_t tasks = ray_pool_total_workers(pool);
    if (tasks > 8) tasks = 8;
    sym_race_ctx_t c = { .bad = 0, .next_slot = 0, .go = 0, .parts = tasks };
    c.ids = &sym_race_ids[0][0];
    memset(sym_race_arrived, 0, sizeof sym_race_arrived);
    uint32_t before = ray_sym_count();
    ray_pool_dispatch_n(pool, sym_dot_task, &c, tasks);
    TEST_ASSERT_EQ_I(atomic_load(&c.bad), 0);
    for (uint32_t p = 1; p < tasks; p++)
        TEST_ASSERT_TRUE(memcmp(c.ids, c.ids + (size_t)p * SYM_RACE_SHARED,
                                SYM_DOT_NAMES * sizeof(int64_t)) == 0);
    /* the names, a middle segment each, seven heads and one leaf */
    TEST_ASSERT_EQ_U(ray_sym_count(), before + 2 * SYM_DOT_NAMES + 7 + 1);
    PASS();
}

/* Threads outside the pool read while pool tasks grow the table: strings,
 * lookups, dotted data, and the flat array of ray_sym_strings_borrow, which
 * must stay valid and unchanged below the count it came with however far
 * the table grows afterwards. */
typedef struct {
    sym_grow_ctx_t* g;
    _Atomic(int) stop;
    _Atomic(int64_t) bad, rounds;
} sym_outside_ctx_t;

static void sym_outside_reader(void* arg) {
    sym_outside_ctx_t* o = arg;
    sym_grow_ctx_t* c = o->g;
    ray_t** first = NULL; uint32_t first_n = 0;
    ray_sym_strings_borrow(&first, &first_n);
    int64_t bad = 0, rounds = 0;
    do {
        const int64_t* segs = NULL;
        bad += !ray_sym_is_dotted(c->dotted) || ray_sym_segs(c->dotted, &segs) != 3 ||
               segs[0] != c->head || segs[2] != c->tail;
        ray_t* s = ray_sym_str(c->early);
        bad += !s || ray_str_len(s) != 5;
        bad += ray_sym_find("early", 5) != c->early;
        ray_t** now = NULL; uint32_t n = 0;
        ray_sym_strings_borrow(&now, &n);
        bad += n < first_n || !now;
        /* a newer array and the first one agree on every id the first has */
        for (uint32_t i = 0; now && i < first_n; i += 37)
            bad += first[i] != now[i] || first[i] != ray_sym_str(i);
        /* the newest ids are there too */
        if (now && n) bad += now[n - 1] != ray_sym_str(n - 1) || !now[n - 1];
        rounds++;
    } while (!atomic_load_explicit(&o->stop, memory_order_acquire));
    atomic_fetch_add(&o->bad, bad);
    atomic_fetch_add(&o->rounds, rounds);
}

static test_result_t test_sym_grow_under_thread_borrowers(void) {
    ray_pool_t* pool = ray_pool_get();
    if (!pool || pool->n_workers == 0) SKIP("needs pool workers");
    sym_grow_ctx_t c = { .bad = 0 };
    c.early  = ray_sym_intern("early", 5);
    c.dotted = ray_sym_intern("grow.probe.path", 15);
    c.head   = ray_sym_find("grow", 4);
    c.tail   = ray_sym_find("path", 4);
    TEST_ASSERT_TRUE(c.early >= 0 && c.dotted >= 0 && c.head >= 0 && c.tail >= 0);
    sym_outside_ctx_t o = { .g = &c, .stop = 0, .bad = 0, .rounds = 0 };
    enum { READERS = 3 };
    ray_thread_t th[READERS];
    int started = 0;
    for (; started < READERS; started++)
        if (ray_thread_create(&th[started], sym_outside_reader, &o) != RAY_OK) break;
    uint32_t tasks = ray_pool_total_workers(pool);
    if (tasks > 8) tasks = 8;
    uint32_t before = ray_sym_count();
    ray_pool_dispatch_n(pool, sym_grow_task, &c, tasks);
    atomic_store_explicit(&o.stop, 1, memory_order_release);
    for (int i = 0; i < started; i++) ray_thread_join(th[i]);
    TEST_ASSERT_EQ_I(atomic_load(&c.bad), 0);
    TEST_ASSERT_EQ_I(atomic_load(&o.bad), 0);
    TEST_ASSERT_TRUE(atomic_load(&o.rounds) >= started);
    TEST_ASSERT_EQ_U(ray_sym_count(), before + tasks * SYM_GROW_PER_TASK);
    PASS();
}

/* An id is published last.  A thread that finds a new name in the table
 * learns its id the moment the interning thread stores it into the name's
 * atom, and may use it at once: by then strings[id] and, for a dotted name,
 * the dotted bit and the segments must be there.  The seam runs on the
 * interning thread right before that store. */
static _Atomic(int64_t) sym_gap_calls, sym_gap_bad;
static void sym_gap_check(uint32_t id) {
    atomic_fetch_add(&sym_gap_calls, 1);
    ray_t* s = ray_sym_str(id);
    if (!s) { atomic_fetch_add(&sym_gap_bad, 1); return; }
    bool has_dot = ray_str_len(s) > 2 && memchr(ray_str_ptr(s) + 1, '.', ray_str_len(s) - 2) != NULL;
    const int64_t* segs = NULL;
    if (has_dot && (!ray_sym_is_dotted(id) || ray_sym_segs(id, &segs) < 2 || !ray_sym_str(segs[0])))
        atomic_fetch_add(&sym_gap_bad, 1);
}

static test_result_t test_sym_id_published_last(void) {
    atomic_store(&sym_gap_calls, 0);
    atomic_store(&sym_gap_bad, 0);
    ray_sym_test_assign_gap(sym_gap_check);
    char name[48];
    for (int j = 0; j < 2000; j++) {
        int n = snprintf(name, sizeof name, j % 3 ? "gap_plain_%d_%d" : "gap%d.mid%d.leaf", j % 11, j);
        if (ray_sym_intern(name, (size_t)n) < 0) { ray_sym_test_assign_gap(NULL); FAIL("intern"); }
    }
    ray_sym_test_assign_gap(NULL);
    TEST_ASSERT_TRUE(atomic_load(&sym_gap_calls) >= 2000);
    TEST_ASSERT_EQ_I(atomic_load(&sym_gap_bad), 0);
    PASS();
}

/* A hash table that is full to the last slot, with no larger one to move
 * into (out of memory, here a test seam that refuses new tables): a search
 * for a name it does not hold wraps the whole table and must end there,
 * and an intern of a new name must fail rather than spin.  Once tables can
 * be made again the same interns succeed, and every name interned before,
 * in the full table, is still found from the table that follows it. */
static test_result_t test_sym_full_table_wraps(void) {
    uint32_t before = ray_sym_count();
    char name[32];
    ray_sym_test_refuse_tables(true);
    int made = 0;
    for (; made < 4096; made++) {
        int n = snprintf(name, sizeof name, "wrap_%d", made);
        if (ray_sym_intern(name, (size_t)n) < 0) break;
    }
    /* the first table has 256 slots; it took names until none was free */
    TEST_ASSERT_EQ_U(before + (uint32_t)made, 256);
    TEST_ASSERT_EQ_U(ray_sym_count(), 256);
    TEST_ASSERT_EQ_I(ray_sym_find("wrap_absent", 11), -1);
    TEST_ASSERT_EQ_I(ray_sym_intern("wrap_absent", 11), -1);
    TEST_ASSERT_EQ_U(ray_sym_count(), 256);
    for (int j = 0; j < made; j++) {
        int n = snprintf(name, sizeof name, "wrap_%d", j);
        TEST_ASSERT_EQ_I(ray_sym_find(name, (size_t)n), (int64_t)before + j);
    }
    ray_sym_test_refuse_tables(false);
    TEST_ASSERT_EQ_I(ray_sym_intern("wrap_absent", 11), 256);
    for (int j = made; j < made + 3000; j++) {
        int n = snprintf(name, sizeof name, "wrap_%d", j);
        TEST_ASSERT_EQ_I(ray_sym_intern(name, (size_t)n), (int64_t)before + j + 1);
    }
    for (int j = 0; j < made + 3000; j++) {
        int n = snprintf(name, sizeof name, "wrap_%d", j);
        TEST_ASSERT_EQ_I(ray_sym_find(name, (size_t)n), (int64_t)before + j + (j >= made));
    }
    PASS();
}

/* A runtime symbol file holding a name with a NUL byte (one an older writer
 * saved; the file is length-prefixed), mapped lazily: the name marks the
 * table when it is materialized, and a serialize that first resolves it in
 * the plain loop (past the encode cache's sample of a high-cardinality
 * vector) refuses it. */
static test_result_t test_sym_serde_vec_lazy_nul(void) {
    char path[512];
    snprintf(path, sizeof path, "%s/lazy_nul.sym", ray_test_tmp_root());
    enum { N = 300 };
    int64_t ids[N + 1];
    for (int i = 0; i < N; i++) {
        char nm[32];
        int n = snprintf(nm, sizeof nm, "lazy_nul_filler_%d", i);
        ids[i] = ray_sym_intern(nm, (size_t)n);
    }
    ids[N] = ray_sym_intern("lazyQnul", 8);
    TEST_ASSERT_EQ_I(ray_sym_save(path), RAY_OK);

    static char buf[1 << 16];
    FILE* f = fopen(path, "rb");
    TEST_ASSERT_NOT_NULL(f);
    size_t got = fread(buf, 1, sizeof buf, f);
    fclose(f);
    TEST_ASSERT_TRUE(got > 0 && got < sizeof buf);
    size_t at = 0;
    while (at + 8 <= got && memcmp(buf + at, "lazyQnul", 8) != 0) at++;
    TEST_ASSERT_TRUE(at + 8 <= got);
    buf[at + 4] = '\0';
    f = fopen(path, "wb");
    TEST_ASSERT_NOT_NULL(f);
    TEST_ASSERT_EQ_U(fwrite(buf, 1, got, f), got);
    fclose(f);

    ray_sym_destroy();
    (void)ray_sym_init();
    ray_sym_test_set_lazy_min_bytes(1);   /* map this small file lazily, as a big one is */
    ray_err_t loaded = ray_sym_load(path);
    ray_sym_test_set_lazy_min_bytes(0);
    TEST_ASSERT_EQ_I(loaded, RAY_OK);

    ray_t* v = ray_sym_vec_new(RAY_SYM_W64, N + 1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    v->len = N + 1;
    memcpy(ray_data(v), ids, sizeof ids);
    ray_t* bytes = ray_ser(v);
    TEST_ASSERT_TRUE(RAY_IS_ERR(bytes));
    TEST_ASSERT_STR_EQ(ray_err_code(bytes), "domain");
    TEST_ASSERT_TRUE(ray_error_msg() && strstr(ray_error_msg(), "'lazy\\000nul'"));
    ray_error_free(bytes);
    ray_release(v);
    remove(path);
    char lk[600];
    snprintf(lk, sizeof lk, "%s.lk", path);
    remove(lk);
    PASS();
}

/* Ruling 8-2: the symbol lock shares a 64-byte line with neither the
 * table nor the init flag. */
static test_result_t test_sym_lock_own_line(void) {
    uintptr_t l = ray_sym_test_lock_addr();
    uintptr_t t = ray_sym_test_table_addr();
    TEST_ASSERT_EQ_U(l % 64, 0);
    TEST_ASSERT_TRUE(l + 64 <= t || t + ray_sym_test_table_size() <= l);
    TEST_ASSERT_TRUE(ray_sym_test_inited_addr() / 64 != l / 64);
    PASS();
}

const test_entry_t sym_entries[] = {
    { "sym/init_destroy", test_sym_init_destroy, sym_setup, sym_teardown },
    { "sym/intern_basic", test_sym_intern_basic, sym_setup, sym_teardown },
    { "sym/intern_duplicate", test_sym_intern_duplicate, sym_setup, sym_teardown },
    { "sym/find_existing", test_sym_find_existing, sym_setup, sym_teardown },
    { "sym/find_missing", test_sym_find_missing, sym_setup, sym_teardown },
    { "sym/str_roundtrip", test_sym_str_roundtrip, sym_setup, sym_teardown },
    { "sym/count", test_sym_count, sym_setup, sym_teardown },
    { "sym/many", test_sym_many, sym_setup, sym_teardown },
    { "sym/bulk", test_sym_bulk, sym_setup, sym_teardown },
    { "sym/save_load_roundtrip", test_sym_save_load_roundtrip, sym_setup, sym_teardown },
    { "sym/save_rewrite_stable_ids", test_sym_save_rewrite_stable_ids, sym_setup, sym_teardown },
    { "sym/load_corrupt", test_sym_load_corrupt, sym_setup, sym_teardown },
    { "sym/load_truncated", test_sym_load_truncated, sym_setup, sym_teardown },
    { "sym/load_lazy_mismatch", test_sym_load_lazy_mismatch, sym_setup, sym_teardown },
    { "sym/load_missing", test_sym_load_missing, sym_setup, sym_teardown },
    { "sym/dotted_detect", test_sym_dotted_detect, sym_setup, sym_teardown },
    { "sym/dotted_segments", test_sym_dotted_segments, sym_setup, sym_teardown },
    { "sym/dotted_triple", test_sym_dotted_triple, sym_setup, sym_teardown },
    { "sym/dotted_idempotent", test_sym_dotted_idempotent, sym_setup, sym_teardown },
    { "sym/dotted_empty_segment", test_sym_dotted_rejects_empty_segment, sym_setup, sym_teardown },
    { "sym/save_load_dotted", test_sym_save_load_dotted, sym_setup, sym_teardown },
    { "sym/load_legacy_dotted", test_sym_load_legacy_dotted, sym_setup, sym_teardown },
    { "sym/rebuild_segments_contract", test_sym_rebuild_segments_contract, sym_setup, sym_teardown },
    { "sym/dotted_reintern_retries_cache", test_sym_dotted_reintern_retries_cache, sym_setup, sym_teardown },
    { "sym/dotted_repeat_segment", test_sym_dotted_repeat_segment, sym_setup, sym_teardown },
    { "sym/cache_segs_repeat_segment", test_sym_cache_segs_repeat_segment, sym_setup, sym_teardown },
    { "sym/save_load_repeat_segment", test_sym_save_load_repeat_segment, sym_setup, sym_teardown },
    { "sym/intern_atomic_cache", test_sym_intern_atomic_cache, sym_setup, sym_teardown },
    { "sym/intern_atomic_no_orphans", test_sym_intern_atomic_no_orphans, sym_setup, sym_teardown },
    { "sym/intern_long_segments", test_sym_intern_long_segments, sym_setup, sym_teardown },
    { "sym/bytes_upper_covers_arena", test_sym_bytes_upper_covers_arena, sym_setup, sym_teardown },

    /* ray_sym_name_fn (src/ops/strop.c) */
    { "sym/name_fn/atom_i64",           test_sym_name_fn_atom_i64,         sym_setup, sym_teardown },
    { "sym/name_fn/atom_negative_id",   test_sym_name_fn_atom_negative_id, sym_setup, sym_teardown },
    { "sym/name_fn/atom_unknown_id",    test_sym_name_fn_atom_unknown_id,  sym_setup, sym_teardown },
    { "sym/name_fn/vec_i64",            test_sym_name_fn_vec_i64,          sym_setup, sym_teardown },
    { "sym/name_fn/vec_invalid_id",     test_sym_name_fn_vec_invalid_id,   sym_setup, sym_teardown },
    { "sym/name_fn/passthrough_atom",   test_sym_name_fn_passthrough_atom, sym_setup, sym_teardown },
    { "sym/name_fn/passthrough_vec",    test_sym_name_fn_passthrough_vec,  sym_setup, sym_teardown },
    { "sym/name_fn/empty_i64_vec",      test_sym_name_fn_empty_i64_vec,    sym_setup, sym_teardown },
    { "sym/name_fn/empty_sym_vec",      test_sym_name_fn_empty_sym_vec,    sym_setup, sym_teardown },
    { "sym/name_fn/wrong_type",         test_sym_name_fn_wrong_type,       sym_setup, sym_teardown },

    /* src/table/sym.h inline-fn coverage */
    { "sym/dict_width_w32_w64",         test_sym_dict_width_w32_w64,       sym_setup, sym_teardown },
    { "sym/elem_size_non_sym",          test_sym_elem_size_non_sym,        sym_setup, sym_teardown },
    { "sym/read_write_all_widths",      test_sym_read_write_all_widths,    sym_setup, sym_teardown },

    /* src/table/sym.c body coverage */
    { "sym/cache_segs_trailing_dot",    test_sym_cache_segs_trailing_dot,  sym_setup, sym_teardown },
    { "sym/save_null_path",             test_sym_save_null_path,           sym_setup, sym_teardown },
    { "sym/load_null_path",             test_sym_load_null_path,           sym_setup, sym_teardown },
    { "sym/load_non_list",              test_sym_load_non_list,            sym_setup, sym_teardown },
    { "sym/load_shorter_snapshot_ok",   test_sym_load_shorter_snapshot_ok, sym_setup, sym_teardown },
    { "sym/load_prefix_mismatch",       test_sym_load_prefix_mismatch,     sym_setup, sym_teardown },
    { "sym/load_id_mismatch",           test_sym_load_id_mismatch,         sym_setup, sym_teardown },
    { "sym/save_overwrites_foreign_file", test_sym_save_overwrites_foreign_file, sym_setup, sym_teardown },
    { "sym/intern_prehashed_basic",     test_sym_intern_prehashed_basic,   sym_setup, sym_teardown },
    { "sym/str_invalid_id",             test_sym_str_invalid_id,           sym_setup, sym_teardown },
    { "sym/id_past_32_bits",            test_sym_id_past_32_bits,          sym_setup, sym_teardown },
    { "sym/is_dotted_invalid_id",       test_sym_is_dotted_invalid_id,     sym_setup, sym_teardown },
    { "sym/segs_invalid_id",            test_sym_segs_invalid_id,          sym_setup, sym_teardown },
    { "sym/accessors_uninitialized",    test_sym_accessors_uninitialized,  sym_setup, sym_teardown },
    { "sym/find_after_grow",            test_sym_find_after_grow,          sym_setup, sym_teardown },
    { "sym/ensure_cap_zero",            test_sym_ensure_cap_zero,          sym_setup, sym_teardown },
    { "sym/ensure_cap_large",           test_sym_ensure_cap_large,         sym_setup, sym_teardown },
    { "sym/dotted_leading_dot",         test_sym_dotted_leading_dot,       sym_setup, sym_teardown },

    /* Additional sym.c coverage: load/save edge cases */
    { "sym/load_neg_disk_count",        test_sym_load_neg_disk_count,      sym_setup, sym_teardown },
    { "sym/load_slen_overflow",         test_sym_load_slen_overflow,       sym_setup, sym_teardown },
    { "sym/load_prefix_mismatch_strl",  test_sym_load_prefix_mismatch_strl,sym_setup, sym_teardown },
    { "sym/load_trailing_junk",         test_sym_load_trailing_junk,       sym_setup, sym_teardown },
    { "sym/load_long_path",             test_sym_load_long_path,           sym_setup, sym_teardown },
    { "sym/save_long_path",             test_sym_save_long_path,           sym_setup, sym_teardown },
    { "sym/cache_segs_many_dots",       test_sym_cache_segs_many_dots,     sym_setup, sym_teardown },
    { "sym/load_no_parent_dir",          test_sym_load_no_parent_dir,       sym_setup, sym_teardown },
    { "sym/save_tmppath_overflow",      test_sym_save_tmppath_overflow,    sym_setup, sym_teardown },
    { "sym/save_replaces_divergent_file", test_sym_save_replaces_divergent_file, sym_setup, sym_teardown },

    /* Lazy-load path + save error paths */
    { "sym/lazy_load_basic",            test_sym_lazy_load_basic,          sym_setup, sym_teardown },
    { "sym/save_tmp_blocked",           test_sym_save_tmp_blocked,         sym_setup, sym_teardown },

    /* ray_like_fn (src/ops/strop.c) — vector and sym-atom paths */
    { "sym/like_fn/bad_pattern_type",  test_like_fn_bad_pattern_type,    sym_setup, sym_teardown },
    { "sym/like_fn/str_atom_exact",    test_like_fn_str_atom_exact,      sym_setup, sym_teardown },
    { "sym/like_fn/str_atom_star",     test_like_fn_str_atom_star,       sym_setup, sym_teardown },
    { "sym/like_fn/str_atom_question", test_like_fn_str_atom_question,   sym_setup, sym_teardown },
    { "sym/like_fn/str_atom_class",    test_like_fn_str_atom_char_class, sym_setup, sym_teardown },
    { "sym/like_fn/str_atom_neg_class",test_like_fn_str_atom_neg_class,  sym_setup, sym_teardown },
    { "sym/like_fn/sym_atom_match",    test_like_fn_sym_atom_match,      sym_setup, sym_teardown },
    { "sym/like_fn/sym_atom_null_sym", test_like_fn_sym_atom_null_sym,   sym_setup, sym_teardown },
    { "sym/like_fn/sym_vec",           test_like_fn_sym_vec,             sym_setup, sym_teardown },
    { "sym/like_fn/sym_vec_null_sym",  test_like_fn_sym_vec_null_sym,    sym_setup, sym_teardown },
    { "sym/like_fn/str_vec",           test_like_fn_str_vec,             sym_setup, sym_teardown },
    { "sym/like_fn/str_vec_question",  test_like_fn_str_vec_question,    sym_setup, sym_teardown },
    { "sym/like_fn/wrong_type",        test_like_fn_wrong_type,          sym_setup, sym_teardown },
    { "sym/like_fn/empty_pattern",     test_like_fn_empty_pattern,       sym_setup, sym_teardown },

    /* SYM-LIKE width matrix and empty-SYM (chunks 1, 2, 5) */
    { "sym/like_fn/sym_vec_w8",                 test_like_fn_sym_vec_w8,                 sym_setup, sym_teardown },
    { "sym/like_fn/sym_vec_w16",                test_like_fn_sym_vec_w16,                sym_setup, sym_teardown },
    { "sym/like_fn/sym_vec_w32",                test_like_fn_sym_vec_w32,                sym_setup, sym_teardown },
    { "sym/like_fn/sym_vec_w8_empty_sym",       test_like_fn_sym_vec_w8_empty_sym,       sym_setup, sym_teardown },
    { "sym/like_fn/sym_atom_empty",             test_like_fn_sym_atom_empty,             sym_setup, sym_teardown },
    { "sym/like_fn/sym_vec_w64_zero",           test_like_fn_sym_vec_w64_zero,           sym_setup, sym_teardown },
    { "sym/like_fn/sym_vec_w8_out_of_range",    test_like_fn_sym_vec_w8_out_of_range,    sym_setup, sym_teardown },
    { "sym/like_fn/sym_vec_general_matcher",    test_like_fn_sym_vec_general_matcher,    sym_setup, sym_teardown },

    /* glob.c direct (chunks 7-9) */
    { "sym/glob/match_compiled_shape_any",      test_glob_match_compiled_shape_any,      sym_setup, sym_teardown },
    { "sym/glob/match_compiled_shape_none",     test_glob_match_compiled_shape_none,     sym_setup, sym_teardown },
    { "sym/glob/match_compiled_shape_exact",    test_glob_match_compiled_shape_exact,    sym_setup, sym_teardown },
    { "sym/glob/match_ci_class_branches",       test_glob_match_ci_class_branches,       sym_setup, sym_teardown },
    { "sym/glob/match_class_edge",              test_glob_match_class_edge,              sym_setup, sym_teardown },

    /* ray_sym_intern_batch + SYM vector decode (#542) */
    { "sym/intern_batch/matches_intern",   test_sym_intern_batch_matches_intern,  sym_setup, sym_teardown },
    { "sym/intern_batch/caches_segments",  test_sym_intern_batch_caches_segments, sym_setup, sym_teardown },
    { "sym/intern_batch/empty",            test_sym_intern_batch_empty,           sym_setup, sym_teardown },
    { "sym/serde/vec_duplicates",          test_sym_serde_vec_duplicates,         sym_setup, sym_teardown },
    { "sym/serde/vec_mixed",               test_sym_serde_vec_mixed,              sym_setup, sym_teardown },
    { "sym/serde/vec_high_cardinality",    test_sym_serde_vec_high_cardinality,   sym_setup, sym_teardown },
    { "sym/serde/vec_single",              test_sym_serde_vec_single,             sym_setup, sym_teardown },
    { "sym/serde/vec_empty",               test_sym_serde_vec_empty,              sym_setup, sym_teardown },
    { "sym/lock_own_line", test_sym_lock_own_line, sym_setup, sym_teardown },
    { "sym/grow_under_readers", test_sym_grow_under_readers, sym_setup, sym_teardown },
    { "sym/thread_readers_lock_free", test_sym_thread_readers_lock_free, sym_setup, sym_teardown },
    { "sym/intern_race_exact_ids", test_sym_intern_race_exact_ids, sym_setup, sym_teardown },
    { "sym/intern_race_dotted", test_sym_intern_race_dotted, sym_setup, sym_teardown },
    { "sym/grow_under_thread_borrowers", test_sym_grow_under_thread_borrowers, sym_setup, sym_teardown },
    { "sym/id_published_last", test_sym_id_published_last, sym_setup, sym_teardown },
    { "sym/full_table_wraps", test_sym_full_table_wraps, sym_setup, sym_teardown },
    { "sym/serde/vec_unterminated",        test_sym_serde_vec_unterminated,       sym_setup, sym_teardown },
    { "sym/serde/vec_lazy_nul",            test_sym_serde_vec_lazy_nul,           sym_setup, sym_teardown },

    { NULL, NULL, NULL, NULL },
};
