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

/* ============================================================================
 * csv.c — Fast parallel CSV reader
 *
 * Design:
 *   1. mmap for zero-copy file access
 *   2. memchr-based newline scan for row offset discovery
 *   3. Single-pass: sample-based type inference, then parallel value parsing
 *   4. Inline integer/float parsers (bypass strtoll/strtod overhead)
 *   5. Parallel row parsing via ray_pool_dispatch
 *   6. Per-worker local sym tables, merged post-parse on main thread
 * ============================================================================ */

#if defined(__linux__)
  #define _GNU_SOURCE
#endif

#include "core/termesc.h"   /* paths and column names in traces printed escaped (#1935) */
#include "table/dict.h"
#include "core/timespan.h"
#include "csv.h"
#include "mem/heap.h"
#include "mem/sys.h"
#include "core/numparse.h"
#include "core/pool.h"
#include "core/profile.h"   /* ray_profile_now_ns: RAY_CSV_TRACE phase stamps */
#include "core/platform.h"   /* ray_vm_map_fd_ro / ray_vm_unmap_file (tracked) */
#include "lang/format.h"
#include "ops/hash.h"
#include "ops/idxop.h"      /* ray_index_payload */
#include "store/col.h"
#include "store/fileio.h"
#include "store/splay.h"
#include "store/stream.h"
#include "table/sym.h"
#include "table/domain.h"
#include "vec/str.h"
#include "vec/vec.h"

#include <inttypes.h>
#include <math.h>
#include <stdarg.h>

#include <string.h>
#include <errno.h>
#include "core/errpath.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <fcntl.h>
#ifndef RAY_OS_WINDOWS
#include <unistd.h>
#include <sys/mman.h>
#endif
#if defined(__GNUC__) && defined(__AVX2__)
#include <immintrin.h>
#elif defined(__GNUC__) && defined(__SSE2__)
#include <emmintrin.h>
#endif

/* --------------------------------------------------------------------------
 * Constants
 * -------------------------------------------------------------------------- */

#define CSV_MAX_COLS      256
#define CSV_SAMPLE_ROWS   4096
#define CSV_STR_DISTINCT_MIN 256
#define CSV_PART_ROWS_DEFAULT 1000000

/* --------------------------------------------------------------------------
 * Whole-load progress axis.
 *
 * A CSV load is four phases that each traverse the file once, so no single
 * counter (rows, morsels, dispatched elements) describes the load as a whole
 * and every per-dispatch bar restarts at zero.  The honest shared metric is
 * BYTES OF INPUT, and each phase owns a fixed slice of that axis, weighted by
 * its measured cost.  Measured on an 8.1 GB / 10M-row / 105-column load with
 * the parallel scan, per-column finalize and no load-time index attach:
 * row-offset scan 4.34 s, parse 6.68 s, finalize (str fill + sym intern)
 * 4.60 s, tail (sym max/narrow, table build) 0.58 s of 16.2 s.  Rounded to
 * 27 / 41 / 32, the tail riding in the finalize slice.  The mix shifts with
 * column types and core count, so these are pacing estimates — nothing
 * depends on them for correctness.
 * -------------------------------------------------------------------------- */
#define CSV_PROG_PCT_SCAN   27
#define CSV_PROG_PCT_PARSE  41

/* Byte position of `pct` percent along a file-sized axis. */
static inline uint64_t csv_prog_at(size_t file_size, unsigned pct) {
    return (uint64_t)((double)file_size * (double)pct / 100.0);
}

/* --------------------------------------------------------------------------
 * mmap flags
 * -------------------------------------------------------------------------- */

#ifndef RAY_OS_WINDOWS
#define MMAP_FLAGS MAP_PRIVATE
#endif

/* --------------------------------------------------------------------------
 * Scratch memory helpers (same pattern as exec.c).
 * Uses ray_alloc/ray_free (buddy allocator) instead of malloc/free.
 * -------------------------------------------------------------------------- */

static inline void* scratch_alloc(ray_t** hdr_out, size_t nbytes) {
    ray_t* h = ray_alloc(nbytes);
    if (!h) { *hdr_out = NULL; return NULL; }
    *hdr_out = h;
    return ray_data(h);
}

static inline void* scratch_realloc(ray_t** hdr_out, size_t old_bytes, size_t new_bytes) {
    ray_t* old_h = *hdr_out;
    ray_t* new_h = ray_alloc(new_bytes);
    if (!new_h) return NULL;
    void* new_p = ray_data(new_h);
    if (old_h) {
        memcpy(new_p, ray_data(old_h), old_bytes < new_bytes ? old_bytes : new_bytes);
        ray_free(old_h);
    }
    *hdr_out = new_h;
    return new_p;
}

static inline void* scratch_calloc(ray_t** hdr_out, size_t nbytes) {
    ray_t* h = ray_alloc_zeroed_query(nbytes);
    if (!h) { *hdr_out = NULL; return NULL; }
    *hdr_out = h;
    return ray_data(h);
}

static inline void scratch_free(ray_t* hdr) {
    if (hdr) ray_free(hdr);
}

/* Hash uses wyhash from ops/hash.h (ray_hash_bytes) — much faster than FNV-1a
 * for short strings typical in CSV columns. */

/* String reference — raw pointer into mmap'd buffer + length.
 * Used during parse phase; interned into sym table after parse. */
typedef struct {
    const char* ptr;
    uint32_t    len;
    uint32_t    hash;   /* ray_hash_bytes of the field; filled for SYM columns */
} csv_strref_t;

RAY_INLINE const char* scan_field(const char* p, const char* buf_end,
                                  char delimiter,
                                  const char** out, size_t* out_len,
                                  char* esc_buf, char** dyn_esc);

/* --------------------------------------------------------------------------
 * Type inference
 * -------------------------------------------------------------------------- */

/* csv_type_t enum (incl. CSV_TYPE_AUTO) is defined in csv.h */

/* Narrowest integer width holding [min,max], with I16 as the floor.
 * U8 renders as hex (e.g. 0x1b) and BOOL renders in bool form, so INT
 * columns — which are decimal integers — must never resolve narrower than
 * I16.  Nullable columns use a signed sentinel (NULL_Iw == INT_MIN for that
 * width); data values equal to the sentinel force widening to the next tier.
 * min>max means no finite values (empty/all-null) -> safe I64. */
csv_type_t csv_resolve_int_width(int64_t min, int64_t max, bool has_null) {
    if (min > max) return CSV_TYPE_I64;          /* empty/all-null — safe default */
    if (has_null) {
        if (min > NULL_I16 && max <= INT16_MAX) return CSV_TYPE_I16;
        if (min > NULL_I32 && max <= INT32_MAX) return CSV_TYPE_I32;
        return CSV_TYPE_I64;
    }
    if (min >= INT16_MIN && max <= INT16_MAX) return CSV_TYPE_I16;
    if (min >= INT32_MIN && max <= INT32_MAX) return CSV_TYPE_I32;
    return CSV_TYPE_I64;
}

RAY_INLINE int32_t fast_date(const char* p, size_t len, bool* is_null);
RAY_INLINE int32_t fast_time(const char* p, size_t len, bool* is_null);
RAY_INLINE int64_t fast_timestamp(const char* p, size_t len, bool* is_null);

static csv_type_t detect_type(const char* f, size_t len) {
    if (len == 0) return CSV_TYPE_UNKNOWN;

    /* Common null sentinel strings → UNKNOWN (will become NULL) */
    if ((len == 3 && (memcmp(f, "N/A", 3) == 0 || memcmp(f, "n/a", 3) == 0)) ||
        (len == 2 && (memcmp(f, "NA", 2) == 0 || memcmp(f, "na", 2) == 0)) ||
        (len == 4 && (memcmp(f, "null", 4) == 0 || memcmp(f, "NULL", 4) == 0 ||
                      memcmp(f, "None", 4) == 0 || memcmp(f, "none", 4) == 0)) ||
        (len == 1 && f[0] == '.'))  /* bare dot — not a valid value */
        return CSV_TYPE_UNKNOWN;

    /* NaN/Inf literals → float */
    if (len == 3) {
        if ((f[0]=='n'||f[0]=='N') && (f[1]=='a'||f[1]=='A') && (f[2]=='n'||f[2]=='N'))
            return CSV_TYPE_F64;
        if ((f[0]=='i'||f[0]=='I') && (f[1]=='n'||f[1]=='N') && (f[2]=='f'||f[2]=='F'))
            return CSV_TYPE_F64;
    }
    if ((len == 4 && (f[0]=='+' || f[0]=='-')) &&
        (f[1]=='i'||f[1]=='I') && (f[2]=='n'||f[2]=='N') && (f[3]=='f'||f[3]=='F'))
        return CSV_TYPE_F64;

    /* Boolean */
    if ((len == 4 && memcmp(f, "true", 4) == 0) ||
        (len == 5 && memcmp(f, "false", 5) == 0) ||
        (len == 4 && memcmp(f, "TRUE", 4) == 0) ||
        (len == 5 && memcmp(f, "FALSE", 5) == 0))
        return CSV_TYPE_BOOL;

    /* Numeric scan */
    const char* p = f;
    const char* end = f + len;
    if (*p == '-' || *p == '+') p++;
    bool has_dot = false, has_e = false, has_digit = false;
    while (p < end) {
        unsigned char c = (unsigned char)*p;
        if (c >= '0' && c <= '9') { has_digit = true; p++; continue; }
        if (c == '.' && !has_dot) { has_dot = true; p++; continue; }
        if ((c == 'e' || c == 'E') && !has_e) {
            has_e = true; p++;
            if (p < end && (*p == '-' || *p == '+')) p++;
            continue;
        }
        break;
    }
    if (p == end && has_digit) {
        if (!has_dot && !has_e) {
            /* an integer past I64's range is a float, not an I64 that
             * would read it as null; only a cell of 19 or more bytes can be */
            int64_t v;
            if (RAY_UNLIKELY(len >= 19) && ray_parse_i64(f, len, &v) != len)
                return CSV_TYPE_F64;
            return CSV_TYPE_I64;
        }
        return CSV_TYPE_F64;
    }

    /* Temporal inference must share the strict full-consumption grammar used
     * by typed ingest.  Prefix-only checks would infer TIME/TIMESTAMP for
     * malformed cells like "12:34:56 EST" or "2024-01-02 01:02:03 UTC", then
     * the strict row parser would silently null the entire inferred column. */
    bool temporal_null = true;
    if (len >= 19) {
        (void)fast_timestamp(f, len, &temporal_null);
        if (!temporal_null) return CSV_TYPE_TIMESTAMP;
    }
    (void)fast_time(f, len, &temporal_null);
    if (!temporal_null) return CSV_TYPE_TIME;
    if (len == 10) {
        (void)fast_date(f, len, &temporal_null);
        if (!temporal_null) return CSV_TYPE_DATE;
    }

    return CSV_TYPE_STR;
}

static csv_type_t promote_csv_type(csv_type_t cur, csv_type_t obs) {
    if (cur == CSV_TYPE_UNKNOWN) return obs;
    if (obs == CSV_TYPE_UNKNOWN) return cur;
    if (cur == obs) return cur;
    if (cur == CSV_TYPE_STR || obs == CSV_TYPE_STR) return CSV_TYPE_STR;
    /* DATE + TIMESTAMP → TIMESTAMP */
    if ((cur == CSV_TYPE_DATE && obs == CSV_TYPE_TIMESTAMP) ||
        (cur == CSV_TYPE_TIMESTAMP && obs == CSV_TYPE_DATE))
        return CSV_TYPE_TIMESTAMP;
    /* Numeric promotion: BOOL ⊂ I64 ⊂ F64 (enum values 1 < 2 < 3) */
    if (cur <= CSV_TYPE_F64 && obs <= CSV_TYPE_F64) {
        if (cur == CSV_TYPE_F64 || obs == CSV_TYPE_F64) return CSV_TYPE_F64;
        if (cur == CSV_TYPE_I64 || obs == CSV_TYPE_I64) return CSV_TYPE_I64;
        return cur;
    }
    /* All other mixed types (e.g. DATE+I64, TIME+BOOL) → STR */
    return CSV_TYPE_STR;
}

static void csv_cardinality_note(uint32_t* hashes, uint16_t* lens,
                                 uint16_t* distinct, uint16_t* non_null,
                                 int col, const char* fld, size_t flen) {
    if (flen == 0) return;
    size_t base = (size_t)col * CSV_SAMPLE_ROWS;
    uint32_t h = (uint32_t)ray_hash_bytes(fld, flen);
    uint16_t l = flen > UINT16_MAX ? UINT16_MAX : (uint16_t)flen;
    for (uint16_t i = 0; i < distinct[col]; i++) {
        if (hashes[base + i] == h && lens[base + i] == l) {
            non_null[col]++;
            return;
        }
    }
    if (distinct[col] < CSV_SAMPLE_ROWS) {
        hashes[base + distinct[col]] = h;
        lens[base + distinct[col]] = l;
        distinct[col]++;
    }
    non_null[col]++;
}

static int64_t fast_timespan(const char* field, size_t len, bool* is_null) {
    char text[128];
    size_t used = 0;
    int64_t value = NULL_I64;
    *is_null = true;
    if (len >= sizeof(text)) return value;
    memcpy(text, field, len);
    text[len] = 0;
    if (ray_parse_timespan(text, &used, &value) && used == len)
        *is_null = value == NULL_I64;
    return *is_null ? NULL_I64 : value;
}

static int8_t csv_resolve_inferred_type(csv_type_t t,
                                        uint16_t distinct,
                                        uint16_t non_null) {
    switch (t) {
        case CSV_TYPE_BOOL:      return RAY_BOOL;
        case CSV_TYPE_I64:       return RAY_I64;
        case CSV_TYPE_F64:       return RAY_F64;
        case CSV_TYPE_DATE:      return RAY_DATE;
        case CSV_TYPE_TIME:      return RAY_TIME;
        case CSV_TYPE_TIMESPAN: return RAY_TIMESPAN;
        case CSV_TYPE_TIMESTAMP: return RAY_TIMESTAMP;
        case CSV_TYPE_GUID:      return RAY_GUID;
        case CSV_TYPE_STR:
            return (distinct >= CSV_STR_DISTINCT_MIN ||
                    (non_null >= 64 &&
                     (uint32_t)distinct * 100u >= (uint32_t)non_null * 80u))
                ? RAY_STR : RAY_SYM;
        default:
            return RAY_SYM;
    }
}

static bool csv_infer_types_from_offsets(const char* buf, const char* buf_end,
                                         const int64_t* row_offsets,
                                         int64_t n_rows, int ncols,
                                         char delimiter, char* esc_buf,
                                         int8_t* resolved_types) {
    csv_type_t col_types[CSV_MAX_COLS];
    memset(col_types, 0, (size_t)ncols * sizeof(csv_type_t));

    ray_t *hash_hdr = NULL, *lens_hdr = NULL;
    uint32_t* text_hashes = (uint32_t*)scratch_calloc(&hash_hdr,
        (size_t)ncols * CSV_SAMPLE_ROWS * sizeof(uint32_t));
    uint16_t* text_lens = (uint16_t*)scratch_calloc(&lens_hdr,
        (size_t)ncols * CSV_SAMPLE_ROWS * sizeof(uint16_t));
    uint16_t text_distinct[CSV_MAX_COLS] = {0};
    uint16_t text_non_null[CSV_MAX_COLS] = {0};

    if (!text_hashes || !text_lens) {
        scratch_free(hash_hdr);
        scratch_free(lens_hdr);
        return false;
    }

    int64_t sample_n = n_rows < CSV_SAMPLE_ROWS ? n_rows : CSV_SAMPLE_ROWS;
    for (int64_t si = 0; si < sample_n; si++) {
        int64_t r = si;
        if (sample_n > 1 && sample_n < n_rows)
            r = (si * (n_rows - 1)) / (sample_n - 1);
        const char* rp = buf + row_offsets[r];
        for (int c = 0; c < ncols; c++) {
            const char* fld;
            size_t flen;
            char* dyn_esc = NULL;
            rp = scan_field(rp, buf_end, delimiter, &fld, &flen, esc_buf, &dyn_esc);
            csv_type_t t = detect_type(fld, flen);
            if (t == CSV_TYPE_STR)
                csv_cardinality_note(text_hashes, text_lens,
                                     text_distinct, text_non_null,
                                     c, fld, flen);
            if (dyn_esc) ray_sys_free(dyn_esc);
            col_types[c] = promote_csv_type(col_types[c], t);
        }
    }

    for (int c = 0; c < ncols; c++)
        resolved_types[c] = csv_resolve_inferred_type(
            col_types[c], text_distinct[c], text_non_null[c]);

    scratch_free(hash_hdr);
    scratch_free(lens_hdr);
    return true;
}

/* --------------------------------------------------------------------------
 * Zero-copy field scanner
 *
 * Returns pointer past the field's trailing delimiter (or at newline/end).
 * Sets *out and *out_len to the field content. For unquoted fields, *out
 * points directly into the mmap buffer. For quoted fields with escaped
 * quotes, content is unescaped into esc_buf.
 * -------------------------------------------------------------------------- */

static const char* scan_field_quoted(const char* p, const char* buf_end,
                                     char delim,
                                     const char** out, size_t* out_len,
                                     char* esc_buf, char** dyn_esc) {
    p++; /* skip opening quote */
    const char* fld_start = p;
    bool has_escape = false;

    while (p < buf_end) {
        if (*p == '"') {
            if (p + 1 < buf_end && *(p + 1) == '"') {
                has_escape = true;
                p += 2;
            } else {
                break; /* closing quote */
            }
        } else {
            p++;
        }
    }
    size_t raw_len = (size_t)(p - fld_start);
    if (p < buf_end && *p == '"') p++; /* skip closing quote */

    if (has_escape) {
        /* raw_len >= output length (quotes are collapsed); no overflow. */
        char* dest = esc_buf;
        if (RAY_UNLIKELY(raw_len > 8192)) {
            /* Field too large for stack buffer — dynamically allocate */
            dest = (char*)ray_sys_alloc(raw_len);
            if (!dest) {
                /* OOM: fall back to raw (quotes remain) */
                *out = fld_start;
                *out_len = raw_len;
                goto advance;
            }
            *dyn_esc = dest;
        }
        size_t olen = 0;
        for (const char* s = fld_start; s < fld_start + raw_len; s++) {
            if (*s == '"' && s + 1 < fld_start + raw_len && *(s + 1) == '"') {
                dest[olen++] = '"';
                s++;
            } else {
                dest[olen++] = *s;
            }
        }
        *out = dest;
        *out_len = olen;
    } else {
        *out = fld_start;
        *out_len = raw_len;
    }

advance:
    /* Advance past delimiter */
    if (p < buf_end && *p == delim) p++;
    /* Don't advance past newline — caller handles row boundaries */
    return p;
}

RAY_INLINE const char* scan_field(const char* p, const char* buf_end,
                                  char delim,
                                  const char** out, size_t* out_len,
                                  char* esc_buf, char** dyn_esc) {
    if (RAY_UNLIKELY(p >= buf_end)) {
        *out = p;
        *out_len = 0;
        return p;
    }

    if (RAY_LIKELY(*p != '"')) {
        /* Unquoted field — fast path */
        const char* s = p;
        while (p < buf_end && *p != delim && *p != '\n' && *p != '\r') p++;
        *out = s;
        *out_len = (size_t)(p - s);
        if (p < buf_end && *p == delim) return p + 1;
        return p;
    }

    return scan_field_quoted(p, buf_end, delim, out, out_len, esc_buf, dyn_esc);
}

/* --------------------------------------------------------------------------
 * Numeric field parsers — thin wrappers over core/numparse with the
 * CSV semantics that the *entire* field must be consumed; otherwise
 * the cell is null.
 * -------------------------------------------------------------------------- */

RAY_INLINE int64_t fast_i64(const char* p, size_t len, bool* is_null) {
    int64_t v = 0;
    size_t n = ray_parse_i64(p, len, &v);
    *is_null = (n == 0 || n != len);
    return *is_null ? 0 : v;
}

/* fast_i64 without zeroing a null cell's value: an I16 or I32 column
 * stores its null for such a cell whatever the value, and tests the value
 * against its range after the store */
RAY_INLINE int64_t fast_i64_raw(const char* p, size_t len, bool* is_null) {
    int64_t v = 0;
    size_t n = ray_parse_i64_value(p, len, &v);
    *is_null = (n == 0 || n != len);
    return v;
}

/* The default parse's I64: the minimum, the type's null, reads as that null
 * (and marks the column as having nulls); fast_i64 keeps it a value, for the
 * strict parse to name */
RAY_INLINE int64_t fast_i64_lenient(const char* p, size_t len, bool* is_null) {
    int64_t v = 0;
    size_t n = ray_parse_i64_value(p, len, &v);
    *is_null = (n == 0 || n != len);
    return *is_null ? 0 : v;
}

RAY_INLINE double fast_f64(const char* p, size_t len, bool* is_null) {
    double v = 0.0;
    size_t n = ray_parse_f64(p, len, &v);
    /* STAGE 2 (single-null float model): ray_parse_f64 already canonicalizes
     * any non-finite parse ("inf"/"nan"/"1e400") to NULL_F64 (0Nf).  Treat
     * an unparseable cell OR a canonical 0Nf as null so the column's
     * HAS_NULLS / null bitmap is marked the same way as a blank cell — the
     * F64 domain is {finite} ∪ {0Nf}, and a 0Nf row reads as nil?.
     * `v != v` is the model's null test (true only for the NaN-bit 0Nf). */
    *is_null = (n == 0 || n != len || v != v);
    return *is_null ? NULL_F64 : v;
}

/* --------------------------------------------------------------------------
 * Fast inline date/time parsers
 *
 * DATE:      YYYY-MM-DD        → int32_t  (days since 2000-01-01)
 * TIME:      HH:MM:SS[.fff]    → int32_t  (milliseconds since midnight)
 * TIMESTAMP: YYYY-MM-DD{T| }HH:MM:SS[.ffffff] → int64_t (µs since 2000-01-01)
 *
 * Uses Howard Hinnant's civil-calendar algorithm (public domain) for the
 * date→days conversion — O(1), no tables, no branches.
 * -------------------------------------------------------------------------- */

RAY_INLINE int32_t civil_to_days(int y, int m, int d) {
    /* Shift Jan/Feb to months 10/11 of the previous year */
    if (m <= 2) { y--; m += 9; } else { m -= 3; }
    int era = (y >= 0 ? y : y - 399) / 400;
    int yoe = y - era * 400;
    int doy = (153 * m + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int32_t)(era * 146097 + doe - 719468 - 10957);
}

/* Strict date parser: exactly 10 chars, either YYYY-MM-DD (CSV writer output)
 * or YYYY.MM.DD (Rayfall display form), with matching separators at offsets
 * 4/7 and digits in every field.  Reject malformed separators or trailing
 * garbage (e.g. "2024/01/02", "2024x01x02", "2024-01-02junk") as null instead
 * of silently coercing them to a bogus date.  fast_timestamp() reuses this on
 * the leading date (passing len 10). */
RAY_INLINE int32_t fast_date(const char* p, size_t len, bool* is_null) {
    bool sep_ok = len == 10 && (p[4] == '-' || p[4] == '.') && p[7] == p[4];
    if (RAY_UNLIKELY(!sep_ok)) { *is_null = true; return 0; }
    if (RAY_UNLIKELY((unsigned)(p[0]-'0') > 9u || (unsigned)(p[1]-'0') > 9u ||
                     (unsigned)(p[2]-'0') > 9u || (unsigned)(p[3]-'0') > 9u ||
                     (unsigned)(p[5]-'0') > 9u || (unsigned)(p[6]-'0') > 9u ||
                     (unsigned)(p[8]-'0') > 9u || (unsigned)(p[9]-'0') > 9u)) {
        *is_null = true; return 0;
    }
    *is_null = false;
    int y = (p[0]-'0')*1000 + (p[1]-'0')*100 + (p[2]-'0')*10 + (p[3]-'0');
    int m = (p[5]-'0')*10 + (p[6]-'0');
    int d = (p[8]-'0')*10 + (p[9]-'0');
    /* Reject impossible months (this also guards the md[] index below) and
     * days.  A blanket d<=31 check let calendar-impossible dates like
     * "2024-02-31" or "2024-04-31" through; civil_to_days() then normalized
     * them into a *different* real day (2024-02-31 -> 2024.03.02), silently
     * corrupting the value instead of nulling it.  Validate the day against
     * the actual length of that (leap-aware) month, mirroring the strict DATE
     * string cast in ray_cast_fn() (src/ops/builtins.c). */
    if (RAY_UNLIKELY(m < 1 || m > 12 || d < 1)) { *is_null = true; return 0; }
    static const int md[] = {0,31,28,31,30,31,30,31,31,30,31,30,31};
    int leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
    if (RAY_UNLIKELY(d > md[m] + (m == 2 && leap ? 1 : 0))) { *is_null = true; return 0; }
    return civil_to_days(y, m, d);
}

/* TIME → int32_t milliseconds since midnight.
 *
 * RAY_TIME is a *signed* ms-of-day, and csv_write_time renders a negative
 * or >=24h duration verbatim — a leading '-' plus an unbounded hour field
 * (e.g. "-00:00:01", "25:00:00") rather than wrapping modulo a day.  Parse
 * that same shape back so .csv.write -> .csv.read [TIME] round-trips: an
 * optional sign, a variable-width hour field (NOT capped at 23), then ":MM:SS"
 * with an optional fractional part.  The ':' separators and the MM/SS/fraction
 * digits ARE validated and the field must be fully consumed, so malformed
 * separators or trailing garbage (e.g. "12-34-56", "12:34:56xyz") are rejected
 * as null rather than silently coerced.  A magnitude that overflows int32
 * milliseconds is likewise rejected as null. */
/* min_null: the minimum, -596:31:23.648, the type's null, reads as null
 * (the default parse); without it the value is returned, for the sampler
 * and for the strict parse to name */
RAY_INLINE int32_t fast_time_impl(const char* p, size_t len, bool* is_null, bool min_null) {
    *is_null = false;
    size_t  o    = 0;
    int64_t sign = 1;
    if (len > 0 && p[0] == '-') { sign = -1; o = 1; }
    /* Variable-width hour field: >=1 digit, capped so the int64 accumulator
     * below cannot overflow before the range check. */
    int64_t h  = 0;
    size_t  hd = o;
    while (hd < len && (unsigned)(p[hd] - '0') <= 9u) {
        h = h * 10 + (p[hd] - '0');
        if (RAY_UNLIKELY(++hd - o > 7)) { *is_null = true; return 0; }
    }
    size_t w = hd - o;                        /* hour digit count */
    /* Need the hour field plus ":MM:SS" (6 more chars), with ':' separators
     * and digit MM/SS fields. */
    if (RAY_UNLIKELY(w == 0 || o + w + 6 > len)) { *is_null = true; return 0; }
    if (RAY_UNLIKELY(p[o+w] != ':' || p[o+w+3] != ':')) { *is_null = true; return 0; }
    if (RAY_UNLIKELY((unsigned)(p[o+w+1]-'0') > 9u || (unsigned)(p[o+w+2]-'0') > 9u ||
                     (unsigned)(p[o+w+4]-'0') > 9u || (unsigned)(p[o+w+5]-'0') > 9u)) {
        *is_null = true; return 0;
    }
    int mi = (p[o+w+1]-'0')*10 + (p[o+w+2]-'0');
    int s  = (p[o+w+4]-'0')*10 + (p[o+w+5]-'0');
    if (RAY_UNLIKELY(mi > 59 || s > 59)) { *is_null = true; return 0; }
    int64_t ms = h * 3600000 + (int64_t)mi * 60000 + (int64_t)s * 1000;
    /* Fractional seconds → milliseconds.  '.' must be followed by >=1 digit;
     * only the first 3 contribute, but any further digits are consumed so the
     * full-consumption check below still rejects non-digit trailing garbage. */
    size_t i = o + w + 6;
    if (i < len) {
        if (RAY_UNLIKELY(p[i] != '.')) { *is_null = true; return 0; }
        i++;
        int frac = 0, digits = 0;
        for (; i < len && (unsigned)(p[i]-'0') <= 9u; i++) {
            if (digits < 3) { frac = frac * 10 + (p[i] - '0'); digits++; }
        }
        if (RAY_UNLIKELY(digits == 0 || i != len)) { *is_null = true; return 0; }
        while (digits < 3) { frac *= 10; digits++; }
        ms += frac;
    }
    ms *= sign;
    if (RAY_UNLIKELY(ms > INT32_MAX || ms < (int64_t)INT32_MIN + min_null)) { *is_null = true; return 0; }
    return (int32_t)ms;
}

RAY_INLINE int32_t fast_time(const char* p, size_t len, bool* is_null) {
    return fast_time_impl(p, len, is_null, false);
}

RAY_INLINE int32_t fast_time_lenient(const char* p, size_t len, bool* is_null) {
    return fast_time_impl(p, len, is_null, true);
}

/* Timestamp time component → int64_t nanoseconds.
 * RAY_TIMESTAMP is nanoseconds since 2000-01-01 (matching
 * src/lang/format.c:ts_to_parts and csv_write_timestamp).  Accept up
 * to 9 fractional digits; shorter fractions are right-padded with
 * zeros, longer ones are truncated. */
RAY_INLINE int64_t fast_time_ns(const char* p, size_t len, bool* is_null, size_t* consumed) {
    if (RAY_UNLIKELY(len < 8 || p[2] != ':' || p[5] != ':')) { *is_null = true; return 0; }
    if (RAY_UNLIKELY((unsigned)(p[0]-'0') > 9u || (unsigned)(p[1]-'0') > 9u ||
                     (unsigned)(p[3]-'0') > 9u || (unsigned)(p[4]-'0') > 9u ||
                     (unsigned)(p[6]-'0') > 9u || (unsigned)(p[7]-'0') > 9u)) {
        *is_null = true; return 0;
    }
    *is_null = false;
    int h  = (p[0]-'0')*10 + (p[1]-'0');
    int mi = (p[3]-'0')*10 + (p[4]-'0');
    int s  = (p[6]-'0')*10 + (p[7]-'0');
    if (RAY_UNLIKELY(h > 23 || mi > 59 || s > 59)) { *is_null = true; return 0; }
    int64_t ns = (int64_t)h * 3600000000000LL + (int64_t)mi * 60000000000LL +
                 (int64_t)s * 1000000000LL;
    size_t used = 8;
    if (len > 8 && p[8] == '.') {
        int64_t frac = 0;
        int digits = 0;
        size_t i = 9;
        /* First 9 fractional digits contribute; consume any further digits so
         * the caller's full-consumption check still rejects trailing garbage. */
        for (; i < len && (unsigned)(p[i]-'0') <= 9u; i++) {
            if (digits < 9) { frac = frac * 10 + (int64_t)(p[i] - '0'); digits++; }
        }
        if (RAY_UNLIKELY(digits == 0)) { *is_null = true; return 0; }
        while (digits < 9) { frac *= 10; digits++; }
        ns += frac;
        used = i;  /* index of the first char past the fractional seconds */
    }
    if (consumed) *consumed = used;
    return ns;
}

/* Parse a trailing ISO-8601 UTC offset at p: 'Z'/'z' (== UTC) or
 * (+|-)HH[[:]MM].  On success sets *out_ns to the signed offset in
 * nanoseconds (to be SUBTRACTED from the local wall-clock value to get
 * UTC), reports the number of bytes consumed in *consumed, and returns
 * true.  Returns false if the suffix is not a recognized offset; the
 * caller treats that (and any unconsumed trailing bytes) as malformed. */
RAY_INLINE bool parse_tz_offset(const char* p, size_t len, int64_t* out_ns, size_t* consumed) {
    if (len == 0) return false;
    if (p[0] == 'Z' || p[0] == 'z') { *out_ns = 0; if (consumed) *consumed = 1; return true; }
    int sign;
    if (p[0] == '+') sign = 1;
    else if (p[0] == '-') sign = -1;
    else return false;
    if (len < 3 || p[1] < '0' || p[1] > '9' || p[2] < '0' || p[2] > '9') return false;
    int hh = (p[1]-'0')*10 + (p[2]-'0');
    int mm = 0;
    size_t i = 3;
    size_t msep = (len > 3 && p[3] == ':') ? 1 : 0;   /* optional ':' separator */
    if (len >= 3 + msep + 2 &&
        p[3+msep] >= '0' && p[3+msep] <= '9' && p[4+msep] >= '0' && p[4+msep] <= '9') {
        mm = (p[3+msep]-'0')*10 + (p[4+msep]-'0');
        i  = 3 + msep + 2;                       /* consume ':' only with MM */
    }
    if (RAY_UNLIKELY(hh > 23 || mm > 59)) return false;
    *out_ns = (int64_t)sign * ((int64_t)hh * 3600 + (int64_t)mm * 60) * 1000000000LL;
    if (consumed) *consumed = i;
    return true;
}

#if defined(_MSC_VER)
#define CSV_NOINLINE __declspec(noinline)
#else
#define CSV_NOINLINE __attribute__((noinline))
#endif

/* The checked timestamp parse: fast_timestamp's grammar and value, with
 * every step of the arithmetic checked, since past the type's range (and on
 * its earliest day, even for an instant inside it) the plain arithmetic
 * overflows.  The strict parse takes every cell here; fast_timestamp only
 * the days near the type's ends.  Returns CSV_TS_OK with *out, CSV_TS_NULL
 * where the text is not a timestamp, or CSV_TS_RANGE: well formed, but the
 * instant is outside the type. */
enum { CSV_TS_OK, CSV_TS_NULL, CSV_TS_RANGE };
RAY_INLINE int csv_strict_timestamp(const char* p, size_t n, int64_t* out) {
    const int64_t NS_PER_DAY = 86400000000000LL;
    const int64_t DMAX = INT64_MAX / NS_PER_DAY;       /* 106751 */
    if (n < 19) return CSV_TS_NULL;
    bool sep = p[10] == 'T' || p[10] == 't' || p[10] == ' ' || (p[10] == 'D' && p[4] == '.');
    if (!sep) return CSV_TS_NULL;
    bool nul = false;
    int64_t days = fast_date(p, 10, &nul);
    if (nul) return CSV_TS_NULL;
    size_t used = 8;
    int64_t t = fast_time_ns(p + 11, n - 11, &nul, &used);
    if (nul) return CSV_TS_NULL;
    int64_t adj = 0;
    size_t off = 11 + used, tz_used = 0;
    if (off < n && (!parse_tz_offset(p + off, n - off, &adj, &tz_used) || off + tz_used != n))
        return CSV_TS_NULL;
    /* days * NS_PER_DAY + t - adj, with t in [0, NS_PER_DAY) and
     * |adj| < NS_PER_DAY: the offset is folded into the time first, so an
     * instant written as the day past an end plus an offset is still read;
     * the earliest day starts below INT64_MIN, so its day is folded into
     * the time */
    int64_t d = days, r = t - adj;
    if (r >= NS_PER_DAY) { d++; r -= NS_PER_DAY; }
    else if (r < 0) { d--; r += NS_PER_DAY; }
    if (d == -DMAX - 1) { d++; r -= NS_PER_DAY; }
    if (d > DMAX || d < -DMAX) return CSV_TS_RANGE;
    int64_t base = d * NS_PER_DAY;
    if ((r > 0 && base > INT64_MAX - r) || (r < 0 && base < INT64_MIN - r)) return CSV_TS_RANGE;
    *out = base + r;
    return CSV_TS_OK;
}

