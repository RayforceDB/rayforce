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

#include "lang/internal.h"
#include "core/pool.h"
#include "vec/vec.h"

/* Local selector; bucket evaluation does not allocate a DAG opcode. */
#define SPAN_BUCKET UINT16_MAX

static int8_t span_base(int8_t t) {
    if (t < 0) return (int8_t)-t;
    return RAY_IS_PARTED(t) ? (int8_t)RAY_PARTED_BASETYPE(t) : t;
}

static bool span_number(int8_t t) { return t >= RAY_BOOL && t <= RAY_F64; }
static bool span_divisor(int8_t t) {
    return span_number(t) || t == RAY_TIMESPAN || t == RAY_TIME ||
           t == RAY_DATE || t == RAY_TIMESTAMP;
}

int8_t ray_timespan_binary_type(uint16_t op, int8_t left, int8_t right) {
    int8_t a = span_base(left), b = span_base(right);
    bool an = a == RAY_TIMESPAN, bn = b == RAY_TIMESPAN;
    /* Two points of the same kind are a duration apart; a TIME is a point
     * of the day, so TIME + TIME has no meaning (as TIMESTAMP + TIMESTAMP). */
    if (op == OP_SUB && a == b && (a == RAY_TIMESTAMP || a == RAY_TIME)) return RAY_TIMESPAN;
    if (!an && !bn) return 0;
    if (op == SPAN_BUCKET && span_divisor(a) && span_divisor(b))
        return a == RAY_F64 || a == RAY_F32 || b == RAY_F64 || b == RAY_F32
            ? RAY_F64 : span_number(a) ? RAY_I64 : a;

    if (op >= OP_EQ && op <= OP_GE)
        return ((an && (bn || span_number(b) || b == RAY_TIME || b == RAY_TIMESTAMP)) ||
                (bn && (span_number(a) || a == RAY_TIME || a == RAY_TIMESTAMP))) ? RAY_BOOL : -1;
    if (op == OP_ADD || op == OP_SUB) {
        if (a == RAY_DATE || b == RAY_DATE || a == RAY_TIMESTAMP || b == RAY_TIMESTAMP)
            return RAY_TIMESTAMP;
        /* A TIME moved by a duration is a TIME, not wrapped at 24 h. */
        if ((a == RAY_TIME && bn) || (an && b == RAY_TIME)) return RAY_TIME;
        if ((an || span_number(a) || a == RAY_TIME) &&
            (bn || span_number(b) || b == RAY_TIME))
            return a == RAY_F64 || b == RAY_F64 || a == RAY_F32 || b == RAY_F32 ? RAY_F64 : RAY_TIMESPAN;
    }
    /* A TIME is a point of the day: it has no quotient by a duration.  (A
     * duration divided by a TIME reads the TIME as its millisecond count,
     * as q does.) */
    if ((op == OP_DIV || op == OP_IDIV) && a == RAY_TIME) return -1;
    if (op == OP_DIV && span_divisor(a) && span_divisor(b)) return RAY_F64;
    if (op == OP_IDIV && span_divisor(a) && span_divisor(b))
        return an ? RAY_TIMESPAN : (a == RAY_F32 ? RAY_F64 : a == RAY_BOOL || a == RAY_U8 || a == RAY_I16 ? RAY_I32 : a);
    if ((op == OP_MUL || op == OP_MOD) && an != bn &&
        (an ? span_number(b) : span_number(a)))
        return a == RAY_F64 || b == RAY_F64 || a == RAY_F32 || b == RAY_F32 ? RAY_F64 : RAY_TIMESPAN;
    /* min / max of a duration and a number is a duration, whichever one
     * wins: the number counts nanoseconds (ray_timespan_from_number). */
    if ((op == OP_MIN2 || op == OP_MAX2) &&
        ((an && bn) || (an && span_number(b)) || (bn && span_number(a))))
        return RAY_TIMESPAN;
    return -1;
}

int64_t ray_timespan_from_number(ray_t* x) {
    if (x->type == -RAY_F32 || x->type == -RAY_F64) return ray_cast_f64_to_i64_null(round(x->f64));
    if (x->type == -RAY_BOOL) return x->b8 != 0;
    return as_i64(x);
}

