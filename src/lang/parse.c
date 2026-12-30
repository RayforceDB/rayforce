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

#include "core/timespan.h"
#include "lang/parse.h"
#include "lang/nfo.h"
#include "lang/env.h"
#include "core/numparse.h"
#include "lang/format.h"   /* ray_type_name, ray_fmt_null_literal */
#include "core/platform.h" /* RAY_UNLIKELY */
#include "table/sym.h"   /* RAY_SYM_W64 */
#include <string.h>
#include <limits.h>
#include <stdint.h>
#include <math.h>

/* ══════════════════════════════════════════
 * ASCII dispatch table (128 bytes)
 * Single indexed read: PA(c) — zero branches.
 * ══════════════════════════════════════════ */

#define PA_ERR     0
#define PA_DIGIT   1
#define PA_ALPHA   2
#define PA_STRING  3
#define PA_QUOTE   4    /* ' symbol prefix */
#define PA_LPAREN  5
#define PA_RPAREN  6
#define PA_LBRACK  7
#define PA_RBRACK  8
#define PA_LBRACE  9
#define PA_RBRACE  10
#define PA_COLON   11
#define PA_WS      12
#define PA_END     13
#define PA_MINUS   14
#define PA_SEMI    15   /* ; comment */

#if defined(__has_attribute) && __has_attribute(nonstring)
#define RAY_NONSTRING __attribute__((nonstring))
#else
#define RAY_NONSTRING
#endif

static const char _PA[128] RAY_NONSTRING =
/*  NUL                              \t \n                         */
    "\x0d\x00\x00\x00\x00\x00\x00\x00\x00\x0c\x0c\x00\x00\x0c\x00\x00"
/*                                                                  */
    "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00"
/*  SP   !    "    #    $    %    &    '    (    )    *    +    ,    -    .    /  */
    "\x0c\x02\x03\x02\x02\x02\x02\x04\x05\x06\x02\x02\x02\x0e\x02\x02"
/*  0    1    2    3    4    5    6    7    8    9    :    ;    <    =    >    ?  */
    "\x01\x01\x01\x01\x01\x01\x01\x01\x01\x01\x0b\x0f\x02\x02\x02\x02"
/*  @    A    B    C    D    E    F    G    H    I    J    K    L    M    N    O  */
    "\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02"
/*  P    Q    R    S    T    U    V    W    X    Y    Z    [    \    ]    ^    _  */
    "\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02\x07\x00\x08\x02\x02"
/*  `    a    b    c    d    e    f    g    h    i    j    k    l    m    n    o  */
    "\x00\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02"
/*  p    q    r    s    t    u    v    w    x    y    z    {    |    }    ~   DEL */
    "\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02\x02\x09\x02\x0a\x02\x00";

#define PA(c) ((unsigned char)(c) < 128 ? (int)(unsigned char)_PA[(unsigned char)(c)] : PA_ERR)

/* ══════════════════════════════════════════
 * Parser state
 * ══════════════════════════════════════════ */

typedef struct {
    const char *src;
    const char *pos;
    int32_t line;
    int32_t col;
    ray_t  *nfo;
    int32_t depth;   /* recursion depth guard (see RAY_PARSE_MAX_DEPTH) */
    bool    err_set; /* err_* hold where the innermost failing expression began */
    int32_t err_line;
    int32_t err_col;
    const char *err_pos;
    uint8_t nul_l;   /* NUL_L / NUL_MIN parsed since parse_vector cleared it */
} ray_parser_t;

/* Recursive-descent depth ceiling.  Container literals (lists, vectors,
 * dicts) recurse through parse_expr, so a deeply nested input such as
 * "[[[[..." would otherwise exhaust the C stack and crash the process —
 * a remotely reachable denial of service.  The container parsers keep
 * their element buffers on the heap, so each recursive frame is small
 * (a few hundred bytes); 1024 levels therefore stays comfortably within
 * the 8 MB main-thread stack even under ASan's larger instrumented
 * frames, while far exceeding any realistic nesting (hand-written or
 * machine-generated, e.g. 130-deep arithmetic chains). */
#define RAY_PARSE_MAX_DEPTH 1024

/* Literals whose atom is the I64 null but are not bare 0N: a vector's final
 * suffix must not take them for 0N (parse_vector, vec_by_suffix). */
#define NUL_L   1   /* 0Nl */
#define NUL_MIN 2   /* -9223372036854775808, the I64 null bit pattern */

static void advance(ray_parser_t *p, int32_t n) {
    for (int32_t i = 0; i < n; i++) {
        if (p->pos[i] == '\n') { p->line++; p->col = 0; }
        else { p->col++; }
    }
    p->pos += n;
}

/* Fixup line/col after raw p->pos advancement (scan consumed region). */
static void fixup_pos(ray_parser_t *p, const char *old_pos) {
    for (const char *c = old_pos; c < p->pos; c++) {
        if (*c == '\n') { p->line++; p->col = 0; }
        else { p->col++; }
    }
}

/* Record a span for node in the nfo object. */
static void nfo_record(ray_parser_t *p, ray_t *node,
                        int32_t sl, int32_t sc) {
    if (!p->nfo || RAY_IS_ERR(node)) return;
    ray_span_t span;
    span.start_line = (uint16_t)sl;
    span.start_col  = (uint16_t)sc;
    span.end_line   = (uint16_t)p->line;
    span.end_col    = (uint16_t)(p->col > 0 ? p->col - 1 : 0);
    ray_nfo_insert(p->nfo, node, span);
}

static void skip_ws_and_comments(ray_parser_t *p) {
    for (;;) {
        while (*p->pos == ' ' || *p->pos == '\t' || *p->pos == '\n' || *p->pos == '\r') {
            if (*p->pos == '\n') { p->line++; p->col = 0; }
            else { p->col++; }
            p->pos++;
        }
        if (*p->pos == ';') {
            while (*p->pos && *p->pos != '\n') { p->col++; p->pos++; }
            continue;
        }
        break;
    }
}

/* Forward declarations */
static ray_t* parse_expr(ray_parser_t *p);

/* ── Date/time/timestamp helpers ── */

#include "lang/cal.h"

#define PARSE_NSECS_IN_DAY ((int64_t)24 * 60 * 60 * 1000000000LL)

/* Try to parse a time literal starting from 'start'.
 * Returns the char past the end on success, NULL on failure.
 * Writes the millisecond value into *ms_out, including sign. */
static const char* try_parse_time(const char* start, int32_t *ms_out) {
    const char* c = start;
    int sign = 1;
    if (*c == '-') { sign = -1; c++; }

    /* HH */
    if (!(c[0] >= '0' && c[0] <= '9' && c[1] >= '0' && c[1] <= '9')) return NULL;
    int hh = (c[0] - '0') * 10 + (c[1] - '0'); c += 2;
    if (*c != ':') return NULL;
    c++;

    /* MM */
    if (!(c[0] >= '0' && c[0] <= '9' && c[1] >= '0' && c[1] <= '9')) return NULL;
    int mm = (c[0] - '0') * 10 + (c[1] - '0'); c += 2;
    if (*c != ':') return NULL;
    c++;

    /* SS */
    if (!(c[0] >= '0' && c[0] <= '9' && c[1] >= '0' && c[1] <= '9')) return NULL;
    int ss = (c[0] - '0') * 10 + (c[1] - '0'); c += 2;

    /* .fff: a decimal fraction of a second, as in a timestamp literal and
     * the CSV reader.  Fewer than three digits are padded (.5 is 500 ms);
     * digits past the third are dropped. */
    int ms = 0;
    if (*c == '.') {
        c++;
        if (!(*c >= '0' && *c <= '9')) return NULL;
        int nd = 0;
        for (; *c >= '0' && *c <= '9'; c++)
            if (nd < 3) { ms = ms * 10 + (*c - '0'); nd++; }
        for (; nd < 3; nd++) ms *= 10;
    }

    *ms_out = sign * (int32_t)((hh * 3600 + mm * 60 + ss) * 1000 + ms);
    return c;
}

