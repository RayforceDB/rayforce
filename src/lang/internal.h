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

/**   Shared helpers for eval.c split — included by arith.c, cmp.c, agg.c, etc.
 *   Small hot-path helpers are static inline; larger functions that remain in
 *   eval.c are declared extern.
 */

#ifndef RAY_LANG_INTERNAL_H
#define RAY_LANG_INTERNAL_H

#include "lang/eval.h"
#include "lang/format.h"
#include "core/types.h"
#include "mem/heap.h"
#include "table/sym.h"
#include "table/domain.h"   /* ray_sym_domain_runtime_id, ray_sym_domain_find_one */
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ══════════════════════════════════════════
 * Atom constructors
 * ══════════════════════════════════════════ */

static inline ray_t* make_i64(int64_t v) {
    ray_t* obj = ray_alloc(0);
    if (!obj) return ray_error("oom", NULL);
    obj->type = -RAY_I64;
    obj->i64 = v;
    return obj;
}

static inline ray_t* make_f64(double v) {
    ray_t* obj = ray_alloc(0);
    if (!obj) return ray_error("oom", NULL);
    obj->type = -RAY_F64;
    /* Single-null float model: any non-finite F64 result (NaN OR ±Inf)
     * canonicalizes to NULL_F64 at produce time — Inf is not a value.
     * make_f64 is the atom-construction choke for all scalar/atom math
     * (arith.c add/sub/mul/div/mod/sqrt/log/exp/pow/neg/abs/round/...),
     * so canonicalizing here covers every atom produce site.  Known-finite
     * callers (int→f64 cast) are unaffected: a finite value stays finite. */
    obj->f64 = __builtin_isfinite(v) ? v : NULL_F64;
    return obj;
}

static inline ray_t* make_i16(int16_t v) {
    return ray_i16(v);
}

static inline ray_t* make_i32(int32_t v) {
    return ray_i32(v);
}

static inline ray_t* make_u8(uint8_t v) {
    return ray_u8(v);
}

static inline ray_t* make_bool(uint8_t v) {
    ray_t* obj = ray_alloc(0);
    if (!obj) return ray_error("oom", NULL);
    obj->type = -RAY_BOOL;
    obj->b8 = v;
    return obj;
}

/* ══════════════════════════════════════════
 * Type checks and numeric extraction
 * ══════════════════════════════════════════ */

/* Helpers to extract numeric value as double */
static inline int is_numeric(ray_t* x) {
    return x->type == -RAY_I64 || x->type == -RAY_F64 ||
           x->type == -RAY_F32 ||
           x->type == -RAY_I16 || x->type == -RAY_I32 ||
           x->type == -RAY_U8  || x->type == -RAY_BOOL;
}

/* The class of a null of type tag `t` (either sign): two nulls are equal
 * when their classes are, as two values are — the same type, or any two
 * numerics (is_numeric: 1 equals 1i, so 0Nl equals 0Ni).  A symbol null,
 * the empty string, a temporal null and the untyped null each stand
 * apart.  atom_eq and the membership hash set both ask this. */
static inline int8_t ray_null_class(int8_t t) {
    if (t < 0) t = (int8_t)-t;
    switch (t) {
    case RAY_I64: case RAY_I32: case RAY_I16: case RAY_U8: case RAY_BOOL:
    case RAY_F64: case RAY_F32: case RAY_TIMESPAN:
        return RAY_I64;
    default:
        return t;
    }
}

/* Check if an atom is a temporal type */
static inline int is_temporal(ray_t* x) {
    return x->type == -RAY_DATE || x->type == -RAY_TIME || x->type == -RAY_TIMESTAMP;
}

/* Convert temporal atom to nanoseconds for cross-temporal comparison.
 * DATE = days since epoch -> ns, TIME = ms since midnight -> ns, TIMESTAMP = ns */
static inline int64_t temporal_as_ns(ray_t* x) {
    if (x->type == -RAY_TIMESTAMP) return x->i64;
    int64_t unit = x->type == -RAY_DATE ? 86400000000000LL
                 : x->type == -RAY_TIME ? 1000000LL : 0;
    if (!unit) return 0;
    /* Saturating: a date outside the TIMESTAMP range still orders past
     * every timestamp, instead of overflowing. */
    int64_t ns;
    if (__builtin_mul_overflow((int64_t)x->i32, unit, &ns))
        return x->i32 < 0 ? INT64_MIN + 1 : INT64_MAX;
    return ns;
}

/* A DATE moved by a duration, as a TIMESTAMP (#1995): days * a day of
 * nanoseconds, plus or minus ns (or ns minus the date when date_neg), counted
 * exactly.  A result outside the TIMESTAMP range is the null: both ends of
 * the range are values, and the null's own bit pattern is never one.  The
 * day product fits an int64 for every date within the range; past it (a
 * duration may still bring the sum back) the sum is counted in 128 bits.
 * A product that fits and a sum that overflows is outside the range. */
__attribute__((noinline, cold))
static int64_t date_shift_ns_wide(int64_t days, bool date_neg, int64_t ns, bool ns_neg) {
    __int128 d = (__int128)days * 86400000000000LL, v;
    v = (date_neg ? -d : d) + (ns_neg ? -(__int128)ns : (__int128)ns);
    return v > INT64_MAX || v <= INT64_MIN ? NULL_I64 : (int64_t)v;
}
static inline int64_t date_shift_ns(int64_t days, bool date_neg, int64_t ns, bool ns_neg) {
    int64_t d, v;
    if (RAY_UNLIKELY(__builtin_mul_overflow(days, INT64_C(86400000000000), &d)))
        return date_shift_ns_wide(days, date_neg, ns, ns_neg);
    bool over = date_neg ? __builtin_sub_overflow(ns, d, &v)
              : ns_neg  ? __builtin_sub_overflow(d, ns, &v)
                        : __builtin_add_overflow(d, ns, &v);
    return over || v == NULL_I64 ? NULL_I64 : v;
}

/* Extract integer value from any integer atom as int64_t */
static inline int64_t as_i64(ray_t* x) {
    if (x->type == -RAY_I64)  return x->i64;
    if (x->type == -RAY_I32)  return (int64_t)x->i32;
    if (x->type == -RAY_I16)  return (int64_t)x->i16;
    if (x->type == -RAY_U8)   return (int64_t)x->u8;
    return x->i64; /* fallback */
}

/* A key or count argument a builtin reads as a position: an integer atom of
 * a type as_i64 reads as its value (I64, I32, I16, U8), and for a vector of
 * keys a vector of one of those types.  A float is not one (as_i64 reads its
 * bits), nor a boolean; at (#1785) and drop take keys by this rule. */
static inline bool ray_int_key_type(int8_t t) {
    switch (t) {
    case RAY_I64: case RAY_I32: case RAY_I16: case RAY_U8: return true;
    default: return false;
    }
}
/* Is `x` an integer-count atom holding its type's null (0N of I64, I32 or
 * I16)?  U8 and BOOL have no null.  A count or index builtin reads it the
 * same whatever the integer width, so a typed null must raise what 0N
 * raises, not be read as a huge negative magnitude (#take-null). */
