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

#include "core/platform.h"
#include "lang/internal.h"
#include "ops/ops.h"
#include "table/dict.h"

/* Arithmetic builtins (atom-only).
 * Vector dispatch goes through the DAG executor. */

typedef ray_op_t* (*arith_unary_ctor)(ray_graph_t*, ray_op_t*);

static bool arith_numeric_vec_type(int8_t t) {
    if (RAY_IS_PARTED(t)) t = (int8_t)RAY_PARTED_BASETYPE(t);
    return t == RAY_BOOL || t == RAY_U8 || t == RAY_I16 ||
           t == RAY_I32 || t == RAY_I64 || t == RAY_F32 || t == RAY_F64;
}

static ray_t* arith_unary_dag_vec(ray_t* x, arith_unary_ctor ctor) {
    ray_graph_t* g = ray_graph_new_small(NULL);
    if (!g) return ray_error("oom", "unary math: graph alloc failed");
    ray_op_t* in = ray_const_vec(g, x);
    ray_op_t* root = in ? ctor(g, in) : NULL;
    if (!root) {
        ray_graph_free(g);
        return ray_error("oom", "unary math: graph node alloc failed");
    }
    ray_t* r = ray_execute(g, root);
    ray_graph_free(g);
    return r ? r : ray_error("oom", "unary math: execution failed");
}

static ray_t* ray_f64_unary_math_fn(ray_t* x, ray_unary_fn self,
                                    arith_unary_ctor ctor,
                                    double (*fn)(double),
                                    const char* name) {
    if (ray_is_vec(x)) {
        if (!arith_numeric_vec_type(x->type))
            return ray_error("type", "%s: expects a numeric argument, got %s",
                             name, ray_type_name(x->type));
        return arith_unary_dag_vec(x, ctor);
    }
    if (x->type == RAY_LIST)
        return atomic_map_unary(self, x);
    if (RAY_ATOM_IS_NULL(x)) return ray_typed_null(-RAY_F64);
    if (!is_numeric(x))
        return ray_error("type", "%s: expects a numeric argument, got %s",
                         name, ray_type_name(x->type));
    return make_f64(fn(as_f64(x)));
}

/* TIMESTAMP +/- TIME in nanoseconds, wrapping modulo 2^64 as TIMESTAMP
 * +/- an integer or a TIMESPAN does (#1995).  DATE +/- TIME is
 * date_shift_ns: a result outside the TIMESTAMP range is the null. */
static inline int64_t ts_time_ns(int64_t ns, int64_t ms, bool add) {
    uint64_t t = (uint64_t)ms * UINT64_C(1000000);
    return (int64_t)(add ? (uint64_t)ns + t : (uint64_t)ns - t);
}

#ifdef DEBUG
/* Test seam: ray_add_fn calls on two atoms (#3290). */
_Thread_local uint64_t ray_add_atom_calls_for_test;
#endif
static ray_t* dict_binary_op(ray_binary_fn fn, uint16_t dag_op, const char* opname,
                             ray_t* a, ray_t* b, int64_t identity, bool allow_temporal);

ray_t* ray_add_fn(ray_t* a, ray_t* b) {
#ifdef DEBUG
    if (a && b && ray_is_atom(a) && ray_is_atom(b)) ray_add_atom_calls_for_test++;
#endif
    if ((a && a->type == RAY_DICT) || (b && b->type == RAY_DICT))
        return dict_binary_op(ray_add_fn, OP_ADD, "add", a, b, 0, true);
    if (ray_has_timespan(a) || ray_has_timespan(b)) return ray_timespan_binary(OP_ADD, a, b);
    if ((a && RAY_IS_PARTED(a->type)) || (b && RAY_IS_PARTED(b->type)))
        return atomic_map_binary_op(ray_add_fn, OP_ADD, a, b);
    /* Vector fast path — only when at least one operand is a typed vector */

    /* Temporal + integer arithmetic (only int types, not float) */
    if (is_temporal(a) && is_numeric(b) &&
        b->type != -RAY_F64 && b->type != -RAY_F32) {
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b))
            return ray_typed_null(a->type);

        /* uint64 wrap (defined), as the typed vector pass computes it */
        int64_t v = (int64_t)((uint64_t)a->i64 + (uint64_t)as_i64(b));
        if (a->type == -RAY_DATE)      return ray_date(v);
        if (a->type == -RAY_TIME)      return ray_time(v);
        if (a->type == -RAY_TIMESTAMP) return ray_timestamp(v);
    }
    if (is_numeric(a) && a->type != -RAY_F64 &&
        a->type != -RAY_F32 && is_temporal(b)) {
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b))
            return ray_typed_null(b->type);

        int64_t v = (int64_t)((uint64_t)b->i64 + (uint64_t)as_i64(a));
        if (b->type == -RAY_DATE)      return ray_date(v);
        if (b->type == -RAY_TIME)      return ray_time(v);
        if (b->type == -RAY_TIMESTAMP) return ray_timestamp(v);
    }
    /* Reject float + temporal */
    if (((a->type == -RAY_F64 || a->type == -RAY_F32) && is_temporal(b)) ||
        (is_temporal(a) && (b->type == -RAY_F64 || b->type == -RAY_F32)))
        return ray_error("type", "add: temporal arithmetic requires integer offsets, got %s and %s",
                         ray_type_name(a->type), ray_type_name(b->type));
    /* Reject null_numeric + temporal (for null floats etc) */
    if (is_numeric(a) && RAY_ATOM_IS_NULL(a) && is_temporal(b))
        return ray_error("type", "add: unsupported temporal operand combination, got %s and %s",
                         ray_type_name(a->type), ray_type_name(b->type));
    if (is_temporal(a) && is_numeric(b) && RAY_ATOM_IS_NULL(b))
        return ray_error("type", "add: unsupported temporal operand combination, got %s and %s",
                         ray_type_name(a->type), ray_type_name(b->type));
    /* DATE + TIME → TIMESTAMP */
    if (a->type == -RAY_DATE && b->type == -RAY_TIME) {
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b)) return ray_typed_null(-RAY_TIMESTAMP);
        return ray_timestamp(date_shift_ns(a->i32, false, (int64_t)b->i32 * 1000000, false));
    }
    if (a->type == -RAY_TIME && b->type == -RAY_DATE) {
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b)) return ray_typed_null(-RAY_TIMESTAMP);
        return ray_timestamp(date_shift_ns(b->i32, false, (int64_t)a->i32 * 1000000, false));
    }
    /* TIME + TIME: two points of the day do not add (falls to the error) */
    /* TIME + TIMESTAMP → TIMESTAMP (add ms as ns) */
    if (a->type == -RAY_TIME && b->type == -RAY_TIMESTAMP) {
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b)) return ray_typed_null(-RAY_TIMESTAMP);
        return ray_timestamp(ts_time_ns(b->i64, a->i64, true));
    }
    if (a->type == -RAY_TIMESTAMP && b->type == -RAY_TIME) {
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b)) return ray_typed_null(-RAY_TIMESTAMP);
        return ray_timestamp(ts_time_ns(a->i64, b->i64, true));
    }

    if (!is_numeric(a) || !is_numeric(b))
        return ray_error("type", "cannot add %s and %s",
                         ray_type_name(a->type), ray_type_name(b->type));
    /* Null propagation */
    if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b)) return null_for_promoted(a, b);
    if (both_f32_atoms(a, b)) return ray_f32(ray_f64_to_f32_fin(as_f64(a) + as_f64(b)));
    if (is_float_op(a, b)) return make_f64(as_f64(a) + as_f64(b));
    int8_t rt = arith_atom_type(a, b);
    /* Wrap on overflow (defined) rather than signed-overflow UB, matching the
     * vector arithmetic kernel (src/ops/expr.c OP_ADD/SUB/MUL).  The wrapped
     * i64 (INT64_MIN on MAX+1) is the null sentinel, so results are unchanged
     * — only the undefined arithmetic is removed. */
    int64_t la = as_i64(a), lb = as_i64(b);
    return make_typed_int(rt, (int64_t)((uint64_t)la + (uint64_t)lb));
}

