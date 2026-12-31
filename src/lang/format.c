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

#include "core/platform.h"   /* ray_stack_short: the depth guard */
#include "ops/colgather.h"   /* fmt_enc_window: the shown rows of an encoded column */
#include "core/timespan.h"
#include "ops/walkmemo.h"   /* ray_dup_t */
#include "lang/format.h"
#include "lang/env.h"
#include "table/table.h"
#include "table/sym.h"
#include "lang/eval.h"
#include "ops/ops.h"    /* RAY_LAZY, ray_lazy_materialize */
#include "ops/internal.h"
#include "mem/heap.h"
#include "vec/atom.h"    /* ray_str_adopt */
#include "core/numparse.h"
#include "core/termesc.h"   /* an error line is escaped (#1935) */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <inttypes.h>
#include <limits.h>

/* ===== Internal growable buffer ===== */

typedef struct {
    char*   buf;
    int32_t len;
    int32_t cap;
    ray_t*  block;  /* ray_alloc'd backing block */
    bool    err;        /* sticky: set on the 2GiB cap or a failed ray_alloc.
                         * Once set, every append is a no-op and fmt_to_str
                         * returns an error instead of a string. */
    const char* err_msg;/* why err was set, surfaced by fmt_to_str */
    FILE*   sink;       /* when set, full content is written here and the
                         * buffer emptied as it passes FMT_SINK_FLUSH bytes;
                         * only for modes that never read back what they
                         * appended (mode 2) */
    bool    io_err;     /* err was a failed write to sink */
    int64_t limit;      /* when non-zero, output beyond this many bytes is an error */
    bool    over_limit; /* err was the byte limit */
    bool    flushed;    /* some output already reached sink */
    char    cause_code[16];   /* code of the error that stopped a column from loading */
    char    cause_msg[192];   /* its detail (names the column file) */
    uint64_t base;      /* bytes already flushed to sink: base + len is all written */
    int64_t  clip;      /* when non-zero, the buffer stops (err) at its first growth
                         * once len has reached it: a table cell needs no more
                         * than its shown width */
    ray_dup_t dup;      /* what is written again for shared parts (#1627); a write
                         * that is part of a larger one holds that one's tracker
                         * here while it runs (fmt_dup_in/fmt_dup_out, #1648) */
    const ray_t* skip;  /* the value fmt_obj_watched is writing (its body's turn) */
} fmt_buf_t;

static inline uint64_t fmt_out(const fmt_buf_t* b) { return b->base + (uint64_t)b->len; }

#define FMT_SINK_FLUSH ((int64_t)1 << 20)

/* The fmt_* append helpers are all void and have no caller to return an error
 * to, so a growth failure (the 2GiB int32 buffer ceiling, or a ray_alloc that
 * fails under memory pressure) sets the sticky `err` flag instead of writing
 * out of bounds.  Every append checks it and becomes a no-op, and fmt_to_str
 * turns it into a RAY_IS_ERR result.  This must NOT abort(): ray_fmt runs on
 * IPC-server threads formatting client-supplied values (e.g. a client
 * (println <huge vector>) or query-log of the raw payload), so a process-fatal
 * path here is remotely triggerable — a recoverable error keeps the server up
 * and every ray_fmt caller already checks RAY_IS_ERR. */
static void fmt_init(fmt_buf_t* b) {
    b->err     = false;
    b->err_msg = NULL;
    b->sink    = NULL;
    b->io_err  = false;
    b->flushed = false;
    b->limit   = 0;
    b->over_limit = false;
    b->cause_code[0] = '\0';
    b->cause_msg[0]  = '\0';
    b->base    = 0;
    b->clip    = 0;
    b->skip    = NULL;
    ray_dup_begin(&b->dup);
    b->block   = ray_alloc(256);
    if (!b->block) {   /* ray_alloc returns NULL (never an error object) on failure */
        b->err = true; b->err_msg = "cannot allocate the initial output buffer";
        b->buf = NULL; b->len = 0; b->cap = 0;
        return;
    }
    b->buf   = (char*)ray_data(b->block);
    b->len   = 0;
    b->cap   = 256;
}

static void fmt_destroy(fmt_buf_t* b) {
    ray_dup_end(&b->dup);
    if (b->block) {
        ray_free(b->block);
        b->block = NULL;
        b->buf   = NULL;
        b->len   = 0;
        b->cap   = 0;
    }
}

/* A buffer grown to this many bytes or more grows through ray_realloc_raw,
 * in place once it is a direct block; a smaller one as a fresh block. */
#define FMT_RAW_GROW_MIN ((int64_t)1 << 20)

/* extra is int64 so a >2GiB length from a call site reaches the ceiling check
 * intact instead of wrapping int32 first (a length in [2^31,2^32) used to wrap
 * negative and, via the fast path below, sneak past as a no-grow "fit"). */
static void fmt_ensure_space(fmt_buf_t* b, int64_t extra, bool terminator) {
    if (b->err) return;
    /* Guard a negative/oversize request BEFORE the fast-path return: for a
     * negative extra, need = len + extra < len <= cap, so the fast path would
     * otherwise return first and leave the bad length to a wild memcpy. */
    if (extra < 0) { b->err = true; b->err_msg = "invalid negative format length"; return; }
    if (b->sink && b->len > 0 && (int64_t)b->len + extra > FMT_SINK_FLUSH) {
        if (fwrite(b->buf, 1, (size_t)b->len, b->sink) != (size_t)b->len) {
            b->err = true; b->io_err = true; b->err_msg = "cannot write formatted output";
            return;
        }
        b->base += (uint64_t)b->len;
        b->len = 0;
        b->flushed = true;
    }
    int64_t need = (int64_t)b->len + extra;
    if (b->limit && need > b->limit) {
        b->err = true; b->over_limit = true; b->err_msg = "output exceeds the byte limit";
        return;
    }
    /* vsnprintf needs a NUL slot that is not part of the output limit. */
    if (terminator) need++;
    if (need <= (int64_t)b->cap) return;
    /* A clipped buffer (a table cell) stops at its first growth past the
     * clip: it holds at least that much already, all the cell shows. */
    if (b->clip && b->len >= b->clip) { b->err = true; b->err_msg = "clipped"; return; }
    if (need > (int64_t)INT32_MAX) {
        /* int32 buffer ceiling: the doubling loop and cap field are int32, so
         * 2GiB is the hard limit.  Fail loud but recoverable, not abort(). */
        b->err = true; b->err_msg = "formatted output exceeds the 2GiB buffer limit";
        return;
    }
    int64_t new_cap = b->cap;
    while (new_cap < need)
        new_cap *= 2;
    if (new_cap > (int64_t)INT32_MAX)
        new_cap = INT32_MAX;
    char* new_buf;
    if (RAY_LIKELY(new_cap < FMT_RAW_GROW_MIN)) {
        ray_t* new_block = ray_alloc((size_t)new_cap);
        if (!new_block) {   /* ray_alloc returns NULL on failure, never an error object */
            b->err = true; b->err_msg = "out of memory growing the output buffer";
            return;
        }
        new_buf = (char*)ray_data(new_block);
        memcpy(new_buf, b->buf, (size_t)b->len);
        ray_free(b->block);
    } else {
        /* A large buffer grows in place, and the blocks it outgrows are
         * not kept: each was held beside its successor (#3550).  As plain
         * bytes, since ray_realloc_raw sets the block's length. */
        b->block->type = RAY_U8;
        new_buf = ray_realloc_raw(b->buf, (size_t)new_cap);
        if (!new_buf) {   /* the old buffer is kept, still ours */
            b->err = true; b->err_msg = "out of memory growing the output buffer";
            return;
        }
    }
    b->block = (ray_t*)(new_buf - 32);   /* the block header before the data */
    b->buf   = new_buf;
    b->cap   = (int32_t)new_cap;   /* new_cap <= INT32_MAX by the clamp above */
}

static void fmt_ensure(fmt_buf_t* b, int64_t extra) {
    fmt_ensure_space(b, extra, false);
}

static void fmt_putc(fmt_buf_t* b, char c) {
    fmt_ensure(b, 1);
    if (b->err) return;
    b->buf[b->len++] = c;
}

static void fmt_puts(fmt_buf_t* b, const char* s) {
    int64_t slen = (int64_t)strlen(s);
    fmt_ensure(b, slen);
    if (b->err) return;
    memcpy(b->buf + b->len, s, (size_t)slen);
    b->len += (int32_t)slen;   /* safe: fmt_ensure enforced need <= INT32_MAX */
}

static void fmt_printf(fmt_buf_t* b, const char* fmt, ...) {
    if (b->err) return;
    va_list ap;

    /* Try to fit in remaining space first */
    va_start(ap, fmt);
    int32_t avail = b->cap - b->len;
    int n = vsnprintf(b->buf + b->len, (size_t)avail, fmt, ap);
    va_end(ap);

    if (n < 0) return; /* encoding error */

    /* The byte limit is checked here too: text that fits the current capacity
     * never reaches fmt_ensure, where the other writers check it. */
    if (b->limit && (int64_t)b->len + n > b->limit) {
        b->err = true; b->over_limit = true; b->err_msg = "output exceeds the byte limit";
        return;
    }

    if (n < avail) {
        b->len += n;
        return;
    }

    /* Need more space — grow and retry */
    fmt_ensure_space(b, n, true);
    if (b->err) return;
    va_start(ap, fmt);
    vsnprintf(b->buf + b->len, (size_t)(b->cap - b->len), fmt, ap);
    va_end(ap);
    b->len += n;
}

static void fmt_putn(fmt_buf_t* b, const char* s, int64_t n) {
    fmt_ensure(b, n);
    if (b->err) return;
    memcpy(b->buf + b->len, s, (size_t)n);
    b->len += (int32_t)n;   /* safe: fmt_ensure enforced need <= INT32_MAX */
}

static ray_t* fmt_to_str(fmt_buf_t* b) {
    if (b->err) {
        if (b->over_limit) {
            int64_t lim = b->limit;
            fmt_destroy(b);
            return ray_error("limit", "repr: output exceeds the limit of %lld bytes", (long long)lim);
        }
        ray_t* e = b->cause_code[0]
            ? ray_error(b->cause_code, "%s: %s", b->err_msg, b->cause_msg)
            : ray_error("format", "%s", b->err_msg ? b->err_msg : "output buffer error");
        fmt_destroy(b);
        return e;
    }
    if (RAY_UNLIKELY(ray_is_direct(b->block))) {
        /* The buffer becomes the string: copied, the text was held twice. */
        ray_t* blk = b->block;
        size_t len = (size_t)b->len;
        b->block = NULL;
        fmt_destroy(b);
        return ray_str_adopt(blk, len);
    }
    ray_t* result = ray_str(b->buf, (size_t)b->len);
    fmt_destroy(b);
    return result;
}

#ifdef DEBUG
/* Exercise the printf growth path directly: language repr values usually
 * finish with a delimiter, so they do not expose its exact-limit boundary. */
ray_t* ray_fmt_test_printf_growth(int64_t limit) {
    fmt_buf_t b;
    fmt_init(&b);
    if (b.err) return fmt_to_str(&b);
    b.cap = 5;
    b.limit = limit;
    fmt_printf(&b, "%d", 12345);
    return fmt_to_str(&b);
}
#endif

/* ===== Static globals ===== */

static int g_precision = FMT_DEFAULT_PRECISION;
static int g_row_width = FMT_DEFAULT_ROW_WIDTH;

/* ===== Public API ===== */

void ray_fmt_set_precision(int digits) {
    if (digits >= 0 && digits <= 20)
        g_precision = digits;
}

void ray_fmt_set_width(int cols) {
    if (cols > 0)
        g_row_width = cols;
}

/* Single type-name function. Negative type (atom) → lowercase,
 * positive type (vector/collection) → uppercase. */
const char* ray_type_name(int8_t type) {
    /* A parted column wraps a vector type (a column of a table read with
     * .db.parted.get); its partition key is a virtual MAPCOMMON column.  The
     * names rotate through four buffers so that one message can hold several: a
     * message names at most two types, and the buffer is read before the next
     * ray_type_name of the same thread comes four calls later.  A caller that keeps
     * the pointer past its own printf has to copy it. */
    if (type >= RAY_PARTED_BASE && type < RAY_MAPCOMMON) {
        static _Thread_local char ring[4][24];
        static _Thread_local unsigned next;
        char* b = ring[next++ & 3];
        snprintf(b, sizeof ring[0], "PARTED_%s", ray_type_name((int8_t)RAY_PARTED_BASETYPE(type)));
        return b;
    }
    if (type == RAY_MAPCOMMON) return "MAPCOMMON";
    switch (type < 0 ? -type : type) {
    case RAY_BOOL:      return type < 0 ? "b8"        : "B8";
    case RAY_U8:        return type < 0 ? "u8"        : "U8";
    case RAY_I16:       return type < 0 ? "i16"       : "I16";
    case RAY_I32:       return type < 0 ? "i32"       : "I32";
    case RAY_I64:       return type < 0 ? "i64"       : "I64";
    case RAY_F32:       return type < 0 ? "f32"       : "F32";
    case RAY_F64:       return type < 0 ? "f64"       : "F64";
    case RAY_DATE:      return type < 0 ? "date"      : "DATE";
    case RAY_TIME:      return type < 0 ? "time"      : "TIME";
    case RAY_TIMESPAN:  return type < 0 ? "timespan" : "TIMESPAN";
    case RAY_TIMESTAMP: return type < 0 ? "timestamp" : "TIMESTAMP";
    case RAY_SYM:       return type < 0 ? "sym"       : "SYM";
    case RAY_STR:       return type < 0 ? "str"       : "STR";
    case RAY_GUID:      return type < 0 ? "guid"      : "GUID";
    case RAY_TABLE:     return "TABLE";
    case RAY_DICT:      return "DICT";
    case RAY_LIST:      return "LIST";
    case RAY_INDEX:     return "INDEX";
    case RAY_LAMBDA:    return "LAMBDA";
    case RAY_UNARY:     return "UNARY";
    case RAY_BINARY:    return "BINARY";
    case RAY_VARY:      return "VARY";
    default:            return "?";
    }
}

