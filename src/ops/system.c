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

#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE   /* popen()/pclose() and gethostname() — .sys.exec, .sys.info */
#endif

#include "lang/internal.h"
#include "lang/env.h"
#include "lang/eval.h"  /* LAMBDA_PARAMS */
#include "lang/nfo.h"   /* NFO_FILENAME */
#include "lang/parse.h"
#include "lang/syscmd.h"   /* ray_shell_exit_code */
#include "ops/ops.h"    /* ray_is_lazy, ray_lazy_materialize */
#include "ops/internal.h"   /* ray_group_perpart_runs — (.sys.mem) counter */
#include "ops/cdfuse.h"     /* ray_cd_small_runs — (.sys.mem) counter */
#include "mem/heap.h"
#include "mem/sys.h"
#include "core/block.h"
#include "ops/idxop.h"
#include "core/profile.h"   /* g_ray_profile — (.sys.prof) */
#include "core/runtime.h"  /* __VM — (return x) parks its value on the VM */
#include "core/qmeasure.h"  /* shared per-query measurement lifecycle */
#include "core/qlog.h"      /* g_qlog — (.sys.querylog) */
#include "lang/callprof.h"  /* (.sys.profile) */
#include "store/serde.h"
#include "table/dict.h"   /* ray_sympos_t — indexed lookup in wide table remove */
#include "store/enccol.h"
#include "store/splay.h"
#include "store/col.h"     /* ray_col_limit_msg: why a save refused */
#include "store/part.h"
#include "store/journal.h"   /* ray_journal_in_replay -- (.time.sleep) */
#include "core/ipc.h"
#include "core/mcast.h"
#include "core/poll.h"
#include "core/timer.h"
#include "core/platform.h"   /* ray_sleep_ms -- (.time.sleep) */
#include "core/pool.h"      /* ray_pool_get — the pool size in .sys.info */

/* Forward decls: keep this TU decoupled from core/runtime.h — only
 * the opaque accessors are needed. */
void* ray_runtime_get_poll(void);
void  ray_runtime_set_sys_args(void* dict);
void* ray_runtime_get_sys_args(void);
#include <time.h>
#include <ctype.h>
#include <errno.h>
#include "core/errpath.h"
/* a path as messages show it: a long one by its tail (#1886) */
#define EPATH(p) ray_err_path((p), (char[RAY_ERR_PATH_MAX + 1]){0})
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#if !defined(RAY_OS_WINDOWS)
#include <unistd.h>
#include <sys/wait.h>   /* WIFEXITED/WEXITSTATUS — .sys.exec exit codes */
#define RAY_POPEN(c, m)  popen((c), (m))
#define RAY_PCLOSE(f)    pclose(f)
#else
#include <io.h>         /* access, F_OK */
#define RAY_POPEN(c, m)  _popen((c), (m))
#define RAY_PCLOSE(f)    _pclose(f)
#endif

int parse_sys_int_arg(const char* s, bool nonnegative, bool core_count,
                      int64_t* out) {
    if (!s || !*s) return 0;
    const unsigned char* p = (const unsigned char*)s;
    if (!nonnegative && (*p == '+' || *p == '-')) p++;
    if (!isdigit(*p)) return 0;
    for (const unsigned char* q = p; *q; q++)
        if (!isdigit(*q)) return 0;

    char* end = NULL;
    errno = 0;
    long long v = strtoll(s, &end, 10);
    if (errno == ERANGE || end == s || *end != '\0' ||
        (nonnegative && v < 0) ||
        (core_count && v > (int64_t)RAY_HEAP_ID_BITS - 1))
        return 0;
    *out = (int64_t)v;
    return 1;
}

/* ══════════════════════════════════════════
 * Serialization / storage
 * ══════════════════════════════════════════ */

/* (ser val) -> serialize to U8 vector with IPC header */
ray_t* ray_ser_fn(ray_t* val) {
    return ray_ser(val);
}

/* (de bytes) -> deserialize from U8 vector */
ray_t* ray_de_fn(ray_t* val) {
    return ray_de(val);
}

/* True when `name` (n bytes) is partition-shaped: nonempty, digits and
 * dots only — the same loose classification collect_part_dirs
 * (store/part.c) applies to partition directory names. */
static bool sym_partition_shaped(const char* name, size_t n) {
    if (n == 0) return false;
    for (size_t i = 0; i < n; i++)
        if (name[i] != '.' && (name[i] < '0' || name[i] > '9')) return false;
    return true;
}

/* Symfile resolution (sym-domain spec, "Surface"): for a partition dir
 * (/db/2024.01.01/t/) the table root is the PARTED ROOT — derived from
 * the path shape — and the domain is root/.sym; for a standalone splayed
 * dir the root is the dir itself (dir/.sym).  The symfile is a dotfile so
 * it can never collide with a user column (e.g. a "sym" ticker column).
 * Writes default to the convention unconditionally; reads prefer an
 * existing dir/.sym, then an existing partition root/.sym, else NULL (the
 * load layer raises the
 * loud "sym" error only if SYM columns actually exist). */
static const char* splay_resolve_sym(const char* dir, char* buf, size_t bufsz,
                                     bool for_write) {
    size_t dlen = strlen(dir);
    while (dlen > 1 && dir[dlen - 1] == '/') dlen--; /* strip trailing '/' */

    /* dir/.sym */
    int n = snprintf(buf, bufsz, "%.*s/.sym", (int)dlen, dir);
    if (n < 0 || (size_t)n >= bufsz) return NULL;
    if (!for_write && access(buf, F_OK) == 0) return buf;

    /* partition-shaped parent → parted root's root/sym */
    const char* slash = NULL;
    for (size_t i = dlen; i > 0; i--)
        if (dir[i - 1] == '/') { slash = dir + i - 1; break; }
    if (slash && slash > dir) {
        size_t parent_end = (size_t)(slash - dir);
        const char* pslash = NULL;
        for (size_t i = parent_end; i > 0; i--)
            if (dir[i - 1] == '/') { pslash = dir + i - 1; break; }
        const char* pname = pslash ? pslash + 1 : dir;
        size_t pname_len = (size_t)(dir + parent_end - pname);
        if (sym_partition_shaped(pname, pname_len) && pslash) {
            size_t root_len = (size_t)(pslash - dir);
            if (root_len == 0) root_len = 1; /* "/" root */
            int rn = snprintf(buf, bufsz, "%.*s/.sym", (int)root_len, dir);
            if (rn < 0 || (size_t)rn >= bufsz) return NULL;
            if (for_write || access(buf, F_OK) == 0) return buf;
            return NULL;
        }
    }

    if (for_write) {
        /* Not partition-shaped: the dir itself is the table root. */
        n = snprintf(buf, bufsz, "%.*s/.sym", (int)dlen, dir);
        if (n < 0 || (size_t)n >= bufsz) return NULL;
        return buf;
    }
    return NULL; /* read: no symfile resolvable */
}

/* Helper: extract null-terminated path from a STR atom into a stack buffer.
 * Returns pointer to buf on success, NULL on failure. */
static const char* str_to_cpath(ray_t* s, char* buf, size_t bufsz) {
    if (!s || s->type != -RAY_STR) return NULL;
    const char* p = ray_str_ptr(s);
    size_t len = ray_str_len(s);
    if (!p || len == 0 || len >= bufsz) return NULL;
    memcpy(buf, p, len);
    buf[len] = '\0';
    return buf;
}

/* A path argument str_to_cpath refused: a string empty or too long for the
 * buffer is a domain error, as .fs.size reports it; anything else is the
 * wrong type (#2588). */
static ray_t* path_arg_error(const char* fn, const char* what, ray_t* a) {
    if (a->type == -RAY_STR)
        return ray_error("domain", "%s path is empty or too long, got %lld bytes", fn,
                         (long long)ray_str_len(a));
    return ray_error("type", "%s expects %s, got %s", fn, what, ray_type_name(a->type));
}

/* A save the store refused because a path it builds under dir (which 0) or
 * from the symfile path (which 1) runs over bytes past its buffers: the
 * same domain error, with the longest that fits for this table (#2588). */
static ray_t* path_over_error(const char* fn, int which, const char* path, int64_t over) {
    int64_t got = (int64_t)strlen(path);
    /* the store measured the directory without its trailing slashes; the
     * longest that fits is said of the directory so written */
    int64_t trail = 0;
    while (!which && got - trail > 1 && path[got - trail - 1] == '/') trail++;
    return ray_error("domain", "%s %spath is empty or too long, got %lld bytes (at most %lld for this table%s)",
                     fn, which ? "symfile " : "", (long long)got, (long long)(got - trail - over),
                     trail ? ", without the trailing /" : "");
}

/* (.db.splayed.set "dir" table), (... "sym_path"), (... opts), (... "sym_path" opts) */
ray_t* ray_set_splayed_fn(ray_t** args, int64_t n) {
    if (n < 2 || n > 4)
        return ray_error("domain", ".db.splayed.set expects 2 to 4 arguments, got %lld", (long long)n);

    char dir[1024];
    if (!str_to_cpath(args[0], dir, sizeof(dir)))
        return path_arg_error(".db.splayed.set", "a string dir path", args[0]);

    ray_t* tbl = args[1];
    if (!tbl || tbl->type != RAY_TABLE)
        return ray_error("type", ".db.splayed.set expects a table, got %s", ray_type_name(tbl->type));

    char sym[1024];
    const char* sym_path = NULL;
    ray_t* opts = NULL;
    bool sym_given = false;
    int64_t sym_long = 0;   /* an explicit symfile path too long to hold */
    for (int64_t i = 2; i < n; i++) {
        ray_t* a = args[i];
        if (a && a->type == RAY_DICT) {
            if (opts) return ray_error("domain", ".db.splayed.set: a second options dict");
            opts = a;
        } else if (i == 2) {
            /* a string names the symfile; anything else is ignored and the
             * convention applies, as before */
            if (a && a->type == -RAY_STR) {
                sym_given = true;   /* an empty or over-long path stays NULL */
                sym_path = str_to_cpath(a, sym, sizeof(sym));
                if (!sym_path && ray_str_len(a) > 0) sym_long = (int64_t)ray_str_len(a);
            }
        } else {
            return ray_error("domain", ".db.splayed.set: argument 4 must be an options dict, got %s",
                             a ? ray_type_name(a->type) : "null");
        }
    }
    /* options: compress (true/false), symfile ('shared/'column) and index
     * (true/false: false builds no automatic dictionary or chunk zone; an
     * index the column already carries is written as usual; true also keeps
     * a generation-2 dictionary absent leaves out for its size) and durable
     * (true/false: false takes the bulk path, no fsync) */
    ray_t* okeys = opts ? ray_dict_keys(opts) : NULL;
    for (int64_t i = 0; okeys && okeys->type == RAY_SYM && i < okeys->len; i++) {
        ray_t* k = ray_sym_vec_cell(okeys, i);
        bool known = k && ((ray_str_len(k) == 8 && memcmp(ray_str_ptr(k), "compress", 8) == 0) ||
                           (ray_str_len(k) == 7 && memcmp(ray_str_ptr(k), "symfile", 7) == 0) ||
                           (ray_str_len(k) == 5 && memcmp(ray_str_ptr(k), "index", 5) == 0) ||
                           (ray_str_len(k) == 7 && memcmp(ray_str_ptr(k), "durable", 7) == 0));
        if (!known)
            return ray_error("domain", "unknown option '%.*s' (compress, symfile, index and durable are accepted)",
                             k ? (int)ray_str_len(k) : 1, k ? ray_str_ptr(k) : "?");
    }
    ray_compress_t mode;
    ray_t* oerr = ray_compress_opt_parse(opts, false, &mode);
    if (oerr) return oerr;
    ray_symfile_t layout;
    oerr = ray_symfile_opt_parse(opts, &layout);
    if (oerr) return oerr;
    ray_index_opt_t index;
    oerr = ray_splay_index_opt_parse(opts, &index);
    if (oerr) return oerr;
    bool durable;
    oerr = ray_splay_durable_opt_parse(opts, &durable);
    if (oerr) return oerr;
    if (!sym_given) sym_path = splay_resolve_sym(dir, sym, sizeof(sym), true);
    /* A symfile per column has no shared symfile to name, and the segments
     * of a parted table resolve over its one root symfile: 'column takes
     * neither a symfile path nor a partition directory (whose convention
     * resolves to the parted root's symfile, not dir/.sym). */
    if (layout == RAY_SYMFILE_COLUMN) {
        char own[1024];
        size_t dlen = strlen(dir);
        while (dlen > 1 && dir[dlen - 1] == '/') dlen--;
        int on = snprintf(own, sizeof(own), "%.*s/.sym", (int)dlen, dir);
        bool partition = sym_path && on > 0 && (size_t)on < sizeof(own) && strcmp(own, sym_path) != 0;
        if (sym_given || partition)
            return ray_error("domain", sym_given
                ? ".db.splayed.set: a symfile path with symfile 'column"
                : ".db.splayed.set: symfile 'column for a partition of a parted table");
    }

    /* an over-long symfile path fails where the save would use it: a
     * table without SYM columns needs none and saves as before */
    if (sym_long && ray_splay_has_sym_cols(tbl))
        return ray_error("domain", ".db.splayed.set symfile path is empty or too long, got %lld bytes",
                         (long long)sym_long);

    (void)ray_col_limit_msg();   /* a stale reason from an earlier save */
    int over_which;
    int64_t over;
    (void)ray_splay_path_over(&over_which, &over);
    ray_err_t err = ray_splay_save_layout(tbl, dir, sym_path, mode, layout, index, durable);
    if (err != RAY_OK && ray_splay_path_over(&over_which, &over))
        return path_over_error(".db.splayed.set", over_which,
                               over_which ? sym_path : dir,
                               over);
    if (err == RAY_ERR_LIMIT) {
        const char* why = ray_col_limit_msg();
        if (why) return ray_error("limit", "%s", why);
    }
    /* the save answers a code only, and its cleanup makes calls after the
     * failing one: the reason is what the code says, never errno (#1886) */
    if (err != RAY_OK)
        return ray_error(ray_err_code_str(err), ".db.splayed.set \"%s\": the save failed (%s)",
                         EPATH(dir), ray_err_code_str(err));

    ray_retain(tbl);
    return tbl;
}

/* (.db.splayed.append "dir" table), (... "sym_path"), (... opts), (... "sym_path" opts):
 * the table's rows appended to the splayed table in dir (#1182) */
ray_t* ray_append_splayed_fn(ray_t** args, int64_t n) {
    if (n < 2 || n > 4)
        return ray_error("domain", ".db.splayed.append expects 2 to 4 arguments, got %lld", (long long)n);

    char dir[1024];
    if (!str_to_cpath(args[0], dir, sizeof(dir)))
        return path_arg_error(".db.splayed.append", "a string dir path", args[0]);

    ray_t* tbl = args[1];
    if (!tbl || tbl->type != RAY_TABLE)
        return ray_error("type", ".db.splayed.append expects a table, got %s", ray_type_name(tbl->type));

    char sym[1024];
    const char* sym_path = NULL;
    ray_t* opts = NULL;
    bool sym_given = false;
    for (int64_t i = 2; i < n; i++) {
        ray_t* a = args[i];
        if (a && a->type == RAY_DICT) {
            if (opts) return ray_error("domain", ".db.splayed.append: a second options dict");
            opts = a;
        } else if (i == 2 && a && a->type == -RAY_STR) {
            sym_given = true;
            sym_path = str_to_cpath(a, sym, sizeof(sym));
            if (!sym_path)
                return ray_error("domain", ".db.splayed.append: an empty or over-long symfile path");
        } else {
            return ray_error("type", ".db.splayed.append: argument %lld must be %s, got %s",
                             (long long)(i + 1), i == 2 ? "a symfile path or an options dict"
                                                       : "an options dict",
                             a ? ray_type_name(a->type) : "null");
        }
    }
    /* options: index and durable, as .db.splayed.set takes them; an append
     * keeps each column's generation and the target's symfile layout, so
     * compress and symfile are not taken; keys must be symbols, an empty
     * dict whatever its key type takes the defaults (#2887) */
    ray_t* okeys = opts ? ray_dict_keys(opts) : NULL;
    if (okeys && okeys->len > 0 && okeys->type != RAY_SYM)
        return ray_error("domain", ".db.splayed.append: option keys must be symbols, got %s",
                         ray_type_name(okeys->type));
    for (int64_t i = 0; okeys && okeys->type == RAY_SYM && i < okeys->len; i++) {
        ray_t* k = ray_sym_vec_cell(okeys, i);
        bool known = k && ((ray_str_len(k) == 5 && memcmp(ray_str_ptr(k), "index", 5) == 0) ||
                           (ray_str_len(k) == 7 && memcmp(ray_str_ptr(k), "durable", 7) == 0));
        if (!known)
            return ray_error("domain", "unknown option '%.*s' (index and durable are accepted)",
                             k ? (int)ray_str_len(k) : 1, k ? ray_str_ptr(k) : "?");
    }
    ray_index_opt_t index;
    ray_t* oerr = ray_splay_index_opt_parse(opts, &index);
    if (oerr) return oerr;
    bool durable;
    oerr = ray_splay_durable_opt_parse(opts, &durable);
    if (oerr) return oerr;
    if (!sym_given) sym_path = splay_resolve_sym(dir, sym, sizeof(sym), true);

    int over_which;
    int64_t over;
    (void)ray_splay_path_over(&over_which, &over);
    ray_t* err = ray_splay_append(tbl, dir, sym_path, sym_given, index, durable);
    if (err && ray_splay_path_over(&over_which, &over)) {
        ray_error_free(err);
        return path_over_error(".db.splayed.append", over_which,
                               over_which ? sym_path : dir,
                               over);
    }
    if (err) return err;
    ray_retain(tbl);
    return tbl;
}

