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

#include "nfo.h"
#include <stdint.h>
#include <string.h>

ray_t* ray_nfo_create(const char* filename, size_t fname_len,
                      const char* source,   size_t src_len) {
    /* A part that fails to allocate: no nfo (NULL), the parts made freed.
     * An error object here would be kept by callers, which take the nfo as
     * optional and release it (a no-op on an error), and read as a list. */
    ray_t* fname = ray_str(filename, fname_len);
    ray_t* src   = fname && !RAY_IS_ERR(fname) ? ray_str(source, src_len) : NULL;
    ray_t* keys  = src && !RAY_IS_ERR(src) ? ray_vec_new(RAY_I64, 0) : NULL;
    ray_t* vals  = keys && !RAY_IS_ERR(keys) ? ray_vec_new(RAY_I64, 0) : NULL;
    ray_t* nfo   = vals && !RAY_IS_ERR(vals) ? ray_alloc(4 * sizeof(ray_t*)) : NULL;
    if (!nfo || RAY_IS_ERR(nfo)) {
        ray_t* parts[5] = { fname, src, keys, vals, nfo };
        for (int i = 0; i < 5; i++) {
            if (parts[i] && RAY_IS_ERR(parts[i])) ray_error_free(parts[i]);
            else if (parts[i]) ray_release(parts[i]);
        }
        return NULL;
    }
    nfo->type = RAY_LIST;
    nfo->len = 4;
    ray_t** elems = (ray_t**)ray_data(nfo);
    elems[0] = fname;   /* ownership transfers — no extra retain needed */
    elems[1] = src;
    elems[2] = keys;
    elems[3] = vals;

    return nfo;
}

void ray_nfo_insert(ray_t* nfo, ray_t* node, ray_span_t span) {
    int64_t key = (intptr_t)node;
    int64_t val = span.id;

    ray_t* keys = NFO_KEYS(nfo);
    ray_t* vals = NFO_VALS(nfo);
    if (!keys || !vals) return;

    /* If vec_append reallocated, update the nfo list slots directly.
     * ray_vec_append already transferred ownership (the old pointer is
     * invalid), so we just swap the slot pointer; no retain/release needed
     * since the list already owns one ref from the original append.  An
     * append that fails to grow leaves its vector as it was: the span goes
     * unrecorded, its key taken back if only the value failed, and the
     * error is freed, never kept in a slot. */
    ray_t** slots = (ray_t**)ray_data(nfo);
    ray_t* new_keys = ray_vec_append(keys, &key);
    if (!new_keys || RAY_IS_ERR(new_keys)) { ray_error_free(new_keys); return; }
    if (new_keys != keys) slots[2] = new_keys;
    ray_t* new_vals = ray_vec_append(vals, &val);
    if (!new_vals || RAY_IS_ERR(new_vals)) { ray_error_free(new_vals); new_keys->len--; return; }
    if (new_vals != vals) slots[3] = new_vals;
}

ray_span_t ray_nfo_get(ray_t* nfo, ray_t* node) {
    ray_span_t none = { .id = 0 };
    if (!nfo) return none;

    ray_t* keys = NFO_KEYS(nfo);
    ray_t* vals = NFO_VALS(nfo);
    if (!keys || !vals) return none;

    int64_t needle = (intptr_t)node;
    int64_t n      = ray_len(keys);
    int64_t* kdata = (int64_t*)ray_data(keys);
    int64_t* vdata = (int64_t*)ray_data(vals);

    /* Newest first: the parser frees some nodes it recorded (a lambda's
     * parameter vector, for one), and a node allocated later at the same
     * address is recorded after them.  Only the newest record can name
     * the live node; the first match named the freed one's span. */
    for (int64_t i = n - 1; i >= 0; i--) {
        if (kdata[i] == needle) {
            ray_span_t span;
            span.id = vdata[i];
            return span;
        }
    }

    return none;
}

size_t ray_nfo_char_len(const char* c, const char* end) {
    unsigned char b = (unsigned char)*c;
    size_t n = b < 0x80 ? 1 : b >= 0xF0 && b < 0xF8 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
    if ((size_t)(end - c) < n) return 1;
    for (size_t i = 1; i < n; i++)
        if (((unsigned char)c[i] & 0xC0) != 0x80) return 1;
    return n;
}

/* The line-start indexes: per thread, a few texts at a time (a chain may
 * cross files), each entry holding a reference to its text so its address
 * names it for as long as the entry lives.  Only a line at least
 * NFO_LINE_INDEX_MIN deep is looked up this way: a nearer one is found
 * by a scan as fast as the index. */
#define NFO_LINE_CACHE      4
#define NFO_LINE_INDEX_MIN  64
static _Thread_local struct { ray_t* src; ray_t* starts; } nfo_line_cache[NFO_LINE_CACHE];
static _Thread_local int nfo_line_cache_next;

