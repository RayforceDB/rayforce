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
#ifndef RAY_ENCW_H
#define RAY_ENCW_H

#include <rayforce.h>
#include <stdio.h>
#include "store/enc.h"
#include "store/encfmt.h"
#include "store/encidx.h"
#include "store/fsst.h"
#include "table/domain.h"

typedef struct {
    ray_enc_desc_t desc;        /* payload_off is set by the column writer */
    ray_enc_buf_t  payload;
    int            n_nulls;
    bool           has_stats;
    int64_t        sum_hi;
    uint64_t       sum_lo;
    uint64_t       str_pooled;  /* pool bytes this vector adds (0 for STR_DICT: rule 1) */
    uint64_t       str_occ;     /* per-occurrence pooled bytes of the vector, every encoding */
    bool           fsst_used;   /* the vector is FSST */
} ray_encw_vec_t;

/* GUID_DICT (#2207) is tried on GUID vectors of at least this many rows
 * only: a shorter one, a column's last, saves at most a kilobyte, and
 * stays RAW or CONST as before. */
#define RAY_ENCW_GUID_DICT_MIN_ROWS 64

/* The STR_DICT accumulator (spec "Encoding selection"): entries in code
 * (first-occurrence) order, open addressing over code + 1 (0 empty). */
#define RAY_ENCW_SDICT_CAP (1u << 20)        /* the STR_DICT entry limit (spec "Side data") */
typedef struct ray_encw_sdict_s {
    uint32_t* slot;  uint64_t mask;          /* open addressing: code + 1, 0 empty */
    uint64_t* at;                            /* slot of each entry (truncation) */
    uint64_t* offs;  uint32_t* lens;  uint32_t n, cap;
    char*     bytes; uint64_t blen, bcap;
    uint64_t  pooled;                        /* sum of entry lengths over 12 */
    bool      abandoned, used;
} ray_encw_sdict_t;

/* Column-level structures trained on the first chunk (spec "Encoding
 * selection"); every field may be NULL. */
typedef struct {
    const ray_enc_dict_t*      dict;   /* VALUE_DICT: integer, temporal, F32, F64 */
    const ray_enc_alp_cands_t* alp;    /* ALP candidates: F32, F64 */
    const ray_fsst_table_t*    fsst;   /* STR: the column's FSST table */
    const ray_fsst_index_t*    fsst_ix; /* STR: its encode index */
    ray_encw_sdict_t*          sdict;  /* STR: non-NULL exactly in a STR_DICT chunk */
} ray_encw_side_t;

void      ray_encw_vec_init(ray_encw_vec_t* v);
void      ray_encw_vec_free(ray_encw_vec_t* v);
ray_err_t ray_encw_vec_side(int8_t type, uint8_t attrs, const void* data, const char* str_pool,
                            int64_t start, int n, const ray_encw_side_t* side, ray_encw_vec_t* out);
/* ray_encw_vec_side with { .dict = dict }: no ALP candidates; STR vectors
 * select RAW or CONST only (no FSST table, no dictionary). */
ray_err_t ray_encw_vec(int8_t type, uint8_t attrs, const void* data, const char* str_pool,
                       int64_t start, int n, const ray_enc_dict_t* dict, ray_encw_vec_t* out);
bool      ray_encw_type_has_dict(int8_t type);
bool      ray_encw_type_summable(int8_t type);
bool      ray_encw_type_supported(int8_t type);
/* Test hook: every following vector uses top-level encoding `enc` where it
 * is legal for the type and applicable to the values (all-null vectors stay
 * CONST; floats take RAW, CONST, RLE, DICT, ALP and ALP_RD; GUID RAW, CONST
 * and GUID_DICT, whatever the vector's length); -1 restores
 * selection.  A forced encoding that is not applicable fails the vector
 * with RAY_ERR_NYI. */
void      ray_encw_test_force(int enc);
/* Test hook: like ray_encw_test_force, for F32 / F64 vectors only (it wins
 * over ray_encw_test_force there); other types keep selection or the general
 * force.  -1 restores. */
