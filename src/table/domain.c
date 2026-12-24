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
 * domain.c -- Symbol-resolution domains (see domain.h).
 *
 * The FILE-domain reader is INDEPENDENT of g_sym/sym.c: it shares only
 * the on-disk STRL format knowledge (4-byte "STRL" magic, int64 count,
 * then count x [u32 len | bytes] records).  The ONLY touchpoint with
 * the global intern table is the runtime-id LUT build (sanctioned,
 * sequential) and the RAY_SYM_AUDIT failure path.
 *
 * Post-flip (Task 7b) a FILE domain is base + tail: the mmapped file at
 * open time plus in-memory appended symbols (ray_sym_domain_intern).
 * Append-only; positions are permanent; ray_sym_domain_flush persists
 * base+tail atomically under the symfile's flock.
 *
 * Concurrency: one global mutex guards the cache list, FILE-domain
 * refcounts, appends, the lazily built reverse index and the runtime-id
 * LUT build. Bulk imports can hold it while growing a large dictionary;
 * contending workers sleep instead of spending CPU time spinning. The
 * hot read paths are LOCK-FREE: ray_sym_domain_str reads the
 * atomically published (count, atoms) pair — appends publish a slot
 * write with a release store of the count, growth REPLACES the array —
 * ray_sym_domain_raw_pin copies the published (map, checkpoints, count)
 * record, and ray_sym_domain_runtime_lut reads an atomically published
 * array (invalidated and rebuilt across appends).  The runtime singleton
 * never touches the lock (immortal, delegates to sym.c's own locking).
 *
 * What happens to a REPLACED array, record or mapping depends on who can
 * still be reading it:
 *   - append paths (dom_append_locked, the batch commit): import workers
 *     probe a snapshot outside the lock while another worker commits, so
 *     the old one is RETIRED (dom_retire) and freed with the domain; a
 *     stale pointer is always valid memory covering every position below
 *     its publish count.
 *   - external extend (dom_extend_from_file_locked: the symfile grew under
 *     another process, reopened on a cache hit): FREED at once
 *     (dom_drop_locked), unless a batch intern is in flight, then retired.
 *     Safe because a reopen runs under the lock on the calling thread
 *     between kernels: the pool is fork-join (the main thread is worker 0,
 *     a dispatch drains before it returns), the IPC loop is one thread,
 *     every reopen site runs before a dispatch, and the one lock-free
 *     reader that outlives a lock release — the batch probe — is counted
 *     in batch_inflight.  The flush paths (ray_sym_domain_flush, _append)
 *     also read `atoms` after releasing the lock, but only while
 *     count != disk_count, and an extend refuses a dirty domain, so no
 *     extend can run while they read.  Retiring here too was #717: a
 *     replica reopening
 *     on a timer never drops its last reference, so every reopen leaked a
 *     generation.  The contract this rests on is in domain.h at
 *     ray_sym_domain_raw_pin: no pin across a reopen, no reopen under a
 *     running kernel.
 */

#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE
#elif !defined(_WIN32)
#  define _GNU_SOURCE       /* realpath */
#endif

#include "core/termesc.h"   /* paths printed escaped (#1935) */
#include "domain.h"
#include "core/profile.h"   /* phase ticks of the batch intern */
#include "core/platform.h"  /* ray_vm_map_file / ray_vm_unmap_file */
#include "mem/heap.h"
#include "mem/sys.h"   /* domain buffers are process-global → mmap-backed, not buddy */
#include "mem/arena.h"   /* ray_arena_t / ray_arena_str — domain atom storage */
#include "store/part.h"     /* discard unused partition-owned FILE domains */
#include "store/fileio.h"   /* flock + tmp/rename protocol for flush */
#include "ops/hash.h"       /* ray_hash_bytes (same hash family as g_sym) */
#include "core/pool.h"      /* batch intern: parallel read-only probe */
#include "sym.h"            /* ray_sym_intern_prehashed (runtime fallback) */
#include "symimp.h"         /* DOM_IMPORT */
#include "store/enccol.h"   /* ray_enccol_of: a generation-2 SYM column's domain */
#include "store/fsst.h"     /* compressed symfiles: each record FSST-coded */
#include <stdatomic.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <libgen.h>
#include <sys/stat.h>
#include <limits.h>
#if defined(RAY_OS_WINDOWS)
#include <windows.h>
#elif !defined(RAY_OS_WASM)
#include <pthread.h>
#endif
#include <errno.h>
#if defined(RAY_OS_WINDOWS)
#include <process.h>
#include <io.h>                    /* _chsize_s: dom_ftruncate */
#define dom_pid() ((unsigned long long)_getpid())
#else
#include <unistd.h>
#include <fcntl.h>                 /* dom_src_open: explicit reads */
#include <dirent.h>
#include <signal.h>                /* kill(pid, 0): a temporary file's writer still runs */
#define dom_pid() ((unsigned long long)getpid())
#endif
#ifndef PATH_MAX
#  define PATH_MAX 4096
#endif

/* Same on-disk format constant as src/table/sym.c (private there). */
#define DOMAIN_STRL_MAGIC 0x4C525453U /* "STRL" */

/* A compressed symfile, "STRZ": the STRL header, then the FSST symbol table
 * the records are coded with (fixed size: the symbol count, 255 lengths,
 * 255 symbols of 8 bytes), then one record per entry, [u32 coded length |
 * coded bytes].  Its index (.ix) gives each entry's string length decoded,
 * as for a plain file, so a length is still read without its record; the
 * records of a block are walked by their own headers.  Written by
 * ray_sym_domain_compress; appends to it are coded with its table. */
#define DOMAIN_STRZ_MAGIC 0x5A525453U /* "STRZ" */
#define DOM_Z_TAB  (1 + 255 + 255 * 8)
#define DOM_Z_REC0 ((size_t)12 + DOM_Z_TAB)   /* byte offset of a compressed file's first record */

typedef enum {
    DOM_RUNTIME = 0,
    DOM_FILE    = 1,
    /* A symbol file one converter builds alone (ray_symimp_t): intern,
     * count, flush and release only. */
    DOM_IMPORT  = 2,
} dom_kind_t;

/* ---- per-domain string-atom arena ----------------------------------------
 *
 * String atoms for a FILE domain are LAZILY materialized on first access and
 * allocated from a per-domain ray_arena_t (mem/arena.c — mmap-backed via
 * ray_sys_alloc, the same arena the global sym table uses) instead of the
 * per-thread buddy heap.  Two reasons it must NOT be the buddy heap:
 *   - Lazy materialization runs on ray_pool_dispatch WORKER threads during
 *     query execution; each worker owns a distinct buddy heap.  An atom built
 *     with ray_str() there would land on a worker heap that the process-global
 *     domain cache outlives → use-after-free when that heap tears down.  The
 *     arena's chunks are thread-independent and freed only at dom_destroy.
 *   - ray_arena_str atoms carry RAY_ATTR_ARENA: ray_free / retain / release all
 *     no-op on them, so they are refcount-free and bulk-freed by the arena. */

/* Retired allocations (replaced atom arrays / invalidated LUTs): kept
 * alive until domain destroy so lock-free readers holding a stale
 * pointer never touch freed memory. */
typedef struct dom_retired_s {
    void* ptr;
    struct dom_retired_s* next;
} dom_retired_t;
typedef struct dom_retired_map_s {
    void*  map;
    size_t size;
    struct dom_retired_map_s* next;
} dom_retired_map_t;
/* ---- sparse record index ---------------------------------------------------
 *
 * A symfile's records are variable-length, so finding entry `pos` needs the
 * byte offset of a record at or before it.  The domain keeps a block table:
 * blocks of DOM_IX_STRIDE (28) entries, each one cache line (64 bytes): the
 * offset of its first record (a checkpoint) and the length of each entry's
 * string in two bytes (65535: 65535 or longer, the record's own u32 then
 * says).  Entry j of block pos / 28 is found from the checkpoint by adding up
 * the records before it — from the lengths, a 65535 one from its record
 * header — so a lookup touches one cache line of the table and reads the
 * record it wants and nothing before it, and a string's length needs no
 * record at all unless it is 65535 or longer (ray_sym_domain_raw_len).
 *
 * The table is persisted next to the symfile, in `<symfile>.ix`, so that
 * opening a domain reads neither the records nor the table: only the 128-byte
 * header; the blocks are mapped and paged in as entries are read.  An index
 * is used only for the very file it was written for: the inode, the
 * modification and status-change times and the size it records match the
 * mapped file's.  Anything else (another file of the name, the file grown
 * or rewritten by a writer that left the index as it was, an earlier
 * format) is not used: the open walks every record once, reading the file
 * in large explicit reads (dom_src_t), and writes the index anew.  The
 * symfile and its index are ours: an index that names the file is read as
 * written, with no check of its blocks or of the records.
 *
 * The index file (all integers little-endian):
 *
 *   0  u32 "STRX"   4 u32 version   8 u32 stride (28)   12 u32 0
 *  16  i64 count: entries covered   24 u64 end: byte offset past their records
 *  32  u64 inode, 40 u64 stamp of the modification and status-change times
 *      of the file it was written for
 *  48  u64 checkpoint of the last block (n - 1)
 *  56  u32 0   60 u32 0   64 u32 0   68 u32 0
 *  72  u64 cap: block slots               80 .. 127: zeros
 * 128  n blocks of 64 bytes, n = ceil(count / 28), then zeros up to cap:
 *      u64 offset of the block's first record, then 28 u16 lengths (those
 *      past `count` in the last block: 0)
 *
 * The symfile is append-only, and so is the block array: a writer that
 * appended records writes the block the old entries ended in and the
 * blocks they open into the reserved slots, then the header — the cost of
 * what it appended — and writes the index whole (tmp + rename, with room
 * for more blocks) when the slots run out or the index on disk is not the
 * one it last read or wrote.  It is a cache, never the only copy of
 * anything: never synced. */
#define DOM_IX_STRIDE  ((int64_t)RAY_SYM_INDEX_STRIDE)
typedef ray_sym_ixblk_t dom_ixb_t;
#define DOM_IX_MAGIC   0x58525453U   /* "STRX" */
#define DOM_IX_VERSION 5u
#define DOM_IX_HDR     128           /* the blocks start on a cache line */
#define DOM_IX_HEAD    4096          /* an extend compares this many bytes of the first records */
#define DOM_LEN_LONG   65535         /* a length of 65535: the escape, 65535 or longer, its record header says */

/* The block table of an image of `count` entries whose records end at
 * `end`; one allocation.  The entries' lengths: this allocation's own (a
 * walk), or the mapped index file (the domain keeps the mapping until it
 * dies). */
typedef struct dom_blk_s {
    int64_t        n;
    int64_t        count;
    uint64_t       end;
    const dom_ixb_t* ib;       /* block k: starts at map + ib[k].off, its entries' lengths */
    dom_ixb_t*     own_ib;     /* ib, when this allocation holds it (a walk) */
    /* block k's content hash (dom_bh_of over its records' bytes, the last
     * block over the records it holds): the sidecar's, mapped, or this
     * allocation's own (computed from the records); NULL when none */
    const uint64_t* bh;
    uint64_t*      own_bh;
    /* bh is the mapped sidecar's (its slots summed to its header at open).  A
     * writer appends to that file in place, so of its slots only those of
     * the blocks before the last one are this image's for good; the last
     * block's hash and the sum of them all are the header's as it was
     * read, kept here, and a remount holds the slots to that sum
     * (dom_blk_bh_usable).  Its inode and size tell a file cut or grown in
     * place, which no writer does. */
    bool           bh_mapped;
    uint64_t       bh_ino;
    size_t         bh_msz;
    uint64_t       bh_sum;
    uint64_t       bh_last;
} dom_blk_t;

/* Block k's hash (b->bh set). */
static inline uint64_t dom_blk_bh(const dom_blk_t* b, int64_t k) {
    return b->bh_mapped && k == b->n - 1 ? b->bh_last : b->bh[k];
}

typedef struct dom_raw_snap_s {
    const unsigned char* map;
    dom_blk_t*           blk;
    int64_t              count;
} dom_raw_snap_t;

/* Growable checkpoint list (sys memory: process-global, like the domain). */
typedef struct {
    uint64_t* v;
    int64_t   n, cap;
} dom_ck_t;

/* ---- atom slots --------------------------------------------------------------
 *
 * atoms[pos] is reached through a directory of fixed-size slot chunks, a
 * chunk allocated (zeroed, from the domain arena) the first time a slot in
 * it is set.  A flat array of one pointer per entry would commit 8 bytes per
 * entry of the vocabulary at open, materialized or not. */
#define DOM_SLOT_LOG 11
#define DOM_SLOTS    ((int64_t)1 << DOM_SLOT_LOG)
typedef struct {
    _Atomic(ray_t*) a[DOM_SLOTS];
} dom_slots_t;
typedef struct {
    int64_t                n;     /* chunk pointers: covers n * DOM_SLOTS slots */
    _Atomic(dom_slots_t*)  c[];
} dom_dir_t;

struct ray_sym_domain_s {
    uint8_t   kind;        /* dom_kind_t */
    bool      immortal;    /* runtime singleton: retain/release skip */
    bool      text;        /* private: holds a STR column's strings (ray_sym_domain_set_text) */
    bool      replaced;    /* FILE: detached from the cache because its file was
                            * replaced at the path (#1497): the holders keep it,
                            * and it never writes to the path again */
    uint32_t  rc;          /* FILE: open/attach refs (guarded by lock) */
    char*     path;        /* FILE: malloc'd resolved path; NULL for runtime */

    /* FILE: base mapping of the symfile as of open (NULL for a freshly
     * created domain with no file yet). */
    void*     map;
    size_t    map_size;
    size_t    map_end;     /* where the mapping's `base_count` records end: the
                            * header count is authoritative, so bytes past it
                            * (a torn append's tail) are ignored */
    ray_file_id_t map_id;  /* the mapped file's identity (from its descriptor) */
    int64_t   base_count;  /* entries that came from the mapping */

    /* FILE: persisted state — how much of the vocabulary the file holds
     * (updated at open / extend / flush) and the exact byte size of the
     * file at that point (cache-hit revalidation key). */
    int64_t   disk_count;
    size_t    disk_size;
    size_t    disk_end;    /* where the `disk_count` records end (<= disk_size) */
    int64_t   sync_count;  /* entries known to be synced to media: a durable
                            * append flush with nothing new and nothing
                            * unsynced writes and syncs nothing */
    ray_file_id_t disk_id; /* identity of the last persisted image, not map */

    /* FILE: published vocabulary — (atoms, count) pair.  atoms[i] is the
     * string atom for position i (borrowed by callers), LAZILY materialized
     * on first access from the arena.  A slot is NULL until materialized;
     * the per-slot publication is an atomic release store.  count is
     * release-published AFTER the slot write (for appends); growth REPLACES
     * the array via atomic store; an append retires the old one, an external
     * extend frees it (see the concurrency note above).  Lock-free readers
     * load count (acquire) then atoms (acquire) then the slot (acquire). */
    _Atomic(int64_t)  count;
    _Atomic(dom_dir_t*) atoms;
    int64_t   atoms_cap;   /* slots the directory covers; guarded by g_dom_lock */
    /* FILE: an atom of a name with a NUL byte has been made (stored before
     * that atom's slot is published); ray_sym_domain_nul_seen. */
    _Atomic(bool) nul_seen;

    /* FILE: per-domain ray_arena_t backing every materialized string atom
     * (lazy file slots + runtime-appended interns).  Atoms carry
     * RAY_ATTR_ARENA (refcount-free); ray_arena_destroy bulk-frees them.
     * Guarded by g_dom_lock (only ever touched under it). */
    ray_arena_t* arena;

    /* FILE: block table of the mapped records, the file prefix
     * [0, base_count) (see the sparse record index above): from the index
     * file or one walk at open.  Read under g_dom_lock; lock-free readers
     * take it from the raw snapshot.  NULL when base_count == 0. */
    dom_blk_t* blk;
    /* FILE: what the index did for this domain (ray_sym_domain_ix_info). */
    bool      ix_used;          /* the open took its blocks from the index */
    /* FILE: checkpoints of the entries this process flushed past the
     * mapping, positions in [base_count, disk_count) that are multiples of
     * the stride, offsets in the file as written.  Guarded by the symfile's
     * `.lk` flock (the flush paths), published under g_dom_lock. */
    dom_ck_t  wck;
    /* FILE: entries, and the byte offset past their records, the index
     * file covered when this process last read or wrote it. */
    _Atomic(int64_t)  ix_count;
    _Atomic(uint64_t) ix_end;
    int64_t   ix_covered;   /* entries the open (or extend) took from the index */
    /* Published raw snapshot (see ray_sym_domain_raw_pin): map, checkpoints
     * and the file-prefix count as one immutable record.  Replaced whole on
     * extend; the previous record, its checkpoints and its mapping are freed
     * then, or retired (retired / retired_maps) while a batch intern is
     * probing outside the lock — see the concurrency note above. */
    _Atomic(struct dom_raw_snap_s*) raw_snap;
    struct dom_retired_map_s* retired_maps;

    /* FILE, lazy: position → runtime intern id.  Built under g_dom_lock
     * (the build INTERNS the vocabulary into the global table —
     * sequential by contract, see the header), published with release
     * semantics; reads are lock-free.  Appends invalidate it (retire +
     * NULL); the next request rebuilds over the grown vocabulary. */
    _Atomic(int64_t*) runtime_lut;
    /* FILE: cells translated one at a time (ray_sym_domain_runtime_id /
     * _ids without the LUT) since the LUT was last absent, by every thread
     * (pool workers too): past a quarter of the vocabulary the LUT is built
     * (dom_rt_ask). */
    _Atomic(int64_t)  rt_asks;

    /* FILE, lazy: reverse index — (hash32 << 32) | (pos + 1), 0 = empty.
     * Same bucket encoding as g_sym (sym.c).  Invariant: when buckets
     * exist they cover EVERY published entry (lazy build is full; intern
     * inserts incrementally; growth rebuilds).  Guarded by g_dom_lock. */
    uint64_t* buckets;
    uint64_t  bucket_mask; /* cap - 1; 0 = not built yet */
    /* What ray_sym_domain_find_few's passes have read while the reverse
     * index was not built, in records the build would read (see
     * dom_scan_few_locked).  Guarded by g_dom_lock. */
    int64_t   scan_seen;
    /* The strings ray_sym_domain_find_few looked up last (DOM_FIND_MEMO,
     * replaced in turn): a position found stays the string's (positions
     * never move), an absence holds while the entry count is the one it was
     * found at.  Guarded by g_dom_lock. */
    struct dom_find_memo_s* find_memo;
    uint32_t  find_memo_next;
    /* Batch interns currently probing a snapshot of `buckets` outside the
     * lock (guarded by g_dom_lock).  While non-zero, whatever an extend
     * or an index rebuild replaces is retired instead of freed. */
    int32_t   batch_inflight;

    dom_retired_t* retired; /* replaced directories, checkpoints, snapshot records, LUTs */

    struct ray_symimp_s* imp; /* DOM_IMPORT: the import dictionary */

    /* FILE, compressed symfile: its symbol table and the encoder's index
     * (immutable after open), the byte offset of its first record (12 for
     * a plain file), and a decode buffer for the paths under g_dom_lock. */
    ray_fsst_table_t* z;
    ray_fsst_index_t* zix;
    size_t    rec0;
    uint8_t*  zbuf;
    size_t    zcap;

    /* FILE: the bytes of the file read whole (dom_preload); 0: lazy */
    size_t    preloaded;
    /* FILE: 1 + the headroom of the whole read a table open left to the
     * first query that reads the entries broadly (ray_sym_domain_preload_arm);
     * 0: none due */
    _Atomic(int64_t) preload_due;

    struct ray_sym_domain_s* next; /* cache chain */
};

/* ---- runtime singleton --------------------------------------------------- */

static struct ray_sym_domain_s g_runtime_domain = {
    .kind     = DOM_RUNTIME,
    .immortal = true,
};

ray_sym_domain_t* ray_sym_runtime_domain(void) {
    return &g_runtime_domain;
}

/* ---- cache + lock --------------------------------------------------------- */

static ray_sym_domain_t* g_domains = NULL;

/* The translation cache of one (src, dst) pair (ray_sym_domain_xlat): open
 * addressing on the source id, 8-byte entries (an id or position past
 * INT32_MAX is answered but not kept), slot id -1 = empty, pos -1 = string
 * absent from dst.  One list for every pair, so releasing a domain finds
 * the caches that name it on either side; the entry arrays of all of them
 * together stay under dom_xlat_bound().  Guarded by g_dom_lock. */
typedef struct { int32_t id; int32_t pos; } dom_xlat_ent_t;
typedef struct dom_xlat_s {
    ray_sym_domain_t* src;
    ray_sym_domain_t* dst;
    int64_t   dst_count;    /* dst's entry count the -1 entries hold for */
    uint64_t  cap;          /* power of two, n <= cap / 2; 0 = no table yet */
    uint64_t  n;
    uint64_t  neg;          /* entries with pos -1 */
    dom_xlat_ent_t* ents;
    struct dom_xlat_s* next;
} dom_xlat_t;
static dom_xlat_t* g_xlat = NULL;
static size_t g_xlat_bytes = 0;         /* the entry arrays of every cache */
static size_t g_xlat_bound_override = 0; /* ray_sym_domain_test_xlat_bound */

#if defined(RAY_OS_WINDOWS)
static SRWLOCK g_dom_lock = SRWLOCK_INIT;
static inline void dom_lock(void) {
    AcquireSRWLockExclusive(&g_dom_lock);
}
static inline void dom_unlock(void) {
    ReleaseSRWLockExclusive(&g_dom_lock);
}
#elif defined(RAY_OS_WASM)
/* The WASM runtime is single-threaded. */
static inline void dom_lock(void) {}
static inline void dom_unlock(void) {}
#else
static pthread_mutex_t g_dom_lock = PTHREAD_MUTEX_INITIALIZER;
static inline void dom_lock(void) { pthread_mutex_lock(&g_dom_lock); }
static inline void dom_unlock(void) { pthread_mutex_unlock(&g_dom_lock); }
#endif

/* ---- FILE domain construction / destruction ------------------------------- */

/* realpath(3) contract: absolute path of an EXISTING file, else NULL.
 * Windows has no realpath; _fullpath only normalizes (it succeeds for
 * missing files too), so existence is checked separately. */
static char* dom_realpath(const char* path, char resolved[PATH_MAX]) {
#if defined(RAY_OS_WINDOWS)
    if (!_fullpath(resolved, path, PATH_MAX)) return NULL;
    if (GetFileAttributesA(resolved) == INVALID_FILE_ATTRIBUTES) return NULL;
    return resolved;
#else
    return realpath(path, resolved);
#endif
}

/* Do two resolved paths name the same file?  On Windows one file is
 * reachable as C:\db\sym, C:\db/sym or C:\DB\Sym (NTFS is case-insensitive
 * and _fullpath keeps the caller's separators and case), so compare with
 * '\\' == '/' and ASCII case folded — a plain strcmp would key one symfile
 * twice and open two diverging domains for it.  The paths themselves are
 * left as given: they are also used to create the file. */
static bool dom_path_eq(const char* a, const char* b) {
#if defined(RAY_OS_WINDOWS)
    for (;; a++, b++) {
        char ca = *a == '\\' ? '/' : *a;
        char cb = *b == '\\' ? '/' : *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return false;
        if (!ca) return true;
    }
#else
    return strcmp(a, b) == 0;
#endif
}

/* Resolved cache key for `path`.  realpath of the file when it exists;
 * for to-be-created symfiles, realpath of the parent + "/" + basename
 * (the parent must exist).  malloc'd. */
static char* dom_resolve_path(const char* path) {
    /* Fixed-buffer realpath (POSIX form) + ray_alloc_raw for the result — avoids
     * realpath(NULL)/strdup's libc-malloc'd buffers, so the returned key is
     * uniformly buddy-allocated and the caller releases it with ray_free_raw. */
    char resolved[PATH_MAX];
    if (dom_realpath(path, resolved)) {
        size_t n = strlen(resolved);
        char* out = (char*)ray_sys_alloc(n + 1);
        if (out) memcpy(out, resolved, n + 1);
        return out;
    }

    char tmp[1024];
    size_t plen = strlen(path);
    if (plen == 0 || plen >= sizeof(tmp)) return NULL;
    memcpy(tmp, path, plen + 1);
    char* base = basename(tmp);
    char bbuf[1024];
    size_t blen = strlen(base);
    if (blen >= sizeof(bbuf)) return NULL;
    memcpy(bbuf, base, blen + 1);
    /* basename may have modified tmp; recompute dirname on a fresh copy */
    memcpy(tmp, path, plen + 1);
    char* dir = dirname(tmp);
    char rdir[PATH_MAX];
    if (!dom_realpath(dir, rdir)) return NULL;
    size_t dlen = strlen(rdir);
    char* out = (char*)ray_sys_alloc(dlen + 1 + blen + 1);
    if (!out) return NULL;
    memcpy(out, rdir, dlen);
    out[dlen] = '/';
    memcpy(out + dlen + 1, bbuf, blen + 1);
    return out;
}

/* Retire an allocation that lock-free readers may still hold. */
static bool dom_retire(ray_sym_domain_t* d, void* p) {
    if (!p) return true;
    dom_retired_t* r = (dom_retired_t*)ray_sys_alloc(sizeof(*r));
    if (!r) return false;
    r->ptr = p;
    r->next = d->retired;
    d->retired = r;
    return true;
}

/* Drop something a lock-free reader of this domain MAY hold: freed at once
 * unless a batch intern is probing a snapshot outside the lock, then
 * retired with the domain.  Correct only where no other reader can be
 * holding it -- the reverse index (probed by batch interns alone) and the
 * generation replaced by an external extend (see the concurrency note at
 * the top of the file: a reopen runs between kernels, and a pin does not
 * survive one).  The append paths keep dom_retire: their readers are the
 * concurrent import workers. */
static bool dom_drop_locked(ray_sym_domain_t* d, void* old) {
    if (!old) return true;
    if (d->batch_inflight == 0) { ray_sys_free(old); return true; }
    return dom_retire(d, old);
}
static bool dom_drop_buckets_locked(ray_sym_domain_t* d, uint64_t* old) {
    return dom_drop_locked(d, old);
}

/* Publish (map, block table, count) as the domain's raw snapshot.  The
 * previous record is dropped (external extend: no reader holds it) or
 * retired.  Called with the file's current image in place. */
static bool dom_publish_raw_snap(ray_sym_domain_t* d, bool drop_old) {
    dom_raw_snap_t* snap = NULL;
    if (d->map && d->blk && d->base_count > 0) {
        snap = (dom_raw_snap_t*)ray_sys_alloc(sizeof(*snap));
        if (!snap) return false;
        snap->map = (const unsigned char*)d->map;
        snap->blk = d->blk;
        snap->count = d->base_count;
    }
    dom_raw_snap_t* old = atomic_exchange_explicit(&d->raw_snap, snap, memory_order_acq_rel);
    if (old) (void)(drop_old ? dom_drop_locked(d, old) : dom_retire(d, old));
    return true;
}

/* ---- atom slots ---------------------------------------------------------- */

/* A directory covering `slots` slots (whole chunks), carrying the chunks of
 * `old`.  NULL on OOM.  Fresh pointers are NULL (sys memory is zeroed). */
static dom_dir_t* dom_dir_new(int64_t slots, dom_dir_t* old) {
    int64_t n = (slots + DOM_SLOTS - 1) >> DOM_SLOT_LOG;
    if (n < 1) n = 1;
    dom_dir_t* dir = (dom_dir_t*)ray_sys_alloc(sizeof(dom_dir_t) +
                                               (size_t)n * sizeof(dom_slots_t*));
    if (!dir) return NULL;
    dir->n = n;
    int64_t keep = old ? (old->n < n ? old->n : n) : 0;
    for (int64_t k = 0; k < keep; k++)
        atomic_store_explicit(&dir->c[k],
                              atomic_load_explicit(&old->c[k], memory_order_relaxed),
                              memory_order_relaxed);
    return dir;
}

/* Slot `pos` of `dir`: the atom, or NULL (not materialized, or a chunk this
 * directory has not seen).  Lock-free. */
static inline ray_t* dom_slot_get(dom_dir_t* dir, int64_t pos) {
    if (!dir || pos < 0 || (pos >> DOM_SLOT_LOG) >= dir->n) return NULL;
    dom_slots_t* c = atomic_load_explicit(&dir->c[pos >> DOM_SLOT_LOG], memory_order_acquire);
    return c ? atomic_load_explicit(&c->a[pos & (DOM_SLOTS - 1)], memory_order_acquire)
             : NULL;
}

/* The current directory's chunk holding slot `pos` (< atoms_cap), made in
 * the arena when absent.  Under g_dom_lock.  NULL on OOM. */
static dom_slots_t* dom_chunk_locked(ray_sym_domain_t* d, int64_t pos) {
    dom_dir_t* dir = atomic_load_explicit(&d->atoms, memory_order_relaxed);
    _Atomic(dom_slots_t*)* cp = &dir->c[pos >> DOM_SLOT_LOG];
    dom_slots_t* c = atomic_load_explicit(cp, memory_order_relaxed);
    if (c) return c;
    c = (dom_slots_t*)ray_arena_alloc_raw(d->arena, sizeof(dom_slots_t));
    if (!c) return NULL;
    for (int64_t i = 0; i < DOM_SLOTS; i++)
        atomic_store_explicit(&c->a[i], NULL, memory_order_relaxed);
    atomic_store_explicit(cp, c, memory_order_release);
    return c;
}

static bool dom_slot_set_locked(ray_sym_domain_t* d, int64_t pos, ray_t* a) {
    dom_slots_t* c = dom_chunk_locked(d, pos);
    if (!c) return false;
    atomic_store_explicit(&c->a[pos & (DOM_SLOTS - 1)], a, memory_order_release);
    return true;
}

/* Cover `need` slots: a grown directory REPLACES the current one (lock-free
 * readers may hold it, so it is retired).  Under g_dom_lock. */
static bool dom_grow_locked(ray_sym_domain_t* d, int64_t need) {
    if (need <= d->atoms_cap) return true;
    int64_t ncap = d->atoms_cap < DOM_SLOTS ? DOM_SLOTS : d->atoms_cap;
    while (ncap < need) ncap *= 2;
    dom_dir_t* old = atomic_load_explicit(&d->atoms, memory_order_relaxed);
    dom_dir_t* dir = dom_dir_new(ncap, old);
    if (!dir) return false;
    if (!dom_retire(d, old)) { ray_sys_free(dir); return false; }
    atomic_store_explicit(&d->atoms, dir, memory_order_release);
    d->atoms_cap = dir->n << DOM_SLOT_LOG;
    return true;
}

/* ---- records and blocks ------------------------------------------------------ */

static bool dom_ck_reserve(dom_ck_t* ck, int64_t want) {
    if (want <= ck->cap) return true;
    uint64_t* nv = (uint64_t*)ray_sys_alloc((size_t)want * sizeof(uint64_t));
    if (!nv) return false;
    if (ck->n) memcpy(nv, ck->v, (size_t)ck->n * sizeof(uint64_t));
    ray_sys_free(ck->v);
    ck->v = nv;
    ck->cap = want;
    return true;
}

static bool dom_ck_push(dom_ck_t* ck, uint64_t off) {
    if (ck->n == ck->cap && !dom_ck_reserve(ck, ck->cap < 64 ? 64 : ck->cap * 2))
        return false;
    ck->v[ck->n++] = off;
    return true;
}

static void dom_ck_free(dom_ck_t* ck) {
    ray_sys_free(ck->v);
    ck->v = NULL;
    ck->n = ck->cap = 0;
}

static inline int64_t dom_ck_count(int64_t entries) {
    return (entries + DOM_IX_STRIDE - 1) / DOM_IX_STRIDE;
}

static inline uint32_t dom_rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t dom_rd64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }

