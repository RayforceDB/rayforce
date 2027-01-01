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

#ifndef RAY_OPS_CDFUSE_H
#define RAY_OPS_CDFUSE_H

#include "rayforce.h"

/* Minimum row count for the fused kernel; below it the existing group +
 * count-distinct rewrite is already fast enough and the scatter buffers
 * are not worth their allocation. */
#define CDF_MIN_ROWS 262144

/* Fused grouped count-distinct: for each distinct value of key_col,
 * count the distinct values of val_col over rows [0, nrows) (all rows;
 * selection handling is the caller's job — Task 4 only wires the
 * unfiltered path and declines otherwise).
 * Returns a RAY_TABLE with three I64 columns in this exact order:
 *   k[out_n], u[out_n], _first[out_n]
 * (keys, distinct counts, first source row) in stable first-seen key
 * order, or NULL when the shape is unsupported (caller falls back to the
 * existing rewrite).  key_col/val_col must be flat vectors of
 * numeric/temporal/SYM types, including nulls. Float keys in `k` are
 * canonical bit encodings; callers restore the source logical type. */
ray_t* ray_cd_fused(ray_t* key_col, ray_t* val_col, int64_t nrows);
/* Test hook: ray_cd_fused calls so far whose sample turned on the
 * source-local preaggregation of repeated pairs. */
uint64_t ray_cd_test_preaggregated(void);
/* Test hook: the row sample i (of 1024) reads, for nrows > 1024. */
int64_t ray_cd_test_sample_row(int64_t nrows, int i);

/* The route for a `(count (distinct X))` grouped by K_cols[0..n_K) over
 * the nrows rows of `rows` (a selection's survivors, sampled from
 * `population` rows when that is above nrows; NULL for all rows 0..nrows)
 * on `workers` workers (#756): true for the two-pass rewrite —
 * group by (K, X), then count per K — false for grouping by K and counting
 * distinct X over each group's slice.  Decided from sampled cardinality
 * estimates (agg_group_card_sample): the rewrite where its (K, X) grouping
 * is dense, where the largest group holds more than CD_SCATTER_SKEW
 * workers' shares of the rows (the slice dedup is serial over a group),
 * past a million groups, and between 256 K and a million groups when the
 * (K, X) tuples dedup below three quarters of the rows; the slices
 * otherwise.  A sampled group count the slices would rely on is confirmed
 * by an approximate distinct count over the whole key column (a key the
 * sample reads as singletons may hold far more values than the Chao1
 * says): past a million there, the rewrite.
 * A negative `population`: the rows stand for a `where:` the gate could not
 * sample (query_cd_gate_where_rows declined), so the estimates are the whole
 * table's and do not decide groups of a few rows (cd_few_rows). */
bool ray_cd_two_pass_preferred(ray_t** K_cols, int n_K, ray_t* X_col,
                               const int64_t* rows, int64_t nrows, int64_t population,
                               int64_t workers);

/* Grouped count-distinct in bounded memory (the post-group scatter of a
 * select whose `(count (distinct X))` sits beside a group by K).  One
 * sequential pass over the K and X columns per round: each row's group id
 * comes from K through a table of the n_groups result keys `grp_keys`
 * (rows whose key is not among them are skipped), or from `row_gid` when
 * the caller has the row map already (then `key_col` and `grp_keys` are
 * unused, and the map carries the selection as -1 — or, with `sel` given
 * too, holds one id for each row `sel` keeps, in order: sel->total_pass
 * ids, not nrows).  The (group, value)
 * pairs are hash-partitioned and deduplicated chunk by chunk into
 * partition-local sets; when the sets would outgrow the memory budget (a
 * share of what the anon watermark leaves), the partitions past it are
 * dropped and counted by a further pass over the input instead — up to
 * about CDB_MAX_ROUNDS passes, past which the sets may pass the budget.  No
 * per-row index, no per-group slices.
 *
 * key_col/val_col: flat vectors, parted columns (a missing partition's rows
 * read as nulls, sized by the partition counts of `tbl`) or MAPCOMMON.  Key
 * types: BOOL U8 I16 I32 I64 DATE TIME TIMESTAMP SYM; value types the same
 * and F64.  `sel` is a rowsel over the nrows rows or NULL.  A null value is
 * one distinct value, as on every other count-distinct path.
 *
 * Returns an I64 vector of n_groups counts (group i of grp_keys / row_gid
 * id i), an error (oom, cancel), or NULL when a column is not served (a type
 * it does not read, fewer rows than nrows). */
