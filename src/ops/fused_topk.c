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
 * Fused filter + top-K.  One pass over the source rows: predicate eval
 * per morsel into stack bits[], then for each passing row a bounded-heap
 * insert that keeps only the K best by the sort key.  No intermediate
 * filtered-table materialization (the FILTER → SORT_TAKE pipeline writes
 * a 2.5M-row temp table; this skips it).
 *
 * Targets the ORDER BY + LIMIT cluster: previously the engine
 * materialised a full filtered table and sorted it before applying
 * TAKE; the heap-bounded merge here keeps only K rows in flight.
 *
 * Single sort key for now.  SYM keys go through the comparator path
 * (dict-id → string → memcmp).  Numeric keys do direct value compare.
 *
 * Public surface: ray_fused_topk_supported() (gate probe) and
 * ray_fused_topk_select() (executor).  The planner in query.c calls
 * these before building the DAG; on a shape miss the caller falls back
 * to the unfused FILTER + apply_sort_take path.
 */

#include "ops/fused_topk.h"
#include "ops/fused_pred.h"
#include "ops/fused_group.h"   /* ray_fused_group_supported */
#include "ops/internal.h"
#include "ops/colbind.h"
#include "ops/colgather.h"   /* generation-2 output gathers */
#include "lang/internal.h"
#include "core/pool.h"
#include "ops/idxop.h"      /* chunk-zone extrema: skip chunks that cannot enter the top-K */

#include <string.h>
#include <stdatomic.h>

/* Use the same predicate-shape detector as fused_group.  Single comparison
 * or AND of comparisons against literals on flat int/temporal/SYM columns. */
int ray_fused_topk_supported(ray_t* where_expr, ray_t* tbl) {
    return ray_fused_group_supported(where_expr, tbl);
}

/* ───── Heap entry ─────────────────────────────────────────────────────
 * Two parallel arrays per worker: heap_idx[] (source row indices) and
 * heap_key[] (encoded uint64 sort key for numeric, dict-id for SYM).
 * For numeric the encoded key is order-preserving so a single uint64
 * compare gives the right order.  For SYM we fall back to comparator
 * (sym_str / memcmp).  Stored as max-heap for ASC top-K (the WORST is
 * at the root and gets evicted first), or min-heap for DESC.
 * ──────────────────────────────────────────────────────────────────── */

#define FPK_MAX_KEYS 16
_Static_assert(RAY_ENC_CHUNK == (1 << 16), "the directory zone is one chunk per 1 << 16 rows");
_Static_assert(RAY_MORSEL_ELEMS == RAY_ENC_VEC, "a top-k morsel touches at most two key vectors");

/* Test hook: how often a fused select compiled its predicate (ran) and how
 * often it declined to the unfused path. */
static _Atomic uint64_t g_fpk_ran, g_fpk_declined;
static void fpk_count(int declined) {
    atomic_fetch_add_explicit(declined ? &g_fpk_declined : &g_fpk_ran, 1, memory_order_relaxed);
}
void ray_fused_topk_counters(uint64_t* ran, uint64_t* declined) {
    *ran = atomic_load(&g_fpk_ran);
    *declined = atomic_load(&g_fpk_declined);
}
void ray_fused_topk_counters_reset(void) { atomic_store(&g_fpk_ran, 0); atomic_store(&g_fpk_declined, 0); }

/* Test hook: pruning events of the last ray_fused_topk_select (reset at
 * its entry): chunk-slot prunes (per task fragment, so a chunk split
 * across tasks counts once per task: dispatch geometry, not distinct
 * chunks) and pruned morsels. */
static _Atomic uint64_t g_fpk_pruned_chunks, g_fpk_pruned_vecs, g_fpk_seeded;
void ray_fused_topk_test_pruned(uint64_t* chunks, uint64_t* vectors) {
    *chunks  = atomic_load(&g_fpk_pruned_chunks);
    *vectors = atomic_load(&g_fpk_pruned_vecs);
}
uint64_t ray_fused_topk_test_seeded(void) { return atomic_load(&g_fpk_seeded); }
/* Test hook: rows of the last ray_fused_topk_select whose predicate was
 * evaluated, those of them its key let a like read (fpk_key_want), and a
 * sum of a hash of each evaluated morsel and how many rows it read. */
static _Atomic uint64_t g_fpk_eval_rows, g_fpk_like_rows, g_fpk_rows_hash;
void ray_fused_topk_test_rows(uint64_t* evaluated, uint64_t* like_read, uint64_t* hash) {
    *evaluated = atomic_load(&g_fpk_eval_rows);
    *like_read = atomic_load(&g_fpk_like_rows);
    *hash = atomic_load(&g_fpk_rows_hash);
}

/* Test hook: the bound the last ray_fused_topk_select ended with; false
 * when it set none. */
static _Atomic int64_t g_fpk_bound;
static _Atomic bool g_fpk_bound_set;
bool ray_fused_topk_test_bound(int64_t* bound) {
    *bound = atomic_load(&g_fpk_bound);
    return atomic_load(&g_fpk_bound_set);
}

/* A morsel's rows [row, row + n) and how many of them a like read, mixed
 * (splitmix64) for the hook's sum. */
