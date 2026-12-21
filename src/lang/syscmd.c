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

#include "core/termesc.h"   /* names printed escaped (#1935) */
#include "lang/syscmd.h"
/* We don't need the VM internals here — only the runtime accessors
 * and the lang-side builtins.  The runtime exposes its main poll via
 * opaque-pointer accessors declared inline below.  (Historically this
 * also dodged a dual ray_vm_t typedef; that's unified in
 * core/runtime.h now, the externs just keep the TU lean.) */
#include "core/poll.h"
#include "core/ipc.h"
#include "core/profile.h"
#include "core/platform.h"   /* RAY_OS_WINDOWS */
#include "lang/env.h"
#include "lang/inspect.h"
#include "mem/sys.h"
#include "table/sym.h"

/* Forward decls of the bare runtime accessors — defined in
 * core/runtime.c; one extern keeps this TU decoupled from runtime.h. */
void* ray_runtime_get_poll(void);

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(RAY_OS_WINDOWS)
#include <sys/wait.h>   /* WIFEXITED/WEXITSTATUS: shell exit codes */
#endif

/* Turn a wait(2)-style status into the exit code a shell would report.
 * system() and pclose() hand back an encoded status, not a code: "exit 3"
 * arrives as 768 (3 << 8).  Signals follow the shell's 128+N convention, so
 * a command killed by SIGTERM reads as 143 rather than as a bare 15 that
 * could be confused with a real exit status.  .sys.exec and the shell
 * fallback of .sys.cmd both answer through it (#1740). */
int64_t ray_shell_exit_code(int status) {
#if defined(RAY_OS_WINDOWS)
    /* The CRT's system()/_pclose() already return the child's exit code. */
    return (int64_t)status;
#else
    if (WIFEXITED(status))   return (int64_t)WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return (int64_t)(128 + WTERMSIG(status));
    return (int64_t)status;
#endif
}

/* Public header reaches us through syscmd.h.  These few helpers were
 * previously sourced from lang/internal.h; pulling them in directly
 * keeps this TU clear of the runtime/eval VM clash. */
static inline int ray_is_atom_local(ray_t* x) { return x && !RAY_IS_ERR(x) && x->type < 0; }

/* ══════════════════════════════════════════
 * Argument parsing helpers — handlers receive a Rayfall ray_t* but
 * the .sys.cmd / REPL paths arrive with a raw char slice.  These
 * helpers coerce both into the typed value the handler wants,
 * keeping the per-handler code free of input-shape branching.
 * ══════════════════════════════════════════ */

static int arg_is_null(const ray_t* arg) {
    /* Not an eval/builtin value position: arg is a freshly-built syscmd
     * argument that can be a bare C NULL on deep-OOM (ray_str alloc fail) —
     * keep the !arg guard rather than RAY_ASSERT_VALUE. */
    return !arg || RAY_IS_NULL(arg);
}

/* Parse signed decimal int64 out of a ray_t (atom or string).  Returns
 * 0 + sets *err=1 if the arg can't be coerced. */
static int64_t arg_as_i64(ray_t* arg, int* err) {
    *err = 0;
    if (arg_is_null(arg)) { *err = 1; return 0; }
    if (arg->type == -RAY_I64) return arg->i64;
    if (arg->type == -RAY_I32) return (int64_t)arg->i32;
    if (arg->type == -RAY_I16) return (int64_t)arg->i16;
    if (arg->type == -RAY_U8)  return (int64_t)arg->u8;
    if (arg->type == -RAY_BOOL) return (int64_t)arg->b8;
    if (arg->type == -RAY_STR) {
        const char* p = ray_str_ptr(arg);
        size_t len = ray_str_len(arg);
        size_t i = 0;
        while (i < len && (p[i] == ' ' || p[i] == '\t')) i++;
        int sign = 1;
        if (i < len && (p[i] == '+' || p[i] == '-')) { if (p[i] == '-') sign = -1; i++; }
        if (i >= len || p[i] < '0' || p[i] > '9') { *err = 1; return 0; }
        uint64_t v = 0;
        uint64_t limit = sign < 0 ? (uint64_t)INT64_MAX + 1u : (uint64_t)INT64_MAX;
        while (i < len && p[i] >= '0' && p[i] <= '9') {
            uint64_t digit = (uint64_t)(p[i] - '0');
            if (v > (limit - digit) / 10u) { *err = 1; return 0; }
            v = v * 10u + digit;
            i++;
        }
        if (i != len) { *err = 1; return 0; }
        if (sign < 0) {
            if (v == (uint64_t)INT64_MAX + 1u) return INT64_MIN;
            return -(int64_t)v;
        }
        return (int64_t)v;
    }
    *err = 1;
    return 0;
}

/* ══════════════════════════════════════════
 * Handlers
 * ══════════════════════════════════════════ */

/* timeit/t — toggle the profiler.
 *   no arg → toggle
 *   0      → disable
 *   nonzero→ enable
 */
static ray_t* h_timeit(ray_t* arg, ray_syscmd_ctx_t* ctx) {
    bool active;
    if (arg_is_null(arg)) {
        active = !g_ray_profile.active;
    } else {
        int err = 0;
        int64_t v = arg_as_i64(arg, &err);
        if (err) return ray_error("type", ":t expects an integer (0 = off, 1 = on)");
        active = (v != 0);
    }
    g_ray_profile.active = active;
    if (ctx && ctx->repl) {
        if (ctx->color) fprintf(stdout, "\033[1;33m");
        fprintf(stdout, ". Timeit is %s.", active ? "on" : "off");
        if (ctx->color) fprintf(stdout, "\033[0m");
        fprintf(stdout, "\n");
        return NULL;
    }
    return ray_i64(active ? 1 : 0);
}

/* listen N — bind an IPC listener on PORT using the runtime's main
 * poll instance.  Errors with `nyi` if no main loop is wired (i.e.
 * the host didn't call ray_runtime_create from main.c, or libray is
 * being used as an embedded library without a poll).  Errors with
 * `io` if the bind fails (port in use, permission, no such address,
 * etc.).  Returns the listener id on success. */
static ray_t* h_listen(ray_t* arg, ray_syscmd_ctx_t* ctx) {
    (void)ctx;
#ifdef RAY_FUZZING
    /* No network listeners under fuzzing. */
    (void)arg;
    return ray_error("restricted", "listen disabled under fuzzing");
#endif
    /* Two forms: a port number binds INADDR_ANY, and a "HOST:PORT" string
     * confines the listener to one address, "[V6]:PORT" for IPv6 — e.g.
     * (.sys.listen "127.0.0.1:7701") for loopback only.  Port 0 takes a
     * free port from the kernel; (.sys.listeners) tells which. */
    char host[64];
    const char* bind_host = NULL;
    int64_t port;
    const char* s    = (arg && arg->type == -RAY_STR) ? ray_str_ptr(arg) : NULL;
    size_t      slen = s ? ray_str_len(arg) : 0;
    if (s && memchr(s, ':', slen)) {
        const char* h;
        size_t hlen, rest;
        if (!ray_sock_split_host(s, slen, &h, &hlen, &rest) || hlen == 0 || hlen >= sizeof(host))
            return ray_error("type", "listen expects a port number, \"HOST:PORT\" or \"[V6]:PORT\"");
        memcpy(host, h, hlen);
        host[hlen] = '\0';
        bind_host = host;
        /* Strict digits-only port, the .ipc.open rule: "1abc" is a
         * malformed port, not port 1. */
        char pbuf[16];
        size_t plen = slen - rest;
        if (plen == 0 || plen >= sizeof(pbuf))
            return ray_error("domain", "listen: port out of range (0..65535)");
        memcpy(pbuf, s + rest, plen);
        pbuf[plen] = '\0';
        char* endp;
        errno = 0;
        long pv = strtol(pbuf, &endp, 10);
        if (endp == pbuf || *endp != '\0' || errno == ERANGE)
            return ray_error("domain", "listen: port must be numeric 0..65535, got \"%s\"", pbuf);
        port = (int64_t)pv;
    } else {
        /* Port-only form: an i64/int atom, or (via the .sys.cmd string
         * dispatcher) a numeric string — arg_as_i64 handles both. */
        int err = 0;
        port = arg_as_i64(arg, &err);
        if (err) return ray_error("type", "listen expects a port number, \"HOST:PORT\" or \"[V6]:PORT\"");
    }
    if (port < 0 || port > 65535) return ray_error("domain", "listen: port out of range (0..65535)");

    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    if (!poll) return ray_error("nyi", "listen: no main event loop attached");

    int64_t id = ray_ipc_listen_at(poll, bind_host, (uint16_t)port);
    if (id < 0) {
        int e = errno;
        return ray_error("io", "listen: bind to %s port %lld failed: %s",
                         bind_host ? bind_host : "*", (long long)port,
                         strerror(e ? e : EADDRINUSE));
    }
    return ray_i64(id);
}

/* env — list defined globals.  REPL prints a summary; Rayfall path
 * returns a list of [name, type-label] pairs. */
static const char* type_label_short(ray_t* v) {
    if (!v) return "null";
    switch (v->type) {
        case RAY_LAMBDA:  return "lambda";
        case RAY_UNARY:
        case RAY_BINARY:
        case RAY_VARY:    return "fn";
        case RAY_TABLE:   return "table";
        case RAY_DICT:    return "dict";
        case RAY_LIST:    return "list";
        default:
            if (v->type < 0) return "atom";
            if (v->type > 0) return "vec";
            return "?";
    }
}

static ray_t* h_env(ray_t* arg, ray_syscmd_ctx_t* ctx) {
    (void)arg;
    int32_t cap = ray_env_global_count();
    int64_t* sym_ids = cap > 0 ? (int64_t*)ray_sys_alloc((size_t)cap * sizeof(int64_t)) : NULL;
    ray_t**  vals = cap > 0 ? (ray_t**)ray_sys_alloc((size_t)cap * sizeof(ray_t*)) : NULL;
    if (cap > 0 && (!sym_ids || !vals)) {
        if (sym_ids) ray_sys_free(sym_ids);
        if (vals) ray_sys_free(vals);
        return ray_error("oom", NULL);
    }
    int32_t n = cap > 0 ? ray_env_list(sym_ids, vals, cap) : 0;
    if (ctx && ctx->repl) {
        for (int32_t i = 0; i < n; i++) {
            ray_t* s = ray_sym_str(sym_ids[i]);
            const char* name = s ? ray_str_ptr(s) : "?";
            ray_esc_fprintf(stdout, "  %-20s %s\n", name, type_label_short(vals[i]));
        }
        fprintf(stdout, "(%d entries)\n", n);
        if (sym_ids) ray_sys_free(sym_ids);
        if (vals) ray_sys_free(vals);
        return NULL;
    }
    if (sym_ids) ray_sys_free(sym_ids);
    if (vals) ray_sys_free(vals);
    /* Non-REPL: just return the count.  Returning the full env as a
     * Rayfall list is doable but not needed for the .sys.cmd "env"
     * use case (which is purely informational). */
    return ray_i64(n);
}

/* clear — REPL-only screen clear. */
static ray_t* h_clear(ray_t* arg, ray_syscmd_ctx_t* ctx) {
    (void)arg;
    if (ctx && ctx->repl && ctx->color) {
        fprintf(stdout, "\033[2J\033[H");
        fflush(stdout);
    }
    return NULL;
}

/* One field of a .repl.signature dict, owned, or NULL. */
static ray_t* sig_field(ray_t* d, const char* key) {
    ray_t* k = ray_sym(ray_sym_intern(key, strlen(key)));
    if (!k || RAY_IS_ERR(k)) return NULL;
    ray_t* v = ray_dict_get(d, k);
    ray_release(k);
    return v;
}

static bool sig_flag(ray_t* d, const char* key) {
    ray_t* v = sig_field(d, key);
    bool b = v && !RAY_IS_ERR(v) && v->type == -RAY_BOOL && v->b8;
    if (v) ray_release(v);
    return b;
}

/* Prints a symbol's name. */
static void print_sym(int64_t id) {
    ray_t* s = ray_sym_str(id);
    if (s) ray_esc_write(stdout, ray_str_ptr(s), ray_str_len(s), false);
}

/* `:h name` — what (.repl.signature name) reports, for a person: the kind,
 * then a builtin's documented forms one per line, or a lambda's call shape
 * from its parameter names.  Nothing is evaluated or called. */
