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

#ifndef RAY_TERMESC_H
#define RAY_TERMESC_H

/* Text that comes from elsewhere (an error's message, a server's, a file
 * name, a line of source) printed in an error line or report: what must
 * not reach a terminal raw is written escaped (#1935).
 *
 *   - a byte below 0x20, and 0x7f: \n, \r, \t, or \NNN (three octal
 *     digits), as compact formatting writes them in a string;
 *   - a byte that is not part of well-formed UTF-8, and each byte of a C1
 *     control character (U+0080..U+009F, so the 8-bit control introducer
 *     0x9b however it is spelt): \NNN;
 *   - everything else, backslashes and all valid text (any script, emoji,
 *     combining marks), as it is.
 *
 * The same whatever the output is: a terminal, a file or a pipe.  Values
 * are not error lines and keep their own formatting. */

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

/* The longest escaped spelling of one unit, with its NUL. */
#define RAY_ESC_UNIT_MAX 16

/* The unit of text at `c` (c < end): returns how many bytes it takes (one
 * character, or one stray byte).  When the unit must be escaped, its
 * spelling is written to `out` (NUL-terminated) and *escaped is true;
 * otherwise *escaped is false and the bytes print as they are.  A tab is
 * left as it is when `keep_tab`: a source line's tabs, which the marker
 * under it repeats to keep its column. */
size_t ray_esc_unit(const char* c, const char* end, bool keep_tab,
                    char out[RAY_ESC_UNIT_MAX], bool* escaped);

/* Write `n` bytes of `s` to `fp`, escaped. */
void ray_esc_write(FILE* fp, const char* s, size_t n, bool keep_tab);

/* Write the NUL-terminated `s` (NULL writes nothing), escaped. */
void ray_esc_puts(FILE* fp, const char* s);

/* fprintf, with every %s argument written escaped and whole, at any
 * length: the form for a diagnostic line whose strings come from outside
 * (a path, a name, a value typed or received).  The other conversions
 * print as fprintf prints them; %s honours a precision (%.*s) and a
 * width (%-20s), the width counted in the escaped text's bytes; with a
 * precision the text need not be NUL-terminated (%.*s over a length).  A
 * format holding a conversion it does not take (%n, a positional %1$s, an
 * unknown length or conversion) is written as it stands and no argument
 * is read. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
void ray_esc_fprintf(FILE* fp, const char* fmt, ...);

#endif /* RAY_TERMESC_H */
