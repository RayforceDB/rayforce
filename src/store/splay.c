#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE   /* realpath */
#endif
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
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

#include "core/termesc.h"   /* paths in traces printed escaped (#1935) */
#include "table/dict.h"
#include "splay.h"
#include "core/platform.h"   /* ray_env_flag */
#include "core/runtime.h"
#include "core/pool.h"
#include "mem/sys.h"
#include "store/col.h"
#include "store/enccol.h"
#include "store/encfmt.h"
#include "store/fileio.h"
#include "store/serde.h"
#include "store/stream.h"
#include "table/sym.h"
#include "table/table.h"
#include "table/domain.h"
#include "ops/idxop.h"
#include "core/profile.h"
#include "vec/str.h"
#include "lang/format.h"
#include "ops/hash.h"     /* ray_hash_bytes: the column-name table */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <dirent.h>
#include <errno.h>
#include "core/errpath.h"
/* a path as messages show it: a long one by its tail (#1886) */
#define EPATH(p) ray_err_path((p), (char[RAY_ERR_PATH_MAX + 1]){0})
#include <sys/stat.h>
#include <limits.h>
#include <unistd.h>
#include <time.h>
#include <stdatomic.h>

/* --------------------------------------------------------------------------
 * Splayed table: directory of column files + .d schema file
 *
 * Format:
 *   dir/.d        — RAY_STR vector of column names (self-describing)
 *   dir/<colname> — column file per column; RAY_SYM column cells are
 *                   POSITIONS in the table's symfile (sym-domain spec)
 *
 * No symlink check: local-trust file format; path traversal checks
 * (rejecting '/', '\\', '..', leading '.') cover main attack vector.
 * -------------------------------------------------------------------------- */

/* The slot object of column c: its RAY_ENCCOL, or the plain column.  Never
 * decodes. */
static ray_t* splay_slot(ray_t* tbl, int64_t c) {
    ray_t* e = ray_table_get_col_enc_idx(tbl, c);
    return e ? e : ray_table_col_idx(tbl, c);
}

static bool splay_slot_parted(ray_t* col);
static int8_t splay_slot_type(ray_t* col);
static ray_err_t splay_parted_preflight(ray_t* col);
static const int64_t* splay_part_counts(ray_t* tbl, int64_t* n);
static int64_t splay_slot_rows(ray_t* col, const int64_t* cnt, int64_t ncnt);

/* True when the table has at least one top-level RAY_SYM column — the
 * data that encodes as symfile positions; a parted SYM column and a
 * partition key of symbols are written as one.  SYM data NESTED in list
 * columns serializes as self-contained strings (store/col.c recursive
 * format) and needs no symfile. */
static bool table_has_sym_cols(ray_t* tbl) {
    int64_t nc = ray_table_ncols(tbl);
    ray_col_meta_t m;
    for (int64_t c = 0; c < nc; c++) {
        if (!ray_table_col_meta_idx(tbl, c, &m)) continue;
        if (m.type == RAY_SYM) return true;
        if ((RAY_IS_PARTED(m.type) || m.type == RAY_MAPCOMMON) &&
            splay_slot_type(splay_slot(tbl, c)) == RAY_SYM)
            return true;
    }
    return false;
}

bool ray_splay_has_sym_cols(ray_t* tbl) {
    return table_has_sym_cols(tbl);
}

/* The symfile of SYM column `name` under the per-column layout: the dotfile
 * `<dir>/.<name>.sym` next to the column file (dir: the directory holding
 * the columns, a generation or the table root of a table written once).
 * Column names never start with '.', so the name cannot be a column's; every
 * file derived from a symfile (`.ix`, `.lk`, `.tmp`) carries a suffix past
 * `.sym`, so it cannot be another column's symfile either. */
bool ray_splay_col_sym_path(char* out, size_t cap, const char* dir,
                            const char* name, size_t name_len) {
    if (!out || !cap || !dir || !name) return false;
    int n = snprintf(out, cap, "%s/.%.*s.sym", dir, (int)name_len, name);
    return n > 0 && (size_t)n < cap;
}

ray_t* ray_symfile_opt_parse(ray_t* opts, ray_symfile_t* layout) {
    *layout = RAY_SYMFILE_SHARED;
    if (!opts || opts->type != RAY_DICT) return NULL;
    ray_t* key = ray_sym(ray_sym_intern("symfile", 7));
    if (!key || RAY_IS_ERR(key)) return key ? key : ray_error("oom", NULL);
    ray_t* v = ray_dict_get(opts, key);
    ray_release(key);
    if (!v) return NULL;
    if (RAY_IS_ERR(v)) return v;
    ray_t* s = v->type == -RAY_SYM ? ray_sym_str(v->i64) : NULL;
    bool ok = s && !RAY_IS_ERR(s);
    if (ok && ray_str_len(s) == 6 && memcmp(ray_str_ptr(s), "column", 6) == 0)
        *layout = RAY_SYMFILE_COLUMN;
    else if (!(ok && ray_str_len(s) == 6 && memcmp(ray_str_ptr(s), "shared", 6) == 0))
        ok = false;
    ray_release(v);
    return ok ? NULL : ray_error("domain", "symfile must be 'shared or 'column");
}

ray_t* ray_splay_index_opt_parse(ray_t* opts, ray_index_opt_t* index) {
    *index = RAY_INDEX_ABSENT;
    if (!opts || opts->type != RAY_DICT) return NULL;
    ray_t* key = ray_sym(ray_sym_intern("index", 5));
    if (!key || RAY_IS_ERR(key)) return key ? key : ray_error("oom", NULL);
    ray_t* v = ray_dict_get(opts, key);
    ray_release(key);
    if (!v) return NULL;
    if (RAY_IS_ERR(v)) return v;
    bool ok = v->type == -RAY_BOOL;
    if (ok) *index = v->b8 ? RAY_INDEX_ON : RAY_INDEX_OFF;
    ray_release(v);
    return ok ? NULL : ray_error("domain", "index must be true or false");
}

ray_t* ray_splay_durable_opt_parse(ray_t* opts, bool* durable) {
    *durable = true;
    if (!opts || opts->type != RAY_DICT) return NULL;
    ray_t* key = ray_sym(ray_sym_intern("durable", 7));
    if (!key || RAY_IS_ERR(key)) return key ? key : ray_error("oom", NULL);
    ray_t* v = ray_dict_get(opts, key);
    ray_release(key);
    if (!v) return NULL;
    if (RAY_IS_ERR(v)) return v;
    bool ok = v->type == -RAY_BOOL;
    if (ok) *durable = v->b8 != 0;
    ray_release(v);
    return ok ? NULL : ray_error("domain", "durable must be true or false");
}

/* --------------------------------------------------------------------------
 * ray_splay_save — save a table to a splayed table directory
 * -------------------------------------------------------------------------- */

static bool splay_col_name_safe(const char* name, size_t name_len) {
    return name_len > 0 && name[0] != '.' &&
           !memchr(name, '/', name_len) &&
           !memchr(name, '\\', name_len) &&
           !memchr(name, '\0', name_len);
}

/* A table's column names, each resolved once (one sym-table lock a name),
 * in an open-addressing table over their texts: a save asks it for every
 * name and every file, where comparing each pair resolved both names per
 * pair (quadratic in the columns, a lock per resolve). */
typedef struct {
    ray_t*       blk;    /* one block: the texts' pointers, lengths, slots */
    const char** ptr;
    size_t*      len;
    int64_t*     slot;   /* index into ptr/len, -1 empty */
    uint64_t     mask;
} splay_names_t;

static void splay_names_free(splay_names_t* s) {
    if (s->blk) ray_free(s->blk);
    s->blk = NULL;
}

static int64_t splay_names_probe(const splay_names_t* s, const char* p, size_t n,
                                 uint64_t* at) {
    uint64_t i = ray_hash_bytes(p, n) & s->mask;
    for (; s->slot[i] >= 0; i = (i + 1) & s->mask) {
        int64_t k = s->slot[i];
        if (s->len[k] == n && memcmp(s->ptr[k], p, n) == 0) break;
    }
    *at = i;
    return s->slot[i];
}

/* Resolve `tbl`'s column names into `s`.  A name with no text is left out,
 * as the comparisons skipped it.  With `check`, RAY_ERR_DOMAIN for a name
 * a file cannot carry (splay_col_name_safe) or a repeated name. */
static ray_err_t splay_names_build(ray_t* tbl, splay_names_t* s, bool check) {
    int64_t nc = ray_table_ncols(tbl);
    uint64_t cap = 16;
    while (cap < (uint64_t)nc * 2) cap <<= 1;
    size_t bytes = (size_t)nc * (sizeof(char*) + sizeof(size_t)) + cap * sizeof(int64_t);
    s->blk = ray_alloc(bytes ? bytes : 1);
    if (!s->blk || RAY_IS_ERR(s->blk)) { s->blk = NULL; return RAY_ERR_OOM; }
    s->ptr = (const char**)ray_data(s->blk);
    s->len = (size_t*)(s->ptr + nc);
    s->slot = (int64_t*)(s->len + nc);
    s->mask = cap - 1;
    for (uint64_t i = 0; i < cap; i++) s->slot[i] = -1;
    for (int64_t c = 0; c < nc; c++) {
        ray_t* a = ray_sym_str(ray_table_col_name(tbl, c));
        if (!a || RAY_IS_ERR(a)) continue;
        s->ptr[c] = ray_str_ptr(a);
        s->len[c] = ray_str_len(a);
        if (check && !splay_col_name_safe(s->ptr[c], s->len[c])) return RAY_ERR_DOMAIN;
        uint64_t at;
        if (splay_names_probe(s, s->ptr[c], s->len[c], &at) >= 0) {
            if (check) return RAY_ERR_DOMAIN;
            continue;
        }
        s->slot[at] = c;
    }
    return RAY_OK;
}

static ray_err_t splay_validate_persisted_names(ray_t* tbl) {
    splay_names_t s = {0};
    ray_err_t err = splay_names_build(tbl, &s, true);
    splay_names_free(&s);
    return err;
}

/* Each regular file in `dir` that is not part of table `tbl`: not a
 * dotfile (".d", ".sym", ".sym.lk", ".current", ...), not a column of
 * `tbl`, not a column's `<col>.link` sidecar (store/col.c).  `visit` gets
 * the file's path and name and answers whether to go on.  RAY_ERR_OOM
 * when the names cannot be indexed, RAY_ERR_IO when `dir` cannot be
 * listed; RAY_OK otherwise. */
static ray_err_t splay_each_unlisted(ray_t* tbl, const char* dir,
                                     bool (*visit)(const char* path, const char* name, void* ctx),
                                     void* ctx) {
    splay_names_t s = {0};
    if (splay_names_build(tbl, &s, false) != RAY_OK) {
        splay_names_free(&s);
        return RAY_ERR_OOM;
    }
    DIR* d = opendir(dir);
    if (!d) { splay_names_free(&s); return RAY_ERR_IO; }
    struct dirent* ent;
    uint64_t at;
    while ((ent = readdir(d)) != NULL) {
        const char* n = ent->d_name;
        if (n[0] == '.') continue; /* ".", "..", ".d", ".sym", ".sym.lk" */
        size_t nlen = strlen(n);
        if (splay_names_probe(&s, n, nlen, &at) >= 0) continue;
        /* `<col>.link` sidecars belong to their column while it is listed;
         * ray_col_save already removes a stale sidecar when the column
         * itself is rewritten without a link. */
        if (nlen > 5 && memcmp(n + nlen - 5, ".link", 5) == 0 &&
            splay_names_probe(&s, n, nlen - 5, &at) >= 0)
            continue;
        char p[1024];
        int pl = snprintf(p, sizeof(p), "%s/%s", dir, n);
        if (pl <= 0 || (size_t)pl >= sizeof(p)) continue;
        struct stat st;
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (!visit(p, n, ctx)) break;
    }
    closedir(d);
    splay_names_free(&s);
    return RAY_OK;
}

static bool splay_unlink_visit(const char* path, const char* name, void* ctx) {
    (void)name; (void)ctx;
    unlink(path);
    return true;
}

/* Remove regular files in `dir` that are not part of the just-written
 * table (splay_each_unlisted).  Runs after the .d commit so a stale
 * wider-schema file can never shadow a column (the historical "error:
 * corrupt on re-set" bug).  The symfile and its lock are dotfiles
 * (".sym"/".sym.lk"), so they are kept — and a column legitimately named
 * "sym" is now swept like any other column when it leaves the schema.
 * Out of memory or an unreadable directory: the stale files stay. */
static void splay_sweep_stale(ray_t* tbl, const char* dir) {
    (void)splay_each_unlisted(tbl, dir, splay_unlink_visit, NULL);
}

typedef struct { char name[256]; bool found; } splay_unlisted_t;

static bool splay_first_unlisted_visit(const char* path, const char* name, void* ctx) {
    (void)path;
    splay_unlisted_t* u = ctx;
    snprintf(u->name, sizeof(u->name), "%s", name);
    u->found = true;
    return false;
}

/* The table `tbl` read from the published directory `cur` (the generation
 * .current selects, or the table directory itself) lists every column file
 * there.  No write leaves a regular file its .d does not list (a save
 * sweeps them, a generation is written fresh), so one is a .d shortened by
 * hand: an append would take the short .d as the table, publish a
 * generation without that column and prune the one that holds it.  NULL,
 * or an owned `corrupt` error naming `what` and the column; `io`/`oom` when
 * the directory cannot be checked. */
ray_t* ray_splay_check_unlisted(ray_t* tbl, const char* cur, const char* what) {
    splay_unlisted_t u = { .found = false };
    ray_err_t err = splay_each_unlisted(tbl, cur, splay_first_unlisted_visit, &u);
    if (err != RAY_OK)
        return ray_error(ray_err_code_str(err), "%s: cannot list its column files (%s)",
                         what, ray_err_code_str(err));
    if (!u.found) return NULL;
    return ray_error("corrupt", "%s: column '%.64s' has a file but is not in .d (edited by hand?); "
                     "an append would lose its data; nothing was written", what, u.name);
}

/* A published splayed table may contain more than one physical generation.
 * The small text manifest is the only mutable table-level pointer: data files
 * are written below .generations/<name> first, then .current is replaced with
 * one filesystem rename.  Readers that predate this format continue to use
 * the legacy directory when .current is absent. */
static _Atomic unsigned long splay_generation_seq;
static _Atomic(bool) g_fail_publish_sync;   /* test hook: ray_splay_test_fail_publish_sync */

static ray_err_t splay_current_dir(const char* dir, char* out, size_t out_sz,
                                   bool* active) {
    char manifest[1024];
    int n = snprintf(manifest, sizeof(manifest), "%s/.current", dir);
    if (n < 0 || (size_t)n >= sizeof(manifest) || !out || !active)
        return RAY_ERR_RANGE;
    *active = false;

    FILE* f = fopen(manifest, "rb");
    if (!f) {
        if (errno == ENOENT) return RAY_OK; /* legacy splayed directory */
        return RAY_ERR_IO;
    }

    char rel[512];
    size_t len = fread(rel, 1, sizeof(rel), f);
    bool failed = ferror(f) != 0;
    int closed = fclose(f);
    if (failed || closed != 0 || len == 0 || len >= sizeof(rel)) {
        return RAY_ERR_CORRUPT;
    }
    if (rel[len - 1] == '\n') len--;
    rel[len] = '\0';
    if (strncmp(rel, ".generations/", 13) != 0 ||
        len <= 13 || memchr(rel, '\0', len))
        return RAY_ERR_CORRUPT;
    for (size_t i = 13; i < len; i++)
        if (!((rel[i] >= '0' && rel[i] <= '9') || rel[i] == 'g' || rel[i] == '-'))
            return RAY_ERR_CORRUPT;

    n = snprintf(out, out_sz, "%s/%s", dir, rel);
    if (n < 0 || (size_t)n >= out_sz) return RAY_ERR_RANGE;
    *active = true;
    return RAY_OK;
}

ray_err_t ray_splay_resolve_dir(const char* dir, char* out, size_t out_sz) {
    if (!dir || !out || !out_sz) return RAY_ERR_IO;
    bool active;
    ray_err_t err = splay_current_dir(dir, out, out_sz, &active);
    if (err != RAY_OK || active) return err;
    int n = snprintf(out, out_sz, "%s", dir);
    return n < 0 || (size_t)n >= out_sz ? RAY_ERR_RANGE : RAY_OK;
}

static ray_err_t splay_publish_generation(const char* dir, const char* gen,
                                          bool durable) {
    char manifest[1024], tmp[1024];
    int n = snprintf(manifest, sizeof(manifest), "%s/.current", dir);
    if (n < 0 || (size_t)n >= sizeof(manifest)) return RAY_ERR_RANGE;
    /* The exclusively created generation owns this temporary file. */
    n = snprintf(tmp, sizeof(tmp), "%s/%s/.current.tmp", dir, gen);
    if (n < 0 || (size_t)n >= sizeof(tmp)) return RAY_ERR_RANGE;

    FILE* f = fopen(tmp, "wb");
    if (!f) return RAY_ERR_IO;
    size_t len = strlen(gen);
    bool ok = fwrite(gen, 1, len, f) == len && fputc('\n', f) != EOF;
    if (ok && fflush(f) != 0) ok = false;
    if (fclose(f) != 0) ok = false;
    if (!ok) {
        (void)remove(tmp);
        return RAY_ERR_IO;
    }

    ray_fd_t fd = ray_file_open(tmp, RAY_OPEN_READ | RAY_OPEN_WRITE);
    if (fd == RAY_FD_INVALID) {
        (void)remove(tmp);
        return RAY_ERR_IO;
    }
    ray_err_t err = durable ? ray_file_sync(fd) : RAY_OK;
    ray_file_close(fd);
    if (err != RAY_OK || ray_file_rename(tmp, manifest) != RAY_OK) {
        (void)remove(tmp);
        return RAY_ERR_IO;
    }
    if (!durable) return RAY_OK;
    return atomic_load(&g_fail_publish_sync) ? RAY_ERR_IO : ray_file_sync_dir(manifest);
}