static ray_t* help_name(const char* p, size_t len, ray_syscmd_ctx_t* ctx) {
    if (len > 0 && p[0] == '\'') { p++; len--; }
    bool one = len > 0;
    for (size_t i = 0; i < len; i++)
        if (p[i] == ' ' || p[i] == '\t') one = false;
    if (!one) {
        fprintf(stdout, ". :h takes one name, e.g. :h min\n");
        return NULL;
    }
    int64_t id = ray_sym_intern(p, len);
    ray_t* name = ray_sym(id);
    if (!name || RAY_IS_ERR(name)) return name ? name : ray_error("oom", NULL);
    ray_t* d = ray_repl_signature_fn(name);
    ray_release(name);
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);

    ray_t* kind = sig_field(d, "kind");
    ray_t* usage = sig_field(d, "usage");
    ray_t* summary = sig_field(d, "summary");
    ray_t* params = sig_field(d, "params");
    ray_t* own = sig_field(d, "builtin");
    const char* k = "";
    ray_t* ks = kind && !RAY_IS_ERR(kind) && kind->type == -RAY_SYM ? ray_sym_str(kind->i64) : NULL;
    if (ks) k = ray_str_ptr(ks);
    bool lambda = strcmp(k, "lambda") == 0;
    bool builtin = strcmp(k, "unary") == 0 || strcmp(k, "binary") == 0 || strcmp(k, "vary") == 0;
    bool color = ctx && ctx->color;

    if (color) fprintf(stdout, "\033[1;33m");
    ray_esc_write(stdout, p, len, false);   /* the name as typed */
    if (color) fprintf(stdout, "\033[0m");
    if (builtin) {
        fprintf(stdout, ": builtin");
        if (own && !RAY_IS_ERR(own) && own->type == -RAY_SYM && own->i64 != id) {
            fputc(' ', stdout);
            print_sym(own->i64);
        }
        fprintf(stdout, " (%s)", k);
        if (sig_flag(d, "special")) fprintf(stdout, ", special form");
        if (sig_flag(d, "restricted")) fprintf(stdout, ", restricted under -U");
        if (sig_flag(d, "restricted_named")) fprintf(stdout, ", restricted under -U on a named target");
        /* how it treats a collection (#1744): atomic, else which arguments
         * map element by element, and aggregate */
        if (sig_flag(d, "atomic")) {
            fprintf(stdout, ", atomic");
        } else {
            ray_t* ew = sig_field(d, "elementwise");
            int64_t n = ew && !RAY_IS_ERR(ew) && ew->type == RAY_BOOL ? ew->len : 0;
            int64_t on = 0;
            for (int64_t i = 0; i < n; i++) on += ((uint8_t*)ray_data(ew))[i] != 0;
            if (on > 0 && on == n) {
                fprintf(stdout, ", element-wise");
            } else if (on > 0) {
                fprintf(stdout, ", element-wise in argument%s", on > 1 ? "s" : "");
                for (int64_t i = 0, k = 0; i < n; i++)
                    if (((uint8_t*)ray_data(ew))[i])
                        fprintf(stdout, "%s%lld", k++ ? " and " : " ", (long long)(i + 1));
            }
            if (ew) { if (RAY_IS_ERR(ew)) ray_error_free(ew); else ray_release(ew); }
        }
        if (sig_flag(d, "aggregate")) fprintf(stdout, ", aggregate");
        fputc('\n', stdout);
        const char* u = usage && !RAY_IS_ERR(usage) && usage->type == -RAY_STR ? ray_str_ptr(usage) : "";
        size_t ul = usage && !RAY_IS_ERR(usage) && usage->type == -RAY_STR ? ray_str_len(usage) : 0;
        if (ul == 0) {
            fprintf(stdout, "  no usage entry\n");
        } else {
            /* the usage table joins a builtin's forms with ") or (" */
            if (color) fprintf(stdout, "\033[90m");
            size_t s = 0;
            for (size_t i = 0; i + 6 <= ul; i++) {
                if (memcmp(u + i, ") or (", 6) != 0) continue;
                fprintf(stdout, "  %.*s\n", (int)(i + 1 - s), u + s);
                s = i + 5;
                i += 5;
            }
            fprintf(stdout, "  %.*s\n", (int)(ul - s), u + s);
            if (color) fprintf(stdout, "\033[0m");
        }
        /* what it does, under the forms */
        if (summary && !RAY_IS_ERR(summary) && summary->type == -RAY_STR && ray_str_len(summary) > 0)
            fprintf(stdout, "  %.*s\n", (int)ray_str_len(summary), ray_str_ptr(summary));
    } else if (lambda) {
        fprintf(stdout, ": lambda\n");
        if (color) fprintf(stdout, "\033[90m");
        fprintf(stdout, "  (");
        ray_esc_write(stdout, p, len, false);
        if (params && !RAY_IS_ERR(params) && params->type == RAY_SYM)
            for (int64_t i = 0; i < params->len; i++) {
                fputc(' ', stdout);
                print_sym(ray_read_sym(ray_data(params), i, RAY_SYM, params->attrs));
            }
        fprintf(stdout, ")\n");
        if (color) fprintf(stdout, "\033[0m");
    } else if (strcmp(k, "namespace") == 0) {
        ray_t* ns = ray_inspect_lookup(id);
        ray_t* nk = ns && ns->type == RAY_DICT ? ray_dict_keys(ns) : NULL;
        fprintf(stdout, ": namespace of %lld names; :h ", (long long)(nk ? nk->len : 0));
        ray_esc_write(stdout, p, len, false);
        fprintf(stdout, ".<name> for one of them\n");
        if (ns) ray_release(ns);
    } else if (strcmp(k, "literal") == 0) {
        fprintf(stdout, ": a literal (b8)\n");
    } else if (strcmp(k, "value") == 0) {
        fprintf(stdout, ": a value, not a function\n");
    } else {
        fprintf(stdout, ": not defined\n");
    }
    ray_t* held[] = { kind, usage, summary, params, own, d };
    for (size_t i = 0; i < sizeof held / sizeof held[0]; i++)
        if (held[i]) { if (RAY_IS_ERR(held[i])) ray_error_free(held[i]); else ray_release(held[i]); }
    return NULL;
}

/* help/? — REPL-only.  With a name, what .repl.signature reports for it;
 * bare, every command's one-liner, walked from the table so it never gets
 * out of sync with what's registered. */
static ray_t* h_help(ray_t* arg, ray_syscmd_ctx_t* ctx) {
    if (!ctx || !ctx->repl) return RAY_NULL_OBJ;
    if (!arg_is_null(arg) && arg->type == -RAY_STR) {
        const char* p = ray_str_ptr(arg);
        size_t len = ray_str_len(arg);
        while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\r')) len--;
        if (len > 0) return help_name(p, len, ctx);
    }
    bool color = ctx->color;
    if (color) fprintf(stdout, "\033[1;33m");
    fprintf(stdout, ". Commands list:");
    if (color) fprintf(stdout, "\033[0m");
    fprintf(stdout, "\n");
    if (color) fprintf(stdout, "\033[90m");
    size_t n = 0;
    const ray_syscmd_t* tbl = ray_syscmd_table(&n);
    for (size_t i = 0; i < n; i++) {
        char tag[32];
        if (tbl[i].alias) snprintf(tag, sizeof(tag), ":%s/:%s", tbl[i].name, tbl[i].alias);
        else              snprintf(tag, sizeof(tag), ":%s",     tbl[i].name);
        fprintf(stdout, "  %-14s - %s\n", tag, tbl[i].help ? tbl[i].help : "");
    }
    if (color) fprintf(stdout, "\033[0m");
    fprintf(stdout, "\n");
    return NULL;
}

/* q/quit — REPL-only graceful exit. */
static ray_t* h_quit(ray_t* arg, ray_syscmd_ctx_t* ctx) {
    (void)arg; (void)ctx;
#ifdef RAY_FUZZING
    return ray_error("restricted", "quit disabled under fuzzing");
#else
    /* Defer to the standard exit path so atexit handlers run. */
    exit(0);
    return NULL;
#endif
}

/* ══════════════════════════════════════════
 * :ns NAMESPACE — list members of a namespace
 * ══════════════════════════════════════════ */

/* Namespace descriptions for bare :ns */
typedef struct { const char* name; const char* desc; } ray_ns_desc_t;

static const ray_ns_desc_t ns_descriptions[] = {
    { ".sys",     "System: info, profiling, GC, exec, listeners" },
    { ".ipc",     "Inter-process communication: open, send, close" },
    { ".emb",     "Embeddings & vector search: encode, HNSW, kNN" },
    { ".graph",   "Graph algorithms: BFS, DFS, Dijkstra, PageRank" },
    { ".fs",      "Filesystem: list, read, write, stat" },
    { ".os",      "Operating system: env vars, cwd, hostname" },
    { ".mem",     "Memory: usage, stats, arenas" },
    { ".csv",     "CSV import/export" },
    { ".json",    "JSON parse/serialize" },
    { ".parquet", "Parquet read/write" },
    { ".db",      "Database: tables, persistence, journals" },
    { ".log",     "Write-ahead logging and replay" },
    { ".time",    "Temporal: dates, times, timestamps" },
    { ".idx",     "Indexes: create, drop, list" },
    { ".attr",    "Vector attributes: get, set, drop" },
    { ".col",     "Column operations: links, metadata" },
    { ".mc",      "Multicast: pub/sub messaging" },
    { ".repl",    "REPL introspection: signature, inspect, complete" },
    /* Sub-namespaces */
    { ".emb.hnsw",       "HNSW index lifecycle: build, free, get, info, set" },
    { ".emb.model",      "Embedding model management: get, info" },
    { ".time.timer",     "Timer scheduling: set, del" },
    { ".sys.join",       "Join configuration" },
    { ".sys.join.par",   "Parallel join settings" },
    { ".sys.profile",    "Per-call-site profiling" },
    { ".sys.querylog",   "Per-query statistics ring" },
    { ".ipc.handles",    "IPC connection handle management" },
    { ".db.journal",     "Journal management" },
    { ".graph.algo",     "Graph algorithm implementations" },
};
static const size_t NS_DESC_LEN = sizeof(ns_descriptions) / sizeof(ns_descriptions[0]);

static const char* ns_desc(const char* name, size_t len) {
    for (size_t i = 0; i < NS_DESC_LEN; i++) {
        if (strlen(ns_descriptions[i].name) == len &&
            memcmp(ns_descriptions[i].name, name, len) == 0)
            return ns_descriptions[i].desc;
    }
    return NULL;
}

/* Print one level of a namespace: leaf functions with FQN + args + summary,
 * sub-namespaces with a member count and drill-down hint. No recursion. */
