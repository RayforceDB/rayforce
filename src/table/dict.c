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

#include "vec/vec.h"
#include "dict.h"
#include "table.h"
#include "table/sym.h"
#include "table/domain.h"   /* raw reads of a symbol file's strings; a key's text length, uninterned */
#include "mem/heap.h"      /* ray_alloc_zeroed */
#include "lang/internal.h"   /* atom_eq for RAY_LIST key compares */
#include "ops/idxop.h"       /* ray_index_find_atom: keyed lookup via an attached hash */
#include "lang/format.h"     /* ray_fmt: a duplicate key named in its error */
#include "ops/ops.h"         /* ray_timespan_atom_eq: a duration key compared in place */
#include "ops/hash.h"        /* ray_hash_i64 / ray_hash_bytes: the merge's key hash */
#include <string.h>

/* --------------------------------------------------------------------------
 * Layout
 *
 *   Block header (32B) | slot[0] = keys (ray_t*) | slot[1] = vals (ray_t*)
 *
 *   d->type   = RAY_DICT
 *   d->len    = 2 (slot count, kept consistent with table block convention)
 *   keys: any vector type; pair count = keys->len
 *   vals: typed vector when homogeneous, RAY_LIST otherwise
 * -------------------------------------------------------------------------- */

#define DICT_DATA_SIZE  (2 * sizeof(ray_t*))

static bool dict_side_is_list_or_vec(ray_t* side) {
    return side && !RAY_IS_ERR(side) && (side->type == RAY_LIST || ray_is_vec(side));
}

static ray_t* dict_alloc_block(ray_t* keys, ray_t* vals) {
    ray_t* d = ray_alloc(DICT_DATA_SIZE);
    if (!d || RAY_IS_ERR(d)) return d;
    d->type  = RAY_DICT;
    d->attrs = 0;
    d->len   = 2;
    memset(d->aux, 0, 16);
    ray_t** slots = ray_dict_slots(d);
    slots[0] = keys;
    slots[1] = vals;   /* not-a-table */
    return d;
}

/* --------------------------------------------------------------------------
 * ray_dict_new — wrap two refs into a fresh RAY_DICT block.
 *
 * Ownership: consumes one ref each of `keys` and `vals` (transferred into
 * the dict).  On error, both refs are released.  Returns rc=1 dict.
 * -------------------------------------------------------------------------- */

ray_t* ray_dict_new(ray_t* keys, ray_t* vals) {
    if (!keys || RAY_IS_ERR(keys)) {
        if (vals && vals != keys) {
            if (RAY_IS_ERR(vals)) ray_error_free(vals);
            else ray_release(vals);
        }
        return keys ? keys : ray_error("type", "dict: keys vector is null");
    }
    if (!vals || RAY_IS_ERR(vals)) {
        ray_release(keys);
        return vals ? vals : ray_error("type", "dict: vals vector is null");
    }
    if (!dict_side_is_list_or_vec(keys)) {
        int8_t t = keys->type;
        ray_release(keys);
        ray_release(vals);
        return ray_error("domain", "dict: keys must be list/vector-like, got %s", ray_type_name(t));
    }
    if (!dict_side_is_list_or_vec(vals)) {
        int8_t t = vals->type;
        ray_release(keys);
        ray_release(vals);
        return ray_error("domain", "dict: vals must be list/vector-like, got %s", ray_type_name(t));
    }
    if (keys->len != vals->len) {
        int64_t klen = keys->len;
        int64_t vlen = vals->len;
        ray_release(keys);
        ray_release(vals);
        return ray_error("domain", "dict: key/value count mismatch (%lld keys, %lld values)",
                         (long long)klen, (long long)vlen);
    }
    ray_t* d = dict_alloc_block(keys, vals);
    if (!d || RAY_IS_ERR(d)) {
        ray_release(keys);
        ray_release(vals);
        return d ? d : ray_error("oom", NULL);
    }
    return d;
}

/* --------------------------------------------------------------------------
 * ray_dict_keys / ray_dict_vals — borrowed pointers; do not release.
 * -------------------------------------------------------------------------- */

ray_t* ray_dict_keys(ray_t* d) {
    if (!d || RAY_IS_ERR(d) || d->type != RAY_DICT) return NULL;
    return ray_dict_slots(d)[0];
}

ray_t* ray_dict_vals(ray_t* d) {
    if (!d || RAY_IS_ERR(d) || d->type != RAY_DICT) return NULL;
    return ray_dict_slots(d)[1];
}

int64_t ray_dict_len(ray_t* d) {
    ray_t* keys = ray_dict_keys(d);
    return keys ? keys->len : 0;
}

/* A runtime symbol id as a cell id of the SYM `keys`: the id itself over
 * the runtime domain; over a symbol file, the position of its text in that
 * file, -1 when the file does not hold it.  A position past the keys' cell
 * width meets no cell, so no truncation is needed. */
static __attribute__((noinline, cold)) int64_t dict_sym_key_file_id(struct ray_sym_domain_s* dom, int64_t sym_id) {
    ray_t* s = ray_sym_str(sym_id);
    return s ? ray_sym_domain_find(dom, ray_str_ptr(s), ray_str_len(s)) : -1;
}
static inline __attribute__((always_inline)) int64_t dict_sym_key_cell_id(ray_t* keys, int64_t sym_id) {
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(keys);
    return dom == ray_sym_runtime_domain() ? sym_id : dict_sym_key_file_id(dom, sym_id);
}

/* --------------------------------------------------------------------------
 * ray_dict_find_sym — fast sym-only probe (no atom boxing).
 * -------------------------------------------------------------------------- */

int64_t ray_dict_find_sym(ray_t* d, int64_t sym_id) {
    if (!d || RAY_IS_ERR(d) || d->type != RAY_DICT) return -1;
    ray_t* keys = ray_dict_slots(d)[0];
    if (!keys || RAY_IS_ERR(keys) || keys->type != RAY_SYM) return -1;
    sym_id = dict_sym_key_cell_id(keys, sym_id);
    if (sym_id < 0) return -1;
    void* base = ray_data(keys);
    int64_t n = keys->len;
    uint8_t aw = keys->attrs & RAY_SYM_W_MASK;
    switch (aw) {
        case RAY_SYM_W8: {
            const uint8_t* a = (const uint8_t*)base;
            for (int64_t i = 0; i < n; i++) if ((int64_t)a[i] == sym_id) return i;
            return -1;
        }
        case RAY_SYM_W16: {
            const uint16_t* a = (const uint16_t*)base;
            for (int64_t i = 0; i < n; i++) if ((int64_t)a[i] == sym_id) return i;
            return -1;
        }
        case RAY_SYM_W32: {
            const uint32_t* a = (const uint32_t*)base;
            for (int64_t i = 0; i < n; i++) if ((int64_t)a[i] == sym_id) return i;
            return -1;
        }
        default: {
            const int64_t* a = (const int64_t*)base;
            for (int64_t i = 0; i < n; i++) if (a[i] == sym_id) return i;
            return -1;
        }
    }
}

ray_t* ray_dict_probe_sym_borrowed(ray_t* d, int64_t sym_id) {
    int64_t idx = ray_dict_find_sym(d, sym_id);
    if (idx < 0) return NULL;
    ray_t* vals = ray_dict_slots(d)[1];
    if (!vals || RAY_IS_ERR(vals) || vals->type != RAY_LIST) return NULL;
    return ((ray_t**)ray_data(vals))[idx];
}

ray_t* ray_container_probe_sym(ray_t* v, int64_t sym_id) {
    if (!v || RAY_IS_ERR(v)) return NULL;
    if (v->type == RAY_DICT) return ray_dict_probe_sym_borrowed(v, sym_id);
    if (v->type == RAY_TABLE) return ray_table_col(v, sym_id);   /* plain column or owned error */
    return NULL;
}

ray_t* ray_dict_find_keys(ray_t* keys, ray_t* probes) {
    if (keys->type != RAY_LIST) return ray_find_fn(keys, probes);
    int spans = ray_key_spans(keys) | ray_key_spans(probes);
    int64_t cap = 8;
    while (cap / 2 < keys->len) {
        if (cap > INT64_MAX / 2) return ray_error("oom", NULL);
        cap *= 2;
    }
    ray_t* slots = ray_vec_new(RAY_I64, cap);
    if (!slots || RAY_IS_ERR(slots)) return slots;
    int64_t* index = ray_data(slots);
    for (int64_t i = 0; i < cap; i++) index[i] = -1;
    ray_t** data = ray_data(keys);
    for (int64_t i = 0; i < keys->len; i++) {
        uint64_t at = ray_key_hash(data[i], spans) & (cap - 1);
        while (index[at] >= 0 && !atom_eq(data[index[at]], data[i]))
            at = (at + 1) & (cap - 1);
        if (index[at] < 0) index[at] = i;
    }
    ray_t* out = ray_vec_new(RAY_I64, probes->len);
    if (!out || RAY_IS_ERR(out)) { ray_release(slots); return out; }
    out->len = probes->len;
    int64_t* result = ray_data(out);
    ray_t** needle = ray_data(probes);
    for (int64_t i = 0; i < probes->len; i++) {
        uint64_t at = ray_key_hash(needle[i], spans) & (cap - 1);
        while (index[at] >= 0 && !atom_eq(data[index[at]], needle[i]))
            at = (at + 1) & (cap - 1);
        result[i] = index[at] < 0 ? NULL_I64 : index[at];
    }
    ray_release(slots);
    return out;
}

/* --------------------------------------------------------------------------
 * ray_dict_find_idx — locate key index in keys vector; -1 if missing.
 *
 * Dispatches on keys->type; the key atom must have matching atom type
 * (e.g. -RAY_SYM key for a RAY_SYM keys vector).  Returns -1 on type
 * mismatch rather than erroring; the caller surfaces the error.
 * -------------------------------------------------------------------------- */

/* One of atom_eq's numeric types: two of them, of different types, are
 * equal when their values as doubles are (as_f64). */
static inline bool dict_numeric_type(int8_t t) {
    return t == RAY_I64 || t == RAY_I32 || t == RAY_I16 || t == RAY_U8 ||
           t == RAY_BOOL || t == RAY_F64 || t == RAY_F32;
}

/* Normalize both sides of a mixed numeric probe before hashing. Distinct
 * I64 keys can have the same double value, so the first of those rows must
 * win, just as in the scalar cross-type scan. */
static ray_t* dict_numeric_keys_as_f64(ray_t* keys) {
    ray_t* vec = ray_vec_new(RAY_F64, keys->len);
    if (!vec || RAY_IS_ERR(vec)) return vec ? vec : ray_error("oom", NULL);
    vec->len = keys->len;
    double* data = ray_data(vec);
    for (int64_t i = 0; i < keys->len; i++) {
        ray_t cell = ray_timespan_cell(keys, i);
        if (RAY_ATOM_IS_NULL(&cell)) {
            data[i] = NULL_F64;
            vec->attrs |= RAY_ATTR_HAS_NULLS;
        } else {
            data[i] = as_f64(&cell);
        }
    }
    return vec;
}

ray_t* ray_dict_find_vector(ray_t* dict, ray_t* probes) {
    ray_t* keys = ray_dict_keys(dict);
    if (keys->type == probes->type &&
        !((keys->attrs & RAY_ATTR_SLICE) && (probes->attrs & RAY_ATTR_HAS_NULLS))) {
        ray_t* pos = ray_find_fn(keys, probes);
        return pos ? pos : ray_error("oom", NULL);
    }
    if (keys->type == probes->type ||
        !dict_numeric_type(keys->type) || !dict_numeric_type(probes->type))
        return NULL;

    ray_t* haystack = dict_numeric_keys_as_f64(keys);
    if (RAY_IS_ERR(haystack)) return haystack;
    ray_t* needles = dict_numeric_keys_as_f64(probes);
    if (RAY_IS_ERR(needles)) { ray_release(haystack); return needles; }
    ray_t* pos = ray_find_fn(haystack, needles);
    ray_release(needles);
    ray_release(haystack);
    return pos ? pos : ray_error("oom", NULL);
}

