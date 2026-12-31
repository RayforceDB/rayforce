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

#include "csr.h"
#include "mem/cow.h"
#include "store/col.h"
#include "store/enccol.h"
#include "mem/sys.h"
#include "store/fileio.h"   /* ray_mkdir */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <errno.h>
#include "core/pool.h"

/* Forward declarations */
static void csr_free(ray_csr_t* csr);
static void csr_hold(ray_t** slot, ray_t* v);

/* --------------------------------------------------------------------------
 * CSR construction helpers
 * -------------------------------------------------------------------------- */

/* One (target, row) cell of an adjacency list, for sorting a long list. */
typedef struct {
    int64_t target;
    int64_t row;
} adj_cell_t;

static int cmp_adj_cell(const void* a, const void* b) {
    const adj_cell_t* x = (const adj_cell_t*)a;
    const adj_cell_t* y = (const adj_cell_t*)b;
    if (x->target < y->target) return -1;
    if (x->target > y->target) return 1;
    if (x->row < y->row) return -1;
    if (x->row > y->row) return 1;
    return 0;
}

/* Sort every adjacency list by (target, row).
 *
 * The order is a total one, so a CSR built from the same edges is the same
 * bytes on every platform: parallel edges (equal key AND equal target) are
 * pinned by their original row, which rowmap (and any golden test or MST
 * that consumes it) relies on.  Lists are short in the common case, so an
 * insertion sort serves them; a hub's list past ADJ_INSERTION_MAX is packed
 * into (target, row) cells and qsorted to stay O(d log d). */
#define ADJ_INSERTION_MAX 32

static void csr_sort_adjacency_lists(ray_csr_t* csr) {
    int64_t* offsets = (int64_t*)ray_data(csr->offsets);
    int64_t* targets = (int64_t*)ray_data(csr->targets);
    int64_t* rowmap = csr->rowmap ? (int64_t*)ray_data(csr->rowmap) : NULL;

    adj_cell_t* cells = NULL;
    int64_t cells_cap = 0;

    for (int64_t node = 0; node < csr->n_nodes; node++) {
        int64_t start = offsets[node];
        int64_t end = offsets[node + 1];
        int64_t deg = end - start;
        if (deg <= 1) continue;

        if (deg > ADJ_INSERTION_MAX && rowmap) {
            if (deg > cells_cap) {
                ray_free_raw(cells);
                cells_cap = deg;
                cells = (adj_cell_t*)ray_alloc_raw((size_t)cells_cap * sizeof(adj_cell_t));
                if (!cells) { cells_cap = 0; goto insertion; }  /* OOM: slow path */
            }
            for (int64_t i = 0; i < deg; i++) {
                cells[i].target = targets[start + i];
                cells[i].row = rowmap[start + i];
            }
            qsort(cells, (size_t)deg, sizeof(adj_cell_t), cmp_adj_cell);
            for (int64_t i = 0; i < deg; i++) {
                targets[start + i] = cells[i].target;
                rowmap[start + i] = cells[i].row;
            }
            continue;
        }

insertion:
        for (int64_t i = start + 1; i < end; i++) {
            int64_t key = targets[i];
            int64_t row_key = rowmap ? rowmap[i] : 0;
            int64_t j = i - 1;
            while (j >= start && (targets[j] > key ||
                                  (targets[j] == key && rowmap && rowmap[j] > row_key))) {
                targets[j + 1] = targets[j];
                if (rowmap) rowmap[j + 1] = rowmap[j];
                j--;
            }
            targets[j + 1] = key;
            if (rowmap) rowmap[j + 1] = row_key;
        }
    }
    ray_free_raw(cells);
}

/* Parallel two-level build.  Keys are first partitioned into B contiguous
 * node-range buckets (B ~ CSR_PAR_BUCKETS, each a power-of-two range of
 * nodes), then every bucket is counting-sorted on its own.  Each task has
 * a private histogram row, so no pass touches a shared counter; the only
 * cross-task step is the serial prefix scan over T*B entries.
 *
 * Scratch is (key, val) as int32 when n_nodes fits (the usual case; the
 * scatter is memory-bound and this cuts its traffic by a third) plus the
 * int64 row, so 16 bytes per edge; 24 with int64 keys. */
int64_t ray_csr_par_min_edges = 1 << 20;
#define CSR_PAR_MAX_TASKS  8           /* memory-bound: 4-8 tasks is the knee on a 32-thread box */
#define CSR_PAR_BUCKETS    256