static void print_ns_flat(const char* ns_path, size_t ns_len,
                           ray_t* keys, bool color) {
    if (!keys || RAY_IS_ERR(keys) || keys->type != RAY_SYM || keys->len == 0) return;

    for (int64_t i = 0; i < keys->len; i++) {
        int64_t kid = ray_read_sym(ray_data(keys), i, RAY_SYM, keys->attrs);
        ray_t* kstr = ray_sym_str(kid);
        const char* kn = kstr ? ray_str_ptr(kstr) : "?";
        size_t knlen = kstr ? ray_str_len(kstr) : 1;

        /* Build full dotted name */
        char full[512];
        int full_len = snprintf(full, sizeof(full), "%.*s.%.*s",
                               (int)ns_len, ns_path, (int)knlen, kn);

        /* Check if this member is itself a dict (sub-namespace) */
        int64_t full_id = ray_sym_intern(full, (size_t)full_len);
        ray_t* val = ray_inspect_lookup(full_id);
        bool is_subns = val && val->type == RAY_DICT;

        if (is_subns) {
            /* Sub-namespace: show name + description + member count + drill-down hint */
            ray_t* sub_name = ray_sym(full_id);
            int64_t sub_count = 0;
            if (sub_name) {
                ray_t* sub_args[1] = { sub_name };
                ray_t* sub_d = ray_repl_inspect_fn(sub_args, 1);
                ray_release(sub_name);
                if (sub_d && !RAY_IS_ERR(sub_d)) {
                    ray_t* sub_keys = sig_field(sub_d, "keys");
                    if (sub_keys && !RAY_IS_ERR(sub_keys) && sub_keys->type == RAY_SYM)
                        sub_count = sub_keys->len;
                    if (sub_keys) { if (RAY_IS_ERR(sub_keys)) ray_error_free(sub_keys); else ray_release(sub_keys); }
                    ray_release(sub_d);
                }
            }
            const char* desc = ns_desc(full, (size_t)full_len);
            fprintf(stdout, "  ");
            if (color) fprintf(stdout, "\033[1;36m");
            fprintf(stdout, "%.*s", full_len, full);
            if (color) fprintf(stdout, "\033[0m");
            if (color) fprintf(stdout, "\033[90m");
            fprintf(stdout, " (%lld members — try :ns %.*s)\n", (long long)sub_count, full_len, full);
            if (desc) fprintf(stdout, "      %s\n", desc);
            if (color) fprintf(stdout, "\033[0m");
            if (val) ray_release(val);
            continue;
        }

        /* Leaf function — get signature */
        const char* usage = NULL;
        const char* summary = NULL;
        ray_t* sig = NULL;
        ray_t* u = NULL;
        ray_t* s = NULL;
        ray_t* full_name = ray_sym(full_id);
        sig = full_name ? ray_repl_signature_fn(full_name) : NULL;
        if (full_name) ray_release(full_name);
        if (sig && !RAY_IS_ERR(sig)) {
            u = sig_field(sig, "usage");
            s = sig_field(sig, "summary");
            if (u && !RAY_IS_ERR(u) && u->type == -RAY_STR && ray_str_len(u) > 0)
                usage = ray_str_ptr(u);
            if (s && !RAY_IS_ERR(s) && s->type == -RAY_STR && ray_str_len(s) > 0)
                summary = ray_str_ptr(s);
        }

        /* Print FQN as primary text */
        fprintf(stdout, "  ");
        if (color) fprintf(stdout, "\033[1;36m");
        fprintf(stdout, "%.*s", full_len, full);
        if (color) fprintf(stdout, "\033[0m");

        /* Extract args from usage: "(.time.timer.del <id: i64>)" -> " <id: i64>" */
        if (usage) {
            const char* lp = strchr(usage, '(');
            if (lp) {
                const char* sp = strchr(lp, ' ');
                if (sp) {
                    sp++;
                    const char* rp = strrchr(sp, ')');
                    if (rp && rp > sp) {
                        if (color) fprintf(stdout, "\033[90m");
                        fprintf(stdout, " %.*s", (int)(rp - sp), sp);
                        if (color) fprintf(stdout, "\033[0m");
                    }
                }
            }
        }
        fprintf(stdout, "\n");

        /* Print summary on its own aligned line */
        if (summary) {
            if (color) fprintf(stdout, "\033[90m");
            fprintf(stdout, "      %s\n", summary);
            if (color) fprintf(stdout, "\033[0m");
        }

        /* Cleanup */
        if (u) { if (RAY_IS_ERR(u)) ray_error_free(u); else ray_release(u); }
        if (s) { if (RAY_IS_ERR(s)) ray_error_free(s); else ray_release(s); }
        if (sig) { if (RAY_IS_ERR(sig)) ray_error_free(sig); else ray_release(sig); }
        if (val) ray_release(val);
    }
}

static ray_t* h_ns(ray_t* arg, ray_syscmd_ctx_t* ctx) {
    if (!ctx || !ctx->repl) return RAY_NULL_OBJ;

    /* Bare :ns — list all namespaces with descriptions */
    if (arg_is_null(arg)) {
        bool color = ctx->color;
        int32_t cap = ray_env_global_count();
        int64_t* sym_ids = cap > 0 ? (int64_t*)ray_sys_alloc((size_t)cap * sizeof(int64_t)) : NULL;
        ray_t**  vals = cap > 0 ? (ray_t**)ray_sys_alloc((size_t)cap * sizeof(ray_t*)) : NULL;
        if (cap > 0 && (!sym_ids || !vals)) {
            if (sym_ids) ray_sys_free(sym_ids);
            if (vals) ray_sys_free(vals);
            return ray_error("oom", NULL);
        }
        int32_t n = cap > 0 ? ray_env_list(sym_ids, vals, cap) : 0;

        if (color) fprintf(stdout, "\033[1;33m");
        fprintf(stdout, ". Namespaces:");
        if (color) fprintf(stdout, "\033[0m");
        fprintf(stdout, "\n");

        int32_t count = 0;
        for (int32_t i = 0; i < n; i++) {
            ray_t* s = ray_sym_str(sym_ids[i]);
            if (!s) continue;
            const char* name = ray_str_ptr(s);
            size_t nlen = ray_str_len(s);
            /* A namespace: starts with '.', no second '.', and holds a dict */
            if (nlen < 2 || name[0] != '.') continue;
            if (memchr(name + 1, '.', nlen - 1)) continue;
            ray_t* v = vals[i];
            if (!v || v->type != RAY_DICT) continue;
            const char* desc = ns_desc(name, nlen);
            if (color) fprintf(stdout, "\033[1;36m");
            fprintf(stdout, "  %-10s", name);
            if (color) fprintf(stdout, "\033[0m");
            if (desc) {
                if (color) fprintf(stdout, "\033[90m");
                fprintf(stdout, " %s", desc);
                if (color) fprintf(stdout, "\033[0m");
            }
            fprintf(stdout, "\n");
            count++;
        }
        fprintf(stdout, "(%d namespaces)\n", count);
        fprintf(stdout, "  (try :ns .sys to list members)\n\n");

        if (sym_ids) ray_sys_free(sym_ids);
        if (vals) ray_sys_free(vals);
        return NULL;
    }

    if (arg->type != -RAY_STR) {
        fprintf(stdout, ". :ns takes a namespace name, e.g. :ns .sys\n");
        return NULL;
    }
    const char* p = ray_str_ptr(arg);
    size_t len = ray_str_len(arg);
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\r')) len--;
    if (len == 0) {
        fprintf(stdout, ". :ns takes a namespace name, e.g. :ns .sys\n");
        return NULL;
    }
    /* Strip leading quote if present */
    if (p[0] == '\'') { p++; len--; }

    bool color = ctx->color;

    /* If no leading dot, try prepending one to find a namespace */
    char dotted[256];
    const char* lookup = p;
    size_t lookup_len = len;
    if (p[0] != '.') {
        if (len + 1 < sizeof(dotted)) {
            dotted[0] = '.';
            memcpy(dotted + 1, p, len);
            lookup = dotted;
            lookup_len = len + 1;
        }
    }

    int64_t id = ray_sym_intern(lookup, lookup_len);
    ray_t* name = ray_sym(id);
    if (!name || RAY_IS_ERR(name)) return name ? name : ray_error("oom", NULL);

    /* Check if this is a namespace (dict) */
    ray_t* val = ray_inspect_lookup(id);
    bool is_ns = val && val->type == RAY_DICT;
    if (val) ray_release(val);

    /* If not a namespace with the dot, try without the dot */
    if (!is_ns && lookup != p) {
        id = ray_sym_intern(p, len);
        ray_release(name);
        name = ray_sym(id);
        if (!name || RAY_IS_ERR(name)) return name ? name : ray_error("oom", NULL);
        val = ray_inspect_lookup(id);
        is_ns = val && val->type == RAY_DICT;
        if (val) ray_release(val);
        if (is_ns) { lookup = p; lookup_len = len; }
    }

    if (!is_ns) {
        fprintf(stdout, ". %.*s: not a namespace\n", (int)len, p);
        fprintf(stdout, "  (try :ns to list all namespaces)\n");
        ray_release(name);
        return NULL;
    }

    /* Use .repl.inspect to list members */
    ray_t* args[1] = { name };
    ray_t* d = ray_repl_inspect_fn(args, 1);
    ray_release(name);
    if (!d || RAY_IS_ERR(d)) {
        if (d && RAY_IS_ERR(d)) ray_error_free(d);
        fprintf(stdout, ". %.*s: not a namespace or not found\n", (int)len, p);
        return NULL;
    }

    ray_t* keys = sig_field(d, "keys");
    ray_t* kind = sig_field(d, "kind");
    ray_t* ks = kind && !RAY_IS_ERR(kind) && kind->type == -RAY_SYM ? ray_sym_str(kind->i64) : NULL;
    const char* k = ks ? ray_str_ptr(ks) : "";

    if (color) fprintf(stdout, "\033[1;33m");
    ray_esc_write(stdout, lookup, lookup_len, false);
    if (color) fprintf(stdout, "\033[0m");
    fprintf(stdout, ": %s\n", k);

    if (keys && !RAY_IS_ERR(keys) && keys->type == RAY_SYM && keys->len > 0) {
        print_ns_flat(lookup, lookup_len, keys, color);
        fprintf(stdout, "(%lld names)\n", (long long)keys->len);
    } else {
        fprintf(stdout, "  (empty)\n");
    }

    ray_t* held[] = { keys, kind, d };
    for (size_t i = 0; i < sizeof held / sizeof held[0]; i++)
        if (held[i]) { if (RAY_IS_ERR(held[i])) ray_error_free(held[i]); else ray_release(held[i]); }
    fprintf(stdout, "\n");
    return NULL;
}

/* ══════════════════════════════════════════
 * :example NAME — show usage examples
 * ══════════════════════════════════════════ */

typedef struct { const char* name; const char** examples; size_t n; } ray_example_entry_t;

static const char* ex_select[] = {
    "(select {from: trades where: (> Price 100.0)})",
    "(select {from: trades by: Symbol total: (sum Qty)})",
    "(select {from: t join: q on: `Symbol})",
    "(select {from: trades where: (&& (> Price 100) (< Qty 500))})",
};
static const char* ex_table[] = {
    "(table [Symbol Price Qty] (list [AAPL GOOG] [150.0 280.0] [100 200]))",
    "(set t (table [A B] (list [1 2 3] [4 5 6])))",
};
static const char* ex_sum[] = {
    "(sum [1 2 3 4 5])",
    "(sum 10 20)",
    "(select {from: t by: Sym total: (sum Qty)})",
};
static const char* ex_map[] = {
    "(map (fn [x] (* x 2)) [1 2 3 4 5])",
    "(map + [1 2 3] [10 20 30])",
};
static const char* ex_filter[] = {
    "(filter (fn [x] (> x 2)) [1 2 3 4 5])",
    "(select {from: t where: (> Price 100)})",
};
static const char* ex_join[] = {
    "(inner-join [Symbol] t1 t2)",
    "(left-join [Symbol] t1 t2)",
    "(asof-join [Symbol Time] trades quotes)",
};
static const char* ex_inner_join[] = {
    "(inner-join [Symbol] trades quotes)",
    "(inner-join [ID] orders customers)",
};
static const char* ex_left_join[] = {
    "(left-join [Symbol] trades quotes)",
    "(left-join [ID Date] orders rates)",
};
static const char* ex_update[] = {
    "(update {from: t where: (> Price 100) Price: 0.0})",
    "(update {from: 't where: (== Symbol 'AAPL) Qty: 0})",
};
static const char* ex_insert[] = {
    "(insert 't (table [Symbol Price] (list [AAPL] [150.0])))",
    "(insert t (table [Symbol Price Qty] (list [GOOG] [280.0] [200])))",
};
static const char* ex_csv_read[] = {
    "(.csv.read \"data.csv\")",
    "(.csv.read {header: true} \"data.csv\")",
};
static const char* ex_csv_write[] = {
    "(.csv.write t \"out.csv\")",
    "(.csv.write result \"/tmp/output.csv\")",
};
static const char* ex_pivot[] = {
    "(pivot t 'Symbol 'Side 'Qty sum)",
    "(pivot trades 'Date 'Symbol 'Price avg)",
};
static const char* ex_fn[] = {
    "(fn [x] (* x x))",
    "(set square (fn [x] (* x x)))",
    "(fn [a b] (+ a b))",
};
static const char* ex_if[] = {
    "(if (> x 0) \"positive\" \"non-positive\")",
    "(if c1 r1 c2 r2 else)",
};
static const char* ex_set[] = {
    "(set x 42)",
    "(set t (table [A B] (list [1 2] [3 4])))",
};

