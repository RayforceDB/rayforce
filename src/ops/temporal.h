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

#ifndef RAY_OPS_TEMPORAL_H
#define RAY_OPS_TEMPORAL_H

#include <rayforce.h>
#include "ops/ops.h"

/* Extract a calendar / clock field from a RAY_DATE, RAY_TIME, or
 * RAY_TIMESTAMP input (vector or atom).  `field` is one of the
 * RAY_EXTRACT_* codes from ops/ops.h.
 *
 * Vector input → RAY_I64 vector of the same length, each slot holding the
 * extracted value.  Atom input (type < 0) → RAY_I64 atom.  Returns an
 * error ray_t* if the input isn't a supported temporal type.  The
 * returned value is caller-owned (rc >= 1); caller must ray_release.
 * Does NOT consume the input's refcount. */
ray_t* ray_temporal_extract(ray_t* input, int field);

/* Map a sym_id (used as a dotted-name segment, e.g. `.dd`, `.yyyy`, `.mm`)
 * to a RAY_EXTRACT_* field code.  Returns -1 if the sym isn't a known
 * temporal field name.  Recognised segments:
 *     yyyy      → RAY_EXTRACT_YEAR
 *     mm        → RAY_EXTRACT_MONTH
 *     dd        → RAY_EXTRACT_DAY
 *     hh        → RAY_EXTRACT_HOUR
 *     minute    → RAY_EXTRACT_MINUTE
 *     ss        → RAY_EXTRACT_SECOND
 *     dow       → RAY_EXTRACT_DOW (ISO day-of-week 1..7, Mon=1)
 *     doy       → RAY_EXTRACT_DOY (day-of-year 1..366)
 *
 * `mm` is unambiguously MONTH — MINUTE spelling stays long-form
 * because a two-letter token can't serve both meanings in a uniform
 * dotted walk that has no container-type-dependent dispatch. */
int ray_temporal_field_from_sym(int64_t sym_id);

/* Truncate a DATE / TIME / TIMESTAMP atom or vector to the start of the
 * calendar or clock unit that holds it, in the input's own type.  `unit` is
 * RAY_EXTRACT_YEAR / MONTH / DAY / HOUR / MINUTE / SECOND or RAY_TRUNC_QUARTER
 * / RAY_TRUNC_WEEK (Monday-based, as `dow` counts).  A DATE takes the
 * calendar units (year .. day), a TIME the clock units (hour .. second), a
 * TIMESTAMP either; the other pairings are type errors.  Nulls, and values
 * whose period starts outside the type's range, truncate to null.  The result
 * is caller-owned; `input` is borrowed. */
ray_t* ray_temporal_truncate(ray_t* input, int unit);

/* The result type of truncating `in_type` (RAY_DATE / RAY_TIME /
 * RAY_TIMESTAMP, unparted) to `unit`, or 0 when the pairing is not allowed. */
int8_t ray_temporal_trunc_type(int8_t in_type, int unit);

/* A unit name (year, quarter, month, week, day, hour, minute, second) ->
 * truncation unit code; -1 for any other name. */
int ray_temporal_unit_from_name(const char* name, size_t len);

/* (trunc 'unit x): see ray_temporal_truncate.  `unit` is a symbol atom. */
ray_t* ray_trunc_fn(ray_t* unit, ray_t* x);

/* (.time.tz.local 'Zone ts): the zone's wall clock at each UTC instant, as a
 * TIMESTAMP that carries no zone.  (.time.tz.offset 'Zone ts): the zone's
 * offset from UTC at each instant, as a TIMESPAN, east positive.  `Zone` is
 * an IANA name, 'America/New_York; `ts` a TIMESTAMP atom or vector.  A null
 * stays null, and so does a wall clock past the TIMESTAMP range. */
ray_t* ray_tz_local_fn(ray_t* zone, ray_t* x);
ray_t* ray_tz_offset_fn(ray_t* zone, ray_t* x);
/* (.time.tz.utc 'Zone 'earlier|'later wall): the instant at which the zone's
 * wall clock read `wall`, a TIMESTAMP that carries no zone.  The choice says
 * which of two candidate instants to take for an hour the clock repeated or
 * skipped (ray_tz_instant); elsewhere both are the same instant. */
ray_t* ray_tz_utc_fn(ray_t** args, int64_t n);
/* (.time.tz.version): the IANA release of the database built in, "2026f". */
ray_t* ray_tz_version_fn(ray_t** args, int64_t n);
/* What a time zone kernel answers for each row. */
enum { RTE_TZ_LOCAL, RTE_TZ_OFFSET, RTE_TZ_UTC_EARLIER, RTE_TZ_UTC_LATER };
/* The mode a choice symbol names, 'earlier or 'later; -1 for any other. */
int ray_temporal_tz_choice(int64_t choice_sym);
/* The database's index of the zone `zone_sym` names, with its table loaded;
 * -1 when the database has no such zone.  The query compiler asks before it
 * builds an OP_TZ_SHIFT and leaves the index in the node, so that executing
 * the node only reads. */
int32_t ray_temporal_tz_index(int64_t zone_sym);
/* Drop every zone table looked up so far; the language's shutdown calls it. */
void ray_temporal_tz_reset(void);

/* The DATE / TIME (`want` = RAY_DATE / RAY_TIME) of a temporal atom or
 * vector; see the definition.  `x` is borrowed, the result caller-owned. */
ray_t* ray_temporal_to(int8_t want, ray_t* x);

/* Dotted-segment sym → RAY_EXTRACT_DATE for `date`, RAY_EXTRACT_TIME for
 * `time`, -1 for any other segment. */
int ray_temporal_whole_from_sym(int64_t sym_id);

/* Dotted-segment sym → truncation unit.  Returns -1 if the segment isn't a
 * unit name other than `minute` (year / quarter / month / week / day / hour /
 * second; `minute` is the extract segment); `date` and `time` are not
 * truncations, they answer a DATE and a TIME (see ray_date_clock_fn). */
int ray_temporal_trunc_from_sym(int64_t sym_id);

/* Unary builtins: thin wrappers over ray_temporal_extract with the
 * field pre-bound.  Exposed so eval.c can register them alongside the
 * rest of the language's unary functions — `(ss ts)` and `ts.ss` then
 * dispatch through the normal call machinery. */
ray_t* ray_extract_ss_fn(ray_t* x);
ray_t* ray_extract_hh_fn(ray_t* x);
ray_t* ray_extract_minute_fn(ray_t* x);
ray_t* ray_extract_yyyy_fn(ray_t* x);
ray_t* ray_extract_mm_fn(ray_t* x);
ray_t* ray_extract_dd_fn(ray_t* x);
ray_t* ray_extract_dow_fn(ray_t* x);
ray_t* ray_extract_doy_fn(ray_t* x);

#endif /* RAY_OPS_TEMPORAL_H */