/* ===== Atom formatters ===== */

static void fmt_bool(fmt_buf_t* b, uint8_t val) {
    fmt_puts(b, val ? "true" : "false");
}

static void fmt_u8(fmt_buf_t* b, uint8_t val) {
    fmt_printf(b, "0x%02x", val);
}


static void fmt_i16(fmt_buf_t* b, int16_t val, int mode) {
    fmt_printf(b, "%d", (int)val);
    if (mode == RAY_FMT_ROUNDTRIP) fmt_putc(b, 'h');
}

static void fmt_i32(fmt_buf_t* b, int32_t val, int mode) {
    fmt_printf(b, "%d", (int)val);
    if (mode == RAY_FMT_ROUNDTRIP) fmt_putc(b, 'i');
}

static void fmt_i64(fmt_buf_t* b, int64_t val) {
    fmt_printf(b, "%" PRId64, val);
}

static bool same_f64(double a, double b) {
    uint64_t ua, ub;
    memcpy(&ua, &a, sizeof ua);
    memcpy(&ub, &b, sizeof ub);
    return ua == ub;
}

static bool same_f32(float a, float b) {
    uint32_t ua, ub;
    memcpy(&ua, &a, sizeof ua);
    memcpy(&ub, &b, sizeof ub);
    return ua == ub;
}

static void fmt_f64(fmt_buf_t* b, double val, int mode) {
    if (mode == RAY_FMT_ROUNDTRIP) {
        char tmp[32];
        int n = 0;
        if (isfinite(val)) {
            for (int digits = 1; digits <= 17; digits++) {
                n = ray_snprintf_c(tmp, sizeof(tmp), "%.*g", digits, val);
                if (n <= 0 || n >= (int)sizeof(tmp)) break;
                double parsed = 0.0;
                if (ray_parse_f64(tmp, (size_t)n, &parsed) == (size_t)n &&
                    same_f64(parsed, val)) break;
            }
        } else {
            b->err = true;
            b->err_msg = "cannot represent non-finite f64";
            return;
        }
        if (n <= 0 || n >= (int)sizeof(tmp)) { b->err = true; b->err_msg = "cannot format f64"; return; }
        fmt_putn(b, tmp, n);
        if (isfinite(val) && !strchr(tmp, '.') && !strchr(tmp, 'e') && !strchr(tmp, 'E')) fmt_puts(b, ".0");
        return;
    }
    val = clear_neg_zero(val);
    if (val == 0.0) {
        /* Zero: format as "0.0" (after trailing-zero strip) */
        char tmp[16];
        int n = ray_snprintf_c(tmp, sizeof(tmp), "%.*f", g_precision, 0.0);
        char* dot = strchr(tmp, '.');
        if (dot) { char* end = tmp + n - 1; while (end > dot + 1 && *end == '0') end--; n = (int)(end - tmp + 1); }
        fmt_putn(b, tmp, (int32_t)n);
        return;
    }
    double absval = val < 0 ? -val : val;
    double order = log10(absval);

    /* Format with requested precision */
    char tmp[64];
    int n;
    if (val != 0.0 && (order > 6 || order < -1))
        n = ray_snprintf_c(tmp, sizeof(tmp), "%.*e", g_precision, val);
    else
        n = ray_snprintf_c(tmp, sizeof(tmp), "%.*f", g_precision, val);

    if (n <= 0 || n >= (int)sizeof(tmp)) {
        fmt_puts(b, "?");
        return;
    }

    /* Strip trailing zeros after decimal point, keeping at least one
     * digit after '.'.  Do NOT touch exponential notation. */
    char* dot = strchr(tmp, '.');
    char* e   = strchr(tmp, 'e');
    if (dot && !e) {
        char* end = tmp + n - 1;
        while (end > dot + 1 && *end == '0')
            end--;
        n = (int)(end - tmp + 1);
    }

    fmt_putn(b, tmp, (int32_t)n);
}

static void fmt_f32(fmt_buf_t* b, float val, int mode) {
    if (mode == RAY_FMT_ROUNDTRIP) {
        char tmp[32];
        int n = 0;
        if (isfinite(val)) {
            for (int digits = 1; digits <= 9; digits++) {
                n = ray_snprintf_c(tmp, sizeof(tmp), "%.*g", digits, (double)val);
                if (n <= 0 || n >= (int)sizeof(tmp)) break;
                double parsed = 0.0;
                if (ray_parse_f64(tmp, (size_t)n, &parsed) == (size_t)n &&
                    same_f32((float)parsed, val)) break;
            }
        } else {
            b->err = true;
            b->err_msg = "cannot represent non-finite f32";
            return;
        }
        if (n <= 0 || n >= (int)sizeof(tmp)) { b->err = true; b->err_msg = "cannot format f32"; return; }
        fmt_putn(b, tmp, n);
        fmt_putc(b, 'e');
        return;
    }
    fmt_f64(b, (double)val, mode);
    fmt_putc(b, 'e');
}

static void fmt_guid(fmt_buf_t* b, const uint8_t* bytes) {
    static const char hex[] = "0123456789abcdef";
    /* Format: xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx */
    static const int groups[] = {4, 2, 2, 2, 6};
    int pos = 0;
    for (int g = 0; g < 5; g++) {
        if (g > 0) fmt_putc(b, '-');
        for (int j = 0; j < groups[g]; j++) {
            fmt_putc(b, hex[bytes[pos] >> 4]);
            fmt_putc(b, hex[bytes[pos] & 0x0F]);
            pos++;
        }
    }
}

/* Render a resolved sym string atom (borrowed — sym/domain atoms are
 * owned by their table/domain; never released here). */
static void fmt_sym_atom(fmt_buf_t* b, ray_t* s) {
    if (s && !RAY_IS_ERR(s) && ray_str_len(s) > 0) {
        /* a NUL byte (a name from before table/sym.h refused them) as its
         * escape: raw, it would end the text where the reader stops */
        const char* p = ray_str_ptr(s);
        size_t n = ray_str_len(s);
        const char* z;
        while ((z = (const char*)memchr(p, 0, n)) != NULL) {
            fmt_putn(b, p, (int64_t)(z - p));
            fmt_puts(b, "\\000");
            n -= (size_t)(z - p) + 1;
            p = z + 1;
        }
        fmt_putn(b, p, (int64_t)n);
    } else {
        /* sym 0 (the canonical empty/null symbol) and any unresolvable id
         * render as the bare quote literal `'`; there is no separate `0Ns`. */
        fmt_putc(b, '\'');
    }
}

/* Global-table resolution: SYM-atom i64s and name-ids only.  Vector
 * CELLS resolve through the column's domain via ray_sym_vec_cell. */
static void fmt_sym(fmt_buf_t* b, int64_t sym_id) {
    fmt_sym_atom(b, ray_sym_str(sym_id));
}

static void fmt_str_quoted(fmt_buf_t* b, const char* s, size_t len, bool escape);

/* A bare symbol name is an environment lookup when evaluated.  Round-trip
 * output therefore uses the explicit string-to-SYM constructor, which also
 * admits names that are not valid identifiers.  The empty symbol keeps its
 * canonical quote literal. */
static void fmt_sym_roundtrip(fmt_buf_t* b, int64_t sym_id) {
    ray_t* s = ray_sym_str(sym_id);
    if (!s || RAY_IS_ERR(s) || ray_str_len(s) == 0) {
        fmt_putc(b, '\'');
        return;
    }
    fmt_puts(b, "(as 'SYM ");
    fmt_str_quoted(b, ray_str_ptr(s), ray_str_len(s), true);
    fmt_putc(b, ')');
}

/* ===== Date/time/timestamp helpers ===== */

#include "lang/cal.h"

static void time_to_hms(int32_t ms, int* h, int* min, int* s, int* ms_out) {
    int32_t mask = -(int32_t)((uint32_t)ms >> 31);  /* 0 or -1, without the impl-defined signed shift */
    int32_t val  = (mask ^ ms) - mask;  /* absolute value */

    int32_t secs = val / 1000;
    *ms_out = (int)(val % 1000);
    *h      = (int)(secs / 3600);
    int32_t rem = secs % 3600;
    *min    = (int)(rem / 60);
    *s      = (int)(rem % 60);
}

#define NSECS_IN_DAY ((int64_t)24 * 60 * 60 * 1000000000LL)

static void ts_to_parts(int64_t ns, int* y, int* mo, int* d,
                         int* h, int* mi, int* s, int* nanos) {
    int64_t days = ns / NSECS_IN_DAY;
    int64_t span = ns % NSECS_IN_DAY;

    if (span < 0) {
        days -= 1;
        span += NSECS_IN_DAY;
    }

    date_to_ymd((int32_t)days, y, mo, d);

    /* timespan_from_nanos */
    int64_t secs = span / 1000000000LL;
    *nanos = (int)(span % 1000000000LL);
    *h  = (int)(secs / 3600);
    int64_t rem = secs % 3600;
    *mi = (int)(rem / 60);
    *s  = (int)(rem % 60);
}

static void fmt_date(fmt_buf_t* b, int32_t val) {
    int y, m, d;
    date_to_ymd(val, &y, &m, &d);
    fmt_printf(b, "%04d.%02d.%02d", y, m, d);
}

static void fmt_time(fmt_buf_t* b, int32_t val) {
    int h, m, s, ms;
    time_to_hms(val, &h, &m, &s, &ms);
    if (val < 0) fmt_putc(b, '-');
    fmt_printf(b, "%02d:%02d:%02d.%03d", h, m, s, ms);
}

static void fmt_timespan(fmt_buf_t* b, int64_t ns) {
    char text[64];
    int n = ray_format_timespan(text, sizeof(text), ns);
    if (n > 0 && n < (int)sizeof(text)) fmt_putn(b, text, n);
}

static void fmt_timestamp(fmt_buf_t* b, int64_t val) {
    int y, mo, d, h, mi, s, ns;
    ts_to_parts(val, &y, &mo, &d, &h, &mi, &s, &ns);
    fmt_printf(b, "%04d.%02d.%02dD%02d:%02d:%02d.%09d", y, mo, d, h, mi, s, ns);
}

static void fmt_str_quoted(fmt_buf_t* b, const char* p, size_t n, bool escape) {
    fmt_putc(b, '"');
    if (!escape) {
        fmt_putn(b, p, (int64_t)n);
    } else {
        for (size_t i = 0; i < n; i++) {
            unsigned char c = (unsigned char)p[i];
            if (c == '"' || c == '\\') { fmt_putc(b, '\\'); fmt_putc(b, (char)c); }
            else if (c == '\n') fmt_puts(b, "\\n");
            else if (c == '\r') fmt_puts(b, "\\r");
            else if (c == '\t') fmt_puts(b, "\\t");
            else if (c < 0x20 || c == 0x7f) fmt_printf(b, "\\%03o", c);
            else fmt_putc(b, (char)c);
        }
    }
    fmt_putc(b, '"');
}

static bool fmt_escape_strings(int mode) {
    return mode == RAY_FMT_COMPACT || mode == RAY_FMT_ROUNDTRIP;
}

static void fmt_str_atom(fmt_buf_t* b, ray_t* obj, int mode) {
    fmt_str_quoted(b, ray_str_ptr(obj), ray_str_len(obj), fmt_escape_strings(mode));
}

/* ===== Forward declarations ===== */

static void fmt_obj(fmt_buf_t* b, ray_t* obj, int mode);

/* ===== Null literal display (type → "0Nx" string) ===== */

const char* ray_fmt_null_literal(int8_t type) {
    switch (type) {
    case RAY_BOOL:      return "0Nb";
    case RAY_U8:        return "0Nu";
    case RAY_I16:       return "0Nh";
    case RAY_I32:       return "0Ni";
    case RAY_I64:       return "0Nl";
    case RAY_F64:       return "0Nf";
    case RAY_F32:       return "0Ne";
    case RAY_DATE:      return "0Nd";
    case RAY_TIME:      return "0Nt";
    case RAY_TIMESPAN: return "0Nn";
    case RAY_TIMESTAMP: return "0Np";
    /* SYM's null is the empty symbol, written ' (as fmt_sym_atom renders
     * it); `null` would read back as the symbol `null`.  STR's null is "",
     * which its callers write on the ordinary string path. */
    case RAY_SYM:       return "'";
    case RAY_GUID:      return "0Ng";
    default:            return "null";
    }
}