static const char* ex_graph_build[] = {
    "(set edges (table [src dst] (list [0 0 1] [1 2 2])))",
    "(set g (.graph.build edges 'src 'dst))",
    "(.graph.info g)",
};
static const char* ex_graph_build_weighted[] = {
    "(set edges (table [src dst weight] (list [0 0 1] [1 2 2] [1.0 0.5 0.8])))",
    "(set g (.graph.build edges 'src 'dst 'weight))",
};
static const char* ex_graph_expand[] = {
    "(.graph.expand g 0)          ; 1-hop neighbors of node 0",
    "(.graph.expand g 0 'out)     ; outgoing edges only",
    "(.graph.expand g 0 'in)      ; incoming edges only",
};
static const char* ex_graph_dfs[] = {
    "(.graph.dfs g 0)             ; DFS from node 0",
    "(.graph.dfs g 0 3)           ; DFS with max depth 3",
};
static const char* ex_graph_shortest_path[] = {
    "(.graph.shortest-path g 0 3) ; BFS path from node 0 to node 3",
};
static const char* ex_graph_mst[] = {
    "(.graph.mst g)               ; minimum spanning tree (Kruskal)",
};
static const char* ex_graph_pagerank[] = {
    "(.graph.pagerank g)          ; PageRank scores",
    "(.graph.pagerank g 20 0.85)  ; 20 iterations, 0.85 damping",
};
static const char* ex_graph_degree[] = {
    "(.graph.degree g)            ; in/out/total degree per node",
};

static const ray_example_entry_t examples[] = {
    { "select",  ex_select,  sizeof(ex_select)  / sizeof(ex_select[0])  },
    { "table",   ex_table,   sizeof(ex_table)   / sizeof(ex_table[0])   },
    { "sum",     ex_sum,     sizeof(ex_sum)     / sizeof(ex_sum[0])     },
    { "map",     ex_map,     sizeof(ex_map)     / sizeof(ex_map[0])     },
    { "filter",  ex_filter,  sizeof(ex_filter)  / sizeof(ex_filter[0])  },
    { "join",    ex_join,    sizeof(ex_join)    / sizeof(ex_join[0])    },
    { "inner-join", ex_inner_join, sizeof(ex_inner_join) / sizeof(ex_inner_join[0]) },
    { "left-join",  ex_left_join,  sizeof(ex_left_join)  / sizeof(ex_left_join[0])  },
    { "update",   ex_update,  sizeof(ex_update)  / sizeof(ex_update[0])  },
    { "insert",   ex_insert,  sizeof(ex_insert)  / sizeof(ex_insert[0])  },
    { "csv.read",  ex_csv_read,  sizeof(ex_csv_read)  / sizeof(ex_csv_read[0])  },
    { "csv.write", ex_csv_write, sizeof(ex_csv_write) / sizeof(ex_csv_write[0]) },
    { "pivot",    ex_pivot,   sizeof(ex_pivot)   / sizeof(ex_pivot[0])   },
    { "fn",      ex_fn,      sizeof(ex_fn)      / sizeof(ex_fn[0])      },
    { "if",      ex_if,      sizeof(ex_if)      / sizeof(ex_if[0])      },
    { "set",     ex_set,     sizeof(ex_set)     / sizeof(ex_set[0])     },
    { ".graph.build",   ex_graph_build,         sizeof(ex_graph_build)         / sizeof(ex_graph_build[0]) },
    { ".graph.build-weighted", ex_graph_build_weighted, sizeof(ex_graph_build_weighted) / sizeof(ex_graph_build_weighted[0]) },
    { ".graph.expand",  ex_graph_expand,        sizeof(ex_graph_expand)        / sizeof(ex_graph_expand[0]) },
    { ".graph.dfs",     ex_graph_dfs,           sizeof(ex_graph_dfs)           / sizeof(ex_graph_dfs[0]) },
    { ".graph.shortest-path", ex_graph_shortest_path, sizeof(ex_graph_shortest_path) / sizeof(ex_graph_shortest_path[0]) },
    { ".graph.mst",     ex_graph_mst,           sizeof(ex_graph_mst)           / sizeof(ex_graph_mst[0]) },
    { ".graph.pagerank", ex_graph_pagerank,     sizeof(ex_graph_pagerank)      / sizeof(ex_graph_pagerank[0]) },
    { ".graph.degree",  ex_graph_degree,        sizeof(ex_graph_degree)        / sizeof(ex_graph_degree[0]) },
};
static const size_t EXAMPLES_LEN = sizeof(examples) / sizeof(examples[0]);

static ray_t* h_example(ray_t* arg, ray_syscmd_ctx_t* ctx) {
    if (!ctx || !ctx->repl) return RAY_NULL_OBJ;
    if (arg_is_null(arg) || arg->type != -RAY_STR) {
        fprintf(stdout, ". :example takes a name, e.g. :example select\n");
        fprintf(stdout, "  Available: ");
        for (size_t i = 0; i < EXAMPLES_LEN; i++)
            fprintf(stdout, "%s%s", i ? ", " : "", examples[i].name);
        fprintf(stdout, "\n");
        return NULL;
    }
    const char* p = ray_str_ptr(arg);
    size_t len = ray_str_len(arg);
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\r')) len--;
    if (p[0] == '\'') { p++; len--; }

    bool color = ctx->color;
    for (size_t i = 0; i < EXAMPLES_LEN; i++) {
        if (strlen(examples[i].name) == len && memcmp(examples[i].name, p, len) == 0) {
            if (color) fprintf(stdout, "\033[1;33m");
            fprintf(stdout, "%s", examples[i].name);
            if (color) fprintf(stdout, "\033[0m");
            fprintf(stdout, ": examples\n");
            if (color) fprintf(stdout, "\033[90m");
            for (size_t j = 0; j < examples[i].n; j++)
                fprintf(stdout, "  %s\n", examples[i].examples[j]);
            if (color) fprintf(stdout, "\033[0m");
            fprintf(stdout, "\n");
            return NULL;
        }
    }
    fprintf(stdout, ". no examples for '%.*s'\n", (int)len, p);
    fprintf(stdout, "  Available: ");
    for (size_t i = 0; i < EXAMPLES_LEN; i++)
        fprintf(stdout, "%s%s", i ? ", " : "", examples[i].name);
    fprintf(stdout, "\n");
    return NULL;
}

/* ══════════════════════════════════════════
 * :related NAME — show related functions
 * ══════════════════════════════════════════ */

typedef struct { const char* name; const char** related; size_t n; } ray_related_entry_t;

static const char* rel_sum[] = { "avg", "min", "max", "count", "med" };
static const char* rel_map[] = { "filter", "fold", "scan", "pmap", "apply" };
static const char* rel_filter[] = { "map", "select", "where" };
static const char* rel_select[] = { "update", "delete", "insert", "upsert", "pivot" };
static const char* rel_join[] = { "inner-join", "left-join", "asof-join", "full-join", "union" };
static const char* rel_table[] = { "select", "update", "insert", "cols", "meta" };
static const char* rel_fn[] = { "lambda", "apply", "map", "fold" };
static const char* rel_avg[] = { "sum", "min", "max", "med", "dev" };
static const char* rel_count[] = { "sum", "len", "count-distinct" };

static const ray_related_entry_t related[] = {
    { "sum",     rel_sum,     sizeof(rel_sum)     / sizeof(rel_sum[0])     },
    { "map",     rel_map,     sizeof(rel_map)     / sizeof(rel_map[0])     },
    { "filter",  rel_filter,  sizeof(rel_filter)  / sizeof(rel_filter[0])  },
    { "select",  rel_select,  sizeof(rel_select)  / sizeof(rel_select[0])  },
    { "join",    rel_join,    sizeof(rel_join)    / sizeof(rel_join[0])    },
    { "table",   rel_table,   sizeof(rel_table)   / sizeof(rel_table[0])   },
    { "fn",      rel_fn,      sizeof(rel_fn)      / sizeof(rel_fn[0])      },
    { "avg",     rel_avg,     sizeof(rel_avg)     / sizeof(rel_avg[0])     },
    { "count",   rel_count,   sizeof(rel_count)   / sizeof(rel_count[0])   },
};
static const size_t RELATED_LEN = sizeof(related) / sizeof(related[0]);

static ray_t* h_related(ray_t* arg, ray_syscmd_ctx_t* ctx) {
    if (!ctx || !ctx->repl) return RAY_NULL_OBJ;
    if (arg_is_null(arg) || arg->type != -RAY_STR) {
        fprintf(stdout, ". :related takes a name, e.g. :related sum\n");
        return NULL;
    }
    const char* p = ray_str_ptr(arg);
    size_t len = ray_str_len(arg);
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\r')) len--;
    if (p[0] == '\'') { p++; len--; }

    bool color = ctx->color;
    for (size_t i = 0; i < RELATED_LEN; i++) {
        if (strlen(related[i].name) == len && memcmp(related[i].name, p, len) == 0) {
            if (color) fprintf(stdout, "\033[1;33m");
            fprintf(stdout, "%s", related[i].name);
            if (color) fprintf(stdout, "\033[0m");
            fprintf(stdout, ": related\n");
            if (color) fprintf(stdout, "\033[90m");
            fprintf(stdout, "  ");
            for (size_t j = 0; j < related[i].n; j++)
                fprintf(stdout, "%s%s", j ? ", " : "", related[i].related[j]);
            fprintf(stdout, "\n");
            if (color) fprintf(stdout, "\033[0m");
            fprintf(stdout, "  (try :h on any of these)\n\n");
            return NULL;
        }
    }
    fprintf(stdout, ". no related entries for '%.*s'\n", (int)len, p);
    return NULL;
}

/* ══════════════════════════════════════════
 * :tutorial — interactive guided tour
 * ══════════════════════════════════════════ */

static const char* tutorial_steps[] = {
    "Welcome to Rayfall! This tutorial will guide you through the basics.",
    "",
    "Step 1: Create a table",
    "  Try: (set trades (table [Symbol Price Qty] (list [AAPL GOOG MSFT] [150.0 280.0 420.0] [100 200 50])))",
    "",
    "Step 2: Filter rows",
    "  Try: (select {from: trades where: (> Price 200.0)})",
    "",
    "Step 3: Group and aggregate",
    "  Try: (select {from: trades by: Symbol total: (sum Qty)})",
    "",
    "Step 4: Define a function",
    "  Try: (set double (fn [x] (* x 2)))",
    "  Then: (double 21)",
    "",
    "Step 5: Map over a vector",
    "  Try: (map (fn [x] (* x x)) [1 2 3 4 5])",
    "",
    "Useful commands:",
    "  :h NAME       - help for a builtin",
    "  :example NAME - usage examples",
    "  :ns .sys      - list namespace members",
    "  :?            - all commands",
    "",
    "Happy hacking!",
};
static const size_t TUTORIAL_LEN = sizeof(tutorial_steps) / sizeof(tutorial_steps[0]);

static ray_t* h_tutorial(ray_t* arg, ray_syscmd_ctx_t* ctx) {
    (void)arg;
    if (!ctx || !ctx->repl) return RAY_NULL_OBJ;
    bool color = ctx->color;
    for (size_t i = 0; i < TUTORIAL_LEN; i++) {
        if (color && tutorial_steps[i][0] == 'S' && strncmp(tutorial_steps[i], "Step", 4) == 0)
            fprintf(stdout, "\033[1;36m");
        fprintf(stdout, "%s\n", tutorial_steps[i]);
        if (color && tutorial_steps[i][0] == 'S' && strncmp(tutorial_steps[i], "Step", 4) == 0)
            fprintf(stdout, "\033[0m");
    }
    return NULL;
}

/* ══════════════════════════════════════════
 * :syntax [TOPIC] — Rayfall syntax reference
 * ══════════════════════════════════════════ */

typedef struct { const char* topic; const char** lines; size_t n; } ray_syntax_entry_t;

static const char* syn_overview[] = {
    "Rayfall is a Lisp-like language. Everything is an expression.",
    "",
    "Function call:  (fn arg1 arg2 ...)",
    "  (+ 1 2)              → 3",
    "  (sum [1 2 3])        → 6",
    "",
    "Operators are functions:",
    "  (+ 1 2)  (- 5 3)  (* 4 2)  (/ 10 2)",
    "  (> 5 3)  (< 2 8)  (== 1 1)  (!= 1 2)",
    "  (&& true false)  (|| true false)  (not true)",
    "",
    "Comments:  ; this is a comment",
    "",
    "Try :syntax <topic> for details:",
    "  set, fn, if, do, table, select, types, query",
};

static const char* syn_set[] = {
    "Binding values to names:",
    "",
    "  (set x 42)                   ; bind x to 42",
    "  (set name \"Alice\")           ; bind name to a string",
    "  (set t (table [...] ...))     ; bind t to a table",
    "",
    "set returns the value, so you can chain:",
    "  (+ (set x 10) (set y 20))    → 30",
};

static const char* syn_fn[] = {
    "Lambda (anonymous function):",
    "",
    "  (fn [params] body)",
    "",
    "  (fn [x] (* x x))             ; square function",
    "  (fn [a b] (+ a b))           ; add two args",
    "  (fn [x] (if (> x 0) x (- x))) ; absolute value",
    "",
    "Bind a lambda to a name:",
    "  (set square (fn [x] (* x x)))",
    "  (square 5)                   → 25",
    "",
    "Multi-expression body:",
    "  (fn [x]",
    "    (set y (* x 2))",
    "    (+ y 1))",
};

