/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.
 *
 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:
 *
 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

#if defined(__linux__)
#  define _GNU_SOURCE
#endif
#include "symimp.h"
#include "domain.h"   /* the record index written at the final sync */
#include "ops/hash.h"   /* ray_hash_bytes: position 0 is "" */

#if defined(RAY_OS_LINUX) || defined(RAY_OS_MACOS) || defined(__linux__) || defined(__APPLE__)

#include "core/platform.h"
#include "mem/sys.h"
#include "store/fileio.h"   /* ray_file_sync_dir */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>   /* getenv: whether the counts are kept */
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define SI_MAGIC     0x4C525453U          /* "STRL", the symbol file's magic */
#define SI_HEAD      12                   /* magic + count */
#define SI_SHARD_LOG 10
#define SI_SHARDS    (1 << SI_SHARD_LOG)  /* by the 64-bit hash's top bits */
#define SI_TAB0      1024                 /* initial slots per shard */
#define SI_OFF_LOG   20                   /* offsets in chunks of 2^20 */
#define SI_OFF_CHUNKS 4096                /* 2^32 entries at most */
#define SI_GROW_MIN  ((int64_t)1 << 20)
#define SI_GROW_MAX  ((int64_t)1 << 30)
#define SI_MAP0      ((size_t)1 << 30)    /* the first mapping's bytes, with no bound given */
#define SI_MAPS      24                   /* mappings a dictionary keeps: each 4x the last */

#define SI_BATCH     8192                 /* strings deduplicated together */
#define SI_FIN       256                  /* runs of final positions tracked apart */
#define SI_BH_LOG    16                   /* block hashes in chunks of 2^16 */
#define SI_BH_CHUNKS 4096                 /* 2^32 entries / 28 a block, and room */
_Static_assert(SI_BATCH <= 65535, "a batch's dedupe slots hold uint16 indexes");

/* ray_symimp_stats counters: a batch sums them locally and adds them once */
enum { SI_ST_STRINGS, SI_ST_DEDUP, SI_ST_PROBES, SI_ST_HITS, SI_ST_ADDED,
       SI_ST_SLOTS, SI_ST_FALSE, SI_ST_GROWS, SI_ST_GROWB, SI_ST_N };

/* An index entry is (tag << 32) | (position + 1), 0 an empty slot; the tag
 * is the 64-bit hash's low 32 bits, of which the low log2(slots) give the
 * home slot (and the slot again in a table twice the size).  The shard comes
 * from the top bits, outside the tag, so two strings of one home slot are
 * told apart by 32 - log2(slots) tag bits (15 at 2^17 slots) before their
 * bytes are compared; a shard taken from the tag's own top bits left 10
 * fewer. */
static inline uint32_t si_shard_of(uint64_t h) { return (uint32_t)(h >> (64 - SI_SHARD_LOG)); }
typedef struct si_tab_s {
    uint64_t         mask;
    struct si_tab_s* next;         /* retired: the next one retired with it */
    _Atomic(uint64_t) e[];
} si_tab_t;
typedef struct {
    _Atomic(si_tab_t*) tab;
    int64_t            used;      /* under lock */
} si_shard_t;

struct ray_symimp_s {
    char*    path;                 /* the file, opened by each step that needs a
                                    * descriptor (si_open): an import holds one
                                    * dictionary a symbol column, and no
                                    * descriptor stays open for one */
    /* The file, mapped over `reserve` bytes.  A file past them is mapped
     * again, 4 times as large (si_remap): the mappings before stay until
     * free, so a pointer into one stays good, and a record placed past the
     * last one's end was reserved after the new one was published, so its
     * reader loads that one (si_map).  An import holds one dictionary a
     * symbol column: each maps the bytes its file may take (the caller's
     * bound), not a terabyte each. */
    _Atomic(uint8_t*) map;
    size_t   reserve;
    uint8_t* maps[SI_MAPS];        /* the earlier mappings and their sizes */
    size_t   map_size[SI_MAPS];
    int      nmaps;
    pthread_mutex_t alock;         /* every change: positions, records, the file
                                    * size and the shard tables */
    int64_t  count;
    int64_t  tail;                 /* bytes of records + header */
    _Atomic(int64_t) fsize;        /* the file's current length */
    int64_t  synced;               /* bytes whose writeback was started */
    int64_t  ix_count, ix_tail;    /* the last durable sync's: its index is
                                    * written at free when nothing came after */
    int64_t  hfull;                /* the count whose blocks' hashes are all in bh, or 0 */
    _Atomic(int64_t)* count_out;
    /* A replaced shard table may still be read by a lock-free lookup that
     * loaded it.  Lookups register in the parity of the epoch they start
     * in; a table retired in epoch e is freed once the epoch has moved
     * past e + 1, which it only does when no lookup of the other parity
     * is left (si_reclaim). */
    _Atomic(uint64_t) epoch;
    _Atomic(int64_t)  active[2];
    si_tab_t*        retired[2];  /* under alock, by the parity retired in */
    uint64_t* offc[SI_OFF_CHUNKS]; /* record offset of each position */
    _Atomic(bool) io_failed;       /* opening, growing or mapping the file failed
                                    * (ray_symimp_io_failed) */
    _Atomic(bool) reserved;        /* ray_symimp_reserve used: the shard
                                    * tables no longer cover every record.
                                    * Set under alock before active[] is
                                    * read there; a lookup reads it after
                                    * registering in active[] (si_batch) */
    si_shard_t shards[SI_SHARDS];
    /* The index blocks' content hashes (the hash sidecar's, domain.h),
     * taken from the mapping as runs of positions get their final records
     * (ray_symimp_final), while their pages are still in memory: the
     * finished file is not read again for them.  Under hlock. */
    pthread_mutex_t hlock;
    bool      hlock_ok;
    bool      hoff;                /* an allocation failed: no hashes (the index's writer reads the file) */
    uint64_t* bhc[SI_BH_CHUNKS];   /* block k's hash, where its bit of hbc is set */
    uint64_t* hbc[SI_BH_CHUNKS];
    int64_t   bchunks;
    uint64_t* bh_all;              /* the finished file's, every block's (the last durable sync's) */
    struct { int64_t lo, hi, done; } fin[SI_FIN];   /* runs of final positions; blocks below `done` taken */
    int       nfin;
    int64_t   res0;                /* the count at the first reservation */
    bool     stats;                /* RAY_CSV_TRACE at create: the counts below are kept */
    _Atomic(int64_t) st[SI_ST_N];  /* ray_symimp_stats, past what lookups read */
};