static uint64_t fpk_morsel_hash(int64_t row, int64_t n, int64_t read) {
    uint64_t x = (uint64_t)row * 0x9E3779B97F4A7C15ull ^ (uint64_t)n ^ ((uint64_t)read << 32);
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27; x *= 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

/* Per-range statistics class of a generation-2 first key. */
enum { FPK_STATS = 0, FPK_ALL_NULL = 1, FPK_NO_STATS = 2 };

/* The first-key types whose ranges are pruned: their statistics are
 * signed logical_T values, ordered as fpk_key_i64 reads the key. */
static inline bool fpk_prunable_type(int8_t t) {
    return t == RAY_I16 || t == RAY_I32 || t == RAY_I64 || t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP;
}

typedef struct {
    int8_t      type;
    uint8_t     attrs;
    uint8_t     esz;
    uint8_t     desc;        /* 0 = asc, 1 = desc */
    /* When the column carries nulls, fpk_cmp consults them before
     * reading the raw payload and places them at the end this flag
     * names.  It is filled from sort_nulls_first, the one place that
     * says where a null goes, so this path and the ordinary sort agree:
     * they must, since a parted top-k runs this path per partition and
     * is checked against the flat sort.  has_nulls is the compile-time
     * flag that gates the per-row probe. */
    uint8_t     has_nulls;
    uint8_t     nulls_first;
    /* SYM keys only: 1 when the column's domain is the runtime
     * singleton — cell ids then index the borrowed global snapshot
     * (ctx.sym_strings).  0 routes the compare through the column's
     * own domain (ray_sym_domain_str). */
    uint8_t     dom_runtime;
    /* SYM keys on a FILE domain: the mapped prefix pinned for the
     * dispatch — compares read raw bytes, no atom per symbol. */
    uint8_t     raw_ok;
    ray_sym_domain_raw_t raw;
    int64_t     sym;
    const void* base;
    ray_t*      col;         /* for ray_vec_is_null when has_nulls */
} fpk_keyspec_t;
static void fpk_unpin_keys(fpk_keyspec_t* keys, uint32_t n) {
    for (uint32_t i = 0; i < n; i++)
        if (keys[i].raw_ok) { ray_sym_domain_raw_unpin(keys[i].raw.dom); keys[i].raw_ok = 0; }
}

/* The output rows' pages of every generation-2 output column, asked for
 * before the first gather: on a cold table the gathers, one column after
 * another, then wait about once in all instead of once per column.  The
 * columns are bound here (the gathers find the binds); a failed bind is
 * returned, as the gather loop would. */
static ray_t* fpk_want_out_rows(ray_graph_t* g, ray_t* tbl, const int64_t* out_col_syms, uint32_t n_out,
                                const int64_t* rows, int64_t n) {
    for (uint32_t c = 0; c < n_out; c++) {
        ray_t* err = NULL;
        ray_col_src_t* s = ray_graph_bind_col(g, tbl, out_col_syms[c], &err);
        if (err) return err;
        if (s && ray_col_src_encoded(s)) ray_col_src_want_points(s, rows, n);
    }
    return NULL;
}

/* A single-file generation-2 first key: the zone arrays of fpk_par_ctx_t
 * come from its directory, zstat[c] is chunk c's FPK_* class, and the
 * vectors of a surviving chunk are pruned from their descriptors (src, e). */
typedef struct fpk_dir_s {
    const uint8_t*       zstat;
    ray_enccol_t*        e;
    const ray_col_src_t* src;
    /* a SYM first key: the zones are its strings' four-byte prefixes
     * (RAY_ENC_SYM_PFX), and the bound is the prefix of the worst key */
    bool                 sym;
    /* the predicate passes no row whose first key is null (a != of the
     * null symbol on it): a range's nulls never surface */
    bool                 excl_nulls;
} fpk_dir_t;

typedef struct {
    fp_pred_t      pred;
    fpk_keyspec_t  keys[FPK_MAX_KEYS];
    /* n_keys mirrors n_sort_keys (now uint32_t at the API boundary), but
     * its VALUE stays permanently <= FPK_MAX_KEYS==16 — a routing/arity
     * admission gate below (n_sort_keys > FPK_MAX_KEYS -> NULL), not a
     * cut-3 cap slated to lift.  Widened anyway so no narrower carrier
     * stores a value that arrived through the wide parameter. */
    uint32_t       n_keys;
    int64_t        k;
    /* Per-worker bounded heap of row indices.  Comparator is invoked
     * via fpk_cmp; multi-key comparisons short-circuit on the first
     * key that breaks the tie.  No payload — keys are re-read from the
     * source columns at compare time. */
    int64_t*       heap_idx;       /* [nw * k] */
    int32_t*       heap_n;         /* [nw] */
    ray_t*         tbl;
    /* Lock-free snapshot of the GLOBAL SYM dict — populated once per
     * query for any runtime-domain RAY_SYM sort key.  ray_sym_str()
     * takes a global lock per call, which on the SYM heap-compare hot
     * path turns 28-way parallel into 12× *slower* due to lock
     * contention.  Borrowing the strings array once lets workers index
     * into it without the lock.  Non-runtime-domain keys bypass the
     * snapshot and resolve per compare via ray_sym_domain_str (locked;
     * a per-domain snapshot is a flip-time optimization if needed). */
    ray_t**        sym_strings;
    uint32_t       sym_count;
    _Atomic(uint32_t) oom;
    /* Chunk pruning on the first sort key (integer / temporal column with a
     * chunk-zone index): zmin/zmax per 1<<zlog2 rows, znull chunk null
     * bits.  `bound` is the best worst-key any full worker heap holds —
     * the final K-th key is at least as good — so a chunk whose extremum
     * cannot beat it is skipped without evaluating the predicate. */
    const int64_t* zmin;
    const int64_t* zmax;
    const uint8_t* znull;
    uint32_t       zn;
    uint8_t        zlog2;
    uint8_t        zdesc;
    uint8_t        znulls_better;   /* nulls sort ahead of values */
    /* Best-chunk-first visiting order: zorder[v] is the chunk to scan in
     * virtual slot v (chunks sorted by the extremum that matters for the
     * direction, null chunks first when nulls sort ahead).  Workers are
     * dispatched over the virtual row space zn << zlog2 and map each slot
     * back to its chunk, so the K-th key tightens on the most promising
     * chunks first and the rest are pruned — whatever the physical order
     * of the data.  NULL when there is no zone index. */
    const uint32_t* zorder;
    int64_t        nrows;
    /* range-read failures of the predicate scan, keyed by the morsel's
     * first row: the lowest wins.  Held by pointer (the envelope lives on
     * the coordinator's stack): embedding it here put a few hundred bytes
     * between the hot read-only fields and moved the top-k loop's layout. */
    ray_scan_fail_t* fail;
    /* A generation-2 first key's directory pruning (fpk_dir_t), NULL on the
     * chunk-zone path.  By pointer, in the padding before `bound`: the
     * fields the plain instance reads keep their offsets (and its code). */
    const struct fpk_dir_s* zdir;
    /* written by every worker with a full heap: own cache line, away from
     * the read-only zone pointers above */
    _Alignas(64) _Atomic(int64_t) bound;
    _Atomic(uint8_t) bound_set;
    /* Range-read keys (fpk_rk_t), NULL when every key is read in place:
     * last, so the fields above keep their offsets. */
    const struct fpk_rk_s* rk;
    /* The predicate has a like and the first key is an integer or temporal
     * pruned by value: once a bound is set, a morsel's like reads only the
     * rows whose key can beat it (fpk_key_want).  Last, as rk. */
    bool           want_key;
    /* Rounds (fpk_round_bound): this dispatch covers the virtual rows
     * [vbase, vbase + its total), and no worker publishes a bound. */
    bool           rounds;
    int64_t        vbase;
} fpk_par_ctx_t;

/* ---- Range-read sort keys ----
 *
 * A sort key that is a generation-2 column without a published
 * materialization is not decoded whole for the top-k: each task reads the
 * key vectors of the morsels whose rows pass the predicate through a
 * cursor, and the heaps carry the key values of the rows they hold, so a
 * compare never reads a row outside the vector being scanned.  Entry e
 * (worker w's slot s is e = w * k + s) holds row rows[e] and key j's value
 * kv[e * n_keys + j] (integers and SYM ids widened to int64, floats as the
 * bits of their double) with its null flag kn[e * n_keys + j].  The order
 * is fpk_cmp's: nulls where sort_nulls_first puts them, then the values,
 * then the row.  A candidate's later keys are read only when its earlier
 * ones tie the heap's worst. */
typedef struct fpk_rk_s {
    int64_t*  rows;
    int64_t*  kv;
    uint8_t*  kn;
    ray_col_src_t* srcs[FPK_MAX_KEYS];               /* borrowed binds */
    struct ray_sym_domain_s* dom[FPK_MAX_KEYS];      /* SYM keys */
} fpk_rk_t;

/* One task's key cursors and the candidate row it compares. */
typedef struct {
    ray_col_cursor_t cur[FPK_MAX_KEYS];
    int64_t  cv[FPK_MAX_KEYS];
    uint8_t  cn[FPK_MAX_KEYS];
    uint32_t have;                /* bit j: key j of crow is in cv / cn */
    int64_t  crow;
} fpk_rk_task_t;

static inline int64_t fpk_key_i64(const fpk_keyspec_t* ks, int64_t row) {
    switch (ks->esz) {
    case 1: return (int64_t)((const uint8_t*)ks->base)[row];
    case 2: return (int64_t)((const int16_t*)ks->base)[row];
    case 4: return (int64_t)((const int32_t*)ks->base)[row];
    default: return ((const int64_t*)ks->base)[row];
    }
}

/* A full heap's worst row publishes its first key as a pruning bound. */
/* The four-byte prefix of a SYM key's code (RAY_ENC_SYM_PFX), as the
 * bound compares it with a range's prefix bounds; -1 for a code past the
 * pinned vocabulary (no bound is published from it). */
static int64_t fpk_sym_pfx(const fpk_keyspec_t* ks, uint32_t code) {
    if ((int64_t)code >= ks->raw.count) return -1;
    size_t n = 0;
    const char* p = ray_sym_domain_raw_str(&ks->raw, (int64_t)code, &n);
    if (!p) return -1;                   /* a decode that failed: no bound */
    uint32_t x = 0;
    for (size_t i = 0; i < 4; i++) x = (x << 8) | (i < n ? (uint8_t)p[i] : 0u);
    return (int64_t)x;
}

/* v, a first key's bound value, as the bound when it beats the current one. */
static void fpk_offer_bound(fpk_par_ctx_t* c, int64_t v) {
    int64_t cur = atomic_load_explicit(&c->bound, memory_order_relaxed);
    bool set = atomic_load_explicit(&c->bound_set, memory_order_relaxed);
    for (;;) {
        bool better = !set || (c->zdesc ? v > cur : v < cur);
        if (!better) return;
        if (atomic_compare_exchange_weak_explicit(&c->bound, &cur, v,
                memory_order_relaxed, memory_order_relaxed)) {
            atomic_store_explicit(&c->bound_set, 1, memory_order_release);
            return;
        }
        set = true;
    }
}

/* Row `row`'s first key as a bound value: false for a null key or a SYM
 * code with no prefix. */
static bool fpk_row_bound_value(const fpk_par_ctx_t* c, int64_t row, int64_t* out) {
    const fpk_keyspec_t* ks = &c->keys[0];
    if (ks->has_nulls && ray_vec_is_null(ks->col, row)) return false;
    int64_t v = c->zdir && c->zdir->sym
        ? fpk_sym_pfx(ks, (uint32_t)read_by_esz(ks->base, row, ks->esz))
        : fpk_key_i64(ks, row);
    if (v < 0 && c->zdir && c->zdir->sym) return false;
    *out = v;
    return true;
}

static void fpk_publish_bound(fpk_par_ctx_t* c, int64_t worst_row) {
    if (!c->zmin) return;
    int64_t v;
    if (fpk_row_bound_value(c, worst_row, &v)) fpk_offer_bound(c, v);
}

/* Bound value a is worse than b (it sorts after b). */
static inline bool fpk_bv_worse(const fpk_par_ctx_t* c, int64_t a, int64_t b) {
    return c->zdesc ? a < b : a > b;
}

/* v into h, the k best bound values seen (*n of them, k at most), a heap
 * with the worst at the root. */
static void fpk_kbest_add(const fpk_par_ctx_t* c, int64_t* h, int32_t* n, int32_t k, int64_t v) {
    int32_t i;
    if (*n < k) {                                    /* sift up */
        i = (*n)++;
        while (i > 0) {
            int32_t pa = (i - 1) / 2;
            if (!fpk_bv_worse(c, v, h[pa])) break;
            h[i] = h[pa];
            i = pa;
        }
        h[i] = v;
        return;
    }
    if (!fpk_bv_worse(c, h[0], v)) return;          /* no better than the worst */
    i = 0;                                           /* sift down */
    for (;;) {
        int32_t l = 2 * i + 1, r = l + 1, w = i;
        int64_t wv = v;
        if (l < k && fpk_bv_worse(c, h[l], wv)) { w = l; wv = h[l]; }
        if (r < k && fpk_bv_worse(c, h[r], wv)) w = r;
        if (w == i) break;
        h[i] = h[w];
        i = w;
    }
    h[i] = v;
}

/* Chunk `g` cannot hold a row that beats the bound. */
static inline bool fpk_chunk_pruned(const fpk_par_ctx_t* c, int64_t g) {
    if (!atomic_load_explicit(&c->bound_set, memory_order_acquire)) return false;
    if (g < 0 || g >= (int64_t)c->zn) return false;
    if (c->znulls_better && c->znull && (c->znull[g >> 3] & (1u << (g & 7)))) return false;
    int64_t b = atomic_load_explicit(&c->bound, memory_order_relaxed);
    return c->zdesc ? c->zmax[g] < b : c->zmin[g] > b;
}

/* The statistics rule of a generation-2 range (a chunk or a vector) of
 * class `cls`: it cannot hold a row that beats the bound.  Nulls sort first
 * ascending and last descending (sort_nulls_first), and the bound is always
 * a non-null key, so: with statistics, ascending prunes only a range
 * without nulls and descending judges a range by its non-null extrema;
 * an all-null range is pruned only descending; a range without statistics
 * never.  Strict: a range whose extremum ties the bound may hold a row that
 * wins on a later key or on the row order. */
static inline bool fpk_stat_prunes(const fpk_par_ctx_t* c, uint8_t cls, bool has_nulls,
                                   int64_t mn, int64_t mx) {
    if (!atomic_load_explicit(&c->bound_set, memory_order_acquire)) return false;
    if (cls == FPK_NO_STATS) return false;
    if (cls == FPK_ALL_NULL) return c->zdesc;
    if (!c->zdesc && has_nulls) return false;
    int64_t b = atomic_load_explicit(&c->bound, memory_order_relaxed);
    return c->zdesc ? mx < b : mn > b;
}

/* fpk_chunk_pruned for the directory arrays (zdir set). */
static inline bool fpk_dir_chunk_pruned(const fpk_par_ctx_t* c, int64_t g) {
    if (g < 0 || g >= (int64_t)c->zn) return false;
    bool has_nulls = (c->znull[g >> 3] >> (g & 7)) & 1;
    return fpk_stat_prunes(c, c->zdir->zstat[g], has_nulls, c->zmin[g], c->zmax[g]);
}

/* Vector v of the first key cannot hold a row that beats the bound (its
 * descriptor; ray_col_src_vec_stat declines an all-null vector and one
 * without statistics alike, and the descriptor's null count tells them
 * apart). */
static bool fpk_one_vec_pruned(const fpk_par_ctx_t* c, int64_t v) {
    int64_t vrows = c->nrows - v * RAY_ENC_VEC;
    if (vrows > RAY_ENC_VEC) vrows = RAY_ENC_VEC;
    if (c->zdir->sym) {
        const ray_enc_desc_t* d = ray_enccol_descs(c->zdir->e, v / RAY_ENC_VECS_PER_CHUNK);
        if (!d) return false;                       /* the vector read reports it */
        d += v % RAY_ENC_VECS_PER_CHUNK;
        if (d->n_nulls == vrows && c->zdir->excl_nulls) return true;     /* no row passes */
        if (!(d->flags & RAY_ENC_SYM_PFX))
            return fpk_stat_prunes(c, d->n_nulls == vrows ? FPK_ALL_NULL : FPK_NO_STATS, true, 0, 0);
        return fpk_stat_prunes(c, FPK_STATS, d->n_nulls > 0 && !c->zdir->excl_nulls,
                               (int64_t)d->rsv1, (int64_t)d->rsv2);
    }
    int64_t mn = 0, mx = 0;
    uint32_t nn = 0;
    uint8_t cls = FPK_STATS;
    if (!ray_col_src_vec_stat(c->zdir->src, v, &mn, &mx, &nn)) {
        const ray_enc_desc_t* d = ray_enccol_descs(c->zdir->e, v / RAY_ENC_VECS_PER_CHUNK);
        if (!d) return false;                       /* the vector read reports it */
        cls = d[v % RAY_ENC_VECS_PER_CHUNK].n_nulls == vrows ? FPK_ALL_NULL : FPK_NO_STATS;
    }
    return fpk_stat_prunes(c, cls, nn > 0, mn, mx);
}

/* No row of the morsel [row, mend) can beat the bound: every vector it
 * touches says so.  Task starts stay on the dispatch grain (a multiple of
 * the vector, pool_geometry), so a morsel touches one vector today; the
 * loop guards a grain off the vector grid.  Statistics bound every row of
 * their vector, so a partial morsel is pruned as exactly as a whole one. */
static bool fpk_vec_pruned(const fpk_par_ctx_t* c, int64_t row, int64_t mend) {
    if (!atomic_load_explicit(&c->bound_set, memory_order_relaxed)) return false;
    int64_t v0 = row / RAY_ENC_VEC, v1 = (mend - 1) / RAY_ENC_VEC;
    for (int64_t v = v0; v <= v1; v++)
        if (!fpk_one_vec_pruned(c, v)) return false;
    return true;
}

/* Chunk `a` is more promising than chunk `b` for the first key's
 * direction: null chunks lead when nulls sort ahead, then the smaller
 * minimum (asc) or the larger maximum (desc); ties keep chunk order. */
static inline bool fpk_chunk_better(const fpk_par_ctx_t* c, uint32_t a, uint32_t b) {
    if (c->znulls_better && c->znull) {
        bool na = (c->znull[a >> 3] >> (a & 7)) & 1;
        bool nb = (c->znull[b >> 3] >> (b & 7)) & 1;
        if (na != nb) return na;
    }
    int64_t ka = c->zdesc ? c->zmax[a] : c->zmin[a];
    int64_t kb = c->zdesc ? c->zmax[b] : c->zmin[b];
    if (ka != kb) return c->zdesc ? ka > kb : ka < kb;
    return a < b;
}

/* Heap-sort the chunk ids in `ord` (initially 0..n-1) best first. */
static void fpk_order_chunks(const fpk_par_ctx_t* c, uint32_t* ord, uint32_t n) {
    /* max-heap on "worse": the root is the least promising chunk, so
     * popping it to the tail leaves the best chunk at ord[0]. */
    for (uint32_t i = n; i-- > 0;) {
        /* sift ord[i] down */
        uint32_t k = i;
        for (;;) {
            uint32_t l = 2 * k + 1, r = l + 1, w = k;
            if (l < n && fpk_chunk_better(c, ord[w], ord[l])) w = l;
            if (r < n && fpk_chunk_better(c, ord[w], ord[r])) w = r;
            if (w == k) break;
            uint32_t t = ord[k]; ord[k] = ord[w]; ord[w] = t;
            k = w;
        }
        if (i == 0) break;
    }
    for (uint32_t end = n; end > 1;) {
        end--;
        uint32_t t = ord[0]; ord[0] = ord[end]; ord[end] = t;
        uint32_t k = 0;
        for (;;) {
            uint32_t l = 2 * k + 1, r = l + 1, w = k;
            if (l < end && fpk_chunk_better(c, ord[w], ord[l])) w = l;
            if (r < end && fpk_chunk_better(c, ord[w], ord[r])) w = r;
            if (w == k) break;
            uint32_t u = ord[k]; ord[k] = ord[w]; ord[w] = u;
            k = w;
        }
    }
}

/* Compare two source rows by the multi-key sort spec.  Returns
 * "a is worse than b" sense: positive means evict-a-first in the
 * max-heap of K-best entries.  Short-circuits on first non-equal key.
 *
 * Numeric/temporal narrow widths use sign-aware reads so a stored -1
 * compares as -1 and not 65535 — same fix as the fused-group agg
 * read.  Signed/unsigned matches the column class: BOOL/U8/SYM-id
 * are unsigned; I16/I32/I64 and the temporals (DATE/TIME/TIMESTAMP)
 * are signed.
 *
 * Final tie-break is by source row index ascending — produces a
 * deterministic, source-order-preserving result that matches a
 * stable sort of the surviving rows.  Without the tie-break, two
 * runs of the same query against the same data could return
 * different rows for ties because morsel scheduling between
 * workers is non-deterministic. */
static inline int fpk_cmp(const fpk_par_ctx_t* c, int64_t row_a, int64_t row_b) {
    if (RAY_UNLIKELY(row_a == row_b)) return 0;
    for (uint32_t k = 0; k < c->n_keys; k++) {
        const fpk_keyspec_t* ks = &c->keys[k];
        int cmp = 0;
        /* Null-aware leg.  In the max-heap-of-K-best comparator, "worse"
         * → evicted first, so a null asked for first is better than any
         * non-null and a null asked for last is worse.  Both legs
         * short-circuit before the raw payload read. */
        if (ks->has_nulls) {
            bool a_null = ray_vec_is_null(ks->col, row_a);
            bool b_null = ray_vec_is_null(ks->col, row_b);
            if (a_null && b_null) continue;       /* tie on this key */
            if (a_null) return ks->nulls_first ? -1 : 1;
            if (b_null) return ks->nulls_first ?  1 : -1;
        }
        if (ks->type == RAY_SYM) {
            /* cell-data: ids resolve over the COLUMN's domain.  Runtime-
             * domain columns use the lock-free global snapshot; other
             * domains resolve through ray_sym_domain_str. */
            uint32_t ia = (uint32_t)read_by_esz(ks->base, row_a, ks->esz);
            uint32_t ib = (uint32_t)read_by_esz(ks->base, row_b, ks->esz);
            if (ia == ib) continue;
            if (ks->raw_ok && (int64_t)ia < ks->raw.count && (int64_t)ib < ks->raw.count) {
                /* ray_str_cmp order: bytes of the common prefix, then length. */
                size_t la, lb;
                const char* pa = ray_sym_domain_raw_str(&ks->raw, (int64_t)ia, &la);
                const char* pb = ray_sym_domain_raw_str(&ks->raw, (int64_t)ib, &lb);
                size_t ml = la < lb ? la : lb;
                cmp = ml ? memcmp(pa, pb, ml) : 0;
                if (cmp == 0) cmp = la < lb ? -1 : (la > lb ? 1 : 0);
            } else {
                ray_t* sa;
                ray_t* sb;
                if (ks->dom_runtime) {
                    if (ia >= c->sym_count || ib >= c->sym_count) continue;
                    sa = c->sym_strings[ia];
                    sb = c->sym_strings[ib];
                } else {
                    struct ray_sym_domain_s* dom = ray_sym_vec_domain(ks->col);
                    sa = ray_sym_domain_str(dom, (int64_t)ia);
                    sb = ray_sym_domain_str(dom, (int64_t)ib);
                }
                if (!sa || !sb) continue;
                cmp = ray_str_cmp(sa, sb);
            }
        } else if (ks->type == RAY_STR) {
            /* Variable-length STR key: compare the actual strings (dict
             * codes, if any, are first-occurrence order — not sorted).
             * No null in the STR model; empty "" is a normal value. */
            size_t la = 0, lb = 0;
            const char* sa = ray_str_vec_get(ks->col, row_a, &la);
            const char* sb = ray_str_vec_get(ks->col, row_b, &lb);
            if (!sa) sa = "";
            if (!sb) sb = "";
            size_t ml = la < lb ? la : lb;
            cmp = ml ? memcmp(sa, sb, ml) : 0;
            if (cmp == 0) {
                if (la < lb) cmp = -1;
                else if (la > lb) cmp = 1;
            }
            if (cmp == 0) continue;
        } else if (ks->type == RAY_GUID) {
            cmp = memcmp((const char*)ks->base + (size_t)row_a * 16,
                         (const char*)ks->base + (size_t)row_b * 16, 16);
        } else if (ks->type == RAY_F32 || ks->type == RAY_F64) {
            double va = ks->type == RAY_F32 ? ((const float*)ks->base)[row_a] : ((const double*)ks->base)[row_a];
            double vb = ks->type == RAY_F32 ? ((const float*)ks->base)[row_b] : ((const double*)ks->base)[row_b];
            cmp = (va > vb) - (va < vb);
        } else if (ks->esz == 8) {
            int64_t va = ((const int64_t*)ks->base)[row_a];
            int64_t vb = ((const int64_t*)ks->base)[row_b];
            if (va < vb) cmp = -1; else if (va > vb) cmp = 1;
        } else if (ks->esz == 4) {
            int32_t va = ((const int32_t*)ks->base)[row_a];
            int32_t vb = ((const int32_t*)ks->base)[row_b];
            if (va < vb) cmp = -1; else if (va > vb) cmp = 1;
        } else if (ks->esz == 2) {
            int16_t va = ((const int16_t*)ks->base)[row_a];
            int16_t vb = ((const int16_t*)ks->base)[row_b];
            if (va < vb) cmp = -1; else if (va > vb) cmp = 1;
        } else { /* esz == 1 */
            uint8_t va = ((const uint8_t*)ks->base)[row_a];
            uint8_t vb = ((const uint8_t*)ks->base)[row_b];
            if (va < vb) cmp = -1; else if (va > vb) cmp = 1;
        }
        if (cmp != 0) return ks->desc ? -cmp : cmp;
    }
    /* All sort keys tie: break by source row index.  A stable sort
     * preserves source order on ties — the prefix of K rows that
     * survives is the K rows with the smallest original indices.
     * In the max-heap of K best entries, the root holds the worst
     * survivor (the one most likely to be evicted), so a row with
     * a higher source index ranks worse than a row with a lower
     * one.  Direction-independent: for both ASC and DESC top-K we
     * want stable source-order semantics on ties.
     *
     * Future: caller-specified NULLS FIRST / NULLS LAST.  The
     * has_nulls leg above already reads a per-key flag, but the flag
     * is filled from the direction alone; an explicit clause in the
     * query DSL would thread the caller's choice into it instead.
     * Tracked separately. */
    if (row_a > row_b) return  1;   /* a is worse — evict first */
    if (row_a < row_b) return -1;
    return 0;
}

/* Sift root down (root = current "worst" entry that gets evicted next). */
static inline void fpk_sift_down(const fpk_par_ctx_t* c, int64_t* heap,
                                 int32_t n, int32_t i) {
    for (;;) {
        int32_t worst = i;
        int32_t l = 2 * i + 1, r = 2 * i + 2;
        if (l < n && fpk_cmp(c, heap[l], heap[worst]) > 0) worst = l;
        if (r < n && fpk_cmp(c, heap[r], heap[worst]) > 0) worst = r;
        if (worst == i) return;
        int64_t ti = heap[i]; heap[i] = heap[worst]; heap[worst] = ti;
        i = worst;
    }
}

static inline void fpk_heapify(const fpk_par_ctx_t* c, int64_t* heap, int32_t n) {
    for (int32_t i = n / 2 - 1; i >= 0; i--)
        fpk_sift_down(c, heap, n, i);
}

/* fpk_cmp's SYM arm over two ids of a range-read key: 0 when they tie
 * (or a string cannot be resolved, as fpk_cmp continues past it). */
static int fpk_rk_sym_cmp(const fpk_par_ctx_t* c, uint32_t j, uint32_t ia, uint32_t ib) {
    if (ia == ib) return 0;
    const fpk_keyspec_t* ks = &c->keys[j];
    if (ks->raw_ok && (int64_t)ia < ks->raw.count && (int64_t)ib < ks->raw.count) {
        /* off the mapped vocabulary, as fpk_cmp: no atom is made per compare */
        size_t la, lb;
        const char* pa = ray_sym_domain_raw_str(&ks->raw, (int64_t)ia, &la);
        const char* pb = ray_sym_domain_raw_str(&ks->raw, (int64_t)ib, &lb);
        size_t ml = la < lb ? la : lb;
        int cmp = ml ? memcmp(pa, pb, ml) : 0;
        return cmp ? cmp : (la < lb ? -1 : (la > lb ? 1 : 0));
    }
    ray_t* sa;
    ray_t* sb;
    if (ks->dom_runtime) {
        if (ia >= c->sym_count || ib >= c->sym_count) return 0;
        sa = c->sym_strings[ia];
        sb = c->sym_strings[ib];
    } else {
        sa = ray_sym_domain_str(c->rk->dom[j], (int64_t)ia);
        sb = ray_sym_domain_str(c->rk->dom[j], (int64_t)ib);
    }
    if (!sa || !sb) return 0;
    return ray_str_cmp(sa, sb);
}

/* Key j of two entries' values: fpk_cmp's sense ("a is worse" > 0). */
static inline int fpk_rk_key_cmp(const fpk_par_ctx_t* c, uint32_t j, int64_t va, uint8_t na,
                                 int64_t vb, uint8_t nb) {
    const fpk_keyspec_t* ks = &c->keys[j];
    if (ks->has_nulls) {
        if (na && nb) return 0;
        if (na) return ks->nulls_first ? -1 : 1;
        if (nb) return ks->nulls_first ?  1 : -1;
    }
    int cmp;
    if (ks->type == RAY_SYM) {
        cmp = fpk_rk_sym_cmp(c, j, (uint32_t)va, (uint32_t)vb);
    } else if (ks->type == RAY_F32 || ks->type == RAY_F64) {
        double da, db;
        memcpy(&da, &va, 8); memcpy(&db, &vb, 8);
        cmp = (da > db) - (da < db);
    } else {
        cmp = (va > vb) - (va < vb);
    }
    return ks->desc ? -cmp : cmp;
}

/* Entries ea and eb in fpk_cmp's order. */
static int fpk_rk_ent_cmp(const fpk_par_ctx_t* c, int64_t ea, int64_t eb) {
    if (ea == eb) return 0;
    const fpk_rk_t* rk = c->rk;
    const uint32_t nk = c->n_keys;
    for (uint32_t j = 0; j < nk; j++) {
        int cmp = fpk_rk_key_cmp(c, j, rk->kv[ea * nk + j], rk->kn[ea * nk + j],
                                 rk->kv[eb * nk + j], rk->kn[eb * nk + j]);
        if (cmp) return cmp;
    }
    int64_t ra = rk->rows[ea], rb = rk->rows[eb];
    return (ra > rb) - (ra < rb);
}

/* Key j of the task's candidate row, read through its cursor (the vector
 * the row lies in; a later key of the same morsel reuses its decode). */
static ray_t* fpk_rk_load(const fpk_par_ctx_t* c, fpk_rk_task_t* t, uint32_t j) {
    if ((t->have >> j) & 1u) return NULL;
    const ray_col_range_t* v = NULL;
    ray_t* err = ray_col_cursor_at(&t->cur[j], t->crow, &v);
    if (err) return err;
    const int64_t i = t->crow - v->start;
    const fpk_keyspec_t* ks = &c->keys[j];
    int64_t x;
    switch (ks->type) {
    case RAY_SYM:  x = ray_read_sym(v->data, i, RAY_SYM, v->attrs); break;
    case RAY_BOOL: case RAY_U8: x = ((const uint8_t*)v->data)[i]; break;
    case RAY_I16:  x = ((const int16_t*)v->data)[i]; break;
    case RAY_I32: case RAY_DATE: case RAY_TIME: x = ((const int32_t*)v->data)[i]; break;
    case RAY_F32: { double d = ((const float*)v->data)[i]; memcpy(&x, &d, 8); break; }
    case RAY_F64:  memcpy(&x, (const double*)v->data + i, 8); break;
    default:       x = ((const int64_t*)v->data)[i]; break;    /* I64, TIMESTAMP */
    }
    t->cv[j] = x;
    t->cn[j] = ks->has_nulls && ray_raw_is_null(ks->type, v->attrs, v->data, i);
    t->have |= 1u << j;
    return NULL;
}

/* The candidate against entry e: *cmp in fpk_cmp's sense, reading the
 * candidate's keys only as far as they tie. */
static ray_t* fpk_rk_cand_cmp(const fpk_par_ctx_t* c, fpk_rk_task_t* t, int64_t e, int* cmp) {
    const fpk_rk_t* rk = c->rk;
    const uint32_t nk = c->n_keys;
    for (uint32_t j = 0; j < nk; j++) {
        ray_t* err = fpk_rk_load(c, t, j);
        if (err) return err;
        int d = fpk_rk_key_cmp(c, j, t->cv[j], t->cn[j], rk->kv[e * nk + j], rk->kn[e * nk + j]);
        if (d) { *cmp = d; return NULL; }
    }
    int64_t rb = rk->rows[e];
    *cmp = (t->crow > rb) - (t->crow < rb);
    return NULL;
}

/* The candidate, every key read, into entry e. */
static ray_t* fpk_rk_store(const fpk_par_ctx_t* c, fpk_rk_task_t* t, int64_t e) {
    const fpk_rk_t* rk = c->rk;
    const uint32_t nk = c->n_keys;
    for (uint32_t j = 0; j < nk; j++) {
        ray_t* err = fpk_rk_load(c, t, j);
        if (err) return err;
        rk->kv[e * nk + j] = t->cv[j];
        rk->kn[e * nk + j] = t->cn[j];
    }
    rk->rows[e] = t->crow;
    return NULL;
}

static void fpk_rk_sift_down(const fpk_par_ctx_t* c, int64_t* heap, int32_t n, int32_t i) {
    for (;;) {
        int32_t worst = i;
        int32_t l = 2 * i + 1, r = 2 * i + 2;
        if (l < n && fpk_rk_ent_cmp(c, heap[l], heap[worst]) > 0) worst = l;
        if (r < n && fpk_rk_ent_cmp(c, heap[r], heap[worst]) > 0) worst = r;
        if (worst == i) return;
        int64_t ti = heap[i]; heap[i] = heap[worst]; heap[worst] = ti;
        i = worst;
    }
}

static void fpk_rk_heapify(const fpk_par_ctx_t* c, int64_t* heap, int32_t n) {
    for (int32_t i = n / 2 - 1; i >= 0; i--)
        fpk_rk_sift_down(c, heap, n, i);
}

/* Entry e's stored first key as a bound value (fpk_row_bound_value). */
static bool fpk_rk_bound_value(const fpk_par_ctx_t* c, int64_t e, int64_t* out) {
    const uint32_t nk = c->n_keys;
    if (c->rk->kn[e * nk]) return false;
    int64_t v = c->zdir && c->zdir->sym ? fpk_sym_pfx(&c->keys[0], (uint32_t)c->rk->kv[e * nk])
                                        : c->rk->kv[e * nk];
    if (v < 0 && c->zdir && c->zdir->sym) return false;
    *out = v;
    return true;
}

/* fpk_publish_bound from entry e's stored first key. */
static void fpk_rk_publish_bound(fpk_par_ctx_t* c, int64_t e) {
    if (!c->zmin) return;
    int64_t v;
    if (fpk_rk_bound_value(c, e, &v)) fpk_offer_bound(c, v);
}

/* The passing rows of one morsel into the task's heap (entries ebase +
 * [0, k)): NULL, or an owned error of a key read. */
static ray_t* fpk_rk_insert(fpk_par_ctx_t* c, fpk_rk_task_t* t, int64_t* hidx, int32_t* hnp, int32_t k,
                            int64_t ebase, int64_t row, int64_t mlen, const uint8_t* bits) {
    int32_t hn = *hnp;
    ray_t* err = NULL;
    for (int64_t r = 0; r < mlen && !err; r++) {
        if (!bits[r]) continue;
        t->crow = row + r;
        t->have = 0;
        if (hn < k) {
            int64_t e = ebase + hn;
            if ((err = fpk_rk_store(c, t, e)) != NULL) break;
            hidx[hn++] = e;
            if (hn == k) fpk_rk_heapify(c, hidx, k);
        } else {
            int cmp = 0;
            if ((err = fpk_rk_cand_cmp(c, t, hidx[0], &cmp)) != NULL) break;
            if (cmp >= 0) continue;
            if ((err = fpk_rk_store(c, t, hidx[0])) != NULL) break;
            fpk_rk_sift_down(c, hidx, k, 0);
        }
    }
    *hnp = hn;
    return err;
}

/* Rows [row, row + n) whose first key can beat the bound: want[r] set for
 * a key no worse than it (a tie may still enter by its row) or a null
 * (nulls are left to the heap), *nwant of them.  The key is read in place,
 * or through the task's first key cursor for range-read keys (`t`).  NULL
 * or an owned error of the read. */
static ray_t* fpk_key_want(const fpk_par_ctx_t* c, fpk_rk_task_t* t, int64_t row, int64_t n,
                           uint8_t* want, int64_t* nwant) {
    const fpk_keyspec_t* ks = &c->keys[0];
    const int64_t b = atomic_load_explicit(&c->bound, memory_order_relaxed);
    const bool desc = c->zdesc;
    int64_t cnt = 0;
    if (!t) {
        for (int64_t r = 0; r < n; r++) {
            int64_t x = fpk_key_i64(ks, row + r);
            bool w = (ks->has_nulls && ray_vec_is_null(ks->col, row + r)) || (desc ? x >= b : x <= b);
            want[r] = (uint8_t)w;
            cnt += w;
        }
        *nwant = cnt;
        return NULL;
    }
    for (int64_t r = 0; r < n;) {
        const ray_col_range_t* v = NULL;
        ray_t* err = ray_col_cursor_at(&t->cur[0], row + r, &v);
        if (err) return err;
        int64_t i0 = row + r - v->start;
        int64_t m = v->n - i0;
        if (m > n - r) m = n - r;
        if (m <= 0) return ray_error("range", "fused top-k: key view does not cover its row");
        for (int64_t j = 0; j < m; j++) {
            int64_t x;
            switch (ks->type) {
            case RAY_I16: x = ((const int16_t*)v->data)[i0 + j]; break;
            case RAY_I32: case RAY_DATE: case RAY_TIME: x = ((const int32_t*)v->data)[i0 + j]; break;
            default:      x = ((const int64_t*)v->data)[i0 + j]; break;   /* I64, TIMESTAMP */
            }
            bool w = (ks->has_nulls && ray_raw_is_null(ks->type, v->attrs, v->data, i0 + j)) ||
                     (desc ? x >= b : x <= b);
            want[r + j] = (uint8_t)w;
            cnt += w;
        }
        r += m;
    }
    t->have = 0;
    *nwant = cnt;
    return NULL;
}

/* Scan physical rows [row, end): eval predicate per morsel, heap-insert
 * the passing rows.  `*hnp` is the worker's heap fill on entry and exit.
 * `chunk` >= 0 is the zone chunk the rows belong to: the bound may tighten
 * while the chunk is being scanned (another worker's heap filled, or this
 * one's), so it is re-tested before every morsel — one relaxed load and a
 * compare — and the rest of the chunk is abandoned once it cannot beat it.
 * Encoded predicate children read by range through the task's scratch `fs`;
 * a failed read is noted under the morsel's first row and ends this call's
 * rows (one ascending run within a chunk: the rest are higher keys), as
 * does a failure noted below them.  The task's other chunk slots may lie
 * lower and are still scanned (fpk_par_fn).
 * `zv` (constant per instance, with `rs`): the zone arrays are a
 * generation-2 first key's directory; each morsel is first tested on the
 * descriptors of the key vectors it touches and skipped, predicate unread,
 * when it cannot beat the bound (counted in *npv).  nrows[0] counts the
 * rows evaluated, nrows[1] those a like read, nrows[2] sums a hash of each
 * evaluated morsel (ray_fused_topk_test_rows). */
RAY_INLINE void fpk_scan_rows(fpk_par_ctx_t* c, fp_scratch_t* fs, int64_t* hidx, int32_t* hnp,
                              int32_t k, int64_t row, int64_t end, int64_t chunk, const bool rs,
                              const bool zv, uint64_t* npv, uint64_t* nrows, fpk_rk_task_t* rt,
                              int64_t ebase) {
    int32_t hn = *hnp;
    while (row < end) {
        if (zv) {
            if (chunk >= 0 && fpk_dir_chunk_pruned(c, chunk)) break;
        } else if (chunk >= 0 && fpk_chunk_pruned(c, chunk)) {
            break;
        }
        if (rs && ray_scan_fail_skip(c->fail, row)) break;
        int64_t mend = row + RAY_MORSEL_ELEMS;
        if (mend > end) mend = end;
        if (zv && fpk_vec_pruned(c, row, mend)) { (*npv)++; row = mend; continue; }
        int64_t mlen = mend - row;
        /* the rows whose first key can beat the bound: the like reads no
         * other row's string */
        uint8_t wbuf[RAY_MORSEL_ELEMS];
        const uint8_t* want = NULL;
        if (c->want_key && atomic_load_explicit(&c->bound_set, memory_order_acquire)) {
            int64_t nwant = 0;
            ray_t* ke = fpk_key_want(c, rt, row, mlen, wbuf, &nwant);
            if (ke) { ray_scan_fail_note(c->fail, row, ke); break; }
            if (nwant == 0) { row = mend; continue; }  /* no row can enter */
            if (nwant < mlen) want = wbuf;
            nrows[1] += (uint64_t)nwant;
            nrows[2] += fpk_morsel_hash(row, mlen, nwant);
        } else {
            nrows[1] += (uint64_t)mlen;
            nrows[2] += fpk_morsel_hash(row, mlen, mlen);
        }
        nrows[0] += (uint64_t)mlen;
        uint8_t bits[RAY_MORSEL_ELEMS];
        if (want) {
            ray_t* pe = fp_eval_pred_want(&c->pred, row, mend, bits, want, rs ? fs : NULL);
            if (pe) { ray_scan_fail_note(c->fail, row, pe); break; }
        } else if (rs) {
            ray_t* pe = fp_eval_pred_rs(&c->pred, row, mend, bits, fs);
            if (pe) { ray_scan_fail_note(c->fail, row, pe); break; }
        } else {
            fp_eval_pred(&c->pred, row, mend, bits);   /* no child is read by range */
        }

        if (rt) {                                      /* range-read keys (rs is set) */
            ray_t* ke = fpk_rk_insert(c, rt, hidx, &hn, k, ebase, row, mlen, bits);
            if (ke) { ray_scan_fail_note(c->fail, row, ke); break; }
            if (hn == k && !c->rounds) fpk_rk_publish_bound(c, hidx[0]);
            row = mend;
            continue;
        }
        for (int64_t r = 0; r < mlen; r++) {
            if (!bits[r]) continue;
            int64_t src_row = row + r;
            if (hn < k) {
                hidx[hn++] = src_row;
                if (hn == k) fpk_heapify(c, hidx, k);
            } else {
                /* Reject fast: skip if new ≥ current worst (heap root). */
                if (fpk_cmp(c, src_row, hidx[0]) >= 0) continue;
                hidx[0] = src_row;
                fpk_sift_down(c, hidx, k, 0);
            }
        }
        /* Once per morsel: publishing on every heap replacement contends
         * on the bound when the rows arrive in the order being sought. */
        if (hn == k && !c->rounds) fpk_publish_bound(c, hidx[0]);
        row = mend;
    }
    *hnp = hn;
}

/* Worker body: [start, end) is a range of physical rows, or — with a zone
 * order — of virtual rows whose chunk slots map to physical chunks.  The
 * range-read scratch lives and dies with the task.  `rs` (some predicate
 * child is read by range) is constant per instance: the plain one keeps
 * the generation-0 loop, with no scratch and no failure envelope.  `zv`:
 * the directory zone arrays of a generation-2 first key (fpk_scan_rows). */
RAY_INLINE void fpk_par_body(void* raw, uint32_t worker_id, int64_t start, int64_t end,
                             const bool rs, const bool zv, const bool rk) {
    fpk_par_ctx_t* c = (fpk_par_ctx_t*)raw;
    if (atomic_load_explicit(&c->oom, memory_order_relaxed)) return;
    start += c->vbase;
    end += c->vbase;
    int32_t  k    = (int32_t)c->k;
    int64_t* hidx = &c->heap_idx[(size_t)worker_id * (size_t)k];
    int32_t  hn   = c->heap_n[worker_id];
    fp_scratch_t fs;
    if (rs) fp_scratch_init(&fs);
    fpk_rk_task_t rkt;
    fpk_rk_task_t* rt = NULL;
    const int64_t ebase = (int64_t)worker_id * k;
    if (rk) {
        for (uint32_t j = 0; j < c->n_keys; j++) ray_col_cursor_init(&rkt.cur[j], c->rk->srcs[j]);
        rt = &rkt;
    }
    /* pruned here (zv), added once per task: npc counts chunk-slot prunes
     * (a chunk split across tasks counts once per task; one abandoned
     * mid-scan is not counted), npv pruned morsels */
    uint64_t npc = 0, npv = 0, nrows[3] = { 0, 0, 0 };

    if (!c->zmin) {
        fpk_scan_rows(c, &fs, hidx, &hn, k, start, end, -1, rs, zv, &npv, nrows, rt, ebase);
    } else {
        int64_t span = (int64_t)1 << c->zlog2;
        int64_t v = start;
        while (v < end) {
            int64_t slot = v >> c->zlog2;
            int64_t sbeg = slot << c->zlog2;
            int64_t send = sbeg + span;
            if (send > end) send = end;
            int64_t g = c->zorder ? (int64_t)c->zorder[slot] : slot;
            if (!(zv ? fpk_dir_chunk_pruned(c, g) : fpk_chunk_pruned(c, g))) {
                int64_t p0 = (g << c->zlog2) + (v - sbeg);
                int64_t p1 = (g << c->zlog2) + (send - sbeg);
                if (p1 > c->nrows) p1 = c->nrows;
                if (p0 < p1) fpk_scan_rows(c, &fs, hidx, &hn, k, p0, p1, g, rs, zv, &npv, nrows, rt, ebase);
            } else if (zv) {
                npc++;
            }
            v = send;
        }
    }
    if (rs) fp_scratch_free(&fs);
    if (rk) for (uint32_t j = 0; j < c->n_keys; j++) ray_col_cursor_free(&rkt.cur[j]);
    atomic_fetch_add_explicit(&g_fpk_eval_rows, nrows[0], memory_order_relaxed);
    atomic_fetch_add_explicit(&g_fpk_like_rows, nrows[1], memory_order_relaxed);
    atomic_fetch_add_explicit(&g_fpk_rows_hash, nrows[2], memory_order_relaxed);
    if (zv && (npc | npv)) {
        atomic_fetch_add_explicit(&g_fpk_pruned_chunks, npc, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_fpk_pruned_vecs, npv, memory_order_relaxed);
    }
    c->heap_n[worker_id] = hn;
}

static void fpk_par_fn_plain(void* raw, uint32_t worker_id, int64_t start, int64_t end) {
    fpk_par_body(raw, worker_id, start, end, false, false, false);
}

static void fpk_par_fn(void* raw, uint32_t worker_id, int64_t start, int64_t end) {
    fpk_par_body(raw, worker_id, start, end, true, false, false);
}

/* A generation-2 first key: its directory and descriptors prune (the
 * predicate may still have no encoded child; fp_eval_pred_rs reads those
 * in place). */
static void fpk_par_fn_dir(void* raw, uint32_t worker_id, int64_t start, int64_t end) {
    fpk_par_body(raw, worker_id, start, end, true, true, false);
}

/* Range-read keys (fpk_rk_t), with or without a generation-2 first key's
 * directory pruning. */
static void fpk_par_fn_rk(void* raw, uint32_t worker_id, int64_t start, int64_t end) {
    fpk_par_body(raw, worker_id, start, end, true, false, true);
}
static void fpk_par_fn_rk_dir(void* raw, uint32_t worker_id, int64_t start, int64_t end) {
    fpk_par_body(raw, worker_id, start, end, true, true, true);
}

/* Heap entry e's first key for the round bound: -1 null, 1 its bound value
 * in *out, 0 none (a SYM string that could not be read).  A SYM code past
 * the pinned vocabulary (fpk_sym_pfx) takes its prefix from the domain's
 * atom: every entry of the union counts, so the bound does not depend on
 * which worker holds which row. */
static int fpk_round_key(const fpk_par_ctx_t* c, int64_t e, int64_t* out) {
    const fpk_keyspec_t* ks = &c->keys[0];
    const uint32_t nk = c->n_keys;
    if (c->rk ? c->rk->kn[e * nk] != 0 : ks->has_nulls && ray_vec_is_null(ks->col, e)) return -1;
    if (!(c->zdir && c->zdir->sym)) {
        *out = c->rk ? c->rk->kv[e * nk] : fpk_key_i64(ks, e);
        return 1;
    }
    uint32_t code = c->rk ? (uint32_t)c->rk->kv[e * nk] : (uint32_t)read_by_esz(ks->base, e, ks->esz);
    int64_t v = fpk_sym_pfx(ks, code);
    if (v < 0 && (int64_t)code >= ks->raw.count) {
        struct ray_sym_domain_s* dom = c->rk ? c->rk->dom[0] : ks->raw_ok ? ks->raw.dom : ray_sym_vec_domain(ks->col);
        ray_t* a = dom ? ray_sym_domain_str(dom, (int64_t)code) : NULL;
        if (a) {
            const char* p = ray_str_ptr(a);
            size_t n = ray_str_len(a);
            uint32_t x = 0;
            for (size_t i = 0; i < 4; i++) x = (x << 8) | (i < n ? (uint8_t)p[i] : 0u);
            v = (int64_t)x;
        }
    }
    if (v < 0) return 0;
    *out = v;
    return 1;
}

/* Between rounds: the bound is the first key of the k-th best row the
 * workers' heaps hold.  Their union holds the k best rows read so far (a
 * row among them is among its own worker's k best), so the bound depends
 * on the rows read, not on which worker read which.  Nulls that sort first
 * take the best places: with m of them the bound is the (k - m)-th best
 * key, and none while the k best are all null; nulls that sort last never
 * reach it.  `h` has room for k values. */
static void fpk_round_bound(fpk_par_ctx_t* c, uint32_t nw, int64_t* h) {
    const int32_t k = (int32_t)c->k;
    const bool nulls_first = c->keys[0].nulls_first;
    int32_t nnull = 0;
    for (uint32_t w = 0; w < nw && nulls_first; w++) {
        const int64_t* hidx = &c->heap_idx[(size_t)w * (size_t)k];
        for (int32_t i = 0; i < c->heap_n[w]; i++) {
            int64_t v;
            if (fpk_round_key(c, hidx[i], &v) < 0) nnull++;
        }
    }
    const int32_t need = k - nnull;
    if (need <= 0) return;
    int32_t n = 0;
    for (uint32_t w = 0; w < nw; w++) {
        const int64_t* hidx = &c->heap_idx[(size_t)w * (size_t)k];
        for (int32_t i = 0; i < c->heap_n[w]; i++) {
            int64_t v;
            int r = fpk_round_key(c, hidx[i], &v);
            if (r == 0) return;                      /* a key unread: no bound this round */
            if (r > 0) fpk_kbest_add(c, h, &n, need, v);
        }
    }
    if (n == need) fpk_offer_bound(c, h[0]);
}

/* Some chunk slot at or past virtual row v is not pruned. */
static bool fpk_slots_left(const fpk_par_ctx_t* c, int64_t v) {
    for (int64_t s = v >> c->zlog2; s < (int64_t)c->zn; s++) {
        int64_t g = c->zorder ? (int64_t)c->zorder[s] : s;
        if (!(c->zdir ? fpk_dir_chunk_pruned(c, g) : fpk_chunk_pruned(c, g))) return true;
    }
    return false;
}

/* Insertion sort over K entries so output rows match full-sort + take order. */
static void fpk_sort_final(const fpk_par_ctx_t* c, int64_t* idx, int32_t n) {
    for (int32_t i = 1; i < n; i++) {
        int64_t v = idx[i];
        int32_t j = i - 1;
        while (j >= 0 && fpk_cmp(c, idx[j], v) > 0) {
            idx[j + 1] = idx[j];
            j--;
        }
        idx[j + 1] = v;
    }
}

/* The bound before any row is read, for a SYM first key whose only
 * predicate drops its nulls: every chunk with prefix bounds holds a passing
 * row whose prefix is its minimum (its maximum, descending), so the k-th
 * best of those extrema over distinct chunks bounds the k-th best key's
 * prefix, and a chunk or vector that cannot beat it is skipped unread from
 * the first morsel on.  Read off the zone arrays the directory filled: no
 * descriptor is touched before the scan. */
static void fpk_sym_seed_bound(fpk_par_ctx_t* c, const uint8_t* zstat) {
    const int64_t k = c->k;
    const bool desc = c->zdesc;
    ray_t* hh = NULL;
    int64_t* h = (int64_t*)scratch_alloc(&hh, (size_t)k * sizeof(int64_t));
    if (!h) return;
    int64_t n = 0;
    /* the k best extrema, the worst at h[0] */
    #define FPK_SEED_WORSE(a, b) (desc ? (a) < (b) : (a) > (b))
    for (uint32_t g = 0; g < c->zn; g++) {
        if (zstat[g] != FPK_STATS) continue;
        int64_t x = desc ? c->zmax[g] : c->zmin[g];
        if (x == INT64_MAX || x == INT64_MIN) continue;      /* no passing row */
        if (n < k) {
            int64_t i = n++;
            h[i] = x;
            while (i > 0 && FPK_SEED_WORSE(h[i], h[(i - 1) / 2])) {
                int64_t p = (i - 1) / 2, t = h[p]; h[p] = h[i]; h[i] = t; i = p;
            }
        } else if (FPK_SEED_WORSE(h[0], x)) {
            h[0] = x;
            for (int64_t i = 0;;) {
                int64_t l = 2 * i + 1, r = l + 1, w = i;
                if (l < n && FPK_SEED_WORSE(h[l], h[w])) w = l;
                if (r < n && FPK_SEED_WORSE(h[r], h[w])) w = r;
                if (w == i) break;
                int64_t t = h[w]; h[w] = h[i]; h[i] = t; i = w;
            }
        }
    }
    #undef FPK_SEED_WORSE
    if (n == k) {
        atomic_store_explicit(&c->bound, h[0], memory_order_relaxed);
        atomic_store_explicit(&c->bound_set, 1, memory_order_release);
        atomic_store_explicit(&g_fpk_seeded, 1, memory_order_relaxed);
    }
    scratch_free(hh);
}

ray_t* ray_fused_topk_select(ray_t* tbl,
                             ray_t* where_expr,
                             const int64_t* sort_key_syms,
                             const uint8_t* sort_descs,
                             uint32_t n_sort_keys,
                             int64_t k,
                             const int64_t* out_col_syms,
                             const int64_t* out_alias_syms,
                             uint32_t n_out)
{
    if (!tbl || tbl->type != RAY_TABLE || k <= 0 || n_out == 0) return NULL;
    if (k > FPK_MAX_K) return NULL;
    if (n_sort_keys == 0 || n_sort_keys > FPK_MAX_KEYS) return NULL;
    atomic_store(&g_fpk_pruned_chunks, 0);
    atomic_store(&g_fpk_pruned_vecs, 0);
    atomic_store(&g_fpk_seeded, 0);
    atomic_store(&g_fpk_eval_rows, 0);
    atomic_store(&g_fpk_like_rows, 0);
    atomic_store(&g_fpk_rows_hash, 0);
    atomic_store(&g_fpk_bound_set, false);
    int64_t nrows = ray_table_nrows(tbl);
    if (nrows <= 0 || k >= nrows) return NULL;

    for (uint32_t c = 0; c < n_out; c++) {       /* a gate: metadata, no bind */
        ray_col_meta_t om;
        if (!ray_table_col_meta(tbl, out_col_syms[c], &om)) return NULL;
        if (RAY_IS_PARTED(om.type) || om.type == RAY_MAPCOMMON) return NULL;
        if (om.type < RAY_BOOL || om.type > RAY_STR) return NULL;     /* not a vector */
    }

    /* The graph owns the column binds: it is made before the sort keys are
     * resolved and freed after the output is built. */
    ray_graph_t* g = ray_graph_new(tbl);
    if (!g) return NULL;

    /* Resolve sort-key columns + decide if any need the SYM dict snapshot.
     * Sort keys are materialized (spec "Top-k"): the plain column is
     * requested here; a failed bind or plain request is returned. */
    fpk_par_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    int sym_needed = 0;
    ray_col_src_t* ksrc0 = NULL;                 /* the first key's bound source */
    /* Range-read keys (fpk_rk_t): some key is a generation-2 column whose
     * materialization is not published, and every key is a fixed-width
     * scalar (not STR or GUID).  Decided from metadata, before any key is
     * requested plain. */
    fpk_rk_t rk;
    memset(&rk, 0, sizeof(rk));
    bool use_rk = false, rk_ok = true;
    for (uint32_t i = 0; i < n_sort_keys; i++) {
        ray_col_meta_t km;
        if (!ray_table_col_meta(tbl, sort_key_syms[i], &km)) { rk_ok = false; break; }
        if (km.type == RAY_STR || km.type == RAY_GUID) rk_ok = false;
        if (km.enc && !RAY_IS_PARTED(km.type) && !ray_enccol_decoded_peek(km.enc)) use_rk = true;
    }
    use_rk = use_rk && rk_ok;
    for (uint32_t i = 0; i < n_sort_keys; i++) {
        ray_col_meta_t km;
        if (!ray_table_col_meta(tbl, sort_key_syms[i], &km)) { fpk_unpin_keys(ctx.keys, i); ray_graph_free(g); return NULL; }
        if (RAY_IS_PARTED(km.type) || km.type == RAY_MAPCOMMON || ray_col_bind_declines(tbl, sort_key_syms[i]))
            { fpk_unpin_keys(ctx.keys, i); ray_graph_free(g); return NULL; }
        ray_t* berr = NULL;
        ray_col_src_t* ksrc = ray_graph_bind_col(g, tbl, sort_key_syms[i], &berr);
        if (berr) { fpk_unpin_keys(ctx.keys, i); ray_graph_free(g); return berr; }
        if (!ksrc) { fpk_unpin_keys(ctx.keys, i); ray_graph_free(g); return NULL; }
        int8_t kt = ksrc->type;
        if (ksrc->parted || kt == RAY_MAPCOMMON) { fpk_unpin_keys(ctx.keys, i); ray_graph_free(g); return NULL; }
        if (kt != RAY_SYM && kt != RAY_STR && kt != RAY_BOOL && kt != RAY_U8
            && kt != RAY_I16 && kt != RAY_I32 && kt != RAY_I64
            && kt != RAY_DATE && kt != RAY_TIME && kt != RAY_TIMESTAMP
            && kt != RAY_F32 && kt != RAY_F64 && kt != RAY_GUID)
            { fpk_unpin_keys(ctx.keys, i); ray_graph_free(g); return NULL; }
        ray_t* col = NULL;
        if (use_rk && (kt == RAY_STR || kt == RAY_GUID)) { fpk_unpin_keys(ctx.keys, i); ray_graph_free(g); return NULL; }
        if (!use_rk) {
            ray_t* perr = ray_col_src_plain(ksrc, &col);   /* random: top-k sort key */
            if (perr) { fpk_unpin_keys(ctx.keys, i); ray_graph_free(g); return perr; }
        }
        if (i == 0) ksrc0 = ksrc;
        rk.srcs[i] = ksrc;
        rk.dom[i]  = ksrc->dom;
        ctx.keys[i].type      = kt;
        ctx.keys[i].attrs     = col ? col->attrs : ksrc->attrs;
        ctx.keys[i].esz       = ray_sym_elem_size(kt, ctx.keys[i].attrs);
        ctx.keys[i].desc      = sort_descs[i];
        ctx.keys[i].has_nulls = ksrc->may_null ? 1 : 0;
        ctx.keys[i].nulls_first = sort_nulls_first(sort_descs[i]);
        ctx.keys[i].dom_runtime =
            (kt == RAY_SYM &&
             ksrc->dom == ray_sym_runtime_domain()) ? 1 : 0;
        ctx.keys[i].sym       = sort_key_syms[i];
        ctx.keys[i].base      = col ? ray_data(col) : NULL;
        ctx.keys[i].col       = col;
        ctx.keys[i].raw_ok    = 0;
        if (ctx.keys[i].dom_runtime) sym_needed = 1;
        else if (kt == RAY_SYM)
            ctx.keys[i].raw_ok = ray_sym_domain_raw_pin(ksrc->dom, &ctx.keys[i].raw) ? 1 : 0;
    }
    ctx.n_keys = n_sort_keys;
    ctx.k      = k;
    ctx.tbl    = tbl;
    ctx.nrows  = nrows;
    /* A single-file generation-2 first key prunes from its directory and
     * descriptors (built before the dispatch); its materialization's
     * synthesized chunk zone is not used. */
    ray_enccol_t* kenc = NULL;
    bool ksym = ctx.keys[0].type == RAY_SYM && ctx.keys[0].raw_ok;
    if (ray_col_src_encoded(ksrc0) && !ksrc0->parted && (fpk_prunable_type(ctx.keys[0].type) || ksym)) {
        ray_enccol_t* e = ray_enccol_of(ksrc0->obj);
        if (e->kind == RAY_ENCCOL_SINGLE && !e->synthetic && e->len == nrows &&
            e->n_chunks * RAY_ENC_CHUNK >= nrows)
            kenc = e;
    }
    if (!kenc && ctx.keys[0].col) {
        ray_t* kc = ctx.keys[0].col;
        int8_t kt = ctx.keys[0].type;
        if (fpk_prunable_type(kt) && ray_index_kind(kc) == RAY_IDX_CHUNK_ZONE) {
            ray_index_t* zx = ray_index_payload(kc->index);
            if (zx->built_for_len == kc->len && !zx->u.chunk_zone.is_f64 &&
                zx->u.chunk_zone.mins && zx->u.chunk_zone.maxs && zx->u.chunk_zone.null_bits) {
                ctx.zmin  = (const int64_t*)ray_data(zx->u.chunk_zone.mins);
                ctx.zmax  = (const int64_t*)ray_data(zx->u.chunk_zone.maxs);
                ctx.znull = (const uint8_t*)ray_data(zx->u.chunk_zone.null_bits);
                ctx.zn    = zx->u.chunk_zone.n_chunks;
                ctx.zlog2 = zx->u.chunk_zone.chunk_log2;
                ctx.zdesc = ctx.keys[0].desc;
                ctx.znulls_better = ctx.keys[0].nulls_first;
                if (((int64_t)ctx.zn << ctx.zlog2) < nrows)
                    ctx.zmin = NULL; /* index shorter than the column: no pruning */
            }
        }
    }

    /* Compile the predicate via a temp graph just for the WHERE clause.  No
     * where: is a predicate with no children — every row passes — and the
     * heap does the whole sort-and-take in one pass. */
    if (where_expr) {
        ray_op_t* pred_dag = compile_expr_dag(g, where_expr);
        if (!pred_dag) { ray_graph_free(g); fpk_unpin_keys(ctx.keys, n_sort_keys); return NULL; }
        ray_t* cerr = NULL;
        if (fp_compile_pred(g, pred_dag, tbl, &ctx.pred, &cerr) != 0) {
            fp_pred_cleanup(&ctx.pred);
            ray_graph_free(g);
            fpk_unpin_keys(ctx.keys, n_sort_keys);
            if (!cerr) fpk_count(1);
            return cerr;                 /* NULL: a decline; else the bind failure */
        }
        fpk_count(0);
    }

    if (sym_needed) {
        ray_sym_strings_borrow(&ctx.sym_strings, &ctx.sym_count);
        if (!ctx.sym_strings) { fp_pred_cleanup(&ctx.pred); ray_graph_free(g); fpk_unpin_keys(ctx.keys, n_sort_keys); return NULL; }
    }
    atomic_store_explicit(&ctx.oom, 0, memory_order_relaxed);
    ray_scan_fail_t fail;
    ctx.fail = &fail;
    ray_scan_fail_init(ctx.fail);

    /* Allocate per-worker heaps. */
    ray_pool_t* pool = ray_pool_get();
    uint32_t nw = pool ? ray_pool_total_workers(pool) : 1;
    ray_t* idx_hdr = NULL;
    ray_t* hn_hdr  = NULL;
    ctx.heap_idx = (int64_t*)scratch_alloc(&idx_hdr,
                                           (size_t)nw * (size_t)k * sizeof(int64_t));
    ctx.heap_n   = (int32_t*)scratch_calloc(&hn_hdr,
                                            (size_t)nw * sizeof(int32_t));
    ray_t *rkr_hdr = NULL, *rkv_hdr = NULL, *rkn_hdr = NULL;
    if (use_rk) {
        size_t ne = (size_t)nw * (size_t)k;
        rk.rows = (int64_t*)scratch_alloc(&rkr_hdr, ne * sizeof(int64_t));
        rk.kv   = (int64_t*)scratch_alloc(&rkv_hdr, ne * n_sort_keys * sizeof(int64_t));
        rk.kn   = (uint8_t*)scratch_alloc(&rkn_hdr, ne * n_sort_keys);
        ctx.rk  = &rk;
    }
    if (!ctx.heap_idx || !ctx.heap_n || (use_rk && (!rk.rows || !rk.kv || !rk.kn))) {
        if (rkr_hdr) scratch_free(rkr_hdr);
        if (rkv_hdr) scratch_free(rkv_hdr);
        if (rkn_hdr) scratch_free(rkn_hdr);
        if (idx_hdr) scratch_free(idx_hdr);
        if (hn_hdr)  scratch_free(hn_hdr);
        fp_pred_cleanup(&ctx.pred);
        ray_graph_free(g);
        fpk_unpin_keys(ctx.keys, n_sort_keys);
        return NULL;
    }

    /* With a zone index the workers walk the chunks best-first over the
     * virtual row space (the order is optional: without it the slots map
     * to the physical chunks and pruning still applies). */
    int64_t span_rows = nrows;
    ray_t*  zord_hdr  = NULL;
    /* A generation-2 first key: the zone arrays from its directory, sized
     * by the chunk count (structure, not statistics: answer-only).  An all-null chunk gets its null bit and an empty
     * range, as the chunk-zone builder writes.  On OOM nothing is pruned. */
    ray_t *zmin_hdr = NULL, *zmax_hdr = NULL, *znb_hdr = NULL, *zstat_hdr = NULL;
    fpk_dir_t zdir = { NULL, kenc, ksrc0, false, false };
    if (kenc && ksym) {
        /* a != of the null symbol on the key itself: its nulls never pass */
        zdir.sym = true;
        for (uint8_t i = 0; i < ctx.pred.n_children; i++) {
            const fp_cmp_t* ch = &ctx.pred.children[i];
            if (ch->op == FP_NE && ch->col_type == RAY_SYM && ch->fold == FP_FOLD_NONE &&
                ch->cval == 0 && ch->cval_in_dict && ch->src && ch->src->obj == ksrc0->obj)
                zdir.excl_nulls = true;
        }
    }
    if (kenc) {
        int64_t nc = kenc->n_chunks;
        int64_t* mins = (int64_t*)scratch_alloc(&zmin_hdr, (size_t)nc * sizeof(int64_t));
        int64_t* maxs = (int64_t*)scratch_alloc(&zmax_hdr, (size_t)nc * sizeof(int64_t));
        uint8_t* nb   = (uint8_t*)scratch_calloc(&znb_hdr, (size_t)(nc + 7) / 8);
        uint8_t* zst  = (uint8_t*)scratch_alloc(&zstat_hdr, (size_t)nc);
        if (mins && maxs && nb && zst) {
            for (int64_t c = 0; c < nc; c++) {
                ray_enc_chunk_stat_t st;
                ray_enccol_chunk_stat(kenc, c, &st);
                bool all_null = (int64_t)st.null_count == st.rows;
                uint32_t pmn = 0, pmx = 0;
                bool stats = zdir.sym ? ray_enccol_chunk_pfx(kenc, c, &pmn, &pmx) : st.has_minmax;
                if (st.null_count && !zdir.excl_nulls) nb[c >> 3] |= (uint8_t)(1u << (c & 7));
                if (all_null || !stats) { mins[c] = INT64_MAX; maxs[c] = INT64_MIN; }
                else if (zdir.sym)      { mins[c] = (int64_t)pmn; maxs[c] = (int64_t)pmx; }
                else                    { mins[c] = st.min; maxs[c] = st.max; }
                /* an all-null chunk whose nulls never pass holds no row: the
                 * empty range prunes it either way */
                zst[c] = all_null ? (zdir.excl_nulls ? FPK_STATS : FPK_ALL_NULL)
                       : stats ? FPK_STATS : FPK_NO_STATS;
            }
            ctx.zmin = mins; ctx.zmax = maxs; ctx.znull = nb;
            zdir.zstat = zst;
            ctx.zdir = &zdir;
            ctx.zn = (uint32_t)nc; ctx.zlog2 = 16;      /* RAY_ENC_CHUNK rows */
            ctx.zdesc = ctx.keys[0].desc;
            ctx.znulls_better = ctx.keys[0].nulls_first && !zdir.excl_nulls;
            if (zdir.sym && zdir.excl_nulls && ctx.pred.n_children == 1)
                fpk_sym_seed_bound(&ctx, zst);
        }
    }
    if (ctx.zmin) {
        span_rows = (int64_t)ctx.zn << ctx.zlog2;
        uint32_t* ord = (uint32_t*)scratch_alloc(&zord_hdr,
                                                 (size_t)ctx.zn * sizeof(uint32_t));
        if (ord && ctx.zdir) {
            /* chunks with statistics best first, then the rest in source order */
            uint32_t n = 0;
            for (uint32_t g = 0; g < ctx.zn; g++) if (zdir.zstat[g] == FPK_STATS) ord[n++] = g;
            fpk_order_chunks(&ctx, ord, n);
            for (uint32_t g = 0; g < ctx.zn; g++) if (zdir.zstat[g] != FPK_STATS) ord[n++] = g;
            ctx.zorder = ord;
        } else if (ord) {
            for (uint32_t g = 0; g < ctx.zn; g++) ord[g] = g;
            fpk_order_chunks(&ctx, ord, ctx.zn);
            ctx.zorder = ord;
        }
    }
    /* A like reads a string per row it evaluates, a dictionary's entries
     * faulted by the rows it reads: it is evaluated in rounds and, by an
     * integer or temporal key, on the rows that can enter only. */
    bool like = false;
    for (uint8_t i = 0; i < ctx.pred.n_children; i++) like |= ctx.pred.children[i].op == FP_LIKE;
    ctx.want_key = ctx.zmin && like && fpk_prunable_type(ctx.keys[0].type) && !(ctx.zdir && ctx.zdir->sym);
    ray_t* rh_hdr = NULL;
    int64_t* rh = ctx.zmin && like && pool && nw > 1
                ? (int64_t*)scratch_alloc(&rh_hdr, (size_t)k * sizeof(int64_t)) : NULL;
    ctx.rounds = rh != NULL;   /* on OOM, one dispatch */
    bool rs = false;
    for (uint8_t i = 0; i < ctx.pred.n_children; i++) rs |= ctx.pred.children[i].enc;
    void (*par_fn)(void*, uint32_t, int64_t, int64_t) =
        use_rk ? (ctx.zdir ? fpk_par_fn_rk_dir : fpk_par_fn_rk) :
        ctx.zdir ? fpk_par_fn_dir : rs ? fpk_par_fn : fpk_par_fn_plain;
    if (ctx.rounds) {
        /* Rounds of doubling size over the virtual rows, best chunks first,
         * each pruned by the bound the rounds before it left, not by one its
         * workers publish meanwhile: the rows a query evaluates are the same
         * on every run, whatever the order its workers take them in.  A
         * query that faults its dictionary entries in (the like) reads them
         * on the first run, and a later run finds them in the page cache; a
         * bound published mid-scan made each run read rows, and fault
         * entries, that the runs before it had not. */
        int64_t step = (int64_t)nw * RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS;
        for (int64_t done = 0; done < span_rows; step *= 2) {
            int64_t n = span_rows - done < step ? span_rows - done : step;
            ctx.vbase = done;
            ray_pool_dispatch(pool, par_fn, &ctx, n);
            done += n;
            if (atomic_load_explicit(&ctx.oom, memory_order_relaxed) || ray_interrupted() ||
                atomic_load_explicit(&pool->cancelled, memory_order_acquire)) break;
            fpk_round_bound(&ctx, nw, rh);
            if (done < span_rows && atomic_load_explicit(&ctx.bound_set, memory_order_relaxed) &&
                !fpk_slots_left(&ctx, done)) break;
        }
        ctx.vbase = 0;
    } else if (pool) {
        ray_pool_dispatch(pool, par_fn, &ctx, span_rows);
    } else {
        par_fn(&ctx, 0, 0, span_rows);
    }
    if (rh_hdr) scratch_free(rh_hdr);
    atomic_store(&g_fpk_bound, atomic_load_explicit(&ctx.bound, memory_order_relaxed));
    atomic_store(&g_fpk_bound_set, atomic_load_explicit(&ctx.bound_set, memory_order_relaxed) != 0);
    if (zord_hdr) { scratch_free(zord_hdr); ctx.zorder = NULL; }
    if (zmin_hdr)  scratch_free(zmin_hdr);
    if (zmax_hdr)  scratch_free(zmax_hdr);
    if (znb_hdr)   scratch_free(znb_hdr);
    if (zstat_hdr) scratch_free(zstat_hdr);
    ctx.zmin = ctx.zmax = NULL; ctx.znull = NULL; ctx.zdir = NULL;

    /* A failed range read (or a cancelled dispatch: skipped tasks noted
     * nothing) is the query's error, never a partial top-k. */
    ray_t* ferr = ray_scan_fail_finish(ctx.fail, pool);
    if (ferr || atomic_load_explicit(&ctx.oom, memory_order_relaxed)) {
        if (rkr_hdr) scratch_free(rkr_hdr);
        if (rkv_hdr) scratch_free(rkv_hdr);
        if (rkn_hdr) scratch_free(rkn_hdr);
    }
    if (ferr) {
        scratch_free(idx_hdr); scratch_free(hn_hdr);
        fp_pred_cleanup(&ctx.pred);
        ray_graph_free(g);
        fpk_unpin_keys(ctx.keys, n_sort_keys);
        return ferr;
    }

    if (atomic_load_explicit(&ctx.oom, memory_order_relaxed)) {
        scratch_free(idx_hdr); scratch_free(hn_hdr);
        fp_pred_cleanup(&ctx.pred);
        ray_graph_free(g);
        fpk_unpin_keys(ctx.keys, n_sort_keys);
        return NULL;
    }

    /* Combine per-worker heaps into one global K-heap.  Stack-resident
     * to avoid an alloc on the hot combine path.  k <= FPK_MAX_K is
     * enforced at function entry. */
    int64_t global_idx[FPK_MAX_K];
    int32_t global_n = 0;
    if (use_rk) {
        /* every worker's entries into one K-heap of entry ids, sorted, then
         * their rows */
        for (uint32_t w = 0; w < nw; w++) {
            int32_t  hn   = ctx.heap_n[w];
            int64_t* hidx = &ctx.heap_idx[(size_t)w * (size_t)k];
            for (int32_t i = 0; i < hn; i++) {
                if (global_n < (int32_t)k) {
                    // cppcheck-suppress objectIndex // heap_idx is an nw*k scratch buffer and hn <= k; cppcheck misreads ray_data's inline payload as a scalar
                    global_idx[global_n++] = hidx[i];
                    if (global_n == (int32_t)k) fpk_rk_heapify(&ctx, global_idx, global_n);
                // cppcheck-suppress objectIndex // same nw*k buffer as above
                } else if (fpk_rk_ent_cmp(&ctx, hidx[i], global_idx[0]) < 0) {
                    // cppcheck-suppress objectIndex // same nw*k buffer as above
                    global_idx[0] = hidx[i];
                    fpk_rk_sift_down(&ctx, global_idx, global_n, 0);
                }
            }
        }
        for (int32_t i = 1; i < global_n; i++) {      /* fpk_sort_final over entries */
            int64_t v = global_idx[i];
            int32_t j = i - 1;
            while (j >= 0 && fpk_rk_ent_cmp(&ctx, global_idx[j], v) > 0) { global_idx[j + 1] = global_idx[j]; j--; }
            global_idx[j + 1] = v;
        }
        for (int32_t i = 0; i < global_n; i++) global_idx[i] = rk.rows[global_idx[i]];
        scratch_free(rkr_hdr); scratch_free(rkv_hdr); scratch_free(rkn_hdr);
        ctx.rk = NULL;
        nw = 0;                                         /* the loop below has nothing to merge */
    }
    for (uint32_t w = 0; w < nw; w++) {
        int32_t  hn   = ctx.heap_n[w];
        int64_t* hidx = &ctx.heap_idx[(size_t)w * (size_t)k];
        for (int32_t i = 0; i < hn; i++) {
            if (global_n < (int32_t)k) {
                // cppcheck-suppress objectIndex // heap_idx is an nw*k scratch buffer and hn <= k; cppcheck misreads ray_data's inline payload as a scalar
                global_idx[global_n++] = hidx[i];
                if (global_n == (int32_t)k)
                    fpk_heapify(&ctx, global_idx, global_n);
            } else {
                // cppcheck-suppress objectIndex // same nw*k buffer as above
                if (fpk_cmp(&ctx, hidx[i], global_idx[0]) >= 0) continue;
                // cppcheck-suppress objectIndex // same nw*k buffer as above
                global_idx[0] = hidx[i];
                fpk_sift_down(&ctx, global_idx, global_n, 0);
            }
        }
    }

    scratch_free(idx_hdr);
    scratch_free(hn_hdr);

    if (!use_rk) fpk_sort_final(&ctx, global_idx, global_n);
    fpk_unpin_keys(ctx.keys, n_sort_keys);   /* no more compares past here */

    /* Materialize n_out output columns by gathering rows[global_idx]. */
    ray_t* result = ray_table_new(n_out);
    if (!result || RAY_IS_ERR(result)) {
        fp_pred_cleanup(&ctx.pred);
        ray_graph_free(g);
        if (result) ray_error_free(result);
        return NULL;                     /* decline: the unfused path runs (as before) */
    }
    ray_t* gerr = fpk_want_out_rows(g, tbl, out_col_syms, n_out, global_idx, global_n);   /* a failed bind or plain request: returned */
    int build_ok = gerr == NULL;
    for (uint32_t c = 0; build_ok && c < n_out; c++) {
        int64_t cs    = out_col_syms[c];
        int64_t alias = out_alias_syms ? out_alias_syms[c] : cs;
        ray_col_src_t* ssrc = ray_graph_bind_col(g, tbl, cs, &gerr);
        if (gerr) { build_ok = 0; break; }
        if (!ssrc) { build_ok = 0; break; }
        ray_t* col = NULL;
        if (ray_col_src_encoded(ssrc)) {
            /* generation 2: the output rows' vectors, decoded by range */
            gerr = ray_col_gather_rows(ssrc, global_idx, global_n, &col);
            if (gerr) { build_ok = 0; break; }
        } else {
            ray_t* src = NULL;
            gerr = ray_col_src_plain(ssrc, &src);   /* ready-only */
            if (gerr) { build_ok = 0; break; }
            col = gather_by_idx(src, global_idx, global_n);
        }
        /* a gather that failed to allocate: declined, the unfused path
         * runs; its error goes, it is not refcounted */
        if (!col || RAY_IS_ERR(col)) { ray_error_free(col); build_ok = 0; break; }
        result = ray_table_add_col(result, alias, col);
        ray_release(col);
    }
    fp_pred_cleanup(&ctx.pred);          /* before the graph: like_dom is borrowed from a bind */
    ray_graph_free(g);
    if (!build_ok) {
        ray_release(result);
        return gerr;                     /* NULL: decline, the unfused path runs (as before) */
    }
    return result;
}

/* ───── Fused filter + positional take ────────────────────────────────
 * Chunks of FTK_CHUNK_ROWS rows, numbered from the end the answer comes
 * from (row 0 for the first K, the last row for the last |K|), one pool
 * task per chunk.  Each worker keeps the |K| passing rows nearest that
 * end it has seen, in scan order; once it holds |K| they bound the
 * answer, so it publishes its |K|-th row as the cutoff: no row beyond it
 * can be among the first |K| passing rows of the table, and every chunk
 * past it returns at once.  The pool makes no promise about the order
 * tasks run in (see pool.h), so a worker whose list is full may still be
 * handed a chunk that lies BEFORE the rows it holds — it scans it and
 * lets nearer rows displace the farthest; only the cutoff, which is
 * sound whatever the order, skips work.  The lists are merged by row id
 * at the end and the |K| nearest the scanned end are gathered.
 * ──────────────────────────────────────────────────────────────────── */

#define FTK_CHUNK_ROWS (64 * 1024)

typedef struct {
    fp_pred_t         pred;
    int64_t           nrows;
    int64_t           k;         /* |K| */
    bool              from_end;
    int64_t*          rows;      /* [nw * k] per-worker row ids, in scan order */
    int32_t*          rows_n;    /* [nw] */
    _Atomic(int64_t)  cutoff;    /* forward: rows >= cutoff are out; backward: rows <= cutoff */
    ray_scan_fail_t   fail;      /* range-read failures, keyed by the chunk's first row */
} ftk_ctx_t;

static inline bool ftk_beyond(const ftk_ctx_t* c, int64_t row) {
    int64_t cut = atomic_load_explicit(&c->cutoff, memory_order_relaxed);
    return c->from_end ? row <= cut : row >= cut;
}

static void ftk_publish(ftk_ctx_t* c, int64_t row) {
    int64_t cur = atomic_load_explicit(&c->cutoff, memory_order_relaxed);
    for (;;) {
        bool tighter = c->from_end ? row > cur : row < cur;
        if (!tighter) return;
        if (atomic_compare_exchange_weak_explicit(&c->cutoff, &cur, row,
                memory_order_relaxed, memory_order_relaxed))
            return;
    }
}

/* Admit `row` to the worker's list of the |K| nearest passing rows, kept in
 * scan order.  Rows arrive in scan order within a chunk, but a later chunk
 * may lie before an earlier one, so a full list still takes a nearer row:
 * it is inserted in place and the farthest drops off.  False when the list
 * is full and `row` is not nearer than its last entry — then nothing after
 * it in this chunk is either. */
static inline bool ftk_push(const ftk_ctx_t* c, int64_t* my, int32_t* pn, int64_t row) {
    int32_t n = *pn, k = (int32_t)c->k;
    if (n == k) {
        if (c->from_end ? row <= my[k - 1] : row >= my[k - 1]) return false;
        n--;                                  /* the farthest drops off */
    }
    int32_t i = n;
    while (i > 0 && (c->from_end ? my[i - 1] < row : my[i - 1] > row)) {
        my[i] = my[i - 1];
        i--;
    }
    my[i] = row;
    *pn = n + 1;
    return true;
}

static void ftk_task_fn(void* raw, uint32_t worker_id, int64_t start, int64_t end) {
    (void)end;
    ftk_ctx_t* c = (ftk_ctx_t*)raw;
    int32_t  k  = (int32_t)c->k;
    int64_t* my = &c->rows[(size_t)worker_id * (size_t)k];
    int32_t  n  = c->rows_n[worker_id];

    /* chunk `start` counted from the scanned end */
    int64_t lo, hi;
    if (!c->from_end) {
        lo = start * FTK_CHUNK_ROWS;
        hi = lo + FTK_CHUNK_ROWS;
        if (hi > c->nrows) hi = c->nrows;
    } else {
        hi = c->nrows - start * FTK_CHUNK_ROWS;
        lo = hi - FTK_CHUNK_ROWS;
        if (lo < 0) lo = 0;
    }
    if (ftk_beyond(c, c->from_end ? hi - 1 : lo)) return;
    if (ray_scan_fail_skip(&c->fail, lo)) return;

    /* Encoded predicate children read by range through the task's scratch;
     * a failed read is noted under the chunk's first row and ends the task. */
    fp_scratch_t fs;
    fp_scratch_init(&fs);
    ray_t* pe = NULL;
    uint8_t bits[RAY_MORSEL_ELEMS];
    bool more = true;                         /* false: list full, rest of chunk is farther */
    if (!c->from_end) {
        for (int64_t row = lo; row < hi && more; ) {
            if (ftk_beyond(c, row)) break;
            int64_t mend = row + RAY_MORSEL_ELEMS;
            if (mend > hi) mend = hi;
            if ((pe = fp_eval_pred_rs(&c->pred, row, mend, bits, &fs))) break;
            for (int64_t r = 0; r < mend - row && more; r++)
                if (bits[r]) more = ftk_push(c, my, &n, row + r);
            row = mend;
        }
    } else {
        for (int64_t mend = hi; mend > lo && more; ) {
            if (ftk_beyond(c, mend - 1)) break;
            int64_t row = mend - RAY_MORSEL_ELEMS;
            if (row < lo) row = lo;
            if ((pe = fp_eval_pred_rs(&c->pred, row, mend, bits, &fs))) break;
            for (int64_t r = mend - row - 1; r >= 0 && more; r--)
                if (bits[r]) more = ftk_push(c, my, &n, row + r);
            mend = row;
        }
    }
    fp_scratch_free(&fs);
    c->rows_n[worker_id] = n;
    if (pe) { ray_scan_fail_note(&c->fail, lo, pe); return; }
    if (n >= k) ftk_publish(c, my[k - 1]);
}

ray_t* ray_fused_take_select(ray_t* tbl,
                             ray_t* where_expr,
                             int64_t k,
                             const int64_t* out_col_syms,
                             const int64_t* out_alias_syms,
                             uint32_t n_out)
{
    if (!tbl || tbl->type != RAY_TABLE || !where_expr || k == 0 || n_out == 0) return NULL;
    if (k == INT64_MIN) return NULL;
    bool from_end = k < 0;
    if (from_end) k = -k;
    if (k > FPK_MAX_K) return NULL;
    int64_t nrows = ray_table_nrows(tbl);
    if (nrows <= 0 || k >= nrows) return NULL;

    for (uint32_t c = 0; c < n_out; c++) {       /* a gate: metadata, no bind */
        ray_col_meta_t om;
        if (!ray_table_col_meta(tbl, out_col_syms[c], &om)) return NULL;
        if (RAY_IS_PARTED(om.type) || om.type == RAY_MAPCOMMON) return NULL;
        if (om.type < RAY_BOOL || om.type > RAY_STR) return NULL;     /* not a vector */
    }

    ftk_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.nrows = nrows;
    ctx.k = k;
    ctx.from_end = from_end;
    atomic_store_explicit(&ctx.cutoff, from_end ? -1 : INT64_MAX, memory_order_relaxed);
    ray_scan_fail_init(&ctx.fail);

    ray_graph_t* g = ray_graph_new(tbl);
    if (!g) return NULL;
    ray_op_t* pred_dag = compile_expr_dag(g, where_expr);
    if (!pred_dag) { ray_graph_free(g); return NULL; }
    ray_t* cerr = NULL;
    if (fp_compile_pred(g, pred_dag, tbl, &ctx.pred, &cerr) != 0) {
        fp_pred_cleanup(&ctx.pred);
        ray_graph_free(g);
        if (!cerr) fpk_count(1);
        return cerr;                     /* NULL: a decline; else the bind failure */
    }
    fpk_count(0);

    ray_pool_t* pool = ray_pool_get();
    uint32_t nw = pool ? ray_pool_total_workers(pool) : 1;
    ray_t* rows_hdr = NULL;
    ray_t* n_hdr    = NULL;
    ctx.rows   = (int64_t*)scratch_alloc(&rows_hdr, (size_t)nw * (size_t)k * sizeof(int64_t));
    ctx.rows_n = (int32_t*)scratch_calloc(&n_hdr, (size_t)nw * sizeof(int32_t));
    if (!ctx.rows || !ctx.rows_n) {
        if (rows_hdr) scratch_free(rows_hdr);
        if (n_hdr) scratch_free(n_hdr);
        fp_pred_cleanup(&ctx.pred);
        ray_graph_free(g);
        return NULL;
    }

    int64_t n_chunks = (nrows + FTK_CHUNK_ROWS - 1) / FTK_CHUNK_ROWS;
    bool par = ray_pool_par_dispatch_ok(pool, n_chunks, 2);
    if (par)
        ray_pool_dispatch_n(pool, ftk_task_fn, &ctx, (uint32_t)n_chunks);
    else
        for (int64_t t = 0; t < n_chunks; t++) ftk_task_fn(&ctx, 0, t, t + 1);
    /* A failed range read (or a cancelled dispatch: skipped tasks noted
     * nothing) is the query's error, never a partial take. */
    ray_t* ferr = ray_scan_fail_finish(&ctx.fail, par ? pool : NULL);
    if (ferr) {
        scratch_free(rows_hdr); scratch_free(n_hdr);
        fp_pred_cleanup(&ctx.pred);
        ray_graph_free(g);
        return ferr;
    }

    /* Merge: each list is in scan order; pick the row nearest the scanned
     * end across lists k times, then present in table order. */
    int64_t out[FPK_MAX_K];
    int32_t out_n = 0;
    ray_t* pos_hdr = NULL;
    int32_t* pos = (int32_t*)scratch_calloc(&pos_hdr, (size_t)nw * sizeof(int32_t));
    if (!pos) {
        scratch_free(rows_hdr); scratch_free(n_hdr);
        fp_pred_cleanup(&ctx.pred);
        ray_graph_free(g);
        return NULL;
    }
    while (out_n < (int32_t)k) {
        int64_t best = -1;
        uint32_t bw = 0;
        for (uint32_t w = 0; w < nw; w++) {
            if (pos[w] >= ctx.rows_n[w]) continue;
            int64_t r = ctx.rows[(size_t)w * (size_t)k + (size_t)pos[w]];
            if (best < 0 || (from_end ? r > best : r < best)) { best = r; bw = w; }
        }
        if (best < 0) break;
        pos[bw]++;
        out[out_n++] = best;
    }
    scratch_free(pos_hdr);
    scratch_free(rows_hdr);
    scratch_free(n_hdr);
    if (from_end) {
        for (int32_t i = 0, j = out_n - 1; i < j; i++, j--) {
            int64_t t = out[i]; out[i] = out[j]; out[j] = t;
        }
    }

    ray_t* result = ray_table_new(n_out);
    if (!result || RAY_IS_ERR(result)) {
        fp_pred_cleanup(&ctx.pred);
        ray_graph_free(g);
        if (result) ray_error_free(result);
        return NULL;                     /* decline: the unfused path runs (as before) */
    }
    ray_t* gerr = fpk_want_out_rows(g, tbl, out_col_syms, n_out, out, out_n);   /* a failed bind or plain request: returned */
    int build_ok = gerr == NULL;
    for (uint32_t c = 0; build_ok && c < n_out; c++) {
        int64_t cs    = out_col_syms[c];
        int64_t alias = out_alias_syms ? out_alias_syms[c] : cs;
        ray_col_src_t* ssrc = ray_graph_bind_col(g, tbl, cs, &gerr);
        if (gerr) { build_ok = 0; break; }
        if (!ssrc) { build_ok = 0; break; }
        ray_t* col = NULL;
        if (ray_col_src_encoded(ssrc)) {
            /* generation 2: the output rows' vectors, decoded by range */
            gerr = ray_col_gather_rows(ssrc, out, out_n, &col);
            if (gerr) { build_ok = 0; break; }
        } else {
            ray_t* src = NULL;
            gerr = ray_col_src_plain(ssrc, &src);   /* ready-only */
            if (gerr) { build_ok = 0; break; }
            col = gather_by_idx(src, out, out_n);
        }
        if (!col || RAY_IS_ERR(col)) { build_ok = 0; break; }
        result = ray_table_add_col(result, alias, col);
        ray_release(col);
    }
    fp_pred_cleanup(&ctx.pred);          /* before the graph: like_dom is borrowed from a bind */
    ray_graph_free(g);
    if (!build_ok) {
        ray_release(result);
        return gerr;                     /* NULL: decline, the unfused path runs (as before) */
    }
    return result;
}