/* (.db.splayed.get "dir") or (.db.splayed.get "dir" "sym_path") */
ray_t* ray_get_splayed_fn(ray_t** args, int64_t n) {
    if (n < 1 || n > 2)
        return ray_error("domain", ".db.splayed.get expects 1 or 2 arguments, got %lld", (long long)n);

    char dir[1024];
    if (!str_to_cpath(args[0], dir, sizeof(dir)))
        return path_arg_error(".db.splayed.get", "a string dir path", args[0]);

    char sym[1024];
    const char* sym_path = NULL;
    int64_t sym_long = 0;   /* an explicit symfile path too long to hold */
    if (n == 2 && args[1] && args[1]->type == -RAY_STR) {
        sym_path = str_to_cpath(args[1], sym, sizeof(sym));
        if (!sym_path && ray_str_len(args[1]) > 0) sym_long = (int64_t)ray_str_len(args[1]);
    } else {
        sym_path = splay_resolve_sym(dir, sym, sizeof(sym), false);
    }

    /* sym_path == NULL: no symfile resolvable (no explicit arg, no
     * dir/sym, no partition root/sym).  The load layer raises the loud
     * "sym" error if the table actually has SYM columns; symbol-free
     * tables load fine without one.  An over-long explicit path is that
     * case too, reported as the path it is (#2588). */
    ray_t* r = ray_read_splayed(dir, sym_path);
    if (sym_long && r && RAY_IS_ERR(r) && strcmp(ray_err_code(r), "sym") == 0) {
        ray_error_free(r);
        return ray_error("domain", ".db.splayed.get symfile path is empty or too long, got %lld bytes",
                         (long long)sym_long);
    }
    return r;
}

/* (.db.parted.get "db_root" `table_name) -- load partitioned table */
ray_t* ray_get_parted_fn(ray_t** args, int64_t n) {
    if (n != 2)
        return ray_error("domain", ".db.parted.get expects 2 arguments, got %lld", (long long)n);

    char root[1024];
    if (!str_to_cpath(args[0], root, sizeof(root)))
        return path_arg_error(".db.parted.get", "a string db root path", args[0]);

    /* Table name as symbol atom */
    if (!args[1] || args[1]->type != -RAY_SYM)
        return ray_error("type", ".db.parted.get expects a sym table name, got %s", ray_type_name(args[1]->type));
    ray_t* name_atom = ray_sym_str(args[1]->i64);
    if (!name_atom) return ray_error("name", ".db.parted.get: the table name symbol has no text");

    char name[256];
    size_t nlen = ray_str_len(name_atom);
    if (nlen == 0 || nlen >= sizeof(name))
        return ray_error("domain", ".db.parted.get table name length out of range, got %lld", (long long)nlen);
    memcpy(name, ray_str_ptr(name_atom), nlen);
    name[nlen] = '\0';

    return ray_read_parted(root, name);
}

/* (.db.parted.tables "db_root") → sym vector of table names available under
 * the root, suitable for passing to .db.parted.get. */
ray_t* ray_get_parted_tables_fn(ray_t** args, int64_t n) {
    if (n != 1)
        return ray_error("domain", ".db.parted.tables expects 1 argument, got %lld", (long long)n);

    char root[1024];
    if (!str_to_cpath(args[0], root, sizeof(root)))
        return path_arg_error(".db.parted.tables", "a string db root path", args[0]);

    return ray_parted_tables(root);
}

/* (.db.parted.fill "db_root") → sym vector of partition names that were
 * filled.  Writes an empty copy of every table into the partitions that lack
 * it (schema from the most recent partition with it). */
ray_t* ray_fill_parted_fn(ray_t** args, int64_t n) {
    if (n != 1)
        return ray_error("domain", ".db.parted.fill expects 1 argument, got %lld", (long long)n);

    char root[1024];
    if (!str_to_cpath(args[0], root, sizeof(root)))
        return path_arg_error(".db.parted.fill", "a string db root path", args[0]);

    return ray_parted_fill(root);
}

/* (.db.parted.append "root" 'table key rows), (... opts): rows appended to
 * the partition `key` of a parted table on disk (#2797).  opts: index and
 * durable, as .db.splayed.append takes them. */
ray_t* ray_append_parted_fn(ray_t** args, int64_t n) {
    if (n < 4 || n > 5)
        return ray_error("domain", ".db.parted.append expects 4 or 5 arguments, got %lld", (long long)n);

    char root[1024];
    if (!str_to_cpath(args[0], root, sizeof(root)))
        return path_arg_error(".db.parted.append", "a string db root path", args[0]);

    if (!args[1] || args[1]->type != -RAY_SYM)
        return ray_error("type", ".db.parted.append expects a sym table name, got %s",
                         args[1] ? ray_type_name(args[1]->type) : "null");
    ray_t* name_atom = ray_sym_str(args[1]->i64);
    if (!name_atom) return ray_error("name", ".db.parted.append: the table name symbol has no text");
    char name[256];
    size_t nlen = ray_str_len(name_atom);
    if (nlen == 0 || nlen >= sizeof(name))
        return ray_error("domain", ".db.parted.append table name length out of range, got %lld", (long long)nlen);
    memcpy(name, ray_str_ptr(name_atom), nlen);
    name[nlen] = '\0';

    ray_t* rows = args[3];
    if (!rows || rows->type != RAY_TABLE)
        return ray_error("type", ".db.parted.append expects a table of rows, got %s",
                         rows ? ray_type_name(rows->type) : "null");

    ray_t* opts = NULL;
    if (n == 5) {
        if (!args[4] || args[4]->type != RAY_DICT)
            return ray_error("type", ".db.parted.append: argument 5 must be an options dict, got %s",
                             args[4] ? ray_type_name(args[4]->type) : "null");
        opts = args[4];
    }
    ray_t* okeys = opts ? ray_dict_keys(opts) : NULL;
    /* Options are named by symbols; a nonempty dict keyed otherwise (e.g.
     * (dict [1] [2])) names no option and is refused before any write.  An
     * empty dict means no options, whatever its key type. */
    if (okeys && okeys->type != RAY_SYM && okeys->len > 0)
        return ray_error("domain", ".db.parted.append: option keys must be symbols (index and durable are accepted), got %s",
                         ray_type_name(okeys->type));
    for (int64_t i = 0; okeys && okeys->type == RAY_SYM && i < okeys->len; i++) {
        ray_t* k = ray_sym_vec_cell(okeys, i);
        bool known = k && ((ray_str_len(k) == 5 && memcmp(ray_str_ptr(k), "index", 5) == 0) ||
                           (ray_str_len(k) == 7 && memcmp(ray_str_ptr(k), "durable", 7) == 0));
        if (!known)
            return ray_error("domain", "unknown option '%.*s' (index and durable are accepted)",
                             k ? (int)ray_str_len(k) : 1, k ? ray_str_ptr(k) : "?");
    }
    ray_index_opt_t index;
    ray_t* oerr = ray_splay_index_opt_parse(opts, &index);
    if (oerr) return oerr;
    bool durable;
    oerr = ray_splay_durable_opt_parse(opts, &durable);
    if (oerr) return oerr;

    ray_t* err = ray_parted_append(root, name, args[2], rows, index, durable);
    if (err) return err;
    ray_retain(rows);
    return rows;
}

/* stat/dirent used by the .fs.* filesystem metadata builtins below. */
#include <sys/stat.h>
#include <dirent.h>

/* ══════════════════════════════════════════
 * Filesystem metadata: .fs.size / .fs.list
 *
 * Issue #36 asked for size + existence + listing primitives.  We
 * keep just two — `.fs.size` and `.fs.list` — because every other
 * predicate (exists, is-file, is-dir) is reachable either via
 * try-on-error against these or via the existing shell fallback
 * (`(.sys.cmd "test -e p")` etc.).  Both errors are flagged "io"
 * so a user wrapping the call in `try` can distinguish missing /
 * wrong-kind from a domain mistake without introspecting the
 * message.
 * ══════════════════════════════════════════ */

/* (.fs.size "path") → i64 file size in bytes.  Errors with "io"
 * when the path doesn't exist or names a directory — `try` it if
 * the caller wants those treated as "not a file" rather than a
 * hard error. */
ray_t* ray_fs_size_fn(ray_t* x) {
    if (!ray_is_atom(x) || x->type != -RAY_STR)
        return ray_error("type", ".fs.size expects a string path");
    char path[1024];
    /* x is already a STR atom here; str_to_cpath fails only when the path
     * is empty or exceeds the buffer — a domain/range issue, not a type
     * mismatch (old code: "type" → "domain"). */
    if (!str_to_cpath(x, path, sizeof(path)))
        return ray_error("domain", ".fs.size path is empty or too long, got %lld bytes", (long long)ray_str_len(x));

    struct stat st;
    if (stat(path, &st) != 0)
        return ray_error("io", "%s: %s", path, strerror(errno));
    if (S_ISDIR(st.st_mode))
        return ray_error("io", "%s: is a directory", path);
    return ray_i64((int64_t)st.st_size);
}

/* qsort comparator for sorting directory entries by name.  Filesystem
 * order from readdir is implementation-defined; sorting gives stable
 * output for tests and predictable iteration in user code. */
static int dir_entry_cmp(const void* a, const void* b) {
    const char* sa = *(const char* const*)a;
    const char* sb = *(const char* const*)b;
    return strcmp(sa, sb);
}

/* (.fs.list "path") → sym vec of entries, sorted, with `.` and `..`
 * filtered out.  Errors with "io" if the path isn't a directory or
 * doesn't exist — caller can use that as a file/dir discriminator
 * via `try` when they don't want to shell out for the predicate. */
ray_t* ray_fs_list_fn(ray_t* x) {
    if (!ray_is_atom(x) || x->type != -RAY_STR)
        return ray_error("type", ".fs.list expects a string path");
    char path[1024];
    /* x is already a STR atom here; str_to_cpath fails only when the path
     * is empty or exceeds the buffer — a domain/range issue, not a type
     * mismatch (old code: "type" → "domain"). */
    if (!str_to_cpath(x, path, sizeof(path)))
        return ray_error("domain", ".fs.list path is empty or too long, got %lld bytes", (long long)ray_str_len(x));

    DIR* d = opendir(path);
    if (!d) return ray_error("io", "%s: %s", path, strerror(errno));

    /* Collect names into a sys-allocator string array; capacity grows
     * geometrically so big directories don't quadratic-realloc.  Uses
     * ray_sys_alloc/realloc/strdup/free (NOT libc) per project policy —
     * mirrors the collect_part_dirs idiom in src/store/part.c. */
    char** names = NULL;
    int64_t count = 0;
    int64_t cap = 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.' &&
            (ent->d_name[1] == '\0' || (ent->d_name[1] == '.' && ent->d_name[2] == '\0')))
            continue;
        if (count >= cap) {
            int64_t new_cap = cap == 0 ? 16 : cap * 2;
            char** tmp = (char**)ray_sys_realloc(names, (size_t)new_cap * sizeof(char*));
            if (!tmp) {
                closedir(d);
                for (int64_t i = 0; i < count; i++) ray_sys_free(names[i]);
                ray_sys_free(names);
                return ray_error("oom", NULL);
            }
            names = tmp;
            cap = new_cap;
        }
        char* dup = ray_sys_strdup(ent->d_name);
        if (!dup) {
            closedir(d);
            for (int64_t i = 0; i < count; i++) ray_sys_free(names[i]);
            ray_sys_free(names);
            return ray_error("oom", NULL);
        }
        names[count++] = dup;
    }
    closedir(d);

    /* qsort(NULL, 0, ...) is undefined behaviour per C11 §7.22.5.2/2
     * even when nmemb == 0 (UBSan flags it via qsort's nonnull attr).
     * Skip the call when the directory was empty — an empty array is
     * already sorted. */
    if (count > 0)
        qsort(names, (size_t)count, sizeof(char*), dir_entry_cmp);

    ray_t* result = ray_vec_new(RAY_SYM, count);
    if (!result || RAY_IS_ERR(result)) {
        for (int64_t i = 0; i < count; i++) ray_sys_free(names[i]);
        ray_sys_free(names);
        return result ? result : ray_error("oom", NULL);
    }
    result->len = count;
    int64_t* out = (int64_t*)ray_data(result);
    for (int64_t i = 0; i < count; i++) {
        out[i] = ray_sym_intern(names[i], strlen(names[i]));
        ray_sys_free(names[i]);
    }
    ray_sys_free(names);
    return result;
}

static int64_t ray_os_pid(void);   /* defined with the .sys.info helpers */

/* Eight bytes of OS entropy.  False when no source answered, which the
 * caller treats as "fold in less", never as "seed with a constant". */
static bool guid_os_entropy(uint64_t* out) {
#if defined(RAY_OS_WINDOWS)
    (void)out;
    return false;   /* covered by the process/time material below */
#else
    FILE* f = fopen("/dev/urandom", "rb");
    if (!f) return false;
    size_t got = fread(out, 1, sizeof(*out), f);
    fclose(f);
    return got == sizeof(*out);
#endif
}

/* Seed for one thread's GUID stream.
 *
 * This used to come from rand(), on the stated assumption that "rand() is
 * itself seeded by the runtime".  Nothing in the tree has ever called
 * srand(), so rand() ran from libc's default seed of 1 and every process
 * produced the same GUID sequence — the reporter's first value on their
 * machine and build was byte-identical to ours (#571).  Uniqueness is the
 * one property the type exists to provide, and the failure was silent:
 * the values are well-formed and carry the correct version-4 nibble.
 *
 * Seeded from the OS independently of rand(), so rand()'s determinism —
 * which is defensible, and which reproducible tests rely on — is left
 * exactly as it was.  Process id, a high-resolution clock and a stack
 * address are always folded in, so even a platform or a chroot where the
 * entropy source cannot be reached still cannot hand two processes, or
 * two threads, the same stream. */
static uint64_t guid_seed(void) {
    uint64_t s = 0;
    if (!guid_os_entropy(&s)) s = 0;

    s ^= (uint64_t)ray_os_pid() * 0x9E3779B97F4A7C15ULL;
    s ^= (uint64_t)(uintptr_t)&s;
#if defined(RAY_OS_WINDOWS)
    LARGE_INTEGER cnt;
    QueryPerformanceCounter(&cnt);
    s ^= (uint64_t)cnt.QuadPart * 0xBF58476D1CE4E5B9ULL;
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    s ^= ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        s ^= ((uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec) * 0xBF58476D1CE4E5B9ULL;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0)
        s ^= (uint64_t)ts.tv_sec * 0x94D049BB133111EBULL ^ (uint64_t)ts.tv_nsec;
#endif

    /* splitmix64 finaliser: the folded material is structured (a small pid,
     * a slow-moving clock), and xorshift64* needs its state well mixed or
     * the first few outputs stay correlated with it. */
    s ^= s >> 30; s *= 0xBF58476D1CE4E5B9ULL;
    s ^= s >> 27; s *= 0x94D049BB133111EBULL;
    s ^= s >> 31;
    return s ? s : 0x9E3779B97F4A7C15ULL;
}

/* xorshift64* — ~1ns per 64-bit word, vs rand()'s ~10ns for 1 byte.
 * Per-thread state seeded once from guid_seed().  v4 UUID quality only
 * requires the version and variant nibbles to be correct; the remaining
 * 122 bits are pseudo-random and xorshift64* is more than sufficient. */
static __thread uint64_t guid_rng_state = 0;

static inline uint64_t guid_rng_next(void) {
    uint64_t x = guid_rng_state;
    if (RAY_UNLIKELY(x == 0)) x = guid_seed();
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    guid_rng_state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

/* (guid n) -> generate n random GUIDs as GUID vector.
 * v4 UUID format: 122 random bits + 4 version-bits (0100) + 2 variant-bits (10). */
ray_t* ray_guid_fn(ray_t* n_arg) {
    if (!n_arg || !ray_is_atom(n_arg) ||
        (n_arg->type != -RAY_I64 && n_arg->type != -RAY_I32 &&
         n_arg->type != -RAY_I16 && n_arg->type != -RAY_U8))
        return ray_error("type", "guid expects an integer count, got %s",
                         n_arg ? ray_type_name(n_arg->type) : "null");
    int64_t n = as_i64(n_arg);
    if (n < 0) return ray_error("domain", "guid count must be non-negative, got %lld", (long long)n);
    ray_t* result = ray_vec_new(RAY_GUID, n);
    if (RAY_IS_ERR(result)) return result;
    result->len = n;
    uint8_t* data = (uint8_t*)ray_data(result);
    /* Two 64-bit RNG calls per UUID give 16 random bytes; then we just
     * stamp the version/variant nibbles. */
    for (int64_t i = 0; i < n; i++) {
        uint64_t lo = guid_rng_next();
        uint64_t hi = guid_rng_next();
        memcpy(data + i * 16, &lo, 8);
        memcpy(data + i * 16 + 8, &hi, 8);
        data[i * 16 + 6] = (data[i * 16 + 6] & 0x0F) | 0x40;  /* version 4 */
        data[i * 16 + 8] = (data[i * 16 + 8] & 0x3F) | 0x80;  /* variant 10 */
    }
    return result;
}

/* ══════════════════════════════════════════
 * Eval, parse, print, system, env builtins
 * ══════════════════════════════════════════ */

_Thread_local int32_t ray_eval_text_depth;
_Thread_local int64_t ray_eval_head_sym = -1;

/* (eval expr) -- evaluate a parsed expression */
ray_t* ray_eval_builtin_fn(ray_t* x) {
    /* the text reads names given at run time: a narrow window binds every
     * local first (#2757) */
    ray_env_widen_windows();
    int32_t saved = ray_eval_text_depth;
    /* Only a query running now can lend the text a column (#3184); with
     * none, lookups in the text take the ordinary walk. */
    ray_eval_text_depth = g_active_query_table ? ray_env_scope_depth() : 0;
    ray_t* result = ray_eval(x);
    ray_eval_text_depth = saved;
    return result;
}

/* (parse str) -- parse a string into an AST */
ray_t* ray_parse_builtin_fn(ray_t* x) {
    if (x->type != -RAY_STR) return ray_error("type", "parse expects a string");
    const char* src = ray_str_ptr(x);
    if (!src) return ray_error("domain", "parse: empty or invalid source string");
    ray_t* parsed = ray_parse(src);
    return parsed ? parsed : ray_error("parse", "parse: no result at byte 0");
}

/* (print val) -- print without newline, return the value */
/* print moved to builtins.c alongside println/show */

/* (meta x) -- return metadata about an object as a dict */
ray_t* ray_meta_fn(ray_t* x) {
    /* x is NULL here, so no ->type to report. */
    if (!x) return ray_error("type", "meta expects a value");

    const char* tname = ray_type_name(x->type);
    int64_t type_sym = ray_sym_intern("type", 4);
    int64_t type_id  = ray_sym_intern(tname, strlen(tname));

    /* Build keys SYM vec + vals LIST. */
    int64_t cap = ray_is_atom(x) ? 1 : 2;
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, cap);
    if (RAY_IS_ERR(keys)) return keys;
    ray_t* vals = ray_list_new(cap);
    if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }

    keys = ray_vec_append_take(keys, &type_sym);
    if (RAY_IS_ERR(keys)) { ray_release(vals); return keys; }
    ray_t* tv = ray_sym(type_id);
    if (!tv || RAY_IS_ERR(tv)) { ray_release(keys); ray_release(vals); return tv ? tv : ray_error("oom", NULL); }   /* never an error as the type (#1864) */
    vals = ray_list_append_take(vals, tv);
    ray_release(tv);
    if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }

    if (!ray_is_atom(x)) {
        int64_t len_sym = ray_sym_intern("len", 3);
        keys = ray_vec_append_take(keys, &len_sym);
        if (RAY_IS_ERR(keys)) { ray_release(vals); return keys; }
        int64_t row_count;
        if (x->type == RAY_DICT)       row_count = ray_dict_len(x);
        else if (x->type == RAY_TABLE) row_count = ray_table_ncols(x);
        else                            row_count = x->len;
        ray_t* lv = make_i64(row_count);
        if (!lv || RAY_IS_ERR(lv)) { ray_release(keys); ray_release(vals); return lv ? lv : ray_error("oom", NULL); }   /* never an error as the length */
        vals = ray_list_append_take(vals, lv);
        ray_release(lv);
        if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }
    }

    return ray_dict_new(keys, vals);
}