typedef struct {
    const int64_t* keys;      /* NULL: key = row index */
    const int64_t* vals;
    int64_t   n_edges, n_nodes;
    int64_t   n_vals;         /* a kept edge's value lies in [0, n_vals) */
    int       T, B, shift;
    bool      narrow;         /* int32 scratch */
    int64_t*  hist;           /* [T * B]: counts, then cursors */
    int64_t*  bstart;         /* [B + 1]: bucket edge ranges in scratch */
    void*     skeys; void* svals;   /* int32 or int64, n_edges each */
    int64_t*  srow;           /* n_edges */
    int64_t*  off;  int64_t* tgt;  int64_t* rmap;   /* final CSR arrays */
    int64_t*  pos;            /* [n_nodes] cursors (per-bucket private) */
} csr_par_t;

static inline int64_t csr_par_key(const csr_par_t* c, int64_t i) {
    return c->keys ? c->keys[i] : i;
}

/* An edge is kept when both its key and its value are node ids. */
static inline bool csr_par_keep(const csr_par_t* c, int64_t i, int64_t k) {
    int64_t v = c->vals[i];
    return k >= 0 && k < c->n_nodes && v >= 0 && v < c->n_vals;
}

static void csr_par_task_range(const csr_par_t* c, uint32_t t,
                               int64_t* lo, int64_t* hi) {
    *lo = c->n_edges * (int64_t)t / c->T;
    *hi = c->n_edges * (int64_t)(t + 1) / c->T;
}

/* Phase 1: per-task bucket histogram. */
static void csr_par_hist_fn(void* ctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    csr_par_t* c = (csr_par_t*)ctx;
    uint32_t t = (uint32_t)start;
    int64_t lo, hi; csr_par_task_range(c, t, &lo, &hi);
    int64_t* h = c->hist + (size_t)t * c->B;
    for (int64_t i = lo; i < hi; i++) {
        int64_t k = csr_par_key(c, i);
        if (!csr_par_keep(c, i, k)) continue;
        h[k >> c->shift]++;
    }
}

/* Phase 2: per-task scatter into bucket-ordered scratch. */
static void csr_par_scatter_fn(void* ctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    csr_par_t* c = (csr_par_t*)ctx;
    uint32_t t = (uint32_t)start;
    int64_t lo, hi; csr_par_task_range(c, t, &lo, &hi);
    int64_t* cur = c->hist + (size_t)t * c->B;
    if (c->narrow) {
        int32_t* sk = (int32_t*)c->skeys; int32_t* sv = (int32_t*)c->svals;
        for (int64_t i = lo; i < hi; i++) {
            int64_t k = csr_par_key(c, i);
            if (!csr_par_keep(c, i, k)) continue;
            int64_t p = cur[k >> c->shift]++;
            sk[p] = (int32_t)k; sv[p] = (int32_t)c->vals[i]; c->srow[p] = i;
        }
    } else {
        int64_t* sk = (int64_t*)c->skeys; int64_t* sv = (int64_t*)c->svals;
        for (int64_t i = lo; i < hi; i++) {
            int64_t k = csr_par_key(c, i);
            if (!csr_par_keep(c, i, k)) continue;
            int64_t p = cur[k >> c->shift]++;
            sk[p] = k; sv[p] = c->vals[i]; c->srow[p] = i;
        }
    }
}

/* Phase 3: one task per bucket — counting sort of that bucket's node
 * range.  off[v] for v in the range and the bucket's edge span of tgt/rmap
 * are written by this task only. */
static void csr_par_bucket_fn(void* ctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    csr_par_t* c = (csr_par_t*)ctx;
    int b = (int)start;
    int64_t nlo = (int64_t)b << c->shift, nhi = (int64_t)(b + 1) << c->shift;
    if (nhi > c->n_nodes) nhi = c->n_nodes;
    if (nlo >= nhi) return;
    int64_t elo = c->bstart[b], ehi = c->bstart[b + 1];
    for (int64_t v = nlo; v < nhi; v++) c->pos[v] = 0;
    if (c->narrow) {
        const int32_t* sk = (const int32_t*)c->skeys;
        for (int64_t i = elo; i < ehi; i++) c->pos[sk[i]]++;
    } else {
        const int64_t* sk = (const int64_t*)c->skeys;
        for (int64_t i = elo; i < ehi; i++) c->pos[sk[i]]++;
    }
    int64_t run = elo;
    for (int64_t v = nlo; v < nhi; v++) {
        int64_t d = c->pos[v]; c->off[v] = run; c->pos[v] = run; run += d;
    }
    if (c->narrow) {
        const int32_t* sk = (const int32_t*)c->skeys;
        const int32_t* sv = (const int32_t*)c->svals;
        for (int64_t i = elo; i < ehi; i++) {
            int64_t p = c->pos[sk[i]]++;
            c->tgt[p] = sv[i]; c->rmap[p] = c->srow[i];
        }
    } else {
        const int64_t* sk = (const int64_t*)c->skeys;
        const int64_t* sv = (const int64_t*)c->svals;
        for (int64_t i = elo; i < ehi; i++) {
            int64_t p = c->pos[sk[i]]++;
            c->tgt[p] = sv[i]; c->rmap[p] = c->srow[i];
        }
    }
}

