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

#include "arena.h"
#include "heap.h"
#include "sys.h"
#include <string.h>

/* 32-byte alignment for ray_t (header and payload stay 32-aligned) */
#define ARENA_ALIGN 32
#define ARENA_ALIGN_UP(x) (((x) + ARENA_ALIGN - 1) & ~(size_t)(ARENA_ALIGN - 1))

/* Each chunk is a contiguous block of memory with a bump pointer. */
typedef struct ray_arena_chunk {
    struct ray_arena_chunk* next;
    size_t cap;    /* usable capacity (excluding this header) */
    size_t used;   /* bytes used so far */
} ray_arena_chunk_t;

/* Arena header */
struct ray_arena {
    ray_arena_chunk_t* chunks;     /* linked list of all chunks (head = current) */
    size_t            chunk_size; /* capacity of the next chunk */
};

/* Chunks double from the arena's initial size up to ARENA_CHUNK_MAX, so a
 * large arena (the string atoms of a domain with millions of entries) is a
 * few big chunks.  Chunks come from ray_sys_alloc, which spills blocks of
 * 1 MiB or more to a file past the anonymous watermark; a stream of small
 * chunks would stay in RAM however far past it the arena grew (#712). */
#define ARENA_CHUNK_MAX ((size_t)16 << 20)

/* Capacity of the next chunk for a request of `need` bytes. */
static size_t arena_next_cap(ray_arena_t* arena, size_t need) {
    size_t cap = arena->chunk_size;
    if (arena->chunk_size < ARENA_CHUNK_MAX)
        arena->chunk_size = arena->chunk_size * 2 < ARENA_CHUNK_MAX
                          ? arena->chunk_size * 2 : ARENA_CHUNK_MAX;
    return need > cap ? ARENA_ALIGN_UP(need) : cap;
}

/* Chunk data starts at aligned offset after the header */
static inline char* chunk_data(ray_arena_chunk_t* c) {
    size_t hdr = ARENA_ALIGN_UP(sizeof(ray_arena_chunk_t));
    return (char*)c + hdr;
}

static ray_arena_chunk_t* arena_new_chunk(size_t min_cap) {
    size_t hdr = ARENA_ALIGN_UP(sizeof(ray_arena_chunk_t));
    if (min_cap > SIZE_MAX - hdr) return NULL;
    size_t total = hdr + min_cap;
    ray_arena_chunk_t* c = (ray_arena_chunk_t*)ray_sys_alloc(total);
    if (!c) return NULL;
    c->next = NULL;
    c->cap = min_cap;
    c->used = 0;
    return c;
}

ray_arena_t* ray_arena_new(size_t chunk_size) {
    if (chunk_size < 256) chunk_size = 256;
    chunk_size = ARENA_ALIGN_UP(chunk_size);

    ray_arena_t* a = (ray_arena_t*)ray_sys_alloc(sizeof(ray_arena_t));
    if (!a) return NULL;

    ray_arena_chunk_t* first = arena_new_chunk(chunk_size);
    if (!first) {
        ray_sys_free(a);
        return NULL;
    }

    a->chunks = first;
    a->chunk_size = chunk_size;
    return a;
}

ray_t* ray_arena_alloc(ray_arena_t* arena, size_t nbytes) {
    if (!arena) return NULL;
    if (nbytes > SIZE_MAX - RAY_HDR_SIZE - (ARENA_ALIGN - 1)) return NULL;
    size_t block_size = ARENA_ALIGN_UP(RAY_HDR_SIZE + nbytes);

    ray_arena_chunk_t* c = arena->chunks;

    if (c->used + block_size > c->cap) {
        ray_arena_chunk_t* nc = arena_new_chunk(arena_next_cap(arena, block_size));
        if (!nc) return NULL;

        nc->next = arena->chunks;
        arena->chunks = nc;
        c = nc;
    }

    char* base = chunk_data(c);
    ray_t* v = (ray_t*)(base + c->used);
    c->used += block_size;

    memset(v, 0, RAY_HDR_SIZE);
    v->attrs = RAY_ATTR_ARENA;
    v->rc = 1;

    return v;
}

size_t ray_arena_str_bytes(size_t len) {
    if (len < 7) return RAY_HDR_SIZE;
    /* [U8 header | data (len+1) | pad to 32 | STR header] */
    return (((RAY_HDR_SIZE + len + 1) + 31) & ~(size_t)31) + RAY_HDR_SIZE;
}

void* ray_arena_alloc_raw(ray_arena_t* arena, size_t nbytes) {
    if (!arena) return NULL;
    if (nbytes > SIZE_MAX - (ARENA_ALIGN - 1)) return NULL;
    size_t block_size = ARENA_ALIGN_UP(nbytes);
    ray_arena_chunk_t* c = arena->chunks;
    if (c->used + block_size > c->cap) {
        ray_arena_chunk_t* nc = arena_new_chunk(arena_next_cap(arena, block_size));
        if (!nc) return NULL;
        nc->next = arena->chunks;
        arena->chunks = nc;
        c = nc;
    }
    void* p = chunk_data(c) + c->used;
    c->used += block_size;
    return p;
}