/* Object-graph size -------------------------------------------------------
 *
 * `.mem.objsize` reports the logical bytes retained by a Rayfall value:
 * every reachable ray_t header and its live payload, with shared children
 * counted once.  It deliberately does not report buddy-block slack, global
 * symbol dictionaries, or opaque native handles (graphs/HNSW/lazy plans).
 * That makes the result stable across allocator tuning and useful for
 * inspecting materialised query results.
 *
 * The traversal is iterative and pointer-deduplicated.  Besides preventing
 * double-counting shared table columns, the visited set makes it safe for any
 * future compound object that introduces a cycle. */
typedef struct {
    ray_t** stack;
    size_t  stack_len;
    size_t  stack_cap;
    ray_t** seen;
    size_t  seen_count;
    size_t  seen_cap;
} ray_objsize_walk_t;

static uint64_t objsize_ptr_hash(const ray_t* p) {
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 33;
    x *= UINT64_C(0xff51afd7ed558ccd);
    x ^= x >> 33;
    x *= UINT64_C(0xc4ceb9fe1a85ec53);
    return x ^ (x >> 33);
}

static bool objsize_stack_push(ray_objsize_walk_t* w, ray_t* child) {
    if (!child || RAY_IS_ERR(child)) return true;
    if (w->stack_len == w->stack_cap) {
        size_t cap = w->stack_cap ? w->stack_cap * 2 : 64;
        if (cap < w->stack_cap || cap > SIZE_MAX / sizeof(ray_t*)) return false;
        ray_t** grown = (ray_t**)ray_sys_realloc(w->stack, cap * sizeof(ray_t*));
        if (!grown) return false;
        w->stack = grown;
        w->stack_cap = cap;
    }
    w->stack[w->stack_len++] = child;
    return true;
}

static bool objsize_seen_grow(ray_objsize_walk_t* w) {
    size_t cap = w->seen_cap ? w->seen_cap * 2 : 128;
    if (cap < w->seen_cap || cap > SIZE_MAX / sizeof(ray_t*)) return false;
    ray_t** grown = (ray_t**)ray_sys_alloc(cap * sizeof(ray_t*));
    if (!grown) return false;
    memset(grown, 0, cap * sizeof(ray_t*));

    if (w->seen) {
        size_t mask = cap - 1;
        for (size_t i = 0; i < w->seen_cap; i++) {
            ray_t* p = w->seen[i];
            if (!p) continue;
            size_t slot = (size_t)objsize_ptr_hash(p) & mask;
            while (grown[slot]) slot = (slot + 1) & mask;
            grown[slot] = p;
        }
        ray_sys_free(w->seen);
    }
    w->seen = grown;
    w->seen_cap = cap;
    return true;
}

/* Returns true when p was newly inserted, false when already seen.  OOM is
 * reported separately through *ok so a duplicate is not confused with an
 * allocation failure. */
static bool objsize_seen_insert(ray_objsize_walk_t* w, ray_t* p, bool* ok) {
    if (!w->seen_cap || (w->seen_count + 1) * 10 >= w->seen_cap * 7) {
        if (!objsize_seen_grow(w)) { *ok = false; return false; }
    }
    size_t mask = w->seen_cap - 1;
    size_t slot = (size_t)objsize_ptr_hash(p) & mask;
    while (w->seen[slot]) {
        if (w->seen[slot] == p) return false;
        slot = (slot + 1) & mask;
    }
    w->seen[slot] = p;
    w->seen_count++;
    return true;
}

static size_t objsize_shallow(ray_t* v) {
    if (v->attrs & RAY_ATTR_SLICE) return sizeof(ray_t);
    if (v->type == RAY_LAMBDA)
        return sizeof(ray_t) + LAMBDA_SLOTS * sizeof(ray_t*);
    if (v->type == RAY_INDEX)
        return sizeof(ray_t) + sizeof(ray_index_t);
    if (RAY_IS_PARTED(v->type))
        return sizeof(ray_t) + (v->len > 0 ? (size_t)v->len * sizeof(ray_t*) : 0);
    if (v->type == RAY_MAPCOMMON)
        return sizeof(ray_t) + 2 * sizeof(ray_t*);
    return ray_block_size(v);
}

static bool objsize_push_index_children(ray_objsize_walk_t* w, ray_index_t* ix) {
#define OBJSIZE_PUSH(child) do { if (!objsize_stack_push(w, (child))) return false; } while (0)
    switch ((ray_idx_kind_t)ix->kind) {
    case RAY_IDX_UKEY:       OBJSIZE_PUSH(ix->u.ukey.slots); break;
    case RAY_IDX_HASH:
        OBJSIZE_PUSH(ix->u.hash.table); OBJSIZE_PUSH(ix->u.hash.gkeys);
        OBJSIZE_PUSH(ix->u.hash.offs);  OBJSIZE_PUSH(ix->u.hash.rows);
        if (ray_index_hash_delta(ix)) OBJSIZE_PUSH(ray_index_hash_delta(ix));
        break;
    case RAY_IDX_SORT:       OBJSIZE_PUSH(ix->u.sort.perm); break;
    case RAY_IDX_BLOOM:      OBJSIZE_PUSH(ix->u.bloom.bits); break;
    case RAY_IDX_CHUNK_ZONE:
        OBJSIZE_PUSH(ix->u.chunk_zone.mins);
        OBJSIZE_PUSH(ix->u.chunk_zone.maxs);
        OBJSIZE_PUSH(ix->u.chunk_zone.null_bits);
        OBJSIZE_PUSH(ix->u.chunk_zone.aggs);
        break;
    case RAY_IDX_PART:
        OBJSIZE_PUSH(ix->u.part.keys); OBJSIZE_PUSH(ix->u.part.starts);
        OBJSIZE_PUSH(ix->u.part.lens);
        break;
    case RAY_IDX_DICT:
        OBJSIZE_PUSH(ix->u.dict.codes); OBJSIZE_PUSH(ix->u.dict.first_occ);
        break;
    case RAY_IDX_ZONE:
    case RAY_IDX_NONE:
        break;
    }
#undef OBJSIZE_PUSH
    return true;
}

static bool objsize_push_children(ray_objsize_walk_t* w, ray_t* v) {
#define OBJSIZE_PUSH(child) do { if (!objsize_stack_push(w, (child))) return false; } while (0)
    if (v->type == RAY_LAMBDA) {
        ray_t** slots = (ray_t**)ray_data(v);
        for (int i = 0; i < 4; i++) OBJSIZE_PUSH(slots[i]);
        OBJSIZE_PUSH(LAMBDA_NFO(v));
        OBJSIZE_PUSH(LAMBDA_DBG(v));
        OBJSIZE_PUSH(LAMBDA_CLOSURE(v));
        OBJSIZE_PUSH(LAMBDA_CAPROWS(v));
        return true;
    }
    if (ray_is_atom(v)) {
        if (v->type == -RAY_GUID && v->obj) OBJSIZE_PUSH(v->obj);
        if (v->type == -RAY_STR &&
            !((v->slen >= 1 && v->slen <= 7) || (v->slen == 0 && !v->obj)))
            OBJSIZE_PUSH(v->obj);
        return true;
    }
    if (v->type == RAY_ENCCOL) {          /* the decoded cache (and its index), the parted wrapper, the rows a take: kept */
        ray_t* kids[3];
        int nk = ray_enccol_children(v, kids);
        for (int i = 0; i < nk; i++) OBJSIZE_PUSH(kids[i]);
        return true;
    }
    if (v->attrs & RAY_ATTR_SLICE) {
        OBJSIZE_PUSH(v->slice_parent);
        return true;
    }
    if (v->type == RAY_INDEX)
        return objsize_push_index_children(w, ray_index_payload(v));
    if (v->attrs & RAY_ATTR_HAS_INDEX) {
        OBJSIZE_PUSH(v->index);
        /* An indexed STR vector still owns its external character pool in
         * aux bytes 8..15; the index pointer only occupies bytes 0..7. */
        if (v->type == RAY_STR && v->str_pool)
            OBJSIZE_PUSH(v->str_pool);
        /* A TABLE carries the keyed-upsert map here, but its schema and
         * columns are still its own children: returning now would report a
         * mapped table as nothing but its map.  Fall through to the arm
         * below.  Only a vector has nothing further to walk. */
        if (v->type != RAY_TABLE) return true;
    }
    if (v->type == RAY_STR && v->str_pool)
        OBJSIZE_PUSH(v->str_pool);
    if (RAY_IS_PARTED(v->type)) {
        ray_t** segs = (ray_t**)ray_data(v);
        for (int64_t i = 0; i < v->len; i++) OBJSIZE_PUSH(segs[i]);
        return true;
    }
    if (v->type == RAY_MAPCOMMON || v->type == RAY_TABLE || v->type == RAY_DICT) {
        ray_t** slots = (ray_t**)ray_data(v);
        OBJSIZE_PUSH(slots[0]);
        OBJSIZE_PUSH(slots[1]);   /* plain-table */
        return true;
    }
    if (v->type == RAY_LIST) {
        ray_t** elems = (ray_t**)ray_data(v);
        for (int64_t i = 0; i < v->len; i++) OBJSIZE_PUSH(elems[i]);
    }
#undef OBJSIZE_PUSH
    return true;
}

ray_t* ray_mem_objsize_fn(ray_t* root) {
    if (!root) return ray_error("type", "objsize expects a value");
    ray_objsize_walk_t w = {0};
    if (!objsize_stack_push(&w, root)) return ray_error("oom", NULL);

    uint64_t total = 0;
    bool ok = true;
    while (w.stack_len && ok) {
        ray_t* v = w.stack[--w.stack_len];
        if (!objsize_seen_insert(&w, v, &ok)) continue;
        size_t shallow = objsize_shallow(v);
        if (UINT64_MAX - total < shallow) { ok = false; break; }
        total += shallow;
        if (!objsize_push_children(&w, v)) ok = false;
    }
    ray_sys_free(w.stack);
    ray_sys_free(w.seen);
    if (!ok) return ray_error("oom", "objsize traversal overflow or allocation failure");
    if (total > INT64_MAX) return ray_error("limit", "objsize exceeds I64 range");
    return ray_i64((int64_t)total);
}

/* (.mem.ts expr) — evaluate one expression under a process-wide allocation
 * trace and return a named measurement dictionary.  SPECIAL_FORM: expr is
 * deliberately not pre-evaluated.  Result sizing and dictionary construction
 * happen after both clocks stop, so they do not contaminate the measured
 * expression. */
ray_t* ray_mem_ts_fn(ray_t** args, int64_t n) {
    if (n != 1)
        return ray_error("arity", ".mem.ts expects 1 argument, got %lld",
                         (long long)n);
    if (!ray_mem_trace_begin())
        return ray_error("state", ".mem.ts measurement already active");

    ray_query_measure_t measure;
    ray_query_measure_begin(&measure);
    ray_t* result = ray_eval(args[0]);
    /* Force a lazy result inside the measured scope so the time, worker and
     * allocation figures cover the computation, not just graph construction
     * (#856).  Consumes the handle; yields an owned value or an error. */
    if (ray_is_lazy(result)) result = ray_lazy_materialize(result);
    ray_query_metrics_t metrics;
    ray_query_measure_end(&measure, &metrics);

    ray_mem_trace_t mt;
    ray_mem_trace_end(&mt);

    if (!result) return ray_error("state", ".mem.ts expression returned no value");
    if (RAY_IS_ERR(result)) return result;

    ray_t* result_size = ray_mem_objsize_fn(result);
    if (!result_size || RAY_IS_ERR(result_size)) {
        ray_release(result);
        return result_size ? result_size : ray_error("oom", NULL);
    }

    enum { MEM_TS_FIELDS = 13 };
    static const char* names[MEM_TS_FIELDS] = {
        "result", "time-ns", "memory-bytes", "allocated-bytes", "freed-bytes",
        "net-bytes", "peak-live-bytes", "result-bytes", "alloc-count",
        "free-count", "workers", "worker-busy-ns", "parallelism"
    };
    static const uint8_t name_lens[MEM_TS_FIELDS] = {
        6, 7, 12, 15, 11, 9, 15, 12, 11, 10, 7, 14, 11
    };

    ray_t* items[MEM_TS_FIELDS] = {
        result,
        ray_i64(metrics.time_ns),
        ray_i64(metrics.memory_bytes),
        ray_i64((int64_t)mt.allocated_bytes),
        ray_i64((int64_t)mt.freed_bytes),
        ray_i64(mt.net_bytes),
        ray_i64((int64_t)mt.peak_live_bytes),
        result_size,
        ray_i64((int64_t)mt.alloc_count),
        ray_i64((int64_t)mt.free_count),
        ray_i64((int64_t)metrics.workers),
        ray_i64((int64_t)metrics.worker_busy_ns),
        ray_f64(metrics.parallelism)
    };
    for (int i = 0; i < MEM_TS_FIELDS; i++) {
        if (!items[i] || RAY_IS_ERR(items[i])) {
            ray_t* err = items[i] ? items[i] : ray_error("oom", NULL);
            for (int j = 0; j < MEM_TS_FIELDS; j++)
                if (j != i && items[j] && !RAY_IS_ERR(items[j])) ray_release(items[j]);
            return err;
        }
    }

    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, MEM_TS_FIELDS);
    ray_t* vals = ray_list_new(MEM_TS_FIELDS);
    if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals)) {
        ray_t* err = (!keys || RAY_IS_ERR(keys))
                   ? (keys ? keys : ray_error("oom", NULL))
                   : vals;
        if (keys && !RAY_IS_ERR(keys)) ray_release(keys);
        if (vals && !RAY_IS_ERR(vals)) ray_release(vals);
        for (int i = 0; i < MEM_TS_FIELDS; i++) ray_release(items[i]);
        return err;
    }

    for (int i = 0; i < MEM_TS_FIELDS; i++) {
        int64_t sid = ray_sym_intern(names[i], name_lens[i]);
        keys = ray_vec_append_take(keys, &sid);
        if (RAY_IS_ERR(keys)) {
            ray_release(vals);
            for (int j = i; j < MEM_TS_FIELDS; j++) ray_release(items[j]);
            return keys;
        }
        vals = ray_list_append_take(vals, items[i]);
        ray_release(items[i]);
        if (RAY_IS_ERR(vals)) {
            ray_release(keys);
            for (int j = i + 1; j < MEM_TS_FIELDS; j++) ray_release(items[j]);
            return vals;
        }
    }
    return ray_dict_new(keys, vals);
}

/* (.sys.gc [mode]) -- perform the allocator maintenance pass used by v1:
 * drain foreign frees, flush slab caches, coalesce blocks and release
 * reclaimable pages/pools.  Rayforce values are reference-counted, so this
 * is allocator GC rather than a tracing collector.  Mode 1 also runs the
 * idle decay's sweep now, due or not, and drains the direct-block cache
 * (ray_heap_release_now): best effort, it reaches only the heaps and pages
 * the sweep does; mode 0 is the same as none.  Returns 0: a count
 * of what went back would mislead, since a block the heap splits, merges or
 * takes back from a parked pool is released anew.  Variadic to allow
 * `(.sys.gc)`. */
ray_t* ray_gc_fn(ray_t** args, int64_t n) {
    if (n > 1) return ray_error("arity", ".sys.gc takes no argument or a mode, 0 or 1");
    bool now = false;
    if (n == 1) {
        if (args[0]->type != -RAY_I64)
            return ray_error("type", ".sys.gc: mode must be i64, got %s", ray_type_name(args[0]->type));
        if (args[0]->i64 != 0 && args[0]->i64 != 1)
            return ray_error("domain", ".sys.gc: mode must be 0 or 1, got %lld", (long long)args[0]->i64);
        now = args[0]->i64 == 1;
    }
    ray_heap_gc();
    /* Dead memory the heap keeps for reuse is not kept locked against swap. */
    ray_heap_unlock_idle();
    /* Same statement-boundary rules as the REPL: under memory pressure what
     * is free goes back now, and an explicit maintenance call is also a
     * chance to notice the process has gone quiet. */
    ray_heap_relieve();
    if (now) (void)ray_heap_release_now();
    else ray_heap_decay();
    return ray_i64(0);
}