static int64_t span_value(ray_t* x, uint16_t op) {
    if (op == OP_DIV || op == OP_IDIV || op == SPAN_BUCKET) {
        if (x->type == -RAY_DATE || x->type == -RAY_TIME) return x->i32;
    }
    if (x->type == -RAY_DATE) return wrap_mul_i64(x->i32, INT64_C(86400000000000));
    if (x->type == -RAY_TIME) return (int64_t)x->i32 * INT64_C(1000000);
    return ray_timespan_from_number(x);
}

static ray_binary_fn span_fn(uint16_t op) {
    switch (op) {
    case OP_ADD: return ray_add_fn; case OP_SUB: return ray_sub_fn;
    case OP_MUL: return ray_mul_fn; case OP_DIV: return ray_div_fn;
    case OP_IDIV: return ray_idiv_fn; case OP_MOD: return ray_mod_fn;
    case OP_EQ: return ray_eq_fn; case OP_NE: return ray_neq_fn;
    case OP_LT: return ray_lt_fn; case OP_LE: return ray_lte_fn;
    case OP_GT: return ray_gt_fn; case OP_GE: return ray_gte_fn;
    case OP_MIN2: return ray_min2_fn; case OP_MAX2: return ray_max2_fn;
    case SPAN_BUCKET: return ray_xbar_fn;
    default: return NULL;
    }
}

typedef struct {
    int64_t i;
    double f;
    bool missing;
} span_result_t;

static span_result_t span_eval(uint16_t op, ray_t* a, ray_t* b, int8_t out) {
    bool na = RAY_ATOM_IS_NULL(a), nb = RAY_ATOM_IS_NULL(b);
    if (out == RAY_TIMESTAMP && (op == OP_ADD || op == OP_SUB) &&
        (a->type == -RAY_DATE || b->type == -RAY_DATE)) {
        /* a DATE moved by a duration (the other side, its raw count): exact,
         * the null outside the TIMESTAMP range (#1995) */
        if (na || nb) return (span_result_t){.missing = true};
        int64_t v = a->type == -RAY_DATE ? date_shift_ns(a->i32, false, b->i64, op == OP_SUB)
                                         : date_shift_ns(b->i32, op == OP_SUB, a->i64, false);
        if (v == NULL_I64) return (span_result_t){.missing = true};
        return (span_result_t){.i = v};
    }
    int64_t av = span_value(a, op), bv = span_value(b, op), value = 0;
    /* a TIME bucketed by a duration is bucketed in nanoseconds */
    if (op == SPAN_BUCKET && a->type == -RAY_TIME) av = (int64_t)a->i32 * INT64_C(1000000);
    if (out == RAY_BOOL) {
        if (a->type == -RAY_TIMESTAMP && !na) {
            av %= INT64_C(86400000000000);
            if (av < 0) av += INT64_C(86400000000000);
        }
        if (b->type == -RAY_TIMESTAMP && !nb) {
            bv %= INT64_C(86400000000000);
            if (bv < 0) bv += INT64_C(86400000000000);
        }
        int cmp;
        if (na || nb) cmp = na == nb ? 0 : na ? -1 : 1;
        else if (a->type == -RAY_F64 || b->type == -RAY_F64 ||
                 a->type == -RAY_F32 || b->type == -RAY_F32) {
            double x = is_numeric(a) ? as_f64(a) : (double)av;
            double y = is_numeric(b) ? as_f64(b) : (double)bv;
            cmp = x < y ? -1 : x > y;
        } else cmp = av < bv ? -1 : av > bv;
        return (span_result_t){.i = (op == OP_EQ ? cmp == 0 : op == OP_NE ? cmp != 0 :
                        op == OP_LT ? cmp < 0 : op == OP_LE ? cmp <= 0 :
                        op == OP_GT ? cmp > 0 : cmp >= 0)};
    }
    if (op == OP_MAX2 && (na || nb) && na != nb)
        return (span_result_t){.i = na ? bv : av};
    if (na || nb) return (span_result_t){.missing = true};
    if (out == RAY_F64) {
        double x = is_numeric(a) ? as_f64(a) : (double)av;
        double y = is_numeric(b) ? as_f64(b) : (double)bv;
        double v = op == OP_ADD ? x + y : op == OP_SUB ? x - y :
                   op == OP_MUL ? x * y : op == OP_DIV ? x / y :
                   op == OP_IDIV ? floor(x / y) : op == SPAN_BUCKET ? y * floor(x / y) :
                   /* % is the floor modulo rounded once, as every other float
                    * route (#1362); a zero divisor is non-finite: null below */
                   (y != 0 ? ray_fmod_floor(x, y) : NAN);
        return (span_result_t){.f = __builtin_isfinite(v) ? v : NULL_F64};
    }
    if (out == RAY_TIME && (op == OP_ADD || op == OP_SUB)) {
        /* nanoseconds, floored to the TIME's milliseconds; a result outside
         * the lane (or on its null) is null, not a wrapped time */
        if (op == OP_ADD ? __builtin_add_overflow(av, bv, &value)
                         : __builtin_sub_overflow(av, bv, &value))
            return (span_result_t){.missing = true};
        int64_t ms = value / 1000000;
        if (value % 1000000 < 0) ms--;
        if (ms <= INT32_MIN || ms > INT32_MAX) return (span_result_t){.missing = true};
        return (span_result_t){.i = ms};
    }
    switch (op) {
    case OP_ADD: value = wrap_add_i64(av, bv); break;
    case OP_SUB: value = (int64_t)((uint64_t)av - (uint64_t)bv); break;
    case OP_MUL: value = wrap_mul_i64(av, bv); break;
    case OP_IDIV: case OP_MOD: case SPAN_BUCKET:
        if (!bv) return (span_result_t){.missing = true};
        value = av / bv;
        if (av % bv && (av < 0) != (bv < 0)) value--;
        if (op == OP_MOD) {
            value = av % bv;
            if (value && (av < 0) != (bv < 0)) value += bv;
        }
        if (op == SPAN_BUCKET) value = wrap_mul_i64(value, bv);
        if (op == SPAN_BUCKET && out == RAY_TIME) {
            /* the bucket start in nanoseconds, floored back to milliseconds */
            int64_t ms = value / 1000000;
            if (value % 1000000 < 0) ms--;
            if (ms <= INT32_MIN || ms > INT32_MAX) return (span_result_t){.missing = true};
            value = ms;
        }
        break;
    case OP_MIN2: value = av < bv ? av : bv; break;
    case OP_MAX2: value = av > bv ? av : bv; break;
    default: return (span_result_t){.missing = true};
    }
    return (span_result_t){.i = value};
}