static ray_err_t splay_has_file(const char* dir, const char* name, bool* exists) {
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (n < 0 || (size_t)n >= sizeof(path)) return RAY_ERR_RANGE;
    struct stat st;
    *exists = stat(path, &st) == 0;
    return *exists || errno == ENOENT ? RAY_OK : RAY_ERR_IO;
}

/* Removes what `path` names, best effort.  A link goes, never what it
 * points to: opendir follows a link, so the path is examined with lstat
 * first and only a real directory is descended.  Every caller relies on
 * this: the generation prune (a link placed directly under .generations),
 * the staged-directory removal and the clearing of a failed first write.
 * Whether it went. */
static bool splay_remove_tree_best_effort(const char* path) {
    struct stat top;
#ifdef RAY_OS_WINDOWS
    if (stat(path, &top) != 0) return false;
#else
    if (lstat(path, &top) != 0) return false;
#endif
    if (!S_ISDIR(top.st_mode)) return unlink(path) == 0;
    /* A listing read while its entries are removed may pass some of them
     * over (APFS does, #3461): a directory that is not empty after a pass is
     * listed again, as long as a pass removes something. */
    for (;;) {
        DIR* d = opendir(path);
        if (!d) return unlink(path) == 0;
        bool removed = false;
        struct dirent* entry;
        while ((entry = readdir(d))) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
                continue;
            char child[1024];
            int n = snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
            if (n < 0 || (size_t)n >= sizeof(child)) continue;
            if (splay_remove_tree_best_effort(child)) removed = true;
        }
        closedir(d);
        if (rmdir(path) == 0) return true;
        if (!removed) return false;
    }
}

/* The same, for the native imports' failed staging directories
 * (io/parquet.c, #1298). */
void ray_splay_remove_tree(const char* path) {
    (void)splay_remove_tree_best_effort(path);
}

static bool splay_generation_is_current(const ray_splay_write_t* write) {
    char current[1024];
    bool active = false;
    return write && write->staged && write->dir[0] &&
           splay_current_dir(write->root, current, sizeof(current), &active) == RAY_OK &&
           active && strcmp(current, write->dir) == 0;
}

/* The first write of a table is made in its directory; its columns are the
 * table until the first publish.  From then on readers resolve .current, so
 * the root schema is renamed out of the way (older binaries then fail loudly
 * instead of reading obsolete files) and the columns it names are removed,
 * with their .link sidecars.  Only what the schema names goes: the root also
 * holds the symfile, the lock file, the generations and, for a table written
 * into a database root, the partitions.  .legacy.d goes last, once every
 * file it names is gone, so a cleanup cut short is finished by the next
 * publish. */
static void splay_retire_legacy_schema(const char* root) {
    char schema[1024], retired[1024];
    int n = snprintf(schema, sizeof(schema), "%s/.d", root);
    int m = snprintf(retired, sizeof(retired), "%s/.legacy.d", root);
    if (n < 0 || (size_t)n >= sizeof(schema) ||
        m < 0 || (size_t)m >= sizeof(retired))
        return;
    if (access(schema, F_OK) == 0) {
        (void)unlink(retired);
        if (rename(schema, retired) != 0) {
            (void)unlink(schema);
            return;
        }
    }
    if (access(retired, F_OK) != 0) return;

    ray_t* names = ray_col_load(retired);
    if (!names || RAY_IS_ERR(names)) {
        if (names) ray_error_free(names);
        return;
    }
    bool all_gone = names->type == RAY_STR;
    for (int64_t c = 0; all_gone && c < names->len; c++) {
        size_t len = 0;
        const char* name = ray_str_vec_get(names, c, &len);
        if (!name || !splay_col_name_safe(name, len)) {
            all_gone = false;
            break;
        }
        static const char* const suffix[] = {"", ".link"};
        for (size_t k = 0; k < sizeof(suffix) / sizeof(suffix[0]); k++) {
            char path[1100];
            int pn = snprintf(path, sizeof(path), "%s/%.*s%s", root,
                              (int)len, name, suffix[k]);
            if (pn < 0 || (size_t)pn >= sizeof(path)) { all_gone = false; break; }
            struct stat st;
#ifdef RAY_OS_WINDOWS
            if (stat(path, &st) != 0) continue;
#else
            if (lstat(path, &st) != 0) continue;
#endif
            if (S_ISDIR(st.st_mode)) continue;  /* not a column file */
            if (unlink(path) != 0) all_gone = false;
        }
        /* the column's own symfile (per-column layout) and its index and
         * lock: they describe the root column only */
        static const char* const sym_suffix[] = {"", ".ix", ".ixh", ".lk"};
        char spath[1100];
        if (all_gone && ray_splay_col_sym_path(spath, sizeof(spath), root, name, len)) {
            size_t sl = strlen(spath);
            for (size_t k = 0; all_gone && k < sizeof(sym_suffix) / sizeof(sym_suffix[0]); k++) {
                if (sl + strlen(sym_suffix[k]) >= sizeof(spath)) break;
                memcpy(spath + sl, sym_suffix[k], strlen(sym_suffix[k]) + 1);
                struct stat st;
#ifdef RAY_OS_WINDOWS
                if (stat(spath, &st) != 0) continue;
#else
                if (lstat(spath, &st) != 0) continue;
#endif
                if (!S_ISDIR(st.st_mode) && unlink(spath) != 0) all_gone = false;
            }
        }
    }
    ray_release(names);
    if (all_gone) (void)unlink(retired);
}

/* Every generation but the selected one goes.  A reader that resolved an
 * older one and has not opened all its files yet finds one missing, resolves
 * again and reads the selected generation (see splay_load_impl); files it
 * already mapped stay readable until unmapped.  Removal is best-effort: where
 * an open file cannot be deleted (Windows), the next publish tries again. */
static void splay_prune_generations(const char* root, const char* current) {
    char generations[1024];
    int n = snprintf(generations, sizeof(generations), "%s/.generations", root);
    if (n < 0 || (size_t)n >= sizeof(generations)) return;
    DIR* d = opendir(generations);
    if (!d) return;

    struct dirent* entry;
    while ((entry = readdir(d))) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char rel[256], full[1024];
        int rn = snprintf(rel, sizeof(rel), ".generations/%s", entry->d_name);
        int fn = snprintf(full, sizeof(full), "%s/%s", root, rel);
        if (rn < 0 || (size_t)rn >= sizeof(rel) ||
            fn < 0 || (size_t)fn >= sizeof(full))
            continue;
        if (current && strcmp(rel, current) == 0) continue;
        (void)splay_remove_tree_best_effort(full);
    }
    closedir(d);
}

static ray_err_t splay_validate_save(ray_t* tbl, const char* dir,
                                     const char* sym_path) {
    if (!tbl || RAY_IS_ERR(tbl) || tbl->type != RAY_TABLE) return RAY_ERR_TYPE;
    if (!dir) return RAY_ERR_IO;

    ray_err_t name_err = splay_validate_persisted_names(tbl);
    if (name_err != RAY_OK) return name_err;

    /* Validate every column graph before mkdir, sym-domain growth, or the
     * first per-column atomic rename.  Without this pass, an unsupported
     * value in a later recursive LIST cell can return NYI after earlier
     * columns have already replaced an existing committed generation. */
    int64_t preflight_ncols = ray_table_ncols(tbl);
    bool any_parted = false;
    for (int64_t c = 0; c < preflight_ncols; c++) {
        ray_t* col = splay_slot(tbl, c);
        if (col && RAY_IS_ERR(col)) {           /* a failed decode: its code, message left in the slot */
            ray_err_t derr = ray_err_from_obj(col);
            ray_error_free(col);
            return derr;
        }
        bool parted = splay_slot_parted(col);
        any_parted |= parted;
        ray_err_t err = parted ? splay_parted_preflight(col) : ray_col_save_preflight(col);
        if (err != RAY_OK) return err;
    }
    /* A parted table's columns are written one by one from their segments:
     * every column must come to the same rows (a missing segment counts its
     * partition's rows, which a projection without the key has lost). */
    if (any_parted) {
        int64_t ncnt;
        const int64_t* cnt = splay_part_counts(tbl, &ncnt);
        int64_t want = -1;
        for (int64_t c = 0; c < preflight_ncols; c++) {
            ray_t* col = splay_slot(tbl, c);
            if (!col) continue;
            int64_t n = splay_slot_rows(col, cnt, ncnt);
            if (want < 0) want = n;
            else if (n != want) return RAY_ERR_DOMAIN;
        }
    }

    /* Symfile/column collision guard.  A column is written as `dir/<name>`;
     * the symfile (and its `<sym>.lk` lock) is written at `sym_path`.  A
     * column whose file lands on the symfile path — or its lock path —
     * would clobber it, so reject loudly BEFORE writing anything
     * (MUST-prohibit, not silent skip).
     *
     * This can only happen when a symfile is actually written: the table
     * has SYM columns AND the symfile lives directly in `dir`.  The default
     * symfile is the dotfile ".sym", which no column can be named (dot-led
     * names are rejected up-front by splay_validate_persisted_names), so the
     * default convention never collides —
     * a plain column named "sym" round-trips fine (issue #280).  But an
     * explicit sym_path (3-arg .db.splayed.set) may name anything, so the
     * guard matches the resolved symfile path, not the literal "sym". */
    if (sym_path && table_has_sym_cols(tbl)) {
        size_t dlen = strlen(dir);
        while (dlen > 1 && dir[dlen - 1] == '/') dlen--;
        const char* slash = strrchr(sym_path, '/');
        const char* base  = slash ? slash + 1 : sym_path;
        size_t plen = slash ? (size_t)(slash - sym_path) : 0; /* parent dir */
        while (plen > 1 && sym_path[plen - 1] == '/') plen--;
        if (plen == dlen && memcmp(sym_path, dir, dlen) == 0) {
            size_t blen = strlen(base);
            int64_t nc = ray_table_ncols(tbl);
            for (int64_t c = 0; c < nc; c++) {
                ray_t* na = ray_sym_str(ray_table_col_name(tbl, c));
                if (!na || RAY_IS_ERR(na)) continue;
                const char* n = ray_str_ptr(na);
                size_t nlen = ray_str_len(na);
                if ((nlen == blen && memcmp(n, base, blen) == 0) ||
                    (nlen == blen + 3 && memcmp(n, base, blen) == 0 &&
                     memcmp(n + blen, ".lk", 3) == 0))
                    return RAY_ERR_RESERVED;
            }
        }
    }

    return RAY_OK;
}

static void splay_build_indexes_gens(const char* dir, ray_t* tbl, const uint8_t* gens,
                                     bool auto_index);
static void splay_note_orders(const char* dir, ray_t* tbl, const uint8_t* gens);

/* Distinct-merge SYM column `col`'s vocabulary into `dom` (find-or-append,
 * by a walk of its cells read by range, so an encoded column decodes one
 * vector at a time through its own domain).  A column already over `dom`
 * is merged by construction. */
static ray_err_t splay_merge_vocab(ray_t* col, ray_sym_domain_t* dom) {
    ray_col_src_t src;
    ray_t* berr = ray_col_src_bind(col, &src);
    if (berr) { ray_err_t e = ray_err_from_obj(berr); ray_error_free(berr); return e; }
    /* already merged; a parted source's segments may resolve over other
     * domains (an append's new rows), each range says its own */
    if (src.dom == dom && !src.parted) { ray_col_src_release(&src); return RAY_OK; }
    ray_col_scratch_t scr; ray_col_scratch_init(&scr);
    ray_err_t merr = RAY_OK;
    for (int64_t r = 0; merr == RAY_OK && r < src.len; ) {
        ray_col_range_t v;
        ray_t* rerr = ray_col_range(&src, r, src.len - r, &scr, &v);
        if (rerr) { merr = ray_err_from_obj(rerr); ray_error_free(rerr); break; }
        if (v.n <= 0) { merr = RAY_ERR_CORRUPT; break; }
        for (int64_t i = 0; v.dom != dom && i < v.n; i++) {   /* a range over dom is merged */
            ray_t* str = ray_sym_domain_str(v.dom, ray_read_sym(v.data, i, RAY_SYM, v.attrs));
            if (!str) { merr = RAY_ERR_CORRUPT; break; }
            if (ray_sym_domain_intern_stored(dom, ray_str_ptr(str), ray_str_len(str)) < 0) {
                merr = RAY_ERR_OOM;
                break;
            }
        }
        r += v.n;
    }
    ray_col_scratch_free(&scr);
    ray_col_src_release(&src);
    return merr;
}

static void splay_release_cdoms(ray_sym_domain_t** cdoms, int64_t n) {
    if (!cdoms) return;
    for (int64_t c = 0; c < n; c++)
        if (cdoms[c]) ray_sym_domain_release(cdoms[c]);
    ray_free_raw(cdoms);
}

/* --------------------------------------------------------------------------
 * Parted sources (#1182)
 *
 * A column of a parted table is written through the streaming column writer
 * (store/stream.h), a segment at a time: a plain segment is appended as it
 * is (mapped, never copied), an encoded one is decoded a chunk at a time, a
 * missing one (a hand-built wrapper) stands for its partition's rows as
 * nulls, and the partition key (MAPCOMMON) is written as the column a
 * materialized copy of the table holds, each partition's key repeated over
 * its rows.  No column is held whole: the writer's memory is one chunk, the
 * symbol cache and the index accumulators.
 * -------------------------------------------------------------------------- */

#define SPLAY_PARTED_BATCH RAY_ENC_CHUNK

static _Atomic(int64_t) g_parted_appends;    /* test hook: appends to a writer */
static _Atomic(int64_t) g_parted_max_rows;   /* test hook: the longest append */
int64_t ray_splay_test_parted_appends(void) { return atomic_load(&g_parted_appends); }
int64_t ray_splay_test_parted_max_rows(void) { return atomic_load(&g_parted_max_rows); }
void ray_splay_test_parted_reset(void) {
    atomic_store(&g_parted_appends, 0);
    atomic_store(&g_parted_max_rows, 0);
}

/* The plain parted wrapper behind a slot (itself, or an encoded one's), or NULL. */
static ray_t* splay_parted_wrapper(ray_t* col) {
    if (!col || RAY_IS_ERR(col)) return NULL;
    if (col->type == RAY_ENCCOL)
        return ray_enccol_is_parted(col) ? ray_enccol_of(col)->wrapper : NULL;
    return RAY_IS_PARTED(col->type) ? col : NULL;
}

static bool splay_slot_parted(ray_t* col) {
    return col && !RAY_IS_ERR(col) && (col->type == RAY_MAPCOMMON || splay_parted_wrapper(col));
}

/* The type a slot is written as: a parted column's base type, the partition
 * key's type, else the column's own logical type (0 when unknown). */
static int8_t splay_slot_type(ray_t* col) {
    if (!col || RAY_IS_ERR(col)) return 0;
    if (col->type == RAY_MAPCOMMON) {
        ray_t* kv = ((ray_t**)ray_data(col))[0];
        return kv && !RAY_IS_ERR(kv) ? kv->type : 0;
    }
    ray_t* w = splay_parted_wrapper(col);
    if (w) return (int8_t)RAY_PARTED_BASETYPE(w->type);
    ray_col_meta_t m;
    return ray_col_meta_of(col, &m) ? m.type : 0;
}

/* The table's partition row counts (its MAPCOMMON column), or NULL. */
static const int64_t* splay_part_counts(ray_t* tbl, int64_t* n) {
    *n = 0;
    int64_t nc = ray_table_ncols(tbl);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* col = splay_slot(tbl, c);
        if (!col || RAY_IS_ERR(col) || col->type != RAY_MAPCOMMON) continue;
        ray_t* rc = ((ray_t**)ray_data(col))[1];   /* not-a-table */
        if (!rc || RAY_IS_ERR(rc) || rc->type != RAY_I64) return NULL;
        *n = rc->len;
        return (const int64_t*)ray_data(rc);
    }
    return NULL;
}

/* Rows a slot writes: a missing segment counts its partition's rows. */
static int64_t splay_slot_rows(ray_t* col, const int64_t* cnt, int64_t ncnt) {
    if (col->type == RAY_MAPCOMMON) {
        ray_t* rc = ((ray_t**)ray_data(col))[1];   /* not-a-table */
        int64_t n = 0;
        for (int64_t p = 0; rc && p < rc->len; p++) n += ((const int64_t*)ray_data(rc))[p];
        return n;
    }
    ray_t* w = splay_parted_wrapper(col);
    if (!w) return ray_table_col_nrows(col);
    ray_t** segs = (ray_t**)ray_data(w);
    int64_t n = 0;
    for (int64_t i = 0; i < w->len; i++)
        n += segs[i] ? ray_table_col_nrows(segs[i]) : (cnt && i < ncnt ? cnt[i] : 0);
    return n;
}

/* Whether the writer below takes the slot: its type is a vector type (else
 * nyi), every segment is a plain vector or a single-file encoded column of
 * that type (a segment of another type: domain, a parted one: nyi), and the
 * partition key has a key and a row count per partition. */
static ray_err_t splay_parted_preflight(ray_t* col) {
    int8_t t = splay_slot_type(col);
    if (!ray_is_vector_type(t)) return RAY_ERR_NYI;
    if (col->attrs & RAY_ATTR_SLICE) return RAY_ERR_NYI;
    if (col->type == RAY_MAPCOMMON) {
        ray_t** p = (ray_t**)ray_data(col);   /* not-a-table: keys, row counts */
        return (p[0] && !RAY_IS_ERR(p[0]) && p[1] && !RAY_IS_ERR(p[1]) && p[1]->type == RAY_I64 &&
                p[1]->len == p[0]->len) ? RAY_OK : RAY_ERR_CORRUPT;
    }
    ray_t* w = splay_parted_wrapper(col);
    ray_t** segs = (ray_t**)ray_data(w);
    for (int64_t i = 0; i < w->len; i++) {
        ray_t* s = segs[i];
        if (!s) continue;
        if (RAY_IS_ERR(s)) return ray_err_from_obj(s);
        if (s->type == RAY_ENCCOL && ray_enccol_is_parted(s)) return RAY_ERR_NYI;
        /* a segment read as another type would be copied at the wrong width */
        if ((s->type == RAY_ENCCOL ? ray_enccol_of(s)->type : s->type) != t) return RAY_ERR_DOMAIN;
    }
    return RAY_OK;
}