/* A duration's days * NS_PER_DAY + the rest fits below the infinities
 * (+-INT64_MAX, which a finite text must not reach); "0Wn" is the infinity
 * itself and fits. */
static bool csv_timespan_fits_slow(const char* p, size_t n, size_t i) {
    uint64_t days = 0;
    for (; i < n && p[i] >= '0' && p[i] <= '9'; i++) days = days * 10 + (uint64_t)(p[i] - '0');
    char t[130];
    if (n - i + 1 >= sizeof t) return false;
    t[0] = '0';
    memcpy(t + 1, p + i, n - i);
    t[n - i + 1] = 0;
    size_t used = 0;
    int64_t rest = 0;
    if (!ray_parse_timespan(t, &used, &rest) || rest < 0) return false;
    const uint64_t day_ns = UINT64_C(86400000000000);
    uint64_t lim = (uint64_t)INT64_MAX - 1;
    return days <= (lim - (uint64_t)rest) / day_ns;
}

RAY_INLINE bool csv_timespan_fits(const char* p, size_t n) {
    size_t i = (n > 0 && p[0] == '-') ? 1 : 0;
    if (n - i == 3 && p[i] == '0' && p[i + 1] == 'W') return true;
    /* fewer than six day digits: under 100000 days, inside the range */
    size_t dd = 0;
    while (dd < 6 && i + dd < n && p[i + dd] >= '0' && p[i + dd] <= '9') dd++;
    return dd < 6 || csv_timespan_fits_slow(p, n, i);
}

/* Whether a duration text has six day digits, the only ones that can be
 * past the type's range: the 'D' after them is at byte 6, or 7 after a
 * minus (a five-digit negative also lands here, and is checked in full) */
RAY_INLINE bool csv_timespan_six_days(const char* p, size_t n) {
    return (n > 6 && p[6] == 'D') || (n > 7 && p[7] == 'D');
}

/* fast_timestamp's days near the type's ends and past them: an instant
 * outside the type reads as null, as text that does not parse */
CSV_NOINLINE static int64_t fast_timestamp_far(const char* p, size_t len, bool* is_null) {
    int64_t v = 0;
    *is_null = csv_strict_timestamp(p, len, &v) != CSV_TS_OK;
    return *is_null ? 0 : v;
}

/* min_null: the earliest instant, 1707-09-22T00:12:43.145224192, the
 * type's null, reads as null (the default parse); the sampler keeps it a
 * timestamp */
RAY_INLINE int64_t fast_timestamp_impl(const char* p, size_t len, bool* is_null, bool min_null) {
    /* Require a strict date + separator + "HH:MM:SS" (>=19 chars).  Accept the
     * CSV writer's ISO-ish separators ('T'|'t'|' ') and Rayfall display's
     * dotted-date + 'D' form.  Malformed date/time separators (e.g.
     * "2024x01x02D01:02:03" or "2024-01-02D01:02:03") reject as null.
     *
     * Grammar note: 'T'|'t'|' ' are accepted after either date form, so a
     * dotted date paired with one of them ("2024.01.02T01:02:03") also infers
     * TIMESTAMP even though no writer emits that mixed shape; only 'D' is tied
     * to the dotted date.  This is deliberate leniency on input, not a form we
     * produce. */
    if (RAY_UNLIKELY(len < 19)) { *is_null = true; return 0; }
    bool rayfall_sep = (p[10] == 'D');
    bool dt_sep_ok = p[10] == 'T' || p[10] == 't' || p[10] == ' ' ||
                     (rayfall_sep && p[4] == '.');
    if (RAY_UNLIKELY(!dt_sep_ok)) { *is_null = true; return 0; }
    *is_null = false;
    int32_t days = fast_date(p, 10, is_null);
    if (*is_null) return 0;
    bool time_null = false;
    size_t time_used = 8;
    int64_t time_ns = fast_time_ns(p + 11, len - 11, &time_null, &time_used);
    if (time_null) { *is_null = true; return 0; }
    const int64_t NS_PER_DAY = 86400000000000LL;
    /* Within 106749 days of 2000 the instant, a UTC offset included, fits
     * in int64; the days nearer the type's ends, and past them, take the
     * checked parse (the type's null, the earliest instant, only comes
     * from there) */
    if (RAY_UNLIKELY((uint32_t)(days + 106749) > 2u * 106749u)) {
        int64_t far = fast_timestamp_far(p, len, is_null);
        if (min_null && far == NULL_I64) *is_null = true;
        return far;
    }
    int64_t result = (int64_t)days * NS_PER_DAY + time_ns;
    /* Optional trailing UTC offset (Z | ±HH:MM | ±HHMM | ±HH).  The common
     * no-offset case ends exactly at the time component (off == len), so the
     * hot path pays only this single predicted-not-taken bounds check.  Any
     * other trailing bytes — or an offset that does not consume to the end
     * (e.g. "2024-01-02T01:02:03junk") — are malformed and reject the cell. */
    size_t off = 11 + time_used;
    if (RAY_UNLIKELY(off < len)) {
        int64_t adj;
        size_t  tz_used = 0;
        if (RAY_UNLIKELY(!parse_tz_offset(p + off, len - off, &adj, &tz_used) ||
                         off + tz_used != len)) {
            *is_null = true; return 0;
        }
        result -= adj;
    }
    return result;
}

RAY_INLINE int64_t fast_timestamp(const char* p, size_t len, bool* is_null) {
    return fast_timestamp_impl(p, len, is_null, false);
}

RAY_INLINE int64_t fast_timestamp_lenient(const char* p, size_t len, bool* is_null) {
    return fast_timestamp_impl(p, len, is_null, true);
}

/* --------------------------------------------------------------------------
 * Null-aware boolean parser
 * -------------------------------------------------------------------------- */

RAY_INLINE uint8_t fast_bool(const char* s, size_t len, bool* is_null) {
    if (len == 0) { *is_null = true; return 0; }
    *is_null = false;
    if ((len == 4 && (memcmp(s, "true", 4) == 0 || memcmp(s, "TRUE", 4) == 0)) ||
        (len == 1 && s[0] == '1'))
        return 1;
    if ((len == 5 && (memcmp(s, "false", 5) == 0 || memcmp(s, "FALSE", 5) == 0)) ||
        (len == 1 && s[0] == '0'))
        return 0;
    *is_null = true;
    return 0;
}

/* --------------------------------------------------------------------------
 * GUID parser (mirrors csv_write_guid: 8-4-4-4-12 hex, 36 chars).
 * Writes 16 bytes to `dst`.  Sets *is_null on shape or hex mismatch.
 * -------------------------------------------------------------------------- */

RAY_INLINE int hex_nibble(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

RAY_INLINE void fast_guid(const char* p, size_t len, uint8_t* dst, bool* is_null) {
    if (RAY_UNLIKELY(len != 36 ||
                     p[8]  != '-' || p[13] != '-' ||
                     p[18] != '-' || p[23] != '-')) {
        *is_null = true;
        return;
    }
    /* Layout: bytes 0..3 from chars 0..7, then 4..5 from 9..12,
     * 6..7 from 14..17, 8..9 from 19..22, 10..15 from 24..35. */
    static const uint8_t pos[16] = { 0,2,4,6,  9,11, 14,16, 19,21, 24,26,28,30,32,34 };
    for (int i = 0; i < 16; i++) {
        int hi = hex_nibble((unsigned char)p[pos[i]]);
        int lo = hex_nibble((unsigned char)p[pos[i] + 1]);
        if (RAY_UNLIKELY((hi | lo) < 0)) { *is_null = true; return; }
        dst[i] = (uint8_t)((hi << 4) | lo);
    }
    *is_null = false;
}

/* Whether a GUID text fast_guid has read is the all-zero GUID, the type's
 * null.  It tests the text, not the bytes just stored (a load of those
 * stalls on the stores); the first eight digits decide almost every cell */
RAY_INLINE bool csv_guid_text_zero(const char* p) {
    uint64_t w;
    memcpy(&w, p, 8);
    if (w != UINT64_C(0x3030303030303030)) return false;
    for (int i = 9; i < 36; i++)
        if (p[i] != '0' && p[i] != '-') return false;
    return true;
}

/* --------------------------------------------------------------------------
 * Row offsets builder — memchr-accelerated
 *
 * Uses memchr (glibc: SIMD-accelerated ~15-20 GB/s) for newline scanning.
 * Fast path for quote-free files; falls back to byte-by-byte for quoted
 * fields with embedded newlines. Returns exact row count.
 *
 * Allocates offsets via scratch_alloc. Caller frees with scratch_free.
 * -------------------------------------------------------------------------- */

/* --------------------------------------------------------------------------
 * Parallel row-offset scan.
 *
 * The serial scan below is a pure state machine over the byte stream, and its
 * only cross-position state is the QUOTE PARITY (an odd number of '"' seen so
 * far means "inside a quoted field", where newlines are data).  Parity is an
 * XOR-scan, so it can be reconciled: count the quotes in every chunk first,
 * prefix-XOR the counts, and each chunk then starts its scan with exactly the
 * parity the serial scanner would have had there.  Escaped quotes need no
 * special case — a doubled "" flips parity twice, which is what the serial
 * loop does too.
 *
 * The one place a decision spans a chunk boundary is a "\r\n" pair split down
 * the middle: the left chunk consumes both bytes and records the row start
 * after them, so the right chunk must not treat the orphan '\n' as a fresh
 * terminator.  Boundaries are nudged one byte right in that case
 * (csv_scan_split_at) so the pair always lands whole in the left chunk.  The
 * quote-free fast path has the mirror case ("\n\r"), handled the same way.
 *
 * Sizing: the counting pass also counts line-terminator bytes, which is an
 * exact upper bound on the rows a chunk can emit.  Each chunk therefore writes
 * straight into a reserved slice of one array (no per-worker allocation, no
 * locks) and a final compaction closes the gaps.
 * -------------------------------------------------------------------------- */

/* Chunking is normally sized for throughput: a few chunks per worker, each at
 * least CSV_SCAN_CHUNK_MIN bytes, and the parallel path is skipped entirely
 * below CSV_SCAN_PAR_MIN_BYTES.  That puts ~31 boundaries in a 6 MB file,
 * which exercises almost none of the stitching this scan is built out of —
 * the interesting states (a boundary inside a quoted field, between the two
 * bytes of a "\r\n", in the middle of a "" run) only show up when boundaries
 * are dense.  A test build therefore shrinks all three so that even a small
 * fixture is cut into RAY_POOL_INIT_TASKS chunks a few dozen bytes wide, and
 * every CSV the suite reads becomes a boundary-stitching test.
 *
 * DENSER IS NOT STRICTLY BETTER, so do not "improve" the 64-byte floor
 * downward.  Sensitivity to the two bug classes runs in OPPOSITE directions:
 *   - boundary/stitching bugs (parity prefix, csv_scan_split_at) are most
 *     visible with tiny spans, since every byte becomes a boundary;
 *   - intra-chunk state-machine bugs are most visible with LARGER spans,
 *     because a chunk has to walk real distance under its own in_quote state
 *     to expose them.  At span 1 the parity prefix does essentially all the
 *     work and the state machine is barely exercised — a review mutant that
 *     corrupted in_quote handling was INVISIBLE at span 1 and caught only at
 *     span >= 17.
 * 64 bytes sits in the range that is sensitive to both.
 *
 * The chunk count is a constant, not a function of the core count, so a
 * failure reproduces the same way on any machine.  Gated exactly like
 * group.c's GHT_LANES_WHOLE assertions — this is a test affordance, and
 * deliberately NOT a runtime knob. */
#if defined(DEBUG) || defined(RAY_HARDENED)
#define CSV_SCAN_PAR_MIN_BYTES  (8u << 10)
#define CSV_SCAN_CHUNK_MIN      64u
#define CSV_SCAN_CHUNKS(pool)   ((int64_t)RAY_POOL_INIT_TASKS)
#else
/* Minimum bytes before the parallel scan is worth its two passes. */
#define CSV_SCAN_PAR_MIN_BYTES  (4u << 20)
/* Minimum bytes per chunk — below this the per-task overhead dominates. */
#define CSV_SCAN_CHUNK_MIN      (256u << 10)
#define CSV_SCAN_CHUNKS(pool)   ((int64_t)ray_pool_total_workers(pool) * 4)
#endif

/* Line ends (#1891).  A row, the header included, ends at LF, CRLF, a lone
 * CR, or LFCR, read greedily left to right (csv_eol_len), with quotes in
 * the file or without.  The fast scan (no quotes) finds the
 * next LF or CR and the byte-at-a-time scan (quotes) walks to it; both take
 * the line end there by csv_eol_len, so they split a file the same way. */

/* The length of the line end at p (1 or 2); p is at an LF or a CR.  Line
 * ends are read greedily left to right: a CRLF or an LFCR whenever the byte
 * at p starts one, else the one byte (#1895), so "\n\r\n\r" is two. */
RAY_INLINE size_t csv_eol_len(const char* p, const char* end) {
    return (p + 1 < end && (p[1] == '\n' || p[1] == '\r') && p[1] != p[0]) ? 2 : 1;
}

/* Past one line end at p, if p is at one. */
RAY_INLINE const char* csv_skip_eol(const char* p, const char* end) {
    return (p < end && (*p == '\n' || *p == '\r')) ? p + csv_eol_len(p, end) : p;
}

/* The first LF or CR in [p, end), or NULL: the fast scan's search, one
 * pass for both bytes.  With AVX2 it reads aligned 32-byte blocks, as the
 * C library's memchr does: an aligned block never crosses a page, so the
 * bytes of the first block before p and of the last one past end are
 * mapped and are masked off.  [p, end) must lie in the file mapping every
 * caller scans (ray_vm_map_fd_ro: page-aligned, whole pages). */
RAY_INLINE const char* csv_find_eol(const char* p, const char* end) {
    if (p >= end) return NULL;
#if defined(__GNUC__) && defined(__AVX2__)
    const __m256i lf = _mm256_set1_epi8('\n'), cr = _mm256_set1_epi8('\r');
#define CSV_EOL_MASK(q) ((unsigned)_mm256_movemask_epi8(_mm256_or_si256( \
        _mm256_cmpeq_epi8(_mm256_load_si256((const __m256i*)(const void*)(q)), lf), \
        _mm256_cmpeq_epi8(_mm256_load_si256((const __m256i*)(const void*)(q)), cr))))
    const char* blk = (const char*)((uintptr_t)p & ~(uintptr_t)31);
    unsigned m = CSV_EOL_MASK(blk) >> (unsigned)(p - blk);
    if (m) { const char* r = p + __builtin_ctz(m); return r < end ? r : NULL; }
    for (blk += 32; blk < end; blk += 32) {
        m = CSV_EOL_MASK(blk);
        if (m) { const char* r = blk + __builtin_ctz(m); return r < end ? r : NULL; }
    }
    return NULL;
#undef CSV_EOL_MASK
#else
#if defined(__GNUC__) && defined(__SSE2__)
    const __m128i lf = _mm_set1_epi8('\n'), cr = _mm_set1_epi8('\r');
    while (end - p >= 16) {
        __m128i x = _mm_loadu_si128((const __m128i*)(const void*)p);
        unsigned m = (unsigned)_mm_movemask_epi8(
            _mm_or_si128(_mm_cmpeq_epi8(x, lf), _mm_cmpeq_epi8(x, cr)));
        if (m) return p + __builtin_ctz(m);
        p += 16;
    }
#endif
    for (; p < end; p++)
        if (*p == '\n' || *p == '\r') return p;
    return NULL;
#endif
}

/* The first LF, CR or quote in [p, end), or NULL: csv_find_eol with the
 * quote as a third byte, for the quoted scan outside a quoted cell; the
 * same aligned blocks and the same mapping precondition. */
RAY_INLINE const char* csv_find_qeol(const char* p, const char* end) {
    if (p >= end) return NULL;
#if defined(__GNUC__) && defined(__AVX2__)
    const __m256i lf = _mm256_set1_epi8('\n'), cr = _mm256_set1_epi8('\r'),
                  qt = _mm256_set1_epi8('"');
#define CSV_EOL_MASK(q) ((unsigned)_mm256_movemask_epi8(_mm256_or_si256(_mm256_or_si256( \
        _mm256_cmpeq_epi8(_mm256_load_si256((const __m256i*)(const void*)(q)), lf), \
        _mm256_cmpeq_epi8(_mm256_load_si256((const __m256i*)(const void*)(q)), cr)), \
        _mm256_cmpeq_epi8(_mm256_load_si256((const __m256i*)(const void*)(q)), qt))))
    const char* blk = (const char*)((uintptr_t)p & ~(uintptr_t)31);
    unsigned m = CSV_EOL_MASK(blk) >> (unsigned)(p - blk);
    if (m) { const char* r = p + __builtin_ctz(m); return r < end ? r : NULL; }
    for (blk += 32; blk < end; blk += 32) {
        m = CSV_EOL_MASK(blk);
        if (m) { const char* r = blk + __builtin_ctz(m); return r < end ? r : NULL; }
    }
    return NULL;
#undef CSV_EOL_MASK
#else
#if defined(__GNUC__) && defined(__SSE2__)
    const __m128i lf = _mm_set1_epi8('\n'), cr = _mm_set1_epi8('\r'), qt = _mm_set1_epi8('"');
    while (end - p >= 16) {
        __m128i x = _mm_loadu_si128((const __m128i*)(const void*)p);
        unsigned m = (unsigned)_mm_movemask_epi8(
            _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(x, lf), _mm_cmpeq_epi8(x, cr)),
                         _mm_cmpeq_epi8(x, qt)));
        if (m) return p + __builtin_ctz(m);
        p += 16;
    }
#endif
    for (; p < end; p++)
        if (*p == '\n' || *p == '\r' || *p == '"') return p;
    return NULL;
#endif
}

typedef struct {
    const char*  buf;
    size_t       file_size;
    const size_t* bound;         /* [n_chunks+1] chunk start byte offsets   */
    uint64_t*    quote_cnt;      /* [n_chunks] '"' per chunk (pass 1 out)   */
    uint64_t*    term_cnt;       /* [n_chunks] '\n'+'\r' per chunk (pass 1) */
    const uint8_t* start_quoted; /* [n_chunks] parity at chunk start        */
    const int64_t* slot;         /* [n_chunks] write base into offs         */
    int64_t*     n_out;          /* [n_chunks] rows written (pass 2 out)    */
    int64_t*     offs;           /* row-offset array being filled           */
    bool         has_quotes;     /* pick the fast/slow state machine        */
} csv_scan_ctx_t;

static void csv_scan_count_fn(void* arg, uint32_t worker_id,
                              int64_t start, int64_t end_i) {
    (void)worker_id;
    csv_scan_ctx_t* ctx = (csv_scan_ctx_t*)arg;
    for (int64_t i = start; i < end_i; i++) {
        const char* p = ctx->buf + ctx->bound[i];
        const char* e = ctx->buf + ctx->bound[i + 1];
        uint64_t q = 0, t = 0;
        while (p < e) {
            const char* stop = p + (1 << 20);
            if (stop > e) stop = e;
            for (; p < stop; p++) {
                char c = *p;
                q += (c == '"');
                t += (c == '\n' || c == '\r');
            }
            if (RAY_UNLIKELY(ray_interrupted())) break;
        }
        ctx->quote_cnt[i] = q;
        ctx->term_cnt[i]  = t;
    }
}

/* Pass 2 over one chunk [p, cend) of a file without quotes: the row starts
 * into out, their count returned.  Mirrors the serial fast path exactly:
 * the next LF or CR ends the line, csv_eol_len deciding how long the line
 * end is.  Out of line, as is the quoted one below, so that neither loop is
 * compiled around the other's code. */
CSV_NOINLINE static int64_t csv_scan_chunk_fast(const char* buf, const char* end,
                                                const char* p, const char* cend,
                                                int64_t* out) {
    int64_t n = 0;
    size_t checked = 0;
    while (p < cend) {
        if (RAY_UNLIKELY((++checked & 0xFFFF) == 0 && ray_interrupted())) break;
        const char* nl = csv_find_eol(p, cend);
        if (!nl) break;
        p = nl + csv_eol_len(nl, end);
        if (p >= end) break;
        out[n++] = (int64_t)(p - buf);
    }
    return n;
}

/* The same for a file with quotes.  Mirrors the serial slow path exactly:
 * quote parity gates the terminators, '\r' alone ends a row, "\r\n" and
 * "\n\r" end exactly one (csv_eol_len).
 *
 * Two shortcuts, provably equivalent.  INSIDE a quoted field the serial
 * loop's only reachable action is "p++" until it meets the closing '"' (the
 * newline arm is gated on !in_quote), so memchr jumps straight to that
 * quote.  OUTSIDE one its only actions besides "p++" are at a quote or a
 * line end, so csv_find_qeol jumps to the next of those: the scan never
 * walks bytes one at a time.  (#1895: as a byte loop, the quoted scan's
 * speed hung on how a compiler laid it out -- one build ran it 37% slower
 * than dev's identical loop.) */
CSV_NOINLINE static int64_t csv_scan_chunk_quoted(const char* buf, const char* end,
                                                  const char* p, const char* cend,
                                                  int64_t* out, bool in_quote) {
    int64_t n = 0;
    size_t checked = 0;
    if (in_quote) {
        const char* q = (const char*)memchr(p, '"', (size_t)(cend - p));
        if (!q) return 0;
        p = q + 1;
    }
    while (p < cend) {
        if (RAY_UNLIKELY((++checked & 0xFFF) == 0 && ray_interrupted())) break;
        /* outside a quoted cell only a quote and a line end matter: find
         * the next of them, as the byte-at-a-time walk would reach it */
        const char* e = csv_find_qeol(p, cend);
        if (!e) break;
        if (*e == '"') {
            /* Bounding the search at cend is defensive, not required: the
             * `p < cend` guard already stops the loop after an overshoot,
             * so searching to the file end would find the same offsets.
             * Bounded because a chunk has no business reading past its own
             * slice. */
            const char* q = (const char*)memchr(e + 1, '"', (size_t)(cend - e - 1));
            if (!q) break;
            p = q + 1;
            continue;
        }
        p = e + csv_eol_len(e, end);
        if (p < end) out[n++] = (int64_t)(p - buf);
    }
    return n;
}

static void csv_scan_rows_fn(void* arg, uint32_t worker_id,
                             int64_t start, int64_t end_i) {
    (void)worker_id;
    csv_scan_ctx_t* ctx = (csv_scan_ctx_t*)arg;
    const char* buf = ctx->buf;
    const char* end = buf + ctx->file_size;

    for (int64_t i = start; i < end_i; i++) {
        const char* p    = buf + ctx->bound[i];
        const char* cend = buf + ctx->bound[i + 1];
        int64_t* out = ctx->offs + ctx->slot[i];
        ctx->n_out[i] = RAY_LIKELY(!ctx->has_quotes)
            ? csv_scan_chunk_fast(buf, end, p, cend, out)
            : csv_scan_chunk_quoted(buf, end, p, cend, out, ctx->start_quoted[i] != 0);
    }
}

/* Nudge a chunk boundary s right, by at most one byte, so that it falls
 * where a line end starts, as the serial scan reads the file: a two-byte
 * line end is never split.  lo is the boundary before, already resolved.
 * Quoted or not, the left chunk's state machine consumes both bytes of the
 * pair, so the byte after it must belong to the left chunk as well. */
static size_t csv_scan_split_at(const char* buf, size_t file_size, size_t s,
                                size_t lo) {
    if (s <= lo || s >= file_size) return s;
#define CSV_IS_EOL(c) ((c) == '\n' || (c) == '\r')
    if (!CSV_IS_EOL(buf[s - 1]) || !CSV_IS_EOL(buf[s])) return s;
    /* Inside a run of line-end bytes (#1895).  Read greedily, a run starts
     * a line end at its first byte, and at every k where buf[k-1] ==
     * buf[k] (the byte before ends a line end, a single or the second of a
     * pair); between such points the bytes alternate and pair up.  So the
     * nearest such point at or before s -- or lo, the boundary before this
     * one, which starts a line end too -- fixes s by parity.  The walk
     * never passes lo, so the boundaries' walks are disjoint: at most one
     * read of each byte over all of them, and none in an LF or CR run. */
    size_t k = s;
    while (k > lo && CSV_IS_EOL(buf[k - 1]) && buf[k - 1] != buf[k]) k--;
#undef CSV_IS_EOL
    return ((s - k) & 1) ? s + 1 : s;
}

/* Returns the row count (>=0), -1 if interrupted, or -2 when the parallel
 * path does not apply and the caller should run the serial scan. */
/* force_quotes: the caller scans a byte window of a file and knows quotes
 * occur somewhere in the file's data.  The quote-aware state machine is
 * then used even when this window holds none, so a window is split into
 * rows exactly as the whole file would be (the quote-free fast path treats
 * a lone '\r' and "\n\r" differently). */
static int64_t build_row_offsets_par(const char* buf, size_t buf_size,
                                     size_t data_offset,
                                     uint64_t prog_base, uint64_t prog_len,
                                     bool force_quotes,
                                     int64_t** offsets_out, ray_t** hdr_out) {
    *offsets_out = NULL;
    *hdr_out = NULL;

    size_t remaining = buf_size - data_offset;
    ray_pool_t* pool = ray_pool_get();
    if (!ray_pool_par_dispatch_ok(pool, (int64_t)remaining,
                                  (int64_t)CSV_SCAN_PAR_MIN_BYTES))
        return -2;

    int64_t n_chunks = CSV_SCAN_CHUNKS(pool);
    /* Never exceed the task ring's initial capacity: growth failure inside
     * ray_pool_dispatch_n silently DROPS tasks, which here would silently
     * drop rows.  The span floor below can only lower n_chunks (it triggers
     * exactly when remaining < n_chunks * CHUNK_MIN), so the cap holds. */
    if (n_chunks > (int64_t)RAY_POOL_INIT_TASKS) n_chunks = RAY_POOL_INIT_TASKS;
    size_t span = remaining / (size_t)n_chunks;
    if (span < CSV_SCAN_CHUNK_MIN) {
        span = CSV_SCAN_CHUNK_MIN;
        n_chunks = (int64_t)((remaining + span - 1) / span);
    }
    if (n_chunks < 2) return -2;

    /* One block for every per-chunk array: bounds, counts, parity, slots. */
    size_t hdr_bytes = (size_t)(n_chunks + 1) * sizeof(size_t)
                     + (size_t)n_chunks * (2 * sizeof(uint64_t)
                                           + 2 * sizeof(int64_t)
                                           + sizeof(uint8_t));
    void* blk = ray_sys_alloc(hdr_bytes);
    if (!blk) return -2;
    size_t*   bound     = (size_t*)blk;
    uint64_t* quote_cnt = (uint64_t*)(bound + n_chunks + 1);
    uint64_t* term_cnt  = quote_cnt + n_chunks;
    int64_t*  slot      = (int64_t*)(term_cnt + n_chunks);
    int64_t*  n_out     = slot + n_chunks;
    uint8_t*  start_q   = (uint8_t*)(n_out + n_chunks);

    csv_scan_ctx_t ctx = {
        .buf = buf, .file_size = buf_size, .bound = bound,
        .quote_cnt = quote_cnt, .term_cnt = term_cnt,
        .start_quoted = start_q, .slot = slot, .n_out = n_out,
        .offs = NULL, .has_quotes = false,
    };

    /* Pass-1 boundaries are the raw even split: counting is boundary-shape
     * agnostic, and the quote-aware nudge below needs has_quotes, which only
     * pass 1 can establish. */
    bound[0] = data_offset;
    for (int64_t i = 1; i < n_chunks; i++) {
        size_t s = data_offset + (size_t)i * span;
        if (s > buf_size) s = buf_size;
        if (s < bound[i - 1]) s = bound[i - 1];
        bound[i] = s;
    }
    bound[n_chunks] = buf_size;

    /* Pass 1 is the bandwidth-bound count; pass 2 is the byte-at-a-time state
     * machine.  Measured 0.90 s / 3.42 s of the scan on the 8 GB file. */
    ray_progress_span_phase("scan: quotes", prog_base, prog_len / 5);
    /* a task a cancel skipped counted nothing (#2210) */
    uint64_t skips = ray_pool_skips(pool);
    ray_pool_dispatch_n(pool, csv_scan_count_fn, &ctx, (uint32_t)n_chunks);
    if (ray_pool_skipped(pool, skips) || ray_interrupted()) { ray_sys_free(blk); return -1; }

    uint64_t total_q = 0, total_term = 0;
    for (int64_t i = 0; i < n_chunks; i++) {
        start_q[i] = (uint8_t)(total_q & 1u);
        total_q    += quote_cnt[i];
        total_term += term_cnt[i];
    }
    ctx.has_quotes = total_q != 0 || force_quotes;

    /* Now nudge the boundaries for the state machine pass 1 just chose.  The
     * byte skipped is always '\n' or '\r', never '"', so the parities
     * computed above stay exact. */
    for (int64_t i = 1; i < n_chunks; i++) {
        size_t s = bound[i] < bound[i - 1] ? bound[i - 1] : bound[i];
        bound[i] = csv_scan_split_at(buf, buf_size, s, bound[i - 1]);
    }

    /* Slice sizing: a chunk emits at most one row start per line-terminator
     * byte it walks over.  The nudge can hand a chunk one terminator from its
     * right neighbour, and the last row of a chunk can be recorded from a
     * terminator one byte past cend, so reserve term_cnt + 2.  Slot 0 is
     * reserved for the first row — the data section always starts one. */
    uint64_t slack = 2u * (uint64_t)n_chunks + 1u;
    if (total_term > (uint64_t)INT64_MAX / (uint64_t)sizeof(int64_t) - slack) {
        ray_sys_free(blk);
        return -2;
    }
    int64_t cap = (int64_t)(total_term + slack);
    {
        int64_t base = 1;
        for (int64_t i = 0; i < n_chunks; i++) {
            slot[i] = base;
            base += (int64_t)term_cnt[i] + 2;
        }
    }

    ray_t* hdr = NULL;
    int64_t* offs = (int64_t*)scratch_alloc(&hdr, (size_t)cap * sizeof(int64_t));
    if (!offs) { ray_sys_free(blk); return -2; }
    offs[0] = (int64_t)data_offset;
    ctx.offs = offs;

    ray_progress_span_phase("scan: rows", prog_base + prog_len / 5,
                            prog_len - prog_len / 5);
    ray_pool_dispatch_n(pool, csv_scan_rows_fn, &ctx, (uint32_t)n_chunks);
    if (ray_pool_skipped(pool, skips) || ray_interrupted()) {
        scratch_free(hdr);
        ray_sys_free(blk);
        return -1;
    }

    /* Compact the per-chunk slices into one dense, ascending array. */
    int64_t n = 1;
    for (int64_t i = 0; i < n_chunks; i++) {
        int64_t cnt = n_out[i];
        if (cnt <= 0) continue;
        if (n != slot[i])
            memmove(offs + n, offs + slot[i], (size_t)cnt * sizeof(int64_t));
        n += cnt;
    }

    ray_sys_free(blk);
    *offsets_out = offs;
    *hdr_out = hdr;
    return n;
}

/* Serial scan — the reference semantics the parallel scan above mirrors. */
static int64_t build_row_offsets_serial(const char* buf, size_t buf_size,
                                        size_t data_offset,
                                        uint64_t prog_base, uint64_t prog_len,
                                        int64_t** offsets_out, ray_t** hdr_out) {
    const char* p = buf + data_offset;
    const char* end = buf + buf_size;

    /* Do NOT skip leading blank lines: empty lines in the data section
     * are null rows (they were written out by .csv.write for null-valued
     * single-column tables). Header-level whitespace is consumed by the
     * header parser before we reach data_offset. */
    if (p >= end) { *offsets_out = NULL; *hdr_out = NULL; return 0; }

    /* Estimate capacity: ~40 bytes per row + headroom.
     * 40 bytes/row is conservative for typical CSVs; realloc path handles
     * underestimates. */
    size_t remaining = (size_t)(end - p);
    int64_t est = (int64_t)(remaining / 40) + 16;
    ray_t* hdr = NULL;
    int64_t* offs = (int64_t*)scratch_alloc(&hdr, (size_t)est * sizeof(int64_t));
    if (!offs) { *offsets_out = NULL; *hdr_out = NULL; return 0; }

    int64_t n = 0;
    offs[n++] = (int64_t)(p - buf);

    /* Check if file has any quotes — determines fast vs slow path */
    bool has_quotes = (memchr(p, '"', remaining) != NULL);

    if (RAY_LIKELY(!has_quotes)) {
        /* Fast path: no quotes; the next LF or CR ends the line, with the
         * line end csv_eol_len reads there.  Empty lines are preserved as
         * rows (for NULL handling). */
        for (;;) {
            if (RAY_UNLIKELY((n & 0xFFFF) == 0)) {
                if (ray_interrupted()) {
                    scratch_free(hdr);
                    *offsets_out = NULL;
                    *hdr_out = NULL;
                    return -1;
                }
                ray_progress_span_set(prog_base +
                    (uint64_t)((double)prog_len * (double)(size_t)(p - buf - (ptrdiff_t)data_offset)
                               / (double)remaining));
            }
            const char* nl = csv_find_eol(p, end);
            if (!nl) break;
            p = nl + csv_eol_len(nl, end);
            if (p >= end) break;

            if (n >= est) {
                est *= 2;
                offs = (int64_t*)scratch_realloc(&hdr,
                    (size_t)n * sizeof(int64_t),
                    (size_t)est * sizeof(int64_t));
                if (!offs) { scratch_free(hdr); *offsets_out = NULL; *hdr_out = NULL; return 0; }
            }
            offs[n++] = (int64_t)(p - buf);
        }
    } else {
        /* Slow path: track quote parity.  Inside a quoted cell memchr jumps
         * to its closing quote, outside one csv_find_qeol to the next quote
         * or line end (as csv_scan_chunk_quoted does).  Empty lines
         * preserved as rows (for NULL handling). */
        bool in_quote = false;
        size_t checked = 0;
        while (p < end) {
            if (RAY_UNLIKELY(++checked == 65536)) {
                checked = 0;
                if (ray_interrupted()) {
                    scratch_free(hdr);
                    *offsets_out = NULL;
                    *hdr_out = NULL;
                    return -1;
                }
                ray_progress_span_set(prog_base +
                    (uint64_t)((double)prog_len * (double)(size_t)(p - buf - (ptrdiff_t)data_offset)
                               / (double)remaining));
            }
            if (in_quote) {
                const char* q = (const char*)memchr(p, '"', (size_t)(end - p));
                if (!q) { p = end; break; }
                p = q + 1;
                in_quote = false;
                continue;
            }
            const char* e = csv_find_qeol(p, end);
            if (!e) { p = end; break; }
            if (*e == '"') {
                p = e + 1;
                in_quote = true;
                continue;
            }
            p = e + csv_eol_len(e, end);
            if (p < end) {
                if (n >= est) {
                    est *= 2;
                    offs = (int64_t*)scratch_realloc(&hdr,
                        (size_t)n * sizeof(int64_t),
                        (size_t)est * sizeof(int64_t));
                    if (!offs) { scratch_free(hdr); *offsets_out = NULL; *hdr_out = NULL; return 0; }
                }
                offs[n++] = (int64_t)(p - buf);
            }
        }
    }

    *offsets_out = offs;
    *hdr_out = hdr;
    return n;
}