static inline bool ray_count_atom_null(ray_t* x) {
    switch (x->type) {
    case -RAY_I64: case -RAY_I32: case -RAY_I16: return RAY_ATOM_IS_NULL(x);
    default: return false;
    }
}
static inline bool ray_int_key(ray_t* k) {
    switch (k->type) {
    case -RAY_I64: case -RAY_I32: case -RAY_I16: case -RAY_U8: return true;
    default: return false;
    }
}

static inline double as_f64(ray_t* x) {
    if (x->type == -RAY_F64) return x->f64;
    if (x->type == -RAY_F32) return (double)((float)x->f64);
    if (x->type == -RAY_I64) return (double)x->i64;
    if (x->type == -RAY_I32) return (double)x->i32;
    if (x->type == -RAY_I16) return (double)x->i16;
    if (x->type == -RAY_U8)  return (double)x->u8;
    if (x->type == -RAY_STR && ray_str_len(x) == 1) return (double)(unsigned char)x->sdata[0];
    if (x->type == -RAY_BOOL) return (double)x->b8;
    if (x->type == -RAY_DATE || x->type == -RAY_TIME) return (double)x->i32;
    if (x->type == -RAY_TIMESTAMP) return (double)x->i64;
    return (double)x->i64;
}

static inline int is_float_op(ray_t* a, ray_t* b) {
    return a->type == -RAY_F64 || b->type == -RAY_F64 ||
           a->type == -RAY_F32 || b->type == -RAY_F32;
}

static inline int both_f32_atoms(ray_t* a, ray_t* b) {
    return a->type == -RAY_F32 && b->type == -RAY_F32;
}

/* ══════════════════════════════════════════
 * Null/type helpers
 * ══════════════════════════════════════════ */

/* RAY_ATOM_IS_NULL and ray_typed_null are in rayforce.h */

/* The atom type (negative) of + - * div % over two numeric atoms: the
 * promotion table (ray_arith_type, core/types.h).  -RAY_I64 when either is
 * not numeric. */
static inline int8_t arith_atom_type(ray_t* a, ray_t* b) {
    int8_t t = ray_arith_type((int8_t)-a->type, (int8_t)-b->type);
    return t ? (int8_t)-t : -RAY_I64;
}

/* Return a typed null for the promoted result type of two operands */
static inline ray_t* null_for_promoted(ray_t* a, ray_t* b) {
    return ray_typed_null(arith_atom_type(a, b));
}

/* Create a result atom of the given type from an int64_t value */
static inline ray_t* make_typed_int(int8_t atom_type, int64_t val) {
    switch (atom_type) {
    case -RAY_I16: return make_i16((int16_t)val);
    case -RAY_I32: return make_i32((int32_t)val);
    case -RAY_U8:  return make_u8((uint8_t)val);
    default:       return make_i64(val);
    }
}

/* ══════════════════════════════════════════
 * Type name helper
 * ══════════════════════════════════════════ */

/* Removed: type_sym_name() — use ray_type_name() directly.
 * Lowercase for atoms (negative type), uppercase for vectors (positive). */

/* ══════════════════════════════════════════
 * Truthiness
 * ══════════════════════════════════════════ */

/* Logical -- coerce to truthiness (0/nil/false = falsy, else truthy).
 * Null forms (RAY_NULL singleton and typed null atoms) are falsy, and so is
 * a zero of any numeric or temporal type: only I64 and F64 zeros used to
 * be, so `(if (as 'i32 0) 1 2)` took the then-branch. */
static inline int is_truthy(ray_t* x) {
    if (RAY_IS_NULL(x) || RAY_ATOM_IS_NULL(x)) return 0;
    switch (x->type) {
    case -RAY_BOOL: return x->b8 != 0;
    case -RAY_U8:   return x->u8 != 0;
    case -RAY_I16:  return x->i16 != 0;
    case -RAY_I32:  return x->i32 != 0;
    case -RAY_I64: case -RAY_DATE: case -RAY_TIME: case -RAY_TIMESTAMP:
    case -RAY_TIMESPAN:
        return x->i64 != 0;
    case -RAY_F32: case -RAY_F64:   /* F32 atoms are stored widened */
        return x->f64 != 0.0 && x->f64 == x->f64;
    default:
        return 1; /* non-null objects are truthy */
    }
}

/* ══════════════════════════════════════════
 * Collection helpers
 * ══════════════════════════════════════════ */

static inline int is_list(ray_t* x) {
    return x && !RAY_IS_ERR(x) && x->type == RAY_LIST;
}

/* Check if x is a collection: boxed list OR typed vector */
static inline int is_collection(ray_t* x) {
    return x && !RAY_IS_ERR(x) && (x->type == RAY_LIST || ray_is_vec(x));
}

/* A SYM id taken from `col`'s cells, re-expressed in the RUNTIME domain
 * (sym-domain Phase 2).  SYM atoms are runtime-domain by design, so any
 * cell id flowing into an atom must be translated.  Fast path: a
 * runtime-domain column's ids ARE runtime ids — raw copy (exact no-op
 * while every domain is the runtime singleton).
 *
 * FILE-domain path: the per-domain runtime-id LUT when it is built, else
 * the cell's one string interned (ray_sym_domain_runtime_id), so a cell of
 * a large vocabulary does not intern the vocabulary.  Any thread may
 * intern (#2630); kernels that translate inside parallel workers still
 * warm the LUT in their sequential setup (join and window setup do; see
 * ray_sym_domain_runtime_lut in table/domain.h). */
static inline int64_t sym_id_runtime(ray_t* col, int64_t id) {
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(col);
    if (dom == ray_sym_runtime_domain()) return id;
    return ray_sym_domain_runtime_id(dom, id);
}

static inline int64_t sym_cell_runtime_id(ray_t* v, int64_t i) {
    return sym_id_runtime(v, ray_read_sym(ray_data(v), i, v->type, v->attrs));
}

/* The vec whose domain represents `col`'s SYM cell-id space: the col
 * itself, its first SYM segment (PARTED — all partitions resolve over
 * the root symfile's domain), or the MAPCOMMON keys vec.  NULL when
 * `col` carries no SYM cells.  (Moved here from query.c for the Task-4
 * group sweep — group key outputs adopt via this same representative.) */
static inline ray_t* sym_domain_rep(ray_t* col) {
    if (!col) return NULL;
    if (col->type == RAY_SYM) return col;
    if (RAY_IS_PARTED(col->type) &&
        RAY_PARTED_BASETYPE(col->type) == RAY_SYM) {
        ray_t** segs = (ray_t**)ray_data(col);
        for (int64_t i = 0; i < col->len; i++)
            if (segs[i] && segs[i]->type == RAY_SYM) return segs[i];
        return NULL;
    }
    if (col->type == RAY_MAPCOMMON) {
        ray_t** ptrs = (ray_t**)ray_data(col);
        return (ptrs[0] && ptrs[0]->type == RAY_SYM) ? ptrs[0] : NULL;
    }
    return NULL;
}

/* Extract the i-th element of a collection as a ray_t* atom.
 * For boxed lists, returns the stored pointer (no alloc).
 * For typed vectors, allocates a new atom.  Caller must release
 * atoms obtained from typed vectors (allocated == 1). */
