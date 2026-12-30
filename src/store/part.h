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

#ifndef RAY_PART_H
#define RAY_PART_H

#include <rayforce.h>
#include "store/splay.h"   /* ray_index_opt_t */

/* Partitioned table */
ray_t*    ray_read_parted(const char* db_root, const char* table_name);

/* Release this thread's cached partitions.  GC and symbol-domain opens
 * prune those whose columns have no external references; heap abandon/destroy
 * and runtime shutdown clear everything before the owning heap or symbol
 * table goes away. */
void      ray_parted_cache_clear(void);
void      ray_parted_cache_prune(void);
/* Set the cap on each thread's cached partitions (0: none; negative: the
 * default or RAY_PART_CACHE_MAX again, read at the next mount).  It applies
 * from the next mount that loads a partition.  The environment is read once
 * on first use, so this exists to let a test drive the cap without re-exec.
 * Returns the cap it replaced. */
int64_t   ray_parted_cache_set_max(int64_t max);

#ifdef DEBUG
/* Test hook, debug and test builds only: fn(path, ctx) runs on this thread
 * after a partition's table is loaded and before the cache decides whether
 * to keep it, so a test can change the partition on disk meanwhile.  NULL
 * removes it. */
void      ray_parted_test_after_load(void (*fn)(const char* path, void* ctx), void* ctx);
#endif

/* Enumerate the table names under a parted db root — the splayed-table
 * subdirectories (those with a `.d` schema) of the first partition.
 * Returns a sorted RAY_SYM vector of names suitable for ray_read_parted,
 * or an error object (e.g. `io` when no partitions exist). */
ray_t*    ray_parted_tables(const char* db_root);

/* Fill missing tables across a parted db: for every table present in any
 * partition, write an empty copy — schema taken from the most recent
 * partition that has it — into every partition that lacks it.  Returns a
 * sorted RAY_SYM vector of the partition names that were filled (empty when
 * nothing needed fixing), or an error. */
ray_t*    ray_parted_fill(const char* db_root);

/* Append `rows` (a table of the parted table's physical columns, the
 * virtual key left out) to partition `key` of `table_name` under `db_root`
 * (#2797): the key equals the last partition's (it grows) or is strictly
 * later (a new partition, staged in a dot directory and renamed in, with an
 * empty copy of the last partition's other tables); an earlier one is a
 * domain error.  A root without the table gets it, an empty copy in every
 * earlier partition.  Checked before anything is written, under the root's
 * `.parted.lock`; rows without rows write nothing.  NULL on success, else an
 * owned error; one raised after the rows were published says so. */
ray_t*    ray_parted_append(const char* db_root, const char* table_name, ray_t* key,
                            ray_t* rows, ray_index_opt_t index, bool durable);
/* test hook: on, an append that finds its root missing creates a foreign
 * entry in it just before taking the lock (another writer's commit) */
void      ray_parted_test_race_root(bool on);
/* test hook: the number the next staging directory of an append takes
 * (<root>/.parted-append-<pid>-<n>), so a test can name its length */
unsigned long ray_parted_test_stage_seq(void);
/* test hook: on, the listing of the last partition an append copies fails
 * part way, as a readdir error does */
void      ray_parted_test_fail_list(bool on);
/* test hook: faults an append meets, a mask; 0 disarms.  ROOT_LIST: the
 * append's listing of the root's partitions fails part way (readers' own
 * listings are untouched).  DROP_SCAN: the scan that decides whether a failed
 * first append's root is empty fails part way.  STAGE_SYNC: the sync of a
 * staged new partition fails, before its rename publishes it.  SYM_STAT: the
 * stat of the root's .sym fails with EIO.  FOLD_CASE: the append looks a
 * table up lower-cased, as a case-insensitive filesystem finds it (its
 * listings stay exact). */
#define RAY_PA_FAULT_ROOT_LIST  1u
#define RAY_PA_FAULT_DROP_SCAN  2u
#define RAY_PA_FAULT_STAGE_SYNC 4u
#define RAY_PA_FAULT_SYM_STAT   8u
#define RAY_PA_FAULT_FOLD_CASE  16u
/* NAME_LONG: the append's stat of a table's path in a partition fails with
 * ENAMETOOLONG, as macOS fails one whose path, its links resolved (/tmp is
 * /private/tmp), passes the 1024-byte limit although its text fits */
#define RAY_PA_FAULT_NAME_LONG  32u
void      ray_parted_test_fault(unsigned mask);
/* test hook: the next `replacements` lock attempts of an append find the
 * root's lock file removed (the root too, when empty) just after taking it,
 * as a failed first append's cleanup does; wait_ns > 0 bounds the retries in
 * place of the 60 s default, 0 restores it.  lock_attempts: the attempts the
 * last append's lock made. */
void      ray_parted_test_lock_churn(int64_t replacements, int64_t wait_ns);
int64_t   ray_parted_test_lock_attempts(void);

/* `rows` cells of `type`'s null on the heap: the sentinel ray_vec_set_null
 * writes, HAS_NULLS set; the non-nullable BOOL / U8 read 0; STR cells are
 * the empty string, GUID cells zero; SYM cells are id 0, the empty symbol,
 * at width W8 (id 0 fits it, and it is the width a ragged partition's
 * stand-in is encoded at, so its decode is this vector), resolved over
 * `dom` when given; LIST cells are the null object.  An owned vector, or an
 * error (`oom`; `nyi` for a type without a null fill). */
struct ray_sym_domain_s;
ray_t*    ray_null_fill(int8_t type, int64_t rows, struct ray_sym_domain_s* dom);

#endif /* RAY_PART_H */
