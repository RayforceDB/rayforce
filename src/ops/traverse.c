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

#include "ops/internal.h"
#include "ops/rand.h"     /* the engine's random stream: random walk */
#include "core/numparse.h"   /* ray_snprintf_c */
#include "mem/sys.h"         /* ray_sys_alloc: the MST sort buffer */
#include <assert.h>

/* ============================================================================
 * Graph execution functions
 * ============================================================================ */

/* Precondition for algorithms that iterate node ids in [0, fwd.n_nodes) while
 * dereferencing the reverse CSR at the same index (e.g. rev_off[i+1]).  A
 * relation built with distinct src/dst node counts (ray_rel_from_edges with
 * n_src_nodes != n_dst_nodes) has fwd.n_nodes != rev.n_nodes; indexing the
 * smaller CSR's offset array with the larger bound reads out of bounds.
 *
 * Returns NULL when the relation is square (safe), otherwise a loud error
 * naming the op.  Callers must propagate the returned error. */
static ray_t* graph_require_square(const ray_rel_t* rel, const char* op_name) {
    if (rel->fwd.n_nodes != rel->rev.n_nodes)
        return ray_error("domain",
            "%s: requires a square relation (forward and reverse node counts "
            "must match), got fwd=%lld rev=%lld",
            op_name, (long long)rel->fwd.n_nodes, (long long)rel->rev.n_nodes);
    return NULL;
}

/* exec_expand_factorized: emit factorized output for expand+group fusion.
 * Returns a table with _src (unique sources) and _count (degree per source).
 * This avoids materializing the full (src, dst) cross-product. */
static ray_t* exec_expand_factorized(ray_rel_t* rel, uint8_t direction, ray_t* src_vec) {
    int64_t n_src = src_vec->len;
    int64_t* src_data = (int64_t*)ray_data(src_vec);

    /* Compute degrees for each source node */
    ray_t* out_src = ray_vec_new(RAY_I64, n_src > 0 ? n_src : 1);
    ray_t* out_cnt = ray_vec_new(RAY_I64, n_src > 0 ? n_src : 1);
    if (!out_src || RAY_IS_ERR(out_src) || !out_cnt || RAY_IS_ERR(out_cnt)) {
        if (out_src && !RAY_IS_ERR(out_src)) ray_release(out_src);
        if (out_cnt && !RAY_IS_ERR(out_cnt)) ray_release(out_cnt);
        return ray_error("oom", NULL);
    }

    int64_t* sd = (int64_t*)ray_data(out_src);
    int64_t* cd = (int64_t*)ray_data(out_cnt);
    int64_t out_len = 0;

    for (int64_t i = 0; i < n_src; i++) {
        int64_t node = src_data[i];
        int64_t deg = 0;
        if (direction == 0 || direction == 2) {
            if (node >= 0 && node < rel->fwd.n_nodes)
                deg += ray_csr_degree(&rel->fwd, node);
        }
        if (direction == 1 || direction == 2) {
            if (node >= 0 && node < rel->rev.n_nodes)
                deg += ray_csr_degree(&rel->rev, node);
        }
        if (deg > 0) {
            sd[out_len] = node;
            cd[out_len] = deg;
            out_len++;
        }
    }
    out_src->len = out_len;
    out_cnt->len = out_len;

    int64_t src_sym = ray_sym_intern("_src", 4);
    int64_t cnt_sym = ray_sym_intern("_count", 6);
    ray_t* result = ray_table_new(2);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(out_src); ray_release(out_cnt);
        return ray_error("oom", NULL);
    }
    ray_t* tmp = ray_table_add_col(result, src_sym, out_src);
    if (!tmp || RAY_IS_ERR(tmp)) { ray_release(out_src); ray_release(out_cnt); return tmp ? tmp : ray_error("oom", NULL); }
    result = tmp;
    tmp = ray_table_add_col(result, cnt_sym, out_cnt);
    if (!tmp || RAY_IS_ERR(tmp)) { ray_release(out_src); ray_release(out_cnt); return tmp ? tmp : ray_error("oom", NULL); }
    result = tmp;
    ray_release(out_src); ray_release(out_cnt);
    return result;
}

/* exec_expand: 1-hop CSR neighbor expansion.
 * Count-then-fill pattern (same as exec_join). */
ray_t* exec_expand(ray_graph_t* g, ray_op_t* op, ray_t* src_vec) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "expand: the plan node has no graph extension");

    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel) return ray_error("schema", "expand: no graph is bound to the plan node");

    /* Factorized mode: emit pre-aggregated degree counts */
    if (ext->graph.factorized)
        return exec_expand_factorized(rel, ext->graph.direction, src_vec);

    uint8_t direction = ext->graph.direction;
    int64_t n_src = src_vec->len;
    int64_t* src_data = (int64_t*)ray_data(src_vec);

    /* SIP runtime: check for source-side selection bitmap stored on the
     * expand ext node (set by optimizer sip_pass or manually for testing).
     *
     * If sip_sel is not pre-built but the optimizer left a filter hint in
     * pad[2..3], build a source-side bitmap by marking all source nodes
     * that have degree > 0 in the active CSR direction. */
    uint64_t* src_sel_bits = NULL;
    int64_t src_sel_len = 0;
    ray_t* sip_sel = (ray_t*)ext->graph.sip_sel;
    if (!sip_sel) {
        uint8_t filter_hint = ext->base.pad[2];
        if (filter_hint > 0 && n_src > 64) {
            /* Build SIP bitmap: mark source nodes with degree > 0.
             * For direction==2 (both), check both fwd and rev CSRs. */
            int64_t nn = rel->fwd.n_nodes;
            if (rel->rev.n_nodes > nn) nn = rel->rev.n_nodes;
            ray_t* built_sel = ray_sel_new(nn);
            if (built_sel && !RAY_IS_ERR(built_sel)) {
                uint64_t* bits = ray_sel_bits(built_sel);
                if (direction == 0 || direction == 2) {
                    for (int64_t nd = 0; nd < rel->fwd.n_nodes; nd++)
                        if (ray_csr_degree(&rel->fwd, nd) > 0)
                            RAY_SEL_BIT_SET(bits, nd);
                }
                if (direction == 1 || direction == 2) {
                    for (int64_t nd = 0; nd < rel->rev.n_nodes; nd++)
                        if (ray_csr_degree(&rel->rev, nd) > 0)
                            RAY_SEL_BIT_SET(bits, nd);
                }
                ext->graph.sip_sel = built_sel;
                sip_sel = built_sel;
            }
        }
    }
    if (sip_sel && !RAY_IS_ERR(sip_sel) && sip_sel->type == RAY_SEL) {
        src_sel_bits = ray_sel_bits(sip_sel);
        src_sel_len = sip_sel->len;
    }

    /* Helper to expand one CSR direction */
    #define EXPAND_DIR(csr_ptr) do { \
        ray_csr_t* csr = (csr_ptr); \
        /* Pass 1: count total output pairs */ \
        int64_t total = 0; \
        for (int64_t i = 0; i < n_src; i++) { \
            int64_t node = src_data[i]; \
            /* SIP skip: if source node not in selection, skip */ \
            if (src_sel_bits && node >= 0 && node < src_sel_len \
                && !RAY_SEL_BIT_TEST(src_sel_bits, node)) continue; \
            if (node >= 0 && node < csr->n_nodes) \
                total += ray_csr_degree(csr, node); \
        } \
        /* Pass 2: fill */ \
        ray_t* d_src = ray_vec_new(RAY_I64, total > 0 ? total : 1); \
        ray_t* d_dst = ray_vec_new(RAY_I64, total > 0 ? total : 1); \
        if (!d_src || RAY_IS_ERR(d_src) || !d_dst || RAY_IS_ERR(d_dst)) { \
            if (d_src && !RAY_IS_ERR(d_src)) ray_release(d_src); \
            if (d_dst && !RAY_IS_ERR(d_dst)) ray_release(d_dst); \
            return ray_error("oom", NULL); \
        } \
        d_src->len = total; d_dst->len = total; \
        int64_t* sd = (int64_t*)ray_data(d_src); \
        int64_t* dd = (int64_t*)ray_data(d_dst); \
        int64_t pos = 0; \
        for (int64_t i = 0; i < n_src; i++) { \
            int64_t node = src_data[i]; \
            if (node < 0 || node >= csr->n_nodes) continue; \
            /* SIP skip: must match count phase */ \
            if (src_sel_bits && node < src_sel_len \
                && !RAY_SEL_BIT_TEST(src_sel_bits, node)) continue; \
            int64_t cnt; \
            int64_t* nbrs = ray_csr_neighbors(csr, node, &cnt); \
            for (int64_t j = 0; j < cnt; j++) { \
                sd[pos] = node; \
                dd[pos] = nbrs[j]; \
                pos++; \
            } \
        } \
        /* Build result table */ \
        int64_t src_sym = ray_sym_intern("_src", 4); \
        int64_t dst_sym = ray_sym_intern("_dst", 4); \
        ray_t* result = ray_table_new(2); \
        if (!result || RAY_IS_ERR(result)) { \
            ray_release(d_src); ray_release(d_dst); \
            return ray_error("oom", NULL); \
        } \
        ray_t* _tmp = ray_table_add_col(result, src_sym, d_src); \
        if (!_tmp || RAY_IS_ERR(_tmp)) { ray_release(d_src); ray_release(d_dst); return _tmp ? _tmp : ray_error("oom", NULL); } \
        result = _tmp; \
        _tmp = ray_table_add_col(result, dst_sym, d_dst); \
        if (!_tmp || RAY_IS_ERR(_tmp)) { ray_release(d_src); ray_release(d_dst); return _tmp ? _tmp : ray_error("oom", NULL); } \
        result = _tmp; \
        ray_release(d_src); ray_release(d_dst); \
        return result; \
    } while (0)

    if (direction == 0) {
        EXPAND_DIR(&rel->fwd);
    } else if (direction == 1) {
        EXPAND_DIR(&rel->rev);
    } else {
        /* direction == 2: both — expand fwd, then rev, concat */
        ray_csr_t* fwd = &rel->fwd;
        ray_csr_t* rev = &rel->rev;

        /* Count forward */
        int64_t fwd_total = 0;
        for (int64_t i = 0; i < n_src; i++) {
            int64_t node = src_data[i];
            if (src_sel_bits && node >= 0 && node < src_sel_len
                && !RAY_SEL_BIT_TEST(src_sel_bits, node)) continue;
            if (node >= 0 && node < fwd->n_nodes)
                fwd_total += ray_csr_degree(fwd, node);
        }
        /* Count reverse */
        int64_t rev_total = 0;
        for (int64_t i = 0; i < n_src; i++) {
            int64_t node = src_data[i];
            if (src_sel_bits && node >= 0 && node < src_sel_len
                && !RAY_SEL_BIT_TEST(src_sel_bits, node)) continue;
            if (node >= 0 && node < rev->n_nodes)
                rev_total += ray_csr_degree(rev, node);
        }

        int64_t total = fwd_total + rev_total;
        ray_t* d_src = ray_vec_new(RAY_I64, total > 0 ? total : 1);
        ray_t* d_dst = ray_vec_new(RAY_I64, total > 0 ? total : 1);
        if (!d_src || RAY_IS_ERR(d_src) || !d_dst || RAY_IS_ERR(d_dst)) {
            if (d_src && !RAY_IS_ERR(d_src)) ray_release(d_src);
            if (d_dst && !RAY_IS_ERR(d_dst)) ray_release(d_dst);
            return ray_error("oom", NULL);
        }
        d_src->len = total; d_dst->len = total;
        int64_t* sd = (int64_t*)ray_data(d_src);
        int64_t* dd = (int64_t*)ray_data(d_dst);
        int64_t pos = 0;

        /* Fill forward */
        for (int64_t i = 0; i < n_src; i++) {
            int64_t node = src_data[i];
            if (node < 0 || node >= fwd->n_nodes) continue;
            if (src_sel_bits && node < src_sel_len
                && !RAY_SEL_BIT_TEST(src_sel_bits, node)) continue;
            int64_t cnt;
            int64_t* nbrs = ray_csr_neighbors(fwd, node, &cnt);
            for (int64_t j = 0; j < cnt; j++) {
                sd[pos] = node; dd[pos] = nbrs[j]; pos++;
            }
        }
        /* Fill reverse */
        for (int64_t i = 0; i < n_src; i++) {
            int64_t node = src_data[i];
            if (node < 0 || node >= rev->n_nodes) continue;
            if (src_sel_bits && node < src_sel_len
                && !RAY_SEL_BIT_TEST(src_sel_bits, node)) continue;
            int64_t cnt;
            int64_t* nbrs = ray_csr_neighbors(rev, node, &cnt);
            for (int64_t j = 0; j < cnt; j++) {
                sd[pos] = node; dd[pos] = nbrs[j]; pos++;
            }
        }

        int64_t src_sym = ray_sym_intern("_src", 4);
        int64_t dst_sym = ray_sym_intern("_dst", 4);
        ray_t* result = ray_table_new(2);
        if (!result || RAY_IS_ERR(result)) {
            ray_release(d_src); ray_release(d_dst);
            return ray_error("oom", NULL);
        }
        ray_t* tmp = ray_table_add_col(result, src_sym, d_src);
        if (!tmp || RAY_IS_ERR(tmp)) { ray_release(d_src); ray_release(d_dst); return tmp ? tmp : ray_error("oom", NULL); }
        result = tmp;
        tmp = ray_table_add_col(result, dst_sym, d_dst);
        if (!tmp || RAY_IS_ERR(tmp)) { ray_release(d_src); ray_release(d_dst); return tmp ? tmp : ray_error("oom", NULL); }
        result = tmp;
        ray_release(d_src); ray_release(d_dst);
        return result;
    }
    #undef EXPAND_DIR
}

/* exec_var_expand: iterative BFS with depth limit and cycle detection */
ray_t* exec_var_expand(ray_graph_t* g, ray_op_t* op, ray_t* start_vec) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "var-expand: the plan node has no graph extension");

    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel) return ray_error("schema", "var-expand: no graph is bound to the plan node");

    uint8_t direction = ext->graph.direction;
    uint8_t min_depth = ext->graph.min_depth;
    uint8_t max_depth = ext->graph.max_depth;
    /* path_tracking is accepted by the op constructor but unimplemented: the
     * BFS records (start, end, depth) endpoints only, not parent chains.
     * Surface a loud error instead of silently dropping the request. */
    if (ext->graph.path_tracking)
        return ray_error("nyi", "graph.var-expand: path tracking is not supported (only start/end/depth endpoints are returned)");
    ray_csr_t* csr_fwd = &rel->fwd;
    ray_csr_t* csr_rev = &rel->rev;
    /* For direction==2 (both), use fwd for n_nodes bound but expand both */
    ray_csr_t* csr = (direction == 1) ? csr_rev : csr_fwd;

    int64_t n_start = start_vec->len;
    int64_t* start_data = (int64_t*)ray_data(start_vec);

    /* Pre-allocate output buffers (grow as needed) */
    int64_t out_cap = 1024;
    ray_t *start_hdr, *end_hdr, *depth_hdr;
    int64_t* out_start = (int64_t*)scratch_alloc(&start_hdr, (size_t)out_cap * sizeof(int64_t));
    int64_t* out_end   = (int64_t*)scratch_alloc(&end_hdr,   (size_t)out_cap * sizeof(int64_t));
    int64_t* out_depth = (int64_t*)scratch_alloc(&depth_hdr, (size_t)out_cap * sizeof(int64_t));
    if (!out_start || !out_end || !out_depth) {
        scratch_free(start_hdr); scratch_free(end_hdr); scratch_free(depth_hdr);
        return ray_error("oom", NULL);
    }
    int64_t out_count = 0;

    /* For direction==2, use the larger n_nodes bound */
    int64_t bfs_n_nodes = csr->n_nodes;
    if (direction == 2 && csr_rev->n_nodes > bfs_n_nodes)
        bfs_n_nodes = csr_rev->n_nodes;

    /* BFS per start node */
    for (int64_t s = 0; s < n_start; s++) {
        if (ray_interrupted()) { scratch_free(depth_hdr); scratch_free(end_hdr); scratch_free(start_hdr); return ray_error("cancel", NULL); }
        int64_t start_node = start_data[s];
        if (start_node < 0 || start_node >= bfs_n_nodes) continue;

        /* Visited bitmap via RAY_SEL */
        ray_t* visited_sel = ray_sel_new(bfs_n_nodes);
        if (!visited_sel || RAY_IS_ERR(visited_sel)) continue;
        uint64_t* visited = ray_sel_bits(visited_sel);
        RAY_SEL_BIT_SET(visited, start_node);

        /* Frontier */
        ray_t* front_hdr;
        int64_t front_cap = 256;
        int64_t* frontier = (int64_t*)scratch_alloc(&front_hdr, (size_t)front_cap * sizeof(int64_t));
        if (!frontier) { ray_release(visited_sel); continue; }
        frontier[0] = start_node;
        int64_t front_len = 1;

        /* int (not uint8_t): same overflow class as exec_shortest_path —
         * if frontier is still non-empty at depth==255, post-increment
         * wraps back to 0 and the loop spins forever.  front_len>0 guard
         * usually saves us, but only for graphs whose BFS terminates
         * quickly. */
        for (int depth = 1; depth <= (int)max_depth && front_len > 0; depth++) {
            ray_t* next_hdr;
            int64_t next_cap = (front_len > INT64_MAX / 4) ? INT64_MAX : front_len * 4;
            if (next_cap < 64) next_cap = 64;
            int64_t* next_front = (int64_t*)scratch_alloc(&next_hdr, (size_t)next_cap * sizeof(int64_t));
            if (!next_front) { scratch_free(front_hdr); ray_release(visited_sel); goto cleanup; }
            int64_t next_len = 0;

            for (int64_t f = 0; f < front_len; f++) {
                int64_t node = frontier[f];
                /* Expand neighbors from active CSR(s).
                 * For direction==2 (both), expand fwd then rev. */
                int n_csrs = (direction == 2) ? 2 : 1;
                ray_csr_t* csrs[2] = { csr, csr_rev };
                for (int ci = 0; ci < n_csrs; ci++) {
                    ray_csr_t* cur_csr = csrs[ci];
                    if (node < 0 || node >= cur_csr->n_nodes) continue;
                int64_t cnt;
                int64_t* nbrs = ray_csr_neighbors(cur_csr, node, &cnt);
                for (int64_t j = 0; j < cnt; j++) {
                    int64_t nbr = nbrs[j];
                    if (nbr < 0 || nbr >= bfs_n_nodes) continue;
                    if (RAY_SEL_BIT_TEST(visited, nbr)) continue;
                    RAY_SEL_BIT_SET(visited, nbr);

                    /* Grow next_front if needed */
                    if (next_len >= next_cap) {
                        if (next_cap > INT64_MAX / 2) break;
                        int64_t new_cap = next_cap * 2;
                        int64_t* new_nf = (int64_t*)scratch_realloc(&next_hdr,
                            (size_t)next_cap * sizeof(int64_t),
                            (size_t)new_cap * sizeof(int64_t));
                        if (!new_nf) break;
                        next_front = new_nf;
                        next_cap = new_cap;
                    }
                    next_front[next_len++] = nbr;

                    /* Emit if within depth range */
                    if (depth >= min_depth) {
                        if (out_count >= out_cap) {
                            if (out_cap > INT64_MAX / 2) break;
                            int64_t new_oc = out_cap * 2;
                            /* Grow all three buffers atomically — alloc new
                             * copies first, commit only if all succeed. */
                            ray_t *ns_h = NULL, *ne_h = NULL, *nd_h = NULL;
                            size_t old_sz = (size_t)out_cap * sizeof(int64_t);
                            size_t new_sz = (size_t)new_oc * sizeof(int64_t);
                            int64_t* ns = (int64_t*)scratch_alloc(&ns_h, new_sz);
                            int64_t* ne = (int64_t*)scratch_alloc(&ne_h, new_sz);
                            int64_t* nd_buf = (int64_t*)scratch_alloc(&nd_h, new_sz);
                            if (!ns || !ne || !nd_buf) {
                                scratch_free(ns_h); scratch_free(ne_h); scratch_free(nd_h);
                                break;
                            }
                            memcpy(ns, out_start, old_sz);
                            memcpy(ne, out_end, old_sz);
                            memcpy(nd_buf, out_depth, old_sz);
                            scratch_free(start_hdr); scratch_free(end_hdr); scratch_free(depth_hdr);
                            start_hdr = ns_h; end_hdr = ne_h; depth_hdr = nd_h;
                            out_start = ns; out_end = ne; out_depth = nd_buf;
                            out_cap = new_oc;
                        }
                        out_start[out_count] = start_node;
                        out_end[out_count] = nbr;
                        out_depth[out_count] = depth;
                        out_count++;
                    }
                }
                } /* end for ci (CSR directions) */
            }

            scratch_free(front_hdr);
            front_hdr = next_hdr;
            frontier = next_front;
            front_len = next_len;
        }

        scratch_free(front_hdr);
        ray_release(visited_sel);
    }