static inline ray_t* collection_elem(ray_t* coll, int64_t i, int *allocated) {
    if (coll->type == RAY_LIST) {
        *allocated = 0;
        return ((ray_t**)ray_data(coll))[i];
    }
    *allocated = 1;
    if (ray_vec_is_null(coll, i))
        return ray_typed_null(-coll->type);
    void* d = ray_data(coll);
    switch (coll->type) {
        case RAY_I64:       return ray_i64(((int64_t*)d)[i]);
        case RAY_F32:       return ray_f32(((float*)d)[i]);
        case RAY_F64:       return ray_f64(((double*)d)[i]);
        case RAY_I32:       return ray_i32(((int32_t*)d)[i]);
        case RAY_I16:       return ray_i16(((int16_t*)d)[i]);
        case RAY_BOOL:      return ray_bool(((bool*)d)[i]);
        /* Atom rule (Task-3 review): the cell id is a position in the
         * COLUMN's domain; the atom must carry the runtime id. */
        case RAY_SYM:       return ray_sym(sym_cell_runtime_id(coll, i));
        case RAY_U8:        return ray_u8(((uint8_t*)d)[i]);
        case RAY_DATE:      return ray_date((int64_t)((int32_t*)d)[i]);
        case RAY_TIME:      return ray_time((int64_t)((int32_t*)d)[i]);
        case RAY_TIMESPAN: return ray_timespan(((int64_t*)d)[i]);
        case RAY_TIMESTAMP: return ray_timestamp(((int64_t*)d)[i]);
        case RAY_GUID: {
            const uint8_t* gd = ((uint8_t*)d) + i * 16;
            return ray_guid(gd);
        }
        /* RAY_CHAR removed -- char vectors no longer exist */
        case RAY_STR: {
            size_t slen = 0;
            const char* sp = ray_str_vec_get(coll, i, &slen);
            return ray_str(sp ? sp : "", sp ? slen : 0);
        }
        default:            *allocated = 0; return ray_error("type", "element: a %s value has no elements", ray_type_name(coll->type));
    }
}

/* Extract a value from an atom for storage, handling cross-type casting.
 * Returns the value as int64_t (for integer/temporal types). */
static inline int64_t elem_as_i64(ray_t* elem) {
    if (elem->type == -RAY_I64 || elem->type == -RAY_TIMESTAMP ||
        elem->type == -RAY_DATE || elem->type == -RAY_TIME ||
        elem->type == -RAY_SYM) return elem->i64;
    if (elem->type == -RAY_BOOL) return (int64_t)(elem->b8 != 0);
    if (elem->type == -RAY_I32)  return (int64_t)elem->i32;
    if (elem->type == -RAY_I16)  return (int64_t)elem->i16;
    if (elem->type == -RAY_U8)   return (int64_t)elem->u8;
    if (elem->type == -RAY_F64)  return (int64_t)elem->f64;
    if (elem->type == -RAY_F32)  return (int64_t)((float)elem->f64);
    return elem->i64;
}

/* A private name (table/sym.h) the global lookup answers with the first
 * builtin, bound nowhere: an aggregate head the query planner writes where
 * no name a program can spell may be written (#2718).  No string names it,
 * so no program can read, bind, shadow or list it, and no listing, count
 * or snapshot of the globals holds it.  Its slot (RAY_FIRST_HEAD_SLOT) is
 * far past the query planner's hidden names (QH_* kinds), as query.c
 * asserts. */
#define RAY_FIRST_HEAD_SLOT ((int64_t)64 << 24)
#define RAY_FIRST_HEAD_ID (ray_sym_private(RAY_FIRST_HEAD_SLOT))
void ray_env_set_first_head(ray_t* fn);

/* Store a scalar result into a typed vector at position i.
 * Returns 0 on success, -1 if the element type doesn't match. */
static inline int store_typed_elem(ray_t* vec, int64_t i, ray_t* elem) {
    if (RAY_ATOM_IS_NULL(elem)) {
        /* Payload carries the width-correct sentinel. */
        switch (vec->type) {
            case RAY_F64:
                ((double*)ray_data(vec))[i] = NULL_F64; break;
            case RAY_F32:
                ((float*)ray_data(vec))[i] = NULL_F32; break;
            case RAY_I64: case RAY_TIMESTAMP:
                ((int64_t*)ray_data(vec))[i] = NULL_I64; break;
            case RAY_I32: case RAY_DATE: case RAY_TIME:
                ((int32_t*)ray_data(vec))[i] = NULL_I32; break;
            case RAY_I16:
                ((int16_t*)ray_data(vec))[i] = NULL_I16; break;
            default: {
                /* A SYM cell is 1, 2, 4 or 8 bytes by the vector's width;
                 * ray_elem_size(SYM) is the 8 of the widest, which cleared
                 * the next cells of a narrow column and wrote past its end. */
                int esz = vec->type == RAY_SYM ? ray_sym_elem_size(vec->type, vec->attrs)
                                               : ray_elem_size(vec->type);
                memset((char*)ray_data(vec) + i * esz, 0, esz);
                break;
            }
        }
        ray_vec_set_null(vec, i, true);
        return 0;
    }
    switch (vec->type) {
        case RAY_I64:       ((int64_t*)ray_data(vec))[i]  = elem_as_i64(elem); return 0;
        case RAY_F64:       ((double*)ray_data(vec))[i]    = (elem->type == -RAY_F64 || elem->type == -RAY_F32) ? elem->f64 : (double)elem_as_i64(elem); return 0;
        case RAY_F32:       ((float*)ray_data(vec))[i]     = (elem->type == -RAY_F32) ? (float)elem->f64 : (float)((elem->type == -RAY_F64) ? elem->f64 : (double)elem_as_i64(elem)); return 0;
        case RAY_I32:       ((int32_t*)ray_data(vec))[i]   = (int32_t)elem_as_i64(elem); return 0;
        case RAY_I16:       ((int16_t*)ray_data(vec))[i]   = (int16_t)elem_as_i64(elem); return 0;
        case RAY_BOOL:      ((bool*)ray_data(vec))[i]      = elem->b8;  return 0;
        case RAY_U8:        ((uint8_t*)ray_data(vec))[i]   = (uint8_t)elem_as_i64(elem); return 0;
        case RAY_DATE:      ((int32_t*)ray_data(vec))[i]   = (int32_t)elem_as_i64(elem); return 0;
        case RAY_TIME:      ((int32_t*)ray_data(vec))[i]   = (int32_t)elem_as_i64(elem); return 0;
        case RAY_TIMESPAN: ((int64_t*)ray_data(vec))[i]   = elem_as_i64(elem); return 0;
        case RAY_TIMESTAMP: ((int64_t*)ray_data(vec))[i]   = elem_as_i64(elem); return 0;
        /* SYM atoms are runtime-domain by design.  Runtime-domain target:
         * the id is written raw, if it fits the vec's width.  FILE-domain target
         * (a loaded column mutated in place, e.g. alter's set path):
         * reverse-lookup the atom's string in the vec's domain.  Absent
         * symbol → -1: this in-memory write cannot be represented in the
         * file vocabulary at the vec's width — per the spec's mutation
         * boundary the producer should have re-expressed the vec to the
         * runtime domain first (dict upsert does); callers treat -1 like
         * any other type mismatch (fall back to a list or skip).  We
         * deliberately do NOT intern into the shared domain here: growing
         * a persistent vocabulary as a side effect of a transient cell
         * write — and silently truncating positions wider than the vec —
         * are both worse failure modes than declining. */
        case RAY_SYM: {
            uint64_t v = (uint64_t)elem->i64;
            struct ray_sym_domain_s* dom = ray_sym_vec_domain(vec);
            if (dom != ray_sym_runtime_domain()) {
                ray_t* s = ray_sym_str(elem->i64);
                if (!s) return -1;
                int64_t pos = ray_sym_domain_find_one(dom, ray_str_ptr(s),
                                                      ray_str_len(s));
                if (pos < 0) return -1;
                v = (uint64_t)pos;
            }
            /* a symbol past a narrow vector's width: declined, as above */
            if (!ray_sym_fits(vec->attrs, (int64_t)v)) return -1;
            ray_write_sym(ray_data(vec), i, v, vec->type, vec->attrs);
            return 0;
        }
        case RAY_GUID:      if (elem->obj) memcpy(((uint8_t*)ray_data(vec)) + i * 16, ray_data(elem->obj), 16); return 0;
        default: return -1;
    }
}