/* A SYM vector's ids resolve over `dom` (retained; the vector releases it). */
static void splay_sym_set_dom(ray_t* v, ray_sym_domain_t* dom) {
    if (v->sym_domain == dom) return;
    ray_sym_domain_retain(dom);
    ray_sym_domain_release(v->sym_domain);
    v->sym_domain = dom;
}

/* An empty batch of the writer's type: SYM at full width (ids of any
 * source domain), STR grown by appends. */
static ray_t* splay_batch_new(int8_t type) {
    ray_t* b = type == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, SPLAY_PARTED_BATCH)
                               : ray_vec_new(type, SPLAY_PARTED_BATCH);
    if (!b) return ray_error("oom", NULL);
    if (!RAY_IS_ERR(b)) b->len = 0;
    return b;
}

static ray_err_t splay_feed(ray_col_stream_t* w, ray_t* v) {
    if (v->len <= 0) return RAY_OK;
    ray_err_t e = ray_col_stream_append(w, v);
    if (e != RAY_OK) return e;
    atomic_fetch_add(&g_parted_appends, 1);
    int64_t m = atomic_load(&g_parted_max_rows);
    while (v->len > m && !atomic_compare_exchange_weak(&g_parted_max_rows, &m, v->len)) {}
    return RAY_OK;
}

/* n rows of `type`'s null (BOOL and U8: zero, as a ragged flatten fills). */
static ray_err_t splay_feed_nulls(ray_col_stream_t* w, int8_t type, int64_t n) {
    if (n <= 0) return RAY_OK;
    int64_t k = n < SPLAY_PARTED_BATCH ? n : SPLAY_PARTED_BATCH;
    ray_t* b = type == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W32, k) : ray_vec_new(type, k);
    if (!b || RAY_IS_ERR(b)) { if (b) ray_error_free(b); return RAY_ERR_OOM; }
    b->len = k;
    memset(ray_data(b), 0, (size_t)k * ray_sym_elem_size(b->type, b->attrs));
    if (type == RAY_SYM) splay_sym_set_dom(b, w->dom);   /* position 0: the null */
    else if (type != RAY_STR && type != RAY_BOOL && type != RAY_U8)
        for (int64_t i = 0; i < k; i++) ray_vec_set_null(b, i, true);
    ray_err_t e = RAY_OK;
    for (int64_t left = n; e == RAY_OK && left > 0; left -= b->len) {
        b->len = left < k ? left : k;
        e = splay_feed(w, b);
    }
    ray_release(b);
    return e;
}

/* The partition key, each partition's key repeated over its rows. */
static ray_err_t splay_feed_keys(ray_col_stream_t* w, ray_t* mc) {
    ray_t* kv = ((ray_t**)ray_data(mc))[0];
    const int64_t* cnt = (const int64_t*)ray_data(((ray_t**)ray_data(mc))[1]);   /* not-a-table */
    uint8_t esz = ray_sym_elem_size(kv->type, kv->attrs);
    ray_t* b = kv->type == RAY_SYM ? ray_sym_vec_new(kv->attrs & RAY_SYM_W_MASK, SPLAY_PARTED_BATCH)
                                   : ray_vec_new(kv->type, SPLAY_PARTED_BATCH);
    if (!b || RAY_IS_ERR(b)) { if (b) ray_error_free(b); return RAY_ERR_OOM; }
    if (kv->type == RAY_SYM) ray_sym_vec_adopt_domain(b, kv);
    ray_err_t e = RAY_OK;
    for (int64_t p = 0; e == RAY_OK && p < kv->len; p++) {
        if (ray_interrupted()) { e = RAY_ERR_CANCEL; break; }
        int64_t k = cnt[p] < SPLAY_PARTED_BATCH ? cnt[p] : SPLAY_PARTED_BATCH;
        const char* key = (const char*)ray_data(kv) + (size_t)p * esz;
        for (int64_t i = 0; i < k; i++) memcpy((char*)ray_data(b) + (size_t)i * esz, key, esz);
        for (int64_t left = cnt[p]; e == RAY_OK && left > 0; left -= b->len) {
            b->len = left < k ? left : k;
            e = splay_feed(w, b);
        }
    }
    ray_release(b);
    return e;
}

/* A segment the writer cannot take as it is (an encoded one), read by
 * range into chunk-sized batches. */
static ray_err_t splay_feed_ranges(ray_col_stream_t* w, ray_t* seg, int8_t type) {
    ray_col_src_t s;
    ray_t* berr = ray_col_src_bind(seg, &s);
    if (berr) { ray_err_t e = ray_err_from_obj(berr); ray_error_free(berr); return e; }
    ray_col_scratch_t scr; ray_col_scratch_init(&scr);
    uint8_t esz = ray_sym_elem_size(type, type == RAY_SYM ? RAY_SYM_W64 : 0);
    ray_t* b = NULL;
    ray_err_t e = RAY_OK;
    for (int64_t r = 0; e == RAY_OK && r < s.len; ) {
        if (ray_interrupted()) { e = RAY_ERR_CANCEL; break; }
        if (!b) {
            b = splay_batch_new(type);
            if (RAY_IS_ERR(b)) { ray_error_free(b); b = NULL; e = RAY_ERR_OOM; break; }
            if (s.may_null && type != RAY_SYM && type != RAY_STR) b->attrs |= RAY_ATTR_HAS_NULLS;
        }
        ray_col_range_t v;
        ray_t* rerr = ray_col_range(&s, r, s.len - r < SPLAY_PARTED_BATCH - b->len
                                           ? s.len - r : SPLAY_PARTED_BATCH - b->len, &scr, &v);
        if (rerr) { e = ray_err_from_obj(rerr); ray_error_free(rerr); break; }
        if (v.n <= 0) { e = RAY_ERR_CORRUPT; break; }
        if (type == RAY_SYM) {
            if (b->len == 0) splay_sym_set_dom(b, v.dom);
            for (int64_t i = 0; i < v.n; i++)
                ray_write_sym(ray_data(b), b->len + i,
                              (uint64_t)ray_read_sym(v.data, i, RAY_SYM, v.attrs), RAY_SYM, b->attrs);
            b->len += v.n;
        } else if (type == RAY_STR) {
            const ray_str_t* d = (const ray_str_t*)v.data;
            /* On failure the append frees only a COW copy it made, so `b` is
             * still ours and the release after the loop frees it. */
            for (int64_t i = 0; i < v.n; i++) {
                ray_t* nb = ray_str_vec_append(b, ray_str_t_ptr(&d[i], v.str_pool), d[i].len);
                if (!nb) { e = RAY_ERR_OOM; break; }
                if (RAY_IS_ERR(nb)) { e = ray_err_from_obj(nb); ray_error_free(nb); break; }
                b = nb;
            }
            if (e != RAY_OK) break;
        } else {
            memcpy((char*)ray_data(b) + (size_t)b->len * esz, v.data, (size_t)v.n * esz);
            b->len += v.n;
        }
        r += v.n;
        if (b->len == SPLAY_PARTED_BATCH || r == s.len) {
            e = splay_feed(w, b);
            ray_release(b);
            b = NULL;
        }
    }
    if (b) ray_release(b);
    ray_col_scratch_free(&scr);
    ray_col_src_release(&s);
    return e;
}

/* Column `col` (a parted slot) of `tbl` into dir/<name>, at generation
 * `gen`; a SYM column's ids as positions in `dom`. */
static ray_err_t splay_write_parted_col(ray_t* tbl, ray_t* col, const char* dir, int64_t name_id,
                                        uint8_t gen, ray_sym_domain_t* dom, bool durable,
                                        bool auto_index, bool keep_dict) {
    int8_t type = splay_slot_type(col);
    ray_col_stream_t w;
    ray_err_t e = ray_col_stream_open(&w, dir, name_id, type, dom, gen);
    /* the vocabulary is merged already: the domain's count is final, so
     * generation 0 stores positions at its width, as a flat save does */
    if (e == RAY_OK && type == RAY_SYM && gen == 0)
        e = ray_col_stream_sym_width(&w, ray_sym_dict_width(ray_sym_domain_count(dom)));
    if (e == RAY_OK && auto_index) e = ray_col_stream_index_begin(&w, 0);
    w.keep_dict = keep_dict;            /* index: true keeps a generation-2 DICT at any size */
    if (e == RAY_OK && col->type == RAY_MAPCOMMON) {
        e = splay_feed_keys(&w, col);
    } else if (e == RAY_OK) {
        int64_t ncnt;
        const int64_t* cnt = splay_part_counts(tbl, &ncnt);
        ray_t* pw = splay_parted_wrapper(col);
        ray_t** segs = (ray_t**)ray_data(pw);
        for (int64_t i = 0; e == RAY_OK && i < pw->len; i++) {
            ray_t* s = segs[i];
            if (ray_interrupted()) e = RAY_ERR_CANCEL;
            else if (!s) e = splay_feed_nulls(&w, type, cnt && i < ncnt ? cnt[i] : 0);
            else if (s->type == type && !(s->attrs & RAY_ATTR_SLICE)) e = splay_feed(&w, s);
            else e = splay_feed_ranges(&w, s, type);
        }
    }
    if (e == RAY_OK) e = ray_col_stream_close(&w, durable);
    if (e != RAY_OK) ray_col_stream_abort(&w);
    return e;
}

/* Distinct-merge a slot's vocabulary into `dom`: the partition key's keys,
 * else its cells (splay_merge_vocab, which reads a parted column by range,
 * each segment over its own domain). */
static ray_err_t splay_merge_vocab_slot(ray_t* col, ray_sym_domain_t* dom) {
    if (col->type != RAY_MAPCOMMON) return splay_merge_vocab(col, dom);
    ray_t* kv = ((ray_t**)ray_data(col))[0];
    for (int64_t i = 0; i < kv->len; i++) {
        ray_t* s = ray_sym_vec_cell(kv, i);
        if (!s) return RAY_ERR_CORRUPT;
        if (ray_sym_domain_intern_stored(dom, ray_str_ptr(s), ray_str_len(s)) < 0) return RAY_ERR_OOM;
    }
    return RAY_OK;
}

/* Column `col` (a plain or single-file encoded slot) into `path`, in its
 * resolved generation, from the slot object (an encoded slot is read by
 * range for generation 2); a SYM column's ids as positions in `sym_dom`. */
static ray_err_t splay_write_col(ray_t* col, const char* path, const char* name, uint8_t gen,
                                 ray_sym_domain_t* sym_dom, bool durable, bool auto_index,
                                 bool keep_dict) {
    ray_col_meta_t m;
    ray_col_meta_of(col, &m);
    ray_col_write_t w;
    memset(&w, 0, sizeof w);
    ray_t* berr = ray_col_src_bind(col, &w.src);
    if (berr) { ray_err_t e = ray_err_from_obj(berr); ray_error_free(berr); return e; }
    w.name = name;
    w.gen = gen;
    w.target_dom = m.type != RAY_SYM ? NULL : sym_dom;
    w.durable = durable;
    /* Generation 0 persists a chunk zone for numeric columns of at least
     * one chunk (ray_splay_build_indexes); generation 2 records it when
     * the column records no other kind (a stale root records none).
     * Neither when the call's index option is false. */
    uint8_t rec_kind = m.index_kind, rec_flags = 0;
    if (ray_is_vec(col)) ray_col_gen2_index_meta(col, &rec_kind, &rec_flags);
    if (w.gen == 2 && auto_index && ray_zone_acc_supported(m.type) &&
        ray_index_kind_admits(RAY_IDX_CHUNK_ZONE, m.type) && m.len >= RAY_ENC_CHUNK && rec_kind == 0)
        w.index_kind = RAY_IDX_CHUNK_ZONE;
    /* generation 0 builds a STR DICT in the same pass (splay_build_index_col):
     * at least RAY_DICT_MIN_ROWS rows, unless a HASH takes the slot */
    if (w.gen == 2 && auto_index && ray_col_dict_wanted(m.type, m.len) && rec_kind != RAY_IDX_HASH)
        w.index_kind = RAY_IDX_DICT;
    /* index: true keeps that DICT where it makes the file larger than
     * generation 0's; absent leaves it out (ray_encw_finish, #1094) */
    w.keep_dict = keep_dict;
    ray_err_t err = ray_col_save_ctx(&w, path);
    ray_col_src_release(&w.src);
    return err;
}

/* The longest path the store's 1024-byte path buffers hold. */
#define SPLAY_PATH_MAX 1023

/* A save whose paths would not fit: which path (0 the table directory, 1
 * the symfile) and by how many bytes, read by ray_splay_path_over. */
static _Thread_local struct { bool set; int which; int64_t over; } g_splay_path_over;

static void splay_note_path_over(int which, int64_t over) {
    g_splay_path_over.set = true;
    g_splay_path_over.which = which;
    g_splay_path_over.over = over;
}

bool ray_splay_path_over(int* which, int64_t* over) {
    bool set = g_splay_path_over.set;
    if (set) { *which = g_splay_path_over.which; *over = g_splay_path_over.over; }
    g_splay_path_over.set = false;
    return set;
}

/* How many bytes longer than path the kernel's walk of it runs.  Linux
 * bounds only the string a call passes, but macOS refuses a walk whose path,
 * once a symlink in it is expanded, passes MAXPATHLEN (1024 with its NUL):
 * there /tmp is /private/tmp, and a save that fits as written failed with io
 * part way (#2588).  The existing part of an absolute path is
 * measured resolved (realpath of its longest existing ancestor, the rest
 * appended as written); a relative path, or one realpath cannot resolve at
 * any level, is measured as written. */
static int64_t splay_path_extra(const char* path) {
#ifndef __APPLE__
    (void)path;
    return 0;
#else
    if (!path || path[0] != '/') return 0;
    size_t len = strlen(path);
    if (len > SPLAY_PATH_MAX) return 0;
    while (len > 1 && path[len - 1] == '/') len--;   /* trailing slashes */
    char probe[SPLAY_PATH_MAX + 1];
    char real[PATH_MAX];
    memcpy(probe, path, len);
    probe[len] = '\0';
    size_t cut = len;
    for (;;) {
        if (realpath(probe, real)) {
            int64_t extra = (int64_t)strlen(real) - (int64_t)cut;
            return extra > 0 ? extra : 0;
        }
        while (cut > 1 && probe[cut - 1] != '/') cut--;   /* the last component */
        while (cut > 1 && probe[cut - 1] == '/') cut--;   /* its separator */
        if (cut <= 1) return 0;
        probe[cut] = '\0';
    }
#endif
}

/* The longest name a column's files take after dir: the file itself and
 * its .tmp (every generation writes one, the compressed too), a streamed
 * (parted) column's .stream-<name>.pool, or its .stream-<name>.col.g2 when
 * it is compressed (generation 2),
 * a linked column's .link.tmp (written only while the path is one byte
 * shorter than the buffer allows) and a per-column symfile's .tmp. */
static size_t splay_col_path_need(ray_t* col, size_t len, uint8_t gen, bool sym_col) {
    bool streamed = splay_slot_parted(col);
    size_t need = streamed ? (gen == 2 ? len + 16 : len + 14) : len + 5;
    if (!streamed && gen != 2 && col && !RAY_IS_ERR(col) &&
        (col->type == RAY_I32 || col->type == RAY_I64) &&
        (col->attrs & RAY_ATTR_HAS_LINK) && need < len + 11)
        need = len + 11;
    if (sym_col && splay_slot_type(col) == RAY_SYM && need < len + 10)
        need = len + 10;
    return need;
}

/* Every path this save builds fits SPLAY_PATH_MAX: the columns' files, the
 * schema's /.d.tmp, a generation's /.current.tmp and the shared symfile's
 * .tmp and .lk.  Checked before a file is written, so a save that cannot
 * finish starts none (#2588). */
static ray_err_t splay_check_path_lens(ray_t* tbl, const char* dir, const uint8_t* gens,
                                       bool staged, bool sym_col, const char* sym_path) {
    size_t need = staged ? 13 : 7;
    int64_t nc = ray_table_ncols(tbl);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* na = ray_sym_str(ray_table_col_name(tbl, c));
        if (!na) continue;
        size_t n = splay_col_path_need(splay_slot(tbl, c), ray_str_len(na), gens[c], sym_col);
        if (n > need) need = n;
    }
    int64_t over = (int64_t)(strlen(dir) + need) + splay_path_extra(dir) - SPLAY_PATH_MAX;
    if (over > 0) { splay_note_path_over(0, over); return RAY_ERR_RANGE; }
    if (sym_path && !sym_col && table_has_sym_cols(tbl)) {
        over = (int64_t)(strlen(sym_path) + 4) + splay_path_extra(sym_path) - SPLAY_PATH_MAX;
        if (over > 0) { splay_note_path_over(1, over); return RAY_ERR_RANGE; }
    }
    return RAY_OK;
}

ray_err_t ray_splay_fresh_path_over(ray_t* tbl, const char* dir, ray_compress_t mode,
                                    bool sym_col, int64_t* over) {
    *over = 0;
    if (!tbl || RAY_IS_ERR(tbl) || tbl->type != RAY_TABLE || !dir) return RAY_ERR_TYPE;
    /* /.write.lock (ray_splay_write_begin measures it first), longer than
     * the schema's /.d.tmp (7); a fresh directory has no generation */
    size_t need = 12;
    int64_t nc = ray_table_ncols(tbl);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* na = ray_sym_str(ray_table_col_name(tbl, c));
        if (!na) continue;
        ray_t* slot = splay_slot(tbl, c);
        uint8_t g = 0;
        ray_err_t e = ray_col_resolve_gen_err(mode, slot, NULL, ray_str_ptr(na),
                                              ray_str_len(na), &g);
        if (e != RAY_OK) return e;
        size_t n = splay_col_path_need(slot, ray_str_len(na), g, sym_col);
        if (n > need) need = n;
    }
    size_t len = strlen(dir);
    while (len > 1 && dir[len - 1] == '/') len--;
    *over = (int64_t)(len + need) + splay_path_extra(dir) - SPLAY_PATH_MAX;
    return RAY_OK;
}

