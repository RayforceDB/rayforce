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

#include "vec.h"
#include "core/platform.h"
#include "mem/heap.h"
#include "mem/cow.h"
#include "vec/growth.h"
#include "table/sym.h"
#include "table/domain.h"
#include "vec/embedding.h"
#include "vec/str.h"
#include "ops/idxop.h"
#include "ops/ops.h"   /* RAY_IS_PARTED */
#include "lang/format.h"  /* ray_type_name */
#include <stddef.h>
#include <string.h>
#include <stdlib.h>

/* qsort comparator for (idx, original_k) pairs in ray_vec_insert_many.
 * Sorts primarily by idx ascending; ties break by original k to preserve
 * stable-sort semantics (matches the previous insertion-sort behaviour). */
static int pair_cmp_idx_then_k(const void* a, const void* b) {
    const int64_t* pa = (const int64_t*)a;
    const int64_t* pb = (const int64_t*)b;
    if (pa[0] != pb[0]) return (pa[0] > pb[0]) - (pa[0] < pb[0]);
    return (pa[1] > pb[1]) - (pa[1] < pb[1]);
}

/* Sentinel null test on a raw generation-0 element array.  F64/F32 use
 * (x != x) to detect any NaN bit pattern; SYM tests id 0 at the width class
 * in `attrs`; BOOL/U8 are non-nullable and return false. */
bool ray_raw_is_null(int8_t type, uint8_t attrs, const void* p, int64_t idx) {
    switch (type) {
        case RAY_F64: { double x = ((const double*)p)[idx]; return x != x; }
        case RAY_F32: { float x = ((const float*)p)[idx];   return x != x; }
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP: return ((const int64_t*)p)[idx] == NULL_I64;
        case RAY_I32: case RAY_DATE: case RAY_TIME: return ((const int32_t*)p)[idx] == NULL_I32;
        case RAY_I16: return ((const int16_t*)p)[idx] == NULL_I16;
        case RAY_SYM: return ray_read_sym(p, idx, RAY_SYM, attrs) == 0;
        case RAY_STR: return ((const ray_str_t*)p)[idx].len == 0;
        case RAY_GUID: {
            /* GUID null = 16 all-zero bytes (canonical convention). */
            static const uint8_t Z[16] = {0};
            return memcmp((const uint8_t*)p + idx * 16, Z, 16) == 0;
        }
        default: return false;     /* BOOL, U8: non-nullable */
    }
}

/* Sentinel-based per-element null test.  Caller guarantees v is a
 * non-slice vector (type > 0) and idx is in range.  Returns true iff
 * payload[idx] equals the type-correct NULL_* sentinel.  SYM is resolved
 * (width-aware) by ray_vec_is_null before it gets here. */
static inline bool sentinel_is_null(const ray_t* v, int64_t idx) {
    return ray_raw_is_null(v->type, v->attrs, ray_data((ray_t*)v), idx);
}

/* Raise HAS_NULLS when `cell`, just written into `v`, holds its type's
 * null sentinel.  A written sentinel is a null from the moment it is
 * written (#2520), as it is from ray_vec_from_raw and the #841 and #1340
 * producers; without the flag it read as a value until some other cell
 * was nulled.  Types without a null (BOOL, U8, LIST, TABLE) never raise. */
static inline __attribute__((always_inline)) void vec_mark_written_null(ray_t* v, const void* cell) {
    if (v->attrs & RAY_ATTR_HAS_NULLS) return;
    bool null;
    switch (v->type) {
        case RAY_F64: { double x; memcpy(&x, cell, 8); null = x != x; break; }
        case RAY_F32: { float x; memcpy(&x, cell, 4); null = x != x; break; }
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP: { int64_t x; memcpy(&x, cell, 8); null = x == NULL_I64; break; }
        case RAY_I32: case RAY_DATE: case RAY_TIME: { int32_t x; memcpy(&x, cell, 4); null = x == NULL_I32; break; }
        case RAY_I16: { int16_t x; memcpy(&x, cell, 2); null = x == NULL_I16; break; }
        case RAY_GUID: { uint64_t a, b; memcpy(&a, cell, 8); memcpy(&b, (const char*)cell + 8, 8); null = (a | b) == 0; break; }
        case RAY_SYM: null = ray_read_sym(cell, 0, RAY_SYM, v->attrs) == 0; break;
        default: return;   /* BOOL, U8, LIST, TABLE hold no null */
    }
    if (null) v->attrs |= RAY_ATTR_HAS_NULLS;
}

/* Does any of the n cells at p hold its type's null sentinel?  Each block of
 * cells is tested without a branch, so the compare vectorizes; the scan
 * stops at the first block with a null.  Types without a null (BOOL, U8,
 * LIST, TABLE) answer false. */
#define RUN_HAS_NULL(T, NUL)                                                  \
    do {                                                                      \
        const T* a = (const T*)p;                                             \
        for (int64_t b = 0; b < n; b += 4096) {                               \
            int64_t e = n - b < 4096 ? n : b + 4096;                          \
            bool any = false;                                                 \
            for (int64_t i = b; i < e; i++) { T x = a[i]; any |= (NUL); }     \
            if (any) return true;                                             \
        }                                                                     \
        return false;                                                         \
    } while (0)

static bool raw_run_has_null(int8_t type, uint8_t attrs, const void* p, int64_t n) {
    switch (type) {
        case RAY_F64: RUN_HAS_NULL(double, x != x);
        case RAY_F32: RUN_HAS_NULL(float, x != x);
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP: RUN_HAS_NULL(int64_t, x == NULL_I64);
        case RAY_I32: case RAY_DATE: case RAY_TIME: RUN_HAS_NULL(int32_t, x == NULL_I32);
        case RAY_I16: RUN_HAS_NULL(int16_t, x == NULL_I16);
        case RAY_GUID: {
            const uint64_t* a = (const uint64_t*)p;
            for (int64_t i = 0; i < n; i++)
                if ((a[2 * i] | a[2 * i + 1]) == 0) return true;
            return false;
        }
        case RAY_SYM:   /* the null symbol is id 0 at every width */
            switch (attrs & RAY_SYM_W_MASK) {
                case RAY_SYM_W8:  RUN_HAS_NULL(uint8_t, x == 0);
                case RAY_SYM_W16: RUN_HAS_NULL(uint16_t, x == 0);
                case RAY_SYM_W32: RUN_HAS_NULL(uint32_t, x == 0);
                default:          RUN_HAS_NULL(int64_t, x == 0);
            }
        default: return false;
    }
}
#undef RUN_HAS_NULL

/* Raise HAS_NULLS when one of the n cells written at row `from` of v holds
 * its type's null sentinel, as ray_vec_from_raw does for its cells (#2594). */
static void vec_mark_written_nulls(ray_t* v, int64_t from, int64_t n) {
    if (v->attrs & RAY_ATTR_HAS_NULLS) return;
    uint8_t esz = ray_sym_elem_size(v->type, v->attrs);
    if (raw_run_has_null(v->type, v->attrs, (const char*)ray_data(v) + (size_t)from * esz, n))
        v->attrs |= RAY_ATTR_HAS_NULLS;
}

/* Copy n cells of esz bytes from src to row `from` of v and raise HAS_NULLS
 * when one is a null sentinel.  The scan reads each chunk just copied, while
 * it is still in the first-level cache, so a long run is read from memory
 * once; after the first null the rest is a plain copy (#2594). */
static void vec_copy_mark_nulls(ray_t* v, int64_t from, const void* src, int64_t n, uint8_t esz) {
    char* dst = (char*)ray_data(v) + (size_t)from * esz;
    const char* s = (const char*)src;
    int64_t i = 0;
    while (i < n && !(v->attrs & RAY_ATTR_HAS_NULLS)) {
        int64_t k = n - i < 1024 ? n - i : 1024;
        memcpy(dst + (size_t)i * esz, s + (size_t)i * esz, (size_t)k * esz);
        if (raw_run_has_null(v->type, v->attrs, dst + (size_t)i * esz, k))
            v->attrs |= RAY_ATTR_HAS_NULLS;
        i += k;
    }
    if (i < n) memcpy(dst + (size_t)i * esz, s + (size_t)i * esz, (size_t)(n - i) * esz);
}

/* In-place drop of attached index — caller must hold a unique ref (rc==1)
 * on `v` itself.  Used by mutation paths to invalidate the (now stale)
 * index before writing.  HAS_NULLS was preserved through the attachment
 * so it needs no restoration.
 *
 * Shared-index case: `v` may share its index ray_t with another vec
 * (e.g. after ray_cow followed by ray_retain_owned_refs, both copies
 * point at the same RAY_INDEX with rc==2).  We must NOT clobber the
 * saved-aux bytes inside a shared index — the other holder still
 * reads them.  Detect rc>1 and copy the saved pointers via
 * ray_index_retain_saved instead of moving them out. */
static inline void vec_drop_index_inplace(ray_t* v) {
    /* Any payload/length mutation invalidates the physical-order promise,
     * even when no accelerator index is attached. */
    v->attrs &= (uint8_t)~RAY_ATTR_SORTED;
    if (!(v->attrs & RAY_ATTR_HAS_INDEX)) return;
    ray_t* idx = v->index;
    ray_index_t* ix = ray_index_payload(idx);
    /* A mapped index (mmod 1) rides the column file's mapping: copies of
     * the column borrow it without a reference, and the mapping's owner
     * unmaps it.  Dropping it from a vector only detaches it — the
     * snapshot stays for the other holders and nothing is released. */
    bool mapped = idx->mmod == 1;
    bool shared = mapped || ray_atomic_load(&idx->rc) > 1;

    if (shared) {
        /* Take our own retained references to the saved-pointer slots
         * (str_pool etc.) so the bytes we copy into v->aux
         * are validly owned by v.  Leave the index's snapshot intact for
         * the other holder. */
        ray_index_retain_saved(ix);
    }
    memcpy(v->aux, ix->saved_aux, 16);
    if (!shared) {
        /* Sole owner: about to release idx, so neutralize its snapshot
         * to prevent ray_index_release_saved from double-releasing the
         * pointers we just transferred to v. */
        memset(ix->saved_aux, 0, 16);
        ix->saved_attrs = 0;
    }
    v->attrs &= (uint8_t)~RAY_ATTR_HAS_INDEX;
    if (!mapped) ray_release(idx);
}

/* An append that grows `v` in place keeps a hash index: it is taken off v
 * before v grows and extended over the appended rows after (see
 * ray_index_append_take).  Any other index is dropped, as any other
 * mutation drops it.  Returns the taken index, or NULL. */
static inline ray_t* vec_take_index_for_append(ray_t* v) {
    v->attrs &= (uint8_t)~RAY_ATTR_SORTED;
    if (!(v->attrs & RAY_ATTR_HAS_INDEX)) return NULL;
    ray_t* keep = ray_index_append_take(v);
    if (!keep) vec_drop_index_inplace(v);
    return keep;
}

/* The append failed: `vec` (the caller's vector itself, or a copy about to
 * be released) gets back the index taken from it, unchanged. */
static inline void vec_index_untake(ray_t* vec, const ray_t* original, ray_t* keep) {
    if (!keep) return;
    if (vec == original) ray_index_append_extend(vec, keep, vec->len);
    else ray_release(keep);
}

/* A STR writer (ray_str_vec_set, _append, _compact) takes the index off the
 * vector it writes — its own, or the copy ray_cow made — before it touches
 * the pool: a hash describes the old strings, and the index's saved aux
 * names the pool the vector had when it was attached, holding no reference
 * to it, so a drop after the write swapped the pool would put back a freed
 * one (#3394).  Bytes 8-15 (str_pool) were never displaced by the index
 * (attach_finalize), so only bytes 0-7 come back.  Returns the index, with
 * the vector's reference to it (none for a mapped one); the writer drops it
 * on success (str_vec_index_done) and gives it back on failure
 * (str_vec_index_untake).  Free for a vector without an index. */
static inline ray_t* str_vec_index_take(ray_t* v) {
    if (RAY_LIKELY(!(v->attrs & RAY_ATTR_HAS_INDEX))) return NULL;
    ray_t* idx = v->index;
    memcpy(v->aux, ray_index_payload(idx)->saved_aux, 8);
    v->attrs &= (uint8_t)~RAY_ATTR_HAS_INDEX;
    return idx;
}

static inline void str_vec_index_done(ray_t* idx) {
    if (idx && idx->mmod != 1) ray_release(idx);
}

/* The write failed.  The caller's own vector gets its index back when it
 * still holds the pool the index's snapshot names; a pool the write already
 * made its own (a shared one copied) holds the same bytes, but the
 * snapshot no longer names it, so the index is dropped instead.  A copy
 * about to be abandoned only lets go of its reference. */
static inline void str_vec_index_untake(ray_t* vec, const ray_t* original, ray_t* idx) {
    if (!idx) return;
    if (vec == original &&
        memcmp(ray_index_payload(idx)->saved_aux + 8, vec->aux + 8, 8) == 0) {
        vec->index = idx;
        vec->attrs |= RAY_ATTR_HAS_INDEX;
        return;
    }
    str_vec_index_done(idx);
}

/* --------------------------------------------------------------------------
 * Capacity helpers
 *
 * A vector's capacity is determined by its buddy order:
 *   capacity = (2^order - 32) / elem_size
 * Growth requests include header-aware buddy rounding or explicit direct-block
 * doubling; payload alone is not pre-rounded.
 * -------------------------------------------------------------------------- */

static int64_t vec_capacity(ray_t* vec) {
    /* ray_block_data_bytes handles both buddy blocks (1<<order - 32) and direct
     * mmap'd blocks (exact size - prefix - header); the latter carry a sentinel
     * order, so 1<<order would be garbage. */
    size_t data_space = ray_block_data_bytes(vec);
    uint8_t esz = ray_sym_elem_size(vec->type, vec->attrs);
    if (esz == 0) return 0;
    return (int64_t)(data_space / esz);
}

/* --------------------------------------------------------------------------
 * ray_vec_new
 * -------------------------------------------------------------------------- */