/* ── Number parsing (with hex, nulls, typed suffixes, date/time/timestamp) ── */
/* Result of scanning one number-like literal, before it becomes a boxed atom.
 * ray_parse_scalar_literal (parse.h) exposes the same scan to readers that must
 * not evaluate or allocate per token. */
#define LIT_INT(T, V)  do { out->type = (T); out->i = (int64_t)(V); return NULL; } while (0)
#define LIT_NULL(T)    do { out->type = (T); out->null = true; return NULL; } while (0)
#define LIT_TNULL(T)   do { out->suffixed = true; LIT_NULL(T); } while (0)

static ray_t* scan_number(ray_parser_t *p, ray_scalar_lit_t *out) {
    memset(out, 0, sizeof *out);
    const char *start = p->pos;
    int is_neg = 0;
    if (*p->pos == '-') { is_neg = 1; p->pos++; }

    if (p->pos[0] == '0' && p->pos[1] == 'W' && p->pos[2] == 'n') {
        p->pos += 3;
        LIT_INT(-RAY_TIMESPAN, is_neg ? -INT64_MAX : INT64_MAX);
    }

    /* Hex literal: 0x.. */
    if (p->pos[0] == '0' && p->pos[1] == 'x') {
        p->pos += 2;
        uint64_t v;
        size_t n = ray_parse_u64_hex(p->pos, SIZE_MAX, &v);
        if (n == 0) return ray_error("parse", "a hex literal needs digits after 0x");
        p->pos += n;
        out->byte_out_of_range = is_neg || v > UINT8_MAX;
        LIT_INT(-RAY_U8, (uint8_t)v);
    }

    /* Null literal: 0N{h,i,d,t,p,l,f,e,g} or bare 0N (defaults to i64 null). */
    if (!is_neg && p->pos[0] == '0' && p->pos[1] == 'N') {
        switch (p->pos[2]) {
        case 'h': p->pos += 3; LIT_TNULL(-RAY_I16);
        case 'i': p->pos += 3; LIT_TNULL(-RAY_I32);
        case 'd': p->pos += 3; LIT_TNULL(-RAY_DATE);
        case 't': p->pos += 3; LIT_TNULL(-RAY_TIME);
        case 'p': p->pos += 3; LIT_TNULL(-RAY_TIMESTAMP);
        case 'n': p->pos += 3; LIT_TNULL(-RAY_TIMESPAN);
        case 'l': p->pos += 3; LIT_TNULL(-RAY_I64);
        case 'f': p->pos += 3; LIT_TNULL(-RAY_F64);
        case 'e': p->pos += 3; LIT_TNULL(-RAY_F32);
        case 'g': p->pos += 3; LIT_TNULL(-RAY_GUID);
        /* SYM has no typed null and no `0Ns` literal.  The empty symbol
         * (sym 0) is written `'` (parse_symbol below). */
        }
        /* Bare 0N: only if the next char is not an identifier continuation
         * (letter/digit/underscore), else fall through to plain number. */
        char c2 = p->pos[2];
        if (!((c2 >= 'a' && c2 <= 'z') || (c2 >= 'A' && c2 <= 'Z') ||
              (c2 >= '0' && c2 <= '9') || c2 == '_')) {
            p->pos += 2;
            LIT_NULL(-RAY_I64);
        }
    }

    /* Scan digits */
    const char *dstart = p->pos;
    while (*p->pos >= '0' && *p->pos <= '9') p->pos++;
    int ndigits = (int)(p->pos - dstart);
    if (*p->pos == 'D') {
        size_t consumed;
        int64_t ns;
        if (!ray_parse_timespan(start, &consumed, &ns))
            return ray_error("domain", "parse: invalid or out-of-range timespan");
        p->pos = start + consumed;
        LIT_INT(-RAY_TIMESPAN, ns);
    }


    /* Date/Timestamp: YYYY.MM.DD or YYYY.MM.DDDhh:mm:ss.nnnnnnnnn */
    if (ndigits == 4 && !is_neg && *p->pos == '.' &&
        p->pos[1] >= '0' && p->pos[1] <= '9' &&
        p->pos[2] >= '0' && p->pos[2] <= '9' &&
        p->pos[3] == '.') {
        int year = (int)ray_parse_4_digits(dstart);
        p->pos++; /* skip first '.' */
        int month = (p->pos[0] - '0') * 10 + (p->pos[1] - '0');
        p->pos += 2;
        if (*p->pos != '.') { p->pos = start; goto plain_number; }
        p->pos++; /* skip second '.' */
        if (!(p->pos[0] >= '0' && p->pos[0] <= '9' &&
              p->pos[1] >= '0' && p->pos[1] <= '9')) {
            p->pos = start; goto plain_number;
        }
        int day = (p->pos[0] - '0') * 10 + (p->pos[1] - '0');
        p->pos += 2;

        /* Two ASCII digits admit month/day up to 99; reject anything
         * outside the calendar range before encoding.  ymd_to_date is
         * closed-form (days_from_civil) and clamps the March-based month
         * index (month - 3, or month + 9 for Jan/Feb) to 0..11.  An
         * out-of-range month therefore does not fail: it spills into the
         * following year (2024.13.03 -> 2025.01.03), and from month 15 up
         * the mp > 11 clamp pins it to February of the following year
         * (2024.81.03 -> 2025.02.03); below month -9 the mp < 0 clamp pins
         * it to March of the previous year.  Keep this
         * check so such literals are a parse error instead. */
        if (month < 1 || month > 12 || day < 1 || day > 31)
            return ray_error("parse", "invalid date %04d.%02d.%02d: month must be 1-12, day 1-31", year, month, day);

        int32_t days = ymd_to_date(year, month, day);

        /* Check for timestamp separator 'D' */
        if (*p->pos == 'D') {
            p->pos++; /* skip D */
            /* Parse HH:MM:SS.nnnnnnnnn.  Each malformed arm names what it
             * expected: the field checks previously all returned an empty
             * `parse` error, so a mistyped timestamp gave a bare "error:
             * parse" with no position or reason. */
            if (!(p->pos[0] >= '0' && p->pos[0] <= '9' &&
                  p->pos[1] >= '0' && p->pos[1] <= '9'))
                return ray_error("parse", "timestamp literal: expected two digits for the hour after 'D'");
            int hh = (p->pos[0] - '0') * 10 + (p->pos[1] - '0'); p->pos += 2;
            if (*p->pos != ':') return ray_error("parse", "timestamp literal: expected ':' after the hour");
            p->pos++;
            /* Each field must be two ASCII digits.  The minute/second reads
             * previously trusted p->pos[0..1] without checking, so a
             * truncated timestamp (e.g. "...D15:41:") read past the end of
             * the source buffer.  The digit test also stops at the NUL
             * terminator, so it doubles as the bounds check. */
            if (!(p->pos[0] >= '0' && p->pos[0] <= '9' && p->pos[1] >= '0' && p->pos[1] <= '9'))
                return ray_error("parse", "timestamp literal: expected two digits for the minute");
            int mi = (p->pos[0] - '0') * 10 + (p->pos[1] - '0'); p->pos += 2;
            if (*p->pos != ':') return ray_error("parse", "timestamp literal: expected ':' after the minute");
            p->pos++;
            if (!(p->pos[0] >= '0' && p->pos[0] <= '9' && p->pos[1] >= '0' && p->pos[1] <= '9'))
                return ray_error("parse", "timestamp literal: expected two digits for the second");
            int ss = (p->pos[0] - '0') * 10 + (p->pos[1] - '0'); p->pos += 2;
            /* The fractional second is required, as the suite pins; name it. */
            if (*p->pos != '.')
                return ray_error("parse", "timestamp literal: expected '.' and fractional seconds after the second");
            p->pos++;
            if (hh > 23 || mi > 59 || ss > 59)
                return ray_error("parse", "invalid time %02d:%02d:%02d", hh, mi, ss);
            /* Parse fractional seconds (up to 9 digits for nanoseconds) */
            const char* fstart = p->pos;
            while (*p->pos >= '0' && *p->pos <= '9') p->pos++;
            int flen = (int)(p->pos - fstart);
            uint64_t nanos = 0;
            for (int i = 0; i < flen && i < 9; i++)
                nanos = nanos * 10 + (uint64_t)(fstart[i] - '0');
            /* Pad to 9 digits */
            for (int i = flen; i < 9; i++) nanos *= 10;

            /* A nanosecond timestamp only spans roughly ±292 years around
             * the epoch before the day count overflows int64; reject years
             * outside that window instead of computing UB. */
            if (days > INT64_MAX / PARSE_NSECS_IN_DAY || days < INT64_MIN / PARSE_NSECS_IN_DAY)
                return ray_error("parse", "timestamp year out of representable range");
            int64_t day_ns = (int64_t)days * PARSE_NSECS_IN_DAY;
            int64_t time_ns = ((int64_t)hh * 3600 + mi * 60 + ss) * 1000000000LL + (int64_t)nanos;
            LIT_INT(-RAY_TIMESTAMP, day_ns + time_ns);
        }

        LIT_INT(-RAY_DATE, days);
    }

    /* Time literal: HH:MM:SS.mmm (detected by colon after 2 digits from digit-start) */
    if (ndigits == 2 && *p->pos == ':') {
        p->pos = start; /* reset — let try_parse_time handle sign */
        int32_t ms;
        const char* end = try_parse_time(start, &ms);
        if (end) { p->pos = end; LIT_INT(-RAY_TIME, ms); }
        /* Not a valid time — fall through to regular number parsing */
        p->pos = start;
        if (is_neg) p->pos++;
        while (*p->pos >= '0' && *p->pos <= '9') p->pos++;
    }

plain_number:;
    /* At this point p->pos is past the digits. Check for float */
    int is_float = 0;
    if (*p->pos == '.' && p->pos[1] >= '0' && p->pos[1] <= '9') {
        is_float = 1;
        p->pos++;
        while (*p->pos >= '0' && *p->pos <= '9') p->pos++;
    }
    if (*p->pos == 'e' || *p->pos == 'E') {
        /* A trailing lowercase e is the F32 suffix; an exponent must
         * have digits (optionally after a sign). */
        const char *exp = p->pos + 1;
        if (*exp == '+' || *exp == '-') exp++;
        if (*exp >= '0' && *exp <= '9') {
            is_float = 1;
            p->pos = exp;
            while (*p->pos >= '0' && *p->pos <= '9') p->pos++;
        }
    }

    size_t span = (size_t)(p->pos - start);

    int is_f32 = (*p->pos == 'e');
    if (is_f32) { p->pos++; out->suffixed = true; }
    if (is_float || is_f32) {
        double v = 0.0;
        if (ray_parse_f64(start, span, &v) == 0)
            return ray_error("parse", "invalid float literal '%.*s'", (int)(span > 40 ? 40 : span), start);
        out->nonfinite = !isfinite(v) || (is_f32 && fabs(v) >= 0x1.ffffffp127);
        if (is_f32) { out->type = -RAY_F32; out->f = (double)ray_cast_f64_to_f32_null(v); }
        else        { out->type = -RAY_F64; out->f = v; }
        return NULL;
    }

    /* Integer parse — overflow signalled by `n == 0` (digits present but
     * value didn't fit int64).  Promote to f64 in that case, matching the
     * historical strtoll/ERANGE → strtod behavior. */
    int64_t v = 0;
    size_t n = ray_parse_i64(start, span, &v);
    if (n == 0) {
        double fv = 0.0;
        if (ray_parse_f64(start, span, &fv) == 0)
            return ray_error("parse", "invalid number literal '%.*s'", (int)(span > 40 ? 40 : span), start);
        out->type = -RAY_F64; out->f = fv;
        out->widened = true;
        out->nonfinite = !isfinite(fv);
        return NULL;
    }

    /* Type suffix: h (i16), i (i32) */
    if (*p->pos == 'h') {
        p->pos++;
        out->suffixed = true;
        if (v < -32767 || v > 32767) return ray_error("domain", "parse: i16 literal out of range [-32767,32767], got %lld", (long long)v);
        LIT_INT(-RAY_I16, v);
    }
    if (*p->pos == 'i') {
        p->pos++;
        out->suffixed = true;
        if (v < -2147483647LL || v > 2147483647LL) return ray_error("domain", "parse: i32 literal out of range [-2147483647,2147483647], got %lld", (long long)v);
        LIT_INT(-RAY_I32, v);
    }

    LIT_INT(-RAY_I64, v);
}