int64_t ray_splay_read_path_over(ray_t* tbl, const char* dir) {
    size_t need = 9;   /* /.current, longer than /.d */
    int64_t nc = tbl && !RAY_IS_ERR(tbl) && tbl->type == RAY_TABLE ? ray_table_ncols(tbl) : 0;
    for (int64_t c = 0; c < nc; c++) {
        ray_t* na = ray_sym_str(ray_table_col_name(tbl, c));
        if (!na) continue;
        size_t len = ray_str_len(na);
        ray_t* slot = splay_slot(tbl, c);
        /* the sidecar is read only while <column path>.link and its NUL
         * leave a byte of the 1024-byte buffer free (store/col.c), and
         * otherwise silently not: the column would load without its link */
        size_t n = slot && !RAY_IS_ERR(slot) && (slot->type == RAY_I32 || slot->type == RAY_I64) &&
                   (slot->attrs & RAY_ATTR_HAS_LINK) ? len + 7 : len + 1;
        if (n > need) need = n;
    }
    size_t len = dir ? strlen(dir) : 0;
    while (len > 1 && dir[len - 1] == '/') len--;
    return (int64_t)(len + need) + (dir ? splay_path_extra(dir) : 0) - SPLAY_PATH_MAX;
}

/* write: the held lock's state (mode, current generation; receives the
 * resolved generations), or NULL for a private directory. */
static ray_err_t splay_write_table_cols(ray_t* tbl, ray_t* gen_src, const char* dir,
                                        const char* sym_path, bool durable,
                                        bool flush_sym, bool build_indexes,
                                        ray_compress_t mode, ray_splay_write_t* write,
                                        bool sym_col) {
    ray_err_t validation = splay_validate_save(tbl, dir, sym_col ? NULL : sym_path);
    if (validation != RAY_OK) return validation;
    /* the size-gated dictionary and chunk zone this save would build; an
     * index the column already carries follows build_indexes alone */
    bool auto_index = build_indexes && !(write && write->no_auto_index);
    bool keep_dict = auto_index && write && write->keep_dict;
    /* Create directory and any missing parents (mkdir -p semantics).
     * Required for partitioned layouts like "/db/2024.01.01/t/" where the
     * caller hasn't pre-created the date partition. */
    ray_err_t mkdir_err = ray_mkdir_p(dir);
    if (mkdir_err != RAY_OK) return mkdir_err;

    /* 0. Each file's generation, decided once and before anything is
     *    written: the option, else the source (an encoded slot stays 2),
     *    else the destination's current generation (read under its lock
     *    by ray_splay_write_begin). */
    int64_t ncols_res = ray_table_ncols(tbl);
    uint8_t* gens = ray_calloc_raw((size_t)(ncols_res > 0 ? ncols_res : 1));
    if (!gens) return RAY_ERR_OOM;
    for (int64_t c = 0; c < ncols_res; c++) {
        ray_t* na = ray_sym_str(ray_table_col_name(tbl, c));
        if (!na) continue;
        if (write && write->cur_err != RAY_OK &&
            ray_col_resolve_needs_dest(mode, splay_slot(tbl, c))) {
            ray_free_raw(gens);
            return write->cur_err;                         /* inheritance needs the destination */
        }
        if (write && write->keep_gens) { gens[c] = write->keep_gens[c]; continue; }
        ray_err_t gerr = ray_col_resolve_gen_err(mode, splay_slot(gen_src, c),
                                                 write ? write->cur : NULL,
                                                 ray_str_ptr(na), ray_str_len(na), &gens[c]);
        if (gerr != RAY_OK) { ray_free_raw(gens); return gerr; }   /* nothing written yet */
    }
    ray_err_t lerr = splay_check_path_lens(tbl, dir, gens, write && write->staged, sym_col,
                                           sym_path);
    if (lerr != RAY_OK) { ray_free_raw(gens); return lerr; }
    if (write) { ray_free_raw(write->gens); write->gens = gens; write->ngens = ncols_res; }
    ray_err_t ret = RAY_OK;
    ray_t* schema = NULL;

    /* 1. Symfile FIRST — column data must never reference positions the
     *    symfile doesn't persist (crash ordering: sym → columns → .d).
     *
     *    The v1 algorithm, restored (sym-domain spec, "Save"): open or
     *    create the target symfile's domain, distinct-merge every SYM
     *    column's vocabulary into it (append-only — existing positions
     *    stay; the find-or-append rides the cell walk), flush, then
     *    write columns re-encoded as positions during the column pass.
     *    The walk reads each source by range, so an encoded column is
     *    decoded one vector at a time through its own domain.
     *
     *    Skipped entirely for symbol-free tables: nothing to enumerate
     *    (spec: no-symbol-columns exemption). */
    ray_sym_domain_t* dom = NULL;
    ray_sym_domain_t** cdoms = NULL;   /* per-column layout: column c's own, or NULL */
    if (table_has_sym_cols(tbl) && sym_col) {
        /* Per-column layout: every SYM column gets its own symfile next to
         * its column file (ray_splay_col_sym_path), holding that column's
         * vocabulary only, so a scan of one column reads its strings and no
         * other column's.  Same order as the shared layout: each symfile
         * merged and flushed before any column is written. */
        cdoms = ray_calloc_raw((size_t)(ncols_res > 0 ? ncols_res : 1) * sizeof(*cdoms));
        if (!cdoms) { ret = RAY_ERR_OOM; goto out; }
        for (int64_t c = 0; c < ncols_res; c++) {
            ray_t* col = splay_slot(tbl, c);
            if (!col || RAY_IS_ERR(col) || splay_slot_type(col) != RAY_SYM)
                continue;
            ray_t* na = ray_sym_str(ray_table_col_name(tbl, c));
            char cpath[1024];
            if (!na || !ray_splay_col_sym_path(cpath, sizeof(cpath), dir,
                                               ray_str_ptr(na), ray_str_len(na))) {
                ret = RAY_ERR_RANGE;
                goto out;
            }
            cdoms[c] = ray_sym_domain_open_or_create(cpath);
            if (!cdoms[c]) { ret = RAY_ERR_IO; goto out; }
            if (ray_sym_domain_count(cdoms[c]) == 0 &&
                ray_sym_domain_intern(cdoms[c], "", 0) != 0) {   /* see the seeding below */
                ret = RAY_ERR_OOM;
                goto out;
            }
            ray_err_t merr = splay_merge_vocab_slot(col, cdoms[c]);
            if (merr == RAY_OK && flush_sym) merr = ray_sym_domain_flush_append(cdoms[c], durable);
            if (merr != RAY_OK) { ret = merr; goto out; }
        }
    } else if (table_has_sym_cols(tbl)) {
        if (!sym_path) { ret = RAY_ERR_DOMAIN; goto out; } /* SYM columns need a symfile */
        dom = ray_sym_domain_open_or_create(sym_path);
        if (!dom) { ret = RAY_ERR_IO; goto out; }

        /* Empty-vocabulary seeding: a 0-row SYM table merges nothing
         * below, and the flush no-ops at count == disk_count
         * (0 == 0 for a freshly created domain) — no symfile would be
         * written and the table would be unloadable (loud "sym" on
         * load).  Seed the position-0 "" up front so the flush always
         * persists a count>=1 file whenever the table has SYM columns
         * (this also satisfies the position-0 "" invariant; for a
         * non-empty vocabulary the intern is a find hit, a no-op). */
        if (ray_sym_domain_count(dom) == 0 &&
            ray_sym_domain_intern(dom, "", 0) != 0) {
            ret = RAY_ERR_OOM;
            goto out;
        }

        int64_t nc = ray_table_ncols(tbl);
        for (int64_t c = 0; c < nc; c++) {
            ray_t* col = splay_slot(tbl, c);
            if (!col || RAY_IS_ERR(col) || splay_slot_type(col) != RAY_SYM)
                continue;
            ray_err_t merr = splay_merge_vocab_slot(col, dom);
            if (merr != RAY_OK) { ret = merr; goto out; }
        }

        ray_err_t sym_err = flush_sym ? ray_sym_domain_flush_append(dom, durable) : RAY_OK;
        if (sym_err != RAY_OK) { ret = sym_err; goto out; }
    }

    int64_t ncols = ray_table_ncols(tbl);

    /* 2. Write the column files in the caller's unpublished directory, each
     *    in its resolved generation, from the slot object (an encoded slot
     *    is read by range for generation 2). */
    schema = ray_vec_new(RAY_STR, ncols > 0 ? ncols : 1);
    if (!schema || RAY_IS_ERR(schema)) {
        ray_error_free(schema);   /* its error, ours: a release leaves it */
        schema = NULL;
        ret = RAY_ERR_OOM;
        goto out;
    }
    for (int64_t c = 0; c < ncols; c++) {
        ray_t* col = splay_slot(tbl, c);
        if (!col) continue;
        ray_t* name_atom = ray_sym_str(ray_table_col_name(tbl, c));
        if (!name_atom) continue;
        const char* name = ray_str_ptr(name_atom);
        size_t name_len  = ray_str_len(name_atom);
        /* Name safety (dot-led, '/', '\\', NUL) is enforced up-front by
         * splay_validate_persisted_names() at the top of this function, so
         * every name reaching this write loop is already safe. */

        char path[1024];
        int path_len = snprintf(path, sizeof(path), "%s/%.*s", dir,
                                (int)name_len, name);
        if (path_len < 0 || (size_t)path_len >= sizeof(path)) {
            ret = RAY_ERR_RANGE;
            goto out;
        }
        ray_sym_domain_t* sdom = cdoms ? cdoms[c] : dom;
        /* a parted column is streamed a segment at a time, its index with it */
        ray_err_t err = splay_slot_parted(col)
            ? splay_write_parted_col(tbl, col, dir, ray_table_col_name(tbl, c), gens[c],
                                     splay_slot_type(col) == RAY_SYM ? sdom : NULL, durable,
                                     auto_index, keep_dict)
            : splay_write_col(col, path, name, gens[c], sdom, durable, auto_index, keep_dict);
        /* No new .d or .current is published on failure. */
        if (err != RAY_OK) { ret = err; goto out; }
        schema = ray_str_vec_append_take(schema, name, name_len);
        if (!schema || RAY_IS_ERR(schema)) {
            ray_error_free(schema);   /* the input released, its error ours */
            schema = NULL;
            ret = RAY_ERR_OOM;
            goto out;
        }
    }
    if (dom) { ray_sym_domain_release(dom); dom = NULL; }
    splay_release_cdoms(cdoms, ncols_res);
    cdoms = NULL;

    /* Indexes belong to this generation and must precede publication. They are
     * rebuildable accelerators; ray_col_append_index writes the marker last and
     * intentionally does not fsync them again after ray_col_save fsyncs data.
     * Generation-2 files record theirs in the enc header instead. */
    if (build_indexes)
        splay_build_indexes_gens(dir, tbl, gens, auto_index);
    splay_note_orders(dir, tbl, gens);

    /* A cancel before the commit marker leaves nothing committed: the
     * write finish removes what this save created. */
    if (ray_interrupted()) {
        ray_release(schema);
        return RAY_ERR_CANCEL;
    }

    /* 3. .d LAST — the commit marker. */
    {
        char path[1024];
        int path_len = snprintf(path, sizeof(path), "%s/.d", dir);
        if (path_len < 0 || (size_t)path_len >= sizeof(path)) {
            ret = RAY_ERR_RANGE;
            goto out;
        }
        ray_err_t err = durable ? ray_col_save(schema, path)
                                : ray_col_save_bulk(schema, path);
        if (err != RAY_OK) { ret = err; goto out; }
    }

    /* 4. Sweep files that are no longer part of the table. */
    splay_sweep_stale(tbl, dir);

out:
    if (schema) ray_release(schema);
    if (dom) ray_sym_domain_release(dom);
    splay_release_cdoms(cdoms, ncols_res);
    if (!write) ray_free_raw(gens);
    return ret;
}

/* A note on a column names an order column by symbol (RAY_ATTR_ORDER_NOTES):
 * a table that does not vouch for its notes is written as a table whose
 * noted columns carry none, so no file states an order its table never had.
 * Each file's generation is still resolved from the caller's own slots. */
static ray_err_t splay_write_table_impl(ray_t* tbl, const char* dir,
                                        const char* sym_path, bool durable,
                                        bool flush_sym, bool build_indexes,
                                        ray_compress_t mode, ray_splay_write_t* write,
                                        bool sym_col) {
    ray_t* w = (tbl && !RAY_IS_ERR(tbl) && tbl->type == RAY_TABLE)
               ? ray_table_without_order_notes(tbl) : NULL;
    if (w && RAY_IS_ERR(w)) {
        ray_err_t e = ray_err_from_obj(w);
        ray_error_free(w);
        return e;
    }
    ray_err_t e = splay_write_table_cols(w ? w : tbl, tbl, dir, sym_path, durable, flush_sym,
                                         build_indexes, mode, write, sym_col);
    if (w) ray_release(w);
    return e;
}


ray_err_t ray_splay_write_table(ray_t* tbl, const char* dir,
                                 const char* sym_path, bool durable) {
    return splay_write_table_impl(tbl, dir, sym_path, durable, true, true,
                                  RAY_COMPRESS_ABSENT, NULL, false);
}

ray_err_t ray_splay_write_table_ctx(ray_t* tbl, ray_splay_write_t* write,
                                     const char* sym_path, bool durable) {
    return splay_write_table_impl(tbl, write->dir, sym_path, durable, true, true,
                                  write->mode, write, write->sym_col);
}

#ifdef RAY_OS_WINDOWS
#define SPLAY_IS_SEP(c) ((c) == '/' || (c) == '\\')
#else
#define SPLAY_IS_SEP(c) ((c) == '/')
#endif

/* Record the shallowest component of `root` that does not exist yet, so a
 * failed first write can remove the directories it created.  Nothing is
 * recorded when a ".." follows it: root would then lie outside it. */
static void splay_find_missing(const char* root, char* out, size_t out_sz) {
    out[0] = '\0';
    size_t len = strlen(root);
    if (len >= out_sz) return;
    char buf[1024];
    memcpy(buf, root, len + 1);
    struct stat st;
    size_t i = 1;
    for (; i <= len; i++) {
        if (i < len && !SPLAY_IS_SEP(buf[i])) continue;
        char saved = buf[i];
        buf[i] = '\0';
        bool missing = stat(buf, &st) != 0 && errno == ENOENT;
        buf[i] = saved;
        if (missing) break;
    }
    if (i > len) return;
    for (size_t j = i; j < len; j++)
        if (SPLAY_IS_SEP(root[j]) && root[j + 1] == '.' && root[j + 2] == '.' &&
            (root[j + 3] == '\0' || SPLAY_IS_SEP(root[j + 3])))
            return;
    memcpy(out, root, i);
    out[i] = '\0';
}

/* An in-place write goes to a directory that may have been there before this
 * writer: an operator pre-made it, or an earlier first write was killed and
 * left its lock file and partial columns.  Nothing says what else it holds
 * (a database root has no .d either), so a failed write removes only what
 * this writer produced: every entry whose inode was not in the directory
 * when the lock was taken.  Column files are renamed into place, so a
 * leftover this writer rewrote has a new inode and goes with the rest.
 * Taken under the lock, right after it. */
static int splay_ino_cmp(const void* a, const void* b) {
    uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return x < y ? -1 : x > y;
}

static void splay_snapshot_root(ray_splay_write_t* write) {
    write->before = NULL;
    write->nbefore = 0;
    write->before_known = false;
    DIR* d = opendir(write->root);
    if (!d) return;
    size_t cap = 0;
    bool ok = true;
    struct dirent* entry;
    while ((entry = readdir(d))) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char child[1100];
        int n = snprintf(child, sizeof(child), "%s/%s", write->root, entry->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) { ok = false; break; }
        struct stat st;
        if (stat(child, &st) != 0) {
            if (errno == ENOENT) continue;      /* removed while listing */
            ok = false;
            break;
        }
        if (write->nbefore == cap) {
            cap = cap ? cap * 2 : 16;
            uint64_t* grown = ray_realloc_raw(write->before, cap * sizeof(uint64_t));
            if (!grown) { ok = false; break; }
            write->before = grown;
        }
        write->before[write->nbefore++] = (uint64_t)st.st_ino;
    }
    closedir(d);
    if (ok && write->nbefore > 1)
        qsort(write->before, write->nbefore, sizeof(uint64_t), splay_ino_cmp);
    write->before_known = ok;
}

static bool splay_was_there(const ray_splay_write_t* write, uint64_t ino) {
    size_t lo = 0, hi = write->nbefore;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (write->before[mid] < ino) lo = mid + 1;
        else hi = mid;
    }
    return lo < write->nbefore && write->before[lo] == ino;
}

/* A failed first write removes the table directory and every directory begin
 * created above it, so no partition without a schema is left behind.  The
 * lock holder first empties the table directory of what it produced, all
 * but its lock file: everything, when begin created the directory; else
 * what the snapshot does not know.  Without a snapshot nothing goes. */
static void splay_clear_created(const ray_splay_write_t* write) {
    bool all = write->created[0];
    if (!all && !write->before_known) return;
    /* again while a pass removes something: see splay_remove_tree_best_effort */
    for (bool removed = true; removed;) {
        removed = false;
        DIR* d = opendir(write->root);
        if (!d) return;
        struct dirent* entry;
        while ((entry = readdir(d))) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0 ||
                strcmp(entry->d_name, ".write.lock") == 0)
                continue;
            char child[1100];
            int n = snprintf(child, sizeof(child), "%s/%s", write->root, entry->d_name);
            if (n < 0 || (size_t)n >= sizeof(child)) continue;
            if (!all) {
                struct stat st;
                if (stat(child, &st) != 0 || splay_was_there(write, (uint64_t)st.st_ino))
                    continue;
            }
            if (splay_remove_tree_best_effort(child)) removed = true;
        }
        closedir(d);
    }
}

