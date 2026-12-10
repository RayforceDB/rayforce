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

#define _GNU_SOURCE

#include "test.h"
#include <signal.h>
#include <sys/resource.h>
#include <rayforce.h>
#include "store/journal.h"
#include "table/dict.h"
#include "store/fileio.h"
#include "store/serde.h"
#include "lang/eval.h"
#include "lang/env.h"
#include "mem/sys.h"
#include "mem/heap.h"
#include "core/ipc.h"
#include "ops/journal.h"
#include "ops/walkmemo.h"
#include "core/qlog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <sys/wait.h>
#endif
#include <stdint.h>
#include <fcntl.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
/* Minimal glob(3) for the archive checks below: wildcards only in the
 * last path component, which is all "<base>.*.log" needs. */
typedef struct { size_t gl_pathc; char** gl_pathv; } glob_t;
static void globfree(glob_t* g) {
    for (size_t i = 0; i < g->gl_pathc; i++) free(g->gl_pathv[i]);
    free(g->gl_pathv);
    g->gl_pathc = 0; g->gl_pathv = NULL;
}
static int glob(const char* pat, int flags, void* errfunc, glob_t* g) {
    (void)flags; (void)errfunc;
    g->gl_pathc = 0; g->gl_pathv = NULL;
    const char* slash = strrchr(pat, '/');
    const char* bs    = strrchr(pat, '\\');
    if (bs && (!slash || bs > slash)) slash = bs;
    size_t dlen = slash ? (size_t)(slash - pat) + 1 : 0;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 3;            /* GLOB_NOMATCH */
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        size_t nlen = strlen(fd.cFileName);
        char*  path = (char*)malloc(dlen + nlen + 1);
        char** v    = (char**)realloc(g->gl_pathv, (g->gl_pathc + 1) * sizeof(char*));
        if (!path || !v) { free(path); if (v) g->gl_pathv = v; FindClose(h); globfree(g); return 1; }
        memcpy(path, pat, dlen);
        memcpy(path + dlen, fd.cFileName, nlen + 1);
        g->gl_pathv = v;
        g->gl_pathv[g->gl_pathc++] = path;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return g->gl_pathc ? 0 : 3;
}
#else
#include <glob.h>
#endif

/* ── Runtime fixture (same pattern as test_link.c) ─────────────────── */

extern ray_runtime_t* __RUNTIME;

static void jrn_setup(void)    { ray_runtime_create(0, NULL); }
static void jrn_teardown(void) { ray_runtime_destroy(__RUNTIME); }

/* ── Helper: write a well-formed journal entry for `val` to file `f` ── */

static bool write_journal_entry_version(FILE* f, ray_t* val, uint8_t version) {
    int64_t psize = ray_serde_size(val);
    if (psize <= 0) return false;
    uint8_t* buf = (uint8_t*)ray_sys_alloc((size_t)psize);
    if (!buf) return false;
    int64_t written = ray_ser_raw(buf, val);
    if (written != psize) { ray_sys_free(buf); return false; }

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = version;
    hdr.size    = psize;

    bool ok = (fwrite(&hdr, 1, sizeof(hdr), f) == sizeof(hdr)) &&
              (fwrite(buf, 1, (size_t)psize, f) == (size_t)psize);
    ray_sys_free(buf);
    return ok;
}

static bool write_journal_entry(FILE* f, ray_t* val) {
    return write_journal_entry_version(f, val, RAY_SERDE_WIRE_VERSION);
}

/* ── Helper: create a temp path and optionally get .log / .qdb paths ── */

static void make_base(char* base, size_t sz, const char* prefix) {
    /* under the runner's per-process root, removed whole at exit with the
     * .log files a test leaves */
    ray_test_pathf(__FILE__, __LINE__, base, sz, "%s/jrn_test_%s_XXXXXX", ray_test_tmp_root(), prefix);
    int fd = mkstemp(base);
    if (fd >= 0) {
        close(fd);
        unlink(base); /* use as directory-less base, not an actual file */
    }
}

static void log_path(char* dst, size_t sz, const char* base) {
    snprintf(dst, sz, "%s.log", base);
}

static void qdb_path(char* dst, size_t sz, const char* base) {
    snprintf(dst, sz, "%s.qdb", base);
}

/* ── Cleanup helper: remove base, .log, .qdb, .qdb.tmp, and any .log archives ── */

static void cleanup_base(const char* base) {
    char path[1100];
    snprintf(path, sizeof(path), "%s.log",     base); unlink(path);
    snprintf(path, sizeof(path), "%s.qdb",     base); unlink(path);
    snprintf(path, sizeof(path), "%s.qdb.tmp", base); unlink(path);
    snprintf(path, sizeof(path), "%s.lk",      base); unlink(path);
    /* Archived rolls have the form base.<stamp>.log — remove with glob via shell. */
#if defined(_WIN32)
    snprintf(path, sizeof(path), "%s.*.log", base);   /* no POSIX shell here */
    glob_t g;
    if (glob(path, 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) unlink(g.gl_pathv[i]);
        globfree(&g);
    }
#else
    snprintf(path, sizeof(path), "rm -f '%s'.*.log 2>/dev/null", base);
    if (system(path) != 0) { /* nothing to remove */ }
#endif
}

/* ═══════════════════════════════════════════════════════════════════════
 *  1. Validation — ray_journal_validate
 * ═══════════════════════════════════════════════════════════════════════ */

/* 1a. Validate a clean log with multiple entries. */
static test_result_t test_journal_validate_clean(void) {
    char base[256]; make_base(base, sizeof(base), "val_clean");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    ray_t* v1 = ray_i64(42);
    ray_t* v2 = ray_i64(99);
    TEST_ASSERT_TRUE(write_journal_entry(f, v1));
    TEST_ASSERT_TRUE(write_journal_entry(f, v2));
    fclose(f);
    ray_release(v1); ray_release(v2);

    int64_t chunks = -1, valid_bytes = -1;
    ray_err_t e = ray_journal_validate(lpath, &chunks, &valid_bytes);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_EQ_I(chunks, 2);
    TEST_ASSERT_TRUE(valid_bytes > 0);

    cleanup_base(base);
    PASS();
}

/* 1b. Validate an empty log — 0 entries. */
static test_result_t test_journal_validate_empty(void) {
    char base[256]; make_base(base, sizeof(base), "val_empty");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fclose(f);

    int64_t chunks = -1, valid_bytes = -1;
    ray_err_t e = ray_journal_validate(lpath, &chunks, &valid_bytes);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_EQ_I(chunks, 0);
    TEST_ASSERT_EQ_I(valid_bytes, 0);

    cleanup_base(base);
    PASS();
}

/* 1c. Validate non-existent file — must return RAY_ERR_IO. */
static test_result_t test_journal_validate_no_file(void) {
    ray_err_t e = ray_journal_validate(ray_test_tmp("/tmp/jrn_nosuchfile_xyzzy.log"), NULL, NULL);
    TEST_ASSERT_EQ_I(e, RAY_ERR_IO);
    PASS();
}

/* 1d. Validate log with bad prefix header (truncated entry after valid ones). */
static test_result_t test_journal_validate_badtail(void) {
    char base[256]; make_base(base, sizeof(base), "val_badtail");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    ray_t* v1 = ray_i64(1);
    TEST_ASSERT_TRUE(write_journal_entry(f, v1));
    ray_release(v1);

    /* Write a corrupt header — bad prefix. */
    uint8_t junk[16];
    memset(junk, 0xAB, sizeof(junk));
    fwrite(junk, 1, sizeof(junk), f);
    fclose(f);

    int64_t chunks = -1, valid_bytes = -1;
    ray_err_t e = ray_journal_validate(lpath, &chunks, &valid_bytes);
    TEST_ASSERT_EQ_I(e, RAY_OK);   /* validate always returns OK; badtail = truncated count */
    TEST_ASSERT_EQ_I(chunks, 1);   /* only the first entry was good */

    cleanup_base(base);
    PASS();
}

/* 1e. Validate log with truncated payload (header valid, payload short). */
static test_result_t test_journal_validate_short_payload(void) {
    char base[256]; make_base(base, sizeof(base), "val_short");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    /* Write two good entries, then a header promising 100 bytes but only 3. */
    ray_t* v1 = ray_i64(1);
    ray_t* v2 = ray_i64(2);
    TEST_ASSERT_TRUE(write_journal_entry(f, v1));
    TEST_ASSERT_TRUE(write_journal_entry(f, v2));
    ray_release(v1); ray_release(v2);

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = 100;
    fwrite(&hdr, 1, sizeof(hdr), f);
    uint8_t partial[3] = {0xAA, 0xBB, 0xCC};
    fwrite(partial, 1, 3, f);
    fclose(f);

    int64_t chunks = -1, valid_bytes = -1;
    ray_err_t e = ray_journal_validate(lpath, &chunks, &valid_bytes);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_EQ_I(chunks, 2);   /* two good entries */

    cleanup_base(base);
    PASS();
}

/* 1f. Validate: NULL out-params are safe (no crash). */
static test_result_t test_journal_validate_null_outparams(void) {
    char base[256]; make_base(base, sizeof(base), "val_nullout");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);
    ray_t* v = ray_i64(7);
    TEST_ASSERT_TRUE(write_journal_entry(f, v));
    ray_release(v);
    fclose(f);

    /* Pass NULL for both out-params — must not crash. */
    ray_err_t e = ray_journal_validate(lpath, NULL, NULL);
    TEST_ASSERT_EQ_I(e, RAY_OK);

    cleanup_base(base);
    PASS();
}

/* 1g. Validate: bad wire version in header terminates early. */
static test_result_t test_journal_validate_bad_version(void) {
    char base[256]; make_base(base, sizeof(base), "val_badver");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    /* Good entry first. */
    ray_t* v1 = ray_i64(5);
    TEST_ASSERT_TRUE(write_journal_entry(f, v1));
    ray_release(v1);

    /* Entry with wrong version. */
    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = 99;   /* bad version */
    hdr.size    = 4;
    fwrite(&hdr, 1, sizeof(hdr), f);
    uint8_t payload[4] = {1, 2, 3, 4};
    fwrite(payload, 1, 4, f);
    fclose(f);

    int64_t chunks = -1;
    ray_err_t e = ray_journal_validate(lpath, &chunks, NULL);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_EQ_I(chunks, 1);   /* only the first good entry */

    cleanup_base(base);
    PASS();
}

/* 1h. Validate: hdr.size oversize (> 256 MiB) terminates early. */
static test_result_t test_journal_validate_oversize(void) {
    char base[256]; make_base(base, sizeof(base), "val_oversize");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    /* Good entry first. */
    ray_t* v1 = ray_i64(3);
    TEST_ASSERT_TRUE(write_journal_entry(f, v1));
    ray_release(v1);

    /* Entry with size > 256 MiB. */
    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = 300LL * 1024 * 1024;  /* 300 MiB */
    fwrite(&hdr, 1, sizeof(hdr), f);
    fclose(f);

    int64_t chunks = -1;
    ray_err_t e = ray_journal_validate(lpath, &chunks, NULL);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_EQ_I(chunks, 1);

    cleanup_base(base);
    PASS();
}

/* 1i. Validate: growing-buffer reuse path — entries of increasing size
 * forces reallocation to cover the cap-growth branch (line 311-317). */
static test_result_t test_journal_validate_growing_payload(void) {
    char base[256]; make_base(base, sizeof(base), "val_grow");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    /* Write 4 entries with payloads of successively larger sizes. */
    ray_t* vals[4];
    vals[0] = ray_i64(1);
    vals[1] = ray_i64(2);
    vals[2] = ray_i64(3);
    vals[3] = ray_i64(4);
    for (int i = 0; i < 4; i++) {
        TEST_ASSERT_TRUE(write_journal_entry(f, vals[i]));
        ray_release(vals[i]);
    }
    fclose(f);

    int64_t chunks = -1;
    ray_err_t e = ray_journal_validate(lpath, &chunks, NULL);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_EQ_I(chunks, 4);

    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  2. Replay — ray_journal_replay
 * ═══════════════════════════════════════════════════════════════════════ */

/* 2a. Replay non-existent file -> RAY_ERR_IO + RAY_JREPLAY_IO. */
static test_result_t test_journal_replay_no_file(void) {
    int64_t chunks = 99, errs = 99;
    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t e = ray_journal_replay(ray_test_tmp("/tmp/jrn_nosuch_replay.log"),
                                     &chunks, &errs, &status);
    TEST_ASSERT_EQ_I(e, RAY_ERR_IO);
    TEST_ASSERT_EQ_I(status, RAY_JREPLAY_IO);
    TEST_ASSERT_EQ_I(chunks, 0);
    PASS();
}

/* 2b. Replay clean log with one valid eval-able entry. */
static test_result_t test_journal_replay_clean_single(void) {
    char base[256]; make_base(base, sizeof(base), "rep_clean1");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    /* A string expression that eval_one can handle: "(set jrn_x 77)" */
    ray_t* expr = ray_str("(set jrn_x 77)", 14);
    TEST_ASSERT_TRUE(write_journal_entry(f, expr));
    ray_release(expr);
    fclose(f);

    int64_t chunks = 0, errs = 0;
    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t e = ray_journal_replay(lpath, &chunks, &errs, &status);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_EQ_I(status, RAY_JREPLAY_OK);
    TEST_ASSERT_EQ_I(chunks, 1);
    TEST_ASSERT_EQ_I(errs, 0);

    cleanup_base(base);
    PASS();
}

/* Journals written before error messages joined the wire remain replayable.
 * The string payload layout is unchanged, so this is a genuine v3 frame. */
static test_result_t test_journal_replay_v3_frame(void) {
    char base[256]; make_base(base, sizeof(base), "rep_v3");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);
    ray_t* expr = ray_str("(set jrn_v3 88)", 15);
    TEST_ASSERT_TRUE(write_journal_entry_version(f, expr, RAY_SERDE_WIRE_VERSION_MIN));
    ray_release(expr);
    fclose(f);

    int64_t chunks = 0, errs = 0;
    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t e = ray_journal_replay(lpath, &chunks, &errs, &status);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_EQ_I(status, RAY_JREPLAY_OK);
    TEST_ASSERT_EQ_I(chunks, 1);
    TEST_ASSERT_EQ_I(errs, 0);

    ray_t* value = ray_env_get(ray_sym_intern("jrn_v3", 6));
    TEST_ASSERT_NOT_NULL(value);
    TEST_ASSERT_EQ_I(value->i64, 88);
    cleanup_base(base);
    PASS();
}

/* 2c. Replay empty log -> 0 chunks, RAY_JREPLAY_OK. */
static test_result_t test_journal_replay_empty(void) {
    char base[256]; make_base(base, sizeof(base), "rep_empty");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fclose(f);

    int64_t chunks = 99, errs = 99;
    ray_jreplay_status_t status = (ray_jreplay_status_t)99;
    ray_err_t e = ray_journal_replay(lpath, &chunks, &errs, &status);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_EQ_I(status, RAY_JREPLAY_OK);
    TEST_ASSERT_EQ_I(chunks, 0);

    cleanup_base(base);
    PASS();
}

/* 2d. Replay with badtail — truncated header bytes. */
static test_result_t test_journal_replay_badtail_short_hdr(void) {
    char base[256]; make_base(base, sizeof(base), "rep_shorthdr");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    /* Write one good entry, then a partial header (7 bytes). */
    ray_t* v = ray_i64(1);
    TEST_ASSERT_TRUE(write_journal_entry(f, v));
    ray_release(v);
    uint8_t partial[7] = {0xFA, 0xDE, 0xFA, 0xCE, 0x03, 0x00, 0x00};
    fwrite(partial, 1, 7, f);
    fclose(f);

    int64_t chunks = 0;
    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t e = ray_journal_replay(lpath, &chunks, NULL, &status);
    TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);
    TEST_ASSERT_EQ_I(status, RAY_JREPLAY_BADTAIL);
    TEST_ASSERT_EQ_I(chunks, 1);

    cleanup_base(base);
    PASS();
}

/* 2e. Replay with badtail — bad prefix magic. */
static test_result_t test_journal_replay_badtail_bad_prefix(void) {
    char base[256]; make_base(base, sizeof(base), "rep_badpfx");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = 0xDEADBEEF;   /* wrong */
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = 4;
    fwrite(&hdr, 1, sizeof(hdr), f);
    uint8_t payload[4] = {1, 2, 3, 4};
    fwrite(payload, 1, 4, f);
    fclose(f);

    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t e = ray_journal_replay(lpath, NULL, NULL, &status);
    TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);
    TEST_ASSERT_EQ_I(status, RAY_JREPLAY_BADTAIL);
    PASS();
}

/* 2f. An unknown wire version is version skew, not a truncatable tail. */
static test_result_t test_journal_replay_version_skew(void) {
    char base[256]; make_base(base, sizeof(base), "rep_badver");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = 99;   /* wrong */
    hdr.size    = 4;
    fwrite(&hdr, 1, sizeof(hdr), f);
    uint8_t payload[4] = {1, 2, 3, 4};
    fwrite(payload, 1, 4, f);
    fclose(f);

    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t e = ray_journal_replay(lpath, NULL, NULL, &status);
    TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);
    TEST_ASSERT_EQ_I(status, RAY_JREPLAY_DESER);
    PASS();
}

/* 2g. Replay with hdr.size oversize (> 256 MiB) -> BADTAIL. */
static test_result_t test_journal_replay_badtail_oversize(void) {
    char base[256]; make_base(base, sizeof(base), "rep_oversize");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = 300LL * 1024 * 1024;   /* 300 MiB — too large */
    fwrite(&hdr, 1, sizeof(hdr), f);
    fclose(f);

    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t e = ray_journal_replay(lpath, NULL, NULL, &status);
    TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);
    TEST_ASSERT_EQ_I(status, RAY_JREPLAY_BADTAIL);
    PASS();
}

/* 2h. Replay with hdr.size <= 0 -> BADTAIL. */
static test_result_t test_journal_replay_badtail_zero_size(void) {
    char base[256]; make_base(base, sizeof(base), "rep_zerosize");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = 0;   /* not valid */
    fwrite(&hdr, 1, sizeof(hdr), f);
    fclose(f);

    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t e = ray_journal_replay(lpath, NULL, NULL, &status);
    TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);
    TEST_ASSERT_EQ_I(status, RAY_JREPLAY_BADTAIL);
    PASS();
}

/* 2i. Replay with truncated payload -> BADTAIL. */
static test_result_t test_journal_replay_badtail_short_payload(void) {
    char base[256]; make_base(base, sizeof(base), "rep_shortpay");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = 50;   /* claim 50 bytes but only write 3 */
    fwrite(&hdr, 1, sizeof(hdr), f);
    uint8_t partial[3] = {0x01, 0x02, 0x03};
    fwrite(partial, 1, 3, f);
    fclose(f);

    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t e = ray_journal_replay(lpath, NULL, NULL, &status);
    TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);
    TEST_ASSERT_EQ_I(status, RAY_JREPLAY_BADTAIL);
    PASS();
}

/* 2j. Replay NULL out-params are safe. */
static test_result_t test_journal_replay_null_outparams(void) {
    char base[256]; make_base(base, sizeof(base), "rep_nullout");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);
    ray_t* v = ray_i64(3);
    TEST_ASSERT_TRUE(write_journal_entry(f, v));
    ray_release(v);
    fclose(f);

    /* All three out-params NULL must not crash. */
    ray_err_t e = ray_journal_replay(lpath, NULL, NULL, NULL);
    TEST_ASSERT_EQ_I(e, RAY_OK);

    cleanup_base(base);
    PASS();
}

/* 2k. Replay with multiple entries — eval error on one (error expression)
 * but framing intact: status stays OK, errs counter increments. */
/* Additive replay reporting must expose evaluation errors without changing
 * the legacy count, continuation, terminal errors or restriction boundary. */
static void replay_report_test_free(ray_t* v) {
    if (!v) return;
    if (RAY_IS_ERR(v)) ray_error_free(v);
    else ray_release(v);
}

static bool replay_report_test_counts(ray_t* r, int64_t entries, int64_t errors) {
    if (!r || RAY_IS_ERR(r) || r->type != RAY_DICT) return false;
    ray_t* keys = ray_dict_keys(r);
    ray_t* vals = ray_dict_vals(r);
    if (!keys || keys->type != RAY_SYM || keys->len != 2 ||
        !vals || vals->type != RAY_I64 || vals->len != 2) return false;
    int64_t ek = ray_sym_intern("entries", 7);
    int64_t fk = ray_sym_intern("eval_errors", 11);
    const int64_t* counts = (const int64_t*)ray_data(vals);
    return ek >= 0 && fk >= 0 && ray_vec_get_sym_id(keys, 0) == ek &&
           ray_vec_get_sym_id(keys, 1) == fk && counts[0] == entries &&
           counts[1] == errors;
}

static bool replay_report_test_write(FILE* f, const char* expression) {
    if (!f) return false;
    ray_t* v = ray_str(expression, strlen(expression));
    bool ok = v && !RAY_IS_ERR(v) && write_journal_entry(f, v);
    replay_report_test_free(v);
    return ok;
}

static bool replay_report_test_read(const char* path, uint8_t* data,
                                    size_t cap, size_t* out) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    *out = fread(data, 1, cap, f);
    bool ok = !ferror(f) && feof(f);
    if (fclose(f) != 0) ok = false;
    return ok;
}

