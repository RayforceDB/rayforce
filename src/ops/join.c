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
#include "ops/hash.h"
#include "ops/idxop.h"
#include "lang/internal.h"  /* collection_elem, store_typed_elem */
#include "table/domain.h"   /* ray_sym_domain_xlat: join_sym_xlat */
#include "store/enccol.h"    /* ray_enccol_is_parted: left columns pass through encoded */

/* Test knob: force the legacy build-on-right behavior so the differential
 * harness can compare swap vs no-swap in one binary. */
bool ray_join_no_build_swap = false;
/* Diagnostic: how many radix inner-joins built on the smaller (left) side. */
uint64_t ray_join_build_swaps = 0;
/* Test knob: force every radix join to fall back to the chained path, so the
 * differential harness can compare radix-build vs chained-build on ordinary data. */
bool ray_join_force_dup_fallback = false;
/* Perf-gate bypass: disable the auto dup-fallback so the differential harness
 * can measure the pre-fix O(dup²) build in the same binary.  Independent of
 * ray_join_force_dup_fallback (which forces the fallback); this disables the
 * auto-trip only. */
bool ray_join_no_dup_fallback = false;
/* Diagnostic: radix joins that fell back due to pathological key duplication. */
uint64_t ray_join_dup_fallbacks = 0;
/* Diagnostic: radix joins routed to the chained path upfront because the
 * build side carries more all-null key rows than RADIX_DUP_RUN_MAX (#458). */
uint64_t ray_join_null_fallbacks = 0;
/* Test knob: suppress the null-free key fast path (#597) so the differential
 * harness can compare it against the null-aware loops in one binary. */
bool ray_join_force_null_checks = false;
/* Diagnostic: joins whose key columns were all proven null-free. */
uint64_t ray_join_nullfree_keys = 0;
/* Test knob: suppress the right-side key bitmap prefilter (#595) so the
 * differential harness can compare it against the plain probe. */
bool ray_join_no_prefilter = false;
/* Diagnostic: chained joins that probed through the key prefilter, and the
 * left rows it rejected before hashing (count pass only, so once per row). */
uint64_t ray_join_prefilter_builds = 0;
_Atomic(uint64_t) ray_join_prefilter_skips = 0;

/* #595 step 3: see join_index_choose.  A kill switch for the index path,
 * set from C (the differential tests compare against an unindexed copy
 * instead, which reaches the same scan). */
bool ray_join_no_index_probe = false;
uint64_t ray_join_index_probes = 0;

/* #599: probe-side rows from which the chained probe goes to the pool, set by
 * (.sys.join.par.min).  The default reproduces the morsel rule — a probe of
 * more than one JOIN_MORSEL splits — so a value at or below it changes
 * nothing.  Raising it trades latency for CPU on joins under the floor.  Read
 * once per join, relaxed: a concurrent set takes effect from the next join. */
static _Atomic(int64_t) g_join_par_min = RAY_JOIN_PAR_MIN_DEFAULT;
int64_t ray_join_par_min(void) {
    return atomic_load_explicit(&g_join_par_min, memory_order_relaxed);
}
void ray_join_set_par_min(int64_t rows) {
    atomic_store_explicit(&g_join_par_min, rows, memory_order_relaxed);
}
/* Diagnostic: chained-probe passes (count, fill) dispatched to the pool. */
_Atomic(uint64_t) ray_join_par_probes = 0;

/* ── #597: null-free key proof ───────────────────────────────────────────
 * ray_vec_is_null is an out-of-line call (no LTO), and the join makes one
 * per key column per row in hash_row_keys plus two per key column per
 * hash-chain step in join_keys_eq — on both the count and the fill pass.
 * A profiled service spent 13% of its samples there.  Prove ONCE per join
 * that no key column can hold a null and the loops drop the call entirely.
 *
 * SYM/STR nulls are canonical empty payloads (id 0 / length 0) that
 * HAS_NULLS does not track, so text columns are proven by the chunked,
 * vectorized zero-scan from #533 rather than by the flag — which is why
 * the flag alone would not have helped a SYM-keyed join.  Everything else
 * is the flag, read through slices by ray_vec_may_have_nulls; a set flag
 * is taken at face value (a column that merely may hold a null keeps the
 * null-aware path) so the proof stays O(n) and never degrades into the
 * per-element walk ray_vec_has_nulls would do.
 *
 * An absent key column is not a null cell: hash_row_keys skips it and
 * join_keys_eq rejects the pair before either reaches the null test, so
 * it cannot affect the proof. */
static bool join_key_col_nullfree(const ray_t* v) {
    if (!v) return true;
    /* A key slot may hold an OP_CONST literal, i.e. an atom, whose null
     * state is RAY_ATOM_IS_NULL and not the vector attrs the proof reads.
     * Nothing in the current tree builds such a key, so this is a guard
     * rather than a fix: refuse to prove what this function cannot see. */
    if (ray_is_atom(v)) return false;
    if (v->type == RAY_SYM || v->type == RAY_STR) return !ray_vec_text_has_nulls(v);
    return !ray_vec_may_have_nulls(v);
}

/* Both sides must be clean: join_keys_eq tests the left and the right cell.
 *
 * Flag-readable columns are settled first, in one O(1) pass, so a nullable
 * numeric key short-circuits the whole proof before any text column is
 * scanned.  A failed proof on a text column still costs a partial scan
 * (~8ms on a 4M-row SYM column, measured) with nothing to show for it —
 * that is the price of a payload-encoded null, and only nullable SYM/STR
 * keys pay it. */
static bool join_key_col_scanned(const ray_t* v) {
    return v && !ray_is_atom(v) && (v->type == RAY_SYM || v->type == RAY_STR);
}

static bool join_keys_nullfree(ray_t* const* l_vecs, ray_t* const* r_vecs,
                               uint32_t n_keys) {
    if (ray_join_force_null_checks) return false;
    for (uint32_t k = 0; k < n_keys; k++) {
        if (!join_key_col_scanned(l_vecs[k]) && !join_key_col_nullfree(l_vecs[k])) return false;
        if (!join_key_col_scanned(r_vecs[k]) && !join_key_col_nullfree(r_vecs[k])) return false;
    }
    for (uint32_t k = 0; k < n_keys; k++) {
        if (join_key_col_scanned(l_vecs[k]) && !join_key_col_nullfree(l_vecs[k])) return false;
        if (join_key_col_scanned(r_vecs[k]) && !join_key_col_nullfree(r_vecs[k])) return false;
    }
    return true;
}

static int join_store_key_cell(ray_t* dst, int64_t dst_row,
                               ray_t* src, int64_t src_row) {
    if (!dst || !src || dst_row < 0 || src_row < 0) return -1;

    if (ray_vec_may_have_nulls(src) && ray_vec_is_null(src, src_row)) {
        ray_vec_set_null(dst, dst_row, true);
        return 0;
    }

    if (dst->type == RAY_STR && src->type == RAY_STR) {
        size_t len = 0;
        const char* s = ray_str_vec_get(src, src_row, &len);
        ray_t* r = ray_str_vec_set(dst, dst_row, s ? s : "", s ? len : 0);
        return (r && !RAY_IS_ERR(r)) ? 0 : -1;
    }

    /* SYM to SYM by id: raw within one domain, else this one string looked
     * up (interned, for a runtime output) in dst's domain.  The atom route
     * below would re-express the cell as a runtime id through the domain's
     * LUT, interning src's WHOLE vocabulary for a right-only row. */
    if (dst->type == RAY_SYM && src->type == RAY_SYM) {
        struct ray_sym_domain_s* sd = ray_sym_vec_domain(src);
        struct ray_sym_domain_s* dd = ray_sym_vec_domain(dst);
        int64_t pos = ray_read_sym(ray_data(src), src_row, RAY_SYM, src->attrs);
        if (sd != dd) {
            ray_t* s = ray_sym_domain_str(sd, pos);
            if (!s) return -1;
            pos = dd == ray_sym_runtime_domain()
                ? ray_sym_intern_stored(ray_str_ptr(s), ray_str_len(s))
                : ray_sym_domain_find(dd, ray_str_ptr(s), ray_str_len(s));
            if (pos < 0) return -1;   /* not in the output's file vocabulary */
        }
        uint8_t w = dst->attrs & RAY_SYM_W_MASK;
        if (w != RAY_SYM_W64 && (uint64_t)pos > ((1ull << (8u << w)) - 1ull))
            return -1;                /* position does not fit the column width */
        ray_write_sym(ray_data(dst), dst_row, (uint64_t)pos, RAY_SYM, dst->attrs);
        return 0;
    }

    int allocated = 0;
    ray_t* elem = collection_elem(src, src_row, &allocated);
    if (!elem || RAY_IS_ERR(elem)) {
        if (allocated && elem) ray_release(elem);
        return -1;
    }
    int rc = store_typed_elem(dst, dst_row, elem);
    if (allocated) ray_release(elem);
    return rc;
}

/* Equi-joins only (#3510): a DATE against TIME or TIMESTAMP compared in
 * days, not nanoseconds, so no date is saturated into a valid instant.  A
 * DATE keeps its day number; a TIME or TIMESTAMP that is a whole day
 * becomes that day's number, any other one JOIN_DAY_NONE, which no date
 * takes (|day| <= INT32_MAX).  Equal exactly when `==` says so. */
#define JOIN_TK_DAY   4
#define JOIN_DAY_NS   INT64_C(86400000000000)
#define JOIN_DAY_NONE INT64_MAX

/* A full join's right-only key stored in the left key column when the two
 * key types differ (#3510): the value as the pair compared, stored exactly
 * or not at all.  `kind` is JOIN_TK_F64 (a float side: by value),
 * JOIN_TK_NS (DATE or TIME against another temporal type: by instant) or
 * JOIN_TK_I64 (two integer-read types: by stored number), chosen once per
 * key by join_store_key_kind.  -1, the caller's domain error, for a key the
 * column cannot hold: 2.5, 1e300 or 2^53+1 where it does not fit, a
 * TIMESTAMP at noon into DATE, a number past the column's width or on its
 * null sentinel, a null into a BOOL or U8 column.  A null stays null. */
static int join_store_key_conv(ray_t* dst, int64_t dst_row,
                               ray_t* src, int64_t src_row, int kind) {
    int8_t dt = dst->type, st = src->type;
    if (ray_vec_may_have_nulls(src) && ray_vec_is_null(src, src_row)) {
        if (dt == RAY_BOOL || dt == RAY_U8) return -1;
        return ray_vec_set_null_checked(dst, dst_row, true) == RAY_OK ? 0 : -1;
    }
    void* d = ray_data(dst);
    const void* s = ray_data(src);
    bool sf = st == RAY_F64 || st == RAY_F32;
    if (kind == JOIN_TK_F64 && (dt == RAY_F64 || dt == RAY_F32)) {
        double v;
        if (sf) {
            v = st == RAY_F64 ? ((const double*)s)[src_row] : (double)((const float*)s)[src_row];
        } else {                                /* an integer: exactly or not */
            int64_t iv = read_col_i64(s, src_row, st, src->attrs);
            v = dt == RAY_F32 ? (double)(float)iv : (double)iv;
            if (!(v < 9223372036854775808.0) || (int64_t)v != iv) return -1;
        }
        if (dt == RAY_F64) { ((double*)d)[dst_row] = v; return 0; }
        float f = (float)v;
        if ((double)f != v) return -1;
        ((float*)d)[dst_row] = f;
        return 0;
    }
    int64_t v;
    if (sf) {                                   /* a float into an integer */
        double fv = st == RAY_F64 ? ((const double*)s)[src_row] : (double)((const float*)s)[src_row];
        if (!(fv >= -9223372036854775808.0 && fv < 9223372036854775808.0)) return -1;
        v = (int64_t)fv;
        if ((double)v != fv) return -1;
    } else {
        v = read_col_i64(s, src_row, st, src->attrs);
        if (kind == JOIN_TK_NS) {               /* nanoseconds, then dst's unit */
            if (st == RAY_DATE && __builtin_mul_overflow(v, JOIN_DAY_NS, &v)) return -1;
            if (st == RAY_TIME) v *= 1000000;
            int64_t unit = dt == RAY_DATE ? JOIN_DAY_NS : dt == RAY_TIME ? 1000000 : 1;
            if (v % unit) return -1;
            v /= unit;
        }
    }
    int64_t lo, hi;                             /* inclusive: no null sentinel */
    switch (dt) {
    case RAY_BOOL: lo = 0;             hi = 1;         break;
    case RAY_U8:   lo = 0;             hi = UINT8_MAX; break;
    case RAY_I16:  lo = INT16_MIN + 1; hi = INT16_MAX; break;
    case RAY_I32: case RAY_DATE: case RAY_TIME:
                   lo = INT32_MIN + 1; hi = INT32_MAX; break;
    default:       lo = INT64_MIN + 1; hi = INT64_MAX; break;
    }
    if (v < lo || v > hi) return -1;
    write_col_i64(d, dst_row, v, dt, dst->attrs);
    return 0;
}

/* The way join_store_key_conv stores a right-only key of type st in a key
 * column of type dt, decided once per key: JOIN_TK_TYPE (0) for the same
 * type or a pair it does not convert (LIST, STR, SYM, GUID: the plain
 * join_store_key_cell). */
static int join_eq_key_kind(int8_t a, int8_t b);
static bool join_key_reads_i64(int8_t t) {
    switch (t) {
    case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
    case RAY_DATE: case RAY_TIME: case RAY_TIMESTAMP: case RAY_TIMESPAN:
        return true;
    default:
        return false;
    }
}
static int join_store_key_kind(int8_t dt, int8_t st) {
    if (dt == st) return JOIN_TK_TYPE;
    int k = join_eq_key_kind(dt, st);
    if (k == JOIN_TK_F64) return JOIN_TK_F64;
    if (k == JOIN_TK_NS || k == JOIN_TK_DAY) return JOIN_TK_NS;
    return join_key_reads_i64(dt) && join_key_reads_i64(st) ? JOIN_TK_I64 : JOIN_TK_TYPE;
}

/* A full join's key output column re-expressed in the runtime domain, for
 * when a right-only key cannot be stored in the left column's FILE domain
 * (another symfile's string it lacks, or a position past the column's
 * width).  The first `n` cells are taken over; the rest are filled by the
 * caller.  Only the strings the cells name are interned: each distinct id
 * is looked up once (ray_sym_domain_xlat), and only an id the runtime table
 * does not hold yet is interned — never the file's whole vocabulary.  W64,
 * as runtime ids do not fit a narrow file width; null (id 0) stays 0.
 * Borrows `col`. */
static ray_t* join_sym_out_to_runtime(ray_t* col, int64_t n) {
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(col);
    ray_t* out = ray_sym_vec_new(RAY_SYM_W64, col->len);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = col->len;
    int64_t* o = (int64_t*)ray_data(out);
    const void* cdata = ray_data(col);
    for (int64_t r = 0; r < n; r++) o[r] = ray_read_sym(cdata, r, RAY_SYM, col->attrs);
    if (ray_sym_domain_xlat(dom, ray_sym_runtime_domain(), o, n, o) < 0) {
        ray_release(out);
        return ray_error("oom", NULL);
    }
    for (int64_t r = 0; r < n; r++) {
        if (o[r] >= 0) continue;
        ray_t* s = ray_sym_domain_str(dom, ray_read_sym(cdata, r, RAY_SYM, col->attrs));
        int64_t id = s ? ray_sym_intern_stored(ray_str_ptr(s), ray_str_len(s)) : -1;
        if (id < 0) {
            ray_release(out);
            return s ? ray_error("oom", NULL)
                     : ray_error("domain", "full-join: key cell outside its symbol file");
        }
        o[r] = id;
    }
    return out;
}

/* ── Hash helper (shared by radix and chained HT join paths) ──────────── */

/* Resolve a STR cell directly from its 16-byte descriptor.  Join hashing and
 * equality execute once per input/matched row; calling ray_str_vec_get there
 * repeatedly re-runs type/range checks and hides the descriptor prefix fast
 * path from the compiler.  The join has already validated both the type and
 * row bounds, so retain only the slice adjustment and pool resolution here. */
static inline const ray_str_t* join_str_cell(ray_t* col, int64_t row,
                                              const char** pool_out) {
    ray_t* owner = col;
    if (col->attrs & RAY_ATTR_SLICE) {
        owner = col->slice_parent;
        row += col->slice_offset;
    }
    *pool_out = (owner->str_pool && !RAY_IS_ERR(owner->str_pool))
              ? (const char*)ray_data(owner->str_pool) : NULL;
    return &((const ray_str_t*)ray_data(owner))[row];
}

/* The radix STR specialization calls this only after the complete cached
 * 32-bit hashes match.  Shared-pool offsets are exact identities; otherwise
 * one content comparison preserves collision-safe equality. */
static inline bool join_str_eq_hashed(const ray_str_t* a, const char* pool_a,
                                      const ray_str_t* b, const char* pool_b) {
    if (a->len != b->len) return false;
    if (a->len == 0) return true;
    if (!ray_str_is_inline(a) && pool_a && pool_a == pool_b &&
        a->pool_off == b->pool_off) return true;
    const char* pa = ray_str_t_ptr(a, pool_a);
    const char* pb = ray_str_t_ptr(b, pool_b);
    return memcmp(pa, pb, a->len) == 0;
}

/* Hash payload for a null key cell.  One canonical value per key POSITION
 * (the ray_hash_combine chain below still mixes in k), so every null in a
 * given key column lands in the same bucket on both sides of the join —
 * the precondition for join_keys_eq's null == null.  Any collision with a
 * real key's hash is resolved by join_keys_eq, as for any other hash. */
#define JOIN_NULL_KEY_HASH INT64_C(0x5B7A6D3F2E1C0A94)

/* RAY_KEY_SPAN_* bits over both sides' LIST key columns, folded with the
 * nullfree proof into the flags every key hash and compare reads. */
static uint8_t join_key_flags(ray_t* const* l_vecs, ray_t* const* r_vecs,
                              uint32_t n_keys, bool nullfree) {
    int spans = 0;
    for (uint32_t k = 0; k < n_keys; k++) {
        if (l_vecs[k] && l_vecs[k]->type == RAY_LIST) spans |= ray_key_spans(l_vecs[k]);
        if (r_vecs[k] && r_vecs[k]->type == RAY_LIST) spans |= ray_key_spans(r_vecs[k]);
    }
    return (uint8_t)((nullfree ? 1u : 0u) | ((unsigned)spans << 1));
}

/* Join key flags, built once per join (join_key_flags): bit 0 says no key
 * column can hold a null (#597); the bits above hold the RAY_KEY_SPAN_*
 * bits of every LIST key cell on either side, so LIST cells hash with the
 * spans atom_eq needs and no coarser (#1373). */
#define JOIN_KF_NULLFREE 1u
#define JOIN_KF_SPANS(kf) ((int)((kf) >> 1))

static uint64_t hash_row_keys(ray_t** key_vecs, uint32_t n_keys, int64_t row,
                              uint8_t kf) {
    bool nullfree = kf & JOIN_KF_NULLFREE;
    uint64_t h = 0;
    for (uint32_t k = 0; k < n_keys; k++) {
        ray_t* col = key_vecs[k];
        if (!col) continue;
        uint64_t kh;
        if (!nullfree && ray_vec_is_null(col, row)) {
            /* null == null: hash every null cell alike instead of giving the
             * row a private hash.  A per-row hash made a null key unmatchable
             * even against itself, so `anti-join [c] X X` came back non-empty
             * and a null-keyed left-join row missed its real match. */
            kh = ray_hash_i64(JOIN_NULL_KEY_HASH);
        } else if (col->type == RAY_STR) {
            const char* pool = NULL;
            const ray_str_t* str = join_str_cell(col, row, &pool);
            kh = ray_str_is_inline(str)
               ? ray_hash_bytes(str->data, str->len)
               : ray_str_t_hash32(str, pool);
        } else if (col->type == RAY_GUID) {
            kh = ray_hash_bytes((const uint8_t*)ray_data(col) + row * 16, 16);
        } else if (col->type == RAY_F64) {
            kh = ray_hash_f64(((double*)ray_data(col))[row]);
        } else if (col->type == RAY_LIST) {
            /* A LIST key cell hashes as group and distinct hash it, with the
             * span bits of both sides' LIST keys (join_key_flags), so the
             * hash agrees with atom_eq across them (#1373). */
            kh = ray_key_hash(((ray_t**)ray_data(col))[row], JOIN_KF_SPANS(kf));
        } else {
            /* A SYM cell id is a position in the COLUMN's domain; the two
             * sides of a SYM key pair share one domain by the time any row
             * is hashed (join_align_sym_keys), so the raw id is the key. */
            int64_t kv = read_col_i64(ray_data(col), row, col->type, col->attrs);
            kh = ray_hash_i64(kv);
        }
        h = (k == 0) ? kh : ray_hash_combine(h, kh);
    }
    return h;
}

/* ── SYM key domains ──────────────────────────────────────────────────────
 * hash_row_keys and join_keys_eq read SYM key cells as raw ids, which only
 * compare within ONE domain.  A key pair whose sides resolve over two
 * domains (a splayed column against a runtime literal, two tables with
 * different symfiles) is aligned once, here in sequential setup: the side
 * that is cheaper to translate gets a W64 copy re-expressed as positions
 * in the OTHER side's domain, by string lookup of each distinct id.  No
 * lookup interns: ray_sym_domain_find probes the runtime table (ray_sym_find)
 * or the symfile's reverse index.  The join used to canonicalize every SYM
 * key to a runtime id through the per-domain LUT instead, which interns the
 * domain's WHOLE vocabulary into the global table — never freed, and
 * O(|vocabulary|) however small the joined tables are (a 30 x 10 row join
 * over columns of a 100M-row table took 97 s and 35 GB the first time).
 *
 * The key vectors array holds, per side, the vectors the hash and compare
 * read (a translated copy or the table's column) and the table's own
 * column (join_keys_orig): output cells, such as the full-join key fill,
 * are always taken from the latter so results keep their cells and domain.
 *
 * Translating a side costs one lookup per distinct id the pair has not
 * met before (the source domain keeps what each translation into a target
 * found: ray_sym_domain_xlat), plus — when the target is a FILE domain —
 * its reverse index, built on the first find over that symfile (the cost
 * `(= col "x")` pays) and kept by the domain.  So a FILE side against a
 * runtime side is translated into the runtime table unless it has far
 * more rows than the other side has rows plus the symfile has entries
 * (measured on 2M-row columns: translating the rows beat indexing the
 * vocabulary up to about 1:1).  A repeat of the same join is then a hash
 * lookup per distinct id and no string find.  Where the output does not
 * depend on the ids (join_align_sym_keys' `any_ids`), a FILE target whose
 * index a find already built costs its lookups only, and two FILE sides
 * of JOIN_SYM_RT_ROWS rows together at most that are both small against
 * their targets' vocabularies (two string columns of one table with
 * per-column symbol files) are both re-expressed as runtime ids instead:
 * each cell's string interned, the rows' strings only, so neither symbol
 * file is read whole. */
#define JOIN_KEYS_ARRAYS 4

static inline ray_t** join_keys_orig(ray_t** key_vecs, size_t key_slots, int side) {
    return key_vecs + (size_t)(2 + side) * key_slots;
}

/* Test hook: ids the SYM key translations resolved by string lookup (the
 * misses of the per-pair cache) since process start. */
static _Atomic(uint64_t) g_join_sym_finds;
uint64_t ray_join_test_sym_finds(void) { return atomic_load(&g_join_sym_finds); }

/* `src`'s cells as positions in `dst`'s domain (W64, adopting that domain).
 * An absent string becomes -1: it equals no cell of `dst`, whose ids are
 * >= 0.  The null is id 0 in every domain and stays 0, so null == null
 * keeps holding across the pair. */