/* The text `format` puts at a `%` for `a`: a null as its literal (0Nl,
 * 0Nd, ...), I64 in decimal, F64 as %g, BOOL as true/false, STR as its
 * characters, SYM as its name (the empty symbol as '), anything else as
 * ray_fmt compact text.  fmt_interpolate and pivot's column names
 * (pivot_col_names) both read it, so a pivot column is named what
 * (format "%" v) gives.  The text is *txt, *len bytes: in `buf` (cap >= 64)
 * or borrowed from `a`, and NULL is returned; or inside the returned owned
 * STR, which the caller releases; or an error is returned. */
static inline __attribute__((always_inline))
ray_t* fmt_pct(ray_t* a, char* buf, size_t cap, const char** txt, size_t* len,
               ray_dup_t* t, uint64_t base) {
    int n = 0;
    *txt = buf;
    if (!a || RAY_IS_ERR(a)) {
        n = snprintf(buf, cap, "error");
    } else if (a->type != -RAY_STR && a->type != -RAY_SYM && RAY_ATOM_IS_NULL(a)) {
        n = snprintf(buf, cap, "%s", ray_fmt_null_literal(-a->type));
    } else if (a->type == -RAY_I64) {
        n = snprintf(buf, cap, "%" PRId64, a->i64);
    } else if (a->type == -RAY_F64) {
        n = ray_snprintf_c(buf, cap, "%g", clear_neg_zero(a->f64));
    } else if (a->type == -RAY_BOOL) {
        n = snprintf(buf, cap, "%s", a->b8 ? "true" : "false");
    } else if (a->type == -RAY_STR) {
        *txt = ray_str_ptr(a);
        *len = ray_str_len(a);
        return NULL;
    } else if (a->type == -RAY_SYM) {
        ray_t* ss = ray_sym_str(a->i64);
        if (!ss) {
            n = snprintf(buf, cap, "'?");
        } else if (ray_str_len(ss) == 0) {      /* sym 0: the empty symbol */
            ray_release(ss);
            n = snprintf(buf, cap, "'");
        } else {
            *txt = ray_str_ptr(ss);
            *len = ray_str_len(ss);
            return ss;
        }
    } else {
        ray_t* s = t ? ray_fmt_dup(a, RAY_FMT_COMPACT, t, base) : ray_fmt(a, RAY_FMT_COMPACT);
        if (s && !RAY_IS_ERR(s)) {
            *txt = ray_str_ptr(s);
            *len = ray_str_len(s);
            return s;
        }
        if (s) return s;
        n = snprintf(buf, cap, "<type:%d>", a->type);
    }
    *len = n > 0 ? (size_t)n : 0;
    return NULL;
}

ray_t* ray_fmt_pct(ray_t* a, char* buf, size_t cap, const char** txt, size_t* len) {
    return fmt_pct(a, buf, cap, txt, len, NULL, 0);
}

/* ray_fmt_pct for one argument of a call that tracks repeats with t (the
 * caller has entered a and written `base` bytes, #1648). */
ray_t* ray_fmt_pct_dup(ray_t* a, char* buf, size_t cap, const char** txt, size_t* len,
                       ray_dup_t* t, uint64_t base) {
    return fmt_pct(a, buf, cap, txt, len, t, base);
}

/* ===== Vector element formatter ===== */

static void fmt_raw_elem(fmt_buf_t* b, ray_t* vec, int64_t idx, int mode) {
    /* Check for null.  STR is the exception — a string element has no
     * distinct null (empty and null are the same value), so it renders
     * as "" via the RAY_STR case below rather than a 0Nc literal. */
    if (vec->type != RAY_STR && ray_vec_is_null(vec, idx)) {
        fmt_puts(b, ray_fmt_null_literal(vec->type));
        return;
    }

    switch (vec->type) {
    case RAY_BOOL:      fmt_bool(b, ((bool*)ray_data(vec))[idx]); break;
    case RAY_U8:        fmt_u8(b, ((uint8_t*)ray_data(vec))[idx]); break;

    case RAY_I16:       fmt_i16(b, ((int16_t*)ray_data(vec))[idx], mode); break;
    case RAY_I32:       fmt_i32(b, ((int32_t*)ray_data(vec))[idx], mode); break;
    case RAY_I64:       fmt_i64(b, ((int64_t*)ray_data(vec))[idx]); break;
    case RAY_F32:       fmt_f32(b, ((float*)ray_data(vec))[idx], mode); break;
    case RAY_F64:       fmt_f64(b, ((double*)ray_data(vec))[idx], mode); break;
    case RAY_DATE:      fmt_date(b, ((int32_t*)ray_data(vec))[idx]); break;
    case RAY_TIME:      fmt_time(b, ((int32_t*)ray_data(vec))[idx]); break;
    case RAY_TIMESPAN: fmt_timespan(b, ((int64_t*)ray_data(vec))[idx]); break;
    case RAY_TIMESTAMP: fmt_timestamp(b, ((int64_t*)ray_data(vec))[idx]); break;
    case RAY_SYM:
        /* cell-data: resolve through the column's domain */
        fmt_sym_atom(b, ray_sym_vec_cell(vec, idx));
        break;
    case RAY_STR: {
        size_t slen = 0;
        const char* p = ray_str_vec_get(vec, idx, &slen);
        fmt_str_quoted(b, p ? p : "", p ? slen : 0, fmt_escape_strings(mode));
        break;
    }
    case RAY_GUID:
        if (mode == RAY_FMT_ROUNDTRIP) fmt_puts(b, "(as 'GUID \"");
        fmt_guid(b, ((uint8_t*)ray_data(vec)) + idx * 16);
        if (mode == RAY_FMT_ROUNDTRIP) fmt_puts(b, "\")");
        break;
    case RAY_LIST: {
        ray_t* child = ((ray_t**)ray_data(vec))[idx];
        if (child) {
            ray_t* s = ray_fmt(child, 1);
            if (s && !RAY_IS_ERR(s)) {
                fmt_putn(b, ray_str_ptr(s), (int64_t)ray_str_len(s));
                ray_release(s);
            } else {
                fmt_puts(b, "?");
            }
        } else {
            fmt_puts(b, "null");
        }
        break;
    }
    default:
        fmt_puts(b, "?");
        break;
    }
}

/* ===== Vector formatter ===== */

static void fmt_vector(fmt_buf_t* b, ray_t* vec, int limit, int mode) {
    int64_t len = ray_len(vec);
    if (mode == RAY_FMT_ROUNDTRIP && vec->type == RAY_SYM) {
        fmt_puts(b, "(as 'SYM (list");
        for (int64_t i = 0; i < len; i++) {
            ray_t* s = ray_sym_vec_cell(vec, i);
            fmt_putc(b, ' ');
            fmt_str_quoted(b, s ? ray_str_ptr(s) : "",
                           s ? ray_str_len(s) : 0, true);
        }
        fmt_puts(b, "))");
        return;
    }
    if (mode == RAY_FMT_ROUNDTRIP && vec->type == RAY_GUID) {
        fmt_puts(b, "(as 'GUID (list");
        for (int64_t i = 0; i < len; i++) {
            fmt_putc(b, ' ');
            fmt_raw_elem(b, vec, i, mode);
        }
        fmt_puts(b, "))");
        return;
    }
    if (mode == RAY_FMT_ROUNDTRIP && len == 0) {
        fmt_puts(b, "(as '");
        fmt_puts(b, ray_type_name(vec->type));
        fmt_puts(b, " [])");
        return;
    }
    if (len == 0) { fmt_puts(b, "[]"); return; }

    /* The display keeps an I16 or I32 vector's suffix, as for F32: [1h 2h]
     * is not the I64 [1 2].  The compact form stays bare. */
    if ((mode == RAY_FMT_REPL || mode == RAY_FMT_SHOW) &&
        (vec->type == RAY_I16 || vec->type == RAY_I32))
        mode = RAY_FMT_ROUNDTRIP;

    fmt_puts(b, "[");
    int32_t start_len = b->len;

    for (int64_t i = 0; i < len; i++) {
        if (i > 0) fmt_putc(b, ' ');

        int32_t before = b->len;
        fmt_raw_elem(b, vec, i, mode);

        /* Width limiting: check if we exceeded the limit */
        if (limit > 0 && (b->len - start_len) > limit) {
            /* Rewind to before this element and truncate */
            b->len = before;
            fmt_puts(b, "..]");
            return;
        }
    }

    fmt_puts(b, "]");
}

/* ===== List formatter ===== */

static void fmt_list(fmt_buf_t* b, ray_t* list, int mode) {
    int64_t len = ray_len(list);
    if (len == 0) { fmt_puts(b, "()"); return; }

    /* The binding of an indexed `times`, (RAY_TIMES_BIND name count) as the
     * parser builds it from [name count]: print it as it was written, so a
     * quoted loop reads back and round-trips. */
    {
        int64_t bname = -1;
        ray_t* bcount = NULL;
        if (ray_times_binding(list, &bname, &bcount)) {
            fmt_putc(b, '[');
            fmt_obj(b, ((ray_t**)ray_data(list))[1], mode);   /* not-a-table */
            fmt_putc(b, ' ');
            fmt_obj(b, bcount, mode);
            fmt_putc(b, ']');
            return;
        }
    }

    /* Historical display equivalence: a homogeneous-atom list renders as a
     * vector [..] in the round-trippable / cell modes (0 and 2), which the
     * test suite and value-equality (fmt_eq, mode 0) rely on.  REPL display
     * (mode 1) instead always uses parens, so a generic list is visually
     * distinct from a real typed vector. */
    if (mode != RAY_FMT_REPL && mode != RAY_FMT_ROUNDTRIP) {
        ray_t** items = (ray_t**)ray_data(list);
        if (items && items[0] && !RAY_IS_ERR(items[0]) && ray_is_atom(items[0])) {
            int8_t first_type = items[0]->type;
            int homogeneous = 1;
            for (int64_t i = 1; i < len; i++) {
                if (!items[i] || RAY_IS_ERR(items[i]) || items[i]->type != first_type) {
                    homogeneous = 0; break;
                }
            }
            if (homogeneous) {
                fmt_puts(b, "[");
                for (int64_t i = 0; i < len; i++) {
                    if (i > 0) fmt_putc(b, ' ');
                    fmt_obj(b, items[i], mode);
                }
                fmt_puts(b, "]");
                return;
            }
        }
    }

    /* mode 0 = compact/round-trippable: the "(list ...)" prefix is required.
     * mode 1 = REPL display: "(...)" matching rayforce 1 output */
    if (mode == RAY_FMT_COMPACT || mode == RAY_FMT_ROUNDTRIP)
        fmt_puts(b, "(list ");
    else
        fmt_puts(b, "(");

    int64_t max_elems = (mode == RAY_FMT_REPL) ? FMT_LIST_MAX_HEIGHT : len;
    int64_t show = len < max_elems ? len : max_elems;

    for (int64_t i = 0; i < show; i++) {
        if (i > 0) fmt_putc(b, ' ');
        ray_t* elem = ray_list_get(list, i);
        fmt_obj(b, elem, mode);
    }

    if (len > show) fmt_puts(b, " ..");
    fmt_puts(b, ")");
}

/* ===== Dict formatter ===== */

/* Render dict key i into b (mode-aware).  Synthesizes an atom view from the
 * keys vector; when the source slot is flagged null in the keys' bitmap, sets
 * the synthesized atom's aux bit 0 so fmt_obj renders the proper null literal.
 * Without this, nullable GUID/STR/sym keys render as their underlying bytes
 * (e.g. the 16-zero-byte GUID), losing null semantics. */