/* (system cmd) -- run shell command, return exit code */
/* Both helpers exist only for the live .sys.exec path, which RAY_FUZZING
 * compiles out — guard them so the fuzz build does not trip
 * -Werror,-Wunused-function. */
#ifndef RAY_FUZZING
/* Read everything the child writes to stdout.  Grows geometrically rather
 * than sizing from any stat(), so output from a pipe — which has no size to
 * ask for — comes back whole (cf. #572). */
static ray_t* exec_capture(const char* cmd, int64_t* code_out) {
    FILE* fp = RAY_POPEN(cmd, "r");
    if (!fp) return ray_error("io", ".sys.exec: failed to start command: %s", strerror(errno));

    /* A command that never stops writing has no end to capture, exactly as an
     * endless file has no EOF to read (#572).  Same ceiling, same reason. */
    const int64_t budget = ray_unsized_read_budget();

    size_t cap = 4096, len = 0;
    char*  buf = (char*)ray_alloc_raw(cap);
    if (!buf) { RAY_PCLOSE(fp); return ray_error("oom", ".sys.exec: capture buffer"); }

    for (;;) {
        if (len == cap) {
            /* Peak during the grow is the old buffer plus the new one. */
            if (budget > 0 && (int64_t)cap * 3 > budget) {
                ray_free_raw(buf); RAY_PCLOSE(fp);
                return ray_error("io", ".sys.exec: output exceeds the readable budget of %lld bytes",
                                 (long long)budget);
            }
            char* nbuf = (char*)ray_realloc_raw(buf, cap * 2);
            if (!nbuf) { ray_free_raw(buf); RAY_PCLOSE(fp); return ray_error("oom", ".sys.exec: capture buffer"); }
            buf = nbuf; cap *= 2;
        }
        size_t got = fread(buf + len, 1, cap - len, fp);
        len += got;
        if (got == 0) {
            if (ferror(fp)) { ray_free_raw(buf); RAY_PCLOSE(fp); return ray_error("io", ".sys.exec: read failed"); }
            break;  /* EOF */
        }
    }

    int status = RAY_PCLOSE(fp);
    if (status == -1) { ray_free_raw(buf); return ray_error("io", ".sys.exec: command did not complete: %s", strerror(errno)); }
    *code_out = ray_shell_exit_code(status);

    ray_t* out = ray_str(buf, len);
    ray_free_raw(buf);
    return out;
}

#endif /* !RAY_FUZZING */

/* (.sys.exec cmd)      -> exit code
 * (.sys.exec cmd 'out) -> {code: <exit code> out: <stdout>}
 *
 * The capture reads to EOF on the child's stdout, and a backgrounded
 * grandchild inherits that pipe — so 'out waits for it too, not just for the
 * shell (#579).  Inherent to popen(3); the one-argument form does not have
 * it, and is the way to launch something that outlives the call.
 *
 * stderr is deliberately left on the process's own stderr: a shelled-out
 * command's diagnostics belong in the log, and merging them into the
 * captured value would corrupt anything parsing that value (#573). */
ray_t* ray_system_fn(ray_t** args, int64_t n) {
#ifdef RAY_FUZZING
    /* Shell escape — disabled under fuzzing so untrusted input can't run
     * arbitrary commands in the fuzzer process. */
    (void)args; (void)n;
    return ray_error("restricted", "shell disabled under fuzzing");
#else
    if (n != 1 && n != 2) return ray_error("domain", ".sys.exec expects 1 or 2 arguments");
    ray_t* x = args[0];
    if (x->type != -RAY_STR) return ray_error("type", "system expects a string");

    bool capture = false;
    if (n == 2) {
        ray_t* mode = args[1];
        if (mode->type != -RAY_SYM)
            return ray_error("type", ".sys.exec: second argument must be the symbol 'out");
        if (mode->i64 != ray_sym_intern("out", 3))
            return ray_error("domain", ".sys.exec: unknown mode, expected 'out");
        capture = true;
    }

    /* libc needs a NUL-terminated command; ray strings are not NUL-terminated
     * once pooled (len > RAY_STR_INLINE_MAX). */
    char  stackbuf[1024];
    char* heapbuf = NULL;
    int64_t clen  = ray_str_len(x);
    const char* raw = ray_str_ptr(x);
    if (!raw) return ray_error("domain", ".sys.exec: empty or invalid command string");
    char* cmd;
    if (clen < (int64_t)sizeof(stackbuf)) {
        cmd = stackbuf;
    } else {
        heapbuf = (char*)ray_alloc_raw((size_t)clen + 1);
        if (!heapbuf) return ray_error("oom", ".sys.exec: command buffer");
        cmd = heapbuf;
    }
    memcpy(cmd, raw, (size_t)clen);
    cmd[clen] = '\0';

    ray_t* result;
    if (!capture) {
        int rc = system(cmd);
        /* -1 means the shell could not be started at all.  Decoding it would
         * yield 128+127 = 255 — indistinguishable from a command that really
         * exited 255 — so report it the way the capture path reports its
         * equivalent pclose failure. */
        if (rc == -1) {
            if (heapbuf) ray_free_raw(heapbuf);
            return ray_error("io", ".sys.exec: failed to run command: %s", strerror(errno));
        }
        result = make_i64(ray_shell_exit_code(rc));
    } else {
        int64_t code = 0;
        ray_t* out = exec_capture(cmd, &code);
        if (RAY_IS_ERR(out)) {
            result = out;
        } else {
            ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 2);
            ray_t* vals = RAY_IS_ERR(keys) ? keys : ray_list_new(2);
            if (RAY_IS_ERR(keys) || RAY_IS_ERR(vals)) {
                if (!RAY_IS_ERR(keys)) ray_release(keys);
                ray_release(out);
                if (heapbuf) ray_free_raw(heapbuf);
                return RAY_IS_ERR(keys) ? keys : vals;
            }
            int64_t k1 = ray_sym_intern("code", 4);
            keys = ray_vec_append_take(keys, &k1);
            ray_t* v1 = make_i64(code);
            vals = ray_list_append_take(vals, v1); ray_release(v1);
            int64_t k2 = ray_sym_intern("out", 3);
            keys = ray_vec_append_take(keys, &k2);
            vals = ray_list_append_take(vals, out); ray_release(out);
            result = ray_dict_new(keys, vals);
        }
    }

    if (heapbuf) ray_free_raw(heapbuf);
    return result;
#endif
}

/* (getenv name) -- get environment variable */
ray_t* ray_getenv_fn(ray_t* x) {
    if (x->type != -RAY_STR) return ray_error("type", "getenv expects a string");
    /* ray strings are length-prefixed and NOT NUL-terminated when pooled
     * (len > RAY_STR_INLINE_MAX), so the raw ray_str_ptr cannot be handed
     * to libc getenv directly — copy into a NUL-terminated buffer first. */
    char namebuf[256];
    const char* name = str_to_cpath(x, namebuf, sizeof(namebuf));
    if (!name) return ray_error("domain", ".os.getenv name is empty or too long, got %lld bytes", (long long)ray_str_len(x));
    /* libc would stop at an embedded NUL and read another variable. */
    if (memchr(name, '\0', ray_str_len(x)))
        return ray_error("domain", ".os.getenv name holds a NUL byte");
    const char* val = getenv(name);
    return val ? ray_str(val, strlen(val)) : ray_str("", 0);
}

/* (setenv name val) -- set environment variable */
#if !defined(RAY_OS_WINDOWS)
extern int setenv(const char*, const char*, int);
#endif
ray_t* ray_setenv_fn(ray_t* name, ray_t* val) {
    if (name->type != -RAY_STR || val->type != -RAY_STR)
        return ray_error("type", "setenv expects two strings");
    /* libc setenv needs NUL-terminated args; ray strings are not
     * NUL-terminated when pooled (len > RAY_STR_INLINE_MAX). */
    char namebuf[256];
    const char* n = str_to_cpath(name, namebuf, sizeof(namebuf));
    if (!n) return ray_error("domain", ".os.setenv name is empty or too long, got %lld bytes", (long long)ray_str_len(name));
    /* libc refuses a name with '=' and would cut a name or value at an
     * embedded NUL: refuse both before anything is set (#3481). */
    if (memchr(n, '\0', ray_str_len(name)) || strchr(n, '='))
        return ray_error("domain", ".os.setenv name holds '=' or a NUL byte");
    char valbuf[4096];
    size_t vlen = ray_str_len(val);
    if (vlen >= sizeof(valbuf))
        return ray_error("range", ".os.setenv value too long, got %lld bytes", (long long)vlen);
    const char* vp = ray_str_ptr(val);
    if (!vp) return ray_error("domain", ".os.setenv: invalid value string");
    if (vlen) memcpy(valbuf, vp, vlen);
    valbuf[vlen] = '\0';
    if (memchr(valbuf, '\0', vlen))
        return ray_error("domain", ".os.setenv value holds a NUL byte");
#if defined(RAY_OS_WINDOWS)
    int rc = (int)_putenv_s(n, valbuf);
#else
    int rc = setenv(n, valbuf, 1);
#endif
    if (rc != 0)
        return ray_error("domain", ".os.setenv: the system refused to set %.200s", n);
    ray_retain(val);
    return val;
}

/* ══════════════════════════════════════════
 * Quote, return, args, rc, diverse, get, remove,
 * timer, env, internals, memstat, sysinfo
 * ══════════════════════════════════════════ */

/* (quote expr) -- special form, returns argument unevaluated.
 * A bare-name symbol argument becomes a LITERAL symbol (≡ the tick form
 * 'x): return a flag-set COPY — args[0] is the shared unevaluated AST
 * node, re-evaluated in loops / reused lambda bodies, so never mutate it
 * in place.  ray_sym() freshly allocates (mirrors parse.c's tick path),
 * so setting ATTR_QUOTED on the copy is safe.  Already-literal symbols
 * and all non-symbol values pass through unchanged. */
ray_t* ray_quote_fn(ray_t** args, int64_t n) {
    if (n < 1) return ray_error("domain", "quote expects 1 argument");
    ray_t* a = args[0];
    if (a->type == -RAY_SYM && !(a->attrs & ATTR_QUOTED)) {
        ray_t* q = ray_sym(a->i64);
        if (RAY_IS_ERR(q)) return q;
        q->attrs |= ATTR_QUOTED;
        return q;
    }
    ray_retain(a);
    return a;
}

/* (return) | (return x) — early exit from the enclosing lambda.  The
 * bytecode compiler emits the exit itself (see compile.c); this is the
 * tree walker's form.  Inside a lambda it parks the value on the VM and
 * returns the `return` marker, an error-typed value every form propagates
 * and the lambda call boundary turns back into the value (`try` lets it
 * through).  Outside any lambda (REPL top level) it is the identity: the
 * value, or null for no arg. */
ray_t* ray_return_fn(ray_t** args, int64_t n) {
    if (n > 1) return ray_error("domain", "return expects 0 or 1 argument");
    ray_t* val = n == 1 ? args[0] : RAY_NULL_OBJ;
    ray_retain(val);
    if (!__VM || __VM->lambda_depth == 0) return val;
    if (__VM->return_val) ray_release(__VM->return_val);
    __VM->return_val = val;
    return ray_error("return", NULL);
}

/* (rc x) -- return reference count of object */
ray_t* ray_rc_fn(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return make_i64(0);
    return make_i64((int64_t)x->rc);
}

/* (diverse x) -- check if all elements in a collection are unique */
ray_t* ray_diverse_fn(ray_t* x) {
    if (ray_is_atom(x)) return make_bool(1);
    if (!is_collection(x)) return ray_error("type", "diverse expects a collection");

    int64_t n = ray_len(x);
    if (n <= 1) return make_bool(1);

    ray_t* d = ray_distinct_fn(x);
    if (RAY_IS_ERR(d)) return d;
    /* ray_distinct_fn returns lazy for concrete vecs; materialise here
     * since we need the concrete length to compare. */
    if (ray_is_lazy(d)) {
        d = ray_lazy_materialize(d);
        if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
    }
    int64_t dn = ray_len(d);
    ray_release(d);
    return make_bool(dn == n ? 1 : 0);
}

/* (get dict key) -- dictionary/table lookup (alias for at) */
ray_t* ray_get_fn(ray_t* dict, ray_t* key) {
    return ray_at_fn(dict, key);
}

/* (remove dict key) or (remove table col-or-cols) -- remove key from dict or
 * column(s) from table, returning a new dict/table. */
ray_t* ray_remove_fn(ray_t* dict, ray_t* key) {
    if (dict && dict->type == RAY_TABLE) {
        int64_t ncols = ray_table_ncols(dict);
        if (key && key->type == -RAY_SYM) {
            if ((uint64_t)key->i64 >= ray_sym_count())
                return ray_error("domain", "remove: invalid symbol");
            int64_t drop_idx = -1;
            for (int64_t c = 0; c < ncols; c++) {
                if (ray_table_col_name(dict, c) == key->i64) { drop_idx = c; break; }
            }
            if (drop_idx < 0) {
                ray_retain(dict);
                return dict;
            }
            ray_t* out = ray_table_new(ncols - 1);
            if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
            for (int64_t c = 0; c < ncols; c++) {
                if (c == drop_idx) continue;
                ray_t* col = ray_table_slot_idx(dict, c);
                out = ray_table_add_col(out, ray_table_col_name(dict, c), col);
                if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
            }
            ray_table_carry_order_notes(out, dict);
            return out;
        }
        if (!key || (key->type != RAY_SYM && key->type != RAY_LIST))
            return ray_error("type", "remove: table column(s) must be a symbol or symbol vector");
        int64_t dn = key->len;
        if (dn == 0) {
            ray_retain(dict);
            return dict;
        }
        int64_t inline_ids[RAY_SYMPOS_SCAN];
        int64_t* ids = dn <= RAY_SYMPOS_SCAN ? inline_ids
                       : ray_alloc_raw((size_t)dn * sizeof(*ids));
        if (!ids) return ray_error("oom", NULL);
        ray_t* err = ray_table_read_symbols(key, "remove", ids);
        ray_sympos_t drop_set;
        if (!err) {
            if (ray_sympos_init(&drop_set, dn)) {
                for (int64_t i = 0; i < dn; i++) ray_sympos_add(&drop_set, ids[i], i);
            } else {
                err = ray_error("oom", NULL);
            }
        }
        if (ids != inline_ids) ray_free_raw(ids);
        if (err) return err;
        uint8_t* dropped = (uint8_t*)ray_alloc_raw((size_t)(ncols > 0 ? ncols : 1));
        if (!dropped) {
            ray_sympos_free(&drop_set);
            return ray_error("oom", NULL);
        }
        int64_t keep = 0;
        for (int64_t c = 0; c < ncols; c++) {
            uint8_t d = (uint8_t)(ray_sympos_find(&drop_set, ray_table_col_name(dict, c), NULL) >= 0);
            dropped[c] = d;
            if (!d) keep++;
        }
        ray_sympos_free(&drop_set);
        if (keep == ncols) {
            ray_free_raw(dropped);
            ray_retain(dict);
            return dict;
        }
        ray_t* out = ray_table_new(keep);
        if (!out || RAY_IS_ERR(out)) {
            ray_free_raw(dropped);
            return out ? out : ray_error("oom", NULL);
        }
        for (int64_t c = 0; c < ncols; c++) {
            if (dropped[c]) continue;
            ray_t* col = ray_table_slot_idx(dict, c);
            out = ray_table_add_col(out, ray_table_col_name(dict, c), col);
            if (!out || RAY_IS_ERR(out)) {
                ray_free_raw(dropped);
                return out ? out : ray_error("oom", NULL);
            }
        }
        ray_free_raw(dropped);
        ray_table_carry_order_notes(out, dict);
        return out;
    }
    if (!dict || dict->type != RAY_DICT)
        return ray_error("type", "remove expects a dict or table");
    ray_retain(dict);
    return ray_dict_remove(dict, key);
}

/* (.time.mono) -- the monotonic clock in milliseconds, from a platform-
 * defined epoch: for intervals and timer deadlines, never a date */
ray_t* ray_time_mono_fn(ray_t** args, int64_t n) {
    (void)args;
    if (n != 0) return ray_error("domain", ".time.mono takes no arguments");
    return make_i64(ray_time_now_ms());
}

/* (.time.timer.set ms num fn) -- schedule fn to fire every ms; returns id */
ray_t* ray_time_timer_set_fn(ray_t** args, int64_t n) {
    if (n != 3)
        return ray_error("domain", ".time.timer.set expects 3 arguments");
    if (args[0]->type != -RAY_I64) return ray_error("type", "ms must be i64");
    if (args[1]->type != -RAY_I64) return ray_error("type", "num must be i64");
    if (args[2]->type != RAY_LAMBDA)
        return ray_error("type", "fn must be a lambda");

    int64_t ms  = args[0]->i64;
    int64_t num = args[1]->i64;
    if (ms  < 0) return ray_error("domain", "ms must be non-negative");
    if (num < 0) return ray_error("domain", "num must be non-negative");

    /* Check lambda arity: declared params list must have exactly 1 element. */
    ray_t* params = LAMBDA_PARAMS(args[2]);
    if (!params || ray_len(params) != 1)
        return ray_error("domain", "fn must accept exactly 1 argument");

    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    if (!poll) return ray_error("domain", "no poll loop active");

    if (!poll->timers) {
        poll->timers = ray_timers_create(16);
        if (!poll->timers) return ray_error("oom", NULL);
    }

    int64_t id = ray_timers_add((ray_timers_t*)poll->timers, ms, num, args[2]);
    if (id < 0) return ray_error("oom", NULL);
    return make_i64(id);
}