/* A literal's boxed atom, as the parser builds it. */
static ray_t* lit_atom(const ray_scalar_lit_t *l) {
    if (l->null) return ray_typed_null(l->type);
    switch (l->type) {
    case -RAY_U8:        return ray_u8((uint8_t)l->i);
    case -RAY_I16:       return ray_i16((int16_t)l->i);
    case -RAY_I32:       return ray_i32((int32_t)l->i);
    case -RAY_I64:       return ray_i64(l->i);
    case -RAY_F32:       return ray_f32((float)l->f);
    case -RAY_F64:       return ray_f64(l->f);
    case -RAY_DATE:      return ray_date((int32_t)l->i);
    case -RAY_TIME:      return ray_time((int32_t)l->i);
    case -RAY_TIMESTAMP: return ray_timestamp(l->i);
    case -RAY_TIMESPAN:  return ray_timespan(l->i);
    default:             return ray_error("parse", "literal of an unsupported type");
    }
}

static ray_t* parse_number(ray_parser_t *p) {
    ray_scalar_lit_t lit;
    ray_t* err = scan_number(p, &lit);
    if (err) return err;
    /* 0N and 0Nl build the same atom; only 0Nl names a type that conflicts
     * with a vector's final suffix. */
    if (lit.type == -RAY_I64 && (lit.null ? lit.suffixed : lit.i == INT64_MIN))
        p->nul_l = lit.null ? NUL_L : NUL_MIN;
    return lit_atom(&lit);
}

ray_t* ray_parse_scalar_literal(const char** pos, ray_scalar_lit_t* out) {
    ray_parser_t p = { .src = *pos, .pos = *pos, .line = 0, .col = 0, .nfo = NULL };
    ray_t* err = scan_number(&p, out);
    if (!err) *pos = p.pos;
    return err;
}

/* ── String parsing with escape sequence decoding ── */
static ray_t* parse_string(ray_parser_t *p) {
    p->pos++; /* skip opening " */
    const char *start = p->pos;

    /* First pass: scan for closing " and check for escapes */
    bool has_escape = false;
    const char *scan = p->pos;
    while (*scan && *scan != '"') {
        if (*scan == '\\' && scan[1]) { has_escape = true; scan++; }
        scan++;
    }
    size_t raw_len = (size_t)(scan - start);
    if (*scan != '"') {
        p->pos = scan;   /* where the input ended: the position the error names */
        return ray_error("parse", "unterminated string (opened at byte %lld): expected a closing '\"'",
                         (long long)(start - 1 - p->src));
    }
    scan++;
    p->pos = scan;

    if (!has_escape) return ray_str(start, raw_len);

    /* Escapes cannot expand past the raw literal length.  Keep the buffer
     * proportional to the input so a long printed string still reads back. */
    ray_t* decoded = ray_alloc(raw_len);
    if (!decoded || RAY_IS_ERR(decoded)) return decoded ? decoded : ray_error("oom", NULL);
    char* buf = (char*)ray_data(decoded);
    size_t out = 0;
    const char *r = start;
    const char *end = start + raw_len;
    while (r < end) {
        if (*r == '\\' && r + 1 < end) {
            r++;
            switch (*r) {
            case 'n':  buf[out++] = '\n'; r++; break;
            case 't':  buf[out++] = '\t'; r++; break;
            case 'r':  buf[out++] = '\r'; r++; break;
            case '\\': buf[out++] = '\\'; r++; break;
            case '"':  buf[out++] = '"';  r++; break;
            case '0': case '1': case '2': case '3':
            case '4': case '5': case '6': case '7': {
                /* Octal escape: \OOO (1-3 digits) */
                char ch = (char)(*r - '0'); r++;
                if (r < end && *r >= '0' && *r <= '7') {
                    ch = (char)((ch << 3) | (*r - '0')); r++;
                    if (r < end && *r >= '0' && *r <= '7') {
                        ch = (char)((ch << 3) | (*r - '0')); r++;
                    }
                }
                buf[out++] = ch;
                break;
            }
            default:   buf[out++] = '\\'; buf[out++] = *r; r++; break;
            }
        } else {
            buf[out++] = *r++;
        }
    }
    ray_t* result = ray_str(buf, out);
    ray_free(decoded);
    return result;
}