/* Typed `keys` probed by `key_atom` of another type: the first cell atom_eq
 * calls equal to it, as a scan of the boxed cells (a LIST of keys) finds.
 * Two numeric types: a null meets a null (one null class), and a value a
 * cell of the same double value; a cell is null by its payload, as its
 * boxed atom is.  A TIMESPAN on either side: atom_eq on each boxed cell,
 * whose duration rules (numbers read as nanoseconds, TIME as ns, ...) are
 * kept in one place.  Any other pair of types holds no equal cell. */
static __attribute__((noinline, cold)) int64_t dict_find_idx_cross(ray_t* keys, ray_t* key_atom) {
    int8_t kt = keys->type;
    int64_t n = keys->len;
    if (kt == RAY_TIMESPAN || key_atom->type == -RAY_TIMESPAN) {
        /* atom_eq's duration rule, each cell compared in place on the
         * stack: no allocation, so no failure to answer as a miss.  A key
         * type with no duration comparison (SYM, GUID, STR, DATE) meets no
         * probe, as atom_eq answers. */
        if (ray_timespan_binary_type(OP_EQ, (int8_t)-kt, key_atom->type) <= 0) return -1;
        for (int64_t i = 0; i < n; i++) {
            ray_t cell = ray_timespan_cell(keys, i);
            if (ray_timespan_atom_eq(&cell, key_atom)) return i;
        }
        return -1;
    }
    if (!dict_numeric_type(kt) || !is_numeric(key_atom)) return -1;
    bool key_null = RAY_ATOM_IS_NULL(key_atom);
    double k = key_null ? 0.0 : as_f64(key_atom);
    const void* base = ray_data(keys);   /* slice-safe */
    /* Integer keys and a value below 2^53: a cell equals it as a double
     * exactly when it equals it as an integer (a cell past 2^53 converts
     * to a double past k), so the scan compares integers.  A fraction, or
     * a value outside the keys' range, equals no cell; a value on their
     * null sentinel keeps the double scan below, which skips null cells. */
    if (!key_null && kt != RAY_F64 && kt != RAY_F32 && (k < 0 ? -k : k) < 9007199254740992.0) {
        int64_t kv = (int64_t)k;
        if ((double)kv != k) return -1;   /* a fraction */
#define DICT_CROSS_INT(T) do {                                      \
        const T* a = (const T*)base;                                \
        T v = (T)kv;                                                \
        for (int64_t i = 0; i < n; i++) if (a[i] == v) return i;    \
        return -1;                                                  \
    } while (0)
        switch (kt) {
            case RAY_I64:
                if (kv != NULL_I64) DICT_CROSS_INT(int64_t);
                break;
            case RAY_I32:
                if (kv < INT32_MIN || kv > INT32_MAX) return -1;
                if (kv != NULL_I32) DICT_CROSS_INT(int32_t);
                break;
            case RAY_I16:
                if (kv < INT16_MIN || kv > INT16_MAX) return -1;
                if (kv != NULL_I16) DICT_CROSS_INT(int16_t);
                break;
            case RAY_U8:
                if (kv < 0 || kv > 255) return -1;
                DICT_CROSS_INT(uint8_t);
            case RAY_BOOL:
                if (kv < 0 || kv > 1) return -1;
                DICT_CROSS_INT(uint8_t);
            default: break;
        }
#undef DICT_CROSS_INT
    }
#define DICT_CROSS_LOOP(T, IS_NULL) do {                          \
        const T* a = (const T*)base;                              \
        for (int64_t i = 0; i < n; i++) {                         \
            bool cn = (IS_NULL);                                  \
            if (key_null ? cn : (!cn && (double)a[i] == k)) return i; \
        }                                                         \
        return -1;                                                \
    } while (0)
    switch (kt) {
        case RAY_I64:  DICT_CROSS_LOOP(int64_t, a[i] == NULL_I64);
        case RAY_I32:  DICT_CROSS_LOOP(int32_t, a[i] == NULL_I32);
        case RAY_I16:  DICT_CROSS_LOOP(int16_t, a[i] == NULL_I16);
        case RAY_F64:  DICT_CROSS_LOOP(double, a[i] != a[i]);
        case RAY_F32:  DICT_CROSS_LOOP(float, a[i] != a[i]);
        case RAY_U8:
        case RAY_BOOL: DICT_CROSS_LOOP(uint8_t, false);
        default:       return -1;
    }
#undef DICT_CROSS_LOOP
}

/* ray_dict_find_idx; `rt`: SYM keys known to be over the runtime domain
 * (ray_dict_upsert re-expresses file keys first), their cells ids. */
static inline __attribute__((always_inline)) int64_t dict_find_idx_impl(ray_t* d, ray_t* key_atom, bool rt) {
    if (!d || RAY_IS_ERR(d) || d->type != RAY_DICT) return -1;
    if (!key_atom || RAY_IS_ERR(key_atom)) return -1;

    ray_t* keys = ray_dict_slots(d)[0];
    if (!keys || RAY_IS_ERR(keys)) return -1;
    int8_t kt = keys->type;
    int64_t n = keys->len;
    if (n <= 0) return -1;

    /* RAY_LIST keys: heterogeneous, compare via atom_eq. */
    if (kt == RAY_LIST) {
        ray_t** ks = (ray_t**)ray_data(keys);
        for (int64_t i = 0; i < n; i++)
            if (atom_eq(ks[i], key_atom)) return i;
        return -1;
    }

    /* Typed-vector keys probed by an atom of another type: the cells
     * compare as atom_eq compares them (dict_find_idx_cross). */
    if (key_atom->type != -kt) return dict_find_idx_cross(keys, key_atom);

    /* Keys carrying a hash index (`.attr.set 'grouped` / `'unique`): one
     * probe instead of the scan below.  -2 = not eligible → scan. */
    if (ray_index_has(keys)) {
        int64_t r = ray_index_find_atom(keys, key_atom);
        if (r >= -1) return r;
    }

    /* Guid keys: the bytes alone, as `find` and `in` compare guid cells.  A
     * null key finds the first zero cell whether or not the keys carry
     * HAS_NULLS, which a producer may leave unset (ray_vec_append does). */
    if (kt == RAY_GUID) {
        static const uint8_t null_guid[16] = {0};
        const uint8_t* kp = key_atom->obj ? (const uint8_t*)ray_data(key_atom->obj)
                                          : null_guid;
        const uint8_t* a = (const uint8_t*)ray_data(keys);
        for (int64_t i = 0; i < n; i++)
            if (memcmp(a + i * 16, kp, 16) == 0) return i;
        return -1;
    }

    /* Null-aware probe: a null key atom matches only null slots; a non-null
     * key atom must match a non-null slot of equal value.  Without this, a
     * group dict containing both `0Nl` and `0` keys (now produced as
     * distinct buckets by ray_group_indices_fn) would still resolve `(at d 0Nl)`
     * to the first non-null zero — re-introducing the conflation we just
     * fixed in grouping. */
    bool key_is_null = RAY_ATOM_IS_NULL(key_atom);
    bool keys_have_nulls = ray_vec_may_have_nulls(keys)
                            || (keys->attrs & RAY_ATTR_SLICE);
    if (key_is_null) {
        if (!keys_have_nulls) return -1;
        for (int64_t i = 0; i < n; i++)
            if (ray_vec_is_null(keys, i)) return i;
        return -1;
    }
    /* A symbol's null is id 0 and a string's the empty one, which a
     * non-null key never equals: the plain loop finds the same position
     * without testing each cell for null (symbol and string keys always
     * count as possibly holding nulls). */
    if (kt == RAY_SYM || kt == RAY_STR) keys_have_nulls = false;

    void* base = ray_data(keys);
#define DICT_FIND_LOOP(EQ_EXPR) do {                              \
        if (keys_have_nulls) {                                    \
            for (int64_t i = 0; i < n; i++) {                     \
                if (ray_vec_is_null(keys, i)) continue;           \
                if (EQ_EXPR) return i;                            \
            }                                                     \
        } else {                                                  \
            for (int64_t i = 0; i < n; i++)                       \
                if (EQ_EXPR) return i;                            \
        }                                                         \
        return -1;                                                \
    } while (0)

    switch (kt) {
        case RAY_SYM: {
            int64_t key_id = rt ? key_atom->i64 : dict_sym_key_cell_id(keys, key_atom->i64);
            if (key_id < 0) return -1;
            uint8_t aw = keys->attrs;
            switch (aw & RAY_SYM_W_MASK) {
                case RAY_SYM_W8: {
                    const uint8_t* a = (const uint8_t*)base;
                    DICT_FIND_LOOP((int64_t)a[i] == key_id);
                }
                case RAY_SYM_W16: {
                    const uint16_t* a = (const uint16_t*)base;
                    DICT_FIND_LOOP((int64_t)a[i] == key_id);
                }
                case RAY_SYM_W32: {
                    const uint32_t* a = (const uint32_t*)base;
                    DICT_FIND_LOOP((int64_t)a[i] == key_id);
                }
                default: {
                    const int64_t* a = (const int64_t*)base;
                    DICT_FIND_LOOP(a[i] == key_id);
                }
            }
        }
        case RAY_I64:
        case RAY_TIMESPAN:
        case RAY_TIMESTAMP: {
            const int64_t* a = (const int64_t*)base;
            int64_t v = key_atom->i64;
            DICT_FIND_LOOP(a[i] == v);
        }
        case RAY_I32:
        case RAY_DATE:
        case RAY_TIME: {
            const int32_t* a = (const int32_t*)base;
            int32_t v = key_atom->i32;
            DICT_FIND_LOOP(a[i] == v);
        }
        case RAY_I16: {
            const int16_t* a = (const int16_t*)base;
            int16_t v = key_atom->i16;
            DICT_FIND_LOOP(a[i] == v);
        }
        case RAY_BOOL:
        case RAY_U8: {
            const uint8_t* a = (const uint8_t*)base;
            uint8_t v = key_atom->u8;
            DICT_FIND_LOOP(a[i] == v);
        }
        case RAY_F32: {
            const float* a = (const float*)base;
            float v = (float)key_atom->f64;
            DICT_FIND_LOOP(a[i] == v);
        }
        case RAY_F64: {
            const double* a = (const double*)base;
            double v = key_atom->f64;
            DICT_FIND_LOOP(a[i] == v);
        }
        case RAY_STR: {
            const char* kp = ray_str_ptr(key_atom);
            size_t klen = ray_str_len(key_atom);
            for (int64_t i = 0; i < n; i++) {
                if (keys_have_nulls && ray_vec_is_null(keys, i)) continue;
                size_t vlen = 0;
                const char* vp = ray_str_vec_get(keys, i, &vlen);
                if (!vp) continue;
                if (vlen == klen && (klen == 0 || memcmp(vp, kp, klen) == 0))
                    return i;
            }
            return -1;
        }
        default:   /* RAY_GUID left above */
            return -1;
    }
#undef DICT_FIND_LOOP
}

int64_t ray_dict_find_idx(ray_t* d, ray_t* key_atom) { return dict_find_idx_impl(d, key_atom, false); }

/* --------------------------------------------------------------------------
 * Internal: read element at index out of a vals container as a borrowed
 * ray_t*.  For RAY_LIST that's a stored pointer.  For typed vectors we
 * synthesize a fresh atom (rc=1) — caller owns the returned ref.
 *
 * `*owned_out` is set true if the caller must release the result, false if
 * it's borrowed (must NOT be released by the caller).
 * -------------------------------------------------------------------------- */