/* The slots start empty because ray_sys_alloc memory reads zero: a fresh
 * anonymous mapping or a new preallocated spill file, never a recycled
 * block (the contract in mem/sys.h).  Zeroing them again would be a pass
 * over the whole table before the rehash writes it, and on a spill file its
 * dirty pages could go to disk as zeros before the rehash dirties them
 * again. */
static si_tab_t* si_tab_new(uint64_t cap) {
    si_tab_t* t = (si_tab_t*)ray_sys_alloc(sizeof(si_tab_t) + (size_t)cap * sizeof(uint64_t));
    if (!t) return NULL;
    t->mask = cap - 1;
    t->next = NULL;
    return t;
}

static inline uint8_t* si_map(const ray_symimp_t* m) {
    return atomic_load_explicit(&((ray_symimp_t*)m)->map, memory_order_acquire);
}

static inline uint64_t si_off(const ray_symimp_t* m, int64_t pos) {
    return m->offc[pos >> SI_OFF_LOG][pos & ((1 << SI_OFF_LOG) - 1)];
}

static inline bool si_eq(const ray_symimp_t* m, int64_t pos, const char* s, size_t len) {
    const uint8_t* r = si_map(m) + si_off(m, pos);
    uint32_t l;
    memcpy(&l, r, 4);
    return l == len && (len == 0 || memcmp(r + 4, s, len) == 0);
}

/* A lookup in shard table t.  st NULL: no counts; si_find is inlined, so a
 * caller passing NULL as such has none of them in its probe loop. */
RAY_INLINE int64_t si_find(const ray_symimp_t* m, const si_tab_t* t, uint32_t tag,
                          const char* s, size_t len, int64_t* st) {
    uint64_t slot = tag & t->mask;
    for (;;) {
        uint64_t e = atomic_load_explicit(&t->e[slot], memory_order_acquire);
        if (st) st[SI_ST_SLOTS]++;
        if (!e) return -1;
        if ((uint32_t)(e >> 32) == tag) {
            int64_t pos = (int64_t)(uint32_t)e - 1;
            if (si_eq(m, pos, s, len)) return pos;
            if (st) st[SI_ST_FALSE]++;
        }
        slot = (slot + 1) & t->mask;
    }
}

static void si_put(si_tab_t* t, uint64_t e) {
    uint64_t slot = (uint32_t)(e >> 32) & t->mask;
    while (atomic_load_explicit(&t->e[slot], memory_order_relaxed)) slot = (slot + 1) & t->mask;
    atomic_store_explicit(&t->e[slot], e, memory_order_release);
}

/* A failure of the file that fails the caller, recorded so that it is told
 * from an allocation's (ray_symimp_io_failed); a best-effort step that
 * fails (a writeback, a remap with room left) records none. */
static bool si_io_fail(const ray_symimp_t* m) {
    atomic_store_explicit(&((ray_symimp_t*)m)->io_failed, true, memory_order_relaxed);
    return false;
}

static int si_open(const ray_symimp_t* m) {
    int fd;
    do fd = open(m->path, O_RDWR | O_CLOEXEC); while (fd < 0 && errno == EINTR);
    return fd;
}

bool ray_symimp_io_failed(const ray_symimp_t* m) {
    return m && atomic_load_explicit(&m->io_failed, memory_order_relaxed);
}

/* Under alock: the file mapped over at least `need` bytes, a new mapping 4
 * times the last (or more) when the last is short; the last is kept. */
static bool si_remap(ray_symimp_t* m, int64_t need) {
    if (need <= 0 || (size_t)need <= m->reserve) return true;
    if (m->nmaps == SI_MAPS) return false;
    size_t size = m->reserve;
    while (size < (size_t)need) {
        if (size > ((size_t)1 << 50)) return false;
        size *= 4;
    }
    int fd = si_open(m);
    if (fd < 0) return false;
    void* p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return false;
    m->maps[m->nmaps] = si_map(m);
    m->map_size[m->nmaps++] = m->reserve;
    atomic_store_explicit(&m->map, (uint8_t*)p, memory_order_release);
    m->reserve = size;
    return true;
}

/* The file grown to `want` bytes.  The blocks are allocated, where the
 * filesystem can, so a full disk fails here rather than as a fault on a
 * later write through the mapping. */
static bool si_grow(ray_symimp_t* m, int64_t want) {
    int fd = si_open(m);
    if (fd < 0) return si_io_fail(m);
    bool ok = false;
#if defined(__linux__)
    ok = fallocate(fd, 0, (off_t)m->fsize, (off_t)(want - m->fsize)) == 0;
    if (!ok && errno != EOPNOTSUPP) { close(fd); return si_io_fail(m); }
#endif
    if (!ok) ok = ftruncate(fd, (off_t)want) == 0;
    close(fd);
    return ok || si_io_fail(m);
}

/* Room for `bytes` more record bytes: the next position and its offset.
 * The file grows ahead of the tail (the mapping covers it already).
 * Under alock. */
static bool si_reserve(ray_symimp_t* m, size_t bytes, int64_t* pos, int64_t* off) {
    if (m->count >= (int64_t)UINT32_MAX - 1) return false;
    int64_t p = m->count, chunk = p >> SI_OFF_LOG;
    if (!m->offc[chunk]) {
        m->offc[chunk] = (uint64_t*)ray_sys_alloc(((size_t)1 << SI_OFF_LOG) * sizeof(uint64_t));
        if (!m->offc[chunk]) return false;
    }
    if (m->tail + (int64_t)bytes > m->fsize) {
        int64_t grow = m->fsize < SI_GROW_MIN ? SI_GROW_MIN : m->fsize > SI_GROW_MAX ? SI_GROW_MAX : m->fsize;
        int64_t need = m->tail + (int64_t)bytes, want = need + grow;
        /* mapped again only for bytes past the mapping: the slack ahead
         * of the tail stops at its end, so a file within the caller's
         * bound keeps the one mapping */
        if ((size_t)need > m->reserve) (void)si_remap(m, want);
        if ((size_t)want > m->reserve) want = (int64_t)m->reserve;
        if (want < need) return si_io_fail(m);   /* not mapped again past the mapping */
        if (!si_grow(m, want)) return false;
        m->fsize = want;
    }
    *pos = p; *off = m->tail;
    m->offc[chunk][p & ((1 << SI_OFF_LOG) - 1)] = (uint64_t)m->tail;
    m->tail += (int64_t)bytes;
    m->count = p + 1;
    atomic_store_explicit(m->count_out, p + 1, memory_order_release);
    return true;
}