ray_t* ray_sub_fn(ray_t* a, ray_t* b) {
    if ((a && a->type == RAY_DICT) || (b && b->type == RAY_DICT))
        return dict_binary_op(ray_sub_fn, OP_SUB, "subtract", a, b, 0, true);
    if (ray_has_timespan(a) || ray_has_timespan(b) || ray_point_diff(a, b))
        return ray_timespan_binary(OP_SUB, a, b);
    if ((a && RAY_IS_PARTED(a->type)) || (b && RAY_IS_PARTED(b->type)))
        return atomic_map_binary_op(ray_sub_fn, OP_SUB, a, b);

    /* Match add: temporal offsets must be integer typed.  Without this,
     * DATE/TIME/TIMESTAMP - F64 reads the float payload through as_i64() and
     * either truncates semantics or uses raw union bits. */
    if (((a->type == -RAY_F64 || a->type == -RAY_F32) && is_temporal(b)) ||
        (is_temporal(a) && (b->type == -RAY_F64 || b->type == -RAY_F32)))
        return ray_error("type", "subtract: temporal arithmetic requires integer offsets, got %s and %s",
                         ray_type_name(a->type), ray_type_name(b->type));

    /* Temporal - int null propagation (both operands) */
    if (is_temporal(a) && is_numeric(b)) {
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b))
            return ray_typed_null(a->type);
    }
    /* int - TIME is the one int-minus-temporal pair; int - DATE / TIMESTAMP
     * falls to the type error below, a null on either side included (#1336). */
    if (is_numeric(a) && b->type == -RAY_TIME) {
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b))
            return ray_typed_null(b->type);
    }
    /* DATE - int → DATE */
    if (a->type == -RAY_DATE && is_numeric(b)) {
        return ray_date((int64_t)((uint64_t)a->i64 - (uint64_t)as_i64(b)));
    }
    /* DATE - DATE → i32 (days difference) */
    if (a->type == -RAY_DATE && b->type == -RAY_DATE) {
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b)) return ray_typed_null(-RAY_I32);
        return ray_i32((int32_t)(a->i64 - b->i64));
    }
    /* DATE - TIME → TIMESTAMP */
    if (a->type == -RAY_DATE && b->type == -RAY_TIME) {
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b)) return ray_typed_null(-RAY_TIMESTAMP);
        return ray_timestamp(date_shift_ns(a->i32, false, (int64_t)b->i32 * 1000000, true));
    }
    /* TIME - int → TIME */
    if (a->type == -RAY_TIME && is_numeric(b)) {
        return ray_time((int64_t)((uint64_t)a->i64 - (uint64_t)as_i64(b)));
    }
    /* int - TIME → TIME (negative) */
    if (is_numeric(a) && b->type == -RAY_TIME) {
        return ray_time((int64_t)((uint64_t)as_i64(a) - (uint64_t)b->i64));
    }
    /* TIMESTAMP - int → TIMESTAMP */
    if (a->type == -RAY_TIMESTAMP && is_numeric(b)) {
        return ray_timestamp((int64_t)((uint64_t)a->i64 - (uint64_t)as_i64(b)));
    }
    /* TIMESTAMP - TIME → TIMESTAMP */
    if (a->type == -RAY_TIMESTAMP && b->type == -RAY_TIME) {
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b)) return ray_typed_null(-RAY_TIMESTAMP);
        return ray_timestamp(ts_time_ns(a->i64, b->i64, false));
    }
    /* TIMESTAMP - TIMESTAMP → int (nanos difference) */
    if (a->type == -RAY_TIMESTAMP && b->type == -RAY_TIMESTAMP) {
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b)) return ray_typed_null(-RAY_I64);
        return make_i64(a->i64 - b->i64);
    }
    /* TIMESTAMP - DATE → error */
    if (a->type == -RAY_TIMESTAMP && b->type == -RAY_DATE)
        return ray_error("type", "subtract: cannot subtract %s from %s",
                         ray_type_name(b->type), ray_type_name(a->type));

    if (!is_numeric(a) || !is_numeric(b))
        return ray_error("type", "cannot subtract %s and %s",
                         ray_type_name(a->type), ray_type_name(b->type));
    /* Null propagation */
    if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b)) return null_for_promoted(a, b);
    if (is_float_op(a, b)) {
        double r = as_f64(a) - as_f64(b);
        if (r == 0.0) r = 0.0; /* normalize -0.0 to +0.0 */
        if (both_f32_atoms(a, b)) return ray_f32(ray_f64_to_f32_fin(r));
        return make_f64(r);
    }
    int8_t rt = arith_atom_type(a, b);
    /* uint64 wrap on overflow (defined), like ray_add_fn / the vector kernel. */
    int64_t la = as_i64(a), lb = as_i64(b);
    return make_typed_int(rt, (int64_t)((uint64_t)la - (uint64_t)lb));
}

static bool dict_arith_scalar_ok(ray_t* x, bool allow_temporal) {
    return is_numeric(x) || x->type == -RAY_TIMESPAN || x->type == -RAY_TIME ||
           (allow_temporal && is_temporal(x));
}