static ray_t* span_atom(int8_t type, span_result_t value) {
    if (value.missing) return ray_typed_null(-type);
    switch (type) {
    case RAY_BOOL: return ray_bool(value.i != 0);
    case RAY_F64: return ray_f64(value.f);
    case RAY_TIMESPAN: return ray_timespan(value.i);
    case RAY_TIMESTAMP: return ray_timestamp(value.i);
    case RAY_TIME: return ray_time(value.i);
    case RAY_DATE: return ray_date(value.i);
    default: return make_typed_int(-type, value.i);
    }
}

static ray_t span_cell(ray_t* vector, int64_t row) {
    ray_t atom = {.type = (int8_t)-vector->type};
    const void* data = ray_data(vector);
    switch (vector->type) {
    case RAY_BOOL: atom.b8 = ((const uint8_t*)data)[row]; break;
    case RAY_U8: atom.u8 = ((const uint8_t*)data)[row]; break;
    case RAY_I16: atom.i16 = ((const int16_t*)data)[row]; break;
    case RAY_I32: case RAY_DATE: case RAY_TIME: atom.i32 = ((const int32_t*)data)[row]; break;
    case RAY_F32: atom.f64 = ((const float*)data)[row]; break;
    case RAY_F64: atom.f64 = ((const double*)data)[row]; break;
    default: atom.i64 = ((const int64_t*)data)[row]; break;
    }
    return atom;
}

/* Whether the atoms `a` and `b`, one a TIMESPAN, are equal as atom_eq's
 * duration rule (ray_timespan_binary's OP_EQ) compares them, allocating
 * nothing; 0 when no comparison is defined for their types. */
int ray_timespan_atom_eq(ray_t* a, ray_t* b) {
    int8_t type = ray_timespan_binary_type(OP_EQ, a->type, b->type);
    if (type <= 0) return 0;
    span_result_t v = span_eval(OP_EQ, a, b, type);
    return !v.missing && v.i != 0;
}

/* Cell `row` of the fixed-width vector `v` (BOOL, U8, I16, I32, I64, F32,
 * F64, DATE, TIME, TIMESTAMP or TIMESPAN) as an atom on the stack, its
 * null the sentinel it holds. */
