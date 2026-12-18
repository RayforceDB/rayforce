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

#ifndef RAY_SPLAY_H
#define RAY_SPLAY_H

#include <rayforce.h>
#include "store/fileio.h"
#include "store/col.h"

struct ray_sym_domain_s;

/* Internal publication protocol shared by the table and streaming CSV writers.
 * begin serializes writers; finish publishes only on success and always unlocks.
 * Publication keeps only the current generation; the others, and the first
 * write's root columns, are removed best-effort after each successful publish. */
typedef struct {
    ray_fd_t lock;
    bool locked;
    bool unlink_lock;       /* lock failed with nobody holding it: remove the file */
    bool staged;
    uint64_t* before;       /* in-place: inodes in root when the lock was taken */
    size_t nbefore;
    bool before_known;
    char root[1024];
    char created[1024];     /* shallowest directory of root begin created */
    char dir[1024];
    char generation[256];
    bool made_generations;  /* begin created .generations; a failure removes it while empty, best effort: a secondary filesystem failure during removal is not reported */
    ray_compress_t mode;    /* the call's tri-state compress option */
    char cur[1024];         /* destination's current generation dir, "" when none (under the lock) */
    ray_err_t cur_err;      /* resolving cur failed: only an inheriting column fails on it */
    uint8_t* gens;          /* resolved generation per column file (ray_alloc_raw), freed by finish */
    int64_t ngens;
    bool sym_col;           /* per-column symfiles (RAY_SYMFILE_COLUMN); set after begin */
    bool no_auto_index;     /* the index option false: build no size-gated dictionary
                             * or chunk zone; an index the column already carries is
                             * written as usual; set after begin */
    const uint8_t* keep_gens; /* an append: each column's generation, the target's own
                             * (0 or 2), in place of the resolution; set after begin */
    bool keep_dict;         /* the index option true: a generation-2 STR dictionary is
                             * written even where it makes the file larger than
                             * generation 0's (absent leaves it out); set after begin */
} ray_splay_write_t;

ray_err_t ray_splay_write_begin(const char* dir, ray_splay_write_t* write);
/* begin with the call's compress option; the generations are resolved
 * per file by ray_splay_write_table_ctx against write->cur. */
ray_err_t ray_splay_write_begin_mode(const char* dir, ray_compress_t mode,
                                     ray_splay_write_t* write);
ray_err_t ray_splay_write_finish(ray_splay_write_t* write, ray_err_t result,
                                  bool durable);
/* Write only to a fresh/unpublished directory owned by the caller. */
ray_err_t ray_splay_write_table(ray_t* tbl, const char* dir,
                                 const char* sym_path, bool durable);
/* Write into write->dir under the held lock, resolving each file's
 * generation from write->mode and write->cur (kept in write->gens). */
ray_err_t ray_splay_write_table_ctx(ray_t* tbl, ray_splay_write_t* write,
                                     const char* sym_path, bool durable);
/* The returned generation may be removed by the next publish: open every file
 * of a read right after resolving, and resolve again if one is missing (the
 * splayed loaders and ray_splay_has_schema do). */
ray_err_t ray_splay_resolve_dir(const char* dir, char* out, size_t out_sz);
/* NULL when every regular, non-dot file in the published directory `cur`
 * of table `tbl` is a column `tbl` lists or its `<col>.link`; otherwise an
 * owned `corrupt` error naming `what` and the first other file (a .d
 * shortened by hand, whose data an append would drop). */
ray_t* ray_splay_check_unlisted(ray_t* tbl, const char* cur, const char* what);
/* Does dir hold a published table (a schema in its selected generation)? */
bool ray_splay_has_schema(const char* dir);
/* The same question for a caller that must tell a missing table from one it
 * cannot read: RAY_OK with *has set, false only for a directory with neither
 * a .current manifest nor a .d schema.  Anything else (an unreadable or
 * broken manifest, one naming a generation without a schema, a schema that
 * stat cannot read or that is not a file) is an error, *has false. */
ray_err_t ray_splay_probe_schema(const char* dir, bool* has);
/* Is the schema (.d) of dir's selected generation readable as a load reads
 * it: a string vector of readable, safe column names?  Reads no column.
 * NULL when it is, else the owned error a load would answer for it.  A
 * non-NULL `out` receives the schema read (an owned RAY_STR vector) when it
 * is readable, NULL otherwise. */