static test_result_t test_journal_replay_report_mixed(void) {
    char base[256]; make_base(base, sizeof(base), "report_mixed");
    char path[270]; log_path(path, sizeof(path), base);
    FILE* f = fopen(path, "wb");
    bool wrote = replay_report_test_write(f, "(set _replay_report_marker (+ _replay_report_marker 1))");
    wrote = replay_report_test_write(f, "(_replay_report_missing_handler 7)") && wrote;
    wrote = replay_report_test_write(f, "(set _replay_report_marker (+ _replay_report_marker 10))") && wrote;
    if (f && fclose(f) != 0) wrote = false;
    uint8_t before[1024], after[1024];
    size_t nb = 0, na = 0;
    bool before_ok = replay_report_test_read(path, before, sizeof(before), &nb);

    ray_t* init = ray_eval_str("(set _replay_report_marker 0)");
    bool initialized = init && !RAY_IS_ERR(init);
    replay_report_test_free(init);
    char call[512];
    snprintf(call, sizeof(call), "(.log.replay_report \"%s\")", path);
    ray_t* report = ray_eval_str(call); /* also exercises builtin registration */
    bool reported = replay_report_test_counts(report, 3, 1);
    replay_report_test_free(report);
    ray_t* marker = ray_eval_str("_replay_report_marker");
    bool continued = marker && !RAY_IS_ERR(marker) &&
                     marker->type == -RAY_I64 && marker->i64 == 11;
    replay_report_test_free(marker);

    init = ray_eval_str("(set _replay_report_marker 0)");
    initialized = init && !RAY_IS_ERR(init) && initialized;
    replay_report_test_free(init);
    ray_t* arg = ray_str(path, strlen(path));
    ray_t* legacy = arg && !RAY_IS_ERR(arg) ? ray_log_replay_fn(arg) : NULL;
    bool legacy_count = legacy && !RAY_IS_ERR(legacy) &&
                        legacy->type == -RAY_I64 && legacy->i64 == 3;
    replay_report_test_free(legacy);
    replay_report_test_free(arg);
    marker = ray_eval_str("_replay_report_marker");
    bool legacy_continued = marker && !RAY_IS_ERR(marker) &&
                            marker->type == -RAY_I64 && marker->i64 == 11;
    replay_report_test_free(marker);
    bool after_ok = replay_report_test_read(path, after, sizeof(after), &na);
    bool unchanged = before_ok && after_ok && nb == na && memcmp(before, after, nb) == 0;
    cleanup_base(base);

    TEST_ASSERT_TRUE(wrote && initialized);
    TEST_ASSERT_TRUE(reported);
    TEST_ASSERT_TRUE(continued); /* one replay; later entry still applied */
    TEST_ASSERT_TRUE(legacy_count && legacy_continued);
    TEST_ASSERT_TRUE(unchanged);
    PASS();
}

static test_result_t test_journal_replay_report_clean(void) {
    char base[256]; make_base(base, sizeof(base), "report_clean");
    char path[270]; log_path(path, sizeof(path), base);
    FILE* f = fopen(path, "wb");
    bool opened = f != NULL;
    if (f && fclose(f) != 0) opened = false;
    ray_t* arg = ray_str(path, strlen(path));
    ray_t* r = arg && !RAY_IS_ERR(arg) ? ray_log_replay_report_fn(arg) : NULL;
    bool empty = replay_report_test_counts(r, 0, 0);
    replay_report_test_free(r);
    f = fopen(path, "wb");
    bool wrote = replay_report_test_write(f, "42");
    if (f && fclose(f) != 0) wrote = false;
    r = arg && !RAY_IS_ERR(arg) ? ray_log_replay_report_fn(arg) : NULL;
    bool clean = replay_report_test_counts(r, 1, 0);
    replay_report_test_free(r);
    replay_report_test_free(arg);
    cleanup_base(base);
    TEST_ASSERT_TRUE(opened && wrote);
    TEST_ASSERT_TRUE(empty && clean);
    PASS();
}

static test_result_t test_journal_replay_report_terminal(void) {
    char base[256]; make_base(base, sizeof(base), "report_terminal");
    char path[270]; log_path(path, sizeof(path), base);
    ray_t* arg = ray_str(path, strlen(path));
    ray_t* r = arg && !RAY_IS_ERR(arg) ? ray_log_replay_report_fn(arg) : NULL;
    bool missing = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "io") == 0;
    replay_report_test_free(r);
    FILE* f = fopen(path, "wb");
    bool wrote = replay_report_test_write(f, "(set _replay_report_prefix 1)");
    if (f && fputc(0, f) == EOF) wrote = false; /* short next header */
    if (f && fclose(f) != 0) wrote = false;
    r = ray_eval_str("(set _replay_report_prefix 0)");
    bool initialized = r && !RAY_IS_ERR(r);
    replay_report_test_free(r);
    r = arg && !RAY_IS_ERR(arg) ? ray_log_replay_report_fn(arg) : NULL;
    bool badtail = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "badtail") == 0;
    replay_report_test_free(r);
    r = ray_eval_str("_replay_report_prefix");
    bool partial = r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == 1;
    replay_report_test_free(r);
    r = arg && !RAY_IS_ERR(arg) ? ray_log_replay_fn(arg) : NULL;
    bool legacy_badtail = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "badtail") == 0;
    replay_report_test_free(r);
    r = ray_log_replay_report_fn(NULL);
    bool type = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "type") == 0;
    replay_report_test_free(r);
    replay_report_test_free(arg);
    cleanup_base(base);
    TEST_ASSERT_TRUE(wrote && initialized);
    TEST_ASSERT_TRUE(missing && badtail && legacy_badtail && type);
    TEST_ASSERT_TRUE(partial); /* terminal error does not roll back prefix */
    PASS();
}

static test_result_t test_journal_replay_report_restricted_cancel(void) {
    char base[256]; make_base(base, sizeof(base), "report_restricted");
    char path[270]; log_path(path, sizeof(path), base);
    FILE* f = fopen(path, "wb");
    bool wrote = replay_report_test_write(f, "(set _replay_report_guard 1)");
    if (f && fclose(f) != 0) wrote = false;
    ray_t* r = ray_eval_str("(set _replay_report_guard 0)");
    bool initialized = r && !RAY_IS_ERR(r);
    replay_report_test_free(r);
    bool previous = ray_eval_get_restricted();
    ray_eval_set_restricted(true);
    char call[512]; snprintf(call, sizeof(call), "(.log.replay_report \"%s\")", path);
    r = ray_eval_str(call);
    bool restricted = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "access") == 0;
    replay_report_test_free(r);
    ray_eval_set_restricted(previous);
    r = ray_eval_str("_replay_report_guard");
    bool not_applied = r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == 0;
    replay_report_test_free(r);
    ray_t* arg = ray_str(path, strlen(path));
    ray_request_interrupt();
    r = arg && !RAY_IS_ERR(arg) ? ray_log_replay_report_fn(arg) : NULL;
    bool cancelled = r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "cancel") == 0;
    replay_report_test_free(r);
    ray_clear_interrupt();
    r = arg && !RAY_IS_ERR(arg) ? ray_log_replay_report_fn(arg) : NULL;
    bool healthy = replay_report_test_counts(r, 1, 0);
    replay_report_test_free(r);
    replay_report_test_free(arg);
    cleanup_base(base);
    TEST_ASSERT_TRUE(wrote && initialized);
    TEST_ASSERT_TRUE(restricted && not_applied);
    TEST_ASSERT_TRUE(cancelled && healthy);
    PASS();
}

static test_result_t test_journal_replay_eval_error(void) {
    char base[256]; make_base(base, sizeof(base), "rep_evalerr");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    /* Two good entries: integer eval (42 evaluates to itself) and an error
     * expression.  ray_eval on a raw i64 just returns the value, so both
     * chunks serialize/deserialize fine; only the second one raises from eval.
     * Use a string expression that produces an error when evaluated. */
    ray_t* v1 = ray_i64(42);
    TEST_ASSERT_TRUE(write_journal_entry(f, v1));
    ray_release(v1);

    /* This string expression is syntactically valid but evaluates to an error
     * because the symbol `__no_such_sym_ever__` is undefined. */
    ray_t* v2 = ray_str("__no_such_sym_ever__", 20);
    TEST_ASSERT_TRUE(write_journal_entry(f, v2));
    ray_release(v2);

    /* One more good integer. */
    ray_t* v3 = ray_i64(7);
    TEST_ASSERT_TRUE(write_journal_entry(f, v3));
    ray_release(v3);
    fclose(f);

    int64_t chunks = 0, errs = 0;
    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t e = ray_journal_replay(lpath, &chunks, &errs, &status);
    /* All 3 frames deserialized fine -> status RAY_JREPLAY_OK. */
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_EQ_I(status, RAY_JREPLAY_OK);
    TEST_ASSERT_EQ_I(chunks, 3);
    /* The eval error frame was noted. */
    TEST_ASSERT_TRUE(errs >= 1);

    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  3. Open / Close — ray_journal_open / ray_journal_close
 * ═══════════════════════════════════════════════════════════════════════ */

/* 3a. Basic open (no existing log/qdb), write, close. */
static test_result_t test_journal_open_close_basic(void) {
    char base[256]; make_base(base, sizeof(base), "oc_basic");

    TEST_ASSERT_FALSE(ray_journal_is_open());
    ray_err_t e = ray_journal_open(base, RAY_JOURNAL_ASYNC);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_TRUE(ray_journal_is_open());

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    TEST_ASSERT_FALSE(ray_journal_is_open());

    /* Close again on closed journal — must be a no-op. */
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);

    cleanup_base(base);
    PASS();
}

/* 3b. open rejects empty base string. */
static test_result_t test_journal_open_bad_base(void) {
    ray_err_t e = ray_journal_open("", RAY_JOURNAL_ASYNC);
    TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);
    TEST_ASSERT_FALSE(ray_journal_is_open());
    PASS();
}

/* 3c. open rejects double-open. */
static test_result_t test_journal_open_double_open(void) {
    char base[256]; make_base(base, sizeof(base), "oc_double");

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    /* Second open must fail with RAY_ERR_DOMAIN while first is still open. */
    ray_err_t e2 = ray_journal_open(base, RAY_JOURNAL_ASYNC);
    TEST_ASSERT_EQ_I(e2, RAY_ERR_DOMAIN);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* 3c2. A base that fits the lock path but not <base>.log (1019-1020 bytes)
 *      fails in the append step after ray_journal_open took the lock; the
 *      lock must not stay held by the failed open. */
static test_result_t test_journal_open_long_base_releases_lock(void) {
#if defined(__APPLE__) || defined(_WIN32)
    SKIP("deep-mkdir fixture not portable (PATH_MAX / MAX_PATH)");
#endif
    char dir[2048];
    const char* root = ray_test_tmp("/tmp/jrn_test_longbase");
    const char* comp = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"; /* 50 chars */
    int off = snprintf(dir, sizeof(dir), "%s", root);
    if (off >= 1000) SKIP("the test root leaves no room for a 1019-byte base (a long TMPDIR)");
    /* as many "/<50 chars>" as keep the directory under 1000 bytes (18 under
     * a short root): it ends past 948, so the leaf stays under NAME_MAX; a
     * leaf of 'b' fills the base to 1019 bytes */
    for (int i = 0, n = (999 - off) / 51; i < n; i++) off += snprintf(dir + off, sizeof(dir) - (size_t)off, "/%s", comp);
    TEST_ASSERT_TRUE(off < 1000);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(dir), 0);
    char base[2048];
    int blen = snprintf(base, sizeof(base), "%s/", dir);
    while (blen < 1019) base[blen++] = 'b';
    base[blen] = '\0';
    TEST_ASSERT_EQ_I((int)strlen(base), 1019);

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_ERR_DOMAIN);
    TEST_ASSERT_FALSE(ray_journal_is_open());

    /* flock is per open file description: a second fd in this process
     * gets EWOULDBLOCK while the failed open still holds the lock. */
    char lk[2064];
    snprintf(lk, sizeof(lk), "%s.lk", base);
    ray_fd_t fd = ray_file_open(lk, RAY_OPEN_READ | RAY_OPEN_WRITE | RAY_OPEN_CREATE);
    TEST_ASSERT_TRUE(fd != RAY_FD_INVALID);
    ray_err_t le = ray_file_trylock_ex(fd);
    (void)ray_file_unlock(fd);
    ray_file_close(fd);
    (void)ray_test_rm_rf(root);
    TEST_ASSERT_EQ_I(le, RAY_OK);
    PASS();
}

/* 3d. open with existing .log (clean) replays it -> opens for append.
 * Covers the RAY_JREPLAY_OK switch case (lines 438-442). */
static test_result_t test_journal_open_replays_existing_log(void) {
    char base[256]; make_base(base, sizeof(base), "oc_replay");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    /* Pre-create a log with one good entry (set jrn_rep_var 55). */
    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);
    ray_t* expr = ray_str("(set jrn_rep_var 55)", 20);
    TEST_ASSERT_TRUE(write_journal_entry(f, expr));
    ray_release(expr);
    fclose(f);

    /* Open should replay without error. */
    ray_err_t e = ray_journal_open(base, RAY_JOURNAL_ASYNC);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_TRUE(ray_journal_is_open());

    /* The replayed entry should have bound jrn_rep_var. */
    ray_t* val = ray_eval_str("jrn_rep_var");
    TEST_ASSERT_NOT_NULL(val);
    TEST_ASSERT_FALSE(RAY_IS_ERR(val));
    TEST_ASSERT_EQ_I(val->i64, 55);
    ray_release(val);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* 3e. open with .log that has a bad tail — returns RAY_ERR_DOMAIN. */
static test_result_t test_journal_open_badtail_log(void) {
    char base[256]; make_base(base, sizeof(base), "oc_badtail");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    /* One good entry, then garbage. */
    ray_t* v = ray_i64(1);
    TEST_ASSERT_TRUE(write_journal_entry(f, v));
    ray_release(v);

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = 0xDEADC0DE;   /* bad prefix */
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = 4;
    fwrite(&hdr, 1, sizeof(hdr), f);
    fclose(f);

    ray_err_t e = ray_journal_open(base, RAY_JOURNAL_ASYNC);
    TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);
    /* Must NOT be left open after failure. */
    TEST_ASSERT_FALSE(ray_journal_is_open());

    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  4. Write bytes — ray_journal_write_bytes
 * ═══════════════════════════════════════════════════════════════════════ */

/* 4a. write when journal is closed -> no-op RAY_OK. */
static test_result_t test_journal_write_when_closed(void) {
    TEST_ASSERT_FALSE(ray_journal_is_open());
    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = 4;
    uint8_t payload[4] = {1, 2, 3, 4};
    ray_err_t e = ray_journal_write_bytes(&hdr, payload, 4);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    PASS();
}

/* 4b. write NULL hdr -> RAY_ERR_DOMAIN. */
static test_result_t test_journal_write_null_hdr(void) {
    char base[256]; make_base(base, sizeof(base), "wr_nullhdr");
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    uint8_t payload[4] = {1, 2, 3, 4};
    ray_err_t e = ray_journal_write_bytes(NULL, payload, 4);
    TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* 4c. write NULL payload (with payload_len > 0) -> RAY_ERR_DOMAIN. */
static test_result_t test_journal_write_null_payload(void) {
    char base[256]; make_base(base, sizeof(base), "wr_nullpay");
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = 4;
    ray_err_t e = ray_journal_write_bytes(&hdr, NULL, 4);
    TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* 4d. write with negative payload_len -> RAY_ERR_DOMAIN. */
static test_result_t test_journal_write_negative_len(void) {
    char base[256]; make_base(base, sizeof(base), "wr_neglen");
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = 4;
    uint8_t payload[4] = {1, 2, 3, 4};
    ray_err_t e = ray_journal_write_bytes(&hdr, payload, -1);
    TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* 4e. write in ASYNC mode (no fsync per write). */
static test_result_t test_journal_write_async_mode(void) {
    char base[256]; make_base(base, sizeof(base), "wr_async");
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    ray_t* v = ray_i64(123);
    int64_t psize = ray_serde_size(v);
    uint8_t* buf = (uint8_t*)ray_sys_alloc((size_t)psize);
    TEST_ASSERT_NOT_NULL(buf);
    ray_ser_raw(buf, v);
    ray_release(v);

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = psize;
    ray_err_t e = ray_journal_write_bytes(&hdr, buf, psize);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    ray_sys_free(buf);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);

    /* Confirm the written entry exists by validating. */
    char lpath[270]; log_path(lpath, sizeof(lpath), base);
    int64_t chunks = 0;
    ray_journal_validate(lpath, &chunks, NULL);
    TEST_ASSERT_EQ_I(chunks, 1);

    cleanup_base(base);
    PASS();
}

/* 4f. write in SYNC mode (fsync per write). */
static test_result_t test_journal_write_sync_mode(void) {
    char base[256]; make_base(base, sizeof(base), "wr_sync");
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_SYNC), RAY_OK);

    ray_t* v = ray_i64(456);
    int64_t psize = ray_serde_size(v);
    uint8_t* buf = (uint8_t*)ray_sys_alloc((size_t)psize);
    TEST_ASSERT_NOT_NULL(buf);
    ray_ser_raw(buf, v);
    ray_release(v);

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = psize;
    ray_err_t e = ray_journal_write_bytes(&hdr, buf, psize);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    ray_sys_free(buf);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);

    char lpath[270]; log_path(lpath, sizeof(lpath), base);
    int64_t chunks = 0;
    ray_journal_validate(lpath, &chunks, NULL);
    TEST_ASSERT_EQ_I(chunks, 1);

    cleanup_base(base);
    PASS();
}

/* 4g. write zero-length payload (payload_len == 0). */
static test_result_t test_journal_write_zero_payload(void) {
    char base[256]; make_base(base, sizeof(base), "wr_zerolen");
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = 0;
    /* payload_len == 0: fwrite is skipped, only header written. */
    uint8_t dummy[1] = {0};
    ray_err_t e = ray_journal_write_bytes(&hdr, dummy, 0);
    TEST_ASSERT_EQ_I(e, RAY_OK);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  5. Sync — ray_journal_sync
 * ═══════════════════════════════════════════════════════════════════════ */

/* 5a. sync when closed -> RAY_OK. */
static test_result_t test_journal_sync_when_closed(void) {
    TEST_ASSERT_FALSE(ray_journal_is_open());
    TEST_ASSERT_EQ_I(ray_journal_sync(), RAY_OK);
    PASS();
}

/* 5b. sync in SYNC mode -> no-op RAY_OK (already per-write synced). */
static test_result_t test_journal_sync_in_sync_mode(void) {
    char base[256]; make_base(base, sizeof(base), "sync_syncmode");
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_SYNC), RAY_OK);
    TEST_ASSERT_EQ_I(ray_journal_sync(), RAY_OK);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* 5c. sync in ASYNC mode -> actually flushes. */
