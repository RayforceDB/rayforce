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
#include "lang/internal.h"
#include "ops/ops.h"
#include "ops/idxop.h"
#include "mem/sys.h"
#include "table/domain.h"   /* raw symfile access for SYM ranks */
#include "ops/colgather.h"   /* generation-2 top-K gathers */
#include "ops/rowsel.h"      /* exec_sort_head_sel: the winners' rowsel */
#include "io/parquet.h"       /* ray_parquet_source_table */
#include <stdatomic.h>

/* --------------------------------------------------------------------------
 * Sort comparator: compare two row indices across all sort keys.
 * Returns negative if a < b, positive if a > b, 0 if equal.
 * -------------------------------------------------------------------------- */
/* sort_cmp_ctx_t defined in exec_internal.h */

int sort_cmp(const sort_cmp_ctx_t* ctx, int64_t a, int64_t b) {
    for (uint32_t k = 0; k < ctx->n_sort; k++) {
        ray_t* col = ctx->vecs[k];
        if (!col) continue;
        int cmp = 0;
        int null_cmp = 0;
        int desc = ctx->desc ? ctx->desc[k] : 0;
        int nf = ctx->nulls_first ? ctx->nulls_first[k]
                                  : sort_nulls_first((uint8_t)desc);

        /* Check null bitmap for both elements */
        int a_null = ray_vec_is_null(col, a);
        int b_null = ray_vec_is_null(col, b);
        if (a_null || b_null) {
            null_cmp = 1;
            if (a_null && b_null) cmp = 0;
            else if (a_null) cmp = nf ? -1 : 1;
            else cmp = nf ? 1 : -1;
        } else if (col->type == RAY_F64) {
            double va = ((double*)ray_data(col))[a];
            double vb = ((double*)ray_data(col))[b];
            if (va < vb) cmp = -1;
            else if (va > vb) cmp = 1;
        } else if (col->type == RAY_F32) {
            float va = ((float*)ray_data(col))[a];
            float vb = ((float*)ray_data(col))[b];
            if (va < vb) cmp = -1;
            else if (va > vb) cmp = 1;
        } else if (col->type == RAY_I64 || col->type == RAY_TIMESPAN || col->type == RAY_TIMESTAMP) {
            int64_t va = ((int64_t*)ray_data(col))[a];
            int64_t vb = ((int64_t*)ray_data(col))[b];
            if (va < vb) cmp = -1;
            else if (va > vb) cmp = 1;
        } else if (col->type == RAY_I32) {
            int32_t va = ((int32_t*)ray_data(col))[a];
            int32_t vb = ((int32_t*)ray_data(col))[b];
            if (va < vb) cmp = -1;
            else if (va > vb) cmp = 1;
        } else if (RAY_IS_SYM(col->type)) {
            /* Lex compare materializes strings: both ids are CELL DATA
             * of this column, so they resolve through ITS domain
             * (sym-domain Phase 2; runtime singleton delegates to
             * ray_sym_str — exact no-op pre-flip). */
            struct ray_sym_domain_s* dom = ray_sym_vec_domain(col);
            int64_t va = ray_read_sym(ray_data(col), a, col->type, col->attrs);
            int64_t vb = ray_read_sym(ray_data(col), b, col->type, col->attrs);
            ray_t* sa = ray_sym_domain_str(dom, va);
            ray_t* sb = ray_sym_domain_str(dom, vb);
            if (sa && sb) cmp = ray_str_cmp(sa, sb);
        } else if (col->type == RAY_I16) {
            int16_t va = ((int16_t*)ray_data(col))[a];
            int16_t vb = ((int16_t*)ray_data(col))[b];
            if (va < vb) cmp = -1;
            else if (va > vb) cmp = 1;
        } else if (col->type == RAY_BOOL || col->type == RAY_U8) {
            uint8_t va = ((uint8_t*)ray_data(col))[a];
            uint8_t vb = ((uint8_t*)ray_data(col))[b];
            if (va < vb) cmp = -1;
            else if (va > vb) cmp = 1;
        } else if (col->type == RAY_DATE || col->type == RAY_TIME) {
            int32_t va = ((int32_t*)ray_data(col))[a];
            int32_t vb = ((int32_t*)ray_data(col))[b];
            if (va < vb) cmp = -1;
            else if (va > vb) cmp = 1;
        } else if (col->type == RAY_GUID) {
            const uint8_t* base = (const uint8_t*)ray_data(col);
            cmp = memcmp(base + a * 16, base + b * 16, 16);
        } else if (col->type == RAY_STR) {
            const ray_str_t* elems;
            const char* pool;
            str_resolve(col, &elems, &pool);
            cmp = ray_str_t_cmp(&elems[a], pool, &elems[b], pool);
        }

        if (desc && !null_cmp) cmp = -cmp;
        if (cmp != 0) return cmp;
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * Small-array sort: introsort on (key, idx) pairs.
 *
 * For arrays ≤ RADIX_SORT_THRESHOLD, a single-pass encode + comparison sort
 * beats multi-pass radix sort.  Uses quicksort with median-of-3 pivot and
 * heapsort fallback (introsort) to guarantee O(n log n) worst case.
 * -------------------------------------------------------------------------- */

/* RADIX_SORT_THRESHOLD, SMALL_POOL_THRESHOLD defined in exec_internal.h */

/* Total-order comparison of (key, idx) pairs.  Equal keys break ties on the
 * carried index, which callers seed as the original iota (radix_encode_fn does
 * idx[i]=i).  Because those indices are unique, this is a strict total order
 * with no true ties, so the comparison sorts below — quicksort included —
 * produce the UNIQUE (key,idx)-ascending permutation: equal keys retain their
 * original storage order (a STABLE sort).  This matches the ≤64 merge-sort path
 * and the >4096 packed-radix path (both stable), so all three size regimes now
 * resolve equal-key ties identically.  The streaming asof carry relies on this:
 * `(last col) by:eq` over a time-pre-sorted qtab must pick the same tied row the
 * asof kernel's rightmost-<= binary search would. */
static inline bool key_lt(uint64_t ka, int64_t ia, uint64_t kb, int64_t ib) {
    return ka < kb || (ka == kb && ia < ib);
}

static void key_sift_down(uint64_t* keys, int64_t* idx, int64_t n, int64_t i) {
    for (;;) {
        int64_t largest = i, l = 2*i+1, r = 2*i+2;
        if (l < n && key_lt(keys[largest], idx[largest], keys[l], idx[l])) largest = l;
        if (r < n && key_lt(keys[largest], idx[largest], keys[r], idx[r])) largest = r;
        if (largest == i) return;
        uint64_t tk = keys[i]; keys[i] = keys[largest]; keys[largest] = tk;
        int64_t  ti = idx[i];  idx[i]  = idx[largest];  idx[largest]  = ti;
        i = largest;
    }
}

static void key_heapsort(uint64_t* keys, int64_t* idx, int64_t n) {
    for (int64_t i = n/2 - 1; i >= 0; i--)
        key_sift_down(keys, idx, n, i);
    for (int64_t i = n - 1; i > 0; i--) {
        uint64_t tk = keys[0]; keys[0] = keys[i]; keys[i] = tk;
        int64_t  ti = idx[0];  idx[0]  = idx[i];  idx[i]  = ti;
        key_sift_down(keys, idx, i, 0);
    }
}

static void key_insertion_sort(uint64_t* keys, int64_t* idx, int64_t n) {
    for (int64_t i = 1; i < n; i++) {
        uint64_t kk = keys[i];
        int64_t  ii = idx[i];
        int64_t j = i - 1;
        while (j >= 0 && key_lt(kk, ii, keys[j], idx[j])) {
            keys[j+1] = keys[j];
            idx[j+1]  = idx[j];
            j--;
        }
        keys[j+1] = kk;
        idx[j+1]  = ii;
    }
}

static void key_introsort_impl(uint64_t* keys, int64_t* idx,
                                 int64_t n, int depth) {
    while (n > 32) {
        if (depth == 0) {
            key_heapsort(keys, idx, n);
            return;
        }
        depth--;

        /* Median-of-3 pivot */
        int64_t mid = n / 2;
        uint64_t a = keys[0], b = keys[mid], c = keys[n-1];
        int64_t pi;
        if (a < b) pi = (b < c) ? mid : (a < c ? n-1 : 0);
        else       pi = (a < c) ? 0   : (b < c ? n-1 : mid);

        /* Move pivot to end */
        uint64_t pk = keys[pi]; keys[pi] = keys[n-1]; keys[n-1] = pk;
        int64_t  pv = idx[pi];  idx[pi]  = idx[n-1];  idx[n-1]  = pv;

        /* Partition */
        int64_t lo = 0;
        for (int64_t i = 0; i < n - 1; i++) {
            if (key_lt(keys[i], idx[i], pk, pv)) {
                uint64_t tk = keys[i]; keys[i] = keys[lo]; keys[lo] = tk;
                int64_t  ti = idx[i];  idx[i]  = idx[lo];  idx[lo]  = ti;
                lo++;
            }
        }
        keys[n-1] = keys[lo]; keys[lo] = pk;
        idx[n-1]  = idx[lo];  idx[lo]  = pv;

        /* Recurse on smaller partition, iterate on larger */
        if (lo < n - 1 - lo) {
            key_introsort_impl(keys, idx, lo, depth);
            keys += lo + 1; idx += lo + 1; n -= lo + 1;
        } else {
            key_introsort_impl(keys + lo + 1, idx + lo + 1, n - lo - 1, depth);
            n = lo;
        }
    }
    key_insertion_sort(keys, idx, n);
}

/* Sort (key, idx) pairs in-place by key.  O(n log n) guaranteed. */
void key_introsort(uint64_t* keys, int64_t* idx, int64_t n) {
    if (n <= 1) return;
    int depth = 0;
    for (int64_t nn = n; nn > 1; nn >>= 1) depth++;
    depth *= 2;
    key_introsort_impl(keys, idx, n, depth);
}

/* --------------------------------------------------------------------------
 * Adaptive pre-sort detection.
 *
 * Scans encoded keys to detect already-sorted and nearly-sorted data.
 * Returns a sortedness metric: fraction of out-of-order pairs [0.0, 1.0].
 *   0.0 = perfectly sorted → skip sort entirely
 *   small = nearly sorted → prefer comparison-based sort (adaptive mergesort)
 *   large = random → use radix sort
 * -------------------------------------------------------------------------- */

typedef struct {
    const uint64_t* keys;
    int64_t*        pw_unsorted; /* per-worker out-of-order count */
} sortedness_ctx_t;

/* Each worker counts out-of-order pairs in [start, end).
 * Also checks the boundary: keys[start-1] vs keys[start] (for start > 0). */
static void sortedness_fn(void* arg, uint32_t wid, int64_t start, int64_t end) {
    sortedness_ctx_t* c = (sortedness_ctx_t*)arg;
    const uint64_t* keys = c->keys;
    int64_t unsorted = 0;
    for (int64_t i = start + 1; i < end; i++) {
        if (keys[i] < keys[i - 1]) unsorted++;
    }
    /* a clamped dispatch's task spans several grains: the caller counts
     * every grain boundary pair, so this task's inner ones are taken back */
    const int64_t grain = RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS;
    if (RAY_UNLIKELY(end - start > grain))
        for (int64_t b = (start / grain + 1) * grain; b < end; b += grain)
            if (keys[b] < keys[b - 1]) unsorted--;
    c->pw_unsorted[wid] += unsorted;
}

/* Detect sortedness of encoded keys.  Returns fraction of out-of-order pairs.
 * If the result is 0.0, data is already sorted and sort can be skipped.
 * If < threshold (e.g. 0.05), comparison sort is faster than radix. */
double detect_sortedness(ray_pool_t* pool, const uint64_t* keys, int64_t n) {
    if (n <= 1) return 0.0;

    int64_t total_unsorted;
    if (pool && n > SMALL_POOL_THRESHOLD) {
        uint32_t nw = ray_pool_total_workers(pool);
        int64_t pw[nw];
        memset(pw, 0, (size_t)nw * sizeof(int64_t));
        sortedness_ctx_t ctx = { .keys = keys, .pw_unsorted = pw };
        ray_pool_dispatch(pool, sortedness_fn, &ctx, n);

        total_unsorted = 0;
        for (uint32_t t = 0; t < nw; t++)
            total_unsorted += pw[t];

        /* Check cross-task boundaries (each task starts at a TASK_GRAIN
         * boundary; the sortedness_fn only checks within [start+1, end)
         * so boundaries between adjacent tasks are missed). */
        int64_t grain = RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS;
        for (int64_t b = grain; b < n; b += grain) {
            if (keys[b] < keys[b - 1])
                total_unsorted++;
        }
    } else {
        total_unsorted = 0;
        for (int64_t i = 1; i < n; i++) {
            if (keys[i] < keys[i - 1]) total_unsorted++;
        }
    }

    return (double)total_unsorted / (double)(n - 1);
}

/* Threshold: if fewer than 5% of pairs are out of order, data is
 * "nearly sorted" and adaptive comparison sort beats radix. */
/* NEARLY_SORTED_FRAC, radix_key_bytes defined in exec_internal.h */

/* Scan encoded keys to compute actual significant byte count from data range.
 * Eliminates histogram passes for bytes that are uniform across all keys. */
typedef struct {
    const uint64_t* keys;
    uint64_t*       pw_or;   /* per-worker XOR-diff accumulator */
} key_range_ctx_t;

/* Every task diffs against keys[0], the same reference the serial path uses.
 * Diffing against the task's own first element only covers differences
 * INSIDE a task; a byte that changes only between tasks is then invisible
 * and the radix sort silently drops it. */
static void key_range_fn(void* arg, uint32_t wid, int64_t start, int64_t end) {
    key_range_ctx_t* c = (key_range_ctx_t*)arg;
    const uint64_t* keys = c->keys;
    uint64_t local_or = c->pw_or[wid];
    uint64_t first = keys[0];
    for (int64_t i = start; i < end; i++)
        local_or |= keys[i] ^ first;
    c->pw_or[wid] = local_or;
}

uint8_t compute_key_nbytes(ray_pool_t* pool, const uint64_t* keys,
                            int64_t n, uint8_t type_max) {
    if (n <= 1) return 1;
    uint64_t diff;
    if (pool && n > SMALL_POOL_THRESHOLD) {
        uint32_t nw = ray_pool_total_workers(pool);
        uint64_t pw_or[nw];
        memset(pw_or, 0, nw * sizeof(uint64_t));
        key_range_ctx_t ctx = { .keys = keys, .pw_or = pw_or };
        ray_pool_dispatch(pool, key_range_fn, &ctx, n);
        diff = 0;
        for (uint32_t w = 0; w < nw; w++) diff |= pw_or[w];
    } else {
        diff = 0;
        uint64_t first = keys[0];
        for (int64_t i = 1; i < n; i++)
            diff |= keys[i] ^ first;
    }
    uint8_t nb = 0;
    while (diff) { nb++; diff >>= 8; }
    if (nb < 1) nb = 1;
    return nb < type_max ? nb : type_max;
}

/* --------------------------------------------------------------------------
 * Parallel LSB radix sort (8-bit digits, 256 buckets)
 *
 * Used for single-key sorts on I64/F64/I32/SYM/TIMESTAMP columns,
 * and composite-key sorts where all keys are integer types with total
 * bit width <= 64.
 *
 * Three phases per byte:
 *   1. Parallel histogram — each task counts byte occurrences in its range
 *   2. Sequential prefix-sum — compute per-task scatter offsets
 *   3. Parallel scatter — write elements to sorted positions
 *
 * Byte-skip: after histogram, if all elements share the same byte value,
 * skip that pass entirely.  Critical for small-range integers where most
 * upper bytes are identical.
 * -------------------------------------------------------------------------- */

/* radix_pass_ctx_t defined in exec_internal.h */

/* Pass 1: histogram — each task counts byte values in its fixed range */
static void radix_hist_fn(void* arg, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    radix_pass_ctx_t* c = (radix_pass_ctx_t*)arg;
    int64_t task = start; /* dispatch_n: [task, task+1) */

    /* Zero histogram slice BEFORE early return — empty tasks must still
     * clear their slice so the prefix-sum sees zeros, not garbage. */
    uint32_t* h = c->hist + task * 256;
    memset(h, 0, 256 * sizeof(uint32_t));

    int64_t chunk = (c->n + c->n_tasks - 1) / c->n_tasks;
    int64_t lo = task * chunk;
    int64_t hi = lo + chunk;
    if (hi > c->n) hi = c->n;
    if (lo >= hi) return;

    const uint64_t* keys = c->keys;
    uint8_t shift = c->shift;
    for (int64_t i = lo; i < hi; i++)
        h[(keys[i] >> shift) & 0xFF]++;
}

/* Pass 3: scatter with software write-combining (SWC).
 * Buffers entries per bucket before flushing, converting random writes
 * into sequential bursts that are friendlier to the cache hierarchy. */
#define SWC_N 8  /* entries per bucket buffer; 8*8=64B per bucket = 32KB total */
static void radix_scatter_fn(void* arg, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    radix_pass_ctx_t* c = (radix_pass_ctx_t*)arg;
    int64_t task = start;

    int64_t chunk = (c->n + c->n_tasks - 1) / c->n_tasks;
    int64_t lo = task * chunk;
    int64_t hi = lo + chunk;
    if (hi > c->n) hi = c->n;
    if (lo >= hi) return;

    int64_t* off = c->offsets + task * 256;
    const uint64_t* k_in = c->keys;
    const int64_t*  i_in = c->idx;
    uint64_t* k_out = c->keys_out;
    int64_t*  i_out = c->idx_out;
    uint8_t shift = c->shift;

    /* SWC buffers: separate key/idx arrays to match output layout */
    uint64_t kbuf[256][SWC_N];
    int64_t  ibuf[256][SWC_N];
    uint8_t  bcnt[256];
    memset(bcnt, 0, 256);

    for (int64_t i = lo; i < hi; i++) {
        uint8_t byte = (k_in[i] >> shift) & 0xFF;
        uint8_t bp = bcnt[byte];
        kbuf[byte][bp] = k_in[i];
        ibuf[byte][bp] = i_in[i];
        if (++bp == SWC_N) {
            int64_t pos = off[byte];
            memcpy(&k_out[pos], kbuf[byte], SWC_N * sizeof(uint64_t));
            memcpy(&i_out[pos], ibuf[byte], SWC_N * sizeof(int64_t));
            off[byte] = pos + SWC_N;
            bp = 0;
        }
        bcnt[byte] = bp;
    }

    /* Flush remaining entries */
    for (int b = 0; b < 256; b++) {
        int64_t pos = off[b];
        for (uint8_t j = 0; j < bcnt[b]; j++) {
            k_out[pos + j] = kbuf[b][j];
            i_out[pos + j] = ibuf[b][j];
        }
        off[b] = pos + bcnt[b];
    }
}
#undef SWC_N

/* Run radix sort on pre-encoded uint64_t keys + int64_t indices.
 * n_bytes limits the number of byte passes (1..8) based on key width.
 * Returns pointer to the final sorted index array (either `indices` or
 * `idx_tmp`).  Caller must keep both alive until done reading indices
 * (the result may point into idx_tmp if an odd number of passes executed).
 * If sorted_keys_out is non-NULL, stores the pointer to the final sorted
 * keys buffer (either `keys` or `keys_tmp`).
 * Returns NULL on failure. */
int64_t* radix_sort_run(ray_pool_t* pool,
                                uint64_t* keys, int64_t* indices,
                                uint64_t* keys_tmp, int64_t* idx_tmp,
                                int64_t n, uint8_t n_bytes,
                                uint64_t** sorted_keys_out) {
    uint32_t n_tasks = pool ? ray_pool_total_workers(pool) : 1;
    if (n_tasks < 1) n_tasks = 1;

    ray_t *hist_hdr = NULL, *off_hdr = NULL;
    uint32_t* hist = (uint32_t*)scratch_alloc(&hist_hdr,
                        (size_t)n_tasks * 256 * sizeof(uint32_t));
    int64_t* offsets = (int64_t*)scratch_alloc(&off_hdr,
                        (size_t)n_tasks * 256 * sizeof(int64_t));
    if (!hist || !offsets) {
        scratch_free(hist_hdr); scratch_free(off_hdr);
        return NULL;
    }

    uint64_t* src_k = keys,     *dst_k = keys_tmp;
    int64_t*  src_i = indices,   *dst_i = idx_tmp;

    for (uint8_t bp = 0; bp < n_bytes; bp++) {
        uint8_t shift = bp * 8;

        radix_pass_ctx_t ctx = {
            .keys = src_k, .idx = src_i,
            .keys_out = dst_k, .idx_out = dst_i,
            .n = n, .shift = shift, .n_tasks = n_tasks,
            .hist = hist, .offsets = offsets,
        };

        /* Pass 1: parallel histogram */
        if (pool && n_tasks > 1)
            ray_pool_dispatch_n(pool, radix_hist_fn, &ctx, n_tasks);
        else
            radix_hist_fn(&ctx, 0, 0, 1);

        /* Check uniformity via global histogram */
        bool uniform = false;
        for (int b = 0; b < 256; b++) {
            uint32_t total = 0;
            for (uint32_t t = 0; t < n_tasks; t++)
                total += hist[t * 256 + b];
            if (total == (uint32_t)n) { uniform = true; break; }
        }
        if (uniform) continue; /* all same byte — skip this pass */

        /* Pass 2: prefix sum → per-task scatter offsets */
        int64_t running = 0;
        for (int b = 0; b < 256; b++) {
            for (uint32_t t = 0; t < n_tasks; t++) {
                offsets[t * 256 + b] = running;
                running += hist[t * 256 + b];
            }
        }

        /* Pass 3: parallel scatter */
        if (pool && n_tasks > 1)
            ray_pool_dispatch_n(pool, radix_scatter_fn, &ctx, n_tasks);
        else
            radix_scatter_fn(&ctx, 0, 0, 1);

        /* Swap double-buffer pointers */
        uint64_t* tk = src_k; src_k = dst_k; dst_k = tk;
        int64_t*  ti = src_i; src_i = dst_i; dst_i = ti;
    }

    scratch_free(hist_hdr);
    scratch_free(off_hdr);
    if (sorted_keys_out) *sorted_keys_out = src_k;
    return src_i;  /* pointer to final sorted indices */
}

/* ============================================================================
 * Packed radix sort — key+index in a single uint64_t
 *
 * When key_nbytes * 8 + index_bits ≤ 64, we pack the encoded key and the
 * row index into one uint64_t:
 *   packed[i] = encoded_key[i] | ((uint64_t)i << idx_shift)
 *
 * Radix sort then moves ONE 8-byte value per element per pass instead of
 * TWO 8-byte values (key + index).  This halves all memory traffic:
 *   - SWC buffer: 16KB instead of 32KB (fits better in L1)
 *   - Scatter writes: 8B instead of 16B per element
 *   - Total traffic per pass: n×8B instead of n×16B
 *
 * After sorting, indices are extracted: idx = packed >> idx_shift
 * ============================================================================ */

/* Packed scatter: single-array SWC scatter, no separate index array. */
#define PSWC_N 8
static void packed_scatter_fn(void* arg, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    radix_pass_ctx_t* c = (radix_pass_ctx_t*)arg;
    int64_t task = start;

    int64_t chunk = (c->n + c->n_tasks - 1) / c->n_tasks;
    int64_t lo = task * chunk;
    int64_t hi = lo + chunk;
    if (hi > c->n) hi = c->n;
    if (lo >= hi) return;

    int64_t* off = c->offsets + task * 256;
    const uint64_t* in  = c->keys;
    uint64_t*       out = c->keys_out;
    uint8_t shift = c->shift;

    /* Single SWC buffer: 256 × 8 × 8B = 16KB — fits in L1 */
    uint64_t buf[256][PSWC_N];
    uint8_t  bcnt[256];
    memset(bcnt, 0, 256);

    for (int64_t i = lo; i < hi; i++) {
        uint8_t byte = (in[i] >> shift) & 0xFF;
        uint8_t bp = bcnt[byte];
        buf[byte][bp] = in[i];
        if (++bp == PSWC_N) {
            int64_t pos = off[byte];
            memcpy(&out[pos], buf[byte], PSWC_N * sizeof(uint64_t));
            off[byte] = pos + PSWC_N;
            bp = 0;
        }
        bcnt[byte] = bp;
    }

    /* Flush remaining entries */
    for (int b = 0; b < 256; b++) {
        int64_t pos = off[b];
        for (uint8_t j = 0; j < bcnt[b]; j++)
            out[pos + j] = buf[b][j];
        off[b] = pos + bcnt[b];
    }
}
#undef PSWC_N

/* Packed radix sort: sorts an array of packed (key|index) uint64_t values.
 * Sorts by bytes lo_byte to hi_byte-1 (the key bytes).
 * Returns pointer to final sorted array (data or tmp). */
uint64_t* packed_radix_sort_run(ray_pool_t* pool,
                                         uint64_t* data, uint64_t* tmp,
                                         int64_t n, uint8_t n_bytes) {
    uint32_t n_tasks = pool ? ray_pool_total_workers(pool) : 1;
    if (n_tasks < 1) n_tasks = 1;

    ray_t *hist_hdr = NULL, *off_hdr = NULL;
    uint32_t* hist = (uint32_t*)scratch_alloc(&hist_hdr,
                        (size_t)n_tasks * 256 * sizeof(uint32_t));
    int64_t* offsets = (int64_t*)scratch_alloc(&off_hdr,
                        (size_t)n_tasks * 256 * sizeof(int64_t));
    if (!hist || !offsets) {
        scratch_free(hist_hdr); scratch_free(off_hdr);
        return NULL;
    }

    uint64_t* src = data, *dst = tmp;

    for (uint8_t bp = 0; bp < n_bytes; bp++) {
        uint8_t shift = bp * 8;

        /* Reuse radix_pass_ctx_t — only .keys and .keys_out are used
         * by radix_hist_fn and packed_scatter_fn. */
        radix_pass_ctx_t ctx = {
            .keys = src, .keys_out = dst,
            .n = n, .shift = shift, .n_tasks = n_tasks,
            .hist = hist, .offsets = offsets,
        };

        /* Pass 1: parallel histogram (reuses existing radix_hist_fn) */
        if (pool && n_tasks > 1)
            ray_pool_dispatch_n(pool, radix_hist_fn, &ctx, n_tasks);
        else
            radix_hist_fn(&ctx, 0, 0, 1);

        /* Check uniformity */
        bool uniform = false;
        for (int b = 0; b < 256; b++) {
            uint32_t total = 0;
            for (uint32_t t = 0; t < n_tasks; t++)
                total += hist[t * 256 + b];
            if (total == (uint32_t)n) { uniform = true; break; }
        }
        if (uniform) continue;

        /* Pass 2: prefix sum */
        int64_t running = 0;
        for (int b = 0; b < 256; b++) {
            for (uint32_t t = 0; t < n_tasks; t++) {
                offsets[t * 256 + b] = running;
                running += hist[t * 256 + b];
            }
        }

        /* Pass 3: packed scatter (half the traffic of dual-array scatter) */
        if (pool && n_tasks > 1)
            ray_pool_dispatch_n(pool, packed_scatter_fn, &ctx, n_tasks);
        else
            packed_scatter_fn(&ctx, 0, 0, 1);

        uint64_t* t2 = src; src = dst; dst = t2;
    }

    scratch_free(hist_hdr);
    scratch_free(off_hdr);
    return src;
}

/* Fused pack + sortedness detection for packed radix sort.
 * Packs keys[i] |= (i << key_bits) in-place while counting:
 *   - forward inversions (keys[i] < keys[i-1]) → unsorted
 *   - reverse inversions (keys[i] > keys[i-1]) → not_reverse
 * If unsorted==0: already sorted. If not_reverse==0: reverse-sorted. */
typedef struct {
    uint64_t* keys;
    uint8_t   key_bits;
    uint64_t  key_mask;       /* mask for significant key bytes */
    int64_t*  pw_unsorted;    /* count of forward inversions */
    int64_t*  pw_not_reverse; /* count of strict ascending pairs */
    int64_t*  pw_equal;       /* count of equal neighbours (ties) */
} packed_detect_ctx_t;

static void packed_detect_fn(void* arg, uint32_t wid,
                              int64_t start, int64_t end) {
    packed_detect_ctx_t* c = (packed_detect_ctx_t*)arg;
    uint64_t* k = c->keys;
    uint8_t kb = c->key_bits;
    uint64_t km = c->key_mask;
    int64_t unsorted = 0, not_rev = 0, equal = 0;
    /* Only compare within this task while keys are packed in place. The
     * coordinator checks cross-task pairs after dispatch has joined. Reading
     * k[start - 1] here would race with the preceding task's packed store. */
    uint64_t prev = 0;
    for (int64_t i = start; i < end; i++) {
        uint64_t cur = k[i] & km;  /* mask to significant bytes */
        if (i > start) {
            if (cur < prev) unsorted++;
            else if (cur > prev) not_rev++;
            else equal++;
        }
        /* Pack: significant key bits | (index << key_bits) */
        k[i] = cur | ((uint64_t)i << kb);
        prev = cur;
    }
    c->pw_unsorted[wid] += unsorted;
    c->pw_not_reverse[wid] += not_rev;
    c->pw_equal[wid] += equal;
}

/* Parallel unpack: extract indices (and optionally sorted keys) from
 * packed values after packed radix sort. */
typedef struct {
    const uint64_t* sorted;
    int64_t*        indices;
    uint64_t*       keys_out;
    uint8_t         key_bits;
    uint64_t        idx_mask;
    uint64_t        key_mask;
    bool            extract_keys;
} packed_unpack_ctx_t;

static void packed_unpack_fn(void* arg, uint32_t wid,
                              int64_t start, int64_t end) {
    (void)wid;
    packed_unpack_ctx_t* c = (packed_unpack_ctx_t*)arg;
    for (int64_t i = start; i < end; i++) {
        uint64_t v = c->sorted[i];
        c->indices[i] = (int64_t)((v >> c->key_bits) & c->idx_mask);
        if (c->extract_keys)
            c->keys_out[i] = v & c->key_mask;
    }
}

/* ============================================================================
 * MSD+LSB hybrid radix sort
 *
 * First pass: MSD partition by the most significant non-uniform byte.
 * Creates up to 256 buckets, each small enough to fit in L2 cache.
 * Subsequent passes: LSB radix sort within each bucket (in-cache, fast).
 *
 * For 10M I64 values with 3 significant bytes:
 *   LSB: 3 full passes over 160MB (keys+indices) = ~960MB random traffic
 *   MSD+LSB: 1 full pass + 256 × 2 in-cache passes ≈ ~400MB random + ~5ms in-cache
 *
 * Cache behavior: after the first MSD partition, each bucket (10M/256 ≈ 39K
 * elements ≈ 625KB) fits in L2.  Subsequent passes operate entirely within
 * cache, making them effectively free compared to the first pass.
 * ============================================================================ */

/* Per-bucket LSB radix sort (non-parallel, for cache-resident data).
 * No SWC needed since data fits in L2/L1 cache. */
static int64_t* bucket_lsb_sort(uint64_t* keys, int64_t* idx,
                                  uint64_t* ktmp, int64_t* itmp,
                                  int64_t n, uint8_t n_bytes) {
    if (n <= 64) {
        key_introsort(keys, idx, n);
        return idx;
    }

    uint64_t* src_k = keys, *dst_k = ktmp;
    int64_t*  src_i = idx,  *dst_i = itmp;

    for (uint8_t bp = 0; bp < n_bytes; bp++) {
        uint8_t shift = bp * 8;

        uint32_t hist[256];
        memset(hist, 0, sizeof(hist));
        for (int64_t i = 0; i < n; i++)
            hist[(src_k[i] >> shift) & 0xFF]++;

        /* Check uniformity — skip this byte if all values share the same digit */
        bool uniform = false;
        for (int b = 0; b < 256; b++) {
            if (hist[b] == (uint32_t)n) { uniform = true; break; }
        }
        if (uniform) continue;

        /* Prefix sum */
        int64_t off[256];
        off[0] = 0;
        for (int b = 1; b < 256; b++)
            off[b] = off[b-1] + (int64_t)hist[b-1];

        /* Scatter (no SWC — data is cache-resident) */
        for (int64_t i = 0; i < n; i++) {
            uint8_t byte = (src_k[i] >> shift) & 0xFF;
            int64_t pos = off[byte]++;
            dst_k[pos] = src_k[i];
            dst_i[pos] = src_i[i];
        }

        uint64_t* tk = src_k; src_k = dst_k; dst_k = tk;
        int64_t*  ti = src_i; src_i = dst_i; dst_i = ti;
    }

    return src_i;
}

/* Context for parallel per-bucket sorting after MSD partition */
typedef struct {
    uint64_t*  data_k;          /* MSD output: partitioned keys */
    int64_t*   data_i;          /* MSD output: partitioned indices */
    uint64_t*  tmp_k;           /* scratch (MSD input buffer, now free) */
    int64_t*   tmp_i;
    int64_t    bucket_offsets[257]; /* prefix-sum of bucket sizes */
    uint8_t    n_bytes;            /* remaining bytes to sort per bucket */
} msd_bucket_ctx_t;

static void msd_bucket_sort_fn(void* arg, uint32_t wid,
                                 int64_t start, int64_t end) {
    (void)wid;
    msd_bucket_ctx_t* c = (msd_bucket_ctx_t*)arg;

    for (int64_t b = start; b < end; b++) {
        int64_t off = c->bucket_offsets[b];
        int64_t cnt = c->bucket_offsets[b + 1] - off;
        if (cnt <= 1) continue;

        int64_t* sorted = bucket_lsb_sort(
            c->data_k + off, c->data_i + off,
            c->tmp_k  + off, c->tmp_i  + off,
            cnt, c->n_bytes);

        /* Ensure result is in the canonical buffer (data_k/data_i).
         * bucket_lsb_sort may leave result in the scratch buffer if an
         * odd number of scatter passes executed. */
        if (sorted != c->data_i + off) {
            memcpy(c->data_k + off, c->tmp_k + off,
                   (size_t)cnt * sizeof(uint64_t));
            memcpy(c->data_i + off, c->tmp_i + off,
                   (size_t)cnt * sizeof(int64_t));
        }
    }
}

/* MSD+LSB hybrid radix sort.
 * Returns pointer to final sorted indices (always idx_tmp).
 * If sorted_keys_out is non-NULL, stores sorted keys pointer (always keys_tmp).
 * Falls back to LSB radix sort for small arrays or single-byte keys. */
int64_t* msd_radix_sort_run(ray_pool_t* pool,
                                     uint64_t* keys, int64_t* indices,
                                     uint64_t* keys_tmp, int64_t* idx_tmp,
                                     int64_t n, uint8_t n_bytes,
                                     uint64_t** sorted_keys_out) {
    /* MSD is beneficial when:
     * (1) Many significant bytes (≥4) — saving 1 of 4+ LSB passes is worth it.
     * (2) Data is large enough that full passes dominate over MSD overhead.
     * (3) Average bucket fits in L2 cache (~256KB = 16K elements × 16B).
     * For ≤3 byte keys, LSB radix with range-adaptive byte skip is already fast
     * and MSD adds partitioning + dispatch overhead without enough payoff. */
    /* MSD adds partitioning + dispatch overhead that only pays off for
     * very wide keys (≥6 bytes) where saving multiple LSB passes matters.
     * For typical data (≤5 bytes after range analysis), LSB with SWC is faster. */
    if (n_bytes <= 5 || n <= 1000000) {
        return radix_sort_run(pool, keys, indices, keys_tmp, idx_tmp,
                               n, n_bytes, sorted_keys_out);
    }

    uint32_t n_tasks = pool ? ray_pool_total_workers(pool) : 1;
    if (n_tasks < 1) n_tasks = 1;

    /* Allocate histogram and offsets for MSD pass */
    ray_t *hist_hdr = NULL, *off_hdr = NULL;
    uint32_t* hist = (uint32_t*)scratch_alloc(&hist_hdr,
                        (size_t)n_tasks * 256 * sizeof(uint32_t));
    int64_t* offsets = (int64_t*)scratch_alloc(&off_hdr,
                        (size_t)n_tasks * 256 * sizeof(int64_t));
    if (!hist || !offsets) {
        scratch_free(hist_hdr); scratch_free(off_hdr);
        return radix_sort_run(pool, keys, indices, keys_tmp, idx_tmp,
                               n, n_bytes, sorted_keys_out);
    }

    /* MSD pass: partition by the most significant non-uniform byte */
    uint8_t msd_byte = n_bytes - 1;
    uint8_t shift = msd_byte * 8;

    radix_pass_ctx_t ctx = {
        .keys = keys, .idx = indices,
        .keys_out = keys_tmp, .idx_out = idx_tmp,
        .n = n, .shift = shift, .n_tasks = n_tasks,
        .hist = hist, .offsets = offsets,
    };

    /* Pass 1: parallel histogram */
    if (pool && n_tasks > 1)
        ray_pool_dispatch_n(pool, radix_hist_fn, &ctx, n_tasks);
    else
        radix_hist_fn(&ctx, 0, 0, 1);

    /* Check uniformity */
    bool uniform = false;
    for (int b = 0; b < 256; b++) {
        uint32_t total = 0;
        for (uint32_t t = 0; t < n_tasks; t++)
            total += hist[t * 256 + b];
        if (total == (uint32_t)n) { uniform = true; break; }
    }

    if (uniform) {
        /* All keys share the same MSB — skip this byte, try next */
        scratch_free(hist_hdr); scratch_free(off_hdr);
        return msd_radix_sort_run(pool, keys, indices, keys_tmp, idx_tmp,
                                    n, n_bytes - 1, sorted_keys_out);
    }

    /* Pass 2: prefix sum → per-task scatter offsets + bucket boundaries */
    int64_t bucket_offsets[257];
    {
        int64_t running = 0;
        for (int b = 0; b < 256; b++) {
            bucket_offsets[b] = running;
            for (uint32_t t = 0; t < n_tasks; t++) {
                offsets[t * 256 + b] = running;
                running += hist[t * 256 + b];
            }
        }
        bucket_offsets[256] = running;
    }

    /* Pass 3: parallel scatter with SWC */
    if (pool && n_tasks > 1)
        ray_pool_dispatch_n(pool, radix_scatter_fn, &ctx, n_tasks);
    else
        radix_scatter_fn(&ctx, 0, 0, 1);

    scratch_free(hist_hdr);
    scratch_free(off_hdr);

    /* Data is now in keys_tmp/idx_tmp, partitioned by MSB.
     * Sort each bucket independently using the remaining bytes.
     * Use keys/indices as scratch (MSD input, now free to reuse). */
    uint8_t remaining_bytes = msd_byte; /* bytes 0..msd_byte-1 */

    msd_bucket_ctx_t bctx = {
        .data_k = keys_tmp, .data_i = idx_tmp,
        .tmp_k  = keys,     .tmp_i  = indices,
        .n_bytes = remaining_bytes,
    };
    memcpy(bctx.bucket_offsets, bucket_offsets, sizeof(bucket_offsets));

    if (pool)
        ray_pool_dispatch_n(pool, msd_bucket_sort_fn, &bctx, 256);
    else
        msd_bucket_sort_fn(&bctx, 0, 0, 256);

    /* Result is always in keys_tmp/idx_tmp */
    if (sorted_keys_out) *sorted_keys_out = keys_tmp;
    return idx_tmp;
}

/* radix_encode_ctx_t defined in exec_internal.h */

void radix_encode_fn(void* arg, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    radix_encode_ctx_t* c = (radix_encode_ctx_t*)arg;

    /* Fused iota: initialize index array alongside key encoding */
    if (c->indices) {
        int64_t* idx = c->indices;
        for (int64_t i = start; i < end; i++) idx[i] = i;
    }

    if (c->n_keys <= 1) {
        /* Single-key fast path */
        switch (c->type) {
        case RAY_I64: case RAY_TIMESPAN: case RAY_TIMESTAMP: {
            const int64_t* d = (const int64_t*)c->data;
            bool has_nulls = c->col && ray_vec_may_have_nulls(c->col);
            bool nf = c->nulls_first;
            bool desc = c->desc;
            /* Null key: nf=true→sort first, nf=false→sort last.
             * For ASC  NULLS FIRST → e=0            (smallest)
             * For ASC  NULLS LAST  → e=UINT64_MAX   (largest)
             * For DESC NULLS FIRST → e=UINT64_MAX   (~e=0, smallest after flip)
             * For DESC NULLS LAST  → e=0            (~e=UINT64_MAX, largest after flip) */
            uint64_t null_e = (nf ^ desc) ? 0 : UINT64_MAX;
            /* Hoist has_nulls × desc into 4 specialised tight loops. */
            if (desc && has_nulls) {
                for (int64_t i = start; i < end; i++) {
                    if (ray_vec_is_null(c->col, i)) c->keys[i] = ~null_e;
                    else c->keys[i] = ~((uint64_t)d[i] ^ ((uint64_t)1 << 63));
                }
            } else if (desc) {
                for (int64_t i = start; i < end; i++)
                    c->keys[i] = ~((uint64_t)d[i] ^ ((uint64_t)1 << 63));
            } else if (has_nulls) {
                for (int64_t i = start; i < end; i++) {
                    if (ray_vec_is_null(c->col, i)) c->keys[i] = null_e;
                    else c->keys[i] = (uint64_t)d[i] ^ ((uint64_t)1 << 63);
                }
            } else {
                for (int64_t i = start; i < end; i++)
                    c->keys[i] = (uint64_t)d[i] ^ ((uint64_t)1 << 63);
            }
            break;
        }
        case RAY_F64: {
            const double* d = (const double*)c->data;
            bool nf   = c->nulls_first;
            bool desc = c->desc;
            /* NaN override: encode NaN so it sorts first or last.
             * For ASC  NULLS FIRST → e=0            (smallest key)
             * For ASC  NULLS LAST  → e=UINT64_MAX   (largest key)
             * For DESC NULLS FIRST → e=UINT64_MAX   (~e=0, smallest)
             * For DESC NULLS LAST  → e=0            (~e=UINT64_MAX, largest)
             * Pattern: e = (nf ^ desc) ? 0 : UINT64_MAX */
            uint64_t nan_e = (nf ^ desc) ? 0 : UINT64_MAX;
            for (int64_t i = start; i < end; i++) {
                uint64_t bits;
                memcpy(&bits, &d[i], 8);
                /* NaN: exponent all-1s (0x7FF) and mantissa non-zero */
                if ((bits & 0x7FF0000000000000ULL) == 0x7FF0000000000000ULL &&
                    (bits & 0x000FFFFFFFFFFFFFULL)) {
                    c->keys[i] = desc ? ~nan_e : nan_e;
                } else {
                    uint64_t mask = -(bits >> 63) | ((uint64_t)1 << 63);
                    uint64_t e = bits ^ mask;
                    c->keys[i] = desc ? ~e : e;
                }
            }
            break;
        }
        case RAY_F32: {
            const float* d = (const float*)c->data;
            bool nf   = c->nulls_first;
            bool desc = c->desc;
            uint32_t nan_e = (nf ^ desc) ? 0U : UINT32_MAX;
            for (int64_t i = start; i < end; i++) {
                uint32_t bits;
                memcpy(&bits, &d[i], 4);
                uint32_t e;
                if ((bits & 0x7F800000U) == 0x7F800000U &&
                    (bits & 0x007FFFFFU)) {
                    e = nan_e;
                } else {
                    uint32_t mask = -(bits >> 31) | ((uint32_t)1 << 31);
                    e = bits ^ mask;
                }
                c->keys[i] = desc ? (uint64_t)(~e) : (uint64_t)e;
            }
            break;
        }
        case RAY_I32: case RAY_DATE: case RAY_TIME: {
            const int32_t* d = (const int32_t*)c->data;
            bool has_nulls = c->col && ray_vec_may_have_nulls(c->col);
            bool nf = c->nulls_first;
            bool desc = c->desc;
            uint64_t null_e = (nf ^ desc) ? 0 : UINT64_MAX;
            /* Hoist has_nulls × desc into 4 specialised tight loops. */
            if (desc && has_nulls) {
                for (int64_t i = start; i < end; i++) {
                    if (ray_vec_is_null(c->col, i)) c->keys[i] = ~null_e;
                    else c->keys[i] = ~((uint64_t)((uint32_t)d[i] ^ ((uint32_t)1 << 31)));
                }
            } else if (desc) {
                for (int64_t i = start; i < end; i++)
                    c->keys[i] = ~((uint64_t)((uint32_t)d[i] ^ ((uint32_t)1 << 31)));
            } else if (has_nulls) {
                for (int64_t i = start; i < end; i++) {
                    if (ray_vec_is_null(c->col, i)) c->keys[i] = null_e;
                    else c->keys[i] = (uint64_t)((uint32_t)d[i] ^ ((uint32_t)1 << 31));
                }
            } else {
                for (int64_t i = start; i < end; i++)
                    c->keys[i] = (uint64_t)((uint32_t)d[i] ^ ((uint32_t)1 << 31));
            }
            break;
        }
        case RAY_SYM: {
            const ray_sym_rank_t* rank = c->enum_rank;
            if (c->desc) {
                for (int64_t i = start; i < end; i++) {
                    uint32_t raw = (uint32_t)ray_read_sym(c->data, i, c->type, c->col_attrs);
                    c->keys[i] = ~(uint64_t)ray_sym_rank_of(rank, raw);
                }
            } else {
                for (int64_t i = start; i < end; i++) {
                    uint32_t raw = (uint32_t)ray_read_sym(c->data, i, c->type, c->col_attrs);
                    c->keys[i] = (uint64_t)ray_sym_rank_of(rank, raw);
                }
            }
            break;
        }
        case RAY_I16: {
            const int16_t* d = (const int16_t*)c->data;
            bool has_nulls = c->col && ray_vec_may_have_nulls(c->col);
            bool nf = c->nulls_first;
            bool desc = c->desc;
            if (has_nulls) {
                /* Shift non-null encoded values up by 1 so the null
                 * sentinel sits outside the [1, 0x10000] data range and
                 * cannot tie with INT16_MIN or INT16_MAX.  Costs one
                 * extra radix-byte pass; sort_indices_ex bumps
                 * key_nbytes_max accordingly. */
                uint64_t null_e = (nf ^ desc) ? 0 : 0x10001ULL;
                if (desc) {
                    for (int64_t i = start; i < end; i++) {
                        if (ray_vec_is_null(c->col, i)) c->keys[i] = ~null_e;
                        else c->keys[i] = ~((uint64_t)((uint16_t)d[i] ^ ((uint16_t)1 << 15)) + 1);
                    }
                } else {
                    for (int64_t i = start; i < end; i++) {
                        if (ray_vec_is_null(c->col, i)) c->keys[i] = null_e;
                        else c->keys[i] = (uint64_t)((uint16_t)d[i] ^ ((uint16_t)1 << 15)) + 1;
                    }
                }
            } else if (desc) {
                for (int64_t i = start; i < end; i++)
                    c->keys[i] = ~((uint64_t)((uint16_t)d[i] ^ ((uint16_t)1 << 15)));
            } else {
                for (int64_t i = start; i < end; i++)
                    c->keys[i] = (uint64_t)((uint16_t)d[i] ^ ((uint16_t)1 << 15));
            }
            break;
        }
        case RAY_BOOL: case RAY_U8: {
            const uint8_t* d = (const uint8_t*)c->data;
            bool has_nulls = c->col && ray_vec_may_have_nulls(c->col);
            bool nf = c->nulls_first;
            bool desc = c->desc;
            if (has_nulls) {
                /* Shift non-null encoded values up by 1; null sentinel
                 * lives at 0 (NF) or 0x101 (NL), beyond every U8/BOOL
                 * data value. */
                uint64_t null_e = (nf ^ desc) ? 0 : 0x101ULL;
                if (desc) {
                    for (int64_t i = start; i < end; i++) {
                        if (ray_vec_is_null(c->col, i)) c->keys[i] = ~null_e;
                        else c->keys[i] = ~((uint64_t)d[i] + 1);
                    }
                } else {
                    for (int64_t i = start; i < end; i++) {
                        if (ray_vec_is_null(c->col, i)) c->keys[i] = null_e;
                        else c->keys[i] = (uint64_t)d[i] + 1;
                    }
                }
            } else if (desc) {
                for (int64_t i = start; i < end; i++)
                    c->keys[i] = ~(uint64_t)d[i];
            } else {
                for (int64_t i = start; i < end; i++)
                    c->keys[i] = (uint64_t)d[i];
            }
            break;
        }
        }
    } else {
        /* Composite-key encoding */
        for (int64_t i = start; i < end; i++) {
            uint64_t composite = 0;
            for (uint32_t k = 0; k < c->n_keys; k++) {
                ray_t* col = c->vecs[k];
                int64_t val;
                if (c->enum_ranks[k]) {
                    uint32_t raw = (uint32_t)ray_read_sym(ray_data(col), i, col->type, col->attrs);
                    val = (int64_t)ray_sym_rank_of(c->enum_ranks[k], raw);
                } else if (col->type == RAY_I64 || col->type == RAY_TIMESPAN || col->type == RAY_TIMESTAMP) {
                    val = ((const int64_t*)ray_data(col))[i];
                } else if (col->type == RAY_F64) {
                    double x = ((const double*)ray_data(col))[i];
                    val = radix_f64_is_null(x) ? c->mins[k] : radix_f64_ord(x);
                } else if (col->type == RAY_I32 || col->type == RAY_DATE || col->type == RAY_TIME) {
                    val = (int64_t)((const int32_t*)ray_data(col))[i];
                } else if (col->type == RAY_I16) {
                    val = (int64_t)((const int16_t*)ray_data(col))[i];
                } else if (col->type == RAY_BOOL || col->type == RAY_U8) {
                    val = (int64_t)((const uint8_t*)ray_data(col))[i];
                } else {
                    val = 0;
                }
                uint64_t part = (uint64_t)val - (uint64_t)c->mins[k];
                if (c->descs[k]) part = (uint64_t)c->ranges[k] - part;
                composite |= part << c->bit_shifts[k];
            }
            c->keys[i] = composite;
        }
    }
}

/* ============================================================================
 * Adaptive string sort (single-key RAY_STR)
 *
 * Pipeline:
 *   1. Null partition — move nulls to sorted_idx[n_live..nrows).
 *   2. Probe — one linear pass over the non-null range computes
 *        • max_len                     (→ key width)
 *        • run_count / run_all_asc/desc (→ pre-sorted short-circuit)
 *        • card_estimate on the first 1024 rows via an exact hashset
 *                                      (future-facing; unused today)
 *      Every downstream decision is taken from these runtime numbers —
 *      nothing in this file branches on "we know the bench is str8".
 *   3. Single-run short-circuit — if the probe reports one monotone
 *      run across the entire non-null range, we're done: copy (or
 *      reverse, for DESC × ASC mismatch) and skip sorting entirely.
 *      This is the vergesort trivial case; the general multi-run
 *      merge path is scoped for a follow-up.
 *   4. Key materialization — pack each non-null string into a record
 *        struct { uint64_t parts[parts]; uint32_t row; uint32_t len; }
 *      where parts = min(4, ceil(max_len/8)) and each part holds 8
 *      bytes of the string byte-swapped into big-endian u64 form, so
 *      raw u64 comparison == lex comparison.  One sequential pass
 *      over the input, zero per-byte function calls downstream.
 *   5. American-Flag in-place MSD byte radix on the packed records.
 *      Top-level byte histogram → 256 buckets → one in-place swap
 *      pass → recurse.  Sub-base-case buckets (≤ 24) finish with
 *      insertion sort using the full multi-u64 comparator.  When
 *      recursion exhausts the packed prefix (depth == parts*8),
 *      ties fall through to a tail comparator that walks the
 *      original bytes via ray_str_t_cmp — the only place cold
 *      pool memory is touched during the sort proper.
 *   6. Scatter row indices back to sorted_idx.
 *   7. DESC reverses the non-null range; nulls-first rotates nulls
 *      to the front.
 *
 * Every threshold and resource allocation here is driven by runtime
 * numbers (n, max_len, worker count) or machine geometry (cache line,
 * pool workers) — never by assumptions about input shape.
 * ============================================================================ */

#define RAY_STRSORT_KEY_PARTS_MAX 4    /* 32-byte packed prefix cap */
#define RAY_STRSORT_BASE_CASE     24   /* small-bucket insertion-sort threshold */
#define RAY_STRSORT_PROBE_HEAD    1024 /* rows sampled for exact distinct count */

typedef struct {
    uint64_t parts[RAY_STRSORT_KEY_PARTS_MAX];
    uint32_t row;
    uint32_t len;
} ray_strkey_t;

/* Convert a native-endian u64 to big-endian so raw u64 comparison yields
 * lex order over the original byte layout.  On LE targets (everything we
 * build for today) this is a single bswap instruction. */
static inline uint64_t strkey_lex_u64(uint64_t v) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    return __builtin_bswap64(v);
#else
    return v;
#endif
}

/* Load 8 bytes starting at src[offset], zero-padding past `len`, then
 * byte-swap into lex u64 form.  Returns 0 when offset ≥ len. */
static inline uint64_t strkey_load_part(const char* src, int64_t len, int offset) {
    int64_t remaining = len - offset;
    if (remaining <= 0) return 0;
    uint64_t raw = 0;
    int64_t take = remaining < 8 ? remaining : 8;
    memcpy(&raw, src + offset, (size_t)take);
    return strkey_lex_u64(raw);
}

/* Where a record's string lives: the descriptors of a STR column (record
 * row = row of the column), or explicit (pointer, length) pairs (record
 * row = index into them; the SYM rank builder's present symbols). */
typedef struct {
    const ray_str_t*   elems;
    const char*        pool;
    const char* const* ptrs;   /* non-NULL: explicit strings */
    const uint32_t*    lens;
} strsort_src_t;

static inline const char* strsrc_str(const strsort_src_t* s, uint32_t row,
                                     int64_t* len) {
    if (s->ptrs) { *len = s->lens[row]; return s->ptrs[row]; }
    const ray_str_t* e = &s->elems[row];
    *len = e->len;
    return e->len ? ray_str_t_ptr(e, s->pool) : NULL;
}

/* Full-depth comparator.  Fast path: the packed parts.  Tail fallback:
 * only fires if both records have len > parts*8 and their packed
 * prefixes are equal — touches pool memory via ray_str_t_cmp only
 * at the base case, never during the radix partitioning loop. */
/* String order only (no row tie-break): 0 means the two strings are equal. */
static int strkey_cmp_full(const ray_strkey_t* a, const ray_strkey_t* b,
                           int parts, const strsort_src_t* src);

static int strkey_cmp(const ray_strkey_t* a, const ray_strkey_t* b,
                      int parts, const strsort_src_t* src) {
    int r = strkey_cmp_full(a, b, parts, src);
    if (r != 0) return r;
    /* Equal strings: order by source row so every comparison sort below
     * is stable, whatever the in-place radix passes did to the bucket. */
    return (a->row > b->row) - (a->row < b->row);
}

static int strkey_cmp_full(const ray_strkey_t* a, const ray_strkey_t* b,
                           int parts, const strsort_src_t* src) {
    for (int p = 0; p < parts; p++) {
        if (a->parts[p] < b->parts[p]) return -1;
        if (a->parts[p] > b->parts[p]) return  1;
    }
    int64_t parts_bytes = (int64_t)parts * 8;
    /* Both strings fit inside the packed prefix — the only way their
     * parts can tie is if one is a zero-padded suffix of the other, in
     * which case the shorter one sorts first.  (Equal length means they
     * are actually equal and stability via row is handled by the caller.) */
    if ((int64_t)a->len <= parts_bytes && (int64_t)b->len <= parts_bytes) {
        return (int)a->len - (int)b->len;
    }
    /* Tail comparison on bytes [parts_bytes, len). */
    int64_t fa, fb;
    const char* pa = strsrc_str(src, a->row, &fa);
    const char* pb = strsrc_str(src, b->row, &fb);
    int64_t la = fa - parts_bytes; if (la < 0) la = 0;
    int64_t lb = fb - parts_bytes; if (lb < 0) lb = 0;
    int64_t m = la < lb ? la : lb;
    int r = m ? memcmp(pa + parts_bytes, pb + parts_bytes, (size_t)m) : 0;
    if (r != 0) return r;
    return (la > lb) - (la < lb);
}

static void strkey_insertion_sort(ray_strkey_t* a, int64_t n, int parts,
                                   const strsort_src_t* src) {
    for (int64_t i = 1; i < n; i++) {
        ray_strkey_t cur = a[i];
        int64_t j = i - 1;
        while (j >= 0 && strkey_cmp(&a[j], &cur, parts, src) > 0) {
            a[j + 1] = a[j];
            j--;
        }
        a[j + 1] = cur;
    }
}

/* Extract the bp'th big-endian byte of the packed prefix. */
static inline uint8_t strkey_byte_at(const ray_strkey_t* k, int bp) {
    int part = bp >> 3;
    int shift = 56 - ((bp & 7) << 3);
    return (uint8_t)(k->parts[part] >> shift);
}

/* Cheap max-len probe — one sequential pass over the `len` field of each
 * live row's ray_str_t.  Reads only 4 bytes per row (the len), so at 10M
 * rows this is ~5ms bandwidth-bound.  Everything else the old probe
 * computed (monotonicity, distinct-count sample) is folded into the
 * parallel key-build pass below, where it's nearly free. */
static int strsort_probe_parts(const int64_t* indices, int64_t n_live,
                                const ray_str_t* elems) {
    int64_t max_len = 0;
    for (int64_t i = 0; i < n_live; i++) {
        int64_t l = (int64_t)elems[indices[i]].len;
        if (l > max_len) max_len = l;
    }
    int64_t pcalc = (max_len + 7) / 8;
    if (pcalc < 1) pcalc = 1;
    if (pcalc > RAY_STRSORT_KEY_PARTS_MAX) pcalc = RAY_STRSORT_KEY_PARTS_MAX;
    return (int)pcalc;
}

/* Parallel key materialization (morsel range). */
typedef struct {
    ray_strkey_t*    out;
    const int64_t*   indices;
    const ray_str_t* elems;
    const char*      pool;
    int              parts;
} strsort_build_ctx_t;

static void strsort_build_fn(void* vctx, uint32_t wid, int64_t s, int64_t e) {
    (void)wid;
    strsort_build_ctx_t* c = (strsort_build_ctx_t*)vctx;
    for (int64_t i = s; i < e; i++) {
        int64_t row = c->indices[i];
        const ray_str_t* str = &c->elems[row];
        c->out[i].row = (uint32_t)row;
        c->out[i].len = str->len;
        int64_t len = str->len;
        const char* src = len ? ray_str_t_ptr(str, c->pool) : NULL;
        for (int p = 0; p < RAY_STRSORT_KEY_PARTS_MAX; p++) {
            c->out[i].parts[p] = (p < c->parts)
                ? strkey_load_part(src, len, p * 8)
                : 0;
        }
    }
}

static void strsort_build_keys(ray_strkey_t* out, int64_t n_live,
                                const int64_t* indices,
                                const ray_str_t* elems, const char* pool,
                                int parts) {
    strsort_build_ctx_t c = { out, indices, elems, pool, parts };
    ray_pool_t* p = ray_pool_get();
    if (p && n_live >= RAY_PARALLEL_THRESHOLD) {
        ray_pool_dispatch(p, strsort_build_fn, &c, n_live);
    } else {
        strsort_build_fn(&c, 0, 0, n_live);
    }
}

/* Emit sorted row indices back to sorted_idx (parallel). */
typedef struct {
    int64_t*             out;
    const ray_strkey_t*  keys;
} strsort_emit_ctx_t;

static void strsort_emit_fn(void* vctx, uint32_t wid, int64_t s, int64_t e) {
    (void)wid;
    strsort_emit_ctx_t* c = (strsort_emit_ctx_t*)vctx;
    for (int64_t i = s; i < e; i++) c->out[i] = (int64_t)c->keys[i].row;
}

/* Sequential run detection over packed keys, with early abort.
 * For random data the first inversion appears within a few elements
 * and the scan exits in O(1).  For fully sorted data it does one
 * linear pass over the packed key array (contiguous memory, ~10ms
 * sequential at 10M × 40B records — bandwidth bound).
 * Returns the detected direction: -1 = all descending, +1 = all
 * ascending, 0 = neither (or tail bytes remain to be sorted).
 *
 * IMPORTANT: when two adjacent packed keys tie AND either string is
 * longer than the packed window, we CANNOT declare a sorted run —
 * the tail bytes may impose ordering we haven't examined.  The
 * shortcut is safe only when every pair is either strictly ordered
 * by the packed key or both sides fit entirely inside the window. */
static int strsort_detect_runs(const ray_strkey_t* keys, int64_t n,
                                int parts, int parts_bytes) {
    if (n < 2) return 0;
    bool asc = true, desc = true;
    for (int64_t i = 1; i < n; i++) {
        const ray_strkey_t* a = &keys[i - 1];
        const ray_strkey_t* b = &keys[i];
        int r = 0;
        for (int p = 0; p < parts && r == 0; p++)
            r = (a->parts[p] > b->parts[p]) - (a->parts[p] < b->parts[p]);
        if (r == 0) {
            /* The packed prefixes tie.  If either string runs past them,
             * its tail decides — a length comparison would order
             * "<32 bytes>zz" before "<32 bytes>aaa" — so the pair is
             * unresolved: fall through to the real sort. */
            if ((int64_t)a->len > parts_bytes || (int64_t)b->len > parts_bytes)
                return 0;
            /* Both fit: the zero-padded prefixes tie, so the shorter one is
             * the smaller; equal lengths are equal strings, compatible with
             * both ascending and descending runs. */
            r = (a->len > b->len) - (a->len < b->len);
        }
        if (r == 0) {
        } else if (r > 0) {
            asc = false;
        } else {
            desc = false;
        }
        if (!asc && !desc) return 0;
    }
    if (asc) return 1;
    if (desc) return -1;
    return 0;
}

/* Parallel top-level byte-0 partition: per-task histogram, global
 * prefix-sum, parallel scatter into a second contiguous buffer.
 * This is the same pattern as the numeric radix_sort_run up above,
 * adapted for 40-byte packed string keys. */
typedef struct {
    const ray_strkey_t* src;
    ray_strkey_t*       dst;
    int64_t             n;
    uint32_t            n_tasks;
    uint32_t*           hist;     /* [n_tasks × 256] */
    int64_t*            offsets;  /* [n_tasks × 256] */
    int                 bp;       /* byte position partitioned on */
    int                 parts_bytes;   /* the packed window (lcp pass) */
} strsort_top_ctx_t;

static void strsort_top_hist_fn(void* vctx, uint32_t wid,
                                 int64_t start, int64_t end) {
    (void)wid; (void)end;
    strsort_top_ctx_t* c = (strsort_top_ctx_t*)vctx;
    int64_t task = start;
    uint32_t* h = c->hist + task * 256;
    memset(h, 0, 256 * sizeof(uint32_t));
    int64_t chunk = (c->n + c->n_tasks - 1) / c->n_tasks;
    int64_t lo = task * chunk;
    int64_t hi = lo + chunk;
    if (hi > c->n) hi = c->n;
    if (lo >= hi) return;
    const ray_strkey_t* src = c->src;
    for (int64_t i = lo; i < hi; i++) {
        h[strkey_byte_at(&src[i], c->bp)]++;
    }
}

static void strsort_top_scatter_fn(void* vctx, uint32_t wid,
                                    int64_t start, int64_t end) {
    (void)wid; (void)end;
    strsort_top_ctx_t* c = (strsort_top_ctx_t*)vctx;
    int64_t task = start;
    int64_t chunk = (c->n + c->n_tasks - 1) / c->n_tasks;
    int64_t lo = task * chunk;
    int64_t hi = lo + chunk;
    if (hi > c->n) hi = c->n;
    if (lo >= hi) return;
    int64_t* off = c->offsets + task * 256;
    const ray_strkey_t* src = c->src;
    ray_strkey_t* dst = c->dst;
    for (int64_t i = lo; i < hi; i++) {
        uint8_t b = strkey_byte_at(&src[i], c->bp);
        dst[off[b]++] = src[i];
    }
}

/* Bucket dispatch context: each task sorts one top-level bucket. */
typedef struct {
    ray_strkey_t*    keys;
    ray_strkey_t*    scratch;   /* same size as keys; buckets use disjoint slices */
    const int64_t*   starts;
    const int64_t*   counts;
    int              parts_bytes;
    int64_t          base_offset;
    const strsort_src_t* src;
    int              parts;
    int              start_bp;  /* byte position to begin radix within bucket */
    const int64_t*   bps;       /* non-NULL: per bucket, instead of start_bp */
} strsort_bucket_ctx_t;

static void strsort_aflag(ray_strkey_t* keys, ray_strkey_t* scratch,
                          int64_t n, int bp,
                          int parts_bytes, int64_t base_offset,
                          const strsort_src_t* src, int parts);

static void strsort_bucket_fn(void* vctx, uint32_t wid, int64_t s, int64_t e) {
    (void)wid;
    strsort_bucket_ctx_t* c = (strsort_bucket_ctx_t*)vctx;
    for (int64_t b = s; b < e; b++) {
        int64_t cnt = c->counts[b];
        if (cnt <= 1) continue;
        int bp = c->bps ? (int)c->bps[b] : c->start_bp;
        strsort_aflag(c->keys + c->starts[b], c->scratch + c->starts[b], cnt, bp,
                      c->parts_bytes, c->base_offset, c->src, c->parts);
    }
}

/* (len, row) order for records that tie on their packed prefix: shorter
 * first, equal length means equal strings, which then keep row order. */
static inline bool strkey_lenrow_lt(const ray_strkey_t* a, const ray_strkey_t* b) {
    if (a->len != b->len) return a->len < b->len;
    return a->row < b->row;
}

/* In-place quicksort by packed key `len` field.  Used as the
 * finalization step for buckets where every record's string ended
 * at or before the current base_offset — such records tied on the
 * packed prefix but still need to be ordered by length (shorter
 * strings sort before longer ones that extend them, per
 * ray_str_t_cmp).  Single-key integer quicksort with median-of-3
 * pivot; stack depth bounded via tail-recursion on the larger half.
 * Falls back to insertion sort for small ranges. */
static void strkey_qsort_by_len(ray_strkey_t* a, int64_t lo, int64_t hi) {
    while (hi - lo > 16) {
        int64_t mid = lo + (hi - lo) / 2;
        /* Median-of-3. */
        if (strkey_lenrow_lt(&a[hi],  &a[lo]))  { ray_strkey_t t=a[lo];  a[lo]=a[hi];  a[hi]=t;  }
        if (strkey_lenrow_lt(&a[hi],  &a[mid])) { ray_strkey_t t=a[mid]; a[mid]=a[hi]; a[hi]=t;  }
        if (strkey_lenrow_lt(&a[mid], &a[lo]))  { ray_strkey_t t=a[lo];  a[lo]=a[mid]; a[mid]=t; }
        ray_strkey_t pivot = a[mid];
        /* Hoare partition. */
        int64_t i = lo - 1, j = hi + 1;
        for (;;) {
            do { i++; } while (strkey_lenrow_lt(&a[i], &pivot));
            do { j--; } while (strkey_lenrow_lt(&pivot, &a[j]));
            if (i >= j) break;
            ray_strkey_t t = a[i]; a[i] = a[j]; a[j] = t;
        }
        /* Recurse on smaller half, loop on the larger. */
        if (j - lo < hi - (j + 1)) {
            strkey_qsort_by_len(a, lo, j);
            lo = j + 1;
        } else {
            strkey_qsort_by_len(a, j + 1, hi);
            hi = j;
        }
    }
    /* Insertion sort base case. */
    for (int64_t i = lo + 1; i <= hi; i++) {
        ray_strkey_t cur = a[i];
        int64_t j = i - 1;
        while (j >= lo && strkey_lenrow_lt(&cur, &a[j])) {
            a[j + 1] = a[j];
            j--;
        }
        a[j + 1] = cur;
    }
}

/* Re-pack the next window of bytes for records whose previous window
 * tied on the full packed prefix.  `base_offset` is the byte position
 * in the original string that will become byte 0 of the new packed
 * prefix.  Returns true if any record still has bytes to contribute
 * past base_offset — false means every record's string ended at or
 * before base_offset.
 *
 * When this returns false the caller MUST NOT simply move on: strings
 * that ended before base_offset may still have differing lengths, and
 * ray_str_t_cmp sorts shorter-before-longer on tie.  We handle that
 * right here by sorting the bucket in place on `len` before returning,
 * so the caller can just stop recursing. */
static bool strsort_repack_window(ray_strkey_t* keys, int64_t n,
                                   int64_t base_offset,
                                   const strsort_src_t* src, int parts) {
    bool any_tail = false;
    /* Track min/max len alongside the repack so we can skip the
     * finalize-by-len step when every string in the bucket has the
     * same length — the very common case where the bucket is full
     * of identical strings (e.g. few_unique radix sub-bucket). */
    uint32_t min_len = UINT32_MAX;
    uint32_t max_len = 0;
    for (int64_t i = 0; i < n; i++) {
        int64_t len;
        const char* sp = strsrc_str(src, keys[i].row, &len);
        if (len > base_offset) any_tail = true;
        if ((uint32_t)len < min_len) min_len = (uint32_t)len;
        if ((uint32_t)len > max_len) max_len = (uint32_t)len;
        if (len <= 0) sp = NULL;
        for (int p = 0; p < parts; p++) {
            int64_t off = base_offset + (int64_t)p * 8;
            keys[i].parts[p] = (sp && len > off)
                ? strkey_load_part(sp, len, (int)off)
                : 0;
        }
    }
    if (!any_tail && n > 1 && min_len != max_len) {
        /* Every string ended at or before base_offset, they tied on
         * the zero-padded packed prefix, and at least two of them
         * differ in length.  A string of length 3 whose bytes match
         * a prefix of a length-5 string must sort before it (per
         * ray_str_t_cmp), so finalize the bucket by sorting on len.
         * When min_len == max_len every record is bitwise equal and the
         * stable scatter has kept them in source order — nothing to do. */
        strkey_qsort_by_len(keys, 0, n - 1);
    }
    return any_tail;
}

/* American Flag in-place MSD byte radix on keys[0..n) at byte position bp
 * within the current window.  All records share the same prefix from
 * byte 0 up to `base_offset + bp` of the original string.  When the
 * current window is exhausted (`bp >= parts_bytes`) we re-pack the next
 * window and continue — keeps worst case at O(total_bytes) even when
 * records share arbitrarily long common prefixes.
 *
 * parts_bytes = parts * 8 (cached).  base_offset tracks how many bytes
 * of the original string have already been consumed by earlier windows. */
static void strsort_aflag(ray_strkey_t* keys, ray_strkey_t* scratch,
                          int64_t n, int bp,
                          int parts_bytes, int64_t base_offset,
                          const strsort_src_t* src, int parts) {
    /* Tail-recursive inline loop on the largest bucket to bound stack
     * depth independent of n. */
    for (;;) {
        if (n <= 1) return;
        if (n <= RAY_STRSORT_BASE_CASE) {
            /* Small bucket — finish with a bounded comparison sort.
             * strkey_cmp walks the original string bytes past the
             * current window when necessary, so long tails are fine
             * at this size. */
            strkey_insertion_sort(keys, n, parts, src);
            return;
        }
        if (bp >= parts_bytes) {
            /* Exhausted the packed prefix for this window with a big
             * bucket still to resolve.  Re-pack the next window and
             * restart the radix — keeps total work linear in string
             * bytes, never quadratic. */
            int64_t next_offset = base_offset + parts_bytes;
            if (!strsort_repack_window(keys, n, next_offset, src, parts)) {
                /* Every record's string ends at or before next_offset;
                 * they are all equal from here on, order preserved. */
                return;
            }
            base_offset = next_offset;
            bp = 0;
            continue;
        }

        int64_t counts[256] = {0};
        for (int64_t i = 0; i < n; i++) {
            counts[strkey_byte_at(&keys[i], bp)]++;
        }
        /* Fast path: all records share the same byte at this position.
         * Skip the partition pass and advance one byte deeper. */
        int uniq_b = -1;
        bool uniform = true;
        for (int b = 0; b < 256; b++) {
            if (counts[b] == 0) continue;
            if (uniq_b < 0) uniq_b = b;
            else { uniform = false; break; }
        }
        if (uniform) {
            bp++;
            continue;
        }

        int64_t starts[256];
        int64_t ends[256];
        {
            int64_t sum = 0;
            for (int b = 0; b < 256; b++) {
                starts[b] = sum;
                sum += counts[b];
                ends[b] = sum;
            }
        }

        /* Stable scatter: records go to their bucket in scan order, so
         * equal strings keep their source order all the way down and the
         * sort stays stable.  (The in-place American-Flag swap loop this
         * replaces shuffled records inside a bucket.)  The scatter goes
         * through the caller's scratch slice and comes back with one
         * memcpy — the same traffic the swap loop's moves cost. */
        {
            int64_t cursors[256];
            memcpy(cursors, starts, sizeof(cursors));
            (void)ends;
            for (int64_t i = 0; i < n; i++)
                scratch[cursors[strkey_byte_at(&keys[i], bp)]++] = keys[i];
            memcpy(keys, scratch, (size_t)n * sizeof(ray_strkey_t));
        }

        /* Find the largest bucket; recurse on the rest and loop on the
         * largest to keep stack shallow. */
        int big_b = 0;
        int64_t big_cnt = counts[0];
        for (int b = 1; b < 256; b++) {
            if (counts[b] > big_cnt) { big_cnt = counts[b]; big_b = b; }
        }
        for (int b = 0; b < 256; b++) {
            if (b == big_b) continue;
            int64_t cnt = counts[b];
            if (cnt > 1) {
                strsort_aflag(keys + starts[b], scratch + starts[b], cnt, bp + 1,
                              parts_bytes, base_offset, src, parts);
            }
        }
        keys += starts[big_b];
        scratch += starts[big_b];
        n = big_cnt;
        bp++;
    }
}

typedef struct { int64_t start, count, bp; } strsort_leaf_t;

static bool strsort_leaf_push(strsort_leaf_t** a, ray_t** hdr, int64_t* n,
                              int64_t* cap, strsort_leaf_t x) {
    if (*n == *cap) {
        ray_t* nh = NULL;
        strsort_leaf_t* na = (strsort_leaf_t*)scratch_alloc(&nh,
                                 (size_t)*cap * 2 * sizeof(strsort_leaf_t));
        if (!na) return false;
        memcpy(na, *a, (size_t)*n * sizeof(strsort_leaf_t));
        scratch_free(*hdr);
        *a = na; *hdr = nh; *cap *= 2;
    }
    (*a)[(*n)++] = x;
    return true;
}

static int strsort_leaf_bigger(const void* pa, const void* pb) {
    const strsort_leaf_t* a = (const strsort_leaf_t*)pa;
    const strsort_leaf_t* b = (const strsort_leaf_t*)pb;
    return (a->count < b->count) - (a->count > b->count);
}

typedef struct {
    const ray_strkey_t* src;
    ray_strkey_t*       dst;
} strsort_copy_ctx_t;

static void strsort_copy_fn(void* vctx, uint32_t wid, int64_t s, int64_t e) {
    (void)wid;
    strsort_copy_ctx_t* c = (strsort_copy_ctx_t*)vctx;
    memcpy(c->dst + s, c->src + s, (size_t)(e - s) * sizeof(ray_strkey_t));
}

/* The bytes every record of c->src[0..n) shares with the first, from c->bp
 * on (bytes before c->bp are already known equal): per task into lcp[t]. */
static void strsort_lcp_fn(void* vctx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    strsort_top_ctx_t* c = (strsort_top_ctx_t*)vctx;
    int64_t task = start;
    int64_t chunk = (c->n + c->n_tasks - 1) / c->n_tasks;
    int64_t lo = task * chunk, hi = lo + chunk;
    if (hi > c->n) hi = c->n;
    int lim = c->parts_bytes;
    const ray_strkey_t* f = &c->src[0];
    for (int64_t i = lo; i < hi && lim > c->bp; i++) {
        for (int p = c->bp / 8; p * 8 < lim; p++) {
            uint64_t x = c->src[i].parts[p] ^ f->parts[p];
            if (x) {
                int l = p * 8 + __builtin_clzll(x) / 8;
                if (l < lim) lim = l;
                break;
            }
        }
    }
    c->offsets[task * 256] = lim;
}

/* Partition c->src[0..n) stably on byte c->bp into c->dst, in parallel
 * (per-task histograms, prefix sum, scatter); bucket b's records land at
 * starts[b], counts[b] of them.  copy_back: dst is only scratch — the
 * partitioned records are copied back into src, and records that all
 * share the byte are not moved at all.  False when the query was
 * cancelled: a cancelled pool skips dispatches, so the per-task results
 * read here were never written. */
static bool strsort_split(ray_pool_t* pool, strsort_top_ctx_t* c, bool copy_back,
                          int64_t* starts, int64_t* counts) {
    uint32_t n_tasks = c->n_tasks;
    if (copy_back) {
        /* skip the bytes the whole range shares in one pass, not one
         * histogram per byte */
        ray_pool_dispatch_n(pool, strsort_lcp_fn, c, n_tasks);
        if (pool_cancelled(pool)) return false;
        int lim = c->parts_bytes;
        for (uint32_t t = 0; t < n_tasks; t++)
            if (c->offsets[t * 256] < lim) lim = (int)c->offsets[t * 256];
        if (lim > c->bp) c->bp = lim;
        if (c->bp >= c->parts_bytes) {
            /* the whole window shared: the leaf repacks the next one */
            for (int b = 0; b < 256; b++) { starts[b] = 0; counts[b] = 0; }
            counts[0] = c->n;
            return true;
        }
    }
    ray_pool_dispatch_n(pool, strsort_top_hist_fn, c, n_tasks);
    if (pool_cancelled(pool)) return false;
    /* Offsets: earlier buckets, then earlier tasks within the bucket. */
    int64_t sum = 0;
    int used = 0;
    for (int b = 0; b < 256; b++) {
        starts[b] = sum;
        int64_t bc = 0;
        for (uint32_t t = 0; t < n_tasks; t++) {
            c->offsets[t * 256 + b] = sum + bc;
            bc += c->hist[t * 256 + b];
        }
        counts[b] = bc;
        sum += bc;
        used += bc > 0;
    }
    if (copy_back && used <= 1) return true;
    ray_pool_dispatch_n(pool, strsort_top_scatter_fn, c, n_tasks);
    if (pool_cancelled(pool)) return false;
    if (copy_back) {
        strsort_copy_ctx_t cc = { .src = c->dst, .dst = (ray_strkey_t*)c->src };
        ray_pool_dispatch(pool, strsort_copy_fn, &cc, c->n);
        if (pool_cancelled(pool)) return false;
    }
    return true;
}

/* Sort keys[0..n) ascending and stably (equal strings keep their record
 * order).  With a pool: a parallel byte-0 partition (per-task histograms,
 * prefix sum, scatter into a second buffer), then the 256 buckets sorted
 * in parallel; without: one sequential American-Flag pass.  Returns where
 * the sorted records landed (keys or the second buffer, whose header goes
 * to *tmp_hdr_out for the caller to free), NULL on OOM or when the query
 * was cancelled (pool_cancelled tells which; nothing is left to free). */
static ray_strkey_t* strsort_run(ray_strkey_t* keys, int64_t n, int parts,
                                 const strsort_src_t* src, ray_pool_t* pool_p,
                                 ray_t** tmp_hdr_out) {
    int parts_bytes = parts * 8;
    ray_t* tmp_hdr = NULL;
    *tmp_hdr_out = NULL;
    /* One buffer of n records: the stable-scatter scratch when sequential,
     * or the top-level scatter target when parallel — after which the
     * drained source doubles as the scratch. */
    ray_strkey_t* tmp = (ray_strkey_t*)scratch_alloc(&tmp_hdr,
                            (size_t)n * sizeof(ray_strkey_t));
    if (!tmp) return NULL;
    *tmp_hdr_out = tmp_hdr;
    if (!pool_p || parts_bytes == 0) {
        strsort_aflag(keys, tmp, n, /*bp=*/0, parts_bytes,
                      /*base_offset=*/0, src, parts);
        return keys;
    }
    uint32_t n_tasks = ray_pool_total_workers(pool_p);
    if (n_tasks < 1) n_tasks = 1;

    ray_t* hist_hdr = NULL;
    ray_t* off_hdr  = NULL;
    uint32_t* hist = (uint32_t*)scratch_alloc(&hist_hdr,
                        (size_t)n_tasks * 256 * sizeof(uint32_t));
    int64_t*  off  = (int64_t*)scratch_alloc(&off_hdr,
                        (size_t)n_tasks * 256 * sizeof(int64_t));
    if (!hist || !off) {
        scratch_free(hist_hdr); scratch_free(off_hdr);
        strsort_aflag(keys, tmp, n, /*bp=*/0, parts_bytes,
                      /*base_offset=*/0, src, parts);
        return keys;
    }
    strsort_top_ctx_t tctx = {
        .src = keys, .dst = tmp, .n = n,
        .n_tasks = n_tasks, .hist = hist, .offsets = off, .bp = 0,
        .parts_bytes = parts_bytes,
    };
    int64_t bucket_counts[256];
    int64_t bucket_starts[256];
    if (!strsort_split(pool_p, &tctx, 0, bucket_starts, bucket_counts)) {
        scratch_free(hist_hdr); scratch_free(off_hdr);
        scratch_free(tmp_hdr); *tmp_hdr_out = NULL;
        return NULL;
    }

    /* The records now sit in tmp, partitioned by byte 0; keys is free and
     * becomes the scratch.  A bucket holding more than one task's share of
     * the records would leave the other workers idle while one sorts it
     * (strings with a common head: one leading letter, a shared word, a
     * two-byte UTF-8 lead byte), so such a bucket is partitioned again, in
     * parallel, on its next byte (skipping bytes all its records share),
     * until its parts are within a share or the packed window ends.  The
     * remaining buckets are sorted one task each, largest first. */
    int64_t share = n / n_tasks;
    ray_t *lv_hdr = NULL, *nx_hdr = NULL, *lf_hdr = NULL;
    int64_t lv_cap = 256, nx_cap = 256, lf_cap = 256, n_lv = 0, n_lf = 0;
    strsort_leaf_t* lv = (strsort_leaf_t*)scratch_alloc(&lv_hdr, (size_t)lv_cap * sizeof(strsort_leaf_t));
    strsort_leaf_t* nx = (strsort_leaf_t*)scratch_alloc(&nx_hdr, (size_t)nx_cap * sizeof(strsort_leaf_t));
    strsort_leaf_t* lf = (strsort_leaf_t*)scratch_alloc(&lf_hdr, (size_t)lf_cap * sizeof(strsort_leaf_t));
    bool ok = lv && nx && lf;
    bool cancelled = false;
    for (int b = 0; ok && b < 256; b++)
        if (bucket_counts[b] > 1)
            lv[n_lv++] = (strsort_leaf_t){ bucket_starts[b], bucket_counts[b], 1 };
    while (ok && n_lv > 0) {
        int64_t n_nx = 0;
        for (int64_t i = 0; ok && i < n_lv; i++) {
            strsort_leaf_t x = lv[i];
            bool big = x.count > share && x.bp < parts_bytes &&
                       ray_pool_par_dispatch_ok(pool_p, x.count, RAY_PARALLEL_THRESHOLD);
            if (!big) {
                ok = strsort_leaf_push(&lf, &lf_hdr, &n_lf, &lf_cap, x);
                continue;
            }
            strsort_top_ctx_t sc = {
                .src = tmp + x.start, .dst = keys + x.start, .n = x.count,
                .n_tasks = n_tasks, .hist = hist, .offsets = off, .bp = (int)x.bp,
                .parts_bytes = parts_bytes,
            };
            int64_t cs[256], cc[256];
            if (!strsort_split(pool_p, &sc, 1, cs, cc)) {   /* may advance sc.bp */
                cancelled = true;
                ok = false;
                break;
            }
            for (int b = 0; ok && b < 256; b++)
                if (cc[b] > 1)
                    ok = strsort_leaf_push(&nx, &nx_hdr, &n_nx, &nx_cap,
                        (strsort_leaf_t){ x.start + cs[b], cc[b], sc.bp + 1 });
        }
        strsort_leaf_t* t = lv; lv = nx; nx = t;
        ray_t* th = lv_hdr; lv_hdr = nx_hdr; nx_hdr = th;
        int64_t tc = lv_cap; lv_cap = nx_cap; nx_cap = tc;
        n_lv = n_nx;
    }
    scratch_free(lv_hdr);
    scratch_free(nx_hdr);
    scratch_free(hist_hdr);
    scratch_free(off_hdr);
    if (cancelled) {
        scratch_free(lf_hdr);
        scratch_free(tmp_hdr); *tmp_hdr_out = NULL;
        return NULL;
    }
    if (!ok) {
        /* bookkeeping OOM: whatever is partitioned stays in tmp, in order of
         * its leading bytes; one sequential pass finishes it */
        scratch_free(lf_hdr);
        strsort_aflag(tmp, keys, n, /*bp=*/0, parts_bytes,
                      /*base_offset=*/0, src, parts);
        return tmp;
    }
    qsort(lf, (size_t)n_lf, sizeof(strsort_leaf_t), strsort_leaf_bigger);

    /* Sort the leaves in parallel.  keys (the scatter target, copied back)
     * is their scratch. */
    ray_t* la_hdr = NULL;
    int64_t* la = (int64_t*)scratch_alloc(&la_hdr, (size_t)(n_lf ? n_lf : 1) * 3 * sizeof(int64_t));
    if (!la) {
        scratch_free(lf_hdr);
        strsort_aflag(tmp, keys, n, /*bp=*/0, parts_bytes,
                      /*base_offset=*/0, src, parts);
        return tmp;
    }
    for (int64_t i = 0; i < n_lf; i++) {
        la[i] = lf[i].start;
        la[n_lf + i] = lf[i].count;
        la[2 * n_lf + i] = lf[i].bp;
    }
    scratch_free(lf_hdr);
    strsort_bucket_ctx_t bctx = {
        .keys        = tmp,
        .scratch     = keys,
        .starts      = la,
        .counts      = la + n_lf,
        .bps         = la + 2 * n_lf,
        .parts_bytes = parts_bytes,
        .base_offset = 0,
        .src         = src,
        .parts       = parts,
    };
    if (n_lf > 0)
        ray_pool_dispatch_n(pool_p, strsort_bucket_fn, &bctx, (uint32_t)n_lf);
    scratch_free(la_hdr);
    if (pool_cancelled(pool_p)) {
        scratch_free(tmp_hdr); *tmp_hdr_out = NULL;
        return NULL;
    }
    return tmp;
}

/* Emit `keys` (ascending, stable) into `out` in DESCENDING order while
 * keeping every run of equal strings in its ascending (source-row) order:
 * a stable descending sort.  A plain reversal mirrored the ties. */
static void strsort_emit_desc_stable(int64_t* out, const ray_strkey_t* keys,
                                     int64_t n, int parts,
                                     const ray_str_t* elems, const char* pool) {
    (void)parts;
    /* Run boundaries are found on the strings themselves: after the radix
     * passes a record's packed parts hold whatever window was repacked last,
     * so they no longer identify the string. */
    int64_t o = 0;
    int64_t run_end = n;
    while (run_end > 0) {
        int64_t run_start = run_end - 1;
        while (run_start > 0) {
            const ray_str_t* sa = &elems[keys[run_start - 1].row];
            const ray_str_t* sb = &elems[keys[run_start].row];
            if (sa->len != sb->len) break;          /* different strings */
            if (sa->len && memcmp(ray_str_t_ptr(sa, pool), ray_str_t_ptr(sb, pool), sa->len) != 0) break;
            run_start--;
        }
        for (int64_t i = run_start; i < run_end; i++) out[o++] = (int64_t)keys[i].row;
        run_end = run_start;
    }
}

/* Top-level adaptive string sort.  Nulls partitioned first, then the
 * non-null range runs through probe → single-run short-circuit →
 * key materialization → American-Flag MSD → scatter row indices back.
 * Returns false on OOM (caller should fall back to comparison sort). */
static bool sort_str_msd_inplace(int64_t* sorted_idx, int64_t nrows,
                                 ray_t* col, bool desc, bool nulls_first) {
    if (nrows <= 0) return true;

    /* Initial iota — caller may or may not have already filled it. */
    for (int64_t i = 0; i < nrows; i++) sorted_idx[i] = i;

    /* Partition nulls to the tail.  Slice vecs inherit the null bitmap
     * from slice_parent, so check both attr slots — matches the
     * exec_sort post-sort propagation pattern. */
    int64_t null_count = 0;
    bool has_nulls = ray_vec_may_have_nulls(col);
    if (has_nulls) {
        int64_t w = 0;
        int64_t null_pos;
        for (int64_t i = 0; i < nrows; i++) {
            if (!ray_vec_is_null(col, i)) sorted_idx[w++] = i;
        }
        null_count = nrows - w;
        null_pos = w;
        for (int64_t i = 0; i < nrows; i++) {
            if (ray_vec_is_null(col, i)) sorted_idx[null_pos++] = i;
        }
    }
    int64_t n_live = nrows - null_count;

    if (n_live > 1) {
        const ray_str_t* elems;
        const char* pool;
        str_resolve(col, &elems, &pool);
        ray_pool_t* pool_p = ray_pool_get();
        bool go_parallel = (pool_p && n_live >= RAY_PARALLEL_THRESHOLD);

        /* --- Cheap max-len probe (one pass over len fields). ---
         * Chooses how many 8-byte parts to pack per key.  Everything
         * else (monotonicity, cardinality sampling) is folded into the
         * key-build / run-detection passes below. */
        int parts = strsort_probe_parts(sorted_idx, n_live, elems);
        int parts_bytes = parts * 8;

        /* --- Parallel key materialization. --- */
        ray_t* keys_hdr = NULL;
        ray_strkey_t* keys = (ray_strkey_t*)scratch_alloc(&keys_hdr,
                                (size_t)n_live * sizeof(ray_strkey_t));
        if (!keys) return false;
        strsort_build_keys(keys, n_live, sorted_idx, elems, pool, parts);
        /* A cancel skips the build: the keys hold no row, and every walk
         * below reads a string through one.  The caller answers cancel. */
        if (pool_cancelled(pool_p)) { scratch_free(keys_hdr); return true; }

        /* --- Vergesort run detection on packed keys. ---
         * Early-aborts on the first inversion (so random input pays O(1)).
         * When the entire non-null range is a single monotone run we
         * skip the sort proper and emit row indices directly. */
        int run_dir = strsort_detect_runs(keys, n_live, parts, parts_bytes);
        bool want_asc = !desc;
        if (run_dir == 1 && want_asc) {
            /* Already ascending — emit as-is. */
            strsort_emit_ctx_t ectx = { sorted_idx, keys };
            if (go_parallel)
                ray_pool_dispatch(pool_p, strsort_emit_fn, &ectx, n_live);
            else
                strsort_emit_fn(&ectx, 0, 0, n_live);
        } else if (run_dir == -1 && !want_asc) {
            /* Already descending — emit as-is. */
            strsort_emit_ctx_t ectx = { sorted_idx, keys };
            if (go_parallel)
                ray_pool_dispatch(pool_p, strsort_emit_fn, &ectx, n_live);
            else
                strsort_emit_fn(&ectx, 0, 0, n_live);
        } else if (run_dir != 0) {
            /* Single run but wrong direction: emit the runs of equal strings
             * in reverse run order, each run in its source order (stable). */
            if (run_dir == 1) {
                /* ascending input, descending wanted */
                strsort_emit_desc_stable(sorted_idx, keys, n_live, parts, elems, pool);
            } else {
                /* descending input, ascending wanted: the same walk — the
                 * runs from the back, each in its source order. */
                strsort_emit_desc_stable(sorted_idx, keys, n_live, parts, elems, pool);
            }
        } else {
            /* --- Top-level byte-0 partition, then per-bucket MSD. --- */
            strsort_src_t src = { .elems = elems, .pool = pool };
            ray_t* tmp_hdr = NULL;
            ray_strkey_t* keys_sorted = strsort_run(keys, n_live, parts, &src,
                                                    go_parallel ? pool_p : NULL,
                                                    &tmp_hdr);
            if (!keys_sorted) { scratch_free(keys_hdr); return false; }

            /* A cancel skips the scatter: the records hold no row. */
            if (pool_cancelled(pool_p)) {
                /* sorted_idx keeps its own rows; the caller answers cancel */
            } else if (!desc) {
                /* Scatter row indices back (ASC order, parallel). */
                strsort_emit_ctx_t ectx = { sorted_idx, keys_sorted };
                if (go_parallel)
                    ray_pool_dispatch(pool_p, strsort_emit_fn, &ectx, n_live);
                else
                    strsort_emit_fn(&ectx, 0, 0, n_live);
            } else {
                /* DESC: the runs of equal strings in reverse run order, each
                 * run kept in ascending (source-row) order — a stable
                 * descending sort.  Walks keys_sorted, so it runs before the
                 * scratch that may hold it is freed. */
                strsort_emit_desc_stable(sorted_idx, keys_sorted, n_live, parts, elems, pool);
            }
            if (tmp_hdr) scratch_free(tmp_hdr);
        }

        scratch_free(keys_hdr);
    }

    /* If nulls should be first, rotate them to the front. */
    if (null_count > 0 && nulls_first) {
        /* Cheap rotation via three reverses:
         *   reverse [0, n_live); reverse [n_live, nrows); reverse [0, nrows)
         * Takes O(nrows) swaps, no extra memory. */
        int64_t a = 0, b = n_live - 1;
        while (a < b) { int64_t t = sorted_idx[a]; sorted_idx[a] = sorted_idx[b]; sorted_idx[b] = t; a++; b--; }
        a = n_live; b = nrows - 1;
        while (a < b) { int64_t t = sorted_idx[a]; sorted_idx[a] = sorted_idx[b]; sorted_idx[b] = t; a++; b--; }
        a = 0; b = nrows - 1;
        while (a < b) { int64_t t = sorted_idx[a]; sorted_idx[a] = sorted_idx[b]; sorted_idx[b] = t; a++; b--; }
    }

    return true;
}

/* ---- SYM lexical ranks ----------------------------------------------------
 *
 * A SYM key sorts by its symbols' strings, so every radix path needs each
 * cell's rank in string order.  The ids are positions in the column's
 * domain, which for a stored table is the whole shared vocabulary of the
 * database (tens of millions of entries for a URL-like column), while one
 * sort usually holds a small part of it.  Only the ids the column holds
 * are ranked:
 *
 *   1. max id (parallel), and a presence bitmap over 0..max marked from
 *      the rows (parallel, one atomic OR per first sighting of a word bit);
 *   2. per 64-id word, the present ids below it (chunked parallel prefix)
 *      and the present ids in id order;
 *   3. their strings, read straight from the symfile mapping
 *      (ray_sym_domain_raw_str: no atom is created or kept; a compressed
 *      symfile's entries are decoded into one buffer), runtime-domain and
 *      appended positions from their existing atoms;
 *   4. a stable parallel MSD sort of those strings (the RAY_STR machinery:
 *      packed big-endian prefixes, byte radix, tail compare on the bytes),
 *      the position among the present ids breaking ties — i.e. the id, as
 *      the old whole-vocabulary merge sort did;
 *   5. rank[position] = place in that order.
 *
 * A cell's rank is then rank[present ids below its word + popcount of its
 * word below it] (ray_sym_rank_of).  When the ids up to the column's
 * largest are few against its rows (SYMRANK_ROWS_PER_ID) the marking pass
 * is skipped and all of them are ranked: rank is then indexed by id.  Memory: 16 bytes per 64 vocabulary
 * ids (blk), 4 bytes per present id (rank), the temporaries per present id
 * (strings 12 bytes, keys 2 x 48 bytes) and the bitmap; no per-row array. */

typedef struct {
    const void* data;
    int8_t      type;
    uint8_t     attrs;
    uint32_t*   pw_max;  /* per-worker max */
} enum_max_ctx_t;

static void enum_max_fn(void* arg, uint32_t wid,
                         int64_t start, int64_t end) {
    enum_max_ctx_t* c = (enum_max_ctx_t*)arg;
    uint32_t local_max = c->pw_max[wid];
    for (int64_t i = start; i < end; i++) {
        uint32_t v = (uint32_t)ray_read_sym(c->data, i, c->type, c->attrs);
        if (v > local_max) local_max = v;
    }
    c->pw_max[wid] = local_max;
}

typedef struct {
    const void*         data;
    int8_t              type;
    uint8_t             attrs;
    _Atomic(uint64_t)*  bits;
} symrank_mark_ctx_t;

static void symrank_mark_fn(void* arg, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    symrank_mark_ctx_t* c = (symrank_mark_ctx_t*)arg;
    _Atomic(uint64_t)* bits = c->bits;
    for (int64_t i = start; i < end; i++) {
        uint32_t v = (uint32_t)ray_read_sym(c->data, i, c->type, c->attrs);
        uint64_t m = 1ULL << (v & 63);
        /* Read first: a repeated id costs a shared load, not a contended
         * read-modify-write of its word. */
        if (!(atomic_load_explicit(&bits[v >> 6], memory_order_relaxed) & m))
            atomic_fetch_or_explicit(&bits[v >> 6], m, memory_order_relaxed);
    }
}

/* Words [t*chunk, (t+1)*chunk) per task t: count the present ids, then
 * write each word's base and the ids in order. */
typedef struct {
    const uint64_t* bits;
    int64_t         n_words;
    int64_t         chunk;
    int64_t*        base;     /* per task: present ids before its words */
    uint64_t*       blk;      /* out: [bits, base] per word */
    uint32_t*       ids;      /* out: the present ids ascending */
} symrank_words_ctx_t;

static void symrank_count_fn(void* arg, uint32_t wid, int64_t t, int64_t end) {
    (void)wid; (void)end;
    symrank_words_ctx_t* c = (symrank_words_ctx_t*)arg;
    int64_t lo = t * c->chunk, hi = lo + c->chunk;
    if (hi > c->n_words) hi = c->n_words;
    int64_t n = 0;
    for (int64_t w = lo; w < hi; w++) n += __builtin_popcountll(c->bits[w]);
    c->base[t] = n;
}

static void symrank_fill_fn(void* arg, uint32_t wid, int64_t t, int64_t end) {
    (void)wid; (void)end;
    symrank_words_ctx_t* c = (symrank_words_ctx_t*)arg;
    int64_t lo = t * c->chunk, hi = lo + c->chunk;
    if (hi > c->n_words) hi = c->n_words;
    uint64_t pos = (uint64_t)c->base[t];
    for (int64_t w = lo; w < hi; w++) {
        uint64_t b = c->bits[w];
        c->blk[2 * w] = b;
        c->blk[2 * w + 1] = pos;
        while (b) {
            c->ids[pos++] = (uint32_t)(w * 64 + __builtin_ctzll(b));
            b &= b - 1;
        }
    }
}

/* The strings of the present ids, P[t*chunk, (t+1)*chunk) per task t. */
typedef struct {
    const uint32_t*       ids;
    int64_t               n;
    int64_t               chunk;
    struct ray_sym_domain_s* dom;
    bool                  runtime;
    bool                  raw_ok;
    ray_sym_domain_raw_t  raw;
    const char**          ptrs;
    uint32_t*             lens;
    int64_t*              zbytes;   /* per task: bytes of compressed entries (+8 each) */
    uint32_t*             maxlen;   /* per task */
    char*                 zbuf;     /* the decoded compressed entries */
} symrank_str_ctx_t;

static inline bool symrank_is_z(const symrank_str_ctx_t* c, uint32_t id) {
    return c->raw_ok && c->raw.z && (int64_t)id < c->raw.count;
}

static void symrank_str_fn(void* arg, uint32_t wid, int64_t t, int64_t end) {
    (void)wid; (void)end;
    symrank_str_ctx_t* c = (symrank_str_ctx_t*)arg;
    int64_t lo = t * c->chunk, hi = lo + c->chunk;
    if (hi > c->n) hi = c->n;
    int64_t zb = 0;
    uint32_t mx = 0;
    if (c->runtime) {
        /* The global table: its atoms exist (or are its own lazy loads);
         * a block of ids per lock. */
        int64_t qid[256];
        ray_t*  qs[256];
        for (int64_t j0 = lo; j0 < hi; j0 += 256) {
            int64_t m = hi - j0 < 256 ? hi - j0 : 256;
            for (int64_t q = 0; q < m; q++) qid[q] = c->ids[j0 + q];
            ray_sym_str_batch(qid, m, qs);
            for (int64_t q = 0; q < m; q++) {
                ray_t* sa = qs[q];
                c->ptrs[j0 + q] = sa ? ray_str_ptr(sa) : NULL;
                c->lens[j0 + q] = sa ? (uint32_t)ray_str_len(sa) : 0;
                if (c->lens[j0 + q] > mx) mx = c->lens[j0 + q];
            }
        }
    } else {
        for (int64_t j = lo; j < hi; j++) {
            uint32_t id = c->ids[j];
            const char* p = NULL;
            uint32_t l = 0;
            if (c->raw_ok && (int64_t)id < c->raw.count) {
                if (c->raw.z) {
                    l = (uint32_t)ray_sym_domain_raw_len(&c->raw, id);
                    zb += (int64_t)l + 8;
                } else {
                    size_t sl = 0;
                    p = ray_sym_domain_raw_str(&c->raw, id, &sl);
                    l = (uint32_t)sl;
                }
            } else {
                /* Positions appended after the file prefix: their atoms
                 * were published at append and are only read here. */
                ray_t* sa = ray_sym_domain_str(c->dom, (int64_t)id);
                if (sa) { p = ray_str_ptr(sa); l = (uint32_t)ray_str_len(sa); }
            }
            c->ptrs[j] = p;
            c->lens[j] = l;
            if (l > mx) mx = l;
        }
    }
    c->zbytes[t] = zb;
    c->maxlen[t] = mx;
}

/* Compressed symfile: decode task t's entries into zbuf from its base
 * (zbytes, now prefix sums).  Each entry gets its length + 8 bytes: the
 * decoder may write 8 bytes past the string. */
static void symrank_unz_fn(void* arg, uint32_t wid, int64_t t, int64_t end) {
    (void)wid; (void)end;
    symrank_str_ctx_t* c = (symrank_str_ctx_t*)arg;
    int64_t lo = t * c->chunk, hi = lo + c->chunk;
    if (hi > c->n) hi = c->n;
    char* out = c->zbuf + c->zbytes[t];
    for (int64_t j = lo; j < hi; j++) {
        uint32_t id = c->ids[j];
        if (!symrank_is_z(c, id)) continue;
        ray_sym_domain_raw_decode(&c->raw, id, out);
        c->ptrs[j] = out;
        out += (size_t)c->lens[j] + 8;
    }
}

typedef struct {
    ray_strkey_t*        out;
    const char* const*   ptrs;
    const uint32_t*      lens;
    int                  parts;
} symrank_keys_ctx_t;

static void symrank_keys_fn(void* arg, uint32_t wid, int64_t s, int64_t e) {
    (void)wid;
    symrank_keys_ctx_t* c = (symrank_keys_ctx_t*)arg;
    for (int64_t j = s; j < e; j++) {
        int64_t len = c->lens[j];
        const char* src = len ? c->ptrs[j] : NULL;
        c->out[j].row = (uint32_t)j;
        c->out[j].len = (uint32_t)len;
        for (int p = 0; p < RAY_STRSORT_KEY_PARTS_MAX; p++)
            c->out[j].parts[p] = (p < c->parts && src)
                ? strkey_load_part(src, len, p * 8) : 0;
    }
}

typedef struct {
    const ray_strkey_t* sorted;
    uint32_t*           rank;
} symrank_place_ctx_t;

static void symrank_place_fn(void* arg, uint32_t wid, int64_t s, int64_t e) {
    (void)wid;
    symrank_place_ctx_t* c = (symrank_place_ctx_t*)arg;
    for (int64_t r = s; r < e; r++) c->rank[c->sorted[r].row] = (uint32_t)r;
}

/* Run fn over [0, n) — pooled when worth it, else inline. */
static inline void symrank_range(ray_pool_t* pool, bool par, ray_pool_fn fn,
                                 void* ctx, int64_t n) {
    if (par) ray_pool_dispatch(pool, fn, ctx, n);
    else fn(ctx, 0, 0, n);
}
/* Run fn over tasks 0..n_tasks-1 (range [t, t+1)). */
static inline void symrank_tasks(ray_pool_t* pool, ray_pool_fn fn, void* ctx,
                                 uint32_t n_tasks) {
    if (n_tasks > 1) ray_pool_dispatch_n(pool, fn, ctx, n_tasks);
    else fn(ctx, 0, 0, 1);
}

/* Marking costs a pass over the rows; skipping it means ranking every id
 * up to the column's largest, present or not.  Measured (release, 16
 * threads, 30M-row columns): the mark pass 0.53 ns a row, ranking 93-103 ns
 * an id (resolve + key + sort + place, 300k and 3M ids) — about 190 rows
 * per id.  So every id is ranked, unmarked, when the ids up to the largest
 * cost no more than the pass over the rows they save. */
#define SYMRANK_ROWS_PER_ID 190
const ray_sym_rank_t* build_sym_rank(ray_t* col, int64_t nrows, ray_t** hdr_out) {
    *hdr_out = NULL;
    const void* data = ray_data(col);
    int8_t type = col->type;
    uint8_t attrs = col->attrs;
    ray_pool_t* pool = ray_pool_get();
    uint32_t nw = pool ? ray_pool_total_workers(pool) : 1;
    if (nw < 1) nw = 1;
    bool row_par = ray_pool_par_dispatch_ok(pool, nrows, RAY_PARALLEL_THRESHOLD);

    /* 1. Max id, then the presence bitmap. */
    uint32_t max_id = 0;
    if (row_par) {
        uint32_t pw_max[nw];
        memset(pw_max, 0, nw * sizeof(uint32_t));
        enum_max_ctx_t ectx = { .data = data, .type = type, .attrs = attrs, .pw_max = pw_max };
        ray_pool_dispatch(pool, enum_max_fn, &ectx, nrows);
        /* A cancelled query's pool skips dispatches: every per-task result
         * the main thread reads below is checked for that first, and no
         * size is taken from a result that was not written. */
        if (pool_cancelled(pool)) return NULL;
        for (uint32_t w = 0; w < nw; w++)
            if (pw_max[w] > max_id) max_id = pw_max[w];
    } else {
        for (int64_t i = 0; i < nrows; i++) {
            uint32_t v = (uint32_t)ray_read_sym(data, i, type, attrs);
            if (v > max_id) max_id = v;
        }
    }
    if (max_id >= UINT32_MAX - 1) return NULL;
    int64_t n_words = ((int64_t)max_id + 64) / 64;

    bool full = (int64_t)max_id + 1 <= nrows / SYMRANK_ROWS_PER_ID;
    ray_t* bits_hdr = NULL;
    uint64_t* bits = (uint64_t*)scratch_calloc(&bits_hdr, (size_t)n_words * sizeof(uint64_t));
    if (!bits) return NULL;
    if (full) {
        for (int64_t w = 0; w < n_words; w++) bits[w] = ~0ULL;
        if ((max_id + 1) & 63) bits[n_words - 1] = (1ULL << ((max_id + 1) & 63)) - 1;
    } else {
        symrank_mark_ctx_t mctx = { .data = data, .type = type, .attrs = attrs,
                                    .bits = (_Atomic(uint64_t)*)bits };
        symrank_range(pool, row_par, symrank_mark_fn, &mctx, nrows);
    }

    /* 2. Bases per word and the present ids, in word chunks. */
    uint32_t wt = ray_pool_par_dispatch_ok(pool, n_words * 64, RAY_PARALLEL_THRESHOLD) ? nw : 1;
    int64_t wchunk = (n_words + wt - 1) / wt;
    ray_t* base_hdr = NULL;
    int64_t* wbase = (int64_t*)scratch_alloc(&base_hdr, (size_t)wt * sizeof(int64_t));
    if (!wbase) { scratch_free(bits_hdr); return NULL; }
    symrank_words_ctx_t wctx = { .bits = bits, .n_words = n_words, .chunk = wchunk,
                                 .base = wbase };
    symrank_tasks(pool, symrank_count_fn, &wctx, wt);
    if (pool_cancelled(pool)) { scratch_free(base_hdr); scratch_free(bits_hdr); return NULL; }
    int64_t n_present = 0;
    for (uint32_t t = 0; t < wt; t++) {
        int64_t c = wbase[t];
        wbase[t] = n_present;
        n_present += c;
    }

    /* The result: header, blk, rank — one block, one header to free. */
    size_t off_blk = (sizeof(ray_sym_rank_t) + 15) & ~(size_t)15;
    size_t off_rank = off_blk + (size_t)n_words * 2 * sizeof(uint64_t);
    size_t total = off_rank + (size_t)(n_present ? n_present : 1) * sizeof(uint32_t);
    ray_t* res_hdr = NULL;
    char* res = (char*)scratch_alloc(&res_hdr, total);
    ray_t* ids_hdr = NULL;
    uint32_t* ids = (uint32_t*)scratch_alloc(&ids_hdr,
                        (size_t)(n_present ? n_present : 1) * sizeof(uint32_t));
    if (!res || !ids) {
        scratch_free(res_hdr); scratch_free(ids_hdr);
        scratch_free(base_hdr); scratch_free(bits_hdr);
        return NULL;
    }
    ray_sym_rank_t* r = (ray_sym_rank_t*)res;
    uint64_t* blk = (uint64_t*)(res + off_blk);
    uint32_t* rank = (uint32_t*)(res + off_rank);
    r->blk = blk;
    r->rank = rank;
    r->n = (uint32_t)n_present;
    r->full = full;
    wctx.blk = blk;
    wctx.ids = ids;
    symrank_tasks(pool, symrank_fill_fn, &wctx, wt);
    /* A FILE dictionary: the pages of the entries read below, when they are
     * mostly not in the page cache, are read now in parallel large requests
     * instead of one fault at a time. */
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(col);
    bool runtime = dom == ray_sym_runtime_domain();
    ray_sym_domain_raw_t raw;
    bool raw_ok = !runtime && ray_sym_domain_raw_pin(dom, &raw);
    if (raw_ok && !pool_cancelled(pool))
        ray_sym_domain_raw_want_marked(&raw, bits, n_words * 64);
    scratch_free(base_hdr);
    scratch_free(bits_hdr);
    if (pool_cancelled(pool)) {
        scratch_free(ids_hdr); scratch_free(res_hdr);
        return NULL;
    }

    /* 3. The strings of the present ids. */
    uint32_t st = ray_pool_par_dispatch_ok(pool, n_present, RAY_PARALLEL_THRESHOLD) ? nw : 1;
    int64_t schunk = (n_present + st - 1) / st;
    if (schunk < 1) schunk = 1;
    ray_t *ptrs_hdr = NULL, *lens_hdr = NULL, *tstat_hdr = NULL;
    const char** ptrs = (const char**)scratch_alloc(&ptrs_hdr,
                            (size_t)(n_present ? n_present : 1) * sizeof(char*));
    uint32_t* lens = (uint32_t*)scratch_alloc(&lens_hdr,
                            (size_t)(n_present ? n_present : 1) * sizeof(uint32_t));
    int64_t* zbytes = (int64_t*)scratch_alloc(&tstat_hdr,
                            (size_t)st * (sizeof(int64_t) + sizeof(uint32_t)));
    if (!ptrs || !lens || !zbytes) {
        scratch_free(ptrs_hdr); scratch_free(lens_hdr); scratch_free(tstat_hdr);
        scratch_free(ids_hdr); scratch_free(res_hdr);
        return NULL;
    }
    symrank_str_ctx_t sctx = {
        .ids = ids, .n = n_present, .chunk = schunk, .dom = dom,
        .runtime = runtime, .raw_ok = raw_ok,
        .ptrs = ptrs, .lens = lens, .zbytes = zbytes,
        .maxlen = (uint32_t*)(zbytes + st),
    };
    if (raw_ok) sctx.raw = raw;
    symrank_tasks(pool, symrank_str_fn, &sctx, st);
    if (pool_cancelled(pool)) {
        scratch_free(ptrs_hdr); scratch_free(lens_hdr); scratch_free(tstat_hdr);
        scratch_free(ids_hdr); scratch_free(res_hdr);
        return NULL;
    }
    int64_t zsum = 0;
    uint32_t maxlen = 0;
    for (uint32_t t = 0; t < st; t++) {
        int64_t z = zbytes[t];
        zbytes[t] = zsum;
        zsum += z;
        if (sctx.maxlen[t] > maxlen) maxlen = sctx.maxlen[t];
    }
    ray_t* zbuf_hdr = NULL;
    if (zsum > 0) {
        sctx.zbuf = (char*)scratch_alloc(&zbuf_hdr, (size_t)zsum);
        if (!sctx.zbuf) {
            scratch_free(ptrs_hdr); scratch_free(lens_hdr); scratch_free(tstat_hdr);
            scratch_free(ids_hdr); scratch_free(res_hdr);
            return NULL;
        }
        symrank_tasks(pool, symrank_unz_fn, &sctx, st);
    }
    scratch_free(tstat_hdr);
    scratch_free(ids_hdr);

    /* 4. Sort the present ids' strings; ties keep id order. */
    bool ok = true;
    if (n_present > 0) {
        int parts = (int)(((int64_t)maxlen + 7) / 8);
        if (parts < 1) parts = 1;
        if (parts > RAY_STRSORT_KEY_PARTS_MAX) parts = RAY_STRSORT_KEY_PARTS_MAX;
        bool par = st > 1;
        ray_t* keys_hdr = NULL;
        ray_strkey_t* keys = (ray_strkey_t*)scratch_alloc(&keys_hdr,
                                (size_t)n_present * sizeof(ray_strkey_t));
        if (!keys) ok = false;
        else {
            symrank_keys_ctx_t kctx = { .out = keys, .ptrs = ptrs, .lens = lens,
                                        .parts = parts };
            symrank_range(pool, par, symrank_keys_fn, &kctx, n_present);
            strsort_src_t src = { .ptrs = ptrs, .lens = lens };
            ray_t* tmp_hdr = NULL;
            ray_strkey_t* sorted = keys;
            if (pool_cancelled(pool))   /* the keys (and the decoded strings) were not all made */
                sorted = NULL;
            else if (strsort_detect_runs(keys, n_present, parts, parts * 8) != 1)
                sorted = strsort_run(keys, n_present, parts, &src,
                                     par ? pool : NULL, &tmp_hdr);
            if (!sorted) ok = false;
            else {
                /* 5. rank[position] = place in string order. */
                symrank_place_ctx_t pctx = { .sorted = sorted, .rank = rank };
                symrank_range(pool, par, symrank_place_fn, &pctx, n_present);
            }
            scratch_free(tmp_hdr);
            scratch_free(keys_hdr);
        }
    }
    scratch_free(zbuf_hdr);
    scratch_free(ptrs_hdr);
    scratch_free(lens_hdr);
    if (!ok || pool_cancelled(pool)) { scratch_free(res_hdr); return NULL; }
    *hdr_out = res_hdr;
    return r;
}

/* Insertion sort for small arrays — used as base case for merge sort */
void sort_insertion(const sort_cmp_ctx_t* ctx, int64_t* arr, int64_t n) {
    for (int64_t i = 1; i < n; i++) {
        int64_t key = arr[i];
        int64_t j = i - 1;
        while (j >= 0 && sort_cmp(ctx, arr[j], key) > 0) {
            arr[j + 1] = arr[j];
            j--;
        }
        arr[j + 1] = key;
    }
}

/* Single-threaded merge sort (recursive, with insertion sort base case) */
void sort_merge_recursive(const sort_cmp_ctx_t* ctx,
                                  int64_t* arr, int64_t* tmp, int64_t n) {
    if (n <= 64) {
        sort_insertion(ctx, arr, n);
        return;
    }
    int64_t mid = n / 2;
    sort_merge_recursive(ctx, arr, tmp, mid);
    sort_merge_recursive(ctx, arr + mid, tmp + mid, n - mid);

    /* Merge arr[0..mid) and arr[mid..n) into tmp, then copy back */
    int64_t i = 0, j = mid, k = 0;
    while (i < mid && j < n) {
        if (sort_cmp(ctx, arr[i], arr[j]) <= 0)
            tmp[k++] = arr[i++];
        else
            tmp[k++] = arr[j++];
    }
    while (i < mid) tmp[k++] = arr[i++];
    while (j < n) tmp[k++] = arr[j++];
    memcpy(arr, tmp, (size_t)n * sizeof(int64_t));
}

/* sort_phase1_ctx_t defined in exec_internal.h */

void sort_phase1_fn(void* arg, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    sort_phase1_ctx_t* ctx = (sort_phase1_ctx_t*)arg;
    for (int64_t chunk_idx = start; chunk_idx < end; chunk_idx++) {
        int64_t chunk_size = (ctx->nrows + ctx->n_chunks - 1) / ctx->n_chunks;
        int64_t lo = chunk_idx * chunk_size;
        int64_t hi = lo + chunk_size;
        if (hi > ctx->nrows) hi = ctx->nrows;
        if (lo >= hi) continue;
        sort_merge_recursive(ctx->cmp_ctx, ctx->indices + lo, ctx->tmp + lo, hi - lo);
    }
}

/* Merge two adjacent sorted runs: [lo..mid) and [mid..hi) from src into dst */
static void merge_runs(const sort_cmp_ctx_t* ctx,
                        const int64_t* src, int64_t* dst,
                        int64_t lo, int64_t mid, int64_t hi) {
    int64_t i = lo, j = mid, k = lo;
    while (i < mid && j < hi) {
        if (sort_cmp(ctx, src[i], src[j]) <= 0)
            dst[k++] = src[i++];
        else
            dst[k++] = src[j++];
    }
    while (i < mid) dst[k++] = src[i++];
    while (j < hi) dst[k++] = src[j++];
}

/* sort_merge_ctx_t defined in exec_internal.h */

void sort_merge_fn(void* arg, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    sort_merge_ctx_t* ctx = (sort_merge_ctx_t*)arg;
    for (int64_t pair_idx = start; pair_idx < end; pair_idx++) {
        int64_t lo = pair_idx * 2 * ctx->run_size;
        int64_t mid = lo + ctx->run_size;
        int64_t hi = mid + ctx->run_size;
        if (mid > ctx->nrows) mid = ctx->nrows;
        if (hi > ctx->nrows) hi = ctx->nrows;
        if (lo >= ctx->nrows) continue;
        if (mid >= hi) {
            /* Only one run — copy directly */
            memcpy(ctx->dst + lo, ctx->src + lo, (size_t)(hi - lo) * sizeof(int64_t));
        } else {
            merge_runs(ctx->cmp_ctx, ctx->src, ctx->dst, lo, mid, hi);
        }
    }
}

/* One merge round as merge paths: the output is cut into equal segments,
 * several per worker, and each segment finds where it starts in its pair of
 * runs by a binary search (the co-rank), so the last rounds -- one or two
 * pairs over every row -- run on every worker instead of one.  The merge is
 * the stable one of merge_runs: on equal rows the left run's row first. */
typedef struct {
    const sort_cmp_ctx_t* cmp;
    const int64_t*        src;
    int64_t*              dst;
    int64_t               n;
    int64_t               run;
    int64_t               seg;
} merge_path_ctx_t;

/* How many of the first d merged rows of L[0..nl) and R[0..nr) come from L. */
static int64_t merge_corank(const sort_cmp_ctx_t* cmp, const int64_t* L, int64_t nl,
                            const int64_t* R, int64_t nr, int64_t d) {
    int64_t lo = d > nr ? d - nr : 0;
    int64_t hi = d < nl ? d : nl;
    while (lo < hi) {
        int64_t i = lo + (hi - lo) / 2;
        int64_t j = d - i;
        /* L[i] precedes R[j-1]: more than i rows of L lie in the first d */
        if (j > 0 && sort_cmp(cmp, L[i], R[j - 1]) <= 0) lo = i + 1;
        else hi = i;
    }
    return lo;
}

static void merge_path_fn(void* arg, uint32_t wid, int64_t t, int64_t end) {
    (void)wid; (void)end;
    merge_path_ctx_t* c = (merge_path_ctx_t*)arg;
    int64_t a = t * c->seg, b = a + c->seg;
    if (b > c->n) b = c->n;
    while (a < b) {
        int64_t lo = a / (2 * c->run) * (2 * c->run);
        int64_t mid = lo + c->run, hi = lo + 2 * c->run;
        if (mid > c->n) mid = c->n;
        if (hi > c->n) hi = c->n;
        int64_t e = b < hi ? b : hi;
        if (mid >= hi) {
            memcpy(c->dst + a, c->src + a, (size_t)(e - a) * sizeof(int64_t));
            a = e;
            continue;
        }
        const int64_t* L = c->src + lo;
        const int64_t* R = c->src + mid;
        int64_t nl = mid - lo, nr = hi - mid;
        int64_t i = merge_corank(c->cmp, L, nl, R, nr, a - lo);
        int64_t j = (a - lo) - i;
        int64_t* out = c->dst + a;
        for (int64_t k = a; k < e; k++) {
            if (j >= nr || (i < nl && sort_cmp(c->cmp, L[i], R[j]) <= 0))
                *out++ = L[i++];
            else
                *out++ = R[j++];
        }
        a = e;
    }
}

void sort_merge_pass(ray_pool_t* pool, const sort_cmp_ctx_t* cmp,
                     const int64_t* src, int64_t* dst, int64_t nrows, int64_t run_size) {
    uint32_t nw = pool ? ray_pool_total_workers(pool) : 1;
    if (!pool || nw < 2) {
        sort_merge_ctx_t mctx = {
            .cmp_ctx = cmp, .src = src, .dst = dst,
            .nrows = nrows, .run_size = run_size,
        };
        sort_merge_fn(&mctx, 0, 0, (nrows + 2 * run_size - 1) / (2 * run_size));
        return;
    }
    uint32_t n_tasks = nw * 4;
    merge_path_ctx_t mc = {
        .cmp = cmp, .src = src, .dst = dst, .n = nrows, .run = run_size,
        .seg = (nrows + n_tasks - 1) / n_tasks,
    };
    ray_pool_dispatch_n(pool, merge_path_fn, &mc, n_tasks);
}

/* --------------------------------------------------------------------------
 * Parallel multi-key min/max prescan for composite radix sort.
 * Each worker scans all n_keys columns over its row range, then the main
 * thread merges per-worker results.
 * -------------------------------------------------------------------------- */

/* MK_PRESCAN_MAX_KEYS, mk_prescan_ctx_t defined in exec_internal.h */

void mk_prescan_fn(void* arg, uint32_t wid,
                           int64_t start, int64_t end) {
    mk_prescan_ctx_t* c = (mk_prescan_ctx_t*)arg;
    uint32_t nk = c->n_keys;
    int64_t* my_mins = c->pw_mins + (int64_t)wid * nk;
    int64_t* my_maxs = c->pw_maxs + (int64_t)wid * nk;

    for (uint32_t k = 0; k < nk; k++) {
        ray_t* col = c->vecs[k];
        int64_t kmin = my_mins[k], kmax = my_maxs[k];

        if (c->enum_ranks[k]) {
            const void* cdata = ray_data(col);
            int8_t ctype = col->type;
            uint8_t cattrs = col->attrs;
            const ray_sym_rank_t* ranks = c->enum_ranks[k];
            for (int64_t i = start; i < end; i++) {
                uint32_t raw = (uint32_t)ray_read_sym(cdata, i, ctype, cattrs);
                int64_t v = (int64_t)ray_sym_rank_of(ranks, raw);
                if (v < kmin) kmin = v;
                if (v > kmax) kmax = v;
            }
        } else if (col->type == RAY_I64 || col->type == RAY_TIMESPAN || col->type == RAY_TIMESTAMP) {
            const int64_t* d = (const int64_t*)ray_data(col);
            for (int64_t i = start; i < end; i++) {
                if (d[i] < kmin) kmin = d[i];
                if (d[i] > kmax) kmax = d[i];
            }
        } else if (col->type == RAY_F64) {
            const double* d = (const double*)ray_data(col);
            for (int64_t i = start; i < end; i++) {
                if (radix_f64_is_null(d[i])) continue;
                int64_t v = radix_f64_ord(d[i]);
                if (v < kmin) kmin = v;
                if (v > kmax) kmax = v;
            }
        } else if (col->type == RAY_I32 || col->type == RAY_DATE || col->type == RAY_TIME) {
            const int32_t* d = (const int32_t*)ray_data(col);
            for (int64_t i = start; i < end; i++) {
                int64_t v = (int64_t)d[i];
                if (v < kmin) kmin = v;
                if (v > kmax) kmax = v;
            }
        } else if (col->type == RAY_I16) {
            const int16_t* d = (const int16_t*)ray_data(col);
            for (int64_t i = start; i < end; i++) {
                int64_t v = (int64_t)d[i];
                if (v < kmin) kmin = v;
                if (v > kmax) kmax = v;
            }
        } else if (col->type == RAY_BOOL || col->type == RAY_U8) {
            const uint8_t* d = (const uint8_t*)ray_data(col);
            for (int64_t i = start; i < end; i++) {
                int64_t v = (int64_t)d[i];
                if (v < kmin) kmin = v;
                if (v > kmax) kmax = v;
            }
        }

        my_mins[k] = kmin;
        my_maxs[k] = kmax;
    }
}

/* Decode sorted radix keys directly into a typed output vector.
 * Sequential writes — no random access. */
static void radix_decode_into(void* dst, int8_t type, const uint64_t* sorted_keys,
                               int64_t n, bool desc) {
    if (type == RAY_I64 || type == RAY_TIMESPAN || type == RAY_TIMESTAMP) {
        int64_t* d = (int64_t*)dst;
        if (desc)
            for (int64_t i = 0; i < n; i++)
                d[i] = (int64_t)(~sorted_keys[i] ^ ((uint64_t)1 << 63));
        else
            for (int64_t i = 0; i < n; i++)
                d[i] = (int64_t)(sorted_keys[i] ^ ((uint64_t)1 << 63));
    } else if (type == RAY_F64) {
        double* d = (double*)dst;
        for (int64_t i = 0; i < n; i++) {
            uint64_t k = desc ? ~sorted_keys[i] : sorted_keys[i];
            /* Inverse of encode: positive originals have MSB=1 in key (flip sign bit),
             * negative originals have MSB=0 in key (flip all bits). */
            uint64_t mask = (k >> 63) ? ((uint64_t)1 << 63) : ~(uint64_t)0;
            uint64_t bits = k ^ mask;
            memcpy(&d[i], &bits, 8);
        }
    } else if (type == RAY_F32) {
        float* d = (float*)dst;
        for (int64_t i = 0; i < n; i++) {
            uint32_t k = (uint32_t)sorted_keys[i];
            if (desc) k = ~k;
            uint32_t mask = (k >> 31) ? ((uint32_t)1 << 31) : ~(uint32_t)0;
            uint32_t bits = k ^ mask;
            memcpy(&d[i], &bits, 4);
        }
    } else if (type == RAY_I32 || type == RAY_DATE || type == RAY_TIME) {
        int32_t* d = (int32_t*)dst;
        if (desc)
            for (int64_t i = 0; i < n; i++)
                d[i] = (int32_t)((uint32_t)(~sorted_keys[i]) ^ ((uint32_t)1 << 31));
        else
            for (int64_t i = 0; i < n; i++)
                d[i] = (int32_t)((uint32_t)sorted_keys[i] ^ ((uint32_t)1 << 31));
    } else if (type == RAY_I16) {
        int16_t* d = (int16_t*)dst;
        if (desc)
            for (int64_t i = 0; i < n; i++)
                d[i] = (int16_t)((uint16_t)(~sorted_keys[i]) ^ ((uint16_t)1 << 15));
        else
            for (int64_t i = 0; i < n; i++)
                d[i] = (int16_t)((uint16_t)sorted_keys[i] ^ ((uint16_t)1 << 15));
    } else if (type == RAY_BOOL || type == RAY_U8) {
        uint8_t* d = (uint8_t*)dst;
        if (desc)
            for (int64_t i = 0; i < n; i++) d[i] = (uint8_t)(~sorted_keys[i]);
        else
            for (int64_t i = 0; i < n; i++) d[i] = (uint8_t)sorted_keys[i];
    }
}

/* ---- Rank-then-compose (multi-key sorts whose composite overflows) ----
 *
 * A key is either written into the composite as it is (its value less its
 * minimum, as the direct composite does) or replaced by its dense rank: a
 * single-key sort of it, then a rank per row that grows where the sorted
 * order sees the next distinct value.  Only as many keys are ranked as the
 * 64 bits need, the widest first: each costs a full sort of its own. */

/* A key the composite may hold as it is: an integer-family value, whose null
 * sentinel is its type's smallest value (first ascending, last descending, as
 * the comparator's default places a null), or a SYM key through its lexical
 * ranks.  A float key is always ranked: the comparator ties -0.0 with 0.0. */
static inline bool rc_raw_type(int8_t t) {
    return t == RAY_I64 || t == RAY_TIMESTAMP || t == RAY_I32 || t == RAY_DATE ||
           t == RAY_TIME || t == RAY_I16 || t == RAY_BOOL || t == RAY_U8 ||
           RAY_IS_SYM(t);
}

static inline int64_t rc_raw_val(ray_t* col, int64_t i, const ray_sym_rank_t* sr) {
    if (sr)
        return (int64_t)ray_sym_rank_of(sr, (uint32_t)ray_read_sym(ray_data(col), i,
                                                                    col->type, col->attrs));
    switch (col->type) {
    case RAY_I64: case RAY_TIMESTAMP:
        return ((const int64_t*)ray_data(col))[i];
    case RAY_I32: case RAY_DATE: case RAY_TIME:
        return (int64_t)((const int32_t*)ray_data(col))[i];
    case RAY_I16:
        return (int64_t)((const int16_t*)ray_data(col))[i];
    default:   /* RAY_BOOL, RAY_U8 */
        return (int64_t)((const uint8_t*)ray_data(col))[i];
    }
}

/* One key's sorted rows, by tasks of `chunk` sorted positions (a multiple
 * of 64, so each task owns whole words of the run-start bitmap): the scan
 * marks where a new value starts (the comparator's ties: nulls placed by
 * nf, -0.0 tied with 0.0, as the merge sort over the same key would) and
 * measures the runs of equal values; the fill writes each row's dense rank
 * from the starts before it. */
typedef struct {
    const sort_cmp_ctx_t* cmp;
    const int64_t*        sorted;
    int64_t               n;
    int64_t               chunk;
    uint64_t*             starts;   /* bit i: sorted position i starts a run */
    int64_t*              steps;    /* per task: run starts after position 0 */
    int64_t*              first;    /* per task: its first run start, -1: none */
    int64_t*              last;     /* per task: its last run start */
    int64_t*              gap;      /* per task: its longest run between two of its starts */
    uint32_t*             rank;     /* fill: out, by row */
} rc_dense_ctx_t;

static void rc_dense_scan_fn(void* arg, uint32_t wid, int64_t t, int64_t end) {
    (void)wid; (void)end;
    rc_dense_ctx_t* c = (rc_dense_ctx_t*)arg;
    int64_t lo = t * c->chunk, hi = lo + c->chunk;
    if (hi > c->n) hi = c->n;
    int64_t steps = 0, first = -1, last = -1, gap = 0;
    for (int64_t w = lo >> 6; w < (hi + 63) >> 6; w++) c->starts[w] = 0;
    for (int64_t i = lo; i < hi; i++) {
        if (i > 0 && sort_cmp(c->cmp, c->sorted[i - 1], c->sorted[i]) == 0) continue;
        if (i > 0) steps++;
        c->starts[i >> 6] |= 1ULL << (i & 63);
        if (first < 0) first = i;
        else if (i - last > gap) gap = i - last;
        last = i;
    }
    c->steps[t] = steps;
    c->first[t] = first;
    c->last[t] = last;
    c->gap[t] = gap;
}

static void rc_dense_fill_fn(void* arg, uint32_t wid, int64_t t, int64_t end) {
    (void)wid; (void)end;
    rc_dense_ctx_t* c = (rc_dense_ctx_t*)arg;
    int64_t lo = t * c->chunk, hi = lo + c->chunk;
    if (hi > c->n) hi = c->n;
    uint32_t cur = (uint32_t)c->steps[t];   /* the starts before lo, past position 0 */
    for (int64_t i = lo; i < hi; i++) {
        if (i > 0 && (c->starts[i >> 6] >> (i & 63) & 1)) cur++;
        c->rank[c->sorted[i]] = cur;
    }
}

/* Runs of equal leading keys sorted by the other keys, then by row: tasks
 * take the runs starting in their positions. */
typedef struct {
    const sort_cmp_ctx_t* cmp;      /* the keys after the leading one */
    int64_t*              idx;      /* in/out: rows in leading-key order */
    int64_t*              tmp;
    const uint64_t*       starts;
    int64_t               n;
    int64_t               chunk;
} rc_refine_ctx_t;

static inline int rc_cmp_row(const sort_cmp_ctx_t* c, int64_t a, int64_t b) {
    int r = sort_cmp(c, a, b);
    return r ? r : (a > b) - (a < b);
}

static void rc_sort_run(const sort_cmp_ctx_t* c, int64_t* a, int64_t* tmp, int64_t m) {
    if (m <= 16) {
        for (int64_t i = 1; i < m; i++) {
            int64_t x = a[i], j = i - 1;
            while (j >= 0 && rc_cmp_row(c, a[j], x) > 0) { a[j + 1] = a[j]; j--; }
            a[j + 1] = x;
        }
        return;
    }
    int64_t h = m / 2;
    rc_sort_run(c, a, tmp, h);
    rc_sort_run(c, a + h, tmp + h, m - h);
    if (rc_cmp_row(c, a[h - 1], a[h]) < 0) return;
    int64_t i = 0, j = h, k = 0;
    while (i < h && j < m) tmp[k++] = rc_cmp_row(c, a[i], a[j]) < 0 ? a[i++] : a[j++];
    while (i < h) tmp[k++] = a[i++];
    while (j < m) tmp[k++] = a[j++];
    memcpy(a, tmp, (size_t)m * sizeof(int64_t));
}

/* The first run start at or after position p (n: none). */
static inline int64_t rc_next_start(const uint64_t* starts, int64_t p, int64_t n) {
    if (p >= n) return n;
    int64_t w = p >> 6;
    uint64_t x = starts[w] & (~0ULL << (p & 63));
    int64_t nw = (n + 63) >> 6;
    while (!x) {
        if (++w >= nw) return n;
        x = starts[w];
    }
    int64_t q = (w << 6) + __builtin_ctzll(x);
    return q < n ? q : n;
}

static void rc_refine_fn(void* arg, uint32_t wid, int64_t t, int64_t end) {
    (void)wid; (void)end;
    rc_refine_ctx_t* c = (rc_refine_ctx_t*)arg;
    int64_t lo = t * c->chunk, hi = lo + c->chunk;
    if (hi > c->n) hi = c->n;
    int64_t p = rc_next_start(c->starts, lo, c->n);
    while (p < hi) {
        int64_t q = rc_next_start(c->starts, p + 1, c->n);
        if (q - p > 1) rc_sort_run(c->cmp, c->idx + p, c->tmp + p, q - p);
        p = q;
    }
}

typedef struct {
    ray_t* const*                cols;
    uint32_t                     n_cols;
    const uint32_t* const*       ranks;   /* per key: dense ranks by row, or NULL: as it is */
    const ray_sym_rank_t* const* sym;     /* per key: SYM lexical ranks, or NULL */
    const int64_t*               mins;
    const uint64_t*              ranges;
    const uint8_t*               descs;
    const uint8_t*               shifts;
    uint64_t*                    keys;    /* out */
    int64_t*                     idx;     /* out: iota */
} rc_compose_ctx_t;

static void rc_compose_fn(void* arg, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    rc_compose_ctx_t* c = (rc_compose_ctx_t*)arg;
    for (int64_t i = start; i < end; i++) {
        uint64_t composite = 0;
        for (uint32_t k = 0; k < c->n_cols; k++) {
            uint64_t part;
            if (c->ranks[k]) {
                part = c->ranks[k][i];   /* already in the key's direction */
            } else {
                part = (uint64_t)rc_raw_val(c->cols[k], i, c->sym[k]) - (uint64_t)c->mins[k];
                if (c->descs[k]) part = c->ranges[k] - part;
            }
            composite |= part << c->shifts[k];
        }
        c->keys[i] = composite;
        c->idx[i] = i;
    }
}

static inline uint8_t rc_bits(uint64_t range) {
    uint8_t b = 1;
    while (b < 64 && ((uint64_t)1 << b) <= range) b++;
    return b;
}

static ray_t* sort_indices_ex(ray_t** cols, uint8_t* descs, uint8_t* nulls_first,
                               uint32_t n_cols, int64_t nrows,
                               uint64_t** sorted_keys_out, ray_t** keys_hdr_out,
                               const ray_sym_rank_t* const* prepared_ranks);

/* One key sorted alone in direction `desc`, its runs of equal values
 * scanned (rc_dense_scan_fn).  rc_key_ranks then gives its dense ranks by
 * row; rc_key_free releases both. */
typedef struct {
    ray_t*    sk;        /* I64 rows in key order */
    ray_t*    buf_hdr;   /* starts bitmap + per-task arrays */
    uint64_t* starts;
    int64_t*  steps;
    uint32_t  n_tasks;
    int64_t   chunk;
    int64_t   runs;      /* distinct values */
    int64_t   max_run;
    ray_t*    col_arg[1];
    uint8_t   desc_arg[1];
    uint8_t   nf_arg[1];
} rc_key_t;

static void rc_key_free(rc_key_t* k) {
    if (k->sk) ray_release(k->sk);
    scratch_free(k->buf_hdr);
    k->sk = NULL; k->buf_hdr = NULL;
}

/* False on OOM or a cancel (nothing left to free). */
static bool rc_key_sort(rc_key_t* k, ray_t* col, uint8_t desc, uint8_t nf,
                        int64_t nrows, ray_pool_t* pool) {
    memset(k, 0, sizeof(*k));
    k->col_arg[0] = col; k->desc_arg[0] = desc; k->nf_arg[0] = nf;
    ray_t* sk = sort_indices_ex(k->col_arg, k->desc_arg, k->nf_arg, 1, nrows, NULL, NULL, NULL);
    if (!sk || RAY_IS_ERR(sk)) {
        if (sk) ray_error_free(sk);   /* a cancel or oom: the outer sort answers its own */
        return false;
    }
    k->sk = sk;
    uint32_t n_tasks = (pool && nrows >= SMALL_POOL_THRESHOLD)
                       ? ray_pool_total_workers(pool) : 1;
    if (n_tasks < 1) n_tasks = 1;
    int64_t chunk = ((nrows + n_tasks - 1) / n_tasks + 63) & ~(int64_t)63;
    n_tasks = (uint32_t)((nrows + chunk - 1) / chunk);
    int64_t words = (nrows + 63) >> 6;
    k->starts = (uint64_t*)scratch_alloc(&k->buf_hdr,
                    (size_t)words * sizeof(uint64_t) + (size_t)n_tasks * 4 * sizeof(int64_t));
    if (!k->starts) { rc_key_free(k); return false; }
    k->steps = (int64_t*)(k->starts + words);
    int64_t* first = k->steps + n_tasks;
    int64_t* last = first + n_tasks;
    int64_t* gap = last + n_tasks;
    k->n_tasks = n_tasks;
    k->chunk = chunk;
    sort_cmp_ctx_t cctx = {
        .vecs = k->col_arg, .desc = k->desc_arg, .nulls_first = k->nf_arg, .n_sort = 1,
    };
    rc_dense_ctx_t dc = {
        .cmp = &cctx, .sorted = (const int64_t*)ray_data(sk), .n = nrows,
        .chunk = chunk, .starts = k->starts, .steps = k->steps,
        .first = first, .last = last, .gap = gap,
    };
    symrank_tasks(pool, rc_dense_scan_fn, &dc, n_tasks);
    if (n_tasks > 1 && pool_cancelled(pool)) { rc_key_free(k); return false; }
    /* steps become the starts before each task; runs measured across tasks */
    int64_t total = 0, prev = 0, max_run = 0;
    for (uint32_t t = 0; t < n_tasks; t++) {
        int64_t c = k->steps[t];
        k->steps[t] = total;
        total += c;
        if (first[t] >= 0) {
            if (first[t] - prev > max_run) max_run = first[t] - prev;
            if (gap[t] > max_run) max_run = gap[t];
            prev = last[t];
        }
    }
    if (nrows - prev > max_run) max_run = nrows - prev;
    k->runs = total + 1;
    k->max_run = max_run;
    return true;
}

/* Dense ranks by row (0 for the key's first value); the caller
 * scratch_free()s *hdr_out.  NULL on OOM or a cancel. */
static uint32_t* rc_key_ranks(rc_key_t* k, int64_t nrows, ray_pool_t* pool, ray_t** hdr_out) {
    uint32_t* r = (uint32_t*)scratch_alloc(hdr_out, (size_t)nrows * sizeof(uint32_t));
    if (!r) return NULL;
    rc_dense_ctx_t dc = {
        .sorted = (const int64_t*)ray_data(k->sk), .n = nrows, .chunk = k->chunk,
        .starts = k->starts, .steps = k->steps, .rank = r,
    };
    symrank_tasks(pool, rc_dense_fill_fn, &dc, k->n_tasks);
    if (k->n_tasks > 1 && pool_cancelled(pool)) {
        scratch_free(*hdr_out); *hdr_out = NULL;
        return NULL;
    }
    return r;
}

/* Rows in the order of every key, from the leading key's sort: each run of
 * equal leading keys sorted by the other keys, ties by row.  Writes `out`.
 * False on OOM or a cancel. */
static bool rc_refine_runs(rc_key_t* k, ray_t** cols, uint8_t* descs, uint8_t* nulls_first,
                           uint32_t n_cols, int64_t nrows, ray_pool_t* pool, int64_t* out) {
    ray_t* tmp_hdr = NULL;
    int64_t* tmp = (int64_t*)scratch_alloc(&tmp_hdr, (size_t)nrows * sizeof(int64_t));
    if (!tmp) return false;
    memcpy(out, ray_data(k->sk), (size_t)nrows * sizeof(int64_t));
    sort_cmp_ctx_t rest = {
        .vecs = cols + 1, .desc = descs ? descs + 1 : NULL,
        .nulls_first = nulls_first ? nulls_first + 1 : NULL, .n_sort = n_cols - 1,
    };
    rc_refine_ctx_t rc = {
        .cmp = &rest, .idx = out, .tmp = tmp, .starts = k->starts,
        .n = nrows, .chunk = k->chunk,
    };
    symrank_tasks(pool, rc_refine_fn, &rc, k->n_tasks);
    scratch_free(tmp_hdr);
    return !(k->n_tasks > 1 && pool_cancelled(pool));
}

/* Refining runs pays a comparison sort per run, one task each: taken while
 * the longest run stays within a small share of the rows. */
static inline bool rc_refine_ok(const rc_key_t* k, int64_t nrows) {
    int64_t lim = nrows / ((int64_t)k->n_tasks * 8);
    if (lim < 65536) lim = 65536;
    return k->max_run <= lim;
}

/* Dense ranks by row of one key in direction `desc` (0 for its first
 * value), from a single-key sort of it; *top_out = the largest rank.  The
 * caller scratch_free()s *hdr_out.  NULL on OOM or a cancel. */
static uint32_t* rc_rank_key(ray_t* col, uint8_t desc, uint8_t nf, int64_t nrows,
                             ray_pool_t* pool, ray_t** hdr_out, uint32_t* top_out) {
    *hdr_out = NULL;
    rc_key_t k;
    if (!rc_key_sort(&k, col, desc, nf, nrows, pool)) return NULL;
    uint32_t* r = rc_key_ranks(&k, nrows, pool, hdr_out);
    *top_out = (uint32_t)(k.runs - 1);
    rc_key_free(&k);
    return r;
}

/* Sort columns and return index array (extended: optionally returns sorted keys).
 * cols:        array of n_cols vectors (sort keys, most significant first)
 * descs:       array of n_cols flags (0=asc, 1=desc), or NULL for all-asc
 * nulls_first: array of n_cols flags (0=nulls last, 1=nulls first), or NULL
 *              to take the default from sort_nulls_first — a null is the
 *              smallest value, so nulls first for asc, last for desc
 * n_cols:      number of sort key columns (composite radix encode is used
 *              up to 16 keys; wider sorts take the merge-sort fallback)
 * nrows:       number of rows in each column
 * sorted_keys_out: if non-NULL, receives sorted radix keys (caller frees keys_hdr_out)
 * keys_hdr_out:    if non-NULL, receives scratch header for sorted_keys_out
 * prepared_ranks: optional borrowed lexical ranks; caller retains ownership
 * Returns:     ray_t* I64 vector of sorted indices (caller owns), or RAY_ERROR */
static ray_t* sort_indices_ex(ray_t** cols, uint8_t* descs, uint8_t* nulls_first,
                               uint32_t n_cols, int64_t nrows,
                               uint64_t** sorted_keys_out, ray_t** keys_hdr_out,
                               const ray_sym_rank_t* const* prepared_ranks) {
    if (n_cols == 0 || nrows <= 0)
        return ray_vec_new(RAY_I64, 0);
    /* No n_cols cap here: the composite-radix fast path below (`fits`)
     * uses a fixed-16-key encode context and gates itself on n_cols <= 16;
     * anything wider (or any key type it declines) falls through to the
     * generic comparator-based merge sort, which is n_cols-unbounded. */

    /* Allocate index array */
    ray_t* indices_hdr;
    int64_t* indices = (int64_t*)scratch_alloc(&indices_hdr,
                            (size_t)nrows * sizeof(int64_t));
    if (!indices) return ray_error("oom", NULL);
    bool iota_done = false;

    /* --- Radix sort fast path ------------------------------------------------
     * Try radix sort for integer/float/enum keys.  Falls back to merge sort
     * for unsupported types (SYM with arbitrary strings, mixed types, etc.). */
    bool radix_done = false;
    int64_t* sorted_idx = indices;  /* may point to itmp after radix sort */
    ray_t* radix_itmp_hdr = NULL;   /* kept alive until we copy out */
    ray_t* enum_rank_hdrs_hdr;
    ray_t** enum_rank_hdrs = (ray_t**)scratch_calloc(&enum_rank_hdrs_hdr,
                                 (size_t)n_cols * sizeof(ray_t*));
    if (!enum_rank_hdrs) { scratch_free(indices_hdr); return ray_error("oom", NULL); }

    if (nrows > 64) {
        /* RAY_STR single-key fast path — dedicated MSD byte-radix
         * sort.  Handles variable-width strings, nulls, and DESC
         * internally; skips the rest of sort_indices_ex on success. */
        if (n_cols == 1 && cols[0]->type == RAY_STR) {
            bool desc = descs ? descs[0] : 0;
            bool nf   = nulls_first ? nulls_first[0] : sort_nulls_first((uint8_t)desc);
            if (sort_str_msd_inplace(indices, nrows, cols[0], desc, nf)) {
                sorted_idx = indices;
                iota_done = true;
                radix_done = true;
                goto str_msd_done;
            }
            /* OOM — fall through to comparison merge sort. */
        }

        /* Check if all sort keys are radix-sortable types.
         * RAY_STR and RAY_GUID are accepted for multi-key sorts only:
         * they have no packed uint64 encoding, so the composite-radix
         * path can't fit them, but the rank-then-compose fallback handles
         * them via single-key sort_indices_ex recursion (which hits the
         * RAY_STR MSD byte-radix path for strings, or the merge-sort
         * path with the new RAY_GUID comparator for guids). */
        bool can_radix = true;
        bool has_wide_key = false;  /* RAY_STR or RAY_GUID — forces rank fallback */
        for (uint32_t k = 0; k < n_cols; k++) {
            if (!cols[k]) { can_radix = false; break; }
            int8_t t = cols[k]->type;
            if (t == RAY_STR || t == RAY_GUID) { has_wide_key = true; continue; }
            /* Reuse the single-key float transform, then radix-compose ranks. */
            if (t == RAY_F32 && n_cols != 1) { has_wide_key = true; continue; }
            if (t != RAY_I64 && t != RAY_F64 && t != RAY_F32 &&
                t != RAY_I32 && t != RAY_I16 &&
                t != RAY_BOOL && t != RAY_U8 && t != RAY_SYM &&
                t != RAY_DATE && t != RAY_TIME && t != RAY_TIMESTAMP) {
                can_radix = false; break;
            }
        }
        /* Single-key wide types: RAY_STR has its own MSD fast path above;
         * single-key RAY_GUID falls through to merge sort with the new
         * comparator. In both cases the multi-key composite path is not
         * applicable, so disable the radix branch. */
        if (has_wide_key && n_cols == 1) can_radix = false;

        if (can_radix) {
            ray_pool_t* pool = ray_pool_get();

            /* Build SYM rank mappings (intern_id -> sorted rank by string) */
            ray_t* enum_ranks_hdr;
            const ray_sym_rank_t** enum_ranks = (const ray_sym_rank_t**)scratch_calloc(&enum_ranks_hdr,
                                         (size_t)n_cols * sizeof(ray_sym_rank_t*));
            if (enum_ranks) {
                for (uint32_t k = 0; k < n_cols; k++) {
                    if (RAY_IS_SYM(cols[k]->type)) {
                        enum_ranks[k] = prepared_ranks ? prepared_ranks[k] : NULL;
                        if (!enum_ranks[k])
                            enum_ranks[k] = build_sym_rank(cols[k], nrows,
                                                           &enum_rank_hdrs[k]);
                        if (!enum_ranks[k]) { can_radix = false; break; }
                    }
                }
            } else {
                can_radix = false;
            }

            if (can_radix && n_cols == 1) {
                /* --- Single-key sort --- */
                uint8_t key_nbytes_max = radix_key_bytes(cols[0]->type);
                /* Narrow-int + has_nulls uses a +1-shifted encoding so
                 * the null sentinel sits one byte beyond the data
                 * range; reserve that extra byte for the radix pass. */
                if (ray_vec_may_have_nulls(cols[0]) &&
                    (cols[0]->type == RAY_BOOL || cols[0]->type == RAY_U8 ||
                     cols[0]->type == RAY_I16) &&
                    key_nbytes_max < 8) {
                    key_nbytes_max++;
                }

                /* Skip pool for small arrays - dispatch overhead dominates */
                ray_pool_t* sk_pool = (nrows >= SMALL_POOL_THRESHOLD) ? pool : NULL;

                /* Encode keys (needed by all paths) */
                ray_t *keys_hdr;
                uint64_t* keys = (uint64_t*)scratch_alloc(&keys_hdr,
                                    (size_t)nrows * sizeof(uint64_t));
                if (keys) {
                    bool desc = descs ? descs[0] : 0;
                    bool nf = nulls_first ? nulls_first[0]
                                          : sort_nulls_first((uint8_t)desc);
                    radix_encode_ctx_t enc = {
                        .keys = keys, .indices = indices,
                        .data = ray_data(cols[0]),
                        .col = cols[0],
                        .type = cols[0]->type,
                        .col_attrs = cols[0]->attrs,
                        .desc = desc,
                        .nulls_first = nf,
                        .enum_rank = enum_ranks[0], .n_keys = 1,
                    };
                    if (sk_pool)
                        ray_pool_dispatch(sk_pool, radix_encode_fn, &enc, nrows);
                    else
                        radix_encode_fn(&enc, 0, 0, nrows);
                    iota_done = true;

                    if (nrows <= RADIX_SORT_THRESHOLD) {
                        /* Introsort on encoded keys - faster than multi-pass
                         * radix for small arrays (avoids scatter overhead). */
                        key_introsort(keys, indices, nrows);
                        sorted_idx = indices;
                        radix_done = true;
                    } else {
                        /* Data-range-adaptive byte count: scan encoded keys
                         * to skip bytes that are uniform across all values,
                         * avoiding wasteful histogram passes. */
                        uint8_t key_nbytes = compute_key_nbytes(
                            sk_pool, keys, nrows, key_nbytes_max);

                        /* Try packed radix sort: pack key + index into one
                         * uint64_t to halve memory traffic per pass.
                         * Feasible when key_nbytes*8 + index_bits <= 64. */
                        uint8_t idx_bits = 0;
                        { int64_t nn = nrows; while (nn > 0) { idx_bits++; nn >>= 1; } }
                        bool use_packed = (key_nbytes <= 3
                                           && key_nbytes * 8 + idx_bits <= 64);

                        if (use_packed) {
                            uint8_t key_bits = key_nbytes * 8;
                            ray_t *ptmp_hdr;
                            uint64_t* ptmp = (uint64_t*)scratch_alloc(&ptmp_hdr,
                                                (size_t)nrows * sizeof(uint64_t));
                            if (ptmp) {
                                /* Fuse packing with sortedness + reverse detection */
                                uint32_t pd_nw = sk_pool ? ray_pool_total_workers(sk_pool) : 1;
                                int64_t pd_pw[pd_nw], pd_nr[pd_nw], pd_eq[pd_nw];
                                memset(pd_pw, 0, (size_t)pd_nw * sizeof(int64_t));
                                memset(pd_nr, 0, (size_t)pd_nw * sizeof(int64_t));
                                memset(pd_eq, 0, (size_t)pd_nw * sizeof(int64_t));
                                uint64_t key_mask_pd =
                                    (key_bits < 64) ? ((1ULL << key_bits) - 1) : ~0ULL;
                                packed_detect_ctx_t pd_ctx = {
                                    .keys = keys, .key_bits = key_bits,
                                    .key_mask = key_mask_pd,
                                    .pw_unsorted = pd_pw, .pw_not_reverse = pd_nr,
                                    .pw_equal = pd_eq,
                                };

                                if (sk_pool)
                                    ray_pool_dispatch(sk_pool, packed_detect_fn, &pd_ctx, nrows);
                                else
                                    packed_detect_fn(&pd_ctx, 0, 0, nrows);

                                /* Aggregate sortedness results */
                                int64_t total_unsorted = 0, total_not_rev = 0, total_equal = 0;
                                for (uint32_t t = 0; t < pd_nw; t++) {
                                    total_unsorted += pd_pw[t];
                                    total_not_rev += pd_nr[t];
                                    total_equal += pd_eq[t];
                                }
                                /* Check cross-task boundaries */
                                int64_t grain = RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS;
                                uint64_t key_mask_s =
                                    (key_bits < 64) ? ((1ULL << key_bits) - 1) : ~0ULL;
                                for (int64_t b = grain; b < nrows; b += grain) {
                                    uint64_t ka = keys[b-1] & key_mask_s;
                                    uint64_t kb2 = keys[b] & key_mask_s;
                                    if (kb2 < ka) total_unsorted++;
                                    else if (kb2 > ka) total_not_rev++;
                                    else total_equal++;
                                }

                                if (total_unsorted == 0) {
                                    /* Already sorted - identity permutation */
                                    sorted_idx = indices;
                                    radix_done = true;
                                } else if (total_not_rev == 0 && nrows > 1 && total_equal == 0) {
                                    /* Strictly reverse-sorted: reverse in O(n). */
                                    for (int64_t i = 0; i < nrows; i++)
                                        indices[i] = nrows - 1 - i;
                                    sorted_idx = indices;
                                    radix_done = true;
                                } else if (total_not_rev == 0 && nrows > 1) {
                                    /* Reverse-sorted with ties: emit the runs of
                                     * equal keys in reverse run order, each run
                                     * in its original row order, so ties stay
                                     * stable.  A plain n-1-i mirrored every
                                     * plateau of duplicates. */
                                    int64_t out = 0;
                                    int64_t run_end = nrows;
                                    while (run_end > 0) {
                                        int64_t run_start = run_end - 1;
                                        uint64_t kr = keys[run_start] & key_mask_s;
                                        while (run_start > 0 &&
                                               (keys[run_start - 1] & key_mask_s) == kr)
                                            run_start--;
                                        for (int64_t i = run_start; i < run_end; i++)
                                            indices[out++] = i;
                                        run_end = run_start;
                                    }
                                    sorted_idx = indices;
                                    radix_done = true;
                                } else {
                                    /* Packed radix sort - half the memory traffic */
                                    uint64_t* sorted = packed_radix_sort_run(
                                        sk_pool, keys, ptmp, nrows, key_nbytes);

                                    if (sorted) {
                                        uint64_t idx_mask =
                                            (idx_bits < 64) ? ((1ULL << idx_bits) - 1) : ~0ULL;

                                        /* Packed path: keys are truncated to key_bits,
                                         * not full 64-bit encoded keys — can't decode. */
                                        packed_unpack_ctx_t up = {
                                            .sorted = sorted, .indices = indices,
                                            .keys_out = NULL,
                                            .key_bits = key_bits,
                                            .idx_mask = idx_mask, .key_mask = 0,
                                            .extract_keys = false,
                                        };
                                        if (sk_pool)
                                            ray_pool_dispatch(sk_pool, packed_unpack_fn, &up, nrows);
                                        else
                                            packed_unpack_fn(&up, 0, 0, nrows);

                                        sorted_idx = indices;
                                        radix_done = true;
                                    }
                                }
                            }
                            scratch_free(ptmp_hdr);
                        } else {
                            /* Non-packed path: detect sortedness first */
                            double us_frac2 = detect_sortedness(sk_pool, keys, nrows);
                            if (us_frac2 == 0.0) {
                                sorted_idx = indices;
                                radix_done = true;
                            }
                            /* Standard dual-array radix sort */
                            if (!radix_done) {
                                ray_t *ktmp_hdr, *itmp_hdr;
                                uint64_t* ktmp = (uint64_t*)scratch_alloc(&ktmp_hdr,
                                                    (size_t)nrows * sizeof(uint64_t));
                                int64_t*  itmp = (int64_t*)scratch_alloc(&itmp_hdr,
                                                    (size_t)nrows * sizeof(int64_t));
                                if (ktmp && itmp) {
                                    bool want_sk = sorted_keys_out
                                        && !RAY_IS_SYM(cols[0]->type);
                                    uint64_t* sk_out = NULL;
                                    sorted_idx = msd_radix_sort_run(sk_pool, keys, indices,
                                                                     ktmp, itmp, nrows,
                                                                     key_nbytes,
                                                                     want_sk ? &sk_out : NULL);
                                    radix_done = (sorted_idx != NULL);
                                    if (radix_done && want_sk && sk_out) {
                                        *sorted_keys_out = sk_out;
                                        if (sk_out == ktmp) {
                                            *keys_hdr_out = ktmp_hdr;
                                            ktmp_hdr = NULL;
                                        } else {
                                            /* Even number of radix passes:
                                             * sorted keys ended up in the
                                             * original keys buffer. */
                                            *keys_hdr_out = keys_hdr;
                                            keys_hdr = NULL;
                                        }
                                    }
                                }
                                if (ktmp_hdr) scratch_free(ktmp_hdr);
                                if (sorted_idx != itmp) scratch_free(itmp_hdr);
                                else radix_itmp_hdr = itmp_hdr;
                            }
                        }
                    }
                }
                scratch_free(keys_hdr);

            } else if (can_radix && n_cols > 1) {
                /* --- Multi-key composite radix sort --- */
                ray_t* minmax_hdr;
                int64_t* minmax = (int64_t*)scratch_alloc(&minmax_hdr,
                                      2 * (size_t)n_cols * sizeof(int64_t));
              if (minmax) {
                int64_t* mins = minmax;
                int64_t* maxs = minmax + n_cols;
                /* Wider accumulator: up to 16 keys * 63 bits = 1008,
                 * which would wrap a uint8_t and let an oversized
                 * budget falsely pass the <=64 fits check. */
                uint16_t total_bits = 0;
                bool fits = true;

                /* A null-bearing F64 key packs its nulls into a reserved
                 * slot below its minimum (radix_key_bounds_finish), so it
                 * stays on the composite with the placement the comparator
                 * gives, at every row count. */
                ray_pool_t* mk_prescan_pool = (nrows >= SMALL_POOL_THRESHOLD) ? pool : NULL;
                if (has_wide_key) {
                    /* RAY_STR / RAY_GUID can't be packed into a composite
                     * uint64 key.  Force the rank-then-compose fallback. */
                    total_bits = UINT16_MAX;
                    fits = false;
                } else if (n_cols <= MK_PRESCAN_MAX_KEYS && mk_prescan_pool) {
                    uint32_t nw = ray_pool_total_workers(mk_prescan_pool);
                    size_t pw_count = (size_t)nw * n_cols;
                    int64_t pw_mins_stack[512], pw_maxs_stack[512];
                    ray_t *pw_mins_hdr = NULL, *pw_maxs_hdr = NULL;
                    int64_t* pw_mins = (pw_count <= 512)
                        ? pw_mins_stack
                        : (int64_t*)scratch_alloc(&pw_mins_hdr, pw_count * sizeof(int64_t));
                    int64_t* pw_maxs = (pw_count <= 512)
                        ? pw_maxs_stack
                        : (int64_t*)scratch_alloc(&pw_maxs_hdr, pw_count * sizeof(int64_t));
                    for (size_t i = 0; i < pw_count; i++) {
                        pw_mins[i] = INT64_MAX;
                        pw_maxs[i] = INT64_MIN;
                    }
                    mk_prescan_ctx_t pctx = {
                        .vecs = cols, .enum_ranks = enum_ranks,
                        .n_keys = n_cols, .nrows = nrows, .n_workers = nw,
                        .pw_mins = pw_mins, .pw_maxs = pw_maxs,
                    };
                    ray_pool_dispatch(mk_prescan_pool, mk_prescan_fn, &pctx, nrows);

                    /* Merge per-worker results */
                    for (uint32_t k = 0; k < n_cols; k++) {
                        int64_t kmin = INT64_MAX, kmax = INT64_MIN;
                        for (uint32_t w = 0; w < nw; w++) {
                            int64_t wmin = pw_mins[w * n_cols + k];
                            int64_t wmax = pw_maxs[w * n_cols + k];
                            if (wmin < kmin) kmin = wmin;
                            if (wmax > kmax) kmax = wmax;
                        }
                        radix_key_bounds_finish(cols[k], &kmin, &kmax);
                        mins[k] = kmin;
                        maxs[k] = kmax;
                        /* Unsigned subtraction: kmin can be the i64 null
                         * sentinel, and kmax - kmin then overflows i64. */
                        uint64_t range = (uint64_t)kmax - (uint64_t)kmin;
                        uint8_t bits = 1;
                        while (bits < 64 && ((uint64_t)1 << bits) <= range)
                            bits++;
                        total_bits = (uint16_t)(total_bits + bits);
                    }
                    if (pw_mins_hdr) scratch_free(pw_mins_hdr);
                    if (pw_maxs_hdr) scratch_free(pw_maxs_hdr);
                } else {
                    /* Sequential fallback (no pool or too many keys) */
                    for (uint32_t k = 0; k < n_cols; k++) {
                        ray_t* col = cols[k];
                        int64_t kmin = INT64_MAX, kmax = INT64_MIN;

                        if (enum_ranks[k]) {
                            const void* cdata = ray_data(col);
                            int8_t ctype = col->type;
                            uint8_t cattrs = col->attrs;
                            for (int64_t i = 0; i < nrows; i++) {
                                uint32_t raw = (uint32_t)ray_read_sym(cdata, i, ctype, cattrs);
                                int64_t v = (int64_t)ray_sym_rank_of(enum_ranks[k], raw);
                                if (v < kmin) kmin = v;
                                if (v > kmax) kmax = v;
                            }
                        } else if (col->type == RAY_I64 || col->type == RAY_TIMESPAN || col->type == RAY_TIMESTAMP) {
                            const int64_t* d = (const int64_t*)ray_data(col);
                            for (int64_t i = 0; i < nrows; i++) {
                                if (d[i] < kmin) kmin = d[i];
                                if (d[i] > kmax) kmax = d[i];
                            }
                        } else if (col->type == RAY_F64) {
                            const double* d = (const double*)ray_data(col);
                            for (int64_t i = 0; i < nrows; i++) {
                                if (radix_f64_is_null(d[i])) continue;
                                int64_t v = radix_f64_ord(d[i]);
                                if (v < kmin) kmin = v;
                                if (v > kmax) kmax = v;
                            }
                        } else if (col->type == RAY_I32 || col->type == RAY_DATE || col->type == RAY_TIME) {
                            const int32_t* d = (const int32_t*)ray_data(col);
                            for (int64_t i = 0; i < nrows; i++) {
                                if (d[i] < kmin) kmin = (int64_t)d[i];
                                if (d[i] > kmax) kmax = (int64_t)d[i];
                            }
                        } else if (col->type == RAY_I16) {
                            const int16_t* d = (const int16_t*)ray_data(col);
                            for (int64_t i = 0; i < nrows; i++) {
                                if (d[i] < kmin) kmin = (int64_t)d[i];
                                if (d[i] > kmax) kmax = (int64_t)d[i];
                            }
                        } else if (col->type == RAY_BOOL || col->type == RAY_U8) {
                            const uint8_t* d = (const uint8_t*)ray_data(col);
                            for (int64_t i = 0; i < nrows; i++) {
                                if (d[i] < kmin) kmin = (int64_t)d[i];
                                if (d[i] > kmax) kmax = (int64_t)d[i];
                            }
                        }

                        radix_key_bounds_finish(cols[k], &kmin, &kmax);
                        mins[k] = kmin;
                        maxs[k] = kmax;
                        /* Unsigned subtraction: kmin can be the i64 null
                         * sentinel, and kmax - kmin then overflows i64. */
                        uint64_t range = (uint64_t)kmax - (uint64_t)kmin;
                        uint8_t bits = 1;
                        while (bits < 64 && ((uint64_t)1 << bits) <= range)
                            bits++;
                        total_bits = (uint16_t)(total_bits + bits);
                    }
                }

                if (total_bits > 64) {
                    fits = false;
                    /* --- Rank-then-compose ---
                     * The composite overflows: at least one key's value
                     * range does not fit (typical: a 64-bit id, or an F64
                     * key whose sign-flipped encoding spans most of the
                     * space).  The widest keys are replaced by their dense
                     * ranks (rc_rank_key) until the composite fits; a dense
                     * rank needs ceil(log2 distinct) bits.  Float, string
                     * and guid keys are always ranked; SYM keys are dense
                     * lexical ranks already.  Ranked keys carry their own
                     * direction; the others are encoded as the direct
                     * composite encodes them. */
                    size_t rc_bytes = (size_t)n_cols * (2 * sizeof(ray_t*) + sizeof(uint32_t*)
                                      + sizeof(ray_sym_rank_t*) + sizeof(int64_t)
                                      + sizeof(uint64_t) + 4);
                    ray_t* rc_hdr = NULL;
                    char* rc_buf = (char*)scratch_calloc(&rc_hdr, rc_bytes);
                    bool rank_ok = rc_buf != NULL;
                    ray_t** rank_hdrs = (ray_t**)rc_buf;
                    uint32_t** ranks = (uint32_t**)(rank_hdrs + n_cols);
                    const ray_sym_rank_t** rsym = (const ray_sym_rank_t**)(ranks + n_cols);
                    int64_t* rmin = (int64_t*)(rsym + n_cols);
                    uint64_t* rrange = (uint64_t*)(rmin + n_cols);
                    uint8_t* rbits = (uint8_t*)(rrange + n_cols);
                    uint8_t* rdesc = rbits + n_cols;
                    uint8_t* rshift = rdesc + n_cols;
                    uint8_t* rmust = rshift + n_cols;   /* 1: ranked whatever the width */
                    uint32_t rtotal = 0;
                    for (uint32_t k = 0; rank_ok && k < n_cols; k++) {
                        rdesc[k] = descs ? descs[k] : 0;
                        bool nf_default = !nulls_first ||
                                          nulls_first[k] == sort_nulls_first(rdesc[k]);
                        if (enum_ranks[k]) {
                            rsym[k] = enum_ranks[k];
                            rrange[k] = enum_ranks[k]->n ? enum_ranks[k]->n - 1 : 0;
                        } else if (!has_wide_key && nf_default &&
                                   rc_raw_type(cols[k]->type)) {
                            rmin[k] = mins[k];
                            rrange[k] = (uint64_t)maxs[k] - (uint64_t)mins[k];
                        } else {
                            rmust[k] = 1;
                            rrange[k] = UINT64_MAX;
                        }
                        rbits[k] = rc_bits(rrange[k]);
                        rtotal += rbits[k];
                    }
                    /* A leading key that is ranked anyway (it must be, or it
                     * is the widest) is sorted alone first.  When its runs
                     * of equal values are short -- a high-cardinality id --
                     * sorting each run by the other keys finishes the sort:
                     * no other key is ranked and no composite sorted.  Else
                     * its dense ranks go into the composite. */
                    bool refined = false;
                    bool lead = rank_ok && n_cols > 1 && !rsym[0] &&
                                (rmust[0] || rtotal > 64);
                    /* (a SYM key after it would be compared through its
                     * strings: the composite takes its ranks instead).  A
                     * leading key of 48 bits or more counts as wide: an id
                     * or a timestamp. */
                    bool widest = true;
                    for (uint32_t k = 1; lead && k < n_cols; k++) {
                        if (rsym[k]) lead = false;
                        if (rbits[k] > rbits[0]) widest = false;
                    }
                    if (lead && !rmust[0] && !widest && rbits[0] < 48) lead = false;
                    if (lead) {
                        rc_key_t lk;
                        uint8_t knf = nulls_first ? nulls_first[0]
                                                  : sort_nulls_first(rdesc[0]);
                        if (!rc_key_sort(&lk, cols[0], rdesc[0], knf, nrows, pool)) {
                            rank_ok = false;
                        } else {
                            if (rc_refine_ok(&lk, nrows)) {
                                refined = rc_refine_runs(&lk, cols, descs, nulls_first,
                                                         n_cols, nrows, pool, indices);
                                if (refined) {
                                    sorted_idx = indices;
                                    iota_done = true;
                                    radix_done = true;
                                } else {
                                    rank_ok = false;
                                }
                            } else {
                                ranks[0] = rc_key_ranks(&lk, nrows, pool, &rank_hdrs[0]);
                                if (!ranks[0]) rank_ok = false;
                                else {
                                    rtotal -= rbits[0];
                                    rbits[0] = rc_bits((uint64_t)(lk.runs - 1));
                                    rtotal += rbits[0];
                                }
                            }
                            rc_key_free(&lk);
                        }
                    }
                    /* The keys that must be ranked, then the widest of the
                     * others while the composite overflows. */
                    for (;;) {
                        if (!rank_ok || refined) break;
                        int64_t pick = -1;
                        for (uint32_t k = 0; k < n_cols && pick < 0; k++)
                            if (rmust[k] && !ranks[k]) pick = k;
                        if (pick < 0 && rtotal > 64)
                            for (uint32_t k = 0; k < n_cols; k++)
                                if (!ranks[k] && !rsym[k] &&
                                    (pick < 0 || rbits[k] > rbits[pick]))
                                    pick = k;
                        if (pick < 0) break;
                        uint8_t knf = nulls_first ? nulls_first[pick]
                                                  : sort_nulls_first(rdesc[pick]);
                        uint32_t top = 0;
                        ranks[pick] = rc_rank_key(cols[pick], rdesc[pick], knf, nrows,
                                                  pool, &rank_hdrs[pick], &top);
                        if (!ranks[pick]) { rank_ok = false; break; }
                        rtotal -= rbits[pick];
                        rbits[pick] = rc_bits(top);
                        rtotal += rbits[pick];
                    }
                    if (!refined && rank_ok && rtotal <= 64) {
                        uint16_t accum = 0;
                        for (int k = (int)n_cols - 1; k >= 0; k--) {
                            rshift[k] = (uint8_t)accum;
                            accum = (uint16_t)(accum + rbits[k]);
                        }
                        uint8_t rcomp_nbytes = (uint8_t)((rtotal + 7) / 8);
                        if (rcomp_nbytes < 1) rcomp_nbytes = 1;
                        ray_pool_t* rk_pool =
                            (nrows >= SMALL_POOL_THRESHOLD) ? pool : NULL;
                        ray_t* rkeys_hdr;
                        uint64_t* rkeys = (uint64_t*)scratch_alloc(&rkeys_hdr,
                                              (size_t)nrows * sizeof(uint64_t));
                        if (rkeys) {
                            rc_compose_ctx_t cc = {
                                .cols = cols, .n_cols = n_cols,
                                .ranks = (const uint32_t* const*)ranks, .sym = rsym,
                                .mins = rmin, .ranges = rrange, .descs = rdesc,
                                .shifts = rshift, .keys = rkeys, .idx = indices,
                            };
                            if (rk_pool)
                                ray_pool_dispatch(rk_pool, rc_compose_fn, &cc, nrows);
                            else
                                rc_compose_fn(&cc, 0, 0, nrows);
                            iota_done = true;
                            if (nrows <= RADIX_SORT_THRESHOLD) {
                                key_introsort(rkeys, indices, nrows);
                                sorted_idx = indices;
                                radix_done = true;
                            } else {
                                ray_t *rktmp_hdr, *ritmp_hdr;
                                uint64_t* rktmp = (uint64_t*)scratch_alloc(&rktmp_hdr,
                                                      (size_t)nrows * sizeof(uint64_t));
                                int64_t* ritmp = (int64_t*)scratch_alloc(&ritmp_hdr,
                                                     (size_t)nrows * sizeof(int64_t));
                                if (rktmp && ritmp) {
                                    sorted_idx = msd_radix_sort_run(
                                        rk_pool, rkeys, indices,
                                        rktmp, ritmp, nrows, rcomp_nbytes, NULL);
                                    radix_done = (sorted_idx != NULL);
                                }
                                if (rktmp_hdr) scratch_free(rktmp_hdr);
                                if (sorted_idx != ritmp) {
                                    if (ritmp_hdr) scratch_free(ritmp_hdr);
                                } else {
                                    radix_itmp_hdr = ritmp_hdr;
                                }
                            }
                            scratch_free(rkeys_hdr);
                        }
                    }
                    if (rc_buf) {
                        for (uint32_t k = 0; k < n_cols; k++)
                            if (rank_hdrs[k]) scratch_free(rank_hdrs[k]);
                    }
                    scratch_free(rc_hdr);
                }

                /* radix_encode_ctx_t (internal.h) carries fixed 16-key
                 * mins/ranges/bit_shifts/descs/enum_ranks arrays — this
                 * direct-encode path is only safe up to that width.  Wider
                 * composites (any n_cols above 16) fall through to the
                 * merge sort below rather than overrun those arrays. */
                if (fits && n_cols <= 16) {
                    /* Compute bit-shift for each key: primary key in MSBs */
                    uint8_t bit_shifts[n_cols];
                    uint8_t accum = 0;
                    for (int k = n_cols - 1; k >= 0; k--) {
                        bit_shifts[k] = accum;
                        uint64_t range = (uint64_t)maxs[k] - (uint64_t)mins[k];
                        uint8_t bits = 1;
                        while (bits < 64 && ((uint64_t)1 << bits) <= range)
                            bits++;
                        accum += bits;
                    }

                    uint8_t comp_nbytes = (total_bits + 7) / 8;
                    if (comp_nbytes < 1) comp_nbytes = 1;
                    ray_pool_t* mk_pool = (nrows >= SMALL_POOL_THRESHOLD) ? pool : NULL;

                    {
                        /* Encode composite keys */
                        ray_t *keys_hdr;
                        uint64_t* keys = (uint64_t*)scratch_alloc(&keys_hdr,
                                            (size_t)nrows * sizeof(uint64_t));
                        if (keys) {
                            radix_encode_ctx_t enc = {
                                .keys = keys, .indices = indices,
                                .n_keys = n_cols, .vecs = cols,
                            };
                            /* n_cols <= 16 here; the bound repeats it for gcc 12,
                             * which loses it once the function is split */
                            for (uint32_t k = 0; k < n_cols && k < 16; k++) {
                                enc.mins[k] = mins[k];
                                enc.ranges[k] = (int64_t)((uint64_t)maxs[k] - (uint64_t)mins[k]);
                                enc.bit_shifts[k] = bit_shifts[k];
                                enc.descs[k] = descs ? descs[k] : 0;
                                enc.enum_ranks[k] = enum_ranks[k];
                            }
                            if (mk_pool)
                                ray_pool_dispatch(mk_pool, radix_encode_fn, &enc, nrows);
                            else
                                radix_encode_fn(&enc, 0, 0, nrows);
                            iota_done = true;

                            /* Adaptive: detect sortedness */
                            double unsorted_frac = detect_sortedness(mk_pool, keys, nrows);

                            if (unsorted_frac == 0.0) {
                                /* Already sorted */
                                sorted_idx = indices;
                                radix_done = true;
                            } else if (nrows <= RADIX_SORT_THRESHOLD) {
                                /* Small arrays - introsort */
                                key_introsort(keys, indices, nrows);
                                sorted_idx = indices;
                                radix_done = true;
                            } else {
                                /* Radix sort with type-aware pass count */
                                ray_t *ktmp_hdr, *itmp_hdr;
                                uint64_t* ktmp = (uint64_t*)scratch_alloc(&ktmp_hdr,
                                                    (size_t)nrows * sizeof(uint64_t));
                                int64_t*  itmp = (int64_t*)scratch_alloc(&itmp_hdr,
                                                    (size_t)nrows * sizeof(int64_t));
                                if (ktmp && itmp) {
                                    sorted_idx = msd_radix_sort_run(mk_pool, keys, indices,
                                                                     ktmp, itmp, nrows,
                                                                     comp_nbytes, NULL);
                                    radix_done = (sorted_idx != NULL);
                                }
                                scratch_free(ktmp_hdr);
                                if (sorted_idx != itmp) scratch_free(itmp_hdr);
                                else radix_itmp_hdr = itmp_hdr;
                            }
                        }
                        scratch_free(keys_hdr);
                    }
                }
              } /* if (minmax) */
                scratch_free(minmax_hdr);
            }
            scratch_free(enum_ranks_hdr);
        }
    }

    /* --- Merge sort fallback ------------------------------------------------ */
    /* A cancel skipped the encode, so the indices are no rows: compare none.
     * Only a sort of more than 64 rows dispatches. */
    if (!radix_done && !(nrows > 64 && pool_cancelled(ray_pool_get()))) {
        if (!iota_done)
            for (int64_t i = 0; i < nrows; i++) indices[i] = i;
        /* No default array is built: a NULL nulls_first already means the
         * default for each key's direction, and the comparator asks
         * sort_nulls_first for it. */
        sort_cmp_ctx_t cmp_ctx = {
            .vecs = cols,
            .desc = descs,
            .nulls_first = nulls_first,
            .n_sort = n_cols,
        };

        if (nrows <= 64) {
            sort_insertion(&cmp_ctx, indices, nrows);
        } else {
            ray_pool_t* pool = ray_pool_get();
            uint32_t n_workers = pool ? ray_pool_total_workers(pool) : 1;

            ray_t* tmp_hdr;
            int64_t* tmp = (int64_t*)scratch_alloc(&tmp_hdr,
                                (size_t)nrows * sizeof(int64_t));
            if (!tmp) {
                for (uint32_t k = 0; k < n_cols; k++)
                    scratch_free(enum_rank_hdrs[k]);
                scratch_free(enum_rank_hdrs_hdr);
                scratch_free(indices_hdr);
                return ray_error("oom", NULL);
            }

            uint32_t n_chunks = n_workers;
            if (pool && n_chunks > 1 && nrows > 1024) {
                sort_phase1_ctx_t p1ctx = {
                    .cmp_ctx = &cmp_ctx, .indices = indices, .tmp = tmp,
                    .nrows = nrows, .n_chunks = n_chunks,
                };
                ray_pool_dispatch_n(pool, sort_phase1_fn, &p1ctx, n_chunks);
            } else {
                n_chunks = 1;
                sort_merge_recursive(&cmp_ctx, indices, tmp, nrows);
            }

            if (n_chunks > 1) {
                int64_t chunk_size = (nrows + n_chunks - 1) / n_chunks;
                int64_t run_size = chunk_size;
                int64_t* src = indices;
                int64_t* dst = tmp;

                /* A cancel skips a dispatched round, leaving its output
                 * unwritten, and a later round on this thread would merge
                 * through it: stop.  The check below answers cancel. */
                while (run_size < nrows && !pool_cancelled(pool)) {
                    sort_merge_pass(pool, &cmp_ctx, src, dst, nrows, run_size);
                    int64_t* t = src; src = dst; dst = t;
                    run_size *= 2;
                }

                if (src != indices)
                    memcpy(indices, src, (size_t)nrows * sizeof(int64_t));
            }

            scratch_free(tmp_hdr);
        }
    }

str_msd_done:;
    /* A cancel skips dispatched passes, so sorted_idx is no permutation:
     * answer cancel rather than hand a caller indices it writes through.
     * Only a sort of more than 64 rows dispatches (and has the pool). */
    if (nrows > 64 && pool_cancelled(ray_pool_get())) {
        if (sorted_keys_out && *sorted_keys_out && keys_hdr_out)
            scratch_free(*keys_hdr_out);
        if (sorted_keys_out) *sorted_keys_out = NULL;
        if (keys_hdr_out) *keys_hdr_out = NULL;
        for (uint32_t k = 0; k < n_cols; k++)
            scratch_free(enum_rank_hdrs[k]);
        scratch_free(enum_rank_hdrs_hdr);
        scratch_free(radix_itmp_hdr);
        scratch_free(indices_hdr);
        return ray_error("cancel", NULL);
    }
    /* If sorted_keys_out was requested but never set, null it out */
    if (sorted_keys_out && !*sorted_keys_out) {
        *sorted_keys_out = NULL;
        if (keys_hdr_out) *keys_hdr_out = NULL;
    }

    /* Build result I64 vector containing sorted indices */
    ray_t* result = ray_vec_new(RAY_I64, nrows);
    if (!result || RAY_IS_ERR(result)) {
        if (sorted_keys_out && *sorted_keys_out && keys_hdr_out)
            scratch_free(*keys_hdr_out);
        for (uint32_t k = 0; k < n_cols; k++)
            scratch_free(enum_rank_hdrs[k]);
        scratch_free(enum_rank_hdrs_hdr);
        scratch_free(radix_itmp_hdr);
        scratch_free(indices_hdr);
        return result ? result : ray_error("oom", NULL);
    }
    result->len = nrows;

    /* Copy final sorted indices into the result vector.
     * sorted_idx may point to indices or itmp - either way, copy out. */
    memcpy(ray_data(result), sorted_idx, (size_t)nrows * sizeof(int64_t));

    /* Free all scratch allocations */
    for (uint32_t k = 0; k < n_cols; k++)
        scratch_free(enum_rank_hdrs[k]);
    scratch_free(enum_rank_hdrs_hdr);
    scratch_free(radix_itmp_hdr);
    scratch_free(indices_hdr);
    return result;
}

/* Total-order compare for the comparator top-k: sort_cmp first, then the
 * original row index ascending as the tie-break.  Row indices are unique, so
 * this is a strict total order — the bounded heap evicts, and the final sort
 * orders, equal-key rows by LOWER original position.  That makes topk_indices_cmp
 * a STABLE top-k identical to the full-sort path (key_lt), rather than leaving
 * equal-key ties in arbitrary heap order (which both selected the wrong tied
 * rows at the k boundary and ordered survivors nondeterministically). */
static inline int topk_cmp_pos(const sort_cmp_ctx_t* ctx, int64_t a, int64_t b) {
    int c = sort_cmp(ctx, a, b);
    if (c != 0) return c;
    return (a > b) - (a < b);
}

static void topk_cmp_sift_down(const sort_cmp_ctx_t* ctx, int64_t* heap,
                               int64_t n, int64_t root) {
    for (;;) {
        int64_t worst = root;
        int64_t l = 2 * root + 1;
        int64_t r = 2 * root + 2;
        if (l < n && topk_cmp_pos(ctx, heap[l], heap[worst]) > 0) worst = l;
        if (r < n && topk_cmp_pos(ctx, heap[r], heap[worst]) > 0) worst = r;
        if (worst == root) break;
        int64_t tmp = heap[root];
        heap[root] = heap[worst];
        heap[worst] = tmp;
        root = worst;
    }
}

/* Comparator-based top-K: works for any comparable sort key types and any
 * number of keys (1..n).  Used when the radix-encoded fast path is not
 * applicable.  O(n log K + K log K).  Always inlined: ray_topk_table_multi
 * keeps the code it had as the only caller (exec_sort_head_sel is the
 * second). */
static inline __attribute__((always_inline)) ray_t* topk_indices_cmp(ray_t** cols, uint8_t* descs, uint8_t* nfs,
                               uint8_t n_cols, int64_t nrows, int64_t k) {
    if (!cols || n_cols == 0 || k <= 0 || nrows <= 0 || k >= nrows) return NULL;
    for (uint8_t c = 0; c < n_cols; c++) if (!cols[c]) return NULL;

    ray_t* idx = ray_vec_new(RAY_I64, k);
    if (!idx || RAY_IS_ERR(idx)) return idx ? idx : ray_error("oom", NULL);
    idx->len = k;
    int64_t* heap = (int64_t*)ray_data(idx);
    for (int64_t i = 0; i < k; i++) heap[i] = i;

    sort_cmp_ctx_t ctx = {
        .vecs = cols,
        .desc = descs,
        .nulls_first = nfs,
        .n_sort = n_cols,
    };

    for (int64_t i = k / 2 - 1; i >= 0; i--)
        topk_cmp_sift_down(&ctx, heap, k, i);

    for (int64_t i = k; i < nrows; i++) {
        if (sort_cmp(&ctx, i, heap[0]) >= 0) continue;
        heap[0] = i;
        topk_cmp_sift_down(&ctx, heap, k, 0);
    }

    for (int64_t i = 1; i < k; i++) {
        int64_t v = heap[i];
        int64_t j = i - 1;
        while (j >= 0 && topk_cmp_pos(&ctx, v, heap[j]) < 0) {
            heap[j + 1] = heap[j];
            j--;
        }
        heap[j + 1] = v;
    }

    return idx;
}

static ray_t* topk_indices_cmp_single(ray_t* col, uint8_t desc, uint8_t nf,
                                      int64_t nrows, int64_t k) {
    ray_t* cols[1] = { col };
    uint8_t descs[1] = { desc };
    uint8_t nfs[1] = { nf };
    return topk_indices_cmp(cols, descs, nfs, 1, nrows, k);
}

/* --------------------------------------------------------------------------
 * Top-K selection on a single sort key.
 *
 * Replaces a full O(n log n) sort + take-K with an O(n + K log K) selection
 * when K << n.  At plan time, the apply_sort_take / projection paths detect
 * "single sort key + small atom take" and call this in lieu of OP_SORT +
 * OP_HEAD.  Multi-key, take-range, or take-K-near-n cases keep the
 * existing fused sort+limit path (which is already O(n log n) bounded
 * with K-row gather).
 *
 * Implementation: encode each row's key to a uint64 (same encoding
 * radix_encode_fn uses, so smaller key = earlier in ASC order, with DESC
 * already pre-flipped) and keep the K (key, row)-smallest rows, chunked
 * over the pool (topk_sel_run); the K are returned sorted by (key, row),
 * the order of a full sort.
 *
 * Supported types: I64, I32, I16, U8, BOOL, F64, DATE, TIME,
 * TIMESTAMP, plus SYM, STR, and GUID via a comparator heap.  Returns
 * NULL on any unsupported configuration so the caller's fallback path
 * handles it.
 * -------------------------------------------------------------------------- */
/* The "greater" (worse) of two candidates has the larger encoded key, or an
 * equal key with the LARGER original row index.  Carrying the row index as
 * the tie-break makes the selection keep the (key, position)-smallest k — a
 * STABLE top-k that retains the lower original position on ties, matching
 * the full-sort path (key_lt). */
#define TOPK_PAIR_GT(ka, ia, kb, ib) \
    ((ka) > (kb) || ((ka) == (kb) && (ia) > (ib)))

/* Move the k (key, idx)-smallest of n pairs to [0, k), in any order
 * (quickselect on key_lt, introsort past the depth bound; the last one or
 * two places by a linear scan each, a short tail by insertion sort). */
static void key_select(uint64_t* keys, int64_t* idx, int64_t n, int64_t k) {
    int64_t lo = 0, hi = n;
    int depth = 0;
    for (int64_t nn = n; nn > 1; nn >>= 1) depth++;
    depth *= 2;
    while (hi - lo > 32 && k - lo > 2) {
        if (depth-- == 0) { key_introsort(keys + lo, idx + lo, hi - lo); return; }
        int64_t mid = lo + (hi - lo) / 2, last = hi - 1, pi;
        bool ab = key_lt(keys[lo], idx[lo], keys[mid], idx[mid]);
        bool bc = key_lt(keys[mid], idx[mid], keys[last], idx[last]);
        bool ac = key_lt(keys[lo], idx[lo], keys[last], idx[last]);
        if (ab) pi = bc ? mid : (ac ? last : lo);
        else    pi = ac ? lo  : (bc ? last : mid);
        uint64_t pk = keys[pi]; keys[pi] = keys[last]; keys[last] = pk;
        int64_t  pv = idx[pi];  idx[pi]  = idx[last];  idx[last]  = pv;
        int64_t p = lo;
        for (int64_t i = lo; i < last; i++)
            if (key_lt(keys[i], idx[i], pk, pv)) {
                uint64_t tk = keys[i]; keys[i] = keys[p]; keys[p] = tk;
                int64_t  ti = idx[i];  idx[i]  = idx[p];  idx[p]  = ti;
                p++;
            }
        keys[last] = keys[p]; keys[p] = pk;
        idx[last]  = idx[p];  idx[p]  = pv;
        if (p == k || p + 1 == k) return;
        if (k < p) hi = p; else lo = p + 1;
    }
    if (k - lo > 2) { key_insertion_sort(keys + lo, idx + lo, hi - lo); return; }
    for (int64_t i = lo; i < k; i++) {
        int64_t m = i;
        for (int64_t j = i + 1; j < hi; j++)
            if (key_lt(keys[j], idx[j], keys[m], idx[m])) m = j;
        uint64_t tk = keys[i]; keys[i] = keys[m]; keys[m] = tk;
        int64_t  ti = idx[i];  idx[i]  = idx[m];  idx[m]  = ti;
    }
}

/* ---- Chunked top-k over encoded keys ----
 * The rows are cut into nb contiguous ranges, one pool task each, and the
 * ranges' sorted K-smallest lists are merged; a range keeps its candidates
 * one of two ways.
 *
 * Buffered (K well below the rows): a range has a buffer of `cap` (> K)
 * pairs.  Its task encodes its rows a block at a time and keeps those that
 * beat its threshold, the K-th smallest (key, row) pair it has kept so far.
 * A full buffer is cut back to its K smallest (key_select, O(cap)), which
 * raises the threshold.  So a row that beats the threshold costs O(1)
 * amortized instead of a log2(K) heap sift: a key rising along the rows
 * under desc: (every row beats it) is a linear pass.  The threshold
 * compares the row too, so a tie keeps the lower row.  At its end a task
 * cuts its candidates to K and sorts them.
 *
 * In place (K near the rows, where the buffers would hold as many pairs as
 * a row index array): a task encodes its range's keys and their rows next
 * to them, selects the range's K smallest there and sorts them, 16 bytes a
 * row in all.  Its memory does not grow with the ranges, so there is one
 * per worker.  The pairs are distinct (key, row), so either way the answer
 * is the full sort's first K. */
typedef struct {
    radix_encode_ctx_t enc;
    int64_t   nrows, k, cap, nb;
    uint64_t* bk;        /* buffered: [nb * cap] candidate keys; in place: enc.keys */
    int64_t*  bi;        /* buffered: [nb * cap] candidate rows; in place: [nrows] */
    int64_t*  cnt;       /* [nb] candidates kept, sorted */
} topk_sel_ctx_t;

static void topk_sel_fn(void* arg, uint32_t wid, int64_t start, int64_t end) {
    topk_sel_ctx_t* c = (topk_sel_ctx_t*)arg;
    for (int64_t t = start; t < end; t++) {
        int64_t lo = c->nrows * t / c->nb, hi = c->nrows * (t + 1) / c->nb;
        const uint64_t* keys = c->enc.keys;
        uint64_t* bk = c->bk + (size_t)t * (size_t)c->cap;
        int64_t*  bi = c->bi + (size_t)t * (size_t)c->cap;
        int64_t n = 0, k = c->k, cap = c->cap, ti = INT64_MAX;
        uint64_t tk = UINT64_MAX;
        for (int64_t b = lo; b < hi; b += RAY_PARALLEL_THRESHOLD) {
            if (ray_interrupted()) { c->cnt[t] = 0; return; }   /* the caller sees the cancel */
            int64_t e = b + RAY_PARALLEL_THRESHOLD < hi ? b + RAY_PARALLEL_THRESHOLD : hi;
            radix_encode_fn(&c->enc, wid, b, e);
            for (int64_t i = b; i < e; i++) {
                uint64_t key = keys[i];
                if (RAY_LIKELY(key > tk || (key == tk && i > ti))) continue;
                bk[n] = key; bi[n] = i;
                if (RAY_UNLIKELY(++n == cap)) {
                    key_select(bk, bi, n, k);
                    n = k;
                    tk = bk[0]; ti = bi[0];
                    for (int64_t j = 1; j < k; j++)
                        if (TOPK_PAIR_GT(bk[j], bi[j], tk, ti)) { tk = bk[j]; ti = bi[j]; }
                }
            }
        }
        if (n > k) { key_select(bk, bi, n, k); n = k; }
        key_introsort(bk, bi, n);
        c->cnt[t] = n;
    }
}

static void topk_place_fn(void* arg, uint32_t wid, int64_t start, int64_t end) {
    topk_sel_ctx_t* c = (topk_sel_ctx_t*)arg;
    for (int64_t t = start; t < end; t++) {
        int64_t lo = c->nrows * t / c->nb, hi = c->nrows * (t + 1) / c->nb;
        for (int64_t b = lo; b < hi; b += RAY_PARALLEL_THRESHOLD) {
            if (ray_interrupted()) { c->cnt[t] = 0; return; }   /* the caller sees the cancel */
            int64_t e = b + RAY_PARALLEL_THRESHOLD < hi ? b + RAY_PARALLEL_THRESHOLD : hi;
            radix_encode_fn(&c->enc, wid, b, e);
            for (int64_t i = b; i < e; i++) c->bi[i] = i;
        }
        int64_t n = hi - lo, k = c->k < n ? c->k : n;
        if (k < n) key_select(c->bk + lo, c->bi + lo, n, k);
        key_introsort(c->bk + lo, c->bi + lo, k);
        c->cnt[t] = k;
    }
}

#ifdef DEBUG
static _Atomic(uint64_t) g_topk_chunked;   /* test hook: pool-dispatched top-k selections */
static _Atomic(int64_t)  g_topk_pairs;     /* test hook: the last selection's buffer pairs */
static _Atomic(uint64_t) g_topk_inplace;   /* test hook: selections made in place */
uint64_t ray_sort_test_topk_chunked(void) { return atomic_load_explicit(&g_topk_chunked, memory_order_relaxed); }
int64_t ray_sort_test_topk_pairs(void) { return atomic_load_explicit(&g_topk_pairs, memory_order_relaxed); }
uint64_t ray_sort_test_topk_inplace(void) { return atomic_load_explicit(&g_topk_inplace, memory_order_relaxed); }
#endif

/* The K (key, row)-smallest rows of `col` by its radix encoding, in order,
 * into out[0..k).  0, or -1 on OOM, -2 when the query was cancelled (the
 * outputs are partial). */
static int topk_sel_run(ray_t* col, uint8_t desc, uint8_t nf, int64_t nrows,
                        int64_t k, int64_t* out) {
    ray_pool_t* pool = ray_pool_get();
    /* Room for K + max(K, 512): a cut every K rows at worst for large K
     * (O(1) a row), and at least 512 rows between cuts for small K, where a
     * cut every few rows would cost more than a heap sift. */
    int64_t cap = k + (k > 512 ? k : 512);
    /* Buffered: one range per worker while the buffers stay within the
     * rows, fewer as K grows.  Once the buffers would hold half the rows
     * (16 bytes a pair, as many bytes as a row index array), the selection
     * runs in place instead, a range per worker: 16 bytes a row in all,
     * where the buffers beside the keys would take up to 24. */
    int64_t nw = ray_pool_par_dispatch_ok(pool, nrows, RAY_PARALLEL_THRESHOLD)
               ? (int64_t)ray_pool_total_workers(pool) : 1;
    int64_t nb = nrows / cap;
    if (nb > nw) nb = nw;
    if (nb < 1) nb = 1;
    const bool place = 2 * nb * cap >= nrows;
    if (place) nb = nw;
#ifdef DEBUG
    atomic_store_explicit(&g_topk_pairs, place ? 0 : nb * cap, memory_order_relaxed);
#endif
    ray_t *keys_hdr = NULL, *buf_hdr = NULL, *st_hdr = NULL;
    uint64_t* keys = (uint64_t*)scratch_alloc(&keys_hdr, (size_t)nrows * sizeof(uint64_t));
    char* buf = (char*)scratch_alloc(&buf_hdr, place ? (size_t)nrows * sizeof(int64_t)
                                                     : (size_t)nb * (size_t)cap * 16);
    int64_t* cnt = (int64_t*)scratch_alloc(&st_hdr, (size_t)nb * 3 * sizeof(int64_t));
    if (!keys || !buf || !cnt) {
        if (keys_hdr) scratch_free(keys_hdr);
        if (buf_hdr) scratch_free(buf_hdr);
        if (st_hdr) scratch_free(st_hdr);
        return -1;
    }
    topk_sel_ctx_t c = {
        .enc = {
            .keys        = keys,
            .indices     = NULL,
            .data        = ray_data(col),
            .col         = col,
            .type        = col->type,
            .col_attrs   = col->attrs,
            .desc        = desc != 0,
            .nulls_first = nf != 0,
            .enum_rank   = NULL,
            .n_keys      = 1,
        },
        .nrows = nrows, .k = k, .cap = cap, .nb = nb,
        .bk = place ? keys : (uint64_t*)buf,
        .bi = place ? (int64_t*)buf : (int64_t*)(buf + (size_t)nb * (size_t)cap * 8),
        .cnt = cnt,
    };
    ray_pool_fn fn = place ? topk_place_fn : topk_sel_fn;
    for (int64_t t = 0; t < nb; t++) cnt[t] = 0;
    if (nb > 1) {
        ray_pool_dispatch_n(pool, fn, &c, (uint32_t)nb);
#ifdef DEBUG
        atomic_fetch_add_explicit(&g_topk_chunked, 1, memory_order_relaxed);
#endif
    } else {
        fn(&c, 0, 0, 1);
    }
#ifdef DEBUG
    if (place) atomic_fetch_add_explicit(&g_topk_inplace, 1, memory_order_relaxed);
#endif
    if (pool_cancelled(pool)) { scratch_free(keys_hdr); scratch_free(buf_hdr); scratch_free(st_hdr); return -2; }
    if (!place) { scratch_free(keys_hdr); keys_hdr = NULL; }
    /* Merge the ranges' sorted lists: a min-heap of ranges on their next
     * candidate (ties: the lower row, so the order is the full sort's).
     * Range w's list is c.bk/c.bi[pos[w], end[w]). */
    int64_t* hp = cnt + nb;                  /* the heap of ranges */
    int64_t* pos = hp + nb;                  /* per range: its next candidate */
    int64_t* end = cnt;                      /* per range: past its last */
    int64_t nh = 0;
    for (int64_t w = 0; w < nb; w++) {
        pos[w] = place ? nrows * w / nb : w * cap;
        end[w] += pos[w];
        if (end[w] > pos[w]) hp[nh++] = w;
    }
#define TOPK_HEAD_LT(a, b) key_lt(c.bk[pos[a]], c.bi[pos[a]], c.bk[pos[b]], c.bi[pos[b]])
#define TOPK_HEAD_SIFT(root) do { \
        int64_t r_ = (root); \
        for (;;) { \
            int64_t m_ = r_, l_ = 2 * r_ + 1; \
            if (l_ < nh && TOPK_HEAD_LT(hp[l_], hp[m_])) m_ = l_; \
            if (l_ + 1 < nh && TOPK_HEAD_LT(hp[l_ + 1], hp[m_])) m_ = l_ + 1; \
            if (m_ == r_) break; \
            int64_t t_ = hp[r_]; hp[r_] = hp[m_]; hp[m_] = t_; r_ = m_; \
        } \
    } while (0)
    for (int64_t h = nh / 2; h > 0; h--) TOPK_HEAD_SIFT(h - 1);
    for (int64_t o = 0; o < k; o++) {
        int64_t w = hp[0];
        out[o] = c.bi[pos[w]];
        if (++pos[w] == end[w]) hp[0] = hp[--nh];
        if (nh > 0) TOPK_HEAD_SIFT(0);
    }
#undef TOPK_HEAD_SIFT
#undef TOPK_HEAD_LT
    if (keys_hdr) scratch_free(keys_hdr);
    scratch_free(buf_hdr);
    scratch_free(st_hdr);
    return 0;
}