/* Nothing but the lock file left? */
static bool splay_root_is_bare(const ray_splay_write_t* write) {
    DIR* d = opendir(write->root);
    if (!d) return false;
    bool bare = true;
    struct dirent* entry;
    while (bare && (entry = readdir(d))) {
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0 &&
            strcmp(entry->d_name, ".write.lock") != 0)
            bare = false;
    }
    closedir(d);
    return bare;
}

/* Then the lock file goes, last: a waiter on it finds it unlinked and starts
 * over, and a writer that creates a new one keeps the directory, which is
 * then removed only while empty, like every directory above it.  A directory
 * that still holds anything else keeps its lock file too.  Without the lock
 * (begin failed before taking it) nothing but empty directories goes, and
 * the lock file only when nobody can hold it.  Directories above a table
 * directory that was there before the write are not this writer's. */
static void splay_remove_created(const ray_splay_write_t* write, bool unlink_lock) {
    if (!splay_root_is_bare(write)) return;
    if (unlink_lock) {
        char lock[1100];
        int n = snprintf(lock, sizeof(lock), "%s/.write.lock", write->root);
        if (n > 0 && (size_t)n < sizeof(lock)) (void)unlink(lock);
    }
    if (rmdir(write->root) != 0 || !write->created[0]) return;
    size_t stop = strlen(write->created);
    char path[1024];
    memcpy(path, write->root, strlen(write->root) + 1);
    for (;;) {
        size_t k = strlen(path);
        while (k > 0 && !SPLAY_IS_SEP(path[k - 1])) k--;
        if (k == 0 || k - 1 < stop) break;
        path[k - 1] = '\0';
        if (rmdir(path) != 0) break;
    }
}

ray_err_t ray_splay_write_finish(ray_splay_write_t* write, ray_err_t result,
                                  bool durable) {
    /* The last moment a cancel can stop a staged write: its generation is
     * not published yet, so the call reports the cancel and the previous
     * one stays current.  A first write commits in place with its .d, so
     * the writers check before writing it; this check is the deliberate
     * backstop for the .d write itself and for writers yet to come. */
    if (result == RAY_OK && write->staged && ray_interrupted())
        result = RAY_ERR_CANCEL;
    if (result == RAY_OK && write->staged) {
        /* ray_file_sync_dir syncs the PARENT of its argument. */
        char schema[1100];
        snprintf(schema, sizeof(schema), "%s/.d", write->dir);
        if (durable && (ray_file_sync_dir(schema) != RAY_OK ||
                        ray_file_sync_dir(write->dir) != RAY_OK))
            result = RAY_ERR_IO;
        if (result == RAY_OK)
            result = splay_publish_generation(write->root, write->generation, durable);
        if (result == RAY_OK) {
            splay_retire_legacy_schema(write->root);
            splay_prune_generations(write->root, write->generation);
        }
    }
    if (result != RAY_OK && write->staged && write->dir[0] &&
        !splay_generation_is_current(write)) {
        (void)splay_remove_tree_best_effort(write->dir);
    }
    /* A .generations this write made (the table had none: its first
     * generation) and did not publish into goes again, while empty: a write
     * refused after begin (a column's path too long, say) leaves the table's
     * directory as it found it. */
    if (result != RAY_OK && write->made_generations && !splay_generation_is_current(write)) {
        char gens[1100];
        int n = snprintf(gens, sizeof(gens), "%s/.generations", write->root);
        if (n > 0 && (size_t)n < sizeof(gens)) (void)rmdir(gens);
    }
    /* The lock holder clears what it produced in the table directory;
     * without the lock only the empty directories begin created go.  The
     * schema check is repeated here, under the lock: `created` was recorded
     * before the lock was taken, and a stat error in begin must not clear a
     * table another writer published meanwhile. */
    bool locked = write->locked;
    bool drop_created = result != RAY_OK && !write->staged &&
                        (locked || write->created[0]);
    if (drop_created && locked) {
        bool schema = false, current = false;
        if (splay_has_file(write->root, ".d", &schema) != RAY_OK ||
            splay_has_file(write->root, ".current", &current) != RAY_OK ||
            schema || current)
            drop_created = false;
        else
            splay_clear_created(write);
    }
    if (write->before) {
        ray_free_raw(write->before);
        write->before = NULL;
        write->nbefore = 0;
    }
    ray_free_raw(write->gens);
    write->gens = NULL;
    write->ngens = 0;
    bool unlink_lock = locked || write->unlink_lock;
#ifndef RAY_OS_WINDOWS
    /* Under the lock; a writer waiting on it then finds its lock file
     * unlinked and starts over (see ray_splay_write_begin). */
    if (drop_created) splay_remove_created(write, unlink_lock);
#endif
    if (write->lock != RAY_FD_INVALID) {
        if (write->locked) (void)ray_file_unlock(write->lock);
        ray_file_close(write->lock);
        write->lock = RAY_FD_INVALID;
        write->locked = false;
    }
#ifdef RAY_OS_WINDOWS
    /* Windows cannot delete the open lock file. */
    if (drop_created) splay_remove_created(write, unlink_lock);
#endif
    return result;
}

ray_err_t ray_splay_write_begin(const char* dir, ray_splay_write_t* write) {
    memset(write, 0, sizeof(*write));
    write->lock = RAY_FD_INVALID;
    if (!dir || !*dir) return RAY_ERR_IO;
    int n = snprintf(write->root, sizeof(write->root), "%s", dir);
    if (n < 0 || (size_t)n >= sizeof(write->root)) return RAY_ERR_RANGE;
    size_t len = strlen(write->root);
    while (len > 1 && write->root[len - 1] == '/') write->root[--len] = '\0';

    char path[1024];
    int64_t extra = splay_path_extra(write->root);   /* the kernel's walk of it */
    n = snprintf(path, sizeof(path), "%s/.write.lock", write->root);
    if (n < 0 || (size_t)n >= sizeof(path) || n + extra > SPLAY_PATH_MAX) {
        if (n > 0) splay_note_path_over(0, (int64_t)n + extra - SPLAY_PATH_MAX);
        return RAY_ERR_RANGE;
    }
    ray_err_t err = RAY_ERR_IO;
    for (int attempt = 0; attempt < 8 && !write->locked; attempt++) {
        splay_find_missing(write->root, write->created, sizeof(write->created));
        err = ray_mkdir_p(write->root);
        if (err != RAY_OK) {
#ifndef RAY_OS_WINDOWS
            /* A failed first write of a sibling removed a new parent
             * between our mkdirs: create it again. */
            if (errno == ENOENT) continue;
#endif
            return ray_splay_write_finish(write, err, false);
        }
        write->lock = ray_file_open(path, RAY_OPEN_READ | RAY_OPEN_WRITE | RAY_OPEN_CREATE);
        if (write->lock == RAY_FD_INVALID) {
            err = RAY_ERR_IO;
            if (errno == ENOENT) continue;
            return ray_splay_write_finish(write, err, false);
        }
        err = ray_file_lock_ex(write->lock);
        if (err != RAY_OK) {
            /* A wait cut short (EINTR) is retried without waiting.  When
             * that fails for any reason but another holder, locking itself
             * is broken, so nobody holds this lock file either and a
             * directory created for it can go with it (see finish);
             * otherwise it stays, as it would admit a second writer. */
            if (ray_file_trylock_ex(write->lock) == RAY_OK) {
                err = RAY_OK;
            } else {
#ifndef RAY_OS_WINDOWS
                write->unlink_lock = errno != EWOULDBLOCK && errno != EAGAIN &&
                                     write->created[0];
#endif
                return ray_splay_write_finish(write, err, false);
            }
        }
        write->locked = true;
#ifndef RAY_OS_WINDOWS
        /* A failed first write removes the directory with its lock file
         * while holding the lock; a waiter then holds a lock on a file
         * nobody else can find.  Drop it and start over. */
        struct stat held, named;
        if (fstat(write->lock, &held) != 0 || stat(path, &named) != 0 ||
            held.st_ino != named.st_ino || held.st_dev != named.st_dev) {
            (void)ray_file_unlock(write->lock);
            ray_file_close(write->lock);
            write->lock = RAY_FD_INVALID;
            write->locked = false;
            err = RAY_ERR_IO;
        }
#endif
    }
    if (!write->locked) return ray_splay_write_finish(write, err, false);

    bool schema, current;
    err = splay_has_file(write->root, ".d", &schema);
    if (err == RAY_OK) err = splay_has_file(write->root, ".current", &current);
    if (err != RAY_OK) return ray_splay_write_finish(write, err, false);
    write->staged = schema || current;
    /* The destination's current generation, read under the lock: the
     * generation inheritance rule compares against it. */
    write->cur[0] = '\0';
    if (write->staged) {
        /* A failure matters only to a column that inherits from the
         * destination (splay_write_table_impl); explicit modes proceed. */
        write->cur_err = ray_splay_resolve_dir(write->root, write->cur, sizeof write->cur);
        if (write->cur_err != RAY_OK) write->cur[0] = '\0';
    }
    if (!write->staged) {
        splay_snapshot_root(write);
        memcpy(write->dir, write->root, len + 1);
        return RAY_OK;
    }
    /* The generation's own path and its /.current.tmp, measured with the
     * next generation's name before .generations is made: over the limit,
     * the save is refused with the longest directory that fits, as for
     * every other path it builds (#2588).  The loop below checks the name
     * it takes again. */
    {
        char gen[sizeof(write->generation)];
        int g = snprintf(gen, sizeof(gen), ".generations/g-%lu-%lu-%lu", (unsigned long)time(NULL),
                         (unsigned long)getpid(), (unsigned long)atomic_load(&splay_generation_seq));
        int64_t over = (int64_t)len + 1 + (g > 0 ? g : 0) + 13 + extra - SPLAY_PATH_MAX;
        if (over > 0) {
            splay_note_path_over(0, over);
            return ray_splay_write_finish(write, RAY_ERR_RANGE, false);
        }
    }
    n = snprintf(path, sizeof(path), "%s/.generations", write->root);
    if (n < 0 || (size_t)n >= sizeof(path))
        return ray_splay_write_finish(write, RAY_ERR_RANGE, false);
    {
        struct stat gst;
        bool absent = stat(path, &gst) != 0 && errno == ENOENT;
        err = ray_mkdir_p(path);
        if (err != RAY_OK) return ray_splay_write_finish(write, err, false);
        write->made_generations = absent;
    }

    for (;;) {
        unsigned long seq = atomic_fetch_add(&splay_generation_seq, 1);
        snprintf(write->generation, sizeof(write->generation), ".generations/g-%lu-%lu-%lu",
                 (unsigned long)time(NULL), (unsigned long)getpid(), seq);
        n = snprintf(write->dir, sizeof(write->dir), "%s/%s", write->root, write->generation);
        if (n < 0 || (int64_t)n + 13 + extra > SPLAY_PATH_MAX) {   /* and its /.current.tmp */
            if (n > 0) splay_note_path_over(0, (int64_t)n + 13 + extra - SPLAY_PATH_MAX);
            write->dir[0] = '\0';   /* not created: finish removes nothing */
            return ray_splay_write_finish(write, RAY_ERR_RANGE, false);
        }
#ifdef RAY_OS_WINDOWS
        if (CreateDirectoryA(write->dir, NULL)) break;
        if (GetLastError() != ERROR_ALREADY_EXISTS)
#else
        if (mkdir(write->dir, 0755) == 0) break;
        if (errno != EEXIST)
#endif
            return ray_splay_write_finish(write, RAY_ERR_IO, false);
        /* Never reuse an existing generation, including after PID reuse. */
    }
    return RAY_OK;
}

ray_err_t ray_splay_write_begin_mode(const char* dir, ray_compress_t mode,
                                     ray_splay_write_t* write) {
    ray_err_t err = ray_splay_write_begin(dir, write);
    if (err == RAY_OK) write->mode = mode;
    return err;
}

static ray_err_t splay_save_impl(ray_t* tbl, const char* dir,
                                 const char* sym_path, bool durable,
                                 ray_compress_t mode, bool sym_col,
                                 ray_index_opt_t index) {
    /* the per-column layout writes no shared symfile: no collision to check */
    ray_err_t err = splay_validate_save(tbl, dir, sym_col ? NULL : sym_path);
    if (err != RAY_OK) return err;
    ray_splay_write_t write;
    err = ray_splay_write_begin_mode(dir, mode, &write);
    if (err != RAY_OK) return err;
    write.sym_col = sym_col;
    write.no_auto_index = index == RAY_INDEX_OFF;
    write.keep_dict = index == RAY_INDEX_ON;
    err = ray_splay_write_table_ctx(tbl, &write, sym_path, durable);
    return ray_splay_write_finish(&write, err, durable);
}

ray_err_t ray_splay_save(ray_t* tbl, const char* dir, const char* sym_path) {
    return splay_save_impl(tbl, dir, sym_path, true, RAY_COMPRESS_ABSENT, false,
                           RAY_INDEX_ABSENT);
}

ray_err_t ray_splay_save_bulk(ray_t* tbl, const char* dir, const char* sym_path) {
    return splay_save_impl(tbl, dir, sym_path, false, RAY_COMPRESS_ABSENT, false,
                           RAY_INDEX_ABSENT);
}

ray_err_t ray_splay_save_mode(ray_t* tbl, const char* dir, const char* sym_path,
                              ray_compress_t mode) {
    return splay_save_impl(tbl, dir, sym_path, true, mode, false, RAY_INDEX_ABSENT);
}

ray_err_t ray_splay_save_bulk_mode(ray_t* tbl, const char* dir, const char* sym_path,
                                   ray_compress_t mode) {
    return splay_save_impl(tbl, dir, sym_path, false, mode, false, RAY_INDEX_ABSENT);
}

ray_err_t ray_splay_save_layout(ray_t* tbl, const char* dir, const char* sym_path,
                                ray_compress_t mode, ray_symfile_t layout,
                                ray_index_opt_t index, bool durable) {
    return splay_save_impl(tbl, dir, sym_path, durable, mode, layout == RAY_SYMFILE_COLUMN,
                           index);
}

ray_err_t ray_splay_save_staged_bulk(ray_t* tbl, const char* dir, const char* sym_path) {
    return splay_write_table_impl(tbl, dir, sym_path, false, false, false,
                                  RAY_COMPRESS_ABSENT, NULL, false);
}

ray_err_t ray_splay_save_staged_bulk_mode(ray_t* tbl, const char* dir, const char* sym_path,
                                          ray_compress_t mode) {
    return splay_write_table_impl(tbl, dir, sym_path, false, false, false, mode, NULL, false);
}

/* --------------------------------------------------------------------------
 * Append (#1182)
 *
 * The rows of a table are appended to the splayed table published in a
 * directory without loading it: under the table's write lock the current
 * generation is mapped, and each of its columns is written into a new
 * generation through the parted writer above, as a two-segment parted
 * column (the rows on disk, then the new rows), so a column is streamed a
 * segment at a time and its dictionary's codes go to a spill file.  The
 * publish order is a save's: symfile, columns, .d, then .current.
 * -------------------------------------------------------------------------- */

static _Atomic(int64_t) g_link_syncs;   /* test hook: link sidecars an append synced */
int64_t ray_splay_test_link_syncs(void) { return atomic_load(&g_link_syncs); }

/* An injected failure of the directory sync that follows the .current
 * rename (test hook): the commit point has passed when it fails. */
void ray_splay_test_fail_publish_sync(bool on) { atomic_store(&g_fail_publish_sync, on); }
bool ray_splay_test_publish_sync_fails(void) { return atomic_load(&g_fail_publish_sync); }

/* `<from>/<name>.link` copied to `<to>/<name>.link` when it exists: the
 * link a column carries is the target's, whatever the new rows' column.
 * durable: the copy is synced before the generation can be published (its
 * directory entry is synced with the generation's, at the write finish). */
static ray_err_t splay_copy_link(const char* from, const char* to, const char* name, size_t len,
                                 bool durable) {
    char src[1100], dst[1100];
    int a = snprintf(src, sizeof src, "%s/%.*s.link", from, (int)len, name);
    int b = snprintf(dst, sizeof dst, "%s/%.*s.link", to, (int)len, name);
    if (a < 0 || (size_t)a >= sizeof src || b < 0 || (size_t)b >= sizeof dst) return RAY_ERR_RANGE;
    FILE* in = fopen(src, "rb");
    if (!in) return errno == ENOENT ? RAY_OK : RAY_ERR_IO;
    char buf[4096];
    FILE* out = fopen(dst, "wb");
    ray_err_t err = out ? RAY_OK : RAY_ERR_IO;
    size_t n;
    while (err == RAY_OK && (n = fread(buf, 1, sizeof buf, in)) > 0)
        if (fwrite(buf, 1, n, out) != n) err = RAY_ERR_IO;
    if (err == RAY_OK && ferror(in)) err = RAY_ERR_IO;
    fclose(in);
    if (out && fclose(out) != 0 && err == RAY_OK) err = RAY_ERR_IO;
    if (err == RAY_OK && durable) {
        ray_fd_t fd = ray_file_open(dst, RAY_OPEN_READ | RAY_OPEN_WRITE);
        if (fd == RAY_FD_INVALID) err = RAY_ERR_IO;
        else { err = ray_file_sync(fd); ray_file_close(fd); }
        if (err == RAY_OK) atomic_fetch_add(&g_link_syncs, 1);
    }
    return err;
}

static ray_t* splay_append_err(ray_splay_write_t* write, ray_err_t code, ray_t* err) {
    ray_splay_write_finish(write, code, false);
    return err ? err : ray_error(ray_err_code_str(code), "splayed append: the write failed (%s)", ray_err_code_str(code));
}

static ray_t* splay_append_slots(ray_t* tbl, ray_t* old, const char* cur, const char* dir,
                                 bool durable, ray_t** out, bool* sym_col);
/* The reason of a column loader's error, without its own "column <path>: "
 * or "column file: " lead: the loader of a table names the directory and
 * the column already, and a path given twice could push the reason out of
 * the 255-byte message (#1886). */
