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

#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif !defined(RAY_OS_WINDOWS)
#define _GNU_SOURCE
#endif

#include "store/enccol.h"    /* ray_enccol_cache_trim at the statement boundary */
#include "lang/format.h"
#include "app/repl.h"
#include "app/term.h"
#include "core/ipc.h"
#include "core/poll.h"
#include "core/timer.h"
#include "core/pool.h"
#include "lang/env.h"
#include "lang/eval.h"
#include "lang/internal.h"
#include "lang/nfo.h"
#include "core/termesc.h"   /* every error line and report is escaped (#1935) */
#include "lang/parse.h"
#include "lang/sig.h"
#include "lang/syscmd.h"
#include "mem/heap.h"
#include "mem/sys.h"
#include "ops/ops.h"
#include "store/serde.h"
#include "core/profile.h"
#include "core/qlog.h"
#include "table/sym.h"
#include "table/dict.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>

#if defined(RAY_OS_WINDOWS)
#include <io.h>
#include <windows.h>
#define isatty _isatty
#define STDIN_FD 0
#else
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#define STDIN_FD STDIN_FILENO
#endif

#if defined(__APPLE__)
#include <sys/types.h>
#include <sys/sysctl.h>
#endif

/* Forward declaration — defined in core/runtime.c */
const char* ray_error_msg(void);

/* ===== Progress bar renderer (Unicode, 1/8-step partial blocks) =====
 *
 * Used both by the push-based profiler progress (CSV loader) and the
 * new pull-based query progress callback. All output goes to stderr
 * and is in-place redraw via \r + \e[K. Call clear_progress() to wipe
 * the bar when the query/phase finishes. */

/* Left half-block cap, right half-block cap, full block, and the
 * seven partial-fill blocks 1/8 .. 7/8. UTF-8 bytes. */
static const char* const PB_FULL  = "\xe2\x96\x88"; /* █ */
static const char* const PB_PARTS[8] = {
    "",                 /* 0/8 — empty, we print space instead */
    "\xe2\x96\x8f",     /* 1/8 ▏ */
    "\xe2\x96\x8e",     /* 2/8 ▎ */
    "\xe2\x96\x8d",     /* 3/8 ▍ */
    "\xe2\x96\x8c",     /* 4/8 ▌ */
    "\xe2\x96\x8b",     /* 5/8 ▋ */
    "\xe2\x96\x8a",     /* 6/8 ▊ */
    "\xe2\x96\x89",     /* 7/8 ▉ */
};
static const char* const PB_CAP_L = "\xe2\x96\x95"; /* ▕ */
static const char* const PB_CAP_R = "\xe2\x96\x8f"; /* ▏ */

/* Terminal width, probed lazily once. Bar rendering never exceeds
 * (width-1) display columns so it cannot wrap onto a second line —
 * wrapped bars are impossible to clear reliably with a single-line
 * \e[2K, and were leaving artefacts on screen. */
static int progress_term_cols(void) {
    static int cached = 0;
    if (cached) return cached;
#if defined(RAY_OS_WINDOWS)
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    HANDLE herr = GetStdHandle(STD_ERROR_HANDLE);
    if (herr && GetConsoleScreenBufferInfo(herr, &csbi)) {
        int w = csbi.srWindow.Right - csbi.srWindow.Left + 1;
        cached = (w > 10) ? w : 80;
    } else {
        cached = 80;
    }
#else
    struct winsize ws;
    if (ioctl(STDERR_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 10)
        cached = ws.ws_col;
    else
        cached = 80;
#endif
    return cached;
}

static const char* fmt_bytes(int64_t bytes, char* buf, size_t bufsz) {
    if (bytes < 0) bytes = 0;
    double v = (double)bytes;
    const char* unit;
    if      (v >= 1e9) { v /= 1e9; unit = "G"; }
    else if (v >= 1e6) { v /= 1e6; unit = "M"; }
    else if (v >= 1e3) { v /= 1e3; unit = "K"; }
    else               { unit = "B"; }
    snprintf(buf, bufsz, "%.1f%s", v, unit);
    return buf;
}

static void render_progress_full(int64_t done, int64_t total,
                                   const char* op, const char* phase,
                                   double elapsed_sec,
                                   int64_t mem_used, int64_t mem_total,
                                   int64_t bytes_done, int64_t bytes_total) {
    int cols = progress_term_cols();
    /* Reserve a chunk for labels + percent + elapsed; give the rest
     * to the bar. Minimum bar is 10 cells, maximum 40. */
    int bar_width = cols - 40;
    if (bar_width > 40) bar_width = 40;
    if (bar_width < 10) bar_width = 10;
    int sub_total = bar_width * 8;
    double pct = 0.0;
    int full = 0;
    int frac = 0;
    if (total > 0) {
        pct = (double)done / (double)total;
        if (pct > 1.0) pct = 1.0;
        /* A dispatch can finish before its enclosing query's cleanup and
         * finalization phases.  Reserve 100% for the final snapshot (which
         * clears the line) so the live bar never claims completion early. */
        if (pct >= 1.0) pct = 0.99;
        int sub = (int)(pct * sub_total);
        full = sub / 8;
        frac = sub % 8;
    }

    /* Build the text tail (labels + times) into a bounded buffer so
     * we can truncate it together with the bar to fit the terminal. */
    char tail[256];
    int tp = 0;
    if (total > 0)
        tp += snprintf(tail + tp, sizeof(tail) - tp, " %3.0f%%", pct * 100.0);
    if (op && *op)
        tp += snprintf(tail + tp, sizeof(tail) - tp, " \xc2\xb7 %s", op);
    if (phase && *phase)
        tp += snprintf(tail + tp, sizeof(tail) - tp, "%s%s",
                       (op && *op) ? ": " : " \xc2\xb7 ", phase);
    if (elapsed_sec > 0.0)
        tp += snprintf(tail + tp, sizeof(tail) - tp, " \xc2\xb7 %.1fs", elapsed_sec);
    /* Byte-metered ops (CSV load) show input consumed / input size.  It goes
     * before the memory gauge because it is the thing the percentage is
     * actually measuring. */
    if (bytes_total > 0) {
        char db[16], tbb[16];
        fmt_bytes(bytes_done, db, sizeof(db));
        fmt_bytes(bytes_total, tbb, sizeof(tbb));
        tp += snprintf(tail + tp, sizeof(tail) - tp, " \xc2\xb7 %s/%s", db, tbb);
    }
    /* Live heap footprint against physical RAM — explicitly labelled "mem"
     * so it can't be misread as a position in the input. */
    if (mem_used > 0 && mem_total > 0) {
        char ub[16], tb[16];
        fmt_bytes(mem_used, ub, sizeof(ub));
        fmt_bytes(mem_total, tb, sizeof(tb));
        tp += snprintf(tail + tp, sizeof(tail) - tp, " \xc2\xb7 mem %s/%s", ub, tb);
    }

    /* Clear the line first, then draw. Using \e[2K avoids leaving
     * stale tail text when a shorter render overwrites a longer one. */
    fprintf(stderr, "\033[2K\033[0G\033[2m%s", PB_CAP_L);
    for (int i = 0; i < bar_width; i++) {
        if (i < full)               fputs(PB_FULL, stderr);
        else if (i == full && frac) fputs(PB_PARTS[frac], stderr);
        else                        fputc(' ', stderr);
    }
    fputs(PB_CAP_R, stderr);

    /* Budget for tail: terminal width minus the bar caps (2) minus
     * bar cells, minus a safety margin of 1 to avoid landing exactly
     * on the last column (which some terminals wrap anyway). */
    int budget = cols - bar_width - 3;
    if (budget < 0) budget = 0;
    if (tp > budget) tp = budget;
    fwrite(tail, 1, (size_t)tp, stderr);

    fputs("\033[0m", stderr);
    fflush(stderr);
}

static void clear_progress(void) {
    /* \e[2K clears the entire current line (not just from cursor to
     * end, which is what \e[K would do). \e[0G moves the cursor to
     * column 0. Combined, this reliably wipes whatever the last
     * render left on the current terminal row. */
    fprintf(stderr, "\033[2K\033[0G");
    fflush(stderr);
}

/* Pull-based query progress adapter — called by the core runtime
 * at sync points (between ops, radix phase boundaries, pivot phase
 * transitions). Zero work when the query finishes under min_ms. */
static void repl_query_progress_cb(const ray_progress_t* p, void* user) {
    (void)user;
    if (p->final) { clear_progress(); return; }
    render_progress_full((int64_t)p->rows_done, (int64_t)p->rows_total,
                         p->op_name, p->phase, p->elapsed_sec,
                         p->mem_used, p->mem_total,
                         (int64_t)p->bytes_done, (int64_t)p->bytes_total);
}

/* ===== Profiler span tree printer (reads from g_ray_profile) ===== */

/* Recursively print the span tree.  `total_ns` is the whole-query wall time
 * (for the %-of-total figure); `*level_ns` is set on return to the summed
 * wall time of the spans printed at THIS level, so a parent can subtract it
 * to get its own EXCLUSIVE (self) time — the per-operator self-time view of
 * where time actually went, since cumulative time hides it inside the root. */
static int32_t profile_print_tree(int32_t idx, int32_t indent,
                                  int64_t total_ns, int64_t* level_ns) {
    int64_t acc = 0;   /* summed wall of spans printed at this level */
    while (idx < g_ray_profile.n) {
        ray_prof_span_t* sp = &g_ray_profile.spans[idx];

        switch (sp->type) {
        case RAY_PROF_SPAN_START: {
            for (int32_t i = 0; i < indent; i++) fprintf(stdout, "\xe2\x94\x82 ");
            fprintf(stdout, "\xe2\x95\xad %s\n", sp->msg);
            idx++;
            int64_t child_ns = 0;
            idx = profile_print_tree(idx, indent + 1, total_ns, &child_ns);
            if (idx < g_ray_profile.n) {
                ray_prof_span_t* ep = &g_ray_profile.spans[idx];
                int64_t wall = ep->ts - sp->ts;
                int64_t self = wall - child_ns; if (self < 0) self = 0;
                acc += wall;
                double ms = (double)wall / 1e6;
                for (int32_t i = 0; i < indent; i++) fprintf(stdout, "\xe2\x94\x82 ");
                fprintf(stdout, "\xe2\x95\xb0\xe2\x94\x80\xe2\x94\xa4 %.3f ms", ms);
                /* Exclusive time + share of the whole query — surface these
                 * whenever a span has children (self < wall) or is a
                 * meaningful slice, so the bottleneck operator stands out. */
                if (child_ns > 0)
                    fprintf(stdout, " self=%.3f ms", (double)self / 1e6);
                if (total_ns > 0)
                    fprintf(stdout, " %.0f%%", (double)wall * 100.0 / (double)total_ns);
                /* Append the captured per-operator payload: result rows, net
                 * allocation, and parallelism (worker count and effective
                 * parallelism = worker busy time / wall time). Only heavy
                 * operators carry a payload; phase spans stay bare. */
                int64_t dmem = ep->sys_cur - sp->sys_cur;
                if (ep->rows_out > 0 || ep->qs_workers > 0 || dmem != 0) {
                    fprintf(stdout, "  rows=%lld", (long long)ep->rows_out);
                    if (dmem != 0)
                        fprintf(stdout, " mem=%+.1fKB", (double)dmem / 1024.0);
                    if (ep->qs_workers > 0) {
                        double  par  = wall > 0
                            ? (double)(ep->qs_busy_ns - sp->qs_busy_ns) / (double)wall : 0.0;
                        fprintf(stdout, " w=%u par=%.1fx", ep->qs_workers, par);
                    }
                }
                fprintf(stdout, "\n");
                idx++;
            }
            break;
        }
        case RAY_PROF_SPAN_END:
            if (level_ns) *level_ns = acc;
            return idx;
        case RAY_PROF_SPAN_TICK: {
            int64_t wall = 0;
            if (idx > 0)
                wall = sp->ts - g_ray_profile.spans[idx - 1].ts;
            acc += wall;
            for (int32_t i = 0; i < indent; i++) fprintf(stdout, "\xe2\x94\x82 ");
            fprintf(stdout, "\xe2\x9c\xb6  %s: %.3f ms\n", sp->msg, (double)wall / 1e6);
            idx++;
            break;
        }
        }
    }
    if (level_ns) *level_ns = acc;
    return idx;
}

static void profile_print(bool use_color) {
    if (!g_ray_profile.active || g_ray_profile.n == 0) return;
    if (use_color) fprintf(stdout, "\033[90m");
    int64_t total_ns = g_ray_profile.n > 0
        ? g_ray_profile.spans[g_ray_profile.n - 1].ts - g_ray_profile.spans[0].ts : 0;
    int64_t root_ns = 0;
    profile_print_tree(0, 0, total_ns, &root_ns);
    if (use_color) fprintf(stdout, "\033[0m");
    fflush(stdout);
}

#ifndef RAYFORCE_GIT_COMMIT
#define RAYFORCE_GIT_COMMIT "unknown"
#endif
#ifndef RAYFORCE_BUILD_DATE
#define RAYFORCE_BUILD_DATE "unknown"
#endif

static void get_cpu_name(char* buf, size_t sz) {
#if defined(__linux__)
    FILE* f = fopen("/proc/cpuinfo", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "model name", 10) == 0) {
                char* p = strchr(line, ':');
                if (p) {
                    p++;
                    while (*p == ' ') p++;
                    size_t len = strlen(p);
                    if (len > 0 && p[len - 1] == '\n') p[len - 1] = '\0';
                    snprintf(buf, sz, "%s", p);
                    fclose(f);
                    return;
                }
            }
        }
        fclose(f);
    }
    snprintf(buf, sz, "unknown");
