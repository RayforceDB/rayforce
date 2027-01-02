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
#include "core/poll.h"
#include "core/ipc.h"
#include "core/pool.h"
#include "core/profile.h"
#include "core/qlog.h"
#include "core/crash.h"
#include "core/platform.h"   /* ray_vm_advise_program: the code read ahead at start */
#include "core/termesc.h"   /* argv, paths and hosts printed escaped (#1935) */
#include "app/repl.h"
#include "core/runtime.h"
#include "store/journal.h"
#include "ops/internal.h"
#include "ops/idxop.h"
#include "mem/heap.h"
#include <rayforce.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <unistd.h>

/* Parse a byte size with an optional K/M/G/T suffix (base-1024).  Returns
 * the byte count, or -1 on a malformed value.  Used by the -m/--mem RAM
 * budget flag: allocations that would push the anonymous (RAM-resident)
 * footprint past this bound spill to a disk-backed mapping instead of
 * OOM-ing (see ray_heap_set_anon_watermark). */
static int64_t parse_size_arg(const char* s) {
    if (!s || !*s) return -1;
    char* end = NULL;
    errno = 0;
    double v = strtod(s, &end);
    if (errno != 0 || end == s || v < 0) return -1;
    int64_t mult = 1;
    if (*end) {
        switch (*end) {
            case 'k': case 'K': mult = 1LL << 10; break;
            case 'm': case 'M': mult = 1LL << 20; break;
            case 'g': case 'G': mult = 1LL << 30; break;
            case 't': case 'T': mult = 1LL << 40; break;
            default: return -1;
        }
        if (end[1] != '\0') return -1;   /* trailing junk after the suffix */
    }
    return (int64_t)(v * (double)mult);
}

/* --------------------------------------------------------------------------
 * Flag-value guard (#600)
 *
 * Every value-taking flag used to be gated on `i + 1 < argc` and then
 * consume argv[++i] blindly, so one flag silently ate the next: `-Q -p
 * 5099` started a server with NO listener, no error and no warning —
 * the worst shape for a service, because the unit looks healthy while
 * every client gets connection refused.  A trailing flag fell through to
 * the positional-file arm and reported `cannot open '-Q'`.
 *
 * A value is refused when it is missing, or when it is EXACTLY one of
 * this program's flag tokens.  A value that merely STARTS with '-' (a
 * password, a negative number) stays legal — refusing those would break
 * working command lines for no gain.
 *
 * Keep this list in step with the flags handled in main's parse loop,
 * ray_build_sys_args in src/ops/system.c, and --help.  The .sys.args
 * builder walks argv again and must skip every flag's value too.
 * -------------------------------------------------------------------------- */
static const char* const k_known_flags[] = {
    "-i", "--interactive", "-p", "--port", "-c", "--cores",
    "-t", "--timeit", "-Q", "--querylog", "-f", "--file",
    "-u", "-U", "-l", "-L", "--log-posts", "-m", "--mem", "--query-mem", "--query-time", "-h", "--help",
    "--version",
    "--",   /* the app-args terminator is not a value either */
    NULL
};

static bool arg_is_known_flag(const char* tok) {
    for (int k = 0; k_known_flags[k]; k++)
        if (strcmp(tok, k_known_flags[k]) == 0) return true;
    return false;
}

/* The value for a value-taking flag, or NULL with the diagnostic already
 * printed.  Advances *i past the value it returns. */
static const char* flag_value(int argc, char** argv, int* i, const char* name) {
    if (*i + 1 >= argc) {
        ray_esc_fprintf(stderr, "error: %s expects a value\n", name);
        return NULL;
    }
    const char* v = argv[*i + 1];
    if (arg_is_known_flag(v)) {
        ray_esc_fprintf(stderr, "error: %s expects a value, got flag '%s'\n", name, v);
        return NULL;
    }
    ++*i;
    return v;
}

/* Whether the command line starts a server: -p / --port among the flags
 * (before a "--", past which tokens are the application's).  Read ahead
 * of the parse, which needs the runtime. */