static ray_t* topk_indices_single(ray_t* col, uint8_t desc, uint8_t nf,
                                  int64_t nrows, int64_t k) {
    if (!col || k <= 0 || nrows <= 0) return NULL;
    if (k >= nrows) return NULL; /* full sort is at least as good */

    int8_t type = col->type;
    /* Whitelist of types where radix_encode_fn produces an order-preserving
     * uint64 — exactly the cases topk can handle without a comparator. */
    bool ok = (type == RAY_I64 || type == RAY_TIMESPAN || type == RAY_TIMESTAMP ||
               type == RAY_F64 || type == RAY_F32 ||
               type == RAY_I32 || type == RAY_DATE || type == RAY_TIME ||
               type == RAY_SYM || type == RAY_STR || type == RAY_GUID ||
               type == RAY_I16 || type == RAY_BOOL || type == RAY_U8);
    if (!ok) return NULL;

    if (type == RAY_SYM || type == RAY_STR || type == RAY_GUID)
        return topk_indices_cmp_single(col, desc, nf, nrows, k);

    ray_t* result = ray_vec_new(RAY_I64, k);
    if (!result || RAY_IS_ERR(result)) return result ? result : ray_error("oom", NULL);
    result->len = k;
    int rc = topk_sel_run(col, desc, nf, nrows, k, (int64_t*)ray_data(result));
    if (rc) {
        ray_release(result);
        return rc == -2 ? ray_error("cancel", NULL) : NULL;   /* OOM: the full sort's turn */
    }
    return result;
}
#undef TOPK_PAIR_GT