static ray_t* dict_vals_at(ray_t* vals, int64_t idx, bool* owned_out) {
    *owned_out = false;
    if (!vals || RAY_IS_ERR(vals)) return NULL;
    if (idx < 0 || idx >= vals->len) return NULL;

    if (vals->type == RAY_LIST) {
        ray_t** slots = (ray_t**)ray_data(vals);
        return slots[idx];
    }

    /* Typed vector — box element into a fresh atom so the caller has a
     * uniform ray_t* contract.  Mark as owned so the caller releases. */
    ray_t* atom = NULL;
    void* base = ray_data(vals);
    switch (vals->type) {
        case RAY_BOOL:      atom = ray_bool(((uint8_t*)base)[idx]);                  break;
        case RAY_U8:        atom = ray_u8(((uint8_t*)base)[idx]);                    break;
        case RAY_I16:       atom = ray_i16(((int16_t*)base)[idx]);                   break;
        case RAY_I32:       atom = ray_i32(((int32_t*)base)[idx]);                   break;
        case RAY_I64:       atom = ray_i64(((int64_t*)base)[idx]);                   break;
        case RAY_F32:       atom = ray_f32(((float*)base)[idx]);                     break;
        case RAY_F64:       atom = ray_f64(((double*)base)[idx]);                    break;
        case RAY_DATE:      atom = ray_date(((int32_t*)base)[idx]);                  break;
        case RAY_TIME:      atom = ray_time(((int32_t*)base)[idx]);                  break;
        case RAY_TIMESPAN: atom = ray_timespan(((int64_t*)base)[idx]);              break;
        case RAY_TIMESTAMP: atom = ray_timestamp(((int64_t*)base)[idx]);              break;
        case RAY_SYM: {
            int64_t id = ray_read_sym(base, idx, vals->type, vals->attrs);
            atom = ray_sym(id);
            break;
        }
        case RAY_STR: {
            size_t slen = 0;
            const char* sp = ray_str_vec_get(vals, idx, &slen);
            atom = sp ? ray_str(sp, slen) : ray_str("", 0);
            break;
        }
        case RAY_GUID:
            atom = ray_guid(((uint8_t*)base) + idx * 16);
            break;
        default:
            return NULL;
    }
    if (atom && !RAY_IS_ERR(atom)) *owned_out = true;
    return atom;
}

/* --------------------------------------------------------------------------
 * ray_dict_get — return value for `key_atom`, or NULL if missing.
 *
 * The returned pointer is owned by the caller (rc=1) — callers must
 * `ray_release` it after use.  This makes the contract uniform whether
 * vals is a typed vector (boxed atom) or a RAY_LIST (retained slot).
 * -------------------------------------------------------------------------- */

ray_t* ray_dict_get(ray_t* d, ray_t* key_atom) {
    int64_t i = ray_dict_find_idx(d, key_atom);
    if (i < 0) return NULL;
    ray_t* vals = ray_dict_slots(d)[1];
    bool owned = false;
    ray_t* out = dict_vals_at(vals, i, &owned);
    if (!out || RAY_IS_ERR(out)) return out;
    if (!owned) ray_retain(out);
    return out;
}

/* --------------------------------------------------------------------------
 * promote_vals_to_list — return a RAY_LIST equivalent to `vals`.
 *
 * If `vals` is already a RAY_LIST we return it unchanged (borrowed).  If
 * `vals` is a typed vector we materialize each element into a fresh atom
 * inside a new RAY_LIST — the caller owns the new list and must release
 * it (and the original `vals` separately if it owns that).
 *
 * Used by upsert/remove to keep mutation paths simple regardless of the
 * incoming vals shape.
 * -------------------------------------------------------------------------- */

static ray_t* promote_vals_to_list(ray_t* vals) {
    if (!vals || RAY_IS_ERR(vals)) return vals;
    if (vals->type == RAY_LIST) {
        ray_retain(vals);
        return vals;
    }
    int64_t n = vals->len;
    ray_t* lst = ray_list_new(n);
    if (!lst || RAY_IS_ERR(lst)) return lst ? lst : ray_error("oom", NULL);
    for (int64_t i = 0; i < n; i++) {
        bool owned = false;
        ray_t* a = dict_vals_at(vals, i, &owned);
        if (!a || RAY_IS_ERR(a)) {
            ray_release(lst);
            return a ? a : ray_error("oom", NULL);
        }
        ray_t* lst2 = ray_list_append(lst, a);
        if (owned) ray_release(a);
        if (!lst2 || RAY_IS_ERR(lst2)) {
            ray_release(lst);   /* a failed append leaves lst, ours (#1857) */
            return lst2 ? lst2 : ray_error("oom", NULL);
        }
        lst = lst2;
    }
    return lst;
}

/* --------------------------------------------------------------------------
 * SYM-key mutation boundary (sym-domain Phase 2, Task 7a).
 *
 * A dict whose keys vec resolves over a read-only FILE domain cannot
 * absorb a NEW symbol into that domain.  Per the spec's mutation
 * boundary, an upsert on FILE-domain SYM keys first re-expresses the
 * keys into the runtime domain (ray_sym_vec_runtime_copy: the keys'
 * own strings, or the domain's LUT for keys covering most of it), riding
 * the COW the upsert performs anyway.  W64
 * output (runtime ids don't fit narrow file widths); SYM null (id 0)
 * maps to runtime 0 via the position-0 "" reservation.
 * Behavior-neutral today: no FILE-domain dicts exist pre-flip.
 * -------------------------------------------------------------------------- */

static ray_t* dict_sym_keys_to_runtime(ray_t* keys) {
    /* Out-of-range position = corrupt input; it maps to 0 (SYM null)
     * rather than leaking a bogus id into the runtime table. */
    return ray_sym_vec_runtime_copy(keys);
}

/* --------------------------------------------------------------------------
 * dict_write_at — the write of an upsert into a dict header the caller may
 * write (its own copy, or one every reference to which is the caller's).
 *
 * idx is key_atom's position (ray_dict_find_idx), or -1 when it is missing.
 * Existing key: the value cell is replaced, a typed vals vector promoted to
 * RAY_LIST first.  Missing key: the key and the value are appended, vals
 * always promoted to RAY_LIST so the homogeneous typed-vec invariant is not
 * silently broken.  The keys and vals blocks are written by the growing
 * writes, so a shared one is copied first.
 *
 * NULL on success.  On failure an owned error, and d holds the pairs it
 * held: nothing is installed in its slots until every write succeeded, and
 * a value appended before a failed key append is taken back off.
 * -------------------------------------------------------------------------- */

static ray_t* dict_write_at(ray_t* d, ray_t* key_atom, ray_t* val, int64_t idx) {
    ray_t** slots = ray_dict_slots(d);
    ray_t* keys = slots[0];
    ray_t* vals = slots[1];   /* not-a-table */

    /* The growing writes take the input ref on success and answer an owned
     * ref (the same block, or a copy or a grown block, the old one then
     * freed inside the helper), so a slot is overwritten with the answer and
     * the old pointer never released here.  On failure the input is
     * untouched (#1857). */
    if (idx >= 0) {
        if (vals->type == RAY_LIST) {
            ray_t* nv = ray_list_set(vals, idx, val);
            if (!nv || RAY_IS_ERR(nv)) return nv ? nv : ray_error("oom", NULL);
            slots[1] = nv;   /* not-a-table */
            return NULL;
        }
        /* Typed vector path: promote to LIST first, then update. */
        ray_t* lst = promote_vals_to_list(vals);
        if (!lst || RAY_IS_ERR(lst)) return lst ? lst : ray_error("oom", NULL);
        ray_t* nl = ray_list_set(lst, idx, val);
        if (!nl || RAY_IS_ERR(nl)) { ray_release(lst); return nl ? nl : ray_error("oom", NULL); }
        ray_release(vals);
        slots[1] = nl;   /* not-a-table */
        return NULL;
    }

    /* Empty-target adoption: if the dict is empty its keys-vec type was
     * defaulted at construction (e.g. RAY_I64 for `(dict [] [])` from an
     * empty `[]` literal — parse.c:514) and may not match the incoming
     * key atom's type.  The key goes into a keys vec of the correct type so
     * the type-dispatch below succeeds.  Without this,
     * `(concat (dict [] []) (dict [a b] [1 2]))` errors "type". */
    ray_t* nk = NULL;
    if (keys->len == 0 && keys->type != -key_atom->type
        && !(keys->type == RAY_SYM && key_atom->type == -RAY_SYM)) {
        int8_t kt = (int8_t)-key_atom->type;
        nk = (kt == RAY_SYM)
            ? ray_sym_vec_new(RAY_SYM_W64, 0)
            : ray_vec_new(kt, 0);
        if (!nk || RAY_IS_ERR(nk)) return nk ? nk : ray_error("oom", NULL);
    }
    ray_t* kv = nk ? nk : keys;

    /* The key's cell, checked before anything is written. */
    const void* ksrc = NULL;
    int64_t kid = 0;
    float kf = 0;
    if (kv->type == RAY_SYM && key_atom->type == -RAY_SYM) {
        kid = key_atom->i64;
        ksrc = &kid;
        if (!ray_sym_fits(kv->attrs, kid)) {
            /* narrow keys a new symbol does not fit: widened first, before
             * anything is written */
            nk = ray_sym_vec_runtime_copy(kv);
            if (RAY_IS_ERR(nk)) return nk;
            kv = nk;
        }
    } else if (kv->type == RAY_STR && key_atom->type == -RAY_STR) {
        ksrc = key_atom;   /* appended by ray_str_vec_append below */
    } else if (kv->type == RAY_GUID && key_atom->type == -RAY_GUID) {
        ksrc = key_atom->obj ? ray_data(key_atom->obj) : NULL;
        if (!ksrc) {
            if (nk) ray_release(nk);
            return ray_error("type", "dict upsert: guid key has no payload");
        }
    } else if (kv->type == RAY_F32 && key_atom->type == -RAY_F32) {
        /* F32 atoms keep their value in the f64 union slot; the keys vec
         * stores narrower 4-byte floats, so narrow before append (the
         * generic &u8 fallback below would copy the wrong half of the
         * double bit pattern). */
        kf = (float)key_atom->f64;
        ksrc = &kf;
    } else if (kv->type == -key_atom->type) {
        ksrc = &key_atom->u8;
    } else {
        const char* kvt = ray_type_name(kv->type);
        const char* kat = ray_type_name(key_atom->type);
        if (nk) ray_release(nk);
        return ray_error("type", "dict upsert: key type does not match keys vector, got %s key for %s vector",
                         kat, kvt);
    }

    /* The values made a list, then the key, then the value, as an upsert
     * always went (the allocations in that order run faster): the key is
     * taken back by its length alone if the value then fails.  Keys with
     * an index, which the key append may have extended, and strings,
     * whose bytes it may have stored, take the value first: a list append
     * is taken back by its length alone. */
    if (kv->type != RAY_STR && !ray_index_has(kv)) {
        ray_t* lst = vals->type == RAY_LIST ? vals : promote_vals_to_list(vals);
        if (!lst || RAY_IS_ERR(lst)) {
            if (nk) ray_release(nk);
            return lst ? lst : ray_error("oom", NULL);
        }
        ray_t* new_keys = ray_vec_append(kv, ksrc);
        if (!new_keys || RAY_IS_ERR(new_keys)) {
            if (lst != vals) ray_release(lst);
            if (nk) ray_release(nk);
            return new_keys ? new_keys : ray_error("oom", NULL);
        }
        /* the append took kv's ref (the slot's, or nk's) */
        if (!nk) slots[0] = new_keys;
        ray_t* new_vals = ray_list_append(lst, val);
        if (!new_vals || RAY_IS_ERR(new_vals)) {
            if (lst != vals) ray_release(lst);
            if (nk) ray_release(new_keys);
            else new_keys->len--;   /* the key goes back off; the slot's own block */
            return new_vals ? new_vals : ray_error("oom", NULL);
        }
        if (nk) { ray_release(keys); slots[0] = new_keys; }
        if (lst != vals) ray_release(vals);
        slots[1] = new_vals;   /* not-a-table */
        return NULL;
    }

    /* Value first: a list append is taken back by its length alone, where
     * a key append may also have extended an index on the keys. */
    ray_t* lst = vals->type == RAY_LIST ? vals : promote_vals_to_list(vals);
    if (!lst || RAY_IS_ERR(lst)) {
        if (nk) ray_release(nk);
        return lst ? lst : ray_error("oom", NULL);
    }
    ray_t* new_vals = ray_list_append(lst, val);
    if (!new_vals || RAY_IS_ERR(new_vals)) {
        if (lst != vals) ray_release(lst);
        if (nk) ray_release(nk);
        return new_vals ? new_vals : ray_error("oom", NULL);
    }
    /* the append took the slot's ref, and the block may have moved */
    if (lst == vals) slots[1] = new_vals;   /* not-a-table */

    ray_t* new_keys = kv->type == RAY_STR
        ? ray_str_vec_append(kv, ray_str_ptr(key_atom), ray_str_len(key_atom))
        : ray_vec_append(kv, ksrc);
    if (!new_keys || RAY_IS_ERR(new_keys)) {
        if (lst == vals) {
            new_vals->len--;   /* the value goes back off; vals' own block */
            ray_release(val);
        } else {
            ray_release(new_vals);
        }
        if (nk) ray_release(nk);
        return new_keys ? new_keys : ray_error("oom", NULL);
    }
    if (nk) ray_release(keys);
    slots[0] = new_keys;
    if (lst != vals) {
        ray_release(vals);
        slots[1] = new_vals;   /* not-a-table */
    }
    return NULL;
}