#elif defined(__APPLE__)
    size_t len = sz;
    if (sysctlbyname("machdep.cpu.brand_string", buf, &len, NULL, 0) != 0)
        snprintf(buf, sz, "unknown");
#elif defined(RAY_OS_WINDOWS)
    /* The brand string the firmware reported, same text as /proc/cpuinfo's
     * "model name"; it is padded with trailing spaces, so trim them. */
    DWORD n = (DWORD)sz;
    if (RegGetValueA(HKEY_LOCAL_MACHINE,
                     "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                     "ProcessorNameString", RRF_RT_REG_SZ, NULL,
                     buf, &n) == ERROR_SUCCESS) {
        size_t len = strlen(buf);
        while (len > 0 && buf[len - 1] == ' ') buf[--len] = '\0';
    } else {
        snprintf(buf, sz, "unknown");
    }
#else
    snprintf(buf, sz, "unknown");
#endif
}

static int64_t get_total_mem_mb(void) {
#if defined(__linux__)
    long pages = sysconf(_SC_PHYS_PAGES);
    long page_sz = sysconf(_SC_PAGESIZE);
    if (pages > 0 && page_sz > 0)
        return (int64_t)pages * (int64_t)page_sz / (1024 * 1024);
    return 0;
#elif defined(__APPLE__)
    int64_t mem = 0;
    size_t len = sizeof(mem);
    sysctlbyname("hw.memsize", &mem, &len, NULL, 0);
    return mem / (1024 * 1024);
#elif defined(RAY_OS_WINDOWS)
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);
    return (int64_t)(ms.ullTotalPhys / (1024 * 1024));
#else
    return 0;
#endif
}

static void print_banner(bool use_color) {
    char cpu[256];
    get_cpu_name(cpu, sizeof(cpu));
    int64_t mem_mb = get_total_mem_mb();
    int ncores = (int)ray_cpu_set_count();   /* the CPUs this process may run on */

    /* "Using" count reflects the actual worker-pool size, not ncores.
     * ray_pool_get() is a lazy initializer — callers might not have
     * touched it yet, so compute the effective pool size the same way
     * the pool default does. */
    uint32_t pool_workers = 0;
    {
        ray_pool_t* p = ray_pool_get();
        if (p) pool_workers = ray_pool_total_workers(p);
    }
    if (pool_workers == 0)
        pool_workers = (uint32_t)ncores;

    if (use_color) fprintf(stdout, "\033[1m");
    fprintf(stdout,
        "  RayforceDB: %s %s\n"
        "  %s %"PRId64"(MB) %d logical CPU(s)\n"
        "  Using %u worker(s)\n"
#ifdef DEBUG
        "  Build: debug (ASan + UBSan, -O0)\n"
#endif
        "  Documentation: https://rayforcedb.com/\n"
        "  Github: https://github.com/RayforceDB/rayforce\n"
        "  Type :? for the command list, :h NAME for how a builtin is called.\n",
        ray_version_string(), RAYFORCE_BUILD_DATE,
        cpu, mem_mb, ncores,
        pool_workers);
    if (use_color) fprintf(stdout, "\033[0m");
}

#define PIPE_BUF_SIZE 4096

/* The detail printed after an error code: the error's own message, or else
 * the value of an uncaught (raise x), which carries no message.  `buf`
 * holds the rendering; ray_raise_render bounds it to `cap`. */
static const char* repl_error_detail(ray_t* err, char* buf, size_t cap) {
    const char* detail = ray_err_msg(err);
    if (detail) return detail;
    return ray_raise_render(buf, cap) ? buf : NULL;
}

/* Snippet rendering for error traces.  SNIPPET_CONTEXT bytes is the most
 * of a line shown on either side of the failing position before it is cut
 * with "...". */
#define SNIPPET_CONTEXT 160


/* Code point ranges a terminal shows in no cell (combining marks: the
 * main nonspacing and enclosing ranges, variation selectors, zero-width
 * space, joiners and marks) and in two (East Asian Wide and Fullwidth,
 * the emoji blocks U+1F300 to U+1FAFF and the other usual wide symbols).
 * Sorted and disjoint, for snippet_cp_in.  The marker under an error
 * aligns by this table, one character at a time: grapheme clusters,
 * emoji sequences and a terminal's own choices are not modelled. */
