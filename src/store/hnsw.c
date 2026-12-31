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

#include "hnsw.h"
#include "mem/sys.h"
#include "store/fileio.h"   /* ray_mkdir */
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <errno.h>

/* --------------------------------------------------------------------------
 * Distance dispatch — each metric maps to a scalar where lower = closer,
 * as required by the HNSW beam search.
 *
 *   COSINE  → 1 - cos(a, b)          (range [0, 2])
 *   L2      → sqrt(Σ (a_i - b_i)^2)  (Euclidean)
 *   IP      → -dot(a, b)             (negated so lower=closer)
 *
 * Note on L2: we keep the sqrt (true Euclidean), even
 * though omitting it preserves ordering.  The sqrt cost is dominated by
 * the inner loop on modern cores, and returning true distances avoids
 * surprising callers who compare against thresholds.
 * -------------------------------------------------------------------------- */

static double hnsw_cosine_dist(const float* a, const float* b, int32_t dim) {
    double dot = 0.0, na = 0.0, nb = 0.0;
    for (int32_t i = 0; i < dim; i++) {
        dot += (double)a[i] * b[i];
        na  += (double)a[i] * a[i];
        nb  += (double)b[i] * b[i];
    }
    double denom = sqrt(na) * sqrt(nb);
    if (isnan(na) || isnan(nb)) return NULL_F64;
    return (denom > 0.0) ? 1.0 - dot / denom : 1.0;
}

static double hnsw_l2_dist(const float* a, const float* b, int32_t dim) {
    double s = 0.0;
    for (int32_t i = 0; i < dim; i++) {
        double d = (double)a[i] - (double)b[i];
        s += d * d;
    }
    return sqrt(s);
}

static double hnsw_ip_dist(const float* a, const float* b, int32_t dim) {
    double dot = 0.0;
    for (int32_t i = 0; i < dim; i++) {
        dot += (double)a[i] * (double)b[i];
    }
    return -dot;
}

static double hnsw_dist(const ray_hnsw_t* idx, const float* a, const float* b) {
    switch ((ray_hnsw_metric_t)idx->metric) {
        case RAY_HNSW_L2: return hnsw_l2_dist(a, b, idx->dim);
        case RAY_HNSW_IP: return hnsw_ip_dist(a, b, idx->dim);
        case RAY_HNSW_COSINE: /* fallthrough */
        default: return hnsw_cosine_dist(a, b, idx->dim);
    }
}

/* --------------------------------------------------------------------------
 * Random level assignment (HNSW paper, Section 3.1)
 * -------------------------------------------------------------------------- */

static _Thread_local uint32_t hnsw_rng_state = 42;

static uint32_t hnsw_rand(void) {
    /* xorshift32 — fast, deterministic, no global state collision */
    uint32_t x = hnsw_rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    hnsw_rng_state = x;
    return x;
}

/* ml is the level factor 1/ln(M), computed once per build. */
static int32_t hnsw_random_level(double ml) {
    double r = (double)hnsw_rand() / (double)UINT32_MAX;
    if (r < 1e-10) r = 1e-10;
    int32_t level = (int32_t)floor(-log(r) * ml);
    if (level >= HNSW_MAX_LAYERS) level = HNSW_MAX_LAYERS - 1;
    return level;
}

/* --------------------------------------------------------------------------
 * Candidate heap (min-heap by distance for beam search)
 * -------------------------------------------------------------------------- */

typedef struct {
    int64_t id;     /* global node id */
    double  dist;   /* distance to query */
} hnsw_cand_t;

/* A missing distance loses even to +infinity (an F64 coordinate can
 * overflow when stored as F32). Keep equal distances tied as before. */
static inline bool closer(double a, double b) {
    return a < b || (isnan(b) && !isnan(a));
}

static void heap_sift_up(hnsw_cand_t* h, int64_t i) {
    while (i > 0) {
        int64_t p = (i - 1) / 2;
        if (!closer(h[i].dist, h[p].dist)) break;
        hnsw_cand_t tmp = h[p]; h[p] = h[i]; h[i] = tmp;
        i = p;
    }
}

static void heap_sift_down(hnsw_cand_t* h, int64_t n, int64_t i) {
    for (;;) {
        int64_t best = i;
        int64_t l = 2 * i + 1, r = 2 * i + 2;
        if (l < n && closer(h[l].dist, h[best].dist)) best = l;
        if (r < n && closer(h[r].dist, h[best].dist)) best = r;
        if (best == i) break;
        hnsw_cand_t tmp = h[best]; h[best] = h[i]; h[i] = tmp;
        i = best;
    }
}

/* Max-heap: sift keeping largest at top */
static void maxheap_sift_up(hnsw_cand_t* h, int64_t i) {
    while (i > 0) {
        int64_t p = (i - 1) / 2;
        if (!closer(h[p].dist, h[i].dist)) break;
        hnsw_cand_t tmp = h[p]; h[p] = h[i]; h[i] = tmp;
        i = p;
    }
}

static void maxheap_sift_down(hnsw_cand_t* h, int64_t n, int64_t i) {
    for (;;) {
        int64_t best = i;
        int64_t l = 2 * i + 1, r = 2 * i + 2;
        if (l < n && closer(h[best].dist, h[l].dist)) best = l;
        if (r < n && closer(h[best].dist, h[r].dist)) best = r;
        if (best == i) break;
        hnsw_cand_t tmp = h[best]; h[best] = h[i]; h[i] = tmp;
        i = best;
    }
}

/* --------------------------------------------------------------------------
 * Visited set (bitset)
 * -------------------------------------------------------------------------- */

typedef struct {
    uint8_t* bits;
    int64_t  n_nodes;
} hnsw_visited_t;

static hnsw_visited_t visited_new(int64_t n_nodes) {
    hnsw_visited_t v;
    v.n_nodes = n_nodes;
    size_t sz = ((size_t)n_nodes + 7) / 8;
    v.bits = (uint8_t*)ray_sys_alloc(sz);
    if (v.bits) memset(v.bits, 0, sz);
    return v;
}

static void visited_free(hnsw_visited_t* v) {
    if (v->bits) ray_sys_free(v->bits);
    v->bits = NULL;
}

static bool visited_test(const hnsw_visited_t* v, int64_t id) {
    if (id < 0 || id >= v->n_nodes) return true;
    return (v->bits[id / 8] >> (id % 8)) & 1;
}