/* A cancelled dispatch skips the tasks that have not started and returns
 * normally (pool.h, ORDER CONTRACT); every pass here needs all of its
 * tasks, so after each one the build asks and gives up on a cancel. */
static inline bool csr_par_cancelled(ray_pool_t* pool) {
    if (ray_interrupted()) return true;
    return atomic_load_explicit(&pool->cancelled, memory_order_relaxed);
}

static void csr_par_drop(ray_t** v) {
    if (*v) { if (RAY_IS_ERR(*v)) ray_error_free(*v); else ray_release(*v); }
    *v = NULL;
}

/* Count valid edges and fill out->offsets/targets/rowmap in parallel.
 * Returns 1 when out is built, 0 when the pool should not be used or
 * scratch cannot be had (nothing is left in out; the caller builds
 * serially), -1 when a cancel interrupted a pass (nothing is left in out;
 * the caller reports RAY_ERR_CANCEL rather than hand back a CSR whose
 * skipped tasks never wrote their slots). */
static int csr_build_parallel(const int64_t* keys, const int64_t* vals,
                              int64_t n_edges, int64_t n_nodes, int64_t n_vals,
                              ray_csr_t* out) {
    ray_pool_t* pool = ray_pool_get();
    if (!ray_pool_par_dispatch_ok(pool, n_edges, ray_csr_par_min_edges) ||
        n_nodes < 2)
        return 0;
    int T = (int)ray_pool_total_workers(pool);
    if (T > CSR_PAR_MAX_TASKS) T = CSR_PAR_MAX_TASKS;
    int shift = 0;
    while (((n_nodes - 1) >> shift) >= CSR_PAR_BUCKETS) shift++;
    int B = (int)(((n_nodes - 1) >> shift) + 1);
    csr_par_t c = { .keys = keys, .vals = vals, .n_edges = n_edges,
                    .n_nodes = n_nodes, .n_vals = n_vals,
                    .T = T, .B = B, .shift = shift };
    c.hist   = ray_calloc_raw((size_t)T * B * sizeof(int64_t));
    c.bstart = ray_alloc_raw((size_t)(B + 1) * sizeof(int64_t));
    c.srow   = ray_alloc_raw((size_t)n_edges * sizeof(int64_t));
    c.pos    = ray_alloc_raw((size_t)n_nodes * sizeof(int64_t));
    bool ok = c.hist && c.bstart && c.srow && c.pos;
    bool cancelled = false;

    if (ok) {
        ray_pool_dispatch_n(pool, csr_par_hist_fn, &c, (uint32_t)T);
        cancelled = csr_par_cancelled(pool);
    }
    if (ok && !cancelled) {
        /* Every kept key lies in [0, n_nodes) and every kept value in
         * [0, n_vals): the narrow scratch holds both when they fit. */
        bool narrow = n_nodes <= INT32_MAX && n_vals <= INT32_MAX;
        c.narrow = narrow;
        size_t cell = narrow ? sizeof(int32_t) : sizeof(int64_t);
        c.skeys = ray_alloc_raw((size_t)n_edges * cell);
        c.svals = ray_alloc_raw((size_t)n_edges * cell);
        ok = c.skeys && c.svals;
    }
    if (ok && !cancelled) {
        int64_t run = 0;
        for (int b = 0; b < B; b++) {
            c.bstart[b] = run;
            for (int t = 0; t < T; t++) {
                int64_t* h = c.hist + (size_t)t * B + b;
                int64_t d = *h; *h = run; run += d;
            }
        }
        c.bstart[B] = run;
        int64_t valid_edges = run;
        out->n_edges = valid_edges;

        out->offsets = ray_vec_new(RAY_I64, n_nodes + 1);
        out->targets = ray_vec_new(RAY_I64, valid_edges > 0 ? valid_edges : 1);
        out->rowmap  = ray_vec_new(RAY_I64, valid_edges > 0 ? valid_edges : 1);
        ok = out->offsets && !RAY_IS_ERR(out->offsets) &&
             out->targets && !RAY_IS_ERR(out->targets) &&
             out->rowmap  && !RAY_IS_ERR(out->rowmap);
        if (ok) {
            out->offsets->len = n_nodes + 1;
            out->targets->len = valid_edges;
            out->rowmap->len  = valid_edges;
            c.off  = (int64_t*)ray_data(out->offsets);
            c.tgt  = (int64_t*)ray_data(out->targets);
            c.rmap = (int64_t*)ray_data(out->rowmap);
            c.off[n_nodes] = valid_edges;
            ray_pool_dispatch_n(pool, csr_par_scatter_fn, &c, (uint32_t)T);
            cancelled = csr_par_cancelled(pool);
            if (!cancelled) {
                ray_pool_dispatch_n(pool, csr_par_bucket_fn, &c, (uint32_t)B);
                cancelled = csr_par_cancelled(pool);
            }
        }
        if (!ok || cancelled) {
            /* ray_vec_new hands back an error object on OOM, and
             * ray_release is a no-op on those: free them as errors. */
            csr_par_drop(&out->offsets);
            csr_par_drop(&out->targets);
            csr_par_drop(&out->rowmap);
            out->n_edges = 0;
        }
    }
    ray_free_raw(c.hist);  ray_free_raw(c.bstart);
    ray_free_raw(c.skeys); ray_free_raw(c.svals);
    ray_free_raw(c.srow);  ray_free_raw(c.pos);
    if (cancelled) return -1;
    return ok ? 1 : 0;
}

