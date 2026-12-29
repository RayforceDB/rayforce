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

#include <inttypes.h>
#include <stdatomic.h>
#include "ops/internal.h"
#include "ops/hash.h"
#include "ops/idxop.h"
#include "ops/rowsel.h"
#include "ops/colbind.h"  /* ray_graph_unbind_table */
#include "table/domain.h"   /* raw vocabulary snapshot for if_sym_side_t */
#include "core/pool.h"
#include "store/part.h"   /* ray_null_fill */
#include "lang/format.h"    /* ray_type_name (error context) */

/* Resolved string atom (borrowed) of a SYM-scalar broadcast input
 * (atom -RAY_SYM, or a 1-elem RAY_SYM_W{8,16,32,64} vec used as
 * scalar).  Atoms are runtime-domain by design; a vec scalar is
 * CELL-DATA and resolves through its own domain.  Hides the atom/vec
 * dispatch: ray_t->i64 aliases ray_t->len, so reading `v->i64` on a
 * vec silently yields `len` (= 1) instead of the element value —
 * always go through these helpers for a then_v/else_v that may be
 * either atom or 1-elem vec. */
static inline ray_t* sym_scalar_str(ray_t* v) {
    return ray_is_atom(v) ? ray_sym_str(v->i64) : ray_sym_vec_cell(v, 0);
}

/* A SYM id taken from `col`'s cells, re-expressed in the RUNTIME domain
 * (fresh SYM output vecs built here are runtime-domain).  Fast path: a
 * runtime-domain column's ids ARE runtime ids — raw copy.  Otherwise
 * ray_sym_domain_runtime_id: the LUT when built, else the cell's string
 * interned (pivot is sequential, so interning is safe here; mirrors
 * lang/internal.h sym_id_runtime). */
static inline int64_t sym_id_runtime(ray_t* col, int64_t id) {
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(col);
    if (dom == ray_sym_runtime_domain()) return id;
    return ray_sym_domain_runtime_id(dom, id);
}

static inline int64_t sym_cell_runtime_id(ray_t* v, int64_t i) {
    return sym_id_runtime(v, ray_read_sym(ray_data(v), i, v->type, v->attrs));
}

static inline int64_t sym_scalar_runtime_id(ray_t* v) {
    return ray_is_atom(v) ? v->i64 : sym_cell_runtime_id(v, 0);
}

static inline ray_t* str_vec_pool_obj(ray_t* v) {
    if (!v || v->type != RAY_STR) return NULL;
    ray_t* owner = (v->attrs & RAY_ATTR_SLICE) ? v->slice_parent : v;
    return owner ? owner->str_pool : NULL;
}

enum { IF_BRANCH_MAX_SCAN_SYMS = 64 };

typedef struct {
    int64_t syms[IF_BRANCH_MAX_SCAN_SYMS];
    int     n_syms;
} if_branch_plan_t;

static bool if_plan_add_sym(if_branch_plan_t* p, int64_t sym) {
    for (int i = 0; i < p->n_syms; i++)
        if (p->syms[i] == sym) return true;
    if (p->n_syms >= IF_BRANCH_MAX_SCAN_SYMS) return false;
    p->syms[p->n_syms++] = sym;
    return true;
}

static bool if_op_rowwise(uint16_t opc) {
    switch (opc) {
    case OP_SCAN: case OP_CONST:
    case OP_NEG: case OP_ABS: case OP_NOT: case OP_SQRT:
    case OP_LOG: case OP_EXP: case OP_CEIL: case OP_FLOOR: case OP_ROUND:
    case OP_SIN: case OP_ASIN: case OP_COS: case OP_ACOS:
    case OP_TAN: case OP_ATAN: case OP_RECIPROCAL: case OP_SIGNUM:
    case OP_ISNULL: case OP_CAST:
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_IDIV: case OP_MOD:
    case OP_POW:
    case OP_EQ: case OP_NE: case OP_LT: case OP_LE:
    case OP_GT: case OP_GE: case OP_AND: case OP_OR:
    case OP_MIN2: case OP_MAX2: case OP_IF:
    case OP_LIKE: case OP_ILIKE: case OP_UPPER: case OP_LOWER:
    case OP_STRLEN: case OP_SUBSTR: case OP_REPLACE: case OP_TRIM:
    case OP_CONCAT: case OP_STR_FIND:
    case OP_EXTRACT: case OP_DATE_TRUNC: case OP_TZ_SHIFT:
        return true;
    default:
        return false;
    }
}

static bool if_collect_branch(ray_graph_t* g, ray_op_t* op,
                              if_branch_plan_t* plan, uint64_t* visited) {
    if (!g || !op) return false;
    uint32_t nid = op->id;
    if (nid < g->node_count) {
        uint64_t bit = (uint64_t)1 << (nid & 63);
        uint64_t* word = &visited[nid >> 6];
        if (*word & bit) return true;
        *word |= bit;
    }

    uint16_t opc = op->opcode;
    if (opc == OP_CONST) {
        ray_op_ext_t* ext = find_ext(g, op->id);
        return ext && ext->literal && ray_is_atom(ext->literal);
    }
    if (opc == OP_SCAN) {
        ray_op_ext_t* ext = find_ext(g, op->id);
        if (!ext) return false;
        uint16_t stored_table_id = 0;
        memcpy(&stored_table_id, ext->base.pad, sizeof(uint16_t));
        if (stored_table_id != 0) return false;
        return if_plan_add_sym(plan, ext->sym);
    }
    if (!if_op_rowwise(opc)) return false;

    for (uint8_t i = 0; i < op->arity && i < 2; i++) {
        if (op->in_id[i] == RAY_OP_NONE) continue;
        if (!if_collect_branch(g, op_child(g, op, i), plan, visited))
            return false;
    }

    ray_op_ext_t* ext = find_ext(g, op->id);
    if ((opc == OP_IF || opc == OP_SUBSTR || opc == OP_REPLACE) && ext) {
        if (ext->third_in != RAY_OP_NONE &&
            !if_collect_branch(g, op_node(g, ext->third_in), plan, visited))
            return false;
    } else if (opc == OP_CONCAT && ext) {
        int n_args = (int)ext->sym;
        uint32_t* trail = (uint32_t*)((char*)(ext + 1));
        for (int i = 2; i < n_args; i++) {
            if (!if_collect_branch(g, op_node(g, trail[i - 2]), plan, visited))
                return false;
        }
    }
    return true;
}

static bool if_make_branch_plan(ray_graph_t* g, ray_op_t* root,
                                if_branch_plan_t* plan) {
    memset(plan, 0, sizeof(*plan));
    if (!g || !root || g->node_count == 0) return false;
    ray_t* hdr = NULL;
    size_t words = ((size_t)g->node_count + 63u) >> 6;
    uint64_t* visited = (uint64_t*)scratch_calloc(&hdr, words * sizeof(uint64_t));
    if (!visited) return false;
    bool ok = if_collect_branch(g, root, plan, visited);
    scratch_free(hdr);
    return ok;
}

/* The selected rows split by the condition into the ids the then arm runs
 * over and the ids the else arm runs over, in row order: a count per
 * morsel segment in parallel, a prefix sum over the segments, then the
 * segments written at their offsets in parallel.  The selection's segments
 * are morsel-aligned, as the pool's tasks are, so no segment straddles two
 * tasks.  Serially this was two passes over every row per `if` of a chain. */
typedef struct {
    const uint8_t*  cond;
    int64_t         nrows;
    const uint8_t*  sel_flg;      /* NULL: every row */
    const uint32_t* sel_offs;
    const uint16_t* sel_idx;
    uint32_t*       tcnt;         /* [n_segs] true rows of the segment */
    uint32_t*       fcnt;         /* [n_segs] false rows of the segment */
    const int64_t*  toff;         /* [n_segs] where the segment's true ids go */
    const int64_t*  foff;
    int64_t*        tids;
    int64_t*        fids;
    bool            fill;
} if_split_ctx_t;