static void visited_set(hnsw_visited_t* v, int64_t id) {
    if (id >= 0 && id < v->n_nodes)
        v->bits[id / 8] |= (uint8_t)(1 << (id % 8));
}

/* --------------------------------------------------------------------------
 * Layer helper: find index of global node id within a layer
 * -------------------------------------------------------------------------- */

static int64_t layer_local_idx(const ray_hnsw_layer_t* layer, int64_t global_id) {
    if (global_id < 0) return -1;

    /* Build emits increasing ids, with every id present at layer zero. */
    if (global_id < layer->n_nodes && layer->node_ids[global_id] == global_id)
        return global_id;

    int64_t lo = 0, hi = layer->n_nodes;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        int64_t id = layer->node_ids[mid];
        if (id == global_id) return mid;
        if (id < global_id) lo = mid + 1;
        else hi = mid;
    }

    /* Persisted layers allow arbitrary slot order, even at layer zero.
     * A binary search miss cannot rule out membership in that case. */
    for (int64_t i = 0; i < layer->n_nodes; i++) {
        if (layer->node_ids[i] == global_id) return i;
    }
    return -1;
}

/* Construction only. For each block of 64 global ids, record how many
 * members precede the block and which ids belong to this upper layer.
 * Build visits only members, in layers whose slots follow global id order. */
typedef struct {
    int64_t first;
    uint64_t members;
} hnsw_rank_t;

static int64_t layer_slot(const ray_hnsw_layer_t* layer, int64_t id, const hnsw_rank_t* ranks) {
    if (!ranks) return layer_local_idx(layer, id);
    const hnsw_rank_t* block = &ranks[id / 64];
    uint64_t below = (UINT64_C(1) << (id % 64)) - 1;
    return block->first + __builtin_popcountll(block->members & below);
}

/* Get neighbor list for a node in a layer (by global id) */
static int64_t* layer_neighbors(const ray_hnsw_layer_t* layer, int64_t global_id,
                                  const hnsw_rank_t* ranks, int64_t* out_M_max) {
    int64_t local = layer_slot(layer, global_id, ranks);
    if (local < 0) { *out_M_max = 0; return NULL; }
    *out_M_max = layer->M_max;
    return &layer->neighbors[local * layer->M_max];
}

/* Count actual (non -1) neighbors */
static int64_t count_neighbors(const int64_t* nb, int64_t M_max) {
    int64_t c = 0;
    for (int64_t i = 0; i < M_max; i++) {
        if (nb[i] < 0) break;
        c++;
    }
    return c;
}

/* Add a neighbor to a node's list (append if room) */
static bool add_neighbor(int64_t* nb, int64_t M_max, int64_t new_id) {
    for (int64_t i = 0; i < M_max; i++) {
        if (nb[i] < 0) { nb[i] = new_id; return true; }
        if (nb[i] == new_id) return true; /* already present */
    }
    return false; /* full */
}

/* --------------------------------------------------------------------------
 * Search layer: beam search on a single layer.
 *
 * When `accept` is non-NULL, behaves as a filtered iterative scan:
 *   - Candidate-queue expansion still walks through rejected neighbours so
 *     accepted descendants remain reachable (preserves graph connectivity).
 *   - Only nodes passing `accept(node_id, ctx)` enter the result heap.
 *   - Candidate capacity is widened to n_nodes so pathologically selective
 *     filters don't silently drop unexplored regions.
 *
 * When `accept` is NULL, behaviour is identical to the original ef-bounded
 * beam search.
 * -------------------------------------------------------------------------- */

/* Return value convention: non-negative = number of results written.
 * -1 = allocation failure (OOM) — callers must surface a distinct error
 * rather than treat it as "no matches". */
static int64_t hnsw_search_layer(
    const ray_hnsw_t* idx,
    const float* query,
    const int64_t* entry_points, int64_t n_entries,
    int32_t layer_idx, const hnsw_rank_t* ranks,
    int32_t ef,
    hnsw_cand_t* results /* pre-allocated, ef entries */,
    ray_hnsw_accept_fn accept, void* accept_ctx)
{
    const ray_hnsw_layer_t* layer = &idx->layers[layer_idx];

    hnsw_visited_t vis = visited_new(idx->n_nodes);
    if (!vis.bits) return -1;

    /* Candidate capacity.  Unfiltered: tight bound, standard HNSW.
     * Filtered: worst case is a full-graph scan, so budget n_nodes.
     * Memory: n_nodes * sizeof(hnsw_cand_t) = n_nodes * 16 bytes. */
    int64_t cand_cap = (int64_t)ef * 2 + n_entries + 1;
    if (accept && idx->n_nodes > cand_cap) cand_cap = idx->n_nodes;
    hnsw_cand_t* candidates = (hnsw_cand_t*)ray_sys_alloc((size_t)cand_cap * sizeof(hnsw_cand_t));
    if (!candidates) { visited_free(&vis); return -1; }
    int64_t cand_sz = 0;
    int64_t res_sz = 0;

    /* Initialize with entry points. */
    for (int64_t i = 0; i < n_entries; i++) {
        int64_t ep = entry_points[i];
        if (visited_test(&vis, ep)) continue;
        visited_set(&vis, ep);

        double d = hnsw_dist(idx, query, idx->vectors + ep * idx->dim);

        /* Always add to candidate queue. */
        candidates[cand_sz] = (hnsw_cand_t){ ep, d };
        heap_sift_up(candidates, cand_sz);
        cand_sz++;

        /* Add to results only if no filter, or filter accepts. */
        if (!accept || accept(ep, accept_ctx)) {
            results[res_sz] = (hnsw_cand_t){ ep, d };
            maxheap_sift_up(results, res_sz);
            res_sz++;
        }
    }

    /* Beam loop. */
    while (cand_sz > 0) {
        hnsw_cand_t closest = candidates[0];
        candidates[0] = candidates[cand_sz - 1];
        cand_sz--;
        if (cand_sz > 0) heap_sift_down(candidates, cand_sz, 0);

        /* Termination: closest unexpanded is worse than farthest accepted
         * AND we already have ef accepted.  When filtering, `res_sz`
         * counts only accepted nodes, so this naturally delays stopping
         * until we've collected ef accepted results. */
        if (res_sz >= ef && closer(results[0].dist, closest.dist)) break;

        int64_t M_max;
        int64_t* nb = layer_neighbors(layer, closest.id, ranks, &M_max);
        if (!nb) continue;

        for (int64_t i = 0; i < M_max; i++) {
            int64_t nid = nb[i];
            if (nid < 0) break;
            if (visited_test(&vis, nid)) continue;
            visited_set(&vis, nid);

            double d = hnsw_dist(idx, query, idx->vectors + nid * idx->dim);

            /* Candidate-queue gate.  Unfiltered: only push if the neighbour
             * could improve the top-ef.  Filtered: always push so rejected
             * nodes remain pathways to accepted descendants. */
            bool should_explore = accept != NULL ||
                                  res_sz < ef ||
                                  closer(d, results[0].dist);
            if (should_explore && cand_sz < cand_cap) {
                candidates[cand_sz] = (hnsw_cand_t){ nid, d };
                heap_sift_up(candidates, cand_sz);
                cand_sz++;
            }

            /* Result gate: only accepted nodes enter the top-K. */
            if (accept && !accept(nid, accept_ctx)) continue;

            if (res_sz < ef) {
                results[res_sz] = (hnsw_cand_t){ nid, d };
                maxheap_sift_up(results, res_sz);
                res_sz++;
            } else if (closer(d, results[0].dist)) {
                results[0] = (hnsw_cand_t){ nid, d };
                maxheap_sift_down(results, res_sz, 0);
            }
        }
    }

    ray_sys_free(candidates);
    visited_free(&vis);

    /* Sort results by distance ascending (insertion sort, ef is small) */
    for (int64_t i = 1; i < res_sz; i++) {
        hnsw_cand_t key = results[i];
        int64_t j = i - 1;
        while (j >= 0 && closer(key.dist, results[j].dist)) {
            results[j + 1] = results[j];
            j--;
        }
        results[j + 1] = key;
    }

    return res_sz;
}