cleanup:;
    /* Build output table */
    ray_t* v_start = ray_vec_from_raw(RAY_I64, out_start, out_count);
    ray_t* v_end   = ray_vec_from_raw(RAY_I64, out_end,   out_count);
    ray_t* v_depth = ray_vec_from_raw(RAY_I64, out_depth, out_count);
    scratch_free(start_hdr); scratch_free(end_hdr); scratch_free(depth_hdr);

    if (!v_start || RAY_IS_ERR(v_start) || !v_end || RAY_IS_ERR(v_end) ||
        !v_depth || RAY_IS_ERR(v_depth)) {
        /* each is owned here: a vector released, a failed one's error freed */
        if (v_start && RAY_IS_ERR(v_start)) ray_error_free(v_start); else ray_release(v_start);
        if (v_end && RAY_IS_ERR(v_end)) ray_error_free(v_end); else ray_release(v_end);
        if (v_depth && RAY_IS_ERR(v_depth)) ray_error_free(v_depth); else ray_release(v_depth);
        return ray_error("oom", NULL);
    }

    int64_t start_sym = ray_sym_intern("_start", 6);
    int64_t end_sym   = ray_sym_intern("_end", 4);
    int64_t depth_sym = ray_sym_intern("_depth", 6);

    ray_t* result = ray_table_new(3);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(v_start); ray_release(v_end); ray_release(v_depth);
        return ray_error("oom", NULL);
    }
    ray_t* tmp = ray_table_add_col(result, start_sym, v_start);
    if (!tmp || RAY_IS_ERR(tmp)) { ray_release(v_start); ray_release(v_end); ray_release(v_depth); return tmp ? tmp : ray_error("oom", NULL); }
    result = tmp;
    tmp = ray_table_add_col(result, end_sym, v_end);
    if (!tmp || RAY_IS_ERR(tmp)) { ray_release(v_start); ray_release(v_end); ray_release(v_depth); return tmp ? tmp : ray_error("oom", NULL); }
    result = tmp;
    tmp = ray_table_add_col(result, depth_sym, v_depth);
    if (!tmp || RAY_IS_ERR(tmp)) { ray_release(v_start); ray_release(v_end); ray_release(v_depth); return tmp ? tmp : ray_error("oom", NULL); }
    result = tmp;
    ray_release(v_start); ray_release(v_end); ray_release(v_depth);
    return result;
}

/* exec_shortest_path: BFS from src to dst with parent tracking */
ray_t* exec_shortest_path(ray_graph_t* g, ray_op_t* op,
                                 ray_t* src_val, ray_t* dst_val) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "shortest path: the plan node has no graph extension");

    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel) return ray_error("schema", "shortest path: no graph is bound to the plan node");
    uint8_t direction = ext->graph.direction;
    ray_csr_t* csr = (direction == 1) ? &rel->rev : &rel->fwd;
    ray_csr_t* csr_rev = &rel->rev;
    int n_csrs = (direction == 2) ? 2 : 1;
    ray_csr_t* csrs[2] = { csr, csr_rev };
    int64_t bfs_n_nodes = csr->n_nodes;
    if (direction == 2 && csr_rev->n_nodes > bfs_n_nodes)
        bfs_n_nodes = csr_rev->n_nodes;
    uint8_t max_depth = ext->graph.max_depth;

    /* Extract single I64 values */
    int64_t src_node, dst_node;
    if (ray_is_atom(src_val)) {
        src_node = src_val->i64;
    } else {
        if (src_val->len == 0) return ray_error("length", "graph.shortest-path: src node vector must be non-empty");
        src_node = ((int64_t*)ray_data(src_val))[0];
    }
    if (ray_is_atom(dst_val)) {
        dst_node = dst_val->i64;
    } else {
        if (dst_val->len == 0) return ray_error("length", "graph.shortest-path: dst node vector must be non-empty");
        dst_node = ((int64_t*)ray_data(dst_val))[0];
    }

    if (src_node < 0 || src_node >= bfs_n_nodes ||
        dst_node < 0 || dst_node >= bfs_n_nodes)
        return ray_error("range", "graph.shortest-path: src and dst node ids must be in 0..%lld, got %lld and %lld", (long long)(bfs_n_nodes - 1), (long long)src_node, (long long)dst_node);

    /* Special case: src == dst */
    if (src_node == dst_node) {
        ray_t* v_node = ray_vec_from_raw(RAY_I64, &src_node, 1);
        int64_t zero = 0;
        ray_t* v_depth = ray_vec_from_raw(RAY_I64, &zero, 1);
        if (!v_node || RAY_IS_ERR(v_node) || !v_depth || RAY_IS_ERR(v_depth)) {
            /* each is owned here: a vector released, a failed one's error freed */
            if (v_node && RAY_IS_ERR(v_node)) ray_error_free(v_node); else ray_release(v_node);
            if (v_depth && RAY_IS_ERR(v_depth)) ray_error_free(v_depth); else ray_release(v_depth);
            return ray_error("oom", NULL);
        }
        ray_t* result = ray_table_new(2);
        if (!result || RAY_IS_ERR(result)) { ray_release(v_node); ray_release(v_depth); return ray_error("oom", NULL); }
        ray_t* tmp = ray_table_add_col(result, sym_intern_safe("_node", 5), v_node);
        if (!tmp || RAY_IS_ERR(tmp)) { ray_release(v_node); ray_release(v_depth); return tmp ? tmp : ray_error("oom", NULL); }
        result = tmp;
        tmp = ray_table_add_col(result, sym_intern_safe("_depth", 6), v_depth);
        if (!tmp || RAY_IS_ERR(tmp)) { ray_release(v_node); ray_release(v_depth); return tmp ? tmp : ray_error("oom", NULL); }
        result = tmp;
        ray_release(v_node); ray_release(v_depth);
        return result;
    }

    /* Allocate parent array (-1 = unvisited) */
    ray_t* parent_hdr;
    int64_t* parent = (int64_t*)scratch_alloc(&parent_hdr,
                                               (size_t)bfs_n_nodes * sizeof(int64_t));
    if (!parent) return ray_error("oom", NULL);
    memset(parent, 0xFF, (size_t)bfs_n_nodes * sizeof(int64_t)); /* -1 */
    parent[src_node] = src_node;

    /* BFS queue */
    ray_t* queue_hdr;
    int64_t q_cap = 1024;
    int64_t* queue = (int64_t*)scratch_alloc(&queue_hdr, (size_t)q_cap * sizeof(int64_t));
    if (!queue) { scratch_free(parent_hdr); return ray_error("oom", NULL); }
    queue[0] = src_node;
    int64_t q_start = 0, q_end = 1;
    bool found = false;

    /* Loop counter is int (not uint8_t): when max_depth==255, a uint8_t
     * loop variable would wrap from 255 → 0 on the post-increment and
     * the BFS would spin forever on a disconnected graph (target
     * unreachable, queue settles, but the depth counter never exits). */
    for (int depth = 1; depth <= (int)max_depth && !found; depth++) {
        if (ray_interrupted()) { scratch_free(queue_hdr); scratch_free(parent_hdr); return ray_error("cancel", NULL); }
        int64_t level_end = q_end;
        for (int64_t qi = q_start; qi < level_end && !found; qi++) {
            int64_t node = queue[qi];
            for (int ci = 0; ci < n_csrs && !found; ci++) {
                ray_csr_t* cur_csr = csrs[ci];
                if (node < 0 || node >= cur_csr->n_nodes) continue;
                int64_t cnt;
                int64_t* nbrs = ray_csr_neighbors(cur_csr, node, &cnt);
                for (int64_t j = 0; j < cnt; j++) {
                    int64_t nbr = nbrs[j];
                    if (nbr < 0 || nbr >= bfs_n_nodes) continue;
                    if (parent[nbr] != -1) continue;
                    parent[nbr] = node;

                    if (nbr == dst_node) { found = true; break; }

                    /* Grow queue if needed */
                    if (q_end >= q_cap) {
                        if (q_cap > INT64_MAX / 2) { found = false; goto bfs_done; }
                        int64_t new_cap = q_cap * 2;
                        int64_t* new_q = (int64_t*)scratch_realloc(&queue_hdr,
                            (size_t)q_cap * sizeof(int64_t),
                            (size_t)new_cap * sizeof(int64_t));
                        if (!new_q) { found = false; goto bfs_done; }
                        queue = new_q;
                        q_cap = new_cap;
                    }
                    queue[q_end++] = nbr;
                }
            } /* end for ci (CSR directions) */
        }
        q_start = level_end;
    }

bfs_done:
    scratch_free(queue_hdr);

    if (!found) {
        scratch_free(parent_hdr);
        return ray_error("range", "graph.shortest-path: no path from %lld to %lld within max-depth %lld", (long long)src_node, (long long)dst_node, (long long)max_depth);
    }

    /* Reconstruct path */
    int64_t path_buf[256];
    int64_t path_len = 0;
    int64_t cur = dst_node;
    while (cur != src_node && path_len < 255) {
        path_buf[path_len++] = cur;
        cur = parent[cur];
    }
    if (cur != src_node) {
        scratch_free(parent_hdr);
        return ray_error("range", "graph.shortest-path: reconstructed path exceeds 254 hops");
    }
    path_buf[path_len++] = src_node;
    scratch_free(parent_hdr);

    /* Reverse path */
    for (int64_t i = 0; i < path_len / 2; i++) {
        int64_t tmp = path_buf[i];
        path_buf[i] = path_buf[path_len - 1 - i];
        path_buf[path_len - 1 - i] = tmp;
    }

    /* Build output table */
    ray_t* v_node = ray_vec_from_raw(RAY_I64, path_buf, path_len);
    ray_t* v_depth = ray_vec_new(RAY_I64, path_len);
    if (!v_node || RAY_IS_ERR(v_node) || !v_depth || RAY_IS_ERR(v_depth)) {
        /* each is owned here: a vector released, a failed one's error freed */
        if (v_node && RAY_IS_ERR(v_node)) ray_error_free(v_node); else ray_release(v_node);
        if (v_depth && RAY_IS_ERR(v_depth)) ray_error_free(v_depth); else ray_release(v_depth);
        return ray_error("oom", NULL);
    }
    v_depth->len = path_len;
    int64_t* dep_data = (int64_t*)ray_data(v_depth);
    for (int64_t i = 0; i < path_len; i++) dep_data[i] = i;

    int64_t node_sym  = ray_sym_intern("_node", 5);
    int64_t depth_sym = ray_sym_intern("_depth", 6);
    ray_t* result = ray_table_new(2);
    if (!result || RAY_IS_ERR(result)) { ray_release(v_node); ray_release(v_depth); return ray_error("oom", NULL); }
    ray_t* tmp = ray_table_add_col(result, node_sym, v_node);
    if (!tmp || RAY_IS_ERR(tmp)) { ray_release(v_node); ray_release(v_depth); return tmp ? tmp : ray_error("oom", NULL); }
    result = tmp;
    tmp = ray_table_add_col(result, depth_sym, v_depth);
    if (!tmp || RAY_IS_ERR(tmp)) { ray_release(v_node); ray_release(v_depth); return tmp ? tmp : ray_error("oom", NULL); }
    result = tmp;
    ray_release(v_node); ray_release(v_depth);
    return result;
}

/* --------------------------------------------------------------------------
 * exec_pagerank: iterative PageRank over CSR adjacency.
 *
 * rank[v] = (1 - d)/N + d * SUM(rank[u] / out_degree[u]) for u in in_neighbors(v)
 *
 * Uses reverse CSR for in-neighbors, forward CSR for out-degree.
 * -------------------------------------------------------------------------- */
ray_t* exec_pagerank(ray_graph_t* g, ray_op_t* op) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "pagerank: the plan node has no graph extension");

    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel) return ray_error("schema", "pagerank: no graph is bound to the plan node");

    int64_t n       = rel->fwd.n_nodes;
    uint16_t iters  = ext->graph.max_iter;
    double damping  = ext->graph.damping;

    if (n <= 0) return ray_error("length", "graph.pagerank: graph must have at least one node, got %lld", (long long)n);
    { ray_t* sq = graph_require_square(rel, "graph.pagerank"); if (sq) return sq; }

    /* Arena for all scratch memory — freed in one shot */
    ray_scratch_arena_t arena;
    ray_scratch_arena_init(&arena);

    double* rank     = (double*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(double));
    double* rank_new = (double*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(double));
    if (!rank || !rank_new) {
        ray_scratch_arena_reset(&arena);
        return ray_error("oom", NULL);
    }

    double init = 1.0 / (double)n;
    for (int64_t i = 0; i < n; i++) rank[i] = init;

    /* Get raw CSR arrays for direct access */
    int64_t* fwd_off = (int64_t*)ray_data(rel->fwd.offsets);
    int64_t* rev_off = (int64_t*)ray_data(rel->rev.offsets);
    int64_t* rev_tgt = (int64_t*)ray_data(rel->rev.targets);

    double base = (1.0 - damping) / (double)n;

    for (uint16_t iter = 0; iter < iters; iter++) {
        if (ray_interrupted()) { ray_scratch_arena_reset(&arena); return ray_error("cancel", NULL); }
        /* Dangling node correction: redistribute rank of zero-out-degree nodes */
        double dangling_sum = 0.0;
        for (int64_t u = 0; u < n; u++) {
            if (fwd_off[u + 1] == fwd_off[u]) dangling_sum += rank[u];
        }
        double adjusted_base = base + damping * dangling_sum / (double)n;

        for (int64_t v = 0; v < n; v++) {
            double sum = 0.0;
            /* Iterate over in-neighbors of v using reverse CSR */
            int64_t rev_start = rev_off[v];
            int64_t rev_end   = rev_off[v + 1];
            for (int64_t j = rev_start; j < rev_end; j++) {
                int64_t u = rev_tgt[j];
                /* out_degree of u from forward CSR */
                int64_t out_deg = fwd_off[u + 1] - fwd_off[u];
                if (out_deg > 0) {
                    sum += rank[u] / (double)out_deg;
                }
            }
            rank_new[v] = adjusted_base + damping * sum;
        }
        /* Swap */
        double* tmp = rank;
        rank = rank_new;
        rank_new = tmp;
    }

    /* Build output table: _node (I64), _rank (F64) */
    ray_t* node_vec = ray_vec_new(RAY_I64, n);
    ray_t* rank_vec = ray_vec_new(RAY_F64, n);
    if (!node_vec || RAY_IS_ERR(node_vec) || !rank_vec || RAY_IS_ERR(rank_vec)) {
        ray_scratch_arena_reset(&arena);
        if (node_vec && !RAY_IS_ERR(node_vec)) ray_release(node_vec);
        if (rank_vec && !RAY_IS_ERR(rank_vec)) ray_release(rank_vec);
        return ray_error("oom", NULL);
    }

    int64_t* ndata = (int64_t*)ray_data(node_vec);
    double*  rdata = (double*)ray_data(rank_vec);
    for (int64_t i = 0; i < n; i++) {
        ndata[i] = i;
        rdata[i] = rank[i];
    }
    node_vec->len = n;
    rank_vec->len = n;

    ray_scratch_arena_reset(&arena);

    /* Package as table with named columns */
    ray_t* result = ray_table_new(2);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(node_vec);
        ray_release(rank_vec);
        return ray_error("oom", NULL);
    }
    result = ray_table_add_col(result, sym_intern_safe("_node", 5), node_vec);
    ray_release(node_vec);
    result = ray_table_add_col(result, sym_intern_safe("_rank", 5), rank_vec);
    ray_release(rank_vec);

    return result;
}

/* --------------------------------------------------------------------------
 * exec_connected_comp: connected components via label propagation.
 * Treats graph as undirected (uses both forward and reverse CSR).
 * O(diameter * |E|) time.
 * -------------------------------------------------------------------------- */
ray_t* exec_connected_comp(ray_graph_t* g, ray_op_t* op) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "connected components: the plan node has no graph extension");

    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel) return ray_error("schema", "connected components: no graph is bound to the plan node");

    int64_t n = rel->fwd.n_nodes;
    if (n <= 0) return ray_error("length", "graph.connected: graph must have at least one node, got %lld", (long long)n);
    { ray_t* sq = graph_require_square(rel, "graph.connected"); if (sq) return sq; }

    /* Arena for all scratch memory — freed in one shot */
    ray_scratch_arena_t arena;
    ray_scratch_arena_init(&arena);

    int64_t* label = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    if (!label) {
        ray_scratch_arena_reset(&arena);
        return ray_error("oom", NULL);
    }

    /* Initialize: each node is its own component */
    for (int64_t i = 0; i < n; i++) label[i] = i;

    int64_t* fwd_off = (int64_t*)ray_data(rel->fwd.offsets);
    int64_t* fwd_tgt = (int64_t*)ray_data(rel->fwd.targets);
    int64_t* rev_off = (int64_t*)ray_data(rel->rev.offsets);
    int64_t* rev_tgt = (int64_t*)ray_data(rel->rev.targets);

    /* Iterate until convergence */
    bool changed = true;
    while (changed) {
        if (ray_interrupted()) { ray_scratch_arena_reset(&arena); return ray_error("cancel", NULL); }
        changed = false;
        for (int64_t v = 0; v < n; v++) {
            int64_t min_label = label[v];
            /* Forward neighbors */
            for (int64_t j = fwd_off[v]; j < fwd_off[v + 1]; j++) {
                int64_t u = fwd_tgt[j];
                if (label[u] < min_label) min_label = label[u];
            }
            /* Reverse neighbors */
            for (int64_t j = rev_off[v]; j < rev_off[v + 1]; j++) {
                int64_t u = rev_tgt[j];
                if (label[u] < min_label) min_label = label[u];
            }
            if (min_label < label[v]) {
                label[v] = min_label;
                changed = true;
            }
        }
    }

    /* Build output table */
    ray_t* node_vec = ray_vec_new(RAY_I64, n);
    ray_t* comp_vec = ray_vec_new(RAY_I64, n);
    if (!node_vec || RAY_IS_ERR(node_vec) || !comp_vec || RAY_IS_ERR(comp_vec)) {
        ray_scratch_arena_reset(&arena);
        if (node_vec && !RAY_IS_ERR(node_vec)) ray_release(node_vec);
        if (comp_vec && !RAY_IS_ERR(comp_vec)) ray_release(comp_vec);
        return ray_error("oom", NULL);
    }

    int64_t* ndata = (int64_t*)ray_data(node_vec);
    int64_t* cdata = (int64_t*)ray_data(comp_vec);
    for (int64_t i = 0; i < n; i++) {
        ndata[i] = i;
        cdata[i] = label[i];
    }
    node_vec->len = n;
    comp_vec->len = n;

    ray_scratch_arena_reset(&arena);

    ray_t* result = ray_table_new(2);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(node_vec);
        ray_release(comp_vec);
        return ray_error("oom", NULL);
    }
    result = ray_table_add_col(result, sym_intern_safe("_node", 5), node_vec);
    ray_release(node_vec);
    result = ray_table_add_col(result, sym_intern_safe("_component", 10), comp_vec);
    ray_release(comp_vec);

    return result;
}

/* --------------------------------------------------------------------------
 * exec_dijkstra: weighted shortest path via Dijkstra's algorithm.
 * Uses a binary min-heap. Reads edge weights from CSR property table.
 * Returns table with _node (I64), _dist (F64), _depth (I64).
 * -------------------------------------------------------------------------- */

/* Min-heap entry for Dijkstra */
typedef struct {
    double   dist;
    int64_t  node;
} dijk_entry_t;

static void dijk_heap_push(dijk_entry_t* heap, int64_t* size,
                            double dist, int64_t node) {
    int64_t i = (*size)++;
    heap[i].dist = dist;
    heap[i].node = node;
    /* Sift up */
    while (i > 0) {
        int64_t parent = (i - 1) / 2;
        if (heap[parent].dist <= heap[i].dist) break;
        dijk_entry_t tmp = heap[parent];
        heap[parent] = heap[i];
        heap[i] = tmp;
        i = parent;
    }
}