/* Under alock: the string is not in the shard; append it. */
static int64_t si_add(ray_symimp_t* m, si_shard_t* sh, uint32_t tag, const char* s, size_t len,
                      int64_t* st) {
    /* a symbol is a name: no new one with a NUL byte (table/sym.h) */
    if (len && memchr(s, 0, len)) return -1;
    si_tab_t* t = atomic_load_explicit(&sh->tab, memory_order_relaxed);
    if ((uint64_t)(sh->used + 1) * 2 > t->mask + 1) {
        si_tab_t* nt = si_tab_new((t->mask + 1) * 2);
        if (!nt) return -1;
        if (st) { st[SI_ST_GROWS]++; st[SI_ST_GROWB] += (int64_t)((t->mask + 1) * sizeof(uint64_t)); }
        for (uint64_t i = 0; i <= t->mask; i++) {
            uint64_t e = atomic_load_explicit(&t->e[i], memory_order_relaxed);
            if (e) si_put(nt, e);
        }
        atomic_store_explicit(&sh->tab, nt, memory_order_seq_cst);
        uint64_t ep = atomic_load_explicit(&m->epoch, memory_order_relaxed) & 1;
        t->next = m->retired[ep]; m->retired[ep] = t;
        t = nt;
    }
    int64_t pos, off;
    if (!si_reserve(m, 4 + len, &pos, &off)) return -1;
    uint32_t l32 = (uint32_t)len;
    uint8_t* map = si_map(m);
    memcpy(map + off, &l32, 4);
    if (len) memcpy(map + off + 4, s, len);
    si_put(t, ((uint64_t)tag << 32) | (uint64_t)(pos + 1));
    sh->used++;
    if (st) st[SI_ST_ADDED]++;
    return pos;
}

/* Under alock: take the tables no lookup can still hold and move the
 * epoch on, unless a lookup of the other parity is still running.  The
 * caller frees what it gets back after unlocking. */
static si_tab_t* si_reclaim(ray_symimp_t* m) {
    uint64_t e = atomic_load_explicit(&m->epoch, memory_order_relaxed);
    if (atomic_load_explicit(&m->active[(e + 1) & 1], memory_order_seq_cst) != 0) return NULL;
    si_tab_t* done = m->retired[(e + 1) & 1];
    m->retired[(e + 1) & 1] = NULL;
    atomic_store_explicit(&m->epoch, e + 1, memory_order_seq_cst);
    return done;
}

/* The lock-free lookups of a batch's first occurrences; its misses.  st
 * NULL: no counts (inlined into each call, so that loop has none). */
RAY_INLINE int64_t si_lookups(const ray_symimp_t* m, int64_t n, const char* const* strs, const size_t* lens,
                              const uint64_t* hashes, const uint16_t* first, int64_t* out_pos, int64_t* st) {
    int64_t miss = 0;
    for (int64_t i = 0; i < n; i++) {
        if (first[i] != i) continue;
        const si_shard_t* sh = &m->shards[si_shard_of(hashes[i])];
        out_pos[i] = si_find(m, atomic_load_explicit(&sh->tab, memory_order_acquire), (uint32_t)hashes[i],
                             strs[i] ? strs[i] : "", strs[i] ? lens[i] : 0, st);
        if (st) st[SI_ST_PROBES]++;
        if (out_pos[i] < 0) miss++;
    }
    return miss;
}

/* Up to SI_BATCH strings.  Equal strings of the batch are looked up once
 * (a column's neighbouring rows repeat), each against the batch's own
 * bytes rather than a record of the file.  Hits are found without a lock.
 * The batch's misses are added together under alock: the lock is taken
 * once per batch rather than per string, and the new strings get
 * neighbouring positions, as the ordinary domain's batch commit gives
 * them (a column's rows then index nearby positions, which its lookups
 * over the vocabulary feel). */
