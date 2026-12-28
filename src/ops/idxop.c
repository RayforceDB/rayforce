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

#include "idxop.h"
#include "ops/internal.h"
#include "mem/heap.h"
#include "mem/cow.h"
#include "vec/vec.h"
#include "table/table.h"
#include "store/enccol.h"
#include "table/sym.h"
#include "table/domain.h"   /* ray_sym_domain_retain: an index child copied */
#include "lang/eval.h"
#include "ops/ops.h"
#include "ops/rowsel.h"
#include "ops/colgather.h"   /* ray_enc_hash_eq_rowsel: the probe's rows read back */
#include "store/encidx.h"    /* the HASH region layout */
#include "ops/hash.h"     /* ray_hash_bytes: STR hash-index key word */
#include "core/pool.h"    /* parallel hash-index build */
#include "lang/format.h"  /* ray_type_name */
#include <stdatomic.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "core/platform.h"   /* ray_io_counters: the hash build trace */

/* ── Routing observability counters (diagnostic, unsynchronized) ── */
uint64_t ray_idx_consults[IDX_SITE__N];
uint64_t ray_idx_hits[IDX_SITE__N];

#define IDX_USE_SLOTS 512
static struct { const void* key; _Atomic uint64_t n; } g_idx_use[IDX_USE_SLOTS];
static atomic_flag g_idx_use_lock = ATOMIC_FLAG_INIT;
/* Counting is off until `.idx.uses` has been called once in the runtime, so
 * a server that never asks pays one relaxed load per index use. */
static atomic_bool g_idx_use_armed;

static void idx_use_add(const void* key) {
    uint32_t h = (uint32_t)(((uintptr_t)key >> 5) * 2654435761u) & (IDX_USE_SLOTS - 1);
    while (atomic_flag_test_and_set_explicit(&g_idx_use_lock, memory_order_acquire)) { }
    for (uint32_t i = 0; i < IDX_USE_SLOTS; i++) {
        uint32_t s = (h + i) & (IDX_USE_SLOTS - 1);
        if (g_idx_use[s].key == key || g_idx_use[s].key == NULL) {
            g_idx_use[s].key = key;
            atomic_fetch_add_explicit(&g_idx_use[s].n, 1, memory_order_relaxed);
            break;
        }
    }                                                     /* table full: drop the count */
    atomic_flag_clear_explicit(&g_idx_use_lock, memory_order_release);
}

void ray_idx_note_use(const ray_t* col) {
    if (!atomic_load_explicit(&g_idx_use_armed, memory_order_relaxed)) return;
    if (!col || RAY_IS_ERR(col) || !(col->attrs & RAY_ATTR_HAS_INDEX) || !col->index) return;
    idx_use_add(col->index);
}

/* A directory answer counts under the encoded payload (it has no index
 * block until materialized), as the lazy cache keys it: every header copy
 * of the column reports the same uses. */
void ray_idx_note_use_enc(const ray_t* encv) {
    if (!atomic_load_explicit(&g_idx_use_armed, memory_order_relaxed)) return;
    if (encv && !RAY_IS_ERR(encv) && encv->type == RAY_ENCCOL) {
        const ray_enccol_t* e = ray_enccol_of((ray_t*)encv);
        if (e) idx_use_add(e);
    }
}

void ray_idx_uses_reset(void) {
    atomic_store_explicit(&g_idx_use_armed, false, memory_order_relaxed);
    while (atomic_flag_test_and_set_explicit(&g_idx_use_lock, memory_order_acquire)) { }
    memset(g_idx_use, 0, sizeof g_idx_use);
    atomic_flag_clear_explicit(&g_idx_use_lock, memory_order_release);
}

static const void* lazy_use_key(const ray_t* col);   /* the lazy hash cache, below */

ray_t* ray_idx_uses_fn(ray_t* tbl) {
    if (!tbl || tbl->type != RAY_TABLE)
        return ray_error("type", ".idx.uses expects a table, got %s", tbl ? ray_type_name(tbl->type) : "null");
    atomic_store_explicit(&g_idx_use_armed, true, memory_order_relaxed);
    /* Under the lock only copy the live (key, count) pairs out and reset;
     * matching columns and building the result allocate, so they run after. */
    struct { const void* key; uint64_t n; } snap[IDX_USE_SLOTS];
    uint32_t ns = 0;
    while (atomic_flag_test_and_set_explicit(&g_idx_use_lock, memory_order_acquire)) { }
    for (uint32_t s = 0; s < IDX_USE_SLOTS; s++)
        if (g_idx_use[s].key && g_idx_use[s].n) {
            snap[ns].key = g_idx_use[s].key;
            snap[ns].n = g_idx_use[s].n;
            ns++;
        }
    memset(g_idx_use, 0, sizeof g_idx_use);              /* reset */
    atomic_flag_clear_explicit(&g_idx_use_lock, memory_order_release);

    int64_t nc = ray_table_ncols(tbl);
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, nc);
    if (RAY_IS_ERR(keys)) return keys;
    ray_t* vals = ray_vec_new(RAY_I64, nc);
    if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }
    for (int64_t c = 0; c < nc; c++) {
        /* Never decode: an encoded column has no attached index until it is
         * materialized, and the materialization carries any index it built. */
        ray_t* enc = ray_table_get_col_enc_idx(tbl, c);
        ray_t* col = enc ? ray_enccol_decoded_peek(enc) : ray_table_col_idx(tbl, c);
        if (col && RAY_IS_ERR(col)) continue;
        if (!col && !enc) continue;
        /* A lazy in-memory hash counts under the column it was built for,
         * a directory answer under the encoded object. */
        const void* own = (col && (col->attrs & RAY_ATTR_HAS_INDEX)) ? (const void*)col->index : NULL;
        const void* lazy = lazy_use_key(enc ? enc : col);
        const void* dir = enc ? (const void*)ray_enccol_of(enc) : NULL;   /* ray_idx_note_use_enc */
        /* a parted column: the uses of its segments' own indexes (#1422) */
        ray_t* pw = NULL;
        if (col && RAY_IS_PARTED(col->type)) pw = col;
        else if (enc && ray_enccol_of(enc)->kind != RAY_ENCCOL_SINGLE) pw = ray_enccol_of(enc)->wrapper;
        if (!own && !lazy && !dir && !pw) continue;
        int64_t cnt = 0;
        for (uint32_t s = 0; s < ns; s++)
            if (snap[s].key == own || snap[s].key == lazy || snap[s].key == dir) cnt += (int64_t)snap[s].n;
        if (pw) {
            ray_t** segs = (ray_t**)ray_data(pw);
            for (int64_t i = 0; i < pw->len; i++) {
                ray_t* sg = segs[i];
                if (!sg || RAY_IS_ERR(sg)) continue;
                ray_t* sv = sg->type == RAY_ENCCOL ? ray_enccol_decoded_peek(sg) : sg;
                const void* sown = (sv && (sv->attrs & RAY_ATTR_HAS_INDEX)) ? (const void*)sv->index : NULL;
                const void* sdir = sg->type == RAY_ENCCOL ? (const void*)ray_enccol_of(sg) : NULL;
                if (!sown && !sdir) continue;
                for (uint32_t s = 0; s < ns; s++)
                    if (snap[s].key == sown || snap[s].key == sdir) cnt += (int64_t)snap[s].n;
            }
        }
        if (cnt == 0) continue;
        int64_t name = ray_table_col_name(tbl, c);
        keys = ray_vec_append_take(keys, &name);
        if (RAY_IS_ERR(keys)) { ray_release(vals); return ray_error("oom", NULL); }
        vals = ray_vec_append_take(vals, &cnt);
        if (RAY_IS_ERR(vals)) { ray_release(keys); return ray_error("oom", NULL); }
    }
    return ray_dict_new(keys, vals);
}

static void idx_stats_dump(void) {
    static const char* names[IDX_SITE__N] = {
        "filter-zone", "filter-bloom", "filter-hash", "filter-part",
        "filter-range", "in", "find", "sort", "distinct", "asof",
        "filter-eq-range", "group-slice", "asof-ordered", "count-distinct",
    };
    for (int i = 0; i < IDX_SITE__N; i++)
        if (ray_idx_consults[i] || ray_idx_hits[i])
            fprintf(stderr, "idx_route %-12s consults=%llu hits=%llu\n",
                    names[i],
                    (unsigned long long)ray_idx_consults[i],
                    (unsigned long long)ray_idx_hits[i]);
    uint64_t zpc = 0, zps = 0;
    ray_exec_test_zone_prune(&zpc, &zps);
    if (zpc)
        fprintf(stderr, "zone_prune chains=%llu vectors=%llu\n", (unsigned long long)zpc, (unsigned long long)zps);
    ray_enc_counters_t k;
    ray_enc_counters_get(&k);
    if (k.decoded_bytes || k.materialized)
        fprintf(stderr, "enc_decode decoded_bytes=%llu materialized=%llu\n",
                (unsigned long long)k.decoded_bytes, (unsigned long long)k.materialized);
}

void ray_idx_stats_init(void) {
    if (ray_env_flag("RAY_IDX_STATS")) atexit(idx_stats_dump);
}

/* Width of one element of a numeric vector type, or 0 if unsupported. */
static int numeric_elem_size(int8_t t) {
    switch (t) {
    case RAY_BOOL: case RAY_U8:                       return 1;
    case RAY_I16:                                     return 2;
    case RAY_I32: case RAY_DATE: case RAY_TIME: case RAY_F32:  return 4;
    case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP: case RAY_F64:            return 8;
    default:                                          return 0;
    }
}

/* Read row i of a numeric vector as a 64-bit hash-input word.  Mirrors the
 * canonical-equality semantics in the rest of the codebase: -0.0 / +0.0
 * collapse, NaNs route per-row (caller treats NaN as its own bucket). */
static uint64_t numeric_key_word(const uint8_t* base, int8_t type, int64_t i) {
    int es = numeric_elem_size(type);
    if (type == RAY_F32 || type == RAY_F64) {
        double v;
        if (es == 4) { float t; memcpy(&t, base + i*4, 4); v = (double)t; }
        else         {           memcpy(&v, base + i*8, 8);                }
        v = clear_neg_zero(v);
        if (v != v) {                   /* NaN: per-row bucket via row hash */
            return (uint64_t)i * 0x9E3779B97F4A7C15ULL;
        }
        uint64_t bits;
        memcpy(&bits, &v, 8);
        return bits;
    }
    int64_t k = 0;
    switch (es) {
    case 1: k = (int64_t)base[i]; break;
    case 2: { int16_t t; memcpy(&t, base + i*2, 2); k = (int64_t)t; break; }
    case 4: { int32_t t; memcpy(&t, base + i*4, 4); k = (int64_t)t; break; }
    case 8: { int64_t t; memcpy(&t, base + i*8, 8); k =          t; break; }
    }
    return (uint64_t)k;
}

/* STR hash-index key word: a 64-bit hash of the bytes.  Two distinct
 * strings may share a word, so every STR key compare in the builder and
 * the probes ALSO compares the payload (str_rows_eq / str_row_eq_bytes)
 * and keeps walking on a payload mismatch — the bucket table may hold two
 * groups with the same word. */
static inline uint64_t str_key_word(const char* p, size_t l) {
    return p ? ray_hash_bytes(p, l) : 0;
}

/* GUID hash-index key word: the hash `in` and the hashset take of a guid's
 * 16 bytes.  Like STR's, two distinct guids may share a word, so a GUID key
 * compare also compares the bytes (guid_row_eq_bytes). */
static inline uint64_t guid_key_word(const uint8_t* p) {
    return ray_hash_bytes(p, 16);
}

/* A hash index keyed on a hash of each row's bytes, whose word hits are
 * confirmed against the bytes: STR and GUID.  Its gkeys are not values, so
 * an int64 key is never a probe of it. */
static inline bool hash_byte_keyed(int8_t t) {
    return t == RAY_STR || t == RAY_GUID;
}

/* Row i of `v` as the hash-index key word: numeric → numeric_key_word,
 * SYM → the column-domain id (width-aware), STR → str_key_word, GUID →
 * guid_key_word. */
static uint64_t hash_row_key_word(ray_t* v, const uint8_t* base, int64_t i) {
    if (v->type == RAY_SYM) return (uint64_t)ray_read_sym(base, i, RAY_SYM, v->attrs);
    if (v->type == RAY_STR) {
        size_t l = 0;
        const char* p = ray_str_vec_get(v, i, &l);
        return str_key_word(p, l);
    }
    if (v->type == RAY_GUID) return guid_key_word(base + i * 16);
    return numeric_key_word(base, v->type, i);
}

static bool str_row_eq_bytes(ray_t* v, int64_t i, const char* p, size_t l) {
    size_t il = 0;
    const char* ip = ray_str_vec_get(v, i, &il);
    if (!ip) ip = "";
    if (!p)  p  = "";
    return il == l && memcmp(ip, p, l) == 0;
}

static bool str_rows_eq(ray_t* v, int64_t i, int64_t j) {
    size_t jl = 0;
    const char* jp = ray_str_vec_get(v, j, &jl);
    return str_row_eq_bytes(v, i, jp, jl);
}

static inline bool guid_row_eq_bytes(ray_t* v, int64_t i, const uint8_t* p) {
    return memcmp((const uint8_t*)ray_data(v) + i * 16, p, 16) == 0;
}

/* Rows i and j of a byte-keyed vector hold the same key. */
static bool hash_rows_eq(ray_t* v, int64_t i, int64_t j) {
    if (v->type == RAY_GUID)
        return guid_row_eq_bytes(v, i, (const uint8_t*)ray_data(v) + j * 16);
    return str_rows_eq(v, i, j);
}

/* Returns true iff numeric vector v is non-descending.  v1 scope: rejects
 * (returns false) if any null or NaN is present — callers turn false into a
 * verify error.  Caller has already ensured numeric_elem_size(v->type) > 0. */
static bool vec_is_ascending(const ray_t* v) {
    int64_t n = v->len;
    if (n < 2) return true;
    if (ray_vec_may_have_nulls(v)) {
        for (int64_t i = 0; i < n; i++)
            if (ray_vec_is_null((ray_t*)v, i)) return false;
    }
    const void* b = ray_data((ray_t*)v);
    switch (v->type) {
    case RAY_BOOL: case RAY_U8: {
        const uint8_t* p = b;
        for (int64_t i = 1; i < n; i++) if (p[i] < p[i-1]) return false;
        return true;
    }
    case RAY_I16: {
        const int16_t* p = (const int16_t*)b;
        for (int64_t i = 1; i < n; i++) if (p[i] < p[i-1]) return false;
        return true;
    }
    case RAY_I32: case RAY_DATE: case RAY_TIME: {  /* TIME is 4-byte int32 */
        const int32_t* p = (const int32_t*)b;
        for (int64_t i = 1; i < n; i++) if (p[i] < p[i-1]) return false;
        return true;
    }
    case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP: {
        const int64_t* p = (const int64_t*)b;
        for (int64_t i = 1; i < n; i++) if (p[i] < p[i-1]) return false;
        return true;
    }
    case RAY_F32: {
        const float* p = (const float*)b;
        for (int64_t i = 0; i < n; i++) if (p[i] != p[i]) return false; /* NaN */
        for (int64_t i = 1; i < n; i++) if (p[i] < p[i-1]) return false;
        return true;
    }
    case RAY_F64: {
        const double* p = (const double*)b;
        for (int64_t i = 0; i < n; i++) if (p[i] != p[i]) return false; /* NaN */
        for (int64_t i = 1; i < n; i++) if (p[i] < p[i-1]) return false;
        return true;
    }
    default: return false;
    }
}

/* 64-bit avalanche mix (splittable hash from Stafford / xxhash). */
static inline uint64_t mix64(uint64_t x) {
    return ray_index_mix64(x);
}

/* Smallest power of two >= n, clamped to >= 1. */
static uint64_t next_pow2(uint64_t n) {
    if (n <= 1) return 1;
    uint64_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

/* True iff all non-null rows are distinct.  Open-addressing probe over a
 * power-of-two table sized ~2x the row count.  v1: numeric vectors only.
 * Returns false on OOM so the caller raises a verify error (conservative). */
static bool vec_all_distinct(const ray_t* v) {
    int64_t n = v->len;
    if (n < 2) return true;
    uint64_t cap = next_pow2((uint64_t)n * 2 + 1);
    if (cap < 16) cap = 16;
    uint64_t mask = cap - 1;
    /* Transient scratch table, deliberately off-heap (freed before return);
     * it is never an owned ray_t, unlike the persistent hash-index table. */
    int64_t* slot = (int64_t*)ray_calloc_raw((size_t)((size_t)cap) * (sizeof(int64_t))); /* 0 = empty; store i+1 */
    if (!slot) return false;
    const uint8_t* base = (const uint8_t*)ray_data((ray_t*)v);
    bool ok = true;
    bool is_str = (v->type == RAY_STR);
    for (int64_t i = 0; i < n && ok; i++) {
        if (ray_vec_is_null((ray_t*)v, i)) continue;
        uint64_t hi = hash_row_key_word((ray_t*)v, base, i);
        uint64_t h = mix64(hi) & mask;
        for (;;) {
            int64_t cur = slot[h];
            if (cur == 0) { slot[h] = i + 1; break; }
            if (hash_row_key_word((ray_t*)v, base, cur - 1) == hi &&
                (!is_str || str_rows_eq((ray_t*)v, cur - 1, i))) { ok = false; break; } /* dup */
            h = (h + 1) & mask;
        }
    }
    ray_free_raw(slot);
    return ok;
}

/* --------------------------------------------------------------------------
 * Index ray_t allocation / destruction helpers
 *
 * The block layout: 32-byte ray_t header + ray_index_t payload in data[].
 * type = RAY_INDEX, attrs = 0 (the index itself is never sliced or aliased),
 * len = sizeof(ray_index_t) (so callers can sanity-check the payload size).
 * -------------------------------------------------------------------------- */

static ray_t* ray_index_alloc(ray_idx_kind_t kind, int8_t parent_type, int64_t parent_len) {
    ray_t* idx = ray_alloc(sizeof(ray_index_t));
    if (!idx || RAY_IS_ERR(idx)) return idx;
    idx->type  = RAY_INDEX;
    idx->attrs = 0;
    idx->len   = (int64_t)sizeof(ray_index_t);
    memset(idx->data, 0, sizeof(ray_index_t));
    idx->index = NULL;   /* a hash index's delta slot (ray_index_delta_slot) */
    ray_index_t* ix = ray_index_payload(idx);
    ix->kind         = (uint8_t)kind;
    ix->parent_type  = parent_type;
    ix->built_for_len = parent_len;
    return idx;
}

/* --------------------------------------------------------------------------
 * Table-resident key index (RAY_IDX_UKEY)
 *
 * A table's aux is zero-init, so unlike a vector there is nothing to snapshot
 * and restore — attach is a pointer write plus the attrs bit, detach clears
 * both.  Refcounting rides the type-agnostic RAY_ATTR_HAS_INDEX arms of
 * ray_retain_owned_refs / ray_release_owned_refs, so the index dies with the
 * table and a copied table is handled by the caller (a fresh table starts
 * without one).
 * -------------------------------------------------------------------------- */

ray_t* ray_index_build_ukey(const int64_t* kci, int64_t nk, int64_t entries) {
    if (nk <= 0 || nk > RAY_UKEY_MAX_COLS) return NULL;
    for (int64_t k = 0; k < nk; k++)
        if (kci[k] < 0 || kci[k] > INT16_MAX) return NULL;  /* kci is int16 */
    uint64_t cap = 16;
    while (cap < (uint64_t)entries * 2) {
        if (cap > (UINT64_MAX >> 1)) return ray_error("oom", NULL);
        cap <<= 1;
    }
    ray_t* slots = ray_vec_new(RAY_I64, (int64_t)cap);
    if (!slots || RAY_IS_ERR(slots)) return slots ? slots : ray_error("oom", NULL);
    slots->len = (int64_t)cap;
    memset(ray_data(slots), 0, (size_t)cap * sizeof(int64_t));

    ray_t* idx = ray_index_alloc(RAY_IDX_UKEY, RAY_TABLE, 0);
    if (!idx || RAY_IS_ERR(idx)) { ray_release(slots); return idx ? idx : ray_error("oom", NULL); }
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.ukey.slots = slots;
    ix->u.ukey.mask  = cap - 1;
    ix->u.ukey.nrows = 0;
    ix->u.ukey.n_tomb = 0;
    ix->u.ukey.nk    = nk;
    for (int64_t k = 0; k < nk; k++) ix->u.ukey.kci[k] = (int16_t)kci[k];
    return idx;
}

bool ray_table_ukey_attach(ray_t* tbl, ray_t* idx) {
    if (!tbl || tbl->type != RAY_TABLE || !idx || RAY_IS_ERR(idx)) return false;
    if (tbl->attrs & RAY_ATTR_HAS_INDEX) return false;
    tbl->index    = idx;
    tbl->_idx_pad = NULL;
    tbl->attrs   |= RAY_ATTR_HAS_INDEX;
    return true;
}

ray_index_t* ray_table_ukey_get(ray_t* tbl) {
    if (!tbl || tbl->type != RAY_TABLE) return NULL;
    if (!(tbl->attrs & RAY_ATTR_HAS_INDEX)) return NULL;
    ray_t* idx = tbl->index;
    if (!idx || RAY_IS_ERR(idx) || idx->type != RAY_INDEX) return NULL;
    ray_index_t* ix = ray_index_payload(idx);
    return ix->kind == RAY_IDX_UKEY ? ix : NULL;
}

void ray_table_ukey_drop(ray_t* tbl) {
    if (!tbl || tbl->type != RAY_TABLE) return;
    if (!(tbl->attrs & RAY_ATTR_HAS_INDEX)) return;
    ray_t* idx = tbl->index;
    tbl->index    = NULL;
    tbl->_idx_pad = NULL;
    tbl->attrs   &= (uint8_t)~RAY_ATTR_HAS_INDEX;
    if (idx && !RAY_IS_ERR(idx)) ray_release(idx);
}

/* --------------------------------------------------------------------------
 * Saved-aux retain / release
 *
 * The 16 byte snapshot preserves the parent's original aux-union bytes
 * across attach/detach.  Since index attach is restricted to numeric
 * types (see prepare_attach), the snapshot contains either:
 *   - all-zero bytes (no link, no nulls), or
 *   - bytes 8-15 hold an int64 link_target (HAS_LINK on I32/I64 cols).
 * Neither case carries an owning ray_t* reference, so retain/release
 * are no-ops.  The functions remain to preserve the heap.c / vec.c
 * call sites symmetric with the pre-migration layout. */

void ray_index_release_saved(ray_index_t* ix) {
    (void)ix;
}

void ray_index_retain_saved(ray_index_t* ix) {
    (void)ix;
}

/* --------------------------------------------------------------------------
 * Per-kind payload retain / release
 * -------------------------------------------------------------------------- */

void ray_index_release_payload(ray_index_t* ix) {
    switch ((ray_idx_kind_t)ix->kind) {
    case RAY_IDX_UKEY:
        if (ix->u.ukey.slots && !RAY_IS_ERR(ix->u.ukey.slots))
            ray_release(ix->u.ukey.slots);
        break;
    case RAY_IDX_HASH:
        if (ix->u.hash.table && !RAY_IS_ERR(ix->u.hash.table))
            ray_release(ix->u.hash.table);
        if (ix->u.hash.gkeys && !RAY_IS_ERR(ix->u.hash.gkeys))
            ray_release(ix->u.hash.gkeys);
        if (ix->u.hash.offs && !RAY_IS_ERR(ix->u.hash.offs))
            ray_release(ix->u.hash.offs);
        if (ix->u.hash.rows && !RAY_IS_ERR(ix->u.hash.rows))
            ray_release(ix->u.hash.rows);
        ix->u.hash.table = ix->u.hash.gkeys = NULL;
        ix->u.hash.offs  = ix->u.hash.rows  = NULL;
        if (ix->markers & RAY_MARK_HASH_DELTA) {
            ray_t** ds = ray_index_delta_slot(ix);
            if (*ds && !RAY_IS_ERR(*ds)) ray_release(*ds);
            *ds = NULL;
            ix->markers &= (uint8_t)~RAY_MARK_HASH_DELTA;
        }
        break;
    case RAY_IDX_SORT:
        if (ix->u.sort.perm && !RAY_IS_ERR(ix->u.sort.perm))
            ray_release(ix->u.sort.perm);
        ix->u.sort.perm = NULL;
        break;
    case RAY_IDX_BLOOM:
        if (ix->u.bloom.bits && !RAY_IS_ERR(ix->u.bloom.bits))
            ray_release(ix->u.bloom.bits);
        ix->u.bloom.bits = NULL;
        break;
    case RAY_IDX_CHUNK_ZONE:
        if (ix->u.chunk_zone.mins && !RAY_IS_ERR(ix->u.chunk_zone.mins))
            ray_release(ix->u.chunk_zone.mins);
        if (ix->u.chunk_zone.maxs && !RAY_IS_ERR(ix->u.chunk_zone.maxs))
            ray_release(ix->u.chunk_zone.maxs);
        if (ix->u.chunk_zone.null_bits && !RAY_IS_ERR(ix->u.chunk_zone.null_bits))
            ray_release(ix->u.chunk_zone.null_bits);
        if (ix->u.chunk_zone.aggs && !RAY_IS_ERR(ix->u.chunk_zone.aggs))
            ray_release(ix->u.chunk_zone.aggs);
        ix->u.chunk_zone.mins = NULL;
        ix->u.chunk_zone.maxs = NULL;
        ix->u.chunk_zone.null_bits = NULL;
        ix->u.chunk_zone.aggs = NULL;
        break;
    case RAY_IDX_PART:
        if (ix->u.part.keys   && !RAY_IS_ERR(ix->u.part.keys))   ray_release(ix->u.part.keys);
        if (ix->u.part.starts && !RAY_IS_ERR(ix->u.part.starts)) ray_release(ix->u.part.starts);
        if (ix->u.part.lens   && !RAY_IS_ERR(ix->u.part.lens))   ray_release(ix->u.part.lens);
        ix->u.part.keys = ix->u.part.starts = ix->u.part.lens = NULL;
        break;
    case RAY_IDX_DICT:
        if (ix->u.dict.codes  && !RAY_IS_ERR(ix->u.dict.codes))  ray_release(ix->u.dict.codes);
        if (ix->u.dict.first_occ && !RAY_IS_ERR(ix->u.dict.first_occ)) ray_release(ix->u.dict.first_occ);
        ix->u.dict.codes = ix->u.dict.first_occ = NULL;
        break;
    case RAY_IDX_ZONE:
    case RAY_IDX_NONE:
        break;
    }
}

int ray_index_child_blocks(const ray_index_t* ix, ray_t** out, int cap) {
    ray_t* c[5] = { NULL, NULL, NULL, NULL, NULL };
    switch ((ray_idx_kind_t)ix->kind) {
    case RAY_IDX_UKEY:       c[0] = ix->u.ukey.slots; break;
    case RAY_IDX_HASH:
        c[0] = ix->u.hash.table; c[1] = ix->u.hash.gkeys;
        c[2] = ix->u.hash.offs;  c[3] = ix->u.hash.rows;
        c[4] = ray_index_hash_delta(ix);
        break;
    case RAY_IDX_SORT:       c[0] = ix->u.sort.perm; break;
    case RAY_IDX_BLOOM:      c[0] = ix->u.bloom.bits; break;
    case RAY_IDX_CHUNK_ZONE:
        c[0] = ix->u.chunk_zone.mins; c[1] = ix->u.chunk_zone.maxs;
        c[2] = ix->u.chunk_zone.null_bits; c[3] = ix->u.chunk_zone.aggs;
        break;
    case RAY_IDX_PART:
        c[0] = ix->u.part.keys; c[1] = ix->u.part.starts; c[2] = ix->u.part.lens;
        break;
    case RAY_IDX_DICT:
        c[0] = ix->u.dict.codes; c[1] = ix->u.dict.first_occ;
        break;
    case RAY_IDX_ZONE:
    case RAY_IDX_NONE:
        break;
    }
    int n = 0;
    for (int i = 0; i < 5 && n < cap; i++)
        if (c[i] && !RAY_IS_ERR(c[i])) out[n++] = c[i];
    return n;
}

void ray_index_retain_payload(ray_index_t* ix) {
    switch ((ray_idx_kind_t)ix->kind) {
    case RAY_IDX_UKEY:
        if (ix->u.ukey.slots && !RAY_IS_ERR(ix->u.ukey.slots))
            ray_retain(ix->u.ukey.slots);
        break;
    case RAY_IDX_HASH:
        if (ix->u.hash.table && !RAY_IS_ERR(ix->u.hash.table))
            ray_retain(ix->u.hash.table);
        if (ix->u.hash.gkeys && !RAY_IS_ERR(ix->u.hash.gkeys))
            ray_retain(ix->u.hash.gkeys);
        if (ix->u.hash.offs && !RAY_IS_ERR(ix->u.hash.offs))
            ray_retain(ix->u.hash.offs);
        if (ix->u.hash.rows && !RAY_IS_ERR(ix->u.hash.rows))
            ray_retain(ix->u.hash.rows);
        if (ray_index_hash_delta(ix)) ray_retain(ray_index_hash_delta(ix));
        break;
    case RAY_IDX_SORT:
        if (ix->u.sort.perm && !RAY_IS_ERR(ix->u.sort.perm))
            ray_retain(ix->u.sort.perm);
        break;
    case RAY_IDX_BLOOM:
        if (ix->u.bloom.bits && !RAY_IS_ERR(ix->u.bloom.bits))
            ray_retain(ix->u.bloom.bits);
        break;
    case RAY_IDX_CHUNK_ZONE:
        if (ix->u.chunk_zone.mins && !RAY_IS_ERR(ix->u.chunk_zone.mins))
            ray_retain(ix->u.chunk_zone.mins);
        if (ix->u.chunk_zone.maxs && !RAY_IS_ERR(ix->u.chunk_zone.maxs))
            ray_retain(ix->u.chunk_zone.maxs);
        if (ix->u.chunk_zone.null_bits && !RAY_IS_ERR(ix->u.chunk_zone.null_bits))
            ray_retain(ix->u.chunk_zone.null_bits);
        if (ix->u.chunk_zone.aggs && !RAY_IS_ERR(ix->u.chunk_zone.aggs))
            ray_retain(ix->u.chunk_zone.aggs);
        break;
    case RAY_IDX_PART:
        if (ix->u.part.keys   && !RAY_IS_ERR(ix->u.part.keys))   ray_retain(ix->u.part.keys);
        if (ix->u.part.starts && !RAY_IS_ERR(ix->u.part.starts)) ray_retain(ix->u.part.starts);
        if (ix->u.part.lens   && !RAY_IS_ERR(ix->u.part.lens))   ray_retain(ix->u.part.lens);
        break;
    case RAY_IDX_DICT:
        if (ix->u.dict.codes  && !RAY_IS_ERR(ix->u.dict.codes))  ray_retain(ix->u.dict.codes);
        if (ix->u.dict.first_occ && !RAY_IS_ERR(ix->u.dict.first_occ)) ray_retain(ix->u.dict.first_occ);
        break;
    case RAY_IDX_ZONE:
    case RAY_IDX_NONE:
        break;
    }
}

/* Deep-clone a RAY_INDEX block, sharing (retaining) its payload child vectors.
 * ray_alloc_copy CANNOT be used here: a RAY_INDEX block's type (97) is outside
 * the vector-type range, so ray_alloc_copy computes data_size==0 and copies
 * only the 32-byte header, silently dropping the ray_index_t payload (kind,
 * markers, child pointers).  Used when a marker must be set on an index block
 * that is shared after copy-on-write. */
static ray_t* clone_index_block(ray_t* blk) {
    ray_index_t* src = ray_index_payload(blk);
    ray_t* nb = ray_index_alloc((ray_idx_kind_t)src->kind, src->parent_type,
                                src->built_for_len);
    if (!nb || RAY_IS_ERR(nb)) return nb ? nb : ray_error("oom", NULL);
    ray_index_t* dst = ray_index_payload(nb);
    memcpy(dst, src, sizeof(ray_index_t));   /* kind, markers, saved_aux, union */
    *ray_index_delta_slot(dst) = ray_index_hash_delta(src);   /* shared with src */
    ray_index_retain_payload(dst);           /* child vectors now referenced twice */
    ray_index_retain_saved(dst);             /* no-op for numeric, kept symmetric */
    return nb;
}

/* --------------------------------------------------------------------------
 * Zone scan -- compute min/max + null count
 *
 * Reads the parent vector before the aux is displaced.  Integer paths
 * cover BOOL/U8/I16/I32/I64/DATE/TIME/TIMESTAMP (all stored in int slots);
 * float paths cover F32/F64.  RAY_SYM/STR/GUID return RAY_ERR_NYI for now;
 * those types will get string-aware min/max in the P4 zone work.
 * -------------------------------------------------------------------------- */

static ray_err_t zone_scan_int(ray_t* v, ray_index_t* ix, int elem_size) {
    int64_t n = v->len;
    int64_t mn = INT64_MAX, mx = INT64_MIN;
    int64_t nn = 0;
    bool any_value = false;
    const uint8_t* base = (const uint8_t*)ray_data(v);

    for (int64_t i = 0; i < n; i++) {
        if (ray_vec_is_null(v, i)) { nn++; continue; }
        int64_t val = 0;
        switch (elem_size) {
        case 1: val = (int64_t)base[i]; break;
        case 2: { int16_t t; memcpy(&t, base + i*2, 2); val = (int64_t)t; break; }
        case 4: { int32_t t; memcpy(&t, base + i*4, 4); val = (int64_t)t; break; }
        case 8: { int64_t t; memcpy(&t, base + i*8, 8); val = t;          break; }
        default: return RAY_ERR_TYPE;
        }
        if (val < mn) mn = val;
        if (val > mx) mx = val;
        any_value = true;
    }
    if (!any_value) { mn = 0; mx = 0; }
    ix->u.zone.min_i  = mn;
    ix->u.zone.max_i  = mx;
    ix->u.zone.n_nulls = nn;
    return RAY_OK;
}

static ray_err_t zone_scan_float(ray_t* v, ray_index_t* ix, int elem_size) {
    int64_t n = v->len;
    double mn = INFINITY, mx = -INFINITY;
    int64_t nn = 0;
    bool any_value = false;
    const uint8_t* base = (const uint8_t*)ray_data(v);

    for (int64_t i = 0; i < n; i++) {
        if (ray_vec_is_null(v, i)) { nn++; continue; }
        double val = 0.0;
        if (elem_size == 4) {
            float t; memcpy(&t, base + i*4, 4); val = (double)t;
        } else {
            memcpy(&val, base + i*8, 8);
        }
        if (isnan(val)) continue;  /* NaNs don't participate in min/max */
        if (val < mn) mn = val;
        if (val > mx) mx = val;
        any_value = true;
    }
    if (!any_value) { mn = 0.0; mx = 0.0; }
    ix->u.zone.min_f  = mn;
    ix->u.zone.max_f  = mx;
    ix->u.zone.n_nulls = nn;
    return RAY_OK;
}

static ray_err_t zone_scan(ray_t* v, ray_index_t* ix) {
    switch (v->type) {
    case RAY_BOOL:
    case RAY_U8:        return zone_scan_int(v, ix, 1);
    case RAY_I16:       return zone_scan_int(v, ix, 2);
    case RAY_I32:
    case RAY_DATE:
    case RAY_TIME:      return zone_scan_int(v, ix, 4);  /* TIME is 4-byte int32 */
    case RAY_I64:
    case RAY_TIMESPAN: case RAY_TIMESTAMP: return zone_scan_int(v, ix, 8);
    case RAY_F32:       return zone_scan_float(v, ix, 4);
    case RAY_F64:       return zone_scan_float(v, ix, 8);
    default:            return RAY_ERR_NYI;
    }
}

/* --------------------------------------------------------------------------
 * Chunk-zone scan -- per-(1<<chunk_log2)-row min/max + null flag
 *
 * For each chunk g in [0, n_chunks) the scan computes the chunk's min and
 * max value across its row range and sets the chunk's null-bit if any row
 * in that chunk is a null sentinel.  Whole-column extrema fall out as
 * min(mins[*]) / max(maxs[*]) so the reduce min/max path can consume this
 * index without needing a separate column-wide zone.
 * -------------------------------------------------------------------------- */

static ray_err_t chunk_zone_scan_int(ray_t* v, ray_index_t* ix,
                                     int elem_size) {
    uint32_t n_chunks = ix->u.chunk_zone.n_chunks;
    uint8_t  log2     = ix->u.chunk_zone.chunk_log2;
    int64_t  csz      = 1LL << log2;
    int64_t  n        = v->len;
    int64_t* mins     = (int64_t*)ray_data(ix->u.chunk_zone.mins);
    int64_t* maxs     = (int64_t*)ray_data(ix->u.chunk_zone.maxs);
    uint8_t* nbits    = (uint8_t*)ray_data(ix->u.chunk_zone.null_bits);
    const uint8_t* base = (const uint8_t*)ray_data(v);

    for (uint32_t g = 0; g < n_chunks; g++) {
        if (RAY_UNLIKELY(ray_interrupted())) return RAY_ERR_CANCEL;
        int64_t s = (int64_t)g * csz;
        int64_t e = s + csz; if (e > n) e = n;
        int64_t mn = INT64_MAX, mx = INT64_MIN;
        uint64_t sum = 0;          /* low word: wraps like the engine's int64 sum */
        int64_t  hi  = 0;          /* high word of the exact 128-bit sum */
        int64_t nn = 0;
        bool any_null = false;
        for (int64_t i = s; i < e; i++) {
            if (ray_vec_is_null(v, i)) { any_null = true; continue; }
            int64_t val = 0;
            switch (elem_size) {
            case 1: val = (int64_t)base[i]; break;
            case 2: { int16_t t; memcpy(&t, base + i*2, 2); val = (int64_t)t; break; }
            case 4: { int32_t t; memcpy(&t, base + i*4, 4); val = (int64_t)t; break; }
            case 8: { int64_t t; memcpy(&t, base + i*8, 8); val = t;          break; }
            default: return RAY_ERR_TYPE;
            }
            if (val < mn) mn = val;
            if (val > mx) mx = val;
            ray_i128_add(&hi, &sum, val);
            nn++;
        }
        if (ix->u.chunk_zone.aggs) {
            int64_t* ag = (int64_t*)ray_data(ix->u.chunk_zone.aggs);
            ag[g] = (int64_t)sum;
            ag[n_chunks + g] = nn;
            if (ix->u.chunk_zone.aggs->len >= 3 * (int64_t)n_chunks)
                ag[2 * (int64_t)n_chunks + g] = hi;
        }
        /* Empty (all-null) chunks keep mn=INT64_MAX / mx=INT64_MIN so
         * the reduce path's min(mins[*]) / max(maxs[*]) ignores them. */
        mins[g] = mn;
        maxs[g] = mx;
        if (any_null) nbits[g >> 3] |= (uint8_t)(1u << (g & 7));
    }
    return RAY_OK;
}

static ray_err_t chunk_zone_scan_float(ray_t* v, ray_index_t* ix,
                                       int elem_size) {
    uint32_t n_chunks = ix->u.chunk_zone.n_chunks;
    uint8_t  log2     = ix->u.chunk_zone.chunk_log2;
    int64_t  csz      = 1LL << log2;
    int64_t  n        = v->len;
    double*  mins     = (double*)ray_data(ix->u.chunk_zone.mins);
    double*  maxs     = (double*)ray_data(ix->u.chunk_zone.maxs);
    uint8_t* nbits    = (uint8_t*)ray_data(ix->u.chunk_zone.null_bits);
    const uint8_t* base = (const uint8_t*)ray_data(v);

    for (uint32_t g = 0; g < n_chunks; g++) {
        if (RAY_UNLIKELY(ray_interrupted())) return RAY_ERR_CANCEL;
        int64_t s = (int64_t)g * csz;
        int64_t e = s + csz; if (e > n) e = n;
        double mn = INFINITY, mx = -INFINITY;
        bool any_null = false;
        for (int64_t i = s; i < e; i++) {
            if (ray_vec_is_null(v, i)) { any_null = true; continue; }
            double val = 0.0;
            if (elem_size == 4) {
                float t; memcpy(&t, base + i*4, 4); val = (double)t;
            } else {
                memcpy(&val, base + i*8, 8);
            }
            if (isnan(val)) { any_null = true; continue; }
            if (val < mn) mn = val;
            if (val > mx) mx = val;
        }
        /* Empty (all-null) chunks keep mn=+inf / mx=-inf so reduce
         * (min/max across mins[]/maxs[]) ignores them. */
        mins[g] = mn;
        maxs[g] = mx;
        if (any_null) nbits[g >> 3] |= (uint8_t)(1u << (g & 7));
    }
    return RAY_OK;
}

static ray_err_t chunk_zone_scan(ray_t* v, ray_index_t* ix) {
    switch (v->type) {
    case RAY_BOOL:
    case RAY_U8:        return chunk_zone_scan_int(v, ix, 1);
    case RAY_I16:       return chunk_zone_scan_int(v, ix, 2);
    case RAY_I32:
    case RAY_DATE:
    case RAY_TIME:      return chunk_zone_scan_int(v, ix, 4);  /* TIME is 4-byte int32 */
    case RAY_I64:
    case RAY_TIMESPAN: case RAY_TIMESTAMP: return chunk_zone_scan_int(v, ix, 8);
    case RAY_F32:       return chunk_zone_scan_float(v, ix, 4);
    case RAY_F64:       return chunk_zone_scan_float(v, ix, 8);
    default:            return RAY_ERR_NYI;
    }
}

/* --------------------------------------------------------------------------
 * Attach
 *
 * The 16-byte snapshot preserves the parent's aux-union bytes across
 * the attachment so detach can restore them byte-for-byte.  For numeric
 * vectors (the only types that may attach) bytes 0-7 are unused and
 * bytes 8-15 carry link_target when HAS_LINK is set — no owned pointers
 * either way.  We do NOT retain anything here; the index pointer install
 * at bytes 0-7 transfers a single ref to the parent (no extra retain).
 * -------------------------------------------------------------------------- */

static ray_t* attach_finalize(ray_t* parent, ray_t* idx) {
    ray_index_t* ix = ray_index_payload(idx);
    /* Snapshot the parent's 16 raw bytes verbatim. */
    memcpy(ix->saved_aux, parent->aux, 16);
    ix->saved_attrs = parent->attrs & RAY_ATTR_HAS_NULLS;

    /* Install the index pointer — overwrites bytes 0-7 with the index ptr.
     * Bytes 8-15 carry link_target when HAS_LINK is set; preserve them.
     * Otherwise zero _idx_pad as a tidy default.
     *
     * IMPORTANT: HAS_NULLS is *preserved* on the parent so the many call
     * sites that use it as a cheap "do I need null logic at all?" gate
     * continue to give correct answers.  The actual null state is read
     * via ray_vec_is_null (sentinel-based), which is unaffected by the
     * index pointer overlay at bytes 0-7. */
    parent->index    = idx;
    /* _idx_pad (bytes 8-15) aliases str_pool on a RAY_STR parent and
     * sym_domain on a RAY_SYM parent — NEVER clear it for either, or
     * we'd null the column's pool/domain.  HAS_LINK uses it too. */
    if (!(parent->attrs & RAY_ATTR_HAS_LINK) &&
        parent->type != RAY_STR && parent->type != RAY_SYM)
        parent->_idx_pad = NULL;
    parent->attrs   |= RAY_ATTR_HAS_INDEX;
    return parent;
}

/* Validate + COW + drop existing index.  Returns the (possibly new) parent
 * pointer and updates *vp.  On error returns a RAY_ERROR; caller must
 * propagate without further modifying *vp. */
static ray_t* prepare_attach_ex(ray_t** vp, const char* what,
                                bool allow_str, bool allow_sym, bool allow_guid) {
    if (!vp || !*vp || RAY_IS_ERR(*vp))
        return ray_error("type", "%s: null/error vector", what);
    ray_t* v = *vp;
    if (!ray_is_vec(v))
        return ray_error("type", "%s: index can only attach to a vector", what);
    if (v->attrs & RAY_ATTR_SLICE)
        return ray_error("type", "%s: cannot index a slice; materialize first", what);
    if (v->attrs & RAY_ATTR_HAS_INDEX) {
        ray_index_drop(&v);
        if (!v) return ray_error("oom", NULL);  /* keep *vp intact */
        if (RAY_IS_ERR(v)) return v;
        *vp = v;
    }
    v = ray_cow(v);
    /* Never hand back NULL: every caller tests only RAY_IS_ERR and then
     * dereferences, so a failed copy must surface as an error. */
    if (!v) return ray_error("oom", NULL);
    if (RAY_IS_ERR(v)) return v;
    *vp = v;
    /* Numeric vectors carry any index kind; STR carries only RAY_IDX_DICT
     * (codes live alongside the descriptors — the column representation is
     * untouched).  allow_str gates that one exception.  RAY_SYM carries
     * RAY_IDX_HASH: id values are numeric ints of adaptive width;
     * allow_sym gates that exception (hash attach only).  RAY_GUID carries
     * RAY_IDX_HASH only, keyed on its bytes like STR; allow_guid gates it. */
    if (numeric_elem_size(v->type) == 0 &&
        !(allow_str && v->type == RAY_STR) &&
        !(allow_sym && v->type == RAY_SYM) &&
        !(allow_guid && v->type == RAY_GUID)) {
        return ray_error("nyi", "%s: only numeric/temporal%s%s%s vectors supported (got type %d)",
                         what, allow_sym ? "/sym" : "", allow_str ? "/str" : "",
                         allow_guid ? "/guid" : "", (int)v->type);
    }
    return v;
}
static ray_t* prepare_attach(ray_t** vp, const char* what) {
    return prepare_attach_ex(vp, what, false, false, false);
}

ray_t* ray_index_attach_zone(ray_t** vp) {
    ray_t* v = prepare_attach(vp, "zone");
    if (RAY_IS_ERR(v)) return v;

    ray_t* idx = ray_index_alloc(RAY_IDX_ZONE, v->type, v->len);
    if (!idx || RAY_IS_ERR(idx)) return idx;

    ray_err_t err = zone_scan(v, ray_index_payload(idx));
    if (err != RAY_OK) {
        ray_release(idx);
        return ray_error(ray_err_code_str(err), "zone scan failed for type %d", (int)v->type);
    }
    return attach_finalize(v, idx);
}

ray_t* ray_index_attach_chunk_zone(ray_t** vp, uint8_t chunk_log2) {
    ray_t* v = prepare_attach(vp, "chunk_zone");
    if (RAY_IS_ERR(v)) return v;

    if (chunk_log2 == 0) chunk_log2 = 16;          /* default 64 K rows / chunk */
    if (chunk_log2 < 8 || chunk_log2 > 22)
        return ray_error("domain", "chunk_zone: chunk_log2 out of range [8, 22]");
    int64_t csz = 1LL << chunk_log2;
    /* No point indexing a column smaller than one chunk — fall back to
     * the column-wide zone (or no index at all) at that size. */
    if (v->len < csz)
        return ray_error("domain", "chunk_zone: column has fewer rows than one chunk");

    uint32_t n_chunks = (uint32_t)((v->len + csz - 1) / csz);

    ray_t* idx = ray_index_alloc(RAY_IDX_CHUNK_ZONE, v->type, v->len);
    if (!idx || RAY_IS_ERR(idx)) return idx;
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.chunk_zone.n_chunks   = n_chunks;
    ix->u.chunk_zone.chunk_log2 = chunk_log2;
    ix->u.chunk_zone.is_f64     = (v->type == RAY_F64 || v->type == RAY_F32) ? 1 : 0;

    int8_t arr_type = ix->u.chunk_zone.is_f64 ? RAY_F64 : RAY_I64;
    ray_t* mins = ray_vec_new(arr_type, (int64_t)n_chunks);
    ray_t* maxs = ray_vec_new(arr_type, (int64_t)n_chunks);
    int64_t nb_len = (int64_t)((n_chunks + 7) / 8);
    ray_t* nbits = ray_vec_new(RAY_U8, nb_len);
    if (!mins || RAY_IS_ERR(mins) || !maxs || RAY_IS_ERR(maxs) ||
        !nbits || RAY_IS_ERR(nbits))
    {
        if (mins && !RAY_IS_ERR(mins)) ray_release(mins);
        if (maxs && !RAY_IS_ERR(maxs)) ray_release(maxs);
        if (nbits && !RAY_IS_ERR(nbits)) ray_release(nbits);
        ray_release(idx);
        return ray_error("oom", "chunk_zone: arrays alloc");
    }
    mins->len  = (int64_t)n_chunks;
    maxs->len  = (int64_t)n_chunks;
    nbits->len = nb_len;
    memset(ray_data(nbits), 0, (size_t)nb_len);
    ix->u.chunk_zone.mins      = mins;
    ix->u.chunk_zone.maxs      = maxs;
    ix->u.chunk_zone.null_bits = nbits;
    if (!ix->u.chunk_zone.is_f64) {
        /* [sum low words | non-null counts | sum high words], one per chunk */
        ray_t* aggs = ray_vec_new(RAY_I64, 3 * (int64_t)n_chunks);
        if (!aggs || RAY_IS_ERR(aggs)) { ray_release(idx); return ray_error("oom", "chunk_zone: aggs alloc"); }
        aggs->len = 3 * (int64_t)n_chunks;
        ix->u.chunk_zone.aggs = aggs;
    }

    ray_err_t err = chunk_zone_scan(v, ix);
    if (err != RAY_OK) {
        ray_release(idx);   /* releases mins/maxs/nbits via release_payload */
        return ray_error(ray_err_code_str(err),
                         "chunk_zone scan failed for type %d", (int)v->type);
    }
    return attach_finalize(v, idx);
}

ray_t* ray_index_chunk_zone_compute(ray_t* v, uint8_t chunk_log2) {
    if (!v || RAY_IS_ERR(v) || !ray_is_vec(v))
        return ray_error("type", "chunk_zone: compute needs a vector");
    if (chunk_log2 == 0) chunk_log2 = 16;
    if (chunk_log2 < 8 || chunk_log2 > 22)
        return ray_error("domain", "chunk_zone: chunk_log2 out of range [8, 22]");
    if (numeric_elem_size(v->type) == 0)
        return ray_error("nyi", "chunk_zone: only numeric vectors supported");
    int64_t csz = 1LL << chunk_log2;
    if (v->len < csz)
        return ray_error("domain", "chunk_zone: column has fewer rows than one chunk");

    uint32_t n_chunks = (uint32_t)((v->len + csz - 1) / csz);
    ray_t* idx = ray_index_alloc(RAY_IDX_CHUNK_ZONE, v->type, v->len);
    if (!idx || RAY_IS_ERR(idx)) return idx;
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.chunk_zone.n_chunks   = n_chunks;
    ix->u.chunk_zone.chunk_log2 = chunk_log2;
    ix->u.chunk_zone.is_f64     = (v->type == RAY_F64 || v->type == RAY_F32) ? 1 : 0;

    int8_t arr_type = ix->u.chunk_zone.is_f64 ? RAY_F64 : RAY_I64;
    ray_t* mins = ray_vec_new(arr_type, (int64_t)n_chunks);
    ray_t* maxs = ray_vec_new(arr_type, (int64_t)n_chunks);
    int64_t nb_len = (int64_t)((n_chunks + 7) / 8);
    ray_t* nbits = ray_vec_new(RAY_U8, nb_len);
    if (!mins || RAY_IS_ERR(mins) || !maxs || RAY_IS_ERR(maxs) ||
        !nbits || RAY_IS_ERR(nbits)) {
        if (mins && !RAY_IS_ERR(mins)) ray_release(mins);
        if (maxs && !RAY_IS_ERR(maxs)) ray_release(maxs);
        if (nbits && !RAY_IS_ERR(nbits)) ray_release(nbits);
        ray_release(idx);
        return ray_error("oom", "chunk_zone: arrays alloc");
    }
    mins->len = (int64_t)n_chunks;
    maxs->len = (int64_t)n_chunks;
    nbits->len = nb_len;
    memset(ray_data(nbits), 0, (size_t)nb_len);
    ix->u.chunk_zone.mins      = mins;
    ix->u.chunk_zone.maxs      = maxs;
    ix->u.chunk_zone.null_bits = nbits;
    if (!ix->u.chunk_zone.is_f64) {
        /* [sum low words | non-null counts | sum high words], one per chunk */
        ray_t* aggs = ray_vec_new(RAY_I64, 3 * (int64_t)n_chunks);
        if (!aggs || RAY_IS_ERR(aggs)) { ray_release(idx); return ray_error("oom", "chunk_zone: aggs alloc"); }
        aggs->len = 3 * (int64_t)n_chunks;
        ix->u.chunk_zone.aggs = aggs;
    }

    ray_err_t err = chunk_zone_scan(v, ix);
    if (err != RAY_OK) {
        ray_release(idx);
        return ray_error(ray_err_code_str(err),
                         "chunk_zone scan failed for type %d", (int)v->type);
    }
    return idx;   /* standalone RAY_INDEX object — caller releases */
}

/* ── Incremental chunk zone ─────────────────────────────────────────────────
 * The stream writers see a column in slices; per chunk the zone needs only
 * running min / max, a null flag and (integers) the exact 128-bit sum and
 * non-null count, so any slice size and any starting row work, and two
 * accumulators over disjoint row ranges merge chunk by chunk.  Arrays are
 * indexed by GLOBAL chunk (row >> 16) so a Parquet task that starts at row
 * 5 M carries a few empty leading chunks and merges by index. */
#define ZONE_ACC_LOG2 16

bool ray_zone_acc_supported(int8_t type) { return numeric_elem_size(type) != 0; }

static ray_err_t zone_acc_grow(ray_zone_acc_t* a, uint32_t want) {
    if (want <= a->n_chunks) return RAY_OK;
    if (want <= a->cap) { a->n_chunks = want; return RAY_OK; }
    uint32_t cap = a->cap ? a->cap : 16;
    while (cap < want) cap *= 2;
    size_t old = a->cap;
#define ZONE_GROW(field, T, init) do {                                        \
        T* p = (T*)ray_realloc_raw(a->field, (size_t)cap * sizeof(T));        \
        if (!p) return RAY_ERR_OOM;                                           \
        for (size_t i = old; i < cap; i++) p[i] = (init);                     \
        a->field = p; } while (0)
    if (a->is_f64) { ZONE_GROW(fmins, double, INFINITY); ZONE_GROW(fmaxs, double, -INFINITY); }
    else {
        ZONE_GROW(mins, int64_t, INT64_MAX); ZONE_GROW(maxs, int64_t, INT64_MIN);
        ZONE_GROW(sum_lo, uint64_t, 0); ZONE_GROW(sum_hi, int64_t, 0); ZONE_GROW(nn, int64_t, 0);
    }
    ZONE_GROW(nulls, uint8_t, 0);
#undef ZONE_GROW
    a->cap = cap;
    a->n_chunks = want;
    return RAY_OK;
}

ray_err_t ray_zone_acc_init(ray_zone_acc_t* a, int8_t type, int64_t start_row) {
    memset(a, 0, sizeof(*a));
    a->esz = numeric_elem_size(type);
    if (a->esz == 0 || start_row < 0) return RAY_ERR_TYPE;
    a->type = type;
    a->is_f64 = (type == RAY_F64 || type == RAY_F32);
    a->next_row = start_row;
    return RAY_OK;
}

void ray_zone_acc_free(ray_zone_acc_t* a) {
    ray_free_raw(a->mins); ray_free_raw(a->maxs); ray_free_raw(a->fmins); ray_free_raw(a->fmaxs);
    ray_free_raw(a->nulls); ray_free_raw(a->sum_lo); ray_free_raw(a->sum_hi); ray_free_raw(a->nn);
    memset(a, 0, sizeof(*a));
}

ray_err_t ray_zone_acc_add(ray_zone_acc_t* a, ray_t* v) {
    if (!a->type || !v || RAY_IS_ERR(v) || v->type != a->type) return RAY_ERR_TYPE;
    int64_t n = v->len;
    if (n <= 0) return RAY_OK;
    int64_t csz = 1LL << ZONE_ACC_LOG2;
    int64_t last = a->next_row + n - 1;
    ray_err_t err = zone_acc_grow(a, (uint32_t)(last >> ZONE_ACC_LOG2) + 1);
    if (err != RAY_OK) return err;
    const uint8_t* base = (const uint8_t*)ray_data(v);
    int64_t i = 0;
    while (i < n) {
        if (RAY_UNLIKELY(ray_interrupted())) return RAY_ERR_CANCEL;
        int64_t row = a->next_row + i;
        uint32_t g = (uint32_t)(row >> ZONE_ACC_LOG2);
        int64_t e = ((int64_t)g + 1) * csz - a->next_row; if (e > n) e = n;
        bool any_null = false;
        if (a->is_f64) {
            double mn = a->fmins[g], mx = a->fmaxs[g];
            for (; i < e; i++) {
                double val;
                if (a->esz == 4) { float t; memcpy(&t, base + i * 4, 4); val = (double)t; }
                else memcpy(&val, base + i * 8, 8);
                if (isnan(val)) { any_null = true; continue; }
                if (val < mn) mn = val;
                if (val > mx) mx = val;
            }
            a->fmins[g] = mn; a->fmaxs[g] = mx;
        } else {
            int64_t mn = a->mins[g], mx = a->maxs[g], nn = a->nn[g], hi = a->sum_hi[g];
            uint64_t lo = a->sum_lo[g];
            for (; i < e; i++) {
                /* Null = the type's sentinel VALUE, whatever the slice header
                 * says (col.c #495: the persisted bit derives from the payload). */
                int64_t val = 0;
                bool is_null = false;
                switch (a->esz) {
                case 1: val = (int64_t)base[i]; break;
                case 2: { int16_t t; memcpy(&t, base + i * 2, 2); val = t; is_null = (t == NULL_I16); break; }
                case 4: { int32_t t; memcpy(&t, base + i * 4, 4); val = t; is_null = (t == NULL_I32); break; }
                default: { int64_t t; memcpy(&t, base + i * 8, 8); val = t; is_null = (t == NULL_I64); break; }
                }
                if (is_null) { any_null = true; continue; }
                if (val < mn) mn = val;
                if (val > mx) mx = val;
                ray_i128_add(&hi, &lo, val);
                nn++;
            }
            a->mins[g] = mn; a->maxs[g] = mx; a->nn[g] = nn; a->sum_hi[g] = hi; a->sum_lo[g] = lo;
        }
        if (any_null) { a->nulls[g] = 1; a->saw_null = true; }
    }
    a->next_row += n;
    return RAY_OK;
}

ray_err_t ray_zone_acc_merge(ray_zone_acc_t* dst, const ray_zone_acc_t* src) {
    if (!dst->type || dst->type != src->type) return RAY_ERR_TYPE;
    ray_err_t err = zone_acc_grow(dst, src->n_chunks);
    if (err != RAY_OK) return err;
    for (uint32_t g = 0; g < src->n_chunks; g++) {
        if (dst->is_f64) {
            if (src->fmins[g] < dst->fmins[g]) dst->fmins[g] = src->fmins[g];
            if (src->fmaxs[g] > dst->fmaxs[g]) dst->fmaxs[g] = src->fmaxs[g];
        } else {
            if (src->mins[g] < dst->mins[g]) dst->mins[g] = src->mins[g];
            if (src->maxs[g] > dst->maxs[g]) dst->maxs[g] = src->maxs[g];
            dst->nn[g] += src->nn[g];
            ray_i128_add128(&dst->sum_hi[g], &dst->sum_lo[g], src->sum_hi[g], src->sum_lo[g]);
        }
        dst->nulls[g] |= src->nulls[g];
    }
    if (src->saw_null) dst->saw_null = true;
    if (src->next_row > dst->next_row) dst->next_row = src->next_row;
    return RAY_OK;
}

ray_t* ray_zone_acc_finish(ray_zone_acc_t* a, int64_t len) {
    int64_t csz = 1LL << ZONE_ACC_LOG2;
    if (!a->type || len < csz) { ray_zone_acc_free(a); return NULL; }
    uint32_t n_chunks = (uint32_t)((len + csz - 1) / csz);
    ray_err_t err = zone_acc_grow(a, n_chunks);   /* chunks never touched stay empty */
    if (err != RAY_OK) { ray_zone_acc_free(a); return ray_error("oom", "chunk_zone: arrays alloc"); }
    ray_t* idx = ray_index_alloc(RAY_IDX_CHUNK_ZONE, a->type, len);
    if (!idx || RAY_IS_ERR(idx)) { ray_zone_acc_free(a); return idx; }
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.chunk_zone.n_chunks = n_chunks;
    ix->u.chunk_zone.chunk_log2 = ZONE_ACC_LOG2;
    ix->u.chunk_zone.is_f64 = a->is_f64;
    int8_t arr_type = a->is_f64 ? RAY_F64 : RAY_I64;
    ray_t* mins = ray_vec_new(arr_type, n_chunks);
    ray_t* maxs = ray_vec_new(arr_type, n_chunks);
    int64_t nb_len = (n_chunks + 7) / 8;
    ray_t* nbits = ray_vec_new(RAY_U8, nb_len);
    ray_t* aggs = a->is_f64 ? NULL : ray_vec_new(RAY_I64, 3 * (int64_t)n_chunks);
    if (!mins || RAY_IS_ERR(mins) || !maxs || RAY_IS_ERR(maxs) || !nbits || RAY_IS_ERR(nbits) ||
        (!a->is_f64 && (!aggs || RAY_IS_ERR(aggs)))) {
        if (mins && !RAY_IS_ERR(mins)) ray_release(mins);
        if (maxs && !RAY_IS_ERR(maxs)) ray_release(maxs);
        if (nbits && !RAY_IS_ERR(nbits)) ray_release(nbits);
        if (aggs && !RAY_IS_ERR(aggs)) ray_release(aggs);
        ray_release(idx); ray_zone_acc_free(a);
        return ray_error("oom", "chunk_zone: arrays alloc");
    }
    mins->len = n_chunks; maxs->len = n_chunks; nbits->len = nb_len;
    memset(ray_data(nbits), 0, (size_t)nb_len);
    if (a->is_f64) {
        memcpy(ray_data(mins), a->fmins, (size_t)n_chunks * 8);
        memcpy(ray_data(maxs), a->fmaxs, (size_t)n_chunks * 8);
    } else {
        memcpy(ray_data(mins), a->mins, (size_t)n_chunks * 8);
        memcpy(ray_data(maxs), a->maxs, (size_t)n_chunks * 8);
        aggs->len = 3 * (int64_t)n_chunks;
        int64_t* ag = (int64_t*)ray_data(aggs);
        for (uint32_t g = 0; g < n_chunks; g++) {
            ag[g] = (int64_t)a->sum_lo[g];
            ag[n_chunks + g] = a->nn[g];
            ag[2 * (int64_t)n_chunks + g] = a->sum_hi[g];
        }
    }
    uint8_t* nb = (uint8_t*)ray_data(nbits);
    for (uint32_t g = 0; g < n_chunks; g++) if (a->nulls[g]) nb[g >> 3] |= (uint8_t)(1u << (g & 7));
    ix->u.chunk_zone.mins = mins; ix->u.chunk_zone.maxs = maxs;
    ix->u.chunk_zone.null_bits = nbits; ix->u.chunk_zone.aggs = aggs;
    ray_zone_acc_free(a);
    return idx;
}

/* ── RAY_IDX_DICT: per-column string dictionary (codes + first-occ rows) ──
 * Deduplicates `v`'s strings into dense int32 codes; first_occ[c] is the row of
 * code c's first occurrence (so code -> string resolves through `v` itself).
 * Standalone RAY_INDEX object (caller releases / attaches).  STR only. */
ray_t* ray_index_dict_compute(ray_t* v) {
    if (!v || RAY_IS_ERR(v) || !ray_is_vec(v))
        return ray_error("type", "dict: compute needs a vector");
    if (v->type != RAY_STR)
        return ray_error("nyi", "dict: only RAY_STR vectors supported");
    int64_t n = v->len;
    if (n <= 0 || n > INT32_MAX)
        return ray_error("domain", "dict: row count out of int32 code range");

    ray_t* owner = (v->attrs & RAY_ATTR_SLICE) ? v->slice_parent : v;
    const ray_str_t* desc = (const ray_str_t*)ray_data(v);
    const char* pool = (owner && owner->str_pool && !RAY_IS_ERR(owner->str_pool))
                       ? (const char*)ray_data(owner->str_pool) : NULL;

    ray_t* codes = ray_vec_new(RAY_I32, n);
    if (!codes || RAY_IS_ERR(codes)) return codes ? codes : ray_error("oom", NULL);
    codes->len = n;
    int32_t* cd = (int32_t*)ray_data(codes);

    uint64_t cap = 32; while (cap < (uint64_t)n * 2) cap <<= 1;
    uint64_t mask = cap - 1;
    int32_t* slot = (int32_t*)ray_calloc_raw((size_t)((size_t)cap) * (sizeof(int32_t)));   /* code+1 */
    int32_t* focc = (int32_t*)ray_alloc_raw((size_t)n * sizeof(int32_t));    /* first-occ row */
    if (!slot || !focc) { ray_free_raw(slot); ray_free_raw(focc); ray_release(codes); return ray_error("oom", NULL); }

    int64_t ndist = 0;
    for (int64_t i = 0; i < n; i++) {
        const ray_str_t* d = &desc[i];
        uint64_t s = ray_str_t_hash(d, pool) & mask;
        for (;;) {
            int32_t cp1 = slot[s];
            if (cp1 == 0) {
                int32_t code = (int32_t)ndist++;
                focc[code] = (int32_t)i; slot[s] = code + 1; cd[i] = code; break;
            }
            int32_t code = cp1 - 1;
            if (ray_str_t_eq(&desc[focc[code]], pool, d, pool)) { cd[i] = code; break; }
            s = (s + 1) & mask;
        }
    }
    ray_free_raw(slot);

    ray_t* first_occ = ray_vec_new(RAY_I32, ndist > 0 ? ndist : 1);
    if (!first_occ || RAY_IS_ERR(first_occ)) { ray_free_raw(focc); ray_release(codes); return ray_error("oom", NULL); }
    first_occ->len = ndist;
    memcpy(ray_data(first_occ), focc, (size_t)ndist * sizeof(int32_t));
    ray_free_raw(focc);

    ray_t* idx = ray_index_alloc(RAY_IDX_DICT, v->type, n);
    if (!idx || RAY_IS_ERR(idx)) { ray_release(codes); ray_release(first_occ); return idx; }
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.dict.codes      = codes;
    ix->u.dict.first_occ  = first_occ;
    ix->u.dict.n_distinct = ndist;
    return idx;
}

/* Attach an already-built standalone RAY_INDEX object to a column.  Takes
 * ownership of idx on success.  Zero-copy on a fresh rc=1 column. */
ray_t* ray_index_attach_built(ray_t** vp, ray_t* idx) {
    if (!idx || RAY_IS_ERR(idx) || idx->type != RAY_INDEX)
        return ray_error("type", "attach_built: not an index object");
    ray_index_t* ix = ray_index_payload(idx);
    bool is_dict = ix->kind == RAY_IDX_DICT;
    bool is_hash = ix->kind == RAY_IDX_HASH;
    bool is_part = ix->kind == RAY_IDX_PART;
    bool is_marker = ix->kind == RAY_IDX_NONE && (ix->markers & RAY_MARK_UNIQUE);
    /* STR carries the dict and (since the vector-needle find work) the hash;
     * SYM carries the hash and the part; GUID the hash.  rc=1 → ray_cow no-op. */
    ray_t* v = prepare_attach_ex(vp, "index", is_dict || is_hash || is_marker,
                                 is_hash || is_part || is_marker, is_hash);
    if (RAY_IS_ERR(v)) return v;
    return attach_finalize(v, idx);
}

ray_t* ray_index_new_root(ray_idx_kind_t kind, int8_t parent_type, int64_t parent_len) {
    return ray_index_alloc(kind, parent_type, parent_len);
}

/* The one admission predicate for a heap-built root (generation-2
 * materialization, the validator and the writer share the matrix). */
ray_t* ray_index_attach_persisted(ray_t** vp, ray_t* root) {
    if (!root || RAY_IS_ERR(root) || root->type != RAY_INDEX) {
        if (root && !RAY_IS_ERR(root)) ray_release(root);
        return ray_error("type", "attach_persisted: not an index object");
    }
    ray_index_t* ix = ray_index_payload(root);
    ray_t* v = vp ? *vp : NULL;
    if (!v || RAY_IS_ERR(v) || !ray_is_vec(v) ||
        (v->attrs & (RAY_ATTR_SLICE | RAY_ATTR_HAS_INDEX))) {
        ray_release(root);
        return ray_error("type", "attach_persisted: needs a fresh plain vector");
    }
    if (!ray_index_kind_admits((ray_idx_kind_t)ix->kind, v->type) ||
        ix->parent_type != v->type || ix->built_for_len != v->len) {
        int k = ix->kind;
        ray_release(root);
        return ray_error("corrupt", "index kind %d is not admitted on type %s", k, ray_type_name(v->type));
    }
    v = ray_cow(v);
    if (!v || RAY_IS_ERR(v)) { ray_release(root); return v ? v : ray_error("oom", NULL); }
    *vp = v;
    return attach_finalize(v, root);
}

static bool idx_numeric_parent(int8_t t) {
    return t == RAY_BOOL || t == RAY_U8 || t == RAY_I16 || t == RAY_I32 || t == RAY_I64 ||
           t == RAY_F32 || t == RAY_F64 || t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP ||
           t == RAY_TIMESPAN;
}

bool ray_index_kind_admits(ray_idx_kind_t kind, int8_t t) {
    if (idx_numeric_parent(t))
        return kind == RAY_IDX_NONE || kind == RAY_IDX_HASH || kind == RAY_IDX_SORT ||
               kind == RAY_IDX_BLOOM || kind == RAY_IDX_PART || kind == RAY_IDX_ZONE ||
               kind == RAY_IDX_CHUNK_ZONE;
    if (t == RAY_SYM) return kind == RAY_IDX_NONE || kind == RAY_IDX_HASH || kind == RAY_IDX_PART;
    if (t == RAY_STR) return kind == RAY_IDX_NONE || kind == RAY_IDX_HASH || kind == RAY_IDX_DICT;
    if (t == RAY_GUID) return kind == RAY_IDX_HASH;
    return false;
}

ray_t* ray_index_attach_dict(ray_t** vp) {
    ray_t* v = prepare_attach_ex(vp, "dict", true, false, false);
    if (RAY_IS_ERR(v)) return v;
    ray_t* idx = ray_index_dict_compute(v);
    if (!idx || RAY_IS_ERR(idx)) return idx ? idx : ray_error("oom", NULL);
    return attach_finalize(v, idx);
}

/* ── Incremental STR dictionary ─────────────────────────────────────────────
 * Codes are assigned in first-occurrence order, exactly as
 * ray_index_dict_compute assigns them over the whole column, so the result
 * is the same index.  Distinct strings are copied once into a private pool;
 * the column itself is on disk by then.  There is no cardinality cap: the
 * accumulator holds 4 B/row of codes plus one copy of each distinct string,
 * less than the whole-column ray_index_dict_compute (codes + slots +
 * first_occ), and a high-cardinality dictionary still serves distinct.
 * A spilling one (ray_dict_acc_spill, the stream writer's) writes the codes
 * to a file a window at a time, so only the distinct strings stay. */
ray_err_t ray_dict_acc_init(ray_dict_acc_t* a) {
    memset(a, 0, sizeof(*a));
    a->mask = 1023;
    a->slot = (uint32_t*)ray_calloc_raw((size_t)(a->mask + 1) * sizeof(uint32_t));
    return a->slot ? RAY_OK : RAY_ERR_OOM;
}

void ray_dict_acc_free(ray_dict_acc_t* a) {
    ray_free_raw(a->codes); ray_free_raw(a->first_occ); ray_free_raw(a->offs);
    ray_free_raw(a->lens); ray_free_raw(a->pool); ray_free_raw(a->slot);
    if (a->spill_map) ray_vm_unmap_file(a->spill_map, a->spill_map_sz);
    if (a->spill) fclose(a->spill);
    if (a->spill_path) { remove(a->spill_path); ray_free_raw(a->spill_path); }
    bool dead = a->dead;
    memset(a, 0, sizeof(*a));
    a->dead = dead;
}

static ray_err_t dict_acc_rehash(ray_dict_acc_t* a) {
    uint64_t ncap = (a->mask + 1) * 2;
    uint32_t* ns = (uint32_t*)ray_calloc_raw((size_t)ncap * sizeof(uint32_t));
    if (!ns) return RAY_ERR_OOM;
    for (int64_t c = 0; c < a->n_distinct; c++) {
        uint64_t s = ray_hash_bytes(a->lens[c] ? a->pool + a->offs[c] : "", a->lens[c]) & (ncap - 1);
        while (ns[s]) s = (s + 1) & (ncap - 1);
        ns[s] = (uint32_t)c + 1;
    }
    ray_free_raw(a->slot); a->slot = ns; a->mask = ncap - 1;
    return RAY_OK;
}

ray_err_t ray_dict_acc_spill(ray_dict_acc_t* a, const char* path) {
    if (a->n_rows || a->spill || a->dead || !path) return RAY_ERR_DOMAIN;
    size_t n = strlen(path);
    a->spill_path = (char*)ray_alloc_raw(n + 1);
    if (!a->spill_path) return RAY_ERR_OOM;
    memcpy(a->spill_path, path, n + 1);
    a->spill = fopen(path, "w+b");
    if (!a->spill) { ray_free_raw(a->spill_path); a->spill_path = NULL; return RAY_ERR_IO; }
    return RAY_OK;
}

/* Spilling: the window's codes to the file, the window emptied. */
static ray_err_t dict_acc_spill_flush(ray_dict_acc_t* a) {
    int64_t k = a->n_rows - a->spill_base;
    if (!a->spill || k <= 0) return RAY_OK;
    if (fwrite(a->codes, sizeof(int32_t), (size_t)k, a->spill) != (size_t)k) return RAY_ERR_IO;
    a->spill_base = a->n_rows;
    return RAY_OK;
}

/* Rows the next window of an add takes: all `left` of them, or what fits
 * in the spill window. */
static int64_t dict_acc_window(const ray_dict_acc_t* a, int64_t left) {
    return a->spill && left > RAY_DICT_SPILL_ROWS ? RAY_DICT_SPILL_ROWS : left;
}

const int32_t* ray_dict_acc_codes(ray_dict_acc_t* a) {
    static const int32_t none[1] = {0};
    if (!a->spill) return a->codes ? a->codes : none;
    if (a->spill_map) return (const int32_t*)a->spill_map;
    if (dict_acc_spill_flush(a) != RAY_OK || fflush(a->spill) != 0) return NULL;
    if (a->n_rows == 0) return none;
    size_t sz = 0;
    void* m = ray_vm_map_file(a->spill_path, &sz);
    if (!m) return NULL;
    if (sz != (size_t)a->n_rows * sizeof(int32_t)) { ray_vm_unmap_file(m, sz); return NULL; }
    a->spill_map = m; a->spill_map_sz = sz;
    return (const int32_t*)m;
}

/* Codes capacity for n more rows (the growth rule of ray_dict_acc_add). */
static ray_err_t dict_acc_reserve(ray_dict_acc_t* a, int64_t n) {
    if (a->n_rows - a->spill_base + n > a->cap_rows) {
        int64_t cap = a->cap_rows ? a->cap_rows : 65536;
        while (cap < a->n_rows - a->spill_base + n) cap *= 2;
        int32_t* p = (int32_t*)ray_realloc_raw(a->codes, (size_t)cap * sizeof(int32_t));
        if (!p) return RAY_ERR_OOM;
        a->codes = p; a->cap_rows = cap;
    }
    return RAY_OK;
}

/* One row of the accumulator: the code of (p, len), appended on first
 * sight.  `row` is the column row (first_occ).  RAY_OK, or OOM. */
static inline ray_err_t dict_acc_put(ray_dict_acc_t* a, const char* p, size_t len, int64_t row) {
    uint64_t h = ray_hash_bytes(p, len);
    uint64_t s = h & a->mask;
    int32_t code = -1;
    for (;;) {
        uint32_t cp1 = a->slot[s];
        if (cp1 == 0) break;
        int32_t c = (int32_t)cp1 - 1;
        if (a->lens[c] == len && (len == 0 || memcmp(a->pool + a->offs[c], p, len) == 0)) { code = c; break; }
        s = (s + 1) & a->mask;
    }
    if (code < 0) {
        if (a->n_distinct == a->cap_distinct) {
            int64_t cap = a->cap_distinct ? a->cap_distinct * 2 : 1024;
            int32_t* f = (int32_t*)ray_realloc_raw(a->first_occ, (size_t)cap * sizeof(int32_t));
            uint64_t* o = f ? (uint64_t*)ray_realloc_raw(a->offs, (size_t)cap * sizeof(uint64_t)) : NULL;
            uint32_t* l = o ? (uint32_t*)ray_realloc_raw(a->lens, (size_t)cap * sizeof(uint32_t)) : NULL;
            if (f) a->first_occ = f;
            if (o) a->offs = o;
            if (l) a->lens = l;
            if (!f || !o || !l) return RAY_ERR_OOM;   /* grown parts stay owned by a */
            a->cap_distinct = cap;
        }
        if (len > 0) {
            if (a->pool_len + len > a->pool_cap) {
                uint64_t cap = a->pool_cap ? a->pool_cap * 2 : 65536;
                while (cap < a->pool_len + len) cap *= 2;
                char* np = (char*)ray_realloc_raw(a->pool, (size_t)cap);
                if (!np) return RAY_ERR_OOM;
                a->pool = np; a->pool_cap = cap;
            }
            memcpy(a->pool + a->pool_len, p, len);
        }
        code = (int32_t)a->n_distinct++;
        a->offs[code] = a->pool_len; a->lens[code] = (uint32_t)len;
        a->pool_len += len;
        a->first_occ[code] = (int32_t)row;
        a->slot[s] = (uint32_t)code + 1;
        if ((uint64_t)a->n_distinct * 2 > a->mask + 1) {
            ray_err_t err = dict_acc_rehash(a);
            if (err != RAY_OK) return err;
        }
    }
    a->codes[row - a->spill_base] = code;
    return RAY_OK;
}

ray_err_t ray_dict_acc_add(ray_dict_acc_t* a, ray_t* v) {
    if (a->dead) return RAY_OK;
    if (!v || RAY_IS_ERR(v) || v->type != RAY_STR) return RAY_ERR_TYPE;
    int64_t n = v->len;
    if (n <= 0) return RAY_OK;
    if (a->n_rows + n > INT32_MAX) { a->dead = true; ray_dict_acc_free(a); return RAY_OK; }
    for (int64_t off = 0; off < n; ) {
        int64_t k = dict_acc_window(a, n - off);
        ray_err_t e = dict_acc_reserve(a, k);
        if (e != RAY_OK) return e;
        for (int64_t i = 0; i < k; i++) {
            if (RAY_UNLIKELY((i & 4095) == 0 && ray_interrupted())) return RAY_ERR_CANCEL;
            size_t len; const char* p = ray_str_vec_get(v, off + i, &len);
            if ((e = dict_acc_put(a, p, len, a->n_rows + i)) != RAY_OK) return e;
        }
        a->n_rows += k;
        off += k;
        if ((e = dict_acc_spill_flush(a)) != RAY_OK) return e;
    }
    return RAY_OK;
}

ray_err_t ray_dict_acc_add_raw(ray_dict_acc_t* a, const ray_str_t* d, const char* pool, int64_t n) {
    if (a->dead) return RAY_OK;
    if (n <= 0) return RAY_OK;
    if (a->n_rows + n > INT32_MAX) { a->dead = true; ray_dict_acc_free(a); return RAY_OK; }
    for (int64_t off = 0; off < n; ) {
        int64_t k = dict_acc_window(a, n - off);
        ray_err_t e = dict_acc_reserve(a, k);
        if (e != RAY_OK) return e;
        for (int64_t i = 0; i < k; i++) {
            if (RAY_UNLIKELY((i & 4095) == 0 && ray_interrupted())) return RAY_ERR_CANCEL;
            const uint32_t len = d[off + i].len;
            const char* p = len ? ray_str_t_ptr(&d[off + i], pool) : "";
            if ((e = dict_acc_put(a, p, len, a->n_rows + i)) != RAY_OK) return e;
        }
        a->n_rows += k;
        off += k;
        if ((e = dict_acc_spill_flush(a)) != RAY_OK) return e;
    }
    return RAY_OK;
}

ray_t* ray_dict_acc_finish(ray_dict_acc_t* a, int64_t len) {
    if (a->dead || len < RAY_DICT_MIN_ROWS || a->n_rows != len) { ray_dict_acc_free(a); return NULL; }
    ray_t* codes = ray_vec_new(RAY_I32, len);
    ray_t* first_occ = ray_vec_new(RAY_I32, a->n_distinct > 0 ? a->n_distinct : 1);
    ray_t* idx = ray_index_alloc(RAY_IDX_DICT, RAY_STR, len);
    if (!codes || RAY_IS_ERR(codes) || !first_occ || RAY_IS_ERR(first_occ) || !idx || RAY_IS_ERR(idx)) {
        if (codes && !RAY_IS_ERR(codes)) ray_release(codes);
        if (first_occ && !RAY_IS_ERR(first_occ)) ray_release(first_occ);
        if (idx && !RAY_IS_ERR(idx)) ray_release(idx);
        ray_dict_acc_free(a);
        return ray_error("oom", NULL);
    }
    const int32_t* cs = ray_dict_acc_codes(a);
    if (!cs) {
        ray_release(codes); ray_release(first_occ); ray_release(idx);
        ray_dict_acc_free(a);
        return ray_error("io", "dict index: the accumulator holds no codes");
    }
    codes->len = len; memcpy(ray_data(codes), cs, (size_t)len * 4);
    first_occ->len = a->n_distinct; memcpy(ray_data(first_occ), a->first_occ, (size_t)a->n_distinct * 4);
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.dict.codes = codes; ix->u.dict.first_occ = first_occ; ix->u.dict.n_distinct = a->n_distinct;
    ray_dict_acc_free(a);
    return idx;
}

/* ── Inline on-disk index region (zero-copy mmap) ───────────────────────────
 * An attached index is persisted at the (32-aligned) tail of its column file as
 * a run of contiguous 32-byte-aligned ray_t blocks:
 *   [RAY_INDEX block: 32B hdr + ray_index_t payload][child vec block]…
 * The ray_index_t's child-pointer fields hold REGION-RELATIVE byte offsets on
 * disk; ray_index_inline_map patches them to absolute pointers in place after
 * mmap (one COW'd header page) and flags the index RAY_MARK_MMAP so the parent
 * column frees the whole region with one munmap and never frees children by
 * pointer.  All blocks are 32-aligned so each is a directly-usable ray_t. */
#define IDX_ALIGN32(n) (((n) + 31) & ~(int64_t)31)
#define IDX_HEAD_BYTES IDX_ALIGN32(32 + (int64_t)sizeof(ray_index_t))   /* the RAY_INDEX block */

/* Addresses of this kind's child ray_t* fields (so write/map read+patch them
 * uniformly).  Returns count 0..4. */
static int idx_child_slots(ray_index_t* ix, ray_t** slots[4]) {
    int n = 0;
    switch (ix->kind) {
    /* RAY_IDX_UKEY is runtime-only and lives on a table, which is never
     * written as a column, so it has nothing to persist.  Named rather
     * than left to the default so the omission reads as deliberate. */
    case RAY_IDX_UKEY: break;
    case RAY_IDX_HASH:
        slots[n++] = &ix->u.hash.table; slots[n++] = &ix->u.hash.gkeys;
        slots[n++] = &ix->u.hash.offs;  slots[n++] = &ix->u.hash.rows;  break;
    case RAY_IDX_SORT:
        slots[n++] = &ix->u.sort.perm; break;
    case RAY_IDX_BLOOM:
        slots[n++] = &ix->u.bloom.bits; break;
    case RAY_IDX_CHUNK_ZONE:
        slots[n++] = &ix->u.chunk_zone.mins;
        slots[n++] = &ix->u.chunk_zone.maxs;
        slots[n++] = &ix->u.chunk_zone.null_bits;
        /* 4th slot added after the first on-disk generation: older regions
         * hold zero there (the payload is zeroed at alloc), which maps to
         * NULL — no aggregates, nothing else changes. */
        slots[n++] = &ix->u.chunk_zone.aggs; break;
    case RAY_IDX_PART:
        slots[n++] = &ix->u.part.keys; slots[n++] = &ix->u.part.starts;
        slots[n++] = &ix->u.part.lens; break;
    case RAY_IDX_DICT:
        slots[n++] = &ix->u.dict.codes; slots[n++] = &ix->u.dict.first_occ; break;
    default: break;  /* RAY_IDX_ZONE: scalars only, no child vecs */
    }
    return n;
}

static int64_t idx_blk_bytes(const ray_t* v) {
    return IDX_ALIGN32(32 + (int64_t)v->len * ray_elem_size(v->type));
}

/* Total byte size of the inline region for `ix` (32-aligned blocks). */
int64_t ray_index_inline_size(const ray_index_t* ix) {
    int64_t total = IDX_ALIGN32(32 + (int64_t)sizeof(ray_index_t));  /* RAY_INDEX block */
    ray_t** slots[4];
    int nch = idx_child_slots((ray_index_t*)ix, slots);
    for (int i = 0; i < nch; i++) {
        ray_t* c = *slots[i];
        if (c && !RAY_IS_ERR(c)) total += idx_blk_bytes(c);
    }
    return total;
}

/* The same blocks for a DICT: the head, the I32 codes, the I32
 * first-occurrence rows (ray_index_dict_compute, ray_dict_acc_finish). */
int64_t ray_index_dict_inline_size(int64_t len, int64_t n_distinct) {
    return IDX_HEAD_BYTES + IDX_ALIGN32(32 + len * 4) + IDX_ALIGN32(32 + n_distinct * 4);
}

/* Persisted-index layout generation, carried in the RAY_INDEX block's
 * on-disk-free `order` byte (mirrors the column-header scheme in col.h).
 * The index region is a rebuildable ACCELERATOR: a mismatched generation is
 * simply ignored (column loads unindexed) rather than mis-decoded.
 * Generation 1 = the CSR grouped hash layout (table/gkeys/offs/rows);
 * generation-0 regions carried the retired chain layout. */
#define RAY_IDX_FORMAT_MAJOR ((uint8_t)1)
/* Generation 2: the same layout with the hash `table`, `offs` and `rows`
 * stored narrow (see hx_get).  Written only for indexes that carry a narrow
 * array, so a binary that knows generation 1 alone loads such a column
 * unindexed instead of misreading it; generation-1 regions read as before. */
#define RAY_IDX_FORMAT_NARROW ((uint8_t)2)
/* Generation 3: a hash table whose home slots are the top hash bits
 * (RAY_MARK_HASH_HIGH, groups in hash order); arrays narrow or I64 as in
 * generation 2.  Older binaries load such a column unindexed. */
#define RAY_IDX_FORMAT_HASH_HIGH ((uint8_t)3)

/* Hash index arrays whose values are group ids, positions or row ids
 * (`table`, `offs`, `rows`) fit 32 bits on any column below 2^32 rows; they
 * are stored as unsigned 32-bit values in an I32 vector when they do,
 * halving them.  Indexes built before, or too large, keep I64.  Read either
 * with hx_get; hand row-id slices out as ray_idx_rows_t (hx_rows). */
static inline int64_t hx_get(const ray_t* v, int64_t i) {
    const void* d = ray_data((ray_t*)v);
    return v->type == RAY_I32 ? (int64_t)((const uint32_t*)d)[i]
                              : ((const int64_t*)d)[i];
}
static inline void hx_set(ray_t* v, int64_t i, int64_t x) {
    void* d = ray_data(v);
    if (v->type == RAY_I32) ((uint32_t*)d)[i] = (uint32_t)x;
    else                    ((int64_t*)d)[i] = x;
}
static inline ray_idx_rows_t hx_rows(const ray_t* rows, int64_t off) {
    bool nw = rows->type == RAY_I32;
    const uint8_t* d = (const uint8_t*)ray_data((ray_t*)rows);
    return (ray_idx_rows_t){ d + off * (nw ? 4 : 8), nw };
}
/* Copy `n` row ids from position `off` as int64. */
static void hx_copy_rows(int64_t* dst, const ray_t* rows, int64_t off, int64_t n) {
    if (rows->type != RAY_I32) {
        memcpy(dst, (const int64_t*)ray_data((ray_t*)rows) + off, (size_t)n * sizeof(int64_t));
        return;
    }
    const uint32_t* src = (const uint32_t*)ray_data((ray_t*)rows) + off;
    for (int64_t i = 0; i < n; i++) dst[i] = (int64_t)src[i];
}
/* Home slot of mixed hash `h` in a table of `mask + 1` slots: its top bits
 * when the table is RAY_MARK_HASH_HIGH, else its low bits. */
static inline uint64_t hx_home_m(uint8_t markers, uint64_t mask, uint64_t h) {
    return (markers & RAY_MARK_HASH_HIGH) ? h >> __builtin_clzll(mask) : h & mask;
}
static inline uint64_t hx_home(const ray_index_t* ix, uint64_t h) {
    return hx_home_m(ix->markers, ix->u.hash.mask, h);
}
static inline bool hx_narrow_ok(const ray_t* v) {
    return v && !RAY_IS_ERR(v) && (v->type == RAY_I64 || v->type == RAY_I32);
}
typedef struct { const int64_t* src; uint32_t* dst; } hx_narrow_ctx_t;
static void hx_narrow_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    hx_narrow_ctx_t* c = (hx_narrow_ctx_t*)raw;
    for (int64_t i = start; i < end; i++) c->dst[i] = (uint32_t)c->src[i];
}
/* The narrow copy of an I64 array whose values all lie in [0, bound]
 * (bound below 2^32, known to the caller), consuming `v`; `v` itself when it
 * cannot be narrowed or the copy cannot be allocated. */
static ray_t* hx_narrow(ray_t* v, int64_t bound) {
    if (!v || RAY_IS_ERR(v) || v->type != RAY_I64 || bound < 0 || bound > (int64_t)UINT32_MAX) return v;
    ray_t* n = ray_vec_new(RAY_I32, v->len > 0 ? v->len : 1);
    if (!n || RAY_IS_ERR(n)) { if (n) ray_error_free(n); return v; }
    n->len = v->len;
    hx_narrow_ctx_t c = { (const int64_t*)ray_data(v), (uint32_t*)ray_data(n) };
    ray_pool_t* pool = ray_pool_get();
    if (ray_pool_par_dispatch_ok(pool, v->len, RAY_PARALLEL_THRESHOLD)) {
        ray_pool_dispatch(pool, hx_narrow_fn, &c, v->len);
        /* An interrupt makes the dispatch skip its tasks, leaving the copy
         * unfilled: keep the wide array. */
        if (atomic_load_explicit(&pool->cancelled, memory_order_acquire)) {
            ray_release(n);
            return v;
        }
    } else {
        hx_narrow_fn(&c, 0, 0, v->len);
    }
    ray_release(v);
    return n;
}
/* Narrow a freshly built hash payload in place. */
static void hx_narrow_payload(ray_index_t* ix) {
    ix->u.hash.table = hx_narrow(ix->u.hash.table, ix->u.hash.n_groups);
    ix->u.hash.offs  = hx_narrow(ix->u.hash.offs,  ix->u.hash.n_keys);
    ix->u.hash.rows  = hx_narrow(ix->u.hash.rows,  ix->built_for_len);
}

/* ---- Hash index delta (#595) -----------------------------------------------
 *
 * Rows an append adds under a key the CSR already holds are entered here
 * instead of in the CSR (which would re-lay every later key's slice).  One
 * RAY_I64 block, hung off the RAY_INDEX block's header (ray_index_delta_slot,
 * RAY_MARK_HASH_DELTA):
 *
 *   w[0] n        entries
 *   w[1] cap      entry capacity
 *   w[2] tmask    group-table slots - 1 (a power of two)
 *   w[3] tn       groups the table holds
 *   w[4] dense    1: slot = group id (a hash with at most HXD_DENSE_MAX
 *                 groups when the delta was made), 0: open addressing
 *   erow[cap]     row id of each entry, in append (= ascending row) order
 *   enext[cap]    the next entry of the same group (its tail's is unused:
 *                 a chain is read by its count)
 *   egid[cap]     the group of each entry (a fold reads the entries in
 *                 order instead of walking each group's chain, whose
 *                 steps are cache misses)
 *   tab[4*slots]  per slot: group id + 1 (0 = empty), head, tail, count
 *
 * The entry arrays are 32-bit (12 bytes an entry): an index is extended
 * only below 2^32 rows (hash_extend), and group ids and entries stay below
 * the row count.  cap is a power of two of at least 64, so the table that
 * follows them starts on a word.
 *
 * The table is keyed by GROUP id: every key with delta rows is a CSR group
 * (a new key becomes a group of its own first), and every reader resolves a
 * key to its group through the CSR's table anyway, so the delta is one more
 * slot probe and is never hashed by key.  A group's rows are its CSR slice
 * then its chain; a chain row was appended after every row of the slice, so
 * the whole list ascends.
 *
 * Only the appending writer changes a delta, and only one it holds alone
 * (ray_index_append_take copies a shared index first, delta included); a
 * reader — another binding, a running query, its pool workers — only ever
 * sees a delta that no longer changes.  Folded into the CSR (hx_fold) once
 * it holds more than max(HXD_FOLD_MIN, CSR rows / HXD_FOLD_DIV) rows: one
 * O(rows + groups) pass after at least half the rows were appended, so
 * about three row copies per appended row, amortized.  Half, not less: a
 * fold's copy is most of what an append costs beyond the probe the index
 * always paid, and at a quarter a feed's appends paid about twice the
 * fold cost of a half.  At most 12 bytes an entry, so a delta stays within 6 bytes per
 * indexed row. */

#define HXD_HDR      5
#define HXD_FOLD_MIN 4096
#define HXD_FOLD_DIV 2
/* A delta whose index has at most this many groups when it is made is
 * dense: a group's slot is its id, so an append addresses it without a
 * hash or a probe.  A dense table grows by doubling with the group ids a
 * later append adds; a sparse one is never larger than twice its groups. */
#define HXD_DENSE_MAX 65536

static inline int64_t* hxd_w(const ray_t* d) { return (int64_t*)ray_data((ray_t*)d); }
static inline uint32_t* hxd_erow(int64_t* w)  { return (uint32_t*)(w + HXD_HDR); }
static inline uint32_t* hxd_enext(int64_t* w) { return hxd_erow(w) + w[1]; }
static inline uint32_t* hxd_egid(int64_t* w)  { return hxd_erow(w) + 2 * w[1]; }
static inline int64_t* hxd_tab(int64_t* w)    { return w + HXD_HDR + 3 * w[1] / 2; }

int64_t ray_index_hash_delta_rows(const ray_index_t* ix) {
    ray_t* d = ray_index_hash_delta(ix);
    return d ? hxd_w(d)[0] : 0;
}

/* Table slot of group `gid`, or -1. */
static inline int64_t hxd_slot(int64_t* w, int64_t gid) {
    const int64_t* tab = hxd_tab(w);
    if (w[4]) return gid <= w[2] && tab[gid * 4] ? gid : -1;
    uint64_t m = (uint64_t)w[2];
    uint64_t s = mix64((uint64_t)gid) & m;
    for (;;) {
        int64_t g1 = tab[s * 4];
        if (g1 == 0) return -1;
        if (g1 == gid + 1) return (int64_t)s;
        s = (s + 1) & m;
    }
}

/* An empty delta of `cap` entries and `slots` table slots, or NULL (OOM). */
static ray_t* hxd_new(int64_t cap, int64_t slots, bool dense) {
    int64_t len = HXD_HDR + 3 * cap / 2 + 4 * slots;
    ray_t* d = ray_vec_new(RAY_I64, len);
    if (!d || RAY_IS_ERR(d)) { if (d) ray_error_free(d); return NULL; }
    d->len = len;
    int64_t* w = hxd_w(d);
    w[0] = 0; w[1] = cap; w[2] = slots - 1; w[3] = 0; w[4] = dense;
    memset(hxd_tab(w), 0, (size_t)slots * 4 * sizeof(int64_t));
    return d;
}

/* `d` re-laid with room for `cap` entries and `slots` slots (each at least
 * what it holds); NULL on OOM, `d` then unchanged. */
static ray_t* hxd_grow(ray_t* d, int64_t cap, int64_t slots) {
    int64_t* w = hxd_w(d);
    ray_t* nd = hxd_new(cap, slots, w[4] != 0);
    if (!nd) return NULL;
    int64_t* nw = hxd_w(nd);
    int64_t n = w[0];
    memcpy(hxd_erow(nw), hxd_erow(w), (size_t)n * sizeof(uint32_t));
    memcpy(hxd_enext(nw), hxd_enext(w), (size_t)n * sizeof(uint32_t));
    memcpy(hxd_egid(nw), hxd_egid(w), (size_t)n * sizeof(uint32_t));
    nw[0] = n; nw[3] = w[3];
    const int64_t* tab = hxd_tab(w);
    int64_t* ntab = hxd_tab(nw);
    if (w[4]) {                              /* dense: same slots, more of them */
        memcpy(ntab, tab, (size_t)(w[2] + 1) * 4 * sizeof(int64_t));
        return nd;
    }
    uint64_t m = (uint64_t)nw[2];
    for (int64_t s = 0; s <= w[2]; s++) {
        if (tab[s * 4] == 0) continue;
        uint64_t t = mix64((uint64_t)(tab[s * 4] - 1)) & m;
        while (ntab[t * 4] != 0) t = (t + 1) & m;
        memcpy(ntab + t * 4, tab + s * 4, 4 * sizeof(int64_t));
    }
    return nd;
}

/* Enter entry e (its row and group already in erow / egid) in the table of
 * the delta laid out at w, which has room: a group's first entry takes a
 * slot, a later one joins its chain. */
static inline void hxd_place(int64_t* w, int64_t e, int64_t gid) {
    int64_t* tab = hxd_tab(w);
    int64_t s;
    if (w[4]) {
        s = gid;
        if (tab[s * 4] == 0) {
            tab[s * 4] = gid + 1; tab[s * 4 + 1] = e; tab[s * 4 + 2] = e; tab[s * 4 + 3] = 1;
            w[3]++;
            return;
        }
    } else {
        s = hxd_slot(w, gid);
        if (s < 0) {
            uint64_t m = (uint64_t)w[2];
            uint64_t t = mix64((uint64_t)gid) & m;
            while (tab[t * 4] != 0) t = (t + 1) & m;
            tab[t * 4] = gid + 1; tab[t * 4 + 1] = e; tab[t * 4 + 2] = e; tab[t * 4 + 3] = 1;
            w[3]++;
            return;
        }
    }
    hxd_enext(w)[tab[s * 4 + 2]] = (uint32_t)e;
    tab[s * 4 + 2] = e;
    tab[s * 4 + 3]++;
}

static inline uint64_t hxd_pow2(uint64_t n) {
    uint64_t p = 64;
    while (p < n) p <<= 1;
    return p;
}

/* Enter row `row` under group `gid` in the delta of `ix` (an index the
 * caller holds alone), making the delta on first use, `hint` rows expected
 * (sizes its first allocation).  False on OOM. */
static bool hxd_add(ray_index_t* ix, int64_t gid, int64_t row, int64_t hint) {
    ray_t** ds = ray_index_delta_slot(ix);
    ray_t* d = ray_index_hash_delta(ix);
    if (!d) {
        int64_t ng = ix->u.hash.n_groups > gid ? ix->u.hash.n_groups : gid + 1;
        bool dense = ng <= HXD_DENSE_MAX;
        d = hxd_new((int64_t)hxd_pow2((uint64_t)(hint > 0 ? hint : 1)),
                    dense ? (int64_t)hxd_pow2((uint64_t)ng) : 64, dense);
        if (!d) return false;
        *ds = d;
        ix->markers |= RAY_MARK_HASH_DELTA;
    }
    int64_t* w = hxd_w(d);
    bool full = w[0] == w[1];
    bool roomy = w[4] ? gid <= w[2] : (w[3] + 1) * 2 <= w[2] + 1;
    if (__builtin_expect(full || !roomy, 0)) {
        int64_t slots = w[2] + 1;
        if (!roomy) slots = w[4] ? (int64_t)hxd_pow2((uint64_t)gid + 1) : slots * 2;
        ray_t* nd = hxd_grow(d, full ? w[1] * 2 : w[1], slots);
        if (!nd) return false;
        ray_release(d);
        *ds = d = nd;
        w = hxd_w(d);
    }
    int64_t e = w[0]++;
    hxd_erow(w)[e] = (uint32_t)row;
    hxd_egid(w)[e] = (uint32_t)gid;
    hxd_place(w, e, gid);
    return true;
}

/* Delta rows of group `gid` (0 without), its first entry in *head. */
static inline int64_t hx_dcount(const ray_index_t* ix, int64_t gid, int64_t* head) {
    ray_t* d = ray_index_hash_delta(ix);
    if (!d) return 0;
    int64_t* w = hxd_w(d);
    int64_t s = hxd_slot(w, gid);
    if (s < 0) return 0;
    if (head) *head = hxd_tab(w)[s * 4 + 1];
    return hxd_tab(w)[s * 4 + 3];
}

/* Every row of group `gid`: its CSR slice plus its delta rows. */
static inline int64_t hx_gsize(const ray_index_t* ix, int64_t gid) {
    const ray_t* ofv = ix->u.hash.offs;
    return hx_get(ofv, gid + 1) - hx_get(ofv, gid) + hx_dcount(ix, gid, NULL);
}

/* Write every row of group `gid`, ascending, to dst; returns the count. */
static int64_t hx_gcopy(const ray_index_t* ix, int64_t gid, int64_t* dst) {
    const ray_t* ofv = ix->u.hash.offs;
    int64_t off = hx_get(ofv, gid), nb = hx_get(ofv, gid + 1) - off;
    hx_copy_rows(dst, ix->u.hash.rows, off, nb);
    int64_t head = -1;
    int64_t nd = hx_dcount(ix, gid, &head);
    if (nd > 0) {
        int64_t* w = hxd_w(ray_index_hash_delta(ix));
        const uint32_t* erow = hxd_erow(w);
        const uint32_t* enext = hxd_enext(w);
        for (int64_t e = head, i = 0; i < nd; i++) {
            dst[nb + i] = (int64_t)erow[e];
            if (i + 1 < nd) e = enext[e];
        }
    }
    return nb + nd;
}

/* The rows of group `gid` as one ascending run: the CSR slice itself when
 * the group has no delta rows, else a copy in a vector appended to *hold (a
 * RAY_LIST made on first use; NULL hold declines).  False on OOM / decline. */
static bool hx_gview(const ray_index_t* ix, int64_t gid, ray_idx_rows_t* rows,
                     int64_t* n, ray_t** hold) {
    const ray_t* ofv = ix->u.hash.offs;
    int64_t nd = hx_dcount(ix, gid, NULL);
    if (nd == 0) {
        *rows = hx_rows(ix->u.hash.rows, hx_get(ofv, gid));
        *n = hx_get(ofv, gid + 1) - hx_get(ofv, gid);
        return true;
    }
    if (!hold) return false;
    int64_t tot = hx_gsize(ix, gid);
    ray_t* v = ray_vec_new(RAY_I64, tot);
    if (!v || RAY_IS_ERR(v)) { if (v) ray_error_free(v); return false; }
    v->len = hx_gcopy(ix, gid, (int64_t*)ray_data(v));
    if (!*hold) {
        ray_t* l = ray_list_new(4);
        if (!l || RAY_IS_ERR(l)) { if (l) ray_error_free(l); ray_release(v); return false; }
        *hold = l;
    }
    ray_t* l2 = ray_list_append(*hold, v);
    ray_release(v);
    if (!l2 || RAY_IS_ERR(l2)) { if (l2) ray_error_free(l2); return false; }
    *hold = l2;
    *rows = (ray_idx_rows_t){ ray_data(v), false };
    *n = tot;
    return true;
}

static bool hx_sole(const ray_t* v);

typedef struct { int64_t gid, slot, cnt; } hxd_grp_t;
static int hxd_grp_cmp(const void* a, const void* b) {
    int64_t x = ((const hxd_grp_t*)a)->gid, y = ((const hxd_grp_t*)b)->gid;
    return x < y ? -1 : x > y;
}

/* Fold the delta of `ix` (an index the caller holds alone) into its CSR:
 * new offsets and rows, each group's slice followed by its delta rows, then
 * the delta goes.  Runs of groups without delta rows are copied whole; the
 * delta rows are then dealt to their groups in one pass over the entries
 * (append order is row order, so each group's rows land ascending).  The
 * child vectors keep their widths (an append already declined any row id or
 * offset a narrow one cannot hold).  False on OOM, `ix` then unchanged.
 * (Folding in place — growing the rows array and moving the runs up —
 * measured slower: the overlapping moves and the reallocation's copy cost
 * more than the fresh array.)
 * `keep`: an appending writer's fold leaves the emptied delta block in
 * place, so the next rows reuse it instead of re-growing it from scratch
 * (fresh pages each time measured as much as the fold); it is never larger
 * than the fold threshold made it.  A writer's copy drops it. */
static bool hx_fold(ray_index_t* ix, bool keep) {
    ray_t* d = ray_index_hash_delta(ix);
    if (!d) return true;
    int64_t* w = hxd_w(d);
    int64_t ng = ix->u.hash.n_groups, nk0 = ix->u.hash.n_keys, dn = w[0], tn = w[3];
    const ray_t* ofv = ix->u.hash.offs;
    const ray_t* rwv = ix->u.hash.rows;
    if (dn > 0) {
        ray_t* grp_hdr = NULL;
        hxd_grp_t* grp = (hxd_grp_t*)scratch_alloc(&grp_hdr, (size_t)(tn > 0 ? tn : 1) * sizeof(hxd_grp_t));
        if (!grp) return false;
        int64_t* wtab = hxd_tab(w);   /* the delta is the folder's: its tails turn cursors */
        int64_t k = 0;
        for (int64_t sl = 0; sl <= w[2]; sl++)
            if (wtab[sl * 4]) grp[k++] = (hxd_grp_t){ wtab[sl * 4] - 1, sl, wtab[sl * 4 + 3] };
        qsort(grp, (size_t)k, sizeof(hxd_grp_t), hxd_grp_cmp);
        ray_t* no = ray_vec_new(ofv->type, ng + 1);
        ray_t* nr = ray_vec_new(rwv->type, nk0 + dn);
        if (!no || RAY_IS_ERR(no) || !nr || RAY_IS_ERR(nr)) {
            if (no && !RAY_IS_ERR(no)) ray_release(no); else if (no) ray_error_free(no);
            if (nr && !RAY_IS_ERR(nr)) ray_release(nr); else if (nr) ray_error_free(nr);
            scratch_free(grp_hdr);
            return false;
        }
        no->len = ng + 1;
        nr->len = nk0 + dn;
        size_t es = (size_t)ray_elem_size(rwv->type);
        const uint8_t* orb = (const uint8_t*)ray_data((ray_t*)rwv);
        uint8_t* nrb = (uint8_t*)ray_data(nr);
        int64_t shift = 0, g0 = 0;
        for (int64_t i = 0; i <= k; i++) {
            /* groups [g0, g1] keep their slices, shifted; group g1 (when a
             * delta group) then has room for its delta rows */
            int64_t g1 = i < k ? grp[i].gid : ng - 1;
            for (int64_t g = g0; g <= g1; g++) hx_set(no, g, hx_get(ofv, g) + shift);
            int64_t lo = hx_get(ofv, g0), hi = hx_get(ofv, g1 + 1);
            if (hi > lo) memcpy(nrb + (size_t)(lo + shift) * es, orb + (size_t)lo * es, (size_t)(hi - lo) * es);
            if (i < k) {
                wtab[grp[i].slot * 4 + 2] = hi + shift;
                shift += grp[i].cnt;
            }
            g0 = g1 + 1;
        }
        hx_set(no, ng, nk0 + dn);
        const uint32_t* erow = hxd_erow(w);
        const uint32_t* egid = hxd_egid(w);
        /* a dense delta's slot is the group id itself */
        if (w[4] && nr->type == RAY_I32) {
            uint32_t* o = (uint32_t*)nrb;
            for (int64_t e = 0; e < dn; e++) o[wtab[(int64_t)egid[e] * 4 + 2]++] = erow[e];
        } else if (nr->type == RAY_I32) {
            uint32_t* o = (uint32_t*)nrb;
            for (int64_t e = 0; e < dn; e++) o[wtab[hxd_slot(w, egid[e]) * 4 + 2]++] = erow[e];
        } else {
            int64_t* o = (int64_t*)nrb;
            for (int64_t e = 0; e < dn; e++) o[wtab[hxd_slot(w, egid[e]) * 4 + 2]++] = (int64_t)erow[e];
        }
        scratch_free(grp_hdr);
        ray_release(ix->u.hash.offs);
        ray_release(ix->u.hash.rows);
        ix->u.hash.offs = no;
        ix->u.hash.rows = nr;
        ix->u.hash.n_keys = nk0 + dn;
    }
    if (keep && hx_sole(d)) {
        w[0] = 0; w[3] = 0;
        memset(hxd_tab(w), 0, (size_t)(w[2] + 1) * 4 * sizeof(int64_t));
        return true;
    }
    ray_release(d);
    *ray_index_delta_slot(ix) = NULL;
    ix->markers &= (uint8_t)~RAY_MARK_HASH_DELTA;
    return true;
}
static uint8_t idx_format_of(const ray_index_t* ix) {
    if (ix->kind == RAY_IDX_HASH && (ix->markers & RAY_MARK_HASH_HIGH))
        return RAY_IDX_FORMAT_HASH_HIGH;
    if (ix->kind == RAY_IDX_HASH) {
        const ray_t* a[3] = { ix->u.hash.table, ix->u.hash.offs, ix->u.hash.rows };
        for (int i = 0; i < 3; i++)
            if (a[i] && !RAY_IS_ERR(a[i]) && a[i]->type == RAY_I32)
                return RAY_IDX_FORMAT_NARROW;
    }
    return RAY_IDX_FORMAT_MAJOR;
}

/* What a region may not carry from a heap root (#838).  order_sym is a
 * runtime symbol id and a region has no name to resolve it by: read in
 * another process the id can name another column, and the as-of route
 * would trust an unsorted one as ordered (generation 2 stores the name; a
 * splayed save then stores the column's position, splay_note_orders).
 * A SYM child's header holds this process's domain pointer at bytes 8-15;
 * the column file's symfile is the keys' domain on load, so none is kept. */
static void idx_region_head_scrub(ray_index_t* on) {
    /* a file holds no delta: a writer folds a non-empty one first, and an
     * emptied one (a fold kept its block for the next appends) is nothing */
    on->markers &= (uint8_t)~RAY_MARK_HASH_DELTA;
    if (on->kind == RAY_IDX_HASH) on->u.hash.order_sym = -1;
    else if (on->kind == RAY_IDX_PART) on->u.part.order_sym = -1;
}
/* On map: a symbol id goes (older files wrote one); a table position a
 * splayed save stored (RAY_IDX_ORDER_POS, store/col.h: below -1) stays for
 * the table reader to resolve. */
static void idx_region_map_scrub(ray_index_t* ix) {
    int64_t* o = ix->kind == RAY_IDX_HASH ? &ix->u.hash.order_sym
               : ix->kind == RAY_IDX_PART ? &ix->u.part.order_sym : NULL;
    if (o && *o >= -1) *o = -1;
}
static void idx_region_child_scrub(ray_t* chdr) {
    if (chdr->type == RAY_SYM) chdr->sym_domain = NULL;
}

/* Serialize `ix` into `dst` (>= ray_index_inline_size bytes, pre-zeroed by the
 * caller for clean 32-pad).  Child pointers become region-relative offsets. */
void ray_index_inline_write(uint8_t* dst, const ray_index_t* ix) {
    ray_t blkhdr;
    memset(&blkhdr, 0, 32);
    blkhdr.type = RAY_INDEX; blkhdr.len = (int64_t)sizeof(ray_index_t);
    blkhdr.mmod = 1; blkhdr.rc = 1;
    blkhdr.order = idx_format_of(ix);
    memcpy(dst, &blkhdr, 32);

    ray_index_t* on = (ray_index_t*)(dst + 32);
    memcpy(on, ix, sizeof(ray_index_t));   /* scalars + child ptrs (overwritten below) */
    on->markers |= RAY_MARK_MMAP;           /* on-disk indexes are always mmap-resident */
    idx_region_head_scrub(on);

    ray_t** src_slots[4];
    ray_t** on_slots[4];
    int nch = idx_child_slots((ray_index_t*)ix, src_slots);
    idx_child_slots(on, on_slots);
    int64_t off = IDX_ALIGN32(32 + (int64_t)sizeof(ray_index_t));
    for (int i = 0; i < nch; i++) {
        ray_t* c = *src_slots[i];
        if (!c || RAY_IS_ERR(c)) { *on_slots[i] = NULL; continue; }
        ray_t chdr;
        memcpy(&chdr, c, 32);
        chdr.mmod = 1; chdr.rc = 1;
        idx_region_child_scrub(&chdr);
        memcpy(dst + off, &chdr, 32);
        size_t dbytes = (size_t)c->len * ray_elem_size(c->type);
        if (dbytes) memcpy(dst + off + 32, ray_data(c), dbytes);
        *on_slots[i] = (ray_t*)(intptr_t)off;   /* region-relative offset */
        off += idx_blk_bytes(c);
    }
}

/* The head block of `ix`'s region (IDX_HEAD_BYTES at `head`): the RAY_INDEX
 * block with the child pointers turned into region offsets, the children
 * following it in slot order. */
static void idx_inline_head(uint8_t* head, const ray_index_t* ix) {
    memset(head, 0, (size_t)IDX_HEAD_BYTES);
    ray_t blkhdr;
    memset(&blkhdr, 0, 32);
    blkhdr.type = RAY_INDEX; blkhdr.len = (int64_t)sizeof(ray_index_t);
    blkhdr.mmod = 1; blkhdr.rc = 1;
    blkhdr.order = idx_format_of(ix);
    memcpy(head, &blkhdr, 32);
    ray_index_t* on = (ray_index_t*)(head + 32);
    memcpy(on, ix, sizeof(ray_index_t));
    on->markers |= RAY_MARK_MMAP;
    idx_region_head_scrub(on);

    ray_t** src_slots[4];
    ray_t** on_slots[4];
    int nch = idx_child_slots((ray_index_t*)ix, src_slots);
    idx_child_slots(on, on_slots);
    int64_t off = IDX_HEAD_BYTES;
    for (int i = 0; i < nch; i++) {
        ray_t* c = *src_slots[i];
        if (!c || RAY_IS_ERR(c)) { *on_slots[i] = NULL; continue; }
        *on_slots[i] = (ray_t*)(intptr_t)off;   /* region-relative offset */
        off += idx_blk_bytes(c);
    }
}

bool ray_index_inline_write_file(FILE* f, const ray_index_t* ix) {
    static const uint8_t zeros[32] = {0};
    _Alignas(32) uint8_t head[IDX_HEAD_BYTES];
    idx_inline_head(head, ix);
    ray_t** src_slots[4];
    int nch = idx_child_slots((ray_index_t*)ix, src_slots);
    if (fwrite(head, 1, sizeof(head), f) != sizeof(head)) return false;
    for (int i = 0; i < nch; i++) {
        ray_t* c = *src_slots[i];
        if (!c || RAY_IS_ERR(c)) continue;
        ray_t chdr;
        memcpy(&chdr, c, 32);
        chdr.mmod = 1; chdr.rc = 1;
        idx_region_child_scrub(&chdr);
        if (fwrite(&chdr, 1, 32, f) != 32) return false;
        size_t dbytes = (size_t)c->len * ray_elem_size(c->type);
        if (dbytes && fwrite(ray_data(c), 1, dbytes, f) != dbytes) return false;
        size_t pad = (size_t)idx_blk_bytes(c) - 32 - dbytes;
        if (pad && fwrite(zeros, 1, pad, f) != pad) return false;
    }
    return true;
}

/* The spill file's `bytes` (read from its start) appended to f. */
static ray_err_t dict_acc_copy_spill(ray_dict_acc_t* a, FILE* f, size_t bytes) {
    enum { BUF = 1 << 20 };
    char* buf = (char*)ray_alloc_raw(BUF);
    if (!buf) return RAY_ERR_OOM;
    ray_err_t e = RAY_OK;
    for (size_t left = bytes; e == RAY_OK && left; ) {
        size_t k = left < BUF ? left : BUF;
        if (fread(buf, 1, k, a->spill) != k || fwrite(buf, 1, k, f) != k) e = RAY_ERR_IO;
        left -= k;
    }
    ray_free_raw(buf);
    return e;
}

bool ray_dict_acc_wanted(const ray_dict_acc_t* a, int64_t len) {
    return !a->dead && len >= RAY_DICT_MIN_ROWS && a->n_rows == len;
}

ray_err_t ray_dict_acc_write_region(FILE* f, ray_dict_acc_t* a, int64_t len) {
    if (!ray_dict_acc_wanted(a, len)) return RAY_ERR_DOMAIN;
    /* spilled codes are copied from their file a buffer at a time (no
     * mapping to fault in); else from the array */
    const int32_t* codes = a->spill ? NULL : ray_dict_acc_codes(a);
    if (a->spill && (dict_acc_spill_flush(a) != RAY_OK || fflush(a->spill) != 0 ||
                     fseek(a->spill, 0, SEEK_SET) != 0))
        return RAY_ERR_IO;
    if (!a->spill && !codes) return RAY_ERR_IO;
    /* The children as ray_dict_acc_finish makes them, headers only: their
     * cells are written from the codes and first_occ arrays. */
    _Alignas(32) ray_t ch[2];
    memset(ch, 0, sizeof ch);
    ch[0].type = RAY_I32; ch[0].len = len;
    ch[1].type = RAY_I32; ch[1].len = a->n_distinct;
    ray_index_t ix;
    memset(&ix, 0, sizeof ix);
    ix.kind = RAY_IDX_DICT; ix.parent_type = RAY_STR; ix.built_for_len = len;
    ix.u.dict.codes = &ch[0]; ix.u.dict.first_occ = &ch[1]; ix.u.dict.n_distinct = a->n_distinct;
    _Alignas(32) uint8_t head[IDX_HEAD_BYTES];
    idx_inline_head(head, &ix);
    if (fwrite(head, 1, sizeof(head), f) != sizeof(head)) return RAY_ERR_IO;
    static const uint8_t zeros[32] = {0};
    const int32_t* data[2] = { codes, a->first_occ };
    for (int i = 0; i < 2; i++) {
        ray_t chdr = ch[i];
        chdr.mmod = 1; chdr.rc = 1;
        if (fwrite(&chdr, 1, 32, f) != 32) return RAY_ERR_IO;
        size_t dbytes = (size_t)ch[i].len * sizeof(int32_t);
        if (i == 0 && a->spill) {
            ray_err_t e = dict_acc_copy_spill(a, f, dbytes);
            if (e != RAY_OK) return e;
        } else if (dbytes && fwrite(data[i], 1, dbytes, f) != dbytes) {
            return RAY_ERR_IO;
        }
        size_t pad = (size_t)idx_blk_bytes(&ch[i]) - 32 - dbytes;
        if (pad && fwrite(zeros, 1, pad, f) != pad) return RAY_ERR_IO;
    }
    return RAY_OK;
}

/* Map an mmap'd inline region in place: patch child offsets to absolute
 * pointers and return the RAY_INDEX object (already RAY_MARK_MMAP).  `region`
 * points at the start of the index region within the column's file mapping.
 * Returns NULL for a stale layout generation or a payload-size mismatch —
 * the caller loads the column unindexed (the index is rebuildable). */
ray_t* ray_index_inline_map(uint8_t* region, int64_t region_size) {
    int64_t head = IDX_ALIGN32(32 + (int64_t)sizeof(ray_index_t));
    if (region_size < head) return NULL;
    ray_t* idx = (ray_t*)region;
    if (idx->order != RAY_IDX_FORMAT_MAJOR && idx->order != RAY_IDX_FORMAT_NARROW &&
        idx->order != RAY_IDX_FORMAT_HASH_HIGH) return NULL;
    if (idx->len != (int64_t)sizeof(ray_index_t)) return NULL;
    ray_index_t* ix = ray_index_payload(idx);
    ray_t** slots[4];
    int nch = idx_child_slots(ix, slots);
    for (int i = 0; i < nch; i++) {
        int64_t o = (int64_t)(intptr_t)(*slots[i]);
        ray_t* c = NULL;
        /* A child must lie inside the region: a region re-saved by a
         * binary that knows fewer child slots keeps a stale offset in a
         * slot it did not write. */
        if (o >= head && o <= region_size - 32) {
            ray_t* cand = (ray_t*)(region + o);
            int64_t esz = ray_elem_size(cand->type);
            if (cand->len >= 0 && esz > 0 &&
                cand->len <= (region_size - o - 32) / esz)
                c = cand;
        }
        if (o && !c) {
            /* The chunk-zone aggregates are optional; any other child out
             * of bounds means the region cannot be trusted. */
            if (ix->kind == RAY_IDX_CHUNK_ZONE && slots[i] == &ix->u.chunk_zone.aggs) {
                *slots[i] = NULL;
                continue;
            }
            return NULL;
        }
        *slots[i] = c;
    }
    /* Hash arrays: I64 (generation 1), or I32 for the narrow ones. */
    if (ix->kind == RAY_IDX_HASH &&
        ((ix->u.hash.table && !hx_narrow_ok(ix->u.hash.table)) ||
         (ix->u.hash.offs  && !hx_narrow_ok(ix->u.hash.offs))  ||
         (ix->u.hash.rows  && !hx_narrow_ok(ix->u.hash.rows))  ||
         (ix->u.hash.gkeys && ix->u.hash.gkeys->type != RAY_I64) ||
         (idx->order == RAY_IDX_FORMAT_MAJOR &&
          ((ix->u.hash.table && ix->u.hash.table->type != RAY_I64) ||
           (ix->u.hash.offs  && ix->u.hash.offs->type  != RAY_I64) ||
           (ix->u.hash.rows  && ix->u.hash.rows->type  != RAY_I64)))))
        return NULL;
    /* Generation 3 is exactly the hash tables with top-bit homes; their
     * home shift comes from the mask, so it must match the table. */
    bool high = ix->kind == RAY_IDX_HASH && (ix->markers & RAY_MARK_HASH_HIGH);
    if (high != (idx->order == RAY_IDX_FORMAT_HASH_HIGH)) return NULL;
    if (high && (ix->u.hash.mask < 7 || (ix->u.hash.mask & (ix->u.hash.mask + 1)) ||
                 !ix->u.hash.table ||
                 (uint64_t)ix->u.hash.table->len != ix->u.hash.mask + 1))
        return NULL;
    /* two layouts: [lo | nn] (2 per chunk) and [lo | nn | hi] (3 per chunk) */
    if (ix->kind == RAY_IDX_CHUNK_ZONE && ix->u.chunk_zone.aggs &&
        (ix->u.chunk_zone.aggs->type != RAY_I64 || ix->u.chunk_zone.is_f64 ||
         (ix->u.chunk_zone.aggs->len != 2 * (int64_t)ix->u.chunk_zone.n_chunks &&
          ix->u.chunk_zone.aggs->len != 3 * (int64_t)ix->u.chunk_zone.n_chunks)))
        ix->u.chunk_zone.aggs = NULL;
    /* A PART's keys are the column's type, its starts and lengths I64. */
    if (ix->kind == RAY_IDX_PART &&
        ((ix->u.part.keys && ix->u.part.keys->type != ix->parent_type) ||
         (ix->u.part.starts && ix->u.part.starts->type != RAY_I64) ||
         (ix->u.part.lens && ix->u.part.lens->type != RAY_I64)))
        return NULL;
    /* Regions written before idx_region_head_scrub may hold either. */
    idx_region_map_scrub(ix);
    for (int i = 0; i < nch; i++)
        if (*slots[i]) idx_region_child_scrub(*slots[i]);
    ix->markers |= RAY_MARK_MMAP;
    idx->mmod = 1;
    return idx;
}

/* --------------------------------------------------------------------------
 * Hash index — CSR grouped layout
 *
 * Build: every non-null row gets a group id from an open-addressing probe on
 * its i64-canonical key (SYM: column-domain id), and the row ids are laid out
 * as contiguous ascending slices (CSR: offs[] + rows[]).  Numeric and SYM
 * columns use the partitioned builder below; STR keeps a serial walk.  The
 * persisted table is sized by DISTINCT keys — it indexes groups, not rows,
 * so a high-duplication column (the whole point of a grouped index) keeps a
 * tiny footprint.
 *
 * Lookup `k`: slot-walk table from hx_home(mix64(k)) comparing
 * gkeys[gid] == k; a hit yields the contiguous ascending slice
 * rows[offs[gid]..offs[gid+1]).
 * -------------------------------------------------------------------------- */

/* ── Hash-index build trace ── */
ray_hash_mark_t ray_hash_trace_mark(void) {
    ray_hash_mark_t m = { ray_profile_now_ns(), 0, 0, 0, 0 };
    ray_io_counters_t io;
    ray_io_counters(false, &io);
    m.majflt = io.majflt; m.rd = io.rd; m.wr = io.wr; m.cwr = io.cwr;
    return m;
}

void ray_hash_trace_add(ray_hash_trace_t* t, int ph, ray_hash_mark_t since, int64_t moved) {
    if (!t || ph < 0 || ph >= RAY_HXT_N) return;
    ray_hash_mark_t now = ray_hash_trace_mark();
    t->ns[ph] += now.ns - since.ns;
    t->majflt[ph] += now.majflt - since.majflt;
    t->rd[ph] += now.rd - since.rd;
    t->wr[ph] += now.wr - since.wr;
    t->cwr[ph] += now.cwr - since.cwr;
    t->moved[ph] += moved;
}

void ray_hash_trace_print(FILE* f, const char* what, const ray_hash_trace_t* t, int64_t col_bytes) {
    static const char* names[RAY_HXT_N] = {
        "count", "bucket", "distinct", "groups", "table", "append" };
    int64_t moved = 0;
    fprintf(f, "%s:", what);
    for (int p = 0; p < RAY_HXT_N; p++) {
        if (!t->ns[p] && !t->moved[p]) continue;
        moved += t->moved[p];
        fprintf(f, " %s=%.1fms/%lldflt/%.1fMBr/%.1fMBw/%.1fMBcw/moved=%.1fMB(%.2fx)", names[p],
                (double)t->ns[p] / 1e6, (long long)t->majflt[p],
                (double)t->rd[p] / 1048576.0, (double)t->wr[p] / 1048576.0,
                (double)t->cwr[p] / 1048576.0, (double)t->moved[p] / 1048576.0,
                col_bytes > 0 ? (double)t->moved[p] / (double)col_bytes : 0.0);
    }
    fprintf(f, " total_moved=%.1fMB(%.2fx)\n", (double)moved / 1048576.0,
            col_bytes > 0 ? (double)moved / (double)col_bytes : 0.0);
}

/* Partitioned build of the CSR hash layout for numeric / SYM keys.
 *
 * Groups are numbered in ascending order of mix64(key word) — for these key
 * types distinct keys have distinct words, so the order is strict — and a
 * group's home slot is the TOP bits of that hash (RAY_MARK_HASH_HIGH).  Both
 * follow from the data alone, so the arrays are the same bytes whatever the
 * partition count, memory budget or core count, and every output array is
 * written front to back:
 *
 *   1  row ranges: key words and row ids bucketed by the top hash bits into
 *      contiguous partitions (rows stay ascending inside each);
 *   2  the number of groups, when the arrays are to be laid out at their
 *      final size before they are written (one batch: its own dedupe;
 *      several, into a persisted region: a counting pass per partition);
 *   3  partitions in batches that fit the memory budget: per partition a
 *      local dedupe, its groups sorted by hash, then its keys, row offsets
 *      and row slices stored at the partition's place in gkeys/offs/rows —
 *      a partition's groups follow every group of the partitions before it —
 *      and the batch's key words and row ids punched out of their spill
 *      files when they spilled;
 *   4  the slot table: groups in order, each in the first free slot from its
 *      home.  Homes ascend with the group number, so this is one forward
 *      sweep (a run past the last slot continues from slot 0) and gives
 *      exactly the table that inserting the groups in order would; with the
 *      size known it runs batch by batch in step 3.
 *
 * Only a batch of partitions is accessed at random; the bucketed input and
 * the outputs are streamed, so past the spill watermark they page through
 * their files sequentially instead of thrashing.  Returns 1 on success,
 * -1 when out of memory or interrupted (nothing left allocated; a region's
 * memory holds no complete index). */
#define HB_ROW_BYTES   128         /* batch working set per row, worst case in heap blocks */
#define HB_PART_ROWS   (1 << 17)   /* rows per partition: its dedupe table stays cache-sized */
#define HB_MAX_PARTS   4096
#define HB_MAX_TASKS   256

typedef struct {
    uint32_t* tab;      /* slot -> local group + 1 */
    uint64_t  tmask;
    uint64_t* gk;       /* [cap] key word per local group */
    int64_t*  gc;       /* [cap] rows per local group, then its row cursor */
    uint32_t* ord;      /* [ng] local groups in ascending hash order */
    uint32_t* lg;       /* [rows] local group of each of the partition's rows */
    int64_t   ng, cap;
    int64_t   g0;       /* number of the partition's first group */
} hb_part_t;

typedef struct {
    ray_t*          v;
    const uint8_t*  base;
    int64_t         n;
    int64_t         n_tasks;
    int64_t         n_part;
    int             part_shift;    /* partition = mix64(key) >> part_shift */
    bool            wide;          /* row ids past 32 bits */
    int64_t*        cnt;           /* [n_tasks * n_part] rows per (task, partition), then cursors */
    int64_t*        part_off;      /* [n_part + 1] */
    uint64_t*       kw;            /* [n_keys] key words, bucketed */
    void*           rid;           /* [n_keys] row ids, bucketed (u32 or i64) */
    int64_t*        gk;            /* gkeys data */
    ray_t*          offs;
    ray_t*          rows;
    int64_t         b_lo;          /* first partition of the batch */
    int64_t         part_cap0;     /* rows of a batch: a larger partition is alone in its batch */
    hb_part_t*      part;          /* [batch] */
    int64_t*        part_ng;       /* [n_part] groups per partition, once counted; else NULL */
    bool            counting;      /* the dedupe only counts its groups into part_ng */
    _Atomic(bool)   oom;
} hash_bld_t;

static inline int64_t hb_task_lo(const hash_bld_t* h, int64_t t) { return h->n * t / h->n_tasks; }
static inline int64_t hb_rid(const hash_bld_t* h, int64_t k) {
    return h->wide ? ((const int64_t*)h->rid)[k] : (int64_t)((const uint32_t*)h->rid)[k];
}

static void hb_count(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    hash_bld_t* h = (hash_bld_t*)raw;
    int64_t lo = hb_task_lo(h, start), hi = hb_task_lo(h, start + 1);
    int64_t* cnt = h->cnt + start * h->n_part;
    for (int64_t i = lo; i < hi; i++) {
        if (ray_vec_is_null(h->v, i)) continue;
        cnt[mix64(hash_row_key_word(h->v, h->base, i)) >> h->part_shift]++;
    }
}

static void hb_bucket(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    hash_bld_t* h = (hash_bld_t*)raw;
    int64_t lo = hb_task_lo(h, start), hi = hb_task_lo(h, start + 1);
    int64_t* cur = h->cnt + start * h->n_part;
    for (int64_t i = lo; i < hi; i++) {
        if (ray_vec_is_null(h->v, i)) continue;
        uint64_t k = hash_row_key_word(h->v, h->base, i);
        int64_t j = cur[mix64(k) >> h->part_shift]++;
        h->kw[j] = k;
        if (h->wide) ((int64_t*)h->rid)[j] = i;
        else         ((uint32_t*)h->rid)[j] = (uint32_t)i;
    }
}

static void hb_part_free(hb_part_t* s) {
    ray_free_raw(s->tab); ray_free_raw(s->gk); ray_free_raw(s->gc); ray_free_raw(s->ord);
    ray_free_raw(s->lg);
    memset(s, 0, sizeof(*s));
}

/* Size the group arrays for `cap` groups and re-place the groups so far. */
static bool hb_part_reserve(hb_part_t* s, int64_t cap) {
    uint64_t tcap = next_pow2((uint64_t)cap * 2);
    uint64_t* gk = (uint64_t*)ray_alloc_raw((size_t)cap * sizeof(uint64_t));
    int64_t*  gc = (int64_t*)ray_alloc_raw((size_t)cap * sizeof(int64_t));
    uint32_t* tab = (uint32_t*)ray_alloc_raw((size_t)tcap * sizeof(uint32_t));
    if (!gk || !gc || !tab) { ray_free_raw(gk); ray_free_raw(gc); ray_free_raw(tab); return false; }
    memset(tab, 0, (size_t)tcap * sizeof(uint32_t));
    if (s->ng) {
        memcpy(gk, s->gk, (size_t)s->ng * sizeof(uint64_t));
        memcpy(gc, s->gc, (size_t)s->ng * sizeof(int64_t));
    }
    for (int64_t g = 0; g < s->ng; g++) {
        uint64_t slot = mix64(gk[g]) & (tcap - 1);
        while (tab[slot]) slot = (slot + 1) & (tcap - 1);
        tab[slot] = (uint32_t)(g + 1);
    }
    ray_free_raw(s->gk); ray_free_raw(s->gc); ray_free_raw(s->tab);
    s->gk = gk; s->gc = gc; s->tab = tab; s->tmask = tcap - 1; s->cap = cap;
    return true;
}

static inline int64_t hb_part_find(const hb_part_t* s, uint64_t k) {
    uint64_t slot = mix64(k) & s->tmask;
    for (;;) {
        uint32_t g1 = s->tab[slot];
        if (s->gk[g1 - 1] == k) return g1 - 1;   /* every probed key is present */
        slot = (slot + 1) & s->tmask;
    }
}

/* LSD radix sort of `n` hashes with their group payload; constant digits
 * (the partition's own top bits among them) are skipped. */
static void hb_sort(uint64_t* k, uint32_t* v, uint64_t* tk, uint32_t* tv, int64_t n) {
    if (n < 64) {
        for (int64_t i = 1; i < n; i++) {
            uint64_t x = k[i]; uint32_t y = v[i]; int64_t j = i;
            for (; j > 0 && k[j - 1] > x; j--) { k[j] = k[j - 1]; v[j] = v[j - 1]; }
            k[j] = x; v[j] = y;
        }
        return;
    }
    int64_t hist[8][256];
    memset(hist, 0, sizeof(hist));
    for (int64_t i = 0; i < n; i++)
        for (int d = 0; d < 8; d++) hist[d][(k[i] >> (8 * d)) & 0xFF]++;
    uint64_t *sk = k, *dk = tk;
    uint32_t *sv = v, *dv = tv;
    for (int d = 0; d < 8; d++) {
        int64_t* hd = hist[d];
        if (hd[(sk[0] >> (8 * d)) & 0xFF] == n) continue;
        int64_t run = 0;
        for (int b = 0; b < 256; b++) { int64_t c = hd[b]; hd[b] = run; run += c; }
        for (int64_t i = 0; i < n; i++) {
            int64_t j = hd[(sk[i] >> (8 * d)) & 0xFF]++;
            dk[j] = sk[i]; dv[j] = sv[i];
        }
        uint64_t* t1 = sk; sk = dk; dk = t1;
        uint32_t* t2 = sv; sv = dv; dv = t2;
    }
    if (sk != k) {
        memcpy(k, sk, (size_t)n * sizeof(uint64_t));
        memcpy(v, sv, (size_t)n * sizeof(uint32_t));
    }
}

/* Batch task: dedupe partition b_lo + start, then order its groups by hash
 * (counting: only record how many groups it has). */
static void hb_dedupe(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    hash_bld_t* h = (hash_bld_t*)raw;
    hb_part_t* s = &h->part[start];
    int64_t p = h->b_lo + start;
    int64_t lo = h->part_off[p], hi = h->part_off[p + 1];
    if (hi == lo) return;
    /* groups are at most the rows; a partition larger than a batch (a hot
     * key's) starts at the batch size and grows.  Counted before, it is
     * sized for its groups exactly. */
    int64_t cap0 = hi - lo < h->part_cap0 ? hi - lo : h->part_cap0;
    if (h->part_ng && !h->counting) cap0 = h->part_ng[p] > 0 ? h->part_ng[p] : 1;
    /* each row's group, kept for the row pass when the partition fits a
     * batch; past it the row pass probes again */
    if (!h->counting && hi - lo <= h->part_cap0) {
        s->lg = (uint32_t*)ray_alloc_raw((size_t)(hi - lo) * sizeof(uint32_t));
        if (!s->lg) goto oom;
    }
    if (!hb_part_reserve(s, cap0)) goto oom;
    for (int64_t j = lo; j < hi; j++) {
        if (RAY_UNLIKELY(((j - lo) & 0xFFFF) == 0xFFFF && ray_interrupted())) return;
        uint64_t k = h->kw[j];
        uint64_t slot = mix64(k) & s->tmask;
        for (;;) {
            uint32_t g1 = s->tab[slot];
            if (g1 == 0) {
                if (s->ng == s->cap) {
                    if (s->cap >= (int64_t)UINT32_MAX / 2 || !hb_part_reserve(s, s->cap * 2)) goto oom;
                    slot = mix64(k) & s->tmask;
                    continue;
                }
                s->tab[slot] = (uint32_t)(s->ng + 1);
                s->gk[s->ng] = k;
                s->gc[s->ng] = 1;
                if (s->lg) s->lg[j - lo] = (uint32_t)s->ng;
                s->ng++;
                break;
            }
            if (s->gk[g1 - 1] == k) {
                s->gc[g1 - 1]++;
                if (s->lg) s->lg[j - lo] = g1 - 1;
                break;
            }
            slot = (slot + 1) & s->tmask;
        }
    }
    if (h->counting) {
        h->part_ng[p] = s->ng;
        hb_part_free(s);
        return;
    }
    {
        int64_t ng = s->ng;
        uint64_t* hs = (uint64_t*)ray_alloc_raw((size_t)ng * sizeof(uint64_t));
        uint64_t* th = (uint64_t*)ray_alloc_raw((size_t)ng * sizeof(uint64_t));
        uint32_t* tv = (uint32_t*)ray_alloc_raw((size_t)ng * sizeof(uint32_t));
        s->ord = (uint32_t*)ray_alloc_raw((size_t)ng * sizeof(uint32_t));
        if (!hs || !th || !tv || !s->ord) {
            ray_free_raw(hs); ray_free_raw(th); ray_free_raw(tv);
            goto oom;
        }
        for (int64_t g = 0; g < ng; g++) { hs[g] = mix64(s->gk[g]); s->ord[g] = (uint32_t)g; }
        hb_sort(hs, s->ord, th, tv, ng);
        ray_free_raw(hs); ray_free_raw(th); ray_free_raw(tv);
    }
    return;
oom:
    atomic_store_explicit(&h->oom, true, memory_order_relaxed);
}

/* Batch task: store partition b_lo + start's keys, row offsets and rows. */
static void hb_emit(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    hash_bld_t* h = (hash_bld_t*)raw;
    hb_part_t* s = &h->part[start];
    int64_t p = h->b_lo + start;
    int64_t lo = h->part_off[p], hi = h->part_off[p + 1];
    int64_t r = lo;
    for (int64_t j = 0; j < s->ng; j++) {
        uint32_t g = s->ord[j];
        h->gk[s->g0 + j] = (int64_t)s->gk[g];
        hx_set(h->offs, s->g0 + j, r);
        int64_t c = s->gc[g];
        s->gc[g] = r;
        r += c;
    }
    /* rows ascend inside the partition, so inside each group too */
    for (int64_t j = lo; j < hi; j++)
        hx_set(h->rows, s->gc[s->lg ? (int64_t)s->lg[j - lo] : hb_part_find(s, h->kw[j])]++,
               hb_rid(h, j));
    hb_part_free(s);
}

/* An interrupt makes a dispatch skip its tasks, so the outputs may be
 * incomplete: stop on either signal. */
static bool hb_stopped(ray_pool_t* pool) {
    return ray_interrupted() ||
           (pool && atomic_load_explicit(&pool->cancelled, memory_order_acquire));
}

/* Is an array of `len` entries of `es` bytes, allocated for `cap`, worth
 * cutting to size? */
static bool hb_cut(int64_t len, int64_t cap, size_t es) {
    size_t slack = (size_t)(cap - len) * es;
    return !(slack < ((size_t)1 << 20) || (2 * len > cap && slack < ((size_t)64 << 20)));
}

/* `v` (room for `cap` entries, `len` used) cut to size when the slack is
 * worth a copy; `v` itself when it is not or the copy cannot be made. */
static ray_t* hb_trim(ray_t* v, int64_t len, int64_t cap) {
    size_t es = (size_t)ray_elem_size(v->type);
    if (!hb_cut(len, cap, es)) return v;
    ray_t* t = ray_vec_new(v->type, len > 0 ? len : 1);
    if (!t || RAY_IS_ERR(t)) { if (t) ray_error_free(t); return v; }
    t->len = len;
    memcpy(ray_data(t), ray_data(v), (size_t)len * es);
    ray_release(v);
    return t;
}

static void hb_zero(ray_t* v, int64_t lo, int64_t hi) {
    if (hi <= lo) return;
    size_t es = (size_t)ray_elem_size(v->type);
    memset((uint8_t*)ray_data(v) + (size_t)lo * es, 0, (size_t)(hi - lo) * es);
}

/* Where the build puts its four arrays: heap vectors (`map` NULL), or the
 * persisted region itself — `map(ctx, bytes)` hands back the region's
 * zero-filled memory once its size is known, laid out as
 * ray_index_inline_write lays an index out (the head block, then the
 * table, gkeys, offs and rows blocks), and the arrays are the block bodies. */
typedef struct {
    ray_index_region_fn map;
    void*     ctx;
    uint8_t*  base;      /* the region: map's result */
    bool      zeroed;    /* the arrays start zero-filled */
    ray_err_t err;       /* why the build failed when map did */
    ray_t    *table, *gkeys, *offs, *rows;
} hb_dst_t;

/* The order a heap block for `bytes` of vector data gets.  A vector's
 * header carries it, and the region keeps each array's header. */
static uint8_t hb_alloc_order(size_t bytes) {
    uint8_t o = ray_order_for_size(bytes);
    return o >= RAY_HEAP_POOL_ORDER ? (uint8_t)RAY_ORDER_DIRECT : o;
}

/* The block header at `at`: what ray_index_inline_write stores for a heap
 * vector of `type` holding `len` entries in room for `cap`. */
static ray_t* hb_region_vec(uint8_t* at, int8_t type, int64_t len, int64_t cap) {
    ray_t* b = (ray_t*)at;
    memset(b, 0, 32);
    b->mmod = 1; b->rc = 1;
    b->order = hb_alloc_order((size_t)cap * (size_t)ray_elem_size(type));
    b->type = type;
    b->len = len;
    return b;
}

static void hb_dst_drop(hb_dst_t* d) {
    ray_t** a[4] = { &d->table, &d->gkeys, &d->offs, &d->rows };
    for (int i = 0; i < 4; i++) {
        if (!d->map && *a[i]) {
            if (RAY_IS_ERR(*a[i])) ray_error_free(*a[i]); else ray_release(*a[i]);
        }
        *a[i] = NULL;
    }
}

/* The arrays of `n_keys` keys in `n_groups` groups and a table of `cap`
 * slots.  Each is allocated at the capacity the in-memory build ends with
 * (gkeys and offs sized for the keys and cut to the groups when that pays,
 * hb_trim), so a region written in place holds the bytes a heap-built
 * index persists. */
static bool hb_dst_open(hb_dst_t* d, int8_t aw, int64_t n_keys, int64_t n_groups, uint64_t cap) {
    size_t es = (size_t)ray_elem_size(aw);
    int64_t gcap = hb_cut(n_groups, n_keys, 8) ? n_groups : n_keys;
    int64_t ocap = hb_cut(n_groups + 1, n_keys + 1, es) ? n_groups + 1 : n_keys + 1;
    int64_t rcap = n_keys > 0 ? n_keys : 1;
    if (gcap < 1) gcap = 1;
    if (!d->map) {
        d->table = ray_vec_new(aw, (int64_t)cap);
        d->gkeys = ray_vec_new(RAY_I64, gcap);
        d->offs  = ray_vec_new(aw, ocap);
        d->rows  = ray_vec_new(aw, rcap);
        if (!d->table || RAY_IS_ERR(d->table) || !d->gkeys || RAY_IS_ERR(d->gkeys) ||
            !d->offs || RAY_IS_ERR(d->offs) || !d->rows || RAY_IS_ERR(d->rows)) {
            hb_dst_drop(d);
            return false;
        }
        d->table->len = (int64_t)cap;
        d->gkeys->len = n_groups;
        d->offs->len  = n_groups + 1;
        d->rows->len  = n_keys;
        return true;
    }
    int64_t tb = IDX_ALIGN32(32 + (int64_t)cap * (int64_t)es);
    int64_t gb = IDX_ALIGN32(32 + n_groups * 8);
    int64_t ob = IDX_ALIGN32(32 + (n_groups + 1) * (int64_t)es);
    int64_t rb = IDX_ALIGN32(32 + n_keys * (int64_t)es);
    d->base = d->map(d->ctx, IDX_HEAD_BYTES + tb + gb + ob + rb);
    if (!d->base) { d->err = RAY_ERR_IO; return false; }
    d->zeroed = true;
    uint8_t* at = d->base + IDX_HEAD_BYTES;
    d->table = hb_region_vec(at, aw, (int64_t)cap, (int64_t)cap); at += tb;
    d->gkeys = hb_region_vec(at, RAY_I64, n_groups, gcap);        at += gb;
    d->offs  = hb_region_vec(at, aw, n_groups + 1, ocap);         at += ob;
    d->rows  = hb_region_vec(at, aw, n_keys, rcap);
    return true;
}

/* The slot table, filled as the groups come in group order: each group in
 * the first free slot from its home.  Homes ascend with the group number,
 * so this is one forward sweep; the run that passes the last slot goes on
 * from slot 0 once every group is in (hb_sweep_finish). */
typedef struct { uint64_t cap; int shift; int64_t next, wrap; bool zeroed; } hb_sweep_t;

static void hb_sweep_init(hb_sweep_t* w, uint64_t cap, bool zeroed) {
    w->cap = cap; w->shift = __builtin_clzll(cap - 1);
    w->next = 0; w->wrap = -1; w->zeroed = zeroed;
}

/* Groups [g_lo, g_hi); false when interrupted. */
static bool hb_sweep(hb_sweep_t* w, ray_t* table, const int64_t* gk, int64_t g_lo, int64_t g_hi,
                     ray_pool_t* pool) {
    for (int64_t g = g_lo; g < g_hi && w->wrap < 0; g++) {
        if (RAY_UNLIKELY(((g - g_lo) & 0xFFFFF) == 0xFFFFF && hb_stopped(pool))) return false;
        int64_t home = (int64_t)(mix64((uint64_t)gk[g]) >> w->shift);
        int64_t s = home > w->next ? home : w->next;
        if (s >= (int64_t)w->cap) { w->wrap = g; break; }
        if (!w->zeroed) hb_zero(table, w->next, s);
        hx_set(table, s, g + 1);
        w->next = s + 1;
    }
    return true;
}

static void hb_sweep_finish(hb_sweep_t* w, ray_t* table, int64_t n_groups) {
    if (!w->zeroed) hb_zero(table, w->next, (int64_t)w->cap);
    if (w->wrap < 0) return;
    for (int64_t s = 0, g = w->wrap; g < n_groups; g++) {     /* the run that wrapped */
        while (hx_get(table, s) != 0) s++;
        hx_set(table, s, g + 1);
    }
}

/* The end of the batch of partitions that starts at `p`: as many as fit
 * `batch_rows` (at least one) and the batch's task slots. */
static int64_t hb_batch_end(const hash_bld_t* h, int64_t p, int64_t max_batch, int64_t batch_rows) {
    int64_t q = p, br = 0;
    do { br += h->part_off[q + 1] - h->part_off[q]; q++; }
    while (q < h->n_part && q - p < max_batch &&
           br + h->part_off[q + 1] - h->part_off[q] <= batch_rows);
    return q;
}

/* Dedupe (or count) the partitions [p, q); false when interrupted or out of
 * memory. */
static bool hb_dedupe_batch(hash_bld_t* h, ray_pool_t* pool, bool par, int64_t p, int64_t q) {
    h->b_lo = p;
    if (par && q - p > 1) ray_pool_dispatch_n(pool, hb_dedupe, h, (uint32_t)(q - p));
    else for (int64_t i = 0; i < q - p; i++) hb_dedupe(h, 0, i, i + 1);
    return !hb_stopped(pool) && !atomic_load_explicit(&h->oom, memory_order_relaxed);
}

/* Debug builds: the row count past which row ids are 64-bit, lowered by
 * RAY_HASH_WIDE_ROWS so the wide layout runs on small columns in tests. */
static int64_t hb_wide_rows(void) {
#if defined(DEBUG)
    const char* e = getenv("RAY_HASH_WIDE_ROWS");
    if (e && *e) { long long x = strtoll(e, NULL, 10); if (x >= 0) return x; }
#endif
    return (int64_t)UINT32_MAX;
}

static int hash_build_part(ray_t* v, hb_dst_t* d, uint64_t* mask_out,
                           int64_t* n_keys_out, int64_t* n_groups_out, ray_hash_trace_t* tr) {
    int64_t n = v->len;
    ray_pool_t* pool = ray_pool_get();
    bool par = ray_pool_par_dispatch_ok(pool, n, 1 << 16);
    int64_t workers = par ? (int64_t)ray_pool_total_workers(pool) : 1;

    /* Rows of a batch: the random-access working set within the budget. */
    int64_t budget = ray_heap_anon_watermark() / 4;
    if (budget < (INT64_C(16) << 20)) budget = INT64_C(16) << 20;
    int64_t batch_rows = budget / HB_ROW_BYTES;
    int64_t part_rows = batch_rows / workers;
    if (part_rows > HB_PART_ROWS) part_rows = HB_PART_ROWS;
    if (part_rows < 4096) part_rows = 4096;

    hash_bld_t h;
    memset(&h, 0, sizeof(h));
    h.v = v; h.base = (const uint8_t*)ray_data(v); h.n = n;
    h.wide = n > hb_wide_rows();
    h.n_tasks = par ? workers * 4 : 1;
    if (h.n_tasks > HB_MAX_TASKS) h.n_tasks = HB_MAX_TASKS;
    h.n_part = 2;
    while (((par && h.n_part < workers * 4) || h.n_part * part_rows < n) &&
           h.n_part < HB_MAX_PARTS)
        h.n_part <<= 1;
    h.part_shift = 64;
    for (int64_t q = h.n_part; q > 1; q >>= 1) h.part_shift--;

    int8_t aw = h.wide ? RAY_I64 : RAY_I32;
    int64_t es = h.wide ? 8 : 4;
    size_t cnt_b = (size_t)h.n_tasks * (size_t)h.n_part * sizeof(int64_t);
    int64_t n_keys = 0, n_groups = 0, ng_run = 0, kw_done = 0;
    int64_t max_batch = h.n_part < workers * 4 ? h.n_part : workers * 4;
    h.part_cap0 = batch_rows;
    bool ok = false, known = false, one = false;
    uint64_t cap = 0;
    hb_sweep_t sw;
    memset(&sw, 0, sizeof(sw));
    ray_hash_mark_t tm = tr ? ray_hash_trace_mark() : (ray_hash_mark_t){0};
    int64_t colb = n * (int64_t)ray_sym_elem_size(v->type, v->attrs);
    h.cnt      = (int64_t*)ray_alloc_raw(cnt_b);
    h.part_off = (int64_t*)ray_alloc_raw((size_t)(h.n_part + 1) * sizeof(int64_t));
    h.part     = (hb_part_t*)ray_calloc_raw((size_t)max_batch * sizeof(hb_part_t));
    if (!h.cnt || !h.part_off || !h.part) goto done;
    memset(h.cnt, 0, cnt_b);

    /* 1: bucket the key words and row ids by partition */
    if (par) ray_pool_dispatch_n(pool, hb_count, &h, (uint32_t)h.n_tasks);
    else     hb_count(&h, 0, 0, 1);
    if (tr) { ray_hash_trace_add(tr, RAY_HXT_COUNT, tm, colb); tm = ray_hash_trace_mark(); }
    if (hb_stopped(pool)) goto done;
    {
        int64_t run = 0;
        for (int64_t p = 0; p < h.n_part; p++) {
            h.part_off[p] = run;
            for (int64_t t = 0; t < h.n_tasks; t++) {
                int64_t c = h.cnt[t * h.n_part + p];
                h.cnt[t * h.n_part + p] = run;
                run += c;
            }
        }
        h.part_off[h.n_part] = run;
        n_keys = run;
    }
    h.kw  = (uint64_t*)ray_alloc_raw((size_t)(n_keys > 0 ? n_keys : 1) * sizeof(uint64_t));
    h.rid = ray_alloc_raw((size_t)(n_keys > 0 ? n_keys : 1) * (size_t)es);
    if (!h.kw || !h.rid) goto done;
    if (par) ray_pool_dispatch_n(pool, hb_bucket, &h, (uint32_t)h.n_tasks);
    else     hb_bucket(&h, 0, 0, 1);
    if (tr) { ray_hash_trace_add(tr, RAY_HXT_BUCKET, tm, colb + n_keys * (8 + es)); tm = ray_hash_trace_mark(); }
    if (hb_stopped(pool)) goto done;

    /* 2: the group count before any array, so each is allocated — or laid
     * out in the persisted region — once, at its final size, and written
     * once, front to back.  One batch: its dedupe gives the count.  Several,
     * into a region: each partition's groups are counted first (one more
     * read of the key words, where the arrays would otherwise go through
     * memory at the key count's size and be copied into the file).  Several,
     * in memory: the group arrays are sized for the keys and cut after. */
    one = hb_batch_end(&h, 0, max_batch, batch_rows) >= h.n_part;
    if (one) {
        if (!hb_dedupe_batch(&h, pool, par, 0, h.n_part)) goto done;
        for (int64_t i = 0; i < h.n_part; i++) n_groups += h.part[i].ng;
        known = true;
    } else if (d->map) {
        h.part_ng = (int64_t*)ray_calloc_raw((size_t)h.n_part * sizeof(int64_t));
        if (!h.part_ng) goto done;
        h.counting = true;
        for (int64_t p = 0, q; p < h.n_part; p = q) {
            q = hb_batch_end(&h, p, max_batch, batch_rows);
            if (!hb_dedupe_batch(&h, pool, par, p, q)) goto done;
        }
        h.counting = false;
        for (int64_t p = 0; p < h.n_part; p++) n_groups += h.part_ng[p];
        known = true;
        if (tr) { ray_hash_trace_add(tr, RAY_HXT_DISTINCT, tm, n_keys * 8); tm = ray_hash_trace_mark(); }
    }
    if (known) {
        cap = next_pow2((uint64_t)(n_groups < 4 ? 8 : 2 * n_groups));
        if (cap < 8) cap = 8;
        if (!hb_dst_open(d, aw, n_keys, n_groups, cap)) goto done;
        hb_sweep_init(&sw, cap, d->zeroed);
    } else {
        d->gkeys = ray_vec_new(RAY_I64, n_keys > 0 ? n_keys : 1);
        d->offs  = ray_vec_new(aw, n_keys + 1);
        d->rows  = ray_vec_new(aw, n_keys > 0 ? n_keys : 1);
        if (!d->gkeys || RAY_IS_ERR(d->gkeys) || !d->offs || RAY_IS_ERR(d->offs) ||
            !d->rows || RAY_IS_ERR(d->rows)) goto done;
    }
    h.gk = (int64_t*)ray_data(d->gkeys); h.offs = d->offs; h.rows = d->rows;

    /* 3: partitions in batches: dedupe, store, and the batch's groups into
     * the slot table while they are at hand */
    for (int64_t p = 0, q; p < h.n_part; p = q) {
        q = one ? h.n_part : hb_batch_end(&h, p, max_batch, batch_rows);
        if (!one && !hb_dedupe_batch(&h, pool, par, p, q)) goto done;
        int64_t g_lo = ng_run;
        for (int64_t i = 0; i < q - p; i++) { h.part[i].g0 = ng_run; ng_run += h.part[i].ng; }
        if (par && q - p > 1) ray_pool_dispatch_n(pool, hb_emit, &h, (uint32_t)(q - p));
        else for (int64_t i = 0; i < q - p; i++) hb_emit(&h, 0, i, i + 1);
        /* an interrupted dispatch skips tasks: their partitions are still
         * held and their outputs unwritten */
        for (int64_t i = 0; i < q - p; i++) hb_part_free(&h.part[i]);
        if (hb_stopped(pool)) goto done;
        if (known && !hb_sweep(&sw, d->table, h.gk, g_lo, ng_run, pool)) goto done;
        /* The batch's key words and row ids are not read again: past the
         * watermark their pages leave the spill files now instead of being
         * written back, and make room for the arrays still to come. */
        ray_raw_discard(h.kw, (size_t)kw_done * 8, (size_t)h.part_off[q] * 8);
        ray_raw_discard(h.rid, (size_t)(kw_done * es), (size_t)(h.part_off[q] * es));
        kw_done = h.part_off[q];
    }
    if (known && ng_run != n_groups) goto done;   /* the counts disagree: never */
    n_groups = ng_run;
    hx_set(d->offs, n_groups, n_keys);
    d->gkeys->len = n_groups; d->offs->len = n_groups + 1; d->rows->len = n_keys;
    ray_free_raw(h.kw);  h.kw = NULL;
    ray_free_raw(h.rid); h.rid = NULL;
    if (tr) {
        ray_hash_trace_add(tr, RAY_HXT_GROUPS, tm, n_keys * (8 + es) + n_groups * 8 +
                           (n_groups + 1) * es + n_keys * es + (known ? (int64_t)cap * es : 0));
        tm = ray_hash_trace_mark();
    }

    /* 4: the slot table, unless swept batch by batch above */
    if (!known) {
        cap = next_pow2((uint64_t)(n_groups < 4 ? 8 : 2 * n_groups));
        if (cap < 8) cap = 8;
        d->table = ray_vec_new(aw, (int64_t)cap);
        if (!d->table || RAY_IS_ERR(d->table)) goto done;
        d->table->len = (int64_t)cap;
        hb_sweep_init(&sw, cap, false);
        if (!hb_sweep(&sw, d->table, h.gk, 0, n_groups, pool)) goto done;
    }
    hb_sweep_finish(&sw, d->table, n_groups);
    *mask_out = cap - 1;
    ok = true;

done:
    if (h.part)
        for (int64_t i = 0; i < max_batch; i++) hb_part_free(&h.part[i]);
    ray_free_raw(h.cnt); ray_free_raw(h.part_off); ray_free_raw(h.part);
    ray_free_raw(h.kw);  ray_free_raw(h.rid); ray_free_raw(h.part_ng);
    if (!ok) {
        hb_dst_drop(d);
        return -1;
    }
    if (!known) {
        ray_t *g0 = d->gkeys, *o0 = d->offs;
        d->gkeys = hb_trim(d->gkeys, n_groups, n_keys);
        d->offs  = hb_trim(d->offs, n_groups + 1, n_keys + 1);
        if (tr) {
            int64_t mv = n_groups * 8 + (int64_t)cap * es;   /* the sweep */
            if (d->gkeys != g0) mv += 2 * n_groups * 8;
            if (d->offs != o0)  mv += 2 * (n_groups + 1) * es;
            ray_hash_trace_add(tr, RAY_HXT_TABLE, tm, mv);
        }
    }
    if (tr) { tr->n_keys = n_keys; tr->n_groups = n_groups; }
    *n_keys_out = n_keys; *n_groups_out = n_groups;
    return 1;
}

/* A hash index over v's values, not attached: the RAY_INDEX block, or an
 * error ("oom", "cancel").  v may carry an index of its own (it occupies
 * aux bytes 0-7, which no read below touches). */
static ray_t* hash_build_block(ray_t* v) {
    bool bytes = hash_byte_keyed(v->type);
    /* GUID: every row is a key, the zero guid included.  `find` and `in`
     * compare guid cells by their bytes, so a zero cell matches a zero cell
     * whichever vector carries HAS_NULLS (find_guid, in_guid); the index
     * answers the same way. */
    bool skip_nulls = (v->type != RAY_GUID);

    int64_t n = v->len;
    ray_t* table = NULL;
    uint64_t mask = 0;
    if (!bytes) {
        hb_dst_t d;
        memset(&d, 0, sizeof(d));
        uint64_t pm = 0;
        int64_t pk = 0, pn = 0;
        if (hash_build_part(v, &d, &pm, &pk, &pn, NULL) < 0)
            return hb_stopped(ray_pool_get()) ? ray_error("cancel", "interrupted")
                                              : ray_error("oom", NULL);
        ray_t* idx = ray_index_alloc(RAY_IDX_HASH, v->type, n);
        if (!idx || RAY_IS_ERR(idx)) {
            hb_dst_drop(&d);
            return idx ? idx : ray_error("oom", NULL);
        }
        ray_index_t* ix = ray_index_payload(idx);
        ix->u.hash.table    = d.table;
        ix->u.hash.gkeys    = d.gkeys;
        ix->u.hash.offs     = d.offs;
        ix->u.hash.rows     = d.rows;
        ix->u.hash.mask     = pm;
        ix->u.hash.n_keys   = pk;
        ix->u.hash.n_groups = pn;
        ix->u.hash.order_sym = -1;
        ix->markers |= RAY_MARK_HASH_HIGH;
        return idx;
    }
    /* STR / GUID: a serial walk, groups numbered by first occurrence.
     * Build-time capacity: sized by rows for O(1) inserts. */
    uint64_t bcap = next_pow2((uint64_t)(n < 4 ? 8 : 2 * n));
    if (bcap < 8) bcap = 8;
    /* the rows themselves fit; a table whose bytes a size_t can't hold (a
     * 32-bit target) does not */
    if (bcap > SIZE_MAX / sizeof(int64_t)) return ray_error("oom", NULL);
    uint64_t bmask = bcap - 1;

    ray_t* btab_hdr = NULL;
    ray_t* rgid_hdr = NULL;
    ray_t* gfirst_hdr = NULL;
    int64_t* btab = (int64_t*)scratch_alloc(&btab_hdr,
                                            (size_t)bcap * sizeof(int64_t));
    int64_t* rgid = (int64_t*)scratch_alloc(&rgid_hdr,
                        (size_t)(n > 0 ? n : 1) * sizeof(int64_t));
    /* First row of each group, for the payload compare on a word hit. */
    int64_t* gfirst = (int64_t*)scratch_alloc(&gfirst_hdr,
                        (size_t)(n > 0 ? n : 1) * sizeof(int64_t));
    ray_t* gkeys = ray_vec_new(RAY_I64, n > 0 ? n : 1);   /* worst case: all distinct */
    if (!btab || !rgid || !gfirst || !gkeys || RAY_IS_ERR(gkeys)) {
        scratch_free(btab_hdr);
        scratch_free(rgid_hdr);
        scratch_free(gfirst_hdr);
        if (gkeys && !RAY_IS_ERR(gkeys)) ray_release(gkeys);
        return ray_error("oom", NULL);
    }
    memset(btab, 0, (size_t)bcap * sizeof(int64_t));
    int64_t* gk = (int64_t*)ray_data(gkeys);

    const uint8_t* base = (const uint8_t*)ray_data(v);
    int64_t n_keys = 0, n_groups = 0;

    for (int64_t i = 0; i < n; i++) {
        if (RAY_UNLIKELY((i & 0xFFFF) == 0 && ray_interrupted())) {
            scratch_free(btab_hdr);
            scratch_free(rgid_hdr);
            scratch_free(gfirst_hdr);
            ray_release(gkeys);
            return ray_error("cancel", "interrupted");
        }
        if (skip_nulls && ray_vec_is_null(v, i)) { rgid[i] = -1; continue; }
        int64_t kw = (int64_t)hash_row_key_word(v, base, i);
        uint64_t slot = mix64((uint64_t)kw) & bmask;
        for (;;) {
            int64_t gp1 = btab[slot];
            if (gp1 == 0) {
                btab[slot] = n_groups + 1;
                gk[n_groups] = kw;
                gfirst[n_groups] = i;
                rgid[i] = n_groups;
                n_groups++;
                break;
            }
            /* A word hit is only a group hit when the bytes agree. */
            if (gk[gp1 - 1] == kw && hash_rows_eq(v, gfirst[gp1 - 1], i)) {
                rgid[i] = gp1 - 1;
                break;
            }
            slot = (slot + 1) & bmask;
        }
        n_keys++;
    }
    scratch_free(btab_hdr);
    scratch_free(gfirst_hdr);
    gkeys->len = n_groups;

    /* CSR slices: counting pass over rgid.  offs doubles as the fill
     * cursor; the shift-back restores the slice bounds. */
    ray_t* offs = ray_vec_new(RAY_I64, n_groups + 1);
    ray_t* rows = ray_vec_new(RAY_I64, n_keys > 0 ? n_keys : 1);
    if (!offs || RAY_IS_ERR(offs) || !rows || RAY_IS_ERR(rows)) {
        scratch_free(rgid_hdr);
        ray_release(gkeys);
        if (offs && !RAY_IS_ERR(offs)) ray_release(offs);
        if (rows && !RAY_IS_ERR(rows)) ray_release(rows);
        return ray_error("oom", NULL);
    }
    offs->len = n_groups + 1;
    rows->len = n_keys;
    int64_t* of = (int64_t*)ray_data(offs);
    int64_t* rw = (int64_t*)ray_data(rows);
    memset(of, 0, (size_t)(n_groups + 1) * sizeof(int64_t));
    for (int64_t i = 0; i < n; i++) {
        if (RAY_UNLIKELY((i & 0xFFFF) == 0 && ray_interrupted()))
            goto hash_cancel_csr;
        if (rgid[i] >= 0) of[rgid[i] + 1]++;
    }
    for (int64_t g = 0; g < n_groups; g++) {
        if (RAY_UNLIKELY((g & 0xFFFF) == 0 && ray_interrupted()))
            goto hash_cancel_csr;
        of[g + 1] += of[g];
    }
    for (int64_t i = 0; i < n; i++) {
        if (RAY_UNLIKELY((i & 0xFFFF) == 0 && ray_interrupted()))
            goto hash_cancel_csr;
        if (rgid[i] >= 0) rw[of[rgid[i]]++] = i;
    }
    for (int64_t g = n_groups; g > 0; g--) {
        if (RAY_UNLIKELY((g & 0xFFFF) == 0 && ray_interrupted()))
            goto hash_cancel_csr;
        of[g] = of[g - 1];
    }
    of[0] = 0;
    scratch_free(rgid_hdr);

    /* Attached/persisted bucket table: sized by DISTINCT keys. */
    uint64_t cap = next_pow2((uint64_t)(n_groups < 4 ? 8 : 2 * n_groups));
    if (cap < 8) cap = 8;
    mask = cap - 1;
    table = ray_vec_new(RAY_I64, (int64_t)cap);
    if (!table || RAY_IS_ERR(table)) {
        ray_release(gkeys); ray_release(offs); ray_release(rows);
        return table ? table : ray_error("oom", NULL);
    }
    table->len = (int64_t)cap;
    int64_t* tbl = (int64_t*)ray_data(table);
    memset(tbl, 0, (size_t)cap * sizeof(int64_t));
    for (int64_t g = 0; g < n_groups; g++) {
        if (RAY_UNLIKELY((g & 0xFFFF) == 0 && ray_interrupted())) {
            ray_release(table); ray_release(gkeys);
            ray_release(offs);  ray_release(rows);
            return ray_error("cancel", "interrupted");
        }
        uint64_t slot = mix64((uint64_t)gk[g]) & mask;
        while (tbl[slot] != 0) slot = (slot + 1) & mask;
        tbl[slot] = g + 1;
    }

    ray_t* idx = ray_index_alloc(RAY_IDX_HASH, v->type, n);
    if (!idx || RAY_IS_ERR(idx)) {
        ray_release(table); ray_release(gkeys);
        ray_release(offs);  ray_release(rows);
        return idx ? idx : ray_error("oom", NULL);
    }
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.hash.table    = table;
    ix->u.hash.gkeys    = gkeys;
    ix->u.hash.offs     = offs;
    ix->u.hash.rows     = rows;
    ix->u.hash.mask     = mask;
    ix->u.hash.n_keys   = n_keys;
    ix->u.hash.n_groups = n_groups;
    ix->u.hash.order_sym = -1;
    hx_narrow_payload(ix);

    return idx;

hash_cancel_csr:
    scratch_free(rgid_hdr);
    ray_release(gkeys);
    ray_release(offs);
    ray_release(rows);
    return ray_error("cancel", "interrupted");
}

ray_t* ray_index_attach_hash(ray_t** vp) {
    /* allow_str / allow_guid: keyed on a byte hash with payload-verified
     * compares; allow_sym: RAY_SYM uses domain ids. */
    ray_t* v = prepare_attach_ex(vp, "hash", true, true, true);
    if (RAY_IS_ERR(v)) return v;
    ray_t* idx = hash_build_block(v);
    if (!idx || RAY_IS_ERR(idx)) return idx ? idx : ray_error("oom", NULL);
    return attach_finalize(v, idx);
}

static ray_t* hash_index_copy(const ray_index_t* sx);

ray_t* ray_index_hash_rebuild(ray_t* v) {
    if (!v || RAY_IS_ERR(v) || ray_index_kind(v) != RAY_IDX_HASH) return NULL;
    const ray_index_t* ox = ray_index_payload(v->index);
    /* A delta is folded on a private copy: one pass over the rows, no
     * rehash.  The copy keeps the saved aux, attrs and markers. */
    if (ray_index_hash_delta_rows(ox) > 0 && ox->built_for_len == v->len) {
        ray_t* c = hash_index_copy(ox);
        if (!c) return NULL;
        if (!hx_fold(ray_index_payload(c), false)) { ray_release(c); return NULL; }
        return c;
    }
    ray_t* idx = hash_build_block(v);
    if (!idx || RAY_IS_ERR(idx)) { if (idx) ray_error_free(idx); return NULL; }
    ray_index_t* nx = ray_index_payload(idx);
    /* the column's own aux and null hint, as the attached index saved them */
    memcpy(nx->saved_aux, ox->saved_aux, 16);
    nx->saved_attrs = ox->saved_attrs;
    nx->markers |= (uint8_t)(ox->markers & RAY_MARK_UNIQUE);
    return idx;
}


typedef struct { int64_t first, g; } hx_first_t;
static int hx_first_cmp(const void* a, const void* b) {
    int64_t x = ((const hx_first_t*)a)->first, y = ((const hx_first_t*)b)->first;
    return x < y ? -1 : x > y;
}

bool ray_index_hash_legacy(const ray_index_t* ix, ray_t** table, ray_t** gkeys,
                           ray_t** offs, ray_t** rows) {
    *table = *gkeys = *offs = *rows = NULL;
    /* a writer folds a delta first (ray_index_hash_rebuild) */
    if (!ix || ix->kind != RAY_IDX_HASH || ray_index_hash_delta_rows(ix) > 0) return false;
    const ray_t *t = ix->u.hash.table, *gk = ix->u.hash.gkeys, *of = ix->u.hash.offs, *rw = ix->u.hash.rows;
    if (!t || RAY_IS_ERR(t) || !gk || RAY_IS_ERR(gk) || !of || RAY_IS_ERR(of) || !rw || RAY_IS_ERR(rw))
        return false;
    int64_t ng = ix->u.hash.n_groups, nk = ix->u.hash.n_keys;
    uint64_t mask = ix->u.hash.mask;
    if (t->type == RAY_I64 && of->type == RAY_I64 && rw->type == RAY_I64 &&
        !(ix->markers & RAY_MARK_HASH_HIGH)) {
        /* the generation-1 layout already: shared */
        ray_retain((ray_t*)t); ray_retain((ray_t*)gk); ray_retain((ray_t*)of); ray_retain((ray_t*)rw);
        *table = (ray_t*)t; *gkeys = (ray_t*)gk; *offs = (ray_t*)of; *rows = (ray_t*)rw;
        return true;
    }
    /* Renumber the groups by first occurrence (the generation-1 builders'
     * numbering: a group's rows ascend, so its first row is rows[offs[g]]),
     * then lay the slot table out in that order under the low-bits rule. */
    ray_t* ord_hdr = NULL;
    hx_first_t* ord = (hx_first_t*)scratch_alloc(&ord_hdr, (size_t)(ng > 0 ? ng : 1) * sizeof(hx_first_t));
    ray_t* nt = ray_vec_new(RAY_I64, (int64_t)(mask + 1));
    ray_t* ngk = ray_vec_new(RAY_I64, ng > 0 ? ng : 1);
    ray_t* nof = ray_vec_new(RAY_I64, ng + 1);
    ray_t* nrw = ray_vec_new(RAY_I64, nk > 0 ? nk : 1);
    bool ok = ord && nt && !RAY_IS_ERR(nt) && ngk && !RAY_IS_ERR(ngk) &&
              nof && !RAY_IS_ERR(nof) && nrw && !RAY_IS_ERR(nrw);
    if (ok) {
        const int64_t* g0 = (const int64_t*)ray_data((ray_t*)gk);
        for (int64_t g = 0; g < ng; g++) {
            int64_t o = hx_get(of, g);
            ord[g].first = o < hx_get(of, g + 1) ? hx_get(rw, o) : INT64_MAX;
            ord[g].g = g;
        }
        if (ng > 1) qsort(ord, (size_t)ng, sizeof *ord, hx_first_cmp);
        int64_t* td = (int64_t*)ray_data(nt);
        int64_t* gd = (int64_t*)ray_data(ngk);
        int64_t* od = (int64_t*)ray_data(nof);
        int64_t* rd = (int64_t*)ray_data(nrw);
        memset(td, 0, (size_t)(mask + 1) * sizeof(int64_t));
        int64_t at = 0;
        for (int64_t i = 0; i < ng; i++) {
            int64_t g = ord[i].g;
            gd[i] = g0[g];
            od[i] = at;
            for (int64_t r = hx_get(of, g); r < hx_get(of, g + 1); r++) rd[at++] = hx_get(rw, r);
            uint64_t sl = mix64((uint64_t)gd[i]) & mask;
            while (td[sl] != 0) sl = (sl + 1) & mask;
            td[sl] = i + 1;
        }
        od[ng] = at;
        nt->len = (int64_t)(mask + 1); ngk->len = ng; nof->len = ng + 1; nrw->len = nk;
    }
    scratch_free(ord_hdr);
    if (ok) { *table = nt; *gkeys = ngk; *offs = nof; *rows = nrw; return true; }
    ray_t* v[4] = { nt, ngk, nof, nrw };
    for (int i = 0; i < 4; i++)
        if (v[i]) { if (RAY_IS_ERR(v[i])) ray_error_free(v[i]); else ray_release(v[i]); }
    return false;
}

ray_err_t ray_index_hash_build_region(ray_t* v, ray_index_region_fn map, void* ctx,
                                      ray_hash_trace_t* tr) {
    if (!v || RAY_IS_ERR(v) || !map) return RAY_ERR_DOMAIN;
    if (!ray_is_vec(v) || (v->attrs & RAY_ATTR_SLICE) ||
        (numeric_elem_size(v->type) == 0 && v->type != RAY_SYM))
        return RAY_ERR_NYI;
    hb_dst_t d;
    memset(&d, 0, sizeof(d));
    d.map = map; d.ctx = ctx;
    uint64_t mask = 0;
    int64_t n_keys = 0, n_groups = 0;
    if (hash_build_part(v, &d, &mask, &n_keys, &n_groups, tr) < 0)
        return d.err != RAY_OK ? d.err
             : hb_stopped(ray_pool_get()) ? RAY_ERR_CANCEL : RAY_ERR_OOM;
    /* The head as ray_index_attach_hash fills it: the parent's aux and
     * HAS_NULLS snapshot — the aux it had before any index of its own, which
     * an attach drops first. */
    ray_index_t ix;
    memset(&ix, 0, sizeof(ix));
    ix.kind = RAY_IDX_HASH;
    ix.parent_type = v->type;
    ix.built_for_len = v->len;
    ix.markers = RAY_MARK_HASH_HIGH;
    bool has_ix = (v->attrs & RAY_ATTR_HAS_INDEX) && v->index && !RAY_IS_ERR(v->index);
    memcpy(ix.saved_aux, has_ix ? ray_index_payload(v->index)->saved_aux : v->aux, 16);
    ix.saved_attrs = v->attrs & RAY_ATTR_HAS_NULLS;
    /* UNIQUE rides on the root the caller attached, as in the in-memory
     * attach (a property of the values, so of any re-keying of them). */
    if (has_ix) ix.markers |= ray_index_payload(v->index)->markers & RAY_MARK_UNIQUE;
    ix.u.hash.table     = d.table;
    ix.u.hash.gkeys     = d.gkeys;
    ix.u.hash.offs      = d.offs;
    ix.u.hash.rows      = d.rows;
    ix.u.hash.mask      = mask;
    ix.u.hash.n_keys    = n_keys;
    ix.u.hash.n_groups  = n_groups;
    ix.u.hash.order_sym = -1;
    idx_inline_head(d.base, &ix);
    return RAY_OK;
}

/* --------------------------------------------------------------------------
 * Hash-index point-lookup probe — public entry point for the eq-filter
 * fast path (ray_index_hash_eq_rowsel).
 *
 * Callers present the index with an int64 key; we mix64 it with the
 * same hash the builder used, walk the bucket chain, collect matches,
 * and emit a ray_rowsel sized for O(matches) memory (no intermediate
 * row-wide BOOL pred vec).
 *
 * Type matrix.  An index built on column type T accepts a key only
 * when T's storage width covers it without truncation — i.e. asking
 * for `u8_col == 300` would never match, so we fail eligibility and
 * the caller falls back to the scan (which folds out-of-range via
 * fp_fold_t).  Float keys are not supported here — equality on
 * F32/F64 has NaN / -0 semantics the unfused engine handles. */

static int hash_key_in_range(int8_t t, int64_t k) {
    switch (t) {
    case RAY_BOOL: case RAY_U8:        return k >= 0 && k <= UINT8_MAX;
    case RAY_I16:                      return k >= INT16_MIN && k <= INT16_MAX;
    case RAY_I32: case RAY_DATE:
    case RAY_TIME:                     return k >= INT32_MIN && k <= INT32_MAX;
    case RAY_I64:
    case RAY_TIMESPAN: case RAY_TIMESTAMP:                return 1;
    case RAY_SYM:                      return k >= 0; /* domain id; non-neg guaranteed by resolve */
    default:                           return 0;
    }
}

/* Read row `i` of a numeric column as int64 for equality compare. */
static int64_t hash_col_read_i64(const uint8_t* base, int8_t t, int64_t i) {
    int es;
    switch (t) {
    case RAY_BOOL: case RAY_U8:        es = 1; break;
    case RAY_I16:                      es = 2; break;
    case RAY_I32: case RAY_DATE:
    case RAY_TIME:                     es = 4; break;  /* TIME is 4-byte int32 */
    case RAY_I64:
    case RAY_TIMESPAN: case RAY_TIMESTAMP:                es = 8; break;
    default:                           return 0;
    }
    switch (es) {
    case 1:  return (int64_t)base[i];
    case 2:  { int16_t v; memcpy(&v, base + i*2, 2); return (int64_t)v; }
    case 4:  { int32_t v; memcpy(&v, base + i*4, 4); return (int64_t)v; }
    default: { int64_t v; memcpy(&v, base + i*8, 8); return v;          }
    }
}

/* Mirror numeric_key_word for an int64 key probed against a column of
 * element size `es`: the canonical hash input is the raw bit pattern of
 * the storage width.  We zero-extend U8/BOOL and sign-extend others up
 * to int64; mix64 then folds them — the builder did the same per row. */
static uint64_t hash_key_bits(int es, int64_t key) {
    switch (es) {
    case 1:  return (uint64_t)(uint8_t)key;
    case 2:  return (uint64_t)(int64_t)(int16_t)key;
    case 4:  return (uint64_t)(int64_t)(int32_t)key;
    default: return (uint64_t)key;
    }
}

/* Validate eligibility and resolve `key` to its GROUP id.
 * On a valid index with no such key leaves *gid = -1 (provably absent) so
 * the caller can short-circuit; returns NULL only on ineligibility. */
static ray_index_t* hash_probe_setup(ray_t* col, int64_t key,
                                     int64_t* gid) {
    *gid = -1;
    if (!col || RAY_IS_ERR(col) || !ray_is_vec(col)) return NULL;
    if (!(col->attrs & RAY_ATTR_HAS_INDEX) || !col->index) return NULL;
    ray_index_t* ix = ray_index_payload(col->index);
    if (ix->kind != RAY_IDX_HASH) return NULL;
    if (ix->built_for_len != col->len) return NULL;
    if (!hash_key_in_range(col->type, key)) return NULL;
    /* Hash builders omit null rows. A zero-symbol probe must use the scan
     * path, which also handles indexes persisted before this convention. */
    if (col->type == RAY_SYM && key == 0) return NULL;
    /* SYM ids are valid probe keys (non-negative domain ids); all other
     * non-numeric types are rejected by hash_key_in_range above. */
    if (col->type != RAY_SYM && numeric_elem_size(col->type) == 0) return NULL;
    if (!ix->u.hash.table || !ix->u.hash.gkeys ||
        !ix->u.hash.offs  || !ix->u.hash.rows) return NULL;

    /* SYM: hash the domain id directly (mirrors the builder's cast to uint64_t).
     * Numeric: fold through the storage width to match the builder's
     * numeric_key_word.  gkeys stores exactly these canonical values, so the
     * slot walk compares i64s — no column reads. */
    int64_t kw = (col->type == RAY_SYM)
        ? key
        : (int64_t)hash_key_bits(numeric_elem_size(col->type), key);
    uint64_t slot = hx_home(ix, mix64((uint64_t)kw));
    const ray_t* tab = ix->u.hash.table;
    const int64_t* gk  = (const int64_t*)ray_data(ix->u.hash.gkeys);
    for (;;) {
        int64_t gp1 = hx_get(tab, slot);
        if (gp1 == 0) break;                 /* key absent */
        if (gk[gp1 - 1] == kw) { *gid = gp1 - 1; break; }
        slot = (slot + 1) & ix->u.hash.mask;
    }
    return ix;
}

/* STR twin of hash_probe_setup: the key is the needle's bytes.  Walks the
 * bucket table on the byte-hash word and confirms each word hit against the
 * payload of the group's first row (rows[offs[gid]]) — a distinct string with
 * the same word is a different group further along the chain. */
static ray_index_t* hash_probe_setup_str(ray_t* col, const char* p, size_t l,
                                         int64_t* gid) {
    *gid = -1;
    if (!col || RAY_IS_ERR(col) || !ray_is_vec(col) || col->type != RAY_STR) return NULL;
    if (!(col->attrs & RAY_ATTR_HAS_INDEX) || !col->index) return NULL;
    ray_index_t* ix = ray_index_payload(col->index);
    if (ix->kind != RAY_IDX_HASH) return NULL;
    if (ix->built_for_len != col->len) return NULL;
    if (!ix->u.hash.table || !ix->u.hash.gkeys ||
        !ix->u.hash.offs  || !ix->u.hash.rows) return NULL;

    int64_t kw = (int64_t)str_key_word(p, l);
    uint64_t slot = hx_home(ix, mix64((uint64_t)kw));
    const ray_t* tab = ix->u.hash.table;
    const int64_t* gk  = (const int64_t*)ray_data(ix->u.hash.gkeys);
    const ray_t* ofv = ix->u.hash.offs;
    const ray_t* rwv = ix->u.hash.rows;
    for (;;) {
        int64_t gp1 = hx_get(tab, slot);
        if (gp1 == 0) break;                 /* key absent */
        if (gk[gp1 - 1] == kw &&
            str_row_eq_bytes(col, hx_get(rwv, hx_get(ofv, gp1 - 1)), p, l)) { *gid = gp1 - 1; break; }
        slot = (slot + 1) & ix->u.hash.mask;
    }
    return ix;
}

/* GUID twin of hash_probe_setup_str: the key is the needle's 16 bytes,
 * confirmed against the group's first row. */
static ray_index_t* hash_probe_setup_guid(ray_t* col, const uint8_t* p, int64_t* gid) {
    *gid = -1;
    if (!col || RAY_IS_ERR(col) || !ray_is_vec(col) || col->type != RAY_GUID) return NULL;
    if (!(col->attrs & RAY_ATTR_HAS_INDEX) || !col->index) return NULL;
    ray_index_t* ix = ray_index_payload(col->index);
    if (ix->kind != RAY_IDX_HASH) return NULL;
    if (ix->built_for_len != col->len) return NULL;
    if (!ix->u.hash.table || !ix->u.hash.gkeys ||
        !ix->u.hash.offs  || !ix->u.hash.rows) return NULL;

    int64_t kw = (int64_t)guid_key_word(p);
    uint64_t slot = hx_home(ix, mix64((uint64_t)kw));
    const ray_t* tab = ix->u.hash.table;
    const int64_t* gk  = (const int64_t*)ray_data(ix->u.hash.gkeys);
    const ray_t* ofv = ix->u.hash.offs;
    const ray_t* rwv = ix->u.hash.rows;
    for (;;) {
        int64_t gp1 = hx_get(tab, slot);
        if (gp1 == 0) break;                 /* key absent */
        if (gk[gp1 - 1] == kw &&
            guid_row_eq_bytes(col, hx_get(rwv, hx_get(ofv, gp1 - 1)), p)) { *gid = gp1 - 1; break; }
        slot = (slot + 1) & ix->u.hash.mask;
    }
    return ix;
}

/* v1 routing eligibility — structural gate shared by every consult function.
 * Checks that col is a flat (non-parted, non-MAPCOMMON) vector carrying a
 * fresh index of the requested kind.  Does NOT gate on HAS_NULLS: hash and
 * bloom indexes skip null rows during build, so probing a null-bearing column
 * is correct (the chain simply won't surface null-row matches).  Callers that
 * must exclude null-bearing columns for semantic reasons (sort perm, range
 * scan) should add their own HAS_NULLS check.
 *
 * A hash carrying a delta (RAY_MARK_HASH_DELTA) is as fresh as any: every
 * consult reads a key's rows through hx_gsize / hx_gcopy / hx_gview. */
static bool idx_fresh_any(ray_t* col, ray_idx_kind_t kind) {
    if (!col || RAY_IS_ERR(col)) return false;
    if (RAY_IS_PARTED(col->type) || col->type == RAY_MAPCOMMON) return false;
    if (!ray_index_has(col)) return false;
    ray_index_t* ix = ray_index_payload(col->index);
    return ix->kind == (uint8_t)kind && ix->built_for_len == col->len;
}

static bool idx_fresh(ray_t* col, ray_idx_kind_t kind) {
    return idx_fresh_any(col, kind);
}

bool ray_index_hash_has_delta(const ray_t* col) {
    return col && !RAY_IS_ERR(col) && ray_index_kind((ray_t*)col) == RAY_IDX_HASH &&
           ray_index_hash_delta_rows(ray_index_payload(col->index)) > 0;
}

/* The freshness a find / in / dict probe of `col`'s hash needs — the key's
 * first row, or its presence, both in the CSR.  SYM and GUID probes are sound beside null rows (a nonzero SYM id; GUID
 * cells compare by their bytes), every other type wants a null-free
 * column. */
static bool idx_find_fresh(ray_t* col) {
    if (!idx_fresh_any(col, RAY_IDX_HASH)) return false;
    return col->type == RAY_SYM || col->type == RAY_GUID || !ray_vec_has_nulls(col);
}

/* v1 routing gate for the NEW consult paths: like idx_fresh but also
 * excludes null-bearing columns.  A sort perm now orders nulls FIRST on
 * ascending, agreeing with null-as-minimum rather than contradicting it
 * — but a perm built before that and persisted still carries nulls last,
 * and none of the new consults model either placement in v1.
 * (The pre-existing hash-eq probe keeps bare idx_fresh: its builder
 * skips null rows, making null-bearing probes structurally correct.) */
static bool idx_fresh_nonull(ray_t* col, ray_idx_kind_t kind) {
    if (!idx_fresh(col, kind)) return false;
    if (col->type == RAY_SYM) {
        ray_index_t* ix = ray_index_payload(col->index);
        /* Builders already counted non-null rows. Keep admission O(1)
         * instead of rescanning the column on each indexed lookup. */
        if (kind == RAY_IDX_HASH)
            return ix->u.hash.rows &&
                   ix->u.hash.rows->len + ray_index_hash_delta_rows(ix) == col->len;
        if (kind == RAY_IDX_BLOOM) return ix->u.bloom.n_keys == col->len;
        if (kind == RAY_IDX_ZONE) return ix->u.zone.n_nulls == 0;
        if (kind == RAY_IDX_PART) return true; /* builder rejects nulls */
    }
    return !ray_vec_has_nulls(col);
}

/* --------------------------------------------------------------------------
 * Zone-index all/none classification
 * -------------------------------------------------------------------------- */

/* One zone decision text for ray_index_zone_class and its directory twin
 * ray_enc_zone_class. */
#define ZONE_CLASSIFY(mn, mx, key) do {                                \
    switch (cmp_op) {                                                  \
    case OP_EQ:                                                        \
        if ((key) < (mn) || (key) > (mx)) return RAY_ZONE_NONE;       \
        if ((mn) == (mx) && (mn) == (key)) return RAY_ZONE_ALL;       \
        break;                                                         \
    case OP_NE:                                                        \
        if ((mn) == (mx) && (mn) == (key)) return RAY_ZONE_NONE;      \
        if ((key) < (mn) || (key) > (mx)) return RAY_ZONE_ALL;        \
        break;                                                         \
    case OP_LT:                                                        \
        if ((mx) <  (key)) return RAY_ZONE_ALL;                        \
        if ((mn) >= (key)) return RAY_ZONE_NONE;                       \
        break;                                                         \
    case OP_LE:                                                        \
        if ((mx) <= (key)) return RAY_ZONE_ALL;                        \
        if ((mn) >  (key)) return RAY_ZONE_NONE;                       \
        break;                                                         \
    case OP_GT:                                                        \
        if ((mn) >  (key)) return RAY_ZONE_ALL;                        \
        if ((mx) <= (key)) return RAY_ZONE_NONE;                       \
        break;                                                         \
    case OP_GE:                                                        \
        if ((mn) >= (key)) return RAY_ZONE_ALL;                        \
        if ((mx) <  (key)) return RAY_ZONE_NONE;                       \
        break;                                                         \
    }                                                                  \
} while (0)

/* Classify (col cmp_op key) using the zone index min/max for O(1) decision.
 * Integer family (BOOL/U8/I16/I32/I64/DATE/TIME/TIMESTAMP) uses key_i and
 * the zone's min_i/max_i; float family (F32/F64) uses key_f and min_f/max_f.
 * NaN key_f → UNKNOWN immediately (NaN comparison is the null-aware kernel's
 * business).  Returns UNKNOWN when not eligible (no zone, stale, null-bearing,
 * or unsupported type). */
ray_zone_class_t ray_index_zone_class(ray_t* col, uint16_t cmp_op,
                                      int64_t key_i, double key_f) {
    if (!idx_fresh_nonull(col, RAY_IDX_ZONE)) return RAY_ZONE_UNKNOWN;
    ray_index_t* ix = ray_index_payload(col->index);

    /* Dispatch to integer or float path based on column type. */
    bool is_float = (col->type == RAY_F32 || col->type == RAY_F64);
    bool is_int   = !is_float && (numeric_elem_size(col->type) > 0);
    if (!is_float && !is_int) return RAY_ZONE_UNKNOWN;

    if (is_float && isnan(key_f)) return RAY_ZONE_UNKNOWN;

    if (is_int)   { ZONE_CLASSIFY(ix->u.zone.min_i, ix->u.zone.max_i, key_i); }
    else          { ZONE_CLASSIFY(ix->u.zone.min_f, ix->u.zone.max_f, key_f); }

    return RAY_ZONE_UNKNOWN;
}

/* ---- Directory twins (P2) ----
 * A single-file generation-2 column is answered from its directory, unless
 * the shape uses its recorded HASH, SORT, BLOOM or PART: then from the
 * index its materialization attaches (exec.c, idx_enc_from_dir and the
 * idx_enc_*_uses_index pairs).  The materialization synthesizes a ZONE / CHUNK_ZONE
 * from the directory (enc_synth_zone / enc_synth_chunk_zone,
 * src/store/enccol.c); these answer what the synthesized zone would, from
 * the same entries, without decoding. */
static ray_enccol_t* enc_zone_col(ray_t* encv, uint8_t kind) {
    if (!encv || RAY_IS_ERR(encv) || encv->type != RAY_ENCCOL) return NULL;
    ray_enccol_t* e = ray_enccol_of(encv);
    if (!e || e->kind != RAY_ENCCOL_SINGLE || e->hdr.index_kind != kind) return NULL;
    return e;
}
static double enc_dbl(int64_t b) { double d; memcpy(&d, &b, 8); return d; }

ray_zone_class_t ray_enc_zone_class(ray_t* encv, uint16_t cmp_op, int64_t key_i, double key_f) {
    ray_enccol_t* e = enc_zone_col(encv, RAY_IDX_ZONE);
    if (!e || ray_enccol_null_count(e) != 0) return RAY_ZONE_UNKNOWN;       /* idx_fresh_nonull */
    bool is_float = (e->type == RAY_F32 || e->type == RAY_F64);
    bool is_int   = !is_float && (numeric_elem_size(e->type) > 0);
    if (!is_float && !is_int) return RAY_ZONE_UNKNOWN;
    if (is_float && isnan(key_f)) return RAY_ZONE_UNKNOWN;
    /* enc_synth_zone: the chunks with statistics, first of ties; 0/0 when none */
    bool have = false;
    int64_t mn = 0, mx = 0;
    for (int64_t c = 0; c < e->n_chunks; c++) {
        ray_enc_chunk_stat_t st; ray_enccol_chunk_stat(e, c, &st);
        if (!st.has_minmax) continue;
        bool lt = is_float ? enc_dbl(st.min) < enc_dbl(mn) : st.min < mn;
        bool gt = is_float ? enc_dbl(st.max) > enc_dbl(mx) : st.max > mx;
        if (!have || lt) mn = st.min;
        if (!have || gt) mx = st.max;
        have = true;
    }
    if (is_int) { ZONE_CLASSIFY(mn, mx, key_i); }
    else        { double fmn = enc_dbl(mn), fmx = enc_dbl(mx); ZONE_CLASSIFY(fmn, fmx, key_f); }
    return RAY_ZONE_UNKNOWN;
}

#undef ZONE_CLASSIFY

/* qsort comparator: ascending int64 row ids, used by the rowsel
 * builder to put matches into per-segment order. */
static int hash_match_cmp_i64(const void* a, const void* b) {
    int64_t x = *(const int64_t*)a;
    int64_t y = *(const int64_t*)b;
    return (x > y) - (x < y);
}

/* Build a rowsel block from a SORTED ascending array of matching row ids
 * over a column of n rows.  Returns fresh rowsel (rc=1) or NULL on OOM.
 * mcnt==0 yields a valid all-NONE rowsel, NOT NULL — NULL means "no fast
 * path" to every consumer (idxop.h contract). */
static inline __attribute__((always_inline))
ray_t* rowsel_sorted_body(int64_t n, ray_idx_rows_t ids, int64_t mcnt) {
    ray_t* block = ray_rowsel_new(n, mcnt, mcnt);
    if (!block) return NULL;

    uint32_t n_segs = ray_rowsel_meta(block)->n_segs;
    uint8_t*  seg_flags   = ray_rowsel_flags(block);
    uint32_t* seg_offsets = ray_rowsel_offsets(block);
    uint16_t* idx_arr     = ray_rowsel_idx(block);

    /* All segments default to NONE; the loop below flips MIX where
     * a match lands.  ray_alloc does NOT zero the data area
     * (only the 32-byte header), so explicit init is required. */
    memset(seg_flags, RAY_SEL_NONE, (size_t)n_segs);
    /* seg_offsets is built by linear sweep below — initialize to a
     * sentinel that the sweep will overwrite. */
    /* (no memset needed; the sweep writes every entry [0..n_segs]) */

    /* Classify-then-emit sweep over the sorted matches.  For each
     * segment, first COUNT its matches by advancing mi without writing
     * anything, then classify and emit:
     *   - NONE: no matches — nothing stored.
     *   - ALL:  whole segment matched — no idx[] entries, cum unchanged,
     *           so seg_offsets[s+1] == seg_offsets[s] (rowsel.h contract;
     *           consumers iterate ALL segments densely and never read
     *           idx[] for them).
     *   - MIX:  re-walk [mi0, mi) and write morsel-local indices at
     *           idx_arr[cum..], then advance cum.
     * The previous sweep wrote idx entries while counting and tried to
     * "roll back" ALL segments with `cum -= pc` — but cum had never been
     * advanced for the segment, so the uint32 cursor wrapped and every
     * subsequent idx_arr write landed out of bounds. */
    int64_t mi = 0;
    uint32_t cum = 0;
    for (uint32_t s = 0; s < n_segs; s++) {
        seg_offsets[s] = cum;
        int64_t seg_start = (int64_t)s * RAY_MORSEL_ELEMS;
        int64_t seg_end   = seg_start + RAY_MORSEL_ELEMS;
        if (seg_end > n) seg_end = n;
        int64_t mi0 = mi;
        while (mi < mcnt && ray_idx_rows_at(ids, mi) < seg_end) mi++;
        int64_t pc = mi - mi0;
        if (pc == 0) continue;                 /* NONE — preset by memset */
        if (pc == seg_end - seg_start) {
            seg_flags[s] = RAY_SEL_ALL;        /* zero idx[] entries */
        } else {
            seg_flags[s] = RAY_SEL_MIX;
            for (int64_t i = mi0; i < mi; i++)
                idx_arr[cum + (uint32_t)(i - mi0)] =
                    (uint16_t)(ray_idx_rows_at(ids, i) - seg_start);
            cum += (uint32_t)pc;
        }
    }
    seg_offsets[n_segs] = cum;
    /* meta->total_pass is already mcnt (set by ray_rowsel_new): ALL-segment
     * rows still count as passing.  idx space was sized for mcnt entries,
     * so when ALL segments exist the tail [cum, mcnt) is unused slack —
     * harmless; ray_rowsel_new only uses idx_count for allocation sizing. */

    return block;
}
static ray_t* rowsel_from_sorted_ids(int64_t n, const int64_t* ids, int64_t mcnt) {
    return rowsel_sorted_body(n, (ray_idx_rows_t){ ids, false }, mcnt);
}
static ray_t* rowsel_from_sorted_rows(int64_t n, ray_idx_rows_t ids, int64_t mcnt) {
    return ids.narrow ? rowsel_sorted_body(n, (ray_idx_rows_t){ ids.p, true }, mcnt)
                      : rowsel_sorted_body(n, (ray_idx_rows_t){ ids.p, false }, mcnt);
}

/* Public wrapper: build an all-NONE rowsel for n rows.  Returns NULL on OOM. */
ray_t* ray_index_empty_rowsel(int64_t n) {
    return rowsel_from_sorted_ids(n, NULL, 0);
}

/* The rowsel of group `gid`'s rows over a column of n rows: its CSR slice
 * fed directly, or, with delta rows, slice and chain copied out first.
 * NULL on OOM. */
static ray_t* hx_group_rowsel(const ray_index_t* ix, int64_t n, int64_t gid) {
    if (hx_dcount(ix, gid, NULL) == 0) {
        const ray_t* ofv = ix->u.hash.offs;
        return rowsel_from_sorted_rows(n, hx_rows(ix->u.hash.rows, hx_get(ofv, gid)),
                                       hx_get(ofv, gid + 1) - hx_get(ofv, gid));
    }
    ray_t* hdr = NULL;
    int64_t* ids = (int64_t*)scratch_alloc(&hdr, (size_t)hx_gsize(ix, gid) * sizeof(int64_t));
    if (!ids) return NULL;
    int64_t m = hx_gcopy(ix, gid, ids);
    ray_t* sel = rowsel_from_sorted_ids(n, ids, m);
    scratch_free(hdr);
    return sel;
}

ray_t* ray_index_hash_eq_rowsel(ray_t* col, int64_t key) {
    /* Sanity precheck — idx_fresh validates parted/nulls/kind/staleness;
     * hash_probe_setup below also validates key-range, elem-size, and
     * payload pointers, so these checks are complementary. */
    if (!idx_fresh(col, RAY_IDX_HASH)) return NULL;
    int64_t gid = -1;
    ray_index_t* ix = hash_probe_setup(col, key, &gid);
    if (!ix) return NULL;

    int64_t n = col->len;
    if (gid < 0)   /* provably absent → O(1) all-NONE rowsel */
        return rowsel_from_sorted_ids(n, NULL, 0);

    /* CSR: the group's row ids are one contiguous ascending slice — feed
     * it to the rowsel builder directly.  Group size is known up front;
     * a dense key (where the SIMD scan would win) returns NULL with zero
     * wasted work instead of the chain-walk budget the old layout needed. */
    int64_t gsz = hx_gsize(ix, gid);
    if (gsz > 64 && gsz > (n >> 3))
        return NULL;   /* dense: fall through to the scan path */

    return hx_group_rowsel(ix, n, gid);
}

ray_t* ray_index_hash_eq_str_rowsel(ray_t* col, const char* p, size_t l) {
    if (!col || RAY_IS_ERR(col) || col->type != RAY_STR || !p) return NULL;
    /* "" is the STR null, whose rows the builder leaves out: the scan
     * selects them.  Any other needle never matches a null row, so a
     * null-bearing column is probed as SYM is with a nonzero key. */
    if (l == 0 || !idx_fresh(col, RAY_IDX_HASH)) return NULL;
    int64_t gid = -1;
    ray_index_t* ix = hash_probe_setup_str(col, p, l, &gid);
    if (!ix) return NULL;
    int64_t n = col->len;
    if (gid < 0) return rowsel_from_sorted_ids(n, NULL, 0);
    int64_t gsz = hx_gsize(ix, gid);
    if (gsz > 64 && gsz > (n >> 3))
        return NULL;   /* dense: the scan wins, as for ray_index_hash_eq_rowsel */
    return hx_group_rowsel(ix, n, gid);
}

/* The all-zero GUID is the GUID null.  The builder keeps null GUID rows in
 * the index (it groups cells by their bytes), but a where: never selects a
 * null row for == or in (exec_in masks them), so a null needle takes the
 * scan; any other needle never matches a null row. */
static bool guid_bytes_null(const uint8_t* p) {
    static const uint8_t z[16] = {0};
    return memcmp(p, z, 16) == 0;
}

ray_t* ray_index_hash_eq_guid_rowsel(ray_t* col, const uint8_t* p) {
    if (!col || RAY_IS_ERR(col) || col->type != RAY_GUID || !p) return NULL;
    if (guid_bytes_null(p) || !idx_fresh(col, RAY_IDX_HASH)) return NULL;
    int64_t gid = -1;
    ray_index_t* ix = hash_probe_setup_guid(col, p, &gid);
    if (!ix) return NULL;
    int64_t n = col->len;
    if (gid < 0) return rowsel_from_sorted_ids(n, NULL, 0);
    int64_t gsz = hx_gsize(ix, gid);
    if (gsz > 64 && gsz > (n >> 3))
        return NULL;   /* dense: the scan wins, as for ray_index_hash_eq_rowsel */
    return hx_group_rowsel(ix, n, gid);
}

static _Atomic(uint64_t) g_enc_hash_probes;   /* test hook */
uint64_t ray_enc_hash_test_probes(void) { return atomic_load_explicit(&g_enc_hash_probes, memory_order_relaxed); }

static int64_t ehp_at(const uint8_t* b, int64_t off, int64_t i) {
    int64_t x;
    memcpy(&x, b + off + i * 8, 8);
    return x;
}

/* An equality on a single-file generation-2 column with a recorded HASH:
 * the stored region is probed where it is mapped, as the builder laid it
 * out (ray_enc_index_write), and the group's rows become the selection. The
 * region is the file we wrote; it is read as written, not re-validated. */
int ray_enc_hash_eq_rowsel(ray_t* encv, int64_t key, ray_t** sel, ray_t** err) {
    *sel = NULL; *err = NULL;
    ray_enccol_t* e = ray_enccol_of(encv);
    if (!e || e->kind != RAY_ENCCOL_SINGLE || e->synthetic || e->hdr.index_kind != RAY_IDX_HASH) return 0;
    const int8_t t = e->type;
    const int64_t len = e->len;
    if (!hash_key_in_range(t, key) || (t == RAY_SYM && key == 0)) return 0;
    if (t != RAY_SYM && numeric_elem_size(t) == 0) return 0;
    const uint8_t* b = e->base + e->hdr.index_off;
    ray_enc_idx_hash_t h;
    memcpy(&h, b + 16, sizeof h);                   /* the root's kind arguments */
    /* the builder's canonical key word and home slot (hash_probe_setup;
     * a region holds the low-bits home rule, ray_enc_index_write) */
    const int64_t kw = t == RAY_SYM ? key : (int64_t)hash_key_bits(numeric_elem_size(t), key);
    uint64_t slot = mix64((uint64_t)kw) & h.mask;
    int64_t gid = -1;
    for (;;) {
        int64_t gp1 = ehp_at(b, h.table, (int64_t)slot);
        if (gp1 == 0) break;
        if (ehp_at(b, h.gkeys, gp1 - 1) == kw) { gid = gp1 - 1; break; }
        slot = (slot + 1) & h.mask;
    }
    if (gid < 0) {
        *sel = rowsel_from_sorted_ids(len, NULL, 0);
        if (!*sel) { *err = ray_error("oom", NULL); return -1; }
        atomic_fetch_add_explicit(&g_enc_hash_probes, 1, memory_order_relaxed);
        return 1;
    }
    const int64_t o0 = ehp_at(b, h.offs, gid), o1 = ehp_at(b, h.offs, gid + 1);
    const int64_t gsz = o1 - o0;
    if (gsz > 64 && gsz > (len >> 3)) return 0;     /* dense: the scan answers */
    ray_t* ids_hdr = NULL;
    int64_t* ids = (int64_t*)scratch_alloc(&ids_hdr, (size_t)gsz * sizeof(int64_t));
    if (!ids) { *err = ray_error("oom", NULL); return -1; }
    memcpy(ids, b + h.rows + o0 * 8, (size_t)gsz * 8);
    *sel = rowsel_from_sorted_ids(len, ids, gsz);
    scratch_free(ids_hdr);
    if (!*sel) { *err = ray_error("oom", NULL); return -1; }
    atomic_fetch_add_explicit(&g_enc_hash_probes, 1, memory_order_relaxed);
    return 1;
}

static int cmp_i64_plain(const void* a, const void* b);

/* ---- STR on a mapped region ----
 *
 * A generation-2 STR column with a recorded HASH: the region holds each
 * group's byte-hash word (str_key_word), so a needle's word walks it as an
 * integer key walks ray_enc_hash_eq_rowsel's.  A word hit is confirmed
 * against the bytes of the group's first row, read as that one cell
 * (ray_enccol_str_cell_eq): no vector is decoded, the column is never
 * materialized. */

/* The region of `encv` when it is a single-file STR column with a HASH. */
static ray_enccol_t* enc_str_hash_col(ray_t* encv, const uint8_t** b, ray_enc_idx_hash_t* h) {
    ray_enccol_t* e = ray_enccol_of(encv);
    if (!e || e->kind != RAY_ENCCOL_SINGLE || e->synthetic || e->hdr.index_kind != RAY_IDX_HASH ||
        e->type != RAY_STR) return NULL;
    *b = e->base + e->hdr.index_off;
    memcpy(h, *b + 16, sizeof *h);
    return e;
}

/* The group of the needle p[0..l) in the region: its id, -1 when absent,
 * -2 on a failed read (*err set). */
static int64_t enc_str_hash_gid(ray_t* encv, const uint8_t* b, const ray_enc_idx_hash_t* h,
                                const char* p, size_t l, ray_t** err) {
    const int64_t kw = (int64_t)str_key_word(p, l);
    uint64_t slot = mix64((uint64_t)kw) & h->mask;
    for (;;) {
        int64_t gp1 = ehp_at(b, h->table, (int64_t)slot);
        if (gp1 == 0) return -1;
        if (ehp_at(b, h->gkeys, gp1 - 1) == kw) {
            int64_t rid = ehp_at(b, h->rows, ehp_at(b, h->offs, gp1 - 1));
            bool eq = false;
            ray_t* e2 = ray_enccol_str_cell_eq(ray_enccol_of(encv), rid, p, l, &eq);
            if (e2) { *err = e2; return -2; }
            if (eq) return gp1 - 1;
        }
        slot = (slot + 1) & h->mask;
    }
}

int ray_enc_hash_eq_str_rowsel(ray_t* encv, const char* p, size_t l, ray_t** sel, ray_t** err) {
    *sel = NULL; *err = NULL;
    const uint8_t* b = NULL;
    ray_enc_idx_hash_t h;
    ray_enccol_t* e = enc_str_hash_col(encv, &b, &h);
    if (!e || !p || l == 0) return 0;            /* "": the null rows the hash leaves out */
    const int64_t len = e->len;
    int64_t gid = enc_str_hash_gid(encv, b, &h, p, l, err);
    if (gid == -2) return -1;
    if (gid < 0) {
        *sel = rowsel_from_sorted_ids(len, NULL, 0);
        if (!*sel) { *err = ray_error("oom", NULL); return -1; }
        atomic_fetch_add_explicit(&g_enc_hash_probes, 1, memory_order_relaxed);
        return 1;
    }
    const int64_t o0 = ehp_at(b, h.offs, gid), o1 = ehp_at(b, h.offs, gid + 1);
    const int64_t gsz = o1 - o0;
    if (gsz > 64 && gsz > (len >> 3)) return 0;     /* dense: the scan answers */
    ray_t* ids_hdr = NULL;
    int64_t* ids = (int64_t*)scratch_alloc(&ids_hdr, (size_t)(gsz > 0 ? gsz : 1) * sizeof(int64_t));
    if (!ids) { *err = ray_error("oom", NULL); return -1; }
    memcpy(ids, b + h.rows + o0 * 8, (size_t)gsz * 8);
    *sel = rowsel_from_sorted_ids(len, ids, gsz);
    scratch_free(ids_hdr);
    if (!*sel) { *err = ray_error("oom", NULL); return -1; }
    atomic_fetch_add_explicit(&g_enc_hash_probes, 1, memory_order_relaxed);
    return 1;
}

int ray_enc_hash_in_str_rowsel(ray_t* encv, ray_t* set_vec, ray_t** sel, ray_t** err) {
    *sel = NULL; *err = NULL;
    const uint8_t* b = NULL;
    ray_enc_idx_hash_t h;
    ray_enccol_t* e = enc_str_hash_col(encv, &b, &h);
    if (!e || !set_vec || RAY_IS_ERR(set_vec) || set_vec->type != RAY_STR) return 0;
    const int64_t len = e->len, m = set_vec->len;
    ray_t* gid_hdr = NULL;
    int64_t* gids = (int64_t*)scratch_alloc(&gid_hdr, (size_t)(m > 0 ? m : 1) * 3 * sizeof(int64_t));
    if (!gids) { *err = ray_error("oom", NULL); return -1; }
    int64_t ng = 0;
    for (int64_t i = 0; i < m; i++) {
        size_t l = 0;
        const char* p = ray_str_vec_get(set_vec, i, &l);
        if (!p || l == 0) { scratch_free(gid_hdr); return 0; }   /* "": the scan */
        int64_t gid = enc_str_hash_gid(encv, b, &h, p, l, err);
        if (gid == -2) { scratch_free(gid_hdr); return -1; }
        if (gid >= 0) gids[ng++] = gid;
    }
    qsort(gids, (size_t)ng, sizeof(int64_t), cmp_i64_plain);
    int64_t w = 0, total = 0;
    for (int64_t i = 0; i < ng; i++) {
        if (w > 0 && gids[i] == gids[w - 1]) continue;
        gids[w++] = gids[i];
        total += ehp_at(b, h.offs, gids[i] + 1) - ehp_at(b, h.offs, gids[i]);
    }
    if (total > 64 && total > (len >> 4)) { scratch_free(gid_hdr); return 0; }   /* dense union */
    ray_t* ids_hdr = NULL;
    int64_t* ids = (int64_t*)scratch_alloc(&ids_hdr, (size_t)(total > 0 ? total : 1) * sizeof(int64_t));
    if (!ids) { scratch_free(gid_hdr); *err = ray_error("oom", NULL); return -1; }
    int64_t k = 0;
    for (int64_t i = 0; i < w; i++) {
        int64_t o0 = ehp_at(b, h.offs, gids[i]), o1 = ehp_at(b, h.offs, gids[i] + 1);
        memcpy(ids + k, b + h.rows + o0 * 8, (size_t)(o1 - o0) * 8);
        k += o1 - o0;
    }
    scratch_free(gid_hdr);
    if (w > 1 && k > 1) qsort(ids, (size_t)k, sizeof(int64_t), hash_match_cmp_i64);
    *sel = rowsel_from_sorted_ids(len, ids, k);
    scratch_free(ids_hdr);
    if (!*sel) { *err = ray_error("oom", NULL); return -1; }
    atomic_fetch_add_explicit(&g_enc_hash_probes, 1, memory_order_relaxed);
    return 1;
}

/* --------------------------------------------------------------------------
 * Hash/part-index IN probe
 *
 * For each unique in-range element of set_vec, walk the hash chain and
 * collect matching row ids into a single shared buffer, then build a
 * rowsel in one pass.
 * -------------------------------------------------------------------------- */

/* Read element i of a set vec (integer-family only) as int64.  Mirrors
 * hash_col_read_i64 but operates on the set_vec type, not the column type. */
static int64_t set_vec_read_i64(const uint8_t* base, int8_t t, int64_t i) {
    switch (t) {
    case RAY_BOOL: case RAY_U8:        return (int64_t)base[i];
    case RAY_I16:  { int16_t v; memcpy(&v, base + i*2, 2); return (int64_t)v; }
    case RAY_I32: case RAY_DATE: case RAY_TIME:
                   { int32_t v; memcpy(&v, base + i*4, 4); return (int64_t)v; }
    case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP:
                   { int64_t v; memcpy(&v, base + i*8, 8); return v; }
    default:       return 0;
    }
}

static int cmp_i64_plain(const void* a, const void* b) {
    int64_t x = *(const int64_t*)a;
    int64_t y = *(const int64_t*)b;
    return (x > y) - (x < y);
}

typedef struct {
    int64_t start;
    int64_t len;
} idx_span_t;

static bool sorted_i64_contains(const int64_t* values, int64_t n,
                                int64_t needle) {
    int64_t lo = 0, hi = n;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        if (values[mid] < needle) lo = mid + 1;
        else hi = mid;
    }
    return lo < n && values[lo] == needle;
}

/* Build a rowsel from sorted, disjoint physical-row spans.  Part indexes
 * already describe matches this way, so keep full morsels as ALL and store
 * row ids only for partial morsels instead of expanding every matching row. */
static ray_t* rowsel_from_sorted_spans(int64_t n, const idx_span_t* spans,
                                       int64_t nspans, int64_t total) {
    if (n < 0 || nspans < 0 || total < 0 || total > n) return NULL;
    if (nspans == 0)
        return rowsel_from_sorted_ids(n, NULL, 0);

    uint32_t nsegs = n > 0
        ? (uint32_t)((n + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS)
        : 0;
    ray_t* pop_hdr = ray_alloc((int64_t)nsegs * (int64_t)sizeof(uint32_t));
    if (!pop_hdr) return NULL;
    uint32_t* pop = (uint32_t*)ray_data(pop_hdr);
    memset(pop, 0, (size_t)nsegs * sizeof(uint32_t));

    int64_t counted = 0;
    int64_t prev_end = 0;
    for (int64_t i = 0; i < nspans; i++) {
        int64_t start = spans[i].start;
        int64_t len = spans[i].len;
        if (start < prev_end || len <= 0 || start < 0 || start > n - len) {
            ray_release(pop_hdr);
            return NULL;
        }
        int64_t end = start + len;
        counted += len;
        prev_end = end;
        uint32_t first = (uint32_t)(start / RAY_MORSEL_ELEMS);
        uint32_t last = (uint32_t)((end - 1) / RAY_MORSEL_ELEMS);
        for (uint32_t s = first; s <= last; s++) {
            int64_t ss = (int64_t)s * RAY_MORSEL_ELEMS;
            int64_t se = ss + RAY_MORSEL_ELEMS;
            if (se > n) se = n;
            int64_t a = start > ss ? start : ss;
            int64_t b = end < se ? end : se;
            pop[s] += (uint32_t)(b - a);
        }
    }
    if (counted != total) {
        ray_release(pop_hdr);
        return NULL;
    }

    int64_t idx_count = 0;
    for (uint32_t s = 0; s < nsegs; s++) {
        int64_t ss = (int64_t)s * RAY_MORSEL_ELEMS;
        int64_t se = ss + RAY_MORSEL_ELEMS;
        if (se > n) se = n;
        if (pop[s] != 0 && pop[s] != (uint32_t)(se - ss))
            idx_count += pop[s];
    }

    ray_t* block = ray_rowsel_new(n, total, idx_count);
    if (!block) {
        ray_release(pop_hdr);
        return NULL;
    }
    uint8_t* flags = ray_rowsel_flags(block);
    uint32_t* offsets = ray_rowsel_offsets(block);
    uint16_t* ids = ray_rowsel_idx(block);
    uint32_t cum = 0;
    for (uint32_t s = 0; s < nsegs; s++) {
        offsets[s] = cum;
        int64_t ss = (int64_t)s * RAY_MORSEL_ELEMS;
        int64_t se = ss + RAY_MORSEL_ELEMS;
        if (se > n) se = n;
        if (pop[s] == 0) flags[s] = RAY_SEL_NONE;
        else if (pop[s] == (uint32_t)(se - ss)) flags[s] = RAY_SEL_ALL;
        else {
            flags[s] = RAY_SEL_MIX;
            cum += pop[s];
        }
    }
    offsets[nsegs] = cum;

    memset(pop, 0, (size_t)nsegs * sizeof(uint32_t));
    for (int64_t i = 0; i < nspans; i++) {
        int64_t start = spans[i].start;
        int64_t end = start + spans[i].len;
        uint32_t first = (uint32_t)(start / RAY_MORSEL_ELEMS);
        uint32_t last = (uint32_t)((end - 1) / RAY_MORSEL_ELEMS);
        for (uint32_t s = first; s <= last; s++) {
            if (flags[s] != RAY_SEL_MIX) continue;
            int64_t ss = (int64_t)s * RAY_MORSEL_ELEMS;
            int64_t se = ss + RAY_MORSEL_ELEMS;
            if (se > n) se = n;
            int64_t a = start > ss ? start : ss;
            int64_t b = end < se ? end : se;
            uint32_t out = offsets[s] + pop[s];
            for (int64_t r = a; r < b; r++)
                ids[out++] = (uint16_t)(r - ss);
            pop[s] += (uint32_t)(b - a);
        }
    }
    ray_release(pop_hdr);
    return block;
}

ray_t* ray_index_part_eq_rowsel(ray_t* col, int64_t key) {
    if (!idx_fresh_nonull(col, RAY_IDX_PART)) return NULL;
    if (col->type == RAY_F32 || col->type == RAY_F64) return NULL;
    if (col->type != RAY_SYM && !hash_key_in_range(col->type, key))
        return rowsel_from_sorted_ids(col->len, NULL, 0);

    ray_index_t* ix = ray_index_payload(col->index);
    ray_t* keys = ix->u.part.keys;
    ray_t* starts = ix->u.part.starts;
    ray_t* lens = ix->u.part.lens;
    int64_t nparts = ix->u.part.n_parts;
    if (!keys || !starts || !lens || keys->len != nparts ||
        starts->len != nparts || lens->len != nparts)
        return NULL;

    const uint8_t* kb = (const uint8_t*)ray_data(keys);
    const int64_t* st = (const int64_t*)ray_data(starts);
    const int64_t* ln = (const int64_t*)ray_data(lens);
    for (int64_t p = 0; p < nparts; p++) {
        int64_t pkey = keys->type == RAY_SYM
            ? ray_read_sym(kb, p, RAY_SYM, keys->attrs)
            : set_vec_read_i64(kb, keys->type, p);
        if (pkey != key) continue;
        /* A direct FILTER rowsel still feeds the generic table compactor.
         * For a dense partition that O(selected rows × columns) gather is
         * slower than the normal predicate scan.  Keep dense partitions on
         * the scan path; the dedicated GROUP BY slice path remains dense-safe
         * because it streams the range directly into its aggregates. */
        if (ln[p] > 64 && ln[p] > (col->len >> 1))
            return NULL;
        idx_span_t span = { .start = st[p], .len = ln[p] };
        return rowsel_from_sorted_spans(col->len, &span, 1, ln[p]);
    }
    return rowsel_from_sorted_ids(col->len, NULL, 0);
}

/* The rowsel of the union of the hash groups `gids[0..ngid)` (distinct,
 * `total` rows between them) over a column of n rows; frees `gid_hdr`, the
 * scratch holding `gids`.  NULL when the union is dense or on OOM. */
static ray_t* hash_in_rowsel_from_gids(ray_index_t* ix, int64_t n, const int64_t* gids,
                                       int64_t ngid, int64_t total, ray_t* gid_hdr) {
    /* Dense union: the SIMD membership scan wins — bail with zero waste.
     * Tighter than the eq probe's n/8: a multi-key union pays an
     * O(m log m) qsort the single-slice path doesn't. */
    if (total > 64 && total > (n >> 4)) {
        scratch_free(gid_hdr);
        return NULL;
    }
    if (total == 0) {
        scratch_free(gid_hdr);
        return rowsel_from_sorted_ids(n, NULL, 0);
    }

    /* Concatenate the groups' ascending slices and sort once — distinct
     * keys → disjoint slices, no duplicate row ids. */
    ray_t* match_hdr = ray_alloc(total * (int64_t)sizeof(int64_t));
    if (!match_hdr) { scratch_free(gid_hdr); return NULL; }
    int64_t* matches = (int64_t*)ray_data(match_hdr);
    int64_t mcnt = 0;
    for (int64_t si = 0; si < ngid; si++) {
        mcnt += hx_gcopy(ix, gids[si], matches + mcnt);
    }
    scratch_free(gid_hdr);
    if (ngid > 1 && mcnt > 1)
        qsort(matches, (size_t)mcnt, sizeof(int64_t), hash_match_cmp_i64);

    ray_t* block = rowsel_from_sorted_ids(n, matches, mcnt);
    ray_release(match_hdr);
    return block;
}

/* ray_index_in_rowsel over a STR column: each distinct non-empty needle of
 * the STR set resolves to its group by its bytes (hash_probe_setup_str).
 * A "" needle (the STR null, whose rows the builder leaves out) declines
 * to the scan. */
static ray_t* str_in_rowsel(ray_t* col, ray_t* set_vec) {
    if (!set_vec || set_vec->type != RAY_STR) return NULL;
    int64_t m = set_vec->len, n = col->len;
    if (m == 0) return rowsel_from_sorted_ids(n, NULL, 0);
    ray_t* gid_hdr = NULL;
    int64_t* gids = (int64_t*)scratch_alloc(&gid_hdr, (size_t)m * sizeof(int64_t));
    if (!gids) return NULL;
    ray_index_t* ix = NULL;
    int64_t ngid = 0;
    for (int64_t i = 0; i < m; i++) {
        size_t l = 0;
        const char* p = ray_str_vec_get(set_vec, i, &l);
        if (!p || l == 0) { scratch_free(gid_hdr); return NULL; }
        int64_t gid = -1;
        ix = hash_probe_setup_str(col, p, l, &gid);
        if (!ix) { scratch_free(gid_hdr); return NULL; }
        if (gid >= 0) gids[ngid++] = gid;
    }
    if (!ix) { scratch_free(gid_hdr); return NULL; }
    /* a needle given twice is one group: its rows once */
    qsort(gids, (size_t)ngid, sizeof(int64_t), cmp_i64_plain);
    int64_t total = 0, w = 0;
    for (int64_t i = 0; i < ngid; i++) {
        if (w > 0 && gids[i] == gids[w - 1]) continue;
        gids[w++] = gids[i];
        total += hx_gsize(ix, gids[i]);
    }
    return hash_in_rowsel_from_gids(ix, n, gids, w, total, gid_hdr);
}

/* ray_index_in_rowsel over a GUID column: each distinct needle of the
 * GUID set resolves to its group by its 16 bytes (hash_probe_setup_guid).
 * A null needle declines to the scan (guid_bytes_null). */
static ray_t* guid_in_rowsel(ray_t* col, ray_t* set_vec) {
    if (!set_vec || RAY_IS_ERR(set_vec) || set_vec->type != RAY_GUID) return NULL;
    int64_t m = set_vec->len, n = col->len;
    if (m == 0) return rowsel_from_sorted_ids(n, NULL, 0);
    const uint8_t* sb = (const uint8_t*)ray_data(set_vec);
    ray_t* gid_hdr = NULL;
    int64_t* gids = (int64_t*)scratch_alloc(&gid_hdr, (size_t)m * sizeof(int64_t));
    if (!gids) return NULL;
    ray_index_t* ix = NULL;
    int64_t ngid = 0;
    for (int64_t i = 0; i < m; i++) {
        if (guid_bytes_null(sb + i * 16)) { scratch_free(gid_hdr); return NULL; }
        int64_t gid = -1;
        ix = hash_probe_setup_guid(col, sb + i * 16, &gid);
        if (!ix) { scratch_free(gid_hdr); return NULL; }
        if (gid >= 0) gids[ngid++] = gid;
    }
    if (!ix) { scratch_free(gid_hdr); return NULL; }
    /* a needle given twice is one group: its rows once */
    qsort(gids, (size_t)ngid, sizeof(int64_t), cmp_i64_plain);
    int64_t total = 0, w = 0;
    for (int64_t i = 0; i < ngid; i++) {
        if (w > 0 && gids[i] == gids[w - 1]) continue;
        gids[w++] = gids[i];
        total += hx_gsize(ix, gids[i]);
    }
    return hash_in_rowsel_from_gids(ix, n, gids, w, total, gid_hdr);
}

ray_t* ray_index_in_rowsel(ray_t* col, ray_t* set_vec) {
    /* Gate: integer-family, SYM, STR or GUID column with a fresh hash/part
     * index.  SYM, STR and GUID needles are never null here (the null
     * symbol, "" and the null GUID take the scan), so a null-bearing column
     * of theirs is probed as it is. */
    ray_idx_kind_t kind = ray_index_kind(col);
    bool byte_or_sym = col && (col->type == RAY_SYM || col->type == RAY_STR ||
                               col->type == RAY_GUID);
    if ((kind != RAY_IDX_HASH && kind != RAY_IDX_PART) ||
        !(byte_or_sym ? idx_fresh(col, kind) : idx_fresh_nonull(col, kind))) return NULL;
    bool col_is_float = (col->type == RAY_F32 || col->type == RAY_F64);
    if (col_is_float) return NULL;
    /* A STR or GUID hash index is keyed on byte hashes — the int64 probes
     * below do not apply: a STR set probes by its bytes (str_in_rowsel), a
     * GUID set by its 16 bytes (guid_in_rowsel). */
    if (col->type == RAY_STR && kind == RAY_IDX_HASH) return str_in_rowsel(col, set_vec);
    if (col->type == RAY_GUID && kind == RAY_IDX_HASH) return guid_in_rowsel(col, set_vec);
    if (hash_byte_keyed(col->type)) return NULL;
    bool col_is_sym = (col->type == RAY_SYM);

    /* set_vec must be a non-atom vec of the matching family: SYM set for a
     * SYM column (each element resolved through the COLUMN's domain — the
     * index is keyed on column-domain ids, and the set may live in a
     * different domain), integer-family set for an integer column. */
    if (!set_vec || RAY_IS_ERR(set_vec) || ray_is_atom(set_vec)) return NULL;
    int8_t st = set_vec->type;
    if (col_is_sym) {
        if (st != RAY_SYM) return NULL;
    } else {
        bool set_is_float = (st == RAY_F32 || st == RAY_F64);
        if (set_is_float) return NULL;
        /* Check set type is integer-family (numeric_elem_size covers all int types) */
        if (numeric_elem_size(st) == 0) return NULL;
        /* A DATE, TIME or TIMESTAMP against another of those types meets it
         * by instant: the set is re-expressed in the column's units below
         * (temporal_recast).  Against any other type it compares by
         * duration (atom_eq), not by payload: leave it to the general route. */
        bool col_point = col->type == RAY_DATE || col->type == RAY_TIME || col->type == RAY_TIMESTAMP;
        bool set_point = st == RAY_DATE || st == RAY_TIME || st == RAY_TIMESTAMP;
        if (col->type != st && (col_point || set_point) && !temporal_cross(col->type, st)) return NULL;
    }

    int64_t set_len = set_vec->len;
    int64_t n       = col->len;

    /* Canonicalize set: copy to int64 scratch, sort, unique, drop
     * out-of-range / domain-absent.  SYM: translate each set symbol to the
     * column's domain id (absent symbol matches no rows — drop it). */
    int64_t* set_scratch = NULL;
    ray_t*   set_hdr     = NULL;
    if (set_len > 0) {
        set_hdr = ray_alloc(set_len * (int64_t)sizeof(int64_t));
        if (!set_hdr) return NULL;
        set_scratch = (int64_t*)ray_data(set_hdr);
        const uint8_t* sb = (const uint8_t*)ray_data(set_vec);
        bool set_temporal = temporal_cross(col->type, st);
        int64_t ulen = 0;
        for (int64_t i = 0; i < set_len; i++) {
            if (col_is_sym) {
                ray_t* s = ray_sym_vec_cell(set_vec, i);
                if (!s) continue;
                int64_t dom_id = ray_sym_vec_lookup(col, ray_str_ptr(s),
                                                    ray_str_len(s));
                if (dom_id == 0 && kind == RAY_IDX_HASH) {
                    ray_release(set_hdr);
                    return NULL; /* null membership needs the scan path */
                }
                if (dom_id >= 0)
                    set_scratch[ulen++] = dom_id;
            } else {
                int64_t v = set_vec_read_i64(sb, st, i);
                if (RAY_UNLIKELY(set_temporal) && !temporal_recast(st, v, col->type, &v)) continue;
                if (hash_key_in_range(col->type, v))
                    set_scratch[ulen++] = v;
            }
        }
        if (ulen == 0) {
            /* All elements out of range / absent — no possible matches. */
            ray_release(set_hdr);
            return rowsel_from_sorted_ids(n, NULL, 0);
        }
        /* Sort and deduplicate. */
        qsort(set_scratch, (size_t)ulen, sizeof(int64_t), cmp_i64_plain);
        int64_t wlen = 1;
        for (int64_t i = 1; i < ulen; i++)
            if (set_scratch[i] != set_scratch[i-1])
                set_scratch[wlen++] = set_scratch[i];
        set_len = wlen;
    } else {
        /* Empty set → all-NONE rowsel. */
        return rowsel_from_sorted_ids(n, NULL, 0);
    }

    if (kind == RAY_IDX_PART) {
        ray_index_t* ix = ray_index_payload(col->index);
        ray_t* keys = ix->u.part.keys;
        ray_t* starts = ix->u.part.starts;
        ray_t* lens = ix->u.part.lens;
        int64_t nparts = ix->u.part.n_parts;
        if (!keys || !starts || !lens || keys->len != nparts ||
            starts->len != nparts || lens->len != nparts) {
            ray_release(set_hdr);
            return NULL;
        }

        ray_t* spans_hdr = ray_alloc(set_len * (int64_t)sizeof(idx_span_t));
        if (!spans_hdr) {
            ray_release(set_hdr);
            return NULL;
        }
        idx_span_t* spans = (idx_span_t*)ray_data(spans_hdr);
        const int64_t* stv = (const int64_t*)ray_data(starts);
        const int64_t* lnv = (const int64_t*)ray_data(lens);
        const uint8_t* kb = (const uint8_t*)ray_data(keys);
        int64_t nspans = 0;
        int64_t total = 0;
        for (int64_t p = 0; p < nparts; p++) {
            int64_t key = col_is_sym
                ? ray_read_sym(kb, p, RAY_SYM, keys->attrs)
                : set_vec_read_i64(kb, keys->type, p);
            if (!sorted_i64_contains(set_scratch, set_len, key)) continue;
            spans[nspans].start = stv[p];
            spans[nspans].len = lnv[p];
            total += lnv[p];
            nspans++;
        }
        ray_release(set_hdr);
        ray_t* block = rowsel_from_sorted_spans(n, spans, nspans, total);
        ray_release(spans_hdr);
        return block;
    }

    /* Resolve every set element to its GROUP up front (i64 compares against
     * gkeys — no column reads), so the union size is known EXACTLY before
     * any collection work: a dense union (where the SIMD membership scan
     * wins) returns NULL with zero waste — no chain-walk budget needed. */
    ray_t* gid_hdr = NULL;
    int64_t* gids = (int64_t*)scratch_alloc(&gid_hdr,
                                            (size_t)set_len * sizeof(int64_t));
    if (!gids) { ray_release(set_hdr); return NULL; }

    int64_t total = 0;
    {
        ray_index_t* ix = ray_index_payload(col->index);
        if (!ix->u.hash.table || !ix->u.hash.gkeys ||
            !ix->u.hash.offs  || !ix->u.hash.rows) {
            scratch_free(gid_hdr);
            ray_release(set_hdr);
            return NULL;
        }
        int es = numeric_elem_size(col->type);
        int64_t ngid = 0;
        for (int64_t si = 0; si < set_len; si++) {
            int64_t key = set_scratch[si];
            int64_t kw = col_is_sym ? key
                                    : (int64_t)hash_key_bits(es, key);
            int64_t gid = -1;
            uint64_t slot = hx_home(ix, mix64((uint64_t)kw));
            const ray_t* tab = ix->u.hash.table;
            const int64_t* gk  = (const int64_t*)ray_data(ix->u.hash.gkeys);
            for (;;) {
                int64_t gp1 = hx_get(tab, slot);
                if (gp1 == 0) break;
                if (gk[gp1 - 1] == kw) { gid = gp1 - 1; break; }
                slot = (slot + 1) & ix->u.hash.mask;
            }
            if (gid >= 0) {
                gids[ngid++] = gid;
                total += hx_gsize(ix, gid);
            }
        }
        set_len = ngid;
    }
    ray_release(set_hdr);
    return hash_in_rowsel_from_gids(ray_index_payload(col->index), n, gids, set_len, total, gid_hdr);
}

/* --------------------------------------------------------------------------
 * Sort-index range probe
 *
 * Binary search over the sort permutation.  Two typed helpers — one for
 * integer-family columns, one for float-family — avoid branching inside the
 * hot search loop.
 *
 * Guard: O(m log m) row-id sort + rowsel build must stay under O(n).
 * Measured break-even on shuffled data is ~0.5-1% selectivity (loses +1.9ms
 * at 1%, wins -7.8ms at 0.1% on 10M rows).  1/128 (~0.78%) keeps the 0.1%
 * win region and rejects the loss region.  Sorted-layout 1% wins are forfeited
 * because the guard is layout-blind (no RAY_ATTR_SORTED signal yet).
 * See bench/bottleneck/idx_route_compare.md ROUND 2 Q1 for the curve.
 * -------------------------------------------------------------------------- */

/* Bail when the qualifying span exceeds len/IDX_RANGE_MAX_FRAC — the
 * O(m log m) row-id sort below must stay under the scan's O(n) cost.
 * 128 (~0.78%) sits just below the ~0.5-1% shuffled-data break-even measured
 * in bench/bottleneck/idx_route_compare.md ROUND 2 Q1. */
#define IDX_RANGE_MAX_FRAC 128

/* Read row rid of an integer-family column as int64. */
static int64_t sort_read_i64(const uint8_t* base, int8_t t, int64_t rid) {
    return hash_col_read_i64(base, t, rid);
}

/* Read row rid of a float-family column as double. */
static double sort_read_f64(const uint8_t* base, int8_t t, int64_t rid) {
    if (t == RAY_F32) {
        float v; memcpy(&v, base + rid * 4, 4); return (double)v;
    }
    double v; memcpy(&v, base + rid * 8, 8); return v;
}

/* Build a rowsel for the contiguous physical-row interval [lo, hi).  Full
 * morsels are represented by an ALL flag and consume no idx[] space; only
 * the two possible boundary morsels contribute local row ids. */
static ray_t* rowsel_from_contiguous_span(int64_t n, int64_t lo, int64_t hi) {
    if (n < 0 || lo < 0 || hi < lo || hi > n) return NULL;

    int64_t total = hi - lo;
    uint32_t n_segs = n > 0
        ? (uint32_t)((n + RAY_MORSEL_ELEMS - 1) / RAY_MORSEL_ELEMS)
        : 0;
    int64_t idx_count = 0;
    for (uint32_t s = 0; s < n_segs; s++) {
        int64_t ss = (int64_t)s * RAY_MORSEL_ELEMS;
        int64_t se = ss + RAY_MORSEL_ELEMS;
        if (se > n) se = n;
        int64_t a = lo > ss ? lo : ss;
        int64_t b = hi < se ? hi : se;
        int64_t pass = b > a ? b - a : 0;
        if (pass > 0 && pass != se - ss) idx_count += pass;
    }

    ray_t* block = ray_rowsel_new(n, total, idx_count);
    if (!block) return NULL;
    uint8_t* flags = ray_rowsel_flags(block);
    uint32_t* offsets = ray_rowsel_offsets(block);
    uint16_t* ids = ray_rowsel_idx(block);
    uint32_t cum = 0;
    for (uint32_t s = 0; s < n_segs; s++) {
        offsets[s] = cum;
        int64_t ss = (int64_t)s * RAY_MORSEL_ELEMS;
        int64_t se = ss + RAY_MORSEL_ELEMS;
        if (se > n) se = n;
        int64_t a = lo > ss ? lo : ss;
        int64_t b = hi < se ? hi : se;
        int64_t pass = b > a ? b - a : 0;
        if (pass == 0) {
            flags[s] = RAY_SEL_NONE;
        } else if (pass == se - ss) {
            flags[s] = RAY_SEL_ALL;
        } else {
            flags[s] = RAY_SEL_MIX;
            for (int64_t r = a; r < b; r++)
                ids[cum++] = (uint16_t)(r - ss);
        }
    }
    offsets[n_segs] = cum;
    return block;
}

/* lower_bound_i: first sorted position pos where value_at(perm[pos]) >= key.
 * Positions in [0, n) are searched; perm is the sort permutation. */
static int64_t sort_lower_i(const int64_t* perm, int64_t n,
                            const uint8_t* base, int8_t t, int64_t key) {
    int64_t lo = 0, hi = n;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        if (sort_read_i64(base, t, perm[mid]) < key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* upper_bound_i: first sorted position pos where value_at(perm[pos]) > key. */
static int64_t sort_upper_i(const int64_t* perm, int64_t n,
                            const uint8_t* base, int8_t t, int64_t key) {
    int64_t lo = 0, hi = n;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        if (sort_read_i64(base, t, perm[mid]) <= key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* lower_bound_f: first position where value >= key (NaN-safe: NaN is > any). */
static int64_t sort_lower_f(const int64_t* perm, int64_t n,
                            const uint8_t* base, int8_t t, double key) {
    int64_t lo = 0, hi = n;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        double v = sort_read_f64(base, t, perm[mid]);
        if (!isnan(v) && v < key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* upper_bound_f: first position where value > key. */
static int64_t sort_upper_f(const int64_t* perm, int64_t n,
                            const uint8_t* base, int8_t t, double key) {
    int64_t lo = 0, hi = n;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        double v = sort_read_f64(base, t, perm[mid]);
        if (!isnan(v) && v <= key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

ray_t* ray_index_range_rowsel(ray_t* col, uint16_t cmp_op,
                              int64_t key_i, double key_f, bool is_float) {
    /* NE = two spans — unsupported. */
    if (cmp_op == OP_NE) return NULL;

    /* Freshness + no-null gate. */
    if (!idx_fresh_nonull(col, RAY_IDX_SORT)) return NULL;

    /* Consistency check: is_float must agree with the column's type family. */
    bool col_is_float = (col->type == RAY_F32 || col->type == RAY_F64);
    if ((bool)is_float != col_is_float) return NULL;

    ray_index_t* ix = ray_index_payload(col->index);
    if (!ix->u.sort.perm) return NULL;

    int64_t n = col->len;
    const int64_t* perm = (const int64_t*)ray_data(ix->u.sort.perm);
    const uint8_t* base = (const uint8_t*)ray_data(col);
    int8_t t = col->type;

    /* Compute [lo, hi) span in sorted order. */
    int64_t lo, hi;
    if (!is_float) {
        int64_t lower = sort_lower_i(perm, n, base, t, key_i);
        int64_t upper = sort_upper_i(perm, n, base, t, key_i);
        switch (cmp_op) {
        case OP_LT: lo = 0;     hi = lower; break;
        case OP_LE: lo = 0;     hi = upper; break;
        case OP_GT: lo = upper; hi = n;     break;
        case OP_GE: lo = lower; hi = n;     break;
        case OP_EQ: lo = lower; hi = upper; break;
        default:    return NULL;
        }
    } else {
        int64_t lower = sort_lower_f(perm, n, base, t, key_f);
        int64_t upper = sort_upper_f(perm, n, base, t, key_f);
        switch (cmp_op) {
        case OP_LT: lo = 0;     hi = lower; break;
        case OP_LE: lo = 0;     hi = upper; break;
        case OP_GT: lo = upper; hi = n;     break;
        case OP_GE: lo = lower; hi = n;     break;
        case OP_EQ: lo = lower; hi = upper; break;
        default:    return NULL;
        }
    }

    int64_t span = hi - lo;
    if (span <= 0) return ray_index_empty_rowsel(n);
    /* Selectivity guard: only worth paying the O(m log m) sort when the
     * span is small relative to the column AND the column is large enough
     * that a scan would be expensive.  Below 64 rows the scan is trivial
     * regardless of selectivity, so skip the guard. */
    if (n >= 64 && span > n / IDX_RANGE_MAX_FRAC) return NULL;

    /* Copy perm[lo..hi) into a scratch buffer, sort ascending, build rowsel. */
    ray_t* scratch = ray_alloc(span * (int64_t)sizeof(int64_t));
    if (!scratch) return NULL;
    int64_t* ids = (int64_t*)ray_data(scratch);
    for (int64_t i = 0; i < span; i++) ids[i] = perm[lo + i];

    if (span > 1)
        qsort(ids, (size_t)span, sizeof(int64_t), hash_match_cmp_i64);

    ray_t* block = rowsel_from_sorted_ids(n, ids, span);
    ray_release(scratch);
    return block;
}

ray_t* ray_sorted_range_rowsel(ray_t* col, uint16_t cmp_op,
                               int64_t key_i, double key_f, bool is_float) {
    if (!col || RAY_IS_ERR(col) || cmp_op == OP_NE) return NULL;
    if (!ray_attr_is_sorted(col) || ray_vec_may_have_nulls(col))
        return NULL;

    bool col_is_float = (col->type == RAY_F32 || col->type == RAY_F64);
    bool col_is_int = col->type == RAY_BOOL || col->type == RAY_U8 ||
                      col->type == RAY_I16 || col->type == RAY_I32 ||
                      col->type == RAY_I64 || col->type == RAY_DATE ||
                      col->type == RAY_TIME || col->type == RAY_TIMESTAMP;
    if (!col_is_float && !col_is_int) return NULL;
    if ((bool)is_float != col_is_float) return NULL;

    int64_t n = col->len;
    const uint8_t* base = (const uint8_t*)ray_data(col);
    int8_t t = col->type;
    int64_t lower = 0, upper = 0;
    if (!is_float) {
        int64_t hi = n;
        while (lower < hi) {
            int64_t mid = lower + (hi - lower) / 2;
            if (sort_read_i64(base, t, mid) < key_i) lower = mid + 1;
            else hi = mid;
        }
        upper = lower;
        hi = n;
        while (upper < hi) {
            int64_t mid = upper + (hi - upper) / 2;
            if (sort_read_i64(base, t, mid) <= key_i) upper = mid + 1;
            else hi = mid;
        }
    } else {
        int64_t hi = n;
        while (lower < hi) {
            int64_t mid = lower + (hi - lower) / 2;
            if (sort_read_f64(base, t, mid) < key_f) lower = mid + 1;
            else hi = mid;
        }
        upper = lower;
        hi = n;
        while (upper < hi) {
            int64_t mid = upper + (hi - upper) / 2;
            if (sort_read_f64(base, t, mid) <= key_f) upper = mid + 1;
            else hi = mid;
        }
    }

    int64_t lo, hi;
    switch (cmp_op) {
    case OP_LT: lo = 0;     hi = lower; break;
    case OP_LE: lo = 0;     hi = upper; break;
    case OP_GT: lo = upper; hi = n;     break;
    case OP_GE: lo = lower; hi = n;     break;
    case OP_EQ: lo = lower; hi = upper; break;
    default: return NULL;
    }
    return rowsel_from_contiguous_span(n, lo, hi);
}

/* --------------------------------------------------------------------------
 * Bloom-index definite-absent probe
 *
 * Builder formula (ray_index_attach_bloom above):
 *   h  = mix64(numeric_key_word(base, type, row))
 *   h1 = h
 *   h2 = mix64(h ^ 0xc6a4a7935bd1e995ULL) | 1ULL   -- ensure odd (double-hashing)
 *   for kk in 0..k-1:
 *       pos = (h1 + kk * h2) & m_mask
 *       bits[pos >> 3] |= 1 << (pos & 7)
 *
 * For an integer key the raw bit representation used by numeric_key_word is:
 *   zero-extend  for U8/BOOL (1-byte storage)
 *   sign-extend  for I16 (2-byte storage)
 *   sign-extend  for I32/DATE/TIME (4-byte storage)
 *   identity     for I64/TIMESTAMP (8-byte storage)
 * which is exactly (uint64_t)(int64_t)key after the appropriate truncation.
 *
 * We derive kbits the same way hash_probe_setup does for the HASH index
 * (see hash_probe_setup, ~line 773), then run the same double-hash probe.
 * -------------------------------------------------------------------------- */

bool ray_index_bloom_absent(ray_t* col, int64_t key) {
    /* idx_fresh_nonull: freshness + kind + no-null gate. */
    if (!idx_fresh_nonull(col, RAY_IDX_BLOOM)) return false;

    /* Integer-family only in v1.  F32/F64 equality has NaN/-0 semantics
     * that the unfused kernel handles; skip bloom for float columns. */
    int8_t t = col->type;
    if (t == RAY_F32 || t == RAY_F64) return false;

    /* Derive kbits: mirror numeric_key_word for an integer scalar key.
     * numeric_key_word uses the raw bit pattern of the storage width; for
     * integer types that means zero-extension (U8/BOOL) or sign-extension
     * (I16/I32/I64 family) to uint64.  No range check needed: an out-of-
     * range key hashes to some bit positions; if all happen to be set we
     * fall through harmlessly — the absent proof is still sound. */
    int es = numeric_elem_size(t);
    uint64_t kbits;
    switch (es) {
    case 1:  kbits = (uint64_t)(uint8_t)key;                break;
    case 2:  kbits = (uint64_t)(int64_t)(int16_t)key;       break;
    case 4:  kbits = (uint64_t)(int64_t)(int32_t)key;       break;
    default: kbits = (uint64_t)key;                         break;
    }

    ray_index_t* ix    = ray_index_payload(col->index);
    uint64_t     mask  = ix->u.bloom.m_mask;
    uint32_t     k     = ix->u.bloom.k;
    const uint8_t* bbuf = (const uint8_t*)ray_data(ix->u.bloom.bits);

    /* Double-hashing probe — exact mirror of the builder loop. */
    uint64_t h  = mix64(kbits);
    uint64_t h1 = h;
    uint64_t h2 = mix64(h ^ 0xc6a4a7935bd1e995ULL) | 1ULL;

    for (uint32_t kk = 0; kk < k; kk++) {
        uint64_t pos = (h1 + (uint64_t)kk * h2) & mask;
        if (!(bbuf[pos >> 3] & (uint8_t)(1u << (pos & 7))))
            return true;   /* bit clear → key provably absent */
    }
    return false;  /* all bits set → maybe present, fall through */
}

/* --------------------------------------------------------------------------
 * Sort index — ascending permutation of row ids
 *
 * Delegates to the existing parallel sort builder.  Result is an I64 vec of
 * length parent->len with the default null placement — a null is the
 * smallest value, so nulls come first on ascending.  An index persisted
 * before that rule changed carries the old order; idx_fresh_nonull keeps
 * such an index off the consult paths, which is what makes the difference
 * unobservable rather than merely unlikely.
 * -------------------------------------------------------------------------- */

ray_t* ray_index_attach_sort(ray_t** vp) {
    ray_t* v = prepare_attach(vp, "sort");
    if (RAY_IS_ERR(v)) return v;

    ray_t* col = v;
    ray_t* perm = ray_sort_indices(&col, NULL, NULL, 1, v->len);
    if (!perm || RAY_IS_ERR(perm)) return perm ? perm : ray_error("oom", NULL);

    ray_t* idx = ray_index_alloc(RAY_IDX_SORT, v->type, v->len);
    if (!idx || RAY_IS_ERR(idx)) {
        ray_release(perm);
        return idx ? idx : ray_error("oom", NULL);
    }
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.sort.perm = perm;

    return attach_finalize(v, idx);
}

/* --------------------------------------------------------------------------
 * Sort-index ORDER BY permutation probe
 * -------------------------------------------------------------------------- */

ray_t* ray_index_sort_perm_fresh(ray_t* col) {
    if (!idx_fresh_nonull(col, RAY_IDX_SORT)) return NULL;
    ray_index_t* ix = ray_index_payload(col->index);
    return ix->u.sort.perm;
}

/* --------------------------------------------------------------------------
 * Sort-index distinct fast path
 *
 * Walk the sort permutation once and keep, for each run of equal keys, its
 * smallest row id (= the value's first occurrence).  The perm is a stable
 * ascending sort with iota tie-breaking, but it orders -0.0 before 0.0,
 * which the run treats as one key, so the first element of a run is not
 * always its smallest row.
 *
 * The ids come out in value order (the permutation's); distinct_vec_eager
 * puts them back in row order, so distinct keeps first-occurrence order
 * (#1477).
 * -------------------------------------------------------------------------- */

ray_t* ray_index_distinct_ids(ray_t* col, int64_t* out_count) {
    *out_count = 0;
    if (!idx_fresh_nonull(col, RAY_IDX_SORT)) return NULL;

    ray_index_t* ix  = ray_index_payload(col->index);
    ray_t*       perm = ix->u.sort.perm;
    int64_t      n    = perm->len;
    if (n == 0) {
        ray_t* empty = ray_vec_new(RAY_I64, 0);
        return empty;
    }

    /* Allocate output array (worst case: all values distinct). */
    ray_t* out = ray_vec_new(RAY_I64, n);
    if (!out || RAY_IS_ERR(out)) return NULL;

    const int64_t* p    = (const int64_t*)ray_data(perm);
    const uint8_t* base = (const uint8_t*)ray_data(col);
    int64_t* ids        = (int64_t*)ray_data(out);
    int64_t  count      = 0;

    /* One id per run of equal keys: the smallest row id in the run, its
     * value's first occurrence.  Within a run the rows are ascending by the
     * stable sort, except where the sort orders keys the run treats as one
     * (-0.0 before 0.0), so the minimum is taken, not the first. */
    ids[count++] = p[0];
    for (int64_t i = 1; i < n; i++) {
        if (numeric_key_word(base, col->type, p[i]) !=
            numeric_key_word(base, col->type, p[i-1])) {
            ids[count++] = p[i];
        } else if (p[i] < ids[count - 1]) {
            ids[count - 1] = p[i];
        }
    }

    /* The perm walk gives the ids in value order; the caller puts them in
     * row order (#1477). */
    out->len   = count;
    *out_count = count;
    return out;
}

/* --------------------------------------------------------------------------
 * Hash-index distinct (GUID): the groups are the distinct values
 * -------------------------------------------------------------------------- */

static ray_index_t* guid_distinct_index(ray_t* col) {
    if (!col || RAY_IS_ERR(col) || col->type != RAY_GUID) return NULL;
    if (!idx_fresh_any(col, RAY_IDX_HASH)) return NULL;
    ray_index_t* ix = ray_index_payload(col->index);
    if (!ix->u.hash.offs || !ix->u.hash.rows ||
        ix->u.hash.offs->len != ix->u.hash.n_groups + 1) return NULL;
    return ix;
}

ray_t* ray_index_hash_first_rows(ray_t* col) {
    ray_index_t* ix = guid_distinct_index(col);
    if (!ix) return NULL;
    int64_t ng = ix->u.hash.n_groups;
    ray_t* out = ray_vec_new(RAY_I64, ng > 0 ? ng : 1);
    if (!out || RAY_IS_ERR(out)) return NULL;
    int64_t* o = (int64_t*)ray_data(out);
    const ray_t* ofv = ix->u.hash.offs;
    const ray_t* rwv = ix->u.hash.rows;
    bool asc = true;
    for (int64_t g = 0; g < ng; g++) {
        o[g] = hx_get(rwv, hx_get(ofv, g));
        if (g > 0 && o[g] < o[g - 1]) asc = false;
    }
    /* the serial builder numbers groups by first occurrence and an append
     * adds them in row order, so this sort is for any other numbering */
    if (!asc) qsort(o, (size_t)ng, sizeof(int64_t), cmp_i64_plain);
    out->len = ng;
    return out;
}

int64_t ray_index_hash_distinct_count(ray_t* col) {
    ray_index_t* ix = guid_distinct_index(col);
    return ix ? ix->u.hash.n_groups : -1;
}

/* --------------------------------------------------------------------------
 * Bloom filter — m bits, k=3 hashes via double-hashing
 *
 * Layout: m is rounded to the next power of two >= max(64, 8*n_non_null).
 * Each row sets bits at positions (h1 + i*h2) mod m for i in [0..k).
 * h1, h2 are derived from a single 64-bit mix of the key word.
 * -------------------------------------------------------------------------- */

ray_t* ray_index_attach_bloom(ray_t** vp) {
    ray_t* v = prepare_attach(vp, "bloom");
    if (RAY_IS_ERR(v)) return v;

    int64_t n = v->len;
    /* Count non-null rows for sizing. */
    int64_t n_set = 0;
    for (int64_t i = 0; i < n; i++) {
        if (!ray_vec_is_null(v, i)) n_set++;
    }
    uint64_t target_bits = (uint64_t)(n_set < 8 ? 64 : 8 * n_set);
    uint64_t m = next_pow2(target_bits);
    if (m < 64) m = 64;
    uint64_t mbytes = m / 8;
    uint32_t k = 3;

    ray_t* bits = ray_vec_new(RAY_U8, (int64_t)mbytes);
    if (!bits || RAY_IS_ERR(bits)) return bits ? bits : ray_error("oom", NULL);
    bits->len = (int64_t)mbytes;
    memset(ray_data(bits), 0, (size_t)mbytes);

    uint8_t* bbuf = (uint8_t*)ray_data(bits);
    uint64_t mask = m - 1;
    const uint8_t* base = (const uint8_t*)ray_data(v);

    for (int64_t i = 0; i < n; i++) {
        if (ray_vec_is_null(v, i)) continue;
        uint64_t h = mix64(numeric_key_word(base, v->type, i));
        uint64_t h1 = h;
        uint64_t h2 = mix64(h ^ 0xc6a4a7935bd1e995ULL) | 1ULL;  /* ensure odd */
        for (uint32_t kk = 0; kk < k; kk++) {
            uint64_t pos = (h1 + (uint64_t)kk * h2) & mask;
            bbuf[pos >> 3] |= (uint8_t)(1u << (pos & 7));
        }
    }

    ray_t* idx = ray_index_alloc(RAY_IDX_BLOOM, v->type, n);
    if (!idx || RAY_IS_ERR(idx)) {
        ray_release(bits);
        return idx ? idx : ray_error("oom", NULL);
    }
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.bloom.bits   = bits;
    ix->u.bloom.m_mask = mask;
    ix->u.bloom.k      = k;
    ix->u.bloom.n_keys = n_set;

    return attach_finalize(v, idx);
}

/* --------------------------------------------------------------------------
 * Part index — contiguous value-blocks
 *
 * Build a RAY_IDX_PART index. Numeric columns must be laid out as ascending
 * value-blocks. SYM columns must be laid out as contiguous value-blocks in the
 * column's domain id space; the block order itself is allowed to follow another
 * comparator such as a string lexical sort.
 * -------------------------------------------------------------------------- */

ray_t* ray_index_attach_part(ray_t** vp) {
    ray_t* v = prepare_attach_ex(vp, "part", false, true, false);
    if (RAY_IS_ERR(v)) return v;
    int64_t n = v->len;

    if (v->type != RAY_SYM && !vec_is_ascending(v))
        return ray_error("domain", "parted: column is not laid out as ascending value-blocks");
    if (v->type == RAY_SYM && ray_vec_may_have_nulls(v)) {
        for (int64_t i = 0; i < n; i++)
            if (ray_vec_is_null(v, i))
                return ray_error("domain", "parted: column contains nulls");
    }

    const uint8_t* base = (const uint8_t*)ray_data(v);
    int es = numeric_elem_size(v->type);

    /* Row i starts a new value-block iff it differs from i-1. */
    #define PART_NEW_BLOCK(i) \
        ((v->type == RAY_SYM) \
            ? (ray_read_sym(base, (i), RAY_SYM, v->attrs) != \
               ray_read_sym(base, (i)-1, RAY_SYM, v->attrs)) \
            : (numeric_key_word(base, v->type, (i)) != \
               numeric_key_word(base, v->type, (i)-1)))

    /* Count runs of equal values. */
    int64_t nparts = (n > 0) ? 1 : 0;
    for (int64_t i = 1; i < n; i++)
        if (PART_NEW_BLOCK(i))
            nparts++;

    ray_t* seen_hdr = NULL;
    int64_t* seen = NULL;
    uint64_t seen_mask = 0;
    if (v->type == RAY_SYM && nparts > 1) {
        uint64_t cap = next_pow2((uint64_t)nparts * 2u);
        if (cap < 8) cap = 8;
        seen = (int64_t*)scratch_alloc(&seen_hdr, (size_t)cap * sizeof(int64_t));
        if (!seen) return ray_error("oom", NULL);
        for (uint64_t i = 0; i < cap; i++) seen[i] = -1;
        seen_mask = cap - 1;
    }

    int64_t cap = nparts > 0 ? nparts : 1;
    ray_t* starts = ray_vec_new(RAY_I64, cap);
    ray_t* lens   = ray_vec_new(RAY_I64, cap);
    ray_t* keys   = ray_vec_new(v->type, cap);
    if (RAY_IS_ERR(starts) || RAY_IS_ERR(lens) || RAY_IS_ERR(keys)) {
        scratch_free(seen_hdr);
        if (!RAY_IS_ERR(starts)) ray_release(starts);
        if (!RAY_IS_ERR(lens))   ray_release(lens);
        if (!RAY_IS_ERR(keys))   ray_release(keys);
        return ray_error("oom", NULL);
    }
    if (v->type == RAY_SYM)
        ray_sym_vec_adopt_domain(keys, v);
    starts->len = lens->len = keys->len = nparts;
    int64_t* st = (int64_t*)ray_data(starts);
    int64_t* ln = (int64_t*)ray_data(lens);
    uint8_t* kb = (uint8_t*)ray_data(keys);

    int64_t p = 0, run_start = 0;
    for (int64_t i = 1; i <= n; i++) {
        bool boundary = (i == n) || PART_NEW_BLOCK(i);
        if (boundary && n > 0) {
            if (v->type == RAY_SYM && seen) {
                int64_t kv = ray_read_sym(base, run_start, RAY_SYM, v->attrs);
                uint64_t slot = mix64((uint64_t)kv) & seen_mask;
                for (;;) {
                    if (seen[slot] == -1) { seen[slot] = kv; break; }
                    if (seen[slot] == kv) {
                        scratch_free(seen_hdr);
                        ray_release(starts); ray_release(lens); ray_release(keys);
                        return ray_error("domain", "parted: column has repeated non-contiguous blocks");
                    }
                    slot = (slot + 1) & seen_mask;
                }
            }
            st[p] = run_start;
            ln[p] = i - run_start;
            if (v->type == RAY_SYM) {
                int64_t kv = ray_read_sym(base, run_start, RAY_SYM, v->attrs);
                write_col_i64(kb, p, kv, RAY_SYM, keys->attrs);
            } else {
                memcpy(kb + (size_t)p*es, base + (size_t)run_start*es, (size_t)es);
            }
            p++;
            run_start = i;
        }
    }
    #undef PART_NEW_BLOCK
    scratch_free(seen_hdr);

    ray_t* idx = ray_index_alloc(RAY_IDX_PART, v->type, n);
    if (!idx || RAY_IS_ERR(idx)) {
        ray_release(starts); ray_release(lens); ray_release(keys);
        return idx ? idx : ray_error("oom", NULL);
    }
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.part.keys    = keys;
    ix->u.part.starts  = starts;
    ix->u.part.lens    = lens;
    ix->u.part.n_parts = nparts;
    ix->u.part.order_sym = -1;
    return attach_finalize(v, idx);
}

/* --------------------------------------------------------------------------
 * Detach (drop)
 *
 * Restore the parent's 16-byte aux union from the saved snapshot, then
 * release the index ray_t.  The release path of RAY_INDEX would otherwise
 * also try to release the saved-aux pointers, so we clear the saved
 * snapshot and saved_attrs first to neutralize that — ownership is moving
 * back to the parent.
 * -------------------------------------------------------------------------- */

ray_t* ray_index_drop(ray_t** vp) {
    if (!vp || !*vp || RAY_IS_ERR(*vp)) return *vp;
    ray_t* v = *vp;
    if (!ray_index_bit(v)) return v;

    /* Detach mutates the parent in place; require sole ownership. */
    v = ray_cow(v);
    if (!v || RAY_IS_ERR(v)) { *vp = v; return v; }
    *vp = v;

    /* After ray_cow, *vp may be a freshly copied block.  In ray_alloc_copy,
     * the index pointer was retained by ray_retain_owned_refs (via the
     * RAY_ATTR_HAS_INDEX branch we add in heap.c), so v->index here is
     * still the live, owned index ray_t — EXCEPT for a table, whose key map
     * ray_alloc_copy deliberately does not carry to the copy.  The copy has
     * no index left to detach, which is the state this function exists to
     * reach, so it is already done. */
    if (!(v->attrs & RAY_ATTR_HAS_INDEX) || !v->index) return v;
    ray_t* idx = v->index;
    ray_index_t* ix = ray_index_payload(idx);

    /* Shared-index case: another vec may share this RAY_INDEX block via
     * ray_alloc_copy (rc>1).  Don't clobber the snapshot in that case —
     * the other holder still reads it.  See vec_drop_index_inplace for
     * the same pattern. */
    /* A mapped index (mmod 1) rides the column file's mapping: copies of
     * the column borrow it without a reference, and the mapping's owner
     * unmaps it.  Dropping it from a vector only detaches it — the
     * snapshot stays for the other holders and nothing is released. */
    bool mapped = idx->mmod == 1;
    bool shared = mapped || ray_atomic_load(&idx->rc) > 1;
    if (shared) {
        ray_index_retain_saved(ix);
    }
    memcpy(v->aux, ix->saved_aux, 16);
    if (!shared) {
        memset(ix->saved_aux, 0, 16);
        ix->saved_attrs = 0;
    }

    /* Restore parent attrs.  HAS_NULLS was preserved through the
     * attachment so it needs no restoration. */
    v->attrs &= (uint8_t)~RAY_ATTR_HAS_INDEX;

    /* Release the index.  Per-kind children are released by the RAY_INDEX
     * branch of ray_release_owned_refs (added in heap.c). */
    if (!mapped) ray_release(idx);
    return v;
}

/* --------------------------------------------------------------------------
 * Info
 * -------------------------------------------------------------------------- */

static const char* kind_name(ray_idx_kind_t k) {
    switch (k) {
    case RAY_IDX_HASH:       return "hash";
    case RAY_IDX_SORT:       return "sort";
    case RAY_IDX_ZONE:       return "zone";
    case RAY_IDX_BLOOM:      return "bloom";
    case RAY_IDX_CHUNK_ZONE: return "chunk_zone";
    case RAY_IDX_PART:       return "part";
    case RAY_IDX_DICT:       return "dict";
    default:                 return "none";
    }
}

static ray_t* dict_append_sym_i64(ray_t** keys, ray_t** vals, const char* k, int64_t n) {
    int64_t kid = ray_sym_intern(k, strlen(k));
    *keys = ray_vec_append_take(*keys, &kid);   /* *keys is the caller's sole local (#1864) */
    if (RAY_IS_ERR(*keys)) return *keys;
    ray_t* nv = ray_i64(n);
    if (!nv || RAY_IS_ERR(nv)) return nv ? nv : ray_error("oom", NULL);   /* the caller frees it at fail: */
    *vals = ray_list_append_take(*vals, nv);
    ray_release(nv);
    return *vals;
}

static ray_t* dict_append_sym_f64(ray_t** keys, ray_t** vals, const char* k, double x) {
    int64_t kid = ray_sym_intern(k, strlen(k));
    *keys = ray_vec_append_take(*keys, &kid);   /* *keys is the caller's sole local (#1864) */
    if (RAY_IS_ERR(*keys)) return *keys;
    ray_t* fv = ray_f64(x);
    if (!fv || RAY_IS_ERR(fv)) return fv ? fv : ray_error("oom", NULL);   /* the caller frees it at fail: */
    *vals = ray_list_append_take(*vals, fv);
    ray_release(fv);
    return *vals;
}

static ray_t* dict_append_sym_sym(ray_t** keys, ray_t** vals, const char* k, const char* s) {
    int64_t kid = ray_sym_intern(k, strlen(k));
    *keys = ray_vec_append_take(*keys, &kid);   /* *keys is the caller's sole local (#1864) */
    if (RAY_IS_ERR(*keys)) return *keys;
    int64_t sid = ray_sym_intern(s, strlen(s));
    ray_t* sv = ray_sym(sid);
    if (!sv || RAY_IS_ERR(sv)) return sv ? sv : ray_error("oom", NULL);   /* the caller frees it at fail: */
    *vals = ray_list_append_take(*vals, sv);
    ray_release(sv);
    return *vals;
}

static ray_t* dict_append_sym_bool(ray_t** keys, ray_t** vals, const char* k, bool b) {
    int64_t kid = ray_sym_intern(k, strlen(k));
    *keys = ray_vec_append_take(*keys, &kid);   /* *keys is the caller's sole local (#1864) */
    if (RAY_IS_ERR(*keys)) return *keys;
    ray_t* bv = ray_bool(b ? 1 : 0);
    if (!bv || RAY_IS_ERR(bv)) return bv ? bv : ray_error("oom", NULL);   /* the caller frees it at fail: */
    *vals = ray_list_append_take(*vals, bv);
    ray_release(bv);
    return *vals;
}

/* Appends `nested` (borrowed) under k. */
static ray_t* dict_append_sym_obj(ray_t** keys, ray_t** vals, const char* k, ray_t* nested) {
    int64_t kid = ray_sym_intern(k, strlen(k));
    *keys = ray_vec_append_take(*keys, &kid);   /* *keys is the caller's sole local (#1864) */
    if (RAY_IS_ERR(*keys)) return *keys;
    *vals = ray_list_append_take(*vals, nested);
    return *vals;
}

ray_t* ray_index_info(ray_t* v) {
    if (!ray_index_has(v)) return RAY_NULL_OBJ;
    ray_index_t* ix = ray_index_payload(v->index);

    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 8);
    if (RAY_IS_ERR(keys)) return keys;
    ray_t* vals = ray_list_new(8);
    if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }

    ray_t* r;
    r = dict_append_sym_sym(&keys, &vals, "kind", kind_name((ray_idx_kind_t)ix->kind));
    if (RAY_IS_ERR(r)) goto fail;
    r = dict_append_sym_i64(&keys, &vals, "length", ix->built_for_len);
    if (RAY_IS_ERR(r)) goto fail;
    r = dict_append_sym_i64(&keys, &vals, "parent_type", (int64_t)ix->parent_type);
    if (RAY_IS_ERR(r)) goto fail;
    r = dict_append_sym_i64(&keys, &vals, "saved_attrs", (int64_t)ix->saved_attrs);
    if (RAY_IS_ERR(r)) goto fail;

    switch ((ray_idx_kind_t)ix->kind) {
    case RAY_IDX_UKEY:
        r = dict_append_sym_i64(&keys, &vals, "n_keys", ix->u.ukey.nrows);
        if (RAY_IS_ERR(r)) goto fail;
        r = dict_append_sym_i64(&keys, &vals, "capacity", (int64_t)(ix->u.ukey.mask + 1));
        if (RAY_IS_ERR(r)) goto fail;
        r = dict_append_sym_i64(&keys, &vals, "n_key_cols", ix->u.ukey.nk);
        if (RAY_IS_ERR(r)) goto fail;
        r = dict_append_sym_i64(&keys, &vals, "n_tombstones", ix->u.ukey.n_tomb);
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_ZONE:
        if (ix->parent_type == RAY_F32 || ix->parent_type == RAY_F64) {
            r = dict_append_sym_f64(&keys, &vals, "min", ix->u.zone.min_f);
            if (RAY_IS_ERR(r)) goto fail;
            r = dict_append_sym_f64(&keys, &vals, "max", ix->u.zone.max_f);
            if (RAY_IS_ERR(r)) goto fail;
        } else {
            r = dict_append_sym_i64(&keys, &vals, "min", ix->u.zone.min_i);
            if (RAY_IS_ERR(r)) goto fail;
            r = dict_append_sym_i64(&keys, &vals, "max", ix->u.zone.max_i);
            if (RAY_IS_ERR(r)) goto fail;
        }
        r = dict_append_sym_i64(&keys, &vals, "n_nulls", ix->u.zone.n_nulls);
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_HASH:
        r = dict_append_sym_i64(&keys, &vals, "capacity", (int64_t)(ix->u.hash.mask + 1));
        if (RAY_IS_ERR(r)) goto fail;
        /* n_keys: every indexed row, CSR and delta, as a fresh build
         * counts them; delta: the rows an append left to be folded in */
        r = dict_append_sym_i64(&keys, &vals, "n_keys",
                                ix->u.hash.n_keys + ray_index_hash_delta_rows(ix));
        if (RAY_IS_ERR(r)) goto fail;
        r = dict_append_sym_i64(&keys, &vals, "n_groups", ix->u.hash.n_groups);
        if (RAY_IS_ERR(r)) goto fail;
        r = dict_append_sym_i64(&keys, &vals, "delta", ray_index_hash_delta_rows(ix));
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_SORT:
        r = dict_append_sym_i64(&keys, &vals, "perm_len",
                                ix->u.sort.perm ? ix->u.sort.perm->len : 0);
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_BLOOM:
        r = dict_append_sym_i64(&keys, &vals, "m_bits", (int64_t)(ix->u.bloom.m_mask + 1));
        if (RAY_IS_ERR(r)) goto fail;
        r = dict_append_sym_i64(&keys, &vals, "k", (int64_t)ix->u.bloom.k);
        if (RAY_IS_ERR(r)) goto fail;
        r = dict_append_sym_i64(&keys, &vals, "n_keys", ix->u.bloom.n_keys);
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_CHUNK_ZONE:
        r = dict_append_sym_i64(&keys, &vals, "n_chunks",
                                (int64_t)ix->u.chunk_zone.n_chunks);
        if (RAY_IS_ERR(r)) goto fail;
        r = dict_append_sym_i64(&keys, &vals, "chunk_log2",
                                (int64_t)ix->u.chunk_zone.chunk_log2);
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_PART:
        r = dict_append_sym_i64(&keys, &vals, "n_parts", ix->u.part.n_parts);
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_DICT:
        r = dict_append_sym_i64(&keys, &vals, "n_distinct", ix->u.dict.n_distinct);
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_NONE:
        break;
    }

    return ray_dict_new(keys, vals);

fail:
    /* r is the error answered; any other error here is ours to free */
    if (RAY_IS_ERR(keys)) { if (keys != r) ray_error_free(keys); } else ray_release(keys);
    if (RAY_IS_ERR(vals)) { if (vals != r) ray_error_free(vals); } else ray_release(vals);
    return r;
}

/* --------------------------------------------------------------------------
 * Rayfall builtins (registered from src/lang/eval.c)
 * -------------------------------------------------------------------------- */

/* Common entry shape: take a borrowed ref, return an owning ref of the
 * (possibly COW-copied) parent.  See heap.c:ray_release on rc transfer. */
static ray_t* attach_via(ray_t* v, ray_t* (*fn)(ray_t**)) {
    if (!v || RAY_IS_ERR(v)) return v;
    ray_t* w = v;
    ray_retain(w);
    /* fn() receives &w only to REWRITE w's heap value (COW); it never
     * returns the local's address — cppcheck 2.13 infers r could alias
     * &w through the callback and misfires returnDanglingLifetime. */
    ray_t* r = fn(&w);
    // cppcheck-suppress returnDanglingLifetime
    if (RAY_IS_ERR(r)) { ray_release(w); return r; }
    return w;
}

ray_t* ray_idx_zone_fn (ray_t* v) { return attach_via(v, ray_index_attach_zone);  }
ray_t* ray_idx_hash_fn (ray_t* v) { return attach_via(v, ray_index_attach_hash);  }
ray_t* ray_idx_sort_fn (ray_t* v) { return attach_via(v, ray_index_attach_sort);  }
ray_t* ray_idx_bloom_fn(ray_t* v) { return attach_via(v, ray_index_attach_bloom); }

ray_t* ray_idx_drop_fn(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return v;
    ray_t* w = v;
    ray_retain(w);
    ray_t* r = ray_index_drop(&w);
    if (RAY_IS_ERR(r)) { ray_release(w); return r; }
    return w;
}

ray_t* ray_idx_has_fn(ray_t* v) {
    return ray_bool(ray_index_has(v) ? 1 : 0);
}

ray_t* ray_idx_info_fn(ray_t* v) {
    return ray_index_info(v);
}

static const char* const k_enc_names[RAY_ENC_N_CODES] = {
    "raw", "const", "for_bp", "delta_bp", "rle", "dict", "alp", "alp_rd", "str_dict", "fsst", "guid_dict"
};

/* (.idx.info col) | (.idx.info table 'col): the column's format.  Reads
 * metadata and chunk descriptors only; nothing is decoded. */
ray_t* ray_idx_info_vary_fn(ray_t** args, int64_t n) {
    if (n == 1) {
        ray_t* v = args[0];
        if (v && ray_is_lazy(v)) {            /* a lazy column arrives unforced */
            ray_t* m = ray_lazy_materialize(v);
            if (!m || RAY_IS_ERR(m)) return m;
            ray_t* r = ray_idx_info_fn(m);
            ray_release(m);
            return r;
        }
        return ray_idx_info_fn(v);
    }
    if (n != 2) return ray_error("arity", ".idx.info: expected (col) or (table 'col)");
    ray_t* tbl = args[0];
    ray_t* nm = args[1];
    if (!tbl || RAY_IS_ERR(tbl) || tbl->type != RAY_TABLE || !nm || nm->type != -RAY_SYM)
        return ray_error("type", ".idx.info: expected a table and a column name symbol");
    ray_col_meta_t m;
    if (!ray_table_col_meta(tbl, nm->i64, &m)) return ray_error("domain", ".idx.info: no such column");

    ray_enccol_info_t ci;
    memset(&ci, 0, sizeof ci);
    bool gen2 = false;
    ray_t* slot = ray_table_slot(tbl, nm->i64);
    if (m.enc) {
        ray_t* err = ray_enccol_info(m.enc, &ci);
        if (err) return err;
        gen2 = !ci.synthetic;
    } else if (RAY_IS_PARTED(m.type)) {
        ray_t** seg = (ray_t**)ray_data(slot);
        for (int64_t i = 0; i < slot->len; i++) ci.raw_bytes += ray_enccol_plain_bytes(seg[i]);
        ci.encoded_bytes = ci.raw_bytes;
    } else {
        ci.raw_bytes = ci.encoded_bytes = ray_enccol_plain_bytes(slot);
    }

    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 8);
    if (RAY_IS_ERR(keys)) return keys;
    ray_t* vals = ray_list_new(8);
    if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }
    ray_t* r;
    r = dict_append_sym_i64(&keys, &vals, "gen", gen2 ? 2 : 0);
    if (RAY_IS_ERR(r)) goto fail;

    ray_t* ek = ray_sym_vec_new(RAY_SYM_W64, RAY_ENC_N_CODES);
    ray_t* ev = RAY_IS_ERR(ek) ? ek : ray_list_new(RAY_ENC_N_CODES);
    if (RAY_IS_ERR(ek) || RAY_IS_ERR(ev)) {
        r = RAY_IS_ERR(ek) ? ek : ev;
        if (!RAY_IS_ERR(ek)) ray_release(ek);
        goto fail;
    }
    if (gen2) {
        for (int k = 0; k < RAY_ENC_N_CODES; k++) {
            if (!ci.vectors[k]) continue;
            r = dict_append_sym_i64(&ek, &ev, k_enc_names[k], ci.vectors[k]);
            if (RAY_IS_ERR(r)) { if (!RAY_IS_ERR(ek)) ray_release(ek); if (!RAY_IS_ERR(ev)) ray_release(ev); goto fail; }
        }
    }
    ray_t* ed = ray_dict_new(ek, ev);
    if (RAY_IS_ERR(ed)) { r = ed; goto fail; }
    r = dict_append_sym_obj(&keys, &vals, "enc", ed);
    ray_release(ed);
    if (RAY_IS_ERR(r)) goto fail;

    r = dict_append_sym_i64(&keys, &vals, "encoded_bytes", (int64_t)ci.encoded_bytes);
    if (RAY_IS_ERR(r)) goto fail;
    r = dict_append_sym_i64(&keys, &vals, "raw_bytes", (int64_t)ci.raw_bytes);
    if (RAY_IS_ERR(r)) goto fail;
    r = dict_append_sym_bool(&keys, &vals, "materialized", ci.materialized);
    if (RAY_IS_ERR(r)) goto fail;

    if (gen2) {
        r = dict_append_sym_sym(&keys, &vals, "index", kind_name((ray_idx_kind_t)m.index_kind));
    } else {
        ray_t* ix = ray_idx_info_fn(m.enc ? RAY_NULL_OBJ : slot);   /* synthetic: no index */
        if (RAY_IS_ERR(ix)) { r = ix; goto fail; }
        r = dict_append_sym_obj(&keys, &vals, "index", ix);
        if (ix != RAY_NULL_OBJ) ray_release(ix);
    }
    if (RAY_IS_ERR(r)) goto fail;
    if (m.n_segs) {
        r = dict_append_sym_i64(&keys, &vals, "segments", m.n_segs);
        if (RAY_IS_ERR(r)) goto fail;
    }
    return ray_dict_new(keys, vals);

fail:
    if (!RAY_IS_ERR(keys)) ray_release(keys);
    if (!RAY_IS_ERR(vals)) ray_release(vals);
    return r;
}

/* --------------------------------------------------------------------------
 * Semantic attributes — (.attr.*) family.  See docs spec
 * 2026-06-01-column-attributes-design.md.
 * -------------------------------------------------------------------------- */

/* unique: verify distinctness, then set a block-resident marker bit.  If the
 * column already carries an index block, clone it (it is shared post-cow) and
 * mark the clone; otherwise attach a marker-only block (kind NONE). */
static ray_t* attr_set_unique(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("type", "attr: null");
    if (!ray_is_vec(v))
        return ray_error("type", "unique: attribute applies to vectors only");
    if (numeric_elem_size(v->type) == 0 && v->type != RAY_SYM && v->type != RAY_STR)
        return ray_error("nyi", "unique: only numeric/sym/str vectors supported (type %d)", (int)v->type);
    if (v->attrs & RAY_ATTR_SLICE)
        return ray_error("type", "unique: cannot attribute a slice; materialize first");
    if (!vec_all_distinct(v))
        return ray_error("domain", "unique: column contains duplicate values");

    ray_retain(v);
    ray_t* w = ray_cow(v);
    if (!w || RAY_IS_ERR(w)) return w ? w : ray_error("oom", NULL);

    if (w->attrs & RAY_ATTR_HAS_INDEX) {
        /* Post-cow w->index is SHARED with the original (ray_cow retains the
         * block, it does not deep-copy it).  Clone it before mutating markers
         * so the original's block is untouched.  Then the clone is sole-owned. */
        ray_t* nb = clone_index_block(w->index);
        if (!nb || RAY_IS_ERR(nb)) { ray_release(w); return nb ? nb : ray_error("oom", NULL); }
        ray_release(w->index);
        w->index = nb;
        ray_index_payload(nb)->markers |= RAY_MARK_UNIQUE;
        return w;
    }
    /* No backing index: attach a marker-only block (kind NONE). */
    ray_t* idx = ray_index_alloc(RAY_IDX_NONE, w->type, w->len);
    if (!idx || RAY_IS_ERR(idx)) { ray_release(w); return idx ? idx : ray_error("oom", NULL); }
    ray_index_payload(idx)->markers = RAY_MARK_UNIQUE;
    return attach_finalize(w, idx);
}

/* Build a backing index via `fn` (drop-and-rebuild through prepare_attach),
 * carrying block-resident metadata that remains true for the unchanged row
 * order.  Used by grouped and parted, which replace the backing index but must
 * preserve markers such as unique and the optional within-group order marker.
 * The sorted marker lives in attrs (not the block) and survives attach. */
static int64_t index_order_sym(ray_t* v) {
    if (!v || RAY_IS_ERR(v) || !ray_index_has(v))
        return -1;
    ray_index_t* ix = ray_index_payload(v->index);
    if (!ix || ix->built_for_len != v->len)
        return -1;
    if (ix->kind == RAY_IDX_HASH)
        return ix->u.hash.order_sym;
    if (ix->kind == RAY_IDX_PART)
        return ix->u.part.order_sym;
    return -1;
}

static void index_set_order_sym(ray_t* v, int64_t order_sym) {
    if (!v || RAY_IS_ERR(v) || order_sym < 0 || !ray_index_has(v))
        return;
    ray_index_t* ix = ray_index_payload(v->index);
    if (!ix || ix->built_for_len != v->len)
        return;
    if (ix->kind == RAY_IDX_HASH)
        ix->u.hash.order_sym = order_sym;
    else if (ix->kind == RAY_IDX_PART)
        ix->u.part.order_sym = order_sym;
}

static ray_t* attach_backing_index_carry_markers(ray_t* v, ray_t* (*fn)(ray_t**)) {
    /* The rebuilt table keeps its own home rule, and holds every row. */
    uint8_t carry = (v && !RAY_IS_ERR(v) && ray_index_has(v))
                    ? (uint8_t)(ray_index_payload(v->index)->markers &
                                ~(RAY_MARK_HASH_HIGH | RAY_MARK_HASH_DELTA)) : 0;
    int64_t order_sym = index_order_sym(v);
    ray_t* w = attach_via(v, fn);
    if (w && !RAY_IS_ERR(w) && carry && (w->attrs & RAY_ATTR_HAS_INDEX))
        ray_index_payload(w->index)->markers |= carry;
    index_set_order_sym(w, order_sym);
    return w;
}

/* grouped == hash index. */
static ray_t* attr_set_grouped(ray_t* v) {
    return attach_backing_index_carry_markers(v, ray_index_attach_hash);
}

/* parted == contiguous ascending value-block index. */
static ray_t* attr_set_parted(ray_t* v) {
    return attach_backing_index_carry_markers(v, ray_index_attach_part);
}

/* ===== Order notes and the table they hold for (RAY_ATTR_ORDER_NOTES) ===== */

/* The order note of table slot `slot`, or -1.  An encoded slot's note is the
 * name its file's HASH / PART region records, read from the region head
 * without decoding the column (a parted one is streamed and records none). */
static int64_t slot_order_sym(ray_t* slot) {
    if (!slot || RAY_IS_ERR(slot)) return -1;
    if (slot->type != RAY_ENCCOL) return ray_is_vec(slot) ? index_order_sym(slot) : -1;
    if (ray_enccol_is_parted(slot)) return -1;
    ray_enccol_t* e = ray_enccol_of(slot);
    if (!e || (e->hdr.index_kind != RAY_IDX_HASH && e->hdr.index_kind != RAY_IDX_PART))
        return -1;
    ray_enc_idx_view_t iv;
    ray_enc_index_view(e->base + e->hdr.index_off, e->hdr.end_off - e->hdr.index_off,
                       e->hdr.index_kind, e->type, e->attrs, e->len, &iv);
    if (!iv.order_name || iv.order_len == 0) return -1;
    return ray_sym_intern(iv.order_name, iv.order_len);
}

static bool slot_may_carry_order(ray_t* slot) { return slot_order_sym(slot) != -1; }

bool ray_table_order_notes_hold(ray_t* tbl) {
    return tbl && !RAY_IS_ERR(tbl) && tbl->type == RAY_TABLE &&
           (tbl->attrs & RAY_ATTR_ORDER_NOTES);
}

void ray_table_mark_order_notes(ray_t* tbl) {
    if (tbl && !RAY_IS_ERR(tbl) && tbl->type == RAY_TABLE)
        tbl->attrs |= RAY_ATTR_ORDER_NOTES;
}

bool ray_table_order_notes_absent(ray_t* tbl, int64_t except) {
    int64_t nc = ray_table_ncols(tbl);
    for (int64_t c = 0; c < nc; c++)
        if (c != except && slot_may_carry_order(ray_table_slot_idx(tbl, c)))
            return false;
    return true;
}

/* Whether `slot` is one of `tbl`'s column objects. */
static bool table_has_slot(ray_t* tbl, ray_t* slot) {
    int64_t nc = ray_table_ncols(tbl);
    for (int64_t c = 0; c < nc; c++)
        if (ray_table_slot_idx(tbl, c) == slot) return true;
    return false;
}

/* `out` was built by an operation over `src` (xcol, xcols, select, update,
 * a join) and may hold some of src's column objects, under any names.  A
 * note is a fact about two column objects: the rows of the noted column's
 * parts are ordered in the column its note names.  It still holds in `out`
 * when src vouched for it, the noted column is the object src had, and the
 * name it gives is, in `out`, the very object it is in src (or names nothing
 * in out).  Every noted column of `out` must pass: one that src never held,
 * or a note src cannot vouch for (a position code), leaves `out` without
 * the mark, and its notes are not consulted.  Pointer identity is the proof
 * the values did not change: an edit makes a new object, or clears the mark
 * of the table it edits in place. */
void ray_table_carry_order_notes(ray_t* out, ray_t* src) {
    if (!ray_table_order_notes_hold(src) || !out || RAY_IS_ERR(out) ||
        out->type != RAY_TABLE || out == src)
        return;
    int64_t nc = ray_table_ncols(out);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* x = ray_table_slot_idx(out, c);
        int64_t note = slot_order_sym(x);
        if (note == -1) continue;
        if (note < 0 || !table_has_slot(src, x)) return;
        ray_t* y = ray_table_slot(out, note);
        if (y && y != ray_table_slot(src, note)) return;
    }
    out->attrs |= RAY_ATTR_ORDER_NOTES;
}

/* `col` with no order note: retained as is when it carries none, else a
 * copy whose HASH / PART index is rebuilt without one (the markers carry,
 * as attach_backing_index_carry_markers carries them).  Owned result. */
static ray_t* col_without_order(ray_t* col) {
    if (index_order_sym(col) == -1) { ray_retain(col); return col; }
    ray_index_t* sx = ray_index_payload(col->index);
    ray_idx_kind_t kind = (ray_idx_kind_t)sx->kind;
    uint8_t carry = (uint8_t)(sx->markers &
                    ~(RAY_MARK_HASH_HIGH | RAY_MARK_HASH_DELTA | RAY_MARK_MMAP));
    ray_t* w = col;
    ray_retain(w);
    ray_t* d = ray_index_drop(&w);          /* copies: the caller holds col */
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
    ray_t* r = kind == RAY_IDX_HASH ? ray_index_attach_hash(&w)
                                    : ray_index_attach_part(&w);
    /* a rebuild that fails leaves the copy without an index: the save
     * keeps the values, and a reload answers by scanning */
    if (r && RAY_IS_ERR(r)) ray_error_free(r);
    if (carry && (w->attrs & RAY_ATTR_HAS_INDEX))
        ray_index_payload(w->index)->markers |= carry;
    return w;
}

ray_t* ray_table_without_order_notes(ray_t* tbl) {
    if (!tbl || RAY_IS_ERR(tbl) || tbl->type != RAY_TABLE ||
        ray_table_order_notes_hold(tbl) || ray_table_order_notes_absent(tbl, -1)) {
        if (tbl && !RAY_IS_ERR(tbl)) ray_retain(tbl);
        return tbl;
    }
    int64_t nc = ray_table_ncols(tbl);
    ray_t* out = ray_table_new(nc);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* slot = ray_table_slot_idx(tbl, c);
        ray_t* col;
        if (!slot_may_carry_order(slot)) {
            col = slot;
            ray_retain(col);
        } else {
            /* an encoded one is decoded: its index is rebuilt in memory */
            ray_t* plain = slot->type == RAY_ENCCOL ? ray_enccol_materialize(slot) : slot;
            if (!plain || RAY_IS_ERR(plain)) {
                ray_release(out);
                return plain ? plain : ray_error("oom", NULL);
            }
            col = col_without_order(plain);
        }
        if (!col || RAY_IS_ERR(col)) { ray_release(out); return col ? col : ray_error("oom", NULL); }
        out = ray_table_add_col(out, ray_table_col_name(tbl, c), col);
        ray_release(col);
        if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    }
    return out;
}

/* Set the sorted marker after verifying.  Borrowed v in, owning ref out. */
static ray_t* attr_set_sorted(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("type", "attr: null");
    if (!ray_is_vec(v))
        return ray_error("type", "sorted: attribute applies to vectors only");
    if (numeric_elem_size(v->type) == 0)
        return ray_error("nyi", "sorted: only numeric vectors supported in v1 (type %d)",
                         (int)v->type);
    if (!vec_is_ascending(v))
        return ray_error("domain", "sorted: column is not in non-descending order");
    ray_retain(v);
    ray_t* w = ray_cow(v);
    if (!w || RAY_IS_ERR(w)) return w ? w : ray_error("oom", NULL);
    w->attrs |= RAY_ATTR_SORTED;
    return w;
}

/* (.attr.get v) -> symbol vector of attributes held (sorted, unique, grouped,
 * parted), or the empty symbol vector. */
ray_t* ray_attr_get_fn(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return v;
    ray_t* syms = ray_vec_new(RAY_SYM, 4);
    if (!syms || RAY_IS_ERR(syms)) return syms ? syms : ray_error("oom", NULL);
    syms->len = 0;
    int64_t* out = (int64_t*)ray_data(syms);
    if (ray_attr_is_sorted(v))
        out[syms->len++] = ray_sym_intern_runtime("sorted", 6);
    if (ray_index_has(v)) {
        ray_index_t* ix = ray_index_payload(v->index);
        if (ix->markers & RAY_MARK_UNIQUE)
            out[syms->len++] = ray_sym_intern_runtime("unique", 6);
        /* a hash holds every row of each key, a delta's rows included */
        if (ix->kind == RAY_IDX_HASH)
            out[syms->len++] = ray_sym_intern_runtime("grouped", 7);
        else if (ix->kind == RAY_IDX_PART)
            out[syms->len++] = ray_sym_intern_runtime("parted", 6);
    }
    return syms;
}

/* (.attr.drop v) -> v with all attributes and any backing index removed. */
ray_t* ray_attr_drop_fn(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return v;
    ray_t* w = v;
    ray_retain(w);
    if (ray_index_bit(w)) {
        ray_t* r = ray_index_drop(&w);
        if (RAY_IS_ERR(r)) { ray_release(w); return r; }
    }
    if (ray_attr_is_sorted(w)) {
        ray_t* c = ray_cow(w);
        if (!c || RAY_IS_ERR(c)) return c ? c : ray_error("oom", NULL);
        c->attrs &= ~RAY_ATTR_SORTED;
        w = c;
    }
    return w;
}

/* (.attr.set 'name v) — dispatch on the symbol name. */
ray_t* ray_attr_set_fn(ray_t* name, ray_t* v) {
    if (RAY_IS_ERR(name)) return name;
    if (!name || name->type != -RAY_SYM)
        return ray_error("type", "attr.set: first arg must be a symbol");
    int64_t id = name->i64;
    if (id == ray_sym_intern_runtime("sorted", 6))  return attr_set_sorted(v);
    if (id == ray_sym_intern_runtime("unique", 6))   return attr_set_unique(v);
    if (id == ray_sym_intern_runtime("grouped", 7))  return attr_set_grouped(v);
    if (id == ray_sym_intern_runtime("parted", 6))   return attr_set_parted(v);
    return ray_error("domain", "attr.set: unknown attribute (want sorted/unique/grouped/parted)");
}

/* --------------------------------------------------------------------------
 * Hash-index find — minimum row id whose value equals key, or -1 / -2.
 * -------------------------------------------------------------------------- */

int64_t ray_index_find_row(ray_t* col, int64_t key) {
    /* Float-family: equality has NaN/-0 semantics owned by the scan kernel. */
    if (!col || RAY_IS_ERR(col)) return -2;
    int8_t t = col->type;
    if (t == RAY_F32 || t == RAY_F64) return -2;
    if (hash_byte_keyed(t)) return -2;   /* STR / GUID: see ray_index_find_atom */

    /* Nonzero symbol equality is safe even when other rows are null.  The
     * first row is all this returns, and it is always in the CSR. */
    if (t == RAY_SYM && key == 0) return -2;
    if (!idx_find_fresh(col)) return -2;

    /* Out-of-range key cannot equal any stored value of this type. */
    if (!hash_key_in_range(t, key)) return -1;

    int64_t gid = -1;
    ray_index_t* ix = hash_probe_setup(col, key, &gid);
    if (!ix) return -2;   /* unexpected failure after eligibility passed */
    if (gid < 0) return -1;  /* key provably absent */

    /* CSR: rows are ascending within the group — first slice entry IS the
     * minimum matching row id.  O(1). */
    return hx_get(ix->u.hash.rows, hx_get(ix->u.hash.offs, gid));
}

/* Public wrapper over the internal sorted-ids rowsel builder — consult
 * sites outside this file (the eq+range conjunction in exec.c) construct
 * selections from index slices. */

int64_t ray_index_sym_slices(ray_t* col, ray_t* keys,
                             ray_idx_slice_t** out, ray_t** hdr_out) {
    *out = NULL; *hdr_out = NULL;
    if (!col || !keys) return -1;
    if (col->type != RAY_SYM) return -1;
    ray_idx_kind_t kind = ray_index_kind(col);
    if ((kind != RAY_IDX_HASH && kind != RAY_IDX_PART) ||
        !idx_fresh(col, kind)) return -1;

    bool atom = (keys->type == -RAY_SYM);
    int64_t nkeys;
    if (atom) nkeys = 1;
    else if (keys->type == RAY_SYM && !ray_is_atom(keys)) nkeys = keys->len;
    else return -1;
    if (nkeys <= 0) return 0;

    /* Canonicalize: translate to column-domain ids (absent → drop),
     * sort ascending, collapse duplicates — the DA path's emit order. */
    ray_t* dhdr = ray_alloc((size_t)nkeys * (int64_t)sizeof(int64_t));
    if (!dhdr) return -1;
    int64_t* doms = (int64_t*)ray_data(dhdr);
    int64_t nd = 0;
    for (int64_t i = 0; i < nkeys; i++) {
        ray_t* str = atom ? ray_sym_str(keys->i64) : ray_sym_vec_cell(keys, i);
        if (!str) continue;
        int64_t dom = ray_sym_vec_lookup(col, ray_str_ptr(str), ray_str_len(str));
        if (dom == 0 && kind == RAY_IDX_HASH) { ray_free(dhdr); return -1; }
        if (dom >= 0) doms[nd++] = dom;
    }
    if (nd == 0) { ray_free(dhdr); return 0; }
    qsort(doms, (size_t)nd, sizeof(int64_t), cmp_i64_plain);
    int64_t w = 1;
    for (int64_t i = 1; i < nd; i++)
        if (doms[i] != doms[i - 1]) doms[w++] = doms[i];
    nd = w;

    /* A hash key with delta rows has no contiguous slice: its rows are
     * copied into the slices block after the slice array (one block, freed
     * by the caller as before).  First pass: the room that takes. */
    int64_t extra = 0;
    if (kind == RAY_IDX_HASH && ray_index_hash_delta(ray_index_payload(col->index))) {
        for (int64_t i = 0; i < nd; i++) {
            int64_t gid = -1;
            ray_index_t* ix = hash_probe_setup(col, doms[i], &gid);
            if (!ix) { ray_free(dhdr); return -1; }
            if (gid >= 0 && hx_dcount(ix, gid, NULL) > 0) extra += hx_gsize(ix, gid);
        }
    }
    ray_t* shdr = ray_alloc((size_t)nd * (int64_t)sizeof(ray_idx_slice_t) +
                            (size_t)extra * sizeof(int64_t));
    if (!shdr) { ray_free(dhdr); return -1; }
    ray_idx_slice_t* sl = (ray_idx_slice_t*)ray_data(shdr);
    int64_t* xrows = (int64_t*)(sl + nd);
    int64_t k = 0;
    if (kind == RAY_IDX_HASH) {
        for (int64_t i = 0; i < nd; i++) {
            int64_t gid = -1;
            ray_index_t* ix = hash_probe_setup(col, doms[i], &gid);
            if (!ix) { ray_free(dhdr); ray_free(shdr); return -1; }
            if (gid < 0) continue;
            ray_idx_rows_t rows;
            int64_t n;
            if (hx_dcount(ix, gid, NULL) > 0) {
                n = hx_gcopy(ix, gid, xrows);
                rows = (ray_idx_rows_t){ xrows, false };
                xrows += n;
            } else {
                const ray_t* ofv = ix->u.hash.offs;
                rows = hx_rows(ix->u.hash.rows, hx_get(ofv, gid));
                n = hx_get(ofv, gid + 1) - hx_get(ofv, gid);
            }
            if (n == 0) continue;
            sl[k].dom = doms[i]; sl[k].rows = rows;
            sl[k].first = 0; sl[k].n = n; k++;
        }
    } else {
        ray_index_t* ix = ray_index_payload(col->index);
        ray_t* pkeys = ix->u.part.keys;
        ray_t* starts = ix->u.part.starts;
        ray_t* lens = ix->u.part.lens;
        int64_t np = ix->u.part.n_parts;
        if (!pkeys || !starts || !lens || pkeys->len != np ||
            starts->len != np || lens->len != np) {
            ray_free(dhdr); ray_free(shdr); return -1;
        }
        const uint8_t* pk = (const uint8_t*)ray_data(pkeys);
        const int64_t* ps = (const int64_t*)ray_data(starts);
        const int64_t* pl = (const int64_t*)ray_data(lens);
        for (int64_t i = 0; i < nd; i++) {
            for (int64_t p = 0; p < np; p++) {
                int64_t pdom = ray_read_sym(pk, p, RAY_SYM, pkeys->attrs);
                if (pdom != doms[i]) continue;
                if (pl[p] > 0) {
                    sl[k].dom = doms[i]; sl[k].rows = (ray_idx_rows_t){ NULL, false };
                    sl[k].first = ps[p]; sl[k].n = pl[p]; k++;
                }
                break;
            }
        }
    }
    ray_free(dhdr);
    if (k == 0) { ray_free(shdr); return 0; }
    *out = sl; *hdr_out = shdr;
    return k;
}

ray_t* ray_index_rowsel_from_ids(int64_t nrows, const int64_t* ids,
                                 int64_t n) {
    return rowsel_from_sorted_ids(nrows, ids, n);
}

ray_t* ray_index_rowsel_from_rows(int64_t nrows, ray_idx_rows_t ids, int64_t n) {
    return rowsel_from_sorted_rows(nrows, ids, n);
}

int64_t ray_index_hash_count(ray_t* col, int64_t key) {
    if (!idx_fresh(col, RAY_IDX_HASH) || hash_byte_keyed(col->type)) return -1;
    int64_t gid = -1;
    ray_index_t* ix = hash_probe_setup(col, key, &gid);
    if (!ix) return hash_key_in_range(col->type, key) ? -1 : 0;
    return gid < 0 ? 0 : hx_gsize(ix, gid);
}

int ray_index_hash_group(ray_t* col, int64_t key,
                         ray_idx_rows_t* rows_out, int64_t* n_out, ray_t** hold) {
    *rows_out = (ray_idx_rows_t){ NULL, false };
    *n_out = 0;
    if (!idx_fresh(col, RAY_IDX_HASH)) return -1;
    /* A STR or GUID hash is byte-keyed: an int64 key is not a probe of it,
     * and "out of range" below would wrongly read as provably absent. */
    if (hash_byte_keyed(col->type)) return -1;
    int64_t gid = -1;
    ray_index_t* ix = hash_probe_setup(col, key, &gid);
    if (!ix) {
        /* Out-of-range key on an otherwise-fresh index cannot match any
         * stored value — that is a provable absence, not ineligibility. */
        return hash_key_in_range(col->type, key) ? -1 : 0;
    }
    if (gid < 0) return 0;
    if (!hx_gview(ix, gid, rows_out, n_out, hold)) {
        *rows_out = (ray_idx_rows_t){ NULL, false };
        *n_out = 0;
        return -1;
    }
    return 1;
}

/* --------------------------------------------------------------------------
 * Hash-index find for one atom / a vector of needles (the eval-level `find`,
 * `in` and dict lookup) and the append carry.  Keyed per column type:
 * integer family → value (ray_index_find_row), SYM → the needle re-expressed
 * in the COLUMN's domain, STR and GUID → the needle's bytes.
 *
 * A GUID index holds every row, the zero guid among them, and every guid
 * needle probes its bytes: `find` and `in` match a zero needle to a zero
 * cell whichever side carries HAS_NULLS, so a GUID column's nulls never
 * keep it from its index.
 * -------------------------------------------------------------------------- */

/* Integer-family atom → int64 key.  Returns false for any other atom kind
 * (float and cross-family needles keep the scan's promotion semantics). */
static bool int_atom_key(const ray_t* a, int64_t* k) {
    switch (a->type) {
    case -RAY_I64:
    case -RAY_TIMESPAN: case -RAY_TIMESTAMP: *k = a->i64;            return true;
    case -RAY_I32:
    case -RAY_DATE:
    case -RAY_TIME:      *k = (int64_t)a->i32;   return true;
    case -RAY_I16:       *k = (int64_t)a->i16;   return true;
    case -RAY_BOOL:
    case -RAY_U8:        *k = (int64_t)a->b8;    return true;
    default:             return false;
    }
}

/* A runtime-domain symbol id → this column's domain id, or -1 when the
 * column's domain does not hold the symbol (provably absent). */
static int64_t sym_id_in_col_domain(ray_t* col, int64_t runtime_id) {
    if (ray_sym_vec_domain(col) == ray_sym_runtime_domain()) return runtime_id;
    ray_t* s = ray_sym_str(runtime_id);
    if (!s) return -1;
    return ray_sym_vec_lookup(col, ray_str_ptr(s), ray_str_len(s));
}

int64_t ray_index_find_atom(ray_t* col, ray_t* a) {
    if (!col || RAY_IS_ERR(col) || !a || RAY_IS_ERR(a)) return -2;
    if (!ray_is_atom(a) || RAY_ATOM_IS_NULL(a)) return -2;
    /* SYM mirrors ray_index_find_row: a nonzero symbol probe is sound even
     * when other rows are null, so only freshness is required there. */
    if (!idx_find_fresh(col)) return -2;
    switch (col->type) {
    case RAY_SYM: {
        if (a->type != -RAY_SYM) return -2;
        int64_t id = sym_id_in_col_domain(col, a->i64);
        if (id < 0) return -1;
        return ray_index_find_row(col, id);   /* id 0 (SYM null) → -2 */
    }
    case RAY_STR: {
        if (a->type != -RAY_STR) return -2;
        int64_t gid = -1;
        ray_index_t* ix = hash_probe_setup_str(col, ray_str_ptr(a), ray_str_len(a), &gid);
        if (!ix) return -2;
        if (gid < 0) return -1;
        return hx_get(ix->u.hash.rows, hx_get(ix->u.hash.offs, gid));
    }
    case RAY_GUID: {
        /* the null atom (no payload) left with the check above */
        if (a->type != -RAY_GUID || !a->obj) return -2;
        int64_t gid = -1;
        ray_index_t* ix = hash_probe_setup_guid(col, (const uint8_t*)ray_data(a->obj), &gid);
        if (!ix) return -2;
        if (gid < 0) return -1;
        return hx_get(ix->u.hash.rows, hx_get(ix->u.hash.offs, gid));
    }
    default: {
        /* As ray_index_find_vec: a DATE, TIME or TIMESTAMP meets only its own
         * type by payload (atom_eq never matches a DATE to a TIMESPAN or an
         * int, and meets a TIME or a TIMESTAMP with a TIMESPAN as a
         * duration), and a float column keeps the scan's promotion (#1350). */
        int8_t at = (int8_t)-a->type;
        if (col->type == RAY_F32 || col->type == RAY_F64) return -2;
        if (col->type != at &&
            (col->type == RAY_DATE || col->type == RAY_TIME || col->type == RAY_TIMESTAMP ||
             at == RAY_DATE || at == RAY_TIME || at == RAY_TIMESTAMP))
            return -2;
        int64_t k = 0;
        if (!int_atom_key(a, &k)) return -2;
        return ray_index_find_row(col, k);
    }
    }
}

int ray_index_find_vec(ray_t* col, ray_t* nd, int64_t* out, bool* any_miss) {
    if (!col || RAY_IS_ERR(col) || !nd || RAY_IS_ERR(nd) || !out) return 0;
    if (!ray_is_vec(nd) || ray_is_atom(nd)) return 0;
    if (!idx_find_fresh(col)) return 0;
    int64_t m = nd->len;
    bool miss = false;
    const uint8_t* nb = (const uint8_t*)ray_data(nd);
    bool nd_nulls = (nd->attrs & RAY_ATTR_HAS_NULLS) != 0;

    if (col->type == RAY_SYM) {
        if (nd->type != RAY_SYM) return 0;
        bool same_dom = (ray_sym_vec_domain(col) == ray_sym_vec_domain(nd));
        for (int64_t i = 0; i < m; i++) {
            int64_t id;
            if (same_dom) {
                id = ray_read_sym(nb, i, RAY_SYM, nd->attrs);
            } else {
                ray_t* s = ray_sym_vec_cell(nd, i);
                id = s ? ray_sym_vec_lookup(col, ray_str_ptr(s), ray_str_len(s)) : -1;
            }
            /* id 0 is the SYM null: the scan / hashset own null equality. */
            int64_t r = (id < 0) ? -1 : ray_index_find_row(col, id);
            if (r == -2) return 0;
            if (r < 0) { out[i] = NULL_I64; miss = true; } else out[i] = r;
        }
    } else if (col->type == RAY_STR) {
        if (nd->type != RAY_STR) return 0;
        for (int64_t i = 0; i < m; i++) {
            if (nd_nulls && ray_vec_is_null(nd, i)) { out[i] = NULL_I64; miss = true; continue; }
            size_t l = 0;
            const char* p = ray_str_vec_get(nd, i, &l);
            int64_t gid = -1;
            ray_index_t* ix = hash_probe_setup_str(col, p, l, &gid);
            if (!ix) return 0;
            if (gid < 0) { out[i] = NULL_I64; miss = true; continue; }
            out[i] = hx_get(ix->u.hash.rows, hx_get(ix->u.hash.offs, gid));
        }
    } else if (col->type == RAY_GUID) {
        if (nd->type != RAY_GUID) return 0;
        for (int64_t i = 0; i < m; i++) {
            int64_t gid = -1;
            ray_index_t* ix = hash_probe_setup_guid(col, nb + i * 16, &gid);
            if (!ix) return 0;
            if (gid < 0) { out[i] = NULL_I64; miss = true; continue; }
            out[i] = hx_get(ix->u.hash.rows, hx_get(ix->u.hash.offs, gid));
        }
    } else {
        /* Integer-family column and needles only: float equality (NaN, -0)
         * and cross-family promotion belong to the scan / hashset paths. */
        if (col->type == RAY_F32 || col->type == RAY_F64) return 0;
        if (nd->type == RAY_F32 || nd->type == RAY_F64 || numeric_elem_size(nd->type) == 0) return 0;
        /* A DATE, TIME or TIMESTAMP meets only its own type by payload: atom_eq
         * never matches a DATE to a TIMESPAN or an int, and meets a TIME or a
         * TIMESTAMP with a TIMESPAN as a duration (#1319). */
#define IDX_POINT(t) ((t) == RAY_DATE || (t) == RAY_TIME || (t) == RAY_TIMESTAMP)
        if (col->type != nd->type && (IDX_POINT(col->type) || IDX_POINT(nd->type))) return 0;
#undef IDX_POINT
        for (int64_t i = 0; i < m; i++) {
            if (nd_nulls && ray_vec_is_null(nd, i)) { out[i] = NULL_I64; miss = true; continue; }
            int64_t r = ray_index_find_row(col, set_vec_read_i64(nb, nd->type, i));
            if (r == -2) return 0;
            if (r < 0) { out[i] = NULL_I64; miss = true; } else out[i] = r;
        }
    }
    if (any_miss) *any_miss = miss;
    return 1;
}

/* ---- A hash index extended over appended rows ------------------------------
 *
 * One routine serves the in-place append (ray_index_append_take / _extend,
 * called from vec.c) and the concat carry: hash_extend probes each appended
 * row once against an index whose child vectors the caller holds alone,
 * adding a single-row group for a new key and entering a row under a key
 * it already holds in the delta (hxd_add) — in the CSR that row would
 * belong in the middle of the rows, a re-lay of O(n) per append.  Nothing
 * over the old rows is rehashed. */

/* A heap copy of child vector `v` (same type and length). */
static ray_t* hx_vec_copy(const ray_t* v) {
    ray_t* c = ray_vec_new(v->type, v->len > 0 ? v->len : 1);
    if (!c) return NULL;
    if (RAY_IS_ERR(c)) { ray_error_free(c); return NULL; }
    memcpy(ray_data(c), ray_data((ray_t*)v), (size_t)v->len * (size_t)ray_elem_size(v->type));
    c->len = v->len;
    return c;
}

static bool hx_sole(const ray_t* v) {
    return v && !RAY_IS_ERR(v) && v->mmod == 0 && ray_atomic_load(&((ray_t*)v)->rc) == 1;
}

/* A sole-owned heap copy of hash index `sx`: its head, markers and saved
 * aux, and copies of its four child vectors.  NULL on OOM. */
static ray_t* hash_index_copy(const ray_index_t* sx) {
    ray_t* idx = ray_index_alloc(RAY_IDX_HASH, sx->parent_type, sx->built_for_len);
    if (!idx || RAY_IS_ERR(idx)) return NULL;
    ray_index_t* ix = ray_index_payload(idx);
    memcpy(ix, sx, sizeof(*ix));
    ix->markers &= (uint8_t)~RAY_MARK_MMAP;
    ix->u.hash.table = ix->u.hash.gkeys = ix->u.hash.offs = ix->u.hash.rows = NULL;
    ix->u.hash.table = hx_vec_copy(sx->u.hash.table);
    ix->u.hash.gkeys = ix->u.hash.table ? hx_vec_copy(sx->u.hash.gkeys) : NULL;
    ix->u.hash.offs  = ix->u.hash.gkeys ? hx_vec_copy(sx->u.hash.offs)  : NULL;
    ix->u.hash.rows  = ix->u.hash.offs  ? hx_vec_copy(sx->u.hash.rows)  : NULL;
    /* the delta, copied too: the slot of the new block holds it */
    ix->markers &= (uint8_t)~RAY_MARK_HASH_DELTA;
    if (ix->u.hash.rows && ray_index_hash_delta_rows(sx) > 0) {   /* an emptied one is not copied */
        ray_t* d = hx_vec_copy(ray_index_hash_delta(sx));
        if (!d) { ray_release(idx); return NULL; }
        *ray_index_delta_slot(ix) = d;
        ix->markers |= RAY_MARK_HASH_DELTA;
    }
    if (!ix->u.hash.rows) { ray_release(idx); return NULL; }   /* releases the copies made */
    return idx;
}

/* Key word of group g: an old group's in gkeys, a group this extension
 * added in nk[]. */
static inline uint64_t hx_group_kw(const int64_t* gk, int64_t ng0, const int64_t* nk, int64_t g) {
    return g < ng0 ? (uint64_t)gk[g] : (uint64_t)nk[g - ng0];
}

/* Double the slot table of `ix`, re-placing the ng0 old and na new groups
 * under its home rule.  False on OOM (ix unchanged). */
static bool hx_table_grow(ray_index_t* ix, const int64_t* gk, int64_t ng0,
                          const int64_t* nk, int64_t na) {
    ray_t* old = ix->u.hash.table;
    uint64_t cap = (ix->u.hash.mask + 1) * 2, mask = cap - 1;
    ray_t* nt = ray_vec_new(old->type, (int64_t)cap);
    if (!nt || RAY_IS_ERR(nt)) return false;
    memset(ray_data(nt), 0, (size_t)cap * (size_t)ray_elem_size(old->type));
    nt->len = (int64_t)cap;
    for (int64_t g = 0; g < ng0 + na; g++) {
        uint64_t s = hx_home_m(ix->markers, mask, mix64(hx_group_kw(gk, ng0, nk, g)));
        while (hx_get(nt, (int64_t)s) != 0) s = (s + 1) & mask;
        hx_set(nt, (int64_t)s, g + 1);
    }
    ray_release(old);
    ix->u.hash.table = nt;
    ix->u.hash.mask  = mask;
    return true;
}

/* Append `n` values of `src` (int64) to child vector *vp in its width.
 * Unmarked: the children are the group key words (gkeys), first rows and
 * offsets.  Rows and offsets are never a sentinel.  A key word can equal
 * one (an I64 key's null, or a hash), but gkeys are only read as raw words
 * compared with a probe's word, never through the null flag, and the full
 * build writes them unflagged as well. */
static bool hx_append(ray_t** vp, const int64_t* src, int64_t n, uint32_t* narrow) {
    const void* p = src;
    if ((*vp)->type == RAY_I32) {
        for (int64_t i = 0; i < n; i++) narrow[i] = (uint32_t)src[i];
        p = narrow;
    }
    ray_t* r = ray_vec_append_raw_unmarked(*vp, p, n);   /* see above: no reader of the flag */
    if (!r || RAY_IS_ERR(r)) { if (r) ray_error_free(r); return false; }
    *vp = r;
    return true;
}

/* Commit the `na` groups an extension staged (key words nkw, first rows
 * nrow) to the CSR of `ix`: each holds one row, its offset bound one past
 * the last.  nkw is reused as staging.  False on OOM. */
static bool hx_commit_groups(ray_index_t* ix, int64_t* nkw, const int64_t* nrow,
                             uint32_t* narrow, int64_t na) {
    if (na == 0) return true;
    int64_t nk0 = ix->u.hash.n_keys;
    if (!hx_append(&ix->u.hash.gkeys, nkw, na, narrow) ||
        !hx_append(&ix->u.hash.rows, nrow, na, narrow)) return false;
    for (int64_t j = 0; j < na; j++) nkw[j] = nk0 + j + 1;
    if (!hx_append(&ix->u.hash.offs, nkw, na, narrow)) return false;
    ix->u.hash.n_groups += na;
    ix->u.hash.n_keys   += na;
    return true;
}

/* Delta rows past which the delta of `ix` is folded, `pending` rows yet to
 * join its CSR. */
static inline int64_t hxd_due_at(const ray_index_t* ix, int64_t pending) {
    int64_t q = (ix->u.hash.n_keys + pending) / HXD_FOLD_DIV;
    return q > HXD_FOLD_MIN ? q : HXD_FOLD_MIN;
}

/* The key words of v's rows [r0, r1) into kw[], and 1 into nul[] for a null
 * row the index leaves out (SYM / STR), the numeric ones marked -1 (they
 * drop the index).  One typed pass, so the probe loop below reads plain
 * words.  GUID keys its null like any value. */
static void hx_key_words(ray_t* v, int64_t r0, int64_t r1, uint64_t* kw, int8_t* nul) {
    int8_t t = v->type;
    const uint8_t* base = (const uint8_t*)ray_data(v);
    int64_t n = r1 - r0;
    if (t == RAY_SYM) {
        /* one loop per id width (ray_read_sym switches per call) */
        switch (v->attrs & RAY_SYM_W_MASK) {
#define HXK_SYM(T) for (int64_t i = 0; i < n; i++) { kw[i] = (uint64_t)((const T*)base)[r0 + i]; nul[i] = kw[i] == 0; }
        case RAY_SYM_W8:  HXK_SYM(uint8_t);  break;
        case RAY_SYM_W16: HXK_SYM(uint16_t); break;
        case RAY_SYM_W32: HXK_SYM(uint32_t); break;
        default:
            for (int64_t i = 0; i < n; i++) {
                kw[i] = (uint64_t)ray_read_sym(base, r0 + i, RAY_SYM, v->attrs);
                nul[i] = kw[i] == 0;
            }
            break;
#undef HXK_SYM
        }
        return;
    }
    if (t == RAY_STR || t == RAY_GUID) {
        for (int64_t i = 0; i < n; i++) {
            nul[i] = t == RAY_STR && ray_raw_is_null(t, v->attrs, base, r0 + i);
            kw[i] = nul[i] ? 0 : hash_row_key_word(v, base, r0 + i);
        }
        return;
    }
    if (t == RAY_F32 || t == RAY_F64) {      /* NaN / -0 rules: numeric_key_word */
        for (int64_t i = 0; i < n; i++) {
            kw[i] = numeric_key_word(base, t, r0 + i);
            nul[i] = ray_raw_is_null(t, v->attrs, base, r0 + i) ? -1 : 0;
        }
        return;
    }
    /* integers: the value, sign-extended; a null is the width's sentinel
     * (ray_raw_is_null), and a one-byte type has none */
    switch (numeric_elem_size(t)) {
    case 1:
        for (int64_t i = 0; i < n; i++) { kw[i] = (uint64_t)base[r0 + i]; nul[i] = 0; }
        break;
    case 2:
        for (int64_t i = 0; i < n; i++) {
            int16_t x; memcpy(&x, base + (r0 + i) * 2, 2);
            kw[i] = (uint64_t)(int64_t)x; nul[i] = x == NULL_I16 ? -1 : 0;
        }
        break;
    case 4:
        for (int64_t i = 0; i < n; i++) {
            int32_t x; memcpy(&x, base + (r0 + i) * 4, 4);
            kw[i] = (uint64_t)(int64_t)x; nul[i] = x == NULL_I32 ? -1 : 0;
        }
        break;
    default:
        for (int64_t i = 0; i < n; i++) {
            int64_t x; memcpy(&x, base + (r0 + i) * 8, 8);
            kw[i] = (uint64_t)x; nul[i] = x == NULL_I64 ? -1 : 0;
        }
        break;
    }
}

/* Extend hash index `ix` — its built_for_len rows are v's first n0, its
 * child vectors the caller's alone — over v's rows [n0, n1).  False when it
 * cannot be (the caller then releases the index): a null appended to a
 * numeric column (a SYM or STR null is left out, as the builder leaves it
 * out; GUID's index keys the zero guid like any value), row ids past a
 * narrow table's width, a malformed payload, OOM. */
static bool hash_extend(ray_index_t* ix, ray_t* v, int64_t n0, int64_t n1,
                        ray_index_keep_t* uk, bool* oom) {
    if (ix->kind != RAY_IDX_HASH || ix->built_for_len != n0 || n1 < n0) return false;
    ray_t* gkeys = ix->u.hash.gkeys;
    ray_t* offs  = ix->u.hash.offs;
    ray_t* rows  = ix->u.hash.rows;
    if (!ix->u.hash.table || !gkeys || !offs || !rows) return false;
    int64_t ng0 = ix->u.hash.n_groups, nk0 = ix->u.hash.n_keys, add = n1 - n0;
    if (gkeys->len != ng0 || offs->len != ng0 + 1 || rows->len != nk0 ||
        ix->u.hash.table->len != (int64_t)(ix->u.hash.mask + 1)) return false;
    if (add == 0) return true;
    /* every value a narrow child stores must fit 32 bits: row ids below n1,
     * offsets up to nk0 + add, slot entries up to ng0 + add */
    /* the delta's entries are 32-bit: no index is extended past 2^32 rows */
    if (n1 > (int64_t)UINT32_MAX ||
        (offs->type == RAY_I32 && nk0 + add > (int64_t)UINT32_MAX) ||
        (ix->u.hash.table->type == RAY_I32 && ng0 + add > (int64_t)UINT32_MAX)) return false;

    int8_t t = v->type;
    bool bytes = hash_byte_keyed(t);
    /* Scratch per new group: its key word, its row, then a narrow staging
     * area.  A new group is a key the index lacks: at most one a row, and
     * for a one- or two-byte key (its key word is its value) no more than
     * the type has values.  A count whose bytes a size_t can't hold (a
     * 32-bit target) declines: the caller drops the index, the rows stay.
     * The rows' key words and null marks are read a block at a time. */
    const size_t per_group = 2 * sizeof(int64_t) + sizeof(uint32_t);
    enum { KW_BLK = 4096 };
    int64_t ncap = add;
    if ((t == RAY_BOOL || t == RAY_U8) && ncap > 256) ncap = 256;
    else if (t == RAY_I16 && ncap > 65536) ncap = 65536;
    if ((uint64_t)ncap > (SIZE_MAX - KW_BLK * 9) / per_group) return false;
    ray_t* sc_hdr = NULL;
    int64_t* nkw = (int64_t*)scratch_alloc(&sc_hdr, (size_t)ncap * per_group + KW_BLK * 9);
    if (!nkw) { *oom = true; return false; }
    int64_t* nrow = nkw + ncap;
    uint32_t* narrow = (uint32_t*)(nrow + ncap);
    uint64_t* kwb = (uint64_t*)(narrow + ncap + (ncap & 1));   /* 8-aligned */
    int8_t* nub = (int8_t*)(kwb + KW_BLK);
    const int64_t* gk = (const int64_t*)ray_data(gkeys);
    int64_t na = 0;
    bool repeat = false;
    bool ok = true;
    /* OOM folding: keep the delta, stop trying.  An extension that may be
     * undone (uk: ray_index_write_extend) folds too, so a large write holds
     * no delta past the threshold; its first fold keeps the delta it began
     * with (uk->old_delta), whose entries hx_undo deals back out of the CSR
     * (#2332). */
    bool fold_failed = false;
    int64_t dn = ray_index_hash_delta_rows(ix);
    int64_t due = hxd_due_at(ix, 0);
    const ray_t* tab = ix->u.hash.table;
    uint64_t mask = ix->u.hash.mask;
    uint8_t mk = ix->markers;
    /* the slot table read directly in its width (hx_get re-derives both
     * per call), re-read after it grows */
    const void* tabd = ray_data((ray_t*)tab);
    bool tab32 = tab->type == RAY_I32;
    /* the home slot without a branch: the top bits under
     * RAY_MARK_HASH_HIGH (h >> clz(mask) is below mask + 1), else the low */
    int hsh = (mk & RAY_MARK_HASH_HIGH) ? __builtin_clzll(mask) : 0;
    /* the delta's arrays while it is dense and has room: a repeated key's
     * row is entered here without a call (hxd_add does the rest) */
    int64_t *dw = NULL, *dtab = NULL;
    uint32_t *derow = NULL, *denext = NULL, *degid = NULL;
    /* its entry count, capacity and slot bound in registers (the table
     * writes through int64_t* could alias dw); dw[0] is written back
     * (HX_DELTA_SYNC) before anything else reads the delta */
    int64_t de = 0, dcap = 0, dmaxg = -1;
#define HX_DELTA_LOAD() do {                                                  \
        ray_t* d_ = ray_index_hash_delta(ix);                                 \
        dw = d_ ? hxd_w(d_) : NULL;                                           \
        if (dw && dw[4]) { derow = hxd_erow(dw); denext = hxd_enext(dw);      \
                           degid = hxd_egid(dw); dtab = hxd_tab(dw);          \
                           de = dw[0]; dcap = dw[1]; dmaxg = dw[2]; }         \
        else { dw = NULL; dcap = 0; dmaxg = -1; }                             \
    } while (0)
#define HX_DELTA_SYNC() do { if (dw) dw[0] = de; } while (0)
    HX_DELTA_LOAD();

    for (int64_t b0 = n0; b0 < n1 && ok; b0 += KW_BLK) {
        int64_t b1 = b0 + KW_BLK < n1 ? b0 + KW_BLK : n1;
        hx_key_words(v, b0, b1, kwb, nub);
        for (int64_t r = b0; r < b1; r++) {
            int8_t nl = nub[r - b0];
            if (nl) {
                /* a SYM or STR null row is left out, as the builder leaves
                 * it out (#595); a numeric null drops the index (its
                 * consults want a null-free column) */
                if (nl > 0) continue;
                ok = false; break;
            }
            uint64_t kw = kwb[r - b0];
            uint64_t h = mix64(kw);
            uint64_t slot = (h >> hsh) & mask;
            int64_t g_hit = -1;
            for (;;) {
                int64_t gp1 = tab32 ? (int64_t)((const uint32_t*)tabd)[slot]
                                    : ((const int64_t*)tabd)[slot];
                if (gp1 == 0) break;
                int64_t g = gp1 - 1;
                if ((uint64_t)hx_group_kw(gk, ng0, nkw, g) == kw) {
                    if (!bytes) { g_hit = g; break; }
                    /* a byte-keyed word hit is confirmed on the group's
                     * first row */
                    int64_t first = g < ng0 ? hx_get(rows, hx_get(offs, g)) : nrow[g - ng0];
                    if (hash_rows_eq(v, first, r)) { g_hit = g; break; }
                }
                slot = (slot + 1) & mask;
            }
            if (g_hit >= 0) {
                /* a key already held: the row goes to the delta (#595) */
                repeat = true;
                if (de < dcap && g_hit <= dmaxg) {
                    /* dense with room: hxd_add's work, inline */
                    int64_t e = de++;
                    derow[e] = (uint32_t)r; degid[e] = (uint32_t)g_hit;
                    int64_t* t4 = dtab + g_hit * 4;
                    if (t4[0] == 0) { t4[0] = g_hit + 1; t4[1] = e; t4[2] = e; t4[3] = 1; dw[3]++; }
                    else { denext[t4[2]] = (uint32_t)e; t4[2] = e; t4[3]++; }
                } else {
                    /* a first allocation for a few batches' rows, never
                     * past the fold threshold: small appends don't re-lay
                     * it per doubling, one large one isn't given more than
                     * it keeps */
                    int64_t hint = 4 * (n1 - r);
                    if (hint < 4096) hint = 4096;
                    if (hint > due - dn + 1) hint = due - dn + 1;
                    HX_DELTA_SYNC();
                    if (!hxd_add(ix, g_hit, r, hint)) { ok = false; *oom = true; break; }
                    HX_DELTA_LOAD();
                }
                /* Fold as soon as the delta is due, not at the end: one
                 * large append then never holds a delta bigger than the
                 * threshold.  The staged groups join the CSR first.  A
                 * fold that fails (OOM) keeps the delta, which is complete
                 * either way. */
                if (++dn > due && !fold_failed) {
                    HX_DELTA_SYNC();
                    if (!hx_commit_groups(ix, nkw, nrow, narrow, na)) { ok = false; *oom = true; break; }
                    na = 0;
                    ray_t* d0 = uk && !uk->folded ? ray_index_hash_delta(ix) : NULL;
                    if (d0) ray_retain(d0);   /* held: the fold neither frees nor reuses it */
                    fold_failed = !hx_fold(ix, true);
                    if (uk && !uk->folded && !fold_failed) { uk->folded = true; uk->old_delta = d0; }
                    else if (d0) ray_release(d0);
                    /* a write that may be undone answers as with memory or
                     * raises oom: the index it leaves is the same either way */
                    if (uk && fold_failed) { ok = false; *oom = true; break; }
                    ng0 = ix->u.hash.n_groups;
                    gk = (const int64_t*)ray_data(ix->u.hash.gkeys);
                    offs = ix->u.hash.offs;
                    rows = ix->u.hash.rows;
                    dn = ray_index_hash_delta_rows(ix);
                    due = hxd_due_at(ix, 0);
                    HX_DELTA_LOAD();
                }
                continue;
            }
            /* a new key, in bounds of the scratch (ncap bounds the new keys) */
            if (na == ncap) { ok = false; break; }
            /* keep the table at most half full */
            if ((uint64_t)(ng0 + na + 1) * 2 > mask + 1) {
                if (!hx_table_grow(ix, gk, ng0, nkw, na)) { ok = false; *oom = true; break; }
                tab = ix->u.hash.table;
                tabd = ray_data((ray_t*)tab);
                tab32 = tab->type == RAY_I32;
                mask = ix->u.hash.mask;
                hsh = (mk & RAY_MARK_HASH_HIGH) ? __builtin_clzll(mask) : 0;
                slot = hx_home_m(mk, mask, h);
                while (hx_get(tab, (int64_t)slot) != 0) slot = (slot + 1) & mask;
            }
            hx_set(ix->u.hash.table, (int64_t)slot, ng0 + na + 1);
            nkw[na] = (int64_t)kw;
            nrow[na] = r;
            na++;
            /* the fold threshold counts rows not yet in the CSR */
        }
    }
    HX_DELTA_SYNC();
#undef HX_DELTA_LOAD
#undef HX_DELTA_SYNC
    if (ok && !hx_commit_groups(ix, nkw, nrow, narrow, na)) { ok = false; *oom = true; }
    scratch_free(sc_hdr);
    if (!ok) return false;
    ix->built_for_len   = n1;
    if (repeat) {
        /* A key now has several rows: `unique` is no longer true (as a
         * rebuild would find), and no within-group order is known. */
        ix->markers &= (uint8_t)~RAY_MARK_UNIQUE;
        ix->u.hash.order_sym = -1;
    }
    return true;
}

ray_t* ray_index_append_take(ray_t* v) {
    if (!v || RAY_IS_ERR(v) || !ray_is_vec(v) || (v->attrs & RAY_ATTR_SLICE)) return NULL;
    if (v->type == RAY_STR) return NULL;          /* its appends go through ray_str_vec_append */
    if (!idx_fresh_any(v, RAY_IDX_HASH)) return NULL;
    ray_t* idx = v->index;
    ray_index_t* ix = ray_index_payload(idx);
    if (!ix->u.hash.table || !ix->u.hash.gkeys || !ix->u.hash.offs || !ix->u.hash.rows) return NULL;
    /* A mapped index rides the column file's mapping and holds no reference
     * of v's; a shared one is another holder's too.  Either is copied. */
    bool mapped = idx->mmod == 1;
    bool own = !mapped && !(ix->markers & RAY_MARK_MMAP) &&
               ray_atomic_load(&idx->rc) == 1 &&
               hx_sole(ix->u.hash.table) && hx_sole(ix->u.hash.gkeys) &&
               hx_sole(ix->u.hash.offs) && hx_sole(ix->u.hash.rows) &&
               (!ray_index_hash_delta(ix) || hx_sole(ray_index_hash_delta(ix)));
    ray_t* keep = own ? idx : hash_index_copy(ix);
    if (!keep) return NULL;
    /* Detach as vec_drop_index_inplace does: the saved aux holds no owned
     * reference.  v's reference to its index moves to `keep` when it is
     * that index; a shared one is released, a mapped one held none. */
    memcpy(v->aux, ix->saved_aux, 16);
    v->attrs &= (uint8_t)~RAY_ATTR_HAS_INDEX;
    if (!own && !mapped) ray_release(idx);
    return keep;
}

void ray_index_append_extend(ray_t* v, ray_t* idx, int64_t n0) {
    if (!idx) return;
    if (!v || RAY_IS_ERR(v) || !ray_is_vec(v) ||
        (v->attrs & (RAY_ATTR_SLICE | RAY_ATTR_HAS_INDEX)) ||
        ray_index_payload(idx)->parent_type != v->type ||
        !hash_extend(ray_index_payload(idx), v, n0, v->len, NULL, &(bool){false})) {
        ray_release(idx);
        return;
    }
    attach_finalize(v, idx);
}

/* ---- An index of a vector's own, off a column file's mapping ------------- */

static bool idx_child_mapped(const ray_t* c) {
    return c && !RAY_IS_ERR(c) && c->mmod == 1;
}

bool ray_index_borrows_mapping(ray_t* idx) {
    if (!idx || RAY_IS_ERR(idx)) return false;
    if (idx->mmod == 1) return true;
    ray_index_t* ix = ray_index_payload(idx);
    if (ix->markers & RAY_MARK_MMAP) return true;
    ray_t** slots[4];
    int nch = idx_child_slots(ix, slots);
    for (int i = 0; i < nch; i++)
        if (idx_child_mapped(*slots[i])) return true;
    return false;
}

/* A heap copy of an index's child vector `c`, its header as it was (type,
 * attributes, length, aux: a SYM child's domain, if it names one, gets a
 * reference of the copy's).  NULL on OOM, or for a child no index of a
 * vector holds (a slice, an indexed or STR vector). */
static ray_t* idx_child_copy(ray_t* c) {
    if (!ray_is_vec(c) || c->type == RAY_STR || c->len < 0 ||
        (c->attrs & (RAY_ATTR_SLICE | RAY_ATTR_HAS_INDEX)))
        return NULL;
    uint8_t esz = ray_sym_elem_size(c->type, c->attrs);
    if (esz == 0 || (uint64_t)c->len > SIZE_MAX / esz) return NULL;
    size_t bytes = (size_t)c->len * esz;
    ray_t* d = ray_alloc(bytes ? bytes : esz);
    if (!d || RAY_IS_ERR(d)) return NULL;
    memcpy(d->aux, c->aux, sizeof d->aux);
    d->type  = c->type;
    d->attrs = c->attrs & (uint8_t)~RAY_ATTR_ARENA;
    d->len   = c->len;
    if (bytes) memcpy(ray_data(d), ray_data(c), bytes);
    if (d->type == RAY_SYM && d->sym_domain) ray_sym_domain_retain(d->sym_domain);
    return d;
}

ray_t* ray_index_own_copy(ray_t* idx) {
    if (!idx || RAY_IS_ERR(idx) || idx->type != RAY_INDEX) return NULL;
    ray_index_t* sx = ray_index_payload(idx);
    switch ((ray_idx_kind_t)sx->kind) {
    case RAY_IDX_HASH:
        /* its delta too; one missing an array (a file holds no delta) is
         * copied child for child below, as it is */
        if ((sx->u.hash.table && sx->u.hash.gkeys && sx->u.hash.offs && sx->u.hash.rows) ||
            ray_index_hash_delta(sx))
            return hash_index_copy(sx);
        break;
    case RAY_IDX_UKEY:
        return NULL;                  /* a table's, never a vector's */
    default:
        break;
    }
    ray_t* nb = ray_index_alloc((ray_idx_kind_t)sx->kind, sx->parent_type, sx->built_for_len);
    if (!nb || RAY_IS_ERR(nb)) return NULL;
    ray_index_t* dx = ray_index_payload(nb);
    memcpy(dx, sx, sizeof(*dx));      /* kind, markers, saved aux, scalars */
    dx->markers &= (uint8_t)~(RAY_MARK_MMAP | RAY_MARK_HASH_DELTA);
    ray_t** ss[4];
    ray_t** ds[4];
    int nch = idx_child_slots(sx, ss);
    idx_child_slots(dx, ds);
    for (int i = 0; i < nch; i++) *ds[i] = NULL;   /* the block's release frees only copies */
    for (int i = 0; i < nch; i++) {
        ray_t* c = *ss[i];
        if (!c || RAY_IS_ERR(c)) continue;
        *ds[i] = idx_child_copy(c);
        if (!*ds[i]) { ray_release(nb); return NULL; }
    }
    return nb;
}

/* Carry `src`'s hash index onto `dst`, a fresh vector holding src's rows
 * followed by appended rows: a copy of the index, extended over the tail.
 * Without an index the result is a plain vector, as every concat result was
 * before the carry. */
ray_err_t ray_index_carry_append(ray_t* src, ray_t* dst) {
    if (!src || RAY_IS_ERR(src) || !dst || RAY_IS_ERR(dst)) return RAY_OK;
    if (!ray_is_vec(dst) || dst->type != src->type || dst->len < src->len) return RAY_OK;
    if (dst->attrs & (RAY_ATTR_SLICE | RAY_ATTR_HAS_INDEX)) return RAY_OK;
    if (!idx_find_fresh(src)) return RAY_OK;
    int8_t t = src->type;
    if (t == RAY_F32 || t == RAY_F64) return RAY_OK;
    if (t == RAY_SYM && ray_sym_vec_domain(src) != ray_sym_vec_domain(dst)) return RAY_OK;
    ray_index_t* sx = ray_index_payload(src->index);
    if (!sx->u.hash.table || !sx->u.hash.gkeys || !sx->u.hash.offs || !sx->u.hash.rows) return RAY_OK;
    ray_t* idx = hash_index_copy(sx);
    if (!idx) return RAY_ERR_OOM;
    bool oom = false;
    if (!hash_extend(ray_index_payload(idx), dst, src->len, dst->len, NULL, &oom)) {
        ray_release(idx);
        return oom ? RAY_ERR_OOM : RAY_OK;
    }
    attach_finalize(dst, idx);
    return RAY_OK;
}

/* ---- An index kept through a write that may be undone (#2327) ----------- */

/* Put the saved state of hash index ix back: the groups, keys and delta
 * entries an extension added are cut off, so the index answers for the
 * rows it was built for.  A new group's slot, key, offset and rows sit at
 * the end; linear probing places a slot only in a free one, so clearing
 * the added groups' slots leaves the others where a probe finds them.  A
 * slot table the extension grew stays: hx_table_grow lays the groups in
 * their order, the kept ones before the added, so clearing the added
 * leaves every kept probe whole; only the capacity differs.
 *
 * Without a fold, the CSR is as it was below the added groups, and the
 * delta's table is laid again from the entries kept.  After a fold (the
 * delta was due during a large write), each kept group's slice is its old
 * CSR rows, then its old delta rows, then rows the write added: the old
 * rows lie below n0 and come first, the added ones at or past it.  The
 * delta the write began with (k->old_delta, its entries untouched by the
 * fold) is laid again and put back, and each slice keeps its first rows
 * less that group's old delta rows: the CSR as it was, compacted in place.
 * Allocates nothing. */
static void hx_undo(ray_index_t* ix, ray_index_keep_t* k) {
    ray_t* tab = ix->u.hash.table;
    for (int64_t s = 0; s < tab->len; s++)
        if (hx_get(tab, s) > k->ng) hx_set(tab, s, 0);
    bool folded = k->folded;
    /* the delta to lay again: the one the write began with when a fold
     * replaced it, else the one in the slot under the write's markers
     * (one the write made is read here, before the old markers, which
     * have no delta, go back on) */
    ray_t* d;
    if (folded) {
        ray_t* cur = ray_index_hash_delta(ix);
        if (cur) ray_release(cur);
        d = k->old_delta;
        *ray_index_delta_slot(ix) = d;   /* its reference moves back */
        k->old_delta = NULL;
        k->folded = false;
    } else {
        d = ray_index_hash_delta(ix);
    }
    ix->markers = k->markers;
    if (d && !k->had_delta) {
        ray_release(d);
        *ray_index_delta_slot(ix) = NULL;
    } else if (d) {
        int64_t* w = hxd_w(d);
        memset(hxd_tab(w), 0, (size_t)(w[2] + 1) * 4 * sizeof(int64_t));
        w[0] = k->dn;
        w[3] = 0;
        const uint32_t* egid = hxd_egid(w);
        for (int64_t e = 0; e < k->dn; e++) hxd_place(w, e, (int64_t)egid[e]);
    }
    ray_t* offs = ix->u.hash.offs;
    ray_t* rows = ix->u.hash.rows;
    if (folded) {
        /* every kept group's slice back to its old CSR rows */
        int64_t cur = 0, lo = hx_get(offs, 0);
        for (int64_t g = 0; g < k->ng; g++) {
            int64_t hi = hx_get(offs, g + 1);
            int64_t c = 0;
            while (lo + c < hi && hx_get(rows, lo + c) < k->n0) c++;
            int64_t keep = c - hx_dcount(ix, g, NULL);
            for (int64_t i = 0; i < keep; i++) hx_set(rows, cur + i, hx_get(rows, lo + i));
            hx_set(offs, g, cur);
            cur += keep;
            lo = hi;
        }
        hx_set(offs, k->ng, cur);
    }
    ix->u.hash.gkeys->len = k->ng;
    ix->u.hash.offs->len  = k->ng + 1;
    ix->u.hash.rows->len  = k->nk;
    ix->u.hash.n_groups   = k->ng;
    ix->u.hash.n_keys     = k->nk;
    ix->markers         = k->markers;
    ix->u.hash.order_sym = k->order_sym;
    ix->built_for_len   = k->n0;
}

void ray_index_write_take_slow(ray_t* v, ray_index_keep_t* k) {
    ray_t* idx = v->index;
    /* Detached as vec_drop_index_inplace detaches it, its reference (none
     * for a mapped one) moving to k.  The saved aux holds no reference. */
    memcpy(v->aux, ray_index_payload(idx)->saved_aux, 16);
    v->attrs &= (uint8_t)~RAY_ATTR_HAS_INDEX;
    k->idx = idx;
    k->ext = NULL;
    k->old_delta = NULL;
    k->folded = false;
    k->grown = false;
    k->cells = false;
    k->n0 = v->len;
    /* held only when shared: the write then makes the column a pool of
     * its own anyway, and an index another column shares names that pool
     * (a pool the column holds alone is grown where it is, or moved with
     * its bytes, and holding it would make the write copy it) */
    k->pool = v->type == RAY_STR && v->str_pool && ray_atomic_load(&v->str_pool->rc) > 1
            ? v->str_pool : NULL;
    if (k->pool) ray_retain(k->pool);
}

/* The delta a fold of the extension held for an undo, no longer needed. */
static void hx_keep_drop(ray_index_keep_t* k) {
    if (k->old_delta) ray_release(k->old_delta);
    k->old_delta = NULL;
    k->folded = false;
}

ray_err_t ray_index_write_extend_slow(ray_t* v, ray_index_keep_t* k) {
    ray_t* idx = k->idx;
    ray_index_t* sx = ray_index_payload(idx);
    if (v->len == k->n0) { k->ext = idx; return RAY_OK; }   /* no row added */
    /* what an in-place append keeps (ray_index_append_take); any other
     * index is dropped at the commit, as an append drops it */
    if (v->type == RAY_STR || sx->kind != RAY_IDX_HASH || sx->parent_type != v->type ||
        sx->built_for_len != k->n0 || (v->attrs & RAY_ATTR_SLICE) ||
        !sx->u.hash.table || !sx->u.hash.gkeys || !sx->u.hash.offs || !sx->u.hash.rows)
        return RAY_OK;
    bool own = idx->mmod != 1 && !(sx->markers & RAY_MARK_MMAP) &&
               ray_atomic_load(&idx->rc) == 1 &&
               hx_sole(sx->u.hash.table) && hx_sole(sx->u.hash.gkeys) &&
               hx_sole(sx->u.hash.offs) && hx_sole(sx->u.hash.rows) &&
               (!ray_index_hash_delta(sx) || hx_sole(ray_index_hash_delta(sx)));
    ray_t* ext = own ? idx : hash_index_copy(sx);
    if (!ext) return RAY_ERR_OOM;
    ray_index_t* ix = ray_index_payload(ext);
    ray_t* d = ray_index_hash_delta(ix);
    k->ng = ix->u.hash.n_groups;
    k->nk = ix->u.hash.n_keys;
    k->had_delta = d != NULL;
    k->dn = d ? hxd_w(d)[0] : 0;
    k->markers = ix->markers;
    k->order_sym = ix->u.hash.order_sym;
    bool oom = false;
    if (hash_extend(ix, v, k->n0, v->len, k, &oom)) { k->ext = ext; k->grown = true; return RAY_OK; }
    /* not extended: the index as it was, dropped at the commit (a null in
     * a numeric column) or put back with the rows (OOM) */
    if (own) hx_undo(ix, k);
    else { hx_keep_drop(k); ray_release(ext); }
    return oom ? RAY_ERR_OOM : RAY_OK;
}

/* Attach idx to v without writing a shared snapshot: a shared or mapped
 * index whose saved aux is not v's is dropped instead. */
static void write_reattach(ray_t* v, ray_t* idx) {
    ray_index_t* ix = ray_index_payload(idx);
    bool mapped = idx->mmod == 1;
    if (memcmp(ix->saved_aux, v->aux, 16) != 0) {
        if (mapped || (ix->markers & RAY_MARK_MMAP) || ray_atomic_load(&idx->rc) > 1) {
            if (!mapped) ray_release(idx);
            return;
        }
        memcpy(ix->saved_aux, v->aux, 16);
    }
    v->index = idx;
    if (!(v->attrs & RAY_ATTR_HAS_LINK) && v->type != RAY_STR && v->type != RAY_SYM)
        v->_idx_pad = NULL;
    v->attrs |= RAY_ATTR_HAS_INDEX;
}

void ray_index_write_restore_slow(ray_t* v, ray_index_keep_t* k) {
    ray_t* idx = k->idx;
    /* a pool the write replaced (it was shared, or mapped): the old one
     * back, which holds every byte the old cells read, so the saved aux is
     * the column's again and a shared index goes back on */
    if (k->pool && v->type == RAY_STR && v->str_pool != k->pool) {
        if (v->str_pool) ray_release(v->str_pool);
        v->str_pool = k->pool;
        k->pool = NULL;
    }
    if (k->pool) { ray_release(k->pool); k->pool = NULL; }
    if (k->ext && k->ext != idx) { hx_keep_drop(k); ray_release(k->ext); }   /* a private copy, extended */
    else if (k->grown) hx_undo(ray_index_payload(idx), k);
    hx_keep_drop(k);
    k->ext = NULL;
    k->grown = false;
    k->idx = NULL;
    write_reattach(v, idx);
}

void ray_index_write_commit_slow(ray_t* v, ray_index_keep_t* k) {
    hx_keep_drop(k);
    if (k->pool) { ray_release(k->pool); k->pool = NULL; }
    ray_t* idx = k->idx;
    ray_t* ext = k->cells ? NULL : k->ext;
    if (k->ext && k->ext != idx && !ext) ray_release(k->ext);
    bool grown = k->grown;
    k->idx = k->ext = NULL;
    k->grown = false;
    if (ext && ext != idx && idx->mmod != 1) ray_release(idx);
    if (!ext) {                       /* dropped, as the write drops it */
        if (idx->mmod != 1) ray_release(idx);
        return;
    }
    ray_index_t* ix = ray_index_payload(ext);
    if (ext != idx) {
        memcpy(ix->saved_aux, v->aux, 16);
        ix->saved_attrs = v->attrs & RAY_ATTR_HAS_NULLS;
        v->index = ext;
        if (!(v->attrs & RAY_ATTR_HAS_LINK) && v->type != RAY_STR && v->type != RAY_SYM)
            v->_idx_pad = NULL;
        v->attrs |= RAY_ATTR_HAS_INDEX;
    } else {
        write_reattach(v, ext);
        if (!(v->attrs & RAY_ATTR_HAS_INDEX)) return;
    }
    /* the fold the extension put off, as an append folds a due delta, on
     * the index it extended (its own); one that fails keeps the delta,
     * which is complete */
    if (grown && ray_index_hash_delta_rows(ix) > hxd_due_at(ix, 0)) (void)hx_fold(ix, true);
}

/* ---- Lazy in-memory HASH (index policy) ----------------------------------
 *
 * See idxop.h.  The cache is a small fixed table under a spin lock: probes
 * are rare (one per point-lookup filter), so the lock is never contended in
 * practice.  Allocation, the build and every release run outside it. */

/* A fresh integer chunk zone's whole-column [min, max] over its non-empty
 * chunks, or false (no such zone, or every chunk empty).  *nc_eff: the
 * non-empty chunks. */
static bool chunk_zone_extrema(const ray_t* col, int64_t* gmin, int64_t* gmax, uint32_t* nc_eff) {
    if (!col || RAY_IS_ERR(col) || !ray_is_vec(col) || (col->attrs & RAY_ATTR_SLICE)) return false;
    if (numeric_elem_size(col->type) == 0 || col->type == RAY_F32 || col->type == RAY_F64) return false;
    if (ray_index_kind(col) != RAY_IDX_CHUNK_ZONE) return false;
    const ray_index_t* ix = ray_index_payload(col->index);
    if (ix->built_for_len != col->len || ix->u.chunk_zone.is_f64) return false;
    uint32_t nc = ix->u.chunk_zone.n_chunks;
    if (nc == 0 || !ix->u.chunk_zone.mins || !ix->u.chunk_zone.maxs) return false;
    const int64_t* mins = (const int64_t*)ray_data(ix->u.chunk_zone.mins);
    const int64_t* maxs = (const int64_t*)ray_data(ix->u.chunk_zone.maxs);
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    uint32_t n_eff = 0;
    for (uint32_t g = 0; g < nc; g++) {
        if (mins[g] > maxs[g]) continue;               /* all-null chunk */
        if (mins[g] < lo) lo = mins[g];
        if (maxs[g] > hi) hi = maxs[g];
        n_eff++;
    }
    if (n_eff == 0) return false;
    *gmin = lo; *gmax = hi;
    if (nc_eff) *nc_eff = n_eff;
    return true;
}

bool ray_idx_int_bounds(ray_t* col, int64_t* lo, int64_t* hi) {
    if (chunk_zone_extrema(col, lo, hi, NULL)) return true;
    if (!idx_fresh(col, RAY_IDX_ZONE) || (col->attrs & RAY_ATTR_SLICE)) return false;
    if (numeric_elem_size(col->type) == 0 || col->type == RAY_F32 || col->type == RAY_F64) return false;
    const ray_index_t* ix = ray_index_payload(col->index);
    if (ix->u.zone.n_nulls >= col->len) return false;   /* no value: min = max = 0 */
    *lo = ix->u.zone.min_i; *hi = ix->u.zone.max_i;
    return true;
}

bool ray_idx_zone_excludes(const ray_t* col, int64_t key) {
    int64_t lo, hi;
    return chunk_zone_extrema(col, &lo, &hi, NULL) && (key < lo || key > hi);
}

/* Every member of `set` (of element type st) lies outside [lo, hi], the
 * extrema of a column of type ct.  A DATE, TIME or TIMESTAMP set against a
 * column of another of those types is read in the column's units
 * (temporal_recast), and a member no cell of the column's type can hold
 * lies outside. */
static bool zone_excludes_set(int8_t ct, const ray_t* set, int64_t lo, int64_t hi) {
    const uint8_t* sb = (const uint8_t*)ray_data((ray_t*)set);
    bool temporal = temporal_cross(ct, set->type);
    for (int64_t i = 0; i < set->len; i++) {
        int64_t v = set_vec_read_i64(sb, set->type, i);
        if (RAY_UNLIKELY(temporal) && !temporal_recast(set->type, v, ct, &v)) continue;
        if (v >= lo && v <= hi) return false;
    }
    return true;
}

bool ray_idx_zone_excludes_set(const ray_t* col, const ray_t* set) {
    int64_t lo, hi;
    if (!set || RAY_IS_ERR(set) || ray_is_atom(set)) return false;
    if (numeric_elem_size(set->type) == 0 || set->type == RAY_F32 || set->type == RAY_F64) return false;
    if (!chunk_zone_extrema(col, &lo, &hi, NULL)) return false;
    return zone_excludes_set(col->type, set, lo, hi);
}

bool ray_idx_lazy_hash_wanted(const ray_t* col) {
    int64_t gmin, gmax;
    uint32_t n_eff = 0;
    if (!chunk_zone_extrema(col, &gmin, &gmax, &n_eff)) return false;
    const ray_index_t* ix = ray_index_payload(col->index);
    uint32_t nc = ix->u.chunk_zone.n_chunks;
    if (nc < 4 || n_eff < 4) return false;
    const int64_t* mins = (const int64_t*)ray_data(ix->u.chunk_zone.mins);
    const int64_t* maxs = (const int64_t*)ray_data(ix->u.chunk_zone.maxs);
    uint64_t range = (uint64_t)gmax - (uint64_t)gmin; /* full I64 width: wraps correctly */
    if (range == 0) return false;
    double span_sum = 0.0;
    for (uint32_t g = 0; g < nc; g++) {
        if (mins[g] > maxs[g]) continue;
        span_sum += (double)((uint64_t)maxs[g] - (uint64_t)mins[g]);
    }
    if ((span_sum / (double)n_eff) / (double)range <= 0.5) return false;
    int esz = numeric_elem_size(col->type);
    uint64_t cap = 8, want = 2u * (uint64_t)col->len;
    while (cap < want) cap <<= 1;
    return cap * 8u + (uint64_t)col->len * 8u <= 5u * (uint64_t)col->len * (uint64_t)esz;
}

/* chunk_zone_extrema over the directory of a CHUNK_ZONE generation-2
 * column: a chunk without statistics is the synthesized zone's empty chunk
 * (INT64_MAX / INT64_MIN), which chunk_zone_extrema skips. */
static bool enc_chunk_zone_extrema(ray_t* encv, int64_t* gmin, int64_t* gmax,
                                   uint32_t* nc_eff, uint32_t* nc_all) {
    ray_enccol_t* e = enc_zone_col(encv, RAY_IDX_CHUNK_ZONE);
    if (!e || numeric_elem_size(e->type) == 0 || e->type == RAY_F32 || e->type == RAY_F64) return false;
    if (e->n_chunks == 0) return false;
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    uint32_t n_eff = 0;
    for (int64_t c = 0; c < e->n_chunks; c++) {
        ray_enc_chunk_stat_t st; ray_enccol_chunk_stat(e, c, &st);
        if (!st.has_minmax) continue;
        if (st.min < lo) lo = st.min;
        if (st.max > hi) hi = st.max;
        n_eff++;
    }
    if (n_eff == 0) return false;
    *gmin = lo; *gmax = hi;
    if (nc_eff) *nc_eff = n_eff;
    if (nc_all) *nc_all = (uint32_t)e->n_chunks;
    return true;
}

bool ray_enc_zone_excludes(ray_t* encv, int64_t key) {
    int64_t lo, hi;
    return enc_chunk_zone_extrema(encv, &lo, &hi, NULL, NULL) && (key < lo || key > hi);
}

bool ray_enc_zone_excludes_set(ray_t* encv, const ray_t* set) {
    int64_t lo, hi;
    if (!set || RAY_IS_ERR(set) || ray_is_atom(set)) return false;
    if (numeric_elem_size(set->type) == 0 || set->type == RAY_F32 || set->type == RAY_F64) return false;
    if (!enc_chunk_zone_extrema(encv, &lo, &hi, NULL, NULL)) return false;
    return zone_excludes_set(ray_enccol_of(encv)->type, set, lo, hi);
}

bool ray_enc_lazy_hash_wanted(ray_t* encv) {
    int64_t gmin, gmax;
    uint32_t n_eff = 0, nc = 0;
    if (!enc_chunk_zone_extrema(encv, &gmin, &gmax, &n_eff, &nc)) return false;
    ray_enccol_t* e = ray_enccol_of(encv);
    if (nc < 4 || n_eff < 4) return false;
    uint64_t range = (uint64_t)gmax - (uint64_t)gmin; /* full I64 width: wraps correctly */
    if (range == 0) return false;
    double span_sum = 0.0;
    for (int64_t c = 0; c < e->n_chunks; c++) {
        ray_enc_chunk_stat_t st; ray_enccol_chunk_stat(e, c, &st);
        if (!st.has_minmax) continue;
        span_sum += (double)((uint64_t)st.max - (uint64_t)st.min);
    }
    if ((span_sum / (double)n_eff) / (double)range <= 0.5) return false;
    int esz = numeric_elem_size(e->type);
    uint64_t cap = 8, want = 2u * (uint64_t)e->len;
    while (cap < want) cap <<= 1;
    return cap * 8u + (uint64_t)e->len * 8u <= 5u * (uint64_t)e->len * (uint64_t)esz;
}

#define LAZY_SLOTS 64
#define LAZY_HASH_BYTES_PER_ROW 58     /* the converters' hash-build figure, per row */
/* An entry is built (hcol set), pending (hcol NULL: a wanted column whose
 * probes are still answered by the scan; work = rows those scans read), or
 * declined (over budget, or its build failed: later probes do not retry).
 * Only a built entry holds bytes.
 *
 * A generation-2 column probed before it is materialized is a memo keyed by
 * its encoded payload (enc, not referenced: enccol_free drops it through
 * ray_idx_lazy_forget_enc, so a memo never keeps a dropped table's mapping
 * alive); its key is then only a non-NULL slot marker, never dereferenced
 * or compared.  A build materializes the column, and the built entry is
 * keyed by that materialization, as any plain column's. */
typedef struct {
    const ray_t* key; ray_t* col; ray_t* hcol;
    const ray_enccol_t* enc;
    int64_t bytes; int64_t work; uint64_t tick; bool declined;
} lazy_ent_t;
static lazy_ent_t  g_lazy[LAZY_SLOTS];
static int64_t     g_lazy_bytes;
static uint64_t    g_lazy_tick;
static atomic_flag g_lazy_lock = ATOMIC_FLAG_INIT;
static _Atomic(int) g_lazy_fail;       /* test hook: 1 = next build "oom", 2 = "cancel" */

void ray_idx_lazy_test_fail_build(const char* code) {
    atomic_store(&g_lazy_fail, !code ? 0 : strcmp(code, "cancel") == 0 ? 2 : 1);
}

static void lazy_lock(void)   { while (atomic_flag_test_and_set_explicit(&g_lazy_lock, memory_order_acquire)) RAY_CPU_RELAX(); }
static void lazy_unlock(void) { atomic_flag_clear_explicit(&g_lazy_lock, memory_order_release); }

/* References taken out of the table under the lock, released after it. */
typedef struct { ray_t* objs[2 * LAZY_SLOTS + 2]; int n; } lazy_drop_t;
static void lazy_take(lazy_drop_t* d, int i) {
    g_lazy_bytes -= g_lazy[i].bytes;
    if (g_lazy[i].hcol) d->objs[d->n++] = g_lazy[i].hcol;
    if (g_lazy[i].col)  d->objs[d->n++] = g_lazy[i].col;
    memset(&g_lazy[i], 0, sizeof g_lazy[i]);
}
static void lazy_drop(lazy_drop_t* d) {
    for (int i = 0; i < d->n; i++) ray_release(d->objs[i]);
    d->n = 0;
}
/* The published materialization of an encoded payload, or NULL. */
static const ray_t* lazy_enc_decoded(const ray_enccol_t* e) {
    if (atomic_load_explicit(&e->once.state, memory_order_acquire) != RAY_ENC_ONCE_DONE) return NULL;
    return e->decoded;
}
/* The entry for col (a plain vector or a RAY_ENCCOL header): keyed by col,
 * a memo of col's encoded payload, or (an encoded header whose column is
 * published) keyed by its materialization; a plain col also meets the memo
 * of the payload it materializes.  So a column's probes meet one entry
 * whatever its materialization state, and whichever header copy probes. */
static int lazy_find(const ray_t* col) {
    const ray_enccol_t* ce = NULL;
    const ray_t* cdec = NULL;
    if (col->type == RAY_ENCCOL) {
        ce = ray_enccol_of((ray_t*)col);
        if (ce) cdec = lazy_enc_decoded(ce);
    }
    for (int i = 0; i < LAZY_SLOTS; i++) {
        if (!g_lazy[i].key) continue;
        const ray_enccol_t* me = g_lazy[i].enc;
        if (me) {
            if (me == ce || (!ce && lazy_enc_decoded(me) == col)) return i;
            continue;
        }
        if (g_lazy[i].key == col || (cdec && g_lazy[i].key == cdec)) return i;
    }
    return -1;
}
/* Entries whose column only the cache still holds: its table is gone (a
 * reload, a dropped variable), so nothing can probe it again.  Taken into d,
 * which keeps a dead table's copy and its mapped files (a pruned store
 * generation) from living on until budget pressure. */
static void lazy_sweep_locked(lazy_drop_t* d) {
    for (int i = 0; i < LAZY_SLOTS; i++)
        if (g_lazy[i].col && ray_atomic_load(&g_lazy[i].col->rc) == 1) lazy_take(d, i);
}
/* A free slot, else the least recently used memo (pending or declined:
 * cheap to lose), else the least recently used built entry, emptied into d. */
static int lazy_slot(lazy_drop_t* d) {
    lazy_sweep_locked(d);
    int lru_memo = -1, lru_built = -1;
    for (int i = 0; i < LAZY_SLOTS; i++) {
        if (!g_lazy[i].key) return i;
        int* lru = g_lazy[i].hcol ? &lru_built : &lru_memo;
        if (*lru < 0 || g_lazy[i].tick < g_lazy[*lru].tick) *lru = i;
    }
    int v = lru_memo >= 0 ? lru_memo : lru_built;
    lazy_take(d, v);
    return v;
}

/* The key's rows, element type, shape test and plain column.  A
 * generation-2 key (its RAY_ENCCOL) answers the first three from its header
 * and directory; lazy_plain materializes it, and runs only when a build fires. */
static int64_t lazy_len(const ray_t* key)  { return key->type == RAY_ENCCOL ? ray_enccol_of((ray_t*)key)->len : key->len; }
static int8_t  lazy_type(const ray_t* key) { return key->type == RAY_ENCCOL ? ray_enccol_of((ray_t*)key)->type : key->type; }
static bool    lazy_wanted(ray_t* key)     { return key->type == RAY_ENCCOL ? ray_enc_lazy_hash_wanted(key) : ray_idx_lazy_hash_wanted(key); }
static ray_t*  lazy_plain(ray_t* key)      { return key->type == RAY_ENCCOL ? ray_enccol_materialize(key) : key; }

/* Record col without an index: pending (this probe's scan counted as its
 * first work) or declined.  An entry another probe made meanwhile stands. */
static void lazy_memo(ray_t* col, bool declined) {
    lazy_drop_t d = { .n = 0 };
    lazy_lock();
    int i = lazy_find(col);
    if (i >= 0) {
        if (declined && !g_lazy[i].hcol) g_lazy[i].declined = true;
    } else {
        int s = lazy_slot(&d);
        bool enc = col->type == RAY_ENCCOL;            /* a payload memo, unreferenced */
        if (!enc) ray_retain(col);
        g_lazy[s] = (lazy_ent_t){ .key = col, .col = enc ? NULL : col,
                                  .enc = enc ? ray_enccol_of(col) : NULL,
                                  .work = declined ? 0 : lazy_len(col),
                                  .tick = ++g_lazy_tick, .declined = declined };
    }
    lazy_unlock();
    lazy_drop(&d);
}
static void lazy_decline(ray_t* col) { lazy_memo(col, true); }

ray_t* ray_idx_lazy_lookup(const ray_t* col) {
    lazy_lock();
    int i = col ? lazy_find(col) : -1;
    ray_t* r = i >= 0 ? g_lazy[i].hcol : NULL;
    if (r) ray_retain(r);                               /* taken under the lock */
    lazy_unlock();
    return r;
}

int64_t ray_idx_lazy_work(const ray_t* col) {
    lazy_lock();
    int i = col ? lazy_find(col) : -1;
    int64_t w = i < 0 || g_lazy[i].declined ? -1 : g_lazy[i].hcol ? 0 : g_lazy[i].work;
    lazy_unlock();
    return w;
}

/* The index block of col's cached copy, as a .idx.uses key (compared,
 * never dereferenced), or NULL. */
static const void* lazy_use_key(const ray_t* col) {
    lazy_lock();
    int i = col ? lazy_find(col) : -1;
    const void* k = i >= 0 && g_lazy[i].hcol ? (const void*)g_lazy[i].hcol->index : NULL;
    lazy_unlock();
    return k;
}

static ray_t* lazy_hash_keyed(ray_t* key, ray_t** out) {
    lazy_drop_t dead = { .n = 0 };
    lazy_lock();
    lazy_sweep_locked(&dead);
    int hit = lazy_find(key);
    if (hit >= 0) {
        lazy_ent_t* e = &g_lazy[hit];
        e->tick = ++g_lazy_tick;
        if (e->hcol) {
            ray_retain(e->hcol);
            *out = e->hcol;
            lazy_unlock();
            lazy_drop(&dead);
            return NULL;
        }
        /* Pending: the scan answers until the rows earlier probes scanned
         * pay for the build (RAY_IDX_LAZY_BUILD_PROBES). */
        if (e->declined || e->work < (int64_t)(RAY_IDX_LAZY_BUILD_PROBES - 1) * lazy_len(key)) {
            if (!e->declined) e->work += lazy_len(key);      /* this probe scans */
            lazy_unlock();
            lazy_drop(&dead);
            return NULL;
        }
        lazy_unlock();                                  /* repeated enough: build now */
        lazy_drop(&dead);
    } else {
        lazy_unlock();
        lazy_drop(&dead);
        /* The shape is decided from the zone's chunk extrema (O(chunks),
         * nothing built), so a column it rejects is simply asked again. */
        if (!lazy_wanted(key)) return NULL;
    }
    int64_t budget = ray_sys_ram_limit() / 4;
    if (budget <= 0) return NULL;                       /* no runtime: no budget, no cache */
    int64_t bytes = lazy_len(key) * (int64_t)(numeric_elem_size(lazy_type(key)) + LAZY_HASH_BYTES_PER_ROW);
    if (bytes > budget) { lazy_decline(key); return NULL; }
    if (hit < 0) { lazy_memo(key, false); return NULL; } /* first probe: the scan answers */
    ray_t* plain = lazy_plain(key);                     /* generation 2: the one materialization */
    if (!plain || RAY_IS_ERR(plain)) {
        if (!plain) { lazy_decline(key); return ray_error("oom", "lazy hash"); }
        if (strcmp(ray_err_code(plain), "cancel") != 0) lazy_decline(key);
        return plain;
    }
    int fail = atomic_exchange(&g_lazy_fail, 0);
    ray_t* h = fail == 2 ? ray_error("cancel", "interrupted")
             : fail == 1 ? ray_error("oom", "lazy hash")
             : attach_via(plain, ray_index_attach_hash);      /* copy-on-write: plain is never modified */
    if (!h) { lazy_decline(key); return ray_error("oom", "lazy hash"); }
    if (RAY_IS_ERR(h)) {
        /* an interrupted build is the query's cancellation, not the column's */
        if (strcmp(ray_err_code(h), "cancel") != 0) lazy_decline(key);
        return h;
    }
    if (ray_index_kind(h) != RAY_IDX_HASH) { ray_release(h); lazy_decline(key); return NULL; }

    lazy_drop_t d = { .n = 0 };
    lazy_lock();
    int i = lazy_find(key);
    if (i >= 0 && g_lazy[i].hcol) {
        /* Another probe built and published it first: use that one. */
        g_lazy[i].tick = ++g_lazy_tick;
        ray_retain(g_lazy[i].hcol);
        *out = g_lazy[i].hcol;
        lazy_unlock();
        ray_release(h);
        return NULL;
    }
    if (i >= 0) lazy_take(&d, i);                       /* its pending (or declined) memo */
    lazy_sweep_locked(&d);                              /* dead entries go before live ones */
    while (g_lazy_bytes + bytes > budget) {             /* least recently used first */
        int lru = -1;
        for (int k = 0; k < LAZY_SLOTS; k++)
            if (g_lazy[k].hcol && (lru < 0 || g_lazy[k].tick < g_lazy[lru].tick)) lru = k;
        if (lru < 0) break;
        lazy_take(&d, lru);
    }
    int s = lazy_slot(&d);
    ray_retain(plain);                                  /* generation 2: keyed by its materialization */
    g_lazy[s] = (lazy_ent_t){ .key = plain, .col = plain, .hcol = h, .bytes = bytes, .tick = ++g_lazy_tick };
    g_lazy_bytes += bytes;
    ray_retain(h);
    *out = h;
    lazy_unlock();
    lazy_drop(&d);
    return NULL;
}

ray_t* ray_idx_lazy_hash(ray_t* col, ray_t** out) {
    *out = NULL;
    if (!col || RAY_IS_ERR(col) || !ray_is_vec(col)) return NULL;
    return lazy_hash_keyed(col, out);
}

ray_t* ray_idx_lazy_hash_enc(ray_t* encv, ray_t** out) {
    *out = NULL;
    if (!encv || RAY_IS_ERR(encv) || encv->type != RAY_ENCCOL) return NULL;
    ray_enccol_t* e = ray_enccol_of(encv);
    if (!e || e->kind != RAY_ENCCOL_SINGLE) return NULL;
    return lazy_hash_keyed(encv, out);
}

void ray_idx_lazy_forget(const ray_t* col) {
    if (!col) return;
    lazy_drop_t d = { .n = 0 };
    lazy_lock();
    int i = lazy_find(col);
    if (i >= 0) lazy_take(&d, i);
    lazy_unlock();
    lazy_drop(&d);
}

void ray_idx_lazy_forget_enc(const ray_enccol_t* e) {
    if (!e) return;
    lazy_drop_t d = { .n = 0 };
    lazy_lock();
    for (int i = 0; i < LAZY_SLOTS; i++) if (g_lazy[i].enc == e) lazy_take(&d, i);
    lazy_unlock();
    lazy_drop(&d);
}

void ray_idx_lazy_clear(void) {
    lazy_drop_t d = { .n = 0 };
    lazy_lock();
    for (int i = 0; i < LAZY_SLOTS; i++) if (g_lazy[i].key) lazy_take(&d, i);
    lazy_unlock();
    lazy_drop(&d);
}

int64_t ray_idx_lazy_count(void) {
    int64_t n = 0;
    lazy_lock();
    for (int i = 0; i < LAZY_SLOTS; i++) n += g_lazy[i].hcol != NULL;   /* built entries */
    lazy_unlock();
    return n;
}

int64_t ray_idx_lazy_entries(void) {
    int64_t n = 0;
    lazy_lock();
    for (int i = 0; i < LAZY_SLOTS; i++) n += g_lazy[i].key != NULL;
    lazy_unlock();
    return n;
}

int64_t ray_idx_lazy_bytes(void) {
    lazy_lock();
    int64_t b = g_lazy_bytes;
    lazy_unlock();
    return b;
}