/* FILE-domain SYM keys re-expressed in the runtime domain, in d's own keys
 * slot (d writable by the caller).  NULL, or an owned error with d as it
 * was.  See dict_sym_keys_to_runtime. */
static ray_t* dict_keys_to_runtime_in(ray_t* d) {
    ray_t** sl = ray_dict_slots(d);
    ray_t* k0 = sl[0];
    if (!k0 || k0->type != RAY_SYM ||
        ray_sym_vec_domain(k0) == ray_sym_runtime_domain())
        return NULL;
    ray_t* rk = dict_sym_keys_to_runtime(k0);
    if (!rk || RAY_IS_ERR(rk)) return rk ? rk : ray_error("oom", NULL);
    ray_release(k0);
    sl[0] = rk;
    return NULL;
}
/* --------------------------------------------------------------------------
 * ray_sym_vec_runtime_copy — a SYM vector as a new W64 vector of runtime
 * ids, the same symbols: one over a file's vocabulary read through it, a
 * narrow runtime one widened (a symbol past its width then fits).
 *
 * A vector covering most of its vocabulary goes through the vocabulary's
 * runtime lookup table (every symbol interned once, kept with the
 * vocabulary).  A smaller one reads its cells' strings from the file
 * directly (no atom per position, no lock) and interns only those: a few
 * cells of a large vocabulary cost what they hold, not the vocabulary
 * (ray_sym_domain_runtime_ids).  Nulls stay null; a position the
 * vocabulary does not hold becomes the null.  Borrows v; an owned vector
 * or error.
 * -------------------------------------------------------------------------- */

ray_t* ray_sym_vec_runtime_copy(ray_t* v) {
    ray_t* nv = ray_sym_vec_new(RAY_SYM_W64, v->len);
    if (!nv || RAY_IS_ERR(nv)) return nv ? nv : ray_error("oom", NULL);
    int64_t* out = (int64_t*)ray_data(nv);
    int64_t bad;
    if (!ray_sym_domain_runtime_ids(ray_sym_vec_domain(v), ray_data(v), v->attrs, v->len, out, &bad)) {
        ray_release(nv);
        return ray_error("oom", NULL);
    }
    if (RAY_UNLIKELY(bad >= 0))   /* positions the vocabulary does not hold: the null */
        for (int64_t r = bad; r < v->len; r++)
            if (out[r] < 0) out[r] = 0;
    nv->len = v->len;
    if (v->attrs & RAY_ATTR_HAS_NULLS) nv->attrs |= RAY_ATTR_HAS_NULLS;
    return nv;
}

/* --------------------------------------------------------------------------
 * ray_dict_upsert — set d[key_atom] = val.
 *
 * Ownership: consumes `d`; on success the ref is transferred into the
 * returned dict (rc=1).  On error `d` is released.  Does NOT consume
 * `key_atom` or `val` — both are retained internally as needed.
 *
 * The dict is copied when shared (ray_cow), then written by dict_write_at.
 * -------------------------------------------------------------------------- */

ray_t* ray_dict_upsert(ray_t* d, ray_t* key_atom, ray_t* val) {
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("type", "dict upsert: target dict is null");
    if (!val || RAY_IS_ERR(val)) {
        ray_release(d);
        return val ? val : ray_error("type", "dict upsert: value is null");
    }

    /* Empty-target special case: build a fresh dict.  Keys vector type
     * mirrors the key atom's atom type. */
    if (d->type != RAY_DICT) {
        ray_release(d);
        if (!key_atom || RAY_IS_ERR(key_atom))
            return ray_error("type", "dict upsert: key must be an atom, got %s",
                             key_atom ? ray_type_name(key_atom->type) : "null");
        int8_t kt = (int8_t)-key_atom->type;
        ray_t* keys = (kt == RAY_SYM)
            ? ray_sym_vec_new(RAY_SYM_W64, 1)
            : ray_vec_new(kt, 1);
        if (!keys || RAY_IS_ERR(keys)) return keys ? keys : ray_error("oom", NULL);
        ray_t* vals = ray_list_new(1);
        if (!vals || RAY_IS_ERR(vals)) { ray_release(keys); return vals ? vals : ray_error("oom", NULL); }
        ray_t* d2 = ray_dict_new(keys, vals);
        if (!d2 || RAY_IS_ERR(d2)) return d2;
        return ray_dict_upsert(d2, key_atom, val);
    }

    /* COW the dict; the slots remain shared until the writes COW them too.
     * A failed copy keeps d, which this consumes. */
    ray_t* dc = ray_cow(d);
    if (!dc || RAY_IS_ERR(dc)) { ray_release(d); return dc ? dc : ray_error("oom", NULL); }
    d = dc;

    /* Mutation boundary: FILE-domain SYM keys re-express to runtime
     * before the key lookup, so a missing key appends as a runtime id.
     * See dict_sym_keys_to_runtime. */
    ray_t* err = dict_keys_to_runtime_in(d);
    if (!err) err = dict_write_at(d, key_atom, val, dict_find_idx_impl(d, key_atom, true));   /* keys runtime now */
    if (err) { ray_release(d); return err; }
    return d;
}

ray_t* ray_dict_set_at(ray_t* d, int64_t idx, ray_t* val) {
    if (!d || RAY_IS_ERR(d) || d->type != RAY_DICT) {
        if (d && !RAY_IS_ERR(d)) ray_release(d);
        return d && RAY_IS_ERR(d) ? d : ray_error("type", "dict set: target must be a dict");
    }
    if (!val || RAY_IS_ERR(val)) {
        ray_release(d);
        return val ? val : ray_error("type", "dict set: value is null");
    }
    ray_t* vals = ray_dict_vals(d);
    if (!vals || idx < 0 || idx >= vals->len) {
        ray_release(d);
        return ray_error("domain", "dict set: index out of range");
    }
    ray_t* dc = ray_cow(d);
    if (!dc || RAY_IS_ERR(dc)) {
        ray_release(d);
        return dc ? dc : ray_error("oom", NULL);
    }
    d = dc;
    ray_t* err = dict_write_at(d, NULL, val, idx);
    if (err) { ray_release(d); return err; }
    return d;
}

/* --------------------------------------------------------------------------
 * ray_dict_upsert_sole — ray_dict_upsert into the dict itself.
 *
 * For a dict every reference to which is the caller's (the binding of an
 * (alter 'd set k v) or a (set d.k v) shown alone by the caller): the header
 * is written where it lies, never copied, never consumed.  NULL on success;
 * an owned error otherwise, with d holding the pairs it held.
 * -------------------------------------------------------------------------- */

ray_t* ray_dict_upsert_sole(ray_t* d, ray_t* key_atom, ray_t* val) {
    if (!d || RAY_IS_ERR(d) || d->type != RAY_DICT)
        return ray_error("type", "dict upsert: target must be a dict");
    if (!key_atom || RAY_IS_ERR(key_atom) || !ray_is_atom(key_atom))
        return ray_error("type", "dict upsert: key must be an atom");
    if (!val || RAY_IS_ERR(val)) return ray_error("type", "dict upsert: value is null");
    ray_t* err = dict_keys_to_runtime_in(d);
    if (err) return err;
    return dict_write_at(d, key_atom, val, dict_find_idx_impl(d, key_atom, true));   /* keys runtime now */
}

/* --------------------------------------------------------------------------
 * ray_sympos — symbol id -> its first position and how many times it came.
 *
 * Matching the names of a wide row (a dict row's keys, a table's columns)
 * against a table's columns scanned one list per name: quadratic in the
 * width.  One map per call answers each name in constant time, with the
 * first position a scan finds and the count a scan would make.
 * -------------------------------------------------------------------------- */

bool ray_sympos_init(ray_sympos_t* m, int64_t n) {
    m->blk = NULL;
    m->n = 0;
    if (n <= RAY_SYMPOS_SCAN) {
        /* A narrow row: the names in order in the struct, scanned, which
         * costs less than hashing them. */
        m->ids = m->inl;
        m->pos = m->ids + RAY_SYMPOS_SCAN;
        m->cnt = m->pos + RAY_SYMPOS_SCAN;
        m->mask = 0;
        return true;
    }
    uint64_t cap = 16;
    while (cap < (uint64_t)n * 2) cap <<= 1;
    m->blk = ray_alloc(cap * 3 * sizeof(int64_t));
    if (!m->blk || RAY_IS_ERR(m->blk)) { ray_error_free(m->blk); m->blk = NULL; return false; }
    m->ids = (int64_t*)ray_data(m->blk);
    m->pos = m->ids + cap;
    m->cnt = m->pos + cap;
    memset(m->pos, 0xff, cap * sizeof(int64_t));   /* -1: empty */
    m->mask = cap - 1;
    return true;
}

void ray_sympos_free(ray_sympos_t* m) {
    if (m->blk) ray_free(m->blk);
    m->blk = NULL;
}

void ray_sympos_add_hashed(ray_sympos_t* m, int64_t id, int64_t p) {
    for (uint64_t j = ray_hash_i64(id) & m->mask;; j = (j + 1) & m->mask) {
        if (m->pos[j] < 0) { m->ids[j] = id; m->pos[j] = p; m->cnt[j] = 1; return; }
        if (m->ids[j] == id) { m->cnt[j]++; return; }
    }
}

int64_t ray_sympos_find_hashed(const ray_sympos_t* m, int64_t id, int64_t* count) {
    for (uint64_t j = ray_hash_i64(id) & m->mask;; j = (j + 1) & m->mask) {
        if (m->pos[j] < 0) { if (count) *count = 0; return -1; }
        if (m->ids[j] == id) { if (count) *count = m->cnt[j]; return m->pos[j]; }
    }
}

/* --------------------------------------------------------------------------
 * ray_dict_merge — (concat a b) on two dicts.
 *
 * b's pairs upserted, in b's order, into a copy of a: a key of b found in
 * the merge so far (a's keys, then the keys b added) has its value
 * replaced, a missing one is appended.  Upserting pair by pair found each
 * key by a scan of the keys so far, quadratic in the sizes.  Keys are still
 * found by that scan (ray_dict_find_idx), or by the keys' hash index when
 * they carry one.  Without an index:
 *   - integer, temporal and symbol keys take the range of the merge's keys
 *     in one pass once a second key is found missing, one of the missing
 *     keys lay outside the left keys' first and last cells and the keys
 *     appended, and keys still to come could repay the pass (two for
 *     8-byte keys, whose pass costs about two scans, else one): a key
 *     outside the range is known absent with no scan, so misses past the
 *     keys' values cost about four scans in all.  Keys that are all found,
 *     one missing, or missing between those cells (as in sorted keys) pay
 *     nothing for it;
 *   - for keys that compare by their bits (those and strings) the scans
 *     hand over to a hash of the keys of b still to place once they have
 *     cost as much as one walk of the keys, each scan reads more cells
 *     than a lookup in the hash costs, and the keys still to place would
 *     cost as much as the walk again at the scans' rate so far.  The keys b appended
 *     are walked then; a's keys only as far as a key asks for them, so
 *     keys found near the front stop the walk early.  The keys b appends
 *     later take their positions as they go in.  The hash holds b's keys
 *     only, and a merge is linear where the scans were quadratic.
 * Any other kind, and a null integer key, stays with the scan.
 * The writes are the upsert's, so value types, key order and duplicate
 * keys come out as they did.
 *
 * Borrows a and b; an owned result (a itself, retained, when b is empty).
 * -------------------------------------------------------------------------- */