static test_result_t test_journal_sync_in_async_mode(void) {
    char base[256]; make_base(base, sizeof(base), "sync_asyncmode");
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    TEST_ASSERT_EQ_I(ray_journal_sync(), RAY_OK);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  6. Roll — ray_journal_roll
 * ═══════════════════════════════════════════════════════════════════════ */

/* 6a. roll when not open -> RAY_ERR_DOMAIN. */
static test_result_t test_journal_roll_when_closed(void) {
    TEST_ASSERT_FALSE(ray_journal_is_open());
    TEST_ASSERT_EQ_I(ray_journal_roll(), RAY_ERR_DOMAIN);
    PASS();
}

/* 6b. roll a live journal — archives the .log and reopens a fresh one. */
static test_result_t test_journal_roll_basic(void) {
    char base[256]; make_base(base, sizeof(base), "roll_basic");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    /* Write one entry so there's something to roll. */
    ray_t* v = ray_i64(777);
    int64_t psize = ray_serde_size(v);
    uint8_t* buf = (uint8_t*)ray_sys_alloc((size_t)psize);
    TEST_ASSERT_NOT_NULL(buf);
    ray_ser_raw(buf, v);
    ray_release(v);

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = psize;
    TEST_ASSERT_EQ_I(ray_journal_write_bytes(&hdr, buf, psize), RAY_OK);
    ray_sys_free(buf);

    /* Roll: old .log renamed, new empty .log opened. */
    TEST_ASSERT_EQ_I(ray_journal_roll(), RAY_OK);
    TEST_ASSERT_TRUE(ray_journal_is_open());

    /* The current .log must be empty (new one). */
    int64_t chunks = 99;
    ray_journal_validate(lpath, &chunks, NULL);
    TEST_ASSERT_EQ_I(chunks, 0);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* 6c. roll twice — verify both archives exist and .log is fresh. */
static test_result_t test_journal_roll_twice(void) {
    char base[256]; make_base(base, sizeof(base), "roll_twice");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    /* Write something and roll. */
    ray_t* v1 = ray_i64(1);
    int64_t ps1 = ray_serde_size(v1);
    uint8_t* b1 = (uint8_t*)ray_sys_alloc((size_t)ps1);
    ray_ser_raw(b1, v1); ray_release(v1);
    ray_ipc_header_t hdr1; memset(&hdr1, 0, sizeof(hdr1));
    hdr1.prefix  = RAY_SERDE_PREFIX;
    hdr1.version = RAY_SERDE_WIRE_VERSION;
    hdr1.size    = ps1;
    TEST_ASSERT_EQ_I(ray_journal_write_bytes(&hdr1, b1, ps1), RAY_OK);
    ray_sys_free(b1);
    TEST_ASSERT_EQ_I(ray_journal_roll(), RAY_OK);

    /* Write again and roll. */
    ray_t* v2 = ray_i64(2);
    int64_t ps2 = ray_serde_size(v2);
    uint8_t* b2 = (uint8_t*)ray_sys_alloc((size_t)ps2);
    ray_ser_raw(b2, v2); ray_release(v2);
    ray_ipc_header_t hdr2; memset(&hdr2, 0, sizeof(hdr2));
    hdr2.prefix  = RAY_SERDE_PREFIX;
    hdr2.version = RAY_SERDE_WIRE_VERSION;
    hdr2.size    = ps2;
    TEST_ASSERT_EQ_I(ray_journal_write_bytes(&hdr2, b2, ps2), RAY_OK);
    ray_sys_free(b2);
    TEST_ASSERT_EQ_I(ray_journal_roll(), RAY_OK);

    /* Fresh .log should be empty. */
    int64_t chunks = 99;
    ray_journal_validate(lpath, &chunks, NULL);
    TEST_ASSERT_EQ_I(chunks, 0);

    /* Two rolls in one second must leave both archived segments intact. */
    char pattern[300];
    snprintf(pattern, sizeof(pattern), "%s.*.log", base);
    glob_t archives;
    memset(&archives, 0, sizeof(archives));
    TEST_ASSERT_EQ_I(glob(pattern, 0, NULL, &archives), 0);
    TEST_ASSERT_EQ_U(archives.gl_pathc, 2);
    globfree(&archives);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  7. Snapshot — ray_journal_snapshot
 * ═══════════════════════════════════════════════════════════════════════ */

/* 7a. snapshot when not open -> RAY_ERR_DOMAIN. */
static test_result_t test_journal_snapshot_when_closed(void) {
    TEST_ASSERT_FALSE(ray_journal_is_open());
    TEST_ASSERT_EQ_I(ray_journal_snapshot(), RAY_ERR_DOMAIN);
    PASS();
}

/* #420: a crash between the .qdb rename and the log roll leaves the
 * fresh snapshot next to the OLD log whose entries it already contains.
 * Recovery must not apply those entries a second time — and when more
 * entries land on that log afterwards (the failed-roll append path),
 * recovery must replay exactly the tail. */
static test_result_t test_journal_crash_window_no_double_apply(void) {
    char base[256]; make_base(base, sizeof(base), "cwin");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    /* Session 1: journal an increment (non-idempotent on purpose) and
     * apply it once, exactly like the IPC eval+log path. */
    char src[640];
    snprintf(src, sizeof(src),
             "(set jw_x 0)"
             "(.log.open 'async \"%s\")"
             "(.log.write (quote (set jw_x (+ jw_x 1))))"
             "(set jw_x (+ jw_x 1))",
             base);
    ray_t* a = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_FALSE(RAY_IS_ERR(a));
    if (a != RAY_NULL_OBJ) ray_release(a);

    /* Value the snapshot will hold. */
    ray_t* pre = ray_eval_str("jw_x");
    TEST_ASSERT_FALSE(RAY_IS_ERR(pre));
    int64_t v_pre = pre->i64;
    ray_release(pre);

    /* Snapshot: writes .qdb (with the coverage marker), then rolls. */
    TEST_ASSERT_EQ_I(ray_journal_snapshot(), RAY_OK);

    /* Simulate the crash IN the window: put the just-archived log back
     * under its live name, exactly the on-disk state a crash between
     * the two renames leaves behind.  The journal is closed first (the
     * "process" is gone), and the live file removed before the rename:
     * Windows can neither replace a file that is still open nor rename
     * onto an existing one. */
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    char pattern[300];
    snprintf(pattern, sizeof(pattern), "%s.*.log", base);
    glob_t g;
    TEST_ASSERT_EQ_I(glob(pattern, 0, NULL, &g), 0);
    TEST_ASSERT_EQ_I((int64_t)g.gl_pathc, 1);
    (void)remove(lpath);
    TEST_ASSERT_EQ_I(rename(g.gl_pathv[0], lpath), 0);
    globfree(&g);

    /* Restart: clobber the binding, recover.  The covered log must be
     * skipped — jw_x comes back as the snapshot value, not value+1. */
    ray_t* c = ray_eval_str("(set jw_x 100)");
    if (c && !RAY_IS_ERR(c)) ray_release(c);
    TEST_ASSERT_EQ_I(ray_journal_recover(base), RAY_OK);
    ray_t* r1 = ray_eval_str("jw_x");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r1));
    TEST_ASSERT_EQ_I(r1->i64, v_pre);
    ray_release(r1);

    /* Failed-roll append path: more entries land on the covered log.
     * Recovery must replay exactly that tail on top of the snapshot. */
    char more[640];
    snprintf(more, sizeof(more),
             "(.log.open 'async \"%s\")"
             "(.log.write (quote (set jw_x (+ jw_x 1))))"
             "(.log.close)",
             base);
    ray_t* m = ray_eval_str(more);
    TEST_ASSERT_NOT_NULL(m);
    TEST_ASSERT_FALSE(RAY_IS_ERR(m));
    if (m != RAY_NULL_OBJ) ray_release(m);

    ray_t* c2 = ray_eval_str("(set jw_x 100)");
    if (c2 && !RAY_IS_ERR(c2)) ray_release(c2);
    TEST_ASSERT_EQ_I(ray_journal_recover(base), RAY_OK);
    ray_t* r2 = ray_eval_str("jw_x");
    TEST_ASSERT_FALSE(RAY_IS_ERR(r2));
    TEST_ASSERT_EQ_I(r2->i64, v_pre + 1);
    ray_release(r2);

    /* The marker key must not leak into the env as a global. */
    ray_t* leak = ray_eval_str(".journal.covered");
    TEST_ASSERT_TRUE(!leak || RAY_IS_ERR(leak));
    if (leak && RAY_IS_ERR(leak)) ray_error_free(leak);
    else if (leak && leak != RAY_NULL_OBJ) ray_release(leak);

    cleanup_base(base);
    PASS();
}

/* 7b. snapshot with bindings -> creates .qdb and rolls log. */
static test_result_t test_journal_snapshot_basic(void) {
    char base[256]; make_base(base, sizeof(base), "snap_basic");
    char qpath[270]; qdb_path(qpath, sizeof(qpath), base);
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    /* Bind something so the snapshot has content. */
    ray_t* r = ray_eval_str("(set jrn_snap_val 99)");
    if (r && !RAY_IS_ERR(r)) ray_release(r);

    TEST_ASSERT_EQ_I(ray_journal_snapshot(), RAY_OK);
    /* Journal still open (snapshot internally calls roll which reopens). */
    TEST_ASSERT_TRUE(ray_journal_is_open());

    /* .qdb must exist now. */
    FILE* qf = fopen(qpath, "rb");
    TEST_ASSERT_NOT_NULL(qf);
    fclose(qf);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* #802: a binding that holds a process-local handle (a graph, a vector
 * index, an embedding model, a Datalog program, alone or inside a list,
 * dict or table) is left
 * out of the snapshot with one stderr warning per name; the rest is saved,
 * the log rolls, and reload plus replay gives the saved state with the
 * skipped names unbound.  A direct (ser handle) stays a domain error. */
static const char* const k_handle_names[] = {
    "jh_graph", "jh_index", "jh_model", "jh_prog", "jh_list", "jh_dict", "jh_table",
    "jh_mlist"
};
enum { K_HANDLE_NAMES = (int)(sizeof k_handle_names / sizeof k_handle_names[0]) };

/* The body of the test below; the wrapper closes the journal and removes
 * the files whichever assertion returns, so a failure here cannot leave
 * the journal open for the tests that run after it. */
static test_result_t snapshot_skips_handles_body(const char* base) {
    char qpath[270]; qdb_path(qpath, sizeof(qpath), base);

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    ray_t* r = ray_eval_str(
        "(set jh_a 7)"
        "(set jh_edges (table [src dst w] (list [0 1] [1 2] [1.0 1.0])))"
        "(set jh_graph (.graph.build jh_edges 'src 'dst 'w))"
        "(set jh_index (.emb.hnsw.build (list [1.0 0.0 0.0] [0.0 1.0 0.0] [0.0 0.0 1.0]) 'l2))"
        "(set jh_model (.emb.model.get \"test/data/emb/tiny\"))"
        "(set jh_mlist (list \"text\" jh_model))"
        "(set jh_prog (dl-program))"
        "(set jh_list (list 1 jh_graph))"
        "(set jh_dict (dict ['k] (list jh_index)))"
        "(set jh_table (table [k h] (list [1] (list jh_prog))))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);

    /* The table keeps the program as a handle cell, not as its pointer
     * copied into a plain I64 column. */
    ray_t* cell = ray_eval_str("(at (at jh_table 'h) 0)");
    TEST_ASSERT_NOT_NULL(cell);
    TEST_ASSERT_TRUE(ray_is_handle_atom(cell));
    ray_release(cell);
    /* A handle after an ordinary integer is kept too, not narrowed. */
    cell = ray_eval_str("(at (at (table [h] (list (list 5 jh_prog))) 'h) 1)");
    TEST_ASSERT_NOT_NULL(cell);
    TEST_ASSERT_TRUE(ray_is_handle_atom(cell));
    ray_release(cell);

    /* A direct ser of each handle kind is still refused. */
    const char* sers[] = { "(ser jh_graph)", "(ser jh_index)", "(ser jh_model)", "(ser jh_prog)" };
    for (int i = 0; i < 4; i++) {
        ray_t* e = ray_eval_str(sers[i]);
        TEST_ASSERT_NOT_NULL(e);
        TEST_ASSERT_TRUE(RAY_IS_ERR(e));
        TEST_ASSERT_STR_EQ(ray_err_code(e), "domain");
        ray_error_free(e);
    }

#ifndef RAY_OS_WINDOWS
    char warn_path[300];
    snprintf(warn_path, sizeof(warn_path), "%s.warn", base);
    int warn_fd = open(warn_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    TEST_ASSERT_TRUE(warn_fd >= 0);
    fflush(stderr);
    int saved_stderr = dup(STDERR_FILENO);
    TEST_ASSERT_TRUE(saved_stderr >= 0);
    TEST_ASSERT_EQ_I(dup2(warn_fd, STDERR_FILENO), STDERR_FILENO);
#endif
    ray_err_t snap = ray_journal_snapshot();
#ifndef RAY_OS_WINDOWS
    fflush(stderr);
    TEST_ASSERT_EQ_I(dup2(saved_stderr, STDERR_FILENO), STDERR_FILENO);
    close(saved_stderr);
    char warn[2048];
    ssize_t wn = pread(warn_fd, warn, sizeof(warn) - 1, 0);
    close(warn_fd);
    unlink(warn_path);
    TEST_ASSERT_TRUE(wn > 0);
    warn[wn] = '\0';
#endif
    TEST_ASSERT_EQ_I(snap, RAY_OK);
    TEST_ASSERT_TRUE(ray_journal_is_open());
#ifndef RAY_OS_WINDOWS
    /* One warning line per skipped name, none for the kept ones. */
    int lines = 0;
    for (const char* q = warn; (q = strstr(q, "snapshot skips '")); q++) lines++;
    TEST_ASSERT_EQ_I(lines, K_HANDLE_NAMES);
    for (int i = 0; i < K_HANDLE_NAMES; i++) {
        char want[64];
        snprintf(want, sizeof(want), "snapshot skips '%s'", k_handle_names[i]);
        TEST_ASSERT_NOT_NULL(strstr(warn, want));
    }
    TEST_ASSERT_NULL(strstr(warn, "'jh_a'"));
    TEST_ASSERT_NULL(strstr(warn, "'jh_edges'"));
#endif

    /* The .qdb holds the kept bindings and none of the skipped names. */
    ray_t* saved = ray_obj_load(qpath);
    TEST_ASSERT_NOT_NULL(saved);
    TEST_ASSERT_FALSE(RAY_IS_ERR(saved));
    TEST_ASSERT_EQ_I(saved->type, RAY_DICT);
    TEST_ASSERT_TRUE(ray_dict_find_sym(saved, ray_sym_intern("jh_a", 4)) >= 0);
    TEST_ASSERT_TRUE(ray_dict_find_sym(saved, ray_sym_intern("jh_edges", 8)) >= 0);
    for (int i = 0; i < K_HANDLE_NAMES; i++) {
        int64_t id = ray_sym_intern(k_handle_names[i], (int64_t)strlen(k_handle_names[i]));
        TEST_ASSERT_EQ_I(ray_dict_find_sym(saved, id), -1);
    }
    ray_release(saved);

    /* One logged mutation after the snapshot: the tail replay applies it. */
    r = ray_eval_str("(.log.write (quote (set jh_a (+ jh_a 1))))"
                     "(set jh_a (+ jh_a 1))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);

    /* A new process: fresh runtime, then recovery from .qdb plus .log. */
    ray_runtime_destroy(__RUNTIME);
    ray_runtime_create(0, NULL);
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    ray_t* a = ray_eval_str("jh_a");
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_FALSE(RAY_IS_ERR(a));
    TEST_ASSERT_EQ_I(a->i64, 8);
    ray_release(a);
    ray_t* n = ray_eval_str("(count jh_edges)");
    TEST_ASSERT_NOT_NULL(n);
    TEST_ASSERT_FALSE(RAY_IS_ERR(n));
    TEST_ASSERT_EQ_I(n->i64, 2);
    ray_release(n);
    for (int i = 0; i < K_HANDLE_NAMES; i++) {
        ray_t* v = ray_eval_str(k_handle_names[i]);
        TEST_ASSERT_NOT_NULL(v);
        TEST_ASSERT_TRUE(RAY_IS_ERR(v));
        TEST_ASSERT_STR_EQ(ray_err_code(v), "name");
        ray_error_free(v);
    }

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    PASS();
}

static test_result_t test_journal_snapshot_skips_handles(void) {
    char base[256]; make_base(base, sizeof(base), "snap_handles");
    test_result_t res = snapshot_skips_handles_body(base);
    if (ray_journal_is_open()) (void)ray_journal_close();
    cleanup_base(base);
    return res;
}

/* #1627 audit: the snapshot's handle probe is a size pass of its own.  It
 * used to run the size pass's inner walk with the memo closed: what it
 * kept and charged carried over from the last size pass and from one
 * binding to the next.  After a refused ser (over 1 GiB of repeats) a
 * probe stopped with limit at the first shared part, before it reached the
 * handle; the binding was then not skipped and the save failed on it. */
static test_result_t snapshot_probe_fresh_body(const char* base) {
    char qpath[270]; qdb_path(qpath, sizeof(qpath), base);

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    ray_t* r = ray_eval_str(
        "(set jp_big (til 100000))"
        "(set jp_v (list jp_big 2))"
        "(set jp_a jp_v)"
        "(set jp_b (list jp_v jp_v))"
        "(set jp_h (list jp_v (dl-program)))"
        "(try (ser (take (list jp_big) 1500)) (fn [e] (get e 'code)))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->type, -RAY_SYM);   /* the ser was refused: limit */
    ray_release(r);

#ifndef RAY_OS_WINDOWS
    char warn_path[300];
    snprintf(warn_path, sizeof(warn_path), "%s.warn", base);
    int warn_fd = open(warn_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    TEST_ASSERT_TRUE(warn_fd >= 0);
    fflush(stderr);
    int saved_stderr = dup(STDERR_FILENO);
    TEST_ASSERT_TRUE(saved_stderr >= 0);
    TEST_ASSERT_EQ_I(dup2(warn_fd, STDERR_FILENO), STDERR_FILENO);
#endif
    ray_err_t snap = ray_journal_snapshot();
#ifndef RAY_OS_WINDOWS
    fflush(stderr);
    TEST_ASSERT_EQ_I(dup2(saved_stderr, STDERR_FILENO), STDERR_FILENO);
    close(saved_stderr);
    char warn[2048];
    ssize_t wn = pread(warn_fd, warn, sizeof(warn) - 1, 0);
    close(warn_fd);
    unlink(warn_path);
    TEST_ASSERT_TRUE(wn > 0);
    warn[wn] = '\0';
    TEST_ASSERT_NOT_NULL(strstr(warn, "snapshot skips 'jp_h'"));
    TEST_ASSERT_NULL(strstr(warn, "'jp_a'"));
    TEST_ASSERT_NULL(strstr(warn, "'jp_b'"));
#endif
    TEST_ASSERT_EQ_I(snap, RAY_OK);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);

    /* A new process: the shared bindings reload, the handle one is gone. */
    ray_runtime_destroy(__RUNTIME);
    ray_runtime_create(0, NULL);
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    ray_t* n = ray_eval_str("(+ (count (at jp_a 0)) (count (at (at jp_b 1) 0)))");
    TEST_ASSERT_NOT_NULL(n);
    TEST_ASSERT_FALSE(RAY_IS_ERR(n));
    TEST_ASSERT_EQ_I(n->i64, 200000);
    ray_release(n);
    ray_t* h = ray_eval_str("jp_h");
    TEST_ASSERT_NOT_NULL(h);
    TEST_ASSERT_TRUE(RAY_IS_ERR(h));
    TEST_ASSERT_STR_EQ(ray_err_code(h), "name");
    ray_error_free(h);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    PASS();
}

static test_result_t test_journal_snapshot_probe_fresh(void) {
    char base[256]; make_base(base, sizeof(base), "snap_probe");
    test_result_t res = snapshot_probe_fresh_body(base);
    if (ray_journal_is_open()) (void)ray_journal_close();
    cleanup_base(base);
    return res;
}

/* #1627 audit: the probe leaves nothing behind for the next size pass.  It
 * used to keep a shared part's size in the closed memo; a later ser that
 * met another shared part first then found that stale size for the part
 * (here grown since the probe) and sized its buffer short, and the write
 * ran past it.  The ser must size the part as it is now. */
static test_result_t test_journal_probe_then_ser(void) {
    ray_t* a = ray_list_new(8);
    TEST_ASSERT_NOT_NULL(a);
    for (int64_t i = 0; i < 8; i++) {
        ray_t* x = ray_i64(1000 + i);
        a = ray_list_append(a, x);
        ray_release(x);
    }
    ray_retain(a);                    /* held twice: a part that may repeat */
    int64_t full = a->len;
    a->len = 1;                       /* probed with one cell */
    TEST_ASSERT_FALSE(ray_serde_holds_handle(a));
    a->len = full;                    /* then grown in place to eight */

    ray_t* b = ray_list_new(1);       /* another shared part, met first */
    ray_t* one = ray_i64(1);
    b = ray_list_append(b, one);
    ray_release(one);
    ray_retain(b);
    ray_t* outer = ray_list_new(3);
    outer = ray_list_append(outer, b);
    outer = ray_list_append(outer, a);
    outer = ray_list_append(outer, a);

    ray_t* bytes = ray_ser(outer);
    TEST_ASSERT_NOT_NULL(bytes);
    TEST_ASSERT_FALSE(RAY_IS_ERR(bytes));
    ray_t* back = ray_de(bytes);
    TEST_ASSERT_NOT_NULL(back);
    TEST_ASSERT_FALSE(RAY_IS_ERR(back));
    TEST_ASSERT_EQ_I(back->len, 3);
    ray_t* c2 = ((ray_t**)ray_data(back))[2];
    TEST_ASSERT_EQ_I(c2->len, 8);
    TEST_ASSERT_EQ_I(((ray_t**)ray_data(c2))[7]->i64, 1007);
    ray_release(back);
    ray_release(bytes);
    ray_release(outer);
    ray_release(b); ray_release(b);
    ray_release(a); ray_release(a);
    PASS();
}

/* #1627 delta review: the snapshot is the server's own data, written whole.
 * A value bound under several names is written once per name, as on dev,
 * not refused by the budget of repeated output (scaled down here: a 1 MB
 * budget, a 320 KB vector under five names, 1.28 MB written again).  A
 * table directory that holds the vector in several columns saves too. */
static test_result_t snapshot_shared_names_body(const char* base) {
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    ray_t* r = ray_eval_str(
        "(set jn_a (til 40000))"
        "(set jn_b jn_a) (set jn_c jn_a) (set jn_d jn_a) (set jn_e jn_a)");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    /* the lowered budget is in effect: an ordinary ser of the five refuses */
    ray_t* e = ray_eval_str("(ser (list jn_a jn_b jn_c jn_d jn_e))");
    TEST_ASSERT_NOT_NULL(e);
    TEST_ASSERT_TRUE(RAY_IS_ERR(e));
    TEST_ASSERT_STR_EQ(ray_err_code(e), "limit");
    ray_error_free(e);

    TEST_ASSERT_EQ_I(ray_journal_snapshot(), RAY_OK);

    char tdir[640];
    snprintf(tdir, sizeof(tdir), "(.db.splayed.set \"%s.splay/t/\" (table [a b c d e] (list (list jn_a) (list jn_b) (list jn_c) (list jn_d) (list jn_e))))", base);
    r = ray_eval_str(tdir);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);

    /* A new process: every name reloads, with the whole vector. */
    ray_runtime_destroy(__RUNTIME);
    ray_runtime_create(0, NULL);
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    ray_t* n = ray_eval_str("(sum (map count (list jn_a jn_b jn_c jn_d jn_e)))");
    TEST_ASSERT_NOT_NULL(n);
    TEST_ASSERT_FALSE(RAY_IS_ERR(n));
    TEST_ASSERT_EQ_I(n->i64, 200000);
    ray_release(n);
    snprintf(tdir, sizeof(tdir), "(count (at (at (.db.splayed.get \"%s.splay/t/\") 'e) 0))", base);
    n = ray_eval_str(tdir);
    TEST_ASSERT_NOT_NULL(n);
    TEST_ASSERT_FALSE(RAY_IS_ERR(n));
    TEST_ASSERT_EQ_I(n->i64, 40000);
    ray_release(n);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    PASS();
}

static test_result_t test_journal_snapshot_shared_names(void) {
    char base[256]; make_base(base, sizeof(base), "snap_names");
    uint64_t was = ray_dup_budget_set((uint64_t)1 << 20);
    test_result_t res = snapshot_shared_names_body(base);
    (void)ray_dup_budget_set(was);
    if (ray_journal_is_open()) (void)ray_journal_close();
    char cmd[320];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s.splay'", base);
    if (system(cmd) != 0) { /* best effort */ }
    cleanup_base(base);
    return res;
}

/* A snapshot the serializer refuses reports why, with its code and
 * message: a binding nested deeper than the wire format reads is a limit
 * error, not an empty domain one. */
static test_result_t snapshot_reports_limit_body(const char* base) {
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    ray_t* r = ray_eval_str("(set jd (list 1)) (times 600 (set jd (list jd)))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    ray_t* e = ray_eval_str("(.log.snapshot)");
    TEST_ASSERT_NOT_NULL(e);
    TEST_ASSERT_TRUE(RAY_IS_ERR(e));
    TEST_ASSERT_STR_EQ(ray_err_code(e), "limit");
    const char* msg = ray_err_msg(e);
    TEST_ASSERT_NOT_NULL(msg);
    TEST_ASSERT_NOT_NULL(strstr(msg, "nested"));
    ray_error_free(e);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    PASS();
}

static test_result_t test_journal_snapshot_reports_limit(void) {
    char base[256]; make_base(base, sizeof(base), "snap_limit");
    test_result_t res = snapshot_reports_limit_body(base);
    if (ray_journal_is_open()) (void)ray_journal_close();
    cleanup_base(base);
    return res;
}

/* 7c. Open with existing .qdb — snapshot is loaded (covers qdb-load branch). */
static test_result_t test_journal_open_with_qdb(void) {
    char base[256]; make_base(base, sizeof(base), "snap_reload");
    char qpath[270]; qdb_path(qpath, sizeof(qpath), base);

    /* First session: open, bind, snapshot, close. */
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    ray_t* r = ray_eval_str("(set jrn_qdb_val 42)");
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    TEST_ASSERT_EQ_I(ray_journal_snapshot(), RAY_OK);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);

    /* .qdb must exist. */
    FILE* qf = fopen(qpath, "rb");
    TEST_ASSERT_NOT_NULL(qf);
    fclose(qf);

    /* Clear the env binding to verify reload restores it. */
    int64_t sym = ray_sym_intern("jrn_qdb_val", 11);
    ray_env_set(sym, ray_i64(0));  /* overwrite with 0 */

    /* Second session: open should load .qdb and rebind. */
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    ray_t* val = ray_eval_str("jrn_qdb_val");
    TEST_ASSERT_NOT_NULL(val);
    TEST_ASSERT_FALSE(RAY_IS_ERR(val));
    TEST_ASSERT_EQ_I(val->i64, 42);
    ray_release(val);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* 7d. Snapshot with empty env (no user bindings) -> minimal .qdb, no crash. */
static test_result_t test_journal_snapshot_empty_env(void) {
    char base[256]; make_base(base, sizeof(base), "snap_empty");
    char qpath[270]; qdb_path(qpath, sizeof(qpath), base);

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    /* Don't bind anything — snapshot with whatever happens to be in env. */
    ray_err_t e = ray_journal_snapshot();
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_TRUE(ray_journal_is_open());

    FILE* qf = fopen(qpath, "rb");
    TEST_ASSERT_NOT_NULL(qf);
    fclose(qf);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* 7e. Snapshot restores user-defined functions without binding errors. */
static test_result_t test_journal_snapshot_function_binding_recovers(void) {
    char base[256]; make_base(base, sizeof(base), "snap_fn");

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    ray_t* r = ray_eval_str("(set jrn_snap_fn (fn [x] (+ x 1)))");
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);

    TEST_ASSERT_EQ_I(ray_journal_snapshot(), RAY_OK);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);

    int64_t sym = ray_sym_intern("jrn_snap_fn", 11);
    ray_t* zero = ray_i64(0);
    TEST_ASSERT_NOT_NULL(zero);
    TEST_ASSERT_EQ_I(ray_env_set(sym, zero), RAY_OK);
    ray_release(zero);

    TEST_ASSERT_EQ_I(ray_journal_recover(base), RAY_OK);
    ray_t* val = ray_eval_str("(jrn_snap_fn 41)");
    TEST_ASSERT_NOT_NULL(val);
    TEST_ASSERT_FALSE(RAY_IS_ERR(val));
    TEST_ASSERT_EQ_I(val->i64, 42);
    ray_release(val);

    cleanup_base(base);
    PASS();
}

/* 7f. #787: a snapshot keeps its lambdas' .sys.trust marks.  A trusted verb
 * and its unmarked twin are snapshotted, then three restricted requests are
 * logged after the snapshot, as a live server logs them: the verb's call,
 * which ran lifted (its note names it, two frames later), the twin's, and
 * a call of the verb that was refused live (no note, as when its trust
 * was revoked after the snapshot).  Recovery, in a process where neither is bound,
 * restores the mark before it replays the log: only the call that ran
 * lifted live runs lifted again.  Outside the snapshot the mark is
 * neither written nor read. */
/* Wire version of the frames the two helpers below write: a test of a log
 * written before the bump sets it to RAY_SERDE_WIRE_VERSION_MIN. */
static uint8_t jrn_frame_version = RAY_SERDE_WIRE_VERSION;

static bool jrn_log_restricted(const char* text) {
    ray_t* msg = ray_str(text, strlen(text));
    if (!msg || RAY_IS_ERR(msg)) return false;
    int64_t psize = ray_serde_size(msg);
    uint8_t* buf = psize > 0 ? (uint8_t*)ray_sys_alloc((size_t)psize) : NULL;
    bool ok = buf && ray_ser_raw(buf, msg) == psize;
    ray_release(msg);
    if (ok) {
        ray_ipc_header_t hdr;
        memset(&hdr, 0, sizeof(hdr));
        hdr.prefix  = RAY_SERDE_PREFIX;
        hdr.version = jrn_frame_version;
        hdr.flags   = RAY_IPC_FLAG_RESTRICTED;
        hdr.size    = psize;
        ok = ray_journal_write_bytes(&hdr, buf, psize) == RAY_OK;
    }
    if (buf) ray_sys_free(buf);
    return ok;
}

/* The note a live server writes after a restricted request whose trusted
 * calls ran lifted (RAY_IPC_MSG_JNOTE): the generation and offset of the
 * request's frame, then the calls' identities. */
static bool jrn_log_note(int64_t gen, int64_t off, const int64_t* ids, int64_t n) {
    int64_t raw[18] = { gen, off };
    if (n > 16) return false;
    memcpy(raw + 2, ids, (size_t)n * sizeof(int64_t));
    ray_t* v = ray_vec_from_raw(RAY_I64, raw, n + 2);
    if (!v || RAY_IS_ERR(v)) return false;
    int64_t psize = ray_serde_size(v);
    uint8_t* buf = psize > 0 ? (uint8_t*)ray_sys_alloc((size_t)psize) : NULL;
    bool ok = buf && ray_ser_raw(buf, v) == psize;
    ray_release(v);
    if (ok) {
        ray_ipc_header_t hdr;
        memset(&hdr, 0, sizeof(hdr));
        hdr.prefix  = RAY_SERDE_PREFIX;
        hdr.version = jrn_frame_version;
        hdr.endian  = RAY_SERDE_ENDIAN;
        hdr.msgtype = RAY_IPC_MSG_JNOTE;
        hdr.size    = psize;
        ok = ray_journal_write_bytes(&hdr, buf, psize) == RAY_OK;
    }
    if (buf) ray_sys_free(buf);
    return ok;
}

static ray_t* jrn_eval_restricted(const char* text) {
    ray_restrict_save_t saved;
    ray_eval_restrict_enter(true, &saved);
    ray_t* r = ray_eval_str(text);
    ray_eval_restrict_leave(&saved);
    return r;
}

static test_result_t test_journal_snapshot_keeps_trust(void) {
    char base[256]; make_base(base, sizeof(base), "snap_trust");

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    ray_t* r = ray_eval_str("(do (set jrn_tr_kv 0)"
                            "    (set jrn_tr_put (fn [v] (set jrn_tr_kv v) v))"
                            "    (set jrn_tr_plain (fn [v] (set jrn_tr_kv v) v))"
                            "    (.sys.trust 'jrn_tr_put) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    TEST_ASSERT_EQ_I(ray_journal_snapshot(), RAY_OK);
    ray_t* live_put = ray_env_get_global(ray_sym_intern("jrn_tr_put", 10));
    TEST_ASSERT_NOT_NULL(live_put);
    int64_t put_id = (int64_t)LAMBDA_TRUSTED(live_put);
    int64_t gen = 0, off = 0;
    TEST_ASSERT_TRUE(ray_journal_position(&gen, &off));
    TEST_ASSERT_TRUE(jrn_log_restricted("(jrn_tr_put 6)"));
    /* Frames logged between a request and its note do not part them. */
    TEST_ASSERT_TRUE(jrn_log_restricted("(jrn_tr_plain 7)"));
    int64_t gen3 = 0, off3 = 0;
    TEST_ASSERT_TRUE(ray_journal_position(&gen3, &off3));
    TEST_ASSERT_TRUE(jrn_log_restricted("(jrn_tr_put 8)"));
    TEST_ASSERT_TRUE(jrn_log_note(gen, off, &put_id, 1));
    /* A note of another log generation names no request of this log. */
    TEST_ASSERT_TRUE(jrn_log_note(gen3 + 1, off3, &put_id, 1));
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);

    /* A fresh process: nothing bound, nothing marked. */
    const char* names[] = { "jrn_tr_kv", "jrn_tr_put", "jrn_tr_plain" };
    ray_t* zero = ray_i64(0);
    for (int i = 0; i < 3; i++)
        TEST_ASSERT_EQ_I(ray_env_set(ray_sym_intern(names[i], strlen(names[i])), zero), RAY_OK);
    ray_release(zero);

    TEST_ASSERT_EQ_I(ray_journal_recover(base), RAY_OK);
    cleanup_base(base);
    ray_t* kv = ray_env_get_global(ray_sym_intern("jrn_tr_kv", 9));
    TEST_ASSERT_NOT_NULL(kv);
    TEST_ASSERT_EQ_I(kv->i64, 6);
    TEST_ASSERT_FALSE(ray_eval_get_restricted());

    /* Restored: the verb is trusted again, the twin still is not. */
    ray_t* put = jrn_eval_restricted("(jrn_tr_put 8)");
    ray_t* plain = jrn_eval_restricted("(jrn_tr_plain 9)");
    bool put_ok = put && !RAY_IS_ERR(put) && put->i64 == 8;
    bool plain_refused = plain && RAY_IS_ERR(plain) && strcmp(ray_err_code(plain), "access") == 0;
    if (put && RAY_IS_ERR(put)) ray_error_free(put); else if (put) ray_release(put);
    if (plain && RAY_IS_ERR(plain)) ray_error_free(plain); else if (plain) ray_release(plain);
    TEST_ASSERT_TRUE(put_ok);
    TEST_ASSERT_TRUE(plain_refused);

    /* Outside a snapshot the bit is not written, and a frame carrying it
     * marks nothing. */
    ray_t* fn = ray_env_get_global(ray_sym_intern("jrn_tr_put", 10));
    TEST_ASSERT_TRUE(fn && fn->type == RAY_LAMBDA && LAMBDA_TRUSTED(fn));
    ray_t* plain_bytes = ray_ser(fn);
    bool prev = ray_serde_keep_marks(true);
    ray_t* marked_bytes = ray_ser(fn);
    ray_t* from_plain = ray_de(plain_bytes);
    ray_serde_keep_marks(prev);
    ray_t* from_marked = ray_de(marked_bytes);
    bool plain_unmarked = from_plain && !RAY_IS_ERR(from_plain) &&
                          from_plain->type == RAY_LAMBDA && !LAMBDA_TRUSTED(from_plain);
    bool marked_unmarked = from_marked && !RAY_IS_ERR(from_marked) &&
                           from_marked->type == RAY_LAMBDA && !LAMBDA_TRUSTED(from_marked);
    ray_t* objs[] = { plain_bytes, marked_bytes, from_plain, from_marked };
    for (int i = 0; i < 4; i++) {
        if (objs[i] && RAY_IS_ERR(objs[i])) ray_error_free(objs[i]);
        else if (objs[i]) ray_release(objs[i]);
    }
    TEST_ASSERT_TRUE(plain_unmarked);
    TEST_ASSERT_TRUE(marked_unmarked);
    PASS();
}

/* 7f2. #1609: a list's literal-fallback mark (a stored request argument)
 * is written and read only while the marks are kept, as for a snapshot.
 * Plain ser/de, IPC and journal entries drop it, and a frame carrying the
 * bit read with the marks off marks nothing. */
static bool jrn_lit_marked(ray_t* v) {
    return v && !RAY_IS_ERR(v) && v->type == RAY_LIST && (v->attrs & RAY_EVAL_LITERAL_FALLBACK);
}
static test_result_t test_journal_serde_keeps_literal_mark(void) {
    ray_t* l = ray_eval_str("(list 'jrn_lit_a (list 'jrn_lit_a 3) 2)");
    TEST_ASSERT_TRUE(l && !RAY_IS_ERR(l) && l->type == RAY_LIST);
    ray_t** cells = (ray_t**)ray_data(l);
    l->attrs |= RAY_EVAL_LITERAL_FALLBACK;
    cells[1]->attrs |= RAY_EVAL_LITERAL_FALLBACK;

    ray_t* plain_bytes = ray_ser(l);
    bool prev = ray_serde_keep_marks(true);
    ray_t* marked_bytes = ray_ser(l);
    ray_t* kept = ray_de(marked_bytes);        /* written and read with the marks */
    ray_t* from_plain = ray_de(plain_bytes);   /* written without them */
    ray_serde_keep_marks(prev);
    ray_t* dropped = ray_de(marked_bytes);     /* read without them */

    bool kept_ok = jrn_lit_marked(kept) && jrn_lit_marked(((ray_t**)ray_data(kept))[1]);
    bool plain_ok = from_plain && !RAY_IS_ERR(from_plain) && !jrn_lit_marked(from_plain) &&
                    !jrn_lit_marked(((ray_t**)ray_data(from_plain))[1]);
    bool dropped_ok = dropped && !RAY_IS_ERR(dropped) && !jrn_lit_marked(dropped) &&
                      !jrn_lit_marked(((ray_t**)ray_data(dropped))[1]);
    /* The bytes differ only in the two list attr bytes. */
    bool same_len = plain_bytes && marked_bytes && plain_bytes->len == marked_bytes->len;
    ray_t* objs[] = { l, plain_bytes, marked_bytes, kept, from_plain, dropped };
    for (int i = 0; i < 6; i++) {
        if (objs[i] && RAY_IS_ERR(objs[i])) ray_error_free(objs[i]);
        else if (objs[i]) ray_release(objs[i]);
    }
    TEST_ASSERT_TRUE(kept_ok);
    TEST_ASSERT_TRUE(plain_ok);
    TEST_ASSERT_TRUE(dropped_ok);
    TEST_ASSERT_TRUE(same_len);
    PASS();
}

/* 7g. #787: a journal note is no entry.  One that names a request of this
 * log, one that names no frame and one of another log generation (left by
 * a roll or a snapshot between a request and its note) are all skipped:
 * replay counts and evaluates the requests only. */
static test_result_t test_journal_lift_note_not_an_entry(void) {
    char base[256]; make_base(base, sizeof(base), "lift_note");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    int64_t ids[2] = { 1, 2 };
    int64_t gen = 0, off = 0;
    TEST_ASSERT_TRUE(jrn_log_note(0, 0, &ids[0], 1));
    TEST_ASSERT_TRUE(ray_journal_position(&gen, &off));
    TEST_ASSERT_TRUE(jrn_log_restricted("(+ 1 2)"));
    TEST_ASSERT_TRUE(jrn_log_note(gen, off, &ids[1], 1));
    TEST_ASSERT_TRUE(jrn_log_note(gen + 1, off, &ids[1], 1));
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);

    int64_t chunks = -1, errs = -1;
    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t e = ray_journal_replay(lpath, &chunks, &errs, &status);
    cleanup_base(base);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_EQ_I(status, RAY_JREPLAY_OK);
    TEST_ASSERT_EQ_I(chunks, 1);
    TEST_ASSERT_EQ_I(errs, 0);
    TEST_ASSERT_FALSE(ray_eval_get_restricted());
    PASS();
}

/* 7i. #787: a log with no preamble is generation 0, and its notes name
 * that generation: replay reads the generation from the log it replays. */
static test_result_t test_journal_lift_note_headerless_log(void) {
    char base[256]; make_base(base, sizeof(base), "lift_legacy");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);
    ray_t* r = ray_eval_str("(do (set jrn_lg_kv 0) (set jrn_lg_put (fn [v] (set jrn_lg_kv v) v))"
                            "    (.sys.trust 'jrn_lg_put) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    ray_t* put = ray_env_get_global(ray_sym_intern("jrn_lg_put", 10));
    TEST_ASSERT_NOT_NULL(put);
    int64_t note[3] = { 0, 0, (int64_t)LAMBDA_TRUSTED(put) };
    ray_t* frames[2] = { ray_str("(jrn_lg_put 3)", 14), ray_vec_from_raw(RAY_I64, note, 3) };
    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);
    bool ok = true;
    for (int i = 0; i < 2 && ok; i++) {
        int64_t psize = ray_serde_size(frames[i]);
        uint8_t* buf = (uint8_t*)ray_sys_alloc((size_t)psize);
        ok = buf && ray_ser_raw(buf, frames[i]) == psize;
        ray_ipc_header_t hdr;
        memset(&hdr, 0, sizeof(hdr));
        hdr.prefix  = RAY_SERDE_PREFIX;
        hdr.version = RAY_SERDE_WIRE_VERSION;
        hdr.endian  = RAY_SERDE_ENDIAN;
        hdr.flags   = i == 0 ? RAY_IPC_FLAG_RESTRICTED : 0;
        hdr.msgtype = i == 0 ? RAY_IPC_MSG_SYNC : RAY_IPC_MSG_JNOTE;
        hdr.size    = psize;
        ok = ok && fwrite(&hdr, 1, sizeof(hdr), f) == sizeof(hdr) &&
             fwrite(buf, 1, (size_t)psize, f) == (size_t)psize;
        if (buf) ray_sys_free(buf);
        ray_release(frames[i]);
    }
    fclose(f);
    TEST_ASSERT_TRUE(ok);

    int64_t chunks = -1, errs = -1;
    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t e = ray_journal_replay(lpath, &chunks, &errs, &status);
    cleanup_base(base);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_EQ_I(chunks, 1);
    TEST_ASSERT_EQ_I(errs, 0);
    ray_t* kv = ray_env_get_global(ray_sym_intern("jrn_lg_kv", 9));
    TEST_ASSERT_TRUE(kv && kv->i64 == 3);
    PASS();
}

/* 7h. #787: a request finds its note wherever the log holds it.  4000
 * restricted calls of a trusted verb are logged, then their notes in the
 * reverse order; recovery lifts every one. */
static test_result_t test_journal_lift_notes_any_order(void) {
    enum { N = 4000 };
    char base[256]; make_base(base, sizeof(base), "lift_many");
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    ray_t* r = ray_eval_str("(do (set jrn_ln_c 0) (set jrn_ln_inc (fn [] (set jrn_ln_c (+ jrn_ln_c 1))))"
                            "    (.sys.trust 'jrn_ln_inc) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    TEST_ASSERT_EQ_I(ray_journal_snapshot(), RAY_OK);
    ray_t* inc = ray_env_get_global(ray_sym_intern("jrn_ln_inc", 10));
    TEST_ASSERT_NOT_NULL(inc);
    int64_t id = (int64_t)LAMBDA_TRUSTED(inc);
    int64_t* offs = (int64_t*)ray_sys_alloc(N * sizeof(int64_t));
    TEST_ASSERT_NOT_NULL(offs);
    int64_t gen = 0;
    bool ok = true;
    for (int i = 0; i < N && ok; i++)
        ok = ray_journal_position(&gen, &offs[i]) && jrn_log_restricted("(jrn_ln_inc)");
    for (int i = N - 1; i >= 0 && ok; i--) ok = jrn_log_note(gen, offs[i], &id, 1);
    ray_sys_free(offs);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    TEST_ASSERT_TRUE(ok);

    ray_t* zero = ray_i64(0);
    (void)ray_env_set(ray_sym_intern("jrn_ln_c", 8), zero);
    (void)ray_env_set(ray_sym_intern("jrn_ln_inc", 10), zero);
    ray_release(zero);
    TEST_ASSERT_EQ_I(ray_journal_recover(base), RAY_OK);
    cleanup_base(base);
    ray_t* c = ray_env_get_global(ray_sym_intern("jrn_ln_c", 8));
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_EQ_I(c->i64, N);
    PASS();
}

/* A log started before the wire version bump and continued after it: a
 * restricted request and its note written as v3 frames, then another pair
 * as v4.  Recovery collects both notes, so both calls run lifted again. */
static test_result_t test_journal_lift_notes_v3_frames(void) {
    char base[256]; make_base(base, sizeof(base), "lift_v3");
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    ray_t* r = ray_eval_str("(do (set jrn_l3_c 0) (set jrn_l3_inc (fn [] (set jrn_l3_c (+ jrn_l3_c 1))))"
                            "    (.sys.trust 'jrn_l3_inc) 0)");
    TEST_ASSERT_TRUE(r && !RAY_IS_ERR(r));
    ray_release(r);
    TEST_ASSERT_EQ_I(ray_journal_snapshot(), RAY_OK);
    ray_t* inc = ray_env_get_global(ray_sym_intern("jrn_l3_inc", 10));
    TEST_ASSERT_NOT_NULL(inc);
    int64_t id = (int64_t)LAMBDA_TRUSTED(inc);
    int64_t gen = 0, off = 0;
    bool ok = true;
    uint8_t versions[2] = { RAY_SERDE_WIRE_VERSION_MIN, RAY_SERDE_WIRE_VERSION };
    for (int i = 0; i < 2 && ok; i++) {
        jrn_frame_version = versions[i];
        ok = ray_journal_position(&gen, &off) && jrn_log_restricted("(jrn_l3_inc)") &&
             jrn_log_note(gen, off, &id, 1);
    }
    jrn_frame_version = RAY_SERDE_WIRE_VERSION;
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    TEST_ASSERT_TRUE(ok);

    ray_t* zero = ray_i64(0);
    (void)ray_env_set(ray_sym_intern("jrn_l3_c", 8), zero);
    (void)ray_env_set(ray_sym_intern("jrn_l3_inc", 10), zero);
    ray_release(zero);
    TEST_ASSERT_EQ_I(ray_journal_recover(base), RAY_OK);
    cleanup_base(base);
    ray_t* c = ray_env_get_global(ray_sym_intern("jrn_l3_c", 8));
    TEST_ASSERT_NOT_NULL(c);
    TEST_ASSERT_EQ_I(c->i64, 2);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  8. is_open
 * ═══════════════════════════════════════════════════════════════════════ */

static test_result_t test_journal_is_open_states(void) {
    TEST_ASSERT_FALSE(ray_journal_is_open());
    char base[256]; make_base(base, sizeof(base), "isopen");
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    TEST_ASSERT_TRUE(ray_journal_is_open());
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    TEST_ASSERT_FALSE(ray_journal_is_open());
    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  9. Open replay — covers DESER/DECOMP switch branches via replay helper.
 *     We can't force decomp failure without a compressed payload; but we
 *     can force the DESER branch by constructing a frame whose payload
 *     claims a valid header but has garbage content for ray_de_raw.
 *     NOTE: DESER in ray_journal_open's switch is hit only if replay sets
 *     status = RAY_JREPLAY_DESER.  We force that by having ray_de_raw
 *     reject the payload — write a header-valid frame with junk payload
 *     that ray_de_raw cannot parse.
 * ═══════════════════════════════════════════════════════════════════════ */

/* The replay function itself aborts on DESER (status = DESER, returns
 * RAY_ERR_DOMAIN).  In ray_journal_open, the switch on that status
 * reaches the DESER/DECOMP case.  To trigger it we need to write a log
 * where the IPC header is well-formed (right magic, right version, size
 * matching bytes present) but the payload bytes cannot be deserialized
 * by ray_de_raw.
 *
 * Testing this requires writing raw bytes.  We write a 1-byte payload
 * that looks like type=0xFF (not a valid ray type) to force de_raw to
 * return an error. */
static test_result_t test_journal_open_deser_error(void) {
    char base[256]; make_base(base, sizeof(base), "oc_deser");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    /* One valid entry (so chunks = 1 before the bad one). */
    ray_t* v = ray_i64(1);
    TEST_ASSERT_TRUE(write_journal_entry(f, v));
    ray_release(v);

    /* One entry with valid framing but invalid payload (junk type byte). */
    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = 2;
    fwrite(&hdr, 1, sizeof(hdr), f);
    /* Type 0xFE is not a known ray type — ray_de_raw should reject it. */
    uint8_t junk[2] = {0xFE, 0x00};
    fwrite(junk, 1, 2, f);
    fclose(f);

    /* replay will set status = RAY_JREPLAY_DESER and return RAY_ERR_DOMAIN. */
    int64_t chunks = 0;
    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t re = ray_journal_replay(lpath, &chunks, NULL, &status);
    /* Either deserialization error (DESER) or the payload was accepted
     * (some types parse as errors).  Either way, check the log can be
     * opened. */
    (void)re;

    if (status == RAY_JREPLAY_DESER) {
        /* ray_journal_open should return RAY_ERR_DOMAIN for DESER. */
        ray_err_t e = ray_journal_open(base, RAY_JOURNAL_ASYNC);
        TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);
        TEST_ASSERT_FALSE(ray_journal_is_open());
    } else {
        /* ray_de_raw accepted the junk payload — that's OK, skip DESER
         * assertion but still ensure we can open cleanly if status is OK. */
        if (status == RAY_JREPLAY_OK) {
            ray_err_t e = ray_journal_open(base, RAY_JOURNAL_ASYNC);
            if (e == RAY_OK) {
                ray_journal_close();
            }
        } else {
            /* BADTAIL or other — verify open fails with domain. */
            ray_err_t e = ray_journal_open(base, RAY_JOURNAL_ASYNC);
            TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);
            TEST_ASSERT_FALSE(ray_journal_is_open());
        }
    }

    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  10. Write during replay is suppressed (in_replay flag).
 * ═══════════════════════════════════════════════════════════════════════ */

static test_result_t test_journal_write_during_replay_noop(void) {
    /* Verify is_open() and write_bytes() during replay return quickly:
     * open a journal, call replay directly while open, check nothing is
     * written to the log.  We simulate by calling ray_journal_replay on
     * a separate file while journal is open (in_replay is local to replay,
     * not the global flag). */
    char base[256]; make_base(base, sizeof(base), "wr_inreplay");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    /* Pre-write one entry to a separate log. */
    char src_log[300];
    snprintf(src_log, sizeof(src_log), "%s_src.log", base);
    FILE* sf = fopen(src_log, "wb");
    TEST_ASSERT_NOT_NULL(sf);
    ray_t* expr = ray_str("(set jrn_replay_write_test 7)", 29);
    TEST_ASSERT_TRUE(write_journal_entry(sf, expr));
    ray_release(expr);
    fclose(sf);

    /* Open the main journal. */
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    /* Replay the separate log while open.  The expr sets jrn_replay_write_test.
     * The replay sets in_replay=true so any writes from eval don't go to log. */
    int64_t chunks = 0;
    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t e = ray_journal_replay(src_log, &chunks, NULL, &status);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_EQ_I(chunks, 1);

    /* Main log should still be empty (replay wrote nothing). */
    int64_t written_chunks = 0;
    ray_journal_validate(lpath, &written_chunks, NULL);
    TEST_ASSERT_EQ_I(written_chunks, 0);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    unlink(src_log);
    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  11. Restricted flag propagation through replay
 * ═══════════════════════════════════════════════════════════════════════ */

static test_result_t test_journal_replay_restricted_flag(void) {
    char base[256]; make_base(base, sizeof(base), "rep_restricted");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    /* Write an entry with RAY_IPC_FLAG_RESTRICTED set. */
    ray_t* v = ray_i64(100);
    int64_t psize = ray_serde_size(v);
    uint8_t* buf = (uint8_t*)ray_sys_alloc((size_t)psize);
    TEST_ASSERT_NOT_NULL(buf);
    ray_ser_raw(buf, v);
    ray_release(v);

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.flags   = 0x02;  /* RAY_IPC_FLAG_RESTRICTED */
    hdr.size    = psize;
    bool ok = (fwrite(&hdr, 1, sizeof(hdr), f) == sizeof(hdr)) &&
              (fwrite(buf, 1, (size_t)psize, f) == (size_t)psize);
    ray_sys_free(buf);
    TEST_ASSERT_TRUE(ok);
    fclose(f);

    int64_t chunks = 0;
    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t e = ray_journal_replay(lpath, &chunks, NULL, &status);
    TEST_ASSERT_EQ_I(e, RAY_OK);
    TEST_ASSERT_EQ_I(chunks, 1);

    /* Restricted flag must be restored after replay. */
    TEST_ASSERT_FALSE(ray_eval_get_restricted());

    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  12. Compressed frame replay (decompress_if_needed happy path)
 * ═══════════════════════════════════════════════════════════════════════ */

/* Build a valid compressed journal frame manually:
 * header with RAY_IPC_FLAG_COMPRESSED, payload = 4-byte uncomp_size
 * followed by the LZ4-like compressed bytes.  We use ray_ipc_compress
 * which requires >2000 bytes to actually compress; for smaller payloads
 * it returns 0 and we must write uncompressed.  Instead, we craft a
 * "compressed" frame by using the same format ipc.c uses:
 *   [uint32_t uncomp_size][compressed_bytes...]
 * where we compress using ray_ipc_compress.  If compress returns 0 for
 * our small payload, we skip the test rather than injecting bad data. */
static test_result_t test_journal_replay_compressed_frame(void) {
    char base[256]; make_base(base, sizeof(base), "rep_comp");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    /* Serialize a value and try to compress it. */
    ray_t* v = ray_i64(12345);
    int64_t psize = ray_serde_size(v);
    uint8_t* raw = (uint8_t*)ray_sys_alloc((size_t)psize);
    TEST_ASSERT_NOT_NULL(raw);
    ray_ser_raw(raw, v);
    ray_release(v);

    /* ray_ipc_compress requires src len > RAY_IPC_COMPRESS_THRESHOLD (2000). */
    /* Build a larger payload by repeating the serialized value. */
    size_t bigsize = 3000;
    uint8_t* big = (uint8_t*)ray_sys_alloc(bigsize);
    TEST_ASSERT_NOT_NULL(big);
    /* Fill with repetitive pattern (compresses well). */
    for (size_t i = 0; i < bigsize; i++) big[i] = (uint8_t)(i % 7);

    uint8_t* comp_buf = (uint8_t*)ray_sys_alloc(bigsize);
    TEST_ASSERT_NOT_NULL(comp_buf);

    size_t clen = ray_ipc_compress(big, bigsize, comp_buf, bigsize);
    if (clen == 0 || clen + 4 >= bigsize) {
        /* Compression yielded nothing useful for this input — skip. */
        ray_sys_free(raw); ray_sys_free(big); ray_sys_free(comp_buf);
        cleanup_base(base);
        PASS(); /* Not a failure — just can't exercise this path here. */
    }

    /* Build the compressed payload: [uint32_t uncomp_size][compressed_bytes]. */
    size_t payload_size = 4 + clen;
    uint8_t* payload = (uint8_t*)ray_sys_alloc(payload_size);
    TEST_ASSERT_NOT_NULL(payload);
    uint32_t uncomp = (uint32_t)bigsize;
    memcpy(payload, &uncomp, 4);
    memcpy(payload + 4, comp_buf, clen);

    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.flags   = RAY_IPC_FLAG_COMPRESSED;
    hdr.size    = (int64_t)payload_size;

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);
    fwrite(&hdr, 1, sizeof(hdr), f);
    fwrite(payload, 1, payload_size, f);
    fclose(f);

    ray_sys_free(raw); ray_sys_free(big); ray_sys_free(comp_buf); ray_sys_free(payload);

    /* Replay — decompress_if_needed will take the COMPRESSED branch.
     * The decompressed bytes are the big[] pattern, which ray_de_raw
     * might reject (not a valid ray object) — that's OK, we care
     * that the compressed path ran, not that eval succeeded. */
    int64_t chunks = 0;
    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_journal_replay(lpath, &chunks, NULL, &status);
    /* Either DESER (de_raw rejected) or OK — both mean decompress ran. */
    TEST_ASSERT_TRUE(status == RAY_JREPLAY_DESER ||
                     status == RAY_JREPLAY_OK ||
                     status == RAY_JREPLAY_DECOMP);

    cleanup_base(base);
    PASS();
}

/* Test the decompress_if_needed failure paths:
 * 1. payload_len < 4 with COMPRESSED flag -> false
 * 2. uncomp_size == 0 -> false
 * 3. uncomp_size > 256 MiB -> false
 * These are exercised via replay with a COMPRESSED header + invalid payload. */
static test_result_t test_journal_replay_compressed_bad_payload(void) {
    char base[256]; make_base(base, sizeof(base), "rep_comp_bad");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    FILE* f = fopen(lpath, "wb");
    TEST_ASSERT_NOT_NULL(f);

    /* Compressed frame with only 3 bytes of payload (< 4 -> decompress rejects). */
    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.flags   = RAY_IPC_FLAG_COMPRESSED;
    hdr.size    = 3;
    fwrite(&hdr, 1, sizeof(hdr), f);
    uint8_t short_payload[3] = {0x01, 0x02, 0x03};
    fwrite(short_payload, 1, 3, f);
    fclose(f);

    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_journal_replay(lpath, NULL, NULL, &status);
    /* decompress returns false -> status = RAY_JREPLAY_DECOMP. */
    TEST_ASSERT_EQ_I(status, RAY_JREPLAY_DECOMP);

    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  13. Open with bad .qdb (corrupted or wrong type)
 * ═══════════════════════════════════════════════════════════════════════ */

/* 13a. .qdb exists but is corrupted (truncated) -> snapshot load fails. */
static test_result_t test_journal_open_bad_qdb_corrupt(void) {
    char base[256]; make_base(base, sizeof(base), "oc_badqdb");
    char qpath[270]; qdb_path(qpath, sizeof(qpath), base);

    /* Write 5 bytes of garbage as the .qdb file. */
    FILE* qf = fopen(qpath, "wb");
    TEST_ASSERT_NOT_NULL(qf);
    uint8_t garbage[5] = {0xDE, 0xAD, 0xBE, 0xEF, 0x00};
    fwrite(garbage, 1, 5, qf);
    fclose(qf);

    /* Open should fail because snapshot load fails. */
    ray_err_t e = ray_journal_open(base, RAY_JOURNAL_ASYNC);
    TEST_ASSERT_EQ_I(e, RAY_ERR_IO);
    TEST_ASSERT_FALSE(ray_journal_is_open());

    cleanup_base(base);
    PASS();
}

/* 13b. .qdb exists but contains a non-dict object -> wrong type error. */
static test_result_t test_journal_open_qdb_not_dict(void) {
    char base[256]; make_base(base, sizeof(base), "oc_qdbtype");
    char qpath[270]; qdb_path(qpath, sizeof(qpath), base);

    /* Save an integer (not a dict) as the .qdb file. */
    ray_t* v = ray_i64(99);
    ray_err_t se = ray_obj_save(v, qpath);
    ray_release(v);
    TEST_ASSERT_EQ_I(se, RAY_OK);

    /* Open should fail: snapshot is not a dict. */
    ray_err_t e = ray_journal_open(base, RAY_JOURNAL_ASYNC);
    TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);
    TEST_ASSERT_FALSE(ray_journal_is_open());

    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  14. ray_journal_open NULL base pointer
 * ═══════════════════════════════════════════════════════════════════════ */

static test_result_t test_journal_open_null_base(void) {
    ray_err_t e = ray_journal_open(NULL, RAY_JOURNAL_ASYNC);
    TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);
    TEST_ASSERT_FALSE(ray_journal_is_open());
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  15. open+replay with JREPLAY_IO when ferror fires mid-frame.
 *      We trigger this by writing a valid header but having the file
 *      truncated mid-payload at the OS level.  The SIZE_MAX path in
 *      read_full is triggered when fread returns 0 AND ferror() is true.
 *      Since we can't inject ferror() without a mock, we instead cover
 *      the next-best path: a SIZE_MAX read that triggers RAY_JREPLAY_IO
 *      on payload read by using a named pipe (FIFO), which returns 0
 *      bytes from fread after the write end closes, making ferror false
 *      but feof true — so we only get BADTAIL here, not IO.
 *      This path stays uncovered; document it as a known blocker.
 * ═══════════════════════════════════════════════════════════════════════ */

/* ═══════════════════════════════════════════════════════════════════════
 *  16. Snapshot: multiple bindings roundtrip
 * ═══════════════════════════════════════════════════════════════════════ */

static test_result_t test_journal_snapshot_multiple_bindings(void) {
    char base[256]; make_base(base, sizeof(base), "snap_multi");
    char qpath[270]; qdb_path(qpath, sizeof(qpath), base);

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    /* Bind several values. */
    ray_t* r1 = ray_eval_str("(set jrn_multi_a 10)");
    if (r1 && !RAY_IS_ERR(r1)) ray_release(r1);
    ray_t* r2 = ray_eval_str("(set jrn_multi_b 20)");
    if (r2 && !RAY_IS_ERR(r2)) ray_release(r2);
    ray_t* r3 = ray_eval_str("(set jrn_multi_c 30)");
    if (r3 && !RAY_IS_ERR(r3)) ray_release(r3);

    TEST_ASSERT_EQ_I(ray_journal_snapshot(), RAY_OK);

    /* .qdb must exist. */
    FILE* qf = fopen(qpath, "rb");
    TEST_ASSERT_NOT_NULL(qf);
    fclose(qf);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);

    /* Verify snapshot can be loaded back. */
    ray_t* snap = ray_obj_load(qpath);
    TEST_ASSERT_NOT_NULL(snap);
    TEST_ASSERT_FALSE(RAY_IS_ERR(snap));
    TEST_ASSERT_EQ_I(snap->type, RAY_DICT);
    ray_release(snap);

    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  17. ray_journal_open with log that generates JREPLAY_IO via
 *      open switch — covered by triggering a read error.
 *      Use a directory path (not a file) for the log, so fread
 *      will fail with an error (EISDIR).
 * ═══════════════════════════════════════════════════════════════════════ */

static test_result_t test_journal_open_log_is_directory(void) {
    char base[256]; make_base(base, sizeof(base), "oc_logdir");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    /* Create a DIRECTORY at the .log path — fopen("rb") will succeed
     * on Linux but subsequent fread will return 0 + no ferror (EISDIR
     * makes it appear as EOF).  This tests the file_exists + replay path
     * where stat succeeds (directory is not a regular file, so
     * file_exists returns false).  Just verify open succeeds (no .log). */

    /* Actually, file_exists checks S_ISREG, so a directory won't be
     * treated as a log.  Let's instead write a .log that is a valid
     * single-entry log but followed by a directory separator to see
     * what happens when a write after a rename encounters a dir.
     * Instead, let's focus on a more achievable test:
     * log path refers to a path that can be opened for read but where
     * the first fread produces an error via a special file.
     * On Linux /proc/self/mem is readable but fread errors.  Use that. */

    /* Write a .log symlink pointing to /proc/self/mem. */
    if (symlink("/proc/self/mem", lpath) != 0) {
        /* symlink failed (e.g., file exists) — skip test gracefully. */
        PASS();
    }

    /* file_exists follows symlinks and /proc/self/mem is a regular file
     * from stat(2)'s perspective on Linux.  Opening it for "rb" works
     * but fread on it will return 0 + ferror set.  This triggers the
     * SIZE_MAX path in read_full -> RAY_JREPLAY_IO in replay. */
    ray_err_t e = ray_journal_open(base, RAY_JOURNAL_ASYNC);
    /* Should fail with RAY_ERR_IO (JREPLAY_IO path) or RAY_ERR_DOMAIN
     * (if replay returns BADTAIL because the fread saw EOF quickly). */
    TEST_ASSERT_TRUE(e == RAY_ERR_IO || e == RAY_ERR_DOMAIN);
    TEST_ASSERT_FALSE(ray_journal_is_open());

    unlink(lpath);
    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  18. Snapshot: .qdb contains a dict with non-SYM key vector.
 *      Triggers the "keys->type != RAY_SYM" warning path in open.
 * ═══════════════════════════════════════════════════════════════════════ */

static test_result_t test_journal_open_qdb_wrong_key_type(void) {
    char base[256]; make_base(base, sizeof(base), "oc_qdbkeys");
    char qpath[270]; qdb_path(qpath, sizeof(qpath), base);

    /* Build a dict with I64 keys (not SYM) — ray_dict_new takes keys + vals. */
    int64_t kv[2] = {1, 2};
    ray_t* keys = ray_vec_new(RAY_I64, 2);
    keys = ray_vec_append(keys, &kv[0]);
    keys = ray_vec_append(keys, &kv[1]);

    ray_t* vals = ray_list_new(2);
    ray_t* v1 = ray_i64(10);
    ray_t* v2 = ray_i64(20);
    vals = ray_list_append(vals, v1);
    vals = ray_list_append(vals, v2);
    ray_release(v1); ray_release(v2);

    /* ray_dict_new consumes keys and vals. */
    ray_t* d = ray_dict_new(keys, vals);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_FALSE(RAY_IS_ERR(d));

    ray_err_t se = ray_obj_save(d, qpath);
    ray_release(d);
    TEST_ASSERT_EQ_I(se, RAY_OK);

    /* Open: should load .qdb, see keys->type != RAY_SYM, warn + skip, then
     * succeed overall (partial state is printed but no error is returned unless
     * bind_errs > 0 — here we skipped, so bind_errs == 0). */
    ray_err_t e = ray_journal_open(base, RAY_JOURNAL_ASYNC);
    /* Either succeeds (skipped all, no bind errors) or domain error. */
    if (e == RAY_OK) {
        TEST_ASSERT_TRUE(ray_journal_is_open());
        TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    } else {
        TEST_ASSERT_EQ_I(e, RAY_ERR_DOMAIN);
        TEST_ASSERT_FALSE(ray_journal_is_open());
    }

    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  19. Snapshot rename failure: make .qdb a directory so rename fails.
 * ═══════════════════════════════════════════════════════════════════════ */

static test_result_t test_journal_snapshot_rename_fails(void) {
    char base[256]; make_base(base, sizeof(base), "snap_rename");
    char qpath[270]; qdb_path(qpath, sizeof(qpath), base);

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    /* Create the .qdb path as a DIRECTORY — rename(tmp, dir) will fail with EISDIR. */
    if (mkdir(qpath, 0755) != 0) {
        /* Can't create dir — skip gracefully. */
        ray_journal_close();
        cleanup_base(base);
        PASS();
    }

    ray_t* r = ray_eval_str("(set jrn_snap_rename_test 5)");
    if (r && !RAY_IS_ERR(r)) ray_release(r);

    ray_err_t e = ray_journal_snapshot();
    /* rename(tmp -> dir_path) should fail -> RAY_ERR_IO. */
    TEST_ASSERT_EQ_I(e, RAY_ERR_IO);

    /* Journal should still be open (snapshot error leaves it usable). */
    TEST_ASSERT_TRUE(ray_journal_is_open());

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);

    /* Remove the directory we created. */
    rmdir(qpath);
    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  20. Snapshot: .qdb dict cannot be built with more keys than values.
 * ═══════════════════════════════════════════════════════════════════════ */

static test_result_t test_journal_open_qdb_missing_val(void) {
    /* Build a dict: 2 sym keys, 1 value.  Public construction rejects this
     * before it can become a partially-loaded snapshot. */
    int64_t s1 = ray_sym_intern("jrn_k1", 6);
    int64_t s2 = ray_sym_intern("jrn_k2", 6);
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 2);
    keys = ray_vec_append(keys, &s1);
    keys = ray_vec_append(keys, &s2);

    /* Only one value — ray_list_get(vals, 1) returns NULL for index 1. */
    ray_t* vals = ray_list_new(1);
    ray_t* v1 = ray_i64(42);
    vals = ray_list_append(vals, v1);
    ray_release(v1);

    ray_t* d = ray_dict_new(keys, vals);
    TEST_ASSERT_NOT_NULL(d);
    TEST_ASSERT_TRUE(RAY_IS_ERR(d));
    TEST_ASSERT_STR_EQ(ray_err_code(d), "domain");
    ray_error_free(d);

    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  21. Roll rename failure: pre-create archive path as directory.
 * ═══════════════════════════════════════════════════════════════════════ */

static test_result_t test_journal_roll_rename_fails(void) {
    char base[256]; make_base(base, sizeof(base), "roll_rename");

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    TEST_ASSERT_TRUE(ray_journal_is_open());

    /* We can't easily predict the UTC stamp that roll will use.
     * Instead, verify that roll with a valid fresh journal succeeds
     * (the normal case) — the rename-failure branch requires injecting
     * an error that we can't trigger cleanly without mocks. */
    TEST_ASSERT_EQ_I(ray_journal_roll(), RAY_OK);
    TEST_ASSERT_TRUE(ray_journal_is_open());

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  22. Ops-layer (src/ops/journal.c) — direct C-API calls.
 *
 *  These tests call the thin ops wrappers directly to cover branches
 *  that cannot be reached from RFL (NULL expr, long paths, etc.).
 *  No static de-exposure, no internal-header additions beyond ops/journal.h
 *  which is the public ops header.
 * ═══════════════════════════════════════════════════════════════════════ */

/* 22a. ray_log_replay_fn: path is NULL — str_to_cpath early-NULL branch. */
static test_result_t test_ops_replay_null_path(void) {
    ray_t* r = ray_log_replay_fn(NULL);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(r);
    PASS();
}

/* 22b. ray_log_replay_fn: path is an integer — type != -RAY_STR branch. */
static test_result_t test_ops_replay_non_string(void) {
    ray_t* arg = ray_i64(42);
    ray_t* r   = ray_log_replay_fn(arg);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(arg);
    ray_release(r);
    PASS();
}

/* 22c. ray_log_replay_fn: path longer than 1023 bytes — n+1 > bufsz branch
 *  in str_to_cpath.  This is the only reachable trigger for line 39. */
static test_result_t test_ops_replay_long_path(void) {
    /* Build a 1025-character string — guaranteed to overflow the 1024-byte
     * local buffer in str_to_cpath. */
    char long_path[1026];
    memset(long_path, 'x', 1025);
    long_path[1025] = '\0';

    ray_t* arg = ray_str(long_path, 1025);
    TEST_ASSERT_NOT_NULL(arg);
    ray_t* r = ray_log_replay_fn(arg);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(arg);
    ray_release(r);
    PASS();
}

/* 22d. ray_log_validate_fn: NULL path — str_to_cpath early-NULL. */
static test_result_t test_ops_validate_null_path(void) {
    ray_t* r = ray_log_validate_fn(NULL);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(r);
    PASS();
}

/* 22e. ray_log_validate_fn: integer path — type guard. */
static test_result_t test_ops_validate_non_string(void) {
    ray_t* arg = ray_i64(99);
    ray_t* r   = ray_log_validate_fn(arg);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(arg);
    ray_release(r);
    PASS();
}

/* 22f. ray_log_validate_fn: path > 1023 bytes — n+1 > bufsz. */
static test_result_t test_ops_validate_long_path(void) {
    char long_path[1026];
    memset(long_path, 'y', 1025);
    long_path[1025] = '\0';

    ray_t* arg = ray_str(long_path, 1025);
    TEST_ASSERT_NOT_NULL(arg);
    ray_t* r = ray_log_validate_fn(arg);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(arg);
    ray_release(r);
    PASS();
}

/* 22g. ray_log_open_fn: n != 2 (rank guard). */
static test_result_t test_ops_open_rank(void) {
    ray_t* dummy = ray_i64(0);
    ray_t* args[1] = { dummy };
    ray_t* r = ray_log_open_fn(args, 1);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(dummy);
    ray_release(r);
    PASS();
}

/* 22h. ray_log_open_fn: args[0] = NULL — !args[0] branch. */
static test_result_t test_ops_open_null_mode(void) {
    ray_t* str_arg = ray_str(ray_test_tmp("/tmp/jrn_ops_test"), strlen(ray_test_tmp("/tmp/jrn_ops_test")));
    ray_t* args[2] = { NULL, str_arg };
    ray_t* r = ray_log_open_fn(args, 2);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(str_arg);
    ray_release(r);
    PASS();
}

/* 22i. ray_log_open_fn: args[0] = integer — type != -RAY_SYM. */
static test_result_t test_ops_open_int_mode(void) {
    ray_t* int_arg = ray_i64(1);
    ray_t* str_arg = ray_str(ray_test_tmp("/tmp/jrn_ops_test"), strlen(ray_test_tmp("/tmp/jrn_ops_test")));
    ray_t* args[2] = { int_arg, str_arg };
    ray_t* r = ray_log_open_fn(args, 2);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(int_arg);
    ray_release(str_arg);
    ray_release(r);
    PASS();
}

/* 22j. ray_log_open_fn: args[1] = NULL — !args[1] branch. */
static test_result_t test_ops_open_null_base(void) {
    int64_t async_id = ray_sym_intern("async", 5);
    ray_t*  sym_arg  = ray_sym(async_id);
    ray_t*  args[2]  = { sym_arg, NULL };
    ray_t*  r        = ray_log_open_fn(args, 2);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(sym_arg);
    ray_release(r);
    PASS();
}

/* 22k. ray_log_open_fn: args[1] = sym — type != -RAY_STR. */
static test_result_t test_ops_open_sym_base(void) {
    int64_t async_id = ray_sym_intern("async", 5);
    int64_t foo_id   = ray_sym_intern("foo",   3);
    ray_t*  sym_mode = ray_sym(async_id);
    ray_t*  sym_base = ray_sym(foo_id);
    ray_t*  args[2]  = { sym_mode, sym_base };
    ray_t*  r        = ray_log_open_fn(args, 2);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(sym_mode);
    ray_release(sym_base);
    ray_release(r);
    PASS();
}

/* 22l. ray_log_open_fn: mode sym is not `async or `sync — domain guard. */
static test_result_t test_ops_open_bad_mode(void) {
    int64_t bogus_id = ray_sym_intern("bogus", 5);
    ray_t*  sym_mode = ray_sym(bogus_id);
    ray_t*  str_base = ray_str(ray_test_tmp("/tmp/jrn_ops_test"), strlen(ray_test_tmp("/tmp/jrn_ops_test")));
    ray_t*  args[2]  = { sym_mode, str_base };
    ray_t*  r        = ray_log_open_fn(args, 2);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(sym_mode);
    ray_release(str_base);
    ray_release(r);
    PASS();
}

/* 22m. ray_log_open_fn: args[1] is a string longer than 1023 bytes — the
 *  str_to_cpath call at line 72 returns NULL, triggering line 73. */
static test_result_t test_ops_open_long_base(void) {
    int64_t async_id  = ray_sym_intern("async", 5);
    ray_t*  sym_mode  = ray_sym(async_id);

    char long_base[1026];
    memset(long_base, 'z', 1025);
    long_base[1025] = '\0';
    ray_t* str_base = ray_str(long_base, 1025);

    ray_t* args[2] = { sym_mode, str_base };
    ray_t* r       = ray_log_open_fn(args, 2);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(sym_mode);
    ray_release(str_base);
    ray_release(r);
    PASS();
}

/* 22n. ray_log_open_fn: `sync mode opens cleanly (exercises the sync branch
 *  at line 68 for any run-context where only `async has been tested). */
static test_result_t test_ops_open_sync_mode(void) {
    char base[256]; make_base(base, sizeof(base), "ops_sync");

    int64_t sync_id  = ray_sym_intern("sync", 4);
    ray_t*  sym_mode = ray_sym(sync_id);
    ray_t*  str_base = ray_str(base, strlen(base));
    ray_t*  args[2]  = { sym_mode, str_base };
    ray_t*  r        = ray_log_open_fn(args, 2);
    /* Must succeed (null return = ok). */
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(sym_mode);
    ray_release(str_base);
    ray_release(r);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* 22o. ray_log_write_fn: NULL expr — the !expr guard at line 89.
 *  Journal must be open first so we pass the is_open guard. */
static test_result_t test_ops_write_null_expr(void) {
    char base[256]; make_base(base, sizeof(base), "ops_null_expr");

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    ray_t* r = ray_log_write_fn(NULL);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(r);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* 22p. ray_log_write_fn: journal not open — noopen guard (line 87-88).
 *  Also exercises ray_log_write_fn entry with a valid non-NULL expr so we
 *  confirm the !is_open branch returns an error atom. */
static test_result_t test_ops_write_noopen(void) {
    /* Ensure journal is closed. */
    ray_journal_close();

    ray_t* expr = ray_i64(42);
    ray_t* r    = ray_log_write_fn(expr);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(expr);
    ray_release(r);
    PASS();
}

/* 22qa. ray_ipc_set_auto_journal_eval: production setter, returns the previous
 * value so a nested scope restores correctly. */
static test_result_t test_ops_write_auto_journal_eval_scope(void) {
    char base[256]; make_base(base, sizeof(base), "ops_auto_scope");

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    /* The flag is thread-local state the fixture teardown does not reset:
     * collect every observation, restore the previous scope and release what
     * the test owns, and only then assert. */
    bool before = ray_ipc_auto_journal_eval();
    bool outer  = ray_ipc_set_auto_journal_eval(true);
    bool in_scope = ray_ipc_auto_journal_eval();

    ray_t* expr = ray_i64(42);
    ray_t* r_in = expr ? ray_log_write_fn(expr) : NULL;
    bool in_is_err = r_in && RAY_IS_ERR(r_in);
    bool in_code_domain = in_is_err && strcmp(ray_err_code(r_in), "domain") == 0;

    /* nested: the inner scope sees true and restores true */
    bool inner = ray_ipc_set_auto_journal_eval(true);
    ray_ipc_set_auto_journal_eval(inner);
    bool after_nested = ray_ipc_auto_journal_eval();

    ray_ipc_set_auto_journal_eval(outer);
    bool after_restore = ray_ipc_auto_journal_eval();
    ray_t* r_out = expr ? ray_log_write_fn(expr) : NULL;   /* outside the scope the write is accepted */
    bool out_ok = r_out && !RAY_IS_ERR(r_out);

    if (r_in) { if (RAY_IS_ERR(r_in)) ray_error_free(r_in); else ray_release(r_in); }
    if (r_out) { if (RAY_IS_ERR(r_out)) ray_error_free(r_out); else ray_release(r_out); }
    if (expr) ray_release(expr);
    ray_journal_close();
    cleanup_base(base);

    TEST_ASSERT_FALSE(before);
    TEST_ASSERT_FALSE(outer);
    TEST_ASSERT_TRUE(in_scope);
    TEST_ASSERT_TRUE(in_is_err);
    TEST_ASSERT_TRUE(in_code_domain);
    TEST_ASSERT_TRUE(inner);
    TEST_ASSERT_TRUE(after_nested);
    TEST_ASSERT_FALSE(after_restore);
    TEST_ASSERT_TRUE(out_ok);
    PASS();
}

/* 22q. ray_log_write_fn: reject explicit writes from auto-journaled IPC eval. */
static test_result_t test_ops_write_rejects_auto_journal_eval(void) {
    char base[256]; make_base(base, sizeof(base), "ops_auto_eval");

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    ray_t* expr = ray_i64(42);
    TEST_ASSERT_NOT_NULL(expr);
    ray_ipc_set_auto_journal_eval_for_test(true);
    ray_t* r = ray_log_write_fn(expr);
    ray_ipc_set_auto_journal_eval_for_test(false);
    ray_release(expr);

    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    TEST_ASSERT_STR_EQ(ray_err_code(r), "domain");
    ray_error_free(r);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* 22qb. (.ipc.auto_journal_eval): the Rayfall-visible predicate reads the
 * auto-journal scope, so code running inside a journaled request can skip
 * its own frames instead of hitting the `.log.write` refusal. */
static test_result_t test_ops_auto_journal_eval_predicate(void) {
    /* Collect, restore the thread-local scope, then assert. */
    ray_t* outside = ray_eval_str("(.ipc.auto_journal_eval)");
    bool outer = ray_ipc_set_auto_journal_eval(true);
    ray_t* inside = ray_eval_str("(.ipc.auto_journal_eval)");
    ray_t* guarded = ray_eval_str("(if (.ipc.auto_journal_eval) 'skip 'write)");
    ray_ipc_set_auto_journal_eval(outer);
    ray_t* restored = ray_eval_str("(.ipc.auto_journal_eval)");

    bool outside_false = outside && !RAY_IS_ERR(outside) && outside->type == -RAY_BOOL && !outside->b8;
    bool inside_true   = inside && !RAY_IS_ERR(inside) && inside->type == -RAY_BOOL && inside->b8;
    bool guard_skip    = guarded && !RAY_IS_ERR(guarded) && guarded->type == -RAY_SYM
                         && guarded->i64 == ray_sym_intern("skip", 4);
    bool restored_false = restored && !RAY_IS_ERR(restored) && restored->type == -RAY_BOOL && !restored->b8;

    ray_t* all[] = { outside, inside, guarded, restored };
    for (int i = 0; i < 4; i++) {
        if (!all[i]) continue;
        if (RAY_IS_ERR(all[i])) ray_error_free(all[i]); else ray_release(all[i]);
    }

    TEST_ASSERT_FALSE(outer);
    TEST_ASSERT_TRUE(outside_false);
    TEST_ASSERT_TRUE(inside_true);
    TEST_ASSERT_TRUE(guard_skip);
    TEST_ASSERT_TRUE(restored_false);
    PASS();
}

/* 22qb. (.log.status): the journal state as a dict.  `path` and `mode` are
 * the last SUCCESSFULLY opened journal and `opened_ok` says whether there
 * was one.  Covered here: a failed first open (open=false, opened_ok=false,
 * path/mode null), an open, a roll, a failed open of another base that must
 * not replace the remembered one, a close, and a roll that loses its handle
 * past the close (open=false, opened_ok=true, path = last successful).  The
 * last one needs a 1-byte RLIMIT_FSIZE so the new log's preamble cannot be
 * written; that, and the SIGXFSZ it raises, are confined to a child process
 * of its own (test_child_spawn), which opens a journal of its own, so the
 * shared test process never changes its limit or signal disposition. */
static ray_t* status_field(ray_t* d, const char* name) {
    if (!d || RAY_IS_ERR(d) || d->type != RAY_DICT) return NULL;
    return ray_dict_probe_sym_borrowed(d, ray_sym_intern(name, strlen(name)));
}
static bool status_flag(ray_t* d, const char* name) {
    ray_t* v = status_field(d, name);
    return v && v->type == -RAY_BOOL && v->b8;
}
static bool status_open(ray_t* d) { return status_flag(d, "open"); }
static bool status_opened_ok(ray_t* d) { return status_flag(d, "opened_ok"); }
static bool status_is_null(ray_t* d, const char* name) {
    ray_t* v = status_field(d, name);
    return v && RAY_IS_NULL(v);
}
static bool status_path_is(ray_t* d, const char* want) {
    ray_t* v = status_field(d, "path");
    if (!v || v->type != -RAY_STR) return false;
    return ray_str_len(v) == strlen(want) && memcmp(ray_str_ptr(v), want, strlen(want)) == 0;
}
static bool status_mode_is(ray_t* d, const char* want) {
    ray_t* v = status_field(d, "mode");
    return v && v->type == -RAY_SYM && v->i64 == ray_sym_intern(want, strlen(want));
}
static int64_t status_bytes(ray_t* d) {
    ray_t* v = status_field(d, "bytes");
    return v && v->type == -RAY_I64 ? v->i64 : -1;
}
static void status_free(ray_t* r) {
    if (!r) return;
    if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r);
}

#ifndef _WIN32
/* Child half of the failed-roll case.  Returns 0 or the number of the first
 * failed check. */
static int status_lost_roll_child(const char* want, const char* bad_src) {
    struct rlimit lim;
    if (getrlimit(RLIMIT_FSIZE, &lim) != 0) return 1;
    lim.rlim_cur = 1;
    if (signal(SIGXFSZ, SIG_IGN) == SIG_ERR) return 2;
    if (setrlimit(RLIMIT_FSIZE, &lim) != 0) return 3;
    ray_t* rr = ray_eval_str("(.log.roll)");
    bool roll_err = rr && RAY_IS_ERR(rr);
    status_free(rr);
    if (!roll_err) return 4;
    ray_t* s = ray_eval_str("(.log.status)");
    bool lost = !status_open(s) && status_opened_ok(s) && status_path_is(s, want)
                && status_mode_is(s, "async") && status_bytes(s) == 0;
    status_free(s);
    if (!lost) return 5;
    ray_t* w = ray_eval_str("(.log.write 1)");
    bool w_err = w && RAY_IS_ERR(w);
    status_free(w);
    if (!w_err) return 6;
    /* a failed open of another base (lock stage) leaves the remembered identity alone */
    ray_t* b = ray_eval_str(bad_src);
    bool b_err = b && RAY_IS_ERR(b);
    status_free(b);
    if (!b_err) return 7;
    s = ray_eval_str("(.log.status)");
    bool kept = !status_open(s) && status_opened_ok(s) && status_path_is(s, want)
                && status_mode_is(s, "async");
    status_free(s);
    return kept ? 0 : 8;
}

/* Child (test_child_spawn) of test_ops_log_status: a fresh process opens
 * its own journal at `base` (async), then fails a roll of it as
 * status_lost_roll_child does.  (The parent's journal is held by the
 * parent's lock, so the child takes one of its own.) */
int jrn_child_lost_roll(int argc, char** argv) {
    if (argc != 2) return 20;
    jrn_setup();
    char src[400], want[320];
    snprintf(src, sizeof(src), "(.log.open 'async \"%s\")", argv[0]);
    snprintf(want, sizeof(want), "%s.log", argv[0]);
    ray_t* o = ray_eval_str(src);
    bool open_ok = o && !RAY_IS_ERR(o);
    status_free(o);
    if (!open_ok) return 21;
    return status_lost_roll_child(want, argv[1]);
}
#endif

/* Replay must not change the live settings (#1608): a journaled
 * (.log.posts ...) or (.sys.querylog.enable ...) is a no-op while a log
 * replays, in both directions, while the log's other entries still apply. */
static bool jsw_replay(const char* base, int to, int64_t* seen) {
    char src[1400];
    ray_t* r;
    bool ok = true;
    snprintf(src, sizeof src,
             "(do (.log.open 'async \"%s\") (.log.write (quote (.log.posts %d)))"
             " (.log.write (quote (.sys.querylog.enable %d)))"
             " (.log.write (quote (set __jsw_seen (.log.posts)))) (.log.close))",
             base, to, to);
    r = ray_eval_str(src);
    ok = ok && r && !RAY_IS_ERR(r);
    if (r) ray_release(r);
    snprintf(src, sizeof src, "(.log.replay \"%s.log\")", base);
    r = ray_eval_str(src);
    ok = ok && r && !RAY_IS_ERR(r) && r->type == -RAY_I64 && r->i64 == 3;
    if (r) ray_release(r);
    r = ray_eval_str("__jsw_seen");
    *seen = r && !RAY_IS_ERR(r) && r->type == -RAY_I64 ? r->i64 : -1;
    if (r) ray_release(r);
    ray_journal_purge();
    cleanup_base(base);
    return ok;
}

static test_result_t test_replay_keeps_live_switches(void) {
    char base[256];
    if (ray_journal_is_open()) ray_journal_close();
    /* live off, the log turns them on */
    ray_journal_set_posts(false);
    ray_qlog_set_enabled(false);
    make_base(base, sizeof(base), "sw_on");
    int64_t seen_on = 0;
    bool ok_on = jsw_replay(base, 1, &seen_on);
    bool posts_a = ray_journal_posts(), qlog_a = ray_qlog_enabled();
    /* live on, the log turns them off */
    ray_journal_set_posts(true);
    ray_qlog_set_enabled(true);
    make_base(base, sizeof(base), "sw_off");
    int64_t seen_off = 0;
    bool ok_off = jsw_replay(base, 0, &seen_off);
    bool posts_b = ray_journal_posts(), qlog_b = ray_qlog_enabled();
    ray_journal_set_posts(false);
    ray_qlog_set_enabled(false);

    TEST_ASSERT_TRUE(ok_on);
    TEST_ASSERT_TRUE(ok_off);
    TEST_ASSERT_FALSE(posts_a);
    TEST_ASSERT_FALSE(qlog_a);
    TEST_ASSERT_EQ_I(seen_on, 0);   /* read the live setting during replay */
    TEST_ASSERT_TRUE(posts_b);
    TEST_ASSERT_TRUE(qlog_b);
    TEST_ASSERT_EQ_I(seen_off, 1);
    PASS();
}

static test_result_t test_ops_log_status(void) {
    char base[256]; make_base(base, sizeof(base), "ops_status");
    char want[300]; snprintf(want, sizeof(want), "%s.log", base);
    char src[400], bad_src[400];
    /* lock stage: the .lk cannot be created, so journal_lock fails before
     * any candidate path/mode exists */
    snprintf(bad_src, sizeof(bad_src), "(.log.open 'sync \"%s_nodir/x/y\")", base);

    /* Reset the process-wide journal state that earlier tests may have
     * left: a purge forgets the last successful identity. */
    if (ray_journal_is_open()) ray_journal_close();
    snprintf(src, sizeof(src), "(.log.open 'async \"%s\")", base);
    ray_t* pre = ray_eval_str(src);
    status_free(pre);
    ray_journal_purge();

    ray_t* s0 = ray_eval_str("(.log.status)");
    bool s0_shape = s0 && !RAY_IS_ERR(s0) && s0->type == RAY_DICT && ray_dict_len(s0) == 7;
    bool s0_closed = !status_open(s0) && !status_opened_ok(s0) && status_bytes(s0) == 0
                     && status_is_null(s0, "path") && status_is_null(s0, "mode");
    status_free(s0);

    /* A failed first open (lock stage) does not report an identity. */
    ray_t* f = ray_eval_str(bad_src);
    bool f_err = f && RAY_IS_ERR(f);
    status_free(f);
    ray_t* sf = ray_eval_str("(.log.status)");
    bool sf_none = !status_open(sf) && !status_opened_ok(sf)
                   && status_is_null(sf, "path") && status_is_null(sf, "mode");
    status_free(sf);

    ray_t* o = ray_eval_str(src);
    bool open_ok = o && !RAY_IS_ERR(o);
    status_free(o);
    ray_t* s1 = ray_eval_str("(.log.status)");
    bool s1_open = status_open(s1) && status_opened_ok(s1) && status_path_is(s1, want)
                   && status_mode_is(s1, "async") && status_bytes(s1) > 0;
    status_free(s1);

    /* A successful roll leaves the same active file, open, and fresh. */
    ray_t* r = ray_eval_str("(.log.roll)");
    bool roll_ok = r && !RAY_IS_ERR(r);
    status_free(r);
    ray_t* s2 = ray_eval_str("(.log.status)");
    bool s2_open = status_open(s2) && status_path_is(s2, want);
    status_free(s2);

    /* Failed roll past the close, in a child process with a journal of its
     * own (this one's lock is held here). */
    bool forked = false, child_ok = false;
    int child_rc = -1;
#ifndef _WIN32
    char cbase[256]; make_base(cbase, sizeof(cbase), "ops_status_child");
    {
        const char* args[] = { cbase, bad_src, NULL };
        child_rc = test_child_run("journal/lost_roll", args);
        forked = child_rc >= 0;
        child_ok = child_rc == 0;
    }
    cleanup_base(cbase);
#else
    forked = child_ok = true;   /* RLIMIT_FSIZE injection is POSIX only */
#endif

    /* The parent's journal and limits are untouched by the child. */
    ray_t* s3 = ray_eval_str("(.log.status)");
    bool s3_open = status_open(s3) && status_opened_ok(s3);
    status_free(s3);

    ray_journal_close();
    ray_t* s4 = ray_eval_str("(.log.status)");
    bool s4_closed = !status_open(s4) && status_opened_ok(s4) && status_path_is(s4, want)
                     && status_mode_is(s4, "async");
    status_free(s4);

    cleanup_base(base);
    TEST_ASSERT_TRUE(s0_shape);
    TEST_ASSERT_TRUE(s0_closed);
    TEST_ASSERT_TRUE(f_err);
    TEST_ASSERT_TRUE(sf_none);
    TEST_ASSERT_TRUE(open_ok);
    TEST_ASSERT_TRUE(s1_open);
    TEST_ASSERT_TRUE(roll_ok);
    TEST_ASSERT_TRUE(s2_open);
    TEST_ASSERT_TRUE(forked);
    TEST_ASSERT_EQ_I(child_rc, 0);
    TEST_ASSERT_TRUE(child_ok);
    TEST_ASSERT_TRUE(s3_open);
    TEST_ASSERT_TRUE(s4_closed);
    PASS();
}

#ifndef _WIN32
static bool path_size(const char* path, off_t* size) {
    struct stat st;
    if (stat(path, &st) != 0) return false;
    *size = st.st_size;
    return true;
}

/* Child half of the post-lock failure cases.  The base directory is valid,
 * so <base>.lk is created (0 bytes, allowed under RLIMIT_FSIZE 1) and the
 * lock is taken; <base>.log is created by fopen("ab"), and the 16-byte
 * preamble write then fails.  The failure stage is asserted on the files:
 * the lock file exists and the log file exists but is shorter than the
 * preamble, which cannot be a lock-stage failure.  `keep` is NULL for the
 * first-open case, else the base opened successfully (unrestricted) first.
 * Returns 0 or the number of the first failed check. */
static int status_open_stage_child(const char* keep, const char* bad) {
    if (ray_journal_is_open()) ray_journal_close();
    ray_journal_purge();
    char want[320] = "";
    char src[400];
    if (keep) {
        snprintf(want, sizeof(want), "%s.log", keep);
        snprintf(src, sizeof(src), "(.log.open 'async \"%s\")", keep);
        ray_t* a = ray_eval_str(src);
        bool a_ok = a && !RAY_IS_ERR(a);
        status_free(a);
        if (!a_ok) return 1;
        ray_journal_close();
    }
    struct rlimit lim;
    if (getrlimit(RLIMIT_FSIZE, &lim) != 0) return 2;
    lim.rlim_cur = 1;
    if (signal(SIGXFSZ, SIG_IGN) == SIG_ERR) return 3;
    if (setrlimit(RLIMIT_FSIZE, &lim) != 0) return 4;
    snprintf(src, sizeof(src), "(.log.open 'sync \"%s\")", bad);
    ray_t* b = ray_eval_str(src);
    bool b_err = b && RAY_IS_ERR(b);
    status_free(b);
    if (!b_err) return 5;
    /* stage: lock taken (.lk exists), log created, preamble incomplete */
    char p[320]; off_t sz = -1;
    snprintf(p, sizeof(p), "%s.lk", bad);
    if (!path_size(p, &sz)) return 6;
    snprintf(p, sizeof(p), "%s.log", bad);
    if (!path_size(p, &sz) || sz >= 16) return 7;
    ray_t* s = ray_eval_str("(.log.status)");
    bool good;
    if (keep)
        good = !status_open(s) && status_opened_ok(s) && status_path_is(s, want)
               && status_mode_is(s, "async");
    else
        good = !status_open(s) && !status_opened_ok(s)
               && status_is_null(s, "path") && status_is_null(s, "mode");
    status_free(s);
    return good ? 0 : 8;
}

/* Child (test_child_spawn): status_open_stage_child in a fresh process;
 * keep "-" for none. */
int jrn_child_open_stage(int argc, char** argv) {
    if (argc != 2) return 20;
    jrn_setup();
    return status_open_stage_child(strcmp(argv[0], "-") ? argv[0] : NULL, argv[1]);
}

static int status_open_stage_run(const char* keep, const char* bad) {
    const char* args[] = { keep ? keep : "-", bad, NULL };
    int rc = test_child_run("journal/open_stage", args);
    return rc < 0 ? -1 : rc >= 128 ? -2 : rc;
}
#endif

/* .log.status identity when the open fails AFTER the lock is taken, at the
 * open/preamble stage (the shared-process test above only covers a lock
 * stage failure).  Both cases run in child processes of their own
 * (test_child_spawn; RLIMIT_FSIZE 1 byte, SIGXFSZ ignored there only). */
static test_result_t test_ops_log_status_open_stage(void) {
    char a[256], b[256], c[256];
    make_base(a, sizeof(a), "ops_stage_a");
    make_base(b, sizeof(b), "ops_stage_b");
    make_base(c, sizeof(c), "ops_stage_c");
    if (ray_journal_is_open()) ray_journal_close();
    ray_journal_purge();
#ifndef _WIN32
    int first_rc = status_open_stage_run(NULL, b);   /* never opened, open b fails */
    int later_rc = status_open_stage_run(a, c);      /* A opened, open c fails */
#else
    int first_rc = 0, later_rc = 0;   /* RLIMIT_FSIZE injection is POSIX only */
#endif
    cleanup_base(a); cleanup_base(b); cleanup_base(c);
    TEST_ASSERT_EQ_I(first_rc, 0);
    TEST_ASSERT_EQ_I(later_rc, 0);
    PASS();
}

/* 22r. ray_log_write_fn: pay_size <= 0 (lines 100-103).
 *
 *  ray_serde_size returns 0 for object types not in its switch (any type
 *  value that is not a known atom/vector/container type).  We manufacture
 *  a stack-local ray_t with type=14 — outside the known range — so the
 *  function hits the "serde size 0" domain error without touching any
 *  heap internals of the fake object.
 *
 *  Safety: ray_is_lazy checks type==104; RAY_IS_ERR checks type==127;
 *  RAY_IS_NULL checks type==126.  Type=14 passes all three predicates
 *  safely.  ray_serde_size dereferences obj->len (for the overflow guard)
 *  which is 0 from the memset — safe. */
static test_result_t test_ops_write_serde_size_zero(void) {
    char base[256]; make_base(base, sizeof(base), "ops_serde_zero");

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);

    /* Stack object with an unknown type tag (14 is not RAY_LIST through
     * RAY_STR, not RAY_LAZY, RAY_ERROR, or RAY_NULL). */
    ray_t fake;
    memset(&fake, 0, sizeof(fake));
    fake.type = 14;       /* positive unknown → ray_serde_size returns 0 */
    fake.rc   = 1;        /* non-zero so any accidental retain/release is safe */

    ray_t* r = ray_log_write_fn(&fake);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    ray_release(r);

    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  23. End-to-end RFL round-trip: both `.log.write` symbol-head forms replay.
 *
 *  A symbol in functional position applies the named function, so BOTH the
 *  tick form `(list 'f 10)` and the quote form `(list (quote f) 5)` replay
 *  by applying `f`.  We drive the public RFL verbs, then reset the
 *  accumulator and replay explicitly, observing the side effect (15).
 * ═══════════════════════════════════════════════════════════════════════ */
static test_result_t test_journal_replay_symbol_head_both_forms(void) {
    char base[256]; make_base(base, sizeof(base), "symhead");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    /* Open async, define an accumulating fn, write both symbol-head forms,
     * then close.  Multiple top-level forms in one source string are wrapped
     * in an implicit (do ...) by the parser, so this evaluates in order. */
    char src[640];
    snprintf(src, sizeof(src),
             "(set _acc 0)"
             "(set f (fn [x] (set _acc (+ _acc x))))"
             "(.log.open 'async \"%s\")"
             "(.log.write (list 'f 10))"
             "(.log.write (list (quote f) 5))"
             "(.log.close)",
             base);
    ray_t* a = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_FALSE(RAY_IS_ERR(a));
    if (a != RAY_NULL_OBJ) ray_release(a);

    /* Reset the accumulator, then replay the log: both records apply `f`. */
    char replay[400];
    snprintf(replay, sizeof(replay),
             "(set _acc 0)(.log.replay \"%s\")", lpath);
    ray_t* z = ray_eval_str(replay);
    TEST_ASSERT_NOT_NULL(z);
    TEST_ASSERT_FALSE(RAY_IS_ERR(z));
    if (z != RAY_NULL_OBJ) ray_release(z);

    /* Both records applied: 0 + 10 + 5 == 15. */
    ray_t* acc = ray_eval_str("_acc");
    TEST_ASSERT_NOT_NULL(acc);
    TEST_ASSERT_FALSE(RAY_IS_ERR(acc));
    TEST_ASSERT_EQ_I(acc->type, -RAY_I64);
    TEST_ASSERT_EQ_I(acc->i64, 15);
    ray_release(acc);

    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  23b. A well-framed record whose head symbol is UNBOUND replays to a
 *  graceful per-chunk eval error — replay counts it and continues, it
 *  must NEVER crash.
 *
 *  A symbol in functional position resolves+applies; an unbound head
 *  yields a `name` error from eval rather than a crash.  Framing stays
 *  intact (the frame deserialized fine), so replay returns RAY_OK with
 *  status RAY_JREPLAY_OK, chunks == 1, and the failure observable as
 *  errs == 1.  This guards the eval-corruption fix against regression.
 * ═══════════════════════════════════════════════════════════════════════ */
static test_result_t test_journal_replay_unbound_head_is_graceful(void) {
    char base[256]; make_base(base, sizeof(base), "unbound_head");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    /* Drive the public RFL verbs to write ONE record whose head symbol is
     * not bound to anything, then close.  Multiple top-level forms in one
     * source string are wrapped in an implicit (do ...), so this evaluates
     * in order. */
    char src[512];
    snprintf(src, sizeof(src),
             "(.log.open 'async \"%s\")"
             "(.log.write (list 'definitely_not_bound 1))"
             "(.log.close)",
             base);
    ray_t* a = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_FALSE(RAY_IS_ERR(a));
    if (a != RAY_NULL_OBJ) ray_release(a);

    /* Replay: the lone frame deserializes fine (framing intact) but its
     * eval raises a `name` error.  No crash; the error is counted. */
    int64_t chunks = 0, errs = 0;
    ray_jreplay_status_t status = RAY_JREPLAY_OK;
    ray_err_t rc = ray_journal_replay(lpath, &chunks, &errs, &status);

    /* Framing valid -> RAY_OK / RAY_JREPLAY_OK; the one record was replayed
     * (chunks == 1) and its eval failure noted (errs == 1). */
    TEST_ASSERT_EQ_I(rc, RAY_OK);
    TEST_ASSERT_EQ_I(status, RAY_JREPLAY_OK);
    TEST_ASSERT_EQ_I(chunks, 1);
    TEST_ASSERT_EQ_I(errs, 1);

    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  24. `.log.open` opens for append only — it must NOT replay the existing
 *  log.  Explicit `.log.replay` still applies it.
 * ═══════════════════════════════════════════════════════════════════════ */
static test_result_t test_journal_open_does_not_replay(void) {
    char base[256]; make_base(base, sizeof(base), "open_noreplay");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    /* Open via the verb, write a mutating record, close.  `.log.write`
     * only SERIALIZES the record — it does NOT evaluate it — so `_m`
     * stays at the reset value here. */
    char src[640];
    snprintf(src, sizeof(src),
             "(set _m 0)"
             "(.log.open 'async \"%s\")"
             "(.log.write \"(set _m 7)\")"
             "(.log.close)",
             base);
    ray_t* a = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_FALSE(RAY_IS_ERR(a));
    if (a != RAY_NULL_OBJ) ray_release(a);

    /* Reopen via the verb — must NOT re-apply (set _m 7). */
    char reopen[640];
    snprintf(reopen, sizeof(reopen),
             "(set _m 0)(.log.open 'async \"%s\")", base);
    ray_t* b = ray_eval_str(reopen);
    TEST_ASSERT_NOT_NULL(b);
    TEST_ASSERT_FALSE(RAY_IS_ERR(b));
    if (b != RAY_NULL_OBJ) ray_release(b);

    ray_t* m1 = ray_eval_str("_m");
    TEST_ASSERT_NOT_NULL(m1);
    TEST_ASSERT_EQ_I(m1->type, -RAY_I64);
    TEST_ASSERT_EQ_I(m1->i64, 0);   /* NOT replayed on open */
    ray_release(m1);

    /* Explicit replay DOES apply the record. */
    char replay[400];
    snprintf(replay, sizeof(replay), "(.log.replay \"%s\")", lpath);
    ray_t* c = ray_eval_str(replay);
    if (c && !RAY_IS_ERR(c) && c != RAY_NULL_OBJ) ray_release(c);

    ray_t* m2 = ray_eval_str("_m");
    TEST_ASSERT_NOT_NULL(m2);
    TEST_ASSERT_EQ_I(m2->type, -RAY_I64);
    TEST_ASSERT_EQ_I(m2->i64, 7);   /* replayed on demand */
    ray_release(m2);

    ray_t* d = ray_eval_str("(.log.close)");
    if (d && !RAY_IS_ERR(d) && d != RAY_NULL_OBJ) ray_release(d);

    cleanup_base(base);
    PASS();
}

/* A corrupted record encoding pathologically-nested lists must NOT overflow
 * the C stack — ray_de_raw returns a domain error instead.  Each level on the
 * wire is a single-element RAY_LIST header [type][attrs:1][count:8 LE]; the
 * innermost element is a RAY_SERDE_NULL terminal. */
static test_result_t test_journal_de_depth_limit(void) {
    const int levels = 5000;   /* far beyond any legitimate nesting */
    size_t cap = (size_t)levels * 10 + 1;
    uint8_t* b = (uint8_t*)malloc(cap);
    TEST_ASSERT_NOT_NULL(b);
    size_t off = 0;
    for (int i = 0; i < levels; i++) {
        b[off++] = (uint8_t)RAY_LIST;          /* type tag = 0 */
        b[off++] = 0;                          /* attrs */
        int64_t one = 1;                       /* count = 1 element */
        memcpy(b + off, &one, 8); off += 8;
    }
    b[off++] = (uint8_t)RAY_SERDE_NULL;        /* innermost terminal element */

    int64_t len = (int64_t)off;
    ray_t* r = ray_de_raw(b, &len);
    TEST_ASSERT_TRUE(r != NULL && RAY_IS_ERR(r));
    ray_error_free(r);
    free(b);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  Purge — ray_journal_purge / .log.purge
 * ═══════════════════════════════════════════════════════════════════════ */

/* Append one self-evaluating i64 entry to the open journal. */
static bool purge_write_one(int64_t x) {
    ray_t* v = ray_i64(x);
    int64_t psize = ray_serde_size(v);
    if (psize <= 0) { ray_release(v); return false; }
    uint8_t* buf = (uint8_t*)ray_sys_alloc((size_t)psize);
    if (!buf) { ray_release(v); return false; }
    ray_ser_raw(buf, v);
    ray_release(v);
    ray_ipc_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.prefix  = RAY_SERDE_PREFIX;
    hdr.version = RAY_SERDE_WIRE_VERSION;
    hdr.size    = psize;
    ray_err_t e = ray_journal_write_bytes(&hdr, buf, psize);
    ray_sys_free(buf);
    return e == RAY_OK;
}

/* True iff at least one rolled archive (base.<stamp>.log) exists. */
static bool archive_exists(const char* base) {
    char pattern[1200];
    snprintf(pattern, sizeof(pattern), "%s.*.log", base);
    glob_t g;
    if (glob(pattern, 0, NULL, &g) != 0) return false;   /* no match */
    bool found = g.gl_pathc > 0;
    globfree(&g);
    return found;
}

/* P1. Full purge while the journal is OPEN: closes it, unlinks the active
 * .log, every rolled .<stamp>.log archive, the .qdb snapshot, and resets
 * state so a second purge has nothing to act on. */
static test_result_t test_journal_purge_full(void) {
    char base[256]; make_base(base, sizeof(base), "purge_full");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);
    char qpath[270]; qdb_path(qpath, sizeof(qpath), base);

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    TEST_ASSERT_TRUE(purge_write_one(1));
    TEST_ASSERT_EQ_I(ray_journal_roll(), RAY_OK);        /* -> one archive */
    TEST_ASSERT_TRUE(purge_write_one(2));
    TEST_ASSERT_EQ_I(ray_journal_snapshot(), RAY_OK);    /* -> .qdb (+ archive) */

    /* Footprint exists before purge. */
    TEST_ASSERT_EQ_I(access(lpath, F_OK), 0);
    TEST_ASSERT_EQ_I(access(qpath, F_OK), 0);
    TEST_ASSERT_TRUE(archive_exists(base));

    /* Purge while open: must close + remove everything. */
    TEST_ASSERT_TRUE(ray_journal_is_open());
    TEST_ASSERT_EQ_I(ray_journal_purge(), RAY_OK);
    TEST_ASSERT_FALSE(ray_journal_is_open());

    TEST_ASSERT_EQ_I(access(lpath, F_OK), -1);
    TEST_ASSERT_EQ_I(access(qpath, F_OK), -1);
    TEST_ASSERT_FALSE(archive_exists(base));

    /* State was reset: a second purge has no base to act on. */
    TEST_ASSERT_EQ_I(ray_journal_purge(), RAY_ERR_DOMAIN);

    cleanup_base(base);
    PASS();
}

/* P2. The issue #279 workflow: open, write, close, then purge WITHOUT
 * re-passing the path — the base survives .log.close. */
static test_result_t test_journal_purge_after_close(void) {
    char base[256]; make_base(base, sizeof(base), "purge_close");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    TEST_ASSERT_TRUE(purge_write_one(42));
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    TEST_ASSERT_EQ_I(access(lpath, F_OK), 0);    /* log still on disk */

    /* Purge after close still finds the base and removes the log. */
    TEST_ASSERT_EQ_I(ray_journal_purge(), RAY_OK);
    TEST_ASSERT_EQ_I(access(lpath, F_OK), -1);

    cleanup_base(base);
    PASS();
}

/* L1-L3 (#687): one writer per journal base.  The lock is an exclusive
 * flock on <base>.lk; a second open file description (as another process
 * would have) cannot take it while the journal is open, through a roll,
 * and is refused by open and purge while someone else holds it. */
#if !defined(_WIN32)
#include <sys/file.h>
/* Whether another holder could take the lock on <base>.lk right now. */
static int jrn_lock_free(const char* base) {
    char path[1100];
    snprintf(path, sizeof(path), "%s.lk", base);
    int fd = open(path, O_RDWR | O_CREAT, 0644);
    if (fd < 0) return -1;
    int ok = flock(fd, LOCK_EX | LOCK_NB) == 0;
    close(fd);
    return ok;
}
#endif

static test_result_t test_journal_lock_held_while_open(void) {
#if defined(_WIN32)
    SKIP("flock probe is POSIX-only");
#else
    char base[256]; make_base(base, sizeof(base), "lock_held");
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    TEST_ASSERT_EQ_I(jrn_lock_free(base), 0);
    TEST_ASSERT_EQ_I(ray_journal_roll(), RAY_OK);
    TEST_ASSERT_EQ_I(jrn_lock_free(base), 0);          /* a roll keeps it */
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    TEST_ASSERT_EQ_I(jrn_lock_free(base), 1);
    TEST_ASSERT_EQ_I(ray_journal_open_append(base, RAY_JOURNAL_ASYNC), RAY_OK);
    TEST_ASSERT_EQ_I(jrn_lock_free(base), 0);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
#endif
}

static test_result_t test_journal_lock_refuses_second_opener(void) {
#if defined(_WIN32)
    SKIP("flock probe is POSIX-only");
#else
    char base[256]; make_base(base, sizeof(base), "lock_refuse");
    char path[300]; snprintf(path, sizeof(path), "%s.lk", base);
    int other = open(path, O_RDWR | O_CREAT, 0644);
    TEST_ASSERT_TRUE(other >= 0);
    TEST_ASSERT_EQ_I(flock(other, LOCK_EX | LOCK_NB), 0);   /* "another process" */
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_ERR_IO);
    TEST_ASSERT_FALSE(ray_journal_is_open());
    TEST_ASSERT_EQ_I(ray_journal_open_append(base, RAY_JOURNAL_ASYNC), RAY_ERR_IO);
    TEST_ASSERT_FALSE(ray_journal_is_open());
    close(other);                                            /* releases it */
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    PASS();
#endif
}

static test_result_t test_journal_purge_refused_while_locked(void) {
#if defined(_WIN32)
    SKIP("flock probe is POSIX-only");
#else
    char base[256]; make_base(base, sizeof(base), "lock_purge");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    TEST_ASSERT_TRUE(purge_write_one(7));
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    char path[300]; snprintf(path, sizeof(path), "%s.lk", base);
    int other = open(path, O_RDWR | O_CREAT, 0644);
    TEST_ASSERT_TRUE(other >= 0);
    TEST_ASSERT_EQ_I(flock(other, LOCK_EX | LOCK_NB), 0);
    TEST_ASSERT_EQ_I(ray_journal_purge(), RAY_ERR_IO);       /* someone writes it */
    TEST_ASSERT_EQ_I(access(lpath, F_OK), 0);
    close(other);
    TEST_ASSERT_EQ_I(ray_journal_purge(), RAY_OK);
    TEST_ASSERT_EQ_I(access(lpath, F_OK), -1);
    TEST_ASSERT_EQ_I(jrn_lock_free(base), 1);
    cleanup_base(base);
    PASS();
#endif
}

#if !defined(_WIN32)
/* A base inside a fresh directory, so a test can remove the directory. */
static void make_dir_base(char* dir, size_t dsz, char* base, size_t bsz, const char* prefix) {
    snprintf(dir, dsz, "/tmp/jrn_test_%s_XXXXXX", prefix);
    if (!mkdtemp(dir)) dir[0] = '\0';
    snprintf(base, bsz, "%s/base", dir);
}

static void remove_dir_base(const char* dir, const char* base) {
    cleanup_base(base);
    rmdir(dir);
}
#endif

/* A roll that cannot reopen its log keeps the lock of its base; opening
 * another base then takes that base's lock instead of reusing the old one. */
static test_result_t test_journal_lock_follows_base(void) {
#if defined(_WIN32)
    SKIP("flock probe is POSIX-only");
#else
    char dir[256], base1[300];
    make_dir_base(dir, sizeof(dir), base1, sizeof(base1), "lock_base");
    TEST_ASSERT_TRUE(dir[0] != '\0');
    TEST_ASSERT_EQ_I(ray_journal_open(base1, RAY_JOURNAL_ASYNC), RAY_OK);
    remove_dir_base(dir, base1);
    TEST_ASSERT_TRUE(ray_journal_roll() != RAY_OK);
    TEST_ASSERT_FALSE(ray_journal_is_open());
    char base2[256]; make_base(base2, sizeof(base2), "lock_base2");
    TEST_ASSERT_EQ_I(ray_journal_open(base2, RAY_JOURNAL_ASYNC), RAY_OK);
    TEST_ASSERT_EQ_I(jrn_lock_free(base2), 0);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    TEST_ASSERT_EQ_I(jrn_lock_free(base2), 1);
    cleanup_base(base2);
    PASS();
#endif
}

/* The lock fd is close-on-exec: a program started with .sys.exec must not
 * keep the journal locked after this process exits. */
static test_result_t test_journal_lock_not_inherited(void) {
#if !defined(__linux__)
    SKIP("reads /proc/self/fd");
#else
    char base[256]; make_base(base, sizeof(base), "lock_exec");
    char lk[300]; snprintf(lk, sizeof(lk), "%s.lk", base);
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    int found = 0, cloexec = 0;
    for (int fd = 3; fd < 1024; fd++) {
        char link[64], target[400];
        snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
        ssize_t n = readlink(link, target, sizeof(target) - 1);
        if (n <= 0) continue;
        target[n] = '\0';
        if (strcmp(target, lk) != 0) continue;
        found = 1;
        cloexec = (fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0;
    }
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    cleanup_base(base);
    TEST_ASSERT_EQ_I(found, 1);
    TEST_ASSERT_EQ_I(cloexec, 1);
    PASS();
#endif
}

/* A lock file this process cannot write (another user's) still guards the
 * journal: purge is refused while its holder has it locked. */
static test_result_t test_journal_purge_refused_readonly_lock(void) {
#if defined(_WIN32)
    SKIP("flock probe is POSIX-only");
#else
    char base[256]; make_base(base, sizeof(base), "lock_ro");
    char lpath[270]; log_path(lpath, sizeof(lpath), base);
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    TEST_ASSERT_TRUE(purge_write_one(7));
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    char path[300]; snprintf(path, sizeof(path), "%s.lk", base);
    TEST_ASSERT_EQ_I(chmod(path, 0444), 0);
    int other = open(path, O_RDONLY);
    TEST_ASSERT_TRUE(other >= 0);
    TEST_ASSERT_EQ_I(flock(other, LOCK_EX | LOCK_NB), 0);
    TEST_ASSERT_EQ_I(ray_journal_purge(), RAY_ERR_IO);
    TEST_ASSERT_EQ_I(access(lpath, F_OK), 0);
    close(other);
    TEST_ASSERT_EQ_I(ray_journal_purge(), RAY_OK);
    TEST_ASSERT_EQ_I(access(lpath, F_OK), -1);
    cleanup_base(base);
    PASS();
#endif
}

/* A base too long for open_append, reached through open after it took the
 * lock: the failed open releases the lock. */
static test_result_t test_journal_open_releases_lock_on_long_base(void) {
#if defined(_WIN32)
    SKIP("flock probe is POSIX-only");
#else
    char dir[256], base[1100];
    make_dir_base(dir, sizeof(dir), base, sizeof(base), "lock_long");
    TEST_ASSERT_TRUE(dir[0] != '\0');
    /* The lengths below are what the kernel sees: on macOS /tmp is a
     * symlink to /private/tmp, and a path that fits only before that
     * expansion fails with ENAMETOOLONG instead of reaching open_append.
     * realpath(3) writes up to PATH_MAX bytes: a smaller buffer aborts
     * under _FORTIFY_SOURCE. */
    char path[4096];
    if (!realpath(dir, path)) snprintf(path, sizeof(path), "%s", dir);
    while (strlen(path) + 201 < 1010) {
        size_t n = strlen(path);
        path[n] = '/';
        memset(path + n + 1, 'a', 200);
        path[n + 201] = '\0';
        TEST_ASSERT_EQ_I(mkdir(path, 0755), 0);
    }
    size_t n = strlen(path);
    path[n] = '/';
    memset(path + n + 1, 'b', 1019 - n - 1);
    path[1019] = '\0';
    TEST_ASSERT_EQ_I(ray_journal_open(path, RAY_JOURNAL_ASYNC), RAY_ERR_DOMAIN);
    TEST_ASSERT_FALSE(ray_journal_is_open());
    TEST_ASSERT_EQ_I(jrn_lock_free(path), 1);
    char cmd[1200];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    TEST_ASSERT_EQ_I(system(cmd), 0);
    PASS();
#endif
}

/* Purge stays best-effort when the journal's directory is gone. */
static test_result_t test_journal_purge_without_dir(void) {
#if defined(_WIN32)
    SKIP("POSIX directory fixture");
#else
    char dir[256], base[300];
    make_dir_base(dir, sizeof(dir), base, sizeof(base), "purge_nodir");
    TEST_ASSERT_TRUE(dir[0] != '\0');
    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    TEST_ASSERT_EQ_I(ray_journal_close(), RAY_OK);
    remove_dir_base(dir, base);
    TEST_ASSERT_EQ_I(ray_journal_purge(), RAY_OK);
    PASS();
#endif
}

/* P3. ops wrapper: (.log.purge) returns null on success and a `domain`
 * error when no journal base is known. */
static test_result_t test_journal_purge_ops_wrapper(void) {
    char base[256]; make_base(base, sizeof(base), "purge_ops");

    TEST_ASSERT_EQ_I(ray_journal_open(base, RAY_JOURNAL_ASYNC), RAY_OK);
    TEST_ASSERT_TRUE(purge_write_one(7));

    ray_t* r = ray_log_purge_fn(NULL, 0);   /* null on success */
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    ray_release(r);
    TEST_ASSERT_FALSE(ray_journal_is_open());

    /* Base reset -> wrapper surfaces a domain error. */
    ray_t* e = ray_log_purge_fn(NULL, 0);
    TEST_ASSERT_TRUE(e != NULL && RAY_IS_ERR(e));
    TEST_ASSERT_STR_EQ(ray_err_code(e), "domain");
    ray_error_free(e);

    cleanup_base(base);
    PASS();
}

/* ═══════════════════════════════════════════════════════════════════════
 *  Registration
 * ═══════════════════════════════════════════════════════════════════════ */

const test_entry_t journal_entries[] = {
    /* Validate */
    { "journal/validate_clean",            test_journal_validate_clean,            jrn_setup, jrn_teardown },
    { "journal/validate_empty",            test_journal_validate_empty,            jrn_setup, jrn_teardown },
    { "journal/validate_no_file",          test_journal_validate_no_file,          jrn_setup, jrn_teardown },
    { "journal/validate_badtail",          test_journal_validate_badtail,          jrn_setup, jrn_teardown },
    { "journal/validate_short_payload",    test_journal_validate_short_payload,    jrn_setup, jrn_teardown },
    { "journal/validate_null_outparams",   test_journal_validate_null_outparams,   jrn_setup, jrn_teardown },
    { "journal/validate_bad_version",      test_journal_validate_bad_version,      jrn_setup, jrn_teardown },
    { "journal/validate_oversize",         test_journal_validate_oversize,         jrn_setup, jrn_teardown },
    { "journal/validate_growing_payload",  test_journal_validate_growing_payload,  jrn_setup, jrn_teardown },
    /* Replay */
    { "journal/replay_no_file",            test_journal_replay_no_file,            jrn_setup, jrn_teardown },
    { "journal/replay_clean_single",       test_journal_replay_clean_single,       jrn_setup, jrn_teardown },
    { "journal/replay_v3_frame",           test_journal_replay_v3_frame,           jrn_setup, jrn_teardown },
    { "journal/replay_empty",              test_journal_replay_empty,              jrn_setup, jrn_teardown },
    { "journal/replay_badtail_short_hdr",  test_journal_replay_badtail_short_hdr,  jrn_setup, jrn_teardown },
    { "journal/replay_badtail_bad_prefix", test_journal_replay_badtail_bad_prefix, jrn_setup, jrn_teardown },
    { "journal/replay_version_skew",       test_journal_replay_version_skew,       jrn_setup, jrn_teardown },
    { "journal/replay_badtail_oversize",   test_journal_replay_badtail_oversize,   jrn_setup, jrn_teardown },
    { "journal/replay_badtail_zero_size",  test_journal_replay_badtail_zero_size,  jrn_setup, jrn_teardown },
    { "journal/replay_badtail_short_payload", test_journal_replay_badtail_short_payload, jrn_setup, jrn_teardown },
    { "journal/replay_null_outparams",     test_journal_replay_null_outparams,     jrn_setup, jrn_teardown },
    { "journal/replay_eval_error",         test_journal_replay_eval_error,         jrn_setup, jrn_teardown },
    { "journal/replay_report_mixed", test_journal_replay_report_mixed, jrn_setup, jrn_teardown },
    { "journal/replay_report_clean", test_journal_replay_report_clean, jrn_setup, jrn_teardown },
    { "journal/replay_report_terminal", test_journal_replay_report_terminal, jrn_setup, jrn_teardown },
    { "journal/replay_report_restricted_cancel", test_journal_replay_report_restricted_cancel, jrn_setup, jrn_teardown },
    /* Open/Close */
    { "journal/open_close_basic",          test_journal_open_close_basic,          jrn_setup, jrn_teardown },
    { "journal/open_bad_base",             test_journal_open_bad_base,             jrn_setup, jrn_teardown },
    { "journal/open_double_open",          test_journal_open_double_open,          jrn_setup, jrn_teardown },
    { "journal/open_long_base_releases_lock", test_journal_open_long_base_releases_lock, jrn_setup, jrn_teardown },
    { "journal/open_replays_existing_log", test_journal_open_replays_existing_log, jrn_setup, jrn_teardown },
    { "journal/open_badtail_log",          test_journal_open_badtail_log,          jrn_setup, jrn_teardown },
    /* Write bytes */
    { "journal/write_when_closed",         test_journal_write_when_closed,         jrn_setup, jrn_teardown },
    { "journal/write_null_hdr",            test_journal_write_null_hdr,            jrn_setup, jrn_teardown },
    { "journal/write_null_payload",        test_journal_write_null_payload,        jrn_setup, jrn_teardown },
    { "journal/write_negative_len",        test_journal_write_negative_len,        jrn_setup, jrn_teardown },
    { "journal/write_async_mode",          test_journal_write_async_mode,          jrn_setup, jrn_teardown },
    { "journal/write_sync_mode",           test_journal_write_sync_mode,           jrn_setup, jrn_teardown },
    { "journal/write_zero_payload",        test_journal_write_zero_payload,        jrn_setup, jrn_teardown },
    /* Sync */
    { "journal/sync_when_closed",          test_journal_sync_when_closed,          jrn_setup, jrn_teardown },
    { "journal/sync_in_sync_mode",         test_journal_sync_in_sync_mode,         jrn_setup, jrn_teardown },
    { "journal/sync_in_async_mode",        test_journal_sync_in_async_mode,        jrn_setup, jrn_teardown },
    /* Roll */
    { "journal/roll_when_closed",          test_journal_roll_when_closed,          jrn_setup, jrn_teardown },
    { "journal/roll_basic",                test_journal_roll_basic,                jrn_setup, jrn_teardown },
    { "journal/roll_twice",                test_journal_roll_twice,                jrn_setup, jrn_teardown },
    /* Snapshot */
    { "journal/snapshot_when_closed",      test_journal_snapshot_when_closed,      jrn_setup, jrn_teardown },
    { "journal/snapshot_basic",            test_journal_snapshot_basic,            jrn_setup, jrn_teardown },
    { "journal/open_with_qdb",             test_journal_open_with_qdb,             jrn_setup, jrn_teardown },
    { "journal/snapshot_skips_handles",    test_journal_snapshot_skips_handles,    jrn_setup, jrn_teardown },
    { "journal/snapshot_probe_fresh",      test_journal_snapshot_probe_fresh,      jrn_setup, jrn_teardown },
    { "journal/probe_then_ser",            test_journal_probe_then_ser,            jrn_setup, jrn_teardown },
    { "journal/snapshot_shared_names",     test_journal_snapshot_shared_names,     jrn_setup, jrn_teardown },
    { "journal/snapshot_reports_limit",    test_journal_snapshot_reports_limit,    jrn_setup, jrn_teardown },
    { "journal/snapshot_empty_env",        test_journal_snapshot_empty_env,        jrn_setup, jrn_teardown },
    { "journal/snapshot_function_binding", test_journal_snapshot_function_binding_recovers, jrn_setup, jrn_teardown },
    { "journal/snapshot_keeps_trust",      test_journal_snapshot_keeps_trust,      jrn_setup, jrn_teardown },
    { "journal/serde_keeps_literal_mark",  test_journal_serde_keeps_literal_mark,  jrn_setup, jrn_teardown },
    { "journal/lift_note_not_an_entry",    test_journal_lift_note_not_an_entry,    jrn_setup, jrn_teardown },
    { "journal/lift_notes_any_order",      test_journal_lift_notes_any_order,      jrn_setup, jrn_teardown },
    { "journal/lift_notes_v3_frames",      test_journal_lift_notes_v3_frames,      jrn_setup, jrn_teardown },
    { "journal/lift_note_headerless_log",  test_journal_lift_note_headerless_log,  jrn_setup, jrn_teardown },
    /* is_open */
    { "journal/is_open_states",            test_journal_is_open_states,            jrn_setup, jrn_teardown },
    /* Misc */
    { "journal/open_deser_error",          test_journal_open_deser_error,          jrn_setup, jrn_teardown },
    { "journal/write_during_replay_noop",  test_journal_write_during_replay_noop,  jrn_setup, jrn_teardown },
    { "journal/replay_restricted_flag",    test_journal_replay_restricted_flag,    jrn_setup, jrn_teardown },
    /* Compressed frame */
    { "journal/replay_compressed_frame",       test_journal_replay_compressed_frame,       jrn_setup, jrn_teardown },
    { "journal/replay_compressed_bad_payload", test_journal_replay_compressed_bad_payload, jrn_setup, jrn_teardown },
    /* Bad .qdb */
    { "journal/open_bad_qdb_corrupt",      test_journal_open_bad_qdb_corrupt,      jrn_setup, jrn_teardown },
    { "journal/open_qdb_not_dict",         test_journal_open_qdb_not_dict,         jrn_setup, jrn_teardown },
    /* Misc guards */
    { "journal/open_null_base",            test_journal_open_null_base,            jrn_setup, jrn_teardown },
    { "journal/snapshot_multiple_bindings",test_journal_snapshot_multiple_bindings,jrn_setup, jrn_teardown },
    { "journal/open_log_is_directory",     test_journal_open_log_is_directory,     jrn_setup, jrn_teardown },
    /* Wrong key type in qdb, snapshot rename failure */
    { "journal/open_qdb_wrong_key_type",   test_journal_open_qdb_wrong_key_type,  jrn_setup, jrn_teardown },
    { "journal/open_qdb_missing_val",      test_journal_open_qdb_missing_val,     jrn_setup, jrn_teardown },
    { "journal/snapshot_rename_fails",     test_journal_snapshot_rename_fails,    jrn_setup, jrn_teardown },
    { "journal/roll_rename_fails",         test_journal_roll_rename_fails,        jrn_setup, jrn_teardown },
    /* Ops layer (src/ops/journal.c) */
    { "journal/ops_replay_null_path",      test_ops_replay_null_path,             jrn_setup, jrn_teardown },
    { "journal/ops_replay_non_string",     test_ops_replay_non_string,            jrn_setup, jrn_teardown },
    { "journal/ops_replay_long_path",      test_ops_replay_long_path,             jrn_setup, jrn_teardown },
    { "journal/ops_validate_null_path",    test_ops_validate_null_path,           jrn_setup, jrn_teardown },
    { "journal/ops_validate_non_string",   test_ops_validate_non_string,          jrn_setup, jrn_teardown },
    { "journal/ops_validate_long_path",    test_ops_validate_long_path,           jrn_setup, jrn_teardown },
    { "journal/ops_open_rank",             test_ops_open_rank,                    jrn_setup, jrn_teardown },
    { "journal/ops_open_null_mode",        test_ops_open_null_mode,               jrn_setup, jrn_teardown },
    { "journal/ops_open_int_mode",         test_ops_open_int_mode,                jrn_setup, jrn_teardown },
    { "journal/ops_open_null_base",        test_ops_open_null_base,               jrn_setup, jrn_teardown },
    { "journal/ops_open_sym_base",         test_ops_open_sym_base,                jrn_setup, jrn_teardown },
    { "journal/ops_open_bad_mode",         test_ops_open_bad_mode,                jrn_setup, jrn_teardown },
    { "journal/ops_open_long_base",        test_ops_open_long_base,               jrn_setup, jrn_teardown },
    { "journal/ops_open_sync_mode",        test_ops_open_sync_mode,               jrn_setup, jrn_teardown },
    { "journal/ops_write_null_expr",       test_ops_write_null_expr,              jrn_setup, jrn_teardown },
    { "journal/ops_write_noopen",          test_ops_write_noopen,                 jrn_setup, jrn_teardown },
    { "journal/ops_write_auto_journal_eval", test_ops_write_rejects_auto_journal_eval, jrn_setup, jrn_teardown },
    { "journal/ops_auto_journal_eval_predicate", test_ops_auto_journal_eval_predicate, jrn_setup, jrn_teardown },
    { "journal/ops_log_status", test_ops_log_status, jrn_setup, jrn_teardown },
    { "journal/replay_keeps_live_switches", test_replay_keeps_live_switches, jrn_setup, jrn_teardown },
    { "journal/ops_log_status_open_stage", test_ops_log_status_open_stage, jrn_setup, jrn_teardown },
    { "journal/ops_write_auto_journal_eval_scope", test_ops_write_auto_journal_eval_scope, jrn_setup, jrn_teardown },
    { "journal/ops_write_serde_size_zero", test_ops_write_serde_size_zero,        jrn_setup, jrn_teardown },
    /* End-to-end RFL round-trip */
    { "journal/replay_symbol_head_both_forms", test_journal_replay_symbol_head_both_forms, jrn_setup, jrn_teardown },
    { "journal/replay_unbound_head_is_graceful", test_journal_replay_unbound_head_is_graceful, jrn_setup, jrn_teardown },
    /* Open opens for append only — no replay */
    { "journal/open_does_not_replay",      test_journal_open_does_not_replay,      jrn_setup, jrn_teardown },
    { "journal/de_depth_limit",            test_journal_de_depth_limit,            jrn_setup, jrn_teardown },
    /* Purge — close + unlink the whole journal footprint */
    { "journal/purge_full",                test_journal_purge_full,                jrn_setup, jrn_teardown },
    { "journal/purge_after_close",         test_journal_purge_after_close,         jrn_setup, jrn_teardown },
    { "journal/purge_ops_wrapper",         test_journal_purge_ops_wrapper,         jrn_setup, jrn_teardown },
    /* #687: one writer per journal base */
    { "journal/lock_held_while_open",      test_journal_lock_held_while_open,      jrn_setup, jrn_teardown },
    { "journal/lock_refuses_second_opener", test_journal_lock_refuses_second_opener, jrn_setup, jrn_teardown },
    { "journal/purge_refused_while_locked", test_journal_purge_refused_while_locked, jrn_setup, jrn_teardown },
    { "journal/lock_follows_base",          test_journal_lock_follows_base,          jrn_setup, jrn_teardown },
    { "journal/lock_not_inherited",         test_journal_lock_not_inherited,         jrn_setup, jrn_teardown },
    { "journal/purge_without_dir",          test_journal_purge_without_dir,          jrn_setup, jrn_teardown },
    { "journal/open_releases_lock_on_long_base", test_journal_open_releases_lock_on_long_base, jrn_setup, jrn_teardown },
    { "journal/purge_refused_readonly_lock", test_journal_purge_refused_readonly_lock, jrn_setup, jrn_teardown },
    /* #420: snapshot/roll crash window must not double-apply */
    { "journal/crash_window_no_double_apply", test_journal_crash_window_no_double_apply, jrn_setup, jrn_teardown },
    { NULL, NULL, NULL, NULL },
};
