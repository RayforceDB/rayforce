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

#include <sched.h>        /* sched_yield: a settling lazy handle */
#include "core/platform.h"   /* RAY_CPU_RELAX */
#include "ops/colbind.h"
#include "ops/temporal.h"   /* ray_temporal_trunc_type */
#include "graph.h"
#include "internal.h"   /* EXT_TRAIL, graph_alloc_ext_node_ex */
#include "store/csr.h"
#include "table/table.h"   /* ray_table_col_meta */
#include "store/hnsw.h"
#include "lang/format.h"     /* ray_type_name */
#include <string.h>

/* --------------------------------------------------------------------------
 * Graph allocation helpers
 * -------------------------------------------------------------------------- */

/* The nodes a graph holds.  A builder's caller keeps the node it was given
 * (ray_select_op(g, root, ...) after the outputs are built), so the array
 * never moves: it has address space for GRAPH_MAX_CAP nodes, memory for
 * GRAPH_INIT_CAP, and grows in place.  A plan that needs more than it can
 * hold raises limit (#2269). */
#define GRAPH_INIT_CAP 4096
#if defined(RAY_OS_WASM)
#define GRAPH_MAX_CAP   (1u << 17)  /* reserving takes the memory here */
#define GRAPH_AS_SHARE  1
#else
#define GRAPH_MAX_CAP   (1u << 22)
#define GRAPH_AS_SHARE  16
#endif

/* Arrays of graphs that were freed, kept for the next ones: a query makes no
 * system call for its nodes.  Each has GRAPH_MAX_CAP nodes of address space
 * and GRAPH_INIT_CAP of memory; a graph that grew gives its array back. */
#define GRAPH_KEEP 8
static RAY_TLS ray_op_t* t_nodes[GRAPH_KEEP];
static RAY_TLS uint32_t  t_nodes_n;

static bool graph_nodes_heap(ray_graph_t* g) {
    g->nodes = (ray_op_t*)ray_alloc_raw(GRAPH_INIT_CAP * sizeof(ray_op_t));
    g->node_max = GRAPH_INIT_CAP;
    return g->nodes != NULL;
}

/* A process may have little address space (ulimit -v), and queries nest: an
 * array takes at most 1/GRAPH_AS_SHARE of what is left, so the stack and the
 * heap have room to grow.  With less than that for any, or no memory for it,
 * the array is a block of the heap, as a small graph's is: node_max is
 * GRAPH_INIT_CAP and it does not grow. */
__attribute__((noinline, cold))
static bool graph_nodes_reserve(ray_graph_t* g) {
    for (uint32_t max = GRAPH_MAX_CAP; max > GRAPH_INIT_CAP; max /= 4) {
        size_t size = (size_t)max * sizeof(ray_op_t);
        if (GRAPH_AS_SHARE > 1) {
            void* room = ray_vm_reserve(size * GRAPH_AS_SHARE);
            if (!room) continue;
            ray_vm_unreserve(room, size * GRAPH_AS_SHARE, 0);
        }
        ray_op_t* nodes = (ray_op_t*)ray_vm_reserve(size);
        if (!nodes) continue;
        if (!ray_vm_commit(nodes, 0, GRAPH_INIT_CAP * sizeof(ray_op_t))) {
            ray_vm_unreserve(nodes, size, 0);
            break;
        }
        g->nodes = nodes;
        g->node_max = max;
        return true;
    }
    return graph_nodes_heap(g);
}

static void graph_nodes_free(ray_graph_t* g) {
    if (RAY_LIKELY(g->node_cap == GRAPH_INIT_CAP && g->node_max == GRAPH_MAX_CAP && t_nodes_n < GRAPH_KEEP)) {
        t_nodes[t_nodes_n++] = g->nodes;
        return;
    }
    if (g->node_max == GRAPH_INIT_CAP) { ray_free_raw(g->nodes); return; }
    ray_vm_unreserve(g->nodes, (size_t)g->node_max * sizeof(ray_op_t), (size_t)g->node_cap * sizeof(ray_op_t));
}

/* This thread's kept arrays go with its heap (src/mem/heap.c). */
void ray_graph_nodes_clear(void) {
    while (t_nodes_n)
        ray_vm_unreserve(t_nodes[--t_nodes_n], (size_t)GRAPH_MAX_CAP * sizeof(ray_op_t), GRAPH_INIT_CAP * sizeof(ray_op_t));
}

/* Keep the first owned failure. NULL here means a known allocation failed,
 * not an unsupported lowering. Errors are not refcounted literals. */
static void graph_compile_failure(ray_graph_t* g, ray_t* err) {
    if (!g->compile_err)
        g->compile_err = err ? err : ray_error("oom", NULL);
    else if (err && err != g->compile_err)
        ray_error_free(err);
}

/* Every builder refuses an input node it was handed NULL: a node that
 * failed to build (its allocation failure recorded in g->compile_err, or a
 * shape its builder declines) has no id to read.  The builder answers NULL
 * in turn, so a plan built under a failure ends in a NULL root, which
 * ray_execute answers with the recorded error (#1817).  An array of n
 * inputs is checked element by element; a NULL array holds none. */
static inline bool graph_ins_ok(ray_op_t* const* ins, uint32_t n) {
    if (!ins) return n == 0;
    for (uint32_t i = 0; i < n; i++) if (!ins[i]) return false;
    return true;
}

/* Twice the nodes, in place; a full graph is the limit error, recorded as a
 * failed allocation is. */
__attribute__((noinline, cold))
static bool graph_grow(ray_graph_t* g) {
    if (g->node_cap >= g->node_max) {
        graph_compile_failure(g, ray_error("limit", "query plan holds more than %u nodes", (unsigned)g->node_max));
        return false;
    }
    size_t was = (size_t)g->node_cap * sizeof(ray_op_t);
    if (!ray_vm_commit(g->nodes, was, was * 2)) { graph_compile_failure(g, NULL); return false; }
    g->node_cap *= 2;
    return true;
}
static inline bool graph_has_room(ray_graph_t* g) {
    return RAY_LIKELY(g->node_count < g->node_cap) || graph_grow(g);
}

ray_op_t* graph_alloc_node(ray_graph_t* g) {
    if (!graph_has_room(g)) return NULL;
    ray_op_t* n = &g->nodes[g->node_count];
    memset(n, 0, sizeof(ray_op_t));
    n->id = g->node_count;
    n->in_id[0] = n->in_id[1] = RAY_OP_NONE;
    g->node_count++;
    return n;
}

ray_op_ext_t* graph_alloc_ext_node_ex(ray_graph_t* g, size_t extra) {
    /* Extended nodes are 64 bytes; extra bytes appended for inline arrays */
    ray_op_ext_t* ext = (ray_op_ext_t*)ray_calloc_raw(sizeof(ray_op_ext_t) + extra);
    if (!ext) { graph_compile_failure(g, NULL); return NULL; }
    ext->base.in_id[0] = ext->base.in_id[1] = RAY_OP_NONE;
    ext->third_in = RAY_OP_NONE;

    /* Also add a placeholder in the nodes array for ID tracking */
    if (!graph_has_room(g)) { ray_free_raw(ext); return NULL; }
    ext->base.id = g->node_count;
    /* H4: Do NOT copy ext->base to nodes[] here — the caller fills in
       fields first and then syncs via g->nodes[ext->base.id] = ext->base. */
    memset(&g->nodes[g->node_count], 0, sizeof(ray_op_t));
    g->nodes[g->node_count].id = g->node_count;
    g->nodes[g->node_count].in_id[0] = g->nodes[g->node_count].in_id[1] = RAY_OP_NONE;
    g->node_count++;

    /* Track ext node for cleanup */
    if (g->ext_count >= g->ext_cap) {
        if (g->ext_cap > UINT32_MAX / 2) {
            g->node_count--;
            ray_free_raw(ext);
            graph_compile_failure(g, ray_error("limit", "graph extended-node capacity exhausted"));
            return NULL;
        }
        uint32_t new_cap = g->ext_cap == 0 ? 16 : g->ext_cap * 2;
        ray_op_ext_t** new_exts = (ray_op_ext_t**)ray_realloc_raw(g->ext_nodes,
                                                               new_cap * sizeof(ray_op_ext_t*));
        if (!new_exts) {
            g->node_count--;
            ray_free_raw(ext);
            graph_compile_failure(g, NULL);
            return NULL;
        }
        g->ext_nodes = new_exts;
        g->ext_cap = new_cap;
    }
    g->ext_nodes[g->ext_count++] = ext;

    return ext;
}

static ray_op_ext_t* graph_alloc_ext_node(ray_graph_t* g) {
    return graph_alloc_ext_node_ex(g, 0);
}

/* EXT_TRAIL is now declared in ops/internal.h so other op modules can
 * embed inline arrays the same way. */

/* --------------------------------------------------------------------------
 * ray_graph_new / ray_graph_free
 * -------------------------------------------------------------------------- */

static ray_graph_t* graph_new(ray_t* tbl, bool small) {
    ray_graph_t* g = (ray_graph_t*)ray_calloc_raw(sizeof(ray_graph_t));
    if (!g) return NULL;

    if (small) {
        if (!graph_nodes_heap(g)) { ray_free_raw(g); return NULL; }
    } else if (RAY_LIKELY(t_nodes_n)) {
        g->nodes = t_nodes[--t_nodes_n];
        g->node_max = GRAPH_MAX_CAP;
    } else if (!graph_nodes_reserve(g)) { ray_free_raw(g); return NULL; }
    g->node_cap = GRAPH_INIT_CAP;
    g->node_count = 0;
    g->table = tbl;
    if (tbl) ray_retain(tbl);

    g->tables = NULL;
    g->n_tables = 0;

    g->ext_nodes = NULL;
    g->ext_count = 0;
    g->ext_cap = 0;
    g->selection = NULL;
    g->sg_col = NULL;
    g->sg_slices_hdr = NULL;
    g->sg_nslices = 0;

    g->cexpr_env_top = 0;  /* compile-time lambda/let env, initially empty */

    return g;
}

#ifdef DEBUG
_Thread_local uint32_t ray_graph_new_calls_for_test;
#endif
ray_graph_t* ray_graph_new(ray_t* tbl) {
#ifdef DEBUG
    ray_graph_new_calls_for_test++;
#endif
    return graph_new(tbl, false);
}
ray_graph_t* ray_graph_new_small(ray_t* tbl) { return graph_new(tbl, true); }

ray_t* ray_graph_take_err(ray_graph_t* g) {
    ray_t* err = g->compile_err;
    g->compile_err = NULL;
    return err ? err : ray_error("oom", NULL);
}

ray_t* ray_graph_free_err(ray_graph_t* g, const char* code, const char* msg) {
    ray_t* err = g->compile_err;
    g->compile_err = NULL;
    ray_graph_free(g);
    return err ? err : msg ? ray_error(code, "%s", msg) : ray_error(code, NULL);
}

void ray_graph_free(ray_graph_t* g) {
    if (!g) return;

    ray_graph_binds_free(g);
    if (g->if_arm_hdr) { ray_free(g->if_arm_hdr); g->if_arm_hdr = NULL; }
    if (g->cexpr_notes) ray_graph_notes_free(g);
    if (g->compile_err) { ray_error_free(g->compile_err); g->compile_err = NULL; }   /* errors are not refcounted */

    /* Unconsumed slice-group hint (error paths / shapes that never
     * reached exec_group). */
    if (g->sg_col)        { ray_release(g->sg_col); g->sg_col = NULL; }
    if (g->sg_slices_hdr) { ray_free(g->sg_slices_hdr); g->sg_slices_hdr = NULL; }

    /* M6: Release OP_CONST literal values before freeing ext nodes */
    for (uint32_t i = 0; i < g->ext_count; i++) {
        ray_op_ext_t* ext = g->ext_nodes[i];
        if (ext && g->nodes[ext->base.id].opcode == OP_CONST && ext->literal) {
            ray_release(ext->literal);
        }
        /* Release runtime-built SIP bitmaps on graph traversal nodes */
        if (ext) {
            uint16_t oc = g->nodes[ext->base.id].opcode;
            if ((oc == OP_EXPAND || oc == OP_VAR_EXPAND || oc == OP_SHORTEST_PATH)
                && ext->graph.sip_sel) {
                ray_release((ray_t*)ext->graph.sip_sel);
            }
            if (oc == OP_ASTAR && ext->graph.node_props) {
                ray_release((ray_t*)ext->graph.node_props);
            }
        }
    }
    /* Free seg_mask bitmaps (shared across ext nodes — deduplicate) */
    for (uint32_t i = 0; i < g->ext_count; i++) {
        ray_op_ext_t* ext = g->ext_nodes[i];
        if (ext && ext->seg_mask) {
            uint64_t* mask = ext->seg_mask;
            ext->seg_mask = NULL;
            /* Clear same pointer from other ext nodes */
            for (uint32_t j = i + 1; j < g->ext_count; j++) {
                if (g->ext_nodes[j] && g->ext_nodes[j]->seg_mask == mask)
                    g->ext_nodes[j]->seg_mask = NULL;
            }
            ray_free_raw(mask);
        }
    }
    /* Free extended nodes */
    for (uint32_t i = 0; i < g->ext_count; i++) {
        ray_free_raw(g->ext_nodes[i]);
    }
    ray_free_raw(g->ext_nodes);

    graph_nodes_free(g);
    if (g->table) ray_release(g->table);

    /* Release table registry */
    if (g->tables) {
        for (uint16_t i = 0; i < g->n_tables; i++) {
            if (g->tables[i]) ray_release(g->tables[i]);
        }
        ray_free_raw(g->tables);
    }

    if (g->selection) ray_release(g->selection);
    ray_free_raw(g);
}

/* --------------------------------------------------------------------------
 * Source ops
 * -------------------------------------------------------------------------- */

/* A column of a parted table carries its type in a wrapper.  Nothing that
 * reads a node's out_type knows about wrappers — the promotion ladders match
 * none of their cases and fall out the bottom as RAY_BOOL, and the SYM
 * override in ray_if compares against a bare RAY_SYM — so the node reports
 * the base type and the wrapper stays where it belongs, on the column.  The
 * executor decides how to read a parted column from the column itself, never
 * from the node. */
/* Estimated rows as the graph has always recorded them: a parted wrapper's
 * len (its segment count), MAPCOMMON's len (2), else the row count. */
static uint32_t scan_est_rows(const ray_col_meta_t* m) {
    if (RAY_IS_PARTED(m->type)) return (uint32_t)m->n_segs;
    if (m->type == RAY_MAPCOMMON) return 2;
    return (uint32_t)m->len;
}

static int8_t scan_out_type(int8_t col_type) {
    return RAY_IS_PARTED(col_type) ? (int8_t)RAY_PARTED_BASETYPE(col_type)
                                   : col_type;
}

ray_op_t* ray_scan(ray_graph_t* g, const char* col_name) {
    /* Intern the column name to get symbol ID */
    return ray_scan_sym(g, ray_sym_intern(col_name, strlen(col_name)));
}

