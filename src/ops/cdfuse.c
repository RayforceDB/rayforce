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

/* Fused grouped count-distinct (spec Part B). A histogram sizes one payload;
 * phase 1 scatters compact [pairhash][k][v][row] records into disjoint source/
 * partition slices; phase 2 walks each partition once with two
 * partition-local open-addressing tables — a (k,v) dedupe table and a k
 * table — producing PARTIAL per-key (distinct count, first_row) laid out in
 * key-hash buckets; phase 3 dispatches one task per bucket to merge those
 * partials into global totals, which are then ordered and emitted as
 * (k, distinct, first_row).  No intermediate pairs table, no second group
 * pipeline.
 *
 * Partitioning is by the PAIR hash fmix64(hash(k) ^ hash(v)), NOT by the
 * key hash.  Key-hash partitioning makes each key's ENTIRE row set land in
 * one partition, so a single skewed key (e.g. a region owning half the
 * table) serializes phase 2 behind one core — measured 35% SLOWER than the
 * unfused path on a 100M-row / 9K-key / heavy-skew query.  The pair hash is
 * uniform regardless of key skew, at the price of every partition seeing
 * (nearly) every key — hence the additive merge in phase 3 and the 1024
 * partition cap that bounds the merge input.
 *
 * The dedupe table's slot index uses pair-hash bits ABOVE the partition
 * bits (the agg_engine hash-bit-overlap lesson); the k table indexes on an
 * independent hash of k alone, which takes no part in partition selection. */

#if defined(__APPLE__)
#  define _DARWIN_C_SOURCE
#elif !defined(_WIN32)
#  define _GNU_SOURCE       /* pread, pwrite, O_CLOEXEC: a streamed count distinct's spill file */
#endif
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "rayforce.h"
#include "core/pool.h"
#include "core/profile.h"
#include "mem/heap.h"      /* ray_heap_anon_watermark */
#include "ops/internal.h"  /* scratch_*, read_col_i64 */
#include "ops/hash.h"      /* ray_hash_i64 */
#include "ops/cdfuse.h"
#include "ops/agg_engine.h" /* agg_group_card_sample — the route gate */
#include "ops/hll.h"        /* ray_count_distinct_approx — the gate's group count check */
#include "table/sym.h"     /* RAY_IS_SYM */
#include "store/col.h"    /* ray_col_cold — sampled-row read-ahead */
#include "store/colrange.h" /* an encoded column read by range */
#include "ops/rowsel.h"    /* ray_rowsel_* — the bounded kernel's selection */
#include "core/platform.h" /* ray_vm_advise_willneed */

/* A streamed count distinct's spill file is POSIX pread/pwrite; Windows
 * has none, so there a stream that outgrows its room fails its push. */
#if defined(RAY_OS_WINDOWS)
#  define CDS_FILE_SPILL 0
#else
#  define CDS_FILE_SPILL 1
#  include <errno.h>
#  include <fcntl.h>
#  include <stdio.h>
#  include <unistd.h>
#endif

/* Peak-footprint estimate used by the admission gate below: 24B/row for
 * phase 1's records plus up to 24B per (partition, key) pair in phase 2,
 * itself bounded by the row count — see the KNOWN MEMORY BOUND comment at
 * the phase-3 call site.  48B/row is that worst case (all-distinct input),
 * both phases' buffers alive simultaneously until cdf_free_all runs. */
#define CDF_BYTES_PER_ROW 48

/* ══════════════════════════════════════════
 * Shared helpers
 * ══════════════════════════════════════════ */

/* Avalanche finalizer — identical body to agg_radix_fmix64 (agg_engine.c,
 * static there).  Partition selection consumes the LOW log2(n_parts) bits of
 * the pair hash and the dedupe slot index the bits ABOVE them, so the raw
 * hash must be finalized for the shift-out split to hold. */
static inline uint64_t cdf_fmix64(uint64_t h) {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h;
}

/* A disjoint source/partition slice of one query-owned record payload. */
typedef struct {
    char* buf;
    uint32_t n, cap;
} cdf_buf_t;

#define CDF_REC 24 /* [k 8][v 8][row 8]; the pair hash is recomputed by phase 2 */

/* Upper bound on partitions.  Phase 3's merge input is
 * n_parts × distinct-keys-per-partition and pair-hash partitioning lets every
 * partition see nearly every key, so the cap is what keeps the merge bounded;
 * 1024 still gives ample parallelism (and equals RAY_POOL_INIT_TASKS, so
 * ray_pool_dispatch_n never needs to grow its ring). */
#define CDF_MAX_PARTS 1024u

/* ══════════════════════════════════════════
 * Phase 1 — scatter
 * ══════════════════════════════════════════ */

typedef struct {
    const void* kdata;
    int8_t ktype;
    uint8_t kattrs;
    const void* vdata;
    int8_t vtype;
    uint8_t vattrs;
    uint32_t n_parts, nw;
    cdf_buf_t* bufs; /* [nw * n_parts] */
    int64_t nrows;
    bool dedup;
    _Atomic(int) oom;
    /* Rows completed in each pass. Logical source tasks are bounded by the
     * pool ring; cancellation must decline rather than return a short answer. */
    _Atomic(int64_t) rows_done;
} cdf_p1_ctx_t;

static int64_t cdf_read(const void* data, int64_t r, int8_t type, uint8_t attrs) {
    if (type == RAY_F32) {
        float v = ((const float*)data)[r];
        if (v != v) return INT64_C(0x7fc00000);
        if (v == 0) return 0;
        uint32_t bits; memcpy(&bits, &v, sizeof(bits)); return bits;
    }
    if (type == RAY_F64) {
        double v = ((const double*)data)[r];
        if (v != v) return INT64_C(0x7ff8000000000000);
        if (v == 0) return 0;
        int64_t bits; memcpy(&bits, &v, sizeof(bits)); return bits;
    }
    return read_col_i64(data, r, type, attrs);
}
/* Keep the pair hash asymmetric: hash(k)^hash(v) collapses correlated
 * k==v inputs into one partition. Both passes use the same exact transform. */
static inline uint64_t cdf_pair_hash(int64_t key, int64_t value) {
    return cdf_fmix64(ray_hash_i64(key) * 0x9E3779B97F4A7C15ULL ^ ray_hash_i64(value));
}
/* Bounded, exact source-local preaggregation. A collision only forgets an
 * earlier pair; the partition deduper still sees and reconciles extra copies.
 * Nothing persists across source tasks or queries. */
typedef struct { int64_t key, value; bool used; } cdf_recent_t;
static bool cdf_repeat(cdf_recent_t* recent, uint64_t hash, int64_t key, int64_t value) {
    cdf_recent_t* entry = &recent[hash & 63];
    if (entry->used && entry->key == key && entry->value == value) return true;
    entry->key = key; entry->value = value; entry->used = true;
    return false;
}
/* Sample i of 1024 (nrows > 1024): a row of the i-th of 1024 equal shards
 * of rows [0, nrows - 1), so the samples are distinct rows and each has a
 * next row (rows `row` and `row + 1` are read). */
static inline int64_t cdf_sample_row(int64_t nrows, int i) {
    int64_t step = (nrows - 1) / 1024;
    return i * step + ray_hash_i64(i) % step;
}
/* Preaggregation pays when a pair recurs within the recent table's reach:
 * a pair seen again at a distant sample (a hot pair), or a pair equal to
 * the one on the next row (runs, as in a column clustered by the key). */
static _Atomic(uint64_t) g_cdf_preaggregated;
uint64_t ray_cd_test_preaggregated(void) { return atomic_load(&g_cdf_preaggregated); }
int64_t ray_cd_test_sample_row(int64_t nrows, int i) { return cdf_sample_row(nrows, i); }
static bool cdf_sample_repetition(const cdf_p1_ctx_t* c) {
    if (c->nrows <= 1024) return false;
    cdf_recent_t recent[64] = {{0}};
    int repeats = 0;
    for (int i = 0; i < 1024; i++) {
        int64_t row = cdf_sample_row(c->nrows, i);
        int64_t key = cdf_read(c->kdata, row, c->ktype, c->kattrs);
        int64_t value = cdf_read(c->vdata, row, c->vtype, c->vattrs);
        if (cdf_repeat(recent, cdf_pair_hash(key, value), key, value) ||
            (cdf_read(c->kdata, row + 1, c->ktype, c->kattrs) == key &&
             cdf_read(c->vdata, row + 1, c->vtype, c->vattrs) == value))
            repeats++;
    }
    return repeats >= 128;
}
static void cdf_p1_hist(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; cdf_p1_ctx_t* c = raw;
    for (int64_t task = start; task < end; task++) {
        cdf_buf_t* my = c->bufs + (size_t)task * c->n_parts;
        cdf_recent_t recent[64];
        if (c->dedup) memset(recent, 0, sizeof(recent));
        int64_t begin = c->nrows / c->nw * task;
        int64_t limit = task + 1 == c->nw ? c->nrows : c->nrows / c->nw * (task + 1);
        /* The first read of these rows: keep the next ones requested from
         * storage, block by block (scan read-ahead). */
        for (int64_t b = begin; b < limit; b += 8192) {
            int64_t e = limit - b > 8192 ? b + 8192 : limit;
            ray_pool_scan_at(c->nrows, b, limit);
            for (int64_t r = b; r < e; r++) {
                int64_t k = cdf_read(c->kdata, r, c->ktype, c->kattrs);
                int64_t v = cdf_read(c->vdata, r, c->vtype, c->vattrs);
                uint64_t hash = cdf_pair_hash(k, v);
                if (c->dedup && cdf_repeat(recent, hash, k, v)) continue;
                uint32_t part = hash & (c->n_parts - 1);
                if (my[part].cap == UINT32_MAX) { atomic_store(&c->oom, 1); return; }
                my[part].cap++;
            }
        }
        atomic_fetch_add_explicit(&c->rows_done, limit - begin, memory_order_relaxed);
    }
}
static void cdf_p1_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; cdf_p1_ctx_t* c = raw;
    for (int64_t task = start; task < end; task++) {
        cdf_buf_t* my = c->bufs + (size_t)task * c->n_parts;
        cdf_recent_t recent[64];
        if (c->dedup) memset(recent, 0, sizeof(recent));
        int64_t begin = c->nrows / c->nw * task;
        int64_t limit = task + 1 == c->nw ? c->nrows : c->nrows / c->nw * (task + 1);
        for (int64_t r = begin; r < limit; r++) {
            int64_t k = cdf_read(c->kdata, r, c->ktype, c->kattrs);
            int64_t v = cdf_read(c->vdata, r, c->vtype, c->vattrs);
            uint64_t hash = cdf_pair_hash(k, v);
            if (c->dedup && cdf_repeat(recent, hash, k, v)) continue;
            uint32_t part = hash & (c->n_parts - 1);
            char* record = my[part].buf + (size_t)my[part].n++ * CDF_REC;
            ((int64_t*)record)[0] = k;
            ((int64_t*)record)[1] = v;
            ((int64_t*)record)[2] = r;
        }
        atomic_fetch_add_explicit(&c->rows_done, limit - begin, memory_order_relaxed);
    }
}

/* ══════════════════════════════════════════
 * Phase 2 — per-partition dedupe + count
 * ══════════════════════════════════════════ */

/* One group's PARTIAL result inside one partition: this partition's share of
 * the key's distinct-value count and the minimum row index it saw for the key.
 * Phase 3 sums the counts and takes the MIN of the firsts.  Kept as a
 * struct-of-three (not three parallel slabs pre-sized to the partition's
 * record count) so the output memory tracks the group count instead of the row
 * count — a 100M-row / 1K-group run pays 24 bytes per GROUP, not per ROW. */
typedef struct {
    int64_t key, cnt, first;
} cdf_grp_t;

/* Phase-3 merge buckets.  Phase 2 lays its partial triples out grouped by
 * merge bucket so phase 3 can dispatch one task per bucket: bucket m walks
 * bucket m of EVERY partition, and because the bucket is a function of the key
 * alone, keys are disjoint across buckets — no cross-task coordination. */
#define CDF_MERGE_PARTS 64

/* Merge bucket of a key, taken from bits 32..37 of fmix64(hash(k)).  The
 * phase-2 k table and the phase-3 per-bucket table both index on the LOW bits
 * of that same value, so the bucket selector is taken from the high half to
 * keep the two selectors independent (the partition itself came from the pair
 * hash, which shares no bits with this one). */
static inline uint32_t cdf_bucket(uint64_t kh) {
    return (uint32_t)((kh >> 32) & (CDF_MERGE_PARTS - 1));
}

typedef struct {
    cdf_grp_t* g; /* ng partial triples, laid out bucket by bucket */
    int64_t ng;
    int64_t boff[CDF_MERGE_PARTS + 1]; /* bucket m is g[boff[m], boff[m+1]) */
} cdf_part_t;

typedef struct {
    cdf_buf_t* bufs;
    cdf_part_t* parts;
    uint32_t nw, n_parts, part_bits;
    _Atomic(int) oom;
    /* Partitions actually processed.  A cancelled pool skips its tasks, so
     * the partitions left keep ng == 0 and their groups would silently
     * vanish from the result.  The wrapper compares this against n_parts
     * and declines (NULL) on mismatch. */
    _Atomic(int64_t) done;
} cdf_p2_ctx_t;

/* The partition-local tables of phase 2 start at CDF_TAB_MIN slots (or at
 * the 2 x record bound when that is smaller) and double at half load, up to
 * that bound.  The records bound the pairs and the groups, but a partition
 * commonly holds far fewer distinct pairs than records, and a table sized
 * to the records was a sentinel fill of 2 x 4 bytes per record for nothing.
 * Half load, not less: doubling earlier made the tables and their
 * re-placing cost more than the probes it saved. */
#define CDF_TAB_MIN 1024

/* (k,v) dedupe table: 16 B key slot + int32 occupancy (an in-band sentinel is
 * unsafe: every int64 is a valid value). */
static bool cdf_pairs_alloc(ray_t** hdr, int64_t** dkv, int32_t** docc, uint64_t cap) {
    int64_t* t = (int64_t*)scratch_alloc(hdr, (size_t)cap * 2 * sizeof(int64_t) + (size_t)cap * 4);
    if (!t) return false;
    *dkv = t;
    *docc = (int32_t*)(t + (size_t)cap * 2);
    memset(*docc, 0xFF, (size_t)cap * 4);
    return true;
}

/* Double the (k,v) table, re-placing every pair by its hash. */
static bool cdf_pairs_grow(ray_t** hdr, int64_t** dkv, int32_t** docc, uint64_t* cap,
                           uint32_t part_bits) {
    uint64_t ncap = *cap * 2, nmask = ncap - 1;
    ray_t* nh = NULL; int64_t* nkv = NULL; int32_t* nocc = NULL;
    if (!cdf_pairs_alloc(&nh, &nkv, &nocc, ncap)) return false;
    for (uint64_t s = 0; s < *cap; s++) {
        if ((*docc)[s] == -1) continue;
        int64_t k = (*dkv)[s * 2], v = (*dkv)[s * 2 + 1];
        uint64_t t = (cdf_pair_hash(k, v) >> part_bits) & nmask;
        while (nocc[t] != -1) t = (t + 1) & nmask;
        nkv[t * 2] = k; nkv[t * 2 + 1] = v; nocc[t] = 1;
    }
    scratch_free(*hdr);
    *hdr = nh; *dkv = nkv; *docc = nocc; *cap = ncap;
    return true;
}

/* k table: slots of (k, group index), both written on first insert. */
static bool cdf_keys_alloc(ray_t** hdr, int64_t** kk, int32_t** kidx, uint64_t cap) {
    int64_t* t = (int64_t*)scratch_alloc(hdr, (size_t)cap * sizeof(int64_t) + (size_t)cap * 4);
    if (!t) return false;
    *kk = t;
    *kidx = (int32_t*)(t + cap);
    memset(*kidx, 0xFF, (size_t)cap * 4);
    return true;
}

static bool cdf_keys_grow(ray_t** hdr, int64_t** kk, int32_t** kidx, uint64_t* cap) {
    uint64_t ncap = *cap * 2, nmask = ncap - 1;
    ray_t* nh = NULL; int64_t* nk = NULL; int32_t* nidx = NULL;
    if (!cdf_keys_alloc(&nh, &nk, &nidx, ncap)) return false;
    for (uint64_t s = 0; s < *cap; s++) {
        if ((*kidx)[s] == -1) continue;
        uint64_t t = cdf_fmix64(ray_hash_i64((*kk)[s])) & nmask;
        while (nidx[t] != -1) t = (t + 1) & nmask;
        nk[t] = (*kk)[s]; nidx[t] = (*kidx)[s];
    }
    scratch_free(*hdr);
    *hdr = nh; *kk = nk; *kidx = nidx; *cap = ncap;
    return true;
}

static void cdf_p2_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    cdf_p2_ctx_t* c = (cdf_p2_ctx_t*)vctx;
    if (atomic_load_explicit(&c->oom, memory_order_relaxed)) return;
    for (int64_t p = start; p < end; p++) {
        int64_t total = 0;
        for (uint32_t w = 0; w < c->nw; w++)
            total += c->bufs[(size_t)w * c->n_parts + p].n;
        c->parts[p].ng = 0;
        if (total == 0) {
            atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
            continue;
        }

        /* Both tables start small and double at half load up to the 2 x
         * record bound (cdf_pairs_grow, cdf_keys_grow), so linear probing
         * always finds an empty slot. */
        uint64_t full = 8;
        while (full < (uint64_t)total * 2) full <<= 1;
        uint64_t dcap = full < CDF_TAB_MIN ? full : CDF_TAB_MIN;
        uint64_t kcap = dcap;
        ray_t* dh_hdr = NULL; int64_t* dkv = NULL; int32_t* docc = NULL;
        ray_t* kh_hdr = NULL; int64_t* kk = NULL; int32_t* kidx = NULL;
        if (!cdf_pairs_alloc(&dh_hdr, &dkv, &docc, dcap) ||
            !cdf_keys_alloc(&kh_hdr, &kk, &kidx, kcap)) {
            scratch_free(dh_hdr);
            scratch_free(kh_hdr);
            atomic_store_explicit(&c->oom, 1, memory_order_relaxed);
            return;
        }
        int64_t npairs = 0;

        int64_t cap = total < 256 ? total : 256;
        cdf_grp_t* grps = (cdf_grp_t*)ray_alloc_raw((size_t)cap * sizeof(cdf_grp_t));
        if (!grps) {
            scratch_free(dh_hdr);
            scratch_free(kh_hdr);
            atomic_store_explicit(&c->oom, 1, memory_order_relaxed);
            return;
        }
        int64_t ng = 0;
        int failed = 0;

        for (uint32_t w = 0; w < c->nw && !failed; w++) {
            cdf_buf_t* b = &c->bufs[(size_t)w * c->n_parts + p];
            const char* rec = b->buf;
            for (uint32_t i = 0; i < b->n; i++, rec += CDF_REC) {
                int64_t k = ((const int64_t*)rec)[0];
                int64_t v = ((const int64_t*)rec)[1];
                int64_t row = ((const int64_t*)rec)[2];
                uint64_t ph = cdf_pair_hash(k, v);

                /* k table probe for EVERY record: this partition's first_row
                 * must be the MIN over all its rows of the key, not only over
                 * rows that open a fresh (k,v) pair.  The slot index comes
                 * from a hash of k ALONE — recomputed here rather than stored,
                 * to keep the record at 24B — and that hash never selects a
                 * partition, so it needs no bit shift-out. */
                if ((uint64_t)(ng + 1) * 2 > kcap && kcap < full &&
                    !cdf_keys_grow(&kh_hdr, &kk, &kidx, &kcap)) { failed = 1; break; }
                uint64_t kmask = kcap - 1;
                uint64_t t = cdf_fmix64(ray_hash_i64(k)) & kmask;
                int64_t gi = 0;
                for (;;) {
                    if (kidx[t] == -1) {
                        if (ng >= cap) {
                            /* Invariant: ng <= total — every group is opened
                             * by a distinct record of this partition, so the
                             * record count bounds the group count and `total`
                             * is a legitimate clamp.  The growth must never
                             * be a no-op while ng == cap (that would write one
                             * past the end), so nc is always > cap: clamp to
                             * total only while cap is still below it. */
                            int64_t nc = cap * 2;
                            if (nc > total && cap < total) nc = total;
                            cdf_grp_t* ngp = (cdf_grp_t*)ray_realloc_raw(
                                grps, (size_t)nc * sizeof(cdf_grp_t));
                            if (!ngp) { failed = 1; break; }
                            grps = ngp;
                            cap = nc;
                        }
                        if (ng > INT32_MAX) { failed = 1; break; }
                        kk[t] = k;
                        kidx[t] = (int32_t)ng;
                        grps[ng].key = k;
                        grps[ng].cnt = 0;
                        grps[ng].first = row;
                        gi = ng++;
                        break;
                    }
                    if (kk[t] == k) {
                        gi = kidx[t];
                        if (row < grps[gi].first) grps[gi].first = row;
                        break;
                    }
                    t = (t + 1) & kmask;
                }
                if (failed) break;

                /* Dedupe on the pair hash already in the record; slot bits
                 * above the partition bits. */
                if ((uint64_t)(npairs + 1) * 2 > dcap && dcap < full &&
                    !cdf_pairs_grow(&dh_hdr, &dkv, &docc, &dcap, c->part_bits)) { failed = 1; break; }
                uint64_t dmask = dcap - 1;
                uint64_t s = (ph >> c->part_bits) & dmask;
                for (;;) {
                    if (docc[s] == -1) {
                        dkv[s * 2] = k;
                        dkv[s * 2 + 1] = v;
                        docc[s] = 1;
                        npairs++;
                        grps[gi].cnt++;
                        break;
                    }
                    if (dkv[s * 2] == k && dkv[s * 2 + 1] == v) break;
                    s = (s + 1) & dmask;
                }
            }
        }

        scratch_free(dh_hdr);
        scratch_free(kh_hdr);
        if (failed) {
            ray_free_raw(grps);
            atomic_store_explicit(&c->oom, 1, memory_order_relaxed);
            return;
        }

        /* Re-lay the partials out bucket by bucket (counting sort over 64
         * buckets) so phase 3 reads each bucket as one contiguous run. */
        int64_t* boff = c->parts[p].boff;
        int64_t pos[CDF_MERGE_PARTS];
        memset(boff, 0, sizeof(int64_t) * (CDF_MERGE_PARTS + 1));
        for (int64_t i = 0; i < ng; i++)
            boff[cdf_bucket(cdf_fmix64(ray_hash_i64(grps[i].key))) + 1]++;
        for (uint32_t m = 0; m < CDF_MERGE_PARTS; m++) {
            boff[m + 1] += boff[m];
            pos[m] = boff[m];
        }
        cdf_grp_t* sorted = (cdf_grp_t*)ray_alloc_raw((size_t)ng * sizeof(cdf_grp_t));
        if (!sorted) {
            ray_free_raw(grps);
            atomic_store_explicit(&c->oom, 1, memory_order_relaxed);
            return;
        }
        for (int64_t i = 0; i < ng; i++)
            sorted[pos[cdf_bucket(cdf_fmix64(ray_hash_i64(grps[i].key)))]++] = grps[i];
        ray_free_raw(grps);

        c->parts[p].g = sorted;
        c->parts[p].ng = ng;
        atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
    }
}

/* ══════════════════════════════════════════
 * Phase 3 — parallel key-bucketed merge
 * ══════════════════════════════════════════ */

typedef struct {
    cdf_grp_t* g;
    int64_t n;
} cdf_merge_t;

typedef struct {
    cdf_part_t* parts;
    uint32_t n_parts;
    cdf_merge_t* mg; /* [CDF_MERGE_PARTS] */
    _Atomic(int) oom;
    _Atomic(int64_t) done; /* same dropped-task guard as phases 1-2 */
} cdf_p3_ctx_t;