/* (.time.timer.del id) -- cancel a timer; returns null */
ray_t* ray_time_timer_del_fn(ray_t* id) {
    if (!id || id->type != -RAY_I64) return ray_error("type", "id must be i64");
    ray_poll_t* poll = (ray_poll_t*)ray_runtime_get_poll();
    if (!poll || !poll->timers) return RAY_NULL_OBJ;
    /* not a timer the runtime keeps for itself (an .ipc.send.cb deadline) */
    ray_timers_del_user((ray_timers_t*)poll->timers, id->i64);
    return RAY_NULL_OBJ;
}

/* Longest single wait of .time.sleep: a cancel is noticed within this. */
#define TIME_SLEEP_SLICE_MS 10

/* (.time.sleep ms) -- block the calling thread for ms milliseconds (an
 * integer atom of any width) or for a TIMESPAN (rounded up to the next
 * millisecond); returns null.  Never wakes early: the deadline is kept in
 * nanoseconds of the monotonic clock.  The wait is cut into slices of at most
 * TIME_SLEEP_SLICE_MS, and after each it checks
 *   - the interrupt flag a Ctrl-C or an IPC cancel sets (ray_interrupted, as
 *     every long-running builtin polls it): a "cancel" error;
 *   - on a server running a SYNC request, whether its client has hung up:
 *     a "cancel" error nobody receives, since nobody waits for the answer.
 * An ASYNC message's sleep runs its full time even after its sender has
 * gone: the sender may have queued work behind it that relies on the delay,
 * and only a server-side interrupt ends it.  Nothing on the client side
 * could end one that would never finish, so that one is a domain error.
 * Under a journal replay it returns at once: a sleep changes no state, and
 * a logged one must neither delay a restart nor, unbounded, stop it.
 * It holds no lock, but a server evaluates one request at a time, so its
 * other connections wait until the sleep ends, as behind any long query. */
ray_t* ray_time_sleep_fn(ray_t* x) {
    int64_t ms;
    switch (x ? x->type : 0) {
    case -RAY_U8: case -RAY_I16: case -RAY_I32: case -RAY_I64:
        if (RAY_ATOM_IS_NULL(x))
            return ray_error("domain", ".time.sleep: a null duration");
        ms = x->type == -RAY_U8  ? (int64_t)x->u8
           : x->type == -RAY_I16 ? (int64_t)x->i16
           : x->type == -RAY_I32 ? (int64_t)x->i32 : x->i64;
        break;
    case -RAY_TIMESPAN:
        if (RAY_ATOM_IS_NULL(x))
            return ray_error("domain", ".time.sleep: a null duration");
        /* whole milliseconds, a part of one counting as one */
        ms = x->i64 / 1000000 + (x->i64 % 1000000 > 0);
        break;
    default:
        return ray_error("type", ".time.sleep expects milliseconds as an integer, or a timespan");
    }
    if (ms < 0) return ray_error("domain", ".time.sleep: a negative duration");
    if (ray_interrupted()) return ray_error("cancel", "interrupted");
    if (ms == 0 || ray_journal_in_replay()) return RAY_NULL_OBJ;

    int64_t now = ray_time_now_ns();
    /* a deadline past the clock's range is a wait only a cancel ends */
    bool endless = ms > (INT64_MAX - now) / 1000000;
    if (endless && ray_ipc_request_kind() == RAY_IPC_MSG_ASYNC)
        return ray_error("domain", ".time.sleep: an async message may not sleep forever");
    int64_t end = endless ? INT64_MAX : now + ms * 1000000;
    while (now < end) {
        int64_t left_ms = (end - now + 999999) / 1000000;
        ray_sleep_ms(left_ms < TIME_SLEEP_SLICE_MS ? (int)left_ms : TIME_SLEEP_SLICE_MS);
        if (ray_interrupted()) return ray_error("cancel", "interrupted");
        if (ray_ipc_request_peer_gone())
            return ray_error("cancel", "the client of this request hung up");
        now = ray_time_now_ns();
    }
    return RAY_NULL_OBJ;
}

static ray_t* env_dict(int64_t* sym_ids, ray_t** vals_buf, int32_t count) {
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, count);
    if (RAY_IS_ERR(keys)) return keys;
    ray_t* vals = ray_list_new(count);
    if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }

    for (int32_t i = 0; i < count; i++) {
        keys = ray_vec_append_take(keys, &sym_ids[i]);
        if (RAY_IS_ERR(keys)) { ray_release(vals); return keys; }
        vals = ray_list_append_take(vals, vals_buf[i]);
        if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }
    }
    return ray_dict_new(keys, vals);
}

/* (env) -- return dict of all global environment bindings */
ray_t* ray_env_fn(ray_t* x) {
    (void)x;
    int32_t cap = ray_env_global_count();
    int64_t* sym_ids = cap > 0 ? (int64_t*)ray_sys_alloc((size_t)cap * sizeof(int64_t)) : NULL;
    ray_t** vals_buf = cap > 0 ? (ray_t**)ray_sys_alloc((size_t)cap * sizeof(ray_t*)) : NULL;
    ray_t* out;
    if (cap > 0 && (!sym_ids || !vals_buf)) out = ray_error("oom", NULL);
    else out = env_dict(sym_ids, vals_buf, cap > 0 ? ray_env_list(sym_ids, vals_buf, cap) : 0);
    if (sym_ids) ray_sys_free(sym_ids);
    if (vals_buf) ray_sys_free(vals_buf);
    return out;
}

/* The full build version: what (.sys.build) reports as `version` and
 * `rayforce --version` prints.  It keeps a packaged suffix
 * (3.0.1.r1283.g8a6548a09), unlike ray_version_string(), which is built
 * from the major/minor/patch numbers only. */
const char* ray_build_version(void) {
#ifdef RAYFORCE_VERSION
    return RAYFORCE_VERSION;
#else
    return "unknown";
#endif
}

/* (.sys.build) -- return dict with internal build information */
ray_t* ray_internals_fn(ray_t** args, int64_t n) {
    (void)args;
    if (n != 0) return ray_error("arity", ".sys.build takes no arguments");
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 2);
    if (RAY_IS_ERR(keys)) return keys;
    ray_t* vals = ray_list_new(2);
    if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }

    int64_t ver_sym = ray_sym_intern("version", 7);
    keys = ray_vec_append_take(keys, &ver_sym);
    const char* ver = ray_build_version();
    ray_t* v1 = ray_str(ver, strlen(ver));
    vals = ray_list_append_take(vals, v1); ray_release(v1);

    int64_t date_sym = ray_sym_intern("build-date", 10);
    keys = ray_vec_append_take(keys, &date_sym);
#ifdef RAYFORCE_BUILD_DATE
    ray_t* v2 = ray_str(RAYFORCE_BUILD_DATE, strlen(RAYFORCE_BUILD_DATE));
#else
    ray_t* v2 = ray_str("unknown", 7);
#endif
    vals = ray_list_append_take(vals, v2); ray_release(v2);

    return ray_dict_new(keys, vals);
}

/* (.sys.mem) -- return dict with memory allocator statistics */
ray_t* ray_memstat_fn(ray_t** args, int64_t n) {
    (void)args;
    if (n != 0) return ray_error("arity", ".sys.mem takes no arguments");
    ray_mem_stats_t st;
    ray_mem_stats(&st);

    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 16);
    if (RAY_IS_ERR(keys)) return keys;
    ray_t* vals = ray_list_new(16);
    if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }

    struct { const char* name; size_t nlen; int64_t v; } rows[] = {
        { "alloc-count",     11, (int64_t)st.alloc_count       },
        { "bytes-allocated", 15, (int64_t)st.bytes_allocated   },
        { "direct-bytes",    12, (int64_t)st.direct_bytes      },
        { "peak-bytes",      10, (int64_t)st.peak_bytes        },
        { "slab-hits",        9, (int64_t)st.slab_hits         },
        { "sys-current",     11, (int64_t)st.sys_current       },
        { "sys-mapped",      10, (int64_t)st.sys_mapped        },
        { "sys-mapped-peak", 15, (int64_t)st.sys_mapped_peak   },
        { "anon-committed",  14, ray_heap_anon_committed()     },
        { "anon-peak",        9, ray_heap_anon_peak()          },
        { "anon-watermark",  14, ray_heap_anon_watermark()     },
        /* the whole-column decodes of encoded columns kept from one statement
         * to the next (ray_enccol_cache_trim keeps them within a quarter of
         * the watermark), pools and parted segments included */
        { "decode-cache-bytes", 18, ray_enccol_cache_bytes()   },
        /* the heap's mappings locked against swap-out (bytes mapped, not
         * resident), the kernel's refusals, and the bytes left unlocked */
        { "locked-bytes",    12, ray_heap_locked_bytes()       },
        { "lock-failed",     11, ray_heap_lock_failures()      },
        { "lock-skipped",    12, ray_heap_lock_skipped()       },
        { "group-perpart-runs", 18, ray_group_perpart_runs()   },
        /* the two-pass derived-key groupings that ran fused */
        { "dkey-fused-runs",    15, ray_derived_key_fused_runs() },
        /* the partitioned dense groupings counted in place (COUNT only) */
        { "group-count-parts-runs", 22, ray_group_count_parts_runs() },
        { "group-boxed-i64-runs", sizeof("group-boxed-i64-runs") - 1, ray_group_boxed_i64_runs() },
        { "asof-perpart-runs",  17, ray_asof_perpart_runs()    },
        { "sort-perpart-runs",  17, ray_sort_perpart_runs()    },
        { "window-perpart-runs", 19, ray_window_perpart_runs() },
        { "join-perpart-runs",   17, ray_join_perpart_runs()   },
        /* left joins answered as a lookup over distinct right keys, and
         * grouped sum / mean inputs (if c a b) taken a byte a row */
        { "join-left-lookups",   17, (int64_t)ray_join_left_lookups },
        { "group-if-bytes",      14, (int64_t)ray_group_if_bytes },
        { "sym-map-runs",        12, ray_string_sym_map_runs() },
        /* the like conjuncts of a filter matched straight into its
         * selection (ray_like_sym_sel) */
        { "like-sel-runs",       13, ray_string_like_sel_runs() },
        /* the grouped count-distincts over a selection of few rows that
         * gathered its rows' pairs (cdfuse.c) */
        { "cd-small-runs",       13, ray_cd_small_runs() },
        { "sym-map-row-runs",    16, ray_string_sym_map_row_runs() },
        { "sym-map-same-runs",   17, ray_string_sym_map_same_runs() },
        /* the per-code evaluations of a string value of one SYM column and
         * their rounds of codes (ops/string.c) */
        { "str-code-runs",       13, ray_string_str_code_runs() },
        { "str-code-rounds",     15, ray_string_str_code_rounds() },
        /* ...and those served by their select's batch sweep */
        { "str-code-batch-hits", 19, ray_string_str_code_batch_hits() },
        /* ...and those made a byte a row for a caller that reads their
         * values alone (a by-dict key, a sum or a mean) */
        { "str-code-narrowed",   17, ray_string_str_code_narrowed() },
        /* the global symbol table: entries and the bytes of their strings,
         * so a test can assert that a query leaves it where it found it */
        { "sym-count",        9, (int64_t)ray_sym_count()       },
        { "sym-bytes",        9, (int64_t)ray_sym_bytes()       },
    };
    for (size_t i = 0; i < sizeof(rows)/sizeof(rows[0]); i++) {
        int64_t s = ray_sym_intern(rows[i].name, rows[i].nlen);
        keys = ray_vec_append_take(keys, &s);
        ray_t* v = make_i64(rows[i].v);
        vals = ray_list_append_take(vals, v); ray_release(v);
    }

    return ray_dict_new(keys, vals);
}

/* (.sys.prof) — materialize the last profiled query's span log as a table.
 *
 * One row per completed operator span (START/END pair) and per phase tick
 * (parse / eval / materialize / optimizer passes), in completion order.
 * Columns:
 *   operator       the span label (symbol)
 *   depth          nesting depth (0 = top level)
 *   cumulative-ms  wall-clock milliseconds, including children
 *   exclusive-ms   self time — this span minus its children
 *   percent        share of total query time (exclusive-based, sums to ~100)
 *   rows           result element/row count (operator spans)
 *   allocated-kib  net process bytes allocated across the span, KiB
 *   workers        worker threads that ran a task for this span
 *   busy-ms        summed worker busy time, ms (parallelism)
 *   parallelism    effective parallelism = busy time / wall time
 *
 * Because it returns an ordinary table, an IPC client gets the profile
 * with no protocol work.  Empty (0 rows) when the profiler is inactive or
 * no query has run.  Profiling is toggled with `:t` / the `-t` flag.
 */
ray_t* ray_prof_fn(ray_t** args, int64_t n) {
    (void)args;
    if (n != 0) return ray_error("arity", ".sys.prof takes no arguments");

    /* Read the snapshot of the last completed query — NOT the in-flight
     * buffer, which currently holds this `(.sys.prof)` call's own spans.
     * The snapshot is taken at each eval boundary (ray_profile_snapshot),
     * so it holds the fully-materialized query that ran just before. */
    const ray_profile_t* p = &g_ray_profile_last;
    int32_t ns = p->n;

    /* Count output rows: one per END and per TICK span. */
    int64_t nrows = 0;
    for (int32_t i = 0; i < ns; i++)
        if (p->spans[i].type != RAY_PROF_SPAN_START) nrows++;

    ray_t* c_op    = ray_vec_new(RAY_SYM, nrows);
    ray_t* c_depth = ray_vec_new(RAY_I64, nrows);
    ray_t* c_dur   = ray_vec_new(RAY_F64, nrows);
    ray_t* c_self  = ray_vec_new(RAY_F64, nrows);
    ray_t* c_pct   = ray_vec_new(RAY_F64, nrows);
    ray_t* c_rows  = ray_vec_new(RAY_I64, nrows);
    ray_t* c_alloc = ray_vec_new(RAY_F64, nrows);
    ray_t* c_wrk   = ray_vec_new(RAY_I64, nrows);
    ray_t* c_busy  = ray_vec_new(RAY_F64, nrows);
    ray_t* c_par   = ray_vec_new(RAY_F64, nrows);
    ray_t* cols[] = { c_op, c_depth, c_dur, c_self, c_pct,
                      c_rows, c_alloc, c_wrk, c_busy, c_par };
    for (size_t i = 0; i < sizeof(cols)/sizeof(cols[0]); i++)
        if (!cols[i] || RAY_IS_ERR(cols[i])) {
            for (size_t j = 0; j < sizeof(cols)/sizeof(cols[0]); j++)
                if (cols[j] && !RAY_IS_ERR(cols[j])) ray_release(cols[j]);
            return ray_error("oom", "sys.prof: column alloc");
        }

    int64_t* op_ids  = (int64_t*)ray_data(c_op);
    int64_t* depths  = (int64_t*)ray_data(c_depth);
    double*  durs    = (double*)ray_data(c_dur);
    double*  selfs   = (double*)ray_data(c_self);
    double*  pcts    = (double*)ray_data(c_pct);
    int64_t* rows    = (int64_t*)ray_data(c_rows);
    double*  allocs  = (double*)ray_data(c_alloc);
    int64_t* wrks    = (int64_t*)ray_data(c_wrk);
    double*  busys   = (double*)ray_data(c_busy);
    double*  pars    = (double*)ray_data(c_par);

    /* Total wall time = the whole profiled window (first START → last END).
     * Used for the `pct` share-of-total column, like EXPLAIN ANALYZE. */
    int64_t total_ns = ns > 0 ? (p->spans[ns-1].ts - p->spans[0].ts) : 0;

    /* Walk the flat span log, pairing START/END via a depth stack.
     * child_ns[d] accumulates the wall time of the direct children of the
     * span currently open at depth d, so each span's EXCLUSIVE (self) time
     * is its own wall minus that sum — standard per-operator
     * exclusive timing (cumulative is derivable by summing the subtree). */
    int32_t stack[256];
    int64_t child_ns[256] = {0};
    int32_t sp = 0;
    int64_t prev_ts = ns > 0 ? p->spans[0].ts : 0;
    int64_t r = 0;
    for (int32_t i = 0; i < ns; i++) {
        const ray_prof_span_t* s = &p->spans[i];
        if (s->type == RAY_PROF_SPAN_START) {
            if (sp < 256) { stack[sp] = i; child_ns[sp] = 0; }
            sp++;
        } else if (s->type == RAY_PROF_SPAN_END) {
            if (sp > 0) sp--;
            const ray_prof_span_t* st = (sp < 256 && sp >= 0) ? &p->spans[stack[sp]] : s;
            int64_t wall = s->ts - st->ts;
            int64_t self = (sp < 256 && sp >= 0) ? wall - child_ns[sp] : wall;
            if (self < 0) self = 0;
            /* Fold this span's wall into its parent's child accumulator. */
            if (sp - 1 >= 0 && sp - 1 < 256) child_ns[sp - 1] += wall;
            int64_t busy = (int64_t)(s->qs_busy_ns - st->qs_busy_ns);
            const char* nm = s->msg ? s->msg : "?";
            op_ids[r] = ray_sym_intern(nm, strlen(nm));
            depths[r] = sp;
            durs[r]   = (double)wall / 1e6;
            selfs[r]  = (double)self / 1e6;
            /* Percent is EXCLUSIVE-based so the column partitions the query
             * and sums to ~100% — a direct "where did time go" ranking. */
            pcts[r]   = total_ns > 0 ? (double)self * 100.0 / (double)total_ns : 0.0;
            rows[r]   = s->rows_out;
            allocs[r] = (double)(s->sys_cur - st->sys_cur) / 1024.0;
            wrks[r]   = (int64_t)s->qs_workers;
            busys[r]  = (double)busy / 1e6;
            pars[r]   = wall > 0 ? (double)busy / (double)wall : 0.0;
            r++;
        } else { /* TICK: a point phase (parse / eval / optimizer pass). */
            int64_t wall = s->ts - prev_ts;
            /* A tick is a leaf phase — count it against its parent's self. */
            if (sp - 1 >= 0 && sp - 1 < 256) child_ns[sp - 1] += wall;
            const char* nm = s->msg ? s->msg : "?";
            op_ids[r] = ray_sym_intern(nm, strlen(nm));
            depths[r] = sp;
            durs[r]   = (double)wall / 1e6;
            selfs[r]  = (double)wall / 1e6;
            pcts[r]   = total_ns > 0 ? (double)wall * 100.0 / (double)total_ns : 0.0;
            rows[r]   = 0; allocs[r] = 0.0;
            wrks[r]   = 0; busys[r] = 0.0; pars[r] = 0.0;
            r++;
        }
        prev_ts = s->ts;
    }

    /* ray_vec_new allocates capacity but leaves len at 0; publish the
     * filled row count on every column. */
    for (size_t i = 0; i < sizeof(cols)/sizeof(cols[0]); i++)
        cols[i]->len = r;

    /* Assemble the table. */
    static const char* names[] = { "operator","depth","cumulative-ms","exclusive-ms",
                                   "percent","rows","allocated-kib",
                                   "workers","busy-ms","parallelism" };
    ray_t* tbl = ray_table_new(10);
    if (!tbl || RAY_IS_ERR(tbl)) {
        for (size_t i = 0; i < sizeof(cols)/sizeof(cols[0]); i++) ray_release(cols[i]);
        return tbl ? tbl : ray_error("oom", "sys.prof: table");
    }
    for (size_t i = 0; i < sizeof(cols)/sizeof(cols[0]); i++) {
        int64_t nid = ray_sym_intern(names[i], strlen(names[i]));
        tbl = ray_table_add_col(tbl, nid, cols[i]);
        ray_release(cols[i]);
        if (RAY_IS_ERR(tbl)) return tbl;
    }
    return tbl;
}