static ray_t* join_sym_xlat(ray_t* src, ray_t* dst) {
    int64_t n = src->len;
    ray_t* out = ray_sym_vec_new(RAY_SYM_W64, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    int64_t* o = (int64_t*)ray_data(out);
    const void* sdata = ray_data(src);
    for (int64_t r = 0; r < n; r++) o[r] = ray_read_sym(sdata, r, RAY_SYM, src->attrs);
    /* in place: the pair's cache answers every repeat of an id */
    int64_t finds = ray_sym_domain_xlat(ray_sym_vec_domain(src), ray_sym_vec_domain(dst), o, n, o);
    if (finds < 0) { ray_release(out); return ray_error("oom", NULL); }
    atomic_fetch_add_explicit(&g_join_sym_finds, (uint64_t)finds, memory_order_relaxed);
    ray_sym_vec_adopt_domain(out, dst);
    return out;
}

/* Rows of both sides at most, for them to be re-expressed as runtime ids:
 * the runtime table keeps what is interned for the life of the process,
 * so a join adds at most this many strings to it, and its interns cost
 * about what JOIN_SYM_XLAT_ROW lookups each do.  The same bound as
 * RAY_SYM_LUT_SMALL, below which a dictionary's whole vocabulary is
 * interned into the runtime table already (ray_sym_domain_runtime_id). */
#define JOIN_SYM_RT_ROWS RAY_SYM_LUT_SMALL

/* `src`'s cells as runtime ids (W64, the runtime domain): each cell's
 * string interned, through the domain's LUT only when one is built
 * (ray_sym_domain_runtime_ids_rows).  The null stays 0. */
static ray_t* join_sym_runtime(ray_t* src) {
    int64_t n = src->len;
    ray_t* out = ray_sym_vec_new(RAY_SYM_W64, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = n;
    if (!ray_sym_domain_runtime_ids_rows(ray_sym_vec_domain(src), ray_data(src), src->attrs, n,
                                         (int64_t*)ray_data(out))) {
        ray_release(out);
        return ray_error("oom", NULL);
    }
    return out;
}

/* What translating `side` into `target`'s domain costs, in symfile
 * entries indexed: one lookup per row (memoized per distinct id) weighs
 * JOIN_SYM_XLAT_ROW of them, and a FILE target adds its entry count for
 * the reverse index the first find over it builds -- unless `any_ids`
 * and a find has built it already.  Measured on a 6M-entry compressed
 * symfile against 2M rows of distinct ids: the index 65 ns and 130 B per
 * entry, the lookups 150 ns per row. */
#define JOIN_SYM_XLAT_ROW 2
static int64_t join_sym_xlat_cost(ray_t* side, ray_t* target, bool any_ids) {
    struct ray_sym_domain_s* td = ray_sym_vec_domain(target);
    bool built = td == ray_sym_runtime_domain() || (any_ids && ray_sym_domain_find_ready(td));
    return side->len * JOIN_SYM_XLAT_ROW + (built ? 0 : ray_sym_domain_count(td));
}

/* ── Key pairs of two types (#3510) ──────────────────────────────────────
 * hash_row_keys and join_keys_eq hash and compare a cell by its OWN
 * column's type, so two equal values of two types (1 and 1.0, a date and
 * its midnight) met nowhere.  A pair the as-of join's time keys convert
 * (join_eq_key_kind: a float against a number, DATE or TIME against
 * another temporal type) is turned, once per join and before any hash,
 * into the int64 keys the as-of conversion gives (join_tkey_fn): F64 order
 * keys (equal exactly when the doubles are equal, the two zeros alike),
 * nanoseconds, or days for a DATE pair (no date saturates into an instant).
 * Each side whose data are not already those keys gets an I64 copy whose
 * null cells, set in the same bulk pass, are NULL_I64 (which no converted
 * value takes), so null == null holds as before; the pair then hashes and
 * compares as I64 against I64 (or TIMESTAMP / TIMESPAN data, read
 * alike).  Every other pair -- integers of
 * two widths, an integer against a TIMESTAMP or TIMESPAN -- keeps its
 * stored numbers; the front ends refuse the pairs that do not compare
 * (join_key_types_comparable). */
static int join_time_class(int8_t t);
static ray_t* join_eq_keys(ray_t* col, int kind);

static ray_t* join_align_num_key(ray_t** lp, ray_t** rp) {
    ray_t* lc = *lp;
    ray_t* rc = *rp;
    int kind = join_eq_key_kind(lc->type, rc->type);
    if (kind == JOIN_TK_TYPE || kind == JOIN_TK_I64) return NULL;
    for (int side = 0; side < 2; side++) {
        ray_t* x = join_eq_keys(side ? rc : lc, kind);
        if (!x) continue;                       /* its own data are the keys */
        if (RAY_IS_ERR(x)) return x;            /* join_keys_drop frees *lp */
        if (side) *rp = x; else *lp = x;
    }
    return NULL;
}

/* Whether a key of type a can be joined to one of type b (#3510): a
 * symbol meets only a symbol (a LIST key too), a float only a number or a
 * float, and any other LIST pair keeps comparing cell by cell (a LIST
 * meets only a LIST).  Checked once per key by the front ends; STR has its
 * own check there. */
bool join_key_types_comparable(int8_t a, int8_t b) {
    if (a == b) return true;
    if (a == RAY_SYM || b == RAY_SYM) return false;
    if (a == RAY_LIST || b == RAY_LIST) return true;
    bool fa = a == RAY_F64 || a == RAY_F32, fb = b == RAY_F64 || b == RAY_F32;
    if (!fa && !fb) return true;
    int8_t o = fa ? b : a;      /* the other side: a float with a number, */
    return join_time_key_kind(a, b) != JOIN_TK_TYPE ||  /* else one that */
           !(o == RAY_BOOL || join_time_class(o));      /* reads no number */
}

/* Aligns every cross-domain SYM key pair (see above); on return each pair
 * the hash and compare read shares one domain.  A pair of two types that
 * compares by converted value gets its converted keys here as well
 * (join_align_num_key).  Records the tables' own
 * columns in the orig arrays first, so join_keys_drop can tell a translated
 * copy from a borrowed column.  Returns an error atom on OOM, else NULL.
 *
 * `any_ids`: the caller's output does not depend on the id space the keys
 * are hashed in (a mask or anti-join keeps left rows in their order; the
 * chained table lists each left row's matches in right row order, whatever
 * the ids), so the two rules that choose by what a domain holds now -- an
 * index already built, both sides into the runtime table -- may apply.
 * The radix path's rows come out partition by partition, by the keys'
 * hashes: for it the side is chosen as it always was, by row and entry
 * counts only, and its rows keep their order. */
static ray_t* join_align_sym_keys(ray_t** key_vecs, size_t key_slots, uint32_t n_keys,
                                  bool any_ids) {
    ray_t** l = key_vecs;
    ray_t** r = key_vecs + key_slots;
    for (uint32_t k = 0; k < n_keys; k++) {
        join_keys_orig(key_vecs, key_slots, 0)[k] = l[k];
        join_keys_orig(key_vecs, key_slots, 1)[k] = r[k];
    }
    for (uint32_t k = 0; k < n_keys; k++) {
        ray_t* lc = l[k];
        ray_t* rc = r[k];
        if (!lc || !rc || !ray_is_vec(lc) || !ray_is_vec(rc)) continue;
        if (lc->type != rc->type) {
            ray_t* e = join_align_num_key(&l[k], &r[k]);
            if (e) return e;
            continue;
        }
        if (lc->type != RAY_SYM) continue;
        struct ray_sym_domain_s* ld = ray_sym_vec_domain(lc);
        struct ray_sym_domain_s* rd = ray_sym_vec_domain(rc);
        if (ld == rd) continue;
        int64_t cl = join_sym_xlat_cost(lc, rc, any_ids), cr = join_sym_xlat_cost(rc, lc, any_ids);
        /* neither side runtime and few rows: both rows into the runtime
         * table, when that is cheaper than either side into the other's
         * domain.  A row there is one intern (a small memo of recent
         * positions skips some repeats, not every one), weighed as a
         * lookup: within JOIN_SYM_RT_ROWS rows the difference is small. */
        if (any_ids && ld != ray_sym_runtime_domain() && rd != ray_sym_runtime_domain() &&
            lc->len + rc->len <= JOIN_SYM_RT_ROWS &&
            (lc->len + rc->len) * JOIN_SYM_XLAT_ROW < (cl < cr ? cl : cr)) {
            ray_t* xl = join_sym_runtime(lc);
            if (RAY_IS_ERR(xl)) return xl;
            ray_t* xr = join_sym_runtime(rc);
            if (RAY_IS_ERR(xr)) { ray_release(xl); return xr; }
            l[k] = xl;
            r[k] = xr;
            continue;
        }
        bool xl_left = cl <= cr;
        ray_t* x = xl_left ? join_sym_xlat(lc, rc) : join_sym_xlat(rc, lc);
        if (RAY_IS_ERR(x)) return x;
        if (xl_left) l[k] = x; else r[k] = x;
    }
    return NULL;
}

/* Frees the key vectors array, releasing the translated copies it holds. */
static void join_keys_drop(ray_t* key_vecs_hdr, size_t key_slots) {
    ray_t** key_vecs = (ray_t**)ray_data(key_vecs_hdr);
    for (size_t i = 0; i < 2 * key_slots; i++) {
        ray_t* orig = key_vecs[2 * key_slots + i];
        if (orig && key_vecs[i] != orig) ray_release(key_vecs[i]);
    }
    scratch_free(key_vecs_hdr);
}

/* ============================================================================
 * Radix-partitioned hash join
 *
 * Four-phase pipeline:
 *   Pass 1: Partition both sides by radix bits of hash (parallel)
 *   Pass 2: Per-partition build + probe with open-addressing HT (parallel)
 *   Pass 3: Gather output columns from matched pairs (parallel)
 *   Pass 4: Fallback to chained HT for small joins (< RAY_PARALLEL_THRESHOLD)
 * ============================================================================ */

/* Partition entry: row index + cached hash */
typedef struct {
    uint32_t row_idx;
    uint32_t hash;
} join_radix_entry_t;

/* Per-partition descriptor */
typedef struct {
    join_radix_entry_t* entries;     /* partition buffer (from ray_alloc) */
    ray_t*               entries_hdr; /* ray_alloc header for freeing */
    uint32_t            count;       /* number of entries in partition */
} join_radix_part_t;

/* Choose radix bits so each partition's HT working set fits in cache.
 * HT working set per partition ≈ 2x right entries × 8B = 16B per right row. */
static uint8_t radix_join_bits(int64_t right_rows) {
    /* HT working set: 2x capacity × 8B slot = 16B per right row */
    size_t right_bytes = (size_t)right_rows * 16;
    if (right_bytes <= RAY_JOIN_L2_TARGET)
        return RAY_JOIN_MIN_RADIX;

    /* R = ceil(log2(right_bytes / L2_TARGET)) */
    uint8_t r = 0;
    size_t target = RAY_JOIN_L2_TARGET;
    while (target < right_bytes && r < RAY_JOIN_MAX_RADIX) {
        target *= 2;
        r++;
    }
    if (r < RAY_JOIN_MIN_RADIX) r = RAY_JOIN_MIN_RADIX;
    return r;
}

/* Context for parallel hash pre-computation */
typedef struct {
    ray_t**    key_vecs;
    uint32_t  n_keys;
    uint32_t* hashes;    /* output: hash[row] */
    const ray_str_t* str_desc; /* one-key STR specialization, else NULL */
    const char*       str_pool;
    uint8_t      nullfree;  /* #597: no key column can hold a null */
} join_radix_hash_ctx_t;

static void join_radix_hash_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    join_radix_hash_ctx_t* c = (join_radix_hash_ctx_t*)raw;
    if (c->str_desc) {
        const ray_str_t* desc = c->str_desc;
        const char* pool = c->str_pool;
        for (int64_t r = start; r < end; r++) {
            const ray_str_t* str = &desc[r];
            c->hashes[r] = ray_str_is_inline(str)
                           ? (uint32_t)ray_hash_bytes(str->data, str->len)
                           : ray_str_t_hash32(str, pool);
        }
        return;
    }
    for (int64_t r = start; r < end; r++)
        c->hashes[r] = (uint32_t)hash_row_keys(c->key_vecs, c->n_keys, r, c->nullfree);
}

static join_radix_hash_ctx_t join_radix_hash_ctx(ray_t** keys, uint32_t n_keys,
                                                  uint32_t* hashes, uint8_t nullfree) {
    join_radix_hash_ctx_t c = {
        .key_vecs = keys, .n_keys = n_keys, .hashes = hashes,
        .str_desc = NULL, .str_pool = NULL, .nullfree = nullfree,
    };
    if (n_keys == 1 && keys[0] && keys[0]->type == RAY_STR) {
        ray_t* col = keys[0];
        ray_t* owner = col;
        int64_t off = 0;
        if (col->attrs & RAY_ATTR_SLICE) {
            owner = col->slice_parent;
            off = col->slice_offset;
        }
        c.str_desc = (const ray_str_t*)ray_data(owner) + off;
        c.str_pool = (owner->str_pool && !RAY_IS_ERR(owner->str_pool))
                   ? (const char*)ray_data(owner->str_pool) : NULL;
    }
    return c;
}

/* Context for parallel partition histogram + scatter (pre-computed hashes).
 * Uses fixed row assignment: task i processes rows [i*chunk, (i+1)*chunk).
 * This ensures histogram and scatter see the same row ranges per task,
 * enabling non-atomic per-worker scatter offsets. */
typedef struct {
    uint32_t* hashes;
    uint32_t  radix_mask;
    uint8_t   radix_shift;
    uint32_t  n_parts;
    uint32_t  n_workers;
    int64_t   nrows;
    uint32_t* histograms;   /* [n_workers][n_parts] flat array */
} join_radix_hist_ctx_t;

static void join_radix_hist_fn(void* raw, uint32_t wid, int64_t task_start, int64_t task_end) {
    (void)wid; (void)task_end;
    join_radix_hist_ctx_t* c = (join_radix_hist_ctx_t*)raw;
    /* Fixed row range for this task */
    uint32_t tid = (uint32_t)task_start;
    int64_t chunk = (c->nrows + (int64_t)c->n_workers - 1) / (int64_t)c->n_workers;
    int64_t start = (int64_t)tid * chunk;
    int64_t end = start + chunk;
    if (end > c->nrows) end = c->nrows;
    if (start >= c->nrows) return;

    uint32_t* hist = c->histograms + tid * c->n_parts;
    uint32_t mask = c->radix_mask;
    uint8_t shift = c->radix_shift;

    for (int64_t r = start; r < end; r++) {
        uint32_t part = (c->hashes[r] >> shift) & mask;
        hist[part]++;
    }
}

/* Context for parallel partition scatter with write-combining buffers.
 * Each worker writes to small local buffers (one per partition). When
 * a buffer fills, it flushes to the partition in a burst memcpy.
 * This converts random writes into sequential bursts, dramatically
 * improving cache utilization.
 *
 * Uses fixed per-worker row assignments (dispatch_n with n_workers tasks)
 * to match histogram phase, eliminating atomic operations. */
#define WCB_SIZE 64  /* entries per write-combine buffer */
typedef struct {
    uint32_t*           hashes;
    uint32_t            radix_mask;
    uint8_t             radix_shift;
    uint32_t            n_parts;
    join_radix_part_t*  parts;
    uint32_t*           offsets;     /* [n_workers][n_parts] per-worker write positions */
    int64_t             nrows;
    uint32_t            n_workers;
    _Atomic(uint8_t)    had_error;   /* set by any worker on OOM */
} join_radix_scatter_ctx_t;

static void join_radix_scatter_fn(void* raw, uint32_t wid, int64_t task_start, int64_t task_end) {
    (void)wid; (void)task_end;
    join_radix_scatter_ctx_t* c = (join_radix_scatter_ctx_t*)raw;
    uint32_t mask = c->radix_mask;
    uint8_t shift = c->radix_shift;
    uint32_t n_parts = c->n_parts;

    /* Fixed row range for this task (matches histogram) */
    uint32_t tid = (uint32_t)task_start;
    int64_t chunk = (c->nrows + (int64_t)c->n_workers - 1) / (int64_t)c->n_workers;
    int64_t ws = (int64_t)tid * chunk;
    int64_t we = ws + chunk;
    if (we > c->nrows) we = c->nrows;
    if (ws >= c->nrows) return;

    uint32_t* off = c->offsets + tid * n_parts;

    /* Write-combining: per-partition local buffers, flushed in bursts */
    uint32_t wcb_cnt_stack[1024];
    uint32_t* wcb_cnt_p = wcb_cnt_stack;
    ray_t* wcb_cnt_hdr = NULL;
    if (n_parts > 1024) {
        wcb_cnt_p = (uint32_t*)scratch_calloc(&wcb_cnt_hdr, (size_t)n_parts * sizeof(uint32_t));
        if (!wcb_cnt_p) {
            atomic_store_explicit(&c->had_error, 1, memory_order_relaxed);
            return;
        }
    } else {
        memset(wcb_cnt_stack, 0, (size_t)n_parts * sizeof(uint32_t));
    }

    /* Allocate per-partition local buffers */
    ray_t* local_hdr = NULL;
    join_radix_entry_t* local_buf = (join_radix_entry_t*)scratch_alloc(&local_hdr,
        (size_t)n_parts * WCB_SIZE * sizeof(join_radix_entry_t));
    if (!local_buf) {
        /* Fallback: direct write without buffering */
        for (int64_t r = ws; r < we; r++) {
            uint32_t h = c->hashes[r];
            uint32_t part = (h >> shift) & mask;
            uint32_t pos = off[part]++;
            c->parts[part].entries[pos].row_idx = (uint32_t)r;
            c->parts[part].entries[pos].hash = h;
        }
        if (wcb_cnt_hdr) scratch_free(wcb_cnt_hdr);
        return;
    }

    for (int64_t r = ws; r < we; r++) {
        uint32_t h = c->hashes[r];
        uint32_t part = (h >> shift) & mask;
        uint32_t idx = wcb_cnt_p[part];
        local_buf[part * WCB_SIZE + idx].row_idx = (uint32_t)r;
        local_buf[part * WCB_SIZE + idx].hash = h;
        idx++;
        if (idx == WCB_SIZE) {
            /* Flush buffer to partition */
            memcpy(&c->parts[part].entries[off[part]],
                   &local_buf[part * WCB_SIZE],
                   WCB_SIZE * sizeof(join_radix_entry_t));
            off[part] += WCB_SIZE;
            idx = 0;
        }
        wcb_cnt_p[part] = idx;
    }

    /* Flush remaining entries */
    for (uint32_t p = 0; p < n_parts; p++) {
        uint32_t cnt = wcb_cnt_p[p];
        if (cnt > 0) {
            memcpy(&c->parts[p].entries[off[p]],
                   &local_buf[p * WCB_SIZE],
                   (size_t)cnt * sizeof(join_radix_entry_t));
            off[p] += cnt;
        }
    }

    scratch_free(local_hdr);
    if (wcb_cnt_hdr) scratch_free(wcb_cnt_hdr);
}

/* Partition one side of the join. Returns array of join_radix_part_t[n_parts].
 * Caller must free each partition's entries_hdr and the parts array itself. */
static join_radix_part_t* join_radix_partition(ray_pool_t* pool, int64_t nrows,
                                      uint8_t radix_bits,
                                      uint32_t* hashes,
                                      ray_t** parts_hdr_out) {
    uint32_t n_parts = (uint32_t)1 << radix_bits;
    uint32_t mask = n_parts - 1;
    /* Use upper bits of hash for radix (lower bits used inside partition HT) */
    uint8_t shift = 32 - radix_bits;

    /* Allocate partition descriptor array */
    ray_t* parts_hdr;
    join_radix_part_t* parts = (join_radix_part_t*)scratch_calloc(&parts_hdr,
                            (size_t)n_parts * sizeof(join_radix_part_t));
    if (!parts) { *parts_hdr_out = NULL; return NULL; }
    *parts_hdr_out = parts_hdr;

    /* Step 1: Histogram — count rows per partition per worker.
     * n_workers must match dispatch: 1 when running serially so that the
     * single hist/scatter call covers all rows (chunk = nrows / 1). */
    uint32_t n_workers = (pool && nrows > RAY_PARALLEL_THRESHOLD) ? pool->n_workers + 1 : 1;
    ray_t* hist_hdr;
    uint32_t* histograms = (uint32_t*)scratch_calloc(&hist_hdr,
                             (size_t)n_workers * n_parts * sizeof(uint32_t));
    if (!histograms) { scratch_free(parts_hdr); *parts_hdr_out = NULL; return NULL; }

    join_radix_hist_ctx_t hctx = {
        .hashes = hashes,
        .radix_mask = mask, .radix_shift = shift,
        .n_parts = n_parts, .n_workers = n_workers,
        .nrows = nrows,
        .histograms = histograms,
    };
    if (pool && nrows > RAY_PARALLEL_THRESHOLD)
        ray_pool_dispatch_n(pool, join_radix_hist_fn, &hctx, n_workers);
    else
        join_radix_hist_fn(&hctx, 0, 0, 1);

    /* Compute partition sizes (sum across workers) */
    for (uint32_t p = 0; p < n_parts; p++) {
        uint32_t total = 0;
        for (uint32_t w = 0; w < n_workers; w++)
            total += histograms[w * n_parts + p];
        parts[p].count = total;
    }

    /* Allocate partition buffers */
    bool oom = false;
    for (uint32_t p = 0; p < n_parts; p++) {
        if (parts[p].count == 0) continue;
        parts[p].entries = (join_radix_entry_t*)scratch_alloc(&parts[p].entries_hdr,
                             (size_t)parts[p].count * sizeof(join_radix_entry_t));
        if (!parts[p].entries) {
            ray_heap_gc();
            ray_heap_release_pages();
            parts[p].entries = (join_radix_entry_t*)scratch_alloc(&parts[p].entries_hdr,
                                 (size_t)parts[p].count * sizeof(join_radix_entry_t));
            if (!parts[p].entries) { oom = true; break; }
        }
    }
    if (oom) {
        for (uint32_t p = 0; p < n_parts; p++)
            if (parts[p].entries_hdr) scratch_free(parts[p].entries_hdr);
        scratch_free(hist_hdr);
        scratch_free(parts_hdr);
        *parts_hdr_out = NULL;
        return NULL;
    }

    /* Step 2: Compute per-worker write offsets (prefix sum of histograms).
     * For each partition p, worker w's write offset =
     *   sum(histograms[0..w-1][p]) = global prefix for workers before w. */
    ray_t* off_hdr;
    uint32_t* offsets = (uint32_t*)scratch_alloc(&off_hdr,
                            (size_t)n_workers * n_parts * sizeof(uint32_t));
    if (!offsets) {
        for (uint32_t p = 0; p < n_parts; p++)
            if (parts[p].entries_hdr) scratch_free(parts[p].entries_hdr);
        scratch_free(hist_hdr);
        scratch_free(parts_hdr);
        *parts_hdr_out = NULL;
        return NULL;
    }
    for (uint32_t p = 0; p < n_parts; p++) {
        uint32_t running = 0;
        for (uint32_t w = 0; w < n_workers; w++) {
            offsets[w * n_parts + p] = running;
            running += histograms[w * n_parts + p];
        }
    }

    /* Step 3: Scatter rows into partition buffers (fixed row assignment, no atomics) */
    join_radix_scatter_ctx_t sctx = {
        .hashes = hashes,
        .radix_mask = mask, .radix_shift = shift,
        .n_parts = n_parts, .parts = parts,
        .offsets = offsets,
        .nrows = nrows, .n_workers = n_workers,
        .had_error = 0,
    };
    if (pool && nrows > RAY_PARALLEL_THRESHOLD)
        ray_pool_dispatch_n(pool, join_radix_scatter_fn, &sctx, n_workers);
    else
        join_radix_scatter_fn(&sctx, 0, 0, 1);

    scratch_free(off_hdr);
    scratch_free(hist_hdr);

    if (atomic_load_explicit(&sctx.had_error, memory_order_relaxed)) {
        for (uint32_t p = 0; p < n_parts; p++)
            if (parts[p].entries_hdr) scratch_free(parts[p].entries_hdr);
        scratch_free(parts_hdr);
        *parts_hdr_out = NULL;
        return NULL;
    }

    return parts;
}

/* ============================================================================
 * Join execution (parallel hash join)
 *
 * Three-phase pipeline:
 *   Pass 1 (sequential): Build chained hash table on right side
 *   Pass 2 (parallel):   Two-pass probe — count matches, prefix-sum, fill
 *   Pass 3 (parallel):   Column gather — assemble result columns
 * ============================================================================ */

/* Gather a boxed LIST column by row index.  LIST cells are owned ray_t*
 * references, so the fixed-width gather kernels must never memcpy their raw
 * pointers: doing so gives the result aliases without matching retains and
 * later double-releases the children.  Negative indices represent unmatched
 * outer-join rows and become the runtime's value-null singleton. */
static ray_t* join_gather_list_col(const ray_t* src, const int64_t* idx,
                                   int64_t n) {
    ray_t* out = ray_list_new(n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    ray_t* const* s = (ray_t* const*)ray_data((ray_t*)src);
    ray_t** d = (ray_t**)ray_data(out);
    for (int64_t i = 0; i < n; i++) {
        int64_t row = idx[i];
        ray_t* e = row >= 0 ? s[row] : RAY_NULL_OBJ;
        /* Legacy/native callers can still construct lists with C NULL slots;
         * normalize them at the language-facing join boundary. */
        if (!e) e = RAY_NULL_OBJ;
        ray_retain(e);
        d[i] = e;
        /* Advance only after the owned slot is initialized so an early
         * release can never traverse uninitialized child pointers. */
        out->len = i + 1;
    }
    return out;
}

/* Serial one-column gather used by the asof output builder.  Fixed-width
 * columns preserve SYM width/domain, STR pools, and null sentinels; LIST
 * columns take the ownership-aware path above. */
static ray_t* join_gather_col_rows(ray_t* src, const int64_t* idx,
                                     int64_t n) {
    if (src->type == RAY_LIST)
        return join_gather_list_col(src, idx, n);

    ray_t* out = col_vec_new(src, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    /* the rows across the pool; a -1 row is zeroed, its null set below */
    gather_ctx_t gctx = {
        .idx = (int64_t*)idx, .src_col = src, .dst_col = out,
        .esz = col_esz(src), .nullable = true,
    };
    ray_pool_t* pool = ray_pool_get();
    if (pool && n > RAY_PARALLEL_THRESHOLD)
        ray_pool_dispatch(pool, gather_fn, &gctx, n);
    else
        gather_fn(&gctx, 0, 0, n);
    /* a cancelled dispatch skips tasks: their rows were never written */
    if (pool_cancelled(pool)) {
        ray_release(out);
        return ray_error("cancel", NULL);
    }
    out->len = n;
    col_propagate_str_pool(out, src);
    col_propagate_nulls_gather(out, src, idx, n);
    if (out->type == RAY_SYM) ray_sym_vec_adopt_domain(out, src);
    return out;
}

/* Key equality helper — shared by count + fill phases */
static inline bool join_keys_eq(ray_t* const* l_vecs, ray_t* const* r_vecs, uint32_t n_keys,
                                 int64_t l, int64_t r, uint8_t kf) {
    bool nullfree = kf & JOIN_KF_NULLFREE;
    for (uint32_t k = 0; k < n_keys; k++) {
        ray_t* lc = l_vecs[k];
        ray_t* rc = r_vecs[k];
        if (!lc || !rc) return false;
        /* null == null, null != non-null.  Joins used to reject a null
         * outright, which made `anti-join [c] X X` non-empty whenever c held
         * a null and made left-join miss a null-keyed match.  Two nulls pair
         * where two values of their key types would be compared: the value
         * arms below pair STR only with STR and GUID only with GUID and read
         * every other key type as a raw integer, so the nulls follow that
         * rule rather than `in`'s (which keeps, say, a date null apart from
         * an integer null) — a join must not match 5 to 5 across two key
         * types yet refuse their nulls.  As-of join keeps its own documented
         * NULLs-never-match rule; it does not route through here. */
        bool l_null = !nullfree && ray_vec_is_null(lc, l);
        bool r_null = !nullfree && ray_vec_is_null(rc, r);
        if (l_null || r_null) {
            if (l_null != r_null) return false;
            /* No looser than the value arms below: they pair STR only with
             * STR and GUID only with GUID, so two nulls of those types are
             * equal only to their own kind. */
            if ((lc->type == RAY_STR)  != (rc->type == RAY_STR))  return false;
            if ((lc->type == RAY_GUID) != (rc->type == RAY_GUID)) return false;
            continue;
        }
        if (lc->type == RAY_LIST || rc->type == RAY_LIST) {
            /* LIST key cells compare by value (atom_eq), not by pointer;
             * a LIST key meets only a LIST key, as STR meets only STR. */
            if (lc->type != RAY_LIST || rc->type != RAY_LIST) return false;
            if (!atom_eq(((ray_t**)ray_data(lc))[l], ((ray_t**)ray_data(rc))[r])) return false;
            continue;
        }
        if (lc->type == RAY_STR || rc->type == RAY_STR) {
            if (lc->type != RAY_STR || rc->type != RAY_STR) return false;
            const char* lpool = NULL;
            const char* rpool = NULL;
            const ray_str_t* ls = join_str_cell(lc, l, &lpool);
            const ray_str_t* rs = join_str_cell(rc, r, &rpool);
            if (!ray_str_t_eq(ls, lpool, rs, rpool)) return false;
        } else if (lc->type == RAY_GUID || rc->type == RAY_GUID) {
            if (lc->type != RAY_GUID || rc->type != RAY_GUID) return false;
            const uint8_t* lb = (const uint8_t*)ray_data(lc) + l * 16;
            const uint8_t* rb = (const uint8_t*)ray_data(rc) + r * 16;
            if (memcmp(lb, rb, 16) != 0) return false;
        } else if (lc->type == RAY_F64) {
            if (((double*)ray_data(lc))[l] != ((double*)ray_data(rc))[r]) return false;
        } else {
            /* Raw ids: a SYM pair shares one domain (join_align_sym_keys),
             * where ids are injective, so raw equality is string equality. */
            int64_t lv = read_col_i64(ray_data(lc), l, lc->type, lc->attrs);
            int64_t rv = read_col_i64(ray_data(rc), r, rc->type, rc->attrs);
            if (lv != rv) return false;
        }
    }
    return true;
}

/* ── Per-partition open-addressing build + probe ─────────────────────── */

#define RADIX_HT_EMPTY UINT32_MAX

/* A build key with more than this many duplicate rows is pathological
 * (O(dup²) build); abort to the chained path.  Counts same-hash slots, so
 * dense moderate keys whose clusters merge into a long run don't trip. */
#define RADIX_DUP_RUN_MAX 512

/* Per-partition single-pass build+probe context.
 * Each partition writes to its own local output buffer, then results
 * are consolidated into contiguous arrays afterward. */
typedef struct {
    join_radix_part_t*  l_parts;
    join_radix_part_t*  r_parts;
    ray_t**         l_key_vecs;
    ray_t**         r_key_vecs;
    uint32_t       n_keys;
    const ray_str_t* l_str_desc; /* one-key STR specialization */
    const ray_str_t* r_str_desc;
    const char*      l_str_pool;
    const char*      r_str_pool;
    uint8_t        join_type;
    uint8_t           nullfree;     /* #597: no key column can hold a null */
    /* Per-partition output: pp_l[p], pp_r[p] are local buffers */
    int32_t**      pp_l;         /* per-partition left indices (int32_t) */
    int32_t**      pp_r;         /* per-partition right indices (int32_t) */
    ray_t**         pp_l_hdr;     /* allocation headers for freeing */
    ray_t**         pp_r_hdr;
    int64_t*       part_counts;  /* actual output count per partition */
    uint32_t*      pp_cap;       /* capacity per partition */
    _Atomic(uint8_t)* matched_right;
    _Atomic(uint8_t)  had_error;  /* set by any partition on OOM */
    _Atomic(uint8_t)  pathological;  /* set on long-run duplication or forced */
} join_radix_bp_ctx_t;

/* Grow per-partition output buffers (matched pair arrays).
 * Returns true on success, false on OOM (sets had_error). */
static inline bool bp_grow_bufs(join_radix_bp_ctx_t* c, uint32_t p,
                                 int32_t** pl, int32_t** pr,
                                 uint32_t* cap, uint32_t cnt) {
    if (cnt < *cap) return true;
    if (*cap > UINT32_MAX / 2) {
        atomic_store_explicit(&c->had_error, 1, memory_order_relaxed);
        return false;
    }
    uint32_t new_cap = *cap * 2;
    ray_t* nl_hdr; ray_t* nr_hdr;
    int32_t* nl = (int32_t*)scratch_alloc(&nl_hdr, (size_t)new_cap * sizeof(int32_t));
    int32_t* nr = (int32_t*)scratch_alloc(&nr_hdr, (size_t)new_cap * sizeof(int32_t));
    if (!nl || !nr) {
        if (nl_hdr) scratch_free(nl_hdr);
        if (nr_hdr) scratch_free(nr_hdr);
        atomic_store_explicit(&c->had_error, 1, memory_order_relaxed);
        return false;
    }
    memcpy(nl, *pl, (size_t)cnt * sizeof(int32_t));
    memcpy(nr, *pr, (size_t)cnt * sizeof(int32_t));
    scratch_free(c->pp_l_hdr[p]); scratch_free(c->pp_r_hdr[p]);
    *pl = nl; *pr = nr;
    c->pp_l_hdr[p] = nl_hdr; c->pp_r_hdr[p] = nr_hdr;
    *cap = new_cap;
    return true;
}

/* NOTE: l_xx/r_xx (l_parts/r_parts/l_key_vecs/r_key_vecs) and lr/rr/pl/pr denote
 * PROBE/BUILD roles, not logical left/right.  Under the build-side swap the
 * physical right becomes the build side and physical left the probe side.
 * Logical left/right is restored at the consolidation remap in exec_join. */
/* The partitions' pairs into the contiguous l_idx / r_idx (int32 widened),
 * one task a partition at its offset in the output: the copy of a large
 * join was a serial pass over every pair. */
typedef struct {
    int32_t* const* pp_l;
    int32_t* const* pp_r;
    const int64_t*  part_counts;
    const int64_t*  part_off;
    int64_t*        l_idx;
    int64_t*        r_idx;
    bool            swap;
} join_consolidate_ctx_t;

static void join_consolidate_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    join_consolidate_ctx_t* c = raw;
    for (int64_t p = start; p < end; p++) {
        int64_t cnt = c->part_counts[p];
        if (cnt <= 0 || !c->pp_l[p] || !c->pp_r[p]) continue;
        const int32_t* pl = c->pp_l[p];   /* PROBE side rows */
        const int32_t* pr = c->pp_r[p];   /* BUILD side rows */
        int64_t* lo = c->l_idx + c->part_off[p];
        int64_t* ro = c->r_idx + c->part_off[p];
        if (c->swap) for (int64_t j = 0; j < cnt; j++) { lo[j] = pr[j]; ro[j] = pl[j]; }
        else         for (int64_t j = 0; j < cnt; j++) { lo[j] = pl[j]; ro[j] = pr[j]; }
    }
}

/* l_idx[i] == i for every i < n, chunk by chunk over the pool. */
typedef struct {
    const int64_t* l_idx;
    int64_t        n;
    int64_t        chunk;
    _Atomic(int)   differs;
} join_identity_ctx_t;

static void join_identity_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    join_identity_ctx_t* c = raw;
    for (int64_t ch = start; ch < end; ch++) {
        if (atomic_load_explicit(&c->differs, memory_order_relaxed)) return;
        int64_t lo = ch * c->chunk, hi = lo + c->chunk < c->n ? lo + c->chunk : c->n;
        for (int64_t i = lo; i < hi; i++)
            if (c->l_idx[i] != i) { atomic_store_explicit(&c->differs, 1, memory_order_relaxed); return; }
    }
}

static void join_radix_build_probe_fn(void* raw, uint32_t wid, int64_t task_start, int64_t task_end) {
    (void)wid; (void)task_end;
    join_radix_bp_ctx_t* c = (join_radix_bp_ctx_t*)raw;
    uint32_t p = (uint32_t)task_start;

    join_radix_part_t* rp = &c->r_parts[p];
    join_radix_part_t* lp = &c->l_parts[p];
    bool str_specialized = c->l_str_desc && c->r_str_desc;

    /* Test knob: force the chained-path fallback.  Bail before allocating
     * anything (pp headers are still NULL → cleanup-safe). */
    if (ray_join_force_dup_fallback) {
        atomic_store_explicit(&c->pathological, 1, memory_order_relaxed);
        return;
    }

    if (rp->count == 0) {
        /* No right rows — emit unmatched left rows for LEFT/FULL */
        if (c->join_type >= 1 && lp->count > 0) {
            uint32_t cap = lp->count;
            int32_t* pl = (int32_t*)scratch_alloc(&c->pp_l_hdr[p], (size_t)cap * sizeof(int32_t));
            int32_t* pr = (int32_t*)scratch_alloc(&c->pp_r_hdr[p], (size_t)cap * sizeof(int32_t));
            if (pl && pr) {
                for (uint32_t i = 0; i < lp->count; i++) {
                    pl[i] = (int32_t)lp->entries[i].row_idx;
                    pr[i] = -1;
                }
                c->pp_l[p] = pl; c->pp_r[p] = pr;
                c->part_counts[p] = lp->count;
                c->pp_cap[p] = cap;
            } else {
                if (c->pp_l_hdr[p]) scratch_free(c->pp_l_hdr[p]);
                if (c->pp_r_hdr[p]) scratch_free(c->pp_r_hdr[p]);
                c->pp_l_hdr[p] = NULL; c->pp_r_hdr[p] = NULL;
                atomic_store_explicit(&c->had_error, 1, memory_order_relaxed);
            }
        }
        return;
    }

    /* Allocate per-partition output buffer.
     * Capacity = max(left, right) handles 1:1 and 1:N joins.
     * For N:M (overflow), we grow by re-allocating. */
    uint32_t init_cap = lp->count > rp->count ? lp->count : rp->count;
    if (init_cap < 64) init_cap = 64;
    int32_t* pl = (int32_t*)scratch_alloc(&c->pp_l_hdr[p], (size_t)init_cap * sizeof(int32_t));
    int32_t* pr = (int32_t*)scratch_alloc(&c->pp_r_hdr[p], (size_t)init_cap * sizeof(int32_t));
    if (!pl || !pr) {
        if (c->pp_l_hdr[p]) scratch_free(c->pp_l_hdr[p]);
        if (c->pp_r_hdr[p]) scratch_free(c->pp_r_hdr[p]);
        c->pp_l_hdr[p] = NULL; c->pp_r_hdr[p] = NULL;
        c->part_counts[p] = 0;
        atomic_store_explicit(&c->had_error, 1, memory_order_relaxed);
        return;
    }
    uint32_t cap = init_cap;
    uint32_t cnt = 0;

    /* Build open-addressing HT for right partition */
    uint32_t ht_cap = 256;
    uint64_t ht_target = (uint64_t)rp->count * 2;
    while ((uint64_t)ht_cap < ht_target && ht_cap <= (UINT32_MAX >> 1)) ht_cap *= 2;
    if ((uint64_t)ht_cap < ht_target) {
        /* Partition too large for open-addressing HT — signal error */
        atomic_store_explicit(&c->had_error, 1, memory_order_relaxed);
        c->part_counts[p] = 0;
        scratch_free(c->pp_l_hdr[p]); scratch_free(c->pp_r_hdr[p]);
        c->pp_l_hdr[p] = NULL; c->pp_r_hdr[p] = NULL;
        return;
    }
    uint32_t ht_mask = ht_cap - 1;

    ray_t* ht_hdr;
    uint32_t* ht = (uint32_t*)scratch_calloc(&ht_hdr, (size_t)ht_cap * 2 * sizeof(uint32_t));
    if (!ht) {
        atomic_store_explicit(&c->had_error, 1, memory_order_relaxed);
        scratch_free(c->pp_l_hdr[p]); scratch_free(c->pp_r_hdr[p]);
        c->pp_l_hdr[p] = NULL; c->pp_r_hdr[p] = NULL;
        c->part_counts[p] = 0;
        return;
    }
    for (uint32_t s = 0; s < ht_cap; s++)
        ht[s * 2 + 1] = RADIX_HT_EMPTY;

    for (uint32_t i = 0; i < rp->count; i++) {
        uint32_t h = rp->entries[i].hash;
        uint32_t slot = h & ht_mask;
        if (i + 4 < rp->count)
            __builtin_prefetch(&ht[(rp->entries[i + 4].hash & ht_mask) * 2], 1, 1);
        /* Count rows of THIS key (same hash) already inserted — the true
         * per-key duplication.  Total run length would conflate one giant
         * key (pathological O(dup²) build) with many moderate keys whose
         * dense clusters merge into a long run (fine); counting same-hash
         * slots is immune to that collision-merge.  Accumulate `same`
         * branchlessly with NO global read / NO goto in the loop body: an
         * in-loop trip check makes the compiler clone the probe loop on the
         * (loop-invariant) bypass knob and pessimise the production variant
         * (~55% regression at moderate dup, measured).  Trip once, after. */
        uint32_t same = 0;
        while (ht[slot * 2 + 1] != RADIX_HT_EMPTY) {
            same += (ht[slot * 2] == h);
            slot = (slot + 1) & ht_mask;
        }
        if (same > RADIX_DUP_RUN_MAX && !ray_join_no_dup_fallback) {
            /* Pathological duplication — abort to the chained path.
             * `done:` frees ht_hdr and leaves pp buffers cleanup-safe. */
            atomic_store_explicit(&c->pathological, 1, memory_order_relaxed);
            goto done;
        }
        ht[slot * 2] = h;
        ht[slot * 2 + 1] = rp->entries[i].row_idx;
    }

    /* Single-pass probe + fill */
    for (uint32_t i = 0; i < lp->count; i++) {
        uint32_t h = lp->entries[i].hash;
        uint32_t lr = lp->entries[i].row_idx;
        uint32_t slot = h & ht_mask;
        if (i + 4 < lp->count) {
            join_radix_entry_t future = lp->entries[i + 4];
            uint32_t future_slot = future.hash & ht_mask;
            __builtin_prefetch(&ht[future_slot * 2], 0, 1);
            if (str_specialized) {
                const ray_str_t* ls = &c->l_str_desc[future.row_idx];
                if (!ray_str_is_inline(ls) && c->l_str_pool)
                    __builtin_prefetch(c->l_str_pool + ls->pool_off, 0, 1);

                /* At a 0.5 HT load factor the initial slot is usually the
                 * matching digest.  Pull its pool payload forward too; a
                 * collision merely makes this a harmless speculative read. */
                uint32_t rr = ht[future_slot * 2 + 1];
                if (rr != RADIX_HT_EMPTY && ht[future_slot * 2] == future.hash) {
                    const ray_str_t* rs = &c->r_str_desc[rr];
                    if (!ray_str_is_inline(rs) && c->r_str_pool)
                        __builtin_prefetch(c->r_str_pool + rs->pool_off, 0, 1);
                }
            }
        }
        bool matched = false;
        while (ht[slot * 2 + 1] != RADIX_HT_EMPTY) {
            if (ht[slot * 2] == h) {
                uint32_t rr = ht[slot * 2 + 1];
                bool keys_equal = str_specialized
                    ? join_str_eq_hashed(&c->l_str_desc[lr], c->l_str_pool,
                                         &c->r_str_desc[rr], c->r_str_pool)
                    : join_keys_eq(c->l_key_vecs, c->r_key_vecs, c->n_keys,
                                   (int64_t)lr, (int64_t)rr, c->nullfree);
                if (keys_equal) {
                    if (!bp_grow_bufs(c, p, &pl, &pr, &cap, cnt))
                        goto done;
                    pl[cnt] = (int32_t)lr;
                    pr[cnt] = (int32_t)rr;
                    cnt++;
                    matched = true;
                    if (c->matched_right)
                        atomic_store_explicit(&c->matched_right[rr], 1, memory_order_relaxed);
                }
            }
            slot = (slot + 1) & ht_mask;
        }
        if (!matched && c->join_type >= 1) {
            if (!bp_grow_bufs(c, p, &pl, &pr, &cap, cnt))
                goto done;
            pl[cnt] = (int32_t)lr;
            pr[cnt] = -1;
            cnt++;
        }
    }

done:
    scratch_free(ht_hdr);
    c->pp_l[p] = pl; c->pp_r[p] = pr;
    c->part_counts[p] = cnt;
    c->pp_cap[p] = cap;
}

/* ── Parallel join HT build ─────────────────────────────────────────────
 * Workers hash right-side rows in parallel and insert into the shared
 * chain-linked hash table using atomic CAS on ht_heads[slot].
 * ht_next[r] is per-row (no contention). Load factor ~0.3 → negligible
 * CAS contention.
 * ──────────────────────────────────────────────────────────────────── */

/* ht_heads is accessed atomically from multiple workers during join build.
 * Using _Atomic(uint32_t)* for C11-compliant atomic access. */
#define JHT_MIN_CAP 256u
#define JHT_EMPTY UINT32_MAX  /* sentinel for empty HT slot/chain end */

typedef struct {
    _Atomic(uint32_t)* ht_heads;  /* shared, protected by atomic CAS */
    uint32_t* ht_next;            /* per-row, no contention */
    uint32_t ht_mask;       /* ht_cap - 1 */
    ray_t**   r_key_vecs;
    uint32_t n_keys;
    /* ASP-Join: semijoin filter from factorized left side (NULL if N/A) */
    uint64_t* asp_bits;
    int64_t   asp_key_max;
    uint8_t      nullfree;     /* #597: no key column can hold a null */
} join_build_ctx_t;

static void join_build_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    join_build_ctx_t* c = (join_build_ctx_t*)raw;
    _Atomic(uint32_t)* heads = c->ht_heads;
    uint32_t* restrict next  = c->ht_next;
    uint32_t mask  = c->ht_mask;

    /* ASP-Join: precompute pointer for right-side build filtering */
    uint64_t* asp_bits = c->asp_bits;
    int64_t asp_max = c->asp_key_max;
    int64_t* rk0 = (asp_bits && c->n_keys == 1) ? (int64_t*)ray_data(c->r_key_vecs[0]) : NULL;

    for (int64_t r = start; r < end; r++) {
        /* ASP-Join skip: if right key not in left-side bitmap, skip insert */
        if (rk0 && rk0[r] >= 0 && rk0[r] <= asp_max &&
            !RAY_SEL_BIT_TEST(asp_bits, rk0[r])) {
            next[(uint32_t)r] = JHT_EMPTY;  /* mark as unused */
            continue;
        }
        if (r + 8 < end) {
            uint64_t pf_h = hash_row_keys(c->r_key_vecs, c->n_keys, r + 8, c->nullfree);
            __builtin_prefetch(&heads[(uint32_t)(pf_h & mask)], 1, 1);
        }
        uint64_t h = hash_row_keys(c->r_key_vecs, c->n_keys, r, c->nullfree);
        uint32_t slot = (uint32_t)(h & mask);
        uint32_t row32 = (uint32_t)r;
        uint32_t old = atomic_load_explicit(&heads[slot], memory_order_relaxed);
        do {
            next[row32] = old;
        } while (!atomic_compare_exchange_weak_explicit(&heads[slot], &old, row32,
                    memory_order_release, memory_order_relaxed));
    }
}

#define JOIN_MORSEL 8192
_Static_assert(RAY_JOIN_PAR_MIN_DEFAULT == JOIN_MORSEL + 1,
               "the default probe floor must keep the one-morsel split rule");

/* ── #595 step 3: index-probe access path ─────────────────────────────────
 *
 * When a key column of the LEFT side carries a fresh `.idx.hash`, the left
 * rows that can match are exactly the index's rows for the values the
 * right side holds on that column — its delta's included, so an index an
 * append extended answers as a fresh one.  Their count is summed from the
 * groups' sizes (one probe per distinct right value, no row read) before
 * any is collected, and the path is taken only when it is the cheaper one:
 *
 *   right rows * JOIN_IDX_SEL_COST + candidates * ratio < left rows
 *
 * The alternative is a pass over every left row (a prefilter bit test, or
 * the hash and probe themselves).  Each right row costs a dedupe and an
 * index probe (JOIN_IDX_SEL_COST left rows' worth); each candidate a
 * gathered row id, a place in the merged list and a scattered read of its
 * keys (ratio left rows' worth).  The ratio is measured: a mask
 * (semi-mask / anti-mask) wins up to about one candidate in 8 left rows
 * (JOIN_IDX_RATIO_MASK), an inner join, whose two probe passes read the
 * candidates' keys twice, up to about one in 32 (JOIN_IDX_RATIO_JOIN).
 *
 * Selection is paid only when it can pay off.  Phase 1 (join_index_choose)
 * reads sizes and the index's own row and group counts — an inline payload
 * read, no call — tries only a right side under left rows / JOIN_IDX_RISK,
 * and applies the rule to the expected candidates: min(right rows, groups)
 * at the index's mean rows per group.  A join declined there sorts and
 * probes nothing.  Phase 2 (join_index_candidates) dedupes and counts the
 * right values of the one column with the fewest expected candidates in
 * one pass, against a budget the rule gives before it starts, and stops
 * the moment the count reaches it: a skewed index (its mean underrates a
 * heavy group) is rejected after the keys looked at, at most one lookup per
 * right row, which JOIN_IDX_RISK keeps small against the scan that then
 * runs.  The candidates, in
 * ascending row order, then go through the same hash, probe and full-key
 * equality as the scan, so the pairs (or the mask) and their order are the
 * scan's.
 *
 * Eligible: an integer-family or SYM key column on the left with a fresh
 * hash index, against a right column of the same type (SYM: any domain,
 * each right symbol looked up in the left column's).  Not eligible, so the
 * join runs as before: a float, STR or GUID key; a numeric left column
 * that may hold nulls; a SYM right column holding the null (a null key
 * matches null keys, which the index leaves out); OOM. */