static inline ray_t* dict_arith_cell(ray_binary_fn fn, uint16_t dag_op, ray_t* left, ray_t* right) {
    if (!left || !right) return ray_error("type", "cannot apply arithmetic to missing value");
    if (is_collection(left) || is_collection(right) ||
        left->type == RAY_DICT || right->type == RAY_DICT)
        return atomic_map_binary_op(fn, dag_op, left, right);
    return fn(left, right);
}

static inline ray_t* dict_arith_elem(ray_t* vals, int64_t idx, int* alloc) {
    if (vals->type == RAY_LIST) {
        *alloc = 0;
        return ((ray_t**)ray_data(vals))[idx];
    }
    return collection_elem(vals, idx, alloc);
}

static ray_t* dict_arith_scalar(ray_binary_fn fn, uint16_t dag_op,
                                ray_t* dict, ray_t* scalar, bool left_dict) {
    ray_t* keys = ray_dict_keys(dict);
    ray_t* vals = ray_dict_vals(dict);
    int64_t n = keys->len;
    if (n == 0) {
        ray_retain(dict);
        return dict;
    }
    if (vals->type != RAY_LIST) {
        ray_t* out_vals = left_dict
            ? atomic_map_binary_op(fn, dag_op, vals, scalar)
            : atomic_map_binary_op(fn, dag_op, scalar, vals);
        if (!out_vals || RAY_IS_ERR(out_vals))
            return out_vals ? out_vals : ray_error("oom", NULL);
        ray_retain(keys);
        return ray_dict_new(keys, out_vals);
    }
    ray_t* out_vals = ray_alloc((size_t)n * sizeof(ray_t*));
    if (!out_vals || RAY_IS_ERR(out_vals))
        return out_vals ? out_vals : ray_error("oom", NULL);
    out_vals->type = RAY_LIST;
    out_vals->len = 0;
    ray_t** vslots = (ray_t**)ray_data(vals);
    ray_t** dst = (ray_t**)ray_data(out_vals);
    for (int64_t i = 0; i < n; i++) {
        if ((i & 0xFFFF) == 0 && ray_interrupted()) {
            out_vals->len = i;
            ray_release(out_vals);
            return ray_error("cancel", "interrupted");
        }
        ray_t* left = left_dict ? vslots[i] : scalar;
        ray_t* right = left_dict ? scalar : vslots[i];
        ray_t* r = dict_arith_cell(fn, dag_op, left, right);
        if (!r || RAY_IS_ERR(r)) {
            out_vals->len = i;
            ray_release(out_vals);
            return r ? r : ray_error("oom", NULL);
        }
        dst[i] = r;
    }
    out_vals->len = n;
    ray_retain(keys);
    return ray_dict_new(keys, out_vals);
}

static bool dict_num_vec_type(int8_t t) {
    switch (t) {
    case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32:
    case RAY_I64: case RAY_F32: case RAY_F64:
        return true;
    default:
        return false;
    }
}

static void fill_vec_identity_at_misses(ray_t* vec, const int64_t* indices, int64_t len, int64_t identity) {
    switch (vec->type) {
    case RAY_BOOL: case RAY_U8: {
        uint8_t* dst = (uint8_t*)ray_data(vec);
        uint8_t v = (uint8_t)identity;
        for (int64_t i = 0; i < len; i++)
            if (indices[i] == NULL_I64) dst[i] = v;
        break;
    }
    case RAY_I16: {
        int16_t* dst = (int16_t*)ray_data(vec);
        int16_t v = (int16_t)identity;
        for (int64_t i = 0; i < len; i++)
            if (indices[i] == NULL_I64) dst[i] = v;
        break;
    }
    case RAY_I32: {
        int32_t* dst = (int32_t*)ray_data(vec);
        int32_t v = (int32_t)identity;
        for (int64_t i = 0; i < len; i++)
            if (indices[i] == NULL_I64) dst[i] = v;
        break;
    }
    case RAY_I64: {
        int64_t* dst = (int64_t*)ray_data(vec);
        for (int64_t i = 0; i < len; i++)
            if (indices[i] == NULL_I64) dst[i] = identity;
        break;
    }
    case RAY_F32: {
        float* dst = (float*)ray_data(vec);
        float v = (float)identity;
        for (int64_t i = 0; i < len; i++)
            if (indices[i] == NULL_I64) dst[i] = v;
        break;
    }
    case RAY_F64: {
        double* dst = (double*)ray_data(vec);
        double v = (double)identity;
        for (int64_t i = 0; i < len; i++)
            if (indices[i] == NULL_I64) dst[i] = v;
        break;
    }
    default:
        break;
    }
}

/* Gather the right values in union order using bulk promotion-aware vector
 * kernels. Replace only absent keys with the identity; a null at a matched
 * key remains a null. Preserve per-position promotion when left misses have
 * a different type from av op bv. */
