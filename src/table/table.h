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

#ifndef RAY_TABLE_H
#define RAY_TABLE_H

/*
 * table.h -- Table operations.
 *
 * A table has type = RAY_TABLE (98), len = current column count.
 * Data region: first sizeof(ray_t*) bytes = pointer to schema (I64 vector
 * of column name symbol IDs), then ncols * sizeof(ray_t*) = column vector
 * pointers.
 */

#include <rayforce.h>
#include <stdbool.h>

/* Rows of a parted wrapper: the sum of its present segments' lengths (a
 * MAPCOMMON: the sum of its row counts; anything else: len).  A wrapper from
 * ray_read_parted has every segment, a ragged partition's absent column
 * a segment of nulls of the partition's row count, so this is the table's row count
 * (#724).  A missing segment (hand-built wrappers only) counts 0 rows; the
 * executor refuses a table whose parted and MAPCOMMON row counts differ. */
int64_t ray_parted_nrows(ray_t* parted_col);

/* Logical rows of any column object (plain, parted wrapper, MAPCOMMON,
 * RAY_ENCCOL) without decoding. */
bool ray_table_col_is_valid(ray_t* col);
int64_t ray_table_col_nrows(ray_t* col);

typedef struct {
    int8_t   type;        /* logical type; parted: RAY_PARTED_BASE + base */
    uint8_t  attrs;       /* generation 0: the vector's attrs; generation 2: persisted attrs */
    int64_t  len;         /* rows (parted: sum over segments) */
    int64_t  n_segs;      /* parted: segment count; else 0 */
    uint8_t  index_kind;  /* attached (gen 0) or recorded (gen 2) ray_idx_kind_t */
    bool     unique;
    int64_t  null_count;  /* -1 when unknown; generation 2: RAY_COL_NULLS_LAZY, exact by
                           * ray_col_meta_nulls (its directory summed on first use) */
    ray_t*   enc;         /* borrowed RAY_ENCCOL, or NULL */
} ray_col_meta_t;
#define RAY_COL_NULLS_LAZY (-2)
/* m->null_count, the directory of a generation-2 column summed for it on
 * the column's first ask. */
int64_t ray_col_meta_nulls(const ray_col_meta_t* m);

bool    ray_col_meta_of(ray_t* col, ray_col_meta_t* m);          /* any slot object */
bool    ray_table_col_meta(ray_t* tbl, int64_t name_id, ray_col_meta_t* m);
/* Whether `tbl` (a table) has column `name_id`, from metadata: an encoded
 * column is not materialized. */
bool    ray_table_has_col(ray_t* tbl, int64_t name_id);
bool    ray_table_col_meta_idx(ray_t* tbl, int64_t idx, ray_col_meta_t* m);

/* Index of a column without decoding when it cannot carry one: NULL with
 * *index set (borrowed RAY_INDEX block or NULL), or an owned error. */
ray_t*  ray_table_col_index(ray_t* tbl, int64_t name_id, ray_t** index);
ray_t*  ray_table_col_index_idx(ray_t* tbl, int64_t idx, ray_t** index);

/* The borrowed RAY_ENCCOL object of a slot, or NULL (absent, plain). */
ray_t*  ray_table_get_col_enc(ray_t* tbl, int64_t name_id);
ray_t*  ray_table_get_col_enc_idx(ray_t* tbl, int64_t idx);

/* The slot object itself, plain or encoded (borrowed; never decodes), or
 * NULL when absent: for handing a column to another table unread. */
ray_t*  ray_table_slot(ray_t* tbl, int64_t name_id);
ray_t*  ray_table_slot_idx(ray_t* tbl, int64_t idx);

/* Read the cached classification of the exact LIST slot, scanning on a
 * miss when classify is true. Returns 1 for dictionaries, 0 for none,
 * and -1 when unknown. */
int ray_table_list_col_has_dict(ray_t* tbl, int64_t sym, ray_t* col, bool classify);

/* The first slot of `tbl`, which must be a RAY_TABLE, read inline from its
 * {schema, cols} payload (table.c), or NULL when it has no column: for a
 * check a hot route makes on every call. */
static inline ray_t* ray_table_slot0(ray_t* tbl) {
    ray_t* cols = ((ray_t**)tbl->data)[1];   /* neither is ever a slice */
    return cols && cols->len > 0 ? ((ray_t**)cols->data)[0] : NULL;
}

/* Segment s of a parted slot (borrowed; never decodes): the encoded
 * wrapper's segment object or the plain wrapper's segment.  NULL when the
 * slot is absent or not parted, s is out of range, or the segment is
 * missing (a hand-built wrapper). */
ray_t*  ray_table_parted_seg(ray_t* tbl, int64_t name_id, int64_t s);
ray_t*  ray_table_parted_seg_idx(ray_t* tbl, int64_t idx, int64_t s);

/* Null presence from metadata; never materializes. */
bool    ray_table_col_has_nulls(ray_t* tbl, int64_t name_id);
/* A parted SYM/STR wrapper about to have a segment appended to in place:
 * drop the null presence ray_table_col_has_nulls cached on it. */
void    ray_parted_text_nulls_forget(ray_t* wrapper);

/* The table's column list for an in-place value write, or NULL when the
 * table is not a table or any slot holds a RAY_ENCCOL (callers then take
 * their copy route).  Ownership checks (rc) stay with the caller. */
ray_t*  ray_table_cols_inplace(ray_t* tbl);

/* The column-list container is canonical: a RAY_LIST with zero attrs whose
 * length is the schema's.  Reads only the container header, never a slot. */
bool    ray_table_cols_canonical(ray_t* tbl);

#endif /* RAY_TABLE_H */