_Static_assert(sizeof(ray_fsst_table_t) == DOM_Z_TAB, "a symbol table is stored as laid out");

/* The byte offset of the first record of a symfile image (by its magic). */
static inline size_t dom_rec0_of(const uint8_t* map) {
    return dom_rd32(map) == DOMAIN_STRZ_MAGIC ? DOM_Z_REC0 : 12;
}

/* Buffer `*buf` of at least `need` bytes (sys memory, grown by doubling). */
static uint8_t* dom_buf_need(uint8_t** buf, size_t* cap, size_t need) {
    if (need <= *cap) return *buf;
    size_t c = *cap ? *cap : 256;
    while (c < need) c *= 2;
    uint8_t* nb = (uint8_t*)ray_sys_alloc(c);
    if (!nb) return NULL;
    ray_sys_free(*buf);
    *buf = nb;
    *cap = c;
    return nb;
}

/* The coded record of entry `pos` of a compressed image: past the records
 * before it in its block by their own headers. */
static inline const uint8_t* dom_z_rec(const uint8_t* map, const dom_ixb_t* ib, int64_t pos,
                                       uint32_t* clen) {
    int64_t k = pos / DOM_IX_STRIDE, j = pos % DOM_IX_STRIDE;
    const uint8_t* p = map + ib[k].off;
    for (int64_t i = 0; i < j; i++) p += 4 + (size_t)dom_rd32(p);
    *clen = dom_rd32(p);
    return p + 4;
}

/* Entry `pos`'s decoded length: from the index, the escape's from its record. */
static inline size_t dom_z_len(const ray_fsst_table_t* z, const dom_ixb_t* ib, int64_t pos,
                               const uint8_t* rec, uint32_t clen) {
    uint16_t e = ib[pos / DOM_IX_STRIDE].len[pos % DOM_IX_STRIDE];
    return e < DOM_LEN_LONG ? e : (size_t)ray_fsst_expanded_len(z, rec, clen);
}

/* The decode buffers of the calling thread, used in turn (domain.h). */
typedef struct {
    uint8_t* b[RAY_SYM_RAW_RING];
    size_t   cap[RAY_SYM_RAW_RING];
    unsigned at;
} dom_zring_t;
static _Thread_local dom_zring_t g_zring;

void ray_sym_domain_raw_decode(const ray_sym_domain_raw_t* r, int64_t pos, char* out) {
    uint32_t clen;
    const uint8_t* rec = dom_z_rec(r->map, r->ib, pos, &clen);
    ray_fsst_decode_fast((const ray_fsst_table_t*)r->z, rec, clen, (uint8_t*)out);
}

int64_t ray_sym_domain_raw_len_z(const ray_sym_domain_raw_t* r, int64_t pos) {
    uint32_t clen;
    const uint8_t* rec = dom_z_rec(r->map, r->ib, pos, &clen);
    return (int64_t)dom_z_len((const ray_fsst_table_t*)r->z, r->ib, pos, rec, clen);
}

const char* ray_sym_domain_raw_str_z(const ray_sym_domain_raw_t* r, int64_t pos, size_t* len) {
    const ray_fsst_table_t* z = (const ray_fsst_table_t*)r->z;
    uint32_t clen;
    const uint8_t* rec = dom_z_rec(r->map, r->ib, pos, &clen);
    size_t dl = dom_z_len(z, r->ib, pos, rec, clen);
    unsigned k = g_zring.at++ % RAY_SYM_RAW_RING;
    uint8_t* out = dom_buf_need(&g_zring.b[k], &g_zring.cap[k], dl + 8);
    if (!out) { *len = 0; return NULL; }
    ray_fsst_decode_fast(z, rec, clen, out);
    *len = dl;
    return (const char*)out;
}

/* A block table for `count` entries; with room for its own checkpoints
 * and lengths when `own` (else both are the index file's, set by the
 * caller).  NULL on OOM. */
static dom_blk_t* dom_blk_new(int64_t count, bool own, bool hashes) {
    int64_t n = dom_ck_count(count);
    size_t head = (sizeof(dom_blk_t) + 7) & ~(size_t)7;
    size_t ibb = own ? (size_t)n * sizeof(dom_ixb_t) : 0;
    size_t hb = hashes ? (size_t)n * sizeof(uint64_t) : 0;
    dom_blk_t* b = (dom_blk_t*)ray_sys_alloc(head + ibb + hb);
    if (!b) return NULL;
    uint8_t* p = (uint8_t*)b + head;
    b->n = n;
    b->count = count;
    b->end = 0;
    b->own_ib = own ? (dom_ixb_t*)p : NULL;
    b->ib = b->own_ib;
    if (own) memset(b->own_ib, 0, ibb);   /* unused lengths of the last block: 0 */
    b->own_bh = hashes ? (uint64_t*)(p + ibb) : NULL;
    b->bh = b->own_bh;
    b->bh_mapped = false;
    b->bh_ino = 0;
    b->bh_msz = 0;
    b->bh_sum = 0;
    b->bh_last = 0;
    return b;
}

/* b (a table over the index file's blocks, no hashes of its own) as a
 * table with room for its own hashes; b is freed.  NULL on OOM (b freed). */
static dom_blk_t* dom_blk_with_hashes(dom_blk_t* b) {
    dom_blk_t* h = dom_blk_new(b->count, false, true);
    if (h) { h->end = b->end; h->ib = b->ib; h->bh_mapped = false; }
    ray_sys_free(b);
    return h;
}

/* ---- content hashes (#1730) --------------------------------------------------
 *
 * Every block of the table has a 64-bit hash of its records' bytes (the
 * last block: of the records it holds).  An image grown in place is taken
 * for an append only when every block the old image held hashes the same
 * in the new one: comparing against the domain's own mapping would compare
 * a file rewritten in place with itself.  The hashes come from the walk of
 * the records, or from the sidecar `<symfile>.ixh` written next to the
 * index (dom_ixh_*), so an open that takes the index reads no records. */
static inline uint64_t dom_bh_of(const uint8_t* p, uint64_t len) {
    return ray_hash_bytes(p, (size_t)len) ^ (len * UINT64_C(0x9E3779B97F4A7C15));
}
uint64_t ray_sym_domain_block_hash(const uint8_t* p, uint64_t len) { return dom_bh_of(p, len); }

/* Hashes of blocks [k0, k1) of the image `map` whose blocks start at ck[k]
 * (n blocks, records ending at `end`), into out[k]. */
static void dom_bh_fill(const uint8_t* map, const uint64_t* ck, int64_t n, uint64_t end,
                        int64_t k0, int64_t k1, uint64_t* out) {
    for (int64_t k = k0; k < k1; k++) {
        uint64_t lo = ck[k], hi = k + 1 < n ? ck[k + 1] : end;
        out[k] = dom_bh_of(map + lo, hi - lo);
    }
}

static inline uint64_t dom_blk_lim(const dom_blk_t* b, int64_t k) {
    return k + 1 < b->n ? b->ib[k + 1].off : b->end;
}

/* Where a walk reads the records: the mapping, or the file read
 * with explicit, large reads into a buffer (dom_src_open).  A walk over
 * much of the file through the mapping faults it in a page cluster at a
 * time (some 128 KiB a request) and leaves the pages mapped — kept by the
 * reclaim as referenced, so a walk over a file larger than the memory
 * thrashes its own read-ahead; read() into a buffer takes it in 4 MiB
 * requests, each page read once. */
#define DOM_RD_CHUNK ((size_t)4 << 20)
typedef struct {
    const uint8_t* map;      /* the mapping (no reads), or NULL */
    int            fd;
    uint8_t*       buf;
    size_t         cap;
    uint64_t       lo, hi;   /* the file bytes buf holds */
    uint64_t       size;     /* the image's bytes */
} dom_src_t;

static inline dom_src_t dom_src_map(const uint8_t* map, uint64_t size) {
    dom_src_t s;
    memset(&s, 0, sizeof(s));
    s.map = map;
    s.fd = -1;
    s.size = size;
    return s;
}

/* Explicit reads of the file `path` — only if it is still the file of
 * identity `id` that is mapped (size `size`).  False where it cannot be:
 * the caller reads through the mapping. */
static bool dom_src_open(dom_src_t* s, const char* path, const ray_file_id_t* id, uint64_t size) {
    memset(s, 0, sizeof(*s));
    s->fd = -1;
    s->size = size;
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    if (!path || !id || !id->valid) return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || (uint64_t)st.st_ino != id->ino || (uint64_t)st.st_size != size) {
        close(fd);
        return false;
    }
#if defined(POSIX_FADV_SEQUENTIAL)
    (void)posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
#endif
    s->fd = fd;
    return true;
#else
    (void)path; (void)id;
    return false;
#endif
}

static void dom_src_close(dom_src_t* s) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    if (s->fd >= 0) close(s->fd);
#endif
    ray_sys_free(s->buf);
    s->buf = NULL;
    s->fd = -1;
}

/* Bytes [off, off + len) of the image: in the mapping, or read into the
 * buffer (from `off`, at least a chunk).  NULL past the image or on a read
 * error. */
static const uint8_t* dom_src_get(dom_src_t* s, uint64_t off, uint64_t len) {
    if (off > s->size || len > s->size - off) return NULL;
    if (s->map) return s->map + off;
    if (off >= s->lo && off + len <= s->hi) return s->buf + (off - s->lo);
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    uint64_t n = len > DOM_RD_CHUNK ? len : DOM_RD_CHUNK;
    if (n > s->size - off) n = s->size - off;
    if (n > s->cap) {
        uint8_t* nb = (uint8_t*)ray_sys_alloc((size_t)n);
        if (!nb) return NULL;
        ray_sys_free(s->buf);
        s->buf = nb;
        s->cap = (size_t)n;
    }
    uint64_t got = 0;
    while (got < n) {
        ssize_t r = pread(s->fd, s->buf + got, (size_t)(n - got), (off_t)(off + got));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { s->lo = s->hi = 0; return NULL; }
        got += (uint64_t)r;
    }
#if defined(POSIX_FADV_WILLNEED)
    /* the next chunk is read while this one is checked; the one just
     * read is not needed again (pages the mapping holds stay) */
    if (off + n < s->size)
        (void)posix_fadvise(s->fd, (off_t)(off + n), (off_t)DOM_RD_CHUNK, POSIX_FADV_WILLNEED);
    if (s->hi > s->lo)
        (void)posix_fadvise(s->fd, (off_t)s->lo, (off_t)(s->hi - s->lo), POSIX_FADV_DONTNEED);
#endif
    s->lo = off;
    s->hi = off + n;
    return s->buf;
#else
    return NULL;
#endif
}

/* Walk entries [from, b->count) of the image, the first at byte *off: the
 * checkpoint of every block that starts on the way and, into the table's own
 * lengths, the length of every entry (of a compressed image `z`, decoded
 * from its record).  False when a read of the file fails. */
static bool dom_blk_walk_src(dom_src_t* src, dom_blk_t* b, int64_t from, size_t* off,
                             const ray_fsst_table_t* z) {
    uint64_t o = *off;
    /* hashes (a table that holds them, walked whole): each block's when the
     * next one starts, the last one's at the end, its bytes just read */
    bool hash = b->own_bh && from == 0;
    for (int64_t i = from; i < b->count; i++) {
        int64_t k = i / DOM_IX_STRIDE, j = i % DOM_IX_STRIDE;
        if (!j && hash && k > 0) {
            uint64_t lo = b->own_ib[k - 1].off;
            const uint8_t* p = dom_src_get(src, lo, o - lo);
            if (!p) return false;
            b->own_bh[k - 1] = dom_bh_of(p, o - lo);
        }
        if (!j) b->own_ib[k].off = o;
        const uint8_t* h = dom_src_get(src, o, 4);
        if (!h) return false;
        uint32_t l = dom_rd32(h), sl = l;
        if (z) {
            const uint8_t* rec = dom_src_get(src, o + 4, l);
            if (!rec) return false;
            sl = (uint32_t)ray_fsst_expanded_len(z, rec, l);
        }
        o += 4 + (uint64_t)l;
        b->own_ib[k].len[j] = sl < DOM_LEN_LONG ? (uint16_t)sl : (uint16_t)DOM_LEN_LONG;
    }
    if (hash && b->n > 0) {
        uint64_t lo = b->own_ib[b->n - 1].off;
        const uint8_t* p = dom_src_get(src, lo, o - lo);
        if (!p) return false;
        b->own_bh[b->n - 1] = dom_bh_of(p, o - lo);
    }
    *off = (size_t)o;
    return true;
}

/* The hashes of a table over the index file's blocks, from the records
 * (one pass over the file, explicit reads where it can). */
static bool dom_blk_hash_src(dom_src_t* src, dom_blk_t* b) {
    for (int64_t k = 0; k < b->n; k++) {
        uint64_t lo = b->ib[k].off, hi = dom_blk_lim(b, k);
        const uint8_t* p = hi >= lo ? dom_src_get(src, lo, hi - lo) : NULL;
        if (!p) return false;
        b->own_bh[k] = dom_bh_of(p, hi - lo);
    }
    return true;
}

/* Entry `pos`: from its block's checkpoint past the records before it, by
 * their lengths (a 65535 one by its header). */
static inline const uint8_t* dom_blk_entry(const uint8_t* map, const dom_blk_t* b,
                                           int64_t pos, uint32_t* len) {
    int64_t k = pos / DOM_IX_STRIDE, j = pos % DOM_IX_STRIDE;
    const uint8_t* p = map + b->ib[k].off;
    for (int64_t i = 0; i < j; i++) {
        uint16_t l = b->ib[k].len[i];
        p += 4 + (l < DOM_LEN_LONG ? (size_t)l : (size_t)dom_rd32(p));
    }
    *len = dom_rd32(p);
    return p + 4;
}

static void dom_blk_save(const char* path, const uint8_t* map, size_t map_size,
                         const dom_blk_t* b, const ray_file_id_t* id);
static size_t dom_ix_min(void);

/* The string of a compressed record [rec, rec + clen) of length `dl`,
 * decoded into the domain's buffer.  Under g_dom_lock. */
static const uint8_t* dom_z_decode_locked(ray_sym_domain_t* d, const uint8_t* rec, uint32_t clen,
                                          size_t dl) {
    uint8_t* out = dom_buf_need(&d->zbuf, &d->zcap, dl + 8);
    if (!out) return NULL;
    ray_fsst_decode_fast(d->z, rec, clen, out);
    return out;
}

/* Entry `pos` of the mapped prefix (of a compressed file decoded, valid
 * until the next such read).  Under g_dom_lock.  NULL when out of range. */
static const uint8_t* dom_entry_locked(ray_sym_domain_t* d, int64_t pos, uint32_t* len) {
    if (pos < 0 || pos >= d->base_count || !d->blk) return NULL;
    if (d->z) {
        uint32_t clen;
        const uint8_t* rec = dom_z_rec((const uint8_t*)d->map, d->blk->ib, pos, &clen);
        size_t dl = dom_z_len(d->z, d->blk->ib, pos, rec, clen);
        *len = (uint32_t)dl;
        return dom_z_decode_locked(d, rec, clen, dl);
    }
    return dom_blk_entry((const uint8_t*)d->map, d->blk, pos, len);
}

/* Bytes of entry `pos` in order, for a pass over the whole vocabulary
 * (pos = 0, 1, ..., *off starting at d->rec0): the mapped records read in
 * turn (a compressed one decoded, valid until the next call), then the
 * appended atoms.  Under g_dom_lock. */
static bool dom_next_locked(ray_sym_domain_t* d, int64_t pos, size_t* off,
                            const char** p, size_t* len) {
    if (pos < d->base_count) {
        size_t o = *off;
        uint32_t l = dom_rd32((const uint8_t*)d->map + o);
        const uint8_t* rec = (const uint8_t*)d->map + o + 4;
        *off = o + 4 + l;
        if (d->z) {
            size_t dl = dom_z_len(d->z, d->blk->ib, pos, rec, l);
            const uint8_t* out = dom_z_decode_locked(d, rec, l, dl);
            if (!out) return false;
            *p = (const char*)out;
            *len = dl;
            return true;
        }
        *p = (const char*)rec;
        *len = l;
        return true;
    }
    ray_t* a = dom_slot_get(atomic_load_explicit(&d->atoms, memory_order_relaxed), pos);
    if (!a) return false;
    *p = ray_str_ptr(a);
    *len = ray_str_len(a);
    return true;
}

/* Bytes of entry `pos`: its atom when there is one, else its record in the
 * mapping — nothing materialized.  Under g_dom_lock.  NULL if unresolvable. */
static const char* dom_bytes_locked(ray_sym_domain_t* d, int64_t pos, size_t* len) {
    ray_t* a = dom_slot_get(atomic_load_explicit(&d->atoms, memory_order_relaxed), pos);
    if (a) { *len = ray_str_len(a); return ray_str_ptr(a); }
    uint32_t l = 0;
    const uint8_t* p = dom_entry_locked(d, pos, &l);
    *len = l;
    return (const char*)p;
}

/* Free a FILE domain after the last reference dropped.  Caller has
 * already unlinked it from the cache. */
static void dom_preload_release(ray_sym_domain_t* d);

static _Atomic(int64_t) g_dom_replaced_live;   /* test hook: detached replaced domains alive */
int64_t ray_sym_domain_test_replaced_live(void) { return atomic_load(&g_dom_replaced_live); }

static void dom_destroy(ray_sym_domain_t* d) {
    if (d->replaced) atomic_fetch_sub(&g_dom_replaced_live, 1);
    dom_preload_release(d);
    if (d->imp) ray_symimp_free(d->imp);
    ray_sys_free(d->z);
    ray_sys_free(d->zix);
    ray_sys_free(d->zbuf);
    /* Atoms and slot chunks are arena memory — never individually freed.
     * The arena bulk-frees them; only the directory is freed here. */
    ray_sys_free(atomic_load_explicit(&d->atoms, memory_order_relaxed));
    if (d->arena) ray_arena_destroy(d->arena);
    ray_sys_free(d->blk);
    dom_ck_free(&d->wck);
    ray_sys_free(atomic_load_explicit(&d->runtime_lut, memory_order_relaxed));
    ray_sys_free(d->find_memo);
    for (dom_retired_t* r = d->retired; r;) {
        dom_retired_t* nxt = r->next;
        ray_sys_free(r->ptr);
        ray_sys_free(r);
        r = nxt;
    }
    ray_sys_free(d->buckets);
    ray_sys_free(atomic_load_explicit(&d->raw_snap, memory_order_relaxed));
    for (dom_retired_map_t* rm = d->retired_maps; rm;) {
        dom_retired_map_t* nxt = rm->next;
        ray_vm_unmap_file(rm->map, rm->size);
        ray_sys_free(rm);
        rm = nxt;
    }
    if (d->map) ray_vm_unmap_file(d->map, d->map_size);
    ray_sys_free(d->path);
    ray_sys_free(d);
}

/* ---- the index file ------------------------------------------------------- */

/* Symfiles smaller than this get no index file: walking them at open costs
 * less than reading one.  RAY_SYM_INDEX_MIN overrides it (bytes). */
static size_t dom_ix_min(void) {
    const char* e = getenv("RAY_SYM_INDEX_MIN");
    if (e && *e) return (size_t)strtoull(e, NULL, 10);
    return (size_t)1 << 20;
}

static bool dom_ix_name(char* out, size_t cap, const char* sym, const char* suffix) {
    int n = snprintf(out, cap, "%s.ix%s", sym, suffix);
    return n > 0 && (size_t)n < cap;
}

static bool dom_fseek_ix(FILE* f, int64_t off) {
#ifdef RAY_OS_WINDOWS
    return _fseeki64(f, off, SEEK_SET) == 0;
#else
    return fseeko(f, (off_t)off, SEEK_SET) == 0;
#endif
}

/* Remove the temporary index and sidecar files (`<sym>.ix.<pid>.tmp`,
 * `<sym>.ixh.<pid>.tmp`) a process that no longer runs left behind. */
static void dom_ix_sweep_tmp_one(const char* path, const char* kind);
static void dom_ix_sweep_tmp(const char* path) {
    dom_ix_sweep_tmp_one(path, "ix");
    dom_ix_sweep_tmp_one(path, "ixh");
}
static void dom_ix_sweep_tmp_one(const char* path, const char* kind) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    char dir[PATH_MAX], pre[PATH_MAX];
    const char* slash = strrchr(path, '/');
    const char* base = slash ? slash + 1 : path;
    size_t dl = slash ? (size_t)(slash - path) : 0;
    if (dl >= sizeof(dir)) return;
    if (slash) { memcpy(dir, path, dl); dir[dl] = 0; } else { dir[0] = '.'; dir[1] = 0; }
    int prl = snprintf(pre, sizeof(pre), "%s.%s.", base, kind);
    if (prl <= 0 || (size_t)prl >= sizeof(pre)) return;
    DIR* dh = opendir(dir);
    if (!dh) return;
    struct dirent* e;
    while ((e = readdir(dh))) {
        size_t el = strlen(e->d_name);
        if (el <= (size_t)prl + 4 || strncmp(e->d_name, pre, (size_t)prl) != 0 ||
            strcmp(e->d_name + el - 4, ".tmp") != 0) continue;
        char* stop = NULL;
        long long pid = strtoll(e->d_name + prl, &stop, 10);
        if (pid <= 0 || stop != e->d_name + el - 4) continue;
        if ((unsigned long long)pid == dom_pid()) continue;
        if (kill((pid_t)pid, 0) == 0 || errno != ESRCH) continue;
        char full[PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir, e->d_name) < (int)sizeof(full))
            (void)unlink(full);
    }
    closedir(dh);
#else
    (void)path; (void)kind;
#endif
}

/* The identity an index records for the file it was written for: the inode
 * and one value of the modification and status-change times (the latter
 * cannot be set back by a writer: an in-place rewrite always moves it). */
static inline uint64_t dom_id_stamp(const ray_file_id_t* id) {
    return (uint64_t)id->mtime_ns ^ ((uint64_t)id->ctime_ns * UINT64_C(0x9E3779B97F4A7C15));
}

/* The index file's header, parsed. */
typedef struct {
    int64_t  count;       /* entries covered */
    uint64_t end;         /* byte offset past their records */
    uint64_t ino, stamp;  /* the file it was written for (both 0: none claimed) */
    uint64_t last_ckpt;   /* checkpoint of the last block */
    uint64_t cap;         /* block slots */
} dom_ixh_t;



static void dom_ixh_put(uint8_t* h, const dom_ixh_t* x) {
    memset(h, 0, DOM_IX_HDR);
    uint32_t w = DOM_IX_MAGIC;   memcpy(h, &w, 4);
    w = DOM_IX_VERSION;          memcpy(h + 4, &w, 4);
    w = (uint32_t)DOM_IX_STRIDE; memcpy(h + 8, &w, 4);
    memcpy(h + 16, &x->count, 8);
    memcpy(h + 24, &x->end, 8);
    memcpy(h + 32, &x->ino, 8);
    memcpy(h + 40, &x->stamp, 8);
    memcpy(h + 48, &x->last_ckpt, 8);
    memcpy(h + 72, &x->cap, 8);
}

static bool dom_ixh_get(const uint8_t* h, dom_ixh_t* x) {
    if (dom_rd32(h) != DOM_IX_MAGIC || dom_rd32(h + 4) != DOM_IX_VERSION ||
        dom_rd32(h + 8) != (uint32_t)DOM_IX_STRIDE)
        return false;
    memcpy(&x->count, h + 16, 8);
    x->end = dom_rd64(h + 24);
    x->ino = dom_rd64(h + 32);
    x->stamp = dom_rd64(h + 40);
    x->last_ckpt = dom_rd64(h + 48);
    x->cap = dom_rd64(h + 72);
    return x->count > 0 && x->end > 12 && x->cap >= (uint64_t)dom_ck_count(x->count) &&
           x->cap <= (uint64_t)dom_ck_count(x->count) * 2 + 4096;
}

/* Keep a mapping until the domain dies (the index a table points into). */
static void dom_keep_map(ray_sym_domain_t* d, void* m, size_t sz) {
    dom_retired_map_t* rm = (dom_retired_map_t*)ray_sys_alloc(sizeof(*rm));
    if (!rm) return;   /* stays mapped for the process lifetime */
    rm->map = m;
    rm->size = sz;
    rm->next = d->retired_maps;
    d->retired_maps = rm;
}

/* The index of symfile `path` for its mapped image (`size` bytes, `count`
 * entries per its header, identity `id`): a block table pointing at its
 * checkpoints and its lengths in the index file, mapped (*ixmap /
 * *ixsize: for the caller to keep while the table lives).  Taken only when
 * written for this very file — its identity, size and count are the
 * image's — in this format, with its block sections all there.  Reads the
 * header only; the checkpoints and the lengths are paged in as entries are
 * read.  NULL otherwise (or on OOM). */
static dom_blk_t* dom_ix_load(const char* path, const uint8_t* map, size_t size, int64_t count,
                              const ray_file_id_t* id, void** ixmap, size_t* ixsize,
                              dom_ixh_t* hx) {
    char ip[PATH_MAX];
    if (count <= 0 || !path || !id || !id->valid || id->size != size ||
        !dom_ix_name(ip, sizeof(ip), path, ""))
        return NULL;
    FILE* f = fopen(ip, "rb");
    if (!f) return NULL;
    uint8_t h[DOM_IX_HDR];
    dom_ixh_t x;
    bool ok = fread(h, 1, DOM_IX_HDR, f) == DOM_IX_HDR && dom_ixh_get(h, &x) &&
              x.count == count && x.end == size && (x.ino | x.stamp) != 0 &&
              x.ino == id->ino && x.stamp == dom_id_stamp(id);
    fclose(f);
    (void)map;
    dom_blk_t* b = ok ? dom_blk_new(count, false, false) : NULL;
    void* m = NULL;
    size_t msz = 0;
    ray_file_id_t iid;
    if (b) {
        m = ray_vm_map_file_id(ip, &msz, &iid);
        /* the file mapped is the one read: the same header, every length */
        ok = m && msz >= DOM_IX_HDR + x.cap * sizeof(dom_ixb_t) &&
             memcmp(m, h, DOM_IX_HDR) == 0;
    }
    if (!b || !ok) {
        if (m) ray_vm_unmap_file(m, msz);
        ray_sys_free(b);
        return NULL;
    }
    b->end = size;
    b->ib = (const dom_ixb_t*)((const uint8_t*)m + DOM_IX_HDR);
    *ixmap = m;
    *ixsize = msz;
    *hx = x;
    return b;
}

/* ---- the hash sidecar `<symfile>.ixh` (#1730) ---------------------------------
 *
 * The content hashes of the index's blocks, in a file of their own so that
 * the index stays in the format every binary reads (a binary that does not
 * know the sidecar neither reads nor rewrites it, and keeps using the
 * index).  Taken only for the very image it was written for, as the index
 * is (inode, stamp, entry count, size), with room for its hashes;
 * anything else is never trusted, never an error: the open hashes the
 * records and writes it anew.  A cache, never synced.
 *
 * Written whole to a temporary file renamed over it; an append then
 * writes into it, at the cost of what was appended (dom_ixh_append): the
 * slots from the block the old entries ended in, then the header.  So a
 * reader that keeps it mapped sees later appends, and holds to what cannot
 * change under an append: the slots of the blocks before its image's last
 * one.  The last block's hash, which an append replaces, is in the header,
 * with the sum of all the hashes: an open sums the slots against it and
 * keeps both; a remount sums them again (dom_blk_bh_usable), so a mismatch
 * there is a write over the file since the open.  The slot of the last
 * block is never read.
 *
 * A process that dies between the slots and the header leaves the header
 * of the image before: stale for the file, which has its new count by then,
 * so the next open hashes the records anew.
 *
 *   0  u32 "STRH"   4 u32 version   8 u32 stride (28)   12 u32 0
 *  16  i64 count    24 u64 end (the image's size)   32 u64 inode   40 u64 stamp
 *  48  u64 cap: hash slots
 *  56  u64 sum: over the blocks k < n - 1 of dom_ixh_term(k, slot k), and
 *      dom_ixh_term(n - 1, last)
 *  64  u64 last: the hash of block n - 1
 *  72  cap u64 slots: the hashes of blocks [0, n - 1), n = ceil(count / 28);
 *      the rest unspecified */
#define DOM_IXH_MAGIC   0x48525453U   /* "STRH" */
#define DOM_IXH_VERSION 2u
#define DOM_IXH_HDR     72

typedef struct { int64_t count; uint64_t end, ino, stamp, cap, sum, last; } dom_ixhh_t;

static inline uint64_t dom_ixh_term(int64_t k, uint64_t h) {
    uint64_t x = h ^ ((uint64_t)k * UINT64_C(0xD6E8FEB86659FD93));
    x ^= x >> 32; x *= UINT64_C(0xD6E8FEB86659FD93); x ^= x >> 29;
    return x;
}

