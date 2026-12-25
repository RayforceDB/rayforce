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

#ifndef RAY_CSR_H
#define RAY_CSR_H

#include <rayforce.h>

/* Compressed Sparse Row edge index.
 *
 * offsets[i]..offsets[i+1] gives the range in targets[] for node i's neighbors.
 * Stored as ray_t I64 vectors — same allocator, mmap, COW as everything else.
 *
 * If sorted == true, targets within each adjacency list are sorted ascending.
 * Required for OP_WCO_JOIN (Leapfrog Triejoin).
 */
typedef struct ray_csr {
    ray_t*    offsets;      /* I64 vec, length = n_nodes + 1                 */
    ray_t*    targets;      /* I64 vec, length = n_edges                     */
    ray_t*    rowmap;       /* I64 vec, length = n_edges (CSR pos -> prop row)*/
    ray_t*    props;        /* optional edge property table (ray_t RAY_TABLE)  */
    int64_t  n_nodes;
    int64_t  n_edges;
    bool     sorted;       /* targets sorted per adjacency list             */
    int64_t  row_end;      /* the entries of rows_ok lie in [0, row_end), as
                            * the build wrote them; 0: not known (loaded)    */
    ray_t*   rows_ok;      /* see ray_csr_weights_ok; NULL: none             */
    ray_t*   weights_ok;
} ray_csr_t;

/* Relationship: double-indexed CSR (forward + reverse).
 *
 * from_table/to_table are opaque IDs assigned by the caller (planner).
 * librayforce does not manage a table registry -- it just stores the IDs
 * so the caller can identify which tables this rel connects.
 */
typedef struct ray_rel {
    uint16_t    from_table;
    uint16_t    to_table;
    int64_t     name_sym;     /* relationship name as symbol ID */
    ray_csr_t    fwd;          /* src -> dst */
    ray_csr_t    rev;          /* dst -> src */
} ray_rel_t;

/* O(1) neighbor range lookup — caller must ensure node is in [0, n_nodes). */
static inline int64_t ray_csr_degree(ray_csr_t* csr, int64_t node) {
    if (!csr || !csr->offsets || node < 0 || node >= csr->n_nodes) return 0;
    int64_t* o = (int64_t*)ray_data(csr->offsets);
    return o[node + 1] - o[node];
}

static inline int64_t* ray_csr_neighbors(ray_csr_t* csr, int64_t node, int64_t* out_count) {
    if (!csr || !csr->offsets || !csr->targets || node < 0 || node >= csr->n_nodes) {
        if (out_count) *out_count = 0;
        return NULL;
    }
    int64_t* o = (int64_t*)ray_data(csr->offsets);
    int64_t* t = (int64_t*)ray_data(csr->targets);
    *out_count = o[node + 1] - o[node];
    return &t[o[node]];
}

/* What Dijkstra and k-shortest need not check again.  Their check, a pass
 * over every edge, is that the edges kept read rows inside the weight column
 * and no negative weight; weights_ok is the column and rows_ok the rowmap
 * that passed it.
 *
 * The CSR holds a reference of its own to both, so while they are named here
 * neither address can come to be another vector, and a write through the
 * vector API copies the shared block: the copy is another vector, checked
 * when it is attached.  Other writes break rules that hold without this:
 * through ray_data() to a block others hold, or to a mapped file from
 * outside the engine, which itself never writes a published one again.  Whoever
 * does either attaches the props again.  A vector over memory the engine
 * does not own (mmod 2, arena) proves nothing and is not remembered.
 *
 * Plain fields: one thread evaluates at a time (ray_runtime_create) and
 * pmap runs no graph query on a worker.  Under shared counts nothing is
 * remembered.  ray_rel_set_props and ray_rel_free drop weights_ok. */
static inline bool ray_csr_weights_ok(const ray_csr_t* csr, const ray_t* col) {
    return csr->weights_ok == col && csr->rows_ok == csr->rowmap;
}
/* The rows of the rowmap lie in [0, answer); 0: not known. */
static inline int64_t ray_csr_row_end(const ray_csr_t* csr) {
    return csr->rows_ok == csr->rowmap ? csr->row_end : 0;
}
void ray_csr_set_weights_ok(ray_csr_t* csr, ray_t* col);   /* col passed, with the rowmap */

/* Edge count from which ray_rel_from_edges / ray_rel_build count and
 * scatter on the pool (csr.c); below it the build is serial.  Tests move
 * it to force one path or the other. */
extern int64_t ray_csr_par_min_edges;

#endif /* RAY_CSR_H */