static const char* splay_col_reason(const char* m) {
    if (strncmp(m, "column file: ", 13) == 0) return m + 13;
    if (strncmp(m, "column \"", 8) == 0) {
        const char* e = strstr(m + 8, "\": ");
        if (e) return e + 3;
    } else if (strncmp(m, "column ", 7) == 0) {
        const char* e = strstr(m + 7, ": ");
        if (e) return e + 2;
    }
    return m;
}

/* The .d schema of the generation directory `dir`: an owned string vector,
 * or the error the loader answers for it.  Reads only the schema file. */
static ray_t* splay_schema_load(const char* dir, bool trace) {
    char path[1024];
    int path_len = snprintf(path, sizeof(path), "%s/.d", dir);
    if (path_len < 0 || (size_t)path_len >= sizeof(path))
        return ray_error("range", "splayed %s: .d schema path exceeds %zu-byte buffer", dir, sizeof(path));
    ray_t* schema = ray_col_load(path);
    if (!schema || RAY_IS_ERR(schema)) {
        if (trace)
            ray_esc_fprintf(stderr, "splayed.get: schema load failed path=%s err=%s\n",
                    path, schema && RAY_IS_ERR(schema) ? ray_err_code(schema) : "io");
        /* the directory, then the loader's own reason (#1886) */
        char codebuf[8];
        const char* code = schema && RAY_IS_ERR(schema) ? ray_err_code(schema) : "io";
        snprintf(codebuf, sizeof(codebuf), "%s", code);
        char why[256];
        const char* sm = schema && RAY_IS_ERR(schema) ? ray_err_msg(schema) : NULL;
        snprintf(why, sizeof why, "%s", sm ? splay_col_reason(sm) : "");
        ray_error_free(schema);
        char dbuf[RAY_ERR_PATH_MAX + 1];
        return why[0]
            ? ray_error(codebuf, "splayed %s: cannot read .d schema: %s", ray_err_path_n(dir, dbuf, 72), why)
            : ray_error(codebuf, "splayed %s: cannot read .d schema", ray_err_path(dir, dbuf));
    }

    if (schema->type != RAY_STR) {
        ray_release(schema);
        /* Leave room for the enclosing table, partition and root in parted.fill. */
        char dbuf[RAY_ERR_PATH_MAX + 1];
        return ray_error("corrupt",
            "splayed %s: .d is not a string vector (pre-cleanup format?)",
            ray_err_path_n(dir, dbuf, 55));
    }
    return schema;
}

static ray_t* splay_load_dom_impl(const char* dir, ray_sym_domain_t* dom,
                                  bool use_mmap, bool col_syms);

ray_t* ray_splay_append(ray_t* tbl, const char* dir, const char* sym_path, bool sym_given,
                        ray_index_opt_t index, bool durable) {
    return ray_splay_append_ex(tbl, dir, sym_path, sym_given, index, durable, NULL);
}

ray_t* ray_splay_append_ex(ray_t* tbl, const char* dir, const char* sym_path, bool sym_given,
                           ray_index_opt_t index, bool durable, bool* published) {
    if (published) *published = false;
    if (!tbl || RAY_IS_ERR(tbl) || tbl->type != RAY_TABLE)
        return ray_error("type", ".db.splayed.append expects a table");
    int64_t nc = ray_table_ncols(tbl);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* col = splay_slot(tbl, c);
        if (col && RAY_IS_ERR(col)) {   /* a failed decode: its code, message left in the slot */
            ray_err_t derr = ray_err_from_obj(col);
            ray_error_free(col);
            return ray_error(ray_err_code_str(derr), "splayed append \"%s\": a column could not be read (%s)", EPATH(dir), ray_err_code_str(derr));
        }
        if (splay_slot_parted(col))
            return ray_error("nyi", ".db.splayed.append: a parted table; write it with "
                             ".db.splayed.set, or append its partitions one at a time");
    }
    ray_err_t err = splay_validate_persisted_names(tbl);
    if (err != RAY_OK) return ray_error(ray_err_code_str(err), "splayed append \"%s\": a column name cannot be stored (%s)", EPATH(dir), ray_err_code_str(err));

    ray_splay_write_t write;
    err = ray_splay_write_begin_mode(dir, RAY_COMPRESS_ABSENT, &write);
    if (err != RAY_OK) return ray_error(ray_err_code_str(err), "splayed append \"%s\": cannot start the write (%s)", EPATH(dir), ray_err_code_str(err));
    write.no_auto_index = index == RAY_INDEX_OFF;
    write.keep_dict = index == RAY_INDEX_ON;
    if (!write.staged) {
        /* no table published there: the rows are the table, as a save writes it */
        err = ray_splay_write_table_ctx(tbl, &write, sym_path, durable);
        err = ray_splay_write_finish(&write, err, durable);
        if (err == RAY_OK && published) *published = true;
        if (err == RAY_ERR_LIMIT) {
            const char* why = ray_col_limit_msg();
            if (why) return ray_error("limit", "%s", why);
        }
        return err == RAY_OK ? NULL : ray_error(ray_err_code_str(err), "splayed append \"%s\": the write failed (%s)", EPATH(dir), ray_err_code_str(err));
    }
    if (write.cur_err != RAY_OK) return splay_append_err(&write, write.cur_err, NULL);

    /* The current generation, mapped: its SYM columns over the table's
     * symfile (or their own); nothing is read but the files' headers. */
    ray_sym_domain_t* dom = NULL;
    struct stat st;
    if (sym_path && stat(sym_path, &st) == 0) {
        dom = ray_sym_domain_open(sym_path);
        if (!dom) {
            char sbuf[RAY_ERR_PATH_MAX + 1];
            return splay_append_err(&write, RAY_ERR_CORRUPT,
                ray_error("corrupt", "symfile %s: unreadable or not a symfile",
                          ray_err_path(sym_path, sbuf)));
        }
    }
    ray_t* old = splay_load_dom_impl(write.cur, dom, true, true);
    if (dom) ray_sym_domain_release(dom);
    if (!old || RAY_IS_ERR(old))
        return splay_append_err(&write, old ? ray_err_from_obj(old) : RAY_ERR_IO, old);
    /* Under .write.lock, before any column or symbol is written: every
     * column file of the published directory is one `old` lists. */
    {
        char what[RAY_ERR_PATH_MAX + 32];
        char dbuf[RAY_ERR_PATH_MAX + 1];
        snprintf(what, sizeof what, "splayed append \"%s\"", ray_err_path(dir, dbuf));
        ray_t* uerr = ray_splay_check_unlisted(old, write.cur, what);
        if (uerr) { ray_release(old); return splay_append_err(&write, ray_err_from_obj(uerr), uerr); }
    }

    ray_t* comb = NULL;
    bool sym_col = false;
    ray_t* serr = splay_append_slots(tbl, old, write.cur, write.dir, durable, &comb, &sym_col);
    if (serr) { ray_release(old); return splay_append_err(&write, ray_err_from_obj(serr), serr); }
    if (sym_col && sym_given) {
        ray_release(comb); ray_release(old);
        return splay_append_err(&write, RAY_ERR_DOMAIN, ray_error("domain",
            ".db.splayed.append: a symfile path for a table whose SYM columns have "
            "symfiles of their own (symfile 'column)"));
    }
    if (ray_table_nrows(tbl) == 0) {
        /* nothing to add: the generation begun goes, the table stays as it is */
        ray_release(comb); ray_release(old);
        ray_splay_write_finish(&write, RAY_ERR_CANCEL, false);
        return NULL;
    }
    write.sym_col = sym_col;
    /* each column keeps the generation of the target's file: a compressed
     * (encoded) column stays generation 2, a plain one 0 */
    int64_t onc = ray_table_ncols(old);
    uint8_t* keep = ray_calloc_raw((size_t)(onc > 0 ? onc : 1));
    if (!keep) { ray_release(comb); ray_release(old); return splay_append_err(&write, RAY_ERR_OOM, NULL); }
    for (int64_t c = 0; c < onc; c++) keep[c] = ray_table_get_col_enc_idx(old, c) ? 2 : 0;
    write.keep_gens = keep;
    (void)ray_col_limit_msg();   /* a stale reason from an earlier save */
    err = splay_write_table_cols(comb, old, write.dir, sym_path, durable, true, true,
                                 RAY_COMPRESS_ABSENT, &write, sym_col);
    write.keep_gens = NULL;
    ray_free_raw(keep);
    ray_release(comb);
    ray_release(old);
    err = ray_splay_write_finish(&write, err, durable);
    /* The commit point is the .current rename.  A failure after it (the
     * directory sync) leaves the rows published: say so, as a retry would
     * append them twice; the caller is told which side it failed on. */
    if (published && (err == RAY_OK || splay_generation_is_current(&write))) *published = true;
    if (err != RAY_OK && splay_generation_is_current(&write))
        return ray_error(ray_err_code_str(err), ".db.splayed.append: the rows were published, "
                         "but making the publication durable failed; reopen the table "
                         "before appending them again");
    if (err == RAY_ERR_LIMIT) {
        const char* why = ray_col_limit_msg();
        if (why) return ray_error("limit", "%s", why);
    }
    return err == RAY_OK ? NULL : ray_error(ray_err_code_str(err), "splayed append \"%s\": the write failed (%s)", EPATH(dir), ray_err_code_str(err));
}

/* The table to write: each of `old`'s columns, in its order, as a
 * two-segment parted column of the rows on disk and the same-named column
 * of `tbl`; the links the target's columns carry copied into `dir`.
 * *sym_col: the target's SYM columns have symfiles of their own. */
static ray_t* splay_append_slots(ray_t* tbl, ray_t* old, const char* cur, const char* dir,
                                 bool durable, ray_t** out, bool* sym_col) {
    int64_t on = ray_table_ncols(old), nn = ray_table_ncols(tbl);
    *out = NULL;
    *sym_col = false;
    /* before the walk over the target's columns, which a target without
     * columns would skip */
    if (on != nn)
        return ray_error("domain", ".db.splayed.append: the table has %lld columns, "
                         "the target %lld", (long long)nn, (long long)on);
    bool own = false, shared = false;
    ray_t* comb = ray_table_new(on > 0 ? on : 1);
    if (!comb || RAY_IS_ERR(comb)) return comb ? comb : ray_error("oom", NULL);
    for (int64_t c = 0; c < on; c++) {
        int64_t name_id = ray_table_col_name(old, c);
        ray_t* na = ray_sym_str(name_id);
        if (!na) { ray_release(comb); return ray_error("corrupt", "splayed append: column %lld has no name", (long long)c); }
        int64_t j = 0;
        while (j < nn && ray_table_col_name(tbl, j) != name_id) j++;
        if (j == nn) {
            ray_release(comb);
            return ray_error("domain", ".db.splayed.append: the table has no column '%.*s', "
                             "which the target has", (int)ray_str_len(na), ray_str_ptr(na));
        }
        ray_t* os = splay_slot(old, c);
        ray_t* ns = splay_slot(tbl, j);
        int8_t ot = splay_slot_type(os), nt = splay_slot_type(ns);
        if (ot != nt) {
            ray_release(comb);
            return ray_error("type", ".db.splayed.append: column '%.*s' is %s on disk, %s in the table",
                             (int)ray_str_len(na), ray_str_ptr(na),
                             ray_type_name(ot), ray_type_name(nt));
        }
        if (!ray_is_vector_type(ot)) {
            ray_release(comb);
            return ray_error("nyi", ".db.splayed.append: column '%.*s' is a %s column",
                             (int)ray_str_len(na), ray_str_ptr(na), ray_type_name(ot));
        }
        if (ot == RAY_SYM) {
            char spath[1100];
            struct stat st;
            bool has = ray_splay_col_sym_path(spath, sizeof spath, cur, ray_str_ptr(na), ray_str_len(na)) &&
                       stat(spath, &st) == 0;
            own |= has; shared |= !has;
        }
        ray_err_t lerr = splay_copy_link(cur, dir, ray_str_ptr(na), ray_str_len(na), durable);
        if (lerr != RAY_OK) { ray_release(comb); return ray_error(ray_err_code_str(lerr), "splayed append \"%s\": cannot link column '%.*s' (%s)", EPATH(dir), (int)ray_str_len(na), ray_str_ptr(na), ray_err_code_str(lerr)); }
        ray_t* w = ray_alloc(2 * sizeof(ray_t*));
        if (!w || RAY_IS_ERR(w)) { ray_release(comb); return w ? w : ray_error("oom", NULL); }
        w->type = (int8_t)(RAY_PARTED_BASE + ot);
        w->len = 2;
        w->attrs = 0;
        memset(w->aux, 0, 16);
        ray_retain(os); ray_retain(ns);
        ((ray_t**)ray_data(w))[0] = os;
        ((ray_t**)ray_data(w))[1] = ns;   /* not-a-table */
        ray_t* next = ray_table_add_col(comb, name_id, w);
        ray_release(w);
        if (!next || RAY_IS_ERR(next)) return next ? next : ray_error("oom", NULL);   /* comb consumed by add_col (#1864) */
        comb = next;
    }
    if (own && shared) {
        ray_release(comb);
        return ray_error("nyi", ".db.splayed.append: a target whose SYM columns mix "
                         "symfiles of their own and the shared one");
    }
    *sym_col = own;
    *out = comb;
    return NULL;
}

/* --------------------------------------------------------------------------
 * splay_load_impl — shared implementation for ray_splay_load / ray_read_splayed
 *
 * When use_mmap is false, columns are loaded via ray_col_load (buddy copy).
 * When use_mmap is true, columns are loaded via ray_col_mmap (zero-copy).
 * The .d schema is always loaded via ray_col_load (small, buddy copy).
 * -------------------------------------------------------------------------- */

/* col_syms: a column's own symfile (the per-column layout) is honoured; a
 * partition of a parted table (ray_read_splayed_dom) refuses one instead,
 * as its segments must all resolve over the table's one domain. */
/* The order_sym field of `col`'s HASH / PART, or NULL. */
static int64_t* splay_order_slot(ray_t* col) {
    if (!col || RAY_IS_ERR(col) || !ray_is_vec(col) || !ray_index_has(col)) return NULL;
    ray_index_t* ix = ray_index_payload(col->index);
    if (ix->built_for_len != col->len) return NULL;
    return ix->kind == RAY_IDX_HASH ? &ix->u.hash.order_sym
         : ix->kind == RAY_IDX_PART ? &ix->u.part.order_sym : NULL;
}

/* A generation-0 region stores the column its HASH / PART is ordered by as
 * the column's position in the table (RAY_IDX_ORDER_POS, set by
 * splay_note_orders): the name it stands for, now the table is read, or
 * none for a position the table does not have. */
static void splay_resolve_orders(ray_t* tbl) {
    int64_t nc = ray_table_ncols(tbl);
    for (int64_t c = 0; c < nc; c++) {
        int64_t* o = splay_order_slot(ray_table_slot_idx(tbl, c));
        if (!o || *o > -2) continue;
        int64_t pos = RAY_IDX_ORDER_POS_OF(*o);
        *o = (pos >= 0 && pos < nc && pos != c) ? ray_table_col_name(tbl, pos) : -1;
    }
}

/* The column files of a table to warm (ray_col_warm): paths [0, n), a
 * pool task per `per` of them. */
typedef struct { const char* const* paths; int64_t n, per; } splay_warm_ctx_t;

static void splay_warm_task(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    const splay_warm_ctx_t* c = raw;
    int64_t a = start * c->per, b = a + c->per < c->n ? a + c->per : c->n;
    for (int64_t i = a; i < b; i++) ray_col_warm(c->paths[i]);
}

/* What the opens of columns [from, len) of `schema` (the .d of `dir`)
 * read, brought into the page cache before they run: a file's open waits
 * on a read or two of a cold device, and one after another the waits add
 * up (tens of milliseconds for a hundred columns); requested together
 * they overlap.  Over the pool's threads, whose reads overlap even where
 * a request without waiting reads nothing; on this thread where the pool
 * takes no tasks (no workers, or this open inside a parallel region).
 * The names are checked by the opens, here only skipped. */
static void splay_warm_cols(const char* dir, ray_t* schema, int64_t from) {
    int64_t n = schema->len - from;
    if (n < 2) return;
    size_t dl = strlen(dir), bytes = (size_t)n * sizeof(char*);
    for (int64_t c = from; c < schema->len; c++) {
        size_t nl = 0;
        if (ray_str_vec_get(schema, c, &nl)) bytes += dl + nl + 2;
    }
    char** paths = ray_alloc_raw(bytes);
    if (!paths) return;
    char* at = (char*)(paths + n);
    int64_t k = 0;
    for (int64_t c = from; c < schema->len; c++) {
        size_t nl = 0;
        const char* name = ray_str_vec_get(schema, c, &nl);
        if (!name || !splay_col_name_safe(name, nl)) continue;
        memcpy(at, dir, dl);
        at[dl] = '/';
        memcpy(at + dl + 1, name, nl);
        at[dl + 1 + nl] = '\0';
        paths[k++] = at;
        at += dl + nl + 2;
    }
    /* the headers requested first, then the pool started (the first ask
     * starts its threads): its start overlaps their reads */
    for (int64_t i = 0; i < k; i++) ray_col_warm_ask(paths[i]);
    ray_pool_t* pool = ray_pool_get();
    if (k >= 2 && ray_pool_par_dispatch_ok(pool, k, 2)) {
        int64_t tasks = k < (int64_t)RAY_POOL_INIT_TASKS ? k : (int64_t)RAY_POOL_INIT_TASKS;
        splay_warm_ctx_t ctx = { (const char* const*)paths, k, (k + tasks - 1) / tasks };
        ray_pool_dispatch_n(pool, splay_warm_task, &ctx, (uint32_t)tasks);
    } else {
        for (int64_t i = 0; i < k; i++) ray_col_warm(paths[i]);
    }
    ray_free_raw(paths);
}

/* A splayed open's warm-up, started by the first column whose open would
 * wait on the device (ray_col_mmap_splayed_cold), over that column and
 * the ones after it.  The opens of the first SPLAY_WARM_ASK columns ask
 * (a mincore each); those all cached, the last column is asked too
 * (splay_last_cold), as a scan keeps the first columns' first pages, which
 * hold data, cached while the other headers leave.  That one cached too,
 * none is warmed. */