static void fmt_dict_key(fmt_buf_t* b, ray_t* keys, int64_t i, int mode) {
    bool k_is_null = (keys->type != RAY_LIST) && ray_vec_is_null(keys, i);
    ray_t k_atom_storage;
    ray_t* k_atom = NULL;
    memset(&k_atom_storage, 0, sizeof(k_atom_storage));
    bool k_owned = false;   /* true if k_atom is a fresh allocation */
    if (keys->type == RAY_SYM) {
        /* cell-data: resolve through the keys vector's domain, then
         * re-intern so the synthesized atom stays runtime-domain
         * (exact no-op while the domain is the runtime singleton).  The
         * text is a name the domain holds, so it enters as stored. */
        ray_t* ks = ray_sym_vec_cell(keys, i);
        k_atom_storage.type = -RAY_SYM;
        k_atom_storage.i64  = ks ? ray_sym_intern_stored(ray_str_ptr(ks), ray_str_len(ks)) : -1;
        k_atom = &k_atom_storage;
    } else if (keys->type == RAY_STR) {
        size_t slen = 0;
        const char* sp = ray_str_vec_get(keys, i, &slen);
        k_atom = ray_str(sp ? sp : "", sp ? slen : 0);
        k_owned = true;
    } else if (keys->type == RAY_I64 || keys->type == RAY_TIMESPAN || keys->type == RAY_TIMESTAMP) {
        k_atom_storage.type = (int8_t)-keys->type;
        k_atom_storage.i64  = ((int64_t*)ray_data(keys))[i];
        k_atom = &k_atom_storage;
    } else if (keys->type == RAY_I32 || keys->type == RAY_DATE || keys->type == RAY_TIME) {
        k_atom_storage.type = (int8_t)-keys->type;
        k_atom_storage.i32  = ((int32_t*)ray_data(keys))[i];
        k_atom = &k_atom_storage;
    } else if (keys->type == RAY_I16) {
        k_atom_storage.type = -RAY_I16;
        k_atom_storage.i16  = ((int16_t*)ray_data(keys))[i];
        k_atom = &k_atom_storage;
    } else if (keys->type == RAY_BOOL || keys->type == RAY_U8) {
        k_atom_storage.type = (int8_t)-keys->type;
        k_atom_storage.u8   = ((uint8_t*)ray_data(keys))[i];
        k_atom = &k_atom_storage;
    } else if (keys->type == RAY_F64) {
        k_atom_storage.type = -RAY_F64;
        k_atom_storage.f64  = ((double*)ray_data(keys))[i];
        k_atom = &k_atom_storage;
    } else if (keys->type == RAY_F32) {
        k_atom_storage.type = -RAY_F32;
        k_atom_storage.f64  = (double)((float*)ray_data(keys))[i];
        k_atom = &k_atom_storage;
    } else if (keys->type == RAY_GUID) {
        /* GUID atoms keep their 16-byte payload in a heap-allocated
         * child block; the stack-local view trick from the other
         * branches doesn't carry the bytes (fmt_obj would deref a
         * bogus inline data[] pointer).  Build a real atom. */
        k_atom = ray_guid(((const uint8_t*)ray_data(keys)) + i * 16);
        k_owned = (k_atom && !RAY_IS_ERR(k_atom));
    } else if (keys->type == RAY_LIST) {
        /* Borrowed — do NOT release. */
        k_atom = ((ray_t**)ray_data(keys))[i];
    }
    if (k_is_null && k_atom) k_atom->aux[0] |= 1;
    if (k_atom) fmt_obj(b, k_atom, mode);
    if (k_owned && k_atom) ray_release(k_atom);
}

/* Render dict value i into b (mode-aware): borrow from vals (LIST) or
 * synthesize a typed atom directly from index i. */
static void fmt_dict_val(fmt_buf_t* b, ray_t* vals, int64_t i, int mode) {
    if (vals && vals->type == RAY_LIST) {
        ray_t* v = ray_list_get(vals, i);
        fmt_obj(b, v, mode);
    } else if (vals && i < vals->len) {
        bool v_is_null = ray_vec_is_null(vals, i);
        ray_t v_storage; memset(&v_storage, 0, sizeof(v_storage));
        ray_t* v_atom = NULL;
        bool   v_owned = false;
        switch (vals->type) {
            case RAY_BOOL:
            case RAY_U8:        v_storage.type = (int8_t)-vals->type;
                                v_storage.u8   = ((uint8_t*)ray_data(vals))[i];
                                v_atom = &v_storage; break;
            case RAY_I16:       v_storage.type = -RAY_I16;
                                v_storage.i16  = ((int16_t*)ray_data(vals))[i];
                                v_atom = &v_storage; break;
            case RAY_I32:
            case RAY_DATE:
            case RAY_TIME:      v_storage.type = (int8_t)-vals->type;
                                v_storage.i32  = ((int32_t*)ray_data(vals))[i];
                                v_atom = &v_storage; break;
            case RAY_I64:
            case RAY_TIMESPAN: case RAY_TIMESTAMP: v_storage.type = (int8_t)-vals->type;
                                v_storage.i64  = ((int64_t*)ray_data(vals))[i];
                                v_atom = &v_storage; break;
            case RAY_F32:       v_storage.type = -RAY_F32;
                                v_storage.f64  = (double)((float*)ray_data(vals))[i];
                                v_atom = &v_storage; break;
            case RAY_F64:       v_storage.type = -RAY_F64;
                                v_storage.f64  = ((double*)ray_data(vals))[i];
                                v_atom = &v_storage; break;
            case RAY_SYM: {     /* cell-data: domain-resolve + re-intern (see keys) */
                                ray_t* vs = ray_sym_vec_cell(vals, i);
                                v_storage.type = -RAY_SYM;
                                v_storage.i64  = vs ? ray_sym_intern_stored(ray_str_ptr(vs), ray_str_len(vs)) : -1;
                                v_atom = &v_storage; break;
            }
            case RAY_STR: {
                size_t vl = 0;
                const char* vp = ray_str_vec_get(vals, i, &vl);
                v_atom = ray_str(vp ? vp : "", vp ? vl : 0);
                v_owned = true;
                break;
            }
            case RAY_GUID:
                v_atom = ray_guid(((const uint8_t*)ray_data(vals)) + i * 16);
                v_owned = (v_atom && !RAY_IS_ERR(v_atom));
                break;
            default: break;
        }
        if (v_is_null && v_atom) v_atom->aux[0] |= 1;
        if (v_atom) fmt_obj(b, v_atom, mode);
        if (v_owned && v_atom) ray_release(v_atom);
    }
}

static void fmt_dict(fmt_buf_t* b, ray_t* dict, int mode) {
    ray_t* keys = ray_dict_keys(dict);
    ray_t* vals = ray_dict_vals(dict);
    int64_t npairs = keys ? keys->len : 0;
    if (mode == RAY_FMT_ROUNDTRIP) {
        fmt_puts(b, "(dict ");
        fmt_obj(b, keys, mode);
        fmt_putc(b, ' ');
        fmt_obj(b, vals, mode);
        fmt_putc(b, ')');
        return;
    }
    if (npairs == 0) { fmt_puts(b, "{}"); return; }

    int64_t max_pairs = (mode == RAY_FMT_REPL) ? FMT_LIST_MAX_HEIGHT : npairs;
    int64_t show = npairs < max_pairs ? npairs : max_pairs;

    fmt_puts(b, "{");
    for (int64_t i = 0; i < show; i++) {
        if (i > 0) fmt_putc(b, ' ');
        fmt_dict_key(b, keys, i, mode);
        fmt_putc(b, ':');
        fmt_dict_val(b, vals, i, mode);
    }
    if (npairs > show) fmt_puts(b, " ..");
    fmt_puts(b, "}");
}

/* ===== Box-drawing glyphs (UTF-8) ===== */

#define G_TL "\xe2\x94\x8c"    /* ┌ */
#define G_TR "\xe2\x94\x90"    /* ┐ */
#define G_BL "\xe2\x94\x94"    /* └ */
#define G_BR "\xe2\x94\x98"    /* ┘ */
#define G_H  "\xe2\x94\x80"    /* ─ */
#define G_V  "\xe2\x94\x82"    /* │ */
#define G_TT "\xe2\x94\xac"    /* ┬ */
#define G_BT "\xe2\x94\xb4"    /* ┴ */
#define G_LT "\xe2\x94\x9c"    /* ├ */
#define G_RT "\xe2\x94\xa4"    /* ┤ */
#define G_X  "\xe2\x94\xbc"    /* ┼ */
#define G_HDOTS "\xe2\x80\xa6" /* … */
#define G_VDOTS "\xe2\x94\x86" /* ┆ */

/* ===== Table formatter helpers ===== */

/* Terminal display width of a UTF-8 string.  Byte length overstates the
 * width of any multi-byte cell (a 3-byte CJK char renders as 2 columns,
 * not 3), which skewed every pad computed from it and tore the table
 * borders.  Coarse East-Asian-Width classification: wide/fullwidth CJK,
 * Hangul, fullwidth forms and emoji count 2; zero-width marks count 0;
 * everything else, malformed bytes included, counts 1 — so a bad
 * sequence can never desync more than its own cell. */
static int32_t fmt_utf8_width(const char* s, int32_t slen) {
    int32_t w = 0;
    for (int32_t i = 0; i < slen;) {
        uint8_t c = (uint8_t)s[i];
        if (c < 0x80) { w += 1; i += 1; continue; }
        uint32_t cp;
        int32_t  cont;
        if      ((c & 0xE0) == 0xC0) { cp = c & 0x1Fu; cont = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0Fu; cont = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07u; cont = 3; }
        else                         { w += 1; i += 1; continue; }
        if (i + cont >= slen) { w += 1; i += 1; continue; }
        bool ok = true;
        for (int32_t k = 1; k <= cont; k++) {
            uint8_t cc = (uint8_t)s[i + k];
            if ((cc & 0xC0) != 0x80) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3Fu);
        }
        if (!ok) { w += 1; i += 1; continue; }
        i += cont + 1;
        if ((cp >= 0x0300 && cp <= 0x036F) ||       /* Latin combining marks */
            (cp >= 0x0483 && cp <= 0x0489) ||       /* Cyrillic combining */
            (cp >= 0x0591 && cp <= 0x05BD) ||       /* Hebrew points (niqqud) */
            cp == 0x05BF || cp == 0x05C1 || cp == 0x05C2 ||
            cp == 0x05C4 || cp == 0x05C5 || cp == 0x05C7 ||
            (cp >= 0x0610 && cp <= 0x061A) ||       /* Arabic marks */
            (cp >= 0x064B && cp <= 0x065F) ||       /* Arabic harakat */
            cp == 0x0670 ||
            (cp >= 0x06D6 && cp <= 0x06DC) ||
            (cp >= 0x0E31 && cp <= 0x0E3A) ||       /* Thai vowels above/below */
            (cp >= 0x0E47 && cp <= 0x0E4E) ||
            (cp >= 0x200B && cp <= 0x200F) ||       /* zero-width spaces */
            (cp >= 0x202A && cp <= 0x202E) ||       /* bidi embedding/override */
            (cp >= 0x2060 && cp <= 0x2064) ||       /* word joiner, invisibles */
            (cp >= 0x2066 && cp <= 0x2069) ||       /* bidi isolates */
            (cp >= 0xFE00 && cp <= 0xFE0F) ||       /* variation selectors */
            (cp >= 0xFE20 && cp <= 0xFE2F) ||       /* combining half marks */
            cp == 0xFEFF)                           /* BOM / zero-width nbsp */
            continue;                               /* width 0 */
        if ((cp >= 0x1100  && cp <= 0x115F)  ||     /* Hangul jamo */
            (cp >= 0x2E80  && cp <= 0xA4CF)  ||     /* CJK radicals..Yi */
            (cp >= 0xAC00  && cp <= 0xD7A3)  ||     /* Hangul syllables */
            (cp >= 0xF900  && cp <= 0xFAFF)  ||     /* CJK compat ideographs */
            (cp >= 0xFE30  && cp <= 0xFE4F)  ||     /* CJK compat forms */
            (cp >= 0xFF00  && cp <= 0xFF60)  ||     /* fullwidth forms */
            (cp >= 0xFFE0  && cp <= 0xFFE6)  ||     /* fullwidth signs */
            (cp >= 0x1F300 && cp <= 0x1FAFF) ||     /* emoji */
            (cp >= 0x20000 && cp <= 0x3FFFD))       /* CJK ext B+ */
            w += 2;
        else
            w += 1;
    }
    return w;
}

static void fmt_centered(fmt_buf_t* b, const char* s, int32_t slen, int32_t width) {
    int32_t dlen  = fmt_utf8_width(s, slen);
    int32_t left  = (width - dlen) / 2;
    int32_t right = width - dlen - left;
    for (int32_t i = 0; i < left; i++)  fmt_putc(b, ' ');
    fmt_putn(b, s, slen);
    for (int32_t i = 0; i < right; i++) fmt_putc(b, ' ');
}

/* ===== Parted table cells =====
 *
 * A parted table's columns hold no cells of their own: a parted column
 * (RAY_PARTED_BASE + type) is an array of per-partition segments, and the
 * partition-key column (RAY_MAPCOMMON) one key per partition with that
 * partition's row count.  Every table format reads their cells in place,
 * as the flat column they stand for prints them, without building it.  A
 * NULL segment — a partition without the column (ragged, see store/part.c)
 * — spans that partition's rows, from the table's partition-key counts,
 * and prints the column's typed null, as the flat column with nulls does.
 *
 * fmt_col_t walks one column: a cursor over its partitions, so reading the
 * rows in order costs one step per row (a jump back restarts it). */
typedef struct {
    ray_t*         col;     /* the table column (any kind) */
    int8_t         type;    /* element type of the flat column */
    const int64_t* cnt;     /* per-partition row counts, NULL if none */
    int64_t        ncnt;
    int64_t        s;       /* cursor: current partition */
    int64_t        start;   /* cursor: its first row */
} fmt_col_t;

enum { FMT_CELL_OUT, FMT_CELL_MISSING, FMT_CELL_AT };

static bool fmt_col_is_parted(ray_t* col) {
    return col && (RAY_IS_PARTED(col->type) || col->type == RAY_MAPCOMMON);
}

