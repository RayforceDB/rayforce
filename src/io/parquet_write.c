/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.
 *
 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:
 *
 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L   /* fdopen, getpid, O_CLOEXEC */
#endif

/* Flat Parquet writer, first version (#1954).
 *
 * File shape: every column OPTIONAL at the root (no nesting, no repetition
 * levels), codec UNCOMPRESSED, DATA_PAGE (V1) pages only, PLAIN values with
 * RLE/bit-packed hybrid definition levels (bit width 1), no dictionary page,
 * no statistics, page or column index, Bloom filter or key_value_metadata.
 * Rows are cut into row groups of at most `rows` rows and each column chunk
 * into pages of at most `page` rows (and about PW_PAGE_BYTES of values).
 *
 * Types: I64 -> INT64, F64 -> DOUBLE, STR -> BYTE_ARRAY.  A STR column carries
 * the STRING logical type and UTF8 converted type only when every non-null
 * cell is valid UTF-8 (the reader's own strict check); a column with no
 * non-null cell is labelled.  Every other type is refused with an error that
 * names the column: nothing is cast.
 *
 * Nulls follow the engine's in-band sentinels, tested on each value rather
 * than on the vector's HAS_NULLS flag: INT64_MIN (NULL_I64), every F64 NaN
 * (and an infinity, which Rayforce reads as null, #1769) and an empty STR are
 * written as Parquet nulls, a definition level 0 with no PLAIN value.
 *
 * Snapshot and lifetime: the table argument is an immutable value borrowed
 * for the call, which is the one read snapshot.  Each column is resolved
 * once through ray_table_col_idx (an encoded column is materialized there)
 * and borrowed from the table; the writer reads one page of rows at a time
 * from it into a private page buffer, so its own memory is one page plus the
 * footer, released before it returns.  One thread; nothing is shared.
 *
 * Publication: the file is written to a temp file of its own beside `path`,
 * `<path>.<pid>.<seq>.tmp`, created exclusively (O_CREAT|O_EXCL) so that no
 * existing file is ever opened, truncated or removed and two writers of one
 * destination never share a temp file.  It is flushed and fsynced, renamed
 * over `path`, and the directory is synced.  Any failure before the rename
 * removes that temp file (only it) and leaves an existing destination as it
 * was.  Refusals happen before the temp file is created. */

#include "io/parquet.h"
#include "core/errpath.h"
#include "lang/format.h"
#include "store/fileio.h"
#include "table/sym.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#ifdef RAY_OS_WINDOWS
  #include <io.h>
  #include <process.h>
  #define pw_getpid() _getpid()
#else
  #include <unistd.h>
  #define pw_getpid() getpid()
#endif
#ifndef O_BINARY
  #define O_BINARY 0
#endif
#ifndef O_CLOEXEC
  #define O_CLOEXEC 0
#endif

#define PW_DEFAULT_ROWS  1048576
#define PW_DEFAULT_PAGE  65536
#define PW_MAX_PAGE      1048576
#define PW_PAGE_BYTES    (1 << 20)     /* soft bound on a page's PLAIN bytes */

/* Parquet enums (parquet.thrift). */
enum { PQT_INT64 = 2, PQT_DOUBLE = 5, PQT_BYTE_ARRAY = 6 };
enum { PQE_PLAIN = 0, PQE_RLE = 3 };
enum { PQ_OPTIONAL = 1, PQ_CONVERTED_UTF8 = 0, PQ_DATA_PAGE = 0, PQ_UNCOMPRESSED = 0 };
/* Thrift compact protocol type codes. */
enum { TC_I32 = 5, TC_I64 = 6, TC_BINARY = 8, TC_LIST = 9, TC_STRUCT = 12 };

/* ===== Growable byte buffer ===== */

typedef struct { uint8_t* p; size_t len, cap; bool oom; } pw_buf;