ray_t* ray_cd_bounded(ray_t* tbl, ray_t* key_col, ray_t* grp_keys,
                      const int64_t* row_gid, int64_t n_groups,
                      ray_t* val_col, ray_t* sel, int64_t nrows);

/* ray_cd_bounded with each row's group id from `gid_fn` (the caller's map
 * from its own key columns to the n_groups result groups): called by the
 * kernel's tasks, concurrently, once per vector of rows, it writes to
 * out[j] the group of row r0 + (idx ? idx[j] : j) for j < n, or -1 when the
 * row is in no group.  No row map is built.  `keys` are the nkeys flat
 * columns the map reads, asked for ahead of the scan as the value column
 * is.  `sel`, `val_col`, `nrows` and the result are ray_cd_bounded's. */
typedef void (*ray_cd_gid_fn)(const void* ctx, int64_t r0, const uint16_t* idx,
                              int64_t n, int64_t* out);
ray_t* ray_cd_bounded_gid(ray_t* tbl, ray_cd_gid_fn gid_fn, const void* gid_ctx,
                          ray_t* const* keys, int nkeys,
                          int64_t n_groups, ray_t* val_col, ray_t* sel, int64_t nrows);

/* For a lone key of more than 50 000 groups, whose rows the caller can map
 * to groups (ray_cd_bounded_gid): whether that beats the row map and its
 * kernel (ray_count_distinct_per_group) when both fit.  The row map is
 * cheaper below CDB_MAP_ROWS kept rows; from there the map wins at
 * CDB_MAP_GROUP_ROWS rows a group and up, and else where the sampled
 * (key, value) pairs dedup to half the rows or fewer (the map's records
 * shrink, the row map's do not; by UserID over the hits rows the sample
 * estimates 28 M pairs over 100 M rows, over 10 rows a group of distinct
 * values all of them) or a column is not in memory as values.  The sample
 * runs from CDB_MAP_ROWS: 5-8 ms, against 32 M rows of 4 M groups whose
 * pairs dedup to a quarter, 419 ms on the row map and 262 on the map. */
bool ray_cd_map_preferred(ray_t* key, ray_t* val, ray_t* sel, int64_t nrows, int64_t n_groups);

/* Whether the per-group slices (n_groups <= 50 000) or the row map and its
 * kernel (more groups) fit in memory beside the flat copies they make of a
 * parted or encoded key and value column (the slots as stored): the memory
 * clause of ray_cd_bounded_preferred. */
bool ray_cd_slices_fit(ray_t* key, ray_t* val, int64_t nrows, int64_t n_groups);

/* The count of distinct values of val_col's first nrows rows, in bounded
 * memory: ray_cd_bounded over one group (every row in it).  An I64 atom, an
 * error, or NULL when the column is not served. */
ray_t* ray_cd_bounded_all(ray_t* val_col, int64_t nrows);
/* Selections of few rows the bounded kernel counted by gathering their
 * pairs ((.sys.mem)'s cd-small-runs). */
int64_t ray_cd_small_runs(void);

/* Whether ray_cd_bounded serves `col` as a key (is_val false) or a value:
 * a flat, parted or MAPCOMMON column, or a single-file encoded one (a
 * RAY_ENCCOL slot, read by range, never decoded whole) from its metadata. */
bool ray_cd_bounded_col_ok(ray_t* col, bool is_val);

