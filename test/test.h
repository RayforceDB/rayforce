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
 * Rayforce test harness — zero-dependency, v1-style.
 *
 * Each test is a function returning test_result_t.  Assertions set the
 * per-thread failure buffer via FAILF() and return early.  Tests are
 * registered in a per-file test_entry_t array, exposed as an extern
 * pointer that main.c aggregates.
 *
 * For tests that drive Rayfall source (most lang-level tests), see
 * test_rfl.h for TEST_ASSERT_EQ / TEST_ASSERT_ER.
 */

#ifndef RAY_TEST_H
#define RAY_TEST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <setjmp.h>

/* Shell-free filesystem helpers (test/main.c).  Tests must not depend on
 * /bin/sh: on Windows system() runs cmd.exe.  Both return 0 on success. */
int ray_test_rm_rf(const char* path);     /* rm -rf path  */
int ray_test_mkdir_p(const char* path);   /* mkdir -p path */

/* Per-process scratch root.  Every "/tmp/..." path a test names goes
 * through ray_test_tmp(), which returns the string with each "/tmp" path
 * prefix moved under this process's own root ($TMPDIR/rayforce_t.<pid>,
 * default /tmp, created at startup and removed at exit), so two suites running on one
 * host never share a file.  The argument may be a whole Rayfall source or
 * shell line: every "/tmp" path inside it moves.  The result is interned
 * and valid for the life of the process.  .rfl files get the same rewrite
 * when they are read.  Call it from the test thread only.  The rewrite is
 * plain text, so fixtures' unquoted shell lines need the root to be one shell
 * word: a TMPDIR that is not (a blank, a quote, '%' ...) stops the runner
 * at startup with status 2 (tmp_root_unsafe, test/main.c). */
const char* ray_test_tmp(const char* s);
/* Immutable startup snapshot; later fixture environment changes do not move it. */
const char* ray_test_tmp_root(void);
/* The directory the runner was started from, before it entered its private
 * working directory; NULL when it never left it (the working directory is
 * then the launch directory). */
const char* ray_test_launch_dir(void);

/* A test's child process (#1560).  The runtime's rule is that a forked
 * child execs before it runs rayforce code: a forked copy keeps the
 * parent's heaps, and spilled memory is not inherited at all (#1138).  A
 * test that needs its code to run in a process of its own (under a
 * resource limit, say) spawns this binary as `--child NAME ARG...`: a fresh
 * process that runs the child NAME registered in test/main.c with the
 * arguments, and _exits with what it returns.  The child does its own
 * setup and takes every path it needs, resolved, from its arguments (it has
 * no ray_test_tmp root).  args ends with NULL.  The pid, or -1.  POSIX. */
typedef int (*test_child_fn)(int argc, char** argv);
int test_child_spawn(const char* name, const char* const* args);
/* Spawn, wait, and return the child's exit status: 0..255 when it exited,
 * 128 + the signal when a signal ended it, -1 when it could not run. */
int test_child_run(const char* name, const char* const* args);
const char* test_self_exe(void);

/* Disarm every global store / decode / bind test hook and clear a pending
 * interrupt request.  Teardowns of suites that arm hooks call it, so a test
 * that fails between arming and disarming never leaks the hook into the
 * tests after it. */
void ray_test_hooks_off(void);

/* True while the equivalence pass runs a test (every save is generation 2).
 * A loaded column or segment is mapped in place (mmod 1; a string pool
 * shares the mapping, mmod 3) after a generation-0 save, and decoded into
 * heap memory (mmod 0) after a generation-2 one: residency asserts take the
 * generation into account so the rest of the test still runs in both. */
bool ray_test_equiv_pass(void);

/* HAS_NULLS against the payload (#1167).  A sentinel-typed vector's null
 * flag is the gate every reader checks before it looks at a cell, so it has
 * to agree with a scan for the type's NULL sentinel: clear means no sentinel
 * anywhere, set means at least one.  A slice reads its parent's flag, which
 * may cover nulls outside the window, so for a slice only the first half is
 * required.  Types without a sentinel (BOOL, U8, SYM, STR, lists) always
 * agree.  On a mismatch, writes the reason to why[0..cap) and returns false. */
union ray_t;
bool ray_test_nulls_agree(union ray_t* v, char* why, size_t cap);

