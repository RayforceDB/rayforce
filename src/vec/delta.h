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

/*
 * Delta — an integer vector whose neighbouring rows lie close together (a
 * sorted or nearly sorted time column, a sequence number) stored as a frame
 * of reference per block of RAY_DELTA_BLOCK rows (RAY_VENC_DELTA).
 *
 * Header: the logical type (I32, I64, DATE, TIME, TIMESTAMP); enc_a (opA) =
 * flags (RAY_DELTA_ASC, RAY_DELTA_EMPTY, RAY_DELTA_WIN, RAY_DELTA_HSUM: the
 * tail pad holds the exact sum of the non-null rows) and, for a window,
 * the rows skipped in its first block (bits 8-14); enc_b (opB) = the lane
 * bytes (the payload past the directory, without its tail pad), for a
 * window the parent block it starts at; stat_lo / stat_hi = the exact min /
 * max of the non-null rows (0 / 0 when there is none, RAY_DELTA_EMPTY);
 * RAY_ATTR_HAS_NULLS when a null row may exist (exact for a built Delta).
 *
 * Payload (owned): the block directory, then the lanes, then 8 pad bytes.
 *   directory  one ray_delta_blk_t per block: base (the block's least
 *              non-null row; 0 for an all-null block) and meta: lane width
 *              w in bytes (0..8) in bits 0-3, flags in bits 4-7 (the block
 *              holds a null; its rows ascend; its first row is >= the
 *              previous block's last), the byte offset of its lanes in
 *              bits 8-47, the block's step in bits 48-63 (0 = 1: the
 *              GCD of its rows' offsets from base, e.g. round lots of 100,
 *              capped to 16 bits)
 *   lanes      the block's rows as w-byte little-endian unsigned lanes:
 *              row = base + lane * step; the all-ones lane is null (w is the
 *              least width whose all-ones lane exceeds the block's span over
 *              its step); a block
 *              of one value and no null has w = 0 and no lanes
 * Row i is one directory load and one lane load: block i / RAY_DELTA_BLOCK,
 * lane i % RAY_DELTA_BLOCK at base offset + lane * w, read as an unaligned
 * 8-byte word masked to w bytes (the tail pad keeps that read inside the
 * payload).  No running sum: any row, any window and any block are read
 * directly, and every block is its own unit for kernels (its bounds are
 * [base, base + all-ones lane - 1], exact at the bottom).
 *
 * A window (a slice, RAY_DELTA_WIN) has no payload: ctx holds its parent (a
 * Delta that is not a window, one reference), enc_b the parent block it
 * starts at and enc_a's skip the rows before it in that block.  Its rows
 * are the parent's, read through the same directory, so a slice is a header
 * (its stats and order found from the block flags, lanes read only in its
 * two edge blocks when they do not settle it).  A window keeps its whole
 * parent alive, as a View does.
 *
 * Order: RAY_DELTA_ASC when every row is >= the one before it, a null
 * counting as the least value (the order `asc` gives, nulls first); the
 * flag is exact (its absence means some row descends).  The producer that
 * writes the rows proves it in the same pass (a sort's output, the column
 * writer's scan); it is never guessed.  With it a block's first non-null
 * row is its base and its last row its max: binary search over the blocks
 * then the lanes answers range tests, bin, find and asof without reading
 * the column, and a table sort keyed on it is a no-op.  RAY_ATTR_SORTED
 * stays the verified marker its producers stamp (a sort's key column, a
 * window or an order-keeping map of a sorted vector), as on plain
 * vectors; the column writer persists it, never adds it.
 *
 * Delta is immutable.  Readers generate the rows they read (ray_delta_fill:
 * a morsel, a scan's range, one element; vec/fill.h dispatches it with the
 * other fill encodings); the reductions, comparisons and searches below
 * read the blocks in place; anything else calls ray_data and gets a plain
 * decode made once and pinned in the sidecar (the shared ray_side_pin).  A
 * write (ray_cow) yields a plain copy.
 */

#ifndef RAY_DELTA_H
#define RAY_DELTA_H