static ray_t* dict_partial_numeric(ray_binary_fn fn, uint16_t op, int64_t identity,
                                   ray_t* av, ray_t* bv, ray_t* matches, int64_t matched,
                                   ray_t* added) {
    int64_t an = matches->len;
    int64_t extra = added ? added->len : 0;
    const int64_t* indices = (const int64_t*)ray_data(matches);

    ray_t* right_prefix = ray_at_fn(bv, matches);
    if (!right_prefix || RAY_IS_ERR(right_prefix))
        return right_prefix ? right_prefix : ray_error("oom", NULL);
    if (matched < an)
        fill_vec_identity_at_misses(right_prefix, indices, an, identity);

    ray_t* prefix_res = atomic_map_binary_op(fn, op, av, right_prefix);
    ray_release(right_prefix);
    if (!prefix_res || RAY_IS_ERR(prefix_res))
        return prefix_res ? prefix_res : ray_error("oom", NULL);

    bool left_miss_differs = (matched < an) && op != OP_DIV &&
                             av->type != RAY_F64 && bv->type != RAY_I64;
    if (!left_miss_differs && extra == 0) {
        ray_t* boxed = to_boxed_list(prefix_res);
        ray_release(prefix_res);
        return boxed ? boxed : ray_error("oom", NULL);
    }

    ray_t* id_atom = ray_i64(identity);
    if (!id_atom || RAY_IS_ERR(id_atom)) {
        ray_release(prefix_res);
        return id_atom ? id_atom : ray_error("oom", NULL);
    }

    ray_t* miss_res = NULL;
    if (left_miss_differs) {
        int64_t n_miss = an - matched;
        ray_t* miss_idx = ray_vec_new(RAY_I64, n_miss);
        if (!miss_idx || RAY_IS_ERR(miss_idx)) {
            ray_release(id_atom);
            ray_release(prefix_res);
            return miss_idx ? miss_idx : ray_error("oom", NULL);
        }
        int64_t* md = (int64_t*)ray_data(miss_idx);
        for (int64_t i = 0; i < an; i++)
            if (indices[i] == NULL_I64) md[miss_idx->len++] = i;
        ray_t* av_miss = ray_at_fn(av, miss_idx);
        ray_release(miss_idx);
        if (!av_miss || RAY_IS_ERR(av_miss)) {
            ray_release(id_atom);
            ray_release(prefix_res);
            return av_miss ? av_miss : ray_error("oom", NULL);
        }
        miss_res = atomic_map_binary_op(fn, op, av_miss, id_atom);
        ray_release(av_miss);
        if (!miss_res || RAY_IS_ERR(miss_res)) {
            ray_release(id_atom);
            ray_release(prefix_res);
            return miss_res ? miss_res : ray_error("oom", NULL);
        }
    }

    ray_t* extra_res = NULL;
    if (extra > 0) {
        ray_t* bv_extra = ray_at_fn(bv, added);
        if (!bv_extra || RAY_IS_ERR(bv_extra)) {
            if (miss_res) ray_release(miss_res);
            ray_release(id_atom);
            ray_release(prefix_res);
            return bv_extra ? bv_extra : ray_error("oom", NULL);
        }
        extra_res = atomic_map_binary_op(fn, op, id_atom, bv_extra);
        ray_release(bv_extra);
        if (!extra_res || RAY_IS_ERR(extra_res)) {
            if (miss_res) ray_release(miss_res);
            ray_release(id_atom);
            ray_release(prefix_res);
            return extra_res ? extra_res : ray_error("oom", NULL);
        }
    }
    ray_release(id_atom);

    int64_t out_n = an + extra;
    ray_t* out_vals = ray_alloc((size_t)out_n * sizeof(ray_t*));
    if (!out_vals || RAY_IS_ERR(out_vals)) {
        if (extra_res) ray_release(extra_res);
        if (miss_res) ray_release(miss_res);
        ray_release(prefix_res);
        return out_vals ? out_vals : ray_error("oom", NULL);
    }
    out_vals->type = RAY_LIST;
    out_vals->len = 0;
    ray_t** dst = (ray_t**)ray_data(out_vals);
    int64_t mpos = 0;
    int64_t filled = 0;
    for (int64_t i = 0; i < an; i++) {
        int alloc = 0;
        ray_t* el = (miss_res && indices[i] == NULL_I64)
                  ? collection_elem(miss_res, mpos++, &alloc)
                  : collection_elem(prefix_res, i, &alloc);
        if (!el || RAY_IS_ERR(el)) {
            out_vals->len = filled;
            ray_release(out_vals);
            if (extra_res) ray_release(extra_res);
            if (miss_res) ray_release(miss_res);
            ray_release(prefix_res);
            return el ? el : ray_error("oom", NULL);
        }
        if (!alloc) ray_retain(el);
        dst[filled++] = el;
    }
    for (int64_t k = 0; k < extra; k++) {
        int alloc = 0;
        ray_t* el = collection_elem(extra_res, k, &alloc);
        if (!el || RAY_IS_ERR(el)) {
            out_vals->len = filled;
            ray_release(out_vals);
            ray_release(extra_res);
            if (miss_res) ray_release(miss_res);
            ray_release(prefix_res);
            return el ? el : ray_error("oom", NULL);
        }
        if (!alloc) ray_retain(el);
        dst[filled++] = el;
    }
    out_vals->len = out_n;
    if (extra_res) ray_release(extra_res);
    if (miss_res) ray_release(miss_res);
    ray_release(prefix_res);
    return out_vals;
}