/* Wait until every worker of `pool` is up (its heap published): a pool is
 * handed out before its workers have started (core/pool.c), and a test that
 * counts threads or process-wide memory needs them done.  Bounded (30 s);
 * false when a worker never shows.  The runner settles the live pool before
 * each test body; a test that makes a pool itself settles that one. */
struct ray_pool;
bool ray_test_pool_settle(struct ray_pool* pool);
#define TEST_ASSERT_NULLS_AGREE(v, label) do {                         \
    char _why[192];                                                    \
    if (!ray_test_nulls_agree((v), _why, sizeof _why))                 \
        FAILF("%s: %s", (label), _why);                                \
} while (0)
#define TEST_ASSERT_LOADED_MMOD(v, gen0_mmod) \
    TEST_ASSERT_EQ_U((v)->mmod, ray_test_equiv_pass() ? 0u : (unsigned)(gen0_mmod))

#if defined(_WIN32)
/* POSIX helpers the tests rely on, mapped onto their MSVCRT equivalents.
 * Test paths use "/tmp/...", which Windows resolves to <drive>:\tmp; the
 * runner creates that directory at startup (see test/main.c). */
#include <stdlib.h>
#include <io.h>
#include <direct.h>
#include <sys/stat.h>
static inline int setenv(const char* k, const char* v, int overwrite) {
    if (!overwrite && getenv(k)) return 0;
    return _putenv_s(k, v) == 0 ? 0 : -1;
}
static inline int unsetenv(const char* k) {
    return _putenv_s(k, "") == 0 ? 0 : -1;   /* "" removes the variable */
}
static inline char* mkdtemp(char* tmpl) {
    if (!_mktemp(tmpl)) return NULL;
    return _mkdir(tmpl) == 0 ? tmpl : NULL;
}
static inline unsigned geteuid(void) { return 1; }  /* never "root" */
#define lstat stat                                  /* no symlinks to skip */
#include <errno.h>
#include <fcntl.h>
static inline int symlink(const char* target, const char* path) {
    (void)target; (void)path;
    errno = ENOSYS;                 /* callers skip when symlink fails */
    return -1;
}
#define mkdir(p, mode) _mkdir(p)
#define pipe(fds)      _pipe((fds), 65536, _O_BINARY)
/* sysconf subset (page size, physical pages, CPUs); see test/main.c. */
#define _SC_PAGESIZE          1
#define _SC_PAGE_SIZE         _SC_PAGESIZE
#define _SC_PHYS_PAGES        2
#define _SC_NPROCESSORS_ONLN  3
long ray_test_sysconf(int name);
#define sysconf ray_test_sysconf
/* MSVCRT's tmpfile() creates its file in the drive root, which needs admin
 * rights.  Use the temp directory instead; "D" deletes the file on close. */
static inline FILE* ray_test_tmpfile(void) {
    char* name = _tempnam("/tmp", "rayt");
    if (!name) return NULL;
    FILE* f = fopen(name, "w+bD");
    free(name);
    return f;
}
#define tmpfile ray_test_tmpfile
#endif

typedef enum { TEST_PASS = 0, TEST_FAIL, TEST_SKIP } test_status_t;

typedef struct {
    test_status_t status;
    const char*   msg;  /* NULL on PASS; diagnostic text on FAIL/SKIP */
} test_result_t;

typedef test_result_t (*test_func_t)(void);
typedef void          (*test_setup_t)(void);
typedef void          (*test_teardown_t)(void);

typedef struct {
    const char*     name;      /* test name, e.g. "atom/bool"       */
    test_func_t     func;
    test_setup_t    setup;     /* NULL = none                       */
    test_teardown_t teardown;  /* NULL = none                       */
} test_entry_t;

/* Run a .rfl file as its job does (test/main.c): the file, then its
 * unfused pass; in the equivalence pass's state when equiv. */
test_result_t ray_test_run_rfl(const char* path, bool equiv);

/* Per-thread failure-message buffer.  Overwritten on each FAIL; safe
 * because the runner prints the current test's result before starting
 * the next. */
extern char ray_test_fail_buf[2048];

/* Escape channel for helper functions that return a scalar (and so can't
 * use the early-return FAIL macros).  The runner installs a setjmp
 * target before each test and clears the flag afterward; a helper that
 * hits an unrecoverable error calls ray_test_fatal(), which fills the
 * failure buffer and longjmp's back to the runner — the test reports
 * FAIL normally, subsequent tests continue to run.  Calls from outside
 * a live test body fall through to abort(). */