static void if_split_fn(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    const if_split_ctx_t* c = (const if_split_ctx_t*)vctx;
    const uint8_t* cond = c->cond;
    int64_t seg0 = lo / RAY_MORSEL_ELEMS, seg1 = (hi + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS;
    for (int64_t seg = seg0; seg < seg1; seg++) {
        uint8_t f = c->sel_flg ? c->sel_flg[seg] : RAY_SEL_ALL;
        if (f == RAY_SEL_NONE) { if (!c->fill) { c->tcnt[seg] = 0; c->fcnt[seg] = 0; } continue; }
        int64_t base = seg * RAY_MORSEL_ELEMS;
        int64_t end = base + RAY_MORSEL_ELEMS;
        if (end > c->nrows) end = c->nrows;
        uint32_t t = 0, fl = 0;
        if (!c->fill) {
            if (f == RAY_SEL_ALL) {
                for (int64_t r = base; r < end; r++) t += cond[r] ? 1 : 0;
                fl = (uint32_t)(end - base) - t;
            } else {
                uint32_t off = c->sel_offs[seg], cnt = c->sel_offs[seg + 1] - off;
                for (uint32_t i = 0; i < cnt; i++) t += cond[base + c->sel_idx[off + i]] ? 1 : 0;
                fl = cnt - t;
            }
            c->tcnt[seg] = t; c->fcnt[seg] = fl;
            continue;
        }
        int64_t* tp = c->tids + c->toff[seg];
        int64_t* fp = c->fids + c->foff[seg];
        if (f == RAY_SEL_ALL) {
            for (int64_t r = base; r < end; r++) { if (cond[r]) *tp++ = r; else *fp++ = r; }
        } else {
            uint32_t off = c->sel_offs[seg], cnt = c->sel_offs[seg + 1] - off;
            for (uint32_t i = 0; i < cnt; i++) {
                int64_t r = base + c->sel_idx[off + i];
                if (cond[r]) *tp++ = r; else *fp++ = r;
            }
        }
    }
}

/* ids[0..*true_count) the rows the condition holds for, ids[*true_count..
 * selected) the others; false on OOM or a cancel (pool_cancelled).  `ids` holds `selected` entries. */
static bool if_split_ids(const uint8_t* cond, int64_t nrows, ray_t* outer_sel,
                         int64_t* ids, int64_t selected, int64_t* true_count) {
    int64_t n_segs = (nrows + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS;
    if (n_segs <= 0) { *true_count = 0; return true; }
    ray_t* hdr = NULL;
    char* mem = (char*)scratch_alloc(&hdr, (size_t)n_segs * (2 * sizeof(uint32_t) + 2 * sizeof(int64_t)));
    if (!mem) return false;
    int64_t*  toff = (int64_t*)mem;
    int64_t*  foff = toff + n_segs;
    uint32_t* tcnt = (uint32_t*)(foff + n_segs);
    uint32_t* fcnt = tcnt + n_segs;
    if_split_ctx_t c = { .cond = cond, .nrows = nrows, .tcnt = tcnt, .fcnt = fcnt,
                         .toff = toff, .foff = foff, .fill = false };
    if (outer_sel) {
        c.sel_flg  = ray_rowsel_flags(outer_sel);
        c.sel_offs = ray_rowsel_offsets(outer_sel);
        c.sel_idx  = ray_rowsel_idx(outer_sel);
    }
    ray_pool_t* pool = ray_pool_get();
    bool par = ray_pool_par_dispatch_ok(pool, nrows, RAY_PARALLEL_THRESHOLD);
    if (par) ray_pool_dispatch(pool, if_split_fn, &c, nrows);
    else     if_split_fn(&c, 0, 0, nrows);
    /* a cancelled dispatch left the counts of the tasks it skipped unwritten */
    if (pool_cancelled(pool)) { scratch_free(hdr); return false; }
    int64_t t = 0, fl = 0;
    for (int64_t seg = 0; seg < n_segs; seg++) {
        toff[seg] = t; foff[seg] = fl;
        t += tcnt[seg]; fl += fcnt[seg];
    }
    if (t + fl != selected) { scratch_free(hdr); return false; }
    *true_count = t;
    c.fill = true;
    c.tids = ids;
    c.fids = ids + t;
    if (par) ray_pool_dispatch(pool, if_split_fn, &c, nrows);
    else     if_split_fn(&c, 0, 0, nrows);
    scratch_free(hdr);
    return !pool_cancelled(pool);
}

static ray_t* if_eval_branch(ray_graph_t* g, ray_op_t* branch,
                             const if_branch_plan_t* plan,
                             int64_t* ids, int64_t count, int64_t nrows) {
    if (count <= 0) return NULL;
    ray_t* saved_table = g->table;
    ray_t* saved_sel = g->selection;
    ray_t* sub = NULL;
    ray_t* sel = NULL;

    if (plan->n_syms > 0 && count != nrows) {
        sel = ray_index_rowsel_from_ids(nrows, ids, count);
        if (!sel) return ray_error("oom", NULL);
        sub = sel_compact(g, saved_table, sel, plan->syms, plan->n_syms);
        ray_release(sel);
        if (!sub || RAY_IS_ERR(sub)) return sub ? sub : ray_error("oom", NULL);
    } else {
        sub = saved_table;
        ray_retain(sub);
    }

    g->table = sub;
    g->selection = NULL;
    /* The branch's shared nodes get a memo over the branch's rows; the
     * outer memo (values of the full table) is set aside meanwhile. */
    ray_exec_memo_save_t memo_save;
    ray_exec_memo_push(g, branch, &memo_save);
    /* ... seeded with the outer values' rows the arm runs over, so a shared
     * node (a lower-cased column every condition of a chain reads) is
     * computed once, not once per arm. */
    ray_exec_memo_seed(g, &memo_save, branch, saved_table, ids, count, nrows);
    ray_t* value = exec_node(g, branch);
    ray_exec_memo_pop(g, &memo_save);
    if (g->selection) {
        ray_release(g->selection);
        g->selection = NULL;
    }
    g->table = saved_table;
    g->selection = saved_sel;
    /* the branch bound the sub-table's columns on g: drop them with it */
    if (sub != saved_table) ray_graph_unbind_table(g, sub);
    ray_release(sub);
    return value;
}

static inline bool if_value_scalar(ray_t* v) {
    return ray_is_atom(v) || (v->type > 0 && v->len == 1);
}

static int64_t if_value_index(ray_t* v, int64_t* ids, int64_t j,
                              int64_t count, int64_t nrows) {
    if (if_value_scalar(v)) return 0;
    if (v->len == count) return j;
    if (v->len == nrows) return ids[j];
    return -1;
}

/* A double with no integer image — a NaN (the F64 null) or a magnitude past
 * the int64 range — must not be cast.  The cast is undefined, and where it
 * does not trap the result differs per target, so a null would narrow into a
 * different arbitrary number on each platform.  The integer null is the one
 * in-band value that means "no representable answer", so use it for both. */
static inline int64_t if_f64_to_i64(double x) {
    if (!(x >= -9223372036854775808.0 && x < 9223372036854775808.0))
        return NULL_I64;
    return (int64_t)x;
}

static int64_t if_atom_i64(ray_t* v) {
    switch (-v->type) {
    case RAY_I64: case RAY_TIMESTAMP: case RAY_TIMESPAN: return v->i64;
    case RAY_I32: case RAY_DATE: case RAY_TIME: return v->i32;
    case RAY_I16: return v->i16;
    case RAY_BOOL: case RAY_U8: return v->b8;
    case RAY_F64: case RAY_F32: return if_f64_to_i64(v->f64);
    default: return 0;
    }
}

/* A null atom stays null across the widths.  Converting the value instead —
 * an I64 sentinel read as a double — produces an ordinary huge number, so
 * `(if c f 0N)` over an F64 column wrote -9.22e18 where a null belongs. */
static double if_atom_f64(ray_t* v) {
    if (RAY_ATOM_IS_NULL(v)) return (double)NAN;
    return (v->type == -RAY_F64 || v->type == -RAY_F32)
         ? v->f64 : (double)if_atom_i64(v);
}

/* Does this branch value contribute a null to the output?  A vector says so
 * with its attr; an atom says so by BEING the sentinel, and nothing sets the
 * attr for it — so `(if x d 0Nd)` wrote the sentinel and then rendered it as
 * an ordinary date, since the formatter reads the attr, not the value. */
static bool if_val_has_null(ray_t* v) {
    if (!v) return false;
    if (!ray_is_atom(v)) return (v->attrs & RAY_ATTR_HAS_NULLS) != 0;
    /* RAY_ATOM_IS_NULL answers for the atom's OWN type, which is the right
     * question: keying off out_type missed a null whose sentinel is a
     * different width from the promoted result, so `(if c f 0N)` over an F64
     * column wrote the I64 sentinel as a number with no null marked. */
    return RAY_ATOM_IS_NULL(v);
}

/* Whether the output of `op` may hold a null, from its sides' values.  The
 * else side's nulls do not reach the output of (if (nil? x) k x), the shape
 * a fill lowers to: x's null rows take k, and its other rows are not null.
 * An else side that is not a column arrives as its own rows' cells only,
 * flagged by what those hold, so only a scan of x's column is matched. */
static bool if_out_has_null(ray_graph_t* g, ray_op_t* op, ray_op_t* else_op,
                            ray_t* then_v, ray_t* else_v) {
    if (if_val_has_null(then_v)) return true;
    if (!if_val_has_null(else_v)) return false;
    ray_op_t* c = op_child(g, op, 0);
    if (!c || c->opcode != OP_ISNULL || !else_op) return true;
    ray_op_t* x = op_child(g, c, 0);
    if (!x) return true;
    if (x->opcode == OP_SCAN && else_op->opcode == OP_SCAN) {
        ray_op_ext_t* xe = find_ext(g, x->id);
        ray_op_ext_t* ee = find_ext(g, else_op->id);
        if (xe && ee && xe->sym == ee->sym) return false;
    }
    return true;
}

static int64_t if_vec_i64(ray_t* v, int64_t idx) {
    if (v->type == RAY_F64) return if_f64_to_i64(((double*)ray_data(v))[idx]);
    if (v->type == RAY_F32) return if_f64_to_i64((double)((float*)ray_data(v))[idx]);
    return read_col_i64(ray_data(v), idx, v->type, v->attrs);
}

/* An integer null widens to the F64 null, as `as 'F64` widens it: converting
 * the stored sentinel instead gives an ordinary huge number (#1279). */
static double if_vec_f64(ray_t* v, int64_t idx) {
    if (v->type == RAY_F64) return ((double*)ray_data(v))[idx];
    if (v->type == RAY_F32) return (double)((float*)ray_data(v))[idx];
    if (ray_vec_is_null(v, idx)) return (double)NAN;
    return (double)if_vec_i64(v, idx);
}

/* The null of an integer-celled output type, or 0 when it has none. */
static inline int64_t if_int_null(int8_t out_type) {
    switch (out_type) {
    case RAY_I64: case RAY_TIMESTAMP: case RAY_TIMESPAN: return NULL_I64;
    case RAY_I32: case RAY_DATE: case RAY_TIME: return NULL_I32;
    case RAY_I16: return NULL_I16;
    default: return 0;
    }
}

/* One cell widened or narrowed to an integer output: a null cell becomes the
 * output type's null.  Reading the stored sentinel instead keeps its own
 * width's value, so an I32 null in an I64 output was -2147483648 (#1279). */
static inline int64_t if_vec_int_as(ray_t* v, int64_t idx, int8_t out_type) {
    if (v->type != RAY_F64 && v->type != RAY_F32 &&
        ray_vec_may_have_nulls(v) && ray_vec_is_null(v, idx))
        return if_int_null(out_type);
    return if_vec_i64(v, idx);
}


static int64_t if_scalar_i64(ray_t* v) {
    return ray_is_atom(v) ? if_atom_i64(v) : if_vec_i64(v, 0);
}

static double if_scalar_f64(ray_t* v) {
    return ray_is_atom(v) ? if_atom_f64(v) : if_vec_f64(v, 0);
}

/* if_scalar_i64 for an integer output: a null atom (or one-cell null
 * vector) broadcasts the output type's null. */
static int64_t if_scalar_int_as(ray_t* v, int8_t out_type) {
    bool null = ray_is_atom(v) ? RAY_ATOM_IS_NULL(v)
              : (v->type != RAY_F64 && v->type != RAY_F32 &&
                 ray_vec_may_have_nulls(v) && ray_vec_is_null(v, 0));
    return null ? if_int_null(out_type) : if_scalar_i64(v);
}

static int8_t if_value_type(ray_t* v) {
    if (!v) return 0;
    if (ray_is_atom(v) && v->type == -RAY_STR) return RAY_SYM;
    int8_t t = ray_is_atom(v) ? (int8_t)(-(int)v->type) : v->type;
    return (t == RAY_F32) ? RAY_F64 : t;
}



/* The graph already promoted the two branch types into op->out_type, and that
 * is the answer — with one exception it cannot know statically.  A branch that
 * ends up supplying no rows never materialises its type, so an F64 demanded by
 * a float branch that never ran should not survive: the integer side keeps its
 * own width.  That is the whole of the narrowing this arm does, and it is why
 * (if (> v 0) v (sqrt s)) sums to 15 rather than 15.0 when every row is
 * positive.
 *
 * And only where the eager arm could not have handled the node at all — a STR
 * output, or a branch it cannot fill elementwise.  Where it could, it fills
 * every row from op->out_type and never narrows, so narrowing here would make
 * the same expression answer differently by worker count, which is the defect
 * being fixed.
 *
 * Anything beyond that was a second promotion ladder living beside the graph's,
 * and the two had drifted: it folded two matching temporal types down to their
 * integer storage, so the same expression answered TIMESTAMP or I64 depending
 * on which arm of exec_if ran. */
/* How wide a value of this type is as a hash/store key, for the widen-only
 * merge below.  Only the numeric ladder is ordered; anything else answers 0
 * and is never used to widen. */
static int if_type_rank(int8_t t) {
    switch (t) {
        case RAY_BOOL: return 1;
        case RAY_U8:   return 2;
        case RAY_I16:  return 3;
        case RAY_I32:  return 4;
        case RAY_I64:  return 5;
        case RAY_F64:  return 6;
        default:       return 0;
    }
}

/* The graph promoted the branch types into op->out_type, but it promoted the
 * declared types of the branch EXPRESSIONS, and arithmetic widens beyond
 * them: (* a a) over an I32 column is computed and stored as I64, and calling
 * the result I32 truncates every value.  So the declared type is a floor, not
 * an answer — whichever of it and the materialised values is wider wins.
 *
 * Narrowing is only ever right for a branch that supplied no rows, where the
 * type it would have contributed never materialised; even then it is limited
 * to nodes the eager arm could not have taken, since that arm fills from
 * op->out_type and never narrows, and the two answering differently by worker
 * count is the defect this is all about. */
static int8_t if_selected_type(ray_t* then_v, ray_t* else_v, int8_t declared,
                               bool eager_possible) {
    int8_t tt = if_value_type(then_v);
    int8_t et = if_value_type(else_v);

    /* Narrowing is for a branch that supplied no rows, and only where the
     * declared type came FROM that branch — otherwise it is not narrowing but
     * disagreeing with the eager arm.  Two shapes qualify:
     *
     *   a float branch that never ran, leaving integers that keep their own
     *   width — this is what makes (if (> v 0) v (sqrt s)) sum to 15 and not
     *   15.0;
     *
     *   a string branch that never ran, leaving a number that would otherwise
     *   be written into a string column and read back as empty.
     *
     * Two temporal branches do not qualify: their I64 comes from the pair, not
     * from either one, so narrowing to the survivor made a nested-if branch
     * answer DATE where the same expression with a bare column answered I64. */
    if (!eager_possible && (!then_v || !else_v)) {
        int8_t live = then_v ? tt : et;
        int lr = if_type_rank(live);
        bool float_branch_absent = declared == RAY_F64 &&
                                   lr && lr < if_type_rank(RAY_F64);
        bool string_branch_absent = (declared == RAY_STR || declared == RAY_SYM) &&
                                    lr > 0;
        if (float_branch_absent || string_branch_absent) return live;
    }

    int dr = if_type_rank(declared);
    if (dr) {
        int8_t widest = declared;
        int wr = dr;
        if (if_type_rank(tt) > wr) { widest = tt; wr = if_type_rank(tt); }
        if (if_type_rank(et) > wr) { widest = et; }
        return widest;
    }
    return declared;
}

static bool if_scatter_numeric(ray_t* result, ray_t* value, int64_t* ids,
                               int64_t count, int64_t nrows, int8_t out_type) {
    if (!value) return true;
    for (int64_t j = 0; j < count; j++) {
        int64_t src = if_value_index(value, ids, j, count, nrows);
        if (src < 0) return false;
        int64_t dst = ids[j];
        if (out_type == RAY_F64) {
            double x = ray_is_atom(value) ? if_atom_f64(value)
                     : if_vec_f64(value, src);
            ((double*)ray_data(result))[dst] = x;
        } else if (out_type == RAY_F32) {
            double x = ray_is_atom(value) ? if_atom_f64(value)
                     : if_vec_f64(value, src);
            ((float*)ray_data(result))[dst] = (float)x;
        } else if (out_type == RAY_I64 || out_type == RAY_TIMESTAMP ||
                   out_type == RAY_TIMESPAN) {
            int64_t x = ray_is_atom(value) ? if_scalar_int_as(value, out_type)
                      : if_vec_int_as(value, src, out_type);
            ((int64_t*)ray_data(result))[dst] = x;
        } else if (out_type == RAY_I32 || out_type == RAY_DATE || out_type == RAY_TIME) {
            int64_t x = ray_is_atom(value) ? if_scalar_int_as(value, out_type)
                      : if_vec_int_as(value, src, out_type);
            ((int32_t*)ray_data(result))[dst] = (int32_t)x;
        } else if (out_type == RAY_I16) {
            int64_t x = ray_is_atom(value) ? if_scalar_int_as(value, out_type)
                      : if_vec_int_as(value, src, out_type);
            ((int16_t*)ray_data(result))[dst] = (int16_t)x;
        } else {
            int64_t x = ray_is_atom(value) ? if_atom_i64(value) : if_vec_i64(value, src);
            ((uint8_t*)ray_data(result))[dst] = (uint8_t)x;
        }
    }
    return true;
}

static bool if_string_cell(ray_t* value, int64_t src,
                           const char** sp, size_t* sl) {
    if (value->type == -RAY_STR) {
        *sp = ray_str_ptr(value); *sl = ray_str_len(value); return true;
    }
    if (value->type == RAY_STR) {
        *sp = ray_str_vec_get(value, src, sl);
        if (!*sp) { *sp = ""; *sl = 0; }
        return true;
    }
    if (value->type == -RAY_SYM || RAY_IS_SYM(value->type)) {
        ray_t* s = ray_is_atom(value) ? sym_scalar_str(value)
                                      : ray_sym_vec_cell(value, src);
        *sp = s ? ray_str_ptr(s) : "";
        *sl = s ? ray_str_len(s) : 0;
        return true;
    }
    *sp = ""; *sl = 0;
    return true;
}

static ray_t* if_scatter_str(ray_t* result, ray_t* value, int64_t* ids,
                             int64_t count, int64_t nrows) {
    if (!value) return result;
    for (int64_t j = 0; j < count; j++) {
        int64_t src = if_value_index(value, ids, j, count, nrows);
        if (src < 0) { ray_release(result); return ray_error("length", "if: branch length mismatch"); }
        const char* sp = NULL;
        size_t sl = 0;
        if_string_cell(value, src, &sp, &sl);
        ray_t* next = ray_str_vec_set(result, ids[j], sp ? sp : "", sp ? sl : 0);
        if (!next || RAY_IS_ERR(next)) {
            ray_release(result);
            return next ? next : ray_error("oom", NULL);
        }
        result = next;
    }
    return result;
}

/* Descriptor scatter for the STR arm of the selected path.  A side is a
 * STR vector with one row per id (or as many rows as the table, indexed by
 * the id), or a broadcast scalar.  The result takes the side's 16-byte
 * descriptor at ids[j] instead of appending its bytes row by row: pooled
 * strings keep pointing into their pool when the rows keep most of it;
 * otherwise (two different pools, a pooled scalar, or a small share of a
 * big pool) the result gets a pool of exactly its own bytes.  Rows not in
 * either id list stay the null descriptor the caller
 * zeroed.  Returns NULL, the result untouched, for a side this cannot take
 * (a SYM branch, a length that is neither) — the caller then falls back to
 * the per-row scatter, which also reports the length error. */
typedef struct {
    ray_t*           v;
    int64_t*         ids;
    int64_t          n;
    bool             scalar;
    bool             full;     /* vector of nrows: row ids[j] */
    const ray_str_t* desc;
    const char*      bytes;    /* its pool's bytes (NULL when inline-only) */
    ray_t*           pool;
    const char*      sp;       /* scalar bytes */
    size_t           sl;
} if_str_side_t;

static bool if_str_side_init(ray_t* v, int64_t* ids, int64_t n, int64_t nrows,
                             if_str_side_t* s) {
    memset(s, 0, sizeof(*s));
    s->ids = ids; s->n = n;
    if (!v || n <= 0) return true;
    s->v = v;
    if (v->type == -RAY_STR) {
        s->scalar = true; s->sp = ray_str_ptr(v); s->sl = ray_str_len(v);
        return true;
    }
    if (v->type != RAY_STR) return false;
    if (v->len == 1) {
        s->scalar = true;
        s->sp = ray_str_vec_get(v, 0, &s->sl);
        if (!s->sp) { s->sp = ""; s->sl = 0; }
        return true;
    }
    if (v->len == n) s->full = false;
    else if (v->len == nrows) s->full = true;
    else return false;
    str_resolve(v, &s->desc, &s->bytes);
    s->pool = str_vec_pool_obj(v);
    if (s->pool && RAY_IS_ERR(s->pool)) return false;
    return true;
}

/* The side's descriptor for its j-th id. */
static inline ray_str_t if_str_side_desc(const if_str_side_t* s, int64_t j) {
    return s->full ? s->desc[s->ids[j]] : s->desc[j];
}

/* Bytes the side's pooled descriptors point at. */
static uint64_t if_str_side_pooled_bytes(const if_str_side_t* s) {
    if (!s->v || s->scalar) return 0;
    uint64_t sum = 0;
    for (int64_t j = 0; j < s->n; j++) {
        ray_str_t d = if_str_side_desc(s, j);
        if (!ray_str_is_inline(&d)) sum += d.len;
    }
    return sum;
}

/* Assign compact offsets to the side's pooled descriptors from *run. */
static void if_str_side_offsets(const if_str_side_t* s, uint32_t* newoff, uint64_t* run) {
    for (int64_t j = 0; j < s->n; j++) {
        ray_str_t d = if_str_side_desc(s, j);
        if (ray_str_is_inline(&d)) continue;
        newoff[j] = (uint32_t)*run;
        *run += d.len;
    }
}

typedef struct {
    const int64_t*   ids;
    const ray_str_t* src;
    bool             scalar;
    bool             full;
    ray_str_t        sd;       /* the scalar's descriptor */
    ray_str_t*       dst;
    /* compaction: pooled bytes move to dst_bytes at newoff[j] */
    const uint32_t*  newoff;
    const char*      src_bytes;
    char*            dst_bytes;
} if_str_scatter_ctx_t;

static void if_str_scatter_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    const if_str_scatter_ctx_t* c = (const if_str_scatter_ctx_t*)vctx;
    if (c->scalar) {
        for (int64_t j = start; j < end; j++) c->dst[c->ids[j]] = c->sd;
        return;
    }
    for (int64_t j = start; j < end; j++) {
        ray_str_t d = c->full ? c->src[c->ids[j]] : c->src[j];
        if (c->newoff && !ray_str_is_inline(&d)) {
            memcpy(c->dst_bytes + c->newoff[j], c->src_bytes + d.pool_off, d.len);
            d.pool_off = c->newoff[j];
        }
        c->dst[c->ids[j]] = d;
    }
}

static void if_str_scatter_side(const if_str_side_t* s, const uint32_t* newoff, char* dst_bytes,
                                uint32_t scalar_off, ray_str_t* dst) {
    if (!s->v) return;
    if_str_scatter_ctx_t c = {
        .ids = s->ids, .src = s->desc, .scalar = s->scalar, .full = s->full,
        .dst = dst, .newoff = newoff, .src_bytes = s->bytes, .dst_bytes = dst_bytes,
    };
    if (s->scalar) {
        memset(&c.sd, 0, sizeof(c.sd));
        c.sd.len = (uint32_t)s->sl;
        if (s->sl <= RAY_STR_INLINE_MAX) {
            if (s->sl) memcpy(c.sd.data, s->sp, s->sl);
        } else {
            memcpy(c.sd.prefix, s->sp, 4);
            c.sd.pool_off = scalar_off;
        }
    }
    ray_pool_t* pool = ray_pool_get();
    if (ray_pool_par_dispatch_ok(pool, s->n, RAY_PARALLEL_THRESHOLD))
        ray_pool_dispatch(pool, if_str_scatter_fn, &c, s->n);
    else
        if_str_scatter_fn(&c, 0, 0, s->n);
}

static ray_t* if_scatter_str_desc(ray_t* result,
                                  ray_t* then_v, int64_t* t_ids, int64_t t_n,
                                  ray_t* else_v, int64_t* e_ids, int64_t e_n,
                                  int64_t nrows) {
    if_str_side_t t, e;
    if (!if_str_side_init(then_v, t_ids, t_n, nrows, &t)) return NULL;
    if (!if_str_side_init(else_v, e_ids, e_n, nrows, &e)) return NULL;

    ray_t* pt = (t.v && !t.scalar) ? t.pool : NULL;
    ray_t* pe = (e.v && !e.scalar) ? e.pool : NULL;
    bool t_big = t.v && t.scalar && t.sl > RAY_STR_INLINE_MAX;
    bool e_big = e.v && e.scalar && e.sl > RAY_STR_INLINE_MAX;
    uint64_t t_ref = if_str_side_pooled_bytes(&t);
    uint64_t e_ref = if_str_side_pooled_bytes(&e);
    ray_str_t* dst = (ray_str_t*)ray_data(result);

    /* One pool (or none) behind both sides, and the rows keep most of it:
     * point into it as is. */
    bool one_pool = (pt == pe) || !pt || !pe;
    ray_t* shared = pt ? pt : pe;
    if (!t_big && !e_big && one_pool &&
        (!shared || !ray_str_view_should_compact(t_ref + e_ref, shared->len))) {
        if (shared) { ray_retain(shared); result->str_pool = shared; }
        if_str_scatter_side(&t, NULL, NULL, 0, dst);
        if_str_scatter_side(&e, NULL, NULL, 0, dst);
        return result;
    }

    /* Otherwise a pool of exactly the bytes the result points at: the two
     * sides' pooled rows one after the other, then the pooled scalars. */
    uint64_t total = t_ref + e_ref + (t_big ? (uint64_t)t.sl : 0) + (e_big ? (uint64_t)e.sl : 0);
    if (total > UINT32_MAX) return NULL;
    int64_t n_off = (t.v && !t.scalar ? t.n : 0) + (e.v && !e.scalar ? e.n : 0);
    ray_t* off_hdr = NULL;
    uint32_t* newoff = (uint32_t*)scratch_alloc(&off_hdr, (size_t)(n_off > 0 ? n_off : 1) * sizeof(uint32_t));
    if (!newoff) return NULL;
    uint32_t* t_off = (t.v && !t.scalar) ? newoff : NULL;
    uint32_t* e_off = (e.v && !e.scalar) ? newoff + (t.v && !t.scalar ? t.n : 0) : NULL;
    uint64_t run = 0;
    if (t_off) if_str_side_offsets(&t, t_off, &run);
    if (e_off) if_str_side_offsets(&e, e_off, &run);
    uint32_t ts_off = 0, es_off = 0;
    ray_t* np = ray_alloc(total > 0 ? (size_t)total : 1);
    if (!np || RAY_IS_ERR(np)) { scratch_free(off_hdr); return NULL; }
    np->type = RAY_U8;
    np->len  = (int64_t)total;
    char* dst_bytes = (char*)ray_data(np);
    if (t_big) { memcpy(dst_bytes + run, t.sp, t.sl); ts_off = (uint32_t)run; run += t.sl; }
    if (e_big) { memcpy(dst_bytes + run, e.sp, e.sl); es_off = (uint32_t)run; run += e.sl; }
    result->str_pool = np;
    if_str_scatter_side(&t, t_off, dst_bytes, ts_off, dst);
    if_str_scatter_side(&e, e_off, dst_bytes, es_off, dst);
    scratch_free(off_hdr);
    return result;
}

/* Runtime-id translation for one SYM branch of an `if`.
 *
 * A branch that scans a FILE-domain column used to go through the
 * domain's whole-vocabulary LUT (ray_sym_domain_runtime_lut): the first
 * request interns EVERY entry of the vocabulary into the global table —
 * tens of GB, permanently, for a 20M-entry column — even when the branch
 * touches a few of them.  This translator interns only the positions the
 * branch actually reads: `lut` starts at -1 and a slot is resolved (raw
 * file bytes when available, the domain atom otherwise) the first time
 * that position is met.  Resolution interns, so it runs on the calling
 * thread only: the serial scatter path resolves on the fly; the parallel
 * fill first walks the mask serially and resolves exactly the positions
 * the fill will read — a row's then-cell where the mask is set, its
 * else-cell where it is clear (if_sym_side_prepare) — and the fill then
 * reads only that side of each row through if_sym_side_lookup, which
 * never interns.  Runtime-domain, STR and scalar branches need no table. */
typedef struct {
    ray_t*                   v;
    struct ray_sym_domain_s* dom;      /* non-runtime domain, else NULL */
    int64_t                  dn;
    int32_t*                 lut;      /* dn slots, -1 = unresolved (ids fit: the table counts them in 32 bits) */
    ray_t*                   lut_hdr;
    ray_sym_domain_raw_t     raw;
    bool                     raw_ok;
    /* A text cell the runtime table refused: a NUL byte (sym.h) or OOM. */
    bool                     bad, bad_nul;
} if_sym_side_t;

/* n: the rows of v the side is read at (an arm read at the rows its
 * condition picks may be the whole column). */
static bool if_sym_side_init(if_sym_side_t* side, ray_t* v, int64_t n) {
    memset(side, 0, sizeof(*side));
    side->v = v;
    if (!v || ray_is_atom(v) || !RAY_IS_SYM(v->type)) return true;
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(v);
    if (!dom || dom == ray_sym_runtime_domain()) return true;
    int64_t dn = ray_sym_domain_count(dom);
    if (dn <= 0) return true;
    side->lut = (int32_t*)scratch_alloc(&side->lut_hdr, (size_t)dn * sizeof(int32_t));
    if (!side->lut) return false;
    memset(side->lut, 0xff, (size_t)dn * sizeof(int32_t));
    side->dom = dom;
    side->dn = dn;
    side->raw_ok = ray_sym_domain_raw_pin(dom, &side->raw);
    /* most of the rows read: the entries they name ahead */
    if (side->raw_ok && n >= v->len / 2) ray_sym_domain_raw_want_vec(&side->raw, v);
    else if (side->raw_ok) ray_sym_domain_raw_want(&side->raw, n);
    return true;
}

static void if_sym_side_free(if_sym_side_t* side) {
    if (side->raw_ok) ray_sym_domain_raw_unpin(side->dom);
    scratch_free(side->lut_hdr);
    side->lut = NULL;
    side->lut_hdr = NULL;
}

/* A text cell the runtime table refused: the fill writes 0 there and the
 * `if` answers if_sym_side_error once it is done.  Calling thread only. */
static void if_sym_side_fail(if_sym_side_t* side, const char* sp, size_t sl) {
    if (side->bad) return;
    side->bad = true;
    side->bad_nul = ray_sym_has_nul(sp, sl);
}

/* The error of a side a text cell of which the runtime table refused, else NULL. */
static ray_t* if_sym_side_error(const if_sym_side_t* side) {
    if (!side->bad) return NULL;
    return side->bad_nul ? ray_error("domain", RAY_SYM_NUL_MSG) : ray_error("oom", NULL);
}

/* Runtime id of the vocabulary position `pos`; interns on first use.
 * Calling thread only. */
static int64_t if_sym_side_resolve(if_sym_side_t* side, int64_t pos) {
    if (pos < 0 || pos >= side->dn) return -1;
    int64_t id = side->lut[pos];
    if (id >= 0) return id;
    const char* sp = NULL;
    size_t sl = 0;
    if (side->raw_ok && pos < side->raw.count) {
        sp = ray_sym_domain_raw_str(&side->raw, pos, &sl);
    } else {
        ray_t* s = ray_sym_domain_str(side->dom, pos);
        if (s) { sp = ray_str_ptr(s); sl = ray_str_len(s); }
    }
    id = ray_sym_intern_stored(sp ? sp : "", sp ? sl : 0);   /* the file's name as written */
    if (id >= 0 && id <= INT32_MAX) side->lut[pos] = (int32_t)id;
    return id;
}

/* Read-only lookup for pool workers: the position must have been
 * prepared; nothing is interned here.  An unprepared position (a bug in
 * the caller's prepare pass) maps to the empty symbol rather than
 * touching the table from a worker. */
static inline int64_t if_sym_side_lookup(const if_sym_side_t* side, int64_t pos) {
    if (pos < 0 || pos >= side->dn) return 0;
    int32_t id = side->lut[pos];
    return id >= 0 ? (int64_t)id : 0;
}

/* Pre-resolve the positions rows [0, len) read on this side under the
 * mask (`want` selects which mask value picks this side).  Serial. */
static void if_sym_side_prepare(if_sym_side_t* side, const uint8_t* cond,
                                int64_t len, uint8_t want) {
    if (!side->dom) return;
    const void* base = ray_data(side->v);
    for (int64_t i = 0; i < len; i++) {
        if ((cond[i] != 0) != (want != 0)) continue;
        int64_t pos = ray_read_sym(base, i, side->v->type, side->v->attrs);
        if (pos >= 0 && pos < side->dn && side->lut[pos] < 0)
            (void)if_sym_side_resolve(side, pos);
    }
}

/* Cell value as a runtime id.  A FILE-domain cell reads the side's table
 * (resolving on the calling thread when not prepared). */
static int64_t if_sym_cell_value(if_sym_side_t* side, int64_t src) {
    ray_t* value = side->v;
    if (value->type == -RAY_STR || value->type == RAY_STR) {
        size_t sl = 0;
        const char* sp = value->type == RAY_STR ? ray_str_vec_get(value, src, &sl)
                                                : ray_str_ptr(value);
        if (value->type == -RAY_STR) sl = ray_str_len(value);
        int64_t id = ray_sym_intern(sp ? sp : "", sp ? sl : 0);
        if (id < 0) { if_sym_side_fail(side, sp, sp ? sl : 0); return 0; }
        return id;
    }
    if (ray_is_atom(value)) return sym_scalar_runtime_id(value);
    if (!side->dom) return sym_cell_runtime_id(value, src);
    int64_t pos = ray_read_sym(ray_data(value), src, value->type, value->attrs);
    if (pos >= 0 && pos < side->dn && side->lut[pos] >= 0) return side->lut[pos];
    return if_sym_side_resolve(side, pos);
}

/* A scalar arm of a SYM `if` (an atom or a one-cell vector) as a runtime
 * id; a text the runtime table refuses sets *err (once) and answers 0. */
static int64_t if_sym_scalar_id(ray_t* v, ray_t** err) {
    if (v->type == -RAY_STR || v->type == RAY_STR) {
        size_t sl = 0;
        const char* sp = v->type == RAY_STR ? ray_str_vec_get(v, 0, &sl) : ray_str_ptr(v);
        if (v->type == -RAY_STR) sl = ray_str_len(v);
        int64_t id = ray_sym_intern(sp ? sp : "", sp ? sl : 0);
        if (id >= 0) return id;
        if (!*err) *err = ray_sym_intern_error(sp, sp ? sl : 0);
        return 0;
    }
    return sym_scalar_runtime_id(v);
}

static bool if_scatter_sym(ray_t* result, ray_t* value, int64_t* ids,
                           int64_t count, int64_t nrows, ray_t** err) {
    if (!value) return true;
    if_sym_side_t side;
    if (!if_sym_side_init(&side, value, count)) return false;
    int64_t* dst = (int64_t*)ray_data(result);
    bool ok = true;
    for (int64_t j = 0; j < count && ok; j++) {
        int64_t src = if_value_index(value, ids, j, count, nrows);
        if (src < 0) { ok = false; break; }
        dst[ids[j]] = if_sym_cell_value(&side, src);
        if (side.bad) { *err = if_sym_side_error(&side); ok = false; }
    }
    if_sym_side_free(&side);
    return ok;
}

static bool if_lazy_supported_type(int8_t out_type) {
    return out_type == RAY_F64 || out_type == RAY_I64 ||
           out_type == RAY_I32 || out_type == RAY_I16 ||
           out_type == RAY_BOOL || out_type == RAY_U8 ||
           out_type == RAY_TIMESTAMP || out_type == RAY_TIMESPAN ||
           out_type == RAY_TIME || out_type == RAY_DATE || out_type == RAY_STR ||
           out_type == RAY_SYM;
}

/* A branch that is just a column scan or a scalar constant costs nothing
 * to evaluate over ALL rows — for such branches the lazy selected path's
 * scaffolding (serial true-count + id-list build + per-branch gather +
 * scatter over nrows) strictly loses to the eager elementwise fill, which
 * is pool-parallel.  The selected path pays off only when a branch is an
 * EXPRESSION whose evaluation is worth restricting to its passing rows. */
static bool if_branch_trivial(ray_graph_t* g, ray_op_t* op) {
    if (!op) return false;
    if (op->opcode == OP_ALIAS || op->opcode == OP_MATERIALIZE)
        return if_branch_trivial(g, op_child(g, op, 0));
    if (op->opcode == OP_SCAN) return true;
    if (op->opcode == OP_CONST) {
        ray_op_ext_t* ext = find_ext(g, op->id);
        return ext && ext->literal && ray_is_atom(ext->literal);
    }
    return false;
}

/* A literal branch, under any alias. */
static bool if_branch_const(ray_graph_t* g, ray_op_t* op) {
    while (op && (op->opcode == OP_ALIAS || op->opcode == OP_MATERIALIZE))
        op = op_child(g, op, 0);
    return op && op->opcode == OP_CONST;
}

/* A branch that is cheap to evaluate over ALL rows and total (no row can
 * fail): scans, constants, substrings, string case/trim/length, add/sub/mul,
 * comparisons, and/or/not, and `if` over such — a descriptor-only STR
 * result then costs less than the selected path's compaction of the rows
 * for each branch (a serial gather of the branch's columns) plus its
 * scatter.  Searches (str-find, like, replace, concat) and everything else
 * are worth restricting to the rows that need them. */
static bool if_branch_cheap(ray_graph_t* g, ray_op_t* op, int depth) {
    if (!op || depth > 32) return false;
    switch (op->opcode) {
    case OP_ALIAS: case OP_MATERIALIZE:
        return if_branch_cheap(g, op_child(g, op, 0), depth + 1);
    case OP_SCAN: return true;
    case OP_CONST: {
        ray_op_ext_t* ext = find_ext(g, op->id);
        return ext && ext->literal && ray_is_atom(ext->literal);
    }
    case OP_SUBSTR: case OP_IF: {
        ray_op_ext_t* ext = find_ext(g, op->id);
        if (!ext || ext->third_in >= g->node_count) return false;
        for (int k = 0; k < op->arity && k < 2; k++)
            if (!if_branch_cheap(g, op_child(g, op, k), depth + 1)) return false;
        return if_branch_cheap(g, op_node(g, ext->third_in), depth + 1);
    }
    case OP_STRLEN: case OP_UPPER: case OP_LOWER: case OP_TRIM:
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_NEG: case OP_ABS:
    case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE:
    case OP_AND: case OP_OR: case OP_NOT: case OP_ISNULL:
        for (int k = 0; k < op->arity && k < 2; k++)
            if (!if_branch_cheap(g, op_child(g, op, k), depth + 1)) return false;
        return true;
    default:
        return false;
    }
}

/* Is a trivial branch of static type `bt` filled CORRECTLY by the eager
 * elementwise path for result type `out`?  Mixed numeric/string branch
 * combinations (e.g. `(if c n1 s2)` with I64 + STR) rely on the selected
 * path's per-value string conversion — keep those there. */
static bool if_type_eager_ok(int8_t bt, int8_t out) {
    int8_t b = bt < 0 ? (int8_t)-bt : bt;
    if (out == RAY_SYM)
        return b == RAY_SYM || bt == -RAY_STR;
    switch (b) {
        /* No RAY_F32: if_fill_range has no F32 fill case, so an F32 branch
         * must stay on the selected path (unreachable today — kept off the
         * whitelist so a future if_lazy_supported_type change cannot route
         * it to an unwritten result buffer). */
        case RAY_F64: case RAY_I64: case RAY_I32: case RAY_I16:
        case RAY_U8: case RAY_BOOL:
        case RAY_TIMESTAMP: case RAY_TIMESPAN: case RAY_TIME: case RAY_DATE:
        case RAY_GUID:
            return true;
        default: return false;
    }
}

/* Out of line: inlined into exec_if it cost the serial STR descriptor
 * build there about 5% (same instructions, its loops laid out worse). */
static bool if_one_row_taken_own(ray_graph_t* g, ray_op_t* op, ray_t* cond_v);
static __attribute__((noinline)) ray_t* exec_if_selected(ray_graph_t* g, ray_op_t* op, ray_t* cond_v) {
    if (!g || !g->table || !cond_v || cond_v->type != RAY_BOOL)
        return NULL;
    int64_t nrows = ray_table_nrows(g->table);
    if (cond_v->len != nrows) return NULL;
    /* over one row, a test of one value (a reduction, not a test per
     * row) takes one arm: the eager arm answers with the taken column in
     * its own type, as it does over more rows (#2536) */
    if (nrows == 1 && if_one_row_taken_own(g, op, cond_v)) return NULL;

    if (!if_lazy_supported_type(op->out_type)) return NULL;

    ray_op_t* then_op = op_child(g, op, 1);
    ray_op_ext_t* ext = find_ext(g, op->id);
    ray_op_t* else_op = ext ? op_node(g, ext->third_in) : NULL;
    if (!then_op || !else_op) return NULL;

    /* Both branches trivial AND type-safe for the eager fill → eager
     * (POOL-PARALLEL elementwise) wins over the serial id-scaffolding
     * here.  With a 0-worker pool (-c 1) the eager fill runs serially over
     * ALL rows, which loses to the selected path's touch-only-passing-rows
     * scheme only under a sparse selection (below). */
    /* Whether the eager arm is even a candidate for this node — not whether
     * it runs, which also depends on the pool.  Where it is, this arm must
     * answer exactly as it would, or the same expression gets two types
     * depending on the worker count.  Where it is not, this arm is the only
     * one there is and may report the type the rows actually have. */
    ray_t* outer_sel = g->selection;
    if (outer_sel) {
        ray_rowsel_t* sm = ray_rowsel_meta(outer_sel);
        if (!sm || sm->nrows != nrows) return NULL;
    }

    int64_t selected = outer_sel ? ray_rowsel_meta(outer_sel)->total_pass : nrows;
    if (selected < 0 || selected > nrows) return NULL;
    /* Under a sparse outer selection (a `where:` keeping a quarter of the
     * rows or fewer) the STR eager arm is a bad trade: it builds a
     * descriptor for every row of the table, and the filtered result then
     * keeps that whole intermediate — both parents' bytes — alive for its
     * few rows.  Touching only the selected rows costs less and holds only
     * their bytes.  Same threshold as the projection's pre-compaction. */
    bool sparse_sel = outer_sel && selected * 4 <= nrows;
    /* The SYM text build below writes a fresh pool for every row of the
     * table, which the filtered result then keeps: only worth it when the
     * selection keeps nearly every row. */
    bool near_full_sel = !outer_sel || selected * 10 >= nrows * 9;

    bool eager_possible = (op->out_type != RAY_STR &&
                           if_branch_trivial(g, then_op) &&
                           if_branch_trivial(g, else_op) &&
                           if_type_eager_ok(then_op->out_type, op->out_type) &&
                           if_type_eager_ok(else_op->out_type, op->out_type)) ||
                          /* two STR vector branches that are cheap and total:
                           * the eager arm picks descriptors over one pass */
                          (op->out_type == RAY_STR && !sparse_sel &&
                           then_op->out_type == RAY_STR && else_op->out_type == RAY_STR &&
                           if_branch_cheap(g, then_op, 0) && if_branch_cheap(g, else_op, 0)) ||
                          /* a SYM column or literal against a SYM or STR
                           * one, over enough rows to split: the eager arm
                           * resolves each row's text on the pool
                           * (if_str_text_build).  Below that the selected
                           * arm's per-row scatter costs less. */
                          (op->out_type == RAY_STR && near_full_sel && nrows >= RAY_PARALLEL_THRESHOLD &&
                           (then_op->out_type == RAY_SYM || else_op->out_type == RAY_SYM) &&
                           (then_op->out_type == RAY_SYM || then_op->out_type == RAY_STR) &&
                           (else_op->out_type == RAY_SYM || else_op->out_type == RAY_STR) &&
                           if_branch_trivial(g, then_op) && if_branch_trivial(g, else_op));
    /* Serially too unless the selection is sparse: the typed eager fill
     * costs about a nanosecond a row, this arm's compaction and scatter
     * several per selected row (#1181).  Not a STR result with a literal
     * side: the serial descriptor build for it loses to this arm. */
    {
        ray_pool_t* rp = ray_pool_get();
        bool serial_eager = !sparse_sel &&
            !(op->out_type == RAY_STR && (if_branch_const(g, then_op) || if_branch_const(g, else_op)));
        if (eager_possible && ((rp && rp->n_workers > 0) || serial_eager))
            return NULL;
    }

    if_branch_plan_t then_plan, else_plan;
    if (!if_make_branch_plan(g, then_op, &then_plan) ||
        !if_make_branch_plan(g, else_op, &else_plan))
        return NULL;

    uint8_t* cond = (uint8_t*)ray_data(cond_v);
    int64_t true_count = 0;
    ray_t* ids_hdr = NULL;
    int64_t* ids = NULL;
    if (selected > 0) {
        ids = (int64_t*)scratch_alloc(&ids_hdr, (size_t)selected * sizeof(int64_t));
        if (!ids) return ray_error("oom", NULL);
        if (!if_split_ids(cond, nrows, outer_sel, ids, selected, &true_count)) {
            scratch_free(ids_hdr);
            return ray_error(pool_cancelled(ray_pool_get()) ? "cancel" : "oom", NULL);
        }
    }
    int64_t false_count = selected - true_count;
    int64_t* true_ids = ids;
    int64_t* false_ids = ids ? ids + true_count : NULL;

    ray_t* then_v = if_eval_branch(g, then_op, &then_plan, true_ids, true_count, nrows);
    if (then_v && RAY_IS_ERR(then_v)) { scratch_free(ids_hdr); return then_v; }
    ray_t* else_v = if_eval_branch(g, else_op, &else_plan, false_ids, false_count, nrows);
    if (else_v && RAY_IS_ERR(else_v)) {
        if (then_v) ray_release(then_v);
        scratch_free(ids_hdr);
        return else_v;
    }

    int8_t out_type = if_selected_type(then_v, else_v, op->out_type, eager_possible);
    if (!if_lazy_supported_type(out_type)) {
        if (then_v) ray_release(then_v);
        if (else_v) ray_release(else_v);
        scratch_free(ids_hdr);
        return NULL;
    }

    ray_t* result = ray_vec_new(out_type, nrows);
    if (!result || RAY_IS_ERR(result)) {
        if (then_v) ray_release(then_v);
        if (else_v) ray_release(else_v);
        scratch_free(ids_hdr);
        return result;
    }
    result->len = nrows;
    if (if_out_has_null(g, op, else_op, then_v, else_v))
        result->attrs |= RAY_ATTR_HAS_NULLS;
    if (out_type == RAY_STR)
        memset(ray_data(result), 0, (size_t)nrows * sizeof(ray_str_t));
    else
        memset(ray_data(result), 0, (size_t)nrows * ray_sym_elem_size(out_type, result->attrs));

    bool ok = true;
    ray_t* sym_err = NULL;   /* a SYM cell the runtime table refused */
    if (out_type == RAY_STR) {
        ray_t* fast = if_scatter_str_desc(result, then_v, true_ids, true_count,
                                          else_v, false_ids, false_count, nrows);
        if (fast) {
            result = fast;
        } else {
            result = if_scatter_str(result, then_v, true_ids, true_count, nrows);
            if (result && !RAY_IS_ERR(result))
                result = if_scatter_str(result, else_v, false_ids, false_count, nrows);
        }
    } else if (out_type == RAY_SYM) {
        ok = if_scatter_sym(result, then_v, true_ids, true_count, nrows, &sym_err) &&
             if_scatter_sym(result, else_v, false_ids, false_count, nrows, &sym_err);
    } else {
        ok = if_scatter_numeric(result, then_v, true_ids, true_count, nrows, out_type) &&
             if_scatter_numeric(result, else_v, false_ids, false_count, nrows, out_type);
    }

    if (then_v) ray_release(then_v);
    if (else_v) ray_release(else_v);
    scratch_free(ids_hdr);

    if (!result || RAY_IS_ERR(result)) return result;
    if (!ok) {
        ray_release(result);
        return sym_err ? sym_err : ray_error("length", "if: branch length mismatch");
    }
    return result;
}

/* ============================================================================
 * OP_IF: ternary select  result[i] = cond[i] ? then[i] : else[i]
 * ============================================================================ */

/* Shared elementwise fill for the fixed-width OP_IF branches — one body
 * driven serially (0..len) or as a pool worker over disjoint ranges.
 * STR output stays in the serial append path (variable-width build).
 * SYM ranges are dispatch-safe only after the caller warms each side's
 * runtime-id LUT (sym.c frozen-table rule; mirrors window.c setup). */
typedef struct {
    const uint8_t* cond;
    ray_t*  then_v;
    ray_t*  else_v;
    bool    then_scalar;
    bool    else_scalar;
    double  t_f64, e_f64;     /* pre-resolved scalar broadcasts */
    int64_t t_i64, e_i64;
    void*   dst;
    int8_t  out_type;
    if_sym_side_t* t_side;    /* SYM output: per-side id translation */
    if_sym_side_t* e_side;
    bool    sides_prepared;   /* positions resolved up front: read-only fill (workers) */
} if_fill_ctx_t;

/* One SYM cell of a fill side as a runtime id: the selected side only. */
static inline int64_t if_fill_sym_cell(const if_fill_ctx_t* c, if_sym_side_t* side,
                                       int64_t i) {
    ray_t* v = side->v;
    if (c->sides_prepared && side->dom) {
        int64_t pos = ray_read_sym(ray_data(v), i, v->type, v->attrs);
        return if_sym_side_lookup(side, pos);
    }
    return if_sym_cell_value(side, i);
}

/* Both sides already stored as the output's cells (a vector of that width,
 * or a scalar): a typed select per row the compiler can vectorise, instead
 * of if_vec_i64/if_vec_f64's per-cell call and type switch, which cost
 * about three times the select (#1181).  Same cells as the generic loop. */
#define IF_FILL_SAME(T, TSC, ESC) do {                                        \
    T* dst_ = (T*)c->dst;                                                     \
    const T* tp_ = c->then_scalar ? NULL : (const T*)ray_data(c->then_v);     \
    const T* ep_ = c->else_scalar ? NULL : (const T*)ray_data(c->else_v);     \
    T ts_ = (T)(TSC), es_ = (T)(ESC);                                         \
    if (tp_ && ep_)                                                           \
        for (int64_t i = i0; i < i1; i++) dst_[i] = cond_p[i] ? tp_[i] : ep_[i]; \
    else if (tp_)                                                             \
        for (int64_t i = i0; i < i1; i++) dst_[i] = cond_p[i] ? tp_[i] : es_; \
    else if (ep_)                                                             \
        for (int64_t i = i0; i < i1; i++) dst_[i] = cond_p[i] ? ts_ : ep_[i]; \
    else                                                                      \
        for (int64_t i = i0; i < i1; i++) dst_[i] = cond_p[i] ? ts_ : es_;    \
} while (0)

