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

#define _POSIX_C_SOURCE 200809L
#include "test.h"
#include "table/table.h"
#include "vec/vec.h"
#include "lang/format.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/wait.h>
#endif

/* Line number of the first occurrence of any needle (0 if none). */
static int first_hit(const char* path, const char* const* needles) {
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    char line[4096]; int ln = 0;
    while (fgets(line, sizeof line, f)) {
        ln++;
        for (int i = 0; needles[i]; i++)
            if (strstr(line, needles[i])) { fclose(f); return ln; }
    }
    fclose(f);
    return 0;
}

typedef struct { char bad[512]; int nbad; int nseen; bool saw_table; } srccheck_acc_t;

static void walk(const char* dir, const char* rel, srccheck_acc_t* acc,
                 void (*fn)(const char*, const char*, srccheck_acc_t*)) {
    DIR* d = opendir(dir);
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[1024], r[1024];
        if (snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= (int)sizeof p ||
            snprintf(r, sizeof r, "%s/%s", rel, e->d_name) >= (int)sizeof r) {   /* never skip a file unseen */
            if (!acc->nbad) snprintf(acc->bad, sizeof acc->bad, "a path under %.400s is too long to check", rel);
            acc->nbad++;
            continue;
        }
        struct stat st;
        if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { walk(p, r, acc, fn); continue; }
        size_t n = strlen(p);
        if (n > 2 && (strcmp(p + n - 2, ".c") == 0 || strcmp(p + n - 2, ".h") == 0)) fn(p, r, acc);
    }
    closedir(d);
}

static void check_getters(const char* p, const char* rel, srccheck_acc_t* acc) {
    static const char* const needles[] = { "ray_table_get_col(", "ray_table_get_col_idx(", NULL };
    acc->nseen++;
    if (strcmp(rel, "src/table/table.c") == 0) { acc->saw_table = true; return; }
    int ln = first_hit(p, needles);
    if (ln) {
        if (!acc->nbad && snprintf(acc->bad, sizeof acc->bad, "%s:%d uses a legacy getter", rel, ln) < 0) acc->bad[0] = 0;   /* a long message is cut */
        acc->nbad++;
    }
}

/* The suite runs from the repository root; accept a build directory one level
 * below it as well. */
static test_result_t test_no_legacy_getters(void) {
    struct stat st;
    const char* root = stat("src/table/table.c", &st) == 0 ? "." : "..";
    char dir[64]; snprintf(dir, sizeof dir, "%s/src", root);
    srccheck_acc_t acc = { "", 0, 0, false };
    walk(dir, "src", &acc, check_getters);
    TEST_ASSERT_FMT(acc.saw_table && acc.nseen > 50, "source tree not scanned (%d files)", acc.nseen);
    TEST_ASSERT_FMT(acc.nbad == 0, "%s (%d files)", acc.bad, acc.nbad);
    PASS();
}

/* Every [1] slot read outside table.c is marked: a dict / lambda / list /
 * MAPCOMMON slot (not-a-table), or a table slot through which no column of
 * an encoded table is read: an ownership edge, or a table proven to hold no
 * encoded slot (plain-table). */
static bool raw_list_hit(const char* line) {
    if (strstr(line, "slots[1]")) return true;
    const char* p = line;
    while ((p = strstr(p, "(ray_t**)ray_data(")) != NULL) {
        const char* q = strchr(p, ')');                 /* closes the cast */
        q = q ? strchr(q + 1, ')') : NULL;              /* closes ray_data( */
        if (q && q[1] == ')' && q[2] == '[' && q[3] == '1' && q[4] == ']') return true;
        p++;
    }
    return false;
}

static void check_raw_list(const char* p, const char* rel, srccheck_acc_t* acc) {
    if (strcmp(rel, "src/table/table.c") == 0) return;
    FILE* f = fopen(p, "rb");
    if (!f) return;
    char line[4096]; int ln = 0;
    while (fgets(line, sizeof line, f)) {
        ln++;
        if (!raw_list_hit(line)) continue;
        if (strstr(line, "/* not-a-table */") || strstr(line, "/* plain-table */")) continue;
        if (!acc->nbad) snprintf(acc->bad, sizeof acc->bad, "%s:%d reads slot [1] unmarked", rel, ln);
        acc->nbad++;
    }
    fclose(f);
}

static test_result_t test_no_raw_column_list(void) {
    struct stat st;
    const char* root = stat("src/table/table.c", &st) == 0 ? "." : "..";
    char dir[64]; snprintf(dir, sizeof dir, "%s/src", root);
    srccheck_acc_t acc = { "", 0, 0, false };
    walk(dir, "src", &acc, check_raw_list);
    TEST_ASSERT_FMT(acc.nbad == 0, "%s (%d sites)", acc.bad, acc.nbad);
    PASS();
}

/* The generation-2 materializer attaches through the persisted-attach
 * predicate only (spec "Source checks"). */
static test_result_t test_materializer_attach(void) {
    static const char* const needles[] = { "ray_index_attach_built", NULL };
    struct stat st;
    const char* root = stat("src/table/table.c", &st) == 0 ? "." : "..";
    char path[128]; snprintf(path, sizeof path, "%s/src/store/enccol.c", root);
    TEST_ASSERT_EQ_I(first_hit(path, needles), 0);
    snprintf(path, sizeof path, "%s/src/store/encidx.c", root);    /* the index-region parse */
    TEST_ASSERT_TRUE(stat(path, &st) == 0);
    TEST_ASSERT_EQ_I(first_hit(path, needles), 0);
    PASS();
}

static test_result_t test_cols_inplace_plain(void) {
    TEST_ASSERT_TRUE(ray_table_cols_inplace(NULL) == NULL);
    ray_t* v = ray_vec_new(RAY_I64, 0);
    TEST_ASSERT_FALSE(RAY_IS_ERR(v));
    TEST_ASSERT_TRUE(ray_table_cols_inplace(v) == NULL);   /* not a table */
    ray_release(v);
    ray_t* t = ray_table_new(0);
    TEST_ASSERT_FALSE(RAY_IS_ERR(t));
    ray_t* c = ray_table_cols_inplace(t);
    TEST_ASSERT_TRUE(c != NULL && !RAY_IS_ERR(c));
    ray_release(t);
    PASS();
}

/* Every "/tmp" path a test names lives under this process's own root, so
 * two suites on one host never share a file: plain paths, paths inside a
 * Rayfall or shell line, the bare root; an already-moved path and a path
 * that merely contains "/tmp" elsewhere are left alone.  The root exists. */
static test_result_t test_tmp_paths_per_process(void) {
    const char* root = ray_test_tmp_root();
    char want[12544];
    snprintf(want, sizeof want, "%s/rayforce_x/a", root);
    /* Compare complete paths, but keep diagnostics independent of their
     * potentially large length (GCC -Werror=format-truncation). */
    TEST_ASSERT(strcmp(ray_test_tmp("/tmp/rayforce_x/a"), want) == 0,
                "plain path moved under selected scratch root");
    TEST_ASSERT(strcmp(ray_test_tmp(want), want) == 0,
                "already-moved path unchanged");
    snprintf(want, sizeof want, "(.db.splayed.set \"%s/t\" T) rm -rf %s/u; cd %s", root, root, root);
    TEST_ASSERT(strcmp(ray_test_tmp("(.db.splayed.set \"/tmp/t\" T) rm -rf /tmp/u; cd /tmp"), want) == 0,
                "embedded paths moved under selected scratch root");
    TEST_ASSERT_STR_EQ(ray_test_tmp("/var/tmp/x /tmpx rf_tmp/y"), "/var/tmp/x /tmpx rf_tmp/y");
    TEST_ASSERT_TRUE(ray_test_tmp("/tmp/rayforce_x/a") == ray_test_tmp("/tmp/rayforce_x/a"));
    struct stat st;
    TEST_ASSERT_TRUE(stat(root, &st) == 0 && S_ISDIR(st.st_mode));
    PASS();
}

#if !defined(_WIN32)
/* Run this binary as a whole suite, TMPDIR=tmpdir, over the one fixture in
 * rfl_root, with stdout and stderr in log; RF_TMPWORD_OUT names the file
 * the fixture appends to.  The exit status, or -1. */
static int tmpword_run(const char* tmpdir, const char* rfl_root, const char* out,
                       const char* log, const char* jobs) {
    const char* argv[] = { test_self_exe(), "--quick", "-f", "tmpword_probe", "-j", jobs, NULL };
    fflush(stdout); fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0 || dup2(fd, 1) < 0 || dup2(fd, 2) < 0) _exit(126);
        if (setenv("TMPDIR", tmpdir, 1) || setenv("RFL_ROOT", rfl_root, 1) ||
            setenv("RF_TMPWORD_OUT", out, 1)) _exit(126);
        execv(argv[0], (char* const*)argv);
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

static bool tmpword_file_has(const char* path, const char* needle) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

static bool tmpword_dir_empty(const char* path) {
    DIR* d = opendir(path);
    if (!d) return false;
    int n = 0;
    for (struct dirent* e; (e = readdir(d)); )
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
    closedir(d);
    return n == 0;
}