static ray_t* dict_binary_op(ray_binary_fn fn, uint16_t dag_op, const char* opname,
                             ray_t* a, ray_t* b, int64_t identity, bool allow_temporal) {
    if (RAY_UNLIKELY(ray_stack_short()))
        return ray_error("limit", "value nested too deep for this thread's stack");
    if (!a || !b)
        return ray_error("type", "cannot %s missing operand", opname);
    bool left_dict = a->type == RAY_DICT;
    bool right_dict = b->type == RAY_DICT;
    if (!ray_map_memo_active() &&
        ((left_dict && ray_dict_vals(a)->type == RAY_LIST) ||
         (right_dict && ray_dict_vals(b)->type == RAY_LIST)))
        return atomic_map_binary_op_memo_run(fn, dag_op, a, b);
    if (!left_dict || !right_dict) {
        ray_t* scalar = left_dict ? b : a;
        if (!dict_arith_scalar_ok(scalar, allow_temporal))
            return ray_error("type", "%s: dictionary operand requires a compatible scalar or dictionary", opname);
        return dict_arith_scalar(fn, dag_op, left_dict ? a : b, scalar, left_dict);
    }

    ray_t* ak = ray_dict_keys(a);
    ray_t* av = ray_dict_vals(a);
    int64_t an = ak->len;
    ray_t* bk = ray_dict_keys(b);
    ray_t* bv = ray_dict_vals(b);
    int64_t bn = bk->len;

    if (an == 0 && bn == 0) {
        ray_retain(a);
        return a;
    }
    if (an == 0 || bn == 0) {
        ray_t* id_atom = ray_i64(identity);
        if (!id_atom || RAY_IS_ERR(id_atom)) return id_atom ? id_atom : ray_error("oom", NULL);
        ray_t* r = dict_arith_scalar(fn, dag_op, an == 0 ? b : a, id_atom, bn == 0);
        ray_release(id_atom);
        return r;
    }
    if (ak->type != bk->type)
        return ray_error("type", "%s: dictionary key types must match, got %s and %s",
                         opname, ray_type_name(ak->type), ray_type_name(bk->type));

    if (an == bn) {
        ray_t* same = ray_identical_fn(ak, bk);
        if (!same || RAY_IS_ERR(same)) return same ? same : ray_error("oom", NULL);
        bool aligned = same->b8;
        ray_release(same);
        if (aligned) {
            if (av->type != RAY_LIST && bv->type != RAY_LIST) {
                ray_t* out_vals = atomic_map_binary_op(fn, dag_op, av, bv);
                if (!out_vals || RAY_IS_ERR(out_vals))
                    return out_vals ? out_vals : ray_error("oom", NULL);
                ray_retain(ak);
                return ray_dict_new(ak, out_vals);
            }
            ray_t* out_vals = ray_alloc((size_t)an * sizeof(ray_t*));
            if (!out_vals || RAY_IS_ERR(out_vals))
                return out_vals ? out_vals : ray_error("oom", NULL);
            out_vals->type = RAY_LIST;
            out_vals->len = 0;
            ray_t** dst = (ray_t**)ray_data(out_vals);
            for (int64_t i = 0; i < an; i++) {
                if ((i & 0xFFFF) == 0 && ray_interrupted()) {
                    out_vals->len = i;
                    ray_release(out_vals);
                    return ray_error("cancel", "interrupted");
                }
                int la = 0, ra = 0;
                ray_t* left = dict_arith_elem(av, i, &la);
                ray_t* right = dict_arith_elem(bv, i, &ra);
                if (!left || RAY_IS_ERR(left) || !right || RAY_IS_ERR(right)) {
                    ray_t* err = (left && RAY_IS_ERR(left)) ? left
                               : (right && RAY_IS_ERR(right)) ? right
                               : ray_error("oom", NULL);
                    if (left && left != err && la) ray_release(left);
                    if (right && right != err) {
                        if (RAY_IS_ERR(right)) ray_error_free(right);
                        else if (ra) ray_release(right);
                    }
                    out_vals->len = i;
                    ray_release(out_vals);
                    return err;
                }
                ray_t* r = dict_arith_cell(fn, dag_op, left, right);
                if (la) ray_release(left);
                if (ra) ray_release(right);
                if (!r || RAY_IS_ERR(r)) {
                    out_vals->len = i;
                    ray_release(out_vals);
                    return r ? r : ray_error("oom", NULL);
                }
                dst[i] = r;
            }
            out_vals->len = an;
            ray_retain(ak);
            return ray_dict_new(ak, out_vals);
        }
    }

    ray_t* matches = ray_dict_find_keys(bk, ak);
    if (!matches || RAY_IS_ERR(matches)) return matches ? matches : ray_error("oom", NULL);
    ray_t* seen_blk = ray_alloc_zeroed((size_t)bn);
    if (!seen_blk || RAY_IS_ERR(seen_blk)) {
        ray_release(matches);
        return seen_blk ? seen_blk : ray_error("oom", NULL);
    }
    uint8_t* seen = (uint8_t*)ray_data(seen_blk);
    const int64_t* mdata = (const int64_t*)ray_data(matches);
    int64_t matched = 0;
    for (int64_t i = 0; i < an; i++) {
        int64_t j = mdata[i];
        if (j != NULL_I64 && j >= 0 && j < bn && !seen[j]) {
            seen[j] = 1;
            matched++;
        }
    }
    int64_t extra_n = bn - matched;
    int64_t out_n = an + extra_n;

    ray_t* out_keys = NULL;
    ray_t* added = NULL;
    if (extra_n == 0) {
        out_keys = ak;
        ray_retain(out_keys);
    } else {
        added = ray_vec_new(RAY_I64, extra_n);
        if (!added || RAY_IS_ERR(added)) {
            ray_free(seen_blk);
            ray_release(matches);
            return added ? added : ray_error("oom", NULL);
        }
        int64_t* added_idx = (int64_t*)ray_data(added);
        for (int64_t j = 0; j < bn; j++) {
            if (!seen[j]) added_idx[added->len++] = j;
        }
        ray_t* extra_keys = ray_at_fn(bk, added);
        if (!extra_keys || RAY_IS_ERR(extra_keys)) {
            ray_release(added);
            ray_free(seen_blk);
            ray_release(matches);
            return extra_keys ? extra_keys : ray_error("oom", NULL);
        }
        out_keys = ray_concat_fn(ak, extra_keys);
        ray_release(extra_keys);
        if (!out_keys || RAY_IS_ERR(out_keys)) {
            ray_release(added);
            ray_free(seen_blk);
            ray_release(matches);
            return out_keys ? out_keys : ray_error("oom", NULL);
        }
    }

    if (matched == an && extra_n == 0 && av->type != RAY_LIST && bv->type != RAY_LIST) {
        ray_t* bv_aligned = ray_at_fn(bv, matches);
        if (!bv_aligned || RAY_IS_ERR(bv_aligned)) {
            ray_release(out_keys);
            ray_free(seen_blk);
            ray_release(matches);
            return bv_aligned ? bv_aligned : ray_error("oom", NULL);
        }
        ray_t* out_vals = atomic_map_binary_op(fn, dag_op, av, bv_aligned);
        ray_release(bv_aligned);
        ray_free(seen_blk);
        ray_release(matches);
        if (!out_vals || RAY_IS_ERR(out_vals)) {
            ray_release(out_keys);
            return out_vals ? out_vals : ray_error("oom", NULL);
        }
        return ray_dict_new(out_keys, out_vals);
    }

    if (dict_num_vec_type(av->type) && dict_num_vec_type(bv->type)) {
        ray_t* values = dict_partial_numeric(fn, dag_op, identity, av, bv, matches, matched, added);
        if (added) ray_release(added);
        ray_free(seen_blk);
        ray_release(matches);
        if (RAY_IS_ERR(values)) { ray_release(out_keys); return values; }
        return ray_dict_new(out_keys, values);
    }

    ray_t* out_vals = ray_alloc((size_t)out_n * sizeof(ray_t*));
    if (!out_vals || RAY_IS_ERR(out_vals)) {
        ray_release(out_keys);
        if (added) ray_release(added);
        ray_free(seen_blk);
        ray_release(matches);
        return out_vals ? out_vals : ray_error("oom", NULL);
    }
    out_vals->type = RAY_LIST;
    out_vals->len = 0;

    ray_t* id_atom = (matched < an || extra_n > 0) ? ray_i64(identity) : NULL;
    if ((matched < an || extra_n > 0) && (!id_atom || RAY_IS_ERR(id_atom))) {
        ray_release(out_vals);
        ray_release(out_keys);
        if (added) ray_release(added);
        ray_free(seen_blk);
        ray_release(matches);
        return id_atom ? id_atom : ray_error("oom", NULL);
    }

    ray_t** dst = (ray_t**)ray_data(out_vals);
    ray_t* err = NULL;
    int64_t filled = 0;
    for (int64_t i = 0; i < an; i++) {
        if ((i & 0xFFFF) == 0 && ray_interrupted()) {
            err = ray_error("cancel", "interrupted");
            break;
        }
        int la = 0, ra = 0;
        ray_t* left = dict_arith_elem(av, i, &la);
        int64_t j = mdata[i];
        ray_t* right = (j != NULL_I64) ? dict_arith_elem(bv, j, &ra) : id_atom;
        if (!left || RAY_IS_ERR(left) || !right || RAY_IS_ERR(right)) {
            err = (left && RAY_IS_ERR(left)) ? left
                : (right && RAY_IS_ERR(right)) ? right
                : ray_error("oom", NULL);
            if (left && left != err && la) ray_release(left);
            if (right && right != err) {
                if (RAY_IS_ERR(right)) ray_error_free(right);
                else if (ra) ray_release(right);
            }
            break;
        }
        ray_t* r = dict_arith_cell(fn, dag_op, left, right);
        if (la) ray_release(left);
        if (ra) ray_release(right);
        if (!r || RAY_IS_ERR(r)) {
            err = r ? r : ray_error("oom", NULL);
            break;
        }
        dst[filled++] = r;
    }

    if (!err && extra_n > 0) {
        const int64_t* added_idx = (const int64_t*)ray_data(added);
        for (int64_t k = 0; k < extra_n; k++) {
            if ((k & 0xFFFF) == 0 && ray_interrupted()) {
                err = ray_error("cancel", "interrupted");
                break;
            }
            int ra = 0;
            ray_t* right = dict_arith_elem(bv, added_idx[k], &ra);
            if (!right || RAY_IS_ERR(right)) {
                err = right ? right : ray_error("oom", NULL);
                break;
            }
            ray_t* r = dict_arith_cell(fn, dag_op, id_atom, right);
            if (ra) ray_release(right);
            if (!r || RAY_IS_ERR(r)) {
                err = r ? r : ray_error("oom", NULL);
                break;
            }
            dst[filled++] = r;
        }
    }

    if (id_atom) ray_release(id_atom);
    if (added) ray_release(added);
    ray_free(seen_blk);
    ray_release(matches);

    if (err) {
        out_vals->len = filled;
        ray_release(out_vals);
        ray_release(out_keys);
        return err;
    }
    out_vals->len = out_n;
    return ray_dict_new(out_keys, out_vals);
}