static dijk_entry_t dijk_heap_pop(dijk_entry_t* heap, int64_t* size) {
    dijk_entry_t top = heap[0];
    (*size)--;
    if (*size > 0) {
        heap[0] = heap[*size];
        /* Sift down */
        int64_t i = 0;
        while (1) {
            int64_t left  = 2 * i + 1;
            int64_t right = 2 * i + 2;
            int64_t smallest = i;
            if (left  < *size && heap[left].dist  < heap[smallest].dist) smallest = left;
            if (right < *size && heap[right].dist < heap[smallest].dist) smallest = right;
            if (smallest == i) break;
            dijk_entry_t tmp = heap[i];
            heap[i] = heap[smallest];
            heap[smallest] = tmp;
            i = smallest;
        }
    }
    return top;
}

#ifdef DEBUG
/* Test seam of k-shortest (ops/internal.h). */
_Thread_local int64_t ray_kshort_work_for_test[RAY_KSHORT_NWORK];
_Thread_local int64_t ray_kshort_cancel_at_for_test[RAY_KSHORT_NWORK];
static void kshort_count(int kind, int64_t units) {
    int64_t was = ray_kshort_work_for_test[kind];
    int64_t at  = ray_kshort_cancel_at_for_test[kind];
    ray_kshort_work_for_test[kind] = was + units;
    if (was < at && was + units >= at) ray_request_interrupt();
}
#define KSHORT_COUNT(kind, units) kshort_count((kind), (units))
#else
#define KSHORT_COUNT(kind, units) ((void)0)
#endif

/* k-shortest polls for a cancel by the work done, not per pop or per edge:
 * an array element or an edge costs 1, a heap pop
 * KSHORT_POP_COST, and a poll comes once RAY_CANCEL_ROWS are spent, so a
 * search pops at most 64 entries between two.  Elements and edges are paid
 * for before a run of at most RAY_CANCEL_ROWS of them.  True: cancelled.
 * The per-node loops of dijkstra, astar, topsort, cluster_coeff and dfs
 * spend from a budget of 1 the same way (#3525): a node or a pop costs 1,
 * the edges it walks 1 each, with no poll among them (cluster_coeff also
 * pays for the edges of each neighbour it walks), so the first node
 * polls (a cancel raised before the call), then the first one after each
 * RAY_CANCEL_ROWS of work: an armed deadline is no longer a clock read per
 * node. */
#define KSHORT_POP_COST (RAY_CANCEL_ROWS / 64)
static inline bool kshort_spend(int64_t* budget, int64_t cost) {
    *budget -= cost;
    if (RAY_LIKELY(*budget > 0)) return false;
    *budget = RAY_CANCEL_ROWS;
    return ray_cancel_poll();
}

/* The end of the run of at most RAY_CANCEL_ROWS that starts at lo. */
static inline int64_t kshort_run_end(int64_t lo, int64_t end) {
    return end - lo > RAY_CANCEL_ROWS ? lo + RAY_CANCEL_ROWS : end;
}

/* Clear a mask.  False: cancelled. */
static bool kshort_mask_clear(bool* mask, int64_t len, int64_t* budget) {
    for (int64_t lo = 0, hi; lo < len; lo = hi) {
        hi = kshort_run_end(lo, len);
        if (kshort_spend(budget, hi - lo)) return false;
        KSHORT_COUNT(RAY_KSHORT_SETUP, hi - lo);
        memset(mask + lo, 0, (size_t)(hi - lo) * sizeof(bool));
    }
    return true;
}

/* Reusable Dijkstra with optional masks (for Yen's k-shortest), starting
 * at distance `start`.  Of parallel edges it takes the cheapest; a null
 * (NaN) weight never improves a distance, so such an edge is not used.
 * No edge from src_id to one of the n_next nodes `next` is used: while
 * src_id's edges are scanned their distance is -inf, which no edge
 * improves, so the scan needs no test of its own (a hub's parallel
 * edges to a blocked node all reach it).
 * False: cancelled, the arrays hold a partial search.  True: dist[dst_id]
 * is the distance, +inf when dst is not reachable (or only at a cost past
 * the largest double), and parent_edge[v] the CSR position of the edge into
 * v on the way to it. */
static bool dijkstra_masked(
    int64_t* fwd_off, int64_t* fwd_tgt, int64_t* fwd_row,
    double* weights, int64_t n,
    int64_t src_id, int64_t dst_id, double start,
    bool* node_mask,    /* NULL or bool[n]: true = blocked */
    const int64_t* next, int64_t n_next,   /* no edge src_id -> next[b] */
    double* dist,       /* pre-allocated double[n] */
    int64_t* parent,    /* pre-allocated int64_t[n] */
    int64_t* parent_edge, /* pre-allocated int64_t[n] */
    dijk_entry_t* heap, /* pre-allocated */
    bool* visited)      /* pre-allocated bool[n] */
{
    int64_t budget = RAY_CANCEL_ROWS;   /* work left before the next cancel poll */
    KSHORT_COUNT(RAY_KSHORT_SEARCHES, 1);
    for (int64_t lo = 0, hi; lo < n; lo = hi) {
        hi = kshort_run_end(lo, n);
        if (kshort_spend(&budget, hi - lo)) return false;
        KSHORT_COUNT(RAY_KSHORT_SETUP, hi - lo);
        for (int64_t i = lo; i < hi; i++) {
            dist[i] = INFINITY;
            parent[i] = -1;
            visited[i] = false;
        }
    }

    dist[src_id] = start;
    for (int64_t b = 0; b < n_next; b++) dist[next[b]] = -INFINITY;
    int64_t heap_size = 0;
    dijk_heap_push(heap, &heap_size, start, src_id);

    while (heap_size > 0) {
        KSHORT_COUNT(RAY_KSHORT_POPS, 1);
        dijk_entry_t top = dijk_heap_pop(heap, &heap_size);
        int64_t u = top.node;
        if (visited[u]) {
            if (kshort_spend(&budget, KSHORT_POP_COST)) return false;
            continue;
        }
        visited[u] = true;

        if (u == dst_id) break;

        int64_t lo = fwd_off[u], hi, end = fwd_off[u + 1];
        int64_t pop_cost = KSHORT_POP_COST;   /* paid with the first run */
        do {
            hi = kshort_run_end(lo, end);
            if (kshort_spend(&budget, pop_cost + hi - lo)) return false;
            pop_cost = 0;
            KSHORT_COUNT(RAY_KSHORT_EDGES, hi - lo);
            for (int64_t j = lo; j < hi; j++) {
                int64_t v = fwd_tgt[j];
                int64_t edge_row = fwd_row[j];
                double w = weights[edge_row];
                double new_dist = dist[u] + w;
                if (new_dist < dist[v]) {
                    /* the masks last: tested first, gcc 14 ran the loop 10% slower */
                    if (node_mask && node_mask[v]) continue;
                    dist[v] = new_dist;
                    parent[v] = u;
                    parent_edge[v] = j;
                    dijk_heap_push(heap, &heap_size, new_dist, v);
                }
            }
            lo = hi;
        } while (lo < end);
        if (u == src_id)   /* the first pop: src_id's edges are done */
            for (int64_t b = 0; b < n_next; b++) dist[next[b]] = INFINITY;
    }

    return true;
}

static bool kshort_check_weights(const double* w, int64_t nw, const int64_t* rows,
                                 int64_t m, int64_t row_end, int64_t* budget,
                                 int64_t* at, bool* neg);

/* The first of the m weights w[0..m) that is negative, into *at (-1: none).
 * Paid for and polled by the run of at most RAY_CANCEL_ROWS; read by a flag
 * per DIJK_FLAG_ROWS, so that the loop vectorizes and a negative weight near
 * the start ends the scan there.  False: cancelled. */
#define DIJK_FLAG_ROWS 1024
static bool dijk_first_negative(const double* w, int64_t m, int64_t* budget, int64_t* at) {
    *at = -1;
    for (int64_t lo = 0, hi; lo < m; lo = hi) {
        hi = kshort_run_end(lo, m);
        if (kshort_spend(budget, hi - lo)) return false;
        KSHORT_COUNT(RAY_KSHORT_SETUP, hi - lo);
        for (int64_t c = lo, ce; c < hi; c = ce) {
            ce = hi - c > DIJK_FLAG_ROWS ? c + DIJK_FLAG_ROWS : hi;
            uint64_t bad = 0;
            for (int64_t i = c; i < ce; i++) bad |= (uint64_t)(w[i] < 0.0);
            if (RAY_UNLIKELY(bad)) {
                for (int64_t i = c; i < ce; i++)
                    if (w[i] < 0.0) { *at = i; return true; }
            }
        }
    }
    return true;
}

/* *row is the row of a kept edge whose weight is negative, and the edges
 * before `from` read rows that hold no negative weight: lowers *row to the
 * lowest negative row that the edges from..m-1 read.  Stops at row 0, below
 * which there is none.  False: cancelled. */
static bool dijk_lowest_negative(const double* w, int64_t nw, const int64_t* rows,
                                 int64_t from, int64_t m, int64_t* budget, int64_t* row) {
    for (int64_t lo = from, hi; lo < m && *row > 0; lo = hi) {
        hi = kshort_run_end(lo, m);
        if (kshort_spend(budget, hi - lo)) return false;
        KSHORT_COUNT(RAY_KSHORT_SETUP, hi - lo);
        int64_t low = *row;
        for (int64_t i = lo; i < hi; i++) {
            int64_t r = rows[i];
            if (r < low && (uint64_t)r < (uint64_t)nw && w[r] < 0.0) low = r;
        }
        *row = low;
    }
    return true;
}

/* exec_dijkstra's heap orders by distance, then by hops: an entry's node
 * field holds the hops above DIJK_HOP_SHIFT and the node below, so that of
 * routes of equal cost the one of fewest hops is settled first (a zero
 * weight makes such ties common).  The hops are at most 255 (max_depth is a
 * uint8_t), and a node id needs fewer than DIJK_HOP_SHIFT bits. */
#define DIJK_HOP_SHIFT 56
#define DIJK_NODE_MASK (((int64_t)1 << DIJK_HOP_SHIFT) - 1)

/* A cost is never negative, -0.0 nor NaN (one starts at +0.0 and only grows
 * by weights checked not to be negative, and a NaN never improves a cost),
 * so its bits order as the cost does, and (cost, key) compares as one
 * 128-bit number, without a branch. */
static inline bool dijk_lex_less(const dijk_entry_t* a, const dijk_entry_t* b) {
    uint64_t ad, bd;
    memcpy(&ad, &a->dist, sizeof ad);
    memcpy(&bd, &b->dist, sizeof bd);
    return ((unsigned __int128)ad << 64 | (uint64_t)a->node) <
           ((unsigned __int128)bd << 64 | (uint64_t)b->node);
}

/* Forced inline: dijk_search is inlined twice (with and without a target),
 * and GCC then stops inlining these, the search's inner work, on its own. */
static inline __attribute__((always_inline)) void dijk_lex_push(dijk_entry_t* heap, int64_t* size, double dist, int64_t key) {
    dijk_entry_t x = { .dist = dist, .node = key };
    int64_t i = (*size)++;
    while (i > 0) {
        int64_t parent = (i - 1) / 2;
        if (!dijk_lex_less(&x, &heap[parent])) break;
        heap[i] = heap[parent];
        i = parent;
    }
    heap[i] = x;
}

static inline __attribute__((always_inline)) dijk_entry_t dijk_lex_pop(dijk_entry_t* heap, int64_t* size) {
    dijk_entry_t top = heap[0];
    int64_t n = --(*size);
    if (n > 0) {
        /* Sift the last entry down from the root, moving children up into
         * the hole rather than swapping: the per-pop cost of the wider key
         * compare stays below that of dijk_heap_pop. */
        dijk_entry_t x = heap[n];
        int64_t i = 0;
        for (;;) {
            int64_t c = 2 * i + 1;
            if (c >= n) break;
            if (c + 1 < n && dijk_lex_less(&heap[c + 1], &heap[c])) c++;
            if (!dijk_lex_less(&heap[c], &x)) break;
            heap[i] = heap[c];
            i = c;
        }
        heap[i] = x;
    }
    return top;
}

/* The hop-bounded search when the bound cut a route off (#3472).  A search
 * that keeps one distance per node does not expand a node past max_depth
 * hops; when the cheapest route into it took all of them, a dearer route
 * of fewer hops that would still reach further is lost.  This one goes by
 * layers instead: after layer k, dist[v] is the cost of the cheapest route
 * of at most k hops (+1e308: none) and depth[v] the fewest hops among such
 * routes.  A layer relaxes only the edges of the nodes the layer before
 * improved, each from the cost it had then, so it takes O(n + K*m) time;
 * cur (n entries, the heap's memory) and next (int64_t[n]) hold a layer's
 * nodes, queued[v] whether v is in next.  Polled for a cancel per layer and
 * per run of at most RAY_CANCEL_ROWS of work.
 *
 * With a target (lp not NULL, #3480), lp[v] (int64_t[n]) takes the node
 * whose edge last improved v in the current layer, and after layer k the
 * layer's improvements go to log[k], from the arena: log[k].v[i] reached
 * at cost log[k].d[i] in k hops from log[k].p[i] at the cost that node had
 * after layer k-1.  A path is read back from the target through these
 * states (dijk_layered_path), not through one parent per node, which the
 * next layer may overwrite.  Without a target lp is NULL and the caller's
 * constant folds the tracking away.  0: done, 1: cancelled, 2: out of
 * memory. */
typedef struct {
    int64_t* v;
    int64_t* p;
    double*  d;
    int64_t  n;
} dijk_layer_log_t;

static inline __attribute__((always_inline)) int dijk_layered_impl(
                         const int64_t* fwd_off, const int64_t* fwd_tgt,
                         const int64_t* fwd_row, const double* weights,
                         int64_t n, int64_t src_id, int64_t max_depth,
                         double* dist, int64_t* depth, bool* queued,
                         dijk_entry_t* cur, int64_t* next,
                         int64_t* lp, dijk_layer_log_t* log,
                         ray_scratch_arena_t* arena) {
    int64_t budget = RAY_CANCEL_ROWS;
    for (int64_t lo = 0, hi; lo < n; lo = hi) {
        hi = kshort_run_end(lo, n);
        if (kshort_spend(&budget, hi - lo)) return 1;
        for (int64_t i = lo; i < hi; i++) {
            dist[i] = 1e308;
            depth[i] = 0;
            queued[i] = false;
        }
    }
    dist[src_id] = 0.0;
    next[0] = src_id;
    int64_t n_next = 1;

    for (int64_t k = 1; k <= max_depth && n_next > 0; k++) {
        if (ray_cancel_poll()) return 1;
        budget = RAY_CANCEL_ROWS;
        /* the layer starts from the costs the layer before left */
        int64_t n_cur = n_next;
        for (int64_t lo = 0, hi; lo < n_cur; lo = hi) {
            hi = kshort_run_end(lo, n_cur);
            if (kshort_spend(&budget, hi - lo)) return 1;
            for (int64_t i = lo; i < hi; i++) {
                int64_t u = next[i];
                cur[i].dist = dist[u];
                cur[i].node = u;
                queued[u] = false;
            }
        }
        n_next = 0;
        for (int64_t c = 0; c < n_cur; c++) {
            int64_t u = cur[c].node;
            double du = cur[c].dist;
            int64_t lo = fwd_off[u], hi, end = fwd_off[u + 1];
            int64_t cost = 1;
            do {
                hi = kshort_run_end(lo, end);
                if (kshort_spend(&budget, cost + hi - lo)) return 1;
                cost = 0;
                for (int64_t j = lo; j < hi; j++) {
                    int64_t v = fwd_tgt[j];
                    double nd = du + weights[fwd_row[j]];
                    if (nd < dist[v]) {   /* a null (NaN) weight never improves */
                        dist[v] = nd;
                        depth[v] = k;
                        if (lp) lp[v] = u;
                        if (!queued[v]) { queued[v] = true; next[n_next++] = v; }
                    }
                }
                lo = hi;
            } while (lo < end);
        }
        if (lp) {
            /* one entry per node the layer improved: O(n_next) of the
             * layer's O(n_next + edges) */
            dijk_layer_log_t* L = &log[k];
            L->v = (int64_t*)ray_scratch_arena_push(arena, (size_t)(n_next ? n_next : 1) * sizeof(int64_t));
            L->p = (int64_t*)ray_scratch_arena_push(arena, (size_t)(n_next ? n_next : 1) * sizeof(int64_t));
            L->d = (double*)ray_scratch_arena_push(arena, (size_t)(n_next ? n_next : 1) * sizeof(double));
            if (!L->v || !L->p || !L->d) return 2;
            for (int64_t i = 0; i < n_next; i++) {
                int64_t v = next[i];
                L->v[i] = v;
                L->p[i] = lp[v];
                L->d[i] = dist[v];
            }
            L->n = n_next;
        }
    }
    return 0;
}

/* Without a target: no tracking (lp NULL folds away). */
static bool dijk_layered(const int64_t* fwd_off, const int64_t* fwd_tgt,
                         const int64_t* fwd_row, const double* weights,
                         int64_t n, int64_t src_id, int64_t max_depth,
                         double* dist, int64_t* depth, bool* queued,
                         dijk_entry_t* cur, int64_t* next) {
    return dijk_layered_impl(fwd_off, fwd_tgt, fwd_row, weights, n, src_id, max_depth,
                             dist, depth, queued, cur, next, NULL, NULL, NULL) == 0;
}

/* The path to dst that dijk_layered_impl logged, written from dst back to
 * the source into node/cost (node[0] = dst): a node v improved last in
 * layer k is v's entry in log[k], whose p was improved last in layer k-1
 * (the nodes a layer relaxes are those the layer before improved), so the
 * walk follows the states that produced dst's cost, at their own costs.
 * Each step scans one layer's log once.  The length (depth[dst] + 1). */
static int64_t dijk_layered_path(const dijk_layer_log_t* log, int64_t src_id,
                                 int64_t dst_id, const int64_t* depth,
                                 int64_t* node, double* cost) {
    int64_t v = dst_id, len = 0;
    for (int64_t k = depth[dst_id]; k > 0; k--) {
        const dijk_layer_log_t* L = &log[k];
        int64_t i = 0;
        while (i < L->n && L->v[i] != v) i++;
        assert(i < L->n);
        node[len] = v;
        cost[len++] = L->d[i];
        v = L->p[i];
    }
    assert(v == src_id);
    node[len] = src_id;
    cost[len++] = 0.0;
    return len;
}

/* exec_dijkstra's search, ordered by (cost, hops); it does not expand a
 * node at max_depth hops.  While no edge of such a node would improve a
 * cost, it runs as the unbounded search does, whose routes all fit the
 * bound then: its answer is the bounded one, and _depth the fewest hops of
 * the cheapest routes.  Once one would, the bound may have cut off a
 * cheaper route: *cut is set and dijk_layered answers instead (#3472).
 * It stops when dst (-1: none) is settled.  With a target, parent (not
 * NULL) takes the settled node whose edge set each cost: there is one
 * state per node while nothing is cut, so following it from dst gives the
 * route of dst's cost and depth.  Without one the caller passes NULL and
 * the store folds away.  False: cancelled. */
static inline __attribute__((always_inline)) bool dijk_search(
        const int64_t* fwd_off, const int64_t* fwd_tgt, const int64_t* fwd_row,
        const double* weights, int64_t src_id, int64_t dst_id, int64_t max_depth,
        double* dist, int64_t* depth, bool* visited, dijk_entry_t* heap,
        int64_t* parent, bool* cut) {
    int64_t heap_size = 0;
    dijk_lex_push(heap, &heap_size, 0.0, src_id);
    int64_t budget = 1;
    while (heap_size > 0) {
        if (kshort_spend(&budget, 1)) return false;
        dijk_entry_t top = dijk_lex_pop(heap, &heap_size);
        int64_t u = top.node & DIJK_NODE_MASK;
        if (visited[u]) continue;
        visited[u] = true;

        if (u == dst_id) break;  /* early exit if destination reached */

        double du = dist[u];
        int64_t hu = depth[u];
        budget -= fwd_off[u + 1] - fwd_off[u];
        if (hu >= max_depth) {
            for (int64_t j = fwd_off[u]; j < fwd_off[u + 1]; j++)
                if (du + weights[fwd_row[j]] < dist[fwd_tgt[j]]) { *cut = true; return true; }
            continue;
        }

        int64_t hv = hu + 1;
        int64_t key = (int64_t)((uint64_t)hv << DIJK_HOP_SHIFT);   /* hops past 127 set the top bit */
        for (int64_t j = fwd_off[u]; j < fwd_off[u + 1]; j++) {
            int64_t v = fwd_tgt[j];
            int64_t edge_row = fwd_row[j];
            double w = weights[edge_row];
            double new_dist = du + w;
            /* an unreached node has depth 0, so the tie arm skips it */
            if (new_dist < dist[v] || (new_dist == dist[v] && hv < depth[v])) {
                dist[v] = new_dist;
                depth[v] = hv;
                if (parent) parent[v] = u;
                dijk_lex_push(heap, &heap_size, new_dist, key | v);
            }
        }
    }
    return true;
}