ray_t* ray_vec_new(int8_t type, int64_t capacity) {
    if (!ray_is_vector_type(type))
        return ray_error("type", "vec_new: type must be a positive concrete vector type, got %s", ray_type_name(type));
    if (type == RAY_SYM)
        return ray_sym_vec_new(RAY_SYM_W64, capacity);  /* default: global sym IDs */
    if (capacity < 0) return ray_error("range", "vec_new: capacity must be non-negative, got %lld", (long long)capacity);

    uint8_t esz = ray_elem_size(type);
    size_t data_size = (size_t)capacity * esz;
    if (esz > 1 && data_size / esz != (size_t)capacity)
        return ray_error("oom", NULL);

    ray_t* v = ray_alloc(data_size);
    if (!v) return ray_error("oom", "vec_new(type=%d, cap=%lld): %zu bytes",
                             (int)type, (long long)capacity, data_size);
    if (RAY_IS_ERR(v)) return v;

    v->type = type;
    v->len = 0;
    v->attrs = 0;
    memset(v->aux, 0, 16);
    if (type == RAY_STR) v->str_pool = NULL;

    return v;
}

/* --------------------------------------------------------------------------
 * ray_sym_vec_new — create a RAY_SYM vector with adaptive index width
 *
 * sym_width: RAY_SYM_W8, RAY_SYM_W16, RAY_SYM_W32, or RAY_SYM_W64
 * capacity:  number of elements (rows)
 * -------------------------------------------------------------------------- */

ray_t* ray_sym_vec_new(uint8_t sym_width, int64_t capacity) {
    if ((sym_width & ~RAY_SYM_W_MASK) != 0)
        return ray_error("type", "sym_vec_new: invalid sym width, expected one of RAY_SYM_W8/W16/W32/W64, got %u", (unsigned)sym_width);
    if (capacity < 0) return ray_error("range", "sym_vec_new: capacity must be non-negative, got %lld", (long long)capacity);

    uint8_t esz = (uint8_t)RAY_SYM_ELEM(sym_width);
    size_t data_size = (size_t)capacity * esz;
    if (esz > 1 && data_size / esz != (size_t)capacity)
        return ray_error("oom", NULL);

    ray_t* v = ray_alloc(data_size);
    if (!v) return ray_error("oom", "sym_vec_new(width=%u, cap=%lld): %zu bytes",
                             (unsigned)sym_width, (long long)capacity, data_size);
    if (RAY_IS_ERR(v)) return v;

    v->type = RAY_SYM;
    v->len = 0;
    v->attrs = sym_width;  /* lower 2 bits encode width */
    memset(v->aux, 0, 16);
    /* Every SYM vec carries a non-NULL resolution domain.  This is the
     * single chokepoint all runtime SYM vec construction funnels through;
     * loaded columns are patched in src/store/col.c.  The singleton is
     * immortal — no retain needed. */
    v->sym_domain = ray_sym_runtime_domain();

    return v;
}

/* --------------------------------------------------------------------------
 * ray_sym_vec_adopt_domain
 *
 * An output SYM vec whose cells were COPIED from `in` must resolve over
 * the same dictionary.  Retain-before-release so adopting a vec's own
 * domain is safe; retain/release are no-ops on the runtime singleton, so
 * this is free on the hot (all-runtime) path.  Slice headers keep
 * parent/offset in the aux bytes — never write a domain into one (the
 * accessor resolves through slice_parent anyway).
 * -------------------------------------------------------------------------- */

void ray_sym_vec_adopt_domain(ray_t* out, ray_t* in) {
    if (!out || !in) return;
    if (out->type != RAY_SYM || in->type != RAY_SYM) return;
    if (out->attrs & RAY_ATTR_SLICE) return;

    struct ray_sym_domain_s* dom = ray_sym_vec_domain(in);
    if (out->sym_domain == dom) return;

    ray_sym_domain_retain(dom);
    ray_sym_domain_release(out->sym_domain);
    out->sym_domain = dom;
}

/* Slice headers do not own writable capacity. Build the complete splice while
 * the old view keeps every possibly aliased source byte and domain alive. */
static __attribute__((cold, noinline))
ray_t* vec_splice_slice_cow(ray_t* vec, int64_t idx, const void* src,
                            int64_t count, bool mark) {
    uint8_t esz = ray_sym_elem_size(vec->type, vec->attrs);
    size_t required;
    if (!ray_cell_growth_bytes(vec->len, count, esz, &required))
        return ray_error("oom", NULL);
    int64_t len = vec->len + count;
    ray_t* out = vec->type == RAY_SYM
        ? ray_sym_vec_new(vec->attrs & RAY_SYM_W_MASK, len)
        : ray_vec_new(vec->type, len);
    if (!out || RAY_IS_ERR(out))
        return out ? out : ray_error("oom", NULL);

    size_t prefix = (size_t)idx * esz;
    size_t inserted = (size_t)count * esz;
    size_t suffix = required - prefix - inserted;
    char* dst = ray_data(out);
    const char* old = ray_data(vec);
    if (prefix) memcpy(dst, old, prefix);
    memcpy(dst + prefix, src, inserted);
    if (suffix) memcpy(dst + prefix + inserted, old + prefix, suffix);
    out->len = len;
    if (vec->type == RAY_SYM) ray_sym_vec_adopt_domain(out, vec);
    out->attrs |= (vec->attrs | vec->slice_parent->attrs) & RAY_ATTR_HAS_NULLS;
    if (mark) vec_mark_written_nulls(out, idx, count);   /* a sentinel written is a null (#2520, #2594) */
    ray_release(vec);
    return out;
}

/* --------------------------------------------------------------------------
 * ray_vec_append
 * -------------------------------------------------------------------------- */

static inline __attribute__((always_inline))
ray_t* vec_append_one(ray_t* vec, const void* elem, bool mark) {
    if (!vec || RAY_IS_ERR(vec)) return vec;
    if (!ray_is_vec(vec))
        return ray_error("type", "vec_append: expects a concrete vector type, got %s", ray_type_name(vec->type));
    if (vec->type == RAY_STR) return ray_error("type", "vec_append: str vectors use ray_str_vec_append, got %s", ray_type_name(vec->type));

    if (RAY_UNLIKELY(vec->attrs & RAY_ATTR_SLICE))
        return vec_splice_slice_cow(vec, vec->len, elem, 1, true);

    /* COW: if shared, copy first */
    uint8_t esz = ray_sym_elem_size(vec->type, vec->attrs);
    ray_t* original = vec;
    if (!ray_cow_can_reuse_header(vec)) {
        vec = ray_cow(vec);
        if (!vec || RAY_IS_ERR(vec)) return vec ? vec : ray_error("oom", NULL);   /* a failed copy: the input untouched, never C NULL */
    }

    /* Append changes len + writes data: a hash index is extended over the
     * new row, any other index is now stale. */
    ray_t* keep = vec_take_index_for_append(vec);
    int64_t n0 = vec->len;

    int64_t cap = vec_capacity(vec);

    /* Grow if needed */
    if (vec->len >= cap) {
        ray_t* new_vec = ray_cell_grow_one(vec, esz);
        if (!new_vec || RAY_IS_ERR(new_vec)) {
            vec_index_untake(vec, original, keep);
            ray_cow_abandon(vec, original);   /* the caller keeps its vec (#1857) */
            return new_vec ? new_vec : ray_error("oom", NULL);
        }
        vec = new_vec;
    }

    /* Append element */
    char* dst = (char*)ray_data(vec) + vec->len * esz;
    memcpy(dst, elem, esz);
    if (mark) vec_mark_written_null(vec, dst);
    vec->len++;
    if (keep) ray_index_append_extend(vec, keep, n0);

    return vec;

}

ray_t* ray_vec_append(ray_t* vec, const void* elem) {
    return vec_append_one(vec, elem, true);
}

/* As ray_vec_append without the per-cell sentinel check: for an internal
 * caller that raises HAS_NULLS itself once its run is written (#2520). */
ray_t* ray_vec_append_unmarked(ray_t* vec, const void* elem) {
    return vec_append_one(vec, elem, false);
}

/* --------------------------------------------------------------------------
 * ray_vec_append_raw
 *
 * Append `count` raw elements with one capacity reserve and one memcpy.
 * Same contract as ray_vec_append (COW when shared, a hash index extended
 * over the new rows and any other index dropped, amortized geometric
 * growth, original left alive on failure), minus the
 * per-element call overhead — this is the batch-ingest primitive.
 *
 * The raw cells are copied verbatim, sentinels included, and a sentinel
 * among them is a null from then on: the vector's null flag is raised when
 * one is found, as ray_vec_from_raw does (#2594).  For RAY_SYM the caller
 * must guarantee the ids are in this vector's width and domain.
 * -------------------------------------------------------------------------- */

static ray_t* vec_append_raw_impl(ray_t* vec, const void* src, int64_t count, bool mark) {
    if (!vec || RAY_IS_ERR(vec)) return vec;
    if (!ray_is_vec(vec))
        return ray_error("type", "vec_append_raw: expects a concrete vector type, got %s", ray_type_name(vec->type));
    if (vec->type == RAY_STR) return ray_error("type", "vec_append_raw: str vectors use ray_str_vec_append, got %s", ray_type_name(vec->type));
    if (count < 0) return ray_error("range", "vec_append_raw: count must be non-negative, got %lld", (long long)count);
    if (count == 0) return vec;
    if (!src) return ray_error("domain", "vec_append_raw: source pointer is null but count is %lld", (long long)count);

    uint8_t esz = ray_sym_elem_size(vec->type, vec->attrs);
    size_t required;
    if (!ray_cell_growth_bytes(vec->len, count, esz, &required))
        return ray_error("oom", NULL);

    if (RAY_UNLIKELY(vec->attrs & RAY_ATTR_SLICE))
        return vec_splice_slice_cow(vec, vec->len, src, count, mark);

    ray_t* original = vec;
    if (!ray_cow_can_reuse_header(vec)) {
        vec = ray_cow(vec);
        if (!vec || RAY_IS_ERR(vec)) return vec ? vec : ray_error("oom", NULL);   /* a failed copy: the input untouched, never C NULL */
    }

    /* a hash index is extended over the new rows, any other one dropped */
    ray_t* keep = vec_take_index_for_append(vec);
    int64_t n0 = vec->len;

    int64_t cap = vec_capacity(vec);

    if (vec->len + count > cap) {
        size_t new_data_size;
        if (!ray_cell_growth_request(ray_block_data_bytes(vec), required, &new_data_size))
            goto fail;
        ray_t* new_vec = ray_scratch_realloc(vec, new_data_size);
        if (!new_vec || RAY_IS_ERR(new_vec)) {
            vec_index_untake(vec, original, keep);
            ray_cow_abandon(vec, original);   /* the caller keeps its vec (#1857) */
            return new_vec ? new_vec : ray_error("oom", NULL);
        }
        vec = new_vec;
    }

    if (mark) vec_copy_mark_nulls(vec, vec->len, src, count, esz);   /* a sentinel copied in is a null (#2594) */
    else memcpy((char*)ray_data(vec) + (size_t)vec->len * esz, src, (size_t)count * esz);
    vec->len += count;
    if (keep) ray_index_append_extend(vec, keep, n0);
    return vec;

fail:
    vec_index_untake(vec, original, keep);
    ray_cow_abandon(vec, original);   /* the caller keeps its vec (#1857) */
    return ray_error("oom", NULL);
}

ray_t* ray_vec_append_raw(ray_t* vec, const void* src, int64_t count) {
    return vec_append_raw_impl(vec, src, count, true);
}

/* As ray_vec_append_raw without the sentinel scan: for an internal caller
 * whose cells cannot hold an unmarked null (src/vec/vec.h). */
ray_t* ray_vec_append_raw_unmarked(ray_t* vec, const void* src, int64_t count) {
    return vec_append_raw_impl(vec, src, count, false);
}

/* --------------------------------------------------------------------------
 * ray_vec_reserve
 *
 * Room in the payload block for `additional` more cells past the length of
 * a fixed-width vector: appends totalling that many cells (ray_vec_append,
 * ray_vec_append_raw) then write into the same block, with no regrowth of
 * the cells.  That is the whole promise: what else an append allocates (an
 * attached hash index extended over the new rows) it still allocates.  A
 * growing write, with ray_vec_append_raw's contract: a shared vector is
 * copied, a slice view is detached into a vector of its own, and a failure
 * answers an owned error and leaves the input as it was, the caller's.
 * Only the capacity changes: the length, the cells, an attached index of
 * any kind and the attributes (HAS_NULLS, SORTED, a link, the symbol width
 * and domain) stay.  The answer is the caller's own vector also when
 * `additional` is 0, as ray_str_vec_reserve's is (#2597).
 *
 * An index that rides a column file's mapping (ray_index_borrows_mapping)
 * is not the answer's to keep: the mapping's owner unmaps it, and the
 * answer, a heap vector, may outlive it.  The answer gets a copy of its own
 * (ray_index_own_copy), of whatever kind, also for an `additional` of 0;
 * when there is no memory for it the reserve fails, and the input keeps
 * its index.  It is never dropped.
 *
 * Growth follows the append rule (ray_cell_growth_request), so a reserve
 * called before each batch stays amortized: it may give more room than
 * asked, never less.
 * -------------------------------------------------------------------------- */

/* A slice owns no payload: its visible cells go into a heap vector of its
 * own with room for `cap` cells.  A slice carries no index.  The input is
 * released on success and kept as it was on a failure. */
static __attribute__((cold, noinline))
ray_t* vec_reserve_slice(ray_t* vec, int64_t cap) {
    ray_t* out = vec->type == RAY_SYM
        ? ray_sym_vec_new(vec->attrs & RAY_SYM_W_MASK, cap)
        : ray_vec_new(vec->type, cap);
    if (!out || RAY_IS_ERR(out))
        return out ? out : ray_error("oom", NULL);
    uint8_t esz = ray_sym_elem_size(vec->type, vec->attrs);
    if (vec->len) memcpy(ray_data(out), ray_data(vec), (size_t)vec->len * esz);
    out->len = vec->len;
    if (vec->type == RAY_SYM) ray_sym_vec_adopt_domain(out, vec);
    out->attrs |= vec->attrs & RAY_ATTR_SORTED;
    out->attrs |= (vec->attrs | vec->slice_parent->attrs) & RAY_ATTR_HAS_NULLS;
    ray_release(vec);
    return out;
}