/* True when any column of `tbl` is a raw parted wrapper (RAY_IS_PARTED)
 * or the virtual partition column (RAY_MAPCOMMON).  The raw sort/top-k
 * builtins drive their whole-table gather off row indices in [0, nrows)
 * (nrows = the true parted row count, tens of millions), but a parted
 * wrapper's storage is an array of segment pointers sized to the SEGMENT
 * count (tens/hundreds) — a shape the gather is not built for and which,
 * once any path indexes ray_data(col) at a row position, reads out of
 * bounds.  Reject such tables up front with a clean, intentional error
 * instead of letting them fall through to an incidental type error deep in
 * the gather (or a future OOB).  The select-clause path sorts a
 * materialized result table, so it never trips this guard. */
static bool table_has_parted_col(ray_t* tbl) {
    int64_t ncols = ray_table_ncols(tbl);
    for (int64_t c = 0; c < ncols; c++) {
        ray_col_meta_t m;
        if (ray_table_col_meta_idx(tbl, c, &m) &&
            (RAY_IS_PARTED(m.type) || m.type == RAY_MAPCOMMON))
            return true;
    }
    return false;
}

/* Gather K rows of `tbl` at the given indices and return a new table.
 * Used by both single-key and multi-key top-K paths.  Releases `idx`. */