static bool si_batch(ray_symimp_t* m, int64_t n, const char* const* strs,
                     const size_t* lens, const uint64_t* hashes, int64_t* out_pos) {
    uint16_t loc[2 * SI_BATCH];    /* batch slot -> first such string + 1 */
    uint16_t first[SI_BATCH];
    uint32_t lmask = 15;
    while (lmask + 1 < (uint32_t)(2 * n)) lmask = lmask * 2 + 1;
    memset(loc, 0, (size_t)(lmask + 1) * sizeof(loc[0]));
    for (int64_t i = 0; i < n; i++) {
        size_t len = strs[i] ? lens[i] : 0;
        if (len > UINT32_MAX - 4) return false;
        const char* s = strs[i] ? strs[i] : "";
        uint32_t slot = (uint32_t)hashes[i] & lmask;
        for (;;) {
            uint16_t j1 = loc[slot];
            if (!j1) { loc[slot] = (uint16_t)(i + 1); first[i] = (uint16_t)i; break; }
            int64_t j = j1 - 1;
            size_t jl = strs[j] ? lens[j] : 0;
            if (hashes[j] == hashes[i] && jl == len &&
                (len == 0 || memcmp(strs[j], s, len) == 0)) { first[i] = (uint16_t)j; break; }
            slot = (slot + 1) & lmask;
        }
    }
    int64_t miss = 0, st[SI_ST_N] = {0};
    uint64_t e;
    for (;;) {
        e = atomic_load_explicit(&m->epoch, memory_order_seq_cst);
        atomic_fetch_add_explicit(&m->active[e & 1], 1, memory_order_seq_cst);
        if (atomic_load_explicit(&m->epoch, memory_order_seq_cst) == e) break;
        atomic_fetch_sub_explicit(&m->active[e & 1], 1, memory_order_release);
    }
    /* Registered, then the reservation read (both seq_cst, as the
     * reservation's store and its read of active[] are): either the
     * reservation sees this lookup and keeps the tables, or this lookup
     * sees the reservation and reads none. */
    if (atomic_load_explicit(&m->reserved, memory_order_seq_cst)) {
        atomic_fetch_sub_explicit(&m->active[e & 1], 1, memory_order_release);
        return false;
    }
    /* the counts only when kept (ray_symimp_stats, RAY_CSV_TRACE at create):
     * otherwise a lookup touches none of them */
    int64_t* sp = m->stats ? st : NULL;
    miss = sp ? si_lookups(m,n,strs,lens,hashes,first,out_pos,st) : si_lookups(m,n,strs,lens,hashes,first,out_pos,NULL);
    atomic_fetch_sub_explicit(&m->active[e & 1], 1, memory_order_release);
    if (sp) {
        st[SI_ST_STRINGS] = n;
        st[SI_ST_DEDUP] = n - st[SI_ST_PROBES];
        st[SI_ST_HITS] = st[SI_ST_PROBES] - miss;
    }
    bool ok = true;
    si_tab_t* done = NULL;
    if (miss) {
        pthread_mutex_lock(&m->alock);
        /* reserved since the lookups: no string added (the tables may be gone) */
        if (atomic_load_explicit(&m->reserved, memory_order_relaxed)) ok = false;
        for (int64_t i = 0; i < n && ok; i++) {
            if (first[i] != i || out_pos[i] >= 0) continue;
            uint32_t tag = (uint32_t)hashes[i];
            const char* s = strs[i] ? strs[i] : "";
            size_t len = strs[i] ? lens[i] : 0;
            si_shard_t* sh = &m->shards[si_shard_of(hashes[i])];
            int64_t pos = si_find(m, atomic_load_explicit(&sh->tab, memory_order_relaxed), tag, s, len, sp);
            if (pos < 0) pos = si_add(m, sh, tag, s, len, sp);
            if (pos < 0) ok = false;
            else out_pos[i] = pos;
        }
        done = si_reclaim(m);
        pthread_mutex_unlock(&m->alock);
    }
    for (int k = 0; sp && k < SI_ST_N; k++)
        if (st[k]) atomic_fetch_add_explicit(&m->st[k], st[k], memory_order_relaxed);
    for (si_tab_t* t = done; t;) { si_tab_t* nx = t->next; ray_sys_free(t); t = nx; }
    for (int64_t i = 0; ok && i < n; i++) if (first[i] != i) out_pos[i] = out_pos[first[i]];
    return ok;
}

bool ray_symimp_intern_batch(ray_symimp_t* m, int64_t n, const char* const* strs,
                             const size_t* lens, const uint64_t* hashes,
                             int64_t* out_pos) {
    /* its index misses the reserved records (si_batch checks again, safely) */
    if (atomic_load_explicit(&m->reserved, memory_order_relaxed)) return false;
    for (int64_t o = 0; o < n; o += SI_BATCH)
        if (!si_batch(m, n - o < SI_BATCH ? n - o : SI_BATCH, strs + o, lens + o, hashes + o, out_pos + o))
            return false;
    return true;
}

bool ray_symimp_add_batch(ray_symimp_t* m, int64_t n, const char* const* strs,
                          const size_t* lens, const uint64_t* hashes, int64_t* out_pos) {
    for (int64_t o = 0; o < n; o += SI_BATCH) {
        int64_t k = n - o < SI_BATCH ? n - o : SI_BATCH;
        bool ok = true;
        pthread_mutex_lock(&m->alock);
        if (atomic_load_explicit(&m->reserved, memory_order_relaxed)) ok = false;
        /* a named array, not a compound literal in the ?: arm, which the
         * static analyser cannot parse (#1717); zeroed each batch as before */
        int64_t counts[SI_ST_N] = {0};
        int64_t* sp = m->stats ? counts : NULL;
        for (int64_t i = o; i < o + k && ok; i++) {
            const char* s = strs[i] ? strs[i] : "";
            size_t len = strs[i] ? lens[i] : 0;
            if (len > UINT32_MAX - 4) { ok = false; break; }
            si_shard_t* sh = &m->shards[si_shard_of(hashes[i])];
            int64_t pos = si_find(m, atomic_load_explicit(&sh->tab, memory_order_relaxed), (uint32_t)hashes[i], s, len, sp);
            if (pos < 0) pos = si_add(m, sh, (uint32_t)hashes[i], s, len, sp);
            if (pos < 0) ok = false;
            else out_pos[i] = pos;
        }
        si_tab_t* done = si_reclaim(m);
        pthread_mutex_unlock(&m->alock);
        for (int j = 0; sp && j < SI_ST_N; j++)
            if (sp[j]) atomic_fetch_add_explicit(&m->st[j], sp[j], memory_order_relaxed);
        for (si_tab_t* t = done; t;) { si_tab_t* nx = t->next; ray_sys_free(t); t = nx; }
        if (!ok) return false;
    }
    return true;
}

bool ray_symimp_find_batch(ray_symimp_t* m, int64_t n, const char* const* strs,
                           const size_t* lens, const uint64_t* hashes, int64_t* out_pos) {
    uint64_t e;
    for (;;) {   /* registered as si_batch's lookups are */
        e = atomic_load_explicit(&m->epoch, memory_order_seq_cst);
        atomic_fetch_add_explicit(&m->active[e & 1], 1, memory_order_seq_cst);
        if (atomic_load_explicit(&m->epoch, memory_order_seq_cst) == e) break;
        atomic_fetch_sub_explicit(&m->active[e & 1], 1, memory_order_release);
    }
    bool ok = !atomic_load_explicit(&m->reserved, memory_order_seq_cst);
    for (int64_t i = 0; ok && i < n; i++) {
        const si_shard_t* sh = &m->shards[si_shard_of(hashes[i])];
        out_pos[i] = si_find(m, atomic_load_explicit(&sh->tab, memory_order_acquire), (uint32_t)hashes[i],
                             strs[i] ? strs[i] : "", strs[i] ? lens[i] : 0, NULL);
    }
    atomic_fetch_sub_explicit(&m->active[e & 1], 1, memory_order_release);
    return ok;
}