#define JOIN_IDX_RATIO_JOIN 32
#define JOIN_IDX_RATIO_MASK 8
/* Left rows' worth of work a right row's dedupe and index probe costs (see
 * join_index_choose). */
#define JOIN_IDX_SEL_COST 32
/* Left rows per right row below which phase 2 is tried at all.  A phase-2
 * rejection (the exact count breaks the rule: a skewed index) has looked
 * up at most every right key, about 130 instructions each, before the join
 * runs as without the index; the cheapest scan it then runs, a prefilter
 * pass, is about 28 per left row.  At one right row per 2048 left rows a
 * rejection stays within about 0.3% of the join. */
#define JOIN_IDX_RISK 2048

static bool join_idx_int_type(int8_t t) {
    switch (t) {
    case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
    case RAY_DATE: case RAY_TIME: case RAY_TIMESTAMP: case RAY_TIMESPAN:
        return true;
    default:
        return false;
    }
}

/* The distinct values of right column `rc` as keys of left column `lc`'s
 * index, into a scratch array (*hdr), and the left rows the index holds for
 * them, counted as they are found (*count).  SYM ids are translated into
 * lc's domain (a symbol lc's domain lacks matches nothing and is left out);
 * integers are values.  One pass dedupes, translates and counts, and stops
 * as soon as the count reaches `limit`: a rejection then costs the keys
 * looked at, never a heavy group's rows.  Returns the number of keys,
 * -2 when the limit was reached, -1 when this column cannot be probed (a
 * SYM null on the right, OOM). */
static int64_t join_idx_right_keys(ray_t* lc, ray_t* rc, int64_t limit,
                                   int64_t** keys, ray_t** hdr, int64_t* count) {
    int64_t n = rc->len;
    *count = 0;
    /* distinct through an open-addressed set at most half full: the keys,
     * the set's values, then one occupancy byte per slot (every int64 is a
     * possible key: -1 included, so no value can mark an empty slot), in
     * one zeroed scratch block */
    uint64_t cap = 16;
    while (cap < (uint64_t)n * 2) cap <<= 1;
    size_t nk = (size_t)(n > 0 ? n : 1);
    int64_t* k = (int64_t*)scratch_calloc(hdr, (nk + cap) * sizeof(int64_t) + cap);
    if (!k) return -1;
    int64_t* set = k + nk;
    uint8_t* used = (uint8_t*)(set + cap);
    const void* rd = ray_data(rc);
    struct ray_sym_domain_s* rdom = rc->type == RAY_SYM && ray_sym_vec_domain(rc) != ray_sym_vec_domain(lc)
                                    ? ray_sym_vec_domain(rc) : NULL;
    int64_t u = 0, c = 0;
    for (int64_t r = 0; r < n; r++) {
        int64_t v;
        if (rc->type == RAY_SYM) {
            v = ray_read_sym(rd, r, RAY_SYM, rc->attrs);
            if (v == 0) { scratch_free(*hdr); *hdr = NULL; return -1; }
        } else {
            /* a null matches only a null, which the null-free left lacks */
            if (ray_raw_is_null(rc->type, rc->attrs, rd, r)) continue;
            v = read_col_i64(rd, r, rc->type, rc->attrs);
        }
        uint64_t s = ray_hash_i64(v) & (cap - 1);
        bool dup = false;
        while (used[s]) {
            if (set[s] == v) { dup = true; break; }
            s = (s + 1) & (cap - 1);
        }
        if (dup) continue;
        used[s] = 1;
        set[s] = v;
        if (rdom) {
            ray_t* str = ray_sym_domain_str(rdom, v);
            v = str ? ray_sym_vec_lookup(lc, ray_str_ptr(str), ray_str_len(str)) : -1;
            if (v <= 0) continue;
        }
        int64_t g = ray_index_hash_count(lc, v);
        if (g < 0) { scratch_free(*hdr); *hdr = NULL; return -1; }
        c += g;
        if (c >= limit) { scratch_free(*hdr); *hdr = NULL; *count = c; return -2; }
        k[u++] = v;
    }
    *keys = k;
    *count = c;
    return u;
}

/* Phase 1 of the index path: the key column to probe, or -1.  Reads sizes
 * and the index's own row and group counts only (an inline payload read,
 * no call), so a declined join pays a few loads and compares.  `lo` / `ro`
 * are the tables' own key columns (join_keys_orig: an aligned SYM copy
 * carries no index).  The caller has already checked the right side's
 * size against JOIN_IDX_RISK. */
static inline int32_t join_index_choose(ray_t* const* lo, ray_t* const* ro, uint32_t n_keys,
                                        int64_t left_rows, int64_t ratio) {
    if (ray_join_no_index_probe) return -1;
    int64_t best_est = -1;
    int32_t best_k = -1;
    for (uint32_t k = 0; k < n_keys; k++) {
        ray_t* lc = lo[k];
        ray_t* rc = ro[k];
        if (!lc || !rc || RAY_IS_ERR(lc) || RAY_IS_ERR(rc) || ray_is_atom(lc) || ray_is_atom(rc)) continue;
        /* phase 2 may still reject (a skewed index: its mean underrates a
         * heavy group), after one lookup per right key at most */
        if (rc->len * JOIN_IDX_RISK >= left_rows) continue;
        int64_t irows = 0, igroups = 0;
        if (lc->len != left_rows || !ray_index_hash_stats(lc, &irows, &igroups)) continue;
        /* the expected candidates: as many distinct values as the right
         * side can name, at the index's mean rows per value (integer
         * arithmetic: vals * irows stays far below 2^63) */
        int64_t vals = rc->len < igroups ? rc->len : igroups;
        int64_t est = vals * irows / igroups;
        /* the selection (each right row sorted and probed) and the
         * candidates are paid together, against one pass over the left */
        if (rc->len * JOIN_IDX_SEL_COST + est * ratio >= left_rows) continue;
        if (lc->type == RAY_SYM) {
            if (rc->type != RAY_SYM) continue;
        } else {
            if (!join_idx_int_type(lc->type) || rc->type != lc->type) continue;
            if (ray_vec_may_have_nulls(lc)) continue;
        }
        if (best_est < 0 || est < best_est) { best_est = est; best_k = (int32_t)k; }
    }
    return best_k;
}

/* Phase 2: the left rows column `best_k`'s index gives for the right
 * side's values, ascending, into a scratch array (*cand_hdr, *cand), or -1
 * when the exact count says the path is not cheaper (nothing is then
 * allocated). */
static __attribute__((noinline))
int64_t join_index_candidates(ray_t* const* lo, ray_t* const* ro, uint32_t best_k,
                              int64_t left_rows, int64_t ratio,
                              ray_t** cand_hdr, int64_t** cand) {
    *cand_hdr = NULL; *cand = NULL;
    /* Phase 2, the chosen column only: its distinct right values and their
     * exact row count from the index (bounded by phase 1's size gate). */
    ray_t* best_hdr = NULL;
    int64_t* best_keys = NULL;
    /* the rule, as a candidate budget known before any key is looked at:
     * right rows * JOIN_IDX_SEL_COST + candidates * ratio < left rows */
    int64_t room = left_rows - ro[best_k]->len * JOIN_IDX_SEL_COST;
    int64_t limit = room > 0 ? (room + ratio - 1) / ratio : 0;
    int64_t best_c = 0;
    int64_t best_n = join_idx_right_keys(lo[best_k], ro[best_k], limit, &best_keys, &best_hdr, &best_c);
    if (best_n < 0) return -1;
    int64_t* out = (int64_t*)scratch_alloc(cand_hdr, (size_t)(best_c > 0 ? best_c : 1) * sizeof(int64_t));
    if (!out) { scratch_free(best_hdr); return -1; }
    ray_t* lc = lo[best_k];
    ray_t* hold = NULL;
    int64_t m = 0, groups = 0;
    for (int64_t i = 0; i < best_n; i++) {
        ray_idx_rows_t rows; int64_t n = 0;
        int hit = ray_index_hash_group(lc, best_keys[i], &rows, &n, &hold);
        if (hit < 0 || m + n > best_c) { m = -1; break; }
        for (int64_t j = 0; j < n; j++) out[m + j] = ray_idx_rows_at(rows, j);
        m += n;
        if (n) groups++;
    }
    if (hold) ray_release(hold);
    scratch_free(best_hdr);
    if (m < 0) { scratch_free(*cand_hdr); *cand_hdr = NULL; return -1; }
    /* each group's rows ascend; several groups are merged without a
     * comparison sort: an insertion sort for a handful, a bitmap over the
     * left rows when its pass costs little against m, else an LSD radix
     * sort on three 11-bit digits: 33 bits, and both callers refuse a
     * side of more than INT32_MAX rows ("nyi") before getting here */
    if (groups > 1) {
        if (m <= 32) {
            for (int64_t i = 1; i < m; i++) {
                int64_t x = out[i], j = i;
                while (j > 0 && out[j - 1] > x) { out[j] = out[j - 1]; j--; }
                out[j] = x;
            }
        } else if ((left_rows + 63) / 64 > m * 8) {
            ray_t* tmp_hdr = NULL;
            int64_t* tmp = (int64_t*)scratch_alloc(&tmp_hdr, (size_t)m * sizeof(int64_t));
            if (!tmp) { scratch_free(*cand_hdr); *cand_hdr = NULL; return -1; }
            int64_t* src = out;
            int64_t* dst = tmp;
            for (int sh = 0; sh < 33; sh += 11) {
                uint32_t cnt[2048] = { 0 };
                for (int64_t i = 0; i < m; i++) cnt[(src[i] >> sh) & 2047]++;
                uint32_t acc = 0;
                for (int b = 0; b < 2048; b++) { uint32_t c = cnt[b]; cnt[b] = acc; acc += c; }
                for (int64_t i = 0; i < m; i++) dst[cnt[(src[i] >> sh) & 2047]++] = src[i];
                int64_t* t = src; src = dst; dst = t;
            }
            if (src != out) memcpy(out, src, (size_t)m * sizeof(int64_t));
            scratch_free(tmp_hdr);
        } else {
            ray_t* bm_hdr = NULL;
            uint64_t* bm = (uint64_t*)scratch_calloc(&bm_hdr, (size_t)((left_rows + 63) / 64) * sizeof(uint64_t));
            if (!bm) { scratch_free(*cand_hdr); *cand_hdr = NULL; return -1; }
            for (int64_t i = 0; i < m; i++) bm[out[i] >> 6] |= 1ull << (out[i] & 63);
            int64_t w = 0;
            for (int64_t b = 0; b < (left_rows + 63) / 64; b++)
                for (uint64_t x = bm[b]; x; x &= x - 1)
                    out[w++] = b * 64 + __builtin_ctzll(x);
            scratch_free(bm_hdr);
        }
    }
    ray_join_index_probes++;
    ray_idx_note_use(lc);
    *cand = out;
    return m;
}

/* ── #595: right-side key bitmap prefilter ────────────────────────────────
 * One bitmap per chosen key column, over the right side's values of that
 * column.  A left row whose value's bit is clear in ANY chosen bitmap
 * cannot equal any right row on that column, so it cannot match, and the
 * probe skips it before hash_row_keys (an inner join drops it, a left join
 * emits it unmatched — exactly what the full probe would have produced).
 *
 * The value space is the one join_keys_eq compares in: read_col_i64 for
 * the integer family, raw SYM ids (the pair shares a domain, see
 * join_align_sym_keys).  Negative values (integer null sentinels, a SYM id
 * absent from the other side's domain) are never rejected; they take the
 * full probe, so null == null holds with no special case.  The SYM null is
 * id 0 in every domain, so a left null passes iff the right side holds
 * one.  Rejecting is the only thing the filter does, and it rejects only
 * values no right row holds.
 *
 * Bits cover [base, base + span] where base is the smallest non-negative
 * right value; a value below base wraps to a huge offset and is rejected
 * by the same range test as one above. */
#define JOIN_PF_MAX_CAND  8         /* key columns given a bitmap */
#define JOIN_PF_MAX_COLS  4         /* key columns tested per row */
#define JOIN_PF_SAMPLE    1024      /* left rows sampled to choose them */
#define JOIN_PF_MAX_SPAN  ((int64_t)1 << 24)

typedef struct {
    const void*    data;     /* left key payload (slice-resolved) */
    uint64_t*      bits;
    int64_t        base;
    uint64_t       span;
    uint8_t        kind;     /* JOIN_PF_K_*: cell width and signedness */
    ray_t*         bits_hdr;
} join_pf_col_t;

enum { JOIN_PF_K_U8, JOIN_PF_K_U16, JOIN_PF_K_U32, JOIN_PF_K_I16,
       JOIN_PF_K_I32, JOIN_PF_K_I64 };

/* read_col_i64's answer for the filter's types, decided once per column
 * instead of through its type-then-width switch on every row. */
static uint8_t join_pf_kind(const ray_t* v) {
    if (v->type == RAY_SYM) {
        switch (v->attrs & RAY_SYM_W_MASK) {
        case RAY_SYM_W8:  return JOIN_PF_K_U8;
        case RAY_SYM_W16: return JOIN_PF_K_U16;
        case RAY_SYM_W32: return JOIN_PF_K_U32;
        default:          return JOIN_PF_K_I64;
        }
    }
    switch (v->type) {
    case RAY_BOOL: case RAY_U8: return JOIN_PF_K_U8;
    case RAY_I16:               return JOIN_PF_K_I16;
    case RAY_I32: case RAY_DATE: case RAY_TIME: return JOIN_PF_K_I32;
    default:                    return JOIN_PF_K_I64;
    }
}

static inline int64_t join_pf_read(const void* d, int64_t row, uint8_t kind) {
    switch (kind) {
    case JOIN_PF_K_U8:  return ((const uint8_t*)d)[row];
    case JOIN_PF_K_U16: return ((const uint16_t*)d)[row];
    case JOIN_PF_K_U32: return ((const uint32_t*)d)[row];
    case JOIN_PF_K_I16: return ((const int16_t*)d)[row];
    case JOIN_PF_K_I32: return ((const int32_t*)d)[row];
    default:            return ((const int64_t*)d)[row];
    }
}

static bool join_pf_int_type(int8_t t) {
    switch (t) {
    case RAY_BOOL: case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64:
    case RAY_DATE: case RAY_TIME: case RAY_TIMESTAMP: case RAY_TIMESPAN:
    case RAY_SYM:
        return true;
    default:
        return false;
    }
}

static inline bool join_pf_pass(const join_pf_col_t* p, int64_t row) {
    int64_t v = join_pf_read(p->data, row, p->kind);
    if (v < 0) return true;
    uint64_t off = (uint64_t)v - (uint64_t)p->base;
    return off <= p->span && RAY_SEL_BIT_TEST(p->bits, off);
}

static inline bool join_pf_reject(const join_pf_col_t* pf, uint32_t n_pf, int64_t row) {
    for (uint32_t j = 0; j < n_pf; j++)
        if (!join_pf_pass(&pf[j], row)) return true;
    return false;
}

/* One plain 8-byte column (I64 family, or a W64 SYM) is the common
 * single-key shape.  Its probe variant keeps the column in scalar
 * locals: the general path reloads every descriptor field per row, because
 * the out-of-line hash/compare calls in the same loop may clobber memory. */
static bool join_pf_single64(const join_pf_col_t* pf, uint32_t n_pf) {
    return n_pf == 1 && pf[0].kind == JOIN_PF_K_I64;
}

/* join_pf_pass negated, for that column. */
static inline bool join_pf_miss64(int64_t v, uint64_t base, uint64_t span,
                                  const uint64_t* bits) {
    uint64_t off = (uint64_t)v - base;
    return v >= 0 && (off > span || !RAY_SEL_BIT_TEST(bits, off));
}

/* Row test in the probe loops; single64 is a compile-time constant there. */
#define JOIN_PF_REJECT(l)                                                      \
    (single64 ? join_pf_miss64(d64[(l)], base64, span64, bits64)             \
              : (n_pf && join_pf_reject(pf, n_pf, (l))))

/* Bitmap of the right column's values.  Returns false (no bitmap) when the
 * pair is outside the filter's value space or the span is too wide. */
static bool join_pf_build_col(join_pf_col_t* p, ray_t* lc, ray_t* rc,
                              int64_t left_rows, int64_t right_rows) {
    if (!lc || !rc || ray_is_atom(lc) || ray_is_atom(rc)) return false;
    if (!join_pf_int_type(lc->type) || !join_pf_int_type(rc->type)) return false;
    /* join_keys_eq compares a SYM against a non-SYM as raw integers; that
     * pairing is not worth a filter, leave it to the probe. */
    if ((lc->type == RAY_SYM) != (rc->type == RAY_SYM)) return false;

    const void* rdata = ray_data(rc);
    int8_t rt = rc->type; uint8_t ra = rc->attrs;
    int64_t lo = INT64_MAX, hi = -1;
    for (int64_t i = 0; i < right_rows; i++) {
        int64_t v = read_col_i64(rdata, i, rt, ra);
        if (v < 0) continue;
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    if (hi < 0) lo = hi = 0;               /* no right value: reject all >= 0 */
    if (hi - lo >= JOIN_PF_MAX_SPAN) return false;
    uint64_t span = (uint64_t)(hi - lo);
    /* Never zero more bitmap than there are left rows to test. */
    if ((int64_t)(span >> 6) > left_rows) return false;

    uint64_t* bits = (uint64_t*)scratch_calloc(&p->bits_hdr,
                                               ((size_t)(span >> 6) + 1) * sizeof(uint64_t));
    if (!bits) return false;
    for (int64_t i = 0; i < right_rows; i++) {
        int64_t v = read_col_i64(rdata, i, rt, ra);
        if (v < 0) continue;
        RAY_SEL_BIT_SET(bits, (uint64_t)(v - lo));
    }
    p->data = ray_data(lc);
    p->bits = bits; p->base = lo; p->span = span;
    p->kind = join_pf_kind(lc);
    return true;
}

/* Build candidate bitmaps, then keep the ones that earn their bit test on a
 * stratified sample of left rows: greedily the column rejecting the most
 * sampled rows still alive, while it rejects at least 1/8 of them.  A
 * filter that would pass nearly every row (a join where most left rows
 * match) is dropped entirely — its per-row test would be pure overhead.
 * Returns the number of chosen columns, compacted to pf[0..n). */
static uint32_t join_pf_choose(join_pf_col_t* pf, ray_t** l_key_vecs, ray_t** r_key_vecs,
                               uint32_t n_keys, int64_t left_rows, int64_t right_rows) {
    uint32_t n_cand = 0;
    for (uint32_t k = 0; k < n_keys && n_cand < JOIN_PF_MAX_CAND; k++) {
        memset(&pf[n_cand], 0, sizeof pf[n_cand]);
        if (join_pf_build_col(&pf[n_cand], l_key_vecs[k], r_key_vecs[k],
                              left_rows, right_rows))
            n_cand++;
        else if (pf[n_cand].bits_hdr)
            scratch_free(pf[n_cand].bits_hdr);
    }
    if (!n_cand) return 0;

    /* One row from each of n_s equal strata, at a hashed offset inside it:
     * a plain stride aliases with periodic data (every sampled row landing
     * on the same key) and misjudges the filter. */
    int64_t n_s = left_rows < JOIN_PF_SAMPLE ? left_rows : JOIN_PF_SAMPLE;
    int64_t stride = n_s ? left_rows / n_s : 1;
    uint32_t srow[JOIN_PF_SAMPLE];
    for (int64_t s = 0; s < n_s; s++)
        srow[s] = (uint32_t)(s * stride +
                             (int64_t)(ray_hash_i64(s) % (uint64_t)stride));
    uint8_t alive[JOIN_PF_SAMPLE];
    memset(alive, 1, (size_t)n_s);
    int64_t n_alive = n_s;

    uint32_t n_pf = 0;
    while (n_pf < JOIN_PF_MAX_COLS && n_pf < n_cand) {
        uint32_t best = UINT32_MAX;
        int64_t best_alive = n_alive;
        for (uint32_t c = n_pf; c < n_cand; c++) {
            int64_t cnt = 0;
            for (int64_t s = 0; s < n_s; s++)
                cnt += alive[s] && join_pf_pass(&pf[c], srow[s]);
            if (cnt < best_alive) { best_alive = cnt; best = c; }
        }
        /* Must reject at least 1/8 of what is still alive. */
        if (best == UINT32_MAX || best_alive * 8 > n_alive * 7) break;
        join_pf_col_t t = pf[n_pf]; pf[n_pf] = pf[best]; pf[best] = t;
        for (int64_t s = 0; s < n_s; s++)
            if (alive[s] && !join_pf_pass(&pf[n_pf], srow[s])) alive[s] = 0;
        n_alive = best_alive;
        n_pf++;
    }
    for (uint32_t c = n_pf; c < n_cand; c++) {
        scratch_free(pf[c].bits_hdr);
        pf[c].bits_hdr = NULL;
    }
    return n_pf;
}

typedef struct {
    _Atomic(uint32_t)* ht_heads;
    uint32_t*    ht_next;
    uint32_t     ht_cap;
    ray_t**       l_key_vecs;
    ray_t**       r_key_vecs;
    uint32_t     n_keys;
    uint8_t      join_type;
    int64_t      left_rows;
    /* Per-morsel counts/offsets (allocated by main thread) */
    int64_t*     morsel_counts;
    int64_t*     morsel_offsets;
    /* Shared output arrays (phase 2 fill) */
    int64_t*     l_idx;
    int64_t*     r_idx;
    /* FULL OUTER: track which right rows were matched (NULL if not full) */
    _Atomic(uint8_t)* matched_right;
    /* #595: key bitmap prefilter, n_pf == 0 when not applicable */
    const join_pf_col_t* pf;
    uint32_t     n_pf;
    uint8_t         nullfree;  /* #597: no key column can hold a null */
    /* One null-free 8-byte integer key on both sides: its cells, read in
     * place of hash_row_keys / join_keys_eq (NULL otherwise). */
    const int64_t* l64;
    const int64_t* r64;
    /* #595 step 3: the left rows to probe, ascending (join_index_candidates),
     * n_cand of them; the morsels then cover their positions */
    const int64_t* cand;
    int64_t        n_cand;
} join_probe_ctx_t;

static inline bool join_i64_key_type(int8_t t) {
    return t == RAY_I64 || t == RAY_TIMESTAMP || t == RAY_TIMESPAN;
}

/* hash_row_keys of left row l, as one integer key hashes there. */
static inline uint64_t join_probe_hash(const join_probe_ctx_t* c, int64_t l) {
    return c->l64 ? ray_hash_i64(c->l64[l])
                  : hash_row_keys(c->l_key_vecs, c->n_keys, l, c->nullfree);
}

static inline bool join_probe_eq(const join_probe_ctx_t* c, int64_t l, int64_t r) {
    return c->l64 ? c->l64[l] == c->r64[r]
                  : join_keys_eq(c->l_key_vecs, c->r_key_vecs, c->n_keys, l, r, c->nullfree);
}

/* Pass 2a: count matches per morsel */
RAY_INLINE void join_count_rows(void* raw, uint32_t wid, int64_t task_start, int64_t task_end, bool prefetch_heads, bool single64, bool use_cand) {
    (void)wid; (void)task_end;
    join_probe_ctx_t* c = (join_probe_ctx_t*)raw;
    uint32_t tid = (uint32_t)task_start;
    int64_t row_start = (int64_t)tid * JOIN_MORSEL;
    int64_t row_end = row_start + JOIN_MORSEL;
    int64_t lim = use_cand ? c->n_cand : c->left_rows;
    if (row_end > lim) row_end = lim;
    const int64_t* cand = c->cand;

    const join_pf_col_t* pf = c->pf;
    uint32_t n_pf = c->n_pf;
    const int64_t*  d64    = single64 ? (const int64_t*)pf[0].data : NULL;
    const uint64_t* bits64 = single64 ? pf[0].bits : NULL;
    uint64_t base64 = single64 ? (uint64_t)pf[0].base : 0;
    uint64_t span64 = single64 ? pf[0].span : 0;

    int64_t count = 0;
    int64_t skipped = 0;
    uint32_t ht_mask = c->ht_cap - 1;
    for (int64_t i = row_start; i < row_end; i++) {
        int64_t l = use_cand ? cand[i] : i;
        /* #595: no right row holds this key value, skip the probe */
        if (!use_cand && JOIN_PF_REJECT(l)) {
            skipped++;
            if (c->join_type >= 1) count++;  /* LEFT/FULL: emit unmatched */
            continue;
        }

        if (prefetch_heads && i + 8 < row_end) {
            uint64_t pf_h = join_probe_hash(c, use_cand ? cand[i + 8] : l + 8);
            __builtin_prefetch(&c->ht_heads[(uint32_t)(pf_h & ht_mask)], 0, 1);
        }
        uint64_t h = join_probe_hash(c, l);
        uint32_t slot = (uint32_t)(h & ht_mask);
        bool matched = false;
        for (uint32_t r = c->ht_heads[slot]; r != JHT_EMPTY; r = c->ht_next[r]) {
            if (join_probe_eq(c, l, (int64_t)r)) {
                count++;
                matched = true;
            }
        }
        if (!matched && c->join_type >= 1) count++;
    }
    c->morsel_counts[tid] = count;
    if (skipped)
        atomic_fetch_add_explicit(&ray_join_prefilter_skips, (uint64_t)skipped,
                                  memory_order_relaxed);
}

/* Compile both modes from one body; select once per pass, not per row. */
static void join_count_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    join_count_rows(raw, wid, start, end, true, false, false);
}
static void join_count_tiny_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    join_count_rows(raw, wid, start, end, false, false, false);
}
static void join_count_s64_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    join_count_rows(raw, wid, start, end, true, true, false);
}
static void join_count_tiny_s64_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    join_count_rows(raw, wid, start, end, false, true, false);
}
static void join_count_cand_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    join_count_rows(raw, wid, start, end, true, false, true);
}

/* Pass 2b: fill match pairs using pre-computed offsets */
RAY_INLINE void join_fill_rows(void* raw, uint32_t wid, int64_t task_start, int64_t task_end, bool prefetch_heads, bool single64, bool use_cand) {
    (void)wid; (void)task_end;
    join_probe_ctx_t* c = (join_probe_ctx_t*)raw;
    uint32_t tid = (uint32_t)task_start;
    int64_t row_start = (int64_t)tid * JOIN_MORSEL;
    int64_t row_end = row_start + JOIN_MORSEL;
    int64_t lim = use_cand ? c->n_cand : c->left_rows;
    if (row_end > lim) row_end = lim;
    const int64_t* cand = c->cand;

    int64_t off = c->morsel_offsets[tid];
    int64_t* restrict li = c->l_idx;
    int64_t* restrict ri = c->r_idx;

    const join_pf_col_t* pf = c->pf;
    uint32_t n_pf = c->n_pf;
    const int64_t*  d64    = single64 ? (const int64_t*)pf[0].data : NULL;
    const uint64_t* bits64 = single64 ? pf[0].bits : NULL;
    uint64_t base64 = single64 ? (uint64_t)pf[0].base : 0;
    uint64_t span64 = single64 ? pf[0].span : 0;

    uint32_t ht_mask = c->ht_cap - 1;
    for (int64_t i = row_start; i < row_end; i++) {
        int64_t l = use_cand ? cand[i] : i;
        /* #595: the same test as the count pass, so offsets line up */
        if (!use_cand && JOIN_PF_REJECT(l)) {
            if (c->join_type >= 1) {
                li[off] = l;
                ri[off] = -1;
                off++;
            }
            continue;
        }

        if (prefetch_heads && i + 8 < row_end) {
            uint64_t pf_h = join_probe_hash(c, use_cand ? cand[i + 8] : l + 8);
            __builtin_prefetch(&c->ht_heads[(uint32_t)(pf_h & ht_mask)], 0, 1);
        }
        uint64_t h = join_probe_hash(c, l);
        uint32_t slot = (uint32_t)(h & ht_mask);
        bool matched = false;
        for (uint32_t r = c->ht_heads[slot]; r != JHT_EMPTY; r = c->ht_next[r]) {
            if (join_probe_eq(c, l, (int64_t)r)) {
                li[off] = l;
                ri[off] = (int64_t)r;
                off++;
                matched = true;
                /* Monotonic 0→1 store from multiple workers. */
                if (c->matched_right) atomic_store_explicit(&c->matched_right[r], 1, memory_order_relaxed);
            }
        }
        if (!matched && c->join_type >= 1) {
            li[off] = l;
            ri[off] = -1;
            off++;
        }
    }
}

/* Compile both modes from one body; select once per pass, not per row. */
static void join_fill_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    join_fill_rows(raw, wid, start, end, true, false, false);
}
static void join_fill_tiny_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    join_fill_rows(raw, wid, start, end, false, false, false);
}
static void join_fill_s64_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    join_fill_rows(raw, wid, start, end, true, true, false);
}
static void join_fill_tiny_s64_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    join_fill_rows(raw, wid, start, end, false, true, false);
}
static void join_fill_cand_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    join_fill_rows(raw, wid, start, end, true, false, true);
}

/* ── A left join over right keys that are all distinct: a lookup ─────────
 * Each left row then meets at most one right row, so the result holds the
 * left rows in place: the left columns pass through as they stand (an
 * encoded one stays encoded, nothing decoded for it), and each right
 * column is filled morsel by morsel from the row each left row found.  The
 * pair path wrote two 8-byte row numbers per left row (16 GB for 1e9 rows)
 * after a count pass over every row, then gathered from them; here the
 * row numbers live one morsel at a time and the count pass is gone. */

/* Diagnostic: left joins that took the lookup. */
_Atomic(uint64_t) ray_join_left_lookups = 0;

/* Do the chained table's rows hold pairwise distinct keys, under the
 * probe's own equality?  Each bucket's chain is compared pair by pair; false
 * at the first equal pair, or once the comparisons pass a few per right row
 * (such a table keeps the pair path). */
static bool join_right_keys_distinct(_Atomic(uint32_t)* heads, const uint32_t* next,
                                     uint32_t cap, ray_t* const* r_keys, uint32_t n_keys,
                                     uint8_t kf, int64_t right_rows) {
    int64_t budget = 8 * right_rows + 64;
    for (uint32_t s = 0; s < cap; s++)
        for (uint32_t a = atomic_load_explicit(&heads[s], memory_order_relaxed);
             a != JHT_EMPTY; a = next[a])
            for (uint32_t b = next[a]; b != JHT_EMPTY; b = next[b]) {
                if (--budget < 0) return false;
                if (join_keys_eq(r_keys, r_keys, n_keys, a, b, kf)) return false;
            }
    return true;
}

/* One right column of the lookup: its cells as the result holds them, the
 * right rows' then one more for a left row with no match (`vals`, `esz`
 * bytes each), which of those cells are null (`nulls`), and whether any
 * right row's is (`row_nulls`, else only the miss cell can be). */
typedef struct {
    char*          dst;
    const char*    vals;
    const uint8_t* nulls;
    uint8_t        esz;
    bool           row_nulls;
    bool           miss_null;
    _Atomic(uint8_t) wrote_null;
} join_lookup_col_t;

typedef struct {
    const join_probe_ctx_t* p;
    join_lookup_col_t*      cols;
    int64_t                 n_cols;
    int64_t                 miss;      /* the miss cell's row: right_rows */
    bool                    single64;  /* join_pf_single64 */
    _Atomic(uint8_t)        dup;       /* a left row met two right rows */
} join_lookup_ctx_t;

#define JOIN_LOOKUP_COPY(T) do {                                        \
        T* restrict d = (T*)(void*)col->dst + row_start;                \
        const T* restrict v = (const T*)(const void*)col->vals;         \
        for (int64_t i = 0; i < n; i++) d[i] = v[ri[i]];                \
    } while (0)

static void join_lookup_fn(void* raw, uint32_t wid, int64_t task_start, int64_t task_end) {
    (void)wid;
    join_lookup_ctx_t* c = (join_lookup_ctx_t*)raw;
    const join_probe_ctx_t* p = c->p;
    const join_pf_col_t* pf = p->pf;
    uint32_t n_pf = p->n_pf;
    bool single64 = c->single64;
    const int64_t*  d64    = single64 ? (const int64_t*)pf[0].data : NULL;
    const uint64_t* bits64 = single64 ? pf[0].bits : NULL;
    uint64_t base64 = single64 ? (uint64_t)pf[0].base : 0;
    uint64_t span64 = single64 ? pf[0].span : 0;
    uint32_t ht_mask = p->ht_cap - 1;
    uint32_t ri[JOIN_MORSEL];
    for (int64_t t = task_start; t < task_end; t++) {
        if (atomic_load_explicit(&c->dup, memory_order_relaxed)) return;
        int64_t row_start = t * JOIN_MORSEL;
        int64_t row_end = row_start + JOIN_MORSEL;
        if (row_end > p->left_rows) row_end = p->left_rows;
        int64_t n = row_end - row_start;
        bool missed = false;
        int64_t skipped = 0;
        for (int64_t i = 0; i < n; i++) {
            int64_t l = row_start + i;
            int64_t found = c->miss;
            if (JOIN_PF_REJECT(l)) skipped++;    /* #595: no right row holds its key */
            else {
                uint32_t slot = (uint32_t)(join_probe_hash(p, l) & ht_mask);
                for (uint32_t r = p->ht_heads[slot]; r != JHT_EMPTY; r = p->ht_next[r]) {
                    if (!join_probe_eq(p, l, (int64_t)r)) continue;
                    if (found != c->miss) {
                        atomic_store_explicit(&c->dup, 1, memory_order_relaxed);
                        return;
                    }
                    found = r;
                }
            }
            missed |= found == c->miss;
            ri[i] = (uint32_t)found;
        }
        if (skipped)
            atomic_fetch_add_explicit(&ray_join_prefilter_skips, (uint64_t)skipped,
                                      memory_order_relaxed);
        for (int64_t k = 0; k < c->n_cols; k++) {
            join_lookup_col_t* col = &c->cols[k];
            switch (col->esz) {
            case 1: JOIN_LOOKUP_COPY(uint8_t);  break;
            case 2: JOIN_LOOKUP_COPY(uint16_t); break;
            case 4: JOIN_LOOKUP_COPY(uint32_t); break;
            case 8: JOIN_LOOKUP_COPY(uint64_t); break;
            default: {
                char* d = col->dst + row_start * col->esz;
                for (int64_t i = 0; i < n; i++)
                    memcpy(d + i * col->esz, col->vals + (int64_t)ri[i] * col->esz, col->esz);
            }
            }
            bool wrote = missed && col->miss_null;
            if (!wrote && col->row_nulls) {
                uint8_t any = 0;
                for (int64_t i = 0; i < n; i++) any |= col->nulls[ri[i]];
                wrote = any != 0;
            }
            if (wrote) atomic_store_explicit(&col->wrote_null, 1, memory_order_relaxed);
        }
    }
}
#undef JOIN_LOOKUP_COPY

/* Is `name` a left key column of the join (one its scans read)?  Such a
 * column is decoded to probe the table, so a join passes that decode on:
 * a later grouping or filter on the key reads a plain vector. */
static bool join_is_left_key(ray_graph_t* g, ray_op_ext_t* ext, int64_t name) {
    for (uint32_t k = 0; k < ext->join.n_join_keys; k++) {
        ray_op_ext_t* lk = find_ext(g, ext->join.left_keys[k]);
        if (lk && lk->base.opcode == OP_SCAN && lk->sym == name) return true;
    }
    return false;
}

/* Is `name` a right key column of the join?  The result leaves it out. */
static bool join_is_right_key(ray_graph_t* g, ray_op_ext_t* ext, int64_t name) {
    for (uint32_t k = 0; k < ext->join.n_join_keys; k++) {
        ray_op_ext_t* rk = find_ext(g, ext->join.right_keys[k]);
        if (rk && rk->base.opcode == OP_SCAN && rk->sym == name) return true;
    }
    return false;
}

/* The bytes of the lookup's cell tables, all alive together: per right
 * payload column, (right_rows + 1) cells and as many null bytes.  From the
 * columns' metadata: nothing is read or decoded. */
static double join_lookup_scratch(ray_graph_t* g, ray_op_ext_t* ext, ray_t* right_table,
                                  int64_t right_rows) {
    double bytes = 0;
    int64_t rnc = ray_table_ncols(right_table);
    ray_col_meta_t m;
    for (int64_t c = 0; c < rnc; c++) {
        if (join_is_right_key(g, ext, ray_table_col_name(right_table, c)) ||
            !ray_table_col_meta_idx(right_table, c, &m)) continue;
        bytes += (double)(right_rows + 1) * (ray_sym_elem_size(m.type, m.attrs) + 1);
    }
    return bytes;
}

/* The lookup's left join: an owned result, an error, or NULL when it does
 * not apply (a left column that is a slice, which the pair path copies; a
 * right LIST column; a left row that met two right rows, should the
 * equality not be transitive; scratch it could not allocate, which the
 * pair path may still find) and the pair path runs instead.  `p` is the
 * built probe; the right key columns (ext's scans) are left out of the
 * result, as the pair path leaves them. */
