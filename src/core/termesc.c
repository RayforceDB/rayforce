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

#include "core/termesc.h"
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>

/* The length of the well-formed UTF-8 sequence at c (2..4), or 0 when the
 * byte at c does not start one that ends before `end`: overlong forms,
 * surrogates and code points past U+10FFFF are not well formed. */
static size_t utf8_len(const unsigned char* c, const unsigned char* end) {
    unsigned char b = c[0];
    size_t n;
    unsigned char lo = 0x80, hi = 0xBF;   /* the second byte's range */
    if (b >= 0xC2 && b <= 0xDF) n = 2;
    else if (b >= 0xE0 && b <= 0xEF) {
        n = 3;
        if (b == 0xE0) lo = 0xA0;
        if (b == 0xED) hi = 0x9F;
    } else if (b >= 0xF0 && b <= 0xF4) {
        n = 4;
        if (b == 0xF0) lo = 0x90;
        if (b == 0xF4) hi = 0x8F;
    } else return 0;
    if ((size_t)(end - c) < n) return 0;
    if (c[1] < lo || c[1] > hi) return 0;
    for (size_t i = 2; i < n; i++)
        if ((c[i] & 0xC0) != 0x80) return 0;
    return n;
}

size_t ray_esc_unit(const char* cs, const char* end, bool keep_tab,
                    char out[RAY_ESC_UNIT_MAX], bool* escaped) {
    const unsigned char* c = (const unsigned char*)cs;
    unsigned char b = c[0];
    *escaped = false;
    if (b < 0x20 || b == 0x7f) {
        if (b == '\t' && keep_tab) return 1;
        *escaped = true;
        if (b == '\n') memcpy(out, "\\n", 3);
        else if (b == '\r') memcpy(out, "\\r", 3);
        else if (b == '\t') memcpy(out, "\\t", 3);
        else snprintf(out, RAY_ESC_UNIT_MAX, "\\%03o", (unsigned)b);
        return 1;
    }
    if (b < 0x80) return 1;
    size_t n = utf8_len(c, (const unsigned char*)end);
    if (n == 0) {
        /* A stray byte: on its own, the next one is looked at afresh. */
        *escaped = true;
        snprintf(out, RAY_ESC_UNIT_MAX, "\\%03o", (unsigned)b);
        return 1;
    }
    if (n == 2 && b == 0xC2 && c[1] <= 0x9F) {
        /* U+0080..U+009F: a C1 control, which a terminal may act on. */
        *escaped = true;
        snprintf(out, RAY_ESC_UNIT_MAX, "\\%03o\\%03o", (unsigned)b, (unsigned)c[1]);
        return 2;
    }
    return n;
}

void ray_esc_write(FILE* fp, const char* s, size_t n, bool keep_tab) {
    const char* end = s + n;
    const char* run = s;   /* the start of bytes that print as they are */
    for (const char* c = s; c < end; ) {
        char buf[RAY_ESC_UNIT_MAX];
        bool esc;
        size_t k = ray_esc_unit(c, end, keep_tab, buf, &esc);
        if (esc) {
            if (c > run) fwrite(run, 1, (size_t)(c - run), fp);
            fputs(buf, fp);
            run = c + k;
        }
        c += k;
    }
    if (end > run) fwrite(run, 1, (size_t)(end - run), fp);
}

void ray_esc_puts(FILE* fp, const char* s) {
    if (s) ray_esc_write(fp, s, strlen(s), false);
}

/* The bytes ray_esc_write writes for `n` bytes of `s`. */
static size_t esc_len(const char* s, size_t n) {
    size_t len = 0;
    for (const char* c = s; c < s + n; ) {
        char e[RAY_ESC_UNIT_MAX];
        bool esc;
        size_t k = ray_esc_unit(c, s + n, false, e, &esc);
        len += esc ? strlen(e) : k;
        c += k;
    }
    return len;
}

/* Whether every conversion in `fmt` is one ray_esc_fprintf takes:
 * %[flags][width][.precision][length]conv with flags from "-+ #0", a
 * width and a precision of digits or *, a length of hh, h, l, ll, z, j
 * or t before d i o u x X c (L before a floating conversion, none before
 * s and p), and %%.  Anything else (%n, a positional argument such as
 * %1$s, an unknown length or conversion, a format ending in %) is
 * refused whole, before any argument is read, so the argument list can
 * never fall out of step with the format. */