/* The {_node, _dist, _depth} table of exec_dijkstra, taking the columns. */
static ray_t* dijk_table(ray_t* node_vec, ray_t* dist_vec, ray_t* depth_vec) {
    ray_t* result = ray_table_new(3);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(node_vec);
        ray_release(dist_vec);
        ray_release(depth_vec);
        return ray_error("oom", NULL);
    }
    result = ray_table_add_col(result, sym_intern_safe("_node", 5), node_vec);
    ray_release(node_vec);
    result = ray_table_add_col(result, sym_intern_safe("_dist", 5), dist_vec);
    ray_release(dist_vec);
    result = ray_table_add_col(result, sym_intern_safe("_depth", 6), depth_vec);
    ray_release(depth_vec);
    return result;
}

/* exec_dijkstra with a target (#3480): the cheapest route from src to dst
 * within max_depth hops, one row per node in order, _dist the cost along
 * it and _depth the hops; `range` when no route fits.  dist, depth,
 * visited and heap are set up as for the search; the caller resets the
 * arena.  Kept out of exec_dijkstra so the call without a target keeps
 * its code. */
static __attribute__((noinline)) ray_t* dijk_route(
        const int64_t* fwd_off, const int64_t* fwd_tgt, const int64_t* fwd_row,
        const double* weights, int64_t n, int64_t src_id, int64_t dst_id,
        int64_t max_depth, double* dist, int64_t* depth, bool* visited,
        dijk_entry_t* heap, ray_scratch_arena_t* arena) {
    /* parent is written only here, and read only along the route: no fill */
    int64_t* parent = (int64_t*)ray_scratch_arena_push(arena, (size_t)n * sizeof(int64_t));
    if (!parent) return ray_error("oom", NULL);

    bool cut = false;
    if (!dijk_search(fwd_off, fwd_tgt, fwd_row, weights, src_id, dst_id, max_depth,
                     dist, depth, visited, heap, parent, &cut))
        return ray_error("cancel", NULL);

    /* the route from dst back to src (dst first), at most max_depth + 1
     * <= 256 nodes */
    int64_t path_node[256];
    double  path_cost[256];
    int64_t path_len = 0;

    if (cut) {
        /* the logged states, not parent[]: a later layer may overwrite a
         * node's parent while the route to dst still runs through its
         * earlier, dearer state of fewer hops */
        int64_t* next = (int64_t*)ray_scratch_arena_push(arena, (size_t)n * sizeof(int64_t));
        if (!next) return ray_error("oom", NULL);
        dijk_layer_log_t log[256];
        int rc = dijk_layered_impl(fwd_off, fwd_tgt, fwd_row, weights, n, src_id, max_depth,
                                   dist, depth, visited, heap, next, parent, log, arena);
        if (rc != 0) return ray_error(rc == 1 ? "cancel" : "oom", NULL);
        if (dist[dst_id] < 1e308)
            path_len = dijk_layered_path(log, src_id, dst_id, depth, path_node, path_cost);
    } else if (visited[dst_id]) {
        /* dst settled: its cost and depth are final, and so are those of
         * every node parent[] leads through, settled before it */
        int64_t v = dst_id;
        for (;;) {
            assert(path_len <= max_depth);
            path_node[path_len] = v;
            path_cost[path_len++] = dist[v];
            if (v == src_id) break;
            v = parent[v];
        }
    }

    if (path_len == 0)
        return ray_error("range", "graph.dijkstra: no path from %lld to %lld within max-depth %lld",
                         (long long)src_id, (long long)dst_id, (long long)max_depth);

    ray_t* node_vec  = ray_vec_new(RAY_I64, path_len);
    ray_t* dist_vec  = ray_vec_new(RAY_F64, path_len);
    ray_t* depth_vec = ray_vec_new(RAY_I64, path_len);
    if (!node_vec || RAY_IS_ERR(node_vec) ||
        !dist_vec || RAY_IS_ERR(dist_vec) ||
        !depth_vec || RAY_IS_ERR(depth_vec)) {
        if (node_vec && !RAY_IS_ERR(node_vec)) ray_release(node_vec);
        if (dist_vec && !RAY_IS_ERR(dist_vec)) ray_release(dist_vec);
        if (depth_vec && !RAY_IS_ERR(depth_vec)) ray_release(depth_vec);
        return ray_error("oom", NULL);
    }
    int64_t* ndata = (int64_t*)ray_data(node_vec);
    double*  ddata = (double*)ray_data(dist_vec);
    int64_t* hdata = (int64_t*)ray_data(depth_vec);
    for (int64_t i = 0; i < path_len; i++) {
        ndata[i] = path_node[path_len - 1 - i];
        ddata[i] = path_cost[path_len - 1 - i];
        hdata[i] = i;
    }
    node_vec->len = path_len;
    dist_vec->len = path_len;
    depth_vec->len = path_len;
    return dijk_table(node_vec, dist_vec, depth_vec);
}

ray_t* exec_dijkstra(ray_graph_t* g, ray_op_t* op,
                             ray_t* src_val, ray_t* dst_val) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "dijkstra: the plan node has no graph extension");

    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel) return ray_error("schema", "dijkstra: no graph is bound to the plan node");
    if (!rel->fwd.props) return ray_error("schema", "dijkstra: the graph has no edge properties; build it with a weight column"); /* need edge properties */

    int64_t n = rel->fwd.n_nodes;
    int64_t m = rel->fwd.n_edges;
    uint8_t max_depth = ext->graph.max_depth;
    int64_t src_id = ray_is_atom(src_val) ? src_val->i64 : ((int64_t*)ray_data(src_val))[0];
    int64_t dst_id = !dst_val ? -1 : ray_is_atom(dst_val) ? dst_val->i64 : ((int64_t*)ray_data(dst_val))[0];

    if (src_id < 0 || src_id >= n) return ray_error("range", "graph.dijkstra: src node id must be in 0..%lld, got %lld", (long long)(n - 1), (long long)src_id);
    if (dst_id != -1 && (dst_id < 0 || dst_id >= n)) return ray_error("range", "graph.dijkstra: dst node id must be in 0..%lld, got %lld", (long long)(n - 1), (long long)dst_id);
    if (n > DIJK_NODE_MASK) return ray_error("limit", "graph.dijkstra: more than %lld nodes", (long long)DIJK_NODE_MASK);

    /* Find weight column in edge properties */
    int64_t weight_sym = ext->graph.weight_col_sym;
    ray_t* props = rel->fwd.props;
    ray_t* weight_vec = ray_table_col(props, weight_sym);
    if (weight_vec && RAY_IS_ERR(weight_vec)) return weight_vec;
    if (!weight_vec) return ray_error("schema", "dijkstra: the edge properties have no weight column");
    if (weight_vec->type != RAY_F64) return ray_error("schema", "dijkstra: the weight column must be F64");
    double* weights = (double*)ray_data(weight_vec);
    int64_t n_weights = weight_vec->len;

    /* a saved CSR may come back without its rowmap (src/store/csr.c) */
    if (!rel->fwd.rowmap || rel->fwd.rowmap->type != RAY_I64 || rel->fwd.rowmap->len < m)
        return ray_error("schema", "dijkstra: the graph has no I64 edge row map for its %lld edges", (long long)m);
    int64_t* fwd_row = (int64_t*)ray_data(rel->fwd.rowmap);

    /* Dijkstra requires non-negative edge weights: those of the edges the
     * graph kept, which read the weight rows the rowmap names, not the
     * first m rows once the build dropped some.  A negative one is named by
     * its row of the table, the lowest when there are several.  Once per
     * column that passes, remembered with k-shortest's (csr.h). */
    if (!ray_csr_weights_ok(&rel->fwd, weight_vec)) {
        int64_t budget = RAY_CANCEL_ROWS, bad = -1, row = -1;
        bool neg = false;
        if (m > 0 && ray_csr_row_end(&rel->fwd) == m && m <= n_weights) {
            /* the build kept all of its m rows, each once (csr.c): the
             * edges read rows 0..m-1, and the first negative is the lowest */
            if (!dijk_first_negative(weights, m, &budget, &row))
                return ray_error("cancel", NULL);
        } else {
            if (!kshort_check_weights(weights, n_weights, fwd_row, m, ray_csr_row_end(&rel->fwd),
                                      &budget, &bad, &neg))
                return ray_error("cancel", NULL);
            if (bad >= 0 && !neg)
                return ray_error("schema", "dijkstra: edge %lld reads weight row %lld, the column has %lld rows",
                                 (long long)bad, (long long)fwd_row[bad], (long long)n_weights);
            /* bad is the first edge, in storage order, of a negative weight:
             * the ones before it read none */
            row = bad >= 0 ? fwd_row[bad] : -1;
            if (row > 0 && !dijk_lowest_negative(weights, n_weights, fwd_row, bad + 1, m, &budget, &row))
                return ray_error("cancel", NULL);
        }
        if (row >= 0) {
            char t[32];
            ray_snprintf_c(t, sizeof t, "%g", weights[row]);
            return ray_error("domain", "graph.dijkstra: edge weights must be non-negative, got %s at edge %lld", t, (long long)row);
        }
        ray_csr_set_weights_ok(&rel->fwd, weight_vec);
    }

    /* Allocate working arrays.
     * Heap capacity = max(n, m) + 1: each edge relaxation can push one entry,
     * and with lazy deletion (visited check on pop) the heap can grow up to m. */
    int64_t heap_cap = (m > n ? m : n) + 1;

    /* Arena for all scratch memory — freed in one shot */
    ray_scratch_arena_t arena;
    ray_scratch_arena_init(&arena);

    double*  dist    = (double*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(double));
    bool*    visited = (bool*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(bool));
    int64_t* depth   = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    dijk_entry_t* heap = (dijk_entry_t*)ray_scratch_arena_push(&arena,
                              (size_t)heap_cap * sizeof(dijk_entry_t));
    if (!dist || !visited || !depth || !heap) {
        ray_scratch_arena_reset(&arena);
        return ray_error("oom", NULL);
    }
    memset(visited, 0, (size_t)n * sizeof(bool));
    memset(depth, 0, (size_t)n * sizeof(int64_t));

    for (int64_t i = 0; i < n; i++) {
        dist[i] = 1e308;  /* infinity */
    }
    dist[src_id] = 0.0;

    int64_t* fwd_off = (int64_t*)ray_data(rel->fwd.offsets);
    int64_t* fwd_tgt = (int64_t*)ray_data(rel->fwd.targets);

    /* With a target the result is the route to it (#3480), built apart so
     * that the call without one keeps its code; marked unlikely, else clang
     * spills dist in the collect loop below */
    if (RAY_UNLIKELY(dst_id >= 0)) {
        ray_t* r = dijk_route(fwd_off, fwd_tgt, fwd_row, weights, n, src_id, dst_id,
                              max_depth, dist, depth, visited, heap, &arena);
        ray_scratch_arena_reset(&arena);
        return r;
    }

    bool cut = false;
    if (!dijk_search(fwd_off, fwd_tgt, fwd_row, weights, src_id, -1, max_depth,
                     dist, depth, visited, heap, NULL, &cut)) {
        ray_scratch_arena_reset(&arena);
        return ray_error("cancel", NULL);
    }

    if (cut) {
        int64_t* next = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
        if (!next) { ray_scratch_arena_reset(&arena); return ray_error("oom", NULL); }
        if (!dijk_layered(fwd_off, fwd_tgt, fwd_row, weights, n, src_id, max_depth,
                          dist, depth, visited, heap, next)) {
            ray_scratch_arena_reset(&arena);
            return ray_error("cancel", NULL);
        }
    }

    /* Collect reachable nodes */
    int64_t count = 0;
    for (int64_t i = 0; i < n; i++) {
        if (dist[i] < 1e308) count++;
    }

    ray_t* node_vec  = ray_vec_new(RAY_I64, count);
    ray_t* dist_vec  = ray_vec_new(RAY_F64, count);
    ray_t* depth_vec = ray_vec_new(RAY_I64, count);
    if (!node_vec || RAY_IS_ERR(node_vec) ||
        !dist_vec || RAY_IS_ERR(dist_vec) ||
        !depth_vec || RAY_IS_ERR(depth_vec)) {
        ray_scratch_arena_reset(&arena);
        if (node_vec && !RAY_IS_ERR(node_vec)) ray_release(node_vec);
        if (dist_vec && !RAY_IS_ERR(dist_vec)) ray_release(dist_vec);
        if (depth_vec && !RAY_IS_ERR(depth_vec)) ray_release(depth_vec);
        return ray_error("oom", NULL);
    }

    int64_t* ndata = (int64_t*)ray_data(node_vec);
    double*  ddata = (double*)ray_data(dist_vec);
    int64_t* hdata = (int64_t*)ray_data(depth_vec);
    int64_t idx = 0;
    for (int64_t i = 0; i < n; i++) {
        if (dist[i] < 1e308) {
            ndata[idx] = i;
            ddata[idx] = dist[i];
            hdata[idx] = depth[i];
            idx++;
        }
    }
    node_vec->len = count;
    dist_vec->len = count;
    depth_vec->len = count;

    ray_scratch_arena_reset(&arena);
    return dijk_table(node_vec, dist_vec, depth_vec);
}

/* exec_wco_join: Worst-Case Optimal Join via general Leapfrog Triejoin */
ray_t* exec_wco_join(ray_graph_t* g, ray_op_t* op) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "wco join: the plan node has no graph extension");

    ray_rel_t** rels = (ray_rel_t**)ext->wco.rels;
    uint8_t n_rels = ext->wco.n_rels;
    uint8_t n_vars = ext->wco.n_vars;

    if (!rels || n_rels == 0) return ray_error("schema", "wco join: no relations to join");
    if (n_vars > LFTJ_MAX_VARS) return ray_error("nyi", "wco join: more variables than the join supports");

    /* Validate sorted CSR (both fwd and rev, since LFTJ may use either) */
    for (uint8_t r = 0; r < n_rels; r++) {
        if (!rels[r] || !rels[r]->fwd.sorted || !rels[r]->rev.sorted)
            return ray_error("domain", "graph.wco-join: relation %lld must have sorted fwd and rev CSR adjacency", (long long)r);
    }

    /* Build binding plan */
    lftj_enum_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    if (!lftj_build_default_plan(&ctx, rels, n_rels, n_vars))
        return ray_error("nyi", "wco join: no join plan for these relations");

    /* Allocate output buffers */
    int64_t out_cap = 4096;
    ray_t* col_data_block;
    int64_t** col_data = (int64_t**)scratch_alloc(&col_data_block,
                              (size_t)n_vars * sizeof(int64_t*));
    if (!col_data) {
        scratch_free(col_data_block);
        return ray_error("oom", NULL);
    }

    for (uint8_t v = 0; v < n_vars; v++) {
        ray_t* h = ray_alloc((size_t)out_cap * sizeof(int64_t));
        if (!h) {
            for (uint8_t j = 0; j < v; j++) ray_free(ctx.buf_hdrs[j]);
            scratch_free(col_data_block);
            return ray_error("oom", NULL);
        }
        ctx.buf_hdrs[v] = h;
        col_data[v] = (int64_t*)ray_data(h);
    }

    ctx.col_data = col_data;
    ctx.out_count = 0;
    ctx.out_cap = out_cap;
    ctx.oom = false;
    ctx.cancelled = false;

    /* Run general LFTJ enumeration */
    lftj_enumerate(&ctx, 0);

    if (ctx.cancelled) {
        for (uint8_t v = 0; v < n_vars; v++) ray_free(ctx.buf_hdrs[v]);
        scratch_free(col_data_block);
        return ray_error("cancel", NULL);
    }
    if (ctx.oom) {
        for (uint8_t v = 0; v < n_vars; v++) ray_free(ctx.buf_hdrs[v]);
        scratch_free(col_data_block);
        return ray_error("oom", NULL);
    }

    /* Build output table */
    ray_t* result = ray_table_new(n_vars);
    if (!result || RAY_IS_ERR(result)) {
        for (uint8_t v = 0; v < n_vars; v++) ray_free(ctx.buf_hdrs[v]);
        scratch_free(col_data_block);
        return ray_error("oom", NULL);
    }

    for (uint8_t v = 0; v < n_vars; v++) {
        ray_t* vec = ray_vec_from_raw(RAY_I64, ctx.col_data[v], ctx.out_count);
        ray_free(ctx.buf_hdrs[v]);
        if (!vec || RAY_IS_ERR(vec)) {
            ray_error_free(vec);   /* the failed copy's error, owned here */
            for (uint8_t j = v + 1; j < n_vars; j++) ray_free(ctx.buf_hdrs[j]);
            scratch_free(col_data_block);
            ray_release(result);
            return ray_error("oom", NULL);
        }
        char name_buf[12];
        int n = snprintf(name_buf, sizeof(name_buf), "_v%d", v);
        int64_t name_id = ray_sym_intern(name_buf, (size_t)n);
        ray_t* new_result = ray_table_add_col(result, name_id, vec);
        ray_release(vec);
        if (!new_result || RAY_IS_ERR(new_result)) {
            for (uint8_t j = v + 1; j < n_vars; j++) ray_free(ctx.buf_hdrs[j]);
            scratch_free(col_data_block);
            /* result consumed by add_col */
            return new_result ? new_result : ray_error("oom", NULL);
        }
        result = new_result;
    }

    scratch_free(col_data_block);
    return result;
}

/* --------------------------------------------------------------------------
 * exec_louvain: community detection via Louvain modularity optimization.
 * Pass 1 only (no graph contraction).
 * Maximizes modularity Q = (1/2m) * SUM[(A_ij - k_i*k_j/2m) * delta(c_i, c_j)]
 * Treats graph as undirected. Uses forward+reverse CSR.
 * -------------------------------------------------------------------------- */