/* --------------------------------------------------------------------------
 * Greedy closest: find single nearest neighbor in a layer (used during descent)
 * -------------------------------------------------------------------------- */

static int64_t hnsw_greedy_closest(const ray_hnsw_t* idx, const float* query,
                                     int64_t ep, int32_t layer_idx, const hnsw_rank_t* ranks) {
    const ray_hnsw_layer_t* layer = &idx->layers[layer_idx];
    double best_dist = hnsw_dist(idx, query, idx->vectors + ep * idx->dim);
    bool changed = true;

    while (changed) {
        changed = false;
        int64_t M_max;
        int64_t* nb = layer_neighbors(layer, ep, ranks, &M_max);
        if (!nb) break;

        for (int64_t i = 0; i < M_max; i++) {
            int64_t nid = nb[i];
            if (nid < 0) break;
            double d = hnsw_dist(idx, query, idx->vectors + nid * idx->dim);
            if (closer(d, best_dist)) {
                best_dist = d;
                ep = nid;
                changed = true;
            }
        }
    }
    return ep;
}

/* --------------------------------------------------------------------------
 * Neighbor selection: keep M closest neighbors (simple selection)
 * --------------------------------------------------------------------------
 *
 * Connect new_id into node_id's neighbor list, applying "keep M closest"
 * selection when the list is already full.
 *
 * Background: M_keep == M_max in this build (layer M_max equals the connect
 * budget M / M_max0), so the old prune_neighbors() guard `count <= M_keep`
 * was always true and prune was a no-op — meaning a saturated list silently
 * dropped every back-link, degrading recall.  Here we instead consider the
 * combined set {existing neighbors} ∪ {new_id}, rank by distance to node_id,
 * and keep the M_keep closest.  If new_id is farther than all M current
 * neighbors it is correctly not added (standard HNSW heuristic); otherwise it
 * displaces the current farthest.
 *
 * Returns true if new_id ended up in the list, false if it was farther than
 * all kept neighbors (a legitimate, non-silent drop). */
static bool hnsw_connect_neighbor(const ray_hnsw_t* idx, int64_t node_id,
                                   int64_t* nb, int64_t M_max, int64_t M_keep,
                                   int64_t new_id) {
    /* Fast path: room available (or already present). */
    if (add_neighbor(nb, M_max, new_id)) return true;

    /* List is full.  Build combined candidate set and keep M_keep closest. */
    int64_t count = count_neighbors(nb, M_max);
    int64_t total = count + 1;
    hnsw_cand_t* ranked = (hnsw_cand_t*)ray_sys_alloc((size_t)total * sizeof(hnsw_cand_t));
    if (!ranked) return false; /* OOM: leave list unchanged (no corruption) */

    const float* vec = idx->vectors + node_id * idx->dim;
    for (int64_t i = 0; i < count; i++) {
        ranked[i].id = nb[i];
        ranked[i].dist = hnsw_dist(idx, vec, idx->vectors + nb[i] * idx->dim);
    }
    ranked[count].id = new_id;
    ranked[count].dist = hnsw_dist(idx, vec, idx->vectors + new_id * idx->dim);

    /* Insertion sort by distance ascending (lists are small, <= M_max+1). */
    for (int64_t i = 1; i < total; i++) {
        hnsw_cand_t key = ranked[i];
        int64_t j = i - 1;
        while (j >= 0 && closer(key.dist, ranked[j].dist)) {
            ranked[j + 1] = ranked[j];
            j--;
        }
        ranked[j + 1] = key;
    }

    bool kept = false;
    int64_t keep = (M_keep < M_max) ? M_keep : M_max;
    for (int64_t i = 0; i < M_max; i++) {
        if (i < keep && i < total) {
            nb[i] = ranked[i].id;
            if (ranked[i].id == new_id) kept = true;
        } else {
            nb[i] = -1;
        }
    }

    ray_sys_free(ranked);
    return kept;
}

/* --------------------------------------------------------------------------
 * HNSW Build (Algorithm 1 from HNSW paper)
 * -------------------------------------------------------------------------- */