static int64_t build_row_offsets(const char* buf, size_t buf_size,
                                 size_t data_offset,
                                 uint64_t prog_base, uint64_t prog_len,
                                 int64_t** offsets_out, ray_t** hdr_out) {
    if (data_offset >= buf_size) { *offsets_out = NULL; *hdr_out = NULL; return 0; }

    /* Large files: chunked parallel scan with quote-parity reconciliation.
     * -2 means "not applicable" (small file, no pool, allocation refused) and
     * falls back to the serial scan, which defines the semantics. */
    int64_t par = build_row_offsets_par(buf, buf_size, data_offset,
                                        prog_base, prog_len, false,
                                        offsets_out, hdr_out);
    if (par != -2) return par;

    ray_progress_span_phase("scan", prog_base, prog_len);
    return build_row_offsets_serial(buf, buf_size, data_offset,
                                    prog_base, prog_len,
                                    offsets_out, hdr_out);
}

/* Row starts of the next `max_rows` rows from `data_offset`, found by the
 * parallel scanner over a byte window instead of the serial walk: the
 * window is sized from `avg_row` (bytes per row seen so far) with slack, and
 * doubled when it holds fewer than max_rows + 1 row starts before the end
 * of the file (the extra start proves the max_rows-th row is complete).
 * Returns the row count, -1 if interrupted, or -2 when the parallel path
 * does not apply (small window, no pool) — the caller then runs the serial
 * limited scan. */
static int64_t build_row_offsets_window(const char* buf, size_t buf_size,
                                        size_t data_offset, int64_t max_rows,
                                        size_t avg_row, bool data_has_quotes,
                                        int64_t** offsets_out, ray_t** hdr_out,
                                        size_t* next_offset_out) {
    *offsets_out = NULL; *hdr_out = NULL;
    if (next_offset_out) *next_offset_out = data_offset;
    if (max_rows <= 0 || data_offset >= buf_size) return 0;
    if (avg_row < 8) avg_row = 8;
    size_t window = (size_t)max_rows * avg_row + (size_t)max_rows * avg_row / 4 + (64u << 10);
    for (;;) {
        size_t end = data_offset + window;
        if (end > buf_size || end < data_offset) end = buf_size;
        /* Readahead hint for the window about to be scanned: the scanner's
         * tasks fault the pages in parallel, which a cold file serves best
         * when the kernel already streams the range. */
        ray_vm_advise_willneed((void*)(buf + data_offset), end - data_offset);
        int64_t* offs = NULL; ray_t* hdr = NULL;
        int64_t n = build_row_offsets_par(buf, end, data_offset, 0, 0,
                                          data_has_quotes, &offs, &hdr);
        if (n < 0) return n;                 /* -1 interrupted, -2 not applicable */
        if (n == 0) { scratch_free(hdr); return -2; }
        if (n > max_rows) {
            /* row max_rows - 1 ends before start max_rows: complete */
            if (next_offset_out) *next_offset_out = (size_t)offs[max_rows];
            *offsets_out = offs; *hdr_out = hdr;
            return max_rows;
        }
        if (end == buf_size) {
            /* every remaining row, the last one ended by the file */
            if (next_offset_out) *next_offset_out = buf_size;
            *offsets_out = offs; *hdr_out = hdr;
            return n;
        }
        /* the window held at most max_rows starts: widen and rescan */
        scratch_free(hdr);
        if (window > SIZE_MAX / 2) return -2;
        window *= 2;
    }
}

static int64_t build_row_offsets_limited(const char* buf, size_t buf_size,
                                         size_t data_offset, int64_t max_rows,
                                         bool data_has_quotes,
                                         int64_t** offsets_out, ray_t** hdr_out,
                                         size_t* next_offset_out) {
    const char* p = buf + data_offset;
    const char* end = buf + buf_size;

    *offsets_out = NULL;
    *hdr_out = NULL;
    if (next_offset_out) *next_offset_out = data_offset;
    if (max_rows <= 0 || p >= end) return 0;

    size_t remaining = (size_t)(end - p);
    int64_t est = (int64_t)(remaining / 40) + 16;
    if (est < 1) est = 1;
    if (est > max_rows) est = max_rows;

    ray_t* hdr = NULL;
    int64_t* offs = (int64_t*)scratch_alloc(&hdr, (size_t)est * sizeof(int64_t));
    if (!offs) return 0;

    int64_t n = 0;
    offs[n++] = (int64_t)(p - buf);

    if (RAY_LIKELY(!data_has_quotes)) {
        for (;;) {
            if (RAY_UNLIKELY((n & 0xFFFF) == 0 && ray_interrupted())) {
                scratch_free(hdr);
                return -1;
            }
            const char* nl = csv_find_eol(p, end);
            if (!nl) {
                p = end;
                break;
            }
            p = nl + csv_eol_len(nl, end);
            if (p >= end) break;
            if (n >= max_rows) break;
            if (n >= est) {
                int64_t new_est = est * 2;
                if (new_est > max_rows) new_est = max_rows;
                offs = (int64_t*)scratch_realloc(&hdr,
                    (size_t)n * sizeof(int64_t),
                    (size_t)new_est * sizeof(int64_t));
                if (!offs) {
                    scratch_free(hdr);
                    return 0;
                }
                est = new_est;
            }
            offs[n++] = (int64_t)(p - buf);
        }
    } else {
        bool in_quote = false;
        size_t checked = 0;
        while (p < end) {
            if (RAY_UNLIKELY(++checked == 65536)) {
                checked = 0;
                if (ray_interrupted()) {
                    scratch_free(hdr);
                    return -1;
                }
            }
            /* as the serial slow path: jump to the closing quote, or to
             * the next quote or line end */
            if (in_quote) {
                const char* q = (const char*)memchr(p, '"', (size_t)(end - p));
                if (!q) { p = end; break; }
                p = q + 1;
                in_quote = false;
                continue;
            }
            const char* e = csv_find_qeol(p, end);
            if (!e) { p = end; break; }
            if (*e == '"') {
                p = e + 1;
                in_quote = true;
                continue;
            }
            p = e + csv_eol_len(e, end);
            if (p >= end) break;
            if (n >= max_rows) break;
            if (n >= est) {
                int64_t new_est = est * 2;
                if (new_est > max_rows) new_est = max_rows;
                offs = (int64_t*)scratch_realloc(&hdr,
                    (size_t)n * sizeof(int64_t),
                    (size_t)new_est * sizeof(int64_t));
                if (!offs) {
                    scratch_free(hdr);
                    return 0;
                }
                est = new_est;
            }
            offs[n++] = (int64_t)(p - buf);
        }
    }

    *offsets_out = offs;
    *hdr_out = hdr;
    if (next_offset_out) *next_offset_out = (size_t)(p - buf);
    return n;
}

/* Row starts of the next `max_rows` rows from `off`: the parallel window
 * scan when it applies, else the serial limited scan — the pairing the
 * streaming import loop uses, so both see identical row boundaries.
 * *avg_row is refined from each chunk. */
static int64_t csv_scan_rows_chunk(const char* buf, size_t file_size,
                                   size_t off, int64_t max_rows,
                                   size_t* avg_row, bool data_has_quotes,
                                   int64_t** offs, ray_t** hdr, size_t* next) {
    int64_t cnt = build_row_offsets_window(buf, file_size, off, max_rows,
                                           *avg_row, data_has_quotes,
                                           offs, hdr, next);
    if (cnt == -2)
        cnt = build_row_offsets_limited(buf, file_size, off, max_rows,
                                        data_has_quotes, offs, hdr, next);
    if (cnt > 0 && *next > off) *avg_row = (*next - off) / (size_t)cnt;
    return cnt;
}

#define CSV_SAMPLE_SCAN_ROWS (1 << 20)

/* Type-inference sample for the streaming importers, chosen exactly as
 * .csv.read chooses it: CSV_SAMPLE_ROWS rows at indices
 * si * (n - 1) / (CSV_SAMPLE_ROWS - 1) over all n data rows, or every row
 * when n is no larger.  The streaming paths never hold all row offsets, so
 * this costs a counting pass and a picking pass over the row boundaries —
 * but it is what keeps .csv.splayed / .csv.parted inferring the same column
 * types as .csv.read for the same file (SYM vs STR is a sample-cardinality
 * decision, so any other sample can disagree).  Fed to
 * csv_infer_types_from_offsets with n_rows == the sample size, every row
 * given is used.  Same contract as build_row_offsets_limited: the row
 * count, 0 on allocation failure, -1 if interrupted. */
static int64_t csv_streaming_sample(const char* buf, size_t file_size,
                                    size_t data_offset, bool data_has_quotes,
                                    int64_t** offsets_out, ray_t** hdr_out) {
    *offsets_out = NULL;
    *hdr_out = NULL;
    if (data_offset >= file_size) return 0;

    /* Pass 1: count rows. */
    int64_t total = 0;
    size_t avg_row = 64;
    for (size_t off = data_offset; off < file_size; ) {
        int64_t* o = NULL; ray_t* h = NULL; size_t next = off;
        int64_t cnt = csv_scan_rows_chunk(buf, file_size, off,
                                          CSV_SAMPLE_SCAN_ROWS, &avg_row,
                                          data_has_quotes, &o, &h, &next);
        scratch_free(h);
        if (cnt < 0) return -1;
        if (cnt == 0 || next <= off) break;
        total += cnt;
        off = next;
    }

    if (total <= CSV_SAMPLE_ROWS)
        return build_row_offsets_limited(buf, file_size, data_offset,
                                         CSV_SAMPLE_ROWS, data_has_quotes,
                                         offsets_out, hdr_out, NULL);

    ray_t* hdr = NULL;
    int64_t* picked = (int64_t*)scratch_alloc(&hdr,
        (size_t)CSV_SAMPLE_ROWS * sizeof(int64_t));
    if (!picked) return 0;

    /* Pass 2: pick the sample rows' offsets. */
    int64_t si = 0, base = 0;
    int64_t target = 0;                 /* index of sample row si */
    for (size_t off = data_offset; off < file_size && si < CSV_SAMPLE_ROWS; ) {
        int64_t* o = NULL; ray_t* h = NULL; size_t next = off;
        int64_t cnt = csv_scan_rows_chunk(buf, file_size, off,
                                          CSV_SAMPLE_SCAN_ROWS, &avg_row,
                                          data_has_quotes, &o, &h, &next);
        if (cnt < 0) { scratch_free(h); scratch_free(hdr); return -1; }
        if (cnt == 0 || next <= off) { scratch_free(h); break; }
        while (si < CSV_SAMPLE_ROWS && target < base + cnt) {
            picked[si++] = o[target - base];
            if (si < CSV_SAMPLE_ROWS)
                target = si * (total - 1) / (CSV_SAMPLE_ROWS - 1);
        }
        scratch_free(h);
        base += cnt;
        off = next;
    }
    if (si != CSV_SAMPLE_ROWS) {        /* file changed under the map? */
        scratch_free(hdr);
        return 0;
    }
    *offsets_out = picked;
    *hdr_out = hdr;
    return si;
}

/* --------------------------------------------------------------------------
 * Per-column local dedupe — the parallel front half of the sym intern.
 *
 * The serial intern below walks every SYM column row by row and calls
 * ray_sym_intern_no_split_unlocked once per row.  That is n_rows probes into
 * the process-global dictionary per column and it cannot be threaded: the
 * "unlocked" contract assumes no concurrent writers, and a symbol's id IS its
 * first-encounter order, so racing threads would hand out different ids.
 *
 * It splits, though, because interning is idempotent: only the FIRST
 * occurrence of a string allocates an id, every later one is a lookup.  So:
 *
 *   A) in parallel, one task per column, dedupe locally — build a dictionary
 *      of the column's distinct strings IN FIRST-OCCURRENCE ORDER and write a
 *      dense local code per row (code 0 reserved for empty/missing);
 *   B) serially, columns in ascending index order, intern each dictionary's
 *      entries in insertion order and record the global id each one got;
 *   C) in parallel, one task per column, map local codes to global ids.
 *
 * ID-ORDER PRESERVATION (why ids come out bit-identical to the serial walk):
 * the sequence of intern calls that ALLOCATE an id is what fixes the id
 * assignment, and step B reproduces that sequence exactly.  The serial walk
 * allocates in the order (column ascending, then row ascending, first
 * occurrence only); step A records precisely the first occurrences of one
 * column in row order, step B replays columns in ascending order, so the
 * concatenation is the same sequence of first occurrences in the same order.
 * Every other call in the serial walk is a repeat that returns an existing id
 * and allocates nothing, so dropping them changes no assignment.  The
 * empty-symbol intern stays the first call of step B, as it was the first call
 * of the serial walk.  This is verified empirically, not just argued: see
 * .superpowers/csv-load-report.md for the per-column raw-id comparison
 * against the pre-change build.
 *
 * A column whose distinct set exceeds CSV_DEDUP_MAX_ENTS gives up its local
 * dictionary (the dedupe stops paying for itself once the local table is as
 * cache-hostile as the global one) and is interned the old row-by-row way in
 * step B — at its own position in column order, so the id sequence is still
 * the same one.
 * -------------------------------------------------------------------------- */

/* Distinct-strings ceiling per column.  Past this the local table no longer
 * fits a private cache, so it buys nothing over probing the global dictionary
 * — the fallback in csv_intern_dicts costs speed, never correctness.
 *
 * It bounds the PER-COLUMN scratch only, and that is the honest limit: a
 * dictionary at the ceiling is 1M entries (24 B each) plus a 2M-slot u32
 * array, ~32 MB, and every SYM column's dictionary is live simultaneously
 * from dispatch 1 until step C releases them.  So the aggregate bound is
 * ~32 MB x live SYM columns — ~700 MB for the 22 SYM columns of the
 * ClickBench hits file if each were at the ceiling (they are nowhere near
 * it), and ~8 GB in the worst case allowed by CSV_MAX_COLS=256.  Transient,
 * and it takes a file with hundreds of million-distinct SYM columns to get
 * there, but it is not bounded by a constant.
 *
 * A test build lowers it far enough that a few-thousand-distinct fixture
 * crosses it, so the overflow fallback in csv_intern_dicts is exercised by
 * the suite instead of only by 1M-distinct columns nobody puts in a test.
 * Same gate and same reasoning as CSV_SCAN_CHUNKS above: compile-time, never
 * a runtime knob. */
#if defined(DEBUG) || defined(RAY_HARDENED)
#define CSV_DEDUP_MAX_ENTS   8192u
#else
#define CSV_DEDUP_MAX_ENTS   (1u << 20)
#endif
#define CSV_DEDUP_MIN_SLOTS  64u

typedef struct {
    uint32_t    hash;
    uint32_t    len;
    const char* ptr;
    int64_t     gid;      /* global sym id, filled in step B */
    int64_t     row;      /* first row the string occurs on (domain batch order) */
} csv_dedup_ent_t;

typedef struct {
    uint32_t*        slots;     /* [n_slots] 0 = empty, else entry index + 1 */
    uint32_t         n_slots;   /* power of two */
    csv_dedup_ent_t* ents;      /* [n_ents] distinct strings, insertion order */
    uint32_t         n_ents;
    uint32_t         ents_cap;
    bool            done;      /* task ran to completion */
    bool            overflow;  /* too many distinct — intern this column serially */
} csv_dedup_t;

static void csv_dedup_release(csv_dedup_t* d) {
    if (d->slots) { ray_sys_free(d->slots); d->slots = NULL; }
    if (d->ents)  { ray_sys_free(d->ents);  d->ents  = NULL; }
    d->n_slots = 0; d->n_ents = 0; d->ents_cap = 0;
}

/* Grow slots to 2x and reinsert.  Entry order is untouched — rehashing moves
 * slot positions, never the insertion-ordered ents array the ids come from. */
static bool csv_dedup_grow(csv_dedup_t* d) {
    uint32_t new_slots = d->n_slots ? d->n_slots * 2 : CSV_DEDUP_MIN_SLOTS;
    uint32_t* s = (uint32_t*)ray_sys_alloc((size_t)new_slots * sizeof(uint32_t));
    if (!s) return false;
    memset(s, 0, (size_t)new_slots * sizeof(uint32_t));
    uint32_t mask = new_slots - 1;
    for (uint32_t i = 0; i < d->n_ents; i++) {
        uint32_t j = d->ents[i].hash & mask;
        while (s[j]) j = (j + 1) & mask;
        s[j] = i + 1;
    }
    if (d->slots) ray_sys_free(d->slots);
    d->slots = s;
    d->n_slots = new_slots;
    return true;
}

static bool csv_dedup_grow_ents(csv_dedup_t* d) {
    uint32_t cap = d->ents_cap ? d->ents_cap * 2 : CSV_DEDUP_MIN_SLOTS;
    csv_dedup_ent_t* e = (csv_dedup_ent_t*)ray_sys_realloc(
        d->ents, (size_t)cap * sizeof(csv_dedup_ent_t));
    if (!e) return false;
    d->ents = e;
    d->ents_cap = cap;
    return true;
}

typedef struct {
    csv_strref_t** str_refs;
    void**         col_data;
    const int*     cols;      /* [n] SYM column indices, ascending */
    csv_dedup_t*   dicts;     /* [n] */
    int64_t        n_rows;
    int64_t        empty_gid; /* global id of "" — step B fills it in */
    /* [n_cols] "this column wrote a canonical null", recorded where the value
     * is written.  See csv_note_empty. */
    bool*          empties;
    /* Target FILE domain (splayed save): the distinct strings are
     * interned straight into the table's symfile domain, batched over
     * every SYM column of the chunk, and the codes are positions in it.
     * NULL: runtime symbol table, id-order-preserving serial walk. */
    struct ray_sym_domain_s* dom;
    /* Hash partitions per SYM column (domain target only; 1 otherwise):
     * dicts[i * n_part + p] holds the distinct strings of column cols[i]
     * whose hash >> part_shift == p.  Partitions of one column are
     * deduplicated by independent tasks. */
    int            n_part;
    int            part_shift;
    /* The SYM column whose value holds a NUL byte, which no symbol holds
     * (table/sym.h): its intern failed.  -1: none. */
    int            nul_col;
} csv_dedup_ctx_t;

static inline int csv_dedup_part(const csv_dedup_ctx_t* dd, uint32_t hash) {
    return dd->n_part > 1 ? (int)(hash >> dd->part_shift) : 0;
}

/* Every partition of column i deduplicated without overflow. */
static inline bool csv_col_dict_ok(const csv_dedup_ctx_t* dd, int i) {
    for (int p = 0; p < dd->n_part; p++) {
        const csv_dedup_t* d = &dd->dicts[i * dd->n_part + p];
        if (!d->done || d->overflow) return false;
    }
    return true;
}

/* HAS_NULLS accounting for SYM/STR columns (step 9c).
 *
 * bfb5b380 made an empty SYM/STR cell a canonical null and, where the parse
 * had not already flagged the column, fell back to a per-row ray_vec_is_null
 * scan to find out.  Every writer of those cells already has the value in a
 * register, so the same predicate is evaluated there instead — SYM null is
 * id == 0, STR null is len == 0, exactly what ray_vec_is_null tests.  Same
 * semantics, same flag, no extra pass: the fallback scan cost 0.207 s on the
 * 8 GB file walking 5 columns to find nothing (it cannot find anything the
 * parse missed, but this way that is a property of the code rather than of
 * an argument about the parser). */
static inline void csv_note_empty(bool* empties, int col, bool is_null) {
    if (is_null && empties) empties[col] = true;
}

static void csv_dedup_task(void* arg, uint32_t worker_id,
                           int64_t start, int64_t end_i) {
    (void)worker_id; (void)end_i;
    csv_dedup_ctx_t* ctx = (csv_dedup_ctx_t*)arg;
    csv_dedup_t* d = &ctx->dicts[start];
    int col_i = (int)(start / ctx->n_part);
    int part  = (int)(start % ctx->n_part);
    const csv_strref_t* refs = ctx->str_refs[ctx->cols[col_i]];
    /* Local codes land in the destination id array and are replaced in place
     * by step C, so the dedupe needs no per-row scratch of its own.  With
     * partitions each task owns the rows whose hash falls in its partition;
     * partition 0 also writes the null codes. */
    uint32_t* codes = (uint32_t*)ctx->col_data[ctx->cols[col_i]];
    int64_t n_rows = ctx->n_rows;

    if (!csv_dedup_grow(d) || !csv_dedup_grow_ents(d)) {
        d->overflow = true;
        d->done = true;
        csv_dedup_release(d);
        return;
    }

    for (int64_t r = 0; r < n_rows; r++) {
        if (RAY_UNLIKELY((r & 1023) == 0 && ray_interrupted())) return;
        if (refs[r].ptr == NULL) { if (part == 0) codes[r] = 0; continue; }
        uint32_t h = refs[r].hash;   /* computed by the parse */
        if (csv_dedup_part(ctx, h) != part) continue;
        uint32_t mask = d->n_slots - 1;
        uint32_t j = h & mask;
        uint32_t found = 0;
        for (;;) {
            uint32_t slot = d->slots[j];
            if (!slot) break;
            const csv_dedup_ent_t* e = &d->ents[slot - 1];
            if (e->hash == h && e->len == refs[r].len &&
                memcmp(e->ptr, refs[r].ptr, refs[r].len) == 0) {
                found = slot;
                break;
            }
            j = (j + 1) & mask;
        }
        if (found) { codes[r] = found; continue; }

        if (d->n_ents >= CSV_DEDUP_MAX_ENTS) {
            d->overflow = true;
            d->done = true;
            csv_dedup_release(d);
            return;
        }
        if (d->n_ents == d->ents_cap && !csv_dedup_grow_ents(d)) {
            d->overflow = true; d->done = true; csv_dedup_release(d); return;
        }
        csv_dedup_ent_t* e = &d->ents[d->n_ents];
        e->hash = h;
        e->len  = refs[r].len;
        e->ptr  = refs[r].ptr;
        e->gid  = 0;
        e->row  = r;
        d->n_ents++;
        codes[r] = d->n_ents;                 /* code = entry index + 1 */
        d->slots[j] = d->n_ents;
        /* Keep the load factor under 3/4. */
        if (d->n_ents * 4u >= d->n_slots * 3u && !csv_dedup_grow(d)) {
            d->overflow = true; d->done = true; csv_dedup_release(d); return;
        }
    }
    d->done = true;
}

/* Step C: local code -> global sym id, in place. */
static void csv_dedup_map_task(void* arg, uint32_t worker_id,
                               int64_t start, int64_t end_i) {
    (void)worker_id; (void)end_i;
    csv_dedup_ctx_t* ctx = (csv_dedup_ctx_t*)arg;
    if (!csv_col_dict_ok(ctx, (int)start)) return;   /* step B already wrote real ids */
    const csv_dedup_t* dcol = &ctx->dicts[start * ctx->n_part];
    const csv_strref_t* refs = ctx->str_refs[ctx->cols[start]];
    uint32_t* ids = (uint32_t*)ctx->col_data[ctx->cols[start]];
    int64_t n_rows = ctx->n_rows;
    uint32_t empty = (uint32_t)ctx->empty_gid;
    bool saw_null = false;
    for (int64_t r = 0; r < n_rows; r++) {
        if (RAY_UNLIKELY((r & 1023) == 0 && ray_interrupted())) return;
        uint32_t code = ids[r];
        uint32_t id = code ? (uint32_t)dcol[csv_dedup_part(ctx, refs[r].hash)].ents[code - 1].gid
                           : empty;
        ids[r] = id;
        saw_null |= (id == 0);
    }
    csv_note_empty(ctx->empties, ctx->cols[start], saw_null);
}

/* Step B — the only serial part left: intern each column's distinct strings,
 * columns in ascending order, entries in first-occurrence order.  See the
 * ID-ORDER PRESERVATION note above for why this reproduces the serial walk's
 * id assignment exactly.
 *
 * CSV/TSV import policy for SYM columns, unchanged: an empty field writes the
 * canonical empty-symbol id (always 0, reserved by ray_sym_init).  SYM columns
 * carry no null bitmap by design — sym 0 is "missing", "empty" and "absent"
 * all at once.  The CSV format cannot distinguish a missing field from an
 * empty string anyway, so collapsing them is the only deterministic answer the
 * parser can give.  Empty fields are local code 0 out of the dedupe and are
 * mapped to that id by step C. */
/* Step B for a FILE domain target: one batch for the whole chunk, laid out
 * the way the cell-by-cell writer met the strings — columns in order, each
 * column's strings by first occurrence — so the symfile gets the same
 * positions whatever the worker count and however a column's dictionary
 * was split into hash partitions.  The domain probes the existing
 * vocabulary in parallel and appends the new strings in batch order.  A
 * column whose dictionary overflowed contributes its rows directly (the
 * batch dedupes them) and gets its ids written here. */
/* Append column i's dictionary entries to out[] by first row.  Each hash
 * partition lists its strings in row order already, so this is a merge of
 * n_part sorted runs (n_part is small). */
static int64_t csv_col_ents_by_row(csv_dedup_ctx_t* dd, int i, csv_dedup_ent_t** out) {
    int np = dd->n_part;
    csv_dedup_t* d0 = &dd->dicts[i * np];
    if (np == 1) {
        for (uint32_t e = 0; e < d0->n_ents; e++) out[e] = &d0->ents[e];
        return d0->n_ents;
    }
    uint32_t cur[64];
    for (int p = 0; p < np; p++) cur[p] = 0;
    int64_t n = 0;
    for (;;) {
        int best = -1;
        int64_t br = 0;
        for (int p = 0; p < np; p++) {
            if (cur[p] >= d0[p].n_ents) continue;
            int64_t r = d0[p].ents[cur[p]].row;
            if (best < 0 || r < br) { best = p; br = r; }
        }
        if (best < 0) break;
        out[n++] = &d0[best].ents[cur[best]++];
    }
    return n;
}

/* A value or a column name with a NUL byte, which no symbol holds
 * (table/sym.h): the column named, and the way to load the data. */
static ray_t* csv_nul_value_error(const ray_csv_opts_t* opts, const int64_t* names, int c) {
    ray_t* nm = names ? ray_sym_str(names[c]) : NULL;
    return ray_error("domain", "%s: column '%.*s' holds a NUL byte, which a symbol "
                     "cannot; type the column STR", opts && opts->op ? opts->op : "csv",
                     nm ? (int)ray_str_len(nm) : 0, nm ? ray_str_ptr(nm) : "");
}
static ray_t* csv_nul_name_error(const ray_csv_opts_t* opts, int c) {
    return ray_error("domain", "%s: the name of column %d holds a NUL byte, which a "
                     "symbol cannot", opts && opts->op ? opts->op : "csv", c + 1);
}

static bool csv_intern_dicts_domain(csv_dedup_ctx_t* dd, int n_sym,
                                    int64_t* col_max_ids,
                                    uint64_t prog_base, uint64_t prog_len) {
    struct ray_sym_domain_s* dom = dd->dom;
    /* Position 0 of a symfile domain is "" (reserved on creation). */
    if (ray_sym_domain_intern(dom, "", 0) != 0) return false;
    dd->empty_gid = 0;

    int64_t total = 0;
    for (int i = 0; i < n_sym; i++) {
        if (csv_col_dict_ok(dd, i)) {
            for (int p = 0; p < dd->n_part; p++) total += dd->dicts[i * dd->n_part + p].n_ents;
        } else {
            total += dd->n_rows;
        }
    }
    if (total == 0) {
        if (prog_len) ray_progress_span_set(prog_base + prog_len);
        return true;
    }

    ray_t *hs = NULL, *hl = NULL, *hh = NULL, *hp = NULL, *ho = NULL;
    const char** strs   = (const char**)scratch_alloc(&hs, (size_t)total * sizeof(char*));
    size_t*      lens   = (size_t*)scratch_alloc(&hl, (size_t)total * sizeof(size_t));
    uint32_t*    hashes = (uint32_t*)scratch_alloc(&hh, (size_t)total * sizeof(uint32_t));
    int64_t*     pos    = (int64_t*)scratch_alloc(&hp, (size_t)total * sizeof(int64_t));
    /* order[k]: the dictionary entry behind batch slot k (dict columns) */
    csv_dedup_ent_t** order = (csv_dedup_ent_t**)scratch_alloc(&ho,
                                  (size_t)total * sizeof(csv_dedup_ent_t*));
    bool ok = strs && lens && hashes && pos && order;

    int64_t k = 0;
    for (int i = 0; ok && i < n_sym; i++) {
        if (csv_col_dict_ok(dd, i)) {
            int64_t ne = csv_col_ents_by_row(dd, i, order + k);
            for (int64_t e = 0; e < ne; e++, k++) {
                strs[k]   = order[k]->ptr;
                lens[k]   = order[k]->len;
                hashes[k] = order[k]->hash;
            }
        } else {
            const csv_strref_t* refs = dd->str_refs[dd->cols[i]];
            for (int64_t r = 0; r < dd->n_rows; r++) {
                if (refs[r].ptr == NULL) continue;
                strs[k]   = refs[r].ptr;
                lens[k]   = refs[r].len;
                hashes[k] = refs[r].hash;
                k++;
            }
        }
    }
    if (ok) ok = ray_sym_domain_intern_batch(dom, k, strs, lens, hashes, pos);
    else k = 0;
    if (!ok) {
        /* the batch refuses a new name with a NUL byte: whose column (the
         * fill walk above, again) */
        int64_t kk = 0;
        for (int i = 0; i < n_sym && kk < k && dd->nul_col < 0; i++) {
            int64_t ne = 0;
            if (csv_col_dict_ok(dd, i)) {
                for (int p = 0; p < dd->n_part; p++) ne += dd->dicts[i * dd->n_part + p].n_ents;
            } else {
                const csv_strref_t* refs = dd->str_refs[dd->cols[i]];
                for (int64_t r = 0; r < dd->n_rows; r++) ne += refs[r].ptr != NULL;
            }
            /* a NUL name the file already holds (written before the rule)
             * interned fine: the failure was another */
            for (int64_t e = kk; e < kk + ne; e++)
                if (ray_sym_has_nul(strs[e], lens[e]) &&
                    ray_sym_domain_find(dom, strs[e], lens[e]) < 0) {
                    dd->nul_col = dd->cols[i];
                    break;
                }
            kk += ne;
        }
    }

    /* Hand the positions back in the same walk. */
    k = 0;
    for (int i = 0; ok && i < n_sym; i++) {
        int c = dd->cols[i];
        int64_t max_id = 0;
        if (csv_col_dict_ok(dd, i)) {
            int64_t ne = 0;
            for (int p = 0; p < dd->n_part; p++) ne += dd->dicts[i * dd->n_part + p].n_ents;
            for (int64_t e = 0; e < ne; e++, k++) {
                int64_t id = pos[k];
                if (id < 0) { ok = false; id = 0; }
                order[k]->gid = id;
                if (id > max_id) max_id = id;
            }
        } else {
            const csv_strref_t* refs = dd->str_refs[c];
            uint32_t* ids = (uint32_t*)dd->col_data[c];
            bool saw_null = false;
            for (int64_t r = 0; r < dd->n_rows; r++) {
                if (refs[r].ptr == NULL) { ids[r] = 0; saw_null = true; continue; }
                int64_t id = pos[k++];
                if (id < 0) { ok = false; id = 0; }
                ids[r] = (uint32_t)id;
                saw_null |= (id == 0);
                if (id > max_id) max_id = id;
            }
            csv_note_empty(dd->empties, c, saw_null);
        }
        if (col_max_ids) col_max_ids[c] = max_id;
    }

    scratch_free(hs); scratch_free(hl); scratch_free(hh); scratch_free(hp); scratch_free(ho);
    if (prog_len) ray_progress_span_set(prog_base + prog_len);
    return ok;
}