/* ── Symbol/char parsing: 'name or 'a' ── */
static ray_t* parse_symbol(ray_parser_t *p) {
    p->pos++; /* skip ' */
    const char *start = p->pos;

    /* Empty symbol (bare tick at end or before terminator) — the
     * canonical empty SYM is sym 0 (reserved by ray_sym_init), not
     * a typed null.  SYM columns are no-null by design. */
    if (*p->pos == 0 || *p->pos == ' ' || *p->pos == '\t' || *p->pos == '\n' ||
        *p->pos == ')' || *p->pos == ']' || *p->pos == '}') {
        ray_t* s = ray_sym(0);
        if (!RAY_IS_ERR(s)) s->attrs |= ATTR_QUOTED;   /* bare ' is a literal symbol */
        return s;
    }

    /* Char literal: 'X' or '\n' etc. */
    if (*p->pos == '\\') {
        /* Escape sequence char literal */
        const char *esc = p->pos + 1;
        char ch;
        int esc_len = 1;
        switch (*esc) {
        case 'n':  ch = '\n'; break;
        case 'r':  ch = '\r'; break;
        case 't':  ch = '\t'; break;
        case '\\': ch = '\\'; break;
        case '\'': ch = '\''; break;
        case '0': case '1': case '2': case '3':
        case '4': case '5': case '6': case '7': {
            /* Octal escape: \OOO */
            ch = (char)(*esc - '0');
            if (esc[1] >= '0' && esc[1] <= '7') {
                ch = (char)((ch << 3) | (esc[1] - '0'));
                if (esc[2] >= '0' && esc[2] <= '7') {
                    ch = (char)((ch << 3) | (esc[2] - '0'));
                    esc_len = 3;
                } else {
                    esc_len = 2;
                }
            }
            break;
        }
        default: ch = *esc; break;
        }
        /* A backslash at end of input has no escaped char (`*esc` is the
         * NUL terminator); reading esc[esc_len] would run past the buffer.
         * Only look for the closing quote when there is a real escape. */
        if (*esc != '\0' && esc[esc_len] == '\'') {
            /* Closing quote found — it's a char literal */
            p->pos = esc + esc_len + 1;
            return ray_str(&ch, 1);
        }
        /* Not a char literal — fall through to symbol parsing */
    } else if (start[1] == '\'') {
        /* Simple char literal like 'a' */
        char ch = *start;
        p->pos = start + 2; /* skip char + closing quote */
        return ray_str(&ch, 1);
    }

    /* Regular symbol */
    while (PA(*p->pos) == PA_ALPHA || PA(*p->pos) == PA_DIGIT
           || *p->pos == '_' || *p->pos == '.' || *p->pos == '-')
        p->pos++;
    size_t len = (size_t)(p->pos - start);
    int64_t id = (len == 0) ? 0 : ray_sym_intern(start, len);  /* empty symbol — sym 0 */
    ray_t* s = ray_sym(id);
    if (!RAY_IS_ERR(s)) s->attrs |= ATTR_QUOTED;   /* 'x is a literal symbol */
    return s;
}

/* ── Name parsing ── */
static ray_t* parse_name(ray_parser_t *p) {
    const char *start = p->pos;
    /* Name chars: alpha, digit, _, ., -, !, ?, +, *, /, %, <, >, =, & */
    while (PA(*p->pos) == PA_ALPHA || PA(*p->pos) == PA_DIGIT
           || *p->pos == '_' || *p->pos == '.' || *p->pos == '-'
           || *p->pos == '!' || *p->pos == '?' || *p->pos == '+'
           || *p->pos == '*' || *p->pos == '/' || *p->pos == '%'
           || *p->pos == '<' || *p->pos == '>' || *p->pos == '='
           || *p->pos == '&' || *p->pos == '|')
        p->pos++;
    size_t len = (size_t)(p->pos - start);
    if (len == 0) return ray_error("parse", "expected a name");

    /* Check for true/false */
    if (len == 4 && memcmp(start, "true", 4) == 0)  return ray_bool(true);
    if (len == 5 && memcmp(start, "false", 5) == 0) return ray_bool(false);
    /* null is handled as a name that resolves to NULL at eval time */

    /* Return as name symbol — a bare identifier is a name reference:
     * the unflagged default (ATTR_QUOTED CLEAR). */
    int64_t id = ray_sym_intern_runtime(start, len);
    ray_t* s = ray_sym(id);
    return s;
}

/* [1 2 3h]: the final element's h, i or e suffix types the whole vector
 * (#912).  Each earlier element is of that type (a suffixed literal or its
 * typed null), an unsuffixed integer or float, or bare 0N; any other element,
 * 0Nl and 0Nf included, conflicts.  Under h and i an integer must fit and a
 * float literal is an error; under e every element narrows as the F32 cast
 * does.  `nul_at` is the first element that held a 0Nl or the I64 minimum
 * (-1 for none), and `nul_kind` says which: either atom is that of 0N. */
static ray_t* vec_by_suffix(ray_t** e, int32_t n, int8_t vt, int32_t nul_at, uint8_t nul_kind) {
    char sfx = vt == RAY_I16 ? 'h' : vt == RAY_I32 ? 'i' : 'e';
    int64_t lim = vt == RAY_I16 ? 32767 : 2147483647LL;
    ray_t* vec = ray_vec_new(vt, n);
    if (RAY_IS_ERR(vec)) return vec;
    vec->len = n;
    int16_t* h = (int16_t*)ray_data(vec);
    int32_t* w = (int32_t*)ray_data(vec);
    float*   f = (float*)ray_data(vec);
    for (int32_t i = 0; i < n; i++) {
        ray_t* a = e[i];
        bool null = RAY_ATOM_IS_NULL(a);
        if (a->type == -vt) {
            if (null)              ray_vec_set_null(vec, i, true);
            else if (vt == RAY_I16) h[i] = a->i16;
            else if (vt == RAY_I32) w[i] = a->i32;
            else                    f[i] = (float)a->f64;   /* F32 atoms keep the f64 slot */
            continue;
        }
        if (a->type == -RAY_I64 && !(null && i == nul_at)) {
            if (null) { ray_vec_set_null(vec, i, true); continue; }
            int64_t v = a->i64;
            if (vt == RAY_F32) { f[i] = (float)v; continue; }
            if (v < -lim || v > lim) {
                ray_free(vec);
                return ray_error("domain", "parse: vector element %d out of range for suffix '%c' [%lld,%lld], got %lld",
                                 i, sfx, (long long)-lim, (long long)lim, (long long)v);
            }
            if (vt == RAY_I16) h[i] = (int16_t)v; else w[i] = (int32_t)v;
            continue;
        }
        if (a->type == -RAY_F64 && !null) {
            if (vt == RAY_F32) { f[i] = ray_cast_f64_to_f32_null(a->f64); continue; }
            ray_free(vec);
            if (fabs(a->f64) >= 0x1p63)
                return ray_error("domain", "parse: vector element %d out of range for suffix '%c'", i, sfx);
            return ray_error("domain", "parse: vector element %d is a float literal; suffix '%c' needs integers", i, sfx);
        }
        ray_free(vec);
        if (i == nul_at && nul_kind == NUL_MIN)
            return ray_error("domain", "parse: vector element %d out of range for suffix '%c'", i, sfx);
        int8_t t = a->type < 0 ? (int8_t)-a->type : a->type;
        return ray_error("domain", "parse: vector element %d (%s) conflicts with suffix '%c'",
                         i, null && a->type < 0 ? ray_fmt_null_literal(t) : ray_type_name(t), sfx);
    }
    return vec;
}