ray_t* ray_splay_check_schema(const char* dir, ray_t** out);

/* Removes the directory tree `path`, best effort: a link is removed, never
 * what it points to.  Whether it went is the caller's to check. */
void ray_splay_remove_tree(const char* path);

/* The last save on this thread refused a path longer than the store's
 * 1024-byte buffers hold: which (0 the table directory, 1 the symfile) and
 * by how many bytes.  Reading clears it. */
bool ray_splay_path_over(int* which, int64_t* over);
/* By how many bytes the longest path a first save of tbl into dir (a
 * directory that holds no table yet; it need not exist) builds would pass
 * the store's 1023-byte limit, measured as that save measures it: its
 * /.write.lock, /.d.tmp and each column's longest file.  *over <= 0: every
 * path fits.  RAY_OK, or the error resolving a column's generation. */
ray_err_t ray_splay_fresh_path_over(ray_t* tbl, const char* dir, ray_compress_t mode,
                                    bool sym_col, int64_t* over);
/* By how many bytes the longest path a reader of tbl, published at dir as a
 * first save writes it (no generation: its files are in dir itself), opens
 * would pass the store's 1023-byte limit: its /.current (looked up first),
 * /.d, each column's /<column> and a linked column's /<column>.link (as
 * store/col.c reads it).  A table published by a rename (its files written
 * under a shorter name) is readable only where this is <= 0. */
int64_t ray_splay_read_path_over(ray_t* tbl, const char* dir);
/* Does tbl hold SYM data a shared symfile encodes? */
bool ray_splay_has_sym_cols(ray_t* tbl);

/* Splayed table I/O.
 *
 * sym_path names the table's symfile (domain): save distinct-merges the
 * table's SYM vocabulary into it (append-only) and encodes SYM columns
 * as positions; load attaches its FILE domain to every SYM column.
 * Symbol-free tables neither write nor require a symfile; a SYM column
 * with no resolvable symfile is a loud "sym" error. */
ray_err_t ray_splay_save(ray_t* tbl, const char* dir, const char* sym_path);
ray_err_t ray_splay_save_bulk(ray_t* tbl, const char* dir, const char* sym_path);
/* Private import directory only: caller holds the shared symbol domain alive
 * and flushes it before publishing the root. Bulk writes are not durable. */
ray_err_t ray_splay_save_staged_bulk(ray_t* tbl, const char* dir, const char* sym_path);
/* The same with the call's compress option (ray_compress_t); the forms
 * above pass RAY_COMPRESS_ABSENT, so every caller inherits. */
ray_err_t ray_splay_save_mode(ray_t* tbl, const char* dir, const char* sym_path,
                              ray_compress_t mode);
ray_err_t ray_splay_save_bulk_mode(ray_t* tbl, const char* dir, const char* sym_path,
                                   ray_compress_t mode);
ray_err_t ray_splay_save_staged_bulk_mode(ray_t* tbl, const char* dir, const char* sym_path,
                                          ray_compress_t mode);
/* The symfile layout of a save.  SHARED (the default): one symfile,
 * sym_path, holds the vocabulary of every SYM column.  COLUMN: each SYM
 * column gets a symfile of its own next to its column file,
 * `<dir>/.<col>.sym` (ray_splay_col_sym_path; dir is the directory the
 * columns are written to, the selected generation once the table has one),
 * holding that column's strings only, so a scan of one column reads none
 * of another's; sym_path is then not written.  The loaders find a column's
 * own symfile by that name and resolve the column over it, whatever symfile
 * they were given; a column without one resolves over the shared domain as
 * before. */
typedef enum { RAY_SYMFILE_SHARED = 0, RAY_SYMFILE_COLUMN = 1 } ray_symfile_t;
/* The tri-state `index` option of a save: absent builds the automatic
 * indexes, leaving out a generation-2 STR dictionary that would make its
 * file larger than generation 0's (#1094); true builds them and keeps that
 * dictionary; false builds none. */