/* ══════════════════════════════════════════
 * Extern forward declarations — larger functions that stay in eval.c
 * ══════════════════════════════════════════ */

ray_t* atomic_map_binary_op(ray_binary_fn fn, uint16_t dag_opcode, ray_t* left, ray_t* right);
bool    ray_map_memo_active(void);
ray_t*  atomic_map_binary_op_memo_run(ray_binary_fn fn, uint16_t dag_opcode, ray_t* left, ray_t* right);
/* Vectors the typed temporal +/- integer pass answered (eval.c, #1302):
 * a test counter, as ray_narrow_sum_routes. */
extern _Atomic(uint64_t) ray_tempint_routes;
extern _Atomic(uint64_t) ray_tempms_routes;
ray_t* ray_date_time_arith(uint16_t opcode, ray_t* left, ray_t* right);
ray_t* atomic_map_unary(ray_unary_fn fn, ray_t* arg);
/* Whether x nests lists and dicts more than `limit` levels deep, measured
 * without recursion (a table, a vector or an atom is one level).  For a
 * walk that recurses per level and has no error path of its own: its
 * caller refuses an input deeper than the walk is known to handle. */
bool   ray_nests_deeper_than(ray_t* x, int64_t limit);
ray_t* to_boxed_list(ray_t* x);
ray_t* unbox_vec_arg(ray_t* x, ray_t** _bx);
ray_t* call_lambda(ray_t* lambda, ray_t** call_args, int64_t argc);
ray_t* call_fn1(ray_t* fn, ray_t* arg);
/* Whether a call of `fn` is refused in this session: a restricted client
 * calling a builtin marked RAY_FN_RESTRICTED. */
bool   ray_fn_refused(ray_t* fn);
void   ray_lambda_ready(ray_t* lambda);
ray_t* ray_try_handle(ray_t* handler, ray_t* err_val);
/* What a `try` handler receives for the error object `err` (borrowed): the
 * {code msg} dict, with `remote` when it came from a server; null when it
 * cannot be built.  The callback of `.ipc.send.cb` gets an error so. */
ray_t* ray_error_value(ray_t* err);
ray_t* call_fn2(ray_t* fn, ray_t* a, ray_t* b);
ray_t* ray_check_value_callback(ray_t* fn);
ray_t* call_fn2_strict(ray_t* fn, ray_t* a, ray_t* b);
ray_t* gather_by_idx(ray_t* vec, int64_t* idx, int64_t n);
ray_t* ray_sort(ray_t** cols, uint8_t* descs, uint8_t* nulls_first,
                uint8_t n_cols, int64_t nrows);
int    char_str_cmp(ray_t* a, ray_t* b, int *out);

/* Arithmetic builtins (formerly static in eval.c, now in arith.c) */
ray_t* ray_round_fn(ray_t* x);
ray_t* ray_floor_fn(ray_t* x);
ray_t* ray_ceil_fn(ray_t* x);
ray_t* ray_abs_fn(ray_t* x);
ray_t* ray_sqrt_fn(ray_t* x);
ray_t* ray_log_fn(ray_t* x);
ray_t* ray_exp_fn(ray_t* x);
ray_t* ray_sin_fn(ray_t* x);
ray_t* ray_asin_fn(ray_t* x);
ray_t* ray_cos_fn(ray_t* x);
ray_t* ray_acos_fn(ray_t* x);
ray_t* ray_tan_fn(ray_t* x);
ray_t* ray_atan_fn(ray_t* x);
ray_t* ray_reciprocal_fn(ray_t* x);
ray_t* ray_signum_fn(ray_t* x);
ray_t* ray_pow_fn(ray_t* x, ray_t* y);
ray_t* ray_top_fn(ray_t* v, ray_t* n_obj);
ray_t* ray_bot_fn(ray_t* v, ray_t* n_obj);
/* Partial-sort first K largest (desc=1) / smallest (desc=0) elements of a
 * numeric vector; returns a NEW typed vec of v's type with min(K, len) elems,
 * ordered. Defined in src/ops/sort.c; reused by top_n/bot_n accumulators. */
ray_t* topk_take_vec(ray_t* v, int64_t k, uint8_t desc);
ray_t* ray_pearson_corr_fn(ray_t* x, ray_t* y);
ray_t* ray_cov_fn(ray_t* x, ray_t* y);
ray_t* ray_scov_fn(ray_t* x, ray_t* y);
ray_t* ray_wsum_fn(ray_t* x, ray_t* y);
ray_t* ray_wavg_fn(ray_t* x, ray_t* y);
ray_t* ray_min2_fn(ray_t* a, ray_t* b);
ray_t* ray_max2_fn(ray_t* a, ray_t* b);
/* (min a b) / (max a b) of a TIMESPAN and a number (atoms or vectors):
 * answered by ray_timespan_binary as a TIMESPAN. */
bool ray_minmax_span_number(ray_t* a, ray_t* b);

/* In-place median (quickselect).  Caller owns the buffer; we permute
 * elements.  Returns NaN if n <= 0.  Used by aggr_med_per_group_buf in
 * query.c for the fast per-group median path. */
double ray_median_dbl_inplace(double* a, int64_t n);
double ray_nth_dbl_inplace(double* a, int64_t n, int64_t k);
double ray_quantile_dbl_inplace(double* a, int64_t n, double q);
ray_t* ray_mode_per_group_buf(ray_t* src,
                              const int64_t* idx_buf,
                              const int64_t* offsets,
                              const int64_t* grp_cnt,
                              int64_t n_groups);
ray_t* ray_quantile_per_group_buf(ray_t* src,
                                  const int64_t* idx_buf,
                                  const int64_t* offsets,
                                  const int64_t* grp_cnt,
                                  int64_t n_groups,
                                  double q);