typedef struct { uint32_t lo, hi; } snippet_range_t;
static const snippet_range_t snippet_zero_width[] = {
    {0x300, 0x36F}, {0x483, 0x489}, {0x591, 0x5BD}, {0x5BF, 0x5BF}, {0x5C1, 0x5C2}, {0x5C4, 0x5C5},
    {0x5C7, 0x5C7}, {0x610, 0x61A}, {0x64B, 0x65F}, {0x670, 0x670}, {0x6D6, 0x6DC}, {0x6DF, 0x6E4},
    {0x6E7, 0x6E8}, {0x6EA, 0x6ED}, {0x711, 0x711}, {0x730, 0x74A}, {0x7A6, 0x7B0}, {0x7EB, 0x7F3},
    {0x816, 0x819}, {0x81B, 0x823}, {0x825, 0x827}, {0x829, 0x82D}, {0x859, 0x85B}, {0x8D3, 0x8E1},
    {0x8E3, 0x902}, {0x93A, 0x93A}, {0x93C, 0x93C}, {0x941, 0x948}, {0x94D, 0x94D}, {0x951, 0x957},
    {0x962, 0x963}, {0x981, 0x981}, {0x9BC, 0x9BC}, {0x9C1, 0x9C4}, {0x9CD, 0x9CD}, {0x9E2, 0x9E3},
    {0xA01, 0xA02}, {0xA3C, 0xA3C}, {0xA41, 0xA42}, {0xA47, 0xA48}, {0xA4B, 0xA4D}, {0xA70, 0xA71},
    {0xA75, 0xA75}, {0xA81, 0xA82}, {0xABC, 0xABC}, {0xAC1, 0xAC5}, {0xAC7, 0xAC8}, {0xACD, 0xACD},
    {0xB01, 0xB01}, {0xB3C, 0xB3C}, {0xB3F, 0xB3F}, {0xB41, 0xB44}, {0xB4D, 0xB4D}, {0xBC0, 0xBC0},
    {0xBCD, 0xBCD}, {0xC3E, 0xC40}, {0xC46, 0xC48}, {0xC4A, 0xC4D}, {0xCBC, 0xCBC}, {0xCCC, 0xCCD},
    {0xD41, 0xD44}, {0xD4D, 0xD4D}, {0xDCA, 0xDCA}, {0xDD2, 0xDD4}, {0xDD6, 0xDD6}, {0xE31, 0xE31},
    {0xE34, 0xE3A}, {0xE47, 0xE4E}, {0xEB1, 0xEB1}, {0xEB4, 0xEBC}, {0xEC8, 0xECD}, {0xF18, 0xF19},
    {0xF35, 0xF35}, {0xF37, 0xF37}, {0xF39, 0xF39}, {0xF71, 0xF7E}, {0xF80, 0xF84}, {0xF86, 0xF87},
    {0xF8D, 0xFBC}, {0xFC6, 0xFC6}, {0x102D, 0x1030}, {0x1032, 0x1037}, {0x1039, 0x103A}, {0x1058, 0x1059},
    {0x1160, 0x11FF}, {0x135D, 0x135F}, {0x1712, 0x1714}, {0x1732, 0x1734}, {0x1752, 0x1753}, {0x1772, 0x1773},
    {0x17B4, 0x17B5}, {0x17B7, 0x17BD}, {0x17C6, 0x17C6}, {0x17C9, 0x17D3}, {0x17DD, 0x17DD}, {0x180B, 0x180F},
    {0x18A9, 0x18A9}, {0x1920, 0x1922}, {0x1927, 0x1928}, {0x1932, 0x1932}, {0x1939, 0x193B}, {0x1A17, 0x1A18},
    {0x1AB0, 0x1AFF}, {0x1B00, 0x1B03}, {0x1B34, 0x1B34}, {0x1B36, 0x1B3A}, {0x1B3C, 0x1B3C}, {0x1B42, 0x1B42},
    {0x1B6B, 0x1B73}, {0x1DC0, 0x1DFF}, {0x200B, 0x200F}, {0x2028, 0x202E}, {0x2060, 0x2064}, {0x20D0, 0x20FF},
    {0x2CEF, 0x2CF1}, {0x2DE0, 0x2DFF}, {0x302A, 0x302D}, {0x3099, 0x309A}, {0xA66F, 0xA672}, {0xA674, 0xA67D},
    {0xA69E, 0xA69F}, {0xA6F0, 0xA6F1}, {0xA802, 0xA802}, {0xA806, 0xA806}, {0xA80B, 0xA80B}, {0xA825, 0xA826},
    {0xA8C4, 0xA8C5}, {0xA8E0, 0xA8F1}, {0xFB1E, 0xFB1E}, {0xFE00, 0xFE0F}, {0xFE20, 0xFE2F}, {0xFEFF, 0xFEFF},
    {0x101FD, 0x101FD}, {0x10A01, 0x10A0F}, {0x10A38, 0x10A3F}, {0x1D167, 0x1D169}, {0x1D17B, 0x1D182}, {0x1D185, 0x1D18B},
    {0x1D1AA, 0x1D1AD}, {0x1E8D0, 0x1E8D6}, {0x1E944, 0x1E94A}, {0xE0001, 0xE0001}, {0xE0020, 0xE007F}, {0xE0100, 0xE01EF},
};
static const snippet_range_t snippet_wide[] = {
    {0x1100, 0x115F}, {0x231A, 0x231B}, {0x2329, 0x232A}, {0x23E9, 0x23EC}, {0x23F0, 0x23F0}, {0x23F3, 0x23F3},
    {0x25FD, 0x25FE}, {0x2614, 0x2615}, {0x2648, 0x2653}, {0x267F, 0x267F}, {0x2693, 0x2693}, {0x26A1, 0x26A1},
    {0x26AA, 0x26AB}, {0x26BD, 0x26BE}, {0x26C4, 0x26C5}, {0x26CE, 0x26CE}, {0x26D4, 0x26D4}, {0x26EA, 0x26EA},
    {0x26F2, 0x26F3}, {0x26F5, 0x26F5}, {0x26FA, 0x26FA}, {0x26FD, 0x26FD}, {0x2705, 0x2705}, {0x270A, 0x270B},
    {0x2728, 0x2728}, {0x274C, 0x274C}, {0x274E, 0x274E}, {0x2753, 0x2755}, {0x2757, 0x2757}, {0x2795, 0x2797},
    {0x27B0, 0x27B0}, {0x27BF, 0x27BF}, {0x2B1B, 0x2B1C}, {0x2B50, 0x2B50}, {0x2B55, 0x2B55}, {0x2E80, 0x303E},
    {0x3041, 0x33FF}, {0x3400, 0x4DBF}, {0x4E00, 0x9FFF}, {0xA000, 0xA4CF}, {0xA960, 0xA97F}, {0xAC00, 0xD7A3},
    {0xF900, 0xFAFF}, {0xFE10, 0xFE19}, {0xFE30, 0xFE6F}, {0xFF00, 0xFF60}, {0xFFE0, 0xFFE6}, {0x16FE0, 0x16FE4},
    {0x17000, 0x18CFF}, {0x1B000, 0x1B2FF}, {0x1F004, 0x1F004}, {0x1F0CF, 0x1F0CF}, {0x1F18E, 0x1F18E}, {0x1F191, 0x1F19A},
    {0x1F200, 0x1F251}, {0x1F300, 0x1FAFF}, {0x20000, 0x2FFFD}, {0x30000, 0x3FFFD},
};

static bool snippet_cp_in(uint32_t cp, const snippet_range_t* r, size_t n) {
    if (n == 0 || cp < r[0].lo || cp > r[n - 1].hi) return false;
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cp < r[mid].lo) hi = mid;
        else if (cp > r[mid].hi) lo = mid + 1;
        else return true;
    }
    return false;
}

/* Terminal cells the n-byte UTF-8 character at `c` takes: 0 or 2 by the
 * tables above, 1 otherwise. */
static int snippet_char_width(const char* c, size_t n) {
    const unsigned char* u = (const unsigned char*)c;
    uint32_t cp;
    switch (n) {
    case 2: cp = (uint32_t)(u[0] & 0x1F) << 6 | (u[1] & 0x3F); break;
    case 3: cp = (uint32_t)(u[0] & 0x0F) << 12 | (uint32_t)(u[1] & 0x3F) << 6 | (u[2] & 0x3F); break;
    case 4: cp = (uint32_t)(u[0] & 0x07) << 18 | (uint32_t)(u[1] & 0x3F) << 12 |
                 (uint32_t)(u[2] & 0x3F) << 6 | (u[3] & 0x3F); break;
    default: return 1;
    }
    if (snippet_cp_in(cp, snippet_zero_width, sizeof snippet_zero_width / sizeof snippet_zero_width[0]))
        return 0;
    if (snippet_cp_in(cp, snippet_wide, sizeof snippet_wide / sizeof snippet_wide[0]))
        return 2;
    return 1;
}

/* Format a rich error message with source snippet, carets, and stack trace. */
static void fmt_error_with_trace(FILE* fp, ray_t* err, ray_t* trace, bool use_color) {
    char err_code[8] = {0};
    memcpy(err_code, err->sdata, err->slen < 7 ? err->slen : 7);
    char raised[512];
    const char* detail = repl_error_detail(err, raised, sizeof(raised));

    fprintf(fp, "\n");
    if (use_color) fprintf(fp, "\033[1;31m");
    fputs("  \xc3\x97 Error: ", fp);
    ray_esc_puts(fp, err_code);
    if (use_color) fprintf(fp, "\033[0m");
    fprintf(fp, "\n");

    int64_t nframes = ray_len(trace);
    int64_t show = nframes < 5 ? nframes : 5;

    for (int64_t fi = 0; fi < show; fi++) {
        ray_t* frame = ((ray_t**)ray_data(trace))[fi];
        /* Where it points: the same computation `try` gives a handler
         * its frames by (ray_error_frame_locate). */
        ray_frame_loc_t loc;
        if (!ray_error_frame_locate(frame, &loc)) continue;
        ray_t** felems = (ray_t**)ray_data(frame);
        const char* fname = loc.file;
        size_t fname_len = loc.file_len;
        const char* src_end = loc.source + loc.src_len;
        const char* line_start = loc.line_start;
        const char* at = loc.at;
        int64_t line_num = loc.line;
        const char* line_end = at;
        while (line_end < src_end && *line_end != '\n') line_end++;

        /* The header's column counts characters (a tab is one); the
         * snippet shows a window of a very long line. */
        int64_t char_col = loc.col;
        const char* win_start = line_start;
        if (at - line_start > SNIPPET_CONTEXT) {
            win_start = at - SNIPPET_CONTEXT / 2;
            while (win_start < at && ((unsigned char)*win_start & 0xC0) == 0x80) win_start++;
        }
        const char* win_end = line_end;
        if (line_end - at > SNIPPET_CONTEXT) {
            win_end = at + SNIPPET_CONTEXT / 2;
            while (win_end > at && ((unsigned char)*win_end & 0xC0) == 0x80) win_end--;
        }
        bool cut_left = win_start > line_start, cut_right = win_end < line_end;

        int64_t display_line = line_num + 1;
        int gutter = 1;
        { int64_t tmp = display_line; while (tmp >= 10) { gutter++; tmp /= 10; } }

        fprintf(fp, "\n");
        if (use_color) fprintf(fp, "\033[90m");
        fprintf(fp, "   \xe2\x95\xad\xe2\x94\x80[");
        if (use_color) fprintf(fp, "\033[36m");
        ray_esc_write(fp, fname, fname_len, false);
        if (use_color) fprintf(fp, "\033[33m");
        fprintf(fp, ":%" PRId64 ":%" PRId64, display_line, char_col + 1);
        if (use_color) fprintf(fp, "\033[90m");
        fprintf(fp, "]\n");

        if (use_color) fprintf(fp, "\033[36m");
        fprintf(fp, " %*" PRId64, gutter, display_line);
        if (use_color) fprintf(fp, "\033[90m");
        fprintf(fp, " \xe2\x94\x82 ");
        if (use_color) fprintf(fp, "\033[0m");
        fputs(cut_left ? "..." : "", fp);
        ray_esc_write(fp, win_start, (size_t)(win_end - win_start), true);
        fputs(cut_right ? "...\n" : "\n", fp);

        /* The marker sits under the failing character as the line is
         * printed: the text before it is echoed as its tabs and, for
         * everything else, as many spaces as cells it takes on a terminal,
         * an escaped byte as many as its spelling (ray_esc_unit). */
        for (int row = 0; row < 2; row++) {
            if (use_color) fprintf(fp, "\033[90m");
            fprintf(fp, " %*s \xe2\x94\x82 ", gutter, "");
            if (cut_left) fputs("   ", fp);
            for (const char* c = win_start; c < at; ) {
                char esc[RAY_ESC_UNIT_MAX];
                bool escaped;
                size_t n = ray_esc_unit(c, at, true, esc, &escaped);
                if (escaped) for (size_t w = strlen(esc); w > 0; w--) fputc(' ', fp);
                else if (*c == '\t') fputc('\t', fp);
                else for (int w = snippet_char_width(c, n); w > 0; w--) fputc(' ', fp);
                c += n;
            }
            if (row == 1) break;
            if (use_color) fprintf(fp, "\033[35m");
            fprintf(fp, "\xe2\x96\xb2\n");
        }
        if (use_color) fprintf(fp, "\033[35m");
        fprintf(fp, "\xe2\x95\xb0\xe2\x94\x80 ");
        if (use_color) fprintf(fp, "\033[1;31m");
        if (fi == 0) {
            ray_esc_puts(fp, err_code);
            if (detail) { fputs(": ", fp); ray_esc_puts(fp, detail); }
            if (ray_error_usage()) { fputs("; usage: ", fp); ray_esc_puts(fp, ray_error_usage()); }
        }
        if (use_color) fprintf(fp, "\033[0m");
        fprintf(fp, "\n");

        if (use_color) fprintf(fp, "\033[90m");
        fprintf(fp, "   \xe2\x95\xb0\xe2\x94\x80 in ");
        if (felems[2] && !RAY_IS_ERR(felems[2])) {
            if (use_color) fprintf(fp, "\033[32m");
            ray_esc_write(fp, ray_str_ptr(felems[2]), ray_str_len(felems[2]), false);
        } else {
            if (use_color) fprintf(fp, "\033[32m");
            fprintf(fp, "\xce\xbb");
        }
        if (use_color) fprintf(fp, "\033[0m");
        fprintf(fp, "\n");
    }

    if (nframes > show) {
        if (use_color) fprintf(fp, "\033[90m");
        fprintf(fp, "   ... %" PRId64 " more frames\n", nframes - show);
        if (use_color) fprintf(fp, "\033[0m");
    }
    fprintf(fp, "\n");
}