static int8_t fmt_col_type(ray_t* col) {
    if (!col) return 0;
    if (RAY_IS_PARTED(col->type)) return (int8_t)RAY_PARTED_BASETYPE(col->type);
    if (col->type == RAY_MAPCOMMON) {
        ray_t* keys = ((ray_t**)ray_data(col))[0];
        return keys ? keys->type : 0;
    }
    return col->type;
}

/* The per-partition row counts of a parted table: its partition-key
 * column's counts vector, or NULL. */
static ray_t* fmt_part_counts(ray_t* tbl) {
    int64_t ncols = ray_table_ncols(tbl);
    for (int64_t c = 0; c < ncols; c++) {
        ray_col_meta_t m;   /* metadata first: MAPCOMMON is plain, nothing decodes */
        if (!ray_table_col_meta_idx(tbl, c, &m) || m.type != RAY_MAPCOMMON) continue;
        ray_t* col = ray_table_col_idx(tbl, c);
        if (col && !RAY_IS_ERR(col) && col->type == RAY_MAPCOMMON) {
            ray_t* rc = ((ray_t**)ray_data(col))[1];   /* not-a-table */
            return rc && !RAY_IS_ERR(rc) ? rc : NULL;
        }
    }
    return NULL;
}

static void fmt_col_init(fmt_col_t* c, ray_t* col, ray_t* counts) {
    c->col = col;
    c->type = fmt_col_type(col);
    c->cnt = NULL;
    c->ncnt = 0;
    c->s = 0;
    c->start = 0;
    if (col && col->type == RAY_MAPCOMMON) counts = ((ray_t**)ray_data(col))[1];   /* not-a-table */
    if (counts && !RAY_IS_ERR(counts)) {
        c->cnt  = (const int64_t*)ray_data(counts);
        c->ncnt = counts->len;
    }
}

static int64_t fmt_col_nparts(const fmt_col_t* c) {
    if (RAY_IS_PARTED(c->col->type)) return c->col->len;
    ray_t* keys = ((ray_t**)ray_data(c->col))[0];
    if (!keys) return 0;
    return c->ncnt < keys->len ? c->ncnt : keys->len;
}

/* Rows of partition p: its segment's length, else the partition's count. */
static int64_t fmt_col_part_rows(const fmt_col_t* c, int64_t p) {
    if (RAY_IS_PARTED(c->col->type)) {
        ray_t* seg = ((ray_t**)ray_data(c->col))[p];
        if (seg && !RAY_IS_ERR(seg)) return seg->len;
    }
    return p < c->ncnt ? c->cnt[p] : 0;
}

/* Resolve row ri to the vector and index holding its cell (FMT_CELL_AT),
 * a missing segment's null (FMT_CELL_MISSING), or no such row. */
static int fmt_col_cell(fmt_col_t* c, int64_t ri, ray_t** vec, int64_t* at) {
    ray_t* col = c->col;
    if (!col || ri < 0) return FMT_CELL_OUT;
    if (!fmt_col_is_parted(col)) {
        if (ri >= ray_len(col)) return FMT_CELL_OUT;
        *vec = col; *at = ri;
        return FMT_CELL_AT;
    }
    if (ri < c->start) { c->s = 0; c->start = 0; }
    int64_t np = fmt_col_nparts(c);
    while (c->s < np) {
        int64_t n = fmt_col_part_rows(c, c->s);
        if (ri - c->start < n) break;
        c->start += n;
        c->s++;
    }
    if (c->s >= np) return FMT_CELL_OUT;
    if (col->type == RAY_MAPCOMMON) {
        *vec = ((ray_t**)ray_data(col))[0];
        *at = c->s;
        return FMT_CELL_AT;
    }
    ray_t* seg = ((ray_t**)ray_data(col))[c->s];
    if (!seg || RAY_IS_ERR(seg)) return FMT_CELL_MISSING;
    *vec = seg;
    *at = ri - c->start;
    return FMT_CELL_AT;
}

/* A missing segment's cell, as fmt_raw_elem prints a null of the type:
 * its null literal, "" for STR, null for a LIST cell; B8/U8 have no null
 * (the flat column holds 0 there, as ser writes it). */
static void fmt_missing_cell(fmt_buf_t* b, int8_t type) {
    switch (type) {
    case RAY_BOOL: fmt_bool(b, 0); return;
    case RAY_U8:   fmt_u8(b, 0); return;
    case RAY_STR:  fmt_puts(b, "\"\""); return;
    default:       fmt_puts(b, ray_fmt_null_literal(type)); return;
    }
}

/* Write row ri's cell; false when the column has no such row. */
static bool fmt_col_write(fmt_buf_t* b, fmt_col_t* c, int64_t ri, int mode) {
    ray_t* v = NULL;
    int64_t at = 0;
    switch (fmt_col_cell(c, ri, &v, &at)) {
    case FMT_CELL_AT:      fmt_raw_elem(b, v, at, mode); return true;
    case FMT_CELL_MISSING: fmt_missing_cell(b, c->type); return true;
    default:               return false;
    }
}

/* Row ri's element of a parted LIST column (a missing segment's is null). */
static ray_t* fmt_col_elem(fmt_col_t* c, int64_t ri) {
    ray_t* v = NULL;
    int64_t at = 0;
    if (fmt_col_cell(c, ri, &v, &at) != FMT_CELL_AT) return RAY_NULL_OBJ;
    return ((ray_t**)ray_data(v))[at];
}

/* A parted column of `nrows` rows in an unlimited structural mode, exactly
 * as fmt_obj writes the flat column: fmt_vector, or fmt_list for LIST. */
static void fmt_col_compact(fmt_buf_t* b, fmt_col_t* c, int64_t nrows, int mode) {
    if (mode == RAY_FMT_ROUNDTRIP && c->type == RAY_SYM) {
        fmt_puts(b, "(as 'SYM (list");
        for (int64_t ri = 0; ri < nrows && !b->err; ri++) {
            ray_t* v = NULL;
            int64_t at = 0;
            ray_t* s = fmt_col_cell(c, ri, &v, &at) == FMT_CELL_AT
                ? ray_sym_vec_cell(v, at) : NULL;
            fmt_putc(b, ' ');
            fmt_str_quoted(b, s ? ray_str_ptr(s) : "",
                           s ? ray_str_len(s) : 0, true);
        }
        fmt_puts(b, "))");
        return;
    }
    /* Match fmt_vector's round-trippable representation exactly.  GUID
     * vectors cannot use the generic [...] spelling because that loses the
     * vector type when the value is parsed again. */
    if (mode == RAY_FMT_ROUNDTRIP && c->type == RAY_GUID) {
        fmt_puts(b, "(as 'GUID (list");
        for (int64_t ri = 0; ri < nrows && !b->err; ri++) {
            fmt_putc(b, ' ');
            if (!fmt_col_write(b, c, ri, mode)) fmt_missing_cell(b, c->type);
        }
        fmt_puts(b, "))");
        return;
    }
    if (mode == RAY_FMT_ROUNDTRIP && c->type != RAY_LIST && nrows == 0) {
        fmt_puts(b, "(as '");
        fmt_puts(b, ray_type_name(c->type));
        fmt_puts(b, " [])");
        return;
    }
    if (c->type != RAY_LIST) {
        if (nrows == 0) { fmt_puts(b, "[]"); return; }
        fmt_putc(b, '[');
        for (int64_t ri = 0; ri < nrows && !b->err; ri++) {
            if (ri > 0) fmt_putc(b, ' ');
            if (!fmt_col_write(b, c, ri, mode)) fmt_missing_cell(b, c->type);
        }
        fmt_putc(b, ']');
        return;
    }
    if (nrows == 0) { fmt_puts(b, "()"); return; }
    ray_t* first = fmt_col_elem(c, 0);
    bool homogeneous = mode != RAY_FMT_ROUNDTRIP && first &&
                       !RAY_IS_ERR(first) && ray_is_atom(first);
    for (int64_t ri = 1; homogeneous && ri < nrows; ri++) {
        ray_t* e = fmt_col_elem(c, ri);
        if (!e || RAY_IS_ERR(e) || e->type != first->type) homogeneous = false;
    }
    fmt_puts(b, homogeneous ? "[" : "(list ");
    for (int64_t ri = 0; ri < nrows && !b->err; ri++) {
        if (ri > 0) fmt_putc(b, ' ');
        fmt_obj(b, fmt_col_elem(c, ri), mode);
    }
    fmt_putc(b, homogeneous ? ']' : ')');
}

/* The REPL display (mode 1) pre-formats at most FMT_TABLE_MAX_WIDTH x
 * FMT_TABLE_MAX_HEIGHT cells on the stack; mode 2 without a sink pre-formats
 * the whole table on the heap, and show streams it (fmt_table_stream). */
#define FMT_CELL_BUF_SIZE 64

typedef struct {
    char    str[FMT_CELL_BUF_SIZE];
    int32_t len;
} fmt_cell_t;

/* Table in full into a sink-backed buffer (show).  A first pass measures
 * each column's display width over every cell; the second writes the rows,
 * which the sink flushes as the buffer fills.  Memory is O(columns), unlike
 * the pre-formatted cell grid of the REPL display. */
static void fmt_stream_cell(fmt_buf_t* tmp, fmt_col_t* col, int64_t ri,
                            const char** s, int32_t* len) {
    tmp->len = 0;
    if (!fmt_col_write(tmp, col, ri, RAY_FMT_SHOW)) { *s = "NA"; *len = 2; return; }
    *s = tmp->buf;
    *len = tmp->len;   /* whole cell: tmp grows, unlike the REPL's fixed grid */
}

static void fmt_stream_rule(fmt_buf_t* b, const int32_t* w, int64_t n,
                            const char* left, const char* mid, const char* right) {
    fmt_puts(b, left);
    for (int64_t ci = 0; ci < n; ci++) {
        for (int32_t j = 0; j < w[ci]; j++) fmt_puts(b, G_H);
        fmt_puts(b, ci < n - 1 ? mid : right);
    }
}

/* Widest a streamed column is padded to, in display columns.  A longer cell
 * is written whole, unpadded, past the border of its own row: padding every
 * row to the longest cell made the output rows x longest cell (one 10 KB
 * value in 10k rows wrote 100 MB of spaces). */
#define FMT_SHOW_PAD_MAX 256

/* Column ci as a plain vector.  A column that fails to materialize sets the
 * builder's error (the thread-local message keeps the detail) and yields NULL;
 * callers stop on b->err. */
static ray_t* fmt_col_idx(fmt_buf_t* b, ray_t* tbl, int64_t ci) {
    ray_t* c = ray_table_col_idx(tbl, ci);
    if (c && RAY_IS_ERR(c)) {
        const char* code = ray_err_code(c);
        const char* msg  = ray_err_msg(c);
        snprintf(b->cause_code, sizeof b->cause_code, "%s", code ? code : "format");
        snprintf(b->cause_msg, sizeof b->cause_msg, "%s", msg ? msg : "");
        ray_error_free(c);
        b->err = true; b->err_msg = "column failed to load";
        return NULL;
    }
    return c;
}

/* The shown rows of an encoded column ci: the first `half` rows and the
 * last `height - half`, gathered by range into a vector of `height` rows,
 * so a display of a compressed table reads what it shows instead of
 * decoding every column whole.  NULL when the slot is plain or a slice, or
 * every row is shown (the caller takes the column); NULL with b->err set on
 * a failed read. */
static ray_t* fmt_enc_window(fmt_buf_t* b, ray_t* tbl, int64_t ci, int64_t nrows,
                             int64_t height, int64_t half) {
    if (height >= nrows) return NULL;
    ray_t* enc = ray_col_gather_slot(ray_table_get_col_enc_idx(tbl, ci));
    if (!enc) return NULL;
    int64_t ids[FMT_TABLE_MAX_HEIGHT];
    if (height > FMT_TABLE_MAX_HEIGHT) return NULL;
    for (int64_t r = 0; r < height; r++) ids[r] = r < half ? r : nrows - height + r;
    ray_t* out = NULL;
    // cppcheck-suppress uninitvar // the loop above fills every slot the count passed with it reads; with a zero count nothing is read
    ray_t* err = ray_col_gather_enc(enc, NULL, true, ids, height, &out);
    if (err) {
        const char* code = ray_err_code(err);
        const char* msg  = ray_err_msg(err);
        snprintf(b->cause_code, sizeof b->cause_code, "%s", code ? code : "format");
        snprintf(b->cause_msg, sizeof b->cause_msg, "%s", msg ? msg : "");
        ray_error_free(err);
        b->err = true; b->err_msg = "column failed to load";
        return NULL;
    }
    return out;
}

