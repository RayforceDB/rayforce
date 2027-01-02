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

#ifndef RAY_DOMAIN_H
#define RAY_DOMAIN_H

/*
 * domain.h -- Symbol-resolution domains.
 *
 * A domain is the dictionary a RAY_SYM vector's indices resolve over.
 * Two kinds:
 *
 *   RUNTIME -- an immortal singleton wrapping the global intern table
 *              (g_sym, src/table/sym.c).  Every runtime-created SYM vec
 *              points at it.  retain/release skip it entirely (no atomic
 *              churn on the vec free hot path).
 *
 *   FILE    -- an mmapped symfile base (the STRL format) plus a growable
 *              in-memory tail of appended symbols, opened through a
 *              process-wide resolved-path-keyed refcounted cache:
 *              opening the same resolved path twice yields the SAME
 *              object — pointer equality is domain identity, always.
 *              The reverse index (find) is built lazily on first use;
 *              per-position string atoms are materialized EAGERLY at
 *              open / append and owned by the domain (borrowed by
 *              callers, exactly like ray_sym_str), making
 *              ray_sym_domain_str a lock-free array read.
 *              ray_sym_domain_new creates a private in-memory instance of
 *              this dictionary, with no backing path or cache entry.
 *
 * Position-0 reservation: position 0 of every non-empty FILE domain is
 * the canonical empty/null symbol "" (mirrors global id 0).  Group kernels
 * retain id 0 as a groupable null key.  ray_sym_domain_open
 * VALIDATES this and refuses (NULL) files that violate it; intern on an
 * empty domain seeds "" at position 0 before the first real symbol, so
 * newly created symfiles always carry it.  Empty vocabularies are fine.
 *
 * Growth (the flip, Task 7b): ray_sym_domain_intern find-or-appends into
 * the shared object — append-only, positions are permanent.  Appends
 * extend the published atom array by REPLACING it with a grown copy
 * (atomic publish; replaced arrays are retired, not freed, so lock-free
 * readers holding the old pointer stay valid for the domain's lifetime).
 * ray_sym_domain_flush persists base+tail via tmp + atomic rename under
 * the symfile's `.lk` flock and verifies the on-disk prefix still
 * matches what this object knows (anything else is a loud
 * concurrent-writer RAY_ERR_CORRUPT — never a silent remap).
 * Note: the spec's hold-the-`.lk`-for-the-writer's-lifetime contract is
 * deferred with multi-process writer stress (out of scope this phase);
 * the flock is taken per flush.
 *
 * Lifecycle: FILE domains are refcounted.  Every attached SYM column
 * holds a ref (taken on attach and in ray_retain_owned_refs, dropped on
 * vec free next to the str_pool/index owned-ref handling).  The cache
 * entry itself is weak: the last release unlinks the entry, munmaps the
 * base mapping and frees the lazy structures — a subsequent open builds
 * a fresh mapping.
 */

#include <rayforce.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

typedef struct ray_sym_domain_s ray_sym_domain_t;

/* Immortal singleton delegating to the global intern table.
 * (Also declared in rayforce.h for the inline ray_sym_vec_domain.) */
ray_sym_domain_t* ray_sym_runtime_domain(void);

/* Open (or re-use from the cache) the FILE domain for `path` — a symfile
 * in the STRL format.  Returns NULL on I/O or format errors.  The
 * returned object carries one reference per open; release with
 * ray_sym_domain_release.  A cache hit revalidates against the file:
 * external append-only growth EXTENDS the shared object in place;
 * any other divergence (shrunk / rewritten file, or growth while this
 * process holds unflushed appends) returns NULL — loud, never a silent
 * remap. */
ray_sym_domain_t* ray_sym_domain_open(const char* path);
/* ray_sym_domain_open of the file `name` in the directory `rdir`, which the
 * caller resolved (ray_sym_domain_resolve_dir): the same domain, without
 * resolving the path again for each file of the directory.  NULL also when
 * the path does not fit PATH_MAX. */
ray_sym_domain_t* ray_sym_domain_open_in(const char* rdir, const char* name);
/* The absolute path of the existing directory `dir`, links resolved (as a
 * symfile's path is resolved to key its domain), into `out` of `out_sz`
 * bytes; false when it cannot be resolved or does not fit. */
bool ray_sym_domain_resolve_dir(const char* dir, char* out, size_t out_sz);