/* The integer or string under `key` in the dict `d`, or NULL (borrowed). */
static ray_t* repl_frame_at(ray_t* d, const char* key) {
    if (!d || RAY_IS_ERR(d) || d->type != RAY_DICT) return NULL;
    int64_t i = ray_dict_find_sym(d, ray_sym_intern(key, strlen(key)));
    ray_t* vals = ray_dict_vals(d);
    if (i < 0 || !vals || vals->type != RAY_LIST || i >= vals->len) return NULL;
    return ((ray_t**)ray_data(vals))[i];
}

/* Under the line of an error that came back from a server, the server's
 * frames (ray_err_trace): where it was raised there, innermost first. */
static void repl_print_remote_trace(FILE* fp, ray_t* err, bool use_color) {
    ray_t* t = ray_err_trace(err);
    if (!t || t->type != RAY_LIST) return;
    for (int64_t i = 0; i < t->len; i++) {
        ray_t* f = ((ray_t**)ray_data(t))[i];
        ray_t* file = repl_frame_at(f, "file");
        ray_t* line = repl_frame_at(f, "line");
        ray_t* col = repl_frame_at(f, "col");
        ray_t* more = repl_frame_at(f, "more");
        ray_t* hidden = repl_frame_at(f, "hidden");
        if (use_color) fprintf(fp, "\033[90m");
        bool ints = line && line->type == -RAY_I64 && col && col->type == -RAY_I64;
        if (file && file->type == -RAY_STR && ints) {
            fputs("  on server: ", fp);
            ray_esc_write(fp, ray_str_ptr(file), ray_str_len(file), false);
            fprintf(fp, ":%" PRId64 ":%" PRId64 "\n", line->i64, col->i64);
        }
        else if (more && more->type == -RAY_I64)
            fprintf(fp, "  on server: ... %" PRId64 " more frames\n", more->i64);
        else if (hidden && hidden->type == -RAY_I64)
            fprintf(fp, "  on server: %" PRId64 " frames of the server's own code\n", hidden->i64);
        if (use_color) fprintf(fp, "\033[0m");
    }
}

/* Pretty-print a result value */
static void repl_print_result(FILE* fp, ray_t* val, bool use_color) {
    RAY_ASSERT_VALUE(val);
    if (RAY_IS_NULL(val)) return;
    if (RAY_IS_ERR(val)) {
        ray_t* trace = ray_get_error_trace();
        if (trace && ray_len(trace) > 0) {
            fmt_error_with_trace(fp, val, trace, use_color);
            ray_clear_error_trace();
        } else {
            char err_code[8] = {0};
            memcpy(err_code, val->sdata, val->slen < 7 ? val->slen : 7);
            if (use_color) fprintf(fp, "\033[1;31m");
            fputs("error: ", fp);
            ray_esc_puts(fp, err_code);
            char raised[512];
            const char* detail = repl_error_detail(val, raised, sizeof(raised));
            if (detail) { fputs(": ", fp); ray_esc_puts(fp, detail); }
            if (ray_error_usage()) { fputs("; usage: ", fp); ray_esc_puts(fp, ray_error_usage()); }
            if (use_color) fprintf(fp, "\033[0m");
            fprintf(fp, "\n");
        }
        repl_print_remote_trace(fp, val, use_color);
        return;
    }
    ray_fmt_pp_print(fp, val);
    fprintf(fp, "\n");
}

/* Whether the REPL may print escape sequences: on a terminal that has them. */
static bool repl_use_color(const ray_repl_t* repl) {
    return repl->term && !repl->term->plain;
}

ray_repl_t* ray_repl_create(ray_poll_t* poll) {
    ray_t* block = ray_alloc(sizeof(ray_repl_t));
    if (!block) return NULL;
    ray_repl_t* repl = (ray_repl_t*)ray_data(block);
    memset(repl, 0, sizeof(*repl));
    repl->_block = block;
    repl->poll   = poll;
    repl->id     = -1;
    /* Inherit profiler state set at startup (-t N) so the banner
     * and the first eval-and-print both see the correct flag. */
    repl->timeit = g_ray_profile.active;

    if (isatty(STDIN_FD)) {
        repl->term = ray_term_create();
        if (repl->term)
            ray_term_install_signals(repl->term);
        /* Wire the Unicode progress bar for long-running queries —
         * only on a tty so piped / scripted runs stay clean, and not on
         * a plain one, which cannot redraw a line. Default
         * show-after is 500 ms (rayforce's
         * interactive feel wants the bar on sub-second queries too).
         * Override via RAY_PROGRESS_MIN_MS env var. */
        if (isatty(STDERR_FILENO) && !(repl->term && repl->term->plain)) {
            uint64_t min_ms = 500;
            const char* s = getenv("RAY_PROGRESS_MIN_MS");
            if (s && *s) {
                long v = strtol(s, NULL, 10);
                if (v >= 0) min_ms = (uint64_t)v;
            }
            ray_progress_set_callback(repl_query_progress_cb, NULL, min_ms, 100);
        }
    }
    return repl;
}

void ray_repl_destroy(ray_repl_t* repl) {
    if (!repl) return;
    if (repl->term) {
        ray_term_destroy(repl->term);
    }
    ray_free(repl->_block);
}

/* ===== Remote-REPL session ==========================================
 *
 * (.repl.connect "host:port") routes subsequent local REPL inputs to a
 * remote rayforce via ray_ipc_send_verbose() instead of ray_eval_str.
 * This is a thin per-line redirect on top of the existing .ipc.* family
 * — no new wire path, no separate event loop.  Single session at a
 * time (matches a typical remote-REPL UX); reconnect to a different
 * address closes the previous handle automatically.
 *
 * State lives in this file so eval_and_print can check it without
 * pulling in another header or a new compile unit. */

/* Pretty-print a ray_t to a stdio stream — defined in ops/builtins.c
 * (used by `(println val)`).  Not in a public header. */
extern void ray_lang_print(FILE* fp, ray_t* val);

static int64_t      g_remote_handle    = -1;
static uint64_t     g_remote_serial    = 0;    /* the session's connection: its handle may be another's by now */
static char         g_remote_addr[128] = {0};
/* The currently-running interactive REPL's terminal, set by
 * ray_repl_run before entering the line loop.  Used by .repl.connect /
 * .repl.disconnect to update the prompt prefix without pushing a
 * pointer through the eval pipeline.  NULL in piped / file mode —
 * connect still works (state is updated; eval_and_print_remote uses
 * it), the prompt simply has no prefix to render. */
static ray_term_t*  g_active_term      = NULL;

bool ray_repl_remote_active(void) { return g_remote_handle >= 0; }
int64_t ray_repl_remote_handle(void) { return g_remote_handle; }
const char* ray_repl_remote_addr(void) {
    return g_remote_handle >= 0 ? g_remote_addr : NULL;
}

ray_t* ray_repl_connect_fn(ray_t* host_port_str) {
    if (!host_port_str || !ray_is_atom(host_port_str) ||
        host_port_str->type != -RAY_STR)
        return ray_error("type", "expected host:port string");

    /* .ipc.open already handles the host:port[:user:password] split
     * and the connect-error-to-rayfall-error mapping; reusing it
     * keeps .repl.connect a one-line wrapper instead of a parallel
     * implementation that drifts. */
    ray_t* opened = ray_hopen_fn(&host_port_str, 1);
    if (!opened || RAY_IS_ERR(opened)) return opened;
    if (!ray_is_atom(opened) ||
        (opened->type != -RAY_I64 && opened->type != -RAY_I32)) {
        ray_release(opened);
        return ray_error("io", "ipc.open returned non-handle");
    }

    int64_t h = (opened->type == -RAY_I64) ? opened->i64 : opened->i32;

    int64_t  old        = g_remote_handle;
    uint64_t old_serial = g_remote_serial;
    g_remote_handle = h;
    g_remote_serial = ray_ipc_handle_serial(h);

    size_t n = ray_str_len(host_port_str);
    if (n >= sizeof(g_remote_addr)) n = sizeof(g_remote_addr) - 1;
    memcpy(g_remote_addr, ray_str_ptr(host_port_str), n);
    g_remote_addr[n] = '\0';

    if (g_active_term) ray_term_set_prompt_prefix(g_active_term, g_remote_addr);
    /* Drop any prior session: leaving its socket open would leak the
     * server-side connection slot. */
    ray_ipc_close_serial(old, old_serial);
    return opened;
}

ray_t* ray_repl_disconnect_fn(ray_t** args, int64_t n) {
    (void)args; (void)n;
    if (g_remote_handle < 0) return RAY_NULL_OBJ;
    int64_t h = g_remote_handle;
    g_remote_handle    = -1;
    g_remote_addr[0]   = '\0';
    if (g_active_term) ray_term_set_prompt_prefix(g_active_term, NULL);
    ray_ipc_close_serial(h, g_remote_serial);
    return RAY_NULL_OBJ;
}

void ray_repl_runtime_end(void) {
    g_remote_handle  = -1;
    g_remote_addr[0] = '\0';
}

/* strcmp comparator over char* cells, for sorting completion candidates. */
static int repl_comp_cmp(const void* a, const void* b) {
    return strcmp(*(const char* const*)a, *(const char* const*)b);
}

/* (.repl.complete "prefix") -> sorted sym vector of namespace candidates
 * whose name begins with `prefix`: builtins, keywords, and user bindings.
 *
 * This is the engine side of the REPL's own tab-completion (issue #441),
 * exposed as a read-only verb so editor tooling can query it over IPC and
 * get semantic completion of names the engine knows in the live session,
 * not just a static keyword list.  It reuses ray_env_lookup_prefix — the
 * same primitive the terminal client's completion draws from — so the two
 * can never drift.  History-word completion is intentionally omitted: it
 * is client-local and meaningless to a remote caller. */