void      ray_encw_test_force_float(int enc);
/* Test hook: like ray_encw_test_force, for STR vectors only (it wins over
 * ray_encw_test_force there); -1 restores.  STR's encodings are RAW, CONST,
 * STR_DICT and FSST; all-null vectors stay CONST whatever is forced.  A
 * forced STR (or general) encoding gives RAY_ERR_NYI on a vector with a
 * non-null row when it does not apply: CONST over unequal strings; FSST
 * with no trained table (ray_encw_vec, or a column with no string bytes to
 * train on) or a slice longer than UINT32_MAX; STR_DICT outside a column
 * writer (ray_encw_vec has no dictionary) or once the column's entries
 * would pass RAY_ENCW_SDICT_CAP; any other code. */
void      ray_encw_test_force_str(int enc);

/* Column assembly (spec "Format"): begin, one chunk per 65536 rows, finish. */
typedef struct {
    FILE*    f;
    int8_t   type;
    uint8_t  attrs;            /* source attrs; masked + HAS_NULLS derived at finish */
    int64_t  len;
    uint32_t sym_count;        /* outer header rc (SYM) */
    uint8_t  index_kind;       /* the recorded kind; a region kind needs a region (set_index*) */
    uint8_t  col_flags;        /* RAY_ENC_FLAG_UNIQUE */
    int64_t  n_chunks, chunk_i;
    ray_enc_dirent_t* dir;
    uint64_t pos;              /* bytes written == current file offset */
    uint64_t str_pool_bytes;
    bool     any_bitmap_null;
    uint64_t* dict_v; uint32_t dict_n; bool dict_used;
    bool     guid_dict_used;   /* some vector is GUID_DICT: header_version 2 */
    uint32_t* dict_ix; uint64_t dict_mask;   /* dict_v's hash index (ray_enc_dict_index), or NULL */
    ray_enc_buf_t  chunk;
    ray_encw_vec_t vec;
    ray_enc_idx_src_t idx; bool has_idx;              /* region from a heap root */
    const uint8_t* idx_copy; uint64_t idx_copy_len;   /* region copied verbatim */
    ray_enc_alp_cands_t alp;   /* F32 / F64 ALP candidates from chunk 0 (n == 0: none) */
    ray_encw_sdict_t sdict;    /* STR: the STR_DICT accumulator */
    ray_fsst_table_t* fsst;   /* STR: FSST table from chunk 0 (NULL: none) */
    ray_fsst_index_t* fsst_ix;
    bool     fsst_used;        /* some vector is FSST: the FSST_TABLE entry is written */
    uint64_t str_occ_bytes;    /* per-occurrence pooled bytes (the generation-0 bound) */
    struct ray_dict_acc_s* idict;  /* STR, index_kind DICT (P6b): generation 0's accumulator, fed per chunk */
    bool     keep_dict;        /* set after begin: write idict whatever it costs (the save's index: true) */
    ray_sym_domain_t* sym_dom;     /* SYM: the domain the codes are positions of (RAY_ENC_SYM_PFX); NULL: no bounds */
    ray_sym_domain_raw_t sym_raw; bool sym_raw_ok;
    struct ray_symimp_s* sym_imp; int64_t sym_imp_count;   /* an import domain's dictionary */
    uint32_t* sym_pfx; int64_t sym_pfx_n;   /* every domain position's prefix, read once; NULL: per row */
    /* ray_encw_set_sym_bounds: each vector's bounds by column vector, from where the strings were */
    const uint32_t* sym_bmn; const uint32_t* sym_bmx; const uint8_t* sym_bhas;
} ray_encw_t;
/* index_kind RAY_IDX_DICT (P6b, spec "Writing the index"): the writer
 * builds the DICT region itself from the chunks it encodes and writes it at
 * finish; RAY_ERR_NYI on a type other than STR or len outside 1..INT32_MAX.
 * An OOM building it fails the column (ray_encw_chunk / finish). */
ray_err_t ray_encw_begin(ray_encw_t* w, FILE* f, int8_t type, uint8_t attrs, int64_t len,
                         uint32_t sym_count, uint8_t index_kind, uint8_t col_flags);
/* finish leaves that DICT out when the file with it would be larger than
 * the generation-0 file of the same column (#1094), unless w->keep_dict. */