static inline bool if_side_i64_cells(ray_t* v, bool scalar) {
    return scalar || v->type == RAY_I64 || v->type == RAY_TIMESTAMP || v->type == RAY_TIMESPAN;
}

static void if_fill_range(const if_fill_ctx_t* c, int64_t i0, int64_t i1) {
    const uint8_t* cond_p = c->cond;
    switch (c->out_type) {
    case RAY_F64: {
        if ((c->then_scalar || c->then_v->type == RAY_F64) &&
            (c->else_scalar || c->else_v->type == RAY_F64)) {
            IF_FILL_SAME(double, c->t_f64, c->e_f64);
            break;
        }
        /* An I64-cell side beside an F64 or scalar one: (double) of the raw
         * cell, except that the I64 null (shared by TIMESTAMP and TIMESPAN)
         * widens to the F64 null, as `as 'F64` does (#1279). */
        bool t_i = !c->then_scalar && if_side_i64_cells(c->then_v, false);
        bool e_i = !c->else_scalar && if_side_i64_cells(c->else_v, false);
        if ((t_i || c->then_scalar || c->then_v->type == RAY_F64) &&
            (e_i || c->else_scalar || c->else_v->type == RAY_F64)) {
            double* dst = (double*)c->dst;
            const void* tp = c->then_scalar ? NULL : ray_data(c->then_v);
            const void* ep = c->else_scalar ? NULL : ray_data(c->else_v);
            const int64_t* ti = (const int64_t*)tp;
            const int64_t* ei = (const int64_t*)ep;
            const double* tf = (const double*)tp;
            const double* ef = (const double*)ep;
            double ts = c->t_f64, es = c->e_f64;
#define IF_W(x) ((x) == NULL_I64 ? (double)NAN : (double)(x))
#define IF_FILL_LOOP(TX, EX) \
            for (int64_t i = i0; i < i1; i++) dst[i] = cond_p[i] ? (TX) : (EX)
            if (t_i && e_i)          IF_FILL_LOOP(IF_W(ti[i]), IF_W(ei[i]));
            else if (t_i && ep)      IF_FILL_LOOP(IF_W(ti[i]), ef[i]);
            else if (t_i)            IF_FILL_LOOP(IF_W(ti[i]), es);
            else if (tp)             IF_FILL_LOOP(tf[i], IF_W(ei[i]));
            else                     IF_FILL_LOOP(ts, IF_W(ei[i]));
#undef IF_FILL_LOOP
#undef IF_W
            break;
        }
        double* dst = (double*)c->dst;
        for (int64_t i = i0; i < i1; i++) {
            double tv = c->then_scalar ? c->t_f64 : if_vec_f64(c->then_v, i);
            double ev = c->else_scalar ? c->e_f64 : if_vec_f64(c->else_v, i);
            dst[i] = cond_p[i] ? tv : ev;
        }
        break; }
    case RAY_F32: {
        /* Two F32 arms (or an F32 arm beside a scalar) keep F32 cells (#1366):
         * there was no F32 lane, so the result was left as zeros. */
        if ((c->then_scalar || c->then_v->type == RAY_F32) &&
            (c->else_scalar || c->else_v->type == RAY_F32)) {
            IF_FILL_SAME(float, (float)c->t_f64, (float)c->e_f64);
            break;
        }
        float* dst = (float*)c->dst;
        for (int64_t i = i0; i < i1; i++) {
            double tv = c->then_scalar ? c->t_f64 : if_vec_f64(c->then_v, i);
            double ev = c->else_scalar ? c->e_f64 : if_vec_f64(c->else_v, i);
            dst[i] = (float)(cond_p[i] ? tv : ev);
        }
        break; }
    case RAY_I64: case RAY_TIMESTAMP: case RAY_TIMESPAN: {
        if (if_side_i64_cells(c->then_v, c->then_scalar) &&
            if_side_i64_cells(c->else_v, c->else_scalar)) {
            IF_FILL_SAME(int64_t, c->t_i64, c->e_i64);
            break;
        }
        int64_t* dst = (int64_t*)c->dst;
        for (int64_t i = i0; i < i1; i++) {
            int64_t tv = c->then_scalar ? c->t_i64 : if_vec_int_as(c->then_v, i, c->out_type);
            int64_t ev = c->else_scalar ? c->e_i64 : if_vec_int_as(c->else_v, i, c->out_type);
            dst[i] = cond_p[i] ? tv : ev;
        }
        break; }
    case RAY_SYM: {
        int64_t* dst = (int64_t*)c->dst;
        /* Only the chosen side is read: the prepare pass resolved exactly
         * these cells, and the other side's cell may be unresolved. */
        for (int64_t i = i0; i < i1; i++) {
            if (cond_p[i])
                dst[i] = c->then_scalar ? c->t_i64 : if_fill_sym_cell(c, c->t_side, i);
            else
                dst[i] = c->else_scalar ? c->e_i64 : if_fill_sym_cell(c, c->e_side, i);
        }
        break; }
    case RAY_I32: case RAY_TIME: case RAY_DATE: {
        if ((c->then_scalar || c->then_v->type == c->out_type) &&
            (c->else_scalar || c->else_v->type == c->out_type)) {
            IF_FILL_SAME(int32_t, c->t_i64, c->e_i64);
            break;
        }
        int32_t* dst = (int32_t*)c->dst;
        for (int64_t i = i0; i < i1; i++) {
            int32_t tv = c->then_scalar ? (int32_t)c->t_i64 : (int32_t)if_vec_int_as(c->then_v, i, c->out_type);
            int32_t ev = c->else_scalar ? (int32_t)c->e_i64 : (int32_t)if_vec_int_as(c->else_v, i, c->out_type);
            dst[i] = cond_p[i] ? tv : ev;
        }
        break; }
    case RAY_I16: {
        int16_t* dst = (int16_t*)c->dst;
        for (int64_t i = i0; i < i1; i++) {
            int16_t tv = c->then_scalar ? (int16_t)c->t_i64 : (int16_t)if_vec_int_as(c->then_v, i, c->out_type);
            int16_t ev = c->else_scalar ? (int16_t)c->e_i64 : (int16_t)if_vec_int_as(c->else_v, i, c->out_type);
            dst[i] = cond_p[i] ? tv : ev;
        }
        break; }
    case RAY_BOOL: case RAY_U8: {
        uint8_t* dst = (uint8_t*)c->dst;
        for (int64_t i = i0; i < i1; i++) {
            uint8_t tv = c->then_scalar ? (uint8_t)c->t_i64 : (uint8_t)if_vec_i64(c->then_v, i);
            uint8_t ev = c->else_scalar ? (uint8_t)c->e_i64 : (uint8_t)if_vec_i64(c->else_v, i);
            dst[i] = cond_p[i] ? tv : ev;
        }
        break; }
    case RAY_GUID: {
        /* 16-byte cells: copy the chosen side's cell.  A GUID atom keeps
         * its bytes in obj; a one-element vector is row 0. */
        uint8_t* dst = (uint8_t*)c->dst;
        const uint8_t* tb = ray_is_atom(c->then_v) ? (const uint8_t*)ray_data(c->then_v->obj)
                                                   : (const uint8_t*)ray_data(c->then_v);
        const uint8_t* eb = ray_is_atom(c->else_v) ? (const uint8_t*)ray_data(c->else_v->obj)
                                                   : (const uint8_t*)ray_data(c->else_v);
        for (int64_t i = i0; i < i1; i++) {
            const uint8_t* src = cond_p[i]
                ? tb + (c->then_scalar ? 0 : i) * 16
                : eb + (c->else_scalar ? 0 : i) * 16;
            memcpy(dst + i * 16, src, 16);
        }
        break; }
    default: break;
    }
}
#undef IF_FILL_SAME

static void if_fill_par_fn(void* ctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    if_fill_range((const if_fill_ctx_t*)ctx, start, end);
}

/* Descriptor fill for the STR arm of exec_if_eager: dst[r] is the chosen
 * side's descriptor; a pooled else-descriptor moves by e_shift when the two
 * pools were laid end to end.  Rows are independent; workers write disjoint
 * ranges. */
typedef struct {
    const uint8_t*   cond;
    const ray_str_t* t;
    const ray_str_t* e;
    ray_str_t*       dst;
    /* two pools: the chosen row's pooled bytes move to dst_bytes at newoff[r] */
    const uint32_t*  newoff;
    const char*      t_bytes;
    const char*      e_bytes;
    char*            dst_bytes;
} if_str_desc_ctx_t;

static void if_str_desc_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    const if_str_desc_ctx_t* c = (const if_str_desc_ctx_t*)vctx;
    for (int64_t r = start; r < end; r++) {
        ray_str_t d = c->cond[r] ? c->t[r] : c->e[r];
        if (c->newoff && !ray_str_is_inline(&d)) {
            const char* src = c->cond[r] ? c->t_bytes : c->e_bytes;
            memcpy(c->dst_bytes + c->newoff[r], src + d.pool_off, d.len);
            d.pool_off = c->newoff[r];
        }
        c->dst[r] = d;
    }
}

/* Truthiness of one cell of an `if` condition vector, the rule is_truthy
 * applies to an atom: null and zero are false, anything else is true. */
static uint8_t if_cond_cell(ray_t* c, int64_t i) {
    const void* d = ray_data(c);
    switch (c->type) {
    case RAY_BOOL: case RAY_U8:
        return ((const uint8_t*)d)[i] != 0;
    default: break;
    }
    if (ray_vec_is_null(c, i)) return 0;
    switch (c->type) {
    case RAY_I16:   return ((const int16_t*)d)[i] != 0;
    case RAY_I32: case RAY_DATE: case RAY_TIME:
                    return ((const int32_t*)d)[i] != 0;
    case RAY_I64: case RAY_TIMESTAMP:
                    return ((const int64_t*)d)[i] != 0;
    case RAY_F32: { float f = ((const float*)d)[i]; return f != 0.0f && f == f; }
    case RAY_F64: { double f = ((const double*)d)[i]; return f != 0.0 && f == f; }
    default:        return 0;   /* refused by if_cond_type_ok first */
    }
}

/* Truthiness of an atom condition: is_truthy's rule (lang/internal.h, which
 * this file cannot include), kept in step with it. */
static uint8_t if_cond_atom(ray_t* x) {
    if (RAY_ATOM_IS_NULL(x)) return 0;
    switch (x->type) {
    case -RAY_BOOL: return x->b8 != 0;
    case -RAY_U8:   return x->u8 != 0;
    case -RAY_I16:  return x->i16 != 0;
    case -RAY_I32:  return x->i32 != 0;
    case -RAY_I64: case -RAY_DATE: case -RAY_TIME: case -RAY_TIMESTAMP:
    case -RAY_TIMESPAN:
        return x->i64 != 0;
    case -RAY_F32: case -RAY_F64:
        return x->f64 != 0.0 && x->f64 == x->f64;
    default:
        return 1;
    }
}

/* A condition vector needs a truth value per cell: booleans, numbers and
 * temporals have one.  Text, GUID and boxed lists do not. */
static bool if_cond_type_ok(int8_t t) {
    switch (t) {
    case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
    case RAY_F32: case RAY_F64: case RAY_DATE: case RAY_TIME: case RAY_TIMESTAMP:
        return true;
    default:
        return false;
    }
}

/* STR output with a SYM side (the other a SYM or STR vector, or a
 * broadcast scalar): each row takes its chosen side's text into a fresh
 * descriptor; texts past the inline width go to one pool laid out in row
 * order.  A SYM cell is read through a snapshot taken here, serially,
 * before any worker runs — the runtime table's string array
 * (ray_sym_strings_borrow) or a FILE domain's raw vocabulary
 * (ray_sym_domain_raw_pin) — so nothing is interned or materialised and
 * both passes run on the pool.  A cell neither snapshot can read (a
 * FILE-domain position appended after the file was mapped, an id past the
 * table) makes the build decline; the caller then appends serially. */
enum { IF_TXT_SCALAR = 1, IF_TXT_STR, IF_TXT_SYM_RT, IF_TXT_SYM_FILE };

typedef struct {
    uint8_t                  kind;
    const char*              sp;          /* scalar text */
    uint32_t                 sl;
    const ray_str_t*         desc;        /* STR vector */
    const char*              bytes;
    const void*              sym;         /* SYM vector cells */
    int8_t                   sym_type;
    uint8_t                  sym_attrs;
    ray_t**                  rt_strings;  /* runtime-domain snapshot */
    uint32_t                 rt_count;
    struct ray_sym_domain_s* dom;         /* FILE domain, pinned */
    ray_sym_domain_raw_t     raw;
} if_txt_side_t;

static bool if_txt_side_init(if_txt_side_t* s, ray_t* v, bool scalar, int64_t len) {
    memset(s, 0, sizeof(*s));
    if (scalar) {
        const char* sp = "";
        size_t sl = 0;
        if (v->type == -RAY_STR) {
            sp = ray_str_ptr(v); sl = ray_str_len(v);
        } else if (v->type == RAY_STR) {
            sp = ray_str_vec_get(v, 0, &sl);
            if (!sp) { sp = ""; sl = 0; }
        } else if (v->type == -RAY_SYM || RAY_IS_SYM(v->type)) {
            ray_t* a = sym_scalar_str(v);
            sp = a ? ray_str_ptr(a) : "";
            sl = a ? ray_str_len(a) : 0;
        } else {
            return false;
        }
        if (sl > UINT32_MAX) return false;
        s->kind = IF_TXT_SCALAR; s->sp = sp; s->sl = (uint32_t)sl;
        return true;
    }
    if (v->len < len) return false;
    if (v->type == RAY_STR) {
        s->kind = IF_TXT_STR;
        str_resolve(v, &s->desc, &s->bytes);
        return true;
    }
    if (!RAY_IS_SYM(v->type)) return false;
    s->sym = ray_data(v);
    s->sym_type = v->type;
    s->sym_attrs = v->attrs;
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(v);
    if (dom == ray_sym_runtime_domain()) {
        ray_sym_strings_borrow(&s->rt_strings, &s->rt_count);
        if (!s->rt_strings) return false;
        s->kind = IF_TXT_SYM_RT;
        return true;
    }
    if (!ray_sym_domain_raw_pin(dom, &s->raw)) return false;
    if (len >= v->len / 2) ray_sym_domain_raw_want_vec(&s->raw, v);
    else ray_sym_domain_raw_want(&s->raw, len);
    s->dom = dom;
    s->kind = IF_TXT_SYM_FILE;
    return true;
}

static void if_txt_side_free(if_txt_side_t* s) {
    if (s->kind == IF_TXT_SYM_FILE) ray_sym_domain_raw_unpin(s->dom);
    s->kind = 0;
}

/* Text of row r on this side; false for a cell the snapshot cannot read. */
static inline bool if_txt_get(const if_txt_side_t* s, int64_t r,
                              const char** sp, uint32_t* sl) {
    switch (s->kind) {
    case IF_TXT_SCALAR:
        *sp = s->sp; *sl = s->sl;
        return true;
    case IF_TXT_STR: {
        const ray_str_t* d = &s->desc[r];
        *sl = d->len;
        *sp = d->len == 0 ? "" : ray_str_is_inline(d) ? d->data : s->bytes + d->pool_off;
        return true;
    }
    case IF_TXT_SYM_RT: {
        int64_t id = ray_read_sym(s->sym, r, s->sym_type, s->sym_attrs);
        if (id < 0 || id >= (int64_t)s->rt_count || !s->rt_strings[id]) return false;
        ray_t* a = s->rt_strings[id];
        *sp = ray_str_ptr(a); *sl = (uint32_t)ray_str_len(a);
        return true;
    }
    case IF_TXT_SYM_FILE: {
        int64_t pos = ray_read_sym(s->sym, r, s->sym_type, s->sym_attrs);
        if (pos < 0 || pos >= s->raw.count) return false;
        size_t l = 0;
        *sp = ray_sym_domain_raw_str(&s->raw, pos, &l);
        *sl = (uint32_t)l;
        return true;
    }
    default:
        return false;
    }
}

typedef struct {
    const uint8_t*       cond;
    const if_txt_side_t* t;
    const if_txt_side_t* e;
    uint32_t*            off;    /* pooled length per row, then its pool offset */
    ray_str_t*           dst;
    char*                pool;
    _Atomic(int)         miss;
} if_txt_ctx_t;

static void if_txt_len_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    if_txt_ctx_t* c = (if_txt_ctx_t*)vctx;
    for (int64_t r = start; r < end; r++) {
        const char* sp; uint32_t sl;
        if (!if_txt_get(c->cond[r] ? c->t : c->e, r, &sp, &sl)) {
            atomic_store_explicit(&c->miss, 1, memory_order_relaxed);
            return;
        }
        c->off[r] = sl > RAY_STR_INLINE_MAX ? sl : 0;
    }
}