static void cdf_p3_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    cdf_p3_ctx_t* c = (cdf_p3_ctx_t*)vctx;
    if (atomic_load_explicit(&c->oom, memory_order_relaxed)) return;
    for (int64_t m = start; m < end; m++) {
        int64_t total = 0;
        for (uint32_t p = 0; p < c->n_parts; p++)
            total += c->parts[p].boff[m + 1] - c->parts[p].boff[m];
        c->mg[m].n = 0;
        if (total == 0) {
            atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
            continue;
        }

        /* Slot table sized to 2× the triple count — distinct keys in this
         * bucket are bounded by it, so load stays ≤ 0.5. */
        uint64_t scap = 8;
        while (scap < (uint64_t)total * 2) scap <<= 1;
        uint64_t smask = scap - 1;
        ray_t* s_hdr = NULL;
        int32_t* slot = (int32_t*)scratch_alloc(&s_hdr, (size_t)scap * sizeof(int32_t));
        if (!slot) {
            atomic_store_explicit(&c->oom, 1, memory_order_relaxed);
            return;
        }
        memset(slot, 0xFF, (size_t)scap * sizeof(int32_t));

        int64_t cap = total < 256 ? total : 256, n = 0;
        cdf_grp_t* out = (cdf_grp_t*)ray_alloc_raw((size_t)cap * sizeof(cdf_grp_t));
        if (!out) {
            scratch_free(s_hdr);
            atomic_store_explicit(&c->oom, 1, memory_order_relaxed);
            return;
        }
        int failed = 0;

        for (uint32_t p = 0; p < c->n_parts && !failed; p++) {
            const cdf_grp_t* src = c->parts[p].g;
            for (int64_t i = c->parts[p].boff[m]; i < c->parts[p].boff[m + 1]; i++) {
                int64_t key = src[i].key;
                uint64_t s = cdf_fmix64(ray_hash_i64(key)) & smask;
                while (slot[s] != -1 && out[slot[s]].key != key) s = (s + 1) & smask;
                if (slot[s] != -1) {
                    cdf_grp_t* dst = &out[slot[s]];
                    /* Counts ADD: a (k,v) pair hashes to exactly one phase-1
                     * partition, so partitions hold disjoint distinct sets for
                     * the key.  first_row is a MIN, which composes likewise. */
                    dst->cnt += src[i].cnt;
                    if (src[i].first < dst->first) dst->first = src[i].first;
                    continue;
                }
                if (n >= cap) {
                    int64_t nc = cap * 2;
                    if (nc > total && cap < total) nc = total;
                    cdf_grp_t* no = (cdf_grp_t*)ray_realloc_raw(
                        out, (size_t)nc * sizeof(cdf_grp_t));
                    if (!no) { failed = 1; break; }
                    out = no;
                    cap = nc;
                }
                if (n > INT32_MAX) { failed = 1; break; }
                out[n] = src[i];
                slot[s] = (int32_t)n;
                n++;
            }
        }

        scratch_free(s_hdr);
        if (failed) {
            ray_free_raw(out);
            atomic_store_explicit(&c->oom, 1, memory_order_relaxed);
            return;
        }
        c->mg[m].g = out;
        c->mg[m].n = n;
        atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
    }
}

/* ══════════════════════════════════════════
 * Assembly
 * ══════════════════════════════════════════ */

/* Merged group.  first_row values are unique across merged groups — one entry
 * per distinct key, each carrying that key's global minimum row — so the
 * ordering sort is total and the comparator needs no tiebreak. */
static int cdf_grp_cmp(const void* a, const void* b) {
    int64_t x = ((const cdf_grp_t*)a)->first, y = ((const cdf_grp_t*)b)->first;
    return x < y ? -1 : (x > y ? 1 : 0);
}

typedef struct {
    const cdf_grp_t* groups;
    const uint64_t* order;
    uint64_t mask;
    int64_t* keys;
    int64_t* counts;
    int64_t* firsts;
} cdf_emit_t;
static void cdf_emit(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; cdf_emit_t* c = raw;
    for (int64_t i = start; i < end; i++) {
        const cdf_grp_t* group = &c->groups[c->order ? c->order[i] & c->mask : (uint64_t)i];
        c->keys[i] = group->key; c->counts[i] = group->cnt; c->firsts[i] = group->first;
    }
}

/* Same sqrt-style sizing as agg_radix_part_count: at least one partition per
 * worker, and enough partitions that each holds ~sqrt(nrows) records — capped
 * at CDF_MAX_PARTS to bound phase 3's merge input. */
static uint32_t cdf_part_count(uint32_t nworkers, int64_t nrows) {
    uint32_t n = 1;
    uint64_t rows = nrows > 0 ? (uint64_t)nrows : 1;
    while ((n < nworkers || (uint64_t)n < rows / n + (rows % n != 0)) &&
           n < CDF_MAX_PARTS)
        n <<= 1;
    return n;
}

static int cdf_type_ok(int8_t t) {
    return t == RAY_BOOL || t == RAY_U8 || t == RAY_I16 ||
        t == RAY_I32 || t == RAY_I64 || t == RAY_DATE ||
        t == RAY_TIME || t == RAY_TIMESTAMP || t == RAY_F32 || t == RAY_F64 || RAY_IS_SYM(t);
}

/* Free the shared payload and phase-2 outputs on fallback and success. */
static void cdf_free_all(cdf_buf_t* bufs, char* records, cdf_part_t* parts,
                         uint32_t n_parts) {
    ray_free_raw(records);
    ray_free_raw(bufs);
    if (parts)
        for (uint32_t p = 0; p < n_parts; p++) ray_free_raw(parts[p].g);
    ray_free_raw(parts);
}

ray_t* ray_cd_fused(ray_t* key_col, ray_t* val_col, int64_t nrows) {
    if (!key_col || !val_col || nrows <= 0) return NULL;
    if (!ray_is_vec(key_col) || !ray_is_vec(val_col)) return NULL;
    if (!cdf_type_ok(key_col->type) || !cdf_type_ok(val_col->type)) return NULL;

    if (key_col->len < nrows || val_col->len < nrows) return NULL;
    if (nrows < CDF_MIN_ROWS) return NULL; /* small: existing path fine */

    ray_pool_t* pool = ray_pool_get();
    /* Self-contained dispatch guard (folds ray_pool_par_dispatch_ok in, not
     * just min-rows): live pool with background workers and not already
     * inside an in-flight dispatch, so any future caller — not just the
     * query.c rewrite, which currently duplicates this check — gets a safe
     * kernel.  The query.c call-site guard is left in place unchanged; this
     * makes it redundant there but load-bearing for other callers. */
    if (!ray_pool_par_dispatch_ok(pool, nrows, CDF_MIN_ROWS)) return NULL;

    /* Memory admission gate: peak footprint is ~CDF_BYTES_PER_ROW bytes/row
     * (see the constant's derivation above and the phase-3 KNOWN MEMORY
     * BOUND comment).  Decline rather than risk the OOM killer when that
     * estimate would exceed a quarter of the heap's memory budget (default:
     * physical RAM or the cgroup limit) — leaving headroom for the rest of the query
     * (source columns, other operators, concurrent work) sharing the same
     * budget.  No new env knob: this rides the existing watermark, which
     * ray_heap_set_anon_watermark already lets tests/embedders override.
     * Same "unknown RAM -> stay permissive" convention as heap.c's own
     * heap_anon_would_exceed: a caller that never ran ray_runtime_new (unit
     * tests calling ray_cd_fused directly, without the app's runtime/RAM
     * probe) sees ray_sys_total_ram() == 0, which must not read as a
     * zero-byte budget. */
    int64_t wm = ray_heap_mem_budget();
    if (wm > 0 && (double)nrows * CDF_BYTES_PER_ROW > (double)wm / 4.0)
        return NULL;

    if ((uint64_t)nrows > SIZE_MAX / CDF_REC) return NULL;
    uint32_t workers = ray_pool_total_workers(pool);
    uint32_t nw = workers * 4;
    if (nw > RAY_POOL_INIT_TASKS) nw = RAY_POOL_INIT_TASKS;
    uint32_t n_parts = cdf_part_count(workers, nrows);
    char* records = NULL;
    size_t nbuf = (size_t)nw * n_parts;
    cdf_buf_t* bufs = (cdf_buf_t*)ray_calloc_raw(nbuf * sizeof(cdf_buf_t));
    cdf_part_t* parts = (cdf_part_t*)ray_calloc_raw((size_t)n_parts * sizeof(cdf_part_t));
    if (!bufs || !parts) {
        cdf_free_all(bufs, records, parts, n_parts);
        return NULL;
    }

    cdf_p1_ctx_t p1 = {
        .kdata = ray_data(key_col), .ktype = key_col->type, .kattrs = key_col->attrs,
        .vdata = ray_data(val_col), .vtype = val_col->type, .vattrs = val_col->attrs,
        .n_parts = n_parts, .nw = nw, .bufs = bufs,
        .nrows = nrows,
        .oom = 0, .rows_done = 0,
    };
    if (nrows > 1024) {
        bool kc = ray_col_cold(key_col), vc = ray_col_cold(val_col);
        for (int i = 0; (kc || vc) && i < 1024; i++) {
            if (kc) ray_col_want_row(key_col, cdf_sample_row(nrows, i));
            if (vc) ray_col_want_row(val_col, cdf_sample_row(nrows, i));
        }
    }
    p1.dedup = cdf_sample_repetition(&p1);
    if (p1.dedup) {
        atomic_fetch_add_explicit(&g_cdf_preaggregated, 1, memory_order_relaxed);
        ray_profile_tick("count-distinct: source preaggregation");
    }
    ray_profile_tick("count-distinct: prepared");
    ray_pool_dispatch_n(pool, cdf_p1_hist, &p1, nw);
    if (atomic_load(&p1.oom) || atomic_load(&p1.rows_done) != nrows) {
        cdf_free_all(bufs, records, parts, n_parts); return NULL;
    }
    int64_t record_count = 0;
    for (size_t b = 0; b < nbuf; b++) record_count += bufs[b].cap;
    records = ray_alloc_raw((size_t)record_count * CDF_REC);
    if (!records) { cdf_free_all(bufs, records, parts, n_parts); return NULL; }
    int64_t record_offset = 0;
    for (size_t b = 0; b < nbuf; b++) {
        bufs[b].buf = records + (size_t)record_offset * CDF_REC;
        record_offset += bufs[b].cap;
    }
    atomic_store(&p1.rows_done, 0);
    ray_profile_tick("count-distinct: histogram");
    ray_pool_dispatch_n(pool, cdf_p1_fn, &p1, nw);
    ray_profile_tick("count-distinct: scattered pairs");
    if (atomic_load_explicit(&p1.oom, memory_order_relaxed) ||
        atomic_load_explicit(&p1.rows_done, memory_order_relaxed) != nrows) {
        cdf_free_all(bufs, records, parts, n_parts);
        return NULL; /* fallback, not an error */
    }

    cdf_p2_ctx_t p2 = {
        .bufs = bufs, .parts = parts, .nw = nw, .n_parts = n_parts,
        .part_bits = (uint32_t)__builtin_ctz(n_parts), .oom = 0, .done = 0,
    };
    ray_pool_dispatch_n(pool, cdf_p2_fn, &p2, n_parts);
    ray_profile_tick("count-distinct: deduplicated pairs");
    if (atomic_load_explicit(&p2.oom, memory_order_relaxed) ||
        atomic_load_explicit(&p2.done, memory_order_relaxed) != (int64_t)n_parts) {
        cdf_free_all(bufs, records, parts, n_parts);
        return NULL;
    }

    /* Phase 3: merge the per-partition partials into global per-key totals, one
     * task per key bucket.  Keys are disjoint across buckets, so the tasks
     * never touch the same entry and need no coordination.
     *
     * KNOWN MEMORY BOUND: peak footprint scales with ROWS, not with groups —
     * phase 2's partial triples (24B per distinct (partition, key) pair, itself
     * bounded by the row count) coexist with phase 1's 24B-per-row records
     * until the cdf_free_all below, so a pathological all-distinct input peaks
     * near 48B/row.  Cardinality-aware admission (declining when the estimated
     * distinct-pair count would blow a budget) is future work. */
    cdf_merge_t mg[CDF_MERGE_PARTS];
    memset(mg, 0, sizeof(mg));
    cdf_p3_ctx_t p3 = {
        .parts = parts, .n_parts = n_parts, .mg = mg, .oom = 0, .done = 0,
    };
    ray_pool_dispatch_n(pool, cdf_p3_fn, &p3, CDF_MERGE_PARTS);
    ray_profile_tick("count-distinct: merged counts");
    if (atomic_load_explicit(&p3.oom, memory_order_relaxed) ||
        atomic_load_explicit(&p3.done, memory_order_relaxed) != CDF_MERGE_PARTS) {
        for (uint32_t m = 0; m < CDF_MERGE_PARTS; m++) ray_free_raw(mg[m].g);
        cdf_free_all(bufs, records, parts, n_parts);
        return NULL;
    }
    cdf_free_all(bufs, records, parts, n_parts);

    int64_t ng = 0;
    for (uint32_t m = 0; m < CDF_MERGE_PARTS; m++) ng += mg[m].n;
    cdf_grp_t* merged = (cdf_grp_t*)ray_alloc_raw((size_t)(ng > 0 ? ng : 1) *
                                                  sizeof(cdf_grp_t));
    if (!merged) {
        for (uint32_t m = 0; m < CDF_MERGE_PARTS; m++) ray_free_raw(mg[m].g);
        return NULL;
    }
    int64_t mo = 0;
    for (uint32_t m = 0; m < CDF_MERGE_PARTS; m++) {
        if (mg[m].n)
            memcpy(merged + mo, mg[m].g, (size_t)mg[m].n * sizeof(cdf_grp_t));
        mo += mg[m].n;
        ray_free_raw(mg[m].g);
    }
    /* Restore stable first-seen order with integer radix sorting. The packed
     * row/order key replaces a serial comparison sort of 24-byte records.
     * Free the unused sort buffer before allocating outputs: peak remains
     * at most 56 bytes per group, within the existing row-based admission. */
    uint64_t* order = NULL;
    uint64_t mask = 0;
    if (ng >= RADIX_SORT_THRESHOLD && nrows > 1) {
        unsigned bits = 64 - __builtin_clzll((uint64_t)ng - 1);
        unsigned row_bits = 64 - __builtin_clzll((uint64_t)nrows - 1);
        if (bits + row_bits <= 64) {
            uint64_t* a = ray_alloc_raw((size_t)ng * sizeof(uint64_t));
            uint64_t* b = ray_alloc_raw((size_t)ng * sizeof(uint64_t));
            if (a && b) {
                mask = (UINT64_C(1) << bits) - 1;
                for (int64_t i = 0; i < ng; i++) a[i] = ((uint64_t)merged[i].first << bits) | (uint64_t)i;
                order = packed_radix_sort_run(pool, a, b, ng, (uint8_t)((bits + row_bits + 7) / 8));
            }
            if (a != order) ray_free_raw(a);
            if (b != order) ray_free_raw(b);
        }
    }
    if (atomic_load_explicit(&pool->cancelled, memory_order_relaxed)) {
        ray_free_raw(order); ray_free_raw(merged); return NULL;
    }
    if (!order) qsort(merged, (size_t)ng, sizeof(cdf_grp_t), cdf_grp_cmp);
    ray_profile_tick("count-distinct: ordered groups");

    ray_t* keys = ray_vec_new(RAY_I64, ng);
    ray_t* cnts = ray_vec_new(RAY_I64, ng);
    ray_t* firsts = ray_vec_new(RAY_I64, ng);
    ray_t* tbl = ray_table_new(3);
    if (!keys || RAY_IS_ERR(keys) || !cnts || RAY_IS_ERR(cnts) ||
        !firsts || RAY_IS_ERR(firsts) || !tbl || RAY_IS_ERR(tbl)) {
        ray_release(keys); ray_release(cnts); ray_release(firsts); ray_release(tbl);
        ray_free_raw(order); ray_free_raw(merged);
        return NULL;
    }
    keys->len = cnts->len = firsts->len = ng;
    cdf_emit_t emit = {merged, order, mask, ray_data(keys), ray_data(cnts), ray_data(firsts)};
    ray_pool_dispatch(pool, cdf_emit, &emit, ng);
    ray_free_raw(order); ray_free_raw(merged);
    if (atomic_load_explicit(&pool->cancelled, memory_order_relaxed)) {
        ray_release(keys); ray_release(cnts); ray_release(firsts); ray_release(tbl); return NULL;
    }

    tbl = ray_table_add_col(tbl, ray_sym_intern("k", 1), keys);
    tbl = ray_table_add_col(tbl, ray_sym_intern("u", 1), cnts);
    tbl = ray_table_add_col(tbl, ray_sym_intern("_first", 6), firsts);
    ray_release(keys);
    ray_release(cnts);
    ray_release(firsts);
    if (!tbl || RAY_IS_ERR(tbl)) {
        ray_release(tbl);
        return NULL;
    }
    return tbl;
}

/* The scatter path serves a distinct count beside the group by K: the
 * post-group row→group map and a per-group dedup over the slices (the
 * global-hash kernel past 50 K groups).  Up to CD_SCATTER_MAX_GROUPS groups
 * it is the route whenever the rewrite's (K, X) grouping would not be
 * dense and the groups hold more than a few rows each (CD_SCATTER_FEW_ROWS);
 * past CD_SCATTER_MANY_GROUPS its map and kernel fall behind the
 * rewrite's radix grouping whatever that grouping dedups; between the two
 * the tuple count decides. */
#define CD_SCATTER_MAX_GROUPS  (256 * 1024)
#define CD_SCATTER_MANY_GROUPS (1024 * 1024)

/* The scatter's per-group dedup is serial over a group: its critical path
 * is the largest group's rows, where the rewrite's (K, X) pass spreads
 * every row over the workers.  The rewrite is the route once the largest
 * group holds more than this many workers' shares of the rows: at 28
 * workers a key whose largest value held half the rows took 180 ms on the
 * scatter against 136 on the rewrite, one holding 8% of them 107 against
 * 138, uniform groups 89 against 140 (12 M rows surviving a filter over
 * 100 M; the issue's 45 groups hold 2% each). */
#define CD_SCATTER_SKEW 8

/* Groups of a few rows each: the scatter's row map and per-group dedup cost
 * the same per group whatever it holds, while the rewrite's (K, X) pass is
 * no more than the rows.  Past this many groups for every CD_SCATTER_FEW_ROWS
 * rows the rewrite is the route, whatever the tuples dedup: at 1.4 M rows
 * surviving a filter over 10 M, 835 K groups of distinct values took 16 ms on
 * the rewrite against 21 on the scatter (the search phrases of the hits
 * table, 835 K groups of 1.4 M rows, 12 against 22), 400 K groups 16 against
 * 17; 100 K groups of 300 K rows 5.0 against 8.4; 900 K groups of 3 M rows
 * 26 against 31.  At 5 to 6 rows a group it is about even, at 6 and more the
 * scatter takes less time and memory (835 K groups of 5 M rows, 45 against
 * 49 ms; 300 K of 5 M, 37 against 45).
 * Only where the count is the selection's and the rewrite stays narrow
 * (cd_few_rows):
 * - a `where:` the gate could not sample leaves an estimate of the whole
 *   table, whose groups may be the ones the filter drops: 50 groups kept
 *   beside a million singletons dropped took 26 ms and 570 MB on the
 *   rewrite against 14 ms and 330 MB on the scatter;
 * - the rewrite orders a (K, X) tuple a row, its width the keys' bytes and
 *   X's: two 8-byte keys of 3 rows a group over 3 M rows took the same time
 *   and 175 MB more, fifteen 1.9x the time at -m 1G and twice the memory;
 *   CD_FEW_ROWS_KEY_BYTES bounds the keys' bytes;
 * - a key clustered in runs of equal values, unsorted, reads as singletons
 *   at the sample's stride and estimates as many groups as rows: runs of
 *   10 over 900 K rows estimated 870 K groups for 100 K, and took 9.9 ms on
 *   the rewrite against 7.1 on the scatter.  The rows next to sampled ones
 *   tell: the rule holds off when most sampled rows have the next row's key
 *   (runs of CD_SCATTER_FEW_ROWS rows and more). */
#define CD_SCATTER_FEW_ROWS 4
#define CD_FEW_ROWS_KEY_BYTES 8
#define CD_RUN_PROBES 4096

/* Whether the groups of the `nrows` rows of `rows` (NULL: the first nrows)
 * hold a few rows each on the estimate (k_card over pop) and that estimate
 * can be taken at its word: the keys narrow, and the sampled rows' keys
 * mostly unlike the next row's (see CD_SCATTER_FEW_ROWS). */
static bool cd_few_rows(ray_t** K_cols, int n_K, const int64_t* rows, int64_t nrows,
                        int64_t pop, int64_t k_card) {
    if (k_card < pop / CD_SCATTER_FEW_ROWS) return false;
    int64_t kb = 0;
    for (int j = 0; j < n_K; j++) kb += col_esz(K_cols[j]);
    if (kb > CD_FEW_ROWS_KEY_BYTES) return false;
    const int64_t len = K_cols[0]->len;
    const int64_t n = nrows < CD_RUN_PROBES ? nrows : CD_RUN_PROBES;
    int64_t probed = 0, same = 0;
    for (int64_t i = 0; i < n; i++) {
        const int64_t j = agg_est_sample_row(i, n, nrows);
        const int64_t r = rows ? rows[j] : j;
        if (r + 1 >= len) continue;
        bool eq = true;
        for (int k = 0; k < n_K && eq; k++) {
            const ray_t* c = K_cols[k];
            const void* d = ray_data((ray_t*)c);
            eq = read_col_i64(d, r, c->type, c->attrs) == read_col_i64(d, r + 1, c->type, c->attrs);
        }
        probed++;
        same += eq;
    }
    /* a run of L rows has its next row alike for L-1 of them */
    return probed > 0 && same * CD_SCATTER_FEW_ROWS < probed * (CD_SCATTER_FEW_ROWS - 1);
}

/* Whether the two-pass rewrite (group by (K, X), then count per K; query.c)
 * beats grouping by K and counting distinct X over each group's slice — the
 * path a `(count (distinct X))` takes beside other aggregates, and the one
 * the planner falls back to when this returns false (#756).
 *
 * The rewrite wins when its (K, X) grouping is dense: the packed key space
 * — the product of the keys' spans and X's — fits the row count, so the
 * dedup is a direct-index pass.  Past that it is a radix grouping that
 * materializes and orders every (K, X) tuple — 1.8 GB and 3x the time of
 * the slice dedup at 10 M rows with 45 groups of 3 M distinct values —
 * unless the groups are so many that the scatter's own machinery is the
 * slower one: at 2 M and 5 M groups the rewrite took 1.3x to 2x less time,
 * at 750 K groups whose (K, X) tuples were as many as the rows the scatter
 * took 1.3x less time and 1.9x less memory, and at 750 K groups whose
 * tuples were a sixth of the rows the rewrite took 1.3x less time; below
 * 256 K groups the scatter is the route (#756) unless the groups hold a few
 * rows each (CD_SCATTER_FEW_ROWS, #900).  Few groups do not favour
 * the rewrite: at 2 to 9 groups of 3 M to 6 M values on 28 workers the
 * slice dedup took the same time or less and 40% of the memory, and the
 * issue's 45 groups on 46 workers would otherwise have taken the rewrite at
 * 3x the time.  A group holding many workers' shares of the rows takes
 * the rewrite (CD_SCATTER_SKEW).  The group, value and tuple counts and
 * the largest group's rows are sampled estimates (agg_group_card_sample)
 * over the `nrows` rows of `rows` when a `where:` selected them — a filter
 * that drops a dominant value hides the groups and the shares of what
 * remains — else over the table; half a millisecond at 10 M rows.  A
 * skewed or clustered key the sample cannot exhaust estimates high,
 * towards the rewrite. */
/* The sampled count of the groups is a lower bound for a key the sample
 * reads mostly as singletons — six million search phrases over thirteen
 * million rows, most on one row and a few on thousands, read as a few
 * hundred thousand (the Chao1 takes the phrases seen twice for the whole
 * tail's repeats).  Before the slices are chosen on such a count, the key
 * columns are counted approximately in full (ray_count_distinct_approx,
 * parallel, a few milliseconds at 100 M rows): a column past the many-groups
 * mark makes the tuple past it.  Over the whole table, not the selection —
 * an upper bound that errs towards the rewrite. */
static bool cd_many_groups_in_full(ray_t** K_cols, int n_K) {
    for (int j = 0; j < n_K; j++) {
        ray_t* k = K_cols[j];
        /* the count reads the column whole, a chunk per thread: a mapped
         * column not in memory is asked for ahead as one range, else each
         * thread waits on its chunk's pages in turn */
        if (ray_pool_scan_on() && ray_col_cold(k))
            ray_pool_want(ray_data(k), (size_t)k->len * col_esz(k));
        ray_t* c = ray_count_distinct_approx(k);
        if (!c) return false;
        bool many = !RAY_IS_ERR(c) && c->type == -RAY_I64 && c->i64 > CD_SCATTER_MANY_GROUPS;
        if (RAY_IS_ERR(c)) ray_error_free(c); else ray_release(c);
        if (many) return true;
    }
    return false;
}