ray_t* ray_mul_fn(ray_t* a, ray_t* b) {
    if ((a && a->type == RAY_DICT) || (b && b->type == RAY_DICT))
        return dict_binary_op(ray_mul_fn, OP_MUL, "multiply", a, b, 1, false);
    if (ray_has_timespan(a) || ray_has_timespan(b)) return ray_timespan_binary(OP_MUL, a, b);
    if ((a && RAY_IS_PARTED(a->type)) || (b && RAY_IS_PARTED(b->type)))
        return atomic_map_binary_op(ray_mul_fn, OP_MUL, a, b);

    if (((a->type == -RAY_F64 || a->type == -RAY_F32) && b->type == -RAY_TIME) ||
        (a->type == -RAY_TIME && (b->type == -RAY_F64 || b->type == -RAY_F32)))
        return ray_error("type", "multiply: temporal arithmetic requires integer factors, got %s and %s",
                         ray_type_name(a->type), ray_type_name(b->type));

    /* int * TIME → TIME, TIME * int → TIME */
    if (is_numeric(a) && b->type == -RAY_TIME) {
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b)) return ray_typed_null(-RAY_TIME);
        return ray_time(as_i64(a) * b->i64);
    }
    if (a->type == -RAY_TIME && is_numeric(b)) {
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b)) return ray_typed_null(-RAY_TIME);
        return ray_time(a->i64 * as_i64(b));
    }
    /* TIME * TIME → error */
    if (a->type == -RAY_TIME && b->type == -RAY_TIME)
        return ray_error("type", "multiply: cannot multiply %s by %s",
                         ray_type_name(a->type), ray_type_name(b->type));

    if (!is_numeric(a) || !is_numeric(b))
        return ray_error("type", "cannot multiply %s and %s",
                         ray_type_name(a->type), ray_type_name(b->type));
    /* Null propagation */
    if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b)) return null_for_promoted(a, b);
    if (both_f32_atoms(a, b)) return ray_f32(ray_f64_to_f32_fin(as_f64(a) * as_f64(b)));
    if (is_float_op(a, b)) return make_f64(as_f64(a) * as_f64(b));
    int8_t rt = arith_atom_type(a, b);
    /* uint64 wrap on overflow (defined), like ray_add_fn / the vector kernel. */
    int64_t la = as_i64(a), lb = as_i64(b);
    return make_typed_int(rt, (int64_t)((uint64_t)la * (uint64_t)lb));
}

ray_t* ray_div_fn(ray_t* a, ray_t* b) {
    if ((a && a->type == RAY_DICT) || (b && b->type == RAY_DICT))
        return dict_binary_op(ray_div_fn, OP_DIV, "divide", a, b, 1, false);
    if (ray_has_timespan(a) || ray_has_timespan(b)) return ray_timespan_binary(OP_DIV, a, b);
    if ((a && RAY_IS_PARTED(a->type)) || (b && RAY_IS_PARTED(b->type)))
        return atomic_map_binary_op(ray_div_fn, OP_DIV, a, b);
    if (!is_numeric(a) || !is_numeric(b))
        return ray_error("type", "cannot divide %s by %s",
                         ray_type_name(a->type), ray_type_name(b->type));
    if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b))
        return ray_typed_null(-RAY_F64);
    double bv = as_f64(b);
    if (bv == 0.0)
        return ray_typed_null(-RAY_F64);
    return make_f64(as_f64(a) / bv);
}

ray_t* ray_idiv_fn(ray_t* a, ray_t* b) {
    if ((a && a->type == RAY_DICT) || (b && b->type == RAY_DICT))
        return dict_binary_op(ray_idiv_fn, OP_IDIV, "div", a, b, 1, false);
    if (ray_has_timespan(a) || ray_has_timespan(b)) return ray_timespan_binary(OP_IDIV, a, b);
    if (!is_numeric(a) || !is_numeric(b))
        return ray_error("type", "cannot div %s by %s",
                         ray_type_name(a->type), ray_type_name(b->type));
    /* The result takes the promotion table's type, as + - * do (#972):
     * integers floor-divide in the wider width, floats floor in float. */
    int8_t rt = arith_atom_type(a, b);
    if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b))
        return ray_typed_null(rt);
    if (is_float_op(a, b)) {
        double bv = as_f64(b);
        if (bv == 0.0)
            return ray_typed_null(rt);
        double q = floor(as_f64(a) / bv);
        if (rt == -RAY_F32) return ray_f32(ray_f64_to_f32_fin(q));
        return make_f64(q);
    }
    /* Integer div: stay in int64 space. The double round-trip silently
     * loses precision for magnitudes > 2^53. */
    int64_t bv = as_i64(b);
    int64_t la = as_i64(a);
    /* bv==0 → null; INT64_MIN/-1 overflow → null (unreachable while INT64_MIN
     * is the i64 null sentinel and caught above, but keep the guard so the
     * scalar path can never trip signed-overflow UB — symmetric with the
     * vector floor_idiv_i64_checked kernel). */
    if (bv == 0 || (la == INT64_MIN && bv == -1))
        return rt == -RAY_U8 ? make_typed_int(rt, 0)   /* U8 has no null */
                             : ray_typed_null(rt);
    int64_t q = la / bv;
    if (la % bv != 0 && ((la < 0) != (bv < 0)))
        q--; /* floor toward -inf */
    /* |q| <= |la|: the quotient fits the wider operand's width */
    return make_typed_int(rt, q);
}