ray_t* ray_repl_complete_fn(ray_t* prefix_str) {
    if (!ray_is_atom(prefix_str) || prefix_str->type != -RAY_STR)
        return ray_error("type", ".repl.complete expects a string prefix, got %s",
                         ray_type_name(prefix_str->type));

    const char* prefix = ray_str_ptr(prefix_str);
    int64_t     plen   = (int64_t)ray_str_len(prefix_str);

    /* Size the candidate buffer to cover every global binding plus
     * headroom for the static keyword list.  ray_env_lookup_prefix caps
     * itself at max_results and dedups, so this never overruns. */
    int64_t      cap     = (int64_t)ray_env_global_count() + 256;
    const char** results = (const char**)ray_sys_alloc((size_t)cap * sizeof(const char*));
    if (!results) return ray_error("oom", NULL);

    int64_t count = ray_env_lookup_prefix(prefix ? prefix : "", plen, results, cap);

    /* Sort for a stable, editor-friendly ordering (mirrors .fs.list). */
    if (count > 1)
        qsort(results, (size_t)count, sizeof(const char*), repl_comp_cmp);

    ray_t* out = ray_vec_new(RAY_SYM, count);
    if (!out || RAY_IS_ERR(out)) {
        ray_sys_free(results);
        return out ? out : ray_error("oom", NULL);
    }
    out->len = count;
    int64_t* ids = (int64_t*)ray_data(out);
    for (int64_t i = 0; i < count; i++)
        ids[i] = ray_sym_intern(results[i], strlen(results[i]));

    ray_sys_free(results);
    return out;
}

/* eval_and_print's remote branch: send the raw input string to the
 * connected server with RAY_IPC_FLAG_VERBOSE set so server-side
 * stdout/stderr written during eval are captured and returned to us
 * inside the response list.  Print captured output first, then the
 * evaluated result (if any). */
static void eval_and_print_remote(const char* input) {
    ray_t* msg = ray_str(input, strlen(input));
    if (!msg) {
        fprintf(stderr, "error: oom building message\n");
        return;
    }

    bool   open = ray_ipc_handle_serial(g_remote_handle) == g_remote_serial;
    ray_t* resp = ray_ipc_send_verbose(open ? g_remote_handle : -1, msg);
    ray_release(msg);

    if (!resp) {
        fprintf(stderr, "error: no response\n");
        return;
    }
    if (RAY_IS_ERR(resp)) {
        const char* what = ray_err_code(resp);
        fputs("error: ", stderr);
        ray_esc_puts(stderr, what && *what ? what : "ipc");
        fputc('\n', stderr);
        repl_print_remote_trace(stderr, resp, false);
        /* Do NOT auto-disconnect on error — most rayfall errors (type,
         * domain, parse, etc.) are recoverable at the REPL level.  The
         * user can call (.repl.disconnect) explicitly if they prefer. */
        ray_error_free(resp);   /* not reference counted: freed, not released */
        return;
    }

    /* eval_payload's VERBOSE path produces [captured_str, result].
     * If the server fell back to the no-capture path (tmpfile/dup
     * failure on its side) it still wraps as a list with empty
     * captured_str — clients can rely on the shape. */
    ray_t* result = resp;
    if (resp->type == RAY_LIST && resp->len >= 2) {
        ray_t** items = (ray_t**)ray_data(resp);
        ray_t*  cap   = items[0];
        if (cap && cap->type == -RAY_STR) {
            size_t cl = ray_str_len(cap);
            if (cl > 0) fwrite(ray_str_ptr(cap), 1, cl, stdout);
        }
        result = items[1];
    }
    if (result && result != RAY_NULL_OBJ && !RAY_IS_ERR(result)) {
        ray_lang_print(stdout, result);
        fputc('\n', stdout);
    } else if (result && RAY_IS_ERR(result)) {
        fputs("error: ", stderr);
        ray_esc_puts(stderr, ray_err_code(result));
        fputc('\n', stderr);
        repl_print_remote_trace(stderr, result, false);
    }
    fflush(stdout);
    /* An error cell is not reference counted: freed, not released with
     * the list. */
    if (resp->type == RAY_LIST && resp->rc == 1)
        for (int64_t i = 0; i < resp->len; i++) {
            ray_t** cells = (ray_t**)ray_data(resp);
            if (cells[i] && RAY_IS_ERR(cells[i])) { ray_error_free(cells[i]); cells[i] = NULL; }
        }
    ray_release(resp);
}

/* Under an undefined-name error, the builtins the name may stand for
 * (#3084).  The name is read from the message undefined_name_error writes;
 * the error itself is left as it is. */
static void repl_print_name_hint(FILE* fp, ray_t* err, bool use_color) {
    static const char tail[] = "' undefined";
    const size_t tlen = sizeof(tail) - 1;
    const char* msg = ray_err_msg(err);
    size_t n = msg ? strlen(msg) : 0;
    if (strcmp(ray_err_code(err), "name") != 0 || n <= tlen + 1 || msg[0] != '\'' ||
        memcmp(msg + n - tlen, tail, tlen) != 0) return;

    const char* u = msg + 1;
    size_t ulen = n - tlen - 1;
    if ((ulen == 4 && memcmp(u, "help", 4) == 0) ||
        (ulen == 1 && u[0] == '?') ||
        (ulen == 3 && memcmp(u, "doc", 3) == 0)) {
        if (use_color) fprintf(fp, "\033[90m");
        fprintf(fp, "hint: type :? for REPL commands, :h NAME for builtin help");
        if (use_color) fprintf(fp, "\033[0m");
        fprintf(fp, "\n");
        return;
    }

    const char* to[RAY_SIG_HINT_N];
    int k = ray_sig_name_hints(u, ulen, to);
    if (k == 0) return;
    if (use_color) fprintf(fp, "\033[90m");
    if (k == 1) {
        fprintf(fp, "hint: did you mean '%s'?", to[0]);
    } else {
        /* Not interchangeable: each with what it does. */
        fprintf(fp, "hint: did you mean one of these?");
        for (int i = 0; i < k; i++) {
            const char* what = ray_sig_summary(to[i]);
            /* A summary's first clause tells them apart. */
            fprintf(fp, "\n  %s: %.*s", to[i], what ? (int)strcspn(what, ";.") : 0, what ? what : "");
        }
    }
    if (use_color) fprintf(fp, "\033[0m");
    fprintf(fp, "\n");
}

static void eval_and_print(ray_term_t* term, const char* input,
                           bool use_color, bool timeit) {
    /* Remote-REPL redirect: when a session is active every input goes
     * to the connected server.  Profiling/timing in remote mode is the
     * server's responsibility (server-side -t setting), so we skip the
     * local profiler scaffolding entirely and never touch ray_eval.
     *
     * Exception: `.repl.*` calls always evaluate locally — they manage
     * the client-side session state, so forwarding them to the server
     * would be a no-op (server's own session state is irrelevant) and
     * would prevent the user from ever calling .repl.disconnect from
     * inside a remote session. */
    if (g_remote_handle >= 0) {
        const char* p = input;
        while (*p == ' ' || *p == '\t') p++;
        bool is_repl_ctl = (strncmp(p, "(.repl.", 7) == 0);
        if (!is_repl_ctl) {
            eval_and_print_remote(input);
            return;
        }
    }

    /* Read the live profiler flag, not the `timeit` parameter: the latter
     * is a per-loop cached copy of g_ray_profile.active that is only
     * refreshed after colon-commands, so toggling the profiler from a
     * normal expression — `(.sys.timeit 1)` — would otherwise leave the
     * REPL scaffolding disabled.  Remote-REPL mode has already returned
     * above, so there is no case where profiling should be suppressed
     * while the flag is set. */
    (void)timeit;
    bool profiling = g_ray_profile.active;

    if (profiling) {
        ray_profile_snapshot();
        ray_profile_reset();
        ray_profile_span_start("top-level");
    }

    /* Query-statistics ring: bracket the whole parse+eval+materialize so the
     * logged duration is the time to answer the query.  No-op when disabled. */
    ray_qlog_ctx_t qc;
    ray_qlog_begin(&qc);

    ray_term_clear_interrupt();
    ray_eval_clear_interrupt();
    ray_query_mem_begin();
    ray_query_time_save_t qtsave;
    ray_query_time_begin(&qtsave, true);
    if (term) ray_term_eval_begin(term);

    ray_t* nfo = ray_nfo_create(RAY_NFO_REPL_NAME, strlen(RAY_NFO_REPL_NAME), input, strlen(input));
    ray_clear_error_trace();
    ray_raise_clear();
    uint64_t wire_errors = ray_serde_errors_read();

    ray_t* parsed = ray_parse_with_nfo(input, nfo);
    if (profiling) ray_profile_tick("parse");

    ray_t* result;
    if (RAY_IS_ERR(parsed)) {
        result = parsed;
    } else {
        ray_t* prev_nfo = ray_eval_get_nfo();
        ray_eval_set_nfo(nfo);
        result = ray_eval(parsed);
        ray_eval_set_nfo(prev_nfo);
        if (profiling) ray_profile_tick("eval");
        ray_release(parsed);
    }
    ray_release(nfo);
    ray_eval_request_end();   /* the text's closure templates, unless kept */

    /* Clear any pull-based progress state left over from this
     * top-level eval. Some paths (e.g. ray_group_indices_fn invoked from
     * the select builtin) emit progress updates without going
     * through ray_execute, so the ray_execute wrapper's cleanup
     * never runs and the bar would otherwise stay on screen. This
     * is the one guaranteed per-eval boundary in the REPL. */
    ray_progress_end();

    if (ray_is_lazy(result)) {
        result = ray_lazy_materialize(result);
        if (profiling) ray_profile_tick("materialize");
    }
    result = ray_query_time_end(&qtsave, result);
    result = ray_query_mem_result(result);

    if (term) ray_term_eval_end(term);

    if (profiling) {
        ray_profile_span_end("top-level");
    }

    ray_qlog_end(&qc, input, strlen(input), result, NULL);

    /* An interrupted statement still ends here: whatever it built before the
     * ^C is free now and goes back at the boundary below like any other. */
    if (ray_term_interrupted()) {
        ray_term_clear_interrupt();
        ray_eval_clear_interrupt();
        fprintf(stdout, "\n^C\n");
        fflush(stdout);
        if (result && !RAY_IS_ERR(result)) ray_release(result);
    } else {
        if (result) {
            repl_print_result(stdout, result, use_color);
            /* Local names, for a person at a terminal: not in a remote
             * session, nor when a server's error came in meanwhile. */
            if (RAY_IS_ERR(result) && term && isatty(STDOUT_FILENO) && g_remote_handle < 0 &&
                ray_serde_errors_read() == wire_errors)
                repl_print_name_hint(stdout, result, use_color);
            fflush(stdout);
            if (!RAY_IS_ERR(result)) ray_release(result);
        }
        if (profiling) profile_print(use_color);
    }

    ray_heap_gc();
    ray_enccol_cache_trim();
    ray_heap_relieve();
    /* Statement boundary.  Check BEFORE stamping: the clock still holds the
     * end of the previous statement, so what we measure is the gap between
     * statements — the time the process actually sat idle.  Stamping first
     * would measure this statement's own duration instead, and a loop of
     * statements longer than the threshold would then sweep after every one
     * of them, discarding the working set the next is about to fault back
     * in. */
    ray_heap_decay();
    ray_heap_note_activity();
}