bool ray_cd_two_pass_preferred(ray_t** K_cols, int n_K, ray_t* X_col,
                               const int64_t* rows, int64_t nrows, int64_t population,
                               int64_t workers) {
    if (n_K < 1 || n_K > 15) return true;
    const int64_t pop = population > nrows ? population : nrows;
    int64_t k_est[15], k_card = 0, k_max = 0, x_est = 0, t_est = 0;
    if (!agg_group_card_sample(K_cols, (uint32_t)n_K, (uint32_t)n_K, rows, nrows, population,
                               k_est, &k_card, &k_max, NULL))
        return true;                      /* K unbounded (a key the estimate does not cover) */
    if (!agg_group_card_sample(&X_col, 1, 1, rows, nrows, population, &x_est, NULL, NULL, NULL))
        return false;                     /* X unbounded: (K, X) is radix; the slices dedup */
    const int64_t nrows_list = nrows;
    nrows = pop;                          /* the rows the estimates describe */
    /* the packed (K, X) key space: the keys' spans times X's */
    int64_t k_span = 1;
    for (int j = 0; j < n_K; j++) {
        if (k_span > nrows / k_est[j]) { k_span = nrows + 1; break; }
        k_span *= k_est[j];
    }
    if (k_span <= nrows / x_est) return true;        /* dense: a direct-index dedup */
    /* a dominant group: the scatter would dedup it on one worker */
    if (workers > 1 && k_max > nrows / workers * CD_SCATTER_SKEW) return true;
    /* groups of a few rows: the scatter pays per group, the rewrite per row;
     * not on the whole table's count for a `where:` it could not sample
     * (population < 0) */
    if (population >= 0 && cd_few_rows(K_cols, n_K, rows, nrows_list, nrows, k_card)) return true;
    if (k_card > CD_SCATTER_MANY_GROUPS) return true;
    /* the slices on a count the sample cannot vouch for (more sampled
     * singletons than the Chao1's repeats explain: any count past the
     * sample's size): a full approximate count may say many groups */
    if (k_card > AGG_EST_SAMPLE_ROWS && cd_many_groups_in_full(K_cols, n_K)) return true;
    if (k_card <= CD_SCATTER_MAX_GROUPS) return false;
    /* a radix (K, X) pass over 256 K to 1 M groups: the rewrite wins when
     * that pass dedups, the scatter when the tuples are nearly the rows */
    ray_t* cols[16];
    for (int j = 0; j < n_K; j++) cols[j] = K_cols[j];
    cols[n_K] = X_col;
    if (!agg_group_card_sample(cols, (uint32_t)n_K + 1, (uint32_t)n_K, rows,
                               population > 0 ? nrows_list : nrows, population,
                               NULL, NULL, NULL, &t_est))
        return true;
    return t_est < nrows - nrows / 4;
}

/* ══════════════════════════════════════════
 * Bounded grouped count-distinct
 * ══════════════════════════════════════════
 *
 * The per-group slices (count_distinct_per_group_buf, query.c) take a row
 * map (8 B a row), a row index ordered by group (8 B a row) and a hash table
 * per group sized by its rows, and gather the values through the index: on a
 * 100M-row table that is 1.6 GB of row-sized scratch read at random, which a
 * small machine spills to disk and rewrites several times over.  The global
 * hash past 50 K groups scatters 16 B a row besides the row map.
 *
 * Here the K and X columns are read in order, a chunk at a time.  Phase A
 * (a task per run of a multiple of CDB_TASK_ROWS rows) maps each row to its
 * group (through the key, a row map, or the caller's map), hashes
 * the (group, value) pair, drops a pair the task saw a moment ago and sorts
 * the rest by partition (the hash's top bits) into the chunk's record
 * buffer.  Phase B (a task per partition) adds the chunk's records of its
 * partition to that partition's set — open addressing over (value, group+1)
 * slots, 6 to 12 bytes each.  The sets hold each distinct pair once; the
 * record buffer and the staging hold a chunk — up to CDB_CHUNK_ROWS rows,
 * 18 B a row, within a quarter of the budget — and the per-worker counts a
 * few MB, whatever the row count.  The input is read once, the sets are
 * written in place: no structure grows with the rows past a chunk.
 *
 * The sets are what grows with the distinct pairs.  A set grows when phase
 * B fills it to load 3/4 (its task stops there; the main thread gives it a
 * block sized by the share of new pairs among the records so far, and phase
 * B goes on), so a set holds what its pairs need, not its raw records.  The
 * sets are sized against a budget — three quarters of the room under the
 * anon watermark, counting the blocks the heap can reuse, and no less than
 * a sixteenth of the watermark or a quarter of the slices' row buffers —
 * and when growing them would pass it, the partitions at the top of the
 * round's range are freed and left to a further round, which reads the
 * input again and keeps only their pairs.  Partitions are disjoint in
 * pairs, so a partition is counted in exactly one round; how many
 * partitions a round takes is set from the bytes per partition the previous
 * one ended with.  The first trim projects the round's sets over the rows
 * left: past CDB_MAX_ROUNDS budgets' worth the budget rises to a third of
 * that (up to the slices' row buffers), rather than re-reading the input
 * once a partition.
 *
 * Every set block is allocated and freed by the calling thread (phase B
 * only fills blocks the main thread handed it), so nothing is freed into a
 * worker's foreign list. */

#define CDB_TASK_ROWS   32768   /* rows per phase-A task (at most), a multiple of RAY_MORSEL_ELEMS */
#define CDB_TASK_ROWS_MIN 4096  /* the fewest, under a small budget */
#define CDB_MAX_ROUNDS  3       /* passes over the input before the sets may pass the budget */
#define CDB_CACHE       256     /* recent-pair cache entries per task */
#define CDB_SET_MIN_BYTES 1024  /* first block of a partition set */
#define CDB_MAX_PARTS   1024u
#define CDB_MAX_TASKS   512     /* phase-A tasks of a chunk */
#define CDB_CHUNK_ROWS  (INT64_C(1) << 26)  /* rows of a chunk at most (within the budget) */
#define CDB_SET_HOT     (INT64_C(128) << 10) /* bytes a partition's set, past which chunks are full */
#define CDB_SMALL_FROM  (INT64_C(32) << 20)  /* a full chunk's record bytes from which chunks start small */
#define CDB_PART_ROWS   65536   /* rows of a full chunk a partition, past 256 partitions */
#define CDB_LOCAL_CNT   (INT64_C(4) << 20)  /* per-worker count cells before atomics */
#define CDB_MIN_BUDGET  (INT64_C(4) << 20)  /* and a sixteenth of the watermark */
#define CDB_RA_BYTES    (INT64_C(48) << 20) /* input requested ahead of the scan */
#define CDB_SKEW        4       /* workers' shares of the rows a dominant group holds */
#define CDB_SAMPLE_ROWS (INT64_C(1) << 26) /* rows from which the route samples */
#define CDB_MAP_ROWS    (INT64_C(1) << 24) /* kept rows from which a map may beat the row map */
#define CDB_MAP_GROUP_ROWS 32               /* rows a group from which it does, whatever the pairs */

typedef struct { int64_t x; uint32_t g; uint32_t h; } cdb_rec_t;
typedef struct { int64_t x; uint64_t g; } cdb_recent_t;

typedef struct {
    const void* data;   /* NULL: every row reads `fill`, unless `src` */
    int64_t     lo, n;  /* global rows [lo, lo + n) */
    int8_t      type;
    uint8_t     attrs, esz;
    bool        cold;
    int64_t     fill;
    ray_col_src_t* src; /* an encoded column read by range (its cdb_col_t's own) */
} cdb_seg_t;

typedef struct {
    cdb_seg_t* seg;
    int64_t    nseg, rows;
    bool       narrow;  /* every cell is a 32-bit pattern (see cdb_col_open) */
    bool       bound;   /* own is bound: a single-file encoded column */
    ray_col_src_t own;
} cdb_col_t;

typedef struct {
    void*    blk;       /* cap values, then cap tags (group + 1, 0 = empty) */
    void*    old;       /* the previous slots, rehashed into blk by phase B */
    uint64_t cap, ocap;
    uint64_t bytes;     /* blk's buddy block: a power of two, header included */
    uint64_t obytes;    /* old's */
    int64_t  n;
    /* phase B over one chunk: the records of the partition (inc), those
     * taken (seen) and the new pairs among them (added), and where it
     * stopped when the set filled (task rt, record ri) */
    int64_t  inc, seen, added, ri;
    uint32_t rt;
    bool     fresh;     /* blk not initialised yet */
    bool     full;      /* stopped at load 3/4: to grow and go on */
} cdb_set_t;

typedef struct {
    cdb_col_t       key, val;
    const int64_t*  row_gid;
    ray_cd_gid_fn   gid_fn;     /* the caller's row -> group map (no key column) */
    const void*     gid_ctx;
    cdb_col_t*      gkeys;      /* [ngkeys] the columns gid_fn reads, asked for ahead */
    int             ngkeys;
    const int64_t*  kkeys;      /* key -> group + 1 */
    const uint32_t* ktag;
    uint64_t        kmask;
    int64_t         n_groups, nrows;
    const uint8_t*  sel_flg;
    const uint32_t* sel_offs;
    const uint16_t* sel_idx;
    int64_t         sel_nsegs;
    const int64_t*  sel_pre;    /* a row map over the kept rows: rank of each segment's first kept row */
    uint64_t        vmask;
    uint32_t        P, pshift, lo, hi, T, T_c;
    int64_t         S;          /* rows per phase-A task */
    int64_t         chunk_r0;
    cdb_rec_t*      recs;       /* [T * S] */
    cdb_rec_t*      stage;      /* [W * S] */
    uint16_t*       spart;      /* [W * S] */
    const uint32_t* plist;      /* phase B: the partitions of its tasks */
    int64_t*        toff;       /* [T * (P + 1)] */
    cdb_set_t*      sets;       /* [P] */
    int             var;        /* slot layout, see CDB_SET_FNS */
    int64_t*        cnt;        /* [W * n_groups], or [n_groups] when shared */
    bool            cnt_shared;
    bool            one_group;  /* no key: every row is group 0 */
    const uint8_t*  spilled;    /* [P] partitions a stream wrote to its file: counted apart */
    ray_scan_fail_t fail;       /* a range read's failure (encoded columns) */
    _Atomic(int64_t) done;
} cdb_ctx_t;

/* A slot of a set of `cap` slots from 32 hash bits (multiply-shift): any
 * capacity, so a set fills its buddy block (cdb_set_bytes). */
static inline uint64_t cdb_slot(uint32_t h, uint64_t cap) {
    return ((uint64_t)h * cap) >> 32;
}

static inline uint64_t cdb_hash(int64_t x, uint64_t g) {
    return cdf_fmix64((uint64_t)x * 0x9E3779B97F4A7C15ULL + g * 0xC2B2AE3D27D4EB4FULL);
}

static bool cdb_type_ok(int8_t t, bool is_val) {
    switch (t) {
    case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
    case RAY_DATE: case RAY_TIME: case RAY_TIMESTAMP: case RAY_SYM:
        return true;
    case RAY_F64:
        return is_val;
    default:
        return false;
    }
}

/* A cell as a key: integers widened with their sign, SYM ids and BOOL/U8
 * without, F64 through canon_f64_key — what the other count-distinct
 * kernels key a value by, nulls included (the sentinels are ordinary
 * integers, a SYM null is id 0, every NaN folds to one). */
static inline int64_t cdb_cell(const void* d, int64_t r, int8_t t, uint8_t attrs) {
    if (t == RAY_F64) return canon_f64_key(((const double*)d)[r]);
    return read_col_i64(d, r, t, attrs);
}

/* What the rows of a partition without the column read as: the type's
 * null, keyed as a stored one (BOOL/U8 have none: 0, as parted_fill_nulls
 * writes). */
static int64_t cdb_null_cell(int8_t t) {
    switch (t) {
    case RAY_I16: return NULL_I16;
    case RAY_I32: case RAY_DATE: case RAY_TIME: return NULL_I32;
    case RAY_I64: case RAY_TIMESTAMP: return NULL_I64;
    case RAY_F64: return canon_f64_key(NULL_F64);
    default: return 0;
    }
}

static void cdb_col_close(cdb_col_t* c) {
    ray_free_raw(c->seg);
    c->seg = NULL;
    if (c->bound) ray_col_src_release(&c->own);
    c->bound = false;
}

/* The segments of a flat, parted or MAPCOMMON column.  `narrow`: the low 32
 * bits of every cell identify it — the signed family (I16, I32, DATE, TIME)
 * whose cells are 32-bit integers widened, or the unsigned one (BOOL, U8,
 * SYM) while every cell is below 2^32 — so a set stores 4 bytes a value.
 * 1 when served, 0 when not (a type, a segment of another type), -1 when
 * memory ran out. */
static int cdb_col_open(cdb_col_t* c, ray_t* col, ray_t* tbl, bool is_val, ray_t** err) {
    memset(c, 0, sizeof(*c));
    *err = NULL;
    if (!col || RAY_IS_ERR(col)) return 0;
    int8_t base;
    int64_t n;
    if (col->type == RAY_ENCCOL) {
        /* a single-file generation-2 column, read a vector at a time by
         * the tasks (never decoded whole); a parted one is not served */
        ray_col_meta_t m;
        if (!ray_col_meta_of(col, &m) || RAY_IS_PARTED(m.type) || !cdb_type_ok(m.type, is_val)) return 0;
        ray_t* be = ray_col_src_bind(col, &c->own);
        if (be) { *err = be; return -1; }
        c->bound = true;
        base = c->own.type;
        n = 1;
        c->seg = (cdb_seg_t*)ray_calloc_raw(sizeof(cdb_seg_t));
        if (!c->seg) { cdb_col_close(c); *err = ray_error("oom", NULL); return -1; }
        c->seg[0].n = c->own.len;
        c->seg[0].type = base;
        c->seg[0].attrs = c->own.attrs;
        c->seg[0].esz = ray_col_src_esz(&c->own);
        c->seg[0].src = &c->own;
    } else if (col->type == RAY_MAPCOMMON) {
        ray_t** mp = (ray_t**)ray_data(col);
        ray_t* kv = mp[0];
        ray_t* rc = mp[1];
        if (!kv || !rc || RAY_IS_ERR(kv) || RAY_IS_ERR(rc) || rc->type != RAY_I64 ||
            !ray_is_vec(kv) || kv->len < rc->len || !cdb_type_ok(kv->type, is_val))
            return 0;
        base = kv->type;
        n = rc->len;
        c->seg = (cdb_seg_t*)ray_calloc_raw((size_t)(n > 0 ? n : 1) * sizeof(cdb_seg_t));
        if (!c->seg) { *err = ray_error("oom", NULL); return -1; }
        const int64_t* counts = (const int64_t*)ray_data(rc);
        for (int64_t p = 0; p < n; p++) {
            c->seg[p].n = counts[p] > 0 ? counts[p] : 0;
            c->seg[p].type = base;
            c->seg[p].fill = cdb_cell(ray_data(kv), p, kv->type, kv->attrs);
        }
    } else if (RAY_IS_PARTED(col->type)) {
        base = (int8_t)RAY_PARTED_BASETYPE(col->type);
        if (!cdb_type_ok(base, is_val)) return 0;
        ray_t** segs = (ray_t**)ray_data(col);
        int64_t ncnt = 0;
        const int64_t* cnt = parted_table_counts(tbl, &ncnt);
        n = col->len;
        c->seg = (cdb_seg_t*)ray_calloc_raw((size_t)(n > 0 ? n : 1) * sizeof(cdb_seg_t));
        if (!c->seg) { *err = ray_error("oom", NULL); return -1; }
        for (int64_t s = 0; s < n; s++) {
            ray_t* sg = segs[s];
            cdb_seg_t* d = &c->seg[s];
            d->type = base;
            if (sg && !RAY_IS_ERR(sg)) {
                if (sg->type != base || !ray_is_vec(sg)) { cdb_col_close(c); return 0; }
                d->data = sg->len > 0 ? ray_data(sg) : NULL;
                d->n = sg->len;
                d->attrs = sg->attrs;
                d->esz = ray_sym_elem_size(base, sg->attrs);
                d->cold = d->data && ray_col_cold(sg);
                if (!d->data) d->fill = 0;   /* no rows */
            } else {
                d->n = parted_seg_rows(segs, s, cnt, ncnt);
                d->fill = cdb_null_cell(base);
            }
        }
    } else {
        if (!ray_is_vec(col) || !cdb_type_ok(col->type, is_val)) return 0;
        base = col->type;
        n = 1;
        c->seg = (cdb_seg_t*)ray_calloc_raw(sizeof(cdb_seg_t));
        if (!c->seg) { *err = ray_error("oom", NULL); return -1; }
        c->seg[0].data = col->len > 0 ? ray_data(col) : NULL;
        c->seg[0].n = col->len;
        c->seg[0].type = base;
        c->seg[0].attrs = col->attrs;
        c->seg[0].esz = ray_sym_elem_size(base, col->attrs);
        c->seg[0].cold = c->seg[0].data && ray_col_cold(col);
    }
    c->nseg = n;
    int64_t lo = 0;
    for (int64_t s = 0; s < n; s++) { c->seg[s].lo = lo; lo += c->seg[s].n; }
    c->rows = lo;
    switch (base) {
    case RAY_I16: case RAY_I32: case RAY_DATE: case RAY_TIME:
        c->narrow = true;
        break;
    case RAY_BOOL: case RAY_U8: case RAY_SYM:
        c->narrow = true;
        for (int64_t s = 0; s < n && c->narrow; s++) {
            const cdb_seg_t* d = &c->seg[s];
            if (d->data || d->src ? d->esz > 4 : (uint64_t)d->fill > UINT32_MAX) c->narrow = false;
        }
        break;
    default:
        c->narrow = false;
    }
    return 1;
}

/* A flat column the caller's group map reads, one segment, for the
 * read-ahead only (cdb_want): any fixed-width cells, STR descriptors too.
 * False when memory ran out. */
static bool cdb_col_flat(cdb_col_t* c, ray_t* col) {
    memset(c, 0, sizeof(*c));
    c->seg = (cdb_seg_t*)ray_calloc_raw(sizeof(cdb_seg_t));
    if (!c->seg) return false;
    c->nseg = 1;
    c->seg[0].data = col->len > 0 ? ray_data(col) : NULL;
    c->seg[0].n = col->len;
    c->seg[0].type = col->type;
    c->seg[0].attrs = col->attrs;
    c->seg[0].esz = ray_sym_elem_size(col->type, col->attrs);
    c->seg[0].cold = c->seg[0].data && ray_col_cold(col);
    c->rows = col->len;
    return true;
}

bool ray_cd_bounded_col_ok(ray_t* col, bool is_val) {
    if (!col || RAY_IS_ERR(col)) return false;
    if (col->type == RAY_ENCCOL) {   /* from metadata: a single-file encoded column */
        ray_col_meta_t m;
        return ray_col_meta_of(col, &m) && !RAY_IS_PARTED(m.type) && cdb_type_ok(m.type, is_val);
    }
    if (col->type == RAY_MAPCOMMON) {
        ray_t* kv = ((ray_t**)ray_data(col))[0];
        return kv && !RAY_IS_ERR(kv) && ray_is_vec(kv) && cdb_type_ok(kv->type, is_val);
    }
    if (RAY_IS_PARTED(col->type))
        return cdb_type_ok((int8_t)RAY_PARTED_BASETYPE(col->type), is_val);
    return ray_is_vec(col) && cdb_type_ok(col->type, is_val);
}

/* The segment holding global row r (r < rows). */
static int64_t cdb_seek(const cdb_col_t* c, int64_t r) {
    int64_t a = 0, b = c->nseg - 1;
    while (a < b) {
        int64_t m = (a + b + 1) / 2;
        if (c->seg[m].lo <= r) a = m; else b = m - 1;
    }
    return a;
}

/* Cells [off, off + m) of a plain run of `type` at element size esz. */
static void cdb_cells(const void* data, int8_t type, uint8_t esz, int64_t off, int64_t m, int64_t* out) {
    if (type == RAY_F64) {
        const double* d = (const double*)data + off;
        for (int64_t i = 0; i < m; i++) out[i] = canon_f64_key(d[i]);
    } else if (esz == 8) {
        memcpy(out, (const int64_t*)data + off, (size_t)m * sizeof(int64_t));
    } else if (esz == 4) {
        if (type == RAY_SYM) {
            const uint32_t* d = (const uint32_t*)data + off;
            for (int64_t i = 0; i < m; i++) out[i] = d[i];
        } else {
            const int32_t* d = (const int32_t*)data + off;
            for (int64_t i = 0; i < m; i++) out[i] = d[i];
        }
    } else if (esz == 2) {
        if (type == RAY_SYM) {
            const uint16_t* d = (const uint16_t*)data + off;
            for (int64_t i = 0; i < m; i++) out[i] = d[i];
        } else {
            const int16_t* d = (const int16_t*)data + off;
            for (int64_t i = 0; i < m; i++) out[i] = d[i];
        }
    } else {
        const uint8_t* d = (const uint8_t*)data + off;
        for (int64_t i = 0; i < m; i++) out[i] = d[i];
    }
}

/* Cells of rows [r, r + n) into out[], from segment *si on; an encoded
 * segment through the caller's cursor (one per task, so a vector is
 * decoded once a task).  NULL or an owned error (a range read's). */
static ray_t* cdb_decode(const cdb_col_t* c, int64_t* si, int64_t r, int64_t n, int64_t* out,
                         ray_col_cursor_t* cur) {
    int64_t s = *si;
    while (n > 0) {
        while (r >= c->seg[s].lo + c->seg[s].n) s++;
        const cdb_seg_t* g = &c->seg[s];
        int64_t off = r - g->lo, m = g->n - off;
        if (m > n) m = n;
        if (g->src) {
            const ray_col_range_t* v;
            ray_t* err = ray_col_cursor_at(cur, off, &v);
            if (err) return err;
            int64_t vm = v->start + v->n - off;
            if (vm < m) m = vm;
            cdb_cells(v->data, v->type, ray_sym_elem_size(v->type, v->attrs), off - v->start, m, out);
        } else if (!g->data) {
            for (int64_t i = 0; i < m; i++) out[i] = g->fill;
        } else {
            cdb_cells(g->data, g->type, g->esz, off, m, out);
        }
        out += m; r += m; n -= m;
    }
    *si = s;
    return NULL;
}

/* Ask for the cold segments' bytes of rows [r0, r1). */
static void cdb_want(const cdb_col_t* c, int64_t r0, int64_t r1) {
    if (r0 >= r1) return;
    for (int64_t s = cdb_seek(c, r0); s < c->nseg && c->seg[s].lo < r1; s++) {
        const cdb_seg_t* g = &c->seg[s];
        if (!g->cold || !g->data) continue;
        int64_t a = r0 > g->lo ? r0 - g->lo : 0;
        int64_t b = r1 < g->lo + g->n ? r1 - g->lo : g->n;
        if (b > a)
            ray_vm_advise_willneed((char*)g->data + (size_t)a * g->esz,
                                   (size_t)(b - a) * g->esz);
    }
}

/* Ask for rows [r0, r1) of the columns the kernel reads — with a
 * selection, only the runs of morsels it keeps rows of. */