ray_hnsw_t* ray_hnsw_build(const float* vectors, int64_t n_nodes, int32_t dim,
                           ray_hnsw_metric_t metric,
                           int32_t M, int32_t ef_construction) {
    if (!vectors || n_nodes <= 0 || dim <= 0) return NULL;
    /* Overflow guard: n_nodes * dim * sizeof(float) sizes the copied vector
     * block and also indexes every distance computation (vectors + id*dim).
     * If it wraps size_t the copy under-allocates and the memcpy below — and
     * later reads during construction — run past the buffer.  Reject before
     * any allocation.  Mirrors the per-layer neighbor guard in the loader.
     * n_nodes and dim are > 0 here, so the divide is safe. */
    if ((uint64_t)n_nodes > SIZE_MAX / sizeof(float) / (uint64_t)dim) return NULL;
    if (M <= 0) M = HNSW_DEFAULT_M;
    if (ef_construction <= 0) ef_construction = HNSW_DEFAULT_EF_C;
    if (metric < RAY_HNSW_COSINE || metric > RAY_HNSW_IP) metric = RAY_HNSW_COSINE;

    ray_hnsw_t* idx = (ray_hnsw_t*)ray_sys_alloc(sizeof(ray_hnsw_t));
    if (!idx) return NULL;
    memset(idx, 0, sizeof(ray_hnsw_t));

    idx->n_nodes = n_nodes;
    idx->dim = dim;
    idx->M = M;
    idx->M_max0 = 2 * M;
    idx->ef_construction = ef_construction;
    idx->metric = (int32_t)metric;
    idx->entry_point = 0;
    /* Copy vectors so the index owns its data — prevents use-after-free
     * if the caller frees the original buffer. */
    size_t vec_bytes = (size_t)n_nodes * (size_t)dim * sizeof(float);
    float* vec_copy = (float*)ray_sys_alloc(vec_bytes);
    if (!vec_copy) { ray_sys_free(idx); return NULL; }
    memcpy(vec_copy, vectors, vec_bytes);
    idx->vectors = vec_copy;
    idx->owns_data = true;

    /* Allocate node levels */
    idx->node_level = (int8_t*)ray_sys_alloc((size_t)n_nodes * sizeof(int8_t));
    if (!idx->node_level) { ray_hnsw_free(idx); return NULL; }

    /* Assign random levels to all nodes. ln(1) is 0, so M=1 gets factor 0
     * and a flat graph (every node at level 0) instead of 1/0. */
    double ml = M > 1 ? 1.0 / log((double)M) : 0.0;
    int32_t max_level = 0;
    for (int64_t i = 0; i < n_nodes; i++) {
        int32_t level = hnsw_random_level(ml);
        idx->node_level[i] = (int8_t)level;
        if (level > max_level) max_level = level;
    }
    idx->n_layers = max_level + 1;

    /* One zero-filled block per 64 rows per upper layer. If the optional
     * map cannot be allocated, use the same ordered lookup as queries. */
    size_t blocks = ((size_t)n_nodes + 63) / 64;
    hnsw_rank_t* ranks[HNSW_MAX_LAYERS] = { NULL };
    if (max_level > 0 && blocks <= SIZE_MAX / sizeof(hnsw_rank_t) / (size_t)max_level) {
        ranks[1] = ray_sys_alloc(blocks * (size_t)max_level * sizeof(hnsw_rank_t));
        if (ranks[1]) {
            for (int32_t l = 2; l <= max_level; l++)
                ranks[l] = ranks[1] + (l - 1) * blocks;
        }
    }

    /* Allocate layers */
    for (int32_t l = 0; l < idx->n_layers; l++) {
        ray_hnsw_layer_t* layer = &idx->layers[l];

        /* Count nodes at this layer */
        int64_t count = 0;
        for (int64_t i = 0; i < n_nodes; i++) {
            if (idx->node_level[i] >= l) count++;
        }
        layer->n_nodes = count;
        layer->M_max = (l == 0) ? idx->M_max0 : M;

        /* Allocate neighbor array and node_ids mapping */
        size_t nb_size = (size_t)count * (size_t)layer->M_max * sizeof(int64_t);
        layer->neighbors = (int64_t*)ray_sys_alloc(nb_size);
        layer->node_ids  = (int64_t*)ray_sys_alloc((size_t)count * sizeof(int64_t));
        if (!layer->neighbors || !layer->node_ids) {
            goto fail;
        }

        /* Initialize neighbors to -1 (empty) */
        memset(layer->neighbors, 0xFF, nb_size);

        /* Fill node_ids mapping */
        int64_t j = 0;
        for (int64_t i = 0; i < n_nodes; i++) {
            if (idx->node_level[i] >= l) {
                if (ranks[l]) {
                    hnsw_rank_t* block = &ranks[l][i / 64];
                    if (!block->members) block->first = j;
                    block->members |= UINT64_C(1) << (i % 64);
                }
                layer->node_ids[j++] = i;
            }
        }
    }

    /* Temp buffer for search results during construction */
    int64_t max_ef = ef_construction > idx->M_max0 ? ef_construction : idx->M_max0;
    hnsw_cand_t* search_buf = (hnsw_cand_t*)ray_sys_alloc((size_t)(max_ef + 1) * sizeof(hnsw_cand_t));
    if (!search_buf) goto fail;

    /* Insert nodes one by one */
    for (int64_t i = 1; i < n_nodes; i++) {
        /* Cancellation checkpoint (boundary-only: one per node, not per beam
         * step).  Reuse the in-loop OOM unwind — free-and-return-NULL; the
         * caller surfaces ray_error("cancel", ...). */
        if (ray_interrupted()) {
            goto fail_search;
        }
        const float* vec = vectors + i * dim;
        int32_t node_level = (uint8_t)idx->node_level[i];

        /* Only levels up to the current entry point have already been
         * populated; higher levels belong to nodes inserted later. */
        int64_t ep = idx->entry_point;
        int32_t ep_level = (uint8_t)idx->node_level[ep];
        for (int32_t l = ep_level; l > node_level; l--) {
            ep = hnsw_greedy_closest(idx, vec, ep, l, ranks[l]);
        }

        /* Pass 2: Insert into layers [node_level ... 0] */
        for (int32_t l = node_level; l >= 0; l--) {
            /* This node is the first inserted node on each newly created
             * upper layer, so there are no neighbors to search there yet. */
            if (l > ep_level) continue;
            ray_hnsw_layer_t* layer = &idx->layers[l];
            int64_t M_max_l = layer->M_max;
            int64_t M_keep = (l == 0) ? idx->M_max0 : M;

            /* Search for ef_construction nearest neighbors at this layer */
            int64_t n_found = hnsw_search_layer(idx, vec, &ep, 1, l, ranks[l],
                                                  ef_construction, search_buf,
                                                  NULL, NULL);
            if (n_found < 0) {
                /* Allocation failed inside the beam — abort the build
                 * rather than producing a half-connected index. */
                goto fail_search;
            }

            /* Connect node i to the M nearest found */
            int64_t local_i = layer_slot(layer, i, ranks[l]);
            if (local_i < 0) continue;

            int64_t* my_nb = &layer->neighbors[local_i * M_max_l];
            int64_t n_connect = (n_found < M_keep) ? n_found : M_keep;
            for (int64_t j = 0; j < n_connect; j++) {
                my_nb[j] = search_buf[j].id;
            }

            /* Add bidirectional edges: each neighbor also gets i */
            for (int64_t j = 0; j < n_connect; j++) {
                int64_t nb_id = search_buf[j].id;
                int64_t nb_local = layer_slot(layer, nb_id, ranks[l]);
                if (nb_local < 0) continue;

                int64_t* their_nb = &layer->neighbors[nb_local * M_max_l];
                /* Insert i into nb_id's list, displacing the farthest neighbor
                 * when full (keep the M_keep closest).  Previously a full list
                 * silently dropped the back-link, degrading recall. */
                hnsw_connect_neighbor(idx, nb_id, their_nb, M_max_l, M_keep, i);
            }

            /* Update ep for next lower layer */
            if (n_found > 0) ep = search_buf[0].id;
        }

        /* Update entry point if this node has higher level */
        if (node_level > idx->node_level[idx->entry_point]) {
            idx->entry_point = i;
        }
    }

    ray_sys_free(search_buf);
    ray_sys_free(ranks[1]);
    return idx;

fail_search:
    ray_sys_free(search_buf);
fail:
    ray_sys_free(ranks[1]);
    ray_hnsw_free(idx);
    return NULL;
}