static void if_txt_fill_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    if_txt_ctx_t* c = (if_txt_ctx_t*)vctx;
    for (int64_t r = start; r < end; r++) {
        const char* sp = ""; uint32_t sl = 0;
        if (!if_txt_get(c->cond[r] ? c->t : c->e, r, &sp, &sl)) { sp = ""; sl = 0; }
        ray_str_t* d = &c->dst[r];
        memset(d, 0, sizeof(*d));
        d->len = sl;
        if (sl <= RAY_STR_INLINE_MAX) {
            if (sl) memcpy(d->data, sp, sl);
        } else {
            memcpy(d->prefix, sp, 4);
            d->pool_off = c->off[r];
            memcpy(c->pool + c->off[r], sp, sl);
        }
    }
}

/* Fills `result` (STR, len rows) and returns it, or NULL with `result`
 * untouched when the build does not apply. */
static ray_t* if_str_text_build(ray_t* result, const uint8_t* cond, int64_t len,
                                ray_t* then_v, bool then_scalar,
                                ray_t* else_v, bool else_scalar) {
    bool t_sym = then_v->type == -RAY_SYM || RAY_IS_SYM(then_v->type);
    bool e_sym = else_v->type == -RAY_SYM || RAY_IS_SYM(else_v->type);
    /* Two STR vectors take the descriptor path below; a STR literal beside
     * a STR vector or literal (`(if c "directory" "other")`) builds here
     * too — it ran the row loop, an append per row. */
    if (!t_sym && !e_sym && !then_scalar && !else_scalar) return NULL;
    if (len <= 0) return NULL;

    if_txt_side_t t, e;
    if (!if_txt_side_init(&t, then_v, then_scalar, len)) {
        if_txt_side_free(&t);
        return NULL;
    }
    if (!if_txt_side_init(&e, else_v, else_scalar, len)) {
        if_txt_side_free(&t); if_txt_side_free(&e);
        return NULL;
    }
    ray_t* off_hdr = NULL;
    uint32_t* off = (uint32_t*)scratch_alloc(&off_hdr, (size_t)len * sizeof(uint32_t));
    if (!off) { if_txt_side_free(&t); if_txt_side_free(&e); return NULL; }

    if_txt_ctx_t c = { .cond = cond, .t = &t, .e = &e, .off = off,
                       .dst = (ray_str_t*)ray_data(result), .pool = NULL };
    atomic_init(&c.miss, 0);
    ray_pool_t* pool = ray_pool_get();
    bool par = ray_pool_par_dispatch_ok(pool, len, RAY_PARALLEL_THRESHOLD);
    if (par) ray_pool_dispatch(pool, if_txt_len_fn, &c, len);
    else     if_txt_len_fn(&c, 0, 0, len);

    uint64_t run = 0;
    bool ok = atomic_load_explicit(&c.miss, memory_order_relaxed) == 0;
    if (ok) {
        for (int64_t r = 0; r < len; r++) {
            uint32_t l = off[r];
            off[r] = (uint32_t)run;
            run += l;
            if (run > UINT32_MAX) { ok = false; break; }
        }
    }
    ray_t* np = NULL;
    if (ok && run > 0) {
        np = ray_alloc((size_t)run);
        if (!np || RAY_IS_ERR(np)) { np = NULL; ok = false; }
        else { np->type = RAY_U8; np->len = (int64_t)run; c.pool = (char*)ray_data(np); }
    }
    if (ok) {
        if (par) ray_pool_dispatch(pool, if_txt_fill_fn, &c, len);
        else     if_txt_fill_fn(&c, 0, 0, len);
        result->str_pool = np;
    }
    scratch_free(off_hdr);
    if_txt_side_free(&t);
    if_txt_side_free(&e);
    return ok ? result : NULL;
}

/* `cond_in`: the condition exec_if already evaluated (ownership passes
 * here), or NULL to evaluate it. */
/* Whether an arm holds an xbar (OP_FLAG_XBAR), whose zero bucket raises
 * per row.  Deeper than the walk looks counts as holding one.  *below: the
 * levels under `n`, when it holds none. */
static bool if_arm_xbar_at(ray_graph_t* g, ray_op_t* n, int depth, ray_dag_walk_t* w, int* below) {
    *below = -1;                        /* no node: no level either */
    if (!n) return false;
    *below = 0;
    if (n->flags & OP_FLAG_XBAR) return true;
    if (depth > RAY_DAG_WALK_DEPTH) return true;
    uint8_t* room = ray_dag_walk_room(w, g);
    if (room && n->id < w->n && room[n->id]) {
        *below = room[n->id] - 1;
        return depth + *below > RAY_DAG_WALK_DEPTH;
    }
    int b, most = 0;
    for (int k = 0; k < n->arity && k < 2; k++) {
        if (n->in_id[k] == RAY_OP_NONE) continue;
        if (if_arm_xbar_at(g, op_node(g, n->in_id[k]), depth + 1, w, &b)) return true;
        if (b + 1 > most) most = b + 1;
    }
    if (n->opcode == OP_IF) {
        ray_op_ext_t* e = find_ext(g, n->id);
        if (e) {
            if (if_arm_xbar_at(g, op_node(g, e->third_in), depth + 1, w, &b)) return true;
            if (b + 1 > most) most = b + 1;
        }
    }
    if (w->room && n->id < w->n) w->room[n->id] = (uint8_t)(most + 1);
    *below = most;
    return false;
}

static bool if_arm_has_xbar(ray_graph_t* g, ray_op_t* n) {
    ray_dag_walk_t w = {0};
    int below;
    bool has = if_arm_xbar_at(g, n, 0, &w, &below);
    if (w.hdr) scratch_free(w.hdr);
    return has;
}

/* An arm a scalar condition does not take, evaluated for its shape and type
 * only: no row takes it, so an xbar's zero bucket in it is no error, as the
 * interpreter's `if` never evaluates it (#1355).  The arm runs under a
 * selection that keeps no row (the xbar kernels' row domain); every other
 * arm runs as it is. */
static ray_t* exec_if_untaken(ray_graph_t* g, ray_op_t* arm) {
    if (!g->table || !if_arm_has_xbar(g, arm)) return exec_node(g, arm);
    int64_t nrows = ray_table_nrows(g->table);
    ray_t* none = ray_rowsel_new(nrows, 0, 0);
    if (!none) return ray_error("oom", NULL);
    ray_rowsel_t* m = ray_rowsel_meta(none);
    memset(ray_rowsel_flags(none), RAY_SEL_NONE, m->n_segs);
    memset(ray_rowsel_offsets(none), 0, (size_t)(m->n_segs + 1) * sizeof(uint32_t));
    ray_t* saved = g->selection;
    ray_t* saved_none = g->if_none_sel;
    ray_t* saved_outer = g->if_none_outer;
    bool saved_try = g->if_try_outer;
    /* a shared node first reached under it is made over the rows the
     * other consumers read (exec_node): those an enclosing such arm set
     * aside, when this one runs under its selection */
    if (!saved_none || saved != saved_none) g->if_none_outer = saved;
    g->if_none_sel = none;
    g->selection = none;
    g->if_try_outer = false;   /* what raises in the arm raised over no rows */
    ray_t* v = exec_node(g, arm);
    g->selection = saved;
    g->if_none_sel = saved_none;
    g->if_none_outer = saved_outer;
    g->if_try_outer = saved_try;
    ray_rowsel_release(none);
    return v;
}

/* ---- an arm of the wrong length (#1991) ----------------------------------
 * Under a condition per row each row takes one arm, so an arm that is
 * neither one value nor as long as the condition has no value for some
 * rows.  It is an error only when a row needs it: a row of the result
 * (one the select's `where:` keeps) whose condition takes that arm, and
 * which reaches this `if` through the enclosing `if`s' arms.  Without
 * this the arm's length set the result's, and a select returned a table
 * of the arm's length. */

_Thread_local uint32_t ray_if_len_seen;
_Thread_local uint32_t ray_if_cell_seen;
_Thread_local int64_t ray_if_len_arm;

typedef struct ray_if_reach_s {
    const struct ray_if_reach_s* up;
    ray_t*    cond;  /* the enclosing `if`'s condition */
    ray_op_t* ifop;  /* the enclosing `if` */
    uint8_t   side;  /* 1: its then arm, 0: its else arm, the `if`s below are in */
    int8_t    ok;    /* if_arm_reach_ok(arm), -1 until asked */
} if_reach_t;

/* The arm of the enclosing `if` of `r` the `if`s below are in */
static ray_op_t* if_reach_arm(ray_graph_t* g, const if_reach_t* r) {
    if (r->side) return op_child(g, r->ifop, 1);
    ray_op_ext_t* ext = find_ext(g, r->ifop->id);
    return ext && ext->third_in != RAY_OP_NONE ? op_node(g, ext->third_in) : NULL;
}

/* Does row i of a len-row value reach the `if` under `r` (up to `end`)?
 * A condition of another length (an arm through an op that changes the
 * rows) says nothing about row i: the row counts as reached. */
static bool if_row_reached(const if_reach_t* r, const if_reach_t* end,
                           int64_t i, int64_t len) {
    for (; r != end; r = r->up) {
        ray_t* c = r->cond;
        uint8_t v;
        if (ray_is_atom(c))       v = if_cond_atom(c);
        else if (c->len == len)   v = if_cond_cell(c, i);
        else if (c->len == 1)     v = if_cond_cell(c, 0);
        else continue;
        if (v != r->side) return false;
    }
    return true;
}

/* Are the `if`s in this arm reached row for row: is every op on the way
 * to each of them row-wise (row i of its value from row i of its
 * inputs)?  Anything else, or a large arm, and the `if`s in it count
 * every row as reached. */
static bool if_arm_reach_ok(ray_graph_t* g, ray_op_t* n, int* budget) {
    if (!n) return true;
    if (--*budget < 0) return false;
    uint16_t opc = n->opcode;
    if (opc == OP_CONST || opc == OP_SCAN) return true;
    if (!if_op_rowwise(opc)) return false;
    for (uint8_t i = 0; i < n->arity && i < 2; i++)
        if (n->in_id[i] != RAY_OP_NONE &&
            !if_arm_reach_ok(g, op_child(g, n, i), budget))
            return false;
    ray_op_ext_t* ext = find_ext(g, n->id);
    if ((opc == OP_IF || opc == OP_SUBSTR || opc == OP_REPLACE) && ext) {
        if (ext->third_in != RAY_OP_NONE &&
            !if_arm_reach_ok(g, op_node(g, ext->third_in), budget))
            return false;
    } else if (opc == OP_CONCAT && ext) {
        int n_args = (int)ext->sym;
        uint32_t* trail = (uint32_t*)((char*)(ext + 1));
        for (int i = 2; i < n_args; i++)
            if (!if_arm_reach_ok(g, op_node(g, trail[i - 2]), budget))
                return false;
    }
    return true;
}

/* The reach of the `if`s in an arm ends at the innermost enclosing arm
 * that is not row-wise: from there up every row counts as reached. */
static const if_reach_t* if_reach_end(ray_graph_t* g, const if_reach_t* r) {
    for (; r; r = r->up) {
        if_reach_t* m = (if_reach_t*)r;
        if (m->ok < 0) {
            int budget = 256;
            m->ok = if_arm_reach_ok(g, if_reach_arm(g, m), &budget) ? 1 : 0;
        }
        if (!m->ok) return r;
    }
    return NULL;
}

/* The arm `arm` of an `if` with condition `cond` runs with `r` (its side
 * of cond) as the reach of the `if`s in it, or with none.  Whether the
 * arm is row-wise is asked only by an `if` with an arm of another length
 * (if_reach_end), so a valid one walks nothing. */
static inline __attribute__((always_inline))
ray_t* if_exec_arm(ray_graph_t* g, ray_op_t* op, ray_op_t* arm, bool untaken,
                          ray_t* cond, uint8_t side) {
    const if_reach_t* saved = g->if_reach;
    if_reach_t r = { saved, cond, op, side, -1 };
    g->if_reach = (cond && !RAY_IS_ERR(cond)) ? &r : NULL;
    ray_t* v = untaken ? exec_if_untaken(g, arm) : exec_node(g, arm);
    g->if_reach = saved;
    return v;
}

/* The arms of a per-row `if` whose length is not the condition's
 * (bad_t, bad_e) against the rows that need them.  A needed one is the
 * `if`'s length error; one no row needs is replaced by the other arm, or
 * both by a null, so the fill's length is the condition's. */
__attribute__((noinline, cold))
static ray_t* if_arm_lengths(ray_graph_t* g, ray_op_t* op, ray_t* cond,
                             bool bad_t, bool bad_e,
                             ray_t** then_v, bool* then_scalar,
                             ray_t** else_v, bool* else_scalar) {
    int64_t len = cond->len;
    const uint8_t* c = (const uint8_t*)ray_data(cond);
    /* Before #1991 the arm that set the length (the then arm, unless it
     * is one value) made the result misaligned: a grouped select read
     * such an output per group, and still does. */
    if (!*then_scalar ? bad_t : (!*else_scalar && bad_e)) {
        ray_if_len_seen++;
        ray_if_len_arm = (!*then_scalar ? *then_v : *else_v)->len;
    }
    /* A value the memo hands to another consumer is read under that
     * consumer's reach: it is checked against every row. */
    bool shared = g->memo_uses && op->id < g->memo_n && g->memo_uses[op->id] > 1;
    const if_reach_t* reach = shared ? NULL : g->if_reach;
    const if_reach_t* reach_end = reach ? if_reach_end(g, reach) : NULL;
    if (reach == reach_end) reach = NULL;
    ray_t* sel = g->selection;
    ray_t* idx_blk = NULL;
    const int64_t* idx = NULL;
    int64_t n = len;
    if (sel) {
        ray_rowsel_t* sm = ray_rowsel_meta(sel);
        if (sm && sm->nrows == len) {
            idx_blk = ray_rowsel_to_indices(sel);
            if (!idx_blk) return ray_error("oom", NULL);
            idx = (const int64_t*)ray_data(idx_blk);
            n = sm->total_pass;
        }
    }
    bool need_t = false, need_e = false;
    for (int64_t k = 0; k < n && !(need_t && bad_t) && !(need_e && bad_e); k++) {
        int64_t i = idx ? idx[k] : k;
        if (reach && !if_row_reached(reach, reach_end, i, len)) continue;
        if (c[i]) need_t = true; else need_e = true;
    }
    if (idx_blk) ray_release(idx_blk);
    if ((bad_t && need_t) || (bad_e && need_e)) {
        bool is_else = !(bad_t && need_t);
        return ray_error("length", "if: condition has %lld rows, %s arm has %lld",
                         (long long)len, is_else ? "else" : "then",
                         (long long)(is_else ? *else_v : *then_v)->len);
    }
    if (bad_t && bad_e) {
        int8_t t = op->out_type;
        ray_t* nul = t == RAY_STR ? ray_str("", 0)
                   : (t > 0 && t != RAY_LIST) ? ray_typed_null((int8_t)-t) : NULL;
        if (!nul || RAY_IS_ERR(nul)) return nul ? nul : ray_error("type", "if: no arm for the rows");
        ray_release(*then_v); ray_release(*else_v);
        ray_retain(nul);
        *then_v = nul; *else_v = nul;
        *then_scalar = *else_scalar = true;
    } else if (bad_t) {
        ray_release(*then_v);
        ray_retain(*else_v);
        *then_v = *else_v; *then_scalar = *else_scalar;
    } else {
        ray_release(*else_v);
        ray_retain(*then_v);
        *else_v = *then_v; *else_scalar = *then_scalar;
    }
    return NULL;
}

/* An arm a scalar condition does not take that raises (#2085), beside a
 * taken arm `tk` that is one value or of another type than the `if`'s:
 * the interpreter's `if` never evaluates it, so its error is no answer.
 * The taken arm stands for both, as for an arm no row needs
 * (if_arm_lengths); the fill converts it to the `if`'s type as it would
 * beside a valid arm.  The refusal flag goes back to `refused`, its value
 * before the arm ran, so the `if` answers as with a valid arm in that
 * place.  With no taken arm to stand for it, the error stands (false: *un
 * is left as it is). */
__attribute__((noinline, cold))
static bool if_untaken_err(ray_graph_t* g, ray_t** un, ray_t* tk, bool refused) {
    if (!*un || !tk || RAY_IS_ERR(tk)) return false;
    ray_error_free(*un);
    ray_retain(tk);
    *un = tk;
    g->if_refused = refused;
    return true;
}

/* How the `if` `target` sits in the arm `n`, over every path to it (a
 * value the plan shares reaches it by more than one): 1, through row-wise
 * ops alone, so that row i of the arm's value comes from row i of
 * target's; 0, through an op that is not row-wise on some path (an
 * aggregate reads every row of it), so every row counts; -1, not found.
 * `seen`, one byte a node, 0 or the node's answer + 2: a node the plan
 * shares is walked once, so the walk is linear in the plan.  *budget
 * below 0: too large to tell. */
static int if_path_rowwise(ray_graph_t* g, ray_op_t* n, ray_op_t* target, int* budget,
                           int8_t* seen) {
    if (!n) return -1;
    if (n == target) return 1;
    if (n->id < g->node_count && seen[n->id]) return seen[n->id] - 2;
    if (--*budget < 0) return -1;
    uint16_t opc = n->opcode;
    if (opc == OP_CONST || opc == OP_SCAN) return -1;
    int got = -1;   /* -1 none, 1 row-wise paths only, 0 some other path */
    #define IF_PATH_JOIN(child) do {                                        \
        int r_ = if_path_rowwise(g, (child), target, budget, seen);        \
        if (r_ >= 0) got = (got < 0) ? r_ : (got && r_);                  \
    } while (0)
    for (uint8_t i = 0; i < n->arity && i < 2; i++)
        if (n->in_id[i] != RAY_OP_NONE) IF_PATH_JOIN(op_child(g, n, i));
    ray_op_ext_t* ext = find_ext(g, n->id);
    if ((opc == OP_IF || opc == OP_SUBSTR || opc == OP_REPLACE) && ext &&
        ext->third_in != RAY_OP_NONE) {
        IF_PATH_JOIN(op_node(g, ext->third_in));
    } else if (opc == OP_CONCAT && ext) {
        int n_args = (int)ext->sym;
        uint32_t* trail = (uint32_t*)((char*)(ext + 1));
        for (int i = 2; i < n_args; i++) IF_PATH_JOIN(op_node(g, trail[i - 2]));
    }
    #undef IF_PATH_JOIN
    if (got == 1 && !if_op_rowwise(opc)) got = 0;
    if (*budget >= 0 && n->id < g->node_count) seen[n->id] = (int8_t)(got + 2);
    return got;
}

/* Is a byte of b[0..n) set?  Words or'd a block at a time, which
 * vectorises. */
static bool if_any_set(const uint8_t* b, int64_t n) {
    int64_t k = 0;
    for (; k + 256 <= n; k += 256) {
        uint64_t acc = 0;
        for (int j = 0; j < 32; j++) {
            uint64_t w;
            memcpy(&w, b + k + 8 * j, sizeof(w));
            acc |= w;
        }
        if (acc) return true;
    }
    for (; k < n; k++)
        if (b[k]) return true;
    return false;
}

/* d[i] &= does row i of a len-row value take arm `side` of `cond`: one
 * value for every row, or one per row.  false: a condition of another
 * length, d untouched. */
static bool if_and_cond(uint8_t* d, int64_t len, ray_t* cond, int side) {
    if (ray_is_atom(cond) || ray_len(cond) == 1) {
        uint8_t v = ray_is_atom(cond) ? if_cond_atom(cond) : if_cond_cell(cond, 0);
        if ((v != 0) != (side != 0)) memset(d, 0, (size_t)len);
        return true;
    }
    if (ray_len(cond) != len) return false;
    if (cond->type == RAY_BOOL) {
        const uint8_t* b = (const uint8_t*)ray_data(cond);
        if (side) for (int64_t i = 0; i < len; i++) d[i] &= (uint8_t)(b[i] != 0);
        else      for (int64_t i = 0; i < len; i++) d[i] &= (uint8_t)(b[i] == 0);
    } else
        for (int64_t i = 0; i < len; i++)
            d[i] &= (uint8_t)((if_cond_cell(cond, i) != 0) == (side != 0));
    return true;
}

/* Is there a row that takes arm `side` of condition `c` (every row:
 * `any`) and the arms of the enclosing `if`s from `r` up to `end`, the
 * same row through each: a row the where: keeps, when the selection has
 * the rows' count? */
static bool if_rows_take(ray_graph_t* g, ray_t* c, int side, bool any,
                         const if_reach_t* r, const if_reach_t* end) {
    int64_t len = -1;
    if (!any) {
        if (ray_is_atom(c)) {
            if ((if_cond_atom(c) != 0) != (side != 0)) return false;
            any = true;
        } else if (ray_len(c) == 1) {
            if ((if_cond_cell(c, 0) != 0) != (side != 0)) return false;
            any = true;
        } else len = ray_len(c);
    }
    if (len < 0)   /* one value here: the rows are those of a level above */
        for (const if_reach_t* q = r; q != end; q = q->up)
            if (!ray_is_atom(q->cond) && ray_len(q->cond) > 1) { len = ray_len(q->cond); break; }
    if (len < 0) return if_row_reached(r, end, 0, 1);
    ray_t* idx_blk = NULL;
    const int64_t* idx = NULL;
    int64_t n = len;
    if (g->selection) {
        ray_rowsel_t* sm = ray_rowsel_meta(g->selection);
        if (sm && sm->nrows == len) {
            idx_blk = ray_rowsel_to_indices(g->selection);
            if (idx_blk && !RAY_IS_ERR(idx_blk)) {
                idx = (const int64_t*)ray_data(idx_blk);
                n = sm->total_pass;
            } else idx_blk = NULL;
        }
    }
    bool taken = false;
    if (!idx && r == end && (any || c->type == RAY_BOOL)) {
        /* every row, no enclosing condition: the first row with this side */
        if (any) taken = n > 0;
        else {
            const uint8_t* b = (const uint8_t*)ray_data(c);
            if (side) taken = if_any_set(b, n);
            else taken = memchr(b, 0, (size_t)n) != NULL;
        }
        return taken;
    }
    /* the rows as bytes, each condition and'd in whole */
    ray_t* dh = NULL;
    uint8_t* d = (uint8_t*)scratch_alloc(&dh, (size_t)len);
    if (d) {
        memset(d, 1, (size_t)len);
        if (!any) (void)if_and_cond(d, len, c, side);
        for (const if_reach_t* q = r; q != end; q = q->up)
            (void)if_and_cond(d, len, q->cond, q->side);   /* another length: says nothing */
        if (!idx) taken = if_any_set(d, len);
        else for (int64_t k = 0; k < n && !taken; k++) taken = d[idx[k]] != 0;
        scratch_free(dh);
    } else
        for (int64_t k = 0; k < n && !taken; k++) {
            int64_t i = idx ? idx[k] : k;
            taken = (any || (if_cond_cell(c, i) != 0) == (side != 0)) && if_row_reached(r, end, i, len);
        }
    if (idx_blk) ray_release(idx_blk);
    return taken;
}

/* Does a row of the result take the arm `side` (1 then, 0 else) of the
 * `if` `op` with this condition, as its fill writes the rows: a row the
 * fill writes from that arm, which every enclosing `if` takes the same row
 * for, through the row-wise ops between them?  `any`: every row takes
 * it (a one-value condition that takes it).  Past an op that is
 * not row-wise (an aggregate) every row of the arm counts, and the `if`
 * that op is in must be taken by a row of its own.  Where the reach cannot
 * be told (an arm too large to walk), the arm counts as taken: its cell
 * is checked.  IF_TAKEN, taken; IF_UNTAKEN, no row of this `if` takes
 * it, so no reach does and its value never holds the arm's rows;
 * IF_UNREACHED, rows of this `if` take it but no row of the reach does,
 * so its value holds them for rows another consumer may read.  Asked
 * also of a shared value `op` with rows made from a stand-in, `cond_v`
 * those rows (ray_if_taint_hit). */
enum { IF_UNTAKEN, IF_TAKEN, IF_UNREACHED };
static int if_side_taken(ray_graph_t* g, ray_op_t* op, ray_t* cond_v, bool any, int side) {
    ray_op_t* target = op;
    ray_t* c = cond_v;
    int s = side;
    const if_reach_t* lv = g->if_reach;
    if (!lv) return if_rows_take(g, c, s, any, NULL, NULL) ? IF_TAKEN : IF_UNTAKEN;
    if (!if_rows_take(g, c, s, any, NULL, NULL)) return IF_UNTAKEN;
    ray_t* hdr = NULL;
    int8_t* seen = (int8_t*)scratch_calloc(&hdr, g->node_count ? g->node_count : 1);
    if (!seen) return IF_TAKEN;
    int got = IF_TAKEN;
    for (;;) {
        const if_reach_t* end = lv;
        int budget = 1 << 16;
        while (end) {
            int rw = if_path_rowwise(g, if_reach_arm(g, end), target, &budget, seen);
            if (rw < 0 || budget < 0) goto done;   /* checked */
            if (rw == 0) break;
            end = end->up;
        }
        if (!if_rows_take(g, c, s, any, lv, end)) { got = IF_UNREACHED; goto done; }
        if (!end) goto done;
        target = end->ifop;
        c = end->cond;
        s = end->side;
        any = false;
        lv = end->up;
        memset(seen, 0, g->node_count);   /* the answers were for the last target */
    }
done:
    scratch_free(hdr);
    return got;
}


#define IF_CELL_MSG "if: an arm gives a cell of a LIST column that the plan does not read"

/* if_cell_check's error has a code of its own, which a copy of the error
 * keeps (the error a pool worker or a shared lazy value hands back), so
 * that the caller knows it by its code and never by its text: "ifcell",
 * or "ifcell1" when each cell left is one value. */
#define IF_CELL_CODE "ifcell"
#define IF_CELL_ONE_CODE "ifcell1"