static void cdb_want_rows(const cdb_ctx_t* c, int64_t r0, int64_t r1) {
    if (!c->sel_flg) {
        if (!c->row_gid && !c->one_group && !c->gid_fn) cdb_want(&c->key, r0, r1);
        for (int k = 0; k < c->ngkeys; k++) cdb_want(&c->gkeys[k], r0, r1);
        cdb_want(&c->val, r0, r1);
        return;
    }
    int64_t m = r0 / RAY_MORSEL_ELEMS, m_end = (r1 + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS;
    while (m < m_end) {
        while (m < m_end && (m >= c->sel_nsegs || c->sel_flg[m] == RAY_SEL_NONE)) m++;
        int64_t run = m;
        while (m < m_end && m < c->sel_nsegs && c->sel_flg[m] != RAY_SEL_NONE) m++;
        if (m > run) {
            int64_t a = run * RAY_MORSEL_ELEMS > r0 ? run * RAY_MORSEL_ELEMS : r0;
            int64_t b = m * RAY_MORSEL_ELEMS < r1 ? m * RAY_MORSEL_ELEMS : r1;
            if (!c->row_gid && !c->one_group && !c->gid_fn) cdb_want(&c->key, a, b);
            for (int k = 0; k < c->ngkeys; k++) cdb_want(&c->gkeys[k], a, b);
            cdb_want(&c->val, a, b);
        }
    }
}

static inline int64_t cdb_gid(const cdb_ctx_t* c, int64_t k) {
    uint64_t h = (uint64_t)k * 0x9E3779B97F4A7C15ULL;
    h ^= h >> 33;
    uint64_t s = h & c->kmask;
    for (;;) {
        uint32_t t = c->ktag[s];
        if (!t) return -1;
        if (c->kkeys[s] == k) return (int64_t)t - 1;
        s = (s + 1) & c->kmask;
    }
}

/* Phase A: task t of the chunk takes rows [chunk_r0 + t*S, +S), keeps the
 * pairs whose partition is in [lo, hi) and lays them out in its region of
 * the record buffer partition by partition (toff[t][p] .. toff[t][p+1]). */
static void cdb_scatter_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    cdb_ctx_t* c = (cdb_ctx_t*)vctx;
    int64_t kbuf[RAY_MORSEL_ELEMS], xbuf[RAY_MORSEL_ELEMS];
    uint32_t hist[CDB_MAX_PARTS];
    cdb_recent_t recent[CDB_CACHE];
    static const int64_t zero_gid[RAY_MORSEL_ELEMS];   /* one_group: every row's group */
    const uint32_t P = c->P, lo = c->lo, hi = c->hi, pshift = c->pshift;
    const uint64_t vmask = c->vmask, ng = (uint64_t)c->n_groups;
    /* the encoded columns' cursors, on this task's stack */
    ray_col_fixed_t kfix, xfix;
    ray_col_cursor_t kcur, xcur;
    const bool kenc = c->key.bound, xenc = c->val.bound;
    if (kenc) ray_col_cursor_init_lent(&kcur, &c->key.own, &kfix);
    if (xenc) ray_col_cursor_init_lent(&xcur, &c->val.own, &xfix);
    for (int64_t t = start; t < end; t++) {
        int64_t r0 = c->chunk_r0 + t * c->S;
        int64_t r1 = r0 + c->S;
        if (r1 > c->nrows) r1 = c->nrows;
        if ((kenc || xenc) && ray_scan_failed(&c->fail)) {   /* the round is abandoned */
            atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
            continue;
        }
        ray_t* rerr = NULL;
        cdb_rec_t* st = c->stage + (size_t)wid * c->S;
        uint16_t*  sp = c->spart + (size_t)wid * c->S;
        memset(hist, 0, (size_t)P * sizeof(uint32_t));
        memset(recent, 0, sizeof(recent));
        int64_t ns = 0;
        int64_t ksi = c->row_gid || c->one_group || c->gid_fn ? 0 : cdb_seek(&c->key, r0);
        int64_t xsi = cdb_seek(&c->val, r0);
        int64_t klast = 0, glast = -2;
        for (int64_t m0 = r0; m0 < r1 && !rerr; m0 += RAY_MORSEL_ELEMS) {
            int64_t mn = r1 - m0 < RAY_MORSEL_ELEMS ? r1 - m0 : RAY_MORSEL_ELEMS;
            const uint16_t* idx = NULL;
            int64_t ni = mn;
            if (c->sel_flg) {
                int64_t seg = m0 / RAY_MORSEL_ELEMS;
                uint8_t f = seg < c->sel_nsegs ? c->sel_flg[seg] : RAY_SEL_NONE;
                if (f == RAY_SEL_NONE) continue;
                if (f != RAY_SEL_ALL) {
                    idx = c->sel_idx + c->sel_offs[seg];
                    ni = c->sel_offs[seg + 1] - c->sel_offs[seg];
                }
            }
            const int64_t* gb;
            /* gb is indexed by the kept row's rank in the vector (j) for a
             * compact row map and the caller's map, else by its row (i) */
            bool gb_rank = c->sel_pre != NULL;
            if (c->one_group) {
                gb = zero_gid;
            } else if (c->gid_fn) {
                c->gid_fn(c->gid_ctx, m0, idx, ni, kbuf);
                gb = kbuf;
                gb_rank = true;
            } else if (c->row_gid) {
                gb = c->sel_pre ? c->row_gid + c->sel_pre[m0 / RAY_MORSEL_ELEMS] : c->row_gid + m0;
            } else {
                if ((rerr = cdb_decode(&c->key, &ksi, m0, mn, kbuf, kenc ? &kcur : NULL)) != NULL) break;
                for (int64_t i = 0; i < mn; i++) {
                    int64_t k = kbuf[i];
                    if (k != klast || glast == -2) { klast = k; glast = cdb_gid(c, k); }
                    kbuf[i] = glast;
                }
                gb = kbuf;
            }
            if ((rerr = cdb_decode(&c->val, &xsi, m0, mn, xbuf, xenc ? &xcur : NULL)) != NULL) break;
            for (int64_t j = 0; j < ni; j++) {
                int64_t i = idx ? idx[j] : j;
                uint64_t g = (uint64_t)(gb_rank ? gb[j] : gb[i]);
                if (g >= ng) continue;             /* no group (negative too) */
                g++;
                int64_t x = (int64_t)((uint64_t)xbuf[i] & vmask);
                uint64_t h = cdb_hash(x, g);
                uint32_t p = (uint32_t)(h >> pshift);
                if (p < lo || p >= hi) continue;
                cdb_recent_t* e = &recent[(h >> 32) & (CDB_CACHE - 1)];
                if (e->g == g && e->x == x) continue;
                e->g = g; e->x = x;
                st[ns].x = x; st[ns].g = (uint32_t)g; st[ns].h = (uint32_t)h;
                sp[ns] = (uint16_t)p;
                hist[p]++;
                ns++;
            }
        }
        if (rerr) {
            ray_scan_fail_note(&c->fail, r0, rerr);
            atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
            continue;
        }
        int64_t* to = c->toff + (size_t)t * (P + 1);
        int64_t base = t * c->S;
        for (uint32_t p = 0; p < P; p++) {
            to[p] = base;
            uint32_t k = hist[p];
            hist[p] = (uint32_t)(base - t * c->S);
            base += k;
        }
        to[P] = base;
        cdb_rec_t* region = c->recs + t * c->S;
        for (int64_t i = 0; i < ns; i++) region[hist[sp[i]]++] = st[i];
        atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
    }
    if (kenc) ray_col_cursor_free(&kcur);
    if (xenc) ray_col_cursor_free(&xcur);
}

/* Slot layouts: values of VT, tags of GT — 4-byte values for a narrow
 * column, 2-byte tags below 65535 groups.  Rehash fills a fresh block
 * (from the old one when it grew), insert adds a run of records (the main
 * thread sized the block for all of them at load <= 3/4), count adds each
 * occupied slot to its group's count. */
#define CDB_SET_FNS(SFX, VT, GT)                                               \
static void cdb_rehash_##SFX(cdb_set_t* s) {                                   \
    VT* nx = (VT*)s->blk;                                                      \
    GT* ng = (GT*)((char*)s->blk + s->cap * sizeof(VT));                       \
    memset(ng, 0, s->cap * sizeof(GT));                                        \
    if (!s->old) return;                                                       \
    const VT* ox = (const VT*)s->old;                                          \
    const GT* og = (const GT*)((const char*)s->old + s->ocap * sizeof(VT));    \
    uint64_t cap = s->cap;                                                     \
    for (uint64_t i = 0; i < s->ocap; i++) {                                   \
        GT g = og[i];                                                          \
        if (!g) continue;                                                      \
        uint64_t slot = cdb_slot((uint32_t)cdb_hash((int64_t)ox[i], g), cap);  \
        while (ng[slot]) if (++slot == cap) slot = 0;                          \
        ng[slot] = g;                                                          \
        nx[slot] = ox[i];                                                      \
    }                                                                          \
}                                                                              \
static int64_t cdb_insert_##SFX(cdb_set_t* s, const cdb_rec_t* r, int64_t n) {  \
    VT* xs = (VT*)s->blk;                                                      \
    GT* gs = (GT*)((char*)s->blk + s->cap * sizeof(VT));                       \
    uint64_t cap = s->cap;                                                     \
    int64_t have = s->n;                                                       \
    int64_t room = (int64_t)(cap * 3 / 4);  /* load the set may reach */       \
    int64_t i = 0;                                                             \
    for (; i < n; i++) {                                                       \
        if (i + 8 < n) {                                                       \
            uint64_t ps = cdb_slot(r[i + 8].h, cap);                           \
            __builtin_prefetch(&gs[ps]);                                       \
            __builtin_prefetch(&xs[ps]);                                       \
        }                                                                      \
        GT g = (GT)r[i].g;                                                     \
        VT x = (VT)r[i].x;                                                     \
        uint64_t slot = cdb_slot(r[i].h, cap);                                 \
        for (;;) {                                                             \
            GT cur = gs[slot];                                                 \
            if (!cur) break;                                                   \
            if (cur == g && xs[slot] == x) break;                              \
            if (++slot == cap) slot = 0;                                       \
        }                                                                      \
        if (gs[slot]) continue;                /* seen before */               \
        if (have >= room) break;               /* full: grow, then go on */    \
        gs[slot] = g;                                                          \
        xs[slot] = x;                                                          \
        have++;                                                                \
    }                                                                          \
    s->n = have;                                                               \
    return i;                                                                  \
}                                                                              \
static void cdb_count_##SFX(const cdb_set_t* s, int64_t* cnt, bool shared) {   \
    const GT* gs = (const GT*)((const char*)s->blk + s->cap * sizeof(VT));     \
    if (shared) {                                                              \
        for (uint64_t i = 0; i < s->cap; i++)                                  \
            if (gs[i]) __atomic_fetch_add(&cnt[gs[i] - 1], 1, __ATOMIC_RELAXED); \
    } else {                                                                   \
        for (uint64_t i = 0; i < s->cap; i++)                                  \
            if (gs[i]) cnt[gs[i] - 1]++;                                       \
    }                                                                          \
}

CDB_SET_FNS(v8g4, int64_t, uint32_t)
CDB_SET_FNS(v8g2, int64_t, uint16_t)
CDB_SET_FNS(v4g4, uint32_t, uint32_t)
CDB_SET_FNS(v4g2, uint32_t, uint16_t)
#undef CDB_SET_FNS

static void cdb_rehash(int var, cdb_set_t* s) {
    switch (var) {
    case 0: cdb_rehash_v8g4(s); break;
    case 1: cdb_rehash_v8g2(s); break;
    case 2: cdb_rehash_v4g4(s); break;
    default: cdb_rehash_v4g2(s); break;
    }
}
static int64_t cdb_insert(int var, cdb_set_t* s, const cdb_rec_t* r, int64_t n) {
    switch (var) {
    case 0: return cdb_insert_v8g4(s, r, n);
    case 1: return cdb_insert_v8g2(s, r, n);
    case 2: return cdb_insert_v4g4(s, r, n);
    default: return cdb_insert_v4g2(s, r, n);
    }
}
static void cdb_count(int var, const cdb_set_t* s, int64_t* cnt, bool shared) {
    switch (var) {
    case 0: cdb_count_v8g4(s, cnt, shared); break;
    case 1: cdb_count_v8g2(s, cnt, shared); break;
    case 2: cdb_count_v4g4(s, cnt, shared); break;
    default: cdb_count_v4g2(s, cnt, shared); break;
    }
}

/* Phase B: task i adds the chunk's records of partition plist[i] to its
 * set, from where it stopped last, until they are all in or the set reaches
 * load 3/4 (`full`: the main thread grows it and dispatches it again). */
static void cdb_insert_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    cdb_ctx_t* c = (cdb_ctx_t*)vctx;
    for (int64_t i = start; i < end; i++) {
        uint32_t p = c->plist[i];
        cdb_set_t* s = &c->sets[p];
        if (s->fresh) { cdb_rehash(c->var, s); s->fresh = false; }
        s->full = false;
        int64_t before = s->n;
        for (uint32_t t = s->rt; t < c->T_c; t++, s->ri = 0) {
            const int64_t* to = c->toff + (size_t)t * (c->P + 1);
            int64_t n = to[p + 1] - to[p] - s->ri;
            if (n <= 0) continue;
            int64_t took = cdb_insert(c->var, s, c->recs + to[p] + s->ri, n);
            s->seen += took;
            if (took < n) { s->rt = t; s->ri += took; s->full = true; break; }
        }
        if (!s->full) { s->rt = c->T_c; s->ri = 0; }
        s->added += s->n - before;
        atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
    }
}

/* End of a round: each finished partition's pairs, counted per group. */
static void cdb_count_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    cdb_ctx_t* c = (cdb_ctx_t*)vctx;
    int64_t* cnt = c->cnt_shared ? c->cnt : c->cnt + (size_t)wid * (size_t)c->n_groups;
    for (int64_t i = start; i < end; i++) {
        uint32_t p = c->lo + (uint32_t)i;
        const cdb_set_t* s = &c->sets[p];
        if (s->blk && !(c->spilled && c->spilled[p])) cdb_count(c->var, s, cnt, c->cnt_shared);
        atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
    }
}

/* Run fn over n tasks: on the pool, or here.  False when tasks were
 * skipped (a cancel). */
static bool cdb_run(ray_pool_t* pool, bool par, ray_pool_fn fn, cdb_ctx_t* c, uint32_t n) {
    if (n == 0) return true;
    atomic_store_explicit(&c->done, 0, memory_order_relaxed);
    if (par) ray_pool_dispatch_n(pool, fn, c, n);
    else     fn(c, 0, 0, n);
    if (atomic_load_explicit(&c->done, memory_order_relaxed) != (int64_t)n) return false;
    if (ray_interrupted()) return false;
    if (pool && atomic_load_explicit(&pool->cancelled, memory_order_relaxed)) return false;
    return true;
}

static void cdb_free_set(cdb_set_t* s) {
    ray_free_raw(s->blk);
    ray_free_raw(s->old);
    memset(s, 0, sizeof(*s));
}

/* What the anon watermark leaves: the room under it, the committed blocks
 * the calling heap can reuse added back (a heap keeps the pools a query
 * freed; counted as taken they made a repeat of the same query look short of
 * memory).  INT64_MAX when the RAM is unknown. */
static int64_t cdb_room(void) {
    int64_t wm = ray_heap_anon_watermark();
    if (wm <= 0) return INT64_MAX;
    return wm - ray_heap_anon_committed() + ray_heap_anon_reusable();
}

/* The bytes the kernel may give its sets: three quarters of the room, and
 * when that is less, a sixteenth of the watermark or a quarter of the
 * slices' row buffers (`demand`), whichever is less, CDB_MIN_BUDGET at
 * least — a room used up by other work does not shrink the sets to nothing
 * (one round a partition). */
static int64_t cdb_budget(int64_t demand) {
    int64_t room = cdb_room();
    if (room == INT64_MAX) return INT64_MAX;
    int64_t b = room / 4 * 3;
    int64_t floor = ray_heap_anon_watermark() / 16;
    if (floor > demand / 4) floor = demand / 4;
    if (floor < CDB_MIN_BUDGET) floor = CDB_MIN_BUDGET;
    return b > floor ? b : floor;
}

/* Up to `cap` row indices spread evenly over the rows `sel` keeps; *pop
 * receives how many it keeps.  Returns the count. */
static int64_t cdb_sel_sample(ray_t* sel, int64_t nrows, int64_t* out, int64_t cap, int64_t* pop) {
    ray_rowsel_t* sm = ray_rowsel_meta(sel);
    const uint8_t* flg = ray_rowsel_flags(sel);
    const uint32_t* offs = ray_rowsel_offsets(sel);
    const uint16_t* idx = ray_rowsel_idx(sel);
    int64_t total = sm->total_pass;
    *pop = total;
    if (total <= 0) return 0;
    int64_t step = total / cap + (total % cap != 0);
    int64_t j = 0, next = 0, n = 0;   /* j: kept rows before this morsel */
    for (int64_t m = 0; m < (int64_t)sm->n_segs && n < cap; m++) {
        int64_t lo = m * RAY_MORSEL_ELEMS, hi = lo + RAY_MORSEL_ELEMS;
        if (hi > nrows) hi = nrows;
        if (flg[m] == RAY_SEL_NONE) continue;
        int64_t k = flg[m] == RAY_SEL_ALL ? hi - lo : (int64_t)(offs[m + 1] - offs[m]);
        while (next < j + k && n < cap) {
            int64_t at = next - j;
            out[n++] = lo + (flg[m] == RAY_SEL_ALL ? at : idx[offs[m] + at]);
            next += step;
        }
        j += k;
    }
    return n;
}

/* A partition both parted columns have rows in, the largest: the sample the
 * route reads them through.  -1 when there is none. */
static int64_t cdb_parted_rep(ray_t* key, ray_t* val) {
    ray_t** ks = (ray_t**)ray_data(key);
    ray_t** vs = (ray_t**)ray_data(val);
    int64_t best = -1, rows = 0;
    for (int64_t s = 0; s < key->len && s < val->len; s++) {
        ray_t* a = ks[s];
        ray_t* b = vs[s];
        if (!a || !b || RAY_IS_ERR(a) || RAY_IS_ERR(b) || a->len != b->len) continue;
        if (a->len > rows) { rows = a->len; best = s; }
    }
    return best;
}

/* The route's sample of the (key, value) pairs (agg_group_card_sample):
 * 1 with the largest group's rows in *kmax and the pairs in *pairs, over
 * the *rows_out rows the selection keeps (all nrows without one); 2 when
 * a column is not in memory as values — encoded, read by the bounded
 * kernel in order a vector at a time where the other kernels decode it
 * whole, or cold; 0 when nothing is sampled (below min_rows, a type the
 * sample does not read, a parted pair it cannot read alike, memory). */
static int cdb_route_sample(ray_t* key, ray_t* val, ray_t* sel, int64_t nrows, int64_t min_rows,
                            int64_t* kmax, int64_t* pairs, int64_t* rows_out) {
    bool kp = RAY_IS_PARTED(key->type) || key->type == RAY_MAPCOMMON;
    bool vp = RAY_IS_PARTED(val->type) || val->type == RAY_MAPCOMMON;
    ray_t* cols[2] = { key, val };
    int64_t srows = nrows, scale_num = 1, scale_den = 1;
    if (kp || vp) {
        if (!(RAY_IS_PARTED(key->type) && RAY_IS_PARTED(val->type))) return 0;
        int64_t r = cdb_parted_rep(key, val);
        if (r < 0) return 0;
        cols[0] = ((ray_t**)ray_data(key))[r];
        cols[1] = ((ray_t**)ray_data(val))[r];
        srows = cols[0]->len;
        scale_num = nrows;
        scale_den = srows > 0 ? srows : 1;
        sel = NULL;   /* a selection is over the whole table's rows */
    }
    /* an encoded column is not in memory as values either: it is read in
     * order, a vector at a time, where the slices would decode it whole */
    if (cols[0]->type == RAY_ENCCOL || cols[1]->type == RAY_ENCCOL) return 2;
    if (ray_col_cold(cols[0]) || ray_col_cold(cols[1])) return 2;
    if (nrows < min_rows) return 0;
    bool ok;
    if (sel) {
        int64_t cap = AGG_EST_SAMPLE_ROWS * 2, pop = 0;
        int64_t* rows = (int64_t*)ray_alloc_raw((size_t)cap * sizeof(int64_t));
        if (!rows) return 0;
        int64_t n = cdb_sel_sample(sel, nrows, rows, cap, &pop);
        ok = n > 0 && agg_group_card_sample(cols, 2, 1, rows, n, pop, NULL, NULL, kmax, pairs);
        ray_free_raw(rows);
        if (!ok) return 0;
        *rows_out = pop;
    } else {
        ok = agg_group_card_sample(cols, 2, 1, NULL, srows, 0, NULL, NULL, kmax, pairs);
        if (!ok) return 0;
        *kmax = (int64_t)((double)*kmax * scale_num / scale_den);
        *pairs = (int64_t)((double)*pairs * scale_num / scale_den);
        *rows_out = nrows;
    }
    return 1;
}

/* Whether the slices' row buffers — row map and index, 16 B a row, or row
 * map and scattered pairs past 50 K groups, 24 — and the flat copies they
 * make of parted or encoded columns, 8 B a row each, pass half of the room
 * under the anon watermark.  Past it they spill, and the gathers over them
 * and the inputs turn into rewrites of the spill files. */
static bool cdb_slices_short(ray_t* key, ray_t* val, int64_t nrows, int64_t n_groups) {
    bool kp = key && (RAY_IS_PARTED(key->type) || key->type == RAY_MAPCOMMON);
    bool vp = val && (RAY_IS_PARTED(val->type) || val->type == RAY_MAPCOMMON);
    bool ke = key && key->type == RAY_ENCCOL, ve = val && val->type == RAY_ENCCOL;   /* decoded whole by the slices */
    int64_t wm = ray_heap_anon_watermark();
    if (wm <= 0) return false;
    double need = (double)nrows * ((n_groups <= 50000 ? 16.0 : 24.0) + (kp || ke ? 8 : 0) + (vp || ve ? 8 : 0));
    /* the reusable blocks (a freelist walk) only when the room without
     * them is short */
    return need > (double)(wm - ray_heap_anon_committed()) / 2 &&
           need > (double)cdb_room() / 2;
}

bool ray_cd_slices_fit(ray_t* key, ray_t* val, int64_t nrows, int64_t n_groups) {
    return !cdb_slices_short(key, val, nrows, n_groups);
}

bool ray_cd_bounded_preferred(ray_t* tbl, ray_t* key, ray_t* val, ray_t* sel,
                              int64_t nrows, int64_t n_groups) {
    if (nrows <= 0 || n_groups <= 0) return false;
    /* Memory first: past the room the slices spill, the bounded kernel
     * whatever the data. */
    if (cdb_slices_short(key, val, nrows, n_groups)) return true;
    if (n_groups > 50000 || nrows < CDB_MIN_ROWS || !key || !val) return false;
    /* In memory both fit; the slices dedup each group in cache but serially
     * over a group, the bounded kernel spreads every pair over the workers
     * but holds the distinct pairs in sets read at random.  The bounded
     * kernel where one group holds more than CDB_SKEW workers' shares of the
     * rows (1.4x to 4x faster on 48 workers over 100 M rows, 3 groups or
     * 9 K with one of 18%) or the pairs dedup to a quarter of the rows
     * (6.5x, 2 K values a group); the slices for even groups of nearly
     * distinct pairs (1.6x faster there: 100 M rows, 9 K groups, 95 M
     * pairs).  A column read from storage is read here in order where the
     * slices gather it at the rows of each group.  Sampled estimates
     * (agg_group_card_sample) — over the rows a selection keeps, and over
     * one partition of a parted pair — from CDB_SAMPLE_ROWS rows: the
     * sample's scattered reads take some 6 ms, a quarter of a 10 M-row count
     * the slices finish in 25 ms. */
    int64_t kmax = 0, pairs = 0;
    int sr = cdb_route_sample(key, val, sel, nrows, CDB_SAMPLE_ROWS, &kmax, &pairs, &nrows);
    if (sr != 1) return sr == 2;
    ray_pool_t* pool = ray_pool_get();
    int64_t workers = pool ? ray_pool_total_workers(pool) : 1;
    if (workers > 1 && kmax > nrows / workers * CDB_SKEW) return true;
    return pairs <= nrows / 4;
}

bool ray_cd_map_preferred(ray_t* key, ray_t* val, ray_t* sel, int64_t nrows, int64_t n_groups) {
    int64_t rows = sel ? ray_rowsel_meta(sel)->total_pass : nrows;
    if (rows < CDB_MAP_ROWS || n_groups <= 0) return false;
    if (rows / n_groups >= CDB_MAP_GROUP_ROWS) return true;
    if (!key || !val) return false;
    int64_t kmax = 0, pairs = 0;
    int sr = cdb_route_sample(key, val, sel, nrows, CDB_MAP_ROWS, &kmax, &pairs, &rows);
    return sr == 2 || (sr == 1 && pairs <= rows / 2);
}

/* The bytes of the buddy block that holds `n` pairs at load 3/4: twice
 * `prev` at least (a power of two, header included). */
static uint64_t cdb_block_for(uint64_t prev, uint64_t n, size_t sb) {
    uint64_t nb = prev ? prev * 2 : CDB_SET_MIN_BYTES;
    while ((nb - 32) / sb * 3 < n * 4) nb <<= 1;
    return nb;
}

/* The pairs to size a full set for: its pairs, and the share of its records
 * so far that were new over the records it has left (a quarter over); for a
 * set without a block, the pairs a partition ended the last round with. */
static uint64_t cdb_want_pairs(const cdb_set_t* s, int64_t expect) {
    if (!s->blk) return expect > 0 ? (uint64_t)expect : 0;
    double rate = (double)(s->added + 1) / (double)(s->seen + 1);
    return (uint64_t)s->n + (uint64_t)(rate * (double)(s->inc - s->seen) * 1.25) + 16;
}

/* ray_cd_bounded's body; one_group: no key, every row is group 0 of 1. */
static ray_t* cdb_bounded_run(ray_t* tbl, ray_t* key_col, ray_t* grp_keys,
                        const int64_t* row_gid, ray_cd_gid_fn gid_fn, const void* gid_ctx,
                        ray_t* const* keys, int nkeys,
                        int64_t n_groups, ray_t* val_col, ray_t* sel, int64_t nrows, bool one_group);

ray_t* ray_cd_bounded(ray_t* tbl, ray_t* key_col, ray_t* grp_keys,
                      const int64_t* row_gid, int64_t n_groups,
                      ray_t* val_col, ray_t* sel, int64_t nrows) {
    return cdb_bounded_run(tbl, key_col, grp_keys, row_gid, NULL, NULL, NULL, 0, n_groups, val_col, sel, nrows, false);
}