/* `type_label` and `cmd_match` were inlined into the previous bespoke
 * `:t`/`:env`/`:clear` dispatcher.  The shared lang/syscmd registry
 * subsumes both; their replacements live in lang/syscmd.c. */

static bool handle_command(ray_repl_t* repl, const char* str, size_t len) {
    if (len == 0 || str[0] != ':') return false;

    bool color = repl_use_color(repl);

    /* Strip the leading `:`; the rest is "name args" — same shape the
     * `.sys.cmd` builtin parses.  Route through the shared registry so
     * REPL commands and Rayfall-level system commands stay in lockstep
     * (any new entry in lang/syscmd.c shows up here automatically). */
    ray_syscmd_ctx_t ctx = { repl, color };
    ray_t* result = ray_syscmd_dispatch(str + 1, len - 1, &ctx, /*allow_shell=*/false);

    if (result && RAY_IS_ERR(result)) {
        ray_err_t kind = ray_err_from_obj(result);
        ray_release(result);
        if (kind == RAY_ERR_DOMAIN) {
            /* Unknown command — keep the v1-style hint so muscle memory
             * for `:?` and `:t` still works on typos. */
            if (color) fprintf(stdout, "\033[1;33m");
            ray_esc_fprintf(stdout, ". Unknown command: %.*s.", (int)len, str);
            if (color) fprintf(stdout, "\033[0m");
            fprintf(stdout, "\n");
            if (color) fprintf(stdout, "\033[90m");
            fprintf(stdout, "Type :? for help.");
            if (color) fprintf(stdout, "\033[0m");
            fprintf(stdout, "\n");
        } else {
            /* Real error from the handler — surface its message. */
            if (color) fprintf(stdout, "\033[1;31m");
            fprintf(stdout, ". error\n");
            if (color) fprintf(stdout, "\033[0m");
        }
    } else if (result && result != RAY_NULL_OBJ) {
        /* Handler returned a value (e.g. listener id) — discard; the
         * REPL surface for system commands is "do the thing", not
         * "print the return value".  Real Rayfall expressions go
         * through the regular eval path. */
        ray_release(result);
    }

    /* A piped REPL uses block-buffered stdout.  Every command response is
     * complete at this boundary, including output printed by handlers and
     * errors printed above, so make it visible before waiting for more input. */
    fflush(stdout);

    /* Track timeit echoing so the prompt reflects current state. */
    repl->timeit = g_ray_profile.active;
    return true;
}

/* ===== Interactive mode — poll-driven ===== */

/* SIGINT at the prompt: drop the line being typed and prompt again. */
static void repl_clear_line(ray_term_t* term) {
    ray_term_clear_interrupt();
    ray_eval_clear_interrupt();
    term->comp_cycling = 0;
    term->esc_state = 0;
    term->buf_len = 0;
    term->buf_pos = 0;
    term->multiline_len = 0;
#if !defined(RAY_OS_WINDOWS)
    /* A cooked tty has echoed the ^C itself. */
    { ssize_t r_ = term->plain ? write(STDOUT_FILENO, "\n", 1)
                               : write(STDOUT_FILENO, "^C\n", 3); (void)r_; }
#endif
    ray_term_prompt(term);
    fflush(stdout);
}

/* read_fn of the SIGINT pipe: a signal that came while the loop waited.
 * One an evaluation already answered (it clears the flag) leaves the line
 * alone. */
static ray_t* repl_sigint(ray_poll_t* poll, ray_selector_t* sel)
{
    (void)poll;
    ray_repl_t* repl = (ray_repl_t*)sel->data;
    ray_term_sigint_drain();
    if (ray_term_interrupted()) repl_clear_line(repl->term);
    return NULL;
}

/* repl_read callback: called when stdin has data.
 * Reads one byte via term_getc, feeds it to term_feed.
 * Returns a ray_t* string when a line is complete, NULL otherwise. */
static ray_t* repl_read(ray_poll_t* poll, ray_selector_t* sel)
{
    (void)poll;
    ray_repl_t* repl = (ray_repl_t*)sel->data;
    ray_term_t* term = repl->term;

    /* A SIGINT the loop has not served yet came before this byte: its pipe
     * may be served after stdin in the same wakeup, which would clear what
     * was typed after it. */
    if (ray_term_interrupted()) {
        ray_term_sigint_drain();
        repl_clear_line(term);
    }

    int64_t sz = ray_term_getc(term);
    if (sz <= 0) {
        if (sz == -2) {
            repl_clear_line(term);
            return NULL;
        }
        /* EOF (Ctrl-D).  Inside a remote session, treat as
         * "disconnect from remote, return to local prompt" rather
         * than killing the whole REPL — matches ssh / mosh UX where
         * the first Ctrl-D logs out of the remote and the second
         * exits the local shell. */
        if (ray_repl_remote_active()) {
            ray_t* args = NULL;
            ray_release(ray_repl_disconnect_fn(&args, 0));
            term->buf_len = 0;
            term->buf_pos = 0;
            term->multiline_len = 0;
            ray_term_prompt(term);
            fflush(stdout);
            return NULL;
        }
        ray_poll_exit(poll, 0);
        return NULL;
    }

    ray_t* line = ray_term_feed(term);
    if (line == RAY_TERM_EOF) {
        if (ray_repl_remote_active()) {
            ray_t* args = NULL;
            ray_release(ray_repl_disconnect_fn(&args, 0));
            term->buf_len = 0;
            term->buf_pos = 0;
            term->multiline_len = 0;
            ray_term_prompt(term);
            fflush(stdout);
            return NULL;
        }
        ray_poll_exit(poll, 0);
        return NULL;
    }
    return line;
}

/* Whether a submission holds only whitespace and `;` comments, by the
 * parser's rules (skip_ws_and_comments): nothing to evaluate. */
static bool repl_input_blank(const char* s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (s[i] == ';') {
            while (i < len && s[i] != '\n') i++;
        } else if (s[i] != ' ' && s[i] != '\t' && s[i] != '\n' && s[i] != '\r') {
            return false;
        }
    }
    return true;
}

/* repl_on_data callback: receives a complete line string.
 * Handles commands, evals, and prints. */
static ray_t* repl_on_data(ray_poll_t* poll, ray_selector_t* sel, void* data)
{
    (void)poll;
    ray_repl_t* repl = (ray_repl_t*)sel->data;
    ray_t* line = (ray_t*)data;

    const char* str = ray_str_ptr(line);
    size_t len = ray_str_len(line);

    if (repl_input_blank(str, len)) {
        ray_release(line);
        ray_term_begin(repl->term);
        return NULL;
    }

    /* Exit commands */
    if ((len == 2 && memcmp(str, "\\\\", 2) == 0) ||
        (len == 4 && memcmp(str, "exit", 4) == 0)) {
        ray_release(line);
        ray_poll_exit(poll, 0);
        return NULL;
    }

    /* REPL commands starting with ':' */
    if (str[0] == ':') {
        size_t clen = len - 1;
        const char* cmd = str + 1;
        if ((clen == 1 && cmd[0] == 'q') ||
            (clen == 4 && memcmp(cmd, "quit", 4) == 0)) {
            ray_release(line);
            ray_poll_exit(poll, 0);
            return NULL;
        }
        handle_command(repl, str, len);
        ray_release(line);
        ray_term_begin(repl->term);
        return NULL;
    }

    eval_and_print(repl->term, str, repl_use_color(repl), repl->timeit);
    ray_release(line);
    ray_term_begin(repl->term);
    return NULL;
}

static void run_interactive(ray_repl_t* repl) {
    ray_term_t* term = repl->term;
    print_banner(repl_use_color(repl));

    if (repl->poll) {
        /* Register stdin in poll */
        ray_poll_reg_t reg = {0};
        reg.fd       = STDIN_FD;
        reg.type     = RAY_SEL_STDIN;
        reg.read_fn  = repl_read;
        reg.data_fn  = repl_on_data;
        reg.data     = repl;

        repl->id = ray_poll_register(repl->poll, &reg);

        /* SIGINT wakes the loop through its pipe: no read() of stdin is
         * blocked in it to fail with EINTR. */
        int sfd = ray_term_sigint_fd();
        if (sfd >= 0) {
            ray_term_sigint_drain();
            ray_poll_reg_t sreg = {0};
            sreg.fd      = sfd;
            sreg.type    = RAY_SEL_STDIN;
            sreg.read_fn = repl_sigint;
            sreg.data    = repl;
            ray_poll_register(repl->poll, &sreg);
        }

        ray_term_begin(term);
        ray_poll_run(repl->poll);
    } else {
        /* Fallback: no poll, run blocking loop */
        ray_term_begin(term);
        for (;;) {
            int64_t sz = ray_term_getc(term);
            if (sz <= 0) {
                if (sz == -2) {
                    repl_clear_line(term);
                    continue;
                }
                break;
            }
            ray_t* line = ray_term_feed(term);
            if (line == RAY_TERM_EOF) break;
            if (!line) continue;

            const char* str = ray_str_ptr(line);
            size_t len = ray_str_len(line);

            if (repl_input_blank(str, len)) {
                ray_release(line);
                ray_term_begin(term);
                continue;
            }

            if ((len == 2 && memcmp(str, "\\\\", 2) == 0) ||
                (len == 4 && memcmp(str, "exit", 4) == 0)) {
                ray_release(line);
                break;
            }

            if (str[0] == ':') {
                size_t clen = len - 1;
                const char* cmd = str + 1;
                if ((clen == 1 && cmd[0] == 'q') ||
                    (clen == 4 && memcmp(cmd, "quit", 4) == 0)) {
                    ray_release(line);
                    break;
                }
                handle_command(repl, str, len);
                ray_release(line);
                ray_term_begin(term);
                continue;
            }

            eval_and_print(repl->term, str, repl_use_color(repl), repl->timeit);
            ray_release(line);
            ray_term_begin(term);
        }
    }
}