/* Collection helpers (formerly static in eval.c, now in collection.c) */
int    atom_eq(ray_t* a, ray_t* b);
/* Hash consistent with atom_eq for hash sets over key cells (collection.c).
 * Pass spans = ray_key_spans() over every cell the set will compare. */
#define RAY_KEY_SPAN_ATOM 1
#define RAY_KEY_SPAN_VEC  2
/* Not a span bit: the key set holds no float atom and no TIMESPAN
 * (ray_key_float_free), so atom_eq meets integer atoms exactly and they
 * hash by their integer value, not their double (#1333). */
#define RAY_KEY_EXACT_INT 4
uint64_t ray_key_hash(ray_t* x, int spans);
bool ray_key_float_free(ray_t* x);
int      ray_key_spans(ray_t* x);
ray_t* list_to_typed_vec(ray_t* list, int8_t orig_vec_type);

/* Collection builtins (formerly static in eval.c, now in collection.c) */
ray_t* ray_map_fn(ray_t** args, int64_t n);
ray_t* ray_pmap_fn(ray_t** args, int64_t n);
ray_t* ray_fold_fn(ray_t** args, int64_t n);
ray_t* ray_scan_fn(ray_t** args, int64_t n);
ray_t* ray_prior_fn(ray_t** args, int64_t n);
ray_t* ray_filter_fn(ray_t* vec, ray_t* mask);
ray_t* ray_apply_fn(ray_t** args, int64_t n);
ray_t* ray_distinct_fn(ray_t* x);
ray_t* ray_in_fn(ray_t* val, ray_t* vec);
ray_t* ray_except_fn(ray_t* vec1, ray_t* vec2);
ray_t* ray_union_fn(ray_t* vec1, ray_t* vec2);
ray_t* ray_sect_fn(ray_t* vec1, ray_t* vec2);
ray_t* ray_take_fn(ray_t* vec, ray_t* n_obj);
ray_t* ray_drop_fn(ray_t* vec, ray_t* n_obj);
ray_t* ray_rotate_fn(ray_t* vec, ray_t* n_obj);
ray_t* ray_cut_fn(ray_t* vec, ray_t* idxs);
ray_t* ray_cross_fn(ray_t* a, ray_t* b);
ray_t* ray_at_fn(ray_t* vec, ray_t* idx);
ray_t* ray_find_fn(ray_t* vec, ray_t* val);
ray_t* ray_fill_fn(ray_t* replacement, ray_t* value);
ray_t* ray_til_fn(ray_t* x);
ray_t* ray_reverse_fn(ray_t* x);
ray_t* ray_lag_fn(ray_t** args, int64_t n);
ray_t* ray_lead_fn(ray_t** args, int64_t n);
ray_t* ray_shift_rows_arg(ray_t* c, const char* who, int64_t* out);
ray_t* ray_deltas_fn(ray_t* x);
ray_t* ray_ratios_fn(ray_t* x);
ray_t* ray_fills_fn(ray_t* x);
ray_t* ray_sums_fn(ray_t* x);
ray_t* ray_avgs_fn(ray_t* x);
ray_t* ray_mins_fn(ray_t* x);
ray_t* ray_maxs_fn(ray_t* x);
ray_t* ray_prds_fn(ray_t* x);
ray_t* ray_differ_fn(ray_t* x);
ray_t* ray_msum_fn(ray_t* n, ray_t* x);
ray_t* ray_mavg_fn(ray_t* n, ray_t* x);
ray_t* ray_mmin_fn(ray_t* n, ray_t* x);
ray_t* ray_mmax_fn(ray_t* n, ray_t* x);
ray_t* ray_mcount_fn(ray_t* n, ray_t* x);
ray_t* ray_mvar_fn(ray_t* n, ray_t* x);
ray_t* ray_mdev_fn(ray_t* n, ray_t* x);
ray_t* ray_rand_fn(ray_t* a, ray_t* b);
ray_t* ray_bin_fn(ray_t* sorted, ray_t* val);
ray_t* ray_binr_fn(ray_t* sorted, ray_t* val);
ray_t* ray_map_left_fn(ray_t** args, int64_t n);
ray_t* ray_map_right_fn(ray_t** args, int64_t n);
ray_t* ray_fold_left_fn(ray_t** args, int64_t n);
ray_t* ray_fold_while_fn(ray_t** args, int64_t n);
ray_t* ray_converge_fn(ray_t** args, int64_t n);
ray_t* ray_fold_right_fn(ray_t** args, int64_t n);
ray_t* ray_scan_left_fn(ray_t** args, int64_t n);
ray_t* ray_scan_right_fn(ray_t** args, int64_t n);
ray_t* ray_enlist_fn(ray_t** args, int64_t n);
uint64_t ray_atom_hash(ray_t* x);

/* String builtins (formerly static in eval.c, now in str_builtin.c) */
ray_t* ray_split_fn(ray_t* str, ray_t* delim);
ray_t* ray_strlen_fn(ray_t* x);
ray_t* ray_like_fn(ray_t* x, ray_t* pattern);
/* ilike over values (ops/string.c): query-only, bound by no global name;
 * a query's evaluator reaches it through ray_env_bind_query_only. */
ray_t* ray_ilike_fn(ray_t* input, ray_t* pattern);
ray_t* ray_str_find_fn(ray_t* hay, ray_t* needle);
ray_t* ray_str_join_fn(ray_t* items, ray_t* delim);
ray_t* ray_upper_fn(ray_t* x);
ray_t* ray_lower_fn(ray_t* x);
ray_t* ray_trim_fn(ray_t* x);
ray_t* ray_substr_fn(ray_t** args, int64_t n);
ray_t* ray_replace_fn(ray_t** args, int64_t n);
ray_t* ray_sym_name_fn(ray_t* x);

/* Table builtins (formerly static in eval.c, now in table_builtin.c) */
uint16_t pivot_fn_to_agg_op(ray_t* fn);
ray_t* ray_pivot_fn(ray_t** args, int64_t n);
ray_t* ray_modify_fn(ray_t** args, int64_t n);
ray_t* ray_alter_fn(ray_t** args, int64_t n);
/* insert or alter: a quoted target resolves to the binding visible at the
 * call, so a call compiled with one as its head must have the caller's
 * locals in scope. */
bool ray_fn_is_local_mutator(const ray_t* fn);
ray_t* ray_del_fn(ray_t** args, int64_t n);
ray_t* ray_row_fn(ray_t* tbl, ray_t* idx);
ray_t* ray_union_all_fn(ray_t* t1, ray_t* t2);
ray_t* ray_table_distinct_fn(ray_t* tbl);
ray_t* ray_cols_fn(ray_t* tbl);
ray_t* ray_xcol_fn(ray_t* tbl, ray_t* names);
ray_t* ray_hconcat_fn(ray_t* a, ray_t* b);
ray_t* ray_xcols_fn(ray_t* tbl, ray_t* cols);
ray_t* ray_xkey_fn(ray_t* tbl, ray_t* keys);
ray_t* ray_xgroup_fn(ray_t* tbl, ray_t* keys);
ray_t* ray_fkeys_fn(ray_t* tbl);
ray_t* ray_unify_fn(ray_t* a, ray_t* b);