ray_t* ray_cd_bounded_gid(ray_t* tbl, ray_cd_gid_fn gid_fn, const void* gid_ctx,
                          ray_t* const* keys, int nkeys,
                          int64_t n_groups, ray_t* val_col, ray_t* sel, int64_t nrows) {
    return cdb_bounded_run(tbl, NULL, NULL, NULL, gid_fn, gid_ctx, keys, nkeys, n_groups, val_col, sel, nrows, false);
}

ray_t* ray_cd_bounded_all(ray_t* val_col, int64_t nrows) {
    ray_t* r = cdb_bounded_run(NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0, 1, val_col, NULL, nrows, true);
    if (!r || RAY_IS_ERR(r)) return r;
    int64_t cnt = r->len > 0 ? ((const int64_t*)ray_data(r))[0] : 0;
    ray_release(r);
    return ray_i64(cnt);
}

/* A row map over the kept rows: the rank of each segment's first kept row
 * (sel_nsegs + 1 of them), set as c->sel_pre; NULL when memory ran out. */
static int64_t* cdb_sel_ranks(cdb_ctx_t* c) {
    int64_t* selpre = (int64_t*)ray_alloc_raw((size_t)(c->sel_nsegs + 1) * sizeof(int64_t));
    if (!selpre) return NULL;
    int64_t run = 0;
    for (int64_t s = 0; s < c->sel_nsegs; s++) {
        selpre[s] = run;
        if (c->sel_flg[s] == RAY_SEL_ALL) {
            int64_t lo = s * RAY_MORSEL_ELEMS;
            run += c->nrows - lo < RAY_MORSEL_ELEMS ? c->nrows - lo : RAY_MORSEL_ELEMS;
        } else if (c->sel_flg[s] != RAY_SEL_NONE) {
            run += c->sel_offs[s + 1] - c->sel_offs[s];
        }
    }
    selpre[c->sel_nsegs] = run;
    c->sel_pre = selpre;
    return selpre;
}

/* The key -> group map over the result's keys grp_keys[0, n_groups), in
 * khdr (zeroed, kcap keys then kcap tags; kcap a power of two at least
 * twice n_groups); a repeated key keeps its first group. */
static void cdb_key_map(cdb_ctx_t* c, void* khdr, uint64_t kcap, ray_t* grp_keys) {
    int64_t* kk = (int64_t*)khdr;
    uint32_t* kt = (uint32_t*)(kk + kcap);
    uint64_t kmask = kcap - 1;
    const void* gd = ray_data(grp_keys);
    for (int64_t gi = 0; gi < c->n_groups; gi++) {
        int64_t k = read_col_i64(gd, gi, grp_keys->type, grp_keys->attrs);
        uint64_t h = (uint64_t)k * 0x9E3779B97F4A7C15ULL;
        h ^= h >> 33;
        uint64_t s = h & kmask;
        while (kt[s] && kk[s] != k) s = (s + 1) & kmask;
        if (!kt[s]) { kt[s] = (uint32_t)(gi + 1); kk[s] = k; }   /* a repeat keeps the first */
    }
    c->kkeys = kk;
    c->ktag = kt;
    c->kmask = kmask;
}

/* ---- A selection of few rows: gathered, then counted at once ----
 *
 * When a selection keeps at most CDB_SMALL_SEL rows, the kernel's
 * geometry (chunks, tasks and partitions sized by the table's rows) costs
 * a round of dispatches every chunk over rows it does not keep.  Instead
 * one dispatch gathers each kept row's group and value (each task its
 * segments' rows, at their rank), and the pairs are counted in one hash
 * set: the counts the kernel gives, as it keys the pairs alike. */
#define CDB_SMALL_SEL 65536

static _Atomic(int64_t) cdb_small_runs_ctr = 0;
int64_t ray_cd_small_runs(void) {
    return atomic_load_explicit(&cdb_small_runs_ctr, memory_order_relaxed);
}
/* RAY_CD_SMALL=0 (tests) leaves every selection to the kernel. */
static bool cdb_small_on(void) {
    const char* e = getenv("RAY_CD_SMALL");
    return !(e && e[0] == '0');
}

typedef struct {
    cdb_ctx_t*     c;
    const int64_t* tpre;     /* [ntask + 1] kept rows before each task's segments */
    uint32_t       ntask;
    int64_t        n_segs;
    int64_t*       gx;       /* a pair a kept row: group + 1 (0: none), value */
} cdb_small_ctx_t;

static void cdb_small_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    cdb_small_ctx_t* s = (cdb_small_ctx_t*)vctx;
    cdb_ctx_t* c = s->c;
    int64_t kbuf[RAY_MORSEL_ELEMS], xbuf[RAY_MORSEL_ELEMS];
    static const int64_t zero_gid[RAY_MORSEL_ELEMS];   /* one_group: every row's group */
    const uint64_t vmask = c->vmask, ng = (uint64_t)c->n_groups;
    const bool by_key = !c->row_gid && !c->one_group && !c->gid_fn;
    ray_col_fixed_t kfix, xfix;
    ray_col_cursor_t kcur, xcur;
    const bool kenc = by_key && c->key.bound, xenc = c->val.bound;
    if (kenc) ray_col_cursor_init_lent(&kcur, &c->key.own, &kfix);
    if (xenc) ray_col_cursor_init_lent(&xcur, &c->val.own, &xfix);
    for (int64_t t = start; t < end; t++) {
        const int64_t s0 = s->n_segs * t / s->ntask, s1 = s->n_segs * (t + 1) / s->ntask;
        if (s0 >= s1 || s->tpre[t] == s->tpre[t + 1]) continue;
        int64_t* out = s->gx + 2 * s->tpre[t];
        ray_t* rerr = NULL;
        int64_t ksi = by_key ? cdb_seek(&c->key, s0 * RAY_MORSEL_ELEMS) : 0;
        int64_t xsi = cdb_seek(&c->val, s0 * RAY_MORSEL_ELEMS);
        int64_t klast = 0, glast = -2;
        for (int64_t seg = s0; seg < s1 && !rerr; seg++) {
            const uint8_t f = c->sel_flg[seg];
            if (f == RAY_SEL_NONE) continue;
            const int64_t m0 = seg * RAY_MORSEL_ELEMS;
            const int64_t mn = c->nrows - m0 < RAY_MORSEL_ELEMS ? c->nrows - m0 : RAY_MORSEL_ELEMS;
            const uint16_t* idx = NULL;
            int64_t ni = mn;
            if (f != RAY_SEL_ALL) {
                idx = c->sel_idx + c->sel_offs[seg];
                ni = c->sel_offs[seg + 1] - c->sel_offs[seg];
            }
            /* the kept rows' groups, as cdb_scatter_fn maps them */
            const int64_t* gb;
            bool gb_rank = c->sel_pre != NULL;
            if (c->one_group) {
                gb = zero_gid;
            } else if (c->gid_fn) {
                c->gid_fn(c->gid_ctx, m0, idx, ni, kbuf);
                gb = kbuf;
                gb_rank = true;
            } else if (c->row_gid) {
                gb = c->sel_pre ? c->row_gid + c->sel_pre[seg] : c->row_gid + m0;
            } else {
                if ((rerr = cdb_decode(&c->key, &ksi, m0, mn, kbuf, kenc ? &kcur : NULL)) != NULL) break;
                for (int64_t j = 0; j < ni; j++) {
                    int64_t i = idx ? idx[j] : j;
                    int64_t k = kbuf[i];
                    if (k != klast || glast == -2) { klast = k; glast = cdb_gid(c, k); }
                    kbuf[i] = glast;
                }
                gb = kbuf;
            }
            if ((rerr = cdb_decode(&c->val, &xsi, m0, mn, xbuf, xenc ? &xcur : NULL)) != NULL) break;
            for (int64_t j = 0; j < ni; j++) {
                int64_t i = idx ? idx[j] : j;
                uint64_t g = (uint64_t)(gb_rank ? gb[j] : gb[i]);
                *out++ = g < ng ? (int64_t)(g + 1) : 0;     /* no group (negative too): 0 */
                *out++ = (int64_t)((uint64_t)xbuf[i] & vmask);
            }
        }
        if (rerr) ray_scan_fail_note(&c->fail, s0 * RAY_MORSEL_ELEMS, rerr);
    }
    if (kenc) ray_col_cursor_free(&kcur);
    if (xenc) ray_col_cursor_free(&xcur);
}

/* The small route over `c` (columns open, the key map built, the row map's
 * ranks set): the counts into odata[n_groups].  NULL, or an owned error. */
static ray_t* cdb_small_run(cdb_ctx_t* c, int64_t* odata) {
    ray_pool_t* pool = ray_pool_get();
    const int64_t n_segs = c->sel_nsegs;
    const bool par = ray_pool_par_dispatch_ok(pool, c->nrows, 2 * CDB_TASK_ROWS);
    int64_t ntask = par ? (int64_t)ray_pool_total_workers(pool) * 4 : 1;
    if (ntask > n_segs) ntask = n_segs;
    if (ntask < 1) ntask = 1;
    cdb_small_ctx_t s = { .c = c, .ntask = (uint32_t)ntask, .n_segs = n_segs };
    int64_t* tpre = (int64_t*)ray_alloc_raw((size_t)(ntask + 1) * sizeof(int64_t));
    int64_t* gx = NULL;
    int64_t* hx = NULL;
    uint64_t* hg = NULL;
    ray_t* err = NULL;
    if (!tpre) return ray_error("oom", NULL);
    /* each task's first kept row */
    for (int64_t t = 0, run = 0; t <= ntask; t++) {
        tpre[t] = run;
        if (t == ntask) break;
        for (int64_t seg = n_segs * t / ntask; seg < n_segs * (t + 1) / ntask; seg++) {
            if (c->sel_flg[seg] == RAY_SEL_ALL) {
                int64_t lo = seg * RAY_MORSEL_ELEMS;
                run += c->nrows - lo < RAY_MORSEL_ELEMS ? c->nrows - lo : RAY_MORSEL_ELEMS;
            } else if (c->sel_flg[seg] != RAY_SEL_NONE) {
                run += c->sel_offs[seg + 1] - c->sel_offs[seg];
            }
        }
    }
    const int64_t kept = tpre[ntask];
    uint64_t cap = 16;
    while (cap < (uint64_t)kept * 2) cap <<= 1;
    gx = (int64_t*)ray_alloc_raw((size_t)(kept > 0 ? kept : 1) * 2 * sizeof(int64_t));
    hx = (int64_t*)ray_alloc_raw((size_t)cap * sizeof(int64_t));
    hg = (uint64_t*)ray_calloc_raw((size_t)cap * sizeof(uint64_t));
    if (!gx || !hx || !hg) { err = ray_error("oom", NULL); goto out; }
    s.tpre = tpre;
    s.gx = gx;
    atomic_fetch_add_explicit(&cdb_small_runs_ctr, 1, memory_order_relaxed);
    ray_profile_tick("count-distinct: small selection");
    uint64_t skips = ray_pool_skips(pool);
    if (par) ray_pool_dispatch_n(pool, cdb_small_fn, &s, (uint32_t)ntask);
    else cdb_small_fn(&s, 0, 0, ntask);
    if (ray_scan_failed(&c->fail)) { err = ray_scan_fail_finish(&c->fail, NULL); goto out; }
    if (par && ray_pool_skipped(pool, skips)) { err = ray_error("cancel", "interrupted"); goto out; }
    /* the distinct (value, group) pairs, each counted to its group once */
    const uint64_t mask = cap - 1;
    for (int64_t i = 0; i < kept; i++) {
        const uint64_t g = (uint64_t)gx[2 * i];
        if (!g) continue;
        const int64_t x = gx[2 * i + 1];
        uint64_t h = cdb_hash(x, g) & mask;
        while (hg[h] && (hg[h] != g || hx[h] != x)) h = (h + 1) & mask;
        if (hg[h]) continue;
        hg[h] = g;
        hx[h] = x;
        odata[g - 1]++;
    }
out:
    ray_free_raw(tpre);
    ray_free_raw(gx);
    ray_free_raw(hx);
    ray_free_raw(hg);
    return err;
}