/* The sum a header holds for n blocks: slots bh[0, n - 1) and `last`. */
static uint64_t dom_ixh_sum(const uint64_t* bh, int64_t n, uint64_t last) {
    uint64_t sum = dom_ixh_term(n - 1, last);
    for (int64_t k = 0; k < n - 1; k++) sum += dom_ixh_term(k, bh[k]);
    return sum;
}

static void dom_ixhh_put(uint8_t* h, const dom_ixhh_t* x) {
    memset(h, 0, DOM_IXH_HDR);
    uint32_t w = DOM_IXH_MAGIC;  memcpy(h, &w, 4);
    w = DOM_IXH_VERSION;         memcpy(h + 4, &w, 4);
    w = (uint32_t)DOM_IX_STRIDE; memcpy(h + 8, &w, 4);
    memcpy(h + 16, &x->count, 8); memcpy(h + 24, &x->end, 8);
    memcpy(h + 32, &x->ino, 8);   memcpy(h + 40, &x->stamp, 8);
    memcpy(h + 48, &x->cap, 8);   memcpy(h + 56, &x->sum, 8);
    memcpy(h + 64, &x->last, 8);
}

static bool dom_ixhh_get(const uint8_t* h, dom_ixhh_t* x) {
    if (dom_rd32(h) != DOM_IXH_MAGIC || dom_rd32(h + 4) != DOM_IXH_VERSION ||
        dom_rd32(h + 8) != (uint32_t)DOM_IX_STRIDE)
        return false;
    memcpy(&x->count, h + 16, 8);
    x->end = dom_rd64(h + 24); x->ino = dom_rd64(h + 32); x->stamp = dom_rd64(h + 40);
    x->cap = dom_rd64(h + 48); x->sum = dom_rd64(h + 56); x->last = dom_rd64(h + 64);
    return x->count > 0 && x->cap >= (uint64_t)dom_ck_count(x->count) &&
           x->cap <= (uint64_t)dom_ck_count(x->count) * 2 + 4096;
}

static _Atomic(int64_t) g_ixh_hashed;   /* test hook: images hashed whole for want of a sidecar */
int64_t ray_sym_domain_test_ixh_hashed(void) { return atomic_load(&g_ixh_hashed); }
static _Atomic(int64_t) g_ixh_written;  /* test hook: bytes written to sidecars */
int64_t ray_sym_domain_test_ixh_written(void) { return atomic_load(&g_ixh_written); }

/* The hashes the sidecar of `path` holds for the image of `count` entries
 * and identity `id` (whose size is the records' end): the mapped sidecar's
 * slots (*m / *msz, for the caller to keep while the hashes are used) and
 * its header (*x: the last block's hash and the sum), or NULL.  The slots
 * are held to the header's sum here: a sidecar that does not sum when it
 * is opened is not this image's, and the records are hashed anew. */
static const uint64_t* dom_ixh_load(const char* path, int64_t count, const ray_file_id_t* id,
                                    void** m, size_t* msz,
                                    ray_file_id_t* hid_out, dom_ixhh_t* x) {
    char hp[PATH_MAX];
    *m = NULL; *msz = 0;
    if (count <= 0 || !path || !id || !id->valid || !dom_ix_name(hp, sizeof(hp), path, "h"))
        return NULL;
    size_t sz = 0;
    ray_file_id_t hid;
    uint8_t* map = (uint8_t*)ray_vm_map_file_id(hp, &sz, &hid);
    if (!map) return NULL;
    int64_t n = dom_ck_count(count);
    bool ok = sz >= DOM_IXH_HDR && dom_ixhh_get(map, x) && x->count == count &&
              x->end == id->size && (x->ino | x->stamp) != 0 && x->ino == id->ino &&
              x->stamp == dom_id_stamp(id) && x->cap >= (uint64_t)n &&
              (sz - DOM_IXH_HDR) / sizeof(uint64_t) >= x->cap;
    const uint64_t* bh = (const uint64_t*)(map + DOM_IXH_HDR);
    if (ok) ok = dom_ixh_sum(bh, n, x->last) == x->sum;
    if (!ok) { ray_vm_unmap_file(map, sz); return NULL; }
    if (hid_out) *hid_out = hid;
    *m = map; *msz = sz;
    return bh;
}

/* b's hashes are the mapped sidecar's, read by its header `x`. */
static void dom_blk_bh_mapped(dom_blk_t* b, const uint64_t* bh, const ray_file_id_t* hid,
                              size_t msz, const dom_ixhh_t* x) {
    b->bh = bh;
    b->bh_mapped = true;
    b->bh_ino = hid->ino;
    b->bh_msz = msz;
    b->bh_sum = x->sum;
    b->bh_last = x->last;
}

/* Does the sidecar's last-block hash `x->last` hash the last block of the
 * image `map` (`size` bytes) as `b` reads it?  Its header's identity
 * (inode, times, size, count) is the same for another image written at
 * the same inode within one tick of the file times (a file replaced, its
 * inode taken again for the next one at the same size), whose hashes the
 * sidecar then holds: refused, the records are hashed anew.  One block,
 * at most DOM_IX_STRIDE records, is read. */
static bool dom_ixh_last_matches(const dom_blk_t* b, const uint8_t* map, size_t size,
                                 const dom_ixhh_t* x) {
    if (!b || b->n <= 0 || !b->ib) return false;
    uint64_t lo = b->ib[b->n - 1].off, hi = dom_blk_lim(b, b->n - 1);
    return lo <= hi && hi <= size && dom_bh_of(map + lo, hi - lo) == x->last;
}

/* Before a remount compares against the hashes of the image a domain
 * read: false when the sidecar the domain mapped was written over in place
 * since it was opened, which no writer does: the remount is refused.  An
 * append leaves the slots of the blocks before the image's last one as
 * they were, so they and the last block's hash still sum to what the
 * header said at open.  When they do not, the file was written over (a
 * copy in place over the root; a damaged disk is no case of its own).  A
 * file cut or grown under the mapping is that too, told by its size before
 * a slot past its end could be read.  Hashes of the domain's own (a walk,
 * or computed for want of a sidecar) are always usable. */
static bool dom_blk_bh_usable(const char* path, const dom_blk_t* b) {
    if (!b->bh_mapped) return true;
    char hp[PATH_MAX];
    struct stat st;
    if (dom_ix_name(hp, sizeof(hp), path, "h") && stat(hp, &st) == 0 &&
        (uint64_t)st.st_ino == b->bh_ino && (size_t)st.st_size != b->bh_msz)
        return false;
    return dom_ixh_sum(b->bh, b->n, b->bh_last) == b->bh_sum;
}

static bool dom_write_zeros(FILE* f, uint64_t bytes);

/* Write the sidecar whole: hashes bh[0..n) of the image of `count`
 * entries of identity `id` (stamped: no sidecar for an image an index
 * would not claim either), to a temporary file renamed over it.  Best
 * effort. */
static void dom_ixh_save(const char* path, const uint64_t* bh, int64_t n, int64_t count,
                         const ray_file_id_t* id) {
    if (!path || !bh || count <= 0 || n != dom_ck_count(count) || !id || !id->valid) return;
    char hp[PATH_MAX], tp[PATH_MAX], sfx[40];
    snprintf(sfx, sizeof(sfx), "h.%llu.tmp", dom_pid());
    if (!dom_ix_name(hp, sizeof(hp), path, "h") || !dom_ix_name(tp, sizeof(tp), path, sfx)) return;
    dom_ixhh_t x = { .count = count, .end = id->size, .ino = id->ino, .stamp = dom_id_stamp(id),
                     .cap = (uint64_t)n + (uint64_t)n / 4 + 64,
                     .sum = dom_ixh_sum(bh, n, bh[n - 1]), .last = bh[n - 1] };
    uint8_t h[DOM_IXH_HDR];
    dom_ixhh_put(h, &x);
    FILE* f = fopen(tp, "wb");
    bool ok = f && fwrite(h, 1, DOM_IXH_HDR, f) == DOM_IXH_HDR &&
              fwrite(bh, sizeof(uint64_t), (size_t)n, f) == (size_t)n &&
              dom_write_zeros(f, (x.cap - (uint64_t)n) * sizeof(uint64_t));
    if (f && fclose(f) != 0) ok = false;
    if (ok) ok = ray_file_rename(tp, hp) == RAY_OK;
    if (!ok && f) remove(tp);
    if (ok) atomic_fetch_add(&g_ixh_written, (int64_t)(DOM_IXH_HDR + x.cap * sizeof(uint64_t)));
}

/* The sidecar of the image `map` (blocks starting at ck[0..n), records
 * ending at `end`, `count` entries, identity `id`): hashed whole and
 * written whole. */
static void dom_ixh_write_image(const char* path, const uint8_t* map, const uint64_t* ck, int64_t n,
                                int64_t count, uint64_t end, const ray_file_id_t* id) {
    if (!id || !id->valid || id->size != end) return;
    uint64_t* bh = (uint64_t*)ray_sys_alloc((size_t)n * sizeof(uint64_t));
    if (!bh) return;
    dom_bh_fill(map, ck, n, end, 0, n, bh);
    dom_ixh_save(path, bh, n, count, id);
    ray_sys_free(bh);
}

/* A writer's append to the sidecar on disk, in place, when it is the one
 * for the image this process last read or wrote (`ix_count` entries ending
 * at `ix_end`, of this file) and has slots for the new blocks: the hashes
 * of the block the old entries ended in and of the new blocks are taken
 * from the records just written and go into their slots, then the header
 * with the new image's identity, the last block's hash and the sum, which
 * follows from the old header's: none of the old slots is read.  False
 * when the sidecar is not that one or a write failed (the caller writes it
 * whole). */
static bool dom_ixh_append(const char* path, const uint8_t* map, const uint64_t* ck, int64_t n,
                           int64_t count, uint64_t end, int64_t ix_count, uint64_t ix_end,
                           const ray_file_id_t* id) {
    char hp[PATH_MAX];
    if (ix_count <= 0 || !dom_ix_name(hp, sizeof(hp), path, "h")) return false;
    FILE* f = fopen(hp, "r+b");
    if (!f) return false;
    uint8_t h[DOM_IXH_HDR];
    dom_ixhh_t x;
    struct stat st;
    bool ok = fread(h, 1, DOM_IXH_HDR, f) == DOM_IXH_HDR && dom_ixhh_get(h, &x) &&
              x.count == ix_count && x.end == ix_end && x.ino == id->ino && x.count <= count &&
              (uint64_t)n <= x.cap && fstat(fileno(f), &st) == 0 &&
              (uint64_t)st.st_size >= DOM_IXH_HDR + x.cap * sizeof(uint64_t);   /* a file cut short is written whole */
    int64_t k0 = ok ? dom_ck_count(x.count) - 1 : 0, m = n - k0;
    uint64_t* nh = ok ? (uint64_t*)ray_sys_alloc((size_t)m * sizeof(uint64_t)) : NULL;
    if (!nh) ok = false;
    if (ok) {
        uint64_t sum = x.sum - dom_ixh_term(k0, x.last);
        for (int64_t k = k0; k < n; k++) {
            uint64_t lo = ck[k], hi = k + 1 < n ? ck[k + 1] : end;
            nh[k - k0] = dom_bh_of(map + lo, hi - lo);
            sum += dom_ixh_term(k, nh[k - k0]);
        }
        x.count = count;
        x.end = end;
        x.stamp = dom_id_stamp(id);
        x.sum = sum;
        x.last = nh[m - 1];
        dom_ixhh_put(h, &x);
        ok = dom_fseek_ix(f, DOM_IXH_HDR + k0 * (int64_t)sizeof(uint64_t)) &&
             fwrite(nh, sizeof(uint64_t), (size_t)m, f) == (size_t)m && fflush(f) == 0 &&
             dom_fseek_ix(f, 0) && fwrite(h, 1, DOM_IXH_HDR, f) == DOM_IXH_HDR;
    }
    ray_sys_free(nh);
    if (fclose(f) != 0) ok = false;
    if (ok) atomic_fetch_add(&g_ixh_written, (int64_t)(DOM_IXH_HDR + (uint64_t)m * sizeof(uint64_t)));
    return ok;
}

/* A writer's refresh of the sidecar after it appended: into the one on
 * disk (dom_ixh_append), else every block is hashed and the sidecar
 * written whole.  Under the symfile's `.lk` flock.  Best effort. */
static void dom_ixh_refresh(const char* path, const uint8_t* map, const uint64_t* ck, int64_t n,
                            int64_t count, uint64_t end, int64_t ix_count, uint64_t ix_end,
                            const ray_file_id_t* id) {
    if (!id || !id->valid || id->size != end) return;
    if (dom_ixh_append(path, map, ck, n, count, end, ix_count, ix_end, id)) return;
    /* out of slots: written whole with room again, the old blocks' hashes
     * copied from it when they sum (one read of the sidecar, not of the
     * records) */
    char hp[PATH_MAX];
    uint64_t* bh = (uint64_t*)ray_sys_alloc((size_t)n * sizeof(uint64_t));
    if (!bh) return;
    int64_t k0 = 0;
    void* hm = NULL;
    size_t hs = 0;
    ray_file_id_t hid;
    if (ix_count > 0 && dom_ix_name(hp, sizeof(hp), path, "h"))
        hm = ray_vm_map_file_id(hp, &hs, &hid);
    dom_ixhh_t x;
    if (hm && hs >= DOM_IXH_HDR && dom_ixhh_get((const uint8_t*)hm, &x) && x.count == ix_count &&
        x.end == ix_end && x.ino == id->ino && x.count <= count &&
        (hs - DOM_IXH_HDR) / sizeof(uint64_t) >= x.cap) {
        const uint64_t* old = (const uint64_t*)((const uint8_t*)hm + DOM_IXH_HDR);
        int64_t n0 = dom_ck_count(x.count);
        if (dom_ixh_sum(old, n0, x.last) == x.sum) {
            k0 = n0 - 1;
            memcpy(bh, old, (size_t)k0 * sizeof(uint64_t));
        }
    }
    if (hm) ray_vm_unmap_file(hm, hs);
    dom_bh_fill(map, ck, n, end, k0, n, bh);
    dom_ixh_save(path, bh, n, count, id);
    ray_sys_free(bh);
}

/* Write `bytes` zero bytes to f. */
static bool dom_write_zeros(FILE* f, uint64_t bytes) {
    static const uint8_t z[4096];
    while (bytes) {
        size_t c = bytes < sizeof(z) ? (size_t)bytes : sizeof(z);
        if (fwrite(z, 1, c, f) != c) return false;
        bytes -= c;
    }
    return true;
}

/* Where a writer takes the entries' lengths from: those of entries below
 * `na` from the blocks `pb` (a table's own or mapped ones), the others from
 * lb[i - na]. */
typedef struct {
    const dom_ixb_t* pb;
    int64_t          na;
    const uint16_t*  lb;
} dom_lsrc_t;

static inline uint16_t dom_ls_get(const dom_lsrc_t* s, int64_t i) {
    return i < s->na ? s->pb[i / DOM_IX_STRIDE].len[i % DOM_IX_STRIDE] : s->lb[i - s->na];
}

/* Blocks [k0, k1) of an index of `count` entries — checkpoints ck[k], lengths
 * from ls (0 past the last entry) — written to f. */
static bool dom_write_blocks(FILE* f, const uint64_t* ck, const dom_lsrc_t* ls, int64_t count,
                             int64_t k0, int64_t k1) {
    enum { CHUNK = 64 };
    dom_ixb_t buf[CHUNK];
    for (int64_t k = k0; k < k1;) {
        int64_t c = k1 - k < CHUNK ? k1 - k : CHUNK;
        memset(buf, 0, sizeof(dom_ixb_t) * (size_t)c);
        for (int64_t q = 0; q < c; q++) {
            buf[q].off = ck[k + q];
            int64_t i0 = (k + q) * DOM_IX_STRIDE;
            for (int64_t j = 0; j < DOM_IX_STRIDE && i0 + j < count; j++)
                buf[q].len[j] = dom_ls_get(ls, i0 + j);
        }
        if (fwrite(buf, sizeof(dom_ixb_t), (size_t)c, f) != (size_t)c) return false;
        k += c;
    }
    return true;
}

/* Write the whole index of symfile `path`, whose `map` holds the records of
 * its first `count` entries, ending at byte `end`, with checkpoints
 * ck[0..n) and the entries' lengths (ls); claimed as the index of the file
 * of identity `id` when given (and of the size `end`); with room for a
 * quarter more blocks; to a temporary file renamed over the index.  Best
 * effort: the index is a cache. */
static bool dom_ix_save_only(const char* path, const uint8_t* map, size_t map_size,
                             const uint64_t* ck, int64_t n, const dom_lsrc_t* ls,
                             int64_t count, uint64_t end, const ray_file_id_t* id) {
    if (!path || count <= 0 || n != dom_ck_count(count) || end > map_size || map_size < 12 ||
        ck[0] != dom_rec0_of(map) ||
        ck[n - 1] >= end || (ls->na > 0 && !ls->pb) || (ls->na < count && !ls->lb))
        return false;
    char ip[PATH_MAX], tp[PATH_MAX];
    char sfx[32];
    snprintf(sfx, sizeof(sfx), ".%llu.tmp", dom_pid());
    if (!dom_ix_name(ip, sizeof(ip), path, "") || !dom_ix_name(tp, sizeof(tp), path, sfx)) return false;
    dom_ixh_t x;
    memset(&x, 0, sizeof(x));
    x.count = count;
    x.end = end;
    if (id && id->valid && id->size == end) {
        x.ino = id->ino;
        x.stamp = dom_id_stamp(id);
    }
    x.last_ckpt = ck[n - 1];
    x.cap = (uint64_t)n + (uint64_t)n / 4 + 64;
    uint8_t h[DOM_IX_HDR];
    dom_ixh_put(h, &x);
    dom_ix_sweep_tmp(path);
    FILE* f = fopen(tp, "wb");
    bool ok = f && fwrite(h, 1, DOM_IX_HDR, f) == DOM_IX_HDR &&
              dom_write_blocks(f, ck, ls, count, 0, n) &&
              dom_write_zeros(f, (x.cap - (uint64_t)n) * sizeof(dom_ixb_t));
    if (f && fclose(f) != 0) ok = false;
    if (ok) ok = ray_file_rename(tp, ip) == RAY_OK;
    if (!ok && f) remove(tp);
    return ok && x.stamp;   /* claimed: its sidecar may be written for the same image */
}

/* The index written whole (dom_ix_save_only) and its sidecar for the same
 * image (claimed only where the index is): the hashes `bh`, or NULL: the
 * image's records are read for them. */
static void dom_ix_save(const char* path, const uint8_t* map, size_t map_size,
                        const uint64_t* ck, int64_t n, const dom_lsrc_t* ls,
                        int64_t count, uint64_t end, const ray_file_id_t* id,
                        const uint64_t* bh) {
    if (!dom_ix_save_only(path, map, map_size, ck, n, ls, count, end, id)) return;
    if (bh) dom_ixh_save(path, bh, n, count, id);
    else    dom_ixh_write_image(path, map, ck, n, count, end, id);
}

/* A writer's refresh of the index of `path` after it appended (`count`
 * entries, their records ending at `end`; checkpoints ck[0..n), lengths as
 * dom_ix_save's): when the index on disk is the one this process last read
 * or wrote (covering `ix_count` entries ending at `ix_end`) and has slots
 * for the new blocks, the block the old entries ended in and the new blocks
 * are written into the slots, then the header — the cost of what was
 * appended; otherwise the index is written whole.  The file is mapped for
 * its identity, claimed when `stamp`.  Under the symfile's `.lk` flock.  Best effort. */
static void dom_ix_refresh(const char* path, const uint64_t* ck, int64_t n,
                           const dom_lsrc_t* ls, int64_t count, uint64_t end,
                           int64_t ix_count, uint64_t ix_end, bool stamp) {
    if (end < dom_ix_min() || count <= 0 || n != dom_ck_count(count)) return;
    size_t size = 0;
    ray_file_id_t id;
    uint8_t* map = (uint8_t*)ray_vm_map_file_id(path, &size, &id);
    if (!map) return;
    char ip[PATH_MAX];
    FILE* f = ix_count > 0 && end <= size && dom_ix_name(ip, sizeof(ip), path, "")
            ? fopen(ip, "r+b") : NULL;
    uint8_t h[DOM_IX_HDR];
    dom_ixh_t x;
    bool app = f && fread(h, 1, DOM_IX_HDR, f) == DOM_IX_HDR && dom_ixh_get(h, &x) &&
               x.count == ix_count && x.end == ix_end && x.count <= count &&
               (uint64_t)n <= x.cap && size >= 12 && ck[0] == dom_rec0_of(map) && ck[n - 1] < end;
    if (app) {
        int64_t k0 = dom_ck_count(x.count) - 1;
        x.count = count;
        x.end = end;
        x.ino = x.stamp = 0;
        if (stamp && id.valid && id.size == end) { x.ino = id.ino; x.stamp = dom_id_stamp(&id); }
        x.last_ckpt = ck[n - 1];
        dom_ixh_put(h, &x);
        app = dom_fseek_ix(f, DOM_IX_HDR + k0 * (int64_t)sizeof(dom_ixb_t)) &&
              dom_write_blocks(f, ck, ls, count, k0, n) &&
              fflush(f) == 0 && dom_fseek_ix(f, 0) && fwrite(h, 1, DOM_IX_HDR, f) == DOM_IX_HDR;
    }
    if (f && fclose(f) != 0) app = false;
    /* the index out of slots, or not this process's: written whole; the
     * sidecar is refreshed by itself either way, from its own old hashes */
    if (!app) app = dom_ix_save_only(path, map, size, ck, n, ls, count, end, stamp ? &id : NULL);
    if (app && stamp) dom_ixh_refresh(path, map, ck, n, count, end, ix_count, ix_end, &id);
    ray_vm_unmap_file(map, size);
}

static void dom_ix_save_file(const char* path, const uint64_t* ck, int64_t n,
                             const uint16_t* lens, int64_t count, uint64_t end,
                             const uint64_t* bh) {
    if (end < dom_ix_min()) return;
    size_t size = 0;
    ray_file_id_t id;
    void* map = ray_vm_map_file_id(path, &size, &id);
    if (!map) return;
    dom_lsrc_t ls = { NULL, 0, lens };
    dom_ix_save(path, (const uint8_t*)map, size, ck, n, &ls, count, end, &id, bh);
    ray_vm_unmap_file(map, size);
}

/* The index of the table `b` (its own blocks, from a walk): written whole. */
static void dom_blk_save(const char* path, const uint8_t* map, size_t map_size,
                         const dom_blk_t* b, const ray_file_id_t* id) {
    uint64_t* ck = (uint64_t*)ray_sys_alloc((size_t)b->n * sizeof(uint64_t));
    if (!ck) return;
    for (int64_t k = 0; k < b->n; k++) ck[k] = b->ib[k].off;
    dom_lsrc_t ls = { b->ib, b->count, NULL };
    dom_ix_save(path, map, map_size, ck, b->n, &ls, b->count, b->end, id, b->bh);
    ray_sys_free(ck);
}

void ray_sym_domain_index_save(const char* path, const uint64_t* ckpt, int64_t n,
                               const uint16_t* lens, int64_t count, uint64_t end,
                               const uint64_t* bh) {
    if (path && ckpt && lens) dom_ix_save_file(path, ckpt, n, lens, count, end, bh);
}

void ray_sym_domain_index_remove(const char* path) {
    char ip[PATH_MAX];
    if (path && dom_ix_name(ip, sizeof(ip), path, "")) (void)remove(ip);
    if (path && dom_ix_name(ip, sizeof(ip), path, "h")) (void)remove(ip);   /* its sidecar */
}

static _Atomic(void (*)(int, const char*)) g_dom_test_hook;

void ray_sym_domain_test_hook(void (*fn)(int event, const char* path)) {
    atomic_store_explicit(&g_dom_test_hook, fn, memory_order_relaxed);
}

static inline void dom_event(int ev, const char* path) {
    void (*fn)(int, const char*) = atomic_load_explicit(&g_dom_test_hook, memory_order_relaxed);
    if (fn) fn(ev, path);
}

/* The header count of the symfile at `path`, or -1, and its inode.  Read
 * BEFORE the file is mapped: an append in place writes its records before
 * it writes the count, so a mapping of the same inode taken after this
 * read covers the records of the count read here, where the count in the
 * mapped header may already be a later append's, over a mapping that stops
 * short of its records.  The caller parses by this count when the mapping
 * is of that inode (dom_map_count); a file renamed in between was written
 * whole, and its own header's count holds, as it does when this read
 * failed. */
static int64_t dom_header_count(const char* path, uint64_t* ino) {
    uint8_t h[12];
    *ino = 0;
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    struct stat st;
    if (fstat(fileno(f), &st) == 0) *ino = (uint64_t)st.st_ino;
    size_t n = fread(h, 1, sizeof(h), f);
    fclose(f);
    int64_t c = -1;
    if (n == sizeof(h)) memcpy(&c, h + 4, 8);
    return c;
}

/* The count to parse the mapping `m` (id `id`) by: dom_header_count's when
 * it read the mapped inode (or no identity is kept here), else the mapped
 * header's. */
static int64_t dom_map_count(const uint8_t* m, const ray_file_id_t* id, int64_t hcount, uint64_t hino) {
    if (hcount >= 0 && (!id->valid || id->ino == hino)) return hcount;
    int64_t c;
    memcpy(&c, m + 4, 8);
    return c;
}

/* The block table of the mapped image of `d` (its `count` entries per the
 * header): from the index file when it is this file's, else by one walk of
 * the `count` records (read with explicit reads, dom_src_t), the index then
 * written for the file.  Bytes past the last record are ignored (a torn
 * append's tail).  False when a read of the file fails, when the records
 * run past its end (a truncated file), or on OOM. */
static bool dom_index_image(ray_sym_domain_t* d, int64_t count) {
    const uint8_t* map = (const uint8_t*)d->map;
    size_t size = d->map_size;
    dom_ixh_t hx;
    void* ixm = NULL;
    size_t ixs = 0;
    dom_blk_t* b = dom_ix_load(d->path, map, size, count, &d->map_id, &ixm, &ixs, &hx);
    bool have = b != NULL;
    if (have) {
        dom_keep_map(d, ixm, ixs);
        /* the blocks' hashes: the sidecar's when it is this image's, else
         * from the records (one pass) and the sidecar written anew; the
         * index is kept as it is */
        void* hm = NULL;
        size_t hs = 0;
        ray_file_id_t hid;
        dom_ixhh_t hh;
        const uint64_t* bh = dom_ixh_load(d->path, count, &d->map_id, &hm, &hs, &hid, &hh);
        if (bh && !dom_ixh_last_matches(b, map, size, &hh)) {
            ray_vm_unmap_file(hm, hs);
            bh = NULL;
        }
        if (bh) {
            dom_blk_bh_mapped(b, bh, &hid, hs, &hh);
            dom_keep_map(d, hm, hs);
        } else {
            b = dom_blk_with_hashes(b);
            if (!b) return false;
            /* through the mapping: a file in the page cache is hashed at
             * memory speed (explicit reads would drop it, see dom_src_get) */
            dom_src_t src = dom_src_map(map, size);
            bool hashed = dom_blk_hash_src(&src, b);
            if (!hashed) { ray_sys_free(b); return false; }
            atomic_fetch_add(&g_ixh_hashed, 1);
            dom_ixh_save(d->path, b->bh, b->n, count, &d->map_id);
        }
    } else {
        b = dom_blk_new(count, true, true);
        if (!b) return false;
        size_t o = d->rec0;
        dom_src_t src;
        if (!dom_src_open(&src, d->path, &d->map_id, size)) src = dom_src_map(map, size);
        bool walked = dom_blk_walk_src(&src, b, 0, &o, d->z) && o <= size;
        dom_src_close(&src);
        if (!walked) { ray_sys_free(b); return false; }
        b->end = o;
    }
    d->blk = b;
    d->map_end = b->end;
    d->ix_used = have;
    d->ix_count = have ? count : 0;
    d->ix_end = have ? size : 0;
    d->ix_covered = have ? count : 0;
    if (!have && count > 0 && b->end >= dom_ix_min()) {
        dom_blk_save(d->path, map, size, b, &d->map_id);
        d->ix_count = count;
        d->ix_end = b->end;
    } else if (!have && b->end < dom_ix_min()) {
        ray_sym_domain_index_remove(d->path);   /* one left by a larger file of the name */
    }
    return true;
}

/* Materialize slot `pos` of the file prefix from its record into the arena
 * and publish it.  CALLER MUST HOLD g_dom_lock.  Idempotent: returns an
 * already-published slot without re-materializing.  Runtime-appended slots
 * (pos >= base_count) are set at append time and never NULL.  Returns NULL
 * on arena OOM. */
static ray_t* dom_atom_at_locked(ray_sym_domain_t* d, int64_t pos) {
    ray_t* a = dom_slot_get(atomic_load_explicit(&d->atoms, memory_order_relaxed), pos);
    if (a) return a;
    if (pos < 0 || pos >= d->base_count) return NULL;
    uint32_t slen = 0;
    const uint8_t* p = dom_entry_locked(d, pos, &slen);
    if (!p) return NULL;
    a = ray_arena_str(d->arena, (const char*)p, slen);
    if (!a) return NULL;
    if (ray_sym_has_nul((const char*)p, slen))
        atomic_store_explicit(&d->nul_seen, true, memory_order_relaxed);
    if (!dom_slot_set_locked(d, pos, a)) return NULL;
    return a;
}

/* Cache-hit revalidation: the file changed size since this object last
 * touched it.  Append-only external growth (a reader process catching
 * up with a writer) EXTENDS the object in place; anything else —
 * shrunk/rewritten file, or growth while this process holds unflushed
 * appends (a second writer) — fails.  Called under g_dom_lock with the
 * file's current size in st_size. */