/* ── Vector literal: [1 2 3] ── */
static ray_t* parse_vector(ray_parser_t *p) {
    const char *open = p->pos;
    advance(p, 1); /* skip [ */

    /* Keep the temporary array on the heap: nested vectors recurse into
     * parse_expr.  Grow it with the literal instead of limiting a printed
     * vector to 4096 elements. */
    int32_t cap = 64;
    ray_t* elems_buf = ray_alloc((size_t)cap * sizeof(ray_t*));
    if (!elems_buf || RAY_IS_ERR(elems_buf)) return elems_buf ? elems_buf : ray_error("oom", NULL);
    ray_t** elems = (ray_t**)ray_data(elems_buf);
    int32_t count = 0;

    skip_ws_and_comments(p);
    int32_t nul_at = -1;     /* the first element holding a 0Nl or the I64 minimum */
    uint8_t nul_kind = 0;
    p->nul_l = 0;
    while (*p->pos && *p->pos != ']') {
        if (count == cap) {
            if (cap > INT32_MAX / 2) {
                for (int32_t i = 0; i < count; i++) ray_release(elems[i]);
                ray_free(elems_buf);
                return ray_error("limit", "vector literal exceeds supported length");
            }
            int32_t next_cap = cap * 2;
            ray_t* grown = ray_alloc((size_t)next_cap * sizeof(ray_t*));
            if (!grown || RAY_IS_ERR(grown)) {
                for (int32_t i = 0; i < count; i++) ray_release(elems[i]);
                ray_free(elems_buf);
                return grown ? grown : ray_error("oom", NULL);
            }
            memcpy(ray_data(grown), elems, (size_t)count * sizeof(ray_t*));
            ray_free(elems_buf);
            elems_buf = grown;
            elems = (ray_t**)ray_data(elems_buf);
            cap = next_cap;
        }
        ray_t* elem = parse_expr(p);
        if (RAY_IS_ERR(elem)) {
            for (int32_t i = 0; i < count; i++) ray_release(elems[i]);
            ray_free(elems_buf);
            return elem;
        }
        if (RAY_UNLIKELY(p->nul_l)) {
            if (nul_at < 0) { nul_at = count; nul_kind = p->nul_l; }
            p->nul_l = 0;
        }
        elems[count++] = elem;
        skip_ws_and_comments(p);
    }
    if (*p->pos != ']') {
        for (int32_t i = 0; i < count; i++) ray_release(elems[i]);
        ray_free(elems_buf);
        return ray_error("parse", "unterminated vector (opened at byte %lld): expected ']'",
                         (long long)(open - p->src));
    }
    advance(p, 1); /* skip ] */

    if (count == 0) {
        /* Empty vector -> empty i64 vector */
        ray_free(elems_buf);
        return ray_vec_new(RAY_I64, 0);
    }

    /* Determine element types.
     * Name references (the unflagged default, ATTR_QUOTED clear) must stay
     * as boxed atoms because the evaluator, compiler, and fn-builder
     * dereference them as ray_t*. */
    int8_t first_type = elems[0]->type;
    bool homogeneous = true;
    bool has_non_atom = false;
    bool has_float = (first_type == -RAY_F64);
    bool has_int   = (first_type == -RAY_I64);
    bool all_numeric = (first_type == -RAY_I64 || first_type == -RAY_F64);

    for (int32_t i = 0; i < count; i++) {
        /* Inside [...], names are symbol literals, not variable references */
        int8_t t = elems[i]->type;
        if (t >= 0) has_non_atom = true;
        if (t == -RAY_SYM) {
            elems[i]->attrs |= ATTR_QUOTED;   /* names inside [...] are literal symbols */
        }
        if (i == 0) continue;
        if (t != first_type) homogeneous = false;
        if (t == -RAY_F64)      has_float = true;
        else if (t == -RAY_I64) has_int = true;
        if (t != -RAY_I64 && t != -RAY_F64) all_numeric = false;
    }

    if (has_non_atom) goto boxed_list;

    /* All same atom type -> typed vector */
    if (homogeneous && first_type < 0) {
        int8_t vec_type = -first_type;
        ray_t* vec = ray_vec_new(vec_type, count);
        if (RAY_IS_ERR(vec)) {
            for (int32_t i = 0; i < count; i++) ray_release(elems[i]);
            ray_free(elems_buf);
            return vec;
        }
        switch (vec_type) {
            case RAY_TIMESPAN: case RAY_I64: case RAY_TIMESTAMP: {
                int64_t* d = (int64_t*)ray_data(vec);
                for (int32_t i = 0; i < count; i++) d[i] = elems[i]->i64;
                break;
            }
            case RAY_F64: {
                double* d = (double*)ray_data(vec);
                for (int32_t i = 0; i < count; i++) d[i] = elems[i]->f64;
                break;
            }
            case RAY_F32: {
                /* F32 atoms keep their value in the f64 slot (ray_f32). */
                float* d = (float*)ray_data(vec);
                for (int32_t i = 0; i < count; i++) d[i] = (float)elems[i]->f64;
                break;
            }
            case RAY_GUID: {
                /* A GUID atom's 16 bytes live in its obj U8 buffer. */
                uint8_t* d = (uint8_t*)ray_data(vec);
                for (int32_t i = 0; i < count; i++)
                    memcpy(d + (size_t)i * 16, ray_data(elems[i]->obj), 16);
                break;
            }
            case RAY_I32: case RAY_DATE: case RAY_TIME: {
                int32_t* d = (int32_t*)ray_data(vec);
                for (int32_t i = 0; i < count; i++) d[i] = elems[i]->i32;
                break;
            }
            case RAY_I16: {
                int16_t* d = (int16_t*)ray_data(vec);
                for (int32_t i = 0; i < count; i++) d[i] = elems[i]->i16;
                break;
            }
            case RAY_BOOL: {
                bool* d = (bool*)ray_data(vec);
                for (int32_t i = 0; i < count; i++) d[i] = elems[i]->b8;
                break;
            }
            case RAY_SYM: {
                int64_t* d = (int64_t*)ray_data(vec);
                for (int32_t i = 0; i < count; i++) d[i] = elems[i]->i64;
                break;
            }
            case RAY_U8: {
                uint8_t* d = (uint8_t*)ray_data(vec);
                for (int32_t i = 0; i < count; i++) d[i] = elems[i]->u8;
                break;
            }
            case RAY_STR: {
                /* String vectors use ray_str_vec_append */
                ray_t* svec = ray_vec_new(RAY_STR, count);
                if (RAY_IS_ERR(svec)) {
                    ray_free(vec);
                    for (int32_t i = 0; i < count; i++) ray_release(elems[i]);
                    ray_free(elems_buf);
                    return svec;
                }
                for (int32_t i = 0; i < count; i++) {
                    const char* s = ray_str_ptr(elems[i]);
                    size_t slen = ray_str_len(elems[i]);
                    svec = ray_str_vec_append_take(svec, s, slen);
                    if (RAY_IS_ERR(svec)) {
                        for (int32_t j = 0; j < count; j++) ray_release(elems[j]);
                        ray_free(vec);
                        ray_free(elems_buf);
                        return svec;
                    }
                }
                ray_free(vec);
                for (int32_t i = 0; i < count; i++) ray_release(elems[i]);
                ray_free(elems_buf);
                return svec;
            }
            default: ray_free(vec); goto boxed_list;
        }
        vec->len = count;
        for (int32_t i = 0; i < count; i++) {
            if (RAY_ATOM_IS_NULL(elems[i]))
                ray_vec_set_null(vec, i, true);
            ray_release(elems[i]);
        }
        ray_free(elems_buf);
        return vec;
    }

    /* [1 2 3h]: a final h, i or e suffix types the whole vector. */
    int8_t last_type = elems[count - 1]->type;
    if (last_type == -RAY_I16 || last_type == -RAY_I32 || last_type == -RAY_F32) {
        ray_t* vec = vec_by_suffix(elems, count, (int8_t)-last_type, nul_at, nul_kind);
        for (int32_t i = 0; i < count; i++) ray_release(elems[i]);
        ray_free(elems_buf);
        return vec;
    }

    /* Mixed int/float -> promote to f64 */
    if (has_float && has_int && all_numeric) {
        ray_t* vec = ray_vec_new(RAY_F64, count);
        if (RAY_IS_ERR(vec)) {
            for (int32_t i = 0; i < count; i++) ray_release(elems[i]);
            ray_free(elems_buf);
            return vec;
        }
        double* d = (double*)ray_data(vec);
        for (int32_t i = 0; i < count; i++) {
            d[i] = (elems[i]->type == -RAY_F64) ? elems[i]->f64
                                                 : (double)elems[i]->i64;
        }
        vec->len = count;
        for (int32_t i = 0; i < count; i++) {
            if (RAY_ATOM_IS_NULL(elems[i])) {
                ray_vec_set_null(vec, i, true);
                /* A non-F64 typed null (0Nl/0Ni/0Nh) carries i64 = 0, so
                 * the cast above wrote 0.0 to the slot.  Overwrite with
                 * NULL_F64 so raw-payload consumers see NaN.  Null F64
                 * atoms already carry NULL_F64 from ray_typed_null. */
                d[i] = NULL_F64;
            }
            ray_release(elems[i]);
        }
        ray_free(elems_buf);
        return vec;
    }

boxed_list:;
    /* Mixed types in vector literal — domain error */
    for (int32_t i = 0; i < count; i++) ray_release(elems[i]);
    ray_free(elems_buf);
    if (has_non_atom)
        return ray_error("domain", "parse: vector literal holds unevaluated atoms only; use (list ...) or (enlist ...) for expressions or nested values");
    return ray_error("domain", "parse: vector literal mixes incompatible element types");
}