static ray_t* topk_gather_rows(ray_t* tbl, ray_t* idx, int64_t k) {
    int64_t* idx_data = (int64_t*)ray_data(idx);
    int64_t ncols = ray_table_ncols(tbl);

    ray_t* result = ray_table_new(ncols);
    if (!result || RAY_IS_ERR(result)) { ray_release(idx); return result; }
    for (int64_t c = 0; c < ncols; c++) {
        int64_t name = ray_table_col_name(tbl, c);
        ray_t* dst = NULL;
        /* a generation-2 slot: the K rows' vectors, decoded by range */
        ray_t* enc = ray_col_gather_slot(ray_table_get_col_enc_idx(tbl, c));
        if (enc) {
            ray_t* err = ray_col_gather_enc(enc, NULL, true, idx_data, k, &dst);
            if (err) { ray_release(idx); ray_release(result); return err; }
            result = ray_table_add_col(result, name, dst);
            ray_release(dst);
            if (!result || RAY_IS_ERR(result)) { ray_release(idx); return result ? result : ray_error("oom", NULL); }
            continue;
        }
        ray_t* src = ray_table_col_idx(tbl, c);
        if (src && RAY_IS_ERR(src)) { ray_release(idx); ray_release(result); return src; }
        if (!src) continue;
        if (src->type == RAY_LIST) {
            dst = ray_list_new(k);
            if (!dst || RAY_IS_ERR(dst)) {
                ray_release(idx); ray_release(result);
                return dst ? dst : ray_error("oom", NULL);
            }
            ray_t** sp = (ray_t**)ray_data(src);
            ray_t** dp = (ray_t**)ray_data(dst);
            for (int64_t i = 0; i < k; i++) {
                dp[i] = sp[idx_data[i]];
                if (dp[i]) ray_retain(dp[i]);
            }
            dst->len = k;
        } else {
            dst = gather_by_idx(src, idx_data, k);
            if (!dst || RAY_IS_ERR(dst)) {
                ray_release(idx); ray_release(result);
                return dst ? dst : ray_error("oom", NULL);
            }
        }
        result = ray_table_add_col(result, name, dst);
        ray_release(dst);
        if (RAY_IS_ERR(result)) { ray_release(idx); return result; }
    }
    ray_release(idx);
    return result;
}