/* The arrays are filled: sort the lists, and note that the rowmap holds
 * indices of the n_edges input rows only. */
static void csr_built(ray_csr_t* out, int64_t n_edges, bool sort_targets) {
    csr_sort_adjacency_lists(out);
    out->sorted = sort_targets;
    out->row_end = n_edges;
    csr_hold(&out->rows_ok, out->rowmap);
}

/* Build one CSR direction straight from the edge columns by counting sort:
 * degree count, prefix sum, scatter in row order, then sort each list.
 *
 * keys[i] is the list an edge belongs to and vals[i] its target; a NULL
 * keys means key = i (an FK column: every row of the source table is one
 * node with one outgoing edge).  An edge whose key falls outside
 * [0, n_nodes) or whose val falls outside [0, n_vals) (the node count of
 * the other direction) is dropped, so that every stored target is a node
 * id the algorithms can index with; a null (a negative sentinel) is
 * dropped the same way.  Both directions of a relation drop the same rows.
 *
 * The lists come out sorted by (target, row), the one order a build from
 * these edges has ever had, so `sort_targets` only records that fact.
 *
 * The offsets take (n_nodes + 1) * 8 bytes, which no machine can hold
 * past INT64_MAX / 8 - 1 nodes: refuse such a count as oom here, once,
 * so that neither path computes n_nodes + 1 or n_nodes * 8 with signed
 * overflow or size_t wraparound. */
static ray_err_t csr_build_direct(const int64_t* keys, const int64_t* vals,
                                  int64_t n_edges, int64_t n_nodes,
                                  int64_t n_vals,
                                  bool sort_targets, ray_csr_t* out) {
    if (n_nodes > INT64_MAX / (int64_t)sizeof(int64_t) - 1) return RAY_ERR_OOM;
    out->n_nodes = n_nodes;
    out->props = NULL;

    int par = csr_build_parallel(keys, vals, n_edges, n_nodes, n_vals, out);
    if (par < 0) return RAY_ERR_CANCEL;
    if (par > 0) {
        csr_built(out, n_edges, sort_targets);
        return RAY_OK;
    }

    /* Offsets (n_nodes + 1), zeroed: off[k + 1] accumulates the degree of k. */
    out->offsets = ray_vec_new(RAY_I64, n_nodes + 1);
    if (!out->offsets || RAY_IS_ERR(out->offsets)) { ray_error_free(out->offsets); out->offsets = NULL; return RAY_ERR_OOM; }
    out->offsets->len = n_nodes + 1;
    int64_t* off = (int64_t*)ray_data(out->offsets);
    memset(off, 0, (size_t)(n_nodes + 1) * sizeof(int64_t));
    int64_t valid_edges = 0;
    for (int64_t i = 0; i < n_edges; i++) {
        int64_t key = keys ? keys[i] : i;
        if (key >= 0 && key < n_nodes && vals[i] >= 0 && vals[i] < n_vals) { off[key + 1]++; valid_edges++; }
    }
    out->n_edges = valid_edges;

    for (int64_t i = 1; i <= n_nodes; i++)
        off[i] += off[i - 1];

    out->targets = ray_vec_new(RAY_I64, valid_edges > 0 ? valid_edges : 1);
    if (!out->targets || RAY_IS_ERR(out->targets)) {
        ray_error_free(out->targets); out->targets = NULL;
        ray_release(out->offsets); out->offsets = NULL;
        return RAY_ERR_OOM;
    }
    out->targets->len = valid_edges;
    int64_t* tgt = (int64_t*)ray_data(out->targets);

    out->rowmap = ray_vec_new(RAY_I64, valid_edges > 0 ? valid_edges : 1);
    if (!out->rowmap || RAY_IS_ERR(out->rowmap)) {
        ray_error_free(out->rowmap); out->rowmap = NULL;
        ray_release(out->offsets); out->offsets = NULL;
        ray_release(out->targets); out->targets = NULL;
        return RAY_ERR_OOM;
    }
    out->rowmap->len = valid_edges;
    int64_t* rmap = (int64_t*)ray_data(out->rowmap);

    /* Scatter: pos[k] is the next free slot of list k. */
    ray_t* pos_hdr = ray_alloc((size_t)(n_nodes > 0 ? n_nodes : 1) * sizeof(int64_t));
    if (!pos_hdr) {
        ray_release(out->offsets); out->offsets = NULL;
        ray_release(out->targets); out->targets = NULL;
        ray_release(out->rowmap); out->rowmap = NULL;
        return RAY_ERR_OOM;
    }
    int64_t* pos = (int64_t*)ray_data(pos_hdr);
    if (n_nodes > 0)
        memcpy(pos, off, (size_t)n_nodes * sizeof(int64_t));

    for (int64_t i = 0; i < n_edges; i++) {
        int64_t key = keys ? keys[i] : i;
        if (key >= 0 && key < n_nodes && vals[i] >= 0 && vals[i] < n_vals) {
            int64_t p = pos[key]++;
            tgt[p] = vals[i];
            rmap[p] = i;
        }
    }
    ray_free(pos_hdr);

    csr_built(out, n_edges, sort_targets);
    return RAY_OK;
}