static ray_t* cdb_bounded_run(ray_t* tbl, ray_t* key_col, ray_t* grp_keys,
                        const int64_t* row_gid, ray_cd_gid_fn gid_fn, const void* gid_ctx,
                        ray_t* const* keys, int nkeys,
                        int64_t n_groups, ray_t* val_col, ray_t* sel, int64_t nrows, bool one_group) {
    if (n_groups < 0 || nrows < 0) return NULL;
    if (n_groups >= (int64_t)UINT32_MAX - 1) return NULL;
    if (!row_gid && !gid_fn && !one_group && (!grp_keys || RAY_IS_ERR(grp_keys) || !ray_is_vec(grp_keys) ||
                     !cdb_type_ok(grp_keys->type, false) || grp_keys->len < n_groups))
        return NULL;

    cdb_ctx_t c;
    memset(&c, 0, sizeof(c));
    ray_scan_fail_init(&c.fail);
    c.one_group = one_group;
    ray_t* oerr = NULL;
    int rc = cdb_col_open(&c.val, val_col, tbl, true, &oerr);
    if (rc <= 0) return oerr;
    if (c.val.rows < nrows) { cdb_col_close(&c.val); return NULL; }
    if (!row_gid && !gid_fn && !one_group) {
        rc = cdb_col_open(&c.key, key_col, tbl, false, &oerr);
        if (rc <= 0) { cdb_col_close(&c.val); return oerr; }
        if (c.key.rows < nrows) { cdb_col_close(&c.key); cdb_col_close(&c.val); return NULL; }
    }

    ray_t* out = ray_vec_new(RAY_I64, n_groups);
    if (!out || RAY_IS_ERR(out)) {
        cdb_col_close(&c.key); cdb_col_close(&c.val);
        return out ? out : ray_error("oom", NULL);
    }
    out->len = n_groups;
    int64_t* odata = (int64_t*)ray_data(out);
    if (n_groups > 0) memset(odata, 0, (size_t)n_groups * sizeof(int64_t));
    if (n_groups == 0 || nrows == 0) {
        cdb_col_close(&c.key); cdb_col_close(&c.val);
        return out;
    }

    if (sel && ray_rowsel_meta(sel)->total_pass <= CDB_SMALL_SEL && cdb_small_on()) {
        ray_rowsel_t* sm = ray_rowsel_meta(sel);
        int64_t sn = (nrows + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS;
        c.row_gid = row_gid;
        c.gid_fn = gid_fn;
        c.gid_ctx = gid_ctx;
        c.n_groups = n_groups;
        c.nrows = nrows;
        c.vmask = c.val.narrow ? UINT32_MAX : UINT64_MAX;
        c.sel_flg = ray_rowsel_flags(sel);
        c.sel_offs = ray_rowsel_offsets(sel);
        c.sel_idx = ray_rowsel_idx(sel);
        c.sel_nsegs = sm->n_segs < sn ? sm->n_segs : sn;
        bool by_key = !row_gid && !gid_fn && !one_group;
        uint64_t kcap = 16;
        if (by_key) while (kcap < (uint64_t)n_groups * 2) kcap <<= 1;
        void* khdr = by_key ? ray_calloc_raw((size_t)kcap * (sizeof(int64_t) + sizeof(uint32_t))) : NULL;
        int64_t* selpre = row_gid ? cdb_sel_ranks(&c) : NULL;
        ray_t* serr = NULL;
        if ((by_key && !khdr) || (row_gid && !selpre)) serr = ray_error("oom", NULL);
        else {
            if (by_key) cdb_key_map(&c, khdr, kcap, grp_keys);
            serr = cdb_small_run(&c, odata);
        }
        ray_free_raw(khdr);
        ray_free_raw(selpre);
        cdb_col_close(&c.key);
        cdb_col_close(&c.val);
        if (serr) { ray_release(out); return serr; }
        return out;
    }

    ray_pool_t* pool = ray_pool_get();
    bool par = ray_pool_par_dispatch_ok(pool, nrows, 2 * CDB_TASK_ROWS);
    uint32_t W = par ? ray_pool_total_workers(pool) : 1;
    /* Chunks of up to CDB_CHUNK_ROWS rows, the rows split evenly over them,
     * in up to CDB_MAX_TASKS tasks of a multiple of CDB_TASK_ROWS rows.
     * Phase B adds the records a chunk has for a partition at once, and the
     * more of them, the more of them each line of the set it loads serves:
     * the pairs are mostly new, so a small chunk pays a miss a record (100 M
     * rows, 16 workers: phase B 190-350 ms over 1 M-row chunks, 55-95 ms
     * over one of the whole table). */
    int64_t nchunks = (nrows + CDB_CHUNK_ROWS - 1) / CDB_CHUNK_ROWS;
    int64_t chunk_want = (nrows + nchunks - 1) / nchunks;
    int64_t S = CDB_TASK_ROWS;
    uint32_t T = 1;
    if (par) {
        int64_t per = (chunk_want + CDB_MAX_TASKS - 1) / CDB_MAX_TASKS;
        S = (per + CDB_TASK_ROWS - 1) / CDB_TASK_ROWS * CDB_TASK_ROWS;
        if (S < CDB_TASK_ROWS) S = CDB_TASK_ROWS;
        T = (uint32_t)((chunk_want + S - 1) / S);
    }
    /* The record buffer and the staging (18 B a row of a task, T and W
     * tasks' worth) within a quarter of the budget: shorter tasks, then
     * fewer of them, down to one a worker. */
    int64_t budget_cap = (int64_t)((double)(sel ? ray_rowsel_meta(sel)->total_pass : nrows) * (n_groups <= 50000 ? 16.0 : 24.0));
    int64_t budget = cdb_budget(budget_cap);
    while ((int64_t)(T + W) * S * 18 > budget / 4 && S > CDB_TASK_ROWS_MIN) S /= 2;
    while ((int64_t)(T + W) * S * 18 > budget / 4 && T > W) T--;
    int64_t chunk_rows = (int64_t)T * S;
    /* Partitions: 8 a worker, and past 256 more as a chunk grows, so a
     * partition's set stays near cache size over a large chunk (100 M rows,
     * 1 M groups of distinct pairs: 1974 ms at 256, 1552 at 1024; 1000
     * groups of 211 values, whose sets stay small: 560 and 588). */
    uint32_t P = 256;
    while (P < CDB_MAX_PARTS && (P < 8 * W || chunk_rows / P > CDB_PART_ROWS)) P <<= 1;

    c.row_gid = row_gid;
    c.gid_fn = gid_fn;
    c.gid_ctx = gid_ctx;
    c.n_groups = n_groups;
    c.nrows = nrows;
    c.vmask = c.val.narrow ? UINT32_MAX : UINT64_MAX;
    c.P = P;
    c.pshift = 64 - (uint32_t)__builtin_ctz(P);
    c.T = T;
    c.S = S;
    c.var = (c.val.narrow ? 2 : 0) + (n_groups < 65535 ? 1 : 0);
    size_t sb = (c.val.narrow ? 4 : 8) + (n_groups < 65535 ? 2 : 4);   /* bytes a slot */
    if (sel) {
        ray_rowsel_t* sm = ray_rowsel_meta(sel);
        c.sel_flg = ray_rowsel_flags(sel);
        c.sel_offs = ray_rowsel_offsets(sel);
        c.sel_idx = ray_rowsel_idx(sel);
        c.sel_nsegs = sm->n_segs;
    }

    /* Working buffers: all sized by the workers, partitions and groups. */
    ray_t* err = NULL;
    void *khdr = NULL;
    uint32_t* plist = NULL;
    int64_t* selpre = NULL;
    uint64_t kcap = 16;
    bool by_key = !row_gid && !gid_fn && !one_group;   /* rows map to groups through the key table */
    if (by_key) while (kcap < (uint64_t)n_groups * 2) kcap <<= 1;
    bool cnt_shared = (int64_t)W * n_groups > CDB_LOCAL_CNT;
    size_t cnt_cells = cnt_shared ? (size_t)n_groups : (size_t)W * (size_t)n_groups;
    c.cnt_shared = cnt_shared;
    c.recs  = (cdb_rec_t*)ray_alloc_raw((size_t)chunk_rows * sizeof(cdb_rec_t));
    c.stage = (cdb_rec_t*)ray_alloc_raw((size_t)W * (size_t)S * sizeof(cdb_rec_t));
    c.spart = (uint16_t*)ray_alloc_raw((size_t)W * (size_t)S * sizeof(uint16_t));
    c.toff  = (int64_t*)ray_alloc_raw((size_t)T * (P + 1) * sizeof(int64_t));
    c.sets  = (cdb_set_t*)ray_calloc_raw((size_t)P * sizeof(cdb_set_t));
    c.cnt   = (int64_t*)ray_calloc_raw(cnt_cells * sizeof(int64_t));
    plist   = (uint32_t*)ray_alloc_raw((size_t)P * sizeof(uint32_t));
    if (by_key) khdr = ray_calloc_raw((size_t)kcap * (sizeof(int64_t) + sizeof(uint32_t)));
    if (!c.recs || !c.stage || !c.spart || !c.toff || !c.sets || !c.cnt || !plist ||
        (by_key && !khdr)) {
        err = ray_error("oom", NULL);
        goto done;
    }
    c.plist = plist;
    if (row_gid && c.sel_flg) {
        selpre = cdb_sel_ranks(&c);
        if (!selpre) { err = ray_error("oom", NULL); goto done; }
    }
    if (by_key) cdb_key_map(&c, khdr, kcap, grp_keys);

    if (nkeys > 0) {   /* the map's key columns, for the read-ahead */
        c.gkeys = (cdb_col_t*)ray_calloc_raw((size_t)nkeys * sizeof(cdb_col_t));
        if (!c.gkeys) { err = ray_error("oom", NULL); goto done; }
        for (; c.ngkeys < nkeys; c.ngkeys++)
            if (!cdb_col_flat(&c.gkeys[c.ngkeys], keys[c.ngkeys])) { err = ray_error("oom", NULL); goto done; }
    }

    int64_t overhead = (int64_t)chunk_rows * (int64_t)sizeof(cdb_rec_t) +
                       (int64_t)W * S * (int64_t)(sizeof(cdb_rec_t) + 2) +
                       (int64_t)cnt_cells * 8 + (int64_t)kcap * 12;
    if (budget != INT64_MAX) {
        int64_t floor = budget / 4;   /* the sets keep three quarters at least */
        budget = budget - overhead > floor ? budget - overhead : floor;
    }
    /* Past CDB_MAX_ROUNDS rounds' worth of pairs the sets may pass the
     * budget, up to what the slices would have taken; the first trim
     * projects the round's sets over the rows left. */
    bool projected = budget == INT64_MAX;
    bool want = ray_pool_scan_on() && nrows > 0;
    int64_t ra_rows = CDB_RA_BYTES / 12;
    if (ra_rows < 2 * chunk_rows) ra_rows = 2 * chunk_rows;

    /* Chunks start small — two tasks a worker of CDB_TASK_ROWS kept rows,
     * the chunk this kernel always took, its rows scaled by what a
     * selection keeps: while the sets stay within cache a small chunk's
     * records stay there too, where a large one writes them out to memory
     * and reads them back (100 M rows, 1000 groups of 211 values: 560 ms in
     * 1 M-row chunks, 627 in 64 M-row ones), but only where a full chunk's
     * records pass CDB_SMALL_FROM bytes: below that they stay in cache
     * anyway, and the small chunks cost a round of dispatches each, and of
     * set growth while the pairs keep coming (1 M rows, 7000 groups of a
     * million pairs, 2 workers: 47.7 ms in small chunks, 43.3 in one).
     * Sets heading past CDB_SET_HOT bytes a partition switch to the full
     * chunk and its tasks; a selection
     * that keeps no more than a small chunk's records of a full one starts
     * there (one round over few kept rows, not a round a million rows). */
    uint32_t T_s = par ? (T < 2 * W ? T : 2 * W) : 1;
    int64_t cur_S = S < CDB_TASK_ROWS ? S : CDB_TASK_ROWS;
    int64_t small_rows = (int64_t)T_s * cur_S;
    int64_t kept = sel ? ray_rowsel_meta(sel)->total_pass : nrows;
    if (kept > 0 && kept < nrows)
        small_rows = (int64_t)((double)small_rows * (double)nrows / (double)kept);
    int64_t cur_rows;
    if (chunk_rows * (int64_t)sizeof(cdb_rec_t) < CDB_SMALL_FROM) small_rows = chunk_rows;
    if (small_rows >= chunk_rows) {
        cur_rows = chunk_rows;
        cur_S = S;
    } else {
        int64_t per = (small_rows + T_s - 1) / T_s;
        if (per > cur_S) cur_S = (per + CDB_TASK_ROWS - 1) / CDB_TASK_ROWS * CDB_TASK_ROWS;
        if (cur_S > S) cur_S = S;
        cur_rows = (int64_t)T_s * cur_S;
        ray_profile_tick("count-distinct: small chunks");
    }
    uint32_t lo = 0, hi = P;
    int64_t expect = 0;   /* pairs a partition ended the last round with */
    while (lo < P) {
        c.lo = lo;
        c.hi = hi;
        int64_t live = 0;     /* bytes of the round's set blocks */
        int64_t ra_hi = 0;
        for (int64_t r0 = 0, r1 = 0; r0 < nrows; r0 = r1) {
            r1 = r0 + cur_rows < nrows ? r0 + cur_rows : nrows;
            if (want) {
                int64_t ra = r1 + ra_rows < nrows ? r1 + ra_rows : nrows;
                if (ra > ra_hi) {
                    cdb_want_rows(&c, ra_hi > r0 ? ra_hi : r0, ra);
                    ra_hi = ra;
                }
            }
            c.chunk_r0 = r0;
            c.S = cur_S;
            c.T_c = (uint32_t)((r1 - r0 + cur_S - 1) / cur_S);
            bool ran = cdb_run(pool, par, cdb_scatter_fn, &c, c.T_c);
            if (ray_scan_failed(&c.fail)) { err = ray_scan_fail_finish(&c.fail, NULL); goto done; }
            if (!ran) {
                err = ray_error("cancel", "interrupted");
                goto done;
            }
            /* The partitions with records in this chunk; a set without a
             * block gets one first. */
            uint32_t np = 0;
            for (uint32_t p = lo; p < c.hi; p++) {
                cdb_set_t* s = &c.sets[p];
                int64_t inc = 0;
                for (uint32_t t = 0; t < c.T_c; t++) {
                    const int64_t* to = c.toff + (size_t)t * (P + 1);
                    inc += to[p + 1] - to[p];
                }
                s->inc = inc; s->seen = s->added = 0; s->rt = 0; s->ri = 0;
                s->full = inc > 0 && !s->blk;
                if (inc > 0) plist[np++] = p;
            }
            /* Phase B, then the sets that filled grow and go on.  A set grows
             * to twice its block at least, and to the pairs its records so
             * far promise for the rest of them.  Growth that would pass the
             * budget frees the round's top partitions instead (a later round
             * counts them). */
            while (np > 0) {
                int64_t grow = 0;
                for (uint32_t i = 0; i < np; i++) {
                    cdb_set_t* s = &c.sets[plist[i]];
                    if (s->full) grow += (int64_t)cdb_block_for(s->bytes, cdb_want_pairs(s, expect), sb);
                }
                if (live + grow > budget && c.hi - lo > 1) {
                    if (!projected) {
                        /* the sets this round is heading for, over the rows left */
                        double rows_in = (double)r1;
                        double total = (double)(live + grow) * ((double)nrows / rows_in);
                        if (total > (double)budget * CDB_MAX_ROUNDS) {
                            int64_t nb = (int64_t)(total / CDB_MAX_ROUNDS);
                            if (nb > budget_cap) nb = budget_cap;
                            if (nb > budget) budget = nb;
                        }
                        projected = true;
                    }
                    bool trimmed = false;
                    while (live + grow > budget && c.hi - lo > 1) {
                        uint32_t p = c.hi - 1;
                        cdb_set_t* s = &c.sets[p];
                        if (s->full) grow -= (int64_t)cdb_block_for(s->bytes, cdb_want_pairs(s, expect), sb);
                        live -= (int64_t)s->bytes;
                        cdb_free_set(s);
                        c.hi--;
                        trimmed = true;
                    }
                    if (trimmed) {
                        uint32_t k = 0;
                        for (uint32_t i = 0; i < np; i++) if (plist[i] < c.hi) plist[k++] = plist[i];
                        np = k;
                        ray_profile_tick("count-distinct: partitions left to the next round");
                    }
                }
                for (uint32_t i = 0; i < np; i++) {
                    cdb_set_t* s = &c.sets[plist[i]];
                    if (!s->full) continue;
                    uint64_t nb = cdb_block_for(s->bytes, cdb_want_pairs(s, expect), sb);
                    uint64_t nc = (nb - 32) / sb;
                    if (nc > UINT32_MAX) { err = ray_error("oom", NULL); goto done; }
                    void* blk = ray_alloc_raw((size_t)(nb - 32));
                    if (!blk) { err = ray_error("oom", NULL); goto done; }
                    s->old = s->blk; s->ocap = s->cap; s->obytes = s->bytes;
                    s->blk = blk; s->cap = nc; s->bytes = nb;
                    s->fresh = true;
                    live += (int64_t)nb;
                }
                if (np == 0) break;
                bool ok = cdb_run(pool, par, cdb_insert_fn, &c, np);
                uint32_t k = 0;
                for (uint32_t i = 0; i < np; i++) {
                    cdb_set_t* s = &c.sets[plist[i]];
                    if (s->old) {
                        ray_free_raw(s->old);
                        live -= (int64_t)s->obytes;
                        s->old = NULL; s->ocap = 0; s->obytes = 0;
                    }
                    if (s->full) plist[k++] = plist[i];
                }
                np = k;
                if (!ok) { err = ray_error("cancel", "interrupted"); goto done; }
            }
            /* Sets heading past cache size, projected from the pairs the
             * chunk added (from the second chunk on: the first adds every
             * pair a few groups of few values have): the full chunks. */
            if (cur_rows < chunk_rows && r0 > 0 && r1 < nrows) {
                int64_t added = 0, held = 0;
                for (uint32_t p = lo; p < c.hi; p++) { added += c.sets[p].added; held += c.sets[p].n; }
                double per_pair = held > 0 ? (double)live / (double)held : (double)sb;
                double ahead = (double)added * (double)(nrows - r1) / (double)(r1 - r0);
                if (((double)live + ahead * per_pair) / (double)(c.hi - lo) > (double)CDB_SET_HOT) {
                    cur_rows = chunk_rows;
                    cur_S = S;
                    ray_profile_tick("count-distinct: full chunks");
                }
            }
        }
        hi = c.hi;
        if (!cdb_run(pool, par, cdb_count_fn, &c, hi - lo)) {
            err = ray_error("cancel", "interrupted");
            goto done;
        }
        int64_t pairs = 0;
        for (uint32_t p = lo; p < hi; p++) { pairs += c.sets[p].n; cdb_free_set(&c.sets[p]); }
        ray_profile_tick("count-distinct: bounded round");
        /* the next round: as many partitions as the budget holds at the
         * bytes a partition took in this one */
        int64_t per = live / (int64_t)(hi - lo);
        expect = pairs / (int64_t)(hi - lo);
        lo = hi;
        if (lo >= P) break;
        int64_t take = per > 0 ? budget / 8 * 7 / per : (int64_t)P;
        if (take < 1) take = 1;
        hi = (int64_t)lo + take < (int64_t)P ? lo + (uint32_t)take : P;
    }

    if (cnt_shared) {
        memcpy(odata, c.cnt, (size_t)n_groups * sizeof(int64_t));
    } else {
        for (uint32_t w = 0; w < W; w++) {
            const int64_t* wc = c.cnt + (size_t)w * (size_t)n_groups;
            for (int64_t g = 0; g < n_groups; g++) odata[g] += wc[g];
        }
    }

done:
    if (c.sets) for (uint32_t p = 0; p < P; p++) cdb_free_set(&c.sets[p]);
    ray_free_raw(c.sets);
    ray_free_raw(c.recs);
    ray_free_raw(c.stage);
    ray_free_raw(c.spart);
    ray_free_raw(c.toff);
    ray_free_raw(c.cnt);
    ray_free_raw(plist);
    ray_free_raw(selpre);
    ray_free_raw(khdr);
    cdb_col_close(&c.key);
    cdb_col_close(&c.val);
    for (int k = 0; k < c.ngkeys; k++) cdb_col_close(&c.gkeys[k]);
    ray_free_raw(c.gkeys);
    if (err) { ray_release(out); return err; }
    return out;
}

/* ---- Grouped count distinct by key partitions -----------------------------
 *
 * The bounded kernel above maps each row to its group through one table of
 * every group's key (or the caller's map): past a few million groups that
 * table is far larger than the caches, and a row's group costs a miss to
 * memory — 30% of a by-UserID count distinct's cycles over 100 M rows, and
 * once again for each count distinct of the select.  Here the rows are
 * partitioned by their key's hash instead, so a partition holds every row of
 * its groups and nothing else: each partition's groups get a table of their
 * own (built once from the result's keys, a few hundred KB), and a row finds
 * its group in the table of its partition while that partition is worked
 * on, in cache.  The partition is also the (group, value) pairs' partition,
 * so each partition's sets — one a count distinct, the bounded kernel's sets
 * and growth — count disjoint groups and need no merge.
 *
 * Phase A (a task per run of rows of a chunk) reads the key columns and
 * every value column a morsel at a time, drops a (key, value) the task saw a
 * moment ago and lays the rest out by partition, a record a value column:
 * the value and the key cells.  Phase B (a task per partition) looks each
 * record's key up in its partition's table and adds the (group, value) pair
 * to the column's set of that partition.  The tables, the sets and every
 * buffer are allocated and freed by the calling thread (phase B only fills
 * blocks handed to it), as in the bounded kernel; sets past the budget leave
 * the round's top partitions to a further round over the rows; the first
 * trim projects the sets over the rows left, and past CDB_MAX_ROUNDS
 * budgets' worth the budget rises to a third of that, as the bounded
 * kernel's does.
 *
 * A partition holds all the rows of its groups, so a group of many rows is
 * one worker's: the first round, a pass over every row, counts the rows
 * of every partition (those trimmed to later rounds too), and once one
 * partition has more than CDK_SKEW workers' shares of the rows counted (a
 * share 16 times a partition's at least, P >= 8 W) the kernel declines and
 * the caller's routes (which spread a group's pairs over the workers) take
 * the rows.  Rows, not records: a key of many rows and few values declines
 * as well. */

#define CDK_MAX_KEYS    2
#define CDK_MAX_VALS    4
#define CDK_PART_GROUPS 16384    /* groups a partition at most, past which the partitions double */
#define CDK_MAX_PARTS   4096u
#define CDK_BATCH       256      /* records a set insert takes at a time */
#define CDK_SKEW        2        /* workers' shares of the rows one partition may hold */

/* A pair a task saw a moment ago; tag the partition + 1 (0: empty). */
typedef struct { int64_t x, k0, k1; uint32_t tag; } cdk_recent_t;

typedef struct {
    cdb_col_t       key[CDK_MAX_KEYS];
    cdb_col_t       val[CDK_MAX_VALS];
    int             nk, nv, w;           /* w: words of a record, the value and nk key cells */
    uint64_t        vmask[CDK_MAX_VALS];
    int             var[CDK_MAX_VALS];   /* the sets' slot layout (CDB_SET_FNS) */
    int64_t         n_groups, nrows;
    const uint8_t*  sel_flg;
    const uint32_t* sel_offs;
    const uint16_t* sel_idx;
    int64_t         sel_nsegs;
    uint32_t        P, pshift, lo, hi;
    /* the partitions' key tables: partition p's groups are gl[goff[p],
     * goff[p + 1]) in group order, their key cells gk[(goff[p] + o) * nk ...],
     * and its slots tags[toffk[p], toffk[p + 1]) (a power of two of them)
     * hold o + 1 */
    ray_t* const*   grp;                 /* [nk] the result's keys (the build) */
    uint16_t*       gpart;               /* [n_groups] each group's partition (the build) */
    int64_t*        ghist;               /* [GT * P] (the build) */
    int64_t         ggrain;
    uint32_t        GT;
    int64_t*        goff;                /* [P + 1] */
    int64_t*        toffk;               /* [P + 1] */
    uint32_t*       gl;
    int64_t*        gk;
    uint32_t*       tags;
    /* phase A */
    int64_t         S, chunk_r0;
    uint32_t        T, T_c;
    int64_t*        recs[CDK_MAX_VALS];  /* [T * S * w] */
    int64_t*        toff[CDK_MAX_VALS];  /* [T * (P + 1)] */
    int64_t*        stage;               /* [W][nv][S * w] */
    uint16_t*       spart;               /* [W][nv][S] */
    uint32_t*       whist;               /* [W][nv][P] */
    uint32_t*       wrows;               /* [W][P] a chunk's rows by partition, first round; NULL after */
    cdk_recent_t*   wrecent;             /* [W][nv][CDB_CACHE] */
    int64_t*        wbuf;                /* [W][nk + nv][RAY_MORSEL_ELEMS] */
    ray_col_fixed_t* wfix;               /* [W][nk + nv] */
    /* phase B */
    cdb_set_t*      sets;                /* [nv * P] */
    const uint32_t* plist;
    int64_t*        cnt[CDK_MAX_VALS];   /* [n_groups]: the outputs */
    size_t          sb[CDK_MAX_VALS];    /* bytes a set slot */
    ray_scan_fail_t fail;
    _Atomic(int64_t) done;
} cdk_ctx_t;

static inline uint64_t cdk_khash(int64_t k0, int64_t k1) {
    return cdf_fmix64((uint64_t)k0 * 0x9E3779B97F4A7C15ULL ^ (uint64_t)k1 * 0xC2B2AE3D27D4EB4FULL);
}

static bool cdk_run(ray_pool_t* pool, bool par, ray_pool_fn fn, cdk_ctx_t* c, uint32_t n) {
    if (n == 0) return true;
    atomic_store_explicit(&c->done, 0, memory_order_relaxed);
    if (par) ray_pool_dispatch_n(pool, fn, c, n);
    else     fn(c, 0, 0, n);
    if (atomic_load_explicit(&c->done, memory_order_relaxed) != (int64_t)n) return false;
    if (ray_interrupted()) return false;
    if (pool && atomic_load_explicit(&pool->cancelled, memory_order_relaxed)) return false;
    return true;
}

static inline int64_t cdk_gcell(const cdk_ctx_t* c, int k, int64_t g) {
    const ray_t* v = c->grp[k];
    return read_col_i64(ray_data((ray_t*)v), g, v->type, v->attrs);
}

/* The build, pass 1: each group's partition, counted a task. */
static void cdk_gpart_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    cdk_ctx_t* c = (cdk_ctx_t*)vctx;
    for (int64_t t = start; t < end; t++) {
        int64_t* h = c->ghist + (size_t)t * c->P;
        int64_t g0 = t * c->ggrain, g1 = g0 + c->ggrain < c->n_groups ? g0 + c->ggrain : c->n_groups;
        for (int64_t g = g0; g < g1; g++) {
            int64_t k1 = c->nk > 1 ? cdk_gcell(c, 1, g) : 0;
            uint32_t p = (uint32_t)(cdk_khash(cdk_gcell(c, 0, g), k1) >> c->pshift);
            c->gpart[g] = (uint16_t)p;
            h[p]++;
        }
        atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
    }
}

/* Pass 2: the groups and their key cells laid out by partition, in group
 * order (ghist now holds each task's cursors). */
static void cdk_gscat_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    cdk_ctx_t* c = (cdk_ctx_t*)vctx;
    for (int64_t t = start; t < end; t++) {
        int64_t* cur = c->ghist + (size_t)t * c->P;
        int64_t g0 = t * c->ggrain, g1 = g0 + c->ggrain < c->n_groups ? g0 + c->ggrain : c->n_groups;
        for (int64_t g = g0; g < g1; g++) {
            int64_t o = cur[c->gpart[g]]++;
            c->gl[o] = (uint32_t)g;
            for (int k = 0; k < c->nk; k++) c->gk[o * c->nk + k] = cdk_gcell(c, k, g);
        }
        atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
    }
}

/* Pass 3: each partition's slots (zeroed); a repeated key keeps its first
 * group. */
static void cdk_gtab_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    cdk_ctx_t* c = (cdk_ctx_t*)vctx;
    const int nk = c->nk;
    for (int64_t p = start; p < end; p++) {
        uint32_t* tg = c->tags + c->toffk[p];
        uint64_t mask = (uint64_t)(c->toffk[p + 1] - c->toffk[p]) - 1;
        const int64_t* gk = c->gk + c->goff[p] * nk;
        int64_t n = c->goff[p + 1] - c->goff[p];
        for (int64_t o = 0; o < n; o++) {
            int64_t k0 = gk[o * nk], k1 = nk > 1 ? gk[o * nk + 1] : 0;
            uint64_t s = cdk_khash(k0, k1) & mask;
            for (;;) {
                uint32_t t = tg[s];
                if (!t) { tg[s] = (uint32_t)(o + 1); break; }
                const int64_t* u = gk + (int64_t)(t - 1) * nk;
                if (u[0] == k0 && (nk < 2 || u[1] == k1)) break;
                s = (s + 1) & mask;
            }
        }
        atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
    }
}

/* Ask for the cold segments' bytes of rows [r0, r1) of every column read
 * — with a selection, only the runs of morsels it keeps rows of. */
static void cdk_want_cols(const cdk_ctx_t* c, int64_t r0, int64_t r1) {
    for (int k = 0; k < c->nk; k++) cdb_want(&c->key[k], r0, r1);
    for (int j = 0; j < c->nv; j++) cdb_want(&c->val[j], r0, r1);
}

static void cdk_want_rows(const cdk_ctx_t* c, int64_t r0, int64_t r1) {
    if (!c->sel_flg) { cdk_want_cols(c, r0, r1); return; }
    int64_t m = r0 / RAY_MORSEL_ELEMS, m_end = (r1 + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS;
    while (m < m_end) {
        while (m < m_end && (m >= c->sel_nsegs || c->sel_flg[m] == RAY_SEL_NONE)) m++;
        int64_t run = m;
        while (m < m_end && m < c->sel_nsegs && c->sel_flg[m] != RAY_SEL_NONE) m++;
        if (m > run)
            cdk_want_cols(c, run * RAY_MORSEL_ELEMS > r0 ? run * RAY_MORSEL_ELEMS : r0,
                          m * RAY_MORSEL_ELEMS < r1 ? m * RAY_MORSEL_ELEMS : r1);
    }
}

/* Phase A: task t of the chunk takes rows [chunk_r0 + t*S, +S) and lays out
 * each value column's records of the partitions [lo, hi) in its region of
 * that column's buffer, partition by partition (toff[j][t][p] ..). */
static void cdk_scatter_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    cdk_ctx_t* c = (cdk_ctx_t*)vctx;
    const int nk = c->nk, nv = c->nv, w = c->w, nc = nk + nv;
    const uint32_t P = c->P, lo = c->lo, hi = c->hi, pshift = c->pshift;
    int64_t* buf = c->wbuf + (size_t)wid * nc * RAY_MORSEL_ELEMS;
    int64_t* kb[CDK_MAX_KEYS];
    int64_t* xb[CDK_MAX_VALS];
    for (int k = 0; k < nk; k++) kb[k] = buf + (size_t)k * RAY_MORSEL_ELEMS;
    for (int j = 0; j < nv; j++) xb[j] = buf + (size_t)(nk + j) * RAY_MORSEL_ELEMS;
    ray_col_cursor_t cur[CDK_MAX_KEYS + CDK_MAX_VALS];
    cdb_col_t* col[CDK_MAX_KEYS + CDK_MAX_VALS];
    for (int i = 0; i < nk; i++) col[i] = &c->key[i];
    for (int j = 0; j < nv; j++) col[nk + j] = &c->val[j];
    bool enc = false;
    for (int i = 0; i < nc; i++)
        if (col[i]->bound) {
            ray_col_cursor_init_lent(&cur[i], &col[i]->own, c->wfix + (size_t)wid * nc + i);
            enc = true;
        }
    for (int64_t t = start; t < end; t++) {
        int64_t r0 = c->chunk_r0 + t * c->S;
        int64_t r1 = r0 + c->S;
        if (r1 > c->nrows) r1 = c->nrows;
        if (enc && ray_scan_failed(&c->fail)) {   /* the round is abandoned */
            atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
            continue;
        }
        ray_t* rerr = NULL;
        int64_t ns[CDK_MAX_VALS];
        int64_t* st[CDK_MAX_VALS];
        uint16_t* sp[CDK_MAX_VALS];
        uint32_t* hist[CDK_MAX_VALS];
        cdk_recent_t* rc[CDK_MAX_VALS];
        for (int j = 0; j < nv; j++) {
            size_t wj = (size_t)wid * nv + j;
            st[j] = c->stage + wj * c->S * w;
            sp[j] = c->spart + wj * c->S;
            hist[j] = c->whist + wj * P;
            rc[j] = c->wrecent + wj * CDB_CACHE;
            memset(hist[j], 0, (size_t)P * sizeof(uint32_t));
            memset(rc[j], 0, CDB_CACHE * sizeof(cdk_recent_t));
            ns[j] = 0;
        }
        uint32_t* wr = c->wrows ? c->wrows + (size_t)wid * P : NULL;
        int64_t si[CDK_MAX_KEYS + CDK_MAX_VALS];
        for (int i = 0; i < nc; i++) si[i] = cdb_seek(col[i], r0);
        for (int64_t m0 = r0; m0 < r1 && !rerr; m0 += RAY_MORSEL_ELEMS) {
            int64_t mn = r1 - m0 < RAY_MORSEL_ELEMS ? r1 - m0 : RAY_MORSEL_ELEMS;
            const uint16_t* idx = NULL;
            int64_t ni = mn;
            if (c->sel_flg) {
                int64_t seg = m0 / RAY_MORSEL_ELEMS;
                uint8_t f = seg < c->sel_nsegs ? c->sel_flg[seg] : RAY_SEL_NONE;
                if (f == RAY_SEL_NONE) continue;
                if (f != RAY_SEL_ALL) {
                    idx = c->sel_idx + c->sel_offs[seg];
                    ni = c->sel_offs[seg + 1] - c->sel_offs[seg];
                }
            }
            for (int i = 0; i < nc && !rerr; i++)
                rerr = cdb_decode(col[i], &si[i], m0, mn, i < nk ? kb[i] : xb[i - nk],
                                  col[i]->bound ? &cur[i] : NULL);
            if (rerr) break;
            for (int64_t q = 0; q < ni; q++) {
                int64_t i = idx ? idx[q] : q;
                int64_t k0 = kb[0][i], k1 = nk > 1 ? kb[1][i] : 0;
                uint64_t h = cdk_khash(k0, k1);
                uint32_t p = (uint32_t)(h >> pshift);
                if (wr) wr[p]++;
                if (p < lo || p >= hi) continue;
                for (int j = 0; j < nv; j++) {
                    int64_t x = (int64_t)((uint64_t)xb[j][i] & c->vmask[j]);
                    uint32_t ri = (uint32_t)((h ^ ((uint64_t)x * 0x9E3779B97F4A7C15ULL)) >> 24) & (CDB_CACHE - 1);
                    cdk_recent_t* e = &rc[j][ri];
                    if (e->tag == p + 1 && e->x == x && e->k0 == k0 && e->k1 == k1) continue;
                    e->x = x; e->k0 = k0; e->k1 = k1; e->tag = p + 1;
                    int64_t* r = st[j] + ns[j] * w;
                    r[0] = x; r[1] = k0;
                    if (nk > 1) r[2] = k1;
                    sp[j][ns[j]] = (uint16_t)p;
                    hist[j][p]++;
                    ns[j]++;
                }
            }
        }
        if (rerr) {
            ray_scan_fail_note(&c->fail, r0, rerr);
            atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
            continue;
        }
        for (int j = 0; j < nv; j++) {
            int64_t* to = c->toff[j] + (size_t)t * (P + 1);
            int64_t base = t * c->S;
            for (uint32_t p = 0; p < P; p++) {
                to[p] = base;
                uint32_t k = hist[j][p];
                hist[j][p] = (uint32_t)(base - t * c->S);
                base += k;
            }
            to[P] = base;
            int64_t* region = c->recs[j] + (size_t)t * c->S * w;
            for (int64_t i = 0; i < ns[j]; i++) {
                int64_t* d = region + (int64_t)hist[j][sp[j][i]]++ * w;
                const int64_t* s = st[j] + i * w;
                for (int u = 0; u < w; u++) d[u] = s[u];
            }
        }
        atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
    }
    for (int i = 0; i < nc; i++) if (col[i]->bound) ray_col_cursor_free(&cur[i]);
}

/* The group + 1 of key (k0, k1) in partition p, 0 for none. */
static inline uint32_t cdk_group(const cdk_ctx_t* c, uint32_t p, int64_t k0, int64_t k1) {
    const uint32_t* tg = c->tags + c->toffk[p];
    uint64_t mask = (uint64_t)(c->toffk[p + 1] - c->toffk[p]) - 1;
    const int nk = c->nk;
    const int64_t* gk = c->gk + c->goff[p] * nk;
    uint64_t s = cdk_khash(k0, k1) & mask;
    for (;;) {
        uint32_t t = tg[s];
        if (!t) return 0;
        const int64_t* u = gk + (int64_t)(t - 1) * nk;
        if (u[0] == k0 && (nk < 2 || u[1] == k1)) return c->gl[c->goff[p] + t - 1] + 1;
        s = (s + 1) & mask;
    }
}

