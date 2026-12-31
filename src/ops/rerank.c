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
 * Rerank executors: combine a filtered source table with a top-K
 * nearest-neighbour step (index-backed ANN or brute-force KNN) in
 * one DAG op.  Used by `select ... where <p> nearest (ann|knn ...) take k`.
 */

#include "ops/internal.h"
#include "table/table.h"
#include "ops/rowsel.h"
#include "lang/format.h"
#include "lang/eval.h"
#include "store/hnsw.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 *  Helpers
 * ========================================================================== */

static bool rr_is_numeric(ray_t* v) {
    if (!v || !ray_is_vec(v)) return false;
    return v->type == RAY_F32 || v->type == RAY_F64
        || v->type == RAY_I32 || v->type == RAY_I64;
}

/* Build an empty-rows clone of the source schema plus a trailing _dist
 * column (F64, len=0).  Used for both the "source is empty" and "filter
 * rejected everything" cases so callers always get a stable 4-column
 * table shape. */
static ray_t* empty_result_with_dist(ray_t* src) {
    int64_t ncols = ray_table_ncols(src);
    ray_t* out = ray_table_new(ncols + 1);
    if (!out || RAY_IS_ERR(out)) return NULL;
    for (int64_t c = 0; c < ncols; c++) {
        ray_col_meta_t sm;
        if (!ray_table_col_meta_idx(src, c, &sm)) continue;
        int8_t ct = RAY_IS_PARTED(sm.type)
                  ? (int8_t)RAY_PARTED_BASETYPE(sm.type) : sm.type;
        ray_t* nc = (ct == RAY_LIST) ? ray_list_new(0) : ray_vec_new(ct, 0);
        if (!nc || RAY_IS_ERR(nc)) { ray_release(out); return NULL; }
        nc->len = 0;
        out = ray_table_add_col(out, ray_table_col_name(src, c), nc);
        ray_release(nc);
        if (RAY_IS_ERR(out)) return NULL;
    }
    ray_t* dv = ray_vec_new(RAY_F64, 0);
    if (!dv || RAY_IS_ERR(dv)) { ray_release(out); return NULL; }
    dv->len = 0;
    out = ray_table_add_col(out, sym_intern_safe("_dist", 5), dv);
    ray_release(dv);
    return out;
}

/* Gather k rows from `tbl` at dense `rowids[]`, appending a `_dist` F64
 * column with the parallel distances. Both searches put missing distances
 * last, so the last tells whether the column has nulls.  Caller owns the returned table.
 * Returns NULL on OOM, or an error object (unsupported column, a column that
 * fails to load). */