static bool csv_intern_dicts(csv_dedup_ctx_t* dd, int n_sym,
                             int64_t* col_max_ids,
                             uint64_t prog_base, uint64_t prog_len) {
    if (dd->dom)
        return csv_intern_dicts_domain(dd, n_sym, col_max_ids, prog_base, prog_len);
    bool ok = true;

    /* Same first call, same reason, as the serial walk: sym 0 is reserved by
     * ray_sym_init, so this is a lookup that allocates nothing — but it must
     * stay FIRST for the id sequence to match on a table where it somehow
     * would allocate. */
    int64_t empty_sym_id = ray_sym_intern_prehashed(
        (uint32_t)ray_hash_bytes("", 0), "", 0);
    if (empty_sym_id < 0) empty_sym_id = 0;
    dd->empty_gid = empty_sym_id;

    for (int i = 0; i < n_sym; i++) {
        int c = dd->cols[i];
        csv_dedup_t* d = &dd->dicts[i];
        int64_t max_id = empty_sym_id;

        /* Pre-grow: upper bound is n_rows unique strings (unchanged). */
        uint32_t current = ray_sym_count();
        if (!ray_sym_ensure_cap(current +
                (uint32_t)(dd->n_rows < UINT32_MAX ? dd->n_rows : UINT32_MAX)))
            return false;

        if (d->done && !d->overflow) {
            for (uint32_t e = 0; e < d->n_ents; e++) {
                if (RAY_UNLIKELY((e & 1023) == 0 && ray_interrupted())) return false;
                int64_t id = ray_sym_intern_no_split_unlocked(d->ents[e].ptr,
                                                              d->ents[e].len);
                if (id < 0 && ray_sym_has_nul(d->ents[e].ptr, d->ents[e].len)) {
                    dd->nul_col = c;
                    return false;
                }
                if (id < 0) { ok = false; id = 0; }
                d->ents[e].gid = id;
                if (id > max_id) max_id = id;
            }
        } else {
            /* No usable dictionary (distinct set over the ceiling, or the task
             * never ran).  Intern row by row exactly where the serial walk
             * would have, so the id sequence is still the same one. */
            const csv_strref_t* refs = dd->str_refs[c];
            uint32_t* ids = (uint32_t*)dd->col_data[c];
            bool saw_null = false;
            for (int64_t r = 0; r < dd->n_rows; r++) {
                if (RAY_UNLIKELY((r & 1023) == 0 && ray_interrupted())) return false;
                if (refs[r].ptr == NULL) {
                    /* Empty/missing field → canonical sym-0 null. */
                    ids[r] = (uint32_t)empty_sym_id;
                    saw_null |= (empty_sym_id == 0);
                    continue;
                }
                int64_t id = ray_sym_intern_no_split_unlocked(refs[r].ptr, refs[r].len);
                if (id < 0 && ray_sym_has_nul(refs[r].ptr, refs[r].len)) {
                    dd->nul_col = c;
                    return false;
                }
                if (id < 0) { ok = false; id = 0; }
                ids[r] = (uint32_t)id;
                saw_null |= (id == 0);
                if (id > max_id) max_id = id;
            }
            csv_note_empty(dd->empties, c, saw_null);
        }
        if (col_max_ids) col_max_ids[c] = max_id;
        if (prog_len)
            ray_progress_span_set(prog_base + (uint64_t)((double)prog_len *
                (double)(i + 1) / (double)n_sym));
    }
    return ok;
}

/* Escaped STR cells (#1890).  A quoted cell with a doubled quote is
 * unescaped into a stack buffer that dies with the cell, so the parse keeps a
 * copy until the strings are filled in.  The copies go into blocks a worker
 * fills in turn and the load frees at the end: one page mapping per cell, as
 * they were, cost about 6.5 microseconds a cell.  A copy larger than a
 * quarter block gets a block of its own, linked behind the current one. */
typedef struct csv_esc_block {
    struct csv_esc_block* next;
    size_t                cap, used;
    char                  data[];
} csv_esc_block_t;

#define CSV_ESC_BLOCK ((size_t)1 << 20)

#ifdef DEBUG
/* Test seam (ray_csv_esc_fail_for_test): the nth block allocation from now,
 * on any thread, fails; the count says how many were made since arming,
 * and the live count how many are allocated and not yet freed. */
static _Atomic int64_t g_csv_esc_fail_at, g_csv_esc_allocs, g_csv_esc_live;
void ray_csv_esc_fail_for_test(int64_t nth) {
    atomic_store(&g_csv_esc_allocs, 0);
    atomic_store(&g_csv_esc_fail_at, nth);
}
int64_t ray_csv_esc_allocs_for_test(void) { return atomic_load(&g_csv_esc_allocs); }
int64_t ray_csv_esc_live_for_test(void) { return atomic_load(&g_csv_esc_live); }
#define CSV_ESC_LIVE(d) atomic_fetch_add(&g_csv_esc_live, (d))
static bool csv_esc_fails_for_test(void) {
    int64_t k = atomic_fetch_add(&g_csv_esc_allocs, 1) + 1;
    return k == atomic_load(&g_csv_esc_fail_at);
}
#else
#define csv_esc_fails_for_test() false
#define CSV_ESC_LIVE(d) ((void)0)
#endif

static const char* csv_keep_escaped(csv_esc_block_t** head, const char* p, size_t n) {
    csv_esc_block_t* b = *head;
    if (b && b->cap - b->used >= n) {
        char* d = b->data + b->used;
        memcpy(d, p, n);
        b->used += n;
        return d;
    }
    bool own = n > CSV_ESC_BLOCK / 4;
    size_t cap = own ? n : CSV_ESC_BLOCK;
    if (RAY_UNLIKELY(csv_esc_fails_for_test())) return NULL;
    csv_esc_block_t* nb = (csv_esc_block_t*)ray_sys_alloc(sizeof(*nb) + cap);
    if (!nb) return NULL;
    CSV_ESC_LIVE(1);
    nb->cap = cap;
    nb->used = n;
    memcpy(nb->data, p, n);
    if (own && b) { nb->next = b->next; b->next = nb; }
    else          { nb->next = b; *head = nb; }
    return nb->data;
}

static void csv_esc_free(csv_esc_block_t* b) {
    while (b) {
        csv_esc_block_t* next = b->next;
        ray_sys_free(b);
        CSV_ESC_LIVE(-1);
        b = next;
    }
}

/* Materialize ONE RAY_STR column from its parsed strrefs.  Two-pass so the
 * per-column string pool is sized exactly once — avoids the repeated
 * realloc/COW path that ray_str_vec_set would take for a freshly-owned
 * vector.  Columns are independent (own vector, own pool), which is what
 * lets the finalizer run one task per column. */
static bool csv_fill_str_col(csv_strref_t* refs, ray_t* vec, int64_t n_rows,
                             bool* saw_null_out) {
    {
        ray_str_t* dst = (ray_str_t*)ray_data(vec);

        /* ray_str_t.pool_off is u32 — the per-column pool is capped at 4 GiB.
         * Sum as u64 so the add itself can't wrap, then bail if the total
         * wouldn't fit in the u32 offset field. */
        uint64_t pool_bytes = 0;
        for (int64_t r = 0; r < n_rows; r++) {
            if (RAY_UNLIKELY((r & 1023) == 0 && ray_interrupted()))
                return false;
            if (refs[r].ptr == NULL) continue;
            uint32_t l = refs[r].len;
            if (l > RAY_STR_INLINE_MAX) pool_bytes += l;
        }
        if (pool_bytes > UINT32_MAX) return false;

        if (pool_bytes > 0) {
            ray_t* pool = ray_alloc((size_t)pool_bytes);
            if (!pool || RAY_IS_ERR(pool)) return false;
            pool->type = RAY_U8;
            pool->len = 0;
            vec->str_pool = pool;
        }

        char* pool_base = vec->str_pool ? (char*)ray_data(vec->str_pool) : NULL;
        uint32_t pool_off = 0;
        bool saw_null = false;

        for (int64_t r = 0; r < n_rows; r++) {
            if (RAY_UNLIKELY((r & 1023) == 0 && ray_interrupted()))
                return false;
            memset(&dst[r], 0, sizeof(ray_str_t));
            /* len 0 is what ray_vec_is_null tests for a STR cell. */
            if (refs[r].ptr == NULL || refs[r].len == 0) { saw_null = true; }
            if (refs[r].ptr == NULL) continue;
            const char* p = refs[r].ptr;
            uint32_t l = refs[r].len;
            dst[r].len = l;
            if (l <= RAY_STR_INLINE_MAX) {
                if (l > 0) memcpy(dst[r].data, p, l);
            } else {
                memcpy(dst[r].prefix, p, 4);
                dst[r].pool_off = pool_off;
                memcpy(pool_base + pool_off, p, l);
                ray_str_t_cache_hash(&dst[r], pool_base);
                pool_off += l;  /* cannot wrap: pool_bytes <= UINT32_MAX */
            }
        }
        if (vec->str_pool) vec->str_pool->len = (int64_t)pool_off;
        if (saw_null_out) *saw_null_out = saw_null;
    }
    return true;
}

/* --------------------------------------------------------------------------
 * Stage 9b: finalize the text columns.
 *
 * Three steps, laid out so only the middle one is serial:
 *
 *   dispatch 1  one task per RAY_STR column (materialize its vector + string
 *               pool) AND one task per SYM column (local dedupe, above).
 *               Everything here is column-private.
 *   serial      intern each SYM column's distinct strings into the global
 *               symbol table, columns in ascending order (csv_intern_dicts).
 *               Bounded by DISTINCT strings, not rows.
 *   dispatch 2  one task per SYM column, mapping local codes to global ids.
 *
 * This started as exactly two tasks -- "all the fills" and "the whole intern"
 * -- which on a 105-column file left 8 cores running 2 threads for ~5 s, and
 * then as per-column fills plus one monolithic intern, where the intern was
 * the critical path at 3.9 s.  Only the distinct-string interning is
 * genuinely serial, and that is all that is left of it.
 *
 * Fills are dispatched before dedupes because they are the longer tasks
 * (whole-column copies vs. one hash probe per row), and longest-first is what
 * balances a fixed task list.
 * -------------------------------------------------------------------------- */

typedef struct {
    csv_strref_t**    str_refs;
    int               n_cols;
    const csv_type_t* parse_types;
    const int8_t*     resolved_types;
    void**            col_data;
    ray_t**           col_vecs;
    int64_t           n_rows;
    int64_t*          sym_max_ids;
    const int*        fill_cols;   /* [n_fill] RAY_STR column indices */
    int               n_fill;
    bool*             fill_ok;     /* [n_fill] per-task result */
    csv_dedup_ctx_t   dd;          /* SYM columns: cols[], dicts[] */
    int               n_sym;
    bool*             empties;     /* [n_cols] SYM/STR column wrote a null */
    bool              intern_ok;
    struct ray_sym_domain_s* dom;  /* SYM target domain, NULL = runtime */
    bool              skipped;     /* a cancel skipped a task of the run */
} csv_finalize_ctx_t;

/* dispatch 1: [0, n_fill) fill a RAY_STR column, [n_fill, n_fill+n_sym) dedupe
 * a SYM column. */
static void csv_finalize_task(void* arg, uint32_t worker_id,
                              int64_t start, int64_t end_idx) {
    csv_finalize_ctx_t* ctx = (csv_finalize_ctx_t*)arg;
    if (start < (int64_t)ctx->n_fill) {
        int c = ctx->fill_cols[start];
        bool saw_null = false;
        ctx->fill_ok[start] = csv_fill_str_col(ctx->str_refs[c],
                                               ctx->col_vecs[c], ctx->n_rows,
                                               &saw_null);
        csv_note_empty(ctx->empties, c, saw_null);
    } else {
        csv_dedup_task(&ctx->dd, worker_id, start - (int64_t)ctx->n_fill, end_idx);
    }
}

/* Run the finalize steps, in parallel when the pool allows.  Returns false if
 * any step failed or the load was cancelled.  fill_cols/fill_ok/sym_cols/dicts
 * are caller-owned scratch of at least n_cols entries, uninitialised — this
 * function zeroes the dictionaries itself before dispatching (a task the pool
 * skips on cancellation must read as "not done"), and releases every one of
 * them before it returns, on every path.
 *
 * prog_base/prog_len describe this phase's slice of the load's byte axis; pass
 * len 0 when no progress span is active (the streaming conversion path). */
static bool csv_finalize_run(csv_finalize_ctx_t* ctx, int* fill_cols,
                             bool* fill_ok, int* sym_cols,
                             bool* empties,
                             uint64_t prog_base, uint64_t prog_len) {
    int n_fill = 0, n_sym = 0;
    for (int c = 0; c < ctx->n_cols; c++) {
        if (ctx->parse_types[c] != CSV_TYPE_STR || !ctx->str_refs[c]) continue;
        if (ctx->resolved_types[c] == RAY_STR) fill_cols[n_fill++] = c;
        else                                   sym_cols[n_sym++] = c;
    }
    for (int i = 0; i < n_fill; i++) fill_ok[i] = true;

    ray_pool_t* pool = ray_pool_get();
    bool par = pool && ray_pool_total_workers(pool) >= 2;

    /* Partitions per SYM column.  The runtime path keeps one dictionary per
     * column (its id order is the serial walk's); a domain target has no
     * order to keep, so the heavy columns are split by hash until the
     * dedupe tasks cover the pool about twice over. */
    int n_part = 1;
    if (ctx->dom && par && n_sym > 0) {
        int64_t want = (int64_t)ray_pool_total_workers(pool) * 2 / n_sym;
        while (n_part * 2 <= want && n_part < 16) n_part *= 2;
        while (n_part > 1 && (int64_t)n_fill + (int64_t)n_sym * n_part > (int64_t)RAY_POOL_INIT_TASKS)
            n_part /= 2;
    }
    int part_shift = 32;
    for (int q = n_part; q > 1; q >>= 1) part_shift--;

    ray_t* dicts_hdr = NULL;
    csv_dedup_t* dicts = NULL;
    if (n_sym > 0) {
        dicts = (csv_dedup_t*)scratch_calloc(&dicts_hdr,
                    (size_t)n_sym * (size_t)n_part * sizeof(csv_dedup_t));
        if (!dicts) return false;
    }

    ctx->fill_cols = fill_cols;
    ctx->n_fill    = n_fill;
    ctx->fill_ok   = fill_ok;
    ctx->n_sym     = n_sym;
    ctx->empties   = empties;
    ctx->intern_ok = true;
    ctx->dd.str_refs  = ctx->str_refs;
    ctx->dd.col_data  = ctx->col_data;
    ctx->dd.cols      = sym_cols;
    ctx->dd.dicts     = dicts;
    ctx->dd.n_rows    = ctx->n_rows;
    ctx->dd.empty_gid = 0;
    ctx->dd.empties   = ctx->empties;
    ctx->dd.dom       = ctx->dom;
    ctx->dd.n_part    = n_part;
    ctx->dd.part_shift = part_shift;
    ctx->dd.nul_col   = -1;

    /* Slice the phase: dedupe+fill is the bulk, the serial intern touches only
     * distinct strings, the remap is one linear pass per SYM column.  Measured
     * roughly 60 / 10 / 30 on the 8 GB file. */
    uint64_t w1 = prog_len * 6 / 10;
    uint64_t w2 = prog_len / 10;

    int64_t n_tasks = (int64_t)n_fill + (int64_t)n_sym * n_part;
    par = par && n_tasks > 0 && n_tasks <= (int64_t)RAY_POOL_INIT_TASKS;

    if (prog_len) ray_progress_span_phase("finalize", prog_base, w1);
    uint64_t skips = ray_pool_skips(pool);
    if (par) ray_pool_dispatch_n(pool, csv_finalize_task, ctx, (uint32_t)n_tasks);
    else for (int64_t i = 0; i < n_tasks; i++) csv_finalize_task(ctx, 0, i, i + 1);
    /* Cancellation drains the ticket queue WITHOUT running fn, so a skipped
     * dedupe leaves dicts[i].done == false and codes unwritten.  Bail here
     * rather than letting step B fall back on 105 columns' worth of scratch we
     * are about to throw away; the pool's flag alone skips them too, and the
     * load then answers cancel (ctx->skipped, #2210). */
    if ((ctx->skipped = ray_pool_skipped(pool, skips)) || ray_interrupted()) goto fail;

    if (prog_len) ray_progress_span_phase("intern", prog_base + w1, w2);
    ctx->intern_ok = csv_intern_dicts(&ctx->dd, n_sym, ctx->sym_max_ids,
                                      prog_base + w1, w2);
    /* The batch intern gives up on a cancel's flag even when a dispatch of
     * its own skipped nothing (ray_sym_domain_intern_batch), as when the
     * cancel came after the finalize dispatch above ran whole: the load
     * answers cancel then, not a failure of its own (#2210). */
    if (!ctx->intern_ok && pool &&
        atomic_load_explicit(&pool->cancelled, memory_order_relaxed))
        ctx->skipped = true;
    if (!ctx->intern_ok || ray_interrupted()) goto fail;

    if (n_sym > 0) {
        if (prog_len)
            ray_progress_span_phase("sym ids", prog_base + w1 + w2,
                                    prog_len - w1 - w2);
        if (par) ray_pool_dispatch_n(pool, csv_dedup_map_task, &ctx->dd,
                                     (uint32_t)n_sym);
        else for (int64_t i = 0; i < n_sym; i++)
            csv_dedup_map_task(&ctx->dd, 0, i, i + 1);
        if ((ctx->skipped = ray_pool_skipped(pool, skips)) || ray_interrupted()) goto fail;
    }

    for (int i = 0; i < n_sym * n_part; i++) csv_dedup_release(&dicts[i]);
    scratch_free(dicts_hdr);
    for (int i = 0; i < n_fill; i++) if (!fill_ok[i]) return false;
    return true;

fail:
    for (int i = 0; i < n_sym * n_part; i++) csv_dedup_release(&dicts[i]);
    scratch_free(dicts_hdr);
    return false;
}

/* --------------------------------------------------------------------------
 * Parallel parse context and callback
 * -------------------------------------------------------------------------- */

/* The first bad row a strict parse saw (#1885); row INT64_MAX: none. */
enum { CSV_BAD_CELLS = 1, CSV_BAD_CELL, CSV_BAD_AFTER_QUOTE, CSV_BAD_UNCLOSED,
       CSV_BAD_RANGE, CSV_BAD_NULLV, CSV_BAD_PRECISION,
       CSV_BAD_UNDERFLOW };
typedef struct {
    int64_t row;
    int32_t col;        /* the bad cell's column; -1 for CSV_BAD_CELLS */
    uint8_t kind;
} csv_bad_t;

typedef struct {
    const char*       buf;
    size_t            buf_size;
    const int64_t*    row_offsets;
    int64_t           n_rows;
    int               n_cols;
    char              delim;
    const csv_type_t* col_types;
    const int8_t*     resolved_types;
    void**            col_data;     /* non-const: workers write parsed values into columns */
    csv_strref_t**    str_refs;     /* [n_cols] — strref arrays for string columns, NULL for others */
    bool*             worker_had_null; /* [n_workers * n_cols] */
    csv_esc_block_t** worker_esc;   /* [n_workers]: escaped STR copies each kept */
    _Atomic(bool)*    esc_oom;      /* set when a copy could not be kept: the load fails */
    /* strict only (#1885); last, so the default parse's offsets are as they were */
    csv_bad_t*        worker_bad;   /* [n_workers]: the first bad row each saw */
    size_t            rows_end;     /* where the last row ends: the next chunk's start */
} csv_par_ctx_t;

/* Strict mode (#1885): which rows a strict load refuses.  A row is cut into
 * cells as the lenient reader cuts it; a cell is a field ended by the
 * delimiter, the line end or the end of the file, so a row has one cell more
 * than the delimiters it holds before its line end, and a blank line is one
 * empty cell.  A row is bad when its cell count is not the schema's, when a
 * quoted cell has text after its closing quote or no closing quote, or when
 * a non-empty cell does not parse as its column's type -- exactly the cells
 * the lenient reader turns into nulls (or, for B8 and U8, which hold none,
 * into false and 0).  A number out of its column's range -- which the
 * lenient reader wraps (300 in a U8 is 44), stores as the null sentinel
 * (INT16_MIN in an I16), or turns into an infinity (1e39 in an F32) -- is
 * bad too: a wrapped value is worse than a null.  (Out-of-range I64 and
 * non-finite F64 text already parses to a null.)  An empty cell is a null
 * in both modes. */
static bool csv_quote_closed(const char* p, const char* buf_end) {
    for (p++; p < buf_end; p++) {
        if (*p != '"') continue;
        if (p + 1 < buf_end && p[1] == '"') { p++; continue; }
        return true;
    }
    return false;
}

/* After the scan of a field that started at p0 and ended at p: did it end on
 * the delimiter (another cell follows), and is the cell well formed? */
RAY_INLINE bool csv_strict_cell_end(const char* p0, const char* p,
                                    const char* row_end, const char* buf_end,
                                    char delim, uint8_t* kind) {
    if (p0 < buf_end && *p0 == '"' && !csv_quote_closed(p0, buf_end)) {
        *kind = CSV_BAD_UNCLOSED;
        return false;
    }
    if (p > p0 && p[-1] == delim) return true;
    if (p < row_end && p < buf_end && *p != '\n' && *p != '\r')
        *kind = CSV_BAD_AFTER_QUOTE;
    return false;
}

static void csv_parse_fn(void* arg, uint32_t worker_id,
                          int64_t start, int64_t end_row) {
    csv_par_ctx_t* ctx = (csv_par_ctx_t*)arg;
    char esc_buf[8192];
    const char* buf_end = ctx->buf + ctx->buf_size;
    bool* my_had_null = &ctx->worker_had_null[(size_t)worker_id * (size_t)ctx->n_cols];
    csv_esc_block_t** my_esc = &ctx->worker_esc[worker_id];

    for (int64_t row = start; row < end_row; row++) {
        if (RAY_UNLIKELY(((row - start) & 1023) == 0 && ray_interrupted()))
            return;
        const char* p = ctx->buf + ctx->row_offsets[row];
        const char* row_end = (row + 1 < ctx->n_rows)
            ? ctx->buf + ctx->row_offsets[row + 1]
            : buf_end;

        for (int c = 0; c < ctx->n_cols; c++) {
            /* Guard: if past row boundary, fill remaining columns with defaults + null */
            if (p >= row_end) {
                for (; c < ctx->n_cols; c++) {
                    switch (ctx->col_types[c]) {
                        case CSV_TYPE_BOOL: ((uint8_t*)ctx->col_data[c])[row] = 0; break;
                        case CSV_TYPE_U8:   ((uint8_t*)ctx->col_data[c])[row] = 0; break;
                        case CSV_TYPE_I16:  ((int16_t*)ctx->col_data[c])[row] = NULL_I16; break;
                        case CSV_TYPE_I32:  ((int32_t*)ctx->col_data[c])[row] = NULL_I32; break;
                        case CSV_TYPE_I64:  ((int64_t*)ctx->col_data[c])[row] = NULL_I64; break;
                        case CSV_TYPE_F32:  ((float*)ctx->col_data[c])[row] = NULL_F32; break;
                        case CSV_TYPE_F64:  ((double*)ctx->col_data[c])[row] = NULL_F64; break;
                        case CSV_TYPE_DATE: ((int32_t*)ctx->col_data[c])[row] = NULL_I32; break;
                        case CSV_TYPE_TIME: ((int32_t*)ctx->col_data[c])[row] = NULL_I32; break;
                        case CSV_TYPE_TIMESPAN:
                        case CSV_TYPE_TIMESTAMP:
                            ((int64_t*)ctx->col_data[c])[row] = NULL_I64; break;
                        case CSV_TYPE_GUID:
                            memset((uint8_t*)ctx->col_data[c] + (size_t)row * 16, 0, 16);
                            break;
                        case CSV_TYPE_STR:
                            ctx->str_refs[c][row].ptr = NULL;
                            ctx->str_refs[c][row].len = 0;
                            break;
                        default: break;
                    }
                    /* BOOL/U8 are non-nullable; empty cells store 0/false. */
                    if (ctx->col_types[c] != CSV_TYPE_BOOL &&
                        ctx->col_types[c] != CSV_TYPE_U8) {
                        my_had_null[c] = true;
                    }
                }
                break;
            }

            const char* fld;
            size_t flen;
            char* dyn_esc = NULL;
            p = scan_field(p, buf_end, ctx->delim, &fld, &flen, esc_buf, &dyn_esc);

            switch (ctx->col_types[c]) {
                case CSV_TYPE_BOOL: {
                    /* BOOL is non-nullable; fast_bool returns 0 for
                     * empty / unparseable input and we store it as-is. */
                    bool is_null;
                    uint8_t v = fast_bool(fld, flen, &is_null);
                    ((uint8_t*)ctx->col_data[c])[row] = v;
                    break;
                }
                case CSV_TYPE_I64: {
                    bool is_null;
                    int64_t v = fast_i64_lenient(fld, flen, &is_null);
                    ((int64_t*)ctx->col_data[c])[row] = is_null ? NULL_I64 : v;
                    if (is_null) my_had_null[c] = true;
                    break;
                }
                case CSV_TYPE_U8: {
                    /* U8 is non-nullable; fast_i64 returns 0 for
                     * empty / unparseable input and we store it as-is. */
                    bool is_null;
                    int64_t v = fast_i64(fld, flen, &is_null);
                    /* a number outside the type stores 0 too, as text
                     * that does not parse */
                    ((uint8_t*)ctx->col_data[c])[row] = (uint64_t)v > UINT8_MAX ? 0 : (uint8_t)v;
                    break;
                }
                case CSV_TYPE_I16: {
                    bool is_null;
                    int64_t v = fast_i64_raw(fld, flen, &is_null);
                    ((int16_t*)ctx->col_data[c])[row] = is_null ? NULL_I16 : (int16_t)v;
                    /* a number outside the type reads as null, as text
                     * that does not parse, and the minimum, the type's null,
                     * marks the column as having nulls; up to 4 bytes
                     * always fit, so both are tested only with the null, in
                     * one branch */
                    if (RAY_UNLIKELY(is_null | (flen > 4))) {
                        if (!is_null && v > INT16_MIN && v <= INT16_MAX) break;
                        ((int16_t*)ctx->col_data[c])[row] = NULL_I16;
                        my_had_null[c] = true;
                    }
                    break;
                }
                case CSV_TYPE_I32: {
                    bool is_null;
                    int64_t v = fast_i64_raw(fld, flen, &is_null);
                    ((int32_t*)ctx->col_data[c])[row] = is_null ? NULL_I32 : (int32_t)v;
                    /* a number outside the type reads as null, as text
                     * that does not parse, and the minimum, the type's null,
                     * marks the column as having nulls; up to 9 bytes
                     * always fit, so both are tested only with the null, in
                     * one branch */
                    if (RAY_UNLIKELY(is_null | (flen > 9))) {
                        if (!is_null && v > INT32_MIN && v <= INT32_MAX) break;
                        ((int32_t*)ctx->col_data[c])[row] = NULL_I32;
                        my_had_null[c] = true;
                    }
                    break;
                }
                case CSV_TYPE_F64: {
                    bool is_null;
                    double v = fast_f64(fld, flen, &is_null);
                    ((double*)ctx->col_data[c])[row] = is_null ? NULL_F64 : v;
                    if (is_null) my_had_null[c] = true;
                    break;
                }
                case CSV_TYPE_F32: {
                    bool is_null;
                    double v = fast_f64(fld, flen, &is_null);
                    ((float*)ctx->col_data[c])[row] = is_null ? NULL_F32 : (float)v;
                    if (is_null) my_had_null[c] = true;
                    /* past the type's range (from FLT_MAX and half its
                     * last place, which rounds to an infinity) a null, as
                     * the double's non-finite values are */
                    if (RAY_UNLIKELY(fabs(v) >= 0x1.ffffffp127)) {
                        ((float*)ctx->col_data[c])[row] = NULL_F32;
                        my_had_null[c] = true;
                    }
                    break;
                }
                case CSV_TYPE_DATE: {
                    bool is_null;
                    int32_t v = fast_date(fld, flen, &is_null);
                    ((int32_t*)ctx->col_data[c])[row] = is_null ? NULL_I32 : v;
                    if (is_null) my_had_null[c] = true;
                    break;
                }
                case CSV_TYPE_TIME: {
                    bool is_null;
                    int32_t v = fast_time_lenient(fld, flen, &is_null);
                    ((int32_t*)ctx->col_data[c])[row] = is_null ? NULL_I32 : v;
                    if (is_null) my_had_null[c] = true;
                    break;
                }
                case CSV_TYPE_TIMESPAN: {
                    bool is_null;
                    int64_t v = fast_timespan(fld, flen, &is_null);
                    ((int64_t*)ctx->col_data[c])[row] = is_null ? NULL_I64 : v;
                    if (is_null) my_had_null[c] = true;
                    /* a duration outside the type reads as null */
                    if (RAY_UNLIKELY(csv_timespan_six_days(fld, flen)) && !is_null &&
                        !csv_timespan_fits(fld, flen)) {
                        ((int64_t*)ctx->col_data[c])[row] = NULL_I64;
                        my_had_null[c] = true;
                    }
                    break;
                }
                case CSV_TYPE_TIMESTAMP: {
                    bool is_null;
                    int64_t v = fast_timestamp_lenient(fld, flen, &is_null);
                    ((int64_t*)ctx->col_data[c])[row] = is_null ? NULL_I64 : v;
                    if (is_null) my_had_null[c] = true;
                    break;
                }
                case CSV_TYPE_GUID: {
                    bool is_null;
                    uint8_t* slot = (uint8_t*)ctx->col_data[c] + (size_t)row * 16;
                    fast_guid(fld, flen, slot, &is_null);
                    if (is_null) {
                        memset(slot, 0, 16);
                        my_had_null[c] = true;
                    } else if (RAY_UNLIKELY(csv_guid_text_zero(fld))) {
                        /* the all-zero GUID is the type's null */
                        my_had_null[c] = true;
                    }
                    break;
                }
                case CSV_TYPE_STR: {
                    if (flen == 0) {
                        ctx->str_refs[c][row].ptr = NULL;
                        ctx->str_refs[c][row].len = 0;
                        my_had_null[c] = true;
                    } else {
                        /* fld may point into esc_buf (stack) or dyn_esc (freed
                         * below), both gone before csv_fill_str_col reads the
                         * strref: keep a copy (#1890).  Out of memory the load
                         * fails with oom; the cell is never kept wrong. */
                        if (fld < ctx->buf || fld >= buf_end) {
                            fld = csv_keep_escaped(my_esc, fld, flen);
                            if (RAY_UNLIKELY(!fld)) {
                                flen = 0;
                                atomic_store_explicit(ctx->esc_oom, true, memory_order_relaxed);
                            }
                        }
                        ctx->str_refs[c][row].ptr = fld;
                        ctx->str_refs[c][row].len = (uint32_t)flen;
                        /* SYM columns are deduplicated by hash right after
                         * the parse; hash here while the bytes are hot. */
                        if (ctx->resolved_types[c] == RAY_SYM)
                            ctx->str_refs[c][row].hash = (uint32_t)ray_hash_bytes(fld, flen);
                    }
                    break;
                }
                default:
                    break;
            }
            if (RAY_UNLIKELY(dyn_esc != NULL)) ray_sys_free(dyn_esc);
        }
    }
}

/* Why a non-empty number cell did not parse: an integer or a finite-looking
 * float too big for the type is out of range; anything else is not one. */
static uint8_t csv_bad_int_kind(const char* p, size_t n) {
    size_t i = (n > 0 && (p[0] == '-' || p[0] == '+')) ? 1 : 0;
    if (i == n) return CSV_BAD_CELL;
    for (; i < n; i++) if (p[i] < '0' || p[i] > '9') return CSV_BAD_CELL;
    return CSV_BAD_RANGE;
}

/* A float text with a non-zero digit before its exponent: if it stores as
 * zero it underflowed (#1885 review).  Rounding to the nearest value, a
 * subnormal included, is not a loss; a non-zero text stored as 0 is. */
static bool csv_float_text_nonzero(const char* p, size_t n) {
    for (size_t i = 0; i < n && p[i] != 'e' && p[i] != 'E'; i++)
        if (p[i] >= '1' && p[i] <= '9') return true;
    return false;
}

static uint8_t csv_bad_float_kind(const char* p, size_t n) {
    bool digit = false;
    for (size_t i = 0; i < n; i++) if (p[i] >= '0' && p[i] <= '9') { digit = true; break; }
    double v;
    return digit && ray_parse_f64(p, n, &v) == n ? CSV_BAD_RANGE : CSV_BAD_CELL;
}

/* Temporal cells the lenient parsers take but store as something other than
 * the text says (#1885 review): an instant or a duration past the type's
 * range, which the arithmetic wraps, and fraction digits past the type's
 * precision, which are dropped.  Called after a lenient parse succeeded. */

/* Every fraction digit past the first `keep` (the one '.' a TIME, TIMESPAN
 * or TIMESTAMP holds) is a zero. */
/* The same for a cell whose fraction ends it (TIME, TIMESPAN): read back
 * from the end, so only the fraction's digits are looked at. */
RAY_INLINE bool csv_frac_tail_kept(const char* p, size_t n, unsigned keep) {
    size_t i = n;
    while (i > 0 && p[i - 1] >= '0' && p[i - 1] <= '9') i--;
    if (i == 0 || p[i - 1] != '.' || n - i <= keep) return true;
    for (size_t k = i + keep; k < n; k++)
        if (p[k] != '0') return false;
    return true;
}

static bool csv_frac_kept(const char* p, size_t n, unsigned keep) {
    const char* dot = memchr(p, '.', n);
    if (!dot) return true;
    unsigned i = 0;
    for (const char* q = dot + 1; q < p + n && *q >= '0' && *q <= '9'; q++, i++)
        if (i >= keep && *q != '0') return false;
    return true;
}

/* The strict parse: csv_parse_fn with the checks above, which also records
 * each worker's first bad row.  A copy rather than a flag on csv_parse_fn,
 * so that the default parse, here and in csv_parse_serial, is the same
 * machine code it was before. */
