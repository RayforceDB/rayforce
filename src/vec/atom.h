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

#ifndef RAY_ATOM_H
#define RAY_ATOM_H

/*
 * atom.h -- Atom constructors.
 *
 * Each atom is a 32-byte block (header only, no data region) with a
 * negative type tag and the value stored in the header union.
 */

#include <rayforce.h>

#include "mem/heap.h"   /* ray_is_direct */

/* A string atom whose text is direct block blk's first len bytes: blk
 * becomes its storage, trimmed to len + 1.  The call takes blk; on an
 * error it is freed. */
ray_t* ray_str_adopt(ray_t* blk, size_t len);

/* A string atom of the len bytes at p, a buffer of ray_alloc_raw,
 * ray_realloc_raw or the data of a byte block of ray_alloc, of at least
 * len bytes.  The call takes the buffer: a large one (a direct block)
 * becomes the string's storage where a copy would hold the text twice
 * (#3550); a smaller one is copied and freed, as ray_str copies it. */
static inline ray_t* ray_str_take_raw(char* p, size_t len) {
    ray_t* blk = (ray_t*)(p - 32);   /* the block header before the data */
    if (RAY_UNLIKELY(ray_is_direct(blk))) return ray_str_adopt(blk, len);
    ray_t* v = ray_str(p, len);
    ray_free(blk);
    return v;
}

#endif /* RAY_ATOM_H */