ray_t ray_timespan_cell(ray_t* v, int64_t row) { return span_cell(v, row); }

/* Vector kernels for the shapes a point-in-time column meets most:
 *  - TIME - TIME: the millisecond difference as TIMESPAN nanoseconds.  A
 *    TIME lane times 1e6 fits an I64, so nothing overflows.
 *  - TIMESTAMP - TIMESTAMP: the nanosecond difference, wrapping as
 *    span_eval does.
 *  - TIME ± a TIMESPAN atom, and a TIMESPAN atom ± TIME: the TIME moved by
 *    the duration, floored to milliseconds as span_eval does.  With the
 *    duration split as q ms + r ns (0 <= r < 1e6), floor((x*1e6 + d)/1e6)
 *    is x + q, so a row is one add and a range check: a result outside the
 *    lane is null.
 * A null on either side is null.  A null atom side nulls every row. */
typedef struct {
    const void* a;
    const void* b;
    int64_t a0, b0;        /* the atom side of a difference */
    int64_t sign, q;       /* shift: sign * x + q */
    void* out;
    _Atomic bool nulls;
} span_time_ctx_t;

static void span_ts_diff_fn(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    span_time_ctx_t* c = vctx;
    const int64_t* a = c->a;
    const int64_t* b = c->b;
    int64_t* o = c->out;
    /* a wrapped difference can land on the null sentinel: count it as one */
    bool any = false;
    if (a && b)
        for (int64_t i = lo; i < hi; i++) {
            int64_t v = a[i] == NULL_I64 || b[i] == NULL_I64 ? NULL_I64
                      : (int64_t)((uint64_t)a[i] - (uint64_t)b[i]);
            o[i] = v; any |= v == NULL_I64;
        }
    else if (a)
        for (int64_t i = lo; i < hi; i++) {
            int64_t v = a[i] == NULL_I64 ? NULL_I64 : (int64_t)((uint64_t)a[i] - (uint64_t)c->b0);
            o[i] = v; any |= v == NULL_I64;
        }
    else
        for (int64_t i = lo; i < hi; i++) {
            int64_t v = b[i] == NULL_I64 ? NULL_I64 : (int64_t)((uint64_t)c->a0 - (uint64_t)b[i]);
            o[i] = v; any |= v == NULL_I64;
        }
    if (any) atomic_store_explicit(&c->nulls, true, memory_order_relaxed);
}

static void span_time_diff_fn(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    span_time_ctx_t* c = vctx;
    const int32_t* a = c->a;
    const int32_t* b = c->b;
    int64_t* o = c->out;
    if (a && b)
        for (int64_t i = lo; i < hi; i++)
            o[i] = a[i] == NULL_I32 || b[i] == NULL_I32 ? NULL_I64
                 : ((int64_t)a[i] - b[i]) * INT64_C(1000000);
    else if (a)
        for (int64_t i = lo; i < hi; i++)
            o[i] = a[i] == NULL_I32 ? NULL_I64 : ((int64_t)a[i] - c->b0) * INT64_C(1000000);
    else
        for (int64_t i = lo; i < hi; i++)
            o[i] = b[i] == NULL_I32 ? NULL_I64 : ((int64_t)c->a0 - b[i]) * INT64_C(1000000);
}

static void span_time_shift_fn(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    span_time_ctx_t* c = vctx;
    const int32_t* a = c->a;
    int32_t* o = c->out;
    int64_t sign = c->sign, q = c->q;
    bool any = false;
    for (int64_t i = lo; i < hi; i++) {
        int64_t v = sign * a[i] + q;
        bool null = a[i] == NULL_I32 || v <= INT32_MIN || v > INT32_MAX;
        o[i] = null ? NULL_I32 : (int32_t)v;
        any |= null;
    }
    if (any) atomic_store_explicit(&c->nulls, true, memory_order_relaxed);
}