static ray_t* gather_rows_with_dist(ray_t* tbl,
                                     const int64_t* rowids, const double* dists,
                                     int64_t k) {
    int64_t ncols = ray_table_ncols(tbl);
    ray_t* result = ray_table_new(ncols + 1);
    if (!result || RAY_IS_ERR(result)) return NULL;

    for (int64_t c = 0; c < ncols; c++) {
        ray_t* src_col = ray_table_col_idx(tbl, c);
        if (src_col && RAY_IS_ERR(src_col)) { ray_release(result); return src_col; }
        if (!src_col) { ray_release(result); return NULL; }

        /* PARTED columns carry ray_t** segment pointers in their data
         * region, not raw element bytes — the byte-wise gather below
         * would read pointer values as column data.  Reject with a clear
         * error rather than produce garbage; PARTED support is future work. */
        if (RAY_IS_PARTED(src_col->type)) {
            ray_release(result);
            return ray_error("nyi",
                "nearest: PARTED columns not supported in result projection");
        }

        int8_t ct = src_col->type;

        /* Allocate the destination column with the right shape.  col_vec_new
         * handles SYM width preservation; LIST uses its own constructor. */
        ray_t* new_col = (ct == RAY_LIST) ? ray_list_new(k) : col_vec_new(src_col, k);
        if (!new_col || RAY_IS_ERR(new_col)) { ray_release(result); return NULL; }
        new_col->len = k;

        if (ct == RAY_LIST) {
            ray_t** d = (ray_t**)ray_data(new_col);
            ray_t** s = (ray_t**)ray_data(src_col);
            for (int64_t i = 0; i < k; i++) {
                d[i] = s[rowids[i]];
                if (d[i]) ray_retain(d[i]);
            }
        } else {
            /* All fixed-width types (including SYM at any width, RAY_STR's
             * 16-byte inline cells, DATE/TIME/TIMESTAMP, GUID) go through
             * byte-wise memcpy driven by the column's element size.
             * Mirrors sel_compact's gather convention. */
            uint8_t esz = col_esz(src_col);
            char* dst = (char*)ray_data(new_col);
            const char* src = (const char*)ray_data(src_col);
            for (int64_t i = 0; i < k; i++)
                memcpy(dst + i * esz, src + rowids[i] * esz, esz);

            /* RAY_STR: share the source pool (inline bytes reference
             * pooled long-string data). */
            if (ct == RAY_STR) col_propagate_str_pool(new_col, src_col);

            /* RAY_SYM: the byte-wise gather copied raw cell ids — the
             * output must resolve over the source column's dictionary
             * (sym-domain Phase 2; no-op while every domain is the
             * runtime singleton). */
            if (ct == RAY_SYM) ray_sym_vec_adopt_domain(new_col, src_col);

            /* Null bitmap: the shared col_propagate_nulls_gather only
             * inspects src's own attrs — for a sliced src it misses
             * HAS_NULLS on the parent.  Mirror sort.c:3315's slice-aware
             * check so sliced source columns don't lose their nulls. */
            bool src_has_nulls =
                ray_vec_may_have_nulls(src_col);
            if (src_has_nulls) {
                for (int64_t r = 0; r < k; r++) {
                    if (ray_vec_is_null(src_col, rowids[r]))
                        ray_vec_set_null(new_col, r, true);
                }
            }
        }

        ray_t* prev = result;
        result = ray_table_add_col(result, ray_table_col_name(tbl, c), new_col);
        ray_release(new_col);
        if (!result || RAY_IS_ERR(result)) {
            /* ray_table_add_col's error paths don't release the input
             * table when they fail mid-way (cow may have returned the
             * same pointer).  Release our prior accumulator to avoid
             * leaking the partially-built table and its retained cols. */
            if (prev && !RAY_IS_ERR(prev) && prev != result) ray_release(prev);
            return NULL;
        }
    }

    /* Append _dist column */
    ray_t* dist_vec = ray_vec_new(RAY_F64, k);
    if (!dist_vec || RAY_IS_ERR(dist_vec)) { ray_release(result); return NULL; }
    dist_vec->len = k;
    double* dd = (double*)ray_data(dist_vec);
    for (int64_t i = 0; i < k; i++) dd[i] = dists[i];
    if (k > 0 && dd[k - 1] != dd[k - 1]) dist_vec->attrs |= RAY_ATTR_HAS_NULLS;
    ray_t* prev = result;
    result = ray_table_add_col(result, sym_intern_safe("_dist", 5), dist_vec);
    ray_release(dist_vec);
    if (!result || RAY_IS_ERR(result)) {
        if (prev && !RAY_IS_ERR(prev) && prev != result) ray_release(prev);
        return NULL;
    }
    return result;
}

/* Extract the accepted rowid set from a possibly-lazy source table.
 *
 * Returns:
 *   - NULL pointer AND *count = nrows     — no filter: identity scan, all rows accepted.
 *   - NULL pointer AND *count = 0         — filter rejected every row.
 *   - NULL pointer AND *count = -1        — ALLOCATION FAILURE: caller must propagate OOM.
 *   - non-NULL pointer AND *count > 0     — explicit rowid list to walk.
 *
 * `g->selection` is always cleared before returning when this helper has
 * observed it — success or failure — so downstream ops don't double-filter. */
static int64_t* accepted_rowids(ray_graph_t* g, int64_t nrows, int64_t* count) {
    if (!g->selection) { *count = nrows; return NULL; }

    int64_t n_accepted = ray_rowsel_meta(g->selection)->total_pass;

    /* Consume the selection up front so all exit paths leave g->selection
     * clean regardless of downstream allocation outcomes. */
    ray_t* sel = g->selection;
    g->selection = NULL;

    if (n_accepted == 0) {
        ray_release(sel);
        *count = 0;
        return NULL;
    }

    ray_t* idx_blk = ray_rowsel_to_indices(sel);
    if (!idx_blk) {
        ray_release(sel);
        *count = -1;  /* OOM */
        return NULL;
    }

    int64_t* dense = (int64_t*)ray_calloc_raw((size_t)n_accepted * sizeof(int64_t));
    if (!dense) {
        ray_release(idx_blk);
        ray_release(sel);
        *count = -1;  /* OOM */
        return NULL;
    }
    memcpy(dense, ray_data(idx_blk), (size_t)n_accepted * sizeof(int64_t));
    ray_release(idx_blk);
    ray_release(sel);
    *count = n_accepted;
    return dense;
}