static bool dom_extend_from_file_locked(ray_sym_domain_t* d, size_t st_size) {
    if (d->z) return false;   /* a compressed file grows only by this process's flushes */
    int64_t count = atomic_load_explicit(&d->count, memory_order_relaxed);
    if (st_size < d->disk_end) return false;        /* shrunk below its records: rewritten */
    if (count != d->disk_count) return false;       /* our tail is dirty */

    uint64_t hino;
    int64_t fresh_count = dom_header_count(d->path, &hino);   /* before the map: see there */
    dom_event(RAY_SYM_DOMAIN_EV_HEADER, d->path);
    size_t map_size = 0;
    ray_file_id_t nid;
    void* map = ray_vm_map_file_id(d->path, &map_size, &nid);
    if (!map) return false;
    dom_event(RAY_SYM_DOMAIN_EV_MAPPED, d->path);
    const uint8_t* nbase = (const uint8_t*)map;     /* new image bytes */

    bool ok = map_size >= 12 && dom_rd32(nbase) == DOMAIN_STRL_MAGIC;
    if (ok) fresh_count = dom_map_count(nbase, &nid, fresh_count, hino);
    if (ok) ok = fresh_count >= count && fresh_count <= (int64_t)UINT32_MAX;

    /* Position-0 reservation also holds for externally grown files: the
     * first record of a non-empty file must be the empty string. */
    if (ok && count == 0 && fresh_count > 0)
        ok = map_size >= 16 && dom_rd32(nbase + 12) == 0;

    /* Append-only prefix check: every position we already published must be
     * the same between the old and the new file images.  The new image's
     * block table comes from the index the writer that grew the file left
     * (when it is that file's, as at open) or from one walk.  The mapped
     * prefix [0, base_count) is compared by its table — the same checkpoints
     * and the same lengths, so the old image's records are not read —
     * and by the bytes of its first records and of its last, partial block.
     * A flush of this process wrote the rest, [base_count, count), from
     * appended atoms (never NULL), compared record by record.  A failure
     * with the index is tried once more with a walk. */
    dom_blk_t* ob = d->blk;
    const uint8_t* obase = (const uint8_t*)d->map;
    /* the hashes of the image read, or the sidecar written into since:
     * refused (dom_blk_bh_usable) */
    bool ob_bh = d->base_count <= 0 || dom_blk_bh_usable(d->path, ob);
    dom_dir_t* cur = atomic_load_explicit(&d->atoms, memory_order_relaxed);
    dom_blk_t* nb = NULL;
    bool from_ix = false;
    void* nixm = NULL;
    size_t nixs = 0;
    void* nixh = NULL;     /* the new image's sidecar, mapped */
    size_t nixhs = 0;
    dom_ixh_t nhx;
    memset(&nhx, 0, sizeof(nhx));
    for (int pass = 0; ok && pass < 2; pass++) {
        nb = pass == 0 ? dom_ix_load(d->path, nbase, map_size, fresh_count, &nid, &nixm, &nixs, &nhx)
                       : NULL;
        if (pass == 0 && !nb) pass = 1;
        if (nb) {
            /* the new image's hashes: its sidecar's, else from its records
             * (and the sidecar written for it) */
            void* hm = NULL;
            size_t hs = 0;
            ray_file_id_t hid;
            dom_ixhh_t hh;
            const uint64_t* bh = dom_ixh_load(d->path, fresh_count, &nid, &hm, &hs, &hid, &hh);
            if (bh && !dom_ixh_last_matches(nb, nbase, map_size, &hh)) {
                ray_vm_unmap_file(hm, hs);
                bh = NULL;
            }
            if (bh) {
                dom_blk_bh_mapped(nb, bh, &hid, hs, &hh);
                if (nixh) ray_vm_unmap_file(nixh, nixhs);
                nixh = hm; nixhs = hs;
            } else {
                nb = dom_blk_with_hashes(nb);
                if (!nb) { ok = false; break; }
                for (int64_t k = 0; k < nb->n; k++) {
                    uint64_t lo = nb->ib[k].off, hi = dom_blk_lim(nb, k);
                    nb->own_bh[k] = dom_bh_of(nbase + lo, hi - lo);
                }
                atomic_fetch_add(&g_ixh_hashed, 1);
                dom_ixh_save(d->path, nb->bh, nb->n, fresh_count, &nid);
            }
        }
        if (!nb) {
            nb = dom_blk_new(fresh_count, true, true);
            if (!nb) { ok = false; break; }
            size_t o = 12;
            dom_src_t src;
            if (!dom_src_open(&src, d->path, &nid, map_size)) src = dom_src_map(nbase, map_size);
            bool walked = dom_blk_walk_src(&src, nb, 0, &o, NULL) && o <= map_size;
            dom_src_close(&src);
            if (!walked) { ray_sys_free(nb); nb = NULL; ok = false; break; }
            nb->end = o;
        }
        from_ix = pass == 0;
        bool good = true;
        if (d->base_count > 0) {
            int64_t full = d->base_count / DOM_IX_STRIDE;
            good = nb->end >= d->map_end;
            for (int64_t k = 0; good && k < full; k++)
                good = nb->ib[k].off == ob->ib[k].off && dom_blk_lim(nb, k) == dom_blk_lim(ob, k) &&
                       memcmp(nb->ib[k].len, ob->ib[k].len, sizeof(nb->ib[k].len)) == 0;
            for (int64_t i = full * DOM_IX_STRIDE; good && i < d->base_count; i++)
                good = nb->ib[full].len[i - full * DOM_IX_STRIDE] == ob->ib[full].len[i - full * DOM_IX_STRIDE];
            if (good && full < ob->n) {
                uint64_t at = ob->ib[full].off;
                good = at <= d->map_end && at <= map_size && nb->ib[full].off == at &&
                       memcmp(nbase + at, obase + at, d->map_end - (size_t)at) == 0;
            }
            if (good) {
                size_t hb = d->map_end - 12 < DOM_IX_HEAD ? d->map_end - 12 : DOM_IX_HEAD;
                good = memcmp(nbase + 12, obase + 12, hb) == 0;
            }
            /* The comparisons above read the old image through the
             * domain's mapping, which is the new image when the file was
             * rewritten in place (#1730): the prefix's content is held to
             * the hashes taken of the old image instead.  Every full block
             * the old image held hashes the same in the new one, and the
             * old last, partial block's records hash as they did. */
            good = good && ob_bh && nb->bh;
            for (int64_t k = 0; good && k < full; k++) good = dom_blk_bh(nb, k) == dom_blk_bh(ob, k);
            if (good && full < ob->n) {
                uint64_t lo = ob->ib[full].off;
                good = dom_bh_of(nbase + lo, d->map_end - lo) == dom_blk_bh(ob, full);
            }
        }
        /* the entries this process flushed past the mapping, in order */
        size_t ro = d->base_count > 0 ? d->map_end : 12;
        for (int64_t i = d->base_count; good && i < count; i++) {
            ray_t* a = dom_slot_get(cur, i);
            good = a && (i % DOM_IX_STRIDE || nb->ib[i / DOM_IX_STRIDE].off == ro) &&
                   map_size - ro >= 4;
            uint32_t nl = good ? dom_rd32(nbase + ro) : 0;
            good = good && (size_t)nl <= map_size - ro - 4 && nl == ray_str_len(a) &&
                   (nl == 0 || memcmp(nbase + ro + 4, ray_str_ptr(a), nl) == 0);
            ro += 4 + (size_t)nl;
        }
        if (good) break;
        ray_sys_free(nb);
        nb = NULL;
        if (nixh) { ray_vm_unmap_file(nixh, nixhs); nixh = NULL; }
        if (nixm) { ray_vm_unmap_file(nixm, nixs); nixm = NULL; }
        if (pass == 1) ok = false;
    }

    if (ok && fresh_count > count) {
        /* Publish the grown vocabulary.  A NEW directory (replace, never
         * grow in place, so a batch intern probing outside the lock keeps a
         * valid one) carries the already-materialized prefix atoms
         * (arena-owned, still valid; long atoms hold their own copy, so
         * swapping the map is safe); new file slots start NULL (lazy). */
        dom_dir_t* narr = dom_dir_new(fresh_count, cur);
        if (!narr) {
            ok = false;
        } else {
            /* Swap in the new checkpoints + map, publish, then let go of
             * the superseded generation.  Nothing holds it: a reopen runs
             * on the calling thread between kernels, and a raw snapshot
             * does not survive one (domain.h) -- unless a batch intern is
             * probing outside the lock, in which case dom_drop_locked
             * retires instead.  Retiring until the domain dies here was
             * #717: a replica never lets its domain die. */
            dom_blk_t* old_blk = d->blk;
            size_t nend = nb->end;
            d->blk = nb;
            d->map_id = nid;
            d->disk_id = nid;
            nb = NULL;
            d->ix_used = from_ix;
            d->ix_count = from_ix ? nhx.count : 0;
            d->ix_end = from_ix ? nhx.end : 0;
            d->ix_covered = from_ix ? fresh_count : 0;
            if (nixm) { dom_keep_map(d, nixm, nixs); nixm = NULL; }
            if (nixh) { dom_keep_map(d, nixh, nixhs); nixh = NULL; }
            void* old_map = d->map;
            size_t old_map_size = d->map_size;
            d->map = map;
            d->map_size = map_size;
            d->map_end = nend;
            d->base_count = fresh_count;
            /* every flushed entry is in the mapping now */
            dom_ck_free(&d->wck);

            atomic_store_explicit(&d->atoms, narr, memory_order_release);
            d->atoms_cap = narr->n << DOM_SLOT_LOG;
            atomic_store_explicit(&d->count, fresh_count, memory_order_release);
            d->disk_count = fresh_count;
            d->disk_size = st_size;
            d->disk_end = nend;
            d->sync_count = fresh_count;
            /* The new snapshot record must be published before the old
             * generation goes.  When its allocation fails the old record
             * stays published and still points at the old checkpoints and
             * mapping, so those are retired (valid memory, covering fewer
             * positions, as before) rather than freed; the directory is
             * referenced by no record and goes either way. */
            bool snap_ok = dom_publish_raw_snap(d, true);

            (void)dom_drop_locked(d, cur);
            if (snap_ok) (void)dom_drop_locked(d, old_blk);
            else         (void)dom_retire(d, old_blk);
            if (old_map) {
                if (snap_ok && d->batch_inflight == 0) {
                    ray_vm_unmap_file(old_map, old_map_size);
                } else {
                    dom_retired_map_t* rm = (dom_retired_map_t*)ray_sys_alloc(sizeof(*rm));
                    if (rm) { rm->map = old_map; rm->size = old_map_size; rm->next = d->retired_maps; d->retired_maps = rm; }
                    /* no rm: the old mapping stays mapped for the process
                     * lifetime — never unmapped under a live snapshot */
                }
            }

            /* Reverse index + LUT now cover a stale prefix: drop both.
             * A retire-OOM here (batch in flight) would keep the stale LUT
             * published over the grown count (OOB reads for lock-free
             * consumers) — the same corner dom_append_locked hits; mirror
             * its loud abort (the count is already published, there is no
             * clean undo). */
            if (d->buckets) {
                if (!dom_drop_buckets_locked(d, d->buckets)) {
                    ray_esc_fprintf(stderr, "rayforce: sym domain '%s': OOM retiring "
                                    "reverse index after external extend\n",
                            d->path ? d->path : "?");
                    abort();
                }
                d->buckets = NULL; d->bucket_mask = 0;
            }
            int64_t* lut = atomic_load_explicit(&d->runtime_lut, memory_order_relaxed);
            if (lut) {
                atomic_store_explicit(&d->runtime_lut, NULL, memory_order_release);
                atomic_store_explicit(&d->rt_asks, 0, memory_order_relaxed);
                if (!dom_drop_locked(d, lut)) {
                    ray_esc_fprintf(stderr, "rayforce: sym domain '%s': OOM retiring "
                                    "runtime LUT after external extend — cannot "
                                    "keep id translation consistent\n",
                            d->path ? d->path : "?");
                    abort();
                }
            }
            return true;
        }
    }

    /* Failure, or nothing actually new (size-only change): drop the fresh
     * table and the new mapping; keep the existing image. */
    if (ok && fresh_count == count) { d->disk_size = st_size; d->disk_end = nb->end; d->disk_id = nid; }
    ray_sys_free(nb);
    if (nixm) ray_vm_unmap_file(nixm, nixs);
    if (nixh) ray_vm_unmap_file(nixh, nixhs);
    ray_vm_unmap_file(map, map_size);
    return ok;
}

/* ---- preload ----
 * A symbol file the memory holds with room to spare is read whole
 * (dom_preload): the pool's workers read it in DOM_PL_CHUNK
 * pieces, many requests in flight, so the page cache holds it and the
 * reads of the mapping are minor faults.  A storage request takes its
 * latency however fast the device is, so one sequential stream, or the
 * faults of a query that reads the entries one at a time, read at a
 * fraction of its throughput.  A table open does not read it
 * (ray_sym_domain_preload_arm): that would make every open pay for the
 * whole file, also for the queries that read no string of it.  The first
 * query that reads the entries broadly and finds the file mostly not in
 * the page cache (ray_sym_domain_raw_want) reads it then, once per open
 * (a read the memory rule refuses stays due for the next one).  A file
 * left out stays lazy (read by the faults of the queries that touch it).
 * The kernel still evicts these pages under pressure; the lazy path then
 * reads them again. */
#define DOM_PL_CHUNK    ((size_t)8 << 20)
#define DOM_PL_MIN      ((size_t)1 << 20)   /* smaller files: their faults are cheap */
static _Atomic(int64_t) g_dom_preloaded;   /* bytes of the open domains read at open */

typedef struct {
    int    fd;
    size_t size;
} dom_pl_ctx_t;

static void dom_preload_cancel_for_test(void);   /* the RAY_SYM_DOMAIN_CANCEL_PRELOAD phase */

/* RAY_SYM_PRELOAD: -1 (unset) by the memory left; 0 never; 1 always.  It
 * steers the whole read (dom_preload) and the named one (dom_want_named). */
static int dom_preload_mode(void) {
    const char* e = getenv("RAY_SYM_PRELOAD");
    return (e && *e) ? atoi(e) : -1;
}

static void dom_preload_fn(void* raw, uint32_t wid, int64_t c0, int64_t c1) {
    (void)wid;
    const dom_pl_ctx_t* x = (const dom_pl_ctx_t*)raw;
    uint8_t* buf = (uint8_t*)ray_sys_alloc(DOM_PL_CHUNK);
    if (!buf) return;   /* the pages stay lazy */
    for (int64_t c = c0; c < c1; c++) {
        if (ray_interrupted()) break;   /* a cancel: the rest is left unread (dom_preload) */
        size_t off = (size_t)c * DOM_PL_CHUNK;
        size_t n = x->size - off < DOM_PL_CHUNK ? x->size - off : DOM_PL_CHUNK;
        for (size_t got = 0; got < n;) {
            ssize_t r = pread(x->fd, buf + got, n - got, (off_t)(off + got));
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            got += (size_t)r;
        }
    }
    ray_sys_free(buf);
}

/* Reads the file of a FILE domain whole into the page cache, in parallel,
 * when the memory left after it (the RAM limit less the committed heap and
 * the files read so far) is at least `headroom`; else leaves it lazy.  Once
 * per domain.  1: read now; 0: not now (RAY_SYM_PRELOAD=0, too little
 * memory left -- the committed heap counted is the asking query's too, so a
 * later query may find the room -- or a cancel stopped the read); -1: never (read before, too small, or
 * the file cannot be opened).  RAY_SYM_PRELOAD=0 never reads, =1 always;
 * RAY_SYM_TRACE prints the decision. */
static int dom_preload(ray_sym_domain_t* d, int64_t headroom) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    if (!d || d->kind != DOM_FILE) return -1;
    dom_lock();   /* an append may remap the file */
    bool done = d->preloaded != 0;
    size_t size = d->map_size;
    bool mapped = d->map != NULL;
    dom_unlock();
    if (done || !mapped || size < DOM_PL_MIN) return -1;
    int mode = dom_preload_mode();
    if (mode == 0) return 0;
    bool trace = ray_env_flag("RAY_SYM_TRACE");
    int64_t lim = ray_sys_ram_limit();
    int64_t anon = ray_heap_anon_committed();
    int64_t had = atomic_fetch_add_explicit(&g_dom_preloaded, (int64_t)size, memory_order_relaxed);
    int64_t left = lim - anon - had - (int64_t)size;
    if (mode < 0 && (lim <= 0 || left < headroom)) {
        atomic_fetch_sub_explicit(&g_dom_preloaded, (int64_t)size, memory_order_relaxed);
        if (trace)
            ray_esc_fprintf(stderr, "sym preload %s: lazy (%zu B; would leave %lld B, needs %lld B)\n",
                    d->path, size, (long long)left, (long long)headroom);
        return 0;
    }
    int fd = open(d->path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        atomic_fetch_sub_explicit(&g_dom_preloaded, (int64_t)size, memory_order_relaxed);
        return -1;
    }
    /* read once: a later open leaves it due again, and two readers may
     * take the reads of two opens */
    dom_lock();
    bool mine = !d->preloaded;
    if (mine) d->preloaded = size;
    dom_unlock();
    if (!mine) {
        close(fd);
        atomic_fetch_sub_explicit(&g_dom_preloaded, (int64_t)size, memory_order_relaxed);
        return -1;
    }
    dom_event(RAY_SYM_DOMAIN_EV_PRELOAD, d->path);
    int64_t t0 = trace ? ray_profile_now_ns() : 0;
    dom_pl_ctx_t x = { fd, size };
    int64_t nc = (int64_t)((size + DOM_PL_CHUNK - 1) / DOM_PL_CHUNK);
    ray_pool_t* pool = ray_pool_get();
    dom_preload_cancel_for_test();
    if (ray_pool_par_dispatch_ok(pool, nc, 2))
        ray_pool_dispatch_n(pool, dom_preload_fn, &x, (uint32_t)nc);
    else
        dom_preload_fn(&x, 0, 0, nc);
    close(fd);
    if (ray_interrupted()) {
        /* Cancelled (the chunks after it, or the pool's tasks, skipped): the
         * file is not read whole, and the read stays due for the next broad
         * reader, which finds what this one read in the page cache. */
        dom_lock();
        d->preloaded = 0;
        dom_unlock();
        atomic_fetch_sub_explicit(&g_dom_preloaded, (int64_t)size, memory_order_relaxed);
        return 0;
    }
    if (trace)
        ray_esc_fprintf(stderr, "sym preload %s: read %zu B in %.2f s (leaves %lld B, needs %lld B)\n",
                d->path, size, (double)(ray_profile_now_ns() - t0) / 1e9,
                (long long)left, (long long)headroom);
    return 1;
#else
    (void)d; (void)headroom;
    return -1;
#endif
}

void ray_sym_domain_preload_arm(ray_sym_domain_t* d, int64_t headroom) {
    if (!d || d->kind != DOM_FILE || headroom < 0) return;
    /* tables sharing the file: the smallest headroom any of them asks for */
    int64_t want = headroom + 1;
    int64_t cur = atomic_load_explicit(&d->preload_due, memory_order_relaxed);
    while ((cur == 0 || want < cur) &&
           !atomic_compare_exchange_weak_explicit(&d->preload_due, &cur, want,
                                                  memory_order_relaxed, memory_order_relaxed))
        ;
}

/* The read an open left due, taken by the one caller that finds it so;
 * one refused for now stays due for the next broad reader. */
static int dom_preload_due(ray_sym_domain_t* d) {
    int64_t want = atomic_exchange_explicit(&d->preload_due, 0, memory_order_relaxed);
    if (want <= 0) return -1;
    int rc = dom_preload(d, want - 1);
    if (rc == 0) ray_sym_domain_preload_arm(d, want - 1);
    return rc;
}

/* ---- reading the named entries ----
 * A reader that knows which entries it reads (a bitmap of their positions,
 * ray_sym_domain_raw_want_marked) reads, of a cold file, the pages that
 * hold them and no others: the blocks with a marked entry as byte runs,
 * runs less than DOM_NR_GAP apart joined (a storage request costs as much
 * time as that many bytes at the device's bandwidth, so reading the gap is
 * cheaper than another request), cut into pieces of at most DOM_PL_CHUNK
 * that the pool's workers read as they read a whole file.  The reader
 * faults those pages in anyway, one at a time: read so, they take the time
 * their bytes take, and the memory they take is the reader's own.  A piece
 * already in the page cache is not read again. */
#define DOM_NR_GAP ((uint64_t)64 << 10)
#define DOM_NR_ASK ((uint64_t)128 << 10)   /* the kernel's default read-ahead */

typedef struct {
    uint64_t off, len;
} dom_nr_piece_t;

typedef struct {
    int                   fd;
    const unsigned char*  map;     /* the pinned mapping, for residency */
    const dom_nr_piece_t* pc;
    int64_t               np, nt;  /* pieces; tasks of a dispatch (dom_nr_task_fn) */
    _Atomic(uint64_t)     bytes;   /* read, for RAY_SYM_TRACE */
} dom_nr_ctx_t;

static void dom_nr_fn(void* raw, uint32_t wid, int64_t c0, int64_t c1) {
    (void)wid;
    dom_nr_ctx_t* x = (dom_nr_ctx_t*)raw;
    uint8_t* buf = NULL;
    for (int64_t c = c0; c < c1; c++) {
        if (ray_interrupted()) break;   /* a cancel: the reader faults the rest */
        const dom_nr_piece_t* p = &x->pc[c];
        if (ray_vm_resident(x->map + p->off, (size_t)p->len)) continue;
        if (!buf && !(buf = (uint8_t*)ray_sys_alloc(DOM_PL_CHUNK))) return;   /* lazy */
#if defined(__linux__)
        /* the descriptor reads without read-ahead (dom_want_named): the
         * piece's pages are asked for at once, DOM_NR_ASK a call (a call
         * starts at most the device's read-ahead or request size), so its
         * requests overlap as the read-ahead's would */
        for (uint64_t o = 0; o < p->len; o += DOM_NR_ASK)
            (void)posix_fadvise(x->fd, (off_t)(p->off + o),
                                (off_t)(p->len - o < DOM_NR_ASK ? p->len - o : DOM_NR_ASK),
                                POSIX_FADV_WILLNEED);
#endif
        uint64_t got = 0;
        while (got < p->len) {
            ssize_t r = pread(x->fd, buf + got, (size_t)(p->len - got), (off_t)(p->off + got));
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            got += (uint64_t)r;
        }
        atomic_fetch_add_explicit(&x->bytes, got, memory_order_relaxed);
    }
    if (buf) ray_sys_free(buf);
}

/* Task t of nt: its share of the pieces, in file order. */
static void dom_nr_task_fn(void* raw, uint32_t wid, int64_t t0, int64_t t1) {
    dom_nr_ctx_t* x = (dom_nr_ctx_t*)raw;
    for (int64_t t = t0; t < t1; t++)
        dom_nr_fn(raw, wid, t * x->np / x->nt, (t + 1) * x->np / x->nt);
}

/* The byte run of index block k of a plain file: its records, by the
 * lengths in the index (a string of 65535 bytes or more counts its first
 * 65535: the reader faults its tail).  A compressed file's records end at
 * the next block's offset; its last block is left to the reader. */
static inline bool dom_nr_block(const ray_sym_domain_raw_t* r, int64_t k, int64_t nb,
                                uint64_t* a, uint64_t* b) {
    *a = r->ib[k].off;
    if (r->z) {
        if (k + 1 >= nb) return false;
        *b = r->ib[k + 1].off;
        return true;
    }
    int64_t n = r->count - k * RAY_SYM_INDEX_STRIDE;
    if (n > RAY_SYM_INDEX_STRIDE) n = RAY_SYM_INDEX_STRIDE;
    uint64_t e = *a;
    for (int64_t i = 0; i < n; i++) e += 4 + (uint64_t)r->ib[k].len[i];
    *b = e;
    return true;
}

/* The entries a reader names: a bit a position, or a byte a position that
 * is `val` where named; `n` positions of each, the file's entries past them
 * named by none (the caller's buffer may be sized by an older count). */
typedef struct {
    const uint64_t* bits;
    const uint8_t*  lut;
    uint8_t         val;
    int64_t         n;
} dom_nr_set_t;

/* The first block from k on that holds a named entry; nb when none. */
static int64_t dom_nr_next(const ray_sym_domain_raw_t* r, const dom_nr_set_t* s, int64_t k, int64_t nb) {
    const int64_t lim = s->n < r->count ? s->n : r->count;
    int64_t pos = k * RAY_SYM_INDEX_STRIDE;
    if (pos >= lim) return nb;
    if (s->lut) {
        const uint8_t* q = memchr(s->lut + pos, s->val, (size_t)(lim - pos));
        return q ? (int64_t)(q - s->lut) / RAY_SYM_INDEX_STRIDE : nb;
    }
    const int64_t words = (lim + 63) >> 6;
    int64_t w = pos >> 6;
    uint64_t m = s->bits[w] & (~(uint64_t)0 << (pos & 63));
    while (!m) {
        if (++w >= words) return nb;
        m = s->bits[w];
    }
    pos = (w << 6) + __builtin_ctzll(m);
    return pos < lim ? pos / RAY_SYM_INDEX_STRIDE : nb;
}

/* The pieces of the runs of the blocks with a named entry into pc (when
 * not NULL); their count, and their bytes in *bytes. */
static int64_t dom_nr_pieces(const ray_sym_domain_raw_t* r, const dom_nr_set_t* s,
                             dom_nr_piece_t* pc, uint64_t* bytes) {
    const uint64_t pg = (uint64_t)ray_vm_page_size();
    const int64_t nb = (r->count - 1) / RAY_SYM_INDEX_STRIDE + 1;
    int64_t np = 0;
    uint64_t ra = 0, rb = 0, total = 0;
    for (int64_t k = dom_nr_next(r, s, 0, nb);; k = dom_nr_next(r, s, k + 1, nb)) {
        uint64_t a = 0, b = 0;
        bool more = k < nb;
        if (more) {
            if (!dom_nr_block(r, k, nb, &a, &b) || b <= a) continue;
            a -= a % pg;
            b = (b + pg - 1) / pg * pg;
            if (rb > ra && a <= rb + DOM_NR_GAP) {   /* joins the run */
                if (b > rb) rb = b;
                continue;
            }
        }
        for (uint64_t o = ra; o < rb; o += DOM_PL_CHUNK) {   /* the run before */
            if (pc) pc[np] = (dom_nr_piece_t){ o, rb - o < DOM_PL_CHUNK ? rb - o : DOM_PL_CHUNK };
            np++;
        }
        total += rb - ra;
        if (!more) break;
        ra = a; rb = b;
    }
    *bytes = total;
    return np;
}

static void dom_preload_release(ray_sym_domain_t* d) {
    if (d->preloaded)
        atomic_fetch_sub_explicit(&g_dom_preloaded, (int64_t)d->preloaded, memory_order_relaxed);
    d->preloaded = 0;
}

/* A flush may replace the file while the domain keeps an older mapping.
 * Track the persisted file separately so cache-hit validation compares the
 * path against the last successful write, not against that old mapping. */
static ray_file_id_t dom_stat_id(const struct stat* st) {
    ray_file_id_t id = {0};
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    if (st) {
        id.valid = true;
        id.ino = (uint64_t)st->st_ino;
        id.size = (uint64_t)st->st_size;
#if defined(RAY_OS_MACOS)
        id.mtime_ns = (int64_t)st->st_mtimespec.tv_sec * 1000000000 + st->st_mtimespec.tv_nsec;
        id.ctime_ns = (int64_t)st->st_ctimespec.tv_sec * 1000000000 + st->st_ctimespec.tv_nsec;
#else
        id.mtime_ns = (int64_t)st->st_mtim.tv_sec * 1000000000 + st->st_mtim.tv_nsec;
        id.ctime_ns = (int64_t)st->st_ctim.tv_sec * 1000000000 + st->st_ctim.tv_nsec;
#endif
    }
#else
    (void)st;
#endif
    return id;
}

/* Another file at the path: a rename over it, or a removal and a new
 * write.  The holders still map the old one, so its inode is not reused. */
static bool dom_file_replaced(const ray_file_id_t* old, const ray_file_id_t* now) {
    return old->valid && now->valid && old->ino != now->ino;
}

static bool dom_file_id_changed(const ray_file_id_t* old, const ray_file_id_t* now) {
    return old->valid && now->valid &&
           (old->ino != now->ino || old->size != now->size ||
            old->mtime_ns != now->mtime_ns || old->ctime_ns != now->ctime_ns);
}