static void pw_reserve(pw_buf* b, size_t more) {
    if (b->oom) return;
    if (more > SIZE_MAX - b->len) { b->oom = true; return; }
    size_t need = b->len + more;
    if (need <= b->cap) return;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < need) cap = cap > SIZE_MAX/2 ? need : cap*2;
    uint8_t* p = ray_realloc_raw(b->p, cap);
    if (!p) { b->oom = true; return; }
    b->p = p; b->cap = cap;
}
static void pw_put(pw_buf* b, const void* src, size_t n) {
    pw_reserve(b, n);
    if (b->oom || !n) return;
    memcpy(b->p + b->len, src, n); b->len += n;
}
static void pw_byte(pw_buf* b, uint8_t v) { pw_put(b, &v, 1); }
static void pw_le32(pw_buf* b, uint32_t v) {
    uint8_t x[4] = {(uint8_t)v, (uint8_t)(v>>8), (uint8_t)(v>>16), (uint8_t)(v>>24)};
    pw_put(b, x, 4);
}
static void pw_varint(pw_buf* b, uint64_t v) {
    uint8_t x[10]; int n = 0;
    while (v >= 0x80) { x[n++] = (uint8_t)(v | 0x80); v >>= 7; }
    x[n++] = (uint8_t)v;
    pw_put(b, x, (size_t)n);
}
static void pw_free(pw_buf* b) { ray_free_raw(b->p); b->p = NULL; b->len = b->cap = 0; }

/* ===== Thrift compact protocol (encoder only) ===== */

typedef struct { pw_buf* b; int16_t last[16]; int depth; } pw_thrift;

/* ZigZag in unsigned arithmetic only: shifting a signed value by 63 bits is
 * implementation-defined (right) or undefined (left, when negative). */
static uint64_t tc_zz(int64_t v) {
    uint64_t u = (uint64_t)v;
    return (u << 1) ^ ((uint64_t)0 - (u >> 63));
}
static void tc_field(pw_thrift* t, int16_t id, uint8_t type) {
    int16_t delta = (int16_t)(id - t->last[t->depth]);
    if (delta > 0 && delta <= 15) pw_byte(t->b, (uint8_t)((delta << 4) | type));
    else { pw_byte(t->b, type); pw_varint(t->b, tc_zz(id)); }
    t->last[t->depth] = id;
}
static void tc_i32(pw_thrift* t, int16_t id, int32_t v) { tc_field(t, id, TC_I32); pw_varint(t->b, tc_zz(v)); }
static void tc_i64(pw_thrift* t, int16_t id, int64_t v) { tc_field(t, id, TC_I64); pw_varint(t->b, tc_zz(v)); }
static void tc_bin(pw_thrift* t, int16_t id, const char* s, size_t n) {
    tc_field(t, id, TC_BINARY); pw_varint(t->b, n); pw_put(t->b, s, n);
}
static void tc_list(pw_thrift* t, int16_t id, uint8_t elem, int64_t n) {
    tc_field(t, id, TC_LIST);
    if (n < 15) pw_byte(t->b, (uint8_t)((n << 4) | elem));
    else { pw_byte(t->b, (uint8_t)(0xf0 | elem)); pw_varint(t->b, (uint64_t)n); }
}
/* A struct begins either as a field (id > 0) or as a list element (id 0). */
static void tc_begin(pw_thrift* t, int16_t id) {
    if (id) tc_field(t, id, TC_STRUCT);
    if (t->depth + 1 >= 16) { t->b->oom = true; return; }
    t->last[++t->depth] = 0;
}
static void tc_end(pw_thrift* t) { pw_byte(t->b, 0); if (t->depth > 0) t->depth--; }

/* ===== Output file with an I/O failure seam ===== */

typedef struct { FILE* fp; int64_t off; int err; } pw_out;

/* Failure seam: every I/O step of a write (each fwrite, then the flush,
 * close, sync re-open, fsync and rename) counts one; the nth fails with EIO
 * and its name is kept for tests to see which step they reached. */
#if defined(DEBUG)
static int64_t pw_fail_after = 0;   /* 0 = off; n = the nth step fails */
static const char* pw_fail_site = NULL;
void ray_parquet_test_write_fail_after(int64_t nth) { pw_fail_after = nth; pw_fail_site = NULL; }
const char* ray_parquet_test_write_fail_site(void) { return pw_fail_site; }
static bool pw_inject(const char* site) {
    if (pw_fail_after > 0 && --pw_fail_after == 0) { pw_fail_site = site; return true; }
    return false;
}
#else
#define pw_inject(site) false
#endif

static void pw_write(pw_out* o, const void* p, size_t n) {
    if (o->err || !n) return;
    if (pw_inject("write")) { o->err = EIO; return; }
    errno = 0;
    if (fwrite(p, 1, n, o->fp) != n) { o->err = errno ? errno : EIO; return; }
    o->off += (int64_t)n;
}