/* (.sys.querylog) — the in-memory query-statistics ring as a table.
 *
 * One row per completed query (oldest first), capped at the ring capacity.
 * Ambient server-side query-log statistics (a system query_log table): read
 * back with ordinary queries, no extra protocol.  Each call materializes a
 * fresh snapshot, so anything a caller does to the returned table (upsert,
 * delete) touches the copy, never the ring.  Empty until logging is enabled
 * (`-Q` flag or `(.sys.querylog.enable 1)`).  `(.sys.querylog n)` answers
 * only the kept rows with seq >= n (#1159): an empty table past the next
 * seq, every kept row below the oldest.  Columns:
 *
 *   seq          the row's number among all rows logged since start
 *   time         wall-clock time the query finished (timestamp)
 *   duration-ms  total wall time
 *   result-rows  rows in the result (scalar => 1)
 *   memory-kib   net process allocation across the query, KiB
 *   workers      worker threads that ran a task
 *   parallelism  worker busy time / wall time
 *   status       `ok`, or the error kind on failure
 *   query        source text (truncated)
 */
ray_t* ray_qlog_fn(ray_t** args, int64_t n) {
    if (n == 0) return ray_qlog_table(1);
    if (n != 1) return ray_error("domain", ".sys.querylog takes 0 or 1 arguments");
    if (args[0]->type != -RAY_I64)
        return ray_error("type", ".sys.querylog: from must be i64, got %s", ray_type_name(args[0]->type));
    if (args[0]->i64 < 0)
        return ray_error("domain", ".sys.querylog: from must be >= 0, got %lld", (long long)args[0]->i64);
    return ray_qlog_table(args[0]->i64);
}

/* (.sys.querylog.refusals [from]) — {seq refused} for the rows
 * (.sys.querylog from) answers, in its order (#1962): the `access` errors
 * each request made while restricted, caught or not, 0 for none. */
ray_t* ray_qlog_refusals_fn(ray_t** args, int64_t n) {
    if (n == 0) return ray_qlog_refusals_table(1);
    if (n != 1) return ray_error("domain", ".sys.querylog.refusals takes 0 or 1 arguments");
    if (args[0]->type != -RAY_I64)
        return ray_error("type", ".sys.querylog.refusals: from must be i64, got %s", ray_type_name(args[0]->type));
    if (args[0]->i64 < 0)
        return ray_error("domain", ".sys.querylog.refusals: from must be >= 0, got %lld", (long long)args[0]->i64);
    return ray_qlog_refusals_table(args[0]->i64);
}

/* (.sys.querylog.timing [from]) — {seq arrived queued-ms} for the rows
 * (.sys.querylog from) answers, in its order (#2810): when each request
 * arrived and how long it waited for the server, null where not known. */
ray_t* ray_qlog_timing_fn(ray_t** args, int64_t n) {
    if (n == 0) return ray_qlog_timing_table(1);
    if (n != 1) return ray_error("domain", ".sys.querylog.timing takes 0 or 1 arguments");
    if (args[0]->type != -RAY_I64)
        return ray_error("type", ".sys.querylog.timing: from must be i64, got %s", ray_type_name(args[0]->type));
    if (args[0]->i64 < 0)
        return ray_error("domain", ".sys.querylog.timing: from must be >= 0, got %lld", (long long)args[0]->i64);
    return ray_qlog_timing_table(args[0]->i64);
}

/* (.sys.querylog.stats) — {next dropped capacity}: the seq the next logged
 * query gets, the rows overwritten since start, the ring's capacity.  A
 * reader that asked from n and got a first seq above n lost the difference. */
ray_t* ray_qlog_stats_fn(ray_t** args, int64_t n) {
    (void)args;
    if (n != 0) return ray_error("domain", ".sys.querylog.stats takes no arguments");
    return ray_qlog_stats();
}

/* (.sys.querylog.enable [flag]) — toggle query-statistics logging.  No arg
 * flips the current state; 0 disables; non-zero enables.  Returns the new
 * state as i64 (0/1).  Restricted: it changes server-wide behaviour.  A
 * journaled call is a no-op during replay: replay must not change the live
 * setting (-Q). */
ray_t* ray_qlog_enable_fn(ray_t** args, int64_t n) {
    bool on;
    if (n == 0) {
        on = !ray_qlog_enabled();
    } else if (n == 1) {
        if (args[0]->type != -RAY_I64) return ray_error("type", ".sys.querylog.enable: flag must be i64, got %s", ray_type_name(args[0]->type));
        on = args[0]->i64 != 0;
    } else {
        return ray_error("domain", ".sys.querylog.enable takes 0 or 1 arguments");
    }
    if (ray_journal_in_replay()) on = ray_qlog_enabled();
    ray_qlog_set_enabled(on);
    return make_i64(on ? 1 : 0);
}

/* (.sys.join.par.min [rows]) — the probe-side row count from which a hash
 * join's chained probe is split across the pool (#599).  No arg reads it; an
 * i64 >= 0 sets it.  Returns the value in effect.  Values at or below the
 * default (8193) all behave as the default: a probe of one 8192-row morsel
 * never splits.  Restricted: it changes server-wide behaviour. */
ray_t* ray_join_par_min_fn(ray_t** args, int64_t n) {
    if (n > 1) return ray_error("arity", ".sys.join.par.min takes no argument or a row count");
    if (n == 1) {
        if (args[0]->type != -RAY_I64)
            return ray_error("type", ".sys.join.par.min: rows must be i64, got %s",
                             ray_type_name(args[0]->type));
        if (RAY_ATOM_IS_NULL(args[0]) || args[0]->i64 < 0)
            return ray_error("domain", ".sys.join.par.min: rows must be a non-negative count");
        ray_join_set_par_min(args[0]->i64);
    }
    return make_i64(ray_join_par_min());
}

/* (.sys.profile) — the call profiler's rows as a table: one per Rayfall
 * call site timed while profiling was on (lang/callprof.h), highest self
 * time first.  Columns:
 *
 *   file      source file of the call (`repl` for typed input)
 *   line      1-based line of the call, 0 when unknown
 *   fn        the global the enclosing lambda is bound to; `<lambda@N>`
 *             for an unbound lambda whose body starts on line N; `<top>`
 *             for top-level code; `<other>` for calls past the site cap
 *   calls     times the call ran
 *   self-ms   wall time inside the call, less the timed calls it made
 *   total-ms  wall time inside the call (a recursive site counts its
 *             outermost activation)
 *   busy-ms   pool worker time spent while the call ran, less the timed
 *             calls it made: the parallel work the call dispatched
 *
 * Empty until `(.sys.profile.enable 1)`; rows accumulate until
 * `(.sys.profile.reset)`. */
ray_t* ray_callprof_fn(ray_t** args, int64_t n) {
    (void)args;
    if (n != 0) return ray_error("arity", ".sys.profile takes no arguments");
    if (!ray_callprof_owner()) return ray_error("state", ".sys.profile: main thread only");
    return ray_callprof_table();
}

/* (.sys.profile.enable [flag]) — toggle the call profiler, as
 * .sys.querylog.enable toggles logging: no argument flips it, 0 disables,
 * non-zero enables.  Returns the new state as i64 (0/1).  Turning it off
 * keeps the rows. */
ray_t* ray_callprof_enable_fn(ray_t** args, int64_t n) {
    bool on;
    if (n == 0) {
        on = !ray_callprof_on();
    } else if (n == 1) {
        if (args[0]->type != -RAY_I64) return ray_error("type", ".sys.profile.enable: flag must be i64, got %s", ray_type_name(args[0]->type));
        on = args[0]->i64 != 0;
    } else {
        return ray_error("domain", ".sys.profile.enable takes 0 or 1 arguments");
    }
    if (!ray_callprof_owner()) return ray_error("state", ".sys.profile.enable: main thread only");
    ray_callprof_set_enabled(on);
    return make_i64(ray_callprof_on() ? 1 : 0);
}

/* (.sys.profile.reset) — drop the call profiler's rows; profiling stays as
 * it was.  Returns null. */
ray_t* ray_callprof_reset_fn(ray_t** args, int64_t n) {
    (void)args;
    if (n != 0) return ray_error("arity", ".sys.profile.reset takes no arguments");
    if (!ray_callprof_owner()) return ray_error("state", ".sys.profile.reset: main thread only");
    ray_callprof_reset();
    return RAY_NULL_OBJ;
}

/* Process id of this process.  getpid() is already used internally for heap
 * swap-file names; this is the same value, made reachable from Rayfall. */
static int64_t ray_os_pid(void) {
#if defined(RAY_OS_WINDOWS)
    return (int64_t)GetCurrentProcessId();
#else
    return (int64_t)getpid();
#endif
}

/* Host name into `buf`, NUL-terminated.  False when the platform cannot
 * answer, in which case .sys.info reports "" rather than failing the whole
 * call — one unavailable field should not cost the caller the others. */
static bool ray_os_hostname(char* buf, size_t cap) {
    if (cap == 0) return false;
    buf[0] = '\0';
#if defined(RAY_OS_WINDOWS)
    DWORD n = (DWORD)cap;
    if (!GetComputerNameA(buf, &n)) return false;
#else
    if (gethostname(buf, cap) != 0) return false;
    /* POSIX leaves truncation unterminated. */
    buf[cap - 1] = '\0';
#endif
    return buf[0] != '\0';
}

ray_t* ray_sysinfo_fn(ray_t** args, int64_t n) {
    (void)args;
    if (n != 0) return ray_error("arity", ".sys.info takes no arguments");
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 5);
    if (RAY_IS_ERR(keys)) return keys;
    ray_t* vals = ray_list_new(5);
    if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }

#if !defined(RAY_OS_WINDOWS)
    /* cores: the CPUs this process may run on (its affinity mask) */
    int64_t s1 = ray_sym_intern("cores", 5);
    keys = ray_vec_append_take(keys, &s1);
    ray_t* v1 = make_i64((int64_t)ray_cpu_set_count());
    vals = ray_list_append_take(vals, v1); ray_release(v1);

    int64_t s2 = ray_sym_intern("page-size", 9);
    keys = ray_vec_append_take(keys, &s2);
    ray_t* v2 = make_i64(sysconf(_SC_PAGESIZE));
    vals = ray_list_append_take(vals, v2); ray_release(v2);

    int64_t s3 = ray_sym_intern("total-mem", 9);
    keys = ray_vec_append_take(keys, &s3);
    ray_t* v3 = make_i64(ray_sys_total_ram());
    vals = ray_list_append_take(vals, v3); ray_release(v3);
#else
    SYSTEM_INFO si;
    GetSystemInfo(&si);

    int64_t s1 = ray_sym_intern("cores", 5);
    keys = ray_vec_append_take(keys, &s1);
    ray_t* v1 = make_i64((int64_t)si.dwNumberOfProcessors);
    vals = ray_list_append_take(vals, v1); ray_release(v1);

    int64_t s2 = ray_sym_intern("page-size", 9);
    keys = ray_vec_append_take(keys, &s2);
    ray_t* v2 = make_i64((int64_t)si.dwPageSize);
    vals = ray_list_append_take(vals, v2); ray_release(v2);

    int64_t s3 = ray_sym_intern("total-mem", 9);
    keys = ray_vec_append_take(keys, &s3);
    ray_t* v3 = make_i64(ray_sys_total_ram());
    vals = ray_list_append_take(vals, v3); ray_release(v3);
#endif

    /* workers: the threads of the execution pool, main included (the size
     * a default pool would get while none exists; none is created here) */
    int64_t sw = ray_sym_intern("workers", 7);
    keys = ray_vec_append_take(keys, &sw);
    ray_t* vw = make_i64((int64_t)ray_pool_size());
    vals = ray_list_append_take(vals, vw); ray_release(vw);

    /* Process and host identity (#573).  An embedded process previously had
     * no way to name itself: pid plus hostname plus a start timestamp is a
     * diagnosable epoch, where a random token only tells you that two runs
     * differ, not which machine or process either one was. */
    int64_t sp = ray_sym_intern("pid", 3);
    keys = ray_vec_append_take(keys, &sp);
    ray_t* vp = make_i64(ray_os_pid());
    vals = ray_list_append_take(vals, vp); ray_release(vp);

    char host[256];
    int64_t sh = ray_sym_intern("hostname", 8);
    keys = ray_vec_append_take(keys, &sh);
    ray_t* vh = ray_os_hostname(host, sizeof(host)) ? ray_str(host, strlen(host))
                                                    : ray_str("", 0);
    vals = ray_list_append_take(vals, vh); ray_release(vh);

    return ray_dict_new(keys, vals);
}

/* Parse argv into the .sys.args dict.  Recognized launcher flags become
 * typed top-level entries (i64 / bool / str); everything after `--` becomes
 * a str->str `user` subdict via `-k v` / `--k v` pairing.  Auth passwords
 * (-u/-U) are intentionally NOT exposed. */
ray_t* ray_build_sys_args(int argc, char** argv) {
    const char* file = "";
    const char* log  = "";
    int64_t port = 0, cores = 0;
    bool timeit = false, interactive = false, querylog = false;
    int user_start = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { user_start = i + 1; break; }
        else if (strcmp(argv[i], "-i") == 0 || strcmp(argv[i], "--interactive") == 0)
            interactive = true;
        else if ((strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--port") == 0) && i + 1 < argc)
            port = (int64_t)atoll(argv[++i]);
        else if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--cores") == 0) {
            if (i + 1 >= argc)
                return ray_error("rank", ".sys.args: %s requires an argument", argv[i]);
            int64_t v;
            if (!parse_sys_int_arg(argv[++i], true, true, &v))
                return ray_error("domain", ".sys.args: invalid %s value \"%s\"",
                                  argv[i - 1], argv[i]);
            cores = v;
        }
        else if (strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--timeit") == 0) {
            if (i + 1 >= argc)
                return ray_error("rank", ".sys.args: %s requires an argument", argv[i]);
            int64_t v;
            if (!parse_sys_int_arg(argv[++i], false, false, &v))
                return ray_error("domain", ".sys.args: invalid %s value \"%s\"",
                                  argv[i - 1], argv[i]);
            timeit = (v != 0);
        }
        else if (strcmp(argv[i], "-Q") == 0 || strcmp(argv[i], "--querylog") == 0) {
            if (i + 1 >= argc)
                return ray_error("rank", ".sys.args: %s requires an argument", argv[i]);
            int64_t v;
            if (!parse_sys_int_arg(argv[++i], false, false, &v))
                return ray_error("domain", ".sys.args: invalid %s value \"%s\"",
                                  argv[i - 1], argv[i]);
            querylog = (v != 0);
        }
        else if ((strcmp(argv[i], "-f") == 0 || strcmp(argv[i], "--file") == 0) && i + 1 < argc)
            file = argv[++i];
        else if (strcmp(argv[i], "-u") == 0 && i + 1 < argc) i++;   /* skip secret */
        else if (strcmp(argv[i], "-U") == 0 && i + 1 < argc) i++;   /* skip secret */
        else if ((strcmp(argv[i], "-l") == 0 || strcmp(argv[i], "-L") == 0) && i + 1 < argc)
            log = argv[++i];
        else if (strcmp(argv[i], "--log-posts") == 0 && i + 1 < argc)
            i++;   /* journal setting: read it with (.log.status) */
        else if ((strcmp(argv[i], "-m") == 0 || strcmp(argv[i], "--mem") == 0) && i + 1 < argc)
            i++;   /* RAM budget is configured by the launcher, not exposed here */
        else if (strcmp(argv[i], "--query-mem") == 0 && i + 1 < argc)
            i++;   /* likewise */
        else if (strcmp(argv[i], "--query-time") == 0 && i + 1 < argc)
            i++;   /* likewise */
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0 ||
                 strcmp(argv[i], "--version") == 0) { /* ignore */ }
        else file = argv[i];
    }

    /* user subdict (built by upsert so dup keys collapse, last wins) */
    ray_t* uk = ray_sym_vec_new(RAY_SYM_W64, 0);
    ray_t* uv = ray_list_new(0);
    ray_t* user = ray_dict_new(uk, uv);
    if (user_start >= 0) {
        for (int i = user_start; i < argc; ) {
            const char* tok = argv[i];
            if (tok[0] == '-') {
                const char* name = tok; while (*name == '-') name++;
                if (*name == '\0') { i++; continue; }   /* lone - / -- */
                const char* value = "";
                if (i + 1 < argc && argv[i + 1][0] != '-') { value = argv[i + 1]; i += 2; }
                else i += 1;
                ray_t* ka = ray_sym(ray_sym_intern(name, strlen(name)));
                ray_t* va = ray_str(value, strlen(value));
                ray_t* nu = ray_dict_upsert(user, ka, va);
                ray_release(ka); ray_release(va);
                if (RAY_IS_ERR(nu)) {
                    ray_release(nu);                              /* drop the error obj */
                    user = ray_dict_new(ray_sym_vec_new(RAY_SYM_W64, 0), ray_list_new(0));
                    break;                                        /* `user` already freed by upsert */
                }
                user = nu;
            } else {
                i++;   /* bare value with no key — ignore */
            }
        }
    }

    /* top-level dict: 8 entries (file, port, cores, timeit, querylog, interactive, log, user) */
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 8);
    ray_t* vals = ray_list_new(8);

    int64_t k;
    ray_t* v;
    k = ray_sym_intern("file", 4);        keys = ray_vec_append_take(keys, &k);
    v = ray_str(file, strlen(file));      vals = ray_list_append_take(vals, v); ray_release(v);
    k = ray_sym_intern("port", 4);        keys = ray_vec_append_take(keys, &k);
    v = ray_i64(port);                    vals = ray_list_append_take(vals, v); ray_release(v);
    k = ray_sym_intern("cores", 5);       keys = ray_vec_append_take(keys, &k);
    v = ray_i64(cores);                   vals = ray_list_append_take(vals, v); ray_release(v);
    k = ray_sym_intern("timeit", 6);      keys = ray_vec_append_take(keys, &k);
    v = ray_bool(timeit);                 vals = ray_list_append_take(vals, v); ray_release(v);
    k = ray_sym_intern("querylog", 8);    keys = ray_vec_append_take(keys, &k);
    v = ray_bool(querylog);               vals = ray_list_append_take(vals, v); ray_release(v);
    k = ray_sym_intern("interactive", 11);keys = ray_vec_append_take(keys, &k);
    v = ray_bool(interactive);            vals = ray_list_append_take(vals, v); ray_release(v);
    k = ray_sym_intern("log", 3);         keys = ray_vec_append_take(keys, &k);
    v = ray_str(log, strlen(log));        vals = ray_list_append_take(vals, v); ray_release(v);
    k = ray_sym_intern("user", 4);        keys = ray_vec_append_take(keys, &k);
    vals = ray_list_append_take(vals, user);   ray_release(user);

    return ray_dict_new(keys, vals);
}