void ray_nfo_line_cache_clear(void) {
    for (int i = 0; i < NFO_LINE_CACHE; i++) {
        if (nfo_line_cache[i].src) ray_release(nfo_line_cache[i].src);
        if (nfo_line_cache[i].starts) ray_release(nfo_line_cache[i].starts);
        nfo_line_cache[i].src = nfo_line_cache[i].starts = NULL;
    }
    nfo_line_cache_next = 0;
}

/* The byte offsets of the starts of `src`'s lines (an I64 vector: line 0
 * at 0, line i just after the i-th newline), or NULL when it cannot be
 * built. */
static ray_t* nfo_line_index(ray_t* src) {
    for (int i = 0; i < NFO_LINE_CACHE; i++)
        if (nfo_line_cache[i].src == src) return nfo_line_cache[i].starts;
    const char* s = ray_str_ptr(src);
    size_t n = ray_str_len(src);
    int64_t lines = 1;
    for (const char* p = s; (p = memchr(p, '\n', (size_t)(s + n - p))) != NULL; p++) lines++;
    ray_t* starts = ray_vec_new(RAY_I64, lines);
    if (!starts || RAY_IS_ERR(starts)) {
        if (starts) ray_error_free(starts);
        return NULL;
    }
    int64_t* o = (int64_t*)ray_data(starts);
    int64_t k = 0;
    o[k++] = 0;
    for (const char* p = s; (p = memchr(p, '\n', (size_t)(s + n - p))) != NULL; p++)
        o[k++] = (int64_t)(p + 1 - s);
    starts->len = k;
    int slot = nfo_line_cache_next;
    nfo_line_cache_next = (slot + 1) % NFO_LINE_CACHE;
    if (nfo_line_cache[slot].src) ray_release(nfo_line_cache[slot].src);
    if (nfo_line_cache[slot].starts) ray_release(nfo_line_cache[slot].starts);
    ray_retain(src);
    nfo_line_cache[slot].src = src;
    nfo_line_cache[slot].starts = starts;
    return starts;
}

void ray_nfo_locate(const char* file, size_t file_len, ray_t* src,
                    ray_span_t span, int64_t offset, ray_frame_loc_t* loc) {
    bool has_src = src && !RAY_IS_ERR(src) && src->type == -RAY_STR;
    const char* source = has_src ? ray_str_ptr(src) : "";
    size_t src_len = has_src ? ray_str_len(src) : 0;
    const char* src_end = source + src_len;
    const char* line_start = source;
    const char* at;
    int64_t line = 0;
    if (offset >= 0 && (size_t)offset <= src_len) {
        /* By the failing byte's offset (a parse frame): the span's 16-bit
         * fields saturate on very long lines and sources. */
        at = source + offset;
        for (const char* c = source; c < at; c++)
            if (*c == '\n') { line++; line_start = c + 1; }
    } else {
        line = span.start_line;
        ray_t* index = has_src && line >= NFO_LINE_INDEX_MIN ? nfo_line_index(src) : NULL;
        if (index)
            line_start = line < index->len ? source + ((int64_t*)ray_data(index))[line] : src_end;
        else
            for (int64_t cur = 0; cur < line && line_start < src_end; cur++) {
                const char* nl = memchr(line_start, '\n', (size_t)(src_end - line_start));
                line_start = nl ? nl + 1 : src_end;
            }
        /* The span's column counts bytes, stopping at the line's end. */
        size_t room = (size_t)(src_end - line_start);
        size_t want = span.start_col < room ? span.start_col : room;
        const char* nl = memchr(line_start, '\n', want);
        at = nl ? nl : line_start + want;
    }
    /* The column counts characters: bytes, when the line up to the point
     * is ASCII (the usual case, and no walk per character). */
    int64_t col = 0;
    const char* c = line_start;
    while (c < at && (unsigned char)*c < 0x80) c++;
    col = c - line_start;
    for (; c < at; c += ray_nfo_char_len(c, at)) col++;
    loc->file = file;
    loc->file_len = file_len;
    loc->source = source;
    loc->src_len = src_len;
    loc->line_start = line_start;
    loc->at = at;
    loc->line = line;
    loc->col = col;
}

bool ray_error_frame_locate(ray_t* frame, ray_frame_loc_t* loc) {
    if (!frame || frame->type != RAY_LIST || ray_len(frame) < 4) return false;
    ray_t** fe = (ray_t**)ray_data(frame);
    ray_span_t span;
    span.id = fe[0] ? fe[0]->i64 : 0;
    if (span.id == 0) return false;
    const char* file = "repl";
    size_t file_len = 4;
    if (fe[1] && !RAY_IS_ERR(fe[1])) { file = ray_str_ptr(fe[1]); file_len = ray_str_len(fe[1]); }
    int64_t offset = -1;
    if (ray_len(frame) >= 5 && fe[4] && fe[4]->type == -RAY_I64 && fe[4]->i64 >= 0)
        offset = fe[4]->i64;
    ray_nfo_locate(file, file_len, fe[3], span, offset, loc);
    return true;
}