enum { SPLAY_WARM_ASK = 3 };
typedef struct { const char* dir; ray_t* schema; int64_t col; bool done, syms; } splay_warm_t;

/* The symfiles the columns [from, len) of `schema` (the .d of `dir`) have
 * (the per-column layout), what their opens read requested at once
 * (ray_sym_domain_warm): the opens, one after another, would each wait on
 * the device in turn.  A column without one costs a failed open. */
static void splay_warm_syms(const char* dir, ray_t* schema, int64_t from) {
    char spath[1100];
    for (int64_t c = from; c < schema->len; c++) {
        size_t nl = 0;
        const char* name = ray_str_vec_get(schema, c, &nl);
        if (name && splay_col_name_safe(name, nl) &&
            ray_splay_col_sym_path(spath, sizeof(spath), dir, name, nl))
            ray_sym_domain_warm(spath);
    }
}

/* The symfiles' reads are queued first: they overlap the column warm-up,
 * and the start of the pool it may need. */
static void splay_warm_rest(void* raw) {
    splay_warm_t* w = raw;
    w->done = true;
    if (w->syms) splay_warm_syms(w->dir, w->schema, w->col);
    splay_warm_cols(w->dir, w->schema, w->col);
}

/* Whether the open of the last column of `schema` (the .d of `dir`) would
 * wait on the device (ray_col_file_cold); a name the opens refuse, no. */
static bool splay_last_cold(const char* dir, ray_t* schema) {
    size_t nl = 0;
    const char* name = ray_str_vec_get(schema, schema->len - 1, &nl);
    char path[1024];
    if (!name || !splay_col_name_safe(name, nl)) return false;
    int pl = snprintf(path, sizeof(path), "%s/%.*s", dir, (int)nl, name);
    return pl > 0 && (size_t)pl < sizeof(path) && ray_col_file_cold(path);
}

static ray_t* splay_load_dom_impl(const char* dir, ray_sym_domain_t* dom,
                                  bool use_mmap, bool col_syms) {
    if (!dir) return ray_error("io", "splayed load: no directory");
    bool trace = ray_env_flag("RAY_CSV_TRACE");
    if (trace)
        ray_esc_fprintf(stderr, "splayed.get: dir=%s mmap=%d\n", dir, use_mmap ? 1 : 0);

    /* Load .d schema */
    ray_t* schema = splay_schema_load(dir, trace);
    if (!schema || RAY_IS_ERR(schema)) return schema ? schema : ray_error("io", NULL);
    char path[1024];
    int path_len;

    int64_t ncols = schema->len;
    /* the warm-up (splay_warm_rest): Linux only, elsewhere ray_col_warm
     * reads nothing.  Also without a pool to take it (-c 1, or this open
     * inside a parallel region): then on this thread (splay_warm_cols) */
#if defined(RAY_OS_LINUX)
    splay_warm_t warm = { dir, schema, 0, false, col_syms };
#else
    splay_warm_t warm = { dir, schema, 0, true, false };
#endif

    ray_t* tbl = ray_table_new(ncols);
    if (!tbl || RAY_IS_ERR(tbl)) {
        ray_release(schema);
        return tbl;
    }
    char rdir[1024];
    bool rdir_done = false, rdir_ok = false;

    /* Load each column */
    for (int64_t c = 0; c < ncols; c++) {
        size_t name_len = 0;
        const char* name = ray_str_vec_get(schema, c, &name_len);
        if (!name) {
            ray_release(schema);
            ray_release(tbl);
            return ray_error("corrupt", "splayed %s: unreadable .d entry %lld",
                             dir, (long long)c);
        }

        /* Reject names with path separators, traversal, or starting with '.'
         * — these indicate a corrupt/hand-tampered .d. */
        if (!splay_col_name_safe(name, name_len)) {
            ray_release(schema);
            ray_release(tbl);
            return ray_error("corrupt",
                "splayed %s: invalid column name in .d entry %lld",
                dir, (long long)c);
        }

        int64_t name_id = ray_sym_intern(name, name_len);

        path_len = snprintf(path, sizeof(path), "%s/%.*s", dir, (int)name_len, name);
        if (path_len < 0 || (size_t)path_len >= sizeof(path)) {
            ray_release(schema);
            ray_release(tbl);
            return ray_error("range", "splayed %s: column path for entry %lld exceeds %zu-byte buffer",
                             dir, (long long)c, sizeof(path));
        }

        /* A column written with the per-column layout resolves over its
         * own symfile, `<dir>/.<name>.sym` (ray_splay_col_sym_path), in
         * place of the table's.  The name is a dotfile no column can have,
         * and only that layout's writers make it. */
        ray_sym_domain_t* cdom = NULL;
        {
            char spath[1100];
            struct stat sst;
            /* A failure shows at most 72 bytes of a path, so the column
             * name, the reason and parted.fill's context fit with it. */
            if (!ray_splay_col_sym_path(spath, sizeof(spath), dir, name, name_len)) {
                char pbuf[RAY_ERR_PATH_MAX + 1];
                ray_release(schema);
                ray_release(tbl);
                return ray_error("range", "splayed %s: symfile path for column '%.*s' is too long",
                                 ray_err_path_n(dir, pbuf, 72), (int)name_len, name);
            }
            int sr = stat(spath, &sst);
            if (sr == 0 && !col_syms) {
                char pbuf[RAY_ERR_PATH_MAX + 1];
                ray_release(schema);
                ray_release(tbl);
                return ray_error("nyi", "splayed %s: column '%.*s' has a symfile of its own "
                                 "(symfile 'column), which a partition does not take",
                                 ray_err_path_n(dir, pbuf, 72), (int)name_len, name);
            }
            if (sr == 0) {
                /* the directory resolved once for the table's symfiles */
                if (!rdir_done) {
                    rdir_done = true;
                    rdir_ok = ray_sym_domain_resolve_dir(dir, rdir, sizeof(rdir));
                }
                cdom = rdir_ok ? ray_sym_domain_open_in(rdir, spath + strlen(dir) + 1)
                               : ray_sym_domain_open(spath);
                if (!cdom) {
                    char pbuf[RAY_ERR_PATH_MAX + 1];
                    ray_release(schema);
                    ray_release(tbl);
                    return ray_error("corrupt",
                        "symfile %s: unreadable or invalid (bad magic, torn "
                        "record, or missing \"\" at position 0)",
                        ray_err_path_n(spath, pbuf, 72));
                }
            } else if (errno != ENOENT && errno != ENAMETOOLONG) {
                /* a path longer than the system takes names no file: a save
                 * leaves no symfile there (macOS takes 1023 bytes) */
                char pbuf[RAY_ERR_PATH_MAX + 1];
                ray_release(schema);
                ray_release(tbl);
                return ray_error("io", "symfile %s: cannot stat",
                                 ray_err_path_n(spath, pbuf, 72));
            }
        }
        ray_sym_domain_t* udom = cdom ? cdom : dom;

        /* Domain-attaching loaders: a SYM column resolves over the
         * table's symfile (dom); dom == NULL + SYM column is the loud
         * "sym" error from the col loader (spec: never silent
         * resolution against incidental state). */
        warm.col = c;
        ray_t* col = use_mmap ? ray_col_mmap_splayed_cold(path, udom,
                                                          warm.done ? NULL : splay_warm_rest, &warm)
                              : ray_col_load_dom(path, udom);
        if (c + 1 == SPLAY_WARM_ASK && !warm.done) {
            warm.done = true;
            if (ncols > SPLAY_WARM_ASK && splay_last_cold(dir, schema)) {
                warm.col = c + 1;       /* the columns not yet opened */
                splay_warm_rest(&warm);
            }
        }
        if (use_mmap && col && RAY_IS_ERR(col) &&
            strcmp(ray_err_code(col), "nyi") == 0 && ray_err_msg(col) == NULL) {
            /* Contract: the generation-0 mmap refusals that the plain loader
             * can still serve (col.c) are message-less "nyi"; a "nyi" with a
             * message is final (a generation-2 file on a big-endian host)
             * and must reach the caller unchanged. */
            /* ray_release on an error object is a no-op (rayforce.h:180);
             * must use ray_error_free to actually reclaim the error
             * before retrying with the non-mmap loader. */
            ray_error_free(col);
            col = ray_col_load_dom(path, udom);
        }
        if (cdom) ray_sym_domain_release(cdom);   /* the column holds its own */
        if (!col || RAY_IS_ERR(col)) {
            if (trace)
                ray_esc_fprintf(stderr, "splayed.get: col load failed path=%s err=%s\n",
                        path, col && RAY_IS_ERR(col) ? ray_err_code(col) : "io");
            ray_release(schema);
            ray_release(tbl);
            /* The table and the column, then the loader's own reason:
             * the reader of a column file knows what is wrong but not
             * which file it reads (#1886).  The code is the loader's. */
            char codebuf[8];
            snprintf(codebuf, sizeof(codebuf), "%s",
                     col && RAY_IS_ERR(col) ? ray_err_code(col) : "io");
            char why[256];
            const char* cm = col && RAY_IS_ERR(col) ? ray_err_msg(col) : NULL;
            snprintf(why, sizeof why, "%s", cm ? splay_col_reason(cm) : "");
            ray_error_free(col);
            char dbuf[RAY_ERR_PATH_MAX + 1];
            return why[0]
                ? ray_error(codebuf, "splayed %s: column '%.*s' failed to load: %s",
                            ray_err_path_n(dir, dbuf, 72), (int)name_len, name, why)
                : ray_error(codebuf, "splayed %s: column '%.*s' failed to load",
                            ray_err_path(dir, dbuf), (int)name_len, name);
        }

        ray_t* new_df = ray_table_add_col(tbl, name_id, col);
        if (!new_df || RAY_IS_ERR(new_df)) {
            ray_release(col);
            ray_release(schema);   /* tbl consumed by add_col (#1864) */
            return new_df ? new_df : ray_error("oom", NULL);
        }
        ray_release(col); /* table_add_col retains; drop our ref */
        tbl = new_df;
    }

    ray_release(schema);
    ray_t* name_err = ray_table_names_check(tbl, "splayed");
    if (name_err) { ray_release(tbl); return name_err; }
    splay_resolve_orders(tbl);
    /* a save writes order notes (names or positions) only for a table that
     * holds them (splay_write_table_impl), so the notes read back hold */
    ray_table_mark_order_notes(tbl);
    return tbl;
}

/* Only the selected generation is kept, so one a reader resolved can be
 * removed before the reader has opened all its files.  A read that fails is
 * tried again while the table keeps resolving to a different generation;
 * a failure on the generation still selected is the table's own.  Each retry
 * follows a completed publish, so the reader is not counted out: a reader
 * that is slow to open its files (many columns, slow storage, a busy CPU)
 * would otherwise fail after a fixed number of saves.  It gives up once the
 * table has kept changing under it for SPLAY_RESOLVE_WAIT_NS (after at
 * least SPLAY_RESOLVE_ATTEMPTS attempts), or when interrupted. */
#define SPLAY_RESOLVE_WAIT_NS  (INT64_C(60) * 1000000000)
#define SPLAY_RESOLVE_ATTEMPTS 8

static bool splay_moved_on(const char* dir, const char* resolved) {
    char again[1024];
    return ray_splay_resolve_dir(dir, again, sizeof(again)) == RAY_OK &&
           strcmp(again, resolved) != 0;
}

/* Whether a read of `resolved` that failed (attempt `attempt` of a loop
 * started at `t0`) is tried again: 1 yes; 0 no, the failure is the table's
 * own; -1 interrupted; -2 the table kept changing for too long. */
static int splay_retry(const char* dir, const char* resolved, int attempt, int64_t t0) {
    if (!resolved[0] || !splay_moved_on(dir, resolved)) return 0;
    if (ray_interrupted()) return -1;
    if (attempt >= SPLAY_RESOLVE_ATTEMPTS &&
        ray_profile_now_ns() - t0 >= SPLAY_RESOLVE_WAIT_NS) return -2;
    return 1;
}

/* The error a reader that stopped retrying (splay_retry < 0) returns in
 * place of its last attempt's, which only reflects the race. */
static ray_t* splay_retry_error(int why, const char* dir, ray_t* last) {
    if (last && RAY_IS_ERR(last)) ray_error_free(last);
    if (why == -1) return ray_error("cancel", "interrupted");
    return ray_error("io", "splayed %s: the table kept changing while it was read", dir);
}

/* Resolve sym_path to a FILE domain.  Missing file → NULL domain with
 * RAY_OK (only an error if a SYM column is later encountered — the
 * symbol-free-table exemption must hold for reads too); existing but
 * unopenable/invalid file → loud error. */
static ray_t* splay_load_once(const char* dir, const char* sym_path,
                              bool use_mmap, char* resolved, size_t resolved_sz,
                              ray_sym_domain_t** held) {
    ray_err_t err = ray_splay_resolve_dir(dir, resolved, resolved_sz);
    if (err != RAY_OK)
        return ray_error(ray_err_code_str(err), "cannot resolve splayed generation");
    /* Resolve first: a newly published generation can reference symbols
     * appended since a previous domain open. Opening afterwards refreshes
     * the cached domain before any of those column codes are validated. */
    ray_sym_domain_t* dom = NULL;
    if (sym_path) {
        struct stat st;
        if (stat(sym_path, &st) == 0) {
            dom = ray_sym_domain_open(sym_path);
            /* The previous attempt's domain stays open until here, so a
             * retry extends it instead of reading the symfile again. */
            if (*held) { ray_sym_domain_release(*held); *held = NULL; }
            if (!dom) {
                char sbuf[RAY_ERR_PATH_MAX + 1];
                return ray_error("corrupt",
                    "symfile %s: unreadable or not a symfile",
                    ray_err_path(sym_path, sbuf));
            }
        }
    }
    /* An earlier attempt's domain not replaced above (no symfile this
     * time) is let go here, before *held is overwritten. */
    if (*held) ray_sym_domain_release(*held);
    ray_t* tbl = splay_load_dom_impl(resolved, dom, use_mmap, true);
    *held = dom;   /* released by the caller; columns hold their own refs */
    return tbl;
}

/* The table's symbol files are read whole by the first query that reads
 * their entries broadly (ray_sym_domain_preload_arm), not by the open, if
 * the memory left after them then still holds RAY_SYM_PRELOAD_COLS
 * (default 1) of its columns at 8 bytes a row: the room a query's columns
 * and its work take.  One file at a time, as queries need them, so a small
 * machine reads some of them. */
static void splay_preload_syms(ray_t* tbl) {
    int64_t k = 1;
    const char* e = getenv("RAY_SYM_PRELOAD_COLS");
    if (e && *e) k = atoll(e);
    int64_t headroom = k * ray_table_nrows(tbl) * 8;
    int64_t nc = ray_table_ncols(tbl);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* col = ray_table_slot_idx(tbl, c);
        if (!col) continue;
        ray_sym_domain_t* d = NULL;
        if (col->type == RAY_SYM) d = col->sym_domain;
        else if (col->type == RAY_ENCCOL) {
            ray_enccol_t* ec = ray_enccol_of(col);
            if (ec && ec->type == RAY_SYM) d = ec->dom;
        }
        if (d && d != ray_sym_runtime_domain()) ray_sym_domain_preload_arm(d, headroom);
    }
}

static ray_t* splay_load_impl(const char* dir, const char* sym_path,
                              bool use_mmap) {
    char resolved[1024];
    ray_sym_domain_t* held = NULL;
    int64_t t0 = ray_profile_now_ns();
    ray_t* tbl;
    for (int attempt = 1;; attempt++) {
        resolved[0] = '\0';
        tbl = splay_load_once(dir, sym_path, use_mmap, resolved, sizeof(resolved), &held);
        if (tbl && !RAY_IS_ERR(tbl)) break;
        int why = splay_retry(dir, resolved, attempt, t0);
        if (why < 0) { tbl = splay_retry_error(why, dir, tbl); break; }
        if (!why) break;
        ray_error_free(tbl);
    }
    if (tbl && !RAY_IS_ERR(tbl)) splay_preload_syms(tbl);
    if (held) ray_sym_domain_release(held);
    return tbl;
}

bool ray_splay_has_schema(const char* dir) {
    char resolved[1024], schema[1100];
    int64_t t0 = ray_profile_now_ns();
    for (int attempt = 1;; attempt++) {
        if (ray_splay_resolve_dir(dir, resolved, sizeof(resolved)) != RAY_OK)
            return false;
        int n = snprintf(schema, sizeof(schema), "%s/.d", resolved);
        if (n < 0 || (size_t)n >= sizeof(schema)) return false;
        struct stat st;
        if (stat(schema, &st) == 0) return S_ISREG(st.st_mode);
        if (splay_retry(dir, resolved, attempt, t0) != 1) return false;
    }
}

ray_err_t ray_splay_probe_schema(const char* dir, bool* has) {
    char resolved[1024], schema[1100];
    *has = false;
    int64_t t0 = ray_profile_now_ns();
    for (int attempt = 1;; attempt++) {
        bool active;
        ray_err_t err = splay_current_dir(dir, resolved, sizeof(resolved), &active);
        /* a .current longer than the system resolves (macOS counts the
         * target of a link in the path against its limit): a path that does
         * not fit, as one too long for the buffer is, not an I/O fault */
        if (err == RAY_ERR_IO && errno == ENAMETOOLONG) return RAY_ERR_RANGE;
        if (err != RAY_OK) return err;   /* an unreadable or broken .current */
        if (!active) {
            int n = snprintf(resolved, sizeof(resolved), "%s", dir);
            if (n < 0 || (size_t)n >= sizeof(resolved)) return RAY_ERR_RANGE;
        }
        int n = snprintf(schema, sizeof(schema), "%s/.d", resolved);
        if (n < 0 || (size_t)n >= sizeof(schema)) return RAY_ERR_RANGE;
        struct stat st;
        if (stat(schema, &st) == 0) {
            if (!S_ISREG(st.st_mode)) return RAY_ERR_CORRUPT;
            *has = true;
            return RAY_OK;
        }
        int e = errno;
        int why = splay_retry(dir, resolved, attempt, t0);
        if (why == 1) continue;                 /* a publish replaced it: again */
        if (why < 0) return why == -1 ? RAY_ERR_CANCEL : RAY_ERR_IO;
        if (e == ENAMETOOLONG) return RAY_ERR_RANGE;   /* as the .current above */
        /* a directory with neither a manifest nor a schema is not a table; a
         * manifest naming a generation without one is a broken table */
        if (e != ENOENT) return RAY_ERR_IO;
        return active ? RAY_ERR_CORRUPT : RAY_OK;
    }
}