/* --------------------------------------------------------------------------
 * Free
 * -------------------------------------------------------------------------- */

void ray_hnsw_free(ray_hnsw_t* idx) {
    if (!idx) return;
    for (int32_t l = 0; l < idx->n_layers; l++) {
        if (idx->layers[l].neighbors) ray_sys_free(idx->layers[l].neighbors);
        if (idx->layers[l].node_ids) ray_sys_free(idx->layers[l].node_ids);
    }
    if (idx->node_level) ray_sys_free(idx->node_level);
    if (idx->owns_data && idx->vectors) ray_sys_free((void*)idx->vectors);
    ray_sys_free(idx);
}

ray_hnsw_t* ray_hnsw_clone(const ray_hnsw_t* src) {
    if (!src) return NULL;

    ray_hnsw_t* dst = (ray_hnsw_t*)ray_sys_alloc(sizeof(ray_hnsw_t));
    if (!dst) return NULL;
    memset(dst, 0, sizeof(ray_hnsw_t));

    /* Scalars — straight copy. */
    dst->n_nodes         = src->n_nodes;
    dst->dim             = src->dim;
    dst->n_layers        = src->n_layers;
    dst->M               = src->M;
    dst->M_max0          = src->M_max0;
    dst->ef_construction = src->ef_construction;
    dst->metric          = src->metric;
    dst->entry_point     = src->entry_point;
    dst->owns_data       = true;

    /* node_level */
    if (src->n_nodes > 0 && src->node_level) {
        size_t sz = (size_t)src->n_nodes * sizeof(int8_t);
        dst->node_level = (int8_t*)ray_sys_alloc(sz);
        if (!dst->node_level) { ray_hnsw_free(dst); return NULL; }
        memcpy(dst->node_level, src->node_level, sz);
    }

    /* Vectors */
    if (src->n_nodes > 0 && src->dim > 0 && src->vectors) {
        size_t vec_bytes = (size_t)src->n_nodes * (size_t)src->dim * sizeof(float);
        float* vcopy = (float*)ray_sys_alloc(vec_bytes);
        if (!vcopy) { ray_hnsw_free(dst); return NULL; }
        memcpy(vcopy, src->vectors, vec_bytes);
        dst->vectors = vcopy;
    }

    /* Per-layer neighbor + node_id arrays */
    for (int32_t l = 0; l < src->n_layers; l++) {
        const ray_hnsw_layer_t* sl = &src->layers[l];
        ray_hnsw_layer_t*       dl = &dst->layers[l];
        dl->n_nodes = sl->n_nodes;
        dl->M_max   = sl->M_max;

        if (sl->n_nodes > 0 && sl->M_max > 0 && sl->neighbors) {
            size_t nb = (size_t)sl->n_nodes * (size_t)sl->M_max * sizeof(int64_t);
            dl->neighbors = (int64_t*)ray_sys_alloc(nb);
            if (!dl->neighbors) { ray_hnsw_free(dst); return NULL; }
            memcpy(dl->neighbors, sl->neighbors, nb);
        }
        if (sl->n_nodes > 0 && sl->node_ids) {
            size_t sz = (size_t)sl->n_nodes * sizeof(int64_t);
            dl->node_ids = (int64_t*)ray_sys_alloc(sz);
            if (!dl->node_ids) { ray_hnsw_free(dst); return NULL; }
            memcpy(dl->node_ids, sl->node_ids, sz);
        }
    }

    return dst;
}

/* --------------------------------------------------------------------------
 * Search: find K approximate nearest neighbors
 * -------------------------------------------------------------------------- */

int64_t ray_hnsw_search(const ray_hnsw_t* idx,
                         const float* query, int32_t dim,
                         int64_t k, int32_t ef_search,
                         int64_t* out_ids, double* out_dists) {
    return ray_hnsw_search_filter(idx, query, dim, k, ef_search, NULL, NULL, out_ids, out_dists);
}

/* --------------------------------------------------------------------------
 * Filtered iterative-scan search: only returns nodes passing `accept(node_id, ctx)`.
 *
 * The beam search explores the graph normally (including through rejected
 * nodes, preserving connectivity to accepted descendants); only accepted
 * nodes enter the result heap.  Falls back to a full-graph walk for
 * pathologically selective filters — bounded by n_nodes memory.
 * -------------------------------------------------------------------------- */