static void fmt_table_stream(fmt_buf_t* b, ray_t* tbl) {
    int64_t ncols = ray_table_ncols(tbl);
    int64_t nrows = ray_table_nrows(tbl);
    if (ncols <= 0) { fmt_puts(b, "<table>"); return; }

    ray_t* wblk = ray_alloc((size_t)ncols * sizeof(int32_t));
    ray_t* nblk = ray_alloc((size_t)ncols * sizeof(ray_t*));
    if (nblk) memset(ray_data(nblk), 0, (size_t)ncols * sizeof(ray_t*));
    ray_t* cblk = ray_alloc((size_t)ncols * sizeof(fmt_col_t));   /* cursors over borrowed plain columns */
    fmt_buf_t tmp;
    fmt_init(&tmp);
    if (!wblk || !nblk || !cblk || tmp.err) {
        b->err = true; b->err_msg = "out of memory formatting a table";
        goto done;
    }
    int32_t*   widths = (int32_t*)ray_data(wblk);
    ray_t**    names  = (ray_t**)ray_data(nblk);
    fmt_col_t* cols   = (fmt_col_t*)ray_data(cblk);
    ray_t*     counts = fmt_part_counts(tbl);

    for (int64_t ci = 0; ci < ncols; ci++) {
        ray_t* nm = ray_sym_str(ray_table_col_name(tbl, ci));
        names[ci] = (nm && !RAY_IS_ERR(nm)) ? nm : NULL;
        ray_t* plain = fmt_col_idx(b, tbl, ci);
        if (b->err) goto done;
        fmt_col_t* col = &cols[ci];
        fmt_col_init(col, plain, counts);
        const char* tname = ray_type_name(col->type);
        int32_t w = names[ci] ? fmt_utf8_width(ray_str_ptr(names[ci]), (int32_t)ray_str_len(names[ci])) : 1;
        if ((int32_t)strlen(tname) > w) w = (int32_t)strlen(tname);
        int32_t cell_w = 0;
        for (int64_t ri = 0; ri < nrows && cell_w < FMT_SHOW_PAD_MAX; ri++) {
            const char* cs; int32_t cl;
            fmt_stream_cell(&tmp, col, ri, &cs, &cl);
            if (tmp.err) { b->err = true; b->err_msg = "out of memory formatting a table"; goto done; }
            int32_t dw = fmt_utf8_width(cs, cl);
            if (dw > cell_w) cell_w = dw;
        }
        if (cell_w > FMT_SHOW_PAD_MAX) cell_w = FMT_SHOW_PAD_MAX;
        if (cell_w > w) w = cell_w;
        widths[ci] = w + 2;   /* one space of padding on each side */
    }

    int32_t total = (int32_t)(ncols - 1);
    for (int64_t ci = 0; ci < ncols; ci++) total += widths[ci];
    char footer[128];
    int footer_len = snprintf(footer, sizeof(footer),
        " %" PRId64 " rows (%" PRId64 " shown) %" PRId64 " columns (%" PRId64 " shown)",
        nrows, nrows, ncols, ncols);
    if (total < footer_len) { widths[ncols - 1] += footer_len - total; total = footer_len; }

    fmt_stream_rule(b, widths, ncols, G_TL, G_TT, G_TR);
    fmt_putc(b, '\n');
    fmt_puts(b, G_V);
    for (int64_t ci = 0; ci < ncols; ci++) {
        if (names[ci]) fmt_centered(b, ray_str_ptr(names[ci]), (int32_t)ray_str_len(names[ci]), widths[ci]);
        else           fmt_centered(b, "?", 1, widths[ci]);
        fmt_puts(b, G_V);
    }
    fmt_putc(b, '\n');
    fmt_puts(b, G_V);
    for (int64_t ci = 0; ci < ncols; ci++) {
        const char* tname = ray_type_name(cols[ci].type);
        fmt_centered(b, tname, (int32_t)strlen(tname), widths[ci]);
        fmt_puts(b, G_V);
    }
    fmt_putc(b, '\n');
    fmt_stream_rule(b, widths, ncols, G_LT, G_X, G_RT);
    for (int64_t ri = 0; ri < nrows && !b->err; ri++) {
        fmt_putc(b, '\n');
        fmt_puts(b, G_V);
        for (int64_t ci = 0; ci < ncols; ci++) {
            const char* cs; int32_t cl;
            fmt_stream_cell(&tmp, &cols[ci], ri, &cs, &cl);
            if (tmp.err) { b->err = true; b->err_msg = "out of memory formatting a table"; goto done; }
            fmt_putc(b, ' ');
            fmt_putn(b, cs, cl);
            /* a cell past FMT_SHOW_PAD_MAX gets no padding (p <= 0) */
            for (int32_t p = widths[ci] - fmt_utf8_width(cs, cl) - 1; p > 0; p--) fmt_putc(b, ' ');
            fmt_puts(b, G_V);
        }
    }
    fmt_putc(b, '\n');
    fmt_stream_rule(b, widths, ncols, G_LT, G_BT, G_RT);
    fmt_putc(b, '\n');
    fmt_puts(b, G_V);
    fmt_putn(b, footer, footer_len);
    for (int32_t i = footer_len; i < total; i++) fmt_putc(b, ' ');
    fmt_puts(b, G_V);
    fmt_putc(b, '\n');
    fmt_puts(b, G_BL);
    for (int32_t i = 0; i < total; i++) fmt_puts(b, G_H);
    fmt_puts(b, G_BR);

done:
    if (nblk) {
        ray_t** nm = (ray_t**)ray_data(nblk);
        for (int64_t ci = 0; ci < ncols; ci++) if (nm[ci]) ray_release(nm[ci]);
        ray_free(nblk);
    }
    if (wblk) ray_free(wblk);
    if (cblk) ray_free(cblk);
    fmt_destroy(&tmp);
}

