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

#ifndef RAY_NFO_H
#define RAY_NFO_H

#include <rayforce.h>

/* ===== Source Span ===== */

/* 8-byte source location: packs start/end line+col into a single int64.
 * id == 0 means "no span information available". */
typedef union ray_span_t {
    int64_t id;
    struct {
        uint16_t start_line;
        uint16_t end_line;
        uint16_t start_col;
        uint16_t end_col;
    };
} ray_span_t;

/* ===== Nfo Object ===== */

/* An nfo is a RAY_LIST with 4 elements:
 *   [0] filename  (RAY_STR atom)
 *   [1] source    (RAY_STR atom)
 *   [2] keys      (RAY_I64 vector — intptr_t node pointers)
 *   [3] vals      (RAY_I64 vector — span ids)
 */

/* Filename an nfo carries for input that came from no file — the REPL,
 * ray_eval_str, a pipe.  (.sys.args) reports `source` as empty for it. */
#define RAY_NFO_REPL_NAME  "repl"

#define NFO_FILENAME(nfo)  ray_list_get((nfo), 0)
#define NFO_SOURCE(nfo)    ray_list_get((nfo), 1)
#define NFO_KEYS(nfo)      ray_list_get((nfo), 2)
#define NFO_VALS(nfo)      ray_list_get((nfo), 3)

/* Create a new nfo object for the given source file.
 * Returns a RAY_LIST, or NULL (no nfo: the source goes without spans) when
 * a part fails to allocate. */
ray_t* ray_nfo_create(const char* filename, size_t fname_len,
                      const char* source,   size_t src_len);

/* Record the source span for an AST node. */
void ray_nfo_insert(ray_t* nfo, ray_t* node, ray_span_t span);

/* Look up the source span for an AST node.
 * Returns a span with id==0 if not found. */
ray_span_t ray_nfo_get(ray_t* nfo, ray_t* node);

/* Append an error trace frame at `span` of the text `nfo` describes, named
 * `name` (the REPL prints "in <name>"; NULL prints as a lambda's).  The
 * parser adds one for a failed parse (lang/eval.c).  `offset` >= 0 is the
 * byte offset of the failing position in the source, kept as the frame's
 * fifth element: the renderer locates the frame by it, which also holds
 * where the span's 16-bit line and column cannot (a line past 65535 bytes,
 * a source past 65535 lines).  -1 adds no offset. */
void ray_error_frame_add(ray_t* nfo, ray_span_t span, const char* name, int64_t offset);

/* Where an error trace frame points, as the uncaught-error report shows it
 * and as `try` hands it to a handler (the frame's `file line col`).  One
 * computation serves both, so the two never disagree. */
typedef struct {
    const char* file;        /* the frame's file name (not NUL-terminated) */
    size_t      file_len;
    const char* source;      /* the text the span is in ("" when none) */
    size_t      src_len;
    const char* line_start;  /* the start of the failing line in source */
    const char* at;          /* the failing position in source */
    int64_t     line;        /* 0-based line of the failing position */
    int64_t     col;         /* 0-based column, counted in characters */
} ray_frame_loc_t;

/* The byte length of the UTF-8 character at `c`, 1 for a byte that does
 * not start a well-formed one before `end`. */
size_t ray_nfo_char_len(const char* c, const char* end);

/* Locate a position given by `span` (and by `offset`, the failing byte's
 * offset in the source, when >= 0) in `source` (a string, or NULL for no
 * text), the text of `file`.  Fills `loc`; the line and column come from
 * the offset when it is in the source, else from the span's start (its
 * column counts bytes, `loc`'s characters).  A line far into a long text
 * is found through a per-thread index of the text's line starts, built
 * once per text (a handler catching in a loop does not rescan it). */
void ray_nfo_locate(const char* file, size_t file_len, ray_t* source,
                    ray_span_t span, int64_t offset, ray_frame_loc_t* loc);

/* Drop this thread's line-start indexes and its record index of a long
 * nfo (ray_nfo_get), and the references they hold to their texts.  Called
 * before the thread's heap is handed on or torn down, with the error
 * trace. */
void ray_nfo_line_cache_clear(void);

/* Locate an error trace frame ([span file name source] with an optional
 * fifth element, the byte offset).  False, `loc` untouched, for a frame
 * that is not one or has no span: it is not shown. */
bool ray_error_frame_locate(ray_t* frame, ray_frame_loc_t* loc);

#endif /* RAY_NFO_H */
