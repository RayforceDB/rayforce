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

#ifndef RAY_OPS_STREAM_SINK_H
#define RAY_OPS_STREAM_SINK_H

#include "rayforce.h"

/* A group-by sink that takes its input a table at a time (a select over a
 * select, streamed chunk by chunk: query.c, select_stream_group).  It keeps
 * the key -> group map and each aggregate's per-group state across pushes:
 * count, sum, min, max and avg through the streaming accumulators
 * (agg_vtable_t), count distinct through the resumable bounded kernel
 * (ray_cd_stream_*).  Groups are numbered in the order their first row
 * arrives.  The pushed tables' columns must keep their types from push to
 * push; a SYM key its vocabulary.  A count distinct of SYM reads the ids
 * of another push's vocabulary as those of the same strings in the first
 * push's, strings it lacks numbered by the sink itself: nothing is
 * interned into a vocabulary that outlives the query. */

#define RAY_STREAM_MAX_KEYS 8
#define RAY_STREAM_MAX_AGGS 32
/* The aggregate of a count distinct (the others are OP_COUNT, OP_SUM,
 * OP_MIN, OP_MAX, OP_AVG). */
#define RAY_STREAM_CD 0xffff

typedef struct ray_stream_sink_s ray_stream_sink_t;

/* Keys key_names[0, nk) and aggregates ops[i] of the columns in_names[i];
 * at most max_groups groups (a push past them declines); `room`: the bytes
 * the sink may hold.  Its count distincts' sets take what the groups and
 * the other aggregates leave of it, and past that write partitions to a
 * spill file (ray_cd_stream_*), so the sink holds no more however many
 * pairs the rows bring.  NULL when memory ran out. */
ray_stream_sink_t* ray_stream_sink_open(int nk, const int64_t* key_names, int na, const uint16_t* ops,
                                        const int64_t* in_names, int64_t max_groups, int64_t room);
/* Add the rows of `tbl`.  1 when added; 0 when the sink cannot take them
 * (a type or SYM id space that changed from an earlier push, a type an
 * aggregate does not read, too many groups): the caller drops the sink
 * and answers another way; -1 with *err an owned error (oom, cancel, io:
 * no spill file). */
int ray_stream_sink_push(ray_stream_sink_t* s, ray_t* tbl, ray_t** err);
/* Groups so far; bytes the sink holds (map, states, count distinct sets);
 * of them, those that cannot spill (all but the count distincts' sets: the
 * map, the states, the keys' strings, a count distinct's own strings). */
int64_t ray_stream_sink_groups(const ray_stream_sink_t* s);
int64_t ray_stream_sink_bytes(const ray_stream_sink_t* s);
int64_t ray_stream_sink_fixed_bytes(const ray_stream_sink_t* s);
/* The groups as a table: the key columns named out_names[0, nk), then one
 * column for each aggregate named out_names[nk + i], a row a group in the
 * order the groups were first seen.  An owned table or error. */
ray_t* ray_stream_sink_finish(ray_stream_sink_t* s, const int64_t* out_names);
void ray_stream_sink_free(ray_stream_sink_t* s);

/* Test hook: rows a chunk of a streamed select (0: sized from the memory
 * budget, and only a source too large to materialise streams).  Positive:
 * every admitted shape streams in chunks of that many rows (rounded up to
 * a morsel). */
void ray_stream_test_chunk_rows(int64_t rows);
int64_t ray_stream_test_chunk_rows_get(void);
/* Test hook: the most groups a streamed select keeps before it runs as
 * written (0: the default). */
void ray_stream_test_max_groups(int64_t groups);
int64_t ray_stream_test_max_groups_get(void);
/* Test hook: the bytes the sink of a streamed select may hold before its
 * count distincts spill (0: half the room under the watermark). */
void ray_stream_test_sink_room(int64_t bytes);
int64_t ray_stream_test_sink_room_get(void);
/* Test hook: the bytes a streamed select's per-code string values may take
 * across its chunks (ray_str_code_memo_open; 0: a quarter of the room under
 * the watermark). */
void ray_stream_test_memo_room(int64_t bytes);
int64_t ray_stream_test_memo_room_get(void);
/* Test hook: the room under the watermark a streamed select sizes itself
 * by, with no chunk size set (0: the heap's). */
void ray_stream_test_room(int64_t bytes);
int64_t ray_stream_test_room_get(void);
/* Test hook: the selects that streamed so far (counted at success). */
uint64_t ray_stream_test_runs(void);
void ray_stream_test_note_run(void);

#endif /* RAY_OPS_STREAM_SINK_H */