/* One walk of the keys hashes each cell where a scan compares it: its cost
 * in scans of the same keys, by key type (a narrow cell compares faster,
 * a string cell slower); the merge doubles it while the keys fit in cache.
 * Measured on release builds, rounded up. */
/* A key looked up in the hash costs about as much as a scan of this many
 * cells: keys found in fewer stay with the scan.  Up to DICT_MERGE_SMALL
 * keys the merge only scans. */
#define DICT_MERGE_PROBE 64
#define DICT_MERGE_SMALL 64

static int64_t dict_merge_walk_scans(int8_t t) {
    switch (t) {
        case RAY_I16:                               return 48;
        case RAY_I32: case RAY_DATE: case RAY_TIME: return 32;
        case RAY_SYM:                               return 40;
        case RAY_STR:                               return 8;
        default:                                    return 24;
    }
}

static bool dict_bmap_type(int8_t t) {
    switch (t) {
        case RAY_SYM: case RAY_STR:
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:
        case RAY_I32: case RAY_DATE: case RAY_TIME: case RAY_I16:
            return true;
        default:
            return false;
    }
}

/* The hash of cell i of vector v (keys of a hashed type), its bits (or its
 * bytes for a string) for the equality test, and whether it is an integer
 * null, which the hash leaves to the scan. */
static uint64_t dict_bmap_cell(ray_t* v, int64_t i, int64_t* bits,
                               const char** sp, size_t* sl, bool* inull) {
    const void* base = ray_data(v);
    *inull = false;
    switch (v->type) {
        case RAY_SYM: *bits = ray_read_sym(base, i, RAY_SYM, v->attrs); break;
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:
            *bits = ((const int64_t*)base)[i]; *inull = *bits == NULL_I64; break;
        case RAY_I32: case RAY_DATE: case RAY_TIME:
            *bits = ((const int32_t*)base)[i]; *inull = *bits == NULL_I32; break;
        case RAY_I16:
            *bits = ((const int16_t*)base)[i]; *inull = *bits == NULL_I16; break;
        case RAY_STR: {
            size_t n = 0;
            const char* p = ray_str_vec_get(v, i, &n);
            *sp = p ? p : "";
            *sl = p ? n : 0;
            return ray_hash_bytes(*sp, *sl);
        }
        default: *bits = 0; break;
    }
    return ray_hash_i64(*bits);
}

/* The merge's cold helpers stay out of its loop, which they would bloat
 * (a merge of a few keys paid for the larger loop). */
#if defined(_MSC_VER)
#define DICT_NOINLINE __declspec(noinline)
#else
#define DICT_NOINLINE __attribute__((noinline))
#endif

/* The keys of b still to place, distinct: slot -> (b's index of the key + 1,
 * the key's position in the merge or -1).  head: the cells the merge took
 * from a, walked lazily from hpos; the cells after it, which b appended,
 * were walked when the hash was built.  unplaced: keys with no position. */
typedef struct {
    ray_t*   blk;
    int64_t* bi;
    int64_t* pos;
    uint64_t mask;
    int64_t  head, hpos, unplaced;
} dict_bmap_t;

/* The slot of v's cell i in m (an empty slot when absent); -1 for an
 * integer null, which the scan finds. */
static int64_t dict_bmap_slot(const dict_bmap_t* m, ray_t* bk, ray_t* v, int64_t i) {
    int64_t bits = 0; const char* sp = NULL; size_t sl = 0; bool inull;
    uint64_t j = dict_bmap_cell(v, i, &bits, &sp, &sl, &inull) & m->mask;
    if (inull) return -1;
    for (;; j = (j + 1) & m->mask) {
        if (!m->bi[j]) return (int64_t)j;
        int64_t ebits = 0; const char* ep = NULL; size_t el = 0; bool en;
        dict_bmap_cell(bk, m->bi[j] - 1, &ebits, &ep, &el, &en);
        if (v->type == RAY_STR ? (el == sl && memcmp(ep, sp, sl) == 0) : ebits == bits)
            return (int64_t)j;
    }
}

/* Key cell i of the merge walked: a key of b still unplaced is placed. */
static inline void dict_bmap_visit(dict_bmap_t* m, ray_t* bk, ray_t* keys, int64_t i) {
    int64_t j = dict_bmap_slot(m, bk, keys, i);
    if (j >= 0 && m->bi[j] && m->pos[j] < 0) { m->pos[j] = i; m->unplaced--; }
}

/* b's keys from `from` on hashed, and the cells b appended to the merge
 * (after `head`) walked: a key b appended is in no cell of a, so its
 * position there is its first.  a's cells are walked as keys ask for them
 * (dict_bmap_place).  False: out of memory, the caller scans instead. */
DICT_NOINLINE static bool dict_bmap_build(dict_bmap_t* m, ray_t* bk, int64_t from,
                            ray_t* keys, int64_t head) {
    int64_t bn = bk->len - from;
    uint64_t cap = 16;
    while (cap < (uint64_t)bn * 2) cap <<= 1;
    m->blk = ray_alloc(cap * 2 * sizeof(int64_t));
    if (!m->blk || RAY_IS_ERR(m->blk)) { ray_error_free(m->blk); m->blk = NULL; return false; }
    m->bi = (int64_t*)ray_data(m->blk);
    m->pos = m->bi + cap;
    m->mask = cap - 1;
    m->head = head;
    m->hpos = 0;
    m->unplaced = 0;
    memset(m->bi, 0, cap * sizeof(int64_t));
    for (int64_t i = from; i < bk->len; i++) {
        int64_t j = dict_bmap_slot(m, bk, bk, i);
        if (j >= 0 && !m->bi[j]) { m->bi[j] = i + 1; m->pos[j] = -1; m->unplaced++; }
    }
    for (int64_t i = head; i < keys->len && m->unplaced; i++) dict_bmap_visit(m, bk, keys, i);
    return true;
}

/* a's cells walked on until slot j's key is placed, or none is left to
 * place, or a is walked whole: keys found near the front stop the walk
 * early.  The first cell of a key is where the walk meets it first. */
DICT_NOINLINE static void dict_bmap_place(dict_bmap_t* m, ray_t* bk, ray_t* keys, int64_t j) {
    while (m->pos[j] < 0 && m->hpos < m->head && m->unplaced)
        dict_bmap_visit(m, bk, keys, m->hpos++);
}

/* Integer and symbol keys are compared by their bits; their range lets a
 * key outside it be known absent without a scan.  dict_keys_range gives the
 * least and greatest non-null cells of keys in *mn / *mx (with none, the
 * null alone, which no ranged key equals).  A null cell is its type's least
 * value: for the least, cells are taken unsigned less one past the null,
 * which puts the null last and keeps the others' order; the greatest needs
 * no test.  A plain min/max pass, which the compiler vectorizes; 8-byte
 * cells are read four at a time, which runs about twice as fast where
 * 8-byte vector compares are slow (no AVX-512). */
/* A key atom of keys type t (non-null) as the range compares it. */
static inline int64_t dict_atom_bits(ray_t* k, int8_t t) {
    return t == RAY_I32 || t == RAY_DATE || t == RAY_TIME ? k->i32
         : t == RAY_I16 ? k->i16 : k->i64;
}

/* Cell i of keys as the range compares it, in *x; false for a null cell. */
static bool dict_cell_bits(ray_t* keys, int64_t i, int64_t* x) {
    const void* d = ray_data(keys);
    switch (keys->type) {
        case RAY_SYM: *x = ray_read_sym(d, i, RAY_SYM, keys->attrs); return *x != 0;
        case RAY_I32: case RAY_DATE: case RAY_TIME:
            *x = ((const int32_t*)d)[i]; return *x != NULL_I32;
        case RAY_I16: *x = ((const int16_t*)d)[i]; return *x != NULL_I16;
        default: *x = ((const int64_t*)d)[i]; return *x != NULL_I64;
    }
}

static bool dict_range_type(int8_t t) {
    switch (t) {
        case RAY_SYM:
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:
        case RAY_I32: case RAY_DATE: case RAY_TIME: case RAY_I16:
            return true;
        default:
            return false;
    }
}

#define DICT_KEYS_RANGE64(NULLV) do {                                    \
        const int64_t* c = (const int64_t*)ray_data(keys);                \
        uint64_t lo = (uint64_t)-1; int64_t hi = (NULLV);                 \
        int64_t i = 0;                                                    \
        for (; i + 4 <= n; i += 4)                                        \
            for (int k = 0; k < 4; k++) {                                 \
                int64_t x = c[i + k];                                     \
                uint64_t y = (uint64_t)x - (uint64_t)(NULLV) - 1u;        \
                if (y < lo) lo = y;                                       \
                if (x > hi) hi = x;                                       \
            }                                                             \
        for (; i < n; i++) {                                              \
            int64_t x = c[i];                                             \
            uint64_t y = (uint64_t)x - (uint64_t)(NULLV) - 1u;            \
            if (y < lo) lo = y;                                           \
            if (x > hi) hi = x;                                           \
        }                                                                 \
        *mn = (int64_t)(lo + (uint64_t)(NULLV) + 1u); *mx = hi;           \
        return;                                                           \
    } while (0)

#define DICT_KEYS_RANGE(T, U, NULLV) do {                                \
        const T* c = (const T*)ray_data(keys);                            \
        U lo = (U)-1; T hi = (NULLV);                                     \
        for (int64_t i = 0; i < n; i++) {                                 \
            T x = c[i];                                                   \
            U y = (U)((U)x - (U)(NULLV) - 1u);                            \
            lo = y < lo ? y : lo;                                         \
            hi = x > hi ? x : hi;                                         \
        }                                                                 \
        *mn = (int64_t)(T)(U)(lo + (U)(NULLV) + 1u); *mx = (int64_t)hi;   \
        return;                                                           \
    } while (0)

DICT_NOINLINE static void dict_keys_range(ray_t* keys, int64_t* mn, int64_t* mx) {
    int64_t n = keys->len;
    switch (keys->type) {
        case RAY_SYM:
            switch (keys->attrs & RAY_SYM_W_MASK) {
                case RAY_SYM_W8:  DICT_KEYS_RANGE(uint8_t, uint8_t, 0);
                case RAY_SYM_W16: DICT_KEYS_RANGE(uint16_t, uint16_t, 0);
                case RAY_SYM_W32: DICT_KEYS_RANGE(uint32_t, uint32_t, 0);
                default:          DICT_KEYS_RANGE64(0);
            }
            return;
        case RAY_I32: case RAY_DATE: case RAY_TIME: DICT_KEYS_RANGE(int32_t, uint32_t, NULL_I32);
        case RAY_I16: DICT_KEYS_RANGE(int16_t, uint16_t, NULL_I16);
        default:      DICT_KEYS_RANGE64(NULL_I64);
    }
}
#undef DICT_KEYS_RANGE
#undef DICT_KEYS_RANGE64

/* The merge's state for the range and the hash (see ray_dict_merge).  The
 * steps that read most of it run out of the loop, which then holds a few
 * counters in registers: a merge of a few hundred keys paid for the
 * spills of the whole state on every key. */
typedef struct {
    dict_bmap_t m;
    bool mapped, mappable, indexed, rknown, rtype;
    int8_t kt;
    size_t wcell;
    /* work: the scans' cells read so far, over `scanned` keys; wlow: a
     * bound below the walk's cost, under which the hand-over is not
     * weighed; head: the cells the merge took from a */
    int64_t work, scanned, wscans, wlow, head;
    /* rmin..rmax: the range of the merge's keys (rknown); rmiss: the keys
     * found missing by a scan so far, rout: those of them outside slo..shi,
     * the left keys' first and last cells and the keys appended (slo >
     * shi: none) */
    int64_t rmin, rmax, rmiss, rout, slo, shi;
} dict_merge_t;