/* --------------------------------------------------------------------------
 * ray_rel_from_edges — build from explicit edge table
 * -------------------------------------------------------------------------- */

ray_rel_t* ray_rel_from_edges(ray_t* edge_table,
                             const char* src_col, const char* dst_col,
                             int64_t n_src_nodes, int64_t n_dst_nodes,
                             bool sort_targets) {
    if (!edge_table || RAY_IS_ERR(edge_table) || edge_table->type != RAY_TABLE)
        return NULL;

    int64_t src_sym = ray_sym_intern(src_col, strlen(src_col));
    int64_t dst_sym = ray_sym_intern(dst_col, strlen(dst_col));
    if (src_sym < 0 || dst_sym < 0) return NULL;  /* sym intern OOM */

    /* Known gap: the signature has no error channel, so a column that cannot
     * materialize declines with NULL and the error message is dropped. */
    ray_t* src_vec = ray_table_col(edge_table, src_sym);
    ray_t* dst_vec = ray_table_col(edge_table, dst_sym);
    if ((src_vec && RAY_IS_ERR(src_vec)) || (dst_vec && RAY_IS_ERR(dst_vec))) {
        if (src_vec && RAY_IS_ERR(src_vec)) ray_error_free(src_vec);
        if (dst_vec && RAY_IS_ERR(dst_vec)) ray_error_free(dst_vec);
        return NULL;
    }
    if (!src_vec || !dst_vec) return NULL;
    if (src_vec->type != RAY_I64 || dst_vec->type != RAY_I64) return NULL;

    int64_t n_edges = src_vec->len;
    if (n_edges != dst_vec->len) return NULL;
    if (n_src_nodes < 0 || n_dst_nodes < 0) return NULL;

    const int64_t* src_data = (const int64_t*)ray_data(src_vec);
    const int64_t* dst_data = (const int64_t*)ray_data(dst_vec);

    ray_rel_t* rel = (ray_rel_t*)ray_sys_alloc(sizeof(ray_rel_t));
    if (!rel) return NULL;
    memset(rel, 0, sizeof(ray_rel_t));
    rel->name_sym = -1;

    /* Forward CSR: lists keyed by src, targets are dst. */
    ray_err_t err = csr_build_direct(src_data, dst_data, n_edges, n_src_nodes,
                                     n_dst_nodes, sort_targets, &rel->fwd);
    if (err != RAY_OK) {
        ray_sys_free(rel);
        return NULL;
    }

    /* Reverse CSR: lists keyed by dst, targets are src. */
    err = csr_build_direct(dst_data, src_data, n_edges, n_dst_nodes,
                           n_src_nodes, sort_targets, &rel->rev);
    if (err != RAY_OK) {
        csr_free(&rel->fwd);
        ray_sys_free(rel);
        return NULL;
    }

    return rel;
}

/* --------------------------------------------------------------------------
 * ray_rel_build — build from FK column in source table
 * -------------------------------------------------------------------------- */