static const char* syn_if[] = {
    "Conditional:",
    "",
    "  (if cond then else)",
    "  (if c1 r1 c2 r2 ... else)    ; multi-branch",
    "",
    "  (if (> x 0) \"positive\" \"non-positive\")",
    "  (if (> x 100) \"high\"",
    "      (> x 50)  \"medium\"",
    "              \"low\")",
    "",
    "Works element-wise on vectors:",
    "  (if (> [1 5 10] 3) [1 1 1] [0 0 0])  → [0 1 1]",
};

static const char* syn_do[] = {
    "Sequence multiple expressions:",
    "",
    "  (do expr1 expr2 ... exprN)",
    "",
    "Returns the last expression's value:",
    "  (do",
    "    (set x 10)",
    "    (set y 20)",
    "    (+ x y))                   → 30",
};

static const char* syn_types[] = {
    "Data type literals:",
    "",
    "  Numbers:    42  3.14  -5  1.5e10",
    "  Strings:    \"hello\"  \"line1\\nline2\"",
    "  Symbols:    'foo  'AAPL  (single-quote prefix)  or  (quote foo)",
    "  Booleans:   true  false",
    "  Null:       null",
    "",
    "  Vector:     [1 2 3]  [AAPL GOOG MSFT]  [1.0 2.5 3.7]",
    "  List:       (list 1 \"two\" 'three)  ; mixed types",
    "  Dict:       (dict 'a 1 'b 2)",
    "",
    "  Table:      (table [col1 col2] (list [val1 val2] [val3 val4]))",
    "",
    "Temporal:",
    "  Dates:      2024.01.15",
    "  Times:      10:30:00",
    "  Timestamps: 2024.01.15D10:30:00.000000000",
};

static const char* syn_table[] = {
    "Creating tables:",
    "",
    "  (table [colnames] (list [col1data] [col2data] ...))",
    "",
    "  (set trades (table [Symbol Price Qty]",
    "    (list",
    "      [AAPL GOOG MSFT AAPL]",
    "      [150.0 280.0 420.0 155.0]",
    "      [100 200 50 300])))",
    "",
    "Column types are inferred from data:",
    "  SYM for symbols, F64 for floats, I64 for integers",
    "",
    "Access columns:",
    "  (cols trades)                ; list column names",
    "  (at trades 'Symbol)          ; get Symbol column as vector",
    "  (at trades 'Price)           ; get Price column as vector",
};

static const char* syn_select[] = {
    "Query DSL — select:",
    "",
    "  (select {from: table ...clauses...})",
    "",
    "Clauses:",
    "  from:  table name or value",
    "  where: boolean filter expression",
    "  by:    column(s) to group by",
    "  col:   (expr)  computed columns",
    "",
    "Examples:",
    "  ; Filter rows",
    "  (select {from: trades where: (> Price 100)})",
    "",
    "  ; Group and aggregate",
    "  (select {from: trades by: Symbol total: (sum Qty)})",
    "",
    "  ; Computed columns",
    "  (select {from: trades value: (* Price Qty)})",
    "",
    "  ; Symbol comparison in where:",
    "  (select {from: trades where: (== Symbol 'AAPL)})",
    "",
    "Joins are standalone functions, not select clauses:",
    "  (inner-join [Symbol] t1 t2)",
    "  (left-join [Symbol] t1 t2)",
    "  (asof-join [Symbol Time] trades quotes)",
    "",
    "Related: update, delete, insert, upsert, pivot",
    "Try :syntax update for DML syntax.",
};

static const char* syn_query[] = {
    "Query DSL — all operations:",
    "",
    "  select  — read/query data:  (select {from: t where: ...})",
    "  update  — modify rows:      (update {from: t where: ... col: expr})",
    "  delete  — remove rows:      (delete {from: t where: ...})",
    "  insert  — add rows:         (insert 't rows-or-dict)",
    "  upsert  — insert or update: (upsert {from: 't ...})",
    "  pivot   — cross-tab:        (pivot t 'index 'pivot 'value agg)",
    "",
    "Joins are standalone functions:",
    "  (inner-join [keys] left right)",
    "  (left-join [keys] left right)",
    "  (asof-join [keys] left right)",
    "",
    "Try :syntax select, :syntax update for details.",
};

static const char* syn_update[] = {
    "Query DSL — update, delete, insert, upsert:",
    "",
    "UPDATE — modify existing rows:",
    "  (update {from: t where: cond col1: expr1 col2: expr2})",
    "",
    "  ; Returns a new table (original unchanged):",
    "  (set t2 (update {from: t where: (> Price 100) Price: 0.0}))",
    "",
    "  ; Updates in place (quote the table name):",
    "  (update {from: 't where: (== Symbol 'AAPL) Qty: 0})",
    "",
    "DELETE — remove rows:",
    "  (delete {from: t where: cond})",
    "  (delete {from: 't where: (< Qty 10)})",
    "",
    "INSERT — add new rows:",
    "  (insert 't (table [col1 col2] (list [v1] [v2])))",
    "  (insert t (table [col1 col2] (list ['val1] [42])))",
    "",
    "UPSERT — insert or update:",
    "  (upsert {from: 't where: (== Symbol 'AAPL) Price: 155.0})",
    "",
    "Note: 't (quoted) modifies in place; t (unquoted) returns a new table.",
};

static const ray_syntax_entry_t syntax_topics[] = {
    { "overview", syn_overview, sizeof(syn_overview)/sizeof(syn_overview[0]) },
    { "set",      syn_set,      sizeof(syn_set)/sizeof(syn_set[0])         },
    { "fn",       syn_fn,       sizeof(syn_fn)/sizeof(syn_fn[0])           },
    { "if",       syn_if,       sizeof(syn_if)/sizeof(syn_if[0])           },
    { "do",       syn_do,       sizeof(syn_do)/sizeof(syn_do[0])           },
    { "types",    syn_types,    sizeof(syn_types)/sizeof(syn_types[0])     },
    { "table",    syn_table,    sizeof(syn_table)/sizeof(syn_table[0])     },
    { "select",   syn_select,   sizeof(syn_select)/sizeof(syn_select[0])   },
    { "update",   syn_update,   sizeof(syn_update)/sizeof(syn_update[0])   },
    { "query",    syn_query,    sizeof(syn_query)/sizeof(syn_query[0])     },
};
static const size_t SYNTAX_LEN = sizeof(syntax_topics)/sizeof(syntax_topics[0]);

static ray_t* h_syntax(ray_t* arg, ray_syscmd_ctx_t* ctx) {
    if (!ctx || !ctx->repl) return RAY_NULL_OBJ;
    bool color = ctx->color;

    /* Bare :syntax — show overview */
    if (arg_is_null(arg)) {
        for (size_t i = 0; i < syntax_topics[0].n; i++)
            fprintf(stdout, "%s\n", syntax_topics[0].lines[i]);
        fprintf(stdout, "\n");
        return NULL;
    }

    if (arg->type != -RAY_STR) {
        fprintf(stdout, ". :syntax takes a topic, e.g. :syntax select\n");
        return NULL;
    }

    const char* p = ray_str_ptr(arg);
    size_t len = ray_str_len(arg);
    while (len > 0 && (p[len-1] == ' ' || p[len-1] == '\t' || p[len-1] == '\r')) len--;

    for (size_t i = 0; i < SYNTAX_LEN; i++) {
        if (strlen(syntax_topics[i].topic) == len &&
            memcmp(syntax_topics[i].topic, p, len) == 0) {
            if (color) fprintf(stdout, "\033[1;36m");
            fprintf(stdout, "── %s ──\n", syntax_topics[i].topic);
            if (color) fprintf(stdout, "\033[0m");
            for (size_t j = 0; j < syntax_topics[i].n; j++)
                fprintf(stdout, "%s\n", syntax_topics[i].lines[j]);
            fprintf(stdout, "\n");
            return NULL;
        }
    }

    fprintf(stdout, ". unknown topic '%.*s'\n", (int)len, p);
    fprintf(stdout, "  Available: ");
    for (size_t i = 0; i < SYNTAX_LEN; i++)
        fprintf(stdout, "%s%s", i ? ", " : "", syntax_topics[i].topic);
    fprintf(stdout, "\n");
    return NULL;
}

/* ══════════════════════════════════════════
 * :howto TOPIC — task-oriented help
 * ══════════════════════════════════════════ */

typedef struct { const char* topic; const char** lines; size_t n; } ray_howto_entry_t;

static const char* howto_join[] = {
    "How to join two tables:",
    "",
    "Joins are standalone functions that take a vector of key column names:",
    "",
    "  (set trades (table [Symbol Price Qty]",
    "    (list [AAPL GOOG MSFT] [150.0 280.0 420.0] [100 200 50])))",
    "  (set quotes (table [Symbol Bid Ask]",
    "    (list [AAPL GOOG MSFT] [149.5 279.5 419.0] [150.5 280.5 421.0])))",
    "",
    "Inner join (only matching rows):",
    "  (inner-join [Symbol] trades quotes)",
    "",
    "Left join (all left rows, nulls for unmatched):",
    "  (left-join [Symbol] trades quotes)",
    "",
    "As-of join (nearest match on time):",
    "  (asof-join [Symbol Time] trades quotes)",
    "",
    "Multi-column key:",
    "  (inner-join [Symbol Date] t1 t2)",
    "",
    "Try :h inner-join, :h left-join, :h asof-join for details.",
};

static const char* howto_csv[] = {
    "How to read and write CSV files:",
    "",
    "Read CSV into a table (path is the last argument):",
    "  (set t (.csv.read \"data.csv\"))",
    "",
    "Read with options (options dict comes first):",
    "  (set t (.csv.read {header: true} \"data.csv\"))",
    "",
    "Write a table to CSV (table first, then path):",
    "  (.csv.write t \"out.csv\")",
    "",
    "── Type Inference Gotcha ──",
    "",
    "CSV write may lose float formatting for whole-number F64 values:",
    "  150.0 is written as '150' → read back as I64, not F64.",
    "",
    "This happens when ALL values in a column are whole-number floats.",
    "If any value has a decimal point (e.g., 280.5), the whole column",
    "is correctly inferred as F64.",
    "",
    "Workaround — specify types explicitly on read:",
    "  (set t (.csv.read {} ['Price] ['F64] \"data.csv\"))",
    "  (set t (.csv.read {} [Symbol Price Qty] [SYM F64 I64] \"data.csv\"))",
    "",
    "Arguments: (options-dict names-vector types-vector path)",
    "  options: {} for defaults, or {header: true} etc.",
    "  names:   column names as symbol vector ['Price 'Qty]",
    "  types:   column types as symbol vector ['F64 'I64]",
    "  path:    file path (always last)",
    "",
    "Try :ns .csv for all CSV functions.",
};

static const char* howto_filter[] = {
    "How to filter rows:",
    "",
    "Single condition:",
    "  (select {from: trades where: (> Price 100)})",
    "",
    "Multiple conditions (AND):",
    "  (select {from: trades where: (&& (> Price 100) (< Qty 500))})",
    "",
    "Multiple conditions (OR):",
    "  (select {from: trades where: (|| (== Symbol 'AAPL) (== Symbol 'GOOG))})",
    "",
    "Symbol comparison:",
    "  (select {from: trades where: (== Symbol 'AAPL)})",
    "",
    "Null check:",
    "  (select {from: trades where: (nil? Price)})",
};

static const char* howto_aggregate[] = {
    "How to group and aggregate:",
    "",
    "Group by one column:",
    "  (select {from: trades by: Symbol total: (sum Qty)})",
    "",
    "Multiple aggregates:",
    "  (select {from: trades by: Symbol",
    "    total: (sum Qty)",
    "    avg_price: (avg Price)",
    "    count: (count Qty)})",
    "",
    "Group by multiple columns:",
    "  (select {from: trades by: [Symbol Side] total: (sum Qty)})",
    "",
    "Common aggregates: sum, avg, min, max, count, med, dev",
};