/* Is `e` the error if_cell_check returns? */
bool ray_if_cell_is(ray_t* e) {
    if (!e || !RAY_IS_ERR(e)) return false;
    const char* c = ray_err_code(e);
    return c && (strcmp(c, IF_CELL_CODE) == 0 || strcmp(c, IF_CELL_ONE_CODE) == 0);
}

/* Is `e` that error for cells that are each one value, of a type the plan
 * does not hold (a string in a SYM `if`)? */
bool ray_if_cell_one(ray_t* e) {
    const char* c = ray_if_cell_is(e) ? ray_err_code(e) : NULL;
    return c && strcmp(c, IF_CELL_ONE_CODE) == 0;
}

/* Does the fill read a cell of type `t` as the value of an `if` of type
 * `out`, as it reads the cell written in place: its own type, a number the
 * type holds, as 7 in an F64 `if` (the type the two give,
 * ray_if_arm_promote, is `out`), or one text value in an `if` of the other
 * text type (`one`: an atom, or a vector with one element)? */
static bool if_cell_reads(int8_t t, int8_t out, bool one) {
    if (t == out) return true;
    if ((t == RAY_SYM && out == RAY_STR) || (t == RAY_STR && out == RAY_SYM)) return one;
    bool tn = t == RAY_BOOL || t == RAY_U8 || t == RAY_I16 || t == RAY_I32 || t == RAY_I64 ||
              t == RAY_F32 || t == RAY_F64;
    bool on = out == RAY_BOOL || out == RAY_U8 || out == RAY_I16 || out == RAY_I32 ||
              out == RAY_I64 || out == RAY_F32 || out == RAY_F64;
    return tn && on && ray_if_arm_promote(t, out) == out;
}

/* The type error of an `if` over a cell its fill does not read (#2268):
 * the expression's answer, no retry by the evaluator. */
static ray_t* if_cell_err(ray_graph_t* g, int8_t t, int8_t out, int side, bool one) {
    (void)t; (void)out; (void)side;
    /* a plan compiled for a caller that reads the signal (if_cell_catch,
     * which marks it g->if_cell) leaves the `if` to the evaluator (#2264);
     * any other keeps #2308's type error, as does an update by:, whose
     * groups' cells the plan reduces otherwise than the direct call (a
     * first of a group skips its null cells) */
    if (g->if_cell && !ray_if_in_update_by()) {
        return ray_error(one ? IF_CELL_ONE_CODE : IF_CELL_CODE, IF_CELL_MSG);
    }
    g->if_refused = true;
    ray_if_cell_seen++;
    return ray_error("type", "if: the %s arm gives a cell of a LIST column, %s, that an if of %s does not hold",
                     side ? "then" : "else", ray_type_name(t), ray_type_name(out));
}

/* A stand-in given an `if`'s fill (#2268): the rows of `target`'s value
 * where `c` takes `s` (every row: `any`), and the reach it was given
 * under, innermost first, each level by its address while it is open;
 * `opaque`, made over a sub-evaluation's rows. */
typedef struct {
    const if_reach_t* id;
    ray_t*            cond;
    uint8_t           side;
} if_lv_t;
typedef struct ray_if_rec_s {
    ray_op_t* target;
    ray_t*    c;
    uint8_t   s;
    bool      any, opaque;
    int8_t    t, out;
    uint8_t   side;
    uint32_t  nlv;
    if_lv_t*  lv;
} if_rec_t;

/* Adds such a stand-in; false: out of memory. */
static bool if_record(ray_graph_t* g, ray_op_t* target, ray_t* c, int s, bool any,
                      int8_t t, int8_t out, int side) {
    /* no memo, none set aside: no shared value is being made */
    if (!g->memo_uses && !g->if_sub) return true;
    if (g->if_nrec == g->if_caprec) {
        uint32_t cap = g->if_caprec ? g->if_caprec * 2 : 8;
        if_rec_t* nr = (if_rec_t*)ray_calloc_raw((size_t)cap * sizeof(if_rec_t));
        if (!nr) return false;
        if (g->if_recs) {
            memcpy(nr, g->if_recs, (size_t)g->if_nrec * sizeof(if_rec_t));
            ray_free_raw(g->if_recs);
        }
        g->if_recs = nr;
        g->if_caprec = cap;
    }
    uint32_t nlv = 0;
    for (const if_reach_t* q = g->if_reach; q; q = q->up) nlv++;
    if_lv_t* lv = NULL;
    if (nlv) {
        lv = (if_lv_t*)ray_calloc_raw((size_t)nlv * sizeof(if_lv_t));
        if (!lv) return false;
        uint32_t k = 0;
        for (const if_reach_t* q = g->if_reach; q; q = q->up, k++) {
            lv[k].id = q; lv[k].cond = q->cond; lv[k].side = q->side;
            ray_retain(q->cond);
        }
    }
    ray_retain(c);
    g->if_recs[g->if_nrec++] = (if_rec_t){ target, c, (uint8_t)s, any, false, t, out,
                                           (uint8_t)side, nlv, lv };
    return true;
}

void ray_if_recs_opaque(ray_graph_t* g, uint32_t from) {
    for (uint32_t k = from; k < g->if_nrec; k++) g->if_recs[k].opaque = true;
}

void ray_if_recs_free(ray_graph_t* g) {
    for (uint32_t k = 0; k < g->if_nrec; k++) {
        if_rec_t* r = &g->if_recs[k];
        for (uint32_t j = 0; j < r->nlv; j++) ray_release(r->lv[j].cond);
        if (r->lv) ray_free_raw(r->lv);
        ray_release(r->c);
    }
    if (g->if_recs) ray_free_raw(g->if_recs);
    g->if_recs = NULL; g->if_nrec = 0; g->if_caprec = 0;
}

/* The rows of the value of `op`, made under the reach g->if_reach, made
 * from the stand-in `r` (row i through the enclosing `if`s from the
 * stand-in up to `op` that take row i): NULL for none, a BOOL atom for
 * every row of a value of one, else a BOOL vector; *told false where
 * that cannot be told (an op between them that is not row-wise,
 * conditions of other lengths, a reach not open here). */
static ray_t* if_rec_rows(ray_graph_t* g, const if_rec_t* r, ray_op_t* op, int8_t* seen,
                          bool* told) {
    *told = false;
    if (r->opaque) return NULL;
    uint32_t j = 0;
    while (j < r->nlv && r->lv[j].id != g->if_reach) j++;
    if (g->if_reach && j == r->nlv) return NULL;
    int budget = 1 << 16;
    memset(seen, 0, g->node_count);
    if (if_path_rowwise(g, op, r->target, &budget, seen) != 1 || budget < 0) return NULL;
    int64_t len = (!r->any && !ray_is_atom(r->c) && ray_len(r->c) > 1) ? ray_len(r->c) : -1;
    for (uint32_t k = 0; k < j; k++) {
        ray_t* q = r->lv[k].cond;
        if (ray_is_atom(q) || ray_len(q) <= 1) continue;
        if (len < 0) len = ray_len(q);
        else if (ray_len(q) != len) return NULL;
    }
    int64_t n = len < 0 ? 1 : len;
    ray_t* m = ray_vec_new(RAY_BOOL, n);
    if (!m || RAY_IS_ERR(m)) return NULL;
    m->len = n;
    uint8_t* d = (uint8_t*)ray_data(m);
    memset(d, 1, (size_t)n);
    if (!r->any) (void)if_and_cond(d, n, r->c, r->s);
    for (uint32_t k = 0; k < j; k++) (void)if_and_cond(d, n, r->lv[k].cond, r->lv[k].side);
    *told = true;
    if (!if_any_set(d, n)) { ray_release(m); return NULL; }
    if (len < 0) { ray_release(m); return ray_bool(true); }
    return m;
}

void ray_if_keep(ray_graph_t* g, ray_op_t* op, ray_t* v) {
    /* the stand-ins added before the value began, marked in its count of
     * consumers (exec_node), or none */
    uint32_t u = g->memo_uses[op->id];
    uint32_t from = (u & 0x80000000u) ? (u & 0x7fffffffu) : 0;
    if (g->if_nrec == from) {   /* none since: kept as any other */
        ray_retain(v);
        g->memo_vals[op->id] = v;
        return;
    }
    ray_t* hdr = NULL;
    int8_t* seen = (int8_t*)scratch_calloc(&hdr, g->node_count ? g->node_count : 1);
    if (!seen) return;   /* not kept: each consumer makes its own */
    ray_t* mask = NULL;
    const if_rec_t* first = NULL;
    bool told = true;
    for (uint32_t k = from; k < g->if_nrec && told; k++) {
        ray_t* m = if_rec_rows(g, &g->if_recs[k], op, seen, &told);
        if (!m) continue;
        if (!first) first = &g->if_recs[k];
        if (!mask) mask = m;
        else if (ray_is_atom(mask)) ray_release(m);
        else if (ray_is_atom(m)) { ray_release(mask); mask = m; }
        else if (m->len != mask->len) { ray_release(m); told = false; }
        else {
            uint8_t* d = (uint8_t*)ray_data(mask);
            const uint8_t* q = (const uint8_t*)ray_data(m);
            for (int64_t i = 0; i < m->len; i++) d[i] |= q[i];
            ray_release(m);
        }
    }
    scratch_free(hdr);
    /* a mask of the value's rows, or of every row */
    if (told && mask && !ray_is_atom(mask) && (ray_is_atom(v) || ray_len(v) != mask->len)) told = false;
    if (!told) { if (mask) ray_release(mask); return; }
    if (!mask) {   /* no row of it made from one: kept as any other */
        ray_retain(v);
        g->memo_vals[op->id] = v;
        return;
    }
    if (!g->if_taint) {
        g->if_taint = (ray_if_taint_t*)scratch_calloc(&g->if_taint_hdr,
                                                      (size_t)g->memo_n * sizeof(ray_if_taint_t));
        if (!g->if_taint) { g->if_taint_hdr = NULL; ray_release(mask); return; }
    }
    ray_retain(v);
    g->if_taint[op->id] = (ray_if_taint_t){ v, mask, first->t, first->out, first->side };
}

void ray_if_taint_free(ray_graph_t* g) {
    for (uint32_t i = 0; i < g->memo_n; i++)
        if (g->if_taint[i].val) {
            ray_release(g->if_taint[i].val);
            ray_release(g->if_taint[i].mask);
        }
    scratch_free(g->if_taint_hdr);
    g->if_taint = NULL; g->if_taint_hdr = NULL;
}

ray_t* ray_if_taint_hit(ray_graph_t* g, ray_op_t* op) {
    ray_if_taint_t tn = g->if_taint[op->id];
    bool all = ray_is_atom(tn.mask);
    int got = if_side_taken(g, op, tn.mask, all, 1);
    if (got == IF_TAKEN) return if_cell_err(g, tn.t, tn.out, tn.side, false);
    /* read by none of this consumer's rows: they are rows of the shared
     * values being made from it */
    if (got == IF_UNREACHED && !if_record(g, op, tn.mask, 1, all, tn.t, tn.out, tn.side))
        return ray_error("oom", NULL);
    ray_retain(tn.val);
    return tn.val;
}

/* Is `v` a null the fill gives as the if's null: a null, an atom null, or
 * the one element of a vector, a null? */
static bool if_val_one_null(ray_t* v) {
    if (!v || RAY_IS_ERR(v) || RAY_IS_NULL(v)) return v != NULL && !RAY_IS_ERR(v);
    return ray_is_atom(v) ? RAY_ATOM_IS_NULL(v) : v->type > 0 && v->len == 1 && ray_vec_is_null(v, 0);
}

/* An arm planned as a cell of a LIST column (first, last, at, a helper
 * over them, #2268): `v`, its value.  The fill reads the cell as the
 * `if`'s type, which is right only for a cell it reads as it reads the
 * cell written in place, as [5] (if_cell_reads): such a cell, and a null,
 * is the fill's, taken or not.  Any other cell a row takes raises type,
 * where the fill read its bytes.  A cell no row takes is not read: the
 * fill gets zeros in its place, and where rows of this `if` take it but
 * no row of the reach does, the stand-in is recorded for the shared
 * values made from it (if_record, ray_if_keep).  A lag or lead of the column (#2251) gives the
 * column's cells, not a cell, by its plan, whatever the length of a
 * cell.  NULL to fill. */
static __attribute__((noinline, cold))
ray_t* if_cell_check(ray_graph_t* g, ray_op_t* op, ray_t* cond_v, int untaken,
                     ray_op_t* then_op, ray_t** then_v, ray_op_t* else_op, ray_t** else_v) {
    for (int side = 1; side >= 0; side--) {
        ray_op_t* arm = side ? then_op : else_op;
        ray_t** vp = side ? then_v : else_v;
        ray_t* v = *vp;
        if (!arm || arm->out_type != RAY_LIST || !v) continue;
        if (if_branch_is_list_shift(g, arm)) continue;   /* the column's cells, #2251 */
        /* the arm a condition of one value does not take: never run, as
         * the interpreter's `if` never runs it, so its cell sets no row
         * count; the fill is given one zero of the if's type in its place.
         * An atom or a null sets none, and is filled as before.  Beside a
         * taken null, which the fill gives as the if's null rather than
         * the direct call's, the untaken cell is filled as before too. */
        if (untaken && (side ? untaken == 1 : untaken == 2) &&
            !ray_is_atom(v) && !RAY_IS_NULL(v) && !if_val_one_null(side ? *else_v : *then_v)) {
            ray_t* z = ray_null_fill(op->out_type, 1, NULL);
            if (!z || RAY_IS_ERR(z)) return z ? z : ray_error("oom", NULL);
            memset(ray_data(z), 0, ray_sym_elem_size(z->type, z->attrs));
            z->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;
            ray_release(v);
            *vp = z;
            continue;
        }
        /* a null, typed or not, alone or the one element of a vector, is
         * the if's null (false, 0x00 in an if of a type with none), as the
         * null written in place gives: the fill is given that null */
        if (RAY_IS_NULL(v) || (ray_is_atom(v) ? RAY_ATOM_IS_NULL(v)
                                              : v->type > 0 && v->len == 1 && ray_vec_is_null(v, 0))) {
            ray_t* n = op->out_type == RAY_STR ? ray_str("", 0) : ray_typed_null((int8_t)-op->out_type);
            if (!n || RAY_IS_ERR(n)) return n ? n : ray_error("oom", NULL);
            if (!RAY_IS_NULL(v)) ray_release(v);
            *vp = n;
            continue;
        }
        int8_t t = ray_is_atom(v) ? (int8_t)-v->type : v->type;
        if (if_cell_reads(t, op->out_type, ray_is_atom(v) || v->len == 1)) {
            /* the one text of a vector in a SYM if: the fill reads a text
             * atom, the symbol it spells */
            if (op->out_type == RAY_SYM && t == RAY_STR && !ray_is_atom(v)) {
                size_t sl = 0;
                const char* sp = ray_str_vec_get(v, 0, &sl);
                ray_t* a = ray_str(sp ? sp : "", sp ? sl : 0);
                if (!a || RAY_IS_ERR(a)) return a ? a : ray_error("oom", NULL);
                ray_release(v);
                *vp = a;
            }
            continue;
        }
        int taken = (untaken && (side ? untaken != 2 : untaken != 1))
                        ? IF_UNTAKEN : if_side_taken(g, op, cond_v, untaken != 0, side);
        /* a condition per row: the if answers as the interpreter's, which
         * checks its arms' lengths before their types, the then arm first.
         * Only an arm that is a cell some row takes: an arm no row takes
         * is a stand-in by now, and an arm of one value reaches here as a
         * vector of one, which the interpreter sees as an atom.  The error
         * stands, as if_cell_err's does: row by row an update would read
         * each row's own cell, which the direct if never reads.  Not in an
         * update by:, whose groups' cells the plan reduces otherwise than
         * the direct call (a first of a group skips its null cells): the
         * type error stands there, as before.  Nor under a where: the
         * plan reads as a selection: the condition has the table's rows,
         * not the rows the where: keeps, against which the direct if
         * checks the cell, so the type error stands there too. */
        if (taken == IF_TAKEN && !untaken && !g->selection && !ray_if_in_update_by())
            for (int k = 1; k >= 0; k--) {
                ray_op_t* ao = k ? then_op : else_op;
                ray_t* a = k ? *then_v : *else_v;
                if (!ao || ao->out_type != RAY_LIST || if_branch_is_list_shift(g, ao)) continue;
                if (!a || RAY_IS_ERR(a) || RAY_IS_NULL(a) || ray_is_atom(a) ||
                    a->len == cond_v->len)
                    continue;
                if (k != side && if_side_taken(g, op, cond_v, false, k) != IF_TAKEN) continue;
                g->if_refused = true;
                ray_if_cell_seen++;
                return ray_error("length", "if: condition has %lld rows, %s arm has %lld",
                                 (long long)cond_v->len, k ? "then" : "else", (long long)a->len);
            }
        if (taken == IF_TAKEN) return if_cell_err(g, t, op->out_type, side, ray_is_atom(v) || v->len == 1);
        /* no row takes it: the fill is given zeros of the if's type in its
         * place (the empty symbol or text in a SYM or STR if), as many as
         * the cell holds, and never reads the cell.  Not nulls: the rows
         * the fill writes from it are rows an enclosing if drops, but a
         * row-wise op between them marks its output as holding nulls from
         * them, and a by: key with that mark orders its groups otherwise.
         * The output's own null mark stays the cell's. */
        ray_t* n = ray_null_fill(op->out_type, ray_is_atom(v) ? 1 : v->len, NULL);
        if (!n || RAY_IS_ERR(n)) return n ? n : ray_error("oom", NULL);
        memset(ray_data(n), 0, (size_t)n->len * ray_sym_elem_size(n->type, n->attrs));
        if (if_val_has_null(v)) n->attrs |= RAY_ATTR_HAS_NULLS;
        else n->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;
        ray_release(v);
        *vp = n;
        if (taken == IF_UNREACHED && !if_record(g, op, cond_v, side, untaken != 0, t, op->out_type, side))
            return ray_error("oom", NULL);
    }
    return NULL;
}

/* An arm's value the `if` does not answer with: released, or freed when
 * it is an error. */
static void if_arm_drop(ray_t* v) {
    if (!v) return;
    if (RAY_IS_ERR(v)) ray_error_free(v);
    else ray_release(v);
}

/* Does a condition read its rows one by one: a path from it to a column
 * that passes through no reduction?  A condition of one cell is then a
 * condition per row over one row, which the interpreter checks against its
 * arms' lengths, not one value as a reduction's is.  Too large to walk:
 * read as per row. */
static bool if_cond_per_row(ray_graph_t* g, ray_op_t* n, int* budget) {
    if (!n) return false;
    if (--*budget < 0) return true;
    switch (n->opcode) {
    case OP_SCAN: return true;
    case OP_CONST: return false;
    case OP_SUM: case OP_PROD: case OP_MIN: case OP_MAX: case OP_COUNT:
    case OP_AVG: case OP_FIRST: case OP_LAST: case OP_COUNT_DISTINCT:
    case OP_STDDEV: case OP_STDDEV_POP: case OP_VAR: case OP_VAR_POP:
    case OP_MEDIAN: case OP_ALL: case OP_ANY:
        return false;
    default: break;
    }
    for (uint8_t i = 0; i < n->arity && i < 2; i++)
        if (n->in_id[i] != RAY_OP_NONE && if_cond_per_row(g, op_child(g, n, i), budget))
            return true;
    ray_op_ext_t* ext = find_ext(g, n->id);
    if ((n->opcode == OP_IF || n->opcode == OP_SUBSTR || n->opcode == OP_REPLACE) && ext &&
        ext->third_in != RAY_OP_NONE && if_cond_per_row(g, op_node(g, ext->third_in), budget))
        return true;
    if (n->opcode == OP_CONCAT && ext) {
        uint32_t* trail = (uint32_t*)((char*)(ext + 1));
        for (int i = 2; i < (int)ext->sym; i++)
            if (if_cond_per_row(g, op_node(g, trail[i - 2]), budget)) return true;
    }
    return false;
}

/* No node of the plan reads the `if`'s value: its answer is the plan's
 * answer, and an arm of its own type in it is read by no kernel planned
 * for the `if`'s type (#2536).  A projection places it in its table as
 * it is, and a sort reads it only as one of its keys; another node that
 * holds its inputs in a list (a group, a join, a window, a pivot) counts
 * as a reader. */
static bool if_unread(ray_graph_t* g, const ray_op_t* op) {
    uint32_t id = op->id;
    for (uint32_t i = 0; i < g->node_count; i++) {
        const ray_op_t* n = &g->nodes[i];
        if (n->id == id || (n->flags & OP_FLAG_DEAD)) continue;
        if ((n->arity > 0 && n->in_id[0] == id) || (n->arity > 1 && n->in_id[1] == id)) return false;
    }
    for (uint32_t i = 0; i < g->ext_count; i++) {
        const ray_op_ext_t* e = g->ext_nodes[i];
        if (!e || e->base.id == id) continue;
        switch (e->base.opcode) {
        case OP_SORT:
            for (uint32_t c = 0; c < e->sort.n_cols; c++)
                if (e->sort.columns[c] == id) return false;
            break;
        case OP_GROUP: case OP_JOIN: case OP_WINDOW_JOIN: case OP_WINDOW: case OP_PIVOT:
            return false;
        default:
            if (e->third_in == id) return false;
        }
    }
    return true;
}

/* An arm that reads a column row by row: one value per row, so over a
 * table of one row its one value is that row's, not one value to spread
 * (#2536).  It reads at least one column and every node of it is row-wise;
 * a literal in it is one value. */
#define IF_ARM_DEPTH 32
/* 1: the arm reads a column row by row; 0: it reads none (literals); -1:
 * a node of it is not row-wise; -2: deeper than the walk looks.  *below:
 * the levels under `n`, when the answer is 0 or 1.  A node walked to its
 * end is noted with its answer and its levels, -1 included, so a node the
 * arm shares (a helper's argument, read once per use) is walked once;
 * met again, the note gives the answer the walk would, its depth limit
 * included (#2288).  A walk stopped by the depth is not noted. */
#define IF_ARM_NOT_ROWWISE 0xFF
static int if_arm_per_row_at(ray_graph_t* g, ray_op_t* n, int depth, ray_dag_walk_t* w, int* below) {
    *below = 0;
    if (!n) return -1;
    if (depth > IF_ARM_DEPTH) return -2;
    if (n->opcode == OP_SCAN) return 1;
    uint8_t* room = ray_dag_walk_room(w, g);
    if (room && n->id < w->n && room[n->id]) {
        if (room[n->id] == IF_ARM_NOT_ROWWISE) return -1;
        *below = (room[n->id] & 0x7F) - 1;
        return depth + *below > IF_ARM_DEPTH ? -2 : room[n->id] >> 7;
    }
    if (n->opcode == OP_CONST) {
        ray_op_ext_t* ext = find_ext(g, n->id);
        int r = ext && ext->literal && ray_is_atom(ext->literal) ? 0 : -1;
        if (w->room && n->id < w->n) w->room[n->id] = r ? IF_ARM_NOT_ROWWISE : 1;
        return r;
    }
    bool pass = n->opcode == OP_ALIAS || n->opcode == OP_MATERIALIZE;
    if (!pass && !if_op_rowwise(n->opcode)) return -1;
    int reads = 0, most = 0, b;
    #define ARM_OF(c) do {                                                \
        int r_ = if_arm_per_row_at(g, (c), depth + 1, w, &b);             \
        if (r_ == -1 && w->room && n->id < w->n) w->room[n->id] = IF_ARM_NOT_ROWWISE; \
        if (r_ < 0) return r_;                                            \
        reads |= r_;                                                      \
        if (b + 1 > most) most = b + 1;                                   \
    } while (0)
    if (pass) {
        ARM_OF(op_child(g, n, 0));
    } else {
        for (int k = 0; k < n->arity && k < 2; k++) ARM_OF(op_child(g, n, k));
        if (n->opcode == OP_IF || n->opcode == OP_SUBSTR || n->opcode == OP_REPLACE) {
            ray_op_ext_t* ext = find_ext(g, n->id);
            if (!ext || ext->third_in >= g->node_count) return -1;
            ARM_OF(op_node(g, ext->third_in));
        }
    }
    #undef ARM_OF
    if (w->room && n->id < w->n) w->room[n->id] = (uint8_t)((most + 1) | (reads << 7));
    *below = most;
    return reads;
}

static bool if_arm_per_row(ray_graph_t* g, ray_op_t* n) {
    /* one note for the plan: the walks of all its ifs share it.  A plan
     * that reads no column has no arm that reads one. */
    if (g->if_arm_count != g->node_count) {
        if (g->if_arm_hdr) ray_free(g->if_arm_hdr);
        g->if_arm_hdr = NULL; g->if_arm_room = NULL; g->if_arm_n = 0;
        g->if_arm_count = g->node_count;
        g->if_arm_scan = false;
        for (uint32_t i = 0; i < g->node_count && !g->if_arm_scan; i++)
            g->if_arm_scan = g->nodes[i].opcode == OP_SCAN;
    }
    if (!g->if_arm_scan) return false;
    /* the room is made at the first visit: the plain visits before it
     * would be walked again by each if */
    ray_dag_walk_t w = { g->if_arm_room, g->if_arm_hdr, g->if_arm_n,
                         g->if_arm_hdr ? RAY_DAG_WALK_PLAIN + 1 : RAY_DAG_WALK_PLAIN };
    int below;
    int r = if_arm_per_row_at(g, n, 0, &w, &below);
    g->if_arm_room = w.room; g->if_arm_hdr = w.hdr; g->if_arm_n = w.n;
    return r == 1;
}