static void fmt_table(fmt_buf_t* b, ray_t* tbl, int mode) {
    int64_t ncols = ray_table_ncols(tbl);
    int64_t nrows = ray_table_nrows(tbl);

    ray_t* part_counts = fmt_part_counts(tbl);   /* NULL unless parted */

    /* Structural modes: (table [names] (list col1 col2 ...)). */
    if (mode == RAY_FMT_COMPACT || mode == RAY_FMT_ROUNDTRIP) {
        fmt_puts(b, mode == RAY_FMT_ROUNDTRIP
                        ? "(table (as 'SYM (list"
                        : "(table [");
        for (int64_t i = 0; i < ncols; i++) {
            if (mode != RAY_FMT_ROUNDTRIP && i > 0) fmt_putc(b, ' ');
            int64_t name_id = ray_table_col_name(tbl, i);
            ray_t* name_str = ray_sym_str(name_id);
            if (mode == RAY_FMT_ROUNDTRIP) {
                fmt_putc(b, ' ');
                fmt_str_quoted(b,
                               name_str && !RAY_IS_ERR(name_str) ? ray_str_ptr(name_str) : "",
                               name_str && !RAY_IS_ERR(name_str) ? ray_str_len(name_str) : 0,
                               true);
            } else if (name_str && !RAY_IS_ERR(name_str)) {
                fmt_putn(b, ray_str_ptr(name_str), (int64_t)ray_str_len(name_str));
            }
            if (name_str && !RAY_IS_ERR(name_str)) ray_release(name_str);
        }
        fmt_puts(b, mode == RAY_FMT_ROUNDTRIP ? ")) (list " : "] (list ");
        for (int64_t i = 0; i < ncols; i++) {
            if (i > 0) fmt_putc(b, ' ');
            ray_t* col = fmt_col_idx(b, tbl, i);
            if (b->err) return;
            if (fmt_col_is_parted(col)) {
                fmt_col_t cur;
                fmt_col_init(&cur, col, part_counts);
                fmt_col_compact(b, &cur, nrows, mode);
            } else if (col) {
                fmt_obj(b, col, mode);
            }
        }
        fmt_puts(b, "))");
        return;
    }

    /* Full mode (1) and show mode (2) */
    if (mode == RAY_FMT_SHOW && b->sink) { fmt_table_stream(b, tbl); return; }
    int64_t table_width  = ncols;
    int64_t table_height = nrows;

    if (mode == RAY_FMT_REPL) {
        if (table_width > FMT_TABLE_MAX_WIDTH)
            table_width = FMT_TABLE_MAX_WIDTH;
        if (table_height > FMT_TABLE_MAX_HEIGHT)
            table_height = FMT_TABLE_MAX_HEIGHT;
    }

    if (table_width == 0) {
        fmt_puts(b, "<table>");
        return;
    }

    bool has_hidden_cols = (table_width < ncols);
    bool has_hidden_rows = (table_height < nrows);

    /* Allocate metadata arrays.  For mode 1 they fit on the stack
     * (max 10 cols x 20 rows).  For mode 2 we heap-allocate. */
    bool heap_alloc = (table_width > FMT_TABLE_MAX_WIDTH ||
                       table_height > FMT_TABLE_MAX_HEIGHT);

    int32_t     col_widths_stack[FMT_TABLE_MAX_WIDTH];
    const char* col_names_stack[FMT_TABLE_MAX_WIDTH];
    int32_t     col_name_lens_stack[FMT_TABLE_MAX_WIDTH];
    const char* col_types_stack[FMT_TABLE_MAX_WIDTH];
    int32_t     col_type_lens_stack[FMT_TABLE_MAX_WIDTH];
    ray_t*      name_refs_stack[FMT_TABLE_MAX_WIDTH];
    fmt_cell_t  cells_stack[FMT_TABLE_MAX_WIDTH * FMT_TABLE_MAX_HEIGHT];

    /* Heap-backed pointers (NULL when using stack) */
    ray_t* heap_widths_blk = NULL;
    ray_t* heap_names_blk  = NULL;
    ray_t* heap_nlen_blk   = NULL;
    ray_t* heap_types_blk  = NULL;
    ray_t* heap_tlen_blk   = NULL;
    ray_t* heap_refs_blk   = NULL;
    ray_t* heap_cells_blk  = NULL;

    int32_t*     col_widths;
    const char** col_names;
    int32_t*     col_name_lens;
    const char** col_types;
    int32_t*     col_type_lens;
    ray_t**      name_refs;
    fmt_cell_t*  cells;

    if (!heap_alloc) {
        col_widths    = col_widths_stack;
        col_names     = col_names_stack;
        col_name_lens = col_name_lens_stack;
        col_types     = col_types_stack;
        col_type_lens = col_type_lens_stack;
        name_refs     = name_refs_stack;
        cells         = cells_stack;
    } else {
        heap_widths_blk = ray_alloc((size_t)(table_width * (int64_t)sizeof(int32_t)));
        heap_names_blk  = ray_alloc((size_t)(table_width * (int64_t)sizeof(const char*)));
        heap_nlen_blk   = ray_alloc((size_t)(table_width * (int64_t)sizeof(int32_t)));
        heap_types_blk  = ray_alloc((size_t)(table_width * (int64_t)sizeof(const char*)));
        heap_tlen_blk   = ray_alloc((size_t)(table_width * (int64_t)sizeof(int32_t)));
        heap_refs_blk   = ray_alloc((size_t)(table_width * (int64_t)sizeof(ray_t*)));
        heap_cells_blk  = ray_alloc((size_t)(table_width * table_height * (int64_t)sizeof(fmt_cell_t)));
        if (!heap_widths_blk || !heap_names_blk || !heap_nlen_blk || !heap_types_blk ||
            !heap_tlen_blk || !heap_refs_blk || !heap_cells_blk) {
            ray_t* blks[7] = { heap_widths_blk, heap_names_blk, heap_nlen_blk, heap_types_blk,
                               heap_tlen_blk, heap_refs_blk, heap_cells_blk };
            for (int k = 0; k < 7; k++) if (blks[k]) ray_free(blks[k]);
            b->err = true; b->err_msg = "out of memory formatting a table";
            return;
        }

        col_widths    = (int32_t*)ray_data(heap_widths_blk);
        col_names     = (const char**)ray_data(heap_names_blk);
        col_name_lens = (int32_t*)ray_data(heap_nlen_blk);
        col_types     = (const char**)ray_data(heap_types_blk);
        col_type_lens = (int32_t*)ray_data(heap_tlen_blk);
        name_refs     = (ray_t**)ray_data(heap_refs_blk);
        cells         = (fmt_cell_t*)ray_data(heap_cells_blk);
    }

    /* Pre-format cells and calculate column widths */
    for (int64_t ci = 0; ci < table_width; ci++) {
        /* Column name */
        int64_t name_id = ray_table_col_name(tbl, ci);
        ray_t* name_str = ray_sym_str(name_id);
        name_refs[ci] = name_str;
        if (name_str && !RAY_IS_ERR(name_str)) {
            col_names[ci]     = ray_str_ptr(name_str);
            col_name_lens[ci] = (int32_t)ray_str_len(name_str);
        } else {
            col_names[ci]     = "?";
            col_name_lens[ci] = 1;
            name_refs[ci]     = NULL;
        }

        /* Column type */
        ray_t* col_win = fmt_enc_window(b, tbl, ci, nrows, table_height, table_height / 2);
        ray_t* col_vec = col_win ? col_win : b->err ? NULL : fmt_col_idx(b, tbl, ci);
        if (b->err) {
            for (int64_t k = 0; k <= ci; k++) if (name_refs[k]) ray_release(name_refs[k]);
            if (heap_alloc) {
                ray_free(heap_widths_blk); ray_free(heap_names_blk); ray_free(heap_nlen_blk);
                ray_free(heap_types_blk); ray_free(heap_tlen_blk); ray_free(heap_refs_blk);
                ray_free(heap_cells_blk);
            }
            return;
        }
        fmt_col_t cur;
        fmt_col_init(&cur, col_vec, part_counts);
        const char* tname = ray_type_name(cur.type);
        col_types[ci]     = tname;
        col_type_lens[ci] = (int32_t)strlen(tname);

        /* Start with max of name and type DISPLAY widths (a multi-byte
         * name still writes its full byte length, padded to this). */
        int32_t max_w = fmt_utf8_width(col_names[ci], col_name_lens[ci]);
        if (col_type_lens[ci] > max_w) max_w = col_type_lens[ci];

        /* A parted column spans the table's rows (a NULL segment's too). */
        int64_t col_len = !col_vec ? 0
                        : (RAY_IS_PARTED(col_vec->type) || col_vec->type == RAY_MAPCOMMON)
                        ? nrows : ray_len(col_vec);

        /* Format first half (head rows) */
        int64_t half = table_height / 2;
        for (int64_t ri = 0; ri < half; ri++) {
            fmt_cell_t* cell = &cells[ci * table_height + ri];
            fmt_buf_t tmp;
            fmt_init(&tmp);
            tmp.clip = FMT_CELL_BUF_SIZE;   /* the cell shows no more */
            if (ri < col_len && fmt_col_write(&tmp, &cur, ri, RAY_FMT_SHOW)) {
                int32_t clen = tmp.len < FMT_CELL_BUF_SIZE - 1 ? tmp.len : FMT_CELL_BUF_SIZE - 1;
                if (clen > 0) memcpy(cell->str, tmp.buf, (size_t)clen);
                cell->str[clen] = '\0';
                cell->len = clen;
            } else {
                memcpy(cell->str, "NA", 3);
                cell->len = 2;
            }
            fmt_destroy(&tmp);
            int32_t cell_dw = fmt_utf8_width(cell->str, cell->len);
            if (cell_dw > max_w) max_w = cell_dw;
        }

        /* Format second half (tail rows) */
        for (int64_t ri = half; ri < table_height; ri++) {
            fmt_cell_t* cell = &cells[ci * table_height + ri];
            int64_t src_idx;
            if (table_height == col_len || !has_hidden_rows) {
                src_idx = ri;
            } else {
                src_idx = col_len - table_height + ri;
            }
            fmt_buf_t tmp;
            fmt_init(&tmp);
            tmp.clip = FMT_CELL_BUF_SIZE;   /* the cell shows no more */
            if (src_idx >= 0 && src_idx < col_len && fmt_col_write(&tmp, &cur, src_idx, RAY_FMT_SHOW)) {
                int32_t clen = tmp.len < FMT_CELL_BUF_SIZE - 1 ? tmp.len : FMT_CELL_BUF_SIZE - 1;
                if (clen > 0) memcpy(cell->str, tmp.buf, (size_t)clen);
                cell->str[clen] = '\0';
                cell->len = clen;
            } else {
                memcpy(cell->str, "NA", 3);
                cell->len = 2;
            }
            fmt_destroy(&tmp);
            int32_t cell_dw = fmt_utf8_width(cell->str, cell->len);
            if (cell_dw > max_w) max_w = cell_dw;
        }
        if (col_win) ray_release(col_win);

        col_widths[ci] = max_w + 2; /* +2 for padding (1 space each side) */
    }

    /* Calculate total width (sum of col widths + separators between columns) */
    int32_t total_width = 0;
    for (int64_t ci = 0; ci < table_width; ci++)
        total_width += col_widths[ci];
    total_width += (int32_t)(table_width - 1); /* separators between columns */

    /* Format footer to check if we need to widen the last column */
    char footer[128];
    int footer_len = snprintf(footer, sizeof(footer),
        " %" PRId64 " rows (%" PRId64 " shown) %" PRId64 " columns (%" PRId64 " shown)",
        nrows, table_height, ncols, table_width);

    if (total_width < footer_len) {
        col_widths[table_width - 1] += footer_len - total_width;
        total_width = footer_len;
    }

    /* Extra width for hidden columns indicator */
    if (has_hidden_cols)
        total_width += 4; /* "───┐" or " … │" */

    /* === Render === */

    /* 1. Top border: ┌──┬──┐ */
    fmt_puts(b, G_TL);
    for (int64_t ci = 0; ci < table_width; ci++) {
        for (int32_t j = 0; j < col_widths[ci]; j++)
            fmt_puts(b, G_H);
        if (ci < table_width - 1 || has_hidden_cols)
            fmt_puts(b, G_TT);
        else
            fmt_puts(b, G_TR);
    }
    if (has_hidden_cols) {
        fmt_puts(b, G_H G_H G_H G_TR);
    }

    /* 2. Header row: │ name │ (centered) */
    fmt_putc(b, '\n');
    fmt_puts(b, G_V);
    for (int64_t ci = 0; ci < table_width; ci++) {
        fmt_centered(b, col_names[ci], col_name_lens[ci], col_widths[ci]);
        fmt_puts(b, G_V);
    }
    if (has_hidden_cols) {
        fmt_puts(b, " " G_HDOTS " " G_V);
    }

    /* 3. Type row: │ type │ (centered) */
    fmt_putc(b, '\n');
    fmt_puts(b, G_V);
    for (int64_t ci = 0; ci < table_width; ci++) {
        fmt_centered(b, col_types[ci], col_type_lens[ci], col_widths[ci]);
        fmt_puts(b, G_V);
    }
    if (has_hidden_cols) {
        fmt_puts(b, " " G_HDOTS " " G_V);
    }

    /* 4. Separator: ├──┼──┤ */
    fmt_putc(b, '\n');
    fmt_puts(b, G_LT);
    for (int64_t ci = 0; ci < table_width; ci++) {
        for (int32_t j = 0; j < col_widths[ci]; j++)
            fmt_puts(b, G_H);
        if (ci < table_width - 1 || has_hidden_cols)
            fmt_puts(b, G_X);
        else
            fmt_puts(b, G_RT);
    }
    if (has_hidden_cols) {
        fmt_puts(b, G_H G_H G_H G_RT);
    }

    /* 5. Data rows */
    int64_t half = table_height / 2;
    for (int64_t ri = 0; ri < table_height; ri++) {
        fmt_putc(b, '\n');

        /* 6. Truncation indicator row between head and tail */
        if (has_hidden_rows && ri == half) {
            fmt_puts(b, G_VDOTS);
            for (int64_t ci = 0; ci < table_width; ci++) {
                /* Center the ellipsis (3 bytes, 1 display char) */
                int32_t left  = (col_widths[ci] - 1) / 2;
                int32_t right = col_widths[ci] - 1 - left;
                for (int32_t p = 0; p < left; p++)  fmt_putc(b, ' ');
                fmt_puts(b, G_HDOTS);
                for (int32_t p = 0; p < right; p++) fmt_putc(b, ' ');
                fmt_puts(b, G_VDOTS);
            }
            if (has_hidden_cols) {
                fmt_puts(b, " " G_HDOTS " " G_VDOTS);
            }
            fmt_putc(b, '\n');
        }

        /* Data row: │ val │ (left-aligned with 1-space padding) */
        fmt_puts(b, G_V);
        for (int64_t ci = 0; ci < table_width; ci++) {
            fmt_cell_t* cell = &cells[ci * table_height + ri];
            fmt_putc(b, ' ');
            fmt_putn(b, cell->str, cell->len);
            int32_t pad = col_widths[ci] - fmt_utf8_width(cell->str, cell->len) - 1;
            for (int32_t p = 0; p < pad; p++)
                fmt_putc(b, ' ');
            fmt_puts(b, G_V);
        }
        if (has_hidden_cols) {
            fmt_puts(b, " " G_HDOTS " " G_V);
        }
    }

    /* 7. Bottom border (separator before footer): ├──┴──┤ */
    fmt_putc(b, '\n');
    fmt_puts(b, G_LT);
    for (int64_t ci = 0; ci < table_width; ci++) {
        for (int32_t j = 0; j < col_widths[ci]; j++)
            fmt_puts(b, G_H);
        if (ci < table_width - 1 || has_hidden_cols)
            fmt_puts(b, G_BT);
        else
            fmt_puts(b, G_RT);
    }
    if (has_hidden_cols) {
        fmt_puts(b, G_H G_H G_H G_RT);
    }

    /* 8. Footer row: │ N rows (M shown) C columns (K shown) │ */
    fmt_putc(b, '\n');
    fmt_puts(b, G_V);
    fmt_putn(b, footer, footer_len);
    for (int32_t i = footer_len; i < total_width; i++)
        fmt_putc(b, ' ');
    fmt_puts(b, G_V);

    /* Final bottom border: └───┘ */
    fmt_putc(b, '\n');
    fmt_puts(b, G_BL);
    for (int32_t i = 0; i < total_width; i++)
        fmt_puts(b, G_H);
    fmt_puts(b, G_BR);

    /* Release name string refs */
    for (int64_t ci = 0; ci < table_width; ci++) {
        if (name_refs[ci]) ray_release(name_refs[ci]);
    }

    /* Free heap allocations if used */
    if (heap_alloc) {
        ray_free(heap_widths_blk);
        ray_free(heap_names_blk);
        ray_free(heap_nlen_blk);
        ray_free(heap_types_blk);
        ray_free(heap_tlen_blk);
        ray_free(heap_refs_blk);
        ray_free(heap_cells_blk);
    }
}

/* ===== Core dispatch ===== */

/* The value formatters recurse once per level of nesting (a list in a
 * list...), and a value can be nested arbitrarily deep at run time.  They
 * stop with a limit error at the thread's stack reserve (#1591), whatever
 * a level costs in this build; a format already failed writes no more. */
static bool fmt_too_deep(fmt_buf_t* b) {
    if (b->err) return true;
    if (RAY_LIKELY(!ray_stack_short())) return false;
    b->err = true;
    b->err_msg = "format";
    snprintf(b->cause_code, sizeof b->cause_code, "limit");
    snprintf(b->cause_msg, sizeof b->cause_msg, "value nested too deep for this thread's stack");
    return true;
}

/* Text writes a value out in full, a shared part again each time it is
 * met: the bytes written again are counted as they are written, and past
 * RAY_DUP_BUDGET the write stops with limit (#1627, ops/walkmemo.h). */
static void fmt_dup_check(fmt_buf_t* b) {
    if (b->err || RAY_LIKELY(!ray_dup_over(&b->dup, fmt_out(b)))) return;
    b->err = true;
    b->err_msg = "format";
    snprintf(b->cause_code, sizeof b->cause_code, "limit");
    snprintf(b->cause_msg, sizeof b->cause_msg, "value repeats shared parts beyond 1 GiB of extra output");
}
/* The tracked path writes obj through fmt_obj again with obj as `skip`,
 * so the body below has one copy. */