static ray_sym_domain_t* dom_open_impl(const char* path, bool create) {
    if (!path) return NULL;

    /* A script or IPC caller may drop a parted view without running GC.
     * Do not let its cache-only domain survive into a splayed read/write
     * of a rebuilt root. Prune before taking g_dom_lock: releasing the
     * cached SYM columns takes that lock itself. Live views keep their refs. */
    ray_parted_cache_prune();

    char* rpath = dom_resolve_path(path);
    if (!rpath) return NULL;

    struct stat st;
    bool exists = (stat(rpath, &st) == 0);
    if (!exists && !create) { ray_sys_free(rpath); return NULL; }

    dom_lock();
    for (ray_sym_domain_t** pp = &g_domains; *pp; pp = &(*pp)->next) {
        ray_sym_domain_t* d = *pp;
        if (dom_path_eq(d->path, rpath)) {
            /* The file this entry was read from or flushed to is gone (its
             * root deleted) while columns still hold the entry: they keep it
             * and their symbols, out of the cache, and a create starts the
             * path afresh exactly as it would with nothing held.  Only a
             * create gets here (a plain open of a missing file failed above);
             * an entry with no file yet (disk_size 0) is a save in progress. */
            if (!exists && d->disk_size) {
                *pp = d->next;
                d->next = NULL;
                break;
            }
            /* Revalidate: external append-only growth extends in place;
             * any other divergence is loud (NULL). */
            size_t cur_size = exists ? (size_t)st.st_size : 0;
            ray_file_id_t current_id = dom_stat_id(exists ? &st : NULL);
            /* A same-size replacement has no appended records to adopt.
             * Its old ids may now name different strings: fail loudly. */
            /* Bytes past the counted records (disk_end) taken in at open or
             * at an extend are a torn append's tail, or the records of
             * another process's append that wrote its count only after the
             * count here was read: with its count in the header the file
             * has grown by them, though its size has not. */
            uint64_t hino;
            bool counted_tail = cur_size == d->disk_size && d->disk_size > d->disk_end &&
                                dom_header_count(rpath, &hino) != d->disk_count;
            bool replaced_same_size = !counted_tail && cur_size == d->disk_size &&
                                      dom_file_id_changed(&d->disk_id, &current_id);
            if (replaced_same_size ||
                (counted_tail && !dom_extend_from_file_locked(d, cur_size)) ||
                (cur_size != d->disk_size &&
                 !dom_extend_from_file_locked(d, cur_size))) {
                /* The file diverges from this entry.  Another file at the
                 * path (#1497) is a new vocabulary: the entry leaves the
                 * cache, its holders keep it and its symbols, and the path
                 * is opened afresh below (an invalid file there fails as
                 * any open does).  The same file changed other than by an
                 * append is damage: loud. */
                if (exists && d->disk_size && dom_file_replaced(&d->disk_id, &current_id)) {
                    *pp = d->next;
                    d->next = NULL;
                    d->replaced = true;
                    atomic_fetch_add(&g_dom_replaced_live, 1);
                    break;
                }
                dom_unlock();
                ray_sys_free(rpath);
                return NULL;
            }
            d->rc++;
            dom_unlock();
            ray_sys_free(rpath);
            return d;
        }
    }
    dom_unlock();

    /* Not cached: build outside the lock (mapping + parse can be slow). */
    ray_sym_domain_t* d = (ray_sym_domain_t*)ray_sys_alloc((size_t)(1) * (sizeof(*d)));
    if (!d) { ray_sys_free(rpath); return NULL; }
    d->kind = DOM_FILE;
    d->rc = 1;
    atomic_store_explicit(&d->raw_snap, NULL, memory_order_relaxed);
    d->retired_maps = NULL;
    d->path = rpath;
    d->rec0 = 12;
    /* String atoms (lazy file slots + runtime-appended interns) live here,
     * off the per-thread buddy heap.  64 KB chunks. */
    d->arena = ray_arena_new(64 * 1024);
    if (!d->arena) { ray_sys_free(d); ray_sys_free(rpath); return NULL; }

    if (exists) {
        /* Mapped, not read: the records are reached through checkpoints
         * (the sparse record index above), from the index file when it is
         * valid, so opening reads only the index and the records after it. */
        uint64_t hino;
        int64_t hcount = dom_header_count(rpath, &hino);   /* before the map: see there */
        dom_event(RAY_SYM_DOMAIN_EV_HEADER, rpath);
        d->map = ray_vm_map_file_id(rpath, &d->map_size, &d->map_id);
        d->disk_id = d->map_id;
        if (d->map) dom_event(RAY_SYM_DOMAIN_EV_MAPPED, rpath);
        int64_t count = -1;
        const uint8_t* m = (const uint8_t*)d->map;
        if (m && d->map_size >= 12 && dom_rd32(m) == DOMAIN_STRL_MAGIC)
            count = dom_map_count(m, &d->map_id, hcount, hino);
        if (m && d->map_size >= DOM_Z_REC0 && dom_rd32(m) == DOMAIN_STRZ_MAGIC) {
            /* a compressed file: its symbol table (and the encoder's index,
             * for appends) is copied out of the header */
            d->z = (ray_fsst_table_t*)ray_sys_alloc(sizeof(ray_fsst_table_t));
            d->zix = (ray_fsst_index_t*)ray_sys_alloc(sizeof(ray_fsst_index_t));
            if (d->z && d->zix) {
                memcpy(d->z, m + 12, DOM_Z_TAB);
                ray_fsst_index_build(d->z, d->zix);
                d->rec0 = DOM_Z_REC0;
                count = dom_map_count(m, &d->map_id, hcount, hino);
            }
        }
        if (count < 0 || count > (int64_t)UINT32_MAX || !dom_index_image(d, count)) {
            dom_destroy(d);
            return NULL;
        }
        dom_dir_t* dir = count > 0 ? dom_dir_new(count, NULL) : NULL;
        if (count > 0 && !dir) { dom_destroy(d); return NULL; }
        atomic_store_explicit(&d->atoms, dir, memory_order_relaxed);
        atomic_store_explicit(&d->count, count, memory_order_relaxed);
        d->atoms_cap = dir ? dir->n << DOM_SLOT_LOG : 0;
        d->base_count = count;
        (void)dom_publish_raw_snap(d, false);
        d->disk_count = count;
        d->disk_size = d->map_size;
        d->disk_end = d->map_end;
        d->sync_count = count;
    }
    /* create && !exists: empty domain — vocabulary appears via intern
     * ("" seeded at position 0) and reaches disk on first flush. */

    /* Insert, unless another thread raced us to the same path — then keep
     * the winner (pointer equality must hold for one resolved path). */
    dom_lock();
    for (ray_sym_domain_t* e = g_domains; e; e = e->next) {
        if (dom_path_eq(e->path, d->path)) {
            e->rc++;
            dom_unlock();
            dom_destroy(d);
            return e;
        }
    }
    d->next = g_domains;
    g_domains = d;
    dom_unlock();
    return d;
}

ray_sym_domain_t* ray_sym_domain_open(const char* path) {
    return dom_open_impl(path, false);
}

ray_sym_domain_t* ray_sym_domain_open_or_create(const char* path) {
    return dom_open_impl(path, true);
}

ray_sym_domain_t* ray_sym_domain_create_import(const char* path, int64_t bytes) {
    if (!path) return NULL;
    ray_sym_domain_t* d = (ray_sym_domain_t*)ray_sys_alloc(sizeof(*d));
    if (!d) return NULL;
    memset(d, 0, sizeof(*d));
    d->kind = DOM_IMPORT;
    d->rc = 1;
    size_t pl = strlen(path);
    d->path = (char*)ray_sys_alloc(pl + 1);
    if (d->path) memcpy(d->path, path, pl + 1);
    if (d->path) d->imp = ray_symimp_create(path, &d->count, bytes);
    if (!d->imp) { ray_sys_free(d->path); ray_sys_free(d); return NULL; }
    return d;
}

bool ray_sym_domain_import_stats(ray_sym_domain_t* dom, struct ray_symimp_stats_s* out) {
    if (!dom || dom->kind != DOM_IMPORT) return false;
    ray_symimp_stats(dom->imp, out);
    return true;
}

struct ray_symimp_s* ray_sym_domain_import(ray_sym_domain_t* dom) {
    return dom && dom->kind == DOM_IMPORT ? dom->imp : NULL;
}

ray_sym_domain_t* ray_sym_domain_new(void) {
    ray_sym_domain_t* d = ray_sys_alloc(sizeof(*d));
    if (!d) return NULL;
    d->kind = DOM_FILE;
    d->rc = 1;
    d->rec0 = 12;
    atomic_store_explicit(&d->raw_snap, NULL, memory_order_relaxed);
    d->arena = ray_arena_new(64 * 1024);
    if (!d->arena) { ray_sys_free(d); return NULL; }
    return d;
}

void ray_sym_domain_set_text(ray_sym_domain_t* dom) {
    if (dom && !dom->immortal && !dom->path) dom->text = true;
}
bool ray_sym_domain_is_text(const ray_sym_domain_t* dom) {
    return dom && dom->text;
}

bool ray_sym_domain_nul_seen(ray_sym_domain_t* dom) {
    if (!dom) return false;
    if (dom->kind == DOM_RUNTIME) return ray_sym_nul_seen();
    return atomic_load_explicit(&dom->nul_seen, memory_order_acquire);
}

void ray_sym_domain_retain(ray_sym_domain_t* dom) {
    if (!dom || dom->immortal) return;
    dom_lock();
    dom->rc++;
    dom_unlock();
}

void ray_sym_domain_release(ray_sym_domain_t* dom) {
    if (!dom || dom->immortal) return;
    dom_lock();
    if (--dom->rc > 0) {
        dom_unlock();
        return;
    }
    /* Last ref: unlink the cache entry, then free outside the lock.
     * A subsequent open of the same path builds a fresh mapping. */
    ray_sym_domain_t** pp = &g_domains;
    while (*pp && *pp != dom) pp = &(*pp)->next;
    if (*pp) *pp = dom->next;
    /* The translation caches it takes part in go with it, on either side:
     * a cache is keyed by the domain pointer, which the next open may
     * hand out again. */
    dom_xlat_t* dead = NULL;
    for (dom_xlat_t** xp = &g_xlat; *xp;) {
        dom_xlat_t* x = *xp;
        if (x->src == dom || x->dst == dom) {
            *xp = x->next;
            g_xlat_bytes -= (size_t)x->cap * sizeof *x->ents;
            x->next = dead;
            dead = x;
        } else {
            xp = &x->next;
        }
    }
    dom_unlock();
    for (dom_xlat_t* x = dead; x;) {
        dom_xlat_t* nxt = x->next;
        ray_sys_free(x->ents);
        ray_sys_free(x);
        x = nxt;
    }
    dom_destroy(dom);
}

/* ---- resolution ------------------------------------------------------------ */

ray_t* ray_sym_domain_str(ray_sym_domain_t* dom, int64_t pos) {
    if (!dom) return NULL;
    if (dom->kind == DOM_RUNTIME) return ray_sym_str(pos);
    if (dom->kind == DOM_IMPORT) return NULL;

    /* Lock-free fast path: acquire the published count, then the directory,
     * then the chunk and the slot.  Appends release-publish the count after
     * the slot write; directory replacements are release-published before
     * the count bump, and an append retires the old directory (valid memory)
     * — a reader can never index a published position into memory that
     * lacks it.  An external extend frees the old directory instead: no
     * reader runs during a reopen (see the concurrency note at the top of
     * the file).  A NULL slot is an unmaterialized lazy file entry (or one
     * whose chunk this directory has not seen): fall to the lock-held
     * materialize. */
    int64_t count = atomic_load_explicit(&dom->count, memory_order_acquire);
    if (pos < 0 || pos >= count) return NULL;
    ray_t* a = dom_slot_get(atomic_load_explicit(&dom->atoms, memory_order_acquire), pos);
    if (a) return a;

    dom_lock();
    a = dom_atom_at_locked(dom, pos);
    dom_unlock();
    return a;
}

bool ray_sym_domain_raw_pin(ray_sym_domain_t* dom, ray_sym_domain_raw_t* out) {
    if (!dom || !out || dom->kind != DOM_FILE) return false;
    dom_raw_snap_t* snap = atomic_load_explicit(&dom->raw_snap, memory_order_acquire);
    if (!snap) return false;
    out->map = snap->map;
    out->ib = snap->blk->ib;
    out->count = snap->count;
    out->blk = snap->blk;
    out->dom = dom;
    out->z = dom->z;
    return true;
}

int64_t ray_sym_domain_strlen(ray_sym_domain_t* dom, int64_t pos) {
    if (!dom || pos < 0) return -1;
    ray_sym_domain_raw_t r;
    if (dom->kind == DOM_FILE && ray_sym_domain_raw_pin(dom, &r) && pos < r.count)
        return ray_sym_domain_raw_len(&r, pos);
    ray_t* s = ray_sym_domain_str(dom, pos);
    return s ? (int64_t)ray_str_len(s) : -1;
}

bool ray_sym_domain_ix_info(ray_sym_domain_t* dom, ray_sym_domain_ix_info_t* out) {
    if (!dom || !out || dom->kind != DOM_FILE) return false;
    dom_lock();
    out->from_index = dom->ix_used;
    out->lens_mapped = dom->blk && dom->blk->ib && !dom->blk->own_ib;
    out->covered = dom->ix_covered;
    dom_unlock();
    return true;
}

bool ray_sym_domain_raw_cold(const ray_sym_domain_raw_t* r) {
    const char* force = getenv("RAY_SYM_COLD");   /* tests: "1" cold, "0" resident */
    if (force && force[0] == '1') return r->ib != NULL;
    if (force && force[0] == '0') return false;
#if defined(__linux__)
    if (!r->ib || r->count < RAY_SYM_INDEX_STRIDE) return false;
    int64_t nb = (r->count - 1) / RAY_SYM_INDEX_STRIDE + 1;
    int64_t samples = nb < 64 ? nb : 64, cold = 0;
    for (int64_t i = 0; i < samples; i++) {
        int64_t k = samples > 1 ? i * (nb - 1) / (samples - 1) : 0;
        if (!ray_vm_resident(r->map + r->ib[k].off, 1)) cold++;
    }
    return cold * 8 > samples;   /* more than an eighth of the samples are not resident */
#else
    (void)r;
    return false;
#endif
}

void ray_sym_domain_raw_want(const ray_sym_domain_raw_t* r, int64_t n) {
    /* n rows name at most n entries: below an eighth of the dictionary
     * their faults read less than the whole file would */
    if (n < RAY_SYM_WANT_MIN || n < r->count / 8 || r->count < RAY_SYM_WANT_MIN || !r->dom ||
        r->dom->kind != DOM_FILE ||
        !atomic_load_explicit(&r->dom->preload_due, memory_order_relaxed)) return;
#if defined(__linux__)
    if (!ray_sym_domain_raw_cold(r)) return;   /* in the page cache already */
#else
    /* residency unknown: the broad reader takes the read (RAY_SYM_COLD as
     * on Linux) */
    const char* force = getenv("RAY_SYM_COLD");
    if (force && force[0] == '0') return;
#endif
    (void)dom_preload_due(r->dom);
}

/* The test override of residency (ray_sym_domain_raw_cold): 1 cold, 0
 * resident, -1 none. */
static int dom_cold_forced(void) {
    const char* force = getenv("RAY_SYM_COLD");
    if (force && force[0] == '1') return 1;
    if (force && force[0] == '0') return 0;
    return -1;
}

#if defined(__linux__)
/* More than an eighth of the probed blocks' first pages not resident; no
 * probed block counts as resident. */
static bool dom_probe_cold(const ray_sym_domain_raw_t* r, const int64_t* blk, int n) {
    int cold = 0;
    for (int i = 0; i < n; i++)
        if (!ray_vm_resident(r->map + r->ib[blk[i]].off, 1)) cold++;
    return n > 0 && cold * 8 > n;
}
#endif

/* Whether the named entries are mostly not in the page cache: the first
 * named block of each of 64 equal spans of the positions. */
static bool dom_nr_cold(const ray_sym_domain_raw_t* r, const dom_nr_set_t* s) {
    int f = dom_cold_forced();
    if (f >= 0) return f == 1;
#if defined(__linux__)
    const int64_t nb = (r->count - 1) / RAY_SYM_INDEX_STRIDE + 1;
    int64_t blk[64];
    int n = 0;
    for (int i = 0; i < 64; i++) {
        int64_t k = dom_nr_next(r, s, (int64_t)i * nb / 64, nb);
        if (k < nb && (n == 0 || blk[n - 1] != k)) blk[n++] = k;
    }
    // cppcheck-suppress uninitvar // the loop above fills every slot the count passed with it reads; with a zero count nothing is read
    return dom_probe_cold(r, blk, n);
#else
    (void)r; (void)s;
    return false;
#endif
}

bool ray_sym_domain_raw_cold_rows(const ray_sym_domain_raw_t* r, const ray_t* v,
                                  const int64_t* rows, int64_t nrows) {
    int f = dom_cold_forced();
    if (f >= 0) return f == 1 && r->ib != NULL;
#if defined(__linux__)
    if (!r->ib || !v || !RAY_IS_SYM(v->type) || nrows <= 0) return false;
    const void* data = ray_data((ray_t*)v);
    int64_t blk[64];
    int n = 0;
    for (int i = 0; i < 64; i++) {
        int64_t j = nrows > 1 ? (int64_t)i * (nrows - 1) / 63 : 0;
        int64_t c = ray_read_sym(data, rows ? rows[j] : j, v->type, v->attrs);
        if ((uint64_t)c < (uint64_t)r->count) blk[n++] = c / RAY_SYM_INDEX_STRIDE;
    }
    // cppcheck-suppress uninitvar // the loop above fills every slot the count passed with it reads; with a zero count nothing is read
    return dom_probe_cold(r, blk, n);
#else
    (void)v; (void)rows; (void)nrows;
    return false;
#endif
}

void ray_sym_domain_raw_want_blind(const ray_sym_domain_raw_t* r, int64_t n) {
#if defined(__linux__)
    (void)r; (void)n;   /* residency is asked: the named reads decide */
#else
    ray_sym_domain_raw_want(r, n);
#endif
}

/* The entries s names. */
static int64_t dom_nr_count(const ray_sym_domain_raw_t* r, const dom_nr_set_t* s) {
    int64_t used = 0;
    for (int64_t i = 0; i < r->count && i < s->n; i++)
        used += s->lut ? s->lut[i] == s->val : (int64_t)((s->bits[i >> 6] >> (i & 63)) & 1);
    return used;
}

/* Reads the pages of the entries s names (domain.c, "reading the named
 * entries"); the public entry points below. */