/* ==========================================================================
 *  exec_ann_rerank — index-backed, filter-aware iterative scan.
 *
 *  Pushes the filter's accepted-rowid bitmap into HNSW's beam search as
 *  a predicate callback (`ray_hnsw_search_filter`).  Rejected nodes are
 *  still traversed for graph connectivity; only accepted nodes enter the
 *  result heap.  This replaces the prior oversample+refilter loop which
 *  degraded to near-full-scan for highly selective filters with no
 *  recall guarantee.
 * ========================================================================== */

/* Predicate context — membership bitmap over the index's row space. */
typedef struct {
    const uint8_t* member;
    int64_t        n_nodes;
} rr_member_ctx_t;

static bool rr_member_accept(int64_t node_id, void* ctx) {
    const rr_member_ctx_t* c = (const rr_member_ctx_t*)ctx;
    if (node_id < 0 || node_id >= c->n_nodes) return false;
    return (c->member[node_id / 8] >> (node_id % 8)) & 1;
}

ray_t* exec_ann_rerank(ray_graph_t* g, ray_op_t* op, ray_t* src) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "ann rerank: the plan node has no extension");
    if (!src) return ray_error("type", "ann rerank: expects a table source, got null");
    if (src->type != RAY_TABLE) return ray_error("type", "ann rerank: expects a table source, got %s", ray_type_name(src->type));

    ray_hnsw_t* idx    = (ray_hnsw_t*)ext->rerank.hnsw_idx;
    const float* query = ext->rerank.query_vec;
    int32_t      dim   = ext->rerank.dim;
    int64_t      k     = ext->rerank.k;
    int32_t      ef    = ext->rerank.ef_search;
    if (!idx || !query || dim <= 0 || k <= 0) return ray_error("schema", "ann rerank: no index, query, dimension or k");
    if (dim != idx->dim) return ray_error("length", "ann rerank: query dim must match index dim %lld, got %lld", (long long)idx->dim, (long long)dim);

    int64_t src_rows = ray_table_nrows(src);

    /* Special-case empty source: return a well-shaped empty result. */
    if (src_rows == 0) {
        if (g->selection) { ray_release(g->selection); g->selection = NULL; }
        ray_t* r = empty_result_with_dist(src);
        return r ? r : ray_error("oom", NULL);
    }

    int64_t accepted_count = 0;
    int64_t* accepted = accepted_rowids(g, src_rows, &accepted_count);
    if (accepted_count < 0) return ray_error("oom", NULL);
    if (accepted_count == 0) {
        ray_t* r = empty_result_with_dist(src);
        return r ? r : ray_error("oom", NULL);
    }

    int64_t n_nodes = idx->n_nodes;
    int32_t ef_search = ef;
    if ((int64_t)ef_search < k) ef_search = (int32_t)k;
    /* The filtered search returns accepted rows only, so no more than the
     * filter accepts.  Bound the buffers by that after the search width is
     * fixed: a narrower width could miss rows a wide take: finds today. */
    if (accepted && k > accepted_count) k = accepted_count;

    int64_t* out_ids = (int64_t*)ray_calloc_raw((size_t)k * sizeof(int64_t));
    double*  out_ds  = (double*)ray_calloc_raw((size_t)k * sizeof(double));
    if (!out_ids || !out_ds) {
        if (out_ids) ray_free_raw(out_ids);
        if (out_ds)  ray_free_raw(out_ds);
        if (accepted) ray_free_raw(accepted);
        return ray_error("oom", NULL);
    }

    int64_t n_found;
    if (!accepted) {
        /* No filter — plain search with no per-candidate callback. */
        n_found = ray_hnsw_search(idx, query, dim, k, ef_search, out_ids, out_ds);
    } else {
        /* Build membership bitmap over the index's row space and hand it
         * to the filtered iterative scan as a predicate callback. */
        size_t bm_size = ((size_t)n_nodes + 7) / 8;
        uint8_t* member = (uint8_t*)ray_calloc_raw(bm_size);
        if (!member) {
            ray_free_raw(out_ids); ray_free_raw(out_ds); ray_free_raw(accepted);
            return ray_error("oom", NULL);
        }
        memset(member, 0, bm_size);
        for (int64_t i = 0; i < accepted_count; i++) {
            int64_t rid = accepted[i];
            if (rid >= 0 && rid < n_nodes) member[rid / 8] |= (uint8_t)(1u << (rid % 8));
        }
        ray_free_raw(accepted);
        accepted = NULL;

        rr_member_ctx_t cb_ctx = { .member = member, .n_nodes = n_nodes };
        n_found = ray_hnsw_search_filter(idx, query, dim, k, ef_search,
                                          rr_member_accept, &cb_ctx,
                                          out_ids, out_ds);
        ray_free_raw(member);
    }
    if (accepted) ray_free_raw(accepted);

    /* ray_hnsw_search / _filter return -1 on internal OOM — surface it as
     * an error rather than silently returning a zero-row table. */
    if (n_found < 0) {
        ray_free_raw(out_ids);
        ray_free_raw(out_ds);
        return ray_error("oom", NULL);
    }

    ray_t* result = gather_rows_with_dist(src, out_ids, out_ds, n_found);
    ray_free_raw(out_ids);
    ray_free_raw(out_ds);
    if (!result) return ray_error("oom", NULL);
    return result;
}