ray_t* ray_mod_fn(ray_t* a, ray_t* b) {
    if ((a && a->type == RAY_DICT) || (b && b->type == RAY_DICT))
        return dict_binary_op(ray_mod_fn, OP_MOD, "mod", a, b, 1, false);
    if (ray_has_timespan(a) || ray_has_timespan(b)) return ray_timespan_binary(OP_MOD, a, b);
    if ((a && RAY_IS_PARTED(a->type)) || (b && RAY_IS_PARTED(b->type)))
        return atomic_map_binary_op(ray_mod_fn, OP_MOD, a, b);
    /* Temporal % numeric → temporal (same type as left operand) */
    if (is_temporal(a) && is_numeric(b)) {
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b))
            return ray_typed_null(a->type);
        int64_t bv;
        if (b->type == -RAY_F64 || b->type == -RAY_F32) {
            double bvf = as_f64(b);
            if (bvf == 0.0)
                return ray_typed_null(a->type);
            bv = (int64_t)bvf;
        } else {
            bv = as_i64(b);
        }
        if (bv == 0)
            return ray_typed_null(a->type);

        int64_t av = a->i64;
        int64_t q = av / bv;
        if ((av ^ bv) < 0 && q * bv != av) q--;
        int64_t result = av - bv * q;
        if (a->type == -RAY_TIME)      return ray_time(result);
        if (a->type == -RAY_DATE)      return ray_date(result);
        return ray_timestamp(result);
    }
    if (!is_numeric(a) || !is_numeric(b))
        return ray_error("type", "cannot mod %s by %s",
                         ray_type_name(a->type), ray_type_name(b->type));

    /* The result takes the promotion table's type (#972), so a narrow
     * divisor no longer truncates a wider dividend (#1227: (% 300 0xff)
     * read 300 as its low byte). */
    int8_t rt = arith_atom_type(a, b);
    if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b))
        return ray_typed_null(rt);

    /* Float modulo: a - b * floor(a/b), rounded once (ray_fmod_floor), as
     * the vector kernels give it.  An F32 result is taken in F32 (#1349:
     * the product b * floor(a/b) of the old formula lost the remainder
     * past 2^53, and the residual snap moved results near 0 and b). */
    if (is_float_op(a, b)) {
        double av = as_f64(a), bv = as_f64(b);
        if (bv == 0.0)
            return ray_typed_null(rt);
        if (rt == -RAY_F32) return ray_f32(ray_fmod_floor_f32((float)av, (float)bv));
        return make_f64(ray_fmod_floor(av, bv));
    }

    /* Integer modulo: result = a - b * floor(a/b), sign follows b (divisor).
     * A zero divisor is null, except a U8 one and a U8 result, which have
     * no null: unsigned byte modulo by 0 is 0, as the vector kernels give. */
    int64_t av = as_i64(a), bv = as_i64(b);
    if (bv == 0)
        return (b->type == -RAY_U8 || rt == -RAY_U8) ? make_typed_int(rt, 0)
                                                     : ray_typed_null(rt);

    /* Floor modulo without the av - bv*q product, which can overflow
     * (INT64_MIN is the null, so av % -1 never traps here). */
    int64_t r = av % bv;
    if (r != 0 && ((r ^ bv) < 0)) r += bv;
    return make_typed_int(rt, r);
}

ray_t* ray_neg_fn(ray_t* x) {
    if (ray_has_timespan(x)) {
        if (is_collection(x)) return atomic_map_unary(ray_neg_fn, x);
        if (RAY_ATOM_IS_NULL(x)) return ray_typed_null(-RAY_TIMESPAN);
        return ray_timespan(-x->i64);
    }
    if (RAY_ATOM_IS_NULL(x)) { ray_retain(x); return x; }
    if (x->type == -RAY_F64) return make_f64(-x->f64);
    if (x->type == -RAY_F32) return ray_f32((float)-x->f64);
    /* INT_MIN is the lone overflow case for signed negation: -INT_MIN
     * doesn't fit in the same width.  By convention, surface this
     * as a typed null of the same width — preserving type, avoiding UB,
     * and giving the caller a `nil?`-detectable signal that overflow
     * happened.  Consistent with how `(neg 0Ni) → 0Ni` propagates. */
    if (x->type == -RAY_I64) {
        if (RAY_UNLIKELY(x->i64 == INT64_MIN)) return ray_typed_null(-RAY_I64);
        return make_i64(-x->i64);
    }
    if (x->type == -RAY_I32) {
        if (RAY_UNLIKELY(x->i32 == INT32_MIN)) return ray_typed_null(-RAY_I32);
        return make_i32(-x->i32);
    }
    if (x->type == -RAY_I16) {
        if (RAY_UNLIKELY(x->i16 == INT16_MIN)) return ray_typed_null(-RAY_I16);
        return make_i16(-x->i16);
    }
    return ray_error("type", "negate: expects a numeric argument, got %s", ray_type_name(x->type));
}

/* round: round to nearest integer (ties go away from zero), returns f64 */
ray_t* ray_round_fn(ray_t* x) {
    if (RAY_ATOM_IS_NULL(x)) {
        if (x->type == -RAY_F32) return ray_typed_null(-RAY_F32);
        return ray_typed_null(-RAY_F64);
    }
    if (x->type == -RAY_F64) return make_f64(round(x->f64));
    if (x->type == -RAY_F32) return ray_f32(roundf((float)x->f64));
    if (is_numeric(x)) return make_f64(round(as_f64(x)));
    return ray_error("type", "round: expects a numeric argument, got %s", ray_type_name(x->type));
}

/* floor: round toward -inf, returns f64 for f64, identity for int */
ray_t* ray_floor_fn(ray_t* x) {
    if (RAY_ATOM_IS_NULL(x)) { ray_retain(x); return x; }
    if (x->type == -RAY_F64) return make_f64(floor(x->f64));
    if (x->type == -RAY_F32) return ray_f32(floorf((float)x->f64));
    if (is_numeric(x)) { ray_retain(x); return x; }
    return ray_error("type", "floor: expects a numeric argument, got %s", ray_type_name(x->type));
}

/* ceil: round toward +inf, returns f64 for f64, identity for int */
ray_t* ray_ceil_fn(ray_t* x) {
    if (RAY_ATOM_IS_NULL(x)) { ray_retain(x); return x; }
    if (x->type == -RAY_F64) return make_f64(ceil(x->f64));
    if (x->type == -RAY_F32) return ray_f32(ceilf((float)x->f64));
    if (is_numeric(x)) { ray_retain(x); return x; }
    return ray_error("type", "ceil: expects a numeric argument, got %s", ray_type_name(x->type));
}