/* (.sys.args) -- return the application-arguments dict (empty if unset) */
/* The launcher dict is built once at startup; `source` is the one key
 * that changes while the process runs — the file currently being
 * evaluated (the innermost `load`, or the command-line script), by the
 * path that was actually opened, so a script can locate its neighbours
 * from any working directory (#506).  Empty at the REPL, under a pipe,
 * or in a hook or timer outside any file — the same convention as
 * `file`.  bash's $BASH_SOURCE next to $0. */
ray_t* ray_sys_args_fn(ray_t** args, int64_t n) {
    (void)args;
    if (n != 0) return ray_error("domain", ".sys.args takes no arguments");
    ray_t* d = (ray_t*)ray_runtime_get_sys_args();
    ray_t* keys; ray_t* vals;
    if (d) {
        keys = ray_dict_keys(d); ray_retain(keys);   /* append COWs the shared vectors */
        vals = ray_dict_vals(d); ray_retain(vals);
    } else {
        keys = ray_sym_vec_new(RAY_SYM_W64, 1);
        vals = ray_list_new(1);
        if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals)) {   /* each ours: a value released, an error freed */
            if (keys && RAY_IS_ERR(keys)) ray_error_free(keys); else ray_release(keys);
            if (vals && RAY_IS_ERR(vals)) ray_error_free(vals); else ray_release(vals);
            return ray_error("oom", NULL);
        }
    }
    ray_t* nfo = ray_eval_get_nfo();
    ray_t* src = (nfo && !RAY_IS_ERR(nfo)) ? NFO_FILENAME(nfo) : NULL;
    bool is_file = src && !RAY_IS_ERR(src) && src->type == -RAY_STR &&
                   !(ray_str_len(src) == strlen(RAY_NFO_REPL_NAME) &&
                     memcmp(ray_str_ptr(src), RAY_NFO_REPL_NAME, ray_str_len(src)) == 0);
    ray_t* sv = is_file ? (ray_retain(src), src) : ray_str("", 0);
    int64_t k = ray_sym_intern("source", 6);
    /* keys and vals are ours (retained above, or new); a failed append
     * leaves its input with our reference (#1857), released here */
    ray_t* nk = ray_vec_append(keys, &k);
    if (!nk || RAY_IS_ERR(nk)) { ray_release(keys); ray_release(vals); ray_release(sv); return nk ? nk : ray_error("oom", NULL); }
    keys = nk;
    ray_t* nv = ray_list_append(vals, sv); ray_release(sv);
    if (!nv || RAY_IS_ERR(nv)) { ray_release(keys); ray_release(vals); return nv ? nv : ray_error("oom", NULL); }
    vals = nv;
    return ray_dict_new(keys, vals);
}

/* ══════════════════════════════════════════
 * IPC builtins
 * ══════════════════════════════════════════ */

/* (hopen "host:port[:user:password]" [timeout-ms]) → i64 handle.
 * The optional second argument bounds the TCP connect and handshake in
 * milliseconds; omitted leaves the default budget. */
ray_t* ray_hopen_fn(ray_t** args, int64_t n) {
#ifdef RAY_FUZZING
    /* No outbound connections under fuzzing. */
    (void)args; (void)n;
    return ray_error("restricted", "ipc.open disabled under fuzzing");
#else
    if (n < 1 || n > 2)
        return ray_error("rank", ".ipc.open expects 1 or 2 arguments: \"host:port[:user:password]\" [timeout-ms]");
#endif

    ray_t* x = args[0];
    if (!ray_is_atom(x) || x->type != -RAY_STR)
        return ray_error("type", ".ipc.open expects a string \"host:port[:user:password]\", got %s", ray_type_name(x->type));

    /* Optional second argument: an integer connect timeout in
     * milliseconds (0 = use default), or an options dict carrying
     * `timeout`, `compress` (#541), `keepalive` (#589) and/or
     * `transport`. */
    ray_ipc_open_opts_t opts = {
        .timeout_ms         = 0,
        .compress_threshold = RAY_IPC_COMPRESS_AUTO,
        .keepalive_ms       = RAY_IPC_KEEPALIVE_AUTO,
        .transport          = RAY_IPC_XPORT_AUTO,
    };
    if (n == 2) {
        ray_t* err = ray_ipc_parse_open_opts_full(args[1], &opts);
        if (err) return err;
    }

    const char* s = ray_str_ptr(x);
    size_t slen = ray_str_len(x);

    /* Split on colons: host, port and user end at the next ':', and the
     * password is the rest of the string, colons and all (#1947).  A user
     * holds no ':' (the server splits the credentials at the first one).
     * An IPv6 host is written in brackets, "[::1]:port". */
    const char* parts[4] = {0};
    size_t part_lens[4] = {0};
    int n_parts = 0;
    size_t rest = 0;
    if (ray_sock_split_host(s, slen, &parts[0], &part_lens[0], &rest)) {
        n_parts = 1;
        const char* start = s + rest;
        for (size_t i = rest; i <= slen && n_parts < 4; i++) {
            if (i == slen || (s[i] == ':' && n_parts < 3)) {
                parts[n_parts] = start;
                part_lens[n_parts] = (size_t)(&s[i] - start);
                n_parts++;
                start = &s[i + 1];
            }
        }
    }
    if (n_parts < 2) return ray_error("domain", ".ipc.open expects \"host:port[:user:password]\", missing port");

    char host[256];
    if (part_lens[0] >= sizeof(host)) return ray_error("domain", ".ipc.open host too long, got %lld bytes", (long long)part_lens[0]);
    memcpy(host, parts[0], part_lens[0]);
    host[part_lens[0]] = '\0';

    char port_str[8];
    if (part_lens[1] >= sizeof(port_str)) return ray_error("domain", ".ipc.open port field too long, got %lld bytes", (long long)part_lens[1]);
    memcpy(port_str, parts[1], part_lens[1]);
    port_str[part_lens[1]] = '\0';
    /* Strict parse: atoi("1abc") returns 1, silently accepting a malformed
     * port with a numeric prefix.  Require the whole field to be digits. */
    char* endp;
    errno = 0;
    long port_l = strtol(port_str, &endp, 10);
    if (endp == port_str || *endp != '\0')
        return ray_error("domain", ".ipc.open port must be numeric 1..65535, got \"%s\"", port_str);
    if (errno == ERANGE || port_l <= 0 || port_l > 65535)
        return ray_error("domain", ".ipc.open port must be in 1..65535, got \"%s\"", port_str);
    int port = (int)port_l;

    /* A user or password longer than its field is refused, as the host
     * and port are: left empty, a long password was sent as no password
     * at all (#1939). */
    char user[128] = "";
    char password[128] = "";
    if (n_parts >= 4) {
        if (part_lens[2] >= sizeof(user))
            return ray_error("domain", ".ipc.open user too long, got %lld bytes (at most %d)",
                             (long long)part_lens[2], (int)sizeof(user) - 1);
        if (part_lens[3] >= sizeof(password))
            return ray_error("domain", ".ipc.open password too long, got %lld bytes (at most %d)",
                             (long long)part_lens[3], (int)sizeof(password) - 1);
        memcpy(user, parts[2], part_lens[2]);
        user[part_lens[2]] = '\0';
        memcpy(password, parts[3], part_lens[3]);
        password[part_lens[3]] = '\0';
    }

    const char* pw_ptr = (n_parts >= 4) ? password : NULL;
    const char* us_ptr = (n_parts >= 4) ? user : NULL;

    int64_t h = ray_ipc_connect_with(host, (uint16_t)port, us_ptr, pw_ptr, &opts);
    int     connect_errno = errno;
    ray_wipe_secret("open password", password, sizeof password);
    errno = connect_errno;
    /* One message per code (include/rayforce.h lists them): "refused" only
     * for a refused connection, and a code this build does not name says
     * its number rather than guess (#1939). */
    switch (h) {
    case RAY_IPC_ERR_TRANSPORT:
        return ray_error("io", "transport %s unavailable: %s:%d",
                         ray_ipc_xport_policy_name(opts.transport == RAY_IPC_XPORT_AUTO
                                                   ? ray_ipc_xport_policy_get() : opts.transport),
                         host, port);
    case RAY_IPC_ERR_AUTH_NEEDED: return ray_error("access", "server requires authentication");
    case RAY_IPC_ERR_AUTH_FAILED: return ray_error("access", "authentication failed");
    case RAY_IPC_ERR_WIRE:    return ray_error("io", "wire version mismatch: %s:%d", host, port);
    case RAY_IPC_ERR_TIMEOUT: return ray_error("io", "connection timed out: %s:%d", host, port);
    case RAY_IPC_ERR_SOCKET:  return ray_error("io", "connect failed: %s:%d: %s", host, port, strerror(errno));
    case RAY_IPC_ERR_REFUSED: return ray_error("io", "connection refused: %s:%d", host, port);
    case RAY_IPC_ERR_NO_POLL:
        return ray_error("io", "no event loop to connect to %s:%d from: attach a poll with "
                         "ray_poll_create and ray_runtime_set_poll before connecting", host, port);
    case RAY_IPC_ERR_HANDSHAKE:
        /* errno says which: ECONNRESET when the server closed the
         * connection during the handshake, else an unexpected reply. */
        if (errno == ECONNRESET)
            return ray_error("io", "handshake failed: the server closed the connection: %s:%d", host, port);
        return ray_error("io", "handshake failed: unexpected reply from %s:%d", host, port);
    case RAY_IPC_ERR_CREDENTIALS:
        return ray_error("domain", "credentials too long for %s:%d: user:password is at most 254 bytes", host, port);
    case RAY_IPC_ERR_RESOURCES:
        return ray_error("io", "connect failed: out of memory or connection slots: %s:%d", host, port);
    case RAY_IPC_ERR_UPGRADE:
        return ray_error("io", "transport upgrade failed: %s:%d", host, port);
    default:
        if (h < 0) return ray_error("io", "connect failed (code %lld): %s:%d", (long long)h, host, port);
    }

    return make_i64(h);
}

/* (hclose handle) → null */
ray_t* ray_hclose_fn(ray_t* x) {
    if (!ray_is_atom(x) || (x->type != -RAY_I64 && x->type != -RAY_I32))
        return ray_error("type", ".ipc.close expects an i64 or i32 handle, got %s", ray_type_name(x->type));
    int64_t h = (x->type == -RAY_I64) ? x->i64 : x->i32;
    ray_ipc_close(h);
    return RAY_NULL_OBJ;
}

/* (.ipc.send handle msg [timeout-ms]) → result
 *
 * The optional timeout bounds writing the request and waiting for the
 * reply (#589); it does not interrupt a message from the peer evaluated
 * during the wait, so the call can return later than the timeout, and a
 * peer that keeps every receive turn at its bound is not bounded by it.  On
 * expiry the connection is closed — a late reply would otherwise answer
 * the next send — and an `io` error is returned.  0N means no deadline,
 * as if the argument were absent. */
ray_t* ray_hsend_fn(ray_t** args, int64_t n) {
    if (n < 2 || n > 3)
        return ray_error("rank", ".ipc.send expects 2 or 3 arguments: handle msg [timeout-ms]");
    ray_t* handle = args[0];
    ray_t* msg    = args[1];
    if (!ray_is_atom(handle) || (handle->type != -RAY_I64 && handle->type != -RAY_I32))
        return ray_error("type", ".ipc.send expects an i64 or i32 handle, got %s", ray_type_name(handle->type));
    int64_t h = (handle->type == -RAY_I64) ? handle->i64 : handle->i32;

    int64_t timeout_ms = 0;
    if (n == 3) {
        ray_t* t = args[2];
        if (!ray_is_atom(t) || (t->type != -RAY_I64 && t->type != -RAY_I32))
            return ray_error("type", ".ipc.send timeout must be an integer (ms), got %s", ray_type_name(t->type));
        int64_t tv = (t->type == -RAY_I64) ? t->i64
                   : (t->i32 == NULL_I32 ? NULL_I64 : (int64_t)t->i32);
        if (tv != NULL_I64) {
            /* 0 is refused rather than guessed at: "no deadline" or
             * "already expired"? */
            if (tv <= 0)
                return ray_error("domain", ".ipc.send timeout must be > 0 or 0N (none), got %lld", (long long)tv);
            timeout_ms = tv;
        }
    }

    /* Validate message is serializable (reject builtins, etc.); the
     * serializer's own refusal passes through with its code and message */
    ray_serde_fail_clear();
    if (ray_serde_size(msg) <= 0) {
        ray_t* e = ray_serde_fail_error();
        return e ? e : ray_error("type", "message not serializable");
    }
    return ray_ipc_send_timeout(h, msg, timeout_ms);
}

/* (.ipc.send.cb handle msg fn [timeout-ms]) → null (#3167)
 *
 * Sends `msg` as a sync request and returns once it is written or queued;
 * `fn`, a lambda of one argument, gets the reply later from the poll loop
 * (an error as the dict `try` gives), or an `io` error at the timeout or
 * when the connection closes first.  See ray_ipc_send_cb (core/ipc.h). */
ray_t* ray_hsend_cb_fn(ray_t** args, int64_t n) {
    if (n < 3 || n > 4)
        return ray_error("rank", ".ipc.send.cb expects 3 or 4 arguments: handle msg fn [timeout-ms]");
    ray_t* handle = args[0];
    ray_t* msg    = args[1];
    ray_t* fn     = args[2];
    if (!ray_is_atom(handle) || (handle->type != -RAY_I64 && handle->type != -RAY_I32))
        return ray_error("type", ".ipc.send.cb expects an i64 or i32 handle, got %s", ray_type_name(handle->type));
    int64_t h = (handle->type == -RAY_I64) ? handle->i64 : handle->i32;
    if (!fn || fn->type != RAY_LAMBDA)
        return ray_error("type", ".ipc.send.cb expects a lambda of one argument as its callback, got %s",
                         fn ? ray_type_name(fn->type) : "nothing");
    ray_t* params = LAMBDA_PARAMS(fn);
    if (!params || ray_len(params) != 1)
        return ray_error("domain", ".ipc.send.cb: the callback must take exactly 1 argument");

    int64_t timeout_ms = 0;
    if (n == 4) {
        ray_t* t = args[3];
        if (!ray_is_atom(t) || (t->type != -RAY_I64 && t->type != -RAY_I32))
            return ray_error("type", ".ipc.send.cb timeout must be an integer (ms), got %s", ray_type_name(t->type));
        int64_t tv = (t->type == -RAY_I64) ? t->i64
                   : (t->i32 == NULL_I32 ? NULL_I64 : (int64_t)t->i32);
        if (tv != NULL_I64) {
            if (tv <= 0)
                return ray_error("domain", ".ipc.send.cb timeout must be > 0 or 0N (none), got %lld", (long long)tv);
            timeout_ms = tv;
        }
    }

    return ray_ipc_send_cb(h, msg, fn, timeout_ms);
}

/* (.ipc.post handle msg) → null on local send, error on failure.
 * Async fire-and-forget counterpart to (.ipc.send ...): the server runs
 * the message through `.ipc.on.async` (or default eval) and sends NO
 * response, so only a LOCAL send failure is observable here.  It has no
 * deadline: it blocks while the peer's socket does not take the message
 * (see the `.ipc.post` reference), except in the close hook of a connection
 * closed by anything other than `.ipc.close` or shutdown (the peer, a full
 * queue, or a local failure such as an expired deadline), where it raises
 * `io` instead. */
