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

#ifndef RAY_OPS_SPILL_PAGE_H
#define RAY_OPS_SPILL_PAGE_H

/* Pages of spilled intermediate results.  An operator that spills writes
 * pages: n rows of up to RAY_SPILL_MAX_COLS fixed-width columns, each a
 * strided view into its own buffers (a column of a row-major record
 * buffer, or a plain array).  A codec turns a page into the bytes the
 * file takes and back; what the operator writes and reads back is the
 * page's bytes, so the file holds fewer of them and the read back moves
 * fewer.  The codec is lossless: a page reads back to the bytes written,
 * column by column (bytes of a record no column covers are not kept).
 *
 * The page format: a codec byte, then the codec's body.  RAY_SPILL_RAW
 * stores the columns one after another; RAY_SPILL_ENC each column's
 * vectors of RAY_ENC_VEC values in the lightest encoding that fits them
 * (store/enc.h: constant, frame of reference, delta, runs; raw when none
 * gains), and a page that would not shrink is stored raw.  Another codec
 * (a general purpose one) plugs in as one more codec id. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "store/enc.h"

#define RAY_SPILL_MAX_COLS 64

typedef enum { RAY_SPILL_RAW = 0, RAY_SPILL_ENC = 1 } ray_spill_codec_t;

/* One column of a page: element i at p + i * stride, w bytes (1, 2, 4 or
 * 8), read as a signed integer when sgn (orders a frame of reference). */
typedef struct { void* p; size_t stride; uint8_t w; bool sgn; } ray_spill_col_t;

/* The codec pages are written with: RAY_SPILL_ENC, or RAY_SPILL_RAW when
 * the environment says RAY_SPILL_CODEC=raw (read once) or the test knob
 * does. */
ray_spill_codec_t ray_spill_codec(void);
/* Test knob: -1 the default above, else the codec to write with. */
void ray_spill_test_codec(int codec);

/* The bytes of a page of n rows stored raw: its bound in any codec. */
size_t ray_spill_page_bound(const ray_spill_col_t* cols, int ncols, uint32_t n);
/* Encode a page into out (appended, out->len grows by what the file
 * takes, at most ray_spill_page_bound; on the way to it out may hold up
 * to RAY_SPILL_PAGE_SLACK bytes more); false out of memory (out->oom). */
#define RAY_SPILL_PAGE_SLACK (RAY_ENC_VEC * 8 + 64)
bool ray_spill_page_put(ray_spill_codec_t codec, const ray_spill_col_t* cols, int ncols,
                        uint32_t n, ray_enc_buf_t* out);
/* Decode a page's `len` bytes into the columns (their buffers hold n rows);
 * false when the bytes are not a page of these columns. */
bool ray_spill_page_get(const uint8_t* in, size_t len, const ray_spill_col_t* cols, int ncols,
                        uint32_t n);

/* Bytes of the pages put since the start: as raw, as written. */
void ray_spill_test_bytes(int64_t out[2]);

#endif /* RAY_OPS_SPILL_PAGE_H */