/* Run this binary with --replay file, TMPDIR=tmpdir, over the fixtures in
 * rfl_root, with stdout and stderr each in a file of its own.  The exit
 * status, or -1. */
static int replay_run(const char* tmpdir, const char* rfl_root, const char* file,
                      const char* out, const char* err) {
    const char* argv[] = { test_self_exe(), "--replay", file, NULL };
    fflush(stdout); fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int o = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        int e = open(err, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (o < 0 || e < 0 || dup2(o, 1) < 0 || dup2(e, 2) < 0) _exit(126);
        if (setenv("TMPDIR", tmpdir, 1) || setenv("RFL_ROOT", rfl_root, 1)) _exit(126);
        execv(argv[0], (char* const*)argv);
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

/* The fixtures that ran, in order, one letter each: the result lines
 * "  rfl/replay_<letter> ..." of a run's stdout. */
static void replay_ran(const char* out, char* ran, size_t cap) {
    size_t n = 0;
    char line[1024];
    FILE* f = fopen(out, "rb");
    while (f && fgets(line, sizeof line, f))
        if (strncmp(line, "  rfl/replay_", 13) == 0 && n + 1 < cap) ran[n++] = line[13];
    if (f) fclose(f);
    ran[n] = '\0';
}
#endif

/* The root replaces "/tmp" in fixtures' unquoted shell lines, so a TMPDIR
 * that is not one plain shell word (a blank, a quote, '%', a leading '-')
 * stops the runner before any fixture runs, with status 2 and a message,
 * and creates nothing (#2968).  The fixture here only prints its arguments.
 * A short name runs it serially and in -j workers: the path is one
 * argument under the worker's own root, and the root is gone at exit. */
static test_result_t test_tmp_root_one_shell_word(void) {
#if defined(_WIN32)
    SKIP("spawns this binary under another TMPDIR: POSIX only");
#else
    char base[1024], rfl[1024], fx[1024], out[1024], log[1024], dir[1024], want[1024];
    TEST_PATHF(base, "%s/tmpword", ray_test_tmp_root());
    TEST_PATHF(rfl, "%s/rfl", base);
    TEST_PATHF(out, "%s/argv.out", base);
    TEST_PATHF(log, "%s/run.log", base);
    (void)ray_test_rm_rf(base);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(rfl), 0);
    /* two fixtures, so -j 2 runs them in two workers */
    for (int i = 0; i < 2; i++) {
        TEST_PATHF(fx, "%s/tmpword_probe_%d.rfl", rfl, i);
        FILE* f = fopen(fx, "wb");
        TEST_ASSERT_TRUE(f != NULL);
        fputs(";; @requires: posix\n"
              "(.sys.exec \"printf '<%s>\\n' /tmp/rfl_tmpword >> \\\"$RF_TMPWORD_OUT\\\"\") -- 0\n", f);
        fclose(f);
    }

    /* refused: nothing runs, nothing is made under TMPDIR */
    const char* bad[] = { "has space", "q'uote", "pct%d", "path:~", NULL };
    for (int i = 0; bad[i]; i++) {
        TEST_PATHF(dir, "%s/%s", base, bad[i]);
        TEST_ASSERT_EQ_I(ray_test_mkdir_p(dir), 0);
        for (int j = 0; j < 2; j++) {
            int rc = tmpword_run(dir, rfl, out, log, j ? "2" : "1");
            TEST_ASSERT_FMT(rc == 2, "TMPDIR=\"%s\" -j %d: status %d, want 2", bad[i], j + 1, rc);
            TEST_ASSERT_FMT(tmpword_file_has(log, "is not supported"),
                            "TMPDIR=\"%s\": no refusal message", bad[i]);
            TEST_ASSERT_FMT(access(out, F_OK) != 0, "TMPDIR=\"%s\": a fixture ran", bad[i]);
            TEST_ASSERT_FMT(tmpword_dir_empty(dir), "TMPDIR=\"%s\": the runner created files", bad[i]);
        }
    }
    /* a leading '-' would read as an option: refused before it is created */
    int rc = tmpword_run("-tmpword", rfl, out, log, "1");
    TEST_ASSERT_FMT(rc == 2, "TMPDIR=-tmpword: status %d, want 2", rc);
    TEST_ASSERT_TRUE(access("-tmpword", F_OK) != 0 && access(out, F_OK) != 0);

    /* A leading tilde can expand even without a colon. */
    rc = tmpword_run("~", rfl, out, log, "1");
    TEST_ASSERT_FMT(rc == 2, "TMPDIR=~: status %d, want 2", rc);
    TEST_ASSERT_TRUE(tmpword_file_has(log, "is not supported"));
    TEST_ASSERT_TRUE(access("~", F_OK) != 0 && access(out, F_OK) != 0);

    /* A Windows short name (#2981), serial then two workers: each fixture prints one
     * argument, under the root of the process that ran it */
    TEST_PATHF(dir, "%s/RUNNER~1", base);
    TEST_PATHF(want, "<%s/rayforce_t.", dir);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(dir), 0);
    for (int j = 0; j < 2; j++) {
        rc = tmpword_run(dir, rfl, out, log, j ? "2" : "1");
        TEST_ASSERT_FMT(rc == 0, "RUNNER~1 TMPDIR -j %d: status %d", j + 1, rc);
        FILE* o = fopen(out, "rb");
        TEST_ASSERT_TRUE(o != NULL);
        char line[1100];
        int n = 0;
        while (fgets(line, sizeof line, o)) {
            n++;
            size_t wl = strlen(want), ll = strlen(line);
            const char* tail = "/rfl_tmpword>\n";
            bool ok = strncmp(line, want, wl) == 0 && ll > wl + strlen(tail) &&
                      strcmp(line + ll - strlen(tail), tail) == 0;
            for (size_t k = wl; ok && k < ll - strlen(tail); k++) ok = line[k] >= '0' && line[k] <= '9';
            if (!ok) { fclose(o); TEST_ASSERT_FMT(false, "-j %d printed %s", j + 1, line); }
        }
        fclose(o);
        TEST_ASSERT_FMT(n == 2, "-j %d: %d arguments printed, want 2", j + 1, n);
        TEST_ASSERT_FMT(tmpword_dir_empty(dir), "-j %d: a scratch root was left behind", j + 1);
        TEST_ASSERT_EQ_I(unlink(out), 0);
    }
    TEST_ASSERT_EQ_I(ray_test_rm_rf(base), 0);
    PASS();
#endif
}

/* Discovery fails after scratch initialization, before any test runs (#3055). */
static test_result_t test_rfl_root_cleanup(void) {
#if defined(_WIN32)
    SKIP("spawns this binary under another RFL_ROOT: POSIX only");
#else
    char base[1024], dir[1024], missing[1024], file[1024], empty[1024], log[1024], out[1024];
    TEST_PATHF(base, "%s/rfl_root_cleanup", ray_test_tmp_root());
    TEST_PATHF(dir, "%s/tmp", base);
    TEST_PATHF(log, "%s/run.log", base);
    TEST_PATHF(out, "%s/probe.out", base);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(dir), 0);
    TEST_PATHF(missing, "%s/missing", base);
    TEST_PATHF(file, "%s/file", base);
    TEST_PATHF(empty, "%s/empty", base);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(empty), 0);
    FILE* f = fopen(file, "w");
    TEST_ASSERT_TRUE(f != NULL);
    fclose(f);

    const struct { const char* root; const char* error; } cases[] = {
        { missing, "does not exist or cannot be stat'd" },
        { file, "is not a directory" },
        { empty, "contains zero .rfl files" },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* root = cases[i].root;
        for (int j = 0; j < 2; j++) {
            int rc = tmpword_run(dir, root, out, log, j ? "2" : "1");
            TEST_ASSERT_FMT(rc == 2, "%s -j %d: status %d, want 2", root, j + 1, rc);
            TEST_ASSERT_TRUE(tmpword_file_has(log, cases[i].error));
            TEST_ASSERT_TRUE(!tmpword_file_has(log, " passed"));
            TEST_ASSERT_FMT(tmpword_dir_empty(dir), "%s -j %d: scratch left behind", root, j + 1);
        }
    }
    TEST_ASSERT_EQ_I(ray_test_rm_rf(base), 0);
    PASS();
#endif
}

/* --replay runs the known names in file order.  A name that matches no test
 * is printed, makes the replay incomplete and the status 2, unless a test
 * failed: then 1 (#3052).  The scratch root is gone after every run. */