/* ── Dict literal: {key: val key: val ...} ──
 *
 * Builds a RAY_DICT block holding [keys, vals].
 * Keys are emitted as a RAY_SYM vector when every key is a bareword sym
 * literal, as a RAY_STR vector when every key is a quoted string literal,
 * or as a heterogeneous RAY_LIST otherwise.  Values stay unevaluated in
 * a RAY_LIST so dict literals remain self-evaluating (the (dict ...)
 * builtin evaluates them on demand).
 */
static ray_t* parse_dict(ray_parser_t *p) {
    const char *open = p->pos;
    advance(p, 1); /* skip { */

    /* Build keys+vals as a generic RAY_LIST of atoms first; then narrow
     * keys to a typed vector if homogeneous.  16 entries cover every
     * realistic dict literal — heterogeneous spillover stays as LIST. */
    ray_t* key_list = ray_list_new(8);
    if (RAY_IS_ERR(key_list)) return key_list;
    ray_t* vals = ray_list_new(8);
    if (RAY_IS_ERR(vals)) { ray_release(key_list); return vals; }

    bool all_sym = true;
    bool all_str = true;

    skip_ws_and_comments(p);
    while (*p->pos && *p->pos != '}') {
        ray_t* key_atom = NULL;
        if (*p->pos == '"') {
            const char *sk_before = p->pos;
            key_atom = parse_string(p);
            fixup_pos(p, sk_before);
            if (RAY_IS_ERR(key_atom)) { ray_release(key_list); ray_release(vals); return key_atom; }
            all_sym = false;
        } else {
            const char *kstart = p->pos;
            while (PA(*p->pos) == PA_ALPHA || PA(*p->pos) == PA_DIGIT
                   || *p->pos == '_' || *p->pos == '-')
                p->pos++;
            p->col += (int32_t)(p->pos - kstart);
            size_t klen = (size_t)(p->pos - kstart);
            if (klen == 0) { ray_release(key_list); ray_release(vals); return ray_error("parse", "dict: expected a key, a name or a string"); }
            int64_t kid = ray_sym_intern_runtime(kstart, klen);
            key_atom = ray_sym(kid);
            if (RAY_IS_ERR(key_atom)) { ray_release(key_list); ray_release(vals); return key_atom; }
            all_str = false;
        }

        skip_ws_and_comments(p);
        if (*p->pos != ':') { ray_release(key_atom); ray_release(key_list); ray_release(vals); return ray_error("parse", "dict: expected ':' after a key"); }
        advance(p, 1);
        skip_ws_and_comments(p);

        ray_t* val = parse_expr(p);
        if (RAY_IS_ERR(val)) { ray_release(key_atom); ray_release(key_list); ray_release(vals); return val; }

        key_list = ray_list_append_take(key_list, key_atom);
        ray_release(key_atom);
        if (RAY_IS_ERR(key_list)) { ray_release(vals); ray_release(val); return key_list; }

        vals = ray_list_append_take(vals, val);
        ray_release(val);
        if (RAY_IS_ERR(vals)) { ray_release(key_list); return vals; }

        skip_ws_and_comments(p);
    }
    if (*p->pos != '}') {
        ray_release(key_list); ray_release(vals);
        return ray_error("parse", "unterminated dict (opened at byte %lld): expected '}'",
                         (long long)(open - p->src));
    }
    advance(p, 1); /* skip } */

    /* Narrow keys to a typed vector when homogeneous. */
    int64_t n_pairs = key_list->len;
    ray_t** key_atoms = (ray_t**)ray_data(key_list);
    ray_t* keys;
    if (n_pairs > 0 && all_sym) {
        keys = ray_sym_vec_new(RAY_SYM_W64, n_pairs);
        if (RAY_IS_ERR(keys)) { ray_release(key_list); ray_release(vals); return keys; }
        for (int64_t i = 0; i < n_pairs; i++) {
            int64_t id = key_atoms[i]->i64;
            keys = ray_vec_append_take(keys, &id);
            if (RAY_IS_ERR(keys)) { ray_release(key_list); ray_release(vals); return keys; }
        }
        ray_release(key_list);
    } else if (n_pairs > 0 && all_str) {
        keys = ray_vec_new(RAY_STR, n_pairs);
        if (RAY_IS_ERR(keys)) { ray_release(key_list); ray_release(vals); return keys; }
        for (int64_t i = 0; i < n_pairs; i++) {
            keys = ray_str_vec_append_take(keys, ray_str_ptr(key_atoms[i]), ray_str_len(key_atoms[i]));
            if (RAY_IS_ERR(keys)) { ray_release(key_list); ray_release(vals); return keys; }
        }
        ray_release(key_list);
    } else {
        keys = key_list;  /* heterogeneous or empty — use the LIST as-is */
    }
    return ray_dict_new(keys, vals);
}

/* ── List (s-expression): (fn arg1 arg2 ...) ── */
/* ── times binding: the [name count] after a `times` head ──
 *
 * Not a vector literal: the count is an expression, so `[i (count qty)]`
 * or `[i 5]` would mix element types, and a bare name in it would read
 * as a symbol literal rather than a reference.  It parses instead into
 * the list (RAY_TIMES_BIND name count), whose head is a symbol no source
 * token can spell (it contains a space), so it is told apart from a
 * count expression however it was reached (see ray_times_binding). */