/* ==========================================================================
 *  exec_knn_rerank — brute force over a filtered column
 * ========================================================================== */

/* A row the search found, and which it was among those found. */
typedef struct { int64_t row, found; } rr_found_t;
static int rr_found_cmp(const void* a, const void* b) {
    int64_t x = ((const rr_found_t*)a)->row, y = ((const rr_found_t*)b)->row;
    return x < y ? -1 : x > y;
}

ray_t* exec_knn_rerank(ray_graph_t* g, ray_op_t* op, ray_t* src) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "knn rerank: the plan node has no extension");
    if (!src) return ray_error("type", "knn rerank: expects a table source, got null");
    if (src->type != RAY_TABLE) return ray_error("type", "knn rerank: expects a table source, got %s", ray_type_name(src->type));

    int64_t      col_sym = ext->rerank.col_sym;
    const float* query   = ext->rerank.query_vec;
    int32_t      dim     = ext->rerank.dim;
    int64_t      k       = ext->rerank.k;
    if (col_sym <= 0 || !query || dim <= 0 || k <= 0) return ray_error("schema", "knn rerank: no column, query, dimension or k");

    /* Special-case empty source: return a well-shaped empty result rather
     * than falling into the top-K code with k_eff=0. */
    int64_t src_rows = ray_table_nrows(src);
    if (src_rows == 0) {
        /* Consume any dangling selection to keep downstream ops clean. */
        if (g->selection) { ray_release(g->selection); g->selection = NULL; }
        ray_t* r = empty_result_with_dist(src);
        return r ? r : ray_error("oom", NULL);
    }

    /* We walk the ORIGINAL source table and skip non-accepted rows via
     * an accepted-rowid list.  Avoids sel_compact, which currently
     * doesn't correctly materialise RAY_LIST columns. */
    ray_t* col = ray_table_col(src, col_sym);
    if (col && RAY_IS_ERR(col)) return col;
    if (!col) return ray_error("name", "knn rerank: the table has no column '%.*s'", (int)(ray_sym_str(col_sym) ? ray_str_len(ray_sym_str(col_sym)) : 1), ray_sym_str(col_sym) ? ray_str_ptr(ray_sym_str(col_sym)) : "?");
    /* a list of vectors, or the same in every partition of a parted table */
    const bool parted = RAY_IS_PARTED(col->type) && RAY_PARTED_BASETYPE(col->type) == RAY_LIST;
    if (col->type != RAY_LIST && !parted)
        return ray_error("type", "knn rerank: vector column must be a list of vectors, got %s", ray_type_name(col->type));

    int64_t nrows = parted ? src_rows : col->len;

    int64_t  accepted_count = 0;
    int64_t* accepted = accepted_rowids(g, nrows, &accepted_count);
    if (accepted_count < 0) return ray_error("oom", NULL);
    if (accepted_count == 0) {
        /* an answer of no rows, in the columns a flat table would give */
        int64_t none = 0;
        ray_t* flat = parted ? ray_table_gather_rows(src, &none, 0) : NULL;
        if (parted && (!flat || RAY_IS_ERR(flat))) return flat ? flat : ray_error("oom", NULL);
        ray_t* r = empty_result_with_dist(parted ? flat : src);
        if (flat) ray_release(flat);
        return r ? r : ray_error("oom", NULL);
    }

    int64_t k_eff = k;
    if (k_eff > accepted_count) k_eff = accepted_count;

    int64_t* out_ids = (int64_t*)ray_calloc_raw((size_t)k_eff * sizeof(int64_t));
    double*  out_ds  = (double*)ray_calloc_raw((size_t)k_eff * sizeof(double));
    if (!out_ids || !out_ds) {
        if (out_ids) ray_free_raw(out_ids);
        if (out_ds)  ray_free_raw(out_ds);
        if (accepted) ray_free_raw(accepted);
        return ray_error("oom", NULL);
    }
    /* The accepted rows (all of them when there is no filter) go through the
     * one exact search .emb.knn has. */
    int64_t bad_row = -1;
    int64_t n_parts = 0;
    const int64_t* part_rows = parted ? parted_table_counts(src, &n_parts) : NULL;
    int64_t heap_size = ext->rerank.prepared
        ? ray_emb_knn_scan_prepared(col, part_rows, n_parts, accepted, accepted_count, ext->rerank.prepared,
                                    ext->rerank.metric, k_eff, out_ids, out_ds, &bad_row)
        : ray_emb_knn_scan(col, part_rows, n_parts, accepted, accepted_count, query, dim,
                           ext->rerank.metric, k_eff, out_ids, out_ds, &bad_row);
    if (accepted) ray_free_raw(accepted);
    if (heap_size < 0) {
        ray_free_raw(out_ids); ray_free_raw(out_ds);
        if (heap_size == RAY_EMB_KNN_BAD_ROW) {
            ray_t*  row = !parted && bad_row >= 0 && bad_row < nrows ? ray_list_get(col, bad_row) : NULL;
            if (parted)
                return ray_error("type", "knn rerank: row %lld is not a numeric vector of length %lld", (long long)bad_row, (long long)dim);
            int8_t  rt = row ? row->type : RAY_NULL;
            int64_t rl = (row && rr_is_numeric(row)) ? row->len : -1;
            if (rl >= 0)
                return ray_error("type", "knn rerank: each row vector must have length %lld, got %lld", (long long)dim, (long long)rl);
            return ray_error("type", "knn rerank: each row must be a numeric vector (f32/f64/i32/i64), got %s", ray_type_name(rt));
        }
        return heap_size == RAY_EMB_KNN_CANCELLED ? ray_error("cancel", "interrupted") : ray_error("oom", NULL);
    }

    ray_t* result = NULL;
    if (parted && heap_size > 0) {
        /* The rows are gathered in the order they lie (the gather of a parted
         * table's rows wants them so), then laid out nearest first. */
        int64_t* asc = (int64_t*)ray_alloc_raw((size_t)heap_size * 2 * sizeof(int64_t));
        rr_found_t* by_row = (rr_found_t*)ray_alloc_raw((size_t)heap_size * sizeof(rr_found_t));
        if (asc && by_row) {
            int64_t* at = asc + heap_size;         /* at[i]: where found row i lies among the gathered */
            for (int64_t i = 0; i < heap_size; i++) by_row[i] = (rr_found_t){ out_ids[i], i };
            qsort(by_row, (size_t)heap_size, sizeof *by_row, rr_found_cmp);
            for (int64_t j = 0; j < heap_size; j++) { asc[j] = by_row[j].row; at[by_row[j].found] = j; }
            ray_t* flat = ray_table_gather_rows(src, asc, heap_size);
            if (flat && !RAY_IS_ERR(flat)) {
                result = gather_rows_with_dist(flat, at, out_ds, heap_size);
                ray_release(flat);
            } else {
                result = flat;
            }
        }
        if (asc) ray_free_raw(asc);
        if (by_row) ray_free_raw(by_row);
    } else {
        result = gather_rows_with_dist(src, out_ids, out_ds, heap_size);
    }
    if (out_ids) ray_free_raw(out_ids);
    if (out_ds)  ray_free_raw(out_ds);
    if (!result) return ray_error("oom", NULL);
    return result;
}