static ray_t* join_left_lookup(ray_graph_t* g, ray_op_ext_t* ext,
                               ray_t* left_table, ray_t* right_table,
                               join_probe_ctx_t* p, ray_pool_t* pool) {
    int64_t left_rows = p->left_rows;
    int64_t right_rows = ray_table_nrows(right_table);
    int64_t lnc = ray_table_ncols(left_table), rnc = ray_table_ncols(right_table);
    for (int64_t c = 0; c < lnc; c++) {
        ray_t* s = ray_table_slot_idx(left_table, c);
        if (s && s->type != RAY_ENCCOL && (s->attrs & RAY_ATTR_SLICE)) return NULL;
    }
    ray_col_meta_t m;
    for (int64_t c = 0; c < rnc; c++)
        if (ray_table_col_meta_idx(right_table, c, &m) && m.type == RAY_LIST) return NULL;

    /* one carve: the columns' descriptors, sources, outputs and cell tables */
    ray_t* mem_hdr = NULL;
    size_t nr = (size_t)(rnc ? rnc : 1);
    char* mem = (char*)scratch_calloc(&mem_hdr, nr * (sizeof(join_lookup_col_t) +
                                      3 * sizeof(ray_t*) + sizeof(int64_t)));
    if (!mem) return NULL;
    join_lookup_col_t* cols = (join_lookup_col_t*)(void*)mem;
    ray_t** srcs  = (ray_t**)(void*)(cols + nr);
    ray_t** outs  = srcs + nr;
    ray_t** cells = outs + nr;                    /* vals then nulls, one block each */
    int64_t* names = (int64_t*)(void*)(cells + nr);
    int64_t n_cols = 0;
    ray_t* err = NULL;
    bool short_mem = false;   /* an allocation failed: NULL, the pairs */
    for (int64_t c = 0; c < rnc && !err && !short_mem; c++) {
        int64_t name = ray_table_col_name(right_table, c);
        if (join_is_right_key(g, ext, name)) continue;
        ray_t* src = ray_table_col_idx(right_table, c);
        if (!src) continue;
        if (RAY_IS_ERR(src)) { err = src; break; }
        join_lookup_col_t* col = &cols[n_cols];
        uint8_t esz = col_esz(src);
        /* the miss cell: what the pair path's gather (zeros) and null mark
         * (ray_vec_set_null, which BOOL and U8 refuse) leave */
        ray_t* one = col_vec_new(src, 1);
        if (!one || RAY_IS_ERR(one)) {
            if (one) ray_error_free(one);
            short_mem = true;
            break;
        }
        one->len = 1;
        memset(ray_data(one), 0, esz);
        col->miss_null = ray_vec_set_null_checked(one, 0, true) == RAY_OK;
        ray_t* out = col_vec_new(src, left_rows);
        ray_t* blk = NULL;
        char* vals = (char*)scratch_alloc(&blk, (size_t)(right_rows + 1) * (esz + 1u));
        if (!out || RAY_IS_ERR(out) || !vals) {
            ray_release(one);
            if (blk) scratch_free(blk);
            if (out && RAY_IS_ERR(out)) ray_error_free(out);
            else if (out) ray_release(out);
            short_mem = true;
            break;
        }
        out->len = left_rows;
        uint8_t* nulls = (uint8_t*)vals + (size_t)(right_rows + 1) * esz;
        /* a right row's cell as the pair path leaves it: copied, then set
         * null where the source cell is (its canonical null) */
        bool may = col->miss_null && ray_vec_may_have_nulls(src);
        const char* sd = (const char*)ray_data(src);
        bool row_nulls = false;
        for (int64_t r = 0; r < right_rows; r++) {
            bool nl = may && ray_vec_is_null(src, r);
            memcpy(vals + r * esz, nl ? (const char*)ray_data(one) : sd + r * esz, esz);
            nulls[r] = nl;
            row_nulls |= nl;
        }
        memcpy(vals + right_rows * esz, ray_data(one), esz);
        nulls[right_rows] = col->miss_null;
        ray_release(one);
        col->dst = (char*)ray_data(out);
        col->vals = vals;
        col->nulls = nulls;
        col->esz = esz;
        col->row_nulls = row_nulls;
        atomic_store_explicit(&col->wrote_null, 0, memory_order_relaxed);
        srcs[n_cols] = src;
        outs[n_cols] = out;
        cells[n_cols] = blk;
        names[n_cols] = name;
        n_cols++;
    }

    ray_t* result = err;
    if (!err && !short_mem) {
        join_lookup_ctx_t lc = { .p = p, .cols = cols, .n_cols = n_cols, .miss = right_rows,
                                 .single64 = join_pf_single64(p->pf, p->n_pf) };
        atomic_store_explicit(&lc.dup, 0, memory_order_relaxed);
        uint32_t n_tasks = (uint32_t)((left_rows + JOIN_MORSEL - 1) / JOIN_MORSEL);
        if (pool && n_tasks > 1 && left_rows >= ray_join_par_min()) {
            atomic_fetch_add_explicit(&ray_join_par_probes, 1, memory_order_relaxed);
            ray_pool_dispatch_n(pool, join_lookup_fn, &lc, n_tasks);
        } else if (n_tasks)
            join_lookup_fn(&lc, 0, 0, n_tasks);
        if (pool_cancelled(pool)) result = ray_error("cancel", NULL);
        else if (atomic_load_explicit(&lc.dup, memory_order_relaxed)) result = NULL;
        else {
            result = ray_table_new(lnc + n_cols);
            for (int64_t c = 0; c < lnc && result && !RAY_IS_ERR(result); c++) {
                ray_t* s = ray_table_slot_idx(left_table, c);
                if (!s) continue;
                /* a parted encoding is flattened, as the pair path reads it */
                int64_t name = ray_table_col_name(left_table, c);
                ray_t* col = s->type == RAY_ENCCOL && !ray_enccol_is_parted(s) &&
                             !join_is_left_key(g, ext, name)
                           ? s : ray_table_col_idx(left_table, c);
                if (!col || RAY_IS_ERR(col)) { ray_release(result); result = col ? col : ray_error("oom", NULL); break; }
                result = ray_table_add_col(result, name, col);
            }
            for (int64_t k = 0; k < n_cols && result && !RAY_IS_ERR(result); k++) {
                ray_t* out = outs[k];
                col_propagate_str_pool(out, srcs[k]);
                if (atomic_load_explicit(&cols[k].wrote_null, memory_order_relaxed))
                    out->attrs |= RAY_ATTR_HAS_NULLS;
                if (out->type == RAY_SYM) ray_sym_vec_adopt_domain(out, srcs[k]);
                result = ray_table_add_col(result, names[k], out);
            }
            if (!result) result = ray_error("oom", NULL);
            if (!RAY_IS_ERR(result)) atomic_fetch_add_explicit(&ray_join_left_lookups, 1, memory_order_relaxed);
        }
    }
    for (int64_t k = 0; k < n_cols; k++) {
        ray_release(outs[k]);
        scratch_free(cells[k]);
    }
    scratch_free(mem_hdr);
    return result;
}

/* Segment count of a parted table = length of any parted column's segs
 * array (mirrors build_segment_table's own read, exec.c:3377-3384, and
 * window.c's window_parted_seg_count). */
static int64_t join_parted_seg_count(ray_t* tbl) {
    int64_t nc = ray_table_ncols(tbl);
    for (int64_t c = 0; c < nc; c++) {
        ray_col_meta_t m;
        if (ray_table_col_meta_idx(tbl, c, &m) && RAY_IS_PARTED(m.type)) return m.n_segs;
    }
    return 0;
}

static bool join_table_has_parted_col(ray_t* tbl) {
    int64_t nc = ray_table_ncols(tbl);
    for (int64_t c = 0; c < nc; c++) {
        ray_col_meta_t m;
        if (ray_table_col_meta_idx(tbl, c, &m) &&
            (RAY_IS_PARTED(m.type) || m.type == RAY_MAPCOMMON)) return true;
    }
    return false;
}

/* Flatten a parted table into one in-RAM table by concatenating every
 * segment (mirrors window.c's flatten guard, window.c:754-789).  Returns
 * a new ref the caller must release, or an error/NULL on failure; the
 * input table is untouched either way. */
static ray_t* join_flatten_parted(ray_t* tbl) {
    int64_t nseg = join_parted_seg_count(tbl);
    if (nseg <= 0) return NULL;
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
    return flat;
}

static ray_t* exec_join_flat(ray_graph_t* g, ray_op_t* op, ray_t* left_table, ray_t* right_table) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "join: the plan node has no extension");

    int64_t left_rows = ray_table_nrows(left_table);
    int64_t right_rows = ray_table_nrows(right_table);
    /* Guard: radix path stores row indices as int32_t (widened to int64_t on gather).
     * Chained HT path uses uint32_t.  Cap at INT32_MAX for correctness. */
    if (right_rows > (int64_t)INT32_MAX || left_rows > (int64_t)INT32_MAX)
        return ray_error("nyi", "join: a side of more than %lld rows is not supported", (long long)INT32_MAX);
    uint32_t n_keys = ext->join.n_join_keys;
    uint8_t join_type = ext->join.join_type;

    /* n_keys is unbounded post-lift (no fixed key-count ceiling) — a stack
     * VLA here would be a stack blow for a wide join.  One zero-inited
     * carve holds l_key_vecs, r_key_vecs and their orig arrays (key_slots
     * each, see join_align_sym_keys); guard >=1 slot so the carve is never
     * zero-sized when n_keys == 0.  Dropped on every return between here
     * and the end of the function (join_cleanup covers the fall-through
     * paths; direct returns drop it explicitly). */
    size_t key_slots = n_keys ? n_keys : 1;
    ray_t* key_vecs_hdr = NULL;
    ray_t** key_vecs = (ray_t**)scratch_calloc(&key_vecs_hdr,
                                               key_slots * JOIN_KEYS_ARRAYS * sizeof(ray_t*));
    if (!key_vecs) return ray_error("oom", NULL);
    ray_t** l_key_vecs = key_vecs;
    ray_t** r_key_vecs = key_vecs + key_slots;

    for (uint32_t k = 0; k < n_keys; k++) {
        ray_op_ext_t* lk = find_ext(g, ext->join.left_keys[k]);
        ray_op_ext_t* rk = find_ext(g, ext->join.right_keys[k]);
        if (lk && lk->base.opcode == OP_SCAN) {
            l_key_vecs[k] = ray_table_col(left_table, lk->sym);
            if (l_key_vecs[k] && RAY_IS_ERR(l_key_vecs[k])) {
                ray_t* e = l_key_vecs[k];
                join_keys_drop(key_vecs_hdr, key_slots);
                return e;
            }
        }
        if (rk && rk->base.opcode == OP_SCAN) {
            r_key_vecs[k] = ray_table_col(right_table, rk->sym);
            if (r_key_vecs[k] && RAY_IS_ERR(r_key_vecs[k])) {
                ray_t* e = r_key_vecs[k];
                join_keys_drop(key_vecs_hdr, key_slots);
                return e;
            }
        }
        if (rk && rk->base.opcode == OP_CONST && rk->literal)
            r_key_vecs[k] = rk->literal;
    }

    /* Cross-domain SYM keys are aligned here, sequentially, BEFORE any
     * dispatch (see join_align_sym_keys); a right side of at most
     * RAY_PARALLEL_THRESHOLD rows takes the chained table below. */
    {
        ray_t* e = join_align_sym_keys(key_vecs, key_slots, n_keys,
                                       right_rows <= RAY_PARALLEL_THRESHOLD);
        if (e) { join_keys_drop(key_vecs_hdr, key_slots); return e; }
    }

    /* #597: one proof for the whole join — see join_keys_nullfree. */
    bool keys_nullfree = join_keys_nullfree(l_key_vecs, r_key_vecs, n_keys);
    uint8_t keys_kf = join_key_flags(l_key_vecs, r_key_vecs, n_keys, keys_nullfree);
    if (keys_nullfree) ray_join_nullfree_keys++;

    ray_pool_t* pool = ray_pool_get();

    /* Shared output state — used by both radix and chained HT paths */
    ray_t* result = NULL;
    ray_t* counts_hdr = NULL;
    ray_t* l_idx_hdr = NULL;
    ray_t* r_idx_hdr = NULL;
    ray_t* matched_right_hdr = NULL;
    join_pf_col_t pf_cols[JOIN_PF_MAX_CAND];
    uint32_t n_pf = 0;
    ray_t* cand_hdr = NULL;
    int64_t* cand = NULL;
    ray_t* asp_sel = NULL;
    ray_t* ht_next_hdr = NULL;
    ray_t* ht_heads_hdr = NULL;
    ray_t* out_cols_hdr = NULL;
    int64_t* l_idx = NULL;
    int64_t* r_idx = NULL;
    int64_t pair_count = 0;
    int64_t full_right_only_start = -1;
    _Atomic(uint8_t)* matched_right = NULL;

    /* ── Radix-partitioned path (large joins) ──────────────────────── */
    if (right_rows > RAY_PARALLEL_THRESHOLD) {
        /* Build on the smaller side for INNER joins (radix path).  Other
         * join types stay build-on-right (LEFT/FULL/ANTI are asymmetric — a
         * swap would change their result).  SWAP_MARGIN ≥ 1: require LEFT
         * (×margin) strictly smaller; default 1.  Knob forces legacy. */
        #define JOIN_SWAP_MARGIN 1
        bool swap = (join_type == 0) && !ray_join_no_build_swap &&
                    (left_rows * (int64_t)JOIN_SWAP_MARGIN < right_rows);
        if (swap) ray_join_build_swaps++;
        int64_t  build_rows = swap ? left_rows : right_rows;
        int64_t  probe_rows = swap ? right_rows : left_rows;
        ray_t**  build_keys = swap ? l_key_vecs : r_key_vecs;
        ray_t**  probe_keys = swap ? r_key_vecs : l_key_vecs;
        uint8_t radix_bits = radix_join_bits(build_rows);
        uint32_t n_rparts = (uint32_t)1 << radix_bits;

        /* #458: every null key cell hashes to the one canonical null value,
         * so a build side with more all-null key rows than RADIX_DUP_RUN_MAX
         * is GUARANTEED to trip the dup-run abort mid-build and re-run the
         * whole join chained — full hash/partition/HT work discarded, every
         * execution.  Massive duplication is the chained HT's job either way
         * (O(dup) build vs the open table's O(dup²)), so detect the case
         * upfront and go there directly.  The scan runs only when a key
         * column advertises HAS_NULLS, uses the same null predicate as
         * hash_row_keys (so it counts exactly what would form the run), and
         * stops at the threshold. */
        {
            /* #597: ray_vec_may_have_nulls is unconditionally true for
             * SYM/STR (their nulls are in the payload, not in attrs), so a
             * SYM-keyed join always reached the row scan below — a second
             * out-of-line ray_vec_is_null per key per build row, before the
             * join proper, every execution.  A proven null-free key set
             * cannot contain an all-null row, so the whole scan is dead. */
            bool any_nullable = false;
            for (uint32_t k = 0; k < n_keys && !any_nullable && !keys_nullfree; k++)
                if (build_keys[k] && ray_vec_may_have_nulls(build_keys[k]))
                    any_nullable = true;
            if (any_nullable) {
                int64_t null_rows = 0;
                for (int64_t r = 0; r < build_rows; r++) {
                    bool all_null = true;
                    for (uint32_t k = 0; k < n_keys; k++) {
                        ray_t* col = build_keys[k];
                        if (!col || !ray_vec_is_null(col, r)) { all_null = false; break; }
                    }
                    if (all_null && ++null_rows > RADIX_DUP_RUN_MAX) break;
                }
                if (null_rows > RADIX_DUP_RUN_MAX) {
                    ray_join_null_fallbacks++;
                    goto chained_ht_fallback;
                }
            }
        }

        /* Pre-compute hashes for both sides (once, reused by histogram+scatter) */
        ray_t* r_hash_hdr = NULL;
        uint32_t* r_hashes = (uint32_t*)scratch_alloc(&r_hash_hdr,
                                (size_t)build_rows * sizeof(uint32_t));
        ray_t* l_hash_hdr = NULL;
        uint32_t* l_hashes = (uint32_t*)scratch_alloc(&l_hash_hdr,
                                (size_t)probe_rows * sizeof(uint32_t));
        if (!r_hashes || !l_hashes) {
            if (r_hash_hdr) scratch_free(r_hash_hdr);
            if (l_hash_hdr) scratch_free(l_hash_hdr);
            goto chained_ht_fallback;
        }
        join_radix_hash_ctx_t rhctx = join_radix_hash_ctx(build_keys, n_keys, r_hashes, keys_kf);
        join_radix_hash_ctx_t lhctx = join_radix_hash_ctx(probe_keys, n_keys, l_hashes, keys_kf);
        if (pool) {
            ray_pool_dispatch(pool, join_radix_hash_fn, &rhctx, build_rows);
            ray_pool_dispatch(pool, join_radix_hash_fn, &lhctx, probe_rows);
        } else {
            join_radix_hash_fn(&rhctx, 0, 0, build_rows);
            join_radix_hash_fn(&lhctx, 0, 0, probe_rows);
        }

        if (pool_cancelled(pool)) {
            scratch_free(r_hash_hdr); scratch_free(l_hash_hdr);
            join_keys_drop(key_vecs_hdr, key_slots);
            return ray_error("cancel", NULL);
        }

        /* Partition both sides using cached hashes */
        ray_t* r_parts_hdr = NULL;
        join_radix_part_t* r_parts = join_radix_partition(pool, build_rows,
                                                          radix_bits, r_hashes, &r_parts_hdr);
        ray_t* l_parts_hdr = NULL;
        join_radix_part_t* l_parts = join_radix_partition(pool, probe_rows,
                                                          radix_bits, l_hashes, &l_parts_hdr);
        scratch_free(r_hash_hdr);
        scratch_free(l_hash_hdr);
        if (!r_parts || !l_parts) {
            /* OOM during partitioning — fall through to chained HT path */
            if (r_parts) {
                for (uint32_t rp2 = 0; rp2 < n_rparts; rp2++)
                    if (r_parts[rp2].entries_hdr) scratch_free(r_parts[rp2].entries_hdr);
                scratch_free(r_parts_hdr);
            }
            if (l_parts) {
                for (uint32_t rp2 = 0; rp2 < n_rparts; rp2++)
                    if (l_parts[rp2].entries_hdr) scratch_free(l_parts[rp2].entries_hdr);
                scratch_free(l_parts_hdr);
            }
            goto chained_ht_fallback;
        }

        if (pool_cancelled(pool)) {
            for (uint32_t rp2 = 0; rp2 < n_rparts; rp2++) {
                if (r_parts[rp2].entries_hdr) scratch_free(r_parts[rp2].entries_hdr);
                if (l_parts[rp2].entries_hdr) scratch_free(l_parts[rp2].entries_hdr);
            }
            scratch_free(r_parts_hdr); scratch_free(l_parts_hdr);
            join_keys_drop(key_vecs_hdr, key_slots);
            return ray_error("cancel", NULL);
        }

        /* FULL OUTER: allocate matched_right tracker */
        if (join_type == 2 && right_rows > 0) {
            // cppcheck-suppress internalAstError // _Atomic(T)* cast breaks cppcheck parser (see :1167)
            matched_right = (_Atomic(uint8_t)*)scratch_calloc(&matched_right_hdr,
                                                               (size_t)right_rows);
            if (!matched_right) {
                for (uint32_t rp2 = 0; rp2 < n_rparts; rp2++) {
                    if (r_parts[rp2].entries_hdr) scratch_free(r_parts[rp2].entries_hdr);
                    if (l_parts[rp2].entries_hdr) scratch_free(l_parts[rp2].entries_hdr);
                }
                scratch_free(r_parts_hdr); scratch_free(l_parts_hdr);
                matched_right_hdr = NULL;
                goto chained_ht_fallback;
            }
        }

        /* Single-pass per-partition build+probe with local output buffers */
        ray_t* pcounts_hdr = NULL;
        int64_t* part_counts = (int64_t*)scratch_calloc(&pcounts_hdr,
                                  (size_t)n_rparts * sizeof(int64_t));
        ray_t* pp_meta_hdr = NULL;
        /* Allocate per-partition pointer arrays */
        size_t pp_alloc_sz = (size_t)n_rparts * (2 * sizeof(int32_t*) + 2 * sizeof(ray_t*) + sizeof(uint32_t));
        char* pp_mem = (char*)scratch_calloc(&pp_meta_hdr, pp_alloc_sz);
        if (!part_counts || !pp_mem) {
            if (pcounts_hdr) scratch_free(pcounts_hdr);
            if (pp_meta_hdr) scratch_free(pp_meta_hdr);
            for (uint32_t rp2 = 0; rp2 < n_rparts; rp2++) {
                if (r_parts[rp2].entries_hdr) scratch_free(r_parts[rp2].entries_hdr);
                if (l_parts[rp2].entries_hdr) scratch_free(l_parts[rp2].entries_hdr);
            }
            scratch_free(r_parts_hdr); scratch_free(l_parts_hdr);
            if (matched_right_hdr) { scratch_free(matched_right_hdr); matched_right_hdr = NULL; }
            matched_right = NULL;
            goto chained_ht_fallback;
        }
        int32_t** pp_l = (int32_t**)pp_mem;
        int32_t** pp_r = (int32_t**)(pp_mem + (size_t)n_rparts * sizeof(int32_t*));
        ray_t** pp_l_hdr = (ray_t**)(pp_mem + (size_t)n_rparts * 2 * sizeof(int32_t*));
        ray_t** pp_r_hdr = (ray_t**)(pp_mem + (size_t)n_rparts * (2 * sizeof(int32_t*) + sizeof(ray_t*)));
        uint32_t* pp_cap = (uint32_t*)(pp_mem + (size_t)n_rparts * (2 * sizeof(int32_t*) + 2 * sizeof(ray_t*)));

        join_radix_bp_ctx_t bp_ctx = {
            .l_parts = l_parts, .r_parts = r_parts,
            .l_key_vecs = probe_keys, .r_key_vecs = build_keys,
            .n_keys = n_keys, .join_type = join_type, .nullfree = keys_kf,
            .l_str_desc = lhctx.str_desc, .r_str_desc = rhctx.str_desc,
            .l_str_pool = lhctx.str_pool, .r_str_pool = rhctx.str_pool,
            .pp_l = pp_l, .pp_r = pp_r,
            .pp_l_hdr = pp_l_hdr, .pp_r_hdr = pp_r_hdr,
            .part_counts = part_counts, .pp_cap = pp_cap,
            .matched_right = matched_right,
            .had_error = 0,
            .pathological = 0,
        };
        if (pool && n_rparts > 1)
            ray_pool_dispatch_n(pool, join_radix_build_probe_fn, &bp_ctx, n_rparts);
        else
            for (uint32_t rp2 = 0; rp2 < n_rparts; rp2++)
                join_radix_build_probe_fn(&bp_ctx, 0, rp2, rp2 + 1);

        /* Check cancellation and errors during build+probe */
        bool bp_cancelled = pool_cancelled(pool);
        bool bp_error = atomic_load_explicit(&bp_ctx.had_error, memory_order_relaxed);
        bool bp_pathological = atomic_load_explicit(&bp_ctx.pathological, memory_order_relaxed);
        if (bp_cancelled || bp_error || bp_pathological) {
            /* Free all per-partition buffers */
            for (uint32_t rp2 = 0; rp2 < n_rparts; rp2++) {
                if (r_parts[rp2].entries_hdr) scratch_free(r_parts[rp2].entries_hdr);
                if (l_parts[rp2].entries_hdr) scratch_free(l_parts[rp2].entries_hdr);
                if (pp_l_hdr[rp2]) scratch_free(pp_l_hdr[rp2]);
                if (pp_r_hdr[rp2]) scratch_free(pp_r_hdr[rp2]);
            }
            scratch_free(r_parts_hdr); scratch_free(l_parts_hdr);
            scratch_free(pp_meta_hdr); scratch_free(pcounts_hdr);
            if (matched_right_hdr) { scratch_free(matched_right_hdr); matched_right_hdr = NULL; }
            matched_right = NULL;
            if (bp_cancelled) { join_keys_drop(key_vecs_hdr, key_slots); return ray_error("cancel", NULL); }
            if (bp_pathological) ray_join_dup_fallbacks++;
            goto chained_ht_fallback;
        }

        /* Free partition buffers — no longer needed */
        for (uint32_t rp2 = 0; rp2 < n_rparts; rp2++) {
            if (r_parts[rp2].entries_hdr) scratch_free(r_parts[rp2].entries_hdr);
            if (l_parts[rp2].entries_hdr) scratch_free(l_parts[rp2].entries_hdr);
        }
        scratch_free(r_parts_hdr);
        scratch_free(l_parts_hdr);

        /* Compute total output size and consolidate per-partition buffers */
        for (uint32_t rp2 = 0; rp2 < n_rparts; rp2++)
            pair_count += part_counts[rp2];

        /* FULL OUTER: count unmatched right rows */
        int64_t unmatched_right = 0;
        if (join_type == 2 && matched_right) {
            for (int64_t r = 0; r < right_rows; r++)
                if (!matched_right[r]) unmatched_right++;
        }
        int64_t total_out = pair_count + unmatched_right;

        if (total_out > 0) {
            l_idx = (int64_t*)scratch_alloc(&l_idx_hdr, (size_t)total_out * sizeof(int64_t));
            r_idx = (int64_t*)scratch_alloc(&r_idx_hdr, (size_t)total_out * sizeof(int64_t));
            if (!l_idx || !r_idx) {
                scratch_free(l_idx_hdr); scratch_free(r_idx_hdr);
                l_idx_hdr = NULL; r_idx_hdr = NULL;
                for (uint32_t rp2 = 0; rp2 < n_rparts; rp2++) {
                    if (pp_l_hdr[rp2]) scratch_free(pp_l_hdr[rp2]);
                    if (pp_r_hdr[rp2]) scratch_free(pp_r_hdr[rp2]);
                }
                scratch_free(pp_meta_hdr);
                scratch_free(pcounts_hdr);
                if (matched_right_hdr) scratch_free(matched_right_hdr);
                matched_right_hdr = NULL;
                join_keys_drop(key_vecs_hdr, key_slots);
                return ray_error("oom", NULL);
            }

            /* Copy per-partition results into contiguous arrays (int32→int64
             * widen), each partition at its prefix offset; over the pool
             * when it is a large copy. */
            int64_t off = 0;
            ray_t* poff_hdr = NULL;
            int64_t* poff = n_rparts > 1 && ray_pool_par_dispatch_ok(pool, pair_count, 1 << 20)
                          ? (int64_t*)scratch_alloc(&poff_hdr, (size_t)n_rparts * sizeof(int64_t)) : NULL;
            bool cancel = false;
            if (poff) {
                for (uint32_t rp2 = 0; rp2 < n_rparts; rp2++) {
                    poff[rp2] = off;
                    if (part_counts[rp2] > 0 && pp_l[rp2] && pp_r[rp2]) off += part_counts[rp2];
                }
                join_consolidate_ctx_t cc = { .pp_l = pp_l, .pp_r = pp_r, .part_counts = part_counts,
                                              .part_off = poff, .l_idx = l_idx, .r_idx = r_idx, .swap = swap };
                ray_pool_dispatch_n(pool, join_consolidate_fn, &cc, n_rparts);
                ray_profile_tick("join: consolidated pairs over the pool");
                scratch_free(poff_hdr);
                cancel = pool_cancelled(pool);   /* a skipped partition's pairs are unwritten */
            } else {
                /* a small copy, or no room for the offsets: one pass here */
                join_consolidate_ctx_t cc = { .pp_l = pp_l, .pp_r = pp_r, .part_counts = part_counts,
                                              .part_off = &off, .l_idx = l_idx, .r_idx = r_idx, .swap = swap };
                for (uint32_t rp2 = 0; rp2 < n_rparts; rp2++) {
                    cc.pp_l = pp_l + rp2; cc.pp_r = pp_r + rp2; cc.part_counts = part_counts + rp2;
                    join_consolidate_fn(&cc, 0, 0, 1);
                    if (part_counts[rp2] > 0 && pp_l[rp2] && pp_r[rp2]) off += part_counts[rp2];
                }
            }
            if (cancel) {
                scratch_free(l_idx_hdr); scratch_free(r_idx_hdr);
                l_idx_hdr = NULL; r_idx_hdr = NULL;
                for (uint32_t rp2 = 0; rp2 < n_rparts; rp2++) {
                    if (pp_l_hdr[rp2]) scratch_free(pp_l_hdr[rp2]);
                    if (pp_r_hdr[rp2]) scratch_free(pp_r_hdr[rp2]);
                }
                scratch_free(pp_meta_hdr);
                scratch_free(pcounts_hdr);
                if (matched_right_hdr) scratch_free(matched_right_hdr);
                matched_right_hdr = NULL;
                join_keys_drop(key_vecs_hdr, key_slots);
                return ray_error("cancel", NULL);
            }

            /* FULL OUTER: append unmatched right rows */
            if (unmatched_right > 0) {
                full_right_only_start = pair_count;
                for (int64_t r = 0; r < right_rows; r++) {
                    if (!matched_right[r]) {
                        l_idx[off] = -1;
                        r_idx[off] = r;
                        off++;
                    }
                }
            }
            pair_count = total_out;
        }

        /* Free per-partition buffers allocated by worker threads.
         * Safe: ray_pool_dispatch_n has completed (workers are back on semaphore),
         * ray_parallel_flag is 0, and ray_free handles cross-heap deallocation
         * by handing each block to the worker heap that owns it, which takes
         * it back on its own next allocation — no collector call involved. */
        for (uint32_t rp2 = 0; rp2 < n_rparts; rp2++) {
            if (pp_l_hdr[rp2]) scratch_free(pp_l_hdr[rp2]);
            if (pp_r_hdr[rp2]) scratch_free(pp_r_hdr[rp2]);
        }
        scratch_free(pp_meta_hdr);
        scratch_free(pcounts_hdr);
        goto join_gather;
    }

chained_ht_fallback:;
    /* ── Chained HT path (small joins / radix OOM fallback) ────────── */
    uint64_t ht_cap64 = JHT_MIN_CAP;
    uint64_t target = (uint64_t)right_rows * 2;
    while (ht_cap64 < target) ht_cap64 *= 2;
    if (ht_cap64 > UINT32_MAX) ht_cap64 = (uint64_t)1 << 31;
    uint32_t ht_cap = (uint32_t)ht_cap64;

    uint32_t* ht_next = (uint32_t*)scratch_alloc(&ht_next_hdr, (size_t)right_rows * sizeof(uint32_t));
    // cppcheck-suppress internalAstError
    // Valid C11/C17 _Atomic(T)* declaration; cppcheck parser may mis-handle this syntax.
    _Atomic(uint32_t)* ht_heads = (_Atomic(uint32_t)*)scratch_alloc(&ht_heads_hdr, ht_cap * sizeof(uint32_t));
    if (!ht_next || !ht_heads) {
        scratch_free(ht_next_hdr); scratch_free(ht_heads_hdr);
        join_keys_drop(key_vecs_hdr, key_slots);
        return ray_error("oom", NULL);
    }
    memset(ht_heads, 0xFF, ht_cap * sizeof(uint32_t));  /* JHT_EMPTY = 0xFFFFFFFF */

    /* Phase 0.5: ASP-Join — extract semijoin filter from factorized left side.
     * When the left input comes from a factorized expand (_count column present),
     * build a RAY_SEL bitmap of left-side key values to skip right-side rows
     * during hash-build whose keys can't match any left-side row. */
    uint64_t* asp_bits = NULL;
    int64_t asp_key_max = 0;
    if (n_keys == 1 && join_type == 0 && l_key_vecs[0] &&
        l_key_vecs[0]->type == RAY_I64 && right_rows > left_rows * 2) {
        int64_t cnt_sym = ray_sym_intern("_count", 6);
        ray_col_meta_t cnt_m;
        if (ray_table_col_meta(left_table, cnt_sym, &cnt_m)) {  /* left is factorized */
            int64_t* lk = (int64_t*)ray_data(l_key_vecs[0]);
            int64_t lk_max = 0;
            for (int64_t i = 0; i < left_rows; i++)
                if (lk[i] > lk_max) lk_max = lk[i];

            if (lk_max < (int64_t)1 << 24) {
                asp_sel = ray_sel_new(lk_max + 1);
                if (asp_sel && !RAY_IS_ERR(asp_sel)) {
                    asp_bits = ray_sel_bits(asp_sel);
                    asp_key_max = lk_max;
                    for (int64_t i = 0; i < left_rows; i++) {
                        int64_t k = lk[i];
                        if (k >= 0 && k <= lk_max)
                            RAY_SEL_BIT_SET(asp_bits, k);
                    }
                }
            }
        }
    }

    {
        join_build_ctx_t bctx = {
            .ht_heads   = ht_heads,
            .ht_next    = ht_next,
            .ht_mask    = ht_cap - 1,
            .r_key_vecs = r_key_vecs,
            .n_keys     = n_keys,
            .asp_bits   = asp_bits,
            .asp_key_max = asp_key_max,
            .nullfree   = keys_kf,
        };
        if (pool && right_rows > RAY_PARALLEL_THRESHOLD)
            ray_pool_dispatch(pool, join_build_fn, &bctx, right_rows);
        else
            join_build_fn(&bctx, 0, 0, right_rows);
    }
    CHECK_CANCEL_GOTO(pool, join_cleanup);

    /* Pass 1.5 (#595): right-side key bitmap prefilter.  Any key count and
     * the whole integer/SYM key family, inner and left joins; applied when
     * the left side is large enough to amortise the bitmaps (> 2x right).
     * join_pf_choose keeps only bitmaps that reject on a sample of the left
     * side, so a join where most left rows match pays no per-row test. */
    /* #595 step 3: an inner join whose left key column carries a hash
     * index probes only the rows the index gives, when that is cheaper
     * (join_index_candidates); the prefilter is then not built. */
    /* (the size gate first, inline: a right side this large reads nothing) */
    int64_t n_cand = -1;
    if (join_type == 0 && right_rows * JOIN_IDX_RISK < left_rows) {
        int32_t ik = join_index_choose(join_keys_orig(key_vecs, key_slots, 0),
                                       join_keys_orig(key_vecs, key_slots, 1),
                                       n_keys, left_rows, JOIN_IDX_RATIO_JOIN);
        if (ik >= 0)
            n_cand = join_index_candidates(join_keys_orig(key_vecs, key_slots, 0),
                                           join_keys_orig(key_vecs, key_slots, 1),
                                           (uint32_t)ik, left_rows, JOIN_IDX_RATIO_JOIN,
                                           &cand_hdr, &cand);
    }
    if (n_cand < 0 && (join_type == 0 || join_type == 1) && !ray_join_no_prefilter &&
        left_rows > right_rows * 2) {
        n_pf = join_pf_choose(pf_cols, l_key_vecs, r_key_vecs, n_keys,
                              left_rows, right_rows);
        if (n_pf) ray_join_prefilter_builds++;
    }

    /* Pass 2: Parallel probe (two-pass: count → prefix-sum → fill) */
    int64_t iter_rows = n_cand >= 0 ? n_cand : left_rows;
    uint32_t n_tasks = (uint32_t)((iter_rows + JOIN_MORSEL - 1) / JOIN_MORSEL);
    if (n_tasks == 0) n_tasks = 1;
    /* #599: below the settable floor the morsels run on this thread.  Same
     * morsels either way, so the output and its order do not change. */
    bool par_probe = pool && n_tasks > 1 && iter_rows >= ray_join_par_min();

    int64_t* morsel_counts = (int64_t*)scratch_calloc(&counts_hdr,
                              (size_t)(n_tasks + 1) * sizeof(int64_t));
    if (!morsel_counts) {
        scratch_free(ht_next_hdr); scratch_free(ht_heads_hdr);
        join_keys_drop(key_vecs_hdr, key_slots);
        for (uint32_t j = 0; j < n_pf; j++) scratch_free(pf_cols[j].bits_hdr);
        if (cand_hdr) scratch_free(cand_hdr);
        if (asp_sel) ray_release(asp_sel);
        return ray_error("oom", NULL);
    }

    /* For FULL OUTER JOIN, allocate matched_right tracker */
    if (join_type == 2 && right_rows > 0) {
        matched_right = (_Atomic(uint8_t)*)scratch_calloc(&matched_right_hdr,
                                                           (size_t)right_rows);
        if (!matched_right) goto join_cleanup;
    }

    join_probe_ctx_t probe_ctx = {
        .ht_heads    = ht_heads,
        .ht_next     = ht_next,
        .ht_cap      = ht_cap,
        .l_key_vecs  = l_key_vecs,
        .r_key_vecs  = r_key_vecs,
        .n_keys      = n_keys,
        .join_type   = join_type,
        .left_rows   = left_rows,
        .morsel_counts = morsel_counts,
        .matched_right = matched_right,
        .pf          = pf_cols,
        .n_pf        = n_pf,
        .nullfree    = keys_kf,
        .cand        = cand,
        .n_cand      = n_cand,
    };
    if (n_keys == 1 && keys_nullfree && l_key_vecs[0] && r_key_vecs[0] &&
        !ray_is_atom(l_key_vecs[0]) && !ray_is_atom(r_key_vecs[0]) &&
        join_i64_key_type(l_key_vecs[0]->type) && join_i64_key_type(r_key_vecs[0]->type)) {
        probe_ctx.l64 = (const int64_t*)ray_data(l_key_vecs[0]);
        probe_ctx.r64 = (const int64_t*)ray_data(r_key_vecs[0]);
    }

    /* A left join over distinct right keys: the lookup, with no count pass
     * and no pair arrays (join_left_lookup); NULL from it runs the pairs.
     * Its cell tables copy every right payload cell once, serially, and
     * live together; it runs when the left rows it fills are at least as
     * many as the right rows it copies, and the tables take no more bytes
     * than the two 8-byte row numbers a left row the pairs write. */
    if (join_type == 1 && n_cand < 0 && left_rows >= right_rows &&
        join_lookup_scratch(g, ext, right_table, right_rows) <= 16.0 * (double)left_rows) {
        bool vecs = true;
        for (uint32_t k = 0; k < n_keys && vecs; k++)
            vecs = l_key_vecs[k] && r_key_vecs[k] &&
                   !ray_is_atom(l_key_vecs[k]) && !ray_is_atom(r_key_vecs[k]);
        if (vecs && join_right_keys_distinct(ht_heads, ht_next, ht_cap, r_key_vecs,
                                             n_keys, keys_kf, right_rows)) {
            result = join_left_lookup(g, ext, left_table, right_table, &probe_ctx, pool);
            if (result) goto join_cleanup;
        }
    }

    /* Minimum heads occupy only 1 KiB: choose no-lookahead callbacks here.
     * Bodies share their implementation; constant modes remove the row-loop
     * capacity decision instead of relying on compiler loop unswitching. */
    bool pf_s64 = join_pf_single64(pf_cols, n_pf);
    const ray_pool_fn count_probe = n_cand >= 0 ? join_count_cand_fn
        : ht_cap > JHT_MIN_CAP
        ? (pf_s64 ? join_count_s64_fn : join_count_fn)
        : (pf_s64 ? join_count_tiny_s64_fn : join_count_tiny_fn);
    /* 2a: Count matches per morsel */
    if (par_probe) {
        atomic_fetch_add_explicit(&ray_join_par_probes, 1, memory_order_relaxed);
        ray_pool_dispatch_n(pool, count_probe, &probe_ctx, n_tasks);
    } else
        for (uint32_t t = 0; t < n_tasks; t++)
            count_probe(&probe_ctx, 0, t, t + 1);

    /* Prefix sum → morsel_offsets (reuse counts array as offsets) */
    pair_count = 0;
    for (uint32_t t = 0; t < n_tasks; t++) {
        int64_t cnt = morsel_counts[t];
        morsel_counts[t] = pair_count;
        pair_count += cnt;
    }

    /* Allocate output pair arrays */
    if (pair_count > 0) {
        l_idx = (int64_t*)scratch_alloc(&l_idx_hdr, (size_t)pair_count * sizeof(int64_t));
        r_idx = (int64_t*)scratch_alloc(&r_idx_hdr, (size_t)pair_count * sizeof(int64_t));
        if (!l_idx || !r_idx) goto join_cleanup;
    }

    /* 2b: Fill match pairs */
    probe_ctx.morsel_offsets = morsel_counts;  /* now holds prefix sums */
    probe_ctx.l_idx = l_idx;
    probe_ctx.r_idx = r_idx;

    if (pair_count > 0) {
        const ray_pool_fn fill_probe = n_cand >= 0 ? join_fill_cand_fn
            : ht_cap > JHT_MIN_CAP
            ? (pf_s64 ? join_fill_s64_fn : join_fill_fn)
            : (pf_s64 ? join_fill_tiny_s64_fn : join_fill_tiny_fn);
        if (par_probe) {
            atomic_fetch_add_explicit(&ray_join_par_probes, 1, memory_order_relaxed);
            ray_pool_dispatch_n(pool, fill_probe, &probe_ctx, n_tasks);
        } else
            for (uint32_t t = 0; t < n_tasks; t++)
                fill_probe(&probe_ctx, 0, t, t + 1);
    }

    CHECK_CANCEL_GOTO(pool, join_cleanup);

    /* FULL OUTER: append unmatched right rows (l_idx=-1, r_idx=r) */
    if (join_type == 2 && matched_right) {
        int64_t unmatched_right = 0;
        for (int64_t r = 0; r < right_rows; r++)
            if (!matched_right[r]) unmatched_right++;

        if (unmatched_right > 0) {
            int64_t total = pair_count + unmatched_right;
            ray_t* new_l_hdr;
            ray_t* new_r_hdr;
            int64_t* new_l = (int64_t*)scratch_alloc(&new_l_hdr,
                                (size_t)total * sizeof(int64_t));
            int64_t* new_r = (int64_t*)scratch_alloc(&new_r_hdr,
                                (size_t)total * sizeof(int64_t));
            if (!new_l || !new_r) {
                scratch_free(new_l_hdr); scratch_free(new_r_hdr);
                goto join_cleanup;
            }
            if (pair_count > 0) {
                memcpy(new_l, l_idx, (size_t)pair_count * sizeof(int64_t));
                memcpy(new_r, r_idx, (size_t)pair_count * sizeof(int64_t));
            }
            scratch_free(l_idx_hdr);
            scratch_free(r_idx_hdr);
            full_right_only_start = pair_count;
            int64_t off = pair_count;
            for (int64_t r = 0; r < right_rows; r++) {
                if (!matched_right[r]) {
                    new_l[off] = -1;
                    new_r[off] = r;
                    off++;
                }
            }
            l_idx = new_l;  r_idx = new_r;
            l_idx_hdr = new_l_hdr;  r_idx_hdr = new_r_hdr;
            pair_count = total;
        }
    }