static test_result_t test_replay_missing_names(void) {
#if defined(_WIN32)
    SKIP("spawns this binary under another TMPDIR: POSIX only");
#else
    static const struct {
        const char* what; const char* names;
        int rc; const char* ran; const char* missing[3];
    } cases[] = {
        { "missing only",        "rfl/gone_1\nrfl/gone_2\n", 2, "", { "rfl/gone_1", "rfl/gone_2" } },
        { "missing first",       "rfl/gone_1\nrfl/replay_b\nrfl/replay_a\n", 2, "ba", { "rfl/gone_1" } },
        { "missing middle",      "rfl/replay_b\nrfl/gone_1\nrfl/replay_a\n", 2, "ba", { "rfl/gone_1" } },
        { "missing last",        "rfl/replay_b\nrfl/replay_a\nrfl/gone_1\n", 2, "ba", { "rfl/gone_1" } },
        { "missing last, no newline", "rfl/replay_b\nrfl/replay_a\nrfl/gone_1", 2, "ba", { "rfl/gone_1" } },
        { "failing and missing", "rfl/replay_f\nrfl/replay_a\nrfl/gone_1\n", 1, "fa", { "rfl/gone_1" } },
        { "failing",             "rfl/replay_f\nrfl/replay_a\n", 1, "fa", { NULL } },
        { "empty",               "", 0, "", { NULL } },
        { "blank lines",         "\n\r\n", 0, "", { NULL } },
        { "valid",               "rfl/replay_b\nrfl/replay_a\n", 0, "ba", { NULL } },
        { "valid, CRLF",         "rfl/replay_b\r\nrfl/replay_a\r\n", 0, "ba", { NULL } },
        { "valid, repeated",     "rfl/replay_b\nrfl/replay_a\nrfl/replay_b\n", 0, "bab", { NULL } },
    };
    static const struct { const char* name; const char* body; } fixtures[] = {
        { "replay_a", "(+ 1 1) -- 2\n" },
        { "replay_b", "(+ 1 2) -- 3\n" },
        { "replay_f", "(+ 1 2) -- 4\n" },
    };
    char base[1024], rfl[1024], dir[1024], file[1024], out[1024], err[1024], want[128], ran[16];
    TEST_PATHF(base, "%s/replay_missing", ray_test_tmp_root());
    TEST_PATHF(rfl, "%s/rfl", base);
    TEST_PATHF(dir, "%s/tmp", base);
    TEST_PATHF(file, "%s/names", base);
    TEST_PATHF(out, "%s/out.log", base);
    TEST_PATHF(err, "%s/err.log", base);
    (void)ray_test_rm_rf(base);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(rfl), 0);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(dir), 0);
    for (size_t i = 0; i < sizeof fixtures / sizeof fixtures[0]; i++) {
        char fx[1024];
        TEST_PATHF(fx, "%s/%s.rfl", rfl, fixtures[i].name);
        FILE* f = fopen(fx, "wb");
        TEST_ASSERT_TRUE(f != NULL);
        fputs(fixtures[i].body, f);
        fclose(f);
    }

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const char* what = cases[i].what;
        FILE* f = fopen(file, "wb");
        TEST_ASSERT_TRUE(f != NULL);
        fputs(cases[i].names, f);
        fclose(f);
        int rc = replay_run(dir, rfl, file, out, err);
        TEST_ASSERT_FMT(rc == cases[i].rc, "%s: status %d, want %d", what, rc, cases[i].rc);
        replay_ran(out, ran, sizeof ran);
        TEST_ASSERT_FMT(strcmp(ran, cases[i].ran) == 0, "%s: ran \"%s\", want \"%s\"", what, ran, cases[i].ran);
        for (int k = 0; cases[i].missing[k]; k++) {
            snprintf(want, sizeof want, "replay: no test named %s\n", cases[i].missing[k]);
            TEST_ASSERT_FMT(tmpword_file_has(err, want), "%s: %s not reported", what, cases[i].missing[k]);
        }
        TEST_ASSERT_FMT(tmpword_file_has(err, "replay: incomplete") == (cases[i].missing[0] != NULL),
                        "%s: incomplete replay reported wrongly", what);
        if (cases[i].rc == 1)
            TEST_ASSERT_FMT(tmpword_file_has(out, "FAIL") && tmpword_file_has(out, "replay_f.rfl:1"),
                            "%s: the failure is not shown", what);
        TEST_ASSERT_FMT(tmpword_dir_empty(dir), "%s: a scratch root was left behind", what);
    }

    /* More repetitions than registered jobs, then both kinds of failure. */
    FILE* f = fopen(file, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    for (int i = 0; i < 20000; i++) fputs("srccheck/plain_marker_forms\n", f);
    fputs("rfl/gone_1\nrfl/replay_f\n", f);
    fclose(f);
    int rc = replay_run(dir, rfl, file, out, err);
    TEST_ASSERT_FMT(rc == 1, "long replay: status %d, want 1", rc);
    TEST_ASSERT_TRUE(tmpword_file_has(err, "replay: no test named rfl/gone_1\n"));
    TEST_ASSERT_TRUE(tmpword_file_has(err, "replay: incomplete"));
    /* The failure and summary are well beyond tmpword_file_has's buffer. */
    f = fopen(out, "rb");
    TEST_ASSERT_TRUE(f != NULL);
    int passes = 0, before_failure = -1;
    bool summary = false;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        if (strstr(line, "srccheck/plain_marker_forms")) passes++;
        if (strstr(line, "replay_f.rfl:1")) before_failure = passes;
        if (strstr(line, "20000 of 20001 passed")) summary = true;
    }
    fclose(f);
    TEST_ASSERT_EQ_I(before_failure, 20000);
    TEST_ASSERT_TRUE(summary);
    TEST_ASSERT_TRUE(tmpword_dir_empty(dir));

    TEST_ASSERT_EQ_I(ray_test_rm_rf(base), 0);
    PASS();
#endif
}

static test_result_t test_replay_file_errors(void) {
#if defined(_WIN32)
    SKIP("spawns this binary under another TMPDIR: POSIX only");
#else
    char base[1024], dir[1024], file[1024], out[1024], err[1024], want[1100];
    TEST_PATHF(base, "%s/replay_errors", ray_test_tmp_root());
    TEST_PATHF(dir, "%s/tmp", base);
    TEST_PATHF(file, "%s/missing", base);
    TEST_PATHF(out, "%s/out.log", base);
    TEST_PATHF(err, "%s/err.log", base);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(dir), 0);
    char fixture[1024];
    TEST_PATHF(fixture, "%s/pass.rfl", base);
    FILE* f = fopen(fixture, "wb");
    TEST_ASSERT_TRUE(f != NULL);
    fputs("(+ 1 1) -- 2\n", f);
    TEST_ASSERT_EQ_I(fclose(f), 0);
    for (int i = 0; i < 2; i++) {
        const char* path = i ? file : base;
        int rc = replay_run(dir, base, path, out, err);
        TEST_ASSERT_FMT(rc == 2, "%s: status %d, want 2", path, rc);
        snprintf(want, sizeof want, "cannot %s %s", i ? "open" : "read", path);
        TEST_ASSERT_TRUE(tmpword_file_has(err, want));
        TEST_ASSERT_TRUE(!tmpword_file_has(out, " passed"));
        TEST_ASSERT_TRUE(tmpword_dir_empty(dir));
    }
    TEST_ASSERT_EQ_I(ray_test_rm_rf(base), 0);
    PASS();
#endif
}

/* Cheap doubles of large/ tests: the runner gates them like the real ones
 * (--allow-large, -f large/, --quick) and lists them only under
 * RAY_TEST_LARGE_STANDIN, which srccheck/replay_allow_large sets. */
static test_result_t test_large_standin_pass(void) { PASS(); }
static test_result_t test_large_standin_fail(void) { FAIL("large/ stand-in fails on purpose"); }

const test_entry_t large_standin_entries[] = {
    { "large/standin_pass", test_large_standin_pass, NULL, NULL },
    { "large/standin_fail", test_large_standin_fail, NULL, NULL },
    { NULL, NULL, NULL, NULL },
};

#if !defined(_WIN32)
/* Run args (argv[0] included) with TMPDIR=tmpdir, RFL_ROOT=rfl_root and
 * the large/ stand-ins listed, stdout and stderr each in a file of its own.
 * The exit status, or -1. */