/* Like ray_sym_domain_open, but a missing file yields a fresh EMPTY
 * domain (vocabulary written on first flush).  The save path's
 * open-or-create entry point.  A cached domain whose file was deleted
 * (its root removed while columns still hold it) leaves the cache to its
 * holders, and the path starts afresh with a new domain. */
ray_sym_domain_t* ray_sym_domain_open_or_create(const char* path);

/* A fresh symbol file at `path` that one converter builds alone, the
 * strings appended straight into the mapped file (see table/symimp.h):
 * intern, intern_batch, count, flush / flush_append (append: header and
 * writeback; durable: cut and sync) and release only.  Not cached by path.
 * NULL where unsupported or on failure; the caller then uses
 * ray_sym_domain_open_or_create. */
ray_sym_domain_t* ray_sym_domain_create_import(const char* path, int64_t bytes);   /* bytes: ray_symimp_create */
/* Such a domain's interning counts (RAY_CSV_TRACE), as ray_symimp_stats
 * gives them (table/symimp.h).  False for any other domain. */
struct ray_symimp_stats_s;
bool ray_sym_domain_import_stats(ray_sym_domain_t* dom, struct ray_symimp_stats_s* out);
/* Such a domain's import dictionary (for the grouped import,
 * table/symgrp.h); NULL for any other domain. */
struct ray_symimp_s* ray_sym_domain_import(ray_sym_domain_t* dom);

/* New private, refcounted in-memory dictionary. Supports the same concurrent
 * append and resolution operations as FILE domains, without a cache entry or
 * backing file. Attached vectors keep it alive. flush returns RAY_ERR_DOMAIN. */
ray_sym_domain_t* ray_sym_domain_new(void);

/* No-ops on the runtime singleton. */
void ray_sym_domain_retain(ray_sym_domain_t* dom);
void ray_sym_domain_release(ray_sym_domain_t* dom);

/* A private domain holding TEXT: the strings of a STR column a query keeps
 * as symbol positions while it groups and sorts (a few bytes a row instead
 * of a 16-byte descriptor), to be given back as a STR column when the query
 * answers (ray_select_impl: sym_text_columns_to_str).  Set on the domain a
 * derived key or projection interned its STR results into; never on a
 * FILE or the runtime domain. */
void ray_sym_domain_set_text(ray_sym_domain_t* dom);
bool ray_sym_domain_is_text(const ray_sym_domain_t* dom);

/* Borrowed string atom for position `pos` (NULL if out of range).
 * RUNTIME: delegates to ray_sym_str.  FILE: lazily materialized atom
 * owned by the domain (arena-backed, RAY_ATTR_ARENA) — valid for the
 * domain's lifetime, do not release. */
ray_t* ray_sym_domain_str(ray_sym_domain_t* dom, int64_t pos);

/* Raw vocabulary access for a FILE domain: the bytes of the entries the
 * file holds, read straight from the mapping — no atom, no lock.  Pin
 * takes an atomically published snapshot of (map, block table, count); an
 * entry is found from the checkpoint of its block of RAY_SYM_INDEX_STRIDE
 * entries.
 *
 * LIFETIME: a snapshot stays readable across in-process appends
 * (ray_sym_domain_intern, _batch, flush) for as long as its holder keeps
 * the domain alive.  It does NOT survive a reopen of the same symfile
 * after another process grew it (ray_sym_domain_open on a cached path:
 * the extend frees the mapping and block table it replaces).  Nothing
 * counts pins, so this is a rule for callers: never hold a snapshot across
 * a call that may reopen (.db.parted.get, splayed reads,
 * ray_sym_domain_open), and never reopen from a thread while another runs
 * a kernel over the domain.  Today every reopen runs on the calling thread
 * between kernels.
 *
 * Returns false for the runtime domain or an empty file; the caller then
 * resolves through ray_sym_domain_str as before.  Only positions below
 * `count` (the file prefix) are readable this way; runtime-appended
 * positions keep going through ray_sym_domain_str.  ray_sym_domain_raw_str
 * returns NULL (and *len 0) for a position out of range.  Unpin is a no-op
 * kept for symmetry.
 *
 * A compressed symfile (each record FSST-coded, see domain.c) has `z` set:
 * its strings are decoded into a small ring of buffers of the calling
 * thread, so a pointer ray_sym_domain_raw_str returns for it stays valid
 * only until that thread's RAY_SYM_RAW_RING-th next read of a compressed
 * entry.  Enough for a comparison of two entries; a caller that keeps
 * pointers longer copies the bytes (or reads their lengths with
 * ray_sym_domain_raw_len, which decodes nothing). */