/* ===== Column descriptions and cell access ===== */

typedef struct {
    ray_t*      col;       /* borrowed from the table */
    const char* name; size_t name_len;
    int8_t      type;
    int32_t     physical;
    bool        utf8;      /* every non-null cell so far is valid UTF-8 */
    bool        too_long;  /* a cell does not fit a 4-byte BYTE_ARRAY length */
} pw_col;

typedef struct { int64_t offset, size, values; } pw_chunk;   /* per row group and column */

static bool pw_i64_null(int64_t v) { return v == INT64_MIN; }
static bool pw_f64_null(double v) { return v != v || isinf(v); }
static const char* pw_str_cell(ray_t* col, int64_t r, size_t* len) {
    size_t n = 0;
    const char* s = ray_str_vec_get(col, r, &n);
    if (!s) n = 0;
    *len = n;
    return s;
}

/* End row of the page that starts at `r`: at most `page` rows, and for byte
 * arrays about PW_PAGE_BYTES of PLAIN bytes, always at least one row. */
static int64_t pw_page_end(const pw_col* c, int64_t r, int64_t end, int64_t page) {
    int64_t lim = end - r < page ? end : r + page;
    if (c->type != RAY_STR) {
        int64_t fit = PW_PAGE_BYTES / 8;
        return lim - r > fit ? r + fit : lim;
    }
    size_t bytes = 0;
    int64_t i = r;
    for (; i < lim; i++) {
        size_t n; pw_str_cell(c->col, i, &n);
        size_t add = n ? n + 4 : 0;
        if (i > r && bytes + add > PW_PAGE_BYTES) break;
        bytes += add;
    }
    return i;
}

/* One DATA_PAGE (V1) body for rows [r0, r1): 4-byte length, then the
 * definition levels as the hybrid encoding, then the PLAIN values.  Levels
 * are one RLE run when no cell is null, else bit-packed groups of 8 (the last
 * padded with zeros, which readers stop short of). */
static void pw_page_body(pw_col* c, int64_t r0, int64_t r1, pw_buf* body, int64_t* nnull) {
    int64_t n = r1 - r0, nulls = 0;
    body->len = 0;
    size_t lvl_at = body->len;
    pw_le32(body, 0);                          /* level length, patched below */
    size_t lvl_start = body->len;
    /* count the nulls first: decides the level form */
    for (int64_t i = r0; i < r1; i++) {
        bool isnull;
        if (c->type == RAY_I64) isnull = pw_i64_null(((const int64_t*)ray_data(c->col))[i]);
        else if (c->type == RAY_F64) isnull = pw_f64_null(((const double*)ray_data(c->col))[i]);
        else { size_t len; pw_str_cell(c->col, i, &len); isnull = len == 0; }
        nulls += isnull;
    }
    if (nulls == 0) {
        pw_varint(body, (uint64_t)n << 1); pw_byte(body, 1);
    } else {
        int64_t groups = (n + 7) / 8;
        pw_varint(body, ((uint64_t)groups << 1) | 1);
        pw_reserve(body, (size_t)groups);
        if (body->oom) return;
        uint8_t* bits = body->p + body->len;
        memset(bits, 0, (size_t)groups);
        for (int64_t i = r0; i < r1; i++) {
            bool def;
            if (c->type == RAY_I64) def = !pw_i64_null(((const int64_t*)ray_data(c->col))[i]);
            else if (c->type == RAY_F64) def = !pw_f64_null(((const double*)ray_data(c->col))[i]);
            else { size_t len; pw_str_cell(c->col, i, &len); def = len != 0; }
            if (def) bits[(i - r0) >> 3] |= (uint8_t)(1u << ((i - r0) & 7));
        }
        body->len += (size_t)groups;
    }
    if (body->oom) return;
    uint32_t lvl_len = (uint32_t)(body->len - lvl_start);
    for (int k = 0; k < 4; k++) body->p[lvl_at + (size_t)k] = (uint8_t)(lvl_len >> (8*k));
    /* PLAIN values of the non-null cells */
    for (int64_t i = r0; i < r1 && !body->oom; i++) {
        if (c->type == RAY_I64) {
            int64_t v = ((const int64_t*)ray_data(c->col))[i];
            if (pw_i64_null(v)) continue;
            uint64_t u = (uint64_t)v; uint8_t x[8];
            for (int k = 0; k < 8; k++) x[k] = (uint8_t)(u >> (8*k));
            pw_put(body, x, 8);
        } else if (c->type == RAY_F64) {
            double v = ((const double*)ray_data(c->col))[i];
            if (pw_f64_null(v)) continue;
            uint64_t u; memcpy(&u, &v, 8); uint8_t x[8];
            for (int k = 0; k < 8; k++) x[k] = (uint8_t)(u >> (8*k));
            pw_put(body, x, 8);
        } else {
            size_t len; const char* s = pw_str_cell(c->col, i, &len);
            if (!len) continue;
            if (len > UINT32_MAX) { c->too_long = true; return; }
            if (c->utf8 && !ray_parquet_utf8_valid((const uint8_t*)s, len)) c->utf8 = false;
            pw_le32(body, (uint32_t)len); pw_put(body, s, len);
        }
    }
    *nnull = nulls;
}