ray_op_t* ray_scan_sym(ray_graph_t* g, int64_t sym_id) {
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    ext->base.opcode = OP_SCAN;
    ext->base.arity = 0;
    ext->sym = sym_id;

    /* Infer output type from the bound table */
    if (g->table) {
        ray_col_meta_t m;
        if (ray_table_col_meta(g->table, sym_id, &m)) {
            ext->base.out_type = scan_out_type(m.type);
            ext->base.est_rows = scan_est_rows(&m);
        }
    }

    /* Update the nodes array with the filled base */
    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

#ifdef DEBUG
_Thread_local const ray_graph_t* g_zero_lit_fail_graph;
_Thread_local bool g_zero_lit_fail_fired;
#endif

/* The ext stays tracked for graph_free, but must never own an error as
 * a literal or publish a successful OP_CONST with a missing value. */
static bool graph_literal_ok(ray_graph_t* g, ray_op_ext_t* ext) {
    if (ext->literal && !RAY_IS_ERR(ext->literal)) return true;
    ray_t* err = ext->literal;
    ext->literal = NULL;
    graph_compile_failure(g, err);
    return false;
}

ray_op_t* ray_const_f64(ray_graph_t* g, double val) {
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    ext->base.opcode = OP_CONST;
    ext->base.arity = 0;
    ext->base.out_type = RAY_F64;
    ext->literal = ray_f64(val);
    if (!graph_literal_ok(g, ext)) return NULL;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_const_i64(ray_graph_t* g, int64_t val) {
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    ext->base.opcode = OP_CONST;
    ext->base.arity = 0;
    ext->base.out_type = RAY_I64;
#ifdef DEBUG
    /* the seam of internal.h: this graph's next zero literal fails */
    bool inject = val == 0 && g_zero_lit_fail_graph == g;
    if (inject) {
        g_zero_lit_fail_graph = NULL;
        ray_alloc_fail_set_for_test(1, 1);
    }
#endif
    ext->literal = ray_i64(val);
#ifdef DEBUG
    if (inject) {
        g_zero_lit_fail_fired = ray_alloc_fail_armed_for_test() == 0;
        ray_alloc_fail_set_for_test(0, 0);
    }
#endif
    if (!graph_literal_ok(g, ext)) return NULL;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_const_bool(ray_graph_t* g, bool val) {
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    ext->base.opcode = OP_CONST;
    ext->base.arity = 0;
    ext->base.out_type = RAY_BOOL;
    ext->literal = ray_bool(val);
    if (!graph_literal_ok(g, ext)) return NULL;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_const_str(ray_graph_t* g, const char* s, size_t len) {
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    ext->base.opcode = OP_CONST;
    ext->base.arity = 0;
    ext->base.out_type = RAY_SYM;   /* string constants resolve to SYM at exec time */
    ext->literal = ray_str(s, len);
    if (!graph_literal_ok(g, ext)) return NULL;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_const_vec(ray_graph_t* g, ray_t* vec) {
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    ext->base.opcode = OP_CONST;
    ext->base.arity = 0;
    ext->base.out_type = vec->type;
    ext->base.est_rows = (uint32_t)vec->len;
    ext->literal = vec;
    ray_retain(vec);

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

/* Generic const-atom constructor.  Handles any scalar atom type
 * (RAY_SYM, RAY_DATE, RAY_TIME, RAY_TIMESTAMP, RAY_GUID, RAY_NULL,
 * and any other ray_t* used as an immediate literal).  The executor
 * OP_CONST handler just returns ext->literal, so the same retain/
 * store mechanism as ray_const_vec works for atoms too. */
ray_op_t* ray_const_atom(ray_graph_t* g, ray_t* atom) {
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    ext->base.opcode = OP_CONST;
    ext->base.arity = 0;
    /* Atom types are stored negated (-RAY_I64 etc); normalise to the
     * positive type tag so downstream passes (promote(), fold_binary_const's
     * out_type switch) see the same values used by ray_const_i64 /
     * ray_const_f64 / ray_const_bool / ray_const_vec.  Without this, the
     * I32/DATE/TIME arm of fold_binary_const (opt.c:454) is dead for any
     * atom-typed const built via this constructor (e.g. DATE/TIME literals
     * from rfl). */
    ext->base.out_type = atom->type < 0 ? (int8_t)(-(int)atom->type) : atom->type;
    ext->base.est_rows = 1;
    ext->literal = atom;
    ray_retain(atom);

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_const_table(ray_graph_t* g, ray_t* tbl) {
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    ext->base.opcode = OP_CONST;
    ext->base.arity = 0;
    ext->base.out_type = RAY_TABLE;
    ext->literal = tbl;
    ray_retain(tbl);

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

/* --------------------------------------------------------------------------
 * Helper: create unary/binary node
 * -------------------------------------------------------------------------- */

static ray_op_t* make_unary(ray_graph_t* g, uint16_t opcode, ray_op_t* a, int8_t out_type) {
    if (!a) return NULL;   /* an input that failed to build */
    uint32_t a_id = a->id;
    uint32_t est = a->est_rows;
    ray_op_t* n = graph_alloc_node(g);
    if (!n) return NULL;
    a = &g->nodes[a_id];

    n->opcode = opcode;
    n->arity = 1;
    n->in_id[0] = a->id;
    n->out_type = out_type;
    n->est_rows = est;
    return n;
}

static ray_op_t* make_unary_param(ray_graph_t* g, uint16_t opcode, ray_op_t* a,
                                  int8_t out_type, int64_t param) {
    if (!a) return NULL;   /* an input that failed to build */
    uint32_t a_id = a->id;
    uint32_t est = a->est_rows;
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    a = &g->nodes[a_id];

    ext->base.opcode = opcode;
    ext->base.arity = 1;
    ext->base.in_id[0] = a->id;
    ext->base.out_type = out_type;
    ext->base.est_rows = est;
    ext->param = param;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

static ray_op_t* make_binary(ray_graph_t* g, uint16_t opcode, ray_op_t* a, ray_op_t* b, int8_t out_type) {
    if (!a || !b) return NULL;   /* an input that failed to build */
    uint32_t a_id = a->id;
    uint32_t b_id = b->id;
    uint32_t est = a->est_rows > b->est_rows ? a->est_rows : b->est_rows;
    ray_op_t* n = graph_alloc_node(g);
    if (!n) return NULL;
    a = &g->nodes[a_id];
    b = &g->nodes[b_id];

    n->opcode = opcode;
    n->arity = 2;
    n->in_id[0] = a->id;
    n->in_id[1] = b->id;
    int8_t span_out = ray_timespan_binary_type(opcode, a->out_type, b->out_type);
    n->out_type = span_out > 0 ? span_out : out_type;
    n->est_rows = est;
    return n;
}

/* Type promotion.  Two numeric types take the promotion table
 * (ray_num_type, core/types.h: BOOL < U8 < I16 < I32 < I64 < F32 < F64,
 * F32 beside another width is F64), the one the builtins use.  The rest
 * folds SYM and the temporal types into their integer lanes.
 * RAY_STR is its own type class — not promotable to numeric types. */
static int8_t promote(int8_t a, int8_t b) {
    int8_t nt = ray_num_type(a, b);
    if (nt) return nt;
    if (a == RAY_STR || b == RAY_STR) return RAY_STR;
    if (a == RAY_F64 || b == RAY_F64) return RAY_F64;
    if (a == RAY_F32 || b == RAY_F32)
        return (a == RAY_F32 && b == RAY_F32) ? RAY_F32 : RAY_F64;
    if (a == RAY_I64 || b == RAY_I64 || a == RAY_SYM || b == RAY_SYM ||
        a == RAY_TIMESTAMP || b == RAY_TIMESTAMP) return RAY_I64;
    if (a == RAY_I32 || b == RAY_I32 ||
        a == RAY_DATE || b == RAY_DATE || a == RAY_TIME || b == RAY_TIME) return RAY_I32;
    if (a == RAY_I16 || b == RAY_I16) return RAY_I16;
    if (a == RAY_U8 || b == RAY_U8) return RAY_U8;
    return RAY_BOOL;
}

/* + - * div %: the promotion table with B8 beside B8 as I64, as the
 * builtins answer (`(+ true true)` is 2).  min / max keep B8 (promote). */
static int8_t arith_promote(int8_t a, int8_t b) {
    return (a == RAY_BOOL && b == RAY_BOOL) ? RAY_I64 : promote(a, b);
}

static bool type_is_temporal(int8_t t) {
    return t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP || t == RAY_TIMESPAN;
}

/* No common type for an `if`'s two arms: ray_if raises `type`. */
#define IF_TYPE_MIX (-2)

/* GUID has no numeric promotion: two GUID branches keep the type, and a
 * GUID beside anything else has no column type.  promote() used to fall
 * through to BOOL for it, and the fill then read the 16-byte cells as
 * bytes (#691).  -1 for the mixed case so ray_if declines the node and
 * the projection falls back to the interpreter.  Two temporal arms keep
 * their type; two different ones have none (#1337): promote() folded
 * them into one integer lane and the fill blended days, ms and ns as
 * raw counts.  Nor does a temporal arm beside a numeric one (#1485). */
static bool type_is_if_numeric(int8_t t) {
    return t == RAY_BOOL || t == RAY_U8 || t == RAY_I16 || t == RAY_I32 ||
           t == RAY_I64 || t == RAY_F32 || t == RAY_F64;
}

static int8_t promote_if_type(int8_t a, int8_t b) {
    if (a == RAY_GUID || b == RAY_GUID) return a == b ? RAY_GUID : -1;
    if (type_is_temporal(a) && type_is_temporal(b)) return a == b ? a : IF_TYPE_MIX;
    /* a temporal arm beside a numeric one has no common type either (#1485):
     * the fill wrote the temporal arm's raw count (days, ms, ns) beside the
     * numbers.  A null literal arm is excepted by ray_if before this. */
    if ((type_is_temporal(a) && type_is_if_numeric(b)) ||
        (type_is_temporal(b) && type_is_if_numeric(a))) return IF_TYPE_MIX;
    return promote(a, b);
}

/* The column type ray_if gives two arms of types a and b, or -2 when they
 * have none and it raises `type` (the per-row pass asks, #1991). */
int8_t ray_if_arm_promote(int8_t a, int8_t b) { return promote_if_type(a, b); }

/* --------------------------------------------------------------------------
 * Unary element-wise ops
 * -------------------------------------------------------------------------- */

ray_op_t* ray_neg(ray_graph_t* g, ray_op_t* a)     { return a ? make_unary(g, OP_NEG, a, a->out_type) : NULL; }
ray_op_t* ray_abs(ray_graph_t* g, ray_op_t* a)     { return a ? make_unary(g, OP_ABS, a, a->out_type) : NULL; }
ray_op_t* ray_not(ray_graph_t* g, ray_op_t* a)     { return make_unary(g, OP_NOT, a, RAY_BOOL); }
ray_op_t* ray_sqrt_op(ray_graph_t* g, ray_op_t* a) { return make_unary(g, OP_SQRT, a, RAY_F64); }
ray_op_t* ray_log_op(ray_graph_t* g, ray_op_t* a)  { return make_unary(g, OP_LOG, a, RAY_F64); }
ray_op_t* ray_exp_op(ray_graph_t* g, ray_op_t* a)  { return make_unary(g, OP_EXP, a, RAY_F64); }
ray_op_t* ray_sin_op(ray_graph_t* g, ray_op_t* a)  { return make_unary(g, OP_SIN, a, RAY_F64); }
ray_op_t* ray_asin_op(ray_graph_t* g, ray_op_t* a) { return make_unary(g, OP_ASIN, a, RAY_F64); }
ray_op_t* ray_cos_op(ray_graph_t* g, ray_op_t* a)  { return make_unary(g, OP_COS, a, RAY_F64); }
ray_op_t* ray_acos_op(ray_graph_t* g, ray_op_t* a) { return make_unary(g, OP_ACOS, a, RAY_F64); }
ray_op_t* ray_tan_op(ray_graph_t* g, ray_op_t* a)  { return make_unary(g, OP_TAN, a, RAY_F64); }
ray_op_t* ray_atan_op(ray_graph_t* g, ray_op_t* a) { return make_unary(g, OP_ATAN, a, RAY_F64); }
ray_op_t* ray_reciprocal_op(ray_graph_t* g, ray_op_t* a) { return make_unary(g, OP_RECIPROCAL, a, RAY_F64); }
ray_op_t* ray_signum_op(ray_graph_t* g, ray_op_t* a) { return make_unary(g, OP_SIGNUM, a, RAY_I64); }
ray_op_t* ray_ceil_op(ray_graph_t* g, ray_op_t* a) { return a ? make_unary(g, OP_CEIL, a, a->out_type) : NULL; }
ray_op_t* ray_floor_op(ray_graph_t* g, ray_op_t* a){ return a ? make_unary(g, OP_FLOOR, a, a->out_type) : NULL; }
ray_op_t* ray_round_op(ray_graph_t* g, ray_op_t* a){ return a ? make_unary(g, OP_ROUND, a, a->out_type) : NULL; }
ray_op_t* ray_isnull(ray_graph_t* g, ray_op_t* a)  { return make_unary(g, OP_ISNULL, a, RAY_BOOL); }

ray_op_t* ray_cast(ray_graph_t* g, ray_op_t* a, int8_t target_type) {
    return make_unary(g, OP_CAST, a, target_type);
}

/* --------------------------------------------------------------------------
 * Binary element-wise ops
 * -------------------------------------------------------------------------- */

/* DATE, TIME and TIMESTAMP compare as the instants they hold, exactly, as
 * the eval path does (temporal_cmp, cmp.c): a DATE lane holds days, a TIME
 * milliseconds, a TIMESTAMP nanoseconds, and the comparison kernels compare
 * raw lane values.  When the two sides are different temporal types and one
 * is a literal, the literal is rewritten in the other side's units: exactly
 * for a TIMESTAMP side, rounded as the operator needs for a DATE or TIME side
 * (x*u > L <=> x > floor(L/u), x*u >= L <=> x >= ceil(L/u), ...).  The
 * column keeps its own units, so its fast paths, index routing and partition
 * pruning still apply, and no cell is scaled (a DATE far from 2000 overflows
 * nanoseconds).  A literal past every value of the lane (a date beyond the
 * TIMESTAMP range against a TIMESTAMP column) holds or fails for every row,
 * and so does an equality the column's units cannot express (false for `==`,
 * true for `!=`): each is written as a comparison with an end of the lane
 * that has that answer, nulls included.  Two non-literal sides are
 * declined, and the caller falls back to the eval path. */
static int8_t cmp_temporal_type(ray_graph_t* g, ray_op_t* x) {
    int8_t t = x->out_type;
    if (RAY_IS_PARTED(t)) t = (int8_t)RAY_PARTED_BASETYPE(t);
    if (t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP) return t;
    /* A date- or timestamp-partitioned table's key scans as MAPCOMMON over
     * DATE or TIMESTAMP values. */
    if (t == RAY_MAPCOMMON && x->opcode == OP_SCAN && g->table) {
        ray_op_ext_t* ext = find_ext(g, x->id);
        ray_col_meta_t m;
        if (ext && ray_table_col_meta(g->table, ext->sym, &m) && m.type == RAY_MAPCOMMON) {
            if (m.attrs == RAY_MC_DATE) return RAY_DATE;
            if (m.attrs == RAY_MC_TIMESTAMP) return RAY_TIMESTAMP;
        }
    }
    return 0;
}

static int64_t cmp_temporal_unit(int8_t t) {
    return t == RAY_DATE ? 86400000000000LL : t == RAY_TIME ? 1000000LL : 1;
}

/* The temporal atom of a literal node, or NULL. */
static ray_t* cmp_temporal_literal_of(ray_graph_t* g, ray_op_t* x) {
    if (x->opcode != OP_CONST) return NULL;
    ray_op_ext_t* ext = find_ext(g, x->id);
    ray_t* lit = ext ? ext->literal : NULL;
    if (!lit || !ray_is_atom(lit)) return NULL;
    return (lit->type == -RAY_DATE || lit->type == -RAY_TIME ||
            lit->type == -RAY_TIMESTAMP) ? lit : NULL;
}

/* `lit` as a literal of type `ct` for `col *op lit`.  A null literal becomes
 * ct's null.  A comparison whose answer is the same for every non-null cell
 * (an `==` / `!=` that ct's units cannot express, a literal beyond the lane)
 * turns *op into one against an end of the lane with that answer:
 *   false for every row      `> max`
 *   true for every row       `<= max`
 *   true for every value     `>= min`  (a null fails, as null > x does)
 *   false for every value    `< min`   (a null passes, as null < x does)
 * where min is the lane's lowest value (one above its null). */
static ray_t* cmp_temporal_lane(int8_t ct, int64_t v) {
    return ct == RAY_TIMESTAMP ? ray_timestamp(v) : ct == RAY_DATE ? ray_date((int32_t)v)
                                                                  : ray_time((int32_t)v);
}

static ray_t* cmp_temporal_rewrite(ray_t* lit, int8_t ct, uint16_t* op) {
    uint16_t opcode = *op;
    if (RAY_ATOM_IS_NULL(lit)) return ray_typed_null((int8_t)-ct);
    int8_t lt = (int8_t)-lit->type;
    int64_t hi = ct == RAY_TIMESTAMP ? INT64_MAX : INT32_MAX;
    int64_t lo = ct == RAY_TIMESTAMP ? INT64_MIN + 1 : (int64_t)INT32_MIN + 1;
    int64_t v = lt == RAY_TIMESTAMP ? lit->i64 : (int64_t)lit->i32;
    /* below 2^78 for any of the three types: exact in 128 bits */
    __int128 ns = (__int128)v * cmp_temporal_unit(lt);
    __int128 u = cmp_temporal_unit(ct);
    __int128 q = ns / u, r = ns % u;
    if (r != 0) {
        switch (opcode) {
        case OP_GT: case OP_LE: if (r < 0) q--; break;       /* floor */
        case OP_GE: case OP_LT: if (r > 0) q++; break;       /* ceiling */
        default:                                           /* ==, != between units */
            *op = opcode == OP_EQ ? OP_GT : OP_LE;
            return cmp_temporal_lane(ct, hi);
        }
    }
    if (q > hi) {                       /* past every value: col < lit */
        bool holds = opcode == OP_LT || opcode == OP_LE || opcode == OP_NE;
        *op = holds ? OP_LE : OP_GT;
        return cmp_temporal_lane(ct, hi);
    }
    if (q < lo) {                       /* before every value: col > lit */
        switch (opcode) {
        case OP_GT: case OP_GE: *op = OP_GE; return cmp_temporal_lane(ct, lo);
        case OP_LT: case OP_LE: *op = OP_LT; return cmp_temporal_lane(ct, lo);
        default:
            *op = opcode == OP_EQ ? OP_GT : OP_LE;
            return cmp_temporal_lane(ct, hi);
        }
    }
    return cmp_temporal_lane(ct, (int64_t)q);
}

static uint16_t cmp_flip(uint16_t opcode) {
    switch (opcode) {
    case OP_LT: return OP_GT;
    case OP_LE: return OP_GE;
    case OP_GT: return OP_LT;
    case OP_GE: return OP_LE;
    default:    return opcode;
    }
}

/* Called only for an otherwise mismatched SYM pair. String literals carry
 * SYM execution metadata but must keep their existing text admission path. */
static int cmp_is_symbol_value(ray_graph_t* g, ray_op_t* x) {
    if (x->opcode != OP_CONST) return 1;
    ray_op_ext_t* ext = find_ext(g, x->id);
    return !ext || !ext->literal || ext->literal->type != -RAY_STR;
}

static ray_op_t* make_cmp(ray_graph_t* g, uint16_t opcode, ray_op_t* a, ray_op_t* b) {
    if (!a || !b) return NULL;   /* an input that failed to build */
    int8_t a_type = a->out_type, b_type = b->out_type;
    if (RAY_IS_PARTED(a_type)) a_type = (int8_t)RAY_PARTED_BASETYPE(a_type);
    if (RAY_IS_PARTED(b_type)) b_type = (int8_t)RAY_PARTED_BASETYPE(b_type);
    /* Symbol IDs are not numeric values. Let the evaluator apply its
     * value-sensitive builtin/null rules to unsupported equality pairs. */
    if ((opcode == OP_EQ || opcode == OP_NE) &&
        ((a_type == RAY_SYM && b_type != RAY_SYM && b_type != RAY_STR &&
          cmp_is_symbol_value(g, a)) ||
         (b_type == RAY_SYM && a_type != RAY_SYM && a_type != RAY_STR &&
          cmp_is_symbol_value(g, b))))
        return NULL;
    int8_t ta = cmp_temporal_type(g, a);
    int8_t tb = cmp_temporal_type(g, b);
    if (!ta || !tb || ta == tb) return make_binary(g, opcode, a, b, RAY_BOOL);
    uint32_t a_id = a->id, b_id = b->id;
    ray_t* bl = cmp_temporal_literal_of(g, b);
    ray_t* al = bl ? NULL : cmp_temporal_literal_of(g, a);
    if (!bl && !al) return NULL;
    /* Rewrite in `col OP lit` orientation; a literal on the left flips. */
    uint16_t op = bl ? opcode : cmp_flip(opcode);
    ray_t* nl = cmp_temporal_rewrite(bl ? bl : al, bl ? ta : tb, &op);
    if (!nl || RAY_IS_ERR(nl)) return NULL;
    ray_op_t* c = ray_const_atom(g, nl);
    ray_release(nl);
    if (!c) return NULL;
    return bl ? make_binary(g, op, &g->nodes[a_id], c, RAY_BOOL)
              : make_binary(g, cmp_flip(op), c, &g->nodes[b_id], RAY_BOOL);
}

ray_op_t* ray_binop(ray_graph_t* g, uint16_t opcode, ray_op_t* a, ray_op_t* b) {
    if (!a || !b) return NULL;   /* an input that failed to build */
    int8_t out;
    switch (opcode) {
    case OP_EQ: case OP_NE: case OP_LT: case OP_LE:
    case OP_GT: case OP_GE:
        return make_cmp(g, opcode, a, b);
    case OP_AND: case OP_OR:
        out = RAY_BOOL; break;
    case OP_DIV: case OP_POW:
        out = RAY_F64; break;
    case OP_MIN2: case OP_MAX2:
        out = promote(a->out_type, b->out_type); break;
    case OP_IDIV:
        out = ray_num_type(a->out_type, b->out_type)
            ? arith_promote(a->out_type, b->out_type) : RAY_I64;
        break;
    default:
        out = arith_promote(a->out_type, b->out_type); break;
    }
    return make_binary(g, opcode, a, b, out);
}

ray_op_t* ray_add(ray_graph_t* g, ray_op_t* a, ray_op_t* b) { return a && b ? make_binary(g, OP_ADD, a, b, arith_promote(a->out_type, b->out_type)) : NULL; }
ray_op_t* ray_sub(ray_graph_t* g, ray_op_t* a, ray_op_t* b) { return a && b ? make_binary(g, OP_SUB, a, b, arith_promote(a->out_type, b->out_type)) : NULL; }
ray_op_t* ray_mul(ray_graph_t* g, ray_op_t* a, ray_op_t* b) { return a && b ? make_binary(g, OP_MUL, a, b, arith_promote(a->out_type, b->out_type)) : NULL; }
ray_op_t* ray_div(ray_graph_t* g, ray_op_t* a, ray_op_t* b) { return make_binary(g, OP_DIV, a, b, RAY_F64); }
/* div takes the promotion table's type over numeric operands (#972);
 * anything else (a temporal the projection hands to the builtin) keeps I64. */
ray_op_t* ray_idiv(ray_graph_t* g, ray_op_t* a, ray_op_t* b) {
    if (!a || !b) return NULL;   /* an input that failed to build */
    int8_t out = ray_num_type(a->out_type, b->out_type)
               ? arith_promote(a->out_type, b->out_type) : RAY_I64;
    return make_binary(g, OP_IDIV, a, b, out);
}
ray_op_t* ray_mod(ray_graph_t* g, ray_op_t* a, ray_op_t* b) { return a && b ? make_binary(g, OP_MOD, a, b, arith_promote(a->out_type, b->out_type)) : NULL; }
ray_op_t* ray_pow_op(ray_graph_t* g, ray_op_t* a, ray_op_t* b) { return make_binary(g, OP_POW, a, b, RAY_F64); }

ray_op_t* ray_eq(ray_graph_t* g, ray_op_t* a, ray_op_t* b) { return make_cmp(g, OP_EQ, a, b); }
ray_op_t* ray_ne(ray_graph_t* g, ray_op_t* a, ray_op_t* b) { return make_cmp(g, OP_NE, a, b); }
ray_op_t* ray_lt(ray_graph_t* g, ray_op_t* a, ray_op_t* b) { return make_cmp(g, OP_LT, a, b); }
ray_op_t* ray_le(ray_graph_t* g, ray_op_t* a, ray_op_t* b) { return make_cmp(g, OP_LE, a, b); }
ray_op_t* ray_gt(ray_graph_t* g, ray_op_t* a, ray_op_t* b) { return make_cmp(g, OP_GT, a, b); }
ray_op_t* ray_ge(ray_graph_t* g, ray_op_t* a, ray_op_t* b) { return make_cmp(g, OP_GE, a, b); }
ray_op_t* ray_and(ray_graph_t* g, ray_op_t* a, ray_op_t* b){ return make_binary(g, OP_AND, a, b, RAY_BOOL); }
ray_op_t* ray_or(ray_graph_t* g, ray_op_t* a, ray_op_t* b) { return make_binary(g, OP_OR, a, b, RAY_BOOL); }
ray_op_t* ray_min2(ray_graph_t* g, ray_op_t* a, ray_op_t* b){ return a && b ? make_binary(g, OP_MIN2, a, b, promote(a->out_type, b->out_type)) : NULL; }
ray_op_t* ray_max2(ray_graph_t* g, ray_op_t* a, ray_op_t* b){ return a && b ? make_binary(g, OP_MAX2, a, b, promote(a->out_type, b->out_type)) : NULL; }
ray_op_t* ray_in(ray_graph_t* g, ray_op_t* col, ray_op_t* set){ return make_binary(g, OP_IN, col, set, RAY_BOOL); }
ray_op_t* ray_not_in(ray_graph_t* g, ray_op_t* col, ray_op_t* set){ return make_binary(g, OP_NOT_IN, col, set, RAY_BOOL); }

static bool if_branch_is_list_scan(ray_graph_t* g, ray_op_t* b) {
    if (!b || b->opcode != OP_SCAN || !g->table) return false;
    ray_op_ext_t* ext = find_ext(g, b->id);
    if (!ext) return false;
    ray_col_meta_t m;
    return ray_table_col_meta(g->table, ext->sym, &m) && m.type == RAY_LIST;
}

/* Is `b` a lag or lead of a LIST column (of a chain of them), which carries
 * the column's cells into other rows (#2251)? */
bool if_branch_is_list_shift(ray_graph_t* g, ray_op_t* b) {
    if (!b || (b->opcode != OP_LAG && b->opcode != OP_LEAD)) return false;
    while (b && (b->opcode == OP_LAG || b->opcode == OP_LEAD) && b->arity == 1)
        b = &g->nodes[b->in_id[0]];
    return if_branch_is_list_scan(g, b);
}

/* The value of node `id` if it is a BOOL literal: 1 or 0; else -1. */
static int if_const_bool(ray_graph_t* g, uint32_t id) {
    ray_op_t* b = &g->nodes[id];
    if (b->opcode != OP_CONST) return -1;
    ray_op_ext_t* bx = find_ext(g, id);
    if (!bx || !bx->literal || bx->literal->type != -RAY_BOOL) return -1;
    return bx->literal->b8 ? 1 : 0;
}

/* Is node `id` a bare null atom literal (`0N`, `0Nf`, `0Ni`, ...)? */
static bool if_const_null_atom(ray_graph_t* g, uint32_t id) {
    ray_op_t* b = &g->nodes[id];
    if (b->opcode != OP_CONST) return false;
    ray_op_ext_t* bx = find_ext(g, id);
    return bx && bx->literal && ray_is_atom(bx->literal) &&
           RAY_ATOM_IS_NULL(bx->literal);
}

/* Is node `id` a string literal (`"a"`)?  ray_const_str types it SYM, the
 * type it compares as beside a symbol column; standing as a column alone it
 * is STR. */
static bool if_const_str_atom(ray_graph_t* g, uint32_t id) {
    ray_op_t* b = &g->nodes[id];
    if (b->opcode != OP_CONST) return false;
    ray_op_ext_t* bx = find_ext(g, id);
    return bx && bx->literal && bx->literal->type == -RAY_STR;
}

void ray_if_mix_refuse(ray_graph_t* g, int8_t tt, int8_t et) {
    ray_t* err = ray_error("type", "if: branches mix %s and %s",
                           ray_type_name(tt), ray_type_name(et));
    g->if_mix_err = g->compile_err ? NULL : err;
    graph_compile_failure(g, err);
}

_Thread_local uint32_t ray_if_cell_decline;

ray_op_t* ray_if(ray_graph_t* g, ray_op_t* cond, ray_op_t* then_val, ray_op_t* else_val) {
    if (!cond || !then_val || !else_val) return NULL;   /* an input that failed to build */
    /* 3-input node: cond, then, else — needs ext node */
    uint32_t cond_id = cond->id;
    uint32_t then_id = then_val->id;
    uint32_t else_id = else_val->id;
    int8_t tt = then_val->out_type;
    int8_t et = else_val->out_type;
    int8_t out_type = promote_if_type(tt, et);
    /* A temporal branch beside a null literal keeps the temporal type
     * (#673): `(if c d 0N)` is a DATE column with nulls, not the I64 that
     * promote() makes of DATE + I64, and `(if c ts 0Nd)` a TIMESTAMP one,
     * not the I64 the two widths fold to.  Same rule as the text null
     * below: the literal is then swapped for the typed null.  A non-null
     * number beside a temporal has no common type (promote_if_type) and
     * is refused below. */
    if (type_is_temporal(tt) && et != tt && et != RAY_STR && et != RAY_SYM &&
        et != RAY_GUID && if_const_null_atom(g, else_id))
        out_type = tt;
    else if (type_is_temporal(et) && tt != et && tt != RAY_STR && tt != RAY_SYM &&
             tt != RAY_GUID && if_const_null_atom(g, then_id))
        out_type = et;
    if (out_type == IF_TYPE_MIX) {
        g->if_mix = true;
        g->if_refused = true;
        if (g->if_mix_defer) { g->if_mix_tt = tt; g->if_mix_et = et; return NULL; }
        ray_if_mix_refuse(g, tt, et);
        return NULL;
    }
    if (out_type < 0) return NULL;
    /* A function arm has no cell to fill a row with (#2294): the evaluator's
     * if decides, which raises type for a row that takes it. */
    if ((tt >= RAY_LAMBDA && tt <= RAY_VARY) || (et >= RAY_LAMBDA && et <= RAY_VARY)) return NULL;
    /* A LIST column scans as the untyped node (out_type 0), which promote()
     * also folds to BOOL and the fill then reads the cell pointers as bytes.
     * No fill exists for ragged cells: decline so the projection falls back. */
    if (if_branch_is_list_scan(g, then_val) || if_branch_is_list_scan(g, else_val))
        return NULL;
    /* A lag or lead of one carries the same cells (#2251), with the LIST
     * type.  A BOOL literal condition reads only the branch it takes. */
    if (RAY_UNLIKELY(tt == RAY_LIST || et == RAY_LIST)) {
        int c = if_const_bool(g, cond_id);
        bool t_shift = if_branch_is_list_shift(g, then_val);
        bool e_shift = if_branch_is_list_shift(g, else_val);
        if ((c != 0 && t_shift) || (c != 1 && e_shift))
            return NULL;
        /* Any other arm typed LIST gives a cell of a LIST column (first,
         * last, at, a helper over them): one value of any type (#2264,
         * #2268).  The plan runs as before; OP_IF reads a taken cell only
         * when it is one value of the `if`'s type, and leaves the output to
         * the evaluator otherwise (exec_if).  g->if_cell marks the plan;
         * under ray_if_cell_decline (a select's outputs over the rows it
         * kept, select_cell_rows) the `if` goes to the evaluator from here. */
        if ((tt == RAY_LIST && !t_shift) || (et == RAY_LIST && !e_shift)) {
            if (!g->if_cell_catch) {   /* no caller reads its signal */
                g->if_cell_left = true;
                return NULL;
            }
            g->if_cell = true;
            /* the text type the planner gives such an `if` from its other
             * arm, which an update by: keeps across its groups */
            if (tt != et) {
                ray_op_t* o = tt == RAY_LIST ? else_val : then_val;
                int8_t ot = o->out_type;
                if (ot == RAY_STR || (ot == RAY_SYM && if_const_str_atom(g, o->id))) g->if_cell_text = RAY_STR;
                else if (ot == RAY_SYM) g->if_cell_text = RAY_SYM;
            }
            if (RAY_UNLIKELY(ray_if_cell_decline)) return NULL;
        }
    }
    /* IF preserves string types: promote() handles RAY_STR (wins over SYM);
     * SYM override only applies when neither side is RAY_STR */
    if (out_type != RAY_STR &&
        (then_val->out_type == RAY_SYM || else_val->out_type == RAY_SYM))
        out_type = RAY_SYM;
    /* A string literal arm is not a symbol (#1495): `(if c "a" "b")` is a
     * STR column, as `"a"` alone is in a select, so the two compare.  Only
     * a real symbol arm (a SYM column, a `'b` literal, an expression typed
     * SYM) keeps the result SYM. */
    if (out_type == RAY_SYM) {
        bool t_sym = then_val->out_type == RAY_SYM && !if_const_str_atom(g, then_id);
        bool e_sym = else_val->out_type == RAY_SYM && !if_const_str_atom(g, else_id);
        if (!t_sym && !e_sym) out_type = RAY_STR;
    }
    uint32_t est = cond->est_rows;

    /* A null literal such as `0N` or `0Nf` beside a text branch is the text
     * null.  Left as a number, the fills wrote its payload as a symbol id
     * (NaN bits for 0Nf, INT64_MIN for 0N): a crash, or a symbol that is
     * not null.  Swap it for the text null of the result type.  Beside a
     * temporal branch it is the temporal null the same way: the fills read
     * a DATE/TIME null from i32 and a TIMESTAMP null from i64, so the
     * literal must carry the result's own sentinel. */
    bool text_out = out_type == RAY_STR || out_type == RAY_SYM;
    if (text_out || type_is_temporal(out_type)) {
        for (int side = 0; side < 2; side++) {
            uint32_t bid = side ? else_id : then_id;
            ray_op_t* b = &g->nodes[bid];
            if (b->out_type == out_type ||
                (text_out && (b->out_type == RAY_STR || b->out_type == RAY_SYM)))
                continue;
            if (!if_const_null_atom(g, bid)) continue;
            ray_t* tn = ray_typed_null((int8_t)-out_type);
            if (!tn || RAY_IS_ERR(tn)) return NULL;
            ray_op_t* nc = ray_const_atom(g, tn);
            ray_release(tn);
            if (!nc) return NULL;
            if (side) else_id = nc->id; else then_id = nc->id;
        }
    }

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    /* else_val is stored as an id, not a pointer */
    cond = &g->nodes[cond_id];
    then_val = &g->nodes[then_id];

    ext->base.opcode = OP_IF;
    ext->base.arity = 2;  /* inputs[0]=cond, inputs[1]=then; else via ext */
    ext->base.in_id[0] = cond->id;
    ext->base.in_id[1] = then_val->id;
    ext->base.out_type = out_type;
    ext->base.est_rows = est;
    /* Store else_val as a node ID in the dedicated third_in field. */
    ext->third_in = else_id;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_like(ray_graph_t* g, ray_op_t* input, ray_op_t* pattern) {
    return make_binary(g, OP_LIKE, input, pattern, RAY_BOOL);
}

ray_op_t* ray_ilike(ray_graph_t* g, ray_op_t* input, ray_op_t* pattern) {
    return make_binary(g, OP_ILIKE, input, pattern, RAY_BOOL);
}

/* String ops */
ray_op_t* ray_upper(ray_graph_t* g, ray_op_t* a)   { return a ? make_unary(g, OP_UPPER, a, a->out_type == RAY_STR ? RAY_STR : RAY_SYM) : NULL; }
ray_op_t* ray_lower(ray_graph_t* g, ray_op_t* a)   { return a ? make_unary(g, OP_LOWER, a, a->out_type == RAY_STR ? RAY_STR : RAY_SYM) : NULL; }
ray_op_t* ray_strlen(ray_graph_t* g, ray_op_t* a)  { return make_unary(g, OP_STRLEN, a, RAY_I64); }
ray_op_t* ray_trim_op(ray_graph_t* g, ray_op_t* a) { return a ? make_unary(g, OP_TRIM, a, a->out_type == RAY_STR ? RAY_STR : RAY_SYM) : NULL; }
ray_op_t* ray_str_find_op(ray_graph_t* g, ray_op_t* input, ray_op_t* pattern) {
    return make_binary(g, OP_STR_FIND, input, pattern, RAY_I64);
}

ray_op_t* ray_substr(ray_graph_t* g, ray_op_t* str, ray_op_t* start, ray_op_t* len) {
    if (!str || !start || !len) return NULL;   /* an input that failed to build */
    /* 3-input: str=inputs[0], start=inputs[1], len stored via literal field */
    uint32_t s_id = str->id;
    uint32_t st_id = start->id;
    uint32_t l_id = len->id;
    uint32_t est = str->est_rows;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    str   = &g->nodes[s_id];
    start = &g->nodes[st_id];

    ext->base.opcode = OP_SUBSTR;
    ext->base.arity = 2;
    ext->base.in_id[0] = str->id;
    ext->base.in_id[1] = start->id;
    ext->base.out_type = (str->out_type == RAY_STR) ? RAY_STR : RAY_SYM;
    ext->base.est_rows = est;
    ext->third_in = l_id;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_replace(ray_graph_t* g, ray_op_t* str, ray_op_t* from, ray_op_t* to) {
    if (!str || !from || !to) return NULL;   /* an input that failed to build */
    /* 3-input: str=inputs[0], from=inputs[1], to stored via literal field */
    uint32_t s_id = str->id;
    uint32_t f_id = from->id;
    uint32_t t_id = to->id;
    uint32_t est = str->est_rows;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    str  = &g->nodes[s_id];
    from = &g->nodes[f_id];

    ext->base.opcode = OP_REPLACE;
    ext->base.arity = 2;
    ext->base.in_id[0] = str->id;
    ext->base.in_id[1] = from->id;
    ext->base.out_type = (str->out_type == RAY_STR) ? RAY_STR : RAY_SYM;
    ext->base.est_rows = est;
    ext->third_in = t_id;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_concat(ray_graph_t* g, ray_op_t** args, int n) {
    if (!graph_ins_ok(args, (uint32_t)n)) return NULL;
    /* Variadic: first 2 in inputs[], rest in trailing IDs */
    if (!args || n < 2) return NULL;
    /* M4: Guard VLA upper bound */
    if (n > 256) return NULL;
    size_t n_args = (size_t)n;
    if (n_args > (SIZE_MAX / sizeof(uint32_t))) return NULL;
    size_t extra = (n > 2) ? (size_t)(n - 2) * sizeof(uint32_t) : 0;

    /* Save IDs before alloc (n is small — bounded by function arity) */
    uint32_t ids[n];
    for (int i = 0; i < n; i++) ids[i] = args[i]->id;
    uint32_t est = args[0]->est_rows;

    ray_op_ext_t* ext = graph_alloc_ext_node_ex(g, extra);
    if (!ext) return NULL;

    ext->base.opcode = OP_CONCAT;
    ext->base.arity = 2;
    ext->base.in_id[0] = ids[0];
    ext->base.in_id[1] = ids[1];
    /* RAY_STR if any input is RAY_STR, else RAY_SYM */
    int8_t out_type = RAY_SYM;
    for (int i = 0; i < n; i++) {
        if (args[i]->out_type == RAY_STR) { out_type = RAY_STR; break; }
    }
    ext->base.out_type = out_type;
    ext->base.est_rows = est;
    ext->sym = n; /* total arg count stored in sym field */

    /* Extra args in trailing bytes */
    uint32_t* trail = (uint32_t*)EXT_TRAIL(ext);
    for (int i = 2; i < n; i++) trail[i - 2] = ids[i];

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

/* --------------------------------------------------------------------------
 * Reduction ops
 * -------------------------------------------------------------------------- */

ray_op_t* ray_sum(ray_graph_t* g, ray_op_t* a) {
    if (!a) return NULL;   /* an input that failed to build */
    int8_t type = a->out_type;
    if (RAY_IS_PARTED(type)) type = (int8_t)RAY_PARTED_BASETYPE(type);
    int8_t out = type == RAY_F64 || type == RAY_F32 ? RAY_F64
                 : type == RAY_TIMESPAN ? RAY_TIMESPAN : RAY_I64;
    return make_unary(g, OP_SUM, a, out);
}
ray_op_t* ray_prod(ray_graph_t* g, ray_op_t* a)   { return a ? make_unary(g, OP_PROD, a, (a->out_type == RAY_F64 || a->out_type == RAY_F32) ? RAY_F64 : RAY_I64) : NULL; }
ray_op_t* ray_all(ray_graph_t* g, ray_op_t* a)    { return make_unary(g, OP_ALL, a, RAY_BOOL); }
ray_op_t* ray_any(ray_graph_t* g, ray_op_t* a)    { return make_unary(g, OP_ANY, a, RAY_BOOL); }
ray_op_t* ray_min_op(ray_graph_t* g, ray_op_t* a) { return a ? make_unary(g, OP_MIN, a, a->out_type) : NULL; }
ray_op_t* ray_max_op(ray_graph_t* g, ray_op_t* a) { return a ? make_unary(g, OP_MAX, a, a->out_type) : NULL; }
ray_op_t* ray_count(ray_graph_t* g, ray_op_t* a)  { return make_unary(g, OP_COUNT, a, RAY_I64); }
ray_op_t* ray_avg(ray_graph_t* g, ray_op_t* a)    { return a ? make_unary(g, OP_AVG, a, mean_out_type(a->out_type)) : NULL; }
ray_op_t* ray_first(ray_graph_t* g, ray_op_t* a)  { return a ? make_unary(g, OP_FIRST, a, a->out_type) : NULL; }
ray_op_t* ray_last(ray_graph_t* g, ray_op_t* a)   { return a ? make_unary(g, OP_LAST, a, a->out_type) : NULL; }
ray_op_t* ray_count_distinct(ray_graph_t* g, ray_op_t* a) { return make_unary(g, OP_COUNT_DISTINCT, a, RAY_I64); }
ray_op_t* ray_distinct_op(ray_graph_t* g, ray_op_t* a)   { return a ? make_unary(g, OP_DISTINCT, a, a->out_type) : NULL; }
ray_op_t* ray_asc_op(ray_graph_t* g, ray_op_t* a)       { return a ? make_unary(g, OP_ASC, a, a->out_type) : NULL; }
ray_op_t* ray_desc_op(ray_graph_t* g, ray_op_t* a)      { return a ? make_unary(g, OP_DESC, a, a->out_type) : NULL; }
ray_op_t* ray_reverse_op(ray_graph_t* g, ray_op_t* a)   { return a ? make_unary(g, OP_REVERSE, a, a->out_type) : NULL; }
ray_op_t* ray_lag_op(ray_graph_t* g, ray_op_t* a)       { return a ? make_unary(g, OP_LAG, a, a->out_type) : NULL; }
ray_op_t* ray_lead_op(ray_graph_t* g, ray_op_t* a)      { return a ? make_unary(g, OP_LEAD, a, a->out_type) : NULL; }
ray_op_t* ray_deltas_op(ray_graph_t* g, ray_op_t* a) {
    if (!a) return NULL;   /* an input that failed to build */
    int8_t t = a->out_type;
    return make_unary(g, OP_DELTAS, a, deltas_out_type(t));
}
ray_op_t* ray_ratios_op(ray_graph_t* g, ray_op_t* a)    { return make_unary(g, OP_RATIOS, a, RAY_F64); }
ray_op_t* ray_fills_op(ray_graph_t* g, ray_op_t* a)     { return a ? make_unary(g, OP_FILLS, a, a->out_type) : NULL; }
ray_op_t* ray_sums_op(ray_graph_t* g, ray_op_t* a) {
    if (!a) return NULL;   /* an input that failed to build */
    int8_t t = a->out_type;
    return make_unary(g, OP_SUMS, a, (t == RAY_F64 || t == RAY_F32) ? RAY_F64 : scan_int_out_type(t));
}
ray_op_t* ray_avgs_op(ray_graph_t* g, ray_op_t* a)      { return a ? make_unary(g, OP_AVGS, a, mean_out_type(a->out_type)) : NULL; }
ray_op_t* ray_mins_op(ray_graph_t* g, ray_op_t* a) {
    if (!a) return NULL;   /* an input that failed to build */
    int8_t t = a->out_type;
    return make_unary(g, OP_MINS, a, t);
}
ray_op_t* ray_maxs_op(ray_graph_t* g, ray_op_t* a) {
    if (!a) return NULL;   /* an input that failed to build */
    int8_t t = a->out_type;
    return make_unary(g, OP_MAXS, a, t);
}
ray_op_t* ray_prds_op(ray_graph_t* g, ray_op_t* a) {
    if (!a) return NULL;   /* an input that failed to build */
    int8_t t = a->out_type;
    return make_unary(g, OP_PRDS, a, (t == RAY_F64 || t == RAY_F32) ? RAY_F64 : RAY_I64);
}
ray_op_t* ray_differ_op(ray_graph_t* g, ray_op_t* a)    { return make_unary(g, OP_DIFFER, a, RAY_BOOL); }
ray_op_t* ray_msum_op(ray_graph_t* g, ray_op_t* a, int64_t window) {
    if (!a) return NULL;   /* an input that failed to build */
    int8_t t = a->out_type;
    return make_unary_param(g, OP_MSUM, a, (t == RAY_F64 || t == RAY_F32) ? RAY_F64 : scan_int_out_type(t), window);
}
ray_op_t* ray_mavg_op(ray_graph_t* g, ray_op_t* a, int64_t window) { return a ? make_unary_param(g, OP_MAVG, a, mean_out_type(a->out_type), window) : NULL; }
ray_op_t* ray_mmin_op(ray_graph_t* g, ray_op_t* a, int64_t window) {
    if (!a) return NULL;   /* an input that failed to build */
    int8_t t = a->out_type;
    return make_unary_param(g, OP_MMIN, a, t, window);
}
ray_op_t* ray_mmax_op(ray_graph_t* g, ray_op_t* a, int64_t window) {
    if (!a) return NULL;   /* an input that failed to build */
    int8_t t = a->out_type;
    return make_unary_param(g, OP_MMAX, a, t, window);
}
ray_op_t* ray_mcount_op(ray_graph_t* g, ray_op_t* a, int64_t window) {
    return make_unary_param(g, OP_MCOUNT, a, RAY_I64, window);
}
ray_op_t* ray_mvar_op(ray_graph_t* g, ray_op_t* a, int64_t window) {
    return make_unary_param(g, OP_MVAR, a, RAY_F64, window);
}
ray_op_t* ray_mdev_op(ray_graph_t* g, ray_op_t* a, int64_t window) { return a ? make_unary_param(g, OP_MDEV, a, mean_out_type(a->out_type), window) : NULL; }
ray_op_t* ray_stddev(ray_graph_t* g, ray_op_t* a)     { return a ? make_unary(g, OP_STDDEV, a, mean_out_type(a->out_type)) : NULL; }
ray_op_t* ray_stddev_pop(ray_graph_t* g, ray_op_t* a)  { return a ? make_unary(g, OP_STDDEV_POP, a, mean_out_type(a->out_type)) : NULL; }
ray_op_t* ray_var(ray_graph_t* g, ray_op_t* a)         { return make_unary(g, OP_VAR, a, RAY_F64); }
ray_op_t* ray_var_pop(ray_graph_t* g, ray_op_t* a)     { return make_unary(g, OP_VAR_POP, a, RAY_F64); }

/* Exact median per group. Runtime forks to a separate bucket-scatter +
 * quickselect path (see ray_median_per_group) — it can't fit the
 * fixed-size row-layout HT because per-group buffer size is variable. */
ray_op_t* ray_median(ray_graph_t* g, ray_op_t* a) {
    return make_unary(g, OP_MEDIAN, a, RAY_F64);
}

/* --------------------------------------------------------------------------
 * Structural ops
 * -------------------------------------------------------------------------- */

ray_op_t* ray_filter(ray_graph_t* g, ray_op_t* input, ray_op_t* predicate) {
    if (!input || !predicate) return NULL;   /* an input that failed to build */
    uint32_t input_id = input->id;
    uint32_t pred_id = predicate->id;
    uint32_t est = input->est_rows / 2;  /* estimate: 50% selectivity */

    ray_op_t* n = graph_alloc_node(g);
    if (!n) return NULL;

    input = &g->nodes[input_id];
    predicate = &g->nodes[pred_id];

    n->opcode = OP_FILTER;
    n->arity = 2;
    n->in_id[0] = input->id;
    n->in_id[1] = predicate->id;
    n->out_type = input->out_type;
    n->est_rows = est;
    return n;
}

ray_op_t* ray_sort_op(ray_graph_t* g, ray_op_t* table_node,
                     ray_op_t** keys, uint8_t* descs, uint8_t* nulls_first,
                     uint32_t n_cols) {
    if (!table_node) return NULL;   /* an input that failed to build */
    if (!graph_ins_ok(keys, (uint32_t)n_cols)) return NULL;
    uint32_t table_id = table_node->id;
    ray_t* ids_hdr = NULL;
    uint32_t* key_ids = (uint32_t*)scratch_alloc(&ids_hdr,
                            (size_t)(n_cols ? n_cols : 1) * sizeof(uint32_t));
    if (!key_ids) { graph_compile_failure(g, NULL); return NULL; }
    for (uint32_t i = 0; i < n_cols; i++) key_ids[i] = keys[i]->id;

    size_t keys_sz = (size_t)n_cols * sizeof(ray_op_t*);
    size_t descs_sz = (size_t)n_cols;
    size_t nf_sz = (size_t)n_cols;
    ray_op_ext_t* ext = graph_alloc_ext_node_ex(g, keys_sz + descs_sz + nf_sz);
    if (!ext) { scratch_free(ids_hdr); return NULL; }

    table_node = &g->nodes[table_id];

    ext->base.opcode = OP_SORT;
    ext->base.arity = 1;
    ext->base.in_id[0] = table_node->id;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = table_node->est_rows;

    /* Arrays embedded in trailing space — freed with ext node */
    char* trail = EXT_TRAIL(ext);
    ext->sort.columns = (uint32_t*)trail;
    for (uint32_t i = 0; i < n_cols; i++)
        ext->sort.columns[i] = key_ids[i];
    ext->sort.desc = (uint8_t*)(trail + keys_sz);
    memcpy(ext->sort.desc, descs, descs_sz);
    ext->sort.nulls_first = (uint8_t*)(trail + keys_sz + descs_sz);
    if (nulls_first) {
        memcpy(ext->sort.nulls_first, nulls_first, nf_sz);
    } else {
        for (uint32_t i = 0; i < n_cols; i++)
            ext->sort.nulls_first[i] = sort_nulls_first(descs[i]);
    }
    ext->sort.n_cols = n_cols;

    scratch_free(ids_hdr);
    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

/* Build an OP_GROUP node.  agg_ins2 is parallel to agg_ins and is NULL
 * when no aggregate needs a second input.  agg_k is parallel to agg_ins
 * and is NULL when no aggregate needs a scalar parameter. */
ray_op_t* ray_group_build(ray_graph_t* g, ray_op_t** keys, uint32_t n_keys,
                          uint16_t* agg_ops, ray_op_t** agg_ins,
                          ray_op_t** agg_ins2, const int64_t* agg_k,
                          uint32_t n_aggs) {
    /* An input node that failed to allocate (a NULL scan or expression)
     * fails the group node too: the caller answers that failure. */
    for (uint32_t i = 0; i < n_keys; i++) if (!keys[i]) return NULL;
    for (uint32_t i = 0; i < n_aggs; i++) if (!agg_ins[i]) return NULL;
    /* One carve for all three id arrays (key_ids/agg_ids/agg_ids2 are all
     * uint32_t, so a single flat buffer sliced by offset suffices). */
    ray_t* ids_hdr = NULL;
    size_t ids_elems = (size_t)n_keys + (size_t)n_aggs * 2;
    uint32_t* ids_buf = (uint32_t*)scratch_alloc(&ids_hdr,
                            (ids_elems ? ids_elems : 1) * sizeof(uint32_t));
    if (!ids_buf) { graph_compile_failure(g, NULL); return NULL; }
    uint32_t* key_ids  = ids_buf;
    uint32_t* agg_ids  = ids_buf + n_keys;
    uint32_t* agg_ids2 = ids_buf + n_keys + n_aggs;  /* parallel to agg_ids; 0 when no second input */
    bool has_ins2 = false;
    bool has_k = agg_k != NULL;
    for (uint32_t i = 0; i < n_keys; i++) key_ids[i] = keys[i]->id;
    for (uint32_t i = 0; i < n_aggs; i++) {
        agg_ids[i]  = agg_ins[i]->id;
        agg_ids2[i] = RAY_OP_NONE;
        if (agg_ins2 && agg_ins2[i]) {
            agg_ids2[i] = agg_ins2[i]->id;
            has_ins2 = true;
        }
    }

    size_t keys_sz = (size_t)n_keys * sizeof(ray_op_t*);
    size_t ops_sz  = (size_t)n_aggs * sizeof(uint16_t);
    size_t ins_sz  = (size_t)n_aggs * sizeof(ray_op_t*);
    size_t ins2_sz = has_ins2 ? ins_sz : 0;
    size_t k_sz    = has_k ? (size_t)n_aggs * sizeof(int64_t) : 0;
    /* Align ops after keys (pointer-sized), ins after ops, ins2 after ins. */
    size_t ops_off  = keys_sz;
    size_t ins_off  = ops_off + ops_sz;
    /* Round ins_off up to pointer alignment */
    ins_off = (ins_off + sizeof(ray_op_t*) - 1) & ~(sizeof(ray_op_t*) - 1);
    size_t ins2_off = ins_off + ins_sz;
    size_t k_off    = ins2_off + ins2_sz;
    /* Round k_off up to int64 alignment */
    k_off = (k_off + sizeof(int64_t) - 1) & ~(sizeof(int64_t) - 1);
    ray_op_ext_t* ext = graph_alloc_ext_node_ex(g, k_off + k_sz);
    if (!ext) { scratch_free(ids_hdr); return NULL; }

    ext->base.opcode = OP_GROUP;
    ext->base.arity = 0;
    ext->base.out_type = RAY_TABLE;
    if (n_keys > 0 && keys[0])
        ext->base.est_rows = g->nodes[key_ids[0]].est_rows / 10;  /* rough estimate */
    ext->base.in_id[0] = n_keys > 0 ? key_ids[0] : RAY_OP_NONE;

    /* Arrays embedded in trailing space — freed with ext node */
    char* trail = EXT_TRAIL(ext);
    ext->keys = (uint32_t*)trail;
    for (uint32_t i = 0; i < n_keys; i++)
        ext->keys[i] = key_ids[i];
    ext->agg_ops = (uint16_t*)(trail + ops_off);
    if (ops_sz > 0) memcpy(ext->agg_ops, agg_ops, ops_sz);
    ext->agg_ins = (uint32_t*)(trail + ins_off);
    for (uint32_t i = 0; i < n_aggs; i++)
        ext->agg_ins[i] = agg_ids[i];
    if (has_ins2) {
        ext->agg_ins2 = (uint32_t*)(trail + ins2_off);
        for (uint32_t i = 0; i < n_aggs; i++)
            ext->agg_ins2[i] = agg_ids2[i] != RAY_OP_NONE ? agg_ids2[i] : RAY_OP_NONE;
    } else {
        ext->agg_ins2 = NULL;
    }
    if (has_k) {
        ext->agg_k = (int64_t*)(trail + k_off);
        for (uint32_t i = 0; i < n_aggs; i++)
            ext->agg_k[i] = agg_k ? agg_k[i] : 0;
    } else {
        ext->agg_k = NULL;
    }
    ext->n_keys = n_keys;
    ext->n_aggs = n_aggs;

    scratch_free(ids_hdr);
    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_group(ray_graph_t* g, ray_op_t** keys, uint32_t n_keys,
                   uint16_t* agg_ops, ray_op_t** agg_ins, uint32_t n_aggs) {
    return ray_group_build(g, keys, n_keys, agg_ops, agg_ins, NULL, NULL, n_aggs);
}

ray_op_t* ray_distinct(ray_graph_t* g, ray_op_t** keys, uint32_t n_keys) {
    return ray_group(g, keys, n_keys, NULL, NULL, 0);
}

ray_op_t* ray_pivot_op(ray_graph_t* g,
                       ray_op_t** index_cols, uint32_t n_index,
                       ray_op_t* pivot_col,
                       ray_op_t* value_col,
                       uint16_t agg_op) {
    if (!pivot_col || !value_col) return NULL;   /* an input that failed to build */
    if (!graph_ins_ok(index_cols, (uint32_t)n_index)) return NULL;
    ray_t* idx_hdr = NULL;
    uint32_t* idx_ids = (uint32_t*)scratch_alloc(&idx_hdr,
                            (size_t)(n_index ? n_index : 1) * sizeof(uint32_t));
    if (!idx_ids) { graph_compile_failure(g, NULL); return NULL; }
    for (uint32_t i = 0; i < n_index; i++) idx_ids[i] = index_cols[i]->id;
    uint32_t pcol_id = pivot_col->id;
    uint32_t vcol_id = value_col->id;

    size_t idx_sz = (size_t)n_index * sizeof(ray_op_t*);
    ray_op_ext_t* ext = graph_alloc_ext_node_ex(g, idx_sz);
    if (!ext) { scratch_free(idx_hdr); return NULL; }

    ext->base.opcode = OP_PIVOT;
    ext->base.arity = 0;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = 0; /* unknown until execution */

    char* trail = EXT_TRAIL(ext);
    ext->pivot.index_cols = (uint32_t*)trail;
    for (uint32_t i = 0; i < n_index; i++)
        ext->pivot.index_cols[i] = idx_ids[i];
    ext->pivot.pivot_col = pcol_id;
    ext->pivot.value_col = vcol_id;
    ext->pivot.agg_op = agg_op;
    ext->pivot.n_index = n_index;

    scratch_free(idx_hdr);
    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_join(ray_graph_t* g,
                  ray_op_t* left_table, ray_op_t** left_keys,
                  ray_op_t* right_table, ray_op_t** right_keys,
                  uint32_t n_keys, uint8_t join_type) {
    if (!left_table || !right_table) return NULL;   /* an input that failed to build */
    if (!graph_ins_ok(left_keys, (uint32_t)n_keys)) return NULL;
    if (!graph_ins_ok(right_keys, (uint32_t)n_keys)) return NULL;
    uint32_t left_table_id = left_table->id;
    uint32_t right_table_id = right_table->id;
    ray_t* keyids_hdr = NULL;
    size_t keyids_elems = (size_t)n_keys * 2;
    uint32_t* keyids_buf = (uint32_t*)scratch_alloc(&keyids_hdr,
                            (keyids_elems ? keyids_elems : 1) * sizeof(uint32_t));
    if (!keyids_buf) { graph_compile_failure(g, NULL); return NULL; }
    uint32_t* lkey_ids = keyids_buf;
    uint32_t* rkey_ids = keyids_buf + n_keys;
    for (uint32_t i = 0; i < n_keys; i++) {
        lkey_ids[i] = left_keys[i]->id;
        rkey_ids[i] = right_keys[i]->id;
    }

    size_t keys_sz = (size_t)n_keys * sizeof(ray_op_t*);
    ray_op_ext_t* ext = graph_alloc_ext_node_ex(g, keys_sz * 2);
    if (!ext) { scratch_free(keyids_hdr); return NULL; }

    left_table = &g->nodes[left_table_id];
    right_table = &g->nodes[right_table_id];

    ext->base.opcode = OP_JOIN;
    ext->base.arity = 2;
    ext->base.in_id[0] = left_table->id;
    ext->base.in_id[1] = right_table->id;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = left_table->est_rows;

    /* Arrays embedded in trailing space — freed with ext node */
    char* trail = EXT_TRAIL(ext);
    ext->join.left_keys = (uint32_t*)trail;
    for (uint32_t i = 0; i < n_keys; i++)
        ext->join.left_keys[i] = lkey_ids[i];
    ext->join.right_keys = (uint32_t*)(trail + (size_t)n_keys * sizeof(ray_op_t*));
    for (uint32_t i = 0; i < n_keys; i++)
        ext->join.right_keys[i] = rkey_ids[i];
    ext->join.n_join_keys = n_keys;
    ext->join.join_type = join_type;

    scratch_free(keyids_hdr);
    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_antijoin(ray_graph_t* g,
                      ray_op_t* left_table, ray_op_t** left_keys,
                      ray_op_t* right_table, ray_op_t** right_keys,
                      uint32_t n_keys) {
    if (!left_table || !right_table) return NULL;   /* an input that failed to build */
    if (!graph_ins_ok(left_keys, (uint32_t)n_keys)) return NULL;
    if (!graph_ins_ok(right_keys, (uint32_t)n_keys)) return NULL;
    uint32_t left_table_id = left_table->id;
    uint32_t right_table_id = right_table->id;
    ray_t* keyids_hdr = NULL;
    size_t keyids_elems = (size_t)n_keys * 2;
    uint32_t* keyids_buf = (uint32_t*)scratch_alloc(&keyids_hdr,
                            (keyids_elems ? keyids_elems : 1) * sizeof(uint32_t));
    if (!keyids_buf) { graph_compile_failure(g, NULL); return NULL; }
    uint32_t* lkey_ids = keyids_buf;
    uint32_t* rkey_ids = keyids_buf + n_keys;
    for (uint32_t i = 0; i < n_keys; i++) {
        lkey_ids[i] = left_keys[i]->id;
        rkey_ids[i] = right_keys[i]->id;
    }

    size_t keys_sz = (size_t)n_keys * sizeof(ray_op_t*);
    ray_op_ext_t* ext = graph_alloc_ext_node_ex(g, keys_sz * 2);
    if (!ext) { scratch_free(keyids_hdr); return NULL; }

    left_table = &g->nodes[left_table_id];
    right_table = &g->nodes[right_table_id];

    ext->base.opcode = OP_ANTIJOIN;
    ext->base.arity = 2;
    ext->base.in_id[0] = left_table->id;
    ext->base.in_id[1] = right_table->id;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = left_table->est_rows;

    char* trail = EXT_TRAIL(ext);
    ext->join.left_keys = (uint32_t*)trail;
    for (uint32_t i = 0; i < n_keys; i++)
        ext->join.left_keys[i] = lkey_ids[i];
    ext->join.right_keys = (uint32_t*)(trail + (size_t)n_keys * sizeof(ray_op_t*));
    for (uint32_t i = 0; i < n_keys; i++)
        ext->join.right_keys[i] = rkey_ids[i];
    ext->join.n_join_keys = n_keys;
    ext->join.join_type = 3;  /* anti */

    scratch_free(keyids_hdr);
    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_asof_join(ray_graph_t* g,
                       ray_op_t* left_table, ray_op_t* right_table,
                       ray_op_t* time_key,
                       ray_op_t** eq_keys, uint32_t n_eq_keys,
                       uint8_t join_type) {
    if (!left_table || !right_table || !time_key) return NULL;   /* an input that failed to build */
    if (!graph_ins_ok(eq_keys, (uint32_t)n_eq_keys)) return NULL;
    uint32_t left_id  = left_table->id;
    uint32_t right_id = right_table->id;
    uint32_t time_id  = time_key->id;
    ray_t* eq_hdr = NULL;
    uint32_t* eq_ids = (uint32_t*)scratch_alloc(&eq_hdr,
                            (size_t)(n_eq_keys ? n_eq_keys : 1) * sizeof(uint32_t));
    if (!eq_ids) { graph_compile_failure(g, NULL); return NULL; }
    for (uint32_t i = 0; i < n_eq_keys; i++) eq_ids[i] = eq_keys[i]->id;

    /* Trailing: [eq_keys: n_eq_keys * ptr] */
    size_t keys_sz = (size_t)n_eq_keys * sizeof(ray_op_t*);
    ray_op_ext_t* ext = graph_alloc_ext_node_ex(g, keys_sz);
    if (!ext) { scratch_free(eq_hdr); return NULL; }

    left_table  = &g->nodes[left_id];
    right_table = &g->nodes[right_id];

    ext->base.opcode  = OP_WINDOW_JOIN;
    ext->base.arity   = 2;
    ext->base.in_id[0] = left_table->id;
    ext->base.in_id[1] = right_table->id;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = left_table->est_rows;

    ext->asof.time_key   = time_id;
    ext->asof.n_eq_keys  = n_eq_keys;
    ext->asof.join_type  = join_type;
    ext->asof.eq_keys    = (uint32_t*)EXT_TRAIL(ext);
    for (uint32_t i = 0; i < n_eq_keys; i++)
        ext->asof.eq_keys[i] = eq_ids[i];

    scratch_free(eq_hdr);
    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_window_op(ray_graph_t* g, ray_op_t* table_node,
                       ray_op_t** part_keys, uint32_t n_part,
                       ray_op_t** order_keys, uint8_t* order_descs, uint32_t n_order,
                       uint8_t* func_kinds, ray_op_t** func_inputs,
                       int64_t* func_params, uint32_t n_funcs,
                       uint8_t frame_type, uint8_t frame_start, uint8_t frame_end,
                       int64_t frame_start_n, int64_t frame_end_n) {
    if (!table_node) return NULL;   /* an input that failed to build */
    if (!graph_ins_ok(part_keys, (uint32_t)n_part)) return NULL;
    if (!graph_ins_ok(order_keys, (uint32_t)n_order)) return NULL;
    if (!graph_ins_ok(func_inputs, (uint32_t)n_funcs)) return NULL;
    /* One carve for all three id arrays (all uint32_t; sliced by offset). */
    ray_t* ids_hdr = NULL;
    size_t ids_elems = (size_t)n_part + (size_t)n_order + (size_t)n_funcs;
    uint32_t* ids_buf = (uint32_t*)scratch_alloc(&ids_hdr,
                            (ids_elems ? ids_elems : 1) * sizeof(uint32_t));
    if (!ids_buf) { graph_compile_failure(g, NULL); return NULL; }
    uint32_t* part_ids  = ids_buf;
    uint32_t* order_ids = ids_buf + n_part;
    uint32_t* func_ids  = ids_buf + n_part + n_order;
    for (uint32_t i = 0; i < n_part; i++) part_ids[i] = part_keys[i]->id;
    for (uint32_t i = 0; i < n_order; i++) order_ids[i] = order_keys[i]->id;
    for (uint32_t i = 0; i < n_funcs; i++) func_ids[i] = func_inputs[i]->id;

    /* Trailing layout:
     *   [part_keys:   n_part * ptr]
     *   [order_keys:  n_order * ptr]
     *   [order_descs: n_order * 1B]
     *   [padding to ptr alignment]
     *   [func_inputs: n_funcs * ptr]
     *   [func_kinds:  n_funcs * 1B]
     *   [padding to 8B alignment]
     *   [func_params: n_funcs * 8B]
     */
    size_t pk_sz    = (size_t)n_part  * sizeof(ray_op_t*);
    size_t ok_sz    = (size_t)n_order * sizeof(ray_op_t*);
    size_t od_sz    = (size_t)n_order;
    size_t od_end   = pk_sz + ok_sz + od_sz;
    size_t fi_off   = (od_end + sizeof(ray_op_t*) - 1) & ~(sizeof(ray_op_t*) - 1);
    size_t fi_sz    = (size_t)n_funcs * sizeof(ray_op_t*);
    size_t fk_off   = fi_off + fi_sz;
    size_t fk_sz    = (size_t)n_funcs;
    size_t fp_off   = (fk_off + fk_sz + 7) & ~(size_t)7;
    size_t fp_sz    = (size_t)n_funcs * sizeof(int64_t);
    size_t total    = fp_off + fp_sz;

    uint32_t table_id = table_node->id;
    uint32_t est   = table_node->est_rows;

    ray_op_ext_t* ext = graph_alloc_ext_node_ex(g, total);
    if (!ext) { scratch_free(ids_hdr); return NULL; }

    table_node = &g->nodes[table_id];

    ext->base.opcode   = OP_WINDOW;
    ext->base.arity    = 1;
    ext->base.in_id[0] = table_node->id;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = est;  /* window preserves row count */

    /* Fill trailing arrays */
    char* trail = EXT_TRAIL(ext);
    ext->window.part_keys = (uint32_t*)trail;
    for (uint32_t i = 0; i < n_part; i++)
        ext->window.part_keys[i] = part_ids[i];

    ext->window.order_keys = (uint32_t*)(trail + pk_sz);
    for (uint32_t i = 0; i < n_order; i++)
        ext->window.order_keys[i] = order_ids[i];

    ext->window.order_descs = (uint8_t*)(trail + pk_sz + ok_sz);
    if (n_order) memcpy(ext->window.order_descs, order_descs, od_sz);

    ext->window.func_inputs = (uint32_t*)(trail + fi_off);
    for (uint32_t i = 0; i < n_funcs; i++)
        ext->window.func_inputs[i] = func_ids[i];

    ext->window.func_kinds = (uint8_t*)(trail + fk_off);
    if (n_funcs) memcpy(ext->window.func_kinds, func_kinds, fk_sz);

    ext->window.func_params = (int64_t*)(trail + fp_off);
    if (n_funcs) memcpy(ext->window.func_params, func_params, fp_sz);

    ext->window.n_part_keys   = n_part;
    ext->window.n_order_keys  = n_order;
    ext->window.n_funcs       = n_funcs;
    ext->window.frame_type    = frame_type;
    ext->window.frame_start   = frame_start;
    ext->window.frame_end     = frame_end;
    ext->window.frame_start_n = frame_start_n;
    ext->window.frame_end_n   = frame_end_n;

    scratch_free(ids_hdr);
    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_select_op(ray_graph_t* g, ray_op_t* input,
                        ray_op_t** cols, uint32_t n_cols) {
    if (!input) return NULL;   /* an input that failed to build */
    if (!graph_ins_ok(cols, (uint32_t)n_cols)) return NULL;
    uint32_t input_id = input->id;
    ray_t* ids_hdr = NULL;
    uint32_t* col_ids = (uint32_t*)scratch_alloc(&ids_hdr,
                            (size_t)(n_cols ? n_cols : 1) * sizeof(uint32_t));
    if (!col_ids) { graph_compile_failure(g, NULL); return NULL; }
    for (uint32_t i = 0; i < n_cols; i++) col_ids[i] = cols[i]->id;

    size_t cols_sz = (size_t)n_cols * sizeof(ray_op_t*);
    ray_op_ext_t* ext = graph_alloc_ext_node_ex(g, cols_sz);
    if (!ext) { scratch_free(ids_hdr); return NULL; }

    input = &g->nodes[input_id];

    ext->base.opcode = OP_SELECT;
    ext->base.arity = 1;
    ext->base.in_id[0] = input->id;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = input->est_rows;

    /* Array embedded in trailing space — freed with ext node */
    ext->sort.columns = (uint32_t*)EXT_TRAIL(ext);
    for (uint32_t i = 0; i < n_cols; i++)
        ext->sort.columns[i] = col_ids[i];
    ext->sort.n_cols = n_cols;

    scratch_free(ids_hdr);
    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

/* L6: When n (stored as ext->sym) is 0, HEAD produces an empty result
   with the same schema as the input. */
ray_op_t* ray_head(ray_graph_t* g, ray_op_t* input, int64_t n) {
    if (!input) return NULL;   /* an input that failed to build */
    uint32_t input_id = input->id;
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    input = &g->nodes[input_id];

    ext->base.opcode = OP_HEAD;
    ext->base.arity = 1;
    ext->base.in_id[0] = input->id;
    ext->base.out_type = input->out_type;
    ext->base.est_rows = (uint32_t)n;
    ext->sym = n;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_tail(ray_graph_t* g, ray_op_t* input, int64_t n) {
    if (!input) return NULL;   /* an input that failed to build */
    uint32_t input_id = input->id;
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    input = &g->nodes[input_id];

    ext->base.opcode = OP_TAIL;
    ext->base.arity = 1;
    ext->base.in_id[0] = input->id;
    ext->base.out_type = input->out_type;
    ext->base.est_rows = (uint32_t)n;
    ext->sym = n;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_extract(ray_graph_t* g, ray_op_t* col, int64_t field) {
    if (!col) return NULL;   /* an input that failed to build */
    uint32_t col_id = col->id;
    uint32_t est = col->est_rows;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    col = &g->nodes[col_id];

    ext->base.opcode = OP_EXTRACT;
    ext->base.arity = 1;
    ext->base.in_id[0] = col->id;
    ext->base.out_type = field == RAY_EXTRACT_DATE ? RAY_DATE
                       : field == RAY_EXTRACT_TIME ? RAY_TIME : RAY_I64;
    ext->base.est_rows = est;
    ext->sym = field;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_date_trunc(ray_graph_t* g, ray_op_t* col, int64_t field) {
    if (!col) return NULL;   /* an input that failed to build */
    /* Not a truncation unit (a TIMESTAMP takes every real one): no op. */
    if (!ray_temporal_trunc_type(RAY_TIMESTAMP, (int)field)) return NULL;
    /* The result keeps the column's type.  A pairing the type does not allow
     * (a clock unit on a DATE, a calendar unit on a TIME, a non-temporal
     * column) is built anyway and fails at execution with the type error. */
    int8_t in_t = col->out_type;
    if (RAY_IS_PARTED(in_t)) in_t = (int8_t)RAY_PARTED_BASETYPE(in_t);
    int8_t out_t = ray_temporal_trunc_type(in_t, (int)field);
    if (!out_t) out_t = in_t;

    uint32_t col_id = col->id;
    uint32_t est = col->est_rows;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    col = &g->nodes[col_id];

    ext->base.opcode = OP_DATE_TRUNC;
    ext->base.arity = 1;
    ext->base.in_id[0] = col->id;
    ext->base.out_type = out_t;
    ext->base.est_rows = est;
    ext->sym = field;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

/* The node holds the zone's index with the mode above it; out_type follows
 * from the mode and is not what the executor reads.  A column that is not a TIMESTAMP is
 * built anyway and fails at execution with the type error. */
ray_op_t* ray_tz_shift(ray_graph_t* g, ray_op_t* col, int32_t zone, int mode) {
    uint32_t col_id = col->id;
    uint32_t est = col->est_rows;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    col = &g->nodes[col_id];  /* re-resolve after potential realloc */

    ext->base.opcode = OP_TZ_SHIFT;
    ext->base.arity = 1;
    ext->base.in_id[0] = col->id;
    ext->base.out_type = mode == RTE_TZ_OFFSET ? RAY_TIMESPAN : RAY_TIMESTAMP;
    ext->base.est_rows = est;
    ext->sym = (int64_t)mode << 32 | zone;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

/* --------------------------------------------------------------------------
 * Multi-table support
 * -------------------------------------------------------------------------- */

uint16_t ray_graph_add_table(ray_graph_t* g, ray_t* table) {
    uint16_t id = g->n_tables;
    uint16_t new_cap = id + 1;

    ray_t** new_tables = (ray_t**)ray_realloc_raw(g->tables,
                                                (size_t)new_cap * sizeof(ray_t*));
    if (!new_tables) return UINT16_MAX;  /* error sentinel */
    g->tables = new_tables;
    g->tables[id] = table;
    ray_retain(table);
    g->n_tables = new_cap;

    return id;
}

ray_op_t* ray_scan_table(ray_graph_t* g, uint16_t table_id, const char* col_name) {
    if (table_id >= g->n_tables || !g->tables[table_id]) return NULL;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    ext->base.opcode = OP_SCAN;
    ext->base.arity = 0;

    int64_t sym_id = ray_sym_intern(col_name, strlen(col_name));
    ext->sym = sym_id;

    /* Store table_id+1 in pad[0..1] as uint16_t (0 = default g->table) */
    uint16_t stored_id = table_id + 1;
    memcpy(ext->base.pad, &stored_id, sizeof(uint16_t));

    /* Infer output type from the specified table */
    ray_t* tbl = g->tables[table_id];
    if (tbl) {
        ray_col_meta_t m;
        if (ray_table_col_meta(tbl, sym_id, &m)) {
            ext->base.out_type = scan_out_type(m.type);
            ext->base.est_rows = scan_est_rows(&m);
        }
    }

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

/* --------------------------------------------------------------------------
 * Graph traversal DAG builders
 * -------------------------------------------------------------------------- */

ray_op_t* ray_expand(ray_graph_t* g, ray_op_t* src_nodes,
                    ray_rel_t* rel, uint8_t direction) {
    if (!src_nodes) return NULL;   /* an input that failed to build */
    uint32_t src_id = src_nodes->id;
    uint32_t est = src_nodes->est_rows;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    src_nodes = &g->nodes[src_id];

    ext->base.opcode = OP_EXPAND;
    ext->base.arity = 1;
    ext->base.in_id[0] = src_nodes->id;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = est * 10;  /* rough estimate: 10x fan-out */
    ext->graph.rel = rel;
    ext->graph.direction = direction;
    ext->graph.min_depth = 1;
    ext->graph.max_depth = 1;
    ext->graph.path_tracking = 0;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_var_expand(ray_graph_t* g, ray_op_t* start_nodes,
                        ray_rel_t* rel, uint8_t direction,
                        uint8_t min_depth, uint8_t max_depth,
                        bool track_path) {
    if (!start_nodes) return NULL;   /* an input that failed to build */
    uint32_t src_id = start_nodes->id;
    uint32_t est = start_nodes->est_rows;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    start_nodes = &g->nodes[src_id];

    ext->base.opcode = OP_VAR_EXPAND;
    ext->base.arity = 1;
    ext->base.in_id[0] = start_nodes->id;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = est * 100;  /* rough estimate */
    ext->graph.rel = rel;
    ext->graph.direction = direction;
    ext->graph.min_depth = min_depth;
    ext->graph.max_depth = max_depth;
    ext->graph.path_tracking = track_path ? 1 : 0;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_shortest_path(ray_graph_t* g, ray_op_t* src, ray_op_t* dst,
                           ray_rel_t* rel, uint8_t max_depth) {
    if (!src || !dst) return NULL;   /* an input that failed to build */
    uint32_t src_id = src->id;
    uint32_t dst_id = dst->id;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    src = &g->nodes[src_id];
    dst = &g->nodes[dst_id];

    ext->base.opcode = OP_SHORTEST_PATH;
    ext->base.arity = 2;
    ext->base.in_id[0] = src->id;
    ext->base.in_id[1] = dst->id;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = max_depth;
    ext->graph.rel = rel;
    ext->graph.direction = 0;  /* forward by default */
    ext->graph.min_depth = 0;
    ext->graph.max_depth = max_depth;
    ext->graph.path_tracking = 0;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

/* --------------------------------------------------------------------------
 * Graph algorithm builders
 * -------------------------------------------------------------------------- */

ray_op_t* ray_pagerank(ray_graph_t* g, ray_rel_t* rel,
                      uint16_t max_iter, double damping) {
    if (!g || !rel) return NULL;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    ext->base.opcode   = OP_PAGERANK;
    ext->base.arity    = 0;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = (uint32_t)rel->fwd.n_nodes;
    ext->graph.rel      = rel;
    ext->graph.max_iter  = max_iter;
    ext->graph.damping   = damping;
    ext->graph.direction = 0;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_connected_comp(ray_graph_t* g, ray_rel_t* rel) {
    if (!g || !rel) return NULL;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    ext->base.opcode   = OP_CONNECTED_COMP;
    ext->base.arity    = 0;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = (uint32_t)rel->fwd.n_nodes;
    ext->graph.rel     = rel;
    ext->graph.direction = 2;  /* both directions for undirected */

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_dijkstra(ray_graph_t* g, ray_op_t* src, ray_op_t* dst,
                      ray_rel_t* rel, const char* weight_col,
                      uint8_t max_depth) {
    if (!g || !src || !rel || !weight_col) return NULL;

    uint32_t src_id = src->id;
    uint32_t dst_id = dst ? dst->id : 0;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    src = &g->nodes[src_id];
    if (dst) dst = &g->nodes[dst_id];

    ext->base.opcode    = OP_DIJKSTRA;
    ext->base.arity     = dst ? 2 : 1;
    ext->base.in_id[0] = src->id;
    ext->base.in_id[1] = dst ? dst->id : RAY_OP_NONE;
    ext->base.out_type  = RAY_TABLE;
    ext->base.est_rows  = (uint32_t)rel->fwd.n_nodes;
    ext->graph.rel       = rel;
    ext->graph.direction = 0;
    ext->graph.max_depth = max_depth;
    ext->graph.weight_col_sym = ray_sym_intern(weight_col, (int64_t)strlen(weight_col));

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_louvain(ray_graph_t* g, ray_rel_t* rel, uint16_t max_iter) {
    if (!g || !rel) return NULL;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    ext->base.opcode   = OP_LOUVAIN;
    ext->base.arity    = 0;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = (uint32_t)rel->fwd.n_nodes;
    ext->graph.rel      = rel;
    ext->graph.max_iter  = max_iter > 0 ? max_iter : 100;
    ext->graph.direction = 2;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_degree_cent(ray_graph_t* g, ray_rel_t* rel) {
    if (!g || !rel) return NULL;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    ext->base.opcode   = OP_DEGREE_CENT;
    ext->base.arity    = 0;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = (uint32_t)rel->fwd.n_nodes;
    ext->graph.rel     = rel;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_topsort(ray_graph_t* g, ray_rel_t* rel) {
    if (!g || !rel) return NULL;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    ext->base.opcode   = OP_TOPSORT;
    ext->base.arity    = 0;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = (uint32_t)rel->fwd.n_nodes;
    ext->graph.rel     = rel;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_dfs(ray_graph_t* g, ray_op_t* src, ray_rel_t* rel, uint8_t max_depth) {
    if (!g || !src || !rel) return NULL;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    uint32_t src_id = src->id;
    src = &g->nodes[src_id];

    ext->base.opcode     = OP_DFS;
    ext->base.arity      = 1;
    ext->base.in_id[0]   = src->id;
    ext->base.out_type   = RAY_TABLE;
    ext->base.est_rows   = (uint32_t)rel->fwd.n_nodes;
    ext->graph.rel       = rel;
    ext->graph.direction = 0;
    ext->graph.max_depth = max_depth;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_wco_join(ray_graph_t* g,
                      ray_rel_t** rels, uint8_t n_rels,
                      uint8_t n_vars) {
    size_t extra = (size_t)n_rels * sizeof(ray_rel_t*);
    ray_op_ext_t* ext = graph_alloc_ext_node_ex(g, extra);
    if (!ext) return NULL;

    ext->base.opcode = OP_WCO_JOIN;
    ext->base.arity = 0;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = 1000;  /* rough estimate */

    /* Copy rels array into trailing bytes */
    ray_rel_t** trail = (ray_rel_t**)EXT_TRAIL(ext);
    if (n_rels > 0) memcpy(trail, rels, (size_t)n_rels * sizeof(ray_rel_t*));
    ext->wco.rels = (void**)trail;
    ext->wco.n_rels = n_rels;
    ext->wco.n_vars = n_vars;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_cluster_coeff(ray_graph_t* g, ray_rel_t* rel) {
    if (!g || !rel) return NULL;
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    ext->base.opcode   = OP_CLUSTER_COEFF;
    ext->base.arity    = 0;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = (uint32_t)rel->fwd.n_nodes;
    ext->graph.rel     = rel;
    ext->graph.direction = 2;
    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_random_walk(ray_graph_t* g, ray_op_t* src, ray_rel_t* rel,
                        uint16_t walk_length) {
    if (!g || !src || !rel) return NULL;
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    uint32_t src_id = src->id;
    src = &g->nodes[src_id];
    ext->base.opcode    = OP_RANDOM_WALK;
    ext->base.arity     = 1;
    ext->base.in_id[0] = src->id;
    ext->base.out_type  = RAY_TABLE;
    ext->base.est_rows  = walk_length + 1;
    ext->graph.rel      = rel;
    ext->graph.max_iter = walk_length;
    ext->graph.direction = 0;
    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_astar(ray_graph_t* g, ray_op_t* src, ray_op_t* dst,
                  ray_rel_t* rel, const char* weight_col,
                  const char* lat_col, const char* lon_col,
                  ray_t* node_props, uint8_t max_depth) {
    if (!g || !src || !dst || !rel || !weight_col || !lat_col || !lon_col || !node_props)
        return NULL;

    uint32_t src_id = src->id;
    uint32_t dst_id = dst->id;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    src = &g->nodes[src_id];
    dst = &g->nodes[dst_id];

    ext->base.opcode    = OP_ASTAR;
    ext->base.arity     = 2;
    ext->base.in_id[0] = src->id;
    ext->base.in_id[1] = dst->id;
    ext->base.out_type  = RAY_TABLE;
    ext->base.est_rows  = (uint32_t)rel->fwd.n_nodes;
    ext->graph.rel       = rel;
    ext->graph.direction = 0;
    ext->graph.max_depth = max_depth;
    ext->graph.weight_col_sym = ray_sym_intern(weight_col, (int64_t)strlen(weight_col));
    ext->graph.coord_col_syms[0] = ray_sym_intern(lat_col, (int64_t)strlen(lat_col));
    ext->graph.coord_col_syms[1] = ray_sym_intern(lon_col, (int64_t)strlen(lon_col));
    ext->graph.node_props = node_props;
    ray_retain(node_props);

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_k_shortest(ray_graph_t* g, ray_op_t* src, ray_op_t* dst,
                       ray_rel_t* rel, const char* weight_col, uint16_t k) {
    if (!g || !src || !dst || !rel || !weight_col || k == 0) return NULL;

    uint32_t src_id = src->id;
    uint32_t dst_id = dst->id;

    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;

    src = &g->nodes[src_id];
    dst = &g->nodes[dst_id];

    ext->base.opcode    = OP_K_SHORTEST;
    ext->base.arity     = 2;
    ext->base.in_id[0] = src->id;
    ext->base.in_id[1] = dst->id;
    ext->base.out_type  = RAY_TABLE;
    ext->base.est_rows  = (uint32_t)(k * rel->fwd.n_nodes);
    ext->graph.rel       = rel;
    ext->graph.direction = 0;
    ext->graph.max_iter  = k;
    ext->graph.weight_col_sym = ray_sym_intern(weight_col, (int64_t)strlen(weight_col));

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_betweenness(ray_graph_t* g, ray_rel_t* rel, uint16_t sample_size) {
    if (!g || !rel) return NULL;
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    ext->base.opcode   = OP_BETWEENNESS;
    ext->base.arity    = 0;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = (uint32_t)rel->fwd.n_nodes;
    ext->graph.rel       = rel;
    ext->graph.direction = 2;  /* undirected BFS */
    ext->graph.max_iter  = sample_size;  /* 0 = exact */
    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_closeness(ray_graph_t* g, ray_rel_t* rel, uint16_t sample_size) {
    if (!g || !rel) return NULL;
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    ext->base.opcode   = OP_CLOSENESS;
    ext->base.arity    = 0;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = (uint32_t)rel->fwd.n_nodes;
    ext->graph.rel       = rel;
    ext->graph.direction = 2;  /* undirected BFS */
    ext->graph.max_iter  = sample_size;  /* 0 = exact */
    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_mst(ray_graph_t* g, ray_rel_t* rel, const char* weight_col) {
    if (!g || !rel || !weight_col) return NULL;
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    ext->base.opcode   = OP_MST;
    ext->base.arity    = 0;
    ext->base.out_type = RAY_TABLE;
    ext->base.est_rows = (uint32_t)(rel->fwd.n_nodes > 0 ? rel->fwd.n_nodes - 1 : 0);
    ext->graph.rel     = rel;
    ext->graph.direction = 2;
    ext->graph.weight_col_sym = ray_sym_intern(weight_col, (int64_t)strlen(weight_col));
    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_ann_rerank(ray_graph_t* g, ray_op_t* src,
                         ray_hnsw_t* idx, const float* query_vec,
                         int32_t dim, int64_t k, int32_t ef_search) {
    if (!g || !src || !idx || !query_vec || dim <= 0 || k <= 0) return NULL;

    uint32_t src_id = src->id;
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    src = &g->nodes[src_id];

    ext->base.opcode     = OP_ANN_RERANK;
    ext->base.arity      = 1;
    ext->base.in_id[0]   = src->id;
    ext->base.out_type   = RAY_TABLE;
    ext->base.est_rows   = (uint32_t)k;
    ext->rerank.hnsw_idx  = idx;
    ext->rerank.col_sym   = 0;
    ext->rerank.query_vec = (float*)query_vec;
    ext->rerank.dim       = dim;
    ext->rerank.metric    = idx ? idx->metric : RAY_HNSW_COSINE;
    ext->rerank.k         = k;
    ext->rerank.ef_search = ef_search > 0 ? ef_search : HNSW_DEFAULT_EF_S;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

static ray_op_t* knn_rerank(ray_graph_t* g, ray_op_t* src, int64_t col_sym,
                            const float* query_vec, int32_t dim, int64_t k, ray_hnsw_metric_t metric,
                            const emb_query_t* prepared) {
    if (!g || !src || !query_vec || dim <= 0 || k <= 0 || col_sym <= 0) return NULL;

    uint32_t src_id = src->id;
    ray_op_ext_t* ext = graph_alloc_ext_node(g);
    if (!ext) return NULL;
    src = &g->nodes[src_id];

    ext->base.opcode     = OP_KNN_RERANK;
    ext->base.arity      = 1;
    ext->base.in_id[0]   = src->id;
    ext->base.out_type   = RAY_TABLE;
    ext->base.est_rows   = (uint32_t)k;
    ext->rerank.hnsw_idx  = NULL;
    ext->rerank.col_sym   = col_sym;
    ext->rerank.query_vec = (float*)query_vec;
    ext->rerank.prepared  = prepared;
    ext->rerank.dim       = dim;
    ext->rerank.metric    = (int32_t)metric;
    ext->rerank.k         = k;
    ext->rerank.ef_search = 0;

    g->nodes[ext->base.id] = ext->base;
    return &g->nodes[ext->base.id];
}

ray_op_t* ray_knn_rerank(ray_graph_t* g, ray_op_t* src,
                         int64_t col_sym, const float* query_vec,
                         int32_t dim, int64_t k, ray_hnsw_metric_t metric) {
    return knn_rerank(g, src, col_sym, query_vec, dim, k, metric, NULL);
}

ray_op_t* ray_knn_rerank_prepared(ray_graph_t* g, ray_op_t* src, int64_t col_sym,
                                  const emb_query_t* query, int64_t k, ray_hnsw_metric_t metric) {
    if (!query) return NULL;
    return knn_rerank(g, src, col_sym, query->f, query->dim, k, metric, query);
}

/* --------------------------------------------------------------------------
 * Lazy DAG handles
 *
 * A handle is single-use for one owner: ray_lazy_append extends it in place
 * and ray_lazy_materialize consumes its graph.  A handle with more than one
 * owner (rc > 1) stays readable for each (#1860): the first extension or
 * materialization runs its graph once and the handle keeps the result, or
 * the error, which every other owner reads again (lazy_settle, below).
 * -------------------------------------------------------------------------- */

ray_op_t* ray_graph_input_vec(ray_graph_t* g, ray_t* vec) {
    return ray_const_vec(g, vec);
}

ray_t* ray_lazy_wrap(ray_graph_t* g, ray_op_t* op) {
    ray_t* h = ray_alloc(0);
    if (!h) { ray_graph_free(g); return ray_error("oom", NULL); }
    h->type  = RAY_LAZY;
    h->attrs = 0;
    RAY_LAZY_GRAPH(h) = g;
    RAY_LAZY_OP(h)    = op;
    return h;
}

/* ---- Column-reference lazies ---- */

typedef struct { ray_t* tbl; int64_t sym; } lazy_colref_t;

ray_t* ray_lazy_colref(ray_t* tbl, int64_t sym) {
    ray_t* h = ray_alloc(sizeof(lazy_colref_t));
    if (!h) return ray_error("oom", NULL);
    h->type  = RAY_LAZY;
    h->attrs = RAY_LAZY_COLREF;
    RAY_LAZY_GRAPH(h) = NULL;
    RAY_LAZY_OP(h)    = NULL;
    lazy_colref_t* c = (lazy_colref_t*)ray_data(h);
    c->tbl = tbl;
    c->sym = sym;
    ray_retain(tbl);
    return h;
}

bool ray_lazy_colref_get(ray_t* lazy, ray_t** tbl, int64_t* sym) {
    if (!ray_is_lazy(lazy) || !(lazy->attrs & RAY_LAZY_COLREF)) return false;
    lazy_colref_t* c = (lazy_colref_t*)ray_data(lazy);
    if (!c->tbl) return false;
    *tbl = c->tbl;
    *sym = c->sym;
    return true;
}

ray_t* ray_lazy_promote(ray_t* lazy) {
    ray_t* tbl; int64_t sym;
    if (!ray_lazy_colref_get(lazy, &tbl, &sym)) return NULL;
    ray_t* nm = ray_sym_str(sym);                       /* borrowed */
    size_t nl = (nm && !RAY_IS_ERR(nm)) ? ray_str_len(nm) : 0;
    char nb[256];
    if (nl == 0 || nl >= sizeof nb || memchr(ray_str_ptr(nm), '\0', nl))
        return ray_error("domain", "lazy column: name not scannable");
    memcpy(nb, ray_str_ptr(nm), nl);
    nb[nl] = '\0';                                      /* ray_scan interns strlen(name) bytes */
    ray_graph_t* g = ray_graph_new_small(tbl);           /* retains tbl */
    if (!g) return ray_error("oom", NULL);
    ray_op_t* sc = ray_scan(g, nb);
    if (!sc) { ray_graph_free(g); return ray_error("oom", NULL); }
    lazy_colref_t* c = (lazy_colref_t*)ray_data(lazy);
    c->tbl = NULL;
    lazy->attrs &= (uint8_t)~RAY_LAZY_COLREF;
    RAY_LAZY_GRAPH(lazy) = g;
    RAY_LAZY_OP(lazy)    = sc;
    ray_release(tbl);                                   /* the graph holds its own */
    return NULL;
}

/* ---- Shared lazy handles ---- */

/* A graph lazy handle with more than one owner (rc > 1): a compiled
 * frame's slot and the scope frame its window binds both hold a
 * parameter's handle (#1860), and pool workers may each hold it (a pmap
 * over a collection that repeats it).  A handle is single-use: extended in
 * place or consumed by one owner, it would be a dead handle for the
 * others.  So it settles, once: its graph runs and the handle keeps the
 * result (GRAPH RAY_LAZY_G_SETTLED, OP holding the result, owned) or the
 * error (RAY_LAZY_G_FAILED, OP holding the error, owned).  A settled handle is only
 * read from then on: every owner gets the result retained, or a copy of the
 * error, and an extension goes to a fresh handle over the result.
 *
 * Settling is claimed with one compare-and-swap of the GRAPH slot to
 * RAY_LAZY_G_SETTLING (not attrs or rc: ray_retain reads those on any
 * thread without atomics).  An owner that loses waits, yielding, until the
 * winner publishes SETTLED or FAILED with a release store; the winner
 * leaves SETTLING on every path.  The winner's graph never waits on the
 * pool: a dispatch made while another is in flight (a pmap task) runs its
 * tasks on the calling thread (pool_dispatch_at), so owners waiting on
 * other workers cannot hold it up.  A single-owner handle never comes
 * here: the fused path is unchanged. */
static ray_t* lazy_error_copy(ray_t* e) {
    const char* m = ray_err_msg(e);
    return m ? ray_error(ray_err_code(e), "%s", m) : ray_error(ray_err_code(e), NULL);
}

/* Settle `lazy` (or find it settled).  NULL, with the result retained in
 * `*out`; or an owned error: the value's own (a copy for each owner). */
static ray_t* lazy_settle(ray_t* lazy, ray_t** out) {
    ray_t* ctbl; int64_t csym;
    if (ray_lazy_colref_get(lazy, &ctbl, &csym)) {
        /* a column reference reads its table: no state to settle */
        ray_t* r = ray_table_col_value(ctbl, csym);
        if (!r || RAY_IS_ERR(r)) return r ? r : ray_error("oom", NULL);
        *out = r;
        return NULL;
    }
    ray_graph_t** slot = &RAY_LAZY_GRAPH(lazy);
    ray_graph_t* g = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    uint32_t spins = 0;
    for (;;) {
        if (g == RAY_LAZY_G_SETTLED) {
            ray_t* r = (ray_t*)RAY_LAZY_OP(lazy);
            ray_retain(r);
            *out = r;
            return NULL;
        }
        if (g == RAY_LAZY_G_FAILED) return lazy_error_copy((ray_t*)RAY_LAZY_OP(lazy));
        if (g == RAY_LAZY_G_SETTLING) {
            RAY_CPU_RELAX();
            if (++spins % 1024 == 0) sched_yield();
            g = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
            continue;
        }
        if (__atomic_compare_exchange_n(slot, &g, RAY_LAZY_G_SETTLING, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            break;
    }
    ray_op_t* op = RAY_LAZY_OP(lazy);
    ray_t* r;
    if (!g || !op) r = ray_error("domain", "lazy handle already materialized");
    else {
        op = ray_optimize(g, op);
        r = ray_execute(g, op);
        ray_graph_free(g);
    }
    if (!r) r = ray_error("oom", NULL);
    bool ok = !RAY_IS_ERR(r);
    RAY_LAZY_OP(lazy) = (ray_op_t*)(ok ? r : lazy_error_copy(r));
    __atomic_store_n(slot, ok ? RAY_LAZY_G_SETTLED : RAY_LAZY_G_FAILED, __ATOMIC_RELEASE);
    if (!ok) return r;
    ray_retain(r);                                /* the handle keeps one */
    *out = r;
    return NULL;
}

/* Whether `lazy` must settle before it is read or extended: shared, or
 * settled already. */
static inline bool lazy_needs_settle(ray_t* lazy) {
    return __atomic_load_n(&lazy->rc, __ATOMIC_RELAXED) > 1 ||
           RAY_LAZY_G_STATE(__atomic_load_n(&RAY_LAZY_GRAPH(lazy), __ATOMIC_ACQUIRE));
}

/* A fresh single-owner handle over the settled value of `lazy`: owned, or
 * the error. */
static ray_t* lazy_fresh(ray_t* lazy) {
    ray_t* r = NULL;
    ray_t* err = lazy_settle(lazy, &r);
    if (err) return err;
    ray_graph_t* g = ray_graph_new_small(NULL);
    ray_op_t* c = !g ? NULL : r->type == RAY_TABLE ? ray_const_table(g, r)
                : ray_is_atom(r) ? ray_const_atom(g, r) : ray_const_vec(g, r);
    if (c && ray_is_vec(r)) ray_op_note_run_type(c, r->type);   /* #2064 */
    ray_release(r);
    if (!c) { if (g) ray_graph_free(g); return ray_error("oom", NULL); }
    return ray_lazy_wrap(g, c);                   /* frees g on failure */
}

ray_t* ray_lazy_own(ray_t* lazy) {
    if (!lazy_needs_settle(lazy)) {
        ray_t* perr = ray_lazy_promote(lazy);    /* one owner: in place */
        return perr ? perr : lazy;
    }
    return lazy_fresh(lazy);
}

/* ray_lazy_append for a handle that must settle: the call extends a fresh
 * handle over the value.  The result is the fresh handle, owned. */
static ray_t* lazy_append_shared(ray_t* lazy, uint16_t opcode, bool param, int64_t p) {
    ray_t* h = lazy_fresh(lazy);
    if (!h || RAY_IS_ERR(h)) return h ? h : ray_error("oom", NULL);
    ray_t* res = param ? ray_lazy_append_param(h, opcode, p) : ray_lazy_append(h, opcode);
    ray_release(h);                               /* the append retained it for its caller */
    return res;
}

/* The type `prev`'s value has when it runs, if known without running it,
 * else 0 (#2064), from what is recorded on it (OP_RUN_TYPE).  A step
 * appended here records its type, worked out from the type of the value
 * it extends; a shared value that settles records the type of the vector
 * it settles to; and a time-series builtin called on a vector
 * records that vector's type on the step it starts, whose own type is
 * worked out here.  A step's type is ray_ts_result_type of its opcode and
 * its input's type, made of what the runs themselves allocate with, so an
 * append reads one recorded byte and makes one or two lookups, however
 * long the chain.  Any other value is unknown.  An empty vector is
 * known: no run's type depends on the length (#2067). */
static inline __attribute__((always_inline)) int8_t lazy_value_type(ray_op_t* prev) {
    if (!(prev->flags & OP_FLAG_RUN_TYPE)) return 0;
    int8_t v = OP_RUN_TYPE(prev);
    return v > 0 ? v : ray_ts_result_type_memo(prev->opcode, (int8_t)-v);   /* a call's step */
}

/* Whether sum, avg or prod (`op`) admits element type `t`: their own
 * admission, agg_type_admitted, with the opcode constant so it folds. */
static inline __attribute__((always_inline)) bool lazy_agg_admits(uint16_t op, int8_t t) {
    switch (op) {
    case OP_SUM:  return agg_type_admitted(OP_SUM, t);
    case OP_AVG:  return agg_type_admitted(OP_AVG, t);
    default:      return agg_type_admitted(OP_PROD, t);
    }
}

_Static_assert(OP_SUM < OP_LAG && OP_PROD < OP_LAG && OP_AVG < OP_LAG,
               "lazy_append_refusal tells a reduction from a step by opcode order");

/* The error appending `opcode` to `prev` raises at once, as the call on
 * the value `prev` gives would (#2064), or NULL when the value's type is
 * unknown (lazy_value_type) or accepted.  `opcode` is a time-series step
 * other than mcount, or sum, prod or avg; the appends flag those in their
 * opcode switch.  *rt is the type the appended step gives, 0 unknown. */
static inline __attribute__((always_inline)) ray_t* lazy_append_refusal(ray_op_t* prev, uint16_t opcode, int8_t* rt) {
    int8_t t = lazy_value_type(prev);
    if (!t) return NULL;
    if (opcode < OP_LAG)                          /* sum, avg or prod */
        return __builtin_expect(lazy_agg_admits(opcode, t), 1) ? NULL : agg_input_error(opcode, t);
    int8_t r = ray_ts_result_type_memo(opcode, t);
    if (__builtin_expect(r == 0, 0)) return ray_ts_input_error(opcode, t);
    *rt = r;
    return NULL;
}

/* The error for a handle with no plan: what building it failed with, which
 * its graph holds, or that it has been read. */
static ray_t* lazy_unbuilt(ray_graph_t* g) {
    ray_t* err = g ? g->compile_err : NULL;
    if (g) g->compile_err = NULL;
    return err ? err : ray_error("domain", "lazy handle already materialized");
}

ray_t* ray_lazy_append(ray_t* lazy, uint16_t opcode) {
    if (__builtin_expect(lazy_needs_settle(lazy), 0)) return lazy_append_shared(lazy, opcode, false, 0);
    ray_t* perr = ray_lazy_promote(lazy);
    if (perr) return perr;
    ray_graph_t* g    = RAY_LAZY_GRAPH(lazy);
    ray_op_t*    prev = RAY_LAZY_OP(lazy);
    if (!g || !prev)
        return lazy_unbuilt(g);

    /* Determine output type based on opcode; `check` marks the opcodes
     * lazy_append_refusal checks. */
    int8_t out_type;
    bool check = true;
    switch (opcode) {
        case OP_COUNT:
        case OP_COUNT_DISTINCT:
            out_type = RAY_I64; check = false; break;
        case OP_ALL:
        case OP_ANY:
            out_type = RAY_BOOL; check = false; break;
        case OP_AVG:
            out_type = RAY_F64; break;
        case OP_STDDEV:
        case OP_STDDEV_POP:
        case OP_VAR:
        case OP_VAR_POP:
        case OP_VAR_K:
        case OP_VAR_D:
            out_type = RAY_F64; check = false; break;
        case OP_SUM:
        case OP_PROD:
            out_type = (prev->out_type == RAY_F64) ? RAY_F64 : RAY_I64; break;
        case OP_DISTINCT:                         /* these preserve type */
        case OP_ASC:
        case OP_DESC:
        case OP_REVERSE:
            out_type = prev->out_type; check = false; break;
        case OP_LAG:
        case OP_LEAD:
            out_type = prev->out_type; break;     /* shifts preserve type */
        case OP_DELTAS:
            out_type = deltas_out_type(prev->out_type); break;
        case OP_RATIOS:
            out_type = RAY_F64; break;
        case OP_FILLS:
            out_type = prev->out_type; break;
        case OP_SUMS:
        case OP_PRDS:
            out_type = (prev->out_type == RAY_F64 || prev->out_type == RAY_F32) ? RAY_F64 : RAY_I64;
            break;
        case OP_AVGS:
            out_type = RAY_F64; break;
        case OP_MINS:
        case OP_MAXS:
            out_type = prev->out_type;
            break;
        case OP_DIFFER:
            out_type = RAY_BOOL; break;
        default:
            out_type = prev->out_type; check = false; break;
    }
    int8_t rt = 0;
    if (check) {
        ray_t* refused = lazy_append_refusal(prev, opcode, &rt);
        if (refused) return refused;
    }

    ray_op_t* op = make_unary(g, opcode, prev, out_type);
    if (!op) return ray_graph_take_err(g);
    if (rt > 0) ray_op_note_run_type(op, rt);
    RAY_LAZY_OP(lazy) = op;
    /* The VM's op_call1 always releases arg after calling fn(arg).  Since
     * ray_lazy_append returns the SAME lazy object it received, the caller
     * would see rc drop to 0 without this retain.  Retain here so the
     * caller's release brings rc back to the pre-call level. */
    ray_retain(lazy);
    return lazy;
}

ray_t* ray_lazy_append_param(ray_t* lazy, uint16_t opcode, int64_t param) {
    if (__builtin_expect(lazy_needs_settle(lazy), 0)) return lazy_append_shared(lazy, opcode, true, param);
    ray_t* perr = ray_lazy_promote(lazy);
    if (perr) return perr;
    ray_graph_t* g    = RAY_LAZY_GRAPH(lazy);
    ray_op_t*    prev = RAY_LAZY_OP(lazy);
    if (!g || !prev)
        return lazy_unbuilt(g);

    int8_t out_type;
    bool check = true;                            /* as in ray_lazy_append */
    switch (opcode) {
        case OP_MCOUNT:
            out_type = RAY_I64; check = false; break;
        case OP_MAVG:
        case OP_MVAR:
        case OP_MDEV:
            out_type = RAY_F64; break;
        case OP_MSUM:
            out_type = (prev->out_type == RAY_F64 || prev->out_type == RAY_F32) ? RAY_F64 : RAY_I64;
            break;
        case OP_MMIN:
        case OP_MMAX:
            out_type = prev->out_type;
            break;
        default:
            out_type = prev->out_type; check = false; break;
    }
    int8_t rt = 0;
    if (check) {
        ray_t* refused = lazy_append_refusal(prev, opcode, &rt);
        if (refused) return refused;
    }

    ray_op_t* op = make_unary_param(g, opcode, prev, out_type, param);
    if (!op) return ray_graph_take_err(g);
    if (rt > 0) ray_op_note_run_type(op, rt);
    RAY_LAZY_OP(lazy) = op;
    ray_retain(lazy);
    return lazy;
}

static bool lazy_op_is_vec_like(uint16_t opc) {
    /* Sort, reverse and distinct can return atoms, so validate their results. */
    switch (opc) {
        case OP_SCAN:
        case OP_LAG:
        case OP_LEAD:
        case OP_DELTAS:
        case OP_RATIOS:
        case OP_FILLS:
        case OP_SUMS:
        case OP_AVGS:
        case OP_MINS:
        case OP_MAXS:
        case OP_PRDS:
        case OP_DIFFER:
        case OP_MSUM:
        case OP_MAVG:
        case OP_MMIN:
        case OP_MMAX:
        case OP_MCOUNT:
        case OP_MVAR:
        case OP_MDEV:
            return true;
        default:
            return false;
    }
}

ray_t* ray_lazy_shift_zero(ray_t* lazy, const char* name) {
    if (lazy->attrs & RAY_LAZY_COLREF) {
        ray_retain(lazy);
        return lazy;
    }
    ray_graph_t* g = __atomic_load_n(&RAY_LAZY_GRAPH(lazy), __ATOMIC_ACQUIRE);
    if (g == RAY_LAZY_G_SETTLED) {
        ray_t* v = (ray_t*)RAY_LAZY_OP(lazy);
        if (v && (ray_is_vec(v) || v->type == RAY_LIST)) {
            ray_retain(lazy);
            return lazy;
        }
        return ray_error("type", "%s expects a vector input, got %s",
                         name, ray_type_name(v ? v->type : 0));
    }
    if (g == RAY_LAZY_G_FAILED)
        return lazy_error_copy((ray_t*)RAY_LAZY_OP(lazy));
    if (!lazy_needs_settle(lazy)) {
        ray_op_t* op = RAY_LAZY_OP(lazy);
        if (g && op && lazy_op_is_vec_like(op->opcode)) {
            ray_retain(lazy);
            return lazy;
        }
    }
    ray_retain(lazy);
    ray_t* v = ray_lazy_materialize(lazy);   /* consumes the ref */
    if (!v || RAY_IS_ERR(v))
        return v ? v : ray_error("type", "%s: a lazy argument answered no value", name);
    if (ray_is_vec(v) || v->type == RAY_LIST) return v;
    ray_t* err = ray_error("type", "%s expects a vector input, got %s", name, ray_type_name(v->type));
    ray_release(v);
    return err;
}

ray_t* ray_lazy_materialize(ray_t* val) {
    if (!ray_is_lazy(val)) return val;

    /* A column reference forces to what (at tbl 'col) returned eagerly. */
    ray_t* ctbl; int64_t csym;
    if (ray_lazy_colref_get(val, &ctbl, &csym)) {
        ray_t* r = ray_table_col_value(ctbl, csym);
        ray_release(val);
        return r;
    }

    if (__builtin_expect(lazy_needs_settle(val), 0)) {
        /* shared or settled: the settled value for this owner */
        ray_t* r = NULL;
        ray_t* err = lazy_settle(val, &r);
        ray_release(val);
        return err ? err : r;
    }

    ray_graph_t* g  = RAY_LAZY_GRAPH(val);
    ray_op_t*    op = RAY_LAZY_OP(val);
    if (!g || !op) {
        ray_t* err = lazy_unbuilt(g);
        if (g) ray_graph_free(g);
        RAY_LAZY_GRAPH(val) = NULL;
        RAY_LAZY_OP(val) = NULL;
        ray_release(val);
        return err;
    }

    /* Run the full optimizer pipeline before execution. ray_optimize
       may return a different root (e.g. predicate pushdown). */
    op = ray_optimize(g, op);

    ray_t* result = ray_execute(g, op);

    ray_graph_free(g);
    /* Clear graph pointer before releasing to prevent double-free in
     * ray_release_owned_refs */
    RAY_LAZY_GRAPH(val) = NULL;
    RAY_LAZY_OP(val) = NULL;
    ray_release(val);
    return result;
}
