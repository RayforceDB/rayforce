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

#include "ops/symscan.h"
#include "core/pool.h"
#include <string.h>

/* Positions per task of a pass. */
#define SS_GRAIN 16384

bool ray_symscan_like_wanted(const ray_sym_domain_raw_t* raw, int64_t dict_n, int64_t rows) {
    return raw && raw->ib && raw->count > 1 && dict_n > 0 && dict_n * 2 <= rows;
}

typedef struct {
    const ray_sym_domain_raw_t* raw;
    uint8_t*                    lut;
    const ray_glob_compiled_t*  pc;
    const char*                 pat;
    size_t                      pat_len;
    uint8_t                     empty;      /* the answer of "" (and of no string), 0 / 1 */
    int64_t                     lo, hi;     /* a prefix's range in the ordered prefix; lo < 0: none */
    int64_t                     ord;        /* the ordered prefix (prefix shape) */
} ss_like_t;

static inline uint32_t ss_rd32(const char* p) { uint32_t v; memcpy(&v, p, 4); return v; }

static inline uint8_t ss_match(const ss_like_t* x, const char* s, size_t l) {
    bool m = x->pc->shape != RAY_GLOB_SHAPE_NONE ? ray_glob_match_compiled(x->pc, s, l)
                                                 : ray_glob_match(s, l, x->pat, x->pat_len);
    return m ? 2 : 1;
}

/* `*lit*` over the plain records of [start, end): one search per buffer. */
static void ss_contains(const ss_like_t* x, int64_t start, int64_t end) {
    const ray_sym_domain_raw_t* raw = x->raw;
    uint8_t* lut = x->lut;
    const char* lit = x->pc->lit;
    size_t L = x->pc->lit_len;
    size_t l;
    const char* s = ray_sym_domain_raw_str(raw, start, &l);
    size_t le;
    const char* se = ray_sym_domain_raw_str(raw, end - 1, &le);
    if (!s || !se) return;
    const char* bend = se + le;
    int64_t i = start;
    const char* xp = s;
    while (i < end) {
        const char* h = ray_glob_find(xp, (size_t)(bend - xp), lit, L);
        if (!h) {
            for (; i < end; i++) lut[i] = 1;
            break;
        }
        while (h >= s + l) {                         /* entries the hit is past: no */
            lut[i] = 1;
            if (++i == end) return;
            s += l;
            l = ss_rd32(s);
            s += 4;
        }
        if (h >= s && h + L <= s + l) {              /* inside entry i */
            lut[i] = 2;
            if (++i == end) return;
            s += l;
            l = ss_rd32(s);
            s += 4;
            xp = s;
        } else xp = h < s ? s : h + 1;               /* across a record boundary */
    }
}

static void ss_like_fn(void* vx, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    const ss_like_t* x = (const ss_like_t*)vx;
    const ray_sym_domain_raw_t* raw = x->raw;
    uint8_t* lut = x->lut;
    if (end > raw->count) end = raw->count;
    if (start >= end) return;
    if (x->lo >= 0) {                                /* a prefix over the ordered prefix */
        int64_t oe = end < x->ord ? end : x->ord;
        for (int64_t i = start; i < oe; i++) lut[i] = (i >= x->lo && i < x->hi) ? 2 : 1;
        if (start == 0) lut[0] = (uint8_t)(x->empty + 1);
        start = oe > start ? oe : start;
        if (start >= end) return;
    } else if (!raw->z && x->pc->shape == RAY_GLOB_SHAPE_CONTAINS && x->pc->lit_len > 0) {
        ss_contains(x, start, end);
        if (start == 0) lut[0] = (uint8_t)(x->empty + 1);
        return;
    }
    if (raw->z) {                                    /* compressed: each entry decoded */
        for (int64_t i = start; i < end; i++) {
            size_t l = 0;
            const char* s = ray_sym_domain_raw_str(raw, i, &l);
            lut[i] = s ? ss_match(x, s, l) : (uint8_t)(x->empty + 1);
        }
        if (start == 0) lut[0] = (uint8_t)(x->empty + 1);
        return;
    }
    size_t l = 0;                                    /* plain: walk the records */
    const char* s = ray_sym_domain_raw_str(raw, start, &l);
    for (int64_t i = start; s && i < end; i++) {
        lut[i] = ss_match(x, s, l);
        if (i + 1 < end) { s += l; l = ss_rd32(s); s += 4; }
    }
    if (start == 0) lut[0] = (uint8_t)(x->empty + 1);
}

/* Entry i against the literal's first L bytes: <0, 0 (starts with it), >0. */
static int ss_prefix_cmp(const ray_sym_domain_raw_t* raw, int64_t i, const char* lit, size_t L) {
    size_t l = 0;
    const char* s = ray_sym_domain_raw_str(raw, i, &l);
    size_t m = l < L ? l : L;
    int c = m ? memcmp(s, lit, m) : 0;
    if (c) return c;
    return l < L ? -1 : 0;
}

void ray_symscan_like(const ray_sym_domain_raw_t* raw, uint8_t* lut, int64_t dict_n,
                      const ray_glob_compiled_t* pc, const char* pat, size_t pat_len,
                      uint8_t empty_match) {
    int64_t n = raw->count < dict_n ? raw->count : dict_n;
    if (n <= 0) return;
    ss_like_t x = { raw, lut, pc, pat, pat_len, empty_match, -1, -1, 0 };
    if (pc->shape == RAY_GLOB_SHAPE_PREFIX && pc->lit_len > 0) {
        int64_t ord = ray_sym_domain_ordered(raw->dom);
        if (ord > n) ord = n;
        if (ord > 1) {                               /* [1, ord): two binary searches */
            int64_t a = 1, b = ord;
            while (a < b) {
                int64_t m = a + (b - a) / 2;
                if (ss_prefix_cmp(raw, m, pc->lit, pc->lit_len) < 0) a = m + 1; else b = m;
            }
            int64_t lo = a;
            b = ord;
            while (a < b) {
                int64_t m = a + (b - a) / 2;
                if (ss_prefix_cmp(raw, m, pc->lit, pc->lit_len) <= 0) a = m + 1; else b = m;
            }
            x.lo = lo; x.hi = a; x.ord = ord;
        }
    }
    ray_pool_t* pool = ray_pool_get();
    if (pool && n > SS_GRAIN) ray_pool_dispatch_grain(pool, ss_like_fn, &x, n, SS_GRAIN);
    else ss_like_fn(&x, 0, 0, n);
}