/* Keys first past the few, or of a type the keys took: what the range and
 * the walk need of them. */
DICT_NOINLINE static void dict_merge_type(dict_merge_t* st, ray_t* keys) {
    int8_t kt = keys->type;
    st->kt = kt;
    st->rknown = false;
    st->rtype = !st->indexed && dict_range_type(kt);
    st->wscans = dict_merge_walk_scans(kt);
    st->wcell = kt == RAY_STR ? 16 : ray_sym_elem_size(kt, keys->attrs);
    st->wlow = st->wscans * keys->len;
    st->slo = 1; st->shi = 0;
    int64_t e0, e1;
    if (st->rtype && st->head > 0 && st->head <= keys->len &&
        dict_cell_bits(keys, 0, &e0) && dict_cell_bits(keys, st->head - 1, &e1)) {
        st->slo = e0 < e1 ? e0 : e1;
        st->shi = e0 < e1 ? e1 : e0;
    }
}

/* A key k a scan found missing, now appended to keys, the range not taken:
 * a second key found missing, one of them outside the span, with `left`
 * keys still to come to repay it, takes the range in one pass (over keys
 * with k: the range before it, widened by it); else k widens the span. */
DICT_NOINLINE static void dict_merge_missed(dict_merge_t* st, ray_t* keys, ray_t* k,
                                            int64_t left) {
    if (k->type != -st->kt || RAY_ATOM_IS_NULL(k)) return;
    int64_t kv = dict_atom_bits(k, st->kt);
    st->rmiss++;
    if (kv < st->slo || kv > st->shi) st->rout++;
    if (st->rmiss >= 2 && st->rout >= 1 && left >= (st->wcell == 8 ? 2 : 1)) {
        dict_keys_range(keys, &st->rmin, &st->rmax);
        st->rknown = true;
    } else if (st->slo > st->shi) {
        st->slo = st->shi = kv;
    } else if (kv < st->slo) {
        st->slo = kv;
    } else if (kv > st->shi) {
        st->shi = kv;
    }
}

/* After key i of bk went in: hand over to a hash of b's keys still to place
 * when the scans have cost one walk of the keys, each scan read more than a
 * lookup costs, and the keys still to place would cost the walk again at
 * the scans' rate. */
DICT_NOINLINE static void dict_merge_handover(dict_merge_t* st, ray_t* bk, ray_t* keys,
                                              int64_t i) {
    if (keys->len <= DICT_MERGE_SMALL || keys->type != bk->type || keys->type != st->kt)
        return;
    /* twice the scans while the keys fit in cache, where a scan is not
     * held up by memory */
    int64_t walk = st->wscans * keys->len *
                   ((size_t)keys->len * st->wcell < ((size_t)4 << 20) ? 2 : 1);
    /* per key: cells a scan read (a division, so only past the walk) */
    if (st->scanned > 0 && st->work >= walk && st->work >= DICT_MERGE_PROBE * st->scanned &&
        (bk->len - i - 1) * (st->work / st->scanned) >= walk &&
        !(st->mapped = dict_bmap_build(&st->m, bk, i + 1, keys, st->head)))
        st->mappable = false;   /* no room for the hash: scans throughout */
    /* not weighed again below the walk: it grows with the keys, unless
     * the keys still to come could leave the cache, which halves it */
    if ((size_t)(keys->len + bk->len - i - 1) * st->wcell < ((size_t)4 << 20)) {
        if (walk > st->wlow) st->wlow = walk;
    } else if (st->wscans * keys->len > st->wlow) {
        st->wlow = st->wscans * keys->len;
    }
}

/* Key i of bk as concat always made it: a list's cell, a symbol's id or an
 * integer's bits in *st, any other cell boxed (*owned).  NULL on oom. */
static inline ray_t* dict_merge_key(ray_t* bk, int64_t i, ray_t* st, bool* owned) {
    *owned = false;
    if (bk->type == RAY_LIST) return ((ray_t**)ray_data(bk))[i];
    if (bk->type == RAY_SYM) {
        st->type = -RAY_SYM;
        st->i64  = ray_read_sym(ray_data(bk), i, RAY_SYM, bk->attrs);
        return st;
    }
    if (bk->type == RAY_I64 || bk->type == RAY_TIMESTAMP) {
        st->type = -bk->type;
        st->i64  = ((int64_t*)ray_data(bk))[i];
        return st;
    }
    int alloc = 0;
    ray_t* k = collection_elem(bk, i, &alloc);
    if (!k || RAY_IS_ERR(k)) {   /* never a NULL key (#1851) */
        ray_error_free(k);       /* made by collection_elem, owned here */
        return NULL;
    }
    *owned = alloc;
    return k;
}

/* The pairs of b written into out one by one, each found and written as an
 * upsert does: the merge where neither the range nor the hash can pay off.
 * NULL, or an owned error. */
DICT_NOINLINE static ray_t* dict_merge_plain(ray_t* out, ray_t* bk, ray_t* bv) {
    for (int64_t i = 0; i < bk->len; i++) {
        ray_t k_storage; memset(&k_storage, 0, sizeof(k_storage));
        bool k_owned;
        ray_t* k = dict_merge_key(bk, i, &k_storage, &k_owned);
        if (!k) return ray_error("oom", NULL);
        ray_t* v;
        int va = 0;
        if (bv->type == RAY_LIST) v = ((ray_t**)ray_data(bv))[i];
        else v = collection_elem(bv, i, &va);
        if (!v || RAY_IS_ERR(v)) {
            ray_error_free(v);
            if (k_owned) ray_release(k);
            return ray_error("oom", NULL);
        }
        ray_t* err = dict_write_at(out, k, v, ray_dict_find_idx(out, k));
        if (k_owned) ray_release(k);
        if (va) ray_release(v);
        if (err) return err;
    }
    return NULL;
}

/* Pairs of b from i on, while there is no hash and no range: each key
 * found by the scan and written, the scans and the missing keys counted,
 * the hand-over weighed past its bound (a few keys: the scan, no more).
 * The index of the next pair; *err an owned error on failure. */
DICT_NOINLINE static int64_t dict_merge_quiet(dict_merge_t* st, ray_t* out, ray_t* bk,
                                              ray_t* bv, int64_t i, ray_t** err) {
    int64_t bn = bk->len;
    int64_t work = st->work, scanned = st->scanned;
    for (; i < bn && !st->mapped && !st->rknown; i++) {
        ray_t k_storage; memset(&k_storage, 0, sizeof(k_storage));
        bool k_owned;
        ray_t* k = dict_merge_key(bk, i, &k_storage, &k_owned);
        if (!k) { *err = ray_error("oom", NULL); break; }
        ray_t* v;
        int va = 0;
        if (bv->type == RAY_LIST) v = ((ray_t**)ray_data(bv))[i];
        else v = collection_elem(bv, i, &va);
        if (!v || RAY_IS_ERR(v)) {
            ray_error_free(v);
            if (k_owned) ray_release(k);
            *err = ray_error("oom", NULL);
            break;
        }
        ray_t* keys = ray_dict_slots(out)[0];
        if (keys->len > DICT_MERGE_SMALL && keys->type != st->kt) dict_merge_type(st, keys);
        int64_t ix = ray_dict_find_idx(out, k);
        work += ix >= 0 ? ix + 1 : keys->len; scanned++;
        bool rk = ix < 0 && st->rtype && keys->type == st->kt;
        *err = dict_write_at(out, k, v, ix);
        if (!*err && rk) {
            /* a key found missing between the span's ends, none outside it
             * so far: counted, nothing else changes (a null key is never
             * inside: the span holds no null) */
            int64_t x;
            if (st->rout == 0 && k->type == -st->kt &&
                (x = dict_atom_bits(k, st->kt)) >= st->slo && x <= st->shi)
                st->rmiss++;
            else
                dict_merge_missed(st, ray_dict_slots(out)[0], k, bn - i - 1);
        }
        if (!*err && st->mappable && work >= st->wlow) {
            st->work = work; st->scanned = scanned;
            dict_merge_handover(st, bk, ray_dict_slots(out)[0], i);
        }
        if (k_owned) ray_release(k);
        if (va) ray_release(v);
        if (*err) break;
    }
    st->work = work; st->scanned = scanned;
    return i;
}

ray_t* ray_dict_merge(ray_t* a, ray_t* b) {
    ray_retain(a);
    ray_t* bk = ray_dict_keys(b);
    ray_t* bv = ray_dict_vals(b);
    if (!bk || !bv || bk->len == 0) return a;
    int64_t bn = bk->len;

    /* a private copy: the writes copy a's keys and values on first touch */
    ray_t* out = ray_cow(a);
    if (!out || RAY_IS_ERR(out)) { ray_release(a); return out ? out : ray_error("oom", NULL); }
    ray_t* err = dict_keys_to_runtime_in(out);
    if (err) { ray_release(out); return err; }

    /* neither the range nor the hash can pay off: one or two keys of b,
     * keys that stay few (a scan of them costs about what the counts do),
     * or fewer than 32 keys of b (the hash needs more) whose scans the
     * range could save hold fewer than 2048 cells (less than its
     * bookkeeping costs): each pair found and written, as an upsert does */
    int64_t alen = ray_dict_slots(out)[0]->len;
    if (bn <= 2 || alen + bn <= 2 * DICT_MERGE_SMALL || (bn < 32 && (bn - 3) * alen < 2048)) {
        err = dict_merge_plain(out, bk, bv);
        if (err) { ray_release(out); return err; }
        return out;
    }

    /* b's keys are hashed when that pays (above).  Indexed keys are found
     * by their index, never scanned here or walked.  The keys' type is
     * taken past the few keys (an empty dict's keys take the first key's
     * type). */
    dict_merge_t st;
    memset(&st, 0, sizeof(st));
    st.indexed = ray_index_has(ray_dict_slots(out)[0]);
    st.mappable = dict_bmap_type(bk->type) && !st.indexed;
    st.head = ray_dict_slots(out)[0]->len;
    st.kt = -1;
    st.wlow = INT64_MAX;
    st.rmax = -1;
    st.slo = 1;
    for (int64_t i = 0; i < bn; ) {
        if (!st.mapped && !st.rknown) {
            i = dict_merge_quiet(&st, out, bk, bv, i, &err);
            if (err) break;
            continue;
        }
        /* the hash, or the range taken */
        ray_t k_storage; memset(&k_storage, 0, sizeof(k_storage));
        bool k_owned;
        ray_t* k = dict_merge_key(bk, i, &k_storage, &k_owned);
        if (!k) { err = ray_error("oom", NULL); break; }
        /* v: borrowed from a list, or boxed here (owned; the write retains
         * its own reference, so the box is released after) */
        ray_t* v;
        int va = 0;
        if (bv->type == RAY_LIST) v = ((ray_t**)ray_data(bv))[i];
        else v = collection_elem(bv, i, &va);
        if (!v || RAY_IS_ERR(v)) {
            ray_error_free(v);
            if (k_owned) ray_release(k);
            err = ray_error("oom", NULL);
            break;
        }
        ray_t* keys = ray_dict_slots(out)[0];
        if (keys->type != st.kt) dict_merge_type(&st, keys);
        int64_t j = st.mapped ? dict_bmap_slot(&st.m, bk, bk, i) : -1;
        int64_t idx;
        bool ranged = false;   /* kv: its bits, against the range */
        int64_t kv = 0;
        bool absent = false;
        if (st.rknown && st.rtype && k->type == -st.kt && !RAY_ATOM_IS_NULL(k)) {
            ranged = true;
            kv = dict_atom_bits(k, st.kt);
            absent = kv < st.rmin || kv > st.rmax;
        }
        if (j >= 0) {
            if (st.m.pos[j] < 0 && !absent) dict_bmap_place(&st.m, bk, keys, j);
            idx = st.m.pos[j];
        } else if (absent) {
            idx = -1;   /* outside every key: no scan */
        } else {
            idx = ray_dict_find_idx(out, k);
            st.work += idx >= 0 ? idx + 1 : keys->len; st.scanned++;
        }
        int8_t kt0 = keys->type;
        err = dict_write_at(out, k, v, idx);
        keys = ray_dict_slots(out)[0];
        if (!err && idx < 0) {
            if (j >= 0) { st.m.pos[j] = keys->len - 1; st.m.unplaced--; }   /* where the key went in */
            if (keys->type != kt0) {
                st.rknown = false;   /* an empty dict's keys took the key's type */
            } else if (ranged) {
                if (kv < st.rmin) st.rmin = kv;
                if (kv > st.rmax) st.rmax = kv;
            }
        }
        if (!err && !st.mapped && st.mappable && st.work >= st.wlow)
            dict_merge_handover(&st, bk, keys, i);
        if (k_owned) ray_release(k);
        if (va) ray_release(v);
        if (err) break;
        i++;
    }
    if (st.m.blk) ray_free(st.m.blk);
    if (err) { ray_release(out); return err; }
    return out;
}