ray_t* exec_louvain(ray_graph_t* g, ray_op_t* op) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "louvain: the plan node has no graph extension");

    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel) return ray_error("schema", "louvain: no graph is bound to the plan node");

    int64_t n = rel->fwd.n_nodes;
    int64_t m = rel->fwd.n_edges;
    uint16_t max_iter = ext->graph.max_iter;

    if (n <= 0) return ray_error("length", "graph.louvain: graph must have at least one node, got %lld", (long long)n);
    { ray_t* sq = graph_require_square(rel, "graph.louvain"); if (sq) return sq; }

    /* Arena for all scratch memory — freed in one shot */
    ray_scratch_arena_t arena;
    ray_scratch_arena_init(&arena);

    int64_t* community = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    int64_t* degree    = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    int64_t* comm_tot  = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    if (!community || !degree || !comm_tot) {
        ray_scratch_arena_reset(&arena);
        return ray_error("oom", NULL);
    }

    int64_t* fwd_off = (int64_t*)ray_data(rel->fwd.offsets);
    int64_t* fwd_tgt = (int64_t*)ray_data(rel->fwd.targets);
    int64_t* rev_off = (int64_t*)ray_data(rel->rev.offsets);
    int64_t* rev_tgt = (int64_t*)ray_data(rel->rev.targets);

    /* Initialize: each node in its own community */
    for (int64_t i = 0; i < n; i++) {
        community[i] = i;
        degree[i] = (fwd_off[i+1] - fwd_off[i]) + (rev_off[i+1] - rev_off[i]);
        comm_tot[i] = degree[i];
    }

    double two_m = (double)(2 * m);
    if (two_m == 0) two_m = 1;

    /* Scratch space for per-community edge counts (reused across iterations).
     * k_i_in[c] = number of edges from node v to community c. */
    int64_t* k_i_in = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    /* Track which communities were touched so we can reset k_i_in efficiently */
    int64_t* touched = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    if (!k_i_in || !touched) {
        ray_scratch_arena_reset(&arena);
        return ray_error("oom", NULL);
    }
    memset(k_i_in, 0, (size_t)n * sizeof(int64_t));

    for (uint16_t iter = 0; iter < max_iter; iter++) {
        if (ray_interrupted()) { ray_scratch_arena_reset(&arena); return ray_error("cancel", NULL); }
        bool moved = false;
        for (int64_t v = 0; v < n; v++) {
            int64_t old_comm = community[v];
            int64_t n_touched = 0;

            /* Aggregate edges per neighbor community (forward + reverse) */
            for (int64_t j = fwd_off[v]; j < fwd_off[v + 1]; j++) {
                int64_t c = community[fwd_tgt[j]];
                if (c == old_comm) continue;
                if (k_i_in[c] == 0) touched[n_touched++] = c;
                k_i_in[c]++;
            }
            for (int64_t j = rev_off[v]; j < rev_off[v + 1]; j++) {
                int64_t c = community[rev_tgt[j]];
                if (c == old_comm) continue;
                if (k_i_in[c] == 0) touched[n_touched++] = c;
                k_i_in[c]++;
            }

            /* Evaluate modularity gain for each candidate community.
             * delta_Q = k_i_in[c] / two_m - (sigma_tot[c] * k_v) / (two_m * two_m) */
            int64_t best_comm = old_comm;
            double best_gain = 0.0;
            double k_v = (double)degree[v];

            for (int64_t t = 0; t < n_touched; t++) {
                int64_t c = touched[t];
                double sigma_tot = (double)comm_tot[c];
                double gain = (double)k_i_in[c] / two_m
                            - (sigma_tot * k_v) / (two_m * two_m);
                if (gain > best_gain) {
                    best_gain = gain;
                    best_comm = c;
                }
            }

            /* Reset k_i_in for touched communities */
            for (int64_t t = 0; t < n_touched; t++) {
                k_i_in[touched[t]] = 0;
            }

            if (best_comm != old_comm) {
                comm_tot[old_comm] -= degree[v];
                comm_tot[best_comm] += degree[v];
                community[v] = best_comm;
                moved = true;
            }
        }
        if (!moved) break;
    }

    /* Normalize community IDs to 0..k-1 */
    int64_t* remap = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    if (!remap) {
        ray_scratch_arena_reset(&arena);
        return ray_error("oom", NULL);
    }
    for (int64_t i = 0; i < n; i++) remap[i] = -1;
    int64_t next_id = 0;
    for (int64_t i = 0; i < n; i++) {
        int64_t c = community[i];
        if (remap[c] < 0) remap[c] = next_id++;
        community[i] = remap[c];
    }

    /* Build output table */
    ray_t* node_vec = ray_vec_new(RAY_I64, n);
    ray_t* comm_vec = ray_vec_new(RAY_I64, n);
    if (!node_vec || RAY_IS_ERR(node_vec) || !comm_vec || RAY_IS_ERR(comm_vec)) {
        ray_scratch_arena_reset(&arena);
        if (node_vec && !RAY_IS_ERR(node_vec)) ray_release(node_vec);
        if (comm_vec && !RAY_IS_ERR(comm_vec)) ray_release(comm_vec);
        return ray_error("oom", NULL);
    }

    int64_t* ndata = (int64_t*)ray_data(node_vec);
    int64_t* cdata = (int64_t*)ray_data(comm_vec);
    for (int64_t i = 0; i < n; i++) {
        ndata[i] = i;
        cdata[i] = community[i];
    }
    node_vec->len = n;
    comm_vec->len = n;

    ray_scratch_arena_reset(&arena);

    ray_t* result = ray_table_new(2);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(node_vec);
        ray_release(comm_vec);
        return ray_error("oom", NULL);
    }
    result = ray_table_add_col(result, sym_intern_safe("_node", 5), node_vec);
    ray_release(node_vec);
    result = ray_table_add_col(result, sym_intern_safe("_community", 10), comm_vec);
    ray_release(comm_vec);

    return result;
}

/* --------------------------------------------------------------------------
 * exec_degree_cent: in/out/total degree from CSR offsets. O(n).
 * -------------------------------------------------------------------------- */
ray_t* exec_degree_cent(ray_graph_t* g, ray_op_t* op) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "degree centrality: the plan node has no graph extension");

    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel) return ray_error("schema", "degree centrality: no graph is bound to the plan node");

    int64_t n = rel->fwd.n_nodes;
    if (n <= 0) return ray_error("length", "graph.degree: graph must have at least one node, got %lld", (long long)n);
    { ray_t* sq = graph_require_square(rel, "graph.degree"); if (sq) return sq; }

    int64_t* fwd_off = (int64_t*)ray_data(rel->fwd.offsets);
    int64_t* rev_off = (int64_t*)ray_data(rel->rev.offsets);

    ray_t* node_vec = ray_vec_new(RAY_I64, n);
    ray_t* in_vec   = ray_vec_new(RAY_I64, n);
    ray_t* out_vec  = ray_vec_new(RAY_I64, n);
    ray_t* deg_vec  = ray_vec_new(RAY_I64, n);
    if (!node_vec || RAY_IS_ERR(node_vec) ||
        !in_vec   || RAY_IS_ERR(in_vec)   ||
        !out_vec  || RAY_IS_ERR(out_vec)  ||
        !deg_vec  || RAY_IS_ERR(deg_vec)) {
        if (node_vec && !RAY_IS_ERR(node_vec)) ray_release(node_vec);
        if (in_vec   && !RAY_IS_ERR(in_vec))   ray_release(in_vec);
        if (out_vec  && !RAY_IS_ERR(out_vec))  ray_release(out_vec);
        if (deg_vec  && !RAY_IS_ERR(deg_vec))  ray_release(deg_vec);
        return ray_error("oom", NULL);
    }

    int64_t* ndata   = (int64_t*)ray_data(node_vec);
    int64_t* in_data = (int64_t*)ray_data(in_vec);
    int64_t* out_data= (int64_t*)ray_data(out_vec);
    int64_t* deg_data= (int64_t*)ray_data(deg_vec);

    for (int64_t i = 0; i < n; i++) {
        ndata[i]    = i;
        out_data[i] = fwd_off[i + 1] - fwd_off[i];
        in_data[i]  = rev_off[i + 1] - rev_off[i];
        deg_data[i] = out_data[i] + in_data[i];
    }
    node_vec->len = n;
    in_vec->len   = n;
    out_vec->len  = n;
    deg_vec->len  = n;

    ray_t* result = ray_table_new(4);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(node_vec); ray_release(in_vec);
        ray_release(out_vec);  ray_release(deg_vec);
        return ray_error("oom", NULL);
    }
    result = ray_table_add_col(result, sym_intern_safe("_node", 5), node_vec);
    ray_release(node_vec);
    result = ray_table_add_col(result, sym_intern_safe("_in_degree", 10), in_vec);
    ray_release(in_vec);
    result = ray_table_add_col(result, sym_intern_safe("_out_degree", 11), out_vec);
    ray_release(out_vec);
    result = ray_table_add_col(result, sym_intern_safe("_degree", 7), deg_vec);
    ray_release(deg_vec);

    return result;
}

/* --------------------------------------------------------------------------
 * exec_topsort: topological sort via Kahn's algorithm. O(n+m).
 * Returns error if graph contains a cycle.
 * -------------------------------------------------------------------------- */
ray_t* exec_topsort(ray_graph_t* g, ray_op_t* op) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "topsort: the plan node has no graph extension");

    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel) return ray_error("schema", "topsort: no graph is bound to the plan node");

    int64_t n = rel->fwd.n_nodes;
    if (n <= 0) return ray_error("length", "graph.topsort: graph must have at least one node, got %lld", (long long)n);
    { ray_t* sq = graph_require_square(rel, "graph.topsort"); if (sq) return sq; }

    int64_t* fwd_off = (int64_t*)ray_data(rel->fwd.offsets);
    int64_t* fwd_tgt = (int64_t*)ray_data(rel->fwd.targets);
    int64_t* rev_off = (int64_t*)ray_data(rel->rev.offsets);

    ray_scratch_arena_t arena;
    ray_scratch_arena_init(&arena);

    int64_t* in_deg = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    int64_t* queue  = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    int64_t* order  = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    if (!in_deg || !queue || !order) {
        ray_scratch_arena_reset(&arena);
        return ray_error("oom", NULL);
    }

    /* Compute in-degrees from reverse CSR */
    for (int64_t i = 0; i < n; i++)
        in_deg[i] = rev_off[i + 1] - rev_off[i];

    /* Enqueue zero-degree nodes */
    int64_t head = 0, tail = 0;
    for (int64_t i = 0; i < n; i++) {
        if (in_deg[i] == 0) queue[tail++] = i;
    }

    /* BFS — decrement in-degrees, enqueue new zeros */
    int64_t count = 0;
    int64_t budget = 1;
    while (head < tail) {
        if (kshort_spend(&budget, 1)) { ray_scratch_arena_reset(&arena); return ray_error("cancel", NULL); }
        int64_t v = queue[head++];
        order[v] = count++;

        int64_t start = fwd_off[v];
        int64_t end   = fwd_off[v + 1];
        budget -= end - start;
        for (int64_t j = start; j < end; j++) {
            int64_t u = fwd_tgt[j];
            if (--in_deg[u] == 0) queue[tail++] = u;
        }
    }

    /* Cycle detection: not all nodes processed */
    if (count < n) {
        ray_scratch_arena_reset(&arena);
        return ray_error("domain", "graph.topsort: graph must be acyclic, cycle leaves %lld of %lld nodes unordered", (long long)(n - count), (long long)n);  /* cycle detected */
    }

    /* Build result */
    ray_t* node_vec  = ray_vec_new(RAY_I64, n);
    ray_t* order_vec = ray_vec_new(RAY_I64, n);
    if (!node_vec || RAY_IS_ERR(node_vec) || !order_vec || RAY_IS_ERR(order_vec)) {
        ray_scratch_arena_reset(&arena);
        if (node_vec && !RAY_IS_ERR(node_vec)) ray_release(node_vec);
        if (order_vec && !RAY_IS_ERR(order_vec)) ray_release(order_vec);
        return ray_error("oom", NULL);
    }

    int64_t* ndata = (int64_t*)ray_data(node_vec);
    int64_t* odata = (int64_t*)ray_data(order_vec);
    for (int64_t i = 0; i < n; i++) {
        ndata[i] = i;
        odata[i] = order[i];
    }
    node_vec->len  = n;
    order_vec->len = n;

    ray_scratch_arena_reset(&arena);

    ray_t* result = ray_table_new(2);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(node_vec); ray_release(order_vec);
        return ray_error("oom", NULL);
    }
    result = ray_table_add_col(result, sym_intern_safe("_node", 5), node_vec);
    ray_release(node_vec);
    result = ray_table_add_col(result, sym_intern_safe("_order", 6), order_vec);
    ray_release(order_vec);

    return result;
}

/* --------------------------------------------------------------------------
 * exec_cluster_coeff: clustering coefficient via triangle counting. O(n*d^2).
 * For each node v, count triangles among undirected neighbors using bitset.
 * -------------------------------------------------------------------------- */
ray_t* exec_cluster_coeff(ray_graph_t* g, ray_op_t* op) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "clustering coefficient: the plan node has no graph extension");

    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel) return ray_error("schema", "clustering coefficient: no graph is bound to the plan node");

    int64_t n = rel->fwd.n_nodes;
    if (n <= 0) return ray_error("length", "graph.cluster: graph must have at least one node, got %lld", (long long)n);
    { ray_t* sq = graph_require_square(rel, "graph.cluster"); if (sq) return sq; }

    ray_scratch_arena_t arena;
    ray_scratch_arena_init(&arena);

    /* Scratch: merged neighbor list per node (max possible size = n) */
    int64_t* nbrs = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    /* Scratch: quick-lookup set for neighbor checking */
    uint8_t* in_nbr = (uint8_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(uint8_t));
    if (!nbrs || !in_nbr) {
        ray_scratch_arena_reset(&arena);
        return ray_error("oom", NULL);
    }
    memset(in_nbr, 0, (size_t)n * sizeof(uint8_t));

    int64_t* fwd_off = (int64_t*)ray_data(rel->fwd.offsets);
    int64_t* fwd_tgt = (int64_t*)ray_data(rel->fwd.targets);
    int64_t* rev_off = (int64_t*)ray_data(rel->rev.offsets);
    int64_t* rev_tgt = (int64_t*)ray_data(rel->rev.targets);

    /* Allocate result vectors */
    ray_t* node_vec = ray_vec_new(RAY_I64, n);
    ray_t* lcc_vec  = ray_vec_new(RAY_F64, n);
    if (!node_vec || RAY_IS_ERR(node_vec) || !lcc_vec || RAY_IS_ERR(lcc_vec)) {
        ray_scratch_arena_reset(&arena);
        if (node_vec && !RAY_IS_ERR(node_vec)) ray_release(node_vec);
        if (lcc_vec  && !RAY_IS_ERR(lcc_vec))  ray_release(lcc_vec);
        return ray_error("oom", NULL);
    }

    int64_t* ndata = (int64_t*)ray_data(node_vec);
    double*  ldata = (double*)ray_data(lcc_vec);

    int64_t budget = 1;
    for (int64_t v = 0; v < n; v++) {
        if (kshort_spend(&budget, 1)) { ray_scratch_arena_reset(&arena); ray_release(node_vec); ray_release(lcc_vec); return ray_error("cancel", NULL); }
        ndata[v] = v;
        budget -= (fwd_off[v + 1] - fwd_off[v]) + (rev_off[v + 1] - rev_off[v]);

        /* Merge forward and reverse neighbors into deduplicated list */
        int64_t deg = 0;
        for (int64_t j = fwd_off[v]; j < fwd_off[v + 1]; j++) {
            int64_t u = fwd_tgt[j];
            if (u >= 0 && u < n && !in_nbr[u]) {
                in_nbr[u] = 1;
                nbrs[deg++] = u;
            }
        }
        for (int64_t j = rev_off[v]; j < rev_off[v + 1]; j++) {
            int64_t u = rev_tgt[j];
            if (u >= 0 && u < n && !in_nbr[u]) {
                in_nbr[u] = 1;
                nbrs[deg++] = u;
            }
        }

        if (deg < 2) {
            ldata[v] = 0.0;
        } else {
            /* Count directed fwd edges between neighbors of v */
            int64_t triangles = 0;
            for (int64_t i = 0; i < deg; i++) {
                int64_t u = nbrs[i];
                /* u's edges are work too, O(deg^2) per node on a dense
                 * graph: paid here, polled for at the next node */
                budget -= fwd_off[u + 1] - fwd_off[u];
                /* Check fwd edges of u against neighbor set */
                for (int64_t j = fwd_off[u]; j < fwd_off[u + 1]; j++) {
                    if (in_nbr[fwd_tgt[j]]) triangles++;
                }
            }
            ldata[v] = (double)triangles / ((double)deg * (double)(deg - 1));
        }

        /* Reset in_nbr for next node */
        for (int64_t i = 0; i < deg; i++) in_nbr[nbrs[i]] = 0;
    }

    node_vec->len = n;
    lcc_vec->len  = n;

    ray_scratch_arena_reset(&arena);

    ray_t* result = ray_table_new(2);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(node_vec);
        ray_release(lcc_vec);
        return ray_error("oom", NULL);
    }
    result = ray_table_add_col(result, sym_intern_safe("_node", 5), node_vec);
    ray_release(node_vec);
    result = ray_table_add_col(result, sym_intern_safe("_coefficient", 12), lcc_vec);
    ray_release(lcc_vec);

    return result;
}

/* --------------------------------------------------------------------------
 * exec_betweenness: Brandes betweenness centrality. O(n*m) exact,
 * O(sample*m) approximate when sample_size > 0.
 * -------------------------------------------------------------------------- */
ray_t* exec_betweenness(ray_graph_t* g, ray_op_t* op) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "betweenness: the plan node has no graph extension");
    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel) return ray_error("schema", "betweenness: no graph is bound to the plan node");

    int64_t n = rel->fwd.n_nodes;
    if (n <= 0) return ray_error("length", "graph.betweenness: graph must have at least one node, got %lld", (long long)n);
    { ray_t* sq = graph_require_square(rel, "graph.betweenness"); if (sq) return sq; }
    uint16_t sample = ext->graph.max_iter;
    int64_t n_sources = (sample > 0 && (int64_t)sample < n) ? (int64_t)sample : n;

    int64_t* fwd_off = (int64_t*)ray_data(rel->fwd.offsets);
    int64_t* fwd_tgt = (int64_t*)ray_data(rel->fwd.targets);
    int64_t* rev_off = (int64_t*)ray_data(rel->rev.offsets);
    int64_t* rev_tgt = (int64_t*)ray_data(rel->rev.targets);

    ray_scratch_arena_t arena;
    ray_scratch_arena_init(&arena);

    double*  cb      = (double*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(double));
    double*  sigma   = (double*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(double));
    double*  delta   = (double*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(double));
    int64_t* dist    = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    int64_t* queue   = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    int64_t* stack   = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));

    /* Predecessor storage: flat CSR-style array with per-node offsets.
     * Two-pass approach: BFS counts predecessors per node, prefix-sum builds
     * offsets, then a second pass over the stack fills pred_data in grouped order. */
    int64_t m_total = rel->fwd.n_edges + rel->rev.n_edges;
    if (m_total == 0) m_total = 1;
    int64_t* pred_data   = (int64_t*)ray_scratch_arena_push(&arena, (size_t)m_total * sizeof(int64_t));
    int64_t* pred_off    = (int64_t*)ray_scratch_arena_push(&arena, (size_t)(n + 1) * sizeof(int64_t));
    int64_t* pred_cursor = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    /* Per-v dedup marker: tracks which neighbors were already counted via fwd edges
     * to avoid double-counting sigma/predecessors for bidirectional edges. */
    int64_t* seen_epoch  = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));

    if (!cb || !sigma || !delta || !dist || !queue || !stack ||
        !pred_data || !pred_off || !pred_cursor || !seen_epoch) {
        ray_scratch_arena_reset(&arena);
        return ray_error("oom", NULL);
    }

    memset(cb, 0, (size_t)n * sizeof(double));

    int64_t stride = (sample > 0 && (int64_t)sample < n) ? (n / n_sources) : 1;

    for (int64_t si = 0; si < n_sources; si++) {
        if (ray_interrupted()) { ray_scratch_arena_reset(&arena); return ray_error("cancel", NULL); }
        int64_t s = (si * stride) % n;

        /* Initialize */
        for (int64_t i = 0; i < n; i++) {
            sigma[i] = 0.0;
            delta[i] = 0.0;
            dist[i]  = -1;
        }
        sigma[s] = 1.0;
        dist[s]  = 0;
        memset(pred_off, 0, (size_t)(n + 1) * sizeof(int64_t));
        memset(seen_epoch, 0, (size_t)n * sizeof(int64_t));

        /* BFS pass 1: discover nodes, compute sigma, count predecessors */
        int64_t q_head = 0, q_tail = 0;
        int64_t stack_top = 0;
        queue[q_tail++] = s;

        /* Use epoch counter to deduplicate: for each v popped from queue,
         * mark forward neighbors with epoch, then skip reverse neighbors
         * already marked (bidirectional edges). Epoch increments per v. */
        int64_t epoch = 0;
        while (q_head < q_tail) {
            int64_t v = queue[q_head++];
            stack[stack_top++] = v;
            epoch++;

            /* Forward neighbors */
            for (int64_t j = fwd_off[v]; j < fwd_off[v + 1]; j++) {
                int64_t w = fwd_tgt[j];
                if (dist[w] < 0) {
                    dist[w] = dist[v] + 1;
                    queue[q_tail++] = w;
                }
                if (dist[w] == dist[v] + 1) {
                    sigma[w] += sigma[v];
                    pred_off[w + 1]++;
                    seen_epoch[w] = epoch;  /* mark w as counted for this v */
                }
            }
            /* Reverse neighbors (undirected), skip if already counted via fwd */
            for (int64_t j = rev_off[v]; j < rev_off[v + 1]; j++) {
                int64_t w = rev_tgt[j];
                if (dist[w] < 0) {
                    dist[w] = dist[v] + 1;
                    queue[q_tail++] = w;
                }
                if (dist[w] == dist[v] + 1 && seen_epoch[w] != epoch) {
                    sigma[w] += sigma[v];
                    pred_off[w + 1]++;
                }
            }
        }

        /* Convert pred_off counts to cumulative offsets */
        for (int64_t i = 1; i <= n; i++)
            pred_off[i] += pred_off[i - 1];

        /* BFS pass 2: fill pred_data grouped by target node using write cursors.
         * Same dedup logic as pass 1 to avoid duplicate predecessor entries. */
        for (int64_t i = 0; i < n; i++) pred_cursor[i] = pred_off[i];
        epoch = 0;
        for (int64_t si2 = 0; si2 < stack_top; si2++) {
            int64_t v = stack[si2];
            epoch++;
            for (int64_t j = fwd_off[v]; j < fwd_off[v + 1]; j++) {
                int64_t w = fwd_tgt[j];
                if (dist[w] == dist[v] + 1) {
                    pred_data[pred_cursor[w]++] = v;
                    seen_epoch[w] = epoch;
                }
            }
            for (int64_t j = rev_off[v]; j < rev_off[v + 1]; j++) {
                int64_t w = rev_tgt[j];
                if (dist[w] == dist[v] + 1 && seen_epoch[w] != epoch)
                    pred_data[pred_cursor[w]++] = v;
            }
        }

        /* Back-propagation of dependencies */
        while (stack_top > 0) {
            int64_t w = stack[--stack_top];
            for (int64_t pi = pred_off[w]; pi < pred_off[w + 1]; pi++) {
                int64_t v = pred_data[pi];
                delta[v] += (sigma[v] / sigma[w]) * (1.0 + delta[w]);
            }
            if (w != s) cb[w] += delta[w];
        }
    }

    /* Undirected normalization: BFS from each source counts every unordered
     * pair {s,t} twice (once as source=s, once as source=t), so halve. */
    for (int64_t i = 0; i < n; i++) cb[i] /= 2.0;

    /* Normalize if sampled */
    if (sample > 0 && (int64_t)sample < n) {
        double scale = (double)n / (double)sample;
        for (int64_t i = 0; i < n; i++) cb[i] *= scale;
    }

    /* Build result table */
    ray_t* node_vec = ray_vec_new(RAY_I64, n);
    ray_t* cent_vec = ray_vec_new(RAY_F64, n);
    if (!node_vec || RAY_IS_ERR(node_vec) || !cent_vec || RAY_IS_ERR(cent_vec)) {
        ray_scratch_arena_reset(&arena);
        if (node_vec && !RAY_IS_ERR(node_vec)) ray_release(node_vec);
        if (cent_vec && !RAY_IS_ERR(cent_vec)) ray_release(cent_vec);
        return ray_error("oom", NULL);
    }
    int64_t* ndata = (int64_t*)ray_data(node_vec);
    double*  cdata = (double*)ray_data(cent_vec);
    for (int64_t i = 0; i < n; i++) { ndata[i] = i; cdata[i] = cb[i]; }
    node_vec->len = n;
    cent_vec->len = n;
    ray_scratch_arena_reset(&arena);

    ray_t* result = ray_table_new(2);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(node_vec); ray_release(cent_vec);
        return ray_error("oom", NULL);
    }
    ray_t* tmp = ray_table_add_col(result, sym_intern_safe("_node", 5), node_vec);
    ray_release(node_vec);
    if (!tmp || RAY_IS_ERR(tmp)) { ray_release(cent_vec); return tmp ? tmp : ray_error("oom", NULL); }
    result = tmp;
    tmp = ray_table_add_col(result, sym_intern_safe("_centrality", 11), cent_vec);
    ray_release(cent_vec);
    if (!tmp || RAY_IS_ERR(tmp)) { return tmp ? tmp : ray_error("oom", NULL); }
    result = tmp;
    return result;
}