static const char* howto_function[] = {
    "How to define and use functions:",
    "",
    "Define a named function:",
    "  (set square (fn [x] (* x x)))",
    "  (square 5)                   → 25",
    "",
    "Multi-argument:",
    "  (set add (fn [a b] (+ a b)))",
    "  (add 3 4)                    → 7",
    "",
    "Use with map:",
    "  (map square [1 2 3 4 5])     → [1 4 9 16 25]",
    "",
    "Use with filter:",
    "  (filter (fn [x] (> x 2)) [1 2 3 4 5])  → [3 4 5]",
    "",
    "Use with fold (reduce):",
    "  (fold + 0 [1 2 3 4 5])       → 15",
};

static const char* howto_files[] = {
    "How to work with files:",
    "",
    "List directory:",
    "  (.fs.list \"/path/to/dir\")",
    "",
    "Read a text file:",
    "  (.fs.read \"file.txt\")",
    "",
    "Write a text file:",
    "  (.fs.write \"file.txt\" \"content\")",
    "",
    "Check if file exists:",
    "  (.fs.exists \"file.txt\")",
    "",
    "Get file info:",
    "  (.fs.stat \"file.txt\")",
    "",
    "Try :ns .fs for all filesystem functions.",
};

static const char* howto_temporal[] = {
    "How to work with dates and times:",
    "",
    "Current time:",
    "  (.time.utc)                  ; UTC timestamp",
    "  (.time.local)                ; local timestamp",
    "",
    "Create dates:",
    "  2024.01.15                   ; date literal",
    "  10:30:00                     ; time literal",
    "  2024.01.15T10:30:00.000      ; timestamp literal",
    "",
    "Extract components:",
    "  (.time.year d)  (.time.month d)  (.time.day d)",
    "",
    "Arithmetic:",
    "  (+ 2024.01.15 5)             ; add 5 days",
    "  (- 2024.01.20 2024.01.15)    ; difference in days",
    "",
    "Try :ns .time for all temporal functions.",
};

static const char* howto_persist[] = {
    "How to persist tables to disk:",
    "",
    "Save a table as splayed columns:",
    "  (.db.splayed.set \"/path/to/db/trades\" trades)",
    "",
    "Load a splayed table:",
    "  (set t (.db.splayed.get \"/path/to/db/trades\"))",
    "",
    "Append rows to a splayed table:",
    "  (.db.splayed.append \"/path/to/db/trades\" new_rows)",
    "",
    "Partitioned tables (by date, etc.):",
    "  (.db.parted.append \"/path/to/db\" 'trades 2024.01.15 rows)",
    "  (set t (.db.parted.get \"/path/to/db\" 'trades))",
    "",
    "Try :ns .db.splayed and :ns .db.parted for all options.",
};

static const char* howto_dml[] = {
    "How to modify data (update, insert, delete):",
    "",
    "Update rows (returns new table):",
    "  (update {from: t where: (> Price 100) Price: 0.0})",
    "",
    "Update in place (quote the table name):",
    "  (update {from: 't where: (== Symbol 'AAPL) Qty: 0})",
    "",
    "Insert rows (returns new table):",
    "  (insert t (table [Symbol Price Qty] (list [GOOG] [280.0] [200])))",
    "",
    "Insert in place (quote the table name):",
    "  (insert 't (table [Symbol Price Qty] (list [TSLA] [800.0] [10])))", 
    "",
    "Delete rows:",
    "  (delete {from: t where: (< Qty 10)})",
    "",
    "Upsert (insert or update):",
    "  (upsert {from: 't where: (== Symbol 'AAPL) Price: 155.0})",
    "",
    "Try :h update, :h insert, :h delete, :h upsert for signatures.",
};

static const char* howto_graph[] = {
    "How to build and query graphs:",
    "",
    "IMPORTANT: Node IDs are the RAW VALUES from src/dst columns.",
    "Use compact 0-based integer IDs (0, 1, 2, ...) to avoid sparse graphs.",
    "Using values like 100, 200, 300 creates 301 nodes (mostly empty).",
    "Symbol values are interned to large integers — also creates sparse graphs.",
    "",
    "Step 1: Create a mapping table (concept name → integer ID):",
    "  (set concepts (table [id name]",
    "    (list [0 1 2 3]",
    "          ['select 'where 'sum 'inner-join]))",
    "",
    "Step 2: Create an edge table with integer IDs:",
    "  (set edges (table [src dst weight]",
    "    (list [0 0 1 2]    ; select→where, select→sum, where→inner-join, sum→inner-join",
    "          [1 2 3 3]",
    "          [1.0 0.8 0.9 0.7])))",
    "",
    "Step 3: Build the graph:",
    "  (set g (.graph.build edges 'src 'dst 'weight))",
    "",
    "Step 4: Query the graph:",
    "  (.graph.info g)              ; n_nodes, n_edges, has_weights",
    "  (.graph.expand g 0)          ; 1-hop neighbors of node 0 (select)",
    "  (.graph.dfs g 0)             ; depth-first from node 0",
    "  (.graph.shortest-path g 0 3) ; path from select to inner-join",
    "  (.graph.mst g)               ; minimum spanning tree",
    "  (.graph.pagerank g)          ; importance scores",
    "  (.graph.degree g)            ; in/out/total degree per node",
    "",
    "Step 5: Map results back to names:",
    "  ; Graph results use _node (integer ID). Rename to match concepts.id:",
    "  (set result (.graph.pagerank g))",
    "  (set named (select {from: result id: _node rank: _rank}))",
    "  (inner-join [id] named concepts)",
    "",
    "Output column reference:",
    "  _node       — node ID (integer, matches your src/dst values)",
    "  _src/_dst   — edge endpoints (for expand, mst)",
    "  _depth      — distance from seed (for dfs, shortest-path)",
    "  _parent     — parent node in traversal (for dfs)",
    "  _weight     — edge weight (for mst)",
    "  _rank       — PageRank score (for pagerank)",
    "  _in_degree  — incoming edge count (for degree)",
    "  _out_degree — outgoing edge count (for degree)",
    "  _degree     — total degree (for degree)",
    "",
    "Weight semantics: lower weight = shorter/cheaper path (for dijkstra, shortest-path).",
    "For MST, lower weight edges are preferred.",
    "",
    "Try :ns .graph for all 19 graph functions.",
};

static const ray_howto_entry_t howto_topics[] = {
    { "join",      howto_join,      sizeof(howto_join)/sizeof(howto_join[0])         },
    { "csv",       howto_csv,       sizeof(howto_csv)/sizeof(howto_csv[0])           },
    { "filter",    howto_filter,    sizeof(howto_filter)/sizeof(howto_filter[0])     },
    { "persist",   howto_persist,   sizeof(howto_persist)/sizeof(howto_persist[0])   },
    { "dml",       howto_dml,       sizeof(howto_dml)/sizeof(howto_dml[0])           },
    { "aggregate", howto_aggregate, sizeof(howto_aggregate)/sizeof(howto_aggregate[0]) },
    { "function",  howto_function,  sizeof(howto_function)/sizeof(howto_function[0]) },
    { "files",     howto_files,     sizeof(howto_files)/sizeof(howto_files[0])       },
    { "temporal",  howto_temporal,  sizeof(howto_temporal)/sizeof(howto_temporal[0]) },
    { "graph",     howto_graph,     sizeof(howto_graph)/sizeof(howto_graph[0])       },
};
static const size_t HOWTO_LEN = sizeof(howto_topics)/sizeof(howto_topics[0]);

static ray_t* h_howto(ray_t* arg, ray_syscmd_ctx_t* ctx) {
    if (!ctx || !ctx->repl) return RAY_NULL_OBJ;
    bool color = ctx->color;

    /* Bare :howto — list available topics */
    if (arg_is_null(arg)) {
        if (color) fprintf(stdout, "\033[1;33m");
        fprintf(stdout, ". How-to topics:");
        if (color) fprintf(stdout, "\033[0m");
        fprintf(stdout, "\n");
        if (color) fprintf(stdout, "\033[90m");
        for (size_t i = 0; i < HOWTO_LEN; i++)
            fprintf(stdout, "  :howto %-12s\n", howto_topics[i].topic);
        if (color) fprintf(stdout, "\033[0m");
        fprintf(stdout, "\n");
        return NULL;
    }

    if (arg->type != -RAY_STR) {
        fprintf(stdout, ". :howto takes a topic, e.g. :howto join\n");
        return NULL;
    }

    const char* p = ray_str_ptr(arg);
    size_t len = ray_str_len(arg);
    while (len > 0 && (p[len-1] == ' ' || p[len-1] == '\t' || p[len-1] == '\r')) len--;

    for (size_t i = 0; i < HOWTO_LEN; i++) {
        if (strlen(howto_topics[i].topic) == len &&
            memcmp(howto_topics[i].topic, p, len) == 0) {
            for (size_t j = 0; j < howto_topics[i].n; j++)
                fprintf(stdout, "%s\n", howto_topics[i].lines[j]);
            fprintf(stdout, "\n");
            return NULL;
        }
    }

    fprintf(stdout, ". unknown topic '%.*s'\n", (int)len, p);
    fprintf(stdout, "  Available: ");
    for (size_t i = 0; i < HOWTO_LEN; i++)
        fprintf(stdout, "%s%s", i ? ", " : "", howto_topics[i].topic);
    fprintf(stdout, "\n");
    return NULL;
}

/* ══════════════════════════════════════════
 * Knowledge Graph — embedded concept graph for :learn, :path, :explore
 * ══════════════════════════════════════════ */

/* Concept node: id, name, type, summary */
typedef struct {
    int id;
    const char* name;
    const char* type;
    const char* summary;
} kb_node_t;

/* Edge: src_id, dst_id, relation, weight */
typedef struct {
    int src;
    int dst;
    const char* relation;
    double weight;
} kb_edge_t;

/* Curated knowledge graph — core concepts and relationships */
static const kb_node_t kb_nodes[] = {
    {0,  "table",       "builtin",      "Create a table from column names and data"},
    {1,  "select",      "special-form", "Query data: filter, group, compute columns"},
    {2,  "where",       "clause",       "Filter rows by boolean condition"},
    {3,  "by",          "clause",       "Group rows by column values"},
    {4,  "from",        "clause",       "Specify source table"},
    {5,  "sum",         "builtin",      "Sum of all elements"},
    {6,  "avg",         "builtin",      "Average (mean) of elements"},
    {7,  "min",         "builtin",      "Minimum element"},
    {8,  "max",         "builtin",      "Maximum element"},
    {9,  "count",       "builtin",      "Count of elements"},
    {10, "map",         "builtin",      "Apply function to each element"},
    {11, "filter",      "builtin",      "Keep elements matching predicate"},
    {12, "fold",        "builtin",      "Reduce collection to single value"},
    {13, "fn",          "special-form", "Define a lambda function"},
    {14, "if",          "special-form", "Conditional expression"},
    {15, "set",         "special-form", "Bind value to name"},
    {16, "inner-join",  "builtin",      "Join rows matching on key columns"},
    {17, "left-join",   "builtin",      "Join keeping all left rows"},
    {18, "asof-join",   "builtin",      "Join on nearest key match"},
    {19, "update",      "special-form", "Modify existing rows"},
    {20, "insert",      "special-form", "Add new rows"},
    {21, "delete",      "special-form", "Remove rows"},
    {22, "pivot",       "builtin",      "Cross-tabulation (long to wide)"},
    {23, ".csv.read",   "builtin",      "Load CSV file into table"},
    {24, ".csv.write",  "builtin",      "Write table to CSV file"},
    {25, ".db.splayed.set", "builtin",  "Save table as splayed columns to disk"},
    {26, ".db.splayed.get", "builtin",  "Load splayed table from disk"},
    {27, ".graph.build","builtin",      "Build graph from edge table"},
    {28, ".graph.dfs",  "builtin",      "Depth-first traversal"},
    {29, ".graph.expand","builtin",     "1-hop neighbor expansion"},
    {30, ".graph.shortest-path", "builtin", "BFS shortest path between nodes"},
    {31, ".graph.mst",  "builtin",      "Minimum spanning tree (Kruskal)"},
    {32, ".graph.pagerank", "builtin",  "PageRank importance scores"},
    {33, ".sys",        "namespace",    "System: info, profiling, GC, exec"},
    {34, ".csv",        "namespace",    "CSV import/export"},
    {35, ".db",         "namespace",    "Database: persistence, journals"},
    {36, ".graph",      "namespace",    "Graph algorithms: BFS, DFS, Dijkstra, PageRank"},
    {37, ".time",       "namespace",    "Temporal: dates, times, timestamps"},
    {38, ".ipc",        "namespace",    "Inter-process communication"},
    {39, "+",           "builtin",      "Addition"},
    {40, "-",           "builtin",      "Subtraction"},
    {41, "*",           "builtin",      "Multiplication"},
    {42, "/",           "builtin",      "Float division"},
    {43, "==",          "builtin",      "Equality comparison"},
    {44, ">",           "builtin",      "Greater than"},
    {45, "<",           "builtin",      "Less than"},
    {46, "&&",          "builtin",      "Logical AND"},
    {47, "||",          "builtin",      "Logical OR"},
    {48, "do",          "special-form", "Sequence multiple expressions"},
};
static const size_t KB_NODES_LEN = sizeof(kb_nodes) / sizeof(kb_nodes[0]);