ray_t* ray_hpost_fn(ray_t* handle, ray_t* msg) {
    if (!ray_is_atom(handle) || (handle->type != -RAY_I64 && handle->type != -RAY_I32))
        return ray_error("type", ".ipc.post expects an i64 or i32 handle, got %s", ray_type_name(handle->type));
    int64_t h = (handle->type == -RAY_I64) ? handle->i64 : handle->i32;
    /* Validate message is serializable (reject builtins, etc.); the
     * serializer's own refusal passes through with its code and message */
    ray_serde_fail_clear();
    if (ray_serde_size(msg) <= 0) {
        ray_t* e = ray_serde_fail_error();
        return e ? e : ray_error("type", "message not serializable");
    }
    ray_err_t rc = ray_ipc_send_async(h, msg);
    if (rc != RAY_OK)
        return ray_error("io", "ipc async send failed");
    return RAY_NULL_OBJ;
}

/* (.ipc.handle) → i64 current connection handle inside any `.ipc.on.*`
 * hook, or -1 outside any hook.  Registered variadic so both
 * `(.ipc.handle)` (no args) and `(.ipc.handle 0)` (one arg, ignored)
 * work — matches the convention of `.sys.gc` / `.sys.info`. */
/* Build {handle inbound transport limit_bytes limit_frames queued_bytes
 * queued_frames hwm_bytes} for a live connection. */
static ray_t* ipc_tx_info_dict(int64_t h, const ray_ipc_tx_info_t* ti) {
    static const char* const names[8] = { "handle", "inbound", "transport", "limit_bytes", "limit_frames",
                                          "queued_bytes", "queued_frames", "hwm_bytes" };
    int64_t vals_i[8] = { h, ti->inbound ? 1 : 0, 0, ti->limit_bytes, ti->limit_frames,
                          ti->queued_bytes, ti->queued_frames, ti->hwm_bytes };
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 8);
    ray_t* vals = ray_list_new(8);
    if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals)) {
        if (keys && !RAY_IS_ERR(keys)) ray_release(keys);
        if (vals && !RAY_IS_ERR(vals)) ray_release(vals);
        return ray_error("oom", NULL);
    }
    for (int i = 0; i < 8; i++) {
        int64_t k = ray_sym_intern(names[i], strlen(names[i]));
        keys = ray_vec_append_take(keys, &k);
        if (RAY_IS_ERR(keys)) { ray_release(vals); return keys; }
        /* `inbound` is the direction: accepted here, or opened by .ipc.open;
         * `transport` where its bytes go: `tcp`, `shm` or `rdma`. */
        ray_t* v;
        if (i == 1) v = ray_bool(vals_i[i] != 0);
        else if (i == 2) {
            const char* tn = ray_ipc_xport_kind_name(ti->transport);
            if (!tn) tn = "tcp";
            v = ray_sym(ray_sym_intern(tn, strlen(tn)));
        } else v = make_i64(vals_i[i]);
        vals = ray_list_append_take(vals, v); ray_release(v);
        if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }
    }
    return ray_dict_new(keys, vals);
}

static bool ipc_arg_i64(ray_t* x, int64_t* out) {
    if (!x || !ray_is_atom(x)) return false;
    if (x->type == -RAY_I64) { *out = x->i64; return true; }
    if (x->type == -RAY_I32) { *out = x->i32; return true; }
    return false;
}

/* `(.ipc.handle)` (no args) and `(.ipc.handle 0)` (one arg, ignored)
 * answer the current connection's handle, -1 outside a hook.  Given a
 * LIVE connection handle, `(.ipc.handle h)` instead returns that
 * connection's transmit-queue view (#486): its effective backlog limits,
 * the bytes and frames queued right now, and its high-water mark. */
ray_t* ray_ipc_handle_fn(ray_t** args, int64_t n) {
    int64_t h;
    if (n == 1 && ipc_arg_i64(args[0], &h)) {
        ray_ipc_tx_info_t ti;
        if (ray_ipc_tx_info(h, &ti) == RAY_OK) return ipc_tx_info_dict(h, &ti);
    }
    return make_i64(ray_ipc_current_handle());
}

/* (.ipc.defer [timeout-ms]) -> token (#2334).  Inside `.ipc.on.sync`, defer
 * the reply of the sync request it handles: the hook's value is not sent,
 * reads on the connection pause, and the reply goes out on (.ipc.reply token
 * v), (.ipc.reply.err token msg), or a `limit` error at the timeout (default
 * RAY_IPC_DEFER_DEFAULT_MS).  See core/ipc.c, "Deferred sync replies". */
ray_t* ray_ipc_defer_fn(ray_t** args, int64_t n) {
    if (n > 1) return ray_error("rank", ".ipc.defer expects 0 or 1 arguments: [timeout-ms], got %lld", (long long)n);
    int64_t ms = RAY_IPC_DEFER_DEFAULT_MS;
    if (n == 1 && !ipc_arg_i64(args[0], &ms))
        return ray_error("type", ".ipc.defer expects an i64 or i32 timeout in ms, got %s", ray_type_name(args[0]->type));
    return ray_ipc_defer(ms);
}

/* (.ipc.reply token value) -> true: send `value` as the reply of the deferred
 * request `token` names, and resume reading its connection. */
ray_t* ray_ipc_reply_fn(ray_t* token, ray_t* val) {
    int64_t t;
    if (!ipc_arg_i64(token, &t))
        return ray_error("type", ".ipc.reply expects an i64 token from .ipc.defer, got %s", ray_type_name(token->type));
    return ray_ipc_defer_reply(t, val);
}

/* (.ipc.reply.err token message) -> true: answer the deferred request with an
 * error, the one (raise message) in the hook would have sent. */
ray_t* ray_ipc_reply_err_fn(ray_t* token, ray_t* msg) {
    int64_t t;
    if (!ipc_arg_i64(token, &t))
        return ray_error("type", ".ipc.reply.err expects an i64 token from .ipc.defer, got %s", ray_type_name(token->type));
    if (!msg || msg->type != -RAY_STR)
        return ray_error("type", ".ipc.reply.err expects a string message, got %s", msg ? ray_type_name(msg->type) : "null");
    ray_t* err = ray_error("domain", "%.*s", (int)ray_str_len(msg), ray_str_ptr(msg));
    ray_t* r = ray_ipc_defer_reply(t, err);
    if (err && RAY_IS_ERR(err)) ray_error_free(err);
    return r;
}

/* (.ipc.deferred) -> how many deferred sync requests are outstanding. */
ray_t* ray_ipc_deferred_fn(ray_t** args, int64_t n) {
    (void)args;
    if (n != 0) return ray_error("rank", ".ipc.deferred takes no arguments, got %lld", (long long)n);
    return make_i64(ray_ipc_deferred_count());
}

/* (.ipc.handles) -> a table, one row per open IPC connection of the active
 * poll, inbound and outbound, in handle order (#1158): the keys of
 * (.ipc.handle h) as columns, and `opened`, when the connection was
 * accepted or opened.  Only handshake-complete connections, the set
 * (.ipc.handle h) answers for.  It reads state only, so it is allowed
 * under -U, as .ipc.handle is. */
ray_t* ray_ipc_handles_fn(ray_t** args, int64_t n) {
    (void)args;
    if (n != 0) return ray_error("rank", ".ipc.handles takes no arguments, got %lld", (long long)n);
    enum { NC = 9 };
    static const char* const names[NC] = { "handle", "inbound", "transport", "limit_bytes", "limit_frames",
                                           "queued_bytes", "queued_frames", "hwm_bytes", "opened" };
    static const int8_t types[NC] = { RAY_I64, RAY_BOOL, RAY_SYM, RAY_I64, RAY_I64,
                                      RAY_I64, RAY_I64, RAY_I64, RAY_TIMESTAMP };
    int64_t bound = ray_ipc_handle_bound(), rows = 0;
    ray_ipc_tx_info_t ti;
    for (int64_t h = 0; h < bound; h++)
        if (ray_ipc_tx_info(h, &ti) == RAY_OK) rows++;
    ray_t* cols[NC];
    for (int c = 0; c < NC; c++) {
        cols[c] = types[c] == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, rows) : ray_vec_new(types[c], rows);
        if (!cols[c] || RAY_IS_ERR(cols[c])) {
            for (int j = 0; j < c; j++) ray_release(cols[j]);
            return cols[c] && RAY_IS_ERR(cols[c]) ? cols[c] : ray_error("oom", NULL);
        }
    }
    int64_t r = 0;
    for (int64_t h = 0; h < bound && r < rows; h++) {
        if (ray_ipc_tx_info(h, &ti) != RAY_OK) continue;
        const char* tn = ray_ipc_xport_kind_name(ti.transport);
        if (!tn) tn = "tcp";
        int64_t iv[NC] = { h, 0, ray_sym_intern(tn, strlen(tn)), ti.limit_bytes, ti.limit_frames,
                           ti.queued_bytes, ti.queued_frames, ti.hwm_bytes, ti.opened_ns };
        for (int c = 0; c < NC; c++) {
            if (c == 1) ((uint8_t*)ray_data(cols[c]))[r] = ti.inbound ? 1 : 0;
            else ((int64_t*)ray_data(cols[c]))[r] = iv[c];
        }
        r++;
    }
    ray_t* tbl = ray_table_new(NC);
    for (int c = 0; c < NC; c++) {
        cols[c]->len = r;
        if (tbl && !RAY_IS_ERR(tbl))
            tbl = ray_table_add_col(tbl, ray_sym_intern(names[c], strlen(names[c])), cols[c]);
        ray_release(cols[c]);
    }
    return tbl ? tbl : ray_error("oom", NULL);
}

/* `(.ipc.auto_journal_eval)` answers true while the current evaluation
 * runs inside an auto-journaled IPC request: the engine (or an embedder
 * such as a q-wire layer, through ray_ipc_set_auto_journal_eval) has
 * already journaled the enclosing request and will replay it, so the
 * code it runs must not append frames of its own (`.log.write` refuses
 * with `domain` there).  False everywhere else.  Variadic for the
 * `(.ipc.auto_journal_eval)` call form. */
ray_t* ray_ipc_auto_journal_eval_fn(ray_t** args, int64_t n) {
    (void)args; (void)n;
    return make_bool(ray_ipc_auto_journal_eval() ? 1 : 0);
}

static ray_t* ipc_txlimit_dict(int64_t bytes, int64_t frames) {
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 2);
    ray_t* vals = ray_list_new(2);
    if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals)) {
        if (keys && !RAY_IS_ERR(keys)) ray_release(keys);
        if (vals && !RAY_IS_ERR(vals)) ray_release(vals);
        return ray_error("oom", NULL);
    }
    int64_t k = ray_sym_intern("bytes", 5);  keys = ray_vec_append_take(keys, &k);
    if (RAY_IS_ERR(keys)) { ray_release(vals); return keys; }
    k = ray_sym_intern("frames", 6);         keys = ray_vec_append_take(keys, &k);
    if (RAY_IS_ERR(keys)) { ray_release(vals); return keys; }
    ray_t* v = make_i64(bytes);  vals = ray_list_append_take(vals, v); ray_release(v);
    if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }
    v = make_i64(frames);        vals = ray_list_append_take(vals, v); ray_release(v);
    if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }
    return ray_dict_new(keys, vals);
}

/* (.ipc.txlimit)                 -> {bytes frames}: the process default
 * (.ipc.txlimit bytes [frames])  -> set the default; frames 0 = unlimited
 * (.ipc.txlimit h bytes frames)  -> override one live connection
 * Every form answers with the limits now in force for its target. */
ray_t* ray_ipc_txlimit_fn(ray_t** args, int64_t n) {
    if (n > 3) return ray_error("rank", ".ipc.txlimit takes 0 to 3 arguments, got %lld", (long long)n);
    int64_t a[3] = {0, 0, 0};
    for (int64_t i = 0; i < n; i++)
        if (!ipc_arg_i64(args[i], &a[i]))
            return ray_error("type", ".ipc.txlimit expects integer arguments, got %s", ray_type_name(args[i]->type));
    int64_t bytes, frames;
    if (n == 0) {
        ray_ipc_tx_limit_get(&bytes, &frames);
        return ipc_txlimit_dict(bytes, frames);
    }
    if (n == 3) {
        ray_err_t rc = ray_ipc_tx_limit_set_handle(a[0], a[1], a[2]);
        if (rc == RAY_ERR_DOMAIN)
            return ray_error("domain", ".ipc.txlimit: bytes must be >= %lld and frames >= 0", (long long)RAY_IPC_TX_MIN_BYTES);
        if (rc != RAY_OK)
            return ray_error("domain", ".ipc.txlimit: %lld is not a live connection handle", (long long)a[0]);
        return ipc_txlimit_dict(a[1], a[2]);
    }
    ray_ipc_tx_limit_get(&bytes, &frames);
    bytes = a[0];
    if (n == 2) frames = a[1];
    if (ray_ipc_tx_limit_set(bytes, frames) != RAY_OK)
        return ray_error("domain", ".ipc.txlimit: bytes must be >= %lld and frames >= 0", (long long)RAY_IPC_TX_MIN_BYTES);
    return ipc_txlimit_dict(bytes, frames);
}

/* (.ipc.transport)         -> the process policy: `auto`, `tcp`, `shm` or `rdma`
 * (.ipc.transport 'policy) -> set it; returns the policy set.
 * The policy is what this process offers as a server and asks for as a
 * client (an .ipc.open `transport` option overrides it per connection):
 * `auto` moves a connection to shared memory on one host and to RDMA
 * across hosts when both sides can, else stays on TCP; `tcp` never
 * moves; `shm` and `rdma` move only to that transport. */
ray_t* ray_ipc_transport_fn(ray_t** args, int64_t n) {
    if (n > 1) return ray_error("rank", ".ipc.transport takes 0 or 1 argument, got %lld", (long long)n);
    if (n == 1) {
        ray_t* x = args[0];
        int policy = -1;
        if (x && ray_is_atom(x) && x->type == -RAY_SYM) {
            ray_t* xs = ray_sym_str(x->i64);
            if (xs) policy = ray_ipc_xport_policy_parse(ray_str_ptr(xs), ray_str_len(xs));
        }
        if (policy < 0)
            return ray_error("domain", ".ipc.transport expects `auto`, `tcp`, `shm` or `rdma`");
        ray_ipc_xport_policy_set(policy);
    }
    const char* name = ray_ipc_xport_policy_name(ray_ipc_xport_policy_get());
    return ray_sym(ray_sym_intern(name, strlen(name)));
}

/* (.ipc.rxtime [flag]) — receive timing (#2810): no arg reads it, 0 turns
 * it off, non-zero on.  Answers the setting now in force as i64 (0/1): on
 * a build without it (anything but Linux) it stays 0.  Restricted: it
 * changes how the server reads every connection.  A journaled call keeps
 * the live setting during replay, as .sys.querylog.enable does. */
ray_t* ray_ipc_rxtime_fn(ray_t** args, int64_t n) {
    if (n > 1) return ray_error("rank", ".ipc.rxtime takes 0 or 1 argument, got %lld", (long long)n);
    if (n == 1) {
        if (args[0]->type != -RAY_I64)
            return ray_error("type", ".ipc.rxtime: flag must be i64, got %s", ray_type_name(args[0]->type));
        if (!ray_journal_in_replay()) ray_ipc_rxtime_set(args[0]->i64 != 0);
    }
    return make_i64(ray_ipc_rxtime_on() ? 1 : 0);
}

/* (.ipc.hangup [flag]) — stop a sync request whose client hung up (#2505):
 * no arg reads it, 0 turns it off, non-zero on.  Answers the setting now
 * in force as i64 (0/1).  Off by default (ray_ipc_hangup_cancel_set).
 * Restricted: it changes how the server treats every client.  A journaled
 * call keeps the live setting during replay, as .ipc.rxtime does. */
ray_t* ray_ipc_hangup_fn(ray_t** args, int64_t n) {
    if (n > 1) return ray_error("rank", ".ipc.hangup takes 0 or 1 argument, got %lld", (long long)n);
    if (n == 1) {
        if (args[0]->type != -RAY_I64)
            return ray_error("type", ".ipc.hangup: flag must be i64, got %s", ray_type_name(args[0]->type));
        if (!ray_journal_in_replay()) ray_ipc_hangup_cancel_set(args[0]->i64 != 0);
    }
    return make_i64(ray_ipc_hangup_cancel() ? 1 : 0);
}

/* (.ipc.arrived) — when the IPC request being served arrived: the kernel's
 * receive time of its final byte, as a timestamp (#2810).  Null outside a
 * request, and when it is not known (see .ipc.rxtime).  Inside a nested
 * request it is that request's; its caller's comes back after it. */
ray_t* ray_ipc_arrived_fn(ray_t** args, int64_t n) {
    (void)args;
    if (n != 0) return ray_error("rank", ".ipc.arrived takes no arguments");
    int64_t a = ray_ipc_request_arrived();
    return a > 0 ? ray_timestamp(a) : ray_typed_null(-RAY_TIMESTAMP);
}

ray_t* ray_mc_sub_fn(ray_t** args, int64_t n) {
    if (n < 1 || n > 2)
        return ray_error("domain", ".mc.sub expects 1 or 2 arguments");
    if (!ray_ipc_context_poll())
        return ray_error("domain", ".mc.sub requires a poll IPC context");
    if (!ray_ipc_current_open())
        return ray_error("domain", ".mc.sub requires an active IPC connection");
    ray_t* filter = (n == 2) ? args[1] : RAY_NULL_OBJ;
    return ray_mcast_sub(ray_ipc_active_poll(), ray_ipc_current_handle(), args[0], filter);
}

ray_t* ray_mc_unsub_fn(ray_t* topic) {
    if (!ray_ipc_context_poll())
        return ray_error("domain", ".mc.unsub requires a poll IPC context");
    if (!ray_ipc_current_open()) return RAY_NULL_OBJ;   /* its subscriptions went with it */
    return ray_mcast_unsub(ray_ipc_active_poll(), ray_ipc_current_handle(), topic);
}

ray_t* ray_mc_pub_fn(ray_t* topic, ray_t* payload) {
    return ray_mcast_pub(ray_ipc_active_poll(), topic, payload);
}

ray_t* ray_mc_stats_fn(ray_t** args, int64_t n) {
    (void)args;
    if (n != 0) return ray_error("domain", ".mc.stats takes no arguments");
    return ray_mcast_stats(ray_ipc_active_poll());
}