ray_rel_t* ray_rel_build(ray_t* from_table, const char* fk_col,
                         int64_t n_target_nodes, bool sort_targets) {
    if (!from_table || RAY_IS_ERR(from_table) || from_table->type != RAY_TABLE)
        return NULL;

    int64_t fk_sym = ray_sym_intern(fk_col, strlen(fk_col));
    /* Known gap: a column that cannot materialize declines with NULL and the
     * error message is dropped (no error channel in the signature). */
    ray_t* fk_vec = ray_table_col(from_table, fk_sym);
    if (fk_vec && RAY_IS_ERR(fk_vec)) { ray_error_free(fk_vec); return NULL; }
    if (!fk_vec || fk_vec->type != RAY_I64) return NULL;
    if (n_target_nodes < 0) return NULL;

    int64_t n_edges = fk_vec->len;
    int64_t n_src_nodes = ray_table_nrows(from_table);

    const int64_t* fk_data = (const int64_t*)ray_data(fk_vec);

    ray_rel_t* rel = (ray_rel_t*)ray_sys_alloc(sizeof(ray_rel_t));
    if (!rel) return NULL;
    memset(rel, 0, sizeof(ray_rel_t));
    rel->name_sym = -1;

    /* Forward CSR: row i is node i with the single edge i -> fk[i]. */
    ray_err_t err = csr_build_direct(NULL, fk_data, n_edges, n_src_nodes,
                                     n_target_nodes, sort_targets, &rel->fwd);
    if (err != RAY_OK) {
        ray_sys_free(rel);
        return NULL;
    }

    /* Reverse CSR: lists keyed by fk value, targets are the row indices. */
    ray_t* rows_hdr = ray_alloc((size_t)(n_edges > 0 ? n_edges : 1) * sizeof(int64_t));
    if (!rows_hdr) {
        csr_free(&rel->fwd);
        ray_sys_free(rel);
        return NULL;
    }
    int64_t* rows = (int64_t*)ray_data(rows_hdr);
    for (int64_t i = 0; i < n_edges; i++) rows[i] = i;
    err = csr_build_direct(fk_data, rows, n_edges, n_target_nodes,
                           n_src_nodes, sort_targets, &rel->rev);
    ray_free(rows_hdr);
    if (err != RAY_OK) {
        csr_free(&rel->fwd);
        ray_sys_free(rel);
        return NULL;
    }

    return rel;
}

/* --------------------------------------------------------------------------
 * CSR free
 * -------------------------------------------------------------------------- */

/* Does a reference to v keep others from writing its cells? */
static bool csr_ref_freezes(const ray_t* v) {
    if (v->attrs & RAY_ATTR_SLICE) v = v->slice_parent;
    return v->mmod != 2 && !(v->attrs & RAY_ATTR_ARENA);
}

static void csr_hold(ray_t** slot, ray_t* v) {
    ray_retain(v);
    ray_release(*slot);
    *slot = v;
}

void ray_csr_set_weights_ok(ray_csr_t* csr, ray_t* col) {
    if (ray_rc_sync || !csr_ref_freezes(col) || !csr_ref_freezes(csr->rowmap)) return;
    if (csr->rows_ok != csr->rowmap) {
        csr_hold(&csr->rows_ok, csr->rowmap);
        csr->row_end = 0;   /* they fit this column, maybe not another */
    }
    csr_hold(&csr->weights_ok, col);
}

static void csr_free(ray_csr_t* csr) {
    csr_hold(&csr->weights_ok, NULL);
    csr_hold(&csr->rows_ok, NULL);
    if (csr->offsets) ray_release(csr->offsets);
    if (csr->targets) ray_release(csr->targets);
    if (csr->rowmap) ray_release(csr->rowmap);
    if (csr->props) ray_release(csr->props);
    csr->offsets = NULL;
    csr->targets = NULL;
    csr->rowmap = NULL;
    csr->props = NULL;
}

void ray_rel_set_props(ray_rel_t* rel, ray_t* props) {
    if (!rel || !props) return;
    /* Retain twice: fwd.props and rev.props both alias the same pointer,
     * and csr_free() releases each independently. */
    ray_retain(props);
    ray_retain(props);
    csr_hold(&rel->fwd.weights_ok, NULL);   /* the new props are not checked */
    if (rel->fwd.props) ray_release(rel->fwd.props);
    if (rel->rev.props) ray_release(rel->rev.props);
    rel->fwd.props = props;
    rel->rev.props = props;
}

void ray_rel_free(ray_rel_t* rel) {
    if (!rel) return;
    csr_free(&rel->fwd);
    csr_free(&rel->rev);
    ray_sys_free(rel);
}

/* --- Public CSR neighbor access ------------------------------------------- */

const int64_t* ray_rel_neighbors(ray_rel_t* rel, int64_t node,
                                 uint8_t direction, int64_t* out_count) {
    if (!rel) { if (out_count) *out_count = 0; return NULL; }
    ray_csr_t* csr = (direction == 1) ? &rel->rev : &rel->fwd;
    return ray_csr_neighbors(csr, node, out_count);
}

int64_t ray_rel_n_nodes(ray_rel_t* rel, uint8_t direction) {
    if (!rel) return 0;
    ray_csr_t* csr = (direction == 1) ? &rel->rev : &rel->fwd;
    return csr->n_nodes;
}