/* Public top-K gather: returns a new table of `k` rows of `tbl`, sorted by
 * `col` in the requested direction.  When the inputs don't match the
 * single-key fast-path (multi-key, unsupported type, etc.), returns NULL
 * so the caller can fall back to the full-sort path. */
ray_t* ray_topk_table(ray_t* tbl, ray_t* col, uint8_t desc, uint8_t nf,
                      int64_t k) {
    if (!tbl || tbl->type != RAY_TABLE || !col) return NULL;
    if (table_has_parted_col(tbl))
        return ray_error("nyi", "top/bot: parted table input not supported");
    int64_t nrows = ray_table_nrows(tbl);
    if (k <= 0 || nrows <= 0) return NULL;
    if (k >= nrows) return NULL;
    int64_t ncols = ray_table_ncols(tbl);
    for (int64_t c = 0; c < ncols; c++) {
        ray_col_meta_t m;
        if (ray_table_col_meta_idx(tbl, c, &m) && m.type == RAY_LIST) return NULL;
    }

    ray_t* idx = topk_indices_single(col, desc, nf, nrows, k);
    if (!idx || RAY_IS_ERR(idx)) return idx;
    return topk_gather_rows(tbl, idx, k);
}

/* Multi-key top-K: comparator-based bounded heap across `n_keys` columns.
 * Falls back to a comparator heap (no radix encoding) since multi-key
 * radix encoding requires uniform-width packed keys.  Returns NULL when
 * the inputs aren't supported (n_keys==0, K>=nrows, LIST columns) so the
 * caller can fall back to a full sort.  Cost is O(n_rows * n_keys * log K
 * + K log K) in comparisons — wins decisively when K << n_rows even with
 * the per-compare overhead.  All key columns must come from the same
 * table; row indices are interpreted into each column at the same
 * position. */