/* Concat (formerly static in eval.c, now extern for table_builtin.c) */
ray_t* ray_concat_fn(ray_t* a, ray_t* b);

/* Temporal builtins (formerly static in eval.c, now in temporal.c) */
ray_t* ray_date_fn(ray_t* arg);
ray_t* ray_time_fn(ray_t* arg);
ray_t* ray_time_utc_fn(ray_t** args, int64_t n);
ray_t* ray_time_local_fn(ray_t** args, int64_t n);

/* Sort builtins (formerly static in eval.c, now in sort.c) */
ray_t* ray_asc_fn(ray_t* x);
ray_t* ray_desc_fn(ray_t* x);
ray_t* ray_iasc_fn(ray_t* x);
ray_t* ray_idesc_fn(ray_t* x);
ray_t* ray_rank_fn(ray_t* x);
ray_t* sort_table_by_keys(ray_t* tbl, ray_t* keys, uint8_t descending);
ray_t* ray_xasc_fn(ray_t* tbl, ray_t* keys);
ray_t* ray_xdesc_fn(ray_t* tbl, ray_t* keys);
ray_t* ray_xrank_fn(ray_t* n_obj, ray_t* vec);

/* Datalog builtins (formerly static in eval.c, now in datalog_builtin.c) */
ray_t* ray_datoms_fn(ray_t** args, int64_t n);
ray_t* ray_assert_fact_fn(ray_t** args, int64_t n);
ray_t* ray_retract_fact_fn(ray_t** args, int64_t n);
ray_t* ray_scan_eav_fn(ray_t** args, int64_t n);
ray_t* ray_pull_fn(ray_t** args, int64_t n);
ray_t* ray_rule_fn(ray_t** args, int64_t n);
ray_t* ray_query_fn(ray_t** args, int64_t n);
ray_t* ray_dl_program_fn(ray_t** args, int64_t n);
ray_t* ray_dl_add_edb_fn(ray_t** args, int64_t n);
ray_t* ray_dl_stratify_fn(ray_t* x);
ray_t* ray_dl_eval_fn(ray_t* x);
ray_t* ray_dl_query_fn(ray_t* prog_obj, ray_t* pred_obj);
ray_t* ray_dl_provenance_fn(ray_t* prog_obj, ray_t* pred_obj);
ray_t* ray_dl_free_fn(ray_t* x);
void   ray_dl_reset_rules(void);

/* System builtins (formerly static in eval.c, now in system.c) */
ray_t* ray_eval_builtin_fn(ray_t* x);
ray_t* ray_parse_builtin_fn(ray_t* x);
ray_t* ray_print_fn(ray_t** args, int64_t n);
ray_t* ray_meta_fn(ray_t* x);
ray_t* ray_mem_objsize_fn(ray_t* x);
ray_t* ray_mem_ts_fn(ray_t** args, int64_t n);
ray_t* ray_gc_fn(ray_t** args, int64_t n);
/* Ceiling for growing a read that has no size to go on — an endless stream
 * has no EOF to reach, and growing to meet it takes the process down.  A
 * quarter of the heap's remaining anon headroom, and at least 64 MB: at or
 * past the watermark there is none to take a quarter of.  The callers bound
 * the peak of a grow (3 x the buffer) by it, so past the watermark what they
 * read stays within ~32 MB.  0 means "no bound known" — RAM unknown — which
 * callers treat as permissive.  Shared by `read`/`read-bytes` and by
 * .sys.exec's output capture, which face the same problem. */
int64_t ray_unsized_read_budget(void);

ray_t* ray_system_fn(ray_t** args, int64_t n);
/* `.sys.cmd "name args"` — registry-dispatched system commands with
 * shell fallback (see lang/syscmd.h). */
ray_t* ray_syscmd_string_dispatch_fn(ray_t* x);
/* Direct typed entry points sharing the syscmd registry. timeit and
 * env are variadic so they accept the zero-arg toggle/list shape. */
ray_t* ray_sys_listen_fn(ray_t* x);
ray_t* ray_sys_listeners_fn(ray_t** args, int64_t n);
ray_t* ray_sys_timeit_fn(ray_t** args, int64_t n);
ray_t* ray_sys_env_fn(ray_t** args, int64_t n);
/* `.sys.trust` — mark lambdas a restricted (-U) caller may run with the
 * restriction lifted (lang/eval.c). */
ray_t* ray_sys_trust_fn(ray_t* x);
ray_t* ray_getenv_fn(ray_t* x);
/* Filesystem metadata under .fs.* (issue #36).  Lean two: size +
 * directory-list.  Existence/is-file/is-dir reachable via try on
 * either of these, or via the shell fallback in .sys.cmd. */
ray_t* ray_fs_size_fn(ray_t* x);
ray_t* ray_fs_list_fn(ray_t* x);
ray_t* ray_setenv_fn(ray_t* name, ray_t* val);
ray_t* ray_quote_fn(ray_t** args, int64_t n);
ray_t* ray_return_fn(ray_t** args, int64_t n);
ray_t* ray_rc_fn(ray_t* x);
ray_t* ray_diverse_fn(ray_t* x);
ray_t* ray_get_fn(ray_t* dict, ray_t* key);
ray_t* ray_remove_fn(ray_t* dict, ray_t* key);
ray_t* ray_time_mono_fn      (ray_t** args, int64_t n);
ray_t* ray_time_timer_set_fn (ray_t** args, int64_t n);
ray_t* ray_time_timer_del_fn (ray_t*  id);
ray_t* ray_time_sleep_fn     (ray_t*  x);
ray_t* ray_env_fn(ray_t* x);
ray_t* ray_internals_fn(ray_t** args, int64_t n);
ray_t* ray_memstat_fn(ray_t** args, int64_t n);
ray_t* ray_prof_fn(ray_t** args, int64_t n);
ray_t* ray_qlog_fn(ray_t** args, int64_t n);
ray_t* ray_qlog_stats_fn(ray_t** args, int64_t n);
ray_t* ray_qlog_timing_fn(ray_t** args, int64_t n);
ray_t* ray_qlog_refusals_fn(ray_t** args, int64_t n);
ray_t* ray_qlog_enable_fn(ray_t** args, int64_t n);
ray_t* ray_join_par_min_fn(ray_t** args, int64_t n);
ray_t* ray_callprof_fn(ray_t** args, int64_t n);
ray_t* ray_callprof_enable_fn(ray_t** args, int64_t n);
ray_t* ray_callprof_reset_fn(ray_t** args, int64_t n);
ray_t* ray_sysinfo_fn(ray_t** args, int64_t n);
ray_t* ray_sys_args_fn(ray_t** args, int64_t n);
ray_t* ray_ser_fn(ray_t* val);
ray_t* ray_de_fn(ray_t* val);
ray_t* ray_hopen_fn(ray_t** args, int64_t n);
ray_t* ray_hclose_fn(ray_t* x);
ray_t* ray_hsend_fn(ray_t** args, int64_t n);
ray_t* ray_hsend_cb_fn(ray_t** args, int64_t n);
ray_t* ray_hpost_fn(ray_t* handle, ray_t* msg);
ray_t* ray_ipc_handle_fn(ray_t** args, int64_t n);
ray_t* ray_ipc_handles_fn(ray_t** args, int64_t n);
ray_t* ray_ipc_defer_fn(ray_t** args, int64_t n);
ray_t* ray_ipc_reply_fn(ray_t* token, ray_t* val);
ray_t* ray_ipc_reply_err_fn(ray_t* token, ray_t* msg);
ray_t* ray_ipc_deferred_fn(ray_t** args, int64_t n);
ray_t* ray_ipc_auto_journal_eval_fn(ray_t** args, int64_t n);
ray_t* ray_ipc_txlimit_fn(ray_t** args, int64_t n);
ray_t* ray_ipc_transport_fn(ray_t** args, int64_t n);
ray_t* ray_ipc_rxtime_fn(ray_t** args, int64_t n);
ray_t* ray_ipc_hangup_fn(ray_t** args, int64_t n);
ray_t* ray_ipc_arrived_fn(ray_t** args, int64_t n);
ray_t* ray_mc_sub_fn(ray_t** args, int64_t n);
ray_t* ray_mc_unsub_fn(ray_t* topic);
ray_t* ray_mc_pub_fn(ray_t* topic, ray_t* payload);
ray_t* ray_mc_stats_fn(ray_t** args, int64_t n);
ray_t* ray_set_splayed_fn(ray_t** args, int64_t n);
ray_t* ray_append_splayed_fn(ray_t** args, int64_t n);
ray_t* ray_get_splayed_fn(ray_t** args, int64_t n);
ray_t* ray_get_parted_fn(ray_t** args, int64_t n);
ray_t* ray_get_parted_tables_fn(ray_t** args, int64_t n);
ray_t* ray_fill_parted_fn(ray_t** args, int64_t n);
ray_t* ray_append_parted_fn(ray_t** args, int64_t n);
ray_t* ray_guid_fn(ray_t* n_arg);