ray_t* ray_vec_reserve(ray_t* vec, int64_t additional) {
    if (!vec || RAY_IS_ERR(vec)) return vec;
    if (!ray_is_vec(vec))
        return ray_error("type", "vec_reserve: expects a concrete vector type, got %s", ray_type_name(vec->type));
    if (vec->type == RAY_STR) return ray_error("type", "vec_reserve: expects a fixed-width vector, got %s", ray_type_name(vec->type));
    if (additional < 0) return ray_error("range", "vec_reserve: additional must be non-negative, got %lld", (long long)additional);

    uint8_t esz = ray_sym_elem_size(vec->type, vec->attrs);
    size_t required;
    if (!ray_cell_growth_bytes(vec->len, additional, esz, &required))
        return ray_error("oom", NULL);   /* checked before anything is copied */

    if (RAY_UNLIKELY(vec->attrs & RAY_ATTR_SLICE))
        return vec_reserve_slice(vec, vec->len + additional);

    /* The answer's own copy of an index on a column file's mapping, made
     * first: a failure here leaves the input wholly as it was. */
    ray_t* own_idx = NULL;
    if (RAY_UNLIKELY((vec->attrs & RAY_ATTR_HAS_INDEX) && ray_index_borrows_mapping(vec->index))) {
        own_idx = ray_index_own_copy(vec->index);
        if (!own_idx) return ray_error("oom", "vec_reserve: no memory to copy the mapped index");
    }

    /* A writable heap block of the caller's own.  A file-mapped vector,
     * shared or held alone, is copied to the heap without releasing it
     * yet (its header cannot move: ray_free unmaps it); a shared heap
     * vector is copied as any growing write copies it. */
    ray_t* original = vec;
    bool mapped = vec->mmod != 0;
    if (RAY_UNLIKELY(mapped)) {
        vec = ray_alloc_copy(vec);
        if (!vec || RAY_IS_ERR(vec)) {
            if (own_idx) ray_release(own_idx);
            return vec ? vec : ray_error("oom", NULL);   /* the input untouched */
        }
    } else if (!ray_cow_can_reuse_header(vec)) {
        vec = ray_cow(vec);
        if (!vec || RAY_IS_ERR(vec)) {
            if (own_idx) ray_release(own_idx);
            return vec ? vec : ray_error("oom", NULL);   /* the input untouched */
        }
    }

    if (vec->len + additional > vec_capacity(vec)) {
        size_t new_data_size;
        if (!ray_cell_growth_request(ray_block_data_bytes(vec), required, &new_data_size))
            goto fail;
        /* The header moves whole: length, attributes and an attached index
         * go with it (ray_scratch_realloc).  NULL leaves vec as it was. */
        ray_t* new_vec = ray_scratch_realloc(vec, new_data_size);
        if (!new_vec || RAY_IS_ERR(new_vec)) {
            if (own_idx) ray_release(own_idx);
            if (mapped) ray_release(vec);              /* the heap copy; the input still the caller's */
            else ray_cow_abandon(vec, original);       /* the caller keeps its vec (#1857) */
            return new_vec ? new_vec : ray_error("oom", NULL);
        }
        vec = new_vec;
    }

    /* Nothing can fail from here.  The borrowed index is swapped for the
     * copy: the copy's saved aux is the borrowed one's, the vector's own
     * bytes under the index.  A borrowed RAY_INDEX block on the mapping
     * holds no reference of vec's; a heap one (a block cloned around
     * mapped children) holds one, released. */
    if (own_idx) {
        ray_t* old = vec->index;
        vec->index = own_idx;
        if (old->mmod != 1) ray_release(old);
    }
    if (mapped) ray_release(original);   /* the caller's reference: unmapped when it was the last */
    return vec;

fail:
    if (own_idx) ray_release(own_idx);
    if (mapped) ray_release(vec);
    else ray_cow_abandon(vec, original);   /* the caller keeps its vec (#1857) */
    return ray_error("oom", NULL);
}

/* --------------------------------------------------------------------------
 * ray_vec_set
 * -------------------------------------------------------------------------- */

/* A view owns only its header: header COW cannot make its payload writable.
 * Keep the old view alive through the element copy: elem may point into its
 * last retained parent. Ordinary vector writes do not take this cold path. */
static __attribute__((cold, noinline))
ray_t* vec_set_slice_cow(ray_t* vec, int64_t idx, const void* elem) {
    uint8_t esz = ray_sym_elem_size(vec->type, vec->attrs);
    ray_t* out = vec->type == RAY_SYM
        ? ray_sym_vec_new(vec->attrs & RAY_SYM_W_MASK, vec->len)
        : ray_vec_new(vec->type, vec->len);
    if (!out) return ray_error("oom", NULL);
    if (RAY_IS_ERR(out)) return out;
    out->len = vec->len;
    memcpy(ray_data(out), ray_data(vec), (size_t)vec->len * esz);
    if (vec->type == RAY_SYM) ray_sym_vec_adopt_domain(out, vec);
    /* Preserve stored hints, not SYM's always-conservative row-kernel gate.
     * Public slices are flattened to their ultimate parent. */
    if ((vec->attrs | vec->slice_parent->attrs) & RAY_ATTR_HAS_NULLS)
        out->attrs |= RAY_ATTR_HAS_NULLS;
    memcpy((char*)ray_data(out) + (size_t)idx * esz, elem, esz);
    if (ray_raw_is_null(out->type, out->attrs, ray_data(out), idx))
        out->attrs |= RAY_ATTR_HAS_NULLS;
    ray_release(vec);
    return out;
}

ray_t* ray_vec_set(ray_t* vec, int64_t idx, const void* elem) {
    if (!vec || RAY_IS_ERR(vec)) return vec;
    if (vec->type == RAY_STR) return ray_error("type", "vec_set: str vectors use ray_str_vec_set, got %s", ray_type_name(vec->type));
    if (idx < 0 || idx >= vec->len)
        return ray_error("range", "vec_set: index out of bounds [0,%lld), got %lld", (long long)vec->len, (long long)idx);

    if (RAY_UNLIKELY(vec->attrs & RAY_ATTR_SLICE))
        return vec_set_slice_cow(vec, idx, elem);

    /* COW: if shared, copy first */
    vec = ray_cow(vec);
    if (!vec || RAY_IS_ERR(vec)) return vec ? vec : ray_error("oom", NULL);   /* a failed copy: the input untouched, never C NULL */

    /* Writing a slot value invalidates any attached accelerator index. */
    vec_drop_index_inplace(vec);

    uint8_t esz = ray_sym_elem_size(vec->type, vec->attrs);
    char* dst = (char*)ray_data(vec) + idx * esz;
    memcpy(dst, elem, esz);
    vec_mark_written_null(vec, dst);

    return vec;
}

/* --------------------------------------------------------------------------
 * ray_vec_get
 * -------------------------------------------------------------------------- */

/* Out-of-line slice arm for ray_data_fn (declared in rayforce.h).  Kept
 * here so the single instantiation lives next to other slice handling
 * code, and llvm-cov sees the rare slice path once rather than as a
 * dead inline copy in every TU that includes the public header. */
void* ray_data_slice_path(ray_t* v) {
    return (char*)v->slice_parent->data
           + v->slice_offset * ray_sym_elem_size(v->type, v->attrs);
}

void* ray_vec_get(ray_t* vec, int64_t idx) {
    if (!vec || RAY_IS_ERR(vec)) return NULL;
    if (vec->type == RAY_STR) return NULL;

    /* Slice path: redirect to parent */
    if (vec->attrs & RAY_ATTR_SLICE) {
        ray_t* parent = vec->slice_parent;
        int64_t offset = vec->slice_offset;
        if (idx < 0 || idx >= vec->len) return NULL;
        uint8_t esz = ray_sym_elem_size(parent->type, parent->attrs);
        return (char*)ray_data(parent) + (offset + idx) * esz;
    }

    if (idx < 0 || idx >= vec->len) return NULL;
    uint8_t esz = ray_sym_elem_size(vec->type, vec->attrs);
    return (char*)ray_data(vec) + idx * esz;
}

/* --------------------------------------------------------------------------
 * ray_vec_slice  (zero-copy view)
 * -------------------------------------------------------------------------- */

ray_t* ray_vec_slice(ray_t* vec, int64_t offset, int64_t len) {
    if (!vec || RAY_IS_ERR(vec)) return vec;
    if (offset < 0 || len < 0 || offset > vec->len || len > vec->len - offset)
        return ray_error("range", "vec_slice: offset+len must stay within [0,%lld], got offset %lld len %lld", (long long)vec->len, (long long)offset, (long long)len);

    /* If input is already a slice, resolve to ultimate parent */
    ray_t* parent = vec;
    int64_t parent_offset = offset;
    if (vec->attrs & RAY_ATTR_SLICE) {
        parent = vec->slice_parent;
        parent_offset = vec->slice_offset + offset;
    }

    /* Allocate a header-only block for the slice view */
    ray_t* s = ray_alloc(0);
    if (!s || RAY_IS_ERR(s)) return s ? s : ray_error("oom", NULL);   /* never C NULL (#1851) */

    s->type = parent->type;
    /* A slice inherits the parent's HAS_NULLS hint: it is a window onto
     * the same sentinel-encoded payload, and every fast-path gate that
     * reads the bit (aggregates, raze, the morsel null bitmap, the save
     * path) would otherwise read a window with nulls as null-free and
     * fold the sentinel in as a value (#495).  Over-approximation when
     * the window happens to hold no null is the bit's documented role. */
    s->attrs = RAY_ATTR_SLICE | (parent->attrs & (RAY_SYM_W_MASK | RAY_ATTR_HAS_NULLS));
    s->len = len;
    s->slice_parent = parent;
    s->slice_offset = parent_offset;

    /* Retain the parent so it stays alive */
    ray_retain(parent);

    return s;
}

/* --------------------------------------------------------------------------
 * ray_vec_concat
 * -------------------------------------------------------------------------- */