/* --------------------------------------------------------------------------
 * ray_dict_remove — drop the (key, val) pair if present.
 *
 * Ownership: consumes `d`; transferred into the returned dict.  If the
 * key isn't present, returns the input unchanged (one-ref transferred).
 * -------------------------------------------------------------------------- */

ray_t* ray_dict_remove(ray_t* d, ray_t* key_atom) {
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("type", "dict remove: target dict is null");
    if (d->type != RAY_DICT) {
        const char* dt = ray_type_name(d->type);
        ray_release(d);
        return ray_error("type", "dict remove: target must be a dict, got %s", dt);
    }

    int64_t idx = ray_dict_find_idx(d, key_atom);
    if (idx < 0) return d;

    ray_t* dc = ray_cow(d);   /* a failed copy keeps d: consumed here */
    if (!dc || RAY_IS_ERR(dc)) { ray_release(d); return dc ? dc : ray_error("oom", NULL); }
    d = dc;

    ray_t** slots = ray_dict_slots(d);
    ray_t* keys = slots[0];
    ray_t* vals = slots[1];   /* not-a-table */

    /* Promote typed-vector vals to LIST so we can remove uniformly. */
    if (vals->type != RAY_LIST) {
        ray_t* lst = promote_vals_to_list(vals);
        if (!lst || RAY_IS_ERR(lst)) { ray_release(d); return lst ? lst : ray_error("oom", NULL); }
        ray_release(vals);
        slots[1] = lst;   /* not-a-table */
        vals = lst;
    }

    /* Drop key element by slicing (build a smaller vec without idx). */
    int64_t n = keys->len;
    ray_t* new_keys = NULL;
    if (keys->type == RAY_LIST) {
        new_keys = ray_list_new(n - 1);
    } else if (keys->type == RAY_SYM) {
        new_keys = ray_sym_vec_new(keys->attrs & RAY_SYM_W_MASK, n - 1);
    } else if (keys->type == RAY_STR) {
        new_keys = ray_vec_new(RAY_STR, n - 1);
    } else {
        new_keys = ray_vec_new(keys->type, n - 1);
    }
    if (!new_keys || RAY_IS_ERR(new_keys)) { ray_release(d); return new_keys ? new_keys : ray_error("oom", NULL); }

    /* Copy keys[0..idx-1] then keys[idx+1..n-1] into new_keys. */
    if (keys->type == RAY_LIST) {
        ray_t** ks = (ray_t**)ray_data(keys);
        for (int64_t i = 0; i < n; i++) {
            if (i == idx) continue;
            ray_t* nk = ray_list_append(new_keys, ks[i]);
            if (!nk || RAY_IS_ERR(nk)) { ray_release(new_keys); ray_release(d); return nk ? nk : ray_error("oom", NULL); }
            new_keys = nk;
        }
    } else if (keys->type == RAY_STR) {
        for (int64_t i = 0; i < n; i++) {
            if (i == idx) continue;
            size_t slen = 0;
            const char* sp = ray_str_vec_get(keys, i, &slen);
            ray_t* nk = ray_str_vec_append(new_keys, sp ? sp : "", sp ? slen : 0);
            if (!nk || RAY_IS_ERR(nk)) { ray_release(new_keys); ray_release(d); return nk ? nk : ray_error("oom", NULL); }
            new_keys = nk;
        }
    } else if (keys->type == RAY_SYM) {
        uint8_t aw = keys->attrs & RAY_SYM_W_MASK;
        void* sb = ray_data(keys);
        for (int64_t i = 0; i < n; i++) {
            if (i == idx) continue;
            int64_t sid = ray_read_sym(sb, i, RAY_SYM, aw);
            ray_t* nk = ray_vec_append(new_keys, &sid);
            if (!nk || RAY_IS_ERR(nk)) { ray_release(new_keys); ray_release(d); return nk ? nk : ray_error("oom", NULL); }
            new_keys = nk;
        }
        /* Key ids copied verbatim — resolve over the source keys' domain. */
        ray_sym_vec_adopt_domain(new_keys, keys);
    } else {
        uint8_t esz = ray_sym_elem_size(keys->type, keys->attrs);
        const uint8_t* base = (const uint8_t*)ray_data(keys);
        for (int64_t i = 0; i < n; i++) {
            if (i == idx) continue;
            ray_t* nk = ray_vec_append(new_keys, base + (size_t)i * esz);
            if (!nk || RAY_IS_ERR(nk)) { ray_release(new_keys); ray_release(d); return nk ? nk : ray_error("oom", NULL); }
            new_keys = nk;
        }
    }
    slots[0] = new_keys;
    ray_release(keys);

    /* Drop vals[idx] from the LIST. */
    vals = ray_cow(vals);
    if (!vals || RAY_IS_ERR(vals)) { ray_release(d); return vals; }
    slots[1] = vals;   /* not-a-table */
    ray_t** vslots = (ray_t**)ray_data(vals);
    if (vslots[idx]) ray_release(vslots[idx]);
    for (int64_t i = idx; i + 1 < vals->len; i++) vslots[i] = vslots[i + 1];
    vals->len -= 1;

    return d;
}

/* --------------------------------------------------------------------------
 * Duplicate and empty names (#2607)
 *
 * An open-addressed set of indices, sized to twice the count; a few items
 * are compared pairwise instead.  Fixed-width keys compare by one 64-bit
 * value each: the cell itself, a float made canonical so that it meets
 * what a lookup meets (every NaN is the null, -0.0 is 0.0).  Any other
 * key is compared as an atom, as a list's keys are found (atom_eq).
 * -------------------------------------------------------------------------- */

#define NAMES_PAIRWISE 8

/* A cell of a fixed-width keys vector as a 64-bit value; false when the
 * kind has none (strings, guids, lists). */
static inline bool key_cell_bits(ray_t* keys, const void* base, int64_t i, uint64_t* out) {
    switch (keys->type) {
    case RAY_SYM:
        switch (keys->attrs & RAY_SYM_W_MASK) {
        case RAY_SYM_W8:  *out = ((const uint8_t*)base)[i];  return true;
        case RAY_SYM_W16: *out = ((const uint16_t*)base)[i]; return true;
        case RAY_SYM_W32: *out = ((const uint32_t*)base)[i]; return true;
        default:          *out = (uint64_t)((const int64_t*)base)[i]; return true;
        }
    case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:
        *out = (uint64_t)((const int64_t*)base)[i]; return true;
    case RAY_I32: case RAY_DATE: case RAY_TIME:
        *out = (uint32_t)((const int32_t*)base)[i]; return true;
    case RAY_I16:
        *out = (uint16_t)((const int16_t*)base)[i]; return true;
    case RAY_BOOL: case RAY_U8:
        *out = ((const uint8_t*)base)[i]; return true;
    /* floats judged on their bits, as the release build may fold float
     * arithmetic on zeros: every NaN one value, -0 the same as +0 */
    case RAY_F64: {
        uint64_t b;
        memcpy(&b, (const double*)base + i, sizeof b);
        if ((b & 0x7FFFFFFFFFFFFFFFULL) > 0x7FF0000000000000ULL) b = UINT64_MAX;
        else if ((b << 1) == 0) b = 0;
        *out = b;
        return true;
    }
    case RAY_F32: {
        uint32_t b;
        memcpy(&b, (const float*)base + i, sizeof b);
        if ((b & 0x7FFFFFFFu) > 0x7F800000u) *out = UINT64_MAX;
        else *out = (uint32_t)(b << 1) == 0 ? 0 : b;
        return true;
    }
    default:
        return false;
    }
}

/* One value into the open-address set `vals` (0 marks a free slot, the
 * value 0 itself is kept in *zero): true when it was already there. */
static inline bool bits_seen(uint64_t* vals, size_t mask, int shift, bool* zero, uint64_t v) {
    if (v == 0) { if (*zero) return true; *zero = true; return false; }
    size_t s = (size_t)((v * 0x9E3779B97F4A7C15ULL) >> shift);
    for (;; s = (s + 1) & mask) {
        if (vals[s] == v) return true;
        if (!vals[s]) { vals[s] = v; return false; }
    }
}

/* The first of n 64-bit values equal to an earlier one: its index, -1 when
 * none is, -2 when the set could not be made.  With `zero_empty`, a 0 is an
 * empty name: the first one's index goes to *empty and the answer is -1. */
static int64_t bits_first_dup(ray_t* keys, const void* base, const int64_t* ids,
                              int64_t n, bool zero_empty, int64_t* empty) {
    *empty = -1;
    if (n <= NAMES_PAIRWISE) {
        uint64_t v[NAMES_PAIRWISE] = {0};
        for (int64_t i = 0; i < n; i++) {
            if (ids) v[i] = (uint64_t)ids[i];
            else key_cell_bits(keys, base, i, &v[i]);
            if (zero_empty && v[i] == 0) { *empty = i; return -1; }
        }
        for (int64_t i = 1; i < n; i++)
            for (int64_t j = 0; j < i; j++)
                if (v[i] == v[j]) return i;
        return -1;
    }
    bool zero = false;
    int64_t dup = -1, i = 0;
    /* Values in a span no wider than NAMES_SPAN_PER_KEY bits a key are told
     * apart by a bitmap of the span, with a clear of span / 8 bytes, below
     * a hash set's.  The pass over valid keys has no branch on a key: it
     * gathers whether any bit was set already; only then, or when a 0 is an
     * empty name, a second pass finds the first offending key.  The span of
     * runtime symbols is bounded by their count, with no pass to find it;
     * any other span is found by a pass for the least and greatest value.
     * Wider ones go to the hash set. */
#define NAMES_SPAN_PER_KEY 64
#define BITS_SPAN(LOAD, lo, hi) do { \
        lo = UINT64_MAX; hi = 0; \
        for (int64_t j = 0; j < n; j++) { \
            uint64_t v = (LOAD(j)); \
            lo = v < lo ? v : lo; hi = v > hi ? v : hi; \
        } } while (0)
#define BITS_MAP(LOAD, lo, words, CHECKED, done) do { \
        ray_t* bh = ray_alloc_zeroed((words) * sizeof(uint64_t)); \
        if (!bh || RAY_IS_ERR(bh)) { if (bh) ray_error_free(bh); return -2; } \
        uint64_t* bm = (uint64_t*)ray_data(bh); \
        uint64_t out = 0; \
        if (CHECKED) { \
            for (int64_t j = 0; j < n; j++) { \
                uint64_t o = (LOAD(j)) - (lo), w = o >> 6; \
                out |= w >= (words); \
                bm[w < (words) ? w : 0] |= 1ULL << (o & 63); \
            } \
        } else { \
            for (int64_t j = 0; j < n; j++) { \
                uint64_t o = (LOAD(j)) - (lo); \
                bm[o >> 6] |= 1ULL << (o & 63); \
            } \
        } \
        int64_t distinct = 0; \
        for (size_t k = 0; k < (words); k++) distinct += __builtin_popcountll(bm[k]); \
        bool zero_in = zero_empty && (lo) == 0 && (bm[0] & 1); \
        if (!out && (distinct < n || zero_in)) { \
            memset(bm, 0, (words) * sizeof(uint64_t)); \
            for (; i < n; i++) { \
                uint64_t o = (LOAD(i)) - (lo), bit = 1ULL << (o & 63); \
                if (zero_empty && o + (lo) == 0) { *empty = i; break; } \
                if (bm[o >> 6] & bit) { dup = i; break; } \
                bm[o >> 6] |= bit; \
            } \
        } \
        ray_free(bh); \
        done = !out; \
    } while (0)