/* ===== Piped mode ===== */

/* Parse state for bracket_delta, preserved across chunk boundaries. */
typedef struct {
    int in_string;
    int in_comment;
    int in_escape;   /* a string's '\\' ended the last chunk */
    int in_char;     /* how far into a possible char literal: CH_* */
    char held;       /* the X of 'X or '\X, read on its own if no ' follows */
} bracket_state_t;

/* A quote may open a char literal, 'X' or '\X' or '\OOO' (parse_symbol),
 * whose X can be any byte -- '"', ';' and '(' included -- or else a symbol
 * ('AAPL, '), whose bytes after the quote are read as usual. */
enum { CH_NONE, CH_TICK, CH_ONE, CH_ESC, CH_ESC1, CH_OCT1, CH_OCT2, CH_OCT3 };

static void bracket_feed(bracket_state_t* st, char c, int32_t* depth) {
    if (st->in_comment) {
        if (c == '\n') st->in_comment = 0;
        return;
    }
    if (st->in_escape) { st->in_escape = 0; return; }
    if (st->in_string) {
        /* A backslash escapes the next byte, a newline included, as
         * parse_string reads it. */
        if (c == '\\') st->in_escape = 1;
        else if (c == '"') st->in_string = 0;
        return;
    }
    switch (st->in_char) {
    case CH_TICK:                     /* ' */
        if (c == '\0' || c == ' ' || c == '\t' || c == '\n' ||
            c == ')' || c == ']' || c == '}') {
            st->in_char = CH_NONE;    /* a bare ', then c as usual */
            break;
        }
        if (c == '\\') { st->in_char = CH_ESC; return; }
        st->in_char = CH_ONE;
        st->held = c;
        return;
    case CH_ESC:                      /* '\ */
        if (c >= '0' && c <= '7') { st->in_char = CH_OCT1; return; }
        if (c == '\0') { st->in_char = CH_NONE; break; }
        st->in_char = CH_ESC1;
        st->held = c;
        return;
    case CH_ONE:                      /* 'X */
    case CH_ESC1:                     /* '\X */
        st->in_char = CH_NONE;
        if (c == '\'') return;        /* the char literal is complete */
        bracket_feed(st, st->held, depth);
        bracket_feed(st, c, depth);
        return;
    case CH_OCT1:                     /* '\O, '\OO: up to three digits */
    case CH_OCT2:
        if (c >= '0' && c <= '7') { st->in_char++; return; }
        /* fall through */
    case CH_OCT3:
        st->in_char = CH_NONE;
        if (c == '\'') return;
        break;                        /* digits are plain; c as usual */
    default:
        break;
    }
    if (c == '"') { st->in_string = 1; return; }
    if (c == '\'') { st->in_char = CH_TICK; return; }
    if (c == ';') { st->in_comment = 1; return; }
    if (c == '(' || c == '[' || c == '{') (*depth)++;
    else if (c == ')' || c == ']' || c == '}') (*depth)--;
}

static int32_t bracket_delta_s(const char* s, size_t len,
                               bracket_state_t* st) {
    int32_t depth = 0;
    for (size_t i = 0; i < len; i++) bracket_feed(st, s[i], &depth);
    return depth;
}

/* What still has to close before `s` is a whole submission: unmatched
 * brackets, plus one for a string left open (#3119) -- a top-level string
 * may span lines, so a zero bracket depth alone does not end it. */
static int32_t count_unmatched(const char* s, size_t len) {
    bracket_state_t bs = {0};
    int32_t d = bracket_delta_s(s, len, &bs);
    d += bracket_delta_s("", 1, &bs);   /* the end decides a pending 'X */
    if (d < 0) d = 0;
    return bs.in_string ? d + 1 : d;
}

/* ── Piped stdin, read through the poll loop ──────────────────────────
 * fgets() on a pipe blocks outside the poll loop, so while a producer
 * held the pipe open nothing else ran: no timer fired, no IPC request
 * was served, until the writer closed (#493).  The piped REPL now reads
 * stdin through a small line reader: when it needs bytes and a poll
 * exists, stdin is a registered selector whose read_fn pumps the pipe
 * into the reader's buffer, and the reader waits in bounded poll passes
 * — which fire due timers and serve every other selector.  Without a
 * poll it reads directly, as before. */
typedef struct {
    ray_repl_t* repl;
    char        buf[PIPE_BUF_SIZE * 2];
    size_t      head, tail;
    bool        eof;
    int64_t     sel_id;          /* -1 once deregistered (EOF) or never registered */
} pipe_rd_t;

static ray_t* piped_pump(ray_poll_t* poll, ray_selector_t* sel) {
    pipe_rd_t* rd = (pipe_rd_t*)sel->data;
    if (rd->tail >= sizeof(rd->buf)) return NULL;   /* consumer drains first */
    ssize_t n = read(STDIN_FD, rd->buf + rd->tail, sizeof(rd->buf) - rd->tail);
    if (n > 0) { rd->tail += (size_t)n; return NULL; }
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return NULL;
    rd->eof = true;
    ray_poll_deregister(poll, sel->id);      /* close_fn clears sel_id */
    return NULL;
}

/* The poller deregisters a selector on hangup after serving its last
 * readable event, without another read_fn call — a pipe's data and its
 * hangup arrive in one event.  Mark the reader so it stops waiting on
 * the poll and drains whatever the pipe still holds with direct reads
 * (which never block once the writer is gone). */
static void piped_closed(ray_poll_t* poll, ray_selector_t* sel) {
    (void)poll;
    pipe_rd_t* rd = (pipe_rd_t*)sel->data;
    if (rd) rd->sel_id = -1;
}

/* Return the byte count (including embedded NULs), up to size-1
 * bytes including a trailing newline when one was seen, or zero at EOF
 * with nothing left.  A line longer than size-1 comes back in pieces,
 * exactly as fgets hands it out. */
static size_t piped_fgets(pipe_rd_t* rd, char* line, size_t size) {
    for (;;) {
        size_t avail = rd->tail - rd->head;
        size_t maxn  = size - 1 < avail ? size - 1 : avail;
        char* nl = maxn ? memchr(rd->buf + rd->head, '\n', maxn) : NULL;
        if (nl) {
            size_t n = (size_t)(nl - (rd->buf + rd->head)) + 1;
            memcpy(line, rd->buf + rd->head, n); line[n] = '\0';
            rd->head += n;
            return n;
        }
        if (avail >= size - 1) {
            memcpy(line, rd->buf + rd->head, size - 1); line[size - 1] = '\0';
            rd->head += size - 1;
            return size - 1;
        }
        if (rd->eof) {
            if (avail == 0) return 0;
            memcpy(line, rd->buf + rd->head, avail); line[avail] = '\0';
            rd->head = rd->tail;
            return avail;
        }
        if (rd->head > 0) {                      /* compact, then refill */
            memmove(rd->buf, rd->buf + rd->head, avail);
            rd->head = 0; rd->tail = avail;
        }
        ray_poll_t* poll = rd->repl ? rd->repl->poll : NULL;
        if (poll && rd->sel_id >= 0) {
            if (ray_poll_run_for(poll, 1000) < 0 || poll->code >= 0) {
                /* The loop was told to exit (an IPC hook, a callback):
                 * stop reading, let run_piped wind down. */
                rd->eof = true;
            }
        } else {
            ssize_t n = read(STDIN_FD, rd->buf + rd->tail, sizeof(rd->buf) - rd->tail);
            if (n > 0) rd->tail += (size_t)n;
            else if (n < 0 && errno == EINTR) continue;
            else rd->eof = true;
        }
    }
}

/* Drain a rejected line through LF or EOF. Keep only the command prefix
 * needed for the search usage diagnostic, even across chunks of padding. */
static bool piped_drain_command(pipe_rd_t* rd, char* line, size_t size, size_t len,
                                bool newline) {
    char name[8] = {0};
    size_t used = 0;
    const char* p = line + 1;
    for (;;) {
        if (used < sizeof(name) - 1) {
            if (!used) p += strspn(p, " \t");
            size_t n = strlen(p);
            if (n > sizeof(name) - 1 - used) n = sizeof(name) - 1 - used;
            memcpy(name + used, p, n);
            used += n;
        }
        if (newline || len < size - 1) break;
        len = piped_fgets(rd, line, size);
        if (!len) break;
        newline = line[len - 1] == '\n';
        if (newline) line[--len] = '\0';
        p = line;
    }
    return strncmp(name, "search", 6) == 0 && strchr(" \t\r", name[6]);
}

/* Recover at a physical line boundary, even when the closing line spans
 * several chunks: once brackets balance and no string is open (a top-level
 * string may span lines).  The raw bytes go through the scanner, newlines
 * included, so string escapes, char literals and comments keep their state
 * across chunks and lines. */
static void piped_discard_expr(pipe_rd_t* rd, const char* accum, size_t accum_len,
                               char* line, size_t size, size_t len, bool newline) {
    bracket_state_t bs = {0};
    int64_t depth = bracket_delta_s(accum, accum_len, &bs);
    if (accum_len) depth += bracket_delta_s("\n", 1, &bs);
    bool ignore_suffix = false;
    bool stripped = true;   /* the caller took the first chunk's newline off */
    for (;;) {
        /* Each NUL can continue an open submission, but cannot start one.
         * Check every separator, not just the first in each read. */
        for (size_t off = 0; !ignore_suffix && off < len;) {
            const char* nul = memchr(line + off, 0, len - off);
            size_t end = nul ? (size_t)(nul - line) : len;
            /* Resolve a pending character literal before checking depth. */
            depth += bracket_delta_s(line + off, end - off + (nul != NULL), &bs);
            if (!nul) break;
            if (depth <= 0 && !bs.in_string) ignore_suffix = true;
            off = end + 1;
        }
        if (newline) {
            if (stripped && !ignore_suffix) depth += bracket_delta_s("\n", 1, &bs);
            if (depth <= 0 && !bs.in_string) return;
        }
        stripped = false;
        len = piped_fgets(rd, line, size);
        if (!len) return;
        newline = line[len - 1] == '\n';
    }
}