__attribute__((noinline)) static void fmt_obj_watched(fmt_buf_t* b, ray_t* obj, int mode) {
    const ray_t* skip = b->skip;
    bool opened = ray_dup_enter(&b->dup, obj, fmt_out(b));
    fmt_dup_check(b);   /* the lower bound can refuse before the repeat is written */
    if (b->err) { ray_dup_leave(&b->dup, opened, fmt_out(b)); return; }
    b->skip = obj;
    fmt_obj(b, obj, mode);
    b->skip = skip;
    ray_dup_leave(&b->dup, opened, fmt_out(b));
    fmt_dup_check(b);
}
static void fmt_obj(fmt_buf_t* b, ray_t* obj, int mode) {
    if (RAY_UNLIKELY(ray_dup_watch(&b->dup, obj)) && obj != b->skip) {
        fmt_obj_watched(b, obj, mode);
        return;
    }
    if (fmt_too_deep(b)) return;
    if (!obj || RAY_IS_NULL(obj)) { fmt_puts(b, "null"); return; } /* keep !obj: ray_fmt(NULL) is a public entry point, receives genuine-absence C NULL, not a value; also renders list/dict elements, which may be C NULL */
    if (RAY_IS_ERR(obj)) {
        if (mode == RAY_FMT_ROUNDTRIP) {
            b->err = true;
            b->err_msg = "repr does not support error values";
            return;
        }
        char code[8] = {0};
        memcpy(code, obj->sdata, obj->slen < 7 ? obj->slen : 7);
        fmt_puts(b, "error: ");
        fmt_puts(b, code);
        return;
    }

    int8_t type = obj->type;
    if (type < 0) {
        /* STR/SYM use their empty literals as canonical null spellings, so
         * retain those parseable representations instead of inventing 0Nc/0Ns. */
        if (-type != RAY_STR && -type != RAY_SYM && RAY_ATOM_IS_NULL(obj)) {
            fmt_puts(b, ray_fmt_null_literal(-type));
            return;
        }
        /* Atom: type is negated */
        switch (-type) {
        case RAY_BOOL: fmt_bool(b, obj->b8); break;
        case RAY_U8:   fmt_u8(b, obj->u8); break;

        case RAY_I16:  fmt_i16(b, obj->i16, mode); break;
        case RAY_I32:  fmt_i32(b, obj->i32, mode); break;
        case RAY_I64:  fmt_i64(b, obj->i64); break;
        case RAY_F32:       fmt_f32(b, (float)obj->f64, mode); break;
        case RAY_F64:       fmt_f64(b, obj->f64, mode); break;
        case RAY_DATE:      fmt_date(b, obj->i32); break;
        case RAY_TIME:      fmt_time(b, obj->i32); break;
        case RAY_TIMESPAN: fmt_timespan(b, obj->i64); break;
        case RAY_TIMESTAMP: fmt_timestamp(b, obj->i64); break;
        case RAY_SYM:
            if (mode == RAY_FMT_ROUNDTRIP) fmt_sym_roundtrip(b, obj->i64);
            else fmt_sym(b, obj->i64);
            break;
        case RAY_STR:  fmt_str_atom(b, obj, mode); break;
        case RAY_GUID:
            if (mode == RAY_FMT_ROUNDTRIP) fmt_puts(b, "(as 'GUID \"");
            fmt_guid(b, obj->obj ? (const uint8_t*)ray_data(obj->obj) : (const uint8_t*)ray_data(obj));
            if (mode == RAY_FMT_ROUNDTRIP) fmt_puts(b, "\")");
            break;
        default:       fmt_puts(b, "?"); break;
        }
    } else if (ray_is_vec(obj)) {
        int limit = (mode == RAY_FMT_REPL) ? g_row_width : -1;
        fmt_vector(b, obj, limit, mode);
    } else if (type == RAY_LIST) {
        fmt_list(b, obj, mode);
    } else if (type == RAY_TABLE) {
        fmt_table(b, obj, mode);
    } else if (type == RAY_DICT) {
        fmt_dict(b, obj, mode);
    } else if (type == RAY_LAMBDA) {
        if (mode == RAY_FMT_ROUNDTRIP) {
            b->err = true;
            b->err_msg = "repr does not support callable values";
            return;
        }
        fmt_puts(b, "lambda");
    } else if (type == RAY_UNARY || type == RAY_BINARY || type == RAY_VARY) {
        if (mode == RAY_FMT_ROUNDTRIP) {
            b->err = true;
            b->err_msg = "repr does not support callable values";
            return;
        }
        /* Render function objects with angle brackets so a fn is
         * visually distinct from a sym or string.  Without them,
         * `.os` printed as `{getenv:.os.getenv …}` — looked like
         * a dict of sym self-references.  Now it reads
         * `{getenv:<.os.getenv> …}`. */
        const char* name = ray_fn_name(obj);
        if (name[0]) { fmt_puts(b, "<"); fmt_puts(b, name); fmt_puts(b, ">"); }
        else fmt_puts(b, type == RAY_UNARY ? "<builtin/1>" :
                         type == RAY_BINARY ? "<builtin/2>" : "<builtin/n>");
    } else if (type == RAY_LAZY) {
        /* fmt_obj borrows obj; ray_lazy_materialize is consuming.
         * Add an extra retain so materialise consumes that ref, not the
         * caller's.  Release the concrete result after formatting. */
        ray_retain(obj);
        ray_t* concrete = ray_lazy_materialize(obj); /* consumes the retain */
        fmt_obj(b, concrete, mode);
        if (concrete) ray_release(concrete);
        return;
    } else {
        if (mode == RAY_FMT_ROUNDTRIP) {
            b->err = true;
            b->err_msg = "repr does not support this value type";
            return;
        }
        fmt_printf(b, "<%s>", ray_type_name(type));
    }
}

ray_t* ray_fmt(ray_t* obj, int mode) {
    fmt_buf_t b;
    fmt_init(&b);
    /* every mode but the REPL's display writes the value in full */
    if (mode != RAY_FMT_REPL) ray_dup_root(&b.dup, obj, false);
    fmt_obj(&b, obj, mode);
    return fmt_to_str(&b);
}

/* A write that is part of a larger one takes over its tracker while it
 * runs and hands it back after, so the per-object check reads the buffer's
 * own field as before; the larger write is suspended meanwhile. */
static inline void fmt_dup_in(fmt_buf_t* b, ray_dup_t* t) {
    b->dup = *t;   /* fmt_init's own tracker holds nothing yet */
}
static inline void fmt_dup_out(fmt_buf_t* b, ray_dup_t* t) {
    *t = b->dup;
    b->dup.m.slots = NULL;   /* t's now: fmt_destroy frees nothing of it */
}

/* Format obj as part of a write that tracks repeats with t (#1648): the
 * caller has written `base` bytes and has entered obj itself, and appends
 * this text next, so obj's text is counted where the caller counts it.
 * Past the budget the result is a `limit` error. */
ray_t* ray_fmt_dup(ray_t* obj, int mode, ray_dup_t* t, uint64_t base) {
    fmt_buf_t b;
    fmt_init(&b);
    fmt_dup_in(&b, t);
    b.base = base;
    b.skip = obj;
    fmt_obj(&b, obj, mode);
    fmt_dup_out(&b, t);
    return fmt_to_str(&b);
}

ray_t* ray_fmt_limited(ray_t* obj, int mode, int64_t max_bytes) {
    fmt_buf_t b;
    fmt_init(&b);
    b.limit = max_bytes;
    if (mode != RAY_FMT_REPL) ray_dup_root(&b.dup, obj, false);
    fmt_obj(&b, obj, mode);
    return fmt_to_str(&b);
}

/* ===== REPL pretty-printer (width-triggered, JSON-style) ===== */

/* Column of the next write position: distance back to the last newline. */
static int32_t fmt_cur_col(fmt_buf_t* b) {
    int32_t c = 0;
    while (c < b->len && b->buf[b->len - 1 - c] != '\n') c++;
    return c;
}

static void fmt_pp_indent(fmt_buf_t* b, int n) {
    for (int i = 0; i < n; i++) fmt_putc(b, ' ');
}

static void fmt_pp(fmt_buf_t* b, ray_t* obj, int indent);

static void fmt_pp_dict_broken(fmt_buf_t* b, ray_t* dict, int indent) {
    ray_t* keys = ray_dict_keys(dict);
    ray_t* vals = ray_dict_vals(dict);
    int64_t npairs = keys ? keys->len : 0;
    int64_t show = npairs < FMT_PP_MAX_ROWS ? npairs : FMT_PP_MAX_ROWS;
    fmt_puts(b, "{\n");
    for (int64_t i = 0; i < show; i++) {
        fmt_pp_indent(b, indent + 2);
        fmt_dict_key(b, keys, i, 1);
        fmt_puts(b, ": ");
        /* Only LIST-valued dicts can hold containers worth breaking; a
         * typed-vec value is always a scalar and renders inline. */
        if (vals && vals->type == RAY_LIST)
            fmt_pp(b, ray_list_get(vals, i), indent + 2);
        else
            fmt_dict_val(b, vals, i, 1);
        fmt_putc(b, '\n');
    }
    if (npairs > show) { fmt_pp_indent(b, indent + 2); fmt_puts(b, "...\n"); }
    fmt_pp_indent(b, indent);
    fmt_putc(b, '}');
}

static void fmt_pp_list_broken(fmt_buf_t* b, ray_t* list, int indent) {
    int64_t len = ray_len(list);
    int64_t show = len < FMT_PP_MAX_ROWS ? len : FMT_PP_MAX_ROWS;
    fmt_puts(b, "(\n");
    for (int64_t i = 0; i < show; i++) {
        fmt_pp_indent(b, indent + 2);
        fmt_pp(b, ray_list_get(list, i), indent + 2);
        fmt_putc(b, '\n');
    }
    if (len > show) { fmt_pp_indent(b, indent + 2); fmt_puts(b, "...\n"); }
    fmt_pp_indent(b, indent);
    fmt_putc(b, ')');
}

static void fmt_pp(fmt_buf_t* b, ray_t* obj, int indent) {
    if (fmt_too_deep(b)) return;
    /* Only dicts and generic lists participate in width-triggered breaking;
     * everything else renders exactly as REPL mode 1. */
    if (!obj || RAY_IS_ERR(obj) ||
        (obj->type != RAY_DICT && obj->type != RAY_LIST)) {
        fmt_obj(b, obj, 1);
        return;
    }
    /* Render compact first; keep it if it fits the row width from here.
     * Both renderings are counted as written (#1627): a rewound one was
     * still work done. */
    bool opened = ray_dup_enter(&b->dup, obj, fmt_out(b));
    fmt_dup_check(b);
    if (b->err) { ray_dup_leave(&b->dup, opened, fmt_out(b)); return; }
    int32_t col   = fmt_cur_col(b);
    int32_t saved = b->len;
    const ray_t* skip = b->skip;
    b->skip = obj;   /* counted here: fmt_obj writes it without tracking it again */
    fmt_obj(b, obj, 1);
    b->skip = skip;
    uint64_t tried = fmt_out(b);
    if (col + (b->len - saved) <= g_row_width) {
        ray_dup_leave(&b->dup, opened, tried);
        fmt_dup_check(b);
        return;
    }
    /* Too wide — rewind and break across indented lines. */
    uint64_t compact = (uint64_t)(b->len - saved);
    b->len = saved;
    if (obj->type == RAY_DICT) fmt_pp_dict_broken(b, obj, indent);
    else                       fmt_pp_list_broken(b, obj, indent);
    ray_dup_leave(&b->dup, opened, fmt_out(b) + compact);
    fmt_dup_check(b);
}

ray_t* ray_fmt_pp(ray_t* obj) {
    fmt_buf_t b;
    fmt_init(&b);
    fmt_pp(&b, obj, 0);
    return fmt_to_str(&b);
}

/* A value the formatter refused (a shared part repeated beyond the budget)
 * prints its error line. */
static void fmt_print_result(FILE* fp, ray_t* s) {
    if (!s) return;
    if (RAY_IS_ERR(s)) {
        const char* msg = ray_err_msg(s);
        fputs("error: ", fp);
        ray_esc_puts(fp, ray_err_code(s));
        if (msg) { fputs(": ", fp); ray_esc_puts(fp, msg); }
        ray_error_free(s);
        return;
    }
    fwrite(ray_str_ptr(s), 1, ray_str_len(s), fp);
    ray_release(s);
}

void ray_fmt_print(FILE* fp, ray_t* obj, int mode) {
    fmt_print_result(fp, ray_fmt(obj, mode));
}

void ray_fmt_pp_print(FILE* fp, ray_t* obj) {
    fmt_print_result(fp, ray_fmt_pp(obj));
}

/* Write obj to fp in full (show): no row, column or width limits, and
 * streamed, so memory stays bounded whatever the size of obj.  RAY_ERR_IO if
 * fp fails, RAY_ERR_OOM if a scratch buffer cannot be allocated.  A column
 * that fails to load is reported with its own code: *cause (when non-NULL)
 * receives an owned error carrying its code and message, and the matching
 * ray_err_t is returned.  Output flushed before the failure stays written
 * (a table's columns are all loaded before its first byte, so only values
 * formatted ahead of it in the same call are affected). */
static ray_err_t fmt_write(FILE* fp, ray_t* obj, ray_t** cause, ray_dup_t* t);
ray_err_t ray_fmt_write(FILE* fp, ray_t* obj, ray_t** cause) {
    return fmt_write(fp, obj, cause, NULL);
}

/* ray_fmt_write as one of several values an operation writes, sharing the
 * operation's tracker t (show's arguments, #1648); NULL: its own. */
ray_err_t ray_fmt_write_dup(FILE* fp, ray_t* obj, ray_t** cause, ray_dup_t* t) {
    return fmt_write(fp, obj, cause, t);
}
static inline __attribute__((always_inline))
ray_err_t fmt_write(FILE* fp, ray_t* obj, ray_t** cause, ray_dup_t* t) {
    if (cause) *cause = NULL;
    fmt_buf_t b;
    fmt_init(&b);
    if (b.err) return RAY_ERR_OOM;
    b.sink = fp;
    if (t) fmt_dup_in(&b, t);
    else ray_dup_root(&b.dup, obj, false);
    fmt_obj(&b, obj, 2);
    if (t) fmt_dup_out(&b, t);
    if (!b.err && b.len > 0 && fwrite(b.buf, 1, (size_t)b.len, fp) != (size_t)b.len)
        b.io_err = b.err = true;
    if (b.err && b.cause_code[0] && cause) {
        *cause = ray_error(b.cause_code, "%s: %s", b.err_msg, b.cause_msg);
        fmt_destroy(&b);
        return ray_err_from_obj(*cause);
    }
    ray_err_t e = !b.err ? RAY_OK : b.io_err ? RAY_ERR_IO : RAY_ERR_OOM;
    /* Out of memory after part of the output was written: end that part
     * with a marker, and report it as written so the caller does not print
     * the value a second time. */
    if (e == RAY_ERR_OOM && b.flushed) {
        fputs("\nerror: out of memory\n", fp);
        e = RAY_ERR_IO;
    }
    fmt_destroy(&b);
    return e;
}