int64_t ray_hnsw_search_filter(const ray_hnsw_t* idx,
                               const float* query, int32_t dim,
                               int64_t k, int32_t ef_search,
                               ray_hnsw_accept_fn accept, void* ctx,
                               int64_t* out_ids, double* out_dists) {
    if (!idx || !query || dim != idx->dim || k <= 0) return 0;
    if (ef_search < k) ef_search = (int32_t)k;
    if (idx->n_nodes == 0) return 0;

    /* With a missing query coordinate every distance is missing. The
     * graph may not reach k rows, so take eligible ids directly in order. */
    for (int32_t j = 0; j < dim; j++) {
        if (!isnan(query[j])) continue;
        int64_t count = 0;
        for (int64_t i = 0; i < idx->n_nodes && count < k; i++) {
            if (accept && !accept(i, ctx)) continue;
            out_ids[count] = i;
            out_dists[count++] = NULL_F64;
        }
        return count;
    }

    /* Descent through upper layers is filter-unaware — we only use those
     * layers to pick the layer-0 entry point.  The filter applies on
     * layer 0 where the result set is collected. */
    int64_t ep = idx->entry_point;
    for (int32_t l = idx->n_layers - 1; l >= 1; l--) {
        ep = hnsw_greedy_closest(idx, query, ep, l, NULL);
    }

    hnsw_cand_t* results = (hnsw_cand_t*)ray_sys_alloc(
        (size_t)ef_search * sizeof(hnsw_cand_t));
    if (!results) return -1;  /* OOM */

    int64_t n_found = hnsw_search_layer(idx, query, &ep, 1, 0, NULL, ef_search, results,
                                         accept, ctx);
    if (n_found < 0) {
        ray_sys_free(results);
        return -1;
    }

    int64_t result_count = (n_found < k) ? n_found : k;
    for (int64_t i = 0; i < result_count; i++) {
        out_ids[i]   = results[i].id;
        out_dists[i] = isnan(results[i].dist) ? NULL_F64 : results[i].dist;
    }

    ray_sys_free(results);
    return result_count;
}

/* --------------------------------------------------------------------------
 * Accessors
 * -------------------------------------------------------------------------- */

int32_t ray_hnsw_dim(const ray_hnsw_t* idx) {
    return idx ? idx->dim : 0;
}

/* --------------------------------------------------------------------------
 * Persistence: save/load/mmap
 *
 * File layout in directory:
 *   hnsw_header.bin  — fixed-size header
 *   hnsw_levels.bin  — node_level[n_nodes]
 *   hnsw_layer_N.bin — per-layer: neighbors + node_ids
 * -------------------------------------------------------------------------- */

typedef struct {
    int64_t n_nodes;
    int32_t dim;
    int32_t n_layers;
    int32_t M;
    int32_t M_max0;
    int32_t ef_construction;
    int32_t metric;        /* ray_hnsw_metric_t (was _pad; old files saved 0 = COSINE) */
    int64_t entry_point;
} hnsw_file_header_t;

/* Room for an index file path: the .emb.hnsw.set / .emb.hnsw.get wrappers
 * accept a directory of up to 1022 bytes, and the longest file name,
 * "/hnsw_layer_<int32>.bin", adds at most 27 more plus the NUL. */
#define HNSW_PATH_CAP 1088

/* Writes "<dir>/<name>" (or "<dir>/hnsw_layer_<layer>.bin" when name is
 * NULL) into out[HNSW_PATH_CAP].  False when it does not fit: the caller
 * refuses the directory rather than open a file at a name cut short. */
static bool hnsw_file_path(char* out, const char* dir, const char* name, int32_t layer) {
    int n = name ? snprintf(out, HNSW_PATH_CAP, "%s/%s", dir, name)
                 : snprintf(out, HNSW_PATH_CAP, "%s/hnsw_layer_%d.bin", dir, (int)layer);
    return n >= 0 && (size_t)n < HNSW_PATH_CAP;
}

/* True when every index file name under dir fits in out[HNSW_PATH_CAP]: the
 * widest layer name, "hnsw_layer_<INT32_MIN>.bin", is longer than any other.
 * Save and load share this limit, so what one writes the other can read. */
static bool hnsw_dir_fits(char* out, const char* dir) {
    return hnsw_file_path(out, dir, NULL, INT32_MIN);
}

ray_err_t ray_hnsw_save(const ray_hnsw_t* idx, const char* dir) {
    if (!idx || !dir) return RAY_ERR_IO;

    char path[HNSW_PATH_CAP];
    FILE* f;

    /* Every name must fit before anything is created. */
    if (!hnsw_dir_fits(path, dir)) return RAY_ERR_IO;

    if (ray_mkdir(dir) != RAY_OK) return RAY_ERR_IO;

    /* Write header */
    if (!hnsw_file_path(path, dir, "hnsw_header.bin", 0)) return RAY_ERR_IO;
    f = fopen(path, "wb");
    if (!f) return RAY_ERR_IO;
    hnsw_file_header_t hdr = {
        .n_nodes = idx->n_nodes,
        .dim = idx->dim,
        .n_layers = idx->n_layers,
        .M = idx->M,
        .M_max0 = idx->M_max0,
        .ef_construction = idx->ef_construction,
        .metric = idx->metric,
        .entry_point = idx->entry_point
    };
    if (fwrite(&hdr, sizeof(hdr), 1, f) != 1) { fclose(f); return RAY_ERR_IO; }
    if (fclose(f) != 0) return RAY_ERR_IO;

    /* Write node levels */
    if (!hnsw_file_path(path, dir, "hnsw_levels.bin", 0)) return RAY_ERR_IO;
    f = fopen(path, "wb");
    if (!f) return RAY_ERR_IO;
    if (fwrite(idx->node_level, sizeof(int8_t), (size_t)idx->n_nodes, f) !=
        (size_t)idx->n_nodes) {
        fclose(f); return RAY_ERR_IO;
    }
    if (fclose(f) != 0) return RAY_ERR_IO;

    /* Write each layer */
    for (int32_t l = 0; l < idx->n_layers; l++) {
        const ray_hnsw_layer_t* layer = &idx->layers[l];
        if (!hnsw_file_path(path, dir, NULL, l)) return RAY_ERR_IO;
        f = fopen(path, "wb");
        if (!f) return RAY_ERR_IO;

        /* Write layer metadata: n_nodes, M_max */
        if (fwrite(&layer->n_nodes, sizeof(int64_t), 1, f) != 1) { fclose(f); return RAY_ERR_IO; }
        if (fwrite(&layer->M_max, sizeof(int64_t), 1, f) != 1) { fclose(f); return RAY_ERR_IO; }

        /* Write neighbors */
        size_t nb_count = (size_t)layer->n_nodes * (size_t)layer->M_max;
        if (nb_count > 0) {
            if (fwrite(layer->neighbors, sizeof(int64_t), nb_count, f) != nb_count) {
                fclose(f); return RAY_ERR_IO;
            }
        }

        /* Write node_ids */
        if (layer->n_nodes > 0) {
            if (fwrite(layer->node_ids, sizeof(int64_t), (size_t)layer->n_nodes, f) !=
                (size_t)layer->n_nodes) {
                fclose(f); return RAY_ERR_IO;
            }
        }

        if (fclose(f) != 0) return RAY_ERR_IO;
    }

    /* Write vectors */
    if (!hnsw_file_path(path, dir, "hnsw_vectors.bin", 0)) return RAY_ERR_IO;
    f = fopen(path, "wb");
    if (!f) return RAY_ERR_IO;
    size_t vec_count = (size_t)idx->n_nodes * (size_t)idx->dim;
    if (vec_count > 0) {
        if (fwrite(idx->vectors, sizeof(float), vec_count, f) != vec_count) {
            fclose(f); return RAY_ERR_IO;
        }
    }
    if (fclose(f) != 0) return RAY_ERR_IO;

    return RAY_OK;
}

