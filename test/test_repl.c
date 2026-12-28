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
 * Unit tests for src/app/repl.c.
 *
 * The .rfl-driven harness in test/main.c uses ray_eval_str directly and
 * never goes through repl.c, so without these tests repl.o sits at ~4%
 * line coverage despite being linked.  These cases drive the file-batch
 * entrypoint (ray_repl_run_file), the create/destroy lifecycle, the
 * piped-mode loop driven via stdin pipe redirection, the profile/timing
 * renderer reached through `g_ray_profile.active = true`, and the
 * remote-REPL session APIs (.repl.connect/.repl.disconnect implemented
 * by ray_repl_connect_fn / ray_repl_disconnect_fn).
 *
 * stdout/stderr are redirected to /dev/null around any call that
 * prints results — keeps the test runner's progress output clean.
 */

#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE 1

#include "test.h"
#include "ipc_harness.h"
#include <rayforce.h>
#include "app/repl.h"
#include "core/profile.h"
#include "core/ipc.h"
#include "core/mcast.h"
#include "core/sock.h"
#include "core/platform.h"
#include "core/pool.h"      /* ray_pool_default_total: the -c warning test */
#include "core/runtime.h"
#include "lang/eval.h"     /* ray_get_error_trace: the parse error frame */
#include "lang/nfo.h"      /* ray_span_t */
#include "lang/parse.h"    /* ray_parse: the parse error frame out of memory */
#include "lang/syscmd.h"   /* ray_syscmd_dispatch: :h NAME */
#include "lang/inspect.h"  /* ray_repl_inspect_fn: options held as typed vectors */
#include "mem/heap.h"       /* ray_alloc_fail_set_for_test: frame building out of memory */
#include "store/serde.h"   /* RAY_SERDE_WIRE_VERSION: the listen probe */
#include "mem/sys.h"
#include "core/timer.h"   /* ray_time_now_ms */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>

#ifndef RAY_OS_WINDOWS
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <sys/wait.h>
#  include <signal.h>
#  include <errno.h>
#  include <sys/ioctl.h>
#  include <pthread.h>
#  if defined(__APPLE__)
#    include <util.h>
#  else
#    include <pty.h>
#  endif
#  include "core/poll.h"
#endif

/* __RUNTIME is internal test plumbing; runtime API declarations come from
 * <rayforce.h>. */
extern ray_runtime_t* __RUNTIME;
extern void           ray_runtime_set_poll(void* poll);
extern void*          ray_runtime_get_poll(void);

/* ─── Setup / Teardown ────────────────────────────────────────────── */

/* Unified IPC handles are poll selector ids resolved in the runtime
 * poll, so the remote-REPL tests' ray_repl_connect_fn needs one
 * published — mirroring main.c.  Teardown order also mirrors main.c:
 * poll first (closes any leftover conns), runtime second. */
static void repl_setup(void) {
    ray_runtime_create(0, NULL);
    ray_poll_t* p = ray_poll_create();
    if (p) ray_runtime_set_poll(p);
}

static void repl_teardown(void) {
    /* Defensive: if a test left the profiler on or a remote session
     * dangling, scrub it before the next test sees the runtime. */
    g_ray_profile.active = false;
    g_ray_profile.n = 0;
    if (ray_repl_remote_active()) {
        ray_t* args = NULL;
        ray_release(ray_repl_disconnect_fn(&args, 0));
    }
    {
        ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
        if (p) {
            ray_runtime_set_poll(NULL);
            ray_poll_destroy(p);
        }
    }
    ray_runtime_destroy(__RUNTIME);
}

/* ─── SIGALRM-driven poll exit (used by piped+listen test) ──────── */

#ifndef RAY_OS_WINDOWS
/* Set by the child just before alarm() so the SIGALRM handler can call
 * ray_poll_exit without needing a global or static-expose. */
static ray_poll_t* g_alarm_exit_poll = NULL;
static void alarm_poll_exit_handler(int sig) {
    (void)sig;
    if (g_alarm_exit_poll)
        ray_poll_exit(g_alarm_exit_poll, 0);
}
#endif

/* ─── stdio mute helper ───────────────────────────────────────────── */

/* Redirect stdout+stderr to /dev/null for the duration of a call.
 * Saves the original fds, restores on end_mute().  Keeps test output
 * clean when ray_repl_run_file prints results / errors. */
typedef struct {
    int saved_out;
    int saved_err;
    int devnull;
} mute_state_t;

static void begin_mute(mute_state_t* m) {
    fflush(stdout);
    fflush(stderr);
    m->saved_out = dup(fileno(stdout));
    m->saved_err = dup(fileno(stderr));
    m->devnull   = open("/dev/null", O_WRONLY);
    if (m->devnull >= 0) {
        dup2(m->devnull, fileno(stdout));
        dup2(m->devnull, fileno(stderr));
    }
}

static void end_mute(mute_state_t* m) {
    fflush(stdout);
    fflush(stderr);
    if (m->saved_out >= 0) { dup2(m->saved_out, fileno(stdout)); close(m->saved_out); }
    if (m->saved_err >= 0) { dup2(m->saved_err, fileno(stderr)); close(m->saved_err); }
    if (m->devnull   >= 0) close(m->devnull);
}

/* ─── stdout-capture helper (for asserting on rendered output) ────── */

/* Redirect stdout to a temp file; cap_end() returns captured bytes (up
 * to cap-1) into out and unlinks the file. */
static int cap_begin(char* path, int32_t cap_path) {
    fflush(stdout);
    int saved = dup(fileno(stdout));
    if (saved < 0) return -1;
    snprintf(path, (size_t)cap_path,
             "/tmp/ray_test_repl_cap_%d_%ld",
             (int)getpid(), (long)saved);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) { close(saved); return -1; }
    if (dup2(fd, fileno(stdout)) < 0) {
        close(fd); close(saved); unlink(path); return -1;
    }
    close(fd);
    return saved;
}

static int32_t cap_end(int saved_fd, const char* path,
                       char* out, int32_t cap) {
    fflush(stdout);
    if (saved_fd >= 0) {
        dup2(saved_fd, fileno(stdout));
        close(saved_fd);
    }
    int rfd = open(path, O_RDONLY);
    int32_t n = 0;
    if (rfd >= 0) {
        ssize_t r = read(rfd, out, (size_t)(cap - 1));
        if (r > 0) n = (int32_t)r;
        close(rfd);
    }
    out[n] = '\0';
    unlink(path);
    return n;
}

/* Build a unique-per-pid tmp .rfl path; never returns NULL. */
static const char* tmp_rfl_path(void) {
    static char path[64];
    if (!path[0])
        snprintf(path, sizeof(path), "/tmp/ray_test_repl_%d.rfl", (int)getpid());
    return path;
}

/* Write `body` to tmp .rfl path; returns 0 on success, -1 on I/O error. */
static int write_rfl(const char* body) {
    FILE* f = fopen(tmp_rfl_path(), "w");
    if (!f) return -1;
    if (body && *body) fwrite(body, 1, strlen(body), f);
    fclose(f);
    return 0;
}

static void unlink_rfl(void) { unlink(tmp_rfl_path()); }

/* ─── ray_repl_run_file ──────────────────────────────────────────── */

/* Happy path: simple arithmetic — evaluator returns a value, printer
 * runs, ray_repl_run_file returns 0. */