static ray_t* parse_times_binding(ray_parser_t *p) {
    int32_t sl = p->line, sc = p->col;
    advance(p, 1); /* skip [ */
    ray_t* list = ray_list_new(3);
    if (RAY_IS_ERR(list)) return list;
    ray_t* marker = ray_sym(ray_sym_intern(RAY_TIMES_BIND, sizeof(RAY_TIMES_BIND) - 1));
    if (RAY_IS_ERR(marker)) { ray_release(list); return marker; }
    list = ray_list_append_take(list, marker);
    ray_release(marker);
    if (RAY_IS_ERR(list)) return list;

    for (int i = 0; i < 2; i++) {
        skip_ws_and_comments(p);
        if (*p->pos == ']') {
            ray_release(list);
            return ray_error("parse", "times: binding must be [name count]");
        }
        ray_t* elem = parse_expr(p);
        if (RAY_IS_ERR(elem)) { ray_release(list); return elem; }
        if (i == 0 && (elem->type != -RAY_SYM || (elem->attrs & ATTR_QUOTED))) {
            ray_release(elem);
            ray_release(list);
            return ray_error("parse", "times: binding must be [name count], with a name first");
        }
        list = ray_list_append_take(list, elem);
        ray_release(elem);
        if (RAY_IS_ERR(list)) return list;
    }
    skip_ws_and_comments(p);
    if (*p->pos != ']') {
        ray_release(list);
        return ray_error("parse", "times: binding must be [name count]");
    }
    advance(p, 1); /* skip ] */
    nfo_record(p, list, sl, sc);
    return list;
}

static ray_t* parse_list(ray_parser_t *p) {
    const char *open = p->pos;
    advance(p, 1); /* skip ( */
    ray_t* list = ray_list_new(4);
    if (RAY_IS_ERR(list)) return list;

    skip_ws_and_comments(p);
    while (*p->pos && *p->pos != ')') {
        ray_t* elem;
        /* (times [i n] body...): a bracket right after a `times` head is
         * the index binding, not a vector literal. */
        if (list->len == 1 && *p->pos == '[') {
            ray_t* head = ((ray_t**)ray_data(list))[0];
            if (head->type == -RAY_SYM && !(head->attrs & ATTR_QUOTED) &&
                head->i64 == ray_sym_intern("times", 5))
                elem = parse_times_binding(p);
            else
                elem = parse_expr(p);
        } else {
            elem = parse_expr(p);
        }
        if (RAY_IS_ERR(elem)) { ray_release(list); return elem; }
        ray_t* grown = ray_list_append(list, elem);   /* a failed append leaves list */
        ray_release(elem);
        if (!grown || RAY_IS_ERR(grown)) { ray_release(list); return grown ? grown : ray_error("oom", NULL); }
        list = grown;
        skip_ws_and_comments(p);
    }
    if (*p->pos != ')') {
        ray_release(list);
        return ray_error("parse", "unterminated list (opened at byte %lld): expected ')'",
                         (long long)(open - p->src));
    }
    advance(p, 1); /* skip ) */
    return list;
}

/* ── Main expression dispatch ── */
static ray_t* parse_expr_inner(ray_parser_t *p);

/* Depth-guarded entry point.  Container literals recurse back here through
 * parse_expr, so a single ceiling check on the way in bounds the whole
 * recursive-descent stack; without it a pathological "[[[[..." input
 * overflows the C stack and crashes the process.  The count alone is not
 * enough where a level costs more (an unoptimized sanitizer build) or the
 * thread's stack is small, so the parse also stops at the thread's stack
 * reserve (ray_stack_short). */
/* Where a failed parse is reported (#1563): the start of the innermost
 * expression that failed, e.g. the `[` of a vector literal whose elements
 * do not mix.  Set once, by the deepest failure; the expressions around it
 * fail after it and leave it. */
static void parse_note_error_at(ray_parser_t *p, int32_t line, int32_t col,
                                const char *pos) {
    if (p->err_set) return;
    p->err_set = true;
    p->err_line = line;
    p->err_col = col;
    p->err_pos = pos;
}

static ray_t* parse_expr(ray_parser_t *p) {
    skip_ws_and_comments(p);
    int32_t sl = p->line, sc = p->col;
    const char *sp = p->pos;
    if (++p->depth > RAY_PARSE_MAX_DEPTH) {
        p->depth--;
        parse_note_error_at(p, sl, sc, sp);
        return ray_error("parse", "nesting too deep, limit %d", RAY_PARSE_MAX_DEPTH);
    }
    if (RAY_UNLIKELY((p->depth & 3) == 0 && ray_stack_short())) {   /* every fourth level */
        p->depth--;
        return ray_error("parse", "nesting too deep for this thread's stack");
    }
    ray_t* r = parse_expr_inner(p);
    p->depth--;
    if (RAY_IS_ERR(r)) parse_note_error_at(p, sl, sc, sp);
    return r;
}

static ray_t* parse_expr_inner(ray_parser_t *p) {
    skip_ws_and_comments(p);

    int32_t sl = p->line, sc = p->col;
    const char *before = p->pos;
    ray_t *result;
    bool leaf = true;   /* symbol / keyword / name / number: must end at a delimiter */

    switch (PA(*p->pos)) {
        case PA_END:    return ray_error("parse", "expected an expression, got the end of the input");
        case PA_DIGIT:  result = parse_number(p); break;
        case PA_MINUS:
            if (p->pos[1] >= '0' && p->pos[1] <= '9')
                result = parse_number(p);
            else
                result = parse_name(p);  /* standalone '-' or '-name' */
            break;
        case PA_ALPHA:  result = parse_name(p); break;
        case PA_STRING: result = parse_string(p); leaf = false; break;
        case PA_QUOTE:  result = parse_symbol(p); break;
        case PA_LPAREN: result = parse_list(p);   leaf = false; break;
        case PA_LBRACK: result = parse_vector(p); leaf = false; break;
        case PA_LBRACE: result = parse_dict(p);   leaf = false; break;
        case PA_RPAREN: return ray_error("parse", "unexpected ')' with no list open");
        case PA_RBRACK: return ray_error("parse", "unexpected ']' with no vector open");
        case PA_RBRACE: return ray_error("parse", "unexpected '}' with no dict open");
        case PA_COLON: {
            /* Keyword literal :name — parse as symbol (like 'name) */
            p->pos++;  /* skip : */
            const char *kstart = p->pos;
            while (PA(*p->pos) == PA_ALPHA || PA(*p->pos) == PA_DIGIT
                   || *p->pos == '_' || *p->pos == '.' || *p->pos == '-'
                   || *p->pos == '/' || *p->pos == '?')
                p->pos++;
            size_t klen = (size_t)(p->pos - kstart);
            if (klen == 0) { result = ray_error("parse", "empty keyword"); break; }
            int64_t kid = ray_sym_intern_runtime(kstart, klen);
            result = ray_sym(kid);
            if (!RAY_IS_ERR(result)) result->attrs |= ATTR_QUOTED;  /* :name is a literal symbol (like 'name) */
            break;
        }
        default:        result = parse_name(p); break;  /* operators like +, *, etc. */
    }

    /* A leaf token must not be glued to another: a quote, a colon, or a
     * name/number character directly after a symbol, keyword, name or
     * number is a parse error.  Without this, nothing separated adjacent
     * tokens, so `['a:1]` lexed as the symbol `a` followed by the keyword
     * symbol `:1` (a two-element vector printed as `[a 1]`), and `(+ 1'a)`
     * or `0Na` quietly became something other than what was written.
     * Brackets and strings stay self-delimiting on both sides: `fn[x]`,
     * `gds(take ..)`, `(f x)(g y)` and `(list "A""B")` are established
     * usage. */
    if (leaf && result && !RAY_IS_ERR(result)) {
        char c = *p->pos;
        bool glued = c == '\'' || c == ':' || PA(c) == PA_ALPHA || PA(c) == PA_DIGIT ||
                     c == '_' || c == '.' || c == '-' || c == '?' || c == '!';
        if (glued) {
            ray_release(result);
            fixup_pos(p, before);
            return ray_error("parse", "unexpected '%c' directly after a token; separate tokens with whitespace", c);
        }
    }

    /* Fixup line/col: leaf parsers advance pos without updating line/col.
     * Compound parsers (list/vector/dict) use advance() internally and
     * call skip_ws_and_comments, so their line/col is already accurate. */
    if (PA(*before) != PA_LPAREN && PA(*before) != PA_LBRACK && PA(*before) != PA_LBRACE)
        fixup_pos(p, before);
    nfo_record(p, result, sl, sc);
    return result;
}

