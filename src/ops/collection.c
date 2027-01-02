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

/*  Collection / higher-order builtins — extracted from eval.c  */

#include "ops/colgather.h"   /* take_table_enc: a window of an encoded column */
#include "table/dict.h"
#include "lang/internal.h"
#include "lang/env.h"
#include "core/types.h"
#include "core/pool.h"
#include "core/platform.h"   /* ray_stack_short: the depth guard */
#include "ops/hash.h"
#include "ops/rand.h"   /* the engine's random stream: rand */
#include "ops/walkmemo.h"
#include "ops/internal.h"   /* col_propagate_str_pool */
#include "ops/idxop.h"
#include "ops/ops.h"
#include "core/runtime.h"   /* __VM: a worker VM for pmap's tasks */
#include "lang/eval.h"      /* ray_exec_t: a worker VM's exec area */
#include "core/profile.h"   /* ray_profile_now_ns: pmap times its first call */
#include "lang/callprof.h"  /* ray_callprof_on: pmap runs as map under .sys.profile */
#include "lang/sig.h"       /* ray_sig_arity: lag and lead take one argument or two */
#include "store/enccol.h"   /* ray_enccol_is_parted: (at tbl 'col) on an encoded slot */
#include <stdatomic.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "io/parquet.h"   /* ray_parquet_source_table */

/* ══════════════════════════════════════════
 * Open-addressing hash set used by distinct/union/except/sect/in
 * to replace O(n×m) linear scans with O(n+m) hash lookups.
 *
 * Slots store the row index of the first occurrence in a single vec,
 * or HS_EMPTY.  Hashing and equality are dispatched through a small
 * vtable keyed by collection type so the same set can probe a typed
 * vec or a boxed RAY_LIST without per-call boxing on the typed path.
 * Nulls aggregate into a separate null-bucket flag, mirroring atom_eq
 * (all nulls compare equal regardless of typed-null vs RAY_NULL_OBJ).
 *
 * Load factor capped at 0.5; growth doubles capacity.
 * ══════════════════════════════════════════ */

#define HS_EMPTY ((int64_t)-1)
#define HS_NULL_CLASSES 32

typedef struct hashset_t {
    int64_t* slots;        /* cap entries; -1 = empty, else row index */
    ray_t*   block;        /* backing alloc for slots */
    int64_t  cap;          /* power of 2 */
    int64_t  mask;         /* cap - 1 */
    int64_t  count;        /* live entries (excl. null bucket) */
    /* First null row of each null class (hs_null_class): nulls equal one
     * another only within a class, as atom_eq has it. */
    int      n_null;
    int8_t   null_cls[HS_NULL_CLASSES];
    int64_t  null_at[HS_NULL_CLASSES];
    /* Cached typed-vec data pointers to avoid re-derefs in hot loops. */
    ray_t*   src;          /* source vec or list */
    int8_t   src_type;     /* ray_t.type */
    bool     src_has_nulls;
    void*    src_data;     /* pointer to typed data (or RAY_LIST elements) */
    /* Int-family cells hash through f64 (hs_hash_row).  Off until a probe
     * crosses numeric classes — see hs_needs_num_f64. */
    bool     num_f64;
    int8_t   probe_type;   /* last probe type vetted by hashset_adopt_probe */
} hashset_t;

/* Numeric class of a typed-vec type, matching is_numeric/atom_eq: every
 * int width compares to every float width through f64.  Temporal types are
 * not numeric there (a DATE never equals an I32), so they stay class 0. */
enum { HS_NUM_NONE = 0, HS_NUM_INT = 1, HS_NUM_FLT = 2 };
static inline int hs_num_class(int8_t t) {
    switch (t) {
        case RAY_TIMESPAN: case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
            return HS_NUM_INT;
        case RAY_F32: case RAY_F64:
            return HS_NUM_FLT;
        default:
            return HS_NUM_NONE;
    }
}

/* Cell i of a numeric typed vec as f64 — as_f64 on the boxed atom. */
static inline double hs_cell_f64(int8_t t, const void* data, int64_t i) {
    switch (t) {
        case RAY_BOOL: return (double)((const bool*)data)[i];
        case RAY_U8:   return (double)((const uint8_t*)data)[i];
        case RAY_I16:  return (double)((const int16_t*)data)[i];
        case RAY_I32:  return (double)((const int32_t*)data)[i];
        case RAY_TIMESPAN: case RAY_I64:  return (double)((const int64_t*)data)[i];
        case RAY_F32:  return (double)((const float*)data)[i];
        default:       return ((const double*)data)[i];
    }
}

/* Cell i of an int-family typed vec (hs_num_class HS_NUM_INT) as i64. */
static inline int64_t hs_cell_i64(int8_t t, const void* data, int64_t i) {
    switch (t) {
        case RAY_BOOL: return ((const bool*)data)[i];
        case RAY_U8:   return ((const uint8_t*)data)[i];
        case RAY_I16:  return ((const int16_t*)data)[i];
        case RAY_I32:  return ((const int32_t*)data)[i];
        default:       return ((const int64_t*)data)[i];
    }
}

/* Int cells hash with ray_hash_i64 and float cells (typed, or numeric atoms
 * in a RAY_LIST) with ray_hash_f64, so 3 and 3.0 land in different buckets
 * and hs_eq_rows never sees them (#645).  An int side meeting a float or
 * list side must hash its ints through f64 as well. */
static inline bool hs_needs_num_f64(int8_t a, int8_t b) {
    int ca = hs_num_class(a), cb = hs_num_class(b);
    if (ca == HS_NUM_INT) return cb == HS_NUM_FLT || b == RAY_LIST;
    if (cb == HS_NUM_INT) return ca == HS_NUM_FLT || a == RAY_LIST;
    return false;
}

/* Hash a single row at index i in src.  Mirrors atom_eq's coercion
 * rules: numeric types normalize through f64 so an I64 atom and an
 * F64 atom holding the same value collide.  A typed int vec hashes
 * through i64 unless num_f64 is set — the set is being probed from the
 * other numeric class (hs_needs_num_f64). */
static uint64_t hs_hash_row(ray_t* src, int64_t i, int8_t t, void* data,
                            bool num_f64) {
    if (num_f64 && hs_num_class(t) == HS_NUM_INT)
        return ray_hash_f64(hs_cell_f64(t, data, i));
    switch (t) {
        case RAY_I64:       return ray_hash_i64(((const int64_t*)data)[i]);
        case RAY_I32:       return ray_hash_i64((int64_t)((const int32_t*)data)[i]);
        case RAY_I16:       return ray_hash_i64((int64_t)((const int16_t*)data)[i]);
        case RAY_U8:        return ray_hash_i64((int64_t)((const uint8_t*)data)[i]);
        case RAY_BOOL:      return ray_hash_i64((int64_t)((const bool*)data)[i]);
        case RAY_F64:       return ray_hash_f64(((const double*)data)[i]);
        case RAY_F32:       return ray_hash_f64((double)((const float*)data)[i]);
        case RAY_DATE:      return ray_hash_i64((int64_t)((const int32_t*)data)[i]);
        case RAY_TIME:      return ray_hash_i64((int64_t)((const int32_t*)data)[i]);
        case RAY_TIMESPAN: return ray_hash_i64(((const int64_t*)data)[i]);
        case RAY_TIMESTAMP: return ray_hash_i64(((const int64_t*)data)[i]);
        case RAY_SYM: {
            /* Hashes the raw cell id, i.e. the BUILD side's id space.
             * Cross-domain probes never reach this hash — they are
             * translated into the build side's domain up front in
             * hashset_find_xrow (sym-domain Phase 2). */
            uint64_t s = ray_read_sym(data, i, src->type, src->attrs);
            return ray_hash_i64((int64_t)s);
        }
        case RAY_GUID:
            return ray_hash_bytes((const uint8_t*)data + i * 16, 16);
        case RAY_STR: {
            size_t l = 0;
            const char* p = ray_str_vec_get(src, i, &l);
            return p ? ray_hash_bytes(p, l) : 0;
        }
        case RAY_LIST: {
            ray_t** elems = (ray_t**)data;
            ray_t* e = elems[i];
            if (!e || RAY_ATOM_IS_NULL(e)) return 0;
            /* Numeric coercion: hash as f64 so distinct numeric types
             * holding the same value collide (atom_eq does the same). */
            if (is_numeric(e) || e->type == -RAY_TIMESPAN) return ray_hash_f64(as_f64(e));
            switch (e->type) {
                case -RAY_SYM:       return ray_hash_i64(e->i64);
                case -RAY_DATE:
                case -RAY_TIME:      return ray_hash_i64((int64_t)e->i32);
                case -RAY_TIMESPAN: return ray_hash_i64(e->i64);
                case -RAY_TIMESTAMP: return ray_hash_i64(e->i64);
                case -RAY_GUID: {
                    const uint8_t* g = e->obj
                        ? (const uint8_t*)ray_data(e->obj)
                        : (const uint8_t*)ray_data((ray_t*)e);
                    return ray_hash_bytes(g, 16);
                }
                case -RAY_STR:
                    return ray_hash_bytes(ray_str_ptr(e), ray_str_len(e));
                default:
                    /* Unknown / unsupported atom kind: hash by type tag. */
                    return ray_hash_i64((int64_t)e->type);
            }
        }
        default:
            return ray_hash_i64(i);
    }
}

/* Compare two rows for equality, dispatched the same way as the hash. */
static int hs_eq_rows(ray_t* a_src, int64_t ai, int8_t at, void* a_data,
                      ray_t* b_src, int64_t bi, int8_t bt, void* b_data) {
    if (at == bt && at != RAY_LIST) {
        switch (at) {
            case RAY_I64:       return ((const int64_t*)a_data)[ai] == ((const int64_t*)b_data)[bi];
            case RAY_I32:       return ((const int32_t*)a_data)[ai] == ((const int32_t*)b_data)[bi];
            case RAY_I16:       return ((const int16_t*)a_data)[ai] == ((const int16_t*)b_data)[bi];
            case RAY_U8:        return ((const uint8_t*)a_data)[ai] == ((const uint8_t*)b_data)[bi];
            case RAY_BOOL:      return ((const bool*)a_data)[ai] == ((const bool*)b_data)[bi];
            case RAY_F64:       return ((const double*)a_data)[ai] == ((const double*)b_data)[bi];
            case RAY_F32:       return ((const float*)a_data)[ai] == ((const float*)b_data)[bi];
            case RAY_DATE:
            case RAY_TIME:      return ((const int32_t*)a_data)[ai] == ((const int32_t*)b_data)[bi];
            case RAY_TIMESPAN: return ((const int64_t*)a_data)[ai] == ((const int64_t*)b_data)[bi];
            case RAY_TIMESTAMP: return ((const int64_t*)a_data)[ai] == ((const int64_t*)b_data)[bi];
            case RAY_SYM: {
                /* Raw index equality is only meaningful within ONE id
                 * space — gate on domain identity (sym-domain Phase 2);
                 * cross-domain rows fall through to the boxed compare
                 * below (collection_elem re-expresses through each
                 * cell's domain).  Pre-flip both sides are the runtime
                 * singleton: byte-identical fast path. */
                if (ray_sym_vec_domain(a_src) != ray_sym_vec_domain(b_src))
                    break;
                uint64_t sa = ray_read_sym(a_data, ai, a_src->type, a_src->attrs);
                uint64_t sb = ray_read_sym(b_data, bi, b_src->type, b_src->attrs);
                return sa == sb;
            }
            case RAY_GUID:
                return memcmp((const uint8_t*)a_data + ai * 16,
                              (const uint8_t*)b_data + bi * 16, 16) == 0;
            case RAY_STR: {
                size_t al = 0, bl = 0;
                const char* ap = ray_str_vec_get(a_src, ai, &al);
                const char* bp = ray_str_vec_get(b_src, bi, &bl);
                if (!ap) ap = "";
                if (!bp) bp = "";
                return al == bl && memcmp(ap, bp, al) == 0;
            }
        }
    }
    /* Mixed numeric typed vecs: atom_eq compares any two numerics
     * through f64 — do the same without boxing a pair per probe.  Two
     * int-family cells compare exactly: f64 meets them alike where both fit
     * in 53 bits, and a TIMESPAN meets an I64 by its count (span_eval), so
     * 2^53 + 1 is not the TIMESPAN 2^53 (#1319). */
    int ca = hs_num_class(at), cb = hs_num_class(bt);
    if (ca == HS_NUM_INT && cb == HS_NUM_INT)
        return hs_cell_i64(at, a_data, ai) == hs_cell_i64(bt, b_data, bi);
    if (ca != HS_NUM_NONE && cb != HS_NUM_NONE)
        return hs_cell_f64(at, a_data, ai) == hs_cell_f64(bt, b_data, bi);
    /* Fall back to atom_eq via boxed values.  Used for cross-type
     * comparisons (e.g. except over typed I64 vs F64 vec) and the
     * RAY_LIST path.  collection_elem allocates a temporary atom for
     * typed vecs; the cost is paid only on collisions / mixed types. */
    int alloc_a = 0, alloc_b = 0;
    ray_t* a = collection_elem(a_src, ai, &alloc_a);
    ray_t* b = collection_elem(b_src, bi, &alloc_b);
    int eq = (a && b) ? atom_eq(a, b) : 0;
    if (alloc_a && a) ray_release(a);
    if (alloc_b && b) ray_release(b);
    return eq;
}

/* True if the row at index i in src is null. */
static inline int hs_row_is_null(ray_t* src, int64_t i, void* data) {
    if (src->type == RAY_LIST) {
        ray_t* e = ((ray_t**)data)[i];
        return !e || RAY_ATOM_IS_NULL(e);
    }
    return ray_vec_may_have_nulls(src) && ray_vec_is_null(src, i);
}

/* The class of a null row: two nulls are equal when two values of their
 * types can be — the same type, or both numeric (atom_eq).  A LIST cell
 * carries its own type; a missing cell is the untyped null. */
static int8_t hs_null_class(ray_t* src, int64_t i, void* data) {
    if (src->type != RAY_LIST) return ray_null_class(src->type);
    ray_t* e = ((ray_t**)data)[i];
    return e ? ray_null_class(e->type) : RAY_NULL;
}

static bool hashset_init(hashset_t* hs, ray_t* src, int64_t hint) {
    int64_t cap = 16;
    /* Cap target: 2× hint to keep load factor under 0.5. */
    while (cap < (hint > 0 ? hint * 2 : 16)) cap *= 2;
    hs->block = ray_alloc((size_t)cap * sizeof(int64_t));
    if (!hs->block || RAY_IS_ERR(hs->block)) { hs->block = NULL; return false; }
    hs->slots = (int64_t*)ray_data(hs->block);
    for (int64_t i = 0; i < cap; i++) hs->slots[i] = HS_EMPTY;
    hs->cap = cap;
    hs->mask = cap - 1;
    hs->count = 0;
    hs->n_null = 0;
    hs->src = src;
    hs->src_type = src ? src->type : 0;
    hs->src_has_nulls = src ? ray_vec_may_have_nulls(src) : false;
    hs->src_data = src ? ray_data(src) : NULL;
    hs->num_f64 = false;
    hs->probe_type = hs->src_type;
    return true;
}

static void hashset_destroy(hashset_t* hs) {
    if (hs->block) { ray_release(hs->block); hs->block = NULL; }
    hs->slots = NULL;
}

/* Re-slot every stored row into a fresh table of new_cap, hashing with
 * the set's current num_f64 mode. */
static bool hashset_rehash(hashset_t* hs, int64_t new_cap) {
    int64_t old_cap = hs->cap;
    int64_t* old_slots = hs->slots;
    ray_t* nb = ray_alloc((size_t)new_cap * sizeof(int64_t));
    if (!nb || RAY_IS_ERR(nb)) return false;
    int64_t* ns = (int64_t*)ray_data(nb);
    for (int64_t i = 0; i < new_cap; i++) ns[i] = HS_EMPTY;
    int64_t mask = new_cap - 1;
    for (int64_t i = 0; i < old_cap; i++) {
        int64_t ridx = old_slots[i];
        if (ridx == HS_EMPTY) continue;
        uint64_t h = hs_hash_row(hs->src, ridx, hs->src_type, hs->src_data,
                                 hs->num_f64);
        int64_t s = (int64_t)(h & (uint64_t)mask);
        while (ns[s] != HS_EMPTY) s = (s + 1) & mask;
        ns[s] = ridx;
    }
    ray_release(hs->block);
    hs->block = nb;
    hs->slots = ns;
    hs->cap = new_cap;
    hs->mask = mask;
    return true;
}

static bool hashset_grow(hashset_t* hs) {
    int64_t new_cap = hs->cap * 2;
    if (new_cap < hs->cap) return false;
    return hashset_rehash(hs, new_cap);
}

/* Probe the set for the row (probe_src, probe_i).  Returns the stored
 * row index from the build-side vec on hit, HS_EMPTY on miss. */
/* A probe of a type the set has not seen yet.  From the other numeric
 * class, rehash once so int cells hash through f64 — later probes and
 * inserts keep the mode, and same-type callers never get here.  Returns
 * false on OOM: the slots keep their old layout, the type stays unvetted
 * so the next probe retries, and the caller answers by hashset_scan. */
static __attribute__((noinline, cold)) bool
hashset_adopt_probe(hashset_t* hs, int8_t probe_type) {
    if (!hs->num_f64 && hs_needs_num_f64(hs->src_type, probe_type)) {
        hs->num_f64 = true;
        /* Only int cells change hash in this mode: a float- or list-built
         * set already sits in the f64 layout, so it needs no rehash. */
        if (hs_num_class(hs->src_type) == HS_NUM_INT &&
            !hashset_rehash(hs, hs->cap)) {
            hs->num_f64 = false;
            return false;
        }
    }
    hs->probe_type = probe_type;
    return true;
}

/* Hash-free probe for when the table could not be rehashed: compare the
 * row against every stored one. */
static __attribute__((noinline, cold)) int64_t
hashset_scan(hashset_t* hs, ray_t* probe_src, int64_t probe_i,
             int8_t probe_type, void* probe_data) {
    for (int64_t k = 0; k < hs->cap; k++) {
        int64_t stored = hs->slots[k];
        if (stored != HS_EMPTY &&
            hs_eq_rows(probe_src, probe_i, probe_type, probe_data,
                       hs->src, stored, hs->src_type, hs->src_data))
            return stored;
    }
    return HS_EMPTY;
}

static int64_t hashset_find_xrow(hashset_t* hs, ray_t* probe_src, int64_t probe_i,
                                  int8_t probe_type, void* probe_data) {
    if (hs_row_is_null(probe_src, probe_i, probe_data)) {
        int8_t c = hs_null_class(probe_src, probe_i, probe_data);
        for (int k = 0; k < hs->n_null; k++)
            if (hs->null_cls[k] == c) return hs->null_at[k];
        return HS_EMPTY;
    }
    /* sym-domain Phase 2: SYM-vec vs SYM-vec probes across DIFFERENT
     * domains cannot compare (or hash) raw ids.  Re-express the probe
     * cell in the build side's domain once, then run the standard raw
     * probe.  Absent from the build domain ⇒ no build row can hold
     * that symbol ⇒ miss.  Same-domain probes (the only pre-flip case)
     * skip this entirely: byte-identical fast path. */
    if (probe_type == RAY_SYM && hs->src_type == RAY_SYM &&
        probe_src->type == RAY_SYM && hs->src && hs->src->type == RAY_SYM) {
        struct ray_sym_domain_s* bdom = ray_sym_vec_domain(hs->src);
        struct ray_sym_domain_s* pdom = ray_sym_vec_domain(probe_src);
        if (bdom != pdom) {
            int64_t pid = ray_read_sym(probe_data, probe_i, probe_type,
                                       probe_src->attrs);
            ray_t* s = ray_sym_domain_str(pdom, pid);
            int64_t xid = s ? ray_sym_domain_find(bdom, ray_str_ptr(s),
                                                  ray_str_len(s)) : -1;
            if (xid < 0) return HS_EMPTY;
            uint64_t hx = ray_hash_i64(xid);
            int64_t sx = (int64_t)(hx & (uint64_t)hs->mask);
            while (hs->slots[sx] != HS_EMPTY) {
                int64_t stored = hs->slots[sx];
                if (ray_read_sym(hs->src_data, stored, hs->src_type,
                                 hs->src->attrs) == xid)
                    return stored;
                sx = (sx + 1) & hs->mask;
            }
            return HS_EMPTY;
        }
    }
    if (probe_type != hs->probe_type &&
        !hashset_adopt_probe(hs, probe_type))
        return hashset_scan(hs, probe_src, probe_i, probe_type, probe_data);
    uint64_t h = hs_hash_row(probe_src, probe_i, probe_type, probe_data,
                             hs->num_f64);
    int64_t s = (int64_t)(h & (uint64_t)hs->mask);
    while (hs->slots[s] != HS_EMPTY) {
        int64_t stored = hs->slots[s];
        if (hs_eq_rows(probe_src, probe_i, probe_type, probe_data,
                       hs->src,    stored,   hs->src_type, hs->src_data))
            return stored;
        s = (s + 1) & hs->mask;
    }
    return HS_EMPTY;
}

/* Insert row i (from the set's build-side src) if absent.
 * Returns true if newly inserted, false if duplicate.  On grow OOM
 * the set silently keeps the previous capacity (caller proceeds). */
static bool hashset_insert(hashset_t* hs, int64_t i) {
    if (hs_row_is_null(hs->src, i, hs->src_data)) {
        int8_t c = hs_null_class(hs->src, i, hs->src_data);
        for (int k = 0; k < hs->n_null; k++)
            if (hs->null_cls[k] == c) return false;
        if (hs->n_null == HS_NULL_CLASSES) return false;  /* cannot happen */
        hs->null_cls[hs->n_null] = c;
        hs->null_at[hs->n_null++] = i;
        return true;
    }
    if (hs->count * 2 >= hs->cap) {
        if (!hashset_grow(hs)) { /* fall through, may degrade */ }
    }
    uint64_t h = hs_hash_row(hs->src, i, hs->src_type, hs->src_data,
                             hs->num_f64);
    int64_t s = (int64_t)(h & (uint64_t)hs->mask);
    while (hs->slots[s] != HS_EMPTY) {
        int64_t stored = hs->slots[s];
        if (hs_eq_rows(hs->src, i,      hs->src_type, hs->src_data,
                       hs->src, stored, hs->src_type, hs->src_data))
            return false;
        s = (s + 1) & hs->mask;
    }
    hs->slots[s] = i;
    hs->count++;
    return true;
}

/* hashset_insert of rows [0, n) in blocks, a cancel poll before each
 * (#1747): false when a cancel stopped it. */
static bool hashset_insert_rows(hashset_t* hs, int64_t n) {
    for (int64_t b = 0; b < n; b += RAY_CANCEL_ROWS) {
        if (ray_cancel_poll()) return false;
        int64_t e = n - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : n;
        for (int64_t j = b; j < e; j++) hashset_insert(hs, j);
    }
    return true;
}

#ifdef DEBUG
static _Thread_local uint64_t find_sorted_runs;
/* Completed synchronous typed sorted kernels, not index/hash lookups. */
uint64_t ray_find_test_sorted_runs(bool reset) {
    uint64_t n = find_sorted_runs;
    if (reset) find_sorted_runs = 0;
    return n;
}
#define FIND_SORTED_NOTE_RUN() (++find_sorted_runs)
static _Thread_local uint64_t find_typed_scans;
/* Unboxed same-type atom scans: unsorted, or sorted and at most 64 rows. */
uint64_t ray_find_test_typed_scans(bool reset) {
    uint64_t n = find_typed_scans;
    if (reset) find_typed_scans = 0;
    return n;
}
#define FIND_SCAN_NOTE_RUN() (++find_typed_scans)
#else
#define FIND_SORTED_NOTE_RUN() ((void)0)
#define FIND_SCAN_NOTE_RUN() ((void)0)
#endif

/* NAME##_one: first row of a non-descending, null-free window equal to key,
 * or NULL_I64 -- one typed lower_bound plus an equality check.
 * NAME##_scan: the same answer by a forward scan, for unsorted windows. */
#define DEFINE_SORTED_FIND(NAME, CELL) \
static inline int64_t NAME##_one(const CELL* h, int64_t n, CELL key) { \
    int64_t lo = 0, hi = n; \
    while (lo < hi) { \
        int64_t mid = lo + (hi - lo) / 2; \
        if (h[mid] < key) lo = mid + 1; \
        else hi = mid; \
    } \
    return lo < n && h[lo] == key ? lo : NULL_I64; \
} \
static inline int64_t NAME##_scan(const CELL* h, int64_t n, CELL key) { \
    for (int64_t i = 0; i < n; i++) \
        if (h[i] == key) return i; \
    return NULL_I64; \
} \
static __attribute__((noinline)) bool NAME(ray_t* hay, ray_t* nd, int64_t* out, bool* any_null) { \
    const CELL* h = (const CELL*)ray_data(hay); \
    const CELL* q = (const CELL*)ray_data(nd); \
    int64_t n = hay->len, m = nd->len, j = 0; \
    /* Eight independent [lo,hi) searches, with no padded probe reads. */ \
    for (; m - j >= 8; j += 8) { \
        int64_t lo[8], hi[8]; \
        CELL key[8]; \
        for (int lane = 0; lane < 8; lane++) { \
            lo[lane] = 0; \
            hi[lane] = n; \
            key[lane] = q[j + lane]; \
        } \
        bool work; \
        do { \
            work = false; \
            for (int lane = 0; lane < 8; lane++) { \
                if (lo[lane] < hi[lane]) { \
                    work = true; \
                    int64_t mid = lo[lane] + (hi[lane] - lo[lane]) / 2; \
                    if (h[mid] < key[lane]) lo[lane] = mid + 1; \
                    else hi[lane] = mid; \
                } \
            } \
        } while (work); \
        for (int lane = 0; lane < 8; lane++) { \
            int64_t pos = lo[lane]; \
            if (pos < n && h[pos] == key[lane]) out[j + lane] = pos; \
            else { out[j + lane] = NULL_I64; *any_null = true; } \
        } \
    } \
    /* Scalar tail uses the same typed lower_bound and exact equality. */ \
    for (; j < m; j++) { \
        out[j] = NAME##_one(h, n, q[j]); \
        if (out[j] == NULL_I64) *any_null = true; \
    } \
    FIND_SORTED_NOTE_RUN(); \
    return true; \
}

DEFINE_SORTED_FIND(find_sorted_u8, uint8_t)
DEFINE_SORTED_FIND(find_sorted_i16, int16_t)
DEFINE_SORTED_FIND(find_sorted_i32, int32_t)
DEFINE_SORTED_FIND(find_sorted_i64, int64_t)
#undef DEFINE_SORTED_FIND

/* Atom needle of the haystack's own integer type, both null-free: a SORTED
 * haystack longer than FIND_ATOM_SORTED_MIN takes one lower_bound, any other
 * a typed scan; no row is boxed.  Mixed widths, floats and nullable
 * haystacks decline (atom_eq owns promotion and null classes).  *pos is
 * view-relative, NULL_I64 on a miss.  Up to 64 rows the early-exit scan is
 * a few ns cheaper than the lower_bound's unpredictable branches; from 128
 * the lower_bound wins on misses and ties on random hits (release, -c 1). */
#define FIND_ATOM_SORTED_MIN 64
static bool find_atom_integer(ray_t* hay, ray_t* key, int64_t* pos) {
    if (key->type != -hay->type || ray_vec_may_have_nulls(hay)) return false;
    const void* d = ray_data(hay);
    int64_t n = hay->len;
    if (n > FIND_ATOM_SORTED_MIN && ray_attr_is_sorted(hay)) {
        switch (hay->type) {
            case RAY_U8:  *pos = find_sorted_u8_one(d, n, key->u8); break;
            case RAY_I16: *pos = find_sorted_i16_one(d, n, key->i16); break;
            case RAY_I32: *pos = find_sorted_i32_one(d, n, key->i32); break;
            case RAY_I64: *pos = find_sorted_i64_one(d, n, key->i64); break;
            default:      return false;
        }
        FIND_SORTED_NOTE_RUN();
        return true;
    }
    switch (hay->type) {
        case RAY_U8:  *pos = find_sorted_u8_scan(d, n, key->u8); break;
        case RAY_I16: *pos = find_sorted_i16_scan(d, n, key->i16); break;
        case RAY_I32: *pos = find_sorted_i32_scan(d, n, key->i32); break;
        case RAY_I64: *pos = find_sorted_i64_scan(d, n, key->i64); break;
        default:      return false;
    }
    FIND_SCAN_NOTE_RUN();
    return true;
}
#undef FIND_SORTED_NOTE_RUN
#undef FIND_SCAN_NOTE_RUN
#undef FIND_ATOM_SORTED_MIN

/* Same-type integer payloads only. Verify metadata once, outside the typed
 * lower-bound loops; declines leave output untouched. ray_data keeps views
 * and returned positions relative to the searched window. */
static bool find_sorted_integer(ray_t* hay, ray_t* nd, int64_t* out, bool* any_null) {
    if (hay->type != nd->type || hay->len < 2 ||
        !ray_attr_is_sorted(hay) || ray_vec_may_have_nulls(hay) ||
        ray_vec_may_have_nulls(nd)) return false;
    switch (hay->type) {
        case RAY_U8:  return find_sorted_u8(hay, nd, out, any_null);
        case RAY_I16: return find_sorted_i16(hay, nd, out, any_null);
        case RAY_I32: return find_sorted_i32(hay, nd, out, any_null);
        case RAY_I64: return find_sorted_i64(hay, nd, out, any_null);
        default:      return false;
    }
}

/* The first i in [0, n) with PRED true, else NULL_I64, into *pos.  A block
 * of rows is reduced to "any hit?" branch-free, which vectorizes; only the
 * block holding the hit is walked again to place it. */
#define FIND_ATOM_SCAN(PRED)                                              \
    do {                                                                  \
        for (int64_t b_ = 0; b_ < n; b_ += 256) {                         \
            int64_t e_ = n - b_ > 256 ? b_ + 256 : n;                     \
            unsigned acc_ = 0;                                            \
            for (int64_t i = b_; i < e_; i++) acc_ |= (unsigned)(PRED);   \
            if (!acc_) continue;                                          \
            for (int64_t i = b_; i < e_; i++)                             \
                if (PRED) { *pos = i; return true; }                      \
        }                                                                 \
        *pos = NULL_I64;                                                  \
        return true;                                                      \
    } while (0)

/* A non-null numeric atom against a numeric vector of another type: the
 * cells meet it through double, as atom_eq's as_f64 does, and a cell
 * holding its type's null never does. */
static bool find_atom_as_f64(int8_t t, const void* d, int64_t n, double k, int64_t* pos) {
    switch (t) {
    case RAY_I64: { const int64_t* h = d; FIND_ATOM_SCAN(h[i] != NULL_I64 && (double)h[i] == k); }
    case RAY_I32: { const int32_t* h = d; FIND_ATOM_SCAN(h[i] != NULL_I32 && (double)h[i] == k); }
    case RAY_I16: { const int16_t* h = d; FIND_ATOM_SCAN(h[i] != NULL_I16 && (double)h[i] == k); }
    case RAY_U8:  { const uint8_t* h = d; FIND_ATOM_SCAN((double)h[i] == k); }
    case RAY_BOOL:{ const uint8_t* h = d; FIND_ATOM_SCAN((double)h[i] == k); }
    case RAY_F64: { const double*  h = d; FIND_ATOM_SCAN(h[i] == k); }
    default:      { const float*   h = d; FIND_ATOM_SCAN((double)h[i] == k); }   /* RAY_F32 */
    }
}

/* An atom needle against a typed vector, on the cells in place: *pos is the
 * first row atom_eq calls equal to `val` (the boxed scan's answer), NULL_I64
 * on a miss.  A null needle meets the vector's null rows when the two null
 * classes agree, a null row never meets a value.  Same types compare
 * payloads: floats by == (-0.0 meets 0.0, NaN — the float null — meets
 * nothing), a symbol by its position in the vector's own domain (nothing is
 * interned), a string by its bytes.  Two numeric types meet through double;
 * any other pair never meets.  False for the pairs left to the boxed scan:
 * a TIMESPAN on either side (atom_eq's duration rules), a guid, a parted or
 * a list vector. */
static bool find_atom_typed(ray_t* vec, ray_t* val, int64_t* pos) {
    int8_t t = vec->type;
    switch (t) {
    case RAY_I64: case RAY_I32: case RAY_I16: case RAY_U8: case RAY_BOOL:
    case RAY_F64: case RAY_F32: case RAY_DATE: case RAY_TIME: case RAY_TIMESTAMP:
    case RAY_SYM: case RAY_STR:
        break;
    default:
        return false;
    }
    if (val->type == -RAY_TIMESPAN) return false;
    const void* d = ray_data(vec);
    int64_t n = vec->len;
    if (RAY_ATOM_IS_NULL(val)) {
        *pos = NULL_I64;
        if (!ray_vec_may_have_nulls(vec) || ray_null_class(t) != ray_null_class(val->type))
            return true;
        switch (t) {
        case RAY_I64: case RAY_TIMESTAMP: { const int64_t* h = d; FIND_ATOM_SCAN(h[i] == NULL_I64); }
        case RAY_I32: case RAY_DATE: case RAY_TIME: { const int32_t* h = d; FIND_ATOM_SCAN(h[i] == NULL_I32); }
        case RAY_I16: { const int16_t* h = d; FIND_ATOM_SCAN(h[i] == NULL_I16); }
        case RAY_F64: { const double* h = d; FIND_ATOM_SCAN(h[i] != h[i]); }
        case RAY_F32: { const float* h = d; FIND_ATOM_SCAN(h[i] != h[i]); }
        case RAY_SYM:
            switch (vec->attrs & RAY_SYM_W_MASK) {
            case RAY_SYM_W8:  { const uint8_t*  h = d; FIND_ATOM_SCAN(h[i] == 0); }
            case RAY_SYM_W16: { const uint16_t* h = d; FIND_ATOM_SCAN(h[i] == 0); }
            case RAY_SYM_W32: { const uint32_t* h = d; FIND_ATOM_SCAN(h[i] == 0); }
            default:          { const int64_t*  h = d; FIND_ATOM_SCAN(h[i] == 0); }
            }
        case RAY_STR: { const ray_str_t* h = d; FIND_ATOM_SCAN(h[i].len == 0); }
        default: return true;   /* BOOL, U8: no null rows */
        }
    }
    if (val->type != -t) {
        *pos = NULL_I64;
        bool num = t != RAY_DATE && t != RAY_TIME && t != RAY_TIMESTAMP &&
                   t != RAY_SYM && t != RAY_STR;
        return num && is_numeric(val) ? find_atom_as_f64(t, d, n, as_f64(val), pos) : true;
    }
    switch (t) {
    case RAY_I64: case RAY_TIMESTAMP: { const int64_t* h = d; int64_t k = val->i64; FIND_ATOM_SCAN(h[i] == k); }
    case RAY_I32: case RAY_DATE: case RAY_TIME: { const int32_t* h = d; int32_t k = val->i32; FIND_ATOM_SCAN(h[i] == k); }
    case RAY_I16: { const int16_t* h = d; int16_t k = val->i16; FIND_ATOM_SCAN(h[i] == k); }
    case RAY_U8:  { const uint8_t* h = d; uint8_t k = val->u8; FIND_ATOM_SCAN(h[i] == k); }
    case RAY_BOOL:{ const uint8_t* h = d; uint8_t k = (uint8_t)val->b8; FIND_ATOM_SCAN(h[i] == k); }
    case RAY_F64: { const double* h = d; double k = val->f64; FIND_ATOM_SCAN(h[i] == k); }
    case RAY_F32: { const float* h = d; float k = (float)val->f64; FIND_ATOM_SCAN(h[i] == k); }
    case RAY_SYM: {
        int64_t k = val->i64;
        if (ray_sym_vec_domain(vec) != ray_sym_runtime_domain()) {
            ray_t* str = ray_sym_str(k);
            k = str ? ray_sym_vec_lookup(vec, ray_str_ptr(str), ray_str_len(str)) : -1;
        }
        *pos = NULL_I64;
        if (k < 0) return true;    /* a symbol the vector's domain does not hold */
        switch (vec->attrs & RAY_SYM_W_MASK) {
        case RAY_SYM_W8:  { if (k > UINT8_MAX) return true;  const uint8_t*  h = d; uint8_t  c = (uint8_t)k;  FIND_ATOM_SCAN(h[i] == c); }
        case RAY_SYM_W16: { if (k > UINT16_MAX) return true; const uint16_t* h = d; uint16_t c = (uint16_t)k; FIND_ATOM_SCAN(h[i] == c); }
        case RAY_SYM_W32: { const uint32_t* h = d; uint32_t c = (uint32_t)k; FIND_ATOM_SCAN(h[i] == c); }
        default:          { const int64_t* h = d; FIND_ATOM_SCAN(h[i] == k); }
        }
    }
    default: {   /* RAY_STR */
        const ray_str_t* h = d;
        ray_t* owner = (vec->attrs & RAY_ATTR_SLICE) ? vec->slice_parent : vec;
        const char* pool = owner->str_pool ? (const char*)ray_data(owner->str_pool) : NULL;
        const char* kp = ray_str_ptr(val);
        uint32_t kl = (uint32_t)ray_str_len(val);
        /* A cell's first 8 bytes are its length and its first 4 bytes, inline
         * or pooled alike: from 4 bytes on, one 8-byte compare per row picks
         * the candidates, which then compare whole. */
        uint64_t key, km;
        unsigned char kb[8] = {0}, mb[8];
        memcpy(kb, &kl, 4);
        if (kl >= 4) memcpy(kb + 4, kp, 4);
        memset(mb, 0xff, 4);
        memset(mb + 4, kl >= 4 ? 0xff : 0, 4);
        memcpy(&key, kb, 8);
        memcpy(&km, mb, 8);
        for (int64_t b = 0; b < n; b += 256) {
            int64_t e = n - b > 256 ? b + 256 : n;
            unsigned acc = 0;
            for (int64_t i = b; i < e; i++) {
                uint64_t hd;
                memcpy(&hd, &h[i], 8);
                acc |= (unsigned)((hd & km) == key);
            }
            if (!acc) continue;
            for (int64_t i = b; i < e; i++) {
                if (h[i].len != kl) continue;
                if (kl <= RAY_STR_INLINE_MAX ? memcmp(h[i].data, kp, kl) == 0
                                             : memcmp(pool + h[i].pool_off, kp, kl) == 0) {
                    *pos = i;
                    return true;
                }
            }
        }
        *pos = NULL_I64;
        return true;
    }
    }
}
#undef FIND_ATOM_SCAN

/* (find vec val) and (in val vec) for an atom `val` over a typed vector
 * without boxing a row: the attached hash index, then the integer kernels
 * (find_atom_integer), then the typed scan.  *pos as find_atom_typed; false
 * leaves the pair to the boxed scan.  `no_index` keeps a pair the index
 * keys by payload but atom_eq meets by duration away from it; `site` is the
 * index counter slot of the caller. */
static bool find_atom_fast(ray_t* vec, ray_t* val, bool no_index, idx_site_t site, int64_t* pos) {
    bool val_null = RAY_ATOM_IS_NULL(val);
    if (!val_null && !no_index && ray_is_atom(val) && ray_index_has(vec) &&
        (!ray_vec_may_have_nulls(vec) || vec->type == RAY_SYM || vec->type == RAY_GUID)) {
        ray_idx_consults[site]++;
        int64_t row = ray_index_find_atom(vec, val);
        if (row >= -1) {   /* -2 means not eligible — fall through */
            ray_idx_hits[site]++;
            ray_idx_note_use(vec);
            *pos = row < 0 ? NULL_I64 : row;
            return true;
        }
    }
    if (!val_null && find_atom_integer(vec, val, pos)) return true;
    return find_atom_typed(vec, val, pos);
}

/* An I64 or TIMESPAN vector `w` probed against a float vector `f`, or
 * probing it.  atom_eq meets an integer and a float through double, so the
 * row 2^53.0 equals both 2^53 and 2^53 + 1, and 2^63.0 both 2^63 - 1 and
 * 2^63 - 2; a hashset over the ints keeps each pair apart (int cells compare
 * exactly, #1323).  Where the int side is hashed and asked for one row per
 * float, that row is only one of the equal cells: the hashed needles credit
 * a haystack row to one needle, and the hashed haystack answers find with
 * whichever cell its probe meets first, not the first row (#1328).  Those
 * routes take the int side as its doubles (wide_ints_as_f64).  Narrower
 * ints convert to distinct doubles; same-type pairs never get here. */
static inline bool wide_int_vs_float(ray_t* w, ray_t* f) {
    return (w->type == RAY_I64 || w->type == RAY_TIMESPAN) &&
           (f->type == RAY_F64 || f->type == RAY_F32);
}

/* The cells of an I64 or TIMESPAN vector as an F64 vector, (double)i as
 * as_f64 has it, a null as the F64 null.  NULL on OOM. */
static ray_t* wide_ints_as_f64(ray_t* w) {
    int64_t m = w->len;
    ray_t* f = ray_vec_new(RAY_F64, m);
    if (!f || RAY_IS_ERR(f)) return NULL;
    f->len = m;
    const int64_t* s = (const int64_t*)ray_data(w);
    double* d = (double*)ray_data(f);
    if (ray_vec_may_have_nulls(w)) {
        bool nul = false;
        for (int64_t i = 0; i < m; i++) {
            bool z = s[i] == NULL_I64;
            nul |= z;
            d[i] = z ? NULL_F64 : (double)s[i];
        }
        if (nul) f->attrs |= RAY_ATTR_HAS_NULLS;
    } else {
        for (int64_t i = 0; i < m; i++) d[i] = (double)s[i];
    }
    return f;
}

/* Vector-needle find with the NEEDLES hashed and the haystack scanned once:
 * out[i] = first row of `hay` equal to needle i, NULL_I64 on a miss.  The
 * alternative (hash the haystack, probe the needles) costs a hash build over
 * the big side per call; this costs one over the small side plus a scan that
 * stops as soon as every distinct needle has been seen.  `first` is indexed
 * by the hashset's representative row (the first needle inserted with that
 * key), so duplicate needles share one answer and a null needle matches the
 * haystack's first null exactly as the haystack-hashed path does.
 * `hit` NULL: out[i] as above.  `hit` given (in): hit[i] = needle i is
 * found, out is unused and any_null untouched.
 * Polls for a cancel once per block of rows in each of its three passes
 * (#1747).  FHN_DONE when answered, FHN_FALLBACK on OOM (the caller takes
 * another route), FHN_CANCEL on a cancel: the caller answers `cancel`
 * without building the fallback's hashset over the haystack. */
enum { FHN_CANCEL = -1, FHN_FALLBACK = 0, FHN_DONE = 1 };
static int find_hash_needles_core(ray_t* hay, ray_t* nd, int64_t* out, bool* hit, bool* any_null) {
    int64_t m = nd->len, n = hay->len;
    hashset_t hs;
    if (!hashset_init(&hs, nd, m)) return FHN_FALLBACK;
    int64_t* first = (int64_t*)ray_alloc_raw((size_t)(m > 0 ? m : 1) * sizeof(int64_t));
    if (!first) { hashset_destroy(&hs); return FHN_FALLBACK; }
    int64_t distinct = 0;
    bool go = true;
    for (int64_t b = 0; go && b < m; b += RAY_CANCEL_ROWS) {
        if (ray_cancel_poll()) { go = false; break; }
        int64_t e = m - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : m;
        for (int64_t j = b; j < e; j++) {
            first[j] = -1;
            if (hashset_insert(&hs, j)) distinct++;
        }
    }
    int8_t ht = hay->type; void* hd = ray_data(hay);
    int64_t found = 0;
    for (int64_t b = 0; go && b < n && found < distinct; b += RAY_CANCEL_ROWS) {
        if (ray_cancel_poll()) { go = false; break; }
        int64_t e = n - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : n;
        for (int64_t r = b; r < e && found < distinct; r++) {
            int64_t rep = hashset_find_xrow(&hs, hay, r, ht, hd);
            if (rep != HS_EMPTY && first[rep] < 0) { first[rep] = r; found++; }
        }
    }
    int8_t nt = nd->type; void* ndd = ray_data(nd);
    for (int64_t b = 0; go && b < m; b += RAY_CANCEL_ROWS) {
        if (ray_cancel_poll()) { go = false; break; }
        int64_t e = m - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : m;
        if (hit) {
            for (int64_t i = b; i < e; i++) {
                int64_t rep = hashset_find_xrow(&hs, nd, i, nt, ndd);
                hit[i] = rep != HS_EMPTY && first[rep] >= 0;
            }
            continue;
        }
        for (int64_t i = b; i < e; i++) {
            int64_t rep = hashset_find_xrow(&hs, nd, i, nt, ndd);
            int64_t pos = (rep == HS_EMPTY) ? -1 : first[rep];
            if (pos < 0) { out[i] = NULL_I64; *any_null = true; }
            else out[i] = pos;
        }
    }
    ray_free_raw(first);
    hashset_destroy(&hs);
    return go ? FHN_DONE : FHN_CANCEL;
}

/* Wide int needles against a float haystack: hash their doubles instead
 * (wide_int_vs_float). */
static __attribute__((noinline, cold)) int
find_hash_needles_f64(ray_t* hay, ray_t* nd, int64_t* out, bool* hit, bool* any_null) {
    ray_t* f = wide_ints_as_f64(nd);
    if (!f) return FHN_FALLBACK;
    int r = find_hash_needles_core(hay, f, out, hit, any_null);
    ray_release(f);
    return r;
}

static int find_hash_needles(ray_t* hay, ray_t* nd, int64_t* out, bool* hit, bool* any_null) {
    if (RAY_UNLIKELY(wide_int_vs_float(nd, hay)))
        return find_hash_needles_f64(hay, nd, out, hit, any_null);
    return find_hash_needles_core(hay, nd, out, hit, any_null);
}

/* Hash the smaller side only when the scan side probes cheaply: SYM rows
 * from a DIFFERENT domain than the needles would need a per-row string
 * translation (hashset_find_xrow's cross-domain arm) — hashing the
 * haystack and translating the few needles is the right orientation there. */
static bool find_needle_side_ok(ray_t* hay, ray_t* nd) {
    if (nd->len >= hay->len) return false;
    if (hay->type == RAY_SYM && nd->type == RAY_SYM &&
        ray_sym_vec_domain(hay) != ray_sym_vec_domain(nd)) return false;
    return true;
}

/* ══════════════════════════════════════════
 * GUID membership and find
 *
 * An open-addressing table of 16-byte keys stored in place, for `in` and
 * `find` over guid cells without the hashset's per-row type dispatch.  The
 * all-zero key is the null guid; it doubles as the empty-slot marker, so
 * the table keeps it in a flag of its own.
 *
 * A guid cell is null when its 16 bytes are zero, whether or not its vector
 * carries HAS_NULLS: producers can write the zero payload without the flag
 * (ray_vec_append does).  RAY_ATOM_IS_NULL, the scalar == and the query's
 * null-row masks read the bytes, and so does this table.  `in` and `find`
 * therefore answer as == does, cell for cell: a zero cell is in, and is
 * found in, a vector that holds a zero cell, whichever carries the flag.
 * ══════════════════════════════════════════ */

typedef struct {
    uint64_t* keys;      /* 2 words a slot; {0, 0} = empty */
    int64_t   mask;      /* slots - 1; slots is a power of 2 */
    bool      has_null;
} guid_set_t;

#ifdef DEBUG
static _Atomic int64_t g_in_guid_fail_at;   /* test hook: fail the nth allocation */
void ray_in_guid_test_fail_alloc(int64_t nth) { atomic_store(&g_in_guid_fail_at, nth); }
#endif
static void* in_guid_calloc(size_t size) {
#ifdef DEBUG
    int64_t v = atomic_load(&g_in_guid_fail_at);
    while (v > 0)
        if (atomic_compare_exchange_weak(&g_in_guid_fail_at, &v, v - 1))
            return v == 1 ? NULL : ray_calloc_raw(size);
#endif
    return ray_calloc_raw(size);
}

/* A table for up to n keys, load factor at most 0.5. */
static bool guid_set_init(guid_set_t* gs, int64_t n) {
    int64_t cap = 16;
    while (cap < n * 2) cap <<= 1;
    /* 16 bytes a slot: more than a size_t holds (a 32-bit target) is out
     * of memory */
    gs->keys = (uint64_t)cap <= SIZE_MAX / 16 ? (uint64_t*)in_guid_calloc((size_t)cap * 16) : NULL;
    gs->mask = cap - 1;
    gs->has_null = false;
    return gs->keys != NULL;
}

/* The slot holding the non-null key (lo, hi) at p, or ~slot (negative) of
 * the empty slot it would take. */
static inline int64_t guid_set_slot(const guid_set_t* gs, const uint8_t* p,
                                    uint64_t lo, uint64_t hi) {
    int64_t s = (int64_t)(ray_hash_bytes(p, 16) & (uint64_t)gs->mask);
    for (;;) {
        const uint64_t* k = gs->keys + 2 * s;
        if (k[0] == lo && k[1] == hi) return s;
        if ((k[0] | k[1]) == 0) return ~s;
        s = (s + 1) & gs->mask;
    }
}

/* Add the key at p; true if it was not there yet. */
static bool guid_set_add(guid_set_t* gs, const uint8_t* p) {
    uint64_t lo, hi;
    memcpy(&lo, p, 8); memcpy(&hi, p + 8, 8);
    if ((lo | hi) == 0) {
        bool fresh = !gs->has_null;
        gs->has_null = true;
        return fresh;
    }
    int64_t s = guid_set_slot(gs, p, lo, hi);
    if (s >= 0) return false;
    uint64_t* k = gs->keys + 2 * ~s;
    k[0] = lo; k[1] = hi;
    return true;
}

typedef struct {
    const guid_set_t* gs;
    const uint8_t*    cells;
    bool*             out;
} guid_in_ctx_t;

static void guid_in_probe_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    guid_in_ctx_t* c = (guid_in_ctx_t*)raw;
    for (int64_t i = start; i < end; i++) {
        const uint8_t* p = c->cells + i * 16;
        uint64_t lo, hi;
        memcpy(&lo, p, 8); memcpy(&hi, p + 8, 8);
        c->out[i] = (lo | hi) ? guid_set_slot(c->gs, p, lo, hi) >= 0
                              : c->gs->has_null;
    }
}

/* The scan of the set when the table holds the needles: a set cell that
 * matches a needle marks the needle's slot.  Workers stop once every
 * distinct needle is marked; which worker marks a slot first does not
 * change the answer. */
typedef struct {
    const guid_set_t* gs;
    const uint8_t*    set;
    _Atomic uint8_t*  seen;       /* one a slot */
    _Atomic(bool)     null_seen;
    _Atomic(int64_t)  found;      /* distinct needles marked */
    int64_t           distinct;
} guid_scan_ctx_t;

static void guid_in_scan_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    guid_scan_ctx_t* c = (guid_scan_ctx_t*)raw;
    for (int64_t j = start; j < end; j++) {
        if (((j - start) & 1023) == 0 &&
            atomic_load_explicit(&c->found, memory_order_relaxed) >= c->distinct)
            return;
        const uint8_t* p = c->set + j * 16;
        uint64_t lo, hi;
        memcpy(&lo, p, 8); memcpy(&hi, p + 8, 8);
        if ((lo | hi) == 0) {
            if (c->gs->has_null &&
                !atomic_exchange_explicit(&c->null_seen, true, memory_order_relaxed))
                atomic_fetch_add_explicit(&c->found, 1, memory_order_relaxed);
            continue;
        }
        int64_t s = guid_set_slot(c->gs, p, lo, hi);
        if (s >= 0 &&
            !atomic_load_explicit(&c->seen[s], memory_order_relaxed) &&
            !atomic_exchange_explicit(&c->seen[s], 1, memory_order_relaxed))
            atomic_fetch_add_explicit(&c->found, 1, memory_order_relaxed);
    }
}

/* out[i]: is cell i of the guid vector `val` among the m guids at `set`?
 * The table holds the smaller side.  The set: one probe a row.  The
 * needles: one scan of the set, which stops once every distinct needle has
 * been seen.  Either loop is pool-parallel.
 *
 * The answer, an "oom" error, or "cancel" when a cancel cut a dispatch
 * short; never a fallback.  The hashset takes a zero cell for null only in
 * a vector that carries HAS_NULLS, so it could answer differently for the
 * same bytes. */
static ray_t* in_guid(ray_t* val, const uint8_t* set, int64_t m) {
    int64_t n = val->len;
    const uint8_t* vd = (const uint8_t*)ray_data(val);
    guid_set_t gs;
    if (!guid_set_init(&gs, m <= n ? m : n)) return ray_error("oom", NULL);
    ray_t* result = ray_vec_new(RAY_BOOL, n);
    if (!result || RAY_IS_ERR(result)) {
        ray_free_raw(gs.keys);
        return result ? result : ray_error("oom", NULL);
    }
    result->len = n;
    bool* out = (bool*)ray_data(result);
    if (m <= n) {
        for (int64_t j = 0; j < m; j++) guid_set_add(&gs, set + j * 16);
        guid_in_ctx_t ctx = { .gs = &gs, .cells = vd, .out = out };
        ray_pool_t* pool = ray_pool_get();
        bool par = pool && n >= RAY_PARALLEL_THRESHOLD;
        if (par)
            ray_pool_dispatch(pool, guid_in_probe_fn, &ctx, n);
        else
            guid_in_probe_fn(&ctx, 0, 0, n);
        ray_free_raw(gs.keys);
        /* A cancel skips the tasks not yet started: no answer. */
        if (par && pool_cancelled(pool)) {
            ray_release(result);
            return ray_error("cancel", "interrupted");
        }
        return result;
    }
    _Atomic uint8_t* seen = in_guid_calloc((size_t)(gs.mask + 1) * sizeof(*seen));
    if (!seen) {
        ray_free_raw(gs.keys);
        ray_release(result);
        return ray_error("oom", NULL);
    }
    int64_t distinct = 0;
    for (int64_t i = 0; i < n; i++)
        if (guid_set_add(&gs, vd + i * 16)) distinct++;
    guid_scan_ctx_t sc = { .gs = &gs, .set = set, .seen = seen,
                           .distinct = distinct };
    atomic_init(&sc.null_seen, false);
    atomic_init(&sc.found, 0);
    ray_pool_t* pool = ray_pool_get();
    bool par = pool && m >= RAY_PARALLEL_THRESHOLD;
    if (par)
        ray_pool_dispatch(pool, guid_in_scan_fn, &sc, m);
    else
        guid_in_scan_fn(&sc, 0, 0, m);
    /* A cancel skips the tasks not yet started: the seen marks are short. */
    if (par && pool_cancelled(pool)) {
        ray_free_raw((void*)seen);
        ray_free_raw(gs.keys);
        ray_release(result);
        return ray_error("cancel", "interrupted");
    }
    bool null_seen = atomic_load_explicit(&sc.null_seen, memory_order_relaxed);
    for (int64_t i = 0; i < n; i++) {
        const uint8_t* p = vd + i * 16;
        uint64_t lo, hi;
        memcpy(&lo, p, 8); memcpy(&hi, p + 8, 8);
        out[i] = (lo | hi)
            ? atomic_load_explicit(&seen[guid_set_slot(&gs, p, lo, hi)],
                                   memory_order_relaxed) != 0
            : null_seen;
    }
    ray_free_raw((void*)seen);
    ray_free_raw(gs.keys);
    return result;
}

/* out[i]: the first row of the guid vector `hay` holding the 16 bytes of
 * needle i, NULL_I64 on a miss.  The bytes alone, as in_guid: a zero cell
 * finds the first zero cell whichever vector carries HAS_NULLS, as a hash
 * index on `hay` (which keys the zero guid like any other) answers.  The
 * table holds the smaller side, as in find_hash_needles: the haystack's
 * first row a key, probed once a needle; or the needles, with one scan of
 * the haystack that stops once every distinct needle has a row.  `first`
 * holds row + 1 a slot, 0 while there is none.
 *
 * NULL, or an "oom" error; never a fallback to the hashset, which takes a
 * zero cell for null only in a vector that carries HAS_NULLS. */
static ray_t* find_guid(ray_t* hay, ray_t* nd, int64_t* out, bool* any_null) {
    int64_t n = hay->len, m = nd->len;
    const uint8_t* hd = (const uint8_t*)ray_data(hay);
    const uint8_t* ndd = (const uint8_t*)ray_data(nd);
    bool by_needles = m < n;
    guid_set_t gs;
    if (!guid_set_init(&gs, by_needles ? m : n)) return ray_error("oom", NULL);
    int64_t* first = (int64_t*)in_guid_calloc((size_t)(gs.mask + 1) * sizeof(int64_t));
    if (!first) { ray_free_raw(gs.keys); return ray_error("oom", NULL); }
    int64_t null_first = 0;   /* row + 1 of the first zero cell */
    if (by_needles) {
        int64_t distinct = 0, found = 0;
        for (int64_t i = 0; i < m; i++)
            if (guid_set_add(&gs, ndd + i * 16)) distinct++;
        for (int64_t r = 0; r < n && found < distinct; r++) {
            const uint8_t* p = hd + r * 16;
            uint64_t lo, hi;
            memcpy(&lo, p, 8); memcpy(&hi, p + 8, 8);
            if ((lo | hi) == 0) {
                if (gs.has_null && !null_first) { null_first = r + 1; found++; }
                continue;
            }
            int64_t s = guid_set_slot(&gs, p, lo, hi);
            if (s >= 0 && !first[s]) { first[s] = r + 1; found++; }
        }
    } else {
        for (int64_t r = 0; r < n; r++) {
            const uint8_t* p = hd + r * 16;
            uint64_t lo, hi;
            memcpy(&lo, p, 8); memcpy(&hi, p + 8, 8);
            if ((lo | hi) == 0) {
                if (!null_first) null_first = r + 1;
                continue;
            }
            int64_t s = guid_set_slot(&gs, p, lo, hi);
            if (s < 0) {
                uint64_t* k = gs.keys + 2 * ~s;
                k[0] = lo; k[1] = hi;
                first[~s] = r + 1;
            }
        }
    }
    for (int64_t i = 0; i < m; i++) {
        const uint8_t* p = ndd + i * 16;
        uint64_t lo, hi;
        memcpy(&lo, p, 8); memcpy(&hi, p + 8, 8);
        int64_t row = null_first;
        if (lo | hi) {
            int64_t s = guid_set_slot(&gs, p, lo, hi);
            row = s >= 0 ? first[s] : 0;
        }
        if (row) out[i] = row - 1;
        else { out[i] = NULL_I64; *any_null = true; }
    }
    ray_free_raw(first);
    ray_free_raw(gs.keys);
    return NULL;
}

/* ══════════════════════════════════════════
 * Higher-order functions
 * ══════════════════════════════════════════ */

/* The i-th element of `coll`, a LIST or a typed vector, for one call of an
 * iterator's function.  A typed vector's element is boxed here, one at a
 * time, and *owned tells the caller to release it after the call; a LIST's
 * slot is lent.  Boxing the whole vector up front (unbox_vec_arg) kept every
 * atom alive for the whole walk, about ten times the vector's memory (#823).
 * A vector type collection_elem cannot box comes back as an error. */
static inline ray_t* iter_elem(ray_t* coll, int64_t i, int* owned) {
    ray_t* e = collection_elem(coll, i, owned);
    if (!e) { *owned = 0; return ray_error("oom", NULL); }
    return e;
}

/* An owned reference to the i-th element of `coll`, to seed an accumulator. */
static ray_t* iter_elem_owned(ray_t* coll, int64_t i) {
    int owned = 0;
    ray_t* e = iter_elem(coll, i, &owned);
    if (!owned && !RAY_IS_ERR(e)) ray_retain(e);
    return e;
}

/* An exact-type atom that can be represented in a vector. BOOL/U8 have
 * no vector null: a native typed-null atom of either type stays boxed. */
static bool map_vector_atom(ray_t* value) {
    if (value->type >= 0 || !ray_is_vector_type(-value->type)) return false;
    /* These I64 atoms own opaque resources. A raw integer cell cannot
     * carry their tags or finalizers, including after a typed prefix. */
    if (ray_is_handle_atom(value)) return false;
    return !((value->type == -RAY_BOOL || value->type == -RAY_U8) &&
             RAY_ATOM_IS_NULL(value));
}

/* Rebox only the completed prefix, without invoking the callback again.
 * Reserve the full result length so fallback needs no further list growth.
 * On failure the caller still owns prefix. */
static ray_t* map_box_prefix(ray_t* prefix, int64_t capacity) {
    ray_t* list = ray_list_new(capacity);
    if (RAY_IS_ERR(list)) return list;
    for (int64_t i = 0; i < prefix->len; i++) {
        ray_t* value = iter_elem_owned(prefix, i);
        if (RAY_IS_ERR(value)) { ray_release(list); return value; }
        ((ray_t**)ray_data(list))[list->len++] = value;
    }
    return list;
}

/* Append one callback result to a map-style result under construction.
 *
 * *pres is NULL until the first result: a typed vector while the results are
 * atoms of one vector type, a boxed list from the first one that is not.  The
 * result takes `value` in every case.  Returns NULL, or an error with *pres
 * released and cleared. */
__attribute__((noinline, cold)) static ray_t* map_limit(ray_t** pres, ray_t* value, ray_t* result) {
    ray_release(value);
    ray_release(result);
    *pres = NULL;
    return ray_error("limit", "map: a string vector repeats shared strings beyond 1 GiB of extra data");
}

static ray_t* map_collect(ray_t** pres, ray_t* value, int64_t i, int64_t len,
                          ray_dup_copy_t* dup) {
    ray_t* result = *pres;
    /* Once heterogeneous, stay boxed without rechecking atom types. */
    if (result && result->type == RAY_LIST) {
        ((ray_t**)ray_data(result))[result->len++] = value;
        return NULL;
    }
    bool atom = map_vector_atom(value);
    if (!result) {
        result = atom ? ray_vec_new(-value->type, len) : ray_list_new(len);
        if (RAY_IS_ERR(result)) { ray_release(value); *pres = NULL; return result; }
    } else if (result->type != RAY_LIST &&
               (!atom || value->type != -result->type)) {
        ray_t* list = map_box_prefix(result, len);
        ray_release(result);
        if (RAY_IS_ERR(list)) { ray_release(value); *pres = NULL; return list; }
        result = list;
    }

    if (result->type == RAY_LIST) {
        ((ray_t**)ray_data(result))[result->len++] = value; /* transfer */
    } else if (result->type == RAY_STR) {
        /* A result held elsewhere too is copied again each time (#1648):
         * a repeat's cell points at its first copy's bytes until the walk
         * ends within the budget (map_finish), so a refused map has not
         * built the copies first (#3523).  The cells are reserved. */
        size_t sl = ray_str_len(value);
        int64_t prev = ray_dup_cell(dup, value, sl, result->len);
        if (RAY_UNLIKELY(prev != RAY_DUP_CELL_COPY)) {
            if (prev == RAY_DUP_CELL_OVER) return map_limit(pres, value, result);
            ray_str_t* cells = (ray_str_t*)ray_data(result);
            cells[result->len] = cells[prev];
            result->len++;
            ray_release(value);
            *pres = result;
            return NULL;
        }
        ray_t* next = ray_str_vec_append(result, ray_str_ptr(value), sl);
        ray_release(value);
        if (RAY_IS_ERR(next)) { ray_release(result); *pres = NULL; return next; }
        result = next;
    } else {
        /* Capacity is reserved, SYM atoms have runtime ids and the
         * destination is a fresh runtime-domain vector. Exact type
         * agreement above prevents any numeric promotion. */
        result->len++;
        int status = store_typed_elem(result, i, value);
        ray_release(value);
        if (status != 0) {
            ray_release(result);
            *pres = NULL;
            return ray_error("type", "map: cannot store callback result");
        }
    }
    *pres = result;
    return NULL;
}

/* The bytes of a STR result's cells that map_collect pointed at an earlier
 * cell's, copied to the pool's end now that the walk passed the budget, so
 * each cell has its own bytes as it did before.  The walk appended every
 * other pooled cell's bytes in order, so a cell whose offset is not the
 * end of the bytes before it is such a repeat.  The pool grows as the
 * walk's appends grew it, and a cancel (--query-mem's included, which a
 * growth past the cap raises) is polled after each growth and once per
 * RAY_CANCEL_ROWS cells, so a refused request stops before it fills what
 * it reserved. */
__attribute__((noinline, cold)) static ray_t* map_str_own(ray_t* v) {
    ray_str_t* cells = (ray_str_t*)ray_data(v);
    int64_t next = 0;
    for (int64_t i = 0; i < v->len; i++) {
        ray_str_t* c = &cells[i];
        if (ray_str_is_inline(c)) continue;
        if (c->pool_off == (uint64_t)next) { next += c->len; continue; }
        ray_t* pool = v->str_pool;
        ray_t* w = ray_str_vec_reserve(v, c->len);   /* v itself: its own, rc 1 */
        if (RAY_IS_ERR(w)) { ray_release(v); return w; }
        if ((v->str_pool != pool || (i & (RAY_CANCEL_ROWS - 1)) == 0) && ray_cancel_poll()) {
            ray_release(v);
            return ray_error("cancel", "interrupted");
        }
        pool = v->str_pool;
        char* base = (char*)ray_data(pool);
        memcpy(base + pool->len, base + c->pool_off, c->len);
        c->pool_off = (uint32_t)pool->len;
        pool->len += c->len;
    }
    return v;
}

/* End a map-style walk: its error, or its result with the repeats
 * map_collect deferred copied (map_str_own). */
static ray_t* map_finish(ray_t* err, ray_t* result, ray_dup_copy_t* dup) {
    bool again = dup->dup != 0;
    ray_dup_cell_end(dup);
    if (err) return err;
    if (RAY_UNLIKELY(again) && result && result->type == RAY_STR)
        return map_str_own(result);
    return result;
}

/* (map fn val vec) — apply binary fn(val, elem) to each element of vec; val is
 * passed whole on every call, whatever it is (so it is the same as map-right).
 * Also supports (map fn vec) for unary mapping.  Any other argument count is
 * an error: the extra arguments would be dropped without a word. */
/* The walkers below call a function per element and poll for a cancel
 * once per RAY_CANCEL_ROWS elements (#1782): a cancel answers `cancel`
 * and frees what the walk built, as its error path does.  One mask test
 * per element beside a call, in a statement of its own before the element
 * is read, so the read compiles as it did. */
#define WALK_CANCELLED(i) \
    (RAY_UNLIKELY(((i) & (RAY_CANCEL_ROWS - 1)) == 0) && ray_cancel_poll())
#define WALK_CANCEL_ERR() ray_error("cancel", "interrupted")

/* map's loop over elements [i, end) of `coll`, `len` elements long, into
 * *pres: NULL when every element was collected, else the error (an
 * element's, the callback's, or the collector's), *pres then released or
 * NULL.  val NULL: (map fn x). */
static ray_t* map_walk(ray_t* fn, ray_t* val, ray_t* coll, int64_t i, int64_t end, int64_t len,
                       ray_t** pres, ray_dup_copy_t* dup) {
    for (; i < end; i++) {
        if (WALK_CANCELLED(i)) { ray_release(*pres); *pres = NULL; return WALK_CANCEL_ERR(); }
        int owned = 0;
        ray_t* elem = iter_elem(coll, i, &owned);
        ray_t* value;
        if (RAY_IS_ERR(elem))  value = elem;
        else if (!val)        value = call_fn1(fn, elem);
        else                  value = call_fn2(fn, val, elem);
        if (owned) ray_release(elem);
        /* Force each result before choosing its representation, as the
         * previous list collector did for lazy callback results. */
        if (ray_is_lazy(value)) value = ray_lazy_materialize(value);
        if (RAY_IS_ERR(value)) { ray_release(*pres); *pres = NULL; return value; }

        ray_t* bad = map_collect(pres, value, i, len, dup);
        if (bad) return bad;
    }
    return NULL;
}

/* ── whole-vector map ─────────────────────────────────────────────────────
 * (map f v) where f is a one-parameter lambda whose one body expression is
 * built from its parameter, atom literals and calls of the element-wise
 * builtins (RAY_FN_ATOMIC: + - * / % div comparisons neg abs ... fill):
 * applied to a run of v's elements, f gives each element's answer, so it
 * runs once per chunk of RAY_CANCEL_ROWS elements instead of once per
 * element.  These builtins have no effect.  Their answer's type follows from
 * their arguments' types, except fill's over a vector: it depends on
 * whether the vector holds a null, and can differ from its calls' types.  A
 * chunk bounds the body's temporaries as the walk's elements do, and map
 * polls for a cancel before each chunk, at the elements the walk polls at.
 *
 * The first chunk's answer is kept only when it is a vector as long as the
 * chunk whose first cell is the cell the walk makes of f's call on v's
 * first element: the same type, the same bits; each later chunk's when it
 * is a vector of that type as long as its chunk.  Otherwise, an error
 * included, the chunk is dropped and the walk goes on from its first
 * element, so a type, a value or an error that differs from the walk's is
 * the walk's.  A dropped run is not observable: nothing it did is left
 * behind.  The cells are copied into a vector of their own, as the walk
 * builds one: never the input itself, its attributes or its link.
 *
 * Only numeric, temporal and boolean vectors: a SYM, STR or GUID answer
 * carries a domain, a pool or an identity the walk's cells do not.  The
 * body's names must be the globals they are checked as: not bound by a
 * `let` in a frame on the scope stack, and not a key of f's closure (a
 * captured local may shadow a builtin's name).  A lambda made in a query
 * (query text) captures every column it sees, read or not: its body can
 * still qualify, since the body reads no name but its parameter and a
 * call's head names none of the captures.  While a query runs, the run
 * calls f as the walk calls it, so a name in the body stands for the same
 * value in both, and the checks above take any disagreement to the walk.  Not
 * under the call profiler, which counts the calls.  Below MAP_WHOLE_MIN
 * elements the walk is cheaper: a run costs about as much as 8 to 9 element
 * calls (the first element's call and each vector op's fixed cost). */
#define MAP_WHOLE_MIN 10

/* A closure's key named `name`: a capture the body's call would find
 * before the global. */
static bool map_whole_captured(ray_t* keys, int64_t name) {
    for (int64_t k = 0; k < keys->len; k++)
        if (ray_read_sym(ray_data(keys), k, RAY_SYM, keys->attrs) == name) return true;
    return false;
}

static bool map_whole_expr(ray_t* e, int64_t param, ray_t* keys, int depth) {
    if (!e || depth > 32) return false;
    if (e->type == -RAY_SYM) {
        if (e->attrs & ATTR_QUOTED) return true;   /* a symbol literal */
        return e->i64 == param;
    }
    if (e->type < 0) return true;                  /* an atom literal */
    if (e->type != RAY_LIST || (e->attrs & ATTR_QUOTED) || e->len < 2) return false;
    ray_t** es = (ray_t**)ray_data(e);
    ray_t* h = es[0];
    if (!h || h->type != -RAY_SYM || (h->attrs & ATTR_QUOTED) || h->i64 == param) return false;
    if (keys && map_whole_captured(keys, h->i64)) return false;
    ray_t* g = ray_env_get_global(h->i64);
    if (!g || !(g->attrs & RAY_FN_ATOMIC) || (g->attrs & (RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED)))
        return false;
    /* The body's call finds the name through the scope stack: a `let` in
     * a frame there (the top level's included) shadows the builtin. */
    if (ray_env_get(h->i64) != g || ray_env_get_compiled(h->i64) != g) return false;
    if (!((g->type == RAY_UNARY && e->len == 2) || (g->type == RAY_BINARY && e->len == 3))) return false;
    for (int64_t i = 1; i < e->len; i++)
        if (!map_whole_expr(es[i], param, keys, depth + 1)) return false;
    return true;
}

/* The cells of a plain vector or of a slice of one. */
static const uint8_t* map_whole_cells(ray_t* v) {
    if (v->attrs & RAY_ATTR_SLICE)
        return (const uint8_t*)ray_data(v->slice_parent) + v->slice_offset * ray_elem_size(v->type);
    return (const uint8_t*)ray_data(v);
}

/* The answer's first cell is the cell the walk would store for r0. */
static bool map_whole_cell0(ray_t* w, ray_t* r0) {
    if (!map_vector_atom(r0) || w->type != -r0->type) return false;
    ray_t* one = ray_vec_new(w->type, 1);
    if (!one || RAY_IS_ERR(one)) { if (one) ray_error_free(one); return false; }
    one->len = 1;
    bool same = store_typed_elem(one, 0, r0) == 0 &&
                ray_vec_is_null(one, 0) == ray_vec_is_null(w, 0) &&
                memcmp(ray_data(one), map_whole_cells(w), ray_elem_size(w->type)) == 0;
    ray_release(one);
    return same;
}

/* f applied to elements [lo, hi) of coll: a vector of hi - lo cells of
 * type `type` (any type when r0 is given: then its first cell must be
 * r0's), else NULL with nothing left behind. */
static ray_t* map_whole_chunk(ray_t* fn, ray_t* coll, int64_t lo, int64_t hi,
                              int8_t type, ray_t* r0) {
    ray_t* part;
    if (lo == 0 && hi == coll->len) { ray_retain(coll); part = coll; }
    else part = ray_vec_slice(coll, lo, hi - lo);
    if (!part || RAY_IS_ERR(part)) { if (part) ray_error_free(part); return NULL; }
    ray_t* w = call_fn1(fn, part);
    ray_release(part);
    if (w && ray_is_lazy(w)) w = ray_lazy_materialize(w);
    /* Both checks turn chunks away today, through fill.  The first cell's:
     * (fill x 1i) over a DATE, TIME, TIMESTAMP or TIMESPAN vector answers
     * I64 cells where each call answers an I32, and (fill "...long..." x)
     * over nulls answers strings held in the answer's own pool, which a
     * copy of the cells would lose.  The later chunks' type: (fill 'a x)
     * answers a chunk with no null unchanged and an all-null one as
     * symbols. */
    bool ok = w && !RAY_IS_ERR(w) && w->type > 0 && w->len == hi - lo &&
              (r0 ? map_whole_cell0(w, r0) : w->type == type);
    if (ok) return w;
    if (w && RAY_IS_ERR(w)) { ray_error_free(w); ray_clear_error_trace(); }
    else if (w) ray_release(w);
    return NULL;
}

/* NULL: not run whole, the walk answers.  Otherwise map's answer: the
 * cells of every chunk, or the walk's from the first chunk dropped on;
 * or the error either met, a cancel included. */
static ray_t* map_whole(ray_t* fn, ray_t* coll, int64_t len) {
    if (fn->type != RAY_LAMBDA || len < MAP_WHOLE_MIN) return NULL;
    switch (coll->type) {
    case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
    case RAY_F32: case RAY_F64:
    case RAY_DATE: case RAY_TIME: case RAY_TIMESTAMP: case RAY_TIMESPAN: break;
    default: return NULL;
    }
    if (ray_callprof_on()) return NULL;
    ray_t* cap = LAMBDA_CLOSURE(fn);
    ray_t* keys = NULL;
    if (cap) {
        if (cap->type != RAY_DICT) return NULL;
        keys = ray_dict_keys(cap);
        if (!keys || keys->type != RAY_SYM) return NULL;
    }
    ray_t* params = LAMBDA_PARAMS(fn);
    ray_t* body = LAMBDA_BODY(fn);
    if (!params || params->type != RAY_SYM || params->len != 1) return NULL;
    if (!body || body->type != RAY_LIST || body->len != 1) return NULL;
    int64_t param = ray_read_sym(ray_data(params), 0, RAY_SYM, params->attrs);
    if (!map_whole_expr(((ray_t**)ray_data(body))[0], param, keys, 0)) return NULL;

    if (WALK_CANCELLED(0)) return WALK_CANCEL_ERR();   /* the walk's first poll */
    int owned = 0;
    ray_t* e0 = iter_elem(coll, 0, &owned);
    if (RAY_IS_ERR(e0)) { ray_error_free(e0); return NULL; }
    ray_t* r0 = call_fn1(fn, e0);
    if (owned) ray_release(e0);
    if (r0 && ray_is_lazy(r0)) r0 = ray_lazy_materialize(r0);
    if (!r0 || RAY_IS_ERR(r0)) {
        if (r0) ray_error_free(r0);
        ray_clear_error_trace();
        return NULL;
    }
    int64_t hi = len < RAY_CANCEL_ROWS ? len : RAY_CANCEL_ROWS;
    ray_t* w = map_whole_chunk(fn, coll, 0, hi, 0, r0);
    ray_release(r0);
    if (!w) return NULL;
    /* one chunk answered in a plain vector of its own: that is the answer
     * (not the input, nor a vector carrying a link, an index or a slice) */
    if (hi == len && w != coll && !(w->attrs & ~RAY_ATTR_HAS_NULLS)) return w;

    int8_t type = w->type;
    size_t esz = ray_elem_size(type);
    ray_t* out = ray_vec_new(type, len);
    if (!out || RAY_IS_ERR(out)) { ray_release(w); return out ? out : ray_error("oom", NULL); }
    bool nulls = false;
    for (int64_t lo = 0;;) {
        memcpy((uint8_t*)ray_data(out) + lo * esz, map_whole_cells(w), (size_t)(hi - lo) * esz);
        nulls |= (w->attrs & RAY_ATTR_HAS_NULLS) != 0;
        ray_release(w);
        out->len = hi;
        lo = hi;
        if (lo == len) break;
        if (WALK_CANCELLED(lo)) { ray_release(out); return WALK_CANCEL_ERR(); }
        hi = len - lo < RAY_CANCEL_ROWS ? len : lo + RAY_CANCEL_ROWS;
        w = map_whole_chunk(fn, coll, lo, hi, type, NULL);
        if (!w) {
            /* the walk takes over at this chunk, after the cells made */
            if (nulls) out->attrs |= RAY_ATTR_HAS_NULLS;
            ray_dup_copy_t dup;
            ray_dup_copy_begin(&dup);
            ray_t* err = map_walk(fn, NULL, coll, lo, len, len, &out, &dup);
            return map_finish(err, out, &dup);
        }
    }
    if (nulls) out->attrs |= RAY_ATTR_HAS_NULLS;
    return out;
}

/* A column's cell the per-row pass bound for this row carries a mark
 * (RAY_ATTR_STR_CELL, RAY_ATTR_SYM_COLCELL): it stands for its column.
 * map, pmap, map-left and map-right take their iterated argument element
 * by element, and a cell is an atom, which they hand to the function
 * whole, in one call.  Over the column that argument would be one
 * element, so the function gets a view of the cell (#2031): a distinct
 * atom with its value, which str-find and `in` take as a plain string or
 * symbol, while a STR column's element keeps RAY_ATTR_STR_COLCELL, so a
 * comparison with a symbol is still the type error, as for any value of a
 * STR column.  The cell itself, which the column's name is bound to, keeps
 * its marks; an argument held fixed stays the cell, as over the column it
 * stays the column.  fold and scan refuse an atom as their collection
 * before any call.
 *
 * Views are kept per thread, one per depth of nested calls, and reused,
 * so a call allocates nothing once its slot exists.  A view borrows its
 * cell's value for the call, the characters of a long string included,
 * which the cell's holder keeps alive across it; what it borrowed is
 * overwritten by the next call or forgotten when the slot is dropped.  One
 * the function kept (rc > 1) is left plain, and owns a long string's
 * characters from then on, which the slot notes in its pointer's low bit
 * (ITER_VIEW_OWNS); the slot's next call takes a new view while it is held
 * and reuses it, its characters released, once it is not, both in one cold
 * function (call_fn2_view_cold).  Every entry to
 * the per-row pass drops the slots no call is using when it ends
 * (ray_iter_views_drop), and a heap drops them all before it goes
 * (ray_iter_views_clear). */
#define ITER_CELL_MARKS (RAY_ATTR_STR_CELL | RAY_ATTR_STR_COLCELL | RAY_ATTR_SYM_COLCELL)
#define ITER_VIEW_SLOTS 8
#define ITER_VIEW_OWNS ((uintptr_t)1)
static _Thread_local ray_t* g_iter_view[ITER_VIEW_SLOTS];
static _Thread_local int g_iter_view_depth;
static _Thread_local bool g_iter_view_any;

static inline bool iter_view_long_str(const ray_t* v) {
    /* not inline (slen 1..7) and not empty (slen 0 with no characters):
     * slen outside 1..7 with the field nonzero */
    return v->type == -RAY_STR && (uint8_t)(v->slen - 1) >= 7 && v->i64 != 0;
}

/* A slot given up: what its view borrowed is forgotten first, unless the
 * view is held, and then it owns what it holds. */
static void iter_view_release(ray_t* slot) {
    bool owns = (uintptr_t)slot & ITER_VIEW_OWNS;
    ray_t* v = (ray_t*)((uintptr_t)slot & ~ITER_VIEW_OWNS);
    if (v->rc == 1 && !owns) v->type = -RAY_SYM;
    ray_release(v);
}

void ray_iter_views_drop(void) {
    if (__builtin_expect(!g_iter_view_any, 1)) return;
    bool any = false;
    for (int d = 0; d < ITER_VIEW_SLOTS; d++) {
        if (!g_iter_view[d]) continue;
        if (d < g_iter_view_depth) { any = true; continue; }   /* a call above is using it */
        iter_view_release(g_iter_view[d]);
        g_iter_view[d] = NULL;
    }
    g_iter_view_any = any;
}

/* Every slot, before the heap they live on goes (ray_heap_abandon,
 * ray_heap_destroy). */
void ray_iter_views_clear(void) {
    for (int d = 0; d < ITER_VIEW_SLOTS; d++) {
        if (g_iter_view[d]) iter_view_release(g_iter_view[d]);
        g_iter_view[d] = NULL;
    }
    g_iter_view_depth = 0;
    g_iter_view_any = false;
}

/* After the call: a view the function kept is plain, and owns a long
 * string's characters, which the slot notes. */
static inline __attribute__((always_inline)) void iter_view_kept_at(ray_t* v, ray_t** slot) {
    v->attrs = 0;
    if (iter_view_long_str(v)) {
        ray_retain(v->obj);
        *slot = (ray_t*)((uintptr_t)v | ITER_VIEW_OWNS);
    }
}

static __attribute__((noinline, cold)) void iter_view_kept(ray_t* v, int d) {
    iter_view_kept_at(v, &g_iter_view[d]);
}

static inline __attribute__((always_inline)) void iter_view_after(ray_t* v, int d) {
    if (__builtin_expect(v->rc != 1, 0)) iter_view_kept(v, d);
}

/* The call when the slot sp has no view ready: none yet, one the function
 * kept at an earlier call, which its holder has now, characters included
 * (a fresh view then), or one that owns a long string's characters from a
 * call that kept it and is free again (it gives them up).  dp is the
 * depth.  Both are the caller's addresses: the compiler treats a
 * thread-local read in a position-independent build as a call, and would
 * keep every argument in a saved register around it. */
static inline __attribute__((always_inline)) ray_t* call_fn2_view_cold(ray_t* fn, ray_t* left, ray_t* right,
                                                                        int elem_is_left, ray_t** sp, int* dp) {
    ray_t* elem = elem_is_left ? left : right;
    ray_t* slot = *sp;
    ray_t* v = (ray_t*)((uintptr_t)slot & ~ITER_VIEW_OWNS);
    if (v && v->rc == 1) {
        ray_release(v->obj);
        *sp = v;
    } else {
        if (v) ray_release(v);
        else g_iter_view_any = true;          /* a slot in use keeps it set */
        v = ray_alloc(0);                     /* a block or NULL */
        if (!v) {
            *sp = NULL;
            return ray_error("oom", NULL);
        }
        *sp = v;
    }
    v->type = elem->type;
    v->attrs = elem->attrs & RAY_ATTR_STR_COLCELL;
    v->i64 = elem->i64;
    int d = *dp;
    *dp = d + 1;
    ray_t* r = elem_is_left ? call_fn2(fn, v, right) : call_fn2(fn, left, v);
    *dp = d;
    if (v->rc != 1) iter_view_kept_at(v, sp);
    return r;
}

static __attribute__((noinline, cold)) ray_t* call_fn2_view_cold_l(ray_t* fn, ray_t* left, ray_t* right,
                                                                   ray_t** sp, int* dp) {
    return call_fn2_view_cold(fn, left, right, 1, sp, dp);
}

static __attribute__((noinline, cold)) ray_t* call_fn2_view_cold_r(ray_t* fn, ray_t* left, ray_t* right,
                                                                   ray_t** sp, int* dp) {
    return call_fn2_view_cold(fn, left, right, 0, sp, dp);
}

/* The call nested past the slots: a view of its own, which owns a long
 * string's characters if the function kept it. */
static __attribute__((noinline, cold)) ray_t* call_fn2_view_deep(ray_t* fn, ray_t* left, ray_t* right,
                                                                 int elem_is_left, int d) {
    ray_t* elem = elem_is_left ? left : right;
    ray_t* v = ray_alloc(0);                     /* a block or NULL */
    if (!v) return ray_error("oom", NULL);
    v->type = elem->type;
    v->attrs = elem->attrs & RAY_ATTR_STR_COLCELL;
    v->i64 = elem->i64;
    g_iter_view_depth = d + 1;
    ray_t* r = elem_is_left ? call_fn2(fn, v, right) : call_fn2(fn, left, v);
    g_iter_view_depth = d;
    if (v->rc != 1) {
        v->attrs = 0;
        if (iter_view_long_str(v)) ray_retain(v->obj);
    } else {
        v->type = -RAY_SYM;
    }
    ray_release(v);
    return r;
}

/* The call with the slot's view v, free and owning nothing, dp the depth
 * (the caller's address, as for call_fn2_view_cold): it
 * takes the symbol, the inline string or the borrowed characters; a SYM
 * cell's mark is not RAY_ATTR_STR_COLCELL, so a symbol's view is plain. */
static inline __attribute__((always_inline)) ray_t* call_fn2_view_at(ray_t* fn, ray_t* left, ray_t* right,
                                                                      int elem_is_left, ray_t* v, int* dp) {
    ray_t* elem = elem_is_left ? left : right;
    v->type = elem->type;
    v->attrs = elem->attrs & RAY_ATTR_STR_COLCELL;
    v->i64 = elem->i64;
    int d = *dp;
    *dp = d + 1;
    ray_t* r = elem_is_left ? call_fn2(fn, v, right) : call_fn2(fn, left, v);
    *dp = d;
    iter_view_after(v, d);
    return r;
}

static __attribute__((noinline)) ray_t* call_fn2_view_l(ray_t* fn, ray_t* left, ray_t* right, ray_t* v, int* dp) {
    return call_fn2_view_at(fn, left, right, 1, v, dp);
}

static __attribute__((noinline)) ray_t* call_fn2_view_r(ray_t* fn, ray_t* left, ray_t* right, ray_t* v, int* dp) {
    return call_fn2_view_at(fn, left, right, 0, v, dp);
}

/* fn(left, right), the iterated one of them a column's cell: given as a
 * view of it, the slot's for its depth when that is ready
 * (call_fn2_view_at), otherwise through call_fn2_view_cold or, nested past
 * the slots, call_fn2_view_deep. */
static inline ray_t* call_fn2_elem(ray_t* fn, ray_t* left, ray_t* right, int elem_is_left) {
    ray_t* e = elem_is_left ? left : right;
    if (__builtin_expect(!((e->type == -RAY_STR || e->type == -RAY_SYM) && (e->attrs & ITER_CELL_MARKS)), 1))
        return call_fn2(fn, left, right);
    int* dp = &g_iter_view_depth;
    int d = *dp;
    if (__builtin_expect(d >= ITER_VIEW_SLOTS, 0)) return call_fn2_view_deep(fn, left, right, elem_is_left, d);
    ray_t** sp = &g_iter_view[d];
    ray_t* slot = *sp;
    if (__builtin_expect(!slot || ((uintptr_t)slot & ITER_VIEW_OWNS) || slot->rc != 1, 0))
        return elem_is_left ? call_fn2_view_cold_l(fn, left, right, sp, dp) : call_fn2_view_cold_r(fn, left, right, sp, dp);
    return elem_is_left ? call_fn2_view_l(fn, left, right, slot, dp) : call_fn2_view_r(fn, left, right, slot, dp);
}

/* A compiled caller already occupies the VM's execution area. Lend the
 * iterator one area for all its calls, with the usual busy guard for
 * reentry. Restore the caller even on cancellation or a callback error. */
typedef struct {
    void* saved;
    ray_t* block;
} callback_area_t;

static inline void restore_callback_area(callback_area_t* area) {
    if (!area->block) return;
    __VM->exec_area = area->saved;
    __VM->exec_busy = true;
    ray_t** spare = ray_query_callback_spare();
    if (spare && !*spare) *spare = area->block;
    else ray_free(area->block);
}

/* Private compilation takes about four interpreted calls. Require enough
 * calls to amortize it even for a fresh lambda in every group (#3418). */
static inline callback_area_t prepare_callback(ray_t* fn, int64_t calls) {
    callback_area_t area = {0};
    if (RAY_UNLIKELY(calls >= QUERY_CALLBACK_MIN_CALLS && fn->type == RAY_LAMBDA && LAMBDA_CAPQ(fn)) &&
        ray_prepare_query_callback(fn, calls) && __VM->exec_busy) {
        /* Remove the block while in use so reentry cannot alias it. */
        ray_t** spare = ray_query_callback_spare();
        ray_t* block = spare && *spare ? *spare : ray_alloc(sizeof(ray_exec_t));
        if (spare) *spare = NULL;
        if (block && !RAY_IS_ERR(block)) {
            area.saved = __VM->exec_area;
            area.block = block;
            __VM->exec_area = ray_data(block);
            __VM->exec_busy = false;
        }
    }
    return area;
}

ray_t* ray_map_fn(ray_t** args, int64_t n) {
    if (n < 2 || n > 3) return ray_error("domain", "map: requires 2 or 3 args (fn and vec, or fn, val and vec), got %lld", (long long)n);
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);

    ray_t* fn = args[0];
    ray_t* val = NULL;
    ray_t* coll;

    if (n == 2) {
        /* Unary map: (map fn vec) */
        coll = args[1];
        if (RAY_IS_ERR(coll)) return coll;
        if (!is_collection(coll)) return ray_error("type", "map: vec arg must be a list, got %s", ray_type_name(coll->type));
    } else {
        /* Binary map: (map fn val vec) — apply fn(val, elem) */
        val = args[1];
        coll = args[2];
        if (RAY_IS_ERR(coll)) return coll;
        /* If vec is scalar, just call fn(val, vec) once */
        if (!is_collection(coll)) return call_fn2_elem(fn, val, coll, 0);
    }

    int64_t len = ray_len(coll);
    if (len == 0) return ray_list_new(0);  /* no callback result to infer */
    if (n == 2) {
        ray_t* w = map_whole(fn, coll, len);
        if (w) return w;
    }
    callback_area_t area __attribute__((cleanup(restore_callback_area))) =
        prepare_callback(fn, len);
    ray_t* result = NULL;
    ray_dup_copy_t dup;
    ray_dup_copy_begin(&dup);
    ray_t* err = map_walk(fn, n == 3 ? val : NULL, coll, 0, len, len, &result, &dup);
    return map_finish(err, result, &dup);
}

/* ── pmap (#1248) ─────────────────────────────────────────────────────────
 *
 * map's forms and results, the calls made on the pool's workers when the
 * function is proven pure (ray_pmap_fn_pure): deterministic, no effect, no
 * input but its arguments, so the order the calls run in cannot be seen.
 * Anything not proven runs as map.
 *
 * Granularity: an input of fewer than PMAP_MIN_LEN elements is map's call
 * outright, and so is one whose timed calls dispatched to the pool
 * themselves (their kernels already use the workers).  Otherwise the calls start on the calling thread as map's do, timed
 * (the clock read after 1, 2, 4, 8, ... calls: see the probe below), for up to PMAP_WARM_NS.  The
 * rest go to the workers only when a call costs at
 * least PMAP_MIN_CALL_NS (below that, handing each result back to the
 * calling thread's heap costs about as much as the call) and the rest
 * would take at least PMAP_MIN_REST_NS; otherwise they stay here, so a
 * small or cheap input costs what map costs.  Each worker runs one task
 * on a VM of its own, taking chunks of elements from a shared cursor,
 * each about PMAP_CHUNK_NS of calls at the probe's estimate.
 *
 * A probe on a prefix is fooled by an input whose later calls are cheaper
 * (heavy first elements, a cheap tail).  Dispatched cheap calls cost more
 * than map's (each touches the function's shared objects, whose counts
 * then move between cores), so the workers time their chunks: once a
 * worker's last PMAP_WIN_CALLS calls average under an eighth of the
 * estimate and under PMAP_MIN_CALL_NS, no chunk more is taken and the rest
 * run on the calling thread as map's do.  A wrong dispatch then costs a
 * few chunks per worker.
 *
 * Errors: an error at element i stops the workers from starting elements
 * past i.  The task that met it keeps it with its context (the thread's
 * message and usage, the frames its unwind recorded) and leaves its own
 * thread as it found it.  When the first element left without a value is
 * that error's, the calling thread takes the context on as map's call
 * would have left it and answers the error: a failed element runs once
 * (#2579).  Any other element left without a value (a skip, a cancel) is
 * evaluated on the calling thread and the walk goes on there as map's, so
 * the error, its context and an interrupt are map's. */
#define PMAP_MIN_LEN      16
#define PMAP_WARM_NS      (100 * 1000)
#define PMAP_MIN_CALL_NS  (4 * 1000)
#define PMAP_MIN_REST_NS  (1000 * 1000)
#define PMAP_CHUNK_NS     (50 * 1000)
#define PMAP_WIN_CALLS    8

/* A task's failed element: its error, the thread's error state and the
 * frames the unwind recorded, as they stood just after the call. */
typedef struct {
    int64_t           i;       /* the element, -1: none */
    ray_t*            err;
    ray_t*            frames;  /* a list of frames, NULL: none */
    ray_error_state_t st;
    int64_t           refused; /* the task VM's refusals (#1962), summed by the caller when restricted */
} pmap_fail_t;

typedef struct {
    ray_t*   fn;
    ray_t*   val;              /* (pmap f val x): the left argument, else NULL */
    ray_t*   coll;
    ray_t**  out;              /* one value per element, NULL until made */
    pmap_fail_t* fail;         /* one per task */
    int64_t  len, chunk;
    bool     restricted;       /* the caller's -U state, given to each worker VM */
    _Atomic(int64_t) next;     /* the next element no task has taken */
    _Atomic(int64_t) stop;     /* lowest element that failed: later ones are not started */
    double   cheap_ns;         /* a call under this, on average, is far cheaper than the probe's */
    _Atomic(bool)    cheap;    /* the calls proved too cheap: no further chunk is taken */
} pmap_ctx_t;

static ray_t* pmap_call(ray_t* fn, ray_t* val, ray_t* coll, int64_t i) {
    int owned = 0;
    ray_t* elem = iter_elem(coll, i, &owned);
    ray_t* value;
    if (RAY_IS_ERR(elem)) value = elem;
    else if (!val)        value = call_fn1(fn, elem);
    else                  value = call_fn2(fn, val, elem);
    if (owned) ray_release(elem);
    if (value && ray_is_lazy(value)) value = ray_lazy_materialize(value);
    return value;
}

static _Atomic(int64_t) g_pmap_par_elems;   /* test hook: elements a pmap dispatch evaluated */
/* The workers' clock (thread-safe); a test seam replaces it. */
static int64_t pmap_clock_default(void) { return ray_profile_now_ns(); }
static int64_t (*g_pmap_task_clock)(void) = pmap_clock_default;
void ray_pmap_test_task_clock(int64_t (*fn)(void)) { g_pmap_task_clock = fn ? fn : pmap_clock_default; }
int64_t ray_pmap_test_parallel_elems(void) { return atomic_load(&g_pmap_par_elems); }

/* Keep the task's failed element i: its error, the thread's error state
 * and the frames recorded past the first n0 of the VM's trace, which goes
 * back to those n0, as does the thread's error state to *st0. */
static __attribute__((noinline, cold)) void pmap_keep_fail(pmap_fail_t* f, int64_t i, ray_t* err,
                                                            int64_t n0, const ray_error_state_t* st0) {
    f->i = i;
    f->err = err;
    ray_error_state_save(&f->st);
    ray_t* tr = __VM->trace;
    int64_t n = tr ? tr->len : 0;
    if (n > n0) {
        ray_t** fr = (ray_t**)ray_data(tr);
        ray_t* l = ray_list_new(n - n0);
        if (l && !RAY_IS_ERR(l)) {
            for (int64_t k = n0; k < n; k++) { ray_retain(fr[k]); ((ray_t**)ray_data(l))[l->len++] = fr[k]; }
            f->frames = l;
        } else if (l) ray_error_free(l);
        if (n0 == 0) { ray_release(tr); __VM->trace = NULL; }
        else { for (int64_t k = n0; k < n; k++) ray_release(fr[k]); tr->len = n0; }
    }
    ray_error_state_restore(st0);
}

/* The calling thread takes on a task's failed element's context, as the
 * call there would have left it, and answers its error. */
static __attribute__((noinline, cold)) ray_t* pmap_take_fail(pmap_fail_t* f) {
    ray_t* fr = f->frames;
    f->frames = NULL;
    if (fr) {
        if (!__VM->trace) __VM->trace = fr;
        else {
            for (int64_t k = 0; k < fr->len; k++) {
                ray_t* t = ray_list_append(__VM->trace, ((ray_t**)ray_data(fr))[k]);
                if (t && !RAY_IS_ERR(t)) __VM->trace = t;
                else { ray_error_free(t); break; }
            }
            ray_release(fr);
        }
    }
    ray_error_state_restore(&f->st);
    ray_t* err = f->err;
    f->err = NULL;
    return err;
}

static void pmap_task(void* raw, uint32_t wid, int64_t t0, int64_t t1) {
    (void)wid; (void)t1;
    pmap_ctx_t* c = (pmap_ctx_t*)raw;
    /* a pool worker has no VM: one for this task, as a hook dispatch binds
     * one (core/ipc.c); the calling thread, worker 0, has its own */
    ray_vm_t* own = NULL;
    ray_t* own_exec = NULL;
    if (!__VM) {
        own = (ray_vm_t*)ray_alloc_raw(sizeof(ray_vm_t));
        if (!own) return;                     /* its elements stay NULL: redone by the caller */
        ray_vm_init(own, -1);
        own->restricted = c->restricted;
        /* The task's calls run in one exec area from this worker's heap: a
         * VM's own sys-mapped area would cost a map and an unmap per task.
         * Without it every call takes a heap block of its own. */
        own_exec = ray_alloc(sizeof(ray_exec_t));
        if (own_exec && !RAY_IS_ERR(own_exec)) own->exec_area = ray_data(own_exec);
        else { own_exec = NULL; own->exec_busy = true; }
        __VM = own;
    }
    int64_t done = 0, win_ns = 0, win_calls = 0;
    /* the trace and error state a failed call leaves are put back to these */
    int64_t n0 = __VM->trace ? __VM->trace->len : 0;
    ray_error_state_t st0;
    ray_error_state_save(&st0);
    for (;;) {
        if (atomic_load_explicit(&c->cheap, memory_order_relaxed)) break;
        int64_t ts = g_pmap_task_clock();
        int64_t lo = atomic_fetch_add_explicit(&c->next, c->chunk, memory_order_relaxed);
        if (lo >= c->len) break;
        int64_t hi = lo + c->chunk < c->len ? lo + c->chunk : c->len;
        bool stop = false;
        for (int64_t i = lo; i < hi; i++) {
            if (i > atomic_load_explicit(&c->stop, memory_order_relaxed) || ray_interrupted()) {
                stop = true;
                break;
            }
            ray_t* v = pmap_call(c->fn, c->val, c->coll, i);
            if (!v || RAY_IS_ERR(v)) {
                if (v) pmap_keep_fail(&c->fail[t0], i, v, n0, &st0);   /* the caller answers it */
                int64_t cur = atomic_load_explicit(&c->stop, memory_order_relaxed);
                while (i < cur && !atomic_compare_exchange_weak_explicit(
                           &c->stop, &cur, i, memory_order_relaxed, memory_order_relaxed)) {}
                stop = true;
                break;
            }
            c->out[i] = v;
            done++;
        }
        if (stop) break;
        /* This worker's last PMAP_WIN_CALLS calls or more, as timed here
         * (contention for the shared objects included), average far under
         * the probe's estimate and under PMAP_MIN_CALL_NS: the probe's
         * calls were not these.  No more chunks are taken; the rest run on
         * the calling thread, as map's do. */
        win_ns += g_pmap_task_clock() - ts;
        win_calls += hi - lo;
        if (win_calls >= PMAP_WIN_CALLS) {
            if ((double)win_ns < c->cheap_ns * (double)win_calls)
                atomic_store_explicit(&c->cheap, true, memory_order_relaxed);
            win_ns = win_calls = 0;
        }
    }
    atomic_fetch_add_explicit(&g_pmap_par_elems, done, memory_order_relaxed);
    if (own) {
        c->fail[t0].refused = own->refused;   /* this task's slot: no other writes it */
        if (own->raise_val) ray_release(own->raise_val);
        if (own->return_val) ray_release(own->return_val);
        if (own->trace) ray_release(own->trace);
        if (own_exec) ray_free(own_exec);
        __VM = NULL;
        ray_free_raw(own);
    }
}

static __attribute__((noinline)) ray_t* pmap_run(ray_t** args, int64_t n);

/* The probe's clock; a test seam replaces it with scripted readings. */
static int64_t (*g_pmap_clock)(void) = pmap_clock_default;
void ray_pmap_test_clock(int64_t (*fn)(void)) { g_pmap_clock = fn ? fn : pmap_clock_default; }
/* Whether the dispatch takes the function as pure; a test seam replaces it. */
static bool (*g_pmap_pure)(ray_t*) = ray_pmap_fn_pure;
void ray_pmap_test_pure(bool (*fn)(ray_t*)) { g_pmap_pure = fn ? fn : ray_pmap_fn_pure; }

/* Fewer than PMAP_MIN_LEN elements (any short container; map answers for
 * whatever it holds): map's call, with nothing set up before it. */
ray_t* ray_pmap_fn(ray_t** args, int64_t n) {
    if (n < 2 || n > 3) return ray_map_fn(args, n);
    ray_t* c = args[n - 1];
    if ((uintptr_t)c > 31 && c->type >= 0 && c->len < PMAP_MIN_LEN) return ray_map_fn(args, n);
    return pmap_run(args, n);
}

static __attribute__((noinline)) ray_t* pmap_run(ray_t** args, int64_t n) {
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);
    ray_t* fn = args[0];
    ray_t* val = n == 3 ? args[1] : NULL;
    ray_t* coll = args[n - 1];
    if (RAY_IS_ERR(coll) || !is_collection(coll)) return ray_map_fn(args, n);
    int64_t len = ray_len(coll);
    ray_pool_t* pool = ray_pool_get();
    /* Parallel only where it can be sound: a pool with workers and no
     * dispatch in flight (pmap inside another's call runs as map), no
     * query on this thread (a body sees the query's columns there, a
     * worker does not) and no call profile being taken.  The function is
     * proven pure only when the calls turn out to be worth a dispatch. */
    if (len < 2 || !ray_pool_par_dispatch_ok(pool, len, 2) || ray_pool_on_worker() ||
        ray_active_query_table() || ray_callprof_on() || g_ray_profile.active)
        return ray_map_fn(args, n);

    /* map's walk, timed while it goes: once the calls made so far took
     * PMAP_WARM_NS the rest either go to the workers or run on here in
     * map's loop.  The workers' values are taken from `out` in order; the
     * first one missing there (an error, a skip, a cancel) and every one
     * after it are made here again. */
    ray_t* result = NULL;
    ray_t* ret = NULL;
    ray_t** out = NULL;
    pmap_fail_t* fail = NULL;
    uint32_t workers = 0;
    ray_dup_copy_t dup;
    ray_dup_copy_begin(&dup);
    int64_t i = 0;
    /* The probe.  The clock is read after 1, 2, 4, 8, ... calls; the first
     * call is left out of the estimate (it pays the cold caches and page
     * faults of the input), and each later reading closes a window of
     * calls.  A call's cost is the lower of the last two windows' per-call
     * times, so one window a stall or a clock jump stretched does not make
     * cheap calls look heavy; a clock that does not move forwards ends the
     * probe on map's path.  The decision is taken once the windows cover
     * PMAP_WARM_NS.  Whether the calls woke the pool themselves is counted
     * only while the probe runs (ray_pool_windows_arm). */
    ray_pool_windows_arm(true);
    uint64_t w0 = ray_pool_windows();
    int64_t t1 = 0, t_prev = 0, c_prev = 0;
    double per_prev = -1;
    for (int64_t k = 1; !ret && i < len; k *= 2) {
        int64_t to = k < len ? k : len;
        ret = map_walk(fn, val, coll, i, to, len, &result, &dup);
        i = to;
        if (ret || i >= len) break;
        int64_t now = g_pmap_clock();
        if (i == 1) { t1 = t_prev = now; c_prev = 1; continue; }
        if (now <= t_prev) break;                       /* the clock did not move on */
        double per = (double)(now - t_prev) / (double)(i - c_prev);
        double low = per_prev < 0 ? -1 : (per < per_prev ? per : per_prev);
        per_prev = per; t_prev = now; c_prev = i;
        if (low < 0 || now - t1 < PMAP_WARM_NS) continue;
        if (low < PMAP_MIN_CALL_NS || low * (double)(len - i) < PMAP_MIN_REST_NS) break;
        /* A body that dispatches to the pool itself already has the
         * workers: on a worker its kernels run inline, so the dispatch
         * would trade that parallelism for running several calls at once,
         * each with its whole working set (several large vectors instead
         * of one the caches hold).  It stays here, as map's calls. */
        if (ray_pool_windows() != w0) break;
        ray_lambda_ready(fn);   /* compiled here, before any worker calls it */
        if (!g_pmap_pure(fn)) break;   /* judged as compiled */
        workers = ray_pool_total_workers(pool);
        out = (ray_t**)ray_alloc_raw((size_t)len * sizeof(ray_t*));
        fail = (pmap_fail_t*)ray_alloc_raw((size_t)workers * sizeof(pmap_fail_t));
        if (!out || !fail) {
            if (out) ray_free_raw(out);
            if (fail) ray_free_raw(fail);
            out = NULL; fail = NULL;
            break;
        }
        memset(out, 0, (size_t)len * sizeof(ray_t*));
        for (uint32_t w = 0; w < workers; w++) fail[w] = (pmap_fail_t){ .i = -1 };
        ray_pool_windows_arm(false);
        /* A chunk is about PMAP_CHUNK_NS of calls at the probe's cost, so
         * taking one (a cursor bump, two clock reads) is a small share of
         * it, and calls far cheaper than the probe saw are found after a
         * few of them; no more than 1/16 of a worker's share either. */
        int64_t chunk = (int64_t)(PMAP_CHUNK_NS / low);
        int64_t share = (len - i) / ((int64_t)workers * 16);
        if (chunk > share) chunk = share;
        if (chunk < 1) chunk = 1;
        pmap_ctx_t ctx = { .fn = fn, .val = val, .coll = coll, .out = out, .fail = fail, .len = len,
                           .chunk = chunk, .restricted = __VM->restricted,
                           .cheap_ns = low / 8 < PMAP_MIN_CALL_NS ? low / 8 : PMAP_MIN_CALL_NS,
                           .next = i, .stop = INT64_MAX };
        ray_pool_dispatch_n(pool, pmap_task, &ctx, workers);
        /* the task VMs' refusals (#1962), counted only when restricted */
        if (ctx.restricted)
            for (uint32_t w = 0; w < workers; w++) __VM->refused += fail[w].refused;
        ray_pool_windows_arm(true);   /* balanced by the disarm below */
        break;
    }
    ray_pool_windows_arm(false);
    for (; !ret && out && i < len && out[i]; i++) {    /* the workers' values */
        ray_t* value = out[i];
        out[i] = NULL;
        ret = map_collect(&result, value, i, len, &dup);
    }
    /* the first element without a value failed on a task: its error */
    for (uint32_t w = 0; !ret && fail && i < len && w < workers; w++)
        if (fail[w].i == i) ret = pmap_take_fail(&fail[w]);
    if (!ret && i < len) ret = map_walk(fn, val, coll, i, len, len, &result, &dup);   /* the rest */
    if (ret) ray_dup_cell_end(&dup);
    else {
        result = map_finish(NULL, result, &dup);
        if (RAY_IS_ERR(result)) { ret = result; result = NULL; }
    }
    if (out) {
        for (int64_t j = 0; j < len; j++) if (out[j]) ray_release(out[j]);
        ray_free_raw(out);
        for (uint32_t w = 0; w < workers; w++) {
            if (fail[w].err) ray_error_free(fail[w].err);
            if (fail[w].frames) ray_release(fail[w].frames);
        }
        ray_free_raw(fail);
    }
    if (ret) { if (result) ray_release(result); return ret; }
    return result;
}

/* (fold fn vec) or (fold fn init vec) — reduce with binary fn */
ray_t* ray_fold_fn(ray_t** args, int64_t n) {
    if (n < 2) return ray_error("domain", "fold: requires at least 2 args (fn and vec), got %lld", (long long)n);
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);

    ray_t* fn = args[0];
    ray_t* coll = args[n == 2 ? 1 : 2];
    if (RAY_IS_ERR(coll)) return coll;
    if (!is_collection(coll)) return ray_error("type", "fold: vec arg must be a list, got %s", ray_type_name(coll->type));
    int64_t len = ray_len(coll);
    ray_t* acc;
    int64_t start;
    if (n == 2) {
        /* (fold fn vec) — use first element as initial value */
        if (len == 0) return ray_error("domain", "fold: empty list has no initial value, got %lld", (long long)len);
        acc = iter_elem_owned(coll, 0);
        if (RAY_IS_ERR(acc)) return acc;
        start = 1;
    } else {
        /* (fold fn init vec) */
        ray_retain(args[1]);
        acc = args[1];
        start = 0;
    }
    callback_area_t area __attribute__((cleanup(restore_callback_area))) =
        prepare_callback(fn, len - start);
    for (int64_t i = start; i < len; i++) {
        if (WALK_CANCELLED(i)) { ray_release(acc); return WALK_CANCEL_ERR(); }
        int owned = 0;
        ray_t* elem = iter_elem(coll, i, &owned);
        ray_t* next = RAY_IS_ERR(elem) ? elem : call_fn2(fn, acc, elem);
        if (owned) ray_release(elem);
        ray_release(acc);
        if (RAY_IS_ERR(next)) return next;
        acc = next;
    }
    return acc;
}

/* Typed prefix-scan kernels for the native arithmetic operators.  The
 * generic scan below boxes each element and drives the full
 * call machinery per element — and, worse, RETURNS a LIST of boxed
 * atoms, so every downstream vector op on the running sums degrades to
 * the boxed paths too (the q28 20-row moving average spent ~13ms on
 * 45k rows this way).  For (scan + vec) / (scan * vec) over numeric
 * typed vectors, run one tight per-width loop and return a TYPED
 * vector.  Per-step semantics mirror ray_add_fn / ray_mul_fn exactly:
 * floats — plain IEEE ops, NaN (the F64 null) propagates and sticks;
 * ints — same-width wrap-truncate arithmetic (make_typed_int), null
 * sentinel propagation is sticky, and a wrap that lands on the
 * sentinel reads as null downstream exactly like the boxed path. */
static ray_t* scan_typed_arith(ray_t* fn, ray_t* init, ray_t* vec) {
    if (fn->type != RAY_BINARY || !vec || !ray_is_vec(vec) || vec->len <= 0)
        return NULL;
    ray_binary_fn bf = (ray_binary_fn)(uintptr_t)fn->i64;
    bool is_add = (bf == ray_add_fn);
    if (!is_add && bf != ray_mul_fn) return NULL;
    int8_t t = vec->type;
    if (t != RAY_F64 && t != RAY_I64 && t != RAY_I32 && t != RAY_I16)
        return NULL;
    if (init && init->type != -t) return NULL;
    int64_t len = vec->len;
    ray_t* out = ray_vec_new(t, len);
    if (!out || RAY_IS_ERR(out)) { if (out) ray_release(out); return NULL; }
    out->len = len;
    /* Sentinel-bearing partials downstream: mirror the DAG convention —
     * advertise nulls when the source does. */
    out->attrs |= (vec->attrs & RAY_ATTR_HAS_NULLS);
    if (t == RAY_F64) {
        const double* restrict v = (const double*)ray_data(vec);
        double* restrict o = (double*)ray_data(out);
        if (init) {
            double acc = RAY_ATOM_IS_NULL(init) ? NULL_F64 : init->f64;
            if (is_add) for (int64_t i = 0; i < len; i++) { acc += v[i]; o[i] = acc; }
            else        for (int64_t i = 0; i < len; i++) { acc *= v[i]; o[i] = acc; }
            if (acc != acc) out->attrs |= RAY_ATTR_HAS_NULLS;
        } else {
            double acc = v[0];
            o[0] = acc;
            if (is_add) for (int64_t i = 1; i < len; i++) { acc += v[i]; o[i] = acc; }
            else        for (int64_t i = 1; i < len; i++) { acc *= v[i]; o[i] = acc; }
        }
        return out;
    }
    #define SCAN_INT_LOOP(CT, SENT, IVAL)                                     \
        do {                                                                  \
            const CT* restrict v = (const CT*)ray_data(vec);                  \
            CT* restrict o = (CT*)ray_data(out);                              \
            CT acc;                                                           \
            int64_t start;                                                    \
            if (init) {                                                       \
                acc = RAY_ATOM_IS_NULL(init) ? (SENT) : (IVAL);               \
                start = 0;                                                    \
            } else {                                                          \
                acc = v[0];                                                   \
                o[0] = acc;                                                   \
                start = 1;                                                    \
            }                                                                 \
            for (int64_t i = start; i < len; i++) {                           \
                CT x = v[i];                                                  \
                if (acc == (SENT) || x == (SENT)) acc = (SENT);               \
                else acc = is_add                                             \
                    ? (CT)((uint64_t)acc + (uint64_t)x)                       \
                    : (CT)((uint64_t)acc * (uint64_t)x);                      \
                o[i] = acc;                                                   \
            }                                                                 \
            if (acc == (SENT)) out->attrs |= RAY_ATTR_HAS_NULLS;              \
        } while (0)
    if (t == RAY_I64)      SCAN_INT_LOOP(int64_t, NULL_I64, init->i64);
    else if (t == RAY_I32) SCAN_INT_LOOP(int32_t, NULL_I32, init->i32);
    else                   SCAN_INT_LOOP(int16_t, NULL_I16, init->i16);
    #undef SCAN_INT_LOOP
    return out;
}

/* (prior fn vec) — pairwise combinator over adjacent elements:
 * out[i] = (fn v[i] v[i-1]) for i >= 1, out[0] = (fn v[0] v[0]) — the
 * self-pair start matches the concat/take shift idiom it replaces
 * (prev[0] = v[0]).
 * The six comparison operators over null-free
 * numeric/temporal typed vectors (plus ==//= over SYM, where adjacent
 * same-vector ids, including null id0, compare directly) run one fused pass returning a BOOL
 * vector — no shifted copy, no boxing.  Everything else falls to the
 * generic per-pair application returning a LIST, mirroring scan. */
static ray_t* prior_typed_cmp(ray_t* fn, ray_t* vec) {
    if (fn->type != RAY_BINARY || !vec || !ray_is_vec(vec) || vec->len <= 0)
        return NULL;
    /* SYM EQ/NE compare canonical same-vector ids, including null id0;
     * nullable numeric comparisons still need the generic atom path. */
    if (vec->type != RAY_SYM && ray_vec_may_have_nulls(vec)) return NULL;
    ray_binary_fn bf = (ray_binary_fn)(uintptr_t)fn->i64;
    int op;                                   /* 0:< 1:> 2:<= 3:>= 4:== 5:!= */
    if      (bf == ray_lt_fn)  op = 0;
    else if (bf == ray_gt_fn)  op = 1;
    else if (bf == ray_lte_fn) op = 2;
    else if (bf == ray_gte_fn) op = 3;
    else if (bf == ray_eq_fn)  op = 4;
    else if (bf == ray_neq_fn) op = 5;
    else return NULL;
    int8_t t = vec->type;
    bool is_sym = (t == RAY_SYM);
    if (is_sym && op != 4 && op != 5) return NULL;  /* SYM ordering → generic */
    if (!is_sym) switch (t) {
        case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
        case RAY_DATE: case RAY_TIME: case RAY_TIMESTAMP:
        case RAY_F64: case RAY_F32: break;
        default: return NULL;
    }
    int64_t n = vec->len;
    ray_t* out = ray_vec_new(RAY_BOOL, n);
    /* Allocation failure after admission must not switch BOOL to LIST. */
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    uint8_t* restrict o = (uint8_t*)ray_data(out);
    #define PRIOR_CMP_LOOP(READ)                                          \
        do {                                                              \
            int64_t prev = READ(0);                                       \
            o[0] = (uint8_t)((op == 2) | (op == 3) | (op == 4));          \
            for (int64_t i = 1; i < n; i++) {                             \
                int64_t cur = READ(i);                                    \
                uint8_t r;                                                \
                switch (op) {                                             \
                    case 0: r = cur <  prev; break;                       \
                    case 1: r = cur >  prev; break;                       \
                    case 2: r = cur <= prev; break;                       \
                    case 3: r = cur >= prev; break;                       \
                    case 4: r = cur == prev; break;                       \
                    default: r = cur != prev; break;                      \
                }                                                         \
                o[i] = r;                                                 \
                prev = cur;                                               \
            }                                                             \
        } while (0)
    if (is_sym) {
        const void* d = ray_data(vec);
        uint8_t at = vec->attrs;
        #define RD_SYM(i) ((int64_t)ray_read_sym(d, (i), RAY_SYM, at))
        PRIOR_CMP_LOOP(RD_SYM);
        #undef RD_SYM
    } else if (t == RAY_F64 || t == RAY_F32) {
        /* Float compares must stay in the float domain (NaN, fractions). */
        const void* d = ray_data(vec);
        double prev = (t == RAY_F64) ? ((const double*)d)[0]
                                     : (double)((const float*)d)[0];
        o[0] = (uint8_t)((op == 2) | (op == 3) | (op == 4));
        /* NaN self-compare: <=/>=/== on a NaN first element is false —
         * overwrite the constant start for that case. */
        if (prev != prev) o[0] = (uint8_t)(op == 5);
        for (int64_t i = 1; i < n; i++) {
            double cur = (t == RAY_F64) ? ((const double*)d)[i]
                                        : (double)((const float*)d)[i];
            uint8_t r;
            switch (op) {
                case 0: r = cur <  prev; break;
                case 1: r = cur >  prev; break;
                case 2: r = cur <= prev; break;
                case 3: r = cur >= prev; break;
                case 4: r = cur == prev; break;
                default: r = cur != prev; break;
            }
            o[i] = r;
            prev = cur;
        }
    } else {
        const void* d = ray_data(vec);
        uint8_t at = vec->attrs;
        #define RD_I(i) read_col_i64(d, (i), t, at)
        PRIOR_CMP_LOOP(RD_I);
        #undef RD_I
    }
    #undef PRIOR_CMP_LOOP
    return out;
}

/* (prior f v) for f one of + - * over a numeric vector: f over v and v
 * shifted down one row (its first row repeated), which is what the
 * cell-by-cell call gives, nulls and overflow included, as one vector op
 * instead of a boxed cell per row; so its type does not depend on whether
 * the vector holds a null.  NULL for any other shape. */
static ray_t* prior_typed_arith(ray_t* fn, ray_t* vec) {
    if (fn->type != RAY_BINARY || !vec || !ray_is_vec(vec) || vec->len <= 0 ||
        (vec->attrs & RAY_ATTR_SLICE))
        return NULL;
    ray_binary_fn bf = (ray_binary_fn)(uintptr_t)fn->i64;
    if (bf != ray_add_fn && bf != ray_sub_fn && bf != ray_mul_fn) return NULL;
    int8_t t = vec->type;
    if (t != RAY_I16 && t != RAY_I32 && t != RAY_I64 && t != RAY_F64) return NULL;
    int64_t n = vec->len;
    size_t esz = (size_t)ray_elem_size(t);
    ray_t* sh = ray_vec_new(t, n);
    if (!sh || RAY_IS_ERR(sh)) return sh ? sh : ray_error("oom", NULL);
    sh->len = n;
    const char* d = (const char*)ray_data(vec);
    char* o = (char*)ray_data(sh);
    memcpy(o, d, esz);
    memcpy(o + esz, d, (size_t)(n - 1) * esz);
    /* the shifted copy holds the same null cells, one row down */
    if (ray_vec_may_have_nulls(vec)) sh->attrs |= RAY_ATTR_HAS_NULLS;
    /* The evaluator's own vector dispatch for an atomic builtin (eval.c):
     * call_fn2 would map it cell by cell. */
    ray_t* r = (fn->attrs & RAY_FN_RESTRICTED) ? NULL
             : atomic_map_binary_op(bf, RAY_FN_OPCODE(fn), vec, sh);
    ray_release(sh);
    if (!r) return NULL;
    if (!RAY_IS_ERR(r) && ray_is_lazy(r)) r = ray_lazy_materialize(r);
    if (!r || RAY_IS_ERR(r)) return r ? r : ray_error("oom", NULL);
    if (!ray_is_vec(r) || r->type == RAY_LIST || r->len != n) { ray_release(r); return NULL; }
    return r;
}

ray_t* ray_prior_fn(ray_t** args, int64_t n) {
    if (n < 2) return ray_error("domain", "prior: requires fn and vec args, got %lld", (long long)n);
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);
    ray_t* fn = args[0];
    {
        ray_t* fast = prior_typed_cmp(fn, args[1]);
        if (fast) return fast;
        fast = prior_typed_arith(fn, args[1]);
        if (fast) return fast;
    }
    ray_t* _bx = NULL;
    ray_t* vec = unbox_vec_arg(args[1], &_bx);
    if (RAY_IS_ERR(vec)) return vec;
    if (!is_list(vec)) { if (_bx) ray_release(_bx); return ray_error("type", "prior: vec arg must be a list, got %s", ray_type_name(vec->type)); }
    int64_t len = ray_len(vec);
    ray_t* result = ray_alloc(len > 0 ? len * (int64_t)sizeof(ray_t*) : 0);
    if (!result) { if (_bx) ray_release(_bx); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    result->len = len;
    if (len == 0) { if (_bx) ray_release(_bx); return result; }
    ray_t** out = (ray_t**)ray_data(result);
    ray_t** elems = (ray_t**)ray_data(vec);
    for (int64_t i = 0; i < len; i++) {
        out[i] = WALK_CANCELLED(i) ? WALK_CANCEL_ERR()
                                   : call_fn2(fn, elems[i], elems[i > 0 ? i - 1 : 0]);
        if (RAY_IS_ERR(out[i])) {
            for (int64_t j = 0; j < i; j++) ray_release(out[j]);
            result->len = 0; ray_release(result); if (_bx) ray_release(_bx);
            return out[i];
        }
    }
    if (_bx) ray_release(_bx);
    return result;
}

/* (scan fn vec) or (scan fn init vec) — running fold, returns vector/list of partial results */
ray_t* ray_scan_fn(ray_t** args, int64_t n) {
    if (n < 2 || n > 3) return ray_error("domain", "scan: requires 2 or 3 args (fn [init] vec), got %lld", (long long)n);
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);

    ray_t* fn = args[0];
    ray_t* init = (n == 3) ? args[1] : NULL;
    ray_t* coll = args[n == 2 ? 1 : 2];
    if (RAY_IS_ERR(coll)) return coll;
    {
        ray_t* fast = scan_typed_arith(fn, init, coll);
        if (fast) return fast;
    }
    if (!is_collection(coll)) return ray_error("type", "scan: vec arg must be a list, got %s", ray_type_name(coll->type));
    int64_t len = ray_len(coll);

    ray_t* result = ray_alloc(len * sizeof(ray_t*));
    if (!result) return ray_error("oom", NULL);
    result->type = RAY_LIST;
    result->len = 0;
    if (len == 0) return result;
    ray_t** out = (ray_t**)ray_data(result);

    callback_area_t area __attribute__((cleanup(restore_callback_area))) =
        prepare_callback(fn, len - (init ? 0 : 1));
    if (init) {
        int owned = 0;
        ray_t* elem = iter_elem(coll, 0, &owned);
        ray_t* first = RAY_IS_ERR(elem) ? elem : call_fn2(fn, init, elem);
        if (owned) ray_release(elem);
        if (RAY_IS_ERR(first)) { ray_release(result); return first; }
        out[0] = first;
    } else {
        out[0] = iter_elem_owned(coll, 0);
        if (RAY_IS_ERR(out[0])) { ray_t* err = out[0]; ray_release(result); return err; }
    }
    result->len = 1;
    for (int64_t i = 1; i < len; i++) {
        if (WALK_CANCELLED(i)) { ray_release(result); return WALK_CANCEL_ERR(); }
        int owned = 0;
        ray_t* elem = iter_elem(coll, i, &owned);
        ray_t* next = RAY_IS_ERR(elem) ? elem : call_fn2(fn, out[i - 1], elem);
        if (owned) ray_release(elem);
        if (RAY_IS_ERR(next)) { ray_release(result); return next; }
        out[i] = next;
        result->len = i + 1;
    }
    return result;
}

/* (filter vec mask) — filter vector by boolean mask */
ray_t* ray_filter_fn(ray_t* vec, ray_t* mask) {
    if (ray_is_lazy(vec)) vec = ray_lazy_materialize(vec);
    if (ray_is_lazy(mask)) mask = ray_lazy_materialize(mask);
    /* A .parquet.scan source is the table it reads (see ray_take_fn). */
    ray_t* scan = ray_parquet_source_table(vec);
    if (scan) {
        if (RAY_IS_ERR(scan)) return scan;
        ray_t* r = ray_filter_fn(scan, mask); ray_release(scan); return r;
    }

    /* Table filter: apply mask to each column */
    if (vec->type == RAY_TABLE && ray_is_vec(mask) && mask->type == RAY_BOOL) {
        int64_t ncols = ray_table_ncols(vec);
        int64_t nrows = ray_table_nrows(vec);
        if (nrows != mask->len) return ray_error("length", "filter: mask length must equal table row count %lld, got %lld", (long long)nrows, (long long)mask->len);
        ray_t* result = ray_table_new(ncols);
        if (RAY_IS_ERR(result)) return result;
        for (int64_t c = 0; c < ncols; c++) {
            int64_t cn = ray_table_col_name(vec, c);
            ray_t* src_col = ray_table_col_idx(vec, c);
            if (src_col && RAY_IS_ERR(src_col)) { ray_release(result); return src_col; }
            ray_t* filtered = ray_filter_fn(src_col, mask);
            if (RAY_IS_ERR(filtered)) { ray_release(result); return filtered; }
            result = ray_table_add_col(result, cn, filtered);
            ray_release(filtered);
            if (RAY_IS_ERR(result)) return result;
        }
        return result;
    }

    /* String filter: STR atom + bool mask → filter characters */
    if (ray_is_atom(vec) && (-vec->type) == RAY_STR && ray_is_vec(mask) && mask->type == RAY_BOOL) {
        const char* sp = ray_str_ptr(vec);
        size_t slen = ray_str_len(vec);
        int64_t mlen = mask->len;
        if ((int64_t)slen != mlen) return ray_error("length", "filter: mask length must equal string length %lld, got %lld", (long long)slen, (long long)mlen);
        bool* mb = (bool*)ray_data(mask);
        int64_t count = 0;
        for (int64_t i = 0; i < mlen; i++) if (mb[i]) count++;
        char sbuf[8192];
        char* buf = sbuf;
        if ((size_t)count > sizeof(sbuf)) {
            buf = ray_alloc_raw((size_t)count);
            if (!buf) return ray_error("oom", NULL);
        }
        int64_t j = 0;
        for (int64_t i = 0; i < mlen; i++) {
            if (mb[i]) buf[j++] = sp[i];
        }
        ray_t* r = ray_str(buf, (size_t)count);
        if (buf != sbuf) ray_free_raw(buf);
        return r;
    }

    /* Fast path: typed vector + typed bool mask */
    if (ray_is_vec(vec) && ray_is_vec(mask) && mask->type == RAY_BOOL) {
        int64_t len = vec->len;
        int64_t mlen = mask->len;
        if (len != mlen) return ray_error("length", "filter: mask length must equal vec length %lld, got %lld", (long long)len, (long long)mlen);
        bool* mb = (bool*)ray_data(mask);

        /* Count true values */
        int64_t count = 0;
        for (int64_t i = 0; i < len; i++) if (mb[i]) count++;

        /* A cell at the vector's own width: a SYM column of a file holds
         * 1-, 2- or 4-byte ids into its file's domain, which the result
         * keeps; a STR cell longer than its inline bytes points into the
         * source's string pool, which the result shares (#1800). */
        int8_t vtype = vec->type;
        int esz = ray_sym_elem_size(vtype, vec->attrs);
        ray_t* result = col_vec_new(vec, count);
        if (RAY_IS_ERR(result)) return result;
        result->len = count;
        if (vtype == RAY_SYM) ray_sym_vec_adopt_domain(result, vec);
        if (vtype == RAY_STR) col_propagate_str_pool(result, vec);
        char* src = (char*)ray_data(vec);
        char* dst = (char*)ray_data(result);
        int64_t j = 0;
        for (int64_t i = 0; i < len; i++) {
            if (mb[i]) {
                memcpy(dst + j * esz, src + i * esz, esz);
                if (ray_vec_is_null(vec, i))
                    ray_vec_set_null(result, j, true);
                j++;
            }
        }
        return result;
    }

    /* Fallback: boxed list path */
    const char* vec_type_name = ray_type_name(vec->type);   /* as the caller passed them,  */
    const char* mask_type_name = ray_type_name(mask->type); /* before the unboxing below */
    ray_t *_bx1 = NULL, *_bx2 = NULL;
    vec = unbox_vec_arg(vec, &_bx1);
    if (RAY_IS_ERR(vec)) return vec;
    mask = unbox_vec_arg(mask, &_bx2);
    if (RAY_IS_ERR(mask)) { if (_bx1) ray_release(_bx1); return mask; }
    if (!is_list(vec) || !is_list(mask)) {
        ray_t* err = !is_list(mask)
            ? ray_error("type", "filter: expected (filter vec mask) where mask is a B8 vector with one boolean per element of vec; got vec %s and mask %s%s",
                        vec_type_name, mask_type_name, ray_is_atom(mask) ? " (a single value, not a vector)" : "")
            : ray_error("type", "filter: expected (filter vec mask) where vec is a vector, list, string or table; got vec %s and mask %s",
                        vec_type_name, mask_type_name);
        if (_bx1) ray_release(_bx1);
        if (_bx2) ray_release(_bx2);
        return err;
    }
    int64_t len = ray_len(vec);
    int64_t mlen = ray_len(mask);
    if (len != mlen) {
        ray_t* err = ray_error("length", "filter: mask length must equal vec length %lld, got %lld", (long long)len, (long long)mlen);
        if (_bx1) ray_release(_bx1);
        if (_bx2) ray_release(_bx2);
        return err;
    }

    ray_t** velems = (ray_t**)ray_data(vec);
    ray_t** melems = (ray_t**)ray_data(mask);

    /* Validate mask is all booleans */
    for (int64_t i = 0; i < len; i++) {
        if (melems[i]->type != -RAY_BOOL) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("type", "filter: mask elements must be bool, got %s", ray_type_name(melems[i]->type)); }
    }
    /* Count true values */
    int64_t count = 0;
    for (int64_t i = 0; i < len; i++) {
        if (melems[i]->b8) count++;
    }

    ray_t* result = ray_alloc(count * sizeof(ray_t*));
    if (!result) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    result->len = count;
    ray_t** out = (ray_t**)ray_data(result);
    int64_t j = 0;
    for (int64_t i = 0; i < len; i++) {
        if (melems[i]->b8) {
            ray_retain(velems[i]);
            out[j++] = velems[i];
        }
    }
    if (_bx1) ray_release(_bx1);
    if (_bx2) ray_release(_bx2);
    return result;
}

/* (apply fn left right) — apply binary fn to the elements of two collections
 * taken in step: fn(left_0, right_0), fn(left_1, right_1), ...  The result is
 * as long as the shorter collection.  Two atoms call fn once.  Results are
 * collected as map's are: a typed vector while they are atoms of one vector
 * type, else a list.  Exactly three arguments: more would be dropped without
 * a word.  Elements are read in place, never boxed up front. */
ray_t* ray_apply_fn(ray_t** args, int64_t n) {
    if (n != 3) return ray_error("domain", "apply: requires exactly 3 args (fn, left, right), got %lld", (long long)n);
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);

    ray_t* fn = args[0];
    ray_t* a = args[1];
    ray_t* b = args[2];
    if (RAY_IS_ERR(a)) return a;
    if (RAY_IS_ERR(b)) return b;

    /* If both args are scalars, just call fn(a, b) once */
    if (ray_is_atom(a) && ray_is_atom(b))
        return call_fn2(fn, a, b);
    if (!is_collection(a) || !is_collection(b))
        return ray_error("type", "apply: operands must both be collections or both atoms, got %s and %s",
                         ray_type_name(a->type), ray_type_name(b->type));

    int64_t len1 = ray_len(a);
    int64_t len2 = ray_len(b);
    int64_t len = len1 < len2 ? len1 : len2;
    if (len == 0) return ray_list_new(0);   /* no callback result to infer */

    ray_t* result = NULL;
    ray_dup_copy_t dup;
    ray_dup_copy_begin(&dup);
    for (int64_t i = 0; i < len; i++) {
        if (WALK_CANCELLED(i)) { ray_dup_cell_end(&dup); ray_release(result); return WALK_CANCEL_ERR(); }
        int owned_a = 0, owned_b = 0;
        ray_t* ea = iter_elem(a, i, &owned_a);
        ray_t* eb = RAY_IS_ERR(ea) ? ea : iter_elem(b, i, &owned_b);
        ray_t* value = RAY_IS_ERR(eb) ? eb : call_fn2(fn, ea, eb);
        if (owned_a) ray_release(ea);
        if (owned_b) ray_release(eb);
        if (ray_is_lazy(value)) value = ray_lazy_materialize(value);
        if (RAY_IS_ERR(value)) { ray_dup_cell_end(&dup); ray_release(result); return value; }
        ray_t* bad = map_collect(&result, value, i, len, &dup);
        if (bad) { ray_dup_cell_end(&dup); return bad; }
    }
    return map_finish(NULL, result, &dup);
}

/* ══════════════════════════════════════════
 * Collection operations
 * ══════════════════════════════════════════ */

/* atom_eq for a column of a table / dict cell.  A SYM column is read at
 * its storage width and compared by text across domains (atom_eq's SYM
 * vectors take the same rule, sym_vec_eq); a STR column by content (a descriptor holds a
 * pool offset and a cached hash).  Other columns take atom_eq. */
static int atom_eq_cell_col(ray_t* a, ray_t* b) {
    if (a->type != b->type || a->len != b->len ||
        (a->type != RAY_SYM && a->type != RAY_STR))
        return atom_eq(a, b);
    if (a->type == RAY_STR) {
        for (int64_t i = 0; i < a->len; i++) {
            size_t la = 0, lb = 0;
            const char* sa = ray_str_vec_get(a, i, &la);
            const char* sb = ray_str_vec_get(b, i, &lb);
            if (la != lb || (la && memcmp(sa, sb, la) != 0)) return 0;
        }
        return 1;
    }
    bool same_dom = ray_sym_vec_domain(a) == ray_sym_vec_domain(b);
    for (int64_t i = 0; i < a->len; i++) {
        if (same_dom) {
            if (ray_read_sym(ray_data(a), i, RAY_SYM, a->attrs) !=
                ray_read_sym(ray_data(b), i, RAY_SYM, b->attrs)) return 0;
        } else if (ray_str_cmp(ray_sym_vec_cell(a, i), ray_sym_vec_cell(b, i)) != 0) {
            return 0;
        }
    }
    return 1;
}

/* Two SYM vectors are equal when every cell is the same symbol, whatever
 * domain or width each stores it in: positions within one domain, text
 * across two.  Comparing len * 8 raw bytes read past a narrow vector and
 * told the same symbols at two widths apart (#1311).  It reads borrowed
 * cells only and interns nothing, so it is safe in a pool worker. */
static int sym_vec_eq(ray_t* a, ray_t* b) {
    if (a->len != b->len) return 0;
    if (ray_sym_vec_domain(a) == ray_sym_vec_domain(b) &&
        RAY_SYM_ELEM(a->attrs) == RAY_SYM_ELEM(b->attrs))
        return memcmp(ray_data(a), ray_data(b),
                      (size_t)a->len * RAY_SYM_ELEM(a->attrs)) == 0;
    return atom_eq_cell_col(a, b);
}

/* Two STR vectors are equal when every cell holds the same text: a pooled
 * cell's descriptor holds its pool offset, so equal text in two pools
 * differs by bytes (#1318).  A slice reads its parent's descriptors and
 * pool.  Reads only, so it is safe in a pool worker. */
static int str_vec_eq(ray_t* a, ray_t* b) {
    if (a->len != b->len) return 0;
    ray_t* oa = a; int64_t fa = 0;
    ray_t* ob = b; int64_t fb = 0;
    if (a->attrs & RAY_ATTR_SLICE) { oa = a->slice_parent; fa = a->slice_offset; }
    if (b->attrs & RAY_ATTR_SLICE) { ob = b->slice_parent; fb = b->slice_offset; }
    const ray_str_t* da = (const ray_str_t*)oa->data + fa;
    const ray_str_t* db = (const ray_str_t*)ob->data + fb;
    const char* pa = NULL; const char* pb = NULL;   /* resolved on a pooled cell */
    for (int64_t i = 0; i < a->len; i++) {
        const ray_str_t* x = &da[i];
        const ray_str_t* y = &db[i];
        if (x->len != y->len) return 0;
        if (ray_str_is_inline(x)) {
            if (x->len && memcmp(x->data, y->data, x->len) != 0) return 0;
            continue;
        }
        if (!pa) pa = oa->str_pool ? (const char*)ray_data(oa->str_pool) : NULL;
        if (!pb) pb = ob->str_pool ? (const char*)ray_data(ob->str_pool) : NULL;
        if (!pa || !pb) return 0;                       /* no pool to read */
        if (!ray_str_t_eq(x, pa, y, pb)) return 0;
    }
    return 1;
}

/* A float cell's bits with -0.0 as +0.0 and every other value, NaN too, as
 * it is: float vector cells compare and hash by these, so -0.0 equals 0.0
 * there as it does between atoms (#1361).  Integer ops on the bits, which
 * -fno-signed-zeros cannot fold away as it can `v + 0.0`. */
static inline uint64_t f64_cell_bits(const uint8_t* p) {
    uint64_t b; memcpy(&b, p, 8);
    return b & ((uint64_t)(b == UINT64_C(0x8000000000000000)) - 1);
}
static inline uint32_t f32_cell_bits(const uint8_t* p) {
    uint32_t b; memcpy(&b, p, 4);
    return b & ((uint32_t)(b == UINT32_C(0x80000000)) - 1);
}

/* Two F64 or F32 vectors of one length, cell by cell on those bits.  Equal
 * bytes are equal cells, so only cells whose bytes differ are walked. */
static int float_vec_eq(ray_t* a, ray_t* b) {
    const uint8_t* pa = ray_data(a);
    const uint8_t* pb = ray_data(b);
    int64_t n = a->len;
    if (memcmp(pa, pb, (size_t)n * (a->type == RAY_F64 ? 8 : 4)) == 0) return 1;
    if (a->type == RAY_F64) {
        for (int64_t i = 0; i < n; i++)
            if (f64_cell_bits(pa + i * 8) != f64_cell_bits(pb + i * 8)) return 0;
    } else {
        for (int64_t i = 0; i < n; i++)
            if (f32_cell_bits(pa + i * 4) != f32_cell_bits(pb + i * 4)) return 0;
    }
    return 1;
}

/* Two lists, tables or dicts of the same type, compared on an explicit
 * stack rather than the C one: a value can be nested arbitrarily deep at
 * run time, through lists, dicts and tables alike, and recursing per level
 * crashed distinct, group, in and the set verbs on one (#1591).  A pair of
 * containers pushes its parts (a list frame walks its cells; a table pushes
 * its column pairs and a dict its key and value pairs, compared as cells as
 * atom_eq_cell_col compares them); any other pair goes to atom_eq, which
 * then does not recurse.  The answer is the recursive compare's at any
 * depth; a stack that cannot grow (out of memory) compares unequal. */
enum { CEQ_PAIR, CEQ_CELL, CEQ_LIST };
typedef struct { ray_t* x; ray_t* y; int64_t i; uint8_t kind; } ceq_frame_t;
static inline bool ceq_container(int8_t t) {
    return t == RAY_LIST || t == RAY_TABLE || t == RAY_DICT;
}
static _Thread_local ray_walk_memo_t g_ceq_memo;
static int container_eq(ray_t* a, ray_t* b) {
    ceq_frame_t local[32];
    ceq_frame_t* st = local;
    int64_t cap = 32, top = 0;
    int res = 1;
    ray_walk_memo_t* m = NULL;   /* the thread-local memo's address only when wanted */
    bool own = false;
#define CEQ_PUSH(X, Y, K) do {                                                    \
        if (top == cap) {                                                       \
            ceq_frame_t* grown_ = (ceq_frame_t*)ray_alloc_raw((size_t)cap * 2 * sizeof *grown_); \
            if (!grown_) { res = 0; goto done; }                                \
            memcpy(grown_, st, (size_t)top * sizeof *grown_);                   \
            if (st != local) ray_free_raw(st);                                  \
            st = grown_;                                                        \
            cap *= 2;                                                           \
        }                                                                       \
        st[top++] = (ceq_frame_t){ (X), (Y), 0, (K) };                          \
    } while (0)
    CEQ_PUSH(a, b, CEQ_PAIR);
    while (top > 0) {
        ceq_frame_t* f = &st[top - 1];
        if (f->kind == CEQ_LIST) {
            if (f->i >= f->x->len) { top--; continue; }
            ray_t* x = ((ray_t**)ray_data(f->x))[f->i];
            ray_t* y = ((ray_t**)ray_data(f->y))[f->i];
            f->i++;
            if (!x || !y) {
                if (x != y) { res = 0; goto done; }
                continue;
            }
            CEQ_PUSH(x, y, CEQ_PAIR);
            continue;
        }
        ray_t* x = f->x;
        ray_t* y = f->y;
        uint8_t kind = f->kind;
        top--;
        if (kind == CEQ_CELL && x->type == y->type && x->len == y->len &&
            (x->type == RAY_SYM || x->type == RAY_STR)) {
            if (!atom_eq_cell_col(x, y)) { res = 0; goto done; }   /* by text; recurses nowhere */
            continue;
        }
        if (x->type != y->type || !ceq_container(x->type)) {
            if (!atom_eq(x, y)) { res = 0; goto done; }         /* not two containers: a leaf */
            continue;
        }
        /* A pair of shared containers can be reached again (#1627): the
         * walk stops at the first difference, so a pair met before is
         * equal or still being compared, and is not walked twice. */
        if (RAY_UNLIKELY(ray_wm_reused(x) || ray_wm_reused(y))) {
            if (!m) m = &g_ceq_memo;
            if (!m->active) own = ray_wm_begin(m);
            uint64_t seen_before;
            if (m->active && ray_wm_get(m, x, y, 0, &seen_before)) continue;
            if (m->active) ray_wm_put(m, x, y, 0, 1);
        }
        if (x->type == RAY_LIST) {
            if (x->len != y->len) { res = 0; goto done; }
            CEQ_PUSH(x, y, CEQ_LIST);
        } else if (x->type == RAY_TABLE) {
            /* Same column names in order and equal columns.  The vector
             * branch of atom_eq compares len * elem_size bytes, zero for a
             * table, so every pair of same-length tables compared equal. */
            int64_t nc = ray_table_ncols(x);
            if (nc != ray_table_ncols(y) || ray_table_nrows(x) != ray_table_nrows(y)) { res = 0; goto done; }
            for (int64_t c = 0; c < nc; c++) {
                if (ray_table_col_name(x, c) != ray_table_col_name(y, c)) { res = 0; goto done; }
                ray_t* ca = ray_table_col_idx(x, c);
                ray_t* cb = ray_table_col_idx(y, c);
                bool ea = ca && RAY_IS_ERR(ca), eb = cb && RAY_IS_ERR(cb);
                if (ea) ray_error_free(ca);
                if (eb) ray_error_free(cb);
                if (ea || eb) { res = 0; goto done; }   /* a column that cannot be read compares unequal */
                if (!ca || !cb) { if (ca != cb) { res = 0; goto done; } continue; }
                CEQ_PUSH(ca, cb, CEQ_CELL);
            }
        } else {
            /* Equal keys and equal values, position by position. */
            ray_t* ka = ray_dict_keys(x); ray_t* kb = ray_dict_keys(y);
            ray_t* va = ray_dict_vals(x); ray_t* vb = ray_dict_vals(y);
            if (!ka || !kb || !va || !vb) {
                if (!(ka == kb && va == vb)) { res = 0; goto done; }
                continue;
            }
            CEQ_PUSH(ka, kb, CEQ_CELL);
            CEQ_PUSH(va, vb, CEQ_CELL);
        }
    }
#undef CEQ_PUSH
done:
    if (st != local) ray_free_raw(st);
    if (own) ray_wm_end(m);
    return res;
}

/* Helper: compare two atoms for equality (value-based).  One body, two
 * instances: atom_eq, whose list, table and dict cases compare flat
 * values in place, and atom_eq_nested for a list's cells, whose container
 * cases go to container_eq's explicit stack (#1591).  The cell's own type
 * switch routes it, so a flat cell costs what it did before the stack, and
 * the C stack holds at most a few frames however deep the value is. */
static int atom_eq_nested(ray_t* a, ray_t* b);
static inline __attribute__((always_inline)) int atom_eq_body(ray_t* a, ray_t* b, bool nested) {
    if (ray_has_timespan(a) || ray_has_timespan(b)) {
        if (ray_timespan_binary_type(OP_EQ, a->type, b->type) <= 0) return 0;
        /* An atom never equals a vector, and two vectors are equal when
         * every element is: reading b8 of a BOOL vector read the low byte
         * of its length, so any two vectors of 1..255 cells met. */
        if ((a->type < 0) != (b->type < 0)) return 0;
        if (a->type > 0 && a->len != b->len) return 0;
        ray_t* result = ray_timespan_binary(OP_EQ, a, b);
        if (!result || RAY_IS_ERR(result)) return 0;
        int equal = 1;
        if (result->type == -RAY_BOOL) equal = result->b8;
        else if (result->type == RAY_BOOL) {
            const uint8_t* v = ray_data(result);
            for (int64_t i = 0; i < result->len && equal; i++) equal = v[i] != 0;
        } else equal = 0;
        ray_release(result);
        return equal;
    }

    int a_null = RAY_ATOM_IS_NULL(a);
    int b_null = RAY_ATOM_IS_NULL(b);
    /* Two nulls are equal where two values of their types can be: the same
     * type, or both numeric.  A symbol null, the empty string and an integer
     * null are different values, as 'a, "a" and 1 are — treating every null
     * as one collapsed (distinct (list ' "" 0Nl)) to a single cell. */
    if (a_null && b_null)
        return ray_null_class(a->type) == ray_null_class(b->type);
    if (a_null || b_null) return 0;
    if (a->type != b->type) {
        if (is_numeric(a) && is_numeric(b))
            return as_f64(a) == as_f64(b);
        return 0;
    }
    switch (a->type) {
    case -RAY_I64:  return a->i64 == b->i64;
    case -RAY_I32:  return a->i32 == b->i32;
    case -RAY_I16:  return a->i16 == b->i16;
    case -RAY_U8:   return a->u8 == b->u8;
    case -RAY_F64:  return a->f64 == b->f64;
    case -RAY_F32:  return (float)a->f64 == (float)b->f64;
    case -RAY_BOOL: return a->b8 == b->b8;
    case -RAY_SYM:  return a->i64 == b->i64;
    case -RAY_DATE: case -RAY_TIME:
        return a->i32 == b->i32;
    case -RAY_TIMESPAN:
    case -RAY_TIMESTAMP:
        return a->i64 == b->i64;
    case -RAY_GUID: {
        const uint8_t* ga = a->obj ? (const uint8_t*)ray_data(a->obj) : (const uint8_t*)ray_data((ray_t*)a);
        const uint8_t* gb = b->obj ? (const uint8_t*)ray_data(b->obj) : (const uint8_t*)ray_data((ray_t*)b);
        return memcmp(ga, gb, 16) == 0;
    }
    case -RAY_STR:
        return ray_str_len(a) == ray_str_len(b) &&
               memcmp(ray_str_ptr(a), ray_str_ptr(b), ray_str_len(a)) == 0;
    case RAY_LIST: {
        /* Structural compare: lists are equal iff same length AND every
         * pair of elements is atom_eq.  Without this, two structurally-
         * identical lists with different element pointers compared via
         * the default branch's memcmp on ray_t** — i.e. pointer
         * identity, never structurally equal — which broke (group LIST)
         * (every row its own bucket) and dict/distinct fallbacks.
         *
         * Flat cells are compared here, as group, distinct and by: keys
         * mostly are, each by atom_eq_nested: a cell that is itself a
         * list, table or dict goes from there to container_eq. */
        if (a->len != b->len) return 0;
        if (nested) return container_eq(a, b);
        ray_t** ea = (ray_t**)ray_data(a);
        ray_t** eb = (ray_t**)ray_data(b);
        for (int64_t i = 0; i < a->len; i++) {
            if (!ea[i] || !eb[i]) {
                if (ea[i] != eb[i]) return 0;
                continue;
            }
            if (!atom_eq_nested(ea[i], eb[i])) return 0;
        }
        return 1;
    }
    case RAY_TABLE: {
        /* Same column names in order and equal columns.  The vector branch
         * below compares len * elem_size bytes, zero for a table, so every
         * pair of same-length tables compared equal (one group for all).
         * A column is a vector or a list (whose cells take the list case
         * above); one that is a table or a dict sends the whole compare to
         * container_eq, so this never recurses more than a level (#1591). */
        if (nested) return container_eq(a, b);
        int64_t nc = ray_table_ncols(a);
        if (nc != ray_table_ncols(b) || ray_table_nrows(a) != ray_table_nrows(b))
            return 0;
        for (int64_t c = 0; c < nc; c++) {
            if (ray_table_col_name(a, c) != ray_table_col_name(b, c)) return 0;
            ray_t* ca = ray_table_col_idx(a, c);
            ray_t* cb = ray_table_col_idx(b, c);
            bool ea = ca && RAY_IS_ERR(ca), eb = cb && RAY_IS_ERR(cb);
            if (ea) ray_error_free(ca);
            if (eb) ray_error_free(cb);
            if (ea || eb) return 0;            /* a column that cannot be read compares unequal */
            if (!ca || !cb) { if (ca != cb) return 0; continue; }
            if (RAY_UNLIKELY((uint8_t)(ca->type - RAY_TABLE) <= 1))   /* RAY_TABLE, RAY_DICT */
                return container_eq(a, b);
            if (!atom_eq_cell_col(ca, cb)) return 0;
        }
        return 1;
    }
    case RAY_DICT: {
        /* Equal keys and equal values, position by position (the vector
         * branch saw every pair of same-length dicts as equal too).  Keys
         * and values are vectors or lists, compared here; a part that is a
         * table or a dict (a keyed table's) sends the whole compare to
         * container_eq, as a table's column does. */
        if (nested) return container_eq(a, b);
        ray_t* ka = ray_dict_keys(a); ray_t* kb = ray_dict_keys(b);
        ray_t* va = ray_dict_vals(a); ray_t* vb = ray_dict_vals(b);
        if (!ka || !kb || !va || !vb) return ka == kb && va == vb;
        if (RAY_UNLIKELY((uint8_t)(ka->type - RAY_TABLE) <= 1 ||   /* RAY_TABLE, RAY_DICT */
                         (uint8_t)(va->type - RAY_TABLE) <= 1))
            return container_eq(a, b);
        return atom_eq_cell_col(ka, kb) && atom_eq_cell_col(va, vb);
    }
    case RAY_SYM:
        return b->type == RAY_SYM && sym_vec_eq(a, b);
    case RAY_STR:
        /* By text: a descriptor holds a pool offset, so the same string
         * stored in two pools compared unequal by bytes (#1318). */
        return b->type == RAY_STR && str_vec_eq(a, b);
    default:
        /* Vector equality: same type and length, element-wise comparison:
         * float cells on f64_cell_bits / f32_cell_bits, the rest by bytes. */
        if (a->type > 0 && a->type == b->type && a->len == b->len) {
            if (a->type == RAY_F64 || a->type == RAY_F32) return float_vec_eq(a, b);
            int esz = ray_elem_size(a->type);
            return memcmp(ray_data(a), ray_data(b), (size_t)(a->len * esz)) == 0;
        }
        return 0;
    }
}

int atom_eq(ray_t* a, ray_t* b) { return atom_eq_body(a, b, false); }
static int atom_eq_nested(ray_t* a, ray_t* b) { return atom_eq_body(a, b, true); }

/* A hash for atom_eq: two cells atom_eq calls equal hash equal.  Hash sets
 * over key cells (keyed-table ==, xkey's duplicate check) probe with it,
 * so a vector cell is hashed by its contents, not by type and length
 * (which put every vector of one type and length in one bucket).
 *
 * `spans` comes from ray_key_spans over every cell the set compares: a
 * TIMESPAN anywhere sends atom_eq through ray_timespan_binary, which
 * rounds numbers and reads TIME as ns (RAY_KEY_SPAN_ATOM normalizes atoms
 * the same way) and compares a TIMESPAN vector element by element with
 * other types (RAY_KEY_SPAN_VEC normalizes those vectors' elements so,
 * span_vec_hash). */
/* Under RAY_KEY_SPAN_VEC, a vector of a type atom_eq compares with a
 * TIMESPAN vector (ray_timespan_binary, span_eval per element): its length
 * and each element as the number span_eval compares, hashed as the atom
 * arm hashes atoms beside a TIMESPAN.  TIME is ns, a TIMESTAMP its time of
 * day, a float rounded (so an equal integer meets it).  span_eval calls
 * two nulls equal whatever their types, so every null hashes alike.  Two
 * such vectors of one type that memcmp equal hash equal too.  False for
 * any other type (SYM, STR, GUID, DATE): atom_eq never calls one equal to
 * a TIMESPAN vector, so it keeps its content hash. */
static bool span_vec_hash(ray_t* x, uint64_t* out) {
    const int64_t day = INT64_C(86400000000000);
    uint64_t h = ray_hash_i64(x->len);
    int64_t n = x->len;
#define SPAN_VEC_HASH(T, IS_NULL, VALUE) do { \
        const T* d = ray_data(x); \
        for (int64_t i = 0; i < n; i++) \
            h = ray_hash_combine(h, IS_NULL ? 0 : ray_hash_f64(VALUE)); \
    } while (0)
    switch (x->type) {
    case RAY_BOOL: case RAY_U8: SPAN_VEC_HASH(uint8_t, false, (double)d[i]); break;
    case RAY_I16: SPAN_VEC_HASH(int16_t, d[i] == NULL_I16, (double)d[i]); break;
    case RAY_I32: SPAN_VEC_HASH(int32_t, d[i] == NULL_I32, (double)d[i]); break;
    case RAY_I64: case RAY_TIMESPAN:
        SPAN_VEC_HASH(int64_t, d[i] == NULL_I64, (double)d[i]); break;
    case RAY_F32: SPAN_VEC_HASH(float, d[i] != d[i], round((double)d[i])); break;
    case RAY_F64: SPAN_VEC_HASH(double, d[i] != d[i], round(d[i])); break;
    case RAY_TIME:
        SPAN_VEC_HASH(int32_t, d[i] == NULL_I32, (double)((int64_t)d[i] * 1000000)); break;
    case RAY_TIMESTAMP:
        SPAN_VEC_HASH(int64_t, d[i] == NULL_I64, (double)(((d[i] % day) + day) % day)); break;
    default: return false;
    }
#undef SPAN_VEC_HASH
    *out = h;
    return true;
}

/* float_vec_hash for a chunk that holds a -0.0: its cells' f64_cell_bits /
 * f32_cell_bits hashed, which is what the same chunk with +0.0 hashes to. */
#define FLOAT_HASH_CHUNK 4096
static __attribute__((cold, noinline))
uint64_t float_chunk_hash_cleared(const uint8_t* p, size_t k, bool f64) {
    uint8_t buf[FLOAT_HASH_CHUNK];
    if (f64) {
        for (size_t j = 0; j < k; j += 8) {
            uint64_t v = f64_cell_bits(p + j);
            memcpy(buf + j, &v, 8);
        }
    } else {
        for (size_t j = 0; j < k; j += 4) {
            uint32_t v = f32_cell_bits(p + j);
            memcpy(buf + j, &v, 4);
        }
    }
    return ray_hash_bytes(buf, k);
}

/* An F64 or F32 vector's hash as atom_eq compares it.  Up to 64 bytes of
 * cells (the common short cell) mix their f64_cell_bits / f32_cell_bits
 * directly, 16 bytes a step with the type and byte count, as
 * ray_hash_bytes's serial steps mix bytes.  A longer vector hashes its type
 * and length, then its bytes a FLOAT_HASH_CHUNK at a time, each in place
 * unless it holds a -0.0 (one compare per cell finds out), which then
 * hashes as +0.0. */
static uint64_t float_vec_hash(ray_t* x) {
    const uint8_t* d = ray_data(x);
    bool f64 = x->type == RAY_F64;
    size_t nb = (size_t)x->len * (f64 ? 8 : 4);
    if (nb <= 64) {
        uint64_t w[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        if (f64) {
            for (size_t j = 0; j < nb / 8; j++) w[j] = f64_cell_bits(d + j * 8);
        } else {
            /* Two cells per word: clear bit 31 or 63 where a half is -0.0. */
            for (size_t j = 0; j < nb / 8; j++) {
                uint64_t v; memcpy(&v, d + j * 8, 8);
                w[j] = v & ~(((uint64_t)((uint32_t)v == UINT32_C(0x80000000)) << 31) |
                             ((uint64_t)((v >> 32) == UINT32_C(0x80000000)) << 63));
            }
            if (nb & 4) w[nb / 8] = f32_cell_bits(d + nb - 4);
        }
        uint64_t seed = ray__wyp[0] ^ ((uint64_t)x->type << 56);
        size_t i = 0;
        for (; i + 16 < nb; i += 16) seed = ray__wymix(w[i / 8] ^ ray__wyp[1], w[i / 8 + 1] ^ seed);
        uint64_t a = w[i / 8], b = w[i / 8 + 1];
        a ^= ray__wyp[1];
        b ^= seed ^ nb;
        ray__wymum(&a, &b);
        return ray__wymix(a ^ ray__wyp[0], b ^ ray__wyp[1]);
    }
    uint64_t h = ray_hash_i64(((int64_t)x->type << 32) ^ x->len);
    for (size_t at = 0; at < nb; at += FLOAT_HASH_CHUNK) {
        const uint8_t* p = d + at;
        size_t k = nb - at < FLOAT_HASH_CHUNK ? nb - at : FLOAT_HASH_CHUNK;
        bool neg;
        if (f64) {
            uint64_t acc = 0;
            for (size_t j = 0; j < k / 8; j++) {
                uint64_t v; memcpy(&v, p + j * 8, 8);
                acc |= v == UINT64_C(0x8000000000000000);
            }
            neg = acc != 0;
        } else {
            uint32_t acc = 0;
            for (size_t j = 0; j < k / 4; j++) {
                uint32_t v; memcpy(&v, p + j * 4, 4);
                acc |= v == UINT32_C(0x80000000);
            }
            neg = acc != 0;
        }
        h = ray_hash_combine(h, neg ? float_chunk_hash_cleared(p, k, f64) : ray_hash_bytes(p, k));
    }
    return h;
}

/* An I64 past ±2^53 has no exact double, so atom_eq's double comparison
 * with a float is not transitive there.  ±2^53 itself converts exactly. */
static inline bool i64_inexact(int64_t v) {
    return v != NULL_I64 && (v > (INT64_C(1) << 53) || v < -(INT64_C(1) << 53));
}

/* The RAY_KEY_BIG_I64 / RAY_KEY_FLOAT atoms inside x (a dict or table
 * cell, or something inside one): atom_eq compares dict values and table
 * columns element by element, so their atoms meet as top-level atoms do.
 * Typed vectors compare by type and bytes, so only atoms count. */
/* The key walks below (key_inexact_bits, key_hash, key_span_flags) recurse
 * once per level of nesting and have no error path, and a value can be
 * nested arbitrarily deep at run time (#1591).  Past KEY_WALK_DEPTH levels
 * each stops descending and gives its conservative answer: every flag
 * set, a hash of the list's length alone.  The depth, not the stack, is
 * the bound, so equal values still hash alike wherever they are hashed;
 * atom_eq, which decides, compares lists without recursing on depth. */
#define KEY_WALK_DEPTH 128
static uint8_t key_inexact_bits_d(ray_t* x, int depth);
static inline uint8_t key_inexact_bits_c(ray_t* x, int depth);
static inline uint8_t key_inexact_atom(const ray_t* c);
/* The entry is depth 0: no depth bound to test, and its own value cannot
 * recur inside itself, so no memo test either. */
static uint8_t key_inexact_bits(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return 0;
    if (x->type < 0) return key_inexact_atom(x);
    return key_inexact_bits_c(x, 0);
}
/* A shared container's answer is kept per depth (#1627, ops/walkmemo.h). */
static _Thread_local ray_walk_memo_t g_inexact_memo;
static inline uint8_t key_inexact_bits_c(ray_t* x, int depth);
__attribute__((noinline)) static uint8_t key_inexact_bits_shared(ray_t* x, int depth) {
    ray_walk_memo_t* m = &g_inexact_memo;
    const void* skip = m->skip;
    m->skip = x;
    uint64_t v;
    if (!m->active) {   /* the outermost visit: it cannot recur inside itself */
        ray_wm_begin(m);
        v = key_inexact_bits_d(x, depth);
        ray_wm_end(m);
    } else if (!ray_wm_get(m, x, NULL, (uint64_t)depth, &v)) {
        v = key_inexact_bits_d(x, depth);
        ray_wm_put(m, x, NULL, (uint64_t)depth, v);
    }
    m->skip = skip;
    return (uint8_t)v;
}
static uint8_t key_inexact_bits_d(ray_t* x, int depth) {
    if (!x || RAY_IS_ERR(x)) return 0;
    if (depth >= KEY_WALK_DEPTH && x->type >= 0) return RAY_KEY_BIG_I64 | RAY_KEY_FLOAT;
    if (x->type == -RAY_I64) return i64_inexact(x->i64) ? RAY_KEY_BIG_I64 : 0;
    if (x->type == -RAY_F64 || x->type == -RAY_F32) return RAY_KEY_FLOAT;
    if (depth > 0 && RAY_UNLIKELY(ray_wm_reused(x)) &&
        (x->type == RAY_LIST || x->type == RAY_DICT || x->type == RAY_TABLE) &&
        x != g_inexact_memo.skip)
        return key_inexact_bits_shared(x, depth);
    return key_inexact_bits_c(x, depth);
}
static inline uint8_t key_inexact_atom(const ray_t* c) {
    if (c->type == -RAY_I64) return i64_inexact(c->i64) ? RAY_KEY_BIG_I64 : 0;
    return (c->type == -RAY_F64 || c->type == -RAY_F32) ? RAY_KEY_FLOAT : 0;
}
/* A part of x at depth + 1: an atom or a typed vector (which adds nothing:
 * vectors compare by type and bytes) is decided here, without the walk's
 * call; a list, dict or table, or a part past the depth bound, takes it. */
static inline uint8_t key_inexact_part(ray_t* p, int depth) {
    if (p && depth + 1 < KEY_WALK_DEPTH && !RAY_IS_ERR(p)) {
        if (p->type < 0) return key_inexact_atom(p);
        if (p->type != RAY_LIST && p->type != RAY_DICT && p->type != RAY_TABLE) return 0;
    }
    return key_inexact_bits_d(p, depth + 1);
}
static inline uint8_t key_inexact_bits_c(ray_t* x, int depth) {
    uint8_t bits = 0;
    if (x->type == RAY_LIST) {
        ray_t** cells = ray_data(x);
        for (int64_t i = 0; i < x->len && bits != (RAY_KEY_BIG_I64 | RAY_KEY_FLOAT); i++)
            bits |= key_inexact_part(cells[i], depth);
    } else if (x->type == RAY_DICT) {
        bits = key_inexact_part(ray_dict_keys(x), depth) | key_inexact_part(ray_dict_vals(x), depth);
    } else if (x->type == RAY_TABLE) {
        for (int64_t c = 0; c < ray_table_ncols(x); c++) {
            ray_t* col = ray_table_col_idx(x, c);
            if (col && RAY_IS_ERR(col)) { ray_error_free(col); continue; }
            bits |= key_inexact_part(col, depth);
        }
    }
    return bits;
}

/* `seen`, when given, is set when x holds a TIMESPAN (ray_key_spans != 0)
 * found as the hash walks it, so a caller hashing with spans 0 learns
 * that it should not have, without a second pass.  `inexact`, when given,
 * gathers RAY_KEY_BIG_I64 (an I64 past ±2^53) and RAY_KEY_FLOAT (an F64 or
 * F32 atom).  A caller that sees both over its keys knows atom_eq is not
 * transitive there (#1330): the hash is right as it is, but only a scan in
 * row order gives `group`'s answer. */
static uint64_t key_hash_d(ray_t* x, int spans, const ray_group_sym_view_t* view, bool* seen,
                           uint8_t* inexact, int depth);
static inline uint64_t key_hash_body(ray_t* x, int spans, const ray_group_sym_view_t* view,
                                     bool* seen, uint8_t* inexact, int depth);
static uint64_t key_hash(ray_t* x, int spans, const ray_group_sym_view_t* view, bool* seen, uint8_t* inexact) {
    return key_hash_body(x, spans, view, seen, inexact, 0);
}
/* A list's or a table's hash (key_hash_d's container cases). */
static inline uint64_t key_hash_container(ray_t* x, int spans, const ray_group_sym_view_t* view,
                                   bool* seen, uint8_t* inexact, int depth) {
    if (x->type == RAY_LIST) {
        uint64_t h = ray_hash_i64(x->len);
        if (depth >= KEY_WALK_DEPTH) {        /* too deep to walk: say what may be inside */
            if (seen) *seen = true;
            if (inexact) *inexact |= RAY_KEY_BIG_I64 | RAY_KEY_FLOAT;
            return h;
        }
        ray_t** cells = ray_data(x);
        for (int64_t i = 0; i < x->len; i++)
            h = ray_hash_i64((int64_t)(h ^ key_hash_d(cells[i], spans, view, seen, inexact, depth + 1)));
        return h;
    }
    /* RAY_KEY_EXACT_INT is not a span bit: only the span bits matter here */
    int sb = spans & (RAY_KEY_SPAN_ATOM | RAY_KEY_SPAN_VEC);
    if (seen && !sb && ray_key_spans(x)) *seen = true;
    if (inexact && *inexact != (RAY_KEY_BIG_I64 | RAY_KEY_FLOAT)) *inexact |= key_inexact_bits(x);
    /* With spans, a column can equal a vector of a different type.
     * Keep the conservative hash for every table in that key set. */
    if (sb) return 0;
    int64_t nc = ray_table_ncols(x);
    uint64_t h = ray_hash_i64(nc);
    for (int64_t c = 0; c < nc; c++) {
        h = ray_hash_combine(h, ray_hash_i64(ray_table_col_name(x, c)));
        ray_t* col = ray_table_col_idx(x, c);
        if (col && RAY_IS_ERR(col)) { ray_error_free(col); col = NULL; }
        h = ray_hash_combine(h, key_hash_d(col, 0, view, NULL, NULL, depth + 1));
    }
    return h;
}

/* A shared list or table, which a walk can reach more than once (#1627):
 * its hash is kept per depth (past KEY_WALK_DEPTH the answer depends on
 * where the walk is), with the hash's flags, and what a later visit would
 * add to `seen` and `inexact` was added by the first. */
static _Thread_local ray_walk_memo_t g_key_hash_memo;
__attribute__((noinline))
static uint64_t key_hash_shared(ray_t* x, int spans, const ray_group_sym_view_t* view,
                                bool* seen, uint8_t* inexact, int depth) {
    ray_walk_memo_t* m = &g_key_hash_memo;
    const void* skip = m->skip;
    m->skip = x;
    uint64_t tag = (uint64_t)(uint32_t)spans | (uint64_t)(seen != NULL) << 32 |
                   (uint64_t)(inexact != NULL) << 33 | (uint64_t)depth << 34;
    uint64_t h;
    if (!m->active) {   /* the outermost visit: it cannot recur inside itself */
        ray_wm_begin(m);
        h = key_hash_d(x, spans, view, seen, inexact, depth);
        ray_wm_end(m);
    } else if (!ray_wm_get(m, x, view, tag, &h)) {
        h = key_hash_d(x, spans, view, seen, inexact, depth);
        ray_wm_put(m, x, view, tag, h);
    }
    m->skip = skip;
    return h;
}

/* One body for the walk (inlined into each caller below): key_hash_d for
 * the cells, which carries the depth, and the entry points, which start
 * at depth 0, where the depth test folds away and the key's own level
 * costs what it did before the bound (#1626). */
static inline __attribute__((always_inline))
uint64_t key_hash_body(ray_t* x, int spans, const ray_group_sym_view_t* view, bool* seen,
                       uint8_t* inexact, int depth) {
    bool durations = spans & RAY_KEY_SPAN_ATOM;
    if (!x) return 0;
    if (RAY_ATOM_IS_NULL(x)) {
        if (seen && x->type == -RAY_TIMESPAN) *seen = true;
        return 0;
    }
    if (is_numeric(x)) {
        /* Past 2^53 an I64 and an F64 compare through double, so atom_eq is
         * not transitive there (2^53+1 = 2^53.0 = 2^53, but 2^53+1 != 2^53):
         * only the row-order scan gives `group`'s answer, so report it
         * through `inexact`, which records a large I64 and a float apart:
         * only the two together break transitivity (#1330). */
        if (inexact) {
            if (x->type == -RAY_I64) { if (i64_inexact(x->i64)) *inexact |= RAY_KEY_BIG_I64; }
            else if (x->type == -RAY_F64 || x->type == -RAY_F32) *inexact |= RAY_KEY_FLOAT;
        }
        /* With no float anywhere in the key set, integer atoms meet only by
         * their integer value, so hash it: past 2^53 a double would put
         * hundreds of neighbours in one hash (#1333). */
        if ((spans & RAY_KEY_EXACT_INT) && x->type != -RAY_F64 && x->type != -RAY_F32)
            /* BOOL by its byte, as atom_eq (as_f64) reads it */
            return ray_hash_i64(x->type == -RAY_BOOL ? (int64_t)x->b8 : as_i64(x));
        return ray_hash_f64(durations ? round(as_f64(x)) : as_f64(x));
    }
    switch (x->type) {
    case -RAY_SYM: return ray_hash_i64(x->i64);
    case -RAY_TIMESTAMP:
        /* Beside a TIMESPAN, atom_eq (span_eval) compares a TIMESTAMP by its
         * time of day, so it hashes that; two TIMESTAMPs equal in full share it. */
        if (durations) {
            int64_t v = x->i64 % INT64_C(86400000000000);
            if (v < 0) v += INT64_C(86400000000000);
            return ray_hash_f64((double)v);
        }
        return ray_hash_i64(x->i64);
    case -RAY_TIMESPAN:
        if (seen) *seen = true;
        return durations ? ray_hash_f64((double)x->i64) : ray_hash_i64(x->i64);
    case -RAY_TIME:
        return durations ? ray_hash_f64((double)((int64_t)x->i32 * 1000000)) : ray_hash_i64(x->i32);
    case -RAY_DATE: return ray_hash_i64(x->i32);
    case -RAY_GUID:
        return ray_hash_bytes(x->obj ? ray_data(x->obj) : ray_data(x), 16);
    case -RAY_STR: return ray_hash_bytes(ray_str_ptr(x), ray_str_len(x));
    case RAY_LIST:
    case RAY_TABLE:
        /* depth 0 is a walk's own key, which cannot recur inside itself */
        if (depth > 0 && RAY_UNLIKELY(ray_wm_reused(x)) && x != g_key_hash_memo.skip)
            return key_hash_shared(x, spans, view, seen, inexact, depth);
        return key_hash_container(x, spans, view, seen, inexact, depth);
    case RAY_DICT: {
        int sb = spans & (RAY_KEY_SPAN_ATOM | RAY_KEY_SPAN_VEC);
        if (seen && !sb && ray_key_spans(x)) *seen = true;
        if (inexact && *inexact != (RAY_KEY_BIG_I64 | RAY_KEY_FLOAT)) *inexact |= key_inexact_bits(x);
        return sb ? 0 : ray_atom_hash(x);
    }
    }
    if (seen && ray_has_timespan(x)) *seen = true;
    if (spans & RAY_KEY_SPAN_VEC) {
        uint64_t h;
        if (span_vec_hash(x, &h)) return h;
    }
    /* No TIMESPAN vector anywhere, or a type no TIMESPAN vector equals:
     * vector pairs compare by bytes (or by symbol), whatever the atoms do. */
    /* A SYM vector hashes its cells' text: atom_eq calls two SYM vectors
     * equal when every cell is the same symbol, in any domain or stored
     * width (#1311), and the text is what such cells share. */
    if (x->type == RAY_SYM) {
        uint64_t h = ray_hash_i64(((int64_t)x->type << 32) ^ x->len);
        for (int64_t i = 0; i < x->len; i++) {
            ray_t* s = view ? ray_group_sym_read(view, ray_sym_vec_domain(x),
                                                 ray_read_sym(ray_data(x), i, RAY_SYM, x->attrs))
                            : ray_sym_vec_cell(x, i);
            h = ray_hash_combine(h, s ? ray_hash_bytes(ray_str_ptr(s), ray_str_len(s)) : 0);
        }
        return h;
    }
    /* A STR vector hashes its cells' text, as atom_eq compares them: a
     * descriptor holds a pool offset, not the text (#1318). */
    if (x->type == RAY_STR) {
        uint64_t h = ray_hash_i64(((int64_t)x->type << 32) ^ x->len);
        for (int64_t i = 0; i < x->len; i++) {
            size_t n = 0;
            const char* s = ray_str_vec_get(x, i, &n);
            h = ray_hash_combine(h, n ? ray_hash_bytes(s, n) : 0);
        }
        return h;
    }
    /* atom_eq's float vectors: cells on f64_cell_bits / f32_cell_bits. */
    if (x->type == RAY_F64 || x->type == RAY_F32) return float_vec_hash(x);
    /* atom_eq's other vector arm: same type and length, then memcmp of
     * len * ray_elem_size bytes, so type tags, null sentinels and NaN bits
     * compare raw.  Hash those bytes. */
    if (x->type > RAY_LIST && x->type <= RAY_STR)
        return ray_hash_combine(ray_hash_i64(((int64_t)x->type << 32) ^ x->len),
                                ray_hash_bytes(ray_data(x), (size_t)x->len * ray_elem_size(x->type)));
    return 0;
}

static uint64_t key_hash_d(ray_t* x, int spans, const ray_group_sym_view_t* view, bool* seen,
                           uint8_t* inexact, int depth) {
    return key_hash_body(x, spans, view, seen, inexact, depth);
}

uint64_t ray_key_hash(ray_t* x, int spans) { return key_hash(x, spans, NULL, NULL, NULL); }

/* No F64 or F32 atom anywhere in x (a key set, or one cell), nested lists,
 * dict and table cells included: with ray_key_spans(x) == 0 too, integer
 * atoms may hash exactly (RAY_KEY_EXACT_INT).  Typed vector cells compare
 * by type and bytes, so a float vector never meets an integer one. */
static bool key_float_free_d(ray_t* x, int depth);
static inline bool key_float_free_c(ray_t* x, int depth);
/* The entry is depth 0: no depth bound to test, and its own value cannot
 * recur inside itself, so no memo test either. */
bool ray_key_float_free(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return true;
    if (x->type == -RAY_F64 || x->type == -RAY_F32) return false;
    return key_float_free_c(x, 0);
}
/* A dict's keys or values, or a table's column, at depth + 1: a typed
 * vector holds no float atom, decided here without a call. */
static inline bool key_float_free_part(ray_t* p, int depth) {
    if (p && p->type > 0 && p->type != RAY_LIST && p->type != RAY_TABLE && p->type != RAY_DICT &&
        !RAY_IS_ERR(p))
        return true;
    return key_float_free_d(p, depth + 1);
}
static _Thread_local ray_walk_memo_t g_float_free_memo;
static inline bool key_float_free_c(ray_t* x, int depth);
__attribute__((noinline)) static bool key_float_free_shared(ray_t* x, int depth) {
    ray_walk_memo_t* m = &g_float_free_memo;
    const void* skip = m->skip;
    m->skip = x;
    uint64_t v;
    if (!m->active) {   /* the outermost visit: it cannot recur inside itself */
        ray_wm_begin(m);
        v = key_float_free_d(x, depth);
        ray_wm_end(m);
    } else if (!ray_wm_get(m, x, NULL, (uint64_t)depth, &v)) {
        v = key_float_free_d(x, depth);
        ray_wm_put(m, x, NULL, (uint64_t)depth, v);
    }
    m->skip = skip;
    return v != 0;
}
static bool key_float_free_d(ray_t* x, int depth) {
    if (!x || RAY_IS_ERR(x)) return true;
    if (depth >= KEY_WALK_DEPTH && x->type >= 0) return false;   /* too deep to walk: may hold one */
    if (x->type == -RAY_F64 || x->type == -RAY_F32) return false;
    if (depth > 0 && RAY_UNLIKELY(ray_wm_reused(x)) &&
        (x->type == RAY_LIST || x->type == RAY_DICT || x->type == RAY_TABLE) &&
        x != g_float_free_memo.skip)
        return key_float_free_shared(x, depth);
    return key_float_free_c(x, depth);
}
static inline bool key_float_free_c(ray_t* x, int depth) {
    if (x->type == RAY_LIST) {
        ray_t** cells = ray_data(x);
        for (int64_t i = 0; i < x->len; i++) {
            ray_t* c = cells[i];
            if (c && c->type < 0) {   /* an atom: decided here, without a call */
                if (c->type == -RAY_F64 || c->type == -RAY_F32) return false;
                continue;
            }
            if (!key_float_free_d(c, depth + 1)) return false;
        }
        return true;
    }
    if (x->type == RAY_DICT) return key_float_free_part(ray_dict_keys(x), depth) && key_float_free_part(ray_dict_vals(x), depth);
    if (x->type == RAY_TABLE) {
        for (int64_t c = 0; c < ray_table_ncols(x); c++) {
            ray_t* col = ray_table_col_idx(x, c);
            if (col && RAY_IS_ERR(col)) { ray_error_free(col); continue; }
            if (!key_float_free_part(col, depth)) return false;
        }
    }
    return true;
}

/* ray_key_hash for a pool worker: runtime-domain symbols read from the
 * borrowed `view`, not through ray_sym_str's lock.  Same text, same hash.
 * `seen` (may be NULL) is set when x holds a TIMESPAN; `inexact` (may be
 * NULL) gathers the RAY_KEY_BIG_I64 / RAY_KEY_FLOAT atoms x holds. */
uint64_t ray_key_hash_view(ray_t* x, int spans, const ray_group_sym_view_t* view, bool* seen, uint8_t* inexact) {
    return key_hash(x, spans, view, seen, inexact);
}

/* RAY_KEY_SPAN_* bits for the cells of `x` (a key set, or one cell). */
enum { KEY_SPAN_WALK_FLOAT = 8 };
static int key_span_flags_d(ray_t* x, bool track_float, int depth);
static inline int key_span_flags_body(ray_t* x, bool track_float, int depth);
/* The entry starts at depth 0 with the body inlined (as key_hash's). */
static int key_span_flags(ray_t* x, bool track_float) { return key_span_flags_body(x, track_float, 0); }
static inline int key_span_flags_c(ray_t* x, bool track_float, int depth);
static _Thread_local ray_walk_memo_t g_span_memo;
static inline int key_span_flags_c(ray_t* x, bool track_float, int depth);
__attribute__((noinline)) static int key_span_flags_shared(ray_t* x, bool track_float, int depth) {
    ray_walk_memo_t* m = &g_span_memo;
    const void* skip = m->skip;
    m->skip = x;
    uint64_t tag = (uint64_t)depth << 1 | track_float, v;
    if (!m->active) {   /* the outermost visit: it cannot recur inside itself */
        ray_wm_begin(m);
        v = (uint64_t)(uint32_t)key_span_flags_d(x, track_float, depth);
        ray_wm_end(m);
    } else if (!ray_wm_get(m, x, NULL, tag, &v)) {
        v = (uint64_t)(uint32_t)key_span_flags_d(x, track_float, depth);
        ray_wm_put(m, x, NULL, tag, v);
    }
    m->skip = skip;
    return (int)(uint32_t)v;
}
/* A dict's keys or values, or a table's column, at depth + 1: a typed
 * vector (the usual part) is decided here, without a call. */
static inline int key_span_part(ray_t* p, int depth) {
    if (p && p->type > 0 && p->type != RAY_LIST && p->type != RAY_TABLE && p->type != RAY_DICT)
        return ray_has_timespan(p) ? RAY_KEY_SPAN_VEC : 0;
    return key_span_flags_d(p, false, depth + 1);
}
static inline __attribute__((always_inline))
int key_span_flags_body(ray_t* x, bool track_float, int depth) {
    if (!x) return 0;
    if (x->type < 0) {
        if (x->type == -RAY_TIMESPAN) return RAY_KEY_SPAN_ATOM;
        return track_float && (x->type == -RAY_F64 || x->type == -RAY_F32) ? KEY_SPAN_WALK_FLOAT : 0;
    }
    if (RAY_UNLIKELY(depth >= KEY_WALK_DEPTH))   /* too deep to walk (key_inexact_bits) */
        return RAY_KEY_SPAN_ATOM | (track_float ? KEY_SPAN_WALK_FLOAT : 0);
    if (x->type > 0 && ray_has_timespan(x)) return RAY_KEY_SPAN_VEC;
    if (depth > 0 && RAY_UNLIKELY(ray_wm_reused(x)) &&
        (x->type == RAY_LIST || x->type == RAY_DICT || x->type == RAY_TABLE) &&
        x != g_span_memo.skip)
        return key_span_flags_shared(x, track_float, depth);
    return key_span_flags_c(x, track_float, depth);
}
/* A list cell whose own cells are atoms and vectors: its flags in one
 * pass, as key_span_flags_d would give them, with no call and no memo
 * test (#1627: a flat list costs no more to walk again than it holds).
 * False, with nothing computed, at its first list, dict or table cell. */
static inline bool key_span_flat_list(ray_t* l, bool track_float, int* out) {
    int spans = 0;
    ray_t** cells = ray_data(l);
    for (int64_t i = 0; i < l->len; i++) {
        ray_t* c = cells[i];
        if (!c) continue;
        int type = c->type;
        if (type < 0) {
            if (type == -RAY_TIMESPAN) spans |= RAY_KEY_SPAN_ATOM;
            else if (track_float && (type == -RAY_F64 || type == -RAY_F32)) spans |= KEY_SPAN_WALK_FLOAT;
        } else if (type == RAY_LIST || type == RAY_DICT || type == RAY_TABLE) {
            return false;
        } else if (ray_has_timespan(c)) {
            spans |= RAY_KEY_SPAN_VEC;
        }
    }
    *out = spans;
    return true;
}
/* A dict cell whose keys and values are vectors or flat lists: its flags in
 * one pass, as key_span_flags_d gives them (a dict's parts take no float
 * tracking, and any span bit is RAY_KEY_SPAN_ATOM). */
static inline bool key_span_flat_part(ray_t* p, int* out) {
    if (!p) { *out = 0; return true; }
    if (p->type == RAY_LIST) return key_span_flat_list(p, false, out);
    if (p->type == RAY_DICT || p->type == RAY_TABLE) return false;
    *out = p->type > 0 && ray_has_timespan(p) ? RAY_KEY_SPAN_VEC
         : p->type == -RAY_TIMESPAN ? RAY_KEY_SPAN_ATOM : 0;
    return true;
}
static inline bool key_span_flat_dict(ray_t* d, int* out) {
    int k, v;
    if (!key_span_flat_part(ray_dict_keys(d), &k) || !key_span_flat_part(ray_dict_vals(d), &v))
        return false;
    *out = (k | v) ? RAY_KEY_SPAN_ATOM : 0;
    return true;
}
static inline int key_span_flags_c(ray_t* x, bool track_float, int depth) {
    int spans = 0;
    if (x->type == RAY_LIST) {
        ray_t** cells = ray_data(x);
        for (int64_t i = 0; i < x->len && (spans & (RAY_KEY_SPAN_ATOM | RAY_KEY_SPAN_VEC)) != (RAY_KEY_SPAN_ATOM | RAY_KEY_SPAN_VEC); i++) {
            ray_t* c = cells[i];
            int flat;
            if (c && c->type < 0) {
                int type = c->type;
                if (type == -RAY_TIMESPAN) spans |= RAY_KEY_SPAN_ATOM;
                else if (track_float && (type == -RAY_F64 || type == -RAY_F32)) spans |= KEY_SPAN_WALK_FLOAT;
            } else if (c && c->type == RAY_LIST && depth + 1 < KEY_WALK_DEPTH &&
                       key_span_flat_list(c, track_float, &flat)) {
                spans |= flat;
            } else if (c && c->type == RAY_DICT && depth + 2 < KEY_WALK_DEPTH &&
                       key_span_flat_dict(c, &flat)) {
                spans |= flat;
            } else spans |= key_span_flags_d(c, track_float, depth + 1);
        }
    } else if (x->type == RAY_TABLE) {
        /* atom_eq compares a table's columns (a dict's keys and values)
         * with atom_eq too, so a TIMESPAN inside meets numbers element by
         * element, which ray_atom_hash's type-and-length vector hash does
         * not see: a TIMESPAN [1 2] column and an I64 [1 2] one are equal.
         * Any span bit hashes such a cell to 0 (ray_key_hash). */
        for (int64_t c = 0; c < ray_table_ncols(x) && !spans; c++) {
            ray_t* col = ray_table_col_idx(x, c);
            if (col && RAY_IS_ERR(col)) { ray_error_free(col); continue; }
            spans |= key_span_part(col, depth);
        }
        if (spans) spans = RAY_KEY_SPAN_ATOM;
    } else if (x->type == RAY_DICT) {
        spans = key_span_part(ray_dict_keys(x), depth) | key_span_part(ray_dict_vals(x), depth);
        if (spans) spans = RAY_KEY_SPAN_ATOM;
    }
    return spans;
}
static int key_span_flags_d(ray_t* x, bool track_float, int depth) {
    return key_span_flags_body(x, track_float, depth);
}

int ray_key_spans(ray_t* x) { return key_span_flags(x, false); }

/* ── LIST cell sets ──────────────────────────────────────────────────
 * distinct, in, except, sect and union over LIST operands decide with
 * atom_eq.  A set hashes each cell once with ray_key_hash and asks atom_eq
 * only within one hash: open addressing over distinct hashes, each slot
 * heading a chain of every cell added with that hash.  Cells are never
 * merged: atom_eq is not transitive (a TIMESPAN vector equals an I64 and
 * an I32 vector that differ; I64s meet through one F64), so a probe asks
 * every cell of its hash, which is the nested scan's answer. */
typedef struct {
    ray_t**   cells;  /* the cells added, by index */
    uint64_t* hash;   /* per slot: its chain's hash */
    int64_t*  head;   /* per slot: the last cell added, -1 when empty */
    int64_t*  next;   /* per cell: the next cell of its chain, -1 at the end */
    uint64_t  mask;
    int       spans;
    int64_t   n;      /* cells the set covers */
    int       tmask;  /* in and find: the temporal types among them (list_set_temporal), -1 until asked */
} list_set_t;

/* Below this many cell pairs (probes x cells) the nested atom_eq scan is
 * cheaper than building a set: the two meet at 50-100 pairs, ~0.25 us,
 * for atom and vector cells alike. */
#define LIST_SET_MIN_PAIRS 64

/* Room for n cells of `cells`, hashed with `spans` (ray_key_spans over
 * every cell the set will compare, both operands). */
static bool list_set_init(list_set_t* s, ray_t** cells, int64_t n, int spans) {
    uint64_t cap = 16;
    while (cap < (uint64_t)n * 2) cap <<= 1;
    char* mem = ray_alloc_raw((size_t)cap * 16 + (size_t)n * sizeof(int64_t));
    if (!mem) return false;
    s->cells = cells;
    s->hash  = (uint64_t*)mem;
    s->head  = (int64_t*)(mem + cap * 8);
    s->next  = (int64_t*)(mem + cap * 16);
    s->mask  = cap - 1;
    s->spans = spans;
    s->n     = n;
    s->tmask = -1;
    memset(s->head, 0xff, (size_t)cap * 8);
    return true;
}

static void list_set_destroy(list_set_t* s) { ray_free_raw(s->hash); }

/* Add cells[i], whose ray_key_hash is h. */
static inline void list_set_add(list_set_t* s, int64_t i, uint64_t h) {
    uint64_t at = h & s->mask;
    while (s->head[at] >= 0 && s->hash[at] != h) at = (at + 1) & s->mask;
    s->hash[at] = h;
    s->next[i] = s->head[at];
    s->head[at] = i;
}

/* Whether a cell added equals x (hash h).  `left`: x is atom_eq's left
 * operand, as in the scan this answers for. */
static inline bool list_set_has(const list_set_t* s, ray_t* x, uint64_t h, bool left) {
    for (uint64_t at = h & s->mask; s->head[at] >= 0; at = (at + 1) & s->mask) {
        if (s->hash[at] != h) continue;
        for (int64_t i = s->head[at]; i >= 0; i = s->next[i])
            if (left ? atom_eq(x, s->cells[i]) : atom_eq(s->cells[i], x)) return true;
        return false;
    }
    return false;
}

/* A set over every cell of the LIST `l`. */
static bool list_set_of(list_set_t* s, ray_t* l, int spans) {
    ray_t** cells = ray_data(l);
    if (!list_set_init(s, cells, l->len, spans)) return false;
    for (int64_t i = 0; i < l->len; i++)
        list_set_add(s, i, ray_key_hash(cells[i], spans));
    return true;
}

/* ── A DATE, TIME and TIMESTAMP of different types in in and find ──────
 * == meets them as the instants they hold (temporal_recast) and calls two
 * nulls equal; in, not-in and find answer as it does.  A typed operand is
 * re-expressed in the other operand's type, so the routes of one type
 * answer it, an attached index on the haystack among them; a list's cells
 * meet by in_atom_eq.  atom_eq keeps a temporal value equal to its own type
 * only, and distinct and the set operations with it. */
static inline int64_t temporal_atom_payload(ray_t* a) {
    return a->type == -RAY_TIMESTAMP ? a->i64 : (int64_t)a->i32;
}

/* The temporal atom a as an atom of temporal type `to` holding its instant,
 * or to's null for a null; NULL when no value of `to` holds that instant. */
static ray_t* temporal_atom_as(ray_t* a, int8_t to) {
    if (RAY_ATOM_IS_NULL(a)) return ray_typed_null((int8_t)-to);
    int64_t v;
    if (!temporal_recast((int8_t)-a->type, temporal_atom_payload(a), to, &v)) return NULL;
    ray_t* r = to == RAY_TIMESTAMP ? ray_timestamp(v) : to == RAY_DATE ? ray_date(v) : ray_time(v);
    return r ? r : ray_error("oom", NULL);
}

static __attribute__((noinline, cold)) int temporal_atom_eq(ray_t* a, ray_t* b) {
    bool na = RAY_ATOM_IS_NULL(a), nb = RAY_ATOM_IS_NULL(b);
    if (na || nb) return na && nb;
    int64_t v;
    return temporal_recast((int8_t)-a->type, temporal_atom_payload(a), (int8_t)-b->type, &v) &&
           v == temporal_atom_payload(b);
}

/* Two cells as in and find compare them: atom_eq, and two temporal atoms
 * of different types by their instants. */
static inline int in_atom_eq(ray_t* a, ray_t* b) {
    if (RAY_UNLIKELY(a->type != b->type) && a->type < 0 && b->type < 0 &&
        temporal_cross((int8_t)-a->type, (int8_t)-b->type))
        return temporal_atom_eq(a, b);
    return atom_eq(a, b);
}

/* The temporal types among the set's cells, bit 1 << type each. */
static int list_set_temporal(list_set_t* s) {
    if (s->tmask < 0) {
        int m = 0;
        for (int64_t i = 0; i < s->n; i++)
            if (s->cells[i] && is_temporal(s->cells[i])) m |= 1 << -s->cells[i]->type;
        s->tmask = m;
    }
    return s->tmask;
}

/* The temporal atom x as each other temporal type the set holds: `fn` is
 * called with every such atom holding x's instant until it answers true.
 * 1 when it did, 0 when not, -1 out of memory. */
typedef bool (*instant_probe_fn)(list_set_t* s, ray_t* y, void* ctx);
static int list_set_instants(list_set_t* s, ray_t* x, instant_probe_fn fn, void* ctx) {
    static const int8_t types[3] = { RAY_DATE, RAY_TIME, RAY_TIMESTAMP };
    int m = list_set_temporal(s) & ~(1 << -x->type);
    for (int k = 0; k < 3; k++) {
        if (!(m & (1 << types[k]))) continue;
        ray_t* y = temporal_atom_as(x, types[k]);
        if (!y) continue;
        if (RAY_IS_ERR(y)) { ray_error_free(y); return -1; }
        bool done = fn(s, y, ctx);
        ray_release(y);
        if (done) return 1;
    }
    return 0;
}

static bool instant_has(list_set_t* s, ray_t* y, void* ctx) {
    (void)ctx;
    return list_set_has(s, y, ray_key_hash(y, s->spans), true);
}

/* The first cell of the set equal to x (hash h) by atom_eq, the cell on the
 * left, or -1: the lowest index when the cells were added in reverse. */
static int64_t list_set_first(const list_set_t* s, ray_t* x, uint64_t h) {
    for (uint64_t at = h & s->mask; s->head[at] >= 0; at = (at + 1) & s->mask) {
        if (s->hash[at] != h) continue;
        for (int64_t i = s->head[at]; i >= 0; i = s->next[i])
            if (atom_eq(s->cells[i], x)) return i;
        return -1;
    }
    return -1;
}

static bool instant_first(list_set_t* s, ray_t* y, void* ctx) {
    int64_t* first = ctx;
    int64_t i = list_set_first(s, y, ray_key_hash(y, s->spans));
    if (i >= 0 && (*first < 0 || i < *first)) *first = i;
    return false;   /* every type: the earliest cell of any of them */
}

/* Whether the set holds a cell in_atom_eq calls equal to x, x on the left:
 * 1, 0, or -1 out of memory. */
static int in_list_set_has(list_set_t* s, ray_t* x) {
    if (list_set_has(s, x, ray_key_hash(x, s->spans), true)) return 1;
    if (RAY_LIKELY(!is_temporal(x))) return 0;
    return list_set_instants(s, x, instant_has, NULL);
}

static inline int64_t temporal_cell(ray_t* x, int64_t i) {
    return x->type == RAY_TIMESTAMP ? ((const int64_t*)ray_data(x))[i]
                                    : (int64_t)((const int32_t*)ray_data(x))[i];
}

/* Cell i of the temporal vector x holds an instant no value of `to` holds. */
static bool temporal_cell_lost(ray_t* x, int64_t i, int8_t to) {
    int64_t v = temporal_cell(x, i), q;
    return v != (x->type == RAY_TIMESTAMP ? NULL_I64 : (int64_t)NULL_I32) &&
           !temporal_recast(x->type, v, to, &q);
}

/* The DATE, TIME or TIMESTAMP vector x as a vector of temporal type `to`,
 * cell by cell: the same instant, or to's null for a null and for a cell no
 * value of `to` holds.  *lost is set when there is such a cell
 * (temporal_cell_lost tells which). */
static ray_t* temporal_vec_as(ray_t* x, int8_t to, bool* lost) {
    int64_t n = x->len;
    ray_t* r = ray_vec_new(to, n);
    if (!r || RAY_IS_ERR(r)) return r ? r : ray_error("oom", NULL);
    r->len = n;
    bool nulls = false;
    int64_t null = x->type == RAY_TIMESTAMP ? NULL_I64 : (int64_t)NULL_I32;
    for (int64_t i = 0; i < n; i++) {
        int64_t v = temporal_cell(x, i), q;
        if (!temporal_recast(x->type, v, to, &q)) {
            if (v != null) *lost = true;
            nulls = true;
            q = to == RAY_TIMESTAMP ? NULL_I64 : (int64_t)NULL_I32;
        }
        if (to == RAY_TIMESTAMP) ((int64_t*)ray_data(r))[i] = q;
        else ((int32_t*)ray_data(r))[i] = (int32_t)q;
    }
    if (nulls) r->attrs |= RAY_ATTR_HAS_NULLS;
    return r;
}

/* Forward declaration */
ray_t* list_to_typed_vec(ray_t* list, int8_t orig_vec_type);

/* The first-occurrence row ids `idx[0..count)` (one per value, each a row of
 * a `len`-row vector) put in row order, so the distinct values come out in
 * first-occurrence order (#1477): a bitmap of the ids, scanned once.  False
 * on oom. */
static int i64_asc_cmp(const void* a, const void* b) {
    int64_t x = *(const int64_t*)a, y = *(const int64_t*)b;
    return (x > y) - (x < y);
}
static bool distinct_ids_in_row_order(int64_t* idx, int64_t count, int64_t len) {
    if (count < 2) return true;
    if (count <= 64) { qsort(idx, (size_t)count, sizeof(int64_t), i64_asc_cmp); return true; }
    size_t words = (size_t)((len + 63) / 64);
    uint64_t* bits = (uint64_t*)ray_calloc_raw(words * sizeof(uint64_t));
    if (!bits) return false;
    for (int64_t k = 0; k < count; k++) bits[idx[k] >> 6] |= 1ull << (idx[k] & 63);
    int64_t c = 0;
    for (size_t w = 0; w < words; w++) {
        uint64_t b = bits[w];
        while (b) {
            idx[c++] = (int64_t)(w * 64) + __builtin_ctzll(b);
            b &= b - 1;
        }
    }
    ray_free_raw(bits);
    return true;
}

/* Eager vector dedup — called by the DAG executor's OP_DISTINCT case.
 * Factored out so the executor doesn't go through ray_distinct_fn, which
 * is now a lazy producer for vectors and would re-wrap into a chain.
 * Every typed vector keeps first-occurrence order (#1477). */
/* The largest SYM domain distinct_vec_eager dedups with a presence array
 * (a byte a symbol): past it the radix kernel's partitions beat the
 * array's misses (#1795). */
#define SYM_SEEN_MAX ((int64_t)1 << 23)

ray_t* distinct_vec_eager(ray_t* x) {
    int64_t len = ray_len(x);
    if (len == 0) { ray_retain(x); return x; }

    /* Fast path: when a fresh, null-free sort index is attached, walk the
     * permutation once to collect the first-in-run row ids (each value's
     * first occurrence), in O(n) with no hash table.  The walk gives them in
     * value order; they are put back in row order below.
     * Guard on ray_index_has to avoid a consult bump when no index exists
     * (mirrors the find fast-path's !has_nulls && ray_index_has gate). */
    if (x->type != RAY_SYM && x->type != RAY_GUID && x->type != RAY_STR
            && ray_index_has(x)) {
        ray_idx_consults[IDX_SITE_DISTINCT]++;
        int64_t count = 0;
        ray_t* ids = ray_index_distinct_ids(x, &count);
        if (ids) {
            ray_idx_hits[IDX_SITE_DISTINCT]++;
            ray_idx_note_use(x);
            /* one first-occurrence row per value, in value order: put the
             * rows in row order */
            if (!distinct_ids_in_row_order((int64_t*)ray_data(ids), count, len)) {
                ray_release(ids);
                return ray_error("oom", NULL);
            }
            ray_t* result = gather_by_idx(x, (int64_t*)ray_data(ids), count);
            ray_release(ids);
            return result;
        }
    }

    /* A guid hash index: its groups are the distinct guids, each one's
     * first row in first-appearance order (ray_index_hash_first_rows). */
    if (x->type == RAY_GUID && ray_index_has(x)) {
        ray_idx_consults[IDX_SITE_DISTINCT]++;
        ray_t* ids = ray_index_hash_first_rows(x);
        if (ids) {
            ray_idx_hits[IDX_SITE_DISTINCT]++;
            ray_idx_note_use(x);
            ray_t* result = gather_by_idx(x, (int64_t*)ray_data(ids), ray_len(ids));
            ray_release(ids);
            return result;
        }
    }

    int64_t idx_stack[256];
    int64_t* idx = (len <= 256) ? idx_stack : (int64_t*)ray_alloc_raw((size_t)len * sizeof(int64_t));
    if (!idx) return ray_error("oom", NULL);

    /* SYM presence-bitmap dedup: a SYM code is a position in [0, domain_count),
     * so a domain_count-byte "seen" array collects the first-occurrence row
     * ids in O(n) with NO hashing — identical first-appearance order to the
     * hashset path below.  The domain is every symbol the vector's codes can
     * name (for an in-memory vector, every symbol the runtime interned), not
     * its distinct values.  Gate dc<=len so the array never costs more than
     * the data it replaces, and dc<=SYM_SEEN_MAX; a larger domain takes the
     * radix kernel below (it reads SYM codes too), a short vector the
     * hashset. */
    if (x->type == RAY_SYM) {
        int64_t dc = ray_sym_domain_count(ray_sym_vec_domain(x));
        if (dc > 0 && dc <= SYM_SEEN_MAX && dc <= len) {
            uint8_t* seen = (uint8_t*)ray_calloc_raw((size_t)dc);
            if (!seen) { if (idx != idx_stack) ray_free_raw(idx); return ray_error("oom", NULL); }
            const void* data = ray_data(x);
            int8_t ty = x->type; uint16_t at = x->attrs;
            int64_t count = 0;
            for (int64_t b = 0; b < len; b += RAY_CANCEL_ROWS) {
                if (ray_cancel_poll()) {
                    ray_free_raw(seen);
                    if (idx != idx_stack) ray_free_raw(idx);
                    return ray_error("cancel", "interrupted");
                }
                int64_t e = len - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : len;
                for (int64_t i = b; i < e; i++) {
                    int64_t code = ray_read_sym(data, i, ty, at);
                    if (!seen[code]) { seen[code] = 1; idx[count++] = i; }
                }
            }
            ray_free_raw(seen);
            ray_t* result = gather_by_idx(x, idx, count);
            if (idx != idx_stack) ray_free_raw(idx);
            return result;
        }
    }

    /* Dict-encoded STR: dedup on the int32 dict-code vector (codes in
     * [0, n_distinct)) via a presence array — first-occurrence order, no
     * string hashing.  Mirrors the SYM presence path; gated nd<=len so the
     * seen[] array never costs more than the data it replaces. */
    if (x->type == RAY_STR && ray_index_kind(x) == RAY_IDX_DICT) {
        ray_index_t* dix = ray_index_payload(x->index);
        int64_t nd = dix->u.dict.n_distinct;
        ray_t* codes_v = dix->u.dict.codes;
        if (nd > 0 && nd <= len && codes_v && !RAY_IS_ERR(codes_v)
            && codes_v->len == len) {
            const int32_t* codes = (const int32_t*)ray_data(codes_v);
            uint8_t* seen = (uint8_t*)ray_calloc_raw((size_t)nd);
            if (!seen) { if (idx != idx_stack) ray_free_raw(idx); return ray_error("oom", NULL); }
            int64_t count = 0;
            for (int64_t b = 0; b < len; b += RAY_CANCEL_ROWS) {
                if (ray_cancel_poll()) {
                    ray_free_raw(seen);
                    if (idx != idx_stack) ray_free_raw(idx);
                    return ray_error("cancel", "interrupted");
                }
                int64_t e = len - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : len;
                for (int64_t i = b; i < e; i++) {
                    int32_t c = codes[i];
                    if (c >= 0 && c < nd && !seen[c]) { seen[c] = 1; idx[count++] = i; }
                }
            }
            ray_free_raw(seen);
            ray_t* result = gather_by_idx(x, idx, count);
            if (idx != idx_stack) ray_free_raw(idx);
            return result;
        }
    }

    /* Parallel radix kernel for large fixed-width columns — same
     * partition scheme as exec_count_distinct, producing the same row-id
     * set the hashset pass below would (one first-occurrence id per
     * value).  NULL means the kernel declined (type, size, pool, or
     * memory) and the hashset handles it.  Either way the ids are in row
     * order and flow into the shared gather, so the results are identical. */
    int64_t count = 0;
    ray_t* rids = distinct_radix_first_ids(x);
    if (rids && RAY_IS_ERR(rids)) {
        if (idx != idx_stack) ray_free_raw(idx);
        return rids;
    }
    if (rids) {
        count = ray_len(rids);
        memcpy(idx, ray_data(rids), (size_t)count * sizeof(int64_t));
        ray_release(rids);
    } else if (x->type == RAY_GUID && len < (1 << 16)) {
        /* a column too short for the guid kernel: in_guid's table of
         * 16-byte keys, without the hashset's per-row type dispatch; it
         * takes the zero guid once, as the hashset does.  A longer one the
         * kernel declined, short of memory, takes the hashset, at 8 bytes
         * a slot to this table's 16. */
        guid_set_t gs;
        if (!guid_set_init(&gs, len)) {
            if (idx != idx_stack) ray_free_raw(idx);
            return ray_error("oom", NULL);
        }
        const uint8_t* gd = (const uint8_t*)ray_data(x);
        for (int64_t i = 0; i < len; i++)
            if (guid_set_add(&gs, gd + i * 16)) idx[count++] = i;
        ray_free_raw(gs.keys);
    } else {
        hashset_t hs;
        if (!hashset_init(&hs, x, len)) {
            if (idx != idx_stack) ray_free_raw(idx);
            return ray_error("oom", NULL);
        }
        /* the rows in blocks, a cancel poll before each (#1747) */
        for (int64_t b = 0; b < len; b += RAY_CANCEL_ROWS) {
            if (ray_cancel_poll()) {
                hashset_destroy(&hs);
                if (idx != idx_stack) ray_free_raw(idx);
                return ray_error("cancel", "interrupted");
            }
            int64_t e = len - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : len;
            for (int64_t i = b; i < e; i++)
                if (hashset_insert(&hs, i)) idx[count++] = i;
        }
        hashset_destroy(&hs);
    }

    /* Every type keeps first-occurrence order (#1477): the hash passes and
     * the radix kernel (which sweeps its first-row flags by row) all give
     * the ids in row order already, so no sort follows. */

    ray_t* result = gather_by_idx(x, idx, count);
    if (idx != idx_stack) ray_free_raw(idx);
    return result;
}

/* `cnt`/`ncnt` are the partition row counts of the column's table (NULL
 * when the column is met on its own): a NULL segment, a partition without
 * the column, then yields its rows as the type's null. */
static ray_t* parted_to_flat_vec_c(ray_t* x, const int64_t* cnt, int64_t ncnt) {
    if (!x || !RAY_IS_PARTED(x->type)) return ray_error("type", "parted: the value is not a parted column");
    int8_t base = (int8_t)RAY_PARTED_BASETYPE(x->type);
    ray_t** segs = (ray_t**)ray_data(x);
    int64_t total = parted_rows_counted(x, cnt, ncnt);

    /* RAY_LIST: share (retain) elements — ray_vec_new rejects type 0 and
     * the per-cell copy below has no notion of nested elements. */
    if (base == RAY_LIST)
        return parted_flatten_list_c(segs, x->len, cnt, ncnt);

    ray_t* out = ray_vec_new(base, base == RAY_STR ? 0 : total);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    if (base != RAY_STR) out->len = total;

    int64_t pos = 0;
    for (int64_t s = 0; s < x->len; s++) {
        ray_t* seg = segs[s];
        if (!seg) {
            int64_t n = parted_seg_rows(segs, s, cnt, ncnt);
            if (base == RAY_STR) {
                for (int64_t b = 0; b < n; b += RAY_CANCEL_ROWS) {
                    if (ray_cancel_poll()) {
                        ray_release(out);
                        return ray_error("cancel", "interrupted");
                    }
                    int64_t e = n - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : n;
                    for (int64_t i = b; i < e; i++) {
                        out = ray_str_vec_append_take(out, "", 0);
                        if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
                        ray_vec_set_null(out, pos++, true);
                    }
                }
            } else {
                parted_fill_nulls(out, pos, n);
                pos += n;
            }
            continue;
        }
        /* a dense segment of a fixed-width base other than SYM (whose
         * segments may differ in width and domain): its bytes and nulls */
        if (base != RAY_STR && base != RAY_SYM && seg->type == base &&
            !(seg->attrs & RAY_ATTR_SLICE) && ray_is_vec(seg)) {
            size_t esz = (size_t)ray_type_sizes[base];
            memcpy((char*)ray_data(out) + (size_t)pos * esz, ray_data(seg), (size_t)seg->len * esz);
            if (ray_vec_may_have_nulls(seg))
                for (int64_t i = 0; i < seg->len; i++)
                    if (ray_vec_is_null(seg, i)) ray_vec_set_null(out, pos + i, true);
            pos += seg->len;
            continue;
        }
        /* the rows in blocks, a cancel poll before each (#1747) */
        for (int64_t b = 0; b < seg->len; b += RAY_CANCEL_ROWS) {
            if (ray_cancel_poll()) {
                ray_release(out);
                return ray_error("cancel", "interrupted");
            }
            int64_t e = seg->len - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : seg->len;
            if (base == RAY_STR) {
                for (int64_t i = b; i < e; i++, pos++) {
                    size_t slen = 0;
                    const char* sp = ray_str_vec_get(seg, i, &slen);
                    out = ray_str_vec_append_take(out, sp ? sp : "", sp ? slen : 0);
                    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
                    if (ray_vec_is_null(seg, i)) ray_vec_set_null(out, pos, true);
                }
                continue;
            }
            for (int64_t i = b; i < e; i++, pos++) {
                int allocated = 0;
                ray_t* elem = collection_elem(seg, i, &allocated);
                if (!elem || RAY_IS_ERR(elem) || store_typed_elem(out, pos, elem) != 0) {
                    if (allocated && elem && !RAY_IS_ERR(elem)) ray_release(elem);
                    ray_release(out);
                    return elem && RAY_IS_ERR(elem) ? elem : ray_error("type", "parted: a cell could not be read");
                }
                if (allocated) ray_release(elem);
            }
        }
    }
    return out;
}

static ray_t* parted_to_flat_vec(ray_t* x) {
    return parted_to_flat_vec_c(x, NULL, 0);
}

/* (distinct x) — remove duplicates. Dispatches on type:
 *   table → deduplicate rows (via DAG GROUP with zero aggs)
 *   vector → remove duplicate elements, preserving first occurrence
 *   string → unique characters, preserving first occurrence */
ray_t* ray_distinct_fn(ray_t* x) {
    /* Extend an existing lazy chain — must come before the lazy-materialise
     * guard so the chain is preserved rather than collapsed. */
    if (ray_is_lazy(x)) return ray_lazy_append(x, OP_DISTINCT);
    /* A .parquet.scan source is the table it reads (see ray_take_fn). */
    ray_t* scan = ray_parquet_source_table(x);
    if (scan) {
        if (RAY_IS_ERR(scan)) return scan;
        ray_t* r = ray_distinct_fn(scan); ray_release(scan); return r;
    }

    /* Table distinct: dispatch to table-specific implementation */
    if (x->type == RAY_TABLE)
        return ray_table_distinct_fn(x);

    if (RAY_IS_PARTED(x->type)) {
        ray_t* flat = parted_to_flat_vec(x);
        if (!flat || RAY_IS_ERR(flat)) return flat ? flat : ray_error("oom", NULL);
        ray_t* out = distinct_vec_eager(flat);
        ray_release(flat);
        return out;
    }

    /* String distinct: unique chars in first-occurrence order, as every
     * other distinct (#1478, #1486) */
    if (ray_is_atom(x) && (-x->type) == RAY_STR) {
        const char* sp = ray_str_ptr(x);
        size_t slen = ray_str_len(x);
        if (slen == 0) { ray_retain(x); return x; }
        char uniq[256];
        bool seen[256] = {false};
        int nu = 0;
        for (size_t i = 0; i < slen; i++) {
            unsigned char c = (unsigned char)sp[i];
            if (seen[c]) continue;
            seen[c] = true;
            uniq[nu++] = (char)c;
        }
        // cppcheck-suppress uninitvar // only the first nu bytes, filled above, are read
        return ray_str(uniq, (size_t)nu);
    }

    /* Typed vector path: start a fresh lazy chain.  The DAG executor will
     * call distinct_vec_eager() when the chain is materialised. */
    if (ray_is_vec(x)) {
        ray_graph_t* g = ray_graph_new_small(NULL);
        if (!g) return ray_error("oom", NULL);
        ray_op_t* in = ray_graph_input_vec(g, x);
        ray_op_t* op = ray_distinct_op(g, in);
        return ray_lazy_wrap(g, op);
    }

    ray_t* _bx = NULL;
    x = unbox_vec_arg(x, &_bx);
    if (RAY_IS_ERR(x)) return x;
    if (!is_list(x)) { if (_bx) ray_release(_bx); return ray_error("type", "distinct: argument must be a list, got %s", ray_type_name(x->type)); }
    int64_t len = ray_len(x);
    if (len == 0) { if (_bx) ray_release(_bx); ray_retain(x); return x; }
    ray_t** elems = (ray_t**)ray_data(x);

    ray_t* result = ray_alloc(len * sizeof(ray_t*));
    if (!result) { if (_bx) ray_release(_bx); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    ray_t** out = (ray_t**)ray_data(result);
    int64_t count = 0;

    if (len * len >= LIST_SET_MIN_PAIRS) {
        /* A cell is new when no cell kept so far equals it. */
        list_set_t s;
        /* Detect floats only where key_hash propagates exact mode. Still
         * detect TIMESPAN inside tables and dicts for their span hash. */
        int flags = key_span_flags(x, true);
        int mode = flags == 0 ? RAY_KEY_EXACT_INT : flags & (RAY_KEY_SPAN_ATOM | RAY_KEY_SPAN_VEC);
        if (!list_set_init(&s, out, len, mode)) {
            result->len = 0;
            ray_release(result);
            if (_bx) ray_release(_bx);
            return ray_error("oom", NULL);
        }
        for (int64_t i = 0; i < len; i++) {
            uint64_t h = ray_key_hash(elems[i], s.spans);
            if (list_set_has(&s, elems[i], h, false)) continue;
            ray_retain(elems[i]);
            out[count] = elems[i];
            list_set_add(&s, count++, h);
        }
        list_set_destroy(&s);
    } else {
        for (int64_t i = 0; i < len; i++) {
            int dup = 0;
            for (int64_t j = 0; j < count; j++) {
                if (atom_eq(out[j], elems[i])) { dup = 1; break; }
            }
            if (!dup) {
                ray_retain(elems[i]);
                out[count++] = elems[i];
            }
        }
    }
    result->len = count;
    if (_bx) ray_release(_bx);
    return result;
}

/* (in val vec) — check membership */
/* One element of a collection left operand.  A string element is one whole
 * value, including when the left operand itself is a string and the right
 * operand is a list.  Only string-in-string checks are per character.  A
 * string set (vector) already compares whole strings in ray_in_fn. */
static ray_t* in_row(ray_t* elem, ray_t* vec) {
    if (elem->type == -RAY_STR && ray_is_atom(vec))
        return make_bool(atom_eq(elem, vec) ? 1 : 0);
    if (elem->type == -RAY_STR && vec->type == RAY_LIST) {
        ray_t** set = (ray_t**)ray_data(vec);
        for (int64_t j = 0; j < ray_len(vec); j++)
            if (atom_eq(elem, set[j])) return make_bool(1);
        return make_bool(0);
    }
    return ray_in_fn(elem, vec);
}

/* in's probes are the left operand's leaves: a TIMESPAN anywhere there is
 * a TIMESPAN atom probing the set, which rounds the numbers it meets. */
/* A shared list holding lists is walked once per probe walk (#1627,
 * ops/walkmemo.h); the memo is kept apart from the walk, so a walk over
 * unshared probes runs the code it always ran. */
static _Thread_local ray_walk_memo_t g_in_spans_memo;
static int in_probe_spans(ray_t* x);
static int in_probe_spans_list(ray_t* x) {
    int spans = 0;
    ray_t** cells = ray_data(x);
    for (int64_t i = 0; i < x->len && !(spans & RAY_KEY_SPAN_ATOM); i++) {
        ray_t* c = cells[i];
        if (c && c->type < 0) {   /* an atom: a TIMESPAN probes as one, nothing else counts */
            if (c->type == -RAY_TIMESPAN) spans |= RAY_KEY_SPAN_ATOM;
            continue;
        }
        spans |= in_probe_spans(c);
    }
    return spans;
}
__attribute__((noinline)) static int in_probe_spans_shared(ray_t* x) {
    ray_walk_memo_t* m = &g_in_spans_memo;
    uint64_t v;
    if (!m->active) {   /* the outermost visit: it cannot recur inside itself */
        ray_wm_begin(m);
        v = (uint64_t)in_probe_spans_list(x);
        ray_wm_end(m);
    } else if (!ray_wm_get(m, x, NULL, 0, &v)) {
        v = (uint64_t)in_probe_spans_list(x);
        ray_wm_put(m, x, NULL, 0, v);
    }
    return (int)v;
}
static int in_probe_spans(ray_t* x) {
    if (!x) return 0;
    if (ray_has_timespan(x)) return RAY_KEY_SPAN_ATOM;
    if (x->type != RAY_LIST) return ray_key_spans(x);
    if (RAY_UNLIKELY(ray_wm_reused(x))) return in_probe_spans_shared(x);
    return in_probe_spans_list(x);
}

/* ray_in_fn's per-element walk of a collection `val` against the LIST
 * `vec`, with `s` the set of vec's cells: the same answers and shapes (a
 * bool vector, or a list from the first element that answers a vector),
 * one probe per leaf instead of a scan.  An atom, table or dict element is
 * a leaf; a list or non-string vector recurses, as ray_in_fn does; any
 * other element takes in_row. */
static ray_t* in_list_rows(ray_t* val, ray_t* vec, list_set_t* s);
/* A shared row list is answered once per `in` (#1627): its answer is kept
 * (the memo holds a reference) and reused wherever the list recurs. */
static _Thread_local ray_walk_memo_t g_in_rows_memo;
typedef struct { ray_t* val; ray_t* vec; list_set_t* s; } in_rows_ctx_t;
static ray_t* in_rows_run(void* p) {
    in_rows_ctx_t* c = p;
    return in_list_rows(c->val, c->vec, c->s);
}
static ray_t* in_list_rows_shared(ray_t* val, ray_t* vec, list_set_t* s) {
    if (RAY_LIKELY(val->type != RAY_LIST || !ray_wm_reused(val))) return in_list_rows(val, vec, s);
    in_rows_ctx_t c = { val, vec, s };
    /* keyed on the set's value and its span rule, not the set's address */
    return ray_wm_result(&g_in_rows_memo, val, vec, (uint64_t)(uint32_t)s->spans, in_rows_run, &c);
}
static ray_t* in_list_rows(ray_t* val, ray_t* vec, list_set_t* s) {
    /* A list's rows that are lists go through here again: one frame per
     * level of nesting, and a value can be nested arbitrarily deep (#1591). */
    if (RAY_UNLIKELY(ray_stack_short()))
        return ray_error("limit", "in: value nested too deep for this thread's stack");
    int64_t vlen = ray_len(val);
    ray_t* result = ray_vec_new(RAY_BOOL, vlen);
    if (!result || RAY_IS_ERR(result)) return result ? result : ray_error("oom", NULL);
    result->len = vlen;
    bool* out = (bool*)ray_data(result);
    bool boxed = false;
    for (int64_t i = 0; i < vlen; i++) {
        int alloc = 0;
        ray_t* elem = collection_elem(val, i, &alloc);
        if (RAY_IS_ERR(elem)) { ray_release(result); return elem; }
        ray_t* r = NULL;
        int8_t t = elem->type;
        if (t < 0 || t == RAY_TABLE || t == RAY_DICT) {
            int hit = in_list_set_has(s, elem);
            if (alloc) ray_release(elem);
            if (hit < 0) { ray_release(result); return ray_error("oom", NULL); }
            if (!boxed) { out[i] = hit; continue; }
            r = make_bool(hit);
        } else {
            if (t == RAY_LIST || (ray_is_vector_type(t) && t != RAY_STR))
                r = ray_len(elem) ? in_list_rows_shared(elem, vec, s) : ray_vec_new(RAY_BOOL, 0);
            else
                r = in_row(elem, vec);
            if (alloc) ray_release(elem);
        }
        if (!r || RAY_IS_ERR(r)) { ray_release(result); return r ? r : ray_error("oom", NULL); }
        if (!boxed) {
            if (r->type == -RAY_BOOL) { out[i] = r->b8; ray_release(r); continue; }
            ray_t* lst = ray_list_new(vlen);
            for (int64_t k = 0; k < i && lst && !RAY_IS_ERR(lst); k++) {
                ray_t* b = make_bool(out[k]);
                lst = ray_list_append_take(lst, b);
                ray_release(b);
            }
            ray_release(result);
            result = lst;
            boxed = true;
            if (!result || RAY_IS_ERR(result)) { ray_release(r); return result ? result : ray_error("oom", NULL); }
        }
        result = ray_list_append_take(result, r);
        ray_release(r);
        if (!result || RAY_IS_ERR(result)) return result ? result : ray_error("oom", NULL);
    }
    return result;
}

/* ── A TIMESPAN against a TIME or a TIMESTAMP (#1319) ──────────────────
 * atom_eq meets these as durations (span_eval): a TIME's milliseconds as
 * nanoseconds, a TIMESTAMP by its time of day, a null equal to any null of
 * the pair.  The typed routes of in, except, sect and union compare raw
 * cells, so such a pair compares the point side recast once into
 * nanoseconds, the ordinary TIMESPAN path; the answer's cells are still read
 * from the operands.  A number already meets a TIMESPAN as a count there,
 * and a DATE never meets one. */
static inline bool span_point_pair(int8_t a, int8_t b) {
    if (RAY_LIKELY(a == b)) return false;
    if (a < 0) a = (int8_t)-a;
    if (b < 0) b = (int8_t)-b;
    if (a == RAY_TIMESPAN) return b == RAY_TIME || b == RAY_TIMESTAMP;
    return b == RAY_TIMESPAN && (a == RAY_TIME || a == RAY_TIMESTAMP);
}

#define SPAN_DAY_NS INT64_C(86400000000000)

typedef struct {
    const void* src;
    int64_t*    out;
    int8_t      type;
} span_keys_ctx_t;

static void span_keys_fn(void* vctx, uint32_t wid, int64_t lo, int64_t hi) {
    (void)wid;
    span_keys_ctx_t* c = vctx;
    int64_t* o = c->out;
    if (c->type == RAY_TIME) {
        const int32_t* s = c->src;
        for (int64_t i = lo; i < hi; i++)
            o[i] = s[i] == NULL_I32 ? NULL_I64 : (int64_t)s[i] * INT64_C(1000000);
    } else if (c->type == RAY_TIMESTAMP) {
        const int64_t* s = c->src;
        for (int64_t i = lo; i < hi; i++) {
            int64_t v = s[i] % SPAN_DAY_NS;
            o[i] = s[i] == NULL_I64 ? NULL_I64 : v < 0 ? v + SPAN_DAY_NS : v;
        }
    } else {
        memcpy(o + lo, (const int64_t*)c->src + lo, (size_t)(hi - lo) * sizeof(int64_t));
    }
}

/* x (a TIME, TIMESTAMP or TIMESPAN vector or atom) as a TIMESPAN vector of
 * the nanoseconds atom_eq compares it by. */
static ray_t* span_keys(ray_t* x) {
    bool atom = ray_is_atom(x);
    int8_t t = atom ? (int8_t)-x->type : x->type;
    int64_t n = atom ? 1 : x->len;
    ray_t* r = ray_vec_new(RAY_TIMESPAN, n);
    if (!r || RAY_IS_ERR(r)) return r ? r : ray_error("oom", NULL);
    r->len = n;
    span_keys_ctx_t c = { .src = atom ? (t == RAY_TIME ? (const void*)&x->i32 : (const void*)&x->i64)
                                      : ray_data(x),
                          .out = ray_data(r), .type = t };
    ray_pool_t* pool = ray_pool_get();
    if (!atom && ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD))
        ray_pool_dispatch(pool, span_keys_fn, &c, n);
    else
        span_keys_fn(&c, 0, 0, n);
    if (atom ? RAY_ATOM_IS_NULL(x) : ray_vec_may_have_nulls(x))
        r->attrs |= RAY_ATTR_HAS_NULLS;
    return r;
}

/* The keys of a span_point_pair: *pa / *pb, the pair's operands on entry,
 * with the point side replaced by its span_keys.  Returns that new vector
 * (the caller releases it), or an error. */
static ray_t* span_pair_keys(ray_t** pa, ray_t** pb) {
    bool left = (*pa)->type != RAY_TIMESPAN && (*pa)->type != -RAY_TIMESPAN;
    ray_t** p = left ? pa : pb;
    ray_t* k = span_keys(*p);
    if (k && !RAY_IS_ERR(k)) *p = k;
    return k;
}

/* (in val vec) for a span_point_pair of a vector val and a vector or atom
 * vec: the TIMESPAN membership of their keys. */
static __attribute__((noinline, cold)) ray_t* in_span_pair(ray_t* val, ray_t* vec) {
    ray_t* kv = val;
    ray_t* ks = vec;
    ray_t* k = span_pair_keys(&kv, &ks);
    if (RAY_IS_ERR(k)) return k;
    ray_t* one = NULL;
    if (ray_is_atom(ks)) {
        /* a TIMESPAN atom set: a vector of one, so the typed routes answer */
        one = span_keys(ks);
        if (RAY_IS_ERR(one)) { ray_release(k); return one; }
        ks = one;
    }
    ray_t* r = ray_in_fn(kv, ks);
    ray_release(k);
    if (one) ray_release(one);
    return r;
}

/* (in val vec) for a DATE, TIME or TIMESTAMP val against an atom or vector
 * vec of another of those types: val re-expressed in vec's type, where a
 * cell no value of that type holds is in no set. */
static __attribute__((noinline, cold)) ray_t* in_temporal_pair(ray_t* val, ray_t* vec) {
    int8_t to = ray_is_atom(vec) ? (int8_t)-vec->type : vec->type;
    if (ray_is_atom(val)) {
        ray_t* a = temporal_atom_as(val, to);
        if (!a) return make_bool(0);
        if (RAY_IS_ERR(a)) return a;
        ray_t* r = ray_in_fn(a, vec);
        ray_release(a);
        return r;
    }
    bool lost = false;
    ray_t* k = temporal_vec_as(val, to, &lost);
    if (RAY_IS_ERR(k)) return k;
    ray_t* r = ray_in_fn(k, vec);
    ray_release(k);
    if (lost && r && !RAY_IS_ERR(r) && r->type == RAY_BOOL) {
        bool* out = (bool*)ray_data(r);
        for (int64_t i = 0; i < r->len; i++)
            if (temporal_cell_lost(val, i, to)) out[i] = false;
    }
    return r;
}

/* `in` maps a list's cells through here again: a shared list's answer
 * against one set is kept for the outermost call and reused (#1627). */
static ray_t* in_fn_c(ray_t* val, ray_t* vec);
static _Thread_local ray_walk_memo_t g_in_memo;
static ray_t* in_fn_run(void* p) {
    in_rows_ctx_t* c = p;
    return in_fn_c(c->val, c->vec);
}
ray_t* ray_in_fn(ray_t* val, ray_t* vec) {
    if (RAY_LIKELY(!val || RAY_IS_ERR(val) || val->type != RAY_LIST || !ray_wm_reused(val)))
        return in_fn_c(val, vec);
    in_rows_ctx_t c = { val, vec, NULL };
    return ray_wm_result(&g_in_memo, val, vec, 0, in_fn_run, &c);
}
static ray_t* in_fn_c(ray_t* val, ray_t* vec) {
    if (ray_is_lazy(val)) val = ray_lazy_materialize(val);
    if (ray_is_lazy(vec)) vec = ray_lazy_materialize(vec);
    /* A list's cells go through here again: one frame per level of
     * nesting, and a value can be nested arbitrarily deep (#1591). */
    if (val && !RAY_IS_ERR(val) && val->type == RAY_LIST && RAY_UNLIKELY(ray_stack_short()))
        return ray_error("limit", "in: value nested too deep for this thread's stack");
    /* Parted columns store segment pointers where vector paths expect flat
     * cells.  Flatten both operands before membership; distinct uses the same
     * helper, while except/sect still reject parted input. */
    ray_t* flat_val = NULL;
    ray_t* flat_vec = NULL;
    if (val && RAY_IS_PARTED(val->type)) {
        flat_val = parted_to_flat_vec(val);
        if (!flat_val || RAY_IS_ERR(flat_val)) return flat_val ? flat_val : ray_error("oom", NULL);
        val = flat_val;
    }
    if (vec && RAY_IS_PARTED(vec->type)) {
        flat_vec = parted_to_flat_vec(vec);
        if (!flat_vec || RAY_IS_ERR(flat_vec)) {
            if (flat_val) ray_release(flat_val);
            return flat_vec ? flat_vec : ray_error("oom", NULL);
        }
        vec = flat_vec;
    }
    if (flat_val || flat_vec) {
        ray_t* r = ray_in_fn(val, vec);
        if (flat_val) ray_release(flat_val);
        if (flat_vec) ray_release(flat_vec);
        return r;
    }
    if (RAY_UNLIKELY(temporal_cross(ray_is_atom(val) ? (int8_t)-val->type : val->type,
                                    ray_is_atom(vec) ? (int8_t)-vec->type : vec->type)))
        return in_temporal_pair(val, vec);
    /* A string column's cell, bound for one row of a query, is one value:
     * the string-in-string arm below is for a lone string literal.  So is
     * the view of a STR column's element that map hands its function
     * (RAY_ATTR_STR_COLCELL alone, #2031) against a string cell, which
     * stands for its column: outside a query that element is one string
     * of the column searched in the whole column. */
    if (val->type == -RAY_STR &&
        ((val->attrs & RAY_ATTR_STR_CELL) ||
         ((val->attrs & RAY_ATTR_STR_COLCELL) && vec->type == -RAY_STR && (vec->attrs & RAY_ATTR_STR_CELL))) &&
        (ray_is_atom(vec) || vec->type == RAY_LIST))
        return in_row(val, vec);
    /* STR in STR: for each char of val, check membership in vec string */
    if (ray_is_atom(val) && (-val->type) == RAY_STR && ray_is_atom(vec) && (-vec->type) == RAY_STR) {
        const char* vp = ray_str_ptr(val);
        size_t vlen = ray_str_len(val);
        const char* sp = ray_str_ptr(vec);
        size_t slen = ray_str_len(vec);
        ray_t* result = ray_vec_new(RAY_BOOL, (int64_t)vlen);
        if (RAY_IS_ERR(result)) return result;
        result->len = (int64_t)vlen;
        bool* out = (bool*)ray_data(result);
        for (size_t i = 0; i < vlen; i++) {
            out[i] = false;
            for (size_t j = 0; j < slen; j++) {
                if (vp[i] == sp[j]) { out[i] = true; break; }
            }
        }
        return result;
    }
    /* Scalar in scalar: equality check */
    if (ray_is_atom(val) && ray_is_atom(vec))
        return make_bool(atom_eq(val, vec) ? 1 : 0);
    /* STR in LIST: the string is one scalar needle, as for SYM in LIST. */
    if (val->type == -RAY_STR && vec->type == RAY_LIST)
        return in_row(val, vec);
    /* Vector val: map in over each element */
    if (is_collection(val) && !ray_is_atom(val)) {
        int64_t vlen = ray_len(val);
        if (vlen == 0) {
            /* No needles: an empty B8, the shape every other left operand
             * answers — `where` over it must not raise (#785). */
            return ray_vec_new(RAY_BOOL, 0);
        }
        if (RAY_UNLIKELY(span_point_pair(val->type, vec->type)) && ray_is_vec(val) &&
            (ray_is_vec(vec) || ray_is_atom(vec)))
            return in_span_pair(val, vec);
        /* A string vector against a string atom or a list: its rows can only
         * equal the set's string elements, so the set is the string vector
         * of those and the hash-set path below answers — one probe per row
         * instead of a boxed cell and a scan of the set per row. */
        if (val->type == RAY_STR && (vec->type == -RAY_STR || vec->type == RAY_LIST)) {
            ray_t* sv;
            if (vec->type == -RAY_STR) {
                sv = ray_vec_new(RAY_STR, 1);
                if (sv && !RAY_IS_ERR(sv))
                    sv = ray_str_vec_append_take(sv, ray_str_ptr(vec), ray_str_len(vec));
            } else {
                ray_t** el = (ray_t**)ray_data(vec);
                sv = ray_vec_new(RAY_STR, ray_len(vec));
                /* A set needs each string once: a cell holding a string
                 * already copied is skipped, not copied again (#1648). */
                ray_dup_copy_t seen;
                ray_dup_copy_begin(&seen);
                for (int64_t j = 0; j < ray_len(vec) && sv && !RAY_IS_ERR(sv); j++)
                    if (el[j] && el[j]->type == -RAY_STR && !ray_dup_copy_seen(&seen, el[j], ray_str_len(el[j])))
                        sv = ray_str_vec_append_take(sv, ray_str_ptr(el[j]), ray_str_len(el[j]));
                ray_dup_copy_end(&seen);
            }
            if (!sv || RAY_IS_ERR(sv)) return sv ? sv : ray_error("oom", NULL);
            ray_t* r = ray_in_fn(val, sv);
            ray_release(sv);
            return r;
        }
        /* A guid vector against one guid: a set of one key. */
        if (val->type == RAY_GUID && vec->type == -RAY_GUID) {
            static const uint8_t null_guid[16] = {0};
            return in_guid(val, vec->obj ? (const uint8_t*)ray_data(vec->obj)
                                         : null_guid, 1);
        }
        /* Hash-based fast path: both sides are typed vecs of compatible
         * shape and the result is a row-aligned bool vec.  Build a
         * hashset over `vec` once, probe per element of `val`.  Was
         * O(len(val)×len(vec)); now O(len(val)+len(vec)). */
        if (ray_is_vec(val) && ray_is_vec(vec)) {
            /* Attached hash index on the set: one probe per needle, nothing
             * built per call.  Null needles miss (the index is consulted on
             * null-free sets only), matching the hashset path below. */
            if (ray_index_has(vec)) {
                ray_idx_consults[IDX_SITE_IN]++;
                int64_t* pos = (int64_t*)ray_calloc_raw((size_t)vlen * sizeof(int64_t));
                if (!pos) return ray_error("oom", NULL);
                bool miss = false;
                if (ray_index_find_vec(vec, val, pos, &miss)) {
                    ray_idx_hits[IDX_SITE_IN]++;
                    ray_idx_note_use(vec);
                    ray_t* result = ray_vec_new(RAY_BOOL, vlen);
                    if (RAY_IS_ERR(result)) { ray_free_raw(pos); return result; }
                    result->len = vlen;
                    bool* out = (bool*)ray_data(result);
                    for (int64_t i = 0; i < vlen; i++) out[i] = pos[i] != NULL_I64;
                    ray_free_raw(pos);
                    return result;
                }
                ray_free_raw(pos);
            }
            /* Guid cells: in_guid's typed table, their only route.  The
             * kernel below declines guids, and the hashset dispatched on
             * type for every row: ~10 ns a row against ~1 for an I64
             * column. */
            if (val->type == RAY_GUID && vec->type == RAY_GUID)
                return in_guid(val, (const uint8_t*)ray_data(vec), vec->len);
            /* Typed kernel first: verdict-LUT for SYM, SIMD small-set for
             * ints, pool-parallel — the same engine the fused WHERE path
             * uses.  Gated off null-bearing operands: this hashset path
             * matches null ∈ {…null…} as TRUE (null equals null), while
             * the WHERE kernel uses null-matches-nothing semantics — the
             * two must not be conflated.  NULL result = unsupported shape
             * (STR etc.): fall through to the hashset probe below. */
            /* Admission check, so it uses the EXACT ray_vec_has_nulls rather
             * than the conservative row-kernel gate.  ray_vec_may_have_nulls
             * returns true unconditionally for SYM and STR — their null is a
             * payload value, not an attribute bit — so gating this on it made
             * the branch unreachable for every text column, including the SYM
             * verdict-LUT the kernel carries specifically for them.  Every
             * `in` over a symbol column fell through to the generic per-row
             * hashset probe: ~4.8 ms against ~40 us for the equivalent `==`
             * on a 351k-row column (#593).  vec.h says as much where it
             * defines the two — "paths requiring null-free data use has_nulls
             * below".  The exact check costs one pass and is not on a per-row
             * path.
             *
             * Only BOTH sides null-bearing must fall through.  The kernel's
             * null-matches-nothing and this path's null-equals-null disagree
             * on exactly one question — does a null row match a null set
             * element — and that needs a null on each side.  A null row
             * against a null-free set, or a null set element against a
             * null-free column, is false under both.  Requiring both sides
             * null-free sent any nullable column to the hashset: one null
             * row cost ~25x.  The set is tested first: it is usually the
             * small side, and a null-free set skips the column scan. */
            /* The kernel reads a string set against a SYM vector as the
             * symbols it spells; that is `in`'s reading (ray_in_eval_fn),
             * while the collection operations built on this function
             * compare a symbol with a string as different values outside
             * a query. */
            bool sym_text = val->type == RAY_SYM && vec->type == RAY_STR &&
                            !ray_env_query_scope_above(0);
            if (!sym_text && !(ray_vec_has_nulls(vec) && ray_vec_has_nulls(val))) {
                ray_t* fast = ray_in_vec_exec(val, vec, false);
                if (fast) return fast;
            }
            ray_t* result = ray_vec_new(RAY_BOOL, vlen);
            if (RAY_IS_ERR(result)) return result;
            result->len = vlen;
            bool* out = (bool*)ray_data(result);
            /* Fewer needles than set rows: hash the needles and scan the
             * set once instead of hashing the whole set per call. */
            if (find_needle_side_ok(vec, val)) {
                int r = find_hash_needles(vec, val, NULL, out, NULL);
                if (r == FHN_DONE) return result;
                if (r == FHN_CANCEL) {
                    ray_release(result);
                    return ray_error("cancel", "interrupted");
                }
            }
            hashset_t hs;
            if (!hashset_init(&hs, vec, vec->len)) {
                ray_release(result);
                return ray_error("oom", NULL);
            }
            bool go = hashset_insert_rows(&hs, vec->len);
            int8_t val_type = val->type;
            void*  val_data = ray_data(val);
            for (int64_t b = 0; go && b < vlen; b += RAY_CANCEL_ROWS) {
                if (ray_cancel_poll()) { go = false; break; }
                int64_t e = vlen - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : vlen;
                for (int64_t i = b; i < e; i++)
                    out[i] = hashset_find_xrow(&hs, val, i, val_type, val_data) != HS_EMPTY;
            }
            hashset_destroy(&hs);
            if (!go) { ray_release(result); return ray_error("cancel", "interrupted"); }
            return result;
        }
        /* A list set: hash its cells once and probe per leaf (#1314). */
        if (vec->type == RAY_LIST && vlen * vec->len >= LIST_SET_MIN_PAIRS) {
            list_set_t s;
            if (!list_set_of(&s, vec, ray_key_spans(vec) | in_probe_spans(val)))
                return ray_error("oom", NULL);
            ray_t* r = in_list_rows_shared(val, vec, &s);
            list_set_destroy(&s);
            return r;
        }
        /* One verdict per element: a bool vector while every answer is a
         * bool, a list from the first answer that is not (a nested element
         * answers a vector).  The verdicts so far are boxed into the list
         * and collection carries on there. */
        ray_t* result = ray_vec_new(RAY_BOOL, vlen);
        if (!result || RAY_IS_ERR(result)) return result ? result : ray_error("oom", NULL);
        result->len = vlen;
        int64_t i = 0;
        for (; i < vlen; i++) {
            int alloc = 0;
            ray_t* elem = collection_elem(val, i, &alloc);
            if (RAY_IS_ERR(elem)) { ray_release(result); return elem; }
            ray_t* r = in_row(elem, vec);
            if (alloc) ray_release(elem);
            if (RAY_IS_ERR(r)) { ray_release(result); return r; }
            if (!(ray_is_atom(r) && r->type == -RAY_BOOL)) {
                bool* out = (bool*)ray_data(result);
                ray_t* lst = ray_list_new(vlen);
                for (int64_t k = 0; k < i && lst && !RAY_IS_ERR(lst); k++) {
                    ray_t* b = make_bool(out[k]);
                    lst = ray_list_append_take(lst, b);
                    ray_release(b);
                }
                ray_release(result);
                if (lst && !RAY_IS_ERR(lst)) lst = ray_list_append_take(lst, r);
                ray_release(r);
                if (!lst || RAY_IS_ERR(lst)) return lst ? lst : ray_error("oom", NULL);
                result = lst;
                i++;
                break;
            }
            ((bool*)ray_data(result))[i] = r->b8;
            ray_release(r);
        }
        if (result->type == RAY_BOOL) return result;
        for (; i < vlen; i++) {
            int alloc = 0;
            ray_t* elem = collection_elem(val, i, &alloc);
            if (RAY_IS_ERR(elem)) { ray_release(result); return elem; }
            ray_t* r = in_row(elem, vec);
            if (alloc) ray_release(elem);
            if (RAY_IS_ERR(r)) { ray_release(result); return r; }
            result = ray_list_append_take(result, r);
            ray_release(r);
            if (RAY_IS_ERR(result)) return result;
        }
        return result;
    }
    /* Typed vector: search without boxing */
    if (ray_is_vec(vec) && ray_is_atom(val)) {
        /* A guid in a guid vector: compare the cells' bytes in place, a
         * null guid matching a zero cell, flagged or not (GUID membership
         * above). */
        if (val->type == -RAY_GUID && vec->type == RAY_GUID) {
            static const uint8_t null_guid[16] = {0};
            const uint8_t* key = val->obj ? (const uint8_t*)ray_data(val->obj) : null_guid;
            const uint8_t* cells = (const uint8_t*)ray_data(vec);
            for (int64_t i = 0; i < vec->len; i++)
                if (memcmp(cells + i * 16, key, 16) == 0) return make_bool(1);
            return make_bool(0);
        }
        /* The index, the integer kernels or the typed scan, as find
         * (find_atom_fast); the index itself declines a TIMESPAN against a
         * TIME or a TIMESTAMP. */
        int64_t pos;
        if (find_atom_fast(vec, val, false, IDX_SITE_IN, &pos))
            return make_bool(pos != NULL_I64);
        int64_t len = vec->len;
        bool has_nulls = ray_vec_may_have_nulls(vec);
        bool val_null = RAY_ATOM_IS_NULL(val);
        if (has_nulls) {
            for (int64_t i = 0; i < len; i++) {
                /* Only a null row can match a null needle, and only a null
                 * of its class (atom_eq): the untyped null or a symbol null
                 * is not 0Nl.  A non-null needle skips the null rows. */
                if (ray_vec_is_null(vec, i) != val_null) continue;
                int alloc = 0;
                ray_t* elem = collection_elem(vec, i, &alloc);
                if (alloc && (!elem || RAY_IS_ERR(elem))) { ray_error_free(elem); return ray_error("oom", NULL); }   /* boxed here, owned here: never compared (#1854) */
                int eq = atom_eq(val, elem);
                if (alloc) ray_release(elem);
                if (eq) return make_bool(1);
            }
        } else {
            if (val_null) return make_bool(0); /* no nulls in vec, null val → no match */
            for (int64_t i = 0; i < len; i++) {
                int alloc = 0;
                ray_t* elem = collection_elem(vec, i, &alloc);
                if (alloc && (!elem || RAY_IS_ERR(elem))) { ray_error_free(elem); return ray_error("oom", NULL); }   /* boxed here, owned here: never compared (#1854) */
                int eq = atom_eq(val, elem);
                if (alloc) ray_release(elem);
                if (eq) return make_bool(1);
            }
        }
        return make_bool(0);
    }
    ray_t* _bx = NULL;
    vec = unbox_vec_arg(vec, &_bx);
    if (RAY_IS_ERR(vec)) return vec;
    if (!is_list(vec)) { if (_bx) ray_release(_bx); return ray_error("type", "in: vec arg must be a list, got %s", ray_type_name(vec->type)); }
    int64_t len = ray_len(vec);
    ray_t** elems = (ray_t**)ray_data(vec);
    for (int64_t i = 0; i < len; i++) {
        if (in_atom_eq(val, elems[i])) { if (_bx) ray_release(_bx); return make_bool(1); }
    }
    if (_bx) ray_release(_bx);
    return make_bool(0);
}

/* Interpreter membership inside queries follows the plan's null-row rule.
 * Keep ray_in_fn itself context-free: collection operations and the GUID
 * plan fallback call it directly and apply their own semantics. */
/* `not-in` negates `in`'s answer, which shares its parts when the probe
 * does: a shared part is negated once per call (#1627). */
static ray_t* membership_not_c(ray_t* r);
static _Thread_local ray_walk_memo_t g_mnot_memo;
static ray_t* membership_not_run(void* p) { return membership_not_c((ray_t*)p); }
static ray_t* membership_not(ray_t* r) {
    if (RAY_UNLIKELY(ray_wm_reused(r)))
        return ray_wm_result(&g_mnot_memo, r, NULL, 0, membership_not_run, r);
    return membership_not_c(r);
}
static ray_t* membership_not_c(ray_t* r) {
    if (r->type != RAY_LIST) return ray_not_fn(r);
    ray_t* out = ray_list_new(r->len);
    if (!out || RAY_IS_ERR(out)) return out;
    for (int64_t i = 0; i < r->len; i++) {
        ray_t* item = membership_not(((ray_t**)ray_data(r))[i]);
        if (!item || RAY_IS_ERR(item)) { ray_release(out); return item; }
        out = ray_list_append_take(out, item);
        ray_release(item);
        if (!out || RAY_IS_ERR(out)) return out;
    }
    return out;
}

/* A set a string can be a member of: a string vector or atom, or a list,
 * whatever its other cells hold. */
static bool in_set_of_strings(ray_t* vec) {
    return vec->type == RAY_STR || vec->type == -RAY_STR || vec->type == RAY_LIST;
}

/* A string set against a SYM subject reads as the symbols it spells,
 * "" as the null symbol (#1493, #1543): the kernel answers a string
 * vector or atom, and a computed list holding strings as the string
 * vector of its texts.  A SYM atom subject answers one bool.  The same
 * reading in a query and outside one: a bare `in` / `not-in` answers
 * what the query does.  NULL for any other pair. */
static ray_t* membership_sym_text(ray_t* val, ray_t* vec, bool negate) {
    if (val->type != RAY_SYM && val->type != -RAY_SYM) return NULL;
    ray_t* sv = vec->type == RAY_LIST ? ray_in_sym_list_as_str(vec) : NULL;
    if (sv && RAY_IS_ERR(sv)) return sv;
    ray_t* set = sv ? sv : vec;
    ray_t* fast = (set->type == RAY_STR || set->type == -RAY_STR)
                ? ray_in_vec_exec(val, set, negate) : NULL;
    if (sv) ray_release(sv);
    if (fast && !RAY_IS_ERR(fast) && ray_is_atom(val)) {
        bool b = fast->len > 0 && ((uint8_t*)ray_data(fast))[0];
        ray_release(fast);
        return make_bool(b);
    }
    return fast;
}

static ray_t* eval_membership(ray_t* val, ray_t* vec, bool negate) {
    bool query = ray_env_query_scope_above(0);
    if (query && (RAY_IS_PARTED(val->type) || val->type == RAY_MAPCOMMON)) {
        ray_t* flat = val->type == RAY_MAPCOMMON ? materialize_mapcommon(val)
                                                : parted_to_flat_vec(val);
        if (!flat || RAY_IS_ERR(flat)) return flat ? flat : ray_error("oom", NULL);
        ray_t* r = eval_membership(flat, vec, negate);
        ray_release(flat);
        return r;
    }
    if (query && (RAY_IS_PARTED(vec->type) || vec->type == RAY_MAPCOMMON)) {
        ray_t* flat = vec->type == RAY_MAPCOMMON ? materialize_mapcommon(vec)
                                                : parted_to_flat_vec(vec);
        if (!flat || RAY_IS_ERR(flat)) return flat ? flat : ray_error("oom", NULL);
        ray_t* r = eval_membership(val, flat, negate);
        ray_release(flat);
        return r;
    }
    ray_t* st = membership_sym_text(val, vec, negate);
    if (st) return st;
    /* The typed kernel already excludes null rows and parallelizes both
     * membership and negation. LIST probes need the general comparator. */
    if (query && ray_is_vec(val) && (ray_is_vec(vec) || ray_is_atom(vec))) {
        ray_t* fast = ray_in_vec_exec(val, vec, negate);
        if (fast) return fast;
    }
    if (query && !ray_is_atom(val) && ray_len(val) == 0)
        return ray_vec_new(RAY_BOOL, 0);
    ray_t* r = ray_in_fn(val, vec);
    if (!r || RAY_IS_ERR(r)) return r;
    /* A null row is in no set and not-in none.  A string's "" is a value,
     * answered as the bare `in` and == answer it, when it is a string
     * column's cell or meets strings or a list; against another column it
     * is that column's null, as ' is a SYM one's.  A LIST holds its cells
     * as values: a null atom subject against a LIST, and a null cell of a
     * LIST subject, answer membership, as the bare `in` does. */
    if (query && ray_is_atom(val) && RAY_ATOM_IS_NULL(val) && vec->type != RAY_LIST &&
        !(val->type == -RAY_STR && ((val->attrs & (RAY_ATTR_STR_CELL | RAY_ATTR_STR_COLCELL)) ||
                                    in_set_of_strings(vec)))) {
        ray_release(r);
        return make_bool(0);
    }
    if (r->type == RAY_BOOL) {
        uint8_t* out = (uint8_t*)ray_data(r);
        bool mask = query && !ray_is_atom(val) && val->type != RAY_STR && val->type != RAY_LIST;
        for (int64_t i = 0; i < r->len; i++) {
            if (negate) out[i] = (uint8_t)!out[i];
            if (mask) {
                static const uint8_t zero_guid[16] = {0};
                bool is_null = val->type == RAY_GUID
                    ? memcmp((const uint8_t*)ray_data(val) + i * 16, zero_guid, 16) == 0
                    : ray_vec_is_null(val, i);
                if (is_null) out[i] = 0;
            }
        }
        return r;
    }
    if (negate) {
        ray_t* out = membership_not(r);
        ray_release(r);
        return out;
    }
    return r;
}

ray_t* ray_in_eval_fn(ray_t* val, ray_t* vec) {
    if (!ray_env_query_scope_above(0)) {
        ray_t* st = membership_sym_text(val, vec, false);
        return st ? st : ray_in_fn(val, vec);
    }
    return eval_membership(val, vec, false);
}

ray_t* ray_not_in_fn(ray_t* val, ray_t* vec) {
    return eval_membership(val, vec, true);
}

/* Helper: convert a boxed list result back to a typed vector if the original was typed */
ray_t* list_to_typed_vec(ray_t* list, int8_t orig_vec_type) {
    if (!list || RAY_IS_ERR(list) || list->type != RAY_LIST) return list;
    int64_t count = list->len;
    /* For SYM and STR types, only convert when empty (to get [] instead of ()) */
    if (orig_vec_type == RAY_SYM || orig_vec_type == RAY_STR) {
        if (count == 0) {
            ray_release(list);
            return ray_vec_new(orig_vec_type, 0);
        }
        return list; /* Keep as boxed list for non-empty SYM/STR */
    }
    ray_t* vec = ray_vec_new(orig_vec_type, count);
    if (RAY_IS_ERR(vec)) return vec;
    vec->len = count;
    ray_t** elems = (ray_t**)ray_data(list);
    for (int64_t i = 0; i < count; i++)
        store_typed_elem(vec, i, elems[i]);
    /* Release the list (ray_release_owned_refs handles child elements) */
    ray_release(list);
    return vec;
}

/* (vec_elem_in helper removed — replaced by hashset-based lookups in
 * except/union/sect/in/distinct.) */

/* (except vec1 vec2) — elements in vec1 not in vec2 */
ray_t* ray_except_fn(ray_t* vec1, ray_t* vec2) {
    if (ray_is_lazy(vec1)) vec1 = ray_lazy_materialize(vec1);
    if (ray_is_lazy(vec2)) vec2 = ray_lazy_materialize(vec2);

    /* Typed vector path: hash-based.  Was O(len1×len2); now O(len1+len2). */
    if (ray_is_vec(vec1) && (ray_is_vec(vec2) || ray_is_atom(vec2))) {
        int64_t len1 = vec1->len;
        int64_t idx_stack[256];
        int64_t* idx = (len1 <= 256) ? idx_stack : (int64_t*)ray_alloc_raw((size_t)len1 * sizeof(int64_t));
        if (!idx) return ray_error("oom", NULL);
        int64_t count = 0;
        if (ray_is_atom(vec2)) {
            /* Scalar: filter out matching elements (single compare per row). */
            for (int64_t i = 0; i < len1; i++) {
                int alloc = 0;
                ray_t* elem = collection_elem(vec1, i, &alloc);
                if (alloc && (!elem || RAY_IS_ERR(elem))) {   /* never compared (#1854) */
                    ray_error_free(elem);                     /* boxed here, owned here */
                    if (idx != idx_stack) ray_free_raw(idx);
                    return ray_error("oom", NULL);
                }
                int eq = atom_eq(elem, vec2);
                if (alloc) ray_release(elem);
                if (!eq) idx[count++] = i;
            }
        } else {
            /* k1, k2: the cells compared (span_pair_keys), vec1's kept */
            ray_t* k1 = vec1;
            ray_t* k2 = vec2;
            ray_t* keys = NULL;
            if (RAY_UNLIKELY(span_point_pair(vec1->type, vec2->type))) {
                keys = span_pair_keys(&k1, &k2);
                if (RAY_IS_ERR(keys)) {
                    if (idx != idx_stack) ray_free_raw(idx);
                    return keys;
                }
            }
            hashset_t hs;
            if (!hashset_init(&hs, k2, k2->len)) {
                if (keys) ray_release(keys);
                if (idx != idx_stack) ray_free_raw(idx);
                return ray_error("oom", NULL);
            }
            bool go = hashset_insert_rows(&hs, k2->len);
            int8_t v1_type = k1->type;
            void*  v1_data = ray_data(k1);
            for (int64_t b = 0; go && b < len1; b += RAY_CANCEL_ROWS) {
                if (ray_cancel_poll()) { go = false; break; }
                int64_t e = len1 - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : len1;
                for (int64_t i = b; i < e; i++)
                    if (hashset_find_xrow(&hs, k1, i, v1_type, v1_data) == HS_EMPTY)
                        idx[count++] = i;
            }
            hashset_destroy(&hs);
            if (keys) ray_release(keys);
            if (!go) {
                if (idx != idx_stack) ray_free_raw(idx);
                return ray_error("cancel", "interrupted");
            }
        }
        ray_t* result = gather_by_idx(vec1, idx, count);
        if (idx != idx_stack) ray_free_raw(idx);
        return result;
    }

    /* Boxed list fallback */
    int8_t orig_type = ray_is_vec(vec1) ? vec1->type : -1;
    ray_t *_bx1 = NULL, *_bx2 = NULL;
    vec1 = unbox_vec_arg(vec1, &_bx1);
    if (RAY_IS_ERR(vec1)) return vec1;
    vec2 = unbox_vec_arg(vec2, &_bx2);
    if (RAY_IS_ERR(vec2)) { if (_bx1) ray_release(_bx1); return vec2; }
    if (!is_list(vec1)) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("type", "except: first arg must be a list, got %s", ray_type_name(vec1->type)); }
    int64_t len1 = ray_len(vec1);
    ray_t** e1 = (ray_t**)ray_data(vec1);

    ray_t* result = ray_alloc(len1 * sizeof(ray_t*));
    if (!result) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    ray_t** out = (ray_t**)ray_data(result);
    int64_t count = 0;

    if (ray_is_atom(vec2)) {
        for (int64_t i = 0; i < len1; i++) {
            if (!atom_eq(e1[i], vec2)) { ray_retain(e1[i]); out[count++] = e1[i]; }
        }
    } else if (vec2->type == RAY_LIST && len1 * vec2->len >= LIST_SET_MIN_PAIRS) {
        list_set_t s;
        if (!list_set_of(&s, vec2, ray_key_spans(vec1) | ray_key_spans(vec2))) {
            result->len = 0;
            ray_release(result);
            if (_bx1) ray_release(_bx1);
            if (_bx2) ray_release(_bx2);
            return ray_error("oom", NULL);
        }
        for (int64_t i = 0; i < len1; i++)
            if (!list_set_has(&s, e1[i], ray_key_hash(e1[i], s.spans), true)) {
                ray_retain(e1[i]);
                out[count++] = e1[i];
            }
        list_set_destroy(&s);
    } else {
        int64_t len2 = ray_len(vec2);
        ray_t** e2 = (ray_t**)ray_data(vec2);
        for (int64_t i = 0; i < len1; i++) {
            int found = 0;
            for (int64_t j = 0; j < len2; j++) {
                if (atom_eq(e1[i], e2[j])) { found = 1; break; }
            }
            if (!found) { ray_retain(e1[i]); out[count++] = e1[i]; }
        }
    }
    result->len = count;
    if (_bx1) ray_release(_bx1);
    if (_bx2) ray_release(_bx2);
    if (orig_type >= 0 && count == 0) { ray_release(result); return ray_vec_new(orig_type, 0); }
    return result;
}

/* (union vec1 vec2) — a set: the distinct elements of vec1, then those of vec2 that
 * vec1 lacks, each once, in order of first appearance. */
ray_t* ray_union_fn(ray_t* vec1, ray_t* vec2) {
    if (ray_is_lazy(vec1)) vec1 = ray_lazy_materialize(vec1);
    if (ray_is_lazy(vec2)) vec2 = ray_lazy_materialize(vec2);

    /* Typed vector path: hash-based.  Was O(len1×len2); now O(len1+len2). */
    if (ray_is_vec(vec1) && ray_is_vec(vec2)) {
        int64_t len2 = vec2->len;
        int64_t idx_stack[256];
        int64_t* idx = (len2 <= 256) ? idx_stack : (int64_t*)ray_alloc_raw((size_t)len2 * sizeof(int64_t));
        if (!idx) return ray_error("oom", NULL);
        /* k1, k2: the cells compared (span_pair_keys), the operands' kept */
        ray_t* k1 = vec1;
        ray_t* k2 = vec2;
        ray_t* keys = NULL;
        if (RAY_UNLIKELY(span_point_pair(vec1->type, vec2->type))) {
            keys = span_pair_keys(&k1, &k2);
            if (RAY_IS_ERR(keys)) {
                if (idx != idx_stack) ray_free_raw(idx);
                return keys;
            }
        }
        hashset_t hs;
        if (!hashset_init(&hs, k1, k1->len)) {
            if (keys) ray_release(keys);
            if (idx != idx_stack) ray_free_raw(idx);
            return ray_error("oom", NULL);
        }
        /* A union is a set: the rows of vec1 that are not an earlier row's duplicate
         * come first, in their order, then the rows of vec2 that vec1 lacks, once each.
         * idx1 is only built when vec1 holds a duplicate. */
        int64_t* idx1 = NULL;
        int64_t kept1 = 0;
        /* The rows of vec1 are told apart by their own cells.  Its keys (a span/point
         * pair) are what vec2 is compared with and can make two points of vec1 collide
         * (two timestamps a day apart have one time of day), so they only serve the
         * probes below; without keys hs is that set and the pass below builds it.
         * Two equal cells have equal keys: when no two keys collide vec1 holds no
         * duplicate, and the second set is not built. */
        hashset_t hs_own;
        hashset_t* self = &hs;
        bool own_ready = false;
        bool exact_pass = true;
        /* hs contains only k1 row indices.  Track accepted k2 rows in a
         * separate set so repeated new RHS cells are appended just once,
         * in their first-occurrence order. */
        hashset_t added;
        bool added_ready = false;
        /* each loop below runs its rows in blocks, a cancel poll before
         * each (#1747) */
        if (keys) {
            bool key_dup = false;
            for (int64_t b = 0; b < k1->len; b += RAY_CANCEL_ROWS) {
                if (ray_cancel_poll()) goto cancelled;
                int64_t e = k1->len - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : k1->len;
                for (int64_t j = b; j < e; j++)
                    if (!hashset_insert(&hs, j)) key_dup = true;
            }
            exact_pass = key_dup;
            kept1 = vec1->len;
            if (key_dup) {
                kept1 = 0;
                if (!hashset_init(&hs_own, vec1, vec1->len)) {
                    hashset_destroy(&hs);
                    ray_release(keys);
                    if (idx != idx_stack) ray_free_raw(idx);
                    return ray_error("oom", NULL);
                }
                own_ready = true;
                self = &hs_own;
            }
        }
        for (int64_t b = 0; exact_pass && b < vec1->len; b += RAY_CANCEL_ROWS) {
            if (ray_cancel_poll()) goto cancelled;
            int64_t e = vec1->len - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : vec1->len;
            for (int64_t j = b; j < e; j++) {
                if (hashset_insert(self, j)) {
                    if (idx1) idx1[kept1] = j;
                    kept1++;
                } else if (!idx1) {
                    idx1 = (int64_t*)ray_alloc_raw((size_t)vec1->len * sizeof(int64_t));
                    if (!idx1) {
                        if (own_ready) hashset_destroy(&hs_own);
                        hashset_destroy(&hs);
                        if (keys) ray_release(keys);
                        if (idx != idx_stack) ray_free_raw(idx);
                        return ray_error("oom", NULL);
                    }
                    for (int64_t r = 0; r < kept1; r++) idx1[r] = r;   /* the rows before the first duplicate are all kept */
                    /* j itself is the duplicate: not kept */
                }
            }
        }
        if (own_ready) { hashset_destroy(&hs_own); own_ready = false; }
        int8_t v2_type = k2->type;
        void*  v2_data = ray_data(k2);
        int64_t extra = 0;
        for (int64_t b = 0; b < len2; b += RAY_CANCEL_ROWS) {
            if (ray_cancel_poll()) goto cancelled;
            int64_t e = len2 - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : len2;
            for (int64_t i = b; i < e; i++) {
                if (hashset_find_xrow(&hs, k2, i, v2_type, v2_data) != HS_EMPTY)
                    continue;
                /* A RHS wholly covered by k1 needs no second table. */
                if (!added_ready) {
                    if (!hashset_init(&added, k2, len2)) {
                        hashset_destroy(&hs);
                        if (idx1) ray_free_raw(idx1);
                        if (keys) ray_release(keys);
                        if (idx != idx_stack) ray_free_raw(idx);
                        return ray_error("oom", NULL);
                    }
                    added_ready = true;
                }
                if (hashset_insert(&added, i)) idx[extra++] = i;
            }
        }
        if (added_ready) hashset_destroy(&added);
        hashset_destroy(&hs);
        if (keys) ray_release(keys);
        ray_t* part2 = gather_by_idx(vec2, idx, extra);
        if (idx != idx_stack) ray_free_raw(idx);
        if (RAY_IS_ERR(part2)) { if (idx1) ray_free_raw(idx1); return part2; }
        ray_t* part1 = vec1;
        if (idx1) {
            part1 = gather_by_idx(vec1, idx1, kept1);
            ray_free_raw(idx1);
            if (RAY_IS_ERR(part1)) { ray_release(part2); return part1; }
        }
        ray_t* result = ray_concat_fn(part1, part2);
        if (idx1) ray_release(part1);
        ray_release(part2);
        return result;
    cancelled:
        if (added_ready) hashset_destroy(&added);
        if (own_ready) hashset_destroy(&hs_own);
        hashset_destroy(&hs);
        if (idx1) ray_free_raw(idx1);
        if (keys) ray_release(keys);
        if (idx != idx_stack) ray_free_raw(idx);
        return ray_error("cancel", "interrupted");
    }

    /* Boxed list fallback */
    ray_t *_bx1 = NULL, *_bx2 = NULL;
    vec1 = unbox_vec_arg(vec1, &_bx1);
    if (RAY_IS_ERR(vec1)) return vec1;
    vec2 = unbox_vec_arg(vec2, &_bx2);
    if (RAY_IS_ERR(vec2)) { if (_bx1) ray_release(_bx1); return vec2; }
    if (!is_list(vec1) || !is_list(vec2)) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("type", "union: both args must be lists, got %s and %s", ray_type_name(vec1->type), ray_type_name(vec2->type)); }
    int64_t len1 = ray_len(vec1), len2 = ray_len(vec2);
    ray_t** e1 = (ray_t**)ray_data(vec1);
    ray_t** e2 = (ray_t**)ray_data(vec2);

    ray_t* result = ray_alloc((len1 + len2) * sizeof(ray_t*));
    if (!result) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    ray_t** out = (ray_t**)ray_data(result);
    int64_t count = 0;
    /* A union is a set: a cell of vec1, then of vec2, is added when no cell kept so
     * far equals it, so the duplicates of vec1 go too. */
    if ((len1 + len2) * (len1 + len2) >= 2 * LIST_SET_MIN_PAIRS) {
        list_set_t s;
        if (!list_set_init(&s, out, len1 + len2, ray_key_spans(vec1) | ray_key_spans(vec2))) {
            result->len = count;
            ray_release(result);
            if (_bx1) ray_release(_bx1);
            if (_bx2) ray_release(_bx2);
            return ray_error("oom", NULL);
        }
        for (int pass = 0; pass < 2; pass++) {
            ray_t** src = pass ? e2 : e1;
            int64_t n = pass ? len2 : len1;
            for (int64_t i = 0; i < n; i++) {
                uint64_t h = ray_key_hash(src[i], s.spans);
                if (list_set_has(&s, src[i], h, false)) continue;
                ray_retain(src[i]);
                out[count] = src[i];
                list_set_add(&s, count++, h);
            }
        }
        list_set_destroy(&s);
    } else {
        for (int pass = 0; pass < 2; pass++) {
            ray_t** src = pass ? e2 : e1;
            int64_t n = pass ? len2 : len1;
            for (int64_t i = 0; i < n; i++) {
                int found = 0;
                for (int64_t j = 0; j < count; j++)
                    if (atom_eq(out[j], src[i])) { found = 1; break; }
                if (!found) { ray_retain(src[i]); out[count++] = src[i]; }
            }
        }
    }
    result->len = count;
    if (_bx1) ray_release(_bx1);
    if (_bx2) ray_release(_bx2);
    return result;
}

/* (sect vec1 vec2) — intersection: elements in both */
ray_t* ray_sect_fn(ray_t* vec1, ray_t* vec2) {
    if (ray_is_lazy(vec1)) vec1 = ray_lazy_materialize(vec1);
    if (ray_is_lazy(vec2)) vec2 = ray_lazy_materialize(vec2);

    /* Typed vector path: hash-based.  Was O(len1×len2); now O(len1+len2). */
    if (ray_is_vec(vec1) && ray_is_vec(vec2)) {
        int64_t len1 = vec1->len;
        int64_t idx_stack[256];
        int64_t* idx = (len1 <= 256) ? idx_stack : (int64_t*)ray_alloc_raw((size_t)len1 * sizeof(int64_t));
        if (!idx) return ray_error("oom", NULL);
        /* k1, k2: the cells compared (span_pair_keys), vec1's kept */
        ray_t* k1 = vec1;
        ray_t* k2 = vec2;
        ray_t* keys = NULL;
        if (RAY_UNLIKELY(span_point_pair(vec1->type, vec2->type))) {
            keys = span_pair_keys(&k1, &k2);
            if (RAY_IS_ERR(keys)) {
                if (idx != idx_stack) ray_free_raw(idx);
                return keys;
            }
        }
        hashset_t hs;
        if (!hashset_init(&hs, k2, k2->len)) {
            if (keys) ray_release(keys);
            if (idx != idx_stack) ray_free_raw(idx);
            return ray_error("oom", NULL);
        }
        bool go = hashset_insert_rows(&hs, k2->len);
        int8_t v1_type = k1->type;
        void*  v1_data = ray_data(k1);
        int64_t count = 0;
        for (int64_t b = 0; go && b < len1; b += RAY_CANCEL_ROWS) {
            if (ray_cancel_poll()) { go = false; break; }
            int64_t e = len1 - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : len1;
            for (int64_t i = b; i < e; i++)
                if (hashset_find_xrow(&hs, k1, i, v1_type, v1_data) != HS_EMPTY)
                    idx[count++] = i;
        }
        hashset_destroy(&hs);
        if (keys) ray_release(keys);
        if (!go) {
            if (idx != idx_stack) ray_free_raw(idx);
            return ray_error("cancel", "interrupted");
        }
        ray_t* result = gather_by_idx(vec1, idx, count);
        if (idx != idx_stack) ray_free_raw(idx);
        return result;
    }

    /* Boxed list fallback */
    ray_t *_bx1 = NULL, *_bx2 = NULL;
    vec1 = unbox_vec_arg(vec1, &_bx1);
    if (RAY_IS_ERR(vec1)) return vec1;
    vec2 = unbox_vec_arg(vec2, &_bx2);
    if (RAY_IS_ERR(vec2)) { if (_bx1) ray_release(_bx1); return vec2; }
    if (!is_list(vec1) || !is_list(vec2)) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("type", "sect: both args must be lists, got %s and %s", ray_type_name(vec1->type), ray_type_name(vec2->type)); }
    int64_t len1 = ray_len(vec1);
    ray_t** e1 = (ray_t**)ray_data(vec1);
    ray_t** e2 = (ray_t**)ray_data(vec2);
    int64_t len2 = ray_len(vec2);

    ray_t* result = ray_alloc(len1 * sizeof(ray_t*));
    if (!result) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    ray_t** out = (ray_t**)ray_data(result);
    int64_t count = 0;
    if (len1 * len2 >= LIST_SET_MIN_PAIRS) {
        list_set_t s;
        if (!list_set_of(&s, vec2, ray_key_spans(vec1) | ray_key_spans(vec2))) {
            result->len = 0;
            ray_release(result);
            if (_bx1) ray_release(_bx1);
            if (_bx2) ray_release(_bx2);
            return ray_error("oom", NULL);
        }
        for (int64_t i = 0; i < len1; i++)
            if (list_set_has(&s, e1[i], ray_key_hash(e1[i], s.spans), true)) {
                ray_retain(e1[i]);
                out[count++] = e1[i];
            }
        list_set_destroy(&s);
    } else {
        for (int64_t i = 0; i < len1; i++) {
            for (int64_t j = 0; j < len2; j++) {
                if (atom_eq(e1[i], e2[j])) { ray_retain(e1[i]); out[count++] = e1[i]; break; }
            }
        }
    }
    result->len = count;
    if (_bx1) ray_release(_bx1);
    if (_bx2) ray_release(_bx2);
    return result;
}

/* Rows [start, start+count) of the parted or MAPCOMMON column `col` of the
 * table `tbl` (.db.parted.get) as a flat vector, reading only those rows
 * (0 <= start, start + count <= the table's rows).  The table's partition
 * counts give the rows a NULL segment (a partition without the column)
 * spans; they come back as the type's null. */
static ray_t* parted_col_window(ray_t* tbl, ray_t* col, int64_t start, int64_t count) {
    int64_t ncnt = 0;
    const int64_t* cnt = parted_table_counts(tbl, &ncnt);
    int8_t base = col->type == RAY_MAPCOMMON
                ? RAY_SYM : (int8_t)RAY_PARTED_BASETYPE(col->type);

    /* MAPCOMMON, STR and LIST go through the row-index gathers. */
    if (col->type == RAY_MAPCOMMON || base == RAY_STR || base == RAY_LIST) {
        int64_t one = 0;
        int64_t* idx = count > 0 ? (int64_t*)ray_alloc_raw((size_t)count * sizeof(int64_t)) : &one;
        if (!idx) return ray_error("oom", NULL);
        for (int64_t i = 0; i < count; i++) idx[i] = start + i;
        ray_t** segs = (ray_t**)ray_data(col);
        ray_t* out = col->type == RAY_MAPCOMMON
                   ? materialize_mapcommon_gather(col, idx, count)
                   : base == RAY_STR
                   ? parted_gather_str_rows_c(segs, col->len, idx, count, cnt, ncnt)
                   : parted_gather_list_rows_c(segs, col->len, idx, count, cnt, ncnt);
        if (idx != &one) ray_free_raw(idx);
        return out ? out : ray_error("oom", NULL);
    }

    ray_t** segs = (ray_t**)ray_data(col);
    uint8_t ba = (base == RAY_SYM) ? parted_sym_max_attrs(segs, col->len) : 0;
    ray_t* out = typed_vec_new(base, ba, count);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = count;
    int64_t end = start + count, seg_start = 0;
    for (int64_t s = 0; s < col->len && seg_start < end; s++) {
        int64_t rows = parted_seg_rows(segs, s, cnt, ncnt);
        int64_t lo = start > seg_start ? start : seg_start;
        int64_t hi = end < seg_start + rows ? end : seg_start + rows;
        if (lo < hi) {
            int64_t dst = lo - start, src = lo - seg_start, n = hi - lo;
            if (!segs[s] || RAY_IS_ERR(segs[s])) {
                parted_fill_nulls(out, dst, n);
            } else {
                parted_copy_cells(ray_data(out), base, ba, dst, segs[s], src, n);
                if (ray_vec_may_have_nulls(segs[s]))
                    for (int64_t i = 0; i < n; i++)
                        if (ray_vec_is_null(segs[s], src + i))
                            ray_vec_set_null(out, dst + i, true);
            }
        }
        seg_start += rows;
    }
    /* raw SYM cell ids copied from the segments — adopt their domain */
    if (base == RAY_SYM) {
        ray_t* rep = sym_domain_rep(col);
        if (rep) ray_sym_vec_adopt_domain(out, rep);
    }
    return out;
}

/* take over one column of the table `tbl`.  A parted or MAPCOMMON column
 * (.db.parted.get) is not a dense vector: materialize only the rows the
 * count selects — the head or tail window, or a range — and, when the
 * count wraps past the row count, all rows, then take from those as for a
 * flat column (#855).  `n_obj` was validated by ray_take_fn. */
#define TAKE_ENC_WINDOW_MAX (INT64_C(1) << 20)

/* (take tbl n) of an encoded column: only the rows taken are read, by
 * range, so a window of a compressed column does not decode it whole.  NULL
 * when the slot is plain, a slice, or the take wraps past the end (the
 * caller takes the plain column). */
static ray_t* take_table_enc(ray_t* tbl, int64_t i, ray_t* n_obj) {
    ray_t* enc = ray_col_gather_slot(ray_table_get_col_enc_idx(tbl, i));
    if (!enc) return NULL;
    int64_t nrows = ray_table_nrows(tbl), start, count;
    if (ray_is_vec(n_obj)) {
        const int64_t* r = (const int64_t*)ray_data(n_obj);
        start = r[0];
        if (start < 0) start = nrows + start;
        if (start < 0) start = 0;
        count = start >= nrows ? 0 : r[1] < nrows - start ? r[1] : nrows - start;
        if (start >= nrows) start = 0;
    } else {
        int64_t n = as_i64(n_obj);
        int64_t abs_n = n < 0 ? -n : n;
        if (abs_n > nrows) return NULL;
        start = n >= 0 ? 0 : nrows - abs_n;
        count = abs_n;
    }
    /* A row gather holds 8 bytes of row id a row: past a window of this
     * size the take is most of the column anyway, and decoding it is cheaper. */
    if (count > TAKE_ENC_WINDOW_MAX) return NULL;
    int64_t one = 0;
    int64_t* ids = count > 0 ? (int64_t*)ray_alloc_raw((size_t)count * sizeof(int64_t)) : &one;
    if (!ids) return ray_error("oom", NULL);
    for (int64_t k = 0; k < count; k++) ids[k] = start + k;
    ray_t* out = NULL;
    ray_t* err = ray_col_gather_enc(enc, NULL, true, ids, count, &out);
    if (ids != &one) ray_free_raw(ids);
    if (err) return err;
    return out ? out : ray_error("oom", NULL);
}

static ray_t* take_table_col(ray_t* tbl, ray_t* col, ray_t* n_obj) {
    if (!col || !(RAY_IS_PARTED(col->type) || col->type == RAY_MAPCOMMON))
        return ray_take_fn(col, n_obj);
    int64_t nrows = ray_table_nrows(tbl);
    if (ray_is_vec(n_obj)) {
        /* range take [start amount], clamped as for a typed vector */
        const int64_t* r = (const int64_t*)ray_data(n_obj);
        int64_t start = r[0], amount = r[1];
        if (start < 0) start = nrows + start;
        if (start < 0) start = 0;
        if (start >= nrows) return parted_col_window(tbl, col, 0, 0);
        int64_t count = amount < nrows - start ? amount : nrows - start;
        return parted_col_window(tbl, col, start, count);
    }
    int64_t n = as_i64(n_obj);
    int64_t abs_n = n < 0 ? -n : n;
    if (abs_n <= nrows)
        return parted_col_window(tbl, col, n >= 0 ? 0 : nrows - abs_n, abs_n);
    ray_t* all = parted_col_window(tbl, col, 0, nrows);
    if (!all || RAY_IS_ERR(all)) return all ? all : ray_error("oom", NULL);
    ray_t* out = ray_take_fn(all, n_obj);
    ray_release(all);
    return out;
}

/* The take `out` (owned) of `n` rows of a table without rows: a typed
 * column has n, an empty list none.  Beside a typed column a LIST column
 * gets n nulls, so that every column has the same number of rows. */
static __attribute__((noinline, cold)) ray_t* take_fill_lists(ray_t* out, int64_t n) {
    int64_t ncols = ray_table_ncols(out), lists = 0;
    for (int64_t i = 0; i < ncols; i++) lists += ray_table_slot_idx(out, i)->type == RAY_LIST;
    if (lists == 0 || lists == ncols) return out;
    ray_t* nulls = ray_list_new(n);
    for (int64_t i = 0; i < n && nulls && !RAY_IS_ERR(nulls); i++) nulls = ray_list_append_take(nulls, RAY_NULL_OBJ);
    if (!nulls || RAY_IS_ERR(nulls)) { ray_release(out); return nulls ? nulls : ray_error("oom", NULL); }
    for (int64_t i = 0; i < ncols; i++) {
        if (ray_table_slot_idx(out, i)->type != RAY_LIST) continue;
        if (ray_table_set_col_idx(out, i, nulls) != RAY_OK || ray_table_slot_idx(out, i) != nulls) {
            ray_release(nulls);
            ray_release(out);
            return ray_error("oom", NULL);   /* a column not replaced is the failure (#1864) */
        }
    }
    ray_release(nulls);
    return out;
}

/* Error for a bad (take|drop|rotate collection count) call.  Says which
 * argument is wrong and what the call should look like; when the count was
 * given first and the collection second (the usual slip) it says so. */
static ray_t* count_arg_error(const char* fn, ray_t* vec, ray_t* n_obj, const char* count_kind) {
    const char* vt = vec ? ray_type_name(vec->type) : "null";
    const char* nt = n_obj ? ray_type_name(n_obj->type) : "null";
    bool vec_is_int_atom = vec && ray_is_atom(vec) &&
        (vec->type == -RAY_I64 || vec->type == -RAY_I32 ||
         vec->type == -RAY_I16 || vec->type == -RAY_U8);
    if (vec_is_int_atom && n_obj && !ray_is_atom(n_obj))
        return ray_error("type",
            "%s: the collection comes first and the count second, but the first argument is the "
            "count (%s) and the second is %s; write (%s <collection> <count>)",
            fn, vt, nt, fn);
    bool is_function = vec && (vec->type == RAY_LAMBDA || vec->type == RAY_UNARY ||
                               vec->type == RAY_BINARY || vec->type == RAY_VARY);
    bool vec_ok = vec && !is_function && (!ray_is_atom(vec) || vec->type == -RAY_STR);
    if (!vec_ok)
        return ray_error("type",
            "%s: expected (%s collection count) where collection is a vector, list, string, dict or table; got collection %s and count %s",
            fn, fn, vt, nt);
    return ray_error("type",
        "%s: expected (%s collection count) where count is %s; got collection %s and count %s",
        fn, fn, count_kind, vt, nt);
}

/* (take vec n) — first n elements (positive) or last |n| elements (negative) */
ray_t* ray_take_fn(ray_t* vec, ray_t* n_obj) {
    if (ray_is_lazy(vec)) vec = ray_lazy_materialize(vec);
    /* A .parquet.scan source is the table it reads, not its descriptor dict. */
    ray_t* scan = ray_parquet_source_table(vec);
    if (scan) {
        if (RAY_IS_ERR(scan)) return scan;
        ray_t* r = ray_take_fn(scan, n_obj); ray_release(scan); return r;
    }
    /* N must be an integer (or 2-elem i64 vector for range-take).  Reject
     * floats up front: as_i64(f64) reads the bit pattern and would cause
     * e.g. (take 1.0 2.0) to attempt a 4.6-quintillion-element allocation
     * and surface as "oom" — misleading for what is really a type error. */
    /* A B8 count is a type error too, as for drop and rotate: a boolean
     * is not a count (#1785). */
    switch (n_obj->type) {
    case -RAY_F64: case -RAY_F32: case -RAY_BOOL:
        return ray_error("type", "take: expected (take collection count) where count is an integer atom, or a [start amount] range; got collection %s and count %s", ray_type_name(vec->type), ray_type_name(n_obj->type));
    default: break;
    }
    /* A function value has a positive type but holds no elements. */
    if (vec && (vec->type == RAY_LAMBDA || vec->type == RAY_UNARY ||
                vec->type == RAY_BINARY || vec->type == RAY_VARY))
        return count_arg_error("take", vec, n_obj, "an integer atom, or a [start amount] range");
    /* A count given first and a vector second, (take 3 [1 2]): the usual slip, told before
     * the range branch below, which would take [1 2] for a [start amount] range of an
     * integer atom and answer "range take unsupported". */
    if (vec && ray_is_atom(vec) &&
        (vec->type == -RAY_I64 || vec->type == -RAY_I32 || vec->type == -RAY_I16 || vec->type == -RAY_U8) &&
        n_obj && !ray_is_atom(n_obj))
        return count_arg_error("take", vec, n_obj, "an integer atom, or a [start amount] range");
    /* Range take: (take collection [start amount]) — slice from start for amount elements */
    if (ray_is_vec(n_obj) && n_obj->type == RAY_I64 && ray_len(n_obj) == 2) {
        int64_t* idx = (int64_t*)ray_data(n_obj);
        int64_t start = idx[0];
        int64_t amount = idx[1];
        if (amount < 0) return ray_error("length", "take: range amount must be non-negative, got %lld", (long long)amount);

        /* Table range take */
        if (vec->type == RAY_TABLE) {
            int64_t ncols = ray_table_ncols(vec);
            ray_t* result = ray_table_new(ncols);
            if (RAY_IS_ERR(result)) return result;
            for (int64_t i = 0; i < ncols; i++) {
                int64_t name_id = ray_table_col_name(vec, i);
                ray_t* taken = take_table_enc(vec, i, n_obj);
                if (!taken) {
                    ray_t* col = ray_table_col_idx(vec, i);
                    if (col && RAY_IS_ERR(col)) { ray_release(result); return col; }
                    taken = take_table_col(vec, col, n_obj);
                }
                if (RAY_IS_ERR(taken)) { ray_release(result); return taken; }
                result = ray_table_add_col(result, name_id, taken);
                ray_release(taken);
                if (RAY_IS_ERR(result)) return result;
            }
            return result;
        }

        /* String range take */
        if (ray_is_atom(vec) && (-vec->type) == RAY_STR) {
            const char* s = ray_str_ptr(vec);
            int64_t slen = (int64_t)ray_str_len(vec);
            if (start < 0) start = slen + start;
            if (start < 0) start = 0;
            if (start >= slen) return ray_str("", 0);
            /* amount can be up to INT64_MAX, so `start + amount` overflows;
             * take min(amount, slen - start) instead (0 <= start < slen). */
            int64_t end = (amount < slen - start) ? start + amount : slen;
            return ray_str(s + start, (size_t)(end - start));
        }

        /* Typed vector range take */
        if (ray_is_vec(vec)) {
            int64_t len = ray_len(vec);
            if (start < 0) start = len + start;
            if (start < 0) start = 0;
            if (start >= len) {
                ray_t* empty = ray_vec_new(vec->type, 0);
                /* Empty STR result still needs the source's pool reference
                 * so downstream ops have a consistent owner. */
                if (vec->type == RAY_STR && !RAY_IS_ERR(empty))
                    col_propagate_str_pool(empty, vec);
                return empty;
            }
            /* Overflow-safe clamp: amount may be up to INT64_MAX, so avoid
             * computing start+amount unless it is known to fit (0 <= start < len). */
            int64_t end = (amount < len - start) ? start + amount : len;
            int64_t count = end - start;
            int8_t vtype = vec->type;
            int esz = ray_sym_elem_size(vtype, vec->attrs);
            ray_t* result = (vtype == RAY_SYM)
                          ? ray_sym_vec_new(vec->attrs & RAY_SYM_W_MASK, count)
                          : ray_vec_new(vtype, count);
            if (RAY_IS_ERR(result)) return result;
            result->len = count;
            memcpy(ray_data(result), (char*)ray_data(vec) + start * esz, (size_t)(count * esz));
            /* SYM ids copied verbatim — resolve over the source domain. */
            if (vtype == RAY_SYM) ray_sym_vec_adopt_domain(result, vec);
            /* RAY_STR: the copied ray_str_t records still reference the
             * source's str_pool by pool_off — propagate the pool ray_t
             * (with retain) so the result owns a valid backing store. */
            if (vtype == RAY_STR) col_propagate_str_pool(result, vec);
            /* Propagate null bitmap — check parent's flag for slices */
            bool has_nulls = ray_vec_may_have_nulls(vec);
            if (has_nulls) {
                for (int64_t i = 0; i < count; i++)
                    if (ray_vec_is_null(vec, start + i))
                        ray_vec_set_null(result, i, true);
            }
            return result;
        }

        /* Dict range take — slice both keys and vals in parallel. */
        if (vec->type == RAY_DICT) {
            ray_t* keys = ray_dict_keys(vec);
            ray_t* vals = ray_dict_vals(vec);
            int64_t len = keys ? keys->len : 0;
            if (start < 0) start = len + start;
            if (start < 0) start = 0;
            /* Overflow-safe clamp (amount up to INT64_MAX); keep the end<start
             * guard because the dict branch does not early-return start>=len. */
            int64_t end = (amount < len - start) ? start + amount : len;
            if (end < start) end = start;
            int64_t count = end - start;

            ray_t* nk = ray_vec_slice(keys, start, count);
            if (!nk || RAY_IS_ERR(nk)) return nk ? nk : ray_error("oom", NULL);

            ray_t* nv;
            if (vals && vals->type == RAY_LIST) {
                nv = ray_alloc(count * sizeof(ray_t*));
                if (!nv) { ray_release(nk); return ray_error("oom", NULL); }
                nv->type = RAY_LIST;
                nv->len  = count;
                ray_t** vsrc = (ray_t**)ray_data(vals);
                ray_t** vdst = (ray_t**)ray_data(nv);
                for (int64_t i = 0; i < count; i++) {
                    vdst[i] = vsrc[start + i];
                    if (vdst[i]) ray_retain(vdst[i]);
                }
            } else {
                nv = ray_vec_slice(vals, start, count);
                if (!nv || RAY_IS_ERR(nv)) { ray_release(nk); return nv ? nv : ray_error("oom", NULL); }
            }
            return ray_dict_new(nk, nv);
        }

        /* Boxed list range take */
        if (vec->type == RAY_LIST) {
            int64_t len = ray_len(vec);
            if (start < 0) start = len + start;
            if (start < 0) start = 0;
            if (start >= len) {
                ray_t* result = ray_alloc(0);
                result->type = RAY_LIST;
                result->len = 0;
                return result;
            }
            int64_t end = (amount < len - start) ? start + amount : len;
            int64_t count = end - start;
            ray_t** elems = (ray_t**)ray_data(vec);
            ray_t* result = ray_alloc(count * sizeof(ray_t*));
            if (!result) return ray_error("oom", NULL);
            result->type = RAY_LIST;
            result->len = count;
            ray_t** out = (ray_t**)ray_data(result);
            for (int64_t i = 0; i < count; i++) {
                ray_retain(elems[start + i]);
                out[i] = elems[start + i];
            }
            return result;
        }

        return ray_error("type", "take: range take unsupported for %s", ray_type_name(vec->type));
    }
    /* Every scalar-count branch below turns the count into a magnitude with
     * `n < 0 ? -n : n`, and `-INT64_MIN` is signed-overflow UB.  INT64_MIN is
     * also the i64 null sentinel (0N), so reject it once here as a type error
     * — symmetric with drop and the window verbs — rather than letting a null
     * count through.  Float counts are already rejected above, so is_numeric
     * here only admits integer atoms (and implies ray_is_atom). */
    if (ray_count_atom_null(n_obj))
        return ray_error("type", "take: count is null or out of range");
    /* Char take: (take 'a' n) → string of n copies of char */
    if (ray_is_atom(vec) && vec->type == -RAY_STR && ray_str_len(vec) == 1 && ray_is_atom(n_obj) && is_numeric(n_obj)) {
        int64_t n = as_i64(n_obj);
        int64_t count = n < 0 ? -n : n;
        char sbuf[8192];
        char* buf = sbuf;
        if (count > (int64_t)sizeof(sbuf)) {
            buf = ray_alloc_raw((size_t)count);
            if (!buf) return ray_error("oom", NULL);
        }
        for (int64_t i = 0; i < count; i++) buf[i] = vec->sdata[0];
        ray_t* r = ray_str(buf, (size_t)count);
        if (buf != sbuf) ray_free_raw(buf);
        return r;
    }
    /* Scalar take: (take value n) → repeat value n times */
    if (ray_is_atom(vec) && (-vec->type) != RAY_STR && ray_is_atom(n_obj) && is_numeric(n_obj)) {
        int64_t n = as_i64(n_obj);
        int64_t count = n < 0 ? -n : n;
        int8_t vtype = -(vec->type);
        ray_t* result = ray_vec_new(vtype, count);
        if (RAY_IS_ERR(result)) return result;
        result->len = count;
        for (int64_t i = 0; i < count; i++)
            store_typed_elem(result, i, vec);
        return result;
    }
    /* String take: (take "hello" 3) → "hel", with wrapping extension */
    if (ray_is_atom(vec) && (-vec->type) == RAY_STR && ray_is_atom(n_obj) && is_numeric(n_obj)) {
        const char* s = ray_str_ptr(vec);
        int64_t slen = (int64_t)ray_str_len(vec);
        int64_t n = as_i64(n_obj);
        int64_t abs_n = n < 0 ? -n : n;
        if (slen == 0) {
            return ray_str("", 0);
        }
        char sbuf[8192];
        char* buf = sbuf;
        if (abs_n > (int64_t)sizeof(sbuf)) {
            buf = ray_alloc_raw((size_t)abs_n);
            if (!buf) return ray_error("oom", NULL);
        }
        if (n >= 0) {
            for (int64_t i = 0; i < abs_n; i++) buf[i] = s[i % slen];
        } else {
            for (int64_t i = 0; i < abs_n; i++) {
                int64_t si = slen - (abs_n - i) % slen;
                if (si == slen) si = 0;
                buf[i] = s[si];
            }
        }
        ray_t* r = ray_str(buf, (size_t)abs_n);
        if (buf != sbuf) ray_free_raw(buf);
        return r;
    }
    /* Table take: apply take to each column */
    if (vec->type == RAY_TABLE && is_numeric(n_obj)) {
        int64_t ncols = ray_table_ncols(vec);
        ray_t* result = ray_table_new(ncols);
        if (RAY_IS_ERR(result)) return result;
        for (int64_t i = 0; i < ncols; i++) {
            int64_t name_id = ray_table_col_name(vec, i);
            ray_t* taken = take_table_enc(vec, i, n_obj);
            if (!taken) {
                ray_t* col = ray_table_col_idx(vec, i);
                if (col && RAY_IS_ERR(col)) { ray_release(result); return col; }
                taken = take_table_col(vec, col, n_obj);
            }
            if (RAY_IS_ERR(taken)) { ray_release(result); return taken; }
            result = ray_table_add_col(result, name_id, taken);
            ray_release(taken);
            if (RAY_IS_ERR(result)) return result;
        }
        if (RAY_UNLIKELY(ray_table_nrows(vec) == 0) && as_i64(n_obj) != 0)
            return take_fill_lists(result, as_i64(n_obj) < 0 ? -as_i64(n_obj) : as_i64(n_obj));
        return result;
    }
    /* Dict take: apply take to keys and vals in parallel.  Wrapping for
     * |n| > pair count works the same as for typed vectors. */
    if (vec->type == RAY_DICT && is_numeric(n_obj)) {
        ray_t* keys = ray_dict_keys(vec);
        ray_t* vals = ray_dict_vals(vec);
        if (!keys) return ray_error("type", "take: dict has no keys vector");
        ray_t* nk = ray_take_fn(keys, n_obj);
        if (RAY_IS_ERR(nk)) return nk;
        /* past the length the keys come round again: a dict holds each
         * key once (#2607) */
        ray_t* bad = nk->len > keys->len ? ray_dict_keys_check(nk, "take") : NULL;
        if (bad) { ray_release(nk); return bad; }
        ray_t* nv = vals ? ray_take_fn(vals, n_obj) : ray_list_new(0);
        if (!nv || RAY_IS_ERR(nv)) { ray_release(nk); return nv ? nv : ray_error("oom", NULL); }
        return ray_dict_new(nk, nv);
    }
    /* Typed vector take with extension */
    if (ray_is_vec(vec) && is_numeric(n_obj)) {
        int64_t len = ray_len(vec);
        int64_t n = as_i64(n_obj);
        int64_t abs_n = n < 0 ? -n : n;
        int8_t vtype = vec->type;
        int esz = ray_sym_elem_size(vtype, vec->attrs);
        ray_t* result = (vtype == RAY_SYM)
                      ? ray_sym_vec_new(vec->attrs & RAY_SYM_W_MASK, abs_n)
                      : ray_vec_new(vtype, abs_n);
        if (RAY_IS_ERR(result)) return result;
        result->len = abs_n;
        char* src = (char*)ray_data(vec);
        char* dst = (char*)ray_data(result);
        if (len == 0) {
            memset(dst, 0, (size_t)(abs_n * esz));
        } else if (n >= 0 && abs_n > 0) {
            /* Doubling tile-copy: O(log(abs_n/len)) memcpys instead of
             * abs_n calls of esz bytes each.  Invariant: after every
             * memcpy `copied` is a multiple of `len`, so dst[0..copied)
             * holds a perfect tile and we can keep doubling from dst[0].
             * The final partial copy is < copied so it stays within the
             * already-tiled prefix. */
            int64_t to_copy = abs_n < len ? abs_n : len;
            memcpy(dst, src, (size_t)(to_copy * esz));
            int64_t copied = to_copy;
            while (copied + copied <= abs_n) {
                memcpy(dst + copied * esz, dst, (size_t)(copied * esz));
                copied *= 2;
            }
            int64_t remaining = abs_n - copied;
            if (remaining > 0)
                memcpy(dst + copied * esz, dst, (size_t)(remaining * esz));
        } else if (n < 0) {
            /* Negative: take from end with wrap */
            for (int64_t i = 0; i < abs_n; i++) {
                int64_t si = len - (abs_n - i) % len;
                if (si == len) si = 0;
                memcpy(dst + i * esz, src + si * esz, esz);
            }
        }
        /* RAY_STR: the copied ray_str_t records still reference the
         * source's str_pool by pool_off — propagate the pool ray_t
         * (with retain) so the result owns a valid backing store.
         * Without this, a subsequent op (e.g. asc) would see
         * result->str_pool == NULL while the elements still point
         * past the SSO threshold, tripping the assertion in
         * ray_str_t_ptr / strsort_repack_window / strkey_cmp. */
        if (vtype == RAY_STR) col_propagate_str_pool(result, vec);
        /* SYM ids copied verbatim — resolve over the source domain. */
        if (vtype == RAY_SYM) ray_sym_vec_adopt_domain(result, vec);
        /* Propagate null bitmap — check parent's flag for slices */
        bool has_nulls = len > 0 && ray_vec_may_have_nulls(vec);
        if (has_nulls) {
            if (n >= 0) {
                for (int64_t i = 0; i < abs_n; i++)
                    if (ray_vec_is_null(vec, i % len))
                        ray_vec_set_null(result, i, true);
            } else {
                for (int64_t i = 0; i < abs_n; i++) {
                    int64_t si = len - (abs_n - i) % len;
                    if (si == len) si = 0;
                    if (ray_vec_is_null(vec, si))
                        ray_vec_set_null(result, i, true);
                }
            }
        }
        return result;
    }
    ray_t* _bx = NULL;
    vec = unbox_vec_arg(vec, &_bx);
    if (RAY_IS_ERR(vec)) return vec;
    if (!is_list(vec) || !is_numeric(n_obj)) {
        ray_t* err = count_arg_error("take", vec, n_obj, "an integer atom, or a [start amount] range");
        if (_bx) ray_release(_bx);
        return err;
    }
    int64_t len = ray_len(vec);
    int64_t n = as_i64(n_obj);
    ray_t** elems = (ray_t**)ray_data(vec);

    int64_t abs_n = n < 0 ? -n : n;
    int64_t elem_count = abs_n;
    ray_t* result = ray_alloc(elem_count * sizeof(ray_t*));
    if (!result) { if (_bx) ray_release(_bx); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    result->len = elem_count;
    ray_t** out = (ray_t**)ray_data(result);
    if (len == 0) {
        result->len = 0;
    } else if (n >= 0) {
        for (int64_t i = 0; i < elem_count; i++) {
            ray_retain(elems[i % len]);
            out[i] = elems[i % len];
        }
    } else {
        for (int64_t i = 0; i < elem_count; i++) {
            int64_t si = len - (elem_count - i) % len;
            if (si == len) si = 0;
            ray_retain(elems[si]);
            out[i] = elems[si];
        }
    }
    if (_bx) ray_release(_bx);
    return result;
}

static bool collection_count(ray_t* x, int64_t* out) {
    if (!x || RAY_IS_ERR(x)) return false;
    if (ray_is_lazy(x)) {
        ray_t* mat = ray_lazy_materialize(x);
        if (!mat || RAY_IS_ERR(mat)) return false;
        bool ok = collection_count(mat, out);
        ray_release(mat);
        return ok;
    }
    if (ray_is_atom(x) && x->type == -RAY_STR) {
        *out = (int64_t)ray_str_len(x);
        return true;
    }
    if (ray_is_vec(x) || x->type == RAY_LIST) {
        *out = x->len;
        return true;
    }
    if (x->type == RAY_TABLE) {
        *out = ray_table_nrows(x);
        return true;
    }
    if (x->type == RAY_DICT) {
        ray_t* keys = ray_dict_keys(x);
        *out = keys ? keys->len : 0;
        return true;
    }
    return false;
}

static ray_t* range_vec(int64_t start, int64_t amount) {
    ray_t* r = ray_vec_new(RAY_I64, 2);
    if (!r || RAY_IS_ERR(r)) return r ? r : ray_error("oom", NULL);
    r->len = 2;
    int64_t* d = (int64_t*)ray_data(r);
    d[0] = start;
    d[1] = amount;
    return r;
}

static ray_t* collection_slice(ray_t* x, int64_t start, int64_t amount) {
    ray_t* r = range_vec(start, amount);
    if (!r || RAY_IS_ERR(r)) return r ? r : ray_error("oom", NULL);
    ray_t* out = ray_take_fn(x, r);
    ray_release(r);
    return out;
}

ray_t* ray_drop_fn(ray_t* vec, ray_t* n_obj) {
    if (ray_is_lazy(vec)) vec = ray_lazy_materialize(vec);
    /* A .parquet.scan source is the table it reads (see ray_take_fn). */
    ray_t* scan = ray_parquet_source_table(vec);
    if (scan) {
        if (RAY_IS_ERR(scan)) return scan;
        ray_t* r = ray_drop_fn(scan, n_obj); ray_release(scan); return r;
    }
    if (!n_obj || !ray_is_atom(n_obj) ||
        (n_obj->type != -RAY_I64 && n_obj->type != -RAY_I32 &&
         n_obj->type != -RAY_I16 && n_obj->type != -RAY_U8))
        return count_arg_error("drop", vec, n_obj, "an integer atom");

    int64_t len = 0;
    if (!collection_count(vec, &len))
        return ray_error("type", "drop: expected a collection, got %s", vec ? ray_type_name(vec->type) : "null");

    /* A null count (0N of any integer width) is not a drop amount; reject
     * it, symmetric with take, rather than read it as a huge magnitude. */
    if (ray_count_atom_null(n_obj))
        return ray_error("type", "drop: count is null or out of range");
    int64_t n = as_i64(n_obj);
    int64_t start = 0;
    int64_t amount = len;
    if (n >= 0) {
        start = n < len ? n : len;
        amount = len - start;
    } else {
        int64_t cut = -n;   /* n != INT64_MIN here, so negation is safe */
        amount = cut < len ? len - cut : 0;
    }
    return collection_slice(vec, start, amount);
}

ray_t* ray_rotate_fn(ray_t* vec, ray_t* n_obj) {
    if (ray_is_lazy(vec)) vec = ray_lazy_materialize(vec);
    if (!n_obj || !ray_is_atom(n_obj) ||
        (n_obj->type != -RAY_I64 && n_obj->type != -RAY_I32 &&
         n_obj->type != -RAY_I16 && n_obj->type != -RAY_U8))
        return count_arg_error("rotate", vec, n_obj, "an integer atom");

    int64_t len = 0;
    if (!collection_count(vec, &len))
        return ray_error("type", "rotate: expected a collection, got %s", vec ? ray_type_name(vec->type) : "null");
    if (len == 0) return collection_slice(vec, 0, 0);

    int64_t n = as_i64(n_obj) % len;
    if (n < 0) n += len;
    if (n == 0) {
        ray_retain(vec);
        return vec;
    }

    ray_t* a = collection_slice(vec, n, len - n);
    if (!a || RAY_IS_ERR(a)) return a ? a : ray_error("oom", NULL);
    ray_t* b = collection_slice(vec, 0, n);
    if (!b || RAY_IS_ERR(b)) { ray_release(a); return b ? b : ray_error("oom", NULL); }
    ray_t* out = ray_concat_fn(a, b);
    ray_release(a);
    ray_release(b);
    return out;
}

ray_t* ray_cut_fn(ray_t* vec, ray_t* idxs) {
    if (ray_is_lazy(vec)) vec = ray_lazy_materialize(vec);
    int64_t len = 0;
    if (!collection_count(vec, &len))
        return ray_error("type", "cut: expected a collection, got %s", vec ? ray_type_name(vec->type) : "null");
    if (!is_collection(idxs) || idxs->type == RAY_STR || idxs->type == RAY_SYM)
        return ray_error("type", "cut: indices must be an integer vector or list");

    int64_t nidx = idxs->len;
    ray_t* out = ray_list_new(nidx + 1);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    int64_t prev = 0;

    for (int64_t i = 0; i < nidx; i++) {
        if ((i & 65535) == 0 && ray_interrupted()) {
            ray_release(out);
            return ray_error("cancel", "interrupted");
        }
        int alloc = 0;
        ray_t* ie = collection_elem(idxs, i, &alloc);
        if (!ie || RAY_IS_ERR(ie)) { ray_release(out); return ie ? ie : ray_error("type", "cut: an index answered no value"); }
        if (!ray_is_atom(ie) ||
            (ie->type != -RAY_I64 && ie->type != -RAY_I32 &&
             ie->type != -RAY_I16 && ie->type != -RAY_U8)) {
            if (alloc) ray_release(ie);
            ray_release(out);
            return ray_error("type", "cut: indices must be integers");
        }
        int64_t idx = as_i64(ie);
        if (alloc) ray_release(ie);
        if (idx < 0 || idx > len || idx < prev) {
            ray_release(out);
            return ray_error("domain", "cut: indices must be sorted and within collection length");
        }
        if (idx > prev) {
            ray_t* seg = collection_slice(vec, prev, idx - prev);
            if (!seg || RAY_IS_ERR(seg)) { ray_release(out); return seg ? seg : ray_error("oom", NULL); }
            out = ray_list_append_take(out, seg);
            ray_release(seg);
            if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
        }
        prev = idx;
    }

    ray_t* tail = collection_slice(vec, prev, len - prev);
    if (!tail || RAY_IS_ERR(tail)) { ray_release(out); return tail ? tail : ray_error("oom", NULL); }
    out = ray_list_append_take(out, tail);
    ray_release(tail);
    return out;
}

static bool cross_len(ray_t* x, int64_t* out) {
    if (ray_is_atom(x)) { *out = 1; return true; }
    if (is_collection(x) && x->type != RAY_TABLE && x->type != RAY_DICT) {
        *out = x->len;
        return true;
    }
    return false;
}

static ray_t* cross_elem(ray_t* x, int64_t i, int* allocated) {
    if (ray_is_atom(x)) {
        *allocated = 0;
        return x;
    }
    return collection_elem(x, i, allocated);
}

ray_t* ray_cross_fn(ray_t* a, ray_t* b) {
    if (ray_is_lazy(a)) a = ray_lazy_materialize(a);
    if (ray_is_lazy(b)) b = ray_lazy_materialize(b);

    int64_t na = 0, nb = 0;
    if (!cross_len(a, &na) || !cross_len(b, &nb))
        return ray_error("type", "cross: expected atoms or vectors/lists");
    if (na > 0 && nb > INT64_MAX / na)
        return ray_error("length", "cross: result too large");
    int64_t total = na * nb;

    ray_t* out = ray_list_new(total);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    for (int64_t i = 0; i < na; i++) {
        if ((i & 1023) == 0 && ray_interrupted()) {
            ray_release(out);
            return ray_error("cancel", "interrupted");
        }
        int alloc_a = 0;
        ray_t* ae = cross_elem(a, i, &alloc_a);
        if (!ae || RAY_IS_ERR(ae)) { ray_release(out); return ae ? ae : ray_error("type", "cross: an element answered no value"); }
        for (int64_t j = 0; j < nb; j++) {
            int alloc_b = 0;
            ray_t* be = cross_elem(b, j, &alloc_b);
            if (!be || RAY_IS_ERR(be)) {
                if (alloc_a) ray_release(ae);
                ray_release(out);
                return be ? be : ray_error("type", "cross: an element answered no value");
            }
            ray_t* pair = ray_list_new(2);
            if (!pair || RAY_IS_ERR(pair)) {
                if (alloc_a) ray_release(ae);
                if (alloc_b) ray_release(be);
                ray_release(out);
                return pair ? pair : ray_error("oom", NULL);
            }
            pair = ray_list_append_take(pair, ae);
            if (!pair || RAY_IS_ERR(pair)) {
                if (alloc_a) ray_release(ae);
                if (alloc_b) ray_release(be);
                ray_release(out);
                return pair ? pair : ray_error("oom", NULL);
            }
            pair = ray_list_append_take(pair, be);
            if (alloc_b) ray_release(be);
            if (!pair || RAY_IS_ERR(pair)) {
                if (alloc_a) ray_release(ae);
                ray_release(out);
                return pair ? pair : ray_error("oom", NULL);
            }
            out = ray_list_append_take(out, pair);
            ray_release(pair);
            if (!out || RAY_IS_ERR(out)) {
                if (alloc_a) ray_release(ae);
                return out ? out : ray_error("oom", NULL);
            }
        }
        if (alloc_a) ray_release(ae);
    }
    return out;
}

/* An encoded slot whose promoted scan equals today's `at` value: a
 * single-file column (OP_SCAN materializes it exactly as ray_table_col
 * does), or a parted one of a numeric / temporal base type (OP_SCAN's
 * flatten and parted_to_flat_vec then build the same vector).  Forcing the
 * reference itself always reads ray_table_col_value. */
static bool at_lazy_ok(ray_t* enc) {
    ray_col_meta_t m;
    if (!ray_col_meta_of(enc, &m)) return false;
    int8_t b = RAY_IS_PARTED(m.type) ? (int8_t)RAY_PARTED_BASETYPE(m.type) : m.type;
    if (!ray_enccol_is_parted(enc)) return true;
    switch (b) {
    case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
    case RAY_DATE: case RAY_TIME: case RAY_TIMESTAMP: case RAY_F32: case RAY_F64: return true;
    default: return false;
    }
}

/* The value (at tbl 'col) returns eagerly: the column, a parted one
 * flattened, MAPCOMMON materialized.  An owned value or error. */
ray_t* ray_table_col_value(ray_t* tbl, int64_t sym) {
    ray_t* col = ray_table_col(tbl, sym);
    if (col && RAY_IS_ERR(col)) return col;
    if (!col) return ray_error("domain", "at: unknown table column");
    if (RAY_IS_PARTED(col->type)) {
        int64_t ncnt = 0;
        const int64_t* cnt = parted_table_counts(tbl, &ncnt);
        return parted_to_flat_vec_c(col, cnt, ncnt);
    }
    if (col->type == RAY_MAPCOMMON) return materialize_mapcommon(col);
    ray_retain(col);
    return col;
}

/* (at vec idx) or (at table 'col) — index into vector or table */
/* Row j of an integer index vector as a row id into a vec of vlen rows,
 * or -1 when it is null or out of range. */
static int64_t at_row(ray_t* idx, const void* ids, int64_t j, int64_t vlen, bool nulls) {
    if (nulls && ray_vec_is_null(idx, j)) return -1;
    int64_t k;
    switch (idx->type) {
    case RAY_I64: k = ((const int64_t*)ids)[j]; break;
    case RAY_I32: k = ((const int32_t*)ids)[j]; break;
    case RAY_I16: k = ((const int16_t*)ids)[j]; break;
    default:      k = ((const uint8_t*)ids)[j]; break;
    }
    return k >= 0 && k < vlen ? k : -1;
}

/* (at vec idx) for a typed vec and an integer index vector — see the
 * caller in ray_at_fn.  The valid row ids are gathered; an invalid one
 * reads row 0 (nothing, from an empty vec) and is then set to the type's
 * null, or to zero for BOOL and U8, which have none. */
static ray_t* at_gather_typed(ray_t* vec, ray_t* idx) {
    int64_t n = ray_len(idx);
    int64_t vlen = ray_len(vec);
    bool nulls = ray_vec_may_have_nulls(idx);
    const void* ids = ray_data(idx);

    /* The common case: I64 row ids, all valid — gather straight from them. */
    int64_t nbad = 0;
    for (int64_t j = 0; j < n; j++)
        if (at_row(idx, ids, j, vlen, nulls) < 0) nbad++;
    if (idx->type == RAY_I64 && nbad == 0)
        return gather_by_idx(vec, (int64_t*)ids, n);

    ray_t* out;
    if (vlen > 0) {
        ray_t* rows = ray_vec_new(RAY_I64, n);
        if (!rows || RAY_IS_ERR(rows)) return rows ? rows : ray_error("oom", NULL);
        rows->len = n;
        int64_t* r = (int64_t*)ray_data(rows);
        for (int64_t j = 0; j < n; j++) {
            int64_t k = at_row(idx, ids, j, vlen, nulls);
            r[j] = k < 0 ? 0 : k;
        }
        out = gather_by_idx(vec, r, n);
        ray_release(rows);
    } else if (vec->type == RAY_SYM) {
        out = ray_sym_vec_new(vec->attrs & RAY_SYM_W_MASK, n);
        if (out && !RAY_IS_ERR(out)) {
            ray_sym_vec_adopt_domain(out, vec);
            out->len = n;
            memset(ray_data(out), 0, (size_t)n * RAY_SYM_ELEM(vec->attrs & RAY_SYM_W_MASK));
        }
    } else {
        out = ray_vec_new(vec->type, n);
        if (out && !RAY_IS_ERR(out)) {
            out->len = n;
            memset(ray_data(out), 0, (size_t)n * ray_type_sizes[vec->type]);
        }
    }
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    if (nbad == 0) return out;

    bool nullable = vec->type != RAY_BOOL && vec->type != RAY_U8;
    uint8_t* bytes = (uint8_t*)ray_data(out);
    for (int64_t j = 0; j < n; j++) {
        if (at_row(idx, ids, j, vlen, nulls) >= 0) continue;
        if (nullable) ray_vec_set_null(out, j, true);
        else          bytes[j] = 0;
    }
    return out;
}

/* Rows ids[0..n) (ascending) of a parted column of a table with partition
 * counts cnt / ncnt, read from the segments that hold them as the filter
 * gathers them: LIST cells retained, STR deep-copied, the rest cell by
 * cell with their null bits.  An owned vector or error. */
static ray_t* parted_rows_asc(ray_t* col, const int64_t* cnt, int64_t ncnt,
                              const int64_t* ids, int64_t n) {
    ray_t** segs = (ray_t**)ray_data(col);
    int8_t base = (int8_t)RAY_PARTED_BASETYPE(col->type);
    if (base == RAY_LIST) return parted_gather_list_rows_c(segs, col->len, ids, n, cnt, ncnt);
    if (base == RAY_STR)  return parted_gather_str_rows_c(segs, col->len, ids, n, cnt, ncnt);
    uint8_t attrs = base == RAY_SYM ? parted_sym_max_attrs(segs, col->len) : 0;
    ray_t* out = typed_vec_new(base, attrs, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    if (!parted_gather_col(col, ids, n, out, cnt, ncnt)) {
        ray_release(out);
        return ray_error("cancel", "interrupted");
    }
    col_propagate_str_pool_parted(out, segs, col->len);
    if (base == RAY_SYM) ray_sym_vec_adopt_domain(out, sym_domain_rep(col));
    return out;
}

/* Row `row` (in range) of a table whose columns are read in place, as a
 * dict of its column names to cells. */
static ray_t* table_row_dict(ray_t* vec, int64_t row) {
    int64_t ncols = ray_table_ncols(vec);
    /* Build a dict: keys SYM vec + vals LIST */
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, ncols);
    if (RAY_IS_ERR(keys)) return keys;
    ray_t* vals = ray_list_new(ncols);
    if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }
    for (int64_t c = 0; c < ncols; c++) {
        int64_t key_id = ray_table_col_name(vec, c);
        keys = ray_vec_append_take(keys, &key_id);
        if (RAY_IS_ERR(keys)) { ray_release(vals); return keys; }
        ray_t* col = ray_table_col_idx(vec, c);
        if (col && RAY_IS_ERR(col)) { ray_release(keys); ray_release(vals); return col; }
        int alloc = 0;
        ray_t* val = collection_elem(col, row, &alloc);
        if (RAY_IS_ERR(val)) { ray_release(keys); ray_release(vals); return val; }
        vals = ray_list_append_take(vals, val);
        if (alloc) ray_release(val);
        if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }
    }
    return ray_dict_new(keys, vals);
}

static int at_pair_cmp(const void* a, const void* b) {
    int64_t x = ((const int64_t*)a)[0], y = ((const int64_t*)b)[0];
    return x < y ? -1 : x > y;
}

/* Rows ids[0..n) of a parted column, in that order, repeats included: the
 * ascending ids read directly, any other order read sorted and then put
 * back by position.  An owned vector or error. */
static ray_t* parted_at_rows(ray_t* col, const int64_t* cnt, int64_t ncnt,
                             const int64_t* ids, int64_t n) {
    bool asc = true;
    for (int64_t i = 1; i < n && asc; i++) asc = ids[i] >= ids[i - 1];
    if (asc) return parted_rows_asc(col, cnt, ncnt, ids, n);
    ray_t* pairs = ray_vec_new(RAY_I64, 2 * n);   /* (row, position) */
    ray_t* back  = ray_vec_new(RAY_I64, n);
    if (!pairs || RAY_IS_ERR(pairs) || !back || RAY_IS_ERR(back)) {
        if (pairs && !RAY_IS_ERR(pairs)) ray_release(pairs);
        if (back && !RAY_IS_ERR(back)) ray_release(back);
        return ray_error("oom", NULL);
    }
    int64_t* pr = (int64_t*)ray_data(pairs);
    int64_t* bk = (int64_t*)ray_data(back);
    for (int64_t i = 0; i < n; i++) { pr[2 * i] = ids[i]; pr[2 * i + 1] = i; }
    qsort(pr, (size_t)n, 2 * sizeof(int64_t), at_pair_cmp);
    for (int64_t k = 0; k < n; k++) bk[pr[2 * k + 1]] = k;   /* id i is sorted row k */
    for (int64_t k = 0; k < n; k++) pr[k] = pr[2 * k];        /* the sorted rows */
    ray_t* sorted = parted_rows_asc(col, cnt, ncnt, pr, n);
    ray_t* out = (sorted && !RAY_IS_ERR(sorted)) ? gather_by_idx(sorted, bk, n) : sorted;
    if (sorted && !RAY_IS_ERR(sorted)) ray_release(sorted);
    ray_release(pairs);
    ray_release(back);
    return out ? out : ray_error("oom", NULL);
}

/* Rows ids[0..n) (any order) of a MAPCOMMON column: each row's partition
 * key.  An owned vector or error. */
static ray_t* mapcommon_at_rows(ray_t* mc, const int64_t* ids, int64_t n) {
    ray_t** mp = (ray_t**)ray_data(mc);
    ray_t* kv = mp[0];
    const int64_t* counts = (const int64_t*)ray_data(mp[1]);
    int64_t np = kv->len;
    size_t esz = (size_t)ray_sym_elem_size(kv->type, kv->attrs);
    ray_t* out = ray_vec_new(kv->type, n);
    ray_t* endv = ray_vec_new(RAY_I64, np > 0 ? np : 1);
    if (!out || RAY_IS_ERR(out) || !endv || RAY_IS_ERR(endv)) {
        if (out && !RAY_IS_ERR(out)) ray_release(out);
        if (endv && !RAY_IS_ERR(endv)) ray_release(endv);
        return ray_error("oom", NULL);
    }
    out->len = n;
    if (kv->type == RAY_SYM) ray_sym_vec_adopt_domain(out, kv);
    int64_t* ends = (int64_t*)ray_data(endv);
    for (int64_t p = 0, e = 0; p < np; p++) { e += counts[p]; ends[p] = e; }
    for (int64_t i = 0; i < n; i++) {
        int64_t lo = 0, hi = np > 0 ? np - 1 : 0;   /* first partition ending past the row */
        while (lo < hi) { int64_t mid = (lo + hi) / 2; if (ids[i] < ends[mid]) hi = mid; else lo = mid + 1; }
        memcpy((char*)ray_data(out) + (size_t)i * esz, (const char*)ray_data(kv) + (size_t)lo * esz, esz);
    }
    ray_release(endv);
    return out;
}

/* Whether a table's rows are read through anything but dense columns: a
 * parted, MAPCOMMON or encoded slot, which (at tbl rows) reads by row
 * instead of materializing the column. */
static bool at_table_indirect(ray_t* tbl) {
    int64_t nc = ray_table_ncols(tbl);
    for (int64_t c = 0; c < nc; c++) {
        if (ray_col_gather_slot(ray_table_get_col_enc_idx(tbl, c))) return true;
        ray_col_meta_t m;
        if (ray_table_col_meta_idx(tbl, c, &m) && (RAY_IS_PARTED(m.type) || m.type == RAY_MAPCOMMON))
            return true;
    }
    return false;
}

/* The keys `at` takes as a position, in a vector, a list or a string, are
 * the shared key rule (ray_int_key, lang/internal.h): an integer atom of a
 * type as_i64 reads as its value.  Any other key is at_key_type_error. */
static ray_t* at_key_type_error(int8_t atom_type) {
    return ray_error("type", "at: index must be an integer, got %s", ray_type_name(atom_type));
}

/* (at <string> <collection key>), the string branch of ray_at_fn below */
static __attribute__((noinline)) ray_t* at_str_keys(ray_t* vec, const char* s, size_t slen, ray_t* idx) {
    int64_t idxlen = ray_len(idx);
    if (idxlen == 0) return ray_str("", 0);
    /* a vector's cells are atoms of its type: the first one names it */
    if (ray_is_vec(idx) && !ray_int_key_type(idx->type))
        return at_key_type_error((int8_t)-idx->type);
    char sbuf[8192];
    char* buf = sbuf;
    if ((size_t)idxlen > sizeof(sbuf)) {
        buf = ray_alloc_raw((size_t)idxlen);
        if (!buf) return ray_error("oom", NULL);
    }
    ray_t* r = NULL;
    if (ray_is_vec(idx)) {
        /* an integer vector: its cells read in place, no atom per key */
        const void* d = ray_data(idx);
        for (int64_t j = 0; j < idxlen; j++) {
            int64_t k;
            switch (idx->type) {
            case RAY_I64: k = ((const int64_t*)d)[j]; break;
            case RAY_I32: k = ((const int32_t*)d)[j]; break;
            case RAY_I16: k = ((const int16_t*)d)[j]; break;
            default:      k = ((const uint8_t*)d)[j]; break;
            }
            if (k < 0 || (size_t)k >= slen) {
                r = ray_error("domain", "at: string index %lld out of range for length %lld", (long long)k, (long long)slen);
                break;
            }
            buf[j] = s[k];
        }
        if (!r) r = ray_str(buf, (size_t)idxlen);
        if (buf != sbuf) ray_free_raw(buf);
        return r;
    }
    /* a LIST, left to right */
    ray_t* nested = NULL;   /* the list answer, once a cell is a collection */
    ray_t** cells = (ray_t**)ray_data(idx);
    for (int64_t j = 0; j < idxlen; j++) {
        ray_t* c = cells[j];
        int64_t k;
        if (RAY_LIKELY(c->type == -RAY_I64)) {
            k = c->i64;
        } else if (ray_int_key(c)) {
            k = as_i64(c);
        } else if (is_collection(c)) {
            if (!nested) {
                /* the cells before it were characters: each its string */
                nested = ray_list_new(idxlen);
                for (int64_t p = 0; p < j && nested && !RAY_IS_ERR(nested); p++) {
                    ray_t* ch = ray_str(&buf[p], 1);
                    if (!ch || RAY_IS_ERR(ch)) { ray_release(nested); nested = ch ? ch : ray_error("oom", NULL); break; }
                    nested = ray_list_append_take(nested, ch);
                    ray_release(ch);
                }
                if (!nested || RAY_IS_ERR(nested)) { r = nested ? nested : ray_error("oom", NULL); nested = NULL; break; }
            }
            ray_t* v = ray_at_fn(vec, c);
            if (!v || RAY_IS_ERR(v)) { r = v ? v : ray_error("oom", NULL); break; }
            nested = ray_list_append_take(nested, v);
            ray_release(v);
            if (!nested || RAY_IS_ERR(nested)) { r = nested ? nested : ray_error("oom", NULL); nested = NULL; break; }
            continue;
        } else {
            r = at_key_type_error(c->type);
            break;
        }
        if (k < 0 || (size_t)k >= slen) {
            r = ray_error("domain", "at: string index %lld out of range for length %lld", (long long)k, (long long)slen);
            break;
        }
        if (nested) {
            ray_t* ch = ray_str(&s[k], 1);
            if (!ch || RAY_IS_ERR(ch)) { r = ch ? ch : ray_error("oom", NULL); break; }
            nested = ray_list_append_take(nested, ch);
            ray_release(ch);
            if (!nested || RAY_IS_ERR(nested)) { r = nested ? nested : ray_error("oom", NULL); nested = NULL; break; }
        } else {
            buf[j] = s[k];
        }
    }
    if (r) { if (nested) ray_release(nested); }
    else r = nested ? nested : ray_str(buf, (size_t)idxlen);
    if (buf != sbuf) ray_free_raw(buf);
    return r;
}

ray_t* ray_at_fn(ray_t* vec, ray_t* idx) {
    if (ray_is_lazy(vec)) vec = ray_lazy_materialize(vec);
    /* A .parquet.scan source indexed by position is the table it reads (see
     * ray_take_fn); by symbol it is the descriptor dict, its keys and values. */
    if (vec && vec->type == RAY_DICT && idx && idx->type != -RAY_SYM && idx->type != RAY_SYM) {
        ray_t* scan = ray_parquet_dict_source_table(vec);
        if (scan) {
            if (RAY_IS_ERR(scan)) return scan;
            ray_t* r = ray_at_fn(scan, idx); ray_release(scan); return r;
        }
    }
    /* Table column access by symbol key — return the typed vector directly.
     * A column loaded from a splayed/parted table (.db.parted.get) is still in
     * segmented (RAY_IS_PARTED) form; the query path flattens it lazily, but a
     * direct `(at table 'col)` must materialize it so downstream `(at col i)` /
     * count / formatting see a dense vector instead of failing with `type`. */
    if (vec->type == RAY_TABLE && idx->type == -RAY_SYM) {
        /* An encoded slot stays a column reference: an aggregate over it
         * reduces on the bound source; forcing it reads the column below. */
        ray_t* enc = ray_table_get_col_enc(vec, idx->i64);
        if (enc && at_lazy_ok(enc)) return ray_lazy_colref(vec, idx->i64);
        return ray_table_col_value(vec, idx->i64);
    }

    /* Table row access by integer index: (at table 0) → {col1: val1, col2: val2} */
    if (vec->type == RAY_TABLE && ray_is_atom(idx) &&
        (idx->type == -RAY_I64 || idx->type == -RAY_I32 ||
         idx->type == -RAY_I16 || idx->type == -RAY_U8)) {
        int64_t row = as_i64(idx);
        int64_t nrows = ray_table_nrows(vec);
        if (row < 0 || row >= nrows) return ray_error("domain", "at: row index %lld out of range for table of %lld rows", (long long)row, (long long)nrows);
        /* A parted, MAPCOMMON or encoded column: the row is read as a
         * one-row table, then its cells; plain columns are read in place. */
        if (at_table_indirect(vec)) {
            ray_t* one = ray_vec_new(RAY_I64, 1);
            if (!one || RAY_IS_ERR(one)) return one ? one : ray_error("oom", NULL);
            one->len = 1;
            ((int64_t*)ray_data(one))[0] = row;
            ray_t* t1 = ray_at_fn(vec, one);
            ray_release(one);
            if (!t1 || RAY_IS_ERR(t1)) return t1 ? t1 : ray_error("oom", NULL);
            ray_t* d = table_row_dict(t1, 0);
            ray_release(t1);
            return d;
        }
        return table_row_dict(vec, row);
    }

    /* Table row selection by index vector: apply the row ids to each
     * column and return a table.  Keep this before the generic collection
     * fallback; otherwise a table indexed by millions of row ids becomes
     * a LIST of row dictionaries. */
    if (vec->type == RAY_TABLE && idx->type == RAY_I64) {
        int64_t nrows = ray_table_nrows(vec);
        int64_t nidx = ray_len(idx);
        int64_t* ids = (int64_t*)ray_data(idx);
        for (int64_t i = 0; i < nidx; i++) {
            if (ids[i] < 0 || ids[i] >= nrows)
                return ray_error("domain", "at: row index %lld out of range for table of %lld rows", (long long)ids[i], (long long)nrows);
        }

        int64_t ncols = ray_table_ncols(vec);
        ray_t* result = ray_table_new(ncols);
        if (!result || RAY_IS_ERR(result)) return result ? result : ray_error("oom", NULL);
        int64_t ncnt = 0;
        const int64_t* cnt = parted_table_counts(vec, &ncnt);
        for (int64_t c = 0; c < ncols; c++) {
            int64_t name = ray_table_col_name(vec, c);
            ray_t* gathered = NULL;
            /* An encoded slot is read at the rows (each touched vector
             * once), a parted or MAPCOMMON column from the partitions that
             * hold them: none is materialized whole. */
            ray_t* enc = ray_col_gather_slot(ray_table_get_col_enc_idx(vec, c));
            if (enc) {
                ray_t* ge = ray_col_gather_enc(enc, NULL, true, ids, nidx, &gathered);
                if (ge) { ray_release(result); return ge; }
            } else {
                ray_t* col = ray_table_col_idx(vec, c);
                if (col && RAY_IS_ERR(col)) { ray_release(result); return col; }
                if (!col) continue;
                if (RAY_IS_PARTED(col->type))         gathered = parted_at_rows(col, cnt, ncnt, ids, nidx);
                else if (col->type == RAY_MAPCOMMON)  gathered = mapcommon_at_rows(col, ids, nidx);
                else                                  gathered = gather_by_idx(col, ids, nidx);
            }
            if (!gathered || RAY_IS_ERR(gathered)) {
                ray_release(result);
                return gathered ? gathered : ray_error("oom", NULL);
            }
            result = ray_table_add_col(result, name, gathered);
            ray_release(gathered);
            if (!result || RAY_IS_ERR(result))
                return result ? result : ray_error("oom", NULL);
        }
        return result;
    }

    /* Dict key access: (at dict key) → value or 0Nl if missing */
    if (vec->type == RAY_DICT) {
        /* Vectorized lookup keeps LIST available as a composite scalar key
         * (xkey uses lists for multi-column keys), while every typed vector
         * is interpreted as a batch of independent keys. */
        if (is_collection(idx) && idx->type != RAY_LIST) {
            int64_t n = ray_len(idx);
            ray_t* out = ray_list_new(n);
            if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
            /* Typed keys probed by a typed vector of the same type: resolve
             * every position in one `find` (attached hash index, else one
             * hash build) instead of a scan of the keys per probe.  The
             * per-key path below stays for mixed shapes; a sliced key vector
             * probed with nulls also stays there — the scalar lookup reads a
             * slice's nulls through its parent, which the hash does not. */
            ray_t* dkeys = ray_dict_keys(vec);
            ray_t* dvals = ray_dict_vals(vec);
            if (dkeys && dvals && ray_is_vec(dkeys) && ray_is_vec(idx) &&
                idx->type == dkeys->type &&
                !((dkeys->attrs & RAY_ATTR_SLICE) && (idx->attrs & RAY_ATTR_HAS_NULLS))) {
                ray_t* pos = ray_find_fn(dkeys, idx);
                if (!pos || RAY_IS_ERR(pos)) { ray_release(out); return pos ? pos : ray_error("oom", NULL); }
                const int64_t* pd = (const int64_t*)ray_data(pos);
                int64_t nvals = ray_len(dvals);
                for (int64_t i = 0; i < n; i++) {
                    ray_t* value;
                    if (pd[i] == NULL_I64 || pd[i] < 0 || pd[i] >= nvals) {
                        value = ray_typed_null(-RAY_I64);   /* 0Nl for missing key */
                    } else {
                        int alloc = 0;
                        value = collection_elem(dvals, pd[i], &alloc);
                        if (value && !RAY_IS_ERR(value) && !alloc) ray_retain(value);
                    }
                    if (!value || RAY_IS_ERR(value)) {
                        ray_release(pos); ray_release(out);
                        return value ? value : ray_error("oom", NULL);
                    }
                    out = ray_list_append_take(out, value);
                    ray_release(value);
                    if (!out || RAY_IS_ERR(out)) { ray_release(pos); return out ? out : ray_error("oom", NULL); }
                }
                ray_release(pos);
                return out;
            }
            /* LIST keys (a multi-column keyed table's, or mixed cells) with
             * LIST values: one set over the keys, hashed as atom_eq compares
             * them (list_set_t), instead of a scan of every key per probe.
             * The keys are added last to first, so a hash's chain lists them
             * in key order and a probe takes the first equal key, as the
             * scan does.  A missing key is 0Nl, as below.  A key is hashed
             * at several times the cost of one atom_eq, so a few probes
             * into few keys scan (measured: 10 probes into 100 keys). */
            if (dkeys && dvals && dkeys->type == RAY_LIST && dvals->type == RAY_LIST &&
                ray_is_vec(idx) && n * dkeys->len > 16 * (n + dkeys->len)) {
                int spans = ray_key_spans(dkeys);
                if (ray_has_timespan(idx)) spans |= RAY_KEY_SPAN_ATOM;
                ray_t** kcells = (ray_t**)ray_data(dkeys);
                ray_t** vcells = (ray_t**)ray_data(dvals);
                list_set_t ks;
                if (!list_set_init(&ks, kcells, dkeys->len, spans)) { ray_release(out); return ray_error("oom", NULL); }
                for (int64_t i = dkeys->len - 1; i >= 0; i--)
                    list_set_add(&ks, i, ray_key_hash(kcells[i], spans));
                for (int64_t j = 0; j < n; j++) {
                    int allocated = 0;
                    ray_t* key = collection_elem(idx, j, &allocated);
                    if (!key || RAY_IS_ERR(key)) {
                        list_set_destroy(&ks); ray_release(out);
                        return key ? key : ray_error("oom", NULL);
                    }
                    uint64_t h = ray_key_hash(key, spans);
                    int64_t hit = -1;
                    for (uint64_t at = h & ks.mask; ks.head[at] >= 0; at = (at + 1) & ks.mask) {
                        if (ks.hash[at] != h) continue;
                        for (int64_t i = ks.head[at]; i >= 0 && hit < 0; i = ks.next[i])
                            if (atom_eq(kcells[i], key)) hit = i;
                        break;
                    }
                    if (allocated) ray_release(key);
                    ray_t* value;
                    if (hit >= 0 && vcells[hit]) { value = vcells[hit]; ray_retain(value); }
                    else value = ray_typed_null(-RAY_I64);   /* 0Nl for missing key */
                    if (!value || RAY_IS_ERR(value)) {
                        list_set_destroy(&ks); ray_release(out);
                        return value ? value : ray_error("oom", NULL);
                    }
                    out = ray_list_append_take(out, value);
                    ray_release(value);
                    if (!out || RAY_IS_ERR(out)) { list_set_destroy(&ks); return out ? out : ray_error("oom", NULL); }
                }
                list_set_destroy(&ks);
                return out;
            }
            for (int64_t i = 0; i < n; i++) {
                int allocated = 0;
                ray_t* key = collection_elem(idx, i, &allocated);
                if (!key || RAY_IS_ERR(key)) {
                    ray_release(out);
                    return key ? key : ray_error("oom", NULL);
                }
                ray_t* value = ray_at_fn(vec, key);
                if (allocated) ray_release(key);
                if (!value || RAY_IS_ERR(value)) {
                    ray_release(out);
                    return value ? value : ray_error("oom", NULL);
                }
                out = ray_list_append_take(out, value);
                ray_release(value);
                if (!out || RAY_IS_ERR(out))
                    return out ? out : ray_error("oom", NULL);
            }
            return out;
        }
        ray_t* v = ray_dict_get(vec, idx);
        if (v) return v;
        return ray_typed_null(-RAY_I64); /* 0Nl for missing key */
    }

    /* String indexing: (at "hello" 1) → 'e', (at "hello" [0 4]) → "ho".
     * The keys are a vector's (ray_int_key): an integer atom, or a
     * collection of them; any other key is the vector's type error, not
     * its payload read as a position (#1785).  A collection key is read
     * left to right, as the vector branch walks one: the first cell it
     * cannot take names the error, and a cell that is itself a collection
     * makes the answer the list of each cell's answer.  An empty key of
     * any type is the empty string. */
    if (ray_is_atom(vec) && (-vec->type) == RAY_STR) {
        const char* s = ray_str_ptr(vec);
        size_t slen = ray_str_len(vec);
        if (is_collection(idx)) return at_str_keys(vec, s, slen, idx);
        int64_t i;
        if (RAY_LIKELY(idx->type == -RAY_I64)) i = idx->i64;
        else if (ray_int_key(idx)) i = as_i64(idx);
        else return at_key_type_error(idx->type);
        if (i < 0 || (size_t)i >= slen) return ray_error("domain", "at: string index %lld out of range for length %lld", (long long)i, (long long)slen);
        /* Return 1-char string atom */
        return ray_str(&s[i], 1);
    }

    /* Typed vector indexed by an integer vector: the result has the
     * source's type, whatever the index holds.  A null or out-of-range
     * index gives the type's null there, as the scalar `at` gives a typed
     * null atom; BOOL and U8 have no null and give false / 0x00.  Only a
     * nested index (a LIST of index vectors) takes the generic path. */
    if (ray_is_vec(vec) && ray_is_vec(idx) &&
        (idx->type == RAY_I64 || idx->type == RAY_I32 ||
         idx->type == RAY_I16 || idx->type == RAY_U8))
        return at_gather_typed(vec, idx);

    /* Vector index: (at vec [i j k]) → vector of values */
    if (is_collection(idx) && idx->type != -RAY_SYM) {
        int64_t idxlen = ray_len(idx);
        ray_t* result = ray_alloc(idxlen * sizeof(ray_t*));
        if (!result) return ray_error("oom", NULL);
        result->type = RAY_LIST;
        result->len = idxlen;
        ray_t** out = (ray_t**)ray_data(result);
        for (int64_t j = 0; j < idxlen; j++) {
            int alloc = 0;
            ray_t* idx_elem = collection_elem(idx, j, &alloc);
            if (RAY_IS_ERR(idx_elem)) {
                /* Only out[0..j) are initialised; shrink len so ray_release
                 * frees exactly those and never reads the garbage tail
                 * (out[j..idxlen) is uninitialised). */
                result->len = j;
                ray_release(result);
                return idx_elem;
            }
            ray_t* sub_idx = idx_elem;
            ray_t* val = ray_at_fn(vec, sub_idx);
            if (alloc) ray_release(idx_elem);
            /* a list holds values, never a lazy column scan */
            if (val && !RAY_IS_ERR(val) && ray_is_lazy(val)) val = ray_lazy_materialize(val);
            if (RAY_IS_ERR(val)) {
                result->len = j;
                ray_release(result);
                return val;
            }
            out[j] = val;
        }
        return result;
    }

    if (!ray_int_key(idx)) return at_key_type_error(idx->type);
    int64_t i = as_i64(idx);

    /* Typed vector: extract element directly */
    if (ray_is_vec(vec)) {
        int64_t len = ray_len(vec);
        if (i < 0 || i >= len) return ray_typed_null(-vec->type); /* out of bounds → typed null */
        int alloc = 0;
        ray_t* elem = collection_elem(vec, i, &alloc);
        /* collection_elem always allocates for typed vecs, so elem is owned */
        return elem;
    }

    if (!is_list(vec)) return ray_error("type", "at: cannot index %s", ray_type_name(vec->type));
    int64_t len = ray_len(vec);
    if (i < 0 || i >= len) return ray_typed_null(-RAY_I64); /* out of bounds → 0Nl */
    ray_t* elem = ((ray_t**)ray_data(vec))[i];
    ray_retain(elem);
    return elem;
}

/* (fill replacement values) — replace null cells in values.  Registered as
 * atomic, so scalar replacement broadcasts and vector replacements zip. */
/* A numeric or temporal atom type (negative tag). */
static inline bool fill_num_atom_type(int8_t t) {
    switch (t) {
    case -RAY_BOOL: case -RAY_U8: case -RAY_I16: case -RAY_I32: case -RAY_I64:
    case -RAY_F32: case -RAY_F64: case -RAY_DATE: case -RAY_TIME:
    case -RAY_TIMESTAMP: case -RAY_TIMESPAN:
        return true;
    default:
        return false;
    }
}

/* fill keeps the type of what it fills (#1778): a null atom of a numeric or
 * temporal type takes a replacement of another such type cast to its own,
 * as (as 'T r) casts it, so a row-by-row fill (a keyless select projection,
 * a list's cells) answers as the vector's does.  A cast `as` refuses keeps
 * the replacement as it is. */
static __attribute__((noinline)) ray_t* fill_null_cast(ray_t* replacement, ray_t* value) {
    const char* tn = ray_type_name((int8_t)-value->type);
    ray_t* tsym = ray_sym(ray_sym_intern(tn, strlen(tn)));
    if (!tsym || RAY_IS_ERR(tsym)) return tsym ? tsym : ray_error("oom", NULL);
    ray_t* c = ray_cast_fn(tsym, replacement);
    ray_release(tsym);
    if (c && !RAY_IS_ERR(c) && c->type == value->type) return c;
    if (c && RAY_IS_ERR(c)) {
        if (strcmp(ray_err_code(c), "oom") == 0) return c;
        ray_error_free(c);
        ray_error_clear();
    } else if (c) {
        ray_release(c);
    }
    ray_retain(replacement);
    return replacement;
}

ray_t* ray_fill_fn(ray_t* replacement, ray_t* value) {
    ray_t* out = value;
    if (RAY_ATOM_IS_NULL(value)) {
        if (RAY_UNLIKELY(replacement->type != value->type && fill_num_atom_type(value->type) &&
                         fill_num_atom_type(replacement->type)))
            return fill_null_cast(replacement, value);
        out = replacement;
    }
    ray_retain(out);
    return out;
}

/* (find vec val) over vec's cells as doubles (wide_int_vs_float): rows
 * are kept, so the answer indexes vec. */
static __attribute__((noinline, cold)) ray_t* find_in_f64_hay(ray_t* vec, ray_t* val) {
    ray_t* f = wide_ints_as_f64(vec);
    if (!f) return ray_error("oom", NULL);
    ray_t* r = ray_find_fn(f, val);
    ray_release(f);
    return r;
}

/* A TIME/TIMESTAMP meets a TIMESPAN by nanosecond duration, not raw
 * payload. Recast only that point side, keeping haystack row numbers and
 * letting the existing span routes find the first duplicate. An atom
 * needle must stay an atom even though span_keys returns a vector. */
static __attribute__((noinline, cold)) ray_t* find_span_pair(ray_t* vec, ray_t* val) {
    ray_t* hay = vec;
    ray_t* needle = val;
    ray_t* keys = span_pair_keys(&hay, &needle);
    if (!keys || RAY_IS_ERR(keys)) return keys ? keys : ray_error("oom", NULL);
    ray_t* atom = NULL;
    if (ray_is_atom(val) && needle != val) {
        atom = ray_timespan(((const int64_t*)ray_data(keys))[0]);
        if (!atom || RAY_IS_ERR(atom)) {
            ray_release(keys);
            return atom ? atom : ray_error("oom", NULL);
        }
        needle = atom;
    }
    ray_t* result = ray_find_fn(hay, needle);
    if (atom) ray_release(atom);
    ray_release(keys);
    return result;
}

/* (find vec val) for a DATE, TIME or TIMESTAMP haystack and an atom or
 * vector val of another of those types: val re-expressed in vec's type,
 * where a cell no value of that type holds is found nowhere. */
static __attribute__((noinline, cold)) ray_t* find_temporal_pair(ray_t* vec, ray_t* val) {
    if (ray_is_atom(val)) {
        ray_t* a = temporal_atom_as(val, vec->type);
        if (!a) return ray_typed_null(-RAY_I64);
        if (RAY_IS_ERR(a)) return a;
        ray_t* r = ray_find_fn(vec, a);
        ray_release(a);
        return r;
    }
    bool lost = false;
    ray_t* k = temporal_vec_as(val, vec->type, &lost);
    if (RAY_IS_ERR(k)) return k;
    ray_t* r = ray_find_fn(vec, k);
    ray_release(k);
    if (lost && r && !RAY_IS_ERR(r) && r->type == RAY_I64) {
        int64_t* out = (int64_t*)ray_data(r);
        for (int64_t i = 0; i < r->len; i++)
            if (temporal_cell_lost(val, i, vec->type)) {
                out[i] = NULL_I64;
                r->attrs |= RAY_ATTR_HAS_NULLS;
            }
    }
    return r;
}

/* (find vec val) — index of first occurrence, or -1 */
ray_t* ray_find_fn(ray_t* vec, ray_t* val) {
    if (ray_is_lazy(vec)) vec = ray_lazy_materialize(vec);
    if (ray_is_lazy(val)) val = ray_lazy_materialize(val);
    /* A TIMESPAN meets a TIME/TIMESTAMP by duration.  Recast the point side
     * (find_span_pair) for a vector needle, or for a TIMESPAN haystack, where
     * only the atom needle is recast.  An atom needle against a TIME or
     * TIMESTAMP haystack skips the recast, which would copy the whole
     * haystack per call, and the index route below, which keys by payload:
     * the scan's atom_eq answers it and stops at the first hit (#1325). */
    bool span_atom_scan = false;
    if (RAY_UNLIKELY(ray_is_vec(vec) && span_point_pair(vec->type, val->type))) {
        if (!(ray_is_atom(val) && (vec->type == RAY_TIME || vec->type == RAY_TIMESTAMP)))
            return find_span_pair(vec, val);
        span_atom_scan = true;
    }
    if (RAY_UNLIKELY(ray_is_vec(vec) &&
                     temporal_cross(vec->type, ray_is_atom(val) ? (int8_t)-val->type : val->type)))
        return find_temporal_pair(vec, val);
    /* String find: (find "hello" 'l') → index of char in string */
    if (ray_is_atom(vec) && (-vec->type) == RAY_STR && ray_is_atom(val) && val->type == -RAY_STR && ray_str_len(val) == 1) {
        const char* s = ray_str_ptr(vec);
        size_t slen = ray_str_len(vec);
        char c = ray_str_ptr(val)[0];
        for (size_t i = 0; i < slen; i++) {
            if (s[i] == c) return make_i64((int64_t)i);
        }
        return ray_typed_null(-RAY_I64);
    }
    /* Vector val: (find vec [v1 v2]) → dense I64 [idx1 idx2]. */
    if (is_collection(val) && !ray_is_atom(val)) {
        int64_t vlen = ray_len(val);
        ray_t* result = ray_vec_new(RAY_I64, vlen);
        if (RAY_IS_ERR(result)) return result;
        result->len = vlen;
        int64_t* out = (int64_t*)ray_data(result);
        bool any_null = false;

        /* Both sides typed vecs, in order of preference:
         *   1. an attached hash index on the haystack: one probe per needle,
         *      nothing built per call;
         *   2. guid cells: find_guid's typed table, their only route;
         *   3. sparse sorted, same-type null-free integers: exact lower_bound;
         *   4. fewer needles than rows: hash the needles, scan the haystack
         *      once (find_hash_needles);
         *   5. hash the haystack, probe the needles (mirrors ray_in_fn). */
        if (ray_is_vec(val) && ray_is_vec(vec)) {
            bool done = false;
            if (ray_index_has(vec)) {
                ray_idx_consults[IDX_SITE_FIND]++;
                if (ray_index_find_vec(vec, val, out, &any_null)) {
                    ray_idx_hits[IDX_SITE_FIND]++;
                    ray_idx_note_use(vec);
                    done = true;
                }
            }
            if (!done && vec->type == RAY_GUID && val->type == RAY_GUID) {
                ray_t* err = find_guid(vec, val, out, &any_null);
                if (err) { ray_release(result); return err; }
                done = true;
            }
            /* Keep tiny and dense probes on the existing hash/scan routes.
             * This sparse admission avoids their sampled crossover region. */
            if (!done && vec->len >= 4096 && vlen <= vec->len / 8)
                done = find_sorted_integer(vec, val, out, &any_null);
            if (!done && find_needle_side_ok(vec, val)) {
                int r = find_hash_needles(vec, val, out, NULL, &any_null);
                if (r == FHN_CANCEL) {
                    ray_release(result);
                    return ray_error("cancel", "interrupted");
                }
                done = r == FHN_DONE;
            }
            /* Hashing a wide int haystack for float needles: hash its
             * doubles instead (wide_int_vs_float). */
            if (!done && RAY_UNLIKELY(wide_int_vs_float(vec, val))) {
                ray_release(result);
                return find_in_f64_hay(vec, val);
            }
            if (!done) {
                hashset_t hs;
                if (!hashset_init(&hs, vec, vec->len)) { ray_release(result); return ray_error("oom", NULL); }
                bool go = hashset_insert_rows(&hs, vec->len);
                int8_t vt = val->type; void* vd = ray_data(val);
                for (int64_t b = 0; go && b < vlen; b += RAY_CANCEL_ROWS) {
                    if (ray_cancel_poll()) { go = false; break; }
                    int64_t e = vlen - b > RAY_CANCEL_ROWS ? b + RAY_CANCEL_ROWS : vlen;
                    for (int64_t i = b; i < e; i++) {
                        int64_t row = hashset_find_xrow(&hs, val, i, vt, vd);
                        if (row == HS_EMPTY) { out[i] = NULL_I64; any_null = true; }
                        else out[i] = row;
                    }
                }
                hashset_destroy(&hs);
                if (!go) { ray_release(result); return ray_error("cancel", "interrupted"); }
            }
        } else if (vec->type == RAY_LIST && val->type == RAY_LIST && vlen >= 8 && vec->len >= 16) {
            ray_t** cells = ray_data(vec);
            ray_t** needles = ray_data(val);
            /* Start with enough rows to catch cheap hits. Grow the window only
             * for unresolved needles, and pay for a hash build only after
             * spending roughly four comparisons per remaining haystack cell. */
            int64_t prefix = 0, limit = 16, unresolved = vlen;
            uint64_t compared = 0;
            /* A dense needle batch can pay for building the whole set. */
            bool dense = vlen >= vec->len;
            if (dense) for (int64_t j = 0; j < vlen; j++) out[j] = NULL_I64;
            while (!dense && unresolved >= 8 && prefix < vec->len) {
                for (int64_t j = 0; j < vlen; j++) {
                    if (prefix != 0 && out[j] != NULL_I64) continue;
                    int64_t i = prefix;
                    while (i < limit && !in_atom_eq(cells[i], needles[j])) i++;
                    compared += (uint64_t)(i - prefix) + (i < limit);
                    out[j] = i < limit ? i : NULL_I64;
                    unresolved -= i < limit;
                }
                prefix = limit;
                int64_t left = vec->len - prefix;
                if (compared / 4 >= (uint64_t)left) break;
                limit += limit < left ? limit : left;
            }
            int64_t suffix = vec->len - prefix;
            if (unresolved >= 8 && suffix >= 8 && (dense || compared / 4 >= (uint64_t)suffix)) {
                list_set_t set;
                int spans = ray_key_spans(vec) | ray_key_spans(val);
                if (!list_set_init(&set, cells + prefix, suffix, spans)) {
                    ray_release(result);
                    return ray_error("oom", NULL);
                }
                /* Prepend every cell in reverse to probe in haystack order. */
                for (int64_t i = suffix; i-- > 0;)
                    list_set_add(&set, i, ray_key_hash(set.cells[i], spans));
                for (int64_t j = 0; j < vlen; j++) {
                    if (out[j] != NULL_I64) continue;
                    ray_t* needle = needles[j];
                    int64_t i = list_set_first(&set, needle, ray_key_hash(needle, spans));
                    /* a temporal needle: its earliest cell of any temporal type */
                    if (RAY_UNLIKELY(is_temporal(needle)) &&
                        list_set_instants(&set, needle, instant_first, &i) < 0) {
                        list_set_destroy(&set);
                        ray_release(result);
                        return ray_error("oom", NULL);
                    }
                    if (i >= 0) out[j] = prefix + i;
                    else any_null = true;
                }
                list_set_destroy(&set);
            } else if (unresolved) {
                for (int64_t j = 0; j < vlen; j++) {
                    if (out[j] != NULL_I64) continue;
                    int64_t i = prefix;
                    while (i < vec->len && !in_atom_eq(cells[i], needles[j])) i++;
                    if (i < vec->len) out[j] = i;
                    else any_null = true;
                }
            }
        } else {
            /* Fallback (LIST/mixed): per-element scalar find into the dense buffer. */
            for (int64_t j = 0; j < vlen; j++) {
                int alloc = 0;
                ray_t* ve = collection_elem(val, j, &alloc);
                if (ve && !ray_is_atom(ve) && (vec->type == RAY_LIST || ray_is_vec(vec))) {
                    /* A vector or list cell is one value to look up, not a
                     * set of needles: the first haystack cell atom_eq calls
                     * equal, which only a LIST haystack can hold (#1374).  Any
                     * other haystack (table, dict, atom) takes the per-cell
                     * find below, which raises its type error. */
                    int64_t pos = NULL_I64;
                    if (vec->type == RAY_LIST) {
                        ray_t** cells = (ray_t**)ray_data(vec);
                        for (int64_t k = 0; k < vec->len; k++)
                            if (atom_eq(cells[k], ve)) { pos = k; break; }
                    }
                    if (alloc) ray_release(ve);
                    if (pos == NULL_I64) { out[j] = NULL_I64; any_null = true; }
                    else out[j] = pos;
                    continue;
                }
                ray_t* one = ray_find_fn(vec, ve);   /* scalar → i64 atom or 0Nl */
                if (alloc) ray_release(ve);
                if (RAY_IS_ERR(one)) { ray_release(result); return one; }
                /* One cell gives one row: a cell that is itself a set of
                 * needles (a list cell over an atom haystack) is not a row. */
                if (!ray_is_atom(one)) {
                    ray_release(one); ray_release(result);
                    return ray_error("type", "find: a needle cell must be one value for this haystack, got %s",
                                     ray_type_name(ve ? ve->type : 0));
                }
                if (RAY_ATOM_IS_NULL(one)) { out[j] = NULL_I64; any_null = true; }
                else out[j] = one->i64;
                ray_release(one);
            }
        }
        if (any_null) result->attrs |= RAY_ATTR_HAS_NULLS;
        return result;
    }
    /* Typed vector: search without boxing */
    if (ray_is_vec(vec)) {
        int64_t len = vec->len;
        bool has_nulls = ray_vec_may_have_nulls(vec);
        bool val_null = RAY_ATOM_IS_NULL(val);

        /* Hash-index fast path: an integer-family, symbol, string or guid
         * needle against an indexed column of the same family
         * (ray_index_find_atom owns the type matrix).  A guid index keys
         * every row by its bytes, so the column's nulls do not matter.
         * Then the integer kernels and the typed scan (find_atom_fast). */
        int64_t pos;
        if (find_atom_fast(vec, val, span_atom_scan, IDX_SITE_FIND, &pos))
            return pos == NULL_I64 ? ray_typed_null(-RAY_I64) : make_i64(pos);

        /* A guid in a guid vector: compare the cells' bytes in place, a
         * null guid finding the first zero cell, flagged or not (GUID
         * membership and find above). */
        if (vec->type == RAY_GUID && val->type == -RAY_GUID) {
            static const uint8_t null_guid[16] = {0};
            const uint8_t* key = val->obj ? (const uint8_t*)ray_data(val->obj) : null_guid;
            const uint8_t* cells = (const uint8_t*)ray_data(vec);
            for (int64_t i = 0; i < len; i++)
                if (memcmp(cells + i * 16, key, 16) == 0) return make_i64(i);
            return ray_typed_null(-RAY_I64);
        }

        if (has_nulls) {
            for (int64_t i = 0; i < len; i++) {
                /* A null row matches only a null of its class (atom_eq),
                 * as in `in`: 0Nl is not found among dates. */
                if (ray_vec_is_null(vec, i) != val_null) continue;
                int alloc = 0;
                ray_t* elem = collection_elem(vec, i, &alloc);
                if (alloc && (!elem || RAY_IS_ERR(elem))) { ray_error_free(elem); return ray_error("oom", NULL); }   /* boxed here, owned here: never compared (#1854) */
                int eq = atom_eq(elem, val);
                if (alloc) ray_release(elem);
                if (eq) return make_i64(i);
            }
        } else {
            if (!val_null) {
                for (int64_t i = 0; i < len; i++) {
                    int alloc = 0;
                    ray_t* elem = collection_elem(vec, i, &alloc);
                    if (alloc && (!elem || RAY_IS_ERR(elem))) { ray_error_free(elem); return ray_error("oom", NULL); }   /* boxed here, owned here: never compared (#1854) */
                    int eq = atom_eq(elem, val);
                    if (alloc) ray_release(elem);
                    if (eq) return make_i64(i);
                }
            }
        }
        return ray_typed_null(-RAY_I64);
    }
    ray_t* _bx = NULL;
    vec = unbox_vec_arg(vec, &_bx);
    if (RAY_IS_ERR(vec)) return vec;
    if (!is_list(vec)) { if (_bx) ray_release(_bx); return ray_error("type", "find: vec arg must be a list, got %s", ray_type_name(vec->type)); }
    int64_t len = ray_len(vec);
    ray_t** elems = (ray_t**)ray_data(vec);
    for (int64_t i = 0; i < len; i++) {
        if (in_atom_eq(elems[i], val)) { if (_bx) ray_release(_bx); return make_i64(i); }
    }
    if (_bx) ray_release(_bx);
    return ray_typed_null(-RAY_I64); /* 0Nl = not found */
}

/* (til n) — generate integer sequence [0, 1, ..., n-1] */
static void til_fill(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    int64_t* out = (int64_t*)ctx;
    for (int64_t i = start; i < end; i++)
        out[i] = i;
}

#ifdef DEBUG
_Thread_local int64_t ray_til_made_for_test;
#endif

ray_t* ray_til_fn(ray_t* x) {
    if (!ray_is_atom(x) || x->type != -RAY_I64) return ray_error("type", "til: argument must be an i64 atom, got %s", ray_type_name(x->type));
    int64_t n = x->i64;
    if (n < 0) return ray_error("domain", "til: count must be non-negative, got %lld", (long long)n);
#ifdef DEBUG
    ray_til_made_for_test++;
#endif
    if (n == 0) return ray_vec_new(RAY_I64, 0);

    ray_t* vec = ray_vec_new(RAY_I64, n);
    if (!vec || RAY_IS_ERR(vec)) return vec;
    vec->len = n;
    int64_t* out = (int64_t*)ray_data(vec);
    ray_pool_dispatch(ray_pool_get(), til_fill, out, n);
    return vec;
}

/* Shared eager kernel — called by the OP_REVERSE executor. */
ray_t* reverse_vec_eager(ray_t* x) {
    int64_t len = x->len;
    if (len <= 1) { ray_retain(x); return x; }
    int8_t vtype = x->type;
    if (vtype == RAY_STR) {
        ray_t* result = ray_vec_new(RAY_STR, len);
        if (RAY_IS_ERR(result)) return result;
        bool has_nulls = ray_vec_may_have_nulls(x);
        if (has_nulls) {
            for (int64_t i = 0; i < len; i++) {
                if (ray_vec_is_null(x, len - 1 - i)) {
                    result = ray_str_vec_append_take(result, "", 0);
                    if (!RAY_IS_ERR(result))
                        ray_vec_set_null(result, result->len - 1, true);
                } else {
                    size_t slen;
                    const char* sp = ray_str_vec_get(x, len - 1 - i, &slen);
                    result = ray_str_vec_append_take(result, sp ? sp : "", sp ? slen : 0);
                }
                if (RAY_IS_ERR(result)) return result;
            }
        } else {
            for (int64_t i = 0; i < len; i++) {
                size_t slen;
                const char* sp = ray_str_vec_get(x, len - 1 - i, &slen);
                result = ray_str_vec_append_take(result, sp ? sp : "", sp ? slen : 0);
                if (RAY_IS_ERR(result)) return result;
            }
        }
        return result;
    }
    ray_t* result = (vtype == RAY_SYM)
        ? ray_sym_vec_new(x->attrs & RAY_SYM_W_MASK, len)
        : ray_vec_new(vtype, len);
    if (!result || RAY_IS_ERR(result)) return result ? result : ray_error("oom", NULL);
    result->len = len;
    int esz = ray_elem_size(vtype);
    if (vtype == RAY_SYM) esz = ray_sym_elem_size(vtype, x->attrs);
    char* src = (char*)ray_data(x);
    char* dst = (char*)ray_data(result);
    bool has_nulls = ray_vec_may_have_nulls(x);
    if (has_nulls) {
        for (int64_t i = 0; i < len; i++) {
            memcpy(dst + i * esz, src + (len - 1 - i) * esz, esz);
            if (ray_vec_is_null(x, len - 1 - i))
                ray_vec_set_null(result, i, true);
        }
    } else {
        for (int64_t i = 0; i < len; i++)
            memcpy(dst + i * esz, src + (len - 1 - i) * esz, esz);
    }
    /* SYM ids copied verbatim — resolve over the source domain. */
    if (vtype == RAY_SYM) ray_sym_vec_adopt_domain(result, x);
    return result;
}

typedef struct {
    ray_t*  src;
    ray_t*  dst;
    ray_pool_t* pool;
    int64_t src_off;
    int64_t dst_off;
    int     esz;
} ts_shift_ctx_t;

static inline bool ts_morsel_checkpoint(ray_pool_t* pool, int64_t local_idx) {
    return (local_idx % RAY_MORSEL_ELEMS) == 0 && pool_cancelled(pool);
}

static void ts_shift_copy_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_shift_ctx_t* c = (ts_shift_ctx_t*)vctx;
    const char* src = (const char*)ray_data(c->src) + (c->src_off + start) * c->esz;
    char* dst = (char*)ray_data(c->dst) + (c->dst_off + start) * c->esz;
    size_t esz = (size_t)c->esz;
    for (int64_t i = start; i < end; i++, src += esz, dst += esz) {
        if (ts_morsel_checkpoint(c->pool, i - start)) return;
        memcpy(dst, src, esz);
    }
}

static inline __attribute__((always_inline)) ray_t* ts_input_error(uint16_t opcode, int8_t t);
static inline int8_t ts_result_type(uint16_t opcode, int8_t t);

/* A running or moving mean (or deviation) of durations is computed in F64
 * and answered as durations: the run converts on this test. */
static inline bool ts_mean_as_timespan(uint16_t opcode, int8_t t) {
    return t == RAY_TIMESPAN &&
           (opcode == OP_AVGS || opcode == OP_MAVG || opcode == OP_MDEV);
}

/* lag and lead of a STR or LIST vector: x moved `rows` rows (1 or more)
 * back, or ahead when `lead`, as the window form moves a column
 * (win_gather_rows).  Their cells are not fixed-width, so they are
 * gathered, not copied.  A row with no source row is the empty string,
 * null, in a STR and the null value in a LIST, which has no sentinel. */
static __attribute__((noinline)) ray_t* shift_cells(ray_t* x, bool lead, int64_t rows) {
    int64_t n = x->len;
    if (n == 0) { ray_retain(x); return x; }
    ray_t* ix_hdr = NULL;
    int64_t* ix = (int64_t*)scratch_alloc(&ix_hdr, (size_t)n * sizeof(int64_t));
    if (!ix) return ray_error("oom", NULL);
    for (int64_t i = 0; i < n; i++) {
        /* rows can be any positive int64: i + rows is not formed past the end */
        int64_t src = lead ? (rows < n - i ? i + rows : -1) : i - rows;
        ix[i] = src < 0 ? 0 : src;   /* row 0 stands in, replaced below */
    }
    ray_t* out = gather_by_idx(x, ix, n);
    scratch_free(ix_hdr);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    int64_t lo = lead ? (rows < n ? n - rows : 0) : 0;      /* the rows with no source */
    int64_t hi = lead ? n : (rows < n ? rows : n);
    for (int64_t i = lo; i < hi; i++) {
        if (out->type == RAY_LIST) {
            ray_t** cells = (ray_t**)ray_data(out);
            if (cells[i]) ray_release(cells[i]);
            ray_retain(RAY_NULL_OBJ);
            cells[i] = RAY_NULL_OBJ;
        } else {
            out = ray_str_vec_set_take(out, i, "", 0);
            if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
            ray_vec_set_null(out, i, true);
        }
    }
    return out;
}

static inline __attribute__((always_inline)) ray_t* ts_alloc_like(ray_t* x) {
    ray_t* out = (x->type == RAY_SYM)
               ? ray_sym_vec_new(x->attrs & RAY_SYM_W_MASK, x->len)
               : ray_vec_new(x->type, x->len);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = x->len;
    if (x->type == RAY_SYM) ray_sym_vec_adopt_domain(out, x);
    return out;
}

static void ts_set_boundary(ray_t* out, int64_t idx) {
    if (!out || idx < 0 || idx >= out->len) return;
    switch (out->type) {
        case RAY_BOOL:
        case RAY_U8:
            ((uint8_t*)ray_data(out))[idx] = 0;
            return;
        case RAY_SYM:
            ray_write_sym(ray_data(out), idx, 0, out->type, out->attrs);
            return;
        default:
            ray_vec_set_null(out, idx, true);
            return;
    }
}

/* x moved `rows` rows (1 or more) back, or ahead when `lead`: the rows with
 * no source row are the boundary. */
static ray_t* shift_vec_eager(ray_t* x, bool lead, int64_t rows) {
    if (!x || RAY_IS_ERR(x)) return x;
    if (x->type == RAY_STR || x->type == RAY_LIST) return shift_cells(x, lead, rows);
    if (!ray_is_vec(x)) return ray_error("type", "time-series shift expects a vector input");
    if (RAY_IS_PARTED(x->type)) {
        ray_t* flat = parted_to_flat_vec(x);
        if (!flat || RAY_IS_ERR(flat)) return flat ? flat : ray_error("oom", NULL);
        ray_t* out = shift_vec_eager(flat, lead, rows);
        ray_release(flat);
        return out;
    }

    ray_t* bad = ts_input_error(lead ? OP_LEAD : OP_LAG, x->type);
    if (bad) return bad;
    int64_t n = x->len;
    ray_t* out = ts_alloc_like(x);
    if (!out || RAY_IS_ERR(out)) return out;
    if (n == 0) return out;
    if (rows >= n) {
        for (int64_t i = 0; i < n; i++) ts_set_boundary(out, i);
        return out;
    }

    int esz = (x->type == RAY_SYM)
            ? ray_sym_elem_size(x->type, x->attrs)
            : ray_elem_size(x->type);
    ray_pool_t* pool = ray_pool_get();
    ts_shift_ctx_t ctx = {
        .src = x,
        .dst = out,
        .pool = pool,
        .src_off = lead ? rows : 0,
        .dst_off = lead ? 0 : rows,
        .esz = esz
    };
    ray_pool_dispatch(pool, ts_shift_copy_fn, &ctx, n - rows);
    if (pool_cancelled(pool)) { ray_release(out); return ray_error("cancel", "interrupted"); }
    for (int64_t i = 0; i < rows; i++) ts_set_boundary(out, lead ? n - 1 - i : i);
    if (x->attrs & RAY_ATTR_HAS_NULLS) out->attrs |= RAY_ATTR_HAS_NULLS;
    return out;
}

ray_t* lag_vec_eager(ray_t* x) {
    return shift_vec_eager(x, false, 1);
}

ray_t* lead_vec_eager(ray_t* x) {
    return shift_vec_eager(x, true, 1);
}

static bool ts_delta_type(int8_t t) {
    switch (t) {
        case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
        case RAY_F32: case RAY_F64:
        case RAY_DATE: case RAY_TIME: case RAY_TIMESTAMP: case RAY_TIMESPAN:
            return true;
        default:
            return false;
    }
}

static bool ts_ratio_type(int8_t t) {
    switch (t) {
        case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
        case RAY_F32: case RAY_F64: case RAY_TIMESPAN:
            return true;
        default:
            return false;
    }
}

typedef struct {
    ray_t* src;
    ray_t* dst;
    ray_pool_t* pool;
    bool   has_nulls;
} ts_delta_ctx_t;

static void ts_deltas_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_delta_ctx_t* c = (ts_delta_ctx_t*)vctx;
    ray_t* src = c->src;
    int8_t t = src->type;
    const void* d = ray_data(src);

    if (c->dst->type == RAY_F64) {
        double* out = (double*)ray_data(c->dst);
        for (int64_t r = start + 1; r < end + 1; r++) {
            if (ts_morsel_checkpoint(c->pool, r - (start + 1))) return;
            if (c->has_nulls && (ray_vec_is_null(src, r) || ray_vec_is_null(src, r - 1))) {
                out[r] = NULL_F64;
                continue;
            }
            double cur = (t == RAY_F64) ? ((const double*)d)[r]
                       : (t == RAY_F32) ? (double)((const float*)d)[r]
                       : (double)read_col_i64(d, r, t, src->attrs);
            double prev = (t == RAY_F64) ? ((const double*)d)[r - 1]
                        : (t == RAY_F32) ? (double)((const float*)d)[r - 1]
                        : (double)read_col_i64(d, r - 1, t, src->attrs);
            out[r] = ray_f64_fin(cur - prev);
        }
    } else if (t == RAY_TIME) {
        /* a TIME difference is a TIMESPAN: milliseconds as nanoseconds */
        const int32_t* s = d;
        int64_t* out = ray_data(c->dst);
        for (int64_t r = start + 1; r < end + 1; r++) {
            if (ts_morsel_checkpoint(c->pool, r - (start + 1))) return;
            out[r] = c->has_nulls && (s[r] == NULL_I32 || s[r - 1] == NULL_I32) ? NULL_I64
                   : ((int64_t)s[r] - s[r - 1]) * INT64_C(1000000);
        }
    } else {
        /* the lane of the result: 8 bytes, or 4 for a DATE difference */
        void* out = ray_data(c->dst);
        int8_t ot = c->dst->type;
        int64_t null_v = ot == RAY_I32 ? (int64_t)NULL_I32 : NULL_I64;
        for (int64_t r = start + 1; r < end + 1; r++) {
            if (ts_morsel_checkpoint(c->pool, r - (start + 1))) return;
            if (c->has_nulls && (ray_vec_is_null(src, r) || ray_vec_is_null(src, r - 1))) {
                write_col_i64(out, r, null_v, ot, c->dst->attrs);
                continue;
            }
            int64_t cur = read_col_i64(d, r, t, src->attrs);
            int64_t prev = read_col_i64(d, r - 1, t, src->attrs);
            write_col_i64(out, r, (int64_t)((uint64_t)cur - (uint64_t)prev), ot, c->dst->attrs);
        }
    }
}

ray_t* deltas_vec_eager(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x;
    if (!ray_is_vec(x)) return ray_error("type", "deltas expects a vector input");
    if (RAY_IS_PARTED(x->type)) {
        ray_t* flat = parted_to_flat_vec(x);
        if (!flat || RAY_IS_ERR(flat)) return flat ? flat : ray_error("oom", NULL);
        ray_t* out = deltas_vec_eager(flat);
        ray_release(flat);
        return out;
    }
    ray_t* bad = ts_input_error(OP_DELTAS, x->type);
    if (bad) return bad;

    int64_t n = x->len;
    int8_t out_type = deltas_out_type(x->type);
    ray_t* out = ray_vec_new(out_type, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    if (n == 0) return out;
    out->attrs |= RAY_ATTR_HAS_NULLS;
    if (out_type == RAY_F64) ((double*)ray_data(out))[0] = NULL_F64;
    else write_col_i64(ray_data(out), 0, out_type == RAY_I32 ? (int64_t)NULL_I32 : NULL_I64,
                       out_type, out->attrs);
    if (n == 1) return out;

    ray_pool_t* pool = ray_pool_get();
    ts_delta_ctx_t ctx = {
        .src = x,
        .dst = out,
        .pool = pool,
        .has_nulls = ray_vec_may_have_nulls(x)
    };
    ray_pool_dispatch(pool, ts_deltas_fn, &ctx, n - 1);
    if (pool_cancelled(pool)) { ray_release(out); return ray_error("cancel", "interrupted"); }
    return out;
}

typedef struct {
    ray_t* src;
    ray_t* dst;
    ray_pool_t* pool;
    bool   has_nulls;
} ts_ratio_ctx_t;

static void ts_ratios_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_ratio_ctx_t* c = (ts_ratio_ctx_t*)vctx;
    ray_t* src = c->src;
    int8_t t = src->type;
    const void* d = ray_data(src);
    double* out = (double*)ray_data(c->dst);

    for (int64_t r = start + 1; r < end + 1; r++) {
        if (ts_morsel_checkpoint(c->pool, r - (start + 1))) return;
        if (c->has_nulls && (ray_vec_is_null(src, r) || ray_vec_is_null(src, r - 1))) {
            out[r] = NULL_F64;
            continue;
        }
        double cur = (t == RAY_F64) ? ((const double*)d)[r]
                   : (t == RAY_F32) ? (double)((const float*)d)[r]
                   : (double)read_col_i64(d, r, t, src->attrs);
        double prev = (t == RAY_F64) ? ((const double*)d)[r - 1]
                    : (t == RAY_F32) ? (double)((const float*)d)[r - 1]
                    : (double)read_col_i64(d, r - 1, t, src->attrs);
        out[r] = (prev != 0.0) ? ray_f64_fin(cur / prev) : NULL_F64;
    }
}

ray_t* ratios_vec_eager(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x;
    if (!ray_is_vec(x)) return ray_error("type", "ratios expects a vector input");
    if (RAY_IS_PARTED(x->type)) {
        ray_t* flat = parted_to_flat_vec(x);
        if (!flat || RAY_IS_ERR(flat)) return flat ? flat : ray_error("oom", NULL);
        ray_t* out = ratios_vec_eager(flat);
        ray_release(flat);
        return out;
    }
    ray_t* bad = ts_input_error(OP_RATIOS, x->type);
    if (bad) return bad;

    int64_t n = x->len;
    ray_t* out = ray_vec_new(ts_result_type(OP_RATIOS, x->type), n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    if (n == 0) return out;
    out->attrs |= RAY_ATTR_HAS_NULLS;
    ((double*)ray_data(out))[0] = NULL_F64;
    if (n == 1) return out;

    ray_pool_t* pool = ray_pool_get();
    ts_ratio_ctx_t ctx = {
        .src = x,
        .dst = out,
        .pool = pool,
        .has_nulls = ray_vec_may_have_nulls(x)
    };
    ray_pool_dispatch(pool, ts_ratios_fn, &ctx, n - 1);
    if (pool_cancelled(pool)) { ray_release(out); return ray_error("cancel", "interrupted"); }
    return out;
}

typedef struct {
    int64_t first_nonnull; /* offset inside block, -1 when the block is all null */
    uint8_t has_last;
    uint8_t last[16];
} ts_fill_summary_t;

typedef struct {
    ray_t* src;
    ray_t* dst;
    ray_pool_t* pool;
    ts_fill_summary_t* summary;
    ts_fill_summary_t* carry;
    int64_t nblocks;
    int esz;
} ts_fill_ctx_t;

static void ts_fills_pass1_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_fill_ctx_t* c = (ts_fill_ctx_t*)vctx;
    const char* src = (const char*)ray_data(c->src);
    char* dst = (char*)ray_data(c->dst);
    size_t esz = (size_t)c->esz;

    for (int64_t b = start; b < end; b++) {
        int64_t lo = b * RAY_MORSEL_ELEMS;
        int64_t hi = lo + RAY_MORSEL_ELEMS;
        if (hi > c->src->len) hi = c->src->len;

        ts_fill_summary_t s = { .first_nonnull = -1, .has_last = 0 };
        uint8_t last[16] = {0};
        bool have = false;

        for (int64_t r = lo; r < hi; r++) {
            if (ts_morsel_checkpoint(c->pool, r - lo)) return;
            char* out_cell = dst + (size_t)r * esz;
            const char* in_cell = src + (size_t)r * esz;
            if (ray_vec_is_null(c->src, r)) {
                if (have) memcpy(out_cell, last, esz);
                else      ray_vec_set_null(c->dst, r, true);
                continue;
            }
            memcpy(out_cell, in_cell, esz);
            memcpy(last, in_cell, esz);
            have = true;
            if (s.first_nonnull < 0) s.first_nonnull = r - lo;
        }

        if (have) {
            s.has_last = 1;
            memcpy(s.last, last, esz);
        }
        c->summary[b] = s;
    }
}

static void ts_fills_pass2_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_fill_ctx_t* c = (ts_fill_ctx_t*)vctx;
    char* dst = (char*)ray_data(c->dst);
    size_t esz = (size_t)c->esz;

    for (int64_t b = start; b < end; b++) {
        ts_fill_summary_t carry = c->carry[b];
        if (!carry.has_last) continue;

        int64_t lo = b * RAY_MORSEL_ELEMS;
        int64_t hi = lo + RAY_MORSEL_ELEMS;
        if (hi > c->dst->len) hi = c->dst->len;
        int64_t first = c->summary[b].first_nonnull;
        int64_t stop = first >= 0 ? lo + first : hi;

        for (int64_t r = lo; r < stop; r++) {
            if (ts_morsel_checkpoint(c->pool, r - lo)) return;
            memcpy(dst + (size_t)r * esz, carry.last, esz);
        }
    }
}

ray_t* fills_vec_eager(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x;
    if (!ray_is_vec(x)) return ray_error("type", "fills expects a vector input");
    if (RAY_IS_PARTED(x->type)) {
        ray_t* flat = parted_to_flat_vec(x);
        if (!flat || RAY_IS_ERR(flat)) return flat ? flat : ray_error("oom", NULL);
        ray_t* out = fills_vec_eager(flat);
        ray_release(flat);
        return out;
    }
    if (x->type == RAY_SYM || x->type == RAY_STR ||
        x->type == RAY_BOOL || x->type == RAY_U8 ||
        (!ray_vec_may_have_nulls(x) && !(x->attrs & RAY_ATTR_SLICE))) {
        ray_retain(x);
        return x;
    }

    int64_t n = x->len;
    ray_t* out = ts_alloc_like(x);
    if (!out || RAY_IS_ERR(out)) return out;
    if (n == 0) return out;

    int64_t nblocks = (n + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS;
    ray_t* summary_hdr = NULL;
    ray_t* carry_hdr = NULL;
    ts_fill_summary_t* summary = (ts_fill_summary_t*)scratch_calloc(&summary_hdr, (size_t)nblocks * sizeof(ts_fill_summary_t));
    ts_fill_summary_t* carry = (ts_fill_summary_t*)scratch_calloc(&carry_hdr, (size_t)nblocks * sizeof(ts_fill_summary_t));
    if (!summary || !carry) {
        if (summary_hdr) scratch_free(summary_hdr);
        if (carry_hdr) scratch_free(carry_hdr);
        ray_release(out);
        return ray_error("oom", NULL);
    }

    int esz = (x->type == RAY_SYM) ? ray_sym_elem_size(x->type, x->attrs) : ray_elem_size(x->type);
    ray_pool_t* pool = ray_pool_get();
    ts_fill_ctx_t ctx = {
        .src = x, .dst = out, .pool = pool,
        .summary = summary, .carry = carry,
        .nblocks = nblocks, .esz = esz
    };
    ray_pool_dispatch(pool, ts_fills_pass1_fn, &ctx, nblocks);
    if (pool_cancelled(pool)) {
        scratch_free(summary_hdr); scratch_free(carry_hdr); ray_release(out);
        return ray_error("cancel", "interrupted");
    }

    ts_fill_summary_t csum = { .first_nonnull = -1, .has_last = 0 };
    for (int64_t b = 0; b < nblocks; b++) {
        if ((b & 1023) == 0 && pool_cancelled(pool)) {
            scratch_free(summary_hdr); scratch_free(carry_hdr); ray_release(out);
            return ray_error("cancel", "interrupted");
        }
        carry[b] = csum;
        if (summary[b].has_last) csum = summary[b];
    }

    ray_pool_dispatch(pool, ts_fills_pass2_fn, &ctx, nblocks);
    if (pool_cancelled(pool)) {
        scratch_free(summary_hdr); scratch_free(carry_hdr); ray_release(out);
        return ray_error("cancel", "interrupted");
    }
    scratch_free(summary_hdr);
    scratch_free(carry_hdr);
    return out;
}

typedef struct {
    uint8_t seen;
    bool emitted_null;  /* summary slot reused after carry calculation */
    bool overflowed;    /* avgs: a mean of non-null rows came out null */
    int64_t count;
    uint64_t acc_i;
    double acc_f;
    int64_t min_i;
    int64_t max_i;
    double min_f;
    double max_f;
} ts_run_state_t;

typedef struct {
    ray_t* src;
    ray_t* dst;
    ray_pool_t* pool;
    ts_run_state_t* summary;
    ts_run_state_t* carry;
    uint16_t opcode;
    bool is_float;
    bool has_nulls;
    int64_t nblocks;
    bool track_i64_nulls;
    double scale;       /* avgs rescue: 2^-k applied to every value */
    double unscale;     /* 2^k */
} ts_run_ctx_t;

static bool ts_numeric_type(int8_t t) {
    switch (t) {
        case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
        case RAY_F32: case RAY_F64:
            return true;
        default:
            return false;
    }
}

static bool ts_running_type(uint16_t opcode, int8_t t) {
    if (opcode == OP_MINS || opcode == OP_MAXS) {
        return ts_numeric_type(t) || t == RAY_DATE || t == RAY_TIME ||
               t == RAY_TIMESTAMP || t == RAY_TIMESPAN;
    }
    if (opcode == OP_SUMS) return ts_numeric_type(t) || t == RAY_TIMESPAN;
    if (opcode == OP_AVGS) return ts_numeric_type(t) || t == RAY_TIMESPAN;
    return ts_numeric_type(t);
}

static int8_t ts_running_out_type(uint16_t opcode, int8_t t) {
    switch (opcode) {
        case OP_AVGS:
            return RAY_F64;
        case OP_SUMS:
            return (t == RAY_F64 || t == RAY_F32) ? RAY_F64 : scan_int_out_type(t);
        case OP_PRDS:
            return (t == RAY_F64 || t == RAY_F32) ? RAY_F64 : RAY_I64;
        case OP_MINS:
        case OP_MAXS:
            return t;
        default:
            return RAY_I64;
    }
}

static const char* ts_running_name(uint16_t opcode) {
    switch (opcode) {
        case OP_SUMS: return "sums";
        case OP_AVGS: return "avgs";
        case OP_MINS: return "mins";
        case OP_MAXS: return "maxs";
        case OP_PRDS: return "prds";
        default:      return "running";
    }
}

static void ts_run_init(ts_run_state_t* s, uint16_t opcode) {
    memset(s, 0, sizeof(*s));
    if (opcode == OP_PRDS) {
        s->acc_i = 1;
        s->acc_f = 1.0;
    }
}

static double ts_read_as_f64(ray_t* src, int64_t row) {
    const void* d = ray_data(src);
    if (src->type == RAY_F64) return ((const double*)d)[row];
    if (src->type == RAY_F32) return (double)((const float*)d)[row];
    return (double)read_col_i64(d, row, src->type, src->attrs);
}

static int64_t ts_read_as_i64(ray_t* src, int64_t row) {
    return read_col_i64(ray_data(src), row, src->type, src->attrs);
}

/* A value scaled by a power of two for an overflow rescue pass (#1548).
 * The product goes through a volatile: release builds permit reassociation,
 * and summing x*s as (sum x)*s would bring back the very overflow the scale
 * avoids.  For the same reason a rescued mean is formed as
 * (sum / count) * 2^k with the quotient held in a volatile. */
static inline double ts_scaled(double v, double scale) {
    volatile double sv = v * scale;
    return sv;
}

static void ts_run_update(ts_run_state_t* s, ray_t* src, int64_t row,
                          uint16_t opcode, bool is_float) {
    if (is_float) {
        double v = ts_read_as_f64(src, row);
        switch (opcode) {
            case OP_SUMS: s->acc_f += v; break;
            case OP_PRDS: s->acc_f *= v; break;
            case OP_AVGS: s->acc_f += v; s->count++; s->seen = 1; break;
            case OP_MINS:
                if (!s->seen || v < s->min_f) s->min_f = v;
                s->seen = 1;
                break;
            case OP_MAXS:
                if (!s->seen || v > s->max_f) s->max_f = v;
                s->seen = 1;
                break;
        }
        return;
    }

    int64_t v = ts_read_as_i64(src, row);
    switch (opcode) {
        case OP_SUMS: s->acc_i += (uint64_t)v; break;
        case OP_PRDS: s->acc_i *= (uint64_t)v; break;
        case OP_AVGS: s->acc_f += (double)v; s->count++; s->seen = 1; break;
        case OP_MINS:
            if (!s->seen || v < s->min_i) s->min_i = v;
            s->seen = 1;
            break;
        case OP_MAXS:
            if (!s->seen || v > s->max_i) s->max_i = v;
            s->seen = 1;
            break;
    }
}

static void ts_run_combine(ts_run_state_t* dst, const ts_run_state_t* src,
                           uint16_t opcode, bool is_float) {
    switch (opcode) {
        case OP_SUMS:
            if (is_float) dst->acc_f += src->acc_f;
            else          dst->acc_i += src->acc_i;
            return;
        case OP_PRDS:
            if (is_float) dst->acc_f *= src->acc_f;
            else          dst->acc_i *= src->acc_i;
            return;
        case OP_AVGS:
            dst->acc_f += src->acc_f;
            dst->count += src->count;
            if (dst->count > 0) dst->seen = 1;
            return;
        case OP_MINS:
            if (!src->seen) return;
            if (is_float) {
                if (!dst->seen || src->min_f < dst->min_f) dst->min_f = src->min_f;
            } else {
                if (!dst->seen || src->min_i < dst->min_i) dst->min_i = src->min_i;
            }
            dst->seen = 1;
            return;
        case OP_MAXS:
            if (!src->seen) return;
            if (is_float) {
                if (!dst->seen || src->max_f > dst->max_f) dst->max_f = src->max_f;
            } else {
                if (!dst->seen || src->max_i > dst->max_i) dst->max_i = src->max_i;
            }
            dst->seen = 1;
            return;
    }
}

/* Write one running result; true when the cell written is a null.  Runs on
 * pool workers, so a null goes into the payload only (par_set_null) and the
 * caller publishes HAS_NULLS after the join.  An F64 total or product that
 * overflows is mapped to 0Nf, and an I64/TIMESPAN one that wraps onto
 * INT64_MIN is the null sentinel: both are nulls produced from non-null
 * inputs (#1167). */
static bool ts_run_write(ray_t* out, int64_t row, const ts_run_state_t* s,
                         uint16_t opcode, bool is_float) {
    void* d = ray_data(out);
    switch (opcode) {
        case OP_SUMS:
        case OP_PRDS:
            if (out->type == RAY_F64) {
                double v = ray_f64_fin(s->acc_f);
                ((double*)d)[row] = v;
                return v != v;
            }
            ((int64_t*)d)[row] = (int64_t)s->acc_i;
            return s->acc_i == (uint64_t)NULL_I64;
        case OP_AVGS: {
            if (s->count <= 0) return par_set_null(out, row);
            double v = ray_f64_fin(s->acc_f / (double)s->count);
            ((double*)d)[row] = v;
            return v != v;
        }
        case OP_MINS:
            if (!s->seen) return par_set_null(out, row);
            if (out->type == RAY_F32) ((float*)d)[row] = isfinite(s->min_f) ? (float)s->min_f : NULL_F32;
            else if (is_float) ((double*)d)[row] = ray_f64_fin(s->min_f);
            else write_col_i64(d, row, s->min_i, out->type, out->attrs);
            return false;
        case OP_MAXS:
            if (!s->seen) return par_set_null(out, row);
            if (out->type == RAY_F32) ((float*)d)[row] = isfinite(s->max_f) ? (float)s->max_f : NULL_F32;
            else if (is_float) ((double*)d)[row] = ray_f64_fin(s->max_f);
            else write_col_i64(d, row, s->max_i, out->type, out->attrs);
            return false;
    }
    return false;
}

static void ts_running_summary_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_run_ctx_t* c = (ts_run_ctx_t*)vctx;
    for (int64_t b = start; b < end; b++) {
        int64_t lo = b * RAY_MORSEL_ELEMS;
        int64_t hi = lo + RAY_MORSEL_ELEMS;
        if (hi > c->src->len) hi = c->src->len;

        ts_run_state_t s;
        ts_run_init(&s, c->opcode);
        for (int64_t r = lo; r < hi; r++) {
            if (ts_morsel_checkpoint(c->pool, r - lo)) return;
            if (c->has_nulls && ray_vec_is_null(c->src, r)) continue;
            ts_run_update(&s, c->src, r, c->opcode, c->is_float);
        }
        c->summary[b] = s;
    }
}

/* One morsel, starting with its global carry. ray_data resolves slice offsets;
 * has_nulls is the hint from the underlying vector. */
static inline bool ts_emit_i64_prefix(ts_run_ctx_t* c, int64_t lo, int64_t hi,
                                      uint64_t acc, bool product) {
    const int64_t* src = ray_data(c->src);
    int64_t* dst = ray_data(c->dst);
    bool has_nulls = c->has_nulls;
    bool emitted_null = false;
    for (int64_t r = lo; r < hi; r++) {
        int64_t v = src[r];
        if (!has_nulls || v != NULL_I64)
            acc = product ? acc * (uint64_t)v : acc + (uint64_t)v;
        dst[r] = (int64_t)acc;
        emitted_null |= acc == (uint64_t)NULL_I64;
    }
    return emitted_null;
}

static void ts_running_emit_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_run_ctx_t* c = (ts_run_ctx_t*)vctx;
    for (int64_t b = start; b < end; b++) {
        int64_t lo = b * RAY_MORSEL_ELEMS;
        int64_t hi = lo + RAY_MORSEL_ELEMS;
        if (hi > c->src->len) hi = c->src->len;

        if (c->track_i64_nulls && c->src->type == RAY_I64) {
            /* Exactly one morsel: the only row checkpoint is at lo. */
            if (ts_morsel_checkpoint(c->pool, 0)) return;
            uint64_t acc = c->carry[b].acc_i;
            c->summary[b].emitted_null = c->opcode == OP_PRDS
                ? ts_emit_i64_prefix(c, lo, hi, acc, true)
                : ts_emit_i64_prefix(c, lo, hi, acc, false);
            continue;
        }
        ts_run_state_t s = c->carry[b];
        bool emitted_null = false;
        bool overflowed = false;
        for (int64_t r = lo; r < hi; r++) {
            if (ts_morsel_checkpoint(c->pool, r - lo)) return;
            if (!(c->has_nulls && ray_vec_is_null(c->src, r)))
                ts_run_update(&s, c->src, r, c->opcode, c->is_float);
            bool null = ts_run_write(c->dst, r, &s, c->opcode, c->is_float);
            emitted_null |= null;
            overflowed |= null && c->opcode == OP_AVGS && s.count > 0;
        }
        c->summary[b].emitted_null = emitted_null;
        c->summary[b].overflowed = overflowed;
    }
}

/* The avgs rescue (#1548).  A running mean is the running sum over the
 * count, and once the sum overflows every later mean is lost although the
 * mean itself is finite: (avgs [1e308 1e308 1.0]) is 1e308 1e308 6.7e307.
 * When that happens the scan runs again on the values scaled by 2^-k, with
 * 2^k at least twice the row count, where no sum of the scaled values can
 * overflow, and rewrites only the means that were lost.  The scaling is a
 * power of two, so it is exact except in the subnormal range, which cannot
 * matter next to a sum that overflowed. */
static void ts_avgs_rescue_summary_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_run_ctx_t* c = (ts_run_ctx_t*)vctx;
    for (int64_t b = start; b < end; b++) {
        int64_t lo = b * RAY_MORSEL_ELEMS;
        int64_t hi = lo + RAY_MORSEL_ELEMS;
        if (hi > c->src->len) hi = c->src->len;
        if (pool_cancelled(c->pool)) return;
        double acc = 0.0;
        int64_t count = 0;
        for (int64_t r = lo; r < hi; r++) {
            if (c->has_nulls && ray_vec_is_null(c->src, r)) continue;
            acc += ts_scaled(ts_read_as_f64(c->src, r), c->scale);
            count++;
        }
        c->summary[b].acc_f = acc;
        c->summary[b].count = count;
    }
}

static void ts_avgs_rescue_emit_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_run_ctx_t* c = (ts_run_ctx_t*)vctx;
    double* out = (double*)ray_data(c->dst);
    for (int64_t b = start; b < end; b++) {
        int64_t lo = b * RAY_MORSEL_ELEMS;
        int64_t hi = lo + RAY_MORSEL_ELEMS;
        if (hi > c->src->len) hi = c->src->len;
        if (pool_cancelled(c->pool)) return;
        double acc = c->carry[b].acc_f;
        int64_t count = c->carry[b].count;
        bool emitted_null = false;
        for (int64_t r = lo; r < hi; r++) {
            if (!(c->has_nulls && ray_vec_is_null(c->src, r))) {
                acc += ts_scaled(ts_read_as_f64(c->src, r), c->scale);
                count++;
            }
            if (count > 0 && out[r] != out[r]) {
                /* Divide before unscaling; see ts_scaled. */
                volatile double scaled_mean = acc / (double)count;
                out[r] = ray_f64_fin(scaled_mean * c->unscale);
            }
            emitted_null |= out[r] != out[r];
        }
        c->summary[b].emitted_null = emitted_null;
    }
}

/* false if cancelled */
static bool ts_avgs_rescue(ts_run_ctx_t* c) {
    int k = 1;
    while (k < 64 && ((int64_t)1 << (k - 1)) < c->src->len) k++;
    c->scale = ldexp(1.0, -k);
    c->unscale = ldexp(1.0, k);
    ray_pool_dispatch(c->pool, ts_avgs_rescue_summary_fn, c, c->nblocks);
    if (pool_cancelled(c->pool)) return false;
    double acc = 0.0;
    int64_t count = 0;
    for (int64_t b = 0; b < c->nblocks; b++) {
        c->carry[b].acc_f = acc;
        c->carry[b].count = count;
        acc += c->summary[b].acc_f;
        count += c->summary[b].count;
    }
    ray_pool_dispatch(c->pool, ts_avgs_rescue_emit_fn, c, c->nblocks);
    return !pool_cancelled(c->pool);
}

/* A running op's result over `x`, from the buffer it computed: the
 * running mean of durations is computed in F64 and answered as durations.
 * Every return of running_vec_eager goes through it, the empty input's
 * too, so the type never depends on the length (#2067). */
static inline ray_t* running_result(ray_t* out, uint16_t opcode, ray_t* x) {
    return ts_mean_as_timespan(opcode, x->type) ? ray_timespan_of_f64_vec(out) : out;
}

ray_t* running_vec_eager(ray_t* x, uint16_t opcode) {
    if (!x || RAY_IS_ERR(x)) return x;
    if (!ray_is_vec(x)) return ray_error("type", "%s expects a vector input", ts_running_name(opcode));
    if (RAY_IS_PARTED(x->type)) {
        ray_t* flat = parted_to_flat_vec(x);
        if (!flat || RAY_IS_ERR(flat)) return flat ? flat : ray_error("oom", NULL);
        ray_t* out = running_vec_eager(flat, opcode);
        ray_release(flat);
        return out;
    }
    ray_t* bad = ts_input_error(opcode, x->type);
    if (bad) return bad;

    int64_t n = x->len;
    int8_t out_type = ts_running_out_type(opcode, x->type);
    ray_t* out = ray_vec_new(out_type, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    if (n == 0) return running_result(out, opcode, x);

    int64_t nblocks = (n + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS;
    ray_t* summary_hdr = NULL;
    ray_t* carry_hdr = NULL;
    ts_run_state_t* summary = (ts_run_state_t*)scratch_calloc(&summary_hdr, (size_t)nblocks * sizeof(ts_run_state_t));
    ts_run_state_t* carry = (ts_run_state_t*)scratch_calloc(&carry_hdr, (size_t)nblocks * sizeof(ts_run_state_t));
    if (!summary || !carry) {
        if (summary_hdr) scratch_free(summary_hdr);
        if (carry_hdr) scratch_free(carry_hdr);
        ray_release(out);
        return ray_error("oom", NULL);
    }

    ray_pool_t* pool = ray_pool_get();
    ts_run_ctx_t ctx = {
        .src = x, .dst = out, .pool = pool,
        .summary = summary, .carry = carry,
        .opcode = opcode,
        .track_i64_nulls = out_type == RAY_I64 && (opcode == OP_SUMS || opcode == OP_PRDS),
        .is_float = (x->type == RAY_F64 || x->type == RAY_F32),
        .has_nulls = ray_vec_may_have_nulls(x),
        .nblocks = nblocks
    };

    ray_pool_dispatch(pool, ts_running_summary_fn, &ctx, nblocks);
    if (pool_cancelled(pool)) {
        scratch_free(summary_hdr); scratch_free(carry_hdr); ray_release(out);
        return ray_error("cancel", "interrupted");
    }

    ts_run_state_t csum;
    ts_run_init(&csum, opcode);
    for (int64_t b = 0; b < nblocks; b++) {
        if ((b & 1023) == 0 && pool_cancelled(pool)) {
            scratch_free(summary_hdr); scratch_free(carry_hdr); ray_release(out);
            return ray_error("cancel", "interrupted");
        }
        carry[b] = csum;
        ts_run_combine(&csum, &summary[b], opcode, ctx.is_float);
    }

    ray_pool_dispatch(pool, ts_running_emit_fn, &ctx, nblocks);
    if (pool_cancelled(pool)) {
        scratch_free(summary_hdr); scratch_free(carry_hdr); ray_release(out);
        return ray_error("cancel", "interrupted");
    }
    if (opcode == OP_AVGS) {
        bool overflowed = false;
        for (int64_t b = 0; b < nblocks && !overflowed; b++)
            overflowed = summary[b].overflowed;
        if (overflowed && !ts_avgs_rescue(&ctx)) {
            scratch_free(summary_hdr); scratch_free(carry_hdr); ray_release(out);
            return ray_error("cancel", "interrupted");
        }
    }
    /* Only the joining thread publishes the vector-wide null hint. */
    for (int64_t b = 0; b < nblocks; b++) {
        if (summary[b].emitted_null) {
            out->attrs |= RAY_ATTR_HAS_NULLS;
            break;
        }
    }
    scratch_free(summary_hdr);
    scratch_free(carry_hdr);
    return running_result(out, opcode, x);
}

static bool ts_cell_equal(ray_t* x, int64_t a, int64_t b) {
    bool an = ray_vec_is_null(x, a);
    bool bn = ray_vec_is_null(x, b);
    if (an || bn) return an == bn;

    const void* d = ray_data(x);
    switch (x->type) {
        case RAY_BOOL:
        case RAY_U8:
            return ((const uint8_t*)d)[a] == ((const uint8_t*)d)[b];
        case RAY_I16:
            return ((const int16_t*)d)[a] == ((const int16_t*)d)[b];
        case RAY_I32:
        case RAY_DATE:
        case RAY_TIME:
            return ((const int32_t*)d)[a] == ((const int32_t*)d)[b];
        case RAY_I64:
        case RAY_TIMESPAN:
        case RAY_TIMESTAMP:
            return ((const int64_t*)d)[a] == ((const int64_t*)d)[b];
        case RAY_F32:
            return ((const float*)d)[a] == ((const float*)d)[b];
        case RAY_F64:
            return ((const double*)d)[a] == ((const double*)d)[b];
        case RAY_SYM:
            return read_col_i64(d, a, x->type, x->attrs) == read_col_i64(d, b, x->type, x->attrs);
        case RAY_GUID:
            return memcmp((const uint8_t*)d + a * 16, (const uint8_t*)d + b * 16, 16) == 0;
        case RAY_STR: {
            size_t al = 0, bl = 0;
            const char* ap = ray_str_vec_get(x, a, &al);
            const char* bp = ray_str_vec_get(x, b, &bl);
            return al == bl && (!al || (ap && bp && memcmp(ap, bp, al) == 0));
        }
        default:
            return false;
    }
}

typedef struct {
    ray_t* src;
    ray_t* dst;
    ray_pool_t* pool;
} ts_differ_ctx_t;

static void ts_differ_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_differ_ctx_t* c = (ts_differ_ctx_t*)vctx;
    uint8_t* out = (uint8_t*)ray_data(c->dst);
    for (int64_t r = start + 1; r < end + 1; r++) {
        if (ts_morsel_checkpoint(c->pool, r - (start + 1))) return;
        out[r] = ts_cell_equal(c->src, r, r - 1) ? 0 : 1;
    }
}

ray_t* differ_vec_eager(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x;
    if (!ray_is_vec(x)) return ray_error("type", "differ expects a vector input");
    if (RAY_IS_PARTED(x->type)) {
        ray_t* flat = parted_to_flat_vec(x);
        if (!flat || RAY_IS_ERR(flat)) return flat ? flat : ray_error("oom", NULL);
        ray_t* out = differ_vec_eager(flat);
        ray_release(flat);
        return out;
    }

    int64_t n = x->len;
    ray_t* out = ray_vec_new(ts_result_type(OP_DIFFER, x->type), n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    if (n == 0) return out;
    ((uint8_t*)ray_data(out))[0] = 1;
    if (n == 1) return out;

    ray_pool_t* pool = ray_pool_get();
    ts_differ_ctx_t ctx = { .src = x, .dst = out, .pool = pool };
    ray_pool_dispatch(pool, ts_differ_fn, &ctx, n - 1);
    if (pool_cancelled(pool)) { ray_release(out); return ray_error("cancel", "interrupted"); }
    return out;
}

/* The prefix route serves the integer msum and mcount: their prefix sums
 * are exact (modular for msum), so a window is the difference of two
 * prefixes.  The F64 msum and mavg take the block route below (#1548). */
typedef struct {
    uint64_t sum_i;
    int64_t  count;
} ts_mprefix_state_t;

typedef struct {
    ray_t* src;
    ray_t* dst;
    ray_pool_t* pool;
    uint64_t* prefix_i;
    int64_t* prefix_count;
    ts_mprefix_state_t* summary;
    ts_mprefix_state_t* carry;
    uint16_t opcode;
    bool has_nulls;
    int64_t window;
    _Atomic(bool) emitted_null;  /* a task wrote a null; published after the join */
} ts_mprefix_ctx_t;

static const char* ts_moving_name(uint16_t opcode) {
    switch (opcode) {
        case OP_MSUM:   return "msum";
        case OP_MAVG:   return "mavg";
        case OP_MMIN:   return "mmin";
        case OP_MMAX:   return "mmax";
        case OP_MCOUNT: return "mcount";
        case OP_MVAR:   return "mvar";
        case OP_MDEV:   return "mdev";
        default:        return "moving";
    }
}

static bool ts_moving_type(uint16_t opcode, int8_t t) {
    switch (opcode) {
        case OP_MCOUNT:
            return true;
        case OP_MMIN:
        case OP_MMAX:
            return ts_numeric_type(t) || t == RAY_DATE || t == RAY_TIME ||
                   t == RAY_TIMESTAMP || t == RAY_TIMESPAN;
        case OP_MSUM:
        case OP_MAVG:
        case OP_MDEV:
            return ts_numeric_type(t) || t == RAY_TIMESPAN;
        case OP_MVAR:
            return ts_numeric_type(t);
        default:
            return ts_numeric_type(t);
    }
}

static int8_t ts_moving_out_type(uint16_t opcode, int8_t t) {
    switch (opcode) {
        case OP_MCOUNT:
            return RAY_I64;
        case OP_MAVG:
        case OP_MVAR:
        case OP_MDEV:
            return RAY_F64;
        case OP_MSUM:
            return (t == RAY_F64 || t == RAY_F32) ? RAY_F64 : scan_int_out_type(t);
        case OP_MMIN:
        case OP_MMAX:
            return t;
        default:
            return RAY_I64;
    }
}

static bool ts_size_overflows(int64_t n, size_t esz) {
    return n < 0 || (uint64_t)n > ((uint64_t)SIZE_MAX / (uint64_t)esz);
}

static void ts_mprefix_scan_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_mprefix_ctx_t* c = (ts_mprefix_ctx_t*)vctx;
    for (int64_t b = start; b < end; b++) {
        int64_t lo = b * RAY_MORSEL_ELEMS;
        int64_t hi = lo + RAY_MORSEL_ELEMS;
        if (hi > c->src->len) hi = c->src->len;

        uint64_t sum_i = 0;
        int64_t count = 0;
        for (int64_t r = lo; r < hi; r++) {
            if (ts_morsel_checkpoint(c->pool, r - lo)) return;
            bool nn = !(c->has_nulls && ray_vec_is_null(c->src, r));
            if (nn) {
                if (c->prefix_i) sum_i += (uint64_t)ts_read_as_i64(c->src, r);
                count++;
            }
            if (c->prefix_i)      c->prefix_i[r + 1] = sum_i;
            if (c->prefix_count)  c->prefix_count[r + 1] = count;
        }
        c->summary[b] = (ts_mprefix_state_t){ .sum_i = sum_i, .count = count };
    }
}

static void ts_mprefix_adjust_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_mprefix_ctx_t* c = (ts_mprefix_ctx_t*)vctx;
    for (int64_t b = start; b < end; b++) {
        int64_t lo = b * RAY_MORSEL_ELEMS;
        int64_t hi = lo + RAY_MORSEL_ELEMS;
        if (hi > c->src->len) hi = c->src->len;
        ts_mprefix_state_t carry = c->carry[b];

        for (int64_t r = lo; r < hi; r++) {
            if (ts_morsel_checkpoint(c->pool, r - lo)) return;
            if (c->prefix_i)      c->prefix_i[r + 1] += carry.sum_i;
            if (c->prefix_count)  c->prefix_count[r + 1] += carry.count;
        }
    }
}

static void ts_mprefix_emit_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_mprefix_ctx_t* c = (ts_mprefix_ctx_t*)vctx;
    void* out = ray_data(c->dst);
    bool emitted_null = false;
    for (int64_t r = start; r < end; r++) {
        if (ts_morsel_checkpoint(c->pool, r - start)) break;
        int64_t lo = (r >= c->window - 1) ? (r - c->window + 1) : 0;
        int64_t hi = r + 1;
        switch (c->opcode) {
            case OP_MCOUNT:
                ((int64_t*)out)[r] = c->prefix_count[hi] - c->prefix_count[lo];
                break;
            case OP_MSUM: {
                /* An I64/TIMESPAN window total that wraps onto
                 * INT64_MIN is null, as for + and sums. */
                uint64_t v = c->prefix_i[hi] - c->prefix_i[lo];
                ((int64_t*)out)[r] = (int64_t)v;
                emitted_null |= v == (uint64_t)NULL_I64;
                break;
            }
        }
    }
    if (emitted_null) atomic_store_explicit(&c->emitted_null, true, memory_order_relaxed);
}

static ray_t* moving_prefix_vec_eager(ray_t* x, uint16_t opcode, int64_t window, int8_t out_type) {
    int64_t n = x->len;
    ray_t* out = ray_vec_new(out_type, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    if (n == 0) return out;

    int64_t nblocks = (n + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS;
    int64_t entries = n + 1;
    ray_t *pi_hdr = NULL, *pc_hdr = NULL, *sum_hdr = NULL, *carry_hdr = NULL;
    uint64_t* prefix_i = NULL;
    int64_t* prefix_count = NULL;

    bool need_i = (opcode == OP_MSUM);
    bool need_count = (opcode == OP_MCOUNT);
    bool has_nulls = ray_vec_may_have_nulls(x);

    if (need_i) {
        if (ts_size_overflows(entries, sizeof(uint64_t))) { ray_release(out); return ray_error("oom", NULL); }
        prefix_i = (uint64_t*)scratch_calloc(&pi_hdr, (size_t)entries * sizeof(uint64_t));
    }
    if (need_count) {
        if (ts_size_overflows(entries, sizeof(int64_t))) {
            if (pi_hdr) scratch_free(pi_hdr);
            ray_release(out);
            return ray_error("oom", NULL);
        }
        prefix_count = (int64_t*)scratch_calloc(&pc_hdr, (size_t)entries * sizeof(int64_t));
    }
    ts_mprefix_state_t* summary = (ts_mprefix_state_t*)scratch_calloc(&sum_hdr, (size_t)nblocks * sizeof(ts_mprefix_state_t));
    ts_mprefix_state_t* carry = (ts_mprefix_state_t*)scratch_calloc(&carry_hdr, (size_t)nblocks * sizeof(ts_mprefix_state_t));
    if ((need_i && !prefix_i) || (need_count && !prefix_count) || !summary || !carry) {
        if (pi_hdr) scratch_free(pi_hdr);
        if (pc_hdr) scratch_free(pc_hdr);
        if (sum_hdr) scratch_free(sum_hdr);
        if (carry_hdr) scratch_free(carry_hdr);
        ray_release(out);
        return ray_error("oom", NULL);
    }

    ray_pool_t* pool = ray_pool_get();
    ts_mprefix_ctx_t ctx = {
        .src = x, .dst = out, .pool = pool,
        .prefix_i = prefix_i,
        .prefix_count = prefix_count,
        .summary = summary, .carry = carry,
        .opcode = opcode,
        .has_nulls = has_nulls,
        .window = window
    };
    atomic_store_explicit(&ctx.emitted_null, false, memory_order_relaxed);

    ray_pool_dispatch(pool, ts_mprefix_scan_fn, &ctx, nblocks);
    if (pool_cancelled(pool)) goto cancelled;

    ts_mprefix_state_t run = {0};
    for (int64_t b = 0; b < nblocks; b++) {
        if ((b & 1023) == 0 && pool_cancelled(pool)) goto cancelled;
        carry[b] = run;
        run.sum_i += summary[b].sum_i;
        run.count += summary[b].count;
    }

    ray_pool_dispatch(pool, ts_mprefix_adjust_fn, &ctx, nblocks);
    if (pool_cancelled(pool)) goto cancelled;
    ray_pool_dispatch(pool, ts_mprefix_emit_fn, &ctx, n);
    if (pool_cancelled(pool)) goto cancelled;
    if (atomic_load_explicit(&ctx.emitted_null, memory_order_relaxed))
        out->attrs |= RAY_ATTR_HAS_NULLS;

    if (pi_hdr) scratch_free(pi_hdr);
    if (pc_hdr) scratch_free(pc_hdr);
    scratch_free(sum_hdr);
    scratch_free(carry_hdr);
    return out;

cancelled:
    if (pi_hdr) scratch_free(pi_hdr);
    if (pc_hdr) scratch_free(pc_hdr);
    scratch_free(sum_hdr);
    scratch_free(carry_hdr);
    ray_release(out);
    return ray_error("cancel", "interrupted");
}

/* F64 moving sum and mean (#1548).
 *
 * A window's result has to depend only on the window's own values.  The
 * difference of two running prefix sums does not: once the prefix is large
 * it has lost the low-order bits of every later window (1e300 1e300 1 2
 * gave a last window of 0, not 3), and once it overflows every later window
 * is inf - inf.  So the rows are cut into blocks of `window` rows counted
 * from row 0, and the window ending at row r, [r-w+1, r], meets at most two
 * of them: a tail of the block before r's and a head of r's own block.
 *
 *     total(r) = suffix(r-w+1) + prefix(r)
 *
 * prefix(i) sums block(i) from its first row through i, suffix(i) sums
 * block(i) from i through its last row, and the suffix term is absent when
 * r-w+1 starts a block or the window is clipped at row 0.  Both terms read
 * only rows of the window, so the result carries the error of summing the
 * window directly, and a huge, infinite or NaN value reaches only the
 * windows that contain it.
 *
 * The scans run per morsel in parallel.  A block can cross morsels, so each
 * morsel reports the sum of its rows in a block that continues into the next
 * morsel (forward) or the previous one (backward); a short serial pass
 * chains these into per-morsel carries, and the emit pass adds a carry to
 * the rows whose block began (forward) or ends (backward) in another morsel.
 *
 * A sum can overflow on the way to a finite total ([1e308 1e308 -1e308]
 * is 1e308), and a mean is the total over the non-null count, so a total
 * that overflows leaves a finite mean unrepresented ((mavg 2 [1e308 1e308])
 * is 1e308).  When a non-empty window's result is not finite, the kernel
 * runs once more on the values scaled by 2^-k, with 2^k at least twice the
 * window, where no partial sum of a window can overflow, and rewrites only
 * the results that were lost: a total is null only when it is past DBL_MAX
 * or the window holds an infinity.  The common case never takes that pass. */
typedef struct {
    ray_t* src;
    double* out;          /* F64 output payload */
    ray_t* dst;
    ray_pool_t* pool;
    double* pre;          /* morsel-local block prefix sums */
    double* suf;          /* morsel-local block suffix sums; NULL when no window reads one */
    int64_t* cnt;         /* morsel-local non-null counts; NULL unless a mean over nulls */
    double* pre_tail;     /* per morsel: sum of its rows after its last block start */
    double* suf_head;     /* per morsel: sum of its rows before its first block end */
    int64_t* cnt_tail;    /* per morsel: its non-null rows */
    double* pre_carry;    /* per morsel: earlier morsels' rows in the block of its first row */
    double* suf_carry;    /* per morsel: later morsels' rows in the block of its last row */
    int64_t* suf_from;    /* per morsel: first row whose block ends past the morsel */
    int64_t* cnt_carry;   /* per morsel: non-null rows before it */
    double scale;         /* 1, or 2^-k on the rescue pass */
    double unscale;       /* 1/scale */
    int64_t window;
    int64_t n;
    bool has_nulls;
    bool mean;            /* mavg: divide by the window's non-null count */
    bool rescue;          /* rewrite only the results that were not finite */
    _Atomic(bool) emitted_null;  /* a task wrote a null; published after the join */
    _Atomic(bool) overflow;      /* a non-empty window's result was not finite */
} ts_fwin_ctx_t;

static inline int64_t ts_fwin_morsel_end(const ts_fwin_ctx_t* c, int64_t a) {
    int64_t b = a + RAY_MORSEL_ELEMS;
    return b < c->n ? b : c->n;
}

/* One value, scaled on the rescue pass (see ts_scaled). */
static inline double ts_fwin_read(ray_t* src, int64_t r, double scale) {
    double v = ts_read_as_f64(src, r);
    return scale != 1.0 ? ts_scaled(v, scale) : v;
}

/* Rows [start, end) are whole morsels: ray_pool_dispatch starts every task
 * on a TASK_GRAIN boundary, a multiple of RAY_MORSEL_ELEMS. */
static void ts_fwin_scan_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_fwin_ctx_t* c = (ts_fwin_ctx_t*)vctx;
    const int64_t w = c->window;
    const double scale = c->scale;
    for (int64_t a = start; a < end; a += RAY_MORSEL_ELEMS) {
        if (pool_cancelled(c->pool)) return;
        int64_t m = a / RAY_MORSEL_ELEMS;
        int64_t b = ts_fwin_morsel_end(c, a);

        double acc = 0.0;
        int64_t k = 0;
        int64_t ph = a % w;  /* position of row r in its block */
        for (int64_t r = a; r < b; r++) {
            if (ph == 0) acc = 0.0;
            if (!(c->has_nulls && ray_vec_is_null(c->src, r))) {
                acc += ts_fwin_read(c->src, r, scale);
                k++;
            }
            c->pre[r] = acc;
            if (c->cnt) c->cnt[r] = k;
            if (++ph == w) ph = 0;
        }
        c->pre_tail[m] = acc;
        c->cnt_tail[m] = k;

        if (!c->suf) continue;
        acc = 0.0;
        ph = (b - 1) % w;
        for (int64_t r = b - 1; r >= a; r--) {
            if (ph == w - 1) acc = 0.0;
            if (!(c->has_nulls && ray_vec_is_null(c->src, r)))
                acc += ts_fwin_read(c->src, r, scale);
            c->suf[r] = acc;
            ph = ph ? ph - 1 : w - 1;
        }
        c->suf_head[m] = acc;
    }
}

static void ts_fwin_emit_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_fwin_ctx_t* c = (ts_fwin_ctx_t*)vctx;
    const int64_t w = c->window;
    bool emitted_null = false;
    bool overflow = false;
    for (int64_t a = start; a < end; a += RAY_MORSEL_ELEMS) {
        if (pool_cancelled(c->pool)) break;
        int64_t m = a / RAY_MORSEL_ELEMS;
        int64_t b = ts_fwin_morsel_end(c, a);
        /* Rows before the morsel's first block start continue a block
         * begun in an earlier morsel. */
        int64_t pre_to = a + (w - a % w) % w;
        double pre_carry = c->pre_carry[m];
        int64_t ph = (a + 1) % w;  /* (r+1) % w == (r-w+1) % w */
        for (int64_t r = a; r < b; r++) {
            double total = c->pre[r] + (r < pre_to ? pre_carry : 0.0);
            int64_t lo = r - w + 1;
            if (lo > 0 && ph != 0) {
                int64_t ml = lo / RAY_MORSEL_ELEMS;
                double head = c->suf[lo] + (lo >= c->suf_from[ml] ? c->suf_carry[ml] : 0.0);
                total = head + total;
            }
            if (++ph == w) ph = 0;

            if (!c->mean) {
                if (c->rescue) {
                    if (c->out[r] != c->out[r])
                        c->out[r] = ray_f64_fin(total * c->unscale);
                    emitted_null |= c->out[r] != c->out[r];
                    continue;
                }
                double v = ray_f64_fin(total);
                c->out[r] = v;
                if (v != v) { emitted_null = true; overflow = true; }
                continue;
            }
            int64_t first = lo > 0 ? lo : 0;
            int64_t count;
            if (c->cnt) {
                int64_t upto = c->cnt[r] + c->cnt_carry[m];
                int64_t before = 0;
                if (first > 0) {
                    int64_t mb = (first - 1) / RAY_MORSEL_ELEMS;
                    before = c->cnt[first - 1] + c->cnt_carry[mb];
                }
                count = upto - before;
            } else {
                count = r - first + 1;
            }
            if (c->rescue) {
                if (count > 0 && c->out[r] != c->out[r]) {
                    /* Divide before unscaling; see ts_scaled. */
                    volatile double scaled_mean = total / (double)count;
                    c->out[r] = ray_f64_fin(scaled_mean * c->unscale);
                }
                emitted_null |= c->out[r] != c->out[r];
                continue;
            }
            if (count <= 0) {
                emitted_null |= par_set_null(c->dst, r);
                continue;
            }
            double v = ray_f64_fin(total / (double)count);
            c->out[r] = v;
            if (v != v) { emitted_null = true; overflow = true; }
        }
    }
    if (emitted_null) atomic_store_explicit(&c->emitted_null, true, memory_order_relaxed);
    if (overflow) atomic_store_explicit(&c->overflow, true, memory_order_relaxed);
}

/* One scan-carry-emit pass over the rows into c->out; false if cancelled. */
static bool ts_fwin_pass(ts_fwin_ctx_t* c, int64_t nmorsels) {
    const int64_t w = c->window;
    const int64_t n = c->n;
    ray_pool_dispatch(c->pool, ts_fwin_scan_fn, c, n);
    if (pool_cancelled(c->pool)) return false;

    double pre_carry = 0.0;
    int64_t cnt_carry = 0;
    for (int64_t m = 0; m < nmorsels; m++) {
        c->pre_carry[m] = pre_carry;
        c->cnt_carry[m] = cnt_carry;
        int64_t a = m * RAY_MORSEL_ELEMS;
        int64_t b = ts_fwin_morsel_end(c, a);
        /* A block starts inside [a, b): the next morsel's open block
         * begins here; otherwise this whole morsel extends the carried one. */
        bool starts = (a % w == 0) || ((b - 1) / w > a / w);
        pre_carry = starts ? c->pre_tail[m] : pre_carry + c->pre_tail[m];
        cnt_carry += c->cnt_tail[m];
    }
    if (c->suf) {
        double suf_carry = 0.0;
        for (int64_t m = nmorsels - 1; m >= 0; m--) {
            int64_t a = m * RAY_MORSEL_ELEMS;
            int64_t b = ts_fwin_morsel_end(c, a);
            /* Rows from the block after the morsel's last block end on
             * belong to a block that ends in a later morsel. */
            bool ends = b / w > a / w;
            int64_t from = ends ? (b / w) * w : a;
            c->suf_carry[m] = suf_carry;
            c->suf_from[m] = from > a ? from : a;
            suf_carry = ends ? c->suf_head[m] : suf_carry + c->suf_head[m];
        }
    }

    ray_pool_dispatch(c->pool, ts_fwin_emit_fn, c, n);
    return !pool_cancelled(c->pool);
}

static ray_t* moving_fsum_vec_eager(ray_t* x, uint16_t opcode, int64_t window) {
    int64_t n = x->len;
    ray_t* out = ray_vec_new(RAY_F64, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    if (n == 0) return out;

    /* A window of n or more rows is clipped at row 0, so every result is a
     * prefix of the single block; a window of one row is its own block. */
    if (window > n) window = n;
    bool has_nulls = ray_vec_may_have_nulls(x);
    bool mean = (opcode == OP_MAVG);
    bool need_suf = window > 1 && window < n;
    bool need_cnt = mean && has_nulls;
    int64_t nmorsels = (n + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS;

    ray_t *suf_hdr = NULL, *cnt_hdr = NULL, *meta_hdr = NULL, *dmeta_hdr = NULL, *res_hdr = NULL;
    double* suf = NULL;
    int64_t* cnt = NULL;
    if (ts_size_overflows(n, sizeof(double))) { ray_release(out); return ray_error("oom", NULL); }
    if (need_suf) suf = (double*)scratch_alloc(&suf_hdr, (size_t)n * sizeof(double));
    if (need_cnt) cnt = (int64_t*)scratch_alloc(&cnt_hdr, (size_t)n * sizeof(int64_t));
    /* Per-morsel tails, heads and carries: the sums in a double block, the
     * counts and positions in an int64_t one, each typed as it is read. */
    double* dmeta = (double*)scratch_calloc(&dmeta_hdr, (size_t)nmorsels * 4 * sizeof(double));
    int64_t* meta = (int64_t*)scratch_calloc(&meta_hdr, (size_t)nmorsels * 3 * sizeof(int64_t));
    if ((need_suf && !suf) || (need_cnt && !cnt) || !dmeta || !meta) {
        if (suf_hdr) scratch_free(suf_hdr);
        if (cnt_hdr) scratch_free(cnt_hdr);
        if (dmeta_hdr) scratch_free(dmeta_hdr);
        if (meta_hdr) scratch_free(meta_hdr);
        ray_release(out);
        return ray_error("oom", NULL);
    }

    ray_pool_t* pool = ray_pool_get();
    ts_fwin_ctx_t ctx = {
        .src = x, .out = (double*)ray_data(out), .dst = out, .pool = pool,
        .pre = (double*)ray_data(out), .suf = suf, .cnt = cnt,
        .pre_tail = dmeta,
        .suf_head = dmeta + nmorsels,
        .cnt_tail = meta,
        .pre_carry = dmeta + 2 * nmorsels,
        .suf_carry = dmeta + 3 * nmorsels,
        .suf_from = meta + nmorsels,
        .cnt_carry = meta + 2 * nmorsels,
        .scale = 1.0, .unscale = 1.0,
        .window = window, .n = n,
        .has_nulls = has_nulls, .mean = mean, .rescue = false
    };
    atomic_store_explicit(&ctx.emitted_null, false, memory_order_relaxed);
    atomic_store_explicit(&ctx.overflow, false, memory_order_relaxed);

    bool ok = ts_fwin_pass(&ctx, nmorsels);
    if (ok && atomic_load_explicit(&ctx.overflow, memory_order_relaxed)) {
        /* The rescue pass: no partial sum of `window` values scaled by 2^-k
         * reaches DBL_MAX / 2, and scaling by a power of two is exact
         * outside the subnormal range, which cannot matter next to a
         * total that overflowed. */
        int k = 1;
        while (k < 64 && ((int64_t)1 << (k - 1)) < window) k++;
        double* pre = (double*)scratch_alloc(&res_hdr, (size_t)n * sizeof(double));
        if (!pre) {
            if (suf_hdr) scratch_free(suf_hdr);
            if (cnt_hdr) scratch_free(cnt_hdr);
            scratch_free(dmeta_hdr);
            scratch_free(meta_hdr);
            ray_release(out);
            return ray_error("oom", NULL);
        }
        ctx.pre = pre;
        ctx.scale = ldexp(1.0, -k);
        ctx.unscale = ldexp(1.0, k);
        ctx.rescue = true;
        atomic_store_explicit(&ctx.emitted_null, false, memory_order_relaxed);
        ok = ts_fwin_pass(&ctx, nmorsels);
    }

    if (suf_hdr) scratch_free(suf_hdr);
    if (cnt_hdr) scratch_free(cnt_hdr);
    if (res_hdr) scratch_free(res_hdr);
    scratch_free(dmeta_hdr);
    scratch_free(meta_hdr);
    if (!ok) {
        ray_release(out);
        return ray_error("cancel", "interrupted");
    }
    if (atomic_load_explicit(&ctx.emitted_null, memory_order_relaxed))
        out->attrs |= RAY_ATTR_HAS_NULLS;
    return out;
}

typedef struct {
    ray_t* src;
    ray_t* dst;
    ray_pool_t* pool;
    uint16_t opcode;
    bool is_float;
    bool has_nulls;
    int64_t window;
    int64_t ntasks;
    _Atomic(int) oom;
    _Atomic(bool) emitted_null;  /* a task wrote a null; published after the join */
} ts_mminmax_ctx_t;

static inline int64_t ts_task_lo(int64_t n, int64_t task, int64_t ntasks) {
    int64_t q = n / ntasks;
    int64_t r = n % ntasks;
    return q * task + (r * task) / ntasks;
}

typedef struct {
    int64_t count;
    union { int64_t i; double f; } origin;   /* the first non-null value */
    double mean;                             /* offset from that value */
    double m2;
} ts_mvar_state_t;

typedef struct {
    ray_t* src;
    ray_t* dst;
    ray_pool_t* pool;
    uint16_t opcode;
    bool has_nulls;
    int64_t window;
    int64_t ntasks;
    _Atomic(int) oom;
    _Atomic(bool) emitted_null;  /* a task wrote a null; published after the join */
} ts_mvar_ctx_t;

/* Merge two adjacent Welford summaries without forming x*x.  The factor is
 * applied before the second multiplication so finite variances near DBL_MAX
 * do not overflow merely because the two group means have opposite signs. */
static inline __attribute__((always_inline))
ts_mvar_state_t ts_mvar_merge(bool is_float, ts_mvar_state_t a, ts_mvar_state_t b) {
    if (a.count == 0) return b;
    if (b.count == 0) return a;
    double total = (double)a.count + (double)b.count;
    /* Subtract the origins before adding either small mean offset.  For
     * integer inputs take the difference before converting to double.  The
     * volatile keeps release builds from adding an offset to an origin. */
    volatile double distance;
    if (is_float) {
        distance = b.origin.f - a.origin.f;
    } else {
        int64_t x = a.origin.i, y = b.origin.i;
        distance = y >= x ? (double)((uint64_t)y - (uint64_t)x)
                          : -(double)((uint64_t)x - (uint64_t)y);
    }
    double delta = distance + (b.mean - a.mean);
    double weight = (double)b.count / total;
    /* Release builds permit reassociation.  Keep the range-saving order
     * explicit across separate volatile evaluations: forming delta*delta
     * first can overflow even when the scaled between-group term is finite. */
    volatile double scaled_delta = delta * ((double)a.count / total);
    volatile double pair_term = delta * scaled_delta;
    double correction = pair_term * (double)b.count;
    return (ts_mvar_state_t){
        .count = a.count + b.count,
        .origin = a.origin,
        .mean = a.mean + delta * weight,
        .m2 = a.m2 + b.m2 + correction
    };
}

/* The summary of one row: its value alone, or count 0 for a null. */
static inline __attribute__((always_inline))
ts_mvar_state_t ts_mvar_row(const ts_mvar_ctx_t* c, bool is_float, int64_t row) {
    ts_mvar_state_t one = {0};
    if (c->has_nulls && ray_vec_is_null(c->src, row)) return one;
    one.count = 1;
    if (is_float) one.origin.f = ts_read_as_f64(c->src, row);
    else          one.origin.i = ts_read_as_i64(c->src, row);
    return one;
}

/* is_float is a constant at each call, so the row loop is built once for
 * floating-point and once for integer input. */
static inline __attribute__((always_inline))
void ts_mvar_tasks(ts_mvar_ctx_t* c, bool is_float, int64_t start, int64_t end) {
    if (atomic_load_explicit(&c->oom, memory_order_relaxed)) return;

    int64_t n = c->src->len;
    bool emitted_null = false;
    for (int64_t task = start; task < end; task++) {
        int64_t lo = ts_task_lo(n, task, c->ntasks);
        int64_t hi = ts_task_lo(n, task + 1, c->ntasks);
        if (lo >= hi) continue;
        int64_t scan_lo = (lo >= c->window - 1) ? (lo - c->window + 1) : 0;
        int64_t cap = c->window < hi - scan_lo ? c->window : hi - scan_lo;
        if (cap < 1) cap = 1;
        if (ts_size_overflows(cap, sizeof(ts_mvar_state_t))) {
            atomic_store_explicit(&c->oom, 1, memory_order_relaxed);
            return;
        }

        /* The two stacks contain at most cap items together. Incoming grows
         * from the left, outgoing from the right; transfer pops an item
         * before filling its slot. Each item is the summary of its stack so
         * far; a row's own value is read again on transfer. No extra cell
         * is needed: expiration precedes the next push when the window is
         * full. */
        ray_t* queue_hdr = NULL;
        ts_mvar_state_t* items = (ts_mvar_state_t*)scratch_alloc(
            &queue_hdr, (size_t)cap * sizeof(ts_mvar_state_t));
        if (!items) {
            if (queue_hdr) scratch_free(queue_hdr);
            atomic_store_explicit(&c->oom, 1, memory_order_relaxed);
            return;
        }

        int64_t in_len = 0, out_len = 0, queue_len = 0;
        for (int64_t r = scan_lo; r < hi; r++) {
            if (ts_morsel_checkpoint(c->pool, r - scan_lo)) {
                scratch_free(queue_hdr);
                return;
            }

            if (queue_len == c->window) {
                if (out_len == 0) {
                    int64_t transferred = 0;
                    while (in_len > 0) {
                        if (ts_morsel_checkpoint(c->pool, transferred++)) {
                            scratch_free(queue_hdr);
                            return;
                        }
                        /* Incoming holds the rows just before r. */
                        ts_mvar_state_t one = ts_mvar_row(c, is_float, r - 1 - out_len);
                        in_len--;
                        ts_mvar_state_t sum = out_len == 0 ? one :
                            ts_mvar_merge(is_float, one, items[cap - out_len]);
                        items[cap - ++out_len] = sum;
                    }
                }
                out_len--;
                queue_len--;
            }

            ts_mvar_state_t one = ts_mvar_row(c, is_float, r);
            items[in_len] = in_len == 0 ? one :
                ts_mvar_merge(is_float, items[in_len - 1], one);
            in_len++;
            queue_len++;

            if (r >= lo) {
                ts_mvar_state_t state = {0};
                if (out_len > 0) state = items[cap - out_len];
                if (in_len > 0) state = ts_mvar_merge(is_float, state, items[in_len - 1]);
                if (state.count == 0) {
                    emitted_null |= par_set_null(c->dst, r);
                } else if (state.count == 1) {
                    ((double*)ray_data(c->dst))[r] = 0.0;
                } else {
                    double variance = state.m2 / (double)state.count;
                    if (variance < 0.0) variance = 0.0;
                    /* A variance past DBL_MAX is mapped to 0Nf (#1167). */
                    double v = ray_f64_fin(
                        c->opcode == OP_MDEV ? sqrt(variance) : variance);
                    ((double*)ray_data(c->dst))[r] = v;
                    emitted_null |= v != v;
                }
            }
        }
        scratch_free(queue_hdr);
    }
    if (emitted_null) atomic_store_explicit(&c->emitted_null, true, memory_order_relaxed);
}

static void ts_mvar_task_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_mvar_ctx_t* c = (ts_mvar_ctx_t*)vctx;
    if (c->src->type == RAY_F64 || c->src->type == RAY_F32)
        ts_mvar_tasks(c, true, start, end);
    else
        ts_mvar_tasks(c, false, start, end);
}

static ray_t* moving_variance_vec_eager(ray_t* x, uint16_t opcode,
                                        int64_t window, int8_t out_type) {
    int64_t n = x->len;
    ray_t* out = ray_vec_new(out_type, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    if (n == 0) return out;

    ray_pool_t* pool = ray_pool_get();
    uint32_t workers = pool ? pool->n_workers + 1 : 1;
    int64_t overlap_tasks = (n - 1) / window + 1;
    if (overlap_tasks < 1) overlap_tasks = 1;
    uint32_t ntasks = workers;
    if ((int64_t)ntasks > overlap_tasks) ntasks = (uint32_t)overlap_tasks;
    if (ntasks < 1) ntasks = 1;
    if (n < RAY_PARALLEL_THRESHOLD) ntasks = 1;

    ts_mvar_ctx_t ctx = {
        .src = x, .dst = out, .pool = pool,
        .opcode = opcode,
        .has_nulls = ray_vec_may_have_nulls(x),
        .window = window,
        .ntasks = (int64_t)ntasks
    };
    atomic_store_explicit(&ctx.oom, 0, memory_order_relaxed);
    atomic_store_explicit(&ctx.emitted_null, false, memory_order_relaxed);

    if (ntasks == 1) ts_mvar_task_fn(&ctx, 0, 0, 1);
    else             ray_pool_dispatch_n(pool, ts_mvar_task_fn, &ctx, ntasks);

    if (atomic_load_explicit(&ctx.oom, memory_order_relaxed)) {
        ray_release(out);
        return ray_error("oom", NULL);
    }
    if (pool_cancelled(pool)) {
        ray_release(out);
        return ray_error("cancel", "interrupted");
    }
    if (atomic_load_explicit(&ctx.emitted_null, memory_order_relaxed))
        out->attrs |= RAY_ATTR_HAS_NULLS;
    return out;
}

static bool ts_mminmax_better(ts_mminmax_ctx_t* c, int64_t a, int64_t b) {
    if (c->is_float) {
        double av = ts_read_as_f64(c->src, a);
        double bv = ts_read_as_f64(c->src, b);
        return c->opcode == OP_MMIN ? av <= bv : av >= bv;
    }
    int64_t av = ts_read_as_i64(c->src, a);
    int64_t bv = ts_read_as_i64(c->src, b);
    return c->opcode == OP_MMIN ? av <= bv : av >= bv;
}

static void ts_mminmax_write(ts_mminmax_ctx_t* c, int64_t out_row, int64_t src_row) {
    void* out = ray_data(c->dst);
    if (c->src->type == RAY_F32) ((float*)out)[out_row] = ((const float*)ray_data(c->src))[src_row];
    else if (c->is_float) ((double*)out)[out_row] = ray_f64_fin(ts_read_as_f64(c->src, src_row));
    else write_col_i64(out, out_row, ts_read_as_i64(c->src, src_row), c->dst->type, c->dst->attrs);
}

static void ts_mminmax_task_fn(void* vctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    ts_mminmax_ctx_t* c = (ts_mminmax_ctx_t*)vctx;
    if (atomic_load_explicit(&c->oom, memory_order_relaxed)) return;

    int64_t n = c->src->len;
    bool emitted_null = false;
    for (int64_t task = start; task < end; task++) {
        int64_t lo = ts_task_lo(n, task, c->ntasks);
        int64_t hi = ts_task_lo(n, task + 1, c->ntasks);
        if (lo >= hi) continue;
        int64_t scan_lo = (lo >= c->window - 1) ? (lo - c->window + 1) : 0;
        int64_t scan_len = hi - scan_lo;
        int64_t cap_i64 = c->window < scan_len ? c->window : scan_len;
        if (cap_i64 < 1) cap_i64 = 1;
        if (ts_size_overflows(cap_i64, sizeof(int64_t))) {
            atomic_store_explicit(&c->oom, 1, memory_order_relaxed);
            return;
        }

        ray_t* dq_hdr = NULL;
        int64_t* dq = (int64_t*)scratch_alloc(&dq_hdr, (size_t)cap_i64 * sizeof(int64_t));
        if (!dq) {
            atomic_store_explicit(&c->oom, 1, memory_order_relaxed);
            return;
        }

        int64_t head = 0;
        int64_t len = 0;
        for (int64_t r = scan_lo; r < hi; r++) {
            if (ts_morsel_checkpoint(c->pool, r - scan_lo)) { scratch_free(dq_hdr); return; }
            int64_t expire = (r >= c->window - 1) ? (r - c->window + 1) : 0;
            while (len > 0 && dq[head] < expire) {
                head = (head + 1) % cap_i64;
                len--;
            }

            bool nn = !(c->has_nulls && ray_vec_is_null(c->src, r));
            if (nn) {
                while (len > 0) {
                    int64_t back_pos = (head + len - 1) % cap_i64;
                    if (!ts_mminmax_better(c, r, dq[back_pos])) break;
                    len--;
                }
                dq[(head + len) % cap_i64] = r;
                len++;
            }

            if (r >= lo) {
                if (len == 0) emitted_null |= par_set_null(c->dst, r);
                else          ts_mminmax_write(c, r, dq[head]);
            }
        }
        scratch_free(dq_hdr);
    }
    if (emitted_null) atomic_store_explicit(&c->emitted_null, true, memory_order_relaxed);
}

static ray_t* moving_minmax_vec_eager(ray_t* x, uint16_t opcode, int64_t window, int8_t out_type) {
    int64_t n = x->len;
    ray_t* out = ray_vec_new(out_type, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    if (n == 0) return out;

    ray_pool_t* pool = ray_pool_get();
    uint32_t workers = pool ? pool->n_workers + 1 : 1;
    int64_t overlap_tasks = (window > 0) ? (n + window - 1) / window : 1;
    if (overlap_tasks < 1) overlap_tasks = 1;
    uint32_t ntasks = workers;
    if ((int64_t)ntasks > overlap_tasks) ntasks = (uint32_t)overlap_tasks;
    if (ntasks < 1) ntasks = 1;
    if (n < RAY_PARALLEL_THRESHOLD) ntasks = 1;

    ts_mminmax_ctx_t ctx = {
        .src = x, .dst = out, .pool = pool,
        .opcode = opcode,
        .is_float = (x->type == RAY_F64 || x->type == RAY_F32),
        .has_nulls = ray_vec_may_have_nulls(x),
        .window = window,
        .ntasks = (int64_t)ntasks
    };
    atomic_store_explicit(&ctx.oom, 0, memory_order_relaxed);
    atomic_store_explicit(&ctx.emitted_null, false, memory_order_relaxed);

    if (ntasks == 1) ts_mminmax_task_fn(&ctx, 0, 0, 1);
    else             ray_pool_dispatch_n(pool, ts_mminmax_task_fn, &ctx, ntasks);

    if (atomic_load_explicit(&ctx.oom, memory_order_relaxed)) {
        ray_release(out);
        return ray_error("oom", NULL);
    }
    if (pool_cancelled(pool)) {
        ray_release(out);
        return ray_error("cancel", "interrupted");
    }
    if (atomic_load_explicit(&ctx.emitted_null, memory_order_relaxed))
        out->attrs |= RAY_ATTR_HAS_NULLS;
    return out;
}

/* The element types each time-series builtin takes, and the error it gives
 * for any other (#2057).  One check for both places that need it: the run
 * of the op (the *_vec_eager functions, on the flat vector) and the call
 * that starts the lazy chain on a vector (ts_start_lazy_*), which raises
 * the same error where the call is written.  ts_input_ok is the test,
 * ts_input_error the error it gives for an input the test refuses. */
static inline __attribute__((always_inline)) bool ts_input_ok(uint16_t opcode, int8_t t) {
    switch (opcode) {
        case OP_LAG: case OP_LEAD:   return true;   /* STR too (#2175) */
        case OP_DELTAS:              return ts_delta_type(t);
        case OP_RATIOS:              return ts_ratio_type(t);
        case OP_SUMS: case OP_AVGS: case OP_MINS: case OP_MAXS: case OP_PRDS:
                                     return ts_running_type(opcode, t);
        case OP_MSUM: case OP_MAVG: case OP_MMIN: case OP_MMAX:
        case OP_MCOUNT: case OP_MVAR: case OP_MDEV:
                                     return ts_moving_type(opcode, t);
        default:                     return true;   /* fills, differ */
    }
}

static __attribute__((noinline, cold)) ray_t* ts_input_refused(uint16_t opcode, int8_t t) {
    switch (opcode) {
        case OP_DELTAS:
            return ray_error("type", "deltas expects a numeric or temporal vector, got %s", ray_type_name(t));
        case OP_RATIOS:
            return ray_error("type", "ratios expects a numeric vector, got %s", ray_type_name(t));
        case OP_SUMS: case OP_AVGS: case OP_MINS: case OP_MAXS: case OP_PRDS:
            return ray_error("type", "%s expects a numeric vector%s, got %s",
                             ts_running_name(opcode),
                             (opcode == OP_MINS || opcode == OP_MAXS) ? " or temporal vector" : "",
                             ray_type_name(t));
        default:
            return ray_error("type", "%s expects %s, got %s",
                             ts_moving_name(opcode),
                             (opcode == OP_MMIN || opcode == OP_MMAX) ? "a numeric or temporal vector" :
                             (opcode == OP_MCOUNT) ? "a vector" : "a numeric vector",
                             ray_type_name(t));
    }
}

/* The element type the run of a time-series op answers for an input of
 * element type `t` that ts_input_ok takes (#2064), made of the same
 * pieces the run uses: its buffer type and the conversion above.  0 for
 * an input the op refuses or an opcode that is not a time-series op.
 * exec checks every time-series result against it in debug builds. */
static inline int8_t ts_result_type(uint16_t opcode, int8_t t) {
    if (!ts_input_ok(opcode, t)) return 0;
    if (ts_mean_as_timespan(opcode, t)) return RAY_TIMESPAN;
    switch (opcode) {
        case OP_LAG: case OP_LEAD: case OP_FILLS:   return t;
        case OP_DELTAS:                             return deltas_out_type(t);
        case OP_RATIOS:                             return RAY_F64;
        case OP_DIFFER:                             return RAY_BOOL;
        case OP_SUMS: case OP_AVGS: case OP_MINS: case OP_MAXS: case OP_PRDS:
                                                    return ts_running_out_type(opcode, t);
        case OP_MSUM: case OP_MAVG: case OP_MMIN: case OP_MMAX:
        case OP_MCOUNT: case OP_MVAR: case OP_MDEV:
                                                    return ts_moving_out_type(opcode, t);
        default:                                    return 0;
    }
}

int8_t ray_ts_result_type(uint16_t opcode, int8_t t) {
    return ts_result_type(opcode, t);
}

uint8_t g_ts_result_memo[OP_MDEV - OP_LAG + 1][128];

/* NULL when `t` is taken, else the error the builtin gives for it. */
static inline __attribute__((always_inline)) ray_t* ts_input_error(uint16_t opcode, int8_t t) {
    return RAY_LIKELY(ts_input_ok(opcode, t)) ? NULL : ts_input_refused(opcode, t);
}

ray_t* ray_ts_input_error(uint16_t opcode, int8_t t) {
    return ts_input_error(opcode, t);
}

ray_t* moving_vec_eager(ray_t* x, uint16_t opcode, int64_t window) {
    if (!x || RAY_IS_ERR(x)) return x;
    if (!ray_is_vec(x)) return ray_error("type", "%s expects a vector input", ts_moving_name(opcode));
    if (window < 1) return ray_error("range", "%s window must be >= 1", ts_moving_name(opcode));
    if (RAY_IS_PARTED(x->type)) {
        ray_t* flat = parted_to_flat_vec(x);
        if (!flat || RAY_IS_ERR(flat)) return flat ? flat : ray_error("oom", NULL);
        ray_t* out = moving_vec_eager(flat, opcode, window);
        ray_release(flat);
        return out;
    }
    ray_t* bad = ts_input_error(opcode, x->type);
    if (bad) return bad;

    int8_t out_type = ts_moving_out_type(opcode, x->type);
    if (opcode == OP_MMIN || opcode == OP_MMAX)
        return moving_minmax_vec_eager(x, opcode, window, out_type);
    ray_t* out = (opcode == OP_MVAR || opcode == OP_MDEV)
        ? moving_variance_vec_eager(x, opcode, window, out_type)
        : (opcode == OP_MAVG || (opcode == OP_MSUM && out_type == RAY_F64))
        ? moving_fsum_vec_eager(x, opcode, window)
        : moving_prefix_vec_eager(x, opcode, window, out_type);
    /* the moving mean and deviation of durations are durations */
    if (ts_mean_as_timespan(opcode, x->type))
        return ray_timespan_of_f64_vec(out);
    return out;
}

/* The step a call starts over a vector records the vector's type, negated
 * (OP_RUN_TYPE), from which a step appended to it works out the step's
 * own type (#2064).  An empty vector too: no run's type depends on the
 * length (#2067). */
static inline __attribute__((always_inline)) void ts_note_start(ray_op_t* op, ray_t* x) {
    if (op) ray_op_note_run_type(op, (int8_t)-x->type);
}

static inline __attribute__((always_inline)) ray_t* ts_lazy_unary_build(ray_t* x, ray_op_t* (*ctor)(ray_graph_t*, ray_op_t*)) {
    ray_graph_t* g = ray_graph_new_small(NULL);
    if (!g) return ray_error("oom", NULL);
    ray_op_t* in = ray_graph_input_vec(g, x);
    ray_op_t* op = ctor(g, in);
    ts_note_start(op, x);
    return ray_lazy_wrap(g, op);
}

static inline __attribute__((always_inline)) ray_t* ts_lazy_moving_build(ray_t* x, uint16_t opcode, int64_t window) {
    ray_graph_t* g = ray_graph_new_small(NULL);
    if (!g) return ray_error("oom", NULL);
    ray_op_t* in = ray_graph_input_vec(g, x);
    ray_op_t* op = NULL;
    switch (opcode) {
        case OP_MSUM:   op = ray_msum_op(g, in, window); break;
        case OP_MAVG:   op = ray_mavg_op(g, in, window); break;
        case OP_MMIN:   op = ray_mmin_op(g, in, window); break;
        case OP_MMAX:   op = ray_mmax_op(g, in, window); break;
        case OP_MCOUNT: op = ray_mcount_op(g, in, window); break;
        case OP_MVAR:   op = ray_mvar_op(g, in, window); break;
        case OP_MDEV:   op = ray_mdev_op(g, in, window); break;
    }
    if (!op) { ray_graph_free(g); return ray_error("oom", NULL); }
    if (opcode != OP_MCOUNT) ts_note_start(op, x);   /* mcount: not checked */
    return ray_lazy_wrap(g, op);
}

/* The call that starts a lazy time-series value on a vector: the input is
 * checked here, as its run checks it (ts_input_ok), so a refused input
 * raises where the call is written even when the value is never used
 * (#2057).  Inlined into each builtin, whose opcode is a constant, so the
 * check is the element type's test alone. */
static inline __attribute__((always_inline))
ray_t* ts_start_lazy_unary(ray_t* x, uint16_t opcode, ray_op_t* (*ctor)(ray_graph_t*, ray_op_t*)) {
    int8_t t = x->type;   /* a vector: never parted (ray_is_vec) */
    if (RAY_UNLIKELY(!ts_input_ok(opcode, t))) return ts_input_refused(opcode, t);
    return ts_lazy_unary_build(x, ctor);
}

static inline __attribute__((always_inline))
ray_t* ts_start_lazy_moving(ray_t* x, uint16_t opcode, int64_t window) {
    int8_t t = x->type;   /* a vector: never parted (ray_is_vec) */
    if (RAY_UNLIKELY(!ts_input_ok(opcode, t))) return ts_input_refused(opcode, t);
    return ts_lazy_moving_build(x, opcode, window);
}

static bool ts_window_arg(ray_t* n, int64_t* out) {
    if (!n || !ray_is_atom(n) || RAY_ATOM_IS_NULL(n)) return false;
    switch (n->type) {
        case -RAY_I64:  *out = n->i64; return true;
        case -RAY_I32:  *out = (int64_t)n->i32; return true;
        case -RAY_I16:  *out = (int64_t)n->i16; return true;
        case -RAY_U8:   *out = (int64_t)n->u8; return true;
        default: return false;   /* a boolean is not a window (#1796) */
    }
}

static inline __attribute__((always_inline))
ray_t* ts_moving_fn(ray_t* n, ray_t* x, uint16_t opcode) {
    int64_t window = 0;
    if (!ts_window_arg(n, &window))
        return ray_error("type", "%s window must be an integer atom", ts_moving_name(opcode));
    if (window < 1)
        return ray_error("range", "%s window must be >= 1", ts_moving_name(opcode));
    if (ray_is_lazy(x)) return ray_lazy_append_param(x, opcode, window);
    if (ray_is_vec(x)) return ts_start_lazy_moving(x, opcode, window);
    /* (list): mcount and mvar answer for it what they answer for every
     * empty vector, the others (their answer's type is the input's) the
     * empty list itself (#1790) */
    if (opcode == OP_MCOUNT || opcode == OP_MVAR) {
        ray_t* el_ = ray_empty_list_as(x, RAY_I64);
        if (el_) { ray_t* r_ = ts_start_lazy_moving(el_, opcode, window); ray_release(el_); return r_; }
    } else if (ray_is_empty_list(x)) { ray_retain(x); return x; }
    return ray_error("type", "%s expects a vector input, got %s", ts_moving_name(opcode), ray_type_name(x ? x->type : 0));
}

/* The row count of lag and lead, as a call or a window's funcs: gives it: an
 * I64, I32 or I16 atom, not null, 0 or more; a lazy one is worked out first.
 * NULL with *out set, or the error, which names the caller `who`. */
ray_t* ray_shift_rows_arg(ray_t* c, const char* who, int64_t* out) {
    ray_t* own = NULL;
    if (c && ray_is_lazy(c)) {
        ray_retain(c);
        own = c = ray_lazy_materialize(c);   /* consumes the ref */
        if (!c || RAY_IS_ERR(c)) return c ? c : ray_error("oom", NULL);
    }
    bool ok = c && !RAY_ATOM_IS_NULL(c);
    int64_t rows = 0;
    switch (ok ? c->type : 0) {
        case -RAY_I64: rows = c->i64; break;
        case -RAY_I32: rows = c->i32; break;
        case -RAY_I16: rows = c->i16; break;
        default: ok = false;
    }
    if (own) ray_release(own);
    if (!ok) return ray_error("domain", "%s takes a non-negative integer row count", who);
    if (rows < 0) return ray_error("range", "%s moves by 0 rows or more", who);
    *out = rows;
    return NULL;
}

/* (lag x) and (lead x) move x one row; (lag x n) and (lead x n) move it n
 * rows, n a non-negative integer (0 returns the input unchanged).  One row
 * starts or extends a lazy chain; any other non-zero count is answered at
 * once. */
static ray_t* ts_shift_fn(ray_t** args, int64_t n, bool lead) {
    const char* name = lead ? "lead" : "lag";
    if (n < 1 || n > 2) return ray_sig_arity(name, "1 or 2", (int)n);
    ray_t* x = args[0];
    int64_t rows = 1;
    if (n == 2) {
        ray_t* err = ray_shift_rows_arg(args[1], name, &rows);
        if (err) return err;
    }
    if (rows == 0) {
        if (ray_is_lazy(x)) return ray_lazy_shift_zero(x, name);
        if (ray_is_vec(x) || (x && x->type == RAY_LIST)) {
            ray_retain(x);
            return x;
        }
        return ray_error("type", "%s expects a vector input, got %s", name, ray_type_name(x ? x->type : 0));
    }
    if (rows == 1) {
        if (ray_is_lazy(x)) return ray_lazy_append(x, lead ? OP_LEAD : OP_LAG);
        if (ray_is_vec(x)) return ts_start_lazy_unary(x, lead ? OP_LEAD : OP_LAG, lead ? ray_lead_op : ray_lag_op);
    } else if (ray_is_lazy(x)) {
        ray_retain(x);
        ray_t* v = ray_lazy_materialize(x);   /* consumes the ref */
        if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("type", "%s: a lazy argument answered no value", name);
        ray_t* r = ts_shift_fn((ray_t*[]){ v, args[1] }, 2, lead);
        ray_release(v);
        return r;
    } else if (ray_is_vec(x)) {
        return shift_vec_eager(x, lead, rows);
    }
    if (ray_is_empty_list(x)) { ray_retain(x); return x; }   /* (list) in, (list) out (#1790) */
    if (x && x->type == RAY_LIST) return shift_vec_eager(x, lead, rows);   /* its cells move (#2175) */
    return ray_error("type", "%s expects a vector input, got %s", name, ray_type_name(x ? x->type : 0));
}

ray_t* ray_lag_fn(ray_t** args, int64_t n)  { return ts_shift_fn(args, n, false); }
ray_t* ray_lead_fn(ray_t** args, int64_t n) { return ts_shift_fn(args, n, true); }

ray_t* ray_deltas_fn(ray_t* x) {
    if (ray_is_lazy(x)) return ray_lazy_append(x, OP_DELTAS);
    if (ray_is_vec(x)) return ts_start_lazy_unary(x, OP_DELTAS, ray_deltas_op);
    if (ray_is_empty_list(x)) { ray_retain(x); return x; }   /* (list) in, (list) out (#1790) */
    return ray_error("type", "deltas expects a vector input, got %s", ray_type_name(x ? x->type : 0));
}

ray_t* ray_ratios_fn(ray_t* x) {
    if (ray_is_lazy(x)) return ray_lazy_append(x, OP_RATIOS);
    if (ray_is_vec(x)) return ts_start_lazy_unary(x, OP_RATIOS, ray_ratios_op);
    ray_t* el_ = ray_empty_list_as(x, RAY_I64);   /* (list): as the empty I64 vector (#1790) */
    if (el_) { ray_t* r_ = ray_ratios_fn(el_); ray_release(el_); return r_; }
    return ray_error("type", "ratios expects a vector input, got %s", ray_type_name(x ? x->type : 0));
}

ray_t* ray_fills_fn(ray_t* x) {
    if (ray_is_lazy(x)) return ray_lazy_append(x, OP_FILLS);
    if (ray_is_vec(x)) return ts_start_lazy_unary(x, OP_FILLS, ray_fills_op);
    if (x && x->type == RAY_TABLE) {
        int64_t ncols = ray_table_ncols(x);
        ray_t* out = ray_table_new(ncols);
        if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);

        for (int64_t c = 0; c < ncols; c++) {
            ray_t* col = ray_table_col_idx(x, c);
            if (col && RAY_IS_ERR(col)) { ray_release(out); return col; }
            ray_t* filled = fills_vec_eager(col);
            if (!filled || RAY_IS_ERR(filled)) {
                ray_release(out);
                return filled ? filled : ray_error("oom", NULL);
            }

            out = ray_table_add_col(out, ray_table_col_name(x, c), filled);
            ray_release(filled);
            if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
        }
        return out;
    }
    if (ray_is_empty_list(x)) { ray_retain(x); return x; }   /* (list) in, (list) out (#1790) */
    return ray_error("type", "fills expects a vector or table input, got %s", ray_type_name(x ? x->type : 0));
}

ray_t* ray_sums_fn(ray_t* x) {
    if (ray_is_lazy(x)) return ray_lazy_append(x, OP_SUMS);
    if (ray_is_vec(x)) return ts_start_lazy_unary(x, OP_SUMS, ray_sums_op);
    if (ray_is_empty_list(x)) { ray_retain(x); return x; }   /* (list) in, (list) out (#1790) */
    return ray_error("type", "sums expects a vector input, got %s", ray_type_name(x ? x->type : 0));
}

ray_t* ray_avgs_fn(ray_t* x) {
    if (ray_is_lazy(x)) return ray_lazy_append(x, OP_AVGS);
    if (ray_is_vec(x)) return ts_start_lazy_unary(x, OP_AVGS, ray_avgs_op);
    ray_t* el_ = ray_empty_list_as(x, RAY_I64);   /* (list): as the empty I64 vector (#1790) */
    if (el_) { ray_t* r_ = ray_avgs_fn(el_); ray_release(el_); return r_; }
    return ray_error("type", "avgs expects a vector input, got %s", ray_type_name(x ? x->type : 0));
}

ray_t* ray_mins_fn(ray_t* x) {
    if (ray_is_lazy(x)) return ray_lazy_append(x, OP_MINS);
    if (ray_is_vec(x)) return ts_start_lazy_unary(x, OP_MINS, ray_mins_op);
    if (ray_is_empty_list(x)) { ray_retain(x); return x; }   /* (list) in, (list) out (#1790) */
    return ray_error("type", "mins expects a vector input, got %s", ray_type_name(x ? x->type : 0));
}

ray_t* ray_maxs_fn(ray_t* x) {
    if (ray_is_lazy(x)) return ray_lazy_append(x, OP_MAXS);
    if (ray_is_vec(x)) return ts_start_lazy_unary(x, OP_MAXS, ray_maxs_op);
    if (ray_is_empty_list(x)) { ray_retain(x); return x; }   /* (list) in, (list) out (#1790) */
    return ray_error("type", "maxs expects a vector input, got %s", ray_type_name(x ? x->type : 0));
}

ray_t* ray_prds_fn(ray_t* x) {
    if (ray_is_lazy(x)) return ray_lazy_append(x, OP_PRDS);
    if (ray_is_vec(x)) return ts_start_lazy_unary(x, OP_PRDS, ray_prds_op);
    if (ray_is_empty_list(x)) { ray_retain(x); return x; }   /* (list) in, (list) out (#1790) */
    return ray_error("type", "prds expects a vector input, got %s", ray_type_name(x ? x->type : 0));
}

ray_t* ray_differ_fn(ray_t* x) {
    if (ray_is_lazy(x)) return ray_lazy_append(x, OP_DIFFER);
    if (ray_is_vec(x)) return ts_start_lazy_unary(x, OP_DIFFER, ray_differ_op);
    ray_t* el_ = ray_empty_list_as(x, RAY_I64);   /* (list): as the empty I64 vector (#1790) */
    if (el_) { ray_t* r_ = ray_differ_fn(el_); ray_release(el_); return r_; }
    return ray_error("type", "differ expects a vector input, got %s", ray_type_name(x ? x->type : 0));
}

ray_t* ray_msum_fn(ray_t* n, ray_t* x) {
    return ts_moving_fn(n, x, OP_MSUM);
}

ray_t* ray_mavg_fn(ray_t* n, ray_t* x) {
    return ts_moving_fn(n, x, OP_MAVG);
}

ray_t* ray_mmin_fn(ray_t* n, ray_t* x) {
    return ts_moving_fn(n, x, OP_MMIN);
}

ray_t* ray_mmax_fn(ray_t* n, ray_t* x) {
    return ts_moving_fn(n, x, OP_MMAX);
}

ray_t* ray_mcount_fn(ray_t* n, ray_t* x) {
    return ts_moving_fn(n, x, OP_MCOUNT);
}

ray_t* ray_mvar_fn(ray_t* n, ray_t* x) {
    return ts_moving_fn(n, x, OP_MVAR);
}

ray_t* ray_mdev_fn(ray_t* n, ray_t* x) {
    return ts_moving_fn(n, x, OP_MDEV);
}

/* (reverse x) — reverse a vector, table's rows, or dictionary's entries */
ray_t* ray_reverse_fn(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x;

    /* Extend an existing lazy chain. */
    if (ray_is_lazy(x)) return ray_lazy_append(x, OP_REVERSE);
    /* A .parquet.scan source is the table it reads (see ray_take_fn). */
    ray_t* scan = ray_parquet_source_table(x);
    if (scan) {
        if (RAY_IS_ERR(scan)) return scan;
        ray_t* r = ray_reverse_fn(scan); ray_release(scan); return r;
    }

    if (ray_is_atom(x)) { ray_retain(x); return x; }

    if (x->type == RAY_TABLE) {
        int64_t nrows = ray_table_nrows(x);
        ray_t* ids = ray_vec_new(RAY_I64, nrows);
        if (!ids || RAY_IS_ERR(ids)) return ids ? ids : ray_error("oom", NULL);
        ids->len = nrows;
        int64_t* rows = (int64_t*)ray_data(ids);
        for (int64_t i = 0; i < nrows; i++) rows[i] = nrows - 1 - i;
        ray_t* result = ray_at_fn(x, ids);
        ray_release(ids);
        return result;
    }

    if (x->type == RAY_DICT) {
        ray_t* keys = ray_dict_keys(x);
        ray_t* vals = ray_dict_vals(x);
        if (!keys || !vals) return ray_error("domain", "reverse: malformed dictionary");
        ray_t* nk = ray_is_vec(keys) ? reverse_vec_eager(keys) : ray_reverse_fn(keys);
        if (!nk || RAY_IS_ERR(nk)) return nk ? nk : ray_error("oom", NULL);
        ray_t* nv = ray_is_vec(vals) ? reverse_vec_eager(vals) : ray_reverse_fn(vals);
        return ray_dict_new(nk, nv);
    }

    /* Typed vector path: start a fresh lazy chain.  The DAG executor will
     * call reverse_vec_eager() when the chain is materialised. */
    if (ray_is_vec(x)) {
        ray_graph_t* g = ray_graph_new_small(NULL);
        if (!g) return ray_error("oom", NULL);
        ray_op_t* in = ray_graph_input_vec(g, x);
        ray_op_t* op = ray_reverse_op(g, in);
        return ray_lazy_wrap(g, op);
    }

    /* Boxed list path — eager (DAG cannot yet express list reversal) */
    ray_t* _bx = NULL;
    x = unbox_vec_arg(x, &_bx);
    if (RAY_IS_ERR(x)) return x;
    if (!is_list(x)) { if (_bx) ray_release(_bx); return ray_error("type", "reverse: argument must be a list, got %s", ray_type_name(x->type)); }
    int64_t len = ray_len(x);
    ray_t** elems = (ray_t**)ray_data(x);

    ray_t* result = ray_alloc(len * sizeof(ray_t*));
    if (!result) { if (_bx) ray_release(_bx); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    result->len = len;
    ray_t** out = (ray_t**)ray_data(result);
    for (int64_t i = 0; i < len; i++) {
        ray_retain(elems[len - 1 - i]);
        out[i] = elems[len - 1 - i];
    }
    if (_bx) ray_release(_bx);
    return result;
}

/* ══════════════════════════════════════════
 * Binary search
 * ══════════════════════════════════════════ */

/* The engine's random stream (ops/rand.h): rand() % max, which it
 * replaced (#1898), never went past RAND_MAX (2^31 - 1, or 32767 on
 * Windows) and was biased towards the smaller values. */
static _Atomic uint64_t g_rand_pos;

uint64_t ray_rand_reserve(uint64_t n) {
    return atomic_fetch_add_explicit(&g_rand_pos, n, memory_order_relaxed);
}

/* (rand n max) → vector of n random i64, uniform in [0, max) */
ray_t* ray_rand_fn(ray_t* a, ray_t* b) {
    if (!ray_is_atom(a) || !ray_is_atom(b)) return ray_error("type", "rand: count and max must be atoms, got %s and %s", ray_type_name(a->type), ray_type_name(b->type));
    int64_t n, mx;
    if (a->type == -RAY_I64) n = a->i64;
    else if (a->type == -RAY_I32) n = a->i32;
    else return ray_error("type", "rand: count must be an integer, got %s", ray_type_name(a->type));
    if (b->type == -RAY_I64) mx = b->i64;
    else if (b->type == -RAY_I32) mx = b->i32;
    else return ray_error("type", "rand: max must be an integer, got %s", ray_type_name(b->type));
    if (n < 0) return ray_error("domain", "rand: count must be non-negative, got %lld", (long long)n);
    if (mx <= 0) return ray_error("domain", "rand: max must be positive, got %lld", (long long)mx);
    if (n == 0) return ray_vec_new(RAY_I64, 0);
    ray_t* vec = ray_vec_new(RAY_I64, n);
    if (RAY_IS_ERR(vec)) return vec;
    int64_t* d = (int64_t*)ray_data(vec);
    uint64_t z = ray_rand_reserve((uint64_t)n) * RAY_RAND_GAMMA;
    for (int64_t i = 0; i < n; i++) {
        z += RAY_RAND_GAMMA;
        d[i] = (int64_t)ray_rand_below(ray_rand_mix(z), (uint64_t)mx);
    }
    vec->len = n;
    return vec;
}

/* (bin sorted-vec val) → rightmost index where sorted[i] <= val, -1 if none */
ray_t* ray_bin_fn(ray_t* sorted, ray_t* val) {
    if (!ray_is_vec(sorted) || sorted->type != RAY_I64) {
        ray_t* el_ = ray_empty_list_as(sorted, RAY_I64);   /* (list): as the empty I64 vector (#1790) */
        if (el_) { ray_t* r_ = ray_bin_fn(el_, val); ray_release(el_); return r_; }
        return ray_error("type", "bin: sorted arg must be an i64 vector, got %s", ray_type_name(sorted->type));
    }
    int64_t* d = (int64_t*)ray_data(sorted);
    int64_t n = sorted->len;

    if (ray_is_atom(val) && (val->type == -RAY_I64 || val->type == -RAY_I32)) {
        int64_t v = val->i64;
        int64_t lo = 0, hi = n - 1, result = -1;
        while (lo <= hi) {
            int64_t mid = lo + (hi - lo) / 2;
            if (d[mid] <= v) { result = mid; lo = mid + 1; }
            else hi = mid - 1;
        }
        return ray_i64(result);
    }
    if (ray_is_vec(val) && val->type == RAY_I64) {
        int64_t* vals = (int64_t*)ray_data(val);
        int64_t vn = val->len;
        ray_t* rvec = ray_vec_new(RAY_I64, vn);
        if (RAY_IS_ERR(rvec)) return rvec;
        int64_t* out = (int64_t*)ray_data(rvec);
        for (int64_t i = 0; i < vn; i++) {
            int64_t v = vals[i];
            int64_t lo = 0, hi = n - 1, r = -1;
            while (lo <= hi) {
                int64_t mid = lo + (hi - lo) / 2;
                if (d[mid] <= v) { r = mid; lo = mid + 1; }
                else hi = mid - 1;
            }
            out[i] = r;
        }
        rvec->len = vn;
        return rvec;
    }
    return ray_error("type", "bin: val must be an i64 atom or vector, got %s", ray_type_name(val->type));
}

/* (binr sorted-vec val) → leftmost index where sorted[i] >= val */
ray_t* ray_binr_fn(ray_t* sorted, ray_t* val) {
    if (!ray_is_vec(sorted) || sorted->type != RAY_I64) {
        ray_t* el_ = ray_empty_list_as(sorted, RAY_I64);   /* (list): as the empty I64 vector (#1790) */
        if (el_) { ray_t* r_ = ray_binr_fn(el_, val); ray_release(el_); return r_; }
        return ray_error("type", "binr: sorted arg must be an i64 vector, got %s", ray_type_name(sorted->type));
    }
    int64_t* d = (int64_t*)ray_data(sorted);
    int64_t n = sorted->len;

    if (ray_is_atom(val) && (val->type == -RAY_I64 || val->type == -RAY_I32)) {
        int64_t v = val->i64;
        int64_t lo = 0, hi = n - 1, result = n;
        while (lo <= hi) {
            int64_t mid = lo + (hi - lo) / 2;
            if (d[mid] >= v) { result = mid; hi = mid - 1; }
            else lo = mid + 1;
        }
        return ray_i64(result >= n ? n - 1 : result);
    }
    if (ray_is_vec(val) && val->type == RAY_I64) {
        int64_t* vals = (int64_t*)ray_data(val);
        int64_t vn = val->len;
        ray_t* rvec = ray_vec_new(RAY_I64, vn);
        if (RAY_IS_ERR(rvec)) return rvec;
        int64_t* out = (int64_t*)ray_data(rvec);
        for (int64_t i = 0; i < vn; i++) {
            int64_t v = vals[i];
            int64_t lo = 0, hi = n - 1, r = n;
            while (lo <= hi) {
                int64_t mid = lo + (hi - lo) / 2;
                if (d[mid] >= v) { r = mid; hi = mid - 1; }
                else lo = mid + 1;
            }
            out[i] = r >= n ? n - 1 : r;
        }
        rvec->len = vn;
        return rvec;
    }
    return ray_error("type", "binr: val must be an i64 atom or vector, got %s", ray_type_name(val->type));
}

/* ══════════════════════════════════════════
 * Map variants
 * ══════════════════════════════════════════ */

/* (map-left fn fixed vec) → apply fn(fixed, elem) for each elem in vec */
/* Helper for map-left/map-right: iterate over vec calling fn with two args */
static ray_t* map_iterate(ray_t* fn, ray_t* fixed, ray_t* vec, int fixed_is_left) {
    /* If both are scalars, just call once */
    if (!ray_is_vec(vec) && vec->type != RAY_LIST) {
        if (fixed_is_left)
            return call_fn2_elem(fn, fixed, vec, 0);
        else
            return call_fn2_elem(fn, vec, fixed, 1);
    }

    int64_t vn = vec->len;
    ray_t* stack_results[4096];
    ray_t** results = stack_results;
    if (vn > 4096) {
        results = (ray_t**)ray_calloc_raw((size_t)vn * sizeof(ray_t*));
        if (!results) return ray_error("oom", NULL);
    }

    for (int64_t i = 0; i < vn; i++) {
        if (WALK_CANCELLED(i)) {
            results[i] = WALK_CANCEL_ERR();
        } else {
            int alloc = 0;
            ray_t* elem = collection_elem(vec, i, &alloc);
            if (alloc && (!elem || RAY_IS_ERR(elem))) {   /* never an argument (#1854) */
                results[i] = elem ? elem : ray_error("oom", NULL);   /* boxed here: owned, answered below */
            } else {
                if (fixed_is_left)
                    results[i] = call_fn2(fn, fixed, elem);
                else
                    results[i] = call_fn2(fn, elem, fixed);
                if (alloc) ray_release(elem);
            }
        }
        if (RAY_IS_ERR(results[i])) {
            ray_t* err = results[i];
            for (int64_t j = 0; j < i; j++) ray_release(results[j]);
            if (results != stack_results) ray_free_raw(results);
            return err;
        }
    }
    ray_t* out = ray_enlist_fn(results, vn);
    for (int64_t i = 0; i < vn; i++) ray_release(results[i]);
    if (results != stack_results) ray_free_raw(results);
    return out;
}

/* (map-left fn left right): iterate the LEFT operand, pairing each element with
 * the whole RIGHT → fn(left_i, right).
 * (map-right fn left right): iterate the RIGHT operand, pairing the whole LEFT
 * with each element → fn(left, right_i).
 *
 * The iterated side is fixed by the operator, not auto-detected. When that side
 * is an atom there is nothing to iterate, so fn is applied once to (left,right);
 * for an atomic fn that single call is exactly its broadcast over the other
 * operand, so map-left/map-right agree with plain atomic application there.
 * Every call goes through call_fn2, which routes atomic builtins through the
 * broadcasting engine (so a held vector conforms element-wise) and hands
 * lambdas their arguments whole. */
ray_t* ray_map_left_fn(ray_t** args, int64_t n) {
    if (n != 3) return ray_error("domain", "map-left: requires exactly 3 args (fn, left, right), got %lld", (long long)n);
    /* iterate left (vec), hold right (fixed) → fn(left_i, right) */
    return map_iterate(args[0], args[2], args[1], 0);
}

ray_t* ray_map_right_fn(ray_t** args, int64_t n) {
    if (n != 3) return ray_error("domain", "map-right: requires exactly 3 args (fn, left, right), got %lld", (long long)n);
    /* iterate right (vec), hold left (fixed) → fn(left, right_i) */
    return map_iterate(args[0], args[1], args[2], 1);
}

/* ══════════════════════════════════════════
 * Fold/scan variants
 * ══════════════════════════════════════════ */

/* (fold-left fn init coll) — left fold with explicit initial value */
ray_t* ray_fold_left_fn(ray_t** args, int64_t n) {
    /* Same as (fold fn init coll) — fold already goes left-to-right */
    return ray_fold_fn(args, n);
}

/* (fold-while pred f init coll) — a fold that stops when the running
 * result says stop.
 *
 * Before each step the accumulator is offered to `pred`; a falsy answer
 * ends the fold and yields the accumulator as it stands.  The test comes
 * BEFORE the first element, so a predicate that is false at the start
 * returns `init` untouched and touches nothing.
 *
 * Elements are pulled one at a time via collection_elem, as ray_fold_fn
 * does, never boxed up front: for a primitive whose whole purpose is to
 * stop early, paying for the tail it never reaches would defeat it
 * (issue 588).  Stopping at element three of a million costs three boxed
 * atoms, not a million. */
ray_t* ray_fold_while_fn(ray_t** args, int64_t n) {
    if (n != 4) return ray_error("domain", "fold-while: requires exactly 4 args (pred, fn, init, coll), got %lld", (long long)n);
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);

    ray_t* pred = args[0];
    ray_t* fn   = args[1];
    ray_t* coll = args[3];
    if (!is_collection(coll))
        return ray_error("type", "fold-while: coll arg must be a collection, got %s", ray_type_name(coll->type));

    ray_retain(args[2]);
    ray_t* acc = args[2];
    int64_t len = ray_len(coll);
    for (int64_t i = 0; i < len; i++) {
        if (WALK_CANCELLED(i)) { ray_release(acc); return WALK_CANCEL_ERR(); }
        ray_t* keep = call_fn1(pred, acc);
        if (ray_is_lazy(keep)) keep = ray_lazy_materialize(keep);
        if (RAY_IS_ERR(keep)) { ray_release(acc); return keep; }
        int go = is_truthy(keep);
        ray_release(keep);
        if (!go) return acc;

        int alloc = 0;
        ray_t* elem = collection_elem(coll, i, &alloc);
        if (alloc && (!elem || RAY_IS_ERR(elem))) {   /* never an argument (#1854) */
            ray_release(acc);                         /* owned here */
            return elem ? elem : ray_error("oom", NULL);   /* boxed here: owned, the answer */
        }
        ray_t* next = call_fn2(fn, acc, elem);
        if (alloc) ray_release(elem);
        ray_release(acc);
        if (RAY_IS_ERR(next)) return next;
        acc = next;
    }
    return acc;
}

/* (fold-right fn init coll) — right fold */
ray_t* ray_fold_right_fn(ray_t** args, int64_t n) {
    if (n < 2) return ray_error("domain", "fold-right: requires at least 2 args (fn and vec), got %lld", (long long)n);
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);

    ray_t* fn = args[0];
    ray_t* coll = args[n == 2 ? 1 : 2];
    if (RAY_IS_ERR(coll)) return coll;
    if (!is_collection(coll)) return ray_error("type", "fold-right: vec arg must be a list, got %s", ray_type_name(coll->type));
    int64_t len = ray_len(coll);
    ray_t* acc;
    int64_t start;
    if (n == 2) {
        /* (fold-right fn vec) — use last element as initial value */
        if (len == 0) return ray_error("domain", "fold-right: empty list has no initial value, got %lld", (long long)len);
        acc = iter_elem_owned(coll, len - 1);
        if (RAY_IS_ERR(acc)) return acc;
        start = len - 2;
    } else {
        /* (fold-right fn init coll) */
        ray_retain(args[1]);
        acc = args[1];
        start = len - 1;
    }
    for (int64_t i = start; i >= 0; i--) {
        if (WALK_CANCELLED(i)) { ray_release(acc); return WALK_CANCEL_ERR(); }
        int owned = 0;
        ray_t* elem = iter_elem(coll, i, &owned);
        ray_t* next = RAY_IS_ERR(elem) ? elem : call_fn2(fn, elem, acc);
        if (owned) ray_release(elem);
        ray_release(acc);
        if (RAY_IS_ERR(next)) return next;
        acc = next;
    }
    return acc;
}

/* (converge fn x) or (converge n-or-pred fn x) — iterate unary fn from x
 * until fixed point (or cycle back to initial value), for n steps, or while
 * pred holds (the f/[x], n f/[x], and pred f/[x] forms). */
ray_t* ray_converge_fn(ray_t** args, int64_t n) {
    if (n < 2 || n > 3)
        return ray_error("domain", "converge: requires 2 or 3 args (fn x) or (n-or-pred fn x), got %lld", (long long)n);
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);

    if (n == 2) {
        ray_t* fn = args[0];
        ray_t* init = args[1];
        ray_retain(init);
        ray_t* cur = init;
        for (int64_t step = 0; ; step++) {
            if (WALK_CANCELLED(step)) { ray_release(cur); return WALK_CANCEL_ERR(); }
            ray_t* next = call_fn1(fn, cur);
            if (ray_is_lazy(next)) next = ray_lazy_materialize(next);
            if (!next || RAY_IS_ERR(next)) {
                ray_release(cur);
                return next ? next : ray_error("oom", NULL);
            }
            ray_t* same_cur = ray_identical_fn(next, cur);
            if (!same_cur || RAY_IS_ERR(same_cur)) {
                ray_release(next);
                ray_release(cur);
                return same_cur ? same_cur : ray_error("oom", NULL);
            }
            bool hit = same_cur->b8;
            ray_release(same_cur);
            if (hit) {
                ray_release(next);
                return cur;
            }
            if (step > 0) {
                ray_t* same_init = ray_identical_fn(next, init);
                if (!same_init || RAY_IS_ERR(same_init)) {
                    ray_release(next);
                    ray_release(cur);
                    return same_init ? same_init : ray_error("oom", NULL);
                }
                bool cycled = same_init->b8;
                ray_release(same_init);
                if (cycled) {
                    ray_release(next);
                    return cur;
                }
            }
            ray_release(cur);
            cur = next;
        }
    }

    ray_t* ctl = args[0];
    ray_t* fn = args[1];
    ray_t* start = args[2];
    if (ctl && (ctl->type == -RAY_I64 || ctl->type == -RAY_I32 || ctl->type == -RAY_I16) &&
        !RAY_ATOM_IS_NULL(ctl)) {
        int64_t count = as_i64(ctl);
        if (count < 0)
            return ray_error("range", "converge: iteration count must be non-negative");
        ray_retain(start);
        ray_t* cur = start;
        for (int64_t i = 0; i < count; i++) {
            if (WALK_CANCELLED(i)) { ray_release(cur); return WALK_CANCEL_ERR(); }
            ray_t* next = call_fn1(fn, cur);
            if (ray_is_lazy(next)) next = ray_lazy_materialize(next);
            ray_release(cur);
            if (!next || RAY_IS_ERR(next))
                return next ? next : ray_error("oom", NULL);
            cur = next;
        }
        return cur;
    }

    ray_retain(start);
    ray_t* cur = start;
    for (int64_t step = 0; ; step++) {
        if (WALK_CANCELLED(step)) { ray_release(cur); return WALK_CANCEL_ERR(); }
        ray_t* keep = call_fn1(ctl, cur);
        if (ray_is_lazy(keep)) keep = ray_lazy_materialize(keep);
        if (!keep || RAY_IS_ERR(keep)) {
            ray_release(cur);
            return keep ? keep : ray_error("oom", NULL);
        }
        int go = is_truthy(keep);
        ray_release(keep);
        if (!go) return cur;
        ray_t* next = call_fn1(fn, cur);
        if (ray_is_lazy(next)) next = ray_lazy_materialize(next);
        ray_release(cur);
        if (!next || RAY_IS_ERR(next))
            return next ? next : ray_error("oom", NULL);
        cur = next;
    }
}

/* (scan-left fn vec) or (scan-left fn init vec) — running left fold (same as scan) */
ray_t* ray_scan_left_fn(ray_t** args, int64_t n) {
    return ray_scan_fn(args, n);
}

/* (scan-right fn vec) or (scan-right fn init vec) — running right fold, returns list of partial results */
ray_t* ray_scan_right_fn(ray_t** args, int64_t n) {
    if (n < 2 || n > 3) return ray_error("domain", "scan-right: requires 2 or 3 args (fn [init] vec), got %lld", (long long)n);
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);

    ray_t* fn = args[0];
    ray_t* init = (n == 3) ? args[1] : NULL;
    ray_t* coll = args[n == 2 ? 1 : 2];
    if (RAY_IS_ERR(coll)) return coll;
    if (!is_collection(coll)) return ray_error("type", "scan-right: vec arg must be a list, got %s", ray_type_name(coll->type));
    int64_t len = ray_len(coll);

    ray_t* result = ray_alloc(len * sizeof(ray_t*));
    if (!result) return ray_error("oom", NULL);
    result->type = RAY_LIST;
    result->len = 0;
    if (len == 0) return result;
    ray_t** out = (ray_t**)ray_data(result);

    /* Filled from the end, so the error path releases the tail by hand. */
    if (init) {
        int owned = 0;
        ray_t* elem = iter_elem(coll, len - 1, &owned);
        ray_t* last = RAY_IS_ERR(elem) ? elem : call_fn2(fn, elem, init);
        if (owned) ray_release(elem);
        if (RAY_IS_ERR(last)) { ray_release(result); return last; }
        out[len - 1] = last;
    } else {
        out[len - 1] = iter_elem_owned(coll, len - 1);
        if (RAY_IS_ERR(out[len - 1])) { ray_t* err = out[len - 1]; ray_release(result); return err; }
    }
    for (int64_t i = len - 2; i >= 0; i--) {
        if (WALK_CANCELLED(i)) {
            for (int64_t j = i + 1; j < len; j++) ray_release(out[j]);
            ray_release(result);
            return WALK_CANCEL_ERR();
        }
        int owned = 0;
        ray_t* elem = iter_elem(coll, i, &owned);
        ray_t* next = RAY_IS_ERR(elem) ? elem : call_fn2(fn, elem, out[i + 1]);
        if (owned) ray_release(elem);
        if (RAY_IS_ERR(next)) {
            for (int64_t j = i + 1; j < len; j++) ray_release(out[j]);
            ray_release(result);
            return next;
        }
        out[i] = next;
    }
    result->len = len;
    return result;
}