/* --------------------------------------------------------------------------
 * exec_closeness: closeness centrality via BFS distance sums.
 * closeness[v] = reachable / sum_dist[v]. O(n*m) exact,
 * O(sample*m) approximate when sample_size > 0.
 * -------------------------------------------------------------------------- */
ray_t* exec_closeness(ray_graph_t* g, ray_op_t* op) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "closeness: the plan node has no graph extension");
    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel) return ray_error("schema", "closeness: no graph is bound to the plan node");

    int64_t n = rel->fwd.n_nodes;
    if (n <= 0) return ray_error("length", "graph.closeness: graph must have at least one node, got %lld", (long long)n);
    { ray_t* sq = graph_require_square(rel, "graph.closeness"); if (sq) return sq; }
    uint16_t sample = ext->graph.max_iter;
    int64_t n_sources = (sample > 0 && (int64_t)sample < n) ? (int64_t)sample : n;

    int64_t* fwd_off = (int64_t*)ray_data(rel->fwd.offsets);
    int64_t* fwd_tgt = (int64_t*)ray_data(rel->fwd.targets);
    int64_t* rev_off = (int64_t*)ray_data(rel->rev.offsets);
    int64_t* rev_tgt = (int64_t*)ray_data(rel->rev.targets);

    ray_scratch_arena_t arena;
    ray_scratch_arena_init(&arena);

    double*  closeness = (double*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(double));
    int64_t* dist      = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    int64_t* queue     = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));

    if (!closeness || !dist || !queue) {
        ray_scratch_arena_reset(&arena);
        return ray_error("oom", NULL);
    }

    memset(closeness, 0, (size_t)n * sizeof(double));

    int64_t stride = (sample > 0 && (int64_t)sample < n) ? (n / n_sources) : 1;

    for (int64_t si = 0; si < n_sources; si++) {
        if (ray_interrupted()) { ray_scratch_arena_reset(&arena); return ray_error("cancel", NULL); }
        int64_t s = (si * stride) % n;

        /* Initialize distances */
        for (int64_t i = 0; i < n; i++) dist[i] = -1;
        dist[s] = 0;

        /* BFS from s */
        int64_t q_head = 0, q_tail = 0;
        queue[q_tail++] = s;

        while (q_head < q_tail) {
            int64_t v = queue[q_head++];

            /* Forward neighbors */
            for (int64_t j = fwd_off[v]; j < fwd_off[v + 1]; j++) {
                int64_t w = fwd_tgt[j];
                if (dist[w] < 0) {
                    dist[w] = dist[v] + 1;
                    queue[q_tail++] = w;
                }
            }
            /* Reverse neighbors (undirected) */
            for (int64_t j = rev_off[v]; j < rev_off[v + 1]; j++) {
                int64_t w = rev_tgt[j];
                if (dist[w] < 0) {
                    dist[w] = dist[v] + 1;
                    queue[q_tail++] = w;
                }
            }
        }

        /* Sum distances and count reachable nodes */
        int64_t sum_dist = 0;
        int64_t reachable = 0;
        for (int64_t i = 0; i < n; i++) {
            if (dist[i] > 0) {
                sum_dist += dist[i];
                reachable++;
            }
        }

        if (reachable > 0 && sum_dist > 0) {
            closeness[s] = (double)reachable / (double)sum_dist;
        }
    }

    /* Build result table: when sampling, only emit computed nodes */
    int64_t n_out = n_sources;
    ray_t* node_vec = ray_vec_new(RAY_I64, n_out);
    ray_t* cent_vec = ray_vec_new(RAY_F64, n_out);
    if (!node_vec || RAY_IS_ERR(node_vec) || !cent_vec || RAY_IS_ERR(cent_vec)) {
        ray_scratch_arena_reset(&arena);
        if (node_vec && !RAY_IS_ERR(node_vec)) ray_release(node_vec);
        if (cent_vec && !RAY_IS_ERR(cent_vec)) ray_release(cent_vec);
        return ray_error("oom", NULL);
    }
    int64_t* ndata = (int64_t*)ray_data(node_vec);
    double*  cdata = (double*)ray_data(cent_vec);
    if (n_sources == n) {
        for (int64_t i = 0; i < n; i++) { ndata[i] = i; cdata[i] = closeness[i]; }
    } else {
        for (int64_t si = 0; si < n_sources; si++) {
            int64_t s = (si * stride) % n;
            ndata[si] = s;
            cdata[si] = closeness[s];
        }
    }
    node_vec->len = n_out;
    cent_vec->len = n_out;
    ray_scratch_arena_reset(&arena);

    ray_t* result = ray_table_new(2);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(node_vec); ray_release(cent_vec);
        return ray_error("oom", NULL);
    }
    ray_t* tmp = ray_table_add_col(result, sym_intern_safe("_node", 5), node_vec);
    ray_release(node_vec);
    if (!tmp || RAY_IS_ERR(tmp)) { ray_release(cent_vec); return tmp ? tmp : ray_error("oom", NULL); }
    result = tmp;
    tmp = ray_table_add_col(result, sym_intern_safe("_centrality", 11), cent_vec);
    ray_release(cent_vec);
    if (!tmp || RAY_IS_ERR(tmp)) { return tmp ? tmp : ray_error("oom", NULL); }
    result = tmp;
    return result;
}

/* --------------------------------------------------------------------------
 * exec_mst: Minimum Spanning Tree / Forest via Kruskal's algorithm.
 * Collects weighted edges from forward CSR, sorts by weight, builds MST
 * using union-find with path compression and union by rank.
 *
 * A null (NaN) weight means the edge is missing: the fill leaves it out, so
 * the sort sees no NaN, and components joined only by null edges stay apart.
 *
 * Every stretch of the work polls for a cancel at least once per
 * RAY_CANCEL_ROWS edges or nodes (#3130): the edge fill, the sort, the
 * union-find init and the Kruskal scan.
 * -------------------------------------------------------------------------- */
typedef struct { double w; int64_t src; int64_t dst; } mst_edge_t;

/* The edge sort is a top-down merge sort with glibc's msort split (the
 * first n/2 edges left, sorted before the rest) and its merge rule (the
 * left edge goes first unless its weight is greater: ties keep CSR order),
 * so it gives the same edges in the same order as the qsort it replaces
 * did on glibc.  A merge compares each left edge with the first right one
 * until one is greater: those it passes stay where they are, and only the
 * rest of the left run is copied to tmp and merged back in place, so tmp
 * holds n/2 edges and sorted runs (equal weights) are not copied at all.
 * A run of at most MST_SORT_PIECE edges is sorted whole between two polls;
 * above that the merge's scan, copy and merge poll every MST_SORT_PIECE
 * edges. */
#define MST_SORT_PIECE RAY_CANCEL_ROWS
#define MST_SORT_STACK 256   /* tmp edges on the stack: graphs of up to 513 edges */

/* A merge takes its edges in blocks of MST_MERGE_BLOCK and picks the
 * loop for each block.  Random weights send it to either side
 * unpredictably, so there the side is a select, not a branch.  Few
 * distinct weights, or runs already in order, take long stretches from
 * one side, where a select makes each edge wait for the comparison before
 * it and a branch is predicted: a block whose first MST_MERGE_RUN edges
 * all come from one side (two comparisons tell, the runs being sorted)
 * copies each side's stretch in a loop of its own.  Both loops place the
 * same edges.  A merge with fewer than MST_MERGE_RUN edges left on a side
 * ends in the select loop.
 *
 * The select: clang makes it a branch unless its condition is marked
 * unpredictable; gcc, which has no such mark, makes it a branch in some
 * loops, so there the side's address comes from arithmetic. */
#define MST_MERGE_BLOCK 64
#define MST_MERGE_RUN   8
#if defined(__has_builtin)
#if __has_builtin(__builtin_unpredictable)
#define MST_MERGE_SELECT() do {                                                 \
        bool right = tmp[l].w > b[r].w;                                         \
        b[o++] = *(__builtin_unpredictable(tmp[l].w > b[r].w) ? &b[r] : &tmp[l]); \
        r += right; l += !right;                                                \
    } while (0)
#endif
#endif
#ifndef MST_MERGE_SELECT
#define MST_MERGE_SELECT() do {                                                 \
        uintptr_t pl = (uintptr_t)&tmp[l], pr = (uintptr_t)&b[r];               \
        bool right = tmp[l].w > b[r].w;                                         \
        b[o++] = *(const mst_edge_t*)(pl ^ ((pl ^ pr) & (0 - (uintptr_t)right))); \
        r += right; l += !right;                                                \
    } while (0)
#endif

/* Merge the nl left edges in tmp with the sorted right run b[r..n) into
 * b[o..), up to b[stop) or the end; o, l (into tmp) and r move on. */
RAY_INLINE void mst_merge_run(mst_edge_t* b, int64_t* io, const mst_edge_t* tmp,
                              int64_t* il, int64_t nl, int64_t* ir, int64_t n,
                              int64_t stop) {
    int64_t o = *io, l = *il, r = *ir;
    for (;;) {
        /* k edges from here leave neither run used up */
        int64_t k = stop - o;
        if (nl - l < k) k = nl - l;
        if (n - r < k) k = n - r;
        if (k <= 0) break;
        if (k < MST_MERGE_RUN) {   /* a small merge, or the end of one */
            while (o < stop && l < nl && r < n) MST_MERGE_SELECT();
            break;
        }
        if (k > MST_MERGE_BLOCK) k = MST_MERGE_BLOCK;
        int64_t end = o + k;
        if (!(tmp[l + MST_MERGE_RUN - 1].w > b[r].w) || tmp[l].w > b[r + MST_MERGE_RUN - 1].w) {
            for (;;) {
                while (o < end && !(tmp[l].w > b[r].w)) b[o++] = tmp[l++];
                if (o == end) break;
                while (o < end && tmp[l].w > b[r].w) b[o++] = b[r++];
                if (o == end) break;
            }
        } else {
            while (o < end) MST_MERGE_SELECT();
        }
    }
    /* Right run used up: the rest of the left one goes last.  Left run used
     * up: the rest of the right one is in place already. */
    if (r == n) while (o < stop && l < nl) b[o++] = tmp[l++];
    if (l == nl) o = r = n;
    *io = o; *il = l; *ir = r;
}

static void mst_sort_piece(mst_edge_t* b, int64_t n, mst_edge_t* tmp) {
    if (n <= 1) return;
    int64_t n1 = n / 2;
    mst_sort_piece(b, n1, tmp);
    mst_sort_piece(b + n1, n - n1, tmp);
    double w0 = b[n1].w;
    int64_t p = 0;
    while (p < n1 && !(b[p].w > w0)) p++;
    memcpy(tmp, b + p, (size_t)(n1 - p) * sizeof(mst_edge_t));
    int64_t o = p, l = 0, r = n1;
    mst_merge_run(b, &o, tmp, &l, n1 - p, &r, n, n);
}

/* false when a cancel was seen. */
static bool mst_sort(mst_edge_t* b, int64_t n, mst_edge_t* tmp) {
    if (n <= MST_SORT_PIECE) {
        if (ray_cancel_poll()) return false;
        mst_sort_piece(b, n, tmp);
        return true;
    }
    int64_t n1 = n / 2;
    if (!mst_sort(b, n1, tmp) || !mst_sort(b + n1, n - n1, tmp)) return false;
    double w0 = b[n1].w;
    int64_t p = 0;
    for (;;) {
        if (ray_cancel_poll()) return false;
        int64_t e = n1 - p < MST_SORT_PIECE ? n1 : p + MST_SORT_PIECE;
        while (p < e && !(b[p].w > w0)) p++;
        if (p < e || p == n1) break;
    }
    int64_t nl = n1 - p;
    for (int64_t i = 0; i < nl; i += MST_SORT_PIECE) {
        if (ray_cancel_poll()) return false;
        int64_t k = nl - i < MST_SORT_PIECE ? nl - i : MST_SORT_PIECE;
        memcpy(tmp + i, b + p + i, (size_t)k * sizeof(mst_edge_t));
    }
    int64_t o = p, l = 0, r = n1;
    while (o < n) {
        if (ray_cancel_poll()) return false;
        int64_t stop = n - o < MST_SORT_PIECE ? n : o + MST_SORT_PIECE;
        mst_merge_run(b, &o, tmp, &l, nl, &r, n, stop);
    }
    return true;
}

static int64_t uf_find(int64_t* parent, int64_t x) {
    while (parent[x] != x) { parent[x] = parent[parent[x]]; x = parent[x]; }
    return x;
}

static bool uf_union(int64_t* parent, int64_t* rank_arr, int64_t a, int64_t b) {
    a = uf_find(parent, a); b = uf_find(parent, b);
    if (a == b) return false;
    if (rank_arr[a] < rank_arr[b]) { int64_t tmp = a; a = b; b = tmp; }
    parent[b] = a;
    if (rank_arr[a] == rank_arr[b]) rank_arr[a]++;
    return true;
}

ray_t* exec_mst(ray_graph_t* g, ray_op_t* op) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "mst: the plan node has no graph extension");
    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel || !rel->fwd.props) return ray_error("schema", "mst: the graph has no edge properties; build it with a weight column");

    int64_t n = rel->fwd.n_nodes;
    int64_t m = rel->fwd.n_edges;
    if (n <= 0) return ray_error("length", "graph.mst: graph must have at least one node, got %lld", (long long)n);

    int64_t weight_sym = ext->graph.weight_col_sym;
    ray_t* weight_vec = ray_table_col(rel->fwd.props, weight_sym);
    if (weight_vec && RAY_IS_ERR(weight_vec)) return weight_vec;
    if (!weight_vec || weight_vec->type != RAY_F64) return ray_error("schema", "mst: the edge properties need an F64 weight column");
    double* weights = (double*)ray_data(weight_vec);

    int64_t* fwd_off = (int64_t*)ray_data(rel->fwd.offsets);
    int64_t* fwd_tgt = (int64_t*)ray_data(rel->fwd.targets);
    int64_t* fwd_row = (int64_t*)ray_data(rel->fwd.rowmap);

    ray_scratch_arena_t arena;
    ray_scratch_arena_init(&arena);

    mst_edge_t* edges_arr = (mst_edge_t*)ray_scratch_arena_push(&arena,
                                (size_t)m * sizeof(mst_edge_t));
    int64_t* uf_parent = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    int64_t* uf_rank   = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    if (!edges_arr || !uf_parent || !uf_rank) {
        ray_scratch_arena_reset(&arena);
        return ray_error("oom", NULL);
    }

    /* Fill edge array from forward CSR, polling once per RAY_CANCEL_ROWS
     * nodes and edges together, so neither a run of empty nodes nor one
     * node's many edges goes unpolled.  A null edge is skipped, but counts
     * as work too. */
    int64_t ei = 0;
    int64_t work = RAY_CANCEL_ROWS;   /* polls before the first node */
    for (int64_t u = 0; u < n; u++) {
        int64_t j = fwd_off[u], je = fwd_off[u + 1];
        for (;;) {
            if (work >= RAY_CANCEL_ROWS) {
                if (ray_cancel_poll()) goto cancelled;
                work = 0;
            }
            int64_t k = je - j < RAY_CANCEL_ROWS - work ? je - j : RAY_CANCEL_ROWS - work;
            for (int64_t e = j + k; j < e; j++) {
                double w = weights[fwd_row[j]];
                if (w != w) continue;   /* a null edge is no edge */
                edges_arr[ei].src = u;
                edges_arr[ei].dst = fwd_tgt[j];
                edges_arr[ei].w   = w;
                ei++;
            }
            work += k;
            if (j == je) break;
        }
        work++;
    }

    /* Sort edges by weight.  tmp holds n/2 edges, half of qsort's buffer:
     * on the stack for a small graph, as qsort's was, else off the heap
     * (ray_sys_alloc), as qsort's malloc buffer was, so --query-mem counts
     * the request as it did. */
    if (ei > 1) {
        mst_edge_t small[MST_SORT_STACK];
        mst_edge_t* tmp = ei / 2 <= MST_SORT_STACK ? small
                        : (mst_edge_t*)ray_sys_alloc((size_t)(ei / 2) * sizeof(mst_edge_t));
        if (!tmp) { ray_scratch_arena_reset(&arena); return ray_error("oom", NULL); }
        bool sorted = mst_sort(edges_arr, ei, tmp);
        if (tmp != small) ray_sys_free(tmp);
        if (!sorted) goto cancelled;
    }

    /* Initialize union-find */
    for (int64_t i0 = 0; i0 < n; i0 += RAY_CANCEL_ROWS) {
        if (ray_cancel_poll()) goto cancelled;
        int64_t i1 = n - i0 < RAY_CANCEL_ROWS ? n : i0 + RAY_CANCEL_ROWS;
        for (int64_t i = i0; i < i1; i++) { uf_parent[i] = i; uf_rank[i] = 0; }
    }

    /* Build MST */
    int64_t max_mst = n - 1;
    int64_t mst_count = 0;
    ray_t* src_vec = ray_vec_new(RAY_I64, max_mst);
    ray_t* dst_vec = ray_vec_new(RAY_I64, max_mst);
    ray_t* wt_vec  = ray_vec_new(RAY_F64, max_mst);
    if (!src_vec || RAY_IS_ERR(src_vec) ||
        !dst_vec || RAY_IS_ERR(dst_vec) ||
        !wt_vec  || RAY_IS_ERR(wt_vec)) {
        ray_scratch_arena_reset(&arena);
        if (src_vec && !RAY_IS_ERR(src_vec)) ray_release(src_vec);
        if (dst_vec && !RAY_IS_ERR(dst_vec)) ray_release(dst_vec);
        if (wt_vec  && !RAY_IS_ERR(wt_vec))  ray_release(wt_vec);
        return ray_error("oom", NULL);
    }

    int64_t* sdata = (int64_t*)ray_data(src_vec);
    int64_t* ddata = (int64_t*)ray_data(dst_vec);
    double*  wdata = (double*)ray_data(wt_vec);

    for (int64_t i0 = 0; i0 < ei && mst_count < max_mst; i0 += RAY_CANCEL_ROWS) {
        if (ray_cancel_poll()) {
            ray_release(src_vec); ray_release(dst_vec); ray_release(wt_vec);
            goto cancelled;
        }
        int64_t i1 = ei - i0 < RAY_CANCEL_ROWS ? ei : i0 + RAY_CANCEL_ROWS;
        for (int64_t i = i0; i < i1 && mst_count < max_mst; i++) {
            if (uf_union(uf_parent, uf_rank, edges_arr[i].src, edges_arr[i].dst)) {
                sdata[mst_count] = edges_arr[i].src;
                ddata[mst_count] = edges_arr[i].dst;
                wdata[mst_count] = edges_arr[i].w;
                mst_count++;
            }
        }
    }

    src_vec->len = mst_count;
    dst_vec->len = mst_count;
    wt_vec->len  = mst_count;

    ray_scratch_arena_reset(&arena);

    ray_t* result = ray_table_new(3);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(src_vec); ray_release(dst_vec); ray_release(wt_vec);
        return ray_error("oom", NULL);
    }
    result = ray_table_add_col(result, sym_intern_safe("_src", 4), src_vec);
    ray_release(src_vec);
    result = ray_table_add_col(result, sym_intern_safe("_dst", 4), dst_vec);
    ray_release(dst_vec);
    result = ray_table_add_col(result, sym_intern_safe("_weight", 7), wt_vec);
    ray_release(wt_vec);
    return result;