static void dom_want_named(const ray_sym_domain_raw_t* r, const dom_nr_set_t* s) {
#if !defined(RAY_OS_WINDOWS) && !defined(RAY_OS_WASM)
    int mode = dom_preload_mode();
    if (mode == 0) return;   /* RAY_SYM_PRELOAD=0: no read ahead, the reader faults them */
    ray_sym_domain_t* d = r->dom;
    dom_lock();   /* an append may remap the file */
    size_t size = d->map_size;
    dom_unlock();
    /* the named entries mostly in the page cache already (a warm reader
     * of one column of a file most of which is cold): nothing to read;
     * where residency cannot be asked, a broad reader's whole read */
    if (!dom_nr_cold(r, s)) {
#if !defined(__linux__)
        ray_sym_domain_raw_want_blind(r, dom_nr_count(r, s));
#endif
        return;
    }
    uint64_t bytes = 0;
    int64_t np = dom_nr_pieces(r, s, NULL, &bytes);
    if (np == 0) return;
    /* most of the file: its whole read when due (and the memory rule lets
     * it), which serves the later readers of its other entries too */
    if (bytes / 3 >= size / 4 && dom_preload_due(d) == 1) return;
    /* Read ahead, the pages must still be in the page cache when the
     * reader gets to them: not past half the memory the heap leaves.  On a
     * 2 GB box a like over a 2 GB dictionary otherwise read it twice (the
     * pages read ahead evicted again before the sweep reached them): there
     * the reader's own order and read-ahead take them.  The memory left is
     * the RAM limit's, or the anonymous watermark's when that is less: an
     * instance of several on one box (-m) has its share, not the box.
     * RAY_SYM_PRELOAD=1 reads them whatever the memory left. */
    int64_t lim = ray_sys_ram_limit();
    if (mode < 0 && lim > 0) {
        int64_t committed = ray_heap_anon_committed();
        int64_t wm = ray_heap_anon_watermark();
        int64_t room = lim - committed;
        if (wm > 0 && wm - committed < room) room = wm - committed;
        if ((int64_t)bytes > room / 2) return;
    }
    bool trace = ray_env_flag("RAY_SYM_TRACE");
    int64_t t0 = trace ? ray_profile_now_ns() : 0;
    dom_nr_piece_t* pc = (dom_nr_piece_t*)ray_sys_alloc((size_t)np * sizeof(*pc));
    if (!pc) return;   /* the reader faults them */
    (void)dom_nr_pieces(r, s, pc, &bytes);
    int fd = open(d->path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { ray_sys_free(pc); return; }
#if defined(__linux__)
    /* the pieces are the pages wanted, read as they are: a piece longer
     * than the device's read-ahead window otherwise starts a sequential
     * read-ahead that runs up to a window past its end, into the entries
     * the named read exists to leave cold (2 MB past it on a 2 MB window) */
    (void)posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
#endif
    dom_event(RAY_SYM_DOMAIN_EV_NAMED, d->path);
    dom_nr_ctx_t x = { .fd = fd, .map = r->map, .pc = pc };
    atomic_init(&x.bytes, 0);
    ray_pool_t* pool = ray_pool_get();
    if (ray_pool_par_dispatch_ok(pool, np, 2)) {
        /* consecutive pieces a task, a few tasks a worker */
        int64_t nt = (int64_t)ray_pool_total_workers(pool) * 4;
        if (nt > np) nt = np;
        x.nt = nt; x.np = np;
        ray_pool_dispatch_n(pool, dom_nr_task_fn, &x, (uint32_t)nt);
    } else {
        dom_nr_fn(&x, 0, 0, np);
    }
    close(fd);
    ray_sys_free(pc);
    if (trace) {
        int64_t used = dom_nr_count(r, s);
        ray_esc_fprintf(stderr, "sym read %s: %lld of %lld entries, %lld pieces, %llu B of %zu B, read %llu B in %.2f s\n",
                d->path, (long long)used, (long long)r->count, (long long)np, (unsigned long long)bytes, size,
                (unsigned long long)atomic_load_explicit(&x.bytes, memory_order_relaxed),
                (double)(ray_profile_now_ns() - t0) / 1e9);
    }
#else
    (void)r; (void)s;
#endif
}

/* Whether a reader's named entries may be worth reading ahead: a FILE
 * dictionary past the smallest file read whole (dom_want_named then asks
 * whether they are in the page cache). */
static bool dom_want_file(const ray_sym_domain_raw_t* r) {
    ray_sym_domain_t* d = r->dom;
    if (!r->ib || r->count <= 0 || !d || d->kind != DOM_FILE) return false;
    dom_lock();
    size_t size = d->map_size;
    dom_unlock();
    return size >= DOM_PL_MIN;
}

void ray_sym_domain_raw_want_marked(const ray_sym_domain_raw_t* r, const uint64_t* bits, int64_t n) {
    if (!bits || n <= 0 || !dom_want_file(r)) return;
    dom_nr_set_t s = { .bits = bits, .n = n };
    dom_want_named(r, &s);
}

void ray_sym_domain_raw_want_lut(const ray_sym_domain_raw_t* r, const uint8_t* lut, uint8_t val,
                                 int64_t n) {
    if (!lut || n <= 0 || !dom_want_file(r)) return;
    dom_nr_set_t s = { .lut = lut, .val = val, .n = n };
    dom_want_named(r, &s);
}

typedef struct {
    const void* data;
    int8_t      type;
    uint8_t     attrs;
    int64_t     count;
    uint64_t*   bits;
} dom_mark_ctx_t;

static void dom_mark_fn(void* raw, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    const dom_mark_ctx_t* x = (const dom_mark_ctx_t*)raw;
    for (int64_t i = lo; i < hi; i++) {
        int64_t c = ray_read_sym(x->data, i, x->type, x->attrs);
        if ((uint64_t)c >= (uint64_t)x->count) continue;   /* appended: not in the file */
        uint64_t* w = &x->bits[c >> 6];
        uint64_t b = (uint64_t)1 << (c & 63);
        if (!(__atomic_load_n(w, __ATOMIC_RELAXED) & b)) __atomic_fetch_or(w, b, __ATOMIC_RELAXED);
    }
}

void ray_sym_domain_raw_want_vec(const ray_sym_domain_raw_t* r, const ray_t* v) {
    if (!v || !RAY_IS_SYM(v->type) || v->len < RAY_SYM_WANT_MIN || !dom_want_file(r)) return;
    if (!ray_sym_domain_raw_cold_rows(r, v, NULL, v->len)) {
        ray_sym_domain_raw_want_blind(r, v->len);   /* residency unknown off Linux */
        return;
    }
    int64_t words = (r->count + 63) >> 6;
    uint64_t* bits = (uint64_t*)ray_sys_alloc((size_t)words * sizeof(uint64_t));
    if (!bits) return;
    memset(bits, 0, (size_t)words * sizeof(uint64_t));
    dom_mark_ctx_t x = { ray_data((ray_t*)v), v->type, v->attrs, r->count, bits };
    ray_pool_t* pool = ray_pool_get();
    if (ray_pool_par_dispatch_ok(pool, v->len, RAY_PARALLEL_THRESHOLD))
        ray_pool_dispatch(pool, dom_mark_fn, &x, v->len);
    else
        dom_mark_fn(&x, 0, 0, v->len);
    /* a cancel skipped some rows: their entries are left to the reader */
    dom_nr_set_t s = { .bits = bits, .n = r->count };
    dom_want_named(r, &s);
    ray_sys_free(bits);
}

void ray_sym_domain_raw_unpin(ray_sym_domain_t* dom) {
    (void)dom;   /* the snapshot outlives its readers by contract: no pin
                  * across a reopen (domain.h, ray_sym_domain_raw_pin) */
}
/* Empty-vocabulary FILE domains get a distinct non-NULL LUT so callers
 * can branch on NULL == "runtime domain, ids pass through".  Never
 * indexed: every position is out of range when count == 0. */
static const int64_t g_empty_lut[1] = { -1 };

const int64_t* ray_sym_domain_runtime_lut_built(ray_sym_domain_t* dom) {
    if (!dom || dom->kind != DOM_FILE) return NULL;
    return atomic_load_explicit(&dom->runtime_lut, memory_order_acquire);
}

const int64_t* ray_sym_domain_runtime_lut(ray_sym_domain_t* dom) {
    if (!dom || dom->kind == DOM_RUNTIME) return NULL;
    /* never asked for: an import's columns are read back through the
     * file domain, after the import dictionary is gone */
    if (dom->kind == DOM_IMPORT) return NULL;

    int64_t* lut = atomic_load_explicit(&dom->runtime_lut, memory_order_acquire);
    if (lut) return lut;
    if (atomic_load_explicit(&dom->count, memory_order_acquire) == 0)
        return g_empty_lut;

    dom_lock();
    lut = atomic_load_explicit(&dom->runtime_lut, memory_order_relaxed);
    if (!lut) {
        int64_t count = atomic_load_explicit(&dom->count, memory_order_relaxed);
        lut = (int64_t*)ray_sys_alloc((size_t)count * sizeof(int64_t));
        if (!lut) { dom_unlock(); return NULL; }
        /* THE sanctioned interning of a file vocabulary into the global
         * table: one sequential pass over the VOCABULARY (never the
         * rows), straight from the records — no domain atom is made for
         * it.  Kernels that hand ids to ray_pool_dispatch workers
         * request this LUT during sequential setup, so their workers
         * only read it; a pmap worker's call may build it here (any
         * thread may intern, #2630). */
        size_t off = dom->rec0;
        for (int64_t i = 0; i < count; i++) {
            const char* p = NULL;
            size_t l = 0;
            if (!dom_next_locked(dom, i, &off, &p, &l)) {
                ray_sys_free(lut); dom_unlock(); return NULL;
            }
            /* the file's names as written: one with a NUL byte, from
             * before table/sym.h refused new ones, enters too */
            lut[i] = ray_sym_intern_stored(p, l);
            if (lut[i] < 0) {
                /* 7a-review hardening: never publish a LUT carrying -1
                 * intern failures — a silent -1 makes cross-domain keys
                 * spuriously equal.  Loud NULL instead. */
                ray_sys_free(lut);
                dom_unlock();
                return NULL;
            }
        }
        atomic_store_explicit(&dom->runtime_lut, lut, memory_order_release);
    }
    dom_unlock();
    return lut;
}

/* The runtime id of the string at FILE position `pos` (0 <= pos < count): its
 * bytes from the mapping (`raw`, when pinned and the position is the
 * file's) or from its atom, interned (any thread may intern, #2630).
 * -1: the position names no string; -2: the intern failed (out of memory). */
static int64_t dom_runtime_id_one(ray_sym_domain_t* dom, const ray_sym_domain_raw_t* raw,
                                  int64_t pos) {
    const char* p = NULL;
    size_t l = 0;
    if (raw && pos < raw->count) {
        p = ray_sym_domain_raw_str(raw, pos, &l);
    } else {
        ray_t* a = ray_sym_domain_str(dom, pos);
        if (a) { p = ray_str_ptr(a); l = ray_str_len(a); }
    }
    if (!p) return -1;
    int64_t id = ray_sym_intern(p, l);
    return id < 0 ? -2 : id;
}

/* n more cells of FILE domain `dom` (count entries) about to be resolved
 * one at a time, without its LUT: true when the cells resolved since the
 * LUT was last dropped (or never built), before these, reach a
 * RAY_SYM_ASK_PART of the vocabulary, and the LUT is built instead (it
 * costs about what that many cells did).  So one operation pays for its
 * own cells only, however many there are, and repeated operations on a few
 * cells of a large vocabulary cost at most about one build more than
 * building it first.  One count for every thread: pool workers' cells
 * (pmap's calls) add to it as the calling thread's do, and which of them
 * passes the mark first and builds the LUT (under the lock) is a matter of
 * timing, which no answer depends on. */
static bool dom_rt_ask(ray_sym_domain_t* dom, int64_t n, int64_t count) {
    return atomic_fetch_add_explicit(&dom->rt_asks, n, memory_order_relaxed) >= count / RAY_SYM_ASK_PART;
}

int64_t ray_sym_domain_runtime_id(ray_sym_domain_t* dom, int64_t pos) {
    if (!dom || dom->kind == DOM_RUNTIME) return pos;
    if (dom->kind == DOM_IMPORT) return -1;
    int64_t count = atomic_load_explicit(&dom->count, memory_order_acquire);
    if (pos < 0 || pos >= count) return -1;
    const int64_t* lut = atomic_load_explicit(&dom->runtime_lut, memory_order_acquire);
    if (!lut && (count <= RAY_SYM_LUT_SMALL || dom_rt_ask(dom, 1, count)))
        lut = ray_sym_domain_runtime_lut(dom);   /* NULL on OOM: the one lookup */
    if (lut) return lut[pos];
    ray_sym_domain_raw_t raw;
    bool pinned = ray_sym_domain_raw_pin(dom, &raw);
    int64_t id = dom_runtime_id_one(dom, pinned ? &raw : NULL, pos);
    return id < 0 ? -1 : id;
}

/* ray_sym_domain_runtime_ids; `lut_ok`: the cells may build the LUT
 * (ray_sym_domain_runtime_ids_rows: they never do, nor count towards it). */
static bool dom_runtime_ids(ray_sym_domain_t* dom, const void* cells, uint8_t attrs,
                            int64_t n, int64_t* out, int64_t* bad, bool lut_ok) {
    if (bad) *bad = -1;
    if (!dom || dom->kind == DOM_RUNTIME) {
        for (int64_t i = 0; i < n; i++) out[i] = ray_read_sym(cells, i, RAY_SYM, attrs);
        return true;
    }
    if (dom->kind == DOM_IMPORT) {
        for (int64_t i = 0; i < n; i++) out[i] = -1;
        if (bad && n > 0) *bad = 0;
        return true;
    }
    int64_t count = atomic_load_explicit(&dom->count, memory_order_acquire);
    const int64_t* lut = atomic_load_explicit(&dom->runtime_lut, memory_order_acquire);
    if (lut_ok && !lut && n > 0 &&
        (n >= count / 2 || count <= RAY_SYM_LUT_SMALL || dom_rt_ask(dom, n, count)) &&
        !(lut = ray_sym_domain_runtime_lut(dom)))
        return false;
    if (lut) {
        for (int64_t i = 0; i < n; i++) {
            int64_t p = ray_read_sym(cells, i, RAY_SYM, attrs);
            if (RAY_LIKELY(p >= 0 && p < count)) { out[i] = lut[p]; continue; }
            out[i] = -1;
            if (bad && *bad < 0) *bad = i;
        }
        return true;
    }
    /* A few cells of a large vocabulary: each one's string interned, a
     * repeat of a recent position answered from a small memo. */
    ray_sym_domain_raw_t raw;
    bool pinned = ray_sym_domain_raw_pin(dom, &raw);
    enum { MEMO = 256 };
    int64_t memo_pos[MEMO], memo_id[MEMO];
    for (int i = 0; i < MEMO; i++) memo_pos[i] = -1;
    for (int64_t i = 0; i < n; i++) {
        int64_t p = ray_read_sym(cells, i, RAY_SYM, attrs);
        if (p < 0 || p >= count) {
            out[i] = -1;
            if (bad && *bad < 0) *bad = i;
            continue;
        }
        int m = (int)(p & (MEMO - 1));
        if (memo_pos[m] == p) { out[i] = memo_id[m]; continue; }
        int64_t id = dom_runtime_id_one(dom, pinned ? &raw : NULL, p);
        if (id == -2) return false;
        memo_pos[m] = p;
        memo_id[m] = id;
        out[i] = id;
    }
    return true;
}

bool ray_sym_domain_runtime_ids(ray_sym_domain_t* dom, const void* cells, uint8_t attrs,
                                int64_t n, int64_t* out, int64_t* bad) {
    return dom_runtime_ids(dom, cells, attrs, n, out, bad, true);
}

bool ray_sym_domain_runtime_ids_rows(ray_sym_domain_t* dom, const void* cells, uint8_t attrs,
                                     int64_t n, int64_t* out) {
    return dom_runtime_ids(dom, cells, attrs, n, out, NULL, false);
}

bool ray_sym_domain_find_ready(ray_sym_domain_t* dom) {
    if (!dom || dom->kind == DOM_RUNTIME) return true;
    if (dom->kind != DOM_FILE) return false;
    dom_lock();
    bool built = dom->buckets != NULL;
    dom_unlock();
    return built;
}

/* (Re)build the reverse index over every published entry.  Called under
 * the lock.  `extra` reserves headroom for entries about to be added. */
static bool dom_build_index_locked(ray_sym_domain_t* d, int64_t extra) {
    int64_t count = atomic_load_explicit(&d->count, memory_order_relaxed);
    uint64_t need = (uint64_t)count + (uint64_t)extra;
    uint64_t cap = 16;
    while ((double)need > 0.7 * (double)cap) {
        if (cap > (UINT64_MAX >> 1)) return false;
        cap <<= 1;
    }
    uint64_t* buckets = (uint64_t*)ray_sys_alloc((size_t)((size_t)cap) * (sizeof(uint64_t)));
    if (!buckets) return false;

    uint64_t mask = cap - 1;
    if (d->buckets) {
        /* Growth: the old table covers every published entry and carries
         * the hashes — re-slot its entries, no string hashing. */
        uint64_t old_cap = d->bucket_mask + 1;
        for (uint64_t i = 0; i < old_cap; i++) {
            uint64_t e = d->buckets[i];
            if (e == 0) continue;
            uint64_t slot = (uint32_t)(e >> 32) & mask;
            while (buckets[slot] != 0) slot = (slot + 1) & mask;
            buckets[slot] = e;
        }
    } else {
        /* One pass over the records, hashed where they lie: no atom. */
        size_t off = d->rec0;
        for (int64_t i = 0; i < count; i++) {
            const char* p = NULL;
            size_t l = 0;
            if (!dom_next_locked(d, i, &off, &p, &l)) { ray_sys_free(buckets); return false; }
            uint32_t h = (uint32_t)ray_hash_bytes(p, l);
            uint64_t slot = h & mask;
            while (buckets[slot] != 0) slot = (slot + 1) & mask;
            buckets[slot] = ((uint64_t)h << 32) | ((uint64_t)(uint32_t)i + 1);
        }
    }
    /* A batch intern may be probing a snapshot of the old table outside
     * the lock (see ray_sym_domain_intern_batch). */
    if (d->buckets && !dom_drop_buckets_locked(d, d->buckets)) {
        ray_sys_free(buckets);
        return false;
    }
    d->buckets = buckets;
    d->bucket_mask = mask;
    return true;
}

/* Probe the reverse index.  Called under the lock with buckets built. */
static int64_t dom_probe_locked(ray_sym_domain_t* d, uint32_t h,
                                const char* str, size_t len) {
    uint64_t mask = d->bucket_mask;
    uint64_t slot = h & mask;
    while (d->buckets[slot] != 0) {
        uint64_t e = d->buckets[slot];
        if ((uint32_t)(e >> 32) == h) {
            int64_t pos = (int64_t)(uint32_t)e - 1;
            size_t l = 0;
            const char* p = dom_bytes_locked(d, pos, &l);
            if (p && l == len && (len == 0 || memcmp(p, str, len) == 0))
                return pos;
        }
        slot = (slot + 1) & mask;
    }
    return -1;
}

int64_t ray_sym_domain_find(ray_sym_domain_t* dom, const char* str, size_t len) {
    if (!dom || !str) return -1;
    if (dom->kind == DOM_RUNTIME) return ray_sym_find(str, len);
    if (dom->kind == DOM_IMPORT) return -1;

    if (atomic_load_explicit(&dom->count, memory_order_acquire) == 0)
        return -1;

    dom_lock();
    /* Sym ID 0 is reserved for the empty string (sym.c reserves it at init) and
     * a FILE domain's positions are written in id order, so position 0 is "".
     * VERIFY it — materialising ONLY atom 0, no full index build — rather than
     * assume, then short-circuit `<> ''` / `= ''` in O(1) instead of building the
     * whole reverse index just to locate "".  Falls through to the normal find if
     * a symfile was ever written some other way (then "" is found by probe). */
    if (len == 0) {
        ray_t* a0 = dom_atom_at_locked(dom, 0);
        if (a0 && ray_str_len(a0) == 0) { dom_unlock(); return 0; }
    }
    if (!dom->buckets && !dom_build_index_locked(dom, 0)) {
        dom_unlock();
        return -1;
    }
    uint32_t h = (uint32_t)ray_hash_bytes(str, len);
    int64_t found = dom_probe_locked(dom, h, str, len);
    dom_unlock();
    return found;
}

/* One pass over the records of d's mapped file (every entry d holds while
 * it has no reverse index) for the n strings (out[k] = -1 on entry, set to
 * a position when found): a block of the record index whose lengths match
 * none of the strings left is passed over without reading its records,
 * and the pass ends once every string is found.  What it does counts to
 * d->scan_seen, in records the index build would read: a record read
 * counts once for each string it is compared with (once at least), a
 * block passed over a sixteenth a record for each distinct length its
 * lengths were tested against.  The pass gives up once the
 * count reaches d's entry count (one build's worth): 1 done, -1 given up
 * (the caller builds the index), 0 out of memory (a compressed entry's
 * decode).  Under the lock. */
static int dom_scan_few_locked(ray_sym_domain_t* d, int64_t n, const char* const* strs,
                               const size_t* lens, int64_t* out) {
    int64_t left = n, cost = 0, passed = 0;
    const int64_t budget = d->base_count - d->scan_seen;
    const dom_ixb_t* ib = d->blk->ib;
    int64_t base = d->base_count;
    /* the distinct lengths of the strings left (a long one is told by the
     * escape alone): what a block's lengths are tested against */
    uint16_t tl[RAY_SYM_FIND_FEW];
    int64_t nt = 0, tl_left = -1;
    int rc = 1;
    for (int64_t k = 0; k * DOM_IX_STRIDE < base && left; k++) {
        if (cost + (passed >> 4) >= budget) { rc = -1; break; }
        if (tl_left != left) {
            nt = 0;
            for (int64_t q = 0; q < n; q++) {
                if (out[q] >= 0 || lens[q] >= DOM_LEN_LONG) continue;
                int64_t t = 0;
                while (t < nt && tl[t] != (uint16_t)lens[q]) t++;
                if (t == nt) tl[nt++] = (uint16_t)lens[q];
            }
            tl_left = left;
        }
        int64_t lo = k * DOM_IX_STRIDE;
        int64_t hi = lo + DOM_IX_STRIDE < base ? lo + DOM_IX_STRIDE : base;
        const uint16_t* bl = ib[k].len;
        int any = 0;
        for (int j = 0; j < (int)DOM_IX_STRIDE; j++) any |= bl[j] == DOM_LEN_LONG;
        for (int64_t t = 0; t < nt && !any; t++)
            for (int j = 0; j < (int)DOM_IX_STRIDE; j++) any |= bl[j] == tl[t];
        if (!any) { passed += (hi - lo) * (nt ? nt : 1); continue; }
        const uint8_t* p = (const uint8_t*)d->map + ib[k].off;
        for (int64_t j = lo; j < hi && left; j++) {
            uint32_t rl = dom_rd32(p);
            const uint8_t* rec = p + 4;
            p = rec + rl;
            size_t dl = d->z ? dom_z_len(d->z, ib, j, rec, rl) : (size_t)rl;
            const uint8_t* bytes = NULL;
            int64_t cmp = 0;
            for (int64_t q = 0; q < n; q++) {
                if (out[q] >= 0 || lens[q] != dl) continue;
                cmp++;
                if (!bytes && !(bytes = d->z ? dom_z_decode_locked(d, rec, rl, dl) : rec))
                    return 0;
                if (dl == 0 || memcmp(bytes, strs[q], dl) == 0) { out[q] = j; left--; }
            }
            cost += cmp ? cmp : 1;
        }
    }
    d->scan_seen += cost + (passed >> 4);
    return rc;
}

/* The strings of DOM_FIND_MEMO_LEN bytes at most a domain's lookups of a
 * few strings found or missed last (struct ray_sym_domain_s.find_memo). */
#define DOM_FIND_MEMO     16
#define DOM_FIND_MEMO_LEN 48
typedef struct dom_find_memo_s {
    uint32_t hash;
    uint16_t len;
    bool     used;
    int64_t  pos;      /* -1: absent while the domain held `count` entries */
    int64_t  count;
    char     str[DOM_FIND_MEMO_LEN];
} dom_find_memo_t;

static int64_t dom_find_memo_get_locked(ray_sym_domain_t* d, uint32_t h, const char* str,
                                        size_t len, int64_t count) {
    for (int k = 0; d->find_memo && k < DOM_FIND_MEMO; k++) {
        const dom_find_memo_t* m = &d->find_memo[k];
        if (!m->used || m->hash != h || m->len != len || memcmp(m->str, str, len) != 0) continue;
        if (m->pos >= 0) return m->pos;
        return m->count == count ? -1 : -2;
    }
    return -2;
}

static void dom_find_memo_put_locked(ray_sym_domain_t* d, uint32_t h, const char* str,
                                     size_t len, int64_t pos, int64_t count) {
    if (len > DOM_FIND_MEMO_LEN) return;
    if (!d->find_memo) {
        d->find_memo = (dom_find_memo_t*)ray_sys_alloc(DOM_FIND_MEMO * sizeof(dom_find_memo_t));
        if (!d->find_memo) return;
        memset(d->find_memo, 0, DOM_FIND_MEMO * sizeof(dom_find_memo_t));
    }
    dom_find_memo_t* m = NULL;
    for (int k = 0; k < DOM_FIND_MEMO && !m; k++) {
        dom_find_memo_t* e = &d->find_memo[k];
        if (e->used && e->hash == h && e->len == len && memcmp(e->str, str, len) == 0) m = e;
    }
    if (!m) m = &d->find_memo[d->find_memo_next++ % DOM_FIND_MEMO];
    m->hash = h; m->len = (uint16_t)len; m->used = true; m->pos = pos; m->count = count;
    memcpy(m->str, str, len);
}

static bool dom_find_few_locked(ray_sym_domain_t* dom, int64_t n, const char* const* strs,
                                const size_t* lens, int64_t* out, int64_t count);

bool ray_sym_domain_find_few(ray_sym_domain_t* dom, int64_t n, const char* const* strs,
                             const size_t* lens, int64_t* out) {
    for (int64_t q = 0; q < n; q++) out[q] = -1;
    if (!dom || n <= 0) return true;
    if (dom->kind == DOM_RUNTIME) {
        for (int64_t q = 0; q < n; q++) out[q] = strs[q] ? ray_sym_find(strs[q], lens[q]) : -1;
        return true;
    }
    if (dom->kind == DOM_IMPORT) return true;
    int64_t count = atomic_load_explicit(&dom->count, memory_order_acquire);
    if (count == 0) return true;
    if (n > RAY_SYM_FIND_FEW) {
        dom_lock();
        bool ok = dom_find_few_locked(dom, n, strs, lens, out, count);
        dom_unlock();
        return ok;
    }
    /* the strings a lookup found or missed lately answer at once; the rest
     * are looked up and remembered */
    const char* left[RAY_SYM_FIND_FEW];
    uint32_t hs[RAY_SYM_FIND_FEW];
    int64_t m = 0;
    dom_lock();
    for (int64_t q = 0; q < n; q++) {
        left[q] = NULL;
        if (!strs[q]) continue;
        hs[q] = (uint32_t)ray_hash_bytes(strs[q], lens[q]);
        int64_t p = dom_find_memo_get_locked(dom, hs[q], strs[q], lens[q], count);
        if (p >= -1) { out[q] = p; continue; }
        left[q] = strs[q];
        m++;
    }
    bool ok = m == 0 || dom_find_few_locked(dom, n, left, lens, out, count);
    for (int64_t q = 0; ok && m && q < n; q++)
        if (left[q]) dom_find_memo_put_locked(dom, hs[q], left[q], lens[q], out[q], count);
    dom_unlock();
    return ok;
}

/* ray_sym_domain_find_few's lookup of the strings not NULL in strs, under
 * the lock: out[q] is set for each of them. */
static bool dom_find_few_locked(ray_sym_domain_t* dom, int64_t n, const char* const* strs,
                                const size_t* lens, int64_t* out, int64_t count) {
    /* Without the reverse index every entry is a record of the mapped
     * file: an append builds the index first, and an extend maps the
     * grown file whole. */
    if (!dom->buckets && n <= RAY_SYM_FIND_FEW &&
        dom->scan_seen < count) {
        const char* sv[RAY_SYM_FIND_FEW] = { 0 };
        size_t lv[RAY_SYM_FIND_FEW] = { 0 };
        int64_t m = 0, at[RAY_SYM_FIND_FEW], pos[RAY_SYM_FIND_FEW];
        for (int64_t q = 0; q < n; q++)
            if (strs[q]) { sv[m] = strs[q]; lv[m] = lens[q]; pos[m] = -1; at[m++] = q; }
        int rc = dom_scan_few_locked(dom, m, sv, lv, pos);
        if (rc == 0) return false;
        if (rc > 0) {
            for (int64_t i = 0; i < m; i++) out[at[i]] = pos[i];
            return true;
        }
        /* the passes have done a build's worth: the index answers */
    }
    if (!dom->buckets && !dom_build_index_locked(dom, 0)) return false;
    for (int64_t q = 0; q < n; q++)
        if (strs[q])
            out[q] = dom_probe_locked(dom, (uint32_t)ray_hash_bytes(strs[q], lens[q]),
                                      strs[q], lens[q]);
    return true;
}

int64_t ray_sym_domain_find_one(ray_sym_domain_t* dom, const char* str, size_t len) {
    int64_t pos = -1;
    return str && ray_sym_domain_find_few(dom, 1, &str, &len, &pos) ? pos : -1;
}

/* ---- translation cache (ray_sym_domain_xlat) ------------------------------ */

/* Bytes every translation cache together may hold: a sixteenth of the anon
 * watermark, the RAM the heap keeps under (64 MB on a 2 GB box, 3 GB at
 * 64 GB), 256 MB where RAM is unknown.  A cache that cannot grow within it
 * keeps answering for what it holds; the rest of a call is memoized in a
 * table of its own, freed with the call. */
static size_t dom_xlat_bound(void) {
    if (g_xlat_bound_override) return g_xlat_bound_override;
    int64_t wm = ray_heap_anon_watermark();
    return wm > 0 ? (size_t)(wm / 16) : (size_t)256 << 20;
}

void ray_sym_domain_test_xlat_bound(size_t bytes) { g_xlat_bound_override = bytes; }
size_t ray_sym_domain_test_xlat_bytes(void) { return g_xlat_bytes; }

static inline dom_xlat_ent_t* dom_xlat_slot(dom_xlat_t* x, int64_t id) {
    uint64_t mask = x->cap - 1;
    uint64_t s = ray_hash_i64(id) & mask;
    while (x->ents[s].id != -1 && x->ents[s].id != (int32_t)id) s = (s + 1) & mask;
    return &x->ents[s];
}

/* Doubles x's table (1024 slots from none), re-slotting every entry; a
 * shared cache (`bound` > 0) only while all of them stay under `bound`.
 * Under g_dom_lock.  False, the cache unchanged, when it may not or OOM. */
static bool dom_xlat_grow_locked(dom_xlat_t* x, size_t bound) {
    uint64_t cap = x->cap ? x->cap * 2 : 1024;
    size_t bytes = (size_t)cap * sizeof(dom_xlat_ent_t);
    if (bound && g_xlat_bytes + bytes > bound) return false;
    dom_xlat_ent_t* ents = (dom_xlat_ent_t*)ray_sys_alloc(bytes);
    if (!ents) return false;
    for (uint64_t i = 0; i < cap; i++) ents[i].id = -1;
    uint64_t mask = cap - 1;
    for (uint64_t i = 0; i < x->cap; i++) {
        dom_xlat_ent_t e = x->ents[i];
        if (e.id == -1) continue;
        uint64_t s = ray_hash_i64(e.id) & mask;
        while (ents[s].id != -1) s = (s + 1) & mask;
        ents[s] = e;
    }
    if (bound) g_xlat_bytes += bytes - (size_t)x->cap * sizeof *ents;
    ray_sys_free(x->ents);
    x->ents = ents;
    x->cap = cap;
    return true;
}

/* Keeps id -> p (both within int32) in x if there is room under the load
 * bound.  Under g_dom_lock.  False when not. */
static bool dom_xlat_keep_locked(dom_xlat_t* x, int64_t id, int64_t p, size_t bound) {
    if (x->n * 2 >= x->cap && !dom_xlat_grow_locked(x, bound)) return false;
    dom_xlat_ent_t* e = dom_xlat_slot(x, id);
    e->id = (int32_t)id;
    e->pos = (int32_t)p;
    x->n++;
    if (p == -1) x->neg++;
    return true;
}

/* Drops the absent (-1) entries in place -- dst grew, the strings may be
 * there now: each removal shifts the rest of its probe run back (nothing
 * allocated, nothing copied out).  Under g_dom_lock. */
static void dom_xlat_drop_absent_locked(dom_xlat_t* x) {
    if (!x->neg) return;
    uint64_t mask = x->cap - 1;
    for (uint64_t i = 0; i < x->cap;) {
        if (x->ents[i].id == -1 || x->ents[i].pos != -1) { i++; continue; }
        /* backward-shift deletion: an entry whose home slot lies in
         * (hole, slot] stays, the first that does not fills the hole */
        uint64_t hole = i;
        for (uint64_t j = (i + 1) & mask; x->ents[j].id != -1; j = (j + 1) & mask) {
            uint64_t home = ray_hash_i64(x->ents[j].id) & mask;
            bool stays = hole <= j ? (hole < home && home <= j) : (hole < home || home <= j);
            if (stays) continue;
            x->ents[hole] = x->ents[j];
            hole = j;
        }
        x->ents[hole].id = -1;
        x->n--;
        /* slot i holds a moved entry now (or is empty): look at it again */
    }
    x->neg = 0;
}

/* The pair's cache, made on first use with dst_count = `dst_count` and no
 * table (the first keep makes one).  Under g_dom_lock.  NULL on OOM. */
static dom_xlat_t* dom_xlat_get_locked(ray_sym_domain_t* src, ray_sym_domain_t* dst,
                                       int64_t dst_count) {
    for (dom_xlat_t* x = g_xlat; x; x = x->next)
        if (x->src == src && x->dst == dst) return x;
    dom_xlat_t* x = (dom_xlat_t*)ray_sys_alloc(sizeof *x);
    if (!x) return NULL;
    memset(x, 0, sizeof *x);
    x->src = src;
    x->dst = dst;
    x->dst_count = dst_count;
    x->next = g_xlat;
    g_xlat = x;
    return x;
}

/* Position in `dst` of the string `src` holds at `id` (-1: unresolvable
 * or absent); a FILE dst gets its reverse index on first use, as in
 * ray_sym_domain_find.  Under g_dom_lock, src != dst (a compressed
 * domain's decode buffer serves one lookup at a time). */
static int64_t dom_xlat_find_locked(ray_sym_domain_t* src, ray_sym_domain_t* dst, int64_t id) {
    const char* p;
    size_t l;
    if (src->kind == DOM_RUNTIME) {
        ray_t* s = ray_sym_str(id);
        if (!s) return -1;
        p = ray_str_ptr(s);
        l = ray_str_len(s);
    } else {
        p = dom_bytes_locked(src, id, &l);
        if (!p) return -1;
    }
    if (dst->kind == DOM_RUNTIME) return ray_sym_find(p, l);
    if (dst->kind == DOM_IMPORT) return -1;
    if (atomic_load_explicit(&dst->count, memory_order_relaxed) == 0) return -1;
    /* no index and no memory for one: -2, not an absent verdict */
    if (!dst->buckets && !dom_build_index_locked(dst, 0)) return -2;
    return dom_probe_locked(dst, (uint32_t)ray_hash_bytes(p, l), p, l);
}

/* Ids per lock hold: a chunk of misses is a few thousand string finds. */
#define DOM_XLAT_CHUNK 4096

int64_t ray_sym_domain_xlat(ray_sym_domain_t* src, ray_sym_domain_t* dst,
                            const int64_t* ids, int64_t n, int64_t* pos) {
    int64_t misses = 0;
    dom_xlat_t tmp = { 0 };      /* this call's memo for what the cache cannot keep */
    size_t bound = dom_xlat_bound();
    bool full = false;           /* the cache may not grow this call */
    dom_lock();
    /* dst's count (the runtime table's through its own lock, the order
     * ray_sym_domain_runtime_lut's intern takes too), read once: an absent
     * verdict recorded against a smaller dst may no longer hold */
    int64_t dst_count = ray_sym_domain_count(dst);
    dom_xlat_t* x = dom_xlat_get_locked(src, dst, dst_count);
    if (x && x->dst_count != dst_count) {
        dom_xlat_drop_absent_locked(x);
        x->dst_count = dst_count;
    }
    for (int64_t i = 0; i < n; i++) {
        if (i && (i & (DOM_XLAT_CHUNK - 1)) == 0) { dom_unlock(); dom_lock(); }
        int64_t id = ids[i];
        /* the null stays the null; a negative id names nothing */
        if (id <= 0) { pos[i] = id == 0 ? 0 : -1; continue; }
        dom_xlat_ent_t* e;
        if (id <= INT32_MAX) {
            if (x && x->cap && (e = dom_xlat_slot(x, id))->id != -1) { pos[i] = e->pos; continue; }
            if (tmp.cap && (e = dom_xlat_slot(&tmp, id))->id != -1) { pos[i] = e->pos; continue; }
        }
        int64_t p = dom_xlat_find_locked(src, dst, id);
        if (p == -2) { misses = -1; break; }   /* out of memory: no verdict */
        misses++;
        pos[i] = p;
        if (id > INT32_MAX || p > INT32_MAX) continue;   /* not an 8-byte entry */
        if (x && !full) {
            if (dom_xlat_keep_locked(x, id, p, bound)) continue;
            full = true;   /* the cache took what it could this call */
        }
        (void)dom_xlat_keep_locked(&tmp, id, p, 0);
    }
    dom_unlock();
    ray_sys_free(tmp.ents);
    return misses;
}

/* Every translation cache goes: the runtime table is about to be rebuilt
 * (ray_sym_destroy), and a FILE domain a holder keeps across that would
 * otherwise answer with the old table's ids. */
void ray_sym_domain_xlat_reset(void) {
    dom_lock();
    dom_xlat_t* dead = g_xlat;
    g_xlat = NULL;
    g_xlat_bytes = 0;
    dom_unlock();
    for (dom_xlat_t* x = dead; x;) {
        dom_xlat_t* nxt = x->next;
        ray_sys_free(x->ents);
        ray_sys_free(x);
        x = nxt;
    }
}

/* Append one symbol.  Called under the lock with buckets built and NOT
 * containing the symbol.  Publishes (atoms, count) atomically; retires
 * a replaced atom array; invalidates the runtime LUT.  Returns the new
 * position or -1 on OOM (no state change on failure). */
static int64_t dom_append_locked(ray_sym_domain_t* d, uint32_t h,
                                 const char* str, size_t len) {
    int64_t count = atomic_load_explicit(&d->count, memory_order_relaxed);
    if (count >= (int64_t)UINT32_MAX) return -1;

    /* Grow the published directory by REPLACING it — never in place:
     * lock-free readers may hold the old pointer. */
    if (!dom_grow_locked(d, count + 1)) return -1;
    if (!dom_chunk_locked(d, count)) return -1;

    /* Bucket headroom (rebuild covers everything published so far). */
    uint64_t cap = d->bucket_mask + 1;
    if ((double)(count + 1) > 0.7 * (double)cap &&
        !dom_build_index_locked(d, 1))
        return -1;

    /* Runtime-appended interns have NO file offset; materialize eagerly into
     * the arena here so the slot is never NULL (lazy materialization covers
     * only the file prefix [0, base_count)). */
    ray_t* s = ray_arena_str(d->arena, str, len);
    if (!s) return -1;
    if (ray_sym_has_nul(str, len))
        atomic_store_explicit(&d->nul_seen, true, memory_order_relaxed);

    (void)dom_slot_set_locked(d, count, s);   /* its chunk exists (above) */
    atomic_store_explicit(&d->count, count + 1, memory_order_release);

    uint64_t mask = d->bucket_mask;
    uint64_t slot = h & mask;
    while (d->buckets[slot] != 0) slot = (slot + 1) & mask;
    d->buckets[slot] = ((uint64_t)h << 32) | ((uint64_t)(uint32_t)count + 1);

    /* The published LUT (if any) no longer covers the vocabulary: retire
     * it; the next ray_sym_domain_runtime_lut rebuilds over the grown
     * set.  Retire failure (OOM) keeps the stale LUT published — that
     * would be a correctness hole, so treat it as append failure...
     * except the append IS already published.  Instead leak-by-keeping:
     * dom_retire only fails on a 16-byte malloc after we already did
     * larger ones — practically unreachable; fall back to NOT clearing
     * and accept the stale LUT being rebuilt on next miss is impossible,
     * so abort loudly in that corner. */
    int64_t* lut = atomic_load_explicit(&d->runtime_lut, memory_order_relaxed);
    if (lut) {
        if (!dom_retire(d, lut)) {
            ray_esc_fprintf(stderr, "rayforce: sym domain '%s': OOM retiring runtime "
                            "LUT after append — cannot keep id translation "
                            "consistent\n", d->path ? d->path : "?");
            abort();
        }
        atomic_store_explicit(&d->runtime_lut, NULL, memory_order_release);
        atomic_store_explicit(&d->rt_asks, 0, memory_order_relaxed);
    }

    return count;
}

/* stored: the text of an existing symbol, which may hold a NUL byte
 * (ray_sym_domain_intern_stored); else a new name with one is refused. */
static int64_t dom_intern(ray_sym_domain_t* dom, const char* str, size_t len, bool stored) {
    if (!dom || !str) return -1;
    if (dom->kind == DOM_RUNTIME)
        return stored ? ray_sym_intern_stored(str, len) : ray_sym_intern(str, len);
    if (dom->kind == DOM_IMPORT) {
        uint64_t h = ray_hash_bytes(str, len);
        int64_t pos = -1;
        return ray_symimp_intern_batch(dom->imp, 1, &str, &len, &h, &pos) ? pos : -1;
    }

    dom_lock();
    if (!dom->buckets && !dom_build_index_locked(dom, 1)) {
        dom_unlock();
        return -1;
    }

    /* Position-0 reservation: the first symbol of a brand-new domain is
     * always "" (the SYM null), even when the caller interns something
     * else first. */
    if (atomic_load_explicit(&dom->count, memory_order_relaxed) == 0 &&
        len != 0) {
        uint32_t h0 = (uint32_t)ray_hash_bytes("", 0);
        if (dom_append_locked(dom, h0, "", 0) != 0) {
            dom_unlock();
            return -1;
        }
    }

    uint32_t h = (uint32_t)ray_hash_bytes(str, len);
    int64_t pos = dom_probe_locked(dom, h, str, len);
    /* a symbol is a name (sym.h): no new one with a NUL byte */
    if (pos < 0 && (stored || !ray_sym_has_nul(str, len)))
        pos = dom_append_locked(dom, h, str, len);
    dom_unlock();
    return pos;
}

int64_t ray_sym_domain_intern(ray_sym_domain_t* dom, const char* str, size_t len) {
    return dom_intern(dom, str, len, false);
}

int64_t ray_sym_domain_intern_stored(ray_sym_domain_t* dom, const char* str, size_t len) {
    return dom_intern(dom, str, len, true);
}

/* ---- batch intern ---------------------------------------------------------- */

/* Read-only probe over a snapshot of the reverse index taken under the
 * lock.  Everything the snapshot points at outlives it: replaced bucket
 * tables and atom arrays are retired, not freed, and the file prefix is
 * read through the pinned raw snapshot.  Entries appended after the
 * snapshot (pos >= count) are ignored here and resolved under the lock. */
typedef struct {
    const uint64_t*      buckets;
    uint64_t             mask;
    dom_dir_t*           atoms;
    int64_t              count;
    ray_sym_domain_raw_t raw;      /* raw.count == 0: no file prefix */
    const char* const*   strs;
    const size_t*        lens;
    const uint32_t*      hashes;
    int64_t*             out_pos;
    /* misses, grouped by hash partition (hash >> part_shift) */
    int64_t*             miss;       /* [n_miss] batch indices */
    int64_t*             uniq;       /* [n_miss] first occurrences, per partition segment */
    int64_t*             part_off;   /* [n_part + 1] */
    int64_t*             uniq_n;     /* [n_part] distinct misses per partition */
    int64_t*             tab;        /* one block: every partition's dedupe table */
    int64_t*             tab_off;    /* [n_part + 1] partition table extents in tab */
    /* the append: new strings k = 0..total-1 in batch order */
    int64_t*             ui;         /* [total] batch index of new string k */
    int64_t*             uoff;       /* [total] its byte offset in region */
    char*                region;     /* one arena region for the whole batch */
    int64_t              base;       /* position of new string 0 */
    dom_dir_t*           atoms_w;    /* current directory (fill target; chunks made) */
    _Atomic(uint8_t)*    done;       /* [n_tasks] insert task t finished (parallel commit) */
    int64_t              insert_total;
    /* Set when a probe met an entry it could not compare (no atom, no
     * raw bytes): the misses are then resolved under the lock instead. */
    _Atomic(bool)        unsure;
    /* Set when a distinct miss holds a NUL byte: the serial path refuses
     * it (sym.h) before it appends anything. */
    _Atomic(bool)        nul;
    int                  part_shift;
} dom_batch_ctx_t;

static void dom_batch_probe_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    const dom_batch_ctx_t* b = (const dom_batch_ctx_t*)raw;
    for (int64_t i = start; i < end; i++) {
        uint32_t h = b->hashes[i];
        size_t len = b->lens[i];
        const char* s = b->strs[i];
        uint64_t slot = h & b->mask;
        int64_t found = -1;
        for (;;) {
            uint64_t e = atomic_load_explicit((_Atomic(uint64_t)*)&b->buckets[slot],
                                              memory_order_relaxed);
            if (e == 0) break;
            if ((uint32_t)(e >> 32) == h) {
                int64_t pos = (int64_t)(uint32_t)e - 1;
                if (pos < b->count) {
                    const char* p = NULL;
                    size_t l = 0;
                    ray_t* a = dom_slot_get(b->atoms, pos);
                    if (a) { p = ray_str_ptr(a); l = ray_str_len(a); }
                    else if (pos < b->raw.count) p = ray_sym_domain_raw_str(&b->raw, pos, &l);
                    else atomic_store_explicit((_Atomic(bool)*)&b->unsure, true, memory_order_relaxed);
                    if (p && l == len && (len == 0 || memcmp(p, s, len) == 0)) {
                        found = pos;
                        break;
                    }
                }
            }
            slot = (slot + 1) & b->mask;
        }
        b->out_pos[i] = found;
    }
}