/* Transaction-log journaling (.log.*) — the -l/-L feature.
 * Implementations live in src/ops/journal.c; the on-disk machinery
 * is src/store/journal.c. */
ray_t* ray_log_open_fn(ray_t** args, int64_t n);
ray_t* ray_log_status_fn(ray_t** args, int64_t n);
ray_t* ray_log_write_fn(ray_t* expr);
ray_t* ray_log_replay_fn(ray_t* path);
ray_t* ray_log_replay_report_fn(ray_t* path);
ray_t* ray_log_validate_fn(ray_t* path);
ray_t* ray_log_roll_fn(ray_t** args, int64_t n);
ray_t* ray_log_snapshot_fn(ray_t** args, int64_t n);
ray_t* ray_log_sync_fn(ray_t** args, int64_t n);
ray_t* ray_log_posts_fn(ray_t** args, int64_t n);
ray_t* ray_log_close_fn(ray_t** args, int64_t n);
ray_t* ray_log_purge_fn(ray_t** args, int64_t n);

/* Group (formerly static in eval.c, now extern for query.c) */
ray_t* ray_group_indices_fn(ray_t* x);
ray_t* agg_group_indices(ray_t* source);

/* I/O and formatting builtins (formerly in eval.c, now in ops/builtins.c) */
ray_t* ray_println_fn(ray_t** args, int64_t n);
ray_t* ray_show_fn(ray_t** args, int64_t n);
ray_t* ray_format_fn(ray_t** args, int64_t n);
ray_t* ray_repr_fn(ray_t** args, int64_t n);
ray_t* ray_read_value_fn(ray_t** args, int64_t n);
ray_t* ray_read_limits_fn(ray_t** args, int64_t n);
ray_t* ray_resolve_fn(ray_t** args, int64_t n);
ray_t* ray_timeit_fn(ray_t** args, int64_t n);
ray_t* ray_exit_fn(ray_t* arg);
ray_t* ray_read_csv_fn(ray_t** args, int64_t n);
ray_t* ray_read_csv_splayed_fn(ray_t** args, int64_t n);
ray_t* ray_parquet_read_fn(ray_t** args, int64_t n);
ray_t* ray_parquet_scan_fn(ray_t** args, int64_t n);
ray_t* ray_parquet_metadata_fn(ray_t* path);
ray_t* ray_parquet_each_fn(ray_t** args, int64_t n);
ray_t* ray_parquet_write_fn(ray_t** args, int64_t n);
ray_t* ray_parquet_splayed_fn(ray_t** args, int64_t n);
ray_t* ray_parquet_parted_fn(ray_t** args, int64_t n);
ray_t* ray_read_csv_parted_fn(ray_t** args, int64_t n);
ray_t* ray_write_csv_fn(ray_t** args, int64_t n);
ray_t* ray_cast_fn(ray_t* type_sym, ray_t* val);
ray_t* ray_type_fn(ray_t* val);
ray_t* ray_read_file_fn(ray_t* path_obj);
ray_t* ray_read_bytes_fn(ray_t* path_obj);
ray_t* ray_load_file_fn(ray_t* path_obj);
ray_t* ray_require_fn(ray_t* path_obj);
ray_t* ray_export_fn(ray_t** args, int64_t n);
ray_t* ray_write_file_fn(ray_t* path_obj, ray_t* content);
ray_t* ray_write_bytes_fn(ray_t* path_obj, ray_t* content);

/* Misc builtins (formerly in eval.c, now in ops/builtins.c) */
ray_t* ray_dict_fn(ray_t* keys, ray_t* vals);
ray_t* ray_nil_fn(ray_t* x);
ray_t* ray_where_fn(ray_t* x);
ray_t* ray_raze_fn(ray_t* x);
ray_t* ray_ungroup_fn(ray_t* x);
ray_t* ray_within_fn(ray_t* vals, ray_t* range);

/* Query bridge builtins (formerly in eval.c, now in ops/query.c) */
ray_t* ray_select_fn(ray_t** args, int64_t n);
/* The function a call's head names, as the planner resolves it: a lexical
 * local, else the global; the query's column frame does not hide it
 * (#1814).  NULL when nothing is bound. */
ray_t* ray_query_head_fn(int64_t sym_id);
/* The aggregate opcode (OP_SUM, OP_COUNT, ...) of the function the name
 * holds, 0 for none. */
uint16_t ray_query_agg_opcode(int64_t sym_id);
#ifdef DEBUG
/* What a `try` handler receives for an engine error with this code and
 * message (lang/eval.c try_error_value): the {code msg} dict, or null
 * when it cannot be built. */
ray_t* ray_try_error_value_for_test(const char* code, const char* msg);
/* Chunk length of the per-distinct-symbol key evaluation over a FILE
 * domain (ops/query.c derived_key_str_chunks); 0 restores the default. */
void ray_derived_key_chunk_set_for_test(int64_t rows);
/* Rows a key over an encoded column is evaluated by at a time (ops/query.c
 * key_eval_by_range): a positive multiple of RAY_MORSEL_ELEMS; 0 restores
 * the default. */
void ray_key_range_rows_set_for_test(int64_t rows);
/* Bits kept of the derived-key grouping's key hash (ops/query.c dkh_hash),
 * so distinct keys collide; 0 restores the full 64 bits. */