/* An arm built only from constants (literals, globals, a helper's) and
 * row-wise builtins over them: its length is its own, not the rows' (#3163).
 * Narrower than "reads no column": an arm with a reduction, such as
 * (+ (sum [1 2]) [1 2 3]), and one of more than *budget nodes answer false
 * and keep the vector's length. */
static bool if_arm_constant(ray_graph_t* g, ray_op_t* n, int* budget) {
    if (!n || --*budget < 0) return false;
    if (n->opcode == OP_CONST) return true;
    if (n->opcode == OP_SCAN || !if_op_rowwise(n->opcode)) return false;
    for (uint8_t i = 0; i < n->arity && i < 2; i++)
        if (!if_arm_constant(g, op_child(g, n, i), budget)) return false;
    ray_op_ext_t* ext = find_ext(g, n->id);
    if (n->opcode == OP_IF || n->opcode == OP_SUBSTR || n->opcode == OP_REPLACE)
        return ext && if_arm_constant(g, op_node(g, ext->third_in), budget);
    if (n->opcode == OP_CONCAT) {
        if (!ext) return false;
        uint32_t* trail = (uint32_t*)((char*)(ext + 1));
        for (int i = 2; i < (int)ext->sym; i++)
            if (!if_arm_constant(g, op_node(g, trail[i - 2]), budget)) return false;
    }
    return true;
}

/* A plain column type: an arm of it stands for itself (#2536). */
static bool if_own_type(int8_t t) {
    switch (t) {
    case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
    case RAY_F32: case RAY_F64:
    case RAY_DATE: case RAY_TIME: case RAY_TIMESTAMP: case RAY_TIMESPAN:
        return true;
    default:
        return false;
    }
}

/* Over a table of one row, does a test of one value (no path from it to
 * a column but through a reduction) take an arm the eager arm gives in its
 * own type: a column read row by row of another plain type than the if's,
 * whose value nothing else reads (#2536)? */
static bool if_one_row_taken_own(ray_graph_t* g, ray_op_t* op, ray_t* cond_v) {
    if (!cond_v || cond_v->type != RAY_BOOL || ray_is_atom(cond_v) || cond_v->len != 1) return false;
    if (!if_own_type(op->out_type)) return false;
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext || ext->third_in >= g->node_count) return false;
    ray_op_t* tk = if_cond_cell(cond_v, 0) ? op_child(g, op, 1) : op_node(g, ext->third_in);
    if (!tk || tk->out_type == op->out_type || !if_own_type(tk->out_type)) return false;
    int budget = 256;
    if (if_cond_per_row(g, op_child(g, op, 0), &budget)) return false;
    return if_arm_per_row(g, tk) && if_unread(g, op);
}

static ray_t* exec_if_eager(ray_graph_t* g, ray_op_t* op, ray_t* cond_in) {
    /* cond = inputs[0], then = inputs[1], else_id stored in ext->third_in */
    ray_t* cond_v = cond_in ? cond_in : exec_node(g, op_child(g, op, 0));
    ray_op_ext_t* ext = find_ext(g, op->id);
    uint32_t else_id = ext->third_in;
    /* A scalar condition takes one arm for every row: an atom, or one
     * cell (a reduction such as `(> (sum v) 0)`; over a one-row table the
     * one row takes that arm too). */
    int untaken = 0;
    if (cond_v && !RAY_IS_ERR(cond_v)) {
        if (ray_is_atom(cond_v))
            untaken = if_cond_atom(cond_v) ? 2 : 1;
        else if (cond_v->len == 1 && if_cond_type_ok(cond_v->type))
            untaken = if_cond_cell(cond_v, 0) ? 2 : 1;
    }
    /* A scalar condition's arm is the answer, as the interpreter's `if`
     * gives it, when it is a column of the planned type: the other arm is
     * never run (#2085), and its length plays no part, so an empty taken
     * arm is the empty column (over no rows too) and a taken arm of
     * another length than the other is not read past (#2085).  A taken
     * arm that is one value needs the other arm's length for the fill. */
    ray_op_t* then_op = op_child(g, op, 1);
    ray_op_t* else_op = op_node(g, else_id);
    ray_t* then_v = untaken == 1 ? NULL : if_exec_arm(g, op, then_op, false, cond_v, 1);
    ray_t* else_v = untaken == 2 ? NULL : if_exec_arm(g, op, else_op, false, cond_v, 0);
    bool refused = g->if_refused;
    bool un_raised = false;
    if (untaken) {
        ray_t* tk = untaken == 1 ? else_v : then_v;
        /* A taken arm that raises is the answer: the other arm is not run,
         * so its error is never the one reported. */
        if (!tk || RAY_IS_ERR(tk)) {
            ray_release(cond_v);
            return tk;
        }
        /* A taken column of another plain type is the answer as it is,
         * as the arm alone gives it, when nothing else reads the `if`:
         * it is not widened to the other arm's type (#2536).  A column of
         * one value is that, not one value to spread, when the arm reads
         * a column row by row: over a table of one row (#2536). */
        if (!ray_is_atom(tk) &&
            (tk->type == op->out_type || (if_own_type(tk->type) && if_own_type(op->out_type))) &&
            (tk->len != 1 || if_arm_per_row(g, untaken == 1 ? else_op : then_op)) &&
            (tk->type == op->out_type || if_unread(g, op))) {
            ray_release(cond_v);
            return tk;
        }
        ray_t* un_v = if_exec_arm(g, op, untaken == 1 ? then_op : else_op, true, cond_v,
                                  untaken == 1 ? 1 : 0);
        if (untaken == 1) then_v = un_v; else else_v = un_v;
        un_raised = !un_v || RAY_IS_ERR(un_v);
    }

    /* the error answered is the first; an arm's value, or the unused
     * arm's error, which the refcount does not track, is freed */
    if (!cond_v || RAY_IS_ERR(cond_v)) {
        if_arm_drop(then_v);
        if_arm_drop(else_v);
        return cond_v;
    }
    if ((!then_v || RAY_IS_ERR(then_v)) &&
        !(untaken == 1 && if_untaken_err(g, &then_v, else_v, refused))) {
        ray_release(cond_v);
        if_arm_drop(else_v);
        return then_v;
    }
    if ((!else_v || RAY_IS_ERR(else_v)) &&
        !(untaken == 2 && if_untaken_err(g, &else_v, then_v, refused))) {
        ray_release(cond_v); ray_release(then_v);
        return else_v;
    }
    if (RAY_UNLIKELY(((then_op->out_type == RAY_LIST) | (else_op->out_type == RAY_LIST)) &&
                     op->out_type != RAY_LIST)) {
        /* copies: the arms' own values are not taken by address, which
         * would keep them in memory on every path */
        ray_t* tv = then_v;
        ray_t* ev = else_v;
        /* a condition of one cell read row by row is a condition per row
         * over one row: no arm of it is untaken */
        int budget = 256;
        int cu = untaken && !ray_is_atom(cond_v) &&
                 if_cond_per_row(g, op_child(g, op, 0), &budget) ? 0 : untaken;
        ray_t* d = if_cell_check(g, op, cond_v, cu, then_op, &tv, else_op, &ev);
        then_v = tv;
        else_v = ev;
        if (d) {
            ray_release(cond_v); ray_release(then_v); ray_release(else_v);
            return d;
        }
    }

    /* The fills below read the condition as one BOOL byte per row.  A scalar
     * condition has one cell, and indexing it per row read past it, so
     * `(if false f 1.0)` returned a mixture of both branches.  A reduction
     * in the condition, such as `(> (count x) 3)`, reaches here as a
     * one-element vector rather than an atom and is the same scalar against
     * vector branches.  A condition of another type, such as `(count x)` or
     * an I64 column, was read byte by byte.  Every such condition becomes a
     * full-length BOOL mask, with is_truthy's rule per cell; the
     * selected arm declines all of them, which is why only this arm
     * mattered. */
    /* A scalar condition's taken arm that is a column (of another type than
     * the `if`'s, or the other arm raised) sets the length, over no rows
     * too, and the other arm is not read: a column of another length in
     * its place is the taken one (#2085). */
    int64_t taken_len = -1;
    if (untaken) {
        ray_t** tk = untaken == 1 ? &else_v : &then_v;
        ray_t** un = untaken == 1 ? &then_v : &else_v;
        if (!ray_is_atom(*tk) && (*tk)->len != 1) {
            taken_len = (*tk)->len;
            if (!ray_is_atom(*un) && (*un)->len != taken_len) {
                ray_release(*un);
                ray_retain(*tk);
                *un = *tk;
            }
        } else if (!un_raised && !ray_is_atom(*un) && (*un)->len != 1) {
            /* One taken value beside a vector of the arm not taken built
             * only from constants and elementwise builtins over them
             * (if_arm_constant, within 256 nodes): its length plays no part
             * and the answer is the one value, as with an atom in its place
             * (#3163).  Any other arm, one that reads a column included,
             * still sets the rows. */
            int budget = 256;
            ray_op_t* arm = untaken == 1 ? then_op : else_op;
            if (if_arm_constant(g, arm, &budget)) {
                ray_release(*un);
                ray_retain(*tk);
                *un = *tk;
            } else if (g->if_filtered_empty && !(*un)->len) {
                /* The empty vector already gives the shape. Unlike the
                 * one-row check, we only need a path to a column outside
                 * a reduction, as in (- x (avg x)). Spread the taken
                 * value over zero rows only on a confirmed read (#3297). */
                budget = 256;
                if (if_cond_per_row(g, arm, &budget) && budget >= 0) taken_len = 0;
            }
        } else if (un_raised && g->table && ray_table_nrows(g->table) > 0) {
            /* One taken value in place of an arm that raised: spread over
             * the rows, as beside a valid column in that place.  Over a
             * table of no rows it stays one value, as beside a valid empty
             * column. */
            taken_len = ray_table_nrows(g->table);
        }
    }
    int64_t branch_len = 1;
    if (!ray_is_atom(then_v) && then_v->len > branch_len) branch_len = then_v->len;
    if (!ray_is_atom(else_v) && else_v->len > branch_len) branch_len = else_v->len;
    if (taken_len >= 0) branch_len = taken_len;
    if (!ray_is_atom(cond_v) && !if_cond_type_ok(cond_v->type)) {
        int8_t ct = cond_v->type;
        g->if_refused = true;
        ray_release(cond_v); ray_release(then_v); ray_release(else_v);
        return ray_error("type", "if: condition must be boolean, numeric or temporal, got %s",
                         ray_type_name(ct));
    }
    bool cond_bcast = ray_is_atom(cond_v) || (cond_v->len == 1 && branch_len > 1) || taken_len >= 0;
    if (cond_bcast || cond_v->type != RAY_BOOL) {
        int64_t n = cond_bcast ? branch_len : cond_v->len;
        ray_t* mask = ray_vec_new(RAY_BOOL, n);
        if (!mask || RAY_IS_ERR(mask)) {
            ray_release(cond_v); ray_release(then_v); ray_release(else_v);
            return mask ? mask : ray_error("oom", NULL);
        }
        uint8_t* m = (uint8_t*)ray_data(mask);
        if (cond_bcast)
            memset(m, ray_is_atom(cond_v) ? if_cond_atom(cond_v)
                                          : if_cond_cell(cond_v, 0), (size_t)n);
        else
            for (int64_t i = 0; i < n; i++) m[i] = if_cond_cell(cond_v, i);
        mask->len = n;
        ray_release(cond_v);
        cond_v = mask;
    }

    int64_t len = cond_v->len;
    bool then_scalar = ray_is_atom(then_v) || (then_v->type > 0 && then_v->len == 1);
    bool else_scalar = ray_is_atom(else_v) || (else_v->type > 0 && else_v->len == 1);
    /* A condition per row takes an arm per row (#1991): an arm of another
     * length that some row needs raises; one that no row needs takes no
     * part, so it does not set the result's length. */
    if (!cond_bcast) {
        bool bad_t = !then_scalar && then_v->len != len;
        bool bad_e = !else_scalar && else_v->len != len;
        /* over no row no arm is taken: the empty column (the fill would
         * read the arm's length of cells past the condition) */
        if ((bad_t || bad_e) && len == 0) {
            ray_release(cond_v); ray_release(then_v); ray_release(else_v);
            ray_t* empty = ray_vec_new(op->out_type, 0);
            return empty ? empty : ray_error("oom", NULL);
        }
        if (bad_t || bad_e) {
            ray_t* err = if_arm_lengths(g, op, cond_v, bad_t, bad_e,
                                        &then_v, &then_scalar, &else_v, &else_scalar);
            if (err) {
                ray_release(cond_v); ray_release(then_v); ray_release(else_v);
                return err;
            }
        }
    }
    if (then_scalar && !else_scalar) len = else_v->len;
    if (!then_scalar) len = then_v->len;

    int8_t out_type = op->out_type;
    ray_t* result = ray_vec_new(out_type, len);
    if (!result || RAY_IS_ERR(result)) {
        ray_release(cond_v); ray_release(then_v); ray_release(else_v);
        return result;
    }
    result->len = len;
    /* Same reason as the selected arm: an atom null is the sentinel value and
     * carries no attr of its own, so without this the sentinel is rendered as
     * an ordinary date or timestamp. */
    if (if_out_has_null(g, op, op_node(g, else_id), then_v, else_v))
        result->attrs |= RAY_ATTR_HAS_NULLS;

    uint8_t* cond_p = (uint8_t*)ray_data(cond_v);

    if (out_type == RAY_STR) {
        if (if_str_text_build(result, cond_p, len, then_v, then_scalar,
                              else_v, else_scalar)) {
            ray_release(cond_v); ray_release(then_v); ray_release(else_v);
            return result;
        }
        /* A SYM side the text build could not read (a symbol appended to
         * its domain after the snapshot) is resolved row by row below, from
         * the branches already materialised. */
        /* Two STR vectors: the result is descriptors only.  Each row takes
         * its side's 16-byte descriptor; pooled strings keep pointing into
         * their pool.  One shared pool (or one side inline-only) is reused
         * as is; two different pools give a pool of exactly the chosen
         * rows' bytes.  Nulls
         * are empty descriptors and travel unchanged.  No per-row append,
         * no rehash; the fill runs on the worker pool. */
        if (!then_scalar && !else_scalar &&
            then_v->type == RAY_STR && else_v->type == RAY_STR &&
            len <= then_v->len && len <= else_v->len) {
            ray_t* then_pool = str_vec_pool_obj(then_v);
            ray_t* else_pool = str_vec_pool_obj(else_v);
            const ray_str_t* t_desc = NULL;
            const ray_str_t* e_desc = NULL;
            const char* t_bytes = NULL;
            const char* e_bytes = NULL;
            str_resolve(then_v, &t_desc, &t_bytes);
            str_resolve(else_v, &e_desc, &e_bytes);
            bool ok = true;
            ray_t* off_hdr = NULL;
            uint32_t* newoff = NULL;
            if (then_pool == else_pool || !then_pool || !else_pool) {
                ray_t* out_pool = then_pool ? then_pool : else_pool;
                if (out_pool && !RAY_IS_ERR(out_pool)) {
                    ray_retain(out_pool);
                    result->str_pool = out_pool;
                }
            } else if (RAY_IS_ERR(then_pool) || RAY_IS_ERR(else_pool)) {
                ok = false;
            } else {
                /* Two pools: a pool of exactly the chosen rows' bytes (a
                 * serial pass assigns the offsets, the fill copies). */
                newoff = (uint32_t*)scratch_alloc(&off_hdr, (size_t)(len > 0 ? len : 1) * sizeof(uint32_t));
                if (!newoff) {
                    ok = false;
                } else {
                    uint64_t run = 0;
                    for (int64_t r = 0; r < len; r++) {
                        const ray_str_t* d = cond_p[r] ? &t_desc[r] : &e_desc[r];
                        if (ray_str_is_inline(d)) continue;
                        newoff[r] = (uint32_t)run;
                        run += d->len;
                    }
                    ray_t* np = (run <= UINT32_MAX) ? ray_alloc(run > 0 ? (size_t)run : 1) : NULL;
                    if (!np || RAY_IS_ERR(np)) {
                        ok = false;
                    } else {
                        np->type = RAY_U8;
                        np->len  = (int64_t)run;
                        result->str_pool = np;
                    }
                }
                if (!ok && off_hdr) { scratch_free(off_hdr); off_hdr = NULL; newoff = NULL; }
            }
            if (ok) {
                if_str_desc_ctx_t dctx = {
                    .cond = cond_p, .t = t_desc, .e = e_desc,
                    .dst = (ray_str_t*)ray_data(result),
                    .newoff = newoff, .t_bytes = t_bytes, .e_bytes = e_bytes,
                    .dst_bytes = result->str_pool ? (char*)ray_data(result->str_pool) : NULL,
                };
                ray_pool_t* pool = ray_pool_get();
                if (ray_pool_par_dispatch_ok(pool, len, RAY_PARALLEL_THRESHOLD))
                    ray_pool_dispatch(pool, if_str_desc_fn, &dctx, len);
                else
                    if_str_desc_fn(&dctx, 0, 0, len);
                if (off_hdr) scratch_free(off_hdr);
                if (ray_vec_may_have_nulls(then_v) || ray_vec_may_have_nulls(else_v))
                    result->attrs |= RAY_ATTR_HAS_NULLS;
                ray_release(cond_v); ray_release(then_v); ray_release(else_v);
                return result;
            }
        }

        /* RAY_STR: resolve each side to string data and ray_str_vec_append.
         * Scalars may be -RAY_STR or RAY_SYM atoms. */
        result->len = 0; /* ray_str_vec_append manages len */
        for (int64_t i = 0; i < len; i++) {
            const char* sp;
            size_t sl;
            if (cond_p[i]) {
                if (then_scalar) {
                    if (then_v->type == -RAY_STR) {
                        sp = ray_str_ptr(then_v);
                        sl = ray_str_len(then_v);
                    } else if (then_v->type == RAY_STR) {
                        sp = ray_str_vec_get(then_v, 0, &sl);
                        if (!sp) { sp = ""; sl = 0; }
                    } else if (RAY_IS_SYM(then_v->type) || then_v->type == -RAY_SYM) {
                        ray_t* s = sym_scalar_str(then_v);
                        sp = s ? ray_str_ptr(s) : "";
                        sl = s ? ray_str_len(s) : 0;
                    } else { sp = ""; sl = 0; }
                } else if (then_v->type == RAY_STR) {
                    sp = ray_str_vec_get(then_v, i, &sl);
                    if (!sp) { sp = ""; sl = 0; }
                } else {
                    /* RAY_SYM column: cell-data, resolve through its domain */
                    ray_t* sa = ray_sym_vec_cell(then_v, i);
                    sp = sa ? ray_str_ptr(sa) : "";
                    sl = sa ? ray_str_len(sa) : 0;
                }
            } else {
                if (else_scalar) {
                    if (else_v->type == -RAY_STR) {
                        sp = ray_str_ptr(else_v);
                        sl = ray_str_len(else_v);
                    } else if (else_v->type == RAY_STR) {
                        sp = ray_str_vec_get(else_v, 0, &sl);
                        if (!sp) { sp = ""; sl = 0; }
                    } else if (RAY_IS_SYM(else_v->type) || else_v->type == -RAY_SYM) {
                        ray_t* s = sym_scalar_str(else_v);
                        sp = s ? ray_str_ptr(s) : "";
                        sl = s ? ray_str_len(s) : 0;
                    } else { sp = ""; sl = 0; }
                } else if (else_v->type == RAY_STR) {
                    sp = ray_str_vec_get(else_v, i, &sl);
                    if (!sp) { sp = ""; sl = 0; }
                } else {
                    /* RAY_SYM column: cell-data, resolve through its domain */
                    ray_t* sa = ray_sym_vec_cell(else_v, i);
                    sp = sa ? ray_str_ptr(sa) : "";
                    sl = sa ? ray_str_len(sa) : 0;
                }
            }
            result = ray_str_vec_append_take(result, sp, sl);
            if (RAY_IS_ERR(result)) break;
        }
    } else {
        /* Fixed-width branches (F64/I64/I32/I16/BOOL/U8/SYM/temporal): one
         * shared elementwise fill, dispatched across the worker pool for
         * large inputs — this op previously ran serial-only, capping every
         * `if`-projection at single-core speed regardless of -c. */
        if_fill_ctx_t fc = {
            .cond = cond_p, .then_v = then_v, .else_v = else_v,
            .then_scalar = then_scalar, .else_scalar = else_scalar,
            .t_f64 = 0.0, .e_f64 = 0.0, .t_i64 = 0, .e_i64 = 0,
            .dst = ray_data(result), .out_type = out_type,
        };
        /* Pre-resolve scalar broadcasts once (serial — SYM scalars may
         * intern, which must never happen inside a pool worker). */
        if (out_type == RAY_SYM) {
            ray_t* serr = NULL;
            if (then_scalar) fc.t_i64 = if_sym_scalar_id(then_v, &serr);
            if (else_scalar) fc.e_i64 = if_sym_scalar_id(else_v, &serr);
            if (serr) {
                ray_release(cond_v); ray_release(then_v); ray_release(else_v);
                ray_release(result);
                return serr;
            }
        } else {
            if (then_scalar) { fc.t_f64 = if_scalar_f64(then_v); fc.t_i64 = if_scalar_int_as(then_v, out_type); }
            if (else_scalar) { fc.e_f64 = if_scalar_f64(else_v); fc.e_i64 = if_scalar_int_as(else_v, out_type); }
        }

        ray_pool_t* pool = ray_pool_get();
        bool par = ray_pool_par_dispatch_ok(pool, len, RAY_PARALLEL_THRESHOLD);
        if_sym_side_t t_side, e_side;
        bool sides_ok = true;
        if (out_type == RAY_SYM) {
            /* Both inits run (each zeroes its side) so both frees are safe. */
            bool t_ok = if_sym_side_init(&t_side, then_scalar ? NULL : then_v, len);
            bool e_ok = if_sym_side_init(&e_side, else_scalar ? NULL : else_v, len);
            sides_ok = t_ok && e_ok;
            fc.t_side = &t_side;
            fc.e_side = &e_side;
        }
        if (!sides_ok) {
            if (out_type == RAY_SYM) { if_sym_side_free(&t_side); if_sym_side_free(&e_side); }
            ray_release(cond_v); ray_release(then_v); ray_release(else_v);
            ray_release(result);
            return ray_error("oom", NULL);
        }
        if (par && out_type == RAY_SYM) {
            /* Vector STR sides intern per element — serial only.  A SYM
             * column side is dispatch-safe once every position the fill
             * will read has a runtime id (sym.c frozen-table rule: no
             * interning inside a worker) — resolve those here, serially,
             * and only those; the column's whole vocabulary is never
             * interned. */
            ray_t* sides[2] = { then_scalar ? NULL : then_v,
                                else_scalar ? NULL : else_v };
            for (int s = 0; s < 2 && par; s++) {
                if (!sides[s]) continue;
                if (sides[s]->type != RAY_SYM) { par = false; break; }
            }
            if (par) {
                if_sym_side_prepare(&t_side, cond_p, len, 1);
                if_sym_side_prepare(&e_side, cond_p, len, 0);
                fc.sides_prepared = true;
            }
        }
        if (par)
            ray_pool_dispatch(pool, if_fill_par_fn, &fc, len);
        else
            if_fill_range(&fc, 0, len);
        if (out_type == RAY_SYM) {
            ray_t* serr = if_sym_side_error(&t_side);
            if (!serr) serr = if_sym_side_error(&e_side);
            if_sym_side_free(&t_side); if_sym_side_free(&e_side);
            if (serr) {
                ray_release(cond_v); ray_release(then_v); ray_release(else_v);
                ray_release(result);
                return serr;
            }
        }
    }

    ray_release(cond_v); ray_release(then_v); ray_release(else_v);
    return result;
}

static bool if_type_is_text(int8_t t) { return t == RAY_STR || t == RAY_SYM; }

/* Is an arm of the `if` `op` typed LIST, a cell of a LIST column, in an
 * `if` of another type? */
static __attribute__((noinline, cold)) bool if_op_has_cell_arm(ray_graph_t* g, ray_op_t* op) {
    if (op->out_type == RAY_LIST) return false;
    ray_op_t* t_arm = op_child(g, op, 1);
    if (t_arm && t_arm->out_type == RAY_LIST) return true;
    ray_op_ext_t* x_ext = find_ext(g, op->id);
    ray_op_t* e_arm = x_ext ? op_node(g, x_ext->third_in) : NULL;
    return e_arm && e_arm->out_type == RAY_LIST;
}

/* A branch that can stand in a text result: a text column or literal, a
 * boxed list, an untyped node, or a null literal such as `0N`, which the
 * fills write as the text null. */
static bool if_branch_text_ok(ray_graph_t* g, ray_op_t* b) {
    if (!b) return true;
    int8_t t = b->out_type;
    if (t <= 0 || t == RAY_LIST || if_type_is_text(t)) return true;
    if (b->opcode == OP_CONST) {
        ray_op_ext_t* ext = find_ext(g, b->id);
        if (ext && ext->literal && ray_is_atom(ext->literal) &&
            RAY_ATOM_IS_NULL(ext->literal))
            return true;
    }
    return false;
}

/* Is `op`, an OP_IF, a text result with an arm that is not text, which
 * exec_if refuses (branches mix)? */
bool ray_if_text_mix(ray_graph_t* g, ray_op_t* op) {
    if (!if_type_is_text(op->out_type)) return false;
    ray_op_ext_t* ext = find_ext(g, op->id);
    return !if_branch_text_ok(g, op_child(g, op, 1)) ||
           !if_branch_text_ok(g, ext ? op_node(g, ext->third_in) : NULL);
}