static bool argv_serves(int argc, char** argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) break;
        if (strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--port") == 0) return true;
    }
    return false;
}

int main(int argc, char** argv) {
    /* A server's code asked into the page cache in one pass before
     * anything runs: its startup and first queries then find it there
     * instead of faulting it in page by page, one device read at a time.
     * The requests do not wait for the reads.  Not for a one-shot run (a
     * script, --version), which would read the whole program for the few
     * pages it runs. */
    if (argv_serves(argc, argv)) ray_vm_advise_program();
    /* Install the fatal-signal handler first: a crash during startup
     * should still produce a symbolized backtrace.  Handles the fault
     * signals only; term.c owns the graceful-shutdown set. */
    ray_crash_install();
    ray_expr_stats_init();
    ray_idx_stats_init();
    /* The heap locks what it maps under the watermark against swap-out
     * (heap_lock in mem/heap.c), within RLIMIT_MEMLOCK: the binary lets it
     * have the hard limit, not only the soft one.  Here and not in the
     * runtime: an embedding's process limits are its host's to set. */
    ray_os_raise_memlock();
    ray_runtime_t* rt = ray_runtime_create(argc, argv);
    if (!rt) { fprintf(stderr, "failed to create runtime\n"); return 1; }

    int rc = 0;
    int interactive = 0;
    const char* file = NULL;
    uint16_t port = 0;
    bool serve = false;        /* -p given: port 0 takes a free port from the kernel */
    char bind_host[64] = "";   /* -p HOST:PORT bind address; empty = all interfaces */
    int n_cores = -1;      /* total execution cores; -1 = leave pool lazy */
    int timeit_init = 0;   /* -t N: enable profiler at startup */
    int qlog_init = 0;     /* -Q N: enable query-statistics logging at startup */
    const char* auth_pw = NULL;
    bool auth_restricted = false;
    const char* log_base = NULL;
    ray_journal_mode_t log_mode = RAY_JOURNAL_OFF;
    int log_posts = -1;    /* --log-posts N: journal async requests too; -1 unset */

    /* Parse args. Supported flags:
     *   -f FILE          run script file
     *   -p PORT|HOST:PORT|[V6]:PORT  IPC listen port (0: a free one),
     *                    optionally bound to HOST
     *   -c N             total execution cores, main included (0 = auto)
     *   -t N             enable timeit at startup (N != 0 turns on)
     *   -Q N             enable query-statistics logging (N != 0 turns on)
     *   -i               interactive
     * Plus rayforce-specific:
     *   -u PW / -U PW    auth password (plain / restricted)
     *   -l BASE / -L BASE  journal (append / fsync per write)
     *   --log-posts N    journal async requests too (N != 0 turns on)
     *   -h               help
     *   --version        print the build version (as in .sys.build), exit
     */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-i") == 0 || strcmp(argv[i], "--interactive") == 0)
            interactive = 1;
        else if (strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--port") == 0) {
            /* PORT binds all interfaces; HOST:PORT confines the listener
             * to one address, [V6]:PORT to an IPv6 one.  Strict digits-only
             * port — a silently truncated "65536x" listener is worse than
             * exiting.  Port 0 takes a free port from the kernel. */
            const char* parg = flag_value(argc, argv, &i, argv[i]);
            if (!parg) { ray_runtime_destroy(rt); return 2; }
            const char* pstr = parg;
            bind_host[0] = '\0';
            if (strchr(parg, ':')) {
                const char* h;
                size_t hlen, rest;
                if (!ray_sock_split_host(parg, strlen(parg), &h, &hlen, &rest) ||
                    hlen == 0 || hlen >= sizeof(bind_host)) {
                    ray_esc_fprintf(stderr, "bad -p bind address: %s\n", parg);
                    ray_runtime_destroy(rt);
                    return 2;
                }
                memcpy(bind_host, h, hlen);
                bind_host[hlen] = '\0';
                pstr = parg + rest;
            }
            char* endp;
            errno = 0;
            long pv = strtol(pstr, &endp, 10);
            if (endp == pstr || *endp != '\0' || errno == ERANGE || pv < 0 || pv > 65535) {
                ray_esc_fprintf(stderr, "bad -p port (must be 0..65535): %s\n", parg);
                ray_runtime_destroy(rt);
                return 2;
            }
            port = (uint16_t)pv;
            serve = true;
        }
        else if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--cores") == 0) {
            const char* flag = argv[i];
            const char* cv = flag_value(argc, argv, &i, flag);
            if (!cv) { ray_runtime_destroy(rt); return 2; }
            int64_t parsed;
            if (!parse_sys_int_arg(cv, true, true, &parsed)) {
                ray_esc_fprintf(stderr, "error: %s expects a worker count in 0..%u, got '%s'\n",
                        flag, (unsigned)(RAY_HEAP_ID_BITS - 1), cv);
                ray_runtime_destroy(rt);
                return 2;
            }
            n_cores = (int)parsed;
        }
        else if (strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--timeit") == 0) {
            const char* flag = argv[i];
            const char* v = flag_value(argc, argv, &i, flag);
            if (!v) { ray_runtime_destroy(rt); return 2; }
            int64_t parsed;
            if (!parse_sys_int_arg(v, false, false, &parsed)) {
                ray_esc_fprintf(stderr, "error: %s expects an integer, got '%s'\n", flag, v);
                ray_runtime_destroy(rt);
                return 2;
            }
            timeit_init = (parsed != 0);
        }
        else if (strcmp(argv[i], "-Q") == 0 || strcmp(argv[i], "--querylog") == 0) {
            const char* flag = argv[i];
            const char* v = flag_value(argc, argv, &i, flag);
            if (!v) { ray_runtime_destroy(rt); return 2; }
            int64_t parsed;
            if (!parse_sys_int_arg(v, false, false, &parsed)) {
                ray_esc_fprintf(stderr, "error: %s expects an integer, got '%s'\n", flag, v);
                ray_runtime_destroy(rt);
                return 2;
            }
            qlog_init = (parsed != 0);
        }
        else if (strcmp(argv[i], "-f") == 0 || strcmp(argv[i], "--file") == 0) {
            file = flag_value(argc, argv, &i, argv[i]);
            if (!file) { ray_runtime_destroy(rt); return 2; }
        }
        else if (strcmp(argv[i], "-u") == 0 || strcmp(argv[i], "-U") == 0) {
            auth_restricted = (argv[i][1] == 'U');
            const char* flag = argv[i];
            auth_pw = flag_value(argc, argv, &i, flag);
            if (!auth_pw) { ray_runtime_destroy(rt); return 2; }
            /* No client can send a longer one, and the server never
             * matches a prefix of it (#1947): refuse it here. */
            if (strlen(auth_pw) > RAY_POLL_PASSWORD_MAX) {
                ray_esc_fprintf(stderr, "error: %s password is %zu bytes, at most %d\n",
                                flag, strlen(auth_pw), RAY_POLL_PASSWORD_MAX);
                ray_runtime_destroy(rt);
                return 2;
            }
        }
        else if (strcmp(argv[i], "-l") == 0 || strcmp(argv[i], "-L") == 0) {
            log_mode = (argv[i][1] == 'L') ? RAY_JOURNAL_SYNC : RAY_JOURNAL_ASYNC;
            log_base = flag_value(argc, argv, &i, argv[i]);
            if (!log_base) { ray_runtime_destroy(rt); return 2; }
        }
        else if (strcmp(argv[i], "--log-posts") == 0) {
            const char* flag = argv[i];
            const char* v = flag_value(argc, argv, &i, flag);
            if (!v) { ray_runtime_destroy(rt); return 2; }
            int64_t parsed;
            if (!parse_sys_int_arg(v, false, false, &parsed)) {
                ray_esc_fprintf(stderr, "error: %s expects an integer, got '%s'\n", flag, v);
                ray_runtime_destroy(rt);
                return 2;
            }
            log_posts = (parsed != 0);
        }
        else if (strcmp(argv[i], "-m") == 0 || strcmp(argv[i], "--mem") == 0) {
            const char* mv = flag_value(argc, argv, &i, argv[i]);
            if (!mv) { ray_runtime_destroy(rt); return 2; }
            int64_t wm = parse_size_arg(mv);
            if (wm <= 0) {
                fprintf(stderr, "error: -m/--mem expects a size like 4G, 512M, or a byte count\n");
                ray_runtime_destroy(rt);
                return 1;
            }
            ray_heap_set_anon_watermark(wm);
        }
        else if (strcmp(argv[i], "--query-mem") == 0) {
            const char* mv = flag_value(argc, argv, &i, argv[i]);
            if (!mv) { ray_runtime_destroy(rt); return 2; }
            int64_t qm = parse_size_arg(mv);
            if (qm <= 0) {
                fprintf(stderr, "error: --query-mem expects a size like 4G, 512M, or a byte count\n");
                ray_runtime_destroy(rt);
                return 1;
            }
            ray_query_mem_set_limit(qm);
        }
        else if (strcmp(argv[i], "--query-time") == 0) {
            const char* mv = flag_value(argc, argv, &i, argv[i]);
            if (!mv) { ray_runtime_destroy(rt); return 2; }
            char* end = NULL;
            errno = 0;
            long long ms = strtoll(mv, &end, 10);
            if (errno || end == mv || *end || ms <= 0) {
                fprintf(stderr, "error: --query-time expects a count of milliseconds above 0\n");
                ray_runtime_destroy(rt);
                return 1;
            }
            ray_query_time_set_limit((int64_t)ms);
        }
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            fprintf(stdout,
                "usage: %s [-f file] [-p port] [-c cores] [-t 0|1] [-Q 0|1] [-i]"
                " [-u PW | -U PW] [-l BASE | -L BASE] [--log-posts N] [-m SIZE] [--query-mem SIZE]"
                " [--query-time MS]"
                " [file.rfl] [-- app args]\n"
                "  -f, --file FILE     run script file (or pass as a positional arg);\n"
                "                      FILE may be a pipe or FIFO, and - is stdin.\n"
                "                      The whole script is one program: only its\n"
                "                      last value is printed; an error exits 1\n"
                "  -p, --port PORT     listen for IPC clients on PORT (all interfaces);\n"
                "                      0 takes a free port, named on stderr:\n"
                "                      \"listening on *:PORT\"\n"
                "      --port HOST:PORT  bind the listener to HOST only (e.g. 127.0.0.1:7701,\n"
                "                      [::1]:7701)\n"
                "  -c, --cores N       pool threads, main thread included (1..1023);\n"
                "                      0 or no -c: one per CPU this process may use\n"
                "                      (affinity mask and cgroup CPU quota; SMT\n"
                "                      threads count), unless RAYFORCE_CORES is set;\n"
                "                      shown as workers in (.sys.info)\n"
                "  -t, --timeit N      enable profiler at startup (N != 0)\n"
                "  -Q, --querylog N    enable query logging at startup (N != 0);\n"
                "                      read the ring with (.sys.querylog)\n"
                "  -i, --interactive   start the REPL even after running a file, and\n"
                "                      with -p never enter server-only mode\n"
                "  -u PW               set plain auth password\n"
                "  -U PW               set restricted auth password\n"
                "  -l BASE             enable journal logging (BASE.log + BASE.qdb)\n"
                "  -L BASE             enable journal logging with fsync per write\n"
                "      --log-posts N   journal async requests (.ipc.post) too (N != 0);\n"
                "                      off by default, see (.log.posts)\n"
                "  -m, --mem SIZE      RAM budget (e.g. 4G, 512M); allocations past it\n"
                "                      spill to disk instead of OOM (default: RAM or the\n"
                "                      cgroup limit, less a quarter: 3G to half of it)\n"
                "      --query-mem SIZE  most heap one request (a REPL line, an IPC\n"
                "                      message) may hold above what it started with;\n"
                "                      past it the request ends with a limit error.\n"
                "                      The startup script and journaled requests are\n"
                "                      not limited (default: none)\n"
                "      --query-time MS  longest one request (a REPL line, an IPC message)\n"
                "                      may evaluate, in milliseconds; past it the request\n"
                "                      ends with a limit error.  The startup script and\n"
                "                      journaled requests are not limited (default: none)\n"
                "  -h, --help          show this message\n"
                "      --version       print the build version, as (.sys.build)\n"
                "                      reports it, and exit\n"
                "  --                  pass following args to the app; read\n"
                "                      them in Rayfall via (.sys.args)\n"
                "\nFor a remote REPL, start rayforce locally and call\n"
                "(.repl.connect \"host:port\") inside the REPL.\n"
                "\nInput modes:\n"
                "  A script (FILE, -f FILE, -f -) runs first, as one program:\n"
                "  only its last value is printed.  Without -i or -p rayforce\n"
                "  then exits (1 if the script failed) and reads no more of\n"
                "  stdin:\n"
                "    printf '(+ 1 2)\\n(+ 3 4)\\n' | rayforce -f -   prints 7\n"
                "  With -i, or with -p and a script that succeeded, the REPL\n"
                "  follows the script; with no script it starts at once.\n"
                "  The REPL's exit status is 0, or 1 after a failed script\n"
                "  (-i).  Which REPL depends on stdin alone:\n"
                "  stdin a terminal: the interactive line editor.  EOF\n"
                "  (Ctrl-D) exits, even with -p: the listener closes.\n"
                "  stdin not a terminal: a line REPL.  Each time the brackets\n"
                "  balance at the end of a line, the lines read so far are\n"
                "  evaluated and one result, the last value, is printed\n"
                "  ((+ 1 2) (+ 3 4) on one line prints 7).  State is kept;\n"
                "  colon commands (:h NAME, :q, ...) work; errors are printed\n"
                "  to stdout and do not change the exit status.  At EOF it\n"
                "  exits, unless a listener or connection is open (with -p it\n"
                "  keeps serving until stopped) or timers are pending (it\n"
                "  waits for them).  Example:\n"
                "    printf '(set x 5)\\nx\\n:h sum\\n' | rayforce\n"
                "\nRunning as a service:\n"
                "  Server-only mode (the IPC poll loop, no REPL; stdin is not\n"
                "  read) needs all of: -p, no script, no -i, and stdin and\n"
                "  stdout both not a terminal.  It prints \"no terminal —\n"
                "  running in server-only mode\" on stderr.  Only this check\n"
                "  looks at stdout; otherwise the input modes above apply, so\n"
                "  with -p and a terminal stdout, or -i, piped stdin is\n"
                "  evaluated.  Server-only mode fits systemd Type=simple,\n"
                "  Docker without -it, nohup &.  Redirect stdout\n"
                "  and stderr to a file/journal — anything (println ...)\n"
                "  prints from the server side goes there:\n"
                "    nohup rayforce -p 5000 > rayforce.log 2>&1 &\n"
                "    systemd:  StandardOutput=journal StandardError=journal\n"
                "  With -p and a script, a script that fails to parse or\n"
                "  evaluate is fatal: the listener closes and the process\n"
                "  exits non-zero (with -i the REPL stays up instead).\n",
                argv[0]);
            ray_runtime_destroy(rt);
            return 0;
        }
        else if (strcmp(argv[i], "--version") == 0) {
            /* The version alone, for scripts and bug reports: nothing is
             * evaluated, listened on or read from stdin.  Long form only;
             * -v and -V stay unknown options. */
            fprintf(stdout, "%s\n", ray_build_version());
            ray_runtime_destroy(rt);
            return 0;
        }
        else if (strcmp(argv[i], "--") == 0)
            break;   /* stop flag parsing; remaining tokens are app args */
        else if (argv[i][0] == '-' && argv[i][1] != '\0') {
            /* Not a known flag.  This used to fall into the positional arm
             * below, so a typo'd option was silently swallowed as the script
             * name and then overwritten by the real one — the flag simply
             * did nothing (#600).  A lone "-" stays a positional. */
            ray_esc_fprintf(stderr, "error: unknown option '%s'\n", argv[i]);
            ray_runtime_destroy(rt);
            return 2;
        }
        else
            file = argv[i];
    }

    /* Expose the full command line to Rayfall via (.sys.args). */
    ray_t* sys_args = ray_build_sys_args(argc, argv);
    if (!sys_args || RAY_IS_ERR(sys_args)) {
        fprintf(stderr, "error: invalid command-line arguments\n");
        if (sys_args && RAY_IS_ERR(sys_args)) ray_error_free(sys_args);
        ray_runtime_destroy(rt);
        return 2;
    }
    ray_runtime_set_sys_args(sys_args);

    /* Initialise the worker pool before anything else that might use it
     * (file load, REPL eval, builtins).  If -c wasn't given, leave the
     * pool to its lazy default on first use. */
    if (n_cores >= 0) {
        /* the CPUs this process may run on, or its CPU quota when smaller */
        uint32_t ncpu = ray_pool_default_total();
        if ((uint32_t)n_cores > ncpu)
            fprintf(stderr, "warning: -c %d gives %d threads, more than the %u CPU%s this process "
                            "may use, and they take turns; use -c %u, or drop -c to size the pool "
                            "to the CPUs\n",
                    n_cores, n_cores, ncpu, ncpu == 1 ? "" : "s", ncpu);
        ray_err_t err = ray_pool_init_total((uint32_t)n_cores);
        if (err != RAY_OK) {
            fprintf(stderr, "error: ray_pool_init_total(%d) failed (%d)\n",
                    n_cores, (int)err);
            ray_runtime_destroy(rt);
            return 2;
        }
    }

    /* -t at startup flips the global profiler flag. The REPL reads
     * g_ray_profile.active into repl->timeit on create. */
    if (timeit_init)
        g_ray_profile.active = true;

    /* -Q at startup arms the ambient query-statistics ring (.sys.querylog). */
    if (qlog_init)
        ray_qlog_set_enabled(true);

    ray_poll_t* poll = ray_poll_create();
    /* Publish the main poll into the runtime so runtime-level builtins
     * (`.sys.cmd "listen N"`, `.sys.listen N`) can attach listeners to
     * the same event loop the REPL/server is driving. */
    if (poll) ray_runtime_set_poll(poll);

    if (poll && auth_pw)
        ray_poll_auth_set(poll, auth_pw, auth_restricted);

    /* Open journal BEFORE the IPC listener accepts any connection.
     * Replay must complete with a stable global env, and any badtail
     * is fatal — exit non-zero so a supervisor can flag the failure
     * rather than silently coming up with a partially-applied state. */
    if (log_base) {
        ray_err_t le = ray_journal_open(log_base, log_mode);
        if (le != RAY_OK) {
            ray_esc_fprintf(stderr, "log: open failed for base=%s (rc=%d)\n",
                    log_base, (int)le);
            if (poll) ray_poll_destroy(poll);
            ray_runtime_destroy(rt);
            return 2;
        }
    }

    /* --log-posts: the journal records async requests too (#1608).  Set
     * after the replay above, so the flag is what the server runs with,
     * whatever a replayed entry did.  (.log.posts is a no-op during replay
     * as well, so without the flag the default, off, stands.) */
    if (log_posts >= 0)
        ray_journal_set_posts(log_posts != 0);

    /* Start IPC server if port specified.  The line naming the address is
     * printed once the socket listens, before the startup script and the
     * poll loop: for -p 0 it is where a supervisor learns the port. */
    char listen_addr[96] = "";
    if (serve) {
        const char* bh = bind_host[0] ? bind_host : NULL;
        bool v6 = bh && strchr(bh, ':');
        int64_t lid = poll ? ray_ipc_listen_at(poll, bh, port) : -1;
        if (lid >= 0) {
            snprintf(listen_addr, sizeof listen_addr, v6 ? "[%s]:%d" : "%s:%d",
                     bh ? bh : "*", ray_poll_listener_port(poll, lid));
            ray_esc_fprintf(stderr, "listening on %s\n", listen_addr);
            fflush(stderr);
        } else {
            /* The process was asked to serve.  Carrying on would run the
             * script and exit 0 (or sit on its timers) with no listener,
             * and a supervisor would learn of it from the first client's
             * ECONNREFUSED.  Fail like every other server does. */
            ray_esc_fprintf(stderr, v6 ? "failed to listen on [%s]:%u: %s\n"
                                       : "failed to listen on %s:%u: %s\n",
                    bh ? bh : "*", port, strerror(errno));
            rc = 1;
            goto done;
        }
    }

    /* Load script if specified */
    if (file) {
        rc = ray_repl_run_file(file);
        /* The listener is already up (so the script may use it), which
         * means a failed startup script would otherwise leave a port
         * that accepts connections in front of an empty workspace: a
         * supervisor's port check passes and Restart=on-failure never
         * fires.  Non-interactively, a script that fails to parse or
         * evaluate is fatal; the listener goes down with the process.
         * With -i the REPL stays up for the user to look around. */
        if (rc != 0 && !interactive && serve) {
            ray_esc_fprintf(stderr, "startup script %s failed; closing listener on %s and exiting\n",
                    file, listen_addr);
            goto done;
        }
        if (!interactive && !serve) {
            /* A script that armed timers means to run them: stay until
             * they are spent (a one-shot fires once, a periodic one until
             * the script ends the process).  Nothing else keeps a script
             * alive — a client handle it left open is not a reason. */
            if (poll) ray_poll_drain_timers(poll);
            goto done;
        }
    }

    /* REPL or pure server mode.
     *
     * Auto-detect server-only when launched as a daemon-style service:
     * `-p` set, no script, no `-i`, and neither stdin nor stdout is a
     * terminal.  In that case we skip ray_repl_create entirely and just
     * drive the poll loop — which is the right shape for `nohup ... &`,
     * systemd `Type=simple`, Docker without `-it`, etc.
     *
     * Without this guard the local REPL would enter run_piped() and
     * block on fgets, starving the same poll loop the IPC listener is
     * registered on — so connections get accepted by the kernel but
     * never user-space handled.  Auto-detect fixes the deploy hole;
     * `-i` overrides for the rare case of "I want REPL even with stdin
     * piped". */
    bool stdin_tty  = isatty(STDIN_FILENO);
    bool stdout_tty = isatty(STDOUT_FILENO);
    bool server_only = poll && serve && !file && !interactive
                       && !stdin_tty && !stdout_tty;

    if (server_only) {
        /* In service deployments stdout/stderr are typically pointed
         * at a journal pipe or log file by the supervisor (systemd,
         * docker, nohup).  Anything (println …) prints from the
         * server side ends up there — see --help "Running as a
         * service" for guidance.  We deliberately don't auto-create
         * a log file: that would conflict with whatever the admin
         * already configured. */
        /* Suppress SIGPIPE so a write to a stdout/stderr pipe whose
         * peer has gone away (journald restart, log rotator, etc.)
         * doesn't kill the daemon.  Writes still fail with EPIPE,
         * libc sets ferror(stdout), and the bytes are simply lost —
         * which is the right behaviour for a service whose log sink
         * is recoverable.  Only set in server-only mode; an
         * interactive REPL with a broken pipe is genuinely fatal. */
#ifndef RAY_OS_WINDOWS
        signal(SIGPIPE, SIG_IGN);
#endif
        fprintf(stderr, "no terminal — running in server-only mode\n");
        ray_poll_run(poll);
    } else {
        ray_repl_t* repl = ray_repl_create(poll);
        if (repl) {
            ray_repl_run(repl);
            ray_repl_destroy(repl);
        } else if (poll && serve) {
            /* REPL create failed (OOM etc.) — fall back to pure poll. */
            ray_poll_run(poll);
        }
    }

done:
    /* Flush + close the journal before the rest of the runtime tears
     * down — fclose triggers a final fflush, which is what `-l` mode
     * relies on for "best-effort" durability at clean shutdown. */
    ray_journal_close();
    if (poll) ray_poll_destroy(poll);
    ray_runtime_destroy(rt);
    return rc;
}