ray_t* ray_vec_concat(ray_t* a, ray_t* b) {
    if (!a || RAY_IS_ERR(a)) return a;
    if (!b || RAY_IS_ERR(b)) return b;
    if (a->type != b->type)
        return ray_error("type", "concat: operands must have matching type, got %s and %s", ray_type_name(a->type), ray_type_name(b->type));
    /* A parted column holds one segment per partition, not elements: it has no
     * element storage to copy.  Concatenating two of them built a column of that
     * type with no segments, which crashed when the table was freed. */
    if (RAY_IS_PARTED(a->type) || a->type == RAY_MAPCOMMON)
        return ray_error("type", "concat: %s is a parted column and cannot be concatenated; read the table into memory first",
                         ray_type_name(a->type));

    if (a->type == RAY_STR) {
        int64_t total_len = a->len + b->len;
        if (total_len < a->len) return ray_error("oom", NULL);

        ray_t* result = ray_vec_new(RAY_STR, total_len);
        if (!result || RAY_IS_ERR(result)) return result;
        result->len = total_len;

        ray_str_t* dst = (ray_str_t*)ray_data(result);

        /* Resolve a's data (may be a slice) */
        const ray_str_t* a_elems = (a->attrs & RAY_ATTR_SLICE)
            ? &((const ray_str_t*)ray_data(a->slice_parent))[a->slice_offset]
            : (const ray_str_t*)ray_data(a);
        ray_t* a_pool_owner = (a->attrs & RAY_ATTR_SLICE) ? a->slice_parent : a;

        /* Resolve b's data (may be a slice) */
        const ray_str_t* b_elems = (b->attrs & RAY_ATTR_SLICE)
            ? &((const ray_str_t*)ray_data(b->slice_parent))[b->slice_offset]
            : (const ray_str_t*)ray_data(b);
        ray_t* b_pool_owner = (b->attrs & RAY_ATTR_SLICE) ? b->slice_parent : b;

        /* Copy a's elements as-is */
        memcpy(dst, a_elems, (size_t)a->len * sizeof(ray_str_t));

        /* Merge pools: a's pool + b's pool */
        int64_t a_pool_size = (a_pool_owner->str_pool) ? a_pool_owner->str_pool->len : 0;
        int64_t b_pool_size = (b_pool_owner->str_pool) ? b_pool_owner->str_pool->len : 0;
        int64_t total_pool = a_pool_size + b_pool_size;

        /* Guard: total pool must fit in uint32_t for pool_off rebasing */
        if (total_pool > (int64_t)UINT32_MAX) {
            ray_release(result);
            return ray_error("range", "concat: merged str pool exceeds %lld bytes, got %lld", (long long)UINT32_MAX, (long long)total_pool);
        }

        if (total_pool > 0) {
            result->str_pool = ray_alloc((size_t)total_pool);
            if (!result->str_pool || RAY_IS_ERR(result->str_pool)) {
                result->str_pool = NULL;
                ray_release(result);
                return ray_error("oom", NULL);
            }
            result->str_pool->type = RAY_U8;
            result->str_pool->len = total_pool;
            char* pool_dst = (char*)ray_data(result->str_pool);
            if (a_pool_size > 0)
                memcpy(pool_dst, ray_data(a_pool_owner->str_pool), (size_t)a_pool_size);
            if (b_pool_size > 0)
                memcpy(pool_dst + a_pool_size, ray_data(b_pool_owner->str_pool), (size_t)b_pool_size);
        }

        /* Copy b's elements, rebasing pool offsets */
        for (int64_t i = 0; i < b->len; i++) {
            dst[a->len + i] = b_elems[i];
            if (!ray_str_is_inline(&b_elems[i]) && b_elems[i].len > 0) {
                dst[a->len + i].pool_off += (uint32_t)a_pool_size;
            }
        }

        /* Canonical empty payloads were copied above; only the null hint
         * remains. Scan payloads (including slices), not input hint bits. */
        if (ray_vec_text_has_nulls(a) || ray_vec_text_has_nulls(b)) {
            vec_drop_index_inplace(result);
            result->attrs |= RAY_ATTR_HAS_NULLS;
        }

        return result;
    }

    uint8_t a_esz = ray_sym_elem_size(a->type, a->attrs);
    uint8_t b_esz = ray_sym_elem_size(b->type, b->attrs);
    /* Use the wider of the two widths for SYM columns — carry only width bits,
     * not flags like RAY_ATTR_SLICE or RAY_ATTR_HAS_NULLS from inputs. */
    uint8_t out_attrs = (a_esz >= b_esz) ? (a->attrs & RAY_SYM_W_MASK) : (b->attrs & RAY_SYM_W_MASK);
    uint8_t esz = (a_esz >= b_esz) ? a_esz : b_esz;

    /* SYM cross-domain concat (post-flip reachable: a loaded FILE-domain
     * column concatenated with a runtime one): positions in different
     * dictionaries must not be raw-mixed.  Materialize as RUNTIME-domain
     * W64 ids, translating each side through its domain
     * (ray_sym_domain_runtime_ids: the side's own strings, or the
     * vocabulary's runtime-id LUT when the side covers most of it; a
     * runtime side's ids pass through) — invariant 5: the translation
     * rides this pass, which touches every row anyway. */
    struct ray_sym_domain_s* concat_dom = NULL;
    bool sym_translate = false;
    if (a->type == RAY_SYM) {
        struct ray_sym_domain_s* da = ray_sym_vec_domain(a);
        struct ray_sym_domain_s* db = ray_sym_vec_domain(b);
        if (da == db) {
            concat_dom = da;
        } else {
            concat_dom = ray_sym_runtime_domain();
            sym_translate = true;
            out_attrs = RAY_SYM_W64;
            esz = 8;
        }
    }

    int64_t total_len = a->len + b->len;
    if (total_len < a->len) return ray_error("oom", NULL); /* overflow */
    size_t data_size = (size_t)total_len * esz;
    if (esz > 1 && data_size / esz != (size_t)total_len)
        return ray_error("oom", NULL); /* multiplication overflow */

    ray_t* result = ray_alloc(data_size);
    if (!result || RAY_IS_ERR(result)) return result ? result : ray_error("oom", NULL);   /* never C NULL (#1851) */

    result->type = a->type;
    result->len = total_len;
    result->attrs = out_attrs;
    memset(result->aux, 0, 16);

    /* SYM: propagate the resolution domain — inputs agree → that domain;
     * mixed → runtime (cells re-expressed below). */
    if (result->type == RAY_SYM) {
        ray_sym_domain_retain(concat_dom);
        result->sym_domain = concat_dom;
    }

    if (sym_translate) {
        /* Cross-domain: re-express both sides as runtime ids.  An
         * out-of-range position means corrupt input — never silently
         * map it to 0 (the SYM null ''): loud error instead. */
        int64_t* dst = (int64_t*)ray_data(result);
        ray_t* side[2] = { a, b };
        for (int s = 0; s < 2; s++) {
            ray_t* v = side[s];
            int64_t* o = dst + (s ? a->len : 0);
            struct ray_sym_domain_s* d = ray_sym_vec_domain(v);
            int64_t bad;   /* the first cell out of range, found in the same pass */
            if (!ray_sym_domain_runtime_ids(d, ray_data(v), v->attrs, v->len, o, &bad)) {
                ray_release(result);
                return ray_error("oom", "concat: sym domain translation failed");
            }
            if (RAY_UNLIKELY(bad >= 0) && d != concat_dom) {
                int64_t val = ray_read_sym(ray_data(v), bad, v->type, v->attrs);
                ray_release(result);
                return ray_error("corrupt",
                    "sym position %lld out of domain range %lld in concat",
                    (long long)val, (long long)ray_sym_domain_count(d));
            }
        }
    } else if (a->type == RAY_SYM && a_esz != b_esz) {
        /* Same domain, mismatched widths: widen element-by-element */
        void* dst = ray_data(result);
        for (int64_t i = 0; i < a->len; i++) {
            int64_t val = ray_read_sym(ray_data(a), i, a->type, a->attrs);
            ray_write_sym(dst, i, (uint64_t)val, result->type, result->attrs);
        }
        for (int64_t i = 0; i < b->len; i++) {
            int64_t val = ray_read_sym(ray_data(b), i, b->type, b->attrs);
            ray_write_sym(dst, a->len + i, (uint64_t)val, result->type, result->attrs);
        }
    } else {
        /* Same width: fast memcpy path */
        void* a_data = (a->attrs & RAY_ATTR_SLICE) ?
            ((char*)ray_data(a->slice_parent) + a->slice_offset * esz) :
            ray_data(a);
        memcpy(ray_data(result), a_data, (size_t)a->len * esz);

        void* b_data = (b->attrs & RAY_ATTR_SLICE) ?
            ((char*)ray_data(b->slice_parent) + b->slice_offset * esz) :
            ray_data(b);
        memcpy((char*)ray_data(result) + (size_t)a->len * esz, b_data,
               (size_t)b->len * esz);
    }

    /* SYM's zero id survives copying, widening and domain translation.
     * Numeric sentinels retain their existing propagation path below. */
    if (result->type == RAY_SYM) {
        if (ray_vec_text_has_nulls(a) || ray_vec_text_has_nulls(b)) {
            vec_drop_index_inplace(result);
            result->attrs |= RAY_ATTR_HAS_NULLS;
        }
    } else if (ray_vec_may_have_nulls(a) ||
               ray_vec_may_have_nulls(b)) {
        for (int64_t i = 0; i < a->len; i++) {
            if (ray_vec_is_null((ray_t*)a, i)) {
                ray_err_t err = ray_vec_set_null_checked(result, i, true);
                if (err != RAY_OK) { ray_release(result); return ray_error(ray_err_code_str(err), "concat: cannot mark a null (%s)", ray_err_code_str(err)); }
            }
        }
        for (int64_t i = 0; i < b->len; i++) {
            if (ray_vec_is_null((ray_t*)b, i)) {
                ray_err_t err = ray_vec_set_null_checked(result, a->len + i, true);
                if (err != RAY_OK) { ray_release(result); return ray_error(ray_err_code_str(err), "concat: cannot mark a null (%s)", ray_err_code_str(err)); }
            }
        }
    }

    /* LIST/TABLE columns hold child pointers — retain them */
    if (a->type == RAY_LIST || a->type == RAY_TABLE) {
        ray_t** ptrs = (ray_t**)ray_data(result);
        for (int64_t i = 0; i < total_len; i++) {
            if (ptrs[i]) ray_retain(ptrs[i]);
        }
    }

    return result;
}

/* --------------------------------------------------------------------------
 * ray_vec_concat_n — v[0] ++ v[1] ++ ... ++ v[n-1] in one pass
 *
 * The result of folding ray_vec_concat left to right over the n >= 2
 * vectors, with each vector's cells copied once into an output sized up
 * front; the fold copied its running result again at every step, n^2 / 2
 * copies of the cells for n vectors.  Everything the fold decides step by
 * step is decided here over all of them: the type check, the SYM width (the
 * first of the widest) and domain (the common one, else runtime ids through
 * each domain's lookup table), the STR pool (each vector's pool after the
 * ones before it), and the null marks (see below).  Borrows the vectors.
 * -------------------------------------------------------------------------- */

ray_t* ray_vec_concat_n(ray_t* const* v, int64_t n) {
    ray_t* a = v[0];
    for (int64_t k = 1; k < n; k++)
        if (v[k]->type != a->type)
            return ray_error("type", "concat: operands must have matching type, got %s and %s", ray_type_name(a->type), ray_type_name(v[k]->type));
    if (RAY_IS_PARTED(a->type) || a->type == RAY_MAPCOMMON)
        return ray_error("type", "concat: %s is a parted column and cannot be concatenated; read the table into memory first",
                         ray_type_name(a->type));

    int64_t total_len = 0;
    for (int64_t k = 0; k < n; k++) {
        int64_t t = total_len + v[k]->len;
        if (t < total_len) return ray_error("oom", NULL);
        total_len = t;
    }

    if (a->type == RAY_STR) {
        int64_t total_pool = 0;
        for (int64_t k = 0; k < n; k++) {
            ray_t* owner = (v[k]->attrs & RAY_ATTR_SLICE) ? v[k]->slice_parent : v[k];
            total_pool += owner->str_pool ? owner->str_pool->len : 0;
            if (k > 0 && total_pool > (int64_t)UINT32_MAX)
                return ray_error("range", "concat: merged str pool exceeds %lld bytes, got %lld", (long long)UINT32_MAX, (long long)total_pool);
        }
        ray_t* result = ray_vec_new(RAY_STR, total_len);
        if (!result || RAY_IS_ERR(result)) return result;
        result->len = total_len;
        if (total_pool > 0) {
            result->str_pool = ray_alloc((size_t)total_pool);
            if (!result->str_pool || RAY_IS_ERR(result->str_pool)) {
                result->str_pool = NULL;
                ray_release(result);
                return ray_error("oom", NULL);
            }
            result->str_pool->type = RAY_U8;
            result->str_pool->len = total_pool;
        }
        ray_str_t* dst = (ray_str_t*)ray_data(result);
        char* pool_dst = total_pool > 0 ? (char*)ray_data(result->str_pool) : NULL;
        int64_t row = 0, pool_at = 0;
        bool nulls = false;
        for (int64_t k = 0; k < n; k++) {
            ray_t* b = v[k];
            const ray_str_t* elems = (b->attrs & RAY_ATTR_SLICE)
                ? &((const ray_str_t*)ray_data(b->slice_parent))[b->slice_offset]
                : (const ray_str_t*)ray_data(b);
            ray_t* owner = (b->attrs & RAY_ATTR_SLICE) ? b->slice_parent : b;
            int64_t psz = owner->str_pool ? owner->str_pool->len : 0;
            if (psz > 0) memcpy(pool_dst + pool_at, ray_data(owner->str_pool), (size_t)psz);
            memcpy(dst + row, elems, (size_t)b->len * sizeof(ray_str_t));
            if (pool_at > 0)
                for (int64_t i = 0; i < b->len; i++)
                    if (!ray_str_is_inline(&elems[i]) && elems[i].len > 0)
                        dst[row + i].pool_off += (uint32_t)pool_at;
            if (!nulls && ray_vec_text_has_nulls(b)) nulls = true;
            row += b->len;
            pool_at += psz;
        }
        if (nulls) result->attrs |= RAY_ATTR_HAS_NULLS;
        return result;
    }

    /* Width: the first of the widest (a fold step keeps the left operand's
     * on a tie); a non-SYM type has one width and keeps v[0]'s bits. */
    uint8_t esz = ray_sym_elem_size(a->type, a->attrs);
    uint8_t out_attrs = a->attrs & RAY_SYM_W_MASK;
    for (int64_t k = 1; k < n; k++) {
        uint8_t e = ray_sym_elem_size(v[k]->type, v[k]->attrs);
        if (e > esz) { esz = e; out_attrs = v[k]->attrs & RAY_SYM_W_MASK; }
    }

    struct ray_sym_domain_s* concat_dom = NULL;
    bool sym_translate = false;
    if (a->type == RAY_SYM) {
        concat_dom = ray_sym_vec_domain(a);
        for (int64_t k = 1; k < n && !sym_translate; k++)
            if (ray_sym_vec_domain(v[k]) != concat_dom) sym_translate = true;
        if (sym_translate) {
            concat_dom = ray_sym_runtime_domain();
            for (int64_t k = 0; k < n; k++) {
                struct ray_sym_domain_s* d = ray_sym_vec_domain(v[k]);
                if (d != concat_dom && !ray_sym_domain_runtime_lut(d))
                    return ray_error("oom", "concat: sym domain LUT build failed");
            }
            out_attrs = RAY_SYM_W64;
            esz = 8;
        }
    }

    size_t data_size = (size_t)total_len * esz;
    if (esz > 1 && data_size / esz != (size_t)total_len)
        return ray_error("oom", NULL);
    ray_t* result = ray_alloc(data_size);
    if (!result || RAY_IS_ERR(result)) return result ? result : ray_error("oom", NULL);
    result->type = a->type;
    result->len = total_len;
    result->attrs = out_attrs;
    memset(result->aux, 0, 16);
    if (result->type == RAY_SYM) {
        ray_sym_domain_retain(concat_dom);
        result->sym_domain = concat_dom;
    }

    int64_t row = 0;
    for (int64_t k = 0; k < n; k++) {
        ray_t* b = v[k];
        if (sym_translate) {
            struct ray_sym_domain_s* d = ray_sym_vec_domain(b);
            const int64_t* lut = d != concat_dom ? ray_sym_domain_runtime_lut(d) : NULL;
            int64_t cnt = ray_sym_domain_count(d);
            int64_t* dst = (int64_t*)ray_data(result) + row;
            for (int64_t i = 0; i < b->len; i++) {
                int64_t val = ray_read_sym(ray_data(b), i, b->type, b->attrs);
                if (lut) {
                    if (val < 0 || val >= cnt) {
                        ray_release(result);
                        return ray_error("corrupt",
                            "sym position %lld out of domain range %lld in concat",
                            (long long)val, (long long)cnt);
                    }
                    val = lut[val];
                }
                dst[i] = val;
            }
        } else if (a->type == RAY_SYM && ray_sym_elem_size(b->type, b->attrs) != esz) {
            void* dst = ray_data(result);
            for (int64_t i = 0; i < b->len; i++) {
                int64_t val = ray_read_sym(ray_data(b), i, b->type, b->attrs);
                ray_write_sym(dst, row + i, (uint64_t)val, result->type, result->attrs);
            }
        } else {
            void* b_data = (b->attrs & RAY_ATTR_SLICE) ?
                ((char*)ray_data(b->slice_parent) + b->slice_offset * esz) :
                ray_data(b);
            memcpy((char*)ray_data(result) + (size_t)row * esz, b_data, (size_t)b->len * esz);
        }
        row += b->len;
    }

    if (result->type == RAY_SYM) {
        for (int64_t k = 0; k < n; k++)
            if (ray_vec_text_has_nulls(v[k])) { result->attrs |= RAY_ATTR_HAS_NULLS; break; }
    } else {
        /* Fold step k joins the running result (v[0..k)) with v[k], and
         * when either may hold a null (v[0]'s flag at the first step, the
         * result's after it, set once a null was marked) it marks the nulls
         * of both: the result's cells by its own null test, v[k]'s by
         * v[k]'s.  So a cell of a vector without the null flag is marked
         * once a later step finds the running result flagged.  Rows the
         * result's test has covered under the flag stay marked, so each
         * step tests only the rows after them. */
        int64_t rows = v[0]->len;   /* the running result: rows [0, rows) */
        int64_t done = 0;           /* rows [0, done) tested under the flag */
        bool flag = false;
        for (int64_t k = 1; k < n; k++) {
            bool cond = (k == 1 ? ray_vec_may_have_nulls(v[0]) : flag) || ray_vec_may_have_nulls(v[k]);
            if (cond) {
                bool marked = false;
                if (k == 1 || flag) {
                    ray_t* src = k == 1 ? v[0] : result;
                    for (int64_t i = done; i < rows; i++) {
                        if (!ray_vec_is_null(src, i)) continue;
                        ray_err_t err = ray_vec_set_null_checked(result, i, true);
                        if (err != RAY_OK) { ray_release(result); return ray_error(ray_err_code_str(err), "concat: cannot mark a null (%s)", ray_err_code_str(err)); }
                        marked = true;
                    }
                    if (k > 1) done = rows;
                }
                for (int64_t i = 0; i < v[k]->len; i++) {
                    if (!ray_vec_is_null(v[k], i)) continue;
                    ray_err_t err = ray_vec_set_null_checked(result, rows + i, true);
                    if (err != RAY_OK) { ray_release(result); return ray_error(ray_err_code_str(err), "concat: cannot mark a null (%s)", ray_err_code_str(err)); }
                    marked = true;
                }
                flag = flag || marked;
            }
            rows += v[k]->len;
        }
    }

    if (a->type == RAY_LIST || a->type == RAY_TABLE) {
        ray_t** ptrs = (ray_t**)ray_data(result);
        for (int64_t i = 0; i < total_len; i++)
            if (ptrs[i]) ray_retain(ptrs[i]);
    }
    return result;
}