#define RAY_SYM_INDEX_STRIDE 28   /* entries in a block of the index: 64 bytes with its offset */
typedef struct {
    uint64_t off;                          /* byte offset of the block's first record */
    uint16_t len[RAY_SYM_INDEX_STRIDE];    /* the entries' string lengths, 65535 = 65535 or longer */
} ray_sym_ixblk_t;
_Static_assert(sizeof(ray_sym_ixblk_t) == 64, "an index block is one cache line");
#define RAY_SYM_RAW_RING 4   /* decode buffers per thread for compressed entries */
typedef struct {
    const unsigned char* map;
    const ray_sym_ixblk_t* ib;   /* block k: starts at map + ib[k].off; NULL: none */
    int64_t              count;
    void*                blk;    /* the domain's block table */
    ray_sym_domain_t*    dom;
    const void*          z;      /* the symbol table of a compressed file; NULL: plain */
} ray_sym_domain_raw_t;
bool ray_sym_domain_raw_pin(ray_sym_domain_t* dom, ray_sym_domain_raw_t* out);
/* Leaves the whole read of a FILE domain's file to the first query that
 * reads its entries broadly and finds it mostly not in the page cache
 * (ray_sym_domain_raw_want): read then in parallel, once, when the memory
 * left after it (the RAM limit less the committed heap and the files read
 * so far) is at least `headroom`, else left lazy and due for the next
 * broad reader.  A table open calls it,
 * so that opening reads no symbol file whole.  RAY_SYM_PRELOAD=0 never
 * reads, =1 always; RAY_SYM_TRACE prints the decision. */
void ray_sym_domain_preload_arm(ray_sym_domain_t* dom, int64_t headroom);
void ray_sym_domain_raw_unpin(ray_sym_domain_t* dom);
/* Whether most of a pinned FILE dictionary is not in the page cache: 64
 * index blocks spread over it, one page each.  A caller that would read the
 * entries its rows name in row order reads them in position order instead
 * when it is cold.  Always false where residency cannot be asked.
 * RAY_SYM_COLD=1 / 0 (tests) answers cold / resident for every dictionary. */
bool ray_sym_domain_raw_cold(const ray_sym_domain_raw_t* r);
/* The same for the entries a SYM vector's rows name (the rows rows[0..nrows)
 * of it, or its first nrows when rows is NULL): 64 rows spread over them,
 * the page of each one's index block.  For one column of a file whose other
 * columns' entries are cold, the column's own residency. */
bool ray_sym_domain_raw_cold_rows(const ray_sym_domain_raw_t* r, const ray_t* v,
                                  const int64_t* rows, int64_t nrows);
/* A reader about to read the entries `n` rows name in a pinned FILE
 * dictionary: from RAY_SYM_WANT_MIN rows, and an eighth as many rows as
 * the dictionary has entries, a file mostly not in the page cache
 * (ray_sym_domain_raw_cold)
 * takes the whole read a table open left due (ray_sym_domain_preload_arm).
 * Where residency cannot be asked the read is taken. */
#define RAY_SYM_WANT_MIN 65536
void ray_sym_domain_raw_want(const ray_sym_domain_raw_t* r, int64_t n);
/* A reader about to read the entries it names in a pinned FILE dictionary,
 * which it knows: when they are mostly not in the page cache, the pages
 * holding them are read now, in
 * parallel, joined into large requests (domain.c, "reading the named
 * entries"), and no others -- or the whole file, when they are most of it
 * and its whole read is due (ray_sym_domain_preload_arm).  Named by a bit
 * a position or a byte a position equal to `val` (n positions of the
 * caller's buffer; past r->count, or past n, nothing is named), or as
 * the codes of a SYM vector over the domain (from RAY_SYM_WANT_MIN cells,
 * when ray_sym_domain_raw_cold_rows finds them cold; marked by the pool
 * first).  Nothing is read when 64 of the named entries, spread over them,
 * are mostly resident, nor when they would take more than half the memory
 * the heap leaves.  RAY_SYM_PRELOAD=0 never reads them, =1 whatever the
 * memory left; RAY_SYM_TRACE prints what was read. */