/* Phase B: task i adds the chunk's records of partition plist[i] to each
 * column's set of that partition, from where it stopped last, until they
 * are all in or the set reaches load 3/4 (`full`: the main thread grows it
 * and dispatches the partition again). */
static void cdk_insert_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    cdk_ctx_t* c = (cdk_ctx_t*)vctx;
    const int w = c->w, nk = c->nk;
    cdb_rec_t batch[CDK_BATCH];
    for (int64_t i = start; i < end; i++) {
        uint32_t p = c->plist[i];
        for (int j = 0; j < c->nv; j++) {
            cdb_set_t* s = &c->sets[(size_t)j * c->P + p];
            if (!s->blk || (!s->full && s->rt >= c->T_c)) continue;   /* nothing (left) to add */
            if (s->fresh) { cdb_rehash(c->var[j], s); s->fresh = false; }
            int64_t before = s->n;
            bool full = false;
            uint32_t t = s->rt;
            int64_t b = s->ri;
            for (; t < c->T_c; t++, b = 0) {
                const int64_t* to = c->toff[j] + (size_t)t * (c->P + 1);
                int64_t n = to[p + 1] - to[p];
                const int64_t* r = c->recs[j] + (size_t)to[p] * w;
                while (b < n) {
                    int64_t m = n - b < CDK_BATCH ? n - b : CDK_BATCH;
                    int64_t nb = 0;
                    for (int64_t q = b; q < b + m; q++) {
                        const int64_t* e = r + q * w;
                        uint32_t g = cdk_group(c, p, e[1], nk > 1 ? e[2] : 0);
                        batch[nb].x = e[0];
                        batch[nb].g = g;
                        batch[nb].h = (uint32_t)cdb_hash(e[0], g);
                        nb++;
                    }
                    int64_t took = cdb_insert(c->var[j], s, batch, nb);
                    s->seen += took;
                    b += took;
                    if (took < nb) { full = true; break; }
                }
                if (full) break;
            }
            s->full = full;
            s->rt = full ? t : c->T_c;
            s->ri = full ? b : 0;
            s->added += s->n - before;
        }
        atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
    }
}

/* End of a round: each finished partition's pairs, counted per group (a
 * group is in one partition: no two tasks write a count). */
static void cdk_count_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    cdk_ctx_t* c = (cdk_ctx_t*)vctx;
    for (int64_t i = start; i < end; i++) {
        uint32_t p = c->lo + (uint32_t)i;
        for (int j = 0; j < c->nv; j++) {
            const cdb_set_t* s = &c->sets[(size_t)j * c->P + p];
            if (s->blk) cdb_count(c->var[j], s, c->cnt[j], false);
        }
        atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
    }
}

int ray_cd_keyed(ray_t* tbl, ray_t* const* key_cols, ray_t* const* grp_keys, int nk,
                 int64_t n_groups, ray_t* const* val_cols, int nv, ray_t* sel, int64_t nrows,
                 ray_t** out, ray_t** err) {
    *err = NULL;
    for (int j = 0; j < nv; j++) out[j] = NULL;
    ray_pool_t* pool = ray_pool_get();
    bool par = ray_pool_par_dispatch_ok(pool, nrows, 2 * CDB_TASK_ROWS);
    if (!par) return 0;
    for (int k = 0; k < nk; k++) {
        if (!cdb_type_ok(grp_keys[k]->type, false)) return 0;
    }

    cdk_ctx_t c;
    memset(&c, 0, sizeof(c));
    ray_scan_fail_init(&c.fail);
    c.nk = nk; c.nv = nv; c.w = 1 + nk;
    c.n_groups = n_groups; c.nrows = nrows;
    c.grp = grp_keys;
    int served = 0;
    uint32_t* plist = NULL;
    int64_t* prows = NULL;
    int opened_k = 0, opened_v = 0;
    for (; opened_k < nk; opened_k++) {
        int rc = cdb_col_open(&c.key[opened_k], key_cols[opened_k], tbl, false, err);
        if (rc <= 0) goto done;
        /* the result's key reads as the rows' do: the same base type */
        if (c.key[opened_k].rows < nrows || c.key[opened_k].seg[0].type != grp_keys[opened_k]->type) {
            opened_k++;
            goto done;
        }
    }
    for (; opened_v < nv; opened_v++) {
        int rc = cdb_col_open(&c.val[opened_v], val_cols[opened_v], tbl, true, err);
        if (rc <= 0) goto done;
        if (c.val[opened_v].rows < nrows) { opened_v++; goto done; }
        c.vmask[opened_v] = c.val[opened_v].narrow ? UINT32_MAX : UINT64_MAX;
        c.var[opened_v] = (c.val[opened_v].narrow ? 2 : 0) + (n_groups < 65535 ? 1 : 0);
        c.sb[opened_v] = (c.val[opened_v].narrow ? 4 : 8) + (n_groups < 65535 ? 2 : 4);
    }

    uint32_t W = ray_pool_total_workers(pool);
    uint32_t P = 64;
    while (P < CDK_MAX_PARTS && (P < 8 * W || n_groups / P > CDK_PART_GROUPS)) P <<= 1;
    c.P = P;
    c.pshift = 64 - (uint32_t)__builtin_ctz(P);

    /* chunks and tasks as the bounded kernel's */
    int64_t nchunks = (nrows + CDB_CHUNK_ROWS - 1) / CDB_CHUNK_ROWS;
    int64_t chunk_want = (nrows + nchunks - 1) / nchunks;
    int64_t per = (chunk_want + CDB_MAX_TASKS - 1) / CDB_MAX_TASKS;
    int64_t S = (per + CDB_TASK_ROWS - 1) / CDB_TASK_ROWS * CDB_TASK_ROWS;
    if (S < CDB_TASK_ROWS) S = CDB_TASK_ROWS;
    uint32_t T = (uint32_t)((chunk_want + S - 1) / S);
    int64_t row_bytes = (int64_t)nv * (c.w * 8 + 2);   /* a record and its staging partition a column */
    int64_t kept = sel ? ray_rowsel_meta(sel)->total_pass : nrows;
    int64_t budget_cap = (int64_t)((double)kept * 24.0 * nv);
    int64_t budget = cdb_budget(budget_cap);
    while ((int64_t)(T + W) * S * row_bytes > budget / 4 && S > CDB_TASK_ROWS_MIN) S /= 2;
    while ((int64_t)(T + W) * S * row_bytes > budget / 4 && T > W) T--;
    int64_t chunk_rows = (int64_t)T * S;
    c.S = S; c.T = T;
    if (sel) {
        ray_rowsel_t* sm = ray_rowsel_meta(sel);
        c.sel_flg = ray_rowsel_flags(sel);
        c.sel_offs = ray_rowsel_offsets(sel);
        c.sel_idx = ray_rowsel_idx(sel);
        c.sel_nsegs = sm->n_segs;
    }

    /* the key tables: a partition's slots at least twice its groups */
    c.GT = W * 4;
    c.ggrain = (n_groups + c.GT - 1) / c.GT;
    if (c.ggrain < 4096) c.ggrain = 4096;
    c.GT = (uint32_t)((n_groups + c.ggrain - 1) / c.ggrain);
    c.goff  = (int64_t*)ray_alloc_raw((size_t)(P + 1) * sizeof(int64_t));
    c.toffk = (int64_t*)ray_alloc_raw((size_t)(P + 1) * sizeof(int64_t));
    c.ghist = (int64_t*)ray_calloc_raw((size_t)c.GT * P * sizeof(int64_t));
    c.gpart = (uint16_t*)ray_alloc_raw((size_t)n_groups * sizeof(uint16_t));
    c.gl    = (uint32_t*)ray_alloc_raw((size_t)n_groups * sizeof(uint32_t));
    c.gk    = (int64_t*)ray_alloc_raw((size_t)n_groups * nk * sizeof(int64_t));
    if (!c.goff || !c.toffk || !c.ghist || !c.gpart || !c.gl || !c.gk) { *err = ray_error("oom", NULL); goto done; }
    if (!cdk_run(pool, true, cdk_gpart_fn, &c, c.GT)) { *err = ray_error("cancel", "interrupted"); goto done; }
    {
        int64_t total = 0, slots = 0;
        for (uint32_t p = 0; p < P; p++) {
            c.goff[p] = total;
            c.toffk[p] = slots;
            int64_t cum = total;
            for (uint32_t t = 0; t < c.GT; t++) {
                int64_t n = c.ghist[(size_t)t * P + p];
                c.ghist[(size_t)t * P + p] = cum;
                cum += n;
            }
            uint64_t cap = 16;
            while (cap < (uint64_t)(cum - total) * 2) cap <<= 1;
            slots += (int64_t)cap;
            total = cum;
        }
        c.goff[P] = total;
        c.toffk[P] = slots;
        c.tags = (uint32_t*)ray_calloc_raw((size_t)slots * sizeof(uint32_t));
        if (!c.tags) { *err = ray_error("oom", NULL); goto done; }
    }
    if (!cdk_run(pool, true, cdk_gscat_fn, &c, c.GT)) { *err = ray_error("cancel", "interrupted"); goto done; }
    ray_free_raw(c.gpart); c.gpart = NULL;
    ray_free_raw(c.ghist); c.ghist = NULL;
    if (!cdk_run(pool, true, cdk_gtab_fn, &c, P)) { *err = ray_error("cancel", "interrupted"); goto done; }

    /* the outputs and the working buffers */
    for (int j = 0; j < nv; j++) {
        out[j] = ray_vec_new(RAY_I64, n_groups);
        if (!out[j] || RAY_IS_ERR(out[j])) {
            if (out[j]) *err = out[j]; else *err = ray_error("oom", NULL);
            out[j] = NULL;
            goto done;
        }
        out[j]->len = n_groups;
        c.cnt[j] = (int64_t*)ray_data(out[j]);
        memset(c.cnt[j], 0, (size_t)n_groups * sizeof(int64_t));
        c.recs[j] = (int64_t*)ray_alloc_raw((size_t)chunk_rows * c.w * sizeof(int64_t));
        c.toff[j] = (int64_t*)ray_alloc_raw((size_t)T * (P + 1) * sizeof(int64_t));
        if (!c.recs[j] || !c.toff[j]) { *err = ray_error("oom", NULL); goto done; }
    }
    c.stage   = (int64_t*)ray_alloc_raw((size_t)W * nv * S * c.w * sizeof(int64_t));
    c.spart   = (uint16_t*)ray_alloc_raw((size_t)W * nv * S * sizeof(uint16_t));
    c.whist   = (uint32_t*)ray_alloc_raw((size_t)W * nv * P * sizeof(uint32_t));
    c.wrows   = (uint32_t*)ray_calloc_raw((size_t)W * P * sizeof(uint32_t));
    prows     = (int64_t*)ray_calloc_raw((size_t)P * sizeof(int64_t));
    c.wrecent = (cdk_recent_t*)ray_alloc_raw((size_t)W * nv * CDB_CACHE * sizeof(cdk_recent_t));
    c.wbuf    = (int64_t*)ray_alloc_raw((size_t)W * (nk + nv) * RAY_MORSEL_ELEMS * sizeof(int64_t));
    c.wfix    = (ray_col_fixed_t*)ray_alloc_raw((size_t)W * (nk + nv) * sizeof(ray_col_fixed_t));
    c.sets    = (cdb_set_t*)ray_calloc_raw((size_t)nv * P * sizeof(cdb_set_t));
    plist     = (uint32_t*)ray_alloc_raw((size_t)P * sizeof(uint32_t));
    if (!c.stage || !c.spart || !c.whist || !c.wrows || !prows || !c.wrecent || !c.wbuf || !c.wfix ||
        !c.sets || !plist) {
        *err = ray_error("oom", NULL);
        goto done;
    }
    c.plist = plist;

    int64_t overhead = (int64_t)chunk_rows * nv * c.w * 8 + (int64_t)W * S * row_bytes +
                       c.toffk[P] * 4 + n_groups * (4 + 8 * nk);
    if (budget != INT64_MAX) {
        int64_t floor = budget / 4;
        budget = budget - overhead > floor ? budget - overhead : floor;
    }
    /* Past CDB_MAX_ROUNDS rounds' worth of pairs the sets may pass the
     * budget, up to budget_cap; the first trim projects the round's sets
     * over the rows left (as the bounded kernel does). */
    bool projected = budget == INT64_MAX;
    bool want = ray_pool_scan_on();
    int64_t ra_rows = CDB_RA_BYTES / 12;
    if (ra_rows < 2 * chunk_rows) ra_rows = 2 * chunk_rows;
    uint32_t lo = 0, hi = P;
    int64_t expect = 0;
    while (lo < P) {
        c.lo = lo;
        c.hi = hi;
        int64_t live = 0;
        int64_t ra_hi = 0;
        for (int64_t r0 = 0, r1 = 0; r0 < nrows; r0 = r1) {
            r1 = r0 + chunk_rows < nrows ? r0 + chunk_rows : nrows;
            if (want) {
                int64_t ra = r1 + ra_rows < nrows ? r1 + ra_rows : nrows;
                if (ra > ra_hi) { cdk_want_rows(&c, ra_hi > r0 ? ra_hi : r0, ra); ra_hi = ra; }
            }
            c.chunk_r0 = r0;
            c.T_c = (uint32_t)((r1 - r0 + S - 1) / S);
            bool ran = cdk_run(pool, true, cdk_scatter_fn, &c, c.T_c);
            if (ray_scan_failed(&c.fail)) { *err = ray_scan_fail_finish(&c.fail, NULL); goto done; }
            if (!ran) { *err = ray_error("cancel", "interrupted"); goto done; }
            if (c.wrows) {   /* the first round: the rows of every partition */
                int64_t rmax = 0;
                for (uint32_t p = 0; p < P; p++) {
                    for (uint32_t q = 0; q < W; q++) prows[p] += c.wrows[(size_t)q * P + p];
                    if (prows[p] > rmax) rmax = prows[p];
                }
                memset(c.wrows, 0, (size_t)W * P * sizeof(uint32_t));
                if (rmax > kept / (int64_t)W * CDK_SKEW) {
                    ray_profile_tick("count-distinct: keyed partitions declined, one key dominates");
                    goto done;
                }
            }
            uint32_t np = 0;
            for (uint32_t p = lo; p < c.hi; p++) {
                bool any = false;
                for (int j = 0; j < nv; j++) {
                    cdb_set_t* s = &c.sets[(size_t)j * P + p];
                    int64_t inc = 0;
                    for (uint32_t t = 0; t < c.T_c; t++) {
                        const int64_t* to = c.toff[j] + (size_t)t * (P + 1);
                        inc += to[p + 1] - to[p];
                    }
                    s->inc = inc; s->seen = s->added = 0; s->ri = 0;
                    s->rt = inc > 0 ? 0 : c.T_c;
                    s->full = inc > 0 && !s->blk;
                    any = any || inc > 0;
                }
                if (any) plist[np++] = p;
            }
            while (np > 0) {
                int64_t grow = 0;
                for (uint32_t i = 0; i < np; i++)
                    for (int j = 0; j < nv; j++) {
                        cdb_set_t* s = &c.sets[(size_t)j * P + plist[i]];
                        size_t sb = c.sb[j];
                        if (s->full) grow += (int64_t)cdb_block_for(s->bytes, cdb_want_pairs(s, expect), sb);
                    }
                if (live + grow > budget && c.hi - lo > 1) {
                    if (!projected) {
                        /* the sets this round is heading for, over the rows left */
                        double total = (double)(live + grow) * ((double)nrows / (double)r1);
                        if (total > (double)budget * CDB_MAX_ROUNDS) {
                            int64_t nb = (int64_t)(total / CDB_MAX_ROUNDS);
                            if (nb > budget_cap) nb = budget_cap;
                            if (nb > budget) budget = nb;
                        }
                        projected = true;
                    }
                    bool trimmed = false;
                    while (live + grow > budget && c.hi - lo > 1) {
                        uint32_t p = c.hi - 1;
                        for (int j = 0; j < nv; j++) {
                            cdb_set_t* s = &c.sets[(size_t)j * P + p];
                            size_t sb = c.sb[j];
                            if (s->full) grow -= (int64_t)cdb_block_for(s->bytes, cdb_want_pairs(s, expect), sb);
                            live -= (int64_t)s->bytes;
                            cdb_free_set(s);
                        }
                        c.hi--;
                        trimmed = true;
                    }
                    if (trimmed) {
                        uint32_t k = 0;
                        for (uint32_t i = 0; i < np; i++) if (plist[i] < c.hi) plist[k++] = plist[i];
                        np = k;
                        ray_profile_tick("count-distinct: keyed partitions left to the next round");
                    }
                }
                for (uint32_t i = 0; i < np; i++)
                    for (int j = 0; j < nv; j++) {
                        cdb_set_t* s = &c.sets[(size_t)j * P + plist[i]];
                        if (!s->full) continue;
                        size_t sb = c.sb[j];
                        uint64_t nb = cdb_block_for(s->bytes, cdb_want_pairs(s, expect), sb);
                        uint64_t ncap = (nb - 32) / sb;
                        if (ncap > UINT32_MAX) { *err = ray_error("oom", NULL); goto done; }
                        void* blk = ray_alloc_raw((size_t)(nb - 32));
                        if (!blk) { *err = ray_error("oom", NULL); goto done; }
                        s->old = s->blk; s->ocap = s->cap; s->obytes = s->bytes;
                        s->blk = blk; s->cap = ncap; s->bytes = nb;
                        s->fresh = true;
                        live += (int64_t)nb;
                    }
                if (np == 0) break;
                bool ok = cdk_run(pool, true, cdk_insert_fn, &c, np);
                uint32_t k = 0;
                for (uint32_t i = 0; i < np; i++) {
                    bool again = false;
                    for (int j = 0; j < nv; j++) {
                        cdb_set_t* s = &c.sets[(size_t)j * P + plist[i]];
                        if (s->old) {
                            ray_free_raw(s->old);
                            live -= (int64_t)s->obytes;
                            s->old = NULL; s->ocap = 0; s->obytes = 0;
                        }
                        again = again || s->full;
                    }
                    if (again) plist[k++] = plist[i];
                }
                np = k;
                if (!ok) { *err = ray_error("cancel", "interrupted"); goto done; }
            }
        }
        hi = c.hi;
        if (!cdk_run(pool, true, cdk_count_fn, &c, hi - lo)) { *err = ray_error("cancel", "interrupted"); goto done; }
        int64_t pairs = 0;
        for (uint32_t p = lo; p < hi; p++)
            for (int j = 0; j < nv; j++) {
                pairs += c.sets[(size_t)j * P + p].n;
                cdb_free_set(&c.sets[(size_t)j * P + p]);
            }
        ray_profile_tick("count-distinct: keyed round");
        ray_free_raw(c.wrows); c.wrows = NULL;   /* the rows are all counted */
        int64_t per_p = live / (int64_t)(hi - lo);
        expect = pairs / ((int64_t)(hi - lo) * nv);
        lo = hi;
        if (lo >= P) break;
        int64_t take = per_p > 0 ? budget / 8 * 7 / per_p : (int64_t)P;
        if (take < 1) take = 1;
        hi = (int64_t)lo + take < (int64_t)P ? lo + (uint32_t)take : P;
    }
    served = 1;

done:
    if (c.sets) for (uint32_t i = 0; i < (uint32_t)nv * c.P; i++) cdb_free_set(&c.sets[i]);
    ray_free_raw(c.sets);
    for (int j = 0; j < nv; j++) { ray_free_raw(c.recs[j]); ray_free_raw(c.toff[j]); }
    ray_free_raw(c.stage);
    ray_free_raw(c.spart);
    ray_free_raw(c.whist);
    ray_free_raw(c.wrows);
    ray_free_raw(prows);
    ray_free_raw(c.wrecent);
    ray_free_raw(c.wbuf);
    ray_free_raw(c.wfix);
    ray_free_raw(plist);
    ray_free_raw(c.goff);
    ray_free_raw(c.toffk);
    ray_free_raw(c.ghist);
    ray_free_raw(c.gpart);
    ray_free_raw(c.gl);
    ray_free_raw(c.gk);
    ray_free_raw(c.tags);
    for (int k = 0; k < opened_k; k++) cdb_col_close(&c.key[k]);
    for (int j = 0; j < opened_v; j++) cdb_col_close(&c.val[j]);
    if (!served)
        for (int j = 0; j < nv; j++) if (out[j]) { ray_release(out[j]); out[j] = NULL; }
    return *err ? -1 : served;
}

/* ---- Resumable grouped count-distinct: open / push / finish -------------
 *
 * The bounded kernel's sets kept across calls, for a caller that has the
 * rows a piece at a time and never all at once (a select streamed chunk by
 * chunk, stream_sink.c).  Each push runs phases A and B of cdb_bounded_run
 * over the piece's rows with the caller's row -> group map; the sets of all
 * partitions stay live (no rounds: the input is not there to read again)
 * and grow as cdb_bounded_run grows them.  Finish counts each set's pairs
 * per group.  The value cells are read as the kernel reads them, so every
 * piece must give the same value in the same cell (the caller keeps one SYM
 * id space).
 *
 * The sets hold at most `room` bytes (ray_cd_stream_set_room).  When
 * growing the sets that filled would pass it, phase B first writes whole
 * partitions to a spill file — the largest sets, the full ones first, until
 * the sets and their growth fit in half the room — and empties them; they
 * fill again from there.  A partition is a disjoint slice of the (group,
 * value) pairs, so the count of one that was written is that of the union
 * of its writes and its last set: finish counts the partitions never
 * written as before and frees them, then rebuilds the written ones a batch
 * at a time within the room (each one's set and every write of it into one
 * set sized for them all) and counts them.  The file is unlinked as soon
 * as it is made, in the heap's spill directory (RAY_HEAP_SWAP, else TMPDIR,
 * else /tmp); it takes large pwrites at one shared tail, is read back once
 * and is closed with the stream, so no exit leaves it on disk.  A write is
 * an extent of at most CDS_PIECE pairs of one partition: their values, then
 * their tags (group + 1).  The workers' buffers for a dump or a rebuild
 * live as long as it does, counted in the sets' bytes. */

#define CDS_PIECE (INT64_C(1) << 13)   /* pairs an extent at most: a worker's dump and read buffers */

typedef struct { int64_t off; uint32_t n; uint32_t p; } cds_ext_t;

static _Atomic(int64_t) g_cds_spill_bytes;

int64_t ray_cd_stream_test_spill_bytes(void) {
    return atomic_load_explicit(&g_cds_spill_bytes, memory_order_relaxed);
}

/* ray_cd_stream_test_counts: at the finishes that read back, the partitions
 * written and those never written that had pairs; read-backs cancelled. */
static _Atomic(int64_t) g_cds_parts_spilled, g_cds_parts_kept, g_cds_rebuild_cancels;

void ray_cd_stream_test_counts(int64_t out[3]) {
    out[0] = atomic_load_explicit(&g_cds_parts_spilled, memory_order_relaxed);
    out[1] = atomic_load_explicit(&g_cds_parts_kept, memory_order_relaxed);
    out[2] = atomic_load_explicit(&g_cds_rebuild_cancels, memory_order_relaxed);
}

struct ray_cd_stream_s {
    cdb_ctx_t   c;        /* first: the stream is its pool tasks' context */
    ray_pool_t* pool;
    uint32_t    W;
    size_t      sb;       /* bytes a slot */
    size_t      vs;       /* bytes a value */
    int64_t     live;     /* bytes of the sets' blocks (and of buf while it lives) */
    int64_t     chunk_rows;
    bool        narrow;
    int64_t     room;     /* bytes the sets may hold */
    int         fd;       /* the spill file; -1 before the first spill */
    uint8_t*    spilled;  /* [P] partitions with pairs in the file; NULL before */
    uint32_t*   dlist;    /* [P] the partitions a dump or a rebuild takes */
    cds_ext_t*  ext;      /* [ecap] the file's extents */
    int64_t     ecap;
    int64_t*    eoff;     /* finish: partition p's extents are ext[eidx[eoff[p], eoff[p + 1])] */
    int64_t*    eidx;
    char*       buf;      /* [W] a worker's values, tags and records of an extent; a dump's or a rebuild's */
    _Atomic(int64_t) tail;   /* bytes written */
    _Atomic(int64_t) next;   /* extents taken */
    _Atomic(int)     ioerr;  /* a write or read failed */
};

static size_t cds_buf_stride(const ray_cd_stream_t* s) {
    return (size_t)CDS_PIECE * (s->vs + sizeof(uint32_t) + sizeof(cdb_rec_t));
}
static int64_t cds_buf_bytes(const ray_cd_stream_t* s) {
    return (int64_t)s->W * (int64_t)cds_buf_stride(s);
}
static bool cds_buf_take(ray_cd_stream_t* s) {
    if (!(s->buf = (char*)ray_alloc_raw((size_t)cds_buf_bytes(s)))) return false;
    s->live += cds_buf_bytes(s);
    return true;
}
static void cds_buf_drop(ray_cd_stream_t* s) {
    if (!s->buf) return;
    ray_free_raw(s->buf);
    s->buf = NULL;
    s->live -= cds_buf_bytes(s);
}