static void pw_page_header(pw_buf* hdr, int32_t size, int32_t nvalues) {
    pw_thrift t = { .b = hdr };
    hdr->len = 0;
    tc_i32(&t, 1, PQ_DATA_PAGE);
    tc_i32(&t, 2, size);                 /* uncompressed_page_size */
    tc_i32(&t, 3, size);                 /* compressed_page_size */
    tc_begin(&t, 5);                     /* data_page_header */
    tc_i32(&t, 1, nvalues);              /* num_values, nulls included */
    tc_i32(&t, 2, PQE_PLAIN);
    tc_i32(&t, 3, PQE_RLE);              /* definition levels */
    tc_i32(&t, 4, PQE_RLE);              /* repetition levels (none: max level 0) */
    tc_end(&t);
    pw_byte(hdr, 0);                     /* PageHeader stop */
}

static void pw_footer(pw_buf* f, const pw_col* cols, int64_t ncols, const pw_chunk* chunks,
                      int64_t ngroups, int64_t nrows, int64_t group_rows) {
    pw_thrift t = { .b = f };
    tc_i32(&t, 1, 1);                                   /* version */
    tc_list(&t, 2, TC_STRUCT, ncols + 1);               /* schema */
    tc_begin(&t, 0);                                    /* root */
    tc_bin(&t, 4, "schema", 6);
    tc_i32(&t, 5, (int32_t)ncols);
    tc_end(&t);
    for (int64_t c = 0; c < ncols; c++) {
        bool str = cols[c].type == RAY_STR && cols[c].utf8;
        tc_begin(&t, 0);
        tc_i32(&t, 1, cols[c].physical);
        tc_i32(&t, 3, PQ_OPTIONAL);
        tc_bin(&t, 4, cols[c].name, cols[c].name_len);
        if (str) {
            tc_i32(&t, 6, PQ_CONVERTED_UTF8);
            tc_begin(&t, 10);                           /* logicalType */
            tc_begin(&t, 1);                            /* STRING */
            tc_end(&t);
            tc_end(&t);
        }
        tc_end(&t);
    }
    tc_i64(&t, 3, nrows);
    tc_list(&t, 4, TC_STRUCT, ngroups);
    for (int64_t g = 0; g < ngroups; g++) {
        int64_t g0 = g * group_rows, g1 = nrows - g0 < group_rows ? nrows : g0 + group_rows;
        int64_t bytes = 0;
        tc_begin(&t, 0);
        tc_list(&t, 1, TC_STRUCT, ncols);
        for (int64_t c = 0; c < ncols; c++) {
            const pw_chunk* ch = &chunks[g*ncols + c];
            bytes += ch->size;
            tc_begin(&t, 0);                            /* ColumnChunk */
            tc_i64(&t, 2, 0);                           /* file_offset (deprecated) */
            tc_begin(&t, 3);                            /* ColumnMetaData */
            tc_i32(&t, 1, cols[c].physical);
            tc_list(&t, 2, TC_I32, 2);
            pw_varint(f, tc_zz(PQE_PLAIN)); pw_varint(f, tc_zz(PQE_RLE));
            tc_list(&t, 3, TC_BINARY, 1);
            pw_varint(f, cols[c].name_len); pw_put(f, cols[c].name, cols[c].name_len);
            tc_i32(&t, 4, PQ_UNCOMPRESSED);
            tc_i64(&t, 5, ch->values);
            tc_i64(&t, 6, ch->size);
            tc_i64(&t, 7, ch->size);
            tc_i64(&t, 9, ch->offset);                  /* data_page_offset */
            tc_end(&t);
            tc_end(&t);
        }
        tc_i64(&t, 2, bytes);                           /* total_byte_size */
        tc_i64(&t, 3, g1 - g0);
        tc_i64(&t, 5, chunks[g*ncols].offset);          /* file_offset */
        tc_i64(&t, 6, bytes);                           /* total_compressed_size */
        if (g <= INT16_MAX) { tc_field(&t, 7, 4); pw_varint(f, tc_zz(g)); }   /* ordinal (i16) */
        tc_end(&t);
    }
    tc_bin(&t, 6, "rayforce", 8);                       /* created_by */
    pw_byte(f, 0);                                      /* FileMetaData stop */
}