void ray_sym_domain_raw_want_marked(const ray_sym_domain_raw_t* r, const uint64_t* bits, int64_t n);
void ray_sym_domain_raw_want_lut(const ray_sym_domain_raw_t* r, const uint8_t* lut, uint8_t val,
                                 int64_t n);
void ray_sym_domain_raw_want_vec(const ray_sym_domain_raw_t* r, const ray_t* v);
/* Where residency cannot be asked (off Linux) the readers above take the
 * broad reader's whole read instead (ray_sym_domain_raw_want over the
 * rows, or the entries named); this is that read for a reader that asked
 * ray_sym_domain_raw_cold_rows and was answered "not cold" there.  Nothing
 * on Linux. */
void ray_sym_domain_raw_want_blind(const ray_sym_domain_raw_t* r, int64_t n);
const char* ray_sym_domain_raw_str_z(const ray_sym_domain_raw_t* r, int64_t pos, size_t* len);
/* Entry `pos` (below r->count) of a compressed file decoded into `out`, which
 * holds its length (ray_sym_domain_raw_len) and 8 bytes more: a caller that
 * keeps the bytes places them itself. */
void ray_sym_domain_raw_decode(const ray_sym_domain_raw_t* r, int64_t pos, char* out);
static inline const char* ray_sym_domain_raw_str(const ray_sym_domain_raw_t* r,
                                                 int64_t pos, size_t* len) {
    if (pos < 0 || pos >= r->count || !r->ib) { *len = 0; return NULL; }
    if (r->z) return ray_sym_domain_raw_str_z(r, pos, len);
    /* past the records before the entry by their lengths (65535: the
     * record header's) */
    const int64_t k = pos / RAY_SYM_INDEX_STRIDE;
    const unsigned char* p = r->map + r->ib[k].off;
    for (int64_t i = k * RAY_SYM_INDEX_STRIDE; i < pos; i++) {
        uint32_t l = r->ib[k].len[i - k * RAY_SYM_INDEX_STRIDE];
        if (l == 65535) memcpy(&l, p, 4);
        p += 4 + (size_t)l;
    }
    uint32_t l; memcpy(&l, p, 4);
    *len = l;
    return (const char*)p + 4;
}
/* Where entry `pos` (below r->count) of a plain file (r->z NULL) starts: its
 * string's first byte, and *len its length when the index holds it (below
 * 65535), else 65535, and the 4 bytes before the string hold it.  Reads the
 * index block and, for an entry of the block before `pos` of 65535 bytes or
 * longer, that record's header; never the entry's own record, so a caller
 * can ask for many entries' records ahead of reading any.  The position
 * ray_sym_domain_raw_str answers, by the same walk. */
static inline const char* ray_sym_domain_raw_loc(const ray_sym_domain_raw_t* r,
                                                 int64_t pos, uint32_t* len) {
    const int64_t k = pos / RAY_SYM_INDEX_STRIDE;
    const unsigned char* p = r->map + r->ib[k].off;
    for (int64_t i = k * RAY_SYM_INDEX_STRIDE; i < pos; i++) {
        uint32_t l = r->ib[k].len[i - k * RAY_SYM_INDEX_STRIDE];
        if (l == 65535) memcpy(&l, p, 4);
        p += 4 + (size_t)l;
    }
    *len = r->ib[k].len[pos - k * RAY_SYM_INDEX_STRIDE];
    return (const char*)p + 4;
}
/* The length of a compressed file's entry `pos` of 65535 bytes or longer
 * (below r->count): summed over its coded record's symbols, which are
 * read, not decoded. */
int64_t ray_sym_domain_raw_len_z(const ray_sym_domain_raw_t* r, int64_t pos);
/* The length of entry `pos`'s string (-1 where ray_sym_domain_raw_str would
 * give NULL): from its length (2 bytes in the index), without reading the
 * record, unless the string is 65535 bytes or longer (the escape).  Then a
 * plain file's record header says (4 bytes), and a compressed file's coded
 * record is read through, its symbols' lengths summed
 * (ray_sym_domain_raw_len_z): nothing is decoded, but that record is read
 * whole, so a caller that asks for one such entry over many rows keeps its
 * length.  For a function of a string's length per symbol (strlen per
 * code), so that a vocabulary's lengths are read and not its strings. */