#define BITS_LOOP(LOAD, RUNTIME, CHECKED) do { \
        bool done = false; \
        uint64_t lo = 0, hi; \
        if ((RUNTIME) && nsym < (uint64_t)n * NAMES_SPAN_PER_KEY) \
            BITS_MAP(LOAD, 0, (size_t)(nsym >> 6) + 1, CHECKED, done); \
        if (done) return dup; \
        BITS_SPAN(LOAD, lo, hi); \
        if (hi - lo < (uint64_t)n * NAMES_SPAN_PER_KEY) { \
            BITS_MAP(LOAD, lo, (size_t)((hi - lo) >> 6) + 1, false, done); \
            return dup; \
        } \
        if (!hdr_ready()) return -2; \
        for (; i < n; i++) { \
            uint64_t v = (LOAD(i)); \
            if (zero_empty && v == 0) { *empty = i; break; } \
            if (bits_seen(vals, mask, shift, &zero, v)) { dup = i; break; } \
        } } while (0)
    size_t cap = 16;
    int shift = 60;
    while (cap < (size_t)n * 2) { cap *= 2; shift--; }
    size_t mask = cap - 1;
    ray_t* hdr = NULL;
    uint64_t* vals = NULL;
    /* runtime symbol ids are below this; an id at or past it (a private
     * one) sends the keys on to the span pass */
    uint64_t nsym = ray_sym_count();
    /* the hash set, made when the bitmap does not serve */
#define hdr_ready() ( \
        (hdr = ray_alloc_zeroed(cap * sizeof(uint64_t))) && !RAY_IS_ERR(hdr) \
        ? (vals = (uint64_t*)ray_data(hdr), true) \
        : (hdr && RAY_IS_ERR(hdr) ? (ray_error_free(hdr), hdr = NULL, false) : false))
#define LD_IDS(j) ((uint64_t)ids[j])
#define LD_U8(j)  (((const uint8_t*)base)[j])
#define LD_U16(j) (((const uint16_t*)base)[j])
#define LD_U32(j) (((const uint32_t*)base)[j])
#define LD_I64(j) ((uint64_t)((const int64_t*)base)[j])
#define LD_I32(j) ((uint32_t)((const int32_t*)base)[j])
    /* the cell's kind settled once, outside the loop */
    int w = keys && keys->type == RAY_SYM ? (keys->attrs & RAY_SYM_W_MASK) : -1;
    /* an id at or past the runtime's count (a private one) is caught by
     * the bounded pass, which then hands the keys to the span pass */
    if (ids)                                  BITS_LOOP(LD_IDS, true, true);
    else if (w == RAY_SYM_W8)                 BITS_LOOP(LD_U8, zero_empty, true);
    else if (w == RAY_SYM_W16)                BITS_LOOP(LD_U16, zero_empty, true);
    else if (w == RAY_SYM_W32)                BITS_LOOP(LD_U32, zero_empty, true);
    else if (w >= 0)                          BITS_LOOP(LD_I64, zero_empty, true);
    else if (keys->type == RAY_I64 || keys->type == RAY_TIMESPAN
             || keys->type == RAY_TIMESTAMP)  BITS_LOOP(LD_I64, false, false);
    else if (keys->type == RAY_I32 || keys->type == RAY_DATE
             || keys->type == RAY_TIME)       BITS_LOOP(LD_I32, false, false);
    else {
        if (!hdr_ready()) return -2;
        for (; i < n; i++) {
            uint64_t v = 0; key_cell_bits(keys, base, i, &v);
            if (bits_seen(vals, mask, shift, &zero, v)) { dup = i; break; }
        }
    }
#undef BITS_SPAN
#undef BITS_MAP
#undef BITS_LOOP
#undef hdr_ready
#undef LD_IDS
#undef LD_U8
#undef LD_U16
#undef LD_U32
#undef LD_I64
#undef LD_I32
    if (hdr) ray_free(hdr);
    return dup;
}

/* The first of a keys vector's n cells equal to an earlier one, compared
 * as atoms: its index, -1 when none is, -2 when a cell or the set could
 * not be made. */
static int64_t atoms_first_dup(ray_t* keys, int64_t n) {
    ray_t* cells_hdr = NULL;
    ray_t** cells;
    if (keys->type == RAY_LIST) {
        cells = (ray_t**)ray_data(keys);
    } else {
        cells_hdr = ray_alloc((size_t)n * sizeof(ray_t*));
        if (!cells_hdr || RAY_IS_ERR(cells_hdr)) { if (cells_hdr) ray_error_free(cells_hdr); return -2; }
        cells = (ray_t**)ray_data(cells_hdr);
        for (int64_t i = 0; i < n; i++) {
            int alloc = 0;
            ray_t* c = collection_elem(keys, i, &alloc);
            if (!c || RAY_IS_ERR(c)) {
                if (c) ray_error_free(c);
                for (int64_t j = 0; j < i; j++) ray_release(cells[j]);
                ray_free(cells_hdr);
                return -2;
            }
            cells[i] = c;
        }
    }
    int64_t dup = -1;
    if (n <= NAMES_PAIRWISE) {
        for (int64_t i = 1; i < n && dup < 0; i++)
            for (int64_t j = 0; j < i; j++)
                if (atom_eq(cells[i], cells[j])) { dup = i; break; }
    } else {
        int spans = 0;
        for (int64_t i = 0; i < n; i++) spans |= ray_key_spans(cells[i]);
        size_t cap = 16;
        while (cap < (size_t)n * 2) cap *= 2;
        ray_t* hdr = ray_alloc(cap * sizeof(int64_t));
        if (!hdr || RAY_IS_ERR(hdr)) {
            if (hdr) ray_error_free(hdr);
            dup = -2;
        } else {
            int64_t* ht = (int64_t*)ray_data(hdr);
            for (size_t s = 0; s < cap; s++) ht[s] = -1;
            for (int64_t i = 0; i < n && dup < 0; i++) {
                size_t s = (size_t)ray_key_hash(cells[i], spans) & (cap - 1);
                for (;; s = (s + 1) & (cap - 1)) {
                    if (ht[s] < 0) { ht[s] = i; break; }
                    if (atom_eq(cells[ht[s]], cells[i])) { dup = i; break; }
                }
            }
            ray_free(hdr);
        }
    }
    if (cells_hdr) {
        for (int64_t i = 0; i < n; i++) ray_release(cells[i]);
        ray_free(cells_hdr);
    }
    return dup;
}

static ray_t* names_err_sym(const char* who, const char* what, int64_t id) {
    if (id == 0) return ray_error("domain", "%s: empty %s", who, what);
    ray_t* s = ray_sym_str(id);
    if (!s || RAY_IS_ERR(s)) return ray_error("domain", "%s: duplicate %s", who, what);
    ray_t* e = ray_error("domain", "%s: duplicate %s `%.*s`", who, what,
                         (int)ray_str_len(s), ray_str_ptr(s));
    ray_release(s);
    return e;
}

ray_t* ray_names_check(const int64_t* ids, int64_t n, const char* who) {
    int64_t empty;
    int64_t dup = bits_first_dup(NULL, NULL, ids, n, true, &empty);
    if (dup == -2) return ray_error("oom", NULL);
    if (empty >= 0) return names_err_sym(who, "column name", 0);
    return dup < 0 ? NULL : names_err_sym(who, "column name", ids[dup]);
}

ray_t* ray_table_names_check(ray_t* tbl, const char* who) {
    if (!tbl || RAY_IS_ERR(tbl) || tbl->type != RAY_TABLE) return NULL;
    ray_t* schema = ((ray_t**)ray_data(tbl))[0];
    if (!schema || RAY_IS_ERR(schema)) return NULL;
    return ray_names_check((const int64_t*)ray_data(schema), schema->len, who);
}

ray_t* ray_dict_keys_check(ray_t* keys, const char* who) {
    if (!keys || RAY_IS_ERR(keys)) return NULL;
    if (keys->type != RAY_LIST && !ray_is_vec(keys)) return NULL;
    int64_t n = keys->len;
    const void* base = n > 0 && keys->type != RAY_LIST ? ray_data(keys) : NULL;
    uint64_t probe;
    bool fixed = n > 0 && keys->type != RAY_LIST && key_cell_bits(keys, base, 0, &probe);
    int64_t dup, empty = -1;
    /* a symbol's cell is its id when the keys use the runtime's symbols,
     * so the empty one is a 0, found in the same pass */
    bool zero_empty = keys->type == RAY_SYM && ray_sym_vec_domain(keys) == ray_sym_runtime_domain();
    if (keys->type == RAY_SYM && !zero_empty) {
        /* the key's text read through its own domain, its length: a
         * symbol file's keys are not interned to be checked (#2618) */
        ray_sym_domain_t* dom = ray_sym_vec_domain(keys);
        ray_sym_domain_raw_t raw;
        bool pinned = ray_sym_domain_raw_pin(dom, &raw);
        int64_t empty_at = -1;
        for (int64_t i = 0; i < n && empty_at < 0; i++) {
            int64_t pos = ray_read_sym(base, i, RAY_SYM, keys->attrs);
            int64_t len = pinned && pos >= 0 && pos < raw.count ? ray_sym_domain_raw_len(&raw, pos)
                                                                : ray_sym_domain_strlen(dom, pos);
            if (len == 0) empty_at = i;
        }
        if (pinned) ray_sym_domain_raw_unpin(dom);
        if (empty_at >= 0) return ray_error("domain", "%s: empty key", who);
    } else if (keys->type == RAY_LIST) {
        ray_t** ks = (ray_t**)ray_data(keys);
        for (int64_t i = 0; i < n; i++)
            if (ks[i] && ks[i]->type == -RAY_SYM && ks[i]->i64 == 0)
                return ray_error("domain", "%s: empty key", who);
    }
    if (n < (zero_empty ? 1 : 2)) return NULL;
    dup = fixed ? bits_first_dup(keys, base, NULL, n, zero_empty, &empty) : atoms_first_dup(keys, n);
    if (dup == -2) return ray_error("oom", NULL);
    if (empty >= 0) return ray_error("domain", "%s: empty key", who);
    if (dup < 0) return NULL;
    if (keys->type == RAY_SYM && !zero_empty) {
        /* the repeated key named through its own domain: a symbol file's
         * keys are not interned to name it either (#2618) */
        ray_t* t = ray_sym_vec_cell(keys, dup);   /* borrowed */
        if (!t || RAY_IS_ERR(t) || t->type != -RAY_STR) return ray_error("domain", "%s: duplicate key", who);
        return ray_error("domain", "%s: duplicate key `%.*s`", who, (int)ray_str_len(t), ray_str_ptr(t));
    }
    if (keys->type == RAY_SYM) return names_err_sym(who, "key", sym_cell_runtime_id(keys, dup));
    int alloc = 0;
    ray_t* c = collection_elem(keys, dup, &alloc);
    if (c && !RAY_IS_ERR(c) && c->type == -RAY_SYM) {   /* a symbol of a list of keys */
        ray_t* e = names_err_sym(who, "key", c->i64);
        if (alloc) ray_release(c);
        return e;
    }
    ray_t* f = c && !RAY_IS_ERR(c) ? ray_fmt(c, RAY_FMT_ROUNDTRIP) : NULL;
    ray_t* e;
    if (f && !RAY_IS_ERR(f) && f->type == -RAY_STR)
        e = ray_error("domain", "%s: duplicate key %.*s", who, (int)ray_str_len(f), ray_str_ptr(f));
    else
        e = ray_error("domain", "%s: duplicate key", who);
    if (f) { if (RAY_IS_ERR(f)) ray_error_free(f); else ray_release(f); }
    if (c && alloc) { if (RAY_IS_ERR(c)) ray_error_free(c); else ray_release(c); }
    return e;
}