static void run_piped(ray_repl_t* repl) {
    /* Leave room for CRLF after a maximum-sized line. */
    char line[PIPE_BUF_SIZE + 2];
    char accum[PIPE_BUF_SIZE] = {0};
    size_t accum_len = 0;

    pipe_rd_t rd = { .repl = repl, .head = 0, .tail = 0, .eof = false, .sel_id = -1 };
    /* A regular file never blocks a read, and kqueue never reports its
     * end: at EOF its read filter stays silent, so `rayforce < file`
     * waited forever on macOS.  Read such stdin directly. */
    bool watch = repl->poll != NULL;
#ifndef RAY_OS_WINDOWS
    struct stat st;
    if (watch && fstat(STDIN_FD, &st) == 0 && S_ISREG(st.st_mode)) watch = false;
#endif
    if (watch) {
        ray_poll_reg_t reg = {0};
        reg.fd      = STDIN_FD;
        reg.type    = RAY_SEL_STDIN;
        reg.read_fn  = piped_pump;
        reg.close_fn = piped_closed;
        reg.data     = &rd;
        rd.sel_id = ray_poll_register(repl->poll, &reg);
        /* A registration failure (an fd the poller cannot watch) falls
         * back to direct reads, exactly the old behaviour. */
    }

    size_t len;
    while ((len = piped_fgets(&rd, line, sizeof(line))) != 0) {
        bool command = !accum_len && line[0] == ':';
        bool newline = line[len - 1] == '\n';
        if (newline) line[--len] = '\0';
        if (command && newline && line[len - 1] == '\r') line[--len] = '\0';

        bool oversized = accum_len + len + (accum_len > 0) >= PIPE_BUF_SIZE;
        const char* nul = memchr(line, 0, len);
        if (oversized || nul) {
            if (command && piped_drain_command(&rd, line, sizeof(line), len, newline)) {
                ray_syscmd_search_usage();
                fflush(stdout);
            } else if (oversized)
                fprintf(stderr, "error: input too large (max %d bytes)\n", PIPE_BUF_SIZE - 1);
            else
                fprintf(stderr, "error: NUL in input\n");
            if (command) continue;

            piped_discard_expr(&rd, accum, accum_len, line, sizeof(line), len, newline);
            accum_len = 0;
            continue;
        }

        if (!accum_len) {
            if (!len) continue;
            if (strcmp(line, "\\\\") == 0 || strcmp(line, "exit") == 0) break;

            if (command) {
                size_t clen = len - 1;
                const char* cmd = line + 1;
                if ((clen == 1 && cmd[0] == 'q') ||
                    (clen == 4 && memcmp(cmd, "quit", 4) == 0))
                    break;
                handle_command(repl, line, len);
                continue;
            }
        }

        if (accum_len) accum[accum_len++] = '\n';
        memcpy(accum + accum_len, line, len);
        accum_len += len;
        accum[accum_len] = '\0';
        if (count_unmatched(accum, accum_len) == 0) {
            /* A submission of only whitespace and comments has nothing
             * to evaluate: skip it, as the interactive prompt does. */
            if (!repl_input_blank(accum, accum_len))
                eval_and_print(NULL, accum, false, repl->timeit);
            accum_len = 0;
        }
    }

    if (accum_len > 0 && !repl_input_blank(accum, accum_len)) {
        accum[accum_len] = '\0';
        eval_and_print(NULL, accum, false, repl->timeit);
    }

    if (repl->poll) {
        if (rd.sel_id >= 0) ray_poll_deregister(repl->poll, rd.sel_id);
        /* After stdin: a listener or connections keep the process serving
         * (as before, now counting live selectors rather than slots);
         * with none, stay only until pending timers are spent. */
        if (repl->poll->n_live > 0)
            ray_poll_run(repl->poll);
        else
            ray_poll_drain_timers(repl->poll);
    }
}

void ray_repl_run(ray_repl_t* repl) {
    /* Publish the active term so .repl.connect / .repl.disconnect can
     * adjust the prompt prefix without threading it through eval. */
    g_active_term = repl->term;
    if (repl->term) {
        run_interactive(repl);
    } else {
        run_piped(repl);
    }
    g_active_term = NULL;
}

/* The longest script that is run: the same for a regular file and for a stream. */
#define REPL_SCRIPT_MAX ((size_t)256 << 20)

/* Everything `f` yields from where it stands up to EOF, in a block of its own.
 * For a stream whose size is not known beforehand: a pipe, a FIFO, process
 * substitution, stdin, and the /proc files that report a size of 0.  The block
 * doubles from 64 KiB, the old one released as soon as its content is copied, and
 * is the script itself: there is no second buffer to copy out of.  NULL when
 * memory runs out; *too_big when the stream is longer than REPL_SCRIPT_MAX. */
static ray_t* repl_slurp(FILE* f, size_t* out_len, bool* too_big) {
    size_t cap = 64 * 1024, len = 0;
    ray_t* block = ray_alloc((int64_t)cap + 1);
    if (!block) return NULL;
    for (;;) {
        size_t n = fread((char*)ray_data(block) + len, 1, cap - len, f);
        len += n;
        if (len < cap) break;                         /* short read: EOF or an error */
        if (cap >= REPL_SCRIPT_MAX) {
            int c = fgetc(f);                         /* exactly the limit is still a script */
            if (c == EOF) break;
            *too_big = true;
            ray_release(block);
            return NULL;
        }
        size_t newcap = cap * 2 > REPL_SCRIPT_MAX ? REPL_SCRIPT_MAX : cap * 2;
        ray_t* bigger = ray_alloc((int64_t)newcap + 1);
        if (!bigger) { ray_release(block); return NULL; }
        memcpy(ray_data(bigger), ray_data(block), len);
        ray_release(block);
        block = bigger; cap = newcap;
    }
    *out_len = len;
    return block;
}

int ray_repl_run_file(const char* path) {
    /* "-" is stdin, named so in errors and traces */
    bool from_stdin = path[0] == '-' && path[1] == '\0';
    FILE* f = from_stdin ? stdin : fopen(path, "r");
    if (!f) {
        fputs("error: cannot open '", stderr);
        ray_esc_puts(stderr, path);
        fputs("'\n", stderr);
        return 1;
    }
    if (from_stdin) path = "<stdin>";

    /* A regular file is sized and read in one go.  Anything that cannot be sized
     * (a pipe, a FIFO, process substitution) or reports 0 (a /proc file) is read
     * to EOF instead of being refused.  Stdin is always read from where it stands,
     * as `cat -` reads it: input the parent already consumed is not run again,
     * whether stdin is a pipe or a seekable file. */
    long flen = -1;
    if (!from_stdin && fseek(f, 0, SEEK_END) == 0) {
        flen = ftell(f);
        if (fseek(f, 0, SEEK_SET) != 0) flen = -1;
    }

    ray_t* block = NULL;
    size_t nread = 0;
    bool too_big = false;
    if (flen > 0 && (size_t)flen <= REPL_SCRIPT_MAX) {
        block = ray_alloc((int64_t)flen + 1);
        if (block) nread = fread((char*)ray_data(block), 1, (size_t)flen, f);
    } else if (flen > 0) {
        too_big = true;
    } else {
        block = repl_slurp(f, &nread, &too_big);
    }
    if (!from_stdin) fclose(f);
    if (!block) {
        if (too_big) {
            fputs("error: script '", stderr);
            ray_esc_puts(stderr, path);
            fprintf(stderr, "' is larger than %zu MiB\n", (size_t)(REPL_SCRIPT_MAX >> 20));
        }
        else fprintf(stderr, "error: out of memory\n");
        return 1;
    }
    char* buf = (char*)ray_data(block);
    buf[nread] = '\0';

    if (nread == 0) { ray_release(block); return 0; }

    /* Skip files whose entire content is whitespace and `;` line
     * comments — `parse_source` raises a `parse` error for empty
     * input, which is the wrong UX when running `rayforce file.rfl`
     * on a comments-only file (a script header with no body should
     * be a successful no-op).  Cheap single-pass scan; mirrors the
     * lexer's whitespace/comment rule. */
    {
        const char* p = buf;
        const char* end = buf + nread;
        bool any_expr = false;
        while (p < end) {
            char c = *p;
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') { p++; continue; }
            if (c == ';') { while (p < end && *p != '\n') p++; continue; }
            any_expr = true;
            break;
        }
        if (!any_expr) { ray_release(block); return 0; }
    }

    /* File mode matches eval_and_print's structure so -t 1 / :t 1
     * produces the same span layout (parse / eval / materialize) as
     * REPL input, not one opaque "eval" tick.  Colors are keyed per
     * stream: stdout (result + profile tree) and stderr (errors)
     * may be redirected independently, e.g. `rayforce -t 1 f.rfl 2>log`. */
    bool color_out = isatty(fileno(stdout));
    bool color_err = isatty(fileno(stderr));
    bool profiling = g_ray_profile.active;

    if (profiling) {
        ray_profile_snapshot();
        ray_profile_reset();
        ray_profile_span_start("top-level");
    }

    ray_t* nfo = ray_nfo_create(path, strlen(path), buf, nread);
    ray_clear_error_trace();
    ray_raise_clear();

    ray_t* parsed = ray_parse_with_nfo(buf, nfo);
    if (profiling) ray_profile_tick("parse");

    ray_t* result;
    if (RAY_IS_ERR(parsed)) {
        result = parsed;
    } else {
        ray_t* prev_nfo = ray_eval_get_nfo();
        ray_eval_set_nfo(nfo);
        ray_eval_statement_forms(parsed);   /* a boundary between its forms */
        result = ray_eval(parsed);
        ray_eval_statement_forms(NULL);
        ray_eval_set_nfo(prev_nfo);
        if (profiling) ray_profile_tick("eval");
        ray_release(parsed);
    }
    ray_release(nfo);
    ray_eval_request_end();   /* the text's closure templates, unless kept */
    ray_release(block);

    ray_progress_end();

    if (ray_is_lazy(result)) {
        result = ray_lazy_materialize(result);
        if (profiling) ray_profile_tick("materialize");
    }

    if (profiling) ray_profile_span_end("top-level");

    int rc;
    if (RAY_IS_ERR(result)) {
        repl_print_result(stderr, result, color_err);
        rc = 1;
    } else {
        if (result) {
            repl_print_result(stdout, result, color_out);
            ray_release(result);
        }
        rc = 0;
    }

    /* profile tree goes to stdout via profile_print; honour stdout's tty. */
    if (profiling) profile_print(color_out);
    /* A whole file is one unit of work, and unlike the REPL there is no
     * decay check after it — so stamp at the END, not the start.  A script
     * that exits has nothing to give back; a script that starts a server
     * and hands over to the poll loop leaves its load-time temporaries
     * resident, and this is what lets the loop notice them.  Stamping at
     * the start would instead arm a check that the script's own (.sys.gc)
     * calls would service mid-run, which is the one thing the threshold
     * exists to avoid. */
    ray_heap_note_activity();
    ray_heap_gc();
    ray_enccol_cache_trim();
    /* The script's own temporaries — a load, say, before it hands over to a
     * server's poll loop — go back here under memory pressure, as after a
     * REPL statement. */
    ray_heap_relieve();
    return rc;
}