/* Whether the vectors block — n_nodes * dim * sizeof(float) — fits in size_t.
 * Split out of hnsw_load_impl so the overflow guard can be unit-tested
 * directly.  n_nodes and dim come from an untrusted on-disk header; if the
 * product wraps size_t the allocation under-sizes the buffer that the
 * following fread then overruns (a heap-overflow write from a crafted file),
 * so the loader must reject such a header before allocating.  Non-positive
 * dims are rejected too.  Mirrors the per-layer neighbor guard. */
bool ray_hnsw_vec_size_valid(int64_t n_nodes, int32_t dim) {
    if (n_nodes <= 0 || dim <= 0) return false;
    return (uint64_t)n_nodes <= SIZE_MAX / sizeof(float) / (uint64_t)dim;
}

/* Validate and repair the graph topology before making the loaded index
 * available to search.  All ids in these files are untrusted: a bad neighbor
 * used to reach hnsw_greedy_closest() or hnsw_search_layer() becomes an
 * unchecked offset into idx->vectors.  The node_ids mapping is equally
 * important — a duplicate, missing, or wrong-level entry can make a
 * valid-looking layer resolve the wrong neighbor block.  Legacy lower-layer
 * links are removed in place and reported through repaired_links; every other
 * inconsistency fails.
 */
static bool hnsw_validate_and_repair_persisted_layers(ray_hnsw_t* idx,
                                                       int64_t* repaired_links) {
    if (repaired_links) *repaired_links = 0;
    if (!idx || !idx->node_level || idx->n_nodes <= 0 || idx->n_layers <= 0 ||
        idx->n_layers > HNSW_MAX_LAYERS)
        return false;

    if (idx->entry_point < 0 || (uint64_t)idx->entry_point >= (uint64_t)idx->n_nodes)
        return false;

    bool entry_on_top_layer = false;
    for (int64_t id = 0; id < idx->n_nodes; id++) {
        int8_t level = idx->node_level[id];
        if (level < 0 || level >= idx->n_layers)
            return false;
        if (id == idx->entry_point)
            entry_on_top_layer = level == idx->n_layers - 1;
    }
    if (!entry_on_top_layer) return false;

    uint8_t* seen = (uint8_t*)ray_sys_alloc((size_t)idx->n_nodes);
    if (!seen) return false;

    bool valid = true;
    for (int32_t l = 0; l < idx->n_layers && valid; l++) {
        const ray_hnsw_layer_t* layer = &idx->layers[l];
        int64_t expected = 0;
        for (int64_t id = 0; id < idx->n_nodes; id++)
            if (idx->node_level[id] >= l) expected++;
        int64_t expected_M = l == 0 ? idx->M_max0 : idx->M;
        if (layer->n_nodes != expected || layer->M_max != expected_M ||
            !layer->node_ids || !layer->neighbors) {
            valid = false;
            break;
        }

        memset(seen, 0, (size_t)idx->n_nodes);
        for (int64_t i = 0; i < layer->n_nodes && valid; i++) {
            int64_t id = layer->node_ids[i];
            if (id < 0 || id >= idx->n_nodes || idx->node_level[id] < l || seen[id]) {
                valid = false;
                break;
            }
            seen[id] = 1;
        }

        for (int64_t i = 0; i < layer->n_nodes && valid; i++) {
            bool empty_seen = false;
            int64_t* neighbors =
                &layer->neighbors[(size_t)i * (size_t)layer->M_max];
            int64_t kept = 0;
            for (int64_t j = 0; j < layer->M_max; j++) {
                int64_t id = neighbors[j];
                if (id == -1) {
                    empty_seen = true;
                    continue;
                }
                if (empty_seen || id < 0 || id >= idx->n_nodes) {
                    valid = false;
                    break;
                }
                /* Older builders could persist the entry point as a one-way
                 * edge even when it was absent from this upper layer. Such an
                 * edge was unusable; drop it while preserving valid neighbors. */
                if (idx->node_level[id] < l) {
                    if (repaired_links) (*repaired_links)++;
                    continue;
                }
                neighbors[kept++] = id;
            }
            while (valid && kept < layer->M_max)
                neighbors[kept++] = -1;
        }
    }

    ray_sys_free(seen);
    return valid;
}