/* abs: absolute value, preserves type.  INT_MIN has no representable
 * positive in the same width — return a typed null instead (same
 * convention as `neg`).  Stops `(abs -32768h) → -32768h` (negative
 * result from abs!) and `(abs INT_MIN)` UB simultaneously. */
ray_t* ray_abs_fn(ray_t* x) {
    if (ray_has_timespan(x)) {
        if (is_collection(x)) return atomic_map_unary(ray_abs_fn, x);
        if (RAY_ATOM_IS_NULL(x)) return ray_typed_null(-RAY_TIMESPAN);
        return ray_timespan(x->i64 < 0 ? -x->i64 : x->i64);
    }
    if (RAY_ATOM_IS_NULL(x)) { ray_retain(x); return x; }
    if (x->type == -RAY_F64) return make_f64(fabs(x->f64));
    if (x->type == -RAY_F32) return ray_f32(fabsf((float)x->f64));
    if (x->type == -RAY_I64) {
        if (RAY_UNLIKELY(x->i64 == INT64_MIN)) return ray_typed_null(-RAY_I64);
        return make_i64(x->i64 < 0 ? -x->i64 : x->i64);
    }
    if (x->type == -RAY_I32) {
        if (RAY_UNLIKELY(x->i32 == INT32_MIN)) return ray_typed_null(-RAY_I32);
        return make_i32(x->i32 < 0 ? -x->i32 : x->i32);
    }
    if (x->type == -RAY_I16) {
        if (RAY_UNLIKELY(x->i16 == INT16_MIN)) return ray_typed_null(-RAY_I16);
        return make_i16(x->i16 < 0 ? -x->i16 : x->i16);
    }
    return ray_error("type", "abs: expects a numeric argument, got %s", ray_type_name(x->type));
}

/* sqrt: square root, returns f64 */
ray_t* ray_sqrt_fn(ray_t* x) {
    if (RAY_ATOM_IS_NULL(x)) return ray_typed_null(-RAY_F64);
    if (x->type == -RAY_F64) return make_f64(sqrt(x->f64));
    if (is_numeric(x)) return make_f64(sqrt(as_f64(x)));
    return ray_error("type", "sqrt: expects a numeric argument, got %s", ray_type_name(x->type));
}

/* log: natural logarithm, returns f64 */
ray_t* ray_log_fn(ray_t* x) {
    if (RAY_ATOM_IS_NULL(x)) return ray_typed_null(-RAY_F64);
    if (x->type == -RAY_F64) return make_f64(log(x->f64));
    if (is_numeric(x)) return make_f64(log(as_f64(x)));
    return ray_error("type", "log: expects a numeric argument, got %s", ray_type_name(x->type));
}

/* exp: e^x, returns f64 */
ray_t* ray_exp_fn(ray_t* x) {
    if (RAY_ATOM_IS_NULL(x)) return ray_typed_null(-RAY_F64);
    if (x->type == -RAY_F64) return make_f64(exp(x->f64));
    if (is_numeric(x)) return make_f64(exp(as_f64(x)));
    return ray_error("type", "exp: expects a numeric argument, got %s", ray_type_name(x->type));
}

ray_t* ray_sin_fn(ray_t* x) {
    return ray_f64_unary_math_fn(x, ray_sin_fn, ray_sin_op, sin, "sin");
}

ray_t* ray_asin_fn(ray_t* x) {
    return ray_f64_unary_math_fn(x, ray_asin_fn, ray_asin_op, asin, "asin");
}

ray_t* ray_cos_fn(ray_t* x) {
    return ray_f64_unary_math_fn(x, ray_cos_fn, ray_cos_op, cos, "cos");
}

ray_t* ray_acos_fn(ray_t* x) {
    return ray_f64_unary_math_fn(x, ray_acos_fn, ray_acos_op, acos, "acos");
}

ray_t* ray_tan_fn(ray_t* x) {
    return ray_f64_unary_math_fn(x, ray_tan_fn, ray_tan_op, tan, "tan");
}

ray_t* ray_atan_fn(ray_t* x) {
    return ray_f64_unary_math_fn(x, ray_atan_fn, ray_atan_op, atan, "atan");
}

ray_t* ray_reciprocal_fn(ray_t* x) {
    if (ray_is_vec(x)) {
        if (!arith_numeric_vec_type(x->type))
            return ray_error("type", "reciprocal: expects a numeric argument, got %s",
                             ray_type_name(x->type));
        return arith_unary_dag_vec(x, ray_reciprocal_op);
    }
    if (x->type == RAY_LIST)
        return atomic_map_unary(ray_reciprocal_fn, x);
    if (RAY_ATOM_IS_NULL(x)) return ray_typed_null(-RAY_F64);
    if (!is_numeric(x))
        return ray_error("type", "reciprocal: expects a numeric argument, got %s",
                         ray_type_name(x->type));
    double v = as_f64(x);
    return v != 0.0 ? make_f64(1.0 / v) : ray_typed_null(-RAY_F64);
}

ray_t* ray_signum_fn(ray_t* x) {
    if (ray_is_vec(x)) {
        if (!arith_numeric_vec_type(x->type))
            return ray_error("type", "signum: expects a numeric argument, got %s",
                             ray_type_name(x->type));
        return arith_unary_dag_vec(x, ray_signum_op);
    }
    if (x->type == RAY_LIST)
        return atomic_map_unary(ray_signum_fn, x);
    if (RAY_ATOM_IS_NULL(x)) return ray_typed_null(-RAY_I64);
    if (!is_numeric(x))
        return ray_error("type", "signum: expects a numeric argument, got %s",
                         ray_type_name(x->type));
    double v = as_f64(x);
    return make_i64((v > 0.0) - (v < 0.0));
}

/* pow: x raised to y, returns f64.
 *
 * Atomic binary — broadcasts over numeric vectors via the same
 * RAY_FN_ATOMIC dispatch the other binary atomic ops use.  Result is
 * always F64; integer bases with integer exponents still go through
 * libm pow() so fractional exponents use standard floating-point
 * semantics (e.g. (pow 2 0.5) → 1.41…).
 *
 * Null propagation: either operand null → typed F64 null. */
ray_t* ray_pow_fn(ray_t* x, ray_t* y) {
    if (RAY_ATOM_IS_NULL(x) || RAY_ATOM_IS_NULL(y))
        return ray_typed_null(-RAY_F64);
    if (!is_numeric(x) || !is_numeric(y))
        return ray_error("type", "pow: expects numeric base and exponent, got %s and %s",
                         ray_type_name(x->type), ray_type_name(y->type));
    return make_f64(pow(as_f64(x), as_f64(y)));
}