typedef enum { RAY_INDEX_ABSENT = 0, RAY_INDEX_ON = 1, RAY_INDEX_OFF = 2 } ray_index_opt_t;
/* index OFF builds none of the indexes a save builds on its own (a
 * STR column's dictionary, a numeric column's chunk zone, in either
 * generation).  It governs only what this save builds: an index the column
 * already carries — one the caller attached (.idx.hash and the like), or a
 * chunk zone a loaded column brought from its file — is written as it
 * always is.  A dictionary is only ever built, never carried over, so a
 * loaded STR column is written without one. */
ray_err_t ray_splay_save_layout(ray_t* tbl, const char* dir, const char* sym_path,
                                ray_compress_t mode, ray_symfile_t layout,
                                ray_index_opt_t index, bool durable);
/* Append tbl's rows to the splayed table published in dir, without loading
 * it (#1182): tbl has the target's column names (any order) and types; the
 * target's columns are mapped and streamed with the new rows into a new
 * generation (each column keeping its generation and its symfile layout),
 * published as a save publishes.  No table in dir: tbl is written there,
 * as ray_splay_save_layout writes it.  sym_given: the caller named
 * sym_path (refused for a target with per-column symfiles).  NULL on
 * success, else an owned error. */
ray_t*    ray_splay_append(ray_t* tbl, const char* dir, const char* sym_path, bool sym_given,
                           ray_index_opt_t index, bool durable);
/* The same; *published (when given) is set once the rows are published,
 * the .current rename (or a first write's schema) done: an error with it
 * set came after the commit point, as a failed directory sync does. */
ray_t*    ray_splay_append_ex(ray_t* tbl, const char* dir, const char* sym_path, bool sym_given,
                              ray_index_opt_t index, bool durable, bool* published);
/* The `symfile` option of an options dict (NULL or no key: SHARED): the
 * symbol 'shared or 'column, anything else a domain error.  Returns NULL or
 * an owned error. */
ray_t*    ray_symfile_opt_parse(ray_t* opts, ray_symfile_t* layout);
/* The `index` option of an options dict (NULL or no key: ABSENT): true
 * (ON) or false (OFF), anything else a domain error.  Returns NULL or an
 * owned error. */
ray_t*    ray_splay_index_opt_parse(ray_t* opts, ray_index_opt_t* index);
/* The `durable` option of an options dict (NULL or no key: true): true or
 * false, anything else a domain error.  false is the bulk path: no fsync of
 * a column file, the symfile or a directory, so a crash may lose or tear the
 * write; the renames stay atomic, a reader still sees whole files. */
ray_t*    ray_splay_durable_opt_parse(ray_t* opts, bool* durable);
/* `<dir>/.<name>.sym` into out; false when it does not fit. */
bool      ray_splay_col_sym_path(char* out, size_t cap, const char* dir,
                                 const char* name, size_t name_len);
ray_t*    ray_splay_load(const char* dir, const char* sym_path);
ray_t*    ray_read_splayed(const char* dir, const char* sym_path);

/* Append chunk-zone index regions to the column files of a splayed store
 * written from a resident table, so later mmap loads get block-skip.  Used by
 * `.db.splayed.set` only; the CSV and Parquet converters build their indexes
 * inline in the stream writer.  Best-effort, per numeric column. */
void      ray_splay_build_indexes(const char* dir, ray_t* tbl);

/* Test hooks: appends the writer of a parted table's columns made, and the
 * rows of the longest (a parted column is streamed a segment at a time). */
int64_t   ray_splay_test_parted_appends(void);
int64_t   ray_splay_test_parted_max_rows(void);
void      ray_splay_test_parted_reset(void);
/* Test hooks of the append: link sidecars it synced; and, while set, the
 * directory sync after a durable publish's .current rename fails (io). */
int64_t   ray_splay_test_link_syncs(void);
void      ray_splay_test_fail_publish_sync(bool on);
/* Is that hook set?  .db.parted.append fails its own sync after a publish
 * (the directory that gained the partition or the table) by it too. */
bool      ray_splay_test_publish_sync_fails(void);

/* Loader accepting a shared FILE domain. It resolves the generation first,
 * then refreshes the cached domain to include any externally appended symbols. */
ray_t*    ray_read_splayed_dom(const char* dir, struct ray_sym_domain_s* dom);

#endif /* RAY_SPLAY_H */