/* Dedupe the misses of one hash partition among themselves: the first
 * occurrence stays a miss (out_pos -1) and is listed in the partition's
 * segment of `uniq`; a repeat records its representative as -(rep + 2).
 * Partitions are disjoint by hash, so no two tasks ever see the same
 * string. */
static void dom_batch_dedupe_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    dom_batch_ctx_t* b = (dom_batch_ctx_t*)raw;
    for (int64_t p = start; p < end; p++) {
        int64_t lo = b->part_off[p], hi = b->part_off[p + 1];
        int64_t cnt = hi - lo;
        if (cnt == 0) { b->uniq_n[p] = 0; continue; }
        /* the partition's slice of the shared table block (sized by the
         * caller: a power of two at least twice the partition's misses) */
        uint64_t cap = (uint64_t)(b->tab_off[p + 1] - b->tab_off[p]);
        int64_t* tab = b->tab + b->tab_off[p];
        memset(tab, 0xff, (size_t)cap * sizeof(int64_t));   /* -1 = empty */
        uint64_t mask = cap - 1;
        int64_t k = 0;
        for (int64_t j = lo; j < hi; j++) {
            int64_t i = b->miss[j];
            uint32_t h = b->hashes[i];
            uint64_t slot = h & mask;
            int64_t rep = -1;
            while (tab[slot] >= 0) {
                int64_t r = tab[slot];
                if (b->hashes[r] == h && b->lens[r] == b->lens[i] &&
                    (b->lens[i] == 0 || memcmp(b->strs[r], b->strs[i], b->lens[i]) == 0)) {
                    rep = r;
                    break;
                }
                slot = (slot + 1) & mask;
            }
            if (rep >= 0) {
                b->out_pos[i] = -(rep + 2);
            } else {
                tab[slot] = i;
                b->uniq[lo + k++] = i;
                if (ray_sym_has_nul(b->strs[i], b->lens[i]))
                    atomic_store_explicit(&b->nul, true, memory_order_relaxed);
            }
        }
        b->uniq_n[p] = k;
    }
}

/* Append the batch's new strings k0..k1 (positions base + k, assigned in
 * batch order by the caller): build each atom at its offset in the one
 * arena region, store it at its position (a contiguous run per task — no
 * two tasks write the same cache line of the atom array) and publish it in
 * the reverse index (CAS on the empty slot keeps the probes of the other
 * tasks correct). */
static void dom_batch_insert_fn(void* raw, uint32_t wid, int64_t k0, int64_t k1) {
    (void)wid;
    dom_batch_ctx_t* b = (dom_batch_ctx_t*)raw;
    for (int64_t k = k0; k < k1; k++) {
        int64_t i = b->ui[k];
        int64_t pos = b->base + k;
        ray_t* s = ray_arena_str_at(b->region + b->uoff[k], b->strs[i], b->lens[i]);
        dom_slots_t* c = atomic_load_explicit(&b->atoms_w->c[pos >> DOM_SLOT_LOG],
                                              memory_order_relaxed);
        atomic_store_explicit(&c->a[pos & (DOM_SLOTS - 1)], s, memory_order_relaxed);
        uint32_t h = b->hashes[i];
        uint64_t e = ((uint64_t)h << 32) | ((uint64_t)(uint32_t)pos + 1);
        uint64_t slot = h & b->mask;
        for (;;) {
            uint64_t cur = 0;
            if (atomic_compare_exchange_strong_explicit((_Atomic(uint64_t)*)&b->buckets[slot],
                    &cur, e, memory_order_relaxed, memory_order_relaxed))
                break;
            slot = (slot + 1) & b->mask;
        }
    }
}

/* The insert in tasks of DOM_INSERT_GRAIN new strings, each flagged done
 * when it finishes.  A cancelled pool dispatch skips tasks that have not
 * started but runs a started one to its end (nothing here polls), so after
 * the dispatch every task is either whole or untouched, and the caller
 * completes the untouched ones serially: the commit then always publishes
 * every string, cancel or not, without a serial pass over all of them. */
#define DOM_INSERT_GRAIN 4096
static void dom_batch_insert_task_fn(void* raw, uint32_t wid, int64_t t0, int64_t t1) {
    dom_batch_ctx_t* b = (dom_batch_ctx_t*)raw;
    for (int64_t t = t0; t < t1; t++) {
        int64_t k0 = t * DOM_INSERT_GRAIN;
        int64_t k1 = k0 + DOM_INSERT_GRAIN;
        if (k1 > b->insert_total) k1 = b->insert_total;
        dom_batch_insert_fn(raw, wid, k0, k1);
        atomic_store_explicit(&b->done[t], 1, memory_order_release);
    }
}

/* A repeated miss takes the position its first occurrence received. */
static void dom_batch_repeat_fn(void* raw, uint32_t wid, int64_t j0, int64_t j1) {
    (void)wid;
    dom_batch_ctx_t* b = (dom_batch_ctx_t*)raw;
    for (int64_t j = j0; j < j1; j++) {
        int64_t i = b->miss[j];
        int64_t v = b->out_pos[i];
        if (v < -1) b->out_pos[i] = b->out_pos[-(v + 2)];
    }
}

/* Whether a pool dispatch issued now would skip tasks: the evaluator's
 * interrupt flag, or the pool's own cancel flag (set together by
 * ray_request_interrupt; a handler on a worker thread can leave the pool's
 * set alone for a moment). */
static inline bool dom_batch_cancelled(ray_pool_t* pool) {
    if (ray_interrupted()) return true;
    return pool && atomic_load_explicit(&pool->cancelled, memory_order_relaxed);
}

#ifdef DEBUG
static _Atomic(int) g_dom_batch_cancel_phase_for_test = 0;

void ray_sym_domain_batch_cancel_for_test(int phase) {
    atomic_store_explicit(&g_dom_batch_cancel_phase_for_test, phase,
                          memory_order_relaxed);
}

static void dom_batch_cancel_for_test(int phase) {
    int expected = phase;
    if (atomic_compare_exchange_strong_explicit(
            &g_dom_batch_cancel_phase_for_test, &expected, 0,
            memory_order_relaxed, memory_order_relaxed))
        ray_request_interrupt();
}
#else
#define dom_batch_cancel_for_test(...) ((void)0)
#endif
static void dom_preload_cancel_for_test(void) {
    dom_batch_cancel_for_test(RAY_SYM_DOMAIN_CANCEL_PRELOAD);
}

static bool dom_batch_append_serial_locked(ray_sym_domain_t* dom, int64_t n,
                                           const char* const* strs, const size_t* lens,
                                           const uint32_t* hashes, int64_t* out_pos) {
    /* a new name with a NUL byte fails the batch before it appends any */
    for (int64_t i = 0; i < n; i++)
        if (out_pos[i] < 0 && ray_sym_has_nul(strs[i], lens[i]) &&
            dom_probe_locked(dom, hashes[i], strs[i], lens[i]) < 0)
            return false;
    for (int64_t i = 0; i < n; i++) {
        if (out_pos[i] >= 0) continue;
        int64_t pos = dom_probe_locked(dom, hashes[i], strs[i], lens[i]);
        if (pos < 0) pos = dom_append_locked(dom, hashes[i], strs[i], lens[i]);
        if (pos < 0) return false;
        out_pos[i] = pos;
    }
    return true;
}

bool ray_sym_domain_intern_batch(ray_sym_domain_t* dom, int64_t n,
                                 const char* const* strs, const size_t* lens,
                                 const uint32_t* hashes, int64_t* out_pos) {
    if (!dom || n < 0) return false;
    if (n == 0) return true;
    if (ray_interrupted()) return false;
    if (dom->kind == DOM_IMPORT) {
        /* The import dictionary keys on all 64 bits of the hash, which a
         * caller of this entry point has dropped: hashed again here
         * (ray_sym_domain_intern_batch64 is the path that keeps them). */
        uint64_t h64[1024];
        for (int64_t o = 0; o < n; o += 1024) {
            int64_t k = n - o < 1024 ? n - o : 1024;
            /* o < n, so k >= 1: the fill runs at least once (written so,
             * the batch below takes h64[0, k) all filled) */
            int64_t i = 0;
            do h64[i] = strs[o + i] ? ray_hash_bytes(strs[o + i], lens[o + i]) : ray_hash_bytes("", 0);
            while (++i < k);
            if (!ray_symimp_intern_batch(dom->imp, k, strs + o, lens + o, h64, out_pos + o)) return false;
        }
        return true;
    }
    if (dom->kind == DOM_RUNTIME) {
        for (int64_t i = 0; i < n; i++) {
            int64_t id = ray_sym_intern_prehashed(hashes[i], strs[i], lens[i]);
            if (id < 0) return false;
            out_pos[i] = id;
        }
        return true;
    }

    dom_batch_ctx_t b;
    memset(&b, 0, sizeof(b));

    dom_lock();
    int64_t count = atomic_load_explicit(&dom->count, memory_order_relaxed);
    /* Headroom for the whole batch up front so no rebuild happens while
     * the batch is in flight. */
    if (!dom->buckets ||
        (double)(count + n + 1) > 0.7 * (double)(dom->bucket_mask + 1)) {
        if (!dom_build_index_locked(dom, n + 1)) { dom_unlock(); return false; }
    }
    if (count == 0) {
        uint32_t h0 = (uint32_t)ray_hash_bytes("", 0);
        if (dom_append_locked(dom, h0, "", 0) != 0) { dom_unlock(); return false; }
    }
    b.buckets = dom->buckets;
    b.mask    = dom->bucket_mask;
    b.atoms   = atomic_load_explicit(&dom->atoms, memory_order_acquire);
    b.count   = atomic_load_explicit(&dom->count, memory_order_acquire);
    dom->batch_inflight++;
    dom_unlock();
    ray_profile_tick("dom batch: index ready");

    if (!ray_sym_domain_raw_pin(dom, &b.raw)) b.raw.count = 0;
    b.strs = strs; b.lens = lens; b.hashes = hashes; b.out_pos = out_pos;

    ray_pool_t* pool = ray_pool_get();
    bool par = ray_pool_par_dispatch_ok(pool, n, 4096);
    dom_batch_cancel_for_test(RAY_SYM_DOMAIN_CANCEL_PROBE);
    if (par) ray_pool_dispatch(pool, dom_batch_probe_fn, &b, n);
    else dom_batch_probe_fn(&b, 0, 0, n);
    if (dom_batch_cancelled(pool)) {
        dom_lock();
        dom->batch_inflight--;
        dom_unlock();
        return false;
    }

    /* Misses, grouped by hash partition: no more partitions than workers*4
     * or than the batch fills with a few thousand misses each.  Every
     * partition dedupes its misses in its slice of ONE table block — a
     * batch costs one page-granular allocation for the tables, not one per
     * partition (and no mapping churn on the workers). */
    int n_part = 1;
    if (par) {
        int64_t want = (int64_t)ray_pool_total_workers(pool) * 4;
        if (want > n / 4096) want = n / 4096;
        while (n_part < want && n_part < 1024) n_part <<= 1;
    }
    b.part_shift = 31;
    for (int p = n_part; p > 2; p >>= 1) b.part_shift--;
    if (n_part == 1) n_part = 2;   /* keep the shift below the type width */
    int64_t n_miss = 0;
    for (int64_t i = 0; i < n; i++) n_miss += (out_pos[i] < 0);
    if (n_miss == 0) {
        dom_lock();
        dom->batch_inflight--;
        dom_unlock();
        return true;
    }

    b.miss     = (int64_t*)ray_sys_alloc((size_t)n_miss * sizeof(int64_t));
    b.uniq     = (int64_t*)ray_sys_alloc((size_t)n_miss * sizeof(int64_t));
    b.part_off = (int64_t*)ray_sys_alloc((size_t)(n_part + 1) * sizeof(int64_t));
    b.uniq_n   = (int64_t*)ray_sys_alloc((size_t)n_part * sizeof(int64_t));
    b.tab_off  = (int64_t*)ray_sys_alloc((size_t)(n_part + 1) * sizeof(int64_t));
    bool ok = b.miss && b.uniq && b.part_off && b.uniq_n && b.tab_off;
    if (ok) {
        memset(b.part_off, 0, (size_t)(n_part + 1) * sizeof(int64_t));
        for (int64_t i = 0; i < n; i++)
            if (out_pos[i] < 0) b.part_off[(hashes[i] >> b.part_shift) + 1]++;
        for (int p = 0; p < n_part; p++) b.part_off[p + 1] += b.part_off[p];
        {
            int64_t* fill = b.uniq_n;   /* scratch cursor per partition */
            memcpy(fill, b.part_off, (size_t)n_part * sizeof(int64_t));
            for (int64_t i = 0; i < n; i++)
                if (out_pos[i] < 0) b.miss[fill[hashes[i] >> b.part_shift]++] = i;
        }
        /* table extents: a power of two at least twice the partition's misses */
        int64_t tcap = 0;
        for (int p = 0; p < n_part; p++) {
            int64_t cnt = b.part_off[p + 1] - b.part_off[p];
            int64_t cap = 0;
            if (cnt > 0) { cap = 16; while (cnt * 2 > cap) cap <<= 1; }
            b.tab_off[p] = tcap;
            tcap += cap;
        }
        b.tab_off[n_part] = tcap;
        b.tab = (int64_t*)ray_sys_alloc((size_t)(tcap > 0 ? tcap : 1) * sizeof(int64_t));
        if (!b.tab) ok = false;
        else {
            dom_batch_cancel_for_test(RAY_SYM_DOMAIN_CANCEL_DEDUPE);
            if (par) ray_pool_dispatch_n(pool, dom_batch_dedupe_fn, &b, (uint32_t)n_part);
            else dom_batch_dedupe_fn(&b, 0, 0, n_part);
            if (dom_batch_cancelled(pool)) ok = false;
        }
        ray_profile_tick("dom batch: misses deduped");
    }

    dom_lock();
    dom->batch_inflight--;   /* no probe outside the lock past this point */
    if (dom_batch_cancelled(pool)) {
        dom_unlock();
        ray_sys_free(b.miss);
        ray_sys_free(b.uniq);
        ray_sys_free(b.part_off);
        ray_sys_free(b.uniq_n);
        ray_sys_free(b.tab_off);
        ray_sys_free(b.tab);
        return false;
    }
    /* An external extend meanwhile dropped the reverse index the probe
     * read (dom_extend_from_file_locked): everything below, the serial
     * fallback included, probes the current vocabulary, so rebuild it
     * first; without one there is nothing to fall back to. */
    bool indexed = dom->buckets || dom_build_index_locked(dom, n + 1);
    if (!indexed) ok = false;
    if (atomic_load_explicit(&b.nul, memory_order_relaxed)) ok = false;   /* serial: refused */
    bool unchanged = ok && dom->buckets == b.buckets &&
                     atomic_load_explicit(&dom->count, memory_order_relaxed) == b.count &&
                     !atomic_load_explicit(&b.unsure, memory_order_relaxed);
    if (ok && !unchanged) {
        /* Concurrent column chunks commonly append between the probe and
         * commit. Keep the deduplication and arena batching: recheck only
         * distinct misses against the current index, then commit the new
         * subset in bulk. Falling back to one allocation/insertion per
         * cell here makes additional import workers spend their time
         * waiting for this lock. */
        int64_t total = 0;
        for (int p = 0; p < n_part; p++) {
            int64_t lo = b.part_off[p], keep = 0;
            for (int64_t j = 0; j < b.uniq_n[p]; j++) {
                int64_t i = b.uniq[lo+j];
                int64_t pos = dom_probe_locked(dom, hashes[i], strs[i], lens[i]);
                if (pos >= 0) out_pos[i] = pos;
                else b.uniq[lo+keep++] = i;
            }
            b.uniq_n[p] = keep; total += keep;
        }
        b.count = atomic_load_explicit(&dom->count, memory_order_relaxed);
        if ((double)(b.count + total) > 0.7 * (double)(dom->bucket_mask + 1))
            ok = dom_build_index_locked(dom, total);
        b.buckets = dom->buckets; b.mask = dom->bucket_mask;
        unchanged = ok;
    }
    if (unchanged) {
        int64_t total = 0;
        for (int p = 0; p < n_part; p++) total += b.uniq_n[p];
        int64_t base = b.count;
        ok = base + total < (int64_t)UINT32_MAX;
        /* Directory: grow once by replacement (lock-free readers may hold
         * the old pointer), and make the chunks the new slots fall in, so
         * the insert tasks only store into them. */
        if (ok) ok = dom_grow_locked(dom, base + total);
        for (int64_t k = base >> DOM_SLOT_LOG;
             ok && total > 0 && k <= (base + total - 1) >> DOM_SLOT_LOG; k++)
            ok = dom_chunk_locked(dom, k << DOM_SLOT_LOG) != NULL;
        if (ok && total > 0) {
            b.ui = (int64_t*)ray_sys_alloc((size_t)total * 2 * sizeof(int64_t));
            if (!b.ui) ok = false;
            else b.uoff = b.ui + total;
        }
        if (ok) {
            /* New strings take positions in batch order (first occurrence),
             * so the symfile does not depend on how the batch was split;
             * their atoms go into ONE arena region, each at the offset the
             * strings before it leave.  Nothing is published until every
             * atom is built, so a failed reservation costs only arena
             * space. */
            int64_t pos = base;
            size_t bytes = 0;
            for (int64_t i = 0; i < n; i++) {
                if (out_pos[i] != -1) continue;
                int64_t k = pos - base;
                if (k < total) { b.ui[k] = i; b.uoff[k] = (int64_t)bytes; }
                bytes += ray_arena_str_bytes(lens[i]);
                out_pos[i] = pos++;
            }
            if (pos - base != total) ok = false;
            if (ok && bytes > 0) {
                b.region = (char*)ray_arena_alloc_raw(dom->arena, bytes);
                if (!b.region) ok = false;
            }
            if (ok) {
                b.base = base;
                b.atoms_w = atomic_load_explicit(&dom->atoms, memory_order_relaxed);
                /* The commit is not interruptible: once bucket and atom
                 * publication starts, a partial insert cannot be rolled
                 * back.  It still runs in parallel: a cancel arriving now
                 * makes the dispatch skip tasks, and every skipped task is
                 * run here afterwards (dom_batch_insert_task_fn), so the
                 * publication is whole either way.  The repeat pass is
                 * idempotent and simply re-runs serially after a cancel. */
                dom_batch_cancel_for_test(RAY_SYM_DOMAIN_CANCEL_INSERT);
                if (total > 0) {
                    int64_t n_tasks = (total + DOM_INSERT_GRAIN - 1) / DOM_INSERT_GRAIN;
                    b.insert_total = total;
                    void* done_mem = NULL;
                    if (par && ray_pool_par_dispatch_ok(pool, total, DOM_INSERT_GRAIN) &&
                        n_tasks <= RAY_POOL_MAX_TASKS)
                        done_mem = ray_sys_alloc((size_t)n_tasks);
                    b.done = done_mem;
                    if (done_mem) {
                        memset(done_mem, 0, (size_t)n_tasks);
                        ray_pool_dispatch_n(pool, dom_batch_insert_task_fn, &b, (uint32_t)n_tasks);
                        for (int64_t t = 0; t < n_tasks; t++)
                            if (!atomic_load_explicit(&b.done[t], memory_order_acquire))
                                dom_batch_insert_task_fn(&b, 0, t, t + 1);
                        ray_sys_free(done_mem);
                        b.done = NULL;
                    } else {
                        dom_batch_insert_fn(&b, 0, 0, total);
                    }
                }
                if (par && ray_pool_par_dispatch_ok(pool, n_miss, 4096)) {
                    ray_pool_dispatch(pool, dom_batch_repeat_fn, &b, n_miss);
                    if (dom_batch_cancelled(pool)) dom_batch_repeat_fn(&b, 0, 0, n_miss);
                } else {
                    dom_batch_repeat_fn(&b, 0, 0, n_miss);
                }
                ray_profile_tick("dom batch: inserted");
                atomic_store_explicit(&dom->count, pos, memory_order_release);
                /* Same invalidation as dom_append_locked: the runtime LUT
                 * no longer covers the vocabulary. */
                int64_t* lut = atomic_load_explicit(&dom->runtime_lut, memory_order_relaxed);
                if (lut) {
                    if (!dom_retire(dom, lut)) {
                        ray_esc_fprintf(stderr, "rayforce: sym domain '%s': OOM retiring runtime "
                                        "LUT after batch append\n", dom->path ? dom->path : "?");
                        abort();
                    }
                    atomic_store_explicit(&dom->runtime_lut, NULL, memory_order_release);
                    atomic_store_explicit(&dom->rt_asks, 0, memory_order_relaxed);
                }
            } else {
                /* Nothing published: undo the assigned positions and the
                 * repeat marks; the serial path resolves them again. */
                for (int64_t i = 0; i < n; i++)
                    if (out_pos[i] < -1 || out_pos[i] >= base) out_pos[i] = -1;
            }
        }
    } else {
        for (int64_t i = 0; i < n; i++) if (out_pos[i] < -1) out_pos[i] = -1;
    }
    if (indexed && (!unchanged || !ok))
        ok = dom_batch_append_serial_locked(dom, n, strs, lens, hashes, out_pos);
    dom_unlock();
    ray_profile_tick("dom batch: done");

    ray_sys_free(b.miss);
    ray_sys_free(b.uniq);
    ray_sys_free(b.part_off);
    ray_sys_free(b.uniq_n);
    ray_sys_free(b.tab_off);
    ray_sys_free(b.tab);
    ray_sys_free(b.ui);
    return ok;
}

bool ray_sym_domain_find_batch64(ray_sym_domain_t* dom, int64_t n,
                                 const char* const* strs, const size_t* lens,
                                 const uint64_t* hashes, int64_t* out_pos) {
    if (!dom || n < 0) return false;
    if (n == 0) return true;
    if (dom->kind == DOM_IMPORT) return ray_symimp_find_batch(dom->imp, n, strs, lens, hashes, out_pos);
    if (dom->kind != DOM_FILE) return false;
    /* the batch intern's lock-free probe (dom_batch_probe_fn), against the
     * index there is: none built yet, nothing is looked up */
    dom_batch_ctx_t b;
    memset(&b, 0, sizeof(b));
    dom_lock();
    if (!dom->buckets) { dom_unlock(); return false; }
    b.buckets = dom->buckets;
    b.mask    = dom->bucket_mask;
    b.atoms   = atomic_load_explicit(&dom->atoms, memory_order_acquire);
    b.count   = atomic_load_explicit(&dom->count, memory_order_acquire);
    dom->batch_inflight++;
    dom_unlock();
    if (!ray_sym_domain_raw_pin(dom, &b.raw)) b.raw.count = 0;
    uint32_t h32[1024];
    for (int64_t o = 0; o < n; o += 1024) {
        int64_t k = n - o < 1024 ? n - o : 1024;
        for (int64_t i = 0; i < k; i++) h32[i] = (uint32_t)hashes[o + i];
        b.strs = strs + o; b.lens = lens + o; b.hashes = h32; b.out_pos = out_pos + o;
        dom_batch_probe_fn(&b, 0, 0, k);
    }
    dom_lock();
    dom->batch_inflight--;
    dom_unlock();
    return true;
}

bool ray_sym_domain_intern_batch64(ray_sym_domain_t* dom, int64_t n,
                                   const char* const* strs, const size_t* lens,
                                   const uint64_t* hashes, int64_t* out_pos) {
    if (!dom || n < 0) return false;
    if (dom->kind == DOM_IMPORT)
        return n == 0 || ray_symimp_intern_batch(dom->imp, n, strs, lens, hashes, out_pos);
    /* the other domains key on the low 32 bits; in slices of 4096, which
     * still take the parallel probe */
    uint32_t h32[4096];
    for (int64_t o = 0; o < n; o += 4096) {
        int64_t k = n - o < 4096 ? n - o : 4096;
        for (int64_t i = 0; i < k; i++) h32[i] = (uint32_t)hashes[o + i];
        if (!ray_sym_domain_intern_batch(dom, k, strs + o, lens + o, h32, out_pos + o)) return false;
    }
    return true;
}

int64_t ray_sym_domain_count(ray_sym_domain_t* dom) {
    if (!dom) return 0;
    if (dom->kind == DOM_RUNTIME) return (int64_t)ray_sym_count();
    return atomic_load_explicit(&dom->count, memory_order_acquire);
}

const char* ray_sym_domain_path(ray_sym_domain_t* dom) {
    if (!dom || dom->kind == DOM_RUNTIME) return NULL;
    return dom->path;
}

/* ---- flush ------------------------------------------------------------------ */

/* The index file once a flush left the symfile holding `count` entries
 * whose records end at byte `end`: the mapped prefix's checkpoints and the
 * flushed ones, the prefix's lengths (its table's) and the flushed
 * entries' (their atoms'), after every flush of a file large enough —
 * appended to the index on disk, at the cost of the records flushed
 * (dom_ix_refresh), so a reader never finds an index short of the file.
 * Called under the symfile's `.lk` flock. */
/* The record bytes of an appended string `s`: itself, or of a compressed
 * file coded with its table into *buf.  NULL on OOM. */
static const uint8_t* dom_rec_bytes(const ray_sym_domain_t* dom, const char* s, size_t slen,
                                    uint8_t** buf, size_t* cap, size_t* rlen) {
    if (!dom->z) { *rlen = slen; return (const uint8_t*)s; }
    uint8_t* out = dom_buf_need(buf, cap, 2 * slen + 8);
    if (!out) return NULL;
    *rlen = (size_t)ray_fsst_encode_ix(dom->z, dom->zix, (const uint8_t*)s, (uint32_t)slen, out);
    return out;
}

static void dom_flush_index(ray_sym_domain_t* dom, int64_t count, uint64_t end) {
    dom_lock();
    bool want = end >= dom_ix_min();
    int64_t nb = dom->blk ? dom->blk->n : 0, n = nb + dom->wck.n;
    int64_t base = dom->base_count;
    const dom_ixb_t* bl = dom->blk ? dom->blk->ib : NULL;   /* stays mapped or retired, never freed */
    uint64_t* all = want && n == dom_ck_count(count) && (base == 0 || bl)
                  ? (uint64_t*)ray_sys_alloc((size_t)n * sizeof(uint64_t)) : NULL;
    uint16_t* tl = all && count > base ? (uint16_t*)ray_sys_alloc((size_t)(count - base) * 2) : NULL;
    if (all && count > base && !tl) { ray_sys_free(all); all = NULL; }
    if (all) {
        for (int64_t k = 0; k < nb; k++) all[k] = dom->blk->ib[k].off;
        if (dom->wck.n) memcpy(all + nb, dom->wck.v, (size_t)dom->wck.n * sizeof(uint64_t));
        dom_dir_t* dir = atomic_load_explicit(&dom->atoms, memory_order_relaxed);
        for (int64_t i = base; i < count; i++) {
            ray_t* a = dom_slot_get(dir, i);
            size_t l = a ? ray_str_len(a) : 0;
            tl[i - base] = l < DOM_LEN_LONG ? (uint16_t)l : (uint16_t)DOM_LEN_LONG;
        }
    }
    int64_t ixc = dom->ix_count;
    uint64_t ixe = dom->ix_end;
    dom_unlock();
    if (!all) return;
    dom_lsrc_t ls = { bl, base, tl };
    dom_ix_refresh(dom->path, all, n, &ls, count, end, ixc, ixe, true);
    ray_sys_free(all);
    ray_sys_free(tl);
    dom_lock();
    dom->ix_count = count;
    dom->ix_end = end;
    dom_unlock();
}