static inline int64_t ray_sym_domain_raw_len(const ray_sym_domain_raw_t* r, int64_t pos) {
    if (pos < 0 || pos >= r->count || !r->ib) return -1;
    const uint16_t e = r->ib[pos / RAY_SYM_INDEX_STRIDE].len[pos % RAY_SYM_INDEX_STRIDE];
    if (e < 65535) return e;
    if (r->z) return ray_sym_domain_raw_len_z(r, pos);
    size_t l = 0;
    (void)ray_sym_domain_raw_str(r, pos, &l);
    return (int64_t)l;
}
/* The same for any domain and position (the appended ones from their atom). */
int64_t ray_sym_domain_strlen(ray_sym_domain_t* dom, int64_t pos);

/* What the record index did for a FILE domain, for tests: the open took
 * its blocks from the index file (covering `covered` entries), and whether
 * the lengths are read from the index file. */
typedef struct {
    bool    from_index;    /* the open took the table from the index file */
    bool    lens_mapped;   /* the lengths are read from the index file, as needed */
    int64_t covered;       /* entries the index covered */
} ray_sym_domain_ix_info_t;
bool ray_sym_domain_ix_info(ray_sym_domain_t* dom, ray_sym_domain_ix_info_t* out);

/* What the record index guarantees, and where it stops (domain.c):
 *   - An index is taken when its entry count and the end of their records
 *     are the mapped file's; which file it was written for is not compared,
 *     so a root copied or restored whole keeps its index.  While the path
 *     names another file than the one mapped (a root moved into place
 *     meanwhile; one stat), the index at the path is not taken for the
 *     mapped file and one built from the mapped file is not saved there.
 *     Where the platform has no file identity (Windows, WASM) the path is
 *     not checked.  Any other index (another count or end, an earlier
 *     format) is not used: the open walks every record once and writes the
 *     index anew.
 *   - The symfile and its index are ours: an index taken is read as
 *     written, its blocks and the records they name are not checked. */

/* The symfile's record index, `<symfile>.ix` (format in domain.c): written
 * by the writers of a symfile so that opening it reads neither the records
 * nor their lengths.  Save: ckpt[k] is the byte offset of the record of
 * entry k * RAY_SYM_INDEX_STRIDE, n = ceil(count / RAY_SYM_INDEX_STRIDE),
 * lens[i] the length of entry i's string (65535: 65535 or longer), the first
 * `count` records ending at byte `end`; best effort, and a no-op for a small
 * file.  Remove: before a new file is made under the name (and a hash
 * sidecar `<symfile>.ixh` an earlier binary left with it). */
void ray_sym_domain_index_save(const char* path, const uint64_t* ckpt, int64_t n,
                               const uint16_t* lens, int64_t count, uint64_t end);
void ray_sym_domain_index_remove(const char* path);

/* Request what an open of the symfile at `path` reads into the page cache,
 * without waiting (Linux; a no-op elsewhere): a table's opener asks for
 * all of its symfiles before it opens them one by one. */
void ray_sym_domain_warm(const char* path);

/* Position of `str` in the domain, or -1 if absent.
 * FILE: builds the reverse index on first call (O(|vocabulary|)). */
int64_t ray_sym_domain_find(ray_sym_domain_t* dom, const char* str, size_t len);
/* Whether a find costs one probe now: the runtime domain, or a FILE
 * domain whose reverse index is built (its first find builds it). */
bool ray_sym_domain_find_ready(ray_sym_domain_t* dom);

/* Positions of n strings in the domain (-1 for an absent one), for a
 * caller that resolves a few literals.  A FILE domain without its reverse
 * index whose entries are all its file's records answers a few strings
 * from one pass over those records, reading only the ones of a matching
 * length (the lengths are in the record index), instead of building the
 * index over the vocabulary.  The passes are charged what they do, in the
 * records the build reads: a record read once for each string it is
 * compared with, a block passed over by its lengths at a sixteenth a
 * record for each distinct length tested; once
 * they have done as much as one build (a pass gives up there), or for
 * more strings, the index is built as ray_sym_domain_find builds it, so a
 * run of lookups costs at most about one build more than building it
 * first.
 * False on out of memory (`out` is then incomplete). */
#define RAY_SYM_FIND_FEW   8   /* strings at most one pass compares */
bool ray_sym_domain_find_few(ray_sym_domain_t* dom, int64_t n, const char* const* strs,
                             const size_t* lens, int64_t* out);
/* One string: its position, -1 when absent (or out of memory). */
int64_t ray_sym_domain_find_one(ray_sym_domain_t* dom, const char* str, size_t len);