static const kb_edge_t kb_edges[] = {
    /* Table → query operations */
    {0,  1,  "enables",     0.95},
    {0,  19, "enables",     0.85},
    {0,  20, "enables",     0.85},
    {0,  21, "enables",     0.80},
    {0,  22, "enables",     0.75},
    /* Select uses clauses */
    {1,  2,  "uses",        0.95},
    {1,  3,  "uses",        0.90},
    {1,  4,  "uses",        1.00},
    /* Aggregations */
    {5,  6,  "similar-to",  0.90},
    {5,  7,  "similar-to",  0.80},
    {5,  8,  "similar-to",  0.80},
    {5,  9,  "similar-to",  0.80},
    {6,  7,  "similar-to",  0.70},
    {6,  8,  "similar-to",  0.70},
    {3,  5,  "uses",        0.90},
    {3,  6,  "uses",        0.90},
    {3,  9,  "uses",        0.85},
    /* Higher-order functions */
    {13, 10, "enables",     0.90},
    {13, 11, "enables",     0.90},
    {13, 12, "enables",     0.85},
    {10, 11, "similar-to",  0.85},
    {10, 12, "similar-to",  0.80},
    {11, 12, "related-to",  0.70},
    /* Joins */
    {16, 17, "similar-to",  0.95},
    {16, 18, "similar-to",  0.70},
    {17, 18, "similar-to",  0.65},
    {1,  16, "related-to",  0.60},
    /* DML operations */
    {1,  19, "similar-to",  0.80},
    {1,  21, "similar-to",  0.70},
    {19, 20, "related-to",  0.75},
    {19, 21, "related-to",  0.70},
    /* Control flow */
    {14, 48, "related-to",  0.70},
    {15, 0,  "enables",     0.90},
    {15, 13, "enables",     0.85},
    /* Arithmetic */
    {39, 40, "similar-to",  0.90},
    {39, 41, "similar-to",  0.80},
    {41, 42, "similar-to",  0.90},
    /* Comparison */
    {43, 44, "similar-to",  0.85},
    {43, 45, "similar-to",  0.85},
    {44, 45, "similar-to",  0.90},
    {46, 47, "similar-to",  0.90},
    {2,  43, "uses",        0.85},
    {2,  44, "uses",        0.85},
    {2,  46, "uses",        0.80},
    /* CSV */
    {23, 24, "similar-to",  0.90},
    {23, 0,  "enables",     0.85},
    {24, 0,  "requires",    0.90},
    /* Persistence */
    {25, 26, "similar-to",  0.95},
    {25, 0,  "requires",    0.90},
    {26, 0,  "enables",     0.85},
    /* Graph */
    {27, 28, "enables",     0.90},
    {27, 29, "enables",     0.90},
    {27, 30, "enables",     0.85},
    {27, 31, "enables",     0.80},
    {27, 32, "enables",     0.80},
    {28, 29, "similar-to",  0.80},
    {30, 31, "related-to",  0.60},
    /* Namespace membership */
    {23, 34, "part-of",     1.00},
    {24, 34, "part-of",     1.00},
    {25, 35, "part-of",     1.00},
    {26, 35, "part-of",     1.00},
    {27, 36, "part-of",     1.00},
    {28, 36, "part-of",     1.00},
    {29, 36, "part-of",     1.00},
    {30, 36, "part-of",     1.00},
    {31, 36, "part-of",     1.00},
    {32, 36, "part-of",     1.00},
};
static const size_t KB_EDGES_LEN = sizeof(kb_edges) / sizeof(kb_edges[0]);

/* Find node by name */
static const kb_node_t* kb_find(const char* name, size_t len) {
    for (size_t i = 0; i < KB_NODES_LEN; i++) {
        if (strlen(kb_nodes[i].name) == len && memcmp(kb_nodes[i].name, name, len) == 0)
            return &kb_nodes[i];
    }
    return NULL;
}

/* Find node by ID */
static const kb_node_t* kb_find_by_id(int id) {
    for (size_t i = 0; i < KB_NODES_LEN; i++) {
        if (kb_nodes[i].id == id) return &kb_nodes[i];
    }
    return NULL;
}

/* :learn CONCEPT — show concept details and related concepts */
static ray_t* h_learn(ray_t* arg, ray_syscmd_ctx_t* ctx) {
    if (!ctx || !ctx->repl) return RAY_NULL_OBJ;
    if (arg_is_null(arg) || arg->type != -RAY_STR) {
        fprintf(stdout, ". :learn takes a concept name, e.g. :learn select\n");
        return NULL;
    }
    const char* p = ray_str_ptr(arg);
    size_t len = ray_str_len(arg);
    while (len > 0 && (p[len-1] == ' ' || p[len-1] == '\t' || p[len-1] == '\r')) len--;
    if (p[0] == '\'') { p++; len--; }

    const kb_node_t* node = kb_find(p, len);
    if (!node) {
        fprintf(stdout, ". unknown concept '%.*s'\n", (int)len, p);
        fprintf(stdout, "  (try :explore to browse concepts)\n");
        return NULL;
    }

    bool color = ctx->color;
    if (color) fprintf(stdout, "\033[1;36m");
    fprintf(stdout, "%s", node->name);
    if (color) fprintf(stdout, "\033[0m");
    fprintf(stdout, " (%s)\n", node->type);
    if (color) fprintf(stdout, "\033[90m");
    fprintf(stdout, "  %s\n", node->summary);
    if (color) fprintf(stdout, "\033[0m");

    /* Find related concepts (outgoing edges) */
    fprintf(stdout, "\n  Related concepts:\n");
    int found = 0;
    for (size_t i = 0; i < KB_EDGES_LEN; i++) {
        if (kb_edges[i].src == node->id) {
            const kb_node_t* dst = kb_find_by_id(kb_edges[i].dst);
            if (dst) {
                if (color) fprintf(stdout, "\033[90m");
                fprintf(stdout, "    %-20s %-12s (%.1f)  %s\n",
                        dst->name, kb_edges[i].relation, kb_edges[i].weight, dst->summary);
                if (color) fprintf(stdout, "\033[0m");
                found++;
            }
        }
    }
    /* Also show incoming edges */
    for (size_t i = 0; i < KB_EDGES_LEN; i++) {
        if (kb_edges[i].dst == node->id) {
            const kb_node_t* src = kb_find_by_id(kb_edges[i].src);
            if (src) {
                if (color) fprintf(stdout, "\033[90m");
                fprintf(stdout, "    %-20s %-12s (%.1f)  %s\n",
                        src->name, kb_edges[i].relation, kb_edges[i].weight, src->summary);
                if (color) fprintf(stdout, "\033[0m");
                found++;
            }
        }
    }
    if (found == 0) fprintf(stdout, "    (none)\n");
    fprintf(stdout, "\n");
    return NULL;
}

/* :path FROM TO — shortest learning path between concepts (BFS) */
static ray_t* h_path(ray_t* arg, ray_syscmd_ctx_t* ctx) {
    if (!ctx || !ctx->repl) return RAY_NULL_OBJ;
    if (arg_is_null(arg) || arg->type != -RAY_STR) {
        fprintf(stdout, ". :path takes two concepts, e.g. :path table inner-join\n");
        return NULL;
    }
    const char* p = ray_str_ptr(arg);
    size_t len = ray_str_len(arg);
    while (len > 0 && (p[len-1] == ' ' || p[len-1] == '\t' || p[len-1] == '\r')) len--;

    /* Split into two names */
    const char* space = memchr(p, ' ', len);
    if (!space) {
        fprintf(stdout, ". :path takes two concepts, e.g. :path table inner-join\n");
        return NULL;
    }
    size_t len1 = space - p;
    const char* p2 = space + 1;
    size_t len2 = len - len1 - 1;
    while (len2 > 0 && (p2[0] == ' ' || p2[0] == '\t')) { p2++; len2--; }

    const kb_node_t* from = kb_find(p, len1);
    const kb_node_t* to = kb_find(p2, len2);
    if (!from) { fprintf(stdout, ". unknown concept '%.*s'\n", (int)len1, p); return NULL; }
    if (!to) { fprintf(stdout, ". unknown concept '%.*s'\n", (int)len2, p2); return NULL; }

    /* BFS shortest path */
    int prev[64];
    int visited[64];
    for (int i = 0; i < 64; i++) { prev[i] = -1; visited[i] = 0; }
    
    int queue[64];
    int qhead = 0, qtail = 0;
    queue[qtail++] = from->id;
    visited[from->id] = 1;
    
    while (qhead < qtail) {
        int cur = queue[qhead++];
        if (cur == to->id) break;
        for (size_t i = 0; i < KB_EDGES_LEN; i++) {
            int next = -1;
            if (kb_edges[i].src == cur) next = kb_edges[i].dst;
            else if (kb_edges[i].dst == cur) next = kb_edges[i].src;
            if (next >= 0 && next < 64 && !visited[next]) {
                visited[next] = 1;
                prev[next] = cur;
                queue[qtail++] = next;
            }
        }
    }

    if (!visited[to->id]) {
        fprintf(stdout, ". no path from '%s' to '%s'\n", from->name, to->name);
        return NULL;
    }

    /* Reconstruct path */
    int path[64];
    int plen = 0;
    for (int cur = to->id; cur != -1; cur = prev[cur]) {
        path[plen++] = cur;
    }

    bool color = ctx->color;
    fprintf(stdout, "Learning path (%d steps):\n", plen - 1);
    for (int i = plen - 1; i >= 0; i--) {
        const kb_node_t* n = kb_find_by_id(path[i]);
        if (n) {
            if (color) fprintf(stdout, "\033[1;36m");
            fprintf(stdout, "  %s", n->name);
            if (color) fprintf(stdout, "\033[0m");
            if (i > 0) fprintf(stdout, " →");
            fprintf(stdout, "\n");
            if (color) fprintf(stdout, "\033[90m");
            if (i > 0) fprintf(stdout, "    %s\n", n->summary);
            if (color) fprintf(stdout, "\033[0m");
        }
    }
    fprintf(stdout, "\n");
    return NULL;
}

/* :explore — browse all concepts or explore neighborhood */
static ray_t* h_explore(ray_t* arg, ray_syscmd_ctx_t* ctx) {
    if (!ctx || !ctx->repl) return RAY_NULL_OBJ;
    bool color = ctx->color;

    if (arg_is_null(arg)) {
        /* List all concepts by type */
        fprintf(stdout, "Knowledge graph: %zu concepts, %zu relationships\n\n",
                KB_NODES_LEN, KB_EDGES_LEN);
        
        const char* types[] = {"special-form", "builtin", "clause", "namespace"};
        for (size_t t = 0; t < sizeof(types)/sizeof(types[0]); t++) {
            fprintf(stdout, "%s:\n", types[t]);
            for (size_t i = 0; i < KB_NODES_LEN; i++) {
                if (strcmp(kb_nodes[i].type, types[t]) == 0) {
                    if (color) fprintf(stdout, "\033[1;36m");
                    fprintf(stdout, "  %-20s", kb_nodes[i].name);
                    if (color) fprintf(stdout, "\033[0m");
                    if (color) fprintf(stdout, "\033[90m");
                    fprintf(stdout, " %s\n", kb_nodes[i].summary);
                    if (color) fprintf(stdout, "\033[0m");
                }
            }
            fprintf(stdout, "\n");
        }
        fprintf(stdout, "Try :learn <concept> or :path <from> <to>\n");
        return NULL;
    }

    /* Explore specific concept neighborhood */
    if (arg->type != -RAY_STR) return RAY_NULL_OBJ;
    const char* p = ray_str_ptr(arg);
    size_t len = ray_str_len(arg);
    while (len > 0 && (p[len-1] == ' ' || p[len-1] == '\t' || p[len-1] == '\r')) len--;
    if (p[0] == '\'') { p++; len--; }

    const kb_node_t* node = kb_find(p, len);
    if (!node) {
        fprintf(stdout, ". unknown concept '%.*s'\n", (int)len, p);
        return NULL;
    }

    /* Show 1-hop and 2-hop neighborhoods */
    fprintf(stdout, "Neighborhood of '%s':\n\n", node->name);
    
    /* 1-hop */
    fprintf(stdout, "Direct connections:\n");
    for (size_t i = 0; i < KB_EDGES_LEN; i++) {
        if (kb_edges[i].src == node->id || kb_edges[i].dst == node->id) {
            int other_id = kb_edges[i].src == node->id ? kb_edges[i].dst : kb_edges[i].src;
            const kb_node_t* other = kb_find_by_id(other_id);
            if (other) {
                const char* dir = kb_edges[i].src == node->id ? "→" : "←";
                fprintf(stdout, "  %s %-15s %s %-20s (%.1f)\n",
                        dir, kb_edges[i].relation, dir, other->name, kb_edges[i].weight);
            }
        }
    }
    fprintf(stdout, "\nTry :learn %s for details, or :path %s <target>\n", node->name, node->name);
    return NULL;
}