/* ── Internal parse driver (shared by public APIs) ── */
static ray_t* parse_source(ray_parser_t *p) {
    /* A source with no expression at all.  The REPL skips a blank line and
     * load answers 0 for an empty file before calling the parser, so what
     * reaches it here is (parse "") or a source of whitespace and comments
     * only: a parse error, which says so (#1883). */
    skip_ws_and_comments(p);
    if (*p->pos == '\0')
        return ray_error("parse", "no expression: the source is empty or only whitespace and comments");
    ray_t* first = parse_expr(p);
    if (RAY_IS_ERR(first)) return first;

    /* Check if there are more expressions after the first */
    skip_ws_and_comments(p);
    if (*p->pos == '\0') return first;  /* single expression */

    /* Multiple expressions: collect into (do expr1 expr2 ...) */
    ray_t* exprs[256];
    int32_t count = 0;
    exprs[count++] = first;

    while (*p->pos) {
        if (count >= 256) {
            for (int32_t i = 0; i < count; i++) ray_release(exprs[i]);
            return ray_error("domain", "parse: too many top-level expressions, limit %d", 256);  /* too many top-level expressions */
        }
        ray_t* expr = parse_expr(p);
        if (RAY_IS_ERR(expr)) {
            for (int32_t i = 0; i < count; i++) ray_release(exprs[i]);
            return expr;
        }
        exprs[count++] = expr;
        skip_ws_and_comments(p);
    }

    /* Build (do expr1 expr2 ...) list */
    int32_t sl = p->line, sc = p->col;
    ray_t* do_list = ray_alloc((count + 1) * sizeof(ray_t*));
    if (!do_list) {
        for (int32_t i = 0; i < count; i++) ray_release(exprs[i]);
        return ray_error("oom", NULL);
    }
    do_list->type = RAY_LIST;
    do_list->len = 0;
    ray_t** elems = (ray_t**)ray_data(do_list);
    /* Build a name-reference atom for "do" so parsing is independent of runtime */
    ray_t* do_sym = ray_alloc(0);
    if (!do_sym) {
        ray_release(do_list);
        for (int32_t i = 0; i < count; i++) ray_release(exprs[i]);
        return ray_error("oom", NULL);
    }
    do_sym->type = -RAY_SYM;
    do_sym->attrs = 0;   /* the `do` head is a name reference that resolves to the do special form */
    do_sym->i64 = ray_sym_intern("do", 2);
    elems[0] = do_sym;
    for (int32_t i = 0; i < count; i++)
        elems[i + 1] = exprs[i];
    do_list->len = count + 1;
    nfo_record(p, do_list, sl, sc);
    return do_list;
}

/* ── Public API ── */
ray_t* ray_parse(const char* source) {
    return ray_parse_with_nfo(source, NULL);
}

/* A failed parse leaves one error trace frame at the position
 * parse_note_error_at kept (or where the parser stopped), named "parse",
 * so the REPL, a script file and load print it with the source snippet an
 * evaluation error has (#1563).  The text carries no nfo when it came from
 * the `parse` builtin: the frame then names it as ray_eval_str does.
 *
 * The frame carries the failing byte's offset, which the renderer locates
 * it by: the span's 16-bit fields saturate on a line longer than 65535
 * bytes or a source longer than 65535 lines, the offset does not.  Best
 * effort: if the frame cannot be built the parse error is returned as it
 * is; it owns its kind and message, and the thread's usage hint is put
 * back. */
static void parse_error_frame(ray_parser_t *p, const char* source, ray_t* nfo) {
    int32_t line = p->err_set ? p->err_line : p->line;
    int32_t col  = p->err_set ? p->err_col  : p->col;
    const char *at = p->err_set ? p->err_pos : p->pos;
    if (line < 0) line = 0;
    if (col < 0) col = 0;
    ray_span_t span;
    span.start_line = (uint16_t)(line > UINT16_MAX ? UINT16_MAX : line);
    span.start_col  = (uint16_t)(col >= UINT16_MAX ? UINT16_MAX - 1 : col);
    span.end_line   = span.start_line;
    span.end_col    = (uint16_t)(span.start_col + 1);   /* never id 0, which means "no span" */
    ray_t* own = NULL;
    if (!nfo) {
        const char* saved_usage = ray_error_usage();
        own = ray_nfo_create(RAY_NFO_REPL_NAME, strlen(RAY_NFO_REPL_NAME), source, strlen(source));
        if (!own || RAY_IS_ERR(own)) {
            ray_error_free(own);
            ray_error_usage_set(saved_usage);
            return;
        }
        nfo = own;
    }
    ray_error_frame_add(nfo, span, "parse", (int64_t)(at - source));
    if (own) ray_release(own);
}

/* Every parse error says what went wrong and where: `parse: <reason> at
 * byte N`, N the byte offset the parser stopped at, the convention
 * read-value uses (#1883).  The reason is the failing site's; an error of
 * another code (oom, limit, domain) is left as it is.  The thread's usage
 * hint is kept. */
static ray_t* parse_error_located(ray_t* err, const ray_parser_t* p) {
    const char* code = ray_err_code(err);
    if (!code || strcmp(code, "parse") != 0) return err;
    const char* msg = ray_err_msg(err);
    const char* saved_usage = ray_error_usage();
    ray_t* located = ray_error("parse", "parse: %s at byte %lld",
                               msg && *msg ? msg : "invalid source", (long long)(p->pos - p->src));
    ray_error_usage_set(saved_usage);
    if (!located || !RAY_IS_ERR(located) || located == RAY_OOM_OBJ) return err;
    ray_error_free(err);
    return located;
}

ray_t* ray_parse_with_nfo(const char* source, ray_t* nfo) {
    if (!source) return ray_error("parse", "parse: no source at byte 0");
    ray_parser_t p = {
        .src  = source,
        .pos  = source,
        .line = 0,
        .col  = 0,
        .nfo  = nfo
    };
    ray_t* r = parse_source(&p);
    if (RAY_IS_ERR(r)) {
        r = parse_error_located(r, &p);
        parse_error_frame(&p, source, nfo);
    }
    return r;
}

static ray_t* parse_forms(ray_parser_t *p) {
    skip_ws_and_comments(p);
    if (*p->pos == '\0')
        return ray_error("parse", "no expression: the source is empty or only whitespace and comments");
    ray_t* forms = ray_list_new(8);
    if (!forms || RAY_IS_ERR(forms)) return forms ? forms : ray_error("oom", NULL);

    while (*p->pos != '\0') {
        ray_t* expr = parse_expr(p);
        if (RAY_IS_ERR(expr)) {
            ray_release(forms);
            return expr;
        }
        ray_t* grown = ray_list_append(forms, expr);
        ray_release(expr);
        if (!grown || RAY_IS_ERR(grown)) {
            ray_release(forms);
            return grown ? grown : ray_error("oom", NULL);
        }
        forms = grown;
        skip_ws_and_comments(p);
    }
    return forms;
}

ray_t* ray_parse_forms_with_nfo(const char* source, ray_t* nfo) {
    if (!source) return ray_error("parse", "parse: no source at byte 0");
    ray_parser_t p = {
        .src  = source,
        .pos  = source,
        .line = 0,
        .col  = 0,
        .nfo  = nfo
    };
    ray_t* r = parse_forms(&p);
    if (RAY_IS_ERR(r)) {
        r = parse_error_located(r, &p);
        parse_error_frame(&p, source, nfo);
    }
    return r;
}