static ray_t* span_point_vec(uint16_t op, ray_t* a, ray_t* b, int64_t n, bool shift, int8_t type) {
    ray_t* r = ray_vec_new(type, n);
    if (RAY_IS_ERR(r)) return r;
    r->len = n;
    span_time_ctx_t c = { .out = ray_data(r) };
    bool av = ray_is_vec(a), bv = ray_is_vec(b);
    ray_t* atom = av ? b : a;
    if (!av || !bv) {
        if (RAY_ATOM_IS_NULL(atom)) {
            if (type == RAY_TIME) for (int64_t i = 0; i < n; i++) ((int32_t*)c.out)[i] = NULL_I32;
            else for (int64_t i = 0; i < n; i++) ((int64_t*)c.out)[i] = NULL_I64;
            if (n) r->attrs |= RAY_ATTR_HAS_NULLS;
            return r;
        }
    }
    if (shift) {
        /* TIME ± d is x + (±d), d - TIME is -x + d; the atom is not the
         * null, so -d does not overflow */
        int64_t d = av && op == OP_SUB ? -atom->i64 : atom->i64;
        c.a = av ? ray_data(a) : ray_data(b);
        c.sign = !av && op == OP_SUB ? -1 : 1;
        c.q = d / 1000000;
        if (d % 1000000 < 0) c.q--;
    } else {
        c.a = av ? ray_data(a) : NULL;
        c.b = bv ? ray_data(b) : NULL;
        bool ms = span_base(a->type) == RAY_TIME;
        c.a0 = av ? 0 : ms ? a->i32 : a->i64;
        c.b0 = bv ? 0 : ms ? b->i32 : b->i64;
    }
    ray_pool_fn fn = shift ? span_time_shift_fn
                   : span_base(a->type) == RAY_TIME ? span_time_diff_fn : span_ts_diff_fn;
    ray_pool_t* pool = ray_pool_get();
    if (ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD)) ray_pool_dispatch(pool, fn, &c, n);
    else fn(&c, 0, 0, n);
    if (pool && atomic_load_explicit(&pool->cancelled, memory_order_acquire)) {
        ray_release(r);
        return ray_error("cancel", NULL);
    }
    if (atomic_load_explicit(&c.nulls, memory_order_relaxed) ||
        (fn == span_time_diff_fn &&
         ((av && ray_vec_may_have_nulls(a)) || (bv && ray_vec_may_have_nulls(b)))))
        r->attrs |= RAY_ATTR_HAS_NULLS;
    return r;
}

/* Vector kernels for the shapes whose operands are all 8-byte integers
 * (TIMESPAN, TIMESTAMP, I64), #1633: span_eval reads them as their raw
 * values, a null being NULL_I64 itself, so a row is the arithmetic on two
 * int64s with the null rule span_eval applies:
 *  - + and - to a TIMESPAN or a TIMESTAMP: a null on either side is null;
 *    otherwise the sum wraps, and a sum that lands on NULL_I64 reads as a
 *    null, as the per-cell loop flags it.
 *  - the comparisons: a TIMESTAMP side is its time of day (floor modulo a
 *    day) unless it is null; a null compares below every value and equal
 *    to a null, which is the signed compare of NULL_I64 = INT64_MIN.
 * On the pool, one task per range of rows. */
typedef struct {
    const int64_t* a;
    const int64_t* b;
    int64_t a0, b0;          /* the atom side, already reduced */
    bool a_ts, b_ts;         /* a TIMESTAMP side compared as its time of day */
    uint16_t op;
    void* out;
    _Atomic bool nulls;
} span_i64_ctx_t;

#define SPAN_DAY_NS INT64_C(86400000000000)
static inline int64_t span_tod(int64_t v) {
    if (v == NULL_I64) return v;
    int64_t r = v % SPAN_DAY_NS;
    return r < 0 ? r + SPAN_DAY_NS : r;
}

static void span_i64_arith_fn(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    span_i64_ctx_t* c = vctx;
    const int64_t* a = c->a;
    const int64_t* b = c->b;
    int64_t* o = c->out;
    uint64_t neg = c->op == OP_SUB ? ~UINT64_C(0) : 0;   /* x - y is x + (~y + 1) */
    uint64_t one = c->op == OP_SUB ? 1 : 0;
    bool any = false;
#define SPAN_ARITH_ROW(X, Y) do {                                                   \
        int64_t x_ = (X), y_ = (Y);                                                 \
        int64_t v_ = x_ == NULL_I64 || y_ == NULL_I64 ? NULL_I64                   \
                   : (int64_t)((uint64_t)x_ + ((uint64_t)y_ ^ neg) + one);          \
        o[i] = v_; any |= v_ == NULL_I64;                                           \
    } while (0)
    if (a && b)  for (int64_t i = lo; i < hi; i++) SPAN_ARITH_ROW(a[i], b[i]);
    else if (a)  for (int64_t i = lo; i < hi; i++) SPAN_ARITH_ROW(a[i], c->b0);
    else         for (int64_t i = lo; i < hi; i++) SPAN_ARITH_ROW(c->a0, b[i]);