ray_cd_stream_t* ray_cd_stream_open(int8_t val_type, int64_t budget) {
    ray_cd_stream_t* s = (ray_cd_stream_t*)ray_calloc_raw(sizeof(ray_cd_stream_t));
    if (!s) return NULL;
    s->fd = -1;
    s->room = INT64_MAX;
    cdb_ctx_t* c = &s->c;
    s->pool = ray_pool_get();
    s->W = s->pool ? ray_pool_total_workers(s->pool) : 1;
    /* the low 32 bits identify a cell of the signed narrow family and of
     * BOOL/U8; SYM ids are kept whole (a piece's width is its own) */
    s->narrow = val_type == RAY_I16 || val_type == RAY_I32 || val_type == RAY_DATE ||
                val_type == RAY_TIME || val_type == RAY_BOOL || val_type == RAY_U8;
    uint32_t W = s->W;
    uint32_t T = 2 * W;
    if (T > 512) T = 512;
    int64_t S = CDB_TASK_ROWS;
    if (budget <= 0) budget = CDB_MIN_BUDGET;
    while ((int64_t)(T + W) * S * 18 > budget / 4 && S > CDB_TASK_ROWS_MIN) S /= 2;
    while ((int64_t)(T + W) * S * 18 > budget / 4 && T > W) T--;
    s->chunk_rows = (int64_t)T * S;
    /* every pair of the whole stream lands in these sets: the most
     * partitions, so each stays near cache size */
    uint32_t P = CDB_MAX_PARTS;
    c->P = P;
    c->pshift = 64 - (uint32_t)__builtin_ctz(P);
    c->T = T;
    c->S = S;
    c->vmask = s->narrow ? UINT32_MAX : UINT64_MAX;
    c->var = s->narrow ? 2 : 0;          /* 4-byte tags: the groups grow */
    s->vs = s->narrow ? 4 : 8;
    s->sb = s->vs + 4;
    c->recs  = (cdb_rec_t*)ray_alloc_raw((size_t)s->chunk_rows * sizeof(cdb_rec_t));
    c->stage = (cdb_rec_t*)ray_alloc_raw((size_t)W * (size_t)S * sizeof(cdb_rec_t));
    c->spart = (uint16_t*)ray_alloc_raw((size_t)W * (size_t)S * sizeof(uint16_t));
    c->toff  = (int64_t*)ray_alloc_raw((size_t)T * (P + 1) * sizeof(int64_t));
    c->sets  = (cdb_set_t*)ray_calloc_raw((size_t)P * sizeof(cdb_set_t));
    c->plist = (const uint32_t*)ray_alloc_raw((size_t)P * sizeof(uint32_t));
    s->dlist = (uint32_t*)ray_alloc_raw((size_t)P * sizeof(uint32_t));
    if (!c->recs || !c->stage || !c->spart || !c->toff || !c->sets || !c->plist || !s->dlist) {
        ray_cd_stream_close(s);
        return NULL;
    }
    return s;
}

void ray_cd_stream_close(ray_cd_stream_t* s) {
    if (!s) return;
    cdb_ctx_t* c = &s->c;
    if (c->sets) for (uint32_t p = 0; p < c->P; p++) cdb_free_set(&c->sets[p]);
    ray_free_raw(c->sets);
    ray_free_raw(c->recs);
    ray_free_raw(c->stage);
    ray_free_raw(c->spart);
    ray_free_raw(c->toff);
    ray_free_raw((void*)c->plist);
    ray_free_raw(c->cnt);
    cdb_col_close(&c->val);
#if CDS_FILE_SPILL
    if (s->fd >= 0) close(s->fd);
#endif
    ray_free_raw(s->spilled);
    ray_free_raw(s->dlist);
    ray_free_raw(s->ext);
    ray_free_raw(s->eoff);
    ray_free_raw(s->eidx);
    ray_free_raw(s->buf);
    ray_free_raw(s);
}

int64_t ray_cd_stream_bytes(const ray_cd_stream_t* s) {
    return s ? s->live : 0;
}

void ray_cd_stream_set_room(ray_cd_stream_t* s, int64_t bytes) {
    if (s) s->room = bytes > 0 ? bytes : 0;
}

/* ---- the spill file ---- */

#if CDS_FILE_SPILL
static int cds_file_open(void) {
    static _Atomic(uint64_t) ctr = 0;
    const char* d = getenv("RAY_HEAP_SWAP");
    if (!(d && *d)) d = getenv("TMPDIR");
    if (!(d && *d) || strlen(d) > 400) d = "/tmp";
    size_t dl = strlen(d);
    char path[512];
    snprintf(path, sizeof path, "%s%sraycd_%d_%llu.dat", d, d[dl - 1] == '/' ? "" : "/", (int)getpid(),
             (unsigned long long)atomic_fetch_add_explicit(&ctr, 1, memory_order_relaxed));
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd >= 0) unlink(path);
    return fd;
}

static bool cds_pwrite(int fd, const char* p, size_t n, int64_t off) {
    while (n) {
        ssize_t w = pwrite(fd, p, n, (off_t)off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w; off += w; n -= (size_t)w;
    }
    return true;
}

static bool cds_pread(int fd, char* p, size_t n, int64_t off) {
    while (n) {
        ssize_t r = pread(fd, p, n, (off_t)off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        p += r; off += r; n -= (size_t)r;
    }
    return true;
}
#endif

/* An extent of partition p: n values at vals, then their n tags. */
static void cds_put(ray_cd_stream_t* s, const char* vals, const uint32_t* tags, int64_t n, uint32_t p) {
#if CDS_FILE_SPILL
    size_t vb = (size_t)n * s->vs, tb = (size_t)n * sizeof(uint32_t);
    int64_t e = atomic_fetch_add_explicit(&s->next, 1, memory_order_relaxed);
    int64_t off = atomic_fetch_add_explicit(&s->tail, (int64_t)(vb + tb), memory_order_relaxed);
    if (!cds_pwrite(s->fd, vals, vb, off) || !cds_pwrite(s->fd, (const char*)tags, tb, off + (int64_t)vb))
        atomic_store_explicit(&s->ioerr, 1, memory_order_relaxed);
    else
        s->ext[e] = (cds_ext_t){ off, (uint32_t)n, p };
#else
    (void)vals; (void)tags; (void)n; (void)p;
    atomic_store_explicit(&s->ioerr, 1, memory_order_relaxed);
#endif
}

/* Read an extent's values and tags into a worker's buffer. */
static bool cds_get(ray_cd_stream_t* s, const cds_ext_t* e, char* buf) {
#if CDS_FILE_SPILL
    size_t vb = (size_t)e->n * s->vs;
    return cds_pread(s->fd, buf, vb, e->off) &&
           cds_pread(s->fd, buf + (size_t)CDS_PIECE * s->vs, (size_t)e->n * sizeof(uint32_t), e->off + (int64_t)vb);
#else
    (void)s; (void)e; (void)buf;
    return false;
#endif
}

/* Dump: a set's pairs to the file, an extent per CDS_PIECE of them.
 * Load: an extent read back into the set (sized for it). */
#define CDS_SLOT_FNS(SFX, VT)                                                  \
static void cds_dump_##SFX(ray_cd_stream_t* s, const cdb_set_t* st, uint32_t p, char* buf) { \
    VT* vals = (VT*)buf;                                                       \
    uint32_t* tags = (uint32_t*)(buf + (size_t)CDS_PIECE * sizeof(VT));        \
    const VT* xs = (const VT*)st->blk;                                         \
    const uint32_t* gs = (const uint32_t*)((const char*)st->blk + st->cap * sizeof(VT)); \
    int64_t k = 0;                                                             \
    for (uint64_t i = 0; i < st->cap; i++) {                                   \
        if (!gs[i]) continue;                                                  \
        vals[k] = xs[i];                                                       \
        tags[k] = gs[i];                                                       \
        if (++k == CDS_PIECE) { cds_put(s, (const char*)vals, tags, k, p); k = 0; } \
    }                                                                          \
    if (k) cds_put(s, (const char*)vals, tags, k, p);                          \
}                                                                              \
static void cds_load_##SFX(ray_cd_stream_t* s, cdb_set_t* st, int64_t n, char* buf) { \
    const VT* vals = (const VT*)buf;                                           \
    const uint32_t* tags = (const uint32_t*)(buf + (size_t)CDS_PIECE * sizeof(VT)); \
    cdb_rec_t* recs = (cdb_rec_t*)(buf + (size_t)CDS_PIECE * (sizeof(VT) + sizeof(uint32_t))); \
    for (int64_t j = 0; j < n; j++) {                                          \
        int64_t x = (int64_t)vals[j];                                          \
        recs[j].x = x;                                                         \
        recs[j].g = tags[j];                                                   \
        recs[j].h = (uint32_t)cdb_hash(x, tags[j]);                            \
    }                                                                          \
    (void)cdb_insert(s->c.var, st, recs, n);   /* sized for them all */         \
}

CDS_SLOT_FNS(i8, int64_t)
CDS_SLOT_FNS(u4, uint32_t)
#undef CDS_SLOT_FNS

static void cds_dump_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    ray_cd_stream_t* s = (ray_cd_stream_t*)vctx;
    char* buf = s->buf + (size_t)wid * cds_buf_stride(s);
    for (int64_t i = start; i < end; i++) {
        uint32_t p = s->dlist[i];
        const cdb_set_t* st = &s->c.sets[p];
        if (!atomic_load_explicit(&s->ioerr, memory_order_relaxed)) {
            if (s->narrow) cds_dump_u4(s, st, p, buf);
            else           cds_dump_i8(s, st, p, buf);
        }
        atomic_fetch_add_explicit(&s->c.done, 1, memory_order_relaxed);
    }
}

/* The pairs to size the block of a full set for (cdb_want_pairs); for one
 * a dump emptied in the middle of a chunk, the share of its records so far
 * that were new over the records it has left. */
static uint64_t cds_want_empty(const cdb_set_t* st) {
    if (st->seen == 0) return 0;
    double rate = (double)(st->added + 1) / (double)(st->seen + 1);
    return (uint64_t)(rate * (double)(st->inc - st->seen) * 1.25) + 16;
}
static uint64_t cds_want(const cdb_set_t* st) {
    return st->blk ? cdb_want_pairs(st, 0) : cds_want_empty(st);
}

/* Before phase B grows the full sets of plist[0, np): when the sets and
 * that growth would pass the room, write the largest sets (the full ones
 * first among equals) to the file and empty them, until what is left and
 * the growth fit in half the room.  A set with records of this chunk still
 * to take is full afterwards (it is given a block again).  NULL, or an
 * owned error (no spill file, a failed write, a cancel). */
static ray_t* cds_spill(ray_cd_stream_t* s, const uint32_t* plist, uint32_t np) {
    cdb_ctx_t* c = &s->c;
    const uint32_t P = c->P;
    int64_t need = 0;
    for (uint32_t i = 0; i < np; i++) {
        const cdb_set_t* st = &c->sets[plist[i]];
        if (st->full) need += (int64_t)cdb_block_for(st->bytes, cds_want(st), s->sb);
    }
    if (s->live + need <= s->room) return NULL;
    need += cds_buf_bytes(s);   /* the dump's buffers */
    int64_t target = s->room / 2, live = s->live, exts = 0;
    uint32_t nd = 0;
    for (int b = 63; b >= 0 && live + need > target; b--)
        for (int pass = 0; pass < 2 && live + need > target; pass++)
            for (uint32_t p = 0; p < P && live + need > target; p++) {
                const cdb_set_t* st = &c->sets[p];
                if (!st->blk || st->n == 0 || 63 - __builtin_clzll(st->bytes) != b || st->full != (pass == 0))
                    continue;
                live -= (int64_t)st->bytes;
                if (st->full) need -= (int64_t)cdb_block_for(st->bytes, cds_want(st), s->sb);
                if (st->inc > 0 && st->rt < c->T_c) need += (int64_t)cdb_block_for(0, cds_want_empty(st), s->sb);
                exts += (st->n + CDS_PIECE - 1) / CDS_PIECE;
                s->dlist[nd++] = p;
            }
    if (nd == 0) return NULL;
#if CDS_FILE_SPILL
    if (s->fd < 0 && (s->fd = cds_file_open()) < 0)
        return ray_error("io", "count distinct: no spill file");
#else
    return ray_error("io", "count distinct: no spill file");
#endif
    if (!s->spilled && !(s->spilled = (uint8_t*)ray_calloc_raw(P))) return ray_error("oom", NULL);
    int64_t have = atomic_load_explicit(&s->next, memory_order_relaxed);
    if (have + exts > s->ecap) {
        int64_t cap = s->ecap ? s->ecap : 1024;
        while (cap < have + exts) cap *= 2;
        cds_ext_t* ne = (cds_ext_t*)ray_alloc_raw((size_t)cap * sizeof(cds_ext_t));
        if (!ne) return ray_error("oom", NULL);
        if (have) memcpy(ne, s->ext, (size_t)have * sizeof(cds_ext_t));
        ray_free_raw(s->ext);
        s->ext = ne;
        s->ecap = cap;
    }
    if (!cds_buf_take(s)) return ray_error("oom", NULL);
    int64_t tail0 = atomic_load_explicit(&s->tail, memory_order_relaxed);
    bool par = ray_pool_par_dispatch_ok(s->pool, nd, 2);
    bool ok = cdb_run(s->pool, par, cds_dump_fn, c, nd);
    cds_buf_drop(s);
    atomic_fetch_add_explicit(&g_cds_spill_bytes, atomic_load_explicit(&s->tail, memory_order_relaxed) - tail0,
                              memory_order_relaxed);
    if (!ok) return ray_error("cancel", "interrupted");
    if (atomic_load_explicit(&s->ioerr, memory_order_relaxed)) return ray_error("io", "count distinct: spill write");
    for (uint32_t i = 0; i < nd; i++) {
        uint32_t p = s->dlist[i];
        cdb_set_t* st = &c->sets[p];
        ray_free_raw(st->blk);
        s->live -= (int64_t)st->bytes;
        st->blk = NULL;
        st->cap = 0;
        st->bytes = 0;
        st->n = 0;
        st->fresh = false;
        st->full = st->inc > 0 && st->rt < c->T_c;
        s->spilled[p] = 1;
    }
    ray_profile_tick("count distinct: spilled");
    return NULL;
}

ray_t* ray_cd_stream_push(ray_cd_stream_t* s, const int64_t* row_gid, int64_t n_groups, ray_t* val_col) {
    cdb_ctx_t* c = &s->c;
    int64_t nrows = val_col->len;
    if (nrows == 0) return NULL;
    ray_t* oerr = NULL;
    if (cdb_col_open(&c->val, val_col, NULL, true, &oerr) <= 0)
        return oerr ? oerr : ray_error("type", "count distinct: a value type the kernel does not read");
    ray_pool_t* pool = s->pool;
    bool par = ray_pool_par_dispatch_ok(pool, nrows, 2 * CDB_TASK_ROWS);
    uint32_t* plist = (uint32_t*)c->plist;
    const uint32_t P = c->P;
    c->row_gid = row_gid;
    c->n_groups = n_groups;
    c->nrows = nrows;
    c->lo = 0;
    c->hi = P;
    ray_t* err = NULL;
    for (int64_t r0 = 0; r0 < nrows; r0 += s->chunk_rows) {
        int64_t r1 = r0 + s->chunk_rows < nrows ? r0 + s->chunk_rows : nrows;
        c->chunk_r0 = r0;
        c->T_c = (uint32_t)((r1 - r0 + c->S - 1) / c->S);
        if (!cdb_run(pool, par, cdb_scatter_fn, c, c->T_c)) { err = ray_error("cancel", "interrupted"); break; }
        uint32_t np = 0;
        for (uint32_t p = 0; p < P; p++) {
            cdb_set_t* st = &c->sets[p];
            int64_t inc = 0;
            for (uint32_t t = 0; t < c->T_c; t++) {
                const int64_t* to = c->toff + (size_t)t * (P + 1);
                inc += to[p + 1] - to[p];
            }
            st->inc = inc; st->seen = st->added = 0; st->rt = 0; st->ri = 0;
            st->full = inc > 0 && !st->blk;
            if (inc > 0) plist[np++] = p;
        }
        /* phase B; a set that fills grows (twice its block at least, to
         * the pairs its records so far promise) and goes on, the room
         * made first by writing sets out */
        while (np > 0 && !err) {
            if ((err = cds_spill(s, plist, np)) != NULL) break;
            for (uint32_t i = 0; i < np; i++) {
                cdb_set_t* st = &c->sets[plist[i]];
                if (!st->full) continue;
                uint64_t nb = cdb_block_for(st->bytes, cds_want(st), s->sb);
                uint64_t nc = (nb - 32) / s->sb;
                void* blk = nc <= UINT32_MAX ? ray_alloc_raw((size_t)(nb - 32)) : NULL;
                if (!blk) { err = ray_error("oom", NULL); break; }
                st->old = st->blk; st->ocap = st->cap; st->obytes = st->bytes;
                st->blk = blk; st->cap = nc; st->bytes = nb;
                st->fresh = true;
                s->live += (int64_t)nb;
            }
            if (err) break;
            bool ok = cdb_run(pool, par, cdb_insert_fn, c, np);
            uint32_t k = 0;
            for (uint32_t i = 0; i < np; i++) {
                cdb_set_t* st = &c->sets[plist[i]];
                if (st->old) {
                    ray_free_raw(st->old);
                    s->live -= (int64_t)st->obytes;
                    st->old = NULL; st->ocap = 0; st->obytes = 0;
                }
                if (st->full) plist[k++] = plist[i];
            }
            np = k;
            if (!ok) err = ray_error("cancel", "interrupted");
        }
        if (err) break;
    }
    cdb_col_close(&c->val);
    c->row_gid = NULL;
    return err;
}

/* Finish: rebuild the written partitions, a batch within the room at a
 * time — each set's block sized for its pairs and those of its extents —
 * and count each into its worker's (or the shared) counts. */
static void cds_rebuild_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    ray_cd_stream_t* s = (ray_cd_stream_t*)vctx;
    cdb_ctx_t* c = &s->c;
    char* buf = s->buf + (size_t)wid * cds_buf_stride(s);
    int64_t* cnt = c->cnt_shared ? c->cnt : c->cnt + (size_t)wid * (size_t)c->n_groups;
    for (int64_t i = start; i < end; i++) {
        uint32_t p = s->dlist[i];
        cdb_set_t* st = &c->sets[p];
        if (st->fresh) { cdb_rehash(c->var, st); st->fresh = false; }
        bool ok = true;
        for (int64_t k = s->eoff[p]; ok && k < s->eoff[p + 1]; k++) {
            const cds_ext_t* e = &s->ext[s->eidx[k]];
            ok = !atomic_load_explicit(&s->ioerr, memory_order_relaxed) && cds_get(s, e, buf);
            if (!ok) break;
            if (s->narrow) cds_load_u4(s, st, e->n, buf);
            else           cds_load_i8(s, st, e->n, buf);
        }
        if (ok) cdb_count(c->var, st, cnt, c->cnt_shared);
        else atomic_store_explicit(&s->ioerr, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&c->done, 1, memory_order_relaxed);
    }
}

static ray_t* cds_rebuild_run(ray_cd_stream_t* s, bool par);
static ray_t* cds_rebuild(ray_cd_stream_t* s, bool par) {
    ray_t* err = cds_rebuild_run(s, par);
    cds_buf_drop(s);
    return err;
}
static ray_t* cds_rebuild_run(ray_cd_stream_t* s, bool par) {
    cdb_ctx_t* c = &s->c;
    const uint32_t P = c->P;
    /* the partitions never written are counted: their sets go */
    for (uint32_t p = 0; p < P; p++) {
        cdb_set_t* st = &c->sets[p];
        if (s->spilled[p]) atomic_fetch_add_explicit(&g_cds_parts_spilled, 1, memory_order_relaxed);
        if (s->spilled[p] || !st->blk) continue;
        if (st->n) atomic_fetch_add_explicit(&g_cds_parts_kept, 1, memory_order_relaxed);
        s->live -= (int64_t)st->bytes;
        cdb_free_set(st);
    }
    int64_t E = atomic_load_explicit(&s->next, memory_order_relaxed);
    s->eoff = (int64_t*)ray_calloc_raw((size_t)(P + 1) * sizeof(int64_t));
    s->eidx = (int64_t*)ray_alloc_raw((size_t)(E > 0 ? E : 1) * sizeof(int64_t));
    if (!s->eoff || !s->eidx) return ray_error("oom", NULL);
    for (int64_t e = 0; e < E; e++) s->eoff[s->ext[e].p + 1]++;
    for (uint32_t p = 0; p < P; p++) s->eoff[p + 1] += s->eoff[p];
    {
        int64_t* at = (int64_t*)ray_alloc_raw((size_t)P * sizeof(int64_t));
        if (!at) return ray_error("oom", NULL);
        memcpy(at, s->eoff, (size_t)P * sizeof(int64_t));
        for (int64_t e = 0; e < E; e++) s->eidx[at[s->ext[e].p]++] = e;
        ray_free_raw(at);
    }
    if (!cds_buf_take(s)) return ray_error("oom", NULL);
    for (uint32_t p = 0; p < P;) {
        uint32_t nb = 0;
        int64_t bytes = 0;
        for (; p < P; p++) {
            if (!s->spilled[p]) continue;
            cdb_set_t* st = &c->sets[p];
            uint64_t pairs = (uint64_t)st->n;
            for (int64_t k = s->eoff[p]; k < s->eoff[p + 1]; k++) pairs += s->ext[s->eidx[k]].n;
            uint64_t blk_bytes = cdb_block_for(0, pairs, s->sb);
            if (nb > 0 && s->live + bytes + (int64_t)blk_bytes > s->room) break;
            uint64_t nc = (blk_bytes - 32) / s->sb;
            void* blk = nc <= UINT32_MAX ? ray_alloc_raw((size_t)(blk_bytes - 32)) : NULL;
            if (!blk) return ray_error("oom", NULL);
            st->old = st->blk; st->ocap = st->cap; st->obytes = st->bytes;
            st->blk = blk; st->cap = nc; st->bytes = blk_bytes;
            st->fresh = true;
            bytes += (int64_t)blk_bytes;
            s->dlist[nb++] = p;
        }
        if (nb == 0) break;
        s->live += bytes;
        bool ok = cdb_run(s->pool, par, cds_rebuild_fn, c, nb);
        for (uint32_t i = 0; i < nb; i++) {
            cdb_set_t* st = &c->sets[s->dlist[i]];
            s->live -= (int64_t)(st->bytes + st->obytes);
            cdb_free_set(st);
        }
        if (!ok) {
            atomic_fetch_add_explicit(&g_cds_rebuild_cancels, 1, memory_order_relaxed);
            return ray_error("cancel", "interrupted");
        }
        if (atomic_load_explicit(&s->ioerr, memory_order_relaxed)) return ray_error("io", "count distinct: spill read");
    }
    return NULL;
}

ray_t* ray_cd_stream_finish(ray_cd_stream_t* s, int64_t n_groups) {
    cdb_ctx_t* c = &s->c;
    ray_t* out = ray_vec_new(RAY_I64, n_groups);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n_groups;
    int64_t* odata = (int64_t*)ray_data(out);
    memset(odata, 0, (size_t)n_groups * sizeof(int64_t));
    ray_pool_t* pool = s->pool;
    bool par = ray_pool_par_dispatch_ok(pool, (int64_t)c->P, 2);
    uint32_t W = par ? s->W : 1;
    bool shared = (int64_t)W * n_groups > CDB_LOCAL_CNT;
    size_t cells = shared ? (size_t)n_groups : (size_t)W * (size_t)n_groups;
    c->cnt = (int64_t*)ray_calloc_raw(cells * sizeof(int64_t));
    if (!c->cnt) { ray_release(out); return ray_error("oom", NULL); }
    c->cnt_shared = shared;
    c->n_groups = n_groups;
    c->lo = 0;
    c->spilled = s->spilled;
    if (!cdb_run(pool, par, cdb_count_fn, c, c->P)) {
        ray_release(out);
        return ray_error("cancel", "interrupted");
    }
    if (s->spilled) {
        ray_t* err = cds_rebuild(s, par);
        if (err) { ray_release(out); return err; }
    }
    if (shared) {
        memcpy(odata, c->cnt, (size_t)n_groups * sizeof(int64_t));
    } else {
        for (uint32_t w = 0; w < W; w++) {
            const int64_t* wc = c->cnt + (size_t)w * (size_t)n_groups;
            for (int64_t g = 0; g < n_groups; g++) odata[g] += wc[g];
        }
    }
    return out;
}