static void csv_parse_fn_strict(void* arg, uint32_t worker_id,
                                int64_t start, int64_t end_row) {
    csv_par_ctx_t* ctx = (csv_par_ctx_t*)arg;
    /* the context in locals: a column store could alias it */
    const char* const          buf = ctx->buf;
    const int64_t* const       row_offsets = ctx->row_offsets;
    const int64_t              n_rows = ctx->n_rows;
    const int                  n_cols = ctx->n_cols;
    const char                 delim = ctx->delim;
    const csv_type_t* const    col_types = ctx->col_types;
    const int8_t* const        resolved_types = ctx->resolved_types;
    void* const* const         col_data = ctx->col_data;
    csv_strref_t* const* const str_refs = ctx->str_refs;
    char esc_buf[8192];
    const char* buf_end = buf + ctx->buf_size;
    const char* last_end = buf + ctx->rows_end;
    bool* my_had_null = &ctx->worker_had_null[(size_t)worker_id * (size_t)n_cols];
    csv_esc_block_t** my_esc = &ctx->worker_esc[worker_id];

    for (int64_t row = start; row < end_row; row++) {
        if (RAY_UNLIKELY(((row - start) & 1023) == 0 && ray_interrupted()))
            return;
        const char* p = buf + row_offsets[row];
        const char* row_end = (row + 1 < n_rows)
            ? buf + row_offsets[row + 1]
            : last_end;
        /* the cells seen, and the row's first bad cell */
        int cells = 1;
        bool more = true;
        int bad_col = -1;
        uint8_t bad_kind = 0;

        for (int c = 0; c < n_cols; c++) {
            /* Guard: if past row boundary, fill remaining columns with defaults + null */
            if (p >= row_end) {
                for (; c < n_cols; c++) {
                    switch (col_types[c]) {
                        case CSV_TYPE_BOOL: ((uint8_t*)col_data[c])[row] = 0; break;
                        case CSV_TYPE_U8:   ((uint8_t*)col_data[c])[row] = 0; break;
                        case CSV_TYPE_I16:  ((int16_t*)col_data[c])[row] = NULL_I16; break;
                        case CSV_TYPE_I32:  ((int32_t*)col_data[c])[row] = NULL_I32; break;
                        case CSV_TYPE_I64:  ((int64_t*)col_data[c])[row] = NULL_I64; break;
                        case CSV_TYPE_F32:  ((float*)col_data[c])[row] = NULL_F32; break;
                        case CSV_TYPE_F64:  ((double*)col_data[c])[row] = NULL_F64; break;
                        case CSV_TYPE_DATE: ((int32_t*)col_data[c])[row] = NULL_I32; break;
                        case CSV_TYPE_TIME: ((int32_t*)col_data[c])[row] = NULL_I32; break;
                        case CSV_TYPE_TIMESPAN:
                        case CSV_TYPE_TIMESTAMP:
                            ((int64_t*)col_data[c])[row] = NULL_I64; break;
                        case CSV_TYPE_GUID:
                            memset((uint8_t*)col_data[c] + (size_t)row * 16, 0, 16);
                            break;
                        case CSV_TYPE_STR:
                            str_refs[c][row].ptr = NULL;
                            str_refs[c][row].len = 0;
                            break;
                        default: break;
                    }
                    /* BOOL/U8 are non-nullable; empty cells store 0/false. */
                    if (col_types[c] != CSV_TYPE_BOOL &&
                        col_types[c] != CSV_TYPE_U8) {
                        my_had_null[c] = true;
                    }
                }
                break;
            }

            const char* fld;
            size_t flen;
            char* dyn_esc = NULL;
            const char* p0 = p;
            p = scan_field(p, buf_end, delim, &fld, &flen, esc_buf, &dyn_esc);
            {
                uint8_t k = 0;
                bool delim_end = csv_strict_cell_end(p0, p, row_end, buf_end,
                                                     delim, &k);
                if (k && bad_col < 0) { bad_col = c; bad_kind = k; }
                if (more && delim_end) cells++;
                else more = false;
            }

            switch (col_types[c]) {
                case CSV_TYPE_BOOL: {
                    /* BOOL is non-nullable; fast_bool returns 0 for
                     * empty / unparseable input and we store it as-is. */
                    bool is_null;
                    uint8_t v = fast_bool(fld, flen, &is_null);
                    ((uint8_t*)col_data[c])[row] = v;
                    if (is_null && flen > 0 && bad_col < 0) { bad_col = c; bad_kind = CSV_BAD_CELL; }
                    break;
                }
                case CSV_TYPE_I64: {
                    bool is_null;
                    int64_t v = fast_i64(fld, flen, &is_null);
                    ((int64_t*)col_data[c])[row] = is_null ? NULL_I64 : v;
                    /* INT64_MIN parses, but it is the null sentinel */
                    if (!is_null && v == INT64_MIN && bad_col < 0) { bad_col = c; bad_kind = CSV_BAD_NULLV; }
                    if (is_null) {
                        my_had_null[c] = true;
                        if (flen > 0 && bad_col < 0) { bad_col = c; bad_kind = csv_bad_int_kind(fld, flen); }
                    }
                    break;
                }
                case CSV_TYPE_U8: {
                    /* U8 is non-nullable; fast_i64 returns 0 for
                     * empty / unparseable input and we store it as-is. */
                    bool is_null;
                    int64_t v = fast_i64(fld, flen, &is_null);
                    ((uint8_t*)col_data[c])[row] = (uint8_t)v;
                    if (is_null && flen > 0 && bad_col < 0) { bad_col = c; bad_kind = csv_bad_int_kind(fld, flen); }
                    else if (!is_null && (v < 0 || v > 255) && bad_col < 0) { bad_col = c; bad_kind = CSV_BAD_RANGE; }
                    break;
                }
                case CSV_TYPE_I16: {
                    bool is_null;
                    int64_t v = fast_i64(fld, flen, &is_null);
                    ((int16_t*)col_data[c])[row] = is_null ? NULL_I16 : (int16_t)v;
                    if (!is_null && (v < INT16_MIN || v > INT16_MAX) && bad_col < 0) { bad_col = c; bad_kind = CSV_BAD_RANGE; }
                    else if (!is_null && v == INT16_MIN && bad_col < 0) { bad_col = c; bad_kind = CSV_BAD_NULLV; }
                    if (is_null) {
                        my_had_null[c] = true;
                        if (flen > 0 && bad_col < 0) { bad_col = c; bad_kind = csv_bad_int_kind(fld, flen); }
                    }
                    break;
                }
                case CSV_TYPE_I32: {
                    bool is_null;
                    int64_t v = fast_i64(fld, flen, &is_null);
                    ((int32_t*)col_data[c])[row] = is_null ? NULL_I32 : (int32_t)v;
                    if (!is_null && (v < INT32_MIN || v > INT32_MAX) && bad_col < 0) { bad_col = c; bad_kind = CSV_BAD_RANGE; }
                    else if (!is_null && v == INT32_MIN && bad_col < 0) { bad_col = c; bad_kind = CSV_BAD_NULLV; }
                    if (is_null) {
                        my_had_null[c] = true;
                        if (flen > 0 && bad_col < 0) { bad_col = c; bad_kind = csv_bad_int_kind(fld, flen); }
                    }
                    break;
                }
                case CSV_TYPE_F64: {
                    bool is_null;
                    double v = fast_f64(fld, flen, &is_null);
                    ((double*)col_data[c])[row] = is_null ? NULL_F64 : v;
                    if (!is_null && v == 0.0 && bad_col < 0 && csv_float_text_nonzero(fld, flen)) {
                        bad_col = c; bad_kind = CSV_BAD_UNDERFLOW;
                    }
                    if (is_null) {
                        my_had_null[c] = true;
                        if (flen > 0 && bad_col < 0) { bad_col = c; bad_kind = csv_bad_float_kind(fld, flen); }
                    }
                    break;
                }
                case CSV_TYPE_F32: {
                    bool is_null;
                    double v = fast_f64(fld, flen, &is_null);
                    ((float*)col_data[c])[row] = is_null ? NULL_F32 : (float)v;
                    if (!is_null && !isfinite((float)v) && bad_col < 0) { bad_col = c; bad_kind = CSV_BAD_RANGE; }
                    else if (!is_null && (float)v == 0.0f && bad_col < 0 && csv_float_text_nonzero(fld, flen)) {
                        bad_col = c; bad_kind = CSV_BAD_UNDERFLOW;
                    }
                    if (is_null) {
                        my_had_null[c] = true;
                        if (flen > 0 && bad_col < 0) { bad_col = c; bad_kind = csv_bad_float_kind(fld, flen); }
                    }
                    break;
                }
                case CSV_TYPE_DATE: {
                    bool is_null;
                    int32_t v = fast_date(fld, flen, &is_null);
                    ((int32_t*)col_data[c])[row] = is_null ? NULL_I32 : v;
                    if (is_null) {
                        my_had_null[c] = true;
                        if (flen > 0 && bad_col < 0) { bad_col = c; bad_kind = CSV_BAD_CELL; }
                    }
                    break;
                }
                case CSV_TYPE_TIME: {
                    bool is_null;
                    int32_t v = fast_time(fld, flen, &is_null);
                    ((int32_t*)col_data[c])[row] = is_null ? NULL_I32 : v;
                    if (!is_null && bad_col < 0) {
                        if (v == NULL_I32) { bad_col = c; bad_kind = CSV_BAD_NULLV; }
                        /* "H:MM:SS.ddd" is 11: only a longer cell has more digits */
                        else if (flen > 11 && !csv_frac_tail_kept(fld, flen, 3)) { bad_col = c; bad_kind = CSV_BAD_PRECISION; }
                    }
                    if (is_null) {
                        my_had_null[c] = true;
                        if (flen > 0 && bad_col < 0) { bad_col = c; bad_kind = CSV_BAD_CELL; }
                    }
                    break;
                }
                case CSV_TYPE_TIMESPAN: {
                    bool is_null;
                    int64_t v = fast_timespan(fld, flen, &is_null);
                    ((int64_t*)col_data[c])[row] = is_null ? NULL_I64 : v;
                    if (!is_null && bad_col < 0) {
                        if (!csv_timespan_fits(fld, flen)) { bad_col = c; bad_kind = CSV_BAD_RANGE; }
                        /* "0D00:00:00.123456789" is 20 */
                        else if (flen > 20 && !csv_frac_tail_kept(fld, flen, 9)) { bad_col = c; bad_kind = CSV_BAD_PRECISION; }
                    }
                    if (is_null) {
                        my_had_null[c] = true;
                        if (flen > 0 && bad_col < 0) {
                            bad_col = c;
                            bad_kind = flen == 3 && memcmp(fld, "0Nn", 3) == 0 ? CSV_BAD_NULLV : CSV_BAD_CELL;
                        }
                    }
                    break;
                }
                case CSV_TYPE_TIMESTAMP: {
                    bool is_null;
                    /* parsed with checked arithmetic: past the type's range
                     * fast_timestamp's overflows */
                    int64_t v = 0;
                    int cls = csv_strict_timestamp(fld, flen, &v);
                    is_null = cls != CSV_TS_OK;
                    ((int64_t*)col_data[c])[row] = is_null ? NULL_I64 : v;
                    if (cls == CSV_TS_RANGE && bad_col < 0) { bad_col = c; bad_kind = CSV_BAD_RANGE; }
                    if (!is_null && bad_col < 0) {
                        if (v == NULL_I64) { bad_col = c; bad_kind = CSV_BAD_NULLV; }
                        /* 19 + '.' + 9 digits: only a longer cell has more */
                        else if (flen > 29 && !csv_frac_kept(fld, flen, 9)) { bad_col = c; bad_kind = CSV_BAD_PRECISION; }
                    }
                    if (is_null) {
                        my_had_null[c] = true;
                        if (flen > 0 && bad_col < 0) { bad_col = c; bad_kind = CSV_BAD_CELL; }
                    }
                    break;
                }
                case CSV_TYPE_GUID: {
                    bool is_null;
                    uint8_t* slot = (uint8_t*)col_data[c] + (size_t)row * 16;
                    fast_guid(fld, flen, slot, &is_null);
                    if (!is_null && bad_col < 0) {
                        static const uint8_t zero[16];
                        if (memcmp(slot, zero, 16) == 0) { bad_col = c; bad_kind = CSV_BAD_NULLV; }
                    }
                    if (is_null) {
                        memset(slot, 0, 16);
                        my_had_null[c] = true;
                        if (flen > 0 && bad_col < 0) { bad_col = c; bad_kind = CSV_BAD_CELL; }
                    }
                    break;
                }
                case CSV_TYPE_STR: {
                    if (flen == 0) {
                        str_refs[c][row].ptr = NULL;
                        str_refs[c][row].len = 0;
                        my_had_null[c] = true;
                    } else {
                        /* fld may point into esc_buf (stack) or dyn_esc (freed
                         * below), both gone before csv_fill_str_col reads the
                         * strref: keep a copy (#1890).  Out of memory the load
                         * fails with oom; the cell is never kept wrong. */
                        if (fld < buf || fld >= buf_end) {
                            fld = csv_keep_escaped(my_esc, fld, flen);
                            if (RAY_UNLIKELY(!fld)) {
                                flen = 0;
                                atomic_store_explicit(ctx->esc_oom, true, memory_order_relaxed);
                            }
                        }
                        str_refs[c][row].ptr = fld;
                        str_refs[c][row].len = (uint32_t)flen;
                        /* SYM columns are deduplicated by hash right after
                         * the parse; hash here while the bytes are hot. */
                        if (resolved_types[c] == RAY_SYM)
                            str_refs[c][row].hash = (uint32_t)ray_hash_bytes(fld, flen);
                    }
                    break;
                }
                default:
                    break;
            }
            if (RAY_UNLIKELY(dyn_esc != NULL)) ray_sys_free(dyn_esc);
        }
        {
            /* A malformed quote is reported first: it is what cut the
             * cells.  Then a wrong cell count, then an unparsed cell. */
            if ((bad_kind == CSV_BAD_CELL || bad_kind == CSV_BAD_RANGE ||
                 bad_kind == CSV_BAD_NULLV || bad_kind == CSV_BAD_PRECISION ||
                 bad_kind == CSV_BAD_UNDERFLOW) &&
                cells != n_cols) bad_kind = 0;
            csv_bad_t* bad = &ctx->worker_bad[worker_id];
            if ((bad_kind || cells != n_cols) && row < bad->row) {
                bad->row  = row;
                bad->kind = bad_kind ? bad_kind : (uint8_t)CSV_BAD_CELLS;
                bad->col  = bad_kind ? bad_col : -1;
            }
        }
    }
}

/* --------------------------------------------------------------------------
 * Serial parse fallback (small files or no thread pool)
 * -------------------------------------------------------------------------- */

/* Not inlined into its one caller, csv_parse_all: inlined there it ran more
 * instructions per row than it does on its own. */
CSV_NOINLINE static bool csv_parse_serial(const char* buf, size_t buf_size,
                              const int64_t* row_offsets, int64_t n_rows,
                              int n_cols, char delim,
                              const csv_type_t* col_types,
                              const int8_t* resolved_types,
                              void** col_data,
                              csv_strref_t** str_refs,
                              bool* col_had_null,
                              csv_esc_block_t** my_esc,
                              _Atomic(bool)* esc_oom) {
    char esc_buf[8192];
    const char* buf_end = buf + buf_size;

    for (int64_t row = 0; row < n_rows; row++) {
        if (RAY_UNLIKELY((row & 1023) == 0 && ray_interrupted()))
            return false;
        const char* p = buf + row_offsets[row];
        const char* row_end = (row + 1 < n_rows)
            ? buf + row_offsets[row + 1]
            : buf_end;

        for (int c = 0; c < n_cols; c++) {
            /* Guard: if past row boundary, fill remaining columns with defaults + null */
            if (p >= row_end) {
                for (; c < n_cols; c++) {
                    switch (col_types[c]) {
                        case CSV_TYPE_BOOL: ((uint8_t*)col_data[c])[row] = 0; break;
                        case CSV_TYPE_U8:   ((uint8_t*)col_data[c])[row] = 0; break;
                        case CSV_TYPE_I16:  ((int16_t*)col_data[c])[row] = NULL_I16; break;
                        case CSV_TYPE_I32:  ((int32_t*)col_data[c])[row] = NULL_I32; break;
                        case CSV_TYPE_I64:  ((int64_t*)col_data[c])[row] = NULL_I64; break;
                        case CSV_TYPE_F32:  ((float*)col_data[c])[row] = NULL_F32; break;
                        case CSV_TYPE_F64:  ((double*)col_data[c])[row] = NULL_F64; break;
                        case CSV_TYPE_DATE: ((int32_t*)col_data[c])[row] = NULL_I32; break;
                        case CSV_TYPE_TIME: ((int32_t*)col_data[c])[row] = NULL_I32; break;
                        case CSV_TYPE_TIMESPAN:
                        case CSV_TYPE_TIMESTAMP:
                            ((int64_t*)col_data[c])[row] = NULL_I64; break;
                        case CSV_TYPE_GUID:
                            memset((uint8_t*)col_data[c] + (size_t)row * 16, 0, 16);
                            break;
                        case CSV_TYPE_STR:
                            str_refs[c][row].ptr = NULL;
                            str_refs[c][row].len = 0;
                            break;
                        default: break;
                    }
                    /* BOOL/U8 are non-nullable; empty cells store 0/false. */
                    if (col_types[c] != CSV_TYPE_BOOL &&
                        col_types[c] != CSV_TYPE_U8) {
                        col_had_null[c] = true;
                    }
                }
                break;
            }

            const char* fld;
            size_t flen;
            char* dyn_esc = NULL;
            p = scan_field(p, buf_end, delim, &fld, &flen, esc_buf, &dyn_esc);

            switch (col_types[c]) {
                case CSV_TYPE_BOOL: {
                    /* BOOL is non-nullable. */
                    bool is_null;
                    uint8_t v = fast_bool(fld, flen, &is_null);
                    ((uint8_t*)col_data[c])[row] = v;
                    break;
                }
                case CSV_TYPE_I64: {
                    bool is_null;
                    int64_t v = fast_i64_lenient(fld, flen, &is_null);
                    ((int64_t*)col_data[c])[row] = is_null ? NULL_I64 : v;
                    if (is_null) col_had_null[c] = true;
                    break;
                }
                case CSV_TYPE_U8: {
                    /* U8 is non-nullable. */
                    bool is_null;
                    int64_t v = fast_i64(fld, flen, &is_null);
                    /* a number outside the type stores 0 too, as text
                     * that does not parse */
                    ((uint8_t*)col_data[c])[row] = (uint64_t)v > UINT8_MAX ? 0 : (uint8_t)v;
                    break;
                }
                case CSV_TYPE_I16: {
                    bool is_null;
                    int64_t v = fast_i64_raw(fld, flen, &is_null);
                    ((int16_t*)col_data[c])[row] = is_null ? NULL_I16 : (int16_t)v;
                    /* a number outside the type reads as null, as text
                     * that does not parse, and the minimum, the type's null,
                     * marks the column as having nulls; up to 4 bytes
                     * always fit, so both are tested only with the null, in
                     * one branch */
                    if (RAY_UNLIKELY(is_null | (flen > 4))) {
                        if (!is_null && v > INT16_MIN && v <= INT16_MAX) break;
                        ((int16_t*)col_data[c])[row] = NULL_I16;
                        col_had_null[c] = true;
                    }
                    break;
                }
                case CSV_TYPE_I32: {
                    bool is_null;
                    int64_t v = fast_i64_raw(fld, flen, &is_null);
                    ((int32_t*)col_data[c])[row] = is_null ? NULL_I32 : (int32_t)v;
                    /* a number outside the type reads as null, as text
                     * that does not parse, and the minimum, the type's null,
                     * marks the column as having nulls; up to 9 bytes
                     * always fit, so both are tested only with the null, in
                     * one branch */
                    if (RAY_UNLIKELY(is_null | (flen > 9))) {
                        if (!is_null && v > INT32_MIN && v <= INT32_MAX) break;
                        ((int32_t*)col_data[c])[row] = NULL_I32;
                        col_had_null[c] = true;
                    }
                    break;
                }
                case CSV_TYPE_F64: {
                    bool is_null;
                    double v = fast_f64(fld, flen, &is_null);
                    ((double*)col_data[c])[row] = is_null ? NULL_F64 : v;
                    if (is_null) col_had_null[c] = true;
                    break;
                }
                case CSV_TYPE_F32: {
                    bool is_null;
                    double v = fast_f64(fld, flen, &is_null);
                    ((float*)col_data[c])[row] = is_null ? NULL_F32 : (float)v;
                    if (is_null) col_had_null[c] = true;
                    /* past the type's range (from FLT_MAX and half its
                     * last place, which rounds to an infinity) a null, as
                     * the double's non-finite values are */
                    if (RAY_UNLIKELY(fabs(v) >= 0x1.ffffffp127)) {
                        ((float*)col_data[c])[row] = NULL_F32;
                        col_had_null[c] = true;
                    }
                    break;
                }
                case CSV_TYPE_DATE: {
                    bool is_null;
                    int32_t v = fast_date(fld, flen, &is_null);
                    ((int32_t*)col_data[c])[row] = is_null ? NULL_I32 : v;
                    if (is_null) col_had_null[c] = true;
                    break;
                }
                case CSV_TYPE_TIME: {
                    bool is_null;
                    int32_t v = fast_time_lenient(fld, flen, &is_null);
                    ((int32_t*)col_data[c])[row] = is_null ? NULL_I32 : v;
                    if (is_null) col_had_null[c] = true;
                    break;
                }
                case CSV_TYPE_TIMESPAN: {
                    bool is_null;
                    int64_t v = fast_timespan(fld, flen, &is_null);
                    ((int64_t*)col_data[c])[row] = is_null ? NULL_I64 : v;
                    if (is_null) col_had_null[c] = true;
                    /* a duration outside the type reads as null */
                    if (RAY_UNLIKELY(csv_timespan_six_days(fld, flen)) && !is_null &&
                        !csv_timespan_fits(fld, flen)) {
                        ((int64_t*)col_data[c])[row] = NULL_I64;
                        col_had_null[c] = true;
                    }
                    break;
                }
                case CSV_TYPE_TIMESTAMP: {
                    bool is_null;
                    int64_t v = fast_timestamp_lenient(fld, flen, &is_null);
                    ((int64_t*)col_data[c])[row] = is_null ? NULL_I64 : v;
                    if (is_null) col_had_null[c] = true;
                    break;
                }
                case CSV_TYPE_GUID: {
                    bool is_null;
                    uint8_t* slot = (uint8_t*)col_data[c] + (size_t)row * 16;
                    fast_guid(fld, flen, slot, &is_null);
                    if (is_null) {
                        memset(slot, 0, 16);
                        col_had_null[c] = true;
                    } else if (RAY_UNLIKELY(csv_guid_text_zero(fld))) {
                        /* the all-zero GUID is the type's null */
                        col_had_null[c] = true;
                    }
                    break;
                }
                case CSV_TYPE_STR: {
                    if (flen == 0) {
                        str_refs[c][row].ptr = NULL;
                        str_refs[c][row].len = 0;
                        col_had_null[c] = true;
                    } else {
                        /* fld may point into esc_buf (stack) or dyn_esc (freed
                         * below), both gone before csv_fill_str_col reads the
                         * strref: keep a copy (#1890).  Out of memory the load
                         * fails with oom; the cell is never kept wrong. */
                        if (fld < buf || fld >= buf_end) {
                            fld = csv_keep_escaped(my_esc, fld, flen);
                            if (RAY_UNLIKELY(!fld)) {
                                flen = 0;
                                atomic_store_explicit(esc_oom, true, memory_order_relaxed);
                            }
                        }
                        str_refs[c][row].ptr = fld;
                        str_refs[c][row].len = (uint32_t)flen;
                        if (resolved_types[c] == RAY_SYM)
                            str_refs[c][row].hash = (uint32_t)ray_hash_bytes(fld, flen);
                    }
                    break;
                }
                default:
                    break;
            }
            if (RAY_UNLIKELY(dyn_esc != NULL)) ray_sys_free(dyn_esc);
        }
    }
    return true;
}

/* --------------------------------------------------------------------------
 * Parse every row: across the pool for a large file, else on this thread
 * (small files, no pool, or no memory for the per-worker flags).  The
 * per-column null/escaped flags are ORed into ctx's [n_cols] arrays.
 * strict: *bad is the file's first bad row (row INT64_MAX: none) -- the
 * smallest row any worker saw, so the parallel answer is the serial one.
 * -------------------------------------------------------------------------- */

/* False when a cancel skipped a task of the parse: its rows hold nothing
 * (#2210). */
static bool csv_parse_all(csv_par_ctx_t* ctx, bool strict, csv_bad_t* bad) {
    bad->row = INT64_MAX; bad->col = -1; bad->kind = 0;
    bool* col_had_null = ctx->worker_had_null;
    csv_esc_block_t** esc_out = ctx->worker_esc;
    int ncols = ctx->n_cols;
    ray_pool_t* pool = ray_pool_get();
    if (pool && ctx->n_rows > 8192) {
        uint32_t n_workers = ray_pool_total_workers(pool);
        size_t flags_sz = (size_t)n_workers * (size_t)ncols * sizeof(bool);
        size_t bad_sz = strict ? (size_t)n_workers * sizeof(csv_bad_t) : 0;
        size_t esc_sz = (size_t)n_workers * sizeof(csv_esc_block_t*);
        /* [bad: n_workers, strict only][esc: n_workers][had_null] */
        char* scratch = (char*)ray_sys_alloc(bad_sz + esc_sz + flags_sz);
        if (scratch) {
            csv_esc_block_t** worker_esc = (csv_esc_block_t**)(void*)(scratch + bad_sz);
            bool* worker_flags = (bool*)(void*)(scratch + bad_sz + esc_sz);
            memset(worker_esc, 0, esc_sz + flags_sz);
            csv_par_ctx_t pctx = *ctx;
            pctx.worker_had_null = worker_flags;
            pctx.worker_esc = worker_esc;
            pctx.worker_bad = NULL;
            if (strict) {
                pctx.worker_bad = (csv_bad_t*)(void*)scratch;
                for (uint32_t w = 0; w < n_workers; w++) pctx.worker_bad[w] = *bad;
            }
            uint64_t skips = ray_pool_skips(pool);
            ray_pool_dispatch(pool, strict ? csv_parse_fn_strict : csv_parse_fn,
                              &pctx, ctx->n_rows);
            bool all = !ray_pool_skipped(pool, skips);
            for (uint32_t w = 0; w < n_workers; w++) {
                for (int c = 0; c < ncols; c++) {
                    if (pctx.worker_had_null[(size_t)w * (size_t)ncols + (size_t)c])
                        col_had_null[c] = true;
                }
                /* the workers' blocks go to the caller, freed with the load */
                for (csv_esc_block_t* b = worker_esc[w]; b; ) {
                    csv_esc_block_t* next = b->next;
                    b->next = *esc_out;
                    *esc_out = b;
                    b = next;
                }
                if (strict && pctx.worker_bad[w].row < bad->row) *bad = pctx.worker_bad[w];
            }
            ray_sys_free(scratch);
            return all;
        }
    }
    if (strict) {
        csv_par_ctx_t sctx = *ctx;
        sctx.worker_bad = bad;
        csv_parse_fn_strict(&sctx, 0, 0, ctx->n_rows);
    } else {
        (void)csv_parse_serial(ctx->buf, ctx->buf_size, ctx->row_offsets, ctx->n_rows,
                               ctx->n_cols, ctx->delim, ctx->col_types,
                               ctx->resolved_types, ctx->col_data, ctx->str_refs,
                               col_had_null, esc_out, ctx->esc_oom);
    }
    return true;
}

/* Text for a strict error, written to `out` (NUL-terminated) in at most
 * `cap` bytes.  Whole units only: a quote, a backslash, \n \r \t (two bytes
 * each), any other control byte or a byte that does not start a complete
 * UTF-8 character (\xHH), or a whole UTF-8 character.  When the text does
 * not fit, or `more` says it goes on past `len`, the units that fit are
 * followed by "...", so the message is valid UTF-8 and no escape is cut.
 * Returns the bytes written. */
#define CSV_SHOW_MAX 40
static size_t csv_show(const char* p, size_t len, bool more, char* out, size_t cap) {
    size_t o = 0, i = 0;
    if (cap < 4) { out[0] = 0; return 0; }
    while (i < len) {
        unsigned char ch = (unsigned char)p[i];
        char unit[5];
        size_t ul, take = 1;
        if (ch == '"' || ch == '\\') { unit[0] = '\\'; unit[1] = (char)ch; ul = 2; }
        else if (ch == '\n') { unit[0] = '\\'; unit[1] = 'n'; ul = 2; }
        else if (ch == '\r') { unit[0] = '\\'; unit[1] = 'r'; ul = 2; }
        else if (ch == '\t') { unit[0] = '\\'; unit[1] = 't'; ul = 2; }
        else if (ch < 0x80 && ch >= 0x20 && ch != 0x7F) { unit[0] = (char)ch; ul = 1; }
        else {
            size_t n = ch >= 0xC2 && ch <= 0xDF ? 2 : ch >= 0xE0 && ch <= 0xEF ? 3
                     : ch >= 0xF0 && ch <= 0xF4 ? 4 : 0;
            bool whole = n > 0 && i + n <= len;
            for (size_t k = 1; whole && k < n; k++)
                whole = ((unsigned char)p[i + k] & 0xC0) == 0x80;
            if (whole) { memcpy(unit, p + i, n); ul = n; take = n; }
            else if (n > 0 && i + n > len && more) break;   /* cut by the capture */
            else { snprintf(unit, sizeof unit, "\\x%02x", ch); ul = 4; }
        }
        bool last = i + take >= len && !more;
        /* room for this unit, and for "..." unless it is the last one */
        if (o + ul + (last ? 0 : 3) > cap - 1) { more = true; break; }
        memcpy(out + o, unit, ul);
        o += ul;
        i += take;
    }
    if (more) { memcpy(out + o, "...", 3); o += 3; }
    out[o] = 0;
    return o;
}

/* The file's line `at` starts on, 1-based: the line ends before it, read
 * as the row scans read them -- left to right, csv_eol_len deciding each
 * one's length -- so a run such as CRLF then a lone CR is two (#1895).
 * Newlines inside quoted cells count too: the line is the one an editor
 * shows.  Error path only. */
static int64_t csv_line_of(const char* buf, const char* buf_end, const char* at) {
    int64_t line = 1;
    const char* p = buf;
    while (p < at) {
        const char* e = csv_find_eol(p, at);
        if (!e) break;
        line++;
        p = e + csv_eol_len(e, buf_end);
    }
    return line;
}

/* A strict error's message, composed so that it fits: ray_error keeps 255
 * bytes, the caller may append `reserve` of its own (the note a parted
 * import adds), and only the cell text gives way, cut by csv_show.  The path
 * and the column name are clipped first only when they would leave the text
 * no room.  `where` is "column <name>" or NULL; `text` is the cell, NULL for
 * a message without one; pre and post surround it. */
#define CSV_MSG_MAX 255
static ray_t* csv_strict_msg(const char* op, const char* path, int64_t line,
                             const char* name, size_t name_len,
                             const char* pre, const char* text, size_t text_len,
                             bool text_more, const char* post, size_t reserve) {
    char msg[CSV_MSG_MAX + 1];
    size_t limit = reserve < CSV_MSG_MAX - 64 ? CSV_MSG_MAX - reserve : 64;
    size_t path_max = 72, name_max = 48;
    for (;;) {
        char pbuf[RAY_ERR_PATH_MAX + 1], nbuf[CSV_MSG_MAX + 1];
        int n = snprintf(msg, sizeof msg, "%s \"%s\": line %" PRId64, op,
                         ray_err_path_n(path, pbuf, path_max), line);
        size_t o = n > 0 ? (size_t)n : 0;
        if (name) {
            csv_show(name, name_len, false, nbuf, name_max + 1);
            n = snprintf(msg + o, sizeof msg - o, ", column %s", nbuf);
            o += n > 0 ? (size_t)n : 0;
        }
        size_t fixed = o + strlen(pre) + strlen(post);
        if (text && fixed + 12 > limit && (path_max > 16 || name_max > 16)) {
            if (path_max > 16) path_max = path_max > 32 ? path_max - 16 : 16;
            else name_max = name_max > 32 ? name_max - 16 : 16;
            continue;
        }
        if (o + strlen(pre) < limit) {
            memcpy(msg + o, pre, strlen(pre));
            o += strlen(pre);
        }
        if (text) {
            size_t room = limit > o + strlen(post) ? limit - o - strlen(post) : 4;
            o += csv_show(text, text_len, text_more, msg + o, room + 1);
        }
        if (o + strlen(post) <= CSV_MSG_MAX) {
            memcpy(msg + o, post, strlen(post));
            o += strlen(post);
        }
        msg[o] = 0;
        return ray_error("parse", "%s", msg);
    }
}

/* The strict error for the first bad row (#1885): the file's line it starts
 * on (1-based, counting the header and the newlines inside quoted cells),
 * and the column and cell text, or the cell count.  The row is cut again
 * here as the parse cut it; only the error pays for it. */
static ray_t* csv_strict_error(const ray_csv_opts_t* opts, const char* path,
                               const char* buf, size_t buf_size,
                               size_t rows_end,
                               const int64_t* row_offsets, int64_t n_rows,
                               const csv_bad_t* bad, int ncols, char delim,
                               const int64_t* col_name_ids,
                               const int8_t* resolved_types) {
    const char* buf_end = buf + buf_size;
    const char* row_start = buf + row_offsets[bad->row];
    const char* row_end = bad->row + 1 < n_rows ? buf + row_offsets[bad->row + 1] : buf + rows_end;
    int64_t line = csv_line_of(buf, buf_end, row_start);
    const char* op = opts->op ? opts->op : "csv";

    /* Cut the row: its cell count, and the bad cell's text. */
    char esc_buf[8192];
    /* at most CSV_SHOW_MAX bytes of the cell are shown, less if the
     * message has no room for them */
    char text[CSV_SHOW_MAX];
    size_t text_len = 0, cell_len = 0;
    int cells = 1;
    const char* p = row_start;
    for (int c = 0; ; c++) {
        if (p >= row_end && c > 0) break;
        const char* fld; size_t flen; char* dyn = NULL;
        const char* p0 = p;
        p = scan_field(p, buf_end, delim, &fld, &flen, esc_buf, &dyn);
        if (c == bad->col) {
            cell_len = flen;
            text_len = flen < sizeof text ? flen : sizeof text;
            memcpy(text, fld, text_len);
        }
        if (dyn) ray_sys_free(dyn);
        uint8_t k = 0;
        if (!csv_strict_cell_end(p0, p, row_end, buf_end, delim, &k)) break;
        cells++;
    }

    const char* name = NULL;
    size_t name_len = 0;
    if (bad->col >= 0) {
        ray_t* nm = ray_sym_str(col_name_ids[bad->col]);   /* borrowed */
        name = nm ? ray_str_ptr(nm) : "?";
        name_len = nm ? ray_str_len(nm) : 1;
    }
    char post[96];
    const char* tn = bad->col >= 0 ? ray_type_name(resolved_types[bad->col]) : "";
    const char* an = (tn[0] == 'F' || tn[0] == 'I') ? "an" : "a";
    bool more = cell_len > text_len;
    size_t rsv = opts->reserve;
    switch (bad->kind) {
    case CSV_BAD_CELLS:
        snprintf(post, sizeof post, ": expected %d cell%s, got %d", ncols, ncols == 1 ? "" : "s", cells);
        return csv_strict_msg(op, path, line, NULL, 0, post, NULL, 0, false, "", rsv);
    case CSV_BAD_UNCLOSED:
        return csv_strict_msg(op, path, line, name, name_len,
                              ": a quoted cell with no closing quote", NULL, 0, false, "", rsv);
    case CSV_BAD_AFTER_QUOTE:
        return csv_strict_msg(op, path, line, name, name_len,
                              ": text after the closing quote", NULL, 0, false, "", rsv);
    case CSV_BAD_RANGE:
        snprintf(post, sizeof post, "\" is out of range for %s %s", an, tn);
        break;
    case CSV_BAD_NULLV:
        snprintf(post, sizeof post, "\" reads as a null %s", tn);
        break;
    case CSV_BAD_PRECISION:
        snprintf(post, sizeof post, "\" has more fraction digits than %s %s holds", an, tn);
        break;
    case CSV_BAD_UNDERFLOW:
        snprintf(post, sizeof post, "\" underflows to zero for %s %s", an, tn);
        break;
    default:
        snprintf(post, sizeof post, "\" is not %s %s", an, tn);
        break;
    }
    return csv_strict_msg(op, path, line, name, name_len, ": \"", text, text_len, more, post, rsv);
}