#include <rayforce.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define RAY_DELTA_SHIFT 7
#define RAY_DELTA_BLOCK (1 << RAY_DELTA_SHIFT)
#define RAY_DELTA_ASC   1        /* enc_a: rows non-descending, nulls first (exact) */
#define RAY_DELTA_EMPTY 2        /* enc_a: no non-null row */
#define RAY_DELTA_WIN   4        /* enc_a: a window over ctx's blocks */
#define RAY_DELTA_HSUM  8        /* enc_a: the tail pad holds the exact sum (vec/esum.h) */
/* meta flags */
#define RAY_DELTA_BNULL 0x10u    /* the block holds a null */
#define RAY_DELTA_BASC  0x20u    /* the block's rows ascend */
#define RAY_DELTA_BLINK 0x40u    /* its first row >= the previous block's last */

typedef struct { int64_t base; uint64_t meta; } ray_delta_blk_t;

static inline int64_t ray_delta_nblocks(int64_t len) { return (len + RAY_DELTA_BLOCK - 1) >> RAY_DELTA_SHIFT; }
static inline bool ray_delta_is_win(const ray_t* v) { return (v->enc_a & RAY_DELTA_WIN) != 0; }
/* The Delta whose payload holds v's blocks (v itself, a window's parent). */
static inline const ray_t* ray_delta_store(const ray_t* v) {
    return ray_delta_is_win(v) ? (const ray_t*)v->ctx : v;
}
/* Rows of the first block before row 0 (a window's). */
static inline int64_t ray_delta_skip(const ray_t* v) { return (v->enc_a >> 8) & (RAY_DELTA_BLOCK - 1); }
/* v's first block (block 0 holds rows [-skip, RAY_DELTA_BLOCK - skip)). */
static inline const ray_delta_blk_t* ray_delta_dir(const ray_t* v) {
    const ray_t* s = ray_delta_store(v);
    return (const ray_delta_blk_t*)(const void*)s->data + (ray_delta_is_win(v) ? v->enc_b : 0);
}
static inline const uint8_t* ray_delta_lanes(const ray_t* v) {
    const ray_t* s = ray_delta_store(v);
    return s->data + (size_t)ray_delta_nblocks(s->len) * sizeof(ray_delta_blk_t);
}
/* Payload bytes of an n-row Delta with `lane_bytes` of lanes. */
static inline size_t ray_delta_payload_bytes(int64_t n, uint64_t lane_bytes) {
    return (size_t)ray_delta_nblocks(n) * sizeof(ray_delta_blk_t) + (size_t)lane_bytes + 8;
}
/* Bytes v's own block holds past its header (none for a window). */
static inline size_t ray_delta_size(const ray_t* v) {
    return ray_delta_is_win(v) ? 0 : ray_delta_payload_bytes(v->len, (uint64_t)v->enc_b);
}
static inline bool ray_delta_asc(const ray_t* v) { return (v->enc_a & RAY_DELTA_ASC) != 0; }
static inline uint8_t ray_delta_bw(uint64_t meta) { return (uint8_t)(meta & 15u); }
static inline bool ray_delta_bnull(uint64_t meta) { return (meta & RAY_DELTA_BNULL) != 0; }
static inline uint64_t ray_delta_boff(uint64_t meta) { return (meta >> 8) & ((((uint64_t)1) << 40) - 1); }
/* The block's common step (meta bits 48-63, 0 = 1): row = base + lane * step. */
#define RAY_DELTA_STEP_SHIFT 48
#define RAY_DELTA_UNLIKELY(x) __builtin_expect(!!(x), 0)
static inline uint64_t ray_delta_bstep(uint64_t meta) {
    uint64_t s = meta >> RAY_DELTA_STEP_SHIFT;
    return s + (s == 0);
}
static inline uint64_t ray_delta_mask(uint8_t w) {
    return w >= 8 ? ~(uint64_t)0 : (((uint64_t)1 << (8u * w)) - 1u);
}
/* Lane j of a block whose lanes start at p, width w (> 0). */
static inline uint64_t ray_delta_lane_at(const uint8_t* p, uint8_t w, int64_t j) {
    uint64_t x;
    memcpy(&x, p + (size_t)j * w, 8);
    return x & ray_delta_mask(w);
}
/* Lane masks by width (ray_delta_mask as a table). */
extern const uint64_t ray_delta_mask_tab[9];
/* Row r of a Delta's blocks (r counted from the first block's row 0;
 * dir / lanes as ray_delta_dir / ray_delta_lanes give them), a null as
 * INT64_MIN, without a branch on the width: a one-value block masks its
 * lane load to nothing (the tail pad keeps the load inside the payload). */