/* --------------------------------------------------------------------------
 * ray_vec_insert_at — insert a single element at position idx.
 *
 * idx is a pre-insertion position in [0, vec->len]. idx == vec->len is
 * equivalent to append. Does not support RAY_STR (use ray_str_vec_insert_at).
 * -------------------------------------------------------------------------- */

ray_t* ray_vec_insert_at(ray_t* vec, int64_t idx, const void* elem) {
    if (!vec || RAY_IS_ERR(vec)) return vec;
    if (!ray_is_vec(vec))
        return ray_error("type", "vec_insert_at: expects a concrete vector type, got %s", ray_type_name(vec->type));
    if (vec->type == RAY_STR) return ray_error("type", "vec_insert_at: str vectors use ray_str_vec_insert_at, got %s", ray_type_name(vec->type));
    if (idx < 0 || idx > vec->len) return ray_error("range", "vec_insert_at: index out of bounds [0,%lld], got %lld", (long long)vec->len, (long long)idx);

    if (RAY_UNLIKELY(vec->attrs & RAY_ATTR_SLICE))
        return vec_splice_slice_cow(vec, idx, elem, 1, true);

    /* COW: if shared, copy first */
    uint8_t esz = ray_sym_elem_size(vec->type, vec->attrs);
    ray_t* original = vec;
    if (!ray_cow_can_reuse_header(vec)) {
        vec = ray_cow(vec);
        if (!vec || RAY_IS_ERR(vec)) return vec ? vec : ray_error("oom", NULL);   /* a failed copy: the input untouched, never C NULL */
    }

    /* In-place insert mutates len + data + aux; any attached
     * accelerator index is now stale. */
    vec_drop_index_inplace(vec);

    int64_t cap = vec_capacity(vec);

    /* Grow if needed */
    if (vec->len >= cap) {
        ray_t* new_vec = ray_cell_grow_one(vec, esz);
        if (!new_vec || RAY_IS_ERR(new_vec)) {
            ray_cow_abandon(vec, original);   /* the caller keeps its vec (#1857) */
            return new_vec ? new_vec : ray_error("oom", NULL);
        }
        vec = new_vec;
    }

    int64_t old_len = vec->len;
    char* base = (char*)ray_data(vec);

    /* Shift elements [idx..old_len) → [idx+1..old_len+1) */
    if (idx < old_len) {
        memmove(base + (size_t)(idx + 1) * esz,
                base + (size_t)idx * esz,
                (size_t)(old_len - idx) * esz);
    }

    /* Write the new element */
    memcpy(base + (size_t)idx * esz, elem, esz);
    vec_mark_written_null(vec, base + (size_t)idx * esz);

    vec->len = old_len + 1;

    /* Null info for every type that accepts HAS_NULLS is sentinel-encoded
     * in the payload (see ray_vec_is_null + ray_vec_set_null_checked).
     * The memmove above moved the data — including any null sentinels —
     * to their new slots, so no separate bitmap shift is needed.  A
     * sentinel in the caller's `elem` raised HAS_NULLS above (#2520); the
     * flag is never cleared here, since an over-approximation is harmless. */

    return vec;

}

/* --------------------------------------------------------------------------
 * ray_vec_insert_vec_at — splice src into vec at position idx.
 *
 * Shares SYM-width widening, RAY_STR pool merge, and null-bit propagation
 * with ray_vec_concat via the slice→concat→concat pattern. Always returns
 * a fresh block; caller should release the input if no longer needed.
 * -------------------------------------------------------------------------- */

ray_t* ray_vec_insert_vec_at(ray_t* vec, int64_t idx, ray_t* src) {
    if (!vec || RAY_IS_ERR(vec)) return vec;
    if (!src || RAY_IS_ERR(src)) return src;
    if (vec->type != src->type) return ray_error("type", "vec_insert_vec_at: dest and src must have matching type, got %s and %s", ray_type_name(vec->type), ray_type_name(src->type));
    if (idx < 0 || idx > vec->len) return ray_error("range", "vec_insert_vec_at: index out of bounds [0,%lld], got %lld", (long long)vec->len, (long long)idx);

    /* Fast path: idx == len is plain concat */
    if (idx == vec->len) return ray_vec_concat(vec, src);
    /* Fast path: idx == 0 is reversed concat */
    if (idx == 0) return ray_vec_concat(src, vec);

    ray_t* head = ray_vec_slice(vec, 0, idx);
    if (!head || RAY_IS_ERR(head)) return head;

    ray_t* tail = ray_vec_slice(vec, idx, vec->len - idx);
    if (!tail || RAY_IS_ERR(tail)) { ray_release(head); return tail; }

    ray_t* mid = ray_vec_concat(head, src);
    ray_release(head);
    if (!mid || RAY_IS_ERR(mid)) { ray_release(tail); return mid; }

    ray_t* result = ray_vec_concat(mid, tail);
    ray_release(mid);
    ray_release(tail);
    return result;
}

/* --------------------------------------------------------------------------
 * ray_vec_insert_many — insert N values at N pre-insertion positions.
 *
 * idxs: I64 vec of length N, each idx in [0, vec->len].
 * vals: either a matching atom (broadcast) or same-type vec of length N
 *       (parallel) or length 1 (broadcast).
 *
 * For ties in idxs, the original input order is preserved (stable sort).
 * Returns a fresh block; caller releases vec if no longer needed.
 * RAY_STR targets are rejected — use ray_vec_insert_vec_at in a loop instead.
 * For RAY_SYM, the source width must match the destination width.
 * -------------------------------------------------------------------------- */

ray_t* ray_vec_insert_many(ray_t* vec, ray_t* idxs, ray_t* vals) {
    if (!vec || RAY_IS_ERR(vec)) return vec;
    if (!idxs || RAY_IS_ERR(idxs)) return idxs;
    if (!vals || RAY_IS_ERR(vals)) return vals;
    if (!ray_is_vec(vec)) return ray_error("type", "vec_insert_many: dest expects a concrete vector type, got %s", ray_type_name(vec->type));
    if (vec->type == RAY_STR) return ray_error("type", "vec_insert_many: str vectors are unsupported, use ray_vec_insert_vec_at in a loop, got %s", ray_type_name(vec->type));
    if (idxs->type != RAY_I64) return ray_error("type", "vec_insert_many: indices must be an i64 vector, got %s", ray_type_name(idxs->type));

    int64_t N = idxs->len;
    int64_t old_len = vec->len;
    uint8_t esz = ray_sym_elem_size(vec->type, vec->attrs);

    /* Fast path: N == 0 returns a fresh retain */
    if (N == 0) { ray_retain(vec); return vec; }

    /* Validate indices */
    const int64_t* idx_arr = (const int64_t*)ray_data(idxs);
    for (int64_t k = 0; k < N; k++) {
        if (idx_arr[k] < 0 || idx_arr[k] > old_len)
            return ray_error("range", "vec_insert_many: index out of bounds [0,%lld], got %lld", (long long)old_len, (long long)idx_arr[k]);
    }

    /* Classify vals: atom (broadcast) vs vec (parallel or singleton broadcast) */
    int broadcast;
    if (vals->type < 0) {
        if (vals->type != -vec->type) return ray_error("type", "vec_insert_many: scalar value must be an atom of the dest type %s, got %s", ray_type_name(vec->type), ray_type_name(vals->type));
        broadcast = 1;
    } else if (vals->type == vec->type) {
        /* SYM width must match — dispatcher should widen upstream */
        if (vec->type == RAY_SYM &&
            (vals->attrs & RAY_SYM_W_MASK) != (vec->attrs & RAY_SYM_W_MASK))
            return ray_error("type", "vec_insert_many: sym value width must match dest width, got vals width %u dest width %u", (unsigned)(vals->attrs & RAY_SYM_W_MASK), (unsigned)(vec->attrs & RAY_SYM_W_MASK));
        if (vals->len == 1) broadcast = 1;
        else if (vals->len == N) broadcast = 0;
        else return ray_error("range", "vec_insert_many: value count must be 1 or match index count %lld, got %lld", (long long)N, (long long)vals->len);
    } else {
        return ray_error("type", "vec_insert_many: values must be an atom or vector of the dest type %s, got %s", ray_type_name(vec->type), ray_type_name(vals->type));
    }

    /* Build sort buffer as I64 vec of 2*N slots: [idx0, src0, idx1, src1, ...] */
    ray_t* pair_vec = ray_vec_new(RAY_I64, 2 * N);
    if (!pair_vec || RAY_IS_ERR(pair_vec)) return ray_error("oom", NULL);
    pair_vec->len = 2 * N;
    int64_t* pairs = (int64_t*)ray_data(pair_vec);
    for (int64_t k = 0; k < N; k++) {
        pairs[2 * k]     = idx_arr[k];
        pairs[2 * k + 1] = k;
    }

    /* Stable sort the (idx, original_k) pairs by idx.  qsort isn't
     * inherently stable, but a compound comparator on (idx, k) — where
     * k is the original position — gives the same total order as a
     * stable sort by idx alone.  Replaces an O(N^2) insertion sort
     * that hangs for bulk-set updates with thousands+ of indices. */
    qsort(pairs, (size_t)N, 2 * sizeof(int64_t), pair_cmp_idx_then_k);

    /* Allocate result */
    int64_t new_len = old_len + N;
    if (new_len < old_len) { ray_release(pair_vec); return ray_error("oom", NULL); }
    size_t data_size = (size_t)new_len * esz;
    if (esz > 1 && data_size / esz != (size_t)new_len) {
        ray_release(pair_vec);
        return ray_error("oom", NULL);
    }

    ray_t* result = ray_alloc(data_size);
    if (!result || RAY_IS_ERR(result)) { ray_release(pair_vec); return result ? result : ray_error("oom", NULL); }
    result->type = vec->type;
    result->len = new_len;
    result->attrs = vec->attrs & RAY_SYM_W_MASK;
    memset(result->aux, 0, 16);
    if (result->type == RAY_SYM) {
        /* Fresh SYM result inherits the source vec's domain. */
        struct ray_sym_domain_s* dom = ray_sym_vec_domain(vec);
        ray_sym_domain_retain(dom);
        result->sym_domain = dom;
    }

    /* Source pointers */
    const char* src_base = (vec->attrs & RAY_ATTR_SLICE)
        ? ((const char*)ray_data(vec->slice_parent) + (size_t)vec->slice_offset * esz)
        : (const char*)ray_data(vec);

    /* Value source: atom bytes or vec row bytes.
     * GUID atoms keep their 16-byte payload in vals->obj, not inline; typed
     * nulls carry obj==NULL and fall through to a zero buffer (null bit is
     * then set below via RAY_ATOM_IS_NULL). */
    static const uint8_t zero_guid[16] = {0};
    const char* val_atom_bytes = NULL;
    if (vals->type < 0) {
        if (vec->type == RAY_GUID) {
            val_atom_bytes = vals->obj
                ? (const char*)ray_data(vals->obj)
                : (const char*)zero_guid;
        } else {
            val_atom_bytes = (const char*)&vals->u8;
        }
    }
    const char* val_vec_base = NULL;
    if (val_atom_bytes == NULL) {
        val_vec_base = (vals->attrs & RAY_ATTR_SLICE)
            ? ((const char*)ray_data(vals->slice_parent) + (size_t)vals->slice_offset * esz)
            : (const char*)ray_data(vals);
    }

    char* dst_base = (char*)ray_data(result);

    /* Walk: merge sorted inserts with original */
    int64_t w = 0;   /* write cursor */
    int64_t p = 0;   /* pair cursor */
    for (int64_t r = 0; r <= old_len; r++) {
        while (p < N && pairs[2 * p] == r) {
            int64_t src_pos = pairs[2 * p + 1];
            if (val_atom_bytes) {
                /* Broadcast atom */
                memcpy(dst_base + (size_t)w * esz, val_atom_bytes, esz);
                /* Atom-level null propagation */
                if (RAY_ATOM_IS_NULL(vals)) {
                    ray_err_t e = ray_vec_set_null_checked(result, w, true);
                    if (e != RAY_OK) { ray_release(result); ray_release(pair_vec); return ray_error("oom", NULL); }
                }
            } else if (broadcast) {
                /* Single-element vec broadcast — always row 0 */
                memcpy(dst_base + (size_t)w * esz, val_vec_base, esz);
                if (ray_vec_is_null(vals, 0)) {
                    ray_err_t e = ray_vec_set_null_checked(result, w, true);
                    if (e != RAY_OK) { ray_release(result); ray_release(pair_vec); return ray_error("oom", NULL); }
                }
            } else {
                /* Parallel: use src_pos into vals */
                memcpy(dst_base + (size_t)w * esz,
                       val_vec_base + (size_t)src_pos * esz, esz);
                if (ray_vec_is_null(vals, src_pos)) {
                    ray_err_t e = ray_vec_set_null_checked(result, w, true);
                    if (e != RAY_OK) { ray_release(result); ray_release(pair_vec); return ray_error("oom", NULL); }
                }
            }
            w++;
            p++;
        }
        if (r < old_len) {
            memcpy(dst_base + (size_t)w * esz, src_base + (size_t)r * esz, esz);
            if (ray_vec_is_null(vec, r)) {
                ray_err_t e = ray_vec_set_null_checked(result, w, true);
                if (e != RAY_OK) { ray_release(result); ray_release(pair_vec); return ray_error("oom", NULL); }
            }
            w++;
        }
    }

    ray_release(pair_vec);
    return result;
}

