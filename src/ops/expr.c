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
#include "core/platform.h"   /* ray_env_flag */
#include "lang/internal.h"  /* sym_domain_rep (sym-domain Phase 2) */
#include "lang/format.h"    /* ray_type_name */
#include "ops/rowsel.h"
#include "table/table.h"   /* ray_table_col_meta */
#include "ops/colbind.h"
#include "ops/idxop.h"      /* RAY_IDX_CHUNK_ZONE per-morsel zone-skip */
#include "store/enccol.h"    /* ray_enccol_seg: encoded parted segments */
#include "store/enceval.h"   /* encoded leaves: ray_enc_eval_cmp(_f64), ray_enc_const_decision(_f64) */
#include <stdio.h>
#include <stdlib.h>

/* Truthiness for the integer AND/OR fallback lane.  `LV_READ`/`RV_READ` widen
 * integer operands to double, so do not try to recognize null sentinels here:
 * valid I64 values near NULL_I64 collapse to the same binary64 value.  The
 * caller's null post-pass clears true null rows; this helper only avoids the
 * old UB-prone cast-to-uint8_t truthiness and tests non-zero values. */
static inline uint8_t truthy_intish(double v) {
    return v != 0.0 ? 1 : 0;
}

static inline uint8_t truthy_f64ish(double v) {
    return (v == v && v != 0.0) ? 1 : 0;
}

static inline bool floor_idiv_i64_checked(int64_t a, int64_t b, int64_t* out) {
    if (b == 0 || (a == INT64_MIN && b == -1)) return false;
    int64_t q = a / b;
    int64_t rem = a % b;
    if (rem != 0 && ((a < 0) != (b < 0))) q--;
    *out = q;
    return true;
}

/* Integer floor-division can be delegated to the vectorizable double kernel
 * only while both operands stay within ±2^53.  Such integers are exact
 * doubles, and (proof) round(a/b) never crosses an integer boundary: a
 * non-integer a/b is at least 1/|b| from any integer, while the rounded
 * result's half-ULP is at most 1/|b| — with 2^e ≤ |a/b| we have
 * |b|·2^e ≤ |a| ≤ 2^53, so 2^(e-53) ≤ 1/|b|.  Thus floor of the rounded
 * quotient equals the true integer floor.  Outside the range the scalar
 * exact kernel (floor_idiv_i64_checked) is required; NULL_I64 (INT64_MIN)
 * lies far outside it, so a null in the span also falls to the exact kernel
 * (which is where nulls are handled anyway). */
#define DBL_EXACT_INT_LIM (0x1p53) /* 2^53 as a double bound */
static inline bool i64_dbl_exact(int64_t v) {
    return v <= (int64_t)DBL_EXACT_INT_LIM && v >= -(int64_t)DBL_EXACT_INT_LIM;
}
/* Gate scans are branchless accumulations rather than early-exit loops: the
 * gate is paid on every morsel, so the passing (common) case — which reads the
 * whole span regardless — must stay auto-vectorized. */
static inline bool i64_span_dbl_exact(const int64_t* v, int64_t n) {
    int bad = 0;
    for (int64_t i = 0; i < n; i++) bad |= !i64_dbl_exact(v[i]);
    return !bad;
}
/* Both operands in one pass — one traversal, two streams. */
static inline bool i64_span2_dbl_exact(const int64_t* a, const int64_t* b, int64_t n) {
    int bad = 0;
    /* Two statements, not `!x | !y`: clang's -Wbitwise-instead-of-logical
     * rejects `|` on two boolean operands under -Werror.  Still branchless. */
    for (int64_t i = 0; i < n; i++) {
        bad |= !i64_dbl_exact(a[i]);
        bad |= !i64_dbl_exact(b[i]);
    }
    return !bad;
}

static bool atom_to_numeric(ray_t* atom, double* out_f, int64_t* out_i, bool* out_is_f64) {
    if (!atom || !ray_is_atom(atom)) return false;
    switch (atom->type) {
        case -RAY_F64:
            *out_f = atom->f64;
            *out_i = ray_cast_f64_to_i64_null(atom->f64);
            *out_is_f64 = true;
            return true;
        case -RAY_F32:
            *out_f = (double)(float)atom->f64;
            *out_i = ray_cast_f64_to_i64_null((double)(float)atom->f64);
            *out_is_f64 = true;
            return true;
        case -RAY_I64:
        case -RAY_DATE:
        case -RAY_TIME:
        case -RAY_TIMESTAMP:
            *out_i = atom->i64;
            *out_f = (double)atom->i64;
            *out_is_f64 = false;
            return true;
        case -RAY_I32:
            *out_i = (int64_t)atom->i32;
            *out_f = (double)atom->i32;
            *out_is_f64 = false;
            return true;
        case -RAY_I16:
            *out_i = (int64_t)atom->i16;
            *out_f = (double)atom->i16;
            *out_is_f64 = false;
            return true;
        case -RAY_U8:
        case -RAY_BOOL:
            *out_i = (int64_t)atom->u8;
            *out_f = (double)atom->u8;
            *out_is_f64 = false;
            return true;
        default:
            return false;
    }
}

/* Evaluate a numeric constant sub-expression from op graph.
 * Supports CONST and arithmetic trees over constant children. */
static bool eval_const_numeric_expr(ray_graph_t* g, ray_op_t* op,
                                    double* out_f, int64_t* out_i, bool* out_is_f64) {
    if (!g || !op || !out_f || !out_i || !out_is_f64) return false;

    if (op->opcode == OP_CONST) {
        ray_op_ext_t* ext = find_ext(g, op->id);
        if (!ext || !ext->literal) return false;
        /* A null constant has no numeric value: atom_to_numeric would hand
         * back its sentinel (INT64_MIN for 0Nl) and the SUM/AVG linear and
         * affine folds would sum it per row.  Decline, as expr_compile does,
         * so the null-aware path evaluates it. */
        if (RAY_ATOM_IS_NULL(ext->literal)) return false;
        return atom_to_numeric(ext->literal, out_f, out_i, out_is_f64);
    }

    if (op->arity == 1 && op_child(g, op, 0)) {
        double af = 0.0;
        int64_t ai = 0;
        bool a_is_f64 = false;
        if (!eval_const_numeric_expr(g, op_child(g, op, 0), &af, &ai, &a_is_f64)) return false;
        if (op->opcode == OP_NEG || op->opcode == OP_ABS) {
            if (a_is_f64 || op->out_type == RAY_F64) {
                double v = a_is_f64 ? af : (double)ai;
                double r = (op->opcode == OP_NEG) ? -v : fabs(v);
                *out_f = r;
                *out_i = (int64_t)r;
                *out_is_f64 = true;
                return true;
            }
            int64_t v = ai;
            /* Unsigned negation avoids UB on INT64_MIN */
            int64_t r = (op->opcode == OP_NEG)
                      ? (int64_t)(-(uint64_t)v)
                      : (v < 0 ? (int64_t)(-(uint64_t)v) : v);
            *out_i = r;
            *out_f = (double)r;
            *out_is_f64 = false;
            return true;
        }

        double v = a_is_f64 ? af : (double)ai;
        double r = 0.0;
        switch (op->opcode) {
            case OP_SQRT:       r = sqrt(v); break;
            case OP_LOG:        r = log(v); break;
            case OP_EXP:        r = exp(v); break;
            case OP_SIN:        r = sin(v); break;
            case OP_ASIN:       r = asin(v); break;
            case OP_COS:        r = cos(v); break;
            case OP_ACOS:       r = acos(v); break;
            case OP_TAN:        r = tan(v); break;
            case OP_ATAN:       r = atan(v); break;
            case OP_RECIPROCAL: r = v != 0.0 ? 1.0 / v : NAN; break;
            case OP_SIGNUM:
                *out_i = (v > 0.0) - (v < 0.0);
                *out_f = (double)*out_i;
                *out_is_f64 = false;
                return true;
            default:
                return false;
        }
        r = ray_f64_fin(r);
        *out_f = r;
        *out_i = ray_cast_f64_to_i64_null(r);
        *out_is_f64 = true;
        return true;
    }

    if (op->arity != 2 || !op_child(g, op, 0) || !op_child(g, op, 1)) return false;
    if ((op->opcode < OP_ADD || op->opcode > OP_MAX2) &&
        op->opcode != OP_IDIV && op->opcode != OP_POW) return false;

    double lf = 0.0, rf = 0.0;
    int64_t li = 0, ri = 0;
    bool l_is_f64 = false, r_is_f64 = false;
    if (!eval_const_numeric_expr(g, op_child(g, op, 0), &lf, &li, &l_is_f64)) return false;
    if (!eval_const_numeric_expr(g, op_child(g, op, 1), &rf, &ri, &r_is_f64)) return false;

    if (op->out_type == RAY_F64 || l_is_f64 || r_is_f64 ||
        op->opcode == OP_DIV || op->opcode == OP_POW) {
        double lv = l_is_f64 ? lf : (double)li;
        double rv = r_is_f64 ? rf : (double)ri;
        double r = 0.0;
        switch (op->opcode) {
            case OP_ADD: r = lv + rv; break;
            case OP_SUB: r = lv - rv; break;
            case OP_MUL: r = lv * rv; break;
            case OP_DIV: r = rv != 0.0 ? lv / rv : NAN; break;
            case OP_IDIV: r = rv != 0.0 ? floor(lv / rv) : NAN; break;
            case OP_MOD: r = rv != 0.0 ? ray_fmod_floor(lv, rv) : NAN; break;
            case OP_POW: r = (lv != lv || rv != rv) ? NAN : pow(lv, rv); break;
            case OP_MIN2: r = lv < rv ? lv : rv; break;
            case OP_MAX2: r = lv > rv ? lv : rv; break;
            default: return false;
        }
        /* Single-null float model: a folded constant that is non-finite
         * (div/mod by zero → NaN, overflow → ±Inf) canonicalizes to NULL_F64. */
        r = ray_f64_fin(r);
        *out_f = r;
        *out_i = ray_cast_f64_to_i64_null(r);
        *out_is_f64 = true;
        return true;
    }

    int64_t r = 0;
    switch (op->opcode) {
        case OP_ADD: r = (int64_t)((uint64_t)li + (uint64_t)ri); break;
        case OP_SUB: r = (int64_t)((uint64_t)li - (uint64_t)ri); break;
        case OP_MUL: r = (int64_t)((uint64_t)li * (uint64_t)ri); break;
        case OP_DIV:
            if (!floor_idiv_i64_checked(li, ri, &r)) return false;
            break;
        case OP_IDIV:
            if (!floor_idiv_i64_checked(li, ri, &r)) return false;
            break;
        case OP_MOD:
            if (ri==0) return false;
            r = li%ri; if (r && (r^ri)<0) r+=ri;
            break;
        case OP_MIN2: r = li < ri ? li : ri; break;
        case OP_MAX2: r = li > ri ? li : ri; break;
        default: return false;
    }
    *out_i = r;
    *out_f = (double)r;
    *out_is_f64 = false;
    return true;
}

static bool const_expr_to_i64(ray_graph_t* g, ray_op_t* op, int64_t* out) {
    if (!g || !op || !out) return false;
    double c_f = 0.0;
    int64_t c_i = 0;
    bool c_is_f64 = false;
    if (!eval_const_numeric_expr(g, op, &c_f, &c_i, &c_is_f64)) return false;
    /* A FLOAT constant, even a whole-number one (2.0), makes the expression
     * F64, but the linear plan sums integer terms and emits SUM as I64.
     * Decline it so the expression is evaluated with its F64 type. */
    if (c_is_f64) return false;
    *out = c_i;
    return true;
}

static inline bool type_is_linear_i64_col(int8_t t) {
    return t == RAY_I64 || t == RAY_TIMESTAMP ||
           t == RAY_I32 || t == RAY_DATE || t == RAY_TIME || t == RAY_I16 ||
           t == RAY_U8 || t == RAY_BOOL || RAY_IS_SYM(t);
}

static bool linear_expr_add_term(linear_expr_i64_t* e, int64_t sym, int64_t coeff) {
    if (!e) return false;
    if (coeff == 0) return true;
    for (uint8_t i = 0; i < e->n_terms; i++) {
        if (e->syms[i] != sym) continue;
        int64_t next = e->coeff_i64[i] + coeff;
        if (next != 0) {
            e->coeff_i64[i] = next;
            return true;
        }
        for (uint8_t j = i + 1; j < e->n_terms; j++) {
            e->syms[j - 1] = e->syms[j];
            e->coeff_i64[j - 1] = e->coeff_i64[j];
        }
        e->n_terms--;
        return true;
    }
    if (e->n_terms >= AGG_LINEAR_MAX_TERMS) return false;
    e->syms[e->n_terms] = sym;
    e->coeff_i64[e->n_terms] = coeff;
    e->n_terms++;
    return true;
}

static void linear_expr_scale(linear_expr_i64_t* e, int64_t k) {
    if (!e || k == 1) return;
    e->bias_i64 *= k;
    for (uint8_t i = 0; i < e->n_terms; i++)
        e->coeff_i64[i] *= k;
}

static bool linear_expr_add_scaled(linear_expr_i64_t* dst, const linear_expr_i64_t* src, int64_t scale) {
    if (!dst || !src) return false;
    dst->bias_i64 += src->bias_i64 * scale;
    for (uint8_t i = 0; i < src->n_terms; i++) {
        if (!linear_expr_add_term(dst, src->syms[i], src->coeff_i64[i] * scale))
            return false;
    }
    return true;
}

/* A node planned in a narrow integer width (I16 + I16 is I16, #972) wraps
 * there per row; a sum of its terms' sums does not, so the linear and the
 * affine plan take such a tree apart only under the no-wrap proof below. */
static inline int8_t op_base_type(const ray_op_t* op) {
    int8_t t = op->out_type;
    return RAY_IS_PARTED(t) ? (int8_t)RAY_PARTED_BASETYPE(t) : t;
}
static inline bool op_narrow_int(const ray_op_t* op) {
    int8_t t = op_base_type(op);
    return t == RAY_U8 || t == RAY_I16 || t == RAY_I32;
}

/* ---- The no-wrap proof of a narrow linear / affine sum (#1287) ----
 *
 * The linear and affine plans sum an expression's terms in I64.  Over a
 * node planned in U8 / I16 / I32 the per-row answer wraps in that width,
 * and a value landing on the I16 / I32 minimum is that type's null; the
 * plans agree with it exactly when no row of any narrow node leaves
 * [min + 1, max] of its type ([0, 255] for U8): then nothing wraps and
 * nothing reads as null.  np_prog_t is the tree as a postfix program of
 * interval steps over its column terms.  A term's bounds come from its type,
 * from what the column carries (SORTED ends, a fresh ZONE / CHUNK_ZONE,
 * a generation-2 directory's chunk statistics), or, for a plain vector
 * carrying none, from a min/max pass (np_scan_fn) in 64K-row slices, after
 * four sample blocks: each slice proves its own rows from their own bounds,
 * and the pass stops at the first slice that cannot.  The pass sums the terms
 * on the way (agg_linear_t.pre_sum); for a lone unfiltered SUM / AVG, which
 * takes that total and nothing else, a slice that cannot be proved is summed
 * row by row right there, wrapped per narrow node as the per-row path does
 * (np_wrap_slice), so one wrapping row costs one slice, not a second pass.
 * Nothing keeps the bounds between executions. */
_Atomic(uint64_t) ray_narrow_sum_routes[NARROW_SUM__N];
static inline void np_count(narrow_sum_route_t k) {
    atomic_fetch_add_explicit(&ray_narrow_sum_routes[k], 1, memory_order_relaxed);
}

#define NP_MAX_NODES 32
#define NP_MAX_DEPTH 8                    /* np_wrap_slice's value stack */
#define NP_SLICE ((int64_t)8 * RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS)   /* 64K rows */
#define NP_BLK   256
enum { NP_TERM = 0xFE, NP_CONST = 0xFF };

typedef struct {
    uint8_t op;          /* NP_TERM, NP_CONST, OP_ADD, OP_SUB, OP_MUL, OP_NEG */
    uint8_t term;        /* NP_TERM: term slot */
    int8_t  type;        /* planned type of the node */
    int64_t c;           /* NP_CONST */
} np_node_t;

typedef struct {
    np_node_t n[NP_MAX_NODES];
    uint8_t   n_nodes;
    uint8_t   n_terms;
    uint8_t   depth, max_depth;           /* the program's value stack */
    int64_t   syms[AGG_LINEAR_MAX_TERMS];
    int8_t    types[AGG_LINEAR_MAX_TERMS];
} np_prog_t;

typedef struct { __int128 lo, hi; } np_iv_t;

/* |v| <= 2^63 stands for "no bound": clamping a wider interval there keeps
 * every narrow check that it fails failing, and keeps products in range. */
#define NP_BIG ((__int128)1 << 63)
static inline __int128 np_clamp(__int128 v) { return v > NP_BIG ? NP_BIG : v < -NP_BIG ? -NP_BIG : v; }

/* The values a node of type t may hold without wrapping or reading as null;
 * false for a type that is not narrow. */
static bool np_safe_range(int8_t t, int64_t* lo, int64_t* hi) {
    switch (t) {
    case RAY_U8:  *lo = 0;              *hi = UINT8_MAX; return true;
    case RAY_I16: *lo = INT16_MIN + 1;  *hi = INT16_MAX; return true;
    case RAY_I64: *lo = INT64_MIN + 1;  *hi = INT64_MAX; return true;
    case RAY_I32: *lo = INT32_MIN + 1;  *hi = INT32_MAX; return true;
    default:      return false;
    }
}

/* Every value a column of type t can hold. */
static np_iv_t np_type_iv(int8_t t) {
    switch (t) {
    case RAY_BOOL: return (np_iv_t){ 0, 1 };
    case RAY_U8:   return (np_iv_t){ 0, UINT8_MAX };
    case RAY_I16:  return (np_iv_t){ INT16_MIN, INT16_MAX };
    case RAY_I32:  return (np_iv_t){ INT32_MIN, INT32_MAX };
    default:       return (np_iv_t){ -NP_BIG, NP_BIG };
    }
}

static bool np_needs_proof(ray_graph_t* g, ray_op_t* op, int depth) {
    if (!op || depth > 64) return true;
    if (op->opcode != OP_SCAN && op->opcode != OP_CONST &&
        (op_narrow_int(op) || op_base_type(op) == RAY_I64)) return true;
    for (int i = 0; i < op->arity; i++)
        if (np_needs_proof(g, op_child(g, op, i), depth + 1)) return true;
    return false;
}

static bool np_push(np_prog_t* p, np_node_t n) {
    if (p->n_nodes >= NP_MAX_NODES) return false;
    p->n[p->n_nodes++] = n;
    if (n.op == NP_TERM || n.op == NP_CONST) {
        if (++p->depth > p->max_depth) p->max_depth = p->depth;
    } else if (n.op != OP_NEG) {
        p->depth--;
    }
    return true;
}

static bool np_build(ray_graph_t* g, ray_op_t* op, np_prog_t* p, int depth) {
    if (!op || depth > 64) return false;
    int8_t t = op_base_type(op);
    if (op->opcode == OP_SCAN) {
        ray_op_ext_t* ext = find_ext(g, op->id);
        if (!ext || ext->base.opcode != OP_SCAN) return false;
        uint8_t k = 0;
        while (k < p->n_terms && p->syms[k] != ext->sym) k++;
        if (k == p->n_terms) {
            if (k >= AGG_LINEAR_MAX_TERMS) return false;
            p->syms[k] = ext->sym;
            p->types[k] = t;
            p->n_terms++;
        }
        return np_push(p, (np_node_t){ .op = NP_TERM, .term = k, .type = t });
    }
    bool arith = (op->opcode == OP_ADD || op->opcode == OP_SUB || op->opcode == OP_MUL) &&
                 op->arity == 2;
    if (arith || (op->opcode == OP_NEG && op->arity == 1)) {
        for (int i = 0; i < op->arity; i++)
            if (!np_build(g, op_child(g, op, i), p, depth + 1)) return false;
        return np_push(p, (np_node_t){ .op = (uint8_t)op->opcode, .type = t });
    }
    /* any other constant: folded in I64 (eval_const_numeric_expr), exact
     * only while nothing in it is narrow */
    if (op->opcode != OP_CONST && np_needs_proof(g, op, depth)) return false;
    double cf; int64_t ci; bool is_f64;
    if (!eval_const_numeric_expr(g, op, &cf, &ci, &is_f64) || is_f64 || ci == NULL_I64) return false;
    return np_push(p, (np_node_t){ .op = NP_CONST, .type = t, .c = ci });
}

/* Run the program over the terms' bounds: true when no narrow node can
 * leave its safe range.  *root: the root's interval. */
static bool np_eval(const np_prog_t* p, const np_iv_t* terms, np_iv_t* root) {
    np_iv_t st[NP_MAX_NODES];
    int sp = 0;
    for (uint8_t i = 0; i < p->n_nodes; i++) {
        const np_node_t* n = &p->n[i];
        switch (n->op) {
        case NP_TERM:  st[sp++] = terms[n->term]; break;
        case NP_CONST: st[sp].lo = st[sp].hi = n->c; sp++; break;
        case OP_NEG: { np_iv_t a = st[sp - 1]; st[sp - 1] = (np_iv_t){ -a.hi, -a.lo }; break; }
        default: {
            np_iv_t b = st[--sp], a = st[sp - 1], r;
            if (n->op == OP_ADD)      r = (np_iv_t){ a.lo + b.lo, a.hi + b.hi };
            else if (n->op == OP_SUB) r = (np_iv_t){ a.lo - b.hi, a.hi - b.lo };
            else {
                __int128 c1 = a.lo * b.lo, c2 = a.lo * b.hi, c3 = a.hi * b.lo, c4 = a.hi * b.hi;
                r.lo = c1 < c2 ? c1 : c2; if (c3 < r.lo) r.lo = c3; if (c4 < r.lo) r.lo = c4;
                r.hi = c1 > c2 ? c1 : c2; if (c3 > r.hi) r.hi = c3; if (c4 > r.hi) r.hi = c4;
            }
            st[sp - 1] = r;
            break;
        }
        }
        np_iv_t* top = &st[sp - 1];
        top->lo = np_clamp(top->lo); top->hi = np_clamp(top->hi);
        int64_t lo, hi;
        if (n->op != NP_TERM && n->op != NP_CONST && np_safe_range(n->type, &lo, &hi) &&
            (top->lo < lo || top->hi > hi))
            return false;
    }
    if (root) *root = st[0];
    return true;
}

/* A term column's bounds from what it carries, never scanning. */
static bool np_meta_bounds(ray_col_src_t* src, np_iv_t* out) {
    ray_t* col = ray_col_src_ready(src);
    if (col && ray_is_vec(col) && !(col->attrs & RAY_ATTR_SLICE) && col->len > 0) {
        int64_t lo, hi;
        if (ray_idx_int_bounds(col, &lo, &hi)) { *out = (np_iv_t){ lo, hi }; return true; }
        if ((col->attrs & RAY_ATTR_SORTED) && !src->may_null) {
            const void* d = ray_data(col);
            switch (col->type) {
            case RAY_U8:  *out = (np_iv_t){ ((const uint8_t*)d)[0], ((const uint8_t*)d)[col->len - 1] }; return true;
            case RAY_I16: *out = (np_iv_t){ ((const int16_t*)d)[0], ((const int16_t*)d)[col->len - 1] }; return true;
            case RAY_I64: *out = (np_iv_t){ ((const int64_t*)d)[0], ((const int64_t*)d)[col->len - 1] }; return true;
            case RAY_I32: *out = (np_iv_t){ ((const int32_t*)d)[0], ((const int32_t*)d)[col->len - 1] }; return true;
            default: break;
            }
        }
        return false;
    }
    /* a generation-2 column: its chunks' directory statistics */
    ray_enc_chunk_stat_t st;
    __int128 lo = NP_BIG, hi = -NP_BIG;
    int64_t c = 0;
    for (; ray_col_src_chunk_stat(src, c, &st); c++) {
        if (st.has_minmax) {
            if (st.min < lo) lo = st.min;
            if (st.max > hi) hi = st.max;
        } else if (st.null_count < st.rows) {
            return false;
        }
    }
    if (c == 0 || lo > hi) return false;
    *out = (np_iv_t){ lo, hi };
    return true;
}

typedef struct {
    bool capture;
    bool coarse;          /* a null-free I64 term may take np_scan_i64_hi's bounds */
    _Atomic(int64_t) min, max;
    const np_prog_t*  prog;
    np_iv_t           glob[AGG_LINEAR_MAX_TERMS];   /* the bounds of a term not scanned */
    const void*       data[AGG_LINEAR_MAX_TERMS];   /* a scanned term's rows (NULL: not scanned) */
    bool              nulls[AGG_LINEAR_MAX_TERMS];  /* skip the type's null sentinel */
    const linear_expr_i64_t* wide;   /* AVG: recover an exact total for each proved slice */
    int64_t coeff[AGG_LINEAR_MAX_TERMS];
    _Atomic(uint64_t) low, high;
    bool collect;
    _Atomic(bool)     wide_total;                   /* a slice exceeded the per-row budget */
    bool              wrap;                         /* sum a slice that fails row by row */
    _Atomic(bool)     fail;
    _Atomic(int64_t)  rows;                         /* rows proved or summed row by row */
    _Atomic(int64_t)  pass_rows;                    /* rows proved */
    _Atomic(uint64_t) sum[AGG_LINEAR_MAX_TERMS];    /* a term's total over the proved rows */
    _Atomic(uint64_t) wsum;                         /* the per-row total of the other rows */
    _Atomic(int64_t)  wslices;                      /* slices summed row by row */
} np_scan_ctx_t;

/* Rows [start, end) summed as the per-row path computes them: the program
 * over int64 lanes, each narrow node wrapped to its width (I16 * I16 wraps
 * in 16 bits whatever its consumer).  The terms are null-free, the root is
 * narrow, and so is every arithmetic node under it.  False when a narrow
 * node lands on its type's null (the per-row paths read that value
 * differently by route): the caller gives up the plan. */
static bool np_wrap_slice(const np_scan_ctx_t* x, int64_t start, int64_t end, int64_t* out) {
    const np_prog_t* p = x->prog;
    int64_t buf[NP_MAX_DEPTH][NP_BLK];
    int64_t total = 0;
    for (int64_t b = start; b < end; b += NP_BLK) {
        int64_t m = end - b < NP_BLK ? end - b : NP_BLK;
        int sp = 0;
        for (uint8_t i = 0; i < p->n_nodes; i++) {
            const np_node_t* n = &p->n[i];
            if (n->op == NP_TERM) {
                int64_t* d = buf[sp++];
                const void* src = x->data[n->term];
                switch (p->types[n->term]) {
                case RAY_I64: return false;   /* no I64 partial-wrap route */
                case RAY_I16: for (int64_t r = 0; r < m; r++) d[r] = ((const int16_t*)src)[b + r]; break;
                case RAY_I32: for (int64_t r = 0; r < m; r++) d[r] = ((const int32_t*)src)[b + r]; break;
                default:      for (int64_t r = 0; r < m; r++) d[r] = ((const uint8_t*)src)[b + r]; break;
                }
                continue;
            }
            if (n->op == NP_CONST) {
                int64_t* d = buf[sp++];
                for (int64_t r = 0; r < m; r++) d[r] = n->c;
                continue;
            }
            uint64_t* a = (uint64_t*)buf[n->op == OP_NEG ? sp - 1 : sp - 2];
            if (n->op == OP_NEG) {
                for (int64_t r = 0; r < m; r++) a[r] = 0 - a[r];
            } else {
                const uint64_t* c = (const uint64_t*)buf[--sp];
                if (n->op == OP_ADD)      for (int64_t r = 0; r < m; r++) a[r] += c[r];
                else if (n->op == OP_SUB) for (int64_t r = 0; r < m; r++) a[r] -= c[r];
                else                      for (int64_t r = 0; r < m; r++) a[r] *= c[r];
            }
            int64_t* v = (int64_t*)a;
            bool hit = false;
            switch (n->type) {
            case RAY_U8:
                for (int64_t r = 0; r < m; r++) v[r] = (uint8_t)a[r];
                break;
            case RAY_I16:
                for (int64_t r = 0; r < m; r++) { v[r] = (int16_t)(uint16_t)a[r]; hit |= v[r] == NULL_I16; }
                break;
            case RAY_I32:
                for (int64_t r = 0; r < m; r++) { v[r] = (int32_t)(uint32_t)a[r]; hit |= v[r] == NULL_I32; }
                break;
            default:
                return false;   /* not narrow: no wrap model here */
            }
            if (hit) return false;
        }
        for (int64_t r = 0; r < m; r++) total += buf[0][r];
    }
    *out = total;
    return true;
}

/* ACC: a block's sum type (8192 rows of a U8 / I16 stay inside int32). */
#define NP_SCAN(T, NUL, ACC) do {                                              \
    const T* d = (const T*)x->data[t] + start;                                 \
    T mn = d[0], mx = d[0]; uint64_t s = 0;                                    \
    if (x->nulls[t]) {                                                         \
        bool any = false;                                                      \
        for (int64_t r = 0; r < n; r++) {                                      \
            T v = d[r];                                                        \
            if (v == (NUL)) continue;                                          \
            if (!any || v < mn) mn = v;                                        \
            if (!any || v > mx) mx = v;                                        \
            any = true;                                                        \
        }                                                                      \
        if (!any) mn = mx = 0;   /* every row null: no row uses the term */    \
    } else {                                                                   \
        for (int64_t b = 0; b < n; b += 8192) {                                \
            int64_t e = n - b > 8192 ? b + 8192 : n;                           \
            ACC bs = 0;                                                        \
            for (int64_t r = b; r < e; r++) {                                  \
                T v = d[r];                                                    \
                mn = v < mn ? v : mn; mx = v > mx ? v : mx; bs += v;           \
            }                                                                  \
            s += bs;                                                           \
        }                                                                      \
    }                                                                          \
    iv[t] = (np_iv_t){ mn, mx }; sums[t] = s;                                  \
} while (0)

/* A null-free I64 term's bounds from the high 32 bits of its rows: every
 * row lies in [hmin * 2^32, hmax * 2^32 + 2^32 - 1], up to 2^32 wider than
 * the rows' min and max.  The scan is a 32-bit min and max per four rows
 * where exact 64-bit extremes take a compare and a select per two; on one
 * core that is what an affine I64 SUM / AVG pays over a plain sum.  A slice
 * the wider interval cannot prove or lift (a row within 2^32 of a wrap or
 * of the null, rows across a 2^32 boundary) is scanned again exactly
 * (np_scan_fn); np_prove keeps a capture, whose bounds stay with the
 * column, and an AVG whose coefficients no such interval can lift, on the
 * exact scan alone. */
static void np_scan_i64_hi(const int64_t* restrict d, int64_t n, np_iv_t* iv, int64_t* sum) {
    int32_t mn = INT32_MAX, mx = INT32_MIN;
    uint64_t s = 0;
    for (int64_t r = 0; r < n; r++) {
        int64_t v = d[r];
        int32_t h = (int32_t)(v >> 32);
        mn = h < mn ? h : mn;
        mx = h > mx ? h : mx;
        s += (uint64_t)v;
    }
    *iv = (np_iv_t){ (__int128)mn * ((__int128)1 << 32),
                     (__int128)mx * ((__int128)1 << 32) + (((__int128)1 << 32) - 1) };
    *sum = (int64_t)s;
}

static void np_scan_fn(void* ctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    np_scan_ctx_t* x = (np_scan_ctx_t*)ctx;
    if (atomic_load_explicit(&x->fail, memory_order_relaxed)) return;
    int64_t n = end - start;
    if (n <= 0) return;
    np_iv_t iv[AGG_LINEAR_MAX_TERMS] = {{0}};
    int64_t sums[AGG_LINEAR_MAX_TERMS];
    np_iv_t root;
    bool ok = false;
    /* First the high-word bounds where allowed; a slice they cannot prove
     * (or, for an AVG, lift) is scanned again for its exact extremes, so
     * it ends on the route the exact scan alone would take. */
    for (int exact = !x->coarse; exact < 2; exact++) {
        bool coarse = false;
        for (uint8_t t = 0; t < x->prog->n_terms; t++) {
            if (!x->data[t]) { iv[t] = x->glob[t]; continue; }
            switch (x->prog->types[t]) {
            case RAY_I64:
                if (!exact && !x->nulls[t]) {
                    np_scan_i64_hi((const int64_t*)x->data[t] + start, n, &iv[t], &sums[t]);
                    coarse = true;
                } else {
                    NP_SCAN(int64_t, NULL_I64, uint64_t);
                }
                break;
            case RAY_I16: NP_SCAN(int16_t, NULL_I16, int32_t); break;
            case RAY_I32: NP_SCAN(int32_t, NULL_I32, int64_t); break;
            default:      NP_SCAN(uint8_t, (uint8_t)0, int32_t); break;   /* U8: never nulls[] */
            }
        }
        ok = np_eval(x->prog, iv, &root);
        if (!coarse || (ok && !(x->wide && (root.hi - root.lo) * n > UINT64_MAX))) break;
    }
    if (!ok) {
        int64_t w;
        if (x->wrap && np_wrap_slice(x, start, end, &w)) {   /* the rows are cache-hot */
            atomic_fetch_add_explicit(&x->wsum, (uint64_t)w, memory_order_relaxed);
            atomic_fetch_add_explicit(&x->wslices, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&x->rows, n, memory_order_relaxed);
            return;
        }
        atomic_store_explicit(&x->fail, true, memory_order_relaxed);
        return;
    }
    if (x->capture) {
        int64_t lo = iv[0].lo, hi = iv[0].hi;
        int64_t v = atomic_load_explicit(&x->min, memory_order_relaxed);
        while (lo < v && !atomic_compare_exchange_weak_explicit(&x->min, &v, lo,
                   memory_order_relaxed, memory_order_relaxed)) {}
        v = atomic_load_explicit(&x->max, memory_order_relaxed);
        while (hi > v && !atomic_compare_exchange_weak_explicit(&x->max, &v, hi,
                   memory_order_relaxed, memory_order_relaxed)) {}
    }
    if (x->wide) {
        /* Lift the modular slice total relative to its proven lower bound.
         * If the interval spans a full modulus there is no unique lift:
         * leave the total to the ordinary wide AVG kernel. */
        if ((root.hi - root.lo) * n > UINT64_MAX) {
            atomic_store_explicit(&x->wide_total, true, memory_order_relaxed);
        } else {
            uint64_t lo = (uint64_t)x->wide->bias_i64 * n;
            for (uint8_t t = 0; t < x->prog->n_terms; t++)
                lo += (uint64_t)sums[t] * x->coeff[t];
            __int128 lower = root.lo * n;
            __int128 exact = lower + (uint64_t)(lo - (uint64_t)lower);
            uint64_t old = atomic_fetch_add_explicit(&x->low, lo, memory_order_relaxed);
            atomic_fetch_add_explicit(&x->high, (uint64_t)(exact >> 64) + (old > UINT64_MAX - lo), memory_order_relaxed);
        }
    }
    for (uint8_t t = 0; t < x->prog->n_terms; t++)
        if (x->collect && !x->wide && x->data[t])
            atomic_fetch_add_explicit(&x->sum[t], (uint64_t)sums[t], memory_order_relaxed);
    atomic_fetch_add_explicit(&x->pass_rows, n, memory_order_relaxed);
    atomic_fetch_add_explicit(&x->rows, n, memory_order_relaxed);
}
#undef NP_SCAN

/* The pass's totals (np_prove): sums[t] keyed by p->syms over pass_rows
 * proved rows, wsum the per-row total of the rest. */
typedef struct {
    int64_t hi, low;
    bool lifted;
    bool    summed;       /* every term was read: the totals below hold */
    bool    partial;      /* some rows were summed per row: only the total holds */
    int64_t sums[AGG_LINEAR_MAX_TERMS];
    int64_t pass_rows;
    int64_t wsum;
} np_total_t;

typedef enum { NP_NO, NP_PROVED, NP_NEED_SCAN } np_res_t;

/* Prove that no row of the narrow nodes of `root` wraps or reads as null
 * (NP_PROVED at once when the tree has none).  nrows: the rows the plan
 * sums.  scan: a min/max pass may run (else NP_NEED_SCAN where one would,
 * counted nowhere).  tot (optional): the pass's totals, which need
 * null-free terms; with tot->partial preset, a slice that cannot be proved
 * is summed per row instead of failing the pass (the caller then takes the
 * total and nothing else).  A failed bind: NP_NO with *err. */
static np_res_t np_prove(ray_graph_t* g, ray_t* tbl, ray_op_t* root, int64_t nrows, bool scan,
                         np_prog_t* p, np_total_t* tot, const linear_expr_i64_t* wide, affine_bounds_t* bounds, ray_t** err) {
    bool want_partial = tot && tot->partial;
    if (tot) memset(tot, 0, sizeof(*tot));
    memset(p, 0, sizeof(*p));
    if (!np_needs_proof(g, root, 0)) return NP_PROVED;
    if (!np_build(g, root, p, 0)) {
        np_count(NARROW_SUM_REFUSED);
        return NP_NO;
    }
    np_iv_t iv[AGG_LINEAR_MAX_TERMS] = {{0}};
    for (uint8_t t = 0; t < p->n_terms; t++) iv[t] = np_type_iv(p->types[t]);
    if (np_eval(p, iv, NULL)) { np_count(NARROW_SUM_TYPE); return NP_PROVED; }

    ray_col_src_t* srcs[AGG_LINEAR_MAX_TERMS];
    bool tight = false;
    for (uint8_t t = 0; t < p->n_terms; t++) {
        if (ray_col_bind_declines(tbl, p->syms[t])) goto refuse;
        srcs[t] = ray_graph_bind_col(g, tbl, p->syms[t], err);
        if (!srcs[t]) return NP_NO;
        if (srcs[t]->parted) goto refuse;
        np_iv_t m;
        if (np_meta_bounds(srcs[t], &m)) { iv[t] = m; tight = true; }
    }
    if (tight && np_eval(p, iv, NULL)) { np_count(NARROW_SUM_META); return NP_PROVED; }

    /* the pass: over the narrow terms of plain columns (a column without
     * metadata and not plain cannot be proved here) */
    np_scan_ctx_t x;
    memset(&x, 0, sizeof x);
    x.prog = p;
    bool all = true;
    for (uint8_t t = 0; t < p->n_terms; t++) {
        x.glob[t] = iv[t];
        int8_t ty = p->types[t];
        bool scan_col = ty == RAY_U8 || ty == RAY_I16 || ty == RAY_I32 || ty == RAY_I64;
        const void* base = scan_col ? ray_col_src_base(srcs[t]) : NULL;
        if (!base || srcs[t]->type != ty || srcs[t]->len != nrows) { all = false; continue; }
        x.data[t] = base;
        x.nulls[t] = srcs[t]->may_null && ty != RAY_U8;
        if (x.nulls[t]) all = false;
    }
    bool any = false;
    for (uint8_t t = 0; t < p->n_terms; t++) any |= x.data[t] != NULL;
    if (!any || nrows <= 0) goto refuse;
    if (!scan) return NP_NEED_SCAN;
    ray_pool_t* pool = ray_pool_get();
    bool par = ray_pool_par_dispatch_ok(pool, nrows, RAY_PARALLEL_THRESHOLD);
    if (bounds && par && all && p->n_terms == 1 && p->n_nodes == 3 &&
        srcs[0]->obj->type == RAY_I64 && p->types[0] == RAY_I64 && !tot && !wide &&
        !atomic_load_explicit(&pool->cancelled, memory_order_relaxed)) {
        if (bounds->obj == srcs[0]->obj && bounds->base == x.data[0] && bounds->rows == nrows) {
            iv[0] = (np_iv_t){ bounds->lo, bounds->hi };
            if (np_eval(p, iv, NULL)) return NP_PROVED;
            goto refuse;
        }
        x.capture = !bounds->obj;
        atomic_init(&x.min, INT64_MAX);
        atomic_init(&x.max, INT64_MIN);
    }
    if (nrows >= RAY_PARALLEL_THRESHOLD) {
        /* Four sample blocks first: rows that can wrap usually show in any
         * block, and then no pass is made. */
        np_scan_ctx_t smp;
        memset(&smp, 0, sizeof smp);
        smp.prog = p;
        memcpy(smp.glob, x.glob, sizeof x.glob);
        memcpy(smp.data, x.data, sizeof x.data);
        memcpy(smp.nulls, x.nulls, sizeof x.nulls);
        for (int64_t k = 0; k < 4; k++) {
            int64_t s0 = nrows / 4 * k;
            np_scan_fn(&smp, 0, s0, s0 + RAY_MORSEL_ELEMS);   /* nrows >= 64 morsels */
        }
        if (atomic_load_explicit(&smp.fail, memory_order_relaxed)) {
            np_count(NARROW_SUM_SAMPLE);
            return NP_NO;
        }
    }
    /* the root narrow and every row's value in its width: below 2^32 rows
     * the total cannot leave int64 */
    x.collect = tot && all;
    if (wide && x.collect && op_base_type(root) == RAY_I64) {
        x.wide = wide;
        for (uint8_t t = 0; t < p->n_terms; t++)
            for (uint8_t k = 0; k < wide->n_terms; k++)
                if (wide->syms[k] == p->syms[t]) x.coeff[t] = wide->coeff_i64[k];
    }
#if defined(__aarch64__)
    /* High-word bounds are at least 2^32 wide: an AVG lift with
     * coefficients past 2^64 / (2^32 * NP_SLICE) in total would refuse every
     * slice they bound, so those take the exact scan from the start. */
    x.coarse = !x.capture;
    if (x.wide) {
        __int128 w = 0;
        for (uint8_t t = 0; t < p->n_terms; t++)
            w += x.coeff[t] < 0 ? -(__int128)x.coeff[t] : (__int128)x.coeff[t];
        if (w * ((__int128)1 << 32) * NP_SLICE > (__int128)UINT64_MAX) x.coarse = false;
    }
#else
    /* The high-word bounds are arm64 only, as parity_sum_slice's bound
     * pass: on AVX2 the high words cost a cross-lane shuffle per vector,
     * and the exact scan runs fewer instructions (#1463). */
    x.coarse = false;
#endif
    x.wrap = want_partial && all && op_narrow_int(root) && p->max_depth <= NP_MAX_DEPTH &&
             nrows <= ((int64_t)1 << 32);
    /* slices of 64K rows: the per-slice proof and its atomics stay off the
     * per-row cost, and a slice that fails ends the pass */
    if (par)
        ray_pool_dispatch_grain(pool, np_scan_fn, &x, nrows, NP_SLICE);
    else
        for (int64_t s0 = 0; s0 < nrows && !atomic_load_explicit(&x.fail, memory_order_relaxed); s0 += NP_SLICE)
            np_scan_fn(&x, 0, s0, nrows - s0 > NP_SLICE ? s0 + NP_SLICE : nrows);
    if (atomic_load_explicit(&x.fail, memory_order_relaxed) ||
        atomic_load_explicit(&x.rows, memory_order_relaxed) != nrows)
        goto refuse;   /* a slice that could not be proved, or a cancel */
    if (x.capture && !atomic_load_explicit(&pool->cancelled, memory_order_relaxed))
        *bounds = (affine_bounds_t){ srcs[0]->obj, x.data[0], nrows,
            atomic_load_explicit(&x.min, memory_order_relaxed),
            atomic_load_explicit(&x.max, memory_order_relaxed) };
    bool partial = atomic_load_explicit(&x.wslices, memory_order_relaxed) > 0;
    np_count(partial ? NARROW_SUM_PARTIAL : NARROW_SUM_SCAN);
    if (all && tot && !atomic_load_explicit(&x.wide_total, memory_order_relaxed)) {
        for (uint8_t t = 0; t < p->n_terms; t++)
            tot->sums[t] = (int64_t)atomic_load_explicit(&x.sum[t], memory_order_relaxed);
        tot->pass_rows = atomic_load_explicit(&x.pass_rows, memory_order_relaxed);
        tot->wsum = (int64_t)atomic_load_explicit(&x.wsum, memory_order_relaxed);
        tot->lifted = x.wide != NULL;
        tot->hi = atomic_load_explicit(&x.high, memory_order_relaxed);
        tot->low = atomic_load_explicit(&x.low, memory_order_relaxed);
        tot->summed = true;
        tot->partial = partial;
    }
    return NP_PROVED;
refuse:
    np_count(NARROW_SUM_REFUSED);
    return NP_NO;
}

/* Parse an expression tree into integer linear form:
 *   sum(coeff[i] * scan(sym[i])) + bias
 * Supports +, -, unary -, and multiplication by integer constants.  A
 * narrow node parses as any other: the caller holds the no-wrap proof. */
static bool parse_linear_i64_expr(ray_graph_t* g, ray_op_t* op, linear_expr_i64_t* out) {
    if (!g || !op || !out) return false;
    memset(out, 0, sizeof(*out));

    int64_t c = 0;
    if (const_expr_to_i64(g, op, &c)) {
        out->bias_i64 = c;
        return true;
    }

    if (op->opcode == OP_SCAN) {
        ray_op_ext_t* ext = find_ext(g, op->id);
        if (!ext || ext->base.opcode != OP_SCAN) return false;
        out->n_terms = 1;
        out->syms[0] = ext->sym;
        out->coeff_i64[0] = 1;
        return true;
    }

    if (op->opcode == OP_NEG && op->arity == 1 && op_child(g, op, 0)) {
        linear_expr_i64_t inner;
        if (!parse_linear_i64_expr(g, op_child(g, op, 0), &inner)) return false;
        linear_expr_scale(&inner, -1);
        *out = inner;
        return true;
    }

    if ((op->opcode == OP_ADD || op->opcode == OP_SUB) &&
        op->arity == 2 && op_child(g, op, 0) && op_child(g, op, 1)) {
        linear_expr_i64_t lhs;
        linear_expr_i64_t rhs;
        if (!parse_linear_i64_expr(g, op_child(g, op, 0), &lhs)) return false;
        if (!parse_linear_i64_expr(g, op_child(g, op, 1), &rhs)) return false;
        *out = lhs;
        return linear_expr_add_scaled(out, &rhs, op->opcode == OP_ADD ? 1 : -1);
    }

    if (op->opcode == OP_MUL && op->arity == 2 && op_child(g, op, 0) && op_child(g, op, 1)) {
        int64_t k = 0;
        linear_expr_i64_t side;
        if (const_expr_to_i64(g, op_child(g, op, 0), &k) &&
            parse_linear_i64_expr(g, op_child(g, op, 1), &side)) {
            linear_expr_scale(&side, k);
            *out = side;
            return true;
        }
        if (const_expr_to_i64(g, op_child(g, op, 1), &k) &&
            parse_linear_i64_expr(g, op_child(g, op, 0), &side)) {
            linear_expr_scale(&side, k);
            *out = side;
            return true;
        }
    }

    return false;
}

/* True when a column `op` reads may hold nulls, a term the linear form
 * dropped for a zero coefficient ((* y 0), (- y y)) included: the per-row
 * answer skips its null rows, so the plan must not take the shape. */
static bool linear_reads_nullable(ray_graph_t* g, ray_t* tbl, ray_op_t* op, int depth, ray_t** err) {
    if (!op || depth > 64) return true;
    if (op->opcode == OP_SCAN) {
        ray_op_ext_t* ext = find_ext(g, op->id);
        if (!ext || ext->base.opcode != OP_SCAN || ray_col_bind_declines(tbl, ext->sym)) return true;
        ray_col_src_t* src = ray_graph_bind_col(g, tbl, ext->sym, err);
        return !src || src->may_null;
    }
    for (int i = 0; i < op->arity; i++)
        if (linear_reads_nullable(g, tbl, op_child(g, op, i), depth + 1, err)) return true;
    return false;
}

typedef struct {
    const uint64_t *x, *y;
    uint64_t k, c, mask, mul_hit, final_hit;
    bool nested;
    ray_pool_t* pool;
    _Atomic(uint64_t) total, rows;
    _Atomic(bool) count;   /* a slice's bounds held a hit: count from now on */
} parity_sum_ctx_t;

static bool parity_literal(ray_graph_t* g, ray_op_t* op, uint64_t* out) {
    ray_op_ext_t* e = op && op->opcode == OP_CONST ? find_ext(g, op->id) : NULL;
    if (!e || !e->literal || e->literal->type != -RAY_I64 || RAY_ATOM_IS_NULL(e->literal)) return false;
    *out = (uint64_t)e->literal->i64;
    return true;
}

/* Match syntax, not just the flattened coefficients: each arithmetic node
 * can produce a null which propagates through its parent. */
static bool parity_shape(ray_graph_t* g, ray_op_t* root, parity_sum_ctx_t* q) {
    ray_op_t *a = op_child(g, root, 0), *b = op_child(g, root, 1);
    bool reversed = a && a->opcode == OP_CONST;
    if (reversed) { ray_op_t* t = a; a = b; b = t; }
    uint64_t v;
    if (!a || !parity_literal(g, b, &v)) return false;
    q->k = 1;
    if (root->opcode == OP_ADD) {
        q->c = v;
        if (a->opcode == OP_MUL && a->arity == 2 && op_base_type(a) == RAY_I64) {
            b = op_child(g, a, 1);
            a = op_child(g, a, 0);
            if (!parity_literal(g, b, &q->k)) return false;
            q->nested = q->c != 0;
        }
    } else if (root->opcode == OP_SUB) {
        q->k = reversed ? UINT64_MAX : 1;
        q->c = reversed ? v : -v;
    } else if (root->opcode == OP_MUL) q->k = v;
    else return false;
    if (!a || a->opcode != OP_SCAN) return false;
    if (!q->k) return true; /* known non-null source times zero */

    /* k*x == target mod 2^64: divide out gcd(k,2^64), then invert
     * the odd factor modulo the remaining power of two. Each Newton
     * step doubles the number of correct low bits (initially one). */
    unsigned shift = (unsigned)__builtin_ctzll(q->k);
    uint64_t odd = q->k >> shift, inv = 1;
    for (int i = 0; i < 6; i++) inv *= 2 - odd * inv;
    uint64_t h = UINT64_C(1) << 63, target = h - q->c;
    q->mask = UINT64_MAX >> shift;
    q->mul_hit = ((h >> shift) * inv) & q->mask;
    /* An indivisible target has no preimage. Then shift > 0, so
     * UINT64_MAX lies outside the range of masked inputs. */
    q->final_hit = (target & ((UINT64_C(1) << shift) - 1)) ? UINT64_MAX :
                   ((target >> shift) * inv) & q->mask;
    return true;
}
#if defined(__aarch64__)
/* Can a row in b have (v & m) == t?  m + 1 is a power of two M, and v & m
 * is v mod M: the least such v at or above b.lo is b.lo + (t - b.lo) mod M. */
static bool parity_may_hit(np_iv_t b, uint64_t m, uint64_t t) {
    if (t > m) return false;
    __int128 M = (__int128)m + 1, r = ((__int128)t - b.lo) % M;
    if (r < 0) r += M;
    return b.lo + r <= b.hi;
}
#endif
static void parity_sum_slice(void* ctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    parity_sum_ctx_t* q = ctx;
    if (ray_interrupted() || (q->pool && atomic_load_explicit(&q->pool->cancelled, memory_order_acquire))) return;
    /* Skipping INT64_MIN toggles bit 63 once per odd number of hits.  On
     * one core the pass is compute-bound, so it keeps the vector steps
     * per row few: a slice whose high-word bounds hold no input that can
     * hit is summed with no compare at all; otherwise the hits are counted
     * (a compare's all-ones lane subtracts straight into the counter,
     * where a parity bit costs a mask as well), and an odd k, whose mask
     * is all ones, skips the mask. */
    uint64_t s = 0, hits = 0;
    const uint64_t h = UINT64_C(1) << 63;
    const uint64_t* restrict x = q->x;
    if (q->y) {
        const uint64_t* restrict y = q->y;
        for (int64_t i = lo; i < hi; i++) {
            uint64_t row = x[i] + y[i];
            s += row;
            hits += row == h;
        }
    } else if (!q->k) {
        s = (uint64_t)(hi-lo) * q->c;
    } else {
        const uint64_t m = q->mask, f = q->final_hit, mh = q->mul_hit;
        uint64_t skipped = 0;
        /* First the rows' high-word bounds and their sum: when no input
         * in the bounds can make a hit, that is the slice's whole pass.
         * Otherwise the slice is counted row by row below (cache-hot), and
         * so is every slice after it: rows whose bounds hold a hit once
         * likely do again, and then the bound pass is pure cost. */
        bool counted = true;
#if defined(__aarch64__)
        /* arm64 only: NEON takes the high words with a narrowing shift, so
         * the bound pass is cheaper than counting.  On AVX2 the high words
         * cost a cross-lane shuffle per vector, and the pass ran 11% more
         * instructions than counting the rows straight away (#1463). */
        if (!atomic_load_explicit(&q->count, memory_order_relaxed)) {
            np_iv_t b;
            int64_t bs;
            np_scan_i64_hi((const int64_t*)x + lo, hi - lo, &b, &bs);
            if (!parity_may_hit(b, m, f) && !(q->nested && parity_may_hit(b, m, mh))) {
                s = (uint64_t)bs;
                counted = false;
            } else {
                atomic_store_explicit(&q->count, true, memory_order_relaxed);
            }
        }
#endif
        if (counted && q->nested) {
            /* c != 0: the two hit sets are disjoint. The raw affine sum
             * includes h+c for each generated multiply null; remove all
             * of it, not just bit 63. */
            if (m == UINT64_MAX) {
                for (int64_t i = lo; i < hi; i++) {
                    uint64_t v = x[i];
                    s += v;
                    skipped += v == mh;
                    hits += v == f;
                }
            } else if (f > m) {
                for (int64_t i = lo; i < hi; i++) {
                    uint64_t v = x[i];
                    s += v;
                    skipped += (v & m) == mh;
                }
            } else {
                for (int64_t i = lo; i < hi; i++) {
                    uint64_t v = x[i], bits = v & m;
                    s += v;
                    skipped += bits == mh;
                    hits += bits == f;
                }
            }
        } else if (counted && m == UINT64_MAX) {
            for (int64_t i = lo; i < hi; i++) {
                uint64_t v = x[i];
                s += v;
                hits += v == f;
            }
        } else if (counted) {
            for (int64_t i = lo; i < hi; i++) {
                uint64_t v = x[i];
                s += v;
                hits += (v & m) == f;
            }
        }
        s = s*q->k + (uint64_t)(hi-lo)*q->c - skipped*(h+q->c);
    }
    atomic_fetch_add_explicit(&q->total, s ^ ((hits & 1) << 63), memory_order_relaxed);
    atomic_fetch_add_explicit(&q->rows, (uint64_t)(hi-lo), memory_order_relaxed);
}
/* Detect SUM/AVG integer-linear inputs for scalar aggregate fast path.
 * Example: (v1 + 1) * 2, v1 + v2 + 1 */
bool try_linear_sumavg_input_i64(ray_graph_t* g, ray_t* tbl, ray_op_t* input_op, bool lone, bool avg,
                                        agg_linear_t* out_plan, ray_t** err) {
    *err = NULL;
    if (!g || !tbl || !input_op || !out_plan) return false;
    linear_expr_i64_t lin;
    if (!parse_linear_i64_expr(g, input_op, &lin)) return false;

    memset(out_plan, 0, sizeof(*out_plan));
    out_plan->n_terms = lin.n_terms;
    out_plan->bias_i64 = lin.bias_i64;
    /* Every decision first, from the bound sources; the plain columns are
     * requested only once the plan is certain (a decline decodes nothing). */
    ray_col_src_t* srcs[AGG_LINEAR_MAX_TERMS];
    for (uint8_t i = 0; i < lin.n_terms; i++) {
        if (ray_col_bind_declines(tbl, lin.syms[i])) return false;
        srcs[i] = ray_graph_bind_col(g, tbl, lin.syms[i], err);
        if (!srcs[i]) return false;
        if (srcs[i]->parted || !type_is_linear_i64_col(srcs[i]->type)) return false;
        /* scalar_sum_linear_i64_fn reads slots raw via scalar_i64_at;
         * any nullable term would poison the sum with NULL_I{16,32,64}
         * sentinels.  Refuse the fast plan and let the caller fall back
         * to the generic masked path. */
        if (srcs[i]->may_null) return false;
        /* the plan reads whole-column pointers: an encoded term not yet
         * materialized declines (a shape decline, *err NULL), and the
         * scalar route evaluates the expression by range reads instead */
        if (!ray_col_src_base(srcs[i])) return false;
    }
    if (linear_reads_nullable(g, tbl, input_op, 0, err)) return false;
    /* a narrow tree: the plan only under the no-wrap proof, whose pass
     * also leaves the terms' totals when it read every one; a lone
     * aggregate, which takes the total alone, lets the pass sum a slice it
     * cannot prove row by row */
    int64_t nrows = ray_table_nrows(tbl);
    np_prog_t np;
    np_total_t tot = { .partial = lone };
    np_iv_t existing_bounds;
    bool pair = lin.n_terms == 2 && input_op->opcode == OP_ADD && input_op->arity == 2 &&
                op_child(g,input_op,0)->opcode == OP_SCAN && op_child(g,input_op,1)->opcode == OP_SCAN;
    if (lone && !avg && nrows >= NP_SLICE && (lin.n_terms == 1 || pair) && input_op->arity == 2 &&
        op_base_type(input_op) == RAY_I64 && srcs[0]->type == RAY_I64 &&
        srcs[0]->obj->type == RAY_I64 && !(srcs[0]->attrs & RAY_ATTR_SLICE) && srcs[0]->len == nrows &&
        !np_meta_bounds(srcs[0], &existing_bounds)) {
        if (pair && (srcs[1]->type != RAY_I64 || srcs[1]->obj->type != RAY_I64 ||
                     (srcs[1]->attrs & RAY_ATTR_SLICE) || srcs[1]->len != nrows ||
                     np_meta_bounds(srcs[1], &existing_bounds))) pair = false;
        parity_sum_ctx_t q = {.x = ray_col_src_base(srcs[0])};
        if (pair) q.y = ray_col_src_base(srcs[1]);
        if (pair || (lin.n_terms == 1 && parity_shape(g, input_op, &q))) {
            ray_pool_t* pool = q.pool = ray_pool_get();
            if (ray_pool_par_dispatch_ok(pool,nrows,RAY_PARALLEL_THRESHOLD))
                ray_pool_dispatch_grain(pool,parity_sum_slice,&q,nrows,NP_SLICE);
            else for (int64_t lo = 0; lo < nrows && !ray_interrupted(); lo += NP_SLICE)
                parity_sum_slice(&q,0,lo,nrows-lo > NP_SLICE ? lo+NP_SLICE : nrows);
            if (atomic_load_explicit(&q.rows,memory_order_relaxed) != (uint64_t)nrows || ray_interrupted() ||
                (pool && atomic_load_explicit(&pool->cancelled,memory_order_acquire))) return false;
            for (uint8_t i = 0; i < lin.n_terms; i++) {
                out_plan->term_ptrs[i] = ray_data(srcs[i]->obj);
                out_plan->term_types[i] = RAY_I64;
                out_plan->coeff_i64[i] = lin.coeff_i64[i];
            }
            out_plan->enabled = out_plan->pre = out_plan->pre_only = true;
            out_plan->pre_sum = (int64_t)atomic_load_explicit(&q.total,memory_order_relaxed);
            out_plan->pre_hi = (out_plan->pre_sum < 0 ? -1 : 0);
            return true;
        }
    }
    if (np_prove(g, tbl, input_op, nrows, true, &np, lone ? &tot : NULL, avg ? &lin : NULL, NULL, err) != NP_PROVED) return false;
    for (uint8_t i = 0; i < lin.n_terms; i++) {
        ray_t* col = NULL;
        *err = ray_col_src_plain(srcs[i], &col);   /* ready-only */
        if (*err) return false;
        out_plan->term_ptrs[i] = ray_data(col);
        out_plan->term_types[i] = srcs[i]->type;
        out_plan->coeff_i64[i] = lin.coeff_i64[i];
    }
    /* Use the modular linear sum as a signed total only when it is exact:
     * narrow results fit at this row limit; for I64 np_prove checked the
     * root interval of every slice against the full row count. */
    if (tot.summed && ((op_narrow_int(input_op) && nrows <= ((int64_t)1 << 32)) ||
                       op_base_type(input_op) == RAY_I64)) {
        int64_t s = wrap_add_i64(wrap_mul_i64(lin.bias_i64, tot.pass_rows), tot.wsum);
        bool ok = true;
        for (uint8_t i = 0; i < lin.n_terms && ok; i++) {
            uint8_t k = 0;
            while (k < np.n_terms && np.syms[k] != lin.syms[i]) k++;
            if (k == np.n_terms) { ok = false; break; }
            s = wrap_add_i64(s, wrap_mul_i64(lin.coeff_i64[i], tot.sums[k]));
        }
        if (tot.lifted) s = tot.low;
        out_plan->pre_hi = tot.lifted ? tot.hi : (s < 0 ? -1 : 0);
        if (ok) { out_plan->pre = true; out_plan->pre_sum = s; out_plan->pre_only = tot.partial; }
    }
    if (tot.partial && !out_plan->pre_only) return false;   /* the rows' plan does not hold */
    out_plan->enabled = true;
    return true;
}

/* Detect SUM/AVG inputs of form (scan a * scan b) with a FLOAT product:
 * both columns flat and null-free, at least one RAY_F64, the other F64 or
 * integer-family.  int x int stays on the materialized path — its overflow
 * semantics (expr marks i64 overflow as null) must not silently change.
 * The fused read promotes each side to double exactly like expr's
 * promote(), so the accumulated sum is bit-compatible. */
bool try_prod_sumavg_input_f64(ray_graph_t* g, ray_t* tbl, ray_op_t* input_op,
                               agg_prod_t* out, ray_t** err) {
    *err = NULL;
    if (!g || !tbl || !input_op || !out) return false;
    if (input_op->opcode != OP_MUL || input_op->arity != 2) return false;
    ray_op_t* lhs = op_child(g, input_op, 0);
    ray_op_t* rhs = op_child(g, input_op, 1);
    if (!lhs || !rhs) return false;
    if (lhs->opcode != OP_SCAN || rhs->opcode != OP_SCAN) return false;
    ray_op_ext_t* lx = find_ext(g, lhs->id);
    ray_op_ext_t* rx = find_ext(g, rhs->id);
    if (!lx || !rx) return false;
    if (ray_col_bind_declines(tbl, lx->sym) || ray_col_bind_declines(tbl, rx->sym))
        return false;
    ray_col_src_t* sa = ray_graph_bind_col(g, tbl, lx->sym, err);
    if (!sa) return false;
    ray_col_src_t* sb = ray_graph_bind_col(g, tbl, rx->sym, err);
    if (!sb) return false;
    if (sa->parted || sb->parted) return false;
    if (sa->may_null || sb->may_null)
        return false;
    /* whole-column pointers only: an encoded side not yet materialized
     * declines (the input is evaluated by range reads instead) */
    if (!ray_col_src_base(sa) || !ray_col_src_base(sb)) return false;
    #define PROD_OK_T(t) ((t) == RAY_F64 || (t) == RAY_I64 || (t) == RAY_I32 || \
                          (t) == RAY_I16 || (t) == RAY_U8  || (t) == RAY_BOOL)
    if (!PROD_OK_T(sa->type) || !PROD_OK_T(sb->type)) return false;
    #undef PROD_OK_T
    if (sa->type != RAY_F64 && sb->type != RAY_F64) return false;

    ray_t* ca = NULL;
    ray_t* cb = NULL;
    *err = ray_col_src_plain(sa, &ca);   /* ready-only */
    if (*err) return false;
    *err = ray_col_src_plain(sb, &cb);   /* ready-only */
    if (*err) return false;
    out->enabled = true;
    out->pa = ray_data(ca); out->ta = sa->type; out->aa = sa->attrs;
    out->pb = ray_data(cb); out->tb = sb->type; out->ab = sb->attrs;
    return true;
}

/* The affine plan's column object: the ready plain column (generation 0,
 * or a published materialization), else the bound source's own object (a
 * RAY_ENCCOL), which the caller binds and reads by range.  Never decodes. */
static ray_t* affine_base_obj(ray_col_src_t* src) {
    ray_t* ready = ray_col_src_ready(src);
    return ready ? ready : src->obj;
}

/* A delayed F64 bias is equivalent to per-row F64 addition only when every
 * addition and the entire reduction are exact.  Bound this from the type and
 * row count, without reading the column.  I64 has no useful type-wide bound:
 * casting a value above 2^53 can discard bits before the addition. */
static bool affine_int_f64_bias_exact(int8_t bt, double bias, int64_t nrows,
                                      bool may_null) {
    if (may_null || nrows <= 0 || !isfinite(bias) || trunc(bias) != bias)
        return false;
    long double max_abs;
    switch (bt) {
        case RAY_I32:  max_abs = 2147483648.0L; break;
        case RAY_I16:  max_abs = 32768.0L; break;
        case RAY_U8:   max_abs = 255.0L; break;
        case RAY_BOOL: max_abs = 1.0L; break;
        default: return false;
    }
    return ((max_abs + fabsl((long double)bias)) * (long double)nrows) <=
           9007199254740992.0L;
}

/* Detect SUM/AVG affine inputs of form (scan +/- const) and return the scan's
 * column object (a plain vector, or a RAY_ENCCOL the caller binds: see
 * affine_base_obj) plus the additive bias so we can adjust results from
 * (sum,count) directly.  f64_bias_ok: the caller emits a FLOAT bias over an
 * integer column as F64 (agg_affine_t.f64). */
bool try_affine_sumavg_input(ray_graph_t* g, ray_t* tbl, ray_op_t* input_op,
                                    bool f64_bias_ok, bool defer_scan,
                                    ray_t** out_vec, agg_affine_t* out_affine, ray_t** err) {
    return try_affine_sumavg_pair(g, tbl, input_op, f64_bias_ok, defer_scan, NULL,
                                 out_vec, out_affine, err);
}

bool try_affine_sumavg_pair(ray_graph_t* g, ray_t* tbl, ray_op_t* input_op,
                                    bool f64_bias_ok, bool defer_scan, affine_bounds_t* bounds,
                                    ray_t** out_vec, agg_affine_t* out_affine, ray_t** err) {
    *err = NULL;
    if (!g || !tbl || !input_op || !out_vec || !out_affine) return false;
    if (input_op->opcode != OP_ADD && input_op->opcode != OP_SUB) return false;
    if (input_op->arity != 2 || !op_child(g, input_op, 0) || !op_child(g, input_op, 1)) return false;

    ray_op_t* lhs = op_child(g, input_op, 0);
    ray_op_t* rhs = op_child(g, input_op, 1);
    ray_op_t* base_op = NULL;
    int sign = 1;
    double c_f = 0.0;
    int64_t c_i = 0;
    bool c_is_f64 = false;

    double lhs_f = 0.0, rhs_f = 0.0;
    int64_t lhs_i = 0, rhs_i = 0;
    bool lhs_is_f64 = false, rhs_is_f64 = false;
    bool lhs_const = eval_const_numeric_expr(g, lhs, &lhs_f, &lhs_i, &lhs_is_f64);
    bool rhs_const = eval_const_numeric_expr(g, rhs, &rhs_f, &rhs_i, &rhs_is_f64);

    if (input_op->opcode == OP_ADD) {
        if (lhs_const) {
            base_op = rhs;
            sign = 1;
            c_f = lhs_f;
            c_i = lhs_i;
            c_is_f64 = lhs_is_f64;
        } else if (rhs_const) {
            base_op = lhs;
            sign = 1;
            c_f = rhs_f;
            c_i = rhs_i;
            c_is_f64 = rhs_is_f64;
        }
    } else { /* OP_SUB */
        if (rhs_const) {
            base_op = lhs;
            sign = -1;
            c_f = rhs_f;
            c_i = rhs_i;
            c_is_f64 = rhs_is_f64;
        }
    }
    if (!base_op) return false;

    ray_op_ext_t* base_ext = find_ext(g, base_op->id);
    if (!base_ext || base_ext->base.opcode != OP_SCAN) return false;
    if (ray_col_bind_declines(tbl, base_ext->sym)) return false;
    ray_col_src_t* base_src = ray_graph_bind_col(g, tbl, base_ext->sym, err);
    if (!base_src) return false;
    if (base_src->parted) return false;     /* a parted wrapper matches no arm below */
    /* (scan +/- c) with a narrow node: sum(scan) + n*c is the per-row sum
     * only under the no-wrap proof (both skip the base's null rows).  When
     * proving needs a pass over a null-free plain base, defer_scan leaves
     * the shape to the linear plan, whose pass sums as it goes. */
    {
        np_prog_t np;
        bool defer = defer_scan && !base_src->may_null && ray_col_src_base(base_src);
        np_res_t pr = np_prove(g, tbl, input_op, base_src->len, !defer, &np, NULL, NULL,
                               c_is_f64 ? NULL : bounds, err);
        if (pr != NP_PROVED) return false;
    }

    int8_t bt = base_src->type;
    ray_t* base_vec = NULL;
    if (bt == RAY_F64) {
        /* sum(x) + n*c is the per-row sum only while no x + c overflows:
         * an overflowing row is 0Nf per row and skipped (#1349).  Below
         * 2^970, half an ulp of DBL_MAX, no finite x can carry x + c past
         * it; a null c (x + 0Nf is all null) fails the test too. */
        double bias = (double)sign * (c_is_f64 ? c_f : (double)c_i);
        if (!(fabs(bias) < 0x1p970)) return false;
        base_vec = affine_base_obj(base_src);
        out_affine->enabled = true;
        out_affine->bias_f64 = bias;
        out_affine->bias_i64 = ray_cast_f64_to_i64_null(bias);
        *out_vec = base_vec;
        return true;
    }

    if (bt == RAY_I64 || bt == RAY_TIMESTAMP ||
        bt == RAY_I32 || bt == RAY_I16 || bt == RAY_U8 || bt == RAY_BOOL ||
        RAY_IS_SYM(bt)) {
        /* A FLOAT bias needs per-row F64 casts/additions.  Delay it only
         * when type and row-count bounds prove those operations, plus the
         * reduction, exact; otherwise evaluate the expression as written. */
        if (c_is_f64) {
            if (!f64_bias_ok || !affine_int_f64_bias_exact(bt, c_f,
                    base_src->len, base_src->may_null)) return false;
            base_vec = affine_base_obj(base_src);
            out_affine->enabled = true;
            out_affine->f64 = true;
            out_affine->bias_f64 = (double)sign * c_f;
            out_affine->bias_i64 = 0;
            *out_vec = base_vec;
            return true;
        }
        int64_t c = c_i;
        base_vec = affine_base_obj(base_src);
        out_affine->enabled = true;
        out_affine->bias_i64 = sign > 0 ? c : -c;
        out_affine->bias_f64 = (double)out_affine->bias_i64;
        *out_vec = base_vec;
        return true;
    }

    return false;
}

/* ============================================================================
 * Expression Compiler: morsel-batched fused evaluation
 *
 * Compiles an expression DAG (e.g. v1 + v2 * 3) into a flat instruction
 * array. Evaluates in morsel-sized chunks (1024 elements) with scratch
 * registers — never allocates full-length intermediate vectors.
 * ============================================================================ */

/* ── Phase-0 instrumentation: why did expr_compile bail? ──
 * Diagnostic counters, not synchronized — compiles run on the query
 * thread; benign races on parallel sessions are acceptable for stats. */
uint64_t ray_expr_bail_counts[EXPR_BAIL__N];
uint64_t ray_expr_compile_ok;
bool     ray_expr_disable; /* test knob: force the fallback path */
#ifdef DEBUG
/* #1474: narrow + - * nodes the compiler proved from column bounds */
_Atomic(uint64_t) ray_expr_bounded_narrows;
#endif

#define EXPR_BAIL(reason) do {                          \
    ray_expr_bail_counts[(reason)]++;                   \
    return false;                                       \
} while (0)

static void expr_stats_dump(void) {
    static const char* names[EXPR_BAIL__N] = {
        "root-shape", "graph-size", "depth", "regs", "ins",
        "mapcommon", "str", "guid", "nulls", "slice", "sym-domain",
        "const", "null-shape", "other",
    };
    fprintf(stderr, "expr_compile ok=%llu\n",
            (unsigned long long)ray_expr_compile_ok);
    for (int i = 0; i < EXPR_BAIL__N; i++)
        if (ray_expr_bail_counts[i])
            fprintf(stderr, "expr_compile bail %-10s %llu\n", names[i],
                    (unsigned long long)ray_expr_bail_counts[i]);
}

void ray_expr_stats_init(void) {
    if (ray_env_flag("RAY_EXPR_STATS")) atexit(expr_stats_dump);
}

/* Is this opcode an element-wise op suitable for expression compilation? */
static inline bool expr_is_f64_unary_math(uint16_t op) {
    return op == OP_SQRT || op == OP_LOG || op == OP_EXP ||
           (op >= OP_SIN && op <= OP_RECIPROCAL);
}

static inline bool expr_is_elementwise(uint16_t op) {
    return (op >= OP_NEG && op <= OP_CAST) ||
           (op >= OP_ADD && op <= OP_MAX2) ||
           op == OP_POW || (op >= OP_SIN && op <= OP_SIGNUM);
}

/* Magnitude bound of a narrow integer type's values: |v| < 2^bits.  63
 * (no bound) for every other type. */
static inline uint8_t expr_type_bits(int8_t t) {
    switch (t) {
    case RAY_BOOL: return 1;
    case RAY_U8:   return 8;
    case RAY_I16:  return 16;
    case RAY_I32:  return 32;
    default:       return 63;
    }
}

/* Insert CAST instruction to promote register to target type */
static uint8_t expr_ensure_type(ray_expr_t* out, uint8_t src, int8_t target) {
    if (out->regs[src].type == target) return src;
    if (out->n_regs >= EXPR_MAX_REGS || out->n_ins >= EXPR_MAX_INS) return src;
    uint8_t r = out->n_regs;
    out->regs[r].kind = REG_SCRATCH;
    out->regs[r].type = target;
    out->regs[r].nullable = out->regs[src].nullable;
    out->regs[r].null_src = out->regs[src].null_src;
    out->n_regs++;
    out->n_scratch++;
    out->ins[out->n_ins++] = (expr_ins_t){
        .opcode = OP_CAST, .dst = r, .src1 = src, .src2 = 0xFF,
        .null_aware = out->regs[src].nullable ? 1 : 0,
    };
    return r;
}

/* Can this instruction write a null sentinel into its destination even
 * when every source lane is a real value?  F64: any op that ray_f64_fin /
 * a zero-divisor test canonicalizes to NULL_F64 (overflow, x/0, sqrt(<0),
 * log(<=0), ...).  I64: ADD/SUB/MUL wrapping to the sentinel, zero-divisor
 * IDIV/MOD and the INT64_MIN overflow of NEG/ABS.  Such a destination is
 * nullable downstream (so CAST, I64 arithmetic and MIN2/MAX2 pick their null-aware
 * kernels) and, when nothing upstream is a nullable column, the output flag
 * comes from a precise sentinel scan rather than the conservative attr. */
static bool expr_op_generates_null(uint16_t op, int8_t ot, int8_t t1, bool binary, int8_t planned) {
    if (ot == RAY_F64) {
        switch (op) {
            case OP_ADD: case OP_SUB: case OP_MUL:
            case OP_DIV: case OP_IDIV: case OP_MOD: case OP_POW:
            case OP_SQRT: case OP_LOG: case OP_EXP:
            case OP_SIN: case OP_ASIN: case OP_COS: case OP_ACOS:
            case OP_TAN: case OP_ATAN: case OP_RECIPROCAL:
                return true;
            default:
                return false; /* NEG/ABS/CEIL/FLOOR/ROUND/CAST/MIN2/MAX2: finite -> finite */
        }
    }
    if (ot == RAY_I64) {
        if (binary) {
            if (op == OP_ADD || op == OP_SUB || op == OP_MUL) {
                /* Narrow nodes also use I64 scratch lanes, but wrap in their own width. */
                if (RAY_IS_PARTED(planned)) planned = (int8_t)RAY_PARTED_BASETYPE(planned);
                return planned == RAY_I64;
            }
            return op == OP_DIV || op == OP_IDIV || op == OP_MOD;
        }
        return (op == OP_NEG || op == OP_ABS) && t1 == RAY_I64;
    }
    return false;
}

/* `(+ temporal int)` and friends lower to the integer + / - with a CAST
 * back to the temporal type, flagged OP_FLAG_TEMPORAL_INT
 * (dag_temporal_int_arith, query.c).  The builtin reads a result that
 * wraps onto the lane's sentinel as a null, so that CAST is a null
 * producer: its register is nullable and the output is scanned for the
 * sentinel (expr_flag_output_nulls), where the integer kernels keep the
 * wrapped value as a number.  (The xbar CAST is not flagged.) */
static bool expr_temporal_arith_cast(ray_graph_t* g, ray_op_t* node) {
    (void)g;
    return node->opcode == OP_CAST && (node->flags & OP_FLAG_TEMPORAL_INT);
}

/* A CAST may target a temporal type (the DAG retags a bucketed temporal
 * column, see the xbar branch of compile_expr_dag).  TIMESTAMP is an I64
 * lane and DATE / TIME are I32 lanes: the kernels, and the capability table,
 * dispatch on the lane type. */
static inline int8_t expr_cast_lane_type(int8_t t) {
    if (t == RAY_TIMESTAMP) return RAY_I64;
    if (t == RAY_DATE || t == RAY_TIME) return RAY_I32;
    return t;
}

/* Which (opcode, dst-type, src1-type) shapes have null-aware kernel
 * variants?  Landing per-family:
 *   Task 5: CAST shapes + F64 arithmetic (IEEE-propagating, no variant needed)
 *   Task 6: I64 BOOL comparisons + AND/OR + ISNULL
 *   Task 7: I64 arithmetic (ADD/SUB/MUL/DIV/MOD/MIN2/MAX2/NEG/ABS) +
 *            F64 MIN2/MAX2 (non-IEEE-propagating, variant added) */
static bool expr_null_capable(uint8_t op, int8_t dt, int8_t t1) {
    if (op == OP_CAST) {
        dt = expr_cast_lane_type(dt);
        t1 = expr_cast_lane_type(t1);
        if (dt == RAY_F64 && t1 != RAY_F64) return true;  /* i64→f64: NaN map */
        if (dt == RAY_I64 && t1 == RAY_F64) return true;  /* f64→i64: NaN→NULL_I64 */
        if (dt == RAY_I64 && t1 != RAY_F64) return true;  /* narrow widen: sentinel map */
        if (dt == RAY_BOOL) return true;                   /* BOOL CAST: unconditionally sentinel-hardened;
                                                            * ignores null_aware param (unlike other clauses)
                                                            * — sentinel handling is baked into the kernel */
        /* Task 8: narrowing demotion to I32/I16; null_aware arm writes
         * NULL_I32/NULL_I16 for NULL_I64/NaN inputs.
         * t1 is unconstrained here because scratch sources are exclusively
         * RAY_I64/RAY_F64 lanes (register-widening invariant: REG_CONST and
         * REG_SCAN always widen to I64 or F64), and the kernel handles both
         * source types explicitly in the I32 and I16 branches. */
        if (dt == RAY_I32 || dt == RAY_I16) return true;
    }
    /* I64 comparisons and AND/OR: null-aware kernel handles NULL_I64 sentinel inline. */
    if (dt == RAY_BOOL && t1 == RAY_I64 &&
        ((op >= OP_EQ && op <= OP_GE) || op == OP_AND || op == OP_OR))
        return true;
    /* ISNULL: sentinel read in both F64 (NaN) and I64 (NULL_I64) arms; always capable. */
    if (op == OP_ISNULL) return true;
    /* Task 7: I64 arithmetic and unary ops.
     * OP_ADD=20..OP_MOD=24, OP_MIN2=33, OP_MAX2=34 in the binary block.
     * OP_NEG=10, OP_ABS=11 in the unary block.
     * OP_IDIV=49 is NOT contiguous with OP_ADD..OP_MOD, but has explicit I64
     * cases in both fused and fallback kernels. */
    if (dt == RAY_I64 && t1 != RAY_F64 &&
        ((op >= OP_ADD && op <= OP_MOD) || op == OP_MIN2 || op == OP_MAX2 ||
         op == OP_IDIV || op == OP_NEG || op == OP_ABS || op == OP_SIGNUM))
        return true;
    if (dt == RAY_I64 && t1 == RAY_F64 && op == OP_SIGNUM)
        return true;
    /* Task 7: F64 MIN2/MAX2 — null-aware kernel variant added (NaN propagation). */
    if (dt == RAY_F64 && (op == OP_MIN2 || op == OP_MAX2)) return true;
    /* POW needs explicit null awareness: libm pow(NaN, 0) returns 1. */
    if (dt == RAY_F64 && op == OP_POW) return true;
    return false;
}

/* The null SYM literal (', the SYM null "": id 0 in every domain). */
static bool expr_lit_null_sym(const ray_t* lit) {
    return lit && lit->type == -RAY_SYM && RAY_ATOM_IS_NULL(lit);
}

/* The bytes of a STR literal constant node ("" included) or of a SYM one
 * (the null SYM as ""), or false. */
static bool expr_sym_lit_bytes(ray_graph_t* g, ray_op_t* n, const char** s, size_t* len) {
    if (!n || n->opcode != OP_CONST) return false;
    ray_op_ext_t* ext = find_ext(g, n->id);
    ray_t* lit = ext ? ext->literal : NULL;
    if (!lit) return false;
    if (lit->type == -RAY_STR) { *s = ray_str_ptr(lit); *len = ray_str_len(lit); return true; }   /* "" included */
    if (expr_lit_null_sym(lit)) { *s = ""; *len = 0; return true; }
    if (lit->type == -RAY_SYM) {
        ray_t* str = ray_sym_str(lit->i64);        /* borrowed from the intern table */
        if (!str) return false;
        *s = ray_str_ptr(str); *len = ray_str_len(str);
        return true;
    }
    return false;
}
/* `n` is a SYM / STR literal an EQ / NE against `col` may compare on the
 * column's file-domain ids.  The null SYM literal only against a
 * generation-2 column (its id 0, decided by ids on the encoded route,
 * spec "SYM ids decide equality"); generation 0 keeps its fallback for it,
 * unchanged. */
static bool expr_sym_lit(ray_graph_t* g, ray_t* tbl, ray_op_t* n, ray_op_t* col) {
    const char* s; size_t len;
    if (!expr_sym_lit_bytes(g, n, &s, &len)) return false;
    ray_op_ext_t* ext = find_ext(g, n->id);
    if (!expr_lit_null_sym(ext->literal)) return true;
    ray_op_ext_t* ce = col && col->opcode == OP_SCAN ? find_ext(g, col->id) : NULL;
    ray_col_meta_t cm;
    return ce && ray_table_col_meta(tbl, ce->sym, &cm) && cm.enc != NULL;
}
/* A STR / SYM literal as an id of a file-domain source: "" is id 0 in
 * every domain; a string absent from the domain is the impossible id -1
 * (EQ all-false; NE true for every row, id 0 included, as null != c). */
static bool expr_sym_lit_in(ray_graph_t* g, ray_op_t* n, const ray_col_src_t* src, int64_t* id) {
    const char* s; size_t len;
    if (!expr_sym_lit_bytes(g, n, &s, &len)) return false;
    int64_t x = len == 0 ? 0 : ray_col_src_sym_find(src, s, len);
    *id = x < 0 ? -1 : x;
    return true;
}

/* Whether node `want` lies in node n's subtree (the walk gives up, false,
 * past its depth). */
static bool expr_subtree_has(ray_graph_t* g, ray_op_t* n, uint32_t want, int depth) {
    if (!n || depth > 64) return false;
    if (n->id == want) return true;
    for (int k = 0; k < n->arity && k < 2; k++)
        if (n->in_id[k] != RAY_OP_NONE && expr_subtree_has(g, op_child(g, n, k), want, depth + 1))
            return true;
    return false;
}

/* A program whose root is an AND (a where: predicate run as one pass): an
 * xbar in conjunct k buckets only the rows conjuncts 0..k-1, as written,
 * keep, as the split filter chain does (#1355).  Records the conjuncts'
 * registers (out->conj_reg) and each xbar instruction's count of them
 * (xbar_guard).  A conjunct whose register is not computed per morsel ends
 * the guard list there (conservative: fewer guards raise more). */
static void expr_xbar_guards(ray_graph_t* g, ray_op_t* root, ray_expr_t* out,
                             const uint8_t* node_reg, uint32_t nc, const uint32_t* ins_node) {
    bool any = false;
    for (uint8_t i = 0; i < out->n_ins; i++) any |= out->ins[i].xbar;
    if (!any || root->opcode != OP_AND) return;
    uint32_t conj[EXPR_MAX_CONJ], stk[64];
    int ncj = 0, sp = 0;
    ray_op_t* cur = root;
    while ((cur || sp) && ncj < EXPR_MAX_CONJ) {
        while (cur && cur->opcode == OP_AND && cur->arity == 2 && sp < 64) {
            stk[sp++] = cur->id;
            cur = op_child(g, cur, 0);
        }
        if (cur) conj[ncj++] = cur->id;
        if (!sp) break;
        cur = op_child(g, &g->nodes[stk[--sp]], 1);
    }
    uint8_t usable = 0;
    for (; usable < ncj; usable++) {
        uint8_t r = conj[usable] < nc ? node_reg[conj[usable]] : 0xFF;
        if (r == 0xFF || out->regs[r].kind != REG_SCRATCH) break;
        out->conj_reg[usable] = r;
    }
    for (uint8_t i = 0; i < out->n_ins; i++) {
        if (!out->ins[i].xbar) continue;
        int k = 0;
        while (k < ncj && !expr_subtree_has(g, &g->nodes[conj[k]], ins_node[i], 0)) k++;
        if (k == ncj) k = 0;                  /* not found: no guard */
        out->ins[i].xbar_guard = (uint8_t)(k < usable ? k : usable);
    }
}

/* DATE or TIMESTAMP +/- TIME by its operands' planned types: the pair
 * dag_temporal_time_arith (src/ops/query.c) plants as one + or - node.  No
 * fused instruction computes it (a DATE sum is exact, the null outside the
 * TIMESTAMP range), so the fused compiler leaves such a node to
 * exec_elementwise_binary, which runs the builtin's typed pass. */
static bool ew_date_time_pair(uint16_t opcode, int8_t lt, int8_t rt) {
    if (opcode != OP_ADD && opcode != OP_SUB) return false;
    if ((lt == RAY_DATE || lt == RAY_TIMESTAMP) && rt == RAY_TIME) return true;
    return opcode == OP_ADD && lt == RAY_TIME && (rt == RAY_DATE || rt == RAY_TIMESTAMP);
}

/* A constant operand as an atom of its planned temporal type t (a constant
 * payload may be held in another integer width); a vector is itself. */
static ray_t* ew_temporal_atom(ray_t* x, int8_t t, ray_t* buf) {
    if (!ray_is_atom(x)) return x;
    int64_t v;
    switch (x->type) {
    case -RAY_I32: case -RAY_DATE: case -RAY_TIME:
        v = x->i32 == NULL_I32 ? NULL_I64 : x->i32; break;
    default: v = x->i64; break;
    }
    memset(buf, 0, sizeof *buf);
    buf->type = (int8_t)-t;
    if (t == RAY_TIMESTAMP) buf->i64 = v;
    else buf->i32 = v == NULL_I64 ? NULL_I32 : (int32_t)v;
    return buf;
}

/* Is node `id` an operand of + - * / % div pow, the verbs that read a value
 * as a number?  Asked only of a symbol register read as a value (a column
 * not consumed solely by comparisons, or a symbol constant): arithmetic on
 * it raises the builtin's type error in the executor
 * (exec_binary_odd_operands), where a fused lane would add the symbols'
 * ids (#2110). */
__attribute__((noinline, cold))
static bool expr_sym_arith_reader(ray_graph_t* g, uint32_t id, uint32_t nc) {
    for (uint32_t k = 0; k < nc; k++) {
        const ray_op_t* n = &g->nodes[k];
        if (n->arity < 2 || (n->in_id[0] != id && n->in_id[1] != id)) continue;
        switch (n->opcode) {
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV:
            case OP_MOD: case OP_IDIV: case OP_POW:
                return true;
            default: break;
        }
    }
    return false;
}

/* Compile expression DAG into flat instruction array.
 * Returns true on success. Only compiles element-wise subtrees. */
bool expr_compile(ray_graph_t* g, ray_t* tbl, ray_op_t* root, ray_expr_t* out, ray_t** err) {
    memset(out, 0, sizeof(*out));
    *err = NULL;
    if (ray_expr_disable) return false; /* uncounted: test knob */
    if (!root || !g || !tbl) EXPR_BAIL(EXPR_BAIL_ROOT);
    if (root->opcode == OP_SCAN || root->opcode == OP_CONST) EXPR_BAIL(EXPR_BAIL_ROOT);
    if (!expr_is_elementwise(root->opcode)) EXPR_BAIL(EXPR_BAIL_ROOT);

    uint32_t nc = g->node_count;
    if (nc > 4096) EXPR_BAIL(EXPR_BAIL_SIZE); /* guard against stack overflow from VLA */
    uint8_t node_reg[nc];
    uint32_t ins_node[EXPR_MAX_INS];   /* an xbar instruction's node */
    memset(node_reg, 0xFF, nc * sizeof(uint8_t));

    /* Issue #533: which nodes may skip the SYM null proof.  A null SYM is
     * id 0, below every real intern id, and the fallback ranks a null SYM
     * below everything in all six comparisons (null == null, null != x,
     * null < x hold; null == x, x < null do not).  Raw id equality compares
     * preserve this; ordered compares bail below to lexical LUTs.  A SYM
     * column whose every consumer in this subtree is EQ..GE against a
     * constant (a null literal bails at OP_CONST, except "" and the null
     * SYM, id 0, read only by an EQ / NE on file-domain ids: null == null
     * holds, as the fallback ranks it) or another SYM scan needs no O(n)
     * ray_vec_has_nulls walk.  Any other consumer — ISNULL, CAST,
     * arithmetic — reads the lane as a value and keeps the proof. */
    uint8_t sym_cmp_safe[nc];
    memset(sym_cmp_safe, 1, nc * sizeof(uint8_t));
    /* Which nodes are consumed only by EQ / NE against a STR constant
     * ("" included: id 0) or a SYM one (the null SYM, id 0, only for a
     * generation-2 column: expr_sym_lit): a file-domain SYM column
     * read so compares on its own
     * ids once the constant is translated into its domain (below, at the
     * compare).  An ordered consumer keeps EXPR_BAIL_SYM_DOMAIN: ids are
     * never ordered (#738 / #768). */
    uint8_t sym_eq_only[nc];
    memset(sym_eq_only, 1, nc * sizeof(uint8_t));
    /* Per register: the bound file-domain SYM source of a scan register
     * admitted by sym_eq_only; a STR constant absent from the global
     * intern table (usable only once re-translated into such a domain). */
    /* #973: which nodes must hold their exact planned narrow value.  A
     * narrow + - * (or neg) whose every consumer is a same-typed + - * / neg
     * may stay in its I64 lane: wrapping once at the end equals wrapping
     * after each op (arithmetic modulo 2^w).  Any other consumer, or the
     * root, reads the value as it is, so it needs the narrowing CAST. */
    uint8_t exact_use[nc];
    memset(exact_use, 0, nc * sizeof(uint8_t));
    /* Per node: |value| < 2^nbits in its lane (63: no bound).  A deferred
     * wrap is taken only while the bound stays below 2^62, so the I64 lane
     * never wraps and never reaches the INT64_MIN null sentinel. */
    uint8_t nbits[nc];
    memset(nbits, 63, nc * sizeof(uint8_t));
    /* #1474: per node, the values its lane can hold when not null, where
     * column metadata proves them (np_meta_bounds: a fresh zone index,
     * sorted order, or encoded directory statistics; never a scan).  A
     * narrow + - * whose interval stays inside its type's non-null range
     * cannot wrap or land on the null, so it needs no null-producing wrap
     * and may defer its narrowing.  Unknown (iv_ok 0) whenever a bound is
     * missing or stale, or for any other operator. */
    uint32_t niv = nc <= 512 ? nc : 0;
    np_iv_t  iv[niv ? niv : 1];
    uint8_t  iv_ok[niv ? niv : 1];
    memset(iv_ok, 0, sizeof iv_ok);
    /* One widening CAST per narrow register, shared by all its readers
     * (registers are written once, so a widened copy stays valid). */
    uint8_t wide_i64[EXPR_MAX_REGS], wide_f64[EXPR_MAX_REGS];
    memset(wide_i64, 0xFF, sizeof wide_i64);
    memset(wide_f64, 0xFF, sizeof wide_f64);
    if (root->id < nc) exact_use[root->id] = 1;
    ray_col_src_t* fd_src[EXPR_MAX_REGS];
    bool           const_unres[EXPR_MAX_REGS];
    memset(fd_src, 0, sizeof fd_src);
    memset(const_unres, 0, sizeof const_unres);
    {
        uint8_t  seen[nc];
        uint32_t stk[nc];
        uint32_t ssp = 0;
        memset(seen, 0, nc * sizeof(uint8_t));
        if (root->id < nc) { seen[root->id] = 1; stk[ssp++] = root->id; }
        while (ssp > 0) {
            ray_op_t* n = &g->nodes[stk[--ssp]];
            int8_t type = n->out_type;
            if (RAY_IS_PARTED(type)) type = (int8_t)RAY_PARTED_BASETYPE(type);
            if (type == RAY_TIMESPAN) EXPR_BAIL(EXPR_BAIL_ROOT);
            if (n->arity == 2 && n->in_id[0] < nc && n->in_id[1] < nc &&
                ew_date_time_pair(n->opcode, g->nodes[n->in_id[0]].out_type,
                                  g->nodes[n->in_id[1]].out_type))
                EXPR_BAIL(EXPR_BAIL_ROOT);
            bool cmp = n->arity == 2 && n->opcode >= OP_EQ && n->opcode <= OP_GE;
            bool eqne = n->arity == 2 && (n->opcode == OP_EQ || n->opcode == OP_NE);
            for (int i = 0; i < n->arity; i++) {
                ray_op_t* ch = op_child(g, n, i);
                if (!ch || ch->id >= nc) continue;
                bool safe = false;
                if (cmp) {
                    ray_op_t* other = op_child(g, n, 1 - i);
                    if (other && other->opcode == OP_CONST) safe = true;
                    else if (other && other->opcode == OP_SCAN) {
                        ray_op_ext_t* oe = find_ext(g, other->id);
                        ray_col_meta_t om;
                        bool oh = oe && ray_table_col_meta(tbl, oe->sym, &om);
                        if (oh && (RAY_IS_PARTED(om.type)
                                   ? RAY_PARTED_BASETYPE(om.type) == RAY_SYM
                                   : om.type == RAY_SYM))
                            safe = true;
                    }
                }
                if (!safe) sym_cmp_safe[ch->id] = 0;
                if (!((n->opcode == OP_ADD || n->opcode == OP_SUB ||
                       n->opcode == OP_MUL || n->opcode == OP_NEG) &&
                      n->out_type == ch->out_type))
                    exact_use[ch->id] = 1;
                if (!(eqne && expr_sym_lit(g, tbl, op_child(g, n, 1 - i), ch))) sym_eq_only[ch->id] = 0;
                if (!seen[ch->id]) { seen[ch->id] = 1; stk[ssp++] = ch->id; }
            }
        }
    }

    /* Post-order DFS with explicit stack */
    /* Depth limit 64 — expressions deeper than 64 levels fall back to non-fused path. */
    typedef struct { ray_op_t* node; uint8_t phase; } dfs_t;
    dfs_t dfs[64];
    int sp = 0;
    dfs[sp++] = (dfs_t){root, 0};

    while (sp > 0) {
        dfs_t* top = &dfs[sp - 1];
        ray_op_t* node = top->node;

        if (node->id < nc && node_reg[node->id] != 0xFF) { sp--; continue; }

        if (top->phase == 0) {
            top->phase = 1;
            for (int i = node->arity - 1; i >= 0; i--) {
                ray_op_t* ch = op_child(g, node, i);
                if (!ch) continue;
                if (ch->id < nc && node_reg[ch->id] != 0xFF) continue;
                if (sp >= 64) EXPR_BAIL(EXPR_BAIL_DEPTH);
                dfs[sp++] = (dfs_t){ch, 0};
            }
        } else {
            sp--;
            uint8_t r = out->n_regs;
            if (r >= EXPR_MAX_REGS) EXPR_BAIL(EXPR_BAIL_REGS);
            bool wrap_null = false;
            int8_t narrow_to = 0;   /* planned narrow type of an I64-lane result */

            if (node->opcode == OP_SCAN) {
                ray_op_ext_t* ext = find_ext(g, node->id);
                if (!ext) EXPR_BAIL(EXPR_BAIL_OTHER);
                ray_col_meta_t cm;
                if (!ray_table_col_meta(tbl, ext->sym, &cm)) EXPR_BAIL(EXPR_BAIL_OTHER);
                if (ray_col_bind_declines(tbl, ext->sym))
                    EXPR_BAIL(cm.type == RAY_MAPCOMMON ? EXPR_BAIL_MAPCOMMON : EXPR_BAIL_SLICE);
                ray_col_src_t* src = ray_graph_bind_col(g, tbl, ext->sym, err);
                if (*err) return false;                 /* a failed bind is an error, not a bail */
                if (!src) EXPR_BAIL(EXPR_BAIL_OTHER);
                /* Bail on the ELEMENT type: a parted source reports its base
                 * type in src->type (the wrapper type would sail past checks
                 * — a parted GUID column then zero-filled every lane and
                 * matched everything). */
                int8_t elem = src->type;
                if (elem == RAY_STR) EXPR_BAIL(EXPR_BAIL_STR); /* RAY_STR needs string comparison path */
                /* GUID cells are 16-byte blobs the fused program has no
                 * loads or compares for — without this bail the compiled
                 * expression read garbage and predicates silently
                 * matched nothing.  The unfused executor compares GUIDs
                 * correctly. */
                if (elem == RAY_GUID) EXPR_BAIL(EXPR_BAIL_GUID);
                /* Whitelist of element types expr_load_i64/f64 decode.
                 * Anything else (RAY_LIST from a legacy STRL splayed
                 * load, nested columns, future types) hits the loaders'
                 * default arm, which zero-fills the lane buffer. */
                if (!((elem >= RAY_BOOL && elem <= RAY_TIMESTAMP) ||
                      elem == RAY_SYM))
                    EXPR_BAIL(EXPR_BAIL_OTHER);
                /* An encoded source is never a slice (a slice of a parted or
                 * encoded column does not bind: ray_col_bind_declines). */
                if (src->obj->type != RAY_ENCCOL && (src->obj->attrs & RAY_ATTR_SLICE))
                    EXPR_BAIL(EXPR_BAIL_SLICE);
                /* Length-1 columns used as scalar broadcasts are handled by the
                 * fallback's exec_elementwise_binary (which has vec/scalar routing).
                 * The fused evaluator reads exactly nrows elements from every scan
                 * column — a length-1 column paired with nrows>1 would overread. */
                if (!src->parted) {
                    int64_t nrows = ray_table_nrows(tbl);
                    if (src->len != nrows) EXPR_BAIL(EXPR_BAIL_OTHER); /* length-mismatch (scalar broadcast) */
                }
                /* sym-domain Phase 2: the fused program loads SYM cells
                 * as raw i64s and resolves STR literals via the GLOBAL
                 * intern table (ray_sym_find below) — only valid for
                 * runtime-domain columns.  FILE-domain columns bail to
                 * the non-fused executor, which is domain-aware.  No-op
                 * pre-flip (every domain is the runtime singleton). */
                if (elem == RAY_SYM && src->dom != ray_sym_runtime_domain()) {
                    if (node->id >= nc || !sym_eq_only[node->id])
                        EXPR_BAIL(EXPR_BAIL_SYM_DOMAIN);
                    fd_src[r] = src;                   /* EQ / NE on ids: constants re-translated */
                }
                /* Determine whether any lane in this column may be null.
                 * A generation-2 source answers from its directory.  A
                 * generation-0 source keeps the per-segment scan (the
                 * wrapper attrs of a parted column may not reflect
                 * individual segments; SYM / STR report may_null always).
                 * SYM columns consumed only by null-safe comparisons skip
                 * the proof (see sym_cmp_safe above): their raw-id lanes
                 * already give the null-aware answers, so they compile as
                 * non-nullable whether or not id 0 is present. */
                bool need_proof = !(elem == RAY_SYM && node->id < nc &&
                                    sym_cmp_safe[node->id]);
                bool enc_src = src->obj->type == RAY_ENCCOL;
                bool col_nulls = false;
                if (need_proof && enc_src) col_nulls = src->may_null;
                else if (need_proof && !src->may_null) col_nulls = false;
                else if (need_proof) {
                    ray_t* c0 = src->obj;
                    col_nulls = ray_vec_has_nulls(c0);
                    if (RAY_IS_PARTED(c0->type)) {
                        ray_t** segs = (ray_t**)ray_data(c0);
                        for (int64_t s = 0; s < c0->len; s++)
                            if (segs[s] && ray_vec_has_nulls(segs[s]))
                                col_nulls = true;
                    }
                }
                /* Nullable SYM read as a value is out of scope: sym ids are
                 * indistinguishable from the null sentinel (id 0) in raw
                 * integer lanes.  Arithmetic on a SYM column is the
                 * executor's type error, never a lane of ids (#2110). */
                if (col_nulls && elem == RAY_SYM)
                    EXPR_BAIL(EXPR_BAIL_NULLS);
                /* need_proof: not read only by comparisons */
                if (RAY_UNLIKELY(elem == RAY_SYM) && need_proof &&
                    expr_sym_arith_reader(g, node->id, nc))
                    EXPR_BAIL(EXPR_BAIL_ROOT);
                /* Past every gate.  A source whose plain vector is ready
                 * (generation 0, or a published materialization) keeps
                 * today's capture; a generation-2 single-file source is
                 * range-read per morsel (expr_eval_morsel), never
                 * materialized here.  An encoded parted source without a
                 * published materialization keeps is_parted over the
                 * RAY_ENCCOL itself: expr_eval_full_parted binds each
                 * encoded segment and reads it by range. */
                ray_t* ready = ray_col_src_ready(src);
                bool enc = !src->parted && !ready;
                bool enc_parted = src->parted && !ready;
                if (node->id < nc) nbits[node->id] = expr_type_bits(elem);
                if (node->id < niv && (elem == RAY_BOOL || elem == RAY_U8 || elem == RAY_I16 ||
                                       elem == RAY_I32 || elem == RAY_I64))
                    iv_ok[node->id] = np_meta_bounds(src, &iv[node->id]);
                out->regs[r].kind = REG_SCAN;
                out->regs[r].src = src;
                out->regs[r].enc = enc;
                if (enc) {
                    out->regs[r].col_type = src->type;
                    out->regs[r].col_attrs = src->attrs;
                    out->regs[r].data = NULL;
                    out->regs[r].is_parted = false;
                    out->regs[r].col_obj = NULL;
                    out->regs[r].parted_col = NULL;
                    out->regs[r].type = (src->type == RAY_F64 || src->type == RAY_F32)
                                      ? RAY_F64 : RAY_I64;
                    out->regs[r].nullable = col_nulls;
                    out->regs[r].null_src = col_nulls;
                } else {
                    ray_t* col = NULL;
                    if (enc_parted) col = src->obj;        /* segments read by expr_eval_full_parted */
                    else {
                        *err = ray_col_src_plain(src, &col);   /* ready-only */
                        if (*err) return false;
                    }
                    if (src->parted) {
                        int8_t base = elem;
                        out->regs[r].col_type = base;
                        out->regs[r].data = NULL; /* resolved per-segment */
                        out->regs[r].is_parted = true;
                        out->regs[r].col_obj = NULL; /* parted: per-segment, no zone-skip */
                        out->regs[r].parted_col = col;
                        out->regs[r].type = (base == RAY_F64 || base == RAY_F32)
                                          ? RAY_F64 : RAY_I64;
                        out->regs[r].nullable = col_nulls;
                        out->regs[r].null_src = col_nulls;
                        out->has_parted = true;
                    } else {
                        out->regs[r].col_type = col->type;
                        out->regs[r].col_attrs = col->attrs;
                        out->regs[r].data = ray_data(col);
                        out->regs[r].is_parted = false;
                        out->regs[r].col_obj = col;
                        out->regs[r].parted_col = NULL;
                        out->regs[r].type = (col->type == RAY_F64 || col->type == RAY_F32)
                                          ? RAY_F64 : RAY_I64;
                        out->regs[r].nullable = col_nulls;
                        out->regs[r].null_src = col_nulls;
                    }
                }
            } else if (node->opcode == OP_CONST) {
                ray_op_ext_t* ext = find_ext(g, node->id);
                if (!ext || !ext->literal) EXPR_BAIL(EXPR_BAIL_CONST);
                double cf; int64_t ci; bool is_f64;
                if (RAY_ATOM_IS_NULL(ext->literal)) {
                    /* null constants need the null-aware path, except ""
                     * and the null SYM: id 0 of a file-domain SYM compare,
                     * which reads its own re-translation (the check after
                     * the walk bails any other reader) */
                    if (ext->literal->type != -RAY_STR && !expr_lit_null_sym(ext->literal))
                        EXPR_BAIL(EXPR_BAIL_CONST);
                    const_unres[r] = true;
                    ci = 0; cf = 0; is_f64 = false;
                } else if (!atom_to_numeric(ext->literal, &cf, &ci, &is_f64)) {
                    /* Try resolving string constant to symbol intern ID —
                     * enables fused evaluation of SYM column comparisons
                     * (e.g. id2 = 'id080' compiles to integer EQ). */
                    if (ext->literal->type == -RAY_STR) {
                        /* the id of the symbol of its text, which only a
                         * comparison with a symbol may read (#1936); to an
                         * arithmetic reader it is whatever the intern table
                         * holds, if anything (#2085) */
                        if (node->id >= nc || !sym_cmp_safe[node->id])
                            EXPR_BAIL(EXPR_BAIL_CONST);
                        const char* s = ray_str_ptr(ext->literal);
                        size_t slen = ray_str_len(ext->literal);
                        int64_t sid = ray_sym_find(s, slen);
                        /* absent from the intern table: only a file-domain
                         * compare may read it, which re-translates it (the
                         * check after the walk bails any other reader) */
                        if (sid < 0) { const_unres[r] = true; sid = -1; }
                        ci = sid;
                        cf = (double)sid;
                        is_f64 = false;
                    } else if (ext->literal->type == -RAY_SYM) {
                        /* its id, which a comparison reads; arithmetic on
                         * a symbol is the executor's type error (#2110) */
                        if (!(node->id < nc && sym_cmp_safe[node->id]) &&
                            expr_sym_arith_reader(g, node->id, nc))
                            EXPR_BAIL(EXPR_BAIL_CONST);
                        ci = ext->literal->i64;
                        cf = (double)ci;
                        is_f64 = false;
                    } else {
                        EXPR_BAIL(EXPR_BAIL_CONST);
                    }
                }
                if (node->id < nc) {
                    int8_t ct = node->out_type;
                    nbits[node->id] = expr_type_bits(RAY_IS_PARTED(ct) ? (int8_t)RAY_PARTED_BASETYPE(ct) : ct);
                }
                int8_t lt = ext->literal->type;
                if (node->id < niv && !is_f64 && !const_unres[r] && !RAY_ATOM_IS_NULL(ext->literal) &&
                    (lt == -RAY_BOOL || lt == -RAY_U8 || lt == -RAY_I16 || lt == -RAY_I32 || lt == -RAY_I64)) {
                    iv[node->id] = (np_iv_t){ ci, ci };
                    iv_ok[node->id] = 1;
                }
                out->regs[r].kind = REG_CONST;
                out->regs[r].type = is_f64 ? RAY_F64 : RAY_I64;
                out->regs[r].const_f64 = cf;
                out->regs[r].const_i64 = ci;
            } else if (expr_is_elementwise(node->opcode)) {
                /* The fused VM has F64/I64 lanes only. F32 inputs can be read
                 * exactly through the F64 lane, but a node whose result is F32
                 * must round and store at F32 width. Keep every such node on
                 * the typed executor until the VM has a real F32 lane. */
                if (node->out_type == RAY_F32)
                    EXPR_BAIL(EXPR_BAIL_OTHER);
                /* Narrow `%` results retain their type in the typed executor.
                 * Only the I64 lane can express the U8 divisor's zero rule
                 * without changing the result width. F64 uses its own lane. */
                if (node->opcode == OP_MOD && node->arity >= 2 &&
                    node->out_type != RAY_I64 && node->out_type != RAY_F64 &&
                    op_child(g, node, 1) &&
                    op_child(g, node, 1)->out_type == RAY_U8)
                    EXPR_BAIL(EXPR_BAIL_NULL_SHAPE);
                if (!op_child(g, node, 0)) EXPR_BAIL(EXPR_BAIL_OTHER);
                uint8_t s1 = node_reg[node->in_id[0]];
                if (s1 == 0xFF) EXPR_BAIL(EXPR_BAIL_OTHER);
                uint8_t s2 = 0xFF;
                if (node->arity >= 2 && op_child(g, node, 1)) {
                    s2 = node_reg[node->in_id[1]];
                    if (s2 == 0xFF) EXPR_BAIL(EXPR_BAIL_OTHER);
                }

                int8_t t1 = out->regs[s1].type;
                int8_t t2 = (s2 != 0xFF) ? out->regs[s2].type : t1;
                uint16_t op = node->opcode;
                int8_t ot;

                /* SYM lanes contain intern ids, not lexical ranks. Route
                 * ordering through the used-id lookup/rank executor;
                 * equality can keep using the fused integer kernels. */
                if ((op == OP_LT || op == OP_LE || op == OP_GT || op == OP_GE) &&
                    (op_child(g, node, 0)->out_type == RAY_SYM ||
                     (s2 != 0xFF && op_child(g, node, 1)->out_type == RAY_SYM)))
                    EXPR_BAIL(EXPR_BAIL_OTHER);

                /* A SYM lane is an intern id, not a number: `not` over it has
                 * no meaning.  Leave it to the typed fallback, which raises
                 * the type error whatever the column holds. */
                if (op == OP_NOT && op_child(g, node, 0)->out_type == RAY_SYM)
                    EXPR_BAIL(EXPR_BAIL_OTHER);

                /* Determine output type */
                if (op == OP_CAST)
                    ot = node->out_type;
                else if ((op >= OP_EQ && op <= OP_GE) ||
                    op == OP_AND || op == OP_OR || op == OP_NOT ||
                    op == OP_ISNULL)
                    ot = RAY_BOOL;
                else if (op == OP_SIGNUM)
                    ot = RAY_I64;
                else if (t1 == RAY_F64 || t2 == RAY_F64 || op == OP_DIV ||
                         op == OP_POW ||
                         expr_is_f64_unary_math(op))
                    ot = RAY_F64;
                else
                    ot = RAY_I64;

                /* Type promotion: every source of a non-CAST instruction
                 * must sit in the lane type its kernel reads.  Scratch
                 * registers may hold I32/I16 (narrowing CAST results) or
                 * BOOL (comparison results): an I64 or comparison kernel
                 * reading such a buffer as 8-byte lanes returns garbage, so
                 * widen them here (the CAST kernels map the narrow null
                 * sentinels).  A promotion that cannot be placed (register
                 * or instruction budget) bails instead of running the
                 * mismatched kernel.  Skip for OP_CAST — the instruction
                 * itself IS the conversion. */
#define EXPR_PROMOTE(sreg, T) do {                                   \
                    uint8_t _src = (sreg);                            \
                    uint8_t* _wc = (T) == RAY_I64 ? &wide_i64[_src]   \
                                 : (T) == RAY_F64 ? &wide_f64[_src]   \
                                 : NULL;                              \
                    if (_wc && *_wc != 0xFF) { (sreg) = *_wc; break; }\
                    (sreg) = expr_ensure_type(out, (sreg), (T));      \
                    if (out->regs[(sreg)].type != (T))                \
                        EXPR_BAIL(EXPR_BAIL_REGS);                    \
                    if (_wc && (sreg) != _src) *_wc = (sreg);         \
                } while (0)
                if (op == OP_CAST) {
                    /* No promotion needed; CAST handles the conversion */
                } else if (ot == RAY_F64) {
                    /* f64 arithmetic / unary math — promote i64 inputs to f64 */
                    EXPR_PROMOTE(s1, RAY_F64);
                    if (s2 != 0xFF) EXPR_PROMOTE(s2, RAY_F64);
                } else if (ot == RAY_I64) {
                    /* i64 arithmetic / NEG / ABS / SIGNUM — widen narrow and
                     * BOOL sources.  An F64 source stays F64: only SIGNUM
                     * reaches here with one, and its kernel reads doubles. */
                    if (out->regs[s1].type != RAY_F64) EXPR_PROMOTE(s1, RAY_I64);
                    if (s2 != 0xFF && out->regs[s2].type != RAY_F64) EXPR_PROMOTE(s2, RAY_I64);
                } else if (ot == RAY_BOOL && s2 != 0xFF &&
                           ((op >= OP_EQ && op <= OP_GE) || op == OP_AND || op == OP_OR)) {
                    /* Comparison / AND / OR — both sides in one lane type:
                     * BOOL stays BOOL only when both sides are BOOL. */
                    int8_t pt = (t1 == RAY_F64 || t2 == RAY_F64) ? RAY_F64
                              : (t1 == RAY_BOOL && t2 == RAY_BOOL) ? RAY_BOOL : RAY_I64;
                    if (pt != RAY_BOOL) {
                        EXPR_PROMOTE(s1, pt);
                        EXPR_PROMOTE(s2, pt);
                    }
                }
#undef EXPR_PROMOTE
                /* EQ / NE of a file-domain SYM scan with a constant: the
                 * constant in the column's domain, in a register of this
                 * instruction's own (a shared constant register may feed a
                 * runtime-domain compare elsewhere). */
                if ((op == OP_EQ || op == OP_NE) && s2 != 0xFF &&
                    (fd_src[s1] || fd_src[s2])) {
                    bool left = fd_src[s1] != NULL;
                    ray_op_t* cn = op_child(g, node, left ? 1 : 0);
                    uint8_t cs = left ? s2 : s1;
                    if (out->regs[cs].kind != REG_CONST) EXPR_BAIL(EXPR_BAIL_SYM_DOMAIN);
                    int64_t fid;
                    if (!expr_sym_lit_in(g, cn, left ? fd_src[s1] : fd_src[s2], &fid))
                        EXPR_BAIL(EXPR_BAIL_CONST);
                    uint8_t nr = out->n_regs;
                    if (nr >= EXPR_MAX_REGS) EXPR_BAIL(EXPR_BAIL_REGS);
                    out->regs[nr].kind = REG_CONST;
                    out->regs[nr].type = RAY_I64;
                    out->regs[nr].const_i64 = fid;
                    out->regs[nr].const_f64 = (double)fid;
                    out->n_regs++;
                    if (left) s2 = nr; else s1 = nr;
                }
                r = out->n_regs; /* re-read after possible CAST inserts */
                if (r >= EXPR_MAX_REGS) EXPR_BAIL(EXPR_BAIL_REGS);

                /* Compute nullability from the FINAL (post-promotion) s1/s2.
                 * Inserted CASTs inherit nullable from their source (Step 3),
                 * so the promoted regs already carry the right flag. */
                bool in_null = out->regs[s1].nullable ||
                               (s2 != 0xFF && out->regs[s2].nullable);
                bool in_src  = out->regs[s1].null_src ||
                               (s2 != 0xFF && out->regs[s2].null_src);
                bool gen_null = expr_op_generates_null(op, ot, out->regs[s1].type,
                                                       s2 != 0xFF, node->out_type) ||
                                expr_temporal_arith_cast(g, node) ||
                                (op == OP_CAST && (node->flags & OP_FLAG_NARROW_AS));
                bool ins_null_aware = false;
                bool dst_nullable   = false;
                if (in_null) {
                    bool cmp    = (op >= OP_EQ && op <= OP_GE);
                    bool boolop = (op == OP_AND || op == OP_OR || op == OP_NOT);
                    if (cmp || boolop || op == OP_ISNULL) {
                        /* Definite-bool output.
                         * F64 comparisons (EQ/NE/LT/LE/GT/GE): already null-
                         *   aware in the F64 BOOL block of expr_exec_binary
                         *   (explicit NaN handling).  No kernel variant needed.
                         * F64 AND/OR/NOT: these kernels have no NaN handling
                         *   (NaN is truthy as a raw double), so op == OP_NOT is
                         *   also included intentionally.  Mark null_aware so
                         *   the choke fires → fallback.
                         * Integer lanes: need bitmap post-pass → null_aware. */
                        ins_null_aware = (out->regs[s1].type != RAY_F64) ||
                                         op == OP_ISNULL ||
                                         op == OP_AND || op == OP_OR || op == OP_NOT;
                        dst_nullable = false;
                    } else if (op == OP_CAST) {
                        dst_nullable   = (ot != RAY_BOOL && ot != RAY_U8);
                        ins_null_aware = true;
                    } else {
                        /* Arithmetic:
                         * F64 standard ops (ADD/SUB/MUL/DIV/MOD,
                         * NEG/ABS/SQRT/LOG/EXP/SIN/ASIN/COS/ACOS/TAN/ATAN/RECIPROCAL/CEIL/FLOOR/ROUND):
                         *   NaN propagates
                         *   via IEEE for free — no kernel variant needed.
                         * F64 POW is excluded: pow(NaN, 0) yields 1, but
                         *   null-any-operand semantics require NULL_F64.
                         * F64 MIN2/MAX2: NOT IEEE-propagating — mark null_aware;
                         *   null-aware kernel variant now live (Task 7).
                         * F64 AND/OR/NOT: mark null_aware → capability choke fires → fallback.
                         * Non-F64 arithmetic (ADD/SUB/MUL/DIV/MOD/MIN2/MAX2/NEG/ABS): I64
                         *   null-aware arithmetic variants live (Task 7). */
                        bool f64_ieee_propagates = (ot == RAY_F64) &&
                            (op == OP_ADD || op == OP_SUB || op == OP_MUL ||
                             op == OP_DIV || op == OP_MOD ||
                             op == OP_NEG || op == OP_ABS ||
                             expr_is_f64_unary_math(op) ||
                             op == OP_CEIL || op == OP_FLOOR || op == OP_ROUND);
                        ins_null_aware = !f64_ieee_propagates;
                        dst_nullable   = true;
                    }
                    if (ot == RAY_U8)
                        EXPR_BAIL(EXPR_BAIL_NULL_SHAPE); /* no U8 sentinel */
                }

                out->regs[r].kind = REG_SCRATCH;
                out->regs[r].type = ot;
                /* nullable: lanes may hold a sentinel, propagated from a
                 * source or produced by this op.  null_src: that possibility
                 * traces to a nullable column (conservative output attr);
                 * without it the output flag comes from a precise scan. */
                out->regs[r].nullable = dst_nullable || gen_null;
                out->regs[r].null_src = dst_nullable && in_src;
                out->n_scratch++;

                if (out->n_ins >= EXPR_MAX_INS) EXPR_BAIL(EXPR_BAIL_INS);
                out->ins[out->n_ins++] = (expr_ins_t){
                    .opcode = (uint8_t)op, .dst = r, .src1 = s1, .src2 = s2,
                    .null_aware = ins_null_aware ? 1 : 0,
                    .u8_mod_zero = (op == OP_MOD && ot == RAY_I64 &&
                                    op_child(g, node, 1) &&
                                    op_child(g, node, 1)->out_type == RAY_U8),
                    .xbar = ((op == OP_MOD || op == OP_DIV) && (node->flags & OP_FLAG_XBAR)),
                };
                /* An xbar by a constant that is neither zero nor null (the
                 * lane's null: NaN, NULL_I64) has no row to raise on. */
                if (out->ins[out->n_ins - 1].xbar && out->regs[s2].kind == REG_CONST &&
                    (out->regs[s2].type == RAY_F64
                         ? out->regs[s2].const_f64 != 0.0 && out->regs[s2].const_f64 == out->regs[s2].const_f64
                         : out->regs[s2].const_i64 != 0 && out->regs[s2].const_i64 != NULL_I64))
                    out->ins[out->n_ins - 1].xbar = 0;
                if (out->ins[out->n_ins - 1].xbar) ins_node[out->n_ins - 1] = node->id;
                /* The planner types narrow integer arithmetic in its own
                 * width (I16 * I16 is I16 and wraps), as the builtins do;
                 * the lanes here are I64.  One CAST brings the result back
                 * to the planned type, so every consumer and the output see
                 * the wrapped value the typed executor computes (#973). */
                if (ot == RAY_I64 && op != OP_CAST) {
                    int8_t pt = node->out_type;
                    if (RAY_IS_PARTED(pt)) pt = (int8_t)RAY_PARTED_BASETYPE(pt);
                    /* Signed +, -, * can land on the lane's null even with
                     * real inputs. Materialize the wrap before any consumer:
                     * modular arithmetic cannot propagate an intermediate null.
                     * Unless the operands' bounds prove every non-null result
                     * inside the type's non-null range (#1474): then the
                     * I64 lane already holds the exact narrow value. */
                    bool proven = false;
                    if (node->id < niv && !gen_null &&
                        (op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_NEG) &&
                        node->in_id[0] < niv && iv_ok[node->in_id[0]] &&
                        (op == OP_NEG || (node->arity >= 2 && node->in_id[1] < niv &&
                                          iv_ok[node->in_id[1]]))) {
                        np_iv_t a = iv[node->in_id[0]], res;
                        if (op == OP_NEG) res = (np_iv_t){ -a.hi, -a.lo };
                        else {
                            np_iv_t b = iv[node->in_id[1]];
                            if (op == OP_ADD)      res = (np_iv_t){ a.lo + b.lo, a.hi + b.hi };
                            else if (op == OP_SUB) res = (np_iv_t){ a.lo - b.hi, a.hi - b.lo };
                            else {
                                __int128 c1 = a.lo * b.lo, c2 = a.lo * b.hi, c3 = a.hi * b.lo, c4 = a.hi * b.hi;
                                res.lo = c1 < c2 ? c1 : c2; if (c3 < res.lo) res.lo = c3; if (c4 < res.lo) res.lo = c4;
                                res.hi = c1 > c2 ? c1 : c2; if (c3 > res.hi) res.hi = c3; if (c4 > res.hi) res.hi = c4;
                            }
                        }
                        int64_t slo, shi;
                        if (np_safe_range(pt, &slo, &shi) && res.lo >= slo && res.hi <= shi) {
                            proven = true;
                            iv[node->id] = res;
                            iv_ok[node->id] = 1;
                        }
                    }
                    wrap_null = (pt == RAY_I16 || pt == RAY_I32) &&
                                (op == OP_ADD || op == OP_SUB || op == OP_MUL) && !proven;
#ifdef DEBUG
                    if (proven && (pt == RAY_I16 || pt == RAY_I32) && op != OP_NEG)
                        atomic_fetch_add_explicit(&ray_expr_bounded_narrows, 1, memory_order_relaxed);
#endif
                    bool narrow = pt == RAY_BOOL || pt == RAY_U8 || pt == RAY_I16 || pt == RAY_I32;
                    if (narrow && node->id < nc) {
                        uint8_t b1 = nbits[node->in_id[0]];
                        uint8_t b2 = node->arity >= 2 ? nbits[node->in_id[1]] : 0;
                        unsigned bb = op == OP_MUL ? (unsigned)b1 + b2
                                    : op == OP_NEG ? (unsigned)b1 + 1
                                    : (unsigned)(b1 > b2 ? b1 : b2) + 1;
                        bool defer = !exact_use[node->id] && bb <= 62 &&
                                     (op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_NEG) &&
                                     !gen_null && !wrap_null;
                        if (defer) nbits[node->id] = (uint8_t)bb;
                        else { narrow_to = pt; nbits[node->id] = expr_type_bits(pt); }
                    } else if (narrow) {
                        narrow_to = pt;
                    }
                }
            } else {
                EXPR_BAIL(EXPR_BAIL_OTHER);
            }

            out->n_regs++;
            if (narrow_to) {
                uint8_t nr = expr_ensure_type(out, r, narrow_to);
                if (out->regs[nr].type != narrow_to) EXPR_BAIL(EXPR_BAIL_REGS);
                if (wrap_null) out->regs[nr].nullable = true;
                r = nr;
            }
            if (node->id < nc) node_reg[node->id] = r;
        }
    }

    if (out->n_regs == 0 || out->n_ins == 0) EXPR_BAIL(EXPR_BAIL_OTHER);
    /* a STR constant the intern table lacks is read only through its
     * file-domain re-translations */
    for (uint8_t i = 0; i < out->n_ins; i++)
        if (const_unres[out->ins[i].src1] ||
            (out->ins[i].src2 != 0xFF && const_unres[out->ins[i].src2]))
            EXPR_BAIL(EXPR_BAIL_CONST);
    out->out_reg = out->n_regs - 1;
    out->out_type = out->regs[out->out_reg].type;

    /* Null-capability choke: a nullable program may only use instructions
     * with null-aware kernel variants. Bail (to the fallback) otherwise —
     * never produce wrong results. */
    for (uint8_t i = 0; i < out->n_ins; i++) {
        const expr_ins_t* in = &out->ins[i];
        if (in->null_aware &&
            !expr_null_capable(in->opcode, out->regs[in->dst].type,
                               out->regs[in->src1].type))
            EXPR_BAIL(EXPR_BAIL_NULL_SHAPE);
    }

#ifdef DEBUG
    /* The fused result has the planned type (#973): the projection, the
     * aggregate input and the predicate all read it as the node's. */
    {
        int8_t pt = root->out_type;
        if (RAY_IS_PARTED(pt)) pt = (int8_t)RAY_PARTED_BASETYPE(pt);
        assert(out->out_type == pt && "fused result type differs from the plan");
    }
#endif
    expr_xbar_guards(g, root, out, node_reg, nc, ins_node);
    /* xbar's row domain: the installed selection (else an update's where:
     * rows), when it covers this table's rows (else every row may raise). */
    ray_t* xdom = g->selection ? g->selection : g->xbar_rows;
    if (xdom && ray_rowsel_meta(xdom)->nrows == ray_table_nrows(tbl))
        for (uint8_t i = 0; i < out->n_ins; i++)
            if (out->ins[i].xbar) { out->sel = xdom; break; }
    ray_expr_compile_ok++;
    return true;
}

/* ---- Morsel-batched expression evaluator ---- */

/* Load SCAN column data into i64 scratch buffer with type conversion.
 * has_nulls: if true, narrow sentinels are mapped to NULL_I64 during widen
 * so kernels only ever see the canonical NULL_I64 (INT64_MIN) sentinel. */
static void expr_load_i64(int64_t* dst, const void* data, int8_t col_type,
                          uint8_t col_attrs, bool has_nulls,
                          int64_t start, int64_t n) {
    switch (col_type) {
        case RAY_I64: case RAY_TIMESTAMP:
            /* NULL_I64 already canonical in place — direct copy */
            memcpy(dst, (const int64_t*)data + start, (size_t)n * 8);
            break;
        case RAY_SYM: {
            for (int64_t j = 0; j < n; j++)
                dst[j] = ray_read_sym(data, start + j, col_type, col_attrs);
        } break;
        case RAY_I32: case RAY_DATE: case RAY_TIME: {
            const int32_t* s = (const int32_t*)data + start;
            if (has_nulls)
                for (int64_t j = 0; j < n; j++)
                    dst[j] = (s[j] == NULL_I32) ? NULL_I64 : (int64_t)s[j];
            else
                for (int64_t j = 0; j < n; j++) dst[j] = s[j];
        } break;
        case RAY_U8: case RAY_BOOL: {
            /* U8/BOOL are non-nullable — no sentinel mapping needed */
            const uint8_t* s = (const uint8_t*)data + start;
            for (int64_t j = 0; j < n; j++) dst[j] = s[j];
        } break;
        case RAY_I16: {
            const int16_t* s = (const int16_t*)data + start;
            if (has_nulls)
                for (int64_t j = 0; j < n; j++)
                    dst[j] = (s[j] == NULL_I16) ? NULL_I64 : (int64_t)s[j];
            else
                for (int64_t j = 0; j < n; j++) dst[j] = s[j];
        } break;
        default: memset(dst, 0, (size_t)n * 8); break;
    }
}

/* Load SCAN column data into f64 scratch buffer with type conversion.
 * has_nulls: if true, integer sentinels are mapped to NULL_F64 (NaN) so the
 * f64 kernel receives the canonical NaN null and IEEE propagation works. */
static void expr_load_f64(double* dst, const void* data, int8_t col_type,
                          uint8_t col_attrs, bool has_nulls,
                          int64_t start, int64_t n) {
    switch (col_type) {
        case RAY_F64:
            /* NaN already canonical in place — direct copy */
            memcpy(dst, (const double*)data + start, (size_t)n * 8);
            break;
        case RAY_F32: {
            const float* s = (const float*)data + start;
            if (has_nulls)
                for (int64_t j = 0; j < n; j++)
                    dst[j] = (s[j] != s[j]) ? NULL_F64 : (double)s[j];
            else
                for (int64_t j = 0; j < n; j++) dst[j] = (double)s[j];
        } break;
        case RAY_I64: case RAY_TIMESTAMP: {
            const int64_t* s = (const int64_t*)data + start;
            if (has_nulls)
                for (int64_t j = 0; j < n; j++)
                    dst[j] = (s[j] == NULL_I64) ? NULL_F64 : (double)s[j];
            else
                for (int64_t j = 0; j < n; j++) dst[j] = (double)s[j];
        } break;
        case RAY_SYM: {
            for (int64_t j = 0; j < n; j++)
                dst[j] = (double)ray_read_sym(data, start + j, col_type, col_attrs);
        } break;
        case RAY_I32: case RAY_DATE: case RAY_TIME: {
            const int32_t* s = (const int32_t*)data + start;
            if (has_nulls)
                for (int64_t j = 0; j < n; j++)
                    dst[j] = (s[j] == NULL_I32) ? NULL_F64 : (double)s[j];
            else
                for (int64_t j = 0; j < n; j++) dst[j] = (double)s[j];
        } break;
        case RAY_U8: case RAY_BOOL: {
            /* U8/BOOL are non-nullable — no sentinel mapping needed */
            const uint8_t* s = (const uint8_t*)data + start;
            for (int64_t j = 0; j < n; j++) dst[j] = (double)s[j];
        } break;
        case RAY_I16: {
            const int16_t* s = (const int16_t*)data + start;
            if (has_nulls)
                for (int64_t j = 0; j < n; j++)
                    dst[j] = (s[j] == NULL_I16) ? NULL_F64 : (double)s[j];
            else
                for (int64_t j = 0; j < n; j++) dst[j] = (double)s[j];
        } break;
        default: memset(dst, 0, (size_t)n * 8); break;
    }
}

/* Execute a binary instruction over n elements.
 * Switch is OUTSIDE the loop so each case auto-vectorizes.
 * null_aware selects sentinel-checking kernel variants.
 *
 * Step 2 — fallback semantics extracted from exec_elementwise_binary
 * (exec.c → propagate_nulls_binary, fix_null_comparisons, zero-divisor pass):
 *
 * I64 arithmetic null truth table (null = NULL_I64 = INT64_MIN sentinel):
 *   ADD/SUB/MUL:   null(a) || null(b)  → NULL_I64
 *   DIV/MOD:       null(a) || null(b)  → NULL_I64  (propagate_nulls_binary first)
 *                  b==0 (non-null)     → NULL_I64  (zero-divisor post-pass)
 *                  b==-1 && a==INT64_MIN → NULL_I64 (overflow guard → 0 → zero-divisor pass marks null)
 *   MIN2/MAX2 i64: null(a) || null(b)  → NULL_I64  (op_propagates_null=true for MIN2/MAX2)
 *   NEG/ABS i64:   null(a)             → NULL_I64
 *                  (a result of INT64_MIN comes only from an INT64_MIN input: the null)
 *
 * F64 MIN2/MAX2 null truth table (null = NaN, IEEE min/max does NOT propagate NaN):
 *   null(a) || null(b) → NaN (propagate_nulls_binary fires after the loop)
 *   non-null inputs    → plain comparison
 *
 * AND/OR on I64-dst: task derivation forces BOOL dst for AND/OR since Task 6,
 *   so these I64-dst cases are unreachable for null_aware programs; left plain.
 *
 * xbar (the OP_MOD of an xbar, I64 or F64 lanes, #1355; a float xbar's
 * OP_DIV, #2744): the zero-divisor
 * and null branches, taken anyway, also set *bad on a zero or null divisor
 * (expr_xbar_bad_kept then decides the error).  Untouched otherwise.
 */
static void expr_exec_binary(uint8_t opcode, uint8_t null_aware, uint8_t u8_mod_zero,
                              uint8_t xbar, int* bad, int8_t dt, void* dp,
                              int8_t t1, const void* ap,
                              int8_t t2, const void* bp, int64_t n) {
    (void)t2;
    if (dt == RAY_F64) {
        double* d = (double*)dp;
        const double* a = (const double*)ap;
        const double* b = (const double*)bp;
        /* F64 MIN2/MAX2 null-aware variant: NaN (null sentinel) in either
         * operand → NaN output.  IEEE min/max comparisons return false for NaN
         * so we must check explicitly.  POW also needs an explicit check:
         * libm pow(NaN, 0) returns 1, while Rayfall null semantics require
         * any null operand to yield NULL_F64. */
        if (null_aware && opcode == OP_POW) {
            #define F64_ISN(x) ((x) != (x))
            for (int64_t j = 0; j < n; j++)
                d[j] = (F64_ISN(a[j]) || F64_ISN(b[j]))
                     ? NULL_F64
                     : ray_f64_fin(pow(a[j], b[j]));
            #undef F64_ISN
            return;
        }
        if (null_aware && (opcode == OP_MIN2 || opcode == OP_MAX2)) {
            #define F64_ISN(x) ((x) != (x))
            /* null in either operand → NULL_F64 (single-null model: write the
             * canonical sentinel, not a bare NAN).  min/max of finite values
             * is finite so the non-null branch needs no fin-canonicalization. */
            if (opcode == OP_MIN2)
                for (int64_t j = 0; j < n; j++)
                    d[j] = (F64_ISN(a[j]) || F64_ISN(b[j])) ? NULL_F64
                          : (a[j] < b[j] ? a[j] : b[j]);
            else
                for (int64_t j = 0; j < n; j++)
                    d[j] = (F64_ISN(a[j]) || F64_ISN(b[j])) ? NULL_F64
                          : (a[j] > b[j] ? a[j] : b[j]);
            #undef F64_ISN
            return;
        }
        /* Single-null float model: canonicalize every non-finite F64 result
         * (NaN OR ±Inf, incl. overflow) to NULL_F64 via ray_f64_fin (branchless
         * compare+select — stays auto-vectorized).  DIV/MOD keep the explicit
         * divisor==0 guard (avoids the FPU NaN slow path) and wrap the value. */
        switch (opcode) {
            case OP_ADD: for (int64_t j = 0; j < n; j++) d[j] = ray_f64_fin(a[j] + b[j]); break;
            case OP_SUB: for (int64_t j = 0; j < n; j++) d[j] = ray_f64_fin(a[j] - b[j]); break;
            case OP_MUL: for (int64_t j = 0; j < n; j++) d[j] = ray_f64_fin(a[j] * b[j]); break;
            case OP_DIV:
                for (int64_t j = 0; j < n; j++) d[j] = b[j] != 0.0 ? ray_f64_fin(a[j] / b[j]) : NULL_F64;
                /* a float xbar's division (#2744): its divisor test, as the
                 * modulo's */
                if (xbar) {
                    int nb = 0;
                    for (int64_t j = 0; j < n; j++) nb |= (b[j] == 0.0) | (b[j] != b[j]);
                    *bad = nb;
                }
                break;
            case OP_IDIV: for (int64_t j = 0; j < n; j++) d[j] = b[j] != 0.0 ? ray_f64_fin(floor(a[j] / b[j])) : NULL_F64; break;
            case OP_MOD:
                for (int64_t j = 0; j < n; j++) d[j] = b[j] != 0.0 ? ray_f64_fin(ray_fmod_floor(a[j], b[j])) : NULL_F64;
                /* The modulo loop does not vectorize; the divisor test is a
                 * branch-free pass of its own over the morsel (in cache). */
                if (xbar) {
                    int nb = 0;
                    for (int64_t j = 0; j < n; j++) nb |= (b[j] == 0.0) | (b[j] != b[j]);
                    *bad = nb;
                }
                break;
            case OP_POW: for (int64_t j = 0; j < n; j++) d[j] = ray_f64_fin(pow(a[j], b[j])); break;
            case OP_MIN2: for (int64_t j = 0; j < n; j++) d[j] = a[j] < b[j] ? a[j] : b[j]; break;
            case OP_MAX2: for (int64_t j = 0; j < n; j++) d[j] = a[j] > b[j] ? a[j] : b[j]; break;
            default: break;
        }
    } else if (dt == RAY_I64 || dt == RAY_TIMESTAMP) {
        int64_t* d = (int64_t*)dp;
        const int64_t* a = (const int64_t*)ap;
        const int64_t* b = (const int64_t*)bp;
        /* Null-aware I64 arithmetic: NULL_I64 = INT64_MIN sentinel.
         * Mirrors the fallback (propagate_nulls_binary + zero-divisor pass). */
        #define I64_ISN(x) ((x) == NULL_I64)
        if (null_aware) {
            switch (opcode) {
                case OP_ADD: for (int64_t j=0;j<n;j++) d[j]=(I64_ISN(a[j])||I64_ISN(b[j]))?NULL_I64:(int64_t)((uint64_t)a[j]+(uint64_t)b[j]); break;
                case OP_SUB: for (int64_t j=0;j<n;j++) d[j]=(I64_ISN(a[j])||I64_ISN(b[j]))?NULL_I64:(int64_t)((uint64_t)a[j]-(uint64_t)b[j]); break;
                case OP_MUL: for (int64_t j=0;j<n;j++) d[j]=(I64_ISN(a[j])||I64_ISN(b[j]))?NULL_I64:(int64_t)((uint64_t)a[j]*(uint64_t)b[j]); break;
                /* DIV/MOD: null check FIRST (mirrors fallback's propagate_nulls_binary before
                 * zero-divisor pass); then existing zero/overflow guards verbatim.
                 * b==0 (non-null) → NULL_I64 mirrors fallback's zero-divisor post-pass.
                 * b==-1 && a==INT64_MIN → overflow: direct NULL_I64 (vs fallback: loop writes 0
                 * then zero-divisor pass marks null — same observable result). */
                case OP_DIV:
                case OP_IDIV:
                    /* i64_span_dbl_exact rejects INT64_MIN, so a passing span is
                     * both null-free AND within ±2^53 → the vectorizable double
                     * kernel is exact (divisor==0 still yields NULL_I64).  Any
                     * null or large magnitude falls to the exact scalar kernel. */
                    if (i64_span2_dbl_exact(a, b, n)) {
                        for (int64_t j=0;j<n;j++)
                            d[j] = b[j] != 0 ? (int64_t)floor((double)a[j] / (double)b[j]) : NULL_I64;
                    } else {
                        for (int64_t j=0;j<n;j++) {
                            if (I64_ISN(a[j])||I64_ISN(b[j])) { d[j]=NULL_I64; continue; }
                            int64_t q = 0;
                            d[j] = floor_idiv_i64_checked(a[j], b[j], &q) ? q : NULL_I64;
                        }
                    }
                    break;
                case OP_MOD: for (int64_t j=0;j<n;j++) {
                    /* xbar: a zero or null divisor, null value or not */
                    if (I64_ISN(a[j])||I64_ISN(b[j])) { if (xbar && (I64_ISN(b[j])||b[j]==0)) *bad=1; d[j]=NULL_I64; continue; }
                    if (b[j]==0) { if (xbar) *bad=1; d[j]=u8_mod_zero ? 0 : NULL_I64; continue; }
                    if (b[j]==-1&&a[j]==INT64_MIN) { d[j]=NULL_I64; continue; }
                    int64_t m=a[j]%b[j];
                    if (m&&(m^b[j])<0) m+=b[j];
                    d[j]=m;
                } break;
                /* MIN2/MAX2: null in either → NULL_I64 (mirrors propagate_nulls_binary). */
                case OP_MIN2: for (int64_t j=0;j<n;j++) d[j]=(I64_ISN(a[j])||I64_ISN(b[j]))?NULL_I64:(a[j]<b[j]?a[j]:b[j]); break;
                case OP_MAX2: for (int64_t j=0;j<n;j++) d[j]=(I64_ISN(a[j])||I64_ISN(b[j]))?NULL_I64:(a[j]>b[j]?a[j]:b[j]); break;
                /* AND/OR on I64-dst are unreachable for null_aware programs (dst is BOOL
                 * since Task 6); guarded by expr_null_capable.
                 * Capability/kernel desync guard — must stay in sync with expr_null_capable. */
                default: memset(dp, 0, (size_t)n * 8); break;
            }
        } else {
            switch (opcode) {
                case OP_ADD: for (int64_t j = 0; j < n; j++) d[j] = (int64_t)((uint64_t)a[j] + (uint64_t)b[j]); break;
                case OP_SUB: for (int64_t j = 0; j < n; j++) d[j] = (int64_t)((uint64_t)a[j] - (uint64_t)b[j]); break;
                case OP_MUL: for (int64_t j = 0; j < n; j++) d[j] = (int64_t)((uint64_t)a[j] * (uint64_t)b[j]); break;
                /* DIV/IDIV/MOD: a zero divisor (or the INT64_MIN / -1
                 * overflow) yields NULL_I64, as in the fallback's zero-divisor
                 * pass.  The inputs are null-free here, so the sentinel is
                 * unambiguous; the destination register is nullable
                 * (expr_op_generates_null) and expr_flag_output_nulls scans
                 * it to set HAS_NULLS.  Same select as writing 0: no cost. */
                case OP_DIV:
                case OP_IDIV:
                    /* Whole morsel within ±2^53 → the vectorizable double kernel
                     * (bit-exact there); otherwise the exact scalar int64 kernel. */
                    if (i64_span2_dbl_exact(a, b, n)) {
                        for (int64_t j = 0; j < n; j++)
                            d[j] = b[j] != 0 ? (int64_t)floor((double)a[j] / (double)b[j]) : NULL_I64;
                    } else {
                        for (int64_t j = 0; j < n; j++) {
                            int64_t q = 0;
                            d[j] = floor_idiv_i64_checked(a[j], b[j], &q) ? q : NULL_I64;
                        }
                    }
                    break;
                case OP_MOD: for (int64_t j = 0; j < n; j++) {
                    if (b[j]==0) { if (xbar) *bad=1; d[j]=u8_mod_zero ? 0 : NULL_I64; continue; }
                    if (b[j]==-1 && a[j]==INT64_MIN) { d[j]=NULL_I64; continue; }
                    int64_t m = a[j]%b[j];
                    if (m && (m^b[j])<0) m+=b[j];
                    d[j] = m;
                } break;
                case OP_MIN2: for (int64_t j = 0; j < n; j++) d[j] = a[j] < b[j] ? a[j] : b[j]; break;
                case OP_MAX2: for (int64_t j = 0; j < n; j++) d[j] = a[j] > b[j] ? a[j] : b[j]; break;
                case OP_AND:  for (int64_t j = 0; j < n; j++) d[j] = (a[j] && b[j]) ? 1 : 0; break;
                case OP_OR:   for (int64_t j = 0; j < n; j++) d[j] = (a[j] || b[j]) ? 1 : 0; break;
                default: break;
            }
        }
        #undef I64_ISN
    } else if (dt == RAY_I32 || dt == RAY_DATE || dt == RAY_TIME) {
        int32_t* d = (int32_t*)dp;
        const int32_t* a = (const int32_t*)ap;
        const int32_t* b = (const int32_t*)bp;
        switch (opcode) {
            case OP_ADD: for (int64_t j = 0; j < n; j++) d[j] = (int32_t)((uint32_t)a[j] + (uint32_t)b[j]); break;
            case OP_SUB: for (int64_t j = 0; j < n; j++) d[j] = (int32_t)((uint32_t)a[j] - (uint32_t)b[j]); break;
            case OP_MUL: for (int64_t j = 0; j < n; j++) d[j] = (int32_t)((uint32_t)a[j] * (uint32_t)b[j]); break;
            case OP_DIV: for (int64_t j = 0; j < n; j++) {
                if (b[j]==0 || (b[j]==-1 && a[j]==INT32_MIN)) { d[j]=0; continue; }
                int32_t q = a[j]/b[j];
                if ((a[j]^b[j])<0 && q*b[j]!=a[j]) q--;
                d[j] = q;
            } break;
            case OP_MOD: for (int64_t j = 0; j < n; j++) {
                if (b[j]==0 || (b[j]==-1 && a[j]==INT32_MIN)) { d[j]=0; continue; }
                int32_t m = a[j]%b[j];
                if (m && (m^b[j])<0) m+=b[j];
                d[j] = m;
            } break;
            case OP_MIN2: for (int64_t j = 0; j < n; j++) d[j] = a[j] < b[j] ? a[j] : b[j]; break;
            case OP_MAX2: for (int64_t j = 0; j < n; j++) d[j] = a[j] > b[j] ? a[j] : b[j]; break;
            default: break;
        }
    } else if (dt == RAY_I16) {
        int16_t* d = (int16_t*)dp;
        const int16_t* a = (const int16_t*)ap;
        const int16_t* b = (const int16_t*)bp;
        switch (opcode) {
            case OP_ADD: for (int64_t j = 0; j < n; j++) d[j] = (int16_t)((uint16_t)a[j] + (uint16_t)b[j]); break;
            case OP_SUB: for (int64_t j = 0; j < n; j++) d[j] = (int16_t)((uint16_t)a[j] - (uint16_t)b[j]); break;
            case OP_MUL: for (int64_t j = 0; j < n; j++) d[j] = (int16_t)(uint16_t)((uint32_t)(uint16_t)a[j] * (uint16_t)b[j]); break;
            case OP_DIV: for (int64_t j = 0; j < n; j++) { d[j] = b[j] ? a[j] / b[j] : 0; } break;
            case OP_MOD: for (int64_t j = 0; j < n; j++) { d[j] = b[j] ? a[j] % b[j] : 0; } break;
            case OP_MIN2: for (int64_t j = 0; j < n; j++) d[j] = a[j] < b[j] ? a[j] : b[j]; break;
            case OP_MAX2: for (int64_t j = 0; j < n; j++) d[j] = a[j] > b[j] ? a[j] : b[j]; break;
            default: break;
        }
    } else if (dt == RAY_U8) {
        uint8_t* d2 = (uint8_t*)dp;
        const uint8_t* a2 = (const uint8_t*)ap;
        const uint8_t* b2 = (const uint8_t*)bp;
        switch (opcode) {
            case OP_ADD: for (int64_t j = 0; j < n; j++) d2[j] = a2[j] + b2[j]; break;
            case OP_SUB: for (int64_t j = 0; j < n; j++) d2[j] = a2[j] - b2[j]; break;
            case OP_MUL: for (int64_t j = 0; j < n; j++) d2[j] = a2[j] * b2[j]; break;
            case OP_DIV: for (int64_t j = 0; j < n; j++) { d2[j] = b2[j] ? a2[j] / b2[j] : 0; } break;
            case OP_MOD: for (int64_t j = 0; j < n; j++) { d2[j] = b2[j] ? a2[j] % b2[j] : 0; } break;
            case OP_MIN2: for (int64_t j = 0; j < n; j++) d2[j] = a2[j] < b2[j] ? a2[j] : b2[j]; break;
            case OP_MAX2: for (int64_t j = 0; j < n; j++) d2[j] = a2[j] > b2[j] ? a2[j] : b2[j]; break;
            default: break;
        }
    } else if (dt == RAY_BOOL) {
        uint8_t* d = (uint8_t*)dp;
        if (t1 == RAY_F64) {
            const double* a = (const double*)ap;
            const double* b = (const double*)bp;
            /* Null-aware F64 comparisons: NaN is null sentinel.
             * null == null → true, null < non-null → true, non-null > null → true */
            #define F64_ISNAN(x) ((x) != (x))
            switch (opcode) {
                case OP_EQ: for (int64_t j = 0; j < n; j++) d[j] = (F64_ISNAN(a[j])&&F64_ISNAN(b[j])) ? 1 : (F64_ISNAN(a[j])||F64_ISNAN(b[j])) ? 0 : a[j]==b[j]; break;
                case OP_NE: for (int64_t j = 0; j < n; j++) d[j] = (F64_ISNAN(a[j])&&F64_ISNAN(b[j])) ? 0 : (F64_ISNAN(a[j])||F64_ISNAN(b[j])) ? 1 : a[j]!=b[j]; break;
                case OP_LT: for (int64_t j = 0; j < n; j++) d[j] = (F64_ISNAN(a[j])&&F64_ISNAN(b[j])) ? 0 : F64_ISNAN(a[j]) ? 1 : F64_ISNAN(b[j]) ? 0 : a[j]<b[j]; break;
                case OP_LE: for (int64_t j = 0; j < n; j++) d[j] = (F64_ISNAN(a[j])&&F64_ISNAN(b[j])) ? 1 : F64_ISNAN(a[j]) ? 1 : F64_ISNAN(b[j]) ? 0 : a[j]<=b[j]; break;
                case OP_GT: for (int64_t j = 0; j < n; j++) d[j] = (F64_ISNAN(a[j])&&F64_ISNAN(b[j])) ? 0 : F64_ISNAN(b[j]) ? 1 : F64_ISNAN(a[j]) ? 0 : a[j]>b[j]; break;
                case OP_GE: for (int64_t j = 0; j < n; j++) d[j] = (F64_ISNAN(a[j])&&F64_ISNAN(b[j])) ? 1 : F64_ISNAN(b[j]) ? 1 : F64_ISNAN(a[j]) ? 0 : a[j]>=b[j]; break;
                default: break;
            }
            #undef F64_ISNAN
        } else if (t1 == RAY_I64) {
            const int64_t* a = (const int64_t*)ap;
            const int64_t* b = (const int64_t*)bp;
            /* Null-aware I64 comparisons: NULL_I64 = INT64_MIN sentinel.
             * Truth table matches the fallback (fix_null_comparisons + op_propagates_null):
             *   null == null → 1;  null < non-null → 1;  non-null > null → 1
             *   null == non-null → 0;  non-null < null → 0
             *   null != null → 0;  null != non-null → 1;  non-null != null → 1
             *   AND/OR with any null operand → 0 (false) */
            #define I64_ISN(x) ((x) == NULL_I64)
            if (null_aware) {
                switch (opcode) {
                    case OP_EQ: for (int64_t j=0;j<n;j++) d[j]=(I64_ISN(a[j])&&I64_ISN(b[j]))?1:(I64_ISN(a[j])||I64_ISN(b[j]))?0:a[j]==b[j]; break;
                    case OP_NE: for (int64_t j=0;j<n;j++) d[j]=(I64_ISN(a[j])&&I64_ISN(b[j]))?0:(I64_ISN(a[j])||I64_ISN(b[j]))?1:a[j]!=b[j]; break;
                    case OP_LT: for (int64_t j=0;j<n;j++) d[j]=(I64_ISN(a[j])&&I64_ISN(b[j]))?0:I64_ISN(a[j])?1:I64_ISN(b[j])?0:a[j]<b[j]; break;
                    case OP_LE: for (int64_t j=0;j<n;j++) d[j]=(I64_ISN(a[j])&&I64_ISN(b[j]))?1:I64_ISN(a[j])?1:I64_ISN(b[j])?0:a[j]<=b[j]; break;
                    case OP_GT: for (int64_t j=0;j<n;j++) d[j]=(I64_ISN(a[j])&&I64_ISN(b[j]))?0:I64_ISN(b[j])?1:I64_ISN(a[j])?0:a[j]>b[j]; break;
                    case OP_GE: for (int64_t j=0;j<n;j++) d[j]=(I64_ISN(a[j])&&I64_ISN(b[j]))?1:I64_ISN(b[j])?1:I64_ISN(a[j])?0:a[j]>=b[j]; break;
                    /* AND/OR: null on either side → false (0) */
                    case OP_AND: for (int64_t j=0;j<n;j++) d[j]=(I64_ISN(a[j])||I64_ISN(b[j]))?0:(a[j]&&b[j])?1:0; break;
                    case OP_OR:  for (int64_t j=0;j<n;j++) d[j]=(I64_ISN(a[j])||I64_ISN(b[j]))?0:(a[j]||b[j])?1:0; break;
                    default: break;
                }
            } else {
                /* Plain comparison — null handling via bitmap post-pass.
                 * Values at null positions are zero (from vector init), which
                 * compares correctly for null-as-minimum semantics when both
                 * input null bitmaps are propagated to the result. */
                switch (opcode) {
                    case OP_EQ: for (int64_t j = 0; j < n; j++) d[j] = a[j]==b[j]; break;
                    case OP_NE: for (int64_t j = 0; j < n; j++) d[j] = a[j]!=b[j]; break;
                    case OP_LT: for (int64_t j = 0; j < n; j++) d[j] = a[j]<b[j]; break;
                    case OP_LE: for (int64_t j = 0; j < n; j++) d[j] = a[j]<=b[j]; break;
                    case OP_GT: for (int64_t j = 0; j < n; j++) d[j] = a[j]>b[j]; break;
                    case OP_GE: for (int64_t j = 0; j < n; j++) d[j] = a[j]>=b[j]; break;
                    /* BOOL cols are loaded as I64 abstract via expr_load_i64;
                     * AND/OR on such inputs lands here with dt=BOOL t1=t2=I64. */
                    case OP_AND: for (int64_t j = 0; j < n; j++) d[j] = (a[j] && b[j]) ? 1 : 0; break;
                    case OP_OR:  for (int64_t j = 0; j < n; j++) d[j] = (a[j] || b[j]) ? 1 : 0; break;
                    default: break;
                }
            }
            #undef I64_ISN
        } else { /* both bool */
            const uint8_t* a = (const uint8_t*)ap;
            const uint8_t* b = (const uint8_t*)bp;
            /* The operands of a comparison of two predicates stay in byte lanes
             * (see the promotion above); a BOOL has no null, and false < true.
             * With no case here `(== p p)` wrote nothing and came out all false. */
            switch (opcode) {
                case OP_AND: for (int64_t j = 0; j < n; j++) d[j] = a[j] && b[j]; break;
                case OP_OR:  for (int64_t j = 0; j < n; j++) d[j] = a[j] || b[j]; break;
                case OP_EQ:  for (int64_t j = 0; j < n; j++) d[j] = (a[j] != 0) == (b[j] != 0); break;
                case OP_NE:  for (int64_t j = 0; j < n; j++) d[j] = (a[j] != 0) != (b[j] != 0); break;
                case OP_LT:  for (int64_t j = 0; j < n; j++) d[j] = (a[j] != 0) <  (b[j] != 0); break;
                case OP_LE:  for (int64_t j = 0; j < n; j++) d[j] = (a[j] != 0) <= (b[j] != 0); break;
                case OP_GT:  for (int64_t j = 0; j < n; j++) d[j] = (a[j] != 0) >  (b[j] != 0); break;
                case OP_GE:  for (int64_t j = 0; j < n; j++) d[j] = (a[j] != 0) >= (b[j] != 0); break;
                default: break;
            }
        }
    }
}

/* Execute a unary instruction over n elements.
 * null_aware: when true, kernels check for the type-correct null sentinel
 * and propagate it.  For CAST: maps type-specific sentinels across the type
 * boundary (NULL_I32/NULL_I16 → NULL_I64, NULL_I64 → NULL_F64, etc.).
 * For I64 NEG/ABS: null(a) → NULL_I64; a result of INT64_MIN comes only
 * from an INT64_MIN input, which is the null. */
static void expr_exec_unary(uint8_t opcode, uint8_t null_aware, int8_t dt, void* dp,
                             int8_t t1, const void* ap, int64_t n) {
    /* A CAST to DATE / TIME / TIMESTAMP (xbar, temporal %) leaves a
     * register typed by its temporal result; every reader of it (ISNULL,
     * NOT, a chained CAST) dispatches on the lane it sits in (#1339). */
    t1 = expr_cast_lane_type(t1);
    if (opcode == OP_CAST) dt = expr_cast_lane_type(dt);
    if (dt == RAY_F64) {
        double* d = (double*)dp;
        if (t1 == RAY_F64) {
            const double* a = (const double*)ap;
            switch (opcode) {
                /* NEG/ABS/CEIL/FLOOR/ROUND of a finite value are finite (and a
                 * NaN sentinel input stays NaN through them), so they need no
                 * fin-canonicalization.  SQRT/LOG/EXP can map a finite input to
                 * a non-finite (sqrt(<0)=NaN, log(0)=-Inf, exp(big)=Inf) →
                 * canonicalize to NULL_F64 (single-null float model). */
                case OP_NEG:   for (int64_t j = 0; j < n; j++) d[j] = -a[j]; break;
                case OP_ABS:   for (int64_t j = 0; j < n; j++) d[j] = fabs(a[j]); break;
                case OP_SQRT:  for (int64_t j = 0; j < n; j++) d[j] = ray_f64_fin(sqrt(a[j])); break;
                case OP_LOG:   for (int64_t j = 0; j < n; j++) d[j] = ray_f64_fin(log(a[j])); break;
                case OP_EXP:   for (int64_t j = 0; j < n; j++) d[j] = ray_f64_fin(exp(a[j])); break;
                case OP_SIN:   for (int64_t j = 0; j < n; j++) d[j] = ray_f64_fin(sin(a[j])); break;
                case OP_ASIN:  for (int64_t j = 0; j < n; j++) d[j] = ray_f64_fin(asin(a[j])); break;
                case OP_COS:   for (int64_t j = 0; j < n; j++) d[j] = ray_f64_fin(cos(a[j])); break;
                case OP_ACOS:  for (int64_t j = 0; j < n; j++) d[j] = ray_f64_fin(acos(a[j])); break;
                case OP_TAN:   for (int64_t j = 0; j < n; j++) d[j] = ray_f64_fin(tan(a[j])); break;
                case OP_ATAN:  for (int64_t j = 0; j < n; j++) d[j] = ray_f64_fin(atan(a[j])); break;
                case OP_RECIPROCAL:
                    for (int64_t j = 0; j < n; j++)
                        d[j] = a[j] != 0.0 ? ray_f64_fin(1.0 / a[j]) : NULL_F64;
                    break;
                case OP_CEIL:  for (int64_t j = 0; j < n; j++) d[j] = ceil(a[j]); break;
                case OP_FLOOR: for (int64_t j = 0; j < n; j++) d[j] = floor(a[j]); break;
                case OP_ROUND: for (int64_t j = 0; j < n; j++) d[j] = round(a[j]); break;
                /* OP_CAST F64→F64: same-buffer-issue as I64→I64 (see below). */
                case OP_CAST:  memcpy(d, a, (size_t)n * sizeof(double)); break;
                default: break;
            }
        } else if (t1 == RAY_I32) {
            /* A narrowing CAST leaves an I32 / I16 / 1-byte lane behind;
             * read it at its own width, not as int64. */
            const int32_t* a = (const int32_t*)ap;
            for (int64_t j = 0; j < n; j++)
                d[j] = (null_aware && a[j] == NULL_I32) ? NULL_F64 : (double)a[j];
        } else if (t1 == RAY_I16) {
            const int16_t* a = (const int16_t*)ap;
            for (int64_t j = 0; j < n; j++)
                d[j] = (null_aware && a[j] == NULL_I16) ? NULL_F64 : (double)a[j];
        } else if (t1 == RAY_BOOL || t1 == RAY_U8) {
            const uint8_t* a = (const uint8_t*)ap;
            for (int64_t j = 0; j < n; j++) d[j] = (double)a[j];
        } else { /* CAST i64→f64: with null_aware map NULL_I64 → NULL_F64 */
            const int64_t* a = (const int64_t*)ap;
            if (null_aware)
                for (int64_t j = 0; j < n; j++)
                    d[j] = (a[j] == NULL_I64) ? NULL_F64 : (double)a[j];
            else
                for (int64_t j = 0; j < n; j++) d[j] = (double)a[j];
        }
    } else if (dt == RAY_I64) {
        int64_t* d = (int64_t*)dp;
        if (t1 == RAY_I64) {
            const int64_t* a = (const int64_t*)ap;
            /* Null-aware NEG/ABS: null(a) → NULL_I64.  A result of INT64_MIN
             * comes only from an INT64_MIN input, which is the null. */
            if (null_aware) {
                #define I64_ISN(x) ((x) == NULL_I64)
                switch (opcode) {
                    case OP_NEG: for (int64_t j=0;j<n;j++) d[j]=I64_ISN(a[j])?NULL_I64:(int64_t)(-(uint64_t)a[j]); break;
                    case OP_ABS: for (int64_t j=0;j<n;j++) d[j]=I64_ISN(a[j])?NULL_I64:(a[j]<0?(int64_t)(-(uint64_t)a[j]):a[j]); break;
                    case OP_SIGNUM: for (int64_t j=0;j<n;j++) d[j]=I64_ISN(a[j])?NULL_I64:(a[j]>0)-(a[j]<0); break;
                    case OP_CAST: memcpy(d, a, (size_t)n * sizeof(int64_t)); break;
                    default: break;
                }
                #undef I64_ISN
                return;
            }
            switch (opcode) {
                /* Unsigned negation avoids UB on INT64_MIN */
                case OP_NEG: for (int64_t j = 0; j < n; j++) d[j] = (int64_t)(-(uint64_t)a[j]); break;
                case OP_ABS: for (int64_t j = 0; j < n; j++) d[j] = a[j] < 0 ? (int64_t)(-(uint64_t)a[j]) : a[j]; break;
                case OP_SIGNUM: for (int64_t j = 0; j < n; j++) d[j] = (a[j] > 0) - (a[j] < 0); break;
                /* OP_CAST I64→I64 is logically a no-op, but src and dst are
                 * separate scratch buffers: the dst slot must still receive
                 * the data.  SCAN U8/BOOL/I16/I32 columns get loaded into
                 * the I64 abstract via expr_load_i64; any subsequent
                 * `(as 'I64 col)` lands in this branch and would otherwise
                 * leave dst un-initialised. */
                case OP_CAST: memcpy(d, a, (size_t)n * sizeof(int64_t)); break;
                default: break;
            }
        } else if (t1 == RAY_BOOL || t1 == RAY_U8) {
            /* CAST bool/u8→i64 — a 1-byte lane. */
            const uint8_t* a = (const uint8_t*)ap;
            for (int64_t j = 0; j < n; j++) d[j] = a[j];
        } else if (t1 == RAY_I32 || t1 == RAY_DATE || t1 == RAY_TIME) {
            /* CAST i32→i64: with null_aware map NULL_I32 → NULL_I64. */
            const int32_t* a = (const int32_t*)ap;
            if (null_aware)
                for (int64_t j = 0; j < n; j++)
                    d[j] = (a[j] == NULL_I32) ? NULL_I64 : (int64_t)a[j];
            else
                for (int64_t j = 0; j < n; j++) d[j] = a[j];
        } else if (t1 == RAY_I16) {
            /* CAST i16→i64: with null_aware map NULL_I16 → NULL_I64. */
            const int16_t* a = (const int16_t*)ap;
            if (null_aware)
                for (int64_t j = 0; j < n; j++)
                    d[j] = (a[j] == NULL_I16) ? NULL_I64 : (int64_t)a[j];
            else
                for (int64_t j = 0; j < n; j++) d[j] = a[j];
        } else { /* CAST f64→i64: clamp + null_aware NaN → NULL_I64 */
            const double* a = (const double*)ap;
            if (opcode == OP_SIGNUM) {
                if (null_aware)
                    for (int64_t j = 0; j < n; j++)
                        d[j] = (a[j] != a[j]) ? NULL_I64 : (a[j] > 0.0) - (a[j] < 0.0);
                else
                    for (int64_t j = 0; j < n; j++)
                        d[j] = (a[j] > 0.0) - (a[j] < 0.0);
                return;
            }
            /* Null propagation: INT64_MIN == NULL_I64 is the reserved
             * null sentinel and must NOT be produced as a real clamp value
             * (it would read back as null).  Clamp the negative-overflow
             * floor to INT64_MIN+1 — the most-negative *representable*
             * non-null i64 — so a saturated cast stays a real value. */
            if (null_aware)
                for (int64_t j = 0; j < n; j++)
                    d[j] = ray_cast_f64_to_i64_null(a[j]);
            else
                for (int64_t j = 0; j < n; j++)
                    d[j] = ray_cast_f64_to_i64_null(a[j]);
        }
    } else if (dt == RAY_BOOL) {
        uint8_t* d = (uint8_t*)dp;
        if (opcode == OP_ISNULL) {
            /* ISNULL: 1 where input is the type-correct null sentinel, else 0.
             * Null-free lanes → all false (correctly).  Works regardless of
             * null_aware since we always read the sentinel directly. */
            if (t1 == RAY_F64) {
                const double* a = (const double*)ap;
                for (int64_t j = 0; j < n; j++) d[j] = (a[j] != a[j]) ? 1 : 0;
            } else if ((t1 == RAY_I32 || t1 == RAY_I16) && !null_aware) {
                /* A narrowing CAST of a null-free source truncates: a value
                 * that lands on the sentinel is still a value. */
                memset(d, 0, (size_t)n);
            } else if (t1 == RAY_I32) {
                /* A narrowing CAST leaves an I32 / I16 / 1-byte lane: read it
                 * at its own width, with its own null sentinel. */
                const int32_t* a = (const int32_t*)ap;
                for (int64_t j = 0; j < n; j++) d[j] = (a[j] == NULL_I32) ? 1 : 0;
            } else if (t1 == RAY_I16) {
                const int16_t* a = (const int16_t*)ap;
                for (int64_t j = 0; j < n; j++) d[j] = (a[j] == NULL_I16) ? 1 : 0;
            } else if (t1 == RAY_BOOL || t1 == RAY_U8) {
                memset(d, 0, (size_t)n);   /* no null in a byte lane */
            } else {
                const int64_t* a = (const int64_t*)ap;
                for (int64_t j = 0; j < n; j++) d[j] = (a[j] == NULL_I64) ? 1 : 0;
            }
        } else if (opcode == OP_CAST) {
            /* BOOL has no null: zero and a null sentinel (NaN, or the
             * lane's integer minimum) convert to false (#3029). */
            if (t1 == RAY_F64) {
                const double* a = (const double*)ap;
                for (int64_t j = 0; j < n; j++)
                    d[j] = ray_cast_f64_to_bool_null(a[j]);
            } else if (t1 == RAY_I32) {
                const int32_t* a = (const int32_t*)ap;
                for (int64_t j = 0; j < n; j++)
                    d[j] = (a[j] != 0 && a[j] != NULL_I32) ? 1 : 0;
            } else if (t1 == RAY_I16) {
                const int16_t* a = (const int16_t*)ap;
                for (int64_t j = 0; j < n; j++)
                    d[j] = (a[j] != 0 && a[j] != NULL_I16) ? 1 : 0;
            } else if (t1 == RAY_BOOL || t1 == RAY_U8) {
                const uint8_t* a = (const uint8_t*)ap;
                for (int64_t j = 0; j < n; j++) d[j] = a[j] ? 1 : 0;
            } else {
                const int64_t* a = (const int64_t*)ap;
                for (int64_t j = 0; j < n; j++)
                    d[j] = (a[j] != 0 && a[j] != NULL_I64) ? 1 : 0;
            }
        } else if (opcode == OP_NOT) {
            /* The source lane keeps its producer's width: a REG_SCAN of a
             * BOOL column is widened to I64 (register-widening invariant),
             * a comparison result is a 1-byte BOOL scratch, a narrowing
             * CAST leaves I32/I16, a float lane is F64.  Read it at that
             * width (#693: the I64-widened BOOL column read as bytes gave
             * `!0` = true for every lane but the first). */
            if (t1 == RAY_F64) {
                const double* a = (const double*)ap;
                for (int64_t j = 0; j < n; j++) d[j] = (a[j] == 0.0) ? 1 : 0;
            } else if (t1 == RAY_I64) {
                const int64_t* a = (const int64_t*)ap;
                for (int64_t j = 0; j < n; j++) d[j] = (a[j] == 0) ? 1 : 0;
            } else if (t1 == RAY_I32) {
                const int32_t* a = (const int32_t*)ap;
                for (int64_t j = 0; j < n; j++) d[j] = (a[j] == 0) ? 1 : 0;
            } else if (t1 == RAY_I16) {
                const int16_t* a = (const int16_t*)ap;
                for (int64_t j = 0; j < n; j++) d[j] = (a[j] == 0) ? 1 : 0;
            } else {
                const uint8_t* a = (const uint8_t*)ap;
                for (int64_t j = 0; j < n; j++) d[j] = !a[j];
            }
        }
    } else if (dt == RAY_I32) {
        /* OP_CAST narrow output — src came from I64/F64 scratch (filled
         * by REG_CONST or REG_SCAN widening); truncate to int32_t.
         *
         * Fallback semantics (exec_elementwise_unary + propagate_nulls):
         *   non-null → plain (int32_t) truncation; null → propagate_nulls
         *   calls ray_vec_set_null which writes NULL_I32 (INT32_MIN) into
         *   the data cell.  ray_vec_is_null is sentinel-based, so the
         *   null_aware arm must write NULL_I32 inline for null inputs.
         *
         * No out-of-range clamping is applied deliberately.  The fallback
         * (exec_elementwise_unary) also performs bare truncation for out-of-
         * range doubles; this is pre-existing UB shared by both paths.  On
         * x86 the hardware F64→I32 conversion saturates to INT32_MIN for
         * out-of-range values, which happens to equal NULL_I32 — so both
         * the plain arm and this null_aware arm surface out-of-range inputs
         * as null in practice.  Clamping only this arm would diverge from
         * the fallback oracle without fixing the root UB.
         * Contrast: F64→I64 clamps explicitly (see `dt == RAY_I64` branch
         * above, ~line 1189) because INT64_MIN == NULL_I64 makes silent
         * mis-nulling observable, so that arm deserves the guard. */
        int32_t* d = (int32_t*)dp;
        if (t1 == RAY_F64) {
            const double* a = (const double*)ap;
            if (null_aware)
                for (int64_t j = 0; j < n; j++)
                    d[j] = ray_cast_f64_to_i32_null(a[j]);
            else
                for (int64_t j = 0; j < n; j++) d[j] = ray_cast_f64_to_i32_null(a[j]);
        } else if (t1 == RAY_I32) {
            memcpy(d, ap, (size_t)n * sizeof(int32_t));
        } else if (t1 == RAY_I16) {
            const int16_t* a = (const int16_t*)ap;
            for (int64_t j = 0; j < n; j++)
                d[j] = (null_aware && a[j] == NULL_I16) ? NULL_I32 : (int32_t)a[j];
        } else if (t1 == RAY_BOOL || t1 == RAY_U8) {
            const uint8_t* a = (const uint8_t*)ap;
            for (int64_t j = 0; j < n; j++) d[j] = a[j];
        } else {
            const int64_t* a = (const int64_t*)ap;
            if (null_aware)
                for (int64_t j = 0; j < n; j++)
                    d[j] = (a[j] == NULL_I64) ? NULL_I32 : (int32_t)a[j];
            else
                for (int64_t j = 0; j < n; j++) d[j] = (int32_t)a[j];
        }
    } else if (dt == RAY_I16) {
        /* Fallback semantics identical to I32: plain truncation for
         * non-null, NULL_I16 (INT16_MIN) sentinel written at null positions.
         *
         * No out-of-range clamping for the same reason as the I32 arm above:
         * the fallback performs bare truncation too (pre-existing UB shared
         * by both paths), and on x86 the saturating hardware conversion
         * coincidentally produces INT16_MIN == NULL_I16 for out-of-range
         * doubles — keeping both arms behaviorally consistent.  Clamping
         * only the null_aware arm would diverge from the fallback oracle. */
        int16_t* d = (int16_t*)dp;
        if (t1 == RAY_F64) {
            const double* a = (const double*)ap;
            if (null_aware)
                for (int64_t j = 0; j < n; j++)
                    d[j] = ray_cast_f64_to_i16_null(a[j]);
            else
                for (int64_t j = 0; j < n; j++) d[j] = ray_cast_f64_to_i16_null(a[j]);
        } else if (t1 == RAY_I32) {
            const int32_t* a = (const int32_t*)ap;
            for (int64_t j = 0; j < n; j++)
                d[j] = (null_aware && a[j] == NULL_I32) ? NULL_I16 : (int16_t)a[j];
        } else if (t1 == RAY_I16) {
            memcpy(d, ap, (size_t)n * sizeof(int16_t));
        } else if (t1 == RAY_BOOL || t1 == RAY_U8) {
            const uint8_t* a = (const uint8_t*)ap;
            for (int64_t j = 0; j < n; j++) d[j] = a[j];
        } else {
            const int64_t* a = (const int64_t*)ap;
            if (null_aware)
                for (int64_t j = 0; j < n; j++)
                    d[j] = (a[j] == NULL_I64) ? NULL_I16 : (int16_t)a[j];
            else
                for (int64_t j = 0; j < n; j++) d[j] = (int16_t)a[j];
        }
    } else if (dt == RAY_U8) {
        uint8_t* d = (uint8_t*)dp;
        if (t1 == RAY_F64) {
            const double* a = (const double*)ap;
            for (int64_t j = 0; j < n; j++) d[j] = ray_cast_f64_to_u8_null(a[j]);
        } else if (t1 == RAY_I32) {
            const int32_t* a = (const int32_t*)ap;
            for (int64_t j = 0; j < n; j++) d[j] = (uint8_t)a[j];
        } else if (t1 == RAY_I16) {
            const int16_t* a = (const int16_t*)ap;
            for (int64_t j = 0; j < n; j++) d[j] = (uint8_t)a[j];
        } else if (t1 == RAY_BOOL || t1 == RAY_U8) {
            memcpy(d, ap, (size_t)n);
        } else {
            const int64_t* a = (const int64_t*)ap;
            for (int64_t j = 0; j < n; j++) d[j] = (uint8_t)a[j];
        }
    }
}

/* A ragged partition's synthetic stand-in (ray_read_parted's all-null
 * segment, built in memory): the only source whose directory the all-null
 * rules below trust.  A chunk of a column saved encoded is decoded, and so
 * validated, even when its directory says every row is null. */
static inline bool expr_src_synthetic(const ray_col_src_t* src) {
    return ray_col_src_encoded(src) && ray_enccol_is_synthetic(src->obj);
}

/* Encoded register r's rows [start, start + n) inside one chunk of a
 * synthetic stand-in whose every row is null: fill dst with what the decode
 * and expr_load_* would give (the widened null, or the raw sentinel for a
 * register compiled null-free) and return true, reading no payload.  False:
 * not such a chunk, or a type this does not cover (the range read runs). */
static bool expr_enc_null_fill(const ray_expr_t* expr, uint8_t r, int64_t start, int64_t n, void* dst) {
    const __typeof__(expr->regs[0])* rg = &expr->regs[r];
    if ((start >> 16) != ((start + n - 1) >> 16) || !expr_src_synthetic(rg->src)) return false;
    int8_t ct = rg->col_type, rt = rg->type;
    int64_t raw;
    switch (ct) {
    case RAY_I64: case RAY_TIMESTAMP:           raw = NULL_I64; break;
    case RAY_I32: case RAY_DATE: case RAY_TIME: raw = NULL_I32; break;
    case RAY_I16:                               raw = NULL_I16; break;
    case RAY_F64: case RAY_F32:                 raw = 0; break;
    default: return false;
    }
    ray_enc_chunk_stat_t st;
    if (!ray_col_src_chunk_stat(rg->src, start >> 16, &st) || st.rows <= 0 ||
        (int64_t)st.null_count != st.rows) return false;
    bool fl = ct == RAY_F64 || ct == RAY_F32;
    if (rt == RAY_F64) {
        double v = fl || rg->nullable ? NULL_F64 : (double)raw;
        for (int64_t j = 0; j < n; j++) ((double*)dst)[j] = v;
        return true;
    }
    if (rt != RAY_I64 || fl) return false;
    int64_t v = rg->nullable ? NULL_I64 : raw;
    for (int64_t j = 0; j < n; j++) ((int64_t*)dst)[j] = v;
    return true;
}

/* Load register r for morsel rows [start, start + n) into *rptr: a scan
 * register's values (in place when its native type matches, else
 * converted into scratch[r]; an encoded one by range, at most one vector
 * per read), a constant broadcast into scratch[r], or scratch[r] for a
 * scratch register.  NULL, or an owned error when a range read fails. */
RAY_INLINE ray_t* expr_load_reg(const ray_expr_t* expr, uint8_t r, void** scratch,
                                ray_col_scratch_t* rsc, int64_t start, int64_t n, void** rptr) {
    int8_t rt = expr->regs[r].type;
    int8_t ct = expr->regs[r].col_type;
    switch (expr->regs[r].kind) {
        case REG_SCAN: {
            /* Direct pointer if native type matches, else convert.
             * Nullable F64/I64 columns may take the direct path: their
             * sentinels (NaN / NULL_I64) are already canonical in place.
             * Narrow types always go through expr_load_* for sentinel
             * normalization. */
            uint8_t ca = expr->regs[r].col_attrs;
            bool hn = expr->regs[r].nullable;
            bool direct = (rt == RAY_F64 && ct == RAY_F64) ||
                          (rt == RAY_I64 && (ct == RAY_I64 || ct == RAY_TIMESTAMP)) ||
                          (rt == RAY_I64 && ct == RAY_SYM && (ca & RAY_SYM_W_MASK) == RAY_SYM_W64);
            if (expr->regs[r].enc) {
                /* generation 2: at most one vector per range read; a
                 * morsel that straddles a vector boundary is assembled
                 * piece by piece into this register's scratch */
                int64_t at = 0;
                *rptr = scratch[r];
                /* a morsel inside an all-null directory chunk (a ragged
                 * partition's synthetic segment) loads as the nulls the
                 * decode would give, without decoding */
                if (expr_enc_null_fill(expr, r, start, n, scratch[r])) return NULL;
                /* a narrow integer register over one whole vector is
                 * widened straight from the packed values into the
                 * register (no range scratch, no expr_load pass) */
                if (!direct && (rt == RAY_I64 || rt == RAY_F64) &&
                    (ct == RAY_BOOL || ct == RAY_U8 || ct == RAY_I16 || ct == RAY_I32 ||
                     ct == RAY_DATE || ct == RAY_TIME)) {
                    ray_t* e = ray_col_range_wide(expr->regs[r].src, start, n, &rsc[r], rt, scratch[r], &at);
                    if (e) return e;
                }
                while (at < n) {
                    ray_col_range_t v;
                    ray_t* e = ray_col_range(expr->regs[r].src, start + at, n - at, &rsc[r], &v);
                    if (e) return e;
                    if (v.n <= 0) return ray_error("corrupt", "fused scan: short range read");
                    if (at == 0 && v.n == n && direct) { *rptr = (void*)v.data; break; }
                    if (direct)
                        memcpy((char*)scratch[r] + at * 8, v.data, (size_t)v.n * 8);
                    else if (rt == RAY_F64)
                        expr_load_f64((double*)scratch[r] + at, v.data, ct, v.attrs, hn, 0, v.n);
                    else
                        expr_load_i64((int64_t*)scratch[r] + at, v.data, ct, v.attrs, hn, 0, v.n);
                    at += v.n;
                }
            } else if (direct) {
                *rptr = (char*)expr->regs[r].data + (size_t)start * 8;
            } else {
                *rptr = scratch[r];
                if (rt == RAY_F64)
                    expr_load_f64(scratch[r], expr->regs[r].data, ct, ca, hn, start, n);
                else
                    expr_load_i64(scratch[r], expr->regs[r].data, ct, ca, hn, start, n);
            }
        }
            break;
        case REG_CONST:
            *rptr = scratch[r];
            if (rt == RAY_F64) {
                double v = expr->regs[r].const_f64;
                double* d = (double*)scratch[r];
                for (int64_t j = 0; j < n; j++) d[j] = v;
            } else {
                int64_t v = expr->regs[r].const_i64;
                int64_t* d = (int64_t*)scratch[r];
                for (int64_t j = 0; j < n; j++) d[j] = v;
            }
            break;
        default: /* REG_SCRATCH */
            *rptr = scratch[r];
            break;
    }
    return NULL;
}

static int expr_leaf_on_view(const ray_expr_t* expr, const expr_enc_plan_t* p, uint8_t i,
                             ray_enc_vview_t* vbuf, void** scratch, void** rptrs,
                             int64_t start, int64_t n, ray_t** err);

/* A zero or null xbar divisor at lane j of d (lane type t). */
static inline bool xbar_lane_bad(int8_t t, const void* d, int64_t j) {
    switch (t) {
        case RAY_I64: case RAY_TIMESTAMP: { int64_t v = ((const int64_t*)d)[j]; return v == 0 || (uint64_t)v == (uint64_t)NULL_I64; }
        case RAY_I32: case RAY_DATE: case RAY_TIME: { int32_t v = ((const int32_t*)d)[j]; return v == 0 || (uint32_t)v == (uint32_t)NULL_I32; }
        case RAY_I16: { int16_t v = ((const int16_t*)d)[j]; return v == 0 || (uint16_t)v == (uint16_t)NULL_I16; }
        case RAY_U8: case RAY_BOOL: return ((const uint8_t*)d)[j] == 0;
        case RAY_F64: { double v = ((const double*)d)[j]; return v == 0.0 || v != v; }
        case RAY_F32: { float v = ((const float*)d)[j]; return v == 0.0f || v != v; }
        default: return false;
    }
}

/* Rows [row0, row0 + n) of sel, lanes d (type t, lane j = row - row0),
 * known to hold a zero or null divisor somewhere: whether one sits on a
 * row sel keeps.  Decided per segment from its flag: NONE keeps no row,
 * ALL every row (its lanes scanned), MIX its kept rows (its index list
 * walked once).  Rows past sel's count are kept. */
static bool xbar_bad_on_kept(ray_t* sel, int64_t row0, int64_t n, int8_t t, const void* d) {
    if (!sel) {
        for (int64_t j = 0; j < n; j++) if (xbar_lane_bad(t, d, j)) return true;
        return false;
    }
    ray_rowsel_t* m = ray_rowsel_meta(sel);
    const uint8_t* fl = ray_rowsel_flags(sel);
    const uint32_t* off = ray_rowsel_offsets(sel);
    const uint16_t* ix = ray_rowsel_idx(sel);
    int64_t end = row0 + n, r = row0;
    while (r < end) {
        if (r >= m->nrows) {                       /* outside the selection */
            for (; r < end; r++) if (xbar_lane_bad(t, d, r - row0)) return true;
            return false;
        }
        int64_t seg = r / RAY_MORSEL_ELEMS, s0 = seg * RAY_MORSEL_ELEMS;
        int64_t se = s0 + RAY_MORSEL_ELEMS < end ? s0 + RAY_MORSEL_ELEMS : end;
        if (se > m->nrows) se = m->nrows;
        uint8_t f = fl[seg];
        if (f == RAY_SEL_ALL) {
            for (int64_t q = r; q < se; q++) if (xbar_lane_bad(t, d, q - row0)) return true;
        } else if (f == RAY_SEL_MIX) {
            for (uint32_t k = off[seg]; k < off[seg + 1]; k++) {
                int64_t q = s0 + ix[k];
                if (q < r) continue;
                if (q >= se) break;
                if (xbar_lane_bad(t, d, q - row0)) return true;
            }
        }
        r = se;
    }
    return false;
}

/* Whether lane j of a register (lanes d, type t) is false: a conjunct
 * that rejects the row. */
static inline bool expr_lane_false(int8_t t, const void* d, int64_t j) {
    switch (t) {
        case RAY_F64: return ((const double*)d)[j] == 0.0;
        case RAY_I64: case RAY_TIMESTAMP: return ((const int64_t*)d)[j] == 0;
        case RAY_I32: case RAY_DATE: case RAY_TIME: return ((const int32_t*)d)[j] == 0;
        case RAY_I16: return ((const int16_t*)d)[j] == 0;
        default: return ((const uint8_t*)d)[j] == 0;
    }
}

/* A morsel [start, start + n) whose xbar instruction had a zero or null
 * divisor: whether one sits on a row the xbar buckets, i.e. a row
 * expr->sel keeps (every row without one) that no conjunct written before
 * it rejects (ins->xbar_guard).  A dropped row keeps the null its kernel
 * wrote.  Runs only for a morsel with such a divisor. */
__attribute__((noinline, cold))
static bool expr_xbar_bad_kept(const ray_expr_t* expr, const expr_ins_t* ins, void* const* rptrs,
                               int64_t start, int64_t n) {
    int8_t dt = expr->regs[ins->dst].type;
    const void* bp = rptrs[ins->src2];
    if (!ins->xbar_guard)
        return !expr->sel || xbar_bad_on_kept(expr->sel, expr->sel_off + start, n, dt, bp);
    /* The common shape: no selection, guards of BOOL lanes, an I64
     * divisor: one branch-free pass (bad divisor AND every guard true). */
    bool flat = !expr->sel && dt != RAY_F64;
    for (uint8_t k = 0; k < ins->xbar_guard && flat; k++)
        flat = expr->regs[expr->conj_reg[k]].type == RAY_BOOL;
    if (flat) {
        const int64_t* b = (const int64_t*)bp;
        uint8_t keep[EXPR_MORSEL];
        memcpy(keep, rptrs[expr->conj_reg[0]], (size_t)n);
        for (uint8_t k = 1; k < ins->xbar_guard; k++) {
            const uint8_t* gk = (const uint8_t*)rptrs[expr->conj_reg[k]];
            for (int64_t j = 0; j < n; j++) keep[j] &= gk[j];
        }
        int acc = 0;
        for (int64_t j = 0; j < n; j++) acc |= ((b[j] == 0) | (b[j] == NULL_I64)) & (keep[j] != 0);
        return acc != 0;
    }
    /* otherwise the rows a guard keeps hold the bad divisor: masked into a
     * scratch divisor whose guarded-out rows read 1 */
    int64_t one[EXPR_MORSEL];
    double onef[EXPR_MORSEL];
    void* m = dt == RAY_F64 ? (void*)onef : (void*)one;
    for (int64_t j = 0; j < n; j++) {
        bool out = false;
        for (uint8_t k = 0; k < ins->xbar_guard && !out; k++) {
            uint8_t r = expr->conj_reg[k];
            out = expr_lane_false(expr->regs[r].type, rptrs[r], j);
        }
        if (dt == RAY_F64) onef[j] = out ? 1.0 : ((const double*)bp)[j];
        else one[j] = out ? 1 : ((const int64_t*)bp)[j];
    }
    return xbar_bad_on_kept(expr->sel, expr->sel_off + start, n, dt, m);
}

/* Evaluate compiled expression for morsel [start, end).
 * scratch: array of EXPR_MAX_REGS buffers, each EXPR_MORSEL*8 bytes.
 * rsc: one range scratch per register index, NULL when no register is
 * encoded.  plan (NULL: none, every register is loaded): the encoded
 * leaves, answered on the vector's view (vbuf) where it has one; a
 * register the plan does not load is loaded only when a leaf falls back
 * to its kernel.  Returns pointer to output data (morsel-relative
 * indexing); NULL with an owned *err when a range read fails.  Kept one
 * copy (noclone) and the kernels' only caller, so the compiler inlines
 * them here as it always has (generation 0's codegen). */
/* noclone is GCC-only (clang rejects the attribute) */
#if defined(__GNUC__) && !defined(__clang__)
#define EXPR_ONE_COPY __attribute__((noinline, noclone))
#else
#define EXPR_ONE_COPY __attribute__((noinline))
#endif
EXPR_ONE_COPY static void* expr_eval_morsel(const ray_expr_t* expr, const expr_enc_plan_t* plan, ray_enc_vview_t* vbuf,
                              void** scratch, ray_col_scratch_t* rsc, int64_t start, int64_t end,
                              ray_t** err) {
    int64_t n = end - start;
    if (n <= 0) return NULL;

    void* rptrs[EXPR_MAX_REGS];
    bool loaded[EXPR_MAX_REGS];
    uint8_t pend[EXPR_MAX_INS];   /* guarded xbar instructions with a bad divisor */
    int npend = 0;
    for (uint8_t r = 0; r < expr->n_regs; r++) {
        if (plan && !plan->load_reg[r]) { rptrs[r] = scratch[r]; loaded[r] = false; continue; }
        loaded[r] = true;
        ray_t* e = expr_load_reg(expr, r, scratch, rsc, start, n, &rptrs[r]);
        if (e) { *err = e; return NULL; }
    }

    for (uint8_t i = 0; i < expr->n_ins; i++) {
        const expr_ins_t* ins = &expr->ins[i];
        if (plan && plan->leaf_of_ins[i] >= 0) {
            int lv = expr_leaf_on_view(expr, plan, i, vbuf, scratch, rptrs, start, n, err);
            if (lv < 0) return NULL;
            if (lv > 0) continue;
            /* no view or no evaluator: load the register (once) and run the kernel */
            uint8_t lr = plan->leaf[plan->leaf_of_ins[i]].reg;
            if (!loaded[lr]) {
                ray_t* e = expr_load_reg(expr, lr, scratch, rsc, start, n, &rptrs[lr]);
                if (e) { *err = e; return NULL; }
                loaded[lr] = true;
            }
        }
        int8_t dt = expr->regs[ins->dst].type;
        if (ins->src2 != 0xFF) {
            int bad = 0;
            expr_exec_binary(ins->opcode, ins->null_aware, ins->u8_mod_zero,
                             ins->xbar, &bad, dt, rptrs[ins->dst],
                             expr->regs[ins->src1].type, rptrs[ins->src1],
                             expr->regs[ins->src2].type, rptrs[ins->src2], n);
            if (RAY_UNLIKELY(bad)) {
                /* a guarded xbar waits for its conjuncts' registers */
                if (ins->xbar_guard) pend[npend++] = i;
                else if (expr_xbar_bad_kept(expr, ins, rptrs, start, n)) {
                    *err = ray_error("domain", RAY_XBAR_BUCKET_ERR);
                    return NULL;
                }
            }
        } else {
            expr_exec_unary(ins->opcode, ins->null_aware, dt, rptrs[ins->dst],
                            expr->regs[ins->src1].type, rptrs[ins->src1], n);
        }
    }
    for (int p = 0; p < npend; p++)
        if (expr_xbar_bad_kept(expr, &expr->ins[pend[p]], rptrs, start, n)) {
            *err = ray_error("domain", RAY_XBAR_BUCKET_ERR);
            return NULL;
        }

    return rptrs[expr->out_reg];
}

/* ── Per-morsel chunk-zone skip for fused BOOL predicates ──────────────────
 *
 * A WHERE comparison (or AND/OR tree of comparisons) over chunk-zone-indexed
 * integer/temporal columns can frequently be decided for a whole morsel from
 * the per-chunk [min,max] extrema alone — without reading a single column
 * value.  This recovers the block-skip the deleted OP_FILTERED_GROUP operator
 * provided, but as a general property of the fused evaluator (every BOOL
 * expression benefits; nothing is tied to one workload shape).
 *
 * The decision is tri-state per register during a walk of the compiled
 * instruction list:  1 = all-pass, 0 = all-fail, mixed/none = undecided.
 * Each comparison's tri-state is proven by chunk extrema (mirrors the proven
 * fp_eval_cmp logic); three-valued AND/OR composition preserves soundness.
 * Any non-{compare,AND,OR} instruction, or a comparison whose operands aren't
 * (zone-column, integer-const), degrades that register to "mixed", so the
 * final answer is conservative by construction — a wrong "all-pass"/"all-fail"
 * is impossible. */
#define ZT_MIXED  (-1)   /* boolean, but value varies within the chunk */
#define ZT_NONE   (-2)   /* register is not a boolean we can reason about */

static inline int zt_and(int a, int b) {
    if (a == 0 || b == 0) return 0;          /* FALSE dominates AND */
    if (a == 1 && b == 1) return 1;
    return ZT_MIXED;
}
static inline int zt_or(int a, int b) {
    if (a == 1 || b == 1) return 1;          /* TRUE dominates OR */
    if (a == 0 && b == 0) return 0;
    return ZT_MIXED;
}
/* Mirror a comparison operator when the column is the RIGHT operand
 * (const OP col ≡ col swap(OP) const).  EQ/NE are symmetric. */
static inline uint16_t zone_swap_op(uint16_t op) {
    switch (op) {
    case OP_LT: return OP_GT;
    case OP_GT: return OP_LT;
    case OP_LE: return OP_GE;
    case OP_GE: return OP_LE;
    default:    return op;
    }
}

/* Decide one comparison (col cmp_op cval) over chunk `ch` from its int64
 * extrema.  cmp_op is normalized so the column is the left operand.  Extrema
 * exclude nulls, and the null-aware kernels rank a null below every value
 * (null != c, null < c, null <= c are TRUE; null == c, null > c, null >= c
 * are FALSE), so a chunk that holds a null can never be decided all-pass for
 * EQ/GT/GE nor all-fail for NE/LT/LE from its extrema alone. */
static int zone_cmp_decision(const ray_index_t* ix, int64_t ch,
                             uint16_t cmp_op, int64_t cval) {
    const int64_t* mins = (const int64_t*)ray_data(ix->u.chunk_zone.mins);
    const int64_t* maxs = (const int64_t*)ray_data(ix->u.chunk_zone.maxs);
    const uint8_t* nb = (const uint8_t*)ray_data(ix->u.chunk_zone.null_bits);
    bool has_nulls = (nb[ch >> 3] >> (ch & 7)) & 1u;
    int d = zone_cmp_core(mins[ch], maxs[ch], true, has_nulls, false, cmp_op, cval);
    return d < 0 ? ZT_MIXED : d;
}

/* (null cmp_op cval) for a chunk of a synthetic stand-in whose every row is
 * null: every lane loads as NULL_I64, which both the null-aware and the
 * plain i64 kernels rank below every value, so null == c, null > c and
 * null >= c fail and null != c, null < c and null <= c pass.  The constant
 * is never the null (expr_zone_decide leaves a null constant to the
 * kernel). */
static int zone_all_null_decision(uint16_t cmp_op) {
    switch (cmp_op) {
    case OP_EQ: case OP_GT: case OP_GE: return 0;
    case OP_NE: case OP_LT: case OP_LE: return 1;
    default:                            return ZT_MIXED;
    }
}

/* Directory-statistics twin of zone_cmp_decision for a generation-2
 * register: chunk ch of its bound source (a single file, or the encoded
 * segment a parted register is rebound to; the morsel rows are the
 * source's own).  Undecided when the source has no directory. */
_Static_assert(RAY_ENC_CHUNK == 1 << 16, "the directory gate reads 64K-row chunks");
static int zone_dir_decision(const ray_col_src_t* src, int64_t ch, uint16_t cmp_op, int64_t cval) {
    ray_enc_chunk_stat_t st;
    if (!ray_col_src_chunk_stat(src, ch, &st)) return ZT_MIXED;
    bool all_null = (int64_t)st.null_count == st.rows;
    if (all_null && st.rows > 0 && expr_src_synthetic(src)) return zone_all_null_decision(cmp_op);
    int d = zone_cmp_core(st.min, st.max, st.has_minmax, st.null_count > 0, all_null, cmp_op, cval);
    return d < 0 ? ZT_MIXED : d;
}

/* The same over vector v of the register's source, from its descriptor:
 * for a morsel inside one vector of a chunk its directory left undecided.
 * Answer-only (the morsel is filled, never read), so no consumer guard. */
static int zone_vec_decision(const ray_col_src_t* src, int64_t v, uint16_t cmp_op, int64_t cval) {
    int64_t mn, mx; uint32_t nn;
    if (!ray_col_src_vec_stat(src, v, &mn, &mx, &nn)) return ZT_MIXED;
    int d = zone_cmp_core(mn, mx, true, nn > 0, false, cmp_op, cval);
    return d < 0 ? ZT_MIXED : d;
}

/* The SYM arm of the two decisions above (zone_sym_decision): EQ / NE of
 * a SYM register against an id of its domain (-1: absent, decided without
 * statistics).  A chunk whose every row is id 0 is decided from its
 * directory only for a synthetic stand-in, as zone_dir_decision does; a
 * saved one is left to its vectors, whose views validate it. */
static int zone_sym_dir_decision(const ray_col_src_t* src, int64_t ch, uint16_t cmp_op, int64_t cval) {
    if (cval < 0) return zone_sym_decision(0, 0, false, 0, 1, cmp_op, cval);
    ray_enc_chunk_stat_t st;
    if (!ray_col_src_chunk_stat(src, ch, &st)) return ZT_MIXED;
    if ((int64_t)st.null_count == st.rows && !expr_src_synthetic(src)) return ZT_MIXED;
    int d = zone_sym_decision(st.min, st.max, st.has_minmax, (int64_t)st.null_count, st.rows, cmp_op, cval);
    return d < 0 ? ZT_MIXED : d;
}
static int zone_sym_vec_decision(const ray_col_src_t* src, int64_t v, uint16_t cmp_op, int64_t cval) {
    int64_t mn, mx; uint32_t nn;
    if (!ray_col_src_vec_stat(src, v, &mn, &mx, &nn)) return ZT_MIXED;
    int64_t rows = src->len - v * RAY_ENC_VEC;              /* the last vector may be short */
    if (rows > RAY_ENC_VEC) rows = RAY_ENC_VEC;
    int d = zone_sym_decision(mn, mx, true, nn, rows, cmp_op, cval);
    return d < 0 ? ZT_MIXED : d;
}

/* The float arm of the two decisions above: an F32 / F64 register against
 * an F64 constant, from the double extrema (bit patterns) of the chunk's
 * directory and then of the vector's descriptor.  A chunk whose every row
 * is null is left to the kernel (zone_cmp_core_f64), synthetic or not. */
static inline bool zone_f64_type(int8_t t) { return t == RAY_F32 || t == RAY_F64; }
static int zone_dir_decision_f64(const ray_col_src_t* src, int64_t ch, uint16_t cmp_op, double cval) {
    ray_enc_chunk_stat_t st;
    if (!ray_col_src_chunk_stat(src, ch, &st)) return ZT_MIXED;
    double mn, mx;
    memcpy(&mn, &st.min, 8); memcpy(&mx, &st.max, 8);
    int d = zone_cmp_core_f64(mn, mx, st.has_minmax, st.null_count > 0,
                              (int64_t)st.null_count == st.rows, cmp_op, cval);
    return d < 0 ? ZT_MIXED : d;
}
static int zone_vec_decision_f64(const ray_col_src_t* src, int64_t v, uint16_t cmp_op, double cval) {
    int64_t bmn, bmx; uint32_t nn;
    if (!ray_col_src_vec_stat(src, v, &bmn, &bmx, &nn)) return ZT_MIXED;
    double mn, mx;
    memcpy(&mn, &bmn, 8); memcpy(&mx, &bmx, 8);
    int d = zone_cmp_core_f64(mn, mx, true, nn > 0, false, cmp_op, cval);
    return d < 0 ? ZT_MIXED : d;
}

/* Does `col` carry a fresh, integer/temporal chunk-zone index? */
static inline const ray_index_t* zone_fresh_index(const ray_t* col) {
    if (!col || !(col->attrs & RAY_ATTR_HAS_INDEX) || !col->index) return NULL;
    const ray_index_t* ix = ray_index_payload(col->index);
    if (ix->kind != RAY_IDX_CHUNK_ZONE ||
        ix->built_for_len != col->len ||
        ix->u.chunk_zone.is_f64) return NULL;
    return ix;
}

/* Cheap O(n_regs) pre-check: is any scan register zone-eligible?  Computed
 * once per evaluation so the per-morsel walk is skipped entirely otherwise. */
static bool expr_zone_eligible(const ray_expr_t* expr) {
    if (expr->out_type != RAY_BOOL) return false;
    for (uint8_t r = 0; r < expr->n_regs; r++)
        if (expr->regs[r].kind == REG_SCAN &&
            (expr->regs[r].enc ? zone_dir_type(expr->regs[r].col_type) || zone_f64_type(expr->regs[r].col_type) ||
                                 expr->regs[r].col_type == RAY_SYM
                               : zone_fresh_index(expr->regs[r].col_obj) != NULL))
            return true;
    return false;
}

/* Decide morsel [ms, me) from chunk-zone extrema without reading column data.
 * Returns 1 (all-pass), 0 (all-fail), or -1 (undecided — evaluate normally). */
static int expr_zone_decide(const ray_expr_t* expr, int64_t ms, int64_t me) {
    int tri[EXPR_MAX_REGS];
    for (uint8_t r = 0; r < expr->n_regs; r++) tri[r] = ZT_NONE;

    for (uint8_t i = 0; i < expr->n_ins; i++) {
        const expr_ins_t* in = &expr->ins[i];
        uint16_t op = in->opcode;
        if (op >= OP_EQ && op <= OP_GE && in->src2 != 0xFF) {
            const ray_t* col = NULL; int src_reg = -1; int64_t cval = 0; uint16_t cmp = op;
            uint8_t a = in->src1, b = in->src2;
            if (expr->regs[a].kind == REG_SCAN &&
                expr->regs[b].kind == REG_CONST && expr->regs[b].type == RAY_I64) {
                col = expr->regs[a].col_obj; src_reg = a; cval = expr->regs[b].const_i64;
            } else if (expr->regs[b].kind == REG_SCAN &&
                       expr->regs[a].kind == REG_CONST && expr->regs[a].type == RAY_I64) {
                col = expr->regs[b].col_obj; src_reg = b; cval = expr->regs[a].const_i64;
                cmp = zone_swap_op(op);
            }
            int d = ZT_MIXED;
            /* the float arm: an encoded F32 / F64 register against an F64
             * constant (generation-0 float registers have no zone: their
             * chunk-zone index is never is_f64-admitted).  A NaN constant
             * (the null) is left to the kernel. */
            int fr = -1; double fc = 0; uint16_t fcmp = op;
            if (expr->regs[a].kind == REG_SCAN && expr->regs[a].enc && zone_f64_type(expr->regs[a].col_type) &&
                expr->regs[a].type == RAY_F64 && expr->regs[b].kind == REG_CONST && expr->regs[b].type == RAY_F64) {
                fr = a; fc = expr->regs[b].const_f64;
            } else if (expr->regs[b].kind == REG_SCAN && expr->regs[b].enc && zone_f64_type(expr->regs[b].col_type) &&
                       expr->regs[b].type == RAY_F64 && expr->regs[a].kind == REG_CONST && expr->regs[a].type == RAY_F64) {
                fr = b; fc = expr->regs[a].const_f64; fcmp = zone_swap_op(op);
            }
            if (fr >= 0 && fc == fc) {
                if ((ms >> 16) == ((me - 1) >> 16))
                    d = zone_dir_decision_f64(expr->regs[fr].src, ms >> 16, fcmp, fc);
                if (d == ZT_MIXED && ms / RAY_ENC_VEC == (me - 1) / RAY_ENC_VEC)
                    d = zone_vec_decision_f64(expr->regs[fr].src, ms / RAY_ENC_VEC, fcmp, fc);
            }
            /* A null constant is left to the kernel, before any arm: no
             * extrema rule covers it.  Unreachable today (the compiler bails
             * a null constant, EXPR_BAIL_CONST), it guards every arm if that
             * bail is ever relaxed. */
            if (src_reg >= 0 && cval == NULL_I64) { src_reg = -1; col = NULL; }
            if (src_reg >= 0 && expr->regs[src_reg].enc && expr->regs[src_reg].col_type == RAY_SYM) {
                /* SYM: the membership rule on ids, EQ / NE only */
                const ray_col_src_t* ss = expr->regs[src_reg].src;
                if ((ms >> 16) == ((me - 1) >> 16))
                    d = zone_sym_dir_decision(ss, ms >> 16, cmp, cval);
                if (d == ZT_MIXED && ms / RAY_ENC_VEC == (me - 1) / RAY_ENC_VEC)
                    d = zone_sym_vec_decision(ss, ms / RAY_ENC_VEC, cmp, cval);
            } else if (src_reg >= 0 && expr->regs[src_reg].enc) {
                /* generation 2: the directory's chunk of 64K rows, then the
                 * descriptor of the vector the morsel lies in */
                if (zone_dir_type(expr->regs[src_reg].col_type) && (ms >> 16) == ((me - 1) >> 16))
                    d = zone_dir_decision(expr->regs[src_reg].src, ms >> 16, cmp, cval);
                if (d == ZT_MIXED && zone_dir_type(expr->regs[src_reg].col_type) &&
                    ms / RAY_ENC_VEC == (me - 1) / RAY_ENC_VEC)
                    d = zone_vec_decision(expr->regs[src_reg].src, ms / RAY_ENC_VEC, cmp, cval);
            } else {
                const ray_index_t* ix = zone_fresh_index(col);
                if (ix) {
                    uint8_t log2 = ix->u.chunk_zone.chunk_log2;
                    int64_t s_ch = ms >> log2, e_ch = (me - 1) >> log2;
                    if (s_ch == e_ch && (uint32_t)s_ch < ix->u.chunk_zone.n_chunks)
                        d = zone_cmp_decision(ix, s_ch, cmp, cval);
                }
            }
            tri[in->dst] = d;
        } else if (op == OP_AND && in->src2 != 0xFF) {
            tri[in->dst] = zt_and(tri[in->src1], tri[in->src2]);
        } else if (op == OP_OR && in->src2 != 0xFF) {
            tri[in->dst] = zt_or(tri[in->src1], tri[in->src2]);
        } else {
            tri[in->dst] = ZT_MIXED;            /* unanalyzable op */
        }
    }
    int res = tri[expr->out_reg];
    return (res == 0 || res == 1) ? res : -1;
}

/* ── Encoded leaves of a fused BOOL program ──────────────────────────────
 *
 * A comparison of an encoded single-file scan register with a constant of
 * the same lane type is a leaf: per morsel (one vector) it is answered on
 * the vector's view (store/enceval.h: CONST one test, RLE one per run,
 * FOR_BP on the packed residuals, DICT a code interval) with the null mask,
 * and its register is never decoded unless some non-leaf instruction reads
 * it as a value, or the vector has no view.  An integer column against a
 * float constant is not a leaf (the F64 lanes compare in double: no
 * constant is narrowed), nor is an ordered compare on SYM (#738). */

/* The lane value the register load gives a null row: the canonical
 * sentinel for a nullable register, else the raw in-band sentinel widened
 * (expr_load_i64 without has_nulls).  F64 lanes: NaN either way. */
static int64_t leaf_null_lane_i64(int8_t ct, bool nullable) {
    if (nullable) return NULL_I64;
    switch (ct) {
    case RAY_I32: case RAY_DATE: case RAY_TIME: return (int64_t)NULL_I32;
    case RAY_I16:                               return (int64_t)NULL_I16;
    default:                                    return NULL_I64;
    }
}

/* One-lane null_result of a leaf: run the leaf's own kernel, through the
 * morsel evaluator, on one row whose scan lane holds a null row's value
 * against the constant (a three-register program of two constants). */
static uint8_t leaf_null_result(const ray_expr_t* expr, const expr_ins_t* in, uint8_t scan_reg) {
    uint8_t other = in->src1 == scan_reg ? in->src2 : in->src1;
    ray_expr_t one;
    memset(&one, 0, sizeof one);
    one.n_regs = 3; one.n_ins = 1; one.n_scratch = 1; one.out_reg = 2; one.out_type = RAY_BOOL;
    one.regs[0].kind = REG_CONST; one.regs[0].type = expr->regs[scan_reg].type;   /* RAY_I64 or RAY_F64 lanes */
    one.regs[0].const_i64 = leaf_null_lane_i64(expr->regs[scan_reg].col_type, expr->regs[scan_reg].nullable);
    one.regs[0].const_f64 = NULL_F64;
    one.regs[1].kind = REG_CONST; one.regs[1].type = expr->regs[other].type;
    one.regs[1].const_i64 = expr->regs[other].const_i64; one.regs[1].const_f64 = expr->regs[other].const_f64;
    one.regs[2].kind = REG_SCRATCH; one.regs[2].type = RAY_BOOL;
    one.ins[0] = (expr_ins_t){ .opcode = in->opcode, .dst = 2, .src1 = in->src1 == scan_reg ? 0 : 1,
                               .src2 = in->src1 == scan_reg ? 1 : 0, .null_aware = in->null_aware };
    int64_t lanes[3] = { 0, 0, 0 };
    void* sc[3] = { &lanes[0], &lanes[1], &lanes[2] };
    ray_t* err = NULL;
    const uint8_t* out = (const uint8_t*)expr_eval_morsel(&one, NULL, NULL, sc, NULL, 0, 1, &err);
    if (err) ray_error_free(err);                   /* constants only: no read */
    return out ? out[0] : 0;
}

/* Can encoded scan register r against a constant of its own lane type be
 * a leaf?  I64 lanes over an integer, temporal or SYM column (SYM under
 * EQ / NE only), F64 lanes over an F32 / F64 column. */
static bool leaf_reg_ok(const ray_expr_t* expr, uint8_t r, uint16_t op) {
    int8_t ct = expr->regs[r].col_type;
    if (expr->regs[r].type == RAY_F64) return zone_f64_type(ct);
    if (expr->regs[r].type != RAY_I64) return false;
    if (ct == RAY_SYM) return op == OP_EQ || op == OP_NE;    /* never order ids (#738) */
    return zone_dir_type(ct);
}

/* The plan of an expression, or NULL when no register is encoded (a
 * generation-0 program: nothing to plan). */
static const expr_enc_plan_t* expr_enc_plan_build(const ray_expr_t* expr, expr_enc_plan_t* p) {
    bool any = false;
    for (uint8_t r = 0; r < expr->n_regs; r++) any |= expr->regs[r].kind == REG_SCAN && expr->regs[r].enc;
    if (!any) return NULL;
    memset(p, 0, sizeof *p);
    memset(p->leaf_of_ins, -1, sizeof p->leaf_of_ins);
    for (uint8_t r = 0; r < expr->n_regs; r++)
        p->load_reg[r] = !(expr->regs[r].kind == REG_SCAN && expr->regs[r].enc);
    if (expr->out_type != RAY_BOOL) {
        for (uint8_t r = 0; r < expr->n_regs; r++) p->load_reg[r] = true;
        return p;
    }
    for (uint8_t i = 0; i < expr->n_ins; i++) {
        const expr_ins_t* in = &expr->ins[i];
        uint8_t a = in->src1, b = in->src2;
        bool ea = expr->regs[a].kind == REG_SCAN && expr->regs[a].enc;
        bool eb = b != 0xFF && expr->regs[b].kind == REG_SCAN && expr->regs[b].enc;
        int sreg = -1, creg = -1;
        if (in->opcode >= OP_EQ && in->opcode <= OP_GE && b != 0xFF) {
            if (ea && expr->regs[b].kind == REG_CONST && expr->regs[b].type == expr->regs[a].type) { sreg = a; creg = b; }
            else if (eb && expr->regs[a].kind == REG_CONST && expr->regs[a].type == expr->regs[b].type) { sreg = b; creg = a; }
        }
        uint16_t op = sreg == a ? in->opcode : zone_swap_op(in->opcode);
        if (sreg >= 0 && !leaf_reg_ok(expr, (uint8_t)sreg, op)) sreg = -1;
        if (sreg >= 0) {
            expr_enc_leaf_t* l = &p->leaf[p->n_leaves];
            l->ins = i; l->reg = (uint8_t)sreg; l->op = op;
            l->is_f64 = expr->regs[sreg].type == RAY_F64;
            l->ci = expr->regs[creg].const_i64; l->cf = expr->regs[creg].const_f64;
            l->null_result = leaf_null_result(expr, in, (uint8_t)sreg);
            p->leaf_of_ins[i] = (int8_t)p->n_leaves++;
        } else {
            if (ea) p->load_reg[a] = true;                 /* read as a value */
            if (eb) p->load_reg[b] = true;
        }
    }
    return p;
}

/* Leaf instruction i over morsel [ms, ms + n) (one vector:
 * RAY_MORSEL_ELEMS == RAY_ENC_VEC), on the vector's view: 1 answered into
 * the instruction's register (a CONST decision, or the encoded evaluator
 * with the null mask), 0 no view or no evaluator (the caller loads the
 * register and runs the kernel), -1 an owned *err (the view's validation,
 * as the decode would report it). */
_Static_assert(RAY_MORSEL_ELEMS == RAY_ENC_VEC, "a fused morsel is one vector");
static int expr_leaf_on_view(const ray_expr_t* expr, const expr_enc_plan_t* p, uint8_t i,
                             ray_enc_vview_t* vbuf, void** scratch, void** rptrs,
                             int64_t ms, int64_t n, ray_t** err) {
    const expr_ins_t* in = &expr->ins[i];
    const expr_enc_leaf_t* l = &p->leaf[p->leaf_of_ins[i]];
    if (ms % RAY_ENC_VEC) return 0;
    int vr = ray_col_src_vview(expr->regs[l->reg].src, ms / RAY_ENC_VEC, vbuf, err);
    if (vr <= 0) return vr;
    if (n != vbuf->n) return 0;
    uint8_t* out = (uint8_t*)scratch[in->dst];
    int cd = l->is_f64 ? ray_enc_const_decision_f64(vbuf, l->op, l->cf, l->null_result)
                       : ray_enc_const_decision(vbuf, l->op, l->ci, l->null_result);
    if (cd >= 0) memset(out, cd, (size_t)n);
    else if (!(l->is_f64 ? ray_enc_eval_cmp_f64(vbuf, l->op, l->cf, l->null_result, out)
                         : ray_enc_eval_cmp(vbuf, l->op, l->ci, l->null_result, out))) return 0;
    rptrs[in->dst] = out;
    return 1;
}

static _Atomic(int64_t) g_expr_leaf_runs;       /* test hook */
int64_t ray_expr_test_leaf_runs(void) { return atomic_load_explicit(&g_expr_leaf_runs, memory_order_relaxed); }

/* A program that is one leaf: its only instruction is the leaf and its
 * output (a selection is the leaf's answer itself). */
static bool expr_single_leaf(const ray_expr_t* expr, const expr_enc_plan_t* p) {
    return p && p->n_leaves == 1 && expr->n_ins == 1 && p->leaf_of_ins[0] == 0 &&
           expr->ins[0].dst == expr->out_reg;
}

/* A single-leaf program's selection segment for morsel [ms, ms + n) (one
 * vector), emitted from the vector's view: a CONST decision as one
 * uniform segment, an RLE view without bitmap nulls from its runs
 * (ray_enc_eval_cmp_runs: no per-row bools to scan), any other view
 * through the encoded evaluator's bools (out, a morsel buffer).  The
 * segment is the one rowsel_emit_segment makes of expr_leaf_on_view's
 * bools.  1 emitted, 0 no view or no evaluator (the caller's morsel
 * evaluation, nothing emitted), -1 an owned *err. */
static int expr_leaf_emit(const ray_expr_t* expr, const expr_enc_plan_t* p, ray_enc_vview_t* vbuf,
                          rowsel_builder_t* sb, uint32_t lseg, uint8_t* out, int64_t ms, int64_t n,
                          ray_t** err) {
    const expr_enc_leaf_t* l = &p->leaf[0];
    if (ms % RAY_ENC_VEC) return 0;
    int vr = ray_col_src_vview(expr->regs[l->reg].src, ms / RAY_ENC_VEC, vbuf, err);
    if (vr <= 0) return vr;
    if (n != vbuf->n) return 0;
    int cd = l->is_f64 ? ray_enc_const_decision_f64(vbuf, l->op, l->cf, l->null_result)
                       : ray_enc_const_decision(vbuf, l->op, l->ci, l->null_result);
    if (cd >= 0) { rowsel_emit_uniform(sb, lseg, (uint8_t)cd, n); return 1; }
    uint8_t pass[RAY_ENC_VEC];
    if (l->is_f64 ? ray_enc_eval_cmp_runs_f64(vbuf, l->op, l->cf, pass)
                  : ray_enc_eval_cmp_runs(vbuf, l->op, l->ci, pass)) {
        rowsel_emit_runs(sb, lseg, vbuf->run_ends.h, pass, vbuf->n_runs, n);
        atomic_fetch_add_explicit(&g_expr_leaf_runs, 1, memory_order_relaxed);
        return 1;
    }
    if (!(l->is_f64 ? ray_enc_eval_cmp_f64(vbuf, l->op, l->cf, l->null_result, out)
                    : ray_enc_eval_cmp(vbuf, l->op, l->ci, l->null_result, out))) return 0;
    rowsel_emit_segment(sb, lseg, out, n);
    return 1;
}

/* Context for parallel full-vector expression evaluation.
 *
 * Two output modes:
 *   - Normal (sel_builders == NULL): each morsel's result is memcpy'd into
 *     out_data at its absolute offset (full materialized output vec).
 *   - Fused selection (sel_builders != NULL): out_type is RAY_BOOL and each
 *     morsel's bools are streamed via rowsel_emit_segment into THIS task's
 *     builder instead of a BOOL vec.  See exec_pred_to_selection.  Task
 *     boundaries are morsel/grain aligned, so the builder for an invocation
 *     is sel_builders[start / TASK_GRAIN] and the invocation's first global
 *     segment is start / RAY_MORSEL_ELEMS (subtracted to get builder-local
 *     seg indices). */
typedef struct {
    const ray_expr_t* expr;
    void*  out_data;
    atomic_bool* int_null;             /* shared only for generated-only integer results */
    int8_t out_type;
    rowsel_builder_t* sel_builders;    /* NULL = normal bool/vec output */
    uint32_t          n_sel_builders;  /* slot count (fused mode only)  */
    ray_scan_fail_t*  fail;            /* range-read failures, keyed by task start */
    int64_t           key_base;        /* added to every failure key: a parted
                                        * segment's first row, so keys are global */
    const expr_enc_plan_t* plan;       /* encoded leaves (NULL or none: every
                                        * register is loaded, generation 0's loop) */
} expr_full_ctx_t;

static _Atomic(int64_t) g_expr_zone_skips;      /* test hook */
int64_t ray_expr_test_zone_skips(void) { return atomic_load_explicit(&g_expr_zone_skips, memory_order_relaxed); }

static void expr_full_block(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    expr_full_ctx_t* c = (expr_full_ctx_t*)ctx;
    const ray_expr_t* expr = c->expr;
    uint8_t esz = ray_elem_size(c->out_type);
    /* a lower task already failed: this one cannot change the answer (the
     * coordinator discards the output; a skipped selection builder stays
     * all-NONE) */
    int64_t key = c->key_base + start;
    if (ray_scan_fail_skip(c->fail, key)) return;

    /* Per-worker scratch buffers (heap-allocated via arena, morsel-sized) */
    ray_t* scratch_hdr = NULL;
    /* one morsel buffer per register the expression uses */
    char* scratch_mem = (char*)scratch_alloc(&scratch_hdr,
                            (size_t)(expr->n_regs ? expr->n_regs : 1) * EXPR_MORSEL * 8);
    if (!scratch_mem) { ray_scan_fail_note(c->fail, key, ray_error("oom", "fused expression scratch")); return; }
    void* scratch[EXPR_MAX_REGS];
    for (uint8_t r = 0; r < expr->n_regs; r++)
        scratch[r] = scratch_mem + (size_t)r * EXPR_MORSEL * 8;
    /* range scratch, one per register index, only when a register is
     * read by range */
    ray_col_scratch_t rsc_arr[EXPR_MAX_REGS];
    ray_col_scratch_t* rsc = NULL;
    for (uint8_t r = 0; r < expr->n_regs; r++)
        if (expr->regs[r].kind == REG_SCAN && expr->regs[r].enc) { rsc = rsc_arr; break; }
    if (rsc) for (uint8_t r = 0; r < expr->n_regs; r++) ray_col_scratch_init(&rsc[r]);
    bool failed = false;

    /* Chunk-zone skip is only possible for a BOOL predicate over a zone-
     * indexed column; compute the gate once, not per morsel. */
    bool found_null = false;
    bool zone = expr_zone_eligible(expr);
    int64_t skips = 0;
    /* encoded leaves: one vector view on this task's stack (never the heap) */
    const expr_enc_plan_t* plan = c->plan && c->plan->n_leaves ? c->plan : NULL;
    ray_enc_vview_t vbuf;
    const bool leaf1 = expr_single_leaf(expr, plan);

    /* Fused selection-output mode: resolve this task's builder + its first
     * global segment once.  Task boundaries are morsel-aligned because
     * TASK_GRAIN is a whole multiple of RAY_MORSEL_ELEMS (the serial path
     * passes start=0,end=nrows → slot 0). */
    rowsel_builder_t* sb = NULL;
    uint32_t local_base_seg = 0;
    if (c->sel_builders) {
        const int64_t grain = (int64_t)RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS;
        _Static_assert((RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS) % RAY_MORSEL_ELEMS == 0,
                       "TASK_GRAIN must be a whole number of morsels");
        assert(start % grain == 0 &&
               "fused-sel: task start not grain/morsel aligned");
        uint32_t slot = (uint32_t)(start / grain);
        assert(slot < c->n_sel_builders && "fused-sel: builder slot OOB");
        sb = &c->sel_builders[slot];
        local_base_seg = (uint32_t)(start / RAY_MORSEL_ELEMS);
    }

    for (int64_t ms = start; ms < end; ms += EXPR_MORSEL) {
        int64_t me = (ms + EXPR_MORSEL < end) ? ms + EXPR_MORSEL : end;
        if (zone) {
            int d = expr_zone_decide(expr, ms, me);
            if (d >= 0) {  /* whole morsel decided from extrema — skip the read */
                skips++;
                if (sb) {
                    /* Emit a uniform ALL (d=1) / NONE (d=0) segment: memset a
                     * scratch bool buffer (unused on this branch — no eval ran)
                     * to d and let rowsel_emit_segment classify it. */
                    uint32_t lseg = (uint32_t)(ms / RAY_MORSEL_ELEMS) - local_base_seg;
                    memset(scratch[0], d, (size_t)(me - ms));
                    rowsel_emit_segment(sb, lseg, (const uint8_t*)scratch[0], me - ms);
                } else {
                    memset((char*)c->out_data + ms * esz, d, (size_t)(me - ms) * esz);
                }
                continue;
            }
        }
        if (sb && leaf1 && !failed) {
            ray_t* err = NULL;
            uint32_t lseg = (uint32_t)(ms / RAY_MORSEL_ELEMS) - local_base_seg;
            int lr = expr_leaf_emit(expr, plan, &vbuf, sb, lseg, (uint8_t*)scratch[0], ms, me - ms, &err);
            if (lr > 0) continue;
            if (lr < 0) { ray_scan_fail_note(c->fail, key, err); failed = true; }
        }
        void* result = NULL;
        if (!failed) {
            ray_t* err = NULL;
            result = expr_eval_morsel(expr, plan, plan ? &vbuf : NULL, scratch, rsc, ms, me, &err);
            if (err) { ray_scan_fail_note(c->fail, key, err); failed = true; result = NULL; }
        }
        if (sb) {
            /* Selection mode: emit this morsel's bools (or, on the rare
             * eval-NULL internal error, a none-pass segment so the builder's
             * strictly-ascending segment sequence stays gap-free). */
            uint32_t lseg = (uint32_t)(ms / RAY_MORSEL_ELEMS) - local_base_seg;
            if (!result) { memset(scratch[0], 0, (size_t)(me - ms)); result = scratch[0]; }
            rowsel_emit_segment(sb, lseg, (const uint8_t*)result, me - ms);
        } else if (result) {
            /* Combine copy and detection while the final register is hot. */
            if (c->int_null && !found_null) {
#define COPY_AND_FLAG(T, S) do {                         \
                    const T* src = result;                            \
                    T* dst = (T*)c->out_data + ms;                    \
                    for (int64_t j = 0; j < me - ms; j++) {           \
                        dst[j] = src[j];                              \
                        found_null |= src[j] == (S);                  \
                    }                                                 \
                } while (0)
                if (c->out_type == RAY_I16) COPY_AND_FLAG(int16_t, NULL_I16);
                else if (c->out_type == RAY_I32) COPY_AND_FLAG(int32_t, NULL_I32);
                else COPY_AND_FLAG(int64_t, NULL_I64);
#undef COPY_AND_FLAG
            } else
                memcpy((char*)c->out_data + ms * esz, result, (size_t)(me - ms) * esz);
        }
    }
    if (rsc) for (uint8_t r = 0; r < expr->n_regs; r++) ray_col_scratch_free(&rsc[r]);
    scratch_free(scratch_hdr);
    if (found_null) atomic_store_explicit(c->int_null, true, memory_order_relaxed);
    if (skips) atomic_fetch_add_explicit(&g_expr_zone_skips, skips, memory_order_relaxed);
}

/* A dispatched task of expr_eval_full: in fused selection mode one rowsel
 * builder per TASK_GRAIN block (see pred_sel_worker: a clamped dispatch
 * hands out tasks of several blocks). */
static void expr_full_fn(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    const expr_full_ctx_t* c = (const expr_full_ctx_t*)ctx;
    const int64_t grain = (int64_t)RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS;
    if (!c->sel_builders || c->n_sel_builders <= 1 || end - start <= grain) {
        expr_full_block(ctx, worker_id, start, end);
        return;
    }
    for (int64_t b = start; b < end; b += grain)
        expr_full_block(ctx, worker_id, b, b + grain < end ? b + grain : end);
}

/* Post-pass for the fused unary path: |INT64_MIN| and -INT64_MIN don't fit in
 * i64 (signed-overflow; by convention this surfaces as typed null).  The
 * element-wise loop uses unsigned wrap, so any overflow position lands as
 * INT64_MIN in data.  Since INT64_MIN IS the canonical NULL_I64 sentinel,
 * the payload is already correct — we just flip HAS_NULLS via
 * ray_vec_set_null.  Caller must invoke single-threaded (after pool
 * dispatch joins). */
static void mark_i64_overflow_as_null(ray_t* result, int64_t off, int64_t len) {
    int64_t* d = (int64_t*)ray_data(result) + off;
    for (int64_t i = 0; i < len; i++) {
        if (RAY_UNLIKELY(d[i] == NULL_I64)) {
            ray_vec_set_null(result, off + i, true);
        }
    }
}

static bool expr_track_int_null(const ray_expr_t* expr) {
    uint8_t o = expr->out_reg;
    return (expr->out_type == RAY_I64 || expr->out_type == RAY_I32 || expr->out_type == RAY_I16)
           && expr->regs[o].nullable && !expr->regs[o].null_src;
}

/* HAS_NULLS on a fused output.  A register whose nullability traces to a
 * nullable column gets the conservative attr — REQUIRED, not cosmetic:
 * group.c feeds this vec to aggregates whose check-free fast path is gated
 * on the attr; a missing attr with sentinel lanes = wrong aggregates.  A
 * register that is nullable only because some instruction in the program
 * can produce a sentinel (x/0, overflow -> Inf, sqrt(<0), |INT64_MIN|, ...)
 * is scanned instead, so a pure-finite result keeps HAS_NULLS unset —
 * critical because this output is often an input to the NEXT op /
 * aggregate, and a spurious HAS_NULLS would force that consumer onto the
 * slow null-aware path (measured: conservative flagging regressed chained
 * float kernels catastrophically by poisoning inputs). Integer workers check the
 * final register during the output copy; the coordinator sets the attribute
 * once after join. Other generated types keep their post-join scan. */
static void expr_flag_output_nulls(const ray_expr_t* expr, ray_t* out, int64_t nrows,
                                   const atomic_bool* int_null) {
    uint8_t o = expr->out_reg;
    if (!expr->regs[o].nullable) return;
    if (expr->regs[o].null_src) { out->attrs |= RAY_ATTR_HAS_NULLS; return; }
    if (expr_track_int_null(expr)) {
        if (atomic_load_explicit(int_null, memory_order_relaxed)) out->attrs |= RAY_ATTR_HAS_NULLS;
    } else if (expr->out_type == RAY_TIMESTAMP)
        mark_i64_overflow_as_null(out, 0, nrows);
    else if (expr->out_type == RAY_F64) mark_f64_nonfinite_as_null(out, 0, nrows);
    else if (expr->out_type == RAY_DATE || expr->out_type == RAY_TIME) {
        const int32_t* d = ray_data(out);
        for (int64_t i = 0; i < nrows; i++) {
            if (d[i] == NULL_I32) { out->attrs |= RAY_ATTR_HAS_NULLS; break; }
        }
    }
}

/* Test hook: the parted evaluator runs every segment instead of stopping
 * at the first failing one, so the global failure keys alone must pick the
 * lowest failure. */
static bool g_expr_test_parted_all_segs;
void ray_expr_test_parted_all_segments(bool on) { g_expr_test_parted_all_segs = on; }

/* Segment s of a parted register's object: a plain segment vector, a
 * RAY_ENCCOL (generation 2 or synthetic), or NULL for a missing segment. */
static ray_t* expr_seg(ray_t* parted_col, int64_t s) {
    if (parted_col->type == RAY_ENCCOL) return ray_enccol_seg(parted_col, s);
    return ((ray_t**)ray_data(parted_col))[s];     /* not-a-table: a parted wrapper */
}
static int64_t expr_nsegs(ray_t* parted_col) {
    return parted_col->type == RAY_ENCCOL ? ray_enccol_of(parted_col)->wrapper->len : parted_col->len;
}

/* Evaluate compiled expression over parted (segmented) columns.
 * Iterates segments as outer loop, rebinds every parted register to the
 * segment, then dispatches the existing morsel evaluator per segment.  A
 * plain segment (or an encoded one whose materialization is published) is
 * read in place; an encoded segment (generation 2, or the synthetic null
 * segment of a ragged partition) is bound as its own source and read by
 * range, never materialized.  Failure keys are global rows (the segment's
 * first row plus the task start), so the lowest failure in row order is
 * the answer; segments run in order, and the first failing one or a
 * cancel ends the loop (a cancel is answered by ray_scan_fail_finish). */
static ray_t* expr_eval_full_parted(const ray_expr_t* expr, int64_t nrows) {
    ray_t* out = ray_vec_new(expr->out_type, nrows);
    if (!out || RAY_IS_ERR(out)) {
        return out;
    }
    out->len = nrows;

    /* Find first parted register to get segment structure */
    ray_t* ref_parted = NULL;
    for (uint8_t r = 0; r < expr->n_regs; r++) {
        if (expr->regs[r].is_parted) {
            ref_parted = expr->regs[r].parted_col;
            break;
        }
    }
    if (!ref_parted) { ray_release(out); return ray_error("nyi", "parted expression: no parted column to evaluate over"); }

    int64_t n_segs = expr_nsegs(ref_parted);
    uint8_t esz = ray_elem_size(expr->out_type);
    atomic_bool int_null = false;   /* sticky across all segments */
    ray_pool_t* pool = ray_pool_get();
    int64_t global_off = 0;
    ray_scan_fail_t fail; ray_scan_fail_init(&fail);
    bool dispatched = false;

    for (int64_t s = 0; s < n_segs; s++) {
        /* Determine segment length from any non-NULL parted register */
        int64_t seg_len = 0;
        for (uint8_t r = 0; r < expr->n_regs; r++) {
            if (expr->regs[r].is_parted) {
                ray_t* seg = expr_seg(expr->regs[r].parted_col, s);
                if (seg) { seg_len = ray_table_col_nrows(seg); break; }
            }
        }
        if (seg_len <= 0) continue;

        /* Stack-copy expr, rebind parted registers to this segment */
        ray_expr_t seg_expr = *expr;
        seg_expr.sel_off = global_off;   /* rows of segment s start there */
        ray_col_src_t seg_src[EXPR_MAX_REGS];     /* bound in place, released below */
        uint8_t n_seg_src = 0;
        bool seg_ok = true;
        for (uint8_t r = 0; r < seg_expr.n_regs; r++) {
            if (!seg_expr.regs[r].is_parted) continue;
            ray_t* seg = expr_seg(seg_expr.regs[r].parted_col, s);
            if (!seg) { seg_ok = false; break; }
            /* every register reads the same rows: a segment of another
             * length is a malformed table, never clipped */
            int64_t rl = ray_table_col_nrows(seg);
            if (rl != seg_len) {
                ray_scan_fail_note(&fail, global_off,
                                   ray_error("length", "parted expression: segment %lld has %lld rows, expected %lld",
                                             (long long)s, (long long)rl, (long long)seg_len));
                seg_ok = false; break;
            }
            ray_t* segp = seg;
            if (seg->type == RAY_ENCCOL) {
                ray_t* pk = ray_enccol_decoded_peek(seg);   /* published: read it in place */
                if (pk) segp = pk;
            }
            seg_expr.regs[r].is_parted = false;
            if (segp->type == RAY_ENCCOL) {
                ray_t* be = ray_col_src_bind(seg, &seg_src[n_seg_src]);
                if (be) { ray_scan_fail_note(&fail, global_off, be); seg_ok = false; break; }
                seg_expr.regs[r].src = &seg_src[n_seg_src++];
                seg_expr.regs[r].enc = true;
                seg_expr.regs[r].data = NULL;
                seg_expr.regs[r].col_attrs = seg_expr.regs[r].src->attrs;
                ray_col_src_advise(seg_expr.regs[r].src, 0, seg_len);
            } else {
                seg_expr.regs[r].enc = false;
                seg_expr.regs[r].data = ray_data(segp);
                /* SYM index width is PER SEGMENT (partitions saved at
                 * different vocabulary sizes legitimately differ) — the
                 * compile-time reg carries no width for parted scans. */
                seg_expr.regs[r].col_attrs = segp->attrs;
            }
        }
        if (seg_ok) {
            /* the segment's leaves: its registers are encoded only after
             * the rebinding, and read this segment's own descriptors */
            expr_enc_plan_t plan;
            expr_full_ctx_t ctx = {
                .expr = &seg_expr,
                .int_null = expr_track_int_null(expr) ? &int_null : NULL,
                .out_data = (char*)ray_data(out) + global_off * esz,
                .out_type = expr->out_type,
                .fail = &fail,
                .key_base = global_off,
                .plan = expr_enc_plan_build(&seg_expr, &plan),
            };
            if (pool && seg_len >= RAY_PARALLEL_THRESHOLD) {
                ray_pool_dispatch(pool, expr_full_fn, &ctx, seg_len);
                dispatched = true;
            } else
                expr_full_fn(&ctx, 0, 0, seg_len);
        } else if (!ray_scan_failed(&fail)) {
            memset((char*)ray_data(out) + global_off * esz, 0,
                   (size_t)seg_len * esz);
        }
        for (uint8_t i = 0; i < n_seg_src; i++) ray_col_src_release(&seg_src[i]);
        global_off += seg_len;
        /* the lowest failing segment ends the loop; so does a cancel, which
         * a later inline segment's failure could otherwise overtake */
        if (ray_scan_failed(&fail) && !g_expr_test_parted_all_segs) break;
        if (ray_interrupted() || (pool && atomic_load_explicit(&pool->cancelled, memory_order_acquire)))
            break;
    }
    ray_t* ferr = ray_scan_fail_finish(&fail, dispatched ? pool : NULL);
    if (ferr) { ray_release(out); return ferr; }
    expr_flag_output_nulls(expr, out, nrows, &int_null);
    return out;
}

/* The stack an expression evaluation takes below its coordinator
 * (expr_eval_full, exec_pred_to_selection, exec_pred_refine_selection) when
 * this thread runs a task itself: expr_full_block's or expr_refine_fn's
 * frame (24 KB, most of it the encoded view, which stays on the stack), the
 * morsel evaluator and a range read under it, and the limit error.  The
 * deepest measured on x86-64 from the coordinator's caller (its own frame,
 * 7 to 8 KB, included), stored columns included: 25 KB clang, 34 KB gcc
 * (#3496).  Checked once per call, on the calling thread before any task
 * is dispatched: a check in a task would answer or refuse by whether this
 * thread took one. */
#if defined(RAY_STACK_SANITIZED) || !defined(__OPTIMIZE__)
enum { EXPR_FULL_ROOM = 64 << 10 };
#elif defined(__clang__)
enum { EXPR_FULL_ROOM = 28 << 10 };
#else
enum { EXPR_FULL_ROOM = 30 << 10 };
#endif
static inline bool expr_room_short(void) {
    return RAY_UNLIKELY(!ray_stack_ample()) && !ray_stack_has(EXPR_FULL_ROOM);
}
static __attribute__((noinline, cold)) ray_t* expr_room_error(void) {
    return ray_error("limit", "expression: too little of this thread's stack is left to evaluate it");
}

/* Evaluate compiled expression into a full-length output vector.
 * Replaces exec_node() for expression subtrees — no intermediate vectors. */
ray_t* expr_eval_full(const ray_expr_t* expr, int64_t nrows) {
    if (expr_room_short()) return expr_room_error();
    if (expr->has_parted)
        return expr_eval_full_parted(expr, nrows);

    ray_t* out = ray_vec_new(expr->out_type, nrows);
    if (!out || RAY_IS_ERR(out)) return out;
    out->len = nrows;

    atomic_bool int_null = false;
    ray_scan_fail_t fail; ray_scan_fail_init(&fail);
    expr_enc_plan_t plan;
    expr_full_ctx_t ctx = {
        .int_null = expr_track_int_null(expr) ? &int_null : NULL,
        .expr = expr, .out_data = ray_data(out), .out_type = expr->out_type, .fail = &fail,
        .plan = expr_enc_plan_build(expr, &plan),
    };
    for (uint8_t r = 0; r < expr->n_regs; r++)
        if (expr->regs[r].kind == REG_SCAN && expr->regs[r].enc)
            ray_col_src_advise(expr->regs[r].src, 0, nrows);

    ray_pool_t* pool = ray_pool_get();
    bool par = pool && nrows >= RAY_PARALLEL_THRESHOLD;
    if (par)
        ray_pool_dispatch(pool, expr_full_fn, &ctx, nrows);
    else
        expr_full_fn(&ctx, 0, 0, nrows);

    ray_t* ferr = ray_scan_fail_finish(&fail, par ? pool : NULL);
    if (ferr) { ray_release(out); return ferr; }
    expr_flag_output_nulls(expr, out, nrows, &int_null);
    return out;
}

/* Run the morsel evaluator of a BOOL program over [start, end) (at most
 * EXPR_MORSEL rows, any alignment) into out[0 .. end - start). */
void ray_expr_test_eval_range(const ray_expr_t* expr, int64_t start, int64_t end,
                              uint8_t* out, ray_t** err) {
    *err = NULL;
    ray_t* hdr = NULL;
    char* mem = (char*)scratch_alloc(&hdr, (size_t)(expr->n_regs ? expr->n_regs : 1) * EXPR_MORSEL * 8);
    if (!mem) { *err = ray_error("oom", NULL); return; }
    void* scratch[EXPR_MAX_REGS];
    ray_col_scratch_t rsc[EXPR_MAX_REGS];
    for (uint8_t r = 0; r < expr->n_regs; r++) { scratch[r] = mem + (size_t)r * EXPR_MORSEL * 8; ray_col_scratch_init(&rsc[r]); }
    void* res = expr_eval_morsel(expr, NULL, NULL, scratch, rsc, start, end, err);
    if (res && !*err) memcpy(out, res, (size_t)(end - start));
    for (uint8_t r = 0; r < expr->n_regs; r++) ray_col_scratch_free(&rsc[r]);
    scratch_free(hdr);
}

/* ============================================================================
 * Fused predicate → row selection
 *
 * Instead of materializing a whole-table BOOL vec (expr_eval_full) and then
 * scanning it with ray_rowsel_from_pred, stream each morsel's bools directly
 * into per-task rowsel builders and stitch them into a single selection.
 * Saves the BOOL allocation + the second full pass.  Strictly additive:
 * unsupported shapes return to the existing path.
 *
 * The per-task-builder scaffolding (allocate one builder per dispatched
 * grain task, dispatch a worker that streams each morsel's bools via
 * rowsel_emit_segment, stitch + apply the all-pass→NULL convention) is shared
 * by two producers: the expr-tree path (expr_full_fn, selection mode) and the
 * standalone predicate kernels (pred_sel_drive, used by exec_in_to_selection).
 * pred_sel_builders_alloc / _finish factor that scaffolding so both producers
 * stay byte-identical to ray_rowsel_from_pred over the same bools.
 * ============================================================================ */

/* Allocate + init one rowsel builder per dispatched grain task (parallel) or a
 * single builder over all segments (serial).  ray_pool_dispatch carves task i
 * as [i*grain, min((i+1)*grain, nrows)); grain is morsel-aligned so each task
 * owns a contiguous run of whole segments; tasks past the ring run in further
 * rounds of the same grain, so one builder per task holds for any table.  On
 * return *parallel and *n_builders describe the dispatch geometry.  Returns
 * NULL on OOM — caller falls back to the bool path. */
static rowsel_builder_t* pred_sel_builders_alloc(int64_t nrows, ray_pool_t* pool,
                                                 bool* parallel,
                                                 uint32_t* n_builders_out) {
    const int64_t grain  = (int64_t)RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS;
    int64_t       n_segs = (nrows + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS;
    bool          par    = (pool && nrows >= RAY_PARALLEL_THRESHOLD);

    uint32_t n_builders = par ? (uint32_t)((nrows + grain - 1) / grain) : 1u;

    rowsel_builder_t* builders =
        (rowsel_builder_t*)ray_alloc_raw((size_t)n_builders * sizeof(rowsel_builder_t));
    if (!builders) return NULL;

    /* no allocation here (a large table has thousands): each builder's
     * arrays are allocated by its task, at its first kept row */
    rowsel_builders_init(builders, n_builders, n_segs, par ? (uint32_t)RAY_DISPATCH_MORSELS : 0);

    *parallel       = par;
    *n_builders_out = n_builders;
    return builders;
}

/* Stitch builders (global segment order = slot order) into one rowsel block,
 * free the builder array, and apply the all-pass→NULL convention (a selection
 * that keeps every row is "no selection", matching ray_rowsel_from_pred and
 * g->selection == NULL).  Returns NULL+*all_pass=1 for all-pass, NULL+*all_pass
 * unchanged on OOM, else the block. */
static ray_t* pred_sel_builders_finish(rowsel_builder_t* builders,
                                       uint32_t n_builders, int64_t nrows,
                                       bool* all_pass) {
    ray_t* block = rowsel_builder_finish(builders, n_builders, nrows);
    ray_free_raw(builders);
    if (!block) return NULL;  /* OOM — caller falls back to the bool path */

    ray_rowsel_t* m = ray_rowsel_meta(block);
    if (m->total_pass == nrows) {
        ray_rowsel_release(block);
        *all_pass = true;
        return NULL;
    }
    return block;
}

/* Generic selection-output driver for standalone predicate kernels.  Each
 * morsel [ms, me) is filled into a morsel-local bool scratch by `fill` (which
 * runs the kernel's element logic over global rows [ms, me)) then streamed via
 * rowsel_emit_segment — the same per-task-builder model as expr_full_fn's
 * selection mode, only the per-morsel COMPUTE differs.  Returns the same
 * tri-state as exec_pred_to_selection. */
typedef struct {
    pred_sel_fill_fn  fill;
    void*             fill_ctx;
    rowsel_builder_t* sel_builders;
    uint32_t          n_sel_builders;
    ray_scan_fail_t*  fail;           /* NULL: the fill cannot fail */
} pred_sel_drive_ctx_t;

static void pred_sel_block(void* vctx, uint32_t worker_id,
                           int64_t start, int64_t end) {
    (void)worker_id;
    pred_sel_drive_ctx_t* c = (pred_sel_drive_ctx_t*)vctx;
    /* a lower task already failed: this one cannot change the answer (a
     * skipped builder stays all-NONE; the coordinator discards it) */
    if (c->fail && ray_scan_fail_skip(c->fail, start)) return;

    ray_t* scratch_hdr = NULL;
    uint8_t* scratch = (uint8_t*)scratch_alloc(&scratch_hdr, RAY_MORSEL_ELEMS);
    if (!scratch) {
        if (c->fail) ray_scan_fail_note(c->fail, start, ray_error("oom", "selection scratch"));
        return;
    }
    ray_col_scratch_t sc;                   /* this task's range scratch */
    ray_col_scratch_init(&sc);

    const int64_t grain = (int64_t)RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS;
    _Static_assert((RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS) % RAY_MORSEL_ELEMS == 0,
                   "TASK_GRAIN must be a whole number of morsels");
    assert(start % grain == 0 && "pred-sel: task start not grain/morsel aligned");
    uint32_t slot = (uint32_t)(start / grain);
    assert(slot < c->n_sel_builders && "pred-sel: builder slot OOB");
    rowsel_builder_t* sb = &c->sel_builders[slot];
    uint32_t local_base_seg = (uint32_t)(start / RAY_MORSEL_ELEMS);

    for (int64_t ms = start; ms < end; ms += RAY_MORSEL_ELEMS) {
        int64_t me = (ms + RAY_MORSEL_ELEMS < end) ? ms + RAY_MORSEL_ELEMS : end;
        c->fill(c->fill_ctx, &sc, ms, me - ms, scratch);
        uint32_t lseg = (uint32_t)(ms / RAY_MORSEL_ELEMS) - local_base_seg;
        rowsel_emit_segment(sb, lseg, scratch, me - ms);
    }
    ray_col_scratch_free(&sc);
    scratch_free(scratch_hdr);
}

/* A dispatched task of the fused selection: one rowsel builder per
 * TASK_GRAIN block.  ray_pool_dispatch keeps task starts at multiples of
 * the grain it was asked for, but a clamped dispatch (a ring that cannot
 * grow) hands out wider tasks: those run block by block, each into its own
 * builder. */
static void pred_sel_worker(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    const pred_sel_drive_ctx_t* c = (const pred_sel_drive_ctx_t*)vctx;
    const int64_t grain = (int64_t)RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS;
    if (c->n_sel_builders <= 1 || end - start <= grain) { pred_sel_block(vctx, worker_id, start, end); return; }
    for (int64_t b = start; b < end; b += grain)
        pred_sel_block(vctx, worker_id, b, b + grain < end ? b + grain : end);
}

ray_t* pred_sel_drive(int64_t nrows, pred_sel_fill_fn fill, void* fill_ctx,
                      ray_scan_fail_t* fail, bool* all_pass) {
    *all_pass = false;
    if (nrows <= 0) { *all_pass = true; return NULL; }

    ray_pool_t* pool = ray_pool_get();
    bool        parallel;
    uint32_t    n_builders;
    rowsel_builder_t* builders =
        pred_sel_builders_alloc(nrows, pool, &parallel, &n_builders);
    if (!builders) return NULL;

    pred_sel_drive_ctx_t ctx = {
        .fill           = fill,
        .fill_ctx       = fill_ctx,
        .sel_builders   = builders,
        .n_sel_builders = n_builders,
        .fail           = fail,
    };
    if (parallel)
        ray_pool_dispatch(pool, pred_sel_worker, &ctx, nrows);
    else
        pred_sel_worker(&ctx, 0, 0, nrows);

    bool ap = false;
    ray_t* block = pred_sel_builders_finish(builders, n_builders, nrows, &ap);
    ray_t* ferr = fail ? ray_scan_fail_finish(fail, parallel ? pool : NULL) : NULL;
    if (ferr) {
        if (block) ray_rowsel_release(block);
        return ferr;
    }
    *all_pass = ap;
    return block;
}

ray_t* exec_pred_to_selection(ray_graph_t* g, ray_op_t* pred, int64_t nrows,
                              bool* all_pass) {
    *all_pass = false;
    if (!g || !g->table || !pred) return NULL;          /* unsupported */
    if (nrows <= 0) { *all_pass = true; return NULL; }  /* empty = all-pass */
    if (expr_room_short()) return expr_room_error();

    /* Standalone predicate kernels that aren't expr-compilable but have a
     * selection-output worker.  `in`/`not-in` over a flat column + literal set
     * stream membership bools straight into the rowsel.  (`like` stays on the
     * bool fallback: its 4 input-shape paths + dict-LUT pipeline don't reduce
     * to a clean per-morsel fill.  `between` desugars to >=/<= AND and so
     * already rides the expr path below.) */
    if (pred->opcode == OP_EQ || pred->opcode == OP_NE) {
        /* a generation-2 STR column against a STR constant (codes, code bounds) */
        ray_t* ss = exec_str_to_selection(g, pred, nrows, all_pass);
        if (ss || *all_pass) return ss;            /* answered, or an error */
    }
    if (pred->opcode == OP_IN || pred->opcode == OP_NOT_IN)
        return exec_in_to_selection(g, pred, nrows, all_pass);

    ray_expr_t ex;
    ray_t* cerr = NULL;
    if (!expr_compile(g, g->table, pred, &ex, &cerr)) return cerr;   /* NULL: unsupported */
    if (ex.out_type != RAY_BOOL || ex.has_parted) return NULL;

    ray_pool_t* pool     = ray_pool_get();
    bool        parallel;
    uint32_t    n_builders;
    rowsel_builder_t* builders =
        pred_sel_builders_alloc(nrows, pool, &parallel, &n_builders);
    if (!builders) return NULL;

    ray_scan_fail_t fail; ray_scan_fail_init(&fail);
    expr_enc_plan_t plan;
    expr_full_ctx_t ctx = {
        .expr           = &ex,
        .out_data       = NULL,
        .out_type       = ex.out_type,
        .sel_builders   = builders,
        .n_sel_builders = n_builders,
        .fail           = &fail,
        .plan           = expr_enc_plan_build(&ex, &plan),
    };
    for (uint8_t r = 0; r < ex.n_regs; r++)
        if (ex.regs[r].kind == REG_SCAN && ex.regs[r].enc)
            ray_col_src_advise(ex.regs[r].src, 0, nrows);
    if (parallel)
        ray_pool_dispatch(pool, expr_full_fn, &ctx, nrows);
    else
        expr_full_fn(&ctx, 0, 0, nrows);

    bool ap = false;
    ray_t* block = pred_sel_builders_finish(builders, n_builders, nrows, &ap);
    ray_t* ferr = ray_scan_fail_finish(&fail, parallel ? pool : NULL);
    if (ferr) {
        if (block) ray_rowsel_release(block);
        return ferr;
    }
    *all_pass = ap;
    return block;
}

/* exec_pred_to_selection restricted to an existing selection: a chained
 * filter's refinement over generation-2 columns.  Only the segments `sel`
 * keeps are evaluated, through the same encoded leaves and zone decisions
 * as the fused selection path (vectors read as views, decided by their
 * statistics, never decoded where a leaf serves them); each segment's
 * bools are ANDed with the selection's own rows and emitted.  Its own
 * instance: expr_full_fn, generation 0's loop, keeps its code. */
/* One MIX segment of the refinement: the selection's rows ix[0, cnt) that
 * pass (res NULL: every one), appended to the builder as
 * rowsel_emit_segment would classify the ANDed bools, without scanning
 * the segment's n bools. */
static ray_t* refine_emit_mix(rowsel_builder_t* b, uint32_t seg, const uint16_t* ix, uint32_t cnt,
                              const uint8_t* res, int64_t n) {
    uint16_t keep[RAY_MORSEL_ELEMS];
    uint32_t pc = 0;
    for (uint32_t k = 0; k < cnt; k++) {
        if (ix[k] >= n)                 /* as gsel_range reports it */
            return ray_error("corrupt", "refinement: selection row %u past its segment", (unsigned)ix[k]);
        if (!res || res[ix[k]]) keep[pc++] = ix[k];
    }
    /* keep[0, pc) is all that is set; with no row kept the list is not read */
    rowsel_emit_list(b, seg, pc ? keep : NULL, pc, n);
    return b->oom ? ray_error("oom", "refinement selection") : NULL;
}

typedef struct {
    const ray_expr_t*      expr;
    const expr_enc_plan_t* plan;
    const uint8_t*         flags;
    const uint32_t*        offs;
    const uint16_t*        idx;
    rowsel_builder_t*      sel_builders;   /* one per task */
    uint32_t               n_sel_builders;
    int64_t                nrows, n_segs;
    ray_scan_fail_t*       fail;
} expr_refine_ctx_t;

static void expr_refine_task(expr_refine_ctx_t* c, uint32_t t) {
    const ray_expr_t* expr = c->expr;
    const int64_t s0 = c->n_segs * t / c->n_sel_builders, s1 = c->n_segs * (t + 1) / c->n_sel_builders;
    const int64_t start = s0 * RAY_MORSEL_ELEMS;
    const int64_t end = s1 * RAY_MORSEL_ELEMS < c->nrows ? s1 * RAY_MORSEL_ELEMS : c->nrows;
    rowsel_builder_t* sb = &c->sel_builders[t];
    const uint32_t base_seg = (uint32_t)s0;
    if (s0 >= s1 || sb->oom) return;   /* oom: finish answers NULL */
    if (ray_scan_fail_skip(c->fail, start)) {
        for (int64_t seg = s0; seg < s1; seg++) {      /* the builder still covers its segments */
            const uint32_t ls = (uint32_t)(seg - s0);
            rowsel_emit_uniform(sb, ls, 0, 0);
        }
        return;
    }
    ray_t* scratch_hdr = NULL;
    char* scratch_mem = (char*)scratch_alloc(&scratch_hdr,
                            (size_t)(expr->n_regs ? expr->n_regs : 1) * EXPR_MORSEL * 8);
    bool failed = false;
    if (!scratch_mem) { ray_scan_fail_note(c->fail, start, ray_error("oom", "fused expression scratch")); failed = true; }
    void* scratch[EXPR_MAX_REGS];
    for (uint8_t r = 0; r < expr->n_regs && scratch_mem; r++) scratch[r] = scratch_mem + (size_t)r * EXPR_MORSEL * 8;
    ray_col_scratch_t rsc_arr[EXPR_MAX_REGS];
    ray_col_scratch_t* rsc = NULL;
    for (uint8_t r = 0; r < expr->n_regs; r++)
        if (expr->regs[r].kind == REG_SCAN && expr->regs[r].enc) { rsc = rsc_arr; break; }
    if (rsc) for (uint8_t r = 0; r < expr->n_regs; r++) ray_col_scratch_init(&rsc[r]);
    const expr_enc_plan_t* plan = c->plan && c->plan->n_leaves ? c->plan : NULL;
    ray_enc_vview_t vbuf;
    for (int64_t ms = start; ms < end; ms += EXPR_MORSEL) {
        int64_t me = ms + EXPR_MORSEL < end ? ms + EXPR_MORSEL : end;
        const int64_t n = me - ms;
        const uint32_t seg = (uint32_t)(ms / RAY_MORSEL_ELEMS);
        const uint8_t f = c->flags[seg];
        if (f == RAY_SEL_NONE || failed) {
            /* rowsel_emit_segment's NONE outcome without scanning n bools */
            rowsel_emit_uniform(sb, seg - base_seg, 0, n);
            continue;
        }
        const uint8_t* res = NULL;
        /* the leaves decide whole vectors on their views; a failed or empty
         * evaluation passes no row (as expr_full_fn emits it) */
        ray_t* err = NULL;
        res = (const uint8_t*)expr_eval_morsel(expr, plan, plan ? &vbuf : NULL, scratch, rsc, ms, me, &err);
        if (err) { ray_scan_fail_note(c->fail, start, err); failed = true; res = NULL; }
        const uint32_t ls = seg - base_seg;
        if (!res) {
            rowsel_emit_uniform(sb, ls, 0, n);
            continue;
        }
        if (f == RAY_SEL_MIX) {
            if ((err = refine_emit_mix(sb, ls, c->idx + c->offs[seg], c->offs[seg + 1] - c->offs[seg], res, n)) != NULL) {
                ray_scan_fail_note(c->fail, start, err);
                failed = true;
            }
            continue;
        }
        rowsel_emit_segment(sb, ls, res, n);
    }
    if (rsc) for (uint8_t r = 0; r < expr->n_regs; r++) ray_col_scratch_free(&rsc[r]);
    scratch_free(scratch_hdr);
}

static void expr_refine_fn(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    for (int64_t t = start; t < end; t++) expr_refine_task((expr_refine_ctx_t*)ctx, (uint32_t)t);
}

ray_t* exec_pred_refine_selection(ray_graph_t* g, ray_op_t* pred, ray_t* sel, bool* all_pass) {
    *all_pass = false;
    if (!g || !g->table || !pred || !sel) return NULL;
    ray_rowsel_t* m = ray_rowsel_meta(sel);
    const int64_t nrows = m->nrows;
    if (nrows <= 0 || nrows != ray_table_nrows(g->table)) return NULL;
    if (expr_room_short()) return expr_room_error();
    if (pred->opcode == OP_EQ || pred->opcode == OP_NE) {
        ray_t* ss = exec_str_refine_selection(g, pred, sel, all_pass);
        if (ss || *all_pass) return ss;            /* answered, or an error */
    }
    ray_expr_t ex;
    ray_t* cerr = NULL;
    if (!expr_compile(g, g->table, pred, &ex, &cerr)) return cerr;   /* NULL: unsupported */
    if (ex.out_type != RAY_BOOL || ex.has_parted) return NULL;
    /* tasks over contiguous segment ranges, one builder each: four per
     * worker (as the first-n pass splits its segments), so a sparse
     * selection allocates few builders */
    ray_pool_t* pool = ray_pool_get();
    const int64_t n_segs = (nrows + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS;
    const bool parallel = ray_pool_par_dispatch_ok(pool, nrows, RAY_PARALLEL_THRESHOLD);
    int64_t ntask = parallel ? (int64_t)ray_pool_total_workers(pool) * 4 : 1;
    if (ntask > n_segs) ntask = n_segs;
    const uint32_t n_builders = (uint32_t)(ntask > 0 ? ntask : 1);
    rowsel_builder_t* builders = (rowsel_builder_t*)ray_alloc_raw((size_t)n_builders * sizeof(rowsel_builder_t));
    if (!builders) return NULL;
    rowsel_builders_init(builders, n_builders, n_segs, 0);
    ray_scan_fail_t fail; ray_scan_fail_init(&fail);
    expr_enc_plan_t plan;
    expr_refine_ctx_t ctx = { .expr = &ex, .plan = expr_enc_plan_build(&ex, &plan),
        .flags = ray_rowsel_flags(sel), .offs = ray_rowsel_offsets(sel), .idx = ray_rowsel_idx(sel),
        .sel_builders = builders, .n_sel_builders = n_builders, .nrows = nrows, .n_segs = n_segs, .fail = &fail };
    if (n_builders > 1) ray_pool_dispatch_n(pool, expr_refine_fn, &ctx, n_builders);
    else expr_refine_fn(&ctx, 0, 0, 1);
    bool ap = false;
    ray_t* block = pred_sel_builders_finish(builders, n_builders, nrows, &ap);
    ray_t* ferr = ray_scan_fail_finish(&fail, parallel ? pool : NULL);
    if (ferr) { if (block) ray_rowsel_release(block); return ferr; }
    *all_pass = ap;
    return block;
}

/* ============================================================================
 * Null bitmap propagation for element-wise ops
 * ============================================================================ */

/* Propagate nulls from src into dst element-wise.  ray_vec_set_null
 * writes the type-correct sentinel, and ray_vec_is_null reads it back —
 * the per-element walk is required since there is no per-row bitmap to
 * bulk-OR. */
static void propagate_nulls(ray_t* src, ray_t* dst, int64_t len) {
    if (!ray_vec_may_have_nulls(src)) return;
    for (int64_t i = 0; i < len; i++) {
        if (ray_vec_is_null(src, i))
            ray_vec_set_null(dst, i, true);
    }
}

/* Returns true for arithmetic ops that should propagate nulls.
 * Comparisons (EQ..GE) and logical ops (AND/OR) produce false for null inputs. */
static bool op_propagates_null(uint16_t opc) {
    return opc < OP_EQ || opc > OP_OR;
}

/* Check if a scalar operand (atom or length-1 vector) is null.
 * Handles slices correctly via ray_vec_is_null delegation. */
static bool scalar_is_null(ray_t* x) {
    if (ray_is_atom(x)) return RAY_ATOM_IS_NULL(x);
    /* Length-1 vector — use ray_vec_is_null which handles slices */
    return ray_vec_is_null(x, 0);
}

/* Check if a vector might contain nulls (accounts for slices). */
static bool vec_may_have_nulls(ray_t* v) {
    return ray_vec_may_have_nulls(v);
}

static int8_t ew_value_base_type(ray_t* x) {
    int8_t t = ray_is_atom(x) ? (int8_t)(-(int)x->type) : x->type;
    if (RAY_IS_PARTED(t)) t = (int8_t)RAY_PARTED_BASETYPE(t);
    return t;
}

static bool ew_pow_type_admitted(int8_t t) {
    return t == RAY_BOOL || t == RAY_U8 || t == RAY_I16 ||
           t == RAY_I32 || t == RAY_I64 || t == RAY_F32 || t == RAY_F64;
}

/* Resolve data pointer for a vector, accounting for slices.
 * For slices, returns the parent's data and adjusts *offset. */
static void* resolve_vec_data(ray_t* v, int64_t* offset) {
    if (v->attrs & RAY_ATTR_SLICE) {
        *offset += v->slice_offset;
        return ray_data(v->slice_parent);
    }
    return ray_data(v);
}

/* For comparisons: force result to false for any element where either input is null. */
/* Fix comparison results at null positions using null-as-minimum semantics.
 * null == null → true, null < x → true, x > null → true, etc. */
static void fix_null_comparisons(ray_t* lhs, ray_t* rhs, ray_t* result,
                                  bool l_scalar, bool r_scalar, int64_t len,
                                  uint16_t opcode) {
    uint8_t* dst = (uint8_t*)ray_data(result);
    bool ln_s = l_scalar && scalar_is_null(lhs);
    bool rn_s = r_scalar && scalar_is_null(rhs);
    bool l_has = !l_scalar && vec_may_have_nulls(lhs);
    bool r_has = !r_scalar && vec_may_have_nulls(rhs);
    if (!ln_s && !rn_s && !l_has && !r_has) return;

    /* One-sided null fast path: only one side has nulls (the common
     * shape — vec col vs non-null scalar) and no scalar is null.  Scan
     * src elements via ray_vec_is_null (sentinel-based), set the
     * comparison's fill value per null cell. */
    if (!ln_s && !rn_s && (l_has ^ r_has)) {
        ray_t* src = l_has ? lhs : rhs;
        bool   src_left = l_has;
        uint8_t left_bits  = (opcode == OP_LT || opcode == OP_LE || opcode == OP_NE);
        uint8_t right_bits = (opcode == OP_GT || opcode == OP_GE || opcode == OP_NE);
        uint8_t fill = src_left ? left_bits : right_bits;
        for (int64_t i = 0; i < len; i++) {
            if (ray_vec_is_null(src, i)) dst[i] = fill;
        }
        return;
    }

    for (int64_t i = 0; i < len; i++) {
        bool ln = ln_s || (l_has && ray_vec_is_null(lhs, i));
        bool rn = rn_s || (r_has && ray_vec_is_null(rhs, i));
        if (!ln && !rn) continue;
        /* Both null */
        if (ln && rn) {
            dst[i] = (opcode == OP_EQ || opcode == OP_LE || opcode == OP_GE) ? 1 : 0;
            continue;
        }
        /* Left null only (null = minimum) */
        if (ln) {
            dst[i] = (opcode == OP_LT || opcode == OP_LE || opcode == OP_NE) ? 1 : 0;
            continue;
        }
        /* Right null only */
        dst[i] = (opcode == OP_GT || opcode == OP_GE || opcode == OP_NE) ? 1 : 0;
    }
}

/* Set all elements in result as null (scalar null broadcast).
 * Writes the type-correct sentinel into every payload slot and sets
 * HAS_NULLS. */
static void set_all_null(ray_t* result, int64_t len) {
    result->attrs |= RAY_ATTR_HAS_NULLS;
    /* Sentinel payload fill — the sole source of truth. */
    switch (result->type) {
        case RAY_F64: {
            double* d = (double*)ray_data(result);
            for (int64_t i = 0; i < len; i++) d[i] = NULL_F64;
            break;
        }
        case RAY_I64: case RAY_TIMESTAMP: {
            int64_t* d = (int64_t*)ray_data(result);
            for (int64_t i = 0; i < len; i++) d[i] = NULL_I64;
            break;
        }
        case RAY_F32: {
            float* d = (float*)ray_data(result);
            for (int64_t i = 0; i < len; i++) d[i] = NULL_F32;
            break;
        }
        case RAY_I32: case RAY_DATE: case RAY_TIME: {
            int32_t* d = (int32_t*)ray_data(result);
            for (int64_t i = 0; i < len; i++) d[i] = NULL_I32;
            break;
        }
        case RAY_I16: {
            int16_t* d = (int16_t*)ray_data(result);
            for (int64_t i = 0; i < len; i++) d[i] = NULL_I16;
            break;
        }
        case RAY_STR: {
            ray_str_t* s = (ray_str_t*)ray_data(result);
            memset(s, 0, (size_t)len * sizeof(ray_str_t));
            break;
        }
        case RAY_GUID:
            memset(ray_data(result), 0, (size_t)len * 16);
            break;
        default: break;
    }
}

/* Propagate null bitmaps for binary ops: null in either operand → null in result. */
static void propagate_nulls_binary(ray_t* lhs, ray_t* rhs, ray_t* result,
                                   bool l_scalar, bool r_scalar, int64_t len) {
    if (l_scalar && scalar_is_null(lhs)) {
        set_all_null(result, len);
    } else if (r_scalar && scalar_is_null(rhs)) {
        set_all_null(result, len);
    } else {
        if (!l_scalar && vec_may_have_nulls(lhs)) propagate_nulls(lhs, result, len);
        if (!r_scalar && vec_may_have_nulls(rhs)) propagate_nulls(rhs, result, len);
    }
}

/* ============================================================================
 * Element-wise execution
 * ============================================================================ */

/* Graph type-inference stamps elementwise nodes with the scanned
 * column's raw STORAGE tag — RAY_PARTED_* / RAY_MAPCOMMON propagate
 * verbatim through NEG/ABS/... and promote().  At exec time OP_SCAN
 * always hands the kernels a flat vector (segment tables in streaming
 * mode, the flatten cold path otherwise), so a storage-tagged out_type
 * would make ray_vec_new reject the allocation ("type" error).
 * Normalize to the runtime element type: parted → its base type,
 * mapcommon → the materialized operand's type. */
static inline int8_t ew_runtime_out_type(int8_t out_type, int8_t operand_type) {
    if (RAY_IS_PARTED(out_type)) return (int8_t)RAY_PARTED_BASETYPE(out_type);
    if (out_type == RAY_MAPCOMMON) return operand_type;
    return out_type;
}

static bool ew_unary_math_type_admitted(uint16_t opcode, int8_t t) {
    if (opcode != OP_SIGNUM && !expr_is_f64_unary_math(opcode)) return true;
    if (RAY_IS_PARTED(t)) t = (int8_t)RAY_PARTED_BASETYPE(t);
    return t == RAY_BOOL || t == RAY_U8 || t == RAY_I16 ||
           t == RAY_I32 || t == RAY_I64 || t == RAY_F32 || t == RAY_F64;
}

/* Rows [start, end) of a vector a morsel at a time, as ray_morsel_next hands
 * them out, without the per-morsel null bitmap it builds (one
 * ray_vec_is_null call per row), which no typed kernel here reads. */
typedef struct {
    const uint8_t* base;
    int64_t offset, end, morsel_len;
    void* morsel_ptr;
    uint8_t esz;
} ew_morsel_t;

static inline void ew_morsel_init(ew_morsel_t* m, ray_t* v, int64_t start, int64_t end) {
    m->base = (const uint8_t*)ray_data(v);
    m->esz = ray_sym_elem_size(v->type, v->attrs);
    m->offset = start;
    m->end = end;
    m->morsel_len = 0;
    m->morsel_ptr = NULL;
}

static inline bool ew_morsel_next(ew_morsel_t* m) {
    m->offset += m->morsel_len;
    if (m->offset >= m->end) return false;
    int64_t rest = m->end - m->offset;
    m->morsel_len = rest < RAY_MORSEL_ELEMS ? rest : RAY_MORSEL_ELEMS;
    m->morsel_ptr = (void*)(m->base + (size_t)m->offset * m->esz);
    return true;
}

/* ---- Null sentinels a block at a time ----
 * The element-wise kernels compute null rows as ordinary values; these
 * passes then put the null on them, as propagate_nulls,
 * fix_null_comparisons and the zero-divisor pass do with one
 * ray_vec_is_null / ray_vec_set_null call per row.  Here each pool task
 * runs them over the rows it has just computed, through typed loops on a
 * per-block byte mask.  The answers are those passes' own: the type's
 * sentinel on every null row, HAS_NULLS when one was written. */
#define EW_NB RAY_MORSEL_ELEMS

/* The vector types whose null is an in-band numeric sentinel. */
static inline bool ew_null_lane(int8_t t) {
    switch (t) {
        case RAY_F64: case RAY_F32:
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:
        case RAY_I32: case RAY_DATE: case RAY_TIME:
        case RAY_I16:
            return true;
        default:
            return false;
    }
}

/* m[i] |= row off+i of p (an ew_null_lane type t) is null; true if any is. */
static bool ew_null_mask(int8_t t, const void* p, int64_t off, int64_t n, uint8_t* m) {
    unsigned any = 0;
#define EW_MASK(T, ISNULL) do { const T* s = (const T*)p + off;                 \
        for (int64_t i = 0; i < n; i++) {                                       \
            uint8_t b = (uint8_t)(ISNULL); m[i] |= b; any |= b; } } while (0)
    switch (t) {
        case RAY_F64: EW_MASK(double, s[i] != s[i]); break;
        case RAY_F32: EW_MASK(float, s[i] != s[i]); break;
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:
            EW_MASK(int64_t, s[i] == NULL_I64); break;
        case RAY_I32: case RAY_DATE: case RAY_TIME:
            EW_MASK(int32_t, s[i] == NULL_I32); break;
        case RAY_I16: EW_MASK(int16_t, s[i] == NULL_I16); break;
        default: break;
    }
#undef EW_MASK
    return any != 0;
}

/* m[i] |= row off+i of the divisor p is zero, read as the zero-divisor
 * pass of exec_elementwise_binary reads it (EW_ZDIV_*). */
enum { EW_ZDIV_NONE, EW_ZDIV_I64, EW_ZDIV_I32, EW_ZDIV_I16, EW_ZDIV_U8, EW_ZDIV_F64, EW_ZDIV_F32 };
static bool ew_zero_mask(uint8_t kind, const void* p, int64_t off, int64_t n, uint8_t* m) {
    unsigned any = 0;
#define EW_ZERO(T, Z) do { const T* s = (const T*)p + off;                     \
        for (int64_t i = 0; i < n; i++) {                                       \
            uint8_t b = (uint8_t)(s[i] == (Z)); m[i] |= b; any |= b; } } while (0)
    switch (kind) {
        case EW_ZDIV_I64: EW_ZERO(int64_t, 0); break;
        case EW_ZDIV_I32: EW_ZERO(int32_t, 0); break;
        case EW_ZDIV_I16: EW_ZERO(int16_t, 0); break;
        case EW_ZDIV_U8:  EW_ZERO(uint8_t, 0); break;
        case EW_ZDIV_F64: EW_ZERO(double, 0.0); break;
        case EW_ZDIV_F32: EW_ZERO(float, 0.0f); break;
        default: break;
    }
#undef EW_ZERO
    return any != 0;
}

/* The null sentinel of type t (an ew_null_lane type) on rows off+i of p
 * where m[i]. */
static void ew_null_store(int8_t t, void* p, int64_t off, int64_t n, const uint8_t* m) {
#define EW_STORE(T, NIL) do { T* d = (T*)p + off;                              \
        for (int64_t i = 0; i < n; i++) d[i] = m[i] ? (T)(NIL) : d[i]; } while (0)
    switch (t) {
        case RAY_F64: EW_STORE(double, NULL_F64); break;
        case RAY_F32: EW_STORE(float, NULL_F32); break;
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:
            EW_STORE(int64_t, NULL_I64); break;
        case RAY_I32: case RAY_DATE: case RAY_TIME:
            EW_STORE(int32_t, NULL_I32); break;
        case RAY_I16: EW_STORE(int16_t, NULL_I16); break;
        default: break;
    }
#undef EW_STORE
}

/* What a binary op's null pass does, settled once before the kernel runs. */
enum { EW_NP_NONE, EW_NP_PROP, EW_NP_CMP };
typedef struct {
    uint8_t     mode;          /* EW_NP_*: nothing, sentinel per null row, comparison answer */
    uint8_t     zdiv;          /* EW_ZDIV_*: rows of a zero vector divisor become null */
    bool        l, r;          /* which vector operand holds nulls */
    int8_t      lt, rt, dt;
    const void* lp;
    const void* rp;
    uint8_t     fl, fr, fb;    /* comparison answer: left null, right null, both */
} ew_nullpass_t;

/* The null pass over rows [start, end) the kernel has written to dp.  True
 * when it wrote a null sentinel (the caller raises HAS_NULLS). */
static bool ew_nullpass_range(const ew_nullpass_t* np, void* dp, int64_t start, int64_t end) {
    uint8_t lm[EW_NB], rm[EW_NB];
    bool wrote = false;
    for (int64_t b = start; b < end; b += EW_NB) {
        int64_t n = end - b < EW_NB ? end - b : EW_NB;
        if (np->mode == EW_NP_CMP) {
            bool la = false, ra = false;
            if (np->l) { memset(lm, 0, (size_t)n); la = ew_null_mask(np->lt, np->lp, b, n, lm); }
            if (np->r) { memset(rm, 0, (size_t)n); ra = ew_null_mask(np->rt, np->rp, b, n, rm); }
            uint8_t* o = (uint8_t*)dp + b;
            uint8_t fl = np->fl, fr = np->fr, fb = np->fb;
            if (la && ra)
                for (int64_t i = 0; i < n; i++)
                    o[i] = lm[i] ? (rm[i] ? fb : fl) : (rm[i] ? fr : o[i]);
            else if (la)
                for (int64_t i = 0; i < n; i++) o[i] = lm[i] ? fl : o[i];
            else if (ra)
                for (int64_t i = 0; i < n; i++) o[i] = rm[i] ? fr : o[i];
            continue;
        }
        bool any = false;
        memset(lm, 0, (size_t)n);
        if (np->mode == EW_NP_PROP) {
            if (np->l) any |= ew_null_mask(np->lt, np->lp, b, n, lm);
            if (np->r) any |= ew_null_mask(np->rt, np->rp, b, n, lm);
        }
        if (np->zdiv) any |= ew_zero_mask(np->zdiv, np->rp, b, n, lm);
        if (any) { ew_null_store(np->dt, dp, b, n, lm); wrote = true; }
    }
    return wrote;
}

/* A unary op's tasks: the kernel over their rows, then the null pass. */
typedef struct {
    uint16_t      opc;
    int8_t        in_type, out_type;
    ray_t*        input;
    ray_t*        result;
    void*         rdata;   /* ray_data(result), resolved once by the dispatcher */
    ew_nullpass_t np;      /* EW_NP_PROP: the input's nulls onto the result */
    int           nulls;   /* a task wrote a null: HAS_NULLS */
} par_unary_ctx_t;

/* ew_unary_range's answer: the kernel ran, or why none could. */
enum { EW_UNARY_OK, EW_UNARY_NONE, EW_UNARY_CAST_F32, EW_UNARY_NOT };
static int ew_unary_range(uint16_t opc, int8_t in_type, int8_t out_type,
                          ray_t* input, ray_t* result, int64_t start, int64_t end);

static void par_unary_fn(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    par_unary_ctx_t* c = (par_unary_ctx_t*)ctx;
    for (int64_t b = start; b < end; b += EW_NB) {
        int64_t e = end - b < EW_NB ? end : b + EW_NB;
        ew_unary_range(c->opc, c->in_type, c->out_type, c->input, c->result, b, e);
        if (c->np.mode == EW_NP_PROP && ew_nullpass_range(&c->np, c->rdata, b, e))
            __atomic_store_n(&c->nulls, 1, __ATOMIC_RELAXED);
    }
}

ray_t* exec_elementwise_unary(ray_graph_t* g, ray_op_t* op, ray_t* input) {
    if (input && !RAY_IS_ERR(input) && (ray_has_timespan(input) || op->out_type == RAY_TIMESPAN)) {
        /* The CAST of a lowered TIMESTAMP - TIMESTAMP (dag_temporal_diff,
         * #1989) reads the subtraction's own vector: a TIMESPAN from
         * ray_timespan_binary, or an I64 from the integer kernel beside a
         * literal.  The cast copies its 8-byte values, carries its nulls and
         * marks a NULL_I64 cell null (cast_vec_numeric); the vector does that
         * in place when nothing else holds it, so the output peaks at one
         * column, as the builtin's does.  A shared vector, a slice, or one
         * with an index or a link is copied as before. */
        if (op->opcode == OP_CAST && (op->flags & OP_FLAG_TEMPORAL_INT) &&
            (input->type == RAY_TIMESPAN || input->type == RAY_I64) &&
            ray_is_vec(input) && input->rc == 1 &&
            !(input->attrs & (RAY_ATTR_SLICE | RAY_ATTR_HAS_INDEX | RAY_ATTR_HAS_LINK))) {
            input->type = RAY_TIMESPAN;
            input->attrs &= (uint8_t)~RAY_ATTR_SORTED;
            const int64_t* d = (const int64_t*)ray_data(input);
            for (int64_t i = 0; i < input->len; i++)
                if (d[i] == NULL_I64) { input->attrs |= RAY_ATTR_HAS_NULLS; break; }
            ray_retain(input);
            return input;
        }
        if (op->opcode == OP_CAST) {
            const char* name = ray_type_name(op->out_type);
            ray_t* target = ray_sym(ray_sym_intern(name, strlen(name)));
            if (RAY_IS_ERR(target)) return target;
            ray_t* result = ray_cast_fn(target, input);
            ray_release(target);
            return result;
        }
        if (op->opcode == OP_NEG) return ray_neg_fn(input);
        if (op->opcode == OP_ABS) return ray_abs_fn(input);
        if (op->opcode == OP_NOT) return ray_not_fn(input);
        if (op->opcode != OP_ISNULL) return ray_error("type", "unsupported duration unary operation");
    }

    (void)g;
    if (!input || RAY_IS_ERR(input)) return input;
    if (ray_is_atom(input)) {
        /* A scalar operand (an F32 atom has no literal form, so it only
         * arises from (as 'F32 x)) answers as the scalar builtin does. */
        switch (op->opcode) {
            case OP_CAST: {
                const char* name = ray_type_name(op->out_type);
                ray_t* target = ray_sym(ray_sym_intern(name, strlen(name)));
                if (!target || RAY_IS_ERR(target)) return target ? target : ray_error("oom", NULL);
                ray_t* result = ray_cast_fn(target, input);
                ray_release(target);
                return result;
            }
            case OP_NEG:        return ray_neg_fn(input);
            case OP_ABS:        return ray_abs_fn(input);
            case OP_NOT:        return ray_not_fn(input);
            case OP_SQRT:       return ray_sqrt_fn(input);
            case OP_LOG:        return ray_log_fn(input);
            case OP_EXP:        return ray_exp_fn(input);
            case OP_CEIL:       return ray_ceil_fn(input);
            case OP_FLOOR:      return ray_floor_fn(input);
            case OP_ROUND:      return ray_round_fn(input);
            case OP_ISNULL:     return ray_nil_fn(input);
            case OP_SIN:        return ray_sin_fn(input);
            case OP_ASIN:       return ray_asin_fn(input);
            case OP_COS:        return ray_cos_fn(input);
            case OP_ACOS:       return ray_acos_fn(input);
            case OP_TAN:        return ray_tan_fn(input);
            case OP_ATAN:       return ray_atan_fn(input);
            case OP_RECIPROCAL: return ray_reciprocal_fn(input);
            case OP_SIGNUM:     return ray_signum_fn(input);
            default: break;
        }
    }
    if (!ray_is_vec(input)) return ray_error("type", "expr eval: unary op expects a vector, got %s", ray_type_name(input->type));
    int64_t len = input->len;
    int8_t in_type = input->type;
    int8_t out_type = ew_runtime_out_type(op->out_type, in_type);
    if (!ew_unary_math_type_admitted(op->opcode, in_type)) {
        return ray_error("type", "%s: expects a numeric argument, got %s",
                         ray_opcode_name(op->opcode), ray_type_name(input->type));
    }

    ray_t* result = ray_vec_new(out_type, len);
    if (!result || RAY_IS_ERR(result)) return result;
    result->len = len;

    /* ISNULL is defined for every vector type, including the canonical
     * empty/null STR and width-adaptive SYM representations.  Handle it
     * before numeric opcode dispatch so unsupported input types cannot leave
     * the BOOL result buffer unwritten. */
    if (op->opcode == OP_ISNULL) {
        uint8_t* dst = (uint8_t*)ray_data(result);
        if (input->type != RAY_STR && input->type != RAY_SYM &&
            !vec_may_have_nulls(input)) {
            memset(dst, 0, (size_t)len);
        } else {
            for (int64_t i = 0; i < len; i++)
                dst[i] = ray_vec_is_null(input, i) ? 1 : 0;
        }
        return result;
    }

    uint16_t opc = op->opcode;
    switch (ew_unary_range(opc, in_type, out_type, input, result, 0, 0)) {
        case EW_UNARY_OK: break;
        case EW_UNARY_CAST_F32:
            ray_release(result);
            return ray_error("type", "cast: cannot convert %s to F32",
                             ray_type_name(in_type));
        case EW_UNARY_NOT:
            ray_release(result);
            return ray_error("type", "not: expects a numeric argument, got %s",
                             ray_type_name(in_type));
        default:
            /* No kernel for this input: the result was never written.  A
             * value of a type the node was not planned for (a text column
             * where a number was planned) raises as the builtin does. */
            ray_release(result);
            return ray_error("type", "%s: expects a numeric argument, got %s",
                             ray_opcode_name(op->opcode), ray_type_name(input->type));
    }

    /* Null rows: the input's nulls carry to the result (OP_ISNULL never
     * reaches here — it is handled and returned above).  NEG / ABS land
     * on a type's minimum, its null, only from that minimum, which is
     * already a null of the input.  A numeric-sentinel input and result
     * take this in the kernel's own tasks; any other keeps the per-row
     * pass below. */
    bool prop = vec_may_have_nulls(input) &&
                !(opc == OP_CAST && (out_type == RAY_BOOL || out_type == RAY_U8));
    bool prop_task = prop && ew_null_lane(in_type) &&
                     (ew_null_lane(out_type) || out_type == RAY_BOOL || out_type == RAY_U8);
    par_unary_ctx_t uc = {
        .opc = opc, .in_type = in_type, .out_type = out_type,
        .input = input, .result = result, .rdata = ray_data(result),
        .np = { .mode = (prop_task && ew_null_lane(out_type)) ? EW_NP_PROP : EW_NP_NONE,
                .l = true, .lt = in_type, .lp = ray_data(input), .dt = out_type },
        .nulls = 0,
    };
    if (input->mmod == 1)
        ray_vm_advise_seq(ray_data(input), (size_t)len * ray_sym_elem_size(in_type, input->attrs));
    ray_pool_t* pool = ray_pool_get();
    if (pool && len >= RAY_PARALLEL_THRESHOLD)
        ray_pool_dispatch(pool, par_unary_fn, &uc, len);
    else
        par_unary_fn(&uc, 0, 0, len);
    if (uc.nulls) result->attrs |= RAY_ATTR_HAS_NULLS;

    if (prop && !prop_task)
        propagate_nulls(input, result, len);

    /* Single-null float model: math ops can map a finite input to a
     * non-finite result, canonicalized to NULL_F64 in-buffer.  Flip HAS_NULLS
     * PRECISELY (scan only when the shape can produce a 0Nf) so a pure-finite
     * result doesn't poison downstream consumers; precise also matches the
     * fused path (VM ≡ fallback).  These transcendental ops are not the hot
     * add/sub/mul/div perf-gate kernels, so the single pass is acceptable. */
    if (out_type == RAY_F64 && expr_is_f64_unary_math(op->opcode))
        mark_f64_nonfinite_as_null(result, 0, len);

    if (op->opcode == OP_CAST && (op->flags & OP_FLAG_NARROW_AS)) {
        bool hit = false;
        if (out_type == RAY_I16) {
            const int16_t* data = ray_data(result);
            for (int64_t i = 0; i < len; i++) hit |= data[i] == NULL_I16;
        } else if (out_type == RAY_I32) {
            const int32_t* data = ray_data(result);
            for (int64_t i = 0; i < len; i++) hit |= data[i] == NULL_I32;
        }
        if (hit) result->attrs |= RAY_ATTR_HAS_NULLS;
    }

    /* A temporal +/- integer wrapped onto the sentinel is a null, as the
     * builtin and the fused CAST read it (expr_temporal_arith_cast). */
    if (g && expr_temporal_arith_cast(g, op)) {
        if (out_type == RAY_TIMESTAMP) mark_i64_overflow_as_null(result, 0, len);
        else {
            const int32_t* d = (const int32_t*)ray_data(result);
            for (int64_t i = 0; i < len; i++)
                if (d[i] == NULL_I32) { result->attrs |= RAY_ATTR_HAS_NULLS; break; }
        }
    }

    return result;
}

/* The typed unary kernels over rows [start, end) of `input`, written to the
 * same rows of `result`.  The arm is chosen by (opc, in_type, out_type)
 * alone, so an empty range answers whether one exists.  Several tasks run
 * disjoint ranges at once: nothing here writes result->attrs. */
static int ew_unary_range(uint16_t opc, int8_t in_type, int8_t out_type,
                          ray_t* input, ray_t* result, int64_t start, int64_t end) {
    ew_morsel_t m;
    ew_morsel_init(&m, input, start, end);
    int64_t out_off = start;

    if (opc == OP_CAST && out_type == RAY_F32) {
        /* The query compiler admits `(as 'F32 expr)` for every numeric input.
         * Keep that surface complete in the typed fallback.  Null propagation
         * below rewrites source sentinels to NULL_F32 after conversion. */
        if (in_type != RAY_F64 && in_type != RAY_F32 &&
            in_type != RAY_I64 && in_type != RAY_TIMESTAMP &&
            in_type != RAY_I32 && in_type != RAY_DATE && in_type != RAY_TIME &&
            in_type != RAY_I16 && in_type != RAY_U8 && in_type != RAY_BOOL) {
            return EW_UNARY_CAST_F32;
        }
        while (ew_morsel_next(&m)) {
            int64_t n = m.morsel_len;
            float* dst = (float*)ray_data(result) + out_off;
            if (in_type == RAY_F64) {
                /* Saturate past the F32 range, as the `as` builtin does. */
                const double* src = (const double*)m.morsel_ptr;
                for (int64_t i = 0; i < n; i++) dst[i] = ray_cast_f64_to_f32_null(src[i]);
            } else if (in_type == RAY_F32) {
                memcpy(dst, m.morsel_ptr, (size_t)n * sizeof(float));
            } else if (in_type == RAY_I64 || in_type == RAY_TIMESTAMP) {
                const int64_t* src = (const int64_t*)m.morsel_ptr;
                for (int64_t i = 0; i < n; i++) dst[i] = (float)src[i];
            } else if (in_type == RAY_I32 || in_type == RAY_DATE || in_type == RAY_TIME) {
                const int32_t* src = (const int32_t*)m.morsel_ptr;
                for (int64_t i = 0; i < n; i++) dst[i] = (float)src[i];
            } else if (in_type == RAY_I16) {
                const int16_t* src = (const int16_t*)m.morsel_ptr;
                for (int64_t i = 0; i < n; i++) dst[i] = (float)src[i];
            } else {
                const uint8_t* src = (const uint8_t*)m.morsel_ptr;
                for (int64_t i = 0; i < n; i++) dst[i] = (float)src[i];
            }
            out_off += n;
        }
    } else if (in_type == RAY_F32 && out_type == RAY_F32) {
        while (ew_morsel_next(&m)) {
            int64_t n = m.morsel_len;
            float* src = (float*)m.morsel_ptr;
            float* dst = (float*)ray_data(result) + out_off;
            switch (opc) {
                case OP_NEG:   for (int64_t i=0;i<n;i++) dst[i] = -src[i]; break;
                case OP_ABS:   for (int64_t i=0;i<n;i++) dst[i] = fabsf(src[i]); break;
                case OP_CEIL:  for (int64_t i=0;i<n;i++) dst[i] = ceilf(src[i]); break;
                case OP_FLOOR: for (int64_t i=0;i<n;i++) dst[i] = floorf(src[i]); break;
                case OP_ROUND: for (int64_t i=0;i<n;i++) dst[i] = roundf(src[i]); break;
                default:       for (int64_t i=0;i<n;i++) dst[i] = src[i]; break;
            }
            out_off += n;
        }
    } else if (in_type == RAY_F32 && out_type == RAY_F64) {
        while (ew_morsel_next(&m)) {
            int64_t n = m.morsel_len;
            float* src = (float*)m.morsel_ptr;
            double* dst = (double*)ray_data(result) + out_off;
            switch (opc) {
                case OP_SQRT:  for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(sqrt((double)src[i])); break;
                case OP_LOG:   for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(log((double)src[i])); break;
                case OP_EXP:   for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(exp((double)src[i])); break;
                case OP_SIN:   for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(sin((double)src[i])); break;
                case OP_ASIN:  for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(asin((double)src[i])); break;
                case OP_COS:   for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(cos((double)src[i])); break;
                case OP_ACOS:  for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(acos((double)src[i])); break;
                case OP_TAN:   for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(tan((double)src[i])); break;
                case OP_ATAN:  for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(atan((double)src[i])); break;
                case OP_RECIPROCAL:
                    for (int64_t i=0;i<n;i++) dst[i] = src[i] != 0.0f ? ray_f64_fin(1.0 / (double)src[i]) : NULL_F64;
                    break;
                default:       for (int64_t i=0;i<n;i++) dst[i] = (double)src[i]; break;
            }
            out_off += n;
        }
    } else if (in_type == RAY_F32 && out_type == RAY_I64) {
        while (ew_morsel_next(&m)) {
            int64_t n = m.morsel_len;
            float* src = (float*)m.morsel_ptr;
            int64_t* dst = (int64_t*)ray_data(result) + out_off;
            if (opc == OP_SIGNUM)
                for (int64_t i=0;i<n;i++) dst[i] = (src[i] > 0.0f) - (src[i] < 0.0f);
            else
                /* A float null, ±inf or an out-of-range value has no int64_t:
                 * a raw cast is undefined (#1343). */
                for (int64_t i=0;i<n;i++) dst[i] = ray_cast_f64_to_i64_null((double)src[i]);
            out_off += n;
        }
    } else if (in_type == RAY_F64 && out_type == RAY_F64) {
        while (ew_morsel_next(&m)) {
            int64_t n = m.morsel_len;
            double* src = (double*)m.morsel_ptr;
            double* dst = (double*)ray_data(result) + out_off;
            switch (opc) {
                /* Single-null float model: SQRT/LOG/EXP can map finite→non-finite
                 * → canonicalize to NULL_F64 (HAS_NULLS via post-scan below).
                 * NEG/ABS/CEIL/FLOOR/ROUND of finite stay finite. */
                case OP_NEG:   for (int64_t i=0;i<n;i++) dst[i] = -src[i]; break;
                case OP_ABS:   for (int64_t i=0;i<n;i++) dst[i] = fabs(src[i]); break;
                case OP_SQRT:  for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(sqrt(src[i])); break;
                case OP_LOG:   for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(log(src[i])); break;
                case OP_EXP:   for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(exp(src[i])); break;
                case OP_SIN:   for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(sin(src[i])); break;
                case OP_ASIN:  for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(asin(src[i])); break;
                case OP_COS:   for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(cos(src[i])); break;
                case OP_ACOS:  for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(acos(src[i])); break;
                case OP_TAN:   for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(tan(src[i])); break;
                case OP_ATAN:  for (int64_t i=0;i<n;i++) dst[i] = ray_f64_fin(atan(src[i])); break;
                case OP_RECIPROCAL:
                    for (int64_t i=0;i<n;i++) dst[i] = src[i] != 0.0 ? ray_f64_fin(1.0 / src[i]) : NULL_F64;
                    break;
                case OP_CEIL:  for (int64_t i=0;i<n;i++) dst[i] = ceil(src[i]); break;
                case OP_FLOOR: for (int64_t i=0;i<n;i++) dst[i] = floor(src[i]); break;
                case OP_ROUND: for (int64_t i=0;i<n;i++) dst[i] = round(src[i]); break;
                default:       for (int64_t i=0;i<n;i++) dst[i] = src[i]; break;
            }
            out_off += n;
        }
    } else if (in_type == RAY_F64 && out_type == RAY_I64) {
        while (ew_morsel_next(&m)) {
            int64_t n = m.morsel_len;
            double* src = (double*)m.morsel_ptr;
            int64_t* dst = (int64_t*)((char*)ray_data(result) + out_off * sizeof(int64_t));
            switch (opc) {
                /* Through ray_cast_f64_to_i64_null: a raw cast of a null,
                 * ±inf or out-of-range result is undefined (#1343). */
                case OP_NEG:   for (int64_t i=0;i<n;i++) dst[i] = ray_cast_f64_to_i64_null(-src[i]); break;
                case OP_ABS:   for (int64_t i=0;i<n;i++) dst[i] = ray_cast_f64_to_i64_null(fabs(src[i])); break;
                case OP_SQRT:  for (int64_t i=0;i<n;i++) dst[i] = ray_cast_f64_to_i64_null(sqrt(src[i])); break;
                case OP_LOG:   for (int64_t i=0;i<n;i++) dst[i] = ray_cast_f64_to_i64_null(log(src[i])); break;
                case OP_EXP:   for (int64_t i=0;i<n;i++) dst[i] = ray_cast_f64_to_i64_null(exp(src[i])); break;
                case OP_SIGNUM:for (int64_t i=0;i<n;i++) dst[i] = (src[i] > 0.0) - (src[i] < 0.0); break;
                case OP_CEIL:  for (int64_t i=0;i<n;i++) dst[i] = ray_cast_f64_to_i64_null(ceil(src[i])); break;
                case OP_FLOOR: for (int64_t i=0;i<n;i++) dst[i] = ray_cast_f64_to_i64_null(floor(src[i])); break;
                case OP_ROUND: for (int64_t i=0;i<n;i++) dst[i] = ray_cast_f64_to_i64_null(round(src[i])); break;
                default:       for (int64_t i=0;i<n;i++) dst[i] = ray_cast_f64_to_i64_null(src[i]); break;
            }
            out_off += n;
        }
    } else if (in_type == RAY_I64 && out_type == RAY_I64) {
        while (ew_morsel_next(&m)) {
            int64_t n = m.morsel_len;
            int64_t* src = (int64_t*)m.morsel_ptr;
            int64_t* dst = (int64_t*)((char*)ray_data(result) + out_off * sizeof(int64_t));
            switch (opc) {
                /* Unsigned arithmetic avoids UB on INT64_MIN */
                case OP_NEG: for (int64_t i=0;i<n;i++) dst[i]=(int64_t)(-(uint64_t)src[i]); break;
                case OP_ABS: for (int64_t i=0;i<n;i++) dst[i]=src[i]<0?(int64_t)(-(uint64_t)src[i]):src[i]; break;
                case OP_SIGNUM: for (int64_t i=0;i<n;i++) dst[i]=(src[i]>0)-(src[i]<0); break;
                default:     for (int64_t i=0;i<n;i++) dst[i]=src[i]; break;
            }
            out_off += n;
        }
    } else if (in_type == RAY_I64 && out_type == RAY_F64) {
        while (ew_morsel_next(&m)) {
            int64_t n = m.morsel_len;
            int64_t* src = (int64_t*)m.morsel_ptr;
            double* dst = (double*)ray_data(result) + out_off;
            switch (opc) {
                case OP_NEG:  for (int64_t i=0;i<n;i++) dst[i]=-(double)src[i]; break;
                case OP_SQRT: for (int64_t i=0;i<n;i++) dst[i]=ray_f64_fin(sqrt((double)src[i])); break;
                case OP_LOG:  for (int64_t i=0;i<n;i++) dst[i]=ray_f64_fin(log((double)src[i])); break;
                case OP_EXP:  for (int64_t i=0;i<n;i++) dst[i]=ray_f64_fin(exp((double)src[i])); break;
                case OP_SIN:  for (int64_t i=0;i<n;i++) dst[i]=ray_f64_fin(sin((double)src[i])); break;
                case OP_ASIN: for (int64_t i=0;i<n;i++) dst[i]=ray_f64_fin(asin((double)src[i])); break;
                case OP_COS:  for (int64_t i=0;i<n;i++) dst[i]=ray_f64_fin(cos((double)src[i])); break;
                case OP_ACOS: for (int64_t i=0;i<n;i++) dst[i]=ray_f64_fin(acos((double)src[i])); break;
                case OP_TAN:  for (int64_t i=0;i<n;i++) dst[i]=ray_f64_fin(tan((double)src[i])); break;
                case OP_ATAN: for (int64_t i=0;i<n;i++) dst[i]=ray_f64_fin(atan((double)src[i])); break;
                case OP_RECIPROCAL:
                    for (int64_t i=0;i<n;i++) dst[i]=src[i] != 0 ? ray_f64_fin(1.0 / (double)src[i]) : NULL_F64;
                    break;
                default:      for (int64_t i=0;i<n;i++) dst[i]=(double)src[i]; break;
            }
            out_off += n;
        }
    } else if (out_type == RAY_F64 && (in_type == RAY_I32 || in_type == RAY_I16 ||
                                       in_type == RAY_U8 || in_type == RAY_BOOL)) {
        while (ew_morsel_next(&m)) {
            int64_t n = m.morsel_len;
            double* dst = (double*)ray_data(result) + out_off;
            #define SRC_NARROW_D(i) \
                (in_type == RAY_I32 ? (double)((int32_t*)m.morsel_ptr)[i] : \
                 in_type == RAY_I16 ? (double)((int16_t*)m.morsel_ptr)[i] : \
                                      (double)((uint8_t*)m.morsel_ptr)[i])
            switch (opc) {
                case OP_SQRT:  for (int64_t i=0;i<n;i++){ double v=SRC_NARROW_D(i); dst[i]=ray_f64_fin(sqrt(v)); } break;
                case OP_LOG:   for (int64_t i=0;i<n;i++){ double v=SRC_NARROW_D(i); dst[i]=ray_f64_fin(log(v)); } break;
                case OP_EXP:   for (int64_t i=0;i<n;i++){ double v=SRC_NARROW_D(i); dst[i]=ray_f64_fin(exp(v)); } break;
                case OP_SIN:   for (int64_t i=0;i<n;i++){ double v=SRC_NARROW_D(i); dst[i]=ray_f64_fin(sin(v)); } break;
                case OP_ASIN:  for (int64_t i=0;i<n;i++){ double v=SRC_NARROW_D(i); dst[i]=ray_f64_fin(asin(v)); } break;
                case OP_COS:   for (int64_t i=0;i<n;i++){ double v=SRC_NARROW_D(i); dst[i]=ray_f64_fin(cos(v)); } break;
                case OP_ACOS:  for (int64_t i=0;i<n;i++){ double v=SRC_NARROW_D(i); dst[i]=ray_f64_fin(acos(v)); } break;
                case OP_TAN:   for (int64_t i=0;i<n;i++){ double v=SRC_NARROW_D(i); dst[i]=ray_f64_fin(tan(v)); } break;
                case OP_ATAN:  for (int64_t i=0;i<n;i++){ double v=SRC_NARROW_D(i); dst[i]=ray_f64_fin(atan(v)); } break;
                case OP_RECIPROCAL:
                    for (int64_t i=0;i<n;i++){ double v=SRC_NARROW_D(i); dst[i]=v != 0.0 ? ray_f64_fin(1.0 / v) : NULL_F64; }
                    break;
                default:
                    for (int64_t i=0;i<n;i++) dst[i]=SRC_NARROW_D(i);
                    break;
            }
            #undef SRC_NARROW_D
            out_off += n;
        }
    } else if (opc == OP_SIGNUM && out_type == RAY_I64 &&
               (in_type == RAY_I32 || in_type == RAY_I16 ||
                in_type == RAY_U8 || in_type == RAY_BOOL)) {
        while (ew_morsel_next(&m)) {
            int64_t n = m.morsel_len;
            int64_t* dst = (int64_t*)((char*)ray_data(result) + out_off * sizeof(int64_t));
            if (in_type == RAY_I32) {
                int32_t* src = (int32_t*)m.morsel_ptr;
                for (int64_t i=0;i<n;i++) dst[i]=(src[i]>0)-(src[i]<0);
            } else if (in_type == RAY_I16) {
                int16_t* src = (int16_t*)m.morsel_ptr;
                for (int64_t i=0;i<n;i++) dst[i]=(src[i]>0)-(src[i]<0);
            } else {
                uint8_t* src = (uint8_t*)m.morsel_ptr;
                for (int64_t i=0;i<n;i++) dst[i]=src[i] ? 1 : 0;
            }
            out_off += n;
        }
    } else if (in_type == RAY_I64 && out_type == RAY_BOOL && opc == OP_CAST) {
        {
            /* BOOL has no null: NULL_I64 is not true (#3029). */
            while (ew_morsel_next(&m)) {
                int64_t n = m.morsel_len;
                int64_t* src = (int64_t*)m.morsel_ptr;
                uint8_t* dst = (uint8_t*)((char*)ray_data(result) + out_off);
                for (int64_t i = 0; i < n; i++)
                    dst[i] = (src[i] != 0 && src[i] != NULL_I64) ? 1 : 0;
                out_off += n;
            }
        }
    } else if (opc == OP_NOT) {
        /* `not` is true for zero, and for a null as in the eval path (a null
         * is not true).  Every numeric source width: BOOL / U8 bytes, I16,
         * I32 and the DATE / TIME lanes, I64 and TIMESTAMP, F32, F64. */
        int8_t it = expr_cast_lane_type(in_type);
        if (it != RAY_F64 && it != RAY_F32 && it != RAY_I64 && it != RAY_I32 &&
            it != RAY_I16 && it != RAY_U8 && it != RAY_BOOL) {
            return EW_UNARY_NOT;
        }
        while (ew_morsel_next(&m)) {
            int64_t n = m.morsel_len;
            uint8_t* dst = (uint8_t*)((char*)ray_data(result) + out_off);
            if (it == RAY_F64) {
                const double* src = (const double*)m.morsel_ptr;
                for (int64_t i = 0; i < n; i++) dst[i] = !(src[i] != 0.0 && src[i] == src[i]);
            } else if (it == RAY_F32) {
                const float* src = (const float*)m.morsel_ptr;
                for (int64_t i = 0; i < n; i++) dst[i] = !(src[i] != 0.0f && src[i] == src[i]);
            } else if (it == RAY_I64) {
                const int64_t* src = (const int64_t*)m.morsel_ptr;
                for (int64_t i = 0; i < n; i++) dst[i] = src[i] == 0 || src[i] == NULL_I64;
            } else if (it == RAY_I32) {
                const int32_t* src = (const int32_t*)m.morsel_ptr;
                for (int64_t i = 0; i < n; i++) dst[i] = src[i] == 0 || src[i] == NULL_I32;
            } else if (it == RAY_I16) {
                const int16_t* src = (const int16_t*)m.morsel_ptr;
                for (int64_t i = 0; i < n; i++) dst[i] = src[i] == 0 || src[i] == NULL_I16;
            } else {
                const uint8_t* src = (const uint8_t*)m.morsel_ptr;
                for (int64_t i = 0; i < n; i++) dst[i] = !src[i];
            }
            out_off += n;
        }
    } else if ((opc == OP_NEG || opc == OP_ABS) && in_type == out_type &&
               (in_type == RAY_I32 || in_type == RAY_I16)) {
        /* neg / abs over a narrow integer keeps its width and wraps there,
         * as the builtins do.  Without this arm the result was allocated
         * and never written (a query that fell back here, e.g. once the
         * fused program ran out of registers, read garbage). */
        while (ew_morsel_next(&m)) {
            int64_t n = m.morsel_len;
            if (in_type == RAY_I32) {
                const int32_t* src = (const int32_t*)m.morsel_ptr;
                int32_t* dst = (int32_t*)ray_data(result) + out_off;
                if (opc == OP_NEG) for (int64_t i = 0; i < n; i++) dst[i] = (int32_t)(0u - (uint32_t)src[i]);
                else for (int64_t i = 0; i < n; i++) dst[i] = src[i] < 0 ? (int32_t)(0u - (uint32_t)src[i]) : src[i];
            } else {
                const int16_t* src = (const int16_t*)m.morsel_ptr;
                int16_t* dst = (int16_t*)ray_data(result) + out_off;
                if (opc == OP_NEG) for (int64_t i = 0; i < n; i++) dst[i] = (int16_t)(uint16_t)(0u - (uint16_t)src[i]);
                else for (int64_t i = 0; i < n; i++) dst[i] = src[i] < 0 ? (int16_t)(uint16_t)(0u - (uint16_t)src[i]) : src[i];
            }
            out_off += n;
        }
    } else if (opc == OP_CAST && in_type == RAY_F32 &&
               (out_type == RAY_I32 || out_type == RAY_I16 ||
                out_type == RAY_U8 || out_type == RAY_BOOL)) {
        /* F32 to a narrow type: as the F64 arm below, through double. */
        size_t osz = ray_elem_size(out_type);
        while (ew_morsel_next(&m)) {
            int64_t n = m.morsel_len;
            const float* src = (const float*)m.morsel_ptr;
            char* dst = (char*)ray_data(result) + (size_t)out_off * osz;
            for (int64_t i = 0; i < n; i++) {
                double v = (double)src[i];
                if (out_type == RAY_I32)      ((int32_t*)dst)[i] = ray_cast_f64_to_i32_null(v);
                else if (out_type == RAY_I16) ((int16_t*)dst)[i] = ray_cast_f64_to_i16_null(v);
                else if (out_type == RAY_U8)  ((uint8_t*)dst)[i] = ray_cast_f64_to_u8_null(v);
                else                          ((uint8_t*)dst)[i] = ray_cast_f64_to_bool_null(v);
            }
            out_off += n;
        }
    } else if (opc == OP_CAST && (out_type == RAY_I32 || out_type == RAY_I16 ||
                                  out_type == RAY_U8 || out_type == RAY_BOOL) &&
               (expr_cast_lane_type(in_type) == RAY_I32 || in_type == RAY_I16 ||
                in_type == RAY_U8 || in_type == RAY_BOOL) &&
               expr_cast_lane_type(in_type) != expr_cast_lane_type(out_type)) {
        /* Narrow to narrow: the arms below widen a narrow source to I64 or
         * F64 only, and wrote 8-byte doubles into these narrower targets. */
        int8_t it = expr_cast_lane_type(in_type);
        size_t osz = ray_elem_size(out_type);
        while (ew_morsel_next(&m)) {
            int64_t n = m.morsel_len;
            char* dst = (char*)ray_data(result) + (size_t)out_off * osz;
            for (int64_t i = 0; i < n; i++) {
                int64_t v = it == RAY_I32 ? (int64_t)((const int32_t*)m.morsel_ptr)[i]
                          : it == RAY_I16 ? (int64_t)((const int16_t*)m.morsel_ptr)[i]
                          :                 (int64_t)((const uint8_t*)m.morsel_ptr)[i];
                if (out_type == RAY_I32)      ((int32_t*)dst)[i] = (int32_t)v;
                else if (out_type == RAY_I16) ((int16_t*)dst)[i] = (int16_t)v;
                else if (out_type == RAY_U8)  ((uint8_t*)dst)[i] = (uint8_t)v;
                else /* BOOL: a null sentinel is not true (#3029). */
                    ((uint8_t*)dst)[i] = v != 0 && !(it == RAY_I32 && v == NULL_I32) &&
                                         !(it == RAY_I16 && v == NULL_I16);
            }
            out_off += n;
        }
    } else if (opc == OP_CAST) {
        /* A temporal target or source is its lane type (TIMESTAMP ≡ I64,
         * DATE / TIME ≡ I32); an equal-lane cast is a retag copy. */
        int8_t it = expr_cast_lane_type(in_type);
        int8_t ot = expr_cast_lane_type(out_type);
        if (it == ot) {
            size_t esz = ray_elem_size(ot);
            while (ew_morsel_next(&m)) {
                int64_t n = m.morsel_len;
                memcpy((char*)ray_data(result) + (size_t)out_off * esz,
                       m.morsel_ptr, (size_t)n * esz);
                out_off += n;
            }
        } else
        /* CAST from narrow integer types (I32/I16/U8/BOOL) to I64/F64.
         * The lane types are loop-invariant; select the typed read outside
         * the loop. */
        if (it == RAY_I32) {
            if (ot == RAY_I64) {
                while (ew_morsel_next(&m)) {
                    int64_t n = m.morsel_len;
                    int32_t* src = (int32_t*)m.morsel_ptr;
                    int64_t* dst = (int64_t*)((char*)ray_data(result) + out_off * sizeof(int64_t));
                    for (int64_t i = 0; i < n; i++) dst[i] = (int64_t)src[i];
                    out_off += n;
                }
            } else {
                while (ew_morsel_next(&m)) {
                    int64_t n = m.morsel_len;
                    int32_t* src = (int32_t*)m.morsel_ptr;
                    double* dst = (double*)ray_data(result) + out_off;
                    for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i];
                    out_off += n;
                }
            }
        } else if (it == RAY_I16) {
            if (ot == RAY_I64) {
                while (ew_morsel_next(&m)) {
                    int64_t n = m.morsel_len;
                    int16_t* src = (int16_t*)m.morsel_ptr;
                    int64_t* dst = (int64_t*)((char*)ray_data(result) + out_off * sizeof(int64_t));
                    for (int64_t i = 0; i < n; i++) dst[i] = (int64_t)src[i];
                    out_off += n;
                }
            } else {
                while (ew_morsel_next(&m)) {
                    int64_t n = m.morsel_len;
                    int16_t* src = (int16_t*)m.morsel_ptr;
                    double* dst = (double*)ray_data(result) + out_off;
                    for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i];
                    out_off += n;
                }
            }
        } else if (it == RAY_U8 || it == RAY_BOOL) {
            if (ot == RAY_I64) {
                while (ew_morsel_next(&m)) {
                    int64_t n = m.morsel_len;
                    uint8_t* src = (uint8_t*)m.morsel_ptr;
                    int64_t* dst = (int64_t*)((char*)ray_data(result) + out_off * sizeof(int64_t));
                    for (int64_t i = 0; i < n; i++) dst[i] = (int64_t)src[i];
                    out_off += n;
                }
            } else {
                while (ew_morsel_next(&m)) {
                    int64_t n = m.morsel_len;
                    uint8_t* src = (uint8_t*)m.morsel_ptr;
                    double* dst = (double*)ray_data(result) + out_off;
                    for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i];
                    out_off += n;
                }
            }
        } else if (it == RAY_I64) {
            /* Narrowing I64 → I32/I16/U8/BOOL: truncate.  An I64 input to F64
             * took the branch above, but a TIMESTAMP one arrives here; with no
             * F64 arm it left the result unwritten (#1573). */
            if (ot == RAY_F64) {
                while (ew_morsel_next(&m)) {
                    int64_t n = m.morsel_len;
                    int64_t* src = (int64_t*)m.morsel_ptr;
                    double* dst = (double*)ray_data(result) + out_off;
                    for (int64_t i = 0; i < n; i++) dst[i] = (double)src[i];
                    out_off += n;
                }
            } else if (ot == RAY_I32) {
                while (ew_morsel_next(&m)) {
                    int64_t n = m.morsel_len;
                    int64_t* src = (int64_t*)m.morsel_ptr;
                    int32_t* dst = (int32_t*)((char*)ray_data(result) + out_off * sizeof(int32_t));
                    for (int64_t i = 0; i < n; i++) dst[i] = (int32_t)src[i];
                    out_off += n;
                }
            } else if (ot == RAY_I16) {
                while (ew_morsel_next(&m)) {
                    int64_t n = m.morsel_len;
                    int64_t* src = (int64_t*)m.morsel_ptr;
                    int16_t* dst = (int16_t*)((char*)ray_data(result) + out_off * sizeof(int16_t));
                    for (int64_t i = 0; i < n; i++) dst[i] = (int16_t)src[i];
                    out_off += n;
                }
            } else if (ot == RAY_U8 || ot == RAY_BOOL) {
                while (ew_morsel_next(&m)) {
                    int64_t n = m.morsel_len;
                    int64_t* src = (int64_t*)m.morsel_ptr;
                    uint8_t* dst = (uint8_t*)((char*)ray_data(result) + out_off);
                    /* BOOL: collapse non-zero to 1, NULL_I64 is not true
                     * (#3029); U8: low byte. */
                    if (ot == RAY_BOOL)
                        for (int64_t i = 0; i < n; i++) dst[i] = (src[i] != 0 && src[i] != NULL_I64) ? 1 : 0;
                    else
                        for (int64_t i = 0; i < n; i++) dst[i] = (uint8_t)src[i];
                    out_off += n;
                }
            }
        } else if (it == RAY_F64) {
            /* Narrowing F64 → I32/I16/U8/BOOL: float truncation. */
            if (ot == RAY_I32) {
                while (ew_morsel_next(&m)) {
                    int64_t n = m.morsel_len;
                    double* src = (double*)m.morsel_ptr;
                    int32_t* dst = (int32_t*)((char*)ray_data(result) + out_off * sizeof(int32_t));
                    for (int64_t i = 0; i < n; i++) dst[i] = ray_cast_f64_to_i32_null(src[i]);
                    out_off += n;
                }
            } else if (ot == RAY_I16) {
                while (ew_morsel_next(&m)) {
                    int64_t n = m.morsel_len;
                    double* src = (double*)m.morsel_ptr;
                    int16_t* dst = (int16_t*)((char*)ray_data(result) + out_off * sizeof(int16_t));
                    for (int64_t i = 0; i < n; i++) dst[i] = ray_cast_f64_to_i16_null(src[i]);
                    out_off += n;
                }
            } else if (ot == RAY_U8 || ot == RAY_BOOL) {
                while (ew_morsel_next(&m)) {
                    int64_t n = m.morsel_len;
                    double* src = (double*)m.morsel_ptr;
                    uint8_t* dst = (uint8_t*)((char*)ray_data(result) + out_off);
                    if (ot == RAY_BOOL)
                        /* Non-zero values become true; NaN (null) false. */
                        for (int64_t i = 0; i < n; i++)
                            dst[i] = ray_cast_f64_to_bool_null(src[i]);
                    else
                        for (int64_t i = 0; i < n; i++) dst[i] = ray_cast_f64_to_u8_null(src[i]);
                    out_off += n;
                }
            }
        }
    } else {
        /* No kernel for this input: the result was never written.  A value
         * of a type the node was not planned for (a text column where a
         * number was planned) raises as the builtin does. */
        return EW_UNARY_NONE;
    }
    return EW_UNARY_OK;
}

/* Inner loop for binary element-wise string comparison over [start, end) */
static void binary_range_str(ray_op_t* op, ray_t* lhs, ray_t* rhs, ray_t* result,
                             bool l_scalar, bool r_scalar,
                             int64_t start, int64_t end) {
    uint8_t* dst = (uint8_t*)ray_data(result) + start;
    int64_t n = end - start;
    uint16_t opc = op->opcode;

    const ray_str_t* l_elems = NULL;
    const ray_str_t* r_elems = NULL;
    const char* l_pool = NULL;
    const char* r_pool = NULL;
    if (!l_scalar) { str_resolve(lhs, &l_elems, &l_pool); l_elems += start; }
    if (!r_scalar) { str_resolve(rhs, &r_elems, &r_pool); r_elems += start; }

    /* For scalar side, build a single ray_str_t */
    // cppcheck-suppress UnionZeroInit // the first member, {len, data[12]}, is all 16 bytes of the union
    ray_str_t l_scalar_elem = {0}, r_scalar_elem = {0};
    const char* l_scalar_pool = NULL;
    const char* r_scalar_pool = NULL;
    if (l_scalar) {
        atom_to_str_t(lhs, &l_scalar_elem, &l_scalar_pool);
        l_elems = &l_scalar_elem;
    }
    if (r_scalar) {
        atom_to_str_t(rhs, &r_scalar_elem, &r_scalar_pool);
        r_elems = &r_scalar_elem;
    }

    /* Fast path: EQ/NE against the empty-string constant — a string equals ""
     * iff len==0.  Evaluate as a length check; no pointer deref or memcmp.
     * Results are byte-identical to the general STR_CMP_LOOP path. */
    if ((opc == OP_EQ || opc == OP_NE) &&
        ((l_scalar && !r_scalar && l_scalar_elem.len == 0) ||
         (r_scalar && !l_scalar && r_scalar_elem.len == 0))) {
        const ray_str_t* vec = l_scalar ? r_elems : l_elems;
        bool is_eq = (opc == OP_EQ);
        for (int64_t i = 0; i < n; i++)
            dst[i] = (uint8_t)((vec[i].len == 0) == is_eq);
        return;
    }

    /* Resolve final element pointers and pool pointers outside the loop.
     * For scalar sides the element pointer is fixed; for vector sides it
     * advances with i.  Use step_l / step_r (0 or 1) to avoid per-element
     * ternaries on l_scalar / r_scalar. */
    const ray_str_t* la = l_scalar ? l_elems            : l_elems;   /* base */
    const ray_str_t* lb = r_scalar ? r_elems            : r_elems;
    const char*      pa = l_scalar ? l_scalar_pool      : l_pool;
    const char*      pb = r_scalar ? r_scalar_pool      : r_pool;
    int step_l = l_scalar ? 0 : 1;
    int step_r = r_scalar ? 0 : 1;

    /* Hoist opc outside the loop — one tight loop per comparison opcode. */
#define STR_CMP_LOOP(expr)                                          \
    do {                                                            \
        for (int64_t i = 0; i < n; i++) {                          \
            const ray_str_t* a = la + i * step_l;                  \
            const ray_str_t* b = lb + i * step_r;                  \
            dst[i] = (uint8_t)(expr);                              \
        }                                                           \
    } while (0)

    switch (opc) {
        case OP_EQ: STR_CMP_LOOP(ray_str_t_eq(a, pa, b, pb));       break;
        case OP_NE: STR_CMP_LOOP(!ray_str_t_eq(a, pa, b, pb));      break;
        case OP_LT: STR_CMP_LOOP(ray_str_t_cmp(a, pa, b, pb) < 0);  break;
        case OP_LE: STR_CMP_LOOP(ray_str_t_cmp(a, pa, b, pb) <= 0); break;
        case OP_GT: STR_CMP_LOOP(ray_str_t_cmp(a, pa, b, pb) > 0);  break;
        case OP_GE: STR_CMP_LOOP(ray_str_t_cmp(a, pa, b, pb) >= 0); break;
        default: for (int64_t i = 0; i < n; i++) dst[i] = 0; break;
    }
#undef STR_CMP_LOOP
}

/* Context for parallel RAY_STR binary dispatch */
typedef struct {
    ray_op_t* op;
    ray_t*    lhs;
    ray_t*    rhs;
    ray_t*    result;
    bool     l_scalar;
    bool     r_scalar;
} par_binary_str_ctx_t;

static void par_binary_str_fn(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    par_binary_str_ctx_t* c = (par_binary_str_ctx_t*)ctx;
    binary_range_str(c->op, c->lhs, c->rhs, c->result,
                     c->l_scalar, c->r_scalar, start, end);
}

/* Inner loop for binary element-wise over a range [start, end) */
/* rdata is the result's data pointer, resolved ONCE by the caller on the
 * dispatching thread.  Workers must not call ray_data(result) themselves:
 * that reads result->attrs to test the slice bit, which races (per TSan)
 * with the relaxed-atomic OR of HAS_NULLS other workers perform below.
 * The pointer is stable for the whole op, so resolving it up front is
 * both correct and one fewer branch per morsel. */
/* Integer-family vector types the typed BOOL comparison kernels in binary_range
 * read directly: no SYM (its ids are a domain, not a value), no BOOL. */
#define BR_INT_VEC(t) ((t) == RAY_I64 || (t) == RAY_TIMESTAMP || (t) == RAY_I32 || \
                       (t) == RAY_DATE || (t) == RAY_TIME || (t) == RAY_I16 || (t) == RAY_U8)

/* A byte column against a scalar that fits a byte. Its own function, with the
 * source and destination restrict-qualified: inside binary_range both are
 * uint8_t* the compiler cannot prove disjoint, and whether it vectorises the
 * loop then depends on the rest of that function. */
__attribute__((noinline)) static void br_u8_scalar(const uint8_t* restrict d, uint8_t* restrict o,
                                                   int64_t n, uint8_t cvt, uint16_t opc) {
    switch (opc) {
    case OP_EQ: for (int64_t i = 0; i < n; i++) o[i] = (d[i] == cvt); break;
    case OP_NE: for (int64_t i = 0; i < n; i++) o[i] = (d[i] != cvt); break;
    case OP_LT: for (int64_t i = 0; i < n; i++) o[i] = (d[i] <  cvt); break;
    case OP_LE: for (int64_t i = 0; i < n; i++) o[i] = (d[i] <= cvt); break;
    case OP_GT: for (int64_t i = 0; i < n; i++) o[i] = (d[i] >  cvt); break;
    case OP_GE: for (int64_t i = 0; i < n; i++) o[i] = (d[i] >= cvt); break;
    }
}

#ifdef DEBUG
_Atomic(uint64_t) ray_narrow_left_ranges;
#endif

static void binary_range(ray_op_t* op, int8_t out_type,
                         ray_t* lhs, ray_t* rhs, ray_t* result, void* rdata,
                         bool l_scalar, bool r_scalar,
                         double l_f64, double r_f64,
                         int64_t l_i64, int64_t r_i64,
                         int64_t start, int64_t end) {
    uint8_t out_esz = ray_elem_size(out_type);
    void* dst = (char*)rdata + start * out_esz;
    int64_t n = end - start;

    /* Fast path: integer-family column vs integer scalar → bool comparison.
     * The generic LV_READ/RV_READ macro chain below converts every operand
     * to double then back to int64, killing autovectorisation and burning
     * cycles on SYM-column-vs-resolved-sym-id comparisons (Q11's
     * (!= MobilePhoneModel "") = 15 ms vs ~1 ms on the typed-pointer
     * path).  Specialise on column width here so the inner loop reduces
     * to a typed pointer dereference + compare + store. */
    /* The scalar must be integer-family too: a float scalar (an aggregate
     * such as (avg col), or any computed F64 atom / 1-elem vec) was decoded
     * into r_f64 by the caller and r_i64 is still 0, so this kernel would
     * compare every row against 0 (#694).  Float scalars take the generic
     * BOOL path below, which promotes both sides to double. */
    bool r_scalar_float = rhs->type == -RAY_F64 || rhs->type == -RAY_F32 ||
                          rhs->type ==  RAY_F64 || rhs->type ==  RAY_F32;
    if (out_type == RAY_BOOL && !l_scalar && r_scalar && !r_scalar_float &&
        (op->opcode == OP_EQ || op->opcode == OP_NE ||
         op->opcode == OP_LT || op->opcode == OP_LE ||
         op->opcode == OP_GT || op->opcode == OP_GE) &&
        (lhs->type == RAY_I64 || lhs->type == RAY_TIMESTAMP ||
         lhs->type == RAY_I32 || lhs->type == RAY_DATE   ||
         lhs->type == RAY_TIME || lhs->type == RAY_I16   ||
         lhs->type == RAY_BOOL || lhs->type == RAY_U8    ||
         RAY_IS_SYM(lhs->type)))
    {
        int64_t l_off = start;
        void* l_data = resolve_vec_data(lhs, &l_off);
        uint8_t l_esz = ray_sym_elem_size(lhs->type, lhs->attrs);
        const uint8_t* lbase = (const uint8_t*)l_data + l_off * l_esz;
        uint8_t* odst = (uint8_t*)dst;
        int64_t cv = r_i64;
        uint16_t opc = op->opcode;

        #define BR_FAST(T, READ_T)                                              \
            do {                                                                \
                const T* d = (const T*)lbase;                                   \
                T cvt = (T)cv;                                                  \
                switch (opc) {                                                  \
                case OP_EQ: for (int64_t i = 0; i < n; i++) odst[i] = (READ_T == cvt); break; \
                case OP_NE: for (int64_t i = 0; i < n; i++) odst[i] = (READ_T != cvt); break; \
                case OP_LT: for (int64_t i = 0; i < n; i++) odst[i] = (READ_T <  cvt); break; \
                case OP_LE: for (int64_t i = 0; i < n; i++) odst[i] = (READ_T <= cvt); break; \
                case OP_GT: for (int64_t i = 0; i < n; i++) odst[i] = (READ_T >  cvt); break; \
                case OP_GE: for (int64_t i = 0; i < n; i++) odst[i] = (READ_T >= cvt); break; \
                }                                                               \
            } while (0)

        /* A non-SYM integer column of a narrower width than its scalar (a U8
         * column against an I64 literal) whose scalar does not fit the column
         * compares in int64: casting the scalar down to the column's width
         * would wrap it, (== u8col 300) matching the rows equal to 44. A
         * scalar that fits takes BR_FAST, the native-width compare, which has
         * twice or four times the lanes. */
        #define BR_FAST_WIDE(T)                                                 \
            do {                                                                \
                const T* d = (const T*)lbase;                                   \
                switch (opc) {                                                  \
                case OP_EQ: for (int64_t i = 0; i < n; i++) odst[i] = ((int64_t)d[i] == cv); break; \
                case OP_NE: for (int64_t i = 0; i < n; i++) odst[i] = ((int64_t)d[i] != cv); break; \
                case OP_LT: for (int64_t i = 0; i < n; i++) odst[i] = ((int64_t)d[i] <  cv); break; \
                case OP_LE: for (int64_t i = 0; i < n; i++) odst[i] = ((int64_t)d[i] <= cv); break; \
                case OP_GT: for (int64_t i = 0; i < n; i++) odst[i] = ((int64_t)d[i] >  cv); break; \
                case OP_GE: for (int64_t i = 0; i < n; i++) odst[i] = ((int64_t)d[i] >= cv); break; \
                }                                                               \
            } while (0)

        if (l_esz == 8) {
            if (RAY_IS_SYM(lhs->type)) {
                BR_FAST(int64_t, d[i]);
            } else if (lhs->type == RAY_I64 || lhs->type == RAY_TIMESTAMP) {
                BR_FAST(int64_t, d[i]);
            }
            return;
        } else if (l_esz == 4) {
            /* SYM W32 stores unsigned IDs; for EQ/NE the unsigned compare
             * gives the same result as the signed compare against r_i64
             * (truncated to 32-bit). Ordered SYM/SYM and SYM/STR
             * comparisons go to exec_sym_order; the raw ordered arm is
             * retained for mixed SYM/numeric DAG operands. */
            if (RAY_IS_SYM(lhs->type)) {
                if (opc == OP_EQ || opc == OP_NE) {
                    const uint32_t* d = (const uint32_t*)lbase;
                    uint32_t cvu = (uint32_t)cv;
                    if (opc == OP_EQ)
                        for (int64_t i = 0; i < n; i++) odst[i] = (d[i] == cvu);
                    else
                        for (int64_t i = 0; i < n; i++) odst[i] = (d[i] != cvu);
                    return;
                }
                BR_FAST(uint32_t, (int64_t)d[i]);
            } else {
                if (cv >= INT32_MIN && cv <= INT32_MAX) BR_FAST(int32_t, d[i]);
                else BR_FAST_WIDE(int32_t);
            }
            return;
        } else if (l_esz == 2) {
            if (RAY_IS_SYM(lhs->type)) {
                BR_FAST(uint16_t, (int64_t)d[i]);
            } else {
                if (cv >= INT16_MIN && cv <= INT16_MAX) BR_FAST(int16_t, d[i]);
                else BR_FAST_WIDE(int16_t);
            }
            return;
        } else if (l_esz == 1) {
            if (cv >= 0 && cv <= UINT8_MAX) br_u8_scalar((const uint8_t*)lbase, odst, n, (uint8_t)cv, opc);
            else BR_FAST_WIDE(uint8_t);
            return;
        }
        #undef BR_FAST
        #undef BR_FAST_WIDE
    }

    /* Fast path: float or integer column against a float scalar (or a float
     * column against an integer scalar) → bool comparison, in double.  The
     * generic float arm below reads the scalar through the whole reader chain
     * for every row (0.31 ms per million rows, 2.5x the vector-vector one).
     * Null-as-minimum, with the scalar not null: a NaN column cell (the F64 /
     * F32 null) is smaller than every value, so it is true for < and <= and
     * false for the rest except <>; integer null sentinels are corrected by the
     * caller's null pass, as for the other kernels.  A null scalar keeps the
     * generic arm. */
    if (out_type == RAY_BOOL && !l_scalar && r_scalar &&
        (op->opcode == OP_EQ || op->opcode == OP_NE ||
         op->opcode == OP_LT || op->opcode == OP_LE ||
         op->opcode == OP_GT || op->opcode == OP_GE) &&
        (lhs->type == RAY_F64 || lhs->type == RAY_F32 ||
         (BR_INT_VEC(lhs->type) && r_scalar_float)))
    {
        double sv = r_scalar_float ? r_f64 : (double)r_i64;
        if (sv == sv) {
            int64_t l_off = start;
            void* l_data = resolve_vec_data(lhs, &l_off);
            uint8_t l_esz = ray_elem_size(lhs->type);
            /* a void* base: it is read as double and float as well as integers */
            const void* lbase = (const char*)l_data + l_off * l_esz;
            uint8_t* odst = (uint8_t*)dst;
            uint16_t opc = op->opcode;

            #define BR_FS(T)                                                    \
                do {                                                            \
                    const T* d = (const T*)lbase;                               \
                    switch (opc) {                                              \
                    case OP_EQ: for (int64_t i = 0; i < n; i++) odst[i] = ((double)d[i] == sv); break; \
                    case OP_NE: for (int64_t i = 0; i < n; i++) { double x = (double)d[i]; odst[i] = (x != sv); } break; \
                    case OP_LT: for (int64_t i = 0; i < n; i++) { double x = (double)d[i]; odst[i] = (x != x) | (x < sv); } break; \
                    case OP_LE: for (int64_t i = 0; i < n; i++) { double x = (double)d[i]; odst[i] = (x != x) | (x <= sv); } break; \
                    case OP_GT: for (int64_t i = 0; i < n; i++) odst[i] = ((double)d[i] >  sv); break; \
                    case OP_GE: for (int64_t i = 0; i < n; i++) odst[i] = ((double)d[i] >= sv); break; \
                    }                                                           \
                } while (0)

            if (lhs->type == RAY_F64)                     BR_FS(double);
            else if (lhs->type == RAY_F32)                BR_FS(float);
            else if (l_esz == 8)                          BR_FS(int64_t);
            else if (l_esz == 4)                          BR_FS(int32_t);
            else if (l_esz == 2)                          BR_FS(int16_t);
            else                                          BR_FS(uint8_t);
            #undef BR_FS
            return;
        }
    }

    /* Fast path: integer-family vector against integer-family vector (any
     * widths) → bool comparison.  The generic chain below reads every operand
     * through a run of per-element pointer tests, 2.7 - 4.3 ns per row; here a
     * pair of equal widths is one typed loop, and unequal widths are widened
     * to int64 a block at a time so the compare is still one typed loop.
     * Null rows are fixed up by the caller afterwards, as for the scalar
     * path above. */
    if (out_type == RAY_BOOL && !l_scalar && !r_scalar &&
        (op->opcode == OP_EQ || op->opcode == OP_NE ||
         op->opcode == OP_LT || op->opcode == OP_LE ||
         op->opcode == OP_GT || op->opcode == OP_GE) &&
        BR_INT_VEC(lhs->type) && BR_INT_VEC(rhs->type))
    {
        int64_t l_off = start, r_off = start;
        void* l_data = resolve_vec_data(lhs, &l_off);
        void* r_data = resolve_vec_data(rhs, &r_off);
        uint8_t l_esz = ray_elem_size(lhs->type), r_esz = ray_elem_size(rhs->type);
        const uint8_t* lbase = (const uint8_t*)l_data + l_off * l_esz;
        const uint8_t* rbase = (const uint8_t*)r_data + r_off * r_esz;
        uint8_t* odst = (uint8_t*)dst;
        uint16_t opc = op->opcode;

        #define BR_VV(T, A, B, OFF)                                             \
            do {                                                                \
                const T* a_ = (A); const T* b_ = (B);                           \
                uint8_t* o_ = odst + (OFF);                                     \
                int64_t m_ = cnt_;                                              \
                switch (opc) {                                                  \
                case OP_EQ: for (int64_t i = 0; i < m_; i++) o_[i] = (a_[i] == b_[i]); break; \
                case OP_NE: for (int64_t i = 0; i < m_; i++) o_[i] = (a_[i] != b_[i]); break; \
                case OP_LT: for (int64_t i = 0; i < m_; i++) o_[i] = (a_[i] <  b_[i]); break; \
                case OP_LE: for (int64_t i = 0; i < m_; i++) o_[i] = (a_[i] <= b_[i]); break; \
                case OP_GT: for (int64_t i = 0; i < m_; i++) o_[i] = (a_[i] >  b_[i]); break; \
                case OP_GE: for (int64_t i = 0; i < m_; i++) o_[i] = (a_[i] >= b_[i]); break; \
                }                                                               \
            } while (0)

        if (l_esz == r_esz) {
            int64_t cnt_ = n;
            if (l_esz == 8)      BR_VV(int64_t, (const int64_t*)lbase, (const int64_t*)rbase, 0);
            else if (l_esz == 4) BR_VV(int32_t, (const int32_t*)lbase, (const int32_t*)rbase, 0);
            else if (l_esz == 2) BR_VV(int16_t, (const int16_t*)lbase, (const int16_t*)rbase, 0);
            else                 BR_VV(uint8_t, (const uint8_t*)lbase, (const uint8_t*)rbase, 0);
        } else {
            int64_t abuf[1024], bbuf[1024];
            for (int64_t k = 0; k < n; k += 1024) {
                int64_t cnt_ = n - k < 1024 ? n - k : 1024;
                const int64_t* a_p; const int64_t* b_p;
                if (l_esz == 8) a_p = (const int64_t*)lbase + k;
                else {
                    for (int64_t i = 0; i < cnt_; i++)
                        abuf[i] = l_esz == 4 ? (int64_t)((const int32_t*)lbase)[k + i]
                                : l_esz == 2 ? (int64_t)((const int16_t*)lbase)[k + i]
                                :              (int64_t)lbase[k + i];
                    a_p = abuf;
                }
                if (r_esz == 8) b_p = (const int64_t*)rbase + k;
                else {
                    for (int64_t i = 0; i < cnt_; i++)
                        bbuf[i] = r_esz == 4 ? (int64_t)((const int32_t*)rbase)[k + i]
                                : r_esz == 2 ? (int64_t)((const int16_t*)rbase)[k + i]
                                :              (int64_t)rbase[k + i];
                    b_p = bbuf;
                }
                BR_VV(int64_t, a_p, b_p, k);
            }
        }
        #undef BR_VV
        return;
    }

    /* Even non-null operands can wrap to the output-width null payload. Reduce while
     * storing, without a second column pass or a per-row metadata update. */
#define BR_WRAP(T, TYPE, NIL, L, OP, R) do {                                           \
        int any = 0;                                                        \
        for (int64_t i = 0; i < n; i++) {                                   \
            T v = (T)((uint64_t)(L) OP (uint64_t)(R));                      \
            odst[i] = v;                                                    \
            any |= (v == (NIL));                                            \
        }                                                                   \
        if (out_type == (TYPE) && any)                                       \
            __atomic_fetch_or(&result->attrs, RAY_ATTR_HAS_NULLS,           \
                                   __ATOMIC_RELAXED);                       \
    } while (0)

    /* Fast path: integer-vec vs integer-scalar arithmetic with
     * matching output type (e.g. (- ClientIP 1) → I32 from I32 col).
     * Same motivation as the BOOL fast path: the LV_READ macro chain
     * downcasts to double then back, killing autovec.  Specialise on
     * width here so the inner loop reduces to typed pointer
     * dereferences.  Only safe when lhs type == out type so no
     * narrowing or promotion is needed.  Hits Q36's `(- col const)`
     * derived columns hard (3 of them × 5 M rows). */
    if (!l_scalar && r_scalar &&
        (op->opcode == OP_ADD || op->opcode == OP_SUB ||
         op->opcode == OP_MUL || op->opcode == OP_MIN2 ||
         op->opcode == OP_MAX2) &&
        lhs->type == out_type &&
        (out_type == RAY_I64 || out_type == RAY_TIMESTAMP ||
         out_type == RAY_I32 || out_type == RAY_DATE || out_type == RAY_TIME ||
         out_type == RAY_I16))
    {
        int64_t l_off = start;
        void* l_data = resolve_vec_data(lhs, &l_off);
        uint8_t l_esz = ray_sym_elem_size(lhs->type, lhs->attrs);
        const uint8_t* lbase = (const uint8_t*)l_data + l_off * l_esz;
        int64_t cv = r_i64;
        uint16_t opc = op->opcode;

        #define BR_AR_FAST(T, TYPE, NIL) do {                                          \
            const T* d = (const T*)lbase;                                   \
            T* odst = (T*)dst;                                              \
            T cvt = (T)cv;                                                  \
            switch (opc) {                                                  \
            case OP_ADD:  BR_WRAP(T, TYPE, NIL, d[i], +, cvt); break; \
            case OP_SUB:  BR_WRAP(T, TYPE, NIL, d[i], -, cvt); break; \
            case OP_MUL:  BR_WRAP(T, TYPE, NIL, d[i], *, cvt); break; \
            case OP_MIN2: for (int64_t i = 0; i < n; i++) odst[i] = d[i] < cvt ? d[i] : cvt; break; \
            case OP_MAX2: for (int64_t i = 0; i < n; i++) odst[i] = d[i] > cvt ? d[i] : cvt; break; \
            }                                                               \
        } while (0)

        if (l_esz == 8) { BR_AR_FAST(int64_t, RAY_I64, NULL_I64); return; }
        if (l_esz == 4) { BR_AR_FAST(int32_t, RAY_I32, NULL_I32); return; }
        if (l_esz == 2) { BR_AR_FAST(int16_t, RAY_I16, NULL_I16); return; }
        #undef BR_AR_FAST
    }


    /* Pointers into source data at offset start */
    double* lp_f64 = NULL; float* lp_f32 = NULL;
    int64_t* lp_i64 = NULL; uint8_t* lp_bool = NULL;
    double* rp_f64 = NULL; float* rp_f32 = NULL;
    int64_t* rp_i64 = NULL; uint8_t* rp_bool = NULL;

    int32_t* lp_i32 = NULL; uint32_t* lp_u32 = NULL; int16_t* lp_i16 = NULL;
    int32_t* rp_i32 = NULL; uint32_t* rp_u32 = NULL; int16_t* rp_i16 = NULL;

    /* SYM index scratch — needed ONLY by narrow-width (W8/W16) or cross-domain
     * SYM columns.  Allocated lazily on the heap (freed at `done:`) rather than
     * as a stack VLA: a caller can hand a worker a range far larger than a
     * page, so an n-sized stack array would overflow the worker stack.  Non-SYM ops (the common case)
     * allocate nothing. */
    int64_t* lsym_buf = NULL;
    int64_t* rsym_buf = NULL;
    /* sym-domain Phase 2: SYM column vs SYM column across DIFFERENT
     * domains cannot compare raw indices — re-express the rhs cells in
     * the lhs's domain via the buffer path (absent → -1: equals no lhs
     * id).  Same-domain columns (the only pre-flip case) keep the
     * direct typed-pointer fast paths — byte-identical. */
    bool sym_xlate = !l_scalar && !r_scalar &&
                     RAY_IS_SYM(lhs->type) && RAY_IS_SYM(rhs->type) &&
                     ray_sym_vec_domain(lhs) != ray_sym_vec_domain(rhs);
    if (!l_scalar) {
        int64_t l_off = start;
        void* l_data = resolve_vec_data(lhs, &l_off);
        void* lbase = (char*)l_data + l_off * ray_sym_elem_size(lhs->type, lhs->attrs);
        if (lhs->type == RAY_F64) lp_f64 = (double*)lbase;
        else if (lhs->type == RAY_F32) lp_f32 = (float*)lbase;
        else if (lhs->type == RAY_I64 || lhs->type == RAY_TIMESTAMP) lp_i64 = (int64_t*)lbase;
        else if (RAY_IS_SYM(lhs->type)) {
            uint8_t w = lhs->attrs & RAY_SYM_W_MASK;
            if (w == RAY_SYM_W64) lp_i64 = (int64_t*)lbase;
            else if (w == RAY_SYM_W32) lp_u32 = (uint32_t*)lbase;
            else {
                lsym_buf = (int64_t*)ray_alloc_raw((size_t)n * sizeof(int64_t));
                if (!lsym_buf) goto done;
                for (int64_t j = 0; j < n; j++) lsym_buf[j] = ray_read_sym(l_data, l_off+j, lhs->type, lhs->attrs);
                lp_i64 = lsym_buf;
            }
        }
        else if (lhs->type == RAY_I32 || lhs->type == RAY_DATE || lhs->type == RAY_TIME) lp_i32 = (int32_t*)lbase;
        else if (lhs->type == RAY_I16) lp_i16 = (int16_t*)lbase;
        else if (lhs->type == RAY_BOOL || lhs->type == RAY_U8) lp_bool = (uint8_t*)lbase;
    }
    if (!r_scalar) {
        int64_t r_off = start;
        void* r_data = resolve_vec_data(rhs, &r_off);
        void* rbase = (char*)r_data + r_off * ray_sym_elem_size(rhs->type, rhs->attrs);
        if (rhs->type == RAY_F64) rp_f64 = (double*)rbase;
        else if (rhs->type == RAY_F32) rp_f32 = (float*)rbase;
        else if (rhs->type == RAY_I64 || rhs->type == RAY_TIMESTAMP) rp_i64 = (int64_t*)rbase;
        else if (RAY_IS_SYM(rhs->type)) {
            uint8_t w = rhs->attrs & RAY_SYM_W_MASK;
            if (sym_xlate) {
                /* cross-domain: translate every rhs cell (any width) */
                rsym_buf = (int64_t*)ray_alloc_raw((size_t)n * sizeof(int64_t));
                if (!rsym_buf) goto done;
                struct ray_sym_domain_s* ld = ray_sym_vec_domain(lhs);
                struct ray_sym_domain_s* rd = ray_sym_vec_domain(rhs);
                for (int64_t j = 0; j < n; j++) {
                    int64_t rid = ray_read_sym(r_data, r_off+j, rhs->type, rhs->attrs);
                    ray_t* s = ray_sym_domain_str(rd, rid);
                    rsym_buf[j] = s ? ray_sym_domain_find(ld, ray_str_ptr(s),
                                                          ray_str_len(s)) : -1;
                }
                rp_i64 = rsym_buf;
            }
            else if (w == RAY_SYM_W64) rp_i64 = (int64_t*)rbase;
            else if (w == RAY_SYM_W32) rp_u32 = (uint32_t*)rbase;
            else {
                rsym_buf = (int64_t*)ray_alloc_raw((size_t)n * sizeof(int64_t));
                if (!rsym_buf) goto done;
                for (int64_t j = 0; j < n; j++) rsym_buf[j] = ray_read_sym(r_data, r_off+j, rhs->type, rhs->attrs);
                rp_i64 = rsym_buf;
            }
        }
        else if (rhs->type == RAY_I32 || rhs->type == RAY_DATE || rhs->type == RAY_TIME) rp_i32 = (int32_t*)rbase;
        else if (rhs->type == RAY_I16) rp_i16 = (int16_t*)rbase;
        else if (rhs->type == RAY_BOOL || rhs->type == RAY_U8) rp_bool = (uint8_t*)rbase;
    }

    /* Exact-width add/sub/mul only. Mixed types still go through LV_INT /
     * RV_INT; vector/scalar already has its own path above. Use the resolved
     * pointers so a slice and a worker subrange keep their original offsets. */
#define BR_NARROW_OPS(T, TYPE, NIL, L, R) do {                              \
        T* odst = (T*)dst;                                                  \
        switch (op->opcode) {                                               \
        case OP_ADD: BR_WRAP(T, TYPE, NIL, L, +, R); goto narrow_done;      \
        case OP_SUB: BR_WRAP(T, TYPE, NIL, L, -, R); goto narrow_done;      \
        case OP_MUL: BR_WRAP(T, TYPE, NIL, L, *, R); goto narrow_done;      \
        }                                                                   \
    } while (0)
    if (!r_scalar && rhs->type == out_type &&
        (lhs->type == out_type || lhs->type == -out_type)) {
        if (out_type == RAY_I16) {
            if (l_scalar) BR_NARROW_OPS(int16_t, RAY_I16, NULL_I16, l_i64, rp_i16[i]);
            else          BR_NARROW_OPS(int16_t, RAY_I16, NULL_I16, lp_i16[i], rp_i16[i]);
        } else if (out_type == RAY_I32) {
            if (l_scalar) BR_NARROW_OPS(int32_t, RAY_I32, NULL_I32, l_i64, rp_i32[i]);
            else          BR_NARROW_OPS(int32_t, RAY_I32, NULL_I32, lp_i32[i], rp_i32[i]);
        }
    }
#undef BR_NARROW_OPS

    /* Resolve the lhs/rhs reader to a single decision made once before the loop.
     * Each of these yields a double for the given index. */
#define LV_READ(i)  (lp_f64 ? lp_f64[i] : lp_f32 ? (double)lp_f32[i] : lp_i64 ? (double)lp_i64[i] : lp_i32 ? (double)lp_i32[i] : lp_u32 ? (double)lp_u32[i] : lp_i16 ? (double)lp_i16[i] : lp_bool ? (double)lp_bool[i] : (l_scalar && (lhs->type == -RAY_F64 || lhs->type == RAY_F64 || lhs->type == -RAY_F32 || lhs->type == RAY_F32)) ? l_f64 : (double)l_i64)
#define RV_READ(i)  (rp_f64 ? rp_f64[i] : rp_f32 ? (double)rp_f32[i] : rp_i64 ? (double)rp_i64[i] : rp_i32 ? (double)rp_i32[i] : rp_u32 ? (double)rp_u32[i] : rp_i16 ? (double)rp_i16[i] : rp_bool ? (double)rp_bool[i] : (r_scalar && (rhs->type == -RAY_F64 || rhs->type == RAY_F64 || rhs->type == -RAY_F32 || rhs->type == RAY_F32)) ? r_f64 : (double)r_i64)
#define LV_READ_I64(i) (lp_i64 ? lp_i64[i] : lp_i32 ? (int64_t)lp_i32[i] : lp_u32 ? (int64_t)lp_u32[i] : lp_i16 ? (int64_t)lp_i16[i] : lp_bool ? (int64_t)lp_bool[i] : l_i64)
#define RV_READ_I64(i) (rp_i64 ? rp_i64[i] : rp_i32 ? (int64_t)rp_i32[i] : rp_u32 ? (int64_t)rp_u32[i] : rp_i16 ? (int64_t)rp_i16[i] : rp_bool ? (int64_t)rp_bool[i] : r_i64)
/* Integer-output arms read integer-family operands EXACTLY (#524): the
 * double readers above round every i64 past 2^53 — each TIMESTAMP, hash or
 * packed key — before the integer op, so `(- D C)` on two stamp columns
 * came out 64 ns off and `(> big big+1)` said false.  A float operand keeps
 * the truncating double read (src_is_i64_all is loop-invariant). */
#define LV_INT(i) (src_is_i64_all ? LV_READ_I64(i) : (int64_t)LV_READ(i))
#define RV_INT(i) (src_is_i64_all ? RV_READ_I64(i) : (int64_t)RV_READ(i))

    /* Compute once: is lhs/rhs integer-family (not float)? Used by BOOL path. */
    int l_is_int = !(lp_f64 || lp_f32 || (l_scalar &&
        (lhs->type == -RAY_F64 || lhs->type == RAY_F64 ||
         lhs->type == -RAY_F32 || lhs->type == RAY_F32)));
    int r_is_int = !(rp_f64 || rp_f32 || (r_scalar &&
        (rhs->type == -RAY_F64 || rhs->type == RAY_F64 ||
         rhs->type == -RAY_F32 || rhs->type == RAY_F32)));
    int src_is_i64_all = l_is_int && r_is_int;
    /* Integer floor-div: decide once whether the whole range fits ±2^53, so the
     * exact scalar int64 kernel is only paid for genuinely large magnitudes and
     * the common small-value case stays on the vectorizable double kernel. */
    bool idiv_i64_small = false;
    /* Set when the I64 arm carries the gate inside its own divide loop and the
     * pre-pass above was skipped entirely — see `case OP_IDIV` there. */
    bool idiv_i64_inline_gate = false;
    if (src_is_i64_all && op->opcode == OP_IDIV) {
        /* Gate scan plumbing — per-element cost only where it is unavoidable:
         *  - a broadcast scalar operand holds ONE value, so it is checked once
         *    here instead of re-read n times through the LV/RV_READ_I64 chain;
         *  - a narrow vector (I32/U32/I16/BOOL/U8) cannot leave ±2^53 by
         *    construction — no scan at all;
         *  - an I64 vector is scanned through its typed data pointer, and when
         *    both sides are I64 vectors the two scans share one pass;
         *  - for the hot I64-output shapes the scan is not a pre-pass at all:
         *    the I64 arm folds it into the divide loop, so the column is read
         *    once instead of twice (a second streaming pass over a 20 M-row
         *    column is DRAM-bound and was the bulk of #403's `(div col k)`
         *    regression).
         * Every variant decides exactly the same predicate. */
        const int64_t* lscan = lp_i64;
        const int64_t* rscan = rp_i64;
        bool l_vec = lscan || lp_i32 || lp_u32 || lp_i16 || lp_bool;
        bool r_vec = rscan || rp_i32 || rp_u32 || rp_i16 || rp_bool;
        idiv_i64_small = (l_vec || i64_dbl_exact(l_i64)) &&
                         (r_vec || i64_dbl_exact(r_i64));
        /* I64 column ÷ (I64 column | broadcast int scalar), I64 output: the
         * scalar side (if any) is already decided by the check above, so the
         * only per-element work left rides along in the divide loop. */
        idiv_i64_inline_gate = idiv_i64_small && lscan && (rscan || !r_vec) &&
                               (out_type == RAY_I64 || out_type == RAY_TIMESTAMP);
        /* With the inline gate the span was never validated — make sure no
         * later branch can read idiv_i64_small as "proven in-range". */
        if (idiv_i64_inline_gate) idiv_i64_small = false;
        if (idiv_i64_small && !idiv_i64_inline_gate) {
            if (lscan && rscan)   idiv_i64_small = i64_span2_dbl_exact(lscan, rscan, n);
            else if (lscan)       idiv_i64_small = i64_span_dbl_exact(lscan, n);
            else if (rscan)       idiv_i64_small = i64_span_dbl_exact(rscan, n);
        }
    }

    /* Hoist out_type outside the loop. Each branch is a tight per-element kernel. */
    if (out_type == RAY_F64) {
        double* odst = (double*)dst;
        switch (op->opcode) {
            /* Single-null float model: canonicalize non-finite F64 results
             * (overflow → ±Inf, div/mod-by-zero → NaN) to NULL_F64.  Mirrors
             * the fused kernel so VM ≡ fallback bit-for-bit.  HAS_NULLS is set
             * conservatively from the op shape at the tail of the caller. */
            case OP_ADD:  for (int64_t i=0;i<n;i++) { double lv=LV_READ(i),rv=RV_READ(i); odst[i]=ray_f64_fin(lv+rv); } break;
            case OP_SUB:  for (int64_t i=0;i<n;i++) { double lv=LV_READ(i),rv=RV_READ(i); odst[i]=ray_f64_fin(lv-rv); } break;
            case OP_MUL:  for (int64_t i=0;i<n;i++) { double lv=LV_READ(i),rv=RV_READ(i); odst[i]=ray_f64_fin(lv*rv); } break;
            case OP_DIV:  for (int64_t i=0;i<n;i++) { double lv=LV_READ(i),rv=RV_READ(i); odst[i]=rv!=0.0?ray_f64_fin(lv/rv):NULL_F64; } break;
            case OP_IDIV: for (int64_t i=0;i<n;i++) { double lv=LV_READ(i),rv=RV_READ(i); odst[i]=rv!=0.0?ray_f64_fin(floor(lv/rv)):NULL_F64; } break;
            case OP_MOD:  for (int64_t i=0;i<n;i++) { double lv=LV_READ(i),rv=RV_READ(i); odst[i]=rv!=0.0?ray_f64_fin(ray_fmod_floor(lv,rv)):NULL_F64; } break;
            case OP_POW:  for (int64_t i=0;i<n;i++) { double lv=LV_READ(i),rv=RV_READ(i); odst[i]=(lv!=lv||rv!=rv)?NULL_F64:ray_f64_fin(pow(lv,rv)); } break;
            case OP_MIN2: for (int64_t i=0;i<n;i++) { double lv=LV_READ(i),rv=RV_READ(i); odst[i]=lv<rv?lv:rv; } break;
            case OP_MAX2: for (int64_t i=0;i<n;i++) { double lv=LV_READ(i),rv=RV_READ(i); odst[i]=lv>rv?lv:rv; } break;
            default:      for (int64_t i=0;i<n;i++) odst[i]=0.0; break;
        }
        /* Single-null float model: PRECISE HAS_NULLS, zero extra memory pass.
         * The producing arithmetic ops (ADD/SUB/MUL/DIV/IDIV/MOD) may have
         * canonicalized an overflow/0-divisor result to NULL_F64; scan the
         * range JUST written (odst[0..n] is hot in L1/L2, so this is near-free
         * vs a cold post-scan) and atomically OR HAS_NULLS iff a 0Nf actually
         * exists.  Precise (no input poisoning) AND no separate pass — keeps
         * the hot float kernels within noise and matches the fused path. */
        if (op->opcode == OP_ADD || op->opcode == OP_SUB || op->opcode == OP_MUL ||
            op->opcode == OP_DIV || op->opcode == OP_IDIV || op->opcode == OP_MOD ||
            op->opcode == OP_POW) {
            int any_nan = 0;
            for (int64_t i = 0; i < n; i++) any_nan |= (odst[i] != odst[i]);
            if (any_nan)
                __atomic_fetch_or(&result->attrs, (uint8_t)RAY_ATTR_HAS_NULLS, __ATOMIC_RELAXED);
        }
    } else if (out_type == RAY_F32) {
        float* odst = (float*)dst;
        switch (op->opcode) {
            case OP_ADD:  for (int64_t i=0;i<n;i++) { float v=(float)(LV_READ(i)+RV_READ(i)); odst[i]=isfinite(v)?v:NULL_F32; } break;
            case OP_SUB:  for (int64_t i=0;i<n;i++) { float v=(float)(LV_READ(i)-RV_READ(i)); odst[i]=isfinite(v)?v:NULL_F32; } break;
            case OP_MUL:  for (int64_t i=0;i<n;i++) { float v=(float)(LV_READ(i)*RV_READ(i)); odst[i]=isfinite(v)?v:NULL_F32; } break;
            case OP_MOD:  for (int64_t i=0;i<n;i++) { float lv=(float)LV_READ(i),rv=(float)RV_READ(i); float v; if(rv!=0.0f){v=ray_fmod_floor_f32(lv,rv);v=isfinite(v)?v:NULL_F32;}else v=NULL_F32;odst[i]=v; } break;
            /* div over two F32 operands keeps F32 (#972): the floor of the
             * double quotient, rounded once, as the atom builtin does. */
            case OP_IDIV: for (int64_t i=0;i<n;i++) { double lv=LV_READ(i),rv=RV_READ(i); odst[i]=rv!=0.0?ray_f64_to_f32_fin(floor(lv/rv)):NULL_F32; } break;
            case OP_MIN2: for (int64_t i=0;i<n;i++) { float lv=(float)LV_READ(i),rv=(float)RV_READ(i); odst[i]=lv<rv?lv:rv; } break;
            case OP_MAX2: for (int64_t i=0;i<n;i++) { float lv=(float)LV_READ(i),rv=(float)RV_READ(i); odst[i]=lv>rv?lv:rv; } break;
            default:      for (int64_t i=0;i<n;i++) odst[i]=0.0f; break;
        }
        if (op->opcode == OP_ADD || op->opcode == OP_SUB ||
            op->opcode == OP_MUL || op->opcode == OP_MOD ||
            op->opcode == OP_IDIV) {
            int any_nan = 0;
            for (int64_t i = 0; i < n; i++) any_nan |= (odst[i] != odst[i]);
            if (any_nan)
                __atomic_fetch_or(&result->attrs, (uint8_t)RAY_ATTR_HAS_NULLS,
                                  __ATOMIC_RELAXED);
        }
    } else if (out_type == RAY_I64 || out_type == RAY_TIMESTAMP) {
        int64_t* odst = (int64_t*)dst;
        /* The right broadcast already has a typed loop. Keep the remaining
         * common I64 shapes out of per-element reader dispatch as well. */
        if (out_type == RAY_I64 && rhs->type == RAY_I64 && !r_scalar &&
            (lhs->type == RAY_I64 || lhs->type == -RAY_I64)) {
#define BR_I64(OP) do {                                                     \
                if (l_scalar) BR_WRAP(int64_t, RAY_I64, NULL_I64, l_i64, OP, rp_i64[i]);       \
                else BR_WRAP(int64_t, RAY_I64, NULL_I64, lp_i64[i], OP, rp_i64[i]);            \
            } while (0)
            switch (op->opcode) {
                case OP_ADD: BR_I64(+); return;
                case OP_SUB: BR_I64(-); return;
                case OP_MUL: BR_I64(*); return;
            }
#undef BR_I64
        }
        switch (op->opcode) {
            case OP_ADD: BR_WRAP(int64_t, RAY_I64, NULL_I64, LV_INT(i), +, RV_INT(i)); break;
            case OP_SUB: BR_WRAP(int64_t, RAY_I64, NULL_I64, LV_INT(i), -, RV_INT(i)); break;
            case OP_MUL: BR_WRAP(int64_t, RAY_I64, NULL_I64, LV_INT(i), *, RV_INT(i)); break;
            case OP_DIV: for(int64_t i=0;i<n;i++){int64_t li=LV_INT(i),ri=RV_INT(i),q=0;odst[i]=floor_idiv_i64_checked(li,ri,&q)?q:0;}break;
            case OP_IDIV:
                if (rp_i16) {
                    /* The I16 divisor is read by this producer already.  Emit
                     * its null sentinel here instead of making a second,
                     * serial pass over the entire divisor column. */
                    int any_zero = 0;
                    if (src_is_i64_all && !idiv_i64_small) {
                        for (int64_t i=0;i<n;i++) {
                            int64_t li=LV_READ_I64(i), ri=rp_i16[i], q=0;
                            any_zero |= (ri == 0);
                            odst[i] = ri == 0 ? NULL_I64
                                    : floor_idiv_i64_checked(li, ri, &q) ? q : 0;
                        }
                    } else {
                        for (int64_t i=0;i<n;i++) {
                            double lv=LV_READ(i);
                            int16_t ri=rp_i16[i];
                            any_zero |= (ri == 0);
                            odst[i] = ri == 0 ? NULL_I64
                                    : ray_cast_f64_to_i64_null(floor(lv/(double)ri));
                        }
                    }
                    if (any_zero)
                        __atomic_fetch_or(&result->attrs, (uint8_t)RAY_ATTR_HAS_NULLS,
                                          __ATOMIC_RELAXED);
                } else if (idiv_i64_inline_gate) {
                    /* Gate rides inside the divide loop: each element is read
                     * once, range-checked in-register, and divided by the
                     * vectorizable double kernel.  If any non-null element
                     * fails the check, the whole range is recomputed by the
                     * exact int64 kernel — the same all-or-nothing decision
                     * the pre-pass gate makes, without the extra streaming
                     * pass.  A null row of an operand that holds nulls passes
                     * the gate: whatever lands on it, the caller's null pass
                     * puts the null there (lx / rx: the sentinel, else 0,
                     * which is in range anyway). */
                    int bad = 0;
                    const int64_t lx = vec_may_have_nulls(lhs) ? NULL_I64 : 0;
                    if (rp_i64) {
                        const int64_t* lv = lp_i64; const int64_t* rv = rp_i64;
                        const int64_t rx = vec_may_have_nulls(rhs) ? NULL_I64 : 0;
                        for (int64_t i=0;i<n;i++) {
                            int64_t li=lv[i], ri=rv[i];
                            bad |= !i64_dbl_exact(li) & (li != lx);
                            bad |= !i64_dbl_exact(ri) & (ri != rx);
                            odst[i] = ri!=0 ? ray_cast_f64_to_i64_null(floor((double)li/(double)ri)) : 0;
                        }
                    } else {
                        /* broadcast scalar divisor: range-checked once already */
                        const int64_t* lv = lp_i64; double rd = (double)r_i64;
                        for (int64_t i=0;i<n;i++) {
                            int64_t li=lv[i];
                            bad |= !i64_dbl_exact(li) & (li != lx);
                            odst[i] = r_i64!=0 ? ray_cast_f64_to_i64_null(floor((double)li/rd)) : 0;
                        }
                    }
                    if (bad)
                        for(int64_t i=0;i<n;i++){int64_t li=LV_READ_I64(i),ri=RV_READ_I64(i),q=0;odst[i]=floor_idiv_i64_checked(li,ri,&q)?q:0;}
                } else if (src_is_i64_all && !idiv_i64_small) {
                    for(int64_t i=0;i<n;i++){int64_t li=LV_READ_I64(i),ri=RV_READ_I64(i),q=0;odst[i]=floor_idiv_i64_checked(li,ri,&q)?q:0;}
                } else {
                    for(int64_t i=0;i<n;i++){double lv=LV_READ(i),rv=RV_READ(i);odst[i]=rv!=0.0?ray_cast_f64_to_i64_null(floor(lv/rv)):0;}
                }
                break;
            case OP_MOD: for(int64_t i=0;i<n;i++){int64_t li=LV_INT(i),ri=RV_INT(i);int64_t r;if(ri==0||(ri==-1&&li==INT64_MIN)){r=0;}else{r=li%ri;if(r&&(r^ri)<0)r+=ri;}odst[i]=r;}break;
            case OP_MIN2:for(int64_t i=0;i<n;i++){int64_t li=LV_INT(i),ri=RV_INT(i);odst[i]=li<ri?li:ri;}break;
            case OP_MAX2:for(int64_t i=0;i<n;i++){int64_t li=LV_INT(i),ri=RV_INT(i);odst[i]=li>ri?li:ri;}break;
            default:     for(int64_t i=0;i<n;i++)odst[i]=0;break;
        }
    } else if (out_type == RAY_I32 || out_type == RAY_DATE || out_type == RAY_TIME) {
        int32_t* odst = (int32_t*)dst;
        switch (op->opcode) {
            case OP_ADD: BR_WRAP(int32_t, RAY_I32, NULL_I32, LV_INT(i), +, RV_INT(i)); break;
            case OP_SUB: BR_WRAP(int32_t, RAY_I32, NULL_I32, LV_INT(i), -, RV_INT(i)); break;
            case OP_MUL: BR_WRAP(int32_t, RAY_I32, NULL_I32, LV_INT(i), *, RV_INT(i)); break;
            /* OP_DIV omitted — ray_binop hard-codes F64 for OP_DIV, so
             * narrow-output OP_DIV is unreachable through any caller. */
            case OP_IDIV:
                if (src_is_i64_all && !idiv_i64_small) {
                    /* Clamp the exact quotient to match ray_cast_f64_to_i32_null's
                     * saturating narrow (the double arm below), not a wrapping cast. */
                    for(int64_t i=0;i<n;i++){int64_t li=LV_READ_I64(i),ri=RV_READ_I64(i),q=0;odst[i]=floor_idiv_i64_checked(li,ri,&q)?(q>=INT32_MAX?INT32_MAX:q<=INT32_MIN?INT32_MIN+1:(int32_t)q):0;}
                } else {
                    for(int64_t i=0;i<n;i++){double lv=LV_READ(i),rv=RV_READ(i);odst[i]=rv!=0.0?ray_cast_f64_to_i32_null(floor(lv/rv)):0;}
                }
                break;
            case OP_MOD: for(int64_t i=0;i<n;i++){int32_t li=(int32_t)LV_INT(i),ri=(int32_t)RV_INT(i);int32_t r;if(ri==0||(ri==-1&&li==INT32_MIN)){r=0;}else{r=li%ri;if(r&&(r^ri)<0)r+=ri;}odst[i]=r;}break;
            case OP_MIN2:for(int64_t i=0;i<n;i++){int32_t li=(int32_t)LV_INT(i),ri=(int32_t)RV_INT(i);odst[i]=li<ri?li:ri;}break;
            case OP_MAX2:for(int64_t i=0;i<n;i++){int32_t li=(int32_t)LV_INT(i),ri=(int32_t)RV_INT(i);odst[i]=li>ri?li:ri;}break;
            default:     for(int64_t i=0;i<n;i++)odst[i]=0;break;
        }
    } else if (out_type == RAY_I16) {
        int16_t* odst = (int16_t*)dst;
        switch (op->opcode) {
            case OP_ADD: BR_WRAP(int16_t, RAY_I16, NULL_I16, LV_INT(i), +, RV_INT(i)); break;
            case OP_SUB: BR_WRAP(int16_t, RAY_I16, NULL_I16, LV_INT(i), -, RV_INT(i)); break;
            case OP_MUL: BR_WRAP(int16_t, RAY_I16, NULL_I16, LV_INT(i), *, RV_INT(i)); break;
            /* OP_DIV omitted — unreachable, see I32 arm. */
            case OP_IDIV:
                if (src_is_i64_all && !idiv_i64_small) {
                    /* Saturating narrow to match ray_cast_f64_to_i16_null below. */
                    for(int64_t i=0;i<n;i++){int64_t li=LV_READ_I64(i),ri=RV_READ_I64(i),q=0;odst[i]=floor_idiv_i64_checked(li,ri,&q)?(q>=INT16_MAX?INT16_MAX:q<=INT16_MIN?INT16_MIN+1:(int16_t)q):0;}
                } else {
                    for(int64_t i=0;i<n;i++){double lv=LV_READ(i),rv=RV_READ(i);odst[i]=rv!=0.0?ray_cast_f64_to_i16_null(floor(lv/rv)):0;}
                }
                break;
            /* Floor modulo, the sign of the divisor, as in the I32 / I64
             * arms (bare C % truncated: (% -7h 2h) gave -1, builtin 1). */
            case OP_MOD: for(int64_t i=0;i<n;i++){int16_t li=(int16_t)LV_INT(i),ri=(int16_t)RV_INT(i);int16_t r;if(ri==0||(ri==-1&&li==INT16_MIN)){r=0;}else{r=(int16_t)(li%ri);if(r&&(r^ri)<0)r=(int16_t)(r+ri);}odst[i]=r;}break;
            case OP_MIN2:for(int64_t i=0;i<n;i++){int16_t li=(int16_t)LV_INT(i),ri=(int16_t)RV_INT(i);odst[i]=li<ri?li:ri;}break;
            case OP_MAX2:for(int64_t i=0;i<n;i++){int16_t li=(int16_t)LV_INT(i),ri=(int16_t)RV_INT(i);odst[i]=li>ri?li:ri;}break;
            default:     for(int64_t i=0;i<n;i++)odst[i]=0;break;
        }
    } else if (out_type == RAY_U8) {
        uint8_t* odst = (uint8_t*)dst;
        switch (op->opcode) {
            case OP_ADD: for(int64_t i=0;i<n;i++){uint8_t li=(uint8_t)LV_INT(i),ri=(uint8_t)RV_INT(i);odst[i]=li+ri;}break;
            case OP_SUB: for(int64_t i=0;i<n;i++){uint8_t li=(uint8_t)LV_INT(i),ri=(uint8_t)RV_INT(i);odst[i]=li-ri;}break;
            case OP_MUL: for(int64_t i=0;i<n;i++){uint8_t li=(uint8_t)LV_INT(i),ri=(uint8_t)RV_INT(i);odst[i]=li*ri;}break;
            /* OP_DIV omitted — unreachable, see I32 arm. */
            case OP_IDIV:
                if (src_is_i64_all && !idiv_i64_small) {
                    /* Saturating narrow to match ray_cast_f64_to_u8_null below. */
                    for(int64_t i=0;i<n;i++){int64_t li=LV_READ_I64(i),ri=RV_READ_I64(i),q=0;odst[i]=floor_idiv_i64_checked(li,ri,&q)?(q<=0?0:q>=UINT8_MAX?UINT8_MAX:(uint8_t)q):0;}
                } else {
                    for(int64_t i=0;i<n;i++){double lv=LV_READ(i),rv=RV_READ(i);odst[i]=rv!=0.0?ray_cast_f64_to_u8_null(floor(lv/rv)):0;}
                }
                break;
            case OP_MOD: for(int64_t i=0;i<n;i++){uint8_t li=(uint8_t)LV_INT(i),ri=(uint8_t)RV_INT(i);odst[i]=ri?li%ri:0;}break;
            case OP_MIN2:for(int64_t i=0;i<n;i++){uint8_t li=(uint8_t)LV_INT(i),ri=(uint8_t)RV_INT(i);odst[i]=li<ri?li:ri;}break;
            case OP_MAX2:for(int64_t i=0;i<n;i++){uint8_t li=(uint8_t)LV_INT(i),ri=(uint8_t)RV_INT(i);odst[i]=li>ri?li:ri;}break;
            default:     for(int64_t i=0;i<n;i++)odst[i]=0;break;
        }
    } else if (out_type == RAY_BOOL) {
        uint8_t* odst = (uint8_t*)dst;
        if (src_is_i64_all) {
            /* Integer-family operands: compare as int64.  AND/OR truthiness
             * only tests zero here; fix_null_comparisons clears true null rows
             * after the range kernel without relying on lossy I64->double
             * sentinel recognition. */
            switch (op->opcode) {
                case OP_EQ:  for(int64_t i=0;i<n;i++){int64_t li=LV_INT(i),ri=RV_INT(i);odst[i]=li==ri;}break;
                case OP_NE:  for(int64_t i=0;i<n;i++){int64_t li=LV_INT(i),ri=RV_INT(i);odst[i]=li!=ri;}break;
                case OP_LT:  for(int64_t i=0;i<n;i++){int64_t li=LV_INT(i),ri=RV_INT(i);odst[i]=li<ri;}break;
                case OP_LE:  for(int64_t i=0;i<n;i++){int64_t li=LV_INT(i),ri=RV_INT(i);odst[i]=li<=ri;}break;
                case OP_GT:  for(int64_t i=0;i<n;i++){int64_t li=LV_INT(i),ri=RV_INT(i);odst[i]=li>ri;}break;
                case OP_GE:  for(int64_t i=0;i<n;i++){int64_t li=LV_INT(i),ri=RV_INT(i);odst[i]=li>=ri;}break;
                case OP_AND: for(int64_t i=0;i<n;i++){uint8_t li=truthy_intish(LV_READ(i)),ri=truthy_intish(RV_READ(i));odst[i]=li&&ri;}break;
                case OP_OR:  for(int64_t i=0;i<n;i++){uint8_t li=truthy_intish(LV_READ(i)),ri=truthy_intish(RV_READ(i));odst[i]=li||ri;}break;
                default:     for(int64_t i=0;i<n;i++)odst[i]=0;break;
            }
        } else {
            /* Float-family: NaN is null sentinel */
            switch (op->opcode) {
                case OP_EQ:  for(int64_t i=0;i<n;i++){double lv=LV_READ(i),rv=RV_READ(i);int ln=lv!=lv,rn=rv!=rv;odst[i]=(ln&&rn)?1:(ln||rn)?0:lv==rv;}break;
                case OP_NE:  for(int64_t i=0;i<n;i++){double lv=LV_READ(i),rv=RV_READ(i);int ln=lv!=lv,rn=rv!=rv;odst[i]=(ln&&rn)?0:(ln||rn)?1:lv!=rv;}break;
                case OP_LT:  for(int64_t i=0;i<n;i++){double lv=LV_READ(i),rv=RV_READ(i);int ln=lv!=lv,rn=rv!=rv;odst[i]=(ln&&rn)?0:ln?1:rn?0:lv<rv;}break;
                case OP_LE:  for(int64_t i=0;i<n;i++){double lv=LV_READ(i),rv=RV_READ(i);int ln=lv!=lv,rn=rv!=rv;odst[i]=(ln&&rn)?1:ln?1:rn?0:lv<=rv;}break;
                case OP_GT:  for(int64_t i=0;i<n;i++){double lv=LV_READ(i),rv=RV_READ(i);int ln=lv!=lv,rn=rv!=rv;odst[i]=(ln&&rn)?0:rn?1:ln?0:lv>rv;}break;
                case OP_GE:  for(int64_t i=0;i<n;i++){double lv=LV_READ(i),rv=RV_READ(i);int ln=lv!=lv,rn=rv!=rv;odst[i]=(ln&&rn)?1:rn?1:ln?0:lv>=rv;}break;
                case OP_AND: for(int64_t i=0;i<n;i++){uint8_t li=truthy_f64ish(LV_READ(i)),ri=truthy_f64ish(RV_READ(i));odst[i]=li&&ri;}break;
                case OP_OR:  for(int64_t i=0;i<n;i++){uint8_t li=truthy_f64ish(LV_READ(i)),ri=truthy_f64ish(RV_READ(i));odst[i]=li||ri;}break;
                default:     for(int64_t i=0;i<n;i++)odst[i]=0;break;
            }
        }
    }
#undef LV_READ
#undef RV_READ
#undef LV_READ_I64
#undef RV_READ_I64
#undef BR_WRAP
#undef LV_INT
#undef RV_INT
    goto done;
narrow_done:
#ifdef DEBUG
    if (l_scalar) atomic_fetch_add_explicit(&ray_narrow_left_ranges, 1, memory_order_relaxed);
#endif
done:
    if (lsym_buf) ray_free_raw(lsym_buf);
    if (rsym_buf) ray_free_raw(rsym_buf);
}

/* An xbar's rows over len rows: the installed selection, else an update's
 * where: rows (g->xbar_rows), when it covers them; NULL: every row. */
static ray_t* xbar_row_domain(ray_graph_t* g, int64_t len) {
    ray_t* d = g ? (g->selection ? g->selection : g->xbar_rows) : NULL;
    return d && ray_rowsel_meta(d)->nrows == len ? d : NULL;
}

/* A scalar xbar divisor with no zero and no null, or one no row of len
 * sees (an empty column, or a row domain that keeps no row); ray_xbar_fn
 * raises domain otherwise. */
static bool xbar_scalar_ok(ray_t* rhs, double rf, int64_t ri, int64_t len, ray_t* dom) {
    if (len == 0) return true;   /* no row to bucket, as the builtin's per-row path */
    int8_t t = rhs->type < 0 ? (int8_t)-rhs->type : rhs->type;
    bool null = ray_is_atom(rhs) ? RAY_ATOM_IS_NULL(rhs) : ray_vec_is_null(rhs, 0);
    if (!null && (t == RAY_F64 || t == RAY_F32 ? rf != 0.0 : ri != 0)) return true;
    return dom && ray_rowsel_meta(dom)->total_pass == 0;
}

/* Whether the xbar divisor vector holds a zero or null in [s, e): one
 * branch-free pass, run by the task that just computed those rows. */
static bool xbar_range_bad(ray_t* rhs, int64_t s, int64_t e) {
    const void* d = ray_data(rhs);
    int bad = 0;
#define XBAR_RANGE(T, BAD) do { const T* b = (const T*)d;                     \
        for (int64_t i = s; i < e; i++) bad |= BAD; } while (0)
    switch (rhs->type) {
        case RAY_I64: case RAY_TIMESTAMP: XBAR_RANGE(int64_t, (b[i] == 0) | (b[i] == NULL_I64)); break;
        case RAY_I32: case RAY_DATE: case RAY_TIME: XBAR_RANGE(int32_t, (b[i] == 0) | (b[i] == NULL_I32)); break;
        case RAY_I16: XBAR_RANGE(int16_t, (b[i] == 0) | (b[i] == NULL_I16)); break;
        case RAY_U8: case RAY_BOOL: XBAR_RANGE(uint8_t, b[i] == 0); break;
        case RAY_F64: XBAR_RANGE(double, (b[i] == 0.0) | (b[i] != b[i])); break;
        case RAY_F32: XBAR_RANGE(float, (b[i] == 0.0f) | (b[i] != b[i])); break;
        default: break;
    }
#undef XBAR_RANGE
    return bad != 0;
}

/* Context for parallel binary dispatch */
typedef struct {
    ray_op_t* op;
    int8_t   out_type;
    ray_t*    lhs;
    ray_t*    rhs;
    ray_t*    result;
    void*     result_data;   /* ray_data(result), resolved once by the dispatcher */
    bool     l_scalar;
    bool     r_scalar;
    double   l_f64, r_f64;
    int64_t  l_i64, r_i64;
    /* Optional rowsel — when set, skip morsel segments that the prior
     * WHERE conjuncts have already filtered out.  Output positions for
     * filtered rows are left untouched (the caller's
     * ray_rowsel_refine() never reads pred[r] for r ∉ existing rowsel).
     * Drops the per-conjunct work proportional to selection narrowing. */
    const uint8_t*  sel_flg;
    const uint32_t* sel_offs;
    const uint16_t* sel_idx;
    uint32_t        sel_n_segs;
    /* An xbar's vector divisor: each task tests the rows it computed and
     * sets xbad on a zero or null (xbar_range_bad). */
    bool            xbar_scan;
    int             xbad;
    /* The null pass each task runs over the rows it computed (all of
     * [start, end), selected or not, as the whole-vector passes did);
     * nulls is set when one wrote a sentinel. */
    ew_nullpass_t   np;
    int             nulls;
} par_binary_ctx_t;

static void par_binary_fn(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    par_binary_ctx_t* c = (par_binary_ctx_t*)ctx;
    if (!c->sel_flg) {
        binary_range(c->op, c->out_type, c->lhs, c->rhs, c->result, c->result_data,
                     c->l_scalar, c->r_scalar,
                     c->l_f64, c->r_f64, c->l_i64, c->r_i64,
                     start, end);
        if (RAY_UNLIKELY(c->xbar_scan) && xbar_range_bad(c->rhs, start, end))
            __atomic_store_n(&c->xbad, 1, __ATOMIC_RELAXED);
        if ((c->np.mode != EW_NP_NONE || c->np.zdiv) &&
            ew_nullpass_range(&c->np, c->result_data, start, end))
            __atomic_store_n(&c->nulls, 1, __ATOMIC_RELAXED);
        return;
    }
    /* Selection-aware: walk per-morsel and skip RAY_SEL_NONE segments.
     * For ALL/MIX run the dense binary_range over the whole segment;
     * partial-segment row-masking would cost more than the saved work
     * since binary_range is already a tight typed loop. */
    uint32_t seg_lo = (uint32_t)(start / RAY_MORSEL_ELEMS);
    uint32_t seg_hi = (uint32_t)((end + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS);
    if (seg_hi > c->sel_n_segs) seg_hi = c->sel_n_segs;
    for (uint32_t seg = seg_lo; seg < seg_hi; seg++) {
        int64_t s_lo = (int64_t)seg * RAY_MORSEL_ELEMS;
        int64_t s_hi = s_lo + RAY_MORSEL_ELEMS;
        if (s_lo < start) s_lo = start;
        if (s_hi > end)   s_hi = end;
        if (c->sel_flg[seg] == RAY_SEL_NONE) continue;
        binary_range(c->op, c->out_type, c->lhs, c->rhs, c->result, c->result_data,
                     c->l_scalar, c->r_scalar,
                     c->l_f64, c->r_f64, c->l_i64, c->r_i64,
                     s_lo, s_hi);
        if (RAY_UNLIKELY(c->xbar_scan) && xbar_range_bad(c->rhs, s_lo, s_hi))
            __atomic_store_n(&c->xbad, 1, __ATOMIC_RELAXED);
    }
    if ((c->np.mode != EW_NP_NONE || c->np.zdiv) &&
        ew_nullpass_range(&c->np, c->result_data, start, end))
        __atomic_store_n(&c->nulls, 1, __ATOMIC_RELAXED);
}

/* A vector operand of no numeric type: a symbol column is read for
 * comparisons (its ids against a resolved symbol), but arithmetic on it has
 * no meaning, so it raises the builtin's error word for word (arith.c).  The
 * planner declines it outside an if arm; inside one it plans the arm, which
 * may never be taken, and the arm raises here when it runs (#2110).  Any
 * other type is unsupported.  NULL when the operands are fine. */
__attribute__((noinline, cold))
static ray_t* exec_binary_odd_operands(ray_op_t* op, ray_t* lhs, ray_t* rhs,
                                       bool l_ok, bool r_ok) {
    bool l_sym = !l_ok && (RAY_IS_SYM(lhs->type) || lhs->type == -RAY_SYM);
    bool r_sym = !r_ok && (RAY_IS_SYM(rhs->type) || rhs->type == -RAY_SYM);
    if (!(l_ok || l_sym) || !(r_ok || r_sym))
        return ray_error("type", "expr eval: unsupported column type in binary op, got %s and %s",
                         ray_type_name(lhs->type), ray_type_name(rhs->type));
    const char* verb = NULL;
    bool by = false;
    switch (op->opcode) {
        case OP_ADD:  verb = "add"; break;
        case OP_SUB:  verb = "subtract"; break;
        case OP_MUL:  verb = "multiply"; break;
        case OP_DIV:  verb = "divide"; by = true; break;
        case OP_MOD:  verb = "mod"; by = true; break;
        case OP_IDIV: verb = "div"; by = true; break;
        case OP_POW:  verb = "pow"; break;
        default: return NULL;
    }
    const char* ln = ray_type_name((int8_t)(lhs->type < 0 ? lhs->type : -lhs->type));
    const char* rn = ray_type_name((int8_t)(rhs->type < 0 ? rhs->type : -rhs->type));
    if (op->opcode == OP_POW)
        return ray_error("type", "pow: expects numeric base and exponent, got %s and %s", ln, rn);
    return ray_error("type", by ? "cannot %s %s by %s" : "cannot %s %s and %s", verb, ln, rn);
}

static bool ew_list_has_dict(ray_graph_t* g, uint32_t input, ray_t* value) {
    if (!value || value->type != RAY_LIST) return false;
    ray_t* sel = xbar_row_domain(g, value->len);
    ray_op_ext_t* scan = g->nodes[input].opcode == OP_SCAN ? find_ext(g, input) : NULL;
    int has_dict = scan ? ray_table_list_col_has_dict(g->table, scan->sym, value, !sel) : -1;
    if (has_dict == 0) return false;
    ray_t** cells = ray_data(value);
    if (sel) {
        ray_rowsel_t* sm = ray_rowsel_meta(sel);
        const uint8_t* fl = ray_rowsel_flags(sel);
        const uint32_t* off = ray_rowsel_offsets(sel);
        const uint16_t* ix = ray_rowsel_idx(sel);
        bool all_null = true;
        for (uint32_t seg = 0; seg < sm->n_segs; seg++) {
            int64_t s0 = (int64_t)seg * RAY_MORSEL_ELEMS;
            int64_t se = s0 + RAY_MORSEL_ELEMS < value->len ? s0 + RAY_MORSEL_ELEMS : value->len;
            uint8_t f = fl[seg];
            if (f == RAY_SEL_ALL) {
                for (int64_t r = s0; r < se; r++) {
                    ray_t* c = cells[r];
                    if (c && c->type == RAY_DICT) return true;
                    if (c && !(RAY_IS_NULL(c) || (ray_is_atom(c) && RAY_ATOM_IS_NULL(c)))) all_null = false;
                }
            } else if (f == RAY_SEL_MIX) {
                for (uint32_t k = off[seg]; k < off[seg + 1]; k++) {
                    int64_t r = s0 + ix[k];
                    if (r >= se) break;
                    ray_t* c = cells[r];
                    if (c && c->type == RAY_DICT) return true;
                    if (c && !(RAY_IS_NULL(c) || (ray_is_atom(c) && RAY_ATOM_IS_NULL(c)))) all_null = false;
                }
            }
        }
        if (!all_null) return false;
        /* An all-null selection falls back to the full column so that a
         * dictionary elsewhere still determines the result's semantics. */
        if (has_dict < 0 && scan)
            has_dict = ray_table_list_col_has_dict(g->table, scan->sym, value, true);
    }
    if (has_dict >= 0) return has_dict != 0;
    for (int64_t i = 0; i < value->len; i++) {
        if (cells[i] && cells[i]->type == RAY_DICT) return true;
    }
    return false;
}

static bool ew_has_dict(ray_graph_t* g, ray_op_t* op, ray_t* lhs, ray_t* rhs) {
    return lhs->type == RAY_DICT || rhs->type == RAY_DICT ||
           ew_list_has_dict(g, op->in_id[0], lhs) || ew_list_has_dict(g, op->in_id[1], rhs);
}

static ray_t* ew_dict_binary(ray_graph_t* g, ray_op_t* op, ray_binary_fn fn,
                             ray_t* lhs, ray_t* rhs) {
    bool l_col = lhs->type == RAY_LIST ||
                 (lhs->type > 0 && lhs->type != RAY_DICT && lhs->type != RAY_TABLE);
    bool r_col = rhs->type == RAY_LIST ||
                 (rhs->type > 0 && rhs->type != RAY_DICT && rhs->type != RAY_TABLE);
    if (l_col && r_col && lhs->len != rhs->len)
        return ray_error("length",
                         "expr eval: binary op operand lengths must match, got %lld and %lld",
                         (long long)lhs->len, (long long)rhs->len);
    int64_t len = l_col ? lhs->len : (r_col ? rhs->len : 0);
    ray_t* sel = xbar_row_domain(g, len);
    if (!sel)
        return atomic_map_binary_op(fn, op->opcode, lhs, rhs);

    ray_rowsel_t* sm = ray_rowsel_meta(sel);
    int64_t pass = sm->total_pass;
    ray_t* out = ray_list_new(len);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    ray_t* pad = ray_i64(NULL_I64);
    if (!pad || RAY_IS_ERR(pad)) {
        ray_release(out);
        return pad ? pad : ray_error("oom", NULL);
    }
    ray_t** out_cells = (ray_t**)ray_data(out);
    if (pass == 0) {
        for (int64_t r = 0; r < len; r++) {
            ray_retain(pad);
            out_cells[r] = pad;
        }
        out->len = len;
        ray_release(pad);
        return out;
    }

    ray_t* idx_vec = ray_vec_new(RAY_I64, pass);
    if (!idx_vec || RAY_IS_ERR(idx_vec)) {
        ray_release(pad);
        ray_release(out);
        return idx_vec ? idx_vec : ray_error("oom", NULL);
    }
    int64_t* sel_rows = (int64_t*)ray_data(idx_vec);
    const uint8_t* fl = ray_rowsel_flags(sel);
    const uint32_t* off = ray_rowsel_offsets(sel);
    const uint16_t* ix = ray_rowsel_idx(sel);
    int64_t written = 0;
    for (uint32_t seg = 0; seg < sm->n_segs && written < pass; seg++) {
        int64_t s0 = (int64_t)seg * RAY_MORSEL_ELEMS;
        int64_t se = s0 + RAY_MORSEL_ELEMS < len ? s0 + RAY_MORSEL_ELEMS : len;
        uint8_t f = fl[seg];
        if (f == RAY_SEL_ALL) {
            for (int64_t r = s0; r < se; r++) sel_rows[written++] = r;
        } else if (f == RAY_SEL_MIX) {
            for (uint32_t k = off[seg]; k < off[seg + 1]; k++) {
                int64_t r = s0 + ix[k];
                if (r >= se) break;
                sel_rows[written++] = r;
            }
        }
    }
    idx_vec->len = written;

    ray_t* lhs_sub = l_col ? ray_at_fn(lhs, idx_vec) : lhs;
    if (!lhs_sub || RAY_IS_ERR(lhs_sub)) {
        ray_release(idx_vec);
        ray_release(pad);
        ray_release(out);
        return lhs_sub ? lhs_sub : ray_error("oom", NULL);
    }
    ray_t* rhs_sub = r_col ? ray_at_fn(rhs, idx_vec) : rhs;
    if (!rhs_sub || RAY_IS_ERR(rhs_sub)) {
        if (l_col) ray_release(lhs_sub);
        ray_release(idx_vec);
        ray_release(pad);
        ray_release(out);
        return rhs_sub ? rhs_sub : ray_error("oom", NULL);
    }
    ray_t* res_sub = atomic_map_binary_op(fn, op->opcode, lhs_sub, rhs_sub);
    if (l_col) ray_release(lhs_sub);
    if (r_col) ray_release(rhs_sub);
    if (!res_sub || RAY_IS_ERR(res_sub)) {
        ray_release(idx_vec);
        ray_release(pad);
        ray_release(out);
        return res_sub ? res_sub : ray_error("oom", NULL);
    }

    memset(out_cells, 0, (size_t)len * sizeof(ray_t*));
    for (int64_t k = 0; k < written; k++) {
        int alloc = 0;
        ray_t* el = collection_elem(res_sub, k, &alloc);
        if (!el || RAY_IS_ERR(el)) {
            for (int64_t r = 0; r < len; r++) {
                if (out_cells[r]) ray_release(out_cells[r]);
            }
            out->len = 0;
            ray_release(res_sub);
            ray_release(idx_vec);
            ray_release(pad);
            ray_release(out);
            return el ? el : ray_error("oom", NULL);
        }
        if (!alloc) ray_retain(el);
        out_cells[sel_rows[k]] = el;
    }
    for (int64_t r = 0; r < len; r++) {
        if (!out_cells[r]) {
            ray_retain(pad);
            out_cells[r] = pad;
        }
    }
    out->len = len;
    ray_release(res_sub);
    ray_release(idx_vec);
    ray_release(pad);
    return out;
}

static ray_binary_fn ew_arithmetic_fn(uint16_t opcode) {
    switch (opcode) {
    case OP_ADD: return ray_add_fn;
    case OP_SUB: return ray_sub_fn;
    case OP_MUL: return ray_mul_fn;
    case OP_DIV: return ray_div_fn;
    case OP_IDIV: return ray_idiv_fn;
    case OP_MOD: return ray_mod_fn;
    default: return NULL;
    }
}

ray_t* exec_elementwise_binary(ray_graph_t* g, ray_op_t* op, ray_t* lhs, ray_t* rhs) {
    if (!lhs || RAY_IS_ERR(lhs)) return lhs;
    if (!rhs || RAY_IS_ERR(rhs)) return rhs;
    if (RAY_UNLIKELY(lhs->type == RAY_LIST || rhs->type == RAY_LIST ||
                     lhs->type == RAY_DICT || rhs->type == RAY_DICT)) {
        ray_binary_fn fn = ew_arithmetic_fn(op->opcode);
        if (fn && ew_has_dict(g, op, lhs, rhs))
            return ew_dict_binary(g, op, fn, lhs, rhs);
    }
    int8_t left_type = g->nodes[op->in_id[0]].out_type;
    int8_t right_type = g->nodes[op->in_id[1]].out_type;
    if (ew_date_time_pair(op->opcode, left_type, right_type)) {
        /* a planned DATE or TIMESTAMP +/- TIME (dag_temporal_time_arith):
         * the builtin's typed pass, a literal side retagged to its type */
        ray_t la, ra;
        return ray_date_time_arith(op->opcode, ew_temporal_atom(lhs, left_type, &la),
                                   ew_temporal_atom(rhs, right_type, &ra));
    }
    if (ray_has_timespan(lhs) || ray_has_timespan(rhs) ||
        left_type == RAY_TIMESPAN || right_type == RAY_TIMESPAN ||
        (op->opcode == OP_SUB && left_type == right_type &&
         (left_type == RAY_TIMESTAMP || left_type == RAY_TIME))) {
        /* Constant payloads are integers; the graph carries their temporal
         * types.  A TIME constant may hold an I64 null. */
        ray_t left_atom, right_atom;
        if (ray_is_atom(lhs) && (left_type == RAY_TIMESPAN || left_type == RAY_TIMESTAMP ||
                                 left_type == RAY_TIME)) {
            left_atom = *lhs; left_atom.type = -left_type; lhs = &left_atom;
            if (left_type == RAY_TIME)
                left_atom.i64 = left_atom.i64 == NULL_I64 ? NULL_I32 : (int32_t)left_atom.i64;
        }
        if (ray_is_atom(rhs) && (right_type == RAY_TIMESPAN || right_type == RAY_TIMESTAMP ||
                                 right_type == RAY_TIME)) {
            right_atom = *rhs; right_atom.type = -right_type; rhs = &right_atom;
            if (right_type == RAY_TIME)
                right_atom.i64 = right_atom.i64 == NULL_I64 ? NULL_I32 : (int32_t)right_atom.i64;
        }
        return ray_timespan_binary(op->opcode, lhs, rhs);
    }

    bool l_scalar = ray_is_atom(lhs) || (lhs->type > 0 && lhs->len == 1);
    bool r_scalar = ray_is_atom(rhs) || (rhs->type > 0 && rhs->len == 1);

    int64_t len = 1;
    if (!l_scalar && !r_scalar) {
        if (lhs->len != rhs->len) return ray_error("length", "expr eval: binary op operand lengths must match, got %lld and %lld", (long long)lhs->len, (long long)rhs->len);
        len = lhs->len;
    } else if (l_scalar && !r_scalar) {
        len = rhs->len;
    } else if (!l_scalar && r_scalar) {
        len = lhs->len;
    }

    int8_t lt = lhs->type < 0 ? (int8_t)-lhs->type : lhs->type;
    int8_t rt = rhs->type < 0 ? (int8_t)-rhs->type : rhs->type;
    if ((op->opcode == OP_LT || op->opcode == OP_LE ||
         op->opcode == OP_GT || op->opcode == OP_GE) &&
        ((lt == RAY_SYM && (rt == RAY_SYM || rt == RAY_STR)) ||
         (rt == RAY_SYM && lt == RAY_STR)))
        return exec_sym_order(op->opcode, lhs, rhs, l_scalar, r_scalar);

    if (op->opcode == OP_POW) {
        int8_t lt = ew_value_base_type(lhs);
        int8_t rt = ew_value_base_type(rhs);
        if (!ew_pow_type_admitted(lt) || !ew_pow_type_admitted(rt)) {
            return ray_error("type",
                             "pow: expects numeric base and exponent, got %s and %s",
                             ray_type_name(lhs->type), ray_type_name(rhs->type));
        }
    }

    int8_t out_type = ew_runtime_out_type(op->out_type,
                                          !l_scalar ? lhs->type
                                        : !r_scalar ? rhs->type
                                        : (int8_t)(lhs->type < 0 ? -lhs->type : lhs->type));
    ray_t* result = ray_vec_new(out_type, len);
    if (!result || RAY_IS_ERR(result)) return result;
    result->len = len;

    /* RAY_STR comparison: use ray_str_t_eq / ray_str_t_cmp directly.
       Handles RAY_STR column vs RAY_STR column, or -RAY_STR scalar vs RAY_STR column. */
    {
        bool l_is_str = (!l_scalar && lhs->type == RAY_STR);
        bool r_is_str = (!r_scalar && rhs->type == RAY_STR);
        bool l_atom_str = (l_scalar && (lhs->type == -RAY_STR
                          || lhs->type == RAY_STR
                          || (RAY_IS_SYM(lhs->type) && ray_is_atom(lhs))));
        bool r_atom_str = (r_scalar && (rhs->type == -RAY_STR
                          || rhs->type == RAY_STR
                          || (RAY_IS_SYM(rhs->type) && ray_is_atom(rhs))));

        if (l_is_str || r_is_str || (l_atom_str && r_atom_str)) {
            /* RAY_STR only supports comparison ops — reject arithmetic */
            uint16_t opc = op->opcode;
            if (opc < OP_EQ || opc > OP_GE) { ray_release(result); return ray_error("type", "expr eval: string operands support only comparison operators, got %s and %s", ray_type_name(lhs->type), ray_type_name(rhs->type)); }
            /* At least one side is a RAY_STR column — use string comparison path.
               The scalar side (if any) must be -RAY_STR or RAY_SYM atom.
               The non-scalar side must be RAY_STR. */
            if (l_scalar && !l_atom_str) { ray_release(result); return ray_error("type", "expr eval: string comparison left operand must be a str/sym scalar, got %s", ray_type_name(lhs->type)); }
            if (r_scalar && !r_atom_str) { ray_release(result); return ray_error("type", "expr eval: string comparison right operand must be a str/sym scalar, got %s", ray_type_name(rhs->type)); }
            if (!l_scalar && !l_is_str) { ray_release(result); return ray_error("type", "expr eval: string comparison left operand must be a str column, got %s", ray_type_name(lhs->type)); }
            if (!r_scalar && !r_is_str) { ray_release(result); return ray_error("type", "expr eval: string comparison right operand must be a str column, got %s", ray_type_name(rhs->type)); }

            ray_pool_t* pool = ray_pool_get();
            if (pool && len >= RAY_PARALLEL_THRESHOLD) {
                par_binary_str_ctx_t ctx = {
                    .op = op, .lhs = lhs, .rhs = rhs, .result = result,
                    .l_scalar = l_scalar, .r_scalar = r_scalar,
                };
                ray_pool_dispatch(pool, par_binary_str_fn, &ctx, len);
                fix_null_comparisons(lhs, rhs, result, l_scalar, r_scalar, len, op->opcode);
                return result;
            }
            binary_range_str(op, lhs, rhs, result, l_scalar, r_scalar, 0, len);
            fix_null_comparisons(lhs, rhs, result, l_scalar, r_scalar, len, op->opcode);
            return result;
        }
    }

    /* GUID comparison: 16-byte cells, memcmp order, as cmp.c orders guid
     * atoms (a null guid is all zero bytes and sorts first).  Without this
     * branch a guid predicate fell into the numeric loops, which read the
     * cells at the wrong width and silently matched nothing.  A guid
     * against any other type is the builtins' type error. */
    {
        bool l_guid = (l_scalar ? (lhs->type == -RAY_GUID || lhs->type == RAY_GUID)
                                : lhs->type == RAY_GUID);
        bool r_guid = (r_scalar ? (rhs->type == -RAY_GUID || rhs->type == RAY_GUID)
                                : rhs->type == RAY_GUID);
        if (l_guid || r_guid) {
            uint16_t opc = op->opcode;
            if (opc < OP_EQ || opc > OP_GE) {
                ray_release(result);
                return ray_error("type", "expr eval: guid operands support only comparisons");
            }
            if (!l_guid || !r_guid) {
                /* == / != against a null literal of any type answers by the
                 * guid cell's own nullness (all zero bytes), as cmp.c's
                 * null forms do before looking at types. */
                ray_t* o = l_guid ? rhs : lhs;
                ray_t* gv = l_guid ? lhs : rhs;
                bool g_scalar = l_guid ? l_scalar : r_scalar;
                if ((opc == OP_EQ || opc == OP_NE) && ray_is_atom(o) && RAY_ATOM_IS_NULL(o)) {
                    uint8_t* out = (uint8_t*)ray_data(result);
                    const uint8_t* gb = gv->type == -RAY_GUID
                                      ? (const uint8_t*)ray_data(gv->obj)
                                      : (const uint8_t*)ray_data(gv);
                    static const uint8_t zero16[16];
                    for (int64_t i = 0; i < len; i++) {
                        uint8_t isnull = memcmp(gb + (g_scalar ? 0 : i * 16), zero16, 16) == 0;
                        out[i] = opc == OP_EQ ? isnull : (uint8_t)!isnull;
                    }
                    return result;
                }
                /* The mirror: a null guid literal against a cell of another
                 * type answers by that cell's nullness. */
                if ((opc == OP_EQ || opc == OP_NE) && ray_is_atom(gv) && RAY_ATOM_IS_NULL(gv)) {
                    bool o_scalar = l_guid ? r_scalar : l_scalar;
                    uint8_t* out = (uint8_t*)ray_data(result);
                    for (int64_t i = 0; i < len; i++) {
                        uint8_t isnull = ray_is_atom(o) ? RAY_ATOM_IS_NULL(o)
                                       : ray_vec_is_null(o, o_scalar ? 0 : i);
                        out[i] = opc == OP_EQ ? isnull : (uint8_t)!isnull;
                    }
                    return result;
                }
                ray_release(result);
                if (opc == OP_EQ || opc == OP_NE)
                    return ray_error("type", "%s: incomparable operand types, got %s and %s",
                                     opc == OP_EQ ? "=" : "<>",
                                     ray_type_name((int8_t)-lt), ray_type_name((int8_t)-rt));
                return ray_error("type", "cannot compare %s and %s",
                                 ray_type_name((int8_t)-lt), ray_type_name((int8_t)-rt));
            }
            uint8_t* out = (uint8_t*)ray_data(result);
            const uint8_t* lb = (lhs->type == -RAY_GUID)
                              ? (const uint8_t*)ray_data(lhs->obj)
                              : (const uint8_t*)ray_data(lhs);
            const uint8_t* rb = (rhs->type == -RAY_GUID)
                              ? (const uint8_t*)ray_data(rhs->obj)
                              : (const uint8_t*)ray_data(rhs);
            for (int64_t i = 0; i < len; i++) {
                const uint8_t* lp = lb + (l_scalar ? 0 : i * 16);
                const uint8_t* rp = rb + (r_scalar ? 0 : i * 16);
                int c = memcmp(lp, rp, 16);
                uint8_t v;
                switch (opc) {
                case OP_EQ: v = c == 0; break;
                case OP_NE: v = c != 0; break;
                case OP_LT: v = c < 0;  break;
                case OP_LE: v = c <= 0; break;
                case OP_GT: v = c > 0;  break;
                default:    v = c >= 0; break;
                }
                out[i] = v;
            }
            return result;
        }
    }

    /* An empty LIST has no dictionary cells to map. Keep the planner's
     * arithmetic result type for empty arithmetic, including if conditions. */
    if (len == 0 && (lhs->type == RAY_LIST || rhs->type == RAY_LIST) &&
        ew_arithmetic_fn(op->opcode))
        return result;

    /* Gate vector operands on the types the numeric loops can read.
     * Anything else (RAY_LIST from a legacy STRL splayed load, nested
     * shapes, future types) previously fell into read_col_* default
     * arms, which read the cells at the wrong width and silently
     * mismatched every row. */
    {
        bool l_ok = l_scalar ? lhs->type != -RAY_SYM
                             : (lhs->type >= RAY_BOOL && lhs->type <= RAY_TIMESTAMP);
        bool r_ok = r_scalar ? rhs->type != -RAY_SYM
                             : (rhs->type >= RAY_BOOL && rhs->type <= RAY_TIMESTAMP);
        if (RAY_UNLIKELY(!l_ok || !r_ok)) {
            ray_t* err = exec_binary_odd_operands(op, lhs, rhs, l_ok, r_ok);
            if (err) {
                ray_release(result);
                return err;
            }
        }
    }

    /* Reject string atom in arithmetic context (only comparisons are valid). */
    {
        bool l_atom_str = (l_scalar && lhs->type == -RAY_STR);
        bool r_atom_str = (r_scalar && rhs->type == -RAY_STR);
        if (l_atom_str || r_atom_str) {
            uint16_t opc = op->opcode;
            bool is_cmp = (opc >= OP_EQ && opc <= OP_GE);
            if (!is_cmp && !RAY_IS_SYM(lhs->type) && !RAY_IS_SYM(rhs->type)) {
                ray_release(result);
                return ray_error("type", "expr eval: string atom is not valid in arithmetic, got %s and %s", ray_type_name(lhs->type), ray_type_name(rhs->type));
            }
        }
    }

    /* SYM vs STR comparison: resolve the string constant to a position
       in the SYM COLUMN's domain so we can compare numerically against
       its raw cell indices (sym-domain Phase 2; the runtime singleton
       delegates to ray_sym_find — exact no-op pre-flip).
       Lookup returns -1 if the string is absent → no match (truncated
       -1 can never equal a valid id at any width by ray_sym_dict_width
       construction). */
    bool str_resolved = false;
    int64_t resolved_sym_id = 0;
    if (r_scalar && rhs->type == -RAY_STR &&
        RAY_IS_SYM(lhs->type)) {
        const char* s = ray_str_ptr(rhs);
        size_t slen = ray_str_len(rhs);
        resolved_sym_id = ray_sym_vec_lookup(lhs, s, slen);
        str_resolved = true;
    } else if (l_scalar && lhs->type == -RAY_STR &&
               RAY_IS_SYM(rhs->type)) {
        const char* s = ray_str_ptr(lhs);
        size_t slen = ray_str_len(lhs);
        resolved_sym_id = ray_sym_vec_lookup(rhs, s, slen);
        str_resolved = true;
    }

    double l_f64_val = 0, r_f64_val = 0;
    int64_t l_i64_val = 0, r_i64_val = 0;
    if (l_scalar) {
        if (str_resolved && lhs->type == -RAY_STR)
            l_i64_val = resolved_sym_id;
        else if (ray_is_atom(lhs)) {
            if (lhs->type == -RAY_F64 || lhs->type == -RAY_F32)
                l_f64_val = lhs->f64;
            else if (lhs->type == -RAY_I32 || lhs->type == -RAY_DATE || lhs->type == -RAY_TIME)
                l_i64_val = (int64_t)lhs->i32;
            else if (lhs->type == -RAY_I16) l_i64_val = (int64_t)lhs->i16;
            else if (lhs->type == -RAY_U8 || lhs->type == -RAY_BOOL) l_i64_val = (int64_t)lhs->u8;
            else l_i64_val = lhs->i64;
        } else {
            int8_t t = lhs->type;
            int64_t elem = 0;
            void* data = resolve_vec_data(lhs, &elem);
            if (t == RAY_F64) l_f64_val = ((double*)data)[elem];
            else if (t == RAY_F32) l_f64_val = (double)((float*)data)[elem];
            else l_i64_val = read_col_i64(data, elem, t, lhs->attrs);
        }
    }
    if (r_scalar) {
        if (str_resolved && rhs->type == -RAY_STR)
            r_i64_val = resolved_sym_id;
        else if (ray_is_atom(rhs)) {
            if (rhs->type == -RAY_F64 || rhs->type == -RAY_F32)
                r_f64_val = rhs->f64;
            else if (rhs->type == -RAY_I32 || rhs->type == -RAY_DATE || rhs->type == -RAY_TIME)
                r_i64_val = (int64_t)rhs->i32;
            else if (rhs->type == -RAY_I16) r_i64_val = (int64_t)rhs->i16;
            else if (rhs->type == -RAY_U8 || rhs->type == -RAY_BOOL) r_i64_val = (int64_t)rhs->u8;
            else r_i64_val = rhs->i64;
        } else {
            int8_t t = rhs->type;
            int64_t elem = 0;
            void* data = resolve_vec_data(rhs, &elem);
            if (t == RAY_F64) r_f64_val = ((double*)data)[elem];
            else if (t == RAY_F32) r_f64_val = (double)((float*)data)[elem];
            else r_i64_val = read_col_i64(data, elem, t, rhs->attrs);
        }
    }

    /* sym-domain Phase 2: a SYM scalar (runtime-domain atom, or a 1-len
     * SYM vec with its own domain) compared against a SYM COLUMN is a
     * raw index compare against the column's cells, so the scalar must
     * be re-expressed in the COLUMN's domain.  Same-domain (the only
     * pre-flip case) keeps the raw id — byte-identical fast path.
     * Absent ⇒ -1: equals no cell (see the lookup note above). */
    if (!l_scalar && RAY_IS_SYM(lhs->type) && r_scalar &&
        (rhs->type == -RAY_SYM || RAY_IS_SYM(rhs->type))) {
        struct ray_sym_domain_s* cdom = ray_sym_vec_domain(lhs);
        struct ray_sym_domain_s* sdom = (rhs->type == -RAY_SYM)
            ? ray_sym_runtime_domain() : ray_sym_vec_domain(rhs);
        if (cdom != sdom) {
            ray_t* s = ray_sym_domain_str(sdom, r_i64_val);
            r_i64_val = s ? ray_sym_domain_find_one(cdom, ray_str_ptr(s),
                                                    ray_str_len(s)) : -1;
        }
    } else if (!r_scalar && RAY_IS_SYM(rhs->type) && l_scalar &&
               (lhs->type == -RAY_SYM || RAY_IS_SYM(lhs->type))) {
        struct ray_sym_domain_s* cdom = ray_sym_vec_domain(rhs);
        struct ray_sym_domain_s* sdom = (lhs->type == -RAY_SYM)
            ? ray_sym_runtime_domain() : ray_sym_vec_domain(lhs);
        if (cdom != sdom) {
            ray_t* s = ray_sym_domain_str(sdom, l_i64_val);
            l_i64_val = s ? ray_sym_domain_find_one(cdom, ray_str_ptr(s),
                                                    ray_str_len(s)) : -1;
        }
    }

    /* The OP_MOD of an xbar (a float's OP_DIV): a zero or null divisor is the builtin's domain
     * error.  A scalar is read once here; a vector is tested by each task
     * over the rows it computed (in cache), and only a bad one asks which
     * rows the xbar's row domain keeps.  This stands in for the
     * zero-divisor pass below, which it makes moot. */
    bool xbar = RAY_UNLIKELY(op->flags & OP_FLAG_XBAR);
    ray_t* xdom = xbar ? xbar_row_domain(g, len) : NULL;
    if (xbar && r_scalar && !xbar_scalar_ok(rhs, r_f64_val, r_i64_val, len, xdom)) {
        ray_release(result);
        return ray_error("domain", RAY_XBAR_BUCKET_ERR);
    }
    int xbad = 0;

    /* The null step and the zero-divisor step below, run by the kernel's
     * own tasks over the rows each computed (ew_nullpass_range) when the
     * shape allows: no null scalar, and every operand that holds nulls, and
     * the result, of a numeric-sentinel type.  A step left unsettled here
     * runs as the per-row pass below. */
    uint16_t opc = op->opcode;
    ew_nullpass_t np = {
        .mode = EW_NP_NONE, .zdiv = EW_ZDIV_NONE,
        .lt = lhs->type, .rt = rhs->type, .dt = result->type,
        .lp = l_scalar ? NULL : ray_data(lhs),
        .rp = r_scalar ? NULL : ray_data(rhs),
    };
    bool nulls_done = str_resolved;
    if (!str_resolved) {
        bool ln_s = l_scalar && scalar_is_null(lhs);
        bool rn_s = r_scalar && scalar_is_null(rhs);
        np.l = !l_scalar && vec_may_have_nulls(lhs);
        np.r = !r_scalar && vec_may_have_nulls(rhs);
        bool l_symv = lhs->type == RAY_SYM || lhs->type == -RAY_SYM;
        bool r_symv = rhs->type == RAY_SYM || rhs->type == -RAY_SYM;
        if (!ln_s && !rn_s && !np.l && !np.r) {
            nulls_done = true;   /* no null row anywhere */
        } else if (!ln_s && !rn_s && (opc == OP_EQ || opc == OP_NE) && l_symv && r_symv) {
            /* SYM against SYM, neither a null scalar: a SYM null is id 0,
             * the "" every domain holds at position 0 (and the id a
             * cross-domain cell translates to), and no other value has id
             * 0, so the kernel's id compare already answers null == null
             * and null != x.  No null pass to run. */
            nulls_done = true;
        } else if (!ln_s && !rn_s &&
                   (!np.l || ew_null_lane(lhs->type)) && (!np.r || ew_null_lane(rhs->type))) {
            if (op_propagates_null(opc)) {
                if (ew_null_lane(result->type)) np.mode = EW_NP_PROP;
                /* a BOOL / U8 result has no null to write */
                nulls_done = np.mode == EW_NP_PROP ||
                             result->type == RAY_BOOL || result->type == RAY_U8;
            } else if (ray_elem_size(result->type) == 1) {
                /* null as the minimum, as fix_null_comparisons answers */
                np.mode = EW_NP_CMP;
                np.fl = opc == OP_LT || opc == OP_LE || opc == OP_NE;
                np.fr = opc == OP_GT || opc == OP_GE || opc == OP_NE;
                np.fb = opc == OP_EQ || opc == OP_LE || opc == OP_GE;
                nulls_done = true;
            }
        }
    }
    bool zdiv_done = false;
    if ((opc == OP_DIV || opc == OP_IDIV || opc == OP_MOD) && !(op->flags & OP_FLAG_XBAR) &&
        !r_scalar) {
        int8_t rt = rhs->type;
        uint8_t k = EW_ZDIV_NONE;
        if (rt == RAY_I64 || rt == RAY_TIMESTAMP) k = EW_ZDIV_I64;
        else if (rt == RAY_I32 || rt == RAY_DATE || rt == RAY_TIME) k = EW_ZDIV_I32;
        else if (rt == RAY_I16 && !(opc == OP_IDIV &&
                 (result->type == RAY_I64 || result->type == RAY_TIMESTAMP))) k = EW_ZDIV_I16;
        else if ((rt == RAY_U8 && opc != OP_MOD) || rt == RAY_BOOL) k = EW_ZDIV_U8;
        else if (rt == RAY_F64 && result->type != RAY_F64) k = EW_ZDIV_F64;
        else if (rt == RAY_F32 && result->type != RAY_F32 && result->type != RAY_F64) k = EW_ZDIV_F32;
        if (ew_null_lane(result->type)) np.zdiv = k;
        zdiv_done = k == EW_ZDIV_NONE || ew_null_lane(result->type) ||
                    result->type == RAY_BOOL || result->type == RAY_U8;
    }

    ray_pool_t* pool = ray_pool_get();
    if (pool && len >= RAY_PARALLEL_THRESHOLD) {
        par_binary_ctx_t ctx = {
            .op = op, .out_type = out_type,
            .lhs = lhs, .rhs = rhs, .result = result,
            .result_data = ray_data(result),   /* resolve once on this thread */
            .l_scalar = l_scalar, .r_scalar = r_scalar,
            .l_f64 = l_f64_val, .r_f64 = r_f64_val,
            .l_i64 = l_i64_val, .r_i64 = r_i64_val,
            .sel_flg    = NULL,
            .sel_offs   = NULL,
            .sel_idx    = NULL,
            .sel_n_segs = 0,
            .xbar_scan  = xbar && !r_scalar,
            .xbad       = 0,
            .np         = np,
            .nulls      = 0,
        };
        if (g && g->selection) {
            ray_rowsel_t* sm = ray_rowsel_meta(g->selection);
            if (sm->nrows == len) {
                ctx.sel_flg    = ray_rowsel_flags(g->selection);
                ctx.sel_offs   = ray_rowsel_offsets(g->selection);
                ctx.sel_idx    = ray_rowsel_idx(g->selection);
                ctx.sel_n_segs = sm->n_segs;
            }
        }
        ray_pool_dispatch(pool, par_binary_fn, &ctx, len);
        xbad = ctx.xbad;
        if (ctx.nulls) result->attrs |= RAY_ATTR_HAS_NULLS;
    } else {
        void* rdata = ray_data(result);
        binary_range(op, out_type, lhs, rhs, result, rdata,
                     l_scalar, r_scalar,
                     l_f64_val, r_f64_val, l_i64_val, r_i64_val,
                     0, len);
        xbad = xbar && !r_scalar && xbar_range_bad(rhs, 0, len);
        if ((np.mode != EW_NP_NONE || np.zdiv) && ew_nullpass_range(&np, rdata, 0, len))
            result->attrs |= RAY_ATTR_HAS_NULLS;
    }
    if (RAY_UNLIKELY(xbad) &&
        (!xdom || xbar_bad_on_kept(xdom, 0, len, rhs->type, ray_data(rhs)))) {
        ray_release(result);
        return ray_error("domain", RAY_XBAR_BUCKET_ERR);
    }

    /* Null propagation from inputs.  Skipped when str_resolved: we resolved
     * a string constant to an integer sym id and compared it by value against
     * a SYM column.  A SYM null is id 0, the empty string, so that id
     * compare already matches null cells by value (see ray_vec_is_null), and
     * the resolved string atom must NOT be treated as null here.  Otherwise the
     * empty-string literal "" — for which RAY_ATOM_IS_NULL is true (slen==0,
     * obj==NULL) yet which resolves to the valid sym id 0 — would take the
     * null-comparison fill: `!= col ""` passing every row and `== col ""`
     * matching none, instead of selecting the empty-string rows by value
     * (which silently drops a `(!= symcol "")` WHERE predicate). */
    if (!nulls_done) {
        if (op_propagates_null(op->opcode))
            propagate_nulls_binary(lhs, rhs, result, l_scalar, r_scalar, len);
        else
            fix_null_comparisons(lhs, rhs, result, l_scalar, r_scalar, len, op->opcode);
    }

    /* Div/mod: mark zero-divisor positions as null.
     * The morsel loop writes 0 for b==0 but can't set bitmap nulls. */
    if ((opc == OP_DIV || opc == OP_IDIV || opc == OP_MOD) && !(op->flags & OP_FLAG_XBAR)) {
        if (!r_scalar) {
            int8_t rt = rhs->type;
            if (zdiv_done) {
                /* marked by the kernel's tasks (np.zdiv), or no null to mark */
            } else if (rt == RAY_I64 || rt == RAY_TIMESTAMP) {
                const int64_t* b = (const int64_t*)ray_data(rhs);
                for (int64_t i = 0; i < len; i++)
                    if (b[i] == 0) ray_vec_set_null(result, i, true);
            } else if (rt == RAY_I32 || rt == RAY_DATE || rt == RAY_TIME) {
                const int32_t* b = (const int32_t*)ray_data(rhs);
                for (int64_t i = 0; i < len; i++)
                    if (b[i] == 0) ray_vec_set_null(result, i, true);
            } else if (rt == RAY_I16 && !(opc == OP_IDIV &&
                       (result->type == RAY_I64 || result->type == RAY_TIMESTAMP))) {
                const int16_t* b = (const int16_t*)ray_data(rhs);
                for (int64_t i = 0; i < len; i++)
                    if (b[i] == 0) ray_vec_set_null(result, i, true);
            } else if ((rt == RAY_U8 && opc != OP_MOD) || rt == RAY_BOOL) {
                /* `%` by a U8 divisor is unsigned byte modulo: 0, no null */
                const uint8_t* b = (const uint8_t*)ray_data(rhs);
                for (int64_t i = 0; i < len; i++)
                    if (b[i] == 0) ray_vec_set_null(result, i, true);
            } else if (rt == RAY_F64 && result->type != RAY_F64) {
                /* An F64 result already holds NULL_F64 there; an integer
                 * one (div of floats) holds 0. */
                const double* b = (const double*)ray_data(rhs);
                for (int64_t i = 0; i < len; i++)
                    if (b[i] == 0.0) ray_vec_set_null(result, i, true);
            } else if (rt == RAY_F32 && result->type != RAY_F32 &&
                       result->type != RAY_F64) {
                const float* b = (const float*)ray_data(rhs);
                for (int64_t i = 0; i < len; i++)
                    if (b[i] == 0.0f) ray_vec_set_null(result, i, true);
            }
            /* A U8 / BOOL result has no null (ray_vec_set_null declines). */
        } else {
            /* Scalar divisor: check for zero using the correct type */
            bool is_zero = false;
            if (rhs->type == -RAY_F64 || rhs->type == RAY_F64 ||
                rhs->type == -RAY_F32 || rhs->type == RAY_F32)
                is_zero = (r_f64_val == 0.0);
            else
                is_zero = (r_i64_val == 0);
            /* rt: an atom or a length-one vector alike */
            if (opc == OP_MOD && rt == RAY_U8)
                is_zero = false;   /* unsigned byte modulo: 0, no null */
            if (is_zero) {
                for (int64_t i = 0; i < len; i++)
                    ray_vec_set_null(result, i, true);
            }
        }
    }

    /* Single-null float model: HAS_NULLS for newly-produced 0Nf is set
     * PRECISELY inside binary_range's F64 block (hot-cache scan of the range it
     * just wrote, atomic-OR into result->attrs) — no separate cold pass, no
     * input poisoning.  Nothing to do here. */

    return result;
}