#undef SPAN_ARITH_ROW
    if (any) atomic_store_explicit(&c->nulls, true, memory_order_relaxed);
}

static void span_i64_cmp_fn(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    span_i64_ctx_t* c = vctx;
    const int64_t* a = c->a;
    const int64_t* b = c->b;
    uint8_t* o = c->out;
    bool ats = c->a_ts, bts = c->b_ts;
#define SPAN_CMP_LOOP(CMP) do {                                                     \
        if (a && b)                                                                 \
            for (int64_t i = lo; i < hi; i++) {                                     \
                int64_t x = ats ? span_tod(a[i]) : a[i];                            \
                int64_t y = bts ? span_tod(b[i]) : b[i];                            \
                o[i] = (uint8_t)(x CMP y);                                          \
            }                                                                       \
        else if (a) {                                                               \
            int64_t y = c->b0;                                                      \
            if (ats) for (int64_t i = lo; i < hi; i++) o[i] = (uint8_t)(span_tod(a[i]) CMP y); \
            else     for (int64_t i = lo; i < hi; i++) o[i] = (uint8_t)(a[i] CMP y);           \
        } else {                                                                    \
            int64_t x = c->a0;                                                      \
            if (bts) for (int64_t i = lo; i < hi; i++) o[i] = (uint8_t)(x CMP span_tod(b[i])); \
            else     for (int64_t i = lo; i < hi; i++) o[i] = (uint8_t)(x CMP b[i]);           \
        }                                                                           \
    } while (0)
    switch (c->op) {
    case OP_EQ: SPAN_CMP_LOOP(==); break;
    case OP_NE: SPAN_CMP_LOOP(!=); break;
    case OP_LT: SPAN_CMP_LOOP(<);  break;
    case OP_LE: SPAN_CMP_LOOP(<=); break;
    case OP_GT: SPAN_CMP_LOOP(>);  break;
    default:    SPAN_CMP_LOOP(>=); break;
    }
#undef SPAN_CMP_LOOP
}

static bool span_i64_operand(int8_t t) {
    t = span_base(t);
    return t == RAY_TIMESPAN || t == RAY_TIMESTAMP || t == RAY_I64;
}

/* The kernels above for op over a and b (n rows, result type), or NULL when
 * the shape is not theirs. */
static ray_t* span_i64_vec(uint16_t op, ray_t* a, ray_t* b, int64_t n, int8_t type) {
    bool cmp = op >= OP_EQ && op <= OP_GE;
    if (!span_i64_operand(a->type) || !span_i64_operand(b->type)) return NULL;
    if (cmp ? type != RAY_BOOL
            : !((op == OP_ADD || op == OP_SUB) && (type == RAY_TIMESPAN || type == RAY_TIMESTAMP)))
        return NULL;
    bool av = ray_is_vec(a), bv = ray_is_vec(b);
    ray_t* r = ray_vec_new(type, n);
    if (RAY_IS_ERR(r)) return r;
    r->len = n;
    span_i64_ctx_t c = { .op = op, .out = ray_data(r) };
    c.a = av ? ray_data(a) : NULL;
    c.b = bv ? ray_data(b) : NULL;
    bool ats = span_base(a->type) == RAY_TIMESTAMP, bts = span_base(b->type) == RAY_TIMESTAMP;
    if (cmp) {
        c.a_ts = av && ats;
        c.b_ts = bv && bts;
        c.a0 = av ? 0 : ats ? span_tod(a->i64) : a->i64;
        c.b0 = bv ? 0 : bts ? span_tod(b->i64) : b->i64;
    } else {
        c.a0 = av ? 0 : a->i64;
        c.b0 = bv ? 0 : b->i64;
    }
    ray_pool_fn fn = cmp ? span_i64_cmp_fn : span_i64_arith_fn;
    ray_pool_t* pool = ray_pool_get();
    if (ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD)) ray_pool_dispatch(pool, fn, &c, n);
    else fn(&c, 0, 0, n);
    if (ray_interrupted() || (pool && atomic_load_explicit(&pool->cancelled, memory_order_acquire))) {
        ray_release(r);
        return ray_error("cancel", NULL);
    }
    if (atomic_load_explicit(&c.nulls, memory_order_relaxed)) r->attrs |= RAY_ATTR_HAS_NULLS;
    return r;
}