cancelled:
    ray_scratch_arena_reset(&arena);
    return ray_error("cancel", NULL);
}

/* --------------------------------------------------------------------------
 * exec_random_walk: random walk from source node, drawing from the engine's
 * random stream (ops/rand.h).
 * -------------------------------------------------------------------------- */
ray_t* exec_random_walk(ray_graph_t* g, ray_op_t* op, ray_t* src_val) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "random walk: the plan node has no graph extension");
    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel) return ray_error("schema", "random walk: no graph is bound to the plan node");

    int64_t n = rel->fwd.n_nodes;
    uint16_t walk_len = ext->graph.max_iter;
    if (n <= 0) return ray_error("length", "graph.random-walk: graph must have at least one node, got %lld", (long long)n);

    int64_t start_node;
    if (ray_is_atom(src_val)) {
        start_node = src_val->i64;
    } else {
        start_node = ((int64_t*)ray_data(src_val))[0];
    }
    if (start_node < 0 || start_node >= n) return ray_error("range", "graph.random-walk: start node id must be in 0..%lld, got %lld", (long long)(n - 1), (long long)start_node);

    int64_t* fwd_off = (int64_t*)ray_data(rel->fwd.offsets);
    int64_t* fwd_tgt = (int64_t*)ray_data(rel->fwd.targets);

    int64_t total = (int64_t)walk_len + 1;
    ray_t* step_vec = ray_vec_new(RAY_I64, total);
    ray_t* node_vec = ray_vec_new(RAY_I64, total);
    if (!step_vec || RAY_IS_ERR(step_vec) || !node_vec || RAY_IS_ERR(node_vec)) {
        if (step_vec && !RAY_IS_ERR(step_vec)) ray_release(step_vec);
        if (node_vec && !RAY_IS_ERR(node_vec)) ray_release(node_vec);
        return ray_error("oom", NULL);
    }

    int64_t* sdata = (int64_t*)ray_data(step_vec);
    int64_t* ndata = (int64_t*)ray_data(node_vec);

    /* The steps draw from the engine's random stream (ops/rand.h), which
     * rand draws from too: the walk takes walk_len positions, whether or
     * not it reaches a dead end first, and step i picks its neighbour from
     * position base + i, uniform over the node's out-edges (#1910) */
    uint64_t base = ray_rand_reserve(walk_len);

    int64_t current = start_node;
    int64_t count = 0;
    for (int64_t i = 0; i < total; i++) {
        sdata[i] = i;
        ndata[i] = current;
        count++;
        if (i < walk_len) {
            int64_t deg = fwd_off[current + 1] - fwd_off[current];
            if (deg == 0) break;  /* dead end */
            int64_t pick = (int64_t)ray_rand_below(ray_rand_value(base + (uint64_t)i), (uint64_t)deg);
            current = fwd_tgt[fwd_off[current] + pick];
        }
    }

    step_vec->len = count;
    node_vec->len = count;

    ray_t* result = ray_table_new(2);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(step_vec); ray_release(node_vec);
        return ray_error("oom", NULL);
    }
    result = ray_table_add_col(result, sym_intern_safe("_step", 5), step_vec);
    ray_release(step_vec);
    result = ray_table_add_col(result, sym_intern_safe("_node", 5), node_vec);
    ray_release(node_vec);
    return result;
}

/* --------------------------------------------------------------------------
 * exec_dfs: depth-first search from source node. O(n+m).
 * -------------------------------------------------------------------------- */
ray_t* exec_dfs(ray_graph_t* g, ray_op_t* op, ray_t* src_val) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "dfs: the plan node has no graph extension");

    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel) return ray_error("schema", "dfs: no graph is bound to the plan node");

    int64_t n = rel->fwd.n_nodes;
    uint8_t max_depth = ext->graph.max_depth;
    if (n <= 0) return ray_error("length", "graph.dfs: graph must have at least one node, got %lld", (long long)n);

    /* Get source node ID */
    int64_t start_node;
    if (ray_is_atom(src_val)) {
        start_node = src_val->i64;
    } else {
        start_node = ((int64_t*)ray_data(src_val))[0];
    }
    if (start_node < 0 || start_node >= n) return ray_error("range", "graph.dfs: start node id must be in 0..%lld, got %lld", (long long)(n - 1), (long long)start_node);

    int64_t* fwd_off = (int64_t*)ray_data(rel->fwd.offsets);
    int64_t* fwd_tgt = (int64_t*)ray_data(rel->fwd.targets);

    ray_scratch_arena_t arena;
    ray_scratch_arena_init(&arena);

    /* Stack can hold up to m entries (one per edge traversal) */
    int64_t m = rel->fwd.n_edges;
    int64_t stack_cap = m > n ? m + 1 : n + 1;

    int64_t* stack_node   = (int64_t*)ray_scratch_arena_push(&arena, (size_t)stack_cap * sizeof(int64_t));
    int64_t* stack_depth  = (int64_t*)ray_scratch_arena_push(&arena, (size_t)stack_cap * sizeof(int64_t));
    int64_t* stack_parent = (int64_t*)ray_scratch_arena_push(&arena, (size_t)stack_cap * sizeof(int64_t));
    uint8_t* visited      = (uint8_t*)ray_scratch_arena_push(&arena, (size_t)n);
    int64_t* res_node     = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    int64_t* res_depth    = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    int64_t* res_parent   = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    if (!stack_node || !stack_depth || !stack_parent || !visited ||
        !res_node || !res_depth || !res_parent) {
        ray_scratch_arena_reset(&arena);
        return ray_error("oom", NULL);
    }

    memset(visited, 0, (size_t)n);

    /* Push source */
    int64_t sp = 0;
    stack_node[sp]   = start_node;
    stack_depth[sp]  = 0;
    stack_parent[sp] = -1;
    sp++;

    int64_t count = 0;

    int64_t budget = 1;
    while (sp > 0) {
        if (kshort_spend(&budget, 1)) { ray_scratch_arena_reset(&arena); return ray_error("cancel", NULL); }
        sp--;
        int64_t v = stack_node[sp];
        int64_t d = stack_depth[sp];
        int64_t p = stack_parent[sp];

        if (visited[v]) continue;
        visited[v] = 1;

        res_node[count]   = v;
        res_depth[count]  = d;
        res_parent[count] = p;
        count++;

        if (d < max_depth) {
            /* Push neighbors in reverse order so first neighbor is visited first */
            int64_t start = fwd_off[v];
            int64_t end   = fwd_off[v + 1];
            budget -= end - start;
            for (int64_t j = end - 1; j >= start; j--) {
                int64_t u = fwd_tgt[j];
                if (!visited[u]) {
                    stack_node[sp]   = u;
                    stack_depth[sp]  = d + 1;
                    stack_parent[sp] = v;
                    sp++;
                }
            }
        }
    }

    /* Build result vectors */
    ray_t* node_vec   = ray_vec_new(RAY_I64, count);
    ray_t* depth_vec  = ray_vec_new(RAY_I64, count);
    ray_t* parent_vec = ray_vec_new(RAY_I64, count);
    if (!node_vec || RAY_IS_ERR(node_vec) ||
        !depth_vec || RAY_IS_ERR(depth_vec) ||
        !parent_vec || RAY_IS_ERR(parent_vec)) {
        ray_scratch_arena_reset(&arena);
        if (node_vec && !RAY_IS_ERR(node_vec)) ray_release(node_vec);
        if (depth_vec && !RAY_IS_ERR(depth_vec)) ray_release(depth_vec);
        if (parent_vec && !RAY_IS_ERR(parent_vec)) ray_release(parent_vec);
        return ray_error("oom", NULL);
    }

    memcpy(ray_data(node_vec),   res_node,   (size_t)count * sizeof(int64_t));
    memcpy(ray_data(depth_vec),  res_depth,  (size_t)count * sizeof(int64_t));
    memcpy(ray_data(parent_vec), res_parent, (size_t)count * sizeof(int64_t));
    node_vec->len   = count;
    depth_vec->len  = count;
    parent_vec->len = count;

    ray_scratch_arena_reset(&arena);

    ray_t* result = ray_table_new(3);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(node_vec); ray_release(depth_vec); ray_release(parent_vec);
        return ray_error("oom", NULL);
    }
    result = ray_table_add_col(result, sym_intern_safe("_node", 5), node_vec);
    ray_release(node_vec);
    result = ray_table_add_col(result, sym_intern_safe("_depth", 6), depth_vec);
    ray_release(depth_vec);
    result = ray_table_add_col(result, sym_intern_safe("_parent", 7), parent_vec);
    ray_release(parent_vec);

    return result;
}

/* exec_astar: A* shortest path with Euclidean coordinate heuristic */
ray_t* exec_astar(ray_graph_t* g, ray_op_t* op,
                         ray_t* src_val, ray_t* dst_val) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "astar: the plan node has no graph extension");

    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel) return ray_error("schema", "astar: no graph is bound to the plan node");
    if (!rel->fwd.props) return ray_error("schema", "astar: the graph has no edge properties; build it with a weight column");

    ray_t* np = (ray_t*)ext->graph.node_props;
    if (!np) return ray_error("schema", "astar: the graph has no node properties for the coordinates");

    int64_t n = rel->fwd.n_nodes;
    int64_t m = rel->fwd.n_edges;
    uint8_t max_depth = ext->graph.max_depth;
    int64_t src_id = src_val->i64;
    int64_t dst_id = dst_val->i64;

    if (src_id < 0 || src_id >= n) return ray_error("range", "graph.astar: src node id must be in 0..%lld, got %lld", (long long)(n - 1), (long long)src_id);
    if (dst_id < 0 || dst_id >= n) return ray_error("range", "graph.astar: dst node id must be in 0..%lld, got %lld", (long long)(n - 1), (long long)dst_id);

    /* Resolve weight column from edge properties */
    int64_t weight_sym = ext->graph.weight_col_sym;
    ray_t* weight_vec = ray_table_col(rel->fwd.props, weight_sym);
    if (weight_vec && RAY_IS_ERR(weight_vec)) return weight_vec;
    if (!weight_vec) return ray_error("schema", "astar: the edge properties have no weight column");
    double* weights_arr = (double*)ray_data(weight_vec);

    /* Resolve coordinate columns from node properties */
    ray_t* lat_vec = ray_table_col(np, ext->graph.coord_col_syms[0]);
    if (lat_vec && RAY_IS_ERR(lat_vec)) return lat_vec;
    ray_t* lon_vec = ray_table_col(np, ext->graph.coord_col_syms[1]);
    if (lon_vec && RAY_IS_ERR(lon_vec)) return lon_vec;
    if (!lat_vec || !lon_vec) return ray_error("schema", "astar: the node properties have no coordinate columns");
    double* lat = (double*)ray_data(lat_vec);
    double* lon = (double*)ray_data(lon_vec);

    int64_t heap_cap = (m > n ? m : n) + 1;

    ray_scratch_arena_t arena;
    ray_scratch_arena_init(&arena);

    double*  dist_a    = (double*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(double));
    bool*    visited = (bool*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(bool));
    int64_t* depth_a   = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    dijk_entry_t* heap = (dijk_entry_t*)ray_scratch_arena_push(&arena,
                              (size_t)heap_cap * sizeof(dijk_entry_t));
    if (!dist_a || !visited || !depth_a || !heap) {
        ray_scratch_arena_reset(&arena);
        return ray_error("oom", NULL);
    }
    memset(visited, 0, (size_t)n * sizeof(bool));
    memset(depth_a, 0, (size_t)n * sizeof(int64_t));

    for (int64_t i = 0; i < n; i++) dist_a[i] = 1e308;
    dist_a[src_id] = 0.0;

    /* A* uses f = g + h; heap stores f-cost for priority ordering */
    double dx = lat[src_id] - lat[dst_id];
    double dy = lon[src_id] - lon[dst_id];
    double h0 = sqrt(dx * dx + dy * dy);
    int64_t heap_size = 0;
    dijk_heap_push(heap, &heap_size, h0, src_id);

    int64_t* fwd_off = (int64_t*)ray_data(rel->fwd.offsets);
    int64_t* fwd_tgt = (int64_t*)ray_data(rel->fwd.targets);
    int64_t* fwd_row = (int64_t*)ray_data(rel->fwd.rowmap);

    bool cut = false;
    int64_t budget = 1;
    while (heap_size > 0) {
        if (kshort_spend(&budget, 1)) { ray_scratch_arena_reset(&arena); return ray_error("cancel", NULL); }
        dijk_entry_t top = dijk_heap_pop(heap, &heap_size);
        int64_t u = top.node;
        if (visited[u]) continue;
        visited[u] = true;

        if (u == dst_id) break;

        budget -= fwd_off[u + 1] - fwd_off[u];   /* both branches walk u's edges */
        /* Honor max-depth (hop bound): stop expanding past max_depth hops.
         * While no edge of a node at the bound would lower a cost, the run
         * is the unbounded one, whose routes then all fit the bound.  Once
         * one would, the bound may have cut off a cheaper route, and the
         * layered search answers instead (#3517, as exec_dijkstra #3472). */
        if (depth_a[u] >= max_depth) {
            double du = dist_a[u];
            for (int64_t j = fwd_off[u]; j < fwd_off[u + 1]; j++)
                if (du + weights_arr[fwd_row[j]] < dist_a[fwd_tgt[j]]) { cut = true; break; }
            if (cut) break;
            continue;
        }

        for (int64_t j = fwd_off[u]; j < fwd_off[u + 1]; j++) {
            int64_t v = fwd_tgt[j];
            int64_t edge_row = fwd_row[j];
            double w = weights_arr[edge_row];
            double new_dist = dist_a[u] + w;
            if (new_dist < dist_a[v]) {
                dist_a[v] = new_dist;
                depth_a[v] = depth_a[u] + 1;
                /* f = g + h (Euclidean heuristic) */
                double hdx = lat[v] - lat[dst_id];
                double hdy = lon[v] - lon[dst_id];
                double hv = sqrt(hdx * hdx + hdy * hdy);
                dijk_heap_push(heap, &heap_size, new_dist + hv, v);
            }
        }
    }

    /* the cheapest route of at most max_depth hops to every node: dst's
     * among them, whichever node set the flag */
    if (cut) {
        int64_t* next = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
        if (!next) { ray_scratch_arena_reset(&arena); return ray_error("oom", NULL); }
        if (!dijk_layered(fwd_off, fwd_tgt, fwd_row, weights_arr, n, src_id, max_depth,
                          dist_a, depth_a, visited, heap, next)) {
            ray_scratch_arena_reset(&arena);
            return ray_error("cancel", NULL);
        }
    }

    /* Collect reachable nodes */
    int64_t acount = 0;
    for (int64_t i = 0; i < n; i++) {
        if (dist_a[i] < 1e308) acount++;
    }

    ray_t* node_vec  = ray_vec_new(RAY_I64, acount);
    ray_t* dist_vec  = ray_vec_new(RAY_F64, acount);
    ray_t* depth_vec = ray_vec_new(RAY_I64, acount);
    if (!node_vec || RAY_IS_ERR(node_vec) ||
        !dist_vec || RAY_IS_ERR(dist_vec) ||
        !depth_vec || RAY_IS_ERR(depth_vec)) {
        ray_scratch_arena_reset(&arena);
        if (node_vec && !RAY_IS_ERR(node_vec)) ray_release(node_vec);
        if (dist_vec && !RAY_IS_ERR(dist_vec)) ray_release(dist_vec);
        if (depth_vec && !RAY_IS_ERR(depth_vec)) ray_release(depth_vec);
        return ray_error("oom", NULL);
    }

    int64_t* ndata_a = (int64_t*)ray_data(node_vec);
    double*  ddata_a = (double*)ray_data(dist_vec);
    int64_t* hdata_a = (int64_t*)ray_data(depth_vec);
    int64_t idx = 0;
    for (int64_t i = 0; i < n; i++) {
        if (dist_a[i] < 1e308) {
            ndata_a[idx] = i;
            ddata_a[idx] = dist_a[i];
            hdata_a[idx] = depth_a[i];
            idx++;
        }
    }
    node_vec->len = acount;
    dist_vec->len = acount;
    depth_vec->len = acount;

    ray_scratch_arena_reset(&arena);

    ray_t* result = ray_table_new(3);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(node_vec);
        ray_release(dist_vec);
        ray_release(depth_vec);
        return ray_error("oom", NULL);
    }
    result = ray_table_add_col(result, sym_intern_safe("_node", 5), node_vec);
    ray_release(node_vec);
    result = ray_table_add_col(result, sym_intern_safe("_dist", 5), dist_vec);
    ray_release(dist_vec);
    result = ray_table_add_col(result, sym_intern_safe("_depth", 6), depth_vec);
    ray_release(depth_vec);

    return result;
}

/* A path of k-shortest is its source node, then per hop the CSR position
 * of the edge taken, so that its cost is read, not looked up again: of
 * parallel edges that is the cheapest, which the search took.  Node j of
 * path p: */
static inline int64_t kshort_node(const int64_t* fwd_tgt, const int64_t* p, int64_t j) {
    return j ? fwd_tgt[p[j]] : p[0];
}

/* True: the paths a and b, from the same source, visit the same nodes
 * from..to-1.  Paths are told apart by their nodes, not by which parallel
 * edge they take. */
static inline bool kshort_same_nodes(const int64_t* fwd_tgt, const int64_t* a,
                                     const int64_t* b, int64_t from, int64_t to) {
    for (int64_t r = from; r < to; r++)
        if (a[r] != b[r] && fwd_tgt[a[r]] != fwd_tgt[b[r]]) return false;
    return true;
}

/* Scans of found and pending paths are paid for from the cancel budget: a
 * path looked at costs 1, and its nodes compared their number.  When a path
 * and its nodes cost at most RAY_CANCEL_ROWS, a run of whole paths is paid
 * for before it is compared (kshort_scan_step paths, all at the full price);
 * a longer path is compared by kshort_same_paid, which pays for a run of at
 * most RAY_CANCEL_ROWS nodes before it compares them, so that no comparison
 * holds off a cancel. */
static inline int64_t kshort_scan_step(int64_t len) {
    return len < RAY_CANCEL_ROWS ? RAY_CANCEL_ROWS / (1 + len) : 1;
}

/* 1: the paths a and b, from the same source, visit the same len nodes, 0:
 * not, -1: cancelled.  Counted as RAY_KSHORT_PREFIX for the root path of a
 * spur, else as RAY_KSHORT_POOL. */
static int kshort_same_paid(const int64_t* fwd_tgt, const int64_t* a, const int64_t* b,
                            int64_t len, bool prefix, int64_t* budget) {
    (void)prefix;
    for (int64_t lo = 0, hi; lo < len; lo = hi) {
        hi = kshort_run_end(lo, len);
        if (kshort_spend(budget, hi - lo)) return -1;
        KSHORT_COUNT(prefix ? RAY_KSHORT_PREFIX : RAY_KSHORT_POOL, hi - lo);
        if (!kshort_same_nodes(fwd_tgt, a, b, lo ? lo : 1, hi)) return 0;
    }
    return 1;
}

#ifdef DEBUG
int ray_kshort_same_for_test(const int64_t* fwd_tgt, const int64_t* a, const int64_t* b,
                             int64_t len, int64_t* budget) {
    return kshort_same_paid(fwd_tgt, a, b, len, false, budget);
}
#endif