ray_t* exec_if(ray_graph_t* g, ray_op_t* op) {
    /* A text result with a non-text branch has no column type: the fills
     * read the numbers as string descriptors or symbol ids and returned
     * garbage, e.g. `(if (< x 3) s x)` with s SYM and x I64. */
    if (if_type_is_text(op->out_type)) {
        ray_op_t* then_op = op_child(g, op, 1);
        ray_op_ext_t* ext = find_ext(g, op->id);
        ray_op_t* else_op = ext ? op_node(g, ext->third_in) : NULL;
        int8_t tt = then_op ? then_op->out_type : 0;
        int8_t et = else_op ? else_op->out_type : 0;
        if (!if_branch_text_ok(g, then_op) || !if_branch_text_ok(g, else_op)) {
            g->if_refused = true;
            return ray_error("type", "if: branches mix %s and %s",
                             ray_type_name(tt), ray_type_name(et));
        }
    }
    ray_t* cond_v = exec_node(g, op_child(g, op, 0));
    if (!cond_v || RAY_IS_ERR(cond_v)) return cond_v;

    /* an arm that gives a cell of a LIST column is checked in the eager
     * arm, which reads it whole (if_cell_check); only a plan that holds
     * such an `if` (g->if_cell) looks */
    ray_t* selected = RAY_UNLIKELY(g->if_cell) && if_op_has_cell_arm(g, op)
                    ? NULL : exec_if_selected(g, op, cond_v);
    if (selected) {
        ray_release(cond_v);
        return selected;
    }

    /* the condition is handed on, not evaluated twice */
    return exec_if_eager(g, op, cond_v);
}

/* Fold the null-mask words [nullw, nullw+null_words) into a running hash.
 * Mirrors group.c's ght_hash_null_words (file-local there, so pivot.c
 * carries its own copy): an all-zero word contributes nothing, so the
 * single-word (<=64-key) case is byte-identical to the historical
 * `if (idx_nmask) combine` this replaces. */
static inline uint64_t pivot_hash_null_words(uint64_t h, const int64_t* nullw,
                                             uint32_t null_words) {
    for (uint32_t w = 0; w < null_words; w++)
        if (nullw[w]) h = ray_hash_combine(h, ray_hash_i64(nullw[w]));
    return h;
}

/* ============================================================================
 * exec_pivot — single-pass hash-aggregated pivot table
 *
 * Groups by (index_cols, pivot_col), aggregates value_col, then unstacks
 * pivot values into separate output columns.
 * ============================================================================ */

/* Positions 0..n-1 in ascending order of first[], ties in position order
 * (a bottom-up merge sort); `buf` holds 2n entries, the result is one half
 * of it. */
static const uint32_t* pivot_order_by_first(const int64_t* first, uint32_t n, uint32_t* buf) {
    uint32_t* src = buf; uint32_t* dst = buf + n;
    for (uint32_t i = 0; i < n; i++) src[i] = i;
    for (uint32_t w = 1; w < n; w *= 2) {
        for (uint32_t lo = 0; lo < n; lo += 2 * w) {
            uint32_t mid = lo + w < n ? lo + w : n;
            uint32_t hi  = lo + 2 * w < n ? lo + 2 * w : n;
            uint32_t a = lo, b = mid, o = lo;
            while (a < mid && b < hi) dst[o++] = (first[src[b]] < first[src[a]]) ? src[b++] : src[a++];
            while (a < mid) dst[o++] = src[a++];
            while (b < hi)  dst[o++] = src[b++];
        }
        uint32_t* t = src; src = dst; dst = t;
    }
    return src;
}

/* Segment count of a parted table = length of any parted column's segs array
 * (mirrors build_segment_table exec.c). */
static int64_t pivot_parted_seg_count(ray_t* tbl) {
    int64_t nc = ray_table_ncols(tbl);
    for (int64_t c = 0; c < nc; c++) {
        ray_col_meta_t m;
        if (ray_table_col_meta_idx(tbl, c, &m) && RAY_IS_PARTED(m.type)) return m.n_segs;
    }
    return 0;
}

static bool pivot_table_has_parted_col(ray_t* tbl) {
    int64_t nc = ray_table_ncols(tbl);
    for (int64_t c = 0; c < nc; c++) {
        ray_col_meta_t m;
        if (ray_table_col_meta_idx(tbl, c, &m) &&
            (RAY_IS_PARTED(m.type) || m.type == RAY_MAPCOMMON))
            return true;
    }
    return false;
}

/* A parted table as one in-RAM table: every segment concatenated in order.
 * NULL when `tbl` has no parted column (the caller keeps `tbl`), else a new
 * reference or an error.  pivot (tblop.c) flattens before it picks a route,
 * so both routes and their column-type gates see the base types. */
ray_t* pivot_flatten_parted(ray_t* tbl) {
    if (!pivot_table_has_parted_col(tbl)) return NULL;
    int64_t nseg = pivot_parted_seg_count(tbl);
    if (nseg <= 0) return ray_table_new(0);
    /* All segment tables first, then one merge that copies each once:
     * merging into a running result re-copied it per segment. */
    ray_t* parts_hdr = NULL;
    ray_t** parts = (ray_t**)scratch_alloc(&parts_hdr, (size_t)nseg * sizeof(ray_t*));
    if (!parts) return ray_error("oom", NULL);
    for (int64_t s = 0; s < nseg; s++) {
        ray_t* seg = build_segment_table(tbl, (int32_t)s);
        if (!seg || RAY_IS_ERR(seg)) {
            for (int64_t j = 0; j < s; j++) ray_release(parts[j]);
            scratch_free(parts_hdr);
            return seg ? seg : ray_error("oom", NULL);
        }
        parts[s] = seg;
    }
    ray_t* flat = ray_result_merge_n(parts, nseg);
    for (int64_t j = 0; j < nseg; j++) ray_release(parts[j]);
    scratch_free(parts_hdr);
    return flat ? flat : ray_error("oom", NULL);
}

ray_t* exec_pivot(ray_graph_t* g, ray_op_t* op, ray_t* tbl) {
    if (!tbl || RAY_IS_ERR(tbl)) return tbl;

    /* Parted-input guard: exec_pivot fetches columns via ray_table_col and
     * indexes them by row up to ray_table_nrows.  A raw RAY_PARTED/MAPCOMMON
     * column (whose data is a tiny segs array, not nrows elements) would be
     * indexed out of bounds.  pivot flattens first; this keeps the op safe
     * on any other input.  A flat table has no parted column, so the
     * recursive call falls straight through this guard (one level). */
    ray_t* flat = pivot_flatten_parted(tbl);
    if (flat) {
        if (RAY_IS_ERR(flat)) return flat;
        ray_t* r = exec_pivot(g, op, flat);
        ray_release(flat);
        return r;
    }

    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "pivot: the plan node has no extension");

    uint32_t n_idx  = ext->pivot.n_index;
    uint16_t agg_op = ext->pivot.agg_op;
    int64_t nrows   = ray_table_nrows(tbl);

    /* n_idx is USER-DATA-sized (the index-arg vector's length, tblop.c's
     * pivot_fn_impl), not AST-bounded — task 6 lifts both this function's
     * own former n_keys > 8 gate and tblop.c's caller-side check (the ght
     * layout below spills to a heap block for n_keys > 8, same mechanism
     * group.c's exec_group_run already relies on), so a caller can drive
     * n_idx into the millions.  A stack VLA at that size is a stack-clash
     * SIGSEGV waiting to happen; heap-carve instead.  One consolidated
     * block holds all six per-index/per-key arrays below (idx_vecs,
     * key_data, key_vecs — pointer-sized, placed first so every array
     * after the first stays 8-byte aligned — then idx_wide, key_types,
     * key_attrs, the byte-sized ones); freed on every exit from here to
     * pivot_cleanup below.  n_idx_cap floors n_idx at 1 (an index-less
     * pivot is legal — grouping by the pivot column alone), n_keys = n_idx
     * + 1 is already >= 1. */
    uint32_t n_idx_cap = n_idx ? n_idx : 1;
    uint32_t n_keys = n_idx + 1;
    size_t key_ptr_bytes  = (size_t)n_idx_cap * sizeof(ray_t*)   /* idx_vecs */
                          + (size_t)n_keys   * sizeof(void*)     /* key_data */
                          + (size_t)n_keys   * sizeof(ray_t*);   /* key_vecs */
    size_t key_byte_bytes = (size_t)n_idx_cap * sizeof(bool)     /* idx_wide */
                          + (size_t)n_keys   * sizeof(int8_t)    /* key_types */
                          + (size_t)n_keys   * sizeof(uint8_t);  /* key_attrs */
    ray_t* key_hdr = NULL;
    uint8_t* key_base = (uint8_t*)scratch_alloc(&key_hdr, key_ptr_bytes + key_byte_bytes);
    if (!key_base) return ray_error("oom", NULL);
    ray_t**  idx_vecs  = (ray_t**)key_base;
    void**   key_data  = (void**)(idx_vecs + n_idx_cap);
    ray_t**  key_vecs  = (ray_t**)(key_data + n_keys);
    bool*    idx_wide  = (bool*)(key_vecs + n_keys);
    int8_t*  key_types = (int8_t*)(idx_wide + n_idx_cap);
    uint8_t* key_attrs = (uint8_t*)(key_types + n_keys);
    memset(idx_wide, 0, (size_t)n_idx_cap * sizeof(bool));

    for (uint32_t i = 0; i < n_idx; i++) {
        ray_op_ext_t* ie = find_ext(g, ext->pivot.index_cols[i]);
        idx_vecs[i] = (ie && ie->base.opcode == OP_SCAN)
                     ? ray_table_col(tbl, ie->sym) : NULL;
        if (idx_vecs[i] && RAY_IS_ERR(idx_vecs[i])) {
            ray_t* err = idx_vecs[i];
            scratch_free(key_hdr);
            return err;
        }
        if (!idx_vecs[i]) { scratch_free(key_hdr); return ray_error("domain", "pivot: index column not found"); }
    }

    ray_op_ext_t* pe = find_ext(g, ext->pivot.pivot_col);
    ray_t* pcol = (pe && pe->base.opcode == OP_SCAN)
                ? ray_table_col(tbl, pe->sym) : NULL;
    if (pcol && RAY_IS_ERR(pcol)) { scratch_free(key_hdr); return pcol; }
    if (!pcol) { scratch_free(key_hdr); return ray_error("domain", "pivot: pivot column not found"); }

    ray_op_ext_t* ve = find_ext(g, ext->pivot.value_col);
    ray_t* vcol = (ve && ve->base.opcode == OP_SCAN)
                ? ray_table_col(tbl, ve->sym) : NULL;
    if (vcol && RAY_IS_ERR(vcol)) { scratch_free(key_hdr); return vcol; }
    if (!vcol) { scratch_free(key_hdr); return ray_error("domain", "pivot: value column not found"); }

    if (nrows == 0) { scratch_free(key_hdr); return ray_table_new(0); }

    /* Combined keys: index_cols + pivot_col.  No count cap — the ght
     * layout below (ght_compute_layout) spills to an owned heap block
     * whenever n_keys exceeds its GHT_INLINE (8) inline capacity; its own
     * key-stride budget (uint16 byte offsets) is the only remaining limit,
     * unreachable at any index-column count a real table could carry. */
    for (uint32_t k = 0; k < n_idx; k++)
        idx_wide[k] = (idx_vecs[k]->type == RAY_GUID);
    bool pvt_wide = (pcol->type == RAY_GUID);

    for (uint32_t k = 0; k < n_idx; k++) {
        key_data[k]  = ray_data(idx_vecs[k]);
        key_types[k] = idx_vecs[k]->type;
        key_attrs[k] = idx_vecs[k]->attrs;
        key_vecs[k]  = idx_vecs[k];
    }
    key_data[n_idx]  = ray_data(pcol);
    key_types[n_idx] = pcol->type;
    key_attrs[n_idx] = pcol->attrs;
    key_vecs[n_idx]  = pcol;

    /* Single agg input: value column */
    ray_t* agg_vecs[1] = { vcol };
    uint16_t agg_ops[1] = { agg_op };

    /* Compute need_flags for the agg op */
    uint8_t need_flags = GHT_NEED_SUM; /* always need sum (used for FIRST/LAST too) */
    if (agg_op == OP_MIN) need_flags |= GHT_NEED_MIN;
    if (agg_op == OP_MAX) need_flags |= GHT_NEED_MAX;
    /* Integer avg divides the exact 128-bit sum (high words in off_sum_hi),
     * like every group engine — never a wrapped int64. */
    if (agg_op == OP_AVG && (vcol->type == RAY_I64 || vcol->type == RAY_TIMESTAMP ||
                             (vcol->type != RAY_F64 && vcol->type != RAY_F32 &&
                              nrows >= ((int64_t)1 << 31))))
        need_flags |= GHT_NEED_SUM128;

    /* n_keys/n_aggs are no longer capped: ght_compute_layout spills to an
     * owned heap block (ly.spill_hdr) whenever n_keys exceeds GHT_INLINE
     * (8) — the same path group.c's exec_group_run already exercises.
     * ght_layout_free(&ly) is therefore no longer always a no-op past this
     * point; every exit below (early return AND pivot_cleanup) must call
     * it exactly once so a spilled layout's heap block is never leaked. */
    ght_layout_t ly;
    /* key_vecs = NULL: pivot must NOT get the null-mask elision.  Its ingest
     * reads the key region's null word RAW (`keys[n_keys + pvt_null_word]`
     * below) to detect a null pivot key, so the layout needs null_words >= 1.
     * Passing NULL is what keeps it. */
    if (!ght_compute_layout(&ly, n_keys, 1, agg_vecs, NULL,
                            need_flags, agg_ops, key_types, NULL)) {
        scratch_free(key_hdr);
        return ray_error("limit", "pivot: key stride budget exceeded");
    }

    /* Hash-aggregate all rows via the shared radix pipeline — parallel
     * across thread-pool workers for n_scan ≥ RAY_PARALLEL_THRESHOLD,
     * sequential single-HT for smaller inputs. */
    ray_progress_update("pivot", "hash-aggregate", 0, (uint64_t)nrows);
    pivot_ingest_t pg;
    if (!pivot_ingest_run(&pg, &ly, key_data, key_types, key_attrs,
                          key_vecs, agg_vecs, nrows)) {
        pivot_ingest_free(&pg);
        ght_layout_free(&ly);
        scratch_free(key_hdr);
        return ray_error("oom", NULL);
    }
    ray_progress_update("pivot", "dedupe", 0, (uint64_t)pg.total_grps);
    if (ray_interrupted()) {
        pivot_ingest_free(&pg);
        ght_layout_free(&ly);
        scratch_free(key_hdr);
        return ray_error("cancel", "interrupted");
    }
    uint32_t grp_count = pg.total_grps;
    if (grp_count == 0) {
        pivot_ingest_free(&pg);
        ght_layout_free(&ly);
        scratch_free(key_hdr);
        return ray_table_new(0);
    }

    /* Pass 2: Collect distinct pivot values and distinct index keys.
     * Each group row layout: [hash:8][key0:8]...[keyN-1:8][null_word0:8]
     * ...[null_wordM-1:8][accum...] where the keys region holds n_idx
     * index keys + 1 pivot key, followed by the ceil(n_keys/64) key-null
     * mask words written by group_rows_range (ly.null_words; Task 3). */

    /* A null pivot key is one more pivot value: its rows make one column,
     * named by the type's null (pivot_col_names), as the generic route
     * gives it.  pv_null is its position, UINT32_MAX until a group has it.
     * The pivot key is the LAST of the n_keys keys, at bit position n_idx —
     * word-indexed per the Task-3/4 convention (word k>>6, bit k&63; the
     * unsigned-shift idiom sidesteps UB at bit 63) since n_idx can now
     * exceed 63 (pivot's own admission gate lifts along with the ght-path
     * key gate this migration also lifts — the two are no longer
     * independent facts once BOTH caps are gone). */
    const uint32_t null_words     = ly.null_words;
    const uint32_t pvt_null_word  = n_idx >> 6;
    const int64_t  pvt_null_bit   = (int64_t)((uint64_t)1 << (n_idx & 63));

    /* Radix partitioning is an execution detail: positions are handed out
     * in the order a value's or index tuple's earliest source row appears,
     * so the pivot columns and the index rows come out in first-seen order
     * whatever the partition or task-claim order was (group-by orders its
     * output the same way).  Both walks below stay linear over the
     * partitions; the earliest row per position is tracked as they go and
     * the positions are renumbered once at the end. */
    ray_t* pv_first_hdr = NULL;
    uint32_t pv_first_cap = 64;
    int64_t* pv_first = (int64_t*)scratch_alloc(&pv_first_hdr, pv_first_cap * sizeof(int64_t));
    if (!pv_first) { pivot_ingest_free(&pg); ght_layout_free(&ly); scratch_free(key_hdr); return ray_error("oom", NULL); }
    /* Collect distinct pivot values */
    uint32_t pv_cap = 64, pv_count = 0;
    ray_t* pv_hdr = NULL;
    int64_t* pv_vals = (int64_t*)scratch_alloc(&pv_hdr, pv_cap * sizeof(int64_t));
    if (!pv_vals) { scratch_free(pv_first_hdr); pivot_ingest_free(&pg); ght_layout_free(&ly); scratch_free(key_hdr); return ray_error("oom", NULL); }

    const char* pvt_base = pvt_wide ? (const char*)key_data[n_idx] : NULL;
    uint32_t pv_null = UINT32_MAX;

    /* Map: group_id -> (ix_row, pv_idx) for result cell placement, after
     * nw_tmp: a null pivot key's group's index null words (8-byte words
     * first, so both stay aligned).  The pivot position is known as the
     * values are collected below, the index row in the pass after. */
    ray_t* map_hdr = NULL;
    int64_t* nw_tmp = (int64_t*)scratch_alloc(&map_hdr,
        (size_t)null_words * sizeof(int64_t) + (size_t)grp_count * 2 * sizeof(uint32_t));
    uint32_t* grp_ix  = nw_tmp ? (uint32_t*)(nw_tmp + null_words) : NULL;
    /* Pivot values by hash: slot -> position in pv_vals, empty = UINT32_MAX.
     * A scan of the values found so far made this groups x values. */
    uint32_t pvh_cap = 128;
    ray_t* pvh_hdr = NULL;
    uint32_t* pvh = grp_ix ? (uint32_t*)scratch_alloc(&pvh_hdr, pvh_cap * sizeof(uint32_t)) : NULL;
    if (!pvh) {
        scratch_free(map_hdr); scratch_free(pv_hdr); scratch_free(pv_first_hdr);
        pivot_ingest_free(&pg); ght_layout_free(&ly); scratch_free(key_hdr);
        return ray_error("oom", NULL);
    }
    memset(pvh, 0xFF, pvh_cap * sizeof(uint32_t));
    uint32_t* grp_pv = grp_ix + grp_count;
#define PIVOT_PV_HASH(v) (pvt_wide ? ray_hash_bytes(pvt_base + (size_t)(v) * 16, 16) \
                                   : ray_hash_i64(v))
    for (uint32_t _p = 0; _p < pg.n_parts; _p++) {
        group_ht_t* ph = &pg.part_hts[_p];
        uint32_t pcount = ph->grp_count;
        uint32_t gi_base = pg.part_offsets[_p];
        for (uint32_t gi_local = 0; gi_local < pcount; gi_local++) {
            const char* row = ph->rows + (size_t)gi_local * pg.row_stride;
            const int64_t* rkeys = (const int64_t*)(row + 8);
            bool pnull = (rkeys[n_keys + pvt_null_word] & pvt_null_bit) != 0;
            int64_t pval = rkeys[n_idx];
            int64_t gfirst;
            memcpy(&gfirst, row + ly.off_group_first, 8);
            uint32_t found = UINT32_MAX;
            uint32_t slot = 0;
            if (pnull) {
                found = pv_null;
            } else {
                slot = (uint32_t)PIVOT_PV_HASH(pval) & (pvh_cap - 1);
                for (uint32_t e; (e = pvh[slot]) != UINT32_MAX; slot = (slot + 1) & (pvh_cap - 1)) {
                    if (pvt_wide ? memcmp(pvt_base + (size_t)pv_vals[e] * 16,
                                          pvt_base + (size_t)pval * 16, 16) == 0
                                 : pv_vals[e] == pval) { found = e; break; }
                }
            }
            if (found != UINT32_MAX) {
                if (gfirst < pv_first[found]) pv_first[found] = gfirst;
            } else {
                if (pv_count >= pv_cap) {
                    uint32_t new_cap = pv_cap * 2;
                    int64_t* new_pv = (int64_t*)scratch_realloc(&pv_hdr,
                        pv_cap * sizeof(int64_t), new_cap * sizeof(int64_t));
                    int64_t* new_pf = new_pv ? (int64_t*)scratch_realloc(&pv_first_hdr,
                        pv_first_cap * sizeof(int64_t), new_cap * sizeof(int64_t)) : NULL;
                    if (!new_pv || !new_pf) { scratch_free(pvh_hdr); scratch_free(map_hdr); scratch_free(pv_hdr); scratch_free(pv_first_hdr); pivot_ingest_free(&pg); ght_layout_free(&ly); scratch_free(key_hdr); return ray_error("oom", NULL); }
                    pv_vals = new_pv; pv_first = new_pf;
                    pv_cap = new_cap; pv_first_cap = new_cap;
                }
                found = pv_count;
                if (pnull) pv_null = pv_count;
                pv_first[pv_count] = gfirst;
                pv_vals[pv_count++] = pval;
                if (!pnull) {
                    pvh[slot] = found;
                    /* keep the table at most half full */
                    if ((uint64_t)pv_count * 2 > pvh_cap) {
                        uint32_t new_cap = pvh_cap * 2;
                        ray_t* nh_hdr = NULL;
                        uint32_t* nh = (uint32_t*)scratch_alloc(&nh_hdr, (size_t)new_cap * sizeof(uint32_t));
                        if (!nh) { scratch_free(pvh_hdr); scratch_free(map_hdr); scratch_free(pv_hdr); scratch_free(pv_first_hdr); pivot_ingest_free(&pg); ght_layout_free(&ly); scratch_free(key_hdr); return ray_error("oom", NULL); }
                        memset(nh, 0xFF, (size_t)new_cap * sizeof(uint32_t));
                        for (uint32_t e = 0; e < pv_count; e++) {
                            if (e == pv_null) continue;
                            uint32_t ns = (uint32_t)PIVOT_PV_HASH(pv_vals[e]) & (new_cap - 1);
                            while (nh[ns] != UINT32_MAX) ns = (ns + 1) & (new_cap - 1);
                            nh[ns] = e;
                        }
                        scratch_free(pvh_hdr);
                        pvh_hdr = nh_hdr; pvh = nh; pvh_cap = new_cap;
                    }
                }
            }
            grp_pv[gi_base + gi_local] = found;
        }
    }