/* --------------------------------------------------------------------------
 * ray_vec_from_raw
 * -------------------------------------------------------------------------- */

ray_t* ray_vec_from_raw(int8_t type, const void* data, int64_t count) {
    if (!ray_is_vector_type(type))
        return ray_error("type", "vec_from_raw: type must be a positive concrete vector type, got %s", ray_type_name(type));
    if (type == RAY_STR) return ray_error("type", "vec_from_raw: str vectors are unsupported (no pool), got %s", ray_type_name(type));
    if (count < 0) return ray_error("range", "vec_from_raw: count must be non-negative, got %lld", (long long)count);

    /* RAY_SYM defaults to W64 (global sym IDs) */
    uint8_t sym_w = (type == RAY_SYM) ? RAY_SYM_W64 : 0;
    uint8_t esz = ray_sym_elem_size(type, sym_w);
    size_t data_size = (size_t)count * esz;

    ray_t* v = ray_alloc(data_size);
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);   /* never C NULL (#1851) */

    v->type = type;
    v->len = count;
    v->attrs = sym_w;
    memset(v->aux, 0, 16);
    if (type == RAY_SYM)
        v->sym_domain = ray_sym_runtime_domain();  /* immortal — no retain */

    if (data_size) {
        if (!data) { ray_release(v); return ray_error("domain", "vec_from_raw: data pointer is null but count is %lld", (long long)count); }
        memcpy(ray_data(v), data, data_size);
    }

    /* Raw payloads arrive with in-band null sentinels already in place
     * (e.g. a binding passing INT64_MIN for an absent quantity), and
     * HAS_NULLS is the fast-path gate ray_vec_is_null and the query/
     * serde paths trust — a sentinel without the flag renders and
     * aggregates as ordinary data.  Scan once at construction; the
     * sentinel stays the source of truth. */
    switch (type) {
        case RAY_SYM:
            for (int64_t i = 0; i < count; i++) {
                if (ray_read_sym(ray_data(v), i, RAY_SYM, v->attrs) == 0) {
                    v->attrs |= RAY_ATTR_HAS_NULLS;
                    break;
                }
            }
            break;
        case RAY_F64: case RAY_F32:
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:
        case RAY_I32: case RAY_DATE: case RAY_TIME:
        case RAY_I16: case RAY_GUID:
            for (int64_t i = 0; i < count; i++) {
                if (sentinel_is_null(v, i)) {
                    v->attrs |= RAY_ATTR_HAS_NULLS;
                    break;
                }
            }
            break;
        default:
            break;  /* BOOL/U8/LIST/TABLE: non-nullable or pointer payloads */
    }

    /* LIST/TABLE elements are child pointers — retain them */
    if (type == RAY_LIST || type == RAY_TABLE) {
        ray_t** ptrs = (ray_t**)ray_data(v);
        for (int64_t i = 0; i < count; i++) {
            if (ptrs[i]) ray_retain(ptrs[i]);
        }
    }

    return v;
}

/* --------------------------------------------------------------------------
 * Null state operations
 *
 * Null state is encoded in-band via the type-correct NULL_* sentinel in
 * the payload (F64/F32 NaN, NULL_I64 / NULL_I32 / NULL_I16, ray_str_t{0,0},
 * 16 zero bytes for GUID).  A vec-level RAY_ATTR_HAS_NULLS flag is a
 * cheap fast-path gate; ray_vec_is_null reads the payload as source of
 * truth.  BOOL/U8 are non-nullable; SYM/STR use canonical empty payloads.
 * -------------------------------------------------------------------------- */

ray_err_t ray_vec_set_null_checked(ray_t* vec, int64_t idx, bool is_null) {
    if (!vec || RAY_IS_ERR(vec)) return RAY_ERR_TYPE;
    if (vec->attrs & RAY_ATTR_SLICE) return RAY_ERR_TYPE; /* cannot set null on slice — COW first */
    if (idx < 0 || idx >= vec->len) return RAY_ERR_RANGE;

    /* BOOL / U8 are non-nullable; they have nowhere to store a
     *     null, so reject to keep the producer surface clean. */
    if (vec->type == RAY_BOOL ||
        vec->type == RAY_U8) return RAY_ERR_TYPE;

    /* Mutation invalidates any attached accelerator index — drop it inline.
     * Caller must already hold a unique ref (set-null on a shared vec is a
     * bug regardless of indexing). */
    vec_drop_index_inplace(vec);

    /* Every remaining vec type uses a sentinel: F64/F32/I64/TIMESTAMP/
     * I32/DATE/TIME/I16/STR/GUID.  Write the type-correct NULL_* into
     * the payload and set HAS_NULLS.  ray_vec_is_null (the sole reader)
     * recovers null state from the payload.  Caller owns the payload on
     * is_null=false (we have no way to know the prior real value); the
     * clear path is a no-op. */
    if (is_null) {
        void* p = ray_data(vec);
        switch (vec->type) {
            case RAY_F64:                          ((double*)p)[idx] = NULL_F64; break;
            case RAY_F32:                          ((float*)p)[idx]  = NULL_F32; break;
            case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:      ((int64_t*)p)[idx] = NULL_I64; break;
            case RAY_I32: case RAY_DATE: case RAY_TIME: ((int32_t*)p)[idx] = NULL_I32; break;
            case RAY_I16:                          ((int16_t*)p)[idx] = NULL_I16; break;
            case RAY_SYM:
                ray_write_sym(p, idx, 0, RAY_SYM, vec->attrs);
                break;
            case RAY_STR:
                /* Empty string is STR's canonical in-band null. */
                memset(&((ray_str_t*)p)[idx], 0, sizeof(ray_str_t));
                break;
            case RAY_GUID:
                memset((uint8_t*)p + idx * 16, 0, 16);
                break;
            default: return RAY_ERR_TYPE;
        }
        vec->attrs |= RAY_ATTR_HAS_NULLS;
    }
    return RAY_OK;
}

void ray_vec_set_null(ray_t* vec, int64_t idx, bool is_null) {
    (void)ray_vec_set_null_checked(vec, idx, is_null);
}

/* --------------------------------------------------------------------------
 * str_pool_cow — ensure pool is privately owned after ray_cow()
 *
 * After ray_cow(), the copy shares the same str_pool as the original.
 * ray_retain_owned_refs bumps pool rc, so direct mutation would corrupt
 * the original's pool data (or ray_scratch_realloc would ray_free a
 * shared block).  Deep-copy the pool when rc > 1.
 * -------------------------------------------------------------------------- */

/* A shared pool's header and its first `bytes` of data into the fresh
 * block `np`, copied around the pool's rc word, never through it: the
 * pool's other holders, on other threads, move its count atomically while
 * this copy runs, and a plain read of it is a data race (#2625, as
 * ray_alloc_copy since #2620).  mmod and order stay np's own (allocator
 * metadata); the caller sets np's count. */
static void str_pool_copy_into(ray_t* np, const ray_t* pool, size_t bytes) {
    memcpy(np->aux, pool->aux, sizeof np->aux);
    np->type  = pool->type;
    np->attrs = pool->attrs;
    _Static_assert(offsetof(ray_t, mmod) == sizeof(((ray_t*)0)->aux) &&
                   offsetof(ray_t, rc) == offsetof(ray_t, attrs) + 1 &&
                   offsetof(ray_t, len) == offsetof(ray_t, rc) + sizeof(uint32_t) &&
                   offsetof(ray_t, data) == offsetof(ray_t, len) + sizeof(int64_t),
                   "the header copy skips exactly mmod, order and rc");
    memcpy((char*)np + offsetof(ray_t, len), (const char*)pool + offsetof(ray_t, len),
           sizeof np->len + bytes);
}

static ray_t* str_pool_cow(ray_t* vec) {
    if (!vec->str_pool || RAY_IS_ERR(vec->str_pool)) return vec;
    uint32_t pool_rc = ray_atomic_load(&vec->str_pool->rc);
    if (pool_rc <= 1 && vec->str_pool->mmod == 0) return vec;

    size_t pool_data_size = vec->str_pool->mmod == 0
        ? ray_block_data_bytes(vec->str_pool)
        : (vec->str_pool->len > 64 ? (size_t)vec->str_pool->len : 64);
    ray_t* new_pool = ray_alloc(pool_data_size);
    if (!new_pool || RAY_IS_ERR(new_pool)) return NULL;

    size_t copy_bytes = (size_t)vec->str_pool->len;
    if (copy_bytes > pool_data_size) copy_bytes = pool_data_size;

    str_pool_copy_into(new_pool, vec->str_pool, copy_bytes);
    ray_atomic_store(&new_pool->rc, 1);

    /* A mapped pool is the column's only route to the shared region's
     * descriptor, and this is the moment that route disappears.  Register
     * the column under its own address first — that is what the region was
     * mapped at — so its free can still find the reference it holds.  The
     * registry therefore contains mutated mapped columns only, which is
     * usually none. */
    if (vec->str_pool->mmod == 3 && vec->mmod == 1)
        ray_file_map_register(vec, vec->str_pool->file_map);

    ray_release(vec->str_pool);
    vec->str_pool = new_pool;
    return vec;
}

/* --------------------------------------------------------------------------
 * String pool dead-byte tracking
 *
 * Dead bytes are stored as a uint32_t in the pool block's aux[0..3],
 * which is otherwise unused (the pool is a raw CHAR vector).
 * -------------------------------------------------------------------------- */

static inline uint32_t str_pool_dead(ray_t* vec) {
    if (!vec->str_pool) return 0;
    uint32_t d;
    memcpy(&d, vec->str_pool->aux, 4);
    return d;
}

static inline void str_pool_add_dead(ray_t* vec, uint32_t bytes) {
    uint32_t d = str_pool_dead(vec);
    d = (d > UINT32_MAX - bytes) ? UINT32_MAX : d + bytes;
    memcpy(vec->str_pool->aux, &d, 4);
}

/* --------------------------------------------------------------------------
 * ray_str_pool_reserve — room for len more bytes in a STR pool
 *
 * Creates the pool on first use (a RAY_U8 block of max(256, 2 * len)
 * bytes), refuses an end offset above UINT32_MAX (RAY_ERR_RANGE), and
 * doubles the block until the bytes fit (RAY_ERR_OOM; a failed grow
 * leaves *pool as it was).  *off is the offset the bytes go at; the
 * caller copies them and advances (*pool)->len.
 * -------------------------------------------------------------------------- */

static inline ray_err_t str_pool_reserve(ray_t** pool, size_t len, int64_t* off) {
    if (!*pool) {
        ray_t* p = ray_alloc(len < 256 ? 256 : len * 2);
        if (!p || RAY_IS_ERR(p)) return RAY_ERR_OOM;
        p->type = RAY_U8;
        p->len = 0;
        *pool = p;
    }
    int64_t pool_used = (*pool)->len;
    if (pool_used < 0 || (uint64_t)pool_used > UINT32_MAX ||
        (uint64_t)len > UINT32_MAX - (uint64_t)pool_used)
        return RAY_ERR_RANGE;
    size_t pool_cap = ray_block_data_bytes(*pool);
    size_t need = (size_t)pool_used + len;
    if (need > pool_cap) {
        size_t new_cap = pool_cap;
        if (new_cap == 0) new_cap = 256;
        while (new_cap < need) {
            if (new_cap > SIZE_MAX / 2) return RAY_ERR_OOM;
            new_cap *= 2;
        }
        ray_t* np = ray_scratch_realloc(*pool, new_cap);
        if (!np || RAY_IS_ERR(np)) return RAY_ERR_OOM;
        *pool = np;
    }
    *off = pool_used;
    return RAY_OK;
}

/* Exported for builders outside this file; ray_str_vec_append inlines the
 * same body. */
ray_err_t ray_str_pool_reserve(ray_t** pool, size_t len, int64_t* off) {
    return str_pool_reserve(pool, len, off);
}

/* Room for len more pool bytes in the STR vector vec, its pool its own
 * (also when len is 0), so that ray_str_vec_set of strings totalling len
 * bytes allocates nothing.
 * A growing write, as ray_str_vec_set and its family (#1942): it takes vec
 * and answers it, or the copy a shared vec is written in; on failure it
 * answers the error and the caller keeps vec as it was, its pool included.
 * The range is checked before anything is allocated, with
 * ray_str_vec_set's error, and a shared or mapped pool is copied once, at
 * the size it needs. */