ray_t* ray_arena_str_at(void* at, const char* s, size_t len) {
    if (len < 7) {
        /* SSO: bytes inline in the header. */
        ray_t* v = (ray_t*)at;
        memset(v, 0, RAY_HDR_SIZE);
        v->attrs = RAY_ATTR_ARENA;
        ray_atomic_store(&v->rc, 1);
        v->type = -RAY_STR;
        v->slen = (uint8_t)len;
        if (len > 0) memcpy(v->sdata, s, len);
        v->sdata[len] = '\0';
        return v;
    }
    /* Long string: fused single block for the U8 data vec + the STR atom.
     * Layout: [U8 ray_t header | data (len+1) | pad to 32 | STR header].
     * 32-byte arena alignment keeps the atom's obj pointer low byte out of
     * is_sso()'s 1..7 SSO range. */
    size_t data_size = len + 1;
    size_t chars_block = ((RAY_HDR_SIZE + data_size) + 31) & ~(size_t)31;  /* align up to 32 */
    ray_t* chars = (ray_t*)at;
    memset(chars, 0, RAY_HDR_SIZE);
    chars->attrs = RAY_ATTR_ARENA;
    ray_atomic_store(&chars->rc, 1);
    chars->type = RAY_U8;
    chars->len  = (int64_t)len;
    memcpy(ray_data(chars), s, len);
    ((char*)ray_data(chars))[len] = '\0';

    ray_t* v = (ray_t*)((char*)chars + chars_block);
    memset(v, 0, RAY_HDR_SIZE);
    v->attrs = RAY_ATTR_ARENA;
    ray_atomic_store(&v->rc, 1);
    v->type  = -RAY_STR;
    v->obj   = chars;
    return v;
}

ray_t* ray_arena_str(ray_arena_t* arena, const char* s, size_t len) {
    void* at = ray_arena_alloc_raw(arena, ray_arena_str_bytes(len));
    if (!at) return NULL;
    return ray_arena_str_at(at, s, len);
}

bool ray_arena_reserve(ray_arena_t* arena, size_t bytes) {
    if (!arena) return false;
    if (bytes == 0) return true;
    ray_arena_chunk_t* c = arena->chunks;
    if (c && (c->cap - c->used) >= bytes) return true;
    ray_arena_chunk_t* nc = arena_new_chunk(arena_next_cap(arena, bytes));
    if (!nc) return false;
    nc->next = arena->chunks;
    arena->chunks = nc;
    return true;
}

size_t ray_arena_total_used(const ray_arena_t* arena) {
    if (!arena) return 0;
    size_t total = 0;
    for (const ray_arena_chunk_t* c = arena->chunks; c; c = c->next) {
        total += c->used;
    }
    return total;
}

void ray_arena_reset(ray_arena_t* arena) {
    if (!arena || !arena->chunks) return;

    /* Keep the head chunk (most recently allocated), free the rest */
    ray_arena_chunk_t* keep = arena->chunks;
    ray_arena_chunk_t* c = keep->next;
    while (c) {
        ray_arena_chunk_t* next = c->next;
        ray_sys_free(c);
        c = next;
    }
    keep->next = NULL;
    keep->used = 0;
    arena->chunks = keep;
}

void ray_arena_destroy(ray_arena_t* arena) {
    if (!arena) return;
    ray_arena_chunk_t* c = arena->chunks;
    while (c) {
        ray_arena_chunk_t* next = c->next;
        ray_sys_free(c);
        c = next;
    }
    ray_sys_free(arena);
}

size_t ray_arena_head_free(const ray_arena_t* arena) {
    if (!arena || !arena->chunks) return 0;
    return arena->chunks->cap - arena->chunks->used;
}

size_t ray_arena_new_chunk_bytes(const ray_arena_t* arena, size_t need) {
    size_t hdr = ARENA_ALIGN_UP(sizeof(ray_arena_chunk_t));
    /* Room for `need` plus a default chunk's worth of slack: a chunk that the
     * request exactly fills would be stranded by the very next allocation. */
    size_t cap = arena->chunk_size;
    if (need > cap / 2) {
        size_t want = ARENA_ALIGN_UP(need);
        if (want > SIZE_MAX - cap) return 0;
        cap = want + cap;
    }
    return cap > SIZE_MAX - hdr ? 0 : hdr + cap;
}

void ray_arena_adopt_chunk(ray_arena_t* arena, void* storage, size_t bytes) {
    ray_arena_chunk_t* c = storage;
    c->cap = bytes - ARENA_ALIGN_UP(sizeof(ray_arena_chunk_t));
    c->used = 0;
    c->next = arena->chunks;
    arena->chunks = c;
    (void)arena_next_cap(arena, c->cap);   /* the growth ray_arena_alloc would have made */
}

size_t ray_arena_chunk_count(const ray_arena_t* arena) {
    size_t n = 0;
    for (const ray_arena_chunk_t* c = arena ? arena->chunks : NULL; c; c = c->next) n++;
    return n;
}