static bool esc_format_ok(const char* p) {
    for (; *p; p++) {
        if (*p != '%') continue;
        p++;
        if (*p == '%') continue;
        while (*p && strchr("-+ #0", *p)) p++;
        if (*p == '*') p++;
        else { const char* d = p; while (*p >= '0' && *p <= '9') p++; if (*p == '$' && p > d) return false; }
        if (*p == '.') { p++; if (*p == '*') p++; else while (*p >= '0' && *p <= '9') p++; }
        char len[3] = {0};
        size_t ln = 0;
        while (*p && strchr("hljztL", *p)) { if (ln == 2) return false; len[ln++] = *p++; }
        char conv = *p;
        if (!conv) return false;
        bool ints = strchr("diouxXc", conv) != NULL;
        bool flts = strchr("fFeEgGaA", conv) != NULL;
        if (!ints && !flts && conv != 's' && conv != 'p') return false;   /* %n and the rest */
        if (ln == 0) continue;
        if (ints && (strcmp(len, "h") == 0 || strcmp(len, "hh") == 0 || strcmp(len, "l") == 0 ||
                     strcmp(len, "ll") == 0 || strcmp(len, "z") == 0 || strcmp(len, "j") == 0 ||
                     strcmp(len, "t") == 0))
            continue;
        if (flts && strcmp(len, "L") == 0) continue;
        return false;
    }
    return true;
}

void ray_esc_fprintf(FILE* fp, const char* fmt, ...) {
    if (!esc_format_ok(fmt)) {
        /* A format this does not take: written as it stands, no argument
         * read (its text is the program's own, not from outside). */
        fputs(fmt, fp);
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    const char* p = fmt;
    while (*p) {
        if (*p != '%') {
            const char* q = strchr(p, '%');
            size_t n = q ? (size_t)(q - p) : strlen(p);
            fwrite(p, 1, n, fp);
            p += n;
            continue;
        }
        if (p[1] == '%') { fputc('%', fp); p += 2; continue; }
        /* One conversion: %[flags][width][.precision][length]conv, with
         * a * width or precision taken from the arguments and written
         * into the spec as a number. */
        char spec[64];
        size_t at = 0;
        spec[at++] = *p++;
        bool left = false;
        while (*p && strchr("-+ #0", *p)) { if (*p == '-') left = true; if (at < 40) spec[at++] = *p; p++; }
        int width = -1, prec = -1;
        if (*p == '*') { width = va_arg(ap, int); p++; if (width < 0) { left = true; width = -width; } }
        else if (*p >= '0' && *p <= '9') { width = 0; while (*p >= '0' && *p <= '9') width = width * 10 + (*p++ - '0'); }
        if (*p == '.') {
            p++;
            prec = 0;
            if (*p == '*') { prec = va_arg(ap, int); p++; }
            else while (*p >= '0' && *p <= '9') prec = prec * 10 + (*p++ - '0');
        }
        char len[3] = {0};
        size_t ln = 0;
        while (*p && strchr("hljztL", *p) && ln < 2) len[ln++] = *p++;
        char conv = *p ? *p++ : '\0';
        if (conv == 's') {
            const char* sv = va_arg(ap, const char*);
            if (!sv) sv = "(null)";
            /* With a precision the text is length-delimited and need not
             * be terminated: never read past the precision. */
            size_t n;
            if (prec >= 0) {
                const char* z = memchr(sv, '\0', (size_t)prec);
                n = z ? (size_t)(z - sv) : (size_t)prec;
            } else n = strlen(sv);
            size_t shown = width > 0 ? esc_len(sv, n) : 0;
            if (width > 0 && !left) for (size_t i = shown; i < (size_t)width; i++) fputc(' ', fp);
            ray_esc_write(fp, sv, n, false);
            if (width > 0 && left) for (size_t i = shown; i < (size_t)width; i++) fputc(' ', fp);
            continue;
        }
        if (width >= 0) at += (size_t)snprintf(spec + at, sizeof spec - at, "%d", width);
        if (prec >= 0) at += (size_t)snprintf(spec + at, sizeof spec - at, ".%d", prec);
        for (size_t i = 0; i < ln; i++) spec[at++] = len[i];
        spec[at++] = conv;
        spec[at] = '\0';
        if (strchr("diouxXc", conv) && conv) {
            if (ln == 0 || (len[0] == 'h')) fprintf(fp, spec, va_arg(ap, int));
            else if (len[0] == 'l' && len[1] == 'l') fprintf(fp, spec, va_arg(ap, long long));
            else if (len[0] == 'l') fprintf(fp, spec, va_arg(ap, long));
            else if (len[0] == 'z') fprintf(fp, spec, va_arg(ap, size_t));
            else if (len[0] == 'j') fprintf(fp, spec, va_arg(ap, intmax_t));
            else if (len[0] == 't') fprintf(fp, spec, va_arg(ap, ptrdiff_t));
            else fprintf(fp, spec, va_arg(ap, int));
        } else if (conv && strchr("fFeEgGaA", conv)) {
            if (len[0] == 'L') fprintf(fp, spec, va_arg(ap, long double));
            else fprintf(fp, spec, va_arg(ap, double));
        } else if (conv == 'p') {
            fprintf(fp, spec, va_arg(ap, void*));
        } else {
            /* Not a conversion this takes: written as it stands. */
            fputs(spec, fp);
        }
    }
    va_end(ap);
}