/* ══════════════════════════════════════════
 * Registry
 * ══════════════════════════════════════════ */

static const ray_syscmd_t TABLE[] = {
    { "help",   "?",  h_help,   RAY_SYSCMD_REPL_ONLY,            "Display this help."                       },
    { "h",      NULL, h_help,   RAY_SYSCMD_REPL_ONLY,            "How NAME is called: :h NAME (or :help NAME)." },
    { "timeit", "t",  h_timeit, 0,                                "Toggle profiling on/off (or :t 0|1)."     },
    { "env",    NULL, h_env,    0,                                "List defined globals."                    },
    { "clear",  NULL, h_clear,  RAY_SYSCMD_REPL_ONLY,            "Clear the screen."                        },
    { "listen", NULL, h_listen, RAY_SYSCMD_RESTRICTED,           "Start IPC listener on PORT, \"HOST:PORT\" or \"[V6]:PORT\" (0: a free port)." },
    { "q",      NULL, h_quit,   RAY_SYSCMD_REPL_ONLY,            "Exit the REPL."                           },
    { "quit",   NULL, h_quit,   RAY_SYSCMD_REPL_ONLY,            "Exit the REPL."                           },
    { "ns",     NULL, h_ns,     RAY_SYSCMD_REPL_ONLY,            "List namespaces (:ns) or members (:ns .sys)" },
    { "example",NULL, h_example,RAY_SYSCMD_REPL_ONLY,            "Show usage examples: :example select"     },
    { "related",NULL, h_related,RAY_SYSCMD_REPL_ONLY,            "Show related functions: :related sum"     },
    { "tutorial",NULL,h_tutorial,RAY_SYSCMD_REPL_ONLY,           "Interactive guided tour of Rayfall"       },
    { "syntax",  NULL, h_syntax, RAY_SYSCMD_REPL_ONLY,           "Syntax reference: :syntax select"         },
    { "howto",   NULL, h_howto,  RAY_SYSCMD_REPL_ONLY,           "Task-oriented help: :howto join"          },
    { "learn",   NULL, h_learn,  RAY_SYSCMD_REPL_ONLY,           "Learn about a concept: :learn select"     },
    { "path",    NULL, h_path,   RAY_SYSCMD_REPL_ONLY,           "Learning path: :path table inner-join"    },
    { "explore", NULL, h_explore,RAY_SYSCMD_REPL_ONLY,           "Browse knowledge graph: :explore"         },
};
static const size_t TABLE_LEN = sizeof(TABLE) / sizeof(TABLE[0]);

const ray_syscmd_t* ray_syscmd_lookup(const char* name, size_t name_len) {
    if (!name || name_len == 0) return NULL;
    for (size_t i = 0; i < TABLE_LEN; i++) {
        const ray_syscmd_t* e = &TABLE[i];
        if (e->name && strlen(e->name) == name_len && memcmp(e->name, name, name_len) == 0)
            return e;
        if (e->alias && strlen(e->alias) == name_len && memcmp(e->alias, name, name_len) == 0)
            return e;
    }
    return NULL;
}

const ray_syscmd_t* ray_syscmd_table(size_t* out_count) {
    if (out_count) *out_count = TABLE_LEN;
    return TABLE;
}

/* ══════════════════════════════════════════
 * Dispatcher used by `.sys.cmd "..."` and the REPL `:` path.
 *
 * Splits the string into (command, args).  Looks up the command in
 * the registry.  If found, builds a Rayfall arg from the args slice
 * (RAY_NULL_OBJ for empty, otherwise an owned RAY_STR — the handler
 * can then re-coerce via arg_as_i64 etc.) and calls the handler.
 *
 * On miss with allow_shell=true, falls through to system() so users
 * can do `(.sys.cmd "ls -la")` as a shell escape.  With allow_shell=false
 * (REPL path), returns "domain" so a typo'd `:foo` doesn't hand the
 * shell anything by accident.
 * ══════════════════════════════════════════ */
ray_t* ray_syscmd_dispatch(const char* str, size_t len,
                           ray_syscmd_ctx_t* ctx, bool allow_shell) {
    /* Trim leading whitespace */
    size_t i = 0;
    while (i < len && (str[i] == ' ' || str[i] == '\t')) i++;
    if (i >= len) return ray_error("domain", "empty command");

    /* First word = command name (until whitespace). */
    size_t name_start = i;
    while (i < len && str[i] != ' ' && str[i] != '\t') i++;
    size_t name_len = i - name_start;

    /* Args = rest, leading whitespace trimmed. */
    while (i < len && (str[i] == ' ' || str[i] == '\t')) i++;
    const char* args_p = str + i;
    size_t args_len = len - i;

    const ray_syscmd_t* e = ray_syscmd_lookup(str + name_start, name_len);
    if (!e) {
#ifdef RAY_FUZZING
        /* No shell escape under fuzzing. */
        return ray_error("restricted", "shell disabled under fuzzing");
#endif
        if (!allow_shell)
            return ray_error("domain", "unknown command");
        /* Shell fallback — pass the entire original string verbatim
         * so quoting/redirection survives.  Match .sys.exec semantics:
         * return the host shell's exit code.
         *
         * Project policy: no libc malloc/free.  Use a stack buffer for
         * the common short-command case; fall back to the internal
         * allocator for anything larger. */
        char  stackbuf[1024];
        char* cmd;
        ray_t* cmd_block = NULL;
        if (len + 1 <= sizeof(stackbuf)) {
            cmd = stackbuf;
        } else {
            cmd_block = ray_alloc(len + 1);
            if (!cmd_block) return ray_error("oom", NULL);
            cmd = (char*)ray_data(cmd_block);
        }
        memcpy(cmd, str, len);
        cmd[len] = '\0';
        int rc = system(cmd);
        if (cmd_block) ray_free(cmd_block);
        /* the shell's exit code, as .sys.exec gives it, not the wait
         * status system() returns ("exit 3" was 768, #1740) */
        return ray_i64(ray_shell_exit_code(rc));
    }

    if (!e->fn) return ray_error("nyi", "command has no handler");

    /* REPL-only commands (clear / q / help) are reachable only when
     * a REPL context was supplied — typing them in a Rayfall script
     * via .sys.cmd would have no useful effect, so reject early with
     * a clear domain error rather than silently no-op'ing. */
    if ((e->flags & RAY_SYSCMD_REPL_ONLY) && (!ctx || !ctx->repl))
        return ray_error("domain", "command is REPL-only");

    ray_t* arg = (args_len > 0) ? ray_str(args_p, args_len) : RAY_NULL_OBJ;
    ray_t* result = e->fn(arg, ctx);
    if (arg && arg != RAY_NULL_OBJ) ray_release(arg);
    return result ? result : RAY_NULL_OBJ;
}

/* ══════════════════════════════════════════
 * Rayfall builtins:
 *   (.sys.cmd "name args")  → string-dispatched
 *   (.sys.<name> arg)       → direct, typed
 *
 * The direct builtins are registered from eval.c at startup; this
 * file just exposes the entry point each one wraps.
 * ══════════════════════════════════════════ */

ray_t* ray_syscmd_string_dispatch_fn(ray_t* x) {
    if (!ray_is_atom_local(x) || x->type != -RAY_STR)
        return ray_error("type", ".sys.cmd expects a string");
    return ray_syscmd_dispatch(ray_str_ptr(x), ray_str_len(x),
                               /*ctx=*/NULL, /*allow_shell=*/true);
}

/* Adapter for direct `.sys.<name>` invocation: pass the user's arg
 * straight to the named handler, no string parsing. */
static ray_t* invoke_by_name(const char* name, ray_t* arg) {
    const ray_syscmd_t* e = ray_syscmd_lookup(name, strlen(name));
    if (!e || !e->fn) return ray_error("nyi", "command: :%s is not a known command", name);
    if (e->flags & RAY_SYSCMD_REPL_ONLY)
        return ray_error("domain", "command is REPL-only");
    ray_syscmd_ctx_t ctx = { NULL, false };
    ray_t* r = e->fn(arg, &ctx);
    return r ? r : RAY_NULL_OBJ;
}

/* listen requires an arg; keep it unary. */
ray_t* ray_sys_listen_fn(ray_t* x) { return invoke_by_name("listen", x); }

/* (.sys.listeners) -> a table, one row per TCP listener of the runtime's
 * main poll in id order: `id` (what .sys.listen returned), `host` (the
 * address it is bound to, "0.0.0.0" for every IPv4 interface) and `port`
 * (the one the kernel gave, for a listener asked for port 0).  The -p
 * listener of the server is one of them.  Refused under -U, as
 * .sys.listen is: a restricted client learns nothing of the process's
 * network surface. */
ray_t* ray_sys_listeners_fn(ray_t** args, int64_t n) {
    (void)args;
    if (n != 0) return ray_error("rank", ".sys.listeners takes no arguments, got %lld", (long long)n);
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    uint32_t nsel = poll ? poll->n_sels : 0;
    ray_t* ids   = ray_vec_new(RAY_I64, 0);
    ray_t* hosts = ray_vec_new(RAY_STR, 0);
    ray_t* ports = ray_vec_new(RAY_I64, 0);
    for (uint32_t i = 0; i < nsel; i++) {
        if (!ids || RAY_IS_ERR(ids) || !hosts || RAY_IS_ERR(hosts) || !ports || RAY_IS_ERR(ports)) break;
        if (ray_poll_listener_port(poll, (int64_t)i) < 0) continue;
        char host[64];
        int port = ray_sock_listen_name((ray_sock_t)poll->sels[i]->fd, host, sizeof(host));
        if (port < 0) continue;
        int64_t id = (int64_t)i, pv = port;
        ids   = ray_vec_append_take(ids, &id);
        hosts = ray_str_vec_append_take(hosts, host, strlen(host));
        ports = ray_vec_append_take(ports, &pv);
    }
    ray_t* cols[3] = { ids, hosts, ports };
    static const char* const names[3] = { "id", "host", "port" };
    ray_t* err = NULL;
    for (int c = 0; c < 3; c++)
        if (!cols[c] || RAY_IS_ERR(cols[c])) err = cols[c] ? cols[c] : ray_error("oom", NULL);
    ray_t* tbl = err ? NULL : ray_table_new(3);
    for (int c = 0; c < 3; c++) {
        if (tbl && !RAY_IS_ERR(tbl))
            tbl = ray_table_add_col(tbl, ray_sym_intern(names[c], strlen(names[c])), cols[c]);
        if (cols[c] && !RAY_IS_ERR(cols[c])) ray_release(cols[c]);
    }
    if (err) return err;
    return tbl ? tbl : ray_error("oom", NULL);
}

/* timeit and env are usable with or without an arg ((.sys.timeit) =>
 * toggle, (.sys.env) => list).  Registering them variadic in eval.c
 * matches `.sys.gc`'s convention and avoids the arity error users
 * would otherwise hit calling `(.sys.env)` with no args. */
ray_t* ray_sys_timeit_fn(ray_t** args, int64_t n) {
    if (n > 1) return ray_error("arity", ".sys.timeit accepts at most one argument");
    return invoke_by_name("timeit", n > 0 ? args[0] : RAY_NULL_OBJ);
}
ray_t* ray_sys_env_fn(ray_t** args, int64_t n) {
    if (n > 1) return ray_error("arity", ".sys.env accepts at most one argument");
    (void)args;
    return invoke_by_name("env", n > 0 ? args[0] : RAY_NULL_OBJ);
}