#undef PIVOT_PV_HASH
    scratch_free(pvh_hdr);

    /* Collect distinct index keys.
     * Flat append-only entry array + secondary open-addressed HT keyed by
     * the hash of (idx_keys + idx_null_words). The HT makes phase2 dedupe
     * O(grp_count) instead of the previous O(grp_count * ix_count)
     * linear scan which hung on large pivots.
     * Entry layout: [hash:8 | idx_keys:8*n_idx | idx_null_words:8*null_words].
     * Widened from a single trailing null word (Task-3 carryover finding):
     * a single word only ever compared/hashed/stored bits 0..63, silently
     * conflating two index tuples that agree on keys/nulls < 64 but differ
     * in a null bit >= 64 (index key 64+) into one dedupe entry — the
     * 65-index cell caught the clobber. */
    uint32_t ix_cap = 256, ix_count = 0;
    ray_t* ix_hdr = NULL;
    size_t ix_entry = 8 + (size_t)n_idx * 8 + (size_t)null_words * 8;
    char* ix_rows = (char*)scratch_alloc(&ix_hdr, ix_cap * ix_entry);
    if (!ix_rows) { scratch_free(map_hdr); scratch_free(pv_first_hdr); scratch_free(pv_hdr); pivot_ingest_free(&pg); ght_layout_free(&ly); scratch_free(key_hdr); return ray_error("oom", NULL); }
    ray_t* ix_first_hdr = NULL;
    int64_t* ix_first = (int64_t*)scratch_alloc(&ix_first_hdr, ix_cap * sizeof(int64_t));
    if (!ix_first) { scratch_free(map_hdr); scratch_free(ix_hdr); scratch_free(pv_first_hdr); scratch_free(pv_hdr); pivot_ingest_free(&pg); ght_layout_free(&ly); scratch_free(key_hdr); return ray_error("oom", NULL); }

    /* Secondary HT: hash slot -> ix_row index; empty = UINT32_MAX. */
    uint32_t ix_ht_cap = 256;
    while (ix_ht_cap < (uint32_t)grp_count * 2 && ix_ht_cap < (1u << 30)) ix_ht_cap <<= 1;
    ray_t* ix_ht_hdr = NULL;
    uint32_t* ix_ht = (uint32_t*)scratch_alloc(&ix_ht_hdr, ix_ht_cap * sizeof(uint32_t));
    if (!ix_ht) {
        scratch_free(map_hdr); scratch_free(ix_hdr); scratch_free(pv_hdr); pivot_ingest_free(&pg); ght_layout_free(&ly);
        scratch_free(key_hdr);
        scratch_free(ix_first_hdr); scratch_free(pv_first_hdr);
        return ray_error("oom", NULL);
    }
    memset(ix_ht, 0xFF, ix_ht_cap * sizeof(uint32_t));
    uint32_t ix_ht_mask = ix_ht_cap - 1;

    for (uint32_t _p = 0; _p < pg.n_parts; _p++) {
        group_ht_t* ph = &pg.part_hts[_p];
        uint32_t pcount = ph->grp_count;
        uint32_t gi_base = pg.part_offsets[_p];
        /* Progress tick at each partition boundary — time-gated so
         * 256 small partitions do not spam the callback. */
        ray_progress_update(NULL, NULL, gi_base, (uint64_t)grp_count);
        for (uint32_t gi_local = 0; gi_local < pcount; gi_local++) {
            uint32_t gi = gi_base + gi_local;
            const char* row = ph->rows + (size_t)gi_local * pg.row_stride;
            const int64_t* keys = (const int64_t*)(row + 8);
            bool pnull = (keys[n_keys + pvt_null_word] & pvt_null_bit) != 0;
            int64_t gfirst;
            memcpy(&gfirst, row + ly.off_group_first, 8);
        /* Index-key null words: keys[n_keys .. n_keys+null_words), with the
         * pivot key's own null bit (position n_idx, word pvt_null_word)
         * cleared when it is set, so a row with a null pivot value finds
         * the index row of its index keys.  Per group, not per row. */
        const int64_t* idx_nwords = keys + n_keys;
        if (pnull) {
            memcpy(nw_tmp, idx_nwords, (size_t)null_words * 8);
            nw_tmp[pvt_null_word] &= ~pvt_null_bit;
            idx_nwords = nw_tmp;
        }

        /* Hash index keys only (exclude pivot key) + null words.
         * Wide keys (GUID) resolve actual bytes via key_data[k]. */
        uint64_t ih = 0;
        for (uint32_t k = 0; k < n_idx; k++) {
            uint64_t kh;
            if (idx_wide[k]) {
                const char* base = (const char*)key_data[k];
                kh = ray_hash_bytes(base + (size_t)keys[k] * 16, 16);
            } else if (key_types[k] == RAY_F64) {
                double kd;                          /* F64 key bits live in the i64 slot; */
                memcpy(&kd, &keys[k], sizeof kd);   /* memcpy bit-cast is aliasing-safe   */
                kh = ray_hash_f64(kd);
            } else {
                kh = ray_hash_i64(keys[k]);
            }
            ih = (k == 0) ? kh : ray_hash_combine(ih, kh);
        }
        ih = pivot_hash_null_words(ih, idx_nwords, null_words);

        /* Open-addressed HT probe. On match, reuse; else insert. */
        uint32_t ix_row = UINT32_MAX;
        uint32_t slot = (uint32_t)(ih & ix_ht_mask);
        for (;;) {
            uint32_t ent = ix_ht[slot];
            if (ent == UINT32_MAX) break; /* empty → insert below */
            const char* ix_entry_p = ix_rows + (size_t)ent * ix_entry;
            if (*(const uint64_t*)ix_entry_p == ih) {
                const int64_t* ekeys = (const int64_t*)(ix_entry_p + 8);
                bool eq = true;
                for (uint32_t k = 0; k < n_idx && eq; k++) {
                    if (idx_wide[k]) {
                        const char* base = (const char*)key_data[k];
                        eq = (memcmp(base + (size_t)ekeys[k] * 16,
                                      base + (size_t)keys[k] * 16, 16) == 0);
                    } else {
                        eq = (ekeys[k] == keys[k]);
                    }
                }
                if (eq) {
                    const int64_t* ent_nwords = (const int64_t*)(ix_entry_p + 8 + (size_t)n_idx * 8);
                    eq = (memcmp(ent_nwords, idx_nwords, (size_t)null_words * 8) == 0);
                }
                if (eq) { ix_row = ent; if (gfirst < ix_first[ent]) ix_first[ent] = gfirst; break; }
            }
            slot = (slot + 1) & ix_ht_mask;
        }
        if (ix_row == UINT32_MAX) {
            if (ix_count >= ix_cap) {
                uint32_t new_cap = ix_cap * 2;
                char* new_rows = (char*)scratch_realloc(&ix_hdr,
                    ix_cap * ix_entry, new_cap * ix_entry);
                if (!new_rows) {
                    scratch_free(map_hdr); scratch_free(ix_ht_hdr);
                    scratch_free(pv_hdr); pivot_ingest_free(&pg); ght_layout_free(&ly);
                    scratch_free(key_hdr);
                    scratch_free(ix_first_hdr); scratch_free(pv_first_hdr);
                    return ray_error("oom", NULL);
                }
                int64_t* new_first = (int64_t*)scratch_realloc(&ix_first_hdr,
                    ix_cap * sizeof(int64_t), new_cap * sizeof(int64_t));
                if (!new_first) {
                    scratch_free(map_hdr); scratch_free(ix_ht_hdr); scratch_free(ix_first_hdr);
                    scratch_free(ix_hdr); scratch_free(pv_first_hdr); scratch_free(pv_hdr);
                    pivot_ingest_free(&pg); ght_layout_free(&ly); scratch_free(key_hdr);
                    return ray_error("oom", NULL);
                }
                ix_first = new_first;
                ix_rows = new_rows;
                ix_cap = new_cap;
            }
            ix_row = ix_count++;
            ix_first[ix_row] = gfirst;
            char* dst = ix_rows + (size_t)ix_row * ix_entry;
            *(uint64_t*)dst = ih;
            memcpy(dst + 8, keys, (size_t)n_idx * 8);
            memcpy(dst + 8 + (size_t)n_idx * 8, idx_nwords, (size_t)null_words * 8);
            ix_ht[slot] = ix_row;
        }

            grp_ix[gi] = ix_row;
        }
    }

    /* Pass 3: Build output table */
    /* Renumber: rank pivot values and index rows by their earliest source
     * row, permute pv_vals / ix_rows into rank order, and point every group
     * at its new positions.  A linear scan over the row domain ranks the
     * index rows when there are many of them; a merge on ids does otherwise. */
    {
        /* 8-byte array first, the 4-byte ranks after it, so every array
         * starts aligned whatever the counts are. */
        ray_t* rank_hdr = NULL;
        int64_t* pv_tmp = (int64_t*)scratch_alloc(&rank_hdr,
            ((size_t)pv_count + 1) * sizeof(int64_t) + ((size_t)pv_count + (size_t)ix_count + 1) * sizeof(uint32_t));
        uint32_t* pv_rank = pv_tmp ? (uint32_t*)(pv_tmp + pv_count + 1) : NULL;
        if (!pv_rank) {
            scratch_free(map_hdr); scratch_free(ix_ht_hdr); scratch_free(ix_first_hdr);
            scratch_free(ix_hdr); scratch_free(pv_first_hdr); scratch_free(pv_hdr);
            pivot_ingest_free(&pg); ght_layout_free(&ly); scratch_free(key_hdr);
            return ray_error("oom", NULL);
        }
        uint32_t* ix_rank = pv_rank + pv_count;
        /* pivot values: old positions in order of their first rows */
        if (pv_count > 0) {
            ray_t* ord_hdr = NULL;
            uint32_t* ord_buf = (uint32_t*)scratch_alloc(&ord_hdr, 2 * (size_t)pv_count * sizeof(uint32_t));
            if (!ord_buf) {
                scratch_free(rank_hdr); scratch_free(map_hdr); scratch_free(ix_ht_hdr); scratch_free(ix_first_hdr);
                scratch_free(ix_hdr); scratch_free(pv_first_hdr); scratch_free(pv_hdr);
                pivot_ingest_free(&pg); ght_layout_free(&ly); scratch_free(key_hdr);
                return ray_error("oom", NULL);
            }
            const uint32_t* ord = pivot_order_by_first(pv_first, pv_count, ord_buf);
            memcpy(pv_rank, ord, (size_t)pv_count * sizeof(uint32_t));
            scratch_free(ord_hdr);
        }
        for (uint32_t r = 0; r < pv_count; r++) pv_tmp[r] = pv_vals[pv_rank[r]];
        memcpy(pv_vals, pv_tmp, (size_t)pv_count * sizeof(int64_t));
        /* pv_first in rank order too: each column's first source row, the
         * row its name is read from */
        for (uint32_t r = 0; r < pv_count; r++) pv_tmp[r] = pv_first[pv_rank[r]];
        memcpy(pv_first, pv_tmp, (size_t)pv_count * sizeof(int64_t));
        for (uint32_t r = 0; r < pv_count; r++) pv_tmp[pv_rank[r]] = r;   /* invert: old -> new */
        for (uint32_t p = 0; p < pv_count; p++) pv_rank[p] = (uint32_t)pv_tmp[p];
        /* index rows */
        bool ranked = false;
        if ((uint64_t)ix_count * 16 >= (uint64_t)nrows && nrows > 0) {
            ray_t* pos_hdr = NULL;
            uint32_t* pos = (uint32_t*)scratch_alloc(&pos_hdr, (size_t)nrows * sizeof(uint32_t));
            if (pos) {
                memset(pos, 0xFF, (size_t)nrows * sizeof(uint32_t));
                bool ok = true;
                for (uint32_t i = 0; i < ix_count && ok; i++) {
                    int64_t f = ix_first[i];
                    if (f < 0 || f >= nrows || pos[f] != UINT32_MAX) ok = false; else pos[f] = i;
                }
                if (ok) {
                    uint32_t next = 0;
                    for (int64_t r = 0; r < nrows; r++)
                        if (pos[r] != UINT32_MAX) ix_rank[pos[r]] = next++;
                    ranked = (next == ix_count);
                }
                scratch_free(pos_hdr);
            }
        }
        if (!ranked && ix_count > 0) {
            ray_t* tmp_hdr = NULL;
            uint32_t* buf = (uint32_t*)scratch_alloc(&tmp_hdr, 2 * (size_t)ix_count * sizeof(uint32_t));
            if (!buf) {
                scratch_free(rank_hdr); scratch_free(map_hdr); scratch_free(ix_ht_hdr); scratch_free(ix_first_hdr);
                scratch_free(ix_hdr); scratch_free(pv_first_hdr); scratch_free(pv_hdr);
                pivot_ingest_free(&pg); ght_layout_free(&ly); scratch_free(key_hdr);
                return ray_error("oom", NULL);
            }
            const uint32_t* src = pivot_order_by_first(ix_first, ix_count, buf);
            for (uint32_t r = 0; r < ix_count; r++) ix_rank[src[r]] = r;   /* old -> new */
            scratch_free(tmp_hdr);
        }
        if (ix_count > 0) {
            ray_t* perm_hdr = NULL;
            char* perm = (char*)scratch_alloc(&perm_hdr, (size_t)ix_count * ix_entry);
            if (!perm) {
                scratch_free(rank_hdr); scratch_free(map_hdr); scratch_free(ix_ht_hdr); scratch_free(ix_first_hdr);
                scratch_free(ix_hdr); scratch_free(pv_first_hdr); scratch_free(pv_hdr);
                pivot_ingest_free(&pg); ght_layout_free(&ly); scratch_free(key_hdr);
                return ray_error("oom", NULL);
            }
            for (uint32_t i = 0; i < ix_count; i++)
                memcpy(perm + (size_t)ix_rank[i] * ix_entry, ix_rows + (size_t)i * ix_entry, ix_entry);
            memcpy(ix_rows, perm, (size_t)ix_count * ix_entry);
            scratch_free(perm_hdr);
        }
        for (uint32_t gi = 0; gi < grp_count; gi++) {
            if (grp_ix[gi] != UINT32_MAX) grp_ix[gi] = ix_rank[grp_ix[gi]];
            if (grp_pv[gi] != UINT32_MAX) grp_pv[gi] = pv_rank[grp_pv[gi]];
        }
        scratch_free(rank_hdr);
    }
    scratch_free(ix_first_hdr);
    ray_progress_update("pivot", "scatter", 0, (uint64_t)pv_count);
    /* The group accumulators hold F32 and F64 values alike in F64 lanes;
     * min / max / first / last of an F32 column are F32 cells. */
    bool val_is_f64 = vcol->type == RAY_F64 || vcol->type == RAY_F32;
    int8_t out_agg_type;
    switch (agg_op) {
        case OP_AVG:   out_agg_type = RAY_F64; break;
        case OP_COUNT: out_agg_type = RAY_I64; break;
        /* a sum of durations is a duration, as (sum v) is */
        case OP_SUM:   out_agg_type = val_is_f64 ? RAY_F64
                                    : (vcol->type == RAY_TIME || vcol->type == RAY_TIMESPAN)
                                    ? vcol->type : RAY_I64; break;
        default:       out_agg_type = vcol->type; break;
    }

    int64_t out_ncols = (int64_t)n_idx + (int64_t)pv_count;
    ray_t* names = NULL;
    ray_t* result = ray_table_new(out_ncols);
    if (!result || RAY_IS_ERR(result)) goto pivot_cleanup;

    /* Index columns */
    for (uint32_t k = 0; k < n_idx; k++) {
        ray_t* new_col = col_vec_new(idx_vecs[k], (int64_t)ix_count);
        if (!new_col || RAY_IS_ERR(new_col)) { ray_error_free(new_col); ray_release(result); result = ray_error("oom", NULL); goto pivot_cleanup; }   /* its error, owned here (#1854) */
        new_col->len = (int64_t)ix_count;
        uint8_t esz = col_esz(idx_vecs[k]);
        int8_t kt = idx_vecs[k]->type;
        const char* src_base = idx_wide[k] ? (const char*)key_data[k] : NULL;
        /* Word-indexed per the Task-3/4 convention: k is fixed in this outer
         * scope, so hoist its word/bit out of the per-row loop below (as
         * the seq emit loop in group.c does) rather than recomputing it
         * ix_count times. */
        const uint32_t null_kw  = k >> 6;
        const int64_t  null_kbit = (int64_t)((uint64_t)1 << (k & 63));
        for (uint32_t r = 0; r < ix_count; r++) {
            const char* ix_entry_p = ix_rows + r * ix_entry;
            int64_t kv = ((const int64_t*)(ix_entry_p + 8))[k];
            const int64_t* ent_nwords = (const int64_t*)(ix_entry_p + 8 + (size_t)n_idx * 8);
            if (ent_nwords[null_kw] & null_kbit) {
                ray_vec_set_null(new_col, (int64_t)r, true);
                /* Fill the correct-width sentinel. */
                switch (kt) {
                    case RAY_F64:
                        ((double*)ray_data(new_col))[r] = NULL_F64; break;
                    case RAY_I64: case RAY_TIMESTAMP:
                        ((int64_t*)ray_data(new_col))[r] = NULL_I64; break;
                    case RAY_I32: case RAY_DATE: case RAY_TIME:
                        ((int32_t*)ray_data(new_col))[r] = NULL_I32; break;
                    case RAY_I16:
                        ((int16_t*)ray_data(new_col))[r] = NULL_I16; break;
                    default: break;
                }
                continue;
            }
            if (idx_wide[k]) {
                /* kv is a source row index; copy the 16 raw bytes. */
                memcpy((char*)ray_data(new_col) + (size_t)r * esz,
                       src_base + (size_t)kv * 16, 16);
            } else if (kt == RAY_F64) {
                memcpy((char*)ray_data(new_col) + (size_t)r * esz, &kv, 8);
            } else {
                write_col_i64(ray_data(new_col), (int64_t)r, kv, kt, new_col->attrs);
            }
        }
        if (idx_vecs[k]->type == RAY_STR)
            col_propagate_str_pool(new_col, idx_vecs[k]);
        /* Output-vec rule (Task-2 review): a SYM index column raw-copies
         * cell ids from its source, so it must resolve over the source's
         * dictionary.  No-op while every domain is the runtime singleton. */
        if (new_col->type == RAY_SYM)
            ray_sym_vec_adopt_domain(new_col, idx_vecs[k]);

        ray_op_ext_t* ie = find_ext(g, ext->pivot.index_cols[k]);
        result = ray_table_add_col(result, ie->sym, new_col);
        ray_release(new_col);
        if (RAY_IS_ERR(result)) goto pivot_cleanup;
    }

    /* Value column names: read from each column's first source row by the
     * code the generic route names its columns with. */
    names = pivot_col_names(pcol, pv_first, (int64_t)pv_count, result);
    if (!names || RAY_IS_ERR(names)) {
        ray_release(result); result = names ? names : ray_error("oom", NULL);
        names = NULL;
        goto pivot_cleanup;
    }

    /* Value columns — one per distinct pivot value.  Every column is made
     * and null-filled first; then one pass over the groups writes each
     * group's cell into its column (a pass over every group per column was
     * groups x values); then the columns join the result in order. */
    {
    int8_t s = ly.agg_val_slot[0]; /* single agg input -> slot 0 */
    ray_t* vc_hdr = NULL;
    ray_t** vcols = (ray_t**)scratch_calloc(&vc_hdr, (size_t)(pv_count ? pv_count : 1) * sizeof(ray_t*));
    if (!vcols) { ray_release(result); result = ray_error("oom", NULL); goto pivot_cleanup; }
    for (uint32_t p = 0; p < pv_count; p++) {
        ray_t* new_col = (out_agg_type == vcol->type)
                        ? col_vec_new(vcol, (int64_t)ix_count)
                        : ray_vec_new(out_agg_type, (int64_t)ix_count);
        if (!new_col || RAY_IS_ERR(new_col)) {
            ray_error_free(new_col);   /* its error, owned here (#1854) */
            for (uint32_t q = 0; q < p; q++) ray_release(vcols[q]);
            scratch_free(vc_hdr);
            ray_release(result); result = ray_error("oom", NULL); goto pivot_cleanup;
        }
        new_col->len = (int64_t)ix_count;

        /* Initialize missing cells with the type-correct NULL sentinel —
         * a pivot cell with no source row is "no data", which must stay
         * distinguishable from a real 0 (review 2.10).  Present cells get
         * overwritten in the scatter loop below; whatever remains is null.
         * par_finalize_nulls (after scatter) flips HAS_NULLS if any
         * sentinel survives.  Types without a dedicated initialization arm
         * (SYM/BOOL/U8) fall back to zero-fill: the empty symbol is SYM's
         * null, and BOOL/U8 vectors hold no null.  pivot sends GUID, LIST
         * and STR values to its other route. */
        switch (new_col->type) {
            case RAY_F64: {
                double* d = (double*)ray_data(new_col);
                for (int64_t r = 0; r < (int64_t)ix_count; r++) d[r] = NULL_F64;
                break;
            }
            case RAY_F32: {
                float* d = (float*)ray_data(new_col);
                for (int64_t r = 0; r < (int64_t)ix_count; r++) d[r] = NULL_F32;
                break;
            }
            case RAY_I64: case RAY_TIMESTAMP: case RAY_TIMESPAN: {
                int64_t* d = (int64_t*)ray_data(new_col);
                for (int64_t r = 0; r < (int64_t)ix_count; r++) d[r] = NULL_I64;
                break;
            }
            case RAY_I32: case RAY_DATE: case RAY_TIME: {
                int32_t* d = (int32_t*)ray_data(new_col);
                for (int64_t r = 0; r < (int64_t)ix_count; r++) d[r] = NULL_I32;
                break;
            }
            case RAY_I16: {
                int16_t* d = (int16_t*)ray_data(new_col);
                for (int64_t r = 0; r < (int64_t)ix_count; r++) d[r] = NULL_I16;
                break;
            }
            default:
                memset(ray_data(new_col), 0, (size_t)ix_count * (size_t)col_esz(new_col));
                break;
        }

        vcols[p] = new_col;
    }

    for (uint32_t _pp = 0; _pp < pg.n_parts; _pp++) {
        group_ht_t* ph = &pg.part_hts[_pp];
        uint32_t pcount = ph->grp_count;
        uint32_t gi_base = pg.part_offsets[_pp];
        for (uint32_t gi_local = 0; gi_local < pcount; gi_local++) {
            uint32_t gi = gi_base + gi_local;
            if (grp_pv[gi] >= pv_count) continue;
            ray_t* new_col = vcols[grp_pv[gi]];
            uint32_t r = grp_ix[gi];
            const char* row = ph->rows + (size_t)gi_local * pg.row_stride;
            int64_t cnt = *(const int64_t*)(const void*)row;
            /* nn = per-slot non-null count (nullable value column) or the
             * group row count (null-free — byte-identical to before). */
            /* s < 0 for an agg that reserves no value slot (holistic, or
             * the now-valueless OP_COUNT): it owns no off_nn slot either,
             * so never index with it — mirrors the guard in group.c's
             * radix_phase3_fn / sequential emit.  Safe today only because
             * off_nn is 0 for every such layout; the guard makes it not
             * depend on that coincidence. */
            int64_t nn = (ly.off_nn && s >= 0)
                ? ((const int64_t*)(const void*)(row + ly.off_nn))[s] : cnt;

        if (out_agg_type == RAY_F64 || out_agg_type == RAY_F32) {
            double v;
            switch (agg_op) {
                case OP_SUM:
                    v = val_is_f64 ? ROW_RD_F64(row, ly.off_sum, s)
                                   : (double)ROW_RD_I64(row, ly.off_sum, s);
                    break;
                case OP_AVG:
                    if (nn == 0) { v = NULL_F64; ray_vec_set_null(new_col, (int64_t)r, true); break; }
                    v = val_is_f64 ? ROW_RD_F64(row, ly.off_sum, s) / nn
                      : (ly.need_flags & GHT_NEED_SUM128)
                        ? ray_i128_to_f64(ROW_RD_I64(row, ly.off_sum_hi, s),
                                          (uint64_t)ROW_RD_I64(row, ly.off_sum, s)) / nn
                        : (double)ROW_RD_I64(row, ly.off_sum, s) / nn;
                    break;
                case OP_MIN:
                    if (nn == 0) { v = NULL_F64; ray_vec_set_null(new_col, (int64_t)r, true); break; }
                    v = val_is_f64 ? ROW_RD_F64(row, ly.off_min, s)
                                   : (double)ROW_RD_I64(row, ly.off_min, s);
                    break;
                case OP_MAX:
                    if (nn == 0) { v = NULL_F64; ray_vec_set_null(new_col, (int64_t)r, true); break; }
                    v = val_is_f64 ? ROW_RD_F64(row, ly.off_max, s)
                                   : (double)ROW_RD_I64(row, ly.off_max, s);
                    break;
                case OP_FIRST: case OP_LAST:
                    if (nn == 0) { v = NULL_F64; ray_vec_set_null(new_col, (int64_t)r, true); break; }
                    v = val_is_f64 ? ROW_RD_F64(row, ly.off_sum, s)
                                   : (double)ROW_RD_I64(row, ly.off_sum, s);
                    break;
                default: v = 0.0; break;
            }
            /* Single-null float model: canonicalize non-finite (avg
             * division, sum overflow) to NULL_F64; HAS_NULLS set by the
             * scan below before new_col is added to the result. */
            v = ray_f64_fin(v);
            if (out_agg_type == RAY_F32)
                ((float*)ray_data(new_col))[r] = v != v ? NULL_F32 : (float)v;
            else
                ((double*)ray_data(new_col))[r] = v;
        } else {
            int64_t v;
            int64_t int_null = agg_int_null_sentinel_for(out_agg_type);
            switch (agg_op) {
                case OP_SUM:   v = ROW_RD_I64(row, ly.off_sum, s); break;
                case OP_COUNT: v = cnt; break;
                case OP_MIN:
                    if (nn == 0) { v = int_null; ray_vec_set_null(new_col, (int64_t)r, true); break; }
                    v = ROW_RD_I64(row, ly.off_min, s); break;
                case OP_MAX:
                    if (nn == 0) { v = int_null; ray_vec_set_null(new_col, (int64_t)r, true); break; }
                    v = ROW_RD_I64(row, ly.off_max, s); break;
                case OP_FIRST: case OP_LAST:
                    if (nn == 0) { v = int_null; ray_vec_set_null(new_col, (int64_t)r, true); break; }
                    v = ROW_RD_I64(row, ly.off_sum, s); break;
                default:       v = 0; break;
            }
                write_col_i64(ray_data(new_col), (int64_t)r, v, out_agg_type, new_col->attrs);
            }
        }
    }

    for (uint32_t p = 0; p < pv_count; p++) {
        ray_t* new_col = vcols[p];
        vcols[p] = NULL;

        /* Output-vec rule (sym-domain Phase 2): a SYM value column
         * (MIN/MAX/FIRST/LAST over a SYM input) carries raw cell ids
         * accumulated from `vcol` — it must resolve over vcol's
         * dictionary.  The memset-0 fill for missing cells is the SYM
         * null (id 0) in any domain.  No-op while every domain is the
         * runtime singleton. */
        if (new_col->type == RAY_SYM)
            ray_sym_vec_adopt_domain(new_col, vcol);

        int64_t col_sym = ((const int64_t*)ray_data(names))[p];

        /* Flip HAS_NULLS if any pivot cell carries the type-correct NULL
         * sentinel — either a missing cell (no source row) left as null by
         * the init above, or (F64) a value canonicalized to NULL_F64 by
         * ray_f64_fin (avg division, sum overflow).  par_finalize_nulls is
         * a no-op for types it does not handle (SYM/STR/BOOL/U8/GUID). */
        par_finalize_nulls(new_col);
        result = ray_table_add_col(result, col_sym, new_col);
        ray_release(new_col);
        if (RAY_IS_ERR(result)) {
            for (uint32_t q = p + 1; q < pv_count; q++) ray_release(vcols[q]);
            scratch_free(vc_hdr);
            goto pivot_cleanup;
        }
    }
    scratch_free(vc_hdr);
    }

pivot_cleanup:
    if (names) ray_release(names);
    scratch_free(pv_first_hdr);
    ght_layout_free(&ly);   /* no-op when inline (n_keys <= 8); frees the
                             * owned spill block otherwise (see above) */
    scratch_free(map_hdr);
    scratch_free(ix_ht_hdr);
    scratch_free(ix_hdr);
    scratch_free(pv_hdr);
    scratch_free(key_hdr); /* idx_vecs/idx_wide/key_data/key_types/key_attrs/
                             * key_vecs consolidated carve, alive since the
                             * top of this function (see key_hdr above) */
    pivot_ingest_free(&pg);
    return result;
}