static inline int64_t ray_delta_row(const ray_delta_blk_t* dir, const uint8_t* lanes, int64_t r) {
    const ray_delta_blk_t* b = &dir[r >> RAY_DELTA_SHIFT];
    uint64_t m = b->meta, w = m & 15u, mk = ray_delta_mask_tab[w], x;
    memcpy(&x, lanes + ray_delta_boff(m) + (size_t)(r & (RAY_DELTA_BLOCK - 1)) * w, 8);
    x &= mk;
    if (RAY_DELTA_UNLIKELY(m >> RAY_DELTA_STEP_SHIFT))   /* a stepped block */
        return (x == mk && w) ? INT64_MIN : (int64_t)((uint64_t)b->base + x * (m >> RAY_DELTA_STEP_SHIFT));
    return (x == mk && w) ? INT64_MIN : (int64_t)((uint64_t)b->base + x);
}
/* Row i (in range) as int64, a null row as INT64_MIN. */
static inline int64_t ray_delta_get(const ray_t* v, int64_t i) {
    i += ray_delta_skip(v);
    const ray_delta_blk_t* b = &ray_delta_dir(v)[i >> RAY_DELTA_SHIFT];
    uint8_t w = ray_delta_bw(b->meta);
    if (!w) return b->base;
    uint64_t l = ray_delta_lane_at(ray_delta_lanes(v) + ray_delta_boff(b->meta), w, i & (RAY_DELTA_BLOCK - 1));
    if (l == ray_delta_mask(w)) return INT64_MIN;
    if (RAY_DELTA_UNLIKELY(b->meta >> RAY_DELTA_STEP_SHIFT)) l *= b->meta >> RAY_DELTA_STEP_SHIFT;   /* a stepped block */
    return (int64_t)((uint64_t)b->base + l);
}
/* Whether row i (in range) is null. */
static inline bool ray_delta_is_null(const ray_t* v, int64_t i) { return ray_delta_get(v, i) == INT64_MIN; }
/* Row i (in range, not null) as int64. */
static inline int64_t ray_delta_at(const ray_t* v, int64_t i) { return ray_delta_get(v, i); }

/* Types Delta can hold. */
bool    ray_delta_type_ok(int8_t type);

/* Policy: a producer hands out a Delta only for at least RAY_DELTA_MIN_ROWS
 * rows and when its payload is at most ray_delta_want_bytes (three quarters
 * of the plain rows): a Delta row costs a directory and a masked lane load,
 * so it must buy real memory. */
#define RAY_DELTA_MIN_ROWS 4096
static inline size_t ray_delta_want_bytes(int8_t type, int64_t n) {
    return (size_t)n * ray_type_sizes[(uint8_t)type] / 4 * 3;
}

/* ---- Producers ----
 * A producer hands the rows over a block at a time: `rows` writes rows
 * [start, start + m) (m <= RAY_DELTA_BLOCK, start a multiple of it) as
 * int64 into out, a null row as INT64_MIN.  It is called twice per block
 * (the widths first, then the lanes), possibly from several workers at
 * once for distinct blocks; it must be cheap and repeatable (a sorted key
 * buffer, a plain column). */
typedef void (*ray_delta_rows_fn)(void* ctx, int64_t start, int64_t m, int64_t* out);
/* n rows of `type` from `rows` as Delta, or NULL (no error) when the Delta
 * payload would exceed max_bytes (decided before anything is allocated).
 * An owned error on oom. */
/* (No block steps: a kernel's transient output; ray_delta_from_plain and
 * .sys.encode look for them.) */
ray_t*  ray_delta_build(int8_t type, int64_t n, ray_delta_rows_fn rows, void* ctx, size_t max_bytes);
/* The same for a plain resident vector's payload `data` (element bytes of
 * `type`). */
ray_t*  ray_delta_from_plain(int8_t type, const void* data, int64_t n, size_t max_bytes);
/* Payload bytes the Delta of n rows of `type` at `data` would take (one
 * read pass; no allocation), and whether those rows ascend. */
size_t  ray_delta_measure(int8_t type, const void* data, int64_t n, bool* asc);
/* x (a vector of any encoding) as Delta (.sys.encode); NULL when its type
 * holds none. */
ray_t*  ray_delta_encode(ray_t* x);

/* ---- Rows ---- */
/* Rows [start, start + n) of v (in range) as element bytes into out (a null
 * row as the type's sentinel). */