/* Positions in `dst` of the strings that ids[0..n) name in `src` (two
 * DIFFERENT domains): pos[i] = ray_sym_domain_find(dst, string of ids[i]),
 * -1 when `dst` lacks the string or `src` cannot resolve the id; id 0, the
 * null in every domain, stays 0 without a lookup.  Nothing is interned.
 * What one call finds is kept in a per-pair cache (id → position, 8 bytes
 * per distinct id ever asked, all pairs together under a bound of memory)
 * that lives until either domain is released or the runtime table is
 * destroyed, so a repeated id, in one call or the next, is a hash lookup;
 * a -1 is dropped once `dst` has grown, since the string may have arrived.
 * Ids the cache cannot keep are memoized for the call.  Returns the number
 * of ids resolved by string lookup (the cache misses), or -1 when `dst`'s
 * reverse index cannot be built (out of memory: `pos` is then incomplete).
 * `pos` may be `ids` itself.  Sequential: callers
 * run it in setup, never in a worker. */
int64_t ray_sym_domain_xlat(ray_sym_domain_t* src, ray_sym_domain_t* dst,
                            const int64_t* ids, int64_t n, int64_t* pos);
/* Drops every translation cache: ray_sym_destroy calls it, as the runtime
 * table's ids are about to be reassigned. */
void ray_sym_domain_xlat_reset(void);
/* Test hooks: the byte bound all translation caches share (0 = the
 * default, a sixteenth of the anon watermark), and the bytes they hold. */
void   ray_sym_domain_test_xlat_bound(size_t bytes);
size_t ray_sym_domain_test_xlat_bytes(void);

/* Position → runtime-intern-id translation table.
 *
 *   RUNTIME: NULL — ids ARE runtime ids, callers use them as-is.
 *   FILE:    `count` entries, lut[pos] = ray_sym_intern(vocab[pos]);
 *            built ONCE on first request (double-checked under the
 *            domain lock, atomically published), then lock-free reads.
 *            Invalidated by growth: an append retires it (the pointer
 *            stays valid memory), a reopen after external growth frees
 *            it — same rule as a raw snapshot, see ray_sym_domain_raw_pin.
 *
 * Building the LUT INTERNS the whole vocabulary into the global table —
 * the sanctioned, SEQUENTIAL one-time cost of crossing a FILE domain
 * into runtime-id space (O(|vocabulary|), never O(rows)).  Contract:
 * any path that translates ids inside ray_pool_dispatch workers must
 * obtain the LUT during sequential setup (join/window setup do), so its
 * workers only read it.  A call one of pmap's workers makes may build it,
 * as any thread may intern (#2630): under the domain lock, once.
 * Returns NULL on OOM (FILE domains with a non-empty vocabulary). */
const int64_t* ray_sym_domain_runtime_lut(ray_sym_domain_t* dom);
/* The runtime-id LUT when it is built (NULL otherwise, or for the runtime
 * domain): what a caller reads without building it. */
const int64_t* ray_sym_domain_runtime_lut_built(ray_sym_domain_t* dom);

/* The runtime id of position `pos`: the id itself for the runtime domain; for a FILE domain the LUT's entry when it is built, else
 * the one string at `pos` interned: a cell of a large vocabulary costs one
 * lookup, not the vocabulary.  The LUT is built for a small vocabulary
 * (RAY_SYM_LUT_SMALL entries at most), and once the cells resolved one at
 * a time since it was last dropped (or never built), here and by
 * ray_sym_domain_runtime_ids, reached a quarter of the vocabulary before
 * this one (building it costs about what they did, so repeated operations
 * on a few cells cost at most about one build more than building it
 * first, and one operation pays for its own cells).  The count is one
 * atomic for every thread: the cells pmap's workers resolve add to it as
 * the calling thread's do, and whichever thread passes the mark builds the
 * LUT, under the domain lock.  Which symbols are interned and when the LUT
 * is built may differ from run to run; the symbols answered do not.  -1
 * for a position the domain does not hold (or an import domain's), or
 * when the intern fails. */
#define RAY_SYM_LUT_SMALL 4096
/* The part of a vocabulary whose cells, resolved one at a time, make its
 * LUT worth building (ray_sym_domain_runtime_id). */
#define RAY_SYM_ASK_PART  4
int64_t ray_sym_domain_runtime_id(ray_sym_domain_t* dom, int64_t pos);