/* Whether the scatter of a count-distinct of `val` over nrows rows of `tbl`
 * (those `sel` keeps, when given) into n_groups groups of `key` takes
 * ray_cd_bounded rather than the per-group slices (or the global hash past
 * 50 K groups): when the slices' row buffers and the flat copies of parted
 * columns would not fit half of the room under the anon watermark; else,
 * from CDB_MIN_ROWS rows up to 50 K groups, for a column not resident, and
 * from 64 M rows for a dominant group or pairs that dedup to a quarter of
 * the rows (sampled; over one partition of a parted pair).  key/val NULL (a
 * composite key, a row map built anyway): memory alone. */
#define CDB_MIN_ROWS 65536
bool ray_cd_bounded_preferred(ray_t* tbl, ray_t* key, ray_t* val, ray_t* sel,
                              int64_t nrows, int64_t n_groups);

/* Grouped count distinct of nv value columns (1 to 4) over the rows of
 * `tbl` grouped by nk key columns (1 or 2) whose groups are the n_groups
 * rows of grp_keys (the result's key vectors, of the key columns' base
 * types): the rows partitioned by their key's hash, so each partition's
 * groups map through a table of their own (cdfuse.c).  The key and value
 * columns are any the bounded kernel reads (ray_cd_bounded_col_ok), an
 * encoded one by range; `sel` (NULL: every row) the rows counted; rows and
 * groups (under INT32_MAX) at least one.  1 with out[0, nv) the counts (I64,
 * n_groups each); 0 when not served — a type it does not read, no parallel
 * pool, or one key dominating the rows — with nothing set (the caller's
 * routes); -1 with *err (a cancel, memory, a read). */
int ray_cd_keyed(ray_t* tbl, ray_t* const* key_cols, ray_t* const* grp_keys, int nk,
                 int64_t n_groups, ray_t* const* val_cols, int nv, ray_t* sel, int64_t nrows,
                 ray_t** out, ray_t** err);

/* Resumable grouped count-distinct (the bounded kernel's sets kept across
 * calls): for rows that arrive a piece at a time.  open: for values of
 * val_type (one of the kernel's key types: BOOL U8 I16 I32 I64 DATE TIME
 * TIMESTAMP SYM), its record buffers sized within a quarter of `budget`
 * bytes; NULL when memory ran out.  push: the piece's rows, row i in group
 * row_gid[i] (of n_groups so far, at least one; a negative id skips the
 * row), values val_col (a flat vector of the open's type family; the same
 * value must read as the same cell in every piece); NULL or an owned error.
 * finish: an I64 vector of the distinct values of each of n_groups (> 0)
 * groups, or an error.  bytes: what the sets hold now.  set_room: the
 * bytes the sets may hold from the next push on (none set: no bound);
 * past them a push writes partitions of the sets to a spill file, and
 * finish reads them back a batch within the room at a time (an "io" error
 * when no file can be made or written).  close frees all and closes the
 * file, which is unlinked from the start.  test_spill_bytes: the bytes
 * every stream so far wrote to its spill file; test_counts: at finishes
 * that read back, the partitions written [0] and the partitions with pairs
 * never written [1], and the read-backs a cancel stopped [2]. */
typedef struct ray_cd_stream_s ray_cd_stream_t;
ray_cd_stream_t* ray_cd_stream_open(int8_t val_type, int64_t budget);
ray_t*  ray_cd_stream_push(ray_cd_stream_t* s, const int64_t* row_gid, int64_t n_groups, ray_t* val_col);
ray_t*  ray_cd_stream_finish(ray_cd_stream_t* s, int64_t n_groups);
int64_t ray_cd_stream_bytes(const ray_cd_stream_t* s);
void    ray_cd_stream_set_room(ray_cd_stream_t* s, int64_t bytes);
int64_t ray_cd_stream_test_spill_bytes(void);
void    ray_cd_stream_test_counts(int64_t out[3]);
void    ray_cd_stream_close(ray_cd_stream_t* s);

#endif /* RAY_OPS_CDFUSE_H */