join_gather:;
    /* Pass 3: Build result table with parallel column gather.
     * Use multi_gather for batched column access when possible (non-nullable
     * indices), falling back to per-column gather for nullable RIGHT columns. */
    int64_t left_ncols = ray_table_ncols(left_table);
    int64_t right_ncols = ray_table_ncols(right_table);
    /* Share left columns only when the LEFT join's actual mapping preserves
     * every left row in order. Cardinality alone is not sufficient: radix
     * partitioning can reorder even a one-to-one join's output.
     * Retained columns already carry their nulls, pools and symbol domains;
     * do not rewrite metadata on these shared objects below. */
    bool left_identity = join_type == 1 && pair_count == left_rows;
    if (left_identity) {
        /* the first rows answer a reordered join at once; past them the
         * rest is checked over the pool */
        int64_t head = pair_count < 65536 ? pair_count : 65536;
        for (int64_t i = 0; i < head; i++)
            if (l_idx[i] != i) { left_identity = false; break; }
        if (left_identity && head < pair_count) {
            join_identity_ctx_t ic = { .l_idx = l_idx, .n = pair_count, .differs = 0 };
            ic.chunk = (pair_count + 1023) / 1024;
            if (ic.chunk < 65536) ic.chunk = 65536;
            int64_t chunks = (pair_count + ic.chunk - 1) / ic.chunk;
            if (ray_pool_par_dispatch_ok(pool, pair_count, 1 << 20)) {
                ray_pool_dispatch_n(pool, join_identity_fn, &ic, (uint32_t)chunks);
                ray_profile_tick("join: left identity checked over the pool");
                /* a skipped chunk is unchecked: not shared */
                if (pool_cancelled(pool)) ic.differs = 1;
                else if (atomic_load_explicit(&ic.differs, memory_order_relaxed))
                    ray_profile_tick("join: left identity differs past its first rows");
            } else join_identity_fn(&ic, 0, 0, chunks);
            left_identity = !atomic_load_explicit(&ic.differs, memory_order_relaxed);
        }
    }
    result = ray_table_new(left_ncols + right_ncols);
    if (!result || RAY_IS_ERR(result)) goto join_cleanup;

    /* Output-column arrays sized to the actual table widths — the gather
     * stage below batches through multi_gather only when a side fits
     * MGATHER_MAX_COLS and falls back to per-column gather otherwise, so
     * no column may be dropped here (a fixed [16] cap used to silently
     * truncate wide-table join results). */
    size_t out_slots = (size_t)(left_ncols * 3 + right_ncols * 3);
    {
        void* out_mem = scratch_alloc(&out_cols_hdr,
                                      (out_slots ? out_slots : 1) * sizeof(void*));
        if (!out_mem) {
            ray_release(result);
            result = ray_error("oom", NULL);
            goto join_cleanup;
        }
    }
    memset(ray_data(out_cols_hdr), 0,
           (out_slots ? out_slots : 1) * sizeof(void*));
    ray_t** l_out_cols  = (ray_t**)ray_data(out_cols_hdr);
    int64_t* l_out_names = (int64_t*)(l_out_cols + left_ncols);
    ray_t** r_out_cols  = (ray_t**)(l_out_names + left_ncols);
    ray_t** r_src_cols  = r_out_cols + right_ncols;
    int64_t* r_out_names = (int64_t*)(r_src_cols + right_ncols);
    ray_t** l_src_cols  = (ray_t**)(r_out_names + right_ncols);

    /* Allocate all output columns upfront for batched gather.  Each source
     * column is fetched once (borrowed plain object) and kept in
     * l_src_cols / r_src_cols for the gather and propagate passes. */
    int64_t l_out_count = 0;
    bool l_has_list = false;
    for (int64_t c = 0; c < left_ncols; c++) {
        /* rows in place: an encoded column passes through encoded, and
         * nothing decodes it here; a key passes on the decode its probe read */
        ray_t* slot = left_identity ? ray_table_slot_idx(left_table, c) : NULL;
        ray_t* col = slot && slot->type == RAY_ENCCOL && !ray_enccol_is_parted(slot) &&
                     !join_is_left_key(g, ext, ray_table_col_name(left_table, c))
                   ? slot : ray_table_col_idx(left_table, c);
        if (!col) continue;
        if (RAY_IS_ERR(col)) {
            for (int64_t i = 0; i < l_out_count; i++) ray_release(l_out_cols[i]);
            ray_release(result);
            result = col;
            goto join_cleanup;
        }
        ray_t* new_col;
        /* Slice COW copies only its header, leaving the parent shared.
         * Preserve the old independent gather for this representation. */
        if (left_identity && (col->type == RAY_ENCCOL || !(col->attrs & RAY_ATTR_SLICE))) {
            ray_retain(col);
            new_col = col;
        } else {
            new_col = col->type == RAY_LIST
                ? join_gather_list_col(col, l_idx, pair_count)
                : col_vec_new(col, pair_count);
        }
        if (!new_col || RAY_IS_ERR(new_col)) {
            ray_t* err = new_col ? new_col : ray_error("oom", NULL);
            for (int64_t i = 0; i < l_out_count; i++) ray_release(l_out_cols[i]);
            ray_release(result);
            result = err;
            goto join_cleanup;
        }
        if (col->type == RAY_LIST) l_has_list = true;
        else if (new_col != col) new_col->len = pair_count;
        l_out_cols[l_out_count] = new_col;
        l_src_cols[l_out_count] = col;
        l_out_names[l_out_count] = ray_table_col_name(left_table, c);
        l_out_count++;
    }

    int64_t r_out_count = 0;
    bool r_has_list = false;
    for (int64_t c = 0; c < right_ncols; c++) {
        ray_t* col = ray_table_col_idx(right_table, c);
        int64_t name_id = ray_table_col_name(right_table, c);
        if (!col) continue;
        if (RAY_IS_ERR(col)) {
            for (int64_t i = 0; i < l_out_count; i++) ray_release(l_out_cols[i]);
            for (int64_t i = 0; i < r_out_count; i++) ray_release(r_out_cols[i]);
            ray_release(result);
            result = col;
            goto join_cleanup;
        }
        bool is_key = false;
        for (uint32_t k = 0; k < n_keys; k++) {
            ray_op_ext_t* rk = find_ext(g, ext->join.right_keys[k]);
            if (rk && rk->base.opcode == OP_SCAN && rk->sym == name_id) {
                is_key = true; break;
            }
        }
        if (is_key) continue;
        ray_t* new_col = col->type == RAY_LIST
            ? join_gather_list_col(col, r_idx, pair_count)
            : col_vec_new(col, pair_count);
        if (!new_col || RAY_IS_ERR(new_col)) {
            ray_t* err = new_col ? new_col : ray_error("oom", NULL);
            for (int64_t i = 0; i < l_out_count; i++) ray_release(l_out_cols[i]);
            for (int64_t i = 0; i < r_out_count; i++) ray_release(r_out_cols[i]);
            ray_release(result);
            result = err;
            goto join_cleanup;
        }
        if (col->type == RAY_LIST) r_has_list = true;
        else new_col->len = pair_count;
        r_out_cols[r_out_count] = new_col;
        r_src_cols[r_out_count] = col;
        r_out_names[r_out_count] = name_id;
        r_out_count++;
    }

    if (pair_count > 0) {
        /* Left columns: multi_gather (non-nullable for INNER/LEFT) */
        bool l_nullable = (join_type == 2);  /* only FULL OUTER */
        if (!left_identity && !l_nullable && !l_has_list &&
            l_out_count > 1 && l_out_count <= MGATHER_MAX_COLS) {
            multi_gather_ctx_t mgctx = { .idx = l_idx, .ncols = l_out_count };
            for (int64_t si = 0; si < l_out_count; si++) {
                ray_t* col = l_src_cols[si];
                mgctx.srcs[si] = (char*)ray_data(col);
                mgctx.dsts[si] = (char*)ray_data(l_out_cols[si]);
                mgctx.esz[si] = col_esz(col);
            }
            if (pool && pair_count > RAY_PARALLEL_THRESHOLD)
                ray_pool_dispatch(pool, multi_gather_fn, &mgctx, pair_count);
            else
                multi_gather_fn(&mgctx, 0, 0, pair_count);
        } else {
            /* Gather newly allocated columns, including slice fallbacks.
             * Retained identity outputs already have their source values. */
            for (int64_t si = 0; si < l_out_count; si++) {
                ray_t* col = l_src_cols[si];
                if (l_out_cols[si] != col && col->type != RAY_LIST) {
                    gather_ctx_t gctx = {
                        .idx = l_idx, .src_col = col, .dst_col = l_out_cols[si],
                        .esz = col_esz(col), .nullable = l_nullable,
                    };
                    if (pool && pair_count > RAY_PARALLEL_THRESHOLD)
                        ray_pool_dispatch(pool, gather_fn, &gctx, pair_count);
                    else
                        gather_fn(&gctx, 0, 0, pair_count);
                }
            }
        }

        /* Right columns: per-column gather (nullable for LEFT/FULL OUTER) */
        bool r_nullable = (join_type >= 1);
        if (!r_nullable && !r_has_list &&
            r_out_count > 1 && r_out_count <= MGATHER_MAX_COLS) {
            multi_gather_ctx_t mgctx = { .idx = r_idx, .ncols = r_out_count };
            for (int64_t i = 0; i < r_out_count; i++) {
                mgctx.srcs[i] = (char*)ray_data(r_src_cols[i]);
                mgctx.dsts[i] = (char*)ray_data(r_out_cols[i]);
                mgctx.esz[i] = col_esz(r_out_cols[i]);
            }
            if (pool && pair_count > RAY_PARALLEL_THRESHOLD)
                ray_pool_dispatch(pool, multi_gather_fn, &mgctx, pair_count);
            else
                multi_gather_fn(&mgctx, 0, 0, pair_count);
        } else {
            for (int64_t i = 0; i < r_out_count; i++) {
                if (r_src_cols[i]->type != RAY_LIST) {
                    gather_ctx_t gctx = {
                        .idx = r_idx, .src_col = r_src_cols[i], .dst_col = r_out_cols[i],
                        .esz = col_esz(r_src_cols[i]), .nullable = r_nullable,
                    };
                    if (pool && pair_count > RAY_PARALLEL_THRESHOLD)
                        ray_pool_dispatch(pool, gather_fn, &gctx, pair_count);
                    else
                        gather_fn(&gctx, 0, 0, pair_count);
                }
            }
        }
    }

    /* Propagate RAY_STR string pools and null bitmaps from source columns.
     * SYM outputs gather raw cell ids from exactly one side's column —
     * adopt that source's domain (sym-domain Phase 2; no-op while all
     * domains are the runtime singleton). */
    {
        for (int64_t si = 0; si < l_out_count; si++) {
            ray_t* col = l_src_cols[si];
            if (l_out_cols[si] == col) continue;  /* retained, metadata intact */
            col_propagate_str_pool(l_out_cols[si], col);
            /* a left row index is -1 only in a full join's right-only rows */
            if (col->type != RAY_LIST && (join_type == 2 || ray_vec_may_have_nulls(col)))
                col_propagate_nulls_gather(l_out_cols[si], col, l_idx, pair_count);
            if (l_out_cols[si]->type == RAY_SYM)
                ray_sym_vec_adopt_domain(l_out_cols[si], col);
        }
    }
    if (join_type == 2 && full_right_only_start >= 0) {
        for (int64_t si = 0; si < l_out_count; si++) {
            int64_t name_id = l_out_names[si];
            ray_t* r_key_col = NULL;
            for (uint32_t k = 0; k < n_keys; k++) {
                ray_op_ext_t* lk = find_ext(g, ext->join.left_keys[k]);
                if (!lk || lk->base.opcode != OP_SCAN || lk->sym != name_id)
                    continue;
                /* the table's own column: output cells keep their domain */
                r_key_col = join_keys_orig(key_vecs, key_slots, 1)[k];
                break;
            }
            if (!r_key_col) continue;
            /* two key types that compare by value: the left column's type
             * holds each right-only key exactly, or the join fails (#3510) */
            int conv = join_store_key_kind(l_out_cols[si]->type, r_key_col->type);
            for (int64_t row = full_right_only_start; row < pair_count; row++) {
                int rc = conv ? join_store_key_conv(l_out_cols[si], row, r_key_col, r_idx[row], conv)
                              : join_store_key_cell(l_out_cols[si], row, r_key_col, r_idx[row]);
                /* A right-only key the left column's symbol file cannot
                 * hold: the column moves to the runtime domain, where every
                 * symbol can be stored, and the cell is stored again. */
                if (rc != 0 && l_out_cols[si]->type == RAY_SYM &&
                    ray_sym_vec_domain(l_out_cols[si]) != ray_sym_runtime_domain()) {
                    ray_t* rt = join_sym_out_to_runtime(l_out_cols[si], row);
                    if (RAY_IS_ERR(rt)) {
                        for (int64_t j = 0; j < l_out_count; j++)
                            if (l_out_cols[j]) ray_release(l_out_cols[j]);
                        for (int64_t j = 0; j < r_out_count; j++)
                            if (r_out_cols[j]) ray_release(r_out_cols[j]);
                        ray_release(result);
                        result = rt;
                        goto join_cleanup;
                    }
                    ray_release(l_out_cols[si]);
                    l_out_cols[si] = rt;
                    rc = join_store_key_cell(rt, row, r_key_col, r_idx[row]);
                }
                if (rc != 0) {
                    ray_t* err = ray_error("domain", "full-join: key value cannot be represented in output column");
                    for (int64_t j = 0; j < l_out_count; j++)
                        if (l_out_cols[j]) ray_release(l_out_cols[j]);
                    for (int64_t j = 0; j < r_out_count; j++)
                        if (r_out_cols[j]) ray_release(r_out_cols[j]);
                    ray_release(result);
                    result = err;
                    goto join_cleanup;
                }
            }
        }
    }
    for (int64_t i = 0; i < r_out_count; i++) {
        col_propagate_str_pool(r_out_cols[i], r_src_cols[i]);
        /* a right row index is -1 only in a left or full join */
        if (r_src_cols[i]->type != RAY_LIST &&
            (join_type >= 1 || ray_vec_may_have_nulls(r_src_cols[i])))
            col_propagate_nulls_gather(r_out_cols[i], r_src_cols[i], r_idx, pair_count);
        if (r_out_cols[i]->type == RAY_SYM)
            ray_sym_vec_adopt_domain(r_out_cols[i], r_src_cols[i]);
    }

    /* Add columns to result */
    for (int64_t i = 0; i < l_out_count; i++) {
        result = ray_table_add_col(result, l_out_names[i], l_out_cols[i]);
        ray_release(l_out_cols[i]);
    }
    for (int64_t i = 0; i < r_out_count; i++) {
        result = ray_table_add_col(result, r_out_names[i], r_out_cols[i]);
        ray_release(r_out_cols[i]);
    }

join_cleanup:
    if (out_cols_hdr) scratch_free(out_cols_hdr);
    if (ht_next_hdr) scratch_free(ht_next_hdr);
    if (ht_heads_hdr) scratch_free(ht_heads_hdr);
    scratch_free(l_idx_hdr);
    scratch_free(r_idx_hdr);
    if (counts_hdr) scratch_free(counts_hdr);
    scratch_free(matched_right_hdr);
    join_keys_drop(key_vecs_hdr, key_slots);
    for (uint32_t j = 0; j < n_pf; j++) scratch_free(pf_cols[j].bits_hdr);
    if (cand_hdr) scratch_free(cand_hdr);
    if (asp_sel) ray_release(asp_sel);

    return result;
}

typedef ray_t* (*join_flat_fn_t)(ray_graph_t*, ray_op_t*, ray_t*, ray_t*);

/* Monotonic count of per-segment runs taken by the broadcast-streaming
 * fast-path below (one side parted, streamed against the whole other
 * side).  Bumped once per segment; surfaced via (.sys.mem)'s
 * "join-perpart-runs" (mirrors ray_sort_perpart_runs, query.c). */
static _Atomic(int64_t) ray_join_perpart_runs_ctr = 0;

int64_t ray_join_perpart_runs(void) {
    return atomic_load_explicit(&ray_join_perpart_runs_ctr,
                                 memory_order_relaxed);
}

/* Broadcast-streaming fast-path: exactly one side is parted (the
 * "streamed" side) and the other is a whole in-RAM table (the "resident"
 * side).  For each segment of the streamed side, replace that side with
 * its segment sub-table and call the WHOLE flat kernel on the
 * one-segment-vs-whole-other-side pair, PRESERVING the original left/right
 * roles (so output column order/semantics match the flat call exactly),
 * then concat-merge the per-segment results.  This bounds working memory
 * to one segment + the resident side + the running result, and reuses the
 * flat kernel unchanged (rebuilding its hash per segment is negligible —
 * it always builds on the small/resident side or a single segment).
 *
 * Eligibility depends on the join TYPE and WHICH side is parted, because
 * unmatched-row emission can span segments:
 *   - INNER (join_type 0): symmetric, either side parted is eligible.
 *   - LEFT (join_type 1): eligible only if the parted side is LEFT (probe) —
 *     each left segment resolves match/unmatched against the WHOLE right
 *     side in that call.  RIGHT parted is INELIGIBLE (a left row unmatched
 *     against one right segment might match another — cross-segment).
 *   - ANTI: eligible only if the parted side is LEFT, same reasoning.
 *   - FULL (join_type 2): INELIGIBLE always — unmatched rows from BOTH
 *     sides can span segments.
 * `op->opcode` distinguishes OP_JOIN (join_type 0/1/2 from ext->join) from
 * OP_ANTIJOIN (always anti semantics, no join_type field consulted).
 * Returns NULL if the shape is ineligible (caller falls through to the
 * Task-1 flatten); an owned result or an error otherwise. */
static ray_t* join_broadcast_stream(ray_graph_t* g, ray_op_t* op,
                                     ray_t* left_table, ray_t* right_table,
                                     join_flat_fn_t flat_fn) {
    bool left_parted  = join_table_has_parted_col(left_table);
    bool right_parted = join_table_has_parted_col(right_table);
    if (left_parted == right_parted) return NULL;  /* both or neither: decline */

    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return NULL;

    bool eligible;
    if (op->opcode == OP_ANTIJOIN) {
        eligible = left_parted;  /* ANTI: only LEFT-parted is safe to stream */
    } else {
        switch (ext->join.join_type) {
        case 0:  eligible = true;         break;  /* INNER: symmetric */
        case 1:  eligible = left_parted;  break;  /* LEFT: probe side only */
        default: eligible = false;        break;  /* FULL (2): never */
        }
    }
    if (!eligible) return NULL;

    ray_t* streamed  = left_parted ? left_table  : right_table;
    int64_t nseg = join_parted_seg_count(streamed);
    if (nseg < 1) return NULL;  /* not actually parted: decline */

    /* The per-segment results are kept and merged once at the end, each
     * copied once: merging into a running result re-copied it per segment. */
    ray_t* parts_hdr = NULL;
    ray_t** parts = (ray_t**)scratch_alloc(&parts_hdr, (size_t)nseg * sizeof(ray_t*));
    if (!parts) return ray_error("oom", NULL);
    for (int64_t s = 0; s < nseg; s++) {
        ray_t* seg = build_segment_table(streamed, (int32_t)s);
        if (!seg || RAY_IS_ERR(seg)) {
            for (int64_t j = 0; j < s; j++) ray_release(parts[j]);
            scratch_free(parts_hdr);
            return seg ? seg : ray_error("oom", NULL);
        }

        /* seg is flat (no parted/MAPCOMMON column) so this call never
         * re-enters the broadcast path — it goes straight to flat_fn. */
        ray_t* rseg = left_parted ? flat_fn(g, op, seg, right_table)
                                   : flat_fn(g, op, left_table, seg);
        ray_release(seg);
        if (!rseg || RAY_IS_ERR(rseg)) {
            for (int64_t j = 0; j < s; j++) ray_release(parts[j]);
            scratch_free(parts_hdr);
            return rseg ? rseg : ray_error("oom", NULL);
        }

        atomic_fetch_add_explicit(&ray_join_perpart_runs_ctr, 1,
                                   memory_order_relaxed);
        parts[s] = rseg;
    }
    ray_t* accum = ray_result_merge_n(parts, nseg);
    for (int64_t j = 0; j < nseg; j++) ray_release(parts[j]);
    scratch_free(parts_hdr);
    return accum;
}

/* Parted-input guard: a parted table's columns are raw segment-array
 * wrappers (->len == n_parts, not nrows) — the flat kernels index them by
 * row position up to nrows-1, an OOB read (SIGSEGV).  Flatten any parted
 * or MAPCOMMON side into an in-RAM table before dispatching to the
 * unchanged flat kernel; either side (or both) may be parted.  Shared by
 * exec_join and exec_antijoin below.  The broadcast-streaming fast-path
 * above intercepts BEFORE this flatten for the shapes it can safely
 * stream; anything it declines falls through to the flatten here. */
static ray_t* join_with_parted_guard(ray_graph_t* g, ray_op_t* op,
                                      ray_t* left_table, ray_t* right_table,
                                      join_flat_fn_t flat_fn) {
    if (!left_table || RAY_IS_ERR(left_table)) return left_table;
    if (!right_table || RAY_IS_ERR(right_table)) return right_table;

    ray_t* streamed = join_broadcast_stream(g, op, left_table, right_table, flat_fn);
    if (streamed) return streamed;

    ray_t* left_flat = NULL;
    ray_t* right_flat = NULL;

    if (join_table_has_parted_col(left_table)) {
        left_flat = join_flatten_parted(left_table);
        if (!left_flat || RAY_IS_ERR(left_flat))
            return left_flat ? left_flat : ray_error("oom", NULL);
    }
    if (join_table_has_parted_col(right_table)) {
        right_flat = join_flatten_parted(right_table);
        if (!right_flat || RAY_IS_ERR(right_flat)) {
            if (left_flat) ray_release(left_flat);
            return right_flat ? right_flat : ray_error("oom", NULL);
        }
    }

    ray_t* result = flat_fn(g, op,
                        left_flat ? left_flat : left_table,
                        right_flat ? right_flat : right_table);

    if (left_flat) ray_release(left_flat);
    if (right_flat) ray_release(right_flat);

    return result;
}

ray_t* exec_join(ray_graph_t* g, ray_op_t* op, ray_t* left_table, ray_t* right_table) {
    return join_with_parted_guard(g, op, left_table, right_table, exec_join_flat);
}

/* ============================================================================
 * OP_ANTIJOIN: anti-semi-join — keep left rows with NO matching right row
 * Build hash set from right keys, probe left, emit non-matching left rows.
 * ============================================================================ */

static ray_t* exec_antijoin_flat(ray_graph_t* g, ray_op_t* op,
                            ray_t* left_table, ray_t* right_table) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "anti-join: the plan node has no extension");

    int64_t left_rows  = ray_table_nrows(left_table);
    int64_t right_rows = ray_table_nrows(right_table);

    if (right_rows > (int64_t)INT32_MAX || left_rows > (int64_t)INT32_MAX)
        return ray_error("nyi", "anti-join: a side of more than %lld rows is not supported", (long long)INT32_MAX);

    uint32_t n_keys = ext->join.n_join_keys;

    /* Trivial case: empty right → all left rows pass */
    if (right_rows == 0) {
        ray_retain(left_table);
        return left_table;
    }
    /* Trivial case: empty left → empty result */
    if (left_rows == 0) {
        ray_retain(left_table);
        return left_table;
    }

    /* n_keys is unbounded post-lift (query.c join_impl/antijoin_impl no
     * longer cap at 16; datalog.c callers stay bounded by DL_MAX_ARITY,
     * a separate cap on a different call path) — carve instead of a fixed
     * [16] or a stack VLA (both wrong for an unbounded key count).  One
     * zero-inited carve holds both l_key_vecs and r_key_vecs. */
    size_t key_slots = n_keys ? n_keys : 1;
    ray_t* key_vecs_hdr = NULL;
    ray_t** key_vecs = (ray_t**)scratch_calloc(&key_vecs_hdr,
                                               key_slots * JOIN_KEYS_ARRAYS * sizeof(ray_t*));
    if (!key_vecs) return ray_error("oom", NULL);
    ray_t** l_key_vecs = key_vecs;
    ray_t** r_key_vecs = key_vecs + key_slots;

    for (uint32_t k = 0; k < n_keys; k++) {
        ray_op_ext_t* lk = find_ext(g, ext->join.left_keys[k]);
        ray_op_ext_t* rk = find_ext(g, ext->join.right_keys[k]);
        if (lk && lk->base.opcode == OP_SCAN) {
            l_key_vecs[k] = ray_table_col(left_table, lk->sym);
            if (l_key_vecs[k] && RAY_IS_ERR(l_key_vecs[k])) {
                ray_t* e = l_key_vecs[k];
                join_keys_drop(key_vecs_hdr, key_slots);
                return e;
            }
        }
        if (rk && rk->base.opcode == OP_SCAN) {
            r_key_vecs[k] = ray_table_col(right_table, rk->sym);
            if (r_key_vecs[k] && RAY_IS_ERR(r_key_vecs[k])) {
                ray_t* e = r_key_vecs[k];
                join_keys_drop(key_vecs_hdr, key_slots);
                return e;
            }
        }
        if (rk && rk->base.opcode == OP_CONST && rk->literal)
            r_key_vecs[k] = rk->literal;
    }

    /* Cross-domain SYM keys aligned sequentially, BEFORE the build dispatch. */
    {
        ray_t* e = join_align_sym_keys(key_vecs, key_slots, n_keys, true);
        if (e) { join_keys_drop(key_vecs_hdr, key_slots); return e; }
    }

    /* #597: one proof for the whole anti-join — see join_keys_nullfree. */
    bool keys_nullfree = join_keys_nullfree(l_key_vecs, r_key_vecs, n_keys);
    uint8_t keys_kf = join_key_flags(l_key_vecs, r_key_vecs, n_keys, keys_nullfree);
    if (keys_nullfree) ray_join_nullfree_keys++;

    /* Build chained hash table from right side */
    ray_t* ht_next_hdr = NULL;
    ray_t* ht_heads_hdr = NULL;

    uint64_t ht_cap64 = 256;
    uint64_t target = (uint64_t)right_rows * 2;
    while (ht_cap64 < target) ht_cap64 *= 2;
    if (ht_cap64 > UINT32_MAX) ht_cap64 = (uint64_t)1 << 31;
    uint32_t ht_cap = (uint32_t)ht_cap64;

    uint32_t* ht_next = (uint32_t*)scratch_alloc(&ht_next_hdr,
                            (size_t)right_rows * sizeof(uint32_t));
    _Atomic(uint32_t)* ht_heads = (_Atomic(uint32_t)*)scratch_alloc(&ht_heads_hdr,
                            ht_cap * sizeof(uint32_t));
    if (!ht_next || !ht_heads) {
        if (ht_next_hdr) scratch_free(ht_next_hdr);
        if (ht_heads_hdr) scratch_free(ht_heads_hdr);
        join_keys_drop(key_vecs_hdr, key_slots);
        return ray_error("oom", NULL);
    }
    memset(ht_heads, 0xFF, ht_cap * sizeof(uint32_t));  /* JHT_EMPTY */

    /* Build: insert right rows into HT */
    ray_pool_t* pool = ray_pool_get();
    {
        join_build_ctx_t bctx = {
            .ht_heads   = ht_heads,
            .ht_next    = ht_next,
            .ht_mask    = ht_cap - 1,
            .r_key_vecs = r_key_vecs,
            .n_keys     = n_keys,
            .asp_bits   = NULL,
            .asp_key_max = 0,
            .nullfree   = keys_kf,
        };
        if (pool && right_rows > RAY_PARALLEL_THRESHOLD)
            ray_pool_dispatch(pool, join_build_fn, &bctx, right_rows);
        else
            join_build_fn(&bctx, 0, 0, right_rows);
    }

    if (pool_cancelled(pool)) {
        scratch_free(ht_next_hdr);
        scratch_free(ht_heads_hdr);
        join_keys_drop(key_vecs_hdr, key_slots);
        return ray_error("cancel", NULL);
    }

    /* Probe: scan left rows, collect indices of those with NO match */
    ray_t* out_idx_hdr = NULL;
    int64_t* out_idx = (int64_t*)scratch_alloc(&out_idx_hdr,
                            (size_t)left_rows * sizeof(int64_t));
    if (!out_idx) {
        scratch_free(ht_next_hdr);
        scratch_free(ht_heads_hdr);
        join_keys_drop(key_vecs_hdr, key_slots);
        return ray_error("oom", NULL);
    }

    uint32_t ht_mask = ht_cap - 1;
    int64_t out_count = 0;
    for (int64_t l = 0; l < left_rows; l++) {
        /* Cancellation checkpoint — this probe is fully serial (not pool
         * dispatched), so it needs its own check.  Masked to stay off the
         * per-row hot path; frees the live scratch on a cancel. */
        if ((l & 0xFFFF) == 0 && ray_interrupted()) {
            scratch_free(out_idx_hdr);
            scratch_free(ht_next_hdr);
            scratch_free(ht_heads_hdr);
            join_keys_drop(key_vecs_hdr, key_slots);
            return ray_error("cancel", NULL);
        }
        uint64_t h = hash_row_keys(l_key_vecs, n_keys, l, keys_kf);
        uint32_t slot = (uint32_t)(h & ht_mask);
        bool matched = false;
        for (uint32_t r = ht_heads[slot]; r != JHT_EMPTY; r = ht_next[r]) {
            if (join_keys_eq(l_key_vecs, r_key_vecs, n_keys, l, (int64_t)r, keys_kf)) {
                matched = true;
                break;  /* anti-join: one match is enough to exclude */
            }
        }
        if (!matched) {
            out_idx[out_count++] = l;
        }
    }

    scratch_free(ht_next_hdr);
    scratch_free(ht_heads_hdr);
    join_keys_drop(key_vecs_hdr, key_slots);

    /* Gather: build result table with only left columns.  The column
     * shape (schema) is emitted UNCONDITIONALLY, even when out_count == 0
     * — mirroring exec_join_flat's own convention, where only the actual
     * gather dispatch is gated on a nonzero row count, never the presence
     * of the output columns themselves.  A prior version skipped adding
     * any column at all for a 0-match anti-join, producing a genuinely
     * schema-less (0-column) empty table instead of a properly-shaped
     * 0-row one; that's invisible to a single terminal call (an empty
     * result is an empty result) but corrupts ray_result_merge's
     * positional column matching when per-segment anti-join results are
     * concatenated (the join broadcast-streaming fast-path below) — a
     * 0-column segment result silently truncates every later segment's
     * columns to zero on merge. */
    int64_t left_ncols = ray_table_ncols(left_table);
    ray_t* result = ray_table_new(left_ncols);
    if (!result || RAY_IS_ERR(result)) {
        scratch_free(out_idx_hdr);
        return result;
    }

    for (int64_t c = 0; c < left_ncols; c++) {
        ray_t* col = ray_table_col_idx(left_table, c);
        if (!col) continue;
        if (RAY_IS_ERR(col)) {
            ray_release(result);
            scratch_free(out_idx_hdr);
            return col;
        }
        ray_t* new_col = col->type == RAY_LIST
            ? join_gather_list_col(col, out_idx, out_count)
            : col_vec_new(col, out_count);
        if (!new_col || RAY_IS_ERR(new_col)) {
            ray_t* err = new_col ? new_col : ray_error("oom", NULL);
            ray_release(result);
            scratch_free(out_idx_hdr);
            return err;
        }
        if (col->type != RAY_LIST) new_col->len = out_count;

        if (out_count > 0 && col->type != RAY_LIST) {
            gather_ctx_t gctx = {
                .idx = out_idx, .src_col = col, .dst_col = new_col,
                .esz = col_esz(col), .nullable = false,
            };
            if (pool && out_count > RAY_PARALLEL_THRESHOLD)
                ray_pool_dispatch(pool, gather_fn, &gctx, out_count);
            else
                gather_fn(&gctx, 0, 0, out_count);
        }

        col_propagate_str_pool(new_col, col);
        /* Gather copies sentinel cells verbatim, but the gather worker
         * does not flag HAS_NULLS. Preserve source null metadata to
         * mirror the inner/outer join gather path. */
        if (col->type != RAY_LIST)
            col_propagate_nulls_gather(new_col, col, out_idx, out_count);
        /* SYM output gathers raw cell ids from `col`; resolve over
         * the same dictionary (sym-domain Phase 2). */
        if (new_col->type == RAY_SYM)
            ray_sym_vec_adopt_domain(new_col, col);

        int64_t name_id = ray_table_col_name(left_table, c);
        result = ray_table_add_col(result, name_id, new_col);
        ray_release(new_col);
        if (RAY_IS_ERR(result)) {
            scratch_free(out_idx_hdr);
            return result;
        }
    }

    scratch_free(out_idx_hdr);
    return result;
}