ray_t* ray_topk_table_multi(ray_t* tbl, ray_t** key_cols, uint8_t* descs,
                            uint8_t* nfs, uint8_t n_keys, int64_t k) {
    if (!tbl || tbl->type != RAY_TABLE || !key_cols || n_keys == 0) return NULL;
    if (table_has_parted_col(tbl))
        return ray_error("nyi", "top/bot: parted table input not supported");
    int64_t nrows = ray_table_nrows(tbl);
    if (k <= 0 || nrows <= 0 || k >= nrows) return NULL;
    int64_t ncols = ray_table_ncols(tbl);
    for (int64_t c = 0; c < ncols; c++) {
        ray_col_meta_t m;
        if (ray_table_col_meta_idx(tbl, c, &m) && m.type == RAY_LIST) return NULL;
    }
    for (uint8_t i = 0; i < n_keys; i++)
        if (!key_cols[i] || key_cols[i]->len < nrows) return NULL;

    ray_t* idx = topk_indices_cmp(key_cols, descs, nfs, n_keys, nrows, k);
    if (!idx) return NULL;
    if (RAY_IS_ERR(idx)) return idx;
    return topk_gather_rows(tbl, idx, k);
}

/* (top vec n)  / (bot vec n) — partial-sort first N largest/smallest
 * elements of a numeric vector, returning a typed vec of the same
 * type as the input (or LIST/SYM passthrough via the comparator
 * heap).  O(N + K log K) when K < len via the same selection that
 * ray_topk_table uses (topk_indices_single, on the pool for long
 * vectors); a cancelled query answers `cancel`.  Falls back to
 * full-sort + take when the selection declines (k >= len, unsupported
 * types). */
ray_t* topk_take_vec(ray_t* v, int64_t k, uint8_t desc) {
    if (!v) return ray_error("type", "top/bot: expected a vector, got null");
    if (ray_is_lazy(v)) v = ray_lazy_materialize(v);
    if (!ray_is_vec(v)) {
        if (ray_is_empty_list(v)) { ray_retain(v); return v; }   /* (list) in, (list) out (#1790) */
        /* a LIST of atoms of one numeric or temporal type as its vector (#2018) */
        ray_t* u = v->type == RAY_LIST ? ray_atoms_uniform_vec((ray_t**)ray_data(v), ray_len(v)) : NULL;
        if (u && RAY_IS_ERR(u)) return u;
        if (u) {
            ray_t* r = topk_take_vec(u, k, desc);
            ray_release(u);
            return r;
        }
        return ray_error("type", "top/bot expects a vector");
    }
    int64_t len = ray_len(v);
    if (k <= 0) return ray_vec_new(v->type, 0);

    /* k >= len → just full-sort the input.  Doesn't lose perf vs the
     * selection (k log k bookkeeping) since it needs the full sort
     * anyway when k == len. */
    if (k >= len) {
        return desc ? ray_desc_fn(v) : ray_asc_fn(v);
    }

    /* Try the selection fast path.  It takes the placement from the
     * shared rule, because the k >= len branch above hands the whole job
     * to the full sort, which uses that rule: spelling out a different
     * one here would put a null-bearing vector's nulls at one end while
     * k < len and the other once k reaches it. */
    uint8_t nf = sort_nulls_first(desc);
    ray_t* idx = topk_indices_single(v, desc, nf, len, k);
    if (idx && !RAY_IS_ERR(idx)) {
        const int64_t* idata = (const int64_t*)ray_data(idx);
        ray_t* out = gather_by_idx(v, (int64_t*)idata, k);
        ray_release(idx);
        if (out && !RAY_IS_ERR(out)) return out;
    } else if (idx && RAY_IS_ERR(idx)) {
        return idx;
    }

    /* Fallback: full sort then take for unsupported inputs. */
    ray_t* sorted = desc ? ray_desc_fn(v) : ray_asc_fn(v);
    if (!sorted || RAY_IS_ERR(sorted)) return sorted;
    /* asc/desc on a concrete vector returns a LAZY handle, and
     * ray_take_fn materializes lazy args at entry — which CONSUMES the
     * handle (ray_lazy_materialize releases its input).  Materialize
     * here instead so take borrows a concrete vector and our release
     * below drops the ref we actually own; releasing the handle after
     * take had consumed it was a double free that resurfaced as
     * cascading stale releases once the slab recycled the block. */
    if (ray_is_lazy(sorted)) sorted = ray_lazy_materialize(sorted);
    if (!sorted || RAY_IS_ERR(sorted)) return sorted;
    ray_t* k_atom = ray_i64(k);
    ray_t* out = ray_take_fn(sorted, k_atom);
    ray_release(sorted);
    ray_release(k_atom);
    return out;
}

/* The count is an integer atom: as_i64 of a float reads its bit pattern (and of a
 * vector, whatever its first bytes hold), so (top [3 1 2] 1.5) answered a vector. */
static bool topk_count_ok(const ray_t* n_obj) {
    return n_obj && ray_is_atom(n_obj) &&
           (n_obj->type == -RAY_I64 || n_obj->type == -RAY_I32 ||
            n_obj->type == -RAY_I16 || n_obj->type == -RAY_U8);
}

ray_t* ray_top_fn(ray_t* v, ray_t* n_obj) {
    if (!topk_count_ok(n_obj))
        return ray_error("type", "top: n must be an integer atom, got %s",
                         n_obj ? ray_type_name(n_obj->type) : "null");
    return topk_take_vec(v, as_i64(n_obj), /*desc=*/1);
}

ray_t* ray_bot_fn(ray_t* v, ray_t* n_obj) {
    if (!topk_count_ok(n_obj))
        return ray_error("type", "bot: n must be an integer atom, got %s",
                         n_obj ? ray_type_name(n_obj->type) : "null");
    return topk_take_vec(v, as_i64(n_obj), /*desc=*/0);
}

ray_t* ray_sort_indices(ray_t** cols, uint8_t* descs, uint8_t* nulls_first,
                        uint8_t n_cols, int64_t nrows) {
    return sort_indices_ex(cols, descs, nulls_first, n_cols, nrows, NULL, NULL, NULL);
}

ray_t* ray_sort(ray_t** cols, uint8_t* descs, uint8_t* nulls_first,
                uint8_t n_cols, int64_t nrows) {
    if (n_cols == 1) {
        uint64_t* sorted_keys = NULL;
        ray_t* keys_hdr = NULL;
        ray_t* idx = sort_indices_ex(cols, descs, nulls_first, 1, nrows,
                                      &sorted_keys, &keys_hdr, NULL);
        if (!idx || RAY_IS_ERR(idx)) return idx;

        bool c0_shifted = ray_vec_may_have_nulls(cols[0]) &&
                          (cols[0]->type == RAY_BOOL ||
                           cols[0]->type == RAY_U8 ||
                           cols[0]->type == RAY_I16);
        if (sorted_keys && !RAY_IS_SYM(cols[0]->type) && !c0_shifted) {
            /* Decode path: sequential writes, no random access */
            ray_t* result = ray_vec_new(cols[0]->type, nrows);
            if (!result || RAY_IS_ERR(result)) {
                ray_release(idx);
                if (keys_hdr) scratch_free(keys_hdr);
                return result ? result : ray_error("oom", NULL);
            }
            result->len = nrows;
            radix_decode_into(ray_data(result), cols[0]->type, sorted_keys,
                              nrows, descs ? descs[0] : 0);
            /* Propagate null bitmap using sorted indices */
            if (ray_vec_may_have_nulls(cols[0])) {
                int64_t* idx_data = (int64_t*)ray_data(idx);
                for (int64_t i = 0; i < nrows; i++)
                    if (ray_vec_is_null(cols[0], idx_data[i]))
                        ray_vec_set_null(result, i, true);
            }
            ray_release(idx);
            scratch_free(keys_hdr);
            return result;
        }

        /* Fallback: gather by index */
        if (keys_hdr) scratch_free(keys_hdr);
        ray_t* result = gather_by_idx(cols[0], (int64_t*)ray_data(idx), nrows);
        ray_release(idx);
        return result;
    }

    /* Multi-column: index sort + gather (decode only helps single-key) */
    ray_t* idx = ray_sort_indices(cols, descs, nulls_first, n_cols, nrows);
    if (!idx || RAY_IS_ERR(idx)) return idx;
    ray_t* result = gather_by_idx(cols[0], (int64_t*)ray_data(idx), nrows);
    ray_release(idx);
    return result;
}