ray_t* ray_str_vec_reserve(ray_t* vec, size_t len) {
    if (!vec || RAY_IS_ERR(vec)) return vec;
    if (vec->type != RAY_STR) return ray_error("type", "str_vec_reserve: expects a str vector, got %s", ray_type_name(vec->type));
    ray_t* pool = vec->str_pool;
    int64_t used = pool ? pool->len : 0;
    if (used < 0 || (uint64_t)used > UINT32_MAX || (uint64_t)len > UINT32_MAX - (uint64_t)used)
        return ray_error("range", "str_vec_set: pool offset exceeds %lld bytes", (long long)UINT32_MAX);
    ray_t* original = vec;
    vec = ray_cow(vec);
    if (!vec || RAY_IS_ERR(vec)) return vec ? vec : ray_error("oom", NULL);   /* the input untouched */
    pool = vec->str_pool;
    size_t need = (size_t)used + len;
    if (pool && ray_atomic_load(&pool->rc) <= 1 && pool->mmod == 0) {
        if (need <= ray_block_data_bytes(pool)) return vec;
        size_t cap = ray_block_data_bytes(pool);
        if (cap == 0) cap = 256;
        while (cap < need) {
            if (cap > SIZE_MAX / 2) goto fail_oom;
            cap *= 2;
        }
        ray_t* np = ray_scratch_realloc(pool, cap);   /* a failure leaves the block */
        if (!np || RAY_IS_ERR(np)) goto fail_oom;
        vec->str_pool = np;
        return vec;
    }
    if (!pool) {
        if (len == 0) return vec;
        ray_t* np = ray_alloc(len < 256 ? 256 : len * 2);
        if (!np || RAY_IS_ERR(np)) goto fail_oom;
        np->type = RAY_U8;
        np->len = 0;
        vec->str_pool = np;
        return vec;
    }
    /* shared or mapped: str_pool_cow's copy, made at the room it needs */
    {
        size_t size = pool->mmod == 0 ? ray_block_data_bytes(pool)
                                      : ((size_t)used > 64 ? (size_t)used : 64);
        if (size < need) size = need;
        ray_t* np = ray_alloc(size);
        if (!np || RAY_IS_ERR(np)) goto fail_oom;
        str_pool_copy_into(np, pool, (size_t)used);
        ray_atomic_store(&np->rc, 1);
        if (pool->mmod == 3 && vec->mmod == 1) ray_file_map_register(vec, pool->file_map);
        ray_release(pool);
        vec->str_pool = np;
        return vec;
    }
fail_oom:
    ray_cow_abandon(vec, original);   /* the caller keeps its vec (#1857) */
    return ray_error("oom", NULL);
}

/* --------------------------------------------------------------------------
 * ray_str_vec_append — append a string to a RAY_STR vector
 *
 * Strings <= 12 bytes are inlined in the ray_str_t element.
 * Strings > 12 bytes store a 4-byte prefix + offset into a growable pool.
 * -------------------------------------------------------------------------- */

ray_t* ray_str_vec_append(ray_t* vec, const char* s, size_t len) {
    if (!vec || RAY_IS_ERR(vec)) return vec;
    if (vec->type != RAY_STR) return ray_error("type", "str_vec_append: expects a str vector, got %s", ray_type_name(vec->type));
    if (len > UINT32_MAX) return ray_error("range", "str_vec_append: string length exceeds %lld bytes, got %lld", (long long)UINT32_MAX, (long long)len);


    ray_t* original = vec;
    vec = ray_cow(vec);
    if (!vec || RAY_IS_ERR(vec)) return vec ? vec : ray_error("oom", NULL);   /* a failed copy: the input untouched, never C NULL */
    ray_t* idx = str_vec_index_take(vec);   /* the rows change: no index kept */
    /* An inline string never touches the pool, so a shared one stays shared
     * (#3508) — unless the cells themselves are mapped: growing them swaps
     * the column out of its region, and str_pool_cow is what registers it
     * for that. */
    if ((len > RAY_STR_INLINE_MAX || vec->mmod != 0) && !str_pool_cow(vec)) goto fail_oom;

    int64_t pool_off = 0;
    if (len > RAY_STR_INLINE_MAX) {
        ray_err_t pe = str_pool_reserve(&vec->str_pool, len, &pool_off);
        if (pe == RAY_ERR_RANGE) goto fail_range;
        if (pe != RAY_OK) goto fail_oom;
    }

    /* Grow element array if needed — pool is already ready */
    int64_t cap = vec_capacity(vec);
    if (vec->len >= cap) {
        ray_t* nv = ray_cell_grow_one(vec, sizeof(ray_str_t));
        if (!nv || RAY_IS_ERR(nv)) goto fail_oom;
        vec = nv;
    }

    ray_str_t* elem = &((ray_str_t*)ray_data(vec))[vec->len];
    memset(elem, 0, sizeof(ray_str_t));
    elem->len = (uint32_t)len;

    if (len <= RAY_STR_INLINE_MAX) {
        if (len > 0) memcpy(elem->data, s, len);
    } else {
        /* Copy string into pool (already allocated above) */
        char* pool_base = (char*)ray_data(vec->str_pool);
        memcpy(pool_base + pool_off, s, len);

        memcpy(elem->prefix, s, 4);
        elem->pool_off = (uint32_t)pool_off;
        ray_str_t_cache_hash(elem, pool_base);
        vec->str_pool->len = pool_off + (int64_t)len;
    }

    vec->len++;
    if (len == 0) vec->attrs |= RAY_ATTR_HAS_NULLS;
    str_vec_index_done(idx);
    return vec;

fail_oom:
    str_vec_index_untake(vec, original, idx);
    ray_cow_abandon(vec, original);   /* the caller keeps its vec (#1857) */
    return ray_error("oom", NULL);
fail_range:
    str_vec_index_untake(vec, original, idx);
    ray_cow_abandon(vec, original);   /* the caller keeps its vec (#1857) */
    return ray_error("range", "str_vec_append: pool offset exceeds %lld bytes", (long long)UINT32_MAX);
}

/* --------------------------------------------------------------------------
 * ray_str_vec_from_parts — bulk-build a RAY_STR vec in two passes (no COW)
 *
 * Allocates the string pool once (not per-element like ray_str_vec_append).
 * Pass 1 sums pooled bytes; pass 2 fills descriptors and pool in one sweep.
 * ptrs[i] may be NULL when lens[i]==0.  nulls may be NULL (no missing
 * inputs); when non-NULL, nulls[i]!=0 requests a missing input.  Empty STR is
 * the canonical null representation, so both requests and zero lengths mark
 * the output HAS_NULLS.
 * -------------------------------------------------------------------------- */

ray_t* ray_str_vec_from_parts(const char* const* ptrs, const uint32_t* lens,
                               const uint8_t* nulls, int64_t n) {
    if (n < 0) return ray_error("range", "str_vec_from_parts: n must be non-negative, got %lld", (long long)n);

    ray_t* v = ray_vec_new(RAY_STR, n);
    if (!v || RAY_IS_ERR(v)) return v;

    /* Pass 1: count pool bytes needed for elements that don't inline */
    size_t total = 0;
    for (int64_t i = 0; i < n; i++) {
        if ((!nulls || !nulls[i]) && lens[i] > RAY_STR_INLINE_MAX) {
            if (total > UINT32_MAX - lens[i]) {
                ray_release(v);
                return ray_error("range", "str_vec_from_parts: pool offset exceeds %lld bytes", (long long)UINT32_MAX);
            }
            total += lens[i];
        }
    }

    /* Allocate pool once — mirrors the setup in ray_str_vec_append */
    if (total > 0) {
        v->str_pool = ray_alloc(total + 32);
        if (!v->str_pool || RAY_IS_ERR(v->str_pool)) {
            v->str_pool = NULL;
            ray_release(v);
            return ray_error("oom", NULL);
        }
        v->str_pool->type = RAY_U8;
        v->str_pool->len  = 0;
    }

    /* Pass 2: fill descriptors and pool */
    ray_str_t* elems     = (ray_str_t*)ray_data(v);
    char*      pool_base = v->str_pool ? (char*)ray_data(v->str_pool) : NULL;
    int64_t    pool_used = 0;

    for (int64_t i = 0; i < n; i++) {
        ray_str_t* d = &elems[i];
        memset(d, 0, sizeof(ray_str_t));
        if (nulls && nulls[i]) {
            /* Missing STR input is the canonical empty representation. */
            v->attrs |= RAY_ATTR_HAS_NULLS;
        } else if (lens[i] <= RAY_STR_INLINE_MAX) {
            d->len = lens[i];
            if (lens[i] > 0) memcpy(d->data, ptrs[i], lens[i]);
            else v->attrs |= RAY_ATTR_HAS_NULLS;
        } else {
            if ((uint64_t)pool_used > UINT32_MAX ||
                (uint64_t)lens[i] > UINT32_MAX - (uint64_t)pool_used) {
                ray_release(v);
                return ray_error("range", "str_vec_from_parts: pool offset exceeds %lld bytes", (long long)UINT32_MAX);
            }
            memcpy(pool_base + pool_used, ptrs[i], lens[i]);
            d->len      = lens[i];
            d->pool_off = (uint32_t)pool_used;
            memcpy(d->prefix, ptrs[i], 4);
            ray_str_t_cache_hash(d, pool_base);
            pool_used  += (int64_t)lens[i];
        }
    }

    if (v->str_pool) v->str_pool->len = pool_used;
    v->len = n;

    return v;
}

/* --------------------------------------------------------------------------
 * ray_str_vec_get — read a string from a RAY_STR vector by index
 *
 * Returns a pointer to the string data (inline or pool) and sets *out_len.
 * Returns NULL for invalid input or out-of-bounds index.
 * -------------------------------------------------------------------------- */

const char* ray_str_vec_get(ray_t* vec, int64_t idx, size_t* out_len) {
    if (out_len) *out_len = 0;
    if (!vec || RAY_IS_ERR(vec) || vec->type != RAY_STR) return NULL;
    if (idx < 0 || idx >= vec->len) return NULL;

    /* Slice: redirect to parent */
    ray_t* data_owner = vec;
    int64_t data_idx = idx;
    if (vec->attrs & RAY_ATTR_SLICE) {
        data_owner = vec->slice_parent;
        data_idx = vec->slice_offset + idx;
    }

    const ray_str_t* elem = &((const ray_str_t*)ray_data(data_owner))[data_idx];
    if (out_len) *out_len = elem->len;

    if (elem->len == 0) return "";
    if (ray_str_is_inline(elem)) return elem->data;

    /* Pooled: resolve via pool */
    if (!data_owner->str_pool) return NULL;
    return (const char*)ray_data(data_owner->str_pool) + elem->pool_off;
}

/* --------------------------------------------------------------------------
 * ray_str_vec_set — update string at index in a RAY_STR vector
 *
 * Overwrites element at idx. Old pooled bytes become dead space (reclaimed
 * by ray_str_vec_compact). New pooled strings are appended to the pool.
 * -------------------------------------------------------------------------- */

/* A slice view owns neither the descriptors nor the pool it reads: its aux
 * holds slice_parent/slice_offset, not str_pool, and ray_cow keeps a unique
 * view's header, so an in-place write would land in the parent.  Build an
 * owned vector of the view's strings with the replacement at idx, as
 * vec_set_slice_cow does for fixed-width types.  s may point into the
 * parent's pool: the view (and so the parent) stays alive until the copy is
 * done.  On success the caller's reference to the view is taken; on failure
 * the view is untouched and still the caller's. */
/* idx = -1 replaces nothing: an owned, compact copy of the view's strings
 * (ray_str_vec_compact on a slice). */
static __attribute__((cold, noinline))
ray_t* str_vec_set_slice_cow(ray_t* vec, int64_t idx, const char* s, size_t len) {
    ray_t* out = ray_vec_new(RAY_STR, vec->len);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    for (int64_t i = 0; i < vec->len; i++) {
        size_t el = len;
        const char* ep = s;
        if (i != idx) {
            ep = ray_str_vec_get(vec, i, &el);
            if (!ep) { ep = ""; el = 0; }
        }
        ray_t* next = ray_str_vec_append(out, ep, el);
        if (!next || RAY_IS_ERR(next)) {
            ray_release(out);   /* append failed: out is still ours */
            return next ? next : ray_error("oom", NULL);
        }
        out = next;
    }
    ray_release(vec);
    return out;
}

ray_t* ray_str_vec_set(ray_t* vec, int64_t idx, const char* s, size_t len) {
    if (!vec || RAY_IS_ERR(vec)) return vec;
    if (vec->type != RAY_STR) return ray_error("type", "str_vec_set: expects a str vector, got %s", ray_type_name(vec->type));
    if (idx < 0 || idx >= vec->len) return ray_error("range", "str_vec_set: index out of bounds [0,%lld), got %lld", (long long)vec->len, (long long)idx);
    if (len > UINT32_MAX) return ray_error("range", "str_vec_set: string length exceeds %lld bytes, got %lld", (long long)UINT32_MAX, (long long)len);

    if (RAY_UNLIKELY(vec->attrs & RAY_ATTR_SLICE))
        return str_vec_set_slice_cow(vec, idx, s, len);

    ray_t* original = vec;
    vec = ray_cow(vec);
    if (!vec || RAY_IS_ERR(vec)) return vec ? vec : ray_error("oom", NULL);   /* a failed copy: the input untouched, never C NULL */
    /* Writing a slot value invalidates any attached index, as in ray_vec_set. */
    ray_t* index = str_vec_index_take(vec);
    /* An inline string (the null too) lives in its cell: a shared or mapped
     * pool is copied only for a string that goes into it (#3508). */
    if (len > RAY_STR_INLINE_MAX && !str_pool_cow(vec)) goto fail_oom;

    ray_str_t* elem = &((ray_str_t*)ray_data(vec))[idx];

    if (len <= RAY_STR_INLINE_MAX) {
        /* Track dead bytes if old string was pooled — in a pool of our own
         * only: a shared or mapped one is not ours to write. */
        if (!ray_str_is_inline(elem) && elem->len > 0 && vec->str_pool &&
            vec->str_pool->mmod == 0 && ray_atomic_load(&vec->str_pool->rc) == 1) {
            str_pool_add_dead(vec, elem->len);
        }
        memset(elem, 0, sizeof(ray_str_t));
        elem->len = (uint32_t)len;
        if (len > 0) memcpy(elem->data, s, len);
        else vec->attrs |= RAY_ATTR_HAS_NULLS;
    } else {
        if (!vec->str_pool) {
            size_t init_pool = len < 256 ? 256 : len * 2;
            vec->str_pool = ray_alloc(init_pool);
            if (!vec->str_pool || RAY_IS_ERR(vec->str_pool)) {
                vec->str_pool = NULL;
                goto fail_oom;
            }
            vec->str_pool->type = RAY_U8;
            vec->str_pool->len = 0;
        }

        /* Grow pool if needed */
        int64_t pool_used = vec->str_pool->len;
        if (pool_used < 0 || (uint64_t)pool_used > UINT32_MAX ||
            (uint64_t)len > UINT32_MAX - (uint64_t)pool_used)
            goto fail_range;
        size_t pool_cap = ray_block_data_bytes(vec->str_pool);
        size_t need = (size_t)pool_used + len;
        if (need > pool_cap) {
            size_t new_cap = pool_cap;
            if (new_cap == 0) new_cap = 256;
            while (new_cap < need) {
                if (new_cap > SIZE_MAX / 2) goto fail_oom;
                new_cap *= 2;
            }
            ray_t* np = ray_scratch_realloc(vec->str_pool, new_cap);
            if (!np || RAY_IS_ERR(np)) goto fail_oom;
            vec->str_pool = np;
        }

        /* Pool alloc succeeded — now safe to modify the element */
        if (!ray_str_is_inline(elem) && elem->len > 0 && vec->str_pool) {
            str_pool_add_dead(vec, elem->len);
        }

        char* pool_base = (char*)ray_data(vec->str_pool);
        memcpy(pool_base + pool_used, s, len);
        memset(elem, 0, sizeof(ray_str_t));
        elem->len = (uint32_t)len;
        memcpy(elem->prefix, s, 4);
        elem->pool_off = (uint32_t)pool_used;
        ray_str_t_cache_hash(elem, pool_base);
        vec->str_pool->len = pool_used + (int64_t)len;
    }

    str_vec_index_done(index);
    return vec;

fail_oom:
    str_vec_index_untake(vec, original, index);
    ray_cow_abandon(vec, original);   /* the caller keeps its vec (#1857) */
    return ray_error("oom", NULL);
fail_range:
    str_vec_index_untake(vec, original, index);
    ray_cow_abandon(vec, original);   /* the caller keeps its vec (#1857) */
    return ray_error("range", "str_vec_set: pool offset exceeds %lld bytes", (long long)UINT32_MAX);
}