/* ===== Entry point ===== */

static ray_t* pw_err_path(const char* code, const char* path, const char* why) {
    char pbuf[RAY_ERR_PATH_MAX + 1];
    return ray_error(code, ".parquet.write \"%s\": %s", ray_err_path(path, pbuf), why);
}

/* Create this call's temp file, `<path>.<pid>.<seq>.tmp`, exclusively: a name
 * that already exists (another writer's, or any file of the user's) is never
 * opened and the next sequence number is tried.  NULL with errno set on any
 * other failure; `tmp` then names nothing to remove. */
static _Atomic uint64_t pw_tmp_seq = 0;
static FILE* pw_create_tmp(const char* path, char* tmp, size_t cap) {
    for (int tries = 0; tries < 1000; tries++) {
        uint64_t seq = atomic_fetch_add(&pw_tmp_seq, 1);
        snprintf(tmp, cap, "%s.%lu.%llu.tmp", path, (unsigned long)pw_getpid(), (unsigned long long)seq);
        errno = 0;
        int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_BINARY | O_CLOEXEC, 0666);
        if (fd < 0) {
            if (errno == EEXIST) continue;
            return NULL;
        }
        FILE* fp = fdopen(fd, "wb");
        if (!fp) { int e = errno; close(fd); remove(tmp); errno = e; return NULL; }
        return fp;
    }
    errno = EEXIST;
    return NULL;
}