bool ray_symimp_reserve(ray_symimp_t* m, int64_t n, int64_t bytes, int64_t* pos0, int64_t* off0) {
    if (n < 0 || bytes < 0) return false;
    pthread_mutex_lock(&m->alock);
    bool ok = m->count + n <= (int64_t)UINT32_MAX - 1 && (si_remap(m, m->tail + bytes) || si_io_fail(m));
    for (int64_t c = m->count >> SI_OFF_LOG; ok && n && c <= (m->count + n - 1) >> SI_OFF_LOG; c++)
        if (!m->offc[c]) {
            m->offc[c] = (uint64_t*)ray_sys_alloc(((size_t)1 << SI_OFF_LOG) * sizeof(uint64_t));
            ok = m->offc[c] != NULL;
        }
    if (ok && m->tail + bytes > m->fsize) {
        int64_t want = m->tail + bytes + SI_GROW_MIN;
        if ((size_t)want > m->reserve) want = (int64_t)m->reserve;
        ok = si_grow(m, want);
        if (ok) m->fsize = want;
    }
    bool first = ok && !atomic_load_explicit(&m->reserved, memory_order_relaxed);
    if (first) m->res0 = m->count;   /* the records before it are all written */
    if (first) atomic_store_explicit(&m->reserved, true, memory_order_seq_cst);
    if (first &&
        !atomic_load_explicit(&m->active[0], memory_order_seq_cst) &&
        !atomic_load_explicit(&m->active[1], memory_order_seq_cst)) {
        /* From the first reservation on the shard tables are never read
         * again (a lookup that registers from now on sees `reserved`, one
         * registered before is counted above; adds check it under alock):
         * their memory goes back now, not when the dictionary is freed,
         * which leaves it to the grouped passes that follow.  A lookup in
         * flight keeps them to ray_symimp_free. */
        for (int i = 0; i < SI_SHARDS; i++) {
            ray_sys_free(atomic_load_explicit(&m->shards[i].tab, memory_order_relaxed));
            atomic_store_explicit(&m->shards[i].tab, NULL, memory_order_relaxed);
            m->shards[i].used = 0;
        }
        for (int k = 0; k < 2; k++) {
            for (si_tab_t* t = m->retired[k]; t;) { si_tab_t* nx = t->next; ray_sys_free(t); t = nx; }
            m->retired[k] = NULL;
        }
    }
    if (ok) {
        *pos0 = m->count; *off0 = m->tail;
        m->count += n; m->tail += bytes;
        atomic_store_explicit(m->count_out, m->count, memory_order_release);
    }
    pthread_mutex_unlock(&m->alock);
    return ok;
}

void ray_symimp_put(ray_symimp_t* m, int64_t pos, int64_t off, const char* s, uint32_t len) {
    uint8_t* map = si_map(m);
    memcpy(map + off, &len, 4);
    if (len) memcpy(map + off + 4, s, len);
    m->offc[pos >> SI_OFF_LOG][pos & ((1 << SI_OFF_LOG) - 1)] = (uint64_t)off;
}

void ray_symimp_place(ray_symimp_t* m, int64_t pos, int64_t off) {
    m->offc[pos >> SI_OFF_LOG][pos & ((1 << SI_OFF_LOG) - 1)] = (uint64_t)off;
}