/* Key `key_id`'s column of `tbl` when the sort runs directly over a SELECT
 * that projects it, by POSITION — a scan or a computed output alike (the
 * computed op reads the source schema, not the projected one, so it is
 * never re-executed over `tbl`).  NULL when the key is not projected. */
static ray_t* sort_key_proj_col(ray_graph_t* g, ray_op_t* op, ray_t* tbl, uint32_t key_id) {
    ray_op_t* child = g ? op_child(g, op, 0) : NULL;
    if (child && child->opcode == OP_SELECT) {
        ray_op_ext_t* se = find_ext(g, child->id);
        if (se && se->base.opcode == OP_SELECT &&
            (int64_t)se->sort.n_cols == ray_table_ncols(tbl))
            for (uint32_t c = 0; c < se->sort.n_cols; c++)
                if (se->sort.columns[c] == key_id)
                    return ray_table_col_idx(tbl, c);
    }
    return NULL;
}

/* The column of `tbl` a scan sort key reads.  When the sort runs directly
 * over a SELECT and the key is one of that SELECT's columns, bind by
 * POSITION: the projection names scans by their source column and
 * expressions `_e<c>`, so a hidden key or a renamed output can share a
 * name with another projected column and a name lookup would read the
 * wrong one.  Any other key resolves by name.  Borrowed; NULL when absent,
 * an owned error when an encoded column fails to materialize. */
static ray_t* sort_key_scan_col(ray_graph_t* g, ray_op_t* op, ray_t* tbl,
                                uint32_t key_id, int64_t key_sym) {
    ray_t* col = sort_key_proj_col(g, op, tbl, key_id);
    return col ? col : ray_table_col(tbl, key_sym);
}

/* ---- The top-k shortcut's gate, one copy for exec_sort and
 * exec_sort_head_sel (the late route must decline exactly where the
 * shortcut would not run on the compacted table) ---- */

/* The shape: 1..16 keys (the shortcut's fixed key arrays), K below the
 * rows and at most 8192. */
static inline bool topk_shortcut_shape(uint32_t n_sort, int64_t limit, int64_t nrows) {
    return limit > 0 && n_sort >= 1 && n_sort <= 16 && limit < nrows && limit <= 8192;
}

/* Key k is a column scan (the shortcut takes no computed key): its op id
 * and name symbol. */
static inline bool topk_scan_key(ray_graph_t* g, const ray_op_ext_t* ext, uint32_t k, uint32_t* id, int64_t* sym) {
    ray_op_t* key_op = op_node(g, ext->sort.columns[k]);
    ray_op_ext_t* key_ext = find_ext(g, key_op->id);
    if (!key_ext || key_ext->base.opcode != OP_SCAN) return false;
    *id = key_op->id;
    *sym = key_ext->sym;
    return true;
}

/* Key k's column of `tbl` as the shortcut reads it (sort_key_scan_col, or
 * by position for a computed output of the SELECT below); NULL for any
 * other computed key or a missing column (an error, freed: the full
 * sort re-reads the key and reports it). */
static inline ray_t* topk_key_col(ray_graph_t* g, ray_op_t* op, const ray_op_ext_t* ext, ray_t* tbl, uint32_t k) {
    uint32_t id; int64_t sym;
    ray_t* col;
    if (topk_scan_key(g, ext, k, &id, &sym)) col = sort_key_scan_col(g, op, tbl, id, sym);
    else col = sort_key_proj_col(g, op, tbl, ext->sort.columns[k]);   /* a projected computed key */
    if (col && RAY_IS_ERR(col)) { ray_error_free(col); col = NULL; }
    return col;
}

/* Key k's nulls-first flag, the sort's default when unset. */
static inline uint8_t topk_key_nf(const ray_op_ext_t* ext, uint32_t k) {
    uint8_t d = ext->sort.desc ? ext->sort.desc[k] : 0;
    return ext->sort.nulls_first ? ext->sort.nulls_first[k] : sort_nulls_first(d);
}

/* A LIST column (flat or parted): ray_topk_table / _multi decline. */
static inline bool topk_has_list(ray_t* tbl) {
    int64_t ncols = ray_table_ncols(tbl);
    for (int64_t c = 0; c < ncols; c++) {
        ray_col_meta_t m;
        if (ray_table_col_meta_idx(tbl, c, &m) && (m.type == RAY_LIST || m.type == RAY_PARTED_BASE + RAY_LIST))
            return true;
    }
    return false;
}

ray_t* exec_sort(ray_graph_t* g, ray_op_t* op, ray_t* tbl, int64_t limit) {
    if (!tbl || RAY_IS_ERR(tbl)) return tbl;

    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return ray_error("nyi", "sort: the plan node has no extension");

    int64_t nrows = ray_table_nrows(tbl);
    int64_t ncols = ray_table_ncols(tbl);
    if (ncols > 4096) return ray_error("nyi", "sort: more than 4096 columns"); /* stack safety */
    uint32_t n_sort = ext->sort.n_cols;

    /* ---- Top-K shortcut ----
     * Triggered by the SORT+HEAD fusion (HEAD passes limit > 0).  When
     * K is well below nrows (K << n) and every sort key is a direct
     * OP_SCAN of a column on `tbl` (or an output the SELECT below
     * projected), run a partial selection instead of
     * the full O(n log n) sort.  Single key → radix-encoded selection
     * on the pool (topk_indices_single, O(n + K log K)); multi-key →
     * comparator heap (O(n log K) in compares, big win when K << n).
     * Falls through to the full sort whenever the topk path returns
     * NULL (unsupported type, computed-key sort, etc.).  Bounded to
     * n_sort <= 16: the shortcut's key_cols/nfs scratch below is a
     * fixed-16 stack array; wider sorts skip straight to the general
     * sort_indices_ex path (itself n_cols-unbounded). */
    if (topk_shortcut_shape(n_sort, limit, nrows) && g && g->selection == NULL) {
        ray_t* key_cols[16];
        int    all_scan = 1;
        for (uint32_t k = 0; k < n_sort; k++)
            if (!(key_cols[k] = topk_key_col(g, op, ext, tbl, k))) { all_scan = 0; break; }
        if (all_scan) {
            if (n_sort == 1) {
                uint8_t desc = ext->sort.desc ? ext->sort.desc[0] : 0;
                ray_t* topk_res = ray_topk_table(tbl, key_cols[0], desc, topk_key_nf(ext, 0), limit);
                if (topk_res && !RAY_IS_ERR(topk_res)) return topk_res;
                if (topk_res && RAY_IS_ERR(topk_res)) ray_error_free(topk_res);
            } else {
                uint8_t nfs[16];
                for (uint32_t k = 0; k < n_sort; k++) nfs[k] = topk_key_nf(ext, k);
                ray_t* topk_res = ray_topk_table_multi(tbl, key_cols,
                    ext->sort.desc, nfs, n_sort, limit);
                if (topk_res && !RAY_IS_ERR(topk_res)) return topk_res;
                if (topk_res && RAY_IS_ERR(topk_res)) ray_error_free(topk_res);
            }
            /* topk_res == NULL → unsupported config, fall through. */
        }
    }

    /* Resolve sort key vectors.  n_sort is the (unbounded) widened sort
     * key count post-migration — carve the key-vector/owned-flag scratch
     * from the heap instead of two stack VLAs (stack-blow risk on worker
     * threads for wide sorts).  Single consolidated allocation: sort_vecs
     * (8-byte entries) first, sort_owned (1-byte entries) immediately
     * after; scratch_calloc zero-inits both, matching the prior memsets. */
    uint32_t n_sort_alloc = n_sort > 0 ? n_sort : 1;
    size_t sort_vecs_bytes = (size_t)n_sort_alloc * sizeof(ray_t*);
    ray_t* sort_hdr;
    char* sort_scratch = (char*)scratch_calloc(&sort_hdr,
        sort_vecs_bytes + (size_t)n_sort_alloc * sizeof(uint8_t));
    if (!sort_scratch) return ray_error("oom", NULL);
    ray_t** sort_vecs = (ray_t**)sort_scratch;
    uint8_t* sort_owned = (uint8_t*)(sort_scratch + sort_vecs_bytes);

    for (uint32_t k = 0; k < n_sort; k++) {
        ray_op_t* key_op = op_node(g, ext->sort.columns[k]);
        ray_op_ext_t* key_ext = find_ext(g, key_op->id);
        if (key_ext && key_ext->base.opcode == OP_SCAN) {
            sort_vecs[k] = sort_key_scan_col(g, op, tbl, key_op->id, key_ext->sym);
        } else if ((sort_vecs[k] = sort_key_proj_col(g, op, tbl, key_op->id))) {
            /* a computed output the SELECT below already projected */
        } else {
            ray_t* saved = g->table;
            g->table = tbl;
            sort_vecs[k] = exec_node(g, key_op);
            g->table = saved;
            sort_owned[k] = 1;
        }
        if (!sort_vecs[k] || RAY_IS_ERR(sort_vecs[k])) {
            ray_t* err = sort_vecs[k];
            if (!err && key_ext && key_ext->base.opcode == OP_SCAN) {
                ray_t* name = ray_sym_str(key_ext->sym);  /* borrowed */
                err = ray_error("schema", "sort key '%.*s' is not available to this SELECT",
                                name ? (int)ray_str_len(name) : 0,
                                name ? ray_str_ptr(name) : "");
            }
            if (!err) err = ray_error("nyi", "sort: a sort key has no value");
            for (uint32_t j = 0; j < k; j++) {
                if (sort_owned[j] && sort_vecs[j] && !RAY_IS_ERR(sort_vecs[j]))
                    ray_release(sort_vecs[j]);
            }
            scratch_free(sort_hdr);
            return err;
        }
    }

    /* With no take, an already ordered table needs no permutation or
     * gather.  The shared check rejects null-bearing and unsupported key
     * types; mixed directions still require the general comparator. */
    if (limit <= 0 && n_sort > 0 && !table_has_parted_col(tbl) &&
        (!g || !g->selection)) {
        uint8_t descending = ext->sort.desc ? ext->sort.desc[0] : 0;
        bool uniform = ray_is_vec(sort_vecs[0]) && sort_vecs[0]->len == nrows;
        for (uint32_t k = 1; k < n_sort && uniform; k++)
            if (!ray_is_vec(sort_vecs[k]) || sort_vecs[k]->len != nrows ||
                (ext->sort.desc ? ext->sort.desc[k] : 0) != descending) {
                uniform = false;
                break;
            }
        if (uniform && ray_key_cols_sorted(sort_vecs, n_sort, descending, nrows) &&
            !pool_cancelled(ray_pool_get())) {
            for (uint32_t k = 0; k < n_sort; k++)
                if (sort_owned[k]) ray_release(sort_vecs[k]);
            scratch_free(sort_hdr);
            ray_retain(tbl);
            return tbl;
        }
    }

    /* ---- Sort-index permutation reuse ----
     * When there is exactly one ascending sort key that is a direct column
     * scan and that column carries a fresh, null-free sort index, reuse the
     * pre-built ascending permutation instead of recomputing it.
     *
     * Restricted to ascending-only: reversing the asc perm for DESC would
     * swap tie-group positions (stable DESC sort keeps ties in iota order;
     * reversed ASC perm would put them in reverse-iota order — a visible
     * difference that would fail the differential).
     *
     * g->selection is always NULL here (exec.c compacts it before calling
     * exec_sort); the gate still checks defensively.
     *
     * The null-free restriction (idx_fresh_nonull) is no longer about where
     * nulls land: the perm and the sort now place them the same way, since
     * both take the default from sort_nulls_first.  It stands only on what
     * the index itself guarantees. */
    uint64_t* sorted_keys = NULL;
    ray_t* sorted_keys_hdr = NULL;
    ray_t* idx_vec;
    if (n_sort == 1 &&
        (!ext->sort.desc || !ext->sort.desc[0]) &&
        (!g || !g->selection) &&
        !sort_owned[0] && sort_vecs[0]) {
        ray_t* perm = ray_index_sort_perm_fresh(sort_vecs[0]);
        if (perm) {
            /* Index eligible and fresh: consult + hit. */
            ray_idx_consults[IDX_SITE_SORT]++;
            ray_idx_hits[IDX_SITE_SORT]++;
            ray_idx_note_use(sort_vecs[0]);
            ray_retain(perm);
            idx_vec = perm;
            goto sort_idx_ready;
        }
    }
    idx_vec = sort_indices_ex(sort_vecs, ext->sort.desc,
                              ext->sort.nulls_first, n_sort, nrows,
                              &sorted_keys, &sorted_keys_hdr, NULL);
sort_idx_ready:;
    if (!idx_vec || RAY_IS_ERR(idx_vec)) {
        if (sorted_keys_hdr) scratch_free(sorted_keys_hdr);
        for (uint32_t k = 0; k < n_sort; k++) {
            if (sort_owned[k] && sort_vecs[k] && !RAY_IS_ERR(sort_vecs[k]))
                ray_release(sort_vecs[k]);
        }
        scratch_free(sort_hdr);
        return idx_vec ? idx_vec : ray_error("oom", NULL);
    }
    int64_t* sorted_idx = (int64_t*)ray_data(idx_vec);

    /* Check cancellation before expensive gather phase */
    {
        ray_pool_t* cp = ray_pool_get();
        if (pool_cancelled(cp)) {
            if (sorted_keys_hdr) scratch_free(sorted_keys_hdr);
            for (uint32_t k = 0; k < n_sort; k++) {
                if (sort_owned[k] && sort_vecs[k] && !RAY_IS_ERR(sort_vecs[k]))
                    ray_release(sort_vecs[k]);
            }
            scratch_free(sort_hdr);
            ray_release(idx_vec);
            return ray_error("cancel", NULL);
        }
    }

    /* Materialize sorted result - fused multi-column gather.
     * When limit > 0, only gather the first `limit` rows (SORT+LIMIT fusion). */
    int64_t gather_rows = nrows;
    if (limit > 0 && limit < nrows) gather_rows = limit;

    ray_t* result = ray_table_new(ncols);
    if (!result || RAY_IS_ERR(result)) {
        if (sorted_keys_hdr) scratch_free(sorted_keys_hdr);
        for (uint32_t k = 0; k < n_sort; k++) {
            if (sort_owned[k] && sort_vecs[k] && !RAY_IS_ERR(sort_vecs[k]))
                ray_release(sort_vecs[k]);
        }
        scratch_free(sort_hdr);
        ray_release(idx_vec);
        return result;
    }

    /* Pre-allocate all output columns, then do a single fused gather pass */
    ray_pool_t* gather_pool = (gather_rows > RAY_PARALLEL_THRESHOLD) ? ray_pool_get() : NULL;
    ray_t* new_cols[ncols];
    ray_t* src_cols[ncols];   /* borrowed: the plain source columns */
    int64_t col_names[ncols];
    for (int64_t c = 0; c < ncols; c++) {
        ray_t* col = ray_table_col_idx(tbl, c);
        col_names[c] = ray_table_col_name(tbl, c);
        src_cols[c] = col;
        if (col && RAY_IS_ERR(col)) {
            for (int64_t j = 0; j < c; j++)
                if (new_cols[j]) ray_release(new_cols[j]);
            ray_release(result);
            if (sorted_keys_hdr) scratch_free(sorted_keys_hdr);
            for (uint32_t k = 0; k < n_sort; k++)
                if (sort_owned[k] && sort_vecs[k] && !RAY_IS_ERR(sort_vecs[k]))
                    ray_release(sort_vecs[k]);
            scratch_free(sort_hdr);
            ray_release(idx_vec);
            return col;
        }
        if (!col) { new_cols[c] = NULL; continue; }
        ray_t* nc;
        if (col->type == RAY_LIST) {
            /* LIST: element-wise gather with retain (not memcpy-safe) */
            nc = ray_list_new(gather_rows);
        } else {
            nc = col_vec_new(col, gather_rows);
            /* the gather below raw-copies SYM cell ids — the output
             * resolves over the source's dictionary (sym-domain Phase 2) */
            if (nc && !RAY_IS_ERR(nc) && col->type == RAY_SYM)
                ray_sym_vec_adopt_domain(nc, col);
        }
        if (!nc || RAY_IS_ERR(nc)) {
            for (int64_t j = 0; j < c; j++)
                if (new_cols[j]) ray_release(new_cols[j]);
            ray_release(result);
            if (sorted_keys_hdr) scratch_free(sorted_keys_hdr);
            for (uint32_t k = 0; k < n_sort; k++)
                if (sort_owned[k] && sort_vecs[k] && !RAY_IS_ERR(sort_vecs[k]))
                    ray_release(sort_vecs[k]);
            scratch_free(sort_hdr);
            ray_release(idx_vec);
            return nc ? nc : ray_error("oom", NULL);
        }
        if (col->type == RAY_LIST) {
            ray_t** src_ptrs = (ray_t**)ray_data(col);
            ray_t** dst_ptrs = (ray_t**)ray_data(nc);
            for (int64_t r = 0; r < gather_rows; r++) {
                dst_ptrs[r] = src_ptrs[sorted_idx[r]];
                if (dst_ptrs[r]) ray_retain(dst_ptrs[r]);
            }
        }
        nc->len = gather_rows;
        new_cols[c] = nc;
    }

    /* Decode-gather optimisation: decode the sort key column directly from
     * sorted radix keys (sequential writes) instead of random-access gather.
     * Only for single-key, non-SYM sorts where radix keys are available.
     * Narrow-int + has_nulls uses a +1-shifted encoding that radix_decode_into
     * doesn't invert, so fall back to gather there. */
    int8_t sk0_type = sort_vecs[0] ? sort_vecs[0]->type : 0;
    bool sk0_shifted = sort_vecs[0] &&
                       ray_vec_may_have_nulls(sort_vecs[0]) &&
                       (sk0_type == RAY_BOOL || sk0_type == RAY_U8 ||
                        sk0_type == RAY_I16);
    int64_t sort_key_sym = -1;
    if (sorted_keys && n_sort == 1 && !RAY_IS_SYM(sk0_type) && !sk0_shifted) {
        ray_op_ext_t* key_ext = find_ext(g, ext->sort.columns[0]);
        if (key_ext && key_ext->base.opcode == OP_SCAN)
            sort_key_sym = key_ext->sym;
    }
    int64_t decode_col_idx = -1;
    if (sort_key_sym >= 0) {
        for (int64_t c = 0; c < ncols; c++) {
            if (col_names[c] == sort_key_sym && new_cols[c]) {
                decode_col_idx = c;
                break;
            }
        }
    }

    if (decode_col_idx >= 0) {
        radix_decode_into(ray_data(new_cols[decode_col_idx]),
                          sort_vecs[0]->type, sorted_keys,
                          gather_rows, ext->sort.desc ? ext->sort.desc[0] : 0);
    }

    /* Gather all columns using sorted indices, in batches of MGATHER_MAX_COLS.
     * LIST columns are skipped here — they were gathered with retain above. */
    for (int64_t base = 0; base < ncols; ) {
        char*   g_srcs[MGATHER_MAX_COLS];
        char*   g_dsts[MGATHER_MAX_COLS];
        uint8_t g_esz[MGATHER_MAX_COLS];
        int64_t g_nc = 0;
        for (; base < ncols && g_nc < MGATHER_MAX_COLS; base++) {
            if (!new_cols[base] || base == decode_col_idx) continue;
            ray_t* col = src_cols[base];
            if (col->type == RAY_LIST) continue;
            g_srcs[g_nc] = (char*)ray_data(col);
            g_dsts[g_nc] = (char*)ray_data(new_cols[base]);
            g_esz[g_nc]  = col_esz(col);
            g_nc++;
        }
        if (g_nc == 0) continue;
        if (n_sort == 1)
            partitioned_gather(gather_pool, sorted_idx, gather_rows,
                               nrows, g_srcs, g_dsts, g_esz, g_nc);
        else {
            multi_gather_ctx_t mg = { .idx = sorted_idx, .ncols = g_nc };
            for (int64_t i = 0; i < g_nc; i++) {
                mg.srcs[i] = g_srcs[i];
                mg.dsts[i] = g_dsts[i];
                mg.esz[i]  = g_esz[i];
            }
            if (gather_pool)
                ray_pool_dispatch(gather_pool, multi_gather_fn, &mg,
                                 gather_rows);
            else
                multi_gather_fn(&mg, 0, 0, gather_rows);
        }
    }

    /* Propagate str_pool / null bitmaps from source columns */
    for (int64_t c = 0; c < ncols; c++) {
        if (!new_cols[c]) continue;
        ray_t* col = src_cols[c];
        if (!col) continue;
        col_propagate_str_pool(new_cols[c], col);
        /* Gather null bits in sorted order */
        bool src_has_nulls = ray_vec_may_have_nulls(col);
        if (src_has_nulls) {
            for (int64_t r = 0; r < gather_rows; r++)
                if (ray_vec_is_null(col, sorted_idx[r]))
                    ray_vec_set_null(new_cols[c], r, true);
        }
    }

    for (int64_t c = 0; c < ncols; c++) {
        if (!new_cols[c]) continue;
        result = ray_table_add_col(result, col_names[c], new_cols[c]);
        ray_release(new_cols[c]);
    }

    /* Free sorted radix keys scratch buffer */
    if (sorted_keys_hdr) scratch_free(sorted_keys_hdr);

    /* Free expression-evaluated sort keys */
    for (uint32_t k = 0; k < n_sort; k++) {
        if (sort_owned[k] && sort_vecs[k] && !RAY_IS_ERR(sort_vecs[k]))
            ray_release(sort_vecs[k]);
    }
    scratch_free(sort_hdr);

    ray_release(idx_vec);
    return result;
}

/* ---- HEAD(SORT) under a lazy selection: late materialization ----
 * The old route compacted every column of the table under the selection,
 * then took the top `limit` rows of the compacted table (ray_topk_table /
 * _multi) and gathered them again.  Here only the sort keys are compacted;
 * the top-k runs on them exactly as it ran on the compacted table (the
 * same values at the same positions, ties kept by the lower position);
 * the winners' positions are mapped back to source rows through the
 * selection, and only those rows of every column are compacted (a rowsel
 * of the winners, ascending) and put in the top-k order by the same
 * gather.  So the answer is the old route's, row for row, and every
 * column but the keys is read for `limit` rows instead of the selection's
 * (parted q24: 646 survivors of 105 columns gathered for 10 results).
 * NULL when the shape is not the one the top-k shortcut takes (the caller
 * compacts the whole table and sorts, as before). */
static ray_t* sel_rows_rowsel(int64_t nrows, const int64_t* rows, int64_t k) {
    int64_t idx_count = 0;
    for (int64_t i = 0; i < k; ) {
        int64_t seg = rows[i] / RAY_MORSEL_ELEMS, j = i;
        while (j < k && rows[j] / RAY_MORSEL_ELEMS == seg) j++;
        int64_t seglen = nrows - seg * RAY_MORSEL_ELEMS < RAY_MORSEL_ELEMS ? nrows - seg * RAY_MORSEL_ELEMS : RAY_MORSEL_ELEMS;
        if (j - i != seglen) idx_count += j - i;
        i = j;
    }
    ray_t* sel = ray_rowsel_new(nrows, k, idx_count);
    if (!sel) return NULL;
    ray_rowsel_t* m = ray_rowsel_meta(sel);
    uint8_t* flags = ray_rowsel_flags(sel);
    uint32_t* offs = ray_rowsel_offsets(sel);
    uint16_t* idx = ray_rowsel_idx(sel);
    memset(flags, RAY_SEL_NONE, m->n_segs);
    uint32_t at = 0;
    int64_t i = 0;
    for (uint32_t seg = 0; seg < m->n_segs; seg++) {
        offs[seg] = at;
        int64_t j = i;
        while (j < k && rows[j] / RAY_MORSEL_ELEMS == (int64_t)seg) j++;
        if (j == i) continue;
        int64_t seglen = nrows - (int64_t)seg * RAY_MORSEL_ELEMS < RAY_MORSEL_ELEMS
                       ? nrows - (int64_t)seg * RAY_MORSEL_ELEMS : RAY_MORSEL_ELEMS;
        if (j - i == seglen) {
            flags[seg] = RAY_SEL_ALL;
        } else {
            flags[seg] = RAY_SEL_MIX;
            for (int64_t q = i; q < j; q++) idx[at++] = (uint16_t)(rows[q] - (int64_t)seg * RAY_MORSEL_ELEMS);
        }
        i = j;
    }
    offs[m->n_segs] = at;
    return sel;
}

/* A position pair: the winner's position in the compacted keys and its
 * rank in the top-k order. */
typedef struct { int64_t pos, rank; } sel_late_pair_t;
static int sel_late_cmp(const void* a, const void* b) {
    int64_t x = ((const sel_late_pair_t*)a)->pos, y = ((const sel_late_pair_t*)b)->pos;
    return (x > y) - (x < y);
}

static _Atomic(uint64_t) g_late_heads;   /* test hook: late-materialized HEAD(SORT)s */
uint64_t ray_sort_test_late_heads(void) { return atomic_load_explicit(&g_late_heads, memory_order_relaxed); }

ray_t* exec_sort_head_sel(ray_graph_t* g, ray_op_t* op, ray_t* tbl, ray_t* sel, int64_t limit) {
    if (!g || !tbl || tbl->type != RAY_TABLE || !sel) return NULL;
    ray_op_ext_t* ext = find_ext(g, op->id);
    if (!ext) return NULL;
    uint32_t n_sort = ext->sort.n_cols;
    ray_rowsel_t* meta = ray_rowsel_meta(sel);
    int64_t nrows = ray_table_nrows(tbl), pass = meta->total_pass;
    /* exec_sort's top-k shortcut gate, as it would see the compacted
     * table (its rows: the selection's), and ray_topk_table's LIST rule */
    if (!topk_shortcut_shape(n_sort, limit, pass) || meta->nrows != nrows || topk_has_list(tbl)) return NULL;
    /* keys resolved by name on the key table (sort_key_scan_col's
     * projected-child case keeps the old route) */
    ray_op_t* child = op_child(g, op, 0);
    if (child && child->opcode == OP_SELECT) return NULL;
    int64_t ncols = ray_table_ncols(tbl);
    int64_t keys[16];
    for (uint32_t k = 0; k < n_sort; k++) {
        uint32_t id;
        if (!topk_scan_key(g, ext, k, &id, &keys[k])) return NULL;
        bool found = false;
        for (int64_t c = 0; c < ncols && !found; c++) found = ray_table_col_name(tbl, c) == keys[k];
        if (!found) return NULL;
    }
    // cppcheck-suppress uninitvar // the loop above fills every slot the count passed with it reads; with a zero count nothing is read
    ray_t* ktbl = sel_compact(g, tbl, sel, keys, (int)n_sort);
    if (!ktbl || RAY_IS_ERR(ktbl)) return ktbl;
    ray_t* key_cols[16];
    uint8_t nfs[16];
    for (uint32_t k = 0; k < n_sort; k++) {
        key_cols[k] = topk_key_col(g, op, ext, ktbl, k);
        nfs[k] = topk_key_nf(ext, k);
        /* a short key: sel_compact's alloc fallback handed back the table */
        if (!key_cols[k] || key_cols[k]->len != pass) { ray_release(ktbl); return key_cols[k] ? ray_error("oom", NULL) : NULL; }
    }
    ray_t* idx = n_sort == 1
        ? topk_indices_single(key_cols[0], ext->sort.desc ? ext->sort.desc[0] : 0, nfs[0], pass, limit)
        : topk_indices_cmp(key_cols, ext->sort.desc, nfs, (uint8_t)n_sort, pass, limit);
    ray_release(ktbl);
    if (!idx || RAY_IS_ERR(idx)) {                      /* unsupported, or the full sort reports it */
        if (idx) ray_error_free(idx);
        return NULL;
    }
    /* the winners' source rows, ascending, through the selection's segments */
    const int64_t* pos = (const int64_t*)ray_data(idx);
    ray_t* ph = NULL;
    sel_late_pair_t* pr = (sel_late_pair_t*)scratch_alloc(&ph, (size_t)limit * sizeof(sel_late_pair_t));
    ray_t* rh = NULL;
    int64_t* rows = (int64_t*)scratch_alloc(&rh, (size_t)limit * sizeof(int64_t));
    ray_t* perm = ray_vec_new(RAY_I64, limit);
    if (!pr || !rows || !perm || RAY_IS_ERR(perm)) {
        if (ph) scratch_free(ph);
        if (rh) scratch_free(rh);
        if (perm && RAY_IS_ERR(perm)) ray_error_free(perm);   /* errors are not refcounted */
        else if (perm) ray_release(perm);
        ray_release(idx);
        return ray_error("oom", NULL);
    }
    for (int64_t i = 0; i < limit; i++) { pr[i].pos = pos[i]; pr[i].rank = i; }
    ray_release(idx);
    qsort(pr, (size_t)limit, sizeof *pr, sel_late_cmp);
    const uint8_t* flags = ray_rowsel_flags(sel);
    const uint32_t* offs = ray_rowsel_offsets(sel);
    const uint16_t* sidx = ray_rowsel_idx(sel);
    int64_t cum = 0, q = 0;
    for (uint32_t seg = 0; seg < meta->n_segs && q < limit; seg++) {
        if (flags[seg] == RAY_SEL_NONE) continue;
        int64_t lo = (int64_t)seg * RAY_MORSEL_ELEMS;
        int64_t cnt = flags[seg] == RAY_SEL_ALL ? (nrows - lo < RAY_MORSEL_ELEMS ? nrows - lo : RAY_MORSEL_ELEMS)
                                                : (int64_t)offs[seg + 1] - (int64_t)offs[seg];
        for (; q < limit && pr[q].pos < cum + cnt; q++) {
            int64_t l = pr[q].pos - cum;
            rows[q] = lo + (flags[seg] == RAY_SEL_ALL ? l : (int64_t)sidx[offs[seg] + l]);
        }
        cum += cnt;
    }
    perm->len = limit;
    int64_t* pm = (int64_t*)ray_data(perm);
    for (int64_t i = 0; i < limit; i++) pm[pr[i].rank] = i;  /* rank -> its row's place among the winners */
    scratch_free(ph);
    ray_t* err = NULL;
    if (q != limit) err = ray_error("corrupt", "sort: selection holds fewer rows than its %lld", (long long)pass);
    ray_t* wsel = err ? NULL : sel_rows_rowsel(nrows, rows, limit);
    scratch_free(rh);
    if (!err && !wsel) err = ray_error("oom", NULL);
    if (err) { ray_release(perm); return err; }
    ray_t* wtbl = sel_compact(g, tbl, wsel, NULL, 0);
    ray_rowsel_release(wsel);
    if (!wtbl || RAY_IS_ERR(wtbl)) { ray_release(perm); return wtbl ? wtbl : ray_error("oom", NULL); }
    if (ray_table_nrows(wtbl) != limit) {               /* sel_compact's alloc fallback: the table itself */
        ray_release(wtbl); ray_release(perm);
        return ray_error("oom", NULL);
    }
    ray_t* result = topk_gather_rows(wtbl, perm, limit);   /* releases perm */
    ray_release(wtbl);
    atomic_fetch_add_explicit(&g_late_heads, 1, memory_order_relaxed);
    return result;
}

/* ── Builtins ── */

/* Shared eager kernel — called by the OP_ASC executor. */
ray_t* asc_vec_eager(ray_t* x) {
    int64_t n = ray_len(x);
    uint8_t desc = 0;
    return ray_sort(&x, &desc, NULL, 1, n);
}

/* (asc v) — sort vector ascending */
ray_t* ray_asc_fn(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x;

    /* Extend an existing chain. */
    if (ray_is_lazy(x)) return ray_lazy_append(x, OP_ASC);

    if (ray_is_atom(x)) { ray_retain(x); return x; }
    if (!ray_is_vec(x)) {
        if (ray_is_empty_list(x)) { ray_retain(x); return x; }   /* (list) in, (list) out (#1790) */
        return ray_error("type", "asc expects a vector");
    }
    int64_t n = ray_len(x);
    if (n <= 1) { ray_retain(x); return x; }

    /* Concrete vector: start a fresh chain. */
    ray_graph_t* g = ray_graph_new_small(NULL);
    if (!g) return ray_error("oom", NULL);
    ray_op_t* in = ray_graph_input_vec(g, x);
    ray_op_t* op = ray_asc_op(g, in);
    return ray_lazy_wrap(g, op);
}

/* Shared eager kernel — called by the OP_DESC executor. */
ray_t* desc_vec_eager(ray_t* x) {
    int64_t n = ray_len(x);
    uint8_t desc = 1;
    return ray_sort(&x, &desc, NULL, 1, n);
}

/* (desc v) — sort vector descending */
ray_t* ray_desc_fn(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x;

    /* Extend an existing chain. */
    if (ray_is_lazy(x)) return ray_lazy_append(x, OP_DESC);

    if (ray_is_atom(x)) { ray_retain(x); return x; }
    if (!ray_is_vec(x)) {
        if (ray_is_empty_list(x)) { ray_retain(x); return x; }   /* (list) in, (list) out (#1790) */
        return ray_error("type", "desc expects a vector");
    }
    int64_t n = ray_len(x);
    if (n <= 1) { ray_retain(x); return x; }

    /* Concrete vector: start a fresh chain. */
    ray_graph_t* g = ray_graph_new_small(NULL);
    if (!g) return ray_error("oom", NULL);
    ray_op_t* in = ray_graph_input_vec(g, x);
    ray_op_t* op = ray_desc_op(g, in);
    return ray_lazy_wrap(g, op);
}

/* (iasc v) — ascending sort indices */
ray_t* ray_iasc_fn(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x;
    if (!ray_is_vec(x)) {
        ray_t* el_ = ray_empty_list_as(x, RAY_I64);   /* (list): as the empty I64 vector (#1790) */
        if (el_) { ray_t* r_ = ray_iasc_fn(el_); ray_release(el_); return r_; }
        return ray_error("type", "iasc expects a vector");
    }

    int64_t n = ray_len(x);
    uint8_t desc = 0;
    return ray_sort_indices(&x, &desc, NULL, 1, n);
}

/* (idesc v) — descending sort indices */
ray_t* ray_idesc_fn(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x;
    if (!ray_is_vec(x)) {
        ray_t* el_ = ray_empty_list_as(x, RAY_I64);   /* (list): as the empty I64 vector (#1790) */
        if (el_) { ray_t* r_ = ray_idesc_fn(el_); ray_release(el_); return r_; }
        return ray_error("type", "idesc expects a vector");
    }

    int64_t n = ray_len(x);
    uint8_t desc = 1;
    return ray_sort_indices(&x, &desc, NULL, 1, n);
}

/* (rank v) — rank positions (inverse permutation of iasc) */
ray_t* ray_rank_fn(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x;
    if (!ray_is_vec(x)) {
        ray_t* el_ = ray_empty_list_as(x, RAY_I64);   /* (list): as the empty I64 vector (#1790) */
        if (el_) { ray_t* r_ = ray_rank_fn(el_); ray_release(el_); return r_; }
        return ray_error("type", "rank expects a vector");
    }

    int64_t n = ray_len(x);
    uint8_t desc = 0;
    ray_t* idx = ray_sort_indices(&x, &desc, NULL, 1, n);
    if (RAY_IS_ERR(idx)) return idx;

    ray_t* result = ray_vec_new(RAY_I64, n);
    if (RAY_IS_ERR(result)) { ray_release(idx); return result; }
    result->len = n;

    int64_t* idx_data = (int64_t*)ray_data(idx);
    int64_t* rank_data = (int64_t*)ray_data(result);
    for (int64_t i = 0; i < n; i++)
        rank_data[idx_data[i]] = i;

    ray_release(idx);
    return result;
}

/* Pool worker for the already-in-order detection scan: each task verifies
 * consecutive-row order over [start,end) INCLUDING the (start-1,start)
 * boundary pair, so chunk edges are covered.  The shared flag only ever
 * transitions 1 -> 0 atomically and doubles as a bail signal. No payload is
 * published through it; the dispatch barrier joins all tasks before return. */
typedef struct {
    ray_t**  key_cols;
    const ray_sym_rank_t** sym_ranks; /* lexical rank by raw intern ID, prepared before dispatch */
    int64_t  n_keys;
    uint8_t  descending;
    _Atomic int* ordered;
} sorted_check_ctx_t;