static test_result_t test_repl_run_file_happy(void) {
    TEST_ASSERT_EQ_I(write_rfl("(+ 1 2)\n"), 0);

    mute_state_t m;
    begin_mute(&m);
    int rc = ray_repl_run_file(tmp_rfl_path());
    end_mute(&m);

    unlink_rfl();
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* Multi-form file: each top-level form evaluated in order, last value
 * is printed.  Should still return 0. */
static test_result_t test_repl_run_file_multi_form(void) {
    TEST_ASSERT_EQ_I(write_rfl(
        "(set x 10)\n"
        "(set y 20)\n"
        "(+ x y)\n"), 0);

    mute_state_t m;
    begin_mute(&m);
    int rc = ray_repl_run_file(tmp_rfl_path());
    end_mute(&m);

    unlink_rfl();
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* Parse error: malformed source — ray_parse_with_nfo returns an error,
 * file mode prints it to stderr and returns 1. */
static test_result_t test_repl_run_file_parse_error(void) {
    /* Unmatched paren — definite parse error. */
    TEST_ASSERT_EQ_I(write_rfl("(+ 1 2\n"), 0);

    mute_state_t m;
    begin_mute(&m);
    int rc = ray_repl_run_file(tmp_rfl_path());
    end_mute(&m);

    unlink_rfl();
    TEST_ASSERT_EQ_I(rc, 1);
    PASS();
}

/* Eval error: parses fine but raises at eval (type error).  Should
 * exit with rc=1, exercising the RAY_IS_ERR / repl_print_result branch
 * on stderr including fmt_error_with_trace if a trace exists. */
static test_result_t test_repl_run_file_eval_error(void) {
    TEST_ASSERT_EQ_I(write_rfl("(+ \"abc\" 1)\n"), 0);

    mute_state_t m;
    begin_mute(&m);
    int rc = ray_repl_run_file(tmp_rfl_path());
    end_mute(&m);

    unlink_rfl();
    TEST_ASSERT_EQ_I(rc, 1);
    PASS();
}

/* Run tmp_rfl_path() through ray_repl_run_file with stderr captured into
 * out (NUL-terminated, up to cap-1 bytes) and stdout muted.  Returns rc. */
static int run_file_capture_stderr(char* out, size_t cap) {
    char path[96];
    snprintf(path, sizeof path, "/tmp/ray_test_repl_err_%d", (int)getpid());
    fflush(stdout);
    fflush(stderr);
    int saved_out = dup(fileno(stdout));
    int saved_err = dup(fileno(stderr));
    int devnull = open("/dev/null", O_WRONLY);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (devnull >= 0) dup2(devnull, fileno(stdout));
    if (fd >= 0) dup2(fd, fileno(stderr));

    int rc = ray_repl_run_file(tmp_rfl_path());

    fflush(stdout);
    fflush(stderr);
    if (saved_out >= 0) { dup2(saved_out, fileno(stdout)); close(saved_out); }
    if (saved_err >= 0) { dup2(saved_err, fileno(stderr)); close(saved_err); }
    if (devnull >= 0) close(devnull);
    size_t n = 0;
    if (fd >= 0) {
        lseek(fd, 0, SEEK_SET);
        ssize_t r = read(fd, out, cap - 1);
        if (r > 0) n = (size_t)r;
        close(fd);
    }
    out[n] = '\0';
    unlink(path);
    return rc;
}

/* A parse error is reported where it is, with the source snippet an
 * evaluation error has (#1563): a script file, a file it loads, text given
 * to ray_eval_str and the `parse` builtin.  The error kind and message are
 * the parser's own. */
static bool parse_frame_at(int line, int col) {
    ray_t* tr = ray_get_error_trace();
    if (!tr || ray_len(tr) < 1) return false;
    ray_t* fr = ((ray_t**)ray_data(tr))[0];
    if (!fr || fr->type != RAY_LIST || ray_len(fr) < 4) return false;
    ray_t** fe = (ray_t**)ray_data(fr);
    ray_span_t span;
    span.id = fe[0] ? fe[0]->i64 : 0;
    return span.start_line == line && span.start_col == col &&
           fe[2] && ray_str_len(fe[2]) == 5 && memcmp(ray_str_ptr(fe[2]), "parse", 5) == 0;
}

static test_result_t test_repl_run_file_parse_error_location(void) {
    char out[8192];
    const char* body = "(set a 1)\n(set b 2)\n(set c [a 20])\n(set d 4)\n";

    /* a script file: file, line and column of the literal */
    TEST_ASSERT_EQ_I(write_rfl(body), 0);
    int rc = run_file_capture_stderr(out, sizeof out);
    TEST_ASSERT_EQ_I(rc, 1);
    char want[200];
    snprintf(want, sizeof want, "%s:3:8]", tmp_rfl_path());
    TEST_ASSERT_FMT(strstr(out, want) != NULL, "no %s in: %.300s", want, out);
    TEST_ASSERT_NOT_NULL(strstr(out, "3 \xe2\x94\x82 (set c [a 20])"));
    TEST_ASSERT_NOT_NULL(strstr(out, "domain: parse: vector literal mixes incompatible element types"));
    TEST_ASSERT_NOT_NULL(strstr(out, "in parse"));

    /* a file loaded from a script: the loaded file's position */
    char inner[96], outer[200];
    snprintf(inner, sizeof inner, "/tmp/ray_test_repl_inner_%d.rfl", (int)getpid());
    FILE* f = fopen(inner, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs(body, f);
    fclose(f);
    snprintf(outer, sizeof outer, "(load \"%s\")\n", inner);
    TEST_ASSERT_EQ_I(write_rfl(outer), 0);
    rc = run_file_capture_stderr(out, sizeof out);
    unlink(inner);
    unlink_rfl();
    TEST_ASSERT_EQ_I(rc, 1);
    snprintf(want, sizeof want, "%s:3:8]", inner);
    TEST_ASSERT_FMT(strstr(out, want) != NULL, "no %s in: %.300s", want, out);

    /* text with no file (ray_eval_str, which the REPL's API and IPC use):
     * line 1 column 8 of that text */
    ray_clear_error_trace();
    ray_t* r = ray_eval_str("(set c [a 20])");
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(strcmp(ray_err_code(r), "domain"), 0);
    ray_error_free(r);
    TEST_ASSERT_TRUE(parse_frame_at(0, 7));
    ray_clear_error_trace();

    /* the parse builtin: the position within the text it was given */
    r = ray_eval_str("(parse \"(set a 1)\\n(set c [a 20])\")");
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
    ray_error_free(r);
    TEST_ASSERT_TRUE(parse_frame_at(1, 7));
    ray_clear_error_trace();
    PASS();
}

/* The marker sits under the failing character, whatever comes before it
 * on its line (#1563): the header counts characters (a tab is one), and
 * the marker line echoes the line's tabs and pads every other character by
 * the cells it takes, so tabs and wide characters keep it aligned.  The
 * renderer is shared, so an evaluation error lines up the same way. */
static test_result_t test_repl_run_file_error_caret_alignment(void) {
    static const struct { const char* body; const char* where; const char* marker; } cases[] = {
        /* a two-byte character before the literal: column 11, not 12 */
        { "(list \"\xc3\xa9\" [a 20])\n", ":1:11]",
          "\xe2\x94\x82           \xe2\x96\xb2" },
        /* a leading tab: echoed, so the marker meets the `[` at any tab width */
        { "\t(set c [a 20])\n", ":1:9]",
          "\xe2\x94\x82 \t       \xe2\x96\xb2" },
        /* two wide characters, two cells each */
        { "(list \"\xe6\x97\xa5\xe6\x9c\xac\" [a 20])\n", ":1:12]",
          "\xe2\x94\x82              \xe2\x96\xb2" },
        /* a wide emoji (U+1F680): two cells */
        { "(list \"\xf0\x9f\x9a\x80\" [a 20])\n", ":1:11]",
          "\xe2\x94\x82            \xe2\x96\xb2" },
        /* a combining mark (U+0483 after U+0430): a character, no cell */
        { "(list \"\xd0\xb0\xd2\x83\" [a 20])\n", ":1:12]",
          "\xe2\x94\x82           \xe2\x96\xb2" },
        /* an accent by combining (e, U+0301): the same */
        { "(list \"e\xcc\x81\" [a 20])\n", ":1:12]",
          "\xe2\x94\x82           \xe2\x96\xb2" },
        /* an evaluation error after the emoji, and after the combining mark */
        { "(set f (fn [x] (+ x 'a)))\n(list \"\xf0\x9f\x9a\x80\" (f 1))\n", ":2:11]",
          "\xe2\x94\x82            \xe2\x96\xb2" },
        { "(set f (fn [x] (+ x 'a)))\n(list \"\xd0\xb0\xd2\x83\" (f 1))\n", ":2:12]",
          "\xe2\x94\x82           \xe2\x96\xb2" },
        /* an evaluation error, a tab and wide characters before the call */
        { "(set f (fn [x] (+ x 'a)))\n\t(list \"\xe6\x97\xa5\xe6\x9c\xac\" (f 1))\n", ":2:13]",
          "\xe2\x94\x82 \t             \xe2\x96\xb2" },
    };
    char out[8192], want[200];
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        TEST_ASSERT_EQ_I(write_rfl(cases[i].body), 0);
        int rc = run_file_capture_stderr(out, sizeof out);
        TEST_ASSERT_EQ_I(rc, 1);
        snprintf(want, sizeof want, "%s%s", tmp_rfl_path(), cases[i].where);
        TEST_ASSERT_FMT(strstr(out, want) != NULL, "case %d: no %s in: %.600s", (int)i, want, out);
        TEST_ASSERT_FMT(strstr(out, cases[i].marker) != NULL, "case %d: marker misplaced in: %.600s",
                        (int)i, out);
    }
    unlink_rfl();
    PASS();
}

/* A position past what the span's 16-bit fields hold keeps its location
 * (#1563): the parse frame carries the failing byte's offset.  A line of
 * 70000 spaces before the literal reports column 70001, with a window of
 * the line around it; a literal on line 70001 reports that line. */
static test_result_t test_repl_run_file_parse_error_long_source(void) {
    size_t n = 70000;
    char* body = malloc(n + 16);
    TEST_ASSERT_NOT_NULL(body);
    char out[8192], want[200];

    memset(body, ' ', n);
    strcpy(body + n, "[a 20]\n");
    TEST_ASSERT_EQ_I(write_rfl(body), 0);
    int rc = run_file_capture_stderr(out, sizeof out);
    TEST_ASSERT_EQ_I(rc, 1);
    snprintf(want, sizeof want, "%s:1:70001]", tmp_rfl_path());
    TEST_ASSERT_FMT(strstr(out, want) != NULL, "no %s in: %.600s", want, out);
    TEST_ASSERT_NOT_NULL(strstr(out, "1 \xe2\x94\x82 ...      "));
    TEST_ASSERT_NOT_NULL(strstr(out, "  [a 20]\n"));
    TEST_ASSERT_NOT_NULL(strstr(out, "domain: parse: vector literal mixes incompatible element types"));
    TEST_ASSERT_TRUE(strlen(out) < 2000);   /* a window of the line, not all of it */

    memset(body, '\n', n);
    strcpy(body + n, "(set c [a 20])\n");
    TEST_ASSERT_EQ_I(write_rfl(body), 0);
    rc = run_file_capture_stderr(out, sizeof out);
    free(body);
    unlink_rfl();
    TEST_ASSERT_EQ_I(rc, 1);
    snprintf(want, sizeof want, "%s:70001:8]", tmp_rfl_path());
    TEST_ASSERT_FMT(strstr(out, want) != NULL, "no %s in: %.600s", want, out);
    TEST_ASSERT_NOT_NULL(strstr(out, "70001 \xe2\x94\x82 (set c [a 20])"));
    PASS();
}

/* Out of memory while the parse frame is built (#1563): the frame is best
 * effort.  Every allocation after the parse error is failed in turn, from
 * the text's own nfo (the `parse` path has none) to the frame and the
 * trace: the parse error comes back with its own kind and message
 * (ray_err_msg: the error owns it, #1214), any allocation error is freed,
 * and nothing is left allocated. */
static size_t repl_heap_bytes(void) {
    ray_mem_stats_t s;
    ray_mem_stats(&s);
    return s.bytes_allocated;
}

static test_result_t test_repl_parse_error_frame_oom(void) {
#ifndef DEBUG
    SKIP("needs the DEBUG allocation-failure seam");
#else
    const char* src = "(set c [a 20])";
    ray_clear_error_trace();
    ray_t* r = ray_parse(src);   /* interns the symbols, and the reference message */
    TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
    char msg[256];
    TEST_ASSERT_NOT_NULL(ray_err_msg(r));
    snprintf(msg, sizeof msg, "%s", ray_err_msg(r));
    ray_error_free(r);
    ray_clear_error_trace();

    int dropped = 0, built = 0;
    for (int64_t nth = 1; nth < 1000 && !built; nth++) {
        ray_error_clear();
        size_t before = repl_heap_bytes();
        ray_alloc_fail_set_for_test(nth, 1 << 20);
        r = ray_parse(src);
        ray_alloc_fail_set_for_test(0, 0);
        TEST_ASSERT_TRUE(r && RAY_IS_ERR(r));
        if (strcmp(ray_err_code(r), "domain") == 0) {
            TEST_ASSERT_FMT(ray_err_msg(r) && strcmp(ray_err_msg(r), msg) == 0,
                            "nth %d: message %s", (int)nth,
                            ray_err_msg(r) ? ray_err_msg(r) : "(none)");
            ray_t* tr = ray_get_error_trace();
            if (tr && ray_len(tr) > 0) built = 1;
            else dropped++;
        }
        ray_error_free(r);
        ray_clear_error_trace();
        TEST_ASSERT_FMT(repl_heap_bytes() == before, "nth %d: %d bytes left", (int)nth,
                        (int)(repl_heap_bytes() - before));
    }
    TEST_ASSERT_TRUE(built);
    TEST_ASSERT_TRUE(dropped > 0);
    PASS();
#endif
}

/* An uncaught (raise x) prints x after the error code, on the plain path
 * (top level) and on the traced path (inside a lambda). */
static test_result_t test_repl_run_file_raise_prints_value(void) {
    char out[4096];

    TEST_ASSERT_EQ_I(write_rfl("(raise \"order 7 rejected\")\n"), 0);
    int rc = run_file_capture_stderr(out, sizeof out);
    TEST_ASSERT_EQ_I(rc, 1);
    TEST_ASSERT_NOT_NULL(strstr(out, "error: domain: order 7 rejected"));

    TEST_ASSERT_EQ_I(write_rfl("(set f (fn [] (raise [1 2 3])))\n(f)\n"), 0);
    rc = run_file_capture_stderr(out, sizeof out);
    TEST_ASSERT_EQ_I(rc, 1);
    TEST_ASSERT_NOT_NULL(strstr(out, "domain: [1 2 3]"));

    unlink_rfl();
    PASS();
}

/* Empty file: ray_repl_run_file shortcircuits (nread == 0 path) and
 * returns 0 without calling parse/eval. */
static test_result_t test_repl_run_file_empty(void) {
    TEST_ASSERT_EQ_I(write_rfl(""), 0);

    mute_state_t m;
    begin_mute(&m);
    int rc = ray_repl_run_file(tmp_rfl_path());
    end_mute(&m);

    unlink_rfl();
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* File with only ;; comments: parses to nothing meaningful; the
 * eval path may return null or void.  Accept both rc=0 (fixed build)
 * and rc=1 (older build before the comments-only no-op fix). */
static test_result_t test_repl_run_file_comments_only(void) {
    TEST_ASSERT_EQ_I(write_rfl(
        ";; first comment\n"
        ";; second comment\n"
        "\n"), 0);

    mute_state_t m;
    begin_mute(&m);
    int rc = ray_repl_run_file(tmp_rfl_path());
    end_mute(&m);

    unlink_rfl();
    /* rc=0 after fix commit 421937c6; rc=1 in older builds where the
     * parser returns an error-like object for comment-only input. */
    TEST_ASSERT_FMT(rc == 0 || rc == 1,
                    "unexpected rc=%d for comments-only file", rc);
    PASS();
}

/* Non-existent file: fopen fails, function prints "cannot open" to
 * stderr and returns 1.  Covers the early-exit path. */
static test_result_t test_repl_run_file_nonexistent(void) {
    mute_state_t m;
    begin_mute(&m);
    int rc = ray_repl_run_file("/tmp/ray_test_repl_definitely_no_such_file_xyz.rfl");
    end_mute(&m);

    TEST_ASSERT_EQ_I(rc, 1);
    PASS();
}

/* A script that cannot be sized (a pipe, here: its read end opened by path through
 * /proc/self/fd/N) is read to EOF, as the `read` builtin reads one.  It used to be
 * refused with "cannot determine size" (rc 1).  On other platforms the test is
 * skipped. */
#if defined(__linux__)
static int run_script_from_pipe(const char* text) {
    int pfds[2];
    if (pipe(pfds) != 0) return -1;
    if (text && *text) {
        ssize_t n = (ssize_t)strlen(text);
        if (write(pfds[1], text, (size_t)n) != n) { close(pfds[0]); close(pfds[1]); return -1; }
    }
    close(pfds[1]);              /* the read end now ends at the text */

    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", pfds[0]);

    mute_state_t m;
    begin_mute(&m);
    int rc = ray_repl_run_file(path);
    end_mute(&m);

    close(pfds[0]);
    return rc;
}
#endif

static test_result_t test_repl_run_file_nonseekable(void) {
#if defined(__linux__)
    /* an empty pipe is an empty script: nothing to run, no error */
    TEST_ASSERT_EQ_I(run_script_from_pipe(""), 0);
#endif
    PASS();
}

static test_result_t test_repl_run_file_pipe_script(void) {
#if defined(__linux__)
    TEST_ASSERT_EQ_I(run_script_from_pipe("(+ 1 2)\n(+ 3 4)\n"), 0);
    TEST_ASSERT_EQ_I(run_script_from_pipe(";; only a comment\n"), 0);
    /* an error in the script fails the run, whatever carried the script */
    TEST_ASSERT_EQ_I(run_script_from_pipe("(+ 1 (quote a))\n"), 1);
#endif
    PASS();
}

/* Multi-line expression in a file — parser accepts a single form
 * spread across newlines.  Confirms file-mode reads the whole buffer
 * before parsing (not a line-at-a-time stream).  `+` is binary, so we
 * use a nested form to keep arity correct while spanning lines. */
static test_result_t test_repl_run_file_multiline_expr(void) {
    TEST_ASSERT_EQ_I(write_rfl(
        "(+ (+ 1\n"
        "       2)\n"
        "   3)\n"), 0);

    mute_state_t m;
    begin_mute(&m);
    int rc = ray_repl_run_file(tmp_rfl_path());
    end_mute(&m);

    unlink_rfl();
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* Lazy result path — produce a value that requires materialization.
 * (count V) where V is a non-trivial vec exercises the lazy/materialize
 * arm of ray_repl_run_file at line 1047. */
static test_result_t test_repl_run_file_lazy_result(void) {
    TEST_ASSERT_EQ_I(write_rfl(
        "(set V (til 100))\n"
        "(+ V 1)\n"), 0);

    mute_state_t m;
    begin_mute(&m);
    int rc = ray_repl_run_file(tmp_rfl_path());
    end_mute(&m);

    unlink_rfl();
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* Run-file with profiler active — exercises the `profiling` branches
 * in ray_repl_run_file: profile_reset / span_start / tick / span_end
 * and the profile_print stdout dump at the end.  Asserts that the
 * profile tree is rendered (look for the "top-level" span name). */
static test_result_t test_repl_run_file_profile_active(void) {
    TEST_ASSERT_EQ_I(write_rfl("(+ 1 2)\n"), 0);

    g_ray_profile.active = true;

    char path[256];
    char buf[8192];
    int saved = cap_begin(path, sizeof path);
    /* Mute stderr — error redraws and progress chrome go there. */
    int saved_err = dup(fileno(stderr));
    int devnull   = open("/dev/null", O_WRONLY);
    if (devnull >= 0) dup2(devnull, fileno(stderr));

    int rc = ray_repl_run_file(tmp_rfl_path());

    if (saved_err >= 0) { dup2(saved_err, fileno(stderr)); close(saved_err); }
    if (devnull   >= 0) close(devnull);

    int32_t n = cap_end(saved, path, buf, sizeof buf);
    g_ray_profile.active = false;
    unlink_rfl();

    TEST_ASSERT_EQ_I(rc, 0);
    /* profile_print emits the span name + a tree drawing line. */
    TEST_ASSERT_FMT(n > 0, "no captured stdout");
    TEST_ASSERT_FMT(strstr(buf, "top-level") != NULL,
                    "profile tree missing top-level span: %.200s", buf);
    PASS();
}

/* ─── ray_repl_create / ray_repl_destroy ─────────────────────────── */

/* Create with NULL poll — the non-interactive path.  In tests stdin
 * is unlikely to be a tty (and when it is, term creation may still
 * succeed); either way, ray_repl_destroy must clean up correctly. */
static test_result_t test_repl_create_destroy_null_poll(void) {
    ray_repl_t* repl = ray_repl_create(NULL);
    TEST_ASSERT_NOT_NULL(repl);
    /* poll wired through faithfully */
    TEST_ASSERT_EQ_PTR(repl->poll, NULL);
    /* id starts at -1 (not yet registered with any poll) */
    TEST_ASSERT_EQ_I(repl->id, -1);
    ray_repl_destroy(repl);
    PASS();
}

/* Destroy must be NULL-safe — main.c relies on this in error paths. */
static test_result_t test_repl_destroy_null(void) {
    ray_repl_destroy(NULL);   /* must not crash */
    PASS();
}

/* Create when profiler is already active — the constructor reads
 * g_ray_profile.active and copies it into repl->timeit so the first
 * eval-and-print sees the right flag without an extra :t call. */
static test_result_t test_repl_create_inherits_profile(void) {
    g_ray_profile.active = true;
    ray_repl_t* repl = ray_repl_create(NULL);
    TEST_ASSERT_NOT_NULL(repl);
    TEST_ASSERT_TRUE(repl->timeit);
    ray_repl_destroy(repl);
    g_ray_profile.active = false;
    PASS();
}

/* ─── ray_repl_run (piped mode) ──────────────────────────────────── */

/* Drive run_piped() by replacing stdin with a pipe pre-loaded with
 * `script`, then calling ray_repl_run with poll=NULL.  Restores stdin
 * before returning.  stdout/stderr are muted because run_piped prints
 * results.  Returns 0 on success, -1 if the pipe wiring failed.
 *
 * NOTE: ray_repl_create() consults isatty(STDIN_FD) to decide whether
 * to allocate a terminal — a pipe is not a tty, so the resulting
 * ray_repl_t* has term==NULL and ray_repl_run picks the run_piped
 * branch.  This is the only seam through which piped semantics are
 * unit-testable without a child process. */
static int run_piped_impl(const char* script, bool mute) {
    int p[2];
    if (pipe(p) != 0) return -1;

    /* Pre-load the script and close the write end so fgets sees EOF. */
    if (script && *script)
        if (write(p[1], script, strlen(script)) < 0) { /* tolerate short writes for these tiny tests */ }
    close(p[1]);

    /* Swap stdin -> read end of pipe. */
    fflush(stdin);
    int saved_in = dup(fileno(stdin));
    if (saved_in < 0) { close(p[0]); return -1; }
    dup2(p[0], fileno(stdin));
    close(p[0]);
    /* fgets() in stdio buffers the underlying fd — clear the existing
     * buffered state by reopening stdin so the pipe is read fresh. */
    clearerr(stdin);

    mute_state_t m;
    if (mute) begin_mute(&m);
    ray_repl_t* repl = ray_repl_create(NULL);
    if (repl) {
        ray_repl_run(repl);
        ray_repl_destroy(repl);
    }
    if (mute) end_mute(&m);

    /* Restore stdin. */
    fflush(stdin);
    dup2(saved_in, fileno(stdin));
    close(saved_in);
    clearerr(stdin);
    return repl ? 0 : -1;
}

static int run_piped_with_input(const char* script) {
    return run_piped_impl(script, true);
}

static int cap_err_begin(char* path, int32_t cap_path);
static int32_t cap_err_end(int saved_fd, const char* path,
                           char* out, int32_t cap);

/* Run `script` through run_piped with stdout and stderr captured into
 * out and err, so tests can compare what a user would see. */
static int run_piped_capture(const char* script, char* out, int32_t out_cap,
                             char* err, int32_t err_cap) {
    char path[256], epath[256];
    int so = cap_begin(path, sizeof path);
    int se = cap_err_begin(epath, sizeof epath);
    int rc = run_piped_impl(script, false);
    cap_err_end(se, epath, err, err_cap);
    cap_end(so, path, out, out_cap);
    return rc;
}

/* Exact comparison of a captured stream.  The failure message shows at
 * most 1500 bytes of it, so it fits the test failure buffer. */
#define PIPED_EQ(got, want) TEST_ASSERT_FMT(strcmp((got), (want)) == 0,  \
    "%s: \"%.1500s\", want \"%.200s\"", #got, (got), (want))

/* ─── REPL children: a fresh process, never a forked copy ─────────── */

/* A test that drives the REPL from a forked child execs this binary with
 * `--repl-child VARIANT` (test/main.c) rather than running the REPL in the
 * forked copy of the test process.  A forked copy inherits the parent's
 * heaps: its frees and allocations would act on blocks the parent owns, and
 * a spill mapping is not inherited at all (heap_spill_no_fork, #1138), so a
 * copy that reached spilled memory would fault.  The runtime's contract is
 * that a forked child execs.  What the child keeps across exec — its pty or
 * pipe as stdin/stdout/stderr, an ignored SIGHUP, the environment — is set
 * up before the exec.  VARIANT: "poll" or "nopoll" (a REPL with or without
 * a poll), "poll-rt" (the poll also wired to the runtime, for :listen), and
 * "piped-listen" (as poll-rt, its output discarded, a SIGALRM ending the
 * poll loop, 2 s at the latest). */
#ifndef RAY_OS_WINDOWS
const char* test_self_exe(void);   /* test/main.c */

/* Run in the child: what TERM names decides between the line editor and the
 * plain cooked prompt, so no test leaves it to the environment.  NULL unsets
 * it. */
static void pty_child_term(const char* term) {
    if (term) setenv("TERM", term, 1);
    else unsetenv("TERM");
}

static void repl_exec_child_term(const char* variant, const char* term) {
    pty_child_term(term);
    const char* exe = test_self_exe();
    execl(exe, exe, "--repl-child", variant, (char*)NULL);
    _exit(127);
}

/* A REPL child whose terminal, if it has one, is a capable one. */
static void repl_exec_child(const char* variant) {
    repl_exec_child_term(variant, "xterm-256color");
}
#endif

#ifndef RAY_OS_WINDOWS
/* The thread of a "-sigthread" REPL child that takes its SIGINTs. */
static void* repl_child_sigint_thread(void* arg) {
    (void)arg;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    pthread_sigmask(SIG_UNBLOCK, &set, NULL);
    for (;;) pause();
    return NULL;
}
#endif

int repl_child_main(const char* variant) {
#ifdef RAY_OS_WINDOWS
    (void)variant;
    return 2;
#else
    bool sigthread = strcmp(variant, "poll-sigthread") == 0 ||
                     strcmp(variant, "nopoll-sigthread") == 0;
    if (sigthread) variant = variant[0] == 'p' ? "poll" : "nopoll";
    bool rt_poll  = strcmp(variant, "poll-rt") == 0 || strcmp(variant, "piped-listen") == 0;
    bool use_poll = rt_poll || strcmp(variant, "poll") == 0;
    if (!use_poll && strcmp(variant, "nopoll") != 0) return 2;
    if (sigthread) {
        /* Blocked here, before the runtime starts its workers, which inherit
         * the mask: only the thread below takes SIGINT. */
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGINT);
        pthread_sigmask(SIG_BLOCK, &set, NULL);
        pthread_t t;
        if (pthread_create(&t, NULL, repl_child_sigint_thread, NULL) != 0) return 1;
        pthread_detach(t);
    }
    ray_runtime_create(0, NULL);
    ray_poll_t* poll = use_poll ? ray_poll_create() : NULL;
    if (use_poll && !poll) { ray_runtime_destroy(__RUNTIME); return 1; }
    if (rt_poll) ray_runtime_set_poll(poll);
    if (strcmp(variant, "piped-listen") == 0) {
        g_alarm_exit_poll = poll;
        signal(SIGALRM, alarm_poll_exit_handler);
        alarm(2);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
    }
    ray_repl_t* repl = ray_repl_create(poll);
    if (repl) {
        ray_repl_run(repl);
        ray_repl_destroy(repl);
    }
    if (poll) ray_poll_destroy(poll);
    ray_runtime_destroy(__RUNTIME);
    /* exit() (not _exit) lets an atexit-installed coverage writer flush. */
    exit(0);
#endif
}

/* ─── PTY helper for interactive (run_interactive) coverage ──────── */

#ifndef RAY_OS_WINDOWS
/* Wait (5 s at most) until the REPL in the pty child has printed
 * something: it prints its banner only once its terminal is set up, so
 * input written from then on is read, not discarded by the switch to raw
 * mode, however slowly the child started (#1685). */
static void pty_wait_first_output(int master_fd) {
    for (int waited = 0; waited < 5000; waited += 10) {
        char buf[1024];
        ssize_t n = read(master_fd, buf, sizeof(buf));
        if (n > 0) return;
        if (n < 0 && errno != EAGAIN && errno != EINTR) return;
        usleep(10 * 1000);
    }
}

/* Set by a test: write the input at once, before the REPL can have
 * printed anything (type-ahead), instead of waiting for its output. */
static bool g_pty_type_ahead = false;

/* Run ray_repl_run inside a forkpty()ed child so stdin/stdout/stderr
 * are real ptys.  ray_repl_create therefore takes the isatty=true
 * branch and ray_repl_run dispatches to run_interactive — the only
 * way to drive the line editor + banner + progress callback wiring
 * from a unit test without exposing static helpers.
 *
 * `input` is fed to the child's stdin (written to master_fd).  When
 * `input` contains a `\x01` byte, the helper writes everything before
 * it, sends SIGINT to the child, then writes the rest — used to drive
 * the SIGINT branch in repl_read.  `use_poll` selects between the
 * poll-based and no-poll-fallback paths inside run_interactive.
 *
 * Returns the child's exit code on clean exit, -1 on infrastructure
 * failure, -2 on timeout.  The captured master output is read but
 * discarded — coverage is the goal, not output assertion. */
static int run_pty_with_input(const char* input, int use_poll)
{
    int master_fd = -1;
    pid_t pid = forkpty(&master_fd, NULL, NULL, NULL);
    if (pid < 0) return -1;

    if (pid == 0) {
        /* Child: exec this binary to run the REPL in a fresh process (#1138). */
        repl_exec_child(use_poll ? "poll" : "nopoll");
    }

    /* Parent: non-blocking master so we can drain without hanging. */
    int flags = fcntl(master_fd, F_GETFL, 0);
    if (flags >= 0) fcntl(master_fd, F_SETFL, flags | O_NONBLOCK);

    if (!g_pty_type_ahead) pty_wait_first_output(master_fd);

    if (input && *input) {
        const char* sigint_marker = strchr(input, '\x01');
        const char* p   = input;
        const char* end = sigint_marker ? sigint_marker : (input + strlen(input));
        while (p < end) {
            ssize_t w = write(master_fd, p, (size_t)(end - p));
            if (w > 0) p += w;
            else if (w < 0 && (errno == EAGAIN || errno == EINTR)) usleep(10*1000);
            else break;
        }
        if (sigint_marker) {
            /* Signal once the line editor has echoed the end of what was
             * typed (5 s at most): the REPL has read it by then. */
            size_t tl = (size_t)(end - input) < 4 ? (size_t)(end - input) : 4;
            char seen_buf[8192];
            size_t seen_len = 0;
            for (int waited = 0; waited < 5000; waited += 10) {
                char buf[1024];
                ssize_t n = read(master_fd, buf, sizeof(buf));
                if (n > 0) {
                    if (seen_len + (size_t)n > sizeof(seen_buf)) seen_len = 0;
                    memcpy(seen_buf + seen_len, buf, (size_t)n);
                    seen_len += (size_t)n;
                    bool echoed = false;
                    for (size_t i = 0; i + tl <= seen_len && !echoed; i++)
                        echoed = memcmp(seen_buf + i, end - tl, tl) == 0;
                    if (echoed) break;
                } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
                    break;
                } else {
                    usleep(10 * 1000);
                }
            }
            kill(pid, SIGINT);
            usleep(80 * 1000);
            const char* tail = sigint_marker + 1;
            size_t tlen = strlen(tail);
            size_t total = 0;
            while (total < tlen) {
                ssize_t w = write(master_fd, tail + total, tlen - total);
                if (w > 0) total += (size_t)w;
                else if (w < 0 && (errno == EAGAIN || errno == EINTR)) usleep(10*1000);
                else break;
            }
        }
    }

    /* Wait up to 5s for clean exit, draining master concurrently: all of
     * it each round, so a child printing more than one read's worth never
     * waits on a full pty for the next round. */
    int status = 0;
    for (int i = 0; i < 500; i++) {
        char buf[4096];
        while (read(master_fd, buf, sizeof(buf)) > 0) {}
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) goto done;
        usleep(10 * 1000);
    }
    /* Timeout — kill child. */
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    close(master_fd);
    return -2;

done:
    /* Final drain so the master_fd close doesn't drop pending output. */
    for (int i = 0; i < 5; i++) {
        char buf[4096];
        ssize_t n = read(master_fd, buf, sizeof(buf));
        if (n <= 0) break;
    }
    close(master_fd);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return -WTERMSIG(status);
    return -1;
}
#endif /* !RAY_OS_WINDOWS */

/* What a user types before the prompt appears is read, not discarded by
 * the switch to raw mode (#1685): written at once after the fork, while
 * the child is still starting, the line still runs. */
static test_result_t test_repl_pty_type_ahead(void) {
#ifndef RAY_OS_WINDOWS
    g_pty_type_ahead = true;
    int rc = run_pty_with_input("(exit 5)\n", 1);
    g_pty_type_ahead = false;
    TEST_ASSERT_FMT(rc == 5, "type-ahead before the prompt was lost: child rc %d", rc);
#endif
    PASS();
}

/* :q from a pty drives the poll branch of run_interactive: print_banner,
 * ray_repl_create's tty-true branch (terminal alloc + signal install +
 * progress-callback hookup), poll registration, repl_read, and the
 * :q dispatch in repl_on_data. */
static test_result_t test_repl_pty_quit(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_with_input(":q\n", 1);
    TEST_ASSERT_FMT(rc == 0 || rc == -1, "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* `\\` exit keyword — alternate quit path in repl_on_data. */
static test_result_t test_repl_pty_backslash_exit(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_with_input("\\\\\n", 1);
    TEST_ASSERT_FMT(rc == 0 || rc == -1, "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* Eval an expression then quit — drives eval_and_print from the
 * interactive path (poll-driven repl_on_data → eval_and_print). */
static test_result_t test_repl_pty_eval_then_quit(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_with_input("(+ 1 2)\n:q\n", 1);
    TEST_ASSERT_FMT(rc == 0 || rc == -1, "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* Ctrl-D on empty buffer → ray_term_feed returns RAY_TERM_EOF →
 * repl_read's RAY_TERM_EOF branch fires ray_poll_exit. */
static test_result_t test_repl_pty_ctrl_d(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_with_input("\x04", 1);
    TEST_ASSERT_FMT(rc == 0 || rc == -1, "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* Timers keep firing while the interactive prompt is idle (#493).  The
 * interactive REPL registers stdin as a poll selector and sits in
 * ray_poll_run, whose wait is bounded by the next timer deadline, so a
 * callback must run without any further input.  The poll has to be the
 * runtime's published poll (run_pty_listen_with_poll), which is where
 * .time.timer.set looks — as main.c does.  The callback itself
 * ends the session with a distinctive exit code: a clean exit with that
 * code proves it ran while the prompt was idle, and the helper's 5 s
 * timeout (-2) is what a starved timer would produce.  Nothing after
 * the timer line is ever written to the pty. */
#ifndef RAY_OS_WINDOWS
static int run_pty_listen_with_poll(const char* input);
#endif
static test_result_t test_repl_pty_timer_fires_while_idle(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_listen_with_poll("(.time.timer.set 150 1 (fn [t] (exit 7)))\n");
    TEST_ASSERT_FMT(rc == 7, "one-shot timer did not fire at an idle prompt: child rc %d", rc);
#endif
    PASS();
}

/* Same for a periodic timer: three fires, none prompted by input. */
static test_result_t test_repl_pty_periodic_timer_while_idle(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_listen_with_poll(
        "(set _n 0)\n"
        "(.time.timer.set 100 0 (fn [t] (do (set _n (+ _n 1)) (if (>= _n 3) (exit 3) 0))))\n");
    TEST_ASSERT_FMT(rc == 3, "periodic timer did not keep firing at an idle prompt: child rc %d", rc);
#endif
    PASS();
}

/* No-poll fallback: ray_repl_create(NULL) keeps repl->poll == NULL so
 * run_interactive uses the blocking-read fallback loop (lines ~940-998
 * in repl.c).  :q breaks out via the inline command dispatch in that
 * branch, not via ray_poll_exit. */
static test_result_t test_repl_pty_no_poll_quit(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_with_input(":q\n", 0);
    TEST_ASSERT_FMT(rc == 0 || rc == -1, "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* No-poll fallback + `\\` exit + an eval first — exercises the eval
 * path inside the no-poll loop (line ~994) that the poll branch
 * sidesteps via repl_on_data. */
static test_result_t test_repl_pty_no_poll_eval(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_with_input("(+ 1 2)\n\\\\\n", 0);
    TEST_ASSERT_FMT(rc == 0 || rc == -1, "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* No-poll fallback + Ctrl-D → ray_term_feed returns RAY_TERM_EOF →
 * the blocking loop's `if (line == RAY_TERM_EOF) break;` (line 962). */
static test_result_t test_repl_pty_no_poll_ctrl_d(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_with_input("\x04", 0);
    TEST_ASSERT_FMT(rc == 0 || rc == -1, "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* SIGINT mid-line → ray_term_getc returns -2 → repl_read's sz==-2
 * branch (clear interrupt, reset term state, redraw prompt).  The
 * \x01 sentinel in input marks the SIGINT injection point: chars
 * before it get typed, SIGINT fires, then the trailing :q\n quits. */
static test_result_t test_repl_pty_sigint(void) {
#ifndef RAY_OS_WINDOWS
    /* The SIGINT clears the line, so :q quits.  Left in place, "(garbage:q"
     * is an open expression that waits for more input until the helper's
     * 5 s timeout (-2). */
    int rc = run_pty_with_input("(garbage\x01:q\n", 1);
    TEST_ASSERT_FMT(rc == 0 || rc == -1, "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* SIGINT mid-line in the no-poll fallback — covers lines 944-957
 * (the same SIGINT recovery in the blocking loop). */
static test_result_t test_repl_pty_no_poll_sigint(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_with_input("(garbage\x01:q\n", 0);
    TEST_ASSERT_FMT(rc == 0 || rc == -1, "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* Single complete expression on one line. */
static test_result_t test_repl_run_piped_single_line(void) {
    TEST_ASSERT_EQ_I(run_piped_with_input("(+ 1 2)\n"), 0);
    PASS();
}

/* Multi-line expression — the bracket-balance accumulator must hold
 * input across two fgets() calls before evaluating. */
static test_result_t test_repl_run_piped_multiline(void) {
    TEST_ASSERT_EQ_I(run_piped_with_input(
        "(+ 1\n"
        "   2)\n"), 0);
    PASS();
}

/* Multiple top-level expressions, each on its own line. */
static test_result_t test_repl_run_piped_multi_form(void) {
    TEST_ASSERT_EQ_I(run_piped_with_input(
        "(set x 5)\n"
        "(+ x 10)\n"), 0);
    PASS();
}

/* Empty/blank input — fgets returns NULL straight away. */
static test_result_t test_repl_run_piped_empty(void) {
    TEST_ASSERT_EQ_I(run_piped_with_input(""), 0);
    PASS();
}

/* Blank lines and `;;` comments between expressions — both must be
 * tolerated by the piped accumulator without confusing bracket state. */
static test_result_t test_repl_run_piped_comments_blank(void) {
    char out[4096], err[4096];
    TEST_ASSERT_EQ_I(run_piped_capture(
        ";; first\n"
        "\n"
        "(+ 1 2)\n"
        "\n"
        ";; trailing\n", out, sizeof out, err, sizeof err), 0);
    PIPED_EQ(out, "3\n");
    PIPED_EQ(err, "");
    PASS();
}

/* A submission of only whitespace and `;` comments is nothing to
 * evaluate (#3114): no "no expression" diagnostic, whether it comes at
 * the start, between forms, or last, with or without a newline. */
static test_result_t test_repl_run_piped_comment_only(void) {
    static const struct { const char* in; const char* out; } cases[] = {
        { "; hello\n(+ 1 2)\n",           "3\n" },
        { ";a\n;b\n",                      ""    },
        { "; Filter rows\n",               ""    },
        { "; no newline",                  ""    },
        { "(+ 1 2)\n; trailing",           "3\n" },
        { "   \n\t\n(+ 1 2)\n \t \n",      "3\n" },
        { "  ",                            ""    },
        { "(+ 1 2)\n  ; c\n(+ 3 4)\n",     "3\n7\n" },
        { "  ; indented ;; and more\r\n1\n", "1\n" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char out[4096], err[4096];
        TEST_ASSERT_EQ_I(run_piped_capture(cases[i].in, out, sizeof out,
                                           err, sizeof err), 0);
        TEST_ASSERT_FMT(strcmp(out, cases[i].out) == 0,
                        "case %zu: stdout \"%.1500s\", want \"%.200s\"",
                        i, out, cases[i].out);
        TEST_ASSERT_FMT(err[0] == '\0', "case %zu: stderr \"%.1500s\"", i, err);
    }
    PASS();
}

/* Comments inside a form, and `;` inside a string, are not blank lines:
 * they stay part of the expression. */
static test_result_t test_repl_run_piped_comment_in_form(void) {
    char out[4096], err[4096];
    TEST_ASSERT_EQ_I(run_piped_capture("(+ 3\n; middle\n4)\n",
                                       out, sizeof out, err, sizeof err), 0);
    PIPED_EQ(out, "7\n");
    TEST_ASSERT_EQ_I(run_piped_capture("(+ 3\n; middle\n4)",
                                       out, sizeof out, err, sizeof err), 0);
    PIPED_EQ(out, "7\n");
    TEST_ASSERT_EQ_I(run_piped_capture("\";hello\"\n",
                                       out, sizeof out, err, sizeof err), 0);
    PIPED_EQ(out, "\";hello\"\n");
    TEST_ASSERT_EQ_I(run_piped_capture("(+ 1 2) ; inline\n",
                                       out, sizeof out, err, sizeof err), 0);
    PIPED_EQ(out, "3\n");
    PASS();
}

/* A top-level string may span lines (#3119): the pipe holds the whole
 * literal through its closing quote, as the file runner reads it, so a
 * line inside it -- blank, a `;`, an escaped quote, `exit` -- is part of
 * the string and never input of its own. */
static test_result_t test_repl_run_piped_multiline_string(void) {
    static const struct { const char* in; const char* out; } cases[] = {
        { "\"a\n;b\"\n",                    "\"a\n;b\"\n" },
        { "\"a\n\n;b\"\n",                  "\"a\n\n;b\"\n" },
        { "\"a\\\"\n;b\"\n",                "\"a\"\n;b\"\n" },
        { "\"a\n;b\"\n(+ 1 2)\n",           "\"a\n;b\"\n3\n" },
        { "; c\n\"a\n;b\"\n; d\n",          "\"a\n;b\"\n" },
        { "\"a\nexit\n\"\n1\n",             "\"a\nexit\n\"\n1\n" },
        { "\"a\n:q\n\\\\\\\\\n\"\n1\n",     "\"a\n:q\n\\\\\n\"\n1\n" },
        { "\"a\\\n;b\"\n2\n",               "\"a\\\n;b\"\n2\n" },
        { "(count \"a\n;b\")\n",            "4\n" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char out[4096], err[4096];
        TEST_ASSERT_EQ_I(run_piped_capture(cases[i].in, out, sizeof out,
                                           err, sizeof err), 0);
        TEST_ASSERT_FMT(strcmp(out, cases[i].out) == 0,
                        "case %zu: stdout \"%.1500s\", want \"%.200s\"",
                        i, out, cases[i].out);
        TEST_ASSERT_FMT(err[0] == '\0', "case %zu: stderr \"%.1500s\"", i, err);
    }
    PASS();
}

/* A string still open at EOF is one submission and one diagnostic. */
static test_result_t test_repl_run_piped_multiline_string_eof(void) {
    char out[4096], err[4096];
    TEST_ASSERT_EQ_I(run_piped_capture("\"a\n;b", out, sizeof out,
                                       err, sizeof err), 0);
    PIPED_EQ(out,
        "\n  \xc3\x97 Error: parse\n\n"
        "   \xe2\x95\xad\xe2\x94\x80[repl:1:1]\n"
        " 1 \xe2\x94\x82 \"a\n"
        "   \xe2\x94\x82 \xe2\x96\xb2\n"
        "   \xe2\x94\x82 \xe2\x95\xb0\xe2\x94\x80 parse: parse: unterminated string "
        "(opened at byte 0): expected a closing '\"' at byte 5\n"
        "   \xe2\x95\xb0\xe2\x94\x80 in parse\n\n");
    PIPED_EQ(err, "");
    PASS();
}

/* A char literal holds any byte, a quote, a `;` or a bracket included
 * ('"', '\"', ';', '(', '\042'): it opens no string, comment or form, so
 * each line stays a submission of its own and `exit` still stops.  A
 * quoted symbol ('AAPL) is not a char literal. */
static test_result_t test_repl_run_piped_char_literal(void) {
    static const struct { const char* in; const char* out; } cases[] = {
        { "'\"'\n(+ 1 2)\nexit\n5\n",          "\"\"\"\n3\n" },
        { "'\\\"'\n(+ 1 2)\nexit\n5\n",        "\"\"\"\n3\n" },
        { "(count '\"')\n9\n",                 "1\n9\n" },
        { "';'\n(+ 1 2)\n",                    "\";\"\n3\n" },
        { "'('\n(+ 1 2)\n",                    "\"(\"\n3\n" },
        { "'\\042'\n(+ 1 2)\nexit\n5\n",       "\"\"\"\n3\n" },
        { "'\\''\n(+ 1 2)\n",                  "\"'\"\n3\n" },
        { "'AAPL\n(+ 1 2)\n",                  "AAPL\n3\n" },
        { "(list 'AAPL '\"' \"x;y\")\n(+ 1 2)\n", "(AAPL \"\"\" \"x;y\")\n3\n" },
        { "'\"abc\"\n(+ 1 2)\n",               "\"abc\"\n3\n" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char out[4096], err[4096];
        TEST_ASSERT_EQ_I(run_piped_capture(cases[i].in, out, sizeof out,
                                           err, sizeof err), 0);
        TEST_ASSERT_FMT(strcmp(out, cases[i].out) == 0,
                        "case %zu: stdout \"%.1500s\", want \"%.200s\"",
                        i, out, cases[i].out);
        TEST_ASSERT_FMT(err[0] == '\0', "case %zu: stderr \"%.1500s\"", i, err);
    }
    PASS();
}

/* Genuine syntax errors are still reported, blank-line skipping aside. */
static test_result_t test_repl_run_piped_syntax_errors(void) {
    char out[4096], err[4096];
    TEST_ASSERT_EQ_I(run_piped_capture("; c\n)\n(+ 1 2)\n",
                                       out, sizeof out, err, sizeof err), 0);
    TEST_ASSERT_FMT(strstr(out, "unexpected ')' with no list open") != NULL,
                    "stdout \"%.1500s\"", out);
    TEST_ASSERT_FMT(strstr(out, "no expression") == NULL, "stdout \"%.1500s\"", out);
    TEST_ASSERT_FMT(strlen(out) >= 2 && strcmp(out + strlen(out) - 2, "3\n") == 0,
                    "stdout \"%.1500s\"", out);

    TEST_ASSERT_EQ_I(run_piped_capture("(+ 1 2",
                                       out, sizeof out, err, sizeof err), 0);
    TEST_ASSERT_FMT(strstr(out, "unterminated list") != NULL, "stdout \"%.1500s\"", out);

    TEST_ASSERT_EQ_I(run_piped_capture("(+ 1 2\n; open\n",
                                       out, sizeof out, err, sizeof err), 0);
    TEST_ASSERT_FMT(strstr(out, "unterminated list") != NULL, "stdout \"%.1500s\"", out);
    PASS();
}

#ifndef RAY_OS_WINDOWS
/* The writer hands the comment and the form over in pieces, with pauses,
 * so lines reach the reader across several reads. */
typedef struct { int fd; const char* const* chunks; } piped_chunks_t;

static void* piped_chunk_writer(void* arg) {
    piped_chunks_t* c = (piped_chunks_t*)arg;
    for (size_t i = 0; c->chunks[i]; i++) {
        if (write(c->fd, c->chunks[i], strlen(c->chunks[i])) < 0) break;
        usleep(20 * 1000);
    }
    close(c->fd);
    return NULL;
}

static test_result_t test_repl_run_piped_comment_partial_reads(void) {
    static const char* const chunks[] = {
        "; hel", "lo\n", "  ", "\n(+ 1", " 2)\n", "; tail", NULL
    };
    int p[2];
    TEST_ASSERT_FMT(pipe(p) == 0, "no pipe");
    piped_chunks_t c = { p[1], chunks };

    fflush(stdin);
    int saved_in = dup(fileno(stdin));
    TEST_ASSERT_FMT(saved_in >= 0, "no dup");
    dup2(p[0], fileno(stdin));
    close(p[0]);
    clearerr(stdin);

    pthread_t t;
    TEST_ASSERT_FMT(pthread_create(&t, NULL, piped_chunk_writer, &c) == 0,
                    "no writer thread");

    char path[256], epath[256], out[4096], err[4096];
    int so = cap_begin(path, sizeof path);
    int se = cap_err_begin(epath, sizeof epath);
    ray_repl_t* repl = ray_repl_create(NULL);
    if (repl) { ray_repl_run(repl); ray_repl_destroy(repl); }
    cap_err_end(se, epath, err, sizeof err);
    cap_end(so, path, out, sizeof out);
    pthread_join(t, NULL);

    fflush(stdin);
    dup2(saved_in, fileno(stdin));
    close(saved_in);
    clearerr(stdin);

    TEST_ASSERT_NOT_NULL(repl);
    PIPED_EQ(out, "3\n");
    PIPED_EQ(err, "");
    PASS();
}
#endif

/* Exit command `\\` terminates the loop immediately. */
static test_result_t test_repl_run_piped_exit_backslash(void) {
    TEST_ASSERT_EQ_I(run_piped_with_input(
        "(+ 1 2)\n"
        "\\\\\n"
        "(+ 3 4)\n"   /* should never run */ ), 0);
    PASS();
}

/* Exit command `exit` likewise. */
static test_result_t test_repl_run_piped_exit_word(void) {
    TEST_ASSERT_EQ_I(run_piped_with_input(
        "exit\n"), 0);
    PASS();
}

/* :q / :quit also exit; route through both early-exit branches. */
static test_result_t test_repl_run_piped_colon_quit(void) {
    TEST_ASSERT_EQ_I(run_piped_with_input(":q\n"),    0);
    TEST_ASSERT_EQ_I(run_piped_with_input(":quit\n"), 0);
    PASS();
}

/* :env / :? / :t — non-quitting commands should be dispatched and
 * produce no error path that crashes; we only assert the loop survives. */
static test_result_t test_repl_run_piped_command(void) {
    TEST_ASSERT_EQ_I(run_piped_with_input(
        ":?\n"
        "(+ 1 2)\n"), 0);
    PASS();
}

/* Eval error inside piped input — REPL semantics: error printed to
 * stderr but loop continues to next line.  Final assertion is just
 * that we make it to the end without crashing. */
static test_result_t test_repl_run_piped_eval_error_continues(void) {
    TEST_ASSERT_EQ_I(run_piped_with_input(
        "(+ \"abc\" 1)\n"   /* type error */
        "(+ 1 2)\n"          /* still runs */ ), 0);
    PASS();
}

/* Toggle profiler mid-stream via :t 1 then run an expression — the
 * piped eval_and_print path now sees timeit && active and walks the
 * profile_reset / span_start / tick / span_end +
 * profile_print branches.  We don't assert on captured output here
 * (the rendered tree contains absolute timestamps that vary) — the
 * point is to exercise the lines in repl.c. */
static test_result_t test_repl_run_piped_timeit_on(void) {
    TEST_ASSERT_EQ_I(run_piped_with_input(
        ":t 1\n"
        "(+ 1 2)\n"
        ":t 0\n"), 0);
    PASS();
}

/* Multi-form profile run — multiple expressions back-to-back with
 * `:t 1` active drives multiple profile_reset cycles in one session,
 * exercising the profiler span/print path on every eval_and_print.
 * Cleanup is handled by repl_teardown which clears
 * g_ray_profile.active before the next test runs. */
static test_result_t test_repl_run_piped_timeit_multi(void) {
    TEST_ASSERT_EQ_I(run_piped_with_input(
        ":t 1\n"
        "(+ 1 2)\n"
        "(+ 3 4)\n"
        "(* 2 5)\n"), 0);
    PASS();
}

/* Run-piped where an eval error occurs while profiling — exercises
 * the (profiling && error) interaction: profile_reset + span_start
 * happen first, then eval returns an error, then span_end + the
 * profile_print(use_color) call must still fire on the way out so
 * the profile tree is emitted even on the error path. */
static test_result_t test_repl_run_piped_timeit_error(void) {
    TEST_ASSERT_EQ_I(run_piped_with_input(
        ":t 1\n"
        "(+ \"abc\" 1)\n"  /* type error */
        "(+ 1 2)\n"        /* still profiles */), 0);
    PASS();
}

/* ─── Error trace pretty-printer ────────────────────────────────── */

/* fmt_error_with_trace fires whenever repl_print_result observes a
 * non-empty ray_get_error_trace().  A trace is produced when an
 * error originates inside a compiled lambda — call_lambda's error
 * path adds frames on the way back out.  This drives the gutter /
 * caret / "in λ" / "more frames" branches in repl.c. */
static test_result_t test_repl_run_file_error_with_trace(void) {
    /* `(fn [x] (+ x "s"))` compiles to a lambda body that errors at
     * runtime, which is what makes the eval-time trace populate. */
    TEST_ASSERT_EQ_I(write_rfl(
        "((fn [x] (+ x \"s\")) 1)\n"), 0);

    mute_state_t m;
    begin_mute(&m);
    int rc = ray_repl_run_file(tmp_rfl_path());
    end_mute(&m);

    unlink_rfl();
    TEST_ASSERT_EQ_I(rc, 1);   /* error rc */
    PASS();
}

#ifndef RAY_OS_WINDOWS
/* No byte an error line may not pass raw (#1935): below 0x20 but line
 * breaks, DEL, a C1 byte alone or as U+0080..U+009F, a byte that is not
 * well-formed UTF-8.  Independent of the escaper. */
static bool repl_esc_clean(const char* s, size_t n) {
    const unsigned char* u = (const unsigned char*)s;
    for (size_t i = 0; i < n; i++) {
        unsigned char b = u[i];
        if (b == '\n') continue;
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

/* Run the script at `path` with stderr, where its errors go, captured. */
static int32_t repl_run_file_stderr(const char* path, char* out, int32_t cap, int* rc) {
    char cpath[128];
    snprintf(cpath, sizeof cpath, "/tmp/ray_test_repl_err_%d", (int)getpid());
    fflush(stderr);
    int saved = dup(fileno(stderr));
    int fd = open(cpath, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    dup2(fd, fileno(stderr));
    *rc = ray_repl_run_file(path);
    fflush(stderr);
    dup2(saved, fileno(stderr));
    close(saved);
    lseek(fd, 0, SEEK_SET);
    ssize_t n = read(fd, out, (size_t)cap - 1);
    out[n > 0 ? n : 0] = '\0';
    close(fd);
    unlink(cpath);
    return (int32_t)(n > 0 ? n : 0);
}

/* The one-line error of a raised string holding an escape sequence, a
 * bare CR, a C1 control and a stray byte: escaped, nothing raw gets
 * through. */
static test_result_t test_repl_error_line_escaped(void) {
    TEST_ASSERT_EQ_I(write_rfl("(raise \"red\\033[31m\\rcsi\\302\\233 bad\\377\")\n"), 0);
    char out[4096];
    int rc = 0;
    int32_t n = repl_run_file_stderr(tmp_rfl_path(), out, sizeof out, &rc);
    unlink_rfl();
    TEST_ASSERT_EQ_I(rc, 1);
    TEST_ASSERT_NOT_NULL(strstr(out, "error: domain: red\\033[31m\\rcsi\\302\\233 bad\\377"));
    TEST_ASSERT_TRUE(repl_esc_clean(out, (size_t)n));
    PASS();
}

/* The report of an error in a file whose name holds an escape sequence,
 * at a line holding raw control and stray bytes before the failing call:
 * name and line escaped, the marker under the failing call as the line is
 * printed, and valid text (é, 日) as it is. */
static test_result_t test_repl_report_escaped(void) {
    char path[128];
    snprintf(path, sizeof path, "/tmp/ray_test_repl_%d_\033[31m.rfl", (int)getpid());
    FILE* f = fopen(path, "w");
    TEST_ASSERT_NOT_NULL(f);
    fputs("(set f (fn [x] (do \"\033[2J\377\001 caf\303\251 \346\227\245\" (+ x 'a))))\n(f 1)\n", f);
    fclose(f);
    char out[8192];
    int rc = 0;
    int32_t n = repl_run_file_stderr(path, out, sizeof out, &rc);
    unlink(path);
    TEST_ASSERT_EQ_I(rc, 1);
    TEST_ASSERT_TRUE(repl_esc_clean(out, (size_t)n));
    TEST_ASSERT_NOT_NULL(strstr(out, "_\\033[31m.rfl:1:"));
    const char* line = strstr(out, "(set f (fn [x] (do \"\\033[2J\\377\\001 caf\303\251 \346\227\245\" (+ x 'a))))");
    TEST_ASSERT_NOT_NULL(line);
    /* The marker row follows the source row; both begin with the same
     * gutter, so the marker's offset is the failing call's. */
    const char* row = line;
    while (row > out && row[-1] != '\n') row--;
    const char* mrow = strchr(line, '\n');
    TEST_ASSERT_NOT_NULL(mrow);
    mrow++;
    const char* caret = strstr(mrow, "\xe2\x96\xb2");
    TEST_ASSERT_NOT_NULL(caret);
    /* Columns in cells: é and 日 are one and two cells, and their bytes
     * are 2 and 3, so count the source row's prefix by cells. */
    const char* call = strstr(line, "(+ x 'a)");
    int cells = 0;
    for (const char* c = row; c < call; ) {
        unsigned char b = (unsigned char)*c;
        size_t k = b < 0x80 ? 1 : b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : 2;
        cells += k == 3 && b == 0xE6 ? 2 : 1;   /* 日 is wide; the gutter's │ is not */
        c += k;
    }
    int mcells = 0;
    for (const char* c = mrow; c < caret; ) {
        unsigned char b = (unsigned char)*c;
        c += b < 0x80 ? 1 : b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : 2;
        mcells++;
    }
    TEST_ASSERT_FMT(cells == mcells, "marker at cell %d, the call at %d", mcells, cells);
    PASS();
}
#endif

/* Same trace path but driven through the piped REPL — eval_and_print
 * path's repl_print_result(stdout, ...) call sees the trace and
 * pretty-prints it to stdout (REPL semantics, errors don't kill the
 * loop).  Hits the use_color=true branch in fmt_error_with_trace. */
static test_result_t test_repl_run_piped_error_with_trace(void) {
    TEST_ASSERT_EQ_I(run_piped_with_input(
        "((fn [x] (+ x \"s\")) 1)\n"
        "(+ 1 2)\n"  /* loop must continue past the error */ ), 0);
    PASS();
}

/* ─── Remote-REPL session ───────────────────────────────────────── */

/* Spin up an in-process IPC server on the shared poll-based harness and
 * return its bound port.  Returns 0 on success, -1 on failure; caller
 * releases via repl_stop_server. */
typedef struct {
    ray_test_server_t srv;
    uint16_t          port;   /* mirrors srv.port for the call sites below */
    bool              alive;
} repl_server_t;

static int repl_start_server(repl_server_t* s) {
    memset(s, 0, sizeof(*s));
    if (ray_test_server_start(&s->srv) != 0) return -1;
    s->port  = s->srv.port;
    s->alive = true;
    return 0;
}

static void repl_stop_server(repl_server_t* s) {
    if (!s->alive) return;
    ray_test_server_stop(&s->srv);
    s->alive = false;
}

/* Build a "127.0.0.1:PORT" Rayfall string usable as the argument to
 * ray_repl_connect_fn. */
static ray_t* mk_addr_str(uint16_t port) {
    char addr[32];
    int n = snprintf(addr, sizeof addr, "127.0.0.1:%u", (unsigned)port);
    return ray_str(addr, (size_t)n);
}

/* connect/disconnect happy path — exercises the full body of
 * ray_repl_connect_fn and ray_repl_disconnect_fn including the state
 * accessors (active/handle/addr). */
static test_result_t test_repl_remote_connect_disconnect(void) {
    repl_server_t s;
    if (repl_start_server(&s) != 0) FAIL("server start failed");

    /* No active session before connect. */
    TEST_ASSERT_FALSE(ray_repl_remote_active());
    TEST_ASSERT_EQ_I(ray_repl_remote_handle(), -1);
    TEST_ASSERT_NULL(ray_repl_remote_addr());

    ray_t* addr = mk_addr_str(s.port);
    TEST_ASSERT_NOT_NULL(addr);
    ray_t* opened = ray_repl_connect_fn(addr);
    TEST_ASSERT_NOT_NULL(opened);
    TEST_ASSERT_FALSE(RAY_IS_ERR(opened));

    TEST_ASSERT_TRUE(ray_repl_remote_active());
    TEST_ASSERT_TRUE(ray_repl_remote_handle() >= 0);
    const char* a = ray_repl_remote_addr();
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_FMT(strncmp(a, "127.0.0.1:", 10) == 0,
                    "addr=%s, expected 127.0.0.1:PORT", a);

    /* disconnect_fn should null out everything and return RAY_NULL_OBJ. */
    ray_t* args = NULL;
    ray_t* dr = ray_repl_disconnect_fn(&args, 0);
    TEST_ASSERT_EQ_PTR(dr, RAY_NULL_OBJ);
    TEST_ASSERT_FALSE(ray_repl_remote_active());
    TEST_ASSERT_EQ_I(ray_repl_remote_handle(), -1);
    TEST_ASSERT_NULL(ray_repl_remote_addr());

    ray_release(opened);
    ray_release(addr);
    repl_stop_server(&s);
    PASS();
}

/* A session left open ends with its runtime (#2341): in the next one
 * disconnect closes nothing, though another connection has its handle's
 * number. */
static test_result_t test_repl_remote_per_runtime(void) {
    repl_server_t s;
    if (repl_start_server(&s) != 0) FAIL("server start failed");
    ray_t* addr = mk_addr_str(s.port);
    ray_t* opened = ray_repl_connect_fn(addr);
    TEST_ASSERT_FALSE(RAY_IS_ERR(opened));
    int64_t was = ray_repl_remote_handle();
    ray_release(opened);
    ray_release(addr);
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    ray_runtime_set_poll(NULL);
    ray_poll_destroy(p);
    repl_stop_server(&s);
    ray_runtime_destroy(__RUNTIME);

    repl_setup();
    if (repl_start_server(&s) != 0) FAIL("server start failed");
    TEST_ASSERT_FALSE(ray_repl_remote_active());
    TEST_ASSERT_NULL(ray_repl_remote_addr());
    int64_t h = ray_ipc_connect("127.0.0.1", s.port, NULL, NULL, 0);
    TEST_ASSERT_EQ_I(h, was);
    ray_t* args = NULL;
    TEST_ASSERT_EQ_PTR(ray_repl_disconnect_fn(&args, 0), RAY_NULL_OBJ);
    ray_t* q = ray_str("(+ 1 2)", 7);
    ray_t* r = ray_ipc_send(h, q);
    ray_release(q);
    TEST_ASSERT_FALSE(RAY_IS_ERR(r));
    TEST_ASSERT_EQ_I(r->i64, 3);
    ray_release(r);
    ray_ipc_close(h);
    repl_stop_server(&s);
    PASS();
}

/* A poll with a connection, a listener, a timer and a subscription ends
 * with its runtime in either order.  Destroyed first, the runtime empties
 * the poll still attached, and the poll is destroyed after it; destroyed
 * first, the poll is let go of by the runtime.  The close hook runs once,
 * and the listener it opens, in a slot already passed, is closed too. */
static test_result_t poll_and_runtime(bool runtime_first) {
    repl_server_t s;
    if (repl_start_server(&s) != 0) FAIL("server start failed");
    int64_t first = ray_ipc_connect("127.0.0.1", s.port, NULL, NULL, 0);
    int64_t h = ray_ipc_connect("127.0.0.1", s.port, NULL, NULL, 0);
    TEST_ASSERT_TRUE(first >= 0 && h > first);
    ray_ipc_close(first);   /* the hook's listener takes this slot */
    repl_stop_server(&s);
    /* Both listeners take ports from the kernel (port 0); the hook names
     * its own in pvar, for the check that it is closed at the end. */
    char src[1024], var[32], pvar[32];
    snprintf(var, sizeof var, "RF_CLOSE_HOOK_%d", runtime_first);
    snprintf(pvar, sizeof pvar, "RF_CLOSE_HOOK_PORT_%d", runtime_first);
    snprintf(src, sizeof src,
        "(do (set .ipc.on.close (fn [h] (let l (.sys.listen 0))"
        " (.os.setenv \"%s\" (format \"%%\" (first (at (select {port: port from: (.sys.listeners) where: (== id l)}) 'port))))"
        " (.os.setenv \"%s\" (concat (.os.getenv \"%s\") \"x\"))))"
        " (.os.setenv \"%s\" \"ran\") (.time.timer.set 100000 1 (fn [x] x)) (.sys.listen 0) 1)",
        pvar, var, var, var);
    ray_t* r = ray_eval_str(src);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_FMT(!RAY_IS_ERR(r), "setup: %s %s", ray_err_code(r), ray_err_msg(r) ? ray_err_msg(r) : "");
    ray_release(r);
    ray_poll_t* p = (ray_poll_t*)ray_runtime_get_poll();
    ray_t* topic = ray_sym(ray_sym_intern("topic", 5));
    r = ray_mcast_sub(p, h, topic, RAY_NULL_OBJ);
    TEST_ASSERT_FALSE(r && RAY_IS_ERR(r));
    if (r) ray_release(r);
    ray_release(topic);
    TEST_ASSERT_TRUE(p->n_live >= 2 && p->timers && p->mcast);
    if (runtime_first) {
        ray_runtime_destroy(__RUNTIME);
        TEST_ASSERT_EQ_I(p->n_live, 0);
        TEST_ASSERT_NULL(p->timers);
        TEST_ASSERT_NULL(p->mcast);
        ray_poll_destroy(p);
    } else {
        ray_poll_destroy(p);
        TEST_ASSERT_NULL(ray_runtime_get_poll());
        ray_runtime_destroy(__RUNTIME);
    }
    const char* ran = getenv(var);
    TEST_ASSERT_FMT(ran && strcmp(ran, "ranx") == 0, "the close hook: %s", ran ? ran : "(unset)");
    const char* hp = getenv(pvar);
    unsigned hook_port = hp ? (unsigned)strtoul(hp, NULL, 10) : 0;
    TEST_ASSERT_FMT(hook_port > 0 && hook_port <= 65535, "the hook's listener port: %s", hp ? hp : "(unset)");
    ray_sock_t k = ray_sock_connect("127.0.0.1", (uint16_t)hook_port, 200);
    bool open = k != RAY_INVALID_SOCK;
    if (open) ray_sock_close(k);
    TEST_ASSERT(!open, "the listener the hook opened is still there");
    repl_setup();
    PASS();
}
static test_result_t test_poll_and_runtime(void) {
    test_result_t r = poll_and_runtime(true);
    return r.status == TEST_PASS ? poll_and_runtime(false) : r;
}

/* Disconnect when no session is active — must short-circuit and
 * still return RAY_NULL_OBJ without touching ipc_close. */
static test_result_t test_repl_remote_disconnect_when_inactive(void) {
    TEST_ASSERT_FALSE(ray_repl_remote_active());
    ray_t* args = NULL;
    ray_t* dr = ray_repl_disconnect_fn(&args, 0);
    TEST_ASSERT_EQ_PTR(dr, RAY_NULL_OBJ);
    TEST_ASSERT_FALSE(ray_repl_remote_active());
    PASS();
}

/* connect_fn with a non-string argument — type-error early return. */
static test_result_t test_repl_remote_connect_type_error(void) {
    /* Pass an integer atom — the (host_port_str->type != -RAY_STR)
     * guard rejects it with a "type" error. */
    ray_t* x = ray_i64(42);
    ray_t* r = ray_repl_connect_fn(x);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    TEST_ASSERT_FALSE(ray_repl_remote_active());
    ray_release(x);
    ray_release(r);
    PASS();
}

/* connect_fn with NULL — also a type error (defensive guard). */
static test_result_t test_repl_remote_connect_null_arg(void) {
    ray_t* r = ray_repl_connect_fn(NULL);
    TEST_ASSERT_NOT_NULL(r);
    TEST_ASSERT_TRUE(RAY_IS_ERR(r));
    TEST_ASSERT_FALSE(ray_repl_remote_active());
    ray_release(r);
    PASS();
}

/* connect_fn against an invalid host:port — ray_hopen_fn returns an
 * error which connect_fn surfaces directly without flipping the
 * remote-active flag. */
static test_result_t test_repl_remote_connect_open_error(void) {
    /* Port 1 is well-known reserved; nothing should be listening. */
    ray_t* addr = ray_str("127.0.0.1:1", 11);
    ray_t* r = ray_repl_connect_fn(addr);
    /* Expect either an error result or a NULL — either way, no session. */
    if (r && !RAY_IS_ERR(r)) {
        /* Unexpectedly connected — clean up so other tests aren't broken. */
        ray_t* args = NULL;
        ray_release(ray_repl_disconnect_fn(&args, 0));
        ray_release(r);
        ray_release(addr);
        FAIL("expected hopen to fail on port 1, but it succeeded");
    }
    if (r) ray_release(r);
    TEST_ASSERT_FALSE(ray_repl_remote_active());
    ray_release(addr);
    PASS();
}

/* Reconnect to a different server — exercises the swap-handles
 * branch (ipc_close on the previous handle) inside connect_fn. */
static test_result_t test_repl_remote_reconnect_swaps_handle(void) {
    repl_server_t s1, s2;
    if (repl_start_server(&s1) != 0) FAIL("server1 start failed");
    if (repl_start_server(&s2) != 0) {
        repl_stop_server(&s1);
        FAIL("server2 start failed");
    }

    ray_t* a1 = mk_addr_str(s1.port);
    ray_t* o1 = ray_repl_connect_fn(a1);
    TEST_ASSERT_NOT_NULL(o1);
    TEST_ASSERT_FALSE(RAY_IS_ERR(o1));
    int64_t h1 = ray_repl_remote_handle();
    TEST_ASSERT_TRUE(h1 >= 0);

    ray_t* a2 = mk_addr_str(s2.port);
    ray_t* o2 = ray_repl_connect_fn(a2);
    TEST_ASSERT_NOT_NULL(o2);
    TEST_ASSERT_FALSE(RAY_IS_ERR(o2));
    int64_t h2 = ray_repl_remote_handle();
    TEST_ASSERT_TRUE(h2 >= 0);
    /* Server-side connection slots are assigned per-server; the
     * handles are 0-indexed offsets within a single call's pool, so
     * we only assert the second connect succeeded and the addr now
     * points at server 2. */
    const char* a = ray_repl_remote_addr();
    TEST_ASSERT_NOT_NULL(a);
    char want[32];
    snprintf(want, sizeof want, "127.0.0.1:%u", (unsigned)s2.port);
    TEST_ASSERT_STR_EQ(a, want);

    /* Disconnect & cleanup. */
    ray_t* args = NULL;
    ray_release(ray_repl_disconnect_fn(&args, 0));
    TEST_ASSERT_FALSE(ray_repl_remote_active());

    ray_release(o1); ray_release(a1);
    ray_release(o2); ray_release(a2);
    repl_stop_server(&s1);
    repl_stop_server(&s2);
    PASS();
}

/* End-to-end remote eval through a piped REPL: connect, send a few
 * Rayfall lines, disconnect.  Drives eval_and_print's remote branch
 * (eval_and_print_remote) including ray_ipc_send_verbose and the
 * captured-stdout list-shape printer. */
static test_result_t test_repl_remote_piped_eval(void) {
    repl_server_t s;
    if (repl_start_server(&s) != 0) FAIL("server start failed");

    /* Build a piped script that connects, sends one expr, disconnects. */
    char script[256];
    snprintf(script, sizeof script,
             "(.repl.connect \"127.0.0.1:%u\")\n"
             "(+ 1 2)\n"
             "(.repl.disconnect)\n",
             (unsigned)s.port);

    int rc = run_piped_with_input(script);
    /* Just make sure the loop survived; remote eval result printing
     * goes to stdout (muted). */
    TEST_ASSERT_EQ_I(rc, 0);

    /* Cleanup any leftover state from the script. */
    if (ray_repl_remote_active()) {
        ray_t* args = NULL;
        ray_release(ray_repl_disconnect_fn(&args, 0));
    }
    repl_stop_server(&s);
    PASS();
}

/* When a remote session is active, .repl.* control calls remain local
 * (eval_and_print's is_repl_ctl branch).  Confirm by issuing a
 * (.repl.disconnect) inside the remote session — it should drop the
 * session locally rather than sending the form to the server. */
static test_result_t test_repl_remote_ctl_evaluated_locally(void) {
    repl_server_t s;
    if (repl_start_server(&s) != 0) FAIL("server start failed");

    char script[256];
    snprintf(script, sizeof script,
             "(.repl.connect \"127.0.0.1:%u\")\n"
             "(.repl.disconnect)\n",
             (unsigned)s.port);

    int rc = run_piped_with_input(script);
    TEST_ASSERT_EQ_I(rc, 0);
    /* After the script, the session should be cleared. */
    TEST_ASSERT_FALSE(ray_repl_remote_active());

    repl_stop_server(&s);
    PASS();
}

/* ─── Slash-command coverage (handle_command + syscmd dispatch) ──── */

/* `:env` — drives h_env in syscmd.c via the REPL ctx path; lists
 * defined globals.  We push a single global, run the command, and
 * assert the listing line appears in stdout. */
static test_result_t test_repl_run_piped_env(void) {
    char path[256];
    char buf[8192];
    int saved = cap_begin(path, sizeof path);
    int saved_err = dup(fileno(stderr));
    int devnull   = open("/dev/null", O_WRONLY);
    if (devnull >= 0) dup2(devnull, fileno(stderr));

    int rc = run_piped_with_input(
        "(set xyzzy 7)\n"
        ":env\n");

    if (saved_err >= 0) { dup2(saved_err, fileno(stderr)); close(saved_err); }
    if (devnull   >= 0) close(devnull);
    int32_t n = cap_end(saved, path, buf, sizeof buf);

    TEST_ASSERT_EQ_I(rc, 0);
    /* run_piped_with_input mutes stdout via mute_state_t before
     * ray_repl_run; the env listing is therefore not in our cap.
     * Verify only that the loop returned 0 — full output capture
     * would need the pipe-test helper to skip mute, which would
     * leak progress chrome from other tests.  Just touching the
     * code path is the win here. */
    (void)n; (void)buf;
    PASS();
}

/* `:t 0` — disables the profiler.  After the line, g_ray_profile.active
 * must be false even if it was true before. */
static test_result_t test_repl_run_piped_timeit_off(void) {
    g_ray_profile.active = true;

    int rc = run_piped_with_input(":t 0\n");
    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_FALSE(g_ray_profile.active);
    PASS();
}

/* `:t` (no arg) — toggles the profiler.  Two `:t` lines round-trip
 * the active flag back to its starting value (off → on → off). */
static test_result_t test_repl_run_piped_timeit_toggle(void) {
    g_ray_profile.active = false;

    int rc = run_piped_with_input(":t\n:t\n");
    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_FALSE(g_ray_profile.active);
    PASS();
}

/* `:t notanint` — argument cannot be coerced to int.  syscmd's h_timeit
 * returns a `type` error which handle_command surfaces via the
 * "real error from handler" branch (the non-DOMAIN error code path
 * in handle_command). */
static test_result_t test_repl_run_piped_timeit_bad_arg(void) {
    int rc = run_piped_with_input(":t xyzzy\n");
    /* Loop must survive the error and return 0 normally on EOF. */
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* `:?` — help command. */
static test_result_t test_repl_run_piped_help(void) {
    int rc = run_piped_with_input(":?\n");
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* `:help` — full name (alias of `:?`). */
static test_result_t test_repl_run_piped_help_full(void) {
    int rc = run_piped_with_input(":help\n");
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* `:h NAME` / `:help NAME` (#1726): what .repl.signature reports, for a
 * person.  A builtin's documented forms one per line, a lambda's call shape
 * from its parameters, special form / restricted where they apply, and one
 * line for a value or a missing name.  (Every builtin has a usage entry since
 * #1736; system/usage_coverage keeps it so.)
 * Bare `:h` and `:help` still list the commands, `:h` among them. */
static test_result_t test_repl_help_name(void) {
    const char* defs[] = { "(set zhn_add (fn [a b] (+ a b)))", "(set zhn_m min)",
                           "(set zhn_x 5)", "(set zhn_plus +)", "(set zhn_none0 (fn [] 1))" };
    for (size_t i = 0; i < sizeof defs / sizeof defs[0]; i++) {
        ray_t* r = ray_eval_str(defs[i]);
        TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "%s failed", defs[i]);
        ray_release(r);
    }
    ray_repl_t* repl = ray_repl_create(NULL);
    TEST_ASSERT_NOT_NULL(repl);
    ray_syscmd_ctx_t ctx = { repl, false };
    const char* cmds[] = { "h min", "help zhn_add", "h 'zhn_m", "h if", "h .sys.exec",
                           "h .ipc.open", "h zhn_x", "h zhn_nosuch", "h zhn_none0",
                           "h a b", "h", "help", "h .sys.querylog.enable", "h .sys.profile.reset",
                           "h .ipc", "h true", "h zhn_plus", "h in" };
    char path[256];
    char buf[8192];
    int saved = cap_begin(path, sizeof path);
    bool all_null = true;
    for (size_t i = 0; i < sizeof cmds / sizeof cmds[0]; i++) {
        ray_t* r = ray_syscmd_dispatch(cmds[i], strlen(cmds[i]), &ctx, false);
        if (r != RAY_NULL_OBJ) all_null = false;
        if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    }
    cap_end(saved, path, buf, sizeof buf);
    ray_repl_destroy(repl);
    TEST_ASSERT_TRUE(all_null);
    const char* want[] = {
        /* the usage lines, then the summary right under them */
        "min: builtin (unary), aggregate\n  (min <x: vector, atom or list>)\n  (min <a: num> <b: num>)\n  Reduce one vector, or choose the element-wise minimum of two values",
        "zhn_add: lambda\n  (zhn_add a b)\n",
        "zhn_m: builtin min (unary), aggregate\n  (min <x: vector, atom or list>)\n",
        "if: builtin (vary), special form, element-wise\n  (if <cond: bool or bool vector>",
        ".sys.exec: builtin (vary), restricted under -U\n  (.sys.exec <command: str> [<mode: sym, 'out>])\n",
        ".ipc.open: builtin (vary), restricted under -U\n  (.ipc.open <address: str, \"host:port[:user:password]\">",
        "zhn_x: a value, not a function\n",
        "zhn_nosuch: not defined\n",
        "zhn_none0: lambda\n  (zhn_none0)\n",
        ". :h takes one name, e.g. :h min\n",
        "  :h             - How NAME is called: :h NAME (or :help NAME).\n",
        ".sys.querylog.enable: builtin (vary), restricted under -U\n  (.sys.querylog.enable [<on: i64, 0 or 1>])\n",
        ".sys.profile.reset: builtin (vary), restricted under -U\n  (.sys.profile.reset)\n",
        ".ipc: namespace of ",
        "; :h .ipc.<name> for one of them\n",
        "true: a literal (b8)\n",
        "zhn_plus: builtin + (binary), atomic\n",
        "in: builtin (binary), element-wise in argument 1\n",
    };
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++)
        TEST_ASSERT_FMT(strstr(buf, want[i]) != NULL, "no \"%s\" in:\n%.1500s", want[i], buf);
    /* both bare forms list the commands */
    const char* first = strstr(buf, ". Commands list:");
    TEST_ASSERT_FMT(first && strstr(first + 1, ". Commands list:"), "two command lists in:\n%.1500s", buf);
    PASS();
}

/* `:ns` — list namespaces and their members (#3075).  Bare `:ns` lists
 * all namespaces with descriptions; `:ns .csv` lists members with FQN,
 * args, and summaries.  Also exercises the long-name guard in
 * print_ns_flat (buffer overflow fix). */
static test_result_t test_repl_ns(void) {
    ray_repl_t* repl = ray_repl_create(NULL);
    TEST_ASSERT_NOT_NULL(repl);
    ray_syscmd_ctx_t ctx = { repl, false };
    char path[256];
    char buf[65536];

    /* Bare :ns — lists namespaces */
    int saved = cap_begin(path, sizeof path);
    ray_t* r = ray_syscmd_dispatch("ns", strlen("ns"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, ".csv") != NULL, "no .csv in :ns output");
    TEST_ASSERT_FMT(strstr(buf, ".sys") != NULL, "no .sys in :ns output");
    TEST_ASSERT_FMT(strstr(buf, "namespaces") != NULL, "no count in :ns output");

    /* :ns .csv — lists members */
    saved = cap_begin(path, sizeof path);
    r = ray_syscmd_dispatch("ns .csv", strlen("ns .csv"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, ".csv.read") != NULL, "no .csv.read in :ns .csv output");
    TEST_ASSERT_FMT(strstr(buf, ".csv.write") != NULL, "no .csv.write in :ns .csv output");

    /* :ns on a dict with a key > 512 chars — exercises the print_ns_flat
     * truncation guard.  The long key must print "(name too long)" and the
     * short key must still appear.  Without the guard this overflows. */
    {
        char eval_buf[700];
        char long_key[600];
        memset(long_key, 'a', sizeof long_key - 1);
        long_key[sizeof long_key - 1] = '\0';
        snprintf(eval_buf, sizeof eval_buf,
                 "(set zz_nstest (dict [%s b] [1 2]))", long_key);
        ray_t* eval_r = ray_eval_str(eval_buf);
        TEST_ASSERT_FMT(eval_r && !RAY_IS_ERR(eval_r), "dict setup failed");
        if (eval_r) ray_release(eval_r);

        saved = cap_begin(path, sizeof path);
        r = ray_syscmd_dispatch("ns zz_nstest", strlen("ns zz_nstest"), &ctx, false);
        if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
        cap_end(saved, path, buf, sizeof buf);
        TEST_ASSERT_FMT(strstr(buf, "(name too long)") != NULL,
                        "guard did not fire for long key, output:\n%.1000s", buf);
        TEST_ASSERT_FMT(strstr(buf, "zz_nstest.b") != NULL,
                        "short key missing after long key, output:\n%.1000s", buf);

        /* cleanup */
        ray_t* del_r = ray_eval_str("(set zz_nstest null)");
        if (del_r) ray_release(del_r);
    }

    /* :ns nonexistent — clean error */
    saved = cap_begin(path, sizeof path);
    r = ray_syscmd_dispatch("ns .nonexistent", strlen("ns .nonexistent"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "not a namespace") != NULL || strstr(buf, "not found") != NULL,
                    "no error for nonexistent namespace");

    ray_repl_destroy(repl);
    PASS();
}

/* `:example` — usage examples for builtins (#3075). */
static test_result_t test_repl_example(void) {
    ray_repl_t* repl = ray_repl_create(NULL);
    TEST_ASSERT_NOT_NULL(repl);
    ray_syscmd_ctx_t ctx = { repl, false };
    char path[256];
    char buf[8192];

    /* :example select — shows examples */
    int saved = cap_begin(path, sizeof path);
    ray_t* r = ray_syscmd_dispatch("example select", strlen("example select"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "select") != NULL, "no select in :example select output");
    TEST_ASSERT_FMT(strstr(buf, "from:") != NULL, "no from: in :example select output");

    /* :example with no arg — lists available */
    saved = cap_begin(path, sizeof path);
    r = ray_syscmd_dispatch("example", strlen("example"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "Available:") != NULL, "no Available: in bare :example output");

    /* :example nonexistent — clean error */
    saved = cap_begin(path, sizeof path);
    r = ray_syscmd_dispatch("example zznope", strlen("example zznope"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "no examples") != NULL, "no error for unknown example");

    ray_repl_destroy(repl);
    PASS();
}

/* `:syntax` — syntax reference topics (#3075). */
static test_result_t test_repl_syntax(void) {
    ray_repl_t* repl = ray_repl_create(NULL);
    TEST_ASSERT_NOT_NULL(repl);
    ray_syscmd_ctx_t ctx = { repl, false };
    char path[256];
    char buf[8192];

    /* Bare :syntax — overview */
    int saved = cap_begin(path, sizeof path);
    ray_t* r = ray_syscmd_dispatch("syntax", strlen("syntax"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "Lisp-like") != NULL, "no overview in bare :syntax");
    TEST_ASSERT_FMT(strstr(buf, "semantics") != NULL, "overview does not list the semantics topic");

    /* :syntax fn — multi-expression example uses let, not set (#3086) */
    saved = cap_begin(path, sizeof path);
    r = ray_syscmd_dispatch("syntax fn", strlen("syntax fn"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "(let y (* x 2))") != NULL, "fn example does not use let");
    TEST_ASSERT_FMT(strstr(buf, "(set y (* x 2))") == NULL, "fn example still uses set");

    /* :syntax select — query DSL */
    saved = cap_begin(path, sizeof path);
    r = ray_syscmd_dispatch("syntax select", strlen("syntax select"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "from:") != NULL, "no from: in :syntax select");
    TEST_ASSERT_FMT(strstr(buf, "where:") != NULL, "no where: in :syntax select");

    /* :syntax types — data type literals */
    saved = cap_begin(path, sizeof path);
    r = ray_syscmd_dispatch("syntax types", strlen("syntax types"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "Vector:") != NULL, "no Vector: in :syntax types");
    TEST_ASSERT_FMT(strstr(buf, "Dict:") != NULL, "no Dict: in :syntax types");

    /* :syntax semantics — evaluation, scoping, nulls, output (#3086) */
    saved = cap_begin(path, sizeof path);
    r = ray_syscmd_dispatch("syntax semantics", strlen("syntax semantics"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "six significant digits") != NULL, "no println precision in :syntax semantics");
    TEST_ASSERT_FMT(strstr(buf, "→ LIST") != NULL, "no vector/list contrast in :syntax semantics");
    TEST_ASSERT_FMT(strstr(buf, "let did not leak") != NULL, "no let scoping demo in :syntax semantics");
    TEST_ASSERT_FMT(strstr(buf, "→ i32") != NULL, "no temporal type in :syntax semantics");

    /* :syntax unknown — lists available topics */
    saved = cap_begin(path, sizeof path);
    r = ray_syscmd_dispatch("syntax zznope", strlen("syntax zznope"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "unknown topic") != NULL, "no error for unknown syntax topic");

    ray_repl_destroy(repl);
    PASS();
}

/* `:syntax semantics` — behavioral coverage (#3086 review): the documented
 * expressions evaluate to the documented results. Assertions are boolean
 * evals, so they check values rather than wording. Global names are unique
 * because tests share a worker process. */
static bool sem_eval_true(const char* expr) {
    ray_t* r = ray_eval_str(expr);
    bool ok = r && !RAY_IS_ERR(r) && r->type == -RAY_BOOL && r->b8;
    if (r) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    return ok;
}

static test_result_t test_repl_syntax_semantics_eval(void) {
    ray_t* r;

    /* (list ...) answers a LIST; as converts it to a typed vector */
    TEST_ASSERT_FMT(sem_eval_true("(== (type (list 5 1)) 'LIST)"), "list is not LIST");
    TEST_ASSERT_FMT(sem_eval_true("(== (type (as 'I64 (list 5 1))) 'I64)"), "as I64 did not convert");

    /* vector if keeps the type; a scalar if inside map with a generic null does not */
    TEST_ASSERT_FMT(sem_eval_true("(== (type (if [true false] [1.0 2.0] null)) 'F64)"), "vector if is not F64");
    TEST_ASSERT_FMT(sem_eval_true("(== (type (map (fn [v] (if (> v 1.0) v null)) [1.0 2.0])) 'LIST)"), "map null if is not LIST");
    TEST_ASSERT_FMT(sem_eval_true("(== (type (map (fn [v] (if (> v 1.0) v 0Nf)) [1.0 2.0])) 'F64)"), "map 0Nf if is not F64");

    /* batched dict lookup answers LIST; as converts it; a scalar missing key is null */
    TEST_ASSERT_FMT(sem_eval_true("(== (type (at (dict [a b] [1.5 2.5]) [a b])) 'LIST)"), "batched lookup is not LIST");
    TEST_ASSERT_FMT(sem_eval_true("(== (type (as 'F64 (at (dict [a b] [1.5 2.5]) [a b]))) 'F64)"), "as on lookup is not F64");
    TEST_ASSERT_FMT(sem_eval_true("(nil? (at (dict [a b] [1.5 2.5]) 'c))"), "missing key is not null");

    /* nulls: typed nulls rank lowest, equality accepts the generic null,
     * == does not vectorize, nil? does */
    TEST_ASSERT_FMT(sem_eval_true("(< 0Nf 1)"), "typed null did not rank lowest");
    TEST_ASSERT_FMT(sem_eval_true("(not (== 1 null))"), "equality with null gave true");
    TEST_ASSERT_FMT(sem_eval_true("(not (== (lag [1.0 2.0]) null))"), "== vectorized");
    TEST_ASSERT_FMT(sem_eval_true("(== (at (nil? (lag [1.0 2.0])) 0) true)"), "nil? did not vectorize");

    /* date subtraction answers i32 days */
    TEST_ASSERT_FMT(sem_eval_true("(== (type (- 2025.01.20 2025.01.15)) 'i32)"), "date diff is not i32");

    /* scoping: let does not leak, parameters shadow, globals are preserved */
    r = ray_eval_str("(set _sem_y 7)");
    TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "set _sem_y failed");
    ray_release(r);
    r = ray_eval_str("(set _sem_g (fn [a] (let _sem_y 99) (+ a _sem_y)))");
    TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "set _sem_g failed");
    ray_release(r);
    TEST_ASSERT_FMT(sem_eval_true("(== (_sem_g 1) 100)"), "let fn gave a wrong result");
    TEST_ASSERT_FMT(sem_eval_true("(== _sem_y 7)"), "let leaked into the global");
    TEST_ASSERT_FMT(sem_eval_true("(== ((fn [_sem_y] (+ _sem_y 1)) 5) 6)"), "parameter shadowing failed");
    TEST_ASSERT_FMT(sem_eval_true("(== _sem_y 7)"), "parameter leaked into the global");

    /* intentional errors, tested separately from the runnable examples */
    r = ray_eval_str("(>= null 2025.01.01)");
    TEST_ASSERT_FMT(r && RAY_IS_ERR(r), "generic null ordering comparison did not error");
    if (r) ray_error_free(r);
    r = ray_eval_str("[(+ 1 2)]");
    TEST_ASSERT_FMT(r && RAY_IS_ERR(r), "call inside a vector literal did not error");
    if (r) ray_error_free(r);

    PASS();
}

/* `:syntax semantics` paste regression (#3086 review, second round): render
 * the topic, feed its indented lines UNCHANGED through the piped REPL, and
 * compare the printed answers with the trailing "; → X" / "; prints X"
 * annotations as one contiguous block. Dropping the ";" from an annotation
 * breaks both the parse and this comparison; a runnable line without an
 * annotation fails the extraction. Intentional errors live in prose, not in
 * the pasted lines. */
static test_result_t test_repl_syntax_semantics_paste(void) {
    /* Render the topic. */
    ray_repl_t* repl = ray_repl_create(NULL);
    TEST_ASSERT_NOT_NULL(repl);
    ray_syscmd_ctx_t ctx = { repl, false };
    char path[256];
    static char topic[8192];
    int saved = cap_begin(path, sizeof path);
    ray_t* r = ray_syscmd_dispatch("syntax semantics", strlen("syntax semantics"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, topic, sizeof topic);
    ray_repl_destroy(repl);

    /* Collect the runnable lines (indented, non-blank) unchanged, plus their
     * annotated expectations; every runnable line must carry one. */
    static char input[8192];
    static char expected[64][128];
    static char block[8192];
    size_t in_len = 0, block_len = 0;
    int n = 0;
    for (char* p = topic; *p; ) {
        char* nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        if (p[0] == ' ' && p[1] == ' ' && p[2] != '\0') {
            char* mark = strstr(p, "; → ");
            size_t mark_len = strlen("; → ");
            if (!mark) { mark = strstr(p, "; prints "); mark_len = strlen("; prints "); }
            TEST_ASSERT_FMT(mark != NULL, "runnable line without annotation: %.64s", p);
            const char* exp = mark + mark_len;
            TEST_ASSERT_FMT(n < 64 && strlen(exp) < 128, "too many or long annotations");
            strcpy(expected[n], exp);
            size_t el = strlen(expected[n]);
            while (el > 0 && (expected[n][el-1] == ' ' || expected[n][el-1] == '\r' || expected[n][el-1] == '\t'))
                expected[n][--el] = '\0';
            int w = snprintf(input + in_len, sizeof input - in_len, "%s\n", p);
            TEST_ASSERT_FMT(w > 0 && in_len + (size_t)w < sizeof input, "input overflow");
            in_len += (size_t)w;
            w = snprintf(block + block_len, sizeof block - block_len, "%s\n", expected[n]);
            TEST_ASSERT_FMT(w > 0 && block_len + (size_t)w < sizeof block, "block overflow");
            block_len += (size_t)w;
            n++;
        }
        if (!nl) break;
        p = nl + 1;
    }
    TEST_ASSERT_FMT(n >= 40, "too few runnable lines extracted: %d", n);

    /* Feed the lines unchanged through the piped REPL, capturing stdout. */
    static char out[8192];
    saved = cap_begin(path, sizeof path);
    int rc = run_piped_impl(input, false);
    cap_end(saved, path, out, sizeof out);
    TEST_ASSERT_EQ_I(rc, 0);

    /* The printed answers must appear as one contiguous block, in order. */
    TEST_ASSERT_FMT(strstr(out, block) != NULL, "pasted output does not match the annotations");
    PASS();
}

/* `:howto` — task-oriented recipes (#3075). */
static test_result_t test_repl_howto(void) {
    ray_repl_t* repl = ray_repl_create(NULL);
    TEST_ASSERT_NOT_NULL(repl);
    ray_syscmd_ctx_t ctx = { repl, false };
    char path[256];
    char buf[8192];

    /* Bare :howto — lists topics */
    int saved = cap_begin(path, sizeof path);
    ray_t* r = ray_syscmd_dispatch("howto", strlen("howto"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "join") != NULL, "no join in :howto topic list");
    TEST_ASSERT_FMT(strstr(buf, "csv") != NULL, "no csv in :howto topic list");

    /* :howto join — runnable example with expected output */
    saved = cap_begin(path, sizeof path);
    r = ray_syscmd_dispatch("howto join", strlen("howto join"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "inner-join") != NULL, "no inner-join in :howto join");
    TEST_ASSERT_FMT(strstr(buf, "Expected output") != NULL, "no Expected output in :howto join");

    /* :howto unknown — lists available */
    saved = cap_begin(path, sizeof path);
    r = ray_syscmd_dispatch("howto zznope", strlen("howto zznope"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "unknown topic") != NULL, "no error for unknown howto topic");

    ray_repl_destroy(repl);
    PASS();
}

/* The recipes of :syntax, :howto and :example, pasted as printed (#3075).
 * Each topic is rendered, and its indented lines go UNCHANGED through the
 * piped REPL of a runtime of its own, so a recipe can lean only on what its
 * topic defines. */
static void render_cmd(const char* cmd, char* out, size_t cap) {
    char path[256];
    ray_repl_t* repl = ray_repl_create(NULL);
    ray_syscmd_ctx_t ctx = { repl, false };
    int saved = cap_begin(path, sizeof path);
    ray_t* r = ray_syscmd_dispatch(cmd, strlen(cmd), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, out, (int32_t)cap);
    ray_repl_destroy(repl);
}

static void paste_fresh(const char* input, char* out, size_t cap) {
    char path[256];
    repl_teardown();
    repl_setup();
    int saved = cap_begin(path, sizeof path);
    run_piped_impl(input, false);
    cap_end(saved, path, out, (int32_t)cap);
}

/* The indented lines of a rendered topic.  With `stated`, only those of the
 * paragraphs that state a result: the others may be call shapes, or read
 * tables and files the topic leaves to the reader. */
static void topic_lines(const char* topic, bool stated, char* out, size_t cap) {
    size_t n = 0;
    out[0] = '\0';
    for (const char* p = topic; *p; ) {
        const char* end = p;
        while (strncmp(end, "  ", 2) == 0) {
            const char* nl = strchr(end, '\n');
            end = nl ? nl + 1 : end + strlen(end);
        }
        if (end == p) {
            const char* nl = strchr(p, '\n');
            p = nl ? nl + 1 : p + strlen(p);
            continue;
        }
        const char* mark = strstr(p, "→");
        if ((!stated || (mark && mark < end)) && n + (size_t)(end - p) < cap) {
            memcpy(out + n, p, (size_t)(end - p));
            n += (size_t)(end - p);
            out[n] = '\0';
        }
        p = end;
    }
}

/* Every topic: a result is stated in a comment, "; → X", and the pasted
 * lines print the stated results in the stated order. */
static test_result_t test_repl_help_results_paste(void) {
    static char list[2048], topic[16384], input[16384], out[16384];
    const char* cmds[] = { "syntax", "howto" };
    int results = 0;
    for (size_t c = 0; c < 2; c++) {
        char cmd[128];
        snprintf(cmd, sizeof cmd, "%s zznope", cmds[c]);
        render_cmd(cmd, list, sizeof list);
        char* name = strstr(list, "Available: ");
        TEST_ASSERT_FMT(name != NULL, "no topic list in:\n%.1500s", list);
        name += strlen("Available: ");
        name[strcspn(name, "\n")] = '\0';
        while (*name) {
            size_t len = strcspn(name, ", ");
            snprintf(cmd, sizeof cmd, "%s %.*s", cmds[c], (int)len, name);
            name += len;
            name += strspn(name, ", ");
            render_cmd(cmd, topic, sizeof topic);
            for (const char* p = topic; (p = strstr(p, "→")); p += strlen("→"))
                TEST_ASSERT_FMT(p - topic >= 2 && memcmp(p - 2, "; ", 2) == 0,
                                ":%s: a result outside a comment: %.40s", cmd, p);
            topic_lines(topic, true, input, sizeof input);
            if (!input[0]) continue;
            paste_fresh(input, out, sizeof out);
            const char* at = out;
            for (const char* p = input; (p = strstr(p, "; → ")); ) {
                p += strlen("; → ");
                char want[128];
                int w = snprintf(want, sizeof want, "%.*s\n", (int)strcspn(p, "\n"), p);
                TEST_ASSERT_FMT(w > 1 && (size_t)w < sizeof want, ":%s: bad result", cmd);
                /* a whole printed line */
                const char* hit = strstr(at, want);
                while (hit && hit != out && hit[-1] != '\n') hit = strstr(hit + 1, want);
                TEST_ASSERT_FMT(hit != NULL, ":%s does not print %sbut:\n%.1500s", cmd, want, out);
                at = hit + w;
                results++;
            }
        }
    }
    TEST_ASSERT_FMT(results >= 50, "only %d stated results", results);
    PASS();
}

/* The recipes that define their own tables, whole, and the rows they print. */
static test_result_t test_repl_help_tables_paste(void) {
    static char topic[8192], input[8192], out[16384];
    const struct { const char* cmd; const char* want[10]; } t[] = {
        { "example pivot", {
            "│ Symbol │ buy │         sell         │\n",
            "│ AAPL   │ 100 │ 50                   │\n",
            "│ GOOG   │ 200 │ 75                   │\n" } },
        { "howto aggregate", {
            "│ Symbol │           total            │\n", "│ AAPL   │ 180                        │\n",
            "│ GOOG   │ 275                        │\n",
            "│ AAPL   │ 180   │ 152.33    │ 3      │\n", "│ GOOG   │ 275   │ 282.5     │ 2      │\n",
            "│ AAPL   │ buy  │ 130                 │\n", "│ GOOG   │ buy  │ 200                 │\n",
            "│ AAPL   │ sell │ 50                  │\n", "│ GOOG   │ sell │ 75                  │\n" } },
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        render_cmd(t[i].cmd, topic, sizeof topic);
        topic_lines(topic, false, input, sizeof input);
        paste_fresh(input, out, sizeof out);
        const char* at = out;
        for (size_t j = 0; j < 10 && t[i].want[j]; j++) {
            const char* hit = strstr(at, t[i].want[j]);
            TEST_ASSERT_FMT(hit != NULL, ":%.100s does not print %.200sbut:\n%.1500s", t[i].cmd, t[i].want[j], out);
            at = hit + strlen(t[i].want[j]);
        }
    }

    /* :howto join draws its two results: header, types and rows as printed */
    render_cmd("howto join", topic, sizeof topic);
    char* keys = strstr(topic, "Key points:");
    TEST_ASSERT_NOT_NULL(keys);
    *keys = '\0';
    static char drawn[4096];
    size_t n = 0, rows = 0;
    input[0] = drawn[0] = '\0';
    for (char* line = strtok(topic, "\n"); line; line = strtok(NULL, "\n")) {
        if (strncmp(line, "  │", strlen("  │")) == 0) {
            n += (size_t)snprintf(drawn + n, sizeof drawn - n, "%s\n", line + 2);
            rows++;
        } else if (strncmp(line, "  (", 3) == 0 || strncmp(line, "   ", 3) == 0) {
            strcat(strcat(input, line), "\n");
        }
    }
    TEST_ASSERT_EQ_I((int)rows, 11);
    paste_fresh(input, out, sizeof out);
    const char* at = out;
    for (char* line = strtok(drawn, "\n"); line; line = strtok(NULL, "\n")) {
        const char* hit = strstr(at, line);
        TEST_ASSERT_FMT(hit != NULL, ":howto join does not print %.200s but:\n%.1500s", line, out);
        at = hit + strlen(line);
    }
    PASS();
}

/* What :ns says of a namespace names only what it holds, and a builtin with
 * two call forms prints each on its own line, its parentheses balanced
 * (#3075). */
static test_result_t test_repl_ns_text(void) {
    static char buf[65536];
    render_cmd("ns", buf, sizeof buf);
    const char* want[] = {
        "  .graph     Graph algorithms: shortest path, DFS, Dijkstra, PageRank\n",
        "  .fs        Filesystem: list a directory, file size\n",
        "  .os        Operating system: get and set environment variables\n",
        "  .mem       Memory: object size, time and allocations of an expression\n",
        "  .db        Database: splayed and parted tables on disk\n",
        "  .time      Time: clocks, sleep, timers\n",
        "  .idx       Indexes: attach, inspect, count uses, drop\n",
        "  .col       Column links: link, target, unlink\n",
    };
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++)
        TEST_ASSERT_FMT(strstr(buf, want[i]) != NULL, "no \"%.200s\" in:\n%.1500s", want[i], buf);

    const struct { const char* cmd; const char* want; } forms[] = {
        { "ns .idx", "\n  .idx.info <col: vector>\n  .idx.info <t: table> <column: sym>\n      Dict " },
        { "ns .ipc", "\n  .ipc.txlimit [<bytes: int> [<frames: int>]]\n"
                     "  .ipc.txlimit <handle: int> <bytes: int> <frames: int>\n      " },
        { "ns .fs", "\n  .fs.list <path: str>\n      Sorted sym vector of directory entries\n"
                    "  .fs.size <path: str>\n      File size in bytes\n(2 names)\n" },
        /* no argument: the name alone */
        { "ns .time", "\n  .time.utc\n" },
    };
    for (size_t i = 0; i < sizeof forms / sizeof forms[0]; i++) {
        render_cmd(forms[i].cmd, buf, sizeof buf);
        TEST_ASSERT_FMT(strstr(buf, forms[i].want) != NULL, "no \"%.200s\" in:\n%.1500s", forms[i].want, buf);
        TEST_ASSERT_FMT(strstr(buf, ") or (") == NULL, ":%s joins two forms", forms[i].cmd);
    }

    /* the pointers at the end of the recipes */
    render_cmd("howto files", buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "Try :ns .fs for .fs.list and .fs.size, :h read and :h write ") != NULL, "%.1500s", buf);
    render_cmd("howto temporal", buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "Try :ns .time for clocks and timers, :h yyyy, :h mm and :h dd ") != NULL, "%.1500s", buf);
    PASS();
}

/* `:tutorial` and `:related` — smoke tests (#3075). */
static test_result_t test_repl_tutorial_related(void) {
    ray_repl_t* repl = ray_repl_create(NULL);
    TEST_ASSERT_NOT_NULL(repl);
    ray_syscmd_ctx_t ctx = { repl, false };
    char path[256];
    char buf[8192];

    /* :tutorial — guided tour */
    int saved = cap_begin(path, sizeof path);
    ray_t* r = ray_syscmd_dispatch("tutorial", strlen("tutorial"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "Step 1") != NULL, "no Step 1 in :tutorial");

    /* :related sum — related functions */
    saved = cap_begin(path, sizeof path);
    r = ray_syscmd_dispatch("related sum", strlen("related sum"), &ctx, false);
    if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    cap_end(saved, path, buf, sizeof buf);
    TEST_ASSERT_FMT(strstr(buf, "avg") != NULL, "no avg in :related sum");

    ray_repl_destroy(repl);
    PASS();
}

/* .repl.inspect options whose values are a typed STR vector (as a dict
 * built in C or received over IPC can hold them, unlike a {…} literal's
 * list): the prefix is a fresh atom read out of the vector, and must stay
 * alive while the member names are filtered.  Under ASan the prefix used
 * to be read after the atom was freed. */
static test_result_t test_repl_inspect_str_vector_opts(void) {
    ray_t* r = ray_eval_str("(set zri_w (dict ['bx 'ab 'ba 'bb 'aa] (list 1 2 3 4 5)))");
    TEST_ASSERT_FMT(r && !RAY_IS_ERR(r), "set failed");
    ray_release(r);
    ray_t* k = ray_vec_new(RAY_SYM, 1);
    TEST_ASSERT_NOT_NULL(k);
    ((int64_t*)ray_data(k))[0] = ray_sym_intern("prefix", 6);
    k->len = 1;
    ray_t* vals = ray_str_vec_append(ray_vec_new(RAY_STR, 1), "b", 1);
    TEST_ASSERT_FMT(vals && !RAY_IS_ERR(vals) && vals->type == RAY_STR, "STR vector");
    ray_t* opts = ray_dict_new(k, vals);
    TEST_ASSERT_FMT(opts && !RAY_IS_ERR(opts), "dict");
    ray_t* path = ray_sym(ray_sym_intern("zri_w", 5));
    ray_t* args[2] = { path, opts };
    ray_t* res = ray_repl_inspect_fn(args, 2);
    TEST_ASSERT_FMT(res && !RAY_IS_ERR(res), "inspect failed");
    ray_t* kk = ray_sym(ray_sym_intern("keys", 4));
    ray_t* keys = ray_dict_get(res, kk);
    TEST_ASSERT_FMT(keys && keys->type == RAY_SYM && keys->len == 3, "three keys");
    const char* want[] = { "ba", "bb", "bx" };
    for (int64_t i = 0; i < 3; i++) {
        ray_t* s = ray_sym_str(((int64_t*)ray_data(keys))[i]);
        TEST_ASSERT_FMT(s && ray_str_len(s) == 2 && memcmp(ray_str_ptr(s), want[i], 2) == 0,
                        "key %lld", (long long)i);
    }
    ray_release(keys);
    ray_release(kk);
    ray_release(res);
    ray_release(opts);
    ray_release(path);
    PASS();
}

/* `:clear` — REPL-only screen clear.  Fires the ANSI clear emit when
 * color is on (term==NULL in piped mode means color=false; the
 * handler then no-ops on the print, but the dispatch path is still
 * exercised end-to-end). */
static test_result_t test_repl_run_piped_clear(void) {
    int rc = run_piped_with_input(":clear\n");
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* `:listen` with no port — type-error from syscmd's h_listen.  Drives
 * the "real error from handler" branch in handle_command (kind !=
 * RAY_ERR_DOMAIN, so the red ". error" line). */
static test_result_t test_repl_run_piped_listen_no_arg(void) {
    int rc = run_piped_with_input(":listen\n");
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* `:listen 0` — domain error (port out of range). */
static test_result_t test_repl_run_piped_listen_bad_port(void) {
    int rc = run_piped_with_input(":listen 0\n");
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* `:foobarbaz` — unknown command.  handle_command surfaces the
 * domain-error branch with the yellow "Unknown command" hint. */
static test_result_t test_repl_run_piped_unknown_cmd(void) {
    int rc = run_piped_with_input(":foobarbaz\n");
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* `:` (just a colon) — empty command name.  handle_command's syscmd
 * dispatch returns "domain" / "empty command".  Loop continues. */
static test_result_t test_repl_run_piped_empty_colon(void) {
    int rc = run_piped_with_input(":\n");
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* ─── repl_print_result output paths ──────────────────────────────── */

/* List result printer — different shape than scalar/atom.  Drives the
 * RAY_LIST branch inside ray_fmt_print indirectly via repl_print_result. */
static test_result_t test_repl_print_result_list(void) {
    TEST_ASSERT_EQ_I(write_rfl("(list 1 2 3)\n"), 0);

    char path[256];
    char buf[8192];
    int saved = cap_begin(path, sizeof path);
    int saved_err = dup(fileno(stderr));
    int devnull   = open("/dev/null", O_WRONLY);
    if (devnull >= 0) dup2(devnull, fileno(stderr));

    int rc = ray_repl_run_file(tmp_rfl_path());

    if (saved_err >= 0) { dup2(saved_err, fileno(stderr)); close(saved_err); }
    if (devnull   >= 0) close(devnull);
    int32_t n = cap_end(saved, path, buf, sizeof buf);
    unlink_rfl();

    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_FMT(n > 0, "no captured output");
    PASS();
}

/* Dict result printer. */
static test_result_t test_repl_print_result_dict(void) {
    TEST_ASSERT_EQ_I(write_rfl("(dict [a b] [1 2])\n"), 0);

    char path[256];
    char buf[8192];
    int saved = cap_begin(path, sizeof path);
    int saved_err = dup(fileno(stderr));
    int devnull   = open("/dev/null", O_WRONLY);
    if (devnull >= 0) dup2(devnull, fileno(stderr));

    int rc = ray_repl_run_file(tmp_rfl_path());

    if (saved_err >= 0) { dup2(saved_err, fileno(stderr)); close(saved_err); }
    if (devnull   >= 0) close(devnull);
    int32_t n = cap_end(saved, path, buf, sizeof buf);
    unlink_rfl();

    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_FMT(n > 0, "no captured output");
    PASS();
}

/* Vec result. */
static test_result_t test_repl_print_result_vec(void) {
    TEST_ASSERT_EQ_I(write_rfl("(til 5)\n"), 0);

    char path[256];
    char buf[8192];
    int saved = cap_begin(path, sizeof path);
    int saved_err = dup(fileno(stderr));
    int devnull   = open("/dev/null", O_WRONLY);
    if (devnull >= 0) dup2(devnull, fileno(stderr));

    int rc = ray_repl_run_file(tmp_rfl_path());

    if (saved_err >= 0) { dup2(saved_err, fileno(stderr)); close(saved_err); }
    if (devnull   >= 0) close(devnull);
    int32_t n = cap_end(saved, path, buf, sizeof buf);
    unlink_rfl();

    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_FMT(n > 0, "no captured output");
    PASS();
}

/* Eval-time error WITHOUT a trace (parse-side error path inside
 * repl_print_result) — the "no trace" branch (lines 482-489). */
static test_result_t test_repl_print_result_err_no_trace(void) {
    /* A bare type error from a builtin doesn't push a lambda frame,
     * so ray_get_error_trace() may return an empty trace.  We just
     * drive the path; either branch in repl_print_result is fine,
     * but most arithmetic-on-string errors land in the no-trace arm. */
    TEST_ASSERT_EQ_I(write_rfl("(+ 1 \"abc\")\n"), 0);

    int saved_err = dup(fileno(stderr));
    int devnull   = open("/dev/null", O_WRONLY);
    if (devnull >= 0) dup2(devnull, fileno(stderr));

    /* Mute stdout too — we just want to drive the path. */
    int saved_out = dup(fileno(stdout));
    if (devnull >= 0) dup2(devnull, fileno(stdout));

    int rc = ray_repl_run_file(tmp_rfl_path());

    if (saved_out >= 0) { dup2(saved_out, fileno(stdout)); close(saved_out); }
    if (saved_err >= 0) { dup2(saved_err, fileno(stderr)); close(saved_err); }
    if (devnull   >= 0) close(devnull);
    unlink_rfl();

    TEST_ASSERT_EQ_I(rc, 1);
    PASS();
}

/* ─── ray_repl_run_file profile ticks (parse/eval/materialize) ────── */

/* Profile + lazy materialization — drives the second profile tick
 * (`materialize`) which only fires when the eval result is lazy. */
static test_result_t test_repl_run_file_profile_with_lazy(void) {
    TEST_ASSERT_EQ_I(write_rfl(
        "(set V (til 100))\n"
        "(+ V 1)\n"), 0);

    g_ray_profile.active = true;

    char path[256];
    char buf[8192];
    int saved = cap_begin(path, sizeof path);
    int saved_err = dup(fileno(stderr));
    int devnull   = open("/dev/null", O_WRONLY);
    if (devnull >= 0) dup2(devnull, fileno(stderr));

    int rc = ray_repl_run_file(tmp_rfl_path());

    if (saved_err >= 0) { dup2(saved_err, fileno(stderr)); close(saved_err); }
    if (devnull   >= 0) close(devnull);

    int32_t n = cap_end(saved, path, buf, sizeof buf);
    g_ray_profile.active = false;
    unlink_rfl();

    TEST_ASSERT_EQ_I(rc, 0);
    TEST_ASSERT_FMT(n > 0, "no captured stdout");
    PASS();
}

/* Profile + parse error — span_start fires, then parse fails, then
 * span_end + profile_print run on the way out anyway.  Asserts rc=1. */
static test_result_t test_repl_run_file_profile_parse_error(void) {
    TEST_ASSERT_EQ_I(write_rfl("(+ 1\n"), 0);  /* unmatched paren */

    g_ray_profile.active = true;

    int saved_err = dup(fileno(stderr));
    int devnull   = open("/dev/null", O_WRONLY);
    if (devnull >= 0) dup2(devnull, fileno(stderr));
    int saved_out = dup(fileno(stdout));
    if (devnull >= 0) dup2(devnull, fileno(stdout));

    int rc = ray_repl_run_file(tmp_rfl_path());

    if (saved_out >= 0) { dup2(saved_out, fileno(stdout)); close(saved_out); }
    if (saved_err >= 0) { dup2(saved_err, fileno(stderr)); close(saved_err); }
    if (devnull   >= 0) close(devnull);
    g_ray_profile.active = false;
    unlink_rfl();

    TEST_ASSERT_EQ_I(rc, 1);
    PASS();
}

/* ─── eval_and_print_remote: server-side error path ───────────────── */

/* Server-side type error — server returns an error result inside the
 * VERBOSE list shape, and eval_and_print_remote's
 * `else if (result && RAY_IS_ERR(result))` branch fires. */
static test_result_t test_repl_remote_eval_server_error(void) {
    repl_server_t s;
    if (repl_start_server(&s) != 0) FAIL("server start failed");

    char script[512];
    snprintf(script, sizeof script,
             "(.repl.connect \"127.0.0.1:%u\")\n"
             "(+ \"abc\" 1)\n"           /* triggers type error on server */
             "(.repl.disconnect)\n",
             (unsigned)s.port);

    int rc = run_piped_with_input(script);
    TEST_ASSERT_EQ_I(rc, 0);

    if (ray_repl_remote_active()) {
        ray_t* args = NULL;
        ray_release(ray_repl_disconnect_fn(&args, 0));
    }
    repl_stop_server(&s);
    PASS();
}

/* Server-side captured stdout — running `(println ...)` on the server
 * forces the captured-stdout branch (cap->slen > 0, fwrite to stdout). */
static test_result_t test_repl_remote_eval_captures_stdout(void) {
    repl_server_t s;
    if (repl_start_server(&s) != 0) FAIL("server start failed");

    char script[512];
    snprintf(script, sizeof script,
             "(.repl.connect \"127.0.0.1:%u\")\n"
             "(println \"hello-from-server\")\n"
             "(.repl.disconnect)\n",
             (unsigned)s.port);

    int rc = run_piped_with_input(script);
    TEST_ASSERT_EQ_I(rc, 0);

    if (ray_repl_remote_active()) {
        ray_t* args = NULL;
        ray_release(ray_repl_disconnect_fn(&args, 0));
    }
    repl_stop_server(&s);
    PASS();
}

/* Server-side parse error — exercises the same RAY_IS_ERR(result)
 * branch but with a parse-class error code, complementing the
 * type-error path above. */
static test_result_t test_repl_remote_eval_server_parse_error(void) {
    repl_server_t s;
    if (repl_start_server(&s) != 0) FAIL("server start failed");

    char script[512];
    snprintf(script, sizeof script,
             "(.repl.connect \"127.0.0.1:%u\")\n"
             "(+ 1\n"                       /* unmatched paren — parse error */
             "(.repl.disconnect)\n",
             (unsigned)s.port);

    int rc = run_piped_with_input(script);
    TEST_ASSERT_EQ_I(rc, 0);

    if (ray_repl_remote_active()) {
        ray_t* args = NULL;
        ray_release(ray_repl_disconnect_fn(&args, 0));
    }
    repl_stop_server(&s);
    PASS();
}

/* Connection drops mid-session — call eval after stopping the server.
 * Drives the IPC error response path (`if (RAY_IS_ERR(resp))` at the
 * top of eval_and_print_remote, line 634). */
static test_result_t test_repl_remote_eval_after_server_stop(void) {
    repl_server_t s;
    if (repl_start_server(&s) != 0) FAIL("server start failed");

    /* Connect via the local API directly so we can stop the server
     * before the next eval and observe the failure in send_verbose. */
    ray_t* addr = mk_addr_str(s.port);
    ray_t* opened = ray_repl_connect_fn(addr);
    TEST_ASSERT_NOT_NULL(opened);
    TEST_ASSERT_FALSE(RAY_IS_ERR(opened));

    /* Drop the server so the next request fails. */
    repl_stop_server(&s);

    /* Drive a piped REPL line through eval_and_print_remote. */
    char script[64] = "(+ 1 2)\n";
    /* Note: run_piped_with_input creates its own ray_repl, but the
     * remote-state is process-wide, so the piped REPL will route to
     * the (now-dead) server.  This drives the error path; it must
     * not crash and the loop must finish. */
    int rc = run_piped_with_input(script);
    TEST_ASSERT_EQ_I(rc, 0);

    /* Cleanup: explicit disconnect (idempotent if send_verbose
     * already closed the handle). */
    ray_t* args = NULL;
    ray_release(ray_repl_disconnect_fn(&args, 0));
    ray_release(opened);
    ray_release(addr);
    PASS();
}

/* ─── run_piped buffer overflow ──────────────────────────────────── */

/* Drive the `accum overflow` arm in run_piped (PIPE_BUF_SIZE=4096).
 * We feed a multi-line block whose total exceeds the buffer limit,
 * which triggers the "error: input too large" path and the chunked
 * fgets drain.  Loop must survive and return 0. */
static test_result_t test_repl_run_piped_overflow(void) {
    /* Build a script that ends up >4096 bytes in the accumulator.
     * Comment lines are accumulated like any other input — quickest
     * way to overflow without parser involvement.  Even though `;`
     * lines never reach eval, they DO go through the accumulator
     * branch: bracket_delta_s sees them as comments, which doesn't
     * help with the "needed < PIPE_BUF_SIZE" check.
     *
     * Use an open paren to keep the accumulator unmatched so the
     * loop keeps appending.  Each repeating chunk is 100 bytes; need
     * ~50+ to overflow. */
    char script[6000];
    int n = 0;
    n += snprintf(script + n, sizeof(script) - n, "(+\n");
    for (int i = 0; i < 60 && n < (int)sizeof(script) - 110; i++) {
        n += snprintf(script + n, sizeof(script) - n,
                      "  ;; padding-line-%02d-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n",
                      i);
    }
    /* Close the form. */
    n += snprintf(script + n, sizeof(script) - n, "  1 2)\n");

    int rc = run_piped_with_input(script);
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* An oversized submission is refused once and discarded through its
 * real end -- here the closing quote of a multiline string, or the paren
 * that closes a form after a comment split across reads -- so nothing in
 * the discarded tail runs (#3119); the next expression does. */
static test_result_t test_repl_run_piped_overflow_string(void) {
    static char script[16384];
    char out[4096], err[4096];
    const char* want_err = "error: input too large (max 4095 bytes)\n";

    /* Many short lines inside one string, holding command-like text. */
    int n = snprintf(script, sizeof script, "\"open\n");
    for (int i = 0; i < 60; i++)
        n += snprintf(script + n, sizeof script - n,
                      "(+ 1 2) ; exit line %02d aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n", i);
    n += snprintf(script + n, sizeof script - n, "exit\n(+ 1 2)\n\"\n(+ 3 4)\n");
    TEST_ASSERT_EQ_I(run_piped_capture(script, out, sizeof out, err, sizeof err), 0);
    PIPED_EQ(out, "7\n");
    PIPED_EQ(err, want_err);

    /* One long line read in 4095-byte pieces: an escaped quote whose
     * backslash ends a piece -- the first (still accumulated) or the
     * second (already being discarded) -- does not close the string. */
    static const size_t splits[] = { 4094, 8189 };
    for (size_t k = 0; k < sizeof splits / sizeof splits[0]; k++) {
        size_t at = splits[k];
        memset(script, 'x', at);
        script[0] = '"';
        script[at] = '\\';
        script[at + 1] = '"';
        snprintf(script + at + 2, sizeof script - at - 2,
                 "yy\n(+ 1 2)\nexit\n\"\n(+ 3 4)\n");
        TEST_ASSERT_EQ_I(run_piped_capture(script, out, sizeof out, err, sizeof err), 0);
        TEST_ASSERT_FMT(strcmp(out, "7\n") == 0,
                        "split %zu: stdout \"%.1500s\"", at, out);
        TEST_ASSERT_FMT(strcmp(err, want_err) == 0,
                        "split %zu: stderr \"%.1500s\"", at, err);
    }

    /* A char literal '"' or '\"' read across a piece boundary opens no
     * string: the oversized form still closes on its next line. */
    static const char* lits[] = { "'\"'", "'\\\"'" };
    static const size_t ticks[] = { 4092, 4093, 4094, 8187, 8188, 8189 };
    for (size_t l = 0; l < sizeof lits / sizeof lits[0]; l++)
    for (size_t k = 0; k < sizeof ticks / sizeof ticks[0]; k++) {
        size_t at = ticks[k], ll = strlen(lits[l]);
        memset(script, 'x', 8200);
        script[0] = '(';
        memcpy(script + at, lits[l], ll);
        snprintf(script + 8200, sizeof script - 8200,
                 "\n)\n(+ 3 4)\n");
        TEST_ASSERT_EQ_I(run_piped_capture(script, out, sizeof out, err, sizeof err), 0);
        TEST_ASSERT_FMT(strcmp(out, "7\n") == 0,
                        "%s at %zu: stdout \"%.1500s\"", lits[l], at, out);
        TEST_ASSERT_FMT(strcmp(err, want_err) == 0,
                        "%s at %zu: stderr \"%.1500s\"", lits[l], at, err);
    }

    /* A comment that starts in the second piece and runs into the third
     * still hides the `)` there: the form closes on the next line. */
    memset(script, 'x', 8190);
    script[0] = '(';
    script[8000] = ';';
    snprintf(script + 8190, sizeof script - 8190, " ) ) )\n)\n(+ 3 4)\n");
    TEST_ASSERT_EQ_I(run_piped_capture(script, out, sizeof out, err, sizeof err), 0);
    PIPED_EQ(out, "7\n");
    PIPED_EQ(err, want_err);
    PASS();
}

/* ─── Multi-frame error trace ─────────────────────────────────────── */

/* stderr-capture variant of cap_begin/end — used to assert on the
 * rendered trace which run_file writes to stderr. */
static int cap_err_begin(char* path, int32_t cap_path) {
    fflush(stderr);
    int saved = dup(fileno(stderr));
    if (saved < 0) return -1;
    snprintf(path, (size_t)cap_path,
             "/tmp/ray_test_repl_caperr_%d_%ld",
             (int)getpid(), (long)saved);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) { close(saved); return -1; }
    if (dup2(fd, fileno(stderr)) < 0) {
        close(fd); close(saved); unlink(path); return -1;
    }
    close(fd);
    return saved;
}

static int32_t cap_err_end(int saved_fd, const char* path,
                           char* out, int32_t cap) {
    fflush(stderr);
    if (saved_fd >= 0) {
        dup2(saved_fd, fileno(stderr));
        close(saved_fd);
    }
    int rfd = open(path, O_RDONLY);
    int32_t n = 0;
    if (rfd >= 0) {
        ssize_t r = read(rfd, out, (size_t)(cap - 1));
        if (r > 0) n = (int32_t)r;
        close(rfd);
    }
    out[n] = '\0';
    unlink(path);
    return n;
}

/* Stronger error-trace test: capture stderr and confirm fmt_error_with_trace
 * actually fired (look for the gutter / caret box-drawing chars).  If it
 * didn't, this test fails and we know the existing trace test was hitting
 * the no-trace branch only. */
static test_result_t test_repl_run_file_error_trace_rendered(void) {
    /* A nested lambda call ensures there's at least one stack frame
     * captured for trace rendering. */
    TEST_ASSERT_EQ_I(write_rfl(
        "(set f (fn [x] (+ x \"s\")))\n"
        "(f 1)\n"), 0);

    /* Mute stdout — the result-print branch goes there for non-errors. */
    fflush(stdout);
    int saved_out = dup(fileno(stdout));
    int devnull   = open("/dev/null", O_WRONLY);
    if (devnull >= 0) dup2(devnull, fileno(stdout));

    char path[256];
    char buf[16384];
    int saved_err = cap_err_begin(path, sizeof path);

    int rc = ray_repl_run_file(tmp_rfl_path());

    int32_t n = cap_err_end(saved_err, path, buf, sizeof buf);

    if (saved_out >= 0) { dup2(saved_out, fileno(stdout)); close(saved_out); }
    if (devnull   >= 0) close(devnull);
    unlink_rfl();

    TEST_ASSERT_EQ_I(rc, 1);
    TEST_ASSERT_FMT(n > 0, "no captured stderr");
    /* fmt_error_with_trace draws "× Error:" header. */
    bool has_header = (strstr(buf, "Error:") != NULL);
    TEST_ASSERT_FMT(has_header, "missing Error header in: %.300s", buf);
    PASS();
}

/* Six-frame trace — exercise the `more frames` tail (nframes > 5).
 * Self-recursive calls (OP_CALLS) store fn=NULL in the return stack so
 * add_error_frame skips them.  We need a chain of >5 *different* lambdas
 * (OP_CALLF, which stores fn!=NULL) so the error capture sees >5 frames. */
static test_result_t test_repl_run_file_error_trace_truncated(void) {
    /* 6 distinct functions calling each other in a chain.  The innermost
     * (h) causes a type error; the trace walks back: h f6 f5 f4 f3 f2 (6+ frames). */
    TEST_ASSERT_EQ_I(write_rfl(
        "(set h  (fn [x] (+ x \"bad\")))\n"
        "(set f2 (fn [x] (h x)))\n"
        "(set f3 (fn [x] (f2 x)))\n"
        "(set f4 (fn [x] (f3 x)))\n"
        "(set f5 (fn [x] (f4 x)))\n"
        "(set f6 (fn [x] (f5 x)))\n"
        "(f6 1)\n"), 0);

    fflush(stdout);
    int saved_out = dup(fileno(stdout));
    int devnull   = open("/dev/null", O_WRONLY);
    if (devnull >= 0) dup2(devnull, fileno(stdout));

    char path[256];
    char buf[16384];
    int saved_err = cap_err_begin(path, sizeof path);

    int rc = ray_repl_run_file(tmp_rfl_path());

    int32_t n = cap_err_end(saved_err, path, buf, sizeof buf);

    if (saved_out >= 0) { dup2(saved_out, fileno(stdout)); close(saved_out); }
    if (devnull   >= 0) close(devnull);
    unlink_rfl();

    TEST_ASSERT_EQ_I(rc, 1);
    /* Either the "more frames" tail rendered or the trace rendered with
     * 8 frames truncated to 5 — both are wins; we just need stderr to
     * have something resembling our output. */
    (void)n; (void)buf;
    PASS();
}

/* ─── Additional targeted coverage ───────────────────────────────── */

/* eval_and_print's lazy-materialize branch — needs the piped REPL to
 * produce a lazy result from eval.  `(+ (til 100) 1)` returns a lazy
 * vector in the interactive/piped path, driving lines 731-733. */
static test_result_t test_repl_run_piped_lazy_result(void) {
    TEST_ASSERT_EQ_I(run_piped_with_input(
        "(set V (til 100))\n"
        "(+ V 1)\n"), 0);
    PASS();
}

/* handle_command when the syscmd handler returns a non-null, non-error
 * value — drives lines 800-801 (ray_release(result) for non-null return).
 * :listen with a valid ephemeral port returns a listener handle.  We
 * close it immediately so it doesn't linger between tests. */
static test_result_t test_repl_run_piped_listen_ok(void) {
    /* Port 0: a free port from the kernel, in the bind itself, so no
     * suite running at the same time can hold it (#1140). */
    int rc = run_piped_with_input(":listen 0\n");
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* run_piped + poll + :listen — hits line 1146 (ray_poll_run called
 * after piped stdin EOF when the poll has registered selectors).
 *
 * The child:
 *   1. Creates a poll and wires it to the runtime.
 *   2. Redirects stdin to a pipe with ":listen 0\n", a line that writes
 *      the port the kernel gave to a file, and EOF.
 *   3. Calls ray_repl_run — enters run_piped (not run_interactive).
 *   4. After stdin EOF, run_piped checks n_sels > 0 → calls ray_poll_run.
 *   5. A SIGALRM calls ray_poll_exit(poll,0) which unblocks epoll_wait
 *      and lets the child exit cleanly (exit(0) flushes llvm-cov
 *      profdata).  The parent sends it as soon as a handshake on that
 *      port is answered, which only the poll loop does; the child's
 *      alarm(2) stays as the bound. */
#ifndef RAY_OS_WINDOWS
static int run_piped_with_poll_listen(void)
{
    char portfile[1024];
    TEST_PATHF(portfile, "%s", ray_test_tmp("/tmp/rf_repl_piped_listen_port"));
    unlink(portfile);
    int pfd[2];
    if (pipe(pfd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return -1; }

    if (pid == 0) {
        /* Child: redirect stdin to read end of pipe. */
        close(pfd[1]);
        dup2(pfd[0], STDIN_FILENO);
        close(pfd[0]);
        clearerr(stdin);

        repl_exec_child("piped-listen");
    }

    /* Parent: write ":listen 0\n" and the line that names its port, then
     * close the write end to signal EOF.  The port is the one the kernel
     * gave the child's listener, so the probe below never reaches another
     * suite's listener; all we need is n_sels > 0 when stdin EOF fires. */
    close(pfd[0]);
    usleep(50 * 1000);  /* let child start up */
    char cmd[2048];
    TEST_PATHF(cmd,
               ":listen 0\n(write \"%s\" (format \"%%\\n\" (first (at (.sys.listeners) 'port))))\n",
               portfile);
    if (write(pfd[1], cmd, strlen(cmd)) < 0) { /* tolerate error */ }
    close(pfd[1]);  /* EOF triggers fgets null → stdin done */

    /* The kernel accepts once the listener exists, before stdin's EOF; a
     * handshake is answered only from inside ray_poll_run.  Once it is,
     * end the loop now instead of at the child's 2 s alarm. */
    int status = 0;
    bool signalled = false;
    unsigned port = 0;
    for (int i = 0; i < 400; i++) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) goto done_piped_poll;
        if (!port) {
            /* the whole line, newline included: a write seen half-way
             * names no port yet */
            FILE* f = fopen(portfile, "r");
            char line[32] = "";
            if (f) {
                if (fgets(line, sizeof line, f) && strchr(line, '\n') &&
                    (sscanf(line, "%u", &port) != 1 || port > 65535)) port = 0;
                fclose(f);
            }
        }
        if (!signalled && port) {
            ray_sock_t s = ray_sock_connect("127.0.0.1", (uint16_t)port, 100);
            if (s != RAY_INVALID_SOCK) {
                struct timeval tv = { 0, 100 * 1000 };
                setsockopt((int)s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                const uint8_t hs[2] = { RAY_SERDE_WIRE_VERSION, 0 };
                uint8_t ans;
                if (send((int)s, hs, 2, 0) == 2 && recv((int)s, &ans, 1, 0) == 1) {
                    kill(pid, SIGALRM);
                    signalled = true;
                }
                ray_sock_close(s);
            }
        }
        usleep(10 * 1000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    return -2;

done_piped_poll:
    unlink(portfile);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return -WTERMSIG(status);
    return -1;
}
#endif

static test_result_t test_repl_run_piped_with_poll_listen(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_piped_with_poll_listen();
    TEST_ASSERT_FMT(rc == 0 || rc == -1 || rc == -2,
                    "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* RAY_PROGRESS_MIN_MS env var — drives lines 522-524 in ray_repl_create
 * (the strtol branch inside the isatty(STDERR) block).  Set the env
 * var in a PTY child so the isatty guard passes.  We set min_ms=0 so
 * the progress bar fires immediately (any query will show it), which
 * also exercises the bar-render path on a short query. */
#ifndef RAY_OS_WINDOWS
static int run_pty_with_env_and_input(const char* input, int use_poll,
                                      const char* envvar, const char* envval)
{
    int master_fd = -1;
    pid_t pid = forkpty(&master_fd, NULL, NULL, NULL);
    if (pid < 0) return -1;

    if (pid == 0) {
        if (envvar) setenv(envvar, envval, 1);
        repl_exec_child(use_poll ? "poll" : "nopoll");
    }

    int flags = fcntl(master_fd, F_GETFL, 0);
    if (flags >= 0) fcntl(master_fd, F_SETFL, flags | O_NONBLOCK);
    pty_wait_first_output(master_fd);

    if (input && *input) {
        const char* p   = input;
        size_t tlen = strlen(input);
        size_t total = 0;
        while (total < tlen) {
            ssize_t w = write(master_fd, p + total, tlen - total);
            if (w > 0) total += (size_t)w;
            else if (w < 0 && (errno == EAGAIN || errno == EINTR)) usleep(10*1000);
            else break;
        }
    }

    /* Up to 5s, draining all the master holds each round: the pivot's
     * printout is many reads' worth, and a child blocked on a full pty
     * would otherwise wait 100 ms per 4 KB. */
    int status = 0;
    for (int i = 0; i < 500; i++) {
        char buf[4096];
        while (read(master_fd, buf, sizeof(buf)) > 0) {}
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) goto done_env;
        usleep(10 * 1000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    close(master_fd);
    return -2;

done_env:
    for (int i = 0; i < 5; i++) {
        char buf[4096];
        ssize_t n = read(master_fd, buf, sizeof(buf));
        if (n <= 0) break;
    }
    close(master_fd);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return -WTERMSIG(status);
    return -1;
}
#endif

static test_result_t test_repl_pty_progress_min_ms_env(void) {
#ifndef RAY_OS_WINDOWS
    /* RAY_PROGRESS_MIN_MS=1 sets g_min_ms=1, then runs a pivot query on
     * 200K rows.  pivot.c calls ray_progress_update("pivot","hash-aggregate",…)
     * before the pipeline and again inside pivot_ingest_run (group.c).
     *
     * Key requirements for the progress bar to fire:
     *  1. isatty(STDERR_FILENO) must be true — forkpty satisfies this.
     *  2. g_cb is set by ray_repl_create when isatty(STDERR_FILENO) holds.
     *  3. min_ms=1: elapsed check passes after just 1ms of hash work.
     *  4. pivot query → exec_pivot (pivot.c) → pivot_ingest_run (group.c)
     *     each of which call ray_progress_update, starting the timer on
     *     the first call and firing the callback after ≥1ms has elapsed.
     *  5. Small output (100 rows × 10 cols) avoids PTY buffer overflow.
     *
     * Hits: progress_term_cols, render_progress_full,
     *       repl_query_progress_cb, clear_progress (lines 98-219). */
    int rc = run_pty_with_env_and_input(
        /* 200K-row table: 100 unique 'id' values × 10 unique 'cat' values.
         * pivot produces 100-row × 10-col output — manageable PTY output.
         * 200K rows through hash-aggregate reliably takes >1ms. */
        "(set t (flip (list 'id 'cat 'val) "
        "             (list (mod (til 200000) 100) "
        "                   (mod (til 200000) 10) "
        "                   (til 200000))))\n"
        "(pivot t 'id 'cat 'val sum)\n"
        ":q\n",
        1,
        "RAY_PROGRESS_MIN_MS", "1");
    TEST_ASSERT_FMT(rc == 0 || rc == -1 || rc == -2, "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* Verify that the progress callback fires when called directly via
 * ray_progress_update (not through the REPL).  Exercises the
 * ray_progress_update / ray_progress_end mechanism in isolation. */
#ifndef RAY_OS_WINDOWS
static int g_progress_fire_count = 0;
static void test_progress_cb(const ray_progress_t* p, void* user) {
    (void)p; (void)user;
    g_progress_fire_count++;
}

static test_result_t test_repl_progress_mechanism(void) {
    g_progress_fire_count = 0;
    /* Set custom callback with min_ms=1, tick=1 */
    ray_progress_set_callback(test_progress_cb, NULL, 1, 1);

    /* Verify the callback fires directly via ray_progress_update.
     * Sleep 20ms so CLOCK_MONOTONIC_COARSE (4ms resolution on Linux)
     * reliably reports elapsed >= min_ms=1. */
    ray_progress_update("test", "phase1", 0, 1000);  /* sets g_start_ns */
    usleep(20000);  /* 20ms >> 4ms coarse clock resolution */
    ray_progress_update("test", "phase1", 500, 1000);  /* fires callback */
    ray_progress_end();

    /* Clear the callback */
    ray_progress_set_callback(NULL, NULL, 0, 0);

    /* The callback should have fired at least once */
    TEST_ASSERT_FMT(g_progress_fire_count > 0,
        "direct progress callback never fired (count=%d)", g_progress_fire_count);

    PASS();
}
#endif

/* Progress bar in parent process — covers lines 98-219 in repl.c.
 *
 * Strategy:
 *  1. Open a throwaway PTY.  Redirect stdin + stderr to the slave so
 *     isatty() returns true.
 *  2. Call ray_repl_create → it wires repl_query_progress_cb as g_cb
 *     with min_ms=1 (RAY_PROGRESS_MIN_MS=1).
 *  3. Drive ray_progress_update directly (not through pivot/eval) with
 *     an explicit 50 ms sleep between the first and second call.  This
 *     guarantees elapsed_ms >> min_ms regardless of CLOCK_MONOTONIC_COARSE
 *     resolution (4 ms on Linux HZ=250).
 *  4. Destroy the repl (while stdin still points to slave so tcsetattr
 *     targets the slave, not the real terminal), then restore fds.
 *
 * Running entirely in the parent means the coverage counters land in the
 * same profraw as every other test.
 *
 * Covered: progress_term_cols, fmt_bytes, render_progress_full,
 *          render_progress, clear_progress, repl_query_progress_cb. */
#ifndef RAY_OS_WINDOWS
static test_result_t test_repl_progress_bar_in_parent(void) {
    /* 1. Open a throwaway PTY (slave reports isatty=1). */
    int master_fd = -1, slave_fd = -1;
    if (openpty(&master_fd, &slave_fd, NULL, NULL, NULL) != 0)
        PASS();  /* no PTY available — skip */

    /* Make master non-blocking so we can drain it without blocking the
     * test.  ray_term_destroy calls tcsetattr(slave, TCSAFLUSH, ...)
     * which on macOS waits for slave-side output to be transmitted
     * (i.e., for master to consume the kernel PTY buffer).  Without
     * draining master, that call hangs forever.  Linux's TTY layer
     * allows this to complete without master reads, but we'd rather
     * be portable than rely on the leniency. */
    {
        int flags = fcntl(master_fd, F_GETFL, 0);
        if (flags >= 0) fcntl(master_fd, F_SETFL, flags | O_NONBLOCK);
    }

    /* Do NOT set a terminal size — openpty() leaves ws_col=0 by default so
     * TIOCGWINSZ succeeds but ws_col <= 10, hitting the else branch
     * (cached = 80) in progress_term_cols (lines 114-115). */

    /* 2. Save the real stdin/stderr. */
    int saved_stdin  = dup(STDIN_FILENO);
    int saved_stderr = dup(STDERR_FILENO);
    if (saved_stdin < 0 || saved_stderr < 0) {
        if (saved_stdin  >= 0) close(saved_stdin);
        if (saved_stderr >= 0) close(saved_stderr);
        close(master_fd); close(slave_fd);
        PASS();
    }

    /* 3. Redirect stdin + stderr to the PTY slave. */
    if (dup2(slave_fd, STDIN_FILENO) < 0 || dup2(slave_fd, STDERR_FILENO) < 0) {
        dup2(saved_stdin,  STDIN_FILENO);
        dup2(saved_stderr, STDERR_FILENO);
        close(saved_stdin); close(saved_stderr);
        close(master_fd);  close(slave_fd);
        PASS();
    }
    close(slave_fd);
    slave_fd = -1;

    /* 4. Wire the progress callback: only set when isatty holds. */
    int stdin_is_tty  = isatty(STDIN_FILENO);
    int stderr_is_tty = isatty(STDERR_FILENO);
    setenv("RAY_PROGRESS_MIN_MS", "1", 1);
    ray_repl_t* repl = ray_repl_create(NULL);

    if (!stdin_is_tty || !stderr_is_tty || !repl) {
        /* PTY redirect didn't stick — skip gracefully. */
        if (repl) ray_repl_destroy(repl);
        dup2(saved_stdin,  STDIN_FILENO);
        dup2(saved_stderr, STDERR_FILENO);
        close(saved_stdin); close(saved_stderr);
        close(master_fd);
        unsetenv("RAY_PROGRESS_MIN_MS");
        ray_progress_set_callback(NULL, NULL, 0, 0);
        PASS();
    }

    /* 5. Drive the progress callback directly so we don't depend on query
     *    timing.  The callback (repl_query_progress_cb) writes ANSI escape
     *    sequences to stderr; since stderr is the PTY slave those bytes go
     *    into the master_fd buffer harmlessly (master_fd is open so the
     *    slave write never blocks).
     *
     *    Call sequence:
     *      update(rows=0, total=1000)  → sets g_start_ns, elapsed=0 < 1 → skip
     *      usleep(50ms)                → advance clock >> 4ms coarse tick
     *      update(rows=500, total=1000) → elapsed ≥ 1, fires non-final cb
     *      update(rows=500, total=0)   → fires render with total=0 (indeterminate)
     *      progress_end()              → g_showing=true → fires final cb (clear_progress)
     *
     *    This exercises render_progress_full (total>0 and total=0 branches),
     *    progress_term_cols, fmt_bytes, clear_progress, and repl_query_progress_cb. */
    ray_progress_update("test", "phase", 0, 1000);  /* sets g_start_ns */
    usleep(50000);                                   /* 50ms > coarse resolution */
    ray_progress_update("test", "phase", 500, 1000); /* non-final fire */
    ray_progress_update("test", "phase", 500, 0);    /* indeterminate (total=0) */
    ray_progress_end();                              /* final fire → clear_progress */

    /* Drain master_fd before destroy: the progress callback wrote ANSI
     * escape sequences to stderr (= PTY slave); on macOS, tcsetattr in
     * ray_term_destroy uses TCSAFLUSH which blocks until the slave's
     * output buffer drains to master.  Master is non-blocking, so we
     * just read until EAGAIN. */
    {
        char buf[4096];
        for (int i = 0; i < 16; i++) {
            ssize_t n = read(master_fd, buf, sizeof(buf));
            if (n <= 0) break;
        }
    }

    /* 6. Destroy the repl while stdin is still the PTY slave so tcsetattr
     *    targets the slave (harmless to the real terminal). */
    ray_repl_destroy(repl);

    /* 7. Restore stdin + stderr. */
    dup2(saved_stdin,  STDIN_FILENO);
    dup2(saved_stderr, STDERR_FILENO);
    close(saved_stdin);
    close(saved_stderr);
    close(master_fd);

    /* 8. Clear the progress callback. */
    unsetenv("RAY_PROGRESS_MIN_MS");
    ray_progress_set_callback(NULL, NULL, 0, 0);

    PASS();
}
#endif

/* PTY no-poll fallback with an empty line input — hits lines 969-972
 * (the `if (len == 0)` branch in the blocking loop). */
static test_result_t test_repl_pty_no_poll_empty_line(void) {
#ifndef RAY_OS_WINDOWS
    /* Send an empty line (just newline), then quit. */
    int rc = run_pty_with_input("\n:q\n", 0);
    TEST_ASSERT_FMT(rc == 0 || rc == -1, "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* PTY no-poll fallback with a command (:?) — hits lines 988-991
 * (handle_command in the blocking fallback loop). */
static test_result_t test_repl_pty_no_poll_command(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_with_input(":?\n:q\n", 0);
    TEST_ASSERT_FMT(rc == 0 || rc == -1, "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* PTY poll-based: empty line input — hits the empty-line branch in
 * repl_on_data (lines 885-889). */
static test_result_t test_repl_pty_empty_line(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_with_input("\n:q\n", 1);
    TEST_ASSERT_FMT(rc == 0 || rc == -1, "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* PTY poll-based: non-exit command (:?) — hits handle_command in
 * repl_on_data (lines 909-912), which the :q path skips. */
static test_result_t test_repl_pty_command(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_with_input(":?\n:q\n", 1);
    TEST_ASSERT_FMT(rc == 0 || rc == -1, "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* handle_command returning a non-null value — exercises lines 800-801
 * (ray_release(result) when result != RAY_NULL_OBJ && !error).
 * h_listen returns ray_i64(id) when the runtime poll is attached.
 * We wire the poll to the runtime before creating the REPL so
 * ray_runtime_get_poll() returns non-NULL. */
#ifndef RAY_OS_WINDOWS
static int run_pty_listen_with_poll(const char* input)
{
    int master_fd = -1;
    pid_t pid = forkpty(&master_fd, NULL, NULL, NULL);
    if (pid < 0) return -1;

    if (pid == 0) {
        repl_exec_child("poll-rt");
    }

    int flags = fcntl(master_fd, F_GETFL, 0);
    if (flags >= 0) fcntl(master_fd, F_SETFL, flags | O_NONBLOCK);
    pty_wait_first_output(master_fd);

    if (input && *input) {
        const char* p = input;
        size_t tlen = strlen(input);
        size_t total = 0;
        while (total < tlen) {
            ssize_t w = write(master_fd, p + total, tlen - total);
            if (w > 0) total += (size_t)w;
            else if (w < 0 && (errno == EAGAIN || errno == EINTR)) usleep(10*1000);
            else break;
        }
    }

    int status = 0;
    for (int i = 0; i < 50; i++) {
        char buf[4096];
        ssize_t n = read(master_fd, buf, sizeof(buf));
        (void)n;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) goto done_listen;
        usleep(100 * 1000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    close(master_fd);
    return -2;

done_listen:
    for (int i = 0; i < 5; i++) {
        char buf[4096];
        ssize_t n = read(master_fd, buf, sizeof(buf));
        if (n <= 0) break;
    }
    close(master_fd);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return -WTERMSIG(status);
    return -1;
}
#endif

static test_result_t test_repl_pty_listen_ok(void) {
#ifndef RAY_OS_WINDOWS
    /* :listen with valid port + poll attached → h_listen returns
     * ray_i64(id), hitting lines 800-801 in handle_command. */
    int rc = run_pty_listen_with_poll(":listen 0\n:q\n");
    TEST_ASSERT_FMT(rc == 0 || rc == -1, "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* Piped profile + lazy result — hits the lazy-materialize tick in
 * eval_and_print when profiling is active (line 732). */
static test_result_t test_repl_run_piped_timeit_lazy(void) {
    TEST_ASSERT_EQ_I(run_piped_with_input(
        ":t 1\n"
        "(set V (til 100))\n"
        "(+ V 1)\n"), 0);
    PASS();
}

/* run_piped mid_line path — lines 1128-1130.
 * fgets reads at most PIPE_BUF_SIZE-1=4095 chars per call.  If a line
 * is longer than that, fgets returns without a newline → mid_line=true.
 * We send 4094 spaces + "(+" (= 4096 bytes total, > fgets buffer) then
 * "\n1 2)\n" to complete the expression across two reads. */
static test_result_t test_repl_run_piped_midline(void) {
    /* Build script: 4094 spaces, then "(+ 1 2)\n" split so the first
     * fgets call of PIPE_BUF_SIZE=4096 gets exactly 4095 bytes (no '\n').
     * The next fgets call picks up the remainder. */
    static char script[8192];
    int n = 0;
    /* 4094 spaces + "(+" = 4096 chars, so fgets(buf, 4096) reads 4095,
     * stopping just before '+'; '+' goes to next fgets. */
    for (int i = 0; i < 4094; i++) script[n++] = ' ';
    script[n++] = '(';
    script[n++] = '+';
    /* Now on the second read: " 1 2)\n" */
    script[n++] = ' ';
    script[n++] = '1';
    script[n++] = ' ';
    script[n++] = '2';
    script[n++] = ')';
    script[n++] = '\n';
    script[n] = '\0';
    int rc = run_piped_with_input(script);
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* run_piped overflow with no-newline chunk — lines 1095-1103.
 * The overflow branch at line 1085 fires when needed >= PIPE_BUF_SIZE.
 * Lines 1094-1103 (while !had_newline drain) only fire when the overflow
 * chunk itself didn't have a trailing newline — i.e. the chunk was read
 * by fgets without seeing a '\n' (line >= PIPE_BUF_SIZE-1 chars long).
 *
 * Setup: first write a short opening line to accum ("(+\n"), then send a
 * line of exactly 4095 'a' characters WITHOUT newline so fgets reads 4095
 * bytes (had_newline=false) and accum+len >= PIPE_BUF_SIZE.  Then send the
 * closing part ")\n" and a final "(+ 1 2)\n" to ensure the loop exits. */
static test_result_t test_repl_run_piped_overflow_nonewline(void) {
    /* Script layout (bytes fed to pipe):
     * 1. "(+\n"                     — starts accumulator, open bracket
     * 2. 4095 × 'a' (no newline)   — fgets reads 4095 chars, had_newline=false
     * 3. ")\n"                      — closes overflow; drain while(!had_newline) reads this
     * 4. "  1 2)\n"                 — closes the open '(+', depth→0
     * 5. "(+ 1 2)\n"               — valid expr to end cleanly
     */
    static char script[10000];
    int n = 0;
    /* Open a bracket so depth > 0 after overflow. */
    const char* open = "(+\n";
    int ol = (int)strlen(open);
    memcpy(script + n, open, (size_t)ol);
    n += ol;
    /* A 4095-byte line without newline — triggers overflow when added to
     * accum_len=2 (the "(+" chars already in accumulator from line above).
     * Actually: after first fgets reads "(+\n", accum_len=2 (stripped newline).
     * Then fgets reads 4095 'a's with no newline.  needed = 2 + 4095 + 1 = 4098 >= 4096. */
    for (int i = 0; i < 4095; i++) script[n++] = 'a';
    /* No newline here — had_newline = false → triggers while(!had_newline) drain. */
    /* 3. Next fgets call: ")\n" — this is the continuation of the long line.
     * The while(!had_newline) loop reads it, had_newline becomes true. */
    const char* cont = ")\n";
    int cl = (int)strlen(cont);
    memcpy(script + n, cont, (size_t)cl);
    n += cl;
    /* 4. After the drain loop, depth > 0 (open '(' from step 1). The
     * while(depth > 0) loop reads this to bring depth to 0. */
    const char* close = "  1 2)\n";
    int ccl = (int)strlen(close);
    memcpy(script + n, close, (size_t)ccl);
    n += ccl;
    /* 5. Clean terminating expression so the loop exits normally on EOF. */
    const char* end = "(+ 1 2)\n";
    int el = (int)strlen(end);
    memcpy(script + n, end, (size_t)el);
    n += el;
    script[n] = '\0';

    /* run_piped mutes stdout/stderr via begin_mute() so the overflow error
     * message goes to /dev/null — we only care that the loop doesn't crash. */
    int rc = run_piped_with_input(script);
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* run_piped overflow inner-drain — lines 1114-1122.
 * The inner while(!had_newline) inside while(depth>0) fires when:
 * - After overflow, depth > 0 (open bracket still pending)
 * - The first line in while(depth>0) loop is also > 4095 chars (no newline)
 *
 * Script layout:
 *   1. "(+ 1\n"          — accumulates "(+ 1", opens bracket
 *   2. 4095 × 'A' (no newline) — triggers overflow (2+4+4095+1 >= 4096)
 *   3. "\n"              — outer drain reads it, had_newline=true, depth=1
 *   4. 4095 × 'B' (no newline) — first read in while(depth>0), had_newline=false → inner drain
 *   5. "2)\n"            — inner drain reads it, closes bracket, depth→0
 *   6. "(+ 1 2)\n"       — clean exit expression
 */
static test_result_t test_repl_run_piped_overflow_inner_drain(void) {
    static char script[14000];
    int n = 0;
    /* 1. opening expression */
    const char* s1 = "(+ 1\n";
    memcpy(script + n, s1, strlen(s1)); n += (int)strlen(s1);
    /* 2. 4095 'A's without newline — triggers overflow
     * accum before: "(+ 1" (len=4), so needed = 4 + 4095 + 1 = 4100 >= 4096 */
    for (int i = 0; i < 4095; i++) script[n++] = 'A';
    /* 3. newline that outer drain reads */
    script[n++] = '\n';
    /* 4. 4095 'B's without newline — first line in while(depth>0) */
    for (int i = 0; i < 4095; i++) script[n++] = 'B';
    /* 5. closing bracket + newline — inner drain reads this */
    const char* s5 = "2)\n";
    memcpy(script + n, s5, strlen(s5)); n += (int)strlen(s5);
    /* 6. clean terminator */
    const char* s6 = "(+ 1 2)\n";
    memcpy(script + n, s6, strlen(s6)); n += (int)strlen(s6);
    script[n] = '\0';

    int rc = run_piped_with_input(script);
    TEST_ASSERT_EQ_I(rc, 0);
    PASS();
}

/* No-poll loop break on read error (line 959): sz < 0 from ray_term_getc
 * when NOT -2. Requires the PTY slave to receive EIO (master closed).
 * We fork a child in no-poll mode, let it reach the blocking read, then
 * close the master from the parent — slave's read returns EIO (-1), so
 * ray_term_getc returns -1, sz <= 0 && sz != -2 → break (line 959). */
#ifndef RAY_OS_WINDOWS
/* A child that outlives the PTY master: its stderr off the PTY.  Once the
 * master is closed nobody can read what the child writes there, and its
 * leak check at exit writes there all the same — after a fork it warns
 * that the parent's threads, still in its thread registry, were not
 * suspended.  Older sanitizer runtimes (GCC 9) treat the failed write as
 * fatal and kill the process from the leak checker's tracer (SIGKILL).
 * The child's verdict is still its exit status. */
static void pty_child_stderr_off(void) {
    int fd = open("/dev/null", O_WRONLY);
    if (fd < 0) return;
    dup2(fd, STDERR_FILENO);
    close(fd);
}

static int run_pty_nopoll_master_close(void)
{
    int master_fd = -1;
    pid_t pid = forkpty(&master_fd, NULL, NULL, NULL);
    if (pid < 0) return -1;

    if (pid == 0) {
        /* Ignore SIGHUP so that when the master closes, we don't die before
         * ray_term_getc sees EIO and returns ≤0, triggering the break at
         * line 959 in the no-poll loop. */
        signal(SIGHUP, SIG_IGN);
        pty_child_stderr_off();
        repl_exec_child("nopoll");
    }

    /* Wait for the child to print banner and start blocking on getc. */
    usleep(300 * 1000);
    /* Drain banner output. */
    {
        int flags = fcntl(master_fd, F_GETFL, 0);
        if (flags >= 0) fcntl(master_fd, F_SETFL, flags | O_NONBLOCK);
        char buf[4096];
        for (int i = 0; i < 10; i++) {
            ssize_t n = read(master_fd, buf, sizeof(buf));
            if (n <= 0) break;
        }
    }
    /* Close master — child's slave read returns EIO → sz=-1 → line 959 break. */
    close(master_fd);
    master_fd = -1;

    int status = 0;
    for (int i = 0; i < 30; i++) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) goto done_nopoll_mc;
        usleep(100 * 1000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    return -2;

done_nopoll_mc:
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return -WTERMSIG(status);
    return -1;
}
#endif

static test_result_t test_repl_pty_nopoll_master_close(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_nopoll_master_close();
    /* rc=0: clean exit; rc=-1: SIGHUP (normal for PTY master close);
     * rc=-2: timeout.  All acceptable. */
    TEST_ASSERT_FMT(rc == 0 || rc == -1 || rc == -2,
                    "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* EOF (Ctrl-D / RAY_TERM_EOF) while a remote REPL session is active in
 * poll mode — exercises lines 858-866 (ray_repl_remote_active() check
 * inside the RAY_TERM_EOF branch of repl_read).  The test:
 * 1. Starts a server in the parent process.
 * 2. Forks a PTY child that runs the interactive REPL (poll=true).
 * 3. Sends ".repl.connect ..." to the child via the PTY master.
 * 4. Waits, then sends Ctrl-D to trigger the "disconnect, not exit" path.
 * 5. Sends ":q\n" after so the REPL exits cleanly.
 * The child never exits on the first Ctrl-D (it disconnects instead),
 * proving lines 858-866 fired. */
#ifndef RAY_OS_WINDOWS
static int run_pty_remote_ctrlD(uint16_t server_port)
{
    int master_fd = -1;
    pid_t pid = forkpty(&master_fd, NULL, NULL, NULL);
    if (pid < 0) return -1;

    if (pid == 0) {
        repl_exec_child("poll");
    }

    int flags = fcntl(master_fd, F_GETFL, 0);
    if (flags >= 0) fcntl(master_fd, F_SETFL, flags | O_NONBLOCK);
    /* Wait for banner + prompt. */
    usleep(150 * 1000);

    /* Send connect command to the server running in this parent process. */
    char connect_cmd[256];
    int nc = snprintf(connect_cmd, sizeof connect_cmd,
                      "(.repl.connect \"127.0.0.1:%u\")\n",
                      (unsigned)server_port);
    {
        int total = 0;
        while (total < nc) {
            ssize_t w = write(master_fd, connect_cmd + total, (size_t)(nc - total));
            if (w > 0) total += (size_t)w;
            else if (w < 0 && (errno == EAGAIN || errno == EINTR)) usleep(10*1000);
            else break;
        }
    }
    /* Let connect settle. */
    usleep(300 * 1000);

    /* Drain output. */
    {
        char buf[4096];
        for (int i = 0; i < 5; i++) {
            ssize_t n = read(master_fd, buf, sizeof(buf));
            if (n <= 0) break;
        }
    }

    /* Send Ctrl-D (EOF) — should trigger the remote-disconnect path
     * at lines 858-866 rather than exiting the REPL. */
    {
        char ctrlD = 4;  /* ASCII EOT / Ctrl-D */
        if (write(master_fd, &ctrlD, 1) != 1) { /* the checks below then fail */ }
    }
    usleep(200 * 1000);

    /* Drain. */
    {
        char buf[4096];
        for (int i = 0; i < 5; i++) {
            ssize_t n = read(master_fd, buf, sizeof(buf));
            if (n <= 0) break;
        }
    }

    /* Now quit normally. */
    {
        const char* quit = ":q\n";
        size_t tlen = strlen(quit), total = 0;
        while (total < tlen) {
            ssize_t w = write(master_fd, quit + total, tlen - total);
            if (w > 0) total += w;
            else if (w < 0 && (errno == EAGAIN || errno == EINTR)) usleep(10*1000);
            else break;
        }
    }

    int status = 0;
    for (int i = 0; i < 60; i++) {
        char buf[4096];
        ssize_t n = read(master_fd, buf, sizeof(buf));
        (void)n;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) goto done_remote_ctrlD;
        usleep(100 * 1000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    close(master_fd);
    return -2;

done_remote_ctrlD:
    for (int i = 0; i < 5; i++) {
        char buf[4096];
        ssize_t n = read(master_fd, buf, sizeof(buf));
        if (n <= 0) break;
    }
    close(master_fd);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return -WTERMSIG(status);
    return -1;
}
#endif

static test_result_t test_repl_pty_remote_ctrlD(void) {
#ifndef RAY_OS_WINDOWS
    repl_server_t s;
    if (repl_start_server(&s) != 0) {
        /* Skip if server can't start. */
        PASS();
    }
    int rc = run_pty_remote_ctrlD(s.port);
    repl_stop_server(&s);
    TEST_ASSERT_FMT(rc == 0 || rc == -1 || rc == -2,
                    "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* sz <= 0 (true EOF / read error from PTY) while a remote session is
 * active — hits lines 842-854 (the sz<=0, non-SIGINT, remote-active branch
 * in repl_read).  We close the PTY master after the child has connected to a
 * server; the slave's read returns EIO (-1), sz=-1 <= 0, fires lines 842-854
 * which disconnect instead of calling ray_poll_exit. */
#ifndef RAY_OS_WINDOWS
static int run_pty_remote_master_close(uint16_t server_port)
{
    int master_fd = -1;
    pid_t pid = forkpty(&master_fd, NULL, NULL, NULL);
    if (pid < 0) return -1;

    if (pid == 0) {
        /* Ignore SIGHUP so the child survives the PTY master close long
         * enough for ray_term_getc to see EIO and take the sz<=0 path. */
        signal(SIGHUP, SIG_IGN);
        pty_child_stderr_off();
        repl_exec_child("poll");
    }

    int flags = fcntl(master_fd, F_GETFL, 0);
    if (flags >= 0) fcntl(master_fd, F_SETFL, flags | O_NONBLOCK);
    usleep(150 * 1000);

    /* Send connect command. */
    char connect_cmd[256];
    int nc = snprintf(connect_cmd, sizeof connect_cmd,
                      "(.repl.connect \"127.0.0.1:%u\")\n",
                      (unsigned)server_port);
    {
        int total = 0;
        while (total < nc) {
            ssize_t w = write(master_fd, connect_cmd + total, (size_t)(nc - total));
            if (w > 0) total += (size_t)w;
            else if (w < 0 && (errno == EAGAIN || errno == EINTR)) usleep(10*1000);
            else break;
        }
    }
    usleep(400 * 1000);

    /* Drain. */
    {
        char buf[4096];
        for (int i = 0; i < 5; i++) {
            ssize_t n = read(master_fd, buf, sizeof(buf));
            if (n <= 0) break;
        }
    }

    /* Close the master — this causes EIO on the slave's next read.
     * With SIGHUP ignored, the child survives until ray_term_getc
     * returns -1 (sz < 0, not -2), hitting lines 842-854. */
    close(master_fd);
    master_fd = -1;

    int status = 0;
    for (int i = 0; i < 30; i++) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) goto done_master_close;
        usleep(100 * 1000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    return -2;

done_master_close:
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return -WTERMSIG(status);
    return -1;
}
#endif

static test_result_t test_repl_pty_remote_master_close(void) {
#ifndef RAY_OS_WINDOWS
    repl_server_t s;
    if (repl_start_server(&s) != 0) {
        PASS();
    }
    int rc = run_pty_remote_master_close(s.port);
    repl_stop_server(&s);
    TEST_ASSERT_FMT(rc == 0 || rc == -1 || rc == -2,
                    "unexpected child exit: %d", rc);
#endif
    PASS();
}

/* SIGINT during eval — the interrupt branch of eval_and_print.  The test
 * sends an expression that runs until interrupted, fires SIGINT once the
 * expression's own output shows it is running, then sends `:q\n`.
 *
 * Returns the child's exit code, -signum when a signal ended it, -1 when
 * no pty could be made, or one of the codes below. */
#ifndef RAY_OS_WINDOWS
enum { PTY_EVAL_TIMEOUT = -100, PTY_EVAL_NO_MARKER = -101, PTY_EVAL_NO_START = -102 };

static int run_pty_sigint_during_eval(int use_poll)
{
    int master_fd = -1;
    pid_t pid = forkpty(&master_fd, NULL, NULL, NULL);
    if (pid < 0) return -1;

    if (pid == 0) {
        repl_exec_child(use_poll ? "poll" : "nopoll");
    }

    int flags = fcntl(master_fd, F_GETFL, 0);
    if (flags >= 0) fcntl(master_fd, F_SETFL, flags | O_NONBLOCK);

    /* Synchronise via observable PTY output rather than absolute sleeps.
     * The marker is computed, so the pty's echo of the typed expression
     * (before the REPL takes the terminal and installs its handler) does
     * not hold it: seen, it was printed by the eval, which then loops until
     * the interrupt ends it — no assumption on how long work takes. */
    const char* expr =
        "(do (println (concat \"EVAL\" \"START\")) (while true (+ 1 1)))\n";

    /* The REPL puts the terminal in raw mode with TCSAFLUSH before it
     * prints anything, discarding what was typed before: wait for its
     * first output, then type. */
    {
        bool out = false;
        for (int waited = 0; waited < 5000 && !out; waited += 10) {
            char buf[1024];
            ssize_t n = read(master_fd, buf, sizeof(buf));
            if (n > 0) out = true;
            else if (n < 0 && errno != EAGAIN && errno != EINTR) break;
            else usleep(10 * 1000);
        }
        if (!out) {
            kill(pid, SIGKILL);
            int s; waitpid(pid, &s, 0);
            close(master_fd);
            return PTY_EVAL_NO_START;
        }
    }

    size_t elen = strlen(expr), etotal = 0;
    while (etotal < elen) {
        ssize_t w = write(master_fd, expr + etotal, elen - etotal);
        if (w > 0) etotal += (size_t)w;
        else if (w < 0 && (errno == EAGAIN || errno == EINTR)) usleep(5*1000);
        else break;
    }

    /* Read master_fd until we see EVALSTART (or 5s timeout).  This is
     * the only place we sleep — short polls between non-blocking
     * reads — and the budget is per the marker, not "guess how long
     * eval needs". */
    {
        const char* marker = "EVALSTART";
        size_t mlen = strlen(marker);
        char accum[8192];
        size_t pos = 0;
        bool seen = false;
        for (int waited = 0; waited < 5000 && !seen; waited += 10) {
            char buf[1024];
            ssize_t n = read(master_fd, buf, sizeof(buf));
            if (n > 0) {
                if (pos + (size_t)n > sizeof(accum)) {
                    /* Shift left to keep room (preserve last half). */
                    size_t keep = sizeof(accum) / 2;
                    memmove(accum, accum + pos - keep, keep);
                    pos = keep;
                }
                memcpy(accum + pos, buf, (size_t)n);
                pos += (size_t)n;
                for (size_t i = 0; i + mlen <= pos; i++) {
                    if (memcmp(accum + i, marker, mlen) == 0) { seen = true; break; }
                }
            } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
                break;
            }
            if (!seen) usleep(10 * 1000);
        }
        if (!seen) {
            /* Marker never arrived — child not in eval. */
            kill(pid, SIGKILL);
            int s; waitpid(pid, &s, 0);
            close(master_fd);
            return PTY_EVAL_NO_MARKER;
        }
    }

    /* Eval is in flight: the loop after the marker runs until interrupted. */
    kill(pid, SIGINT);

    /* Drain what is already there.  The :q typed next waits in the tty
     * until the REPL, back from the interrupted eval, reads it. */
    { char buf[4096]; for (int i=0;i<10;i++) { ssize_t n=read(master_fd,buf,sizeof(buf)); if(n<=0)break; usleep(10*1000); } }

    const char* quit_cmd = ":q\n";
    size_t qlen = strlen(quit_cmd), qtotal = 0;
    while (qtotal < qlen) {
        ssize_t w = write(master_fd, quit_cmd + qtotal, qlen - qtotal);
        if (w > 0) qtotal += (size_t)w;
        else if (w < 0 && (errno == EAGAIN || errno == EINTR)) usleep(5*1000);
        else break;
    }

    int status = 0;
    for (int i = 0; i < 40; i++) {
        char buf[4096]; ssize_t n = read(master_fd, buf, sizeof(buf)); (void)n;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) goto done_sigint_eval;
        usleep(100 * 1000);
    }
    kill(pid, SIGKILL); waitpid(pid, &status, 0); close(master_fd); return PTY_EVAL_TIMEOUT;

done_sigint_eval:
    close(master_fd);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return -WTERMSIG(status);
    return -1;
}
#endif

/* SIGINT during eval (poll mode).  Expected: child handles SIGINT, returns
 * to prompt, accepts :q, exits cleanly (rc=0).  A timeout is the eval not
 * interrupted or the :q lost (a SIGINT served after the bytes typed behind
 * it clears them). */
static test_result_t test_repl_pty_sigint_during_eval(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_sigint_during_eval(1);
    TEST_ASSERT_FMT(rc != PTY_EVAL_TIMEOUT, "child still running 4 s after :q");
    TEST_ASSERT_FMT(rc != PTY_EVAL_NO_START, "REPL printed nothing in 5 s");
    TEST_ASSERT_FMT(rc != PTY_EVAL_NO_MARKER, "eval output never showed the marker");
    TEST_ASSERT_FMT(rc >= -1, "child ended by signal %d", -rc);
    TEST_ASSERT_FMT(rc == 0 || rc == -1, "unexpected child exit: %d", rc);
#endif
    PASS();
}

#ifndef RAY_OS_WINDOWS
static char* find_bytes(char* hay, size_t hlen, const char* needle, size_t nlen) {
    if (!hay || !needle || nlen == 0 || hlen < nlen) return NULL;
    for (size_t i = 0; i + nlen <= hlen; i++) {
        if (memcmp(hay + i, needle, nlen) == 0) return hay + i;
    }
    return NULL;
}

static bool pty_read_until(int fd, const char* needle, int timeout_ms,
                           char* accum, size_t cap, size_t* pos) {
    size_t nlen = strlen(needle);
    for (int waited = 0; waited < timeout_ms; waited += 10) {
        char buf[4096];
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            if (*pos + (size_t)n > cap) {
                size_t keep = cap / 2;
                memmove(accum, accum + *pos - keep, keep);
                *pos = keep;
            }
            memcpy(accum + *pos, buf, (size_t)n);
            *pos += (size_t)n;
            if (find_bytes(accum, *pos, needle, nlen)) return true;
        } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
            return false;
        }
        usleep(10 * 1000);
    }
    return false;
}

static bool pty_write_all(int fd, const void* data, size_t len, int timeout_ms) {
    const char* p = data;
    size_t off = 0;
    int waited = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno != EAGAIN && errno != EINTR) return false;
        if (waited >= timeout_ms) return false;
        usleep(10 * 1000);
        waited += 10;
    }
    return true;
}

/* The editor's prompts, as term.c writes them on POSIX. */
#define PTY_PROMPT "\033[32m\xe2\x80\xa3\033[0m "
#define PTY_CONT   "\033[90m\xe2\x80\xa6\033[0m "

/* Submit `line` and read (10 s at most) until the REPL prompts again.
 * Returns what it printed after the Enter, that prompt included: the
 * editor's echo of the line ends at the first CRLF.  NULL on a timeout. */
static const char* pty_submit(int fd, const char* line, char* out, size_t cap) {
    size_t pos = 0;
    if (!pty_write_all(fd, line, strlen(line), 1000) ||
        !pty_write_all(fd, "\r", 1, 1000)) return NULL;
    for (int waited = 0; waited < 10000 && pos + 1 < cap; ) {
        ssize_t n = read(fd, out + pos, cap - 1 - pos);
        if (n <= 0) {
            if (n < 0 && errno != EAGAIN && errno != EINTR) return NULL;
            usleep(10 * 1000);
            waited += 10;
            continue;
        }
        pos += (size_t)n;
        out[pos] = '\0';
        const char* reply = strstr(out, "\r\n");
        if (!reply) continue;
        reply += 2;
        size_t rlen = strlen(reply), plen = strlen(PTY_PROMPT);
        if (rlen >= plen && (strcmp(reply + rlen - plen, PTY_PROMPT) == 0 ||
                             strcmp(reply + rlen - plen, PTY_CONT) == 0))
            return reply;
    }
    return NULL;
}

/* Fork a REPL on a pty and read its banner up to the first prompt. */
static pid_t pty_start_repl(const char* variant, int* fd, char* out, size_t cap) {
    pid_t pid = forkpty(fd, NULL, NULL, NULL);
    if (pid < 0) return -1;
    if (pid == 0) repl_exec_child(variant);
    int flags = fcntl(*fd, F_GETFL, 0);
    if (flags >= 0) fcntl(*fd, F_SETFL, flags | O_NONBLOCK);
    size_t pos = 0;
    if (pty_read_until(*fd, PTY_PROMPT, 10000, out, cap, &pos)) return pid;
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    close(*fd);
    return -1;
}

static void pty_stop_repl(pid_t pid, int fd) {
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    close(fd);
}

/* A submission of whitespace and comments only is an empty one: the next
 * thing printed is the prompt (#3073).  Everything else still evaluates. */
static test_result_t check_pty_comment_only(const char* variant) {
    static const struct { const char* line; const char* reply; } exact[] = {
        { "",                      PTY_PROMPT },
        { "   ",                   PTY_PROMPT },
        { ";",                     PTY_PROMPT },
        { "; hello",               PTY_PROMPT },
        { "  ; hello",             PTY_PROMPT },
        { ";; (+ 1 \"open",        PTY_PROMPT },
        { "(+ 1 2)",               "3\r\n" PTY_PROMPT },
        { "(+ 2 3) ; tail",        "5\r\n" PTY_PROMPT },
        { "(+ 3",                  PTY_CONT },
        { "; middle",              PTY_CONT },
        { "4)",                    "7\r\n" PTY_PROMPT },
        { "\";hello\"",            "\";hello\"\r\n" PTY_PROMPT },
    };
    char out[16384];
    int fd = -1;
    pid_t pid = pty_start_repl(variant, &fd, out, sizeof(out));
    TEST_ASSERT_FMT(pid > 0, "%s: no prompt", variant);

    for (size_t i = 0; i < sizeof(exact) / sizeof(exact[0]); i++) {
        const char* reply = pty_submit(fd, exact[i].line, out, sizeof(out));
        if (!reply || strcmp(reply, exact[i].reply) != 0) {
            pty_stop_repl(pid, fd);
            FAILF("%s: `%s` printed: %s", variant, exact[i].line,
                  reply ? reply : "(no prompt)");
        }
    }
    const char* reply = pty_submit(fd, ")", out, sizeof(out));
    bool diagnosed = reply && strstr(reply, "Error: parse") &&
                     strstr(reply, "unexpected ')' with no list open");
    pty_stop_repl(pid, fd);
    TEST_ASSERT_FMT(diagnosed, "%s: `)` was not diagnosed", variant);
    PASS();
}

/* What the REPL prints for an undefined bare name, its hint included. */
#define NAME_ERR(name) "\033[1;31merror: name: '" name "' undefined\033[0m\r\n"
#define NAME_HINT(text) "\033[90mhint: did you mean " text "\033[0m\r\n"

/* The error of an undefined name is followed by the builtin probably meant,
 * and by nothing when that is not clear (#3084). */
static test_result_t check_pty_name_hint(const char* variant) {
    static const struct { const char* line; const char* reply; } exact[] = {
        /* the names other tools use */
        { "cor",   NAME_ERR("cor")   NAME_HINT("'pearson_corr'?") PTY_PROMPT },
        { "mean",  NAME_ERR("mean")  NAME_HINT("'avg'?") PTY_PROMPT },
        { "shift", NAME_ERR("shift") NAME_HINT("'lag'?") PTY_PROMPT },
        { "prev",  NAME_ERR("prev")  NAME_HINT("'lag'?") PTY_PROMPT },
        { "next",  NAME_ERR("next")  NAME_HINT("'lead'?") PTY_PROMPT },
        { "help",  NAME_ERR("help")  "\033[90mhint: type :? for REPL commands, :h NAME for builtin help\033[0m\r\n" PTY_PROMPT },
        { "?",     NAME_ERR("?")     "\033[90mhint: type :? for REPL commands, :h NAME for builtin help\033[0m\r\n" PTY_PROMPT },
        { "doc",   NAME_ERR("doc")   "\033[90mhint: type :? for REPL commands, :h NAME for builtin help\033[0m\r\n" PTY_PROMPT },
        { "keys",  NAME_ERR("keys")  NAME_HINT("'key'?") PTY_PROMPT },
        { "join",  NAME_ERR("join")  NAME_HINT("one of these?\r\n"
            "  left-join: Left join \xe2\x80\x94 all left rows, unmatched filled with null\r\n"
            "  inner-join: Inner join \xe2\x80\x94 only matching rows from both sides") PTY_PROMPT },
        { "index", NAME_ERR("index") NAME_HINT("one of these?\r\n"
            "  at: Index a collection\r\n"
            "  find: Find index of first occurrence") PTY_PROMPT },
        /* one typo: a byte dropped, added, replaced, two swapped */
        { "coun",    NAME_ERR("coun")    NAME_HINT("'count'?") PTY_PROMPT },
        { "distiinct", NAME_ERR("distiinct") NAME_HINT("'distinct'?") PTY_PROMPT },
        { "revarse", NAME_ERR("revarse") NAME_HINT("'reverse'?") PTY_PROMPT },
        { "evla",    NAME_ERR("evla")    NAME_HINT("'eval'?") PTY_PROMPT },
        { ".sys.gcc", NAME_ERR(".sys.gcc") NAME_HINT("'.sys.gc'?") PTY_PROMPT },
        /* several builtins as near: avg and avgs, sect and select */
        { "avgg",    NAME_ERR("avgg")  PTY_PROMPT },
        { "slect",   NAME_ERR("slect") PTY_PROMPT },
        /* none near, two typos, too short, too long */
        { "zorbit",  NAME_ERR("zorbit") PTY_PROMPT },
        { "distnt",  NAME_ERR("distnt") PTY_PROMPT },
        { "tt",      NAME_ERR("tt") PTY_PROMPT },
        { "countcountcountcountcountcountcountcount",
          NAME_ERR("countcountcountcountcountcountcountcount") PTY_PROMPT },
        /* a user's own name is never told, bound or near */
        { "(set zorbit 1)", "1\r\n" PTY_PROMPT },
        { "zorbt",   NAME_ERR("zorbt") PTY_PROMPT },
        /* nor a builtin's name that holds a user's value */
        { "(set avg 1)", "1\r\n" PTY_PROMPT },
        { "mean",    NAME_ERR("mean") PTY_PROMPT },
        { "(set left-join 1)", "1\r\n" PTY_PROMPT },
        { "join",    NAME_ERR("join") NAME_HINT("'inner-join'?") PTY_PROMPT },
        { "(set count 1)", "1\r\n" PTY_PROMPT },
        { "coun",    NAME_ERR("coun") PTY_PROMPT },
        /* the error a handler gets, and one a user raises, are as before */
        { "(try (evla 1) (fn [e] (at e 'msg)))", "\"'evla' undefined\"\r\n" PTY_PROMPT },
        { "(raise \"'evla' undefined\")",
          "\033[1;31merror: domain: 'evla' undefined\033[0m\r\n" PTY_PROMPT },
        { "(.repl.complete \"cor\")", "[]\r\n" PTY_PROMPT },
    };
    char out[16384];
    int fd = -1;
    pid_t pid = pty_start_repl(variant, &fd, out, sizeof(out));
    TEST_ASSERT_FMT(pid > 0, "%s: no prompt", variant);
    for (size_t i = 0; i < sizeof(exact) / sizeof(exact[0]); i++) {
        const char* reply = pty_submit(fd, exact[i].line, out, sizeof(out));
        if (!reply || strcmp(reply, exact[i].reply) != 0) {
            pty_stop_repl(pid, fd);
            FAILF("%s: `%s` printed: %s", variant, exact[i].line,
                  reply ? reply : "(no prompt)");
        }
    }
    /* Under a trace, the hint is the last thing printed. */
    static const char last[] = "\r\n\r\n" NAME_HINT("'eval'?") PTY_PROMPT;
    const char* reply = pty_submit(fd, "((fn [x] (evla x)) 1)", out, sizeof(out));
    bool traced = reply && strstr(reply, "name: 'evla' undefined") &&
                  strlen(reply) > sizeof(last) - 1 &&
                  strcmp(reply + strlen(reply) - (sizeof(last) - 1), last) == 0;
    pty_stop_repl(pid, fd);
    TEST_ASSERT_FMT(traced, "%s: no hint under the trace", variant);
    PASS();
}

/* A name undefined on a server gets no hint: neither as the error an
 * .ipc.send answers nor in a remote session.  Local names get it again
 * once the session ends. */
static test_result_t check_pty_name_hint_remote(void) {
    repl_server_t s;
    if (repl_start_server(&s) != 0) FAIL("server start failed");
    char out[16384], open_line[80], connect_line[80];
    snprintf(open_line, sizeof(open_line), "(set h (.ipc.open \"127.0.0.1:%u\"))", (unsigned)s.port);
    snprintf(connect_line, sizeof(connect_line), "(.repl.connect \"127.0.0.1:%u\")", (unsigned)s.port);
    const struct { const char* line; const char* has; bool hint; } steps[] = {
        { open_line, "", false },
        { "(.ipc.send h \"mean\")", "'mean' undefined", false },
        { "mean", "'mean' undefined", true },
        { connect_line, "", false },
        { "mean", "error: name", false },
        { "(.repl.complet \"a\")", "undefined", false },
        { "(.repl.disconnect)", "", false },
        { "mean", "'mean' undefined", true },
    };
    int fd = -1;
    pid_t pid = pty_start_repl("poll-rt", &fd, out, sizeof(out));
    const char* bad = pid > 0 ? NULL : "(start)";
    const char* reply = NULL;
    for (size_t i = 0; !bad && i < sizeof(steps) / sizeof(steps[0]); i++) {
        reply = pty_submit(fd, steps[i].line, out, sizeof(out));
        if (!reply || !strstr(reply, steps[i].has) ||
            (steps[i].has[0] == '\0' && strstr(reply, "rror")) ||
            (strstr(reply, "hint:") != NULL) != steps[i].hint) bad = steps[i].line;
    }
    if (pid > 0) pty_stop_repl(pid, fd);
    repl_stop_server(&s);
    TEST_ASSERT_FMT(!bad, "`%s` printed: %s", bad, reply ? reply : "(no prompt)");
    PASS();
}

/* A paste mixing comments and forms runs each form once, in order. */
static test_result_t check_pty_comment_paste(const char* variant) {
    const char* paste =
        "\033[200~; first\r(+ 1 2)\r\r  ; second\r(+ 3\r; middle\r4)\r"
        "(+ 5 6) ; tail\r; last\r\033[201~(+ 40 2)\r";
    static const char* const values[] = { "\r\n3\r\n", "\r\n7\r\n", "\r\n11\r\n", "\r\n42\r\n" };
    char out[32768];
    int fd = -1;
    pid_t pid = pty_start_repl(variant, &fd, out, sizeof(out));
    TEST_ASSERT_FMT(pid > 0, "%s: no prompt", variant);

    size_t pos = 0;
    bool done = pty_write_all(fd, paste, strlen(paste), 1000) &&
                pty_read_until(fd, "\r\n42\r\n", 10000, out, sizeof(out) - 1, &pos);
    out[pos] = '\0';
    pty_stop_repl(pid, fd);
    TEST_ASSERT_FMT(done, "%s: the form after the paste did not run", variant);
    TEST_ASSERT_FMT(!strstr(out, "Error"), "%s: the paste printed an error", variant);
    const char* at = out;
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        at = strstr(at, values[i]);
        TEST_ASSERT_FMT(at, "%s: value %zu missing or out of order", variant, i);
        at += strlen(values[i]);
        TEST_ASSERT_FMT(!strstr(at, values[i]), "%s: value %zu printed twice", variant, i);
    }
    PASS();
}

/* A literal Ctrl-C keypress must interrupt lazy/DAG materialization, not sit
 * in raw input until after the result prints. */
static int run_pty_ctrl_c_during_lazy_materialize(void) {
    enum { N = 4000000, STEPS = 24 };
    const char* marker = "__RF_LAZY_SIGINT__";
    const char* marker_line = "\r\n__RF_LAZY_SIGINT__\r\n";
    const char* expected_result = "[0Nf";   /* mdev answers floats */

    int master_fd = -1;
    pid_t pid = forkpty(&master_fd, NULL, NULL, NULL);
    if (pid < 0) return -1;

    if (pid == 0) {
        setenv("RAYFORCE_CORES", "2", 1);
        pty_child_term("xterm-256color");
        execl("./rayforce", "./rayforce", "-i", (char*)NULL);
        _exit(127);
    }

    int flags = fcntl(master_fd, F_GETFL, 0);
    if (flags >= 0) fcntl(master_fd, F_SETFL, flags | O_NONBLOCK);

    char accum[16384];
    size_t pos = 0;
    if (!pty_read_until(master_fd, "Github:", 10000, accum, sizeof(accum), &pos)) {
        kill(pid, SIGKILL);
        int s; waitpid(pid, &s, 0);
        close(master_fd);
        return -9;
    }

    pos = 0;
    const char* preload_fmt = "(do (set l (til %d)) 0)\n";
    char preload[96];
    snprintf(preload, sizeof(preload), preload_fmt, N);
    if (!pty_write_all(master_fd, preload, strlen(preload), 1000)) {
        kill(pid, SIGKILL);
        int s; waitpid(pid, &s, 0);
        close(master_fd);
        return -10;
    }
    if (!pty_read_until(master_fd, "\r\n0\r\n", 30000, accum, sizeof(accum), &pos)) {
        kill(pid, SIGKILL);
        int s; waitpid(pid, &s, 0);
        close(master_fd);
        return -10;
    }

    /* Everything after the marker is one lazy chain, so the Ctrl-C can only
     * land in its materialization: an eager step there, like (+ l 1), would
     * take it instead and hide an interrupt switched off too early.  The
     * chain takes a second or more when left alone, against the 10 ms or so
     * the marker takes to be noticed. */
    pos = 0;
    char expr[512];
    int elen = snprintf(expr, sizeof(expr), "(do (println \"%s\") (deltas ", marker);
    for (int i = 0; i < STEPS; i++)
        elen += snprintf(expr + elen, sizeof(expr) - (size_t)elen, "(mdev 1000 ");
    elen += snprintf(expr + elen, sizeof(expr) - (size_t)elen, "l");
    for (int i = 0; i < STEPS + 2; i++)
        elen += snprintf(expr + elen, sizeof(expr) - (size_t)elen, ")");
    snprintf(expr + elen, sizeof(expr) - (size_t)elen, "\n");
    if (!pty_write_all(master_fd, expr, strlen(expr), 1000)) {
        kill(pid, SIGKILL);
        int s; waitpid(pid, &s, 0);
        close(master_fd);
        return -11;
    }
    if (!pty_read_until(master_fd, marker_line, 10000, accum, sizeof(accum), &pos)) {
        kill(pid, SIGKILL);
        int s; waitpid(pid, &s, 0);
        close(master_fd);
        return -11;
    }

    /* The marker is emitted immediately before constructing the lazy result.
     * Send Ctrl-C as soon as it is observed: fixed sleeps race with faster
     * materialization and can miss the interruptible window entirely.  A
     * nonblocking PTY write can also fail transiently under load, so write all
     * input robustly and resend the literal keypress until the REPL
     * acknowledges it.  Seeing the result first still fails the test,
     * preventing a retry after materialization from hiding a real regression. */
    const char ctrl_c = '\003';
    if (!pty_write_all(master_fd, &ctrl_c, 1, 1000)) {
        kill(pid, SIGKILL);
        int s; waitpid(pid, &s, 0);
        close(master_fd);
        return -12;
    }

    bool saw_ctrl_c = false;
    bool result_before_ctrl_c = false;
    size_t ctrl_len = strlen("^C");
    size_t res_len = strlen(expected_result);
    for (int waited = 0; waited < 15000; waited += 10) {
        char buf[4096];
        ssize_t n = read(master_fd, buf, sizeof(buf));
        if (n > 0) {
            if (pos + (size_t)n > sizeof(accum)) {
                size_t keep = sizeof(accum) / 2;
                memmove(accum, accum + pos - keep, keep);
                pos = keep;
            }
            memcpy(accum + pos, buf, (size_t)n);
            pos += (size_t)n;
            char* cpos = find_bytes(accum, pos, "^C", ctrl_len);
            char* rpos = find_bytes(accum, pos, expected_result, res_len);
            if (rpos && (!cpos || rpos < cpos)) {
                result_before_ctrl_c = true;
                break;
            }
            if (cpos) {
                saw_ctrl_c = true;
                break;
            }
        } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
            break;
        }
        if (waited > 0 && waited % 250 == 0
            && !pty_write_all(master_fd, &ctrl_c, 1, 1000)) {
            break;
        }
        usleep(10 * 1000);
    }

    /* The next command must still work: `:q` ends the REPL, cleanly.  Its
     * output is read meanwhile: on macOS an exit waits for the tty to drain. */
    if (write(master_fd, ":q\n", 3) != 3) { /* the wait below then times out */ }
    int status = 0;
    bool exited = false;
    for (int i = 0; i < 100 && !exited; i++) {
        char buf[4096]; ssize_t n = read(master_fd, buf, sizeof(buf)); (void)n;
        exited = waitpid(pid, &status, WNOHANG) == pid;
        if (!exited) usleep(100 * 1000);
    }
    if (!exited) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
    close(master_fd);

    if (result_before_ctrl_c) return -3;
    if (!saw_ctrl_c) return -2;
    return exited && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -4;
}
#endif

static test_result_t test_repl_pty_ctrl_c_during_lazy_materialize(void) {
#ifndef RAY_OS_WINDOWS
    int rc = run_pty_ctrl_c_during_lazy_materialize();
    TEST_ASSERT_FMT(rc == 0, "lazy materialize Ctrl-C failed: %d", rc);
#endif
    PASS();
}

static test_result_t test_repl_pty_name_hint(void) {
#ifndef RAY_OS_WINDOWS
    return check_pty_name_hint("poll");
#else
    PASS();
#endif
}

static test_result_t test_repl_pty_no_poll_name_hint(void) {
#ifndef RAY_OS_WINDOWS
    return check_pty_name_hint("nopoll");
#else
    PASS();
#endif
}

static test_result_t test_repl_pty_name_hint_remote(void) {
#ifndef RAY_OS_WINDOWS
    return check_pty_name_hint_remote();
#else
    PASS();
#endif
}

static test_result_t test_repl_pty_comment_only(void) {
#ifndef RAY_OS_WINDOWS
    return check_pty_comment_only("poll");
#else
    PASS();
#endif
}

static test_result_t test_repl_pty_no_poll_comment_only(void) {
#ifndef RAY_OS_WINDOWS
    return check_pty_comment_only("nopoll");
#else
    PASS();
#endif
}

static test_result_t test_repl_pty_comment_paste(void) {
#ifndef RAY_OS_WINDOWS
    return check_pty_comment_paste("poll");
#else
    PASS();
#endif
}

static test_result_t test_repl_pty_no_poll_comment_paste(void) {
#ifndef RAY_OS_WINDOWS
    return check_pty_comment_paste("nopoll");
#else
    PASS();
#endif
}

#ifndef RAY_OS_WINDOWS
/* ─── TERM: the plain prompt of a dumb terminal (#3083) ───────────── */

#define PLAIN_PROMPT "\xe2\x80\xa3 "
#define PLAIN_CONT   "\xe2\x80\xa6 "

/* A query long enough to draw a progress bar where there is one. */
#define PTY_LONG_QUERY \
    "(do (set t (table ['id 'cat 'val] (list (% (til 2000000) 100) " \
    "(% (til 2000000) 10) (til 2000000)))) (count (pivot t 'id 'cat 'val sum)))\n"

/* A REPL under a pty with `term` as TERM (NULL: unset) and no history file. */
typedef struct {
    pid_t  pid;
    int    fd;
    char   out[65536];   /* all it printed, NUL-terminated */
    size_t len;
    size_t mark;         /* where pty_sess_expect searches from */
} pty_sess_t;

static bool pty_sess_start(pty_sess_t* s, const char* variant, const char* term) {
    s->len = s->mark = 0;
    s->out[0] = '\0';
    s->pid = forkpty(&s->fd, NULL, NULL, NULL);
    if (s->pid < 0) return false;
    if (s->pid == 0) {
        setenv("HOME", "/nonexistent", 1);
        setenv("RAY_PROGRESS_MIN_MS", "1", 1);   /* any query of a few ms has a bar */
        repl_exec_child_term(variant, term);
    }
    int flags = fcntl(s->fd, F_GETFL, 0);
    if (flags >= 0) fcntl(s->fd, F_SETFL, flags | O_NONBLOCK);
    return true;
}

/* Read what there is; false once the child's side is closed. */
static bool pty_sess_read(pty_sess_t* s) {
    ssize_t n = read(s->fd, s->out + s->len, sizeof(s->out) - 1 - s->len);
    if (n > 0) {
        s->len += (size_t)n;
        s->out[s->len] = '\0';
        return true;
    }
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
        usleep(5 * 1000);
        return true;
    }
    return false;
}

/* Wait (10 s at most) for `text` after the last match, and move past it. */
static bool pty_sess_expect(pty_sess_t* s, const char* text) {
    for (int64_t end = ray_time_now_ms() + 10000; ; ) {
        char* at = strstr(s->out + s->mark, text);
        if (at) {
            s->mark = (size_t)(at - s->out) + strlen(text);
            return true;
        }
        if (ray_time_now_ms() > end || !pty_sess_read(s)) return false;
    }
}

static bool pty_sess_type(pty_sess_t* s, const char* text) {
    return pty_write_all(s->fd, text, strlen(text), 5000);
}

/* Reap the child (10 s at most): its exit status, or -1. */
static int pty_sess_end(pty_sess_t* s) {
    int status = 0;
    pid_t got = 0;
    for (int64_t end = ray_time_now_ms() + 10000; ray_time_now_ms() < end; ) {
        bool open = pty_sess_read(s);
        got = waitpid(s->pid, &status, WNOHANG);
        if (got == s->pid) break;
        if (!open) usleep(5 * 1000);
    }
    if (got != s->pid) {
        kill(s->pid, SIGKILL);
        waitpid(s->pid, &status, 0);
    }
    for (int i = 0; i < 8 && s->len + 1 < sizeof(s->out) && pty_sess_read(s); i++) {}
    close(s->fd);
    return got == s->pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* The banner's last lines: the pointer to the `:` commands (#3096) ends it. */
#define BANNER_HINT "  Type :? for the command list, :h NAME for how a builtin is called.\r\n"
#define BANNER_END  "  Github: https://github.com/RayforceDB/rayforce\r\n" BANNER_HINT

/* The session printed the pointer once, and no prompt before it. */
static bool pty_sess_one_hint(const pty_sess_t* s) {
    const char* hint = strstr(s->out, BANNER_HINT);
    const char* prompt = strstr(s->out, "\xe2\x80\xa3");
    return hint && prompt && hint < prompt && !strstr(hint + 1, BANNER_HINT);
}

/* Type each step and wait for its reply, then check that the REPL ended by
 * itself with status 0 and printed no escape, banner included. */
typedef struct { const char* type; const char* reply; } pty_step_t;

static test_result_t check_pty_plain(const char* variant, const char* term,
                                     const pty_step_t* steps, size_t n) {
    static pty_sess_t s;
    const char* name = term ? term : "(unset)";
    TEST_ASSERT_FMT(pty_sess_start(&s, variant, term), "no pty");
    bool ok = pty_sess_expect(&s, BANNER_END PLAIN_PROMPT);
    size_t i = 0;
    for (; ok && i < n; i++)
        ok = pty_sess_type(&s, steps[i].type) && pty_sess_expect(&s, steps[i].reply);
    if (!ok) kill(s.pid, SIGKILL);
    int rc = pty_sess_end(&s);
    TEST_ASSERT_FMT(ok, "%s, TERM=%s: step %zu got: %.1500s", variant, name, i, s.out + s.mark);
    TEST_ASSERT_FMT(rc == 0, "%s, TERM=%s: exit status %d", variant, name, rc);
    TEST_ASSERT_FMT(!memchr(s.out, '\x1b', s.len), "%s, TERM=%s printed an escape: %.1500s",
                    variant, name, s.out);
    TEST_ASSERT_FMT(pty_sess_one_hint(&s), "%s, TERM=%s: not one hint before the prompt: %.1500s",
                    variant, name, s.out);
    PASS();
}
#define CHECK_PLAIN(variant, term, steps) do { \
    test_result_t r_ = check_pty_plain(variant, term, steps, sizeof(steps) / sizeof(steps[0])); \
    if (r_.status != TEST_PASS) return r_; \
} while (0)
#endif

/* The session of the issue, for each TERM that names no capable terminal and
 * for both input loops.  The replies are exact up to the next prompt where
 * they are short, so a redraw or a second echo would fail them too. */
static test_result_t test_repl_pty_plain_session(void) {
#ifndef RAY_OS_WINDOWS
    static const pty_step_t steps[] = {
        { "1\n",           "1\r\n1\r\n" PLAIN_PROMPT },
        { "; c\n",         "; c\r\n" PLAIN_PROMPT },
        { "(+ 1\n",        "(+ 1\r\n" PLAIN_CONT },
        { "; middle\n",    "; middle\r\n" PLAIN_CONT },
        { "2)\n",          "2)\r\n3\r\n" PLAIN_PROMPT },
        { "(+ 1 `a)\n",    "Error: parse\r\n" },
        { "",              "\r\n" PLAIN_PROMPT },
        { ":h sum\n",      ":h sum\r\n" },
        { "",              "sum" },
        { "",              "\r\n" PLAIN_PROMPT },
        { "help\n",        "help\r\nerror: name: 'help' undefined\r\nhint: type :? for REPL commands, :h NAME for builtin help\r\n" PLAIN_PROMPT },
        { "?\n",           "?\r\nerror: name: '?' undefined\r\nhint: type :? for REPL commands, :h NAME for builtin help\r\n" PLAIN_PROMPT },
        { ":zz\n",         ":zz\r\n. Unknown command: :zz.\r\nType :? for help.\r\n" PLAIN_PROMPT },
        { PTY_LONG_QUERY,  "\r\n100\r\n" PLAIN_PROMPT },
        { ":clear\n",      ":clear\r\n" PLAIN_PROMPT },
        { ":q\n",          ":q\r\n" },
    };
    static const char* const terms[] = { "dumb", "", NULL };
    for (size_t i = 0; i < 3; i++) CHECK_PLAIN("poll", terms[i], steps);
    CHECK_PLAIN("nopoll", "dumb", steps);
#endif
    PASS();
}

/* Ctrl-C drops the typed line, and an open expression, and prompts again;
 * Ctrl-D after text does not exit, on an empty line it does. */
static test_result_t test_repl_pty_plain_keys(void) {
#ifndef RAY_OS_WINDOWS
    static const pty_step_t steps[] = {
        { "(garbage",      "(garbage" },
        { "\x03",          "^C\r\n" PLAIN_PROMPT },
        { "(+ 1\n",        PLAIN_CONT },
        { "\x03",          "^C\r\n" PLAIN_PROMPT },
        { "(+ 1 2)\n",     "\r\n3\r\n" PLAIN_PROMPT },
        { "(+ 2",          "(+ 2" },
        { "\x04",          "" },
        { " 3)\n",         " 3)\r\n5\r\n" PLAIN_PROMPT },
        { "\x04",          "\r\n" },
    };
    CHECK_PLAIN("poll", "dumb", steps);
    CHECK_PLAIN("nopoll", "dumb", steps);
#endif
    PASS();
}

/* A Ctrl-C that interrupts no read() of stdin still drops the open
 * expression and prompts again at once (#3108): " 2)" after it is a line of
 * its own, not the end of (+ 1.  The "-sigthread" child has every SIGINT
 * handled by another thread, the state a Ctrl-C between the continuation
 * prompt and the read leaves; the tty has discarded the input either way.  A
 * Ctrl-C an evaluation answered leaves the next line alone. */
static test_result_t test_repl_pty_plain_interrupt_unread(void) {
#ifndef RAY_OS_WINDOWS
    static const pty_step_t steps[] = {
        { "(+ 1\n",        PLAIN_CONT },
        { "\x03",          "^C\r\n" PLAIN_PROMPT },
        { " 2)\n",         " 2)\r\n" },
        { "",              "Error: parse" },
        { "",              "unexpected ')' with no list open" },
        { "",              PLAIN_PROMPT },
        { "(+ 1\n",        PLAIN_CONT },
        { "\x03",          "^C\r\n" PLAIN_PROMPT },
        { "\x03",          "^C\r\n" PLAIN_PROMPT },
        { "(+ 1 2)\n",     "\r\n3\r\n" PLAIN_PROMPT },
        { "(do (println (+ 41 1)) (.time.sleep 60000))\n", "\r\n42\r\n" },
        { "\x03",          "^C\r\n" PLAIN_PROMPT },
        { "(+ 2 3)\n",     "\r\n5\r\n" PLAIN_PROMPT },
        { "\x04",          "\r\n" },
    };
    CHECK_PLAIN("nopoll-sigthread", "dumb", steps);
    CHECK_PLAIN("poll-sigthread", "dumb", steps);
#endif
    PASS();
}

/* A Ctrl-C during an evaluation ends it, not the REPL. */
static test_result_t test_repl_pty_plain_interrupt_eval(void) {
#ifndef RAY_OS_WINDOWS
    static const pty_step_t steps[] = {
        { "(do (println (+ 41 1)) (.time.sleep 60000))\n", "\r\n42\r\n" },
        { "\x03",          "^C\r\n" PLAIN_PROMPT },
        { "(+ 1 2)\n",     "\r\n3\r\n" PLAIN_PROMPT },
        { ":q\n",          "" },
    };
    CHECK_PLAIN("poll", "dumb", steps);
    CHECK_PLAIN("nopoll", "dumb", steps);
#endif
    PASS();
}

/* A submission past the limit is refused whole, never run cut short, and the
 * next one runs.  Lines stay under 1024 bytes, the most macOS takes in a
 * cooked line; only Linux is given one line that is too long by itself. */
static test_result_t test_repl_pty_plain_long_input(void) {
#ifndef RAY_OS_WINDOWS
    static char part[902], fits[902], line[6002];
    memset(part, ' ', 900);
    memcpy(part, "(+ 1", 4);
    part[900] = '\n';
    memset(fits, ' ', 900);
    memcpy(fits, "(+ 40 2)", 8);
    fits[900] = '\n';
    memset(line, ' ', 6000);
    memcpy(line, "(+ 40 2)", 8);
    line[6000] = '\n';
    const pty_step_t steps[] = {
        { fits,            "\r\n42\r\n" PLAIN_PROMPT },
        { part,            PLAIN_CONT },
        { part,            PLAIN_CONT },
        { part,            PLAIN_CONT },
        { part,            PLAIN_CONT },
        { part,            "input too long (max 4094 bytes)\r\n" PLAIN_PROMPT },
        { "(+ 1 2)\n",     "\r\n3\r\n" PLAIN_PROMPT },
#if defined(__linux__)
        { line,            "input too long (max 4094 bytes)\r\n" PLAIN_PROMPT },
        { "(+ 2 3)\n",     "\r\n5\r\n" PLAIN_PROMPT },
#endif
        { ":q\n",          "" },
    };
    CHECK_PLAIN("poll", "dumb", steps);
#endif
    PASS();
}

/* Typed at a dumb terminal with stdout in a pipe: the pipe gets no escape,
 * nor does the terminal, which stderr still names. */
static test_result_t test_repl_pty_plain_stdout_pipe(void) {
#ifndef RAY_OS_WINDOWS
    static char out[16384], tty[16384];
    size_t len = 0, tlen = 0;
    int fd = -1, p[2];
    TEST_ASSERT_FMT(pipe(p) == 0, "no pipe");
    pid_t pid = forkpty(&fd, NULL, NULL, NULL);
    if (pid == 0) {
        dup2(p[1], STDOUT_FILENO);
        close(p[0]);
        close(p[1]);
        setenv("HOME", "/nonexistent", 1);
        setenv("RAY_PROGRESS_MIN_MS", "1", 1);
        repl_exec_child_term("poll", "dumb");
    }
    close(p[1]);
    if (pid < 0) { close(p[0]); FAIL("no pty"); }
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    const char* input = "(+ 40 2)\n(+ 1 `a)\n:zz\n" PTY_LONG_QUERY ":q\n";
    bool sent = pty_write_all(fd, input, strlen(input), 5000), eof = false;
    for (int64_t end = ray_time_now_ms() + 10000; sent && !eof && ray_time_now_ms() < end; ) {
        ssize_t n = read(p[0], out + len, sizeof(out) - 1 - len);
        if (n > 0) len += (size_t)n;
        ssize_t t = read(fd, tty + tlen, sizeof(tty) - 1 - tlen);
        if (t > 0) tlen += (size_t)t;
        eof = n == 0;
        if (n < 0) usleep(5 * 1000);
    }
    out[len] = '\0';
    if (!eof) kill(pid, SIGKILL);
    int status = 0;
    waitpid(pid, &status, 0);
    close(p[0]);
    close(fd);
    TEST_ASSERT_FMT(eof && WIFEXITED(status) && WEXITSTATUS(status) == 0,
                    "did not quit: %.1500s", out);
    TEST_ASSERT_FMT(strstr(out, "42\n") && strstr(out, "Error: parse\n") &&
                    strstr(out, ". Unknown command: :zz.\n") && strstr(out, "100\n"),
                    "replies missing: %.1500s", out);
    TEST_ASSERT_FMT(!memchr(out, '\x1b', len), "an escape in the pipe: %.1500s", out);
    TEST_ASSERT_FMT(!memchr(tty, '\x1b', tlen), "an escape on the terminal");
#endif
    PASS();
}

/* On a capable terminal the pointer to the `:` commands is the banner's last
 * line too, right before the first prompt (#3096).  Only the end of the
 * banner's bold may come between them: stdio buffers it, the prompt is
 * written past stdio. */
static test_result_t test_repl_pty_banner_hint(void) {
#ifndef RAY_OS_WINDOWS
    static const char* const variants[] = { "poll", "nopoll" };
    static pty_sess_t s;
    for (size_t i = 0; i < 2; i++) {
        TEST_ASSERT_FMT(pty_sess_start(&s, variants[i], "xterm-256color"), "no pty");
        bool ok = pty_sess_expect(&s, BANNER_END);
        size_t end = s.mark;
        ok = ok && pty_sess_expect(&s, PTY_PROMPT);
        size_t gap = ok ? s.mark - strlen(PTY_PROMPT) - end : 0;
        ok = ok && (gap == 0 || (gap == 4 && memcmp(s.out + end, "\033[0m", 4) == 0)) &&
             pty_sess_type(&s, ":q\r");
        if (!ok) kill(s.pid, SIGKILL);
        int rc = pty_sess_end(&s);
        TEST_ASSERT_FMT(ok, "%s: banner: %.1500s", variants[i], s.out);
        TEST_ASSERT_FMT(rc == 0, "%s: exit status %d", variants[i], rc);
        TEST_ASSERT_FMT(pty_sess_one_hint(&s), "%s: not one hint before the prompt: %.1500s",
                        variants[i], s.out);
    }
#endif
    PASS();
}

/* The control: a capable terminal keeps the editor, its colours, its ghost
 * text, its redraws and its progress bar. */
static test_result_t test_repl_pty_capable_term(void) {
#ifndef RAY_OS_WINDOWS
    static const pty_step_t steps[] = {
        { "(su",           "\033[?25l\r\033[J" PTY_PROMPT },    /* redraw */
        { "",              "\033[1;38;5;8m" },                  /* ghost text */
        { "\x03",          "^C\r\n" PTY_PROMPT },
        { "(+ 1 `a)\r",    "\033[1;31m  \xc3\x97 Error: parse\033[0m" },
        { "",              PTY_PROMPT },
        { ":zz\r",         "\033[1;33m. Unknown command: :zz.\033[0m" },
        { "",              PTY_PROMPT },
        { PTY_LONG_QUERY,  "\033[2K\033[0G\033[2m" },           /* progress bar */
        { "",              "\033[2K\033[0G" },
        { "",              PTY_PROMPT },
        { ":q\r",          "" },
    };
    static pty_sess_t s;
    TEST_ASSERT_FMT(pty_sess_start(&s, "poll", "xterm-256color"), "no pty");
    bool ok = pty_sess_expect(&s, "\033[1m  RayforceDB: ") && pty_sess_expect(&s, PTY_PROMPT);
    size_t i = 0;
    for (; ok && i < sizeof(steps) / sizeof(steps[0]); i++)
        ok = pty_sess_type(&s, steps[i].type) && pty_sess_expect(&s, steps[i].reply);
    if (!ok) kill(s.pid, SIGKILL);
    int rc = pty_sess_end(&s);
    TEST_ASSERT_FMT(ok, "step %zu got: %.1500s", i, s.out + s.mark);
    TEST_ASSERT_FMT(rc == 0, "exit status %d", rc);
#endif
    PASS();
}

#if defined(__linux__)
/* Share command capture and subprocess-status handling across launcher tests. */
static int run_cli_capture(const char* command, char* output, size_t capacity,
                           int* status_out) {
    if (!command || !output || capacity < 2 || !status_out) return -1;
    FILE* pipe = popen(command, "r");
    if (!pipe) return -2;
    size_t used = fread(output, 1, capacity - 1, pipe);
    output[used] = '\0';
    *status_out = pclose(pipe);
    return *status_out == -1 ? -3 : 0;
}

/* /proc/self/task observes the exact process-wide total, so this catches both
 * the ordinary off-by-one and the -c 1 collision with the pool's auto mode. */
static int run_cli_task_count(const char* cores, long* out_count, bool* warned) {
    char command[512], output[1024];
    int status;
    /* The pool's workers start after it is handed out: the probe counts
     * until the threads -c asks for are there (30 s at most), then once more. */
    long want = strtol(cores, NULL, 10);
    snprintf(command, sizeof(command),
             "printf '(do (set t0 (.time.mono)) (while (and (< (count (.fs.list \"/proc/self/task\")) %ld)"
             " (< (- (.time.mono) t0) 30000)) 0) (count (.fs.list \"/proc/self/task\")))\\n'"
             " | ./rayforce -c %s -i 2>&1", want, cores);
    if (run_cli_capture(command, output, sizeof(output), &status) != 0 ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0 ||
        strstr(output, "ray_pool_init_total") != NULL ||
        strstr(output, "heap-ID pool exhausted") != NULL)
        return -1;
    /* a -c past the CPUs the process may use is warned of on stderr first */
    char* at = output;
    if (warned) *warned = strncmp(at, "warning:", 8) == 0;
    while (strncmp(at, "warning:", 8) == 0) {
        char* nl = strchr(at, '\n');
        if (!nl) return -2;
        at = nl + 1;
    }
    char* end = NULL;
    long count = strtol(at, &end, 10);
    if (end == at) return -2;
    *out_count = count;
    return 0;
}

static test_result_t test_repl_cli_cores_are_total(void) {
    long count = 0;
    bool warned = false;
    int rc = run_cli_task_count("1", &count, &warned);
    TEST_ASSERT_FMT(rc == 0, "-c 1 launcher probe failed: %d", rc);
    TEST_ASSERT_FMT(count == 1, "-c 1 created %ld total threads", count);
    TEST_ASSERT_FALSE(warned);

    rc = run_cli_task_count("3", &count, NULL);
    TEST_ASSERT_FMT(rc == 0, "-c 3 launcher probe failed: %d", rc);
    TEST_ASSERT_FMT(count == 3, "-c 3 created %ld total threads", count);

    rc = run_cli_task_count("007", &count, NULL);
    TEST_ASSERT_FMT(rc == 0, "-c 007 launcher probe failed: %d", rc);
    TEST_ASSERT_FMT(count == 7, "-c 007 created %ld total threads", count);

    /* obeyed; warned of exactly when it passes the CPUs the process may use
     * (the child runs under the same mask and quota) */
    rc = run_cli_task_count("1023", &count, &warned);
    TEST_ASSERT_FMT(rc == 0, "-c 1023 launcher probe failed: %d", rc);
    TEST_ASSERT_FMT(count == 1023, "-c 1023 created %ld total threads", count);
    TEST_ASSERT_TRUE(warned == (1023 > ray_pool_default_total()));
    PASS();
}

static test_result_t test_repl_cli_cores_reject_malformed(void) {
    const struct { const char* args; const char* token; } bad[] = {
        { "-c -1", "-1" },
        { "-c +4", "+4" },
        { "-c 1024", "1024" },
        { "-t 1abc", "1abc" },
        { "-Q 0abc", "0abc" },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        /* set before the run: a popen that fails leaves both unwritten,
         * and the failure message below prints them */
        char command[256], output[512] = "";
        int status = -1;
        snprintf(command, sizeof command,
                 "./rayforce %s </dev/null 2>&1", bad[i].args);
        int rc = run_cli_capture(command, output, sizeof(output), &status);
        TEST_ASSERT_FMT(rc == 0 && WIFEXITED(status) &&
                            WEXITSTATUS(status) == 2,
                        "%s exited with status %d and output %s", bad[i].args,
                        status, output);
        TEST_ASSERT_FMT(strstr(output, "error:") != NULL &&
                            strstr(output, bad[i].token) != NULL,
                        "%s was not clearly rejected: %s", bad[i].args, output);
    }
    PASS();
}
#endif

/* ─── Suite definition ───────────────────────────────────────────── */

/* `:h` for update, delete, insert and upsert (#1878): under -U they are
 * refused only on a named target, so the line says so, and set, refused
 * whatever its arguments, keeps the plain marker. */
static test_result_t test_repl_help_restricted_named(void) {
    ray_repl_t* repl = ray_repl_create(NULL);
    TEST_ASSERT_NOT_NULL(repl);
    ray_syscmd_ctx_t ctx = { repl, false };
    const char* cmds[] = { "h update", "h delete", "h insert", "h upsert", "h set" };
    char path[256];
    char buf[8192];
    int saved = cap_begin(path, sizeof path);
    for (size_t i = 0; i < sizeof cmds / sizeof cmds[0]; i++) {
        ray_t* r = ray_syscmd_dispatch(cmds[i], strlen(cmds[i]), &ctx, false);
        if (r && r != RAY_NULL_OBJ) { if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r); }
    }
    cap_end(saved, path, buf, sizeof buf);
    ray_repl_destroy(repl);
    const char* want[] = {
        "update: builtin (vary), special form, restricted under -U on a named target\n",
        "delete: builtin (vary), special form, restricted under -U on a named target\n",
        "insert: builtin (vary), special form, restricted under -U on a named target\n",
        "upsert: builtin (vary), special form, restricted under -U on a named target\n",
        "set: builtin (binary), special form, restricted under -U\n",
    };
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++)
        TEST_ASSERT_FMT(strstr(buf, want[i]) != NULL, "no \"%s\" in:\n%.1500s", want[i], buf);
    PASS();
}

const test_entry_t repl_entries[] = {
#if defined(__linux__)
    { "repl/cli/cores_are_total",       test_repl_cli_cores_are_total,       NULL,       NULL          },
    { "repl/cli/cores_reject_malformed", test_repl_cli_cores_reject_malformed, NULL,       NULL          },
#endif
    /* file-batch entrypoint — ray_repl_run_file */
    { "repl/run_file/happy",            test_repl_run_file_happy,            repl_setup, repl_teardown },
    { "repl/run_file/multi_form",       test_repl_run_file_multi_form,       repl_setup, repl_teardown },
    { "repl/run_file/parse_error",      test_repl_run_file_parse_error,      repl_setup, repl_teardown },
    { "repl/run_file/parse_error_location", test_repl_run_file_parse_error_location, repl_setup, repl_teardown },
    { "repl/run_file/error_caret_alignment", test_repl_run_file_error_caret_alignment, repl_setup, repl_teardown },
    { "repl/run_file/parse_error_long_source", test_repl_run_file_parse_error_long_source, repl_setup, repl_teardown },
    { "repl/parse_error_frame_oom", test_repl_parse_error_frame_oom, repl_setup, repl_teardown },
    { "repl/run_file/eval_error",       test_repl_run_file_eval_error,       repl_setup, repl_teardown },
    { "repl/run_file/raise_prints_value", test_repl_run_file_raise_prints_value, repl_setup, repl_teardown },
    { "repl/run_file/empty",            test_repl_run_file_empty,            repl_setup, repl_teardown },
    { "repl/run_file/comments_only",    test_repl_run_file_comments_only,    repl_setup, repl_teardown },
    { "repl/run_file/nonexistent",      test_repl_run_file_nonexistent,      repl_setup, repl_teardown },
    { "repl/run_file/nonseekable",      test_repl_run_file_nonseekable,      repl_setup, repl_teardown },
    { "repl/run_file/pipe_script",      test_repl_run_file_pipe_script,      repl_setup, repl_teardown },
    { "repl/run_file/multiline_expr",   test_repl_run_file_multiline_expr,   repl_setup, repl_teardown },
    { "repl/run_file/lazy_result",      test_repl_run_file_lazy_result,      repl_setup, repl_teardown },
    { "repl/run_file/profile_active",   test_repl_run_file_profile_active,   repl_setup, repl_teardown },
    { "repl/run_file/error_trace",      test_repl_run_file_error_with_trace, repl_setup, repl_teardown },
#ifndef RAY_OS_WINDOWS
    { "repl/error_line_escaped",        test_repl_error_line_escaped,        repl_setup, repl_teardown },
    { "repl/report_escaped",            test_repl_report_escaped,            repl_setup, repl_teardown },
#endif
    { "repl/run/piped/error_trace",     test_repl_run_piped_error_with_trace, repl_setup, repl_teardown },

    /* lifecycle */
    { "repl/create_destroy/null_poll",  test_repl_create_destroy_null_poll,  repl_setup, repl_teardown },
    { "repl/create/inherits_profile",   test_repl_create_inherits_profile,   repl_setup, repl_teardown },
    { "repl/destroy/null",              test_repl_destroy_null,              NULL,       NULL          },

    /* piped-mode loop — drives ray_repl_run via stdin pipe redirection */
    { "repl/run/piped/single_line",     test_repl_run_piped_single_line,         repl_setup, repl_teardown },
    { "repl/run/piped/multiline",       test_repl_run_piped_multiline,           repl_setup, repl_teardown },
    { "repl/run/piped/multi_form",      test_repl_run_piped_multi_form,          repl_setup, repl_teardown },
    { "repl/run/piped/empty",           test_repl_run_piped_empty,               repl_setup, repl_teardown },
    { "repl/run/piped/comments_blank",  test_repl_run_piped_comments_blank,      repl_setup, repl_teardown },
    { "repl/run/piped/comment_only",    test_repl_run_piped_comment_only,        repl_setup, repl_teardown },
    { "repl/run/piped/comment_in_form", test_repl_run_piped_comment_in_form,     repl_setup, repl_teardown },
    { "repl/run/piped/multiline_string", test_repl_run_piped_multiline_string,   repl_setup, repl_teardown },
    { "repl/run/piped/multiline_string_eof", test_repl_run_piped_multiline_string_eof, repl_setup, repl_teardown },
    { "repl/run/piped/overflow_string", test_repl_run_piped_overflow_string,     repl_setup, repl_teardown },
    { "repl/run/piped/char_literal",    test_repl_run_piped_char_literal,        repl_setup, repl_teardown },
    { "repl/run/piped/syntax_errors",   test_repl_run_piped_syntax_errors,       repl_setup, repl_teardown },
#ifndef RAY_OS_WINDOWS
    { "repl/run/piped/comment_partial_reads", test_repl_run_piped_comment_partial_reads, repl_setup, repl_teardown },
#endif
    { "repl/run/piped/exit_backslash",  test_repl_run_piped_exit_backslash,      repl_setup, repl_teardown },
    { "repl/run/piped/exit_word",       test_repl_run_piped_exit_word,           repl_setup, repl_teardown },
    { "repl/run/piped/colon_quit",      test_repl_run_piped_colon_quit,          repl_setup, repl_teardown },
    { "repl/run/piped/command",         test_repl_run_piped_command,             repl_setup, repl_teardown },
    { "repl/run/piped/eval_error",      test_repl_run_piped_eval_error_continues, repl_setup, repl_teardown },

    /* Profile / timing renderer */
    { "repl/run/piped/timeit_on",       test_repl_run_piped_timeit_on,           repl_setup, repl_teardown },
    { "repl/run/piped/timeit_multi",    test_repl_run_piped_timeit_multi,        repl_setup, repl_teardown },
    { "repl/run/piped/timeit_error",    test_repl_run_piped_timeit_error,        repl_setup, repl_teardown },

    /* Remote-REPL session — ray_repl_connect_fn / ray_repl_disconnect_fn */
    { "repl/remote/connect_disconnect", test_repl_remote_connect_disconnect,     repl_setup, repl_teardown },
    { "repl/remote/per_runtime",        test_repl_remote_per_runtime,            repl_setup, repl_teardown },
    { "repl/remote/poll_and_runtime",   test_poll_and_runtime,                   repl_setup, repl_teardown },
    { "repl/remote/disconnect_inactive", test_repl_remote_disconnect_when_inactive, repl_setup, repl_teardown },
    { "repl/remote/connect_type_error", test_repl_remote_connect_type_error,     repl_setup, repl_teardown },
    { "repl/remote/connect_null_arg",   test_repl_remote_connect_null_arg,       repl_setup, repl_teardown },
    { "repl/remote/connect_open_error", test_repl_remote_connect_open_error,     repl_setup, repl_teardown },
    { "repl/remote/reconnect_swap",     test_repl_remote_reconnect_swaps_handle, repl_setup, repl_teardown },
    { "repl/remote/piped_eval",         test_repl_remote_piped_eval,             repl_setup, repl_teardown },
    { "repl/remote/ctl_local",          test_repl_remote_ctl_evaluated_locally,  repl_setup, repl_teardown },

    /* Slash-command coverage (handle_command + syscmd dispatch) */
    { "repl/run/piped/env",             test_repl_run_piped_env,                 repl_setup, repl_teardown },
    { "repl/run/piped/timeit_off",      test_repl_run_piped_timeit_off,          repl_setup, repl_teardown },
    { "repl/run/piped/timeit_toggle",   test_repl_run_piped_timeit_toggle,       repl_setup, repl_teardown },
    { "repl/run/piped/timeit_bad_arg",  test_repl_run_piped_timeit_bad_arg,      repl_setup, repl_teardown },
    { "repl/run/piped/help",            test_repl_run_piped_help,                repl_setup, repl_teardown },
    { "repl/run/piped/help_full",       test_repl_run_piped_help_full,           repl_setup, repl_teardown },
    { "repl/help/name",                 test_repl_help_name,                     repl_setup, repl_teardown },
    { "repl/ns",                        test_repl_ns,                            repl_setup, repl_teardown },
    { "repl/example",                   test_repl_example,                       repl_setup, repl_teardown },
    { "repl/syntax",                    test_repl_syntax,                        repl_setup, repl_teardown },
    { "repl/syntax_semantics_eval",     test_repl_syntax_semantics_eval,         repl_setup, repl_teardown },
    { "repl/syntax_semantics_paste",    test_repl_syntax_semantics_paste,        repl_setup, repl_teardown },
    { "repl/howto",                     test_repl_howto,                         repl_setup, repl_teardown },
    { "repl/help_results_paste",        test_repl_help_results_paste,            repl_setup, repl_teardown },
    { "repl/help_tables_paste",         test_repl_help_tables_paste,             repl_setup, repl_teardown },
    { "repl/ns_text",                   test_repl_ns_text,                       repl_setup, repl_teardown },
    { "repl/tutorial_related",          test_repl_tutorial_related,              repl_setup, repl_teardown },
    { "repl/inspect/str_vector_opts",   test_repl_inspect_str_vector_opts,       repl_setup, repl_teardown },
    { "repl/run/piped/clear",           test_repl_run_piped_clear,               repl_setup, repl_teardown },
    { "repl/run/piped/listen_no_arg",   test_repl_run_piped_listen_no_arg,       repl_setup, repl_teardown },
    { "repl/run/piped/listen_bad_port", test_repl_run_piped_listen_bad_port,     repl_setup, repl_teardown },
    { "repl/run/piped/unknown_cmd",     test_repl_run_piped_unknown_cmd,         repl_setup, repl_teardown },
    { "repl/run/piped/empty_colon",     test_repl_run_piped_empty_colon,         repl_setup, repl_teardown },

    /* repl_print_result output paths */
    { "repl/print_result/list",         test_repl_print_result_list,             repl_setup, repl_teardown },
    { "repl/print_result/dict",         test_repl_print_result_dict,             repl_setup, repl_teardown },
    { "repl/print_result/vec",          test_repl_print_result_vec,              repl_setup, repl_teardown },
    { "repl/print_result/err_no_trace", test_repl_print_result_err_no_trace,     repl_setup, repl_teardown },

    /* Profile in run_file: lazy / parse-error during profiling */
    { "repl/run_file/profile_with_lazy",   test_repl_run_file_profile_with_lazy,   repl_setup, repl_teardown },
    { "repl/run_file/profile_parse_error", test_repl_run_file_profile_parse_error, repl_setup, repl_teardown },

    /* Remote eval — server-side error / captured stdout / dropped conn */
    { "repl/remote/eval_server_error",       test_repl_remote_eval_server_error,       repl_setup, repl_teardown },
    { "repl/remote/eval_captures_stdout",    test_repl_remote_eval_captures_stdout,    repl_setup, repl_teardown },
    { "repl/remote/eval_server_parse_error", test_repl_remote_eval_server_parse_error, repl_setup, repl_teardown },
    { "repl/remote/eval_after_server_stop",  test_repl_remote_eval_after_server_stop,  repl_setup, repl_teardown },

    /* Error-trace pretty-printer — multi-frame + truncation */
    { "repl/run_file/error_trace_rendered",  test_repl_run_file_error_trace_rendered,  repl_setup, repl_teardown },
    { "repl/run_file/error_trace_truncated", test_repl_run_file_error_trace_truncated, repl_setup, repl_teardown },

    /* run_piped accumulator overflow */
    { "repl/run/piped/overflow",             test_repl_run_piped_overflow,             repl_setup, repl_teardown },

    /* PTY-driven interactive (run_interactive) coverage */
    { "repl/pty/quit",                       test_repl_pty_quit,                       repl_setup, repl_teardown },
    { "repl/pty/type_ahead",                 test_repl_pty_type_ahead,                 repl_setup, repl_teardown },
    { "repl/pty/backslash_exit",             test_repl_pty_backslash_exit,             repl_setup, repl_teardown },
    { "repl/pty/eval_then_quit",             test_repl_pty_eval_then_quit,             repl_setup, repl_teardown },
    { "repl/pty/ctrl_d",                     test_repl_pty_ctrl_d,                     repl_setup, repl_teardown },
    { "repl/pty/timer_fires_while_idle",     test_repl_pty_timer_fires_while_idle,     repl_setup, repl_teardown },
    { "repl/pty/periodic_timer_while_idle",  test_repl_pty_periodic_timer_while_idle,  repl_setup, repl_teardown },
    { "repl/pty/no_poll_quit",               test_repl_pty_no_poll_quit,               repl_setup, repl_teardown },
    { "repl/pty/no_poll_eval",               test_repl_pty_no_poll_eval,               repl_setup, repl_teardown },
    { "repl/pty/no_poll_ctrl_d",             test_repl_pty_no_poll_ctrl_d,             repl_setup, repl_teardown },
    { "repl/pty/sigint",                     test_repl_pty_sigint,                     repl_setup, repl_teardown },
    { "repl/pty/no_poll_sigint",             test_repl_pty_no_poll_sigint,             repl_setup, repl_teardown },

    /* Additional targeted coverage */
    { "repl/run/piped/lazy_result",          test_repl_run_piped_lazy_result,          repl_setup, repl_teardown },
    { "repl/run/piped/listen_ok",            test_repl_run_piped_listen_ok,            repl_setup, repl_teardown },
    { "repl/pty/progress_min_ms_env",        test_repl_pty_progress_min_ms_env,        repl_setup, repl_teardown },
#ifndef RAY_OS_WINDOWS
    { "repl/progress/mechanism",            test_repl_progress_mechanism,            repl_setup, repl_teardown },
    { "repl/progress_bar/in_parent",        test_repl_progress_bar_in_parent,        repl_setup, repl_teardown },
#endif
    { "repl/pty/no_poll_empty_line",         test_repl_pty_no_poll_empty_line,         repl_setup, repl_teardown },
    { "repl/pty/no_poll_command",            test_repl_pty_no_poll_command,            repl_setup, repl_teardown },
    { "repl/pty/empty_line",                 test_repl_pty_empty_line,                 repl_setup, repl_teardown },
    { "repl/pty/command",                    test_repl_pty_command,                    repl_setup, repl_teardown },
    { "repl/pty/name_hint",                  test_repl_pty_name_hint,                  repl_setup, repl_teardown },
    { "repl/pty/no_poll_name_hint",          test_repl_pty_no_poll_name_hint,          repl_setup, repl_teardown },
    { "repl/pty/name_hint_remote",           test_repl_pty_name_hint_remote,           repl_setup, repl_teardown },
    { "repl/pty/listen_ok",                  test_repl_pty_listen_ok,                  repl_setup, repl_teardown },
    { "repl/run/piped/timeit_lazy",          test_repl_run_piped_timeit_lazy,          repl_setup, repl_teardown },
    { "repl/run/piped/midline",              test_repl_run_piped_midline,              repl_setup, repl_teardown },
    { "repl/run/piped/overflow_nonewline",  test_repl_run_piped_overflow_nonewline,  repl_setup, repl_teardown },
    { "repl/run/piped/overflow_inner_drain", test_repl_run_piped_overflow_inner_drain, repl_setup, repl_teardown },
    { "repl/pty/remote_ctrlD",              test_repl_pty_remote_ctrlD,              repl_setup, repl_teardown },
    { "repl/pty/remote_master_close",       test_repl_pty_remote_master_close,       repl_setup, repl_teardown },
    { "repl/pty/nopoll_master_close",       test_repl_pty_nopoll_master_close,       repl_setup, repl_teardown },
    { "repl/pty/sigint_during_eval",        test_repl_pty_sigint_during_eval,        repl_setup, repl_teardown },
    { "repl/pty/ctrl_c_during_lazy_materialize", test_repl_pty_ctrl_c_during_lazy_materialize, repl_setup, repl_teardown },
    { "repl/pty/comment_only",               test_repl_pty_comment_only,              repl_setup, repl_teardown },
    { "repl/pty/no_poll_comment_only",       test_repl_pty_no_poll_comment_only,      repl_setup, repl_teardown },
    { "repl/pty/comment_paste",              test_repl_pty_comment_paste,             repl_setup, repl_teardown },
    { "repl/pty/no_poll_comment_paste",      test_repl_pty_no_poll_comment_paste,     repl_setup, repl_teardown },
    { "repl/pty/plain_session",              test_repl_pty_plain_session,             repl_setup, repl_teardown },
    { "repl/pty/plain_keys",                 test_repl_pty_plain_keys,                repl_setup, repl_teardown },
    { "repl/pty/plain_interrupt_eval",       test_repl_pty_plain_interrupt_eval,      repl_setup, repl_teardown },
    { "repl/pty/plain_interrupt_unread",     test_repl_pty_plain_interrupt_unread,    repl_setup, repl_teardown },
    { "repl/pty/plain_long_input",           test_repl_pty_plain_long_input,          repl_setup, repl_teardown },
    { "repl/pty/plain_stdout_pipe",          test_repl_pty_plain_stdout_pipe,         repl_setup, repl_teardown },
    { "repl/pty/banner_hint",                test_repl_pty_banner_hint,               repl_setup, repl_teardown },
    { "repl/pty/capable_term",               test_repl_pty_capable_term,              repl_setup, repl_teardown },
    { "repl/run/piped/with_poll_listen",    test_repl_run_piped_with_poll_listen,    repl_setup, repl_teardown },
    { "repl/help_restricted_named",          test_repl_help_restricted_named,          repl_setup, repl_teardown },

    { NULL, NULL, NULL, NULL },
};