static int large_run(const char* tmpdir, const char* rfl_root, const char* const* args,
                     const char* out, const char* err) {
    fflush(stdout); fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int o = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        int e = open(err, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (o < 0 || e < 0 || dup2(o, 1) < 0 || dup2(e, 2) < 0) _exit(126);
        if (setenv("TMPDIR", tmpdir, 1) || setenv("RFL_ROOT", rfl_root, 1) ||
            setenv("RAY_TEST_LARGE_STANDIN", "1", 1)) _exit(126);
        execv(args[0], (char* const*)args);
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

/* The tests a run's stdout shows a result for, in order, one letter each:
 * P and F for large/standin_pass and _fail, <x> for rfl/replay_<x>, and
 * '?' for any other test (a real large/ one included). */
static void large_ran(const char* out, char* ran, size_t cap) {
    size_t n = 0;
    char line[1024];
    FILE* f = fopen(out, "rb");
    while (f && fgets(line, sizeof line, f)) {
        if (strncmp(line, "  ", 2) != 0 || line[2] == ' ' || n + 1 >= cap) continue;
        const char* name = line + 2;
        if (strncmp(name, "large/standin_pass ", 19) == 0)      ran[n++] = 'P';
        else if (strncmp(name, "large/standin_fail ", 19) == 0) ran[n++] = 'F';
        else if (strncmp(name, "rfl/replay_", 11) == 0)         ran[n++] = name[11];
        else                                                    ran[n++] = '?';
    }
    if (f) fclose(f);
    ran[n] = '\0';
}

/* How many times needle occurs in the file (its first 8 KiB). */
static int large_count(const char* path, const char* needle) {
    char buf[8192];
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    size_t len = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[len] = '\0';
    int n = 0;
    for (const char* p = buf; (p = strstr(p, needle)); p += strlen(needle)) n++;
    return n;
}

/* The reproduce command a -j run printed, split at blanks into words
 * (stored in buf); how many, or 0 if it printed none. */
static int large_reproduce(const char* out, char* buf, size_t cap, char** words, int max) {
    FILE* f = fopen(out, "rb");
    if (!f) return 0;
    bool next = false;
    int n = 0;
    while (fgets(buf, (int)cap, f)) {
        if (!next) { next = strstr(buf, "to reproduce") != NULL; continue; }
        buf[strcspn(buf, "\r\n")] = '\0';
        for (char* w = strtok(buf, " "); w && n < max - 1; w = strtok(NULL, " ")) words[n++] = w;
        break;
    }
    fclose(f);
    words[n] = NULL;
    return n;
}
#endif

/* large/ tests need several GiB, so only a filter starting with large/
 * lists them: not other filters, --quick or a plain --replay, where a
 * large/ name is reported missing, with a hint.  --replay with
 * --allow-large lists them too and keeps the named ones, in order and with
 * repetitions; -j prints that flag for a history that holds one, and the
 * printed command reproduces the failure (#3056).  Doubles only here: a
 * real large/ test showing up fails this. */
static test_result_t test_replay_allow_large(void) {
#if defined(_WIN32)
    SKIP("spawns this binary under another TMPDIR: POSIX only");
#else
    static const struct { const char* name; const char* body; } fixtures[] = {
        { "replay_a", "(+ 1 1) -- 2\n" },
        { "replay_b", "(+ 1 2) -- 3\n" },
        { "replay_f", "(+ 1 2) -- 4\n" },
    };
    char base[1024], rfl[1024], dir[1024], file[1024], out[1024], err[1024], ran[64];
    TEST_PATHF(base, "%s/replay_large", ray_test_tmp_root());
    TEST_PATHF(rfl, "%s/rfl", base);
    TEST_PATHF(dir, "%s/tmp", base);
    TEST_PATHF(file, "%s/names", base);
    TEST_PATHF(out, "%s/out.log", base);
    TEST_PATHF(err, "%s/err.log", base);
    (void)ray_test_rm_rf(base);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(rfl), 0);
    TEST_ASSERT_EQ_I(ray_test_mkdir_p(dir), 0);
    for (size_t i = 0; i < sizeof fixtures / sizeof fixtures[0]; i++) {
        char fx[1024];
        TEST_PATHF(fx, "%s/%s.rfl", rfl, fixtures[i].name);
        FILE* f = fopen(fx, "wb");
        TEST_ASSERT_TRUE(f != NULL);
        fputs(fixtures[i].body, f);
        fclose(f);
    }
    const char* self = test_self_exe();
    static const char* const hint = "add --allow-large";

    /* Selection without --replay: only a large/ filter lists the doubles. */
    static const struct { const char* what; const char* args[6]; int rc; const char* ran; } sel[] = {
        { "other filter",       { "-f", "standin_", NULL }, 0, "" },
        { "quick",              { "--quick", "-f", "large/standin_pass", NULL }, 0, "" },
        { "direct",             { "-f", "large/standin_pass", NULL }, 0, "P" },
        { "allow-large alone",  { "--allow-large", "-f", "large/standin_pass", NULL }, 2, "" },
    };
    for (size_t i = 0; i < sizeof sel / sizeof sel[0]; i++) {
        const char* args[8] = { self };
        for (int k = 0; sel[i].args[k]; k++) args[k + 1] = sel[i].args[k];
        int rc = large_run(dir, rfl, args, out, err);
        TEST_ASSERT_FMT(rc == sel[i].rc, "%s: status %d, want %d", sel[i].what, rc, sel[i].rc);
        large_ran(out, ran, sizeof ran);
        TEST_ASSERT_FMT(strcmp(ran, sel[i].ran) == 0, "%s: ran \"%s\", want \"%s\"",
                        sel[i].what, ran, sel[i].ran);
        TEST_ASSERT_FMT(tmpword_dir_empty(dir), "%s: a scratch root was left behind", sel[i].what);
    }
    TEST_ASSERT_TRUE(tmpword_file_has(err, "--allow-large only goes with --replay"));

#define NUL_NAMES "large/standin_pass\0junk\nrfl/replay_f\nrfl/replay_\0a"
    /* Replay, plain and with --allow-large.  pad zeros go before names
     * (len bytes of it if len, for a NUL); bad is how many entries are
     * malformed: a line past the 699-byte buffer or with a NUL or CR in it,
     * reported once each, with no part of it matched as a name. */
    static const struct {
        const char* what; bool allow; const char* names; int rc; const char* ran;
        const char* missing; bool hint; int pad; size_t len; int bad;
    } rep[] = {
        { "plain, ordinary",    false, "rfl/replay_b\nrfl/replay_a\n", 0, "ba", NULL, false, 0, 0, 0 },
        { "plain, large",       false, "rfl/replay_a\nlarge/standin_pass\nrfl/replay_b\n", 2, "ab",
          "large/standin_pass", true, 0, 0, 0 },
        { "plain, large failing", false, "large/standin_fail\nrfl/replay_f\n", 1, "f",
          "large/standin_fail", true, 0, 0, 0 },
        { "allowed, mixed",     true, "large/standin_pass\nrfl/replay_a\nlarge/standin_pass\nrfl/replay_b\n",
          0, "PaPb", NULL, false, 0, 0, 0 },
        { "allowed, failing",   true, "rfl/replay_b\nlarge/standin_fail\nlarge/standin_pass\n", 1, "bFP",
          NULL, false, 0, 0, 0 },
        { "allowed, ordinary",  true, "rfl/replay_a\nrfl/replay_a\n", 0, "aa", NULL, false, 0, 0, 0 },
        { "allowed, missing",   true, "rfl/replay_a\nlarge/gone\n", 2, "a", "large/gone", false, 0, 0, 0 },
        { "allowed, failing and missing", true, "large/gone\nrfl/replay_f\n", 1, "f", "large/gone", false,
          0, 0, 0 },
        { "allowed, CRLF and unended", true, "large/standin_pass\r\nrfl/replay_a\r\n\r\nlarge/standin_pass",
          0, "PaP", NULL, false, 0, 0, 0 },
        { "allowed, longest name", true, "\nrfl/replay_a\n", 2, "a", NULL, false, 699, 0, 0 },
        { "allowed, longest name, CRLF", true, "\r\nrfl/replay_a\r\n", 2, "a", NULL, false, 699, 0, 0 },
        { "allowed, 700 bytes", true, "\nrfl/replay_a\n", 2, "a", NULL, false, 700, 0, 1 },
        { "allowed, 700 bytes, CRLF", true, "\r\nrfl/replay_a\r\n", 2, "a", NULL, false, 700, 0, 1 },
        { "allowed, too long",  true, "large/standin_fail\nrfl/replay_a\n", 2, "a", NULL, false, 699, 0, 1 },
        { "allowed, too long, failing", true, "large/standin_pass\nrfl/replay_f\n", 1, "f", NULL, false,
          1500, 0, 1 },
        { "plain, too long",    false, "large/standin_fail\nrfl/replay_a\n", 2, "a", NULL, false, 699, 0, 1 },
        { "allowed, CR inside", true, "large/standin_pass\rjunk\nlarge/standin_fail\r\r\nrfl/replay_a\n",
          2, "a", NULL, false, 0, 0, 2 },
        { "allowed, CR at end, failing", true, "rfl/replay_a\nlarge/standin_fail\r", 2, "a", NULL, false,
          0, 0, 1 },
        { "allowed, CR at end, passing", true, "rfl/replay_a\nlarge/standin_pass\r", 2, "a", NULL, false,
          0, 0, 1 },
        { "allowed, NUL inside", true, NUL_NAMES, 1, "f", NULL, false, 0, sizeof NUL_NAMES - 1, 2 },
    };
    for (size_t i = 0; i < sizeof rep / sizeof rep[0]; i++) {
        const char* what = rep[i].what;
        FILE* f = fopen(file, "wb");
        TEST_ASSERT_TRUE(f != NULL);
        for (int k = 0; k < rep[i].pad; k++) fputc('0', f);
        fwrite(rep[i].names, 1, rep[i].len ? rep[i].len : strlen(rep[i].names), f);
        fclose(f);
        const char* args[] = { self, rep[i].allow ? "--allow-large" : "--replay",
                               rep[i].allow ? "--replay" : file, rep[i].allow ? file : NULL, NULL };
        int rc = large_run(dir, rfl, args, out, err);
        TEST_ASSERT_FMT(rc == rep[i].rc, "%s: status %d, want %d", what, rc, rep[i].rc);
        large_ran(out, ran, sizeof ran);
        TEST_ASSERT_FMT(strcmp(ran, rep[i].ran) == 0, "%s: ran \"%s\", want \"%s\"", what, ran, rep[i].ran);
        if (rep[i].missing) {
            char want[128];
            snprintf(want, sizeof want, "replay: no test named %s\n", rep[i].missing);
            TEST_ASSERT_FMT(tmpword_file_has(err, want), "%s: %s not reported", what, rep[i].missing);
        }
        if (rep[i].pad == 699 && !rep[i].bad)
            TEST_ASSERT_FMT(tmpword_file_has(err, "replay: no test named 000"),
                            "%s: the 699-byte name is not reported", what);
        int bad = large_count(err, "replay: malformed entry on line ");
        TEST_ASSERT_FMT(bad == rep[i].bad, "%s: %d malformed entries reported, want %d",
                        what, bad, rep[i].bad);
        TEST_ASSERT_FMT(tmpword_file_has(err, "replay: incomplete") ==
                        (rep[i].missing != NULL || rep[i].pad || rep[i].bad),
                        "%s: incomplete replay reported wrongly", what);
        TEST_ASSERT_FMT(tmpword_file_has(err, hint) == rep[i].hint, "%s: hint shown wrongly", what);
        if (rep[i].rc == 1)
            TEST_ASSERT_FMT(tmpword_file_has(out, "FAIL"), "%s: the failure is not shown", what);
        TEST_ASSERT_FMT(tmpword_dir_empty(dir), "%s: a scratch root was left behind", what);
    }
#undef NUL_NAMES

    /* A -j failure prints a command that reproduces it in one process; the
     * flag only for a history with a large/ test in it. */
    static const struct { const char* what; const char* filter; bool allow; char last; } par[] = {
        { "large",    "large/standin_", true,  'F' },
        { "ordinary", "rfl/replay_",    false, 'f' },
    };
    for (size_t i = 0; i < sizeof par / sizeof par[0]; i++) {
        const char* what = par[i].what;
        const char* args[] = { self, "-j", "2", "-f", par[i].filter, NULL };
        int rc = large_run(dir, rfl, args, out, err);
        TEST_ASSERT_FMT(rc == 1, "%s -j: status %d, want 1", what, rc);
        char line[2048], *words[8];
        int nw = large_reproduce(out, line, sizeof line, words, 8);
        TEST_ASSERT_FMT(nw == (par[i].allow ? 4 : 3), "%s: reproduce command has %d words", what, nw);
        TEST_ASSERT_FMT(strcmp(words[nw - 2], "--replay") == 0, "%s: no --replay", what);
        TEST_ASSERT_FMT(!par[i].allow || strcmp(words[1], "--allow-large") == 0,
                        "%s: no --allow-large", what);
        char path[1024];
        TEST_PATHF(path, "%s", words[nw - 1]);
        rc = large_run(dir, rfl, (const char* const*)words, out, err);
        TEST_ASSERT_FMT(rc == 1, "%s replay: status %d, want 1", what, rc);
        large_ran(out, ran, sizeof ran);
        size_t n = strlen(ran);
        TEST_ASSERT_FMT(n > 0 && ran[n - 1] == par[i].last && !strchr(ran, '?'),
                        "%s replay: ran \"%s\"", what, ran);
        TEST_ASSERT_FMT(!tmpword_file_has(err, "replay: incomplete"), "%s replay: incomplete", what);
        TEST_ASSERT_EQ_I(unlink(path), 0);
    }

    TEST_ASSERT_EQ_I(ray_test_rm_rf(base), 0);
    PASS();
#endif
}

/* P2: every request for a bound source's plain column is either guarded to
 * a ready source or a declared random-access site.  The definition and the
 * declaration (colrange.c / colrange.h) are skipped.  A `random:` marker
 * names one of the audited classes (Task 15's table), so a new site cannot
 * pass under an invented or misspelled reason. */
static const char* const plain_classes[] = {
    "index probe", "sort", "top-k sort key",
    "holistic aggregate", "wide key", "indexed v2 strategy", "first-n", "slice group",
    "STR strlen", "join", "datalog", "pivot", "window", "user value",
    "unstage: scalar holistic or wide input", "unstage: v2 whole-column strategy",
    NULL,
};
static bool plain_marker_ok(const char* line) {
    if (strstr(line, "/* ready-only */")) return true;
    const char* m = strstr(line, "/* random: ");
    if (!m) return false;
    m += strlen("/* random: ");
    const char* end = strstr(m, " */");
    if (!end) return false;
    for (int i = 0; plain_classes[i]; i++) {
        size_t n = strlen(plain_classes[i]);
        if ((size_t)(end - m) == n && strncmp(m, plain_classes[i], n) == 0) return true;
    }
    return false;
}

/* One source line requests a plain column without a marker on that line. */
static bool plain_line_bad(const char* line) {
    return strstr(line, "ray_col_src_plain(") && !plain_marker_ok(line);
}

/* Unmarked request lines in `text`, as the tree check counts them in a
 * file. */
static int plain_text_bad(const char* text) {
    char line[4096]; int bad = 0;
    while (*text) {
        const char* nl = strchr(text, '\n');
        size_t n = nl ? (size_t)(nl - text) : strlen(text);
        if (n >= sizeof line) n = sizeof line - 1;
        memcpy(line, text, n); line[n] = 0;
        if (plain_line_bad(line)) bad++;
        text += nl ? n + 1 : n;
    }
    return bad;
}

static void check_plain_requests(const char* p, const char* rel, srccheck_acc_t* acc) {
    acc->nseen++;
    if (strcmp(rel, "src/table/table.c") == 0) acc->saw_table = true;
    if (strcmp(rel, "src/store/colrange.c") == 0 || strcmp(rel, "src/store/colrange.h") == 0) return;
    FILE* f = fopen(p, "rb");
    if (!f) return;
    char line[4096]; int ln = 0;
    while (fgets(line, sizeof line, f)) {
        ln++;
        if (!plain_line_bad(line)) continue;
        if (!acc->nbad) snprintf(acc->bad, sizeof acc->bad, "%s:%d unmarked ray_col_src_plain", rel, ln);
        acc->nbad++;
    }
    fclose(f);
}

static test_result_t test_plain_requests_marked(void) {
    struct stat st;
    const char* root = stat("src/table/table.c", &st) == 0 ? "." : "..";
    char dir[64]; snprintf(dir, sizeof dir, "%s/src", root);
    srccheck_acc_t acc = { "", 0, 0, false };
    walk(dir, "src", &acc, check_plain_requests);
    TEST_ASSERT_FMT(acc.saw_table && acc.nseen > 50, "source tree not scanned (%d files)", acc.nseen);
    TEST_ASSERT_FMT(acc.nbad == 0, "%s (%d sites)", acc.bad, acc.nbad);
    PASS();
}

/* The marker check itself: the accepted forms, and the near misses. */
static test_result_t test_plain_marker_forms(void) {
    TEST_ASSERT_TRUE(plain_marker_ok("x = ray_col_src_plain(s, &c);   /* ready-only */"));
    TEST_ASSERT_TRUE(plain_marker_ok("x = ray_col_src_plain(s, &c);   /* random: wide key */"));
    TEST_ASSERT_TRUE(plain_marker_ok("x = ray_col_src_plain(s, &c);   /* random: top-k sort key */"));
    /* the P3 gather classes are gone: those sites gather by range now */
    TEST_ASSERT_FALSE(plain_marker_ok("x = ray_col_src_plain(s, &c);   /* random: top-k gather (P3) */"));
    TEST_ASSERT_FALSE(plain_marker_ok("x = ray_col_src_plain(s, &c);   /* random: selection gather (P3) */"));
    TEST_ASSERT_FALSE(plain_marker_ok("x = ray_col_src_plain(s, &c);"));
    TEST_ASSERT_FALSE(plain_marker_ok("x = ray_col_src_plain(s, &c);   /* random: */"));
    TEST_ASSERT_FALSE(plain_marker_ok("x = ray_col_src_plain(s, &c);   /* random: wide keys */"));
    TEST_ASSERT_FALSE(plain_marker_ok("x = ray_col_src_plain(s, &c);   /* random: a route that reads whole columns */"));
    TEST_ASSERT_FALSE(plain_marker_ok("x = ray_col_src_plain(s, &c);   /* ready: never decodes */"));
    /* The check is a text match on each line, not a parse: */
    /* a marker on the following line does not mark the call; */
    TEST_ASSERT_EQ_I(plain_text_bad("x = ray_col_src_plain(s, &c);\n/* random: wide key */\n"), 1);
    /* a call written in a // comment counts as a call; */
    TEST_ASSERT_EQ_I(plain_text_bad("// ray_col_src_plain(s, &c) reads the column whole\n"), 1);
    /* one marker covers every call on its line. */
    TEST_ASSERT_EQ_I(plain_text_bad("a = ray_col_src_plain(s, &c); b = ray_col_src_plain(t, &d);   /* ready-only */\n"), 0);
    TEST_ASSERT_EQ_I(plain_text_bad("a = ray_col_src_plain(s, &c); b = ray_col_src_plain(t, &d);\n"), 1);
    PASS();
}

/* P3 Task 6b: the first-n pre-pass (agg_first_n_run) reads its keys at
 * rows through their sources and gathers its groups' rows by range: its
 * body neither unstages a key nor requests a plain column.  The other
 * whole-column strategies (indexed, serial) keep their marked sites. */
static test_result_t test_firstn_reads_by_range(void) {
    struct stat st;
    const char* root = stat("src/table/table.c", &st) == 0 ? "." : "..";
    char path[128]; snprintf(path, sizeof path, "%s/src/ops/agg_engine.c", root);
    FILE* f = fopen(path, "rb");
    TEST_ASSERT_TRUE(f != NULL);
    char line[4096]; int ln = 0, body = 0, bad = 0, lines = 0;
    while (fgets(line, sizeof line, f)) {
        ln++;
        if (!body && strncmp(line, "static ray_t* agg_first_n_run(", 30) == 0 && !strchr(line, ';')) body = ln;
        if (!body) continue;
        lines++;
        if (strstr(line, "agg_keys_unstage(") || strstr(line, "ray_col_src_plain(")) { if (!bad) bad = ln; }
        if (line[0] == '}') break;
    }
    fclose(f);
    TEST_ASSERT_FMT(body && lines > 50, "agg_first_n_run not found (%d lines)", lines);
    TEST_ASSERT_FMT(bad == 0, "src/ops/agg_engine.c:%d: agg_first_n_run reads a key whole", bad);
    PASS();
}

/* P1's transitional whole-table decode (carry 4) stays removed. */
static void check_no_table_decode(const char* p, const char* rel, srccheck_acc_t* acc) {
    static const char* const needles[] = { "TABLE_DECODE_OR_RETURN", NULL };
    acc->nseen++;
    if (strcmp(rel, "src/table/table.c") == 0) acc->saw_table = true;
    int ln = first_hit(p, needles);
    if (ln) {
        if (!acc->nbad && snprintf(acc->bad, sizeof acc->bad, "%s:%d names TABLE_DECODE_OR_RETURN", rel, ln) < 0) acc->bad[0] = 0;   /* a long message is cut */
        acc->nbad++;
    }
}
static test_result_t test_no_table_decode_or_return(void) {
    struct stat st;
    const char* root = stat("src/table/table.c", &st) == 0 ? "." : "..";
    char dir[64]; snprintf(dir, sizeof dir, "%s/src", root);
    srccheck_acc_t acc = { "", 0, 0, false };
    walk(dir, "src", &acc, check_no_table_decode);
    TEST_ASSERT_FMT(acc.saw_table && acc.nseen > 50, "source tree not scanned (%d files)", acc.nseen);
    TEST_ASSERT_FMT(acc.nbad == 0, "%s (%d files)", acc.bad, acc.nbad);
    PASS();
}

/* P3's gate (Task 12): the P3 random-access classes are gone, every one of
 * those sites gathers by range, and none comes back: no audited class names
 * a P3 deferral, and no `random:` marker in the source carries "(P3)". */
static bool p3_marker_line(const char* line) {
    for (const char* m = strstr(line, "random:"); m; m = strstr(m + 1, "random:")) {
        const char* end = strstr(m, "*/");
        const char* p3 = strstr(m, "(P3)");
        if (p3 && (!end || p3 < end)) return true;
    }
    return false;
}
static void check_no_p3_markers(const char* p, const char* rel, srccheck_acc_t* acc) {
    acc->nseen++;
    if (strcmp(rel, "src/table/table.c") == 0) acc->saw_table = true;
    FILE* f = fopen(p, "rb");
    if (!f) return;
    char line[4096]; int ln = 0;
    while (fgets(line, sizeof line, f)) {
        ln++;
        if (!p3_marker_line(line)) continue;
        if (!acc->nbad) snprintf(acc->bad, sizeof acc->bad, "%s:%d a (P3) random-access marker", rel, ln);
        acc->nbad++;
    }
    fclose(f);
}
static test_result_t test_no_p3_markers(void) {
    for (int i = 0; plain_classes[i]; i++)
        TEST_ASSERT_FMT(!strstr(plain_classes[i], "(P3)"), "plain_classes names \"%s\"", plain_classes[i]);
    /* the line check itself */
    TEST_ASSERT_TRUE(p3_marker_line("x = ray_col_src_plain(s, &c);   /* random: top-k gather (P3) */"));
    TEST_ASSERT_TRUE(p3_marker_line("/* ready-only */ y(); /* random: selection gather (P3) */"));
    TEST_ASSERT_TRUE(p3_marker_line(" * random: a wide gather (P3), until the views land"));
    TEST_ASSERT_FALSE(p3_marker_line("x = ray_col_src_plain(s, &c);   /* random: wide key */"));
    TEST_ASSERT_FALSE(p3_marker_line("/* random: sort */ /* gathers by range since (P3) Task 6 */"));
    TEST_ASSERT_FALSE(p3_marker_line("/* gathers by range since (P3) Task 6 */"));
    struct stat st;
    const char* root = stat("src/table/table.c", &st) == 0 ? "." : "..";
    char dir[64]; snprintf(dir, sizeof dir, "%s/src", root);
    srccheck_acc_t acc = { "", 0, 0, false };
    walk(dir, "src", &acc, check_no_p3_markers);
    TEST_ASSERT_FMT(acc.saw_table && acc.nseen > 50, "source tree not scanned (%d files)", acc.nseen);
    TEST_ASSERT_FMT(acc.nbad == 0, "%s (%d lines)", acc.bad, acc.nbad);
    PASS();
}

/* `text` with comments and string / character literals blanked to spaces
 * (newlines kept, so line numbers hold).  Caller frees. */
static char* code_only(const char* text) {
    size_t n = strlen(text);
    char* o = malloc(n + 1);
    if (!o) return NULL;
    memcpy(o, text, n + 1);
    for (size_t i = 0; i < n; ) {
        if (text[i] == '/' && text[i + 1] == '*') {
            size_t j = i + 2;
            while (j < n && !(text[j] == '*' && text[j + 1] == '/')) j++;
            j = j < n ? j + 2 : n;
            for (size_t k = i; k < j; k++) if (o[k] != '\n') o[k] = ' ';
            i = j;
        } else if (text[i] == '/' && text[i + 1] == '/') {
            while (i < n && text[i] != '\n') o[i++] = ' ';
        } else if (text[i] == '"' || text[i] == '\'') {
            char q = text[i];
            size_t j = i + 1;
            while (j < n && text[j] != q && text[j] != '\n') j += text[j] == '\\' && j + 1 < n ? 2 : 1;
            j = j < n && text[j] == q ? j + 1 : j;
            for (size_t k = i; k < j; k++) if (o[k] != '\n') o[k] = ' ';
            i = j;
        } else {
            i++;
        }
    }
    return o;
}

static bool src_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/* A floating identifier: a token equal to a floating type or macro, a
 * token containing a classifier or magnitude / sign helper (so
 * __builtin_signbit, isnanf, fabsl, _Float64x match too), or a compiler
 * builtin naming an infinity or NaN (__builtin_inf, __builtin_nanf). */
static bool float_ident(const char* t, size_t n) {
    static const char* const exact[] = { "double", "float", "NAN", "INFINITY", NULL };
    static const char* const inside[] = { "signbit", "isnan", "isinf", "isfinite", "isnormal", "fpclassify",
                                          "fabs", "copysign", "HUGE_VAL", "_Float", NULL };
    static const char* const builtin[] = { "inf", "nan", "huge_val", NULL };
    char tok[256];
    if (n >= sizeof tok) n = sizeof tok - 1;
    memcpy(tok, t, n); tok[n] = 0;
    for (int k = 0; exact[k]; k++) if (strcmp(tok, exact[k]) == 0) return true;
    for (int k = 0; inside[k]; k++) if (strstr(tok, inside[k])) return true;
    if (strncmp(tok, "__builtin_", 10) == 0)
        for (int k = 0; builtin[k]; k++) if (strncmp(tok + 10, builtin[k], strlen(builtin[k])) == 0) return true;
    return false;
}

/* Line of the first floating construct in the code of `text` (comments and
 * literals skipped), 0 if none: a floating identifier (float_ident), or a
 * floating literal (a decimal number with '.' or an exponent, a hex number
 * with '.' or a 'p' exponent). */
static int float_code_hit(const char* text) {
    char* c = code_only(text);
    if (!c) return -1;
    int line = 1, hit = 0;
    for (size_t i = 0; c[i] && !hit; ) {
        if (c[i] == '\n') { line++; i++; continue; }
        bool num = (c[i] >= '0' && c[i] <= '9') || (c[i] == '.' && c[i + 1] >= '0' && c[i + 1] <= '9');
        if (src_ident_char(c[i]) && !num) {
            size_t j = i;
            while (src_ident_char(c[j])) j++;
            if (float_ident(c + i, j - i)) hit = line;
            i = j;
        } else if (num) {
            bool hex = c[i] == '0' && (c[i + 1] == 'x' || c[i + 1] == 'X');
            bool fl = false;
            size_t j = i;
            while (src_ident_char(c[j]) || c[j] == '.') {
                char ch = c[j];
                if (ch == '.') fl = true;
                if (hex ? (ch == 'p' || ch == 'P') : (j > i && (ch == 'e' || ch == 'E'))) {
                    fl = true;
                    if (c[j + 1] == '+' || c[j + 1] == '-') j++;
                }
                j++;
            }
            if (fl) hit = line;
            i = j;
        } else {
            i++;
        }
    }
    free(c);
    return hit;
}

static char* src_slurp(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char* t = n >= 0 ? malloc((size_t)n + 1) : NULL;
    if (t) { size_t r = fread(t, 1, (size_t)n, f); t[r] = 0; }
    fclose(f);
    return t;
}

/* The index-region validator, writer and parse decide float rules on bits:
 * release builds use -fno-signed-zeros, under which a zero's sign test
 * or a compare against zero may fold away (P4 Task 3 review).  The check
 * reads code only: a comment or message may say "10.0" or "doubles". */
static test_result_t test_encidx_float_bits(void) {
    /* the matcher itself */
    TEST_ASSERT_EQ_I(float_code_hit("/* 10.0 doubles, signbit( */ int x;"), 0);
    TEST_ASSERT_EQ_I(float_code_hit("int a; // 0.0 double isnan\nint b;"), 0);
    TEST_ASSERT_EQ_I(float_code_hit("f(\"0.0 double float\", 'x', '\\'');"), 0);
    TEST_ASSERT_EQ_I(float_code_hit("int doubles = 10, my_double = 0x1Eu, d2 = 07;"), 0);
    TEST_ASSERT_EQ_I(float_code_hit("if (signbit(x)) return;"), 1);
    TEST_ASSERT_EQ_I(float_code_hit("int a;\n  double y;"), 2);
    TEST_ASSERT_EQ_I(float_code_hit("/* x */\n/* y */ b = a < 0.0;"), 2);
    TEST_ASSERT_EQ_I(float_code_hit("b = a < 10.0;"), 1);
    TEST_ASSERT_EQ_I(float_code_hit("x = 1e3;"), 1);
    TEST_ASSERT_EQ_I(float_code_hit("x = .5f;"), 1);
    TEST_ASSERT_EQ_I(float_code_hit("x = 0x1p3;"), 1);
    TEST_ASSERT_EQ_I(float_code_hit("char q = '\"'; float z;"), 1);
    TEST_ASSERT_EQ_I(float_code_hit("s = \"a\\\"b\"; isnan(z);"), 1);
    TEST_ASSERT_EQ_I(float_code_hit("/* __builtin_signbit( __builtin_isnan( */ int x;"), 0);
    TEST_ASSERT_EQ_I(float_code_hit("// __builtin_inf() __builtin_nan(\"\")\nint x;"), 0);
    TEST_ASSERT_EQ_I(float_code_hit("if (__builtin_signbit(x)) return;"), 1);
    TEST_ASSERT_EQ_I(float_code_hit("int a;\nb = __builtin_isnan(x);"), 2);
    TEST_ASSERT_EQ_I(float_code_hit("x = __builtin_inf();"), 1);
    TEST_ASSERT_EQ_I(float_code_hit("x = __builtin_nan(\"\");"), 1);
    TEST_ASSERT_EQ_I(float_code_hit("y = fabs(x) + copysign(a, b);"), 1);
    TEST_ASSERT_EQ_I(float_code_hit("y = HUGE_VAL; _Float64 z;"), 1);
    TEST_ASSERT_EQ_I(float_code_hit("y = NAN;"), 1);
    TEST_ASSERT_EQ_I(float_code_hit("y = INFINITY;"), 1);
    TEST_ASSERT_EQ_I(float_code_hit("int nan_count = __builtin_popcountll(x), infos;"), 0);
    struct stat st;
    const char* root = stat("src/store/encidx.c", &st) == 0 ? "." : "..";
    char p[128]; snprintf(p, sizeof p, "%s/src/store/encidx.c", root);
    char* text = src_slurp(p);
    TEST_ASSERT_NOT_NULL(text);
    int ln = float_code_hit(text);
    free(text);
    TEST_ASSERT_FMT(ln == 0, "src/store/encidx.c:%d compares floating values", ln);
    PASS();
}

/* test/rfl/query/as_column_types.rfl checks `as` in a query against the
 * eager cast over a matrix whose inputs and targets are its columns' types,
 * and pins those types on one line.  Every vector type the engine names must
 * be on that line, so a new type cannot go untested (#1573). */
static test_result_t test_as_matrix_types(void) {
    static const char* const lead = "(asc (map (fn [c] (type (at M c))) MC)) -- [";
    struct stat st;
    const char* root = stat("src/table/table.c", &st) == 0 ? "." : "..";
    char path[128]; snprintf(path, sizeof path, "%s/test/rfl/query/as_column_types.rfl", root);
    FILE* f = fopen(path, "rb");
    TEST_ASSERT_NOT_NULL(f);
    char line[1024]; char types[1024] = "";
    while (fgets(line, sizeof line, f))
        if (strncmp(line, lead, strlen(lead)) == 0) { snprintf(types, sizeof types, " %s", line + strlen(lead)); break; }
    fclose(f);
    TEST_ASSERT_FMT(types[0] != 0, "%s has no type line", path);
    char* close = strchr(types, ']');
    TEST_ASSERT_NOT_NULL(close);
    close[0] = ' '; close[1] = 0;
    int ntypes = 0;
    for (int t = 0; t < RAY_PARTED_BASE; t++) {   /* plain vector types */
        const char* name = ray_type_name((int8_t)t);
        if (strcmp(name, "?") == 0) continue;
        char tok[40]; snprintf(tok, sizeof tok, " %s ", name);
        TEST_ASSERT_FMT(strstr(types, tok) != NULL, "%s has no %s column", path, name);
        ntypes++;
    }
    TEST_ASSERT_EQ_I(ntypes, 15);
    PASS();
}

/* The core makes its own function objects with ray_fn_core_unary, _binary
 * or _vary, which give them their own name.  The public constructors make
 * an embedder's native, which a query judges as a call with an effect that
 * takes its arguments whole (#2585, #2604), so a core path that made one
 * with them would move its query's answers.  Outside env.c, which defines
 * them, the code (not its comments or strings) may name a public
 * constructor only at a registration that names the object, marked by a
 * comment that starts "registered: " after it on its line.  Each marker
 * clears one name: the nearest unmarked one before it on that line.  A
 * name is caught as an identifier however it is used (called, spaced,
 * parenthesised, taken as a pointer), and as a token-pasting piece. */
static const char* const pub_ctor_names[] = { "ray_fn_unary", "ray_fn_binary", "ray_fn_vary", NULL };

static bool ident_ch(char c) {
    return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

/* Is the identifier [s, s+n) a public constructor's name, or, next to a
 * `##` on the given side, a piece that pastes into one? */
static bool pub_ctor_ident(const char* s, size_t n, bool paste_after, bool paste_before) {
    for (int i = 0; pub_ctor_names[i]; i++) {
        const char* nm = pub_ctor_names[i];
        size_t ln = strlen(nm);
        if (n == ln && memcmp(s, nm, n) == 0) return true;
        if (paste_after && n >= 4 && n < ln && memcmp(s, nm, n) == 0) return true;
        if (paste_before && n >= 4 && n < ln && memcmp(s, nm + ln - n, n) == 0) return true;
    }
    return false;
}

/* The lines of the public constructors' names that no marker clears, in
 * `text`; up to `max` of them in `lines`.  Returns how many there are. */
static int pub_ctor_unmarked(const char* text, int* lines, int max) {
    size_t len = strlen(text);
    char* code = (char*)malloc(len + 1);       /* comments and literals blanked */
    size_t* mark = (size_t*)malloc((len / 2 + 1) * sizeof(size_t));
    if (!code || !mark) { free(code); free(mark); return -1; }
    size_t nmark = 0;
    for (size_t i = 0; i < len;) {
        char c = text[i];
        if (c == '/' && text[i + 1] == '*') {
            const char* e = strstr(text + i + 2, "*/");
            size_t end = e ? (size_t)(e - text) + 2 : len;
            const char* body = text + i + 2;
            while (*body == ' ') body++;
            if (strncmp(body, "registered: ", 12) == 0) mark[nmark++] = i;
            for (; i < end; i++) code[i] = text[i] == '\n' ? '\n' : ' ';
        } else if (c == '/' && text[i + 1] == '/') {
            for (; i < len && text[i] != '\n'; i++) code[i] = ' ';
        } else if (c == '"' || c == '\'') {
            code[i++] = ' ';
            for (; i < len && text[i] != c && text[i] != '\n'; i++) {
                code[i] = ' ';
                if (text[i] == '\\' && i + 1 < len) { i++; code[i] = text[i] == '\n' ? '\n' : ' '; }
            }
            if (i < len) { code[i] = text[i] == '\n' ? '\n' : ' '; i++; }
        } else code[i] = text[i], i++;
    }
    code[len] = 0;
    /* the names, by offset */
    size_t* hit = (size_t*)malloc((len / 4 + 1) * sizeof(size_t));
    bool* cleared = (bool*)calloc(len / 4 + 1, sizeof(bool));
    if (!hit || !cleared) { free(code); free(mark); free(hit); free(cleared); return -1; }
    size_t nhit = 0;
    for (size_t i = 0; i < len;) {
        if (!ident_ch(code[i]) || (i > 0 && ident_ch(code[i - 1]))) { i++; continue; }
        size_t j = i;
        while (j < len && ident_ch(code[j])) j++;
        size_t a = j, b = i;
        while (a < len && (code[a] == ' ' || code[a] == '\t')) a++;
        while (b > 0 && (code[b - 1] == ' ' || code[b - 1] == '\t')) b--;
        bool paste_after = a + 1 < len && code[a] == '#' && code[a + 1] == '#';
        bool paste_before = b >= 2 && code[b - 1] == '#' && code[b - 2] == '#';
        if (pub_ctor_ident(code + i, j - i, paste_after, paste_before)) hit[nhit++] = i;
        i = j;
    }
    /* each marker clears the nearest unmarked name before it on its line */
    for (size_t m = 0; m < nmark; m++) {
        for (size_t h = nhit; h-- > 0;) {
            if (hit[h] > mark[m] || cleared[h]) continue;
            if (memchr(text + hit[h], '\n', mark[m] - hit[h])) break;
            cleared[h] = true;
            break;
        }
    }
    int n = 0;
    for (size_t h = 0; h < nhit; h++) {
        if (cleared[h]) continue;
        if (n < max) {
            int ln = 1;
            for (size_t k = 0; k < hit[h]; k++) ln += text[k] == '\n';
            lines[n] = ln;
        }
        n++;
    }
    free(code); free(mark); free(hit); free(cleared);
    return n;
}

static void check_public_ctor(const char* p, const char* rel, srccheck_acc_t* acc) {
    acc->nseen++;
    if (strcmp(rel, "src/lang/env.c") == 0 || strcmp(rel, "src/lang/env.h") == 0) return;
    FILE* f = fopen(p, "rb");
    if (!f) return;
    char* text = NULL;
    size_t cap = 0, len = 0, got;
    char chunk[8192];
    while ((got = fread(chunk, 1, sizeof chunk, f)) > 0) {
        if (len + got + 1 > cap) {
            cap = (len + got + 1) * 2;
            char* t = (char*)realloc(text, cap);
            if (!t) break;
            text = t;
        }
        memcpy(text + len, chunk, got);
        len += got;
    }
    fclose(f);
    int line = 0;
    int n = text ? (text[len] = 0, pub_ctor_unmarked(text, &line, 1)) : -1;
    free(text);
    if (n == 0) return;
    if (!acc->nbad) {
        if (n < 0) snprintf(acc->bad, sizeof acc->bad, "%s could not be read whole", rel);
        else snprintf(acc->bad, sizeof acc->bad, "%s:%d makes a function object with a public constructor", rel, line);
    }
    acc->nbad += n < 0 ? 1 : n;
}

static int pub_ctor_count(const char* text) {
    int line[1];
    return pub_ctor_unmarked(text, line, 1);
}

static test_result_t test_core_fn_own_ctor(void) {
    /* every way to name a public constructor is caught */
    TEST_ASSERT_EQ_I(pub_ctor_count("    ray_t* fn = ray_fn_vary(\"path\", RAY_FN_NONE, f);"), 1);
    TEST_ASSERT_EQ_I(pub_ctor_count("x = ray_fn_unary(n, 0, f);"), 1);
    TEST_ASSERT_EQ_I(pub_ctor_count("x = ray_fn_vary (n, 0, f);"), 1);
    TEST_ASSERT_EQ_I(pub_ctor_count("x = (ray_fn_vary)(n, 0, f);"), 1);
    TEST_ASSERT_EQ_I(pub_ctor_count("x = ray_fn_binary\n    (n, 0, f);"), 1);
    TEST_ASSERT_EQ_I(pub_ctor_count("ray_t* (*mk)(const char*, uint8_t, ray_vary_f) = ray_fn_vary;"), 1);
    TEST_ASSERT_EQ_I(pub_ctor_count("x = mk(&ray_fn_unary);"), 1);
    TEST_ASSERT_EQ_I(pub_ctor_count("#define MK(k) ray_fn_##k(n, 0, f)"), 1);
    TEST_ASSERT_EQ_I(pub_ctor_count("#define MK(k) ray_fn_ ## k(n, 0, f)"), 1);
    TEST_ASSERT_EQ_I(pub_ctor_count("#define MK(p) p##_vary(n, 0, f)"), 1);
    /* one marker clears one name, on its own line, after it */
    TEST_ASSERT_EQ_I(pub_ctor_count("o = ray_fn_unary(n, 0, f);   /* registered: named below */"), 0);
    TEST_ASSERT_EQ_I(pub_ctor_count("a = ray_fn_unary(n, 0, f); b = ray_fn_vary(n, 0, g);   /* registered: x */"), 1);
    TEST_ASSERT_EQ_I(pub_ctor_count("/* registered: x */ o = ray_fn_unary(n, 0, f);"), 1);
    TEST_ASSERT_EQ_I(pub_ctor_count("o = ray_fn_unary(n, 0, f);\n/* registered: x */"), 1);
    TEST_ASSERT_EQ_I(pub_ctor_count("o = ray_fn_unary(n, 0, f);   // registered: x"), 1);
    TEST_ASSERT_EQ_I(pub_ctor_count("o = ray_fn_unary(n, 0, \"/* registered: x */\");"), 1);
    /* not a public constructor: the core's own, another name, a comment or a string */
    TEST_ASSERT_EQ_I(pub_ctor_count("    ray_t* fn = ray_fn_core_vary(\"path\", RAY_FN_NONE, f);"), 0);
    TEST_ASSERT_EQ_I(pub_ctor_count("x = my_ray_fn_vary(n); y = ray_fn_vary_x(n); z = ray_fn_unaryx;"), 0);
    TEST_ASSERT_EQ_I(pub_ctor_count("/* ray_fn_unary / ray_fn_binary / ray_fn_vary give */"), 0);
    TEST_ASSERT_EQ_I(pub_ctor_count("// ray_fn_vary(n, 0, f)\ns = \"ray_fn_vary(\"; c = '\\'';"), 0);
    TEST_ASSERT_EQ_I(pub_ctor_count("#define NM(k) v##k(n)\n#define V(x) x##_value"), 0);
    struct stat st;
    const char* root = stat("src/table/table.c", &st) == 0 ? "." : "..";
    char dir[64]; snprintf(dir, sizeof dir, "%s/src", root);
    srccheck_acc_t acc = { "", 0, 0, false };
    walk(dir, "src", &acc, check_public_ctor);
    TEST_ASSERT_FMT(acc.nseen > 50, "source tree not scanned (%d files)", acc.nseen);
    TEST_ASSERT_FMT(acc.nbad == 0, "%s (%d sites)", acc.bad, acc.nbad);
    PASS();
}

const test_entry_t srccheck_entries[] = {
    { "srccheck/no_legacy_getters", test_no_legacy_getters, NULL, NULL },
    { "srccheck/no_raw_column_list",  test_no_raw_column_list,  NULL, NULL },
    { "srccheck/materializer_attach", test_materializer_attach, NULL, NULL },
    { "srccheck/cols_inplace_plain", test_cols_inplace_plain, NULL, NULL },
    { "srccheck/tmp_paths_per_process", test_tmp_paths_per_process, NULL, NULL },
    { "srccheck/tmp_root_one_shell_word", test_tmp_root_one_shell_word, NULL, NULL },
    { "srccheck/rfl_root_cleanup", test_rfl_root_cleanup, NULL, NULL },
    { "srccheck/replay_file_errors", test_replay_file_errors, NULL, NULL },
    { "srccheck/replay_missing_names", test_replay_missing_names, NULL, NULL },
    { "srccheck/replay_allow_large", test_replay_allow_large, NULL, NULL },
    { "srccheck/plain_requests_marked",      test_plain_requests_marked,      NULL, NULL },
    { "srccheck/plain_marker_forms",         test_plain_marker_forms,         NULL, NULL },
    { "srccheck/no_table_decode_or_return",  test_no_table_decode_or_return,  NULL, NULL },
    { "srccheck/firstn_reads_by_range",      test_firstn_reads_by_range,      NULL, NULL },
    { "srccheck/no_p3_markers",              test_no_p3_markers,              NULL, NULL },
    { "srccheck/encidx_float_bits",          test_encidx_float_bits,          NULL, NULL },
    { "srccheck/as_matrix_types",            test_as_matrix_types,            NULL, NULL },
    { "srccheck/core_fn_own_ctor",           test_core_fn_own_ctor,           NULL, NULL },
    { NULL, NULL, NULL, NULL },
};