/* Is the schema of dir's selected generation readable, as a load reads it?
 * The .d is read (a string vector, each entry a readable, safe column name);
 * no column is.  NULL when it is, else the owned error a load would answer.
 * A publish that replaces the generation meanwhile is read again, as the
 * loaders do.  With `out`, a readable schema is handed over (owned) there,
 * so a caller compares the names it read instead of reading them again. */
ray_t* ray_splay_check_schema(const char* dir, ray_t** out) {
    if (out) *out = NULL;
    char resolved[1024];
    int64_t t0 = ray_profile_now_ns();
    for (int attempt = 1;; attempt++) {
        resolved[0] = '\0';
        ray_err_t re = ray_splay_resolve_dir(dir, resolved, sizeof(resolved));
        if (re != RAY_OK)
            return ray_error(ray_err_code_str(re), "cannot resolve splayed generation");
        ray_t* err = splay_schema_load(resolved, false);
        if (err && !RAY_IS_ERR(err)) {
            ray_t* schema = err;
            err = NULL;
            for (int64_t c = 0; !err && c < schema->len; c++) {
                size_t nl = 0;
                const char* nm = ray_str_vec_get(schema, c, &nl);
                if (!nm)
                    err = ray_error("corrupt", "splayed %s: unreadable .d entry %lld",
                                    resolved, (long long)c);
                else if (!splay_col_name_safe(nm, nl))
                    err = ray_error("corrupt", "splayed %s: invalid column name in .d entry %lld",
                                    resolved, (long long)c);
            }
            if (!err && out) { *out = schema; return NULL; }
            ray_release(schema);
            if (!err) return NULL;
        }
        if (!err) err = ray_error("io", NULL);
        int why = splay_retry(dir, resolved, attempt, t0);
        if (why < 0) return splay_retry_error(why, dir, err);
        if (!why) return err;
        ray_error_free(err);
    }
}

ray_t* ray_splay_load(const char* dir, const char* sym_path) {
    return splay_load_impl(dir, sym_path, false);
}

/* Hash-index `col` and append the index to its index-less file `path`:
 * built in place in the file (no copy of the column, the arrays written
 * once), or where that does not apply, attached to a copy and appended. */
static ray_err_t splay_hash_append(const char* path, ray_t* col) {
    ray_err_t err = ray_col_build_hash_index(path, col, NULL);
    if (err != RAY_ERR_NYI) return err;
    ray_t* hi = ray_idx_hash_fn(col);
    if (!hi || RAY_IS_ERR(hi)) { if (hi) ray_error_free(hi); return RAY_ERR_OOM; }
    /* The fresh HASH root does not inherit the UNIQUE marker `col` carries
     * (the in-place builder copies it from the same source).  The caller
     * has already verified it; propagate it, never re-scan.  A column
     * without the marker is left exactly as built. */
    if ((col->attrs & RAY_ATTR_HAS_INDEX) && col->index && !RAY_IS_ERR(col->index) &&
        (ray_index_payload(col->index)->markers & RAY_MARK_UNIQUE) &&
        (hi->attrs & RAY_ATTR_HAS_INDEX) && hi->index && !RAY_IS_ERR(hi->index) &&
        ray_index_payload(hi->index)->kind == RAY_IDX_HASH)
        ray_index_payload(hi->index)->markers |= RAY_MARK_UNIQUE;
    err = (hi->attrs & RAY_ATTR_HAS_INDEX)
        ? ray_col_append_index(path, ray_index_payload(hi->index), hi->len, hi->type)
        : RAY_ERR_IO;
    ray_release(hi);
    return err;
}

/* Build + persist accelerator indexes for a freshly-streamed splayed store.
 * The .csv.splayed writer emits raw columns; this scans each eligible numeric
 * column once and APPENDS a chunk-zone index region to its file (no data
 * rewrite), so a later mmap load gets the same block-skip an in-memory build
 * has.  Best-effort and idempotent-ish: ray_col_append_index refuses a file
 * that is not exactly payload-sized (already indexed), so re-runs are no-ops. */
/* Index one column of a just-written splayed table (see
 * ray_splay_build_indexes).  Columns are independent — each reads and
 * appends to its own file — so the caller runs one task per column. */
/* gens: the resolved generation per column, or NULL (all generation 0); a
 * generation-2 file records its index in the enc header and is skipped.
 * auto_index false (the save's index option) builds no size-gated dictionary
 * or chunk zone; the explicit paths below still run, and a chunk zone the
 * source column carried was written with its data (ray_col_save). */
static void splay_build_index_col(const char* dir, ray_t* tbl, int64_t c,
                                  const uint8_t* gens, bool auto_index) {
    /* Index policy (compressed-columns PI): no heuristic HASH is persisted
     * for any generation; only explicit .idx.hash indexes are (below).
     * A generation-2 file records its zone in the enc header. */
    if (gens && gens[c] == 2) return;
    /* a parted column's index was written with it (splay_write_parted_col),
     * and its slot is never read whole */
    if (splay_slot_parted(splay_slot(tbl, c))) return;
    {
        ray_t* col = ray_table_col_idx(tbl, c);
        if (!col || RAY_IS_ERR(col)) { if (col) ray_error_free(col); return; }   /* best effort: no index */

        /* Explicit SYM index: a SYM column carrying a grouped (hash) index in
         * memory gets a hash index persisted inline — regardless of length (the
         * grouped attr is deliberate intent, unlike the size-gated auto
         * dict/chunk-zone below).
         *
         * The in-memory index (col->index) is keyed by this column's runtime
         * domain ids, but the raw column was written re-encoded to FILE-LOCAL
         * domain positions (ray_col_save_sym_encoded).  Persisting the runtime-
         * keyed index verbatim would make every reload-time equality probe miss:
         * the probe resolves the query symbol to a file-local position, which
         * lands in a different bucket than the runtime id the builder hashed.
         * So rebuild the hash over the just-written file-local column (loaded
         * back index-stripped) — that index is keyed in the same space the
         * probe uses.  The raw file is payload-sized here, so append adds only
         * the region. */
        if (col->type == RAY_SYM && ray_index_kind(col) == RAY_IDX_HASH) {
            ray_t* nstr = ray_sym_str(ray_table_col_name(tbl, c));
            if (nstr && !RAY_IS_ERR(nstr)) {
                char path[1024];
                int n = snprintf(path, sizeof(path), "%s/%.*s", dir,
                                 (int)ray_str_len(nstr), ray_str_ptr(nstr));
                if (n > 0 && n < (int)sizeof(path)) {
                    ray_t* fc = ray_col_load(path);  /* file-local codes */
                    if (fc && !RAY_IS_ERR(fc)) {
                        /* UNIQUE is a property of the saved values: file-local
                         * positions are a one-to-one renaming of the ids, so
                         * it carries over.  order_sym does not: it is a
                         * runtime symbol id and a generation-0 region holds
                         * no name to resolve it by, so it stays unset
                         * (idx_region_head_scrub). */
                        ray_index_t* six = ray_index_payload(col->index);
                        if ((six->markers & RAY_MARK_UNIQUE) && six->built_for_len == col->len) {
                            /* re-checked on the saved values: a failed
                             * check leaves the hash without the marker */
                            ray_t* tag = ray_sym(ray_sym_intern("unique", 6));
                            ray_t* u = (tag && !RAY_IS_ERR(tag)) ? ray_attr_set_fn(tag, fc) : NULL;
                            if (tag && !RAY_IS_ERR(tag)) ray_release(tag);
                            if (u && !RAY_IS_ERR(u)) { ray_release(fc); fc = u; }
                            else if (u) ray_error_free(u);
                        }
                        (void)splay_hash_append(path, fc);  /* hash over file-local */
                        ray_release(fc);
                    } else if (fc) {
                        ray_error_free(fc);
                    }
                }
            }
            return;
        }

        /* Explicit SYM PART: the same reason as the hash above -- the keys
         * are runtime ids and the file holds file-local positions -- so the
         * PART is rebuilt over the written column.  A SYM PART's runs are
         * kept by the renaming, so the build over the file-local column
         * gives the same parts.  UNIQUE is one row per part. */
        if (col->type == RAY_SYM && ray_index_kind(col) == RAY_IDX_PART) {
            ray_t* nstr = ray_sym_str(ray_table_col_name(tbl, c));
            if (!nstr || RAY_IS_ERR(nstr)) return;
            char path[1024];
            int n = snprintf(path, sizeof(path), "%s/%.*s", dir,
                             (int)ray_str_len(nstr), ray_str_ptr(nstr));
            if (n <= 0 || n >= (int)sizeof(path)) return;
            ray_t* fc = ray_col_load(path);  /* file-local codes */
            if (!fc || RAY_IS_ERR(fc)) { if (fc) ray_error_free(fc); return; }
            ray_t* pc = ray_index_attach_part(&fc);
            if (pc && !RAY_IS_ERR(pc) && (pc->attrs & RAY_ATTR_HAS_INDEX)) {
                fc = pc;
                ray_index_t* fix = ray_index_payload(fc->index);
                ray_index_t* six = ray_index_payload(col->index);
                if ((six->markers & RAY_MARK_UNIQUE) && six->built_for_len == col->len &&
                    fix->u.part.n_parts == fc->len)
                    fix->markers |= RAY_MARK_UNIQUE;
                (void)ray_col_append_index(path, fix, fc->len, RAY_SYM);
            } else if (pc && RAY_IS_ERR(pc)) {
                ray_error_free(pc);
            }
            ray_release(fc);
            return;
        }

        /* Explicit STR index: a grouped / unique hash on a STR column is keyed
         * on byte hashes and row ids — neither depends on a domain — so the
         * in-memory index persists verbatim, regardless of length.  It takes
         * the column's single index slot: the size-gated auto dictionary
         * below is not built for it. */
        if (col->type == RAY_STR && ray_index_kind(col) == RAY_IDX_HASH) {
            ray_t* nstr = ray_sym_str(ray_table_col_name(tbl, c));
            if (nstr && !RAY_IS_ERR(nstr)) {
                char path[1024];
                int n = snprintf(path, sizeof(path), "%s/%.*s", dir,
                                 (int)ray_str_len(nstr), ray_str_ptr(nstr));
                /* a hash carrying a delta (an append repeated a key) is
                 * written with it folded in (#595).  If that can't be
                 * done (OOM, cancel) the column is saved without
                 * an index, best effort here as the append is, and a
                 * reload answers by scanning. */
                bool partial = ray_index_hash_has_delta(col);
                ray_t* full = partial ? ray_index_hash_rebuild(col) : NULL;
                if (n > 0 && n < (int)sizeof(path) && (full || !partial))
                    (void)ray_col_append_index(path, ray_index_payload(full ? full : col->index),
                                               col->len, RAY_STR);
                if (full) ray_release(full);
            }
            return;
        }

        bool str_unique = col->type == RAY_STR && ray_index_has(col) &&
                          (ray_index_payload(col->index)->markers & RAY_MARK_UNIQUE);
        if (str_unique && (!auto_index || col->len < (1 << 16))) {
            /* A marker-only STR root is omitted by ray_col_save.  Persist it
             * here when there is no size-gated dictionary to carry it. */
            ray_t* nstr = ray_sym_str(ray_table_col_name(tbl, c));
            if (nstr && !RAY_IS_ERR(nstr)) {
                char path[1100];
                int n = snprintf(path, sizeof(path), "%s/%.*s", dir,
                                 (int)ray_str_len(nstr), ray_str_ptr(nstr));
                if (n > 0 && n < (int)sizeof(path))
                    (void)ray_col_append_index(path, ray_index_payload(col->index),
                                               col->len, RAY_STR);
            }
            return;
        }

        if (!auto_index || col->len < (1 << 16)) return;

        /* STR columns get a dictionary (group on int codes); numeric/temporal
         * get the per-chunk min/max for block-skip.  No HASH is built here:
         * index policy (compressed-columns PI) — converters persist only the
         * indexes every scan uses; explicit .idx.hash indexes were persisted
         * by ray_col_save, and ray_col_append_index refuses a marked file. */
        ray_t* idx = (col->type == RAY_STR)
                     ? ray_index_dict_compute(col)
                     : ray_index_chunk_zone_compute(col, 16);
        if (!idx || RAY_IS_ERR(idx)) { if (idx) ray_error_free(idx); return; }
        if (str_unique) ray_index_payload(idx)->markers |= RAY_MARK_UNIQUE;

        ray_t* nstr = ray_sym_str(ray_table_col_name(tbl, c));
        if (nstr && !RAY_IS_ERR(nstr)) {
            char path[1100];
            int n = snprintf(path, sizeof(path), "%s/%.*s", dir,
                             (int)ray_str_len(nstr), ray_str_ptr(nstr));
            if (n > 0 && n < (int)sizeof(path))
                (void)ray_col_append_index(path, ray_index_payload(idx),
                                           col->len, col->type);
        }
        ray_release(idx);
    }
}

typedef struct {
    const char* dir; ray_t* tbl;
    const uint8_t* gens;    /* per-column generation, NULL = all 0 */
    bool auto_index;        /* the size-gated dictionary / chunk zone too */
} splay_index_ctx_t;

static void splay_build_index_task(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    splay_index_ctx_t* c = (splay_index_ctx_t*)raw;
    splay_build_index_col(c->dir, c->tbl, start, c->gens, c->auto_index);
}

void ray_splay_build_indexes(const char* dir, ray_t* tbl) {
    splay_build_indexes_gens(dir, tbl, NULL, true);
}

static void splay_build_indexes_gens(const char* dir, ray_t* tbl, const uint8_t* gens,
                                     bool auto_index) {

    if (!dir || !tbl || RAY_IS_ERR(tbl) || tbl->type != RAY_TABLE) return;
    int64_t nc = ray_table_ncols(tbl);
    if (nc <= 0) return;
    /* One task per column: the zone / dictionary builds are per-row
     * scans of each column and used to run one after another on the
     * calling thread — the longest serial stretch of a CSV → splayed load. */
    ray_pool_t* pool = ray_pool_get();
    if (ray_pool_par_dispatch_ok(pool, nc, 2)) {
        splay_index_ctx_t ctx = { .dir = dir, .tbl = tbl, .gens = gens,
                                  .auto_index = auto_index };
        ray_pool_dispatch_n(pool, splay_build_index_task, &ctx, (uint32_t)nc);
    } else {
        for (int64_t c = 0; c < nc; c++) splay_build_index_col(dir, tbl, c, gens, auto_index);
    }
}

ray_t* ray_read_splayed(const char* dir, const char* sym_path) {
    return splay_load_impl(dir, sym_path, true);
}

static ray_t* splay_read_dom_once(const char* dir, ray_sym_domain_t* dom,
                                  char* resolved, size_t resolved_sz) {
    ray_err_t err = ray_splay_resolve_dir(dir, resolved, resolved_sz);
    if (err != RAY_OK)
        return ray_error(ray_err_code_str(err), "cannot resolve splayed generation");
    ray_sym_domain_t* fresh = NULL;
    const char* path = dom ? ray_sym_domain_path(dom) : NULL;
    if (path) {
        fresh = ray_sym_domain_open(path);
        if (!fresh) return ray_error("corrupt", "cannot refresh splayed symfile");
        dom = fresh;
    }
    ray_t* tbl = splay_load_dom_impl(resolved, dom, true, false);
    if (fresh) ray_sym_domain_release(fresh);
    return tbl;
}

ray_t* ray_read_splayed_dom(const char* dir, struct ray_sym_domain_s* dom) {
    char resolved[1024];
    int64_t t0 = ray_profile_now_ns();
    for (int attempt = 1;; attempt++) {
        resolved[0] = '\0';
        ray_t* tbl = splay_read_dom_once(dir, dom, resolved, sizeof(resolved));
        if (tbl && !RAY_IS_ERR(tbl)) return tbl;
        int why = splay_retry(dir, resolved, attempt, t0);
        if (why < 0) return splay_retry_error(why, dir, tbl);
        if (!why) return tbl;
        ray_error_free(tbl);
    }
}

/* The column a HASH / PART is ordered by, recorded in a generation-0 file
 * as its position in the table (#838): the region has no place for a name,
 * and a symbol id means nothing in another process.  Generation 2 stores
 * the name itself.  Best effort, as the index is: a column whose file holds
 * no such region is left as written. */
static void splay_note_orders(const char* dir, ray_t* tbl, const uint8_t* gens) {
    int64_t nc = ray_table_ncols(tbl);
    for (int64_t c = 0; c < nc; c++) {
        if (gens && gens[c] == 2) continue;
        ray_t* slot = splay_slot(tbl, c);
        if (!slot || RAY_IS_ERR(slot) || splay_slot_parted(slot) || !ray_is_vec(slot)) continue;
        int64_t* o = splay_order_slot(slot);
        if (!o || *o < 0) continue;
        int64_t pos = -1;
        for (int64_t k = 0; k < nc && pos < 0; k++)
            if (k != c && ray_table_col_name(tbl, k) == *o) pos = k;
        if (pos < 0) continue;
        ray_t* nstr = ray_sym_str(ray_table_col_name(tbl, c));
        if (!nstr || RAY_IS_ERR(nstr)) continue;
        char path[1100];
        int n = snprintf(path, sizeof(path), "%s/%.*s", dir,
                         (int)ray_str_len(nstr), ray_str_ptr(nstr));
        if (n > 0 && n < (int)sizeof(path))
            (void)ray_col_set_index_order(path, RAY_IDX_ORDER_POS(pos));
    }
}