/* Strict (#1885 review): the header's quoted cells are well formed, as a
 * row's must be -- a quote closed, and nothing after it but the delimiter
 * or the line end.  Returns the error, or NULL. */
static ray_t* csv_strict_header(const ray_csv_opts_t* opts, const char* path,
                                const char* buf, const char* buf_end,
                                const char* text, char delim, int ncols) {
    char esc_buf[8192];
    const char* p = text;
    for (int c = 0; c < ncols; c++) {
        const char* fld; size_t flen; char* dyn = NULL;
        const char* p0 = p;
        p = scan_field(p, buf_end, delim, &fld, &flen, esc_buf, &dyn);
        if (dyn) ray_sys_free(dyn);
        uint8_t k = 0;
        bool more = csv_strict_cell_end(p0, p, buf_end, buf_end, delim, &k);
        if (k == CSV_BAD_UNCLOSED || k == CSV_BAD_AFTER_QUOTE) {
            char pre[96];
            snprintf(pre, sizeof pre, ": header cell %d: %s", c + 1,
                     k == CSV_BAD_UNCLOSED ? "a quoted cell with no closing quote"
                                           : "text after the closing quote");
            return csv_strict_msg(opts->op ? opts->op : "csv", path,
                                  csv_line_of(buf, buf_end, text), NULL, 0, pre,
                                  NULL, 0, false, "", opts->reserve);
        }
        if (!more) break;
    }
    return NULL;
}

/* --------------------------------------------------------------------------
 * `INT` schema columns — auto narrowest integer width.
 *
 * The `INT` schema token arrives as RAY_CSV_AUTO_TAG in resolved_types[].
 * Width is a whole-column property (the narrowest type holding every value),
 * so it must be resolved over ALL rows before any column is allocated — the
 * streaming splayed/parted writers materialize the file in 1M-row chunks and
 * the splayed column writer is opened with a fixed width, so a per-chunk
 * narrowing would diverge across chunks/partitions.  We therefore make a
 * single stats scan (min/max/has_null over non-null int64 values), resolve to
 * a concrete width, and rewrite resolved_types[] in place.  Downstream the
 * column then flows through the existing explicit-width parse/write path
 * unchanged — there is no CSV_TYPE_AUTO parse case.
 * -------------------------------------------------------------------------- */

/* Map a resolved narrow-int CSV width back to its RAY column type. */
static int8_t csv_auto_width_to_ray(csv_type_t w) {
    switch (w) {
        case CSV_TYPE_I16:  return RAY_I16;
        case CSV_TYPE_I32:  return RAY_I32;
        default:            return RAY_I64;
    }
}

/* Accumulate per-column min/max/has_null over a block of rows for the columns
 * flagged RAY_CSV_AUTO_TAG in resolved_types; non-AUTO columns are skipped.
 * Mirrors the field-walk (and short-row null handling) of csv_parse_serial. */
static bool csv_auto_scan_rows(const char* buf, const char* buf_end,
                               const int64_t* row_offsets, int64_t n_rows,
                               int ncols, char delim,
                               const int8_t* resolved_types,
                               int64_t* col_min, int64_t* col_max,
                               bool* col_had_null) {
    char esc_buf[8192];
    for (int64_t row = 0; row < n_rows; row++) {
        if (RAY_UNLIKELY((row & 1023) == 0 && ray_interrupted()))
            return false;
        const char* p = buf + row_offsets[row];
        const char* row_end = (row + 1 < n_rows)
            ? buf + row_offsets[row + 1] : buf_end;
        for (int c = 0; c < ncols; c++) {
            if (p >= row_end) {
                /* Short row — remaining AUTO cells are empty (null). */
                for (; c < ncols; c++)
                    if (resolved_types[c] == RAY_CSV_AUTO_TAG)
                        col_had_null[c] = true;
                break;
            }
            const char* fld;
            size_t flen;
            char* dyn_esc = NULL;
            p = scan_field(p, buf_end, delim, &fld, &flen, esc_buf, &dyn_esc);
            if (resolved_types[c] == RAY_CSV_AUTO_TAG) {
                bool is_null;
                int64_t v = fast_i64(fld, flen, &is_null);
                if (is_null) {
                    col_had_null[c] = true;
                } else {
                    if (v < col_min[c]) col_min[c] = v;
                    if (v > col_max[c]) col_max[c] = v;
                }
            }
            if (RAY_UNLIKELY(dyn_esc != NULL)) ray_sys_free(dyn_esc);
        }
    }
    return true;
}

/* Resolve every RAY_CSV_AUTO_TAG column in resolved_types[] to a concrete
 * width using a stats scan over the already-built whole-file row_offsets.
 * No-op when the schema carries no `INT` column. */
static bool csv_resolve_auto_in_place(const char* buf, size_t file_size,
                                      const int64_t* row_offsets, int64_t n_rows,
                                      int ncols, char delim,
                                      int8_t* resolved_types) {
    bool any = false;
    for (int c = 0; c < ncols; c++)
        if (resolved_types[c] == RAY_CSV_AUTO_TAG) any = true;
    if (!any) return true;

    int64_t col_min[CSV_MAX_COLS], col_max[CSV_MAX_COLS];
    bool col_had_null[CSV_MAX_COLS];
    for (int c = 0; c < ncols; c++) {
        col_min[c] = INT64_MAX; col_max[c] = INT64_MIN; col_had_null[c] = false;
    }
    if (!csv_auto_scan_rows(buf, buf + file_size, row_offsets, n_rows, ncols,
                            delim, resolved_types, col_min, col_max,
                            col_had_null))
        return false;
    for (int c = 0; c < ncols; c++)
        if (resolved_types[c] == RAY_CSV_AUTO_TAG)
            resolved_types[c] = csv_auto_width_to_ray(
                csv_resolve_int_width(col_min[c], col_max[c], col_had_null[c]));
    return true;
}

/* Same as csv_resolve_auto_in_place, but for the streaming writers which never
 * build whole-file offsets: stream the file in chunks accumulating stats,
 * then resolve.  Bounded memory (one chunk of offsets at a time). */
static bool csv_resolve_auto_streamed(const char* buf, size_t file_size,
                                      size_t data_offset, int ncols, char delim,
                                      bool data_has_quotes,
                                      int8_t* resolved_types) {
    bool any = false;
    for (int c = 0; c < ncols; c++)
        if (resolved_types[c] == RAY_CSV_AUTO_TAG) any = true;
    if (!any) return true;

    int64_t col_min[CSV_MAX_COLS], col_max[CSV_MAX_COLS];
    bool col_had_null[CSV_MAX_COLS];
    for (int c = 0; c < ncols; c++) {
        col_min[c] = INT64_MAX; col_max[c] = INT64_MIN; col_had_null[c] = false;
    }

    size_t off = data_offset;
    while (off < file_size) {
        if (ray_interrupted()) return false;
        ray_t* hdr = NULL;
        int64_t* roff = NULL;
        size_t next = off;
        int64_t cnt = build_row_offsets_limited(buf, file_size, off,
                                                CSV_PART_ROWS_DEFAULT,
                                                data_has_quotes,
                                                &roff, &hdr, &next);
        if (cnt < 0) { scratch_free(hdr); return false; }
        if (cnt == 0) { scratch_free(hdr); break; }
        bool scan_ok = csv_auto_scan_rows(buf, buf + file_size, roff, cnt,
                                          ncols, delim, resolved_types,
                                          col_min, col_max, col_had_null);
        scratch_free(hdr);
        if (!scan_ok) return false;
        if (next <= off) break;
        off = next;
    }

    for (int c = 0; c < ncols; c++)
        if (resolved_types[c] == RAY_CSV_AUTO_TAG)
            resolved_types[c] = csv_auto_width_to_ray(
                csv_resolve_int_width(col_min[c], col_max[c], col_had_null[c]));
    return true;
}

static ray_t* csv_materialize_rows(const char* path,
                                   const char* buf, size_t file_size, size_t rows_end,
                                   const int64_t* row_offsets, int64_t n_rows,
                                   int ncols, char delimiter,
                                   const int64_t* col_name_ids,
                                   const int8_t* resolved_types,
                                   struct ray_sym_domain_s* sym_dom,
                                   const ray_csv_opts_t* opts) {
    bool strict = opts && opts->strict;
    /* Defensive guard: RAY_CSV_AUTO_TAG must be resolved to a concrete width
     * before reaching this point (by csv_resolve_auto_in_place or
     * csv_resolve_auto_streamed).  If a marker slips through, the resolution
     * step was bypassed — loud failure prevents a silent ray_vec_new(120,…). */
    for (int c = 0; c < ncols; c++) {
        if (resolved_types[c] == RAY_CSV_AUTO_TAG) {
            fprintf(stderr,
                "csv: BUG: unresolved INT (RAY_CSV_AUTO_TAG=%d) reached "
                "csv_materialize_rows for column %d\n",
                (int)RAY_CSV_AUTO_TAG, c);
            return NULL;
        }
    }

    ray_t* col_vecs[CSV_MAX_COLS];
    void* col_data[CSV_MAX_COLS];

    for (int c = 0; c < ncols; c++) {
        int8_t type = resolved_types[c];
        col_vecs[c] = (type == RAY_SYM) ? ray_sym_vec_new(RAY_SYM_W32, n_rows)
                                        : ray_vec_new(type, n_rows);
        if (!col_vecs[c] || RAY_IS_ERR(col_vecs[c])) {
            for (int j = 0; j < c; j++) ray_release(col_vecs[j]);
            return NULL;
        }
        if (type == RAY_SYM && sym_dom) {
            /* Cells are positions in the target symfile domain. */
            ray_sym_domain_retain(sym_dom);
            col_vecs[c]->sym_domain = sym_dom;
        }
        col_vecs[c]->len = n_rows;
        col_data[c] = ray_data(col_vecs[c]);
    }

    bool col_had_null[CSV_MAX_COLS];
    if (ncols > 0) memset(col_had_null, 0, (size_t)ncols * sizeof(bool));
    /* Set by the finalizer for any SYM/STR column that WROTE a canonical null
     * (sym id 0 / zero-length descriptor) — see csv_note_empty. */
    bool col_wrote_null[CSV_MAX_COLS];
    if (ncols > 0) memset(col_wrote_null, 0, (size_t)ncols * sizeof(bool));
    csv_esc_block_t* esc = NULL;   /* escaped STR copies, freed with the load */
    _Atomic(bool) esc_oom;         /* one of them could not be kept */
    atomic_init(&esc_oom, false);

    csv_type_t parse_types[CSV_MAX_COLS];
    for (int c = 0; c < ncols; c++) {
        switch (resolved_types[c]) {
            case RAY_BOOL:      parse_types[c] = CSV_TYPE_BOOL;      break;
            case RAY_U8:        parse_types[c] = CSV_TYPE_U8;        break;
            case RAY_I16:       parse_types[c] = CSV_TYPE_I16;       break;
            case RAY_I32:       parse_types[c] = CSV_TYPE_I32;       break;
            case RAY_I64:       parse_types[c] = CSV_TYPE_I64;       break;
            case RAY_F32:       parse_types[c] = CSV_TYPE_F32;       break;
            case RAY_F64:       parse_types[c] = CSV_TYPE_F64;       break;
            case RAY_DATE:      parse_types[c] = CSV_TYPE_DATE;      break;
            case RAY_TIME:      parse_types[c] = CSV_TYPE_TIME;      break;
            case RAY_TIMESPAN: parse_types[c] = CSV_TYPE_TIMESPAN; break;
            case RAY_TIMESTAMP: parse_types[c] = CSV_TYPE_TIMESTAMP; break;
            case RAY_GUID:      parse_types[c] = CSV_TYPE_GUID;      break;
            default:            parse_types[c] = CSV_TYPE_STR;       break;
        }
    }

    int64_t sym_max_ids[CSV_MAX_COLS];
    memset(sym_max_ids, 0, (size_t)ncols * sizeof(int64_t));

    int has_text_cols = 0;
    for (int c = 0; c < ncols; c++) {
        if (parse_types[c] == CSV_TYPE_STR) {
            has_text_cols = 1;
            break;
        }
    }

    csv_strref_t* str_ref_bufs[CSV_MAX_COLS];
    ray_t* str_ref_hdrs[CSV_MAX_COLS];
    memset(str_ref_bufs, 0, sizeof(str_ref_bufs));
    memset(str_ref_hdrs, 0, sizeof(str_ref_hdrs));
    for (int c = 0; c < ncols; c++) {
        if (parse_types[c] == CSV_TYPE_STR) {
            size_t sz = (size_t)n_rows * sizeof(csv_strref_t);
            str_ref_bufs[c] = (csv_strref_t*)scratch_alloc(&str_ref_hdrs[c], sz);
            if (!str_ref_bufs[c]) {
                for (int j = 0; j < ncols; j++) ray_release(col_vecs[j]);
                for (int j = 0; j < c; j++) scratch_free(str_ref_hdrs[j]);
                return NULL;
            }
        }
    }

    csv_bad_t bad;
    bool skipped = false;   /* a cancel skipped a task of the parse */
    {
        csv_par_ctx_t ctx = {
            .buf                = buf,
            .buf_size           = file_size,
            .rows_end           = rows_end,
            .row_offsets        = row_offsets,
            .n_rows             = n_rows,
            .n_cols             = ncols,
            .delim              = delimiter,
            .col_types          = parse_types,
            .resolved_types     = resolved_types,
            .col_data           = col_data,
            .str_refs           = str_ref_bufs,
            .worker_had_null    = col_had_null,
            .worker_esc         = &esc,
            .esc_oom            = &esc_oom,
        };
        skipped = !csv_parse_all(&ctx, strict, &bad);
    }

    if (skipped || ray_interrupted()) {
        csv_esc_free(esc);
        for (int c = 0; c < ncols; c++) scratch_free(str_ref_hdrs[c]);
        for (int c = 0; c < ncols; c++) ray_release(col_vecs[c]);
        return ray_error("cancel", "interrupted");
    }

    if (RAY_UNLIKELY(atomic_load_explicit(&esc_oom, memory_order_relaxed))) {
        csv_esc_free(esc);
        for (int c = 0; c < ncols; c++) scratch_free(str_ref_hdrs[c]);
        for (int c = 0; c < ncols; c++) ray_release(col_vecs[c]);
        return ray_error("oom", NULL);
    }

    if (RAY_UNLIKELY(bad.row != INT64_MAX)) {
        ray_t* e = csv_strict_error(opts, path, buf, file_size, rows_end, row_offsets, n_rows,
                                    &bad, ncols, delimiter, col_name_ids, resolved_types);
        csv_esc_free(esc);
        for (int c = 0; c < ncols; c++) scratch_free(str_ref_hdrs[c]);
        for (int c = 0; c < ncols; c++) ray_release(col_vecs[c]);
        return e;
    }

    if (has_text_cols) {
        csv_finalize_ctx_t fctx = {
            .str_refs       = str_ref_bufs,
            .n_cols         = ncols,
            .parse_types    = parse_types,
            .resolved_types = resolved_types,
            .col_data       = col_data,
            .col_vecs       = col_vecs,
            .n_rows         = n_rows,
            .sym_max_ids    = sym_max_ids,
            .dom            = sym_dom,
        };
        int  fill_cols[CSV_MAX_COLS];
        int  sym_cols[CSV_MAX_COLS];
        bool fill_ok[CSV_MAX_COLS];
        /* No progress span on the conversion path — pass a zero-length slice. */
        bool fin_ok = csv_finalize_run(&fctx, fill_cols, fill_ok,
                                       sym_cols, col_wrote_null, 0, 0);
        bool cancel = fctx.skipped || ray_interrupted();
        if (!fin_ok || cancel) {
            csv_esc_free(esc);
            for (int c = 0; c < ncols; c++) scratch_free(str_ref_hdrs[c]);
            for (int c = 0; c < ncols; c++) ray_release(col_vecs[c]);
            if (cancel) return ray_error("cancel", "interrupted");
            return fctx.dd.nul_col >= 0 ? csv_nul_value_error(opts, col_name_ids, fctx.dd.nul_col)
                                        : NULL;
        }
    }

    csv_esc_free(esc);
    for (int c = 0; c < ncols; c++) scratch_free(str_ref_hdrs[c]);
    if (ray_interrupted()) {
        for (int c = 0; c < ncols; c++) ray_release(col_vecs[c]);
        return ray_error("cancel", "interrupted");
    }

    /* HAS_NULLS, same rule as the in-memory read path (step 9c there).
     * SYM/STR use sym 0 / a zero-length descriptor as their canonical null
     * (bfb5b380), and this path had been left behind on the pre-bfb5b380 rule
     * that cleared the bit for those two types — so a converted store and a
     * fresh .csv.read of the same file disagreed about the same empty cells
     * (issue #416).  The SYM/STR answer comes from col_wrote_null[], recorded
     * by the finalizer at each write site, so it costs no extra pass. */
    for (int c = 0; c < ncols; c++) {
        ray_t* vec = col_vecs[c];
        if (col_had_null[c] || col_wrote_null[c])
            vec->attrs |= RAY_ATTR_HAS_NULLS;
        else
            vec->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;
    }

    for (int c = 0; c < ncols; c++) {
        if (resolved_types[c] != RAY_SYM) continue;
        uint8_t new_w = ray_sym_dict_width(sym_max_ids[c]);
        if (new_w >= RAY_SYM_W32) continue;
        ray_t* narrow = ray_sym_vec_new(new_w, n_rows);
        if (!narrow || RAY_IS_ERR(narrow)) continue;
        ray_sym_vec_adopt_domain(narrow, col_vecs[c]);
        narrow->len = n_rows;
        const uint32_t* src = (const uint32_t*)col_data[c];
        void* dst = ray_data(narrow);
        if (new_w == RAY_SYM_W8) {
            uint8_t* d = (uint8_t*)dst;
            for (int64_t r = 0; r < n_rows; r++) {
                if (RAY_UNLIKELY((r & 1023) == 0 && ray_interrupted())) {
                    ray_release(narrow);
                    for (int j = 0; j < ncols; j++) ray_release(col_vecs[j]);
                    return ray_error("cancel", "interrupted");
                }
                d[r] = (uint8_t)src[r];
            }
        } else {
            uint16_t* d = (uint16_t*)dst;
            for (int64_t r = 0; r < n_rows; r++) {
                if (RAY_UNLIKELY((r & 1023) == 0 && ray_interrupted())) {
                    ray_release(narrow);
                    for (int j = 0; j < ncols; j++) ray_release(col_vecs[j]);
                    return ray_error("cancel", "interrupted");
                }
                d[r] = (uint16_t)src[r];
            }
        }
        narrow->attrs |= (col_vecs[c]->attrs & RAY_ATTR_HAS_NULLS);
        ray_release(col_vecs[c]);
        col_vecs[c] = narrow;
        col_data[c] = dst;
    }

    /* Index policy belongs to each destination writer: splayed stream writers
     * build theirs inline while the column is written; parted attaches
     * persisted zones to each final partition while it is resident.
     * Intermediate chunks need none. */

    ray_t* tbl = ray_table_new(ncols);
    if (!tbl || RAY_IS_ERR(tbl)) {
        for (int c = 0; c < ncols; c++) ray_release(col_vecs[c]);
        return NULL;
    }

    for (int c = 0; c < ncols; c++) {
        tbl = ray_table_add_col(tbl, col_name_ids[c], col_vecs[c]);
        ray_release(col_vecs[c]);
    }

    return tbl;
}

/* When explicit column names are supplied the caller declares "no header", but
 * the file may still carry a matching header row.  Parsing that header row as
 * data is a silent +1-row corruption.  Guard against it: if
 * the first line's fields all equal the supplied names, it IS a header — return
 * the offset of the data that follows it.  Returns NULL when the first line is
 * genuine data (no field-vs-name mismatch is possible for a real data row that
 * happens to equal every column name, so this never eats a data row). */
static const char* csv_skip_matching_header(const char* p, const char* buf_end,
                                            char delimiter, int ncols,
                                            const int64_t* names, char* esc_buf) {
    bool is_header = true;
    for (int c = 0; c < ncols; c++) {
        const char* fld; size_t flen; char* dyn = NULL;
        p = scan_field(p, buf_end, delimiter, &fld, &flen, esc_buf, &dyn);
        if (is_header) {
            ray_t* nm = ray_sym_str(names[c]);
            const char* ns = nm ? ray_str_ptr(nm) : NULL;
            size_t nl = nm ? ray_str_len(nm) : 0;
            if (!ns || flen != nl || memcmp(fld, ns, flen) != 0) is_header = false;
        }
        if (dyn) ray_sys_free(dyn);
    }
    if (!is_header) return NULL;
    p = csv_skip_eol(p, buf_end);   /* LF, CRLF, CR or LFCR (#1891) */
    return p;
}

/* A UTF-8 byte-order mark (EF BB BF) at the start of the file is an encoding
 * signature, not data: the readers start the header, the column count and the
 * first row after it.  Offsets stay relative to the mapping, so the first
 * data offset simply lands past the mark. */
static inline size_t csv_bom_len(const char* buf, size_t size) {
    return (size >= 3 && (unsigned char)buf[0] == 0xEF &&
            (unsigned char)buf[1] == 0xBB && (unsigned char)buf[2] == 0xBF) ? 3 : 0;
}

/* --------------------------------------------------------------------------
 * ray_read_csv_opts — main CSV parser
 * -------------------------------------------------------------------------- */

/* Body of ray_read_csv_named_opts.  Split out so the byte-metered progress
 * span is closed on exactly one path, whichever of the dozen returns below
 * fires. */
static ray_t* csv_read_named_opts_inner(const char* path, char delimiter, bool header,
                                        const int8_t* col_types_in, int32_t n_types,
                                        const int64_t* col_names_in, int32_t n_names,
                                        const ray_csv_opts_t* opts) {
    bool strict = opts && opts->strict;
    if (ray_interrupted()) return ray_error("cancel", "interrupted");

    /* ---- 1. Open file and get size ---- */
    /* each failure names the file and the reason, the reason saved from
     * the failing call; a long path is shown by its tail (#1883) */
    char pbuf[RAY_ERR_PATH_MAX + 1];
    const char* epath = ray_err_path(path, pbuf);
    int fd = open(path, O_RDONLY);
    if (fd < 0) { int e = errno; return ray_error("io", ".csv.read \"%s\": %s", epath, strerror(e)); }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        return ray_error("io", ".csv.read \"%s\": cannot stat: %s", epath, strerror(e));
    }
#ifdef S_ISDIR
    if (S_ISDIR(st.st_mode)) {
        close(fd);
        return ray_error("io", ".csv.read \"%s\": is a directory", epath);
    }
#endif
    if (st.st_size <= 0) {
        close(fd);
        return ray_error("io", ".csv.read \"%s\": the file is empty", epath);
    }
    size_t file_size = (size_t)st.st_size;

    /* ---- 2. mmap the file ---- */
    char* buf = (char*)ray_vm_map_fd_ro(fd, file_size);
    int map_errno = errno;
    close(fd);
    if (!buf) return ray_error("io", ".csv.read \"%s\": cannot map %zu bytes: %s", epath, file_size, strerror(map_errno));

#ifdef __APPLE__
    madvise(buf, file_size, MADV_SEQUENTIAL);
#endif

    const char* buf_end = buf + file_size;
    const char* text = buf + csv_bom_len(buf, file_size);
    ray_t* result = NULL;

    /* One monotone bar for the whole load, metered in bytes of input.  Every
     * return path below runs through ray_progress_span_end (the executor's
     * ray_progress_end also clears it, so an early error cannot strand it). */
    ray_progress_span_begin(NULL, (uint64_t)file_size);

    /* ---- 3. Detect delimiter ---- */
    /* Delimiter auto-detected from header row only. Files where the header
     * has a different delimiter distribution than data rows may be misdetected;
     * pass an explicit delimiter for such files.  Scanning additional data rows
     * was considered but adds complexity for a rare edge case. */
    if (delimiter == 0) {
        int commas = 0, tabs = 0;
        for (const char* p = text; p < buf_end && *p != '\n' && *p != '\r'; p++) {
            if (*p == ',') commas++;
            if (*p == '\t') tabs++;
        }
        delimiter = (tabs > commas) ? '\t' : ',';
    }

    /* ---- 4. Count columns from first line ---- */
    int ncols = 1;
    {
        const char* p = text;
        bool in_quote = false;
        while (p < buf_end && (in_quote || (*p != '\n' && *p != '\r'))) {
            if (*p == '"') in_quote = !in_quote;
            else if (!in_quote && *p == delimiter) ncols++;
            p++;
        }
    }
    /* Strict without a header: the schema says how many cells a row has,
     * and the first row is checked as every other row is (#1885 review). */
    if (strict && !header && col_types_in) ncols = n_types;
    if (ncols > CSV_MAX_COLS) {
        ray_vm_unmap_file(buf, file_size);
        /* fd already closed after mmap (line 1044) — do not close again */
        /* too many columns */
        return ray_error("limit", "csv read: header has too many columns, got %lld (max %d)",
                         (long long)ncols, CSV_MAX_COLS);
    }
    if (col_types_in && n_types != ncols) {
        ray_vm_unmap_file(buf, file_size);
        return ray_error("length",
                         "csv read: schema has %lld types but file has %d columns",
                         (long long)n_types, ncols);
    }
    if (col_names_in && n_names != ncols) {
        ray_vm_unmap_file(buf, file_size);
        return ray_error("length",
                         "csv read: schema has %lld names but file has %d columns",
                         (long long)n_names, ncols);
    }

    /* ---- 5. Parse header row ---- */
    const char* p = text;
    char esc_buf[8192];
    int64_t col_name_ids[CSV_MAX_COLS];

    if (header) {
        if (strict) {
            ray_t* herr = csv_strict_header(opts, path, buf, buf_end, text, delimiter, ncols);
            if (herr) { ray_vm_unmap_file(buf, file_size); return herr; }
        }
        for (int c = 0; c < ncols; c++) {
            const char* fld;
            size_t flen;
            char* dyn_esc = NULL;
            p = scan_field(p, buf_end, delimiter, &fld, &flen, esc_buf, &dyn_esc);
            col_name_ids[c] = ray_sym_intern(fld, flen);
            if (col_name_ids[c] < 0) {
                ray_t* e = ray_sym_has_nul(fld, flen) ? csv_nul_name_error(opts, c)
                                                      : ray_error("oom", NULL);
                if (dyn_esc) ray_sys_free(dyn_esc);
                ray_vm_unmap_file(buf, file_size);
                return e;
            }
            if (dyn_esc) ray_sys_free(dyn_esc);
        }
        /* Consume exactly one line terminator (\r, \n, or \r\n) after the
         * header row — NOT a run of newlines, because subsequent empty
         * lines are null data rows. */
        p = csv_skip_eol(p, buf_end);   /* LF, CRLF, CR or LFCR (#1891) */
    } else if (col_names_in) {
        for (int c = 0; c < ncols; c++)
            col_name_ids[c] = col_names_in[c];
        const char* after = csv_skip_matching_header(text, buf_end, delimiter,
                                                     ncols, col_names_in, esc_buf);
        if (after) p = after;   /* file carried a header matching the names */
    } else {
        for (int c = 0; c < ncols; c++) {
            char name[32];
            snprintf(name, sizeof(name), "V%d", c + 1);
            col_name_ids[c] = ray_sym_intern(name, strlen(name));
        }
    }
    {
        ray_t* nerr = ray_names_check(col_name_ids, ncols, opts && opts->op ? opts->op : ".csv.read");
        if (nerr) { ray_vm_unmap_file(buf, file_size); return nerr; }
    }

    size_t data_offset = (size_t)(p - buf);

    /* ---- 6. Build row offsets (memchr-accelerated) ---- */
    ray_t* row_offsets_hdr = NULL;
    int64_t* row_offsets = NULL;
    uint64_t prog_scan_end  = csv_prog_at(file_size, CSV_PROG_PCT_SCAN);
    uint64_t prog_parse_end  = csv_prog_at(file_size,
                                           CSV_PROG_PCT_SCAN + CSV_PROG_PCT_PARSE);
    int64_t n_rows = build_row_offsets(buf, file_size, data_offset,
                                        0, prog_scan_end,
                                        &row_offsets, &row_offsets_hdr);

    if (n_rows < 0) {
        ray_vm_unmap_file(buf, file_size);
        return ray_error("cancel", "interrupted");
    }

    if (n_rows == 0) {
        /* Empty file → empty table */
        ray_t* tbl = ray_table_new(ncols);
        if (!tbl || RAY_IS_ERR(tbl)) goto fail_unmap;
        for (int c = 0; c < ncols; c++) {
            ray_t* empty_vec = ray_vec_new(RAY_F64, 0);
            if (empty_vec && !RAY_IS_ERR(empty_vec)) {
                tbl = ray_table_add_col(tbl, col_name_ids[c], empty_vec);
                ray_release(empty_vec);
            }
        }
        ray_vm_unmap_file(buf, file_size);
        return tbl;
    }

    /* ---- 7. Resolve column types ---- */
    int8_t resolved_types[CSV_MAX_COLS];
    if (col_types_in) {
        /* Explicit types provided by caller — validate against known types */
        for (int c = 0; c < ncols; c++) {
            int8_t t = col_types_in[c];
            if (t < RAY_BOOL ||
                ((t >= RAY_TYPE_COUNT || !ray_elem_size(t)) && t != RAY_CSV_AUTO_TAG) ||
                t == RAY_TABLE) {
                scratch_free(row_offsets_hdr);
                ray_vm_unmap_file(buf, file_size);
                return ray_error("type",
                                 "csv read: unsupported type code %d in column %d",
                                 (int)t, c);
            }
            resolved_types[c] = t;
        }
    } else if (!col_types_in) {
        if (!csv_infer_types_from_offsets(buf, buf_end, row_offsets, n_rows,
                                          ncols, delimiter, esc_buf,
                                          resolved_types))
            goto fail_offsets;
    }

    /* `INT` schema columns: resolve to a concrete narrowest width over all
     * rows before allocating vectors, so the explicit-width path below sees a
     * real type. */
    if (!csv_resolve_auto_in_place(buf, file_size, row_offsets, n_rows,
                                   ncols, delimiter, resolved_types))
        goto fail_offsets_cancel;

    /* ---- 8. Allocate column vectors ---- */
    ray_t* col_vecs[CSV_MAX_COLS];
    void* col_data[CSV_MAX_COLS];

    for (int c = 0; c < ncols; c++) {
        int8_t type = resolved_types[c];
        /* String columns: allocate RAY_SYM at W32 (4B/elem) for sym IDs.
         * After intern, narrow to W8/W16 if max sym ID permits. */
        col_vecs[c] = (type == RAY_SYM) ? ray_sym_vec_new(RAY_SYM_W32, n_rows)
                                        : ray_vec_new(type, n_rows);
        if (!col_vecs[c] || RAY_IS_ERR(col_vecs[c])) {
            for (int j = 0; j < c; j++) ray_release(col_vecs[j]);
            goto fail_offsets;
        }
        /* len set early so parallel workers can write to full extent;
         * parse errors return before table is used. */
        col_vecs[c]->len = n_rows;
        col_data[c] = ray_data(col_vecs[c]);
    }

    bool col_had_null[CSV_MAX_COLS];
    if (ncols > 0) memset(col_had_null, 0, (size_t)ncols * sizeof(bool));

    /* Set by the finalizer for any SYM/STR column that WROTE a canonical null
     * (sym id 0 / zero-length descriptor).  Feeds step 9c below. */
    bool col_wrote_null[CSV_MAX_COLS];
    if (ncols > 0) memset(col_wrote_null, 0, (size_t)ncols * sizeof(bool));

    csv_esc_block_t* esc = NULL;   /* escaped STR copies, freed with the load */
    _Atomic(bool) esc_oom;         /* one of them could not be kept */
    atomic_init(&esc_oom, false);

    /* Build csv_type_t array for parse functions (maps td types → csv types) */
    csv_type_t parse_types[CSV_MAX_COLS];
    for (int c = 0; c < ncols; c++) {
        switch (resolved_types[c]) {
            case RAY_BOOL:      parse_types[c] = CSV_TYPE_BOOL;      break;
            case RAY_U8:        parse_types[c] = CSV_TYPE_U8;        break;
            case RAY_I16:       parse_types[c] = CSV_TYPE_I16;       break;
            case RAY_I32:       parse_types[c] = CSV_TYPE_I32;       break;
            case RAY_I64:       parse_types[c] = CSV_TYPE_I64;       break;
            case RAY_F32:       parse_types[c] = CSV_TYPE_F32;       break;
            case RAY_F64:       parse_types[c] = CSV_TYPE_F64;       break;
            case RAY_DATE:      parse_types[c] = CSV_TYPE_DATE;      break;
            case RAY_TIME:      parse_types[c] = CSV_TYPE_TIME;      break;
            case RAY_TIMESPAN: parse_types[c] = CSV_TYPE_TIMESPAN; break;
            case RAY_TIMESTAMP: parse_types[c] = CSV_TYPE_TIMESTAMP; break;
            case RAY_GUID:      parse_types[c] = CSV_TYPE_GUID;      break;
            default:           parse_types[c] = CSV_TYPE_STR;       break;
        }
    }

    /* ---- 9. Parse data ---- */
    int64_t sym_max_ids[CSV_MAX_COLS];
    memset(sym_max_ids, 0, (size_t)ncols * sizeof(int64_t));

    /* Check if any materialized string columns exist */
    int has_text_cols = 0;
    for (int c = 0; c < ncols; c++) {
        if (parse_types[c] == CSV_TYPE_STR) {
            has_text_cols = 1;
            break;
        }
    }

    csv_strref_t* str_ref_bufs[CSV_MAX_COLS];
    ray_t* str_ref_hdrs[CSV_MAX_COLS];
    memset(str_ref_bufs, 0, sizeof(str_ref_bufs));
    memset(str_ref_hdrs, 0, sizeof(str_ref_hdrs));
    for (int c = 0; c < ncols; c++) {
        if (parse_types[c] == CSV_TYPE_STR) {
            size_t sz = (size_t)n_rows * sizeof(csv_strref_t);
            str_ref_bufs[c] = (csv_strref_t*)scratch_alloc(&str_ref_hdrs[c], sz);
            if (!str_ref_bufs[c]) {
                for (int j = 0; j < ncols; j++) ray_release(col_vecs[j]);
                for (int j = 0; j < c; j++) scratch_free(str_ref_hdrs[j]);
                goto fail_offsets;
            }
        }
    }

    ray_progress_span_phase("parse", prog_scan_end, prog_parse_end - prog_scan_end);
    csv_bad_t bad;
    bool skipped = false;   /* a cancel skipped a task of the parse */
    {
        csv_par_ctx_t ctx = {
            .buf                = buf,
            .buf_size           = file_size,
            .rows_end           = file_size,
            .row_offsets        = row_offsets,
            .n_rows             = n_rows,
            .n_cols             = ncols,
            .delim              = delimiter,
            .col_types          = parse_types,
            .resolved_types     = resolved_types,
            .col_data           = col_data,
            .str_refs           = str_ref_bufs,
            .worker_had_null    = col_had_null,
            .worker_esc         = &esc,
            .esc_oom            = &esc_oom,
        };
        skipped = !csv_parse_all(&ctx, strict, &bad);
    }

    if (skipped || ray_interrupted()) goto fail_parsed_cancel;
    if (RAY_UNLIKELY(atomic_load_explicit(&esc_oom, memory_order_relaxed))) {
        result = ray_error("oom", NULL);
        goto fail_parsed;
    }
    if (RAY_UNLIKELY(bad.row != INT64_MAX)) {
        result = csv_strict_error(opts, path, buf, file_size, file_size, row_offsets, n_rows,
                                  &bad, ncols, delimiter, col_name_ids, resolved_types);
        goto fail_parsed;
    }

    /* ---- 9b. Materialize RAY_STR columns AND batch-intern sym columns ----
     * These two phases touch disjoint columns and (after the GUID fix)
     * intern_strings is the only one that mutates the global sym table.
     * Dispatch them as two thread-pool tasks so they overlap in wall time
     * — typically saves the smaller of the two phases. */
    if (has_text_cols) {
        csv_finalize_ctx_t fctx = {
            .str_refs       = str_ref_bufs,
            .n_cols         = ncols,
            .parse_types    = parse_types,
            .resolved_types = resolved_types,
            .col_data       = col_data,
            .col_vecs       = col_vecs,
            .n_rows         = n_rows,
            .sym_max_ids    = sym_max_ids,
        };
        /* Finalization used to be hidden from the progress pump entirely (its
         * 0/2 would have reset a completed n_rows parse to 50%), which left
         * the terminal frozen for the rest of the load.  On the byte axis it
         * is simply the last slice, and csv_finalize_run subdivides it across
         * its three steps. */
        int  fill_cols[CSV_MAX_COLS];
        int  sym_cols[CSV_MAX_COLS];
        bool fill_ok[CSV_MAX_COLS];
        bool fin_ok = csv_finalize_run(&fctx, fill_cols, fill_ok,
                                       sym_cols, col_wrote_null,
                                       prog_parse_end,
                                       (uint64_t)file_size - prog_parse_end);
        bool cancel = fctx.skipped || ray_interrupted();
        if (!fin_ok || cancel) {
            if (cancel) goto fail_parsed_cancel;
            csv_esc_free(esc);
            for (int c = 0; c < ncols; c++) scratch_free(str_ref_hdrs[c]);
            for (int c = 0; c < ncols; c++) ray_release(col_vecs[c]);
            if (fctx.dd.nul_col >= 0) {
                ray_t* e = csv_nul_value_error(opts, col_name_ids, fctx.dd.nul_col);
                scratch_free(row_offsets_hdr);
                ray_vm_unmap_file(buf, file_size);
                return e;
            }
            goto fail_offsets;
        }
    }

    /* Free heap-allocated escaped string copies, then strref buffers */
    csv_esc_free(esc);
    for (int c = 0; c < ncols; c++) scratch_free(str_ref_hdrs[c]);

    /* ---- 9c. Set HAS_NULLS for columns that saw a canonical null ----
     *
     * Sentinels in the payload carry the null state; HAS_NULLS is the
     * vec-level fast-path bit.  SYM/STR use sym 0 / empty descriptors as
     * canonical nulls, including explicitly quoted empty CSV fields.
     *
     * For SYM/STR the answer comes from col_wrote_null[], which the finalizer
     * records at the point it writes each cell using ray_vec_is_null's own
     * predicate (id == 0 / len == 0).  That replaced a per-row
     * ray_vec_is_null fallback scan over any SYM/STR column the parse had not
     * already flagged — same semantics, but free instead of 0.207 s of
     * whole-column passes on the 8 GB file. */
    for (int c = 0; c < ncols; c++) {
        ray_t* vec = col_vecs[c];
        bool has_null = col_had_null[c] || col_wrote_null[c];
        if (has_null)
            vec->attrs |= RAY_ATTR_HAS_NULLS;
        else
            vec->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;
    }

    /* ---- 10. Narrow sym columns to optimal width ----
     * sym_max_ids[] comes from csv_intern_dicts, which already saw every id it
     * handed out; the full 10M-row rescan that used to recompute it here was
     * pure duplication (0.26 s on the 8 GB file). */
    for (int c = 0; c < ncols; c++) {
        if (resolved_types[c] != RAY_SYM) continue;
        uint8_t new_w = ray_sym_dict_width(sym_max_ids[c]);
        if (new_w >= RAY_SYM_W32) continue; /* already at W32, no savings */
        ray_t* narrow = ray_sym_vec_new(new_w, n_rows);
        if (!narrow || RAY_IS_ERR(narrow)) continue;
        narrow->len = n_rows;
        const uint32_t* src = (const uint32_t*)col_data[c];
        void* dst = ray_data(narrow);
        if (new_w == RAY_SYM_W8) {
            uint8_t* d = (uint8_t*)dst;
            for (int64_t r = 0; r < n_rows; r++) {
                if (RAY_UNLIKELY((r & 1023) == 0 && ray_interrupted())) {
                    ray_release(narrow);
                    goto fail_cols_cancel;
                }
                d[r] = (uint8_t)src[r];
            }
        } else { /* RAY_SYM_W16 */
            uint16_t* d = (uint16_t*)dst;
            for (int64_t r = 0; r < n_rows; r++) {
                if (RAY_UNLIKELY((r & 1023) == 0 && ray_interrupted())) {
                    ray_release(narrow);
                    goto fail_cols_cancel;
                }
                d[r] = (uint16_t)src[r];
            }
        }
        narrow->attrs |= (col_vecs[c]->attrs & RAY_ATTR_HAS_NULLS);
        ray_release(col_vecs[c]);
        col_vecs[c] = narrow;
        col_data[c] = dst;
    }

    /* ---- 11. Build table ---- */
    {
        /* .csv.read attaches no index: indexes are a conversion-time
         * decision (zones and dictionaries streamed with the columns by
         * .csv.splayed / .parquet.splayed, index policy PI). */

        ray_t* tbl = ray_table_new(ncols);
        if (!tbl || RAY_IS_ERR(tbl)) {
            for (int c = 0; c < ncols; c++) ray_release(col_vecs[c]);
            goto fail_offsets;
        }

        for (int c = 0; c < ncols; c++) {
            tbl = ray_table_add_col(tbl, col_name_ids[c], col_vecs[c]);
            ray_release(col_vecs[c]);
        }

        result = tbl;
    }

    /* ---- 12. Cleanup ---- */
    scratch_free(row_offsets_hdr);
    ray_vm_unmap_file(buf, file_size);
    return result;

    /* Error paths */