/* The same for n cells (positions read from `cells` at the SYM width in
 * `attrs`) into out[0..n): through the LUT when it is built, when the
 * cells are at least half as many as the vocabulary, or when the
 * vocabulary is small (it is built then), else the cells' own strings
 * interned (a small memo of recent positions skips repeats), counted with
 * the single cells towards building the LUT (see
 * ray_sym_domain_runtime_id: this call builds it when they reached a
 * quarter of the vocabulary before it).  The null stays 0; a position the
 * domain does not hold gives -1, and the first such cell's index is left in
 * *bad when given (-1 when there is none), found in the same pass.  False
 * on out of memory (`out` then incomplete). */
bool ray_sym_domain_runtime_ids(ray_sym_domain_t* dom, const void* cells, uint8_t attrs,
                                int64_t n, int64_t* out, int64_t* bad);
/* The same for the cells of a few rows (the join's: at most
 * RAY_SYM_LUT_SMALL of both sides together): never through a LUT not yet
 * built, and not counted towards building one, so only the strings the
 * cells name are read and interned, never the vocabulary.  Each cell is
 * an intern; a memo of 256 recent positions skips some repeats. */
bool ray_sym_domain_runtime_ids_rows(ray_sym_domain_t* dom, const void* cells, uint8_t attrs,
                                     int64_t n, int64_t* out);

/* Find-or-append.  RUNTIME: delegates to ray_sym_intern.  FILE:
 * append-only in-memory tail over the mmapped base; an empty domain is
 * seeded with "" at position 0 before the first real symbol.  Returns
 * the position, or -1 on OOM.  Appends are visible to every holder of
 * the shared object immediately; ray_sym_domain_flush persists them. */
int64_t ray_sym_domain_intern(ray_sym_domain_t* dom, const char* str, size_t len);
/* The same for the text of an existing symbol (a save copying a column's
 * names): a name with a NUL byte, which a symbol file written before
 * table/sym.h refused new ones may hold, is appended as written; the plain
 * form refuses it (-1).  FILE and RUNTIME domains. */
int64_t ray_sym_domain_intern_stored(ray_sym_domain_t* dom, const char* str, size_t len);
/* True once `dom` has produced the atom of a name with a NUL byte (the
 * runtime domain: ray_sym_nul_seen); set before that atom is published and
 * kept for the domain's life (the runtime table's flag starts clear again
 * with a new table), so a caller that resolved cells of `dom` and then reads
 * false met no such name. */
bool ray_sym_domain_nul_seen(ray_sym_domain_t* dom);

/* Batch find-or-append of n strings (hashes[i] = (uint32_t)ray_hash_bytes
 * of strs[i]); out_pos[i] receives the position.  Repeats inside the
 * batch resolve to one position.  FILE: the lookup of the existing
 * vocabulary runs in parallel on the pool; new strings are appended in
 * batch order (a string's first occurrence), whatever the worker count.  RUNTIME: one ray_sym_intern per entry.
 * Returns false on OOM (out_pos then holds -1 for the entries not
 * resolved). */
bool ray_sym_domain_intern_batch(ray_sym_domain_t* dom, int64_t n,
                                 const char* const* strs, const size_t* lens,
                                 const uint32_t* hashes, int64_t* out_pos);
#ifdef DEBUG
enum {
    RAY_SYM_DOMAIN_CANCEL_PROBE = 1,
    RAY_SYM_DOMAIN_CANCEL_DEDUPE = 2,
    RAY_SYM_DOMAIN_CANCEL_INSERT = 3,  /* before the commit's insert dispatch */
    RAY_SYM_DOMAIN_CANCEL_PRELOAD = 4  /* before a whole read's chunks are read (dom_preload) */
};
void ray_sym_domain_batch_cancel_for_test(int phase);
#endif
/* Tests: fn(event, path) is called at points of a symfile's open and
 * append that a test steers or observes; NULL disarms (ray_test_hooks_off). */