/* Parted-input guard — see join_with_parted_guard above. */
ray_t* exec_antijoin(ray_graph_t* g, ray_op_t* op,
                            ray_t* left_table, ray_t* right_table) {
    return join_with_parted_guard(g, op, left_table, right_table, exec_antijoin_flat);
}

/* ============================================================================
 * semi-mask / anti-mask (#596): the probe's matched flag per left row,
 * written as a BOOL vector over the left side instead of gathered.  Same
 * build, the same #595 prefilter and the same key equality as the inner
 * join, so a left row is true in the semi mask iff the inner join emits it.
 * ============================================================================ */

typedef struct {
    _Atomic(uint32_t)* ht_heads;
    const uint32_t*    ht_next;
    uint32_t           ht_mask;
    ray_t**            l_key_vecs;
    ray_t**            r_key_vecs;
    uint32_t           n_keys;
    const join_pf_col_t* pf;
    uint32_t           n_pf;
    uint8_t               nullfree;
    uint8_t            hit;     /* written for a matched row: 1 semi, 0 anti */
    uint8_t*           out;
} join_mask_ctx_t;

RAY_INLINE uint8_t join_mask_probe(const join_mask_ctx_t* c, int64_t l, uint64_t h) {
    for (uint32_t r = c->ht_heads[(uint32_t)(h & c->ht_mask)]; r != JHT_EMPTY; r = c->ht_next[r])
        if (join_keys_eq(c->l_key_vecs, c->r_key_vecs, c->n_keys, l, (int64_t)r, c->nullfree))
            return c->hit;
    return (uint8_t)!c->hit;
}

RAY_INLINE void join_mask_rows(void* raw, int64_t start, int64_t end,
                               bool prefetch_heads, bool single64) {
    join_mask_ctx_t* c = (join_mask_ctx_t*)raw;
    if (prefetch_heads) {
        /* Row l+8's hash is computed once: prefetched, then kept in an
         * 8-slot ring for its own probe.  The caller takes this path only
         * without a prefilter, so no row is rejected. */
        uint8_t* restrict out = c->out;
        uint64_t ring[8];
        int64_t pre = end - start < 8 ? end : start + 8;
        for (int64_t l = start; l < pre; l++) {
            uint64_t h = hash_row_keys(c->l_key_vecs, c->n_keys, l, c->nullfree);
            ring[l & 7] = h;
            __builtin_prefetch(&c->ht_heads[(uint32_t)(h & c->ht_mask)], 0, 1);
        }
        for (int64_t l = start; l < end; l++) {
            uint64_t h = ring[l & 7];
            if (l + 8 < end) {
                uint64_t nh = hash_row_keys(c->l_key_vecs, c->n_keys, l + 8, c->nullfree);
                ring[l & 7] = nh;
                __builtin_prefetch(&c->ht_heads[(uint32_t)(nh & c->ht_mask)], 0, 1);
            }
            out[l] = join_mask_probe(c, l, h);
        }
        return;
    }
    const join_pf_col_t* pf = c->pf;
    uint32_t n_pf = c->n_pf;
    const int64_t*  d64    = single64 ? (const int64_t*)pf[0].data : NULL;
    const uint64_t* bits64 = single64 ? pf[0].bits : NULL;
    uint64_t base64 = single64 ? (uint64_t)pf[0].base : 0;
    uint64_t span64 = single64 ? pf[0].span : 0;
    uint8_t miss = (uint8_t)!c->hit;
    uint8_t* restrict out = c->out;

    int64_t skipped = 0;
    for (int64_t l = start; l < end; l++) {
        if (JOIN_PF_REJECT(l)) { out[l] = miss; skipped++; continue; }
        out[l] = join_mask_probe(c, l, hash_row_keys(c->l_key_vecs, c->n_keys, l, c->nullfree));
    }
    if (skipped)
        atomic_fetch_add_explicit(&ray_join_prefilter_skips, (uint64_t)skipped,
                                  memory_order_relaxed);
}

static void join_mask_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; join_mask_rows(raw, start, end, true, false);
}
static void join_mask_tiny_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; join_mask_rows(raw, start, end, false, false);
}
static void join_mask_s64_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; join_mask_rows(raw, start, end, false, true);
}

/* #595 step 3: the mask over the index's candidate rows only; every other
 * left row was set to the miss value up front. */
typedef struct { const join_mask_ctx_t* m; const int64_t* cand; } join_mask_cand_ctx_t;
static void join_mask_cand_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    const join_mask_cand_ctx_t* cc = (const join_mask_cand_ctx_t*)raw;
    const join_mask_ctx_t* c = cc->m;
    for (int64_t i = start; i < end; i++) {
        int64_t l = cc->cand[i];
        c->out[l] = join_mask_probe(c, l, hash_row_keys(c->l_key_vecs, c->n_keys, l, c->nullfree));
    }
}

/* BOOL vector over left's rows: true where some right row equals it on
 * every key in key_names[0..n_keys) (anti: the negation).  Keys are column
 * names present in both tables (the caller checks).  Flat tables only:
 * ray_join_mask below flattens a parted side first. */
static ray_t* join_mask_flat(ray_t* left_table, ray_t* right_table,
                             const int64_t* key_names, uint32_t n_keys, bool anti) {
    int64_t left_rows  = ray_table_nrows(left_table);
    int64_t right_rows = ray_table_nrows(right_table);
    if (right_rows > (int64_t)INT32_MAX || left_rows > (int64_t)INT32_MAX)
        return ray_error("nyi", "join mask: a side of more than %lld rows is not supported", (long long)INT32_MAX);

    ray_t* mask = ray_vec_new(RAY_BOOL, left_rows);
    if (!mask || RAY_IS_ERR(mask)) return mask ? mask : ray_error("oom", NULL);
    mask->len = left_rows;
    uint8_t* out = (uint8_t*)ray_data(mask);
    if (right_rows == 0 || left_rows == 0) {
        memset(out, anti, (size_t)left_rows);
        return mask;
    }

    size_t key_slots = n_keys ? n_keys : 1;
    ray_t* key_vecs_hdr = NULL;
    ray_t** key_vecs = (ray_t**)scratch_calloc(&key_vecs_hdr,
                                               key_slots * JOIN_KEYS_ARRAYS * sizeof(ray_t*));
    if (!key_vecs) { ray_release(mask); return ray_error("oom", NULL); }
    ray_t** l_key_vecs = key_vecs;
    ray_t** r_key_vecs = key_vecs + key_slots;
    for (uint32_t k = 0; k < n_keys; k++) {
        ray_t* lc = ray_table_col(left_table, key_names[k]);
        ray_t* rc = ray_table_col(right_table, key_names[k]);
        ray_t* e = (lc && RAY_IS_ERR(lc)) ? lc : (rc && RAY_IS_ERR(rc)) ? rc : NULL;
        if (e || !lc || !rc) {
            join_keys_drop(key_vecs_hdr, key_slots); ray_release(mask);
            return e ? e : ray_error("domain", "mask: key column not found");
        }
        l_key_vecs[k] = lc;
        r_key_vecs[k] = rc;
    }

    ray_t* err = NULL;
    ray_t* ht_next_hdr = NULL;
    ray_t* ht_heads_hdr = NULL;
    join_pf_col_t pf_cols[JOIN_PF_MAX_CAND];
    uint32_t n_pf = 0;
    ray_t* cand_hdr = NULL;
    int64_t* cand = NULL;
    int64_t n_cand = -1;

    if ((err = join_align_sym_keys(key_vecs, key_slots, n_keys, true)) != NULL) goto out;
    bool keys_nullfree = join_keys_nullfree(l_key_vecs, r_key_vecs, n_keys);
    uint8_t keys_kf = join_key_flags(l_key_vecs, r_key_vecs, n_keys, keys_nullfree);
    if (keys_nullfree) ray_join_nullfree_keys++;

    uint64_t ht_cap64 = JHT_MIN_CAP;
    while (ht_cap64 < (uint64_t)right_rows * 2) ht_cap64 *= 2;
    if (ht_cap64 > UINT32_MAX) ht_cap64 = (uint64_t)1 << 31;
    uint32_t ht_cap = (uint32_t)ht_cap64;
    uint32_t* ht_next = (uint32_t*)scratch_alloc(&ht_next_hdr, (size_t)right_rows * sizeof(uint32_t));
    _Atomic(uint32_t)* ht_heads = (_Atomic(uint32_t)*)scratch_alloc(&ht_heads_hdr,
                                                                     ht_cap * sizeof(uint32_t));
    if (!ht_next || !ht_heads) { err = ray_error("oom", NULL); goto out; }
    memset(ht_heads, 0xFF, ht_cap * sizeof(uint32_t));  /* JHT_EMPTY */

    ray_pool_t* pool = ray_pool_get();
    join_build_ctx_t bctx = {
        .ht_heads = ht_heads, .ht_next = ht_next, .ht_mask = ht_cap - 1,
        .r_key_vecs = r_key_vecs, .n_keys = n_keys,
        .asp_bits = NULL, .asp_key_max = 0, .nullfree = keys_kf,
    };
    if (pool && right_rows > RAY_PARALLEL_THRESHOLD)
        ray_pool_dispatch(pool, join_build_fn, &bctx, right_rows);
    else
        join_build_fn(&bctx, 0, 0, right_rows);
    if (pool_cancelled(pool)) { err = ray_error("cancel", NULL); goto out; }

    /* #595 step 3: the index's candidates, when cheaper (as the join) */
    if (right_rows * JOIN_IDX_RISK < left_rows) {
        int32_t ik = join_index_choose(join_keys_orig(key_vecs, key_slots, 0),
                                       join_keys_orig(key_vecs, key_slots, 1),
                                       n_keys, left_rows, JOIN_IDX_RATIO_MASK);
        if (ik >= 0)
            n_cand = join_index_candidates(join_keys_orig(key_vecs, key_slots, 0),
                                           join_keys_orig(key_vecs, key_slots, 1),
                                           (uint32_t)ik, left_rows, JOIN_IDX_RATIO_MASK,
                                           &cand_hdr, &cand);
    }
    /* Same gate as the join's Pass 1.5. */
    if (n_cand < 0 && !ray_join_no_prefilter && left_rows > right_rows * 2) {
        n_pf = join_pf_choose(pf_cols, l_key_vecs, r_key_vecs, n_keys,
                              left_rows, right_rows);
        if (n_pf) ray_join_prefilter_builds++;
    }

    join_mask_ctx_t mctx = {
        .ht_heads = ht_heads, .ht_next = ht_next, .ht_mask = ht_cap - 1,
        .l_key_vecs = l_key_vecs, .r_key_vecs = r_key_vecs, .n_keys = n_keys,
        .pf = pf_cols, .n_pf = n_pf, .nullfree = keys_kf,
        .hit = (uint8_t)!anti, .out = out,
    };
    /* Lookahead hashing pays only when heads outgrow cache and most rows
     * reach the probe; behind a prefilter the survivors are few. */
    if (n_cand >= 0) {
        memset(out, anti, (size_t)left_rows);
        join_mask_cand_ctx_t cctx = { .m = &mctx, .cand = cand };
        /* split as soon as there is work to share: the scan this replaces
         * runs on every worker from its first morsel */
        if (pool && n_cand >= 4096)
            ray_pool_dispatch(pool, join_mask_cand_fn, &cctx, n_cand);
        else
            join_mask_cand_fn(&cctx, 0, 0, n_cand);
    } else {
        ray_pool_fn probe = join_pf_single64(pf_cols, n_pf) ? join_mask_s64_fn
                          : (ht_cap > JHT_MIN_CAP && !n_pf) ? join_mask_fn
                          : join_mask_tiny_fn;
        if (pool && left_rows > RAY_PARALLEL_THRESHOLD)
            ray_pool_dispatch(pool, probe, &mctx, left_rows);
        else
            probe(&mctx, 0, 0, left_rows);
    }
    if (pool_cancelled(pool)) err = ray_error("cancel", NULL);

out:
    for (uint32_t j = 0; j < n_pf; j++) scratch_free(pf_cols[j].bits_hdr);
    if (cand_hdr) scratch_free(cand_hdr);
    if (ht_next_hdr) scratch_free(ht_next_hdr);
    if (ht_heads_hdr) scratch_free(ht_heads_hdr);
    join_keys_drop(key_vecs_hdr, key_slots);
    if (err) { ray_release(mask); return err; }
    return mask;
}

ray_t* ray_join_mask(ray_t* left_table, ray_t* right_table,
                     const int64_t* key_names, uint32_t n_keys, bool anti) {
    bool lp = join_table_has_parted_col(left_table);
    bool rp = join_table_has_parted_col(right_table);
    if (!lp && !rp)
        return join_mask_flat(left_table, right_table, key_names, n_keys, anti);
    /* Parted sides: flatten, as join_with_parted_guard does for a join.  A
     * table whose only special column is MAPCOMMON has no segments, and
     * flattens to NULL: an error, as there. */
    ray_t* lf = NULL;
    ray_t* rf = NULL;
    if (lp) {
        lf = join_flatten_parted(left_table);
        if (!lf || RAY_IS_ERR(lf)) return lf ? lf : ray_error("oom", NULL);
    }
    if (rp) {
        rf = join_flatten_parted(right_table);
        if (!rf || RAY_IS_ERR(rf)) {
            if (lf) ray_release(lf);
            return rf ? rf : ray_error("oom", NULL);
        }
    }
    ray_t* m = join_mask_flat(lf ? lf : left_table, rf ? rf : right_table,
                              key_names, n_keys, anti);
    if (lf) ray_release(lf);
    if (rf) ray_release(rf);
    return m;
}

/* ============================================================================
 * OP_WINDOW_JOIN: ASOF join (sort-merge)
 * For each left row, find the most recent right row where right.time <= left.time,
 * optionally partitioned by equality keys. O(N+M) after sorting.
 * ============================================================================ */

/* True iff `tvals` (a side's time values, already expanded to int64) is
 * non-descending within every part described by keycol's RAY_IDX_PART index.
 * The part index guarantees rows are already grouped into contiguous,
 * ascending key value-blocks; if time is also non-descending inside each
 * block, the natural row order already equals the (key, time) order the
 * merge expects, so that side's sort can be skipped.  Caller must have
 * checked ray_index_kind(keycol)==RAY_IDX_PART, and must separately ensure
 * the time column has no nulls (null-keyed rows must sort last, which the
 * identity order would not do).  Caller must also confirm the index's
 * built_for_len matches the current column length, so the part ranges
 * (starts/lens) are in-bounds for the time array indexed here. */
/* Left-side eq-key reader for the asof sort-merge.  Eq keys are MATCHED
 * across the two tables, and raw SYM ids only order/compare within ONE
 * domain (sym-domain Phase 2): when a SYM eq-key pair spans two domains,
 * re-express the LEFT cell in the RIGHT side's id space (absent symbol →
 * -1: sorts first, matches nothing — right ids are ≥ 0).  Every left-side
 * eq read below goes through this reader, so the left sort, the partition
 * rewind and the merge walk all order by the right side's id space, while
 * right-side reads stay raw (which is also why the per-domain RUNTIME-id
 * LUT doesn't fit here: the target space is the RIGHT domain, not the
 * global table).  `xlut` is the per-key left-position → right-position
 * table built ONCE at setup (NULL for same-domain / non-SYM keys —
 * pre-flip always, byte-identical raw read); `xn` is its entry count.
 * No per-read hash lookups: the old str+find per read degenerated the
 * absent-key rewind into O(L·R) hash probes. */
static inline int64_t asof_eq_lread(ray_t* lc, const int64_t* xlut, int64_t xn,
                                    int64_t row) {
    int64_t v = read_col_i64(ray_data(lc), row, lc->type, lc->attrs);
    if (xlut) v = (v >= 0 && v < xn) ? xlut[v] : -1;
    return v;
}

/* Cross-domain SYM eq key with an EMPTY left vocabulary: nothing can
 * translate, but the reader still needs a non-NULL marker so raw left
 * ids never leak into the right id space. */
static const int64_t g_asof_empty_xlut[1] = { -1 };

static bool asof_time_sorted_within_parts(const ray_t* keycol, const int64_t* tvals) {
    ray_index_t* ix = ray_index_payload(((ray_t*)keycol)->index);
    const int64_t* st = (const int64_t*)ray_data(ix->u.part.starts);
    const int64_t* ln = (const int64_t*)ray_data(ix->u.part.lens);
    for (int64_t p = 0; p < ix->u.part.n_parts; p++) {
        int64_t s = st[p], e = st[p] + ln[p];
        for (int64_t i = s + 1; i < e; i++)
            if (tvals[i] < tvals[i - 1]) return false;
    }
    return true;
}

/* ── Hash-group asof strategy ────────────────────────────────────────────
 * Build the set of DISTINCT LEFT key tuples, collect the right rows of
 * those (and only those) groups in one sequential right pass, then answer
 * each left row with a binary search over its group's (row-ordered)
 * right-row list for the last right time <= left time.  O(L + R + L·log G)
 * with NO sorting of either side and no work on unprobed right keys — the
 * sort-merge below pays O((L+R)·log(L+R)) per query, which for a small
 * probe against a large right table is almost entirely wasted work.
 *
 * Precondition — VERIFIED, not assumed: right time must be non-descending
 * within each key group over its non-null rows.  True whenever the right
 * table is time-sorted (the canonical asof input).  On violation, on OOM,
 * or for >2^31-row sides this returns false with match_orig untouched and
 * the caller runs the sort-merge, which is always correct.
 *
 * Id spaces mirror the merge exactly: right cells are read raw,
 * left cells through asof_eq_lread (cross-domain SYM translated into the
 * right domain), so a hash-probe equality holds iff the merge would place
 * the rows in the same partition.  Tie times match the merge too: the
 * binary search takes the LAST group row with time <= t, which is the
 * merge's final best_ri carry (its sort is stable across equal times). */
/* Comparator context-free sort element for the cursor-merge variant. */
typedef struct { int64_t t; int32_t li; } asof_lslot_t;
static int asof_lslot_cmp(const void* a, const void* b) {
    int64_t x = ((const asof_lslot_t*)a)->t;
    int64_t y = ((const asof_lslot_t*)b)->t;
    return (x > y) - (x < y);
}

typedef struct {
    ray_idx_rows_t rows;
    int64_t start;
    int64_t n;
    uint8_t contig;
} asof_idx_slice_t;

static inline int64_t asof_slice_row(const asof_idx_slice_t* s, int64_t p) {
    return s->contig ? s->start + p : ray_idx_rows_at(s->rows, p);
}

static int asof_part_group(ray_t* col, int64_t key, asof_idx_slice_t* out) {
    out->rows = (ray_idx_rows_t){ NULL, false };
    out->start = 0;
    out->n = 0;
    out->contig = 1;
    if (!col || RAY_IS_ERR(col) || ray_index_kind(col) != RAY_IDX_PART)
        return -1;
    ray_index_t* ix = ray_index_payload(col->index);
    if (!ix || ix->built_for_len != col->len ||
        !ix->u.part.keys || !ix->u.part.starts || !ix->u.part.lens)
        return -1;
    if (col->type != RAY_SYM &&
        col->type != RAY_BOOL && col->type != RAY_U8  &&
        col->type != RAY_I16 && col->type != RAY_I32 &&
        col->type != RAY_I64 && col->type != RAY_DATE &&
        col->type != RAY_TIME && col->type != RAY_TIMESTAMP)
        return -1;

    const int64_t* st = (const int64_t*)ray_data(ix->u.part.starts);
    const int64_t* ln = (const int64_t*)ray_data(ix->u.part.lens);
    const void* kd = ray_data(ix->u.part.keys);
    int64_t n = ix->u.part.n_parts;

    if (col->type == RAY_SYM) {
        if (key < 0) return 0;
        for (int64_t p = 0; p < n; p++) {
            int64_t kv = read_col_i64(kd, p, ix->u.part.keys->type,
                                      ix->u.part.keys->attrs);
            if (kv == key) {
                out->start = st[p];
                out->n = ln[p];
                return 1;
            }
        }
        return 0;
    }

    int64_t lo = 0, hi = n;
    while (lo < hi) {
        int64_t m = lo + (hi - lo) / 2;
        int64_t kv = read_col_i64(kd, m, ix->u.part.keys->type,
                                  ix->u.part.keys->attrs);
        if (kv < key) lo = m + 1;
        else hi = m;
    }
    if (lo >= n) return 0;
    int64_t kv = read_col_i64(kd, lo, ix->u.part.keys->type,
                              ix->u.part.keys->attrs);
    if (kv != key) return 0;
    out->start = st[lo];
    out->n = ln[lo];
    return 1;
}

/* `hold` keeps a hash group's rows copied out of its delta (#595); the
 * caller releases it once done with every slice. */
static int asof_index_group(ray_t* col, int64_t key, asof_idx_slice_t* out, ray_t** hold) {
    out->rows = (ray_idx_rows_t){ NULL, false };
    out->start = 0;
    out->n = 0;
    out->contig = 0;
    if (ray_index_kind(col) == RAY_IDX_HASH) {
        int hit = ray_index_hash_group(col, key, &out->rows, &out->n, hold);
        out->contig = 0;
        return hit;
    }
    if (ray_index_kind(col) == RAY_IDX_PART)
        return asof_part_group(col, key, out);
    return -1;
}

static bool asof_index_ordered_by(ray_t* col, int64_t sym) {
    if (!col || RAY_IS_ERR(col) || sym < 0 || !ray_index_has(col))
        return false;
    ray_index_t* ix = ray_index_payload(col->index);
    if (!ix || ix->built_for_len != col->len)
        return false;
    if (ix->kind == RAY_IDX_HASH)
        return ix->u.hash.order_sym == sym;
    if (ix->kind == RAY_IDX_PART)
        return ix->u.part.order_sym == sym;
    return false;
}

static bool asof_verify_idx_slices(const asof_idx_slice_t* sl, int32_t n_groups,
                                   const int64_t* rt_time) {
    for (int32_t g = 0; g < n_groups; g++) {
        for (int64_t p = 1; p < sl[g].n; p++) {
            int64_t cur = asof_slice_row(&sl[g], p);
            int64_t prv = asof_slice_row(&sl[g], p - 1);
            if (rt_time[cur] < rt_time[prv]) return false;
        }
    }
    return true;
}

/* Per-slice ascending-time verify over a collected probe set (see the
 * single-eq index variant below).  gsl holds the n_groups hash slices.
 * Contiguous slices verify with a sequential scan over rt_time; scattered
 * ones fall back to the gathered walk.  Above the parallel threshold the
 * pairs are chunked across the pool; each chunk covers the adjacent
 * pairs (i-1, i) for i in [max(start,1), end) within its slice, so
 * chunk boundaries re-check the crossing pair and no pair is skipped.
 * Returns false at the first violation (shared bail flag). */
typedef struct { ray_idx_rows_t grows; int64_t lo, hi; } asof_vchunk_t;
typedef struct {
    const asof_vchunk_t* chunks;
    const int64_t* rt_time;
    volatile int* ok;
} asof_vctx_t;

static void asof_verify_fn(void* raw, uint32_t wid, int64_t cstart,
                           int64_t cend) {
    (void)wid;
    asof_vctx_t* c = (asof_vctx_t*)raw;
    const int64_t* restrict t = c->rt_time;
    for (int64_t ci = cstart; ci < cend; ci++) {
        if (!*c->ok) return;
        const asof_vchunk_t* ch = &c->chunks[ci];
        ray_idx_rows_t rows = ch->grows;
        int64_t lo = ch->lo, hi = ch->hi;
        if (lo < 1) lo = 1;
        bool contig = (hi > lo) &&
                      (ray_idx_rows_at(rows, hi - 1) -
                       ray_idx_rows_at(rows, lo - 1) == hi - lo);
        if (contig) {
            /* Branchless block accumulation: `bad += (next < cur)` maps to
             * packed i64 compares (the early-exit form stays scalar), with
             * a per-block bail so a violation still stops the scan early. */
            const int64_t* restrict tv = t + ray_idx_rows_at(rows, lo - 1);
            int64_t n = hi - lo;
            int64_t bad = 0;
            for (int64_t b = 0; b < n; b += 4096) {
                int64_t e = b + 4096 < n ? b + 4096 : n;
                for (int64_t i = b; i < e; i++)
                    bad += (int64_t)(tv[i + 1] < tv[i]);
                if (bad) { *c->ok = 0; return; }
            }
        } else if (rows.narrow) {
            const uint32_t* restrict r = (const uint32_t*)rows.p;
            for (int64_t i = lo; i < hi; i++)
                if (t[r[i]] < t[r[i - 1]]) { *c->ok = 0; return; }
        } else {
            const int64_t* restrict r = (const int64_t*)rows.p;
            for (int64_t i = lo; i < hi; i++)
                if (t[r[i]] < t[r[i - 1]]) { *c->ok = 0; return; }
        }
    }
}

#define ASOF_VERIFY_CHUNK 65536
static bool asof_verify_slices(const asof_idx_slice_t* gsl, int32_t n_groups,
                               const int64_t* rt_time, int64_t total_rows) {
    int64_t n_chunks = 0;
    for (int32_t g = 0; g < n_groups; g++)
        n_chunks += (gsl[g].n + ASOF_VERIFY_CHUNK - 1)
                    / ASOF_VERIFY_CHUNK;
    if (n_chunks <= 0) return true;
    ray_t* ch_hdr = NULL;
    asof_vchunk_t* chunks = (asof_vchunk_t*)scratch_alloc(&ch_hdr,
                                (size_t)n_chunks * sizeof(asof_vchunk_t));
    if (!chunks)   /* OOM — serial gathered walk, no allocation. */
        return asof_verify_idx_slices(gsl, n_groups, rt_time);
    int64_t w = 0;
    for (int32_t g = 0; g < n_groups; g++) {
        ray_idx_rows_t rows = gsl[g].rows;
        int64_t gn = gsl[g].n;
        for (int64_t lo = 0; lo < gn; lo += ASOF_VERIFY_CHUNK) {
            int64_t hi = lo + ASOF_VERIFY_CHUNK;
            if (hi > gn) hi = gn;
            chunks[w].grows = rows;
            chunks[w].lo = lo;
            chunks[w].hi = hi;
            w++;
        }
    }
    volatile int vok = 1;
    asof_vctx_t ctx = { chunks, rt_time, &vok };
    ray_pool_t* pool = ray_pool_get();
    /* dispatch_n: the element count here is TASKS (a few dozen), far
     * below ray_pool_dispatch's element grain — the plain dispatch would
     * collapse them into one serial task. */
    if (pool && n_chunks > 1 && total_rows >= RAY_PARALLEL_THRESHOLD) {
        uint32_t nt = (n_chunks > 4096) ? 4096u : (uint32_t)n_chunks;
        /* fn receives a task-index range; map [ti_start, ti_end) over
         * chunks directly — dispatch_n hands out [i, i+1) per task. */
        (void)nt;
        ray_pool_dispatch_n(pool, asof_verify_fn, &ctx, (uint32_t)n_chunks);
    } else
        asof_verify_fn(&ctx, 0, 0, n_chunks);
    scratch_free(ch_hdr);
    return vok != 0;
}

typedef struct {
    const asof_idx_slice_t* slices;
    const int32_t* left_gid;
    const int64_t* lt_time;
    const int64_t* rt_time;
    int64_t* match_orig;
} asof_idx_match_ctx_t;

static void asof_idx_match_fn(void* raw, uint32_t wid,
                              int64_t start, int64_t end) {
    (void)wid;
    asof_idx_match_ctx_t* c = (asof_idx_match_ctx_t*)raw;
    const int32_t* restrict lg = c->left_gid;
    const int64_t* restrict lt = c->lt_time;
    const int64_t* restrict rt = c->rt_time;
    int64_t* restrict mo = c->match_orig;
    const asof_idx_slice_t* slices = c->slices;

    for (int64_t li = start; li < end; li++) {
        int32_t g = lg[li];
        if (g < 0) {
            mo[li] = -1;
            continue;
        }
        const asof_idx_slice_t* s = &slices[g];
        int64_t lo = 0, hi = s->n, best = -1;
        int64_t t = lt[li];
        while (lo < hi) {
            int64_t mid = lo + (hi - lo) / 2;
            int64_t rr = asof_slice_row(s, mid);
            if (rt[rr] <= t) { best = mid; lo = mid + 1; }
            else             { hi = mid; }
        }
        mo[li] = (best >= 0) ? asof_slice_row(s, best) : -1;
    }
}

/* The two index variants of asof_hash_group_match (single key and
 * multi-key) admit only a right side whose FIRST eq key carries a grouped
 * HASH or PART index.  Shared with the caller so it pays the exact text
 * null proof (rt_no_nulls) only when one of those variants can use it. */
static bool asof_rt_eq_indexed(uint32_t n_eq, ray_t* const* rt_eq) {
    if (n_eq == 0) return false;
    ray_idx_kind_t kind = ray_index_kind(rt_eq[0]);
    return kind == RAY_IDX_HASH || kind == RAY_IDX_PART;
}