bool ray_symimp_write(ray_symimp_t* m, int64_t off, const void* buf, size_t n) {
    /* Through the mapping where the file covers the range (a reserved
     * range, every caller's): a buffered write to one file holds its inode
     * lock, and the kernel throttles a writer for dirty pages while it
     * holds it, so the tasks writing their records at once would wait on
     * the one throttled; faults on the shared mapping take no such lock,
     * and each writer is throttled on its own.  Past the file's length a
     * store would fault, so that goes through pwrite. */
    if (off >= 0 && (uint64_t)off + n <= (uint64_t)atomic_load_explicit(&m->fsize, memory_order_relaxed)) {
        memcpy(si_map(m) + off, buf, n);
        return true;
    }
    int fd = si_open(m);
    if (fd < 0) return si_io_fail(m);
    const char* p = (const char*)buf;
    while (n) {
        ssize_t w = pwrite(fd, p, n, (off_t)off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        p += w; off += w; n -= (size_t)w;
    }
    close(fd);
    return n == 0 || si_io_fail(m);
}

void ray_symimp_writeback(ray_symimp_t* m, int64_t off, int64_t len) {
    int fd = si_open(m);   /* the writeback takes a descriptor of its own */
    if (fd < 0) return;
    ray_file_writeback_start(fd, off, len);
    close(fd);
}

/* Room for the hashes of blocks [0, nb): chunks, so that a hash is written
 * without the lock while another run's blocks make room.  Under hlock. */
static bool si_bh_room(ray_symimp_t* m, int64_t nb) {
    if (m->hoff) return false;
    for (int64_t c = m->bchunks; c <= (nb - 1) >> SI_BH_LOG; c++) {
        if (c >= SI_BH_CHUNKS) { m->hoff = true; return false; }
        uint64_t* bh = (uint64_t*)ray_sys_alloc(((size_t)1 << SI_BH_LOG) * sizeof(uint64_t));
        uint64_t* hb = (uint64_t*)ray_sys_alloc(((size_t)1 << (SI_BH_LOG - 6)) * sizeof(uint64_t));   /* zero-filled */
        if (!bh || !hb) { ray_sys_free(bh); ray_sys_free(hb); m->hoff = true; return false; }
        m->bhc[c] = bh; m->hbc[c] = hb;
        m->bchunks = c + 1;
    }
    return true;
}

static inline bool si_bh_has(const ray_symimp_t* m, int64_t k) {
    const uint64_t* w = &m->hbc[k >> SI_BH_LOG][(k & ((1 << SI_BH_LOG) - 1)) >> 6];
    return __atomic_load_n(w, __ATOMIC_RELAXED) >> (k & 63) & 1;
}

/* Block k's hash, its records ending at byte `end`, unless taken: the
 * block is the caller's alone (a run's claim, or the last pass). */
static inline void si_bh_take(ray_symimp_t* m, int64_t k, uint64_t end) {
    if (si_bh_has(m, k)) return;
    uint64_t lo = si_off(m, k * RAY_SYM_INDEX_STRIDE);
    m->bhc[k >> SI_BH_LOG][k & ((1 << SI_BH_LOG) - 1)] = ray_sym_domain_block_hash(si_map(m) + lo, end - lo);
    __atomic_fetch_or(&m->hbc[k >> SI_BH_LOG][(k & ((1 << SI_BH_LOG) - 1)) >> 6],
                      UINT64_C(1) << (k & 63), __ATOMIC_RELAXED);
}

void ray_symimp_final(ray_symimp_t* m, int64_t lo, int64_t hi) {
    if (!m || !m->hlock_ok || lo < 0 || hi <= lo) return;
    /* the blocks this call takes, claimed under the lock and hashed after it */
    int64_t ca[2 * SI_FIN + 2], cb[2 * SI_FIN + 2];
    int nc = 0;
    pthread_mutex_lock(&m->hlock);
    int i = -1;
    for (int j = 0; j < m->nfin && i < 0; j++)
        if (lo >= m->fin[j].lo && lo <= m->fin[j].hi) i = j;
    if (i < 0 && m->nfin < SI_FIN) {
        i = m->nfin++;
        m->fin[i].lo = lo; m->fin[i].hi = lo;
        m->fin[i].done = (lo + RAY_SYM_INDEX_STRIDE - 1) / RAY_SYM_INDEX_STRIDE;
    }
    /* no room for another run: its blocks are left to the last pass */
    if (i >= 0 && hi > m->fin[i].hi && si_bh_room(m, hi / RAY_SYM_INDEX_STRIDE + 1)) {
        m->fin[i].hi = hi;
        /* A run b starting inside a run a (at its end) continues it, once
         * the blocks between a's and b's can be taken: b's are claimed
         * already.  A block is taken when its records and the record after
         * them (its end) are in the run. */
        for (bool again = true; again;) {
            again = false;
            for (int a = 0; a < m->nfin && !again; a++)
                for (int b = 0; b < m->nfin && !again; b++) {
                    if (a == b || m->fin[b].lo < m->fin[a].lo || m->fin[b].lo > m->fin[a].hi) continue;
                    int64_t top = m->fin[a].hi > m->fin[b].hi ? m->fin[a].hi : m->fin[b].hi;
                    int64_t jb = (m->fin[b].lo + RAY_SYM_INDEX_STRIDE - 1) / RAY_SYM_INDEX_STRIDE;
                    if (jb > m->fin[a].done && jb * RAY_SYM_INDEX_STRIDE >= top) continue;
                    if (jb > m->fin[a].done) { ca[nc] = m->fin[a].done; cb[nc++] = jb; m->fin[a].done = jb; }
                    if (m->fin[b].done > m->fin[a].done) m->fin[a].done = m->fin[b].done;
                    m->fin[a].hi = top;
                    m->fin[b] = m->fin[--m->nfin];
                    again = true;
                }
        }
        for (int a = 0; a < m->nfin; a++) {
            int64_t k1 = (m->fin[a].hi - 1) / RAY_SYM_INDEX_STRIDE;
            if (k1 > m->fin[a].done) { ca[nc] = m->fin[a].done; cb[nc++] = k1; m->fin[a].done = k1; }
        }
    }
    pthread_mutex_unlock(&m->hlock);
    for (int c = 0; c < nc; c++)
        for (int64_t k = ca[c]; k < cb[c]; k++)
            si_bh_take(m, k, si_off(m, (k + 1) * RAY_SYM_INDEX_STRIDE));
}

/* Every block's hash for the finished file of `count` entries ending at
 * `tail`, into one array (the caller's to free), or NULL: the blocks not
 * taken as their runs were written (the last one, those of a run not
 * reported) are read now.  No run is being reported any more. */
static uint64_t* si_bh_all(ray_symimp_t* m, int64_t count, int64_t tail) {
    if (!m->hlock_ok) return NULL;
    int64_t n = (count + RAY_SYM_INDEX_STRIDE - 1) / RAY_SYM_INDEX_STRIDE;
    pthread_mutex_lock(&m->hlock);
    bool ok = n > 0 && si_bh_room(m, n);
    pthread_mutex_unlock(&m->hlock);
    uint64_t* all = ok ? (uint64_t*)ray_sys_alloc((size_t)n * sizeof(uint64_t)) : NULL;
    if (!all) return NULL;
    for (int64_t k = 0; k + 1 < n; k++) {
        si_bh_take(m, k, si_off(m, (k + 1) * RAY_SYM_INDEX_STRIDE));
        all[k] = m->bhc[k >> SI_BH_LOG][k & ((1 << SI_BH_LOG) - 1)];
    }
    /* the last block may still take records (a sync is not the end of the
     * file): its hash is this image's alone, never kept */
    uint64_t lo = si_off(m, (n - 1) * RAY_SYM_INDEX_STRIDE);
    all[n - 1] = ray_sym_domain_block_hash(si_map(m) + lo, (uint64_t)tail - lo);
    return all;
}

int64_t ray_symimp_count(const ray_symimp_t* m) {
    return atomic_load_explicit(m->count_out, memory_order_acquire);
}

int64_t ray_symimp_offset(const ray_symimp_t* m, int64_t pos) {
    return (int64_t)si_off(m, pos);
}

const char* ray_symimp_get(const ray_symimp_t* m, int64_t pos, uint32_t* len) {
    const uint8_t* r = si_map(m) + si_off(m, pos);
    memcpy(len, r, 4);
    return (const char*)r + 4;
}

void ray_symimp_willneed(const ray_symimp_t* m, int64_t off, int64_t len) {
    size_t pg = (size_t)sysconf(_SC_PAGESIZE);
    size_t lo = (size_t)off & ~(pg - 1), hi = (size_t)(off + len);
    if (hi > lo) (void)madvise(si_map(m) + lo, hi - lo, MADV_WILLNEED);
}

ray_symimp_t* ray_symimp_create(const char* path, _Atomic(int64_t)* count, int64_t bytes) {
    if (!path || !count) return NULL;
    ray_symimp_t* m = (ray_symimp_t*)ray_sys_alloc(sizeof(*m));
    if (!m) return NULL;
    memset(m, 0, sizeof(*m));
    atomic_init(&m->epoch, 0);
    atomic_init(&m->active[0], 0);
    atomic_init(&m->active[1], 0);
    atomic_init(&m->reserved, false);
    for (int k = 0; k < SI_ST_N; k++) atomic_init(&m->st[k], 0);
    m->stats = ray_env_flag("RAY_CSV_TRACE");   /* the converters' trace: its only reader */
    m->count_out = count;
    int fd = -1;
    size_t pl = strlen(path);
    m->path = (char*)ray_sys_alloc(pl + 1);
    if (!m->path) goto fail;
    memcpy(m->path, path, pl + 1);
    ray_sym_domain_index_remove(path);   /* describes the file truncated here */
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) goto fail;
    /* Address space for the file the caller bounds, which grows by
     * ftruncate into it (si_remap past it) */
    m->reserve = bytes <= 0 ? SI_MAP0 : bytes < SI_GROW_MIN ? (size_t)SI_GROW_MIN : (size_t)bytes;
    void* p0 = mmap(NULL, m->reserve, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p0 == MAP_FAILED && m->reserve > SI_MAP0) {
        /* no room for the bound (RLIMIT_AS, a crowded address space): a
         * smaller first mapping, which si_remap grows as the file needs */
        m->reserve = SI_MAP0;
        p0 = mmap(NULL, m->reserve, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    close(fd);   /* the mapping keeps the file */
    if (p0 == MAP_FAILED) goto fail;
    atomic_init(&m->map, (uint8_t*)p0);
    if (pthread_mutex_init(&m->alock, NULL) != 0) goto fail;
    m->hlock_ok = pthread_mutex_init(&m->hlock, NULL) == 0;   /* without it: no hashes taken here */
    for (int i = 0; i < SI_SHARDS; i++) {
        si_tab_t* t = si_tab_new(SI_TAB0);
        if (!t) goto fail;
        atomic_init(&m->shards[i].tab, t);
    }
    m->tail = SI_HEAD;
    if (!si_grow(m, SI_GROW_MIN)) goto fail;
    m->fsize = SI_GROW_MIN;
    uint32_t magic = SI_MAGIC;
    memcpy(si_map(m), &magic, 4);
    memset(si_map(m) + 4, 0, 8);
    /* position 0 is the empty string, as in every symbol file */
    {
        const char* e = "";
        size_t z = 0;
        uint64_t h0 = ray_hash_bytes("", 0);
        int64_t p0 = -1;
        if (!ray_symimp_intern_batch(m, 1, &e, &z, &h0, &p0) || p0 != 0) goto fail;
    }
    return m;
fail:
    /* the caller falls back to the ordinary domain, which must not find
     * this file half made */
    if (fd >= 0) unlink(m->path);
    ray_symimp_free(m);
    return NULL;
}

/* The file's record index (table/domain.h), once it holds its final
 * records: the offset of the first of every block of them, which this
 * dictionary knows. */
static void si_save_index(ray_symimp_t* m, int64_t count, int64_t tail) {
    int64_t n = (count + RAY_SYM_INDEX_STRIDE - 1) / RAY_SYM_INDEX_STRIDE;
    if (n <= 0) return;
    uint64_t* ck = (uint64_t*)ray_sys_alloc((size_t)n * sizeof(uint64_t));
    uint16_t* lens = (uint16_t*)ray_sys_alloc((size_t)count * 2);
    if (ck && lens) {
        for (int64_t k = 0; k < n; k++) ck[k] = si_off(m, k * RAY_SYM_INDEX_STRIDE);
        /* the lengths, from the offsets this dictionary keeps of every record */
        for (int64_t i = 0; i < count; i++) {
            uint64_t a = si_off(m, i), b = i + 1 < count ? si_off(m, i + 1) : (uint64_t)tail;
            uint64_t l = b - a - 4;
            lens[i] = l < 65535 ? (uint16_t)l : (uint16_t)65535;
        }
        /* its blocks' hashes, when all were taken (ray_symimp_sync) */
        ray_sym_domain_index_save(m->path, ck, n, lens, count, (uint64_t)tail,
                                  m->hfull == count ? m->bh_all : NULL);
    }
    ray_sys_free(ck);
    ray_sys_free(lens);
}

ray_err_t ray_symimp_sync(ray_symimp_t* m, bool durable) {
    if (!m) return RAY_ERR_TYPE;
    pthread_mutex_lock(&m->alock);
    int64_t count = m->count, tail = m->tail, from = m->synced;
    /* records added one by one are whole once the lock is free; reserved
     * ones are reported by their writer as they are written */
    int64_t whole = atomic_load_explicit(&m->reserved, memory_order_relaxed) ? m->res0 : count;
    memcpy(si_map(m) + 4, &count, 8);
    m->synced = tail;
    ray_err_t err = RAY_OK;
    int fd = si_open(m);
    if (fd < 0) err = RAY_ERR_IO;
    else if (durable) {
        if (ftruncate(fd, (off_t)tail) != 0) err = RAY_ERR_IO;
        else m->fsize = tail;
    }
    pthread_mutex_unlock(&m->alock);
    if (err != RAY_OK) { if (fd >= 0) close(fd); return err; }
    ray_symimp_final(m, 0, whole);
    if (!durable) {
        ray_file_writeback_start(fd, from, tail - from);
        close(fd);
        /* A lookup reads one record of the written part, anywhere in it:
         * no read-around there.  The tail being appended keeps the default,
         * so its new pages fault in by the window. */
        size_t done_bytes = (size_t)tail & ~((size_t)sysconf(_SC_PAGESIZE) - 1);
        if (done_bytes) madvise(si_map(m), done_bytes, MADV_RANDOM);
        return RAY_OK;
    }
    bool synced = ray_fsync_disabled() ||
                  (msync(si_map(m), (size_t)tail, MS_SYNC) == 0 && fsync(fd) == 0);
    close(fd);
    if (!synced) return RAY_ERR_IO;
    err = ray_file_sync_dir(m->path);
    /* The index claims the file's identity, which on macOS the unmap of a
     * written shared mapping still moves (its modification time): it is
     * written at free, once the mapping is gone. */
    if (err == RAY_OK) { m->ix_count = count; m->ix_tail = tail; }
    /* the file is finished: the hashes not taken yet, while it is mapped */
    if (err == RAY_OK) {
        ray_sys_free(m->bh_all);
        m->bh_all = si_bh_all(m, count, tail);
        m->hfull = m->bh_all ? count : 0;
    }
    return err;
}

void ray_symimp_stats(ray_symimp_t* m, ray_symimp_stats_t* out) {
    memset(out, 0, sizeof(*out));
    if (!m) return;
    int64_t v[SI_ST_N];
    for (int k = 0; k < SI_ST_N; k++) v[k] = atomic_exchange_explicit(&m->st[k], 0, memory_order_relaxed);
    out->strings = v[SI_ST_STRINGS]; out->dedup = v[SI_ST_DEDUP];
    out->probes = v[SI_ST_PROBES]; out->hits = v[SI_ST_HITS]; out->added = v[SI_ST_ADDED];
    out->slots = v[SI_ST_SLOTS]; out->false_tags = v[SI_ST_FALSE];
    out->grows = v[SI_ST_GROWS]; out->grow_bytes = v[SI_ST_GROWB];
    pthread_mutex_lock(&m->alock);
    out->count = m->count;
    out->rec_bytes = m->tail;
    for (int i = 0; i < SI_SHARDS; i++) {
        const si_tab_t* t = atomic_load_explicit(&m->shards[i].tab, memory_order_relaxed);
        if (t) out->tab_bytes += (int64_t)(sizeof(si_tab_t) + (t->mask + 1) * sizeof(uint64_t));
    }
    for (int c = 0; c < SI_OFF_CHUNKS; c++)
        if (m->offc[c]) out->off_bytes += (int64_t)(((size_t)1 << SI_OFF_LOG) * sizeof(uint64_t));
    out->map_bytes = (int64_t)m->reserve;
    for (int k = 0; k < m->nmaps; k++) out->map_bytes += (int64_t)m->map_size[k];
    pthread_mutex_unlock(&m->alock);
}

int64_t ray_symimp_index_bytes(ray_symimp_t* m) {
    int64_t bytes = 0;
    pthread_mutex_lock(&m->alock);
    for (int i = 0; i < SI_SHARDS; i++) {
        const si_tab_t* t = atomic_load_explicit(&m->shards[i].tab, memory_order_relaxed);
        if (t) bytes += (int64_t)(sizeof(si_tab_t) + (t->mask + 1) * sizeof(uint64_t));
    }
    pthread_mutex_unlock(&m->alock);
    return bytes;
}

void ray_symimp_free(ray_symimp_t* m) {
    if (!m) return;
    for (int i = 0; i < SI_SHARDS; i++) {
        si_shard_t* sh = &m->shards[i];
        ray_sys_free(atomic_load_explicit(&sh->tab, memory_order_relaxed));
    }
    for (int k = 0; k < 2; k++)
        for (si_tab_t* t = m->retired[k]; t;) { si_tab_t* nx = t->next; ray_sys_free(t); t = nx; }
    if (si_map(m)) munmap(si_map(m), m->reserve);
    for (int i = 0; i < m->nmaps; i++) munmap(m->maps[i], m->map_size[i]);
    if (m->ix_count > 0 && m->tail == m->ix_tail) si_save_index(m, m->ix_count, m->ix_tail);
    for (int c = 0; c < SI_OFF_CHUNKS; c++) ray_sys_free(m->offc[c]);
    for (int64_t c = 0; c < m->bchunks; c++) { ray_sys_free(m->bhc[c]); ray_sys_free(m->hbc[c]); }
    ray_sys_free(m->bh_all);
    if (m->hlock_ok) pthread_mutex_destroy(&m->hlock);
    ray_sys_free(m->path);
    ray_sys_free(m);
}

#else  /* no import dictionary: callers keep the ordinary domain */

ray_symimp_t* ray_symimp_create(const char* path, _Atomic(int64_t)* count, int64_t bytes) { (void)path; (void)count; (void)bytes; return NULL; }
bool ray_symimp_intern_batch(ray_symimp_t* m, int64_t n, const char* const* strs,
                             const size_t* lens, const uint64_t* hashes, int64_t* out_pos) {
    (void)m; (void)n; (void)strs; (void)lens; (void)hashes; (void)out_pos; return false;
}
bool ray_symimp_add_batch(ray_symimp_t* m, int64_t n, const char* const* strs,
                          const size_t* lens, const uint64_t* hashes, int64_t* out_pos) {
    (void)m; (void)n; (void)strs; (void)lens; (void)hashes; (void)out_pos; return false;
}
bool ray_symimp_find_batch(ray_symimp_t* m, int64_t n, const char* const* strs,
                           const size_t* lens, const uint64_t* hashes, int64_t* out_pos) {
    (void)m; (void)n; (void)strs; (void)lens; (void)hashes; (void)out_pos; return false;
}
ray_err_t ray_symimp_sync(ray_symimp_t* m, bool durable) { (void)m; (void)durable; return RAY_ERR_IO; }
void ray_symimp_free(ray_symimp_t* m) { (void)m; }
int64_t ray_symimp_index_bytes(ray_symimp_t* m) { (void)m; return 0; }
void ray_symimp_stats(ray_symimp_t* m, ray_symimp_stats_t* out) { (void)m; *out = (ray_symimp_stats_t){0}; }
bool ray_symimp_reserve(ray_symimp_t* m, int64_t n, int64_t bytes, int64_t* pos0, int64_t* off0) {
    (void)m; (void)n; (void)bytes; (void)pos0; (void)off0; return false;
}
void ray_symimp_put(ray_symimp_t* m, int64_t pos, int64_t off, const char* s, uint32_t len) {
    (void)m; (void)pos; (void)off; (void)s; (void)len;
}
void ray_symimp_place(ray_symimp_t* m, int64_t pos, int64_t off) { (void)m; (void)pos; (void)off; }
bool ray_symimp_write(ray_symimp_t* m, int64_t off, const void* buf, size_t n) { (void)m; (void)off; (void)buf; (void)n; return false; }
void ray_symimp_writeback(ray_symimp_t* m, int64_t off, int64_t len) { (void)m; (void)off; (void)len; }
void ray_symimp_final(ray_symimp_t* m, int64_t lo, int64_t hi) { (void)m; (void)lo; (void)hi; }
int64_t ray_symimp_count(const ray_symimp_t* m) { (void)m; return 0; }
bool ray_symimp_io_failed(const ray_symimp_t* m) { (void)m; return false; }
int64_t ray_symimp_offset(const ray_symimp_t* m, int64_t pos) { (void)m; (void)pos; return -1; }
const char* ray_symimp_get(const ray_symimp_t* m, int64_t pos, uint32_t* len) { (void)m; (void)pos; *len = 0; return NULL; }
void ray_symimp_willneed(const ray_symimp_t* m, int64_t off, int64_t len) { (void)m; (void)off; (void)len; }

#endif