fail_parsed:            /* every row parsed; `result` is the error */
    csv_esc_free(esc);
    for (int c = 0; c < ncols; c++) scratch_free(str_ref_hdrs[c]);
    for (int c = 0; c < ncols; c++) ray_release(col_vecs[c]);
    scratch_free(row_offsets_hdr);
    ray_vm_unmap_file(buf, file_size);
    return result;
fail_parsed_cancel:
    csv_esc_free(esc);
    for (int c = 0; c < ncols; c++) scratch_free(str_ref_hdrs[c]);
fail_cols_cancel:
    for (int c = 0; c < ncols; c++) ray_release(col_vecs[c]);
fail_offsets_cancel:
    scratch_free(row_offsets_hdr);
    ray_vm_unmap_file(buf, file_size);
    return ray_error("cancel", "interrupted");
fail_offsets:
    scratch_free(row_offsets_hdr);
fail_unmap:
    ray_vm_unmap_file(buf, file_size);
    return ray_error("oom", NULL);
}

ray_t* ray_read_csv_ex(const char* path, char delimiter, bool header,
                       const int8_t* col_types_in, int32_t n_types,
                       const int64_t* col_names_in, int32_t n_names,
                       const ray_csv_opts_t* opts) {
    ray_t* r = csv_read_named_opts_inner(path, delimiter, header,
                                         col_types_in, n_types,
                                         col_names_in, n_names, opts);
    ray_progress_span_end();
    return r;
}

ray_t* ray_read_csv_named_opts(const char* path, char delimiter, bool header,
                               const int8_t* col_types_in, int32_t n_types,
                               const int64_t* col_names_in, int32_t n_names) {
    return ray_read_csv_ex(path, delimiter, header, col_types_in, n_types,
                           col_names_in, n_names, NULL);
}

ray_t* ray_read_csv_opts(const char* path, char delimiter, bool header,
                        const int8_t* col_types_in, int32_t n_types) {
    return ray_read_csv_named_opts(path, delimiter, header,
                                  col_types_in, n_types, NULL, 0);
}

/* Fault injection for the suite: RAY_CSV_SPLAYED_INJECT names where a
 * .csv.splayed load is cancelled: "append" (from column 0's append task,
 * mid-dispatch), "skip" (the last column's append task returns as a
 * skipped ticket does) or "close" (before the column finish dispatch);
 * debug builds only.  "skip" raises no interrupt, which a real skip always
 * comes with, so production never reaches it; it is kept because only it
 * reaches the append done-count past the interrupt checks after it. */
static bool csv_splayed_inject(const char* step) {
#if defined(DEBUG)
    const char* e = getenv("RAY_CSV_SPLAYED_INJECT");
    return e && strcmp(e, step) == 0;
#else
    (void)step;
    return false;
#endif
}

/* Append task: column `start` of the chunk table into its writer.  The
 * first failure is kept (a later task cannot clear it); `done` counts the
 * columns appended, so a task a cancel skipped reads as not done. */
typedef struct {
    ray_col_stream_t* writers;
    ray_t*   tbl;
    int      ncols;
    _Atomic(ray_err_t) err;
    _Atomic(int64_t) done;
    int64_t* col_ns;    /* RAY_CSV_TRACE: per-column append time, or NULL */
} csv_splayed_append_ctx_t;

static void csv_splayed_append_task(void* raw, uint32_t wid, int64_t start, int64_t end) {
    (void)wid; (void)end;
    csv_splayed_append_ctx_t* a = (csv_splayed_append_ctx_t*)raw;
    if (atomic_load_explicit(&a->err, memory_order_relaxed) != RAY_OK) return;
    if (start == a->ncols - 1 && csv_splayed_inject("skip")) return;
    ray_t* col = ray_table_col_idx(a->tbl, (int64_t)start);
    if (col && RAY_IS_ERR(col)) {
        ray_err_t ce = ray_err_from_obj(col);
        ray_error_free(col);
        ray_err_t ok = RAY_OK;
        atomic_compare_exchange_strong_explicit(&a->err, &ok, ce, memory_order_relaxed, memory_order_relaxed);
        return;
    }
    int64_t tt0 = a->col_ns ? ray_profile_now_ns() : 0;
    ray_err_t e = ray_col_stream_append(&a->writers[start], col);
    if (a->col_ns) a->col_ns[start] += ray_profile_now_ns() - tt0;
    if (start == 0 && csv_splayed_inject("append")) ray_request_interrupt();
    if (e != RAY_OK) {
        ray_err_t ok = RAY_OK;
        atomic_compare_exchange_strong_explicit(&a->err, &ok, e, memory_order_relaxed, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&a->done, 1, memory_order_relaxed);
    }
}

/* The failing call on a CSV import's source (#1883): which call and its
 * errno, saved at that call, so that the builtin names this cause however
 * the import's cleanup changed errno afterwards, and never by looking at
 * the source again.  Cleared when an import starts; one per thread, as an
 * import runs on the calling thread. */
static _Thread_local struct { const char* call; int errnum; } g_csv_src_fail;

static void csv_source_fail(const char* call, int errnum) {
    g_csv_src_fail.call = call;
    g_csv_src_fail.errnum = errnum;
}

bool ray_csv_source_failure(const char** call, int* errnum) {
    if (!g_csv_src_fail.call) return false;
    *call = g_csv_src_fail.call;
    *errnum = g_csv_src_fail.errnum;
    return true;
}

/* A chunk's strict error (#1885) goes to opts->err for the caller, which
 * shows its message; any other chunk error is reported by its code alone. */
static void csv_keep_strict_error(ray_t* tbl, ray_err_t err, ray_csv_opts_t* opts) {
    if (!tbl) return;
    /* a strict parse error, or the value no symbol holds (the column named) */
    if ((err == RAY_ERR_PARSE || err == RAY_ERR_DOMAIN) && opts &&
        (opts->strict || err == RAY_ERR_DOMAIN) && !opts->err) opts->err = tbl;
    else ray_error_free(tbl);
}

static ray_err_t csv_save_splayed_to_dir(const char* path, char delimiter, bool header,
                                          const int8_t* col_types_in, int32_t n_types,
                                          const int64_t* col_names_in, int32_t n_names,
                                          const char* dir, int64_t rows_per_chunk,
                                          const char* sym_path, ray_compress_t mode,
                                          const char* cur, ray_err_t cur_err,
                                          ray_csv_opts_t* opts) {
    if (ray_interrupted()) return RAY_ERR_CANCEL;
    if (!path || !dir || !sym_path) return RAY_ERR_DOMAIN;
    if (rows_per_chunk <= 0) rows_per_chunk = CSV_PART_ROWS_DEFAULT;
    /* RAY_CSV_TRACE: phase timings to stderr, as csv.parted prints them. */
    bool trace = ray_env_flag("RAY_CSV_TRACE");
    int64_t tr_t0 = ray_profile_now_ns();
    int64_t tr_scan = 0, tr_parse = 0, tr_append = 0, tr_chunks = 0;
    int64_t tr_col_ns[CSV_MAX_COLS];
    memset(tr_col_ns, 0, sizeof(tr_col_ns));
#define TR_MS(ns) ((double)(ns) / 1e6)

    int fd = open(path, O_RDONLY);
    if (fd < 0) { csv_source_fail("open", errno); return RAY_ERR_IO; }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        csv_source_fail("stat", e);
        return RAY_ERR_IO;
    }
#ifdef S_ISDIR
    if (S_ISDIR(st.st_mode)) {
        close(fd);
        csv_source_fail("directory", 0);
        return RAY_ERR_IO;
    }
#endif
    if (st.st_size <= 0) {
        close(fd);
        csv_source_fail("empty", 0);
        return RAY_ERR_IO;
    }
    size_t file_size = (size_t)st.st_size;

    char* buf = (char*)ray_vm_map_fd_ro(fd, file_size);
    int map_errno = errno;
    close(fd);
    if (!buf) { csv_source_fail("map", map_errno); return RAY_ERR_IO; }

#ifdef __APPLE__
    madvise(buf, file_size, MADV_SEQUENTIAL);
#endif

    const char* buf_end = buf + file_size;
    const char* text = buf + csv_bom_len(buf, file_size);
    ray_err_t err = RAY_OK;

    if (delimiter == 0) {
        int commas = 0, tabs = 0;
        for (const char* q = text; q < buf_end && *q != '\n' && *q != '\r'; q++) {
            if (*q == ',') commas++;
            if (*q == '\t') tabs++;
        }
        delimiter = (tabs > commas) ? '\t' : ',';
    }

    int ncols = 1;
    {
        const char* q = text;
        bool in_quote = false;
        while (q < buf_end && (in_quote || (*q != '\n' && *q != '\r'))) {
            if (*q == '"') in_quote = !in_quote;
            else if (!in_quote && *q == delimiter) ncols++;
            q++;
        }
    }
    /* strict without a header: the schema's cell count (#1885 review) */
    if (opts && opts->strict && !header && col_types_in) ncols = n_types;
    if (ncols > CSV_MAX_COLS) {
        ray_vm_unmap_file(buf, file_size);
        return RAY_ERR_LIMIT;
    }
    if ((col_types_in && n_types != ncols) ||
        (col_names_in && n_names != ncols)) {
        ray_vm_unmap_file(buf, file_size);
        return RAY_ERR_LENGTH;
    }

    const char* p = text;
    char esc_buf[8192];
    int64_t col_name_ids[CSV_MAX_COLS];

    if (header) {
        if (opts && opts->strict) {
            ray_t* herr = csv_strict_header(opts, path, buf, buf_end, text, delimiter, ncols);
            if (herr) {
                if (!opts->err) opts->err = herr; else ray_error_free(herr);
                ray_vm_unmap_file(buf, file_size);
                return RAY_ERR_PARSE;
            }
        }
        for (int c = 0; c < ncols; c++) {
            const char* fld;
            size_t flen;
            char* dyn_esc = NULL;
            p = scan_field(p, buf_end, delimiter, &fld, &flen, esc_buf, &dyn_esc);
            col_name_ids[c] = ray_sym_intern(fld, flen);
            if (col_name_ids[c] < 0) {
                bool nul = ray_sym_has_nul(fld, flen);
                if (dyn_esc) ray_sys_free(dyn_esc);
                ray_vm_unmap_file(buf, file_size);
                if (!nul) return RAY_ERR_OOM;
                if (opts && !opts->err) opts->err = csv_nul_name_error(opts, c);
                return RAY_ERR_DOMAIN;
            }
            if (dyn_esc) ray_sys_free(dyn_esc);
        }
        p = csv_skip_eol(p, buf_end);   /* LF, CRLF, CR or LFCR (#1891) */
    } else if (col_names_in) {
        for (int c = 0; c < ncols; c++)
            col_name_ids[c] = col_names_in[c];
        const char* after = csv_skip_matching_header(text, buf_end, delimiter,
                                                     ncols, col_names_in, esc_buf);
        if (after) p = after;   /* file carried a header matching the names */
    } else {
        for (int c = 0; c < ncols; c++) {
            char name[32];
            snprintf(name, sizeof(name), "V%d", c + 1);
            col_name_ids[c] = ray_sym_intern(name, strlen(name));
        }
    }
    {
        ray_t* nerr = ray_names_check(col_name_ids, ncols, opts && opts->op ? opts->op : ".csv");
        if (nerr) {
            if (opts && !opts->err) opts->err = nerr; else ray_error_free(nerr);
            ray_vm_unmap_file(buf, file_size);
            return RAY_ERR_DOMAIN;
        }
    }

    size_t data_offset = (size_t)(p - buf);
    bool data_has_quotes = memchr(buf + data_offset, '"', file_size - data_offset) != NULL;
    int8_t resolved_types[CSV_MAX_COLS];
    if (col_types_in) {
        for (int c = 0; c < ncols; c++) {
            int8_t t = col_types_in[c];
            if (t < RAY_BOOL ||
                ((t >= RAY_TYPE_COUNT || !ray_elem_size(t)) && t != RAY_CSV_AUTO_TAG) ||
                t == RAY_TABLE) {
                ray_vm_unmap_file(buf, file_size);
                return RAY_ERR_TYPE;
            }
            resolved_types[c] = t;
        }
    } else if (!col_types_in) {
        ray_t* sample_offsets_hdr = NULL;
        int64_t* sample_offsets = NULL;
        int64_t sample_n = csv_streaming_sample(buf, file_size, data_offset,
                                                data_has_quotes,
                                                &sample_offsets,
                                                &sample_offsets_hdr);
        if (sample_n < 0) {
            ray_vm_unmap_file(buf, file_size);
            return RAY_ERR_CANCEL;
        }
        bool infer_ok = csv_infer_types_from_offsets(
            buf, buf_end, sample_offsets, sample_n, ncols, delimiter,
            esc_buf, resolved_types);
        scratch_free(sample_offsets_hdr);
        if (!infer_ok) {
            ray_vm_unmap_file(buf, file_size);
            return RAY_ERR_OOM;
        }
    }

    /* `INT` schema columns: resolve to a concrete narrowest width over the
     * whole file before opening the fixed-width streaming column writers. */
    if (!csv_resolve_auto_streamed(buf, file_size, data_offset, ncols,
                                   delimiter, data_has_quotes, resolved_types)) {
        ray_vm_unmap_file(buf, file_size);
        return RAY_ERR_CANCEL;
    }

    err = ray_mkdir_p(dir);
    if (err != RAY_OK) {
        ray_vm_unmap_file(buf, file_size);
        return err;
    }

    /* The .d schema is the commit marker and is written LAST (crash-safe
     * ordering: symfile → columns → .d; see ray_splay_save).  Remove any
     * pre-existing .d up front: the streaming writer renames column files
     * into place one by one, so a stale .d from a previous run could pair
     * an old schema with a partial mix of new columns — a *corrupt* table.
     * Without a .d the dir reads as a *missing* table until commit. */
    char schema_path[1024];
    int sn = snprintf(schema_path, sizeof(schema_path), "%s/.d", dir);
    if (sn < 0 || (size_t)sn >= sizeof(schema_path)) {
        ray_vm_unmap_file(buf, file_size);
        return RAY_ERR_RANGE;
    }
    remove(schema_path); /* best-effort; ENOENT is the common case */

    /* SYM columns encode against the table's symfile domain (dir/.sym):
     * open-or-create it up front; cells intern as they stream. */
    struct ray_sym_domain_s* sym_dom = NULL;
    {
        bool any_sym = false;
        for (int c = 0; c < ncols; c++)
            if (resolved_types[c] == RAY_SYM) any_sym = true;
        if (any_sym) {
            sym_dom = ray_sym_domain_open_or_create(sym_path);
            if (!sym_dom) {
                ray_vm_unmap_file(buf, file_size);
                return RAY_ERR_IO;
            }
            /* Empty-vocabulary seeding: a header-only CSV streams no
             * cells, and ray_sym_domain_flush no-ops at count ==
             * disk_count (0 == 0 for a freshly created domain) — no
             * symfile would be written and the table would be
             * unloadable.  Seed the position-0 "" so the flush below
             * always persists a count>=1 file for SYM tables. */
            if (ray_sym_domain_count(sym_dom) == 0 &&
                ray_sym_domain_intern(sym_dom, "", 0) != 0) {
                ray_sym_domain_release(sym_dom);
                ray_vm_unmap_file(buf, file_size);
                return RAY_ERR_OOM;
            }
        }
    }

    ray_col_stream_t writers[CSV_MAX_COLS];
    memset(writers, 0, sizeof(writers));
    for (int c = 0; c < ncols; c++) {
        /* The column's generation (spec "Generation resolution"): only an
         * inheriting column consults the destination's current generation,
         * so only that one fails when it could not be resolved. */
        ray_t* na = ray_sym_str(col_name_ids[c]);
        uint8_t gen = 0;
        if (cur_err != RAY_OK && ray_col_resolve_type_needs_dest(mode, resolved_types[c]))
            err = cur_err;
        else
            err = na ? ray_col_resolve_gen_type_err(mode, resolved_types[c], cur,
                                                    ray_str_ptr(na), ray_str_len(na), &gen)
                     : RAY_ERR_CORRUPT;
        if (err == RAY_OK)
            err = ray_col_stream_open(&writers[c], dir, col_name_ids[c],
                                      resolved_types[c], sym_dom, gen);
        if (err == RAY_OK) err = ray_col_stream_index_begin(&writers[c], 0);
        if (err != RAY_OK) {
            for (int j = 0; j <= c; j++) ray_col_stream_abort(&writers[j]);
            if (sym_dom) ray_sym_domain_release(sym_dom);
            ray_vm_unmap_file(buf, file_size);
            return err;
        }
    }

    size_t chunk_offset = data_offset;
    bool wrote_any = false;
    size_t avg_row_bytes = 64;   /* refined from every chunk scanned */
    int64_t tr_setup = ray_profile_now_ns() - tr_t0;
    while (chunk_offset < file_size || !wrote_any) {
        ray_t* row_offsets_hdr = NULL;
        int64_t* row_offsets = NULL;
        size_t next_offset = chunk_offset;
        int64_t cnt = 0;
        int64_t tr_c0 = ray_profile_now_ns();
        if (chunk_offset < file_size) {
            /* Parallel scan over a byte window sized from the rows seen so
             * far; the serial walk remains the fallback and the semantics. */
            cnt = build_row_offsets_window(buf, file_size, chunk_offset,
                                           rows_per_chunk, avg_row_bytes,
                                           data_has_quotes,
                                           &row_offsets, &row_offsets_hdr,
                                           &next_offset);
            if (cnt == -2)
                cnt = build_row_offsets_limited(buf, file_size, chunk_offset,
                                                rows_per_chunk, data_has_quotes,
                                                &row_offsets,
                                                &row_offsets_hdr, &next_offset);
            if (cnt > 0 && next_offset > chunk_offset)
                avg_row_bytes = (next_offset - chunk_offset) / (size_t)cnt;
            if (cnt <= 0) {
                scratch_free(row_offsets_hdr);
                err = (cnt < 0) ? RAY_ERR_CANCEL : RAY_ERR_IO;
                break;
            }
        }

        int64_t tr_c1 = ray_profile_now_ns();
        ray_t* tbl = csv_materialize_rows(path, buf, file_size, next_offset, row_offsets,
                                          cnt, ncols, delimiter, col_name_ids,
                                          resolved_types, sym_dom, opts);
        scratch_free(row_offsets_hdr);
        if (!tbl || RAY_IS_ERR(tbl)) {
            err = (tbl && RAY_IS_ERR(tbl)) ? ray_err_from_obj(tbl)
                                           : RAY_ERR_OOM;
            csv_keep_strict_error(tbl, err, opts);
            break;
        }
        int64_t tr_c2 = ray_profile_now_ns();

        /* One task per column: each writer owns its file, its cache and
         * its symfile domain (the domain probe takes the domain lock, the
         * symbol table read its own), so the columns of a chunk are
         * encoded and written side by side. */
        {
            csv_splayed_append_ctx_t actx = { .writers = writers, .tbl = tbl,
                                              .ncols = ncols, .err = RAY_OK, .done = 0,
                                              .col_ns = trace ? tr_col_ns : NULL };
            ray_pool_t* wpool = ray_pool_get();
            if (ray_pool_par_dispatch_ok(wpool, ncols, 2))
                ray_pool_dispatch_n(wpool, csv_splayed_append_task, &actx, (uint32_t)ncols);
            else
                for (int c = 0; c < ncols; c++) csv_splayed_append_task(&actx, 0, c, c + 1);
            err = actx.err;
            /* A cancel skips the tasks not yet started and the dispatch
             * returns normally: their columns miss this chunk (#716). */
            if (err == RAY_OK && atomic_load_explicit(&actx.done, memory_order_relaxed) != ncols)
                err = RAY_ERR_CANCEL;
        }
        ray_release(tbl);
        int64_t tr_c3 = ray_profile_now_ns();
        tr_scan += tr_c1 - tr_c0; tr_parse += tr_c2 - tr_c1; tr_append += tr_c3 - tr_c2; tr_chunks++;
        if (trace)
            fprintf(stderr, "csv.splayed: chunk=%" PRId64 " rows=%" PRId64 " scan=%.1fms parse=%.1fms append=%.1fms\n",
                    tr_chunks, cnt, TR_MS(tr_c1 - tr_c0), TR_MS(tr_c2 - tr_c1), TR_MS(tr_c3 - tr_c2));
        if (err != RAY_OK) break;
        wrote_any = true;
        /* The chunk's bytes are done with: drop them from the mapping so a
         * long file does not pin its whole length in resident memory. */
        if (next_offset > chunk_offset) {
            size_t ps = (size_t)sysconf(_SC_PAGESIZE);
            size_t a = (chunk_offset + ps - 1) & ~(ps - 1);
            size_t b = next_offset & ~(ps - 1);
            if (b > a) madvise((void*)(buf + a), b - a, MADV_DONTNEED);
        }
        if (cnt == 0) break;
        chunk_offset = next_offset;
    }
    /* A cancel that lands during the last chunk's appends, once every one
     * of them has started (or with the appends run in line), stops the
     * load before the symfile flush and the column finish. */
    if (err == RAY_OK && ray_interrupted()) err = RAY_ERR_CANCEL;

    /* Flush the symfile BEFORE committing column files (writer_close
     * renames tmp → final): columns must never reference positions the
     * symfile doesn't persist (sym-first crash ordering). */
    int64_t tr_loop_end = ray_profile_now_ns();
    if (trace) {
        ray_esc_fprintf(stderr, "csv.splayed: file=%s ncols=%d chunks=%" PRId64 " setup=%.1fms scan=%.1fms parse=%.1fms append=%.1fms loop=%.1fms\n",
                path, ncols, tr_chunks, TR_MS(tr_setup), TR_MS(tr_scan), TR_MS(tr_parse), TR_MS(tr_append),
                TR_MS(tr_loop_end - tr_t0 - tr_setup));
        /* the three columns whose append tasks took the longest in total:
         * the critical path of every chunk's column dispatch */
        for (int k = 0; k < 3 && k < ncols; k++) {
            int best = -1;
            for (int c = 0; c < ncols; c++)
                if (tr_col_ns[c] > 0 && (best < 0 || tr_col_ns[c] > tr_col_ns[best])) best = c;
            if (best < 0) break;
            ray_t* na = ray_sym_str(col_name_ids[best]);
            ray_esc_fprintf(stderr, "csv.splayed: append_top%d col=%s type=%d total=%.1fms\n", k + 1,
                    na ? ray_str_ptr(na) : "?", (int)resolved_types[best], TR_MS(tr_col_ns[best]));
            tr_col_ns[best] = -tr_col_ns[best];
        }
    }
    if (err == RAY_OK && sym_dom) {
        err = ray_sym_domain_flush(sym_dom, false);
    }
    int64_t tr_flush_end = ray_profile_now_ns();
    if (trace) fprintf(stderr, "csv.splayed: symfile_flush=%.1fms\n", TR_MS(tr_flush_end - tr_loop_end));

    /* Every column finishes as a pool task (STR pool merge, dictionary /
     * zone finish, index region, header, fclose), then the renames run
     * serially in column order; a failed finish publishes nothing. */
    memset(tr_col_ns, 0, sizeof(tr_col_ns));
    if (err == RAY_OK && csv_splayed_inject("close")) ray_request_interrupt();
    if (err == RAY_OK) err = ray_col_stream_close_all(writers, ncols, false, trace ? tr_col_ns : NULL);
    else for (int c = 0; c < ncols; c++) ray_col_stream_abort(&writers[c]);
    int64_t tr_close_end = ray_profile_now_ns();
    if (trace) {
        int64_t mx = 0; int mxc = -1;
        for (int c = 0; c < ncols; c++) if (tr_col_ns[c] > mx) { mx = tr_col_ns[c]; mxc = c; }
        ray_t* na = mxc >= 0 ? ray_sym_str(col_name_ids[mxc]) : NULL;
        ray_esc_fprintf(stderr, "csv.splayed: finish+publish=%.1fms longest_finish=%s %.1fms\n",
                TR_MS(tr_close_end - tr_flush_end),
                na ? ray_str_ptr(na) : "-", TR_MS(mx));
    }

    /* The domain was flushed before the closes and .d names columns through
     * the global symbol table, so drop its tables before .d is written. */
    if (sym_dom) { ray_sym_domain_release(sym_dom); sym_dom = NULL; }
    int64_t tr_rel_end = ray_profile_now_ns();
    if (trace) fprintf(stderr, "csv.splayed: domain_release=%.1fms\n", TR_MS(tr_rel_end - tr_close_end));

    /* A cancel that landed in the finish phase stops the load here:
     * without .d nothing is committed, and the caller's write finish
     * removes what this load created. */
    if (err == RAY_OK && ray_interrupted()) err = RAY_ERR_CANCEL;

    /* .d LAST — the commit marker.  All column files are renamed into
     * place by now and the symfile is flushed; a crash or error before
     * this point leaves a dir without .d, which loads as a *missing*
     * table, never a corrupt one. */
    if (err == RAY_OK) {
        ray_t* schema = ray_vec_new(RAY_STR, ncols > 0 ? ncols : 1);
        if (!schema || RAY_IS_ERR(schema)) {
            ray_error_free(schema);   /* owned here; ray_release leaves an error */
            schema = NULL;
            err = RAY_ERR_OOM;
        }
        for (int c = 0; schema && c < ncols; c++) {
            ray_t* na = ray_sym_str(col_name_ids[c]);
            ray_t* ns = na ? ray_str_vec_append(schema, ray_str_ptr(na), ray_str_len(na)) : NULL;
            if (!ns || RAY_IS_ERR(ns)) {
                /* a failed append leaves schema, which is ours; the
                 * append's error is freed (#1854) */
                ray_error_free(ns);
                ray_release(schema);
                schema = NULL;
                err = RAY_ERR_OOM;
            } else schema = ns;
        }
        if (schema) {
            err = ray_col_save_bulk(schema, schema_path);
            ray_release(schema);
        }
    }
    if (trace) fprintf(stderr, "csv.splayed: schema=%.1fms total=%.1fms\n",
                       TR_MS(ray_profile_now_ns() - tr_rel_end), TR_MS(ray_profile_now_ns() - tr_t0));
#undef TR_MS

    if (sym_dom) ray_sym_domain_release(sym_dom);
    ray_vm_unmap_file(buf, file_size);
    return err;
}

ray_err_t ray_csv_save_splayed_named_opts(const char* path, char delimiter, bool header,
                                          const int8_t* col_types_in, int32_t n_types,
                                          const int64_t* col_names_in, int32_t n_names,
                                          const char* dir, int64_t rows_per_chunk) {
    return ray_csv_save_splayed_mode(path, delimiter, header, col_types_in, n_types,
                                     col_names_in, n_names, dir, rows_per_chunk,
                                     RAY_COMPRESS_ABSENT);
}

ray_err_t ray_csv_save_splayed_mode(const char* path, char delimiter, bool header,
                                    const int8_t* col_types_in, int32_t n_types,
                                    const int64_t* col_names_in, int32_t n_names,
                                    const char* dir, int64_t rows_per_chunk, ray_compress_t mode) {
    return ray_csv_save_splayed_ex(path, delimiter, header, col_types_in, n_types,
                                   col_names_in, n_names, dir, rows_per_chunk, mode, NULL);
}