ray_err_t ray_sym_domain_flush(ray_sym_domain_t* dom, bool durable) {
    if (!dom) return RAY_ERR_TYPE;
    if (dom->kind == DOM_RUNTIME) return RAY_OK; /* sym.c owns its own files */
    if (dom->kind == DOM_IMPORT) return ray_symimp_sync(dom->imp, durable);
    if (!dom->path) return RAY_ERR_DOMAIN;
    if (dom->replaced) return RAY_ERR_CORRUPT;   /* the path holds another file */

    dom_lock();
    bool dirty = atomic_load_explicit(&dom->count, memory_order_relaxed) != dom->disk_count;
    dom_unlock();
    if (!dirty) return RAY_OK; /* nothing new */

    char lock_path[1024];
    char tmp_path[1024];
    if (snprintf(lock_path, sizeof(lock_path), "%s.lk", dom->path) >= (int)sizeof(lock_path))
        return RAY_ERR_IO;
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", dom->path) >= (int)sizeof(tmp_path))
        return RAY_ERR_IO;

    ray_fd_t lock_fd = ray_file_open(lock_path,
                                     RAY_OPEN_READ | RAY_OPEN_WRITE | RAY_OPEN_CREATE);
    if (lock_fd == RAY_FD_INVALID) return RAY_ERR_IO;
    ray_err_t err = ray_file_lock_ex(lock_fd);
    if (err != RAY_OK) { ray_file_close(lock_fd); return err; }

    /* What to write, read under the flock: no other flush of this file runs
     * now, and while this process holds unflushed entries no reopen
     * replaces the mapping (dom_extend_from_file_locked refuses a dirty
     * domain).  The mapped prefix is written from its records, the rest
     * from the appended atoms (never NULL). */
    dom_lock();
    int64_t count = atomic_load_explicit(&dom->count, memory_order_relaxed);
    int64_t disk_count = dom->disk_count;
    size_t  disk_size  = dom->disk_size;
    int64_t base_count = dom->base_count;
    const uint8_t* bmap = (const uint8_t*)dom->map;
    size_t  bsize = dom->map_end;
    dom_dir_t* dir = atomic_load_explicit(&dom->atoms, memory_order_relaxed);
    dom_unlock();
    if (count == disk_count) {
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return RAY_OK;
    }

    /* Verify-base-unchanged: the file on disk must be EXACTLY what this
     * object last persisted (size + header count).  In-memory interning
     * assigns positions speculatively, so any divergence means a second
     * writer raced us — hard error, never a silent remap. */
    {
        struct stat st;
        bool exists = (stat(dom->path, &st) == 0);
        if (disk_count == 0) {
            if (exists && st.st_size > 0) {
                ray_file_unlock(lock_fd);
                ray_file_close(lock_fd);
                return RAY_ERR_CORRUPT; /* concurrent writer created it */
            }
            /* a new file: an index left by an earlier one under this name
             * describes nothing in it */
            ray_sym_domain_index_remove(dom->path);
        } else {
            bool ok = exists && (size_t)st.st_size == disk_size;
            if (ok) {
                FILE* vf = fopen(dom->path, "rb");
                uint32_t magic = 0;
                int64_t fcount = -1;
                if (!vf || fread(&magic, 4, 1, vf) != 1 ||
                    fread(&fcount, 8, 1, vf) != 1 ||
                    magic != (dom->z ? DOMAIN_STRZ_MAGIC : DOMAIN_STRL_MAGIC) ||
                    fcount != disk_count)
                    ok = false;
                if (vf) fclose(vf);
            }
            if (!ok) {
                ray_file_unlock(lock_fd);
                ray_file_close(lock_fd);
                return RAY_ERR_CORRUPT; /* concurrent writer */
            }
        }
    }

    /* Write base + tail to tmp, noting the checkpoints of the tail. */
    size_t written_size = 0;
    dom_ck_t tail = {0};
    {
        FILE* f = fopen(tmp_path, "wb");
        if (!f) {
            ray_file_unlock(lock_fd);
            ray_file_close(lock_fd);
            return RAY_ERR_IO;
        }
        /* a compressed file keeps its header (the symbol table) and codes
         * the new records with it */
        uint32_t magic = dom->z && base_count > 0 ? DOMAIN_STRZ_MAGIC : DOMAIN_STRL_MAGIC;
        err = RAY_OK;
        if (fwrite(&magic, 4, 1, f) != 1 || fwrite(&count, 8, 1, f) != 1)
            err = RAY_ERR_IO;
        written_size = 12;
        if (err == RAY_OK && base_count > 0) {
            if (fwrite(bmap + 12, 1, bsize - 12, f) != bsize - 12) err = RAY_ERR_IO;
            written_size = bsize;
        }
        /* Records are packed into a large buffer first: two stdio calls per
         * entry dominated the flush of a big vocabulary. */
        enum { FLUSH_BUF = 1u << 20 };
        uint8_t* wb = (uint8_t*)ray_sys_alloc(FLUSH_BUF);
        uint8_t* zb = NULL;
        size_t zc = 0, wn = 0;
        if (!wb) err = RAY_ERR_OOM;
        for (int64_t i = base_count; err == RAY_OK && i < count; i++) {
            ray_t* s = dom_slot_get(dir, i);
            if (!s) { err = RAY_ERR_CORRUPT; break; }
            if (!(i % DOM_IX_STRIDE) && !dom_ck_push(&tail, written_size)) {
                err = RAY_ERR_OOM;
                break;
            }
            size_t slen = ray_str_len(s);
            if (slen > UINT32_MAX) { err = RAY_ERR_RANGE; break; }
            const uint8_t* rb = dom_rec_bytes(dom, ray_str_ptr(s), slen, &zb, &zc, &slen);
            if (!rb) { err = RAY_ERR_OOM; break; }
            uint32_t len32 = (uint32_t)slen;
            if (wn + 4 + slen > FLUSH_BUF) {
                if (wn && fwrite(wb, 1, wn, f) != wn) { err = RAY_ERR_IO; break; }
                wn = 0;
            }
            if (4 + slen > FLUSH_BUF) {
                /* Oversized record: straight through. */
                if (fwrite(&len32, 4, 1, f) != 1 ||
                    fwrite(rb, 1, slen, f) != slen) {
                    err = RAY_ERR_IO;
                    break;
                }
            } else {
                memcpy(wb + wn, &len32, 4);
                if (slen) memcpy(wb + wn + 4, rb, slen);
                wn += 4 + slen;
            }
            written_size += 4 + slen;
        }
        if (err == RAY_OK && wn && fwrite(wb, 1, wn, f) != wn) err = RAY_ERR_IO;
        ray_sys_free(wb);
        ray_sys_free(zb);
        if (fclose(f) != 0 && err == RAY_OK) err = RAY_ERR_IO;
    }
    if (err != RAY_OK) goto fail_tmp;

    if (durable) {
        ray_fd_t tmp_fd = ray_file_open(tmp_path, RAY_OPEN_READ | RAY_OPEN_WRITE);
        if (tmp_fd == RAY_FD_INVALID) { err = RAY_ERR_IO; goto fail_tmp; }
        err = ray_file_sync(tmp_fd);
        ray_file_close(tmp_fd);
        if (err != RAY_OK) goto fail_tmp;
    }

    err = ray_file_rename(tmp_path, dom->path);
    if (err != RAY_OK) goto fail_tmp;

    struct stat persisted_st;
    ray_file_id_t persisted_id = dom_stat_id(stat(dom->path, &persisted_st) == 0 ? &persisted_st : NULL);
    dom_lock();
    dom->disk_count = count;
    dom->disk_size = written_size;
    dom->disk_end = written_size;
    dom->disk_id = persisted_id;
    dom_ck_free(&dom->wck);
    dom->wck = tail;
    dom_unlock();
    tail.v = NULL;

    if (durable) {
        err = ray_file_sync_dir(dom->path);
        if (err != RAY_OK) {
            ray_file_unlock(lock_fd);
            ray_file_close(lock_fd);
            return err;
        }
    }
    /* durable: all on media; else a new file that nothing has synced */
    dom_lock();
    dom->sync_count = durable ? count : 0;
    dom_unlock();

    dom_flush_index(dom, count, written_size);
    ray_file_unlock(lock_fd);
    ray_file_close(lock_fd);
    return RAY_OK;

fail_tmp:
    dom_ck_free(&tail);
    remove(tmp_path);
    ray_file_unlock(lock_fd);
    ray_file_close(lock_fd);
    return err;
}

static bool dom_fseek(FILE* f, int64_t off) {
#ifdef RAY_OS_WINDOWS
    return _fseeki64(f, off, SEEK_SET) == 0;
#else
    return fseeko(f, (off_t)off, SEEK_SET) == 0;
#endif
}

/* Cut the file of `f` to `len` bytes. */
static bool dom_ftruncate(FILE* f, int64_t len) {
    if (fflush(f) != 0) return false;
#ifdef RAY_OS_WINDOWS
    return _chsize_s(_fileno(f), len) == 0;
#else
    return ftruncate(fileno(f), (off_t)len) == 0;
#endif
}

static ray_err_t dom_sync_dir(const char* path) {
    dom_event(RAY_SYM_DOMAIN_EV_SYNC_DIR, path);
    return ray_file_sync_dir(path);
}

/* Sync the file at `path` to media. */
static ray_err_t dom_sync_path(const char* path) {
    dom_event(RAY_SYM_DOMAIN_EV_SYNC_FILE, path);
    ray_fd_t fd = ray_file_open(path, RAY_OPEN_READ | RAY_OPEN_WRITE);
    if (fd == RAY_FD_INVALID) return RAY_ERR_IO;
    ray_err_t err = ray_file_sync(fd);
    ray_file_close(fd);
    return err;
}

ray_err_t ray_sym_domain_flush_append(ray_sym_domain_t* dom, bool durable) {
    if (!dom) return RAY_ERR_TYPE;
    if (dom->kind == DOM_RUNTIME) return RAY_OK;
    if (dom->kind == DOM_IMPORT) return ray_symimp_sync(dom->imp, durable);
    if (!dom->path) return RAY_ERR_DOMAIN;
    if (dom->replaced) return RAY_ERR_CORRUPT;   /* the path holds another file */

    /* Nothing to write, and (durable) nothing written earlier left unsynced:
     * no write and no sync. */
    dom_lock();
    bool dirty = atomic_load_explicit(&dom->count, memory_order_relaxed) != dom->disk_count ||
                 (durable && dom->sync_count != dom->disk_count);
    dom_unlock();
    if (!dirty) return RAY_OK;

    char lock_path[1024];
    if (snprintf(lock_path, sizeof(lock_path), "%s.lk", dom->path) >= (int)sizeof(lock_path))
        return RAY_ERR_IO;
    ray_fd_t lock_fd = ray_file_open(lock_path,
                                     RAY_OPEN_READ | RAY_OPEN_WRITE | RAY_OPEN_CREATE);
    if (lock_fd == RAY_FD_INVALID) return RAY_ERR_IO;
    ray_err_t err = ray_file_lock_ex(lock_fd);
    if (err != RAY_OK) { ray_file_close(lock_fd); return err; }

    /* Only the entries past the persisted prefix are written: appended
     * atoms (never NULL), read under the flock as in ray_sym_domain_flush. */
    dom_lock();
    int64_t count = atomic_load_explicit(&dom->count, memory_order_relaxed);
    int64_t disk_count = dom->disk_count;
    size_t  disk_size  = dom->disk_size;
    size_t  disk_end   = dom->disk_end;
    int64_t sync_count = dom->sync_count;
    dom_dir_t* dir = atomic_load_explicit(&dom->atoms, memory_order_relaxed);
    dom_unlock();
    if (count == disk_count) {
        /* all written; the earlier non-durable flushes' bytes are synced now */
        if (durable && sync_count != disk_count) {
            err = dom_sync_path(dom->path);
            if (err == RAY_OK) err = dom_sync_dir(dom->path);
            if (err == RAY_OK) {
                dom_lock();
                dom->sync_count = disk_count;
                dom_unlock();
            }
        }
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return err;
    }

    /* The file must still be the persisted size: anything else is another
     * writer.  A new file is made whole and renamed in (ray_sym_domain_flush):
     * a failure then leaves no file, where one made in place would be left
     * holding no count. */
    struct stat st;
    if (disk_count == 0 || stat(dom->path, &st) != 0 || (size_t)st.st_size != disk_size) {
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return disk_count == 0 ? ray_sym_domain_flush(dom, durable) : RAY_ERR_CORRUPT;
    }
    FILE* f = fopen(dom->path, "rb+");
    if (!f) { ray_file_unlock(lock_fd); ray_file_close(lock_fd); return RAY_ERR_IO; }
    /* The header must still count what this domain persisted: the bytes past
     * disk_end are cut below as a torn tail, and with a later count they are
     * another process's committed records (its append wrote them before this
     * domain's open read the count, and its count after). */
    uint32_t fmagic = 0;
    int64_t fcount = -1;
    if (fread(&fmagic, 4, 1, f) != 1 || fread(&fcount, 8, 1, f) != 1 ||
        fmagic != (dom->z ? DOMAIN_STRZ_MAGIC : DOMAIN_STRL_MAGIC) || fcount != disk_count) {
        fclose(f);
        ray_file_unlock(lock_fd);
        ray_file_close(lock_fd);
        return RAY_ERR_CORRUPT;   /* another writer */
    }
    size_t size = disk_end;
    if (disk_size > disk_end && !dom_ftruncate(f, (int64_t)disk_end)) {
        err = RAY_ERR_IO;   /* the tail of a torn append goes before the new records */
    } else if (!dom_fseek(f, (int64_t)disk_end)) {
        err = RAY_ERR_IO;
    }
    dom_ck_t tail = {0};
    enum { FLUSH_BUF = 1u << 20 };
    uint8_t* wb = err == RAY_OK ? (uint8_t*)ray_sys_alloc(FLUSH_BUF) : NULL;
    uint8_t* zb = NULL;
    size_t zc = 0, wn = 0;
    if (err == RAY_OK && !wb) err = RAY_ERR_OOM;
    for (int64_t i = disk_count; err == RAY_OK && i < count; i++) {
        ray_t* s = dom_slot_get(dir, i);
        if (!s) { err = RAY_ERR_CORRUPT; break; }
        if (!(i % DOM_IX_STRIDE) && !dom_ck_push(&tail, size)) { err = RAY_ERR_OOM; break; }
        size_t slen = ray_str_len(s);
        if (slen > UINT32_MAX) { err = RAY_ERR_RANGE; break; }
        /* appended to a compressed file: coded with its table */
        const uint8_t* rb = dom_rec_bytes(dom, ray_str_ptr(s), slen, &zb, &zc, &slen);
        if (!rb) { err = RAY_ERR_OOM; break; }
        uint32_t len32 = (uint32_t)slen;
        if (wn + 4 + slen > FLUSH_BUF) {
            if (wn && fwrite(wb, 1, wn, f) != wn) { err = RAY_ERR_IO; break; }
            wn = 0;
        }
        if (4 + slen > FLUSH_BUF) {
            if (fwrite(&len32, 4, 1, f) != 1 || fwrite(rb, 1, slen, f) != slen) {
                err = RAY_ERR_IO;
                break;
            }
        } else {
            memcpy(wb + wn, &len32, 4);
            if (slen) memcpy(wb + wn + 4, rb, slen);
            wn += 4 + slen;
        }
        size += 4 + slen;
    }
    if (err == RAY_OK && wn && fwrite(wb, 1, wn, f) != wn) err = RAY_ERR_IO;
    ray_sys_free(wb);
    ray_sys_free(zb);
    /* The count is the commit point: a durable flush has the records on
     * media before it is written, so a power loss leaves either the old
     * count (the records past it are ignored by the next open) or a count
     * whose records are all there. */
    if (err == RAY_OK && fflush(f) != 0) err = RAY_ERR_IO;
    if (err == RAY_OK && durable) err = dom_sync_path(dom->path);
    bool counted = false, cut = false;
    if (err == RAY_OK) {
        if (!dom_fseek(f, 4) || fwrite(&count, 8, 1, f) != 1 || fflush(f) != 0) err = RAY_ERR_IO;
        else counted = true;
    }
    if (counted) dom_event(RAY_SYM_DOMAIN_EV_COUNT, dom->path);
    /* Failed before the count: the file goes back to what it was, the old
     * count over the old records and the new bytes cut (best effort), so a
     * retry finds it at its persisted size. */
    if (err != RAY_OK && !counted)
        cut = dom_fseek(f, 4) && fwrite(&disk_count, 8, 1, f) == 1 && dom_ftruncate(f, (int64_t)disk_end);
    /* start writing the new records back now, so a later durable flush
     * waits for little */
    if (err == RAY_OK && !durable)
        ray_file_writeback_start(fileno(f), (int64_t)disk_end, (int64_t)(size - disk_end));
    if (fclose(f) != 0 && err == RAY_OK) err = RAY_ERR_IO;
    /* The directory entry changes only when the file is made: synced once,
     * by the first durable flush after a non-durable or a new file's. */
    if (err == RAY_OK && durable) {
        err = dom_sync_path(dom->path);
        if (err == RAY_OK && (disk_count == 0 || sync_count == 0)) err = dom_sync_dir(dom->path);
    }
    /* Once the count is written the file holds the new records: the state
     * follows it even when a sync after fails (the entries left unsynced, so
     * a durable retry syncs them). */
    if (counted) {
        struct stat persisted_st;
        ray_file_id_t persisted_id = dom_stat_id(stat(dom->path, &persisted_st) == 0 ? &persisted_st : NULL);
        bool ck = true;
        dom_lock();
        dom->disk_count = count;
        dom->disk_size = size;
        dom->disk_end = size;
        if (err == RAY_OK && durable) dom->sync_count = count;
        dom->disk_id = persisted_id;
        for (int64_t k = 0; ck && k < tail.n; k++) ck = dom_ck_push(&dom->wck, tail.v[k]);
        if (!ck) dom_ck_free(&dom->wck);   /* no index from here on (the index is a cache) */
        dom_unlock();
        if (ck && err == RAY_OK) dom_flush_index(dom, count, size);
    } else if (cut) {
        /* The header rewrite and the cut moved the file's times: the file as
         * it is now, at the persisted size again, is the persisted one (a
         * cached open compares the path against this identity). */
        struct stat cut_st;
        bool whole = stat(dom->path, &cut_st) == 0 && (size_t)cut_st.st_size == disk_end;
        ray_file_id_t cut_id = dom_stat_id(whole ? &cut_st : NULL);
        dom_lock();
        dom->disk_size = disk_end;
        if (whole) dom->disk_id = cut_id;
        dom_unlock();
    }
    dom_ck_free(&tail);
    ray_file_unlock(lock_fd);
    ray_file_close(lock_fd);
    return err;
}

/* ---- compressing a symfile -------------------------------------------------- */

/* One window of the coding pass: chunk c holds the records of blocks
 * [k0 + c * cb, k0 + (c + 1) * cb), coded into out[c] (olen[c] bytes), the
 * offset of each of its blocks' first record in rel[c][]. */
typedef struct {
    const uint8_t*          map;
    const dom_ixb_t*        ib;
    int64_t                 n, count, k0, cb;
    uint64_t                end;
    const ray_fsst_table_t* t;
    const ray_fsst_index_t* ix;
    uint8_t**               out;
    size_t*                 cap;
    size_t*                 olen;
    uint64_t**              rel;
    uint64_t*               bh;    /* [n]: the coded blocks' content hashes, or NULL */
    _Atomic(bool)           oom;
} dom_zc_ctx_t;

static void dom_zc_chunk_fn(void* vctx, uint32_t wid, int64_t c0, int64_t c1) {
    (void)wid;
    dom_zc_ctx_t* x = (dom_zc_ctx_t*)vctx;
    for (int64_t c = c0; c < c1; c++) {
        int64_t ka = x->k0 + c * x->cb, kb = ka + x->cb < x->n ? ka + x->cb : x->n;
        uint64_t lo = x->ib[ka].off, hi = kb < x->n ? x->ib[kb].off : x->end;
        uint8_t* out = dom_buf_need(&x->out[c], &x->cap[c], 2 * (size_t)(hi - lo) + 16);
        if (!out) { atomic_store_explicit(&x->oom, true, memory_order_relaxed); return; }
        const uint8_t* p = x->map + lo;
        size_t o = 0;
        int64_t ie = kb * DOM_IX_STRIDE < x->count ? kb * DOM_IX_STRIDE : x->count;
        for (int64_t i = ka * DOM_IX_STRIDE; i < ie; i++) {
            if (!(i % DOM_IX_STRIDE)) x->rel[c][i / DOM_IX_STRIDE - ka] = o;
            uint32_t l = dom_rd32(p);
            uint32_t cl = (uint32_t)ray_fsst_encode_ix(x->t, x->ix, p + 4, l, out + o + 4);
            memcpy(out + o, &cl, 4);
            o += 4 + cl;
            p += 4 + l;
        }
        x->olen[c] = o;
        /* the coded blocks' hashes, from the buffer: the file written from
         * it is not read again for its sidecar */
        for (int64_t k = ka; x->bh && k < kb; k++) {
            uint64_t a = x->rel[c][k - ka], b = k + 1 < kb ? x->rel[c][k + 1 - ka] : o;
            x->bh[k] = dom_bh_of(out + a, b - a);
        }
    }
}

ray_err_t ray_sym_domain_compress(const char* path) {
    if (!path) return RAY_ERR_TYPE;
    char* rpath = dom_resolve_path(path);
    if (!rpath) return RAY_ERR_IO;
    /* the file is replaced under its name: no domain may have it open */
    dom_lock();
    for (ray_sym_domain_t* d = g_domains; d; d = d->next)
        if (dom_path_eq(d->path, rpath)) { dom_unlock(); ray_sys_free(rpath); return RAY_ERR_DOMAIN; }
    dom_unlock();

    size_t size = 0;
    ray_file_id_t id;
    const uint8_t* map = (const uint8_t*)ray_vm_map_file_id(rpath, &size, &id);
    int64_t count = -1;
    if (map && size >= 12 && dom_rd32(map) == DOMAIN_STRL_MAGIC) memcpy(&count, map + 4, 8);
    if (count <= 0 || count > (int64_t)UINT32_MAX) {
        /* not a plain symfile with entries (a compressed one stays as it is) */
        if (map) ray_vm_unmap_file((void*)map, size);
        ray_sys_free(rpath);
        return RAY_OK;
    }
    ray_vm_advise_seq((void*)map, size);
    /* the block table: from the file's index, else one walk */
    dom_ixh_t hx;
    void* ixm = NULL;
    size_t ixs = 0;
    dom_blk_t* b = dom_ix_load(rpath, map, size, count, &id, &ixm, &ixs, &hx);
    if (!b) {
        b = dom_blk_new(count, true, false);
        size_t o = 12;
        dom_src_t src;
        if (b && !dom_src_open(&src, rpath, &id, size)) src = dom_src_map(map, size);
        bool walked = b && dom_blk_walk_src(&src, b, 0, &o, NULL) && o <= size;
        if (b) dom_src_close(&src);
        if (!walked) {
            ray_sys_free(b);
            ray_vm_unmap_file((void*)map, size);
            ray_sys_free(rpath);
            return b ? RAY_ERR_IO : RAY_ERR_OOM;
        }
        b->end = o;
    }
    ray_err_t err = RAY_OK;
    int64_t n = b->n;

    /* the training sample: every record of every sb-th block, some 1 MiB */
    int64_t sb = (int64_t)((b->end - 12) >> 20);
    if (sb < 1) sb = 1;
    int64_t sn = 0, scap = ((n + sb - 1) / sb) * DOM_IX_STRIDE;
    const uint8_t** sp = (const uint8_t**)ray_sys_alloc((size_t)scap * sizeof(*sp));
    uint32_t* sl = (uint32_t*)ray_sys_alloc((size_t)scap * sizeof(*sl));
    ray_fsst_table_t* t = (ray_fsst_table_t*)ray_sys_alloc(sizeof(*t));
    ray_fsst_index_t* tix = (ray_fsst_index_t*)ray_sys_alloc(sizeof(*tix));
    if (!sp || !sl || !t || !tix) err = RAY_ERR_OOM;
    for (int64_t k = 0; err == RAY_OK && k < n; k += sb) {
        const uint8_t* p = map + b->ib[k].off;
        int64_t ie = (k + 1) * DOM_IX_STRIDE < count ? (k + 1) * DOM_IX_STRIDE : count;
        for (int64_t i = k * DOM_IX_STRIDE; i < ie; i++) {
            sl[sn] = dom_rd32(p);
            sp[sn++] = p + 4;
            p += 4 + (size_t)dom_rd32(p);
        }
    }
    int tr = err == RAY_OK ? ray_fsst_train(sp, sl, sn, t) : 0;
    ray_sys_free(sp);
    ray_sys_free(sl);
    if (err == RAY_OK && tr < 0) err = RAY_ERR_OOM;
    bool code = err == RAY_OK && tr > 0;   /* no table: the file stays plain */

    char tp[PATH_MAX];
    uint64_t* ck = code ? (uint64_t*)ray_sys_alloc((size_t)n * sizeof(uint64_t)) : NULL;
    uint64_t* zbh = code ? (uint64_t*)ray_sys_alloc((size_t)n * sizeof(uint64_t)) : NULL;   /* best effort */
    if (code && (!ck || snprintf(tp, sizeof(tp), "%s.z.%llu.tmp", rpath, dom_pid()) >= (int)sizeof(tp)))
        err = ck ? RAY_ERR_IO : RAY_ERR_OOM;
    FILE* f = code && err == RAY_OK ? fopen(tp, "wb") : NULL;
    if (code && err == RAY_OK && !f) err = RAY_ERR_IO;
    uint64_t pos = DOM_Z_REC0;
    if (f) {
        ray_fsst_index_build(t, tix);
        uint32_t magic = DOMAIN_STRZ_MAGIC;
        if (fwrite(&magic, 4, 1, f) != 1 || fwrite(&count, 8, 1, f) != 1 ||
            fwrite(t, 1, DOM_Z_TAB, f) != DOM_Z_TAB)
            err = RAY_ERR_IO;
        /* windows of chunks of some 2 MiB of records, coded in parallel and
         * written in order */
        ray_pool_t* pool = ray_pool_get();
        uint32_t nw = pool ? ray_pool_total_workers(pool) : 1;
        int64_t cb = (int64_t)(((uint64_t)(2u << 20) * (uint64_t)n) / (b->end - 12));
        if (cb < 1) cb = 1;
        int64_t wn = 2 * (int64_t)nw < 64 ? 2 * (int64_t)nw : 64;
        dom_zc_ctx_t x;
        memset(&x, 0, sizeof(x));
        x.map = map; x.ib = b->ib; x.n = n; x.count = count; x.cb = cb; x.end = b->end;
        x.t = t; x.ix = tix; x.bh = zbh;
        x.out = (uint8_t**)ray_sys_alloc((size_t)wn * sizeof(uint8_t*));
        x.cap = (size_t*)ray_sys_alloc((size_t)wn * sizeof(size_t));
        x.olen = (size_t*)ray_sys_alloc((size_t)wn * sizeof(size_t));
        x.rel = (uint64_t**)ray_sys_alloc((size_t)wn * sizeof(uint64_t*));
        if (!x.out || !x.cap || !x.olen || !x.rel) err = RAY_ERR_OOM;
        for (int64_t c = 0; err == RAY_OK && c < wn; c++)
            if (!(x.rel[c] = (uint64_t*)ray_sys_alloc((size_t)cb * sizeof(uint64_t)))) err = RAY_ERR_OOM;
        for (int64_t k0 = 0; err == RAY_OK && k0 < n; k0 += wn * cb) {
            int64_t nc = (n - k0 + cb - 1) / cb;
            if (nc > wn) nc = wn;
            x.k0 = k0;
            if (pool && nc > 1) {
                ray_pool_dispatch_n(pool, dom_zc_chunk_fn, &x, (uint32_t)nc);
                /* a cancel skips the tasks: their records were never coded,
                 * and the file must not take the domain's place */
                if (dom_batch_cancelled(pool)) { err = RAY_ERR_CANCEL; break; }
            } else {
                dom_zc_chunk_fn(&x, 0, 0, nc);
            }
            if (atomic_load_explicit(&x.oom, memory_order_relaxed)) { err = RAY_ERR_OOM; break; }
            for (int64_t c = 0; c < nc; c++) {
                int64_t ka = k0 + c * cb, kb = ka + cb < n ? ka + cb : n;
                for (int64_t k = ka; k < kb; k++) ck[k] = pos + x.rel[c][k - ka];
                if (fwrite(x.out[c], 1, x.olen[c], f) != x.olen[c]) { err = RAY_ERR_IO; break; }
                pos += x.olen[c];
            }
        }
        for (int64_t c = 0; x.out && c < wn; c++) ray_sys_free(x.out[c]);
        for (int64_t c = 0; x.rel && c < wn; c++) ray_sys_free(x.rel[c]);
        ray_sys_free(x.out); ray_sys_free(x.cap); ray_sys_free(x.olen); ray_sys_free(x.rel);
        if (fclose(f) != 0 && err == RAY_OK) err = RAY_ERR_IO;
        /* the index describes the old file until it is written anew */
        if (err == RAY_OK) ray_sym_domain_index_remove(rpath);
        if (err == RAY_OK) err = ray_file_rename(tp, rpath);
        if (err != RAY_OK) remove(tp);
    }
    if (code && err == RAY_OK && pos >= dom_ix_min()) {
        size_t zsize = 0;
        ray_file_id_t zid;
        const uint8_t* zmap = (const uint8_t*)ray_vm_map_file_id(rpath, &zsize, &zid);
        if (zmap) {
            /* the lengths are the strings', as before: the old table's */
            dom_lsrc_t ls = { b->ib, count, NULL };
            dom_ix_save(rpath, zmap, zsize, ck, n, &ls, count, zsize, &zid, zbh);
            ray_vm_unmap_file((void*)zmap, zsize);
        }
    }
    ray_sys_free(ck);
    ray_sys_free(zbh);
    ray_sys_free(t);
    ray_sys_free(tix);
    ray_sys_free(b);
    if (ixm) ray_vm_unmap_file(ixm, ixs);
    ray_vm_unmap_file((void*)map, size);
    ray_sys_free(rpath);
    return err;
}

/* ---- RAY_SYM_AUDIT ----------------------------------------------------------- */

/* Cached at ray_sym_init (table/sym.c) from the RAY_SYM_AUDIT env var. */
uint8_t ray_g_sym_audit = 0;

void ray_sym_audit_cell(ray_t* vec, int64_t row, int64_t pos, ray_t* resolved) {
    ray_sym_domain_t* dom = ray_sym_vec_domain(vec);
    int64_t count = ray_sym_domain_count(dom);
    if (resolved != NULL && pos >= 0 && pos < count) return;

    fprintf(stderr,
            "rayforce: RAY_SYM_AUDIT violation: vec=%p type=%d attrs=0x%02x "
            "len=%lld row=%lld pos=%lld domain=%p (%s) count=%lld resolved=%p\n",
            (void*)vec, (int)vec->type, (unsigned)vec->attrs,
            (long long)vec->len, (long long)row, (long long)pos,
            (void*)dom,
            dom == ray_sym_runtime_domain() ? "runtime"
                : (ray_sym_domain_path(dom) ? ray_sym_domain_path(dom) : "file"),
            (long long)count, (void*)resolved);
    abort();
}