/* --------------------------------------------------------------------------
 * CSR persistence — save/load/mmap using existing column file format
 * -------------------------------------------------------------------------- */


static ray_err_t csr_save(ray_csr_t* csr, const char* dir, const char* prefix) {
    char path[1024];
    int len;

    len = snprintf(path, sizeof(path), "%s/%s_offsets", dir, prefix);
    if (len < 0 || (size_t)len >= sizeof(path)) return RAY_ERR_IO;
    ray_err_t err = ray_col_save(csr->offsets, path);
    if (err != RAY_OK) return err;

    len = snprintf(path, sizeof(path), "%s/%s_targets", dir, prefix);
    if (len < 0 || (size_t)len >= sizeof(path)) return RAY_ERR_IO;
    err = ray_col_save(csr->targets, path);
    if (err != RAY_OK) return err;

    if (csr->rowmap) {
        len = snprintf(path, sizeof(path), "%s/%s_rowmap", dir, prefix);
        if (len < 0 || (size_t)len >= sizeof(path)) return RAY_ERR_IO;
        err = ray_col_save(csr->rowmap, path);
        if (err != RAY_OK) return err;
    }

    return RAY_OK;
}

/* The CSR files are plain vectors.  The mapping loader refuses an encoded
 * (generation-2) column; the copying loader materializes it into a plain
 * vector.  RAY_OK with *out set; RAY_ERR_NYI for an encoded file mapped
 * (the optional ones included: only a missing file is "absent");
 * RAY_ERR_IO for anything else. */
static ray_err_t csr_col(const char* path, bool use_mmap, ray_t** out) {
    *out = NULL;
    ray_t* c = use_mmap ? ray_col_mmap(path) : ray_col_load(path);
    if (c && !RAY_IS_ERR(c) && c->type == RAY_ENCCOL) { ray_release(c); return RAY_ERR_NYI; }
    if (c && RAY_IS_ERR(c)) {
        /* a nyi on a generation-2 file (e.g. a big-endian host) */
        bool enc = false;
        if (strcmp(ray_err_code(c), "nyi") == 0) {
            FILE* f = fopen(path, "rb");
            uint8_t h[32];
            if (f) { enc = fread(h, 1, 32, f) == 32 && ray_col_gen_of(h) == 2; fclose(f); }
        }
        ray_error_free(c);
        return enc ? RAY_ERR_NYI : RAY_ERR_IO;
    }
    if (!c) return RAY_ERR_IO;
    *out = c;
    return RAY_OK;
}

static ray_err_t csr_load_impl(ray_csr_t* csr, const char* dir, const char* prefix,
                                bool use_mmap) {
    char path[1024];
    int len;

    len = snprintf(path, sizeof(path), "%s/%s_offsets", dir, prefix);
    if (len < 0 || (size_t)len >= sizeof(path)) return RAY_ERR_IO;
    ray_err_t ce = csr_col(path, use_mmap, &csr->offsets);
    if (ce != RAY_OK) return ce;

    len = snprintf(path, sizeof(path), "%s/%s_targets", dir, prefix);
    if (len < 0 || (size_t)len >= sizeof(path)) return RAY_ERR_IO;
    ce = csr_col(path, use_mmap, &csr->targets);
    if (ce != RAY_OK) {
        ray_release(csr->offsets); csr->offsets = NULL;
        return ce;
    }

    len = snprintf(path, sizeof(path), "%s/%s_rowmap", dir, prefix);
    if (len < 0 || (size_t)len >= sizeof(path)) return RAY_ERR_IO;
    ce = csr_col(path, use_mmap, &csr->rowmap);
    if (ce == RAY_ERR_NYI) {
        ray_release(csr->offsets); csr->offsets = NULL;
        ray_release(csr->targets); csr->targets = NULL;
        return ce;
    }
    /* rowmap is optional — a missing or unreadable file is absent */

    if (csr->offsets->len < 1) {
        ray_release(csr->offsets); csr->offsets = NULL;
        ray_release(csr->targets); csr->targets = NULL;
        if (csr->rowmap) { ray_release(csr->rowmap); csr->rowmap = NULL; }
        return RAY_ERR_IO;
    }
    csr->n_nodes = csr->offsets->len - 1;
    csr->n_edges = csr->targets->len;

    /* Consistency: offsets[n_nodes] must equal targets->len */
    int64_t* off_data = (int64_t*)ray_data(csr->offsets);
    if (off_data[csr->n_nodes] != csr->n_edges) {
        ray_release(csr->offsets); csr->offsets = NULL;
        ray_release(csr->targets); csr->targets = NULL;
        if (csr->rowmap) { ray_release(csr->rowmap); csr->rowmap = NULL; }
        return RAY_ERR_IO;
    }

    /* Validate offset monotonicity: offsets[i] <= offsets[i+1] */
    for (int64_t i = 0; i < csr->n_nodes; i++) {
        if (off_data[i] < 0 || off_data[i] > off_data[i + 1]) {
            ray_release(csr->offsets); csr->offsets = NULL;
            ray_release(csr->targets); csr->targets = NULL;
            if (csr->rowmap) { ray_release(csr->rowmap); csr->rowmap = NULL; }
            return RAY_ERR_IO;  /* corrupt: non-monotonic offsets */
        }
    }

    csr->sorted = false;  /* caller sets if known */
    csr->props = NULL;

    return RAY_OK;
}