enum {
    RAY_SYM_DOMAIN_EV_MAPPED    = 1,   /* a symfile was just mapped, before its count is used (open, reopen after growth) */
    RAY_SYM_DOMAIN_EV_SYNC_FILE = 2,   /* the symfile is about to be synced to media */
    RAY_SYM_DOMAIN_EV_COUNT     = 3,   /* the header count of an append was just written */
    RAY_SYM_DOMAIN_EV_SYNC_DIR  = 4,   /* the symfile's directory is about to be synced */
    RAY_SYM_DOMAIN_EV_HEADER    = 5,   /* a symfile's header count was just read, before it is mapped */
    RAY_SYM_DOMAIN_EV_PRELOAD   = 6,   /* a symfile is about to be read whole (ray_sym_domain_preload_arm) */
    RAY_SYM_DOMAIN_EV_NAMED     = 7    /* the pages of entries a reader named are about to be read (ray_sym_domain_raw_want_marked) */
};
void ray_sym_domain_test_hook(void (*fn)(int event, const char* path));
/* Test hook: domains detached from the cache because their file was
 * replaced at its path (#1497) and not yet freed. */
int64_t ray_sym_domain_test_replaced_live(void);
/* The same with hashes[i] = ray_hash_bytes of strs[i], all 64 bits: the
 * import dictionary keys on them (the 32-bit entry point hashes its strings
 * again for it); the other domains take their low 32 bits. */
/* The positions of the strings the domain holds, -1 for the others (or
 * for any it could not tell), adding none: an import dictionary's or a
 * file domain's lock-free lookups, safe from several threads at once and
 * beside an intern.  False when nothing was looked up (no index yet,
 * another kind of domain). */
bool ray_sym_domain_find_batch64(ray_sym_domain_t* dom, int64_t n,
                                 const char* const* strs, const size_t* lens,
                                 const uint64_t* hashes, int64_t* out_pos);
bool ray_sym_domain_intern_batch64(ray_sym_domain_t* dom, int64_t n,
                                   const char* const* strs, const size_t* lens,
                                   const uint64_t* hashes, int64_t* out_pos);

/* Number of entries in the domain. */
int64_t ray_sym_domain_count(ray_sym_domain_t* dom);

/* Resolved (realpath) symfile path; NULL for the runtime domain. */
const char* ray_sym_domain_path(ray_sym_domain_t* dom);

/* Write base + dirty tail to the symfile (tmp + atomic rename under the
 * `.lk` flock).  Verifies the on-disk file still matches this object's
 * persisted prefix first — divergence is a hard RAY_ERR_CORRUPT
 * ("concurrent writer"), never a silent remap.  No-op (RAY_OK) when
 * nothing new was interned.  RUNTIME: RAY_OK (the global table owns its
 * own persistence). */
ray_err_t ray_sym_domain_flush(ray_sym_domain_t* dom, bool durable);

/* Append the entries interned since the last flush to the symfile in place,
 * instead of rewriting the whole file through a tmp + rename: the cost
 * follows the new entries, not the file.  The header count is the commit
 * point: the records are written first, synced (`durable`), and only then
 * the count is written and synced, so a power loss leaves the old count
 * or a count whose records are all there.  Records past the header count
 * (a torn append's tail) are ignored by an open and written over by the
 * next append.  Same `.lk` lock as ray_sym_domain_flush; the file must
 * still have the persisted size.  No-op (RAY_OK, no write, no sync) when
 * nothing new was interned; `durable` syncs the file and its directory
 * only when new entries were written, or earlier non-durable flushes left
 * some unsynced. */
ray_err_t ray_sym_domain_flush_append(ray_sym_domain_t* dom, bool durable);

/* Rewrite the plain symfile at `path` compressed: each string coded with an
 * FSST symbol table trained on a sample of them (domain.c, "STRZ"), the
 * positions, lengths and index kept.  For a file written whole and read
 * after, such as one column's vocabulary: reads of an entry then decode it
 * (ray_sym_domain_raw_str), and the file and the memory it takes when read
 * shrink.  No domain may have the file open (RAY_ERR_DOMAIN).  A file with
 * no entries, one already compressed or one no table helps stays as it is
 * (RAY_OK).  No writer codes symfiles now (the Parquet import writes them
 * plain): this builds the coded files that earlier imports wrote, which
 * still open and append, for the tests of those paths. */
ray_err_t ray_sym_domain_compress(const char* path);

/* RAY_SYM_AUDIT=1 support (cached at ray_sym_init): when set,
 * ray_sym_vec_cell cross-checks every resolution and aborts with full
 * context on an invariant violation (unresolvable atom / position out
 * of domain range).  OFF by default — a single predictable branch. */
extern uint8_t ray_g_sym_audit;
void ray_sym_audit_cell(ray_t* vec, int64_t row, int64_t pos, ray_t* resolved);

#endif /* RAY_DOMAIN_H */