static bool asof_hash_group_match(uint32_t n_eq,
                                  ray_t* const* lt_eq, ray_t* const* rt_eq,
                                  const int64_t* const* eq_xlut,
                                  const int64_t* eq_xn,
                                  const int64_t* lt_time,
                                  const int64_t* rt_time,
                                  const uint8_t* lt_null,
                                  const uint8_t* rt_null,
                                  int64_t left_n, int64_t right_n,
                                  bool rt_time_sorted, bool rt_no_nulls,
                                  int64_t rt_time_sym,
                                  int64_t* match_orig) {
    if (left_n <= 0) return true;
    if (right_n >= INT32_MAX - 1 || left_n >= INT32_MAX - 1) return false;
    if (right_n == 0) {
        for (int64_t i = 0; i < left_n; i++) match_orig[i] = -1;
        return true;
    }

    /* Groups are the DISTINCT LEFT key tuples — right rows whose keys no
     * left row probes are never touched beyond one read+miss, so a small
     * probe against a huge right table costs one sequential right pass,
     * not a full grouping of it.  Key values are stored translated
     * (asof_eq_lread), i.e. in the right side's id space; right rows probe
     * with raw reads — equality holds iff the merge would pair the rows. */
    uint64_t cap = 16;
    while (cap < (uint64_t)left_n * 2u) cap <<= 1;
    uint64_t mask = cap - 1;

    ray_t *tab_hdr = NULL, *keys_hdr = NULL, *gid_hdr = NULL,
          *cnt_hdr = NULL, *off_hdr = NULL, *rows_hdr = NULL,
          *lgid_hdr = NULL, *rowkey_hdr = NULL;
    int32_t* tab      = NULL;   /* slot -> group id + 1 (0 = empty) */
    int64_t* gkeys    = NULL;   /* n_groups × n_eq translated key values */
    int32_t* left_gid = NULL;   /* per left row: its group id (or -1) */
    int32_t* row_gid  = NULL;   /* per right row: matched group id (or -1) */
    int32_t* cnt      = NULL;
    int32_t* off      = NULL;
    int32_t* rows     = NULL;
    /* Single per-row eq-key scratch buffer, reused sequentially by Pass 1
     * below, the Pass 2 hash-scan fallback, and the ASOF_RESOLVE_GID macro's
     * OA-probe branch — none of those three loops is ever live at the same
     * time as another, so one buffer covers all of them.  For the common
     * bounded case (n_eq <= 16) stage into a STACK array (matches the
     * pre-cut-3 per-loop `int64_t lv[256]`/`rv[256]`/`_rv[256]` provenance a
     * unified heap carve gave up); wide keys (>16, unbounded — no fixed
     * ceiling) fall back to the exact-sized heap carve.  The pointer is chosen
     * ONCE here (no per-row branch). */
    int64_t  rowkey_stk[16];
    int64_t* rowkey_heap = NULL;

    left_gid = (int32_t*)scratch_alloc(&lgid_hdr, (size_t)left_n * 4);
    row_gid  = (int32_t*)scratch_alloc(&gid_hdr, (size_t)right_n * 4);
    if (n_eq > 0) {
        tab   = (int32_t*)scratch_alloc(&tab_hdr, (size_t)cap * 4);
        gkeys = (int64_t*)scratch_alloc(&keys_hdr,
                                        (size_t)left_n * n_eq * 8);
        if (n_eq > 16)
            rowkey_heap = (int64_t*)scratch_alloc(&rowkey_hdr, (size_t)n_eq * 8);
        if (tab) memset(tab, 0, (size_t)cap * 4);
    }
    int64_t* rowkey = (n_eq <= 16) ? rowkey_stk : rowkey_heap;
    bool ok = left_gid && row_gid &&
              (n_eq == 0 || (tab && gkeys && (n_eq <= 16 || rowkey_heap)));

    /* Pass 1 — distinct left keys.  n_groups <= left_n. */
    int32_t n_groups = 0;
    if (ok && n_eq == 0) {
        for (int64_t li = 0; li < left_n; li++)
            left_gid[li] = lt_null[li] ? -1 : 0;
        n_groups = 1;
    } else if (ok) {
        for (int64_t li = 0; li < left_n; li++) {
            if (lt_null[li]) { left_gid[li] = -1; continue; }
            /* rowkey: carved once above this loop, sized n_eq — see the
             * declaration comment. */
            uint64_t h = 0;
            for (uint32_t k = 0; k < n_eq; k++) {
                rowkey[k] = asof_eq_lread(lt_eq[k], eq_xlut[k], eq_xn[k], li);
                uint64_t kh = ray_hash_i64(rowkey[k]);
                h = (k == 0) ? kh : ray_hash_combine(h, kh);
            }
            uint64_t slot = h & mask;
            for (;;) {
                int32_t gp1 = tab[slot];
                if (gp1 == 0) {
                    tab[slot] = n_groups + 1;
                    for (uint32_t k = 0; k < n_eq; k++)
                        gkeys[(int64_t)n_groups * n_eq + k] = rowkey[k];
                    left_gid[li] = n_groups;
                    n_groups++;
                    break;
                }
                const int64_t* gk = gkeys + (int64_t)(gp1 - 1) * n_eq;
                int eq = 1;
                for (uint32_t k = 0; k < n_eq; k++)
                    if (gk[k] != rowkey[k]) { eq = 0; break; }
                if (eq) { left_gid[li] = gp1 - 1; break; }
                slot = (slot + 1) & mask;
            }
        }
    }

    /* Declared before the index variant's `goto done` so the shared frees
     * see initialized handles on every route. */
    ray_t *lut_hdr = NULL, *gnx_hdr = NULL;
    int32_t* sym_lut  = NULL;
    int32_t* gid_next = NULL;
    int64_t  lut_d    = 0;

    /* The caller's signal is the verified `sorted` attr, but the canonical
     * asof right side is time-sorted whether or not anyone stamped the
     * attr (xasc does not) — check directly, bailing at the first
     * violation, so the sequential scan is only paid when it's true and
     * the cursor merge it enables repays it many times over. */
    if (ok && !rt_time_sorted && right_n > 1) {
        rt_time_sorted = true;
        for (int64_t i = 1; i < right_n; i++)
            if (rt_time[i] < rt_time[i - 1]) { rt_time_sorted = false; break; }
    }

    /* Index variant — single eq key carrying a fresh grouped index,
     * no null-marked right rows: every group is answered straight from its
     * index slice (ascending row ids).  Ascending TIME along the slice is
     * either implied by globally sorted right time, or verified per probed
     * slice with a bail-early scan — on a (sym,time)-sorted (parted)
     * layout the slice is one contiguous range, so the verify reads
     * sequential memory and costs a fraction of the binary searches it
     * unlocks.  No pass over the right table is needed: cost is
     * per-probed-key, not per-row. */
    if (ok && n_eq == 1 && rt_no_nulls && asof_rt_eq_indexed(n_eq, rt_eq)) {
        ray_idx_consults[IDX_SITE_ASOF]++;
        bool served = true;
        ray_t* gsl_hdr = NULL;
        ray_t* gsl_hold = NULL;
        asof_idx_slice_t* gsl = (asof_idx_slice_t*)scratch_alloc(&gsl_hdr,
                           (size_t)(n_groups > 0 ? n_groups : 1) *
                           sizeof(asof_idx_slice_t));
        if (gsl) {
            /* Resolve every probed group's slice first; the per-slice
             * time-order verify runs over the collected set afterwards
             * so it can go wide.  When a query probes large groups, the
             * verify must run at memory speed: contiguous slices are
             * checked with a sequential compare instead of a gathered
             * one, and the whole probe set is chunked across the pool
             * with a shared bail flag. */
            int64_t verify_rows = 0;
            bool idx_ordered = asof_index_ordered_by(rt_eq[0], rt_time_sym);
            /* counts the route decision, not a served use (the variant may still bail) */
            if (idx_ordered) ray_idx_consults[IDX_SITE_ASOF_ORDERED]++;
            for (int32_t g = 0; g < n_groups && served; g++) {
                int hit = asof_index_group(rt_eq[0], gkeys[g], &gsl[g], &gsl_hold);
                if (hit < 0) { served = false; break; }  /* ineligible */
                verify_rows += gsl[g].n;
            }
            if (served && !rt_time_sorted && !idx_ordered && verify_rows > 0) {
                if (ray_index_kind(rt_eq[0]) == RAY_IDX_HASH) {
                    served = asof_verify_slices(gsl, n_groups, rt_time,
                                                verify_rows);
                } else {
                    served = asof_verify_idx_slices(gsl, n_groups, rt_time);
                }
            }
            if (served) {
                ray_idx_hits[IDX_SITE_ASOF]++;
                ray_idx_note_use(rt_eq[0]);
                asof_idx_match_ctx_t mctx = {
                    .slices = gsl, .left_gid = left_gid,
                    .lt_time = lt_time, .rt_time = rt_time,
                    .match_orig = match_orig,
                };
                ray_pool_t* pool = ray_pool_get();
                if (pool && left_n >= RAY_PARALLEL_THRESHOLD &&
                    ray_pool_total_workers(pool) > 1)
                    ray_pool_dispatch(pool, asof_idx_match_fn, &mctx, left_n);
                else
                    asof_idx_match_fn(&mctx, 0, 0, left_n);
                scratch_free(gsl_hdr);
                if (gsl_hold) ray_release(gsl_hold);
                goto done;
            }
        }
        scratch_free(gsl_hdr);
        if (gsl_hold) ray_release(gsl_hold);
        /* ineligible / OOM — fall through to the scan variants */
    }

    /* Multi-key index variant — n_eq >= 2 with a fresh CSR index on the
     * FIRST key (same sorted/no-null preconditions): walk only the probed
     * first keys' slices, resolving each slice row to its full
     * (k0,k1,...) group by comparing the remaining keys inline, and drive
     * the same per-group cursor merge the full-pass variant uses (a slice
     * is ascending row ids, hence ascending times — every group under one
     * first key is a subsequence of that one ordered walk).  Cost is
     * proportional to the PROBED slices; when those cover most of the
     * table anyway, the sequential full pass is cheaper per row, so bail
     * upfront on the (known!) slice-length sum. */
    if (ok && n_eq >= 2 && rt_no_nulls && n_groups > 0 &&
        asof_rt_eq_indexed(n_eq, rt_eq)) {
        ray_idx_consults[IDX_SITE_ASOF]++;
        bool served = true;

        /* Distinct FIRST keys among the groups: fk_of[g] = distinct-fk
         * ordinal, chained via fkg_next[g] so one slice walk serves every
         * group sharing its first key.  Dedup through a small OA table. */
        uint64_t fcap = 16;
        while (fcap < (uint64_t)n_groups * 2u) fcap <<= 1;
        uint64_t fmask = fcap - 1;
        ray_t *ftab_hdr = NULL, *fhead_hdr = NULL, *fnext_hdr = NULL,
              *fgid_hdr = NULL, *fsl_hdr = NULL, *fsl_hold = NULL;
        ray_t *lcnt_hdr = NULL, *ls_hdr = NULL, *cur_hdr = NULL,
              *prev_hdr = NULL;
        int32_t* ftab    = (int32_t*)scratch_alloc(&ftab_hdr, fcap * 4);
        int32_t* fk_head = (int32_t*)scratch_alloc(&fhead_hdr,
                                                   (size_t)n_groups * 4);
        int32_t* fkg_next = (int32_t*)scratch_alloc(&fnext_hdr,
                                                    (size_t)n_groups * 4);
        int32_t* gid_fid = (int32_t*)scratch_alloc(&fgid_hdr,
                                                   (size_t)n_groups * 4);
        asof_idx_slice_t* fsl = (asof_idx_slice_t*)scratch_alloc(&fsl_hdr,
                                               (size_t)n_groups *
                                               sizeof(asof_idx_slice_t));
        int32_t* lcnt = (int32_t*)scratch_alloc(&lcnt_hdr,
                                                ((size_t)n_groups + 1) * 4);
        int32_t* cur  = (int32_t*)scratch_alloc(&cur_hdr,
                                                ((size_t)n_groups + 1) * 4);
        int32_t* prev = (int32_t*)scratch_alloc(&prev_hdr,
                                                ((size_t)n_groups + 1) * 4);
        asof_lslot_t* ls = (asof_lslot_t*)scratch_alloc(&ls_hdr,
                              (size_t)left_n * sizeof(asof_lslot_t));
        int32_t n_fk = 0;
        if (ftab && fk_head && fkg_next && gid_fid && fsl &&
            lcnt && cur && prev && ls) {
            memset(ftab, 0, fcap * 4);
            for (int32_t g = 0; g < n_groups; g++) {
                int64_t k0 = gkeys[(int64_t)g * n_eq];
                uint64_t slot = (uint64_t)ray_hash_i64(k0) & fmask;
                int32_t fid = -1;
                for (;;) {
                    int32_t fp1 = ftab[slot];
                    if (fp1 == 0) {
                        ftab[slot] = n_fk + 1;
                        fk_head[n_fk] = -1;
                        fid = n_fk++;
                        break;
                    }
                    int32_t rep = fk_head[fp1 - 1];
                    /* compare against any chained group's first key */
                    if (rep >= 0 &&
                        gkeys[(int64_t)rep * n_eq] == k0) { fid = fp1 - 1; break; }
                    if (rep < 0) {
                        /* empty chain can't happen after first insert below,
                         * but stay defensive: treat as fresh slot walk */
                    }
                    slot = (slot + 1) & fmask;
                }
                fkg_next[g] = fk_head[fid];
                gid_fid[g] = fid;
                fk_head[fid] = g;
            }

            /* Probe each distinct first key once; sum the slice lengths
             * for the density bail. */
            int64_t total_slice = 0;
            bool idx_ordered = asof_index_ordered_by(rt_eq[0], rt_time_sym);
            /* counts the route decision, not a served use (the variant may still bail) */
            if (idx_ordered) ray_idx_consults[IDX_SITE_ASOF_ORDERED]++;
            for (int32_t f = 0; f < n_fk && served; f++) {
                int32_t rep = fk_head[f];
                int hit = asof_index_group(rt_eq[0],
                                           gkeys[(int64_t)rep * n_eq],
                                           &fsl[f], &fsl_hold);
                if (hit < 0) { served = false; break; }   /* ineligible */
                /* The cursor merge needs ascending time along the walk;
                 * globally sorted right time implies it, otherwise verify
                 * this slice (sequential reads on a parted layout). */
                if (!rt_time_sorted && !idx_ordered)
                    for (int64_t p = 1; p < fsl[f].n; p++) {
                        int64_t cur = asof_slice_row(&fsl[f], p);
                        int64_t prv = asof_slice_row(&fsl[f], p - 1);
                        if (rt_time[cur] < rt_time[prv]) {
                            served = false;
                            break;
                        }
                    }
                if (!served) break;
                total_slice += fsl[f].n;
            }
            if (served && idx_ordered) {
                bool sparse = true;
                int64_t steps = 0;
                int64_t budget = total_slice > 0 ? total_slice : 1;
                for (int64_t li = 0; li < left_n && sparse; li++) {
                    int32_t gid = left_gid[li];
                    if (gid < 0) { match_orig[li] = -1; continue; }
                    const asof_idx_slice_t* s = &fsl[gid_fid[gid]];
                    int64_t t = lt_time[li];
                    int64_t lo = 0, hi = s->n, best = -1;
                    while (lo < hi) {
                        int64_t mid = lo + (hi - lo) / 2;
                        int64_t rr = asof_slice_row(s, mid);
                        if (rt_time[rr] <= t) { best = mid; lo = mid + 1; }
                        else                  { hi = mid; }
                    }
                    int64_t found = -1;
                    for (int64_t p = best; p >= 0; p--) {
                        if (++steps > budget) { sparse = false; break; }
                        int64_t i = asof_slice_row(s, p);
                        const int64_t* gk = gkeys + (int64_t)gid * n_eq;
                        int eq = 1;
                        for (uint32_t k = 1; k < n_eq; k++) {
                            int64_t rv = read_col_i64(ray_data(rt_eq[k]), i,
                                                      rt_eq[k]->type,
                                                      rt_eq[k]->attrs);
                            if (gk[k] != rv) { eq = 0; break; }
                        }
                        if (eq) { found = i; break; }
                    }
                    if (sparse) match_orig[li] = found;
                }
                if (sparse) {
                    ray_idx_hits[IDX_SITE_ASOF]++;
                    ray_idx_note_use(rt_eq[0]);
                    scratch_free(ftab_hdr);  scratch_free(fhead_hdr);
                    scratch_free(fnext_hdr); scratch_free(fgid_hdr);
                    scratch_free(fsl_hdr);
                    if (fsl_hold) ray_release(fsl_hold);
                    scratch_free(lcnt_hdr);  scratch_free(cur_hdr);
                    scratch_free(prev_hdr);  scratch_free(ls_hdr);
                    goto done;
                }
            }

            /* Density bail: the sequential full pass reads every row once
             * with better locality than slice-driven scattered reads. */
            if (served && total_slice > right_n / 2) served = false;

            if (served) {
                ray_idx_hits[IDX_SITE_ASOF]++;
                ray_idx_note_use(rt_eq[0]);
                /* Left cursor structures — identical to the full-pass
                 * cursor merge. */
                memset(lcnt, 0, ((size_t)n_groups + 1) * 4);
                for (int64_t li = 0; li < left_n; li++) {
                    if (left_gid[li] >= 0) lcnt[left_gid[li]]++;
                    else match_orig[li] = -1;
                }
                int32_t acc = 0;
                for (int32_t g = 0; g < n_groups; g++) {
                    int32_t c = lcnt[g];
                    lcnt[g] = acc;
                    cur[g] = acc;
                    acc += c;
                }
                lcnt[n_groups] = acc;
                for (int64_t li = 0; li < left_n; li++) {
                    int32_t g = left_gid[li];
                    if (g < 0) continue;
                    ls[cur[g]].t  = lt_time[li];
                    ls[cur[g]].li = (int32_t)li;
                    cur[g]++;
                }
                for (int32_t g = 0; g < n_groups; g++) {
                    int32_t sz = lcnt[g + 1] - lcnt[g];
                    if (sz > 1)
                        qsort(ls + lcnt[g], (size_t)sz,
                              sizeof(asof_lslot_t), asof_lslot_cmp);
                    cur[g]  = lcnt[g];
                    prev[g] = -1;
                }

                /* One ordered walk per probed first key; resolve each
                 * slice row to its full group by the remaining keys. */
                for (int32_t f = 0; f < n_fk; f++) {
                    const asof_idx_slice_t* s = &fsl[f];
                    int64_t gn = s->n;
                    int32_t head = fk_head[f];
                    for (int64_t p = 0; p < gn; p++) {
                        int64_t i = asof_slice_row(s, p);
                        int32_t gid = head;
                        while (gid >= 0) {
                            const int64_t* gk =
                                gkeys + (int64_t)gid * n_eq;
                            int eq = 1;
                            for (uint32_t k = 1; k < n_eq; k++) {
                                int64_t rv = read_col_i64(
                                    ray_data(rt_eq[k]), i,
                                    rt_eq[k]->type, rt_eq[k]->attrs);
                                if (gk[k] != rv) { eq = 0; break; }
                            }
                            if (eq) break;
                            gid = fkg_next[gid];
                        }
                        if (gid < 0) continue;
                        int64_t rt = rt_time[i];
                        while (cur[gid] < lcnt[gid + 1] &&
                               ls[cur[gid]].t < rt) {
                            match_orig[ls[cur[gid]].li] = prev[gid];
                            cur[gid]++;
                        }
                        prev[gid] = (int32_t)i;
                    }
                }
                for (int32_t g = 0; g < n_groups; g++)
                    while (cur[g] < lcnt[g + 1])
                        match_orig[ls[cur[g]++].li] = prev[g];

                scratch_free(ftab_hdr);  scratch_free(fhead_hdr);
                scratch_free(fnext_hdr); scratch_free(fgid_hdr);
                scratch_free(fsl_hdr);
                if (fsl_hold) ray_release(fsl_hold);
                scratch_free(lcnt_hdr);  scratch_free(cur_hdr);
                scratch_free(prev_hdr);  scratch_free(ls_hdr);
                goto done;
            }
        }
        scratch_free(ftab_hdr);  scratch_free(fhead_hdr);
        scratch_free(fnext_hdr); scratch_free(fgid_hdr);
        scratch_free(fsl_hdr);
        if (fsl_hold) ray_release(fsl_hold);
        scratch_free(lcnt_hdr);  scratch_free(cur_hdr);
        scratch_free(prev_hdr);  scratch_free(ls_hdr);
        /* ineligible / dense / OOM — fall through to the scan variants */
    }

    if (ok) {
        cnt = (int32_t*)scratch_alloc(&cnt_hdr, ((size_t)n_groups + 1) * 4);
        off = (int32_t*)scratch_alloc(&off_hdr, ((size_t)n_groups + 1) * 4);
        ok = cnt && off;
        if (ok) memset(cnt, 0, ((size_t)n_groups + 1) * 4);
    }

    /* First-key SYM direct index: gid by domain position, chained across
     * groups that share the first key.  Replaces the per-row hash+probe in
     * the right pass with one array load — the pass is a sequential scan
     * of the key column, so this is what its speed is made of. */
    if (ok && n_eq >= 1 && rt_eq[0]->type == RAY_SYM) {
        int64_t d = ray_sym_domain_count(ray_sym_vec_domain(rt_eq[0]));
        if (d > 0 && d <= (int64_t)1 << 22) {
            sym_lut  = (int32_t*)scratch_alloc(&lut_hdr, (size_t)d * 4);
            gid_next = (int32_t*)scratch_alloc(&gnx_hdr,
                           (size_t)(n_groups > 0 ? n_groups : 1) * 4);
            if (sym_lut && gid_next) {
                lut_d = d;
                memset(sym_lut, 0xFF, (size_t)d * 4);   /* all -1 */
                for (int32_t gid = 0; gid < n_groups; gid++) {
                    int64_t k0 = gkeys[(int64_t)gid * n_eq];
                    gid_next[gid] = -1;
                    /* -1 = absent cross-domain translation: matches nothing */
                    if (k0 < 0 || k0 >= d) continue;
                    gid_next[gid] = sym_lut[k0];
                    sym_lut[k0] = gid;
                }
            } else {
                scratch_free(lut_hdr);  lut_hdr = NULL;  sym_lut = NULL;
                scratch_free(gnx_hdr);  gnx_hdr = NULL;  gid_next = NULL;
            }
        }
    }

    /* Right-row group resolution, shared by both variants below: direct
     * LUT for a SYM first key, open-addressing probe otherwise. */
    #define ASOF_RESOLVE_GID(i, gid_out) do {                                  \
        int32_t _g = -1;                                                       \
        if (n_eq == 0) {                                                       \
            _g = 0;                                                            \
        } else if (sym_lut) {                                                  \
            int64_t _c0 = ray_read_sym(r0_base, (i), RAY_SYM, r0_attrs);       \
            _g = (_c0 >= 0 && _c0 < lut_d) ? sym_lut[_c0] : -1;                \
            while (_g >= 0) {                                                  \
                const int64_t* _gk = gkeys + (int64_t)_g * n_eq;               \
                int _eq = 1;                                                   \
                for (uint32_t _k = 1; _k < n_eq; _k++) {                        \
                    int64_t _rv = read_col_i64(ray_data(rt_eq[_k]), (i),       \
                                               rt_eq[_k]->type,                \
                                               rt_eq[_k]->attrs);              \
                    if (_gk[_k] != _rv) { _eq = 0; break; }                    \
                }                                                              \
                if (_eq) break;                                                \
                _g = gid_next[_g];                                             \
            }                                                                  \
        } else {                                                               \
            /* rowkey: the same per-row scratch buffer Pass 1 uses above,     \
             * carved once at function entry, sized n_eq — no per-row alloc. \
             */                                                                \
            uint64_t _h = 0;                                                   \
            for (uint32_t _k = 0; _k < n_eq; _k++) {                            \
                rowkey[_k] = read_col_i64(ray_data(rt_eq[_k]), (i),            \
                                       rt_eq[_k]->type, rt_eq[_k]->attrs);     \
                uint64_t _kh = ray_hash_i64(rowkey[_k]);                       \
                _h = (_k == 0) ? _kh : ray_hash_combine(_h, _kh);              \
            }                                                                  \
            uint64_t _slot = _h & mask;                                        \
            for (;;) {                                                         \
                int32_t _gp1 = tab[_slot];                                     \
                if (_gp1 == 0) break;                                          \
                const int64_t* _gk = gkeys + (int64_t)(_gp1 - 1) * n_eq;       \
                int _eq = 1;                                                   \
                for (uint32_t _k = 0; _k < n_eq; _k++)                          \
                    if (_gk[_k] != rowkey[_k]) { _eq = 0; break; }             \
                if (_eq) { _g = _gp1 - 1; break; }                             \
                _slot = (_slot + 1) & mask;                                    \
            }                                                                  \
        }                                                                      \
        (gid_out) = _g;                                                        \
    } while (0)

    /* Hoisted first-key access for ASOF_RESOLVE_GID (loop-invariant). */
    const uint8_t* r0_base  = (n_eq > 0) ? (const uint8_t*)ray_data(rt_eq[0]) : NULL;
    uint8_t        r0_attrs = (n_eq > 0) ? rt_eq[0]->attrs : 0;
    (void)r0_base; (void)r0_attrs;

    /* Cursor-merge variant — right time GLOBALLY sorted (verified attr):
     * sort the left rows of each group by time, then a single right pass
     * advances per-group cursors, assigning each left row the previous
     * right row of its group once right time passes it.  No row-list
     * collection, no per-group monotone sweep, no binary searches. */
    if (ok && rt_time_sorted) {
        ray_t *lcnt_hdr = NULL, *ls_hdr = NULL, *cur_hdr = NULL,
              *prev_hdr = NULL;
        int32_t* lcnt = (int32_t*)scratch_alloc(&lcnt_hdr,
                                                ((size_t)n_groups + 1) * 4);
        int32_t* cur  = (int32_t*)scratch_alloc(&cur_hdr,
                                                ((size_t)n_groups + 1) * 4);
        int32_t* prev = (int32_t*)scratch_alloc(&prev_hdr,
                                                ((size_t)n_groups + 1) * 4);
        asof_lslot_t* ls = (asof_lslot_t*)scratch_alloc(&ls_hdr,
                              (size_t)left_n * sizeof(asof_lslot_t));
        if (lcnt && cur && prev && ls) {
            memset(lcnt, 0, ((size_t)n_groups + 1) * 4);
            for (int64_t li = 0; li < left_n; li++) {
                if (left_gid[li] >= 0) lcnt[left_gid[li]]++;
                else match_orig[li] = -1;
            }
            /* loff lives in lcnt after the prefix pass; cur[] is the fill
             * cursor and then the merge cursor. */
            int32_t acc = 0;
            for (int32_t g = 0; g < n_groups; g++) {
                int32_t c = lcnt[g];
                lcnt[g] = acc;
                cur[g] = acc;
                acc += c;
            }
            lcnt[n_groups] = acc;
            for (int64_t li = 0; li < left_n; li++) {
                int32_t g = left_gid[li];
                if (g < 0) continue;
                ls[cur[g]].t  = lt_time[li];
                ls[cur[g]].li = (int32_t)li;
                cur[g]++;
            }
            for (int32_t g = 0; g < n_groups; g++) {
                int32_t sz = lcnt[g + 1] - lcnt[g];
                if (sz > 1)
                    qsort(ls + lcnt[g], (size_t)sz, sizeof(asof_lslot_t),
                          asof_lslot_cmp);
                cur[g]  = lcnt[g];
                prev[g] = -1;
            }

            for (int64_t i = 0; i < right_n; i++) {
                if (rt_null[i]) continue;
                int32_t gid;
                ASOF_RESOLVE_GID(i, gid);
                if (gid < 0) continue;
                int64_t rt = rt_time[i];
                while (cur[gid] < lcnt[gid + 1] && ls[cur[gid]].t < rt) {
                    match_orig[ls[cur[gid]].li] = prev[gid];
                    cur[gid]++;
                }
                prev[gid] = (int32_t)i;
            }
            for (int32_t g = 0; g < n_groups; g++)
                while (cur[g] < lcnt[g + 1])
                    match_orig[ls[cur[g]++].li] = prev[g];

            scratch_free(lcnt_hdr);
            scratch_free(cur_hdr);
            scratch_free(prev_hdr);
            scratch_free(ls_hdr);
            goto done;
        }
        /* scratch OOM — fall through to the collect variant */
        scratch_free(lcnt_hdr);
        scratch_free(cur_hdr);
        scratch_free(prev_hdr);
        scratch_free(ls_hdr);
    }

    /* Pass 2 — one sequential right pass: rows whose key tuple matches a
     * probed group are counted; everything else is a miss.  n_eq==0
     * admits every non-null row into the single group. */
    int64_t n_matched = 0;
    if (ok && n_eq == 0) {
        for (int64_t i = 0; i < right_n; i++) {
            if (rt_null[i]) { row_gid[i] = -1; continue; }
            row_gid[i] = 0;
            cnt[0]++; n_matched++;
        }
    } else if (ok && sym_lut) {
        const uint8_t* base0  = (const uint8_t*)ray_data(rt_eq[0]);
        uint8_t        attrs0 = rt_eq[0]->attrs;
        for (int64_t i = 0; i < right_n; i++) {
            if (rt_null[i]) { row_gid[i] = -1; continue; }
            int64_t c0 = ray_read_sym(base0, i, RAY_SYM, attrs0);
            int32_t gid = (c0 >= 0 && c0 < lut_d) ? sym_lut[c0] : -1;
            /* Chain across groups sharing the first key; compare the rest. */
            while (gid >= 0) {
                const int64_t* gk = gkeys + (int64_t)gid * n_eq;
                int eq = 1;
                for (uint32_t k = 1; k < n_eq; k++) {
                    int64_t rv = read_col_i64(ray_data(rt_eq[k]), i,
                                              rt_eq[k]->type, rt_eq[k]->attrs);
                    if (gk[k] != rv) { eq = 0; break; }
                }
                if (eq) break;
                gid = gid_next[gid];
            }
            row_gid[i] = gid;
            if (gid >= 0) { cnt[gid]++; n_matched++; }
        }
    } else if (ok) {
        /* rowkey: same carve as Pass 1 (function-entry, sized n_eq) — Pass 1
         * over left rows has already finished by the time this right-row
         * pass runs, so reusing it here adds no aliasing. */
        for (int64_t i = 0; i < right_n; i++) {
            if (rt_null[i]) { row_gid[i] = -1; continue; }
            int32_t gid = -1;
            uint64_t h = 0;
            for (uint32_t k = 0; k < n_eq; k++) {
                rowkey[k] = read_col_i64(ray_data(rt_eq[k]), i,
                                     rt_eq[k]->type, rt_eq[k]->attrs);
                uint64_t kh = ray_hash_i64(rowkey[k]);
                h = (k == 0) ? kh : ray_hash_combine(h, kh);
            }
            uint64_t slot = h & mask;
            for (;;) {
                int32_t gp1 = tab[slot];
                if (gp1 == 0) break;   /* key not probed by any left row */
                const int64_t* gk = gkeys + (int64_t)(gp1 - 1) * n_eq;
                int eq = 1;
                for (uint32_t k = 0; k < n_eq; k++)
                    if (gk[k] != rowkey[k]) { eq = 0; break; }
                if (eq) { gid = gp1 - 1; break; }
                slot = (slot + 1) & mask;
            }
            row_gid[i] = gid;
            if (gid >= 0) { cnt[gid]++; n_matched++; }
        }
    }

    if (ok) {
        rows = (int32_t*)scratch_alloc(&rows_hdr,
                                       (size_t)(n_matched > 0 ? n_matched : 1) * 4);
        ok = rows != NULL;
    }

    if (ok) {
        /* Prefix sums -> group slices; fill rows[] in ascending row order
         * (reusing cnt[] as the per-group fill cursor). */
        int32_t acc = 0;
        for (int32_t gid = 0; gid < n_groups; gid++) {
            off[gid] = acc;
            acc += cnt[gid];
            cnt[gid] = off[gid];
        }
        off[n_groups] = acc;
        for (int64_t i = 0; i < right_n; i++) {
            int32_t gid = row_gid[i];
            if (gid >= 0) rows[cnt[gid]++] = (int32_t)i;
        }

        /* Verify right time is non-descending within every probed group —
         * the binary search below is only valid then. */
        for (int32_t gid = 0; ok && gid < n_groups; gid++) {
            for (int32_t p = off[gid] + 1; p < off[gid + 1]; p++)
                if (rt_time[rows[p]] < rt_time[rows[p - 1]]) { ok = false; break; }
        }
    }

    if (ok) {
        /* Answer each left row: last row of its group with time <= t. */
        for (int64_t li = 0; li < left_n; li++) {
            int32_t gid = left_gid[li];
            if (gid < 0) { match_orig[li] = -1; continue; }
            int64_t t = lt_time[li];
            int32_t lo = off[gid], hi = off[gid + 1], best = -1;
            while (lo < hi) {
                int32_t mid = lo + (hi - lo) / 2;
                if (rt_time[rows[mid]] <= t) { best = mid; lo = mid + 1; }
                else                         { hi = mid; }
            }
            match_orig[li] = (best >= 0) ? (int64_t)rows[best] : -1;
        }
    }

done:
    #undef ASOF_RESOLVE_GID
    scratch_free(tab_hdr);
    scratch_free(keys_hdr);
    scratch_free(lgid_hdr);
    scratch_free(gid_hdr);
    scratch_free(cnt_hdr);
    scratch_free(off_hdr);
    scratch_free(rows_hdr);
    scratch_free(lut_hdr);
    scratch_free(gnx_hdr);
    scratch_free(rowkey_hdr);
    return ok;
}

/* ── Time keys of the as-of and window joins (#3509) ──
 *
 * The matching code compares int64 keys.  Each time column is turned into
 * them by its OWN type, after one check of the pair, so that a key orders as
 * `<=` orders the cells: integers by value, DATE and TIME against another
 * temporal type in nanoseconds, a float against a number as F64.  An integer
 * against a TIMESTAMP or TIMESPAN compares by the stored number (`<=` refuses
 * the TIMESTAMP pair; the join has always answered it so).  I64, TIMESTAMP
 * and TIMESPAN columns keep their data as the keys, with no copy. */
enum { JTK_INT = 1, JTK_FLT, JTK_DATE, JTK_TIME, JTK_TS, JTK_SPAN };

static int join_time_class(int8_t t) {
    switch (t) {
    case RAY_U8: case RAY_I16: case RAY_I32: case RAY_I64: return JTK_INT;
    case RAY_F32: case RAY_F64:                          return JTK_FLT;
    case RAY_DATE:                                       return JTK_DATE;
    case RAY_TIME:                                       return JTK_TIME;
    case RAY_TIMESTAMP:                                  return JTK_TS;
    case RAY_TIMESPAN:                                   return JTK_SPAN;
    default:                                             return 0;
    }
}

int join_time_key_kind(int8_t a, int8_t b) {
    int ca = join_time_class(a), cb = join_time_class(b);
    if (!ca || !cb) return JOIN_TK_TYPE;
    if (ca > cb) { int c = ca; ca = cb; cb = c; }   /* ca <= cb */
    if (ca == JTK_FLT || cb == JTK_FLT)              /* with INT, FLT, SPAN */
        return (cb == JTK_FLT || cb == JTK_SPAN) ? JOIN_TK_F64 : JOIN_TK_TYPE;
    if (ca == cb) return JOIN_TK_I64;                /* same class */
    if (ca == JTK_INT)                               /* with TS or SPAN */
        return cb >= JTK_TS ? JOIN_TK_I64 : JOIN_TK_TYPE;
    if (ca == JTK_TS) return JOIN_TK_I64;            /* TS with SPAN */
    /* DATE or TIME with a later temporal class; DATE with SPAN `<=` refuses */
    return (ca == JTK_DATE && cb == JTK_SPAN) ? JOIN_TK_TYPE : JOIN_TK_NS;
}

/* The kind an equi-join compares a key pair of types a and b in (#3510):
 * the as-of kind, but days for a DATE against TIME or TIMESTAMP, so a date
 * past the nanosecond range meets no instant (join_tkey_fn). */
static int join_eq_key_kind(int8_t a, int8_t b) {
    int k = join_time_key_kind(a, b);
    return k == JOIN_TK_NS && (a == RAY_DATE || b == RAY_DATE) ? JOIN_TK_DAY : k;
}

int join_time_key_kind_merge(int k1, int k2) {
    if (k1 == k2) return k1;
    if (!k1 || !k2) return JOIN_TK_TYPE;
    if (k1 == JOIN_TK_I64 || k2 == JOIN_TK_I64)      /* the other's units */
        return k1 == JOIN_TK_I64 ? k2 : k1;
    return JOIN_TK_TYPE;                             /* NS against F64 */
}

/* An F64 as an int64 that sorts as the float does: the magnitude bits,
 * negated for a negative, so both zeros meet at 0.  On bits, as release
 * builds use -fno-signed-zeros.  A NaN (the null) sorts first.  Branchless,
 * so the conversion loop vectorizes. */
static inline int64_t join_f64_order_key(double d) {
    int64_t b;
    memcpy(&b, &d, sizeof b);
    int64_t m = b & INT64_MAX;
    int64_t s = b >> 63;                        /* 0 or -1 */
    int64_t k = (m ^ s) - s;                    /* -m for a negative */
    return m > 0x7FF0000000000000LL ? INT64_MIN : k;
}

typedef struct {
    const void* src;
    int64_t*    dst;
    int8_t      type;
    int         kind;    /* JOIN_TK_I64, JOIN_TK_NS, JOIN_TK_F64 or JOIN_TK_DAY */
    bool        nulls;   /* equi-join: a null sentinel becomes NULL_I64 */
} join_tkey_ctx_t;

static inline int64_t join_day_key(int64_t ns) {
    int64_t q = ns / JOIN_DAY_NS;
    return q * JOIN_DAY_NS == ns ? q : JOIN_DAY_NONE;
}

/* DATE days to nanoseconds, saturated where they do not fit an I64 (before
 * 1707.09.22 or after 2292.04.10).  Nulls need no case: the null masks of
 * the join come from the source columns, and INT32_MIN still sorts first. */
static inline int64_t join_date_ns(int32_t d) {
    int64_t v = (int64_t)d;
    int64_t c = v > 106751 ? 106751 : v < -106751 ? -106751 : v;
    int64_t ns = c * 86400000000000LL;              /* never overflows */
    ns = v > 106751 ? INT64_MAX : ns;
    return v < -106751 ? INT64_MIN + 1 : ns;
}

static void join_tkey_fn(void* arg, uint32_t worker_id, int64_t lo, int64_t hi) {
    (void)worker_id;
    const join_tkey_ctx_t* c = (const join_tkey_ctx_t*)arg;
    int64_t* d = c->dst;
#define JTK_LOOP(T, EXPR) do { const T* s = (const T*)c->src;                 \
        for (int64_t i = lo; i < hi; i++) d[i] = (EXPR); } while (0)
    /* With nulls (equi-joins only), a cell on the type's sentinel becomes
     * NULL_I64, which no converted value takes; a select, so it vectorizes. */
#define JTK_LOOPN(T, SENT, EXPR) do { const T* s = (const T*)c->src;          \
        if (c->nulls) for (int64_t i = lo; i < hi; i++)                        \
            d[i] = s[i] == (T)(SENT) ? NULL_I64 : (EXPR);                      \
        else for (int64_t i = lo; i < hi; i++) d[i] = (EXPR); } while (0)
    if (c->kind == JOIN_TK_F64) {        /* a float's NaN null already maps */
        switch (c->type) {
        case RAY_F64: JTK_LOOP(double,  join_f64_order_key(s[i]));         break;
        case RAY_F32: JTK_LOOP(float,   join_f64_order_key((double)s[i])); break;
        case RAY_U8:  JTK_LOOP(uint8_t, join_f64_order_key((double)s[i])); break;
        case RAY_I16: JTK_LOOPN(int16_t, NULL_I16, join_f64_order_key((double)s[i])); break;
        case RAY_I32: JTK_LOOPN(int32_t, NULL_I32, join_f64_order_key((double)s[i])); break;
        default:      JTK_LOOPN(int64_t, NULL_I64, join_f64_order_key((double)s[i])); break;
        }
        return;
    }
    if (c->kind == JOIN_TK_DAY) {
        switch (c->type) {
        case RAY_DATE: JTK_LOOPN(int32_t, NULL_I32, (int64_t)s[i]); break;
        case RAY_TIME: JTK_LOOPN(int32_t, NULL_I32, join_day_key((int64_t)s[i] * 1000000)); break;
        default:       JTK_LOOPN(int64_t, NULL_I64, join_day_key(s[i])); break;  /* TIMESTAMP */
        }
        return;
    }
    switch (c->type) {                 /* widen; DATE/TIME to ns under NS */
    case RAY_U8:  JTK_LOOP(uint8_t, (int64_t)s[i]); break;
    case RAY_I16: JTK_LOOP(int16_t, (int64_t)s[i]); break;
    case RAY_DATE:
        if (c->kind == JOIN_TK_NS) { JTK_LOOP(int32_t, join_date_ns(s[i])); break; }
        JTK_LOOP(int32_t, (int64_t)s[i]); break;
    case RAY_TIME:
        if (c->kind == JOIN_TK_NS) { JTK_LOOPN(int32_t, NULL_I32, (int64_t)s[i] * 1000000); break; }
        JTK_LOOP(int32_t, (int64_t)s[i]); break;
    default:      JTK_LOOP(int32_t, (int64_t)s[i]); break;   /* I32 */
    }
#undef JTK_LOOPN
#undef JTK_LOOP
}

/* The keys of a column that needs converting, written into dst in one pass
 * (parallel when large): NULL, or the cancel error. */
static ray_t* join_time_keys_fill(ray_t* col, int kind, int64_t* dst, bool nulls) {
    int64_t n = col->len;
    join_tkey_ctx_t ctx = { .src = ray_data(col), .dst = dst, .type = col->type,
                            .kind = kind, .nulls = nulls };
    ray_pool_t* pool = ray_pool_get();
    if (pool && n > RAY_PARALLEL_THRESHOLD)
        ray_pool_dispatch(pool, join_tkey_fn, &ctx, n);
    else
        join_tkey_fn(&ctx, 0, 0, n);
    return pool_cancelled(pool) ? ray_error("cancel", NULL) : NULL;
}

/* Whether col's own 8-byte data are its keys under kind. */
static inline bool join_time_keys_aliased(ray_t* col, int kind) {
    int8_t t = col->type;
    return (kind == JOIN_TK_I64 || kind == JOIN_TK_NS) && (t == RAY_I64 || t == RAY_TIMESTAMP || t == RAY_TIMESPAN);
}