static ray_hnsw_t* hnsw_load_impl(const char* dir, bool use_mmap) {
    if (!dir) return NULL;
    (void)use_mmap; /* mmap optimization deferred — both paths read into memory */

    char path[HNSW_PATH_CAP];
    FILE* f;

    /* A directory too long for any index file name is refused before any
     * open, whatever layer count the header would give. */
    if (!hnsw_dir_fits(path, dir)) return NULL;

    /* Read header */
    if (!hnsw_file_path(path, dir, "hnsw_header.bin", 0)) return NULL;
    f = fopen(path, "rb");
    if (!f) return NULL;
    hnsw_file_header_t hdr;
    if (fread(&hdr, sizeof(hdr), 1, f) != 1) { fclose(f); return NULL; }
    fclose(f);

    if (hdr.n_nodes <= 0 || hdr.dim <= 0 || hdr.n_layers <= 0 ||
        hdr.n_layers > HNSW_MAX_LAYERS ||
        hdr.M <= 0 || hdr.M_max0 <= 0 ||
        hdr.entry_point < 0 || hdr.entry_point >= hdr.n_nodes) return NULL;

    /* Reject a header whose vectors block would overflow size_t, before any
     * allocation (see ray_hnsw_vec_size_valid). */
    if (!ray_hnsw_vec_size_valid(hdr.n_nodes, hdr.dim)) return NULL;

    ray_hnsw_t* idx = (ray_hnsw_t*)ray_sys_alloc(sizeof(ray_hnsw_t));
    if (!idx) return NULL;
    memset(idx, 0, sizeof(ray_hnsw_t));

    idx->n_nodes = hdr.n_nodes;
    idx->dim = hdr.dim;
    idx->n_layers = hdr.n_layers;
    idx->M = hdr.M;
    idx->M_max0 = hdr.M_max0;
    idx->ef_construction = hdr.ef_construction;
    idx->metric = (hdr.metric >= RAY_HNSW_COSINE && hdr.metric <= RAY_HNSW_IP)
                  ? hdr.metric : RAY_HNSW_COSINE;
    idx->entry_point = hdr.entry_point;
    idx->vectors = NULL;
    idx->owns_data = true;

    /* Read node levels */
    if (!hnsw_file_path(path, dir, "hnsw_levels.bin", 0)) { ray_hnsw_free(idx); return NULL; }
    f = fopen(path, "rb");
    if (!f) { ray_hnsw_free(idx); return NULL; }
    idx->node_level = (int8_t*)ray_sys_alloc((size_t)hdr.n_nodes * sizeof(int8_t));
    if (!idx->node_level) { fclose(f); ray_hnsw_free(idx); return NULL; }
    if (fread(idx->node_level, sizeof(int8_t), (size_t)hdr.n_nodes, f) !=
        (size_t)hdr.n_nodes) {
        fclose(f); ray_hnsw_free(idx); return NULL;
    }
    fclose(f);

    /* Read each layer */
    for (int32_t l = 0; l < hdr.n_layers; l++) {
        ray_hnsw_layer_t* layer = &idx->layers[l];
        if (!hnsw_file_path(path, dir, NULL, l)) { ray_hnsw_free(idx); return NULL; }
        f = fopen(path, "rb");
        if (!f) { ray_hnsw_free(idx); return NULL; }

        /* Read layer metadata */
        if (fread(&layer->n_nodes, sizeof(int64_t), 1, f) != 1) { fclose(f); ray_hnsw_free(idx); return NULL; }
        if (fread(&layer->M_max, sizeof(int64_t), 1, f) != 1) { fclose(f); ray_hnsw_free(idx); return NULL; }

        /* Validate layer metadata against header */
        if (layer->n_nodes <= 0 || layer->n_nodes > hdr.n_nodes) { fclose(f); ray_hnsw_free(idx); return NULL; }
        if (layer->M_max <= 0 || layer->M_max > 4096) { fclose(f); ray_hnsw_free(idx); return NULL; }
        if ((uint64_t)layer->n_nodes > SIZE_MAX / sizeof(int64_t) / (uint64_t)layer->M_max) {
            fclose(f); ray_hnsw_free(idx); return NULL;
        }

        /* Allocate and read neighbors */
        size_t nb_count = (size_t)layer->n_nodes * (size_t)layer->M_max;
        if (nb_count > 0) {
            layer->neighbors = (int64_t*)ray_sys_alloc(nb_count * sizeof(int64_t));
            if (!layer->neighbors) { fclose(f); ray_hnsw_free(idx); return NULL; }
            if (fread(layer->neighbors, sizeof(int64_t), nb_count, f) != nb_count) {
                fclose(f); ray_hnsw_free(idx); return NULL;
            }
        }

        /* Allocate and read node_ids */
        if (layer->n_nodes > 0) {
            layer->node_ids = (int64_t*)ray_sys_alloc((size_t)layer->n_nodes * sizeof(int64_t));
            if (!layer->node_ids) { fclose(f); ray_hnsw_free(idx); return NULL; }
            if (fread(layer->node_ids, sizeof(int64_t), (size_t)layer->n_nodes, f) !=
                (size_t)layer->n_nodes) {
                fclose(f); ray_hnsw_free(idx); return NULL;
            }
        }

        fclose(f);
    }

    int64_t repaired_links = 0;
    if (!hnsw_validate_and_repair_persisted_layers(idx, &repaired_links)) {
        ray_hnsw_free(idx);
        return NULL;
    }
    /* Read vectors */
    if (!hnsw_file_path(path, dir, "hnsw_vectors.bin", 0)) { ray_hnsw_free(idx); return NULL; }
    f = fopen(path, "rb");
    if (!f) { ray_hnsw_free(idx); return NULL; }
    size_t vec_count = (size_t)hdr.n_nodes * (size_t)hdr.dim;
    if (vec_count > 0) {
        float* vecs = (float*)ray_sys_alloc(vec_count * sizeof(float));
        if (!vecs) { fclose(f); ray_hnsw_free(idx); return NULL; }
        if (fread(vecs, sizeof(float), vec_count, f) != vec_count) {
            fclose(f); ray_sys_free(vecs); ray_hnsw_free(idx); return NULL;
        }
        idx->vectors = vecs;
    }
    fclose(f);

    if (repaired_links > 0) {
        fprintf(stderr,
                "hnsw: WARN  repaired %lld legacy cross-layer neighbor link%s "
                "while loading %s; rebuild the index to restore search recall\n",
                (long long)repaired_links, repaired_links == 1 ? "" : "s", dir);
    }

    return idx;
}

ray_hnsw_t* ray_hnsw_load(const char* dir) {
    return hnsw_load_impl(dir, false);
}

ray_hnsw_t* ray_hnsw_mmap(const char* dir) {
    return hnsw_load_impl(dir, true);
}
