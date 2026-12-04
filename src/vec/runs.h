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
 * Runs — a vector of runs of equal rows (RAY_VENC_RUNS): a sorted or
 * clustered low-distinct column (a table sorted by symbol, a flag that
 * changes rarely) as one value per run.
 *
 * Header: the logical type (U8, I16, I32, I64, DATE, TIME, TIMESTAMP, F32,
 * F64, SYM); enc_a (opA) = the number of runs (bits 0-47) and flags
 * (RAY_RUNS_ASC: the runs' values strictly ascend in the type's order, a
 * null first, a SYM by its string: every value is one run and the vector is
 * sorted); opB = the exact sum of the non-null rows of an integer vector,
 * 0 when none is recorded (vec/esum.h); stat_lo / stat_hi (integers) or
 * stat_flo / stat_fhi (floats) bound the non-null values exactly (0 when
 * there is none, a SYM's are 0).  RAY_ATTR_HAS_NULLS is exact.  ctx: a
 * SYM's domain (its values are cells of it: a loaded column's symfile
 * positions or the runtime table's ids).
 *
 * Payload (owned): nr int64 run ends (exclusive, strictly ascending, the
 * last = len), then the nr values as the type's elements (a SYM's 8-byte
 * cells), padded to 8 bytes.  Row i is the value of the first run whose end
 * exceeds i: a binary search over the ends, so any row, slice or window is
 * cheap; a sequential reader walks the runs.
 *
 * Runs is immutable.  Readers generate the rows they read (ray_runs_fill;
 * vec/fill.h dispatches it with the other fill encodings).  In place:
 * reductions (count, first, last, min, max, sum, avg per run), comparisons
 * and other boolean element-wise ops (the plain kernel once per run value,
 * Bits out as whole runs), group (one group per value, positions as
 * ranges), distinct, sorts of an ascending vector (a no-op), slices and
 * ascending gathers (Runs out).  Anything else calls ray_data and gets a
 * plain decode pinned in the sidecar (the shared ray_side_pin); a write
 * (ray_cow) yields a plain copy.
 */

#ifndef RAY_RUNS_H
#define RAY_RUNS_H

#include <rayforce.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RAY_RUNS_ASC     ((int64_t)1 << 48)
#define RAY_RUNS_NMASK   (((int64_t)1 << 48) - 1)

static inline int64_t ray_runs_n(const ray_t* v) { return v->enc_a & RAY_RUNS_NMASK; }
static inline bool    ray_runs_asc(const ray_t* v) { return (v->enc_a & RAY_RUNS_ASC) != 0; }
static inline uint8_t ray_runs_esz(int8_t t) { return t == RAY_SYM ? 8 : ray_type_sizes[(uint8_t)t]; }
static inline const int64_t* ray_runs_ends(const ray_t* v) { return (const int64_t*)(const void*)v->data; }
static inline const uint8_t* ray_runs_vals(const ray_t* v) { return v->data + (size_t)ray_runs_n(v) * 8; }
/* Payload bytes of nr runs of `type`. */
static inline size_t ray_runs_bytes(int8_t type, int64_t nr) {
    return (size_t)nr * 8 + (((size_t)nr * ray_runs_esz(type) + 7) & ~(size_t)7);
}
/* The run holding row i (in range). */
static inline int64_t ray_runs_find(const ray_t* v, int64_t i) {
    const int64_t* e = ray_runs_ends(v);
    int64_t lo = 0, hi = ray_runs_n(v) - 1;
    while (lo < hi) { int64_t mid = (lo + hi) >> 1; if (e[mid] > i) hi = mid; else lo = mid + 1; }
    return lo;
}
/* Run k's first row. */
static inline int64_t ray_runs_start(const ray_t* v, int64_t k) { return k ? ray_runs_ends(v)[k - 1] : 0; }

/* Types Runs can hold. */
bool    ray_runs_type_ok(int8_t type);
/* An nr-run Runs vector of `type` and n rows, ends and values not written,
 * no stats, no flags. */
ray_t*  ray_runs_new(int8_t type, int64_t nr, int64_t n);
/* Seal a written Runs vector: stats, the null hint, the order flag, the
 * sum stat (an integer type), from its runs alone. */
void    ray_runs_seal(ray_t* v);
/* n rows of `type` at `rows` (element bytes; a SYM's 8-byte cells of
 * `dom`, NULL for the runtime table) as Runs when they make at most
 * max_runs runs; NULL otherwise (an owned error on oom). */