ray_t* ray_parquet_write(ray_t* table, const char* path, int64_t group_rows, int64_t page_rows) {
    if (!table || table->type != RAY_TABLE) return ray_error("type", ".parquet.write: expected a table");
    if (!path || !path[0]) return ray_error("type", ".parquet.write: path must be a nonempty string");
    if (group_rows < 1) return ray_error("domain", ".parquet.write: rows must be positive");
    if (page_rows < 1 || page_rows > PW_MAX_PAGE) return ray_error("domain", ".parquet.write: page must be 1..1048576");
    ray_t* bad = ray_table_validate_rectangular(table, ".parquet.write");
    if (bad) return bad;
    int64_t ncols = ray_table_ncols(table), nrows = ray_table_nrows(table);
    if (ncols <= 0) return ray_error("type", ".parquet.write: the table has no columns to write");
    if (ncols > INT32_MAX - 1) return ray_error("limit", ".parquet.write: too many columns");

    /* Resolve and check every column before anything is created. */
    pw_col* cols = ray_calloc_raw((size_t)ncols * sizeof(*cols));
    if (!cols) return ray_error("oom", NULL);
    ray_t* err = NULL;
    for (int64_t c = 0; c < ncols && !err; c++) {
        ray_t* nm = ray_sym_str(ray_table_col_name(table, c));
        cols[c].name = nm ? ray_str_ptr(nm) : NULL;
        cols[c].name_len = nm ? ray_str_len(nm) : 0;
        if (!cols[c].name || !cols[c].name_len) { err = ray_error("domain", ".parquet.write: column %lld has no name", (long long)c); break; }
        for (int64_t p = 0; p < c; p++)
            if (cols[p].name_len == cols[c].name_len && !memcmp(cols[p].name, cols[c].name, cols[c].name_len)) {
                err = ray_error("domain", ".parquet.write: column '%.*s' appears twice", (int)cols[c].name_len, cols[c].name);
                break;
            }
        if (err) break;
        ray_t* col = ray_table_col_idx(table, c);
        if (col && RAY_IS_ERR(col)) {
            ray_t* e = ray_error(ray_err_code(col), ".parquet.write: column '%.*s' could not be read", (int)cols[c].name_len, cols[c].name);
            ray_error_free(col); err = e; break;
        }
        if (!col) { err = ray_error("type", ".parquet.write: column '%.*s' could not be read", (int)cols[c].name_len, cols[c].name); break; }
        cols[c].col = col; cols[c].type = col->type; cols[c].utf8 = true;
        switch (col->type) {
        case RAY_I64: cols[c].physical = PQT_INT64; break;
        case RAY_F64: cols[c].physical = PQT_DOUBLE; break;
        case RAY_STR: cols[c].physical = PQT_BYTE_ARRAY; break;
        default:
            err = ray_error("type", ".parquet.write: column '%.*s' is %s; only I64, F64 and STR columns can be written",
                            (int)cols[c].name_len, cols[c].name, ray_type_name(col->type));
        }
        if (!err && col->len != nrows)
            err = ray_error("length", ".parquet.write: column '%.*s' has %lld rows, the table %lld",
                            (int)cols[c].name_len, cols[c].name, (long long)col->len, (long long)nrows);
    }
    if (err) { ray_free_raw(cols); return err; }

    size_t tmp_cap = strlen(path) + 64;
    char* tmp = ray_alloc_raw(tmp_cap);
    if (!tmp) { ray_free_raw(cols); return ray_error("oom", NULL); }
    int64_t ngroups = nrows ? (nrows - 1) / group_rows + 1 : 0;
    pw_chunk* chunks = NULL;
    if (ngroups && (uint64_t)ngroups > SIZE_MAX / sizeof(*chunks) / (uint64_t)ncols) { ray_free_raw(tmp); ray_free_raw(cols); return ray_error("oom", NULL); }
    if (ngroups && !(chunks = ray_alloc_raw((size_t)(ngroups*ncols) * sizeof(*chunks)))) { ray_free_raw(tmp); ray_free_raw(cols); return ray_error("oom", NULL); }

    pw_out o = { .fp = pw_create_tmp(path, tmp, tmp_cap) };
    if (!o.fp) {
        int e = errno;
        ray_free_raw(tmp); ray_free_raw(chunks); ray_free_raw(cols);
        return pw_err_path("io", path, strerror(e ? e : EIO));
    }
    pw_buf body = {0}, hdr = {0};
    const char* fail = NULL;   /* a reason that is not an OS error */
    pw_write(&o, "PAR1", 4);
    for (int64_t g = 0; g < ngroups && !o.err && !fail; g++) {
        int64_t g0 = g * group_rows, g1 = nrows - g0 < group_rows ? nrows : g0 + group_rows;
        for (int64_t c = 0; c < ncols && !o.err && !fail; c++) {
            pw_chunk* ch = &chunks[g*ncols + c];
            ch->offset = o.off; ch->values = g1 - g0;
            for (int64_t r = g0; r < g1 && !o.err && !fail;) {
                int64_t r1 = pw_page_end(&cols[c], r, g1, page_rows), nnull = 0;
                pw_page_body(&cols[c], r, r1, &body, &nnull);
                if (cols[c].too_long) { fail = "a STR cell is longer than 4 GiB"; break; }
                if (!body.oom && body.len > INT32_MAX) { fail = "a page is larger than 2 GiB"; break; }
                pw_page_header(&hdr, (int32_t)body.len, (int32_t)(r1 - r));
                if (body.oom || hdr.oom) { fail = "out of memory"; break; }
                pw_write(&o, hdr.p, hdr.len);
                pw_write(&o, body.p, body.len);
                r = r1;
            }
            ch->size = o.off - ch->offset;
        }
    }
    pw_free(&body); pw_free(&hdr);
    if (!o.err && !fail) {
        pw_buf foot = {0};
        pw_footer(&foot, cols, ncols, chunks, ngroups, nrows, group_rows);
        if (foot.oom || foot.len > UINT32_MAX) fail = "out of memory";
        else {
            pw_write(&o, foot.p, foot.len);
            uint8_t tail[8] = {(uint8_t)foot.len, (uint8_t)(foot.len>>8), (uint8_t)(foot.len>>16), (uint8_t)(foot.len>>24), 'P','A','R','1'};
            pw_write(&o, tail, 8);
        }
        pw_free(&foot);
    }
    ray_free_raw(chunks); ray_free_raw(cols);

    errno = 0;
    if (fflush(o.fp) != 0 && !o.err) o.err = errno ? errno : EIO;
    if (!o.err && !fail && pw_inject("flush")) o.err = EIO;
    errno = 0;
    if (fclose(o.fp) != 0 && !o.err) o.err = errno ? errno : EIO;
    if (!o.err && !fail && pw_inject("close")) o.err = EIO;
    ray_t* res = NULL;
    if (o.err || fail) {
        res = fail ? pw_err_path(strcmp(fail, "out of memory") ? "limit" : "oom", path, fail)
                   : pw_err_path("io", path, strerror(o.err));
        goto drop;
    }
    errno = 0;
    ray_fd_t fd = pw_inject("open") ? (errno = EIO, RAY_FD_INVALID)
                                    : ray_file_open(tmp, RAY_OPEN_READ | RAY_OPEN_WRITE);
    if (fd == RAY_FD_INVALID) { int e = errno; res = pw_err_path("io", path, strerror(e ? e : EIO)); goto drop; }
    errno = 0;
    ray_err_t se = ray_file_sync(fd);
    int sync_errno = errno;
    if (se == RAY_OK && pw_inject("sync")) { se = RAY_ERR_IO; sync_errno = EIO; }
    ray_file_close(fd);
    if (se != RAY_OK) { res = pw_err_path("io", path, strerror(sync_errno ? sync_errno : EIO)); goto drop; }
    errno = 0;
    if (pw_inject("rename") ? (errno = EIO, true) : ray_file_rename(tmp, path) != RAY_OK) {
        int e = errno;
        res = pw_err_path("io", path, strerror(e ? e : EIO));
        goto drop;
    }
    ray_free_raw(tmp);
    /* The rename is published; make it survive a crash.  A failure here is
     * reported, though the new file is already in place. */
    if (ray_file_sync_dir(path) != RAY_OK)
        return pw_err_path("io", path, "written and renamed into place, but the directory sync failed");
    return ray_i64(nrows);
drop:
    remove(tmp);   /* ours alone: created with O_EXCL above */
    ray_free_raw(tmp);
    return res;
}