ray_err_t ray_csv_save_splayed_ex(const char* path, char delimiter, bool header,
                                  const int8_t* col_types_in, int32_t n_types,
                                  const int64_t* col_names_in, int32_t n_names,
                                  const char* dir, int64_t rows_per_chunk, ray_compress_t mode,
                                  ray_csv_opts_t* opts) {
    g_csv_src_fail.call = NULL;   /* this import's own failure only */
    if (ray_interrupted()) return RAY_ERR_CANCEL;
    if (!path || !dir) return RAY_ERR_DOMAIN;
    char sym_path[1024];
    int n = snprintf(sym_path, sizeof(sym_path), "%s/.sym", dir);
    if (n < 0 || (size_t)n >= sizeof(sym_path)) return RAY_ERR_RANGE;
    ray_splay_write_t write;
    ray_err_t err = ray_splay_write_begin_mode(dir, mode, &write);
    if (err != RAY_OK) return err;
    err = csv_save_splayed_to_dir(path, delimiter, header, col_types_in, n_types,
                                  col_names_in, n_names, write.dir,
                                  rows_per_chunk, sym_path, mode, write.cur, write.cur_err,
                                  opts);
    return ray_splay_write_finish(&write, err, false);
}

static ray_err_t csv_save_parted_impl(const char* path, char delimiter, bool header,
                                         const int8_t* col_types_in, int32_t n_types,
                                         const int64_t* col_names_in, int32_t n_names,
                                         const char* root, const char* table_name,
                                         int64_t rows_per_part, bool staged,
                                         ray_csv_opts_t* opts,
                                         ray_compress_t mode) {
    if (ray_interrupted()) return RAY_ERR_CANCEL;
    if (!path || !root || !table_name) return RAY_ERR_DOMAIN;
    if (rows_per_part <= 0) rows_per_part = CSV_PART_ROWS_DEFAULT;
    bool trace = ray_env_flag("RAY_CSV_TRACE");

    int fd = open(path, O_RDONLY);
    if (fd < 0) { csv_source_fail("open", errno); return RAY_ERR_IO; }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        csv_source_fail("stat", e);
        return RAY_ERR_IO;
    }
#ifdef S_ISDIR
    if (S_ISDIR(st.st_mode)) {
        close(fd);
        csv_source_fail("directory", 0);
        return RAY_ERR_IO;
    }
#endif
    if (st.st_size <= 0) {
        close(fd);
        csv_source_fail("empty", 0);
        return RAY_ERR_IO;
    }
    size_t file_size = (size_t)st.st_size;

    char* buf = (char*)ray_vm_map_fd_ro(fd, file_size);
    int map_errno = errno;
    close(fd);
    if (!buf) { csv_source_fail("map", map_errno); return RAY_ERR_IO; }

#ifdef __APPLE__
    madvise(buf, file_size, MADV_SEQUENTIAL);
#endif

    const char* buf_end = buf + file_size;
    const char* text = buf + csv_bom_len(buf, file_size);
    ray_err_t err = RAY_OK;

    if (delimiter == 0) {
        int commas = 0, tabs = 0;
        for (const char* q = text; q < buf_end && *q != '\n' && *q != '\r'; q++) {
            if (*q == ',') commas++;
            if (*q == '\t') tabs++;
        }
        delimiter = (tabs > commas) ? '\t' : ',';
    }

    int ncols = 1;
    {
        const char* q = text;
        bool in_quote = false;
        while (q < buf_end && (in_quote || (*q != '\n' && *q != '\r'))) {
            if (*q == '"') in_quote = !in_quote;
            else if (!in_quote && *q == delimiter) ncols++;
            q++;
        }
    }
    /* strict without a header: the schema's cell count (#1885 review) */
    if (opts && opts->strict && !header && col_types_in) ncols = n_types;
    if (ncols > CSV_MAX_COLS) {
        ray_vm_unmap_file(buf, file_size);
        return RAY_ERR_LIMIT;
    }
    if ((col_types_in && n_types != ncols) ||
        (col_names_in && n_names != ncols)) {
        ray_vm_unmap_file(buf, file_size);
        return RAY_ERR_LENGTH;
    }

    const char* p = text;
    char esc_buf[8192];
    int64_t col_name_ids[CSV_MAX_COLS];

    if (header) {
        if (opts && opts->strict) {
            ray_t* herr = csv_strict_header(opts, path, buf, buf_end, text, delimiter, ncols);
            if (herr) {
                if (!opts->err) opts->err = herr; else ray_error_free(herr);
                ray_vm_unmap_file(buf, file_size);
                return RAY_ERR_PARSE;
            }
        }
        for (int c = 0; c < ncols; c++) {
            const char* fld;
            size_t flen;
            char* dyn_esc = NULL;
            p = scan_field(p, buf_end, delimiter, &fld, &flen, esc_buf, &dyn_esc);
            col_name_ids[c] = ray_sym_intern(fld, flen);
            if (col_name_ids[c] < 0) {
                bool nul = ray_sym_has_nul(fld, flen);
                if (dyn_esc) ray_sys_free(dyn_esc);
                ray_vm_unmap_file(buf, file_size);
                if (!nul) return RAY_ERR_OOM;
                if (opts && !opts->err) opts->err = csv_nul_name_error(opts, c);
                return RAY_ERR_DOMAIN;
            }
            if (dyn_esc) ray_sys_free(dyn_esc);
        }
        p = csv_skip_eol(p, buf_end);   /* LF, CRLF, CR or LFCR (#1891) */
    } else if (col_names_in) {
        for (int c = 0; c < ncols; c++)
            col_name_ids[c] = col_names_in[c];
        const char* after = csv_skip_matching_header(text, buf_end, delimiter,
                                                     ncols, col_names_in, esc_buf);
        if (after) p = after;   /* file carried a header matching the names */
    } else {
        for (int c = 0; c < ncols; c++) {
            char name[32];
            snprintf(name, sizeof(name), "V%d", c + 1);
            col_name_ids[c] = ray_sym_intern(name, strlen(name));
        }
    }
    {
        ray_t* nerr = ray_names_check(col_name_ids, ncols, opts && opts->op ? opts->op : ".csv");
        if (nerr) {
            if (opts && !opts->err) opts->err = nerr; else ray_error_free(nerr);
            ray_vm_unmap_file(buf, file_size);
            return RAY_ERR_DOMAIN;
        }
    }

    size_t data_offset = (size_t)(p - buf);
    bool data_has_quotes = memchr(buf + data_offset, '"', file_size - data_offset) != NULL;
    if (trace) {
        fprintf(stderr,
                "csv.parted: file=%s size=%zu ncols=%d data_offset=%zu rows_per_part=%" PRId64 " root=%s table=%s\n",
                path, file_size, ncols, data_offset, rows_per_part, root, table_name);
    }

    int8_t resolved_types[CSV_MAX_COLS];
    if (col_types_in) {
        for (int c = 0; c < ncols; c++) {
            int8_t t = col_types_in[c];
            if (t < RAY_BOOL ||
                ((t >= RAY_TYPE_COUNT || !ray_elem_size(t)) && t != RAY_CSV_AUTO_TAG) ||
                t == RAY_TABLE) {
                ray_vm_unmap_file(buf, file_size);
                return RAY_ERR_TYPE;
            }
            resolved_types[c] = t;
        }
    } else if (!col_types_in) {
        ray_t* sample_offsets_hdr = NULL;
        int64_t* sample_offsets = NULL;
        int64_t sample_n = csv_streaming_sample(buf, file_size, data_offset,
                                                data_has_quotes,
                                                &sample_offsets,
                                                &sample_offsets_hdr);
        if (sample_n < 0) {
            ray_vm_unmap_file(buf, file_size);
            return RAY_ERR_CANCEL;
        }
        bool infer_ok = csv_infer_types_from_offsets(
            buf, buf_end, sample_offsets, sample_n, ncols, delimiter,
            esc_buf, resolved_types);
        scratch_free(sample_offsets_hdr);
        if (!infer_ok) {
            ray_vm_unmap_file(buf, file_size);
            return RAY_ERR_OOM;
        }
    }

    /* `INT` schema columns: resolve to a concrete narrowest width over the
     * whole file so every partition writes the same column type. */
    if (!csv_resolve_auto_streamed(buf, file_size, data_offset, ncols,
                                   delimiter, data_has_quotes, resolved_types)) {
        ray_vm_unmap_file(buf, file_size);
        return RAY_ERR_CANCEL;
    }

    err = ray_mkdir_p(root);
    if (err != RAY_OK) {
        ray_vm_unmap_file(buf, file_size);
        return err;
    }

    int64_t part = 0;
    size_t chunk_offset = data_offset;
    bool wrote_any = false;
    /* Hold the append domain across partitions. Without this reference each
     * save destroys its lookup table and reparses/reindexes the entire growing
     * vocabulary on the next partition. */
    ray_sym_domain_t* import_domain = NULL;
    for (int c = 0; c < ncols; c++) if (resolved_types[c] == RAY_SYM) {
        char sym_path[1024];
        int n = snprintf(sym_path,sizeof(sym_path),"%s/.sym",root);
        if (n < 0 || (size_t)n >= sizeof(sym_path)) err = RAY_ERR_RANGE;
        else if (!(import_domain = ray_sym_domain_open_or_create(sym_path))) err = RAY_ERR_IO;
        break;
    }
    if (err != RAY_OK) { ray_vm_unmap_file(buf,file_size); return err; }
    while (chunk_offset < file_size || !wrote_any) {
        ray_t* row_offsets_hdr = NULL;
        int64_t* row_offsets = NULL;
        size_t next_offset = chunk_offset;
        int64_t cnt = 0;
        if (chunk_offset < file_size) {
            cnt = build_row_offsets_limited(buf, file_size, chunk_offset,
                                            rows_per_part, data_has_quotes,
                                            &row_offsets,
                                            &row_offsets_hdr, &next_offset);
            if (cnt <= 0) {
                if (trace)
                    fprintf(stderr, "csv.parted: row-offset failure part=%" PRId64 " offset=%zu\n",
                            part, chunk_offset);
                scratch_free(row_offsets_hdr);
                err = (cnt < 0) ? RAY_ERR_CANCEL : RAY_ERR_IO;
                break;
            }
        }

        ray_t* tbl = csv_materialize_rows(path, buf, file_size, next_offset, row_offsets,
                                          cnt, ncols, delimiter, col_name_ids, resolved_types,
                                          import_domain, opts);
        if (!tbl || RAY_IS_ERR(tbl)) {
            err = (tbl && RAY_IS_ERR(tbl)) ? ray_err_from_obj(tbl)
                                           : RAY_ERR_OOM;
            csv_keep_strict_error(tbl, err, opts);
            scratch_free(row_offsets_hdr);
            if (trace)
                fprintf(stderr, "csv.parted: materialize failure part=%" PRId64 " rows=%" PRId64 "\n",
                        part, cnt);
            break;
        }

        /* Match Parquet parted output: build numeric zones while the bounded
         * decoded partition is resident, before serialization. */
        for (int64_t c = 0; c < ray_table_ncols(tbl); c++) {
            ray_t* col = ray_table_col_idx(tbl,c);
            if (col && RAY_IS_ERR(col)) { err = ray_err_from_obj(col); ray_error_free(col); break; }
            if (col->type == RAY_STR || col->type == RAY_SYM || col->type == RAY_F32 || col->type == RAY_GUID) continue;
            ray_retain(col);
            ray_t* indexed = col->len >= 65536 ? ray_index_attach_chunk_zone(&col,16) : ray_index_attach_zone(&col);
            if (indexed && RAY_IS_ERR(indexed)) {
                err = ray_err_from_obj(indexed); ray_release(indexed); ray_release(col);
                break;
            }
            err = ray_table_set_col_idx(tbl,c,col); ray_release(col);   /* the column not replaced is the failure (#1864) */
            if (err != RAY_OK) break;
        }
        if (err != RAY_OK) { ray_release(tbl); scratch_free(row_offsets_hdr); break; }

        char leaf[1024];
        int n = snprintf(leaf, sizeof(leaf), "%s/%" PRId64 "/%s", root, part, table_name);
        if (n < 0 || (size_t)n >= sizeof(leaf)) {
            ray_release(tbl);
            scratch_free(row_offsets_hdr);
            err = RAY_ERR_RANGE;
            break;
        }

        if (trace)
            ray_esc_fprintf(stderr, "csv.parted: save part=%" PRId64 " rows=%" PRId64 " leaf=%s\n",
                    part, cnt, leaf);
        /* Every partition encodes against the parted root's shared
         * symfile (root/.sym) — one domain for the whole table. */
        char root_sym[1024];
        int sn = snprintf(root_sym, sizeof(root_sym), "%s/.sym", root);
        if (sn < 0 || (size_t)sn >= sizeof(root_sym)) {
            ray_release(tbl);
            scratch_free(row_offsets_hdr);
            err = RAY_ERR_RANGE;
            break;
        }
        err = staged ? ray_splay_save_staged_bulk_mode(tbl, leaf, root_sym, mode)
                     : ray_splay_save_bulk_mode(tbl, leaf, root_sym, mode);
        ray_release(tbl);
        scratch_free(row_offsets_hdr);
        if (err != RAY_OK) {
            if (trace)
                fprintf(stderr, "csv.parted: save failure part=%" PRId64 " err=%s\n",
                        part, ray_err_code_str(err));
            break;
        }
        wrote_any = true;
        if (cnt == 0) break;
        chunk_offset = next_offset;
        part++;
    }

    /* Staged imports write the growing vocabulary once, after all partitions.
     * Existing roots retain the flush-before-column live-write protocol. */
    if (err == RAY_OK && staged && import_domain)
        err = ray_sym_domain_flush(import_domain, false);
    if (import_domain) ray_sym_domain_release(import_domain);
    ray_vm_unmap_file(buf, file_size);
    if (trace)
        fprintf(stderr, "csv.parted: done err=%s\n", ray_err_code_str(err));
    return err;
}

/* `root` without trailing separators, and the staging directory a new
 * root is imported into.  Shared with the builtin so its errors can name
 * the directory.  Returns RAY_OK or RAY_ERR_RANGE (path too long). */
ray_err_t ray_csv_parted_paths(const char* root, char* dest, size_t dest_size,
                               char* staging, size_t staging_size) {
    size_t len = strlen(root);
    while (len > 1 && (root[len-1] == '/' || root[len-1] == '\\')) len--;
    if (len >= dest_size) return RAY_ERR_RANGE;
    memcpy(dest,root,len); dest[len] = 0;
    int n = snprintf(staging,staging_size,"%s.csv-partial",dest);
    if (n < 0 || (size_t)n >= staging_size) return RAY_ERR_RANGE;
    return RAY_OK;
}

ray_err_t ray_csv_save_parted_named_opts(const char* path, char delimiter, bool header,
                                         const int8_t* col_types, int32_t n_types,
                                         const int64_t* col_names, int32_t n_names,
                                         const char* root, const char* table_name,
                                         int64_t rows_per_part) {
    return ray_csv_save_parted_mode(path, delimiter, header, col_types, n_types,
                                    col_names, n_names, root, table_name,
                                    rows_per_part, RAY_COMPRESS_ABSENT);
}

ray_err_t ray_csv_save_parted_mode(const char* path, char delimiter, bool header,
                                   const int8_t* col_types, int32_t n_types,
                                   const int64_t* col_names, int32_t n_names,
                                   const char* root, const char* table_name,
                                   int64_t rows_per_part, ray_compress_t mode) {
    return ray_csv_save_parted_ex(path, delimiter, header, col_types, n_types,
                                  col_names, n_names, root, table_name,
                                  rows_per_part, mode, NULL);
}

ray_err_t ray_csv_save_parted_ex(const char* path, char delimiter, bool header,
                                 const int8_t* col_types, int32_t n_types,
                                 const int64_t* col_names, int32_t n_names,
                                 const char* root, const char* table_name,
                                 int64_t rows_per_part, ray_compress_t mode,
                                 ray_csv_opts_t* opts) {
    g_csv_src_fail.call = NULL;   /* this import's own failure only */
    if (!path || !root || !*root || !table_name || !*table_name ||
        table_name[0] == '.' || strchr(table_name,'/') || strchr(table_name,'\\'))
        return RAY_ERR_DOMAIN;
    if (ray_interrupted()) return RAY_ERR_CANCEL;
    char dest[1024], staging[1100];
    ray_err_t perr = ray_csv_parted_paths(root,dest,sizeof(dest),staging,sizeof(staging));
    if (perr != RAY_OK) return perr;
    struct stat st;
    if (stat(dest,&st) == 0)
        return csv_save_parted_impl(path,delimiter,header,col_types,n_types,
                                   col_names,n_names,dest,table_name,rows_per_part,false,opts,mode);
    /* Fail on an unreadable input before claiming the staging directory:
     * failed staging is retained and blocks the root, which a mistyped
     * source path must not do. */
    FILE* in = fopen(path,"rb");
    if (!in) { csv_source_fail("open", errno); return RAY_ERR_IO; }
    fclose(in);
    /* Keep mkdir-p's parent creation, but claim the staging root exclusively.
     * A failed import remains available for diagnosis and is never reused. */
    char* slash = strrchr(dest,'/');
    if (slash && slash != dest) {
        *slash = 0;
        ray_err_t e = ray_mkdir_p(dest);
        *slash = '/';
        if (e != RAY_OK) return e;
    }
#ifdef RAY_OS_WINDOWS
    if (!CreateDirectoryA(staging,NULL)) return RAY_ERR_IO;
#else
    if (mkdir(staging,0755) != 0) return RAY_ERR_IO;
#endif
    ray_err_t err = csv_save_parted_impl(path,delimiter,header,col_types,n_types,
                                       col_names,n_names,staging,table_name,rows_per_part,true,opts,mode);
    if (err != RAY_OK) {
        /* Failed staging is kept for diagnosis only when it holds a
         * partition.  A failure before the first one (a type vector that
         * does not match, an empty or unreadable source) leaves at most
         * the symfile, and keeping that would only block the root. */
        char probe[1200];
        snprintf(probe,sizeof(probe),"%s/0",staging);
        if (stat(probe,&st) != 0) {
            snprintf(probe,sizeof(probe),"%s/.sym",staging);
            remove(probe);
#ifdef RAY_OS_WINDOWS
            RemoveDirectoryA(staging);
#else
            rmdir(staging);
#endif
        }
        return err;
    }
    if (ray_interrupted()) return RAY_ERR_CANCEL;
    if (stat(dest,&st) == 0) return RAY_ERR_IO;
    return ray_file_rename_new(staging,dest);
}

/* --------------------------------------------------------------------------
 * ray_read_csv — convenience wrapper with default options
 * -------------------------------------------------------------------------- */

ray_t* ray_read_csv(const char* path) {
    return ray_read_csv_opts(path, 0, true, NULL, 0);
}

/* ============================================================================
 * ray_write_csv — Write a table to a CSV file (RFC 4180)
 *
 * Writes header row with column names, then data rows.
 * Strings containing commas, quotes, or newlines are quoted.
 * Returns RAY_OK on success, error code on failure.
 * ============================================================================ */

/* -----------------------------------------------------------------------------
 * .csv.write writer state
 *
 * Wraps FILE* with a sticky error flag so the dispatch loop can stay flat
 * and still report the first I/O error.  On any write failure subsequent
 * writes are skipped and the final ray_write_csv returns RAY_ERR_IO.
 * --------------------------------------------------------------------------- */

typedef struct csv_writer_t {
    FILE*     fp;
    int       err;     /* 0 = OK, non-zero = sticky error */
    int       errnum;  /* errno of the first failing call, 0 for none (#1883) */
} csv_writer_t;

/* The writer failed: keep the errno of the first failing call. */
static inline void cw_fail(csv_writer_t* w, int e) {
    if (!w->err) w->errnum = e;
    w->err = 1;
}

static inline void cw_putc(csv_writer_t* w, int c) {
    if (w->err) return;
    if (fputc(c, w->fp) == EOF) cw_fail(w, errno);
}

static inline void cw_write(csv_writer_t* w, const char* s, size_t len) {
    if (w->err || len == 0) return;
    if (fwrite(s, 1, len, w->fp) != len) cw_fail(w, errno);
}

static inline void cw_puts(csv_writer_t* w, const char* s) {
    if (!s) return;
    cw_write(w, s, strlen(s));
}

/* bounded, error-propagating fprintf replacement */
static void cw_printf(csv_writer_t* w, const char* fmt, ...) {
    if (w->err) return;
    char buf[64];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) { cw_fail(w, 0); return; }
    if ((size_t)n >= sizeof(buf)) { cw_fail(w, 0); return; }
    cw_write(w, buf, (size_t)n);
}

/* Write a string value, quoting if it contains special chars */
static void csv_write_str(csv_writer_t* w, const char* s, size_t len) {
    int need_quote = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == ',' || s[i] == '"' || s[i] == '\n' || s[i] == '\r') {
            need_quote = 1;
            break;
        }
    }
    if (need_quote) {
        cw_putc(w, '"');
        size_t start = 0;
        for (size_t i = 0; i < len; i++) {
            if (s[i] == '"') {
                cw_write(w, s + start, i - start);
                cw_putc(w, '"');   /* escaped quote */
                start = i;
            }
        }
        cw_write(w, s + start, len - start);
        cw_putc(w, '"');
    } else {
        cw_write(w, s, len);
    }
}

static void csv_write_date(csv_writer_t* w, int32_t v) {
    /* days since 2000-01-01 → YYYY-MM-DD, civil_from_days (Hinnant) */
    int32_t z = v + 10957 + 719468;
    int32_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint32_t doe = (uint32_t)(z - era * 146097);
    uint32_t yoe = (doe - doe/1460 + doe/36524 - doe/146096) / 365;
    int32_t  y = (int32_t)yoe + era * 400;
    uint32_t doy = doe - (365*yoe + yoe/4 - yoe/100);
    uint32_t mp = (5*doy + 2) / 153;
    int32_t  d = (int32_t)(doy - (153*mp + 2)/5 + 1);
    int32_t  m = (int32_t)(mp < 10 ? mp + 3 : mp - 9);
    if (m <= 2) y++;
    cw_printf(w, "%04d-%02d-%02d", y, m, d);
}

static void csv_write_time(csv_writer_t* w, int32_t ms) {
    /* RAY_TIME is a signed ms-of-day. Negative values represent
     * negative durations (Rayforce convention); render them
     * with a leading "-" and the absolute magnitude rather than
     * wrapping modulo one day, which would lose the sign. */
    int32_t sign = ms < 0 ? -1 : 1;
    /* Absolute value: handle INT32_MIN by widening. */
    uint32_t u = (ms == INT32_MIN) ? (uint32_t)INT32_MAX + 1u : (uint32_t)(sign == -1 ? -ms : ms);
    uint32_t h    = u / 3600000u;
    uint32_t mi   = (u % 3600000u) / 60000u;
    uint32_t s    = (u % 60000u)   / 1000u;
    uint32_t frac = u % 1000u;
    if (sign == -1) cw_putc(w, '-');
    if (frac) cw_printf(w, "%02u:%02u:%02u.%03u", h, mi, s, frac);
    else      cw_printf(w, "%02u:%02u:%02u", h, mi, s);
}

static void csv_write_timestamp(csv_writer_t* w, int64_t ns) {
    /* RAY_TIMESTAMP stores *nanoseconds* since 2000-01-01, matching
     * the language-level formatter (src/lang/format.c:ts_to_parts).
     * Splitting with C's truncating / and % rounds toward zero, so
     * fix up after the fact for negative values. */
    const int64_t NS_PER_DAY = 86400000000000LL;
    int64_t days   = ns / NS_PER_DAY;
    int64_t ns_in  = ns % NS_PER_DAY;
    if (ns_in < 0) { days--; ns_in += NS_PER_DAY; }
    /* int64 ns / NS_PER_DAY is bounded by ±~106,752 days above INT32,
     * so even INT64_MIN fits once converted to days. Still, use
     * int64 through csv_write_date by taking the low bits — any
     * timestamp that actually fits in an int64 ns count produces a
     * days value well within int32 range (~±5.88M years). */
    csv_write_date(w, (int32_t)days);
    cw_putc(w, 'T');
    uint64_t tns  = (uint64_t)ns_in;
    uint32_t h    = (uint32_t)(tns / 3600000000000ULL);
    uint32_t mi   = (uint32_t)((tns % 3600000000000ULL) / 60000000000ULL);
    uint32_t s    = (uint32_t)((tns % 60000000000ULL)   / 1000000000ULL);
    uint32_t frac = (uint32_t)(tns % 1000000000ULL);
    if (frac) cw_printf(w, "%02u:%02u:%02u.%09u", h, mi, s, frac);
    else      cw_printf(w, "%02u:%02u:%02u", h, mi, s);
}

static void csv_write_f64(csv_writer_t* w, double v) {
    if (isnan(v)) { cw_puts(w, "nan"); return; }
    if (isinf(v)) { cw_puts(w, v < 0 ? "-inf" : "inf"); return; }
    /* %.17g is the standard round-trip format, with a '.' whatever the
     * host's LC_NUMERIC (a comma would also split the field). */
    if (w->err) return;
    char buf[64];
    int n = ray_snprintf_c(buf, sizeof(buf), "%.17g", v);
    if (n < 0 || (size_t)n >= sizeof(buf)) { cw_fail(w, 0); return; }
    cw_write(w, buf, (size_t)n);
    /* A whole value prints as an integer ("150", "-0"); add ".0" so a
     * schema-less read infers F64 again and -0.0 is written "-0.0".
     * Exponent forms ("1e+17") already read back as F64. */
    if (!memchr(buf, '.', (size_t)n) && !memchr(buf, 'e', (size_t)n))
        cw_write(w, ".0", 2);
}

static void csv_write_guid(csv_writer_t* w, const uint8_t* g) {
    /* RFC 4122 canonical: xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx */
    cw_printf(w,
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        g[0], g[1], g[2],  g[3],  g[4],  g[5],  g[6],  g[7],
        g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

/* Per-column resolution: slice-aware data pointer, base row offset,
 * underlying parent (for ray_vec_is_null), and a cached null flag. */
typedef struct csv_col_info_t {
    ray_t*        col;            /* original column (may be sliced) */
    ray_t*        data_owner;     /* slice_parent or col */
    int64_t       base_row;       /* slice_offset or 0 */
    const void*   data;           /* ray_data(data_owner) */
    int8_t        type;
    uint8_t       attrs;          /* of data_owner */
    bool          has_nulls;      /* requires per-row ray_vec_is_null probe */
} csv_col_info_t;

static void csv_col_info_init(csv_col_info_t* ci, ray_t* col) {
    ci->col        = col;
    ci->data_owner = col;
    ci->base_row   = 0;
    if (col && (col->attrs & RAY_ATTR_SLICE) && col->slice_parent) {
        ci->data_owner = col->slice_parent;
        ci->base_row   = col->slice_offset;
    }
    ci->type  = col ? col->type : 0;
    ci->attrs = ci->data_owner ? ci->data_owner->attrs : 0;
    ci->data  = ci->data_owner ? ray_data(ci->data_owner) : NULL;
    /* has_nulls must consult the slice_parent, since a slice view
     * never carries its own null bitmap — ray_vec_is_null handles the
     * redirect but we still want a fast bypass when neither has nulls. */
    ci->has_nulls = ray_vec_may_have_nulls(col);
}

static void csv_write_cell(csv_writer_t* w, const csv_col_info_t* ci, int64_t r) {
    if (!ci->col) return;
    /* Null cell -> empty field (consistent with .csv.read). */
    if (ci->has_nulls && ray_vec_is_null(ci->col, r)) return;

    int64_t dr = ci->base_row + r;
    int8_t t   = ci->type;
    const void* d = ci->data;

    switch (t) {
    case RAY_I64: case RAY_TIMESTAMP: break; /* handled below */
    default: break;
    }

    switch (t) {
    case RAY_I64:
        cw_printf(w, "%" PRId64, ((const int64_t*)d)[dr]);
        break;
    case RAY_I32:
        cw_printf(w, "%" PRId32, ((const int32_t*)d)[dr]);
        break;
    case RAY_I16:
        cw_printf(w, "%d", (int)((const int16_t*)d)[dr]);
        break;
    case RAY_BOOL:
        cw_puts(w, ((const uint8_t*)d)[dr] ? "true" : "false");
        break;
    case RAY_U8:
        cw_printf(w, "%u", (unsigned)((const uint8_t*)d)[dr]);
        break;
    case RAY_F64:
        csv_write_f64(w, ((const double*)d)[dr]);
        break;
    case RAY_F32:
        csv_write_f64(w, (double)((const float*)d)[dr]);
        break;
    case RAY_DATE:
        csv_write_date(w, ((const int32_t*)d)[dr]);
        break;
    case RAY_TIME:
        csv_write_time(w, ((const int32_t*)d)[dr]);
        break;
    case RAY_TIMESPAN: {
        char text[64];
        int n = ray_format_timespan(text, sizeof(text), ((const int64_t*)d)[dr]);
        if (n > 0 && n < (int)sizeof(text)) cw_write(w, text, (size_t)n);
        break;
    }
    case RAY_TIMESTAMP:
        csv_write_timestamp(w, ((const int64_t*)d)[dr]);
        break;
    case RAY_SYM: {
        /* cell-data: resolve through the column's domain (data_owner is
         * the slice parent when sliced — same data, same dictionary). */
        ray_t* s = ray_sym_vec_cell(ci->data_owner, dr);
        if (s) csv_write_str(w, ray_str_ptr(s), ray_str_len(s));
        /* unknown sym id -> empty field rather than a phantom value */
        break;
    }
    case RAY_STR: {
        /* ray_str_vec_get accepts the original (possibly sliced) col and
         * resolves the parent+offset internally.  It returns NULL for
         * nulls, which we already filtered above, so treat NULL as
         * empty-but-valid (e.g. a 0-length inline string). */
        size_t slen = 0;
        const char* sp = ray_str_vec_get(ci->col, r, &slen);
        csv_write_str(w, sp ? sp : "", slen);
        break;
    }
    case RAY_GUID:
        csv_write_guid(w, (const uint8_t*)d + dr * 16);
        break;
    case RAY_LIST: {
        /* LIST cells: recursively format each element as a string via
         * the atom's printable representation.  For nested tables /
         * lists-of-lists this produces a best-effort flat string; the
         * whole list field is quoted to keep commas inside from
         * breaking column alignment.  A LIST element is itself a
         * ray_t*, so reuse ray_fmt to get a string form. */
        ray_t** elems = (ray_t**)d;
        ray_t* e = elems[dr];
        if (!e || RAY_IS_ERR(e)) return;
        ray_t* fmt = ray_fmt(e, false);
        if (!fmt || RAY_IS_ERR(fmt)) return;
        csv_write_str(w, ray_str_ptr(fmt), ray_str_len(fmt));
        ray_release(fmt);
        break;
    }
    default:
        /* Unhandled type: emit an empty field rather than corrupting
         * downstream columns.  Callers can inspect the file and see
         * the missing data explicitly. */
        break;
    }
}

/* Remove the temporary file of a failed write and leave errno as `e`, the
 * failing call's errno saved straight after it (0 for no OS reason), so the
 * caller names that reason whatever the cleanup calls did (#1883). */
static void csv_remove_with_errno(const char* tmp_path, int e) {
    remove(tmp_path);
    errno = e;
}

ray_err_t ray_write_csv(ray_t* table, const char* path) {
    if (!table || !path || path[0] == '\0') return RAY_ERR_TYPE;

    int64_t ncols = ray_table_ncols(table);
    int64_t nrows = ray_table_nrows(table);
    if (ncols <= 0) return RAY_ERR_TYPE;

    /* Crash-safe atomic write: tmp -> fsync -> rename. Mirrors
     * ray_col_save so an interrupted write never replaces the
     * destination with a partial file. */
    char tmp_path[1024];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path) >= (int)sizeof(tmp_path)) {
        errno = ENAMETOOLONG;
        return RAY_ERR_IO;
    }

    FILE* fp = fopen(tmp_path, "wb");
    if (!fp) return RAY_ERR_IO;

    csv_writer_t w = { .fp = fp, .err = 0, .errnum = 0 };

    /* Resolve every column once (slice parent, nullability, type) so
     * the hot loop just indexes into pre-computed pointers. */
    ray_t* col_info_block = ray_alloc((size_t)ncols * sizeof(csv_col_info_t));
    if (!col_info_block || RAY_IS_ERR(col_info_block)) {
        fclose(fp);
        csv_remove_with_errno(tmp_path, 0);
        return RAY_ERR_OOM;
    }
    csv_col_info_t* ci = (csv_col_info_t*)ray_data(col_info_block);
    for (int64_t c = 0; c < ncols; c++) {
        ray_t* col = ray_table_col_idx(table, c);
        if (col && RAY_IS_ERR(col)) {
            ray_err_t ce = ray_err_from_obj(col);
            ray_error_free(col);
            ray_free(col_info_block);
            fclose(fp);
            csv_remove_with_errno(tmp_path, 0);
            return ce;
        }
        csv_col_info_init(&ci[c], col);
    }

    /* Header row: column names */
    for (int64_t c = 0; c < ncols; c++) {
        if (c > 0) cw_putc(&w, ',');
        int64_t name_id = ray_table_col_name(table, c);
        ray_t* name_atom = ray_sym_str(name_id);
        if (name_atom)
            csv_write_str(&w, ray_str_ptr(name_atom), ray_str_len(name_atom));
    }
    cw_putc(&w, '\n');

    /* Data rows */
    for (int64_t r = 0; r < nrows && !w.err; r++) {
        for (int64_t c = 0; c < ncols; c++) {
            if (c > 0) cw_putc(&w, ',');
            csv_write_cell(&w, &ci[c], r);
        }
        cw_putc(&w, '\n');
    }

    ray_free(col_info_block);

    /* Flush user-space buffer before fsync/rename. */
    if (fflush(fp) != 0) cw_fail(&w, errno);
    if (fclose(fp) != 0) cw_fail(&w, errno);

    if (w.err) {
        csv_remove_with_errno(tmp_path, w.errnum);
        return RAY_ERR_IO;
    }

    /* fsync the temp file so the rename is backed by durable bytes. */
    ray_fd_t fd = ray_file_open(tmp_path, RAY_OPEN_READ | RAY_OPEN_WRITE);
    if (fd == RAY_FD_INVALID) { csv_remove_with_errno(tmp_path, errno); return RAY_ERR_IO; }
    ray_err_t sync_err = ray_file_sync(fd);
    int sync_errno = errno;   /* before the close changes it */
    ray_file_close(fd);
    if (sync_err != RAY_OK) { csv_remove_with_errno(tmp_path, sync_errno); return sync_err; }

    ray_err_t rn_err = ray_file_rename(tmp_path, path);
    if (rn_err != RAY_OK) { csv_remove_with_errno(tmp_path, errno); return rn_err; }

    return RAY_OK;
}