ray_t*  ray_runs_build(int8_t type, const void* rows, int64_t n, int64_t max_runs,
                       struct ray_sym_domain_s* dom);
/* A plain vector (any SYM width) or a byte-code Dict as Runs when its rows
 * make at most max_runs runs (counted with an early stop); NULL otherwise
 * (an owned error on oom).  A sort's leading key column takes this.
 * asc_hint: 1 the rows are an ascending sort's output (the order flag set
 * without comparing values), -1 find it. */
ray_t*  ray_runs_of(ray_t* v, int64_t max_runs, int asc_hint);
/* x (any vector) as Runs (.sys.encode); NULL when its type holds none. */
ray_t*  ray_runs_encode(ray_t* x);
/* Number of runs of n rows of `type` at `rows`, counting stops past max. */
int64_t ray_runs_count(int8_t type, const void* rows, int64_t n, int64_t max);

/* ---- Rows ---- */
void    ray_runs_fill(ray_t* v, int64_t start, int64_t n, void* out);
ray_t*  ray_runs_atom(ray_t* v, int64_t i);
bool    ray_runs_is_null(ray_t* v, int64_t i);
ray_t*  ray_runs_decode(ray_t* v);
/* Rows idx[0..n): Runs when idx ascends, else plain. */
ray_t*  ray_runs_gather(ray_t* v, const int64_t* idx, int64_t n);
/* Rows idx[0..n) in any order, a negative position a null row: a Dict over
 * the run values (codes found through a cursor over the runs), or plain. */
ray_t*  ray_runs_gather_any(ray_t* v, const int64_t* idx, int64_t n);
/* Rows at the positions pos (an I64 vector of any encoding, none null):
 * read a chunk at a time, Runs while they ascend. */
ray_t*  ray_runs_gather_pos(ray_t* v, ray_t* pos);
/* Rows [off, off + len), Runs. */
ray_t*  ray_runs_slice(ray_t* v, int64_t off, int64_t len);
/* v's rows as a Dict over its distinct run values (sorted; a SYM's by
 * string, cells of v's domain), 1 or 2-byte codes, one sequential pass: the
 * transient a Dict kernel reads instead of the rows; NULL when the type
 * holds no Dict or the values need wider codes. */
ray_t*  ray_runs_dict(ray_t* v);
/* A SYM Runs' row as a cell of its domain. */
int64_t ray_runs_sym_cell(ray_t* v, int64_t i);
/* The values as a plain vector of nr rows (a SYM's adopting the domain). */
ray_t*  ray_runs_values(ray_t* v);

void*   ray_runs_data(ray_t* v);
ray_t*  ray_runs_pin(ray_t* v);
ray_t*  ray_runs_cow(ray_t* v);
void    ray_runs_check_pin(ray_t* v);

/* ---- In place ---- */
/* sum / min / max / avg / first / last (OP_*) as the plain reductions
 * answer them; NULL when it does not apply. */
ray_t*  ray_runs_reduce(uint16_t op, ray_t* v);
/* A boolean element-wise op of v alone (or with an atom): `apply` gives
 * the answers for a plain vector (the run values); Bits (or bytes when
 * !bits) built from whole runs.  NULL when it does not apply. */
typedef ray_t* (*ray_runs_apply_fn)(void* ctx, ray_t* plain);
ray_t*  ray_runs_map_bool(ray_t* v, ray_runs_apply_fn apply, void* ctx, bool bits);
/* An element-wise op of v alone (or with an atom) whose answers keep
 * rows equal within a run: Runs over apply's answers per run; NULL when
 * the answer is not a type Runs holds. */
ray_t*  ray_runs_map(ray_t* v, ray_runs_apply_fn apply, void* ctx);
/* The distinct rows as the plain kernel orders them (numbers ascending, a
 * null first; SYM first occurrence), plain; NULL for a float with a null. */
ray_t*  ray_runs_distinct(ray_t* v);
/* (group v): keys as the plain kernel orders them (first occurrence),
 * each group's rows ascending as I64 vectors; NULL when not applicable. */
ray_t*  ray_runs_group(ray_t* v);
/* For an ascending v (ray_runs_asc): the stable sort permutation (desc:
 * of the descending order) as positions; NULL otherwise. */
ray_t*  ray_runs_sort_idx(ray_t* v, bool desc);

#endif /* RAY_RUNS_H */
