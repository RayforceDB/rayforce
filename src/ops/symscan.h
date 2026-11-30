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
 * symscan -- a string predicate answered once per entry of a symbol file.
 *
 * A SYM column's cells are positions in its domain; a predicate on its
 * strings (like) is a table over the domain's positions that the rows then
 * look up.  When the domain is mostly the column's own vocabulary (a symfile
 * per column, or a small table's), filling that table for every entry in
 * position order reads the file once, front to back, where resolving the
 * entries the rows name as they come reads it at random (a symfile written
 * in string order has no relation between row order and position order).
 *
 * The pass works on the plain file's records in place:
 *   - `*lit*` searches the records' bytes as one buffer per task and maps
 *     each hit to the entry it falls in (a hit across two records matches
 *     neither), so the search runs at its buffer speed, not a call per
 *     entry;
 *   - `lit*` on an ordered prefix (domain.h, ray_sym_domain_ordered) is a
 *     range of positions found by two binary searches;
 *   - anything else, and a compressed file, matches entry by entry, in
 *     order.
 * The answers go to lut[pos] as 1 (no) / 2 (yes), the encoding the like
 * row kernels (ops/string.c, ops/fused_pred.c) read.  The pass pays when
 * most rows are read (ray_like_vec takes it when the domain has at most
 * half as many entries as the rows it evaluates); the top-k's fused
 * predicate, which may read a few morsels only, resolves as rows come.
 */
#ifndef RAY_SYMSCAN_H
#define RAY_SYMSCAN_H

#include <rayforce.h>
#include <stdbool.h>
#include <stdint.h>
#include "table/domain.h"
#include "ops/glob.h"

/* Whether a like over `rows` rows of a column over the pinned FILE
 * domain `raw` (dict_n entries) is answered by a full pass over the
 * domain: when the domain has at most half as many entries as rows. */
bool ray_symscan_like_wanted(const ray_sym_domain_raw_t* raw, int64_t dict_n, int64_t rows);

/* Fill lut[0 .. dict_n) with the pattern's answers (1 no, 2 yes) for every
 * entry of the pinned FILE domain `raw`: positions past raw->count are left
 * as they are (the row kernels resolve those).  pc is the compiled pattern
 * (shape NONE: the general matcher on pat / pat_len); empty_match answers
 * entry 0's "" and is the answer of a position with no string.  Parallel
 * over position ranges. */
void ray_symscan_like(const ray_sym_domain_raw_t* raw, uint8_t* lut, int64_t dict_n,
                      const ray_glob_compiled_t* pc, const char* pat, size_t pat_len,
                      uint8_t empty_match);

#endif /* RAY_SYMSCAN_H */