/* (.parquet.write table path [options]) with options {rows: n page: n}. */
ray_t* ray_parquet_write_fn(ray_t** args, int64_t n) {
#ifdef RAY_FUZZING
    (void)args; (void)n;
    return ray_error("restricted", ".parquet.write disabled under fuzzing");
#endif
    if (n != 2 && n != 3) return ray_error("arity", ".parquet.write: table path [options]");
    if (!args[0] || args[0]->type != RAY_TABLE)
        return ray_error("type", ".parquet.write: first argument must be a table, got %s", ray_type_name(args[0] ? args[0]->type : RAY_NULL));
    ray_t* p = args[1];
    const char* path = p && p->type == -RAY_STR ? ray_str_ptr(p) : NULL;
    if (!path || !ray_str_len(p) || memchr(path, 0, ray_str_len(p)))
        return ray_error("type", ".parquet.write: path must be a nonempty string");
    int64_t group_rows = PW_DEFAULT_ROWS, page_rows = PW_DEFAULT_PAGE;
    if (n == 3) {
        ray_t* opts = args[2];
        ray_t* keys = opts && opts->type == RAY_DICT ? ray_dict_keys(opts) : NULL;
        if (!keys || keys->type != RAY_SYM) return ray_error("type", ".parquet.write: options must be {rows: n page: n}");
        for (int64_t i = 0; i < keys->len; i++) {
            ray_t* k = ray_sym_vec_cell(keys, i);
            const char* ks = k ? ray_str_ptr(k) : NULL;
            bool rows = ks && !strcmp(ks, "rows"), page = ks && !strcmp(ks, "page");
            if (!rows && !page) return ray_error("domain", ".parquet.write: unknown option; expected rows or page");
            ray_t* key = ray_sym(ray_sym_intern(ks, strlen(ks)));
            if (!key || RAY_IS_ERR(key)) return key ? key : ray_error("oom", NULL);
            ray_t* v = ray_dict_get(opts, key); ray_release(key);
            if (v && RAY_IS_ERR(v)) return v;
            if (!v || v->type != -RAY_I64 || v->i64 < 1) {
                if (v) ray_release(v);
                return ray_error("domain", ".parquet.write: %s must be a positive integer", ks);
            }
            if (rows) group_rows = v->i64; else page_rows = v->i64;
            ray_release(v);
        }
    }
    return ray_parquet_write(args[0], path, group_rows, page_rows);
}