/* Unranked symbol keys are scanned serially; a rank budget refusal does
 * not mean their lexical order is undecidable. Equal IDs need no lookup. */
static int sorted_check_sym_cmp(const sorted_check_ctx_t* c, int64_t k,
                                int64_t ia, int64_t ib) {
    if (ia == ib) return 0;
    if (c->sym_ranks && c->sym_ranks[k]) {
        uint32_t ra = ray_sym_rank_of(c->sym_ranks[k], (uint32_t)ia);
        uint32_t rb = ray_sym_rank_of(c->sym_ranks[k], (uint32_t)ib);
        return (ra > rb) - (ra < rb);
    }
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(c->key_cols[k]);
    ray_t* sa = ray_sym_domain_str(dom, ia);
    ray_t* sb = ray_sym_domain_str(dom, ib);
    uint32_t la = sa ? (uint32_t)ray_str_len(sa) : 0;
    uint32_t lb = sb ? (uint32_t)ray_str_len(sb) : 0;
    uint32_t ml = la < lb ? la : lb;
    int cmp = ml ? memcmp(ray_str_ptr(sa), ray_str_ptr(sb), ml) : 0;
    return cmp ? cmp : (la > lb) - (la < lb);
}

/* Share the budgeted probe and worker scan at the secondary's physical
 * width. TIME is int32_t; I64/TIMESTAMP are int64_t. Dispatch once outside
 * rows; comparison budget is still spent only at unequal SYM boundaries. */
#define SORTED_SYM_SECONDARY(lane_t) do { \
    int64_t comparisons = 0; \
    ray_t* sc = c->key_cols[0]; \
    const void* sd = ray_data(sc); \
    uint8_t sattrs = sc->attrs; \
    const lane_t* restrict tv = (const lane_t*)ray_data(c->key_cols[1]); \
    for (int64_t b = start; b < end; b += 4096) { \
        if (!atomic_load_explicit(c->ordered, memory_order_relaxed)) return false; \
        int64_t e = b + 4096 < end ? b + 4096 : end; \
        for (int64_t i = b; i < e; i++) { \
            int64_t ia = ray_read_sym(sd, i - 1, RAY_SYM, sattrs); \
            int64_t ib = ray_read_sym(sd, i,     RAY_SYM, sattrs); \
            if (RAY_LIKELY(ia == ib)) { \
                if (tv[i] < tv[i - 1]) { atomic_store_explicit(c->ordered, 0, memory_order_relaxed); return false; } \
            } else { \
                int cmp = sorted_check_sym_cmp(c, 0, ia, ib); \
                if (cmp > 0) { atomic_store_explicit(c->ordered, 0, memory_order_relaxed); return false; } \
                if (next_row && ++comparisons >= RAY_MORSEL_ELEMS) { \
                    *next_row = i + 1; \
                    return true; \
                } \
            } \
        } \
    } \
    if (next_row) *next_row = end; \
    return true; \
} while (0)

static bool sorted_check_sym_numeric(sorted_check_ctx_t* c, int64_t start,
                                      int64_t end, int64_t* next_row) {
    if (c->key_cols[1]->type == RAY_TIME)
        SORTED_SYM_SECONDARY(int32_t);
    else
        SORTED_SYM_SECONDARY(int64_t);
}
#undef SORTED_SYM_SECONDARY

static void sorted_check_fn(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    sorted_check_ctx_t* c = (sorted_check_ctx_t*)raw;
    if (start < 1) start = 1;

    /* Specialized (SYM, integer-secondary) two-key loop.  The generic loop
     * below pays a type-switch per read and an atomic flag load per row;
     * here adjacent sym ids
     * compare directly (equal ids on ~all rows of a sorted table — the
     * lexical comparison only runs at run boundaries), the secondary key
     * reads TIME as int32_t and I64/TIMESTAMP as int64_t, and the bail flag
     * is polled per 4096-row block.
     *
     * Callers reach this only for null-free keys (ray_key_cols_sorted rejects
     * actual nulls up front, including for SYM).  That is not squeamishness
     * about in-band nulls: this loop ranks sym 0 by its domain string, i.e.
     * smallest, whereas the real sort places nulls by the `nulls_first` flag
     * independently of payload.  See the note on ray_key_cols_sorted. */
    if (!c->descending && c->n_keys == 2 &&
        c->key_cols[0]->type == RAY_SYM &&
        (c->key_cols[1]->type == RAY_I64 ||
         c->key_cols[1]->type == RAY_TIME ||
         c->key_cols[1]->type == RAY_TIMESTAMP) &&
        !ray_vec_may_have_nulls(c->key_cols[1])) {
        sorted_check_sym_numeric(c, start, end, NULL);
        return;
    }

    for (int64_t i = start; i < end; i++) {
        if (!atomic_load_explicit(c->ordered, memory_order_relaxed)) return;   /* another task already found a violation */
        int cmp = 0;
        for (int64_t k = 0; k < c->n_keys && cmp == 0; k++) {
            ray_t* col = c->key_cols[k];
            if (col->type == RAY_SYM) {
                int64_t ia = ray_read_sym(ray_data(col), i - 1, RAY_SYM, col->attrs);
                int64_t ib = ray_read_sym(ray_data(col), i,     RAY_SYM, col->attrs);
                if (ia != ib) {
                    cmp = sorted_check_sym_cmp(c, k, ia, ib);
                }
            } else {
                int64_t va = read_col_i64(ray_data(col), i - 1, col->type, col->attrs);
                int64_t vb = read_col_i64(ray_data(col), i,     col->type, col->attrs);
                cmp = (va > vb) - (va < vb);
            }
        }
        if (c->descending ? (cmp < 0) : (cmp > 0)) { atomic_store_explicit(c->ordered, 0, memory_order_relaxed); return; }
    }
}

/* Preparation-only serial probe. Spend at most one morsel of actual
 * symbol comparisons, rather than one morsel of rows. Equal IDs and keys
 * bypassed by a preceding key's ordering consume no budget. Constant and
 * low-transition inputs finish here without any rank preparation. */
static bool sorted_check_probe(sorted_check_ctx_t* c, int64_t nrows,
                                int64_t* next_row) {
    /* Probe and worker use the same width-correct ascending typed scan. */
    if (!c->descending && c->n_keys == 2 &&
        c->key_cols[0]->type == RAY_SYM &&
        (c->key_cols[1]->type == RAY_I64 ||
         c->key_cols[1]->type == RAY_TIME ||
         c->key_cols[1]->type == RAY_TIMESTAMP) &&
        !ray_vec_may_have_nulls(c->key_cols[1]))
        return sorted_check_sym_numeric(c, 1, nrows, next_row);
    int64_t comparisons = 0;
    for (int64_t i = 1; i < nrows; i++) {
        int cmp = 0;
        for (int64_t k = 0; k < c->n_keys && cmp == 0; k++) {
            ray_t* col = c->key_cols[k];
            if (col->type == RAY_SYM) {
                int64_t ia = ray_read_sym(ray_data(col), i - 1, RAY_SYM, col->attrs);
                int64_t ib = ray_read_sym(ray_data(col), i, RAY_SYM, col->attrs);
                if (ia != ib) {
                    comparisons++;
                    cmp = sorted_check_sym_cmp(c, k, ia, ib);
                }
            } else {
                int64_t va = read_col_i64(ray_data(col), i - 1, col->type, col->attrs);
                int64_t vb = read_col_i64(ray_data(col), i, col->type, col->attrs);
                cmp = (va > vb) - (va < vb);
            }
        }
        if (c->descending ? cmp < 0 : cmp > 0) return false;
        if (comparisons >= RAY_MORSEL_ELEMS) {
            *next_row = i + 1;
            return true;
        }
    }
    *next_row = nrows;
    return true;
}

/* Only table scans large enough to use secondary workers prepare ranks,
 * and only after the unranked probe exhausts its comparison budget. Small,
 * serial and partition checks keep their cheap early-exit string scan.
 * Prepared ranks are returned to the table caller, which either frees them
 * on the sorted shortcut or lends them to the real sort after a late
 * inversion. A density/OOM refusal retains serial lexical comparison.
 * Optional rank/header arrays are caller-owned, zeroed heap storage; the
 * partition caller supplies neither and needs no per-key rank buffers. */
static bool sorted_check_run(ray_t** key_cols, int64_t n_keys,
                             uint8_t descending, int64_t nrows,
                             const ray_sym_rank_t** ranks, ray_t** rank_hdrs) {
    if (nrows < 2) return true;
    _Atomic int ordered = 1;
    sorted_check_ctx_t sctx = {
        .key_cols = key_cols, .sym_ranks = ranks, .n_keys = n_keys,
        .descending = descending, .ordered = &ordered,
    };
    ray_pool_t* pool = ray_pool_get();
    bool parallel = pool && ray_pool_total_workers(pool) > 1 &&
                    nrows >= RAY_PARALLEL_THRESHOLD;
    bool has_sym = false;
    for (int64_t k = 0; k < n_keys; k++)
        if (key_cols[k]->type == RAY_SYM) { has_sym = true; break; }
    int64_t start = 1;
    if (has_sym && ranks && rank_hdrs && parallel) {
        if (!sorted_check_probe(&sctx, nrows, &start)) return false;
        if (start == nrows) return true;
        for (int64_t k = 0; k < n_keys; k++) {
            if (key_cols[k]->type != RAY_SYM) continue;
            ranks[k] = build_sym_rank(key_cols[k], nrows, &rank_hdrs[k]);
            if (!ranks[k]) { parallel = false; break; }
        }
    } else if (has_sym) {
        parallel = false;
    }
    if (parallel) {
        uint64_t skips = ray_pool_skips(pool);
        ray_pool_dispatch(pool, sorted_check_fn, &sctx, nrows);
        /* a task a cancel skipped compared nothing: not known in order
         * (#2210) */
        if (ray_pool_skipped(pool, skips)) return false;
    } else
        sorted_check_fn(&sctx, 0, start, nrows);
    return atomic_load_explicit(&ordered, memory_order_relaxed) != 0;
}

/* Public: are these key columns already in sorted order under the sort's
 * lexicographic ordering (single uniform direction across all keys)?  Only
 * null-free integer-family / SYM keys are decidable — anything else (float,
 * STR/LIST, or a column containing nulls) returns false so the caller must NOT
 * assume sortedness (float NaN / null placement belong to the real sort).
 *
 * The null rejection stands even for SYM/STR, whose nulls are IN-BAND
 * ordinary values (sym id 0 is a real dictionary entry — the empty string at
 * position 0 of every symfile; a STR null is a zero-length descriptor).  That
 * in-band property is what lets the fused predicate evaluator compare them for
 * EQUALITY (see fp_col_supported_op in fused_pred.c), but it does NOT extend to
 * ORDER: the sort kernels give nulls a dedicated order class placed by the
 * `nulls_first` flag — sort_cmp answers `nf ? -1 : 1` for a null operand
 * without looking at the payload, and the single-key path partitions nulls out
 * and rotates them to the requested end.  A payload-only scan such as this one
 * ranks sym 0 as the smallest string, which now agrees with the default policy
 * (sort_nulls_first: a null is the smallest value) but not with a caller that
 * asked for the other end.  So the rejection is conservatism about the
 * requested placement, not an undecidable ordering — a caller that pins the
 * default could decide it.
 * O(nrows) with early bail on the first violation. Symbol keys use a serial
 * string scan without domain-sized rank preparation. A 0/1-row column is
 * trivially sorted.  Used by the parted ORDER BY streaming path in query.c
 * to verify each partition is internally sorted at O(partition), never a
 * full sort. */
bool ray_key_cols_sorted(ray_t** key_cols, int64_t n_keys, uint8_t descending,
                         int64_t nrows) {
    if (n_keys < 1) return true;
    /* Decidability gate runs UNCONDITIONALLY — a 0/1-row segment is trivially
     * "sorted", but an undecidable key type (float / STR / GUID) or a
     * null-bearing key must still return false so the caller declines rather
     * than silently treating an unorderable column as ordered. */
    for (int64_t k = 0; k < n_keys; k++) {
        int8_t t = key_cols[k]->type;
        if (ray_vec_has_nulls(key_cols[k])) return false;
        if (t != RAY_BOOL && t != RAY_U8 && t != RAY_I16 && t != RAY_I32 &&
            t != RAY_I64 && t != RAY_DATE && t != RAY_TIME &&
            t != RAY_TIMESTAMP && t != RAY_SYM)
            return false;
    }
    return sorted_check_run(key_cols, n_keys, descending, nrows, NULL, NULL);
}

static bool sort_part_key_type(int8_t t) {
    return t == RAY_SYM ||
           t == RAY_BOOL || t == RAY_U8  || t == RAY_I16 ||
           t == RAY_I32  || t == RAY_I64 || t == RAY_DATE ||
           t == RAY_TIME || t == RAY_TIMESTAMP;
}

static void sort_note_part_order(ray_t* col, int64_t order_sym) {
    if (!col || RAY_IS_ERR(col) || ray_index_kind(col) != RAY_IDX_PART)
        return;
    ray_index_payload(col->index)->u.part.order_sym = order_sym;
}

static ray_t* sort_stamp_part_col_owned(ray_t* col, int64_t order_sym) {
    if (!col || RAY_IS_ERR(col) ||
        (col->type != RAY_SYM && ray_vec_may_have_nulls(col)) ||
        !sort_part_key_type(col->type))
        return NULL;
    ray_t* w = col;
    ray_t* r = ray_index_attach_part(&w);
    if (!r || RAY_IS_ERR(r)) {
        ray_error_free(r);   /* owned here; ray_release leaves an error (#1854) */
        return NULL;
    }
    sort_note_part_order(w, order_sym);
    return w;
}

static ray_t* sort_stamp_ordered_table(ray_t* tbl, int64_t key_id,
                                       ray_t* key_col, int64_t order_sym) {
    if (!key_col ||
        (key_col->type != RAY_SYM && ray_vec_may_have_nulls(key_col)) ||
        !sort_part_key_type(key_col->type)) {
        ray_retain(tbl);
        return tbl;
    }

    /* The result is the source's columns with the key re-stamped.  Its
     * notes hold when the source's did, or when no other column has one. */
    int64_t key_at = -1;
    for (int64_t c = 0; c < ray_table_ncols(tbl) && key_at < 0; c++)
        if (ray_table_col_name(tbl, c) == key_id) key_at = c;
    bool notes_hold = ray_table_order_notes_hold(tbl) ||
                      ray_table_order_notes_absent(tbl, key_at);

    ray_t* stamped = key_col;
    ray_retain(stamped);
    ray_t* r = ray_index_attach_part(&stamped);
    if (!r || RAY_IS_ERR(r)) {
        ray_error_free(r);   /* owned here; ray_release leaves an error (#1854) */
        ray_release(stamped);
        ray_retain(tbl);
        return tbl;
    }
    sort_note_part_order(stamped, order_sym);

    int64_t ncols = ray_table_ncols(tbl);
    ray_t* out = ray_table_new(ncols);
    if (!out || RAY_IS_ERR(out)) {
        ray_release(stamped);
        return out ? out : ray_error("oom", NULL);
    }
    for (int64_t c = 0; c < ncols; c++) {
        int64_t cn = ray_table_col_name(tbl, c);
        ray_t* col = stamped;
        if (cn != key_id) {
            col = ray_table_slot_idx(tbl, c);
        }
        out = ray_table_add_col(out, cn, col);
        if (!out || RAY_IS_ERR(out)) {
            ray_release(stamped);
            return out ? out : ray_error("oom", NULL);
        }
    }
    ray_release(stamped);
    if (notes_hold) ray_table_mark_order_notes(out);
    return out;
}

/* Helper: resolve key symbols to table columns for xasc/xdesc */
ray_t* sort_table_by_keys(ray_t* tbl, ray_t* keys, uint8_t descending) {
    if (!tbl || tbl->type != RAY_TABLE)
        return ray_error("type", "xasc/xdesc expects a table as first argument");
    if (table_has_parted_col(tbl)) {
        /* The gather below indexes every column by row; a parted column holds
         * its segments, so sort a flattened copy, as select's sort does. */
        ray_t* flat = exec_flatten_parted_table(tbl);
        if (!flat || RAY_IS_ERR(flat)) return flat ? flat : ray_error("oom", NULL);
        ray_t* r = sort_table_by_keys(flat, keys, descending);
        ray_release(flat);
        return r;
    }

    /* keys can be a SYM atom, a SYM vector, or a list of SYM atoms */
    int64_t n_keys;
    if (keys->type == -RAY_SYM) {
        n_keys = 1;
    } else if (keys->type == RAY_SYM) {
        n_keys = ray_len(keys);
    } else if (is_list(keys)) {
        n_keys = ray_len(keys);
    } else {
        return ray_error("type", "xasc/xdesc key must be a symbol or list of symbols");
    }

    if (n_keys == 0) { ray_retain(tbl); return tbl; }

    /* Exact-size heap carve: ids, columns, optional rank pointers/headers,
     * then descending bytes. Key counts are unbounded, including repeated
     * names, so no per-key arrays may live on the stack. Freed on every exit. */
    const size_t per_key = sizeof(int64_t) + sizeof(ray_t*) +
                           sizeof(ray_sym_rank_t*) + sizeof(ray_t*) + sizeof(uint8_t);
    if ((uint64_t)n_keys > SIZE_MAX / per_key)
        return ray_error("limit", "xasc/xdesc: too many sort keys");
    ray_t* k_hdr;
    int64_t* key_ids = (int64_t*)scratch_calloc(&k_hdr, (size_t)n_keys * per_key);
    if (!key_ids) return ray_error("oom", NULL);
    ray_t** key_cols = (ray_t**)(key_ids + n_keys);
    const ray_sym_rank_t** prepared_ranks = (const ray_sym_rank_t**)(key_cols + n_keys);
    ray_t** prepared_hdrs = (ray_t**)(prepared_ranks + n_keys);
    uint8_t* descs = (uint8_t*)(prepared_hdrs + n_keys);

    if (keys->type == -RAY_SYM) {
        /* Single symbol atom */
        key_ids[0] = keys->i64;
    } else if (keys->type == RAY_SYM) {
        /* SYM vector */
        int64_t* syms = (int64_t*)ray_data(keys);
        for (int64_t i = 0; i < n_keys; i++) key_ids[i] = syms[i];
    } else {
        /* List of symbol atoms */
        ray_t** elems = (ray_t**)ray_data(keys);
        for (int64_t i = 0; i < n_keys; i++) {
            if (elems[i]->type != -RAY_SYM) {
                scratch_free(k_hdr);
                return ray_error("type", "xasc/xdesc key must be a symbol");
            }
            key_ids[i] = elems[i]->i64;
        }
    }

    int64_t nrows = ray_table_nrows(tbl);
    if (nrows <= 1) { scratch_free(k_hdr); ray_retain(tbl); return tbl; }

    /* Resolve key columns */
    for (int64_t i = 0; i < n_keys; i++) {
        key_cols[i] = ray_table_col(tbl, key_ids[i]);
        if (key_cols[i] && RAY_IS_ERR(key_cols[i])) {
            ray_t* err = key_cols[i];
            scratch_free(k_hdr);
            return err;
        }
        if (!key_cols[i]) {
            scratch_free(k_hdr);
            return ray_error("domain", "xasc/xdesc: key column not found in table");
        }
    }

    /* Build descs array */
    for (int64_t i = 0; i < n_keys; i++) descs[i] = descending;

    /* Already-in-order detection: one bail-early pass comparing consecutive
     * rows with EXACTLY the sort's ordering — integer family raw, SYM
     * lexicographic through the column's domain (build_sym_rank's
     * comparator: memcmp over the common prefix, then length).  A table
     * that already sits in the requested order — e.g. an in-query
     * (xasc t ['sym 'time]) re-asserting the store's layout — returns the
     * input retained: the sort, the whole-table gather and the null/attr
     * propagation all vanish.  Restricted to null-free integer-family and
     * SYM keys: null placement and float NaN ordering belong to the real
     * sort. A bounded-comparison serial probe rejects common unsorted inputs
     * and finishes low-transition inputs without rank setup. Late inversions
     * after rank setup reuse prepared ranks in the real sort. */
    {
        bool detectable = true;
        for (int64_t k = 0; k < n_keys && detectable; k++) {
            int8_t t = key_cols[k]->type;
            if (ray_vec_has_nulls(key_cols[k])) detectable = false;
            else if (t != RAY_BOOL && t != RAY_U8 && t != RAY_I16 &&
                     t != RAY_I32 && t != RAY_I64 && t != RAY_DATE &&
                     t != RAY_TIME && t != RAY_TIMESTAMP && t != RAY_SYM)
                detectable = false;
        }
        if (detectable) {
            ray_pool_t* cpool = ray_pool_get();
            uint64_t cskips = ray_pool_skips(cpool);
            bool ordered = sorted_check_run(key_cols, n_keys, descending, nrows,
                                            prepared_ranks, prepared_hdrs);
            /* the check cancelled: answer cancel, not a sort (#2210) */
            if (ray_pool_skipped(cpool, cskips)) {
                for (int64_t k = 0; k < n_keys; k++) scratch_free(prepared_hdrs[k]);
                scratch_free(k_hdr);
                return ray_error("cancel", NULL);
            }
            if (ordered) {
                ray_t* out = (descending || n_keys <= 1) ? NULL
                    : sort_stamp_ordered_table(tbl, key_ids[0], key_cols[0],
                                               n_keys > 1 ? key_ids[1] : -1);
                for (int64_t k = 0; k < n_keys; k++) scratch_free(prepared_hdrs[k]);
                scratch_free(k_hdr);
                if (out) return out;
                ray_retain(tbl);
                return tbl;
            }
        }
    }

    uint64_t* sorted_keys = NULL;
    ray_t* sorted_keys_hdr = NULL;
    ray_t* idx = sort_indices_ex(key_cols, descs, NULL, n_keys, nrows,
                                 &sorted_keys, &sorted_keys_hdr, prepared_ranks);
    for (int64_t k = 0; k < n_keys; k++) scratch_free(prepared_hdrs[k]);
    if (RAY_IS_ERR(idx)) {
        if (sorted_keys_hdr) scratch_free(sorted_keys_hdr);
        scratch_free(k_hdr);
        return idx;
    }

    int64_t* idx_data = (int64_t*)ray_data(idx);
    int64_t ncols = ray_table_ncols(tbl);

    /* Pre-allocate all output columns, then do a parallel multi-column
     * gather — same fast path exec_sort uses.  LIST columns are gathered
     * element-wise with retain; all other columns go through the
     * partitioned_gather / multi_gather_fn paths.  Null bits and
     * str_pool are propagated after the gather runs.
     *
     * Heap-allocate the per-column scratch arrays so the fast path
     * handles arbitrarily wide tables — avoids a VLA stack blow-up
     * and matches the pre-regression xasc behavior which supported
     * any column count via gather_by_idx. */
    ray_pool_t* gather_pool = (nrows > RAY_PARALLEL_THRESHOLD)
                              ? ray_pool_get() : NULL;

    ray_t* nc_hdr = NULL;
    ray_t** new_cols = (ray_t**)scratch_alloc(&nc_hdr,
                             (size_t)ncols * 2 * sizeof(ray_t*));
    ray_t** src_cols = new_cols ? new_cols + ncols : NULL;   /* borrowed plain sources */
    ray_t* cn_hdr = NULL;
    int64_t* col_names = (int64_t*)scratch_alloc(&cn_hdr,
                             (size_t)ncols * sizeof(int64_t));
    if (!new_cols || !col_names) {
        if (nc_hdr) scratch_free(nc_hdr);
        if (cn_hdr) scratch_free(cn_hdr);
        if (sorted_keys_hdr) scratch_free(sorted_keys_hdr);
        scratch_free(k_hdr);
        ray_release(idx);
        return ray_error("oom", NULL);
    }
    for (int64_t c = 0; c < ncols; c++) { new_cols[c] = NULL; src_cols[c] = NULL; }

    for (int64_t c = 0; c < ncols; c++) {
        ray_t* col = ray_table_col_idx(tbl, c);
        col_names[c] = ray_table_col_name(tbl, c);
        src_cols[c] = col;
        if (col && RAY_IS_ERR(col)) {
            for (int64_t j = 0; j < c; j++)
                if (new_cols[j]) ray_release(new_cols[j]);
            scratch_free(nc_hdr);
            scratch_free(cn_hdr);
            if (sorted_keys_hdr) scratch_free(sorted_keys_hdr);
            scratch_free(k_hdr);
            ray_release(idx);
            return col;
        }
        if (!col) continue;
        ray_t* nc;
        if (col->type == RAY_LIST)
            nc = ray_list_new(nrows);
        else {
            nc = col_vec_new(col, nrows);
            /* raw SYM cell-id gather — adopt the source's dictionary */
            if (nc && !RAY_IS_ERR(nc) && col->type == RAY_SYM)
                ray_sym_vec_adopt_domain(nc, col);
        }
        if (!nc || RAY_IS_ERR(nc)) {
            for (int64_t j = 0; j < c; j++)
                if (new_cols[j]) ray_release(new_cols[j]);
            scratch_free(nc_hdr);
            scratch_free(cn_hdr);
            if (sorted_keys_hdr) scratch_free(sorted_keys_hdr);
            scratch_free(k_hdr);
            ray_release(idx);
            return nc ? nc : ray_error("oom", NULL);
        }
        if (col->type == RAY_LIST) {
            ray_t** src_ptrs = (ray_t**)ray_data(col);
            ray_t** dst_ptrs = (ray_t**)ray_data(nc);
            for (int64_t r = 0; r < nrows; r++) {
                dst_ptrs[r] = src_ptrs[idx_data[r]];
                if (dst_ptrs[r]) ray_retain(dst_ptrs[r]);
            }
        }
        nc->len = nrows;
        new_cols[c] = nc;
    }

    /* Decode sort key column directly from sorted radix keys when
     * available — sequential write, much faster than random-access
     * gather.  Only for single-key sorts where sort_indices_ex
     * produced sorted_keys (non-packed path).  Narrow-int + has_nulls
     * uses a +1-shifted encoding that radix_decode_into doesn't invert,
     * so fall back to gather in that case. */
    int64_t decode_col_idx = -1;
    int8_t k0_type = key_cols[0]->type;
    bool k0_shifted = ray_vec_may_have_nulls(key_cols[0]) &&
                      (k0_type == RAY_BOOL || k0_type == RAY_U8 ||
                       k0_type == RAY_I16);
    if (sorted_keys && n_keys == 1 && !RAY_IS_SYM(k0_type) && !k0_shifted) {
        for (int64_t c = 0; c < ncols; c++) {
            if (col_names[c] == key_ids[0] && new_cols[c]) {
                decode_col_idx = c;
                break;
            }
        }
    }
    if (decode_col_idx >= 0) {
        radix_decode_into(ray_data(new_cols[decode_col_idx]),
                          k0_type, sorted_keys,
                          nrows, descs[0]);
    }

    /* Gather remaining non-LIST, non-decode columns in batches.
     * Single-key sorts use the radix-partitioned gather; multi-key
     * fallback to the multi_gather pool dispatch. */
    uint64_t gskips = ray_pool_skips(gather_pool);
    for (int64_t base = 0; base < ncols; ) {
        char*   g_srcs[MGATHER_MAX_COLS];
        char*   g_dsts[MGATHER_MAX_COLS];
        uint8_t g_esz[MGATHER_MAX_COLS];
        int64_t g_nc = 0;
        for (; base < ncols && g_nc < MGATHER_MAX_COLS; base++) {
            if (!new_cols[base] || base == decode_col_idx) continue;
            ray_t* col = src_cols[base];
            if (col->type == RAY_LIST) continue;
            g_srcs[g_nc] = (char*)ray_data(col);
            g_dsts[g_nc] = (char*)ray_data(new_cols[base]);
            g_esz[g_nc]  = col_esz(col);
            g_nc++;
        }
        if (g_nc == 0) continue;
        if (n_keys == 1)
            partitioned_gather(gather_pool, idx_data, nrows,
                               nrows, g_srcs, g_dsts, g_esz, g_nc);
        else {
            multi_gather_ctx_t mg = { .idx = idx_data, .ncols = g_nc };
            for (int64_t i = 0; i < g_nc; i++) {
                mg.srcs[i] = g_srcs[i];
                mg.dsts[i] = g_dsts[i];
                mg.esz[i]  = g_esz[i];
            }
            if (gather_pool)
                ray_pool_dispatch(gather_pool, multi_gather_fn, &mg, nrows);
            else
                multi_gather_fn(&mg, 0, 0, nrows);
        }
    }

    /* A cancel skips the gather: the columns hold no row, and the key
     * column would be stamped sorted below.  Answer cancel (#2210). */
    if (ray_pool_skipped(gather_pool, gskips)) {
        for (int64_t c = 0; c < ncols; c++)
            if (new_cols[c]) ray_release(new_cols[c]);
        scratch_free(nc_hdr);
        scratch_free(cn_hdr);
        if (sorted_keys_hdr) scratch_free(sorted_keys_hdr);
        scratch_free(k_hdr);
        ray_release(idx);
        return ray_error("cancel", NULL);
    }

    /* Propagate str_pool / null bitmaps from source columns.
     * Null propagation was the reason this function got rewritten in
     * commit 87981c8; do it explicitly here instead of relying on
     * gather_by_idx. */
    for (int64_t c = 0; c < ncols; c++) {
        if (!new_cols[c]) continue;
        ray_t* col = src_cols[c];
        if (!col) continue;
        col_propagate_str_pool(new_cols[c], col);
        bool src_has_nulls = ray_vec_may_have_nulls(col);
        if (src_has_nulls) {
            for (int64_t r = 0; r < nrows; r++)
                if (ray_vec_is_null(col, idx_data[r]))
                    ray_vec_set_null(new_cols[c], r, true);
        }
    }

    /* Stamp the verified `sorted` marker on the PRIMARY key output column:
     * an ascending sort makes it non-descending by construction — exactly
     * the guarantee (.attr.set 'sorted) verifies with an O(n) scan, so the
     * marker still never lies.  Conservatively gated to null-free
     * integer-family keys: float NaN takes radix total order (not plain
     * `<=` order) and SYM sorts in id space, where the marker's comparison
     * semantics are not what downstream consumers (asof presort/index
     * paths) assume. */
    if (!descending &&
        !ray_vec_may_have_nulls(key_cols[0]) &&
        (k0_type == RAY_BOOL || k0_type == RAY_U8  || k0_type == RAY_I16 ||
         k0_type == RAY_I32  || k0_type == RAY_I64 || k0_type == RAY_DATE ||
         k0_type == RAY_TIME || k0_type == RAY_TIMESTAMP)) {
        for (int64_t c = 0; c < ncols; c++) {
            if (col_names[c] == key_ids[0] && new_cols[c] &&
                !ray_vec_may_have_nulls(new_cols[c])) {
                new_cols[c]->attrs |= RAY_ATTR_SORTED;
                break;
            }
        }
    }
    if (!descending && n_keys > 1 && sort_part_key_type(k0_type)) {
        for (int64_t c = 0; c < ncols; c++) {
            if (col_names[c] == key_ids[0] && new_cols[c]) {
                ray_t* stamped = sort_stamp_part_col_owned(
                    new_cols[c], n_keys > 1 ? key_ids[1] : -1);
                if (stamped) new_cols[c] = stamped;
                break;
            }
        }
    }

    /* Assemble result table */
    ray_t* result = ray_table_new(ncols);
    if (!result || RAY_IS_ERR(result)) {
        for (int64_t c = 0; c < ncols; c++)
            if (new_cols[c]) ray_release(new_cols[c]);
        scratch_free(nc_hdr);
        scratch_free(cn_hdr);
        if (sorted_keys_hdr) scratch_free(sorted_keys_hdr);
        scratch_free(k_hdr);
        ray_release(idx);
        return result ? result : ray_error("oom", NULL);
    }
    int64_t stamped_at = -1;
    for (int64_t c = 0; c < ncols; c++) {
        if (!new_cols[c]) continue;
        if (stamped_at < 0 && col_names[c] == key_ids[0]) stamped_at = ray_table_ncols(result);
        result = ray_table_add_col(result, col_names[c], new_cols[c]);
        ray_release(new_cols[c]);
    }
    /* every column is a fresh gather in the new order: the key's note (if
     * stamped above) holds, and so does the table when no other has one */
    if (result && !RAY_IS_ERR(result) && ray_table_order_notes_absent(result, stamped_at))
        ray_table_mark_order_notes(result);

    scratch_free(nc_hdr);
    scratch_free(cn_hdr);
    if (sorted_keys_hdr) scratch_free(sorted_keys_hdr);
    scratch_free(k_hdr);
    ray_release(idx);
    return result;
}

/* (xasc tbl keys) — sort table ascending by key columns */
ray_t* ray_xasc_fn(ray_t* tbl, ray_t* keys) {
    /* A .parquet.scan source is the table it reads (see ray_take_fn). */
    ray_t* scan = ray_parquet_source_table(tbl);
    if (scan) {
        if (RAY_IS_ERR(scan)) return scan;
        ray_t* r = sort_table_by_keys(scan, keys, 0); ray_release(scan); return r;
    }
    return sort_table_by_keys(tbl, keys, 0);
}

/* (xdesc tbl keys) — sort table descending by key columns */
ray_t* ray_xdesc_fn(ray_t* tbl, ray_t* keys) {
    ray_t* scan = ray_parquet_source_table(tbl);   /* as in ray_xasc_fn */
    if (scan) {
        if (RAY_IS_ERR(scan)) return scan;
        ray_t* r = sort_table_by_keys(scan, keys, 1); ray_release(scan); return r;
    }
    return sort_table_by_keys(tbl, keys, 1);
}

/* (xrank n vec) — cross-rank: assign each element to one of n groups
 * based on its sorted position.  Uses the same O(n log n) sort
 * infrastructure as `rank` / `xasc` (radix-or-merge inside
 * ray_sort_indices).  Replaces a per-element ray_vec_get-based
 * insertion sort that was both correctness-broken (the boxed elem
 * came back with type=0 so the comparison degenerated to 0.0 ≤ 0.0
 * → always true → all elements bucketed into group 0) and
 * algorithmically O(n^2). */
ray_t* ray_xrank_fn(ray_t* n_obj, ray_t* vec) {
    /* The count is an integer atom: as_i64 of a float reads its bit pattern, and
     * of a vector, whatever its first bytes hold. */
    if (!n_obj || !ray_is_atom(n_obj) ||
        (n_obj->type != -RAY_I64 && n_obj->type != -RAY_I32 &&
         n_obj->type != -RAY_I16 && n_obj->type != -RAY_U8))
        return ray_error("type", "xrank: first arg must be an integer atom, got %s",
                         n_obj ? ray_type_name(n_obj->type) : "null");
    if (!ray_is_vec(vec)) {
        ray_t* el_ = ray_empty_list_as(vec, RAY_I64);   /* (list): as the empty I64 vector (#1790) */
        if (el_) { ray_t* r_ = ray_xrank_fn(n_obj, el_); ray_release(el_); return r_; }
        return ray_error("type", "xrank: second arg must be a vector, got %s",
                         vec ? ray_type_name(vec->type) : "null");
    }

    int64_t n_groups = as_i64(n_obj);
    int64_t len = ray_len(vec);
    if (n_groups <= 0 || len == 0) return ray_vec_new(RAY_I64, 0);
    /* the group of element i is i * n_groups / len, and i < len */
    if (n_groups > INT64_MAX / len)
        return ray_error("domain", "xrank: %lld groups is too many for a vector of %lld elements",
                         (long long)n_groups, (long long)len);

    uint8_t desc = 0;
    ray_t* idx = ray_sort_indices(&vec, &desc, NULL, 1, len);
    if (!idx || RAY_IS_ERR(idx)) return idx ? idx : ray_error("oom", NULL);

    ray_t* result = ray_vec_new(RAY_I64, len);
    if (!result || RAY_IS_ERR(result)) { ray_release(idx); return result ? result : ray_error("oom", NULL); }
    result->len = len;
    const int64_t* idx_data = (const int64_t*)ray_data(idx);
    int64_t* out = (int64_t*)ray_data(result);
    for (int64_t i = 0; i < len; i++)
        out[idx_data[i]] = i * n_groups / len;
    ray_release(idx);
    return result;
}