extern jmp_buf ray_test_jmp;
extern int     ray_test_jmp_active;

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noreturn, format(printf, 1, 2)))
#endif
void ray_test_fatal(const char* fmt, ...);

/* snprintf into a char array that holds a path, or a query naming one.  A
 * path from ray_test_tmp() lies under $TMPDIR, whose length the test does
 * not choose, so a result that does not fit fails the test (through
 * ray_test_fatal, naming the call) instead of letting it run on a path cut
 * short.  `buf` must be an array, not a pointer: its size is sizeof. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 5, 6)))
#endif
int ray_test_pathf(const char* file, int line, char* buf, size_t cap, const char* fmt, ...);
#define TEST_PATHF(buf, ...) \
    ray_test_pathf(__FILE__, __LINE__, (buf), sizeof(buf) + 0 * sizeof(char[1 - 2 * \
                   __builtin_types_compatible_p(__typeof__(buf), __typeof__(&(buf)[0]))]), __VA_ARGS__)

#define PASS()    return (test_result_t){ TEST_PASS, NULL }
#define SKIP(msg) return (test_result_t){ TEST_SKIP, (msg) }
#define FAIL(msg) return (test_result_t){ TEST_FAIL, (msg) }

#define FAILF(fmt, ...) do {                                           \
    snprintf(ray_test_fail_buf, sizeof ray_test_fail_buf,              \
             "%s:%d: " fmt, __FILE__, __LINE__, ##__VA_ARGS__);        \
    return (test_result_t){ TEST_FAIL, ray_test_fail_buf };            \
} while (0)

#define TEST_ASSERT(cond, msg) do { \
    if (!(cond)) FAILF("%s: %s", #cond, (msg));                        \
} while (0)

#define TEST_ASSERT_FMT(cond, fmt, ...) do {                           \
    if (!(cond)) FAILF(fmt, ##__VA_ARGS__);                            \
} while (0)

/* Common compound assertions. */

#define TEST_ASSERT_EQ_I(a, b) do {                                    \
    long long _a = (long long)(a), _b = (long long)(b);                \
    if (_a != _b) FAILF("%s != %s  (got %lld, expected %lld)",         \
                        #a, #b, _a, _b);                               \
} while (0)

#define TEST_ASSERT_EQ_U(a, b) do {                                    \
    unsigned long long _a = (unsigned long long)(a),                   \
                       _b = (unsigned long long)(b);                   \
    if (_a != _b) FAILF("%s != %s  (got %llu, expected %llu)",         \
                        #a, #b, _a, _b);                               \
} while (0)

#define TEST_ASSERT_EQ_F(a, b, eps) do {                               \
    double _a = (double)(a), _b = (double)(b), _e = (double)(eps);     \
    double _d = _a - _b; if (_d < 0) _d = -_d;                         \
    if (_d > _e) FAILF("%s !~ %s  (got %g, expected %g, eps %g)",      \
                       #a, #b, _a, _b, _e);                            \
} while (0)

#define TEST_ASSERT_EQ_PTR(a, b) do {                                  \
    const void* _a = (const void*)(a);                                 \
    const void* _b = (const void*)(b);                                 \
    if (_a != _b) FAILF("%s != %s  (got %p, expected %p)",             \
                        #a, #b, _a, _b);                               \
} while (0)

#define TEST_ASSERT_NOT_NULL(p) do {                                   \
    if ((p) == NULL) FAILF("%s is NULL", #p);                          \
} while (0)

#define TEST_ASSERT_NULL(p) do {                                       \
    if ((p) != NULL) FAILF("%s is not NULL", #p);                      \
} while (0)

#define TEST_ASSERT_STR_EQ(a, b) do {                                  \
    const char* _a = (a); const char* _b = (b);                        \
    if (strcmp(_a, _b) != 0)                                           \
        FAILF("strings differ: \"%s\" vs \"%s\"", _a, _b);             \
} while (0)

#define TEST_ASSERT_MEM_EQ(n, a, b) do {                               \
    size_t _n = (size_t)(n);                                           \
    if (memcmp((a), (b), _n) != 0)                                     \
        FAILF("memcmp of %zu bytes differs", _n);                      \
} while (0)

#define TEST_ASSERT_TRUE(x)  TEST_ASSERT((x), "expected true")
#define TEST_ASSERT_FALSE(x) TEST_ASSERT(!(x), "expected false")

#endif /* RAY_TEST_H */