ray_err_t ray_encw_chunk(ray_encw_t* w, const void* data, const char* str_pool, int64_t n);
/* Every chunk not yet written, of a column whose rows lie contiguously at
 * `data` (row i at data + i * esz): the file is byte for byte what
 * ray_encw_chunk chunk by chunk writes.  Chunk 0 trains on the caller; the
 * rest encode on the pool when a dispatch is possible (not from inside one),
 * serially otherwise.  STR stays serial: its STR_DICT entries and DICT index
 * follow row order. */
ray_err_t ray_encw_chunks(ray_encw_t* w, const void* data, size_t esz, const char* str_pool);
/* A column whose chunks are encoded where their rows arrive (any thread,
 * any order) and written in chunk order: ray_encw_train trains the column's
 * structures on chunk 0's rows, as ray_encw_chunk does; ray_encw_encode then
 * encodes chunk `c` (its rows contiguous at `data`) into a part, reading the
 * writer only (a copy of it taken after training, where puts may run
 * meanwhile: a put moves the writer); ray_encw_put writes the part of chunk
 * chunk_i.  The file is
 * byte for byte what ray_encw_chunk chunk by chunk writes.  Not for STR
 * (its STR_DICT entries and DICT index follow row order).  SYM reads each
 * vector's prefix bounds from its domain (ray_encw_set_sym_domain before
 * training), so only positions under the domain's count then get them.
 * A part starts zeroed and may be reused; ray_encw_part_free
 * releases its buffers. */
typedef struct {
    ray_encw_t       w;        /* a shallow copy of the writer: the trained structures are shared */
    ray_enc_dirent_t de;
    int64_t          c;
} ray_encw_part_t;
ray_err_t ray_encw_train(ray_encw_t* w, const void* data, int64_t n);
ray_err_t ray_encw_encode(const ray_encw_t* w, int64_t c, const void* data, ray_encw_part_t* p);
ray_err_t ray_encw_put(ray_encw_t* w, ray_encw_part_t* p);
void      ray_encw_part_free(ray_encw_part_t* p);
ray_err_t ray_encw_finish(ray_encw_t* w);
void      ray_encw_free(ray_encw_t* w);
/* Write s's index as the region (index_kind = the root's kind).  A writer
 * begun with RAY_IDX_DICT takes neither this nor ray_encw_set_index_copy.  The root
 * must stay alive until ray_encw_finish; s->attrs is replaced by the
 * column's final persisted attrs at finish.  A region writer failure leaves
 * its "index region: ..." message in ray_error_msg(). */
void      ray_encw_set_index(ray_encw_t* w, const ray_enc_idx_src_t* s);
/* A SYM column's domain (its codes are positions in it): the writer records
 * the string-prefix bounds of every chunk and vector (RAY_ENC_SYM_PFX). */
void      ray_encw_set_sym_domain(ray_encw_t* w, ray_sym_domain_t* dom);
/* After ray_encw_set_sym_domain: the bounds of every vector of the column,
 * computed where its strings were (a converter's decode), so the writer
 * reads no string for them.  Vector v (rows [v * RAY_ENC_VEC, + RAY_ENC_VEC))
 * has bounds [mn[v], mx[v]] when has[v], none when it holds no non-null
 * row.  Borrowed until finish. */
void      ray_encw_set_sym_bounds(ray_encw_t* w, const uint32_t* mn, const uint32_t* mx, const uint8_t* has);
/* Copy `len` bytes of an already validated region of `kind` verbatim (never
 * on a writer begun with RAY_IDX_DICT). */
void      ray_encw_set_index_copy(ray_encw_t* w, uint8_t kind, const uint8_t* region, uint64_t len);

/* An all-null generation-2 column image of `len` rows in an anonymous
 * mapping (*out, *out_size; ray_vm_unmap_file releases it).  `fill`: min(len,
 * 65536) null cells of `type` (generation-0 width; SYM at `attrs` width). */
ray_err_t ray_encw_null_image(int8_t type, uint8_t attrs, int64_t len, uint32_t sym_count,
                              const void* fill, void** out, size_t* out_size);

#endif /* RAY_ENCW_H */