/* The edges of a search's path from `from` to dst, in order, into out[0..cap);
 * returns their count, -1 when more than cap (parent links that cycle). */
static int64_t kshort_trace(const int64_t* parent, const int64_t* parent_edge,
                            int64_t from, int64_t dst, int64_t* out, int64_t cap) {
    int64_t hops = 0;
    for (int64_t v = dst; v != from; v = parent[v]) {
        if (v < 0 || hops >= cap) return -1;
        out[hops++] = parent_edge[v];
    }
    for (int64_t a = 0, z = hops - 1; a < z; a++, z--) {
        int64_t t = out[a]; out[a] = out[z]; out[z] = t;
    }
    return hops;
}

/* Checks the weight of each of the m kept edges, which edge e reads at row
 * rows[e] of the nw weights.  row_end: every row is known to lie below it,
 * 0 when that is not known.  *at is the first edge whose row is past the
 * column (*neg false) or whose weight is negative (*neg true), -1 if none.
 * Rows and weights are first read in storage order, each run of the rows
 * with the same run of the weights: when no row is past the column and no
 * weight is negative, all kept edges pass without a read through rows.
 * Otherwise, as a negative weight may be on a row the CSR dropped, the
 * weights are read by row.  The rows are not in the first pass when row_end
 * already puts them in the column.  Out of line, so that it does not change
 * how the spur loop of exec_k_shortest compiles.  False: cancelled. */
static __attribute__((noinline)) bool kshort_check_weights(const double* w, int64_t nw,
                                                           const int64_t* rows, int64_t m,
                                                           int64_t row_end, int64_t* budget,
                                                           int64_t* at, bool* neg) {
    *at = -1;
    if (m <= 0) return true;
    if (nw <= 0) { *at = 0; *neg = false; return true; }
    /* integer flags and unsigned compares (a corrupt row cannot wrap), so
     * that the loops vectorize */
    uint64_t bad = 0;
    bool rows_ok = row_end > 0 && row_end <= nw;
    int64_t nr = rows_ok ? 0 : m, ns = rows_ok ? row_end : nw;   /* rows, weights to read */
    int64_t len = nr > ns ? nr : ns;
    for (int64_t lo = 0, hi; lo < len && !bad; lo = hi) {
        hi = kshort_run_end(lo, len);
        if (kshort_spend(budget, hi - lo)) return false;
        KSHORT_COUNT(RAY_KSHORT_SETUP, hi - lo);
        int64_t both = hi < nr ? hi : nr, i = lo;
        if (both > ns) both = ns;
        for (; i < both; i++)
            bad |= (uint64_t)((uint64_t)rows[i] >= (uint64_t)nw) | (uint64_t)(w[i] < 0.0);
        for (int64_t e = hi < nr ? hi : nr; i < e; i++)  /* past the weights: rows only */
            bad |= (uint64_t)((uint64_t)rows[i] >= (uint64_t)nw);
        for (; i < hi; i++)                              /* past the rows: weights only */
            bad |= (uint64_t)(w[i] < 0.0);
    }
    if (RAY_LIKELY(!bad)) return true;
    for (int64_t lo = 0, hi; lo < m; lo = hi) {
        hi = kshort_run_end(lo, m);
        if (kshort_spend(budget, hi - lo)) return false;
        KSHORT_COUNT(RAY_KSHORT_SETUP, hi - lo);
        for (int64_t i = lo; i < hi; i++) {
            *neg = (uint64_t)rows[i] < (uint64_t)nw;
            if (!*neg || w[rows[i]] < 0.0) { *at = i; return true; }
        }
    }
    return true;
}

/* The pool of k-shortest: K rows of n, found paths and pending candidates
 * together.  Rows [0, found) hold the found paths, in order, and rows
 * [found, found+pending) the pending ones; a row's nodes, length and cost
 * are indexed by the row, so they move together.  Its scans are paid for
 * as above kshort_scan_step. */

/* 1: the path p of len nodes visits the same nodes as one of the paths in
 * rows [from, to), 0: none, -1: cancelled. */
static int kshort_pool_has(const int64_t* fwd_tgt, const int64_t* rows, int64_t n,
                           const int64_t* lens, int64_t from, int64_t to,
                           const int64_t* p, int64_t len, int64_t* budget) {
    bool whole = len < RAY_CANCEL_ROWS;   /* paths paid for with their nodes */
    int64_t per = whole ? 1 + len : 1, step = kshort_scan_step(len);
    for (int64_t lo = from, hi; lo < to; lo = hi) {
        hi = to - lo > step ? lo + step : to;
        if (kshort_spend(budget, (hi - lo) * per)) return -1;
        KSHORT_COUNT(RAY_KSHORT_POOL, (hi - lo) * per);
        for (int64_t c = lo; c < hi; c++) {
            if (lens[c] != len) continue;
            const int64_t* q = &rows[c * n];
            if (whole) {
                if (kshort_same_nodes(fwd_tgt, q, p, 1, len)) return 1;
            } else {
                int same = kshort_same_paid(fwd_tgt, q, p, len, false, budget);
                if (same) return same;
            }
        }
    }
    return 0;
}

/* The row in [from, to) (not empty) of the cheapest path (dearest false) or
 * the dearest (true), into *at; of equal costs, any.  False: cancelled. */
static bool kshort_pool_pick(const double* costs, int64_t from, int64_t to,
                             bool dearest, int64_t* budget, int64_t* at) {
    int64_t best = from;
    for (int64_t lo = from, hi; lo < to; lo = hi) {
        hi = kshort_run_end(lo, to);
        if (kshort_spend(budget, hi - lo)) return false;
        KSHORT_COUNT(RAY_KSHORT_POOL, hi - lo);
        for (int64_t c = lo; c < hi; c++)
            if (dearest ? costs[c] > costs[best] : costs[c] < costs[best]) best = c;
    }
    *at = best;
    return true;
}

/* Swaps rows a and b of the pool, through tmp (n nodes). */
static void kshort_pool_swap(int64_t* rows, int64_t n, int64_t* lens, double* costs,
                             int64_t a, int64_t b, int64_t* tmp) {
    memcpy(tmp, &rows[a * n], (size_t)lens[a] * sizeof(int64_t));
    memcpy(&rows[a * n], &rows[b * n], (size_t)lens[b] * sizeof(int64_t));
    memcpy(&rows[b * n], tmp, (size_t)lens[a] * sizeof(int64_t));
    int64_t l = lens[a]; lens[a] = lens[b]; lens[b] = l;
    double c = costs[a]; costs[a] = costs[b]; costs[b] = c;
}

/* exec_k_shortest: Yen's k-shortest paths via iterative masked Dijkstra */
ray_t* exec_k_shortest(ray_graph_t* g, ray_op_t* op,
                               ray_t* src_val, ray_t* dst_val) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "k shortest paths: the plan node has no graph extension");

    ray_rel_t* rel = (ray_rel_t*)ext->graph.rel;
    if (!rel || !rel->fwd.props) return ray_error("schema", "k shortest paths: the graph has no edge properties; build it with a weight column");

    int64_t n = rel->fwd.n_nodes;
    int64_t m = rel->fwd.n_edges;
    int64_t src_id = src_val->i64;
    int64_t dst_id = dst_val->i64;
    uint16_t K = ext->graph.max_iter;

    if (src_id < 0 || src_id >= n || dst_id < 0 || dst_id >= n)
        return ray_error("range", "graph.k-shortest: src and dst node ids must be in 0..%lld, got %lld and %lld", (long long)(n - 1), (long long)src_id, (long long)dst_id);

    int64_t weight_sym = ext->graph.weight_col_sym;
    ray_t* weight_vec = ray_table_col(rel->fwd.props, weight_sym);
    if (weight_vec && RAY_IS_ERR(weight_vec)) return weight_vec;
    if (!weight_vec) return ray_error("schema", "k shortest paths: the edge properties have no weight column");
    /* ray_rel_set_props takes any table: the column must be F64, and each
     * kept edge's row (by rowmap, past m when the CSR dropped edges) is
     * checked to lie in it below */
    if (weight_vec->type != RAY_F64) return ray_error("schema", "k shortest paths: the weight column must be F64");
    int64_t n_weights = weight_vec->len;
    double* weights_k = (double*)ray_data(weight_vec);

    int64_t* fwd_off = (int64_t*)ray_data(rel->fwd.offsets);
    int64_t* fwd_tgt = (int64_t*)ray_data(rel->fwd.targets);
    /* a saved CSR may come back without its rowmap, or with a file of another
     * type or length in its place (src/store/csr.c) */
    if (!rel->fwd.rowmap || rel->fwd.rowmap->type != RAY_I64 || rel->fwd.rowmap->len < m)
        return ray_error("schema", "k shortest paths: the graph has no I64 edge row map for its %lld edges", (long long)m);
    int64_t* fwd_row = (int64_t*)ray_data(rel->fwd.rowmap);

    int64_t heap_cap = (m > n ? m : n) + 1;

    ray_scratch_arena_t arena;
    ray_scratch_arena_init(&arena);

    /* Dijkstra working arrays */
    double*       dist_arr  = (double*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(double));
    int64_t*      parent    = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    int64_t*      par_edge  = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));
    bool*         vis       = (bool*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(bool));
    dijk_entry_t* heap      = (dijk_entry_t*)ray_scratch_arena_push(&arena,
                                    (size_t)heap_cap * sizeof(dijk_entry_t));
    bool*         node_mask = (bool*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(bool));
    /* Next nodes a spur search may not step to from its spur node, one per
     * found path */
    int64_t*      next_set  = (int64_t*)ray_scratch_arena_push(&arena, (size_t)K * sizeof(int64_t));

    /* The pool (above kshort_pool_has): K rows of up to n nodes (as
     * kshort_node() reads them), for the found paths and the pending
     * candidates, never more than K together.  With k paths found only K-k
     * more are returned, so a candidate that costs at least as much as K-k
     * pending ones is never needed: once the pool is full, a new candidate
     * takes the row of the dearest pending one if it is cheaper, and is
     * dropped if not.  Which of equal-cost paths is kept is unspecified. */
    int64_t* paths_data = (int64_t*)ray_scratch_arena_push(&arena, (size_t)K * (size_t)n * sizeof(int64_t));
    int64_t* path_lens  = (int64_t*)ray_scratch_arena_push(&arena, (size_t)K * sizeof(int64_t));
    double*  path_costs = (double*)ray_scratch_arena_push(&arena, (size_t)K * sizeof(double));

    /* Temp buffer for path reconstruction */
    int64_t* tmp_path = (int64_t*)ray_scratch_arena_push(&arena, (size_t)n * sizeof(int64_t));

    if (!dist_arr || !parent || !par_edge || !vis || !heap || !node_mask ||
        !next_set ||
        !paths_data || !path_lens || !path_costs || !tmp_path) {
        ray_scratch_arena_reset(&arena);
        return ray_error("oom", NULL);
    }

    int64_t num_found = 0;
    int64_t num_cand  = 0;
    int64_t dearest   = -1;   /* the row of the dearest pending path, -1: not known */
    int64_t budget    = RAY_CANCEL_ROWS;   /* work left before the next cancel poll */

    /* Every kept edge, reached or not, must have a weight row; like
     * Dijkstra, a negative weight is an error: it could make the parent
     * links of a search cycle.  Once per column attached (csr.h). */
    int64_t bad = -1;
    bool bad_neg = false;
    if (!ray_csr_weights_ok(&rel->fwd, weight_vec)) {
        if (!kshort_check_weights(weights_k, n_weights, fwd_row, m, ray_csr_row_end(&rel->fwd),
                                  &budget, &bad, &bad_neg))
            goto cancelled;
        if (bad < 0) ray_csr_set_weights_ok(&rel->fwd, weight_vec);
    }
    if (bad >= 0) {
        int64_t row = fwd_row[bad];
        ray_scratch_arena_reset(&arena);
        if (!bad_neg)
            return ray_error("schema", "k shortest paths: edge %lld reads weight row %lld, the column has %lld rows",
                             (long long)bad, (long long)row, (long long)n_weights);
        char t[32];
        ray_snprintf_c(t, sizeof t, "%g", weights_k[row]);
        return ray_error("domain", "graph.k-shortest: edge weights must be non-negative, got %s at edge %lld", t, (long long)row);
    }

    /* Step 1: Find shortest path P[0] */
    if (!dijkstra_masked(fwd_off, fwd_tgt, fwd_row, weights_k, n,
                         src_id, dst_id, 0.0, NULL, NULL, 0,
                         dist_arr, parent, par_edge, heap, vis)) goto cancelled;
    double d = dist_arr[dst_id];
    int64_t hops = -1;
    if (d < INFINITY) {
        tmp_path[0] = src_id;
        hops = kshort_trace(parent, par_edge, src_id, dst_id, tmp_path + 1, n - 1);
    }

    if (hops < 0) {
        ray_scratch_arena_reset(&arena);
        ray_t* nv = ray_vec_new(RAY_I64, 0); nv->len = 0;
        ray_t* dv = ray_vec_new(RAY_F64, 0); dv->len = 0;
        ray_t* pv = ray_vec_new(RAY_I64, 0); pv->len = 0;
        ray_t* result = ray_table_new(3);
        result = ray_table_add_col(result, sym_intern_safe("_path_id", 8), pv); ray_release(pv);
        result = ray_table_add_col(result, sym_intern_safe("_node", 5), nv); ray_release(nv);
        result = ray_table_add_col(result, sym_intern_safe("_dist", 5), dv); ray_release(dv);
        return result;
    }

    memcpy(&paths_data[0], tmp_path, (size_t)(hops + 1) * sizeof(int64_t));
    path_lens[0] = hops + 1;
    path_costs[0] = d;
    num_found = 1;

    /* Step 2: Iteratively find paths P[1]..P[K-1] */
    for (uint16_t k = 1; k < K; k++) {
        int64_t* prev_path = &paths_data[(int64_t)(k - 1) * n];
        int64_t prev_len = path_lens[k - 1];
        double root_cost = 0.0;   /* cost of prev_path[0..i] */

        /* The root path nodes before the spur node are masked; the root
         * path only grows along the spur loop, so clear once per path */
        if (!kshort_mask_clear(node_mask, n, &budget)) goto cancelled;

        for (int64_t i = 0; i < prev_len - 1; i++) {
            if (ray_cancel_poll()) goto cancelled;
            int64_t spur_node = kshort_node(fwd_tgt, prev_path, i);

            /* The root path grew by one edge since the last spur node */
            if (i > 0) {
                root_cost += weights_k[fwd_row[prev_path[i]]];
                node_mask[kshort_node(fwd_tgt, prev_path, i - 1)] = true;
            }

            /* Forbid the next node of each found path sharing the root
             * path: every parallel edge to it, so the search cannot find
             * the same nodes again over another of them */
            int64_t n_next = 0;
            bool whole = i + 1 < RAY_CANCEL_ROWS;   /* as in kshort_pool_has */
            int64_t per = whole ? i + 2 : 1, step = kshort_scan_step(i + 1);
            for (int64_t lo = 0, hi; lo < num_found; lo = hi) {
                hi = num_found - lo > step ? lo + step : num_found;
                if (kshort_spend(&budget, (hi - lo) * per)) goto cancelled;
                KSHORT_COUNT(RAY_KSHORT_PREFIX, (hi - lo) * per);
                for (int64_t j = lo; j < hi; j++) {
                    int64_t* pj = &paths_data[j * n];
                    if (path_lens[j] <= i + 1) continue;
                    if (pj != prev_path) {
                        if (whole) {
                            if (!kshort_same_nodes(fwd_tgt, pj, prev_path, 1, i + 1)) continue;
                        } else {
                            int same = kshort_same_paid(fwd_tgt, pj, prev_path, i + 1, true,
                                                        &budget);
                            if (same < 0) goto cancelled;
                            if (!same) continue;
                        }
                    }
                    next_set[n_next++] = fwd_tgt[pj[i + 1]];
                }
            }

            /* Dijkstra from spur to dst with masks, from the root path's
             * cost, so that dist[dst] sums the hops as the output does */
            if (!dijkstra_masked(fwd_off, fwd_tgt, fwd_row, weights_k, n,
                                 spur_node, dst_id, root_cost, node_mask, next_set, n_next,
                                 dist_arr, parent, par_edge, heap, vis)) goto cancelled;
            double total_cost = dist_arr[dst_id];
            if (total_cost == INFINITY) continue;

            /* The row it goes to: a free one, else the dearest pending
             * one's, if it costs more */
            int64_t at = num_found + num_cand;
            if (at == K) {
                if (dearest < 0 &&
                    !kshort_pool_pick(path_costs, num_found, K, true, &budget, &dearest))
                    goto cancelled;
                if (!(total_cost < path_costs[dearest])) continue;
                at = dearest;
            }

            /* Candidate: root path prev_path[0..i], then the spur path */
            memcpy(tmp_path, prev_path, (size_t)(i + 1) * sizeof(int64_t));
            int64_t spur_hops = kshort_trace(parent, par_edge, spur_node, dst_id,
                                             tmp_path + i + 1, n - 1 - i);
            if (spur_hops < 0) continue;
            int64_t total_len = i + 1 + spur_hops;

            /* Not a pending or found path again */
            int dup = kshort_pool_has(fwd_tgt, paths_data, n, path_lens, 0,
                                      num_found + num_cand, tmp_path, total_len, &budget);
            if (dup < 0) goto cancelled;
            if (dup) continue;

            memcpy(&paths_data[at * n], tmp_path, (size_t)total_len * sizeof(int64_t));
            path_lens[at] = total_len;
            path_costs[at] = total_cost;
            if (at == num_found + num_cand) num_cand++;
            else dearest = -1;
        }

        if (num_cand == 0) break;

        /* The cheapest pending path is path k: it trades rows with the
         * pending path in row k */
        int64_t best;
        if (!kshort_pool_pick(path_costs, num_found, num_found + num_cand, false,
                              &budget, &best))
            goto cancelled;
        if (best != num_found)
            kshort_pool_swap(paths_data, n, path_lens, path_costs, best, num_found, tmp_path);
        dearest = -1;
        num_found++;
        num_cand--;
    }

    /* Build output: _path_id, _node, _dist (running dist along each path) */
    int64_t total_rows = 0;
    for (int64_t k = 0; k < num_found; k++) total_rows += path_lens[k];

    ray_t* pid_vec  = ray_vec_new(RAY_I64, total_rows);
    ray_t* node_vec = ray_vec_new(RAY_I64, total_rows);
    ray_t* dist_vec = ray_vec_new(RAY_F64, total_rows);
    if (!pid_vec  || RAY_IS_ERR(pid_vec) ||
        !node_vec || RAY_IS_ERR(node_vec) ||
        !dist_vec || RAY_IS_ERR(dist_vec)) {
        ray_scratch_arena_reset(&arena);
        if (pid_vec  && !RAY_IS_ERR(pid_vec))  ray_release(pid_vec);
        if (node_vec && !RAY_IS_ERR(node_vec)) ray_release(node_vec);
        if (dist_vec && !RAY_IS_ERR(dist_vec)) ray_release(dist_vec);
        return ray_error("oom", NULL);
    }

    int64_t* pids  = (int64_t*)ray_data(pid_vec);
    int64_t* nodes_k = (int64_t*)ray_data(node_vec);
    double*  dists = (double*)ray_data(dist_vec);

    int64_t row = 0;
    for (int64_t k = 0; k < num_found; k++) {
        int64_t* path = &paths_data[k * n];
        int64_t pk_len = path_lens[k];
        double running = 0.0;
        for (int64_t j = 0; j < pk_len; j++) {
            pids[row]  = k;
            nodes_k[row] = kshort_node(fwd_tgt, path, j);
            if (j > 0) running += weights_k[fwd_row[path[j]]];
            dists[row] = running;
            row++;
        }
    }

    pid_vec->len  = total_rows;
    node_vec->len = total_rows;
    dist_vec->len = total_rows;

    ray_scratch_arena_reset(&arena);

    ray_t* result = ray_table_new(3);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(pid_vec); ray_release(node_vec); ray_release(dist_vec);
        return ray_error("oom", NULL);
    }
    result = ray_table_add_col(result, sym_intern_safe("_path_id", 8), pid_vec);
    ray_release(pid_vec);
    result = ray_table_add_col(result, sym_intern_safe("_node", 5), node_vec);
    ray_release(node_vec);
    result = ray_table_add_col(result, sym_intern_safe("_dist", 5), dist_vec);
    ray_release(dist_vec);
    return result;

cancelled:
    ray_scratch_arena_reset(&arena);
    return ray_error("cancel", NULL);
}