ray_err_t ray_rel_save(ray_rel_t* rel, const char* dir) {
    if (!rel || !dir) return RAY_ERR_IO;

    /* Create directory */
    if (ray_mkdir(dir) != RAY_OK) return RAY_ERR_IO;

    ray_err_t err = csr_save(&rel->fwd, dir, "fwd");
    if (err != RAY_OK) return err;

    err = csr_save(&rel->rev, dir, "rev");
    if (err != RAY_OK) return err;

    /* Save metadata (from_table, to_table, name_sym, sorted flags) */
    char path[1024];
    int len = snprintf(path, sizeof(path), "%s/meta", dir);
    if (len < 0 || (size_t)len >= sizeof(path)) return RAY_ERR_IO;

    /* Pack metadata into an I64 vector: [from_table, to_table, name_sym, fwd_sorted, rev_sorted] */
    int64_t meta_data[5];
    meta_data[0] = (int64_t)rel->from_table;
    meta_data[1] = (int64_t)rel->to_table;
    meta_data[2] = rel->name_sym;
    meta_data[3] = rel->fwd.sorted ? 1 : 0;
    meta_data[4] = rel->rev.sorted ? 1 : 0;
    ray_t* meta_vec = ray_vec_from_raw(RAY_I64, meta_data, 5);
    if (!meta_vec || RAY_IS_ERR(meta_vec)) { ray_error_free(meta_vec); return RAY_ERR_OOM; }   /* its error, owned here */
    err = ray_col_save(meta_vec, path);
    ray_release(meta_vec);

    return err;
}

/* Every target of one direction is a node of the other: the algorithms
 * index per-node arrays with them.  A saved CSR that breaks this (a corrupt
 * file, or one written before the build dropped such edges) is refused. */
static bool csr_targets_in(const ray_csr_t* csr, int64_t n_other) {
    if (csr->targets->type != RAY_I64) return false;
    const int64_t* tgt = (const int64_t*)ray_data(csr->targets);
    for (int64_t i = 0; i < csr->n_edges; i++)
        if (tgt[i] < 0 || tgt[i] >= n_other) return false;
    return true;
}

static ray_rel_t* rel_load_impl(const char* dir, bool use_mmap) {
    if (!dir) return NULL;

    ray_rel_t* rel = (ray_rel_t*)ray_sys_alloc(sizeof(ray_rel_t));
    if (!rel) return NULL;
    memset(rel, 0, sizeof(ray_rel_t));

    ray_err_t err = csr_load_impl(&rel->fwd, dir, "fwd", use_mmap);
    if (err != RAY_OK) { ray_sys_free(rel); return NULL; }

    err = csr_load_impl(&rel->rev, dir, "rev", use_mmap);
    if (err != RAY_OK) {
        csr_free(&rel->fwd);
        ray_sys_free(rel);
        return NULL;
    }

    if (!csr_targets_in(&rel->fwd, rel->rev.n_nodes) ||
        !csr_targets_in(&rel->rev, rel->fwd.n_nodes)) {
        csr_free(&rel->fwd); csr_free(&rel->rev);
        ray_sys_free(rel);
        return NULL;
    }

    /* Load metadata */
    char path[1024];
    int len = snprintf(path, sizeof(path), "%s/meta", dir);
    if (len >= 0 && (size_t)len < sizeof(path)) {
        ray_t* meta = NULL;
        if (csr_col(path, use_mmap, &meta) == RAY_ERR_NYI) {
            csr_free(&rel->fwd); csr_free(&rel->rev);
            ray_sys_free(rel);
            return NULL;
        }
        if (meta && meta->len >= 5) {
            int64_t* md = (int64_t*)ray_data(meta);
            rel->from_table = (uint16_t)md[0];
            rel->to_table = (uint16_t)md[1];
            rel->name_sym = md[2];
            rel->fwd.sorted = md[3] != 0;
            rel->rev.sorted = md[4] != 0;
            ray_release(meta);
        } else if (meta) {
            ray_release(meta);
        }
    }

    return rel;
}

ray_rel_t* ray_rel_load(const char* dir) {
    return rel_load_impl(dir, false);
}

ray_rel_t* ray_rel_mmap(const char* dir) {
    return rel_load_impl(dir, true);
}