void ray_derived_key_hash_bits_set_for_test(int bits);
/* The two-pass derived-key grouping kept on its steps, the fused passes
 * (ops/query.c dk2_fuse_*) off, until reset. */
void ray_derived_key_fused_off_for_test(bool off);
void ray_derived_key_slot_budget_set_for_test(uint64_t bytes);
void ray_derived_key_mem_budget_set_for_test(int64_t bytes);
void ray_select_if_coded_off_for_test(bool off);
/* The by-dict key of an if over a SYM column and "" evaluated as the
 * column's codes (ops/query.c select_if_sym_codes) off until reset. */
void ray_select_if_sym_codes_off_for_test(bool off);
/* The per-code evaluation of a string value of one SYM column (ops/string.c)
 * off until reset, and a positive cap on the codes one round of it
 * evaluates (0: the memory budget's). */
void ray_str_code_off_for_test(bool off);
void ray_str_code_round_ranks_set_for_test(int64_t ranks);
/* The nth next ray_table_add_col (table/table.c) fails as an allocation in
 * it would; 0 disarms.  The count left reads back: 0 once it ran. */
void ray_table_add_col_fail_for_test(int nth);
int  ray_table_add_col_fail_left_for_test(void);
/* Searches of a table's schema by name (table/table.c), each process. */
uint64_t ray_table_name_lookups_for_test(void);
/* The two-pass grouping under a having cut (ops/query.c dk2_run): out[0]
 * its runs; of the last run, out[1] the groups emitted, out[2] the
 * candidate hashes, out[3] the groups made for colliding keys, out[4]
 * whether the key slices went into H's counts. */
void ray_derived_key_two_pass_stats_for_test(int64_t out[5]);
/* The exact top-N-by-count grouping (ops/query.c select_topk_hh): the row
 * count it starts at (INT64_MAX: off), the counters of a worker's summary,
 * the bits of the key hash kept, the memory gate (1 open, -1 shut, 0 the
 * budget); each 0 restores the default.  The stats:
 * out[0] answers, out[1] fallbacks after its passes, out[2] shapes left to
 * a dense plan; of the last run out[3] the route (1 answered, 2 fell back,
 * 3 dense, 4 saturated), out[4] E_eff, out[5] T, out[6] candidate hashes,
 * out[7] the groups of pass B; out[8] shapes the memory gate left to the
 * grouping (route 5); out[9] the bytes of one pass B table (0: no pass B).
 * The pass B budget hook replaces the tables' budget (all workers). */
void ray_group_topk_min_rows_set_for_test(int64_t rows);
void ray_group_topk_counters_set_for_test(int64_t m);
void ray_group_topk_hash_bits_set_for_test(int bits);
void ray_group_topk_mem_gate_set_for_test(int mode);
void ray_group_topk_ex_budget_set_for_test(int64_t bytes);
void ray_group_topk_stats_for_test(int64_t out[10]);
#endif
ray_t* ray_window_fn(ray_t** args, int64_t n);
ray_t* ray_try_count_select_expr(ray_t* expr, int* handled);
ray_t* ray_try_select_head_expr(ray_t* expr, int64_t n, int* handled);
bool   ray_select_form_whole(ray_t* expr);
ray_t* ray_update_fn(ray_t** args, int64_t n);
ray_t* ray_insert_fn(ray_t** args, int64_t n);
/* The append of (insert 'v x), or with `concat` of (alter 'v concat x),
 * into a vector or list every reference to which ray_env_target_sole has
 * proved is the binding's or the caller's pin (see ops/query.c): the
 * written value holding the pin, NULL to decline, or an owned error. */
ray_t* ray_append_sole(ray_t* v, ray_t* x, bool concat);
ray_t* ray_upsert_fn(ray_t** args, int64_t n);
ray_t* ray_xbar_fn(ray_t* col, ray_t* bucket);
ray_t* ray_left_join_fn(ray_t** args, int64_t n);
ray_t* ray_inner_join_fn(ray_t** args, int64_t n);
ray_t* ray_full_join_fn(ray_t** args, int64_t n);
ray_t* ray_anti_join_fn(ray_t** args, int64_t n);
ray_t* ray_semi_mask_fn(ray_t** args, int64_t n);
ray_t* ray_anti_mask_fn(ray_t** args, int64_t n);
ray_t* ray_window_join_fn(ray_t** args, int64_t n);
ray_t* ray_window_join1_fn(ray_t** args, int64_t n);
ray_t* ray_asof_join_fn(ray_t** args, int64_t n);

/* Graph builtins (.graph.* family).  Implemented in src/ops/graph_builtin.c —
 * thin wrappers around the lazy-DAG graph algorithms in src/ops/traverse.c.
 * The graph itself is an opaque ray_rel_t* wrapped in a -RAY_I64 atom with
 * RAY_ATTR_GRAPH; ownership semantics mirror the HNSW handle (see
 * src/ops/embedding.c). */
ray_t* ray_graph_build_fn(ray_t** args, int64_t n);
ray_t* ray_graph_free_fn(ray_t* h);
ray_t* ray_graph_info_fn(ray_t* h);
ray_t* ray_graph_pagerank_fn(ray_t** args, int64_t n);
ray_t* ray_graph_connected_fn(ray_t** args, int64_t n);
ray_t* ray_graph_dijkstra_fn(ray_t** args, int64_t n);
ray_t* ray_graph_louvain_fn(ray_t** args, int64_t n);
ray_t* ray_graph_degree_fn(ray_t** args, int64_t n);
ray_t* ray_graph_topsort_fn(ray_t** args, int64_t n);
ray_t* ray_graph_dfs_fn(ray_t** args, int64_t n);
ray_t* ray_graph_cluster_fn(ray_t** args, int64_t n);
ray_t* ray_graph_betweenness_fn(ray_t** args, int64_t n);
ray_t* ray_graph_closeness_fn(ray_t** args, int64_t n);
ray_t* ray_graph_mst_fn(ray_t** args, int64_t n);
ray_t* ray_graph_random_walk_fn(ray_t** args, int64_t n);
ray_t* ray_graph_k_shortest_fn(ray_t** args, int64_t n);
ray_t* ray_graph_shortest_path_fn(ray_t** args, int64_t n);
ray_t* ray_graph_expand_fn(ray_t** args, int64_t n);
ray_t* ray_graph_var_expand_fn(ray_t** args, int64_t n);

/* A LIST whose every element is a BOOL atom as a B8 vector (the list is
 * released); any other list is returned as it is: an atomic op over a
 * LIST yields a vector when its results are uniform booleans. */
ray_t* ray_list_collapse_bool(ray_t* list);
/* The cells e[0..n) as a new vector of their type when they are all atoms
 * of one numeric or temporal type; NULL when they are not, an error on oom
 * (eval.c). */
ray_t* ray_atoms_uniform_vec(ray_t** e, int64_t n);

/* Convenience wrapper: atomic_map_binary with no DAG opcode */
static inline ray_t* atomic_map_binary(ray_binary_fn fn, ray_t* left, ray_t* right) {
    return atomic_map_binary_op(fn, 0, left, right);
}

#endif /* RAY_LANG_INTERNAL_H */