ray_t* join_time_keys(ray_t* col, int kind, const int64_t** keys) {
    if (join_time_keys_aliased(col, kind)) {         /* aliased as today */
        *keys = (const int64_t*)ray_data(col);
        return NULL;
    }
    ray_t* out = ray_vec_new(RAY_I64, col->len);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = col->len;
    ray_t* e = join_time_keys_fill(col, kind, (int64_t*)ray_data(out), false);
    if (e) { ray_release(out); return e; }
    *keys = (const int64_t*)ray_data(out);
    return out;
}

ray_t* join_time_keys_into(ray_t* col, int kind, int64_t* dst) {
    if (join_time_keys_aliased(col, kind)) {
        if (col->len > 0) memcpy(dst, ray_data(col), (size_t)col->len * sizeof(int64_t));
        return NULL;
    }
    return join_time_keys_fill(col, kind, dst, false);
}

/* An equi-join key's int64 keys (#3510), with its nulls: NULL, the
 * column's own data serving, else an I64 vector whose nulls are NULL_I64
 * cells (HAS_NULLS when the column may hold one), or an error. */
static ray_t* join_eq_keys(ray_t* col, int kind) {
    if (join_time_keys_aliased(col, kind)) return NULL;
    ray_t* out = ray_vec_new(RAY_I64, col->len);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    out->len = col->len;
    bool nulls = ray_vec_may_have_nulls(col);
    ray_t* e = join_time_keys_fill(col, kind, (int64_t*)ray_data(out), nulls);
    if (e) { ray_release(out); return e; }
    if (nulls) out->attrs |= RAY_ATTR_HAS_NULLS;
    return out;
}

int join_window_time_kind(ray_t* intervals, int8_t rt, int8_t* lt, int8_t* ht) {
    ray_t* bnd[2] = { NULL, NULL };
    int    own[2] = { 0, 0 };
    if (ray_len(intervals) >= 2) {
        bnd[0] = collection_elem(intervals, 0, &own[0]);
        bnd[1] = collection_elem(intervals, 1, &own[1]);
    }
    int kind = JOIN_TK_I64;
    if (bnd[0] && bnd[1] && !RAY_IS_ERR(bnd[0]) && !RAY_IS_ERR(bnd[1]) &&
        ray_is_vec(bnd[0]) && ray_is_vec(bnd[1])) {
        *lt = bnd[0]->type;
        *ht = bnd[1]->type;
        kind = join_time_key_kind_merge(join_time_key_kind(*lt, rt),
                                        join_time_key_kind(*ht, rt));
    }
    for (int e = 0; e < 2; e++) {
        if (!bnd[e]) continue;
        if (RAY_IS_ERR(bnd[e])) ray_error_free(bnd[e]);
        else if (own[e]) ray_release(bnd[e]);
    }
    return kind;
}

static ray_t* exec_window_join_flat(ray_graph_t* g, ray_op_t* op,
                                    ray_t* left_table, ray_t* right_table);

/* Parted-input guard for asof-join / window-join — mirrors
 * join_with_parted_guard but flatten-only (window-join has no broadcast path,
 * and its op ext is the asof-window ext, not the equi-join ext).  A raw
 * RAY_PARTED/MAPCOMMON column indexed to nrows OOB-reads → SIGSEGV; flatten
 * any parted side first.  The parted-asof STREAMING path (query.c) feeds this
 * kernel FLAT per-day tables via OP_WINDOW_JOIN, so the guard is inert there
 * and only fires for a bare parted table handed directly to (asof-join …). */
ray_t* exec_window_join(ray_graph_t* g, ray_op_t* op,
                        ray_t* left_table, ray_t* right_table) {
    ray_t *lf = NULL, *rf = NULL;
    if (join_table_has_parted_col(left_table)) {
        lf = join_flatten_parted(left_table);
        if (!lf || RAY_IS_ERR(lf)) return lf ? lf : ray_error("oom", NULL);
    }
    if (join_table_has_parted_col(right_table)) {
        rf = join_flatten_parted(right_table);
        if (!rf || RAY_IS_ERR(rf)) { if (lf) ray_release(lf); return rf ? rf : ray_error("oom", NULL); }
    }
    ray_t* r = exec_window_join_flat(g, op, lf ? lf : left_table, rf ? rf : right_table);
    if (lf) ray_release(lf);
    if (rf) ray_release(rf);
    return r;
}

static ray_t* exec_window_join_flat(ray_graph_t* g, ray_op_t* op,
                               ray_t* left_table, ray_t* right_table) {
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "window-join: the plan node has no extension");

    uint32_t n_eq     = ext->asof.n_eq_keys;
    uint8_t join_type = ext->asof.join_type;

    int64_t left_n  = ray_table_nrows(left_table);
    int64_t right_n = ray_table_nrows(right_table);

    /* Resolve time key */
    ray_op_ext_t* time_ext = find_ext(g, ext->asof.time_key);
    if (!time_ext || time_ext->base.opcode != OP_SCAN)
        return ray_error("nyi", "window-join: the time key must be a column");
    int64_t time_sym = time_ext->sym;

    /* Resolve equality keys.
     * eq_syms/lt_eq/rt_eq/eq_xlut/eq_xn/xcnt: one exact-size carve, all
     * 8-byte elements (int64 or pointer) so one n_eq-wide (?: 1) block —
     * naturally 8-byte-aligned — covers all six arrays by offset.  This
     * replaces six fixed [256] arrays that were sized to query.c's
     * uint8_t eq-count narrowing (removed in this same commit); n_eq is
     * unbounded from here down.  Freed on every return below. */
    ray_t* eqbuf_hdr = NULL;
    size_t eq_cap = (size_t)(n_eq ? n_eq : 1);
    int64_t* eq_syms = (int64_t*)scratch_alloc(&eqbuf_hdr, eq_cap * 6 * sizeof(int64_t));
    if (!eq_syms) return ray_error("oom", NULL);
    ray_t**          lt_eq   = (ray_t**)(eq_syms + eq_cap);
    ray_t**          rt_eq   = (ray_t**)(lt_eq + eq_cap);
    const int64_t** eq_xlut  = (const int64_t**)(rt_eq + eq_cap);
    int64_t*         eq_xn   = (int64_t*)(eq_xlut + eq_cap);
    int64_t*         xcnt    = eq_xn + eq_cap;
    for (uint32_t k = 0; k < n_eq; k++) {
        ray_op_ext_t* ek = find_ext(g, ext->asof.eq_keys[k]);
        if (!ek || ek->base.opcode != OP_SCAN) {
            scratch_free(eqbuf_hdr);
            return ray_error("nyi", "window-join: an equality key must be a column");
        }
        eq_syms[k] = ek->sym;
    }

    /* Get time vectors — use int64 representation for comparison.
     * TIME uses 4-byte i32 (ms), TIMESTAMP uses 8-byte i64 (ns).
     * We expand to a temporary i64 array for uniform comparison. */
    ray_t* lt_time_vec = ray_table_col(left_table, time_sym);
    ray_t* rt_time_vec = ray_table_col(right_table, time_sym);
    if ((lt_time_vec && RAY_IS_ERR(lt_time_vec)) ||
        (rt_time_vec && RAY_IS_ERR(rt_time_vec))) {
        ray_t* e = (lt_time_vec && RAY_IS_ERR(lt_time_vec)) ? lt_time_vec : rt_time_vec;
        if (e == lt_time_vec && rt_time_vec && RAY_IS_ERR(rt_time_vec))
            ray_error_free(rt_time_vec);
        scratch_free(eqbuf_hdr);
        return e;
    }
    if (!lt_time_vec || !rt_time_vec) {
        scratch_free(eqbuf_hdr);
        return ray_error("schema", "window-join: a time key column is missing from its table");
    }
    /* The pair is checked once; each column then becomes int64 keys by its
     * own type (join_time_keys): I64, TIMESTAMP and TIMESPAN data serve as
     * the keys with no copy, other types take one pass into an owned vector.
     * A null time keeps whatever key it gets; the null masks below drop it. */
    int tkind = join_time_key_kind(lt_time_vec->type, rt_time_vec->type);
    if (!tkind) {
        scratch_free(eqbuf_hdr);
        return ray_error("type", "as-of join: cannot compare time key %s (left) with %s (right)",
                         ray_type_name(lt_time_vec->type), ray_type_name(rt_time_vec->type));
    }
    ray_t* lt_time_hdr = NULL, *rt_time_hdr = NULL;
    const int64_t* lt_time;
    const int64_t* rt_time;
    lt_time_hdr = join_time_keys(lt_time_vec, tkind, &lt_time);
    if (lt_time_hdr && RAY_IS_ERR(lt_time_hdr)) {
        scratch_free(eqbuf_hdr);
        return lt_time_hdr;
    }
    rt_time_hdr = join_time_keys(rt_time_vec, tkind, &rt_time);
    if (rt_time_hdr && RAY_IS_ERR(rt_time_hdr)) {
        if (lt_time_hdr) ray_release(lt_time_hdr);
        scratch_free(eqbuf_hdr);
        return rt_time_hdr;
    }

    /* Get eq key vectors — stored as ray_t* for type-safe access.
     * lt_eq/rt_eq point into the eqbuf carve above (no separate alloc). */
    for (uint32_t k = 0; k < n_eq; k++) {
        ray_t* lv = ray_table_col(left_table, eq_syms[k]);
        ray_t* rv = ray_table_col(right_table, eq_syms[k]);
        if ((lv && RAY_IS_ERR(lv)) || (rv && RAY_IS_ERR(rv))) {
            ray_t* e = (lv && RAY_IS_ERR(lv)) ? lv : rv;
            if (e == lv && rv && RAY_IS_ERR(rv)) ray_error_free(rv);
            if (lt_time_hdr) ray_release(lt_time_hdr);
            if (rt_time_hdr) ray_release(rt_time_hdr);
            scratch_free(eqbuf_hdr);
            return e;
        }
        if (!lv || !rv) {
            if (lt_time_hdr) ray_release(lt_time_hdr);
            if (rt_time_hdr) ray_release(rt_time_hdr);
            scratch_free(eqbuf_hdr);
            return ray_error("schema", "window-join: an equality key column is missing from its table");
        }
        lt_eq[k] = lv;
        rt_eq[k] = rv;
    }

    /* Cross-domain SYM eq keys: per-key LEFT→RIGHT position translation
     * tables, built sequentially HERE — one pass over the LEFT
     * vocabulary (never the rows) replacing the old per-read str+find
     * hash lookups in asof_eq_lread.  Pre-flip both sides are the
     * runtime singleton: no table is built, the reader's raw fast path
     * is byte-identical.  eq_xlut/eq_xn/xcnt point into the eqbuf carve
     * above (no separate alloc). */
    ray_t* eq_xl_hdr = NULL;
    {
        size_t  xtotal = 0;
        for (uint32_t k = 0; k < n_eq; k++) {
            eq_xlut[k] = NULL;
            eq_xn[k]   = 0;
            xcnt[k]    = -1; /* -1 = same domain / non-SYM: raw reads */
            if (lt_eq[k]->type == RAY_SYM && rt_eq[k]->type == RAY_SYM) {
                struct ray_sym_domain_s* ld = ray_sym_vec_domain(lt_eq[k]);
                struct ray_sym_domain_s* rd = ray_sym_vec_domain(rt_eq[k]);
                if (ld != rd) {
                    xcnt[k] = ray_sym_domain_count(ld);
                    xtotal += (size_t)xcnt[k];
                }
            }
        }
        int64_t* blk = NULL;
        if (xtotal > 0) {
            blk = (int64_t*)scratch_alloc(&eq_xl_hdr, xtotal * sizeof(int64_t));
            if (!blk) {
                if (lt_time_hdr) ray_release(lt_time_hdr);
                if (rt_time_hdr) ray_release(rt_time_hdr);
                scratch_free(eqbuf_hdr);
                return ray_error("oom", NULL);
            }
        }
        size_t xoff = 0;
        for (uint32_t k = 0; k < n_eq; k++) {
            if (xcnt[k] < 0) continue;       /* raw reads */
            if (xcnt[k] == 0) {              /* empty left vocabulary */
                eq_xlut[k] = g_asof_empty_xlut;
                continue;
            }
            struct ray_sym_domain_s* ld = ray_sym_vec_domain(lt_eq[k]);
            struct ray_sym_domain_s* rd = ray_sym_vec_domain(rt_eq[k]);
            int64_t* lut = blk + xoff;
            xoff += (size_t)xcnt[k];
            for (int64_t p = 0; p < xcnt[k]; p++) {
                ray_t* s = ray_sym_domain_str(ld, p);
                lut[p] = s ? ray_sym_domain_find(rd, ray_str_ptr(s),
                                                 ray_str_len(s))
                           : -1;
            }
            eq_xlut[k] = lut;
            eq_xn[k]   = xcnt[k];
        }
    }

    /* Precompute per-row "any key is null" bitsets.  Null-keyed rows must
     * not match — left rows fall through to the left-outer null fill,
     * right rows are skipped entirely during the merge walk.  SQL-style
     * NULLs-never-match semantics. */
    ray_t* lt_null_hdr = NULL, *rt_null_hdr = NULL;
    uint8_t* lt_null = left_n > 0
        ? (uint8_t*)scratch_alloc(&lt_null_hdr, (size_t)left_n)
        : NULL;
    uint8_t* rt_null = right_n > 0
        ? (uint8_t*)scratch_alloc(&rt_null_hdr, (size_t)right_n)
        : NULL;
    if ((!lt_null && left_n > 0) || (!rt_null && right_n > 0)) {
        if (lt_null_hdr) scratch_free(lt_null_hdr);
        if (rt_null_hdr) scratch_free(rt_null_hdr);
        if (lt_time_hdr) ray_release(lt_time_hdr);
        if (rt_time_hdr) ray_release(rt_time_hdr);
        if (eq_xl_hdr) scratch_free(eq_xl_hdr);
        scratch_free(eqbuf_hdr);
        return ray_error("oom", NULL);
    }
    if (left_n > 0) memset(lt_null, 0, (size_t)left_n);
    if (right_n > 0) memset(rt_null, 0, (size_t)right_n);
    if (ray_vec_may_have_nulls(lt_time_vec))
        for (int64_t i = 0; i < left_n; i++)
            if (ray_vec_is_null(lt_time_vec, i)) lt_null[i] = 1;
    if (ray_vec_may_have_nulls(rt_time_vec))
        for (int64_t i = 0; i < right_n; i++)
            if (ray_vec_is_null(rt_time_vec, i)) rt_null[i] = 1;
    for (uint32_t k = 0; k < n_eq; k++) {
        if (ray_vec_may_have_nulls(lt_eq[k]))
            for (int64_t i = 0; i < left_n; i++)
                if (ray_vec_is_null(lt_eq[k], i)) lt_null[i] = 1;
        if (ray_vec_may_have_nulls(rt_eq[k]))
            for (int64_t i = 0; i < right_n; i++)
                if (ray_vec_is_null(rt_eq[k], i)) rt_null[i] = 1;
    }

    /* match_orig[li] = best right row for ORIGINAL left row li.  Allocated
     * up front: the hash-group strategy fills it directly; the sort-merge
     * fallback fills it through its sorted-order remap. */
    ray_t* mo_hdr = NULL;
    int64_t* match_orig = left_n > 0
        ? (int64_t*)scratch_alloc(&mo_hdr, (size_t)left_n * sizeof(int64_t))
        : NULL;
    if (!match_orig && left_n > 0) {
        if (lt_null_hdr) scratch_free(lt_null_hdr);
        if (rt_null_hdr) scratch_free(rt_null_hdr);
        if (lt_time_hdr) ray_release(lt_time_hdr);
        if (rt_time_hdr) ray_release(rt_time_hdr);
        if (eq_xl_hdr) scratch_free(eq_xl_hdr);
        scratch_free(eqbuf_hdr);
        return ray_error("oom", NULL);
    }

    /* Slow-path scratch, hoisted above the fast-path skip so the shared
     * cleanup below stays valid on both routes. */
    ray_t* li_hdr = NULL, *ri_hdr = NULL, *match_hdr = NULL;
    int64_t* li_idx = NULL;
    int64_t* ri_idx = NULL;
    int64_t* match  = NULL;

    /* Primary strategy: hash-group the right side + per-left binary search
     * (no sorting of either side; a fresh CSR grouped index on a single eq
     * key answers groups with no right pass at all).  Falls back to the
     * sort-merge when the per-group right-time monotonicity precondition
     * fails.
     *
     * rt_no_nulls feeds only the index variants.  The O(1) attrs check
     * settles every key it can; a SYM/STR key, which that check can never
     * clear, is proven by a full payload scan — so take that scan only
     * when the first key carries an index the variants accept, and only
     * after every flag-readable key has passed.  Without such an index
     * rt_no_nulls stays false at no cost, as nothing would consume it. */
    bool rt_no_nulls = !ray_vec_may_have_nulls(rt_time_vec);
    bool rt_text_keys = false;
    for (uint32_t k = 0; k < n_eq && rt_no_nulls; k++) {
        if (!ray_vec_may_have_nulls(rt_eq[k])) continue;
        if (join_key_col_scanned(rt_eq[k])) rt_text_keys = true;
        else rt_no_nulls = false;
    }
    if (rt_no_nulls && rt_text_keys) {
        if (!asof_rt_eq_indexed(n_eq, rt_eq)) rt_no_nulls = false;
        for (uint32_t k = 0; k < n_eq && rt_no_nulls; k++)
            if (join_key_col_scanned(rt_eq[k]) &&
                !join_key_col_nullfree(rt_eq[k])) rt_no_nulls = false;
    }
    if (asof_hash_group_match(n_eq, lt_eq, rt_eq, eq_xlut, eq_xn,
                              lt_time, rt_time, lt_null, rt_null,
                              left_n, right_n,
                              ray_attr_is_sorted(rt_time_vec), rt_no_nulls,
                              /* the key's order note names time_sym; it
                               * holds only for a table vouching for it */
                              ray_table_order_notes_hold(right_table) ? time_sym : -1,
                              match_orig))
        goto build_output;

    /* Sort both tables by (eq_keys, time_key) using index arrays.  Rows
     * with any null key sort LAST (NULLS LAST) so the merge walk reaches
     * them once all real candidates are consumed and can skip them
     * cheaply. */
    li_idx = (int64_t*)scratch_alloc(&li_hdr, (size_t)left_n * sizeof(int64_t));
    ri_idx = (int64_t*)scratch_alloc(&ri_hdr, (size_t)right_n * sizeof(int64_t));
    if ((!li_idx && left_n > 0) || (!ri_idx && right_n > 0)) {
        if (li_hdr) scratch_free(li_hdr);
        if (ri_hdr) scratch_free(ri_hdr);
        if (mo_hdr) scratch_free(mo_hdr);
        if (lt_null_hdr) scratch_free(lt_null_hdr);
        if (rt_null_hdr) scratch_free(rt_null_hdr);
        if (lt_time_hdr) ray_release(lt_time_hdr);
        if (rt_time_hdr) ray_release(rt_time_hdr);
        if (eq_xl_hdr) scratch_free(eq_xl_hdr);
        scratch_free(eqbuf_hdr);
        return ray_error("oom", NULL);
    }
    for (int64_t i = 0; i < left_n; i++) li_idx[i] = i;
    for (int64_t i = 0; i < right_n; i++) ri_idx[i] = i;

    /* asof fast-path: a side can skip its mergesort when its rows already sit
     * in the (eq-key, time) order the merge expects.  Two cases:
     *   - un-partitioned (n_eq==0): the time column carries the verified
     *     `sorted` marker (non-descending, no nulls), so identity order == sorted.
     *   - partitioned (n_eq==1): the single equality key is `parted` (rows
     *     grouped into contiguous, ascending value-blocks) AND the time column
     *     has no nulls AND is non-descending within each part — so identity
     *     order already equals (key, time) order.
     * Either way we fill the index array with the identity permutation and skip
     * the O(n log n) sort.  Falls back to sort-merge otherwise; never wrong. */
    /* Cross-domain SYM eq key?  The left side then sorts/merges in the
     * RIGHT side's id space (asof_eq_lread), so left identity order in
     * its OWN id space is not usable — disable the left presort shortcut.
     * Right-side reads stay raw: its shortcut is unaffected. */
    bool eq_xdomain = false;
    for (uint32_t k = 0; k < n_eq; k++)
        if (eq_xlut[k]) eq_xdomain = true;

    bool l_presorted = !eq_xdomain
        && ((n_eq == 0 && ray_attr_is_sorted(lt_time_vec))
        || (n_eq == 1
            && !ray_vec_may_have_nulls(lt_time_vec)
            && ray_index_kind(lt_eq[0]) == RAY_IDX_PART
            /* reject a stale part index (parent length changed since build) */
            && ray_index_payload(lt_eq[0]->index)->built_for_len == lt_eq[0]->len
            && asof_time_sorted_within_parts(lt_eq[0], lt_time)));
    bool r_presorted = (n_eq == 0 && ray_attr_is_sorted(rt_time_vec))
        || (n_eq == 1
            && !ray_vec_may_have_nulls(rt_time_vec)
            && ray_index_kind(rt_eq[0]) == RAY_IDX_PART
            /* reject a stale part index (parent length changed since build) */
            && ray_index_payload(rt_eq[0]->index)->built_for_len == rt_eq[0]->len
            && asof_time_sorted_within_parts(rt_eq[0], rt_time));

    /* Bottom-up mergesort on index arrays — O(N log N) */
    {
        int64_t max_n = left_n > right_n ? left_n : right_n;
        bool need_tmp = (!l_presorted || !r_presorted) && max_n > 0;
        ray_t* tmp_hdr = NULL;
        int64_t* tmp = need_tmp
            ? (int64_t*)scratch_alloc(&tmp_hdr, (size_t)max_n * sizeof(int64_t))
            : NULL;
        if (!tmp && need_tmp) {
            scratch_free(li_hdr); scratch_free(ri_hdr);
            if (mo_hdr) scratch_free(mo_hdr);
            if (lt_null_hdr) scratch_free(lt_null_hdr);
            if (rt_null_hdr) scratch_free(rt_null_hdr);
            if (lt_time_hdr) ray_release(lt_time_hdr);
            if (rt_time_hdr) ray_release(rt_time_hdr);
            if (eq_xl_hdr) scratch_free(eq_xl_hdr);
            scratch_free(eqbuf_hdr);
            return ray_error("oom", NULL);
        }

        /* Sort left indices by (nulls-last, eq_keys, time) */
        if (!l_presorted) {
            for (int64_t width = 1; width < left_n; width *= 2) {
            for (int64_t lo = 0; lo < left_n; lo += 2 * width) {
                int64_t mid = lo + width;
                int64_t hi = lo + 2 * width;
                if (mid > left_n) mid = left_n;
                if (hi > left_n) hi = left_n;
                int64_t a = lo, b = mid, t = lo;
                while (a < mid && b < hi) {
                    int64_t ai = li_idx[a], bi = li_idx[b];
                    int cmp = 0;
                    if (lt_null[ai] != lt_null[bi])
                        cmp = lt_null[ai] - lt_null[bi]; /* 1 > 0 → nulls last */
                    for (uint32_t k2 = 0; k2 < n_eq && cmp == 0; k2++) {
                        /* asof_eq_lread: left sorts in the RIGHT side's
                         * id space when a SYM key pair spans domains. */
                        int64_t va = asof_eq_lread(lt_eq[k2], eq_xlut[k2], eq_xn[k2], ai);
                        int64_t vb = asof_eq_lread(lt_eq[k2], eq_xlut[k2], eq_xn[k2], bi);
                        if (va < vb) cmp = -1;
                        else if (va > vb) cmp = 1;
                    }
                    if (cmp == 0) {
                        if (lt_time[ai] < lt_time[bi]) cmp = -1;
                        else if (lt_time[ai] > lt_time[bi]) cmp = 1;
                    }
                    tmp[t++] = (cmp <= 0) ? li_idx[a++] : li_idx[b++];
                }
                while (a < mid) tmp[t++] = li_idx[a++];
                while (b < hi) tmp[t++] = li_idx[b++];
                for (int64_t c = lo; c < hi; c++) li_idx[c] = tmp[c];
            }
            }
        }

        /* Sort right indices by (nulls-last, eq_keys, time) */
        if (!r_presorted) {
            for (int64_t width = 1; width < right_n; width *= 2) {
            for (int64_t lo = 0; lo < right_n; lo += 2 * width) {
                int64_t mid = lo + width;
                int64_t hi = lo + 2 * width;
                if (mid > right_n) mid = right_n;
                if (hi > right_n) hi = right_n;
                int64_t a = lo, b = mid, t = lo;
                while (a < mid && b < hi) {
                    int64_t ai = ri_idx[a], bi = ri_idx[b];
                    int cmp = 0;
                    if (rt_null[ai] != rt_null[bi])
                        cmp = rt_null[ai] - rt_null[bi];
                    for (uint32_t k2 = 0; k2 < n_eq && cmp == 0; k2++) {
                        int64_t va = read_col_i64(ray_data(rt_eq[k2]), ai, rt_eq[k2]->type, rt_eq[k2]->attrs);
                        int64_t vb = read_col_i64(ray_data(rt_eq[k2]), bi, rt_eq[k2]->type, rt_eq[k2]->attrs);
                        if (va < vb) cmp = -1;
                        else if (va > vb) cmp = 1;
                    }
                    if (cmp == 0) {
                        if (rt_time[ai] < rt_time[bi]) cmp = -1;
                        else if (rt_time[ai] > rt_time[bi]) cmp = 1;
                    }
                    tmp[t++] = (cmp <= 0) ? ri_idx[a++] : ri_idx[b++];
                }
                while (a < mid) tmp[t++] = ri_idx[a++];
                while (b < hi) tmp[t++] = ri_idx[b++];
                for (int64_t c = lo; c < hi; c++) ri_idx[c] = tmp[c];
            }
            }
        }

        if (tmp_hdr) scratch_free(tmp_hdr);
    }

    /* Build match array: for each left row (sorted), find best right match */
    match = (int64_t*)scratch_alloc(&match_hdr, (size_t)left_n * sizeof(int64_t));
    if (!match && left_n > 0) {
        scratch_free(li_hdr); scratch_free(ri_hdr);
        if (mo_hdr) scratch_free(mo_hdr);
        if (lt_null_hdr) scratch_free(lt_null_hdr);
        if (rt_null_hdr) scratch_free(rt_null_hdr);
        if (lt_time_hdr) ray_release(lt_time_hdr);
        if (rt_time_hdr) ray_release(rt_time_hdr);
        if (eq_xl_hdr) scratch_free(eq_xl_hdr);
        scratch_free(eqbuf_hdr);
        return ray_error("oom", NULL);
    }

    /* Two-pointer merge with best-match carry-forward.  Because the sort
     * pins null-keyed rows to the end, skipping them is just an early
     * "no match" for left and a plain `rp++` for right. */
    int64_t rp = 0;        /* right pointer (only advances) */
    int64_t best_ri = -1;  /* best right match in current partition */
    /* Track the previous *non-null* left row for partition-change detection
     * so a null-keyed left row doesn't force an incorrect partition reset
     * (and so its own null keys aren't read through read_col_i64). */
    int64_t prev_non_null_li = -1;
    for (int64_t lp = 0; lp < left_n; lp++) {
        int64_t li = li_idx[lp];

        if (lt_null[li]) {
            /* Null-keyed left row cannot match; in left-outer mode it
             * still appears in the result with all right cols null. */
            match[lp] = -1;
            continue;
        }

        /* Detect partition change — reset best match and rewind rp.
         * Within-column equality of two LEFT rows: raw ids compare
         * correctly in any single domain — no translation needed. */
        if (prev_non_null_li >= 0) {
            int changed = 0;
            for (uint32_t k = 0; k < n_eq; k++) {
                int64_t cv = read_col_i64(ray_data(lt_eq[k]), li, lt_eq[k]->type, lt_eq[k]->attrs);
                int64_t pv = read_col_i64(ray_data(lt_eq[k]), prev_non_null_li, lt_eq[k]->type, lt_eq[k]->attrs);
                if (cv != pv) { changed = 1; break; }
            }
            if (changed) {
                best_ri = -1;
                /* Rewind rp to find start of new partition in right table */
                while (rp > 0) {
                    int64_t ri_prev = ri_idx[rp - 1];
                    if (rt_null[ri_prev]) break;
                    int eq_match = 1;
                    for (uint32_t k = 0; k < n_eq; k++) {
                        int64_t rv = read_col_i64(ray_data(rt_eq[k]), ri_prev, rt_eq[k]->type, rt_eq[k]->attrs);
                        int64_t lv = asof_eq_lread(lt_eq[k], eq_xlut[k], eq_xn[k], li);
                        if (rv < lv) { eq_match = 0; break; }
                    }
                    if (!eq_match) break;
                    rp--;
                }
            }
        }

        /* Advance right pointer, accumulating best match */
        while (rp < right_n) {
            int64_t ri = ri_idx[rp];
            if (rt_null[ri]) { rp++; continue; }  /* null keys never match */
            int eq_cmp = 0;
            for (uint32_t k = 0; k < n_eq && eq_cmp == 0; k++) {
                int64_t rv = read_col_i64(ray_data(rt_eq[k]), ri, rt_eq[k]->type, rt_eq[k]->attrs);
                int64_t lv = asof_eq_lread(lt_eq[k], eq_xlut[k], eq_xn[k], li);
                if (rv < lv) eq_cmp = -1;
                else if (rv > lv) eq_cmp = 1;
            }
            if (eq_cmp > 0) break;  /* right partition past left */
            if (eq_cmp == 0) {
                if (rt_time[ri] <= lt_time[li])
                    best_ri = ri;  /* valid candidate */
                else
                    break;  /* right time past left time */
            }
            rp++;
        }
        match[lp] = best_ri;
        prev_non_null_li = li;
    }

    /* Remap match[] from sorted order to original left-row order.
     * match[lp] gives the best right row for sorted left position lp.
     * We need match_orig[li] = best right row for original left row li. */
    for (int64_t lp = 0; lp < left_n; lp++)
        match_orig[li_idx[lp]] = match[lp];

build_output:;
    /* Count output rows */
    int64_t out_n = 0;
    if (join_type == 1) {
        out_n = left_n;  /* left outer: all left rows */
    } else {
        for (int64_t i = 0; i < left_n; i++)
            if (match_orig[i] >= 0) out_n++;
    }

    /* Build output table */
    int64_t left_ncols  = ray_table_ncols(left_table);
    int64_t right_ncols = ray_table_ncols(right_table);

    /* Collect right column indices, excluding duplicate key columns */
    ray_t* right_out_idx_hdr = NULL;
    int64_t* right_out_idx = right_ncols > 0
        ? (int64_t*)scratch_alloc(&right_out_idx_hdr, (size_t)right_ncols * sizeof(int64_t))
        : NULL;
    if (right_ncols > 0 && !right_out_idx) {
        scratch_free(mo_hdr);
        scratch_free(match_hdr);
        scratch_free(li_hdr);
        scratch_free(ri_hdr);
        if (lt_null_hdr) scratch_free(lt_null_hdr);
        if (rt_null_hdr) scratch_free(rt_null_hdr);
        if (lt_time_hdr) ray_release(lt_time_hdr);
        if (rt_time_hdr) ray_release(rt_time_hdr);
        if (eq_xl_hdr) scratch_free(eq_xl_hdr);
        scratch_free(eqbuf_hdr);
        return ray_error("oom", NULL);
    }
    int64_t right_out_count = 0;
    for (int64_t c = 0; c < right_ncols; c++) {
        int64_t rname = ray_table_col_name(right_table, c);
        int skip = 0;
        if (rname == time_sym) skip = 1;
        for (uint32_t k = 0; k < n_eq && !skip; k++)
            if (rname == eq_syms[k]) skip = 1;
        if (!skip) right_out_idx[right_out_count++] = c;
    }

    ray_t* out = ray_table_new(left_ncols + right_out_count);
    if (!out || RAY_IS_ERR(out)) {
        if (right_out_idx_hdr) scratch_free(right_out_idx_hdr);
        scratch_free(mo_hdr);
        scratch_free(match_hdr);
        scratch_free(li_hdr);
        scratch_free(ri_hdr);
        if (lt_null_hdr) scratch_free(lt_null_hdr);
        if (rt_null_hdr) scratch_free(rt_null_hdr);
        if (lt_time_hdr) ray_release(lt_time_hdr);
        if (rt_time_hdr) ray_release(rt_time_hdr);
        if (eq_xl_hdr) scratch_free(eq_xl_hdr);
        scratch_free(eqbuf_hdr);
        return out ? out : ray_error("oom", NULL);
    }

    /* Build index arrays for gather so col_propagate_nulls_gather can
     * copy the null bitmap correctly (null bit in source → null bit in
     * output, plus explicit null for match_orig == -1 on the right side). */
    ray_t* lidx_hdr = NULL, *ridx_hdr = NULL;
    int64_t* lidx = out_n > 0
        ? (int64_t*)scratch_alloc(&lidx_hdr, (size_t)out_n * sizeof(int64_t))
        : NULL;
    int64_t* ridx = out_n > 0
        ? (int64_t*)scratch_alloc(&ridx_hdr, (size_t)out_n * sizeof(int64_t))
        : NULL;
    if (out_n > 0 && (!lidx || !ridx)) {
        if (lidx_hdr) scratch_free(lidx_hdr);
        if (ridx_hdr) scratch_free(ridx_hdr);
        if (right_out_idx_hdr) scratch_free(right_out_idx_hdr);
        scratch_free(mo_hdr);
        scratch_free(match_hdr);
        scratch_free(li_hdr);
        scratch_free(ri_hdr);
        if (lt_null_hdr) scratch_free(lt_null_hdr);
        if (rt_null_hdr) scratch_free(rt_null_hdr);
        if (lt_time_hdr) ray_release(lt_time_hdr);
        if (rt_time_hdr) ray_release(rt_time_hdr);
        if (eq_xl_hdr) scratch_free(eq_xl_hdr);
        scratch_free(eqbuf_hdr);
        ray_release(out);
        return ray_error("oom", NULL);
    }
    {
        int64_t wi = 0;
        for (int64_t li = 0; li < left_n; li++) {
            if (join_type == 0 && match_orig[li] < 0) continue;
            lidx[wi] = li;
            ridx[wi] = match_orig[li];
            wi++;
        }
    }

    /* Gather left columns — iterate in original row order, preserve nulls */
    for (int64_t c = 0; c < left_ncols; c++) {
        int64_t col_name = ray_table_col_name(left_table, c);
        ray_t* src_col = ray_table_col_idx(left_table, c);
        if (src_col && RAY_IS_ERR(src_col)) {
            ray_release(out);
            out = src_col;
            goto window_output_cleanup;
        }
        ray_t* dst_col = join_gather_col_rows(src_col, lidx, out_n);
        if (!dst_col || RAY_IS_ERR(dst_col)) {
            ray_release(out);
            out = dst_col ? dst_col : ray_error("oom", NULL);
            goto window_output_cleanup;
        }
        out = ray_table_add_col(out, col_name, dst_col);
        ray_release(dst_col);
        if (RAY_IS_ERR(out)) goto window_output_cleanup;
    }

    /* Gather right columns (excluding key duplicates) — original left-row order.
     * For unmatched rows (ridx[wi] == -1) we memset 0 for the value and
     * rely on col_propagate_nulls_gather to set the null bit; the zero
     * bytes keep the vector well-formed when consumers ignore the null
     * bit. */
    for (int64_t rc = 0; rc < right_out_count; rc++) {
        int64_t cidx = right_out_idx[rc];
        int64_t col_name = ray_table_col_name(right_table, cidx);
        ray_t* src_col = ray_table_col_idx(right_table, cidx);
        if (src_col && RAY_IS_ERR(src_col)) {
            ray_release(out);
            out = src_col;
            goto window_output_cleanup;
        }
        ray_t* dst_col = join_gather_col_rows(src_col, ridx, out_n);
        if (!dst_col || RAY_IS_ERR(dst_col)) {
            ray_release(out);
            out = dst_col ? dst_col : ray_error("oom", NULL);
            goto window_output_cleanup;
        }
        out = ray_table_add_col(out, col_name, dst_col);
        ray_release(dst_col);
        if (RAY_IS_ERR(out)) goto window_output_cleanup;
    }

window_output_cleanup:
    if (lidx_hdr) scratch_free(lidx_hdr);
    if (ridx_hdr) scratch_free(ridx_hdr);
    if (right_out_idx_hdr) scratch_free(right_out_idx_hdr);
    scratch_free(mo_hdr);
    scratch_free(match_hdr);
    scratch_free(li_hdr);
    scratch_free(ri_hdr);
    if (lt_null_hdr) scratch_free(lt_null_hdr);
    if (rt_null_hdr) scratch_free(rt_null_hdr);
    if (lt_time_hdr) ray_release(lt_time_hdr);
    if (rt_time_hdr) ray_release(rt_time_hdr);
    if (eq_xl_hdr) scratch_free(eq_xl_hdr);
    scratch_free(eqbuf_hdr);
    return out;
}