#ifdef DEBUG
/* Rows evaluated cell by cell through span_eval (an atom pair counts one),
 * every thread: the test hook below (#1633). */
static int64_t g_span_cell_rows;
int64_t ray_timespan_test_cell_rows(void) {
    return __atomic_load_n(&g_span_cell_rows, __ATOMIC_RELAXED);
}
#define SPAN_CELL_ROWS(n) __atomic_fetch_add(&g_span_cell_rows, (int64_t)(n), __ATOMIC_RELAXED)
#else
#define SPAN_CELL_ROWS(n) ((void)0)
#endif

ray_t* ray_timespan_binary(uint16_t op, ray_t* a, ray_t* b) {
    if (a->type == RAY_LIST || b->type == RAY_LIST ||
        RAY_IS_PARTED(a->type) || RAY_IS_PARTED(b->type)) {
        ray_binary_fn fn = span_fn(op);
        return fn ? atomic_map_binary(fn, a, b) : ray_error("type", "unsupported duration operation");
    }
    int8_t type = ray_timespan_binary_type(op, a->type, b->type);
    if (type <= 0) return ray_error("type", "duration operation is not defined for %s and %s",
                                   ray_type_name(a->type), ray_type_name(b->type));
    bool av = ray_is_vec(a), bv = ray_is_vec(b);
    if (!av && !bv) { SPAN_CELL_ROWS(1); return span_atom(type, span_eval(op, a, b, type)); }
    if (av && bv && a->len != b->len)
        return ray_error("length", "duration operand lengths must match");
    int64_t n = av ? a->len : b->len;
    if (op == OP_SUB && type == RAY_TIMESPAN && span_base(a->type) == span_base(b->type) &&
        (span_base(a->type) == RAY_TIME || span_base(a->type) == RAY_TIMESTAMP))
        return span_point_vec(op, a, b, n, false, type);
    if (type == RAY_TIME && (op == OP_ADD || op == OP_SUB) && av != bv &&
        (av ? b : a)->type == -RAY_TIMESPAN)
        return span_point_vec(op, a, b, n, true, type);
    ray_t* fast = span_i64_vec(op, a, b, n, type);
    if (fast) return fast;
    SPAN_CELL_ROWS(n);
    ray_t* result = ray_vec_new(type, n);
    if (RAY_IS_ERR(result)) return result;
    result->len = n;
    void* data = ray_data(result);
    bool missing = false;
    ray_pool_t* pool = ray_pool_get();
    for (int64_t i = 0; i < n; i++) {
        if ((i & 65535) == 0 && (ray_interrupted() ||
            (pool && atomic_load_explicit(&pool->cancelled, memory_order_acquire)))) {
            ray_release(result);
            return ray_error("cancel", NULL);
        }
        ray_t left, right;
        if (av) left = span_cell(a, i);
        if (bv) right = span_cell(b, i);
        span_result_t value = span_eval(op, av ? &left : a, bv ? &right : b, type);
        if (type == RAY_F64) ((double*)data)[i] = value.missing ? NULL_F64 : value.f;
        else if (type == RAY_BOOL || type == RAY_U8)
            ((uint8_t*)data)[i] = value.missing ? 0 : (uint8_t)value.i;
        else if (type == RAY_I16)
            ((int16_t*)data)[i] = value.missing ? NULL_I16 : (int16_t)value.i;
        else if (type == RAY_I32 || type == RAY_DATE || type == RAY_TIME)
            ((int32_t*)data)[i] = value.missing ? NULL_I32 : (int32_t)value.i;
        else ((int64_t*)data)[i] = value.missing ? NULL_I64 : value.i;
        missing |= ray_raw_is_null(type, 0, data, i);
    }
    if (missing) result->attrs |= RAY_ATTR_HAS_NULLS;
    return result;
}

ray_t* ray_timespan_xbar(ray_t* values, ray_t* width) {
    return ray_timespan_binary(SPAN_BUCKET, values, width);
}