void    ray_delta_fill(ray_t* v, int64_t start, int64_t n, void* out);
/* Row i of v (in range) as an atom (a typed null for a null row). */
ray_t*  ray_delta_atom(ray_t* v, int64_t i);
/* A fresh plain vector with v's rows (not pinned, not counted). */
ray_t*  ray_delta_decode(ray_t* v);
/* Rows idx[0..n) of v (each in range) as a plain vector. */
ray_t*  ray_delta_gather(ray_t* v, const int64_t* idx, int64_t n);
/* Rows idx[0..n) of src (a Delta, or a plain resident vector of a Delta
 * type; each in range) as a Delta built straight from the gather, each
 * row read once (runs of blocks buffered, their lanes kept until the
 * fold places them); the rows plain when the Delta would not save a
 * quarter of them; NULL when the result is short (the caller gathers
 * plain). */
ray_t*  ray_delta_gather_enc(ray_t* src, const int64_t* idx, int64_t n);
/* Rows [off, off + len) (range checked by the caller) as a window over
 * v's blocks (no rows copied). */
ray_t*  ray_delta_slice(ray_t* v, int64_t off, int64_t len);
/* v's rows as a Delta that owns its blocks (a window rebuilt; v itself,
 * retained, otherwise). */
ray_t*  ray_delta_compact(ray_t* v);
/* v's rows last to first, as Delta (built a block at a time). */
ray_t*  ray_delta_reverse(ray_t* v);

/* ray_data's arm (decoded and pinned on first use, counted), the pinned
 * decode itself, ray_cow's arm and the debug check, as for Packed. */
void*   ray_delta_data(ray_t* v);
ray_t*  ray_delta_pin(ray_t* v);
ray_t*  ray_delta_cow(ray_t* v);
void    ray_delta_check_pin(ray_t* v);

/* ---- In place ---- */
/* sum / min / max / avg / first / last (OP_SUM .. OP_LAST as for Packed)
 * from the stats and the blocks; NULL when it does not apply. */
ray_t*  ray_delta_reduce(uint16_t op, ray_t* v);
/* The first (last) row, or with skip_nulls the first (last) non-null one
 * (a typed null when none), as an atom; v non-empty. */
ray_t*  ray_delta_first_last(ray_t* v, bool last, bool skip_nulls);
/* For an ascending v: the first row whose value is >= x (strict: > x),
 * nulls (the least value) counted below every x; v->len when none.  A
 * binary search over the block bases, then over one block's lanes. */
int64_t ray_delta_search(ray_t* v, int64_t x, bool strict);
/* Rows lo <= x <= hi (i128 bounds over the non-null values) as Bits,
 * negated when `neg`; a null row answers `nullres`.  Whole blocks are
 * decided from their bounds; an ascending v is two searches.  An owned
 * error on oom. */
ray_t*  ray_delta_range_test(ray_t* v, __int128 lo, __int128 hi, bool neg, bool nullres);
/* v op atom (OP_EQ .. OP_GE; the atom on the right unless `flip`) as Bits,
 * the plain kernels' answer; NULL when the atom does not compare as an
 * integer of v's family. */
ray_t*  ray_delta_cmp(ray_t* v, uint16_t op, ray_t* atom, bool flip);
/* (within v [lo hi]) as Bits; NULL when the bounds are not integer atoms. */
ray_t*  ray_delta_within(ray_t* v, ray_t* lo, ray_t* hi);
/* v + c as Delta of out_type (same element width): the payload copied,
 * the bases moved; NULL when a row would leave the type. */
ray_t*  ray_delta_shift(ray_t* v, int64_t c, int8_t out_type);
/* A binary element-wise op on a Delta operand and an atom:
 *   comparisons (OP_EQ .. OP_GE) as ray_delta_cmp (Bits);
 *   + / - by an integer constant: the bases move (ray_delta_shift);
 *   div / xbar by a positive integer constant: a Delta of the answers built
 *   a block at a time (the map is monotone: an ascending v stays so).
 * `kind` names div / xbar (RAY_DELTA_OP_*); `apply` runs the element-wise
 * op on a plain sample (the result type and the values the encoding must
 * give).  NULL when nothing applies (the caller's kernels). */
enum { RAY_DELTA_OP_NONE = 0, RAY_DELTA_OP_DIV, RAY_DELTA_OP_XBAR };
typedef ray_t* (*ray_delta_apply2_fn)(void* ctx, ray_t* left, ray_t* right);
ray_t*  ray_delta_binop(uint16_t opcode, int kind, ray_delta_apply2_fn apply, void* ctx,
                        ray_t* left, ray_t* right);

#endif /* RAY_DELTA_H */