/* --------------------------------------------------------------------------
 * ray_str_vec_insert_at — insert a single string at position idx.
 *
 * Wraps (s, len) into a 1-element RAY_STR vector and delegates to
 * ray_vec_insert_vec_at, which handles pool merging via ray_vec_concat.
 *
 * A growing write, as ray_vec_insert_at and the other ray_str_vec_* writes
 * (#1942): on success it takes the caller's reference to vec, released here
 * once the new vector is made; on failure it answers an owned error and
 * leaves vec untouched, the caller's.  It used to borrow vec, so a caller
 * written as `v = ray_str_vec_insert_at(v, ...)` leaked the old vector.
 * -------------------------------------------------------------------------- */

ray_t* ray_str_vec_insert_at(ray_t* vec, int64_t idx, const char* s, size_t len) {
    if (!vec || RAY_IS_ERR(vec)) return vec;
    if (vec->type != RAY_STR) return ray_error("type", "str_vec_insert_at: expects a str vector, got %s", ray_type_name(vec->type));
    if (idx < 0 || idx > vec->len) return ray_error("range", "str_vec_insert_at: index out of bounds [0,%lld], got %lld", (long long)vec->len, (long long)idx);

    ray_t* tmp = ray_vec_new(RAY_STR, 1);
    if (!tmp || RAY_IS_ERR(tmp)) return tmp ? tmp : ray_error("oom", NULL);

    ray_t* tmp2 = ray_str_vec_append(tmp, s, len);
    if (!tmp2 || RAY_IS_ERR(tmp2)) { ray_release(tmp); return tmp2 ? tmp2 : ray_error("oom", NULL); }

    ray_t* result = ray_vec_insert_vec_at(vec, idx, tmp2);
    ray_release(tmp2);
    if (!result) return ray_error("oom", NULL);   /* vec untouched */
    if (!RAY_IS_ERR(result) && result != vec) ray_release(vec);   /* taken */
    return result;
}

/* --------------------------------------------------------------------------
 * ray_str_vec_compact — reclaim dead pool space
 *
 * Allocates a fresh pool containing only live pooled strings, updates
 * element offsets, and releases the old pool.
 * -------------------------------------------------------------------------- */

ray_t* ray_str_vec_compact(ray_t* vec) {
    if (!vec || RAY_IS_ERR(vec)) return vec;
    if (vec->type != RAY_STR) return ray_error("type", "str_vec_compact: expects a str vector, got %s", ray_type_name(vec->type));
    /* A slice's aux is slice_parent/slice_offset, not str_pool, and the
     * pool it reads is the parent's: answer an owned copy of the view's
     * strings, which holds only their live bytes. */
    if (RAY_UNLIKELY(vec->attrs & RAY_ATTR_SLICE))
        return str_vec_set_slice_cow(vec, -1, NULL, 0);
    if (!vec->str_pool || RAY_IS_ERR(vec->str_pool)) return vec;

    /* The live size from the cells, not the dead-byte counter: the counter
     * saturates at UINT32_MAX, and an inline write into a shared or mapped
     * pool does not count what it leaves dead (#3508).  Nothing dead, the
     * vector stays as it is. */
    ray_str_t* elems = (ray_str_t*)ray_data(vec);
    size_t live_size = 0;
    for (int64_t i = 0; i < vec->len; i++) {
        if (ray_vec_is_null(vec, i) || ray_str_is_inline(&elems[i]) || elems[i].len == 0) continue;
        live_size += elems[i].len;
    }
    if (vec->str_pool->len >= 0 && live_size >= (size_t)vec->str_pool->len) return vec;

    ray_t* original = vec;
    vec = ray_cow(vec);
    if (!vec || RAY_IS_ERR(vec)) return vec ? vec : ray_error("oom", NULL);   /* a failed copy: the input untouched, never C NULL */
    /* The pool is replaced: the index's snapshot would name the old one. */
    ray_t* idx = str_vec_index_take(vec);
    if (!str_pool_cow(vec)) {
        str_vec_index_untake(vec, original, idx);
        ray_cow_abandon(vec, original);   /* the caller keeps its vec (#1857) */
        return ray_error("oom", NULL);
    }
    str_vec_index_done(idx);

    elems = (ray_str_t*)ray_data(vec);   /* ray_cow's copy: the same cells */
    if (live_size == 0) {
        ray_release(vec->str_pool);
        vec->str_pool = NULL;
        return vec;
    }

    ray_t* new_pool = ray_alloc(live_size);
    if (!new_pool || RAY_IS_ERR(new_pool)) return vec;
    new_pool->type = RAY_U8;
    new_pool->len = 0;
    memset(new_pool->aux, 0, 16);

    char* old_base = (char*)ray_data(vec->str_pool);
    char* new_base = (char*)ray_data(new_pool);
    uint32_t write_off = 0;

    for (int64_t i = 0; i < vec->len; i++) {
        if (ray_vec_is_null(vec, i) || ray_str_is_inline(&elems[i]) || elems[i].len == 0) continue;

        uint32_t slen = elems[i].len;
        memcpy(new_base + write_off, old_base + elems[i].pool_off, slen);
        elems[i].pool_off = write_off;
        write_off += slen;
    }

    new_pool->len = (int64_t)write_off;
    ray_release(vec->str_pool);
    vec->str_pool = new_pool;

    return vec;
}

/* --------------------------------------------------------------------------
 * ray_embedding_new — create a flat F32 vector for N*D embedding storage
 * -------------------------------------------------------------------------- */

ray_t* ray_embedding_new(int64_t nrows, int32_t dim) {
    int64_t total = nrows * (int64_t)dim;
    ray_t* v = ray_vec_new(RAY_F32, total);
    if (!v || RAY_IS_ERR(v)) return v;
    v->len = total;
    return v;
}

/* Width-specific null scan for text vectors (issue #533).  SYM nulls are
 * id 0 and STR nulls are length 0, so "any null?" is "any zero in the id /
 * length lane".  The per-row ray_vec_is_null walk cost an out-of-line call
 * plus a width dispatch per cell; this reduces each chunk with a branch-free
 * OR that the compiler vectorizes, and exits after the first chunk that
 * holds a zero.  Still O(n): callers that need the proof once per query
 * should also cache or skip it where the predicate is null-safe. */
#define RAY_TEXT_NULL_SCAN(T, ZERO_EXPR)                                  \
    do {                                                                  \
        const T* p = (const T*)data;                                      \
        int64_t i = 0;                                                    \
        for (; i + 256 <= len; i += 256) {                                \
            unsigned acc = 0;                                             \
            for (int64_t j = i; j < i + 256; j++) acc |= (ZERO_EXPR);     \
            if (acc) return true;                                         \
        }                                                                 \
        unsigned acc = 0;                                                 \
        for (int64_t j = i; j < len; j++) acc |= (ZERO_EXPR);             \
        return acc != 0;                                                  \
    } while (0)

bool ray_vec_text_has_nulls(const ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return false;
    int64_t len = v->len, off = 0;
    while ((v->attrs & RAY_ATTR_SLICE) && v->slice_parent) {
        off += v->slice_offset;
        v = v->slice_parent;
    }
    if (len <= 0) return false;
    if (v->type == RAY_STR) {
        const ray_str_t* data = (const ray_str_t*)ray_data((ray_t*)v) + off;
        RAY_TEXT_NULL_SCAN(ray_str_t, p[j].len == 0);
    }
    if (v->type != RAY_SYM) return false;
    const uint8_t* base = (const uint8_t*)ray_data((ray_t*)v);
    switch (v->attrs & RAY_SYM_W_MASK) {
        case RAY_SYM_W8:  { const void* data = base + off;     RAY_TEXT_NULL_SCAN(uint8_t,  p[j] == 0); }
        case RAY_SYM_W16: { const void* data = base + off * 2; RAY_TEXT_NULL_SCAN(uint16_t, p[j] == 0); }
        case RAY_SYM_W32: { const void* data = base + off * 4; RAY_TEXT_NULL_SCAN(uint32_t, p[j] == 0); }
        default:          { const void* data = base + off * 8; RAY_TEXT_NULL_SCAN(int64_t,  p[j] == 0); }
    }
}
#undef RAY_TEXT_NULL_SCAN

bool ray_vec_is_null(ray_t* vec, int64_t idx) {
    if (!vec || RAY_IS_ERR(vec)) return false;
    if (idx < 0 || idx >= vec->len) return false;

    /* Slice: delegate to parent with adjusted index */
    if (vec->attrs & RAY_ATTR_SLICE) {
        ray_t* parent = vec->slice_parent;
        int64_t pidx = vec->slice_offset + idx;
        return ray_vec_is_null(parent, pidx);
    }

    /* SYM/STR nulls are canonical empty payloads.  Check them directly even
     * when HAS_NULLS is absent so older/persisted vectors and raw gathers
     * observe the same semantics. */
    if (vec->type == RAY_SYM)
        return ray_read_sym(ray_data(vec), idx, RAY_SYM, vec->attrs) == 0;
    if (vec->type == RAY_STR)
        return ((const ray_str_t*)ray_data(vec))[idx].len == 0;

    /* Vec-level fast-path gate: HAS_NULLS clear means no null anywhere. */
    if (!(vec->attrs & RAY_ATTR_HAS_NULLS)) return false;

    /* Sentinels are the sole source of truth.  BOOL/U8 are non-nullable
     * (rejected at the producer) so they can never reach here with
     * HAS_NULLS set; the default arm is unreachable in practice. */
    switch (vec->type) {
        case RAY_F64:
        case RAY_F32:
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:
        case RAY_I32: case RAY_DATE: case RAY_TIME:
        case RAY_I16:
        case RAY_GUID:
            return sentinel_is_null(vec, idx);
        default:
            return false;
    }
}

/* --------------------------------------------------------------------------
 * ray_vec_copy_nulls — copy null state from src to dst
 *
 * dst must have the same len as src (or at least as many elements).
 * Handles direct and slice sources.
 * -------------------------------------------------------------------------- */

ray_err_t ray_vec_copy_nulls(ray_t* dst, const ray_t* src) {
    if (!dst || !src) return RAY_ERR_TYPE;

    /* Use ray_vec_is_null which handles slices and sentinel reads
     * transparently. For non-null sources this returns immediately. */
    if (!ray_vec_may_have_nulls(src)) return RAY_OK;

    for (int64_t i = 0; i < dst->len && i < src->len; i++) {
        if (ray_vec_is_null((ray_t*)src, i)) {
            ray_err_t err = ray_vec_set_null_checked(dst, i, true);
            if (err != RAY_OK) return err;
        }
    }
    return RAY_OK;
}

bool ray_vec_float_noinf(ray_t* v, int64_t off, int64_t n) {
    /* Blocks of 512 cells: a read-only test the compiler vectorises (the
     * bits as integers, sign cleared, are exactly the exponent mask for an
     * infinity), and a rewrite only of a block that holds one, so data
     * with no infinity is read and never written. */
    bool any = false;
    if (v->type == RAY_F64) {
        int64_t* d = (int64_t*)ray_data(v) + off;
        const double nd = NULL_F64;
        int64_t nb; memcpy(&nb, &nd, 8);
        for (int64_t b = 0; b < n; b += 512) {
            int64_t e = n - b < 512 ? n : b + 512, hit = 0;
            for (int64_t i = b; i < e; i++)
                hit |= (d[i] & INT64_C(0x7fffffffffffffff)) == INT64_C(0x7ff0000000000000);
            if (RAY_LIKELY(!hit)) continue;
            any = true;
            for (int64_t i = b; i < e; i++)
                if ((d[i] & INT64_C(0x7fffffffffffffff)) == INT64_C(0x7ff0000000000000)) d[i] = nb;
        }
    } else if (v->type == RAY_F32) {
        int32_t* d = (int32_t*)ray_data(v) + off;
        const float nf = NULL_F32;
        int32_t nb; memcpy(&nb, &nf, 4);
        for (int64_t b = 0; b < n; b += 512) {
            int64_t e = n - b < 512 ? n : b + 512;
            int32_t hit = 0;
            for (int64_t i = b; i < e; i++)
                hit |= (d[i] & INT32_C(0x7fffffff)) == INT32_C(0x7f800000);
            if (RAY_LIKELY(!hit)) continue;
            any = true;
            for (int64_t i = b; i < e; i++)
                if ((d[i] & INT32_C(0x7fffffff)) == INT32_C(0x7f800000)) d[i] = nb;
        }
    } else {
        return false;
    }
    if (any) v->attrs |= RAY_ATTR_HAS_NULLS;
    return any;
}
