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

/* Bits (RAY_VENC_BITS): construction, the decode ray_data pins, and the
 * consumers that read the words in place.  Layout: vec/bits.h. */

#include "vec/bits.h"
#include "vec/gen.h"      /* ray_range_try: one run of true rows */
#include "vec/packed.h"   /* ray_bits_where_enc: positions as lanes */
#include "mem/heap.h"
#include "ops/ops.h"
#include "lang/format.h"   /* ray_type_name */
#include "core/pool.h"     /* ray_bits_build across the pool */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

_Static_assert(RAY_BITS_SEG_ROWS == RAY_MORSEL_ELEMS, "a Bits segment is one morsel");
_Static_assert(RAY_BITS_NONE == RAY_SEL_NONE && RAY_BITS_ALL == RAY_SEL_ALL &&
               RAY_BITS_MIX == RAY_SEL_MIX, "Bits segment flags are the selection flags");

#define BITS_LO7  0x7F7F7F7F7F7F7F7FULL
#define BITS_HI1  0x8080808080808080ULL
#define BITS_ONES 0x0101010101010101ULL

/* 8 bytes (nonzero = true) -> 8 bits, byte i to bit i. */
static inline __attribute__((unused)) uint64_t pack8(const uint8_t* p) {
    uint64_t x;
    memcpy(&x, p, 8);
    x = (((x & BITS_LO7) + BITS_LO7) | x) & BITS_HI1;
    return ((x >> 7) * 0x0102040810204080ULL) >> 56;
}

/* n <= 64 bytes -> one word. */
static inline uint64_t pack_word(const uint8_t* p, int64_t n) {
    uint64_t w = 0;
    if (n == 64) {
#if defined(__AVX512BW__)
        return (uint64_t)_mm512_test_epi8_mask(_mm512_loadu_si512((const void*)p),
                                               _mm512_set1_epi8((char)0xFF));
#elif defined(__AVX2__)
        __m256i z = _mm256_setzero_si256();
        uint32_t lo = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i*)(const void*)p), z));
        uint32_t hi = (uint32_t)_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_loadu_si256((const __m256i*)(const void*)(p + 32)), z));
        return ~((uint64_t)lo | ((uint64_t)hi << 32));
#else
        for (int k = 0; k < 8; k++) w |= pack8(p + 8 * k) << (8 * k);
        return w;
#endif
    }
    for (int64_t i = 0; i < n; i++) w |= (uint64_t)(p[i] != 0) << i;
    return w;
}

/* 8 bits -> 8 bytes 0/1, bit i to byte i. */
static inline uint64_t spread8(uint64_t b) {
    uint64_t x = (b * BITS_ONES) & 0x8040201008040201ULL;
    return ((((x & BITS_LO7) + BITS_LO7) | x) & BITS_HI1) >> 7;
}

static inline void unpack_word(uint64_t w, uint8_t* out, int64_t n) {
    if (n == 64) {
        for (int k = 0; k < 8; k++) {
            uint64_t x = spread8((w >> (8 * k)) & 0xFFu);
            memcpy(out + 8 * k, &x, 8);
        }
        return;
    }
    for (int64_t i = 0; i < n; i++) out[i] = (uint8_t)((w >> i) & 1u);
}

ray_t* ray_bits_new(int64_t n) {
    if (n < 0) return ray_error("range", "bits: length must be non-negative, got %lld", (long long)n);
    size_t bytes = ray_bits_payload_bytes(n);
    ray_t* v = ray_alloc(bytes);
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
    ray_hdr_clear_ext(v);
    v->type  = RAY_BOOL;
    v->attrs = 0;
    v->enc   = RAY_VENC_BITS;
    v->len   = n;
    if (bytes) memset(v->data, 0, bytes);
    return v;
}

void ray_bits_finish(ray_t* v) {
    int64_t n = v->len;
    uint64_t* w = ray_bits_words(v);
    uint8_t*  fl = ray_bits_flags(v);
    uint16_t* pc = ray_bits_popcnt(v);
    if (n & 63) w[n >> 6] &= (1ULL << (n & 63)) - 1;
    int64_t total = 0, ns = ray_bits_nsegs(n);
    for (int64_t s = 0; s < ns; s++) {
        int64_t rows = ray_bits_seg_rows(n, s);
        const uint64_t* sw = w + s * RAY_BITS_SEG_WORDS;
        int64_t nw = (rows + 63) >> 6, c = 0;
        for (int64_t k = 0; k < nw; k++) c += __builtin_popcountll(sw[k]);
        pc[s] = (uint16_t)c;
        fl[s] = c == 0 ? RAY_BITS_NONE : c == rows ? RAY_BITS_ALL : RAY_BITS_MIX;
        total += c;
    }
    v->stat_lo = total;
    v->stat_hi = 0;
}

ray_t* ray_bits_const(int64_t n, bool val) {
    ray_t* v = ray_bits_new(n);
    if (!v || RAY_IS_ERR(v) || !val || n == 0) return v;
    memset(ray_bits_words(v), 0xFF, (size_t)ray_bits_nwords(n) * 8);
    ray_bits_finish(v);
    return v;
}

ray_t* ray_bits_from_bool(ray_t* b) {
    if (!b || RAY_IS_ERR(b)) return b;
    if (b->type != RAY_BOOL)
        return ray_error("type", "bits: expects a bool vector, got %s", ray_type_name(b->type));
    if (ray_is_bits(b)) { ray_retain(b); return b; }
    int64_t n = b->len;
    ray_t* v = ray_bits_new(n);
    if (!v || RAY_IS_ERR(v) || n == 0) return v;
    const uint8_t* src = (const uint8_t*)ray_data(b);
    if (!src) { ray_release(v); return ray_error("oom", NULL); }
    uint64_t* w = ray_bits_words(v);
    for (int64_t i = 0, k = 0; i < n; i += 64, k++)
        w[k] = pack_word(src + i, n - i < 64 ? n - i : 64);
    ray_bits_finish(v);
    return v;
}

void ray_bits_decode_range(ray_t* v, int64_t start, int64_t n, uint8_t* out) {
    const uint64_t* w = ray_bits_words(v);
    int64_t i = start, end = start + n;
    /* to a word boundary bit by bit, then whole words */
    for (; i < end && (i & 63); i++) *out++ = (uint8_t)((w[i >> 6] >> (i & 63)) & 1u);
    for (; i < end; i += 64) {
        int64_t take = end - i < 64 ? end - i : 64;
        unpack_word(w[i >> 6], out, take);
        out += take;
    }
}

ray_t* ray_bits_decode(ray_t* v) {
    int64_t n = v->len;
    ray_t* d = ray_vec_new(RAY_BOOL, n);
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
    d->len = n;
    uint8_t* out = (uint8_t*)d->data;
    const uint8_t* fl = ray_bits_flags(v);
    int64_t ns = ray_bits_nsegs(n);
    for (int64_t s = 0; s < ns; s++) {
        int64_t base = s * RAY_BITS_SEG_ROWS, rows = ray_bits_seg_rows(n, s);
        if (fl[s] == RAY_BITS_MIX) ray_bits_decode_range(v, base, rows, out + base);
        else memset(out + base, fl[s] == RAY_BITS_ALL ? 1 : 0, (size_t)rows);
    }
    return d;
}

ray_t* ray_bits_pin(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (d) return d;
    ray_t* m = ray_bits_decode(v);
    if (!m || RAY_IS_ERR(m)) return m ? m : ray_error("oom", NULL);
    return ray_side_pin(v, m);                       /* takes m's reference */
}

void* ray_bits_data(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (RAY_LIKELY(d != NULL)) return (void*)d->data;
    if (v->len == 0) return (void*)v->data;          /* nothing to decode */
    d = ray_bits_pin(v);
    if (RAY_IS_ERR(d)) { ray_error_free(d); return NULL; }   /* the message stays in ray_error_msg */
    return (void*)d->data;
}

ray_t* ray_bits_cow(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    ray_t* c;
    if (d) c = ray_alloc_copy(d);
    else {
        ray_enc_decode_note(v->enc);                 /* a write decodes too */
        c = ray_bits_decode(v);
    }
    if (!c || RAY_IS_ERR(c)) return c ? c : ray_error("oom", NULL);
    ray_release(v);
    return c;
}

ray_t* ray_bits_slice(ray_t* v, int64_t off, int64_t len) {
    ray_t* s = ray_bits_new(len);
    if (!s || RAY_IS_ERR(s) || len == 0) return s;
    const uint64_t* src = ray_bits_words(v);
    uint64_t* dst = ray_bits_words(s);
    int64_t nw = ray_bits_nwords(len), q = off >> 6, r = off & 63, srcw = ray_bits_nwords(v->len);
    for (int64_t k = 0; k < nw; k++) {
        uint64_t lo = src[q + k] >> r;
        uint64_t hi = (r && q + k + 1 < srcw) ? src[q + k + 1] << (64 - r) : 0;
        dst[k] = r ? lo | hi : src[q + k];
    }
    ray_bits_finish(s);
    return s;
}

ray_t* ray_bits_not(ray_t* v) {
    int64_t n = v->len;
    ray_t* o = ray_bits_new(n);
    if (!o || RAY_IS_ERR(o) || n == 0) return o;
    const uint64_t* a = ray_bits_words(v);
    uint64_t* w = ray_bits_words(o);
    const uint8_t* fa = ray_bits_flags(v);
    const uint16_t* pa = ray_bits_popcnt(v);
    uint8_t* fo = ray_bits_flags(o);
    uint16_t* po = ray_bits_popcnt(o);
    int64_t ns = ray_bits_nsegs(n), nw = ray_bits_nwords(n);
    for (int64_t k = 0; k < nw; k++) w[k] = ~a[k];
    if (n & 63) w[n >> 6] &= (1ULL << (n & 63)) - 1;
    for (int64_t s = 0; s < ns; s++) {
        int64_t rows = ray_bits_seg_rows(n, s);
        po[s] = (uint16_t)(rows - pa[s]);
        fo[s] = fa[s] == RAY_BITS_NONE ? RAY_BITS_ALL : fa[s] == RAY_BITS_ALL ? RAY_BITS_NONE : RAY_BITS_MIX;
    }
    o->stat_lo = n - ray_bits_count(v);
    return o;
}

/* Segment s of a byte BOOL vector packed into tmp; its flag. */
static uint8_t pack_seg(const uint8_t* src, int64_t n, int64_t s, uint64_t* tmp) {
    int64_t base = s * RAY_BITS_SEG_ROWS, rows = ray_bits_seg_rows(n, s), c = 0;
    int64_t nw = (rows + 63) >> 6;
    for (int64_t k = 0; k < nw; k++) {
        int64_t take = rows - 64 * k < 64 ? rows - 64 * k : 64;
        tmp[k] = pack_word(src + base + 64 * k, take);
        c += __builtin_popcountll(tmp[k]);
    }
    return c == 0 ? RAY_BITS_NONE : c == rows ? RAY_BITS_ALL : RAY_BITS_MIX;
}

ray_t* ray_bits_binop(ray_bits_op_t op, ray_t* a, ray_t* b) {
    int64_t n = a->len;
    if (b->len != n)
        return ray_error("length", "operand lengths must match, got %lld and %lld",
                         (long long)n, (long long)b->len);
    ray_t* o = ray_bits_new(n);
    if (!o || RAY_IS_ERR(o) || n == 0) return o;
    bool bb = ray_is_bits(b);
    const uint8_t* bsrc = NULL;
    if (!bb) {
        bsrc = (const uint8_t*)ray_data(b);
        if (!bsrc) { ray_release(o); return ray_error("oom", NULL); }
    }
    const uint64_t* aw = ray_bits_words(a);
    const uint8_t*  af = ray_bits_flags(a);
    uint64_t* ow = ray_bits_words(o);
    uint64_t tmp[RAY_BITS_SEG_WORDS];
    int64_t ns = ray_bits_nsegs(n);
    for (int64_t s = 0; s < ns; s++) {
        int64_t rows = ray_bits_seg_rows(n, s), nw = (rows + 63) >> 6;
        const uint64_t* sa = aw + s * RAY_BITS_SEG_WORDS;
        uint64_t* so = ow + s * RAY_BITS_SEG_WORDS;
        uint8_t fa = af[s], fb;
        const uint64_t* sb;
        /* the segments the left side decides alone: no right-side read */
        if (op == RAY_BITS_AND && fa == RAY_BITS_NONE) continue;
        if (op == RAY_BITS_OR && fa == RAY_BITS_ALL) { memset(so, 0xFF, (size_t)nw * 8); continue; }
        if (bb) { sb = ray_bits_words(b) + s * RAY_BITS_SEG_WORDS; fb = ray_bits_flags(b)[s]; }
        else    { fb = pack_seg(bsrc, n, s, tmp); sb = tmp; }
        switch (op) {
        case RAY_BITS_AND:
            if (fb == RAY_BITS_NONE) break;
            if (fa == RAY_BITS_ALL) { memcpy(so, sb, (size_t)nw * 8); break; }
            if (fb == RAY_BITS_ALL) { memcpy(so, sa, (size_t)nw * 8); break; }
            for (int64_t k = 0; k < nw; k++) so[k] = sa[k] & sb[k];
            break;
        case RAY_BITS_OR:
            if (fb == RAY_BITS_ALL) { memset(so, 0xFF, (size_t)nw * 8); break; }
            if (fa == RAY_BITS_NONE) { memcpy(so, sb, (size_t)nw * 8); break; }
            if (fb == RAY_BITS_NONE) { memcpy(so, sa, (size_t)nw * 8); break; }
            for (int64_t k = 0; k < nw; k++) so[k] = sa[k] | sb[k];
            break;
        case RAY_BITS_XOR:
            for (int64_t k = 0; k < nw; k++) so[k] = sa[k] ^ sb[k];
            break;
        case RAY_BITS_XNOR:
            for (int64_t k = 0; k < nw; k++) so[k] = ~(sa[k] ^ sb[k]);
            break;
        }
    }
    ray_bits_finish(o);                              /* clears the tail an all-ones fill set */
    return o;
}

ray_t* ray_bits_binop_scalar(ray_bits_op_t op, ray_t* a, bool s) {
    bool keep;                                       /* result is a itself, else its negation / a constant */
    switch (op) {
    case RAY_BITS_AND:  if (!s) return ray_bits_const(a->len, false); keep = true; break;
    case RAY_BITS_OR:   if (s)  return ray_bits_const(a->len, true);  keep = true; break;
    case RAY_BITS_XOR:  keep = !s; break;
    default:            keep = s;  break;           /* XNOR */
    }
    if (!keep) return ray_bits_not(a);
    ray_retain(a);
    return a;
}

/* The first and last true rows (c > 0), from the first and last nonzero
 * words. */
static void bits_ends(ray_t* v, int64_t* first, int64_t* last) {
    int64_t nw = ray_bits_nwords(v->len);
    const uint64_t* w = ray_bits_words(v);
    int64_t f = 0, l = nw - 1;
    while (f < nw && !w[f]) f++;
    while (l > f && !w[l]) l--;
    *first = f * 64 + __builtin_ctzll(w[f]);
    *last = l * 64 + 63 - __builtin_clzll(w[l]);
}

bool ray_bits_run_of(ray_t* v, int64_t* lo) {
    int64_t c = ray_bits_count(v);
    if (c == 0) return false;
    int64_t first, last;
    bits_ends(v, &first, &last);
    if (last - first + 1 != c) return false;
    *lo = first;
    return true;
}

ray_t* ray_bits_where(ray_t* v) {
    ray_t* r = ray_vec_new(RAY_I64, ray_bits_count(v));
    if (!r || RAY_IS_ERR(r)) return r ? r : ray_error("oom", NULL);
    r->len = ray_bits_fill_rows(v, (int64_t*)ray_data(r));
    return r;
}

/* Segments [s0, s1) of v's true rows, less `base`, written as lanes of type
 * L from out[j] on; the next j. */
#define BITS_ROWS_SEGS(NAME, L)                                                         \
static int64_t NAME(ray_t* v, int64_t s0, int64_t s1, L* out, int64_t j, int64_t base0) { \
    int64_t n = v->len;                                                                 \
    const uint64_t* w = ray_bits_words(v);                                              \
    const uint8_t* fl = ray_bits_flags(v);                                              \
    for (int64_t s = s0; s < s1; s++) {                                                 \
        if (fl[s] == RAY_BITS_NONE) continue;                                           \
        int64_t base = s * RAY_BITS_SEG_ROWS, rows = ray_bits_seg_rows(n, s);           \
        if (fl[s] == RAY_BITS_ALL) {                                                    \
            for (int64_t i = 0; i < rows; i++) out[j++] = (L)(base - base0 + i);        \
            continue;                                                                   \
        }                                                                               \
        int64_t nw = (rows + 63) >> 6;                                                  \
        for (int64_t k = 0; k < nw; k++) {                                              \
            uint64_t x = w[(base >> 6) + k];                                            \
            int64_t at = base + 64 * k - base0;                                         \
            while (x) {                                                                 \
                out[j++] = (L)(at + __builtin_ctzll(x));                                \
                x &= x - 1;                                                             \
            }                                                                           \
        }                                                                               \
    }                                                                                   \
    return j;                                                                           \
}
BITS_ROWS_SEGS(bits_rows_segs,   int64_t)
BITS_ROWS_SEGS(bits_rows_segs8,  uint8_t)
BITS_ROWS_SEGS(bits_rows_segs16, uint16_t)
BITS_ROWS_SEGS(bits_rows_segs32, uint32_t)
#undef BITS_ROWS_SEGS

/* Segments [s0, s1) into out as lw-byte lanes (8 for plain I64). */
static int64_t bits_rows_any(ray_t* v, int64_t s0, int64_t s1, void* out, uint8_t lw, int64_t j, int64_t base0) {
    switch (lw) {
    case 1:  return bits_rows_segs8(v, s0, s1, (uint8_t*)out, j, base0);
    case 2:  return bits_rows_segs16(v, s0, s1, (uint16_t*)out, j, base0);
    case 4:  return bits_rows_segs32(v, s0, s1, (uint32_t*)out, j, base0);
    default: return bits_rows_segs(v, s0, s1, (int64_t*)out, j, base0);
    }
}

/* The pool's share of the row fill: a task's segments start at the true
 * rows before them (the popcounts' prefix, per 8-segment task). */
typedef struct { ray_t* v; void* out; const int64_t* base; uint8_t lw; int64_t base0; } bits_rows_ctx_t;
static void bits_rows_task(void* vc, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    bits_rows_ctx_t* c = (bits_rows_ctx_t*)vc;
    int64_t s0 = start / RAY_BITS_SEG_ROWS, s1 = (end + RAY_BITS_SEG_ROWS - 1) / RAY_BITS_SEG_ROWS;
    bits_rows_any(c->v, s0, s1, c->out, c->lw, c->base[start / RAY_BITS_BUILD_ROWS], c->base0);
}

/* v's true rows less base0 into out as lw-byte lanes; the number written. */
static int64_t bits_fill_lanes(ray_t* v, void* out, uint8_t lw, int64_t base0) {
    int64_t n = v->len, ns = ray_bits_nsegs(n);
    ray_pool_t* pool = ray_pool_get();
    if (ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD)) {
        int64_t nb = (n + RAY_BITS_BUILD_ROWS - 1) / RAY_BITS_BUILD_ROWS;
        int64_t* base = (int64_t*)ray_alloc_raw((size_t)nb * sizeof(int64_t));
        if (base) {
            const uint16_t* pc = ray_bits_popcnt(v);
            int64_t acc = 0, per = RAY_BITS_BUILD_ROWS / RAY_BITS_SEG_ROWS;
            for (int64_t b = 0; b < nb; b++) {
                base[b] = acc;
                for (int64_t s = b * per; s < (b + 1) * per && s < ns; s++) acc += pc[s];
            }
            bits_rows_ctx_t c = { v, out, base, lw, base0 };
            ray_pool_dispatch(pool, bits_rows_task, &c, n);   /* tasks start on block boundaries */
            ray_free_raw(base);
            return acc;
        }
    }
    return bits_rows_any(v, 0, ns, out, lw, 0, base0);
}

int64_t ray_bits_fill_rows(ray_t* v, int64_t* out) { return bits_fill_lanes(v, out, 8, 0); }

ray_t* ray_bits_where_enc(ray_t* v) {
    int64_t c = ray_bits_count(v);
    if (c == 0) return ray_bits_where(v);
    int64_t first, last;
    bits_ends(v, &first, &last);
    if (c > 1 && last - first + 1 == c) {            /* one run: a Range */
        ray_t* r = ray_range_try(RAY_I64, first, 1, c);
        if (r) return r;
    }
    uint8_t lw = ray_packed_width(RAY_I64, first, last);
    if (!lw) return ray_bits_where(v);
    ray_t* r = ray_packed_new(RAY_I64, lw, first, c);
    if (!r || RAY_IS_ERR(r)) return r ? r : ray_error("oom", NULL);
    bits_fill_lanes(v, r->data, lw, first);
    ray_packed_set_stats(r, first, last, false);
    return r;
}

bool ray_bits_pair(ray_t* a, ray_t* b) {
    bool av = a->type == RAY_BOOL, bv = b->type == RAY_BOOL;
    if (!((av && ray_is_bits(a)) || (bv && ray_is_bits(b)))) return false;
    return (av || a->type == -RAY_BOOL) && (bv || b->type == -RAY_BOOL);
}


/* ---- Producing Bits in the producing loop ---- */

void ray_bits_pack_seg(ray_t* v, int64_t s, const uint8_t* bytes, int64_t rows) {
    uint64_t* w = ray_bits_words(v) + s * RAY_BITS_SEG_WORDS;
    int64_t nw = (rows + 63) >> 6, c = 0;
    for (int64_t k = 0; k < nw; k++) {
        int64_t take = rows - 64 * k < 64 ? rows - 64 * k : 64;
        w[k] = pack_word(bytes + 64 * k, take);
        c += __builtin_popcountll(w[k]);
    }
    ray_bits_popcnt(v)[s] = (uint16_t)c;
    ray_bits_flags(v)[s] = c == 0 ? RAY_BITS_NONE : c == rows ? RAY_BITS_ALL : RAY_BITS_MIX;
}

void ray_bits_seal(ray_t* v) {
    const uint16_t* pc = ray_bits_popcnt(v);
    int64_t total = 0, ns = ray_bits_nsegs(v->len);
    for (int64_t s = 0; s < ns; s++) total += pc[s];
    v->stat_lo = total;
    v->stat_hi = 0;
}

typedef struct {
    ray_t*           v;
    ray_bits_fill_fn fill;
    void*            ctx;
    _Atomic(bool)    stop;
} bits_build_ctx_t;

static void bits_build_task(void* vc, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    bits_build_ctx_t* c = (bits_build_ctx_t*)vc;
    uint8_t buf[RAY_BITS_BUILD_ROWS] __attribute__((aligned(64)));
    for (int64_t b = start; b < end; b += RAY_BITS_BUILD_ROWS) {
        if (atomic_load_explicit(&c->stop, memory_order_relaxed)) return;
        int64_t rows = end - b < RAY_BITS_BUILD_ROWS ? end - b : RAY_BITS_BUILD_ROWS;
        if (!c->fill(c->ctx, b, rows, buf)) {
            atomic_store_explicit(&c->stop, true, memory_order_relaxed);
            return;
        }
        for (int64_t o = 0; o < rows; o += RAY_BITS_SEG_ROWS)
            ray_bits_pack_seg(c->v, (b + o) / RAY_BITS_SEG_ROWS, buf + o,
                              rows - o < RAY_BITS_SEG_ROWS ? rows - o : RAY_BITS_SEG_ROWS);
    }
}
_Static_assert(RAY_BITS_BUILD_ROWS == RAY_DISPATCH_MORSELS * RAY_MORSEL_ELEMS,
               "a build block is one pool task grain: tasks start on block boundaries");

bool ray_bits_build_into(ray_t* v, ray_bits_fill_fn fill, void* ctx, bool par) {
    int64_t n = v->len;
    if (n == 0) return true;
    bits_build_ctx_t c = { .v = v, .fill = fill, .ctx = ctx };
    atomic_init(&c.stop, false);
    ray_pool_t* pool = par ? ray_pool_get() : NULL;
    if (ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD))
        ray_pool_dispatch(pool, bits_build_task, &c, n);   /* tasks start on block boundaries */
    else
        bits_build_task(&c, 0, 0, n);
    if (atomic_load_explicit(&c.stop, memory_order_relaxed)) return false;
    ray_bits_seal(v);
    return true;
}

ray_t* ray_bits_build(int64_t n, ray_bits_fill_fn fill, void* ctx, bool par) {
    ray_t* v = ray_bits_new(n);
    if (!v || RAY_IS_ERR(v) || n == 0) return v;
    if (!ray_bits_build_into(v, fill, ctx, par)) {
        ray_release(v);
        return ray_error("cancel", NULL);
    }
    return v;
}

/* ---- Shape ops ---- */

#define BITS_GATHER_BODY(IDX_T)                                                   \
    ray_t* o = ray_bits_new(n);                                                   \
    if (!o || RAY_IS_ERR(o) || n == 0) return o;                                  \
    const uint64_t* src = ray_bits_words(v);                                      \
    uint64_t* dst = ray_bits_words(o);                                            \
    for (int64_t k = 0; 64 * k < n; k++) {                                        \
        int64_t m = n - 64 * k < 64 ? n - 64 * k : 64;                            \
        const IDX_T* ix = idx + 64 * k;                                           \
        uint64_t w = 0;                                                           \
        for (int64_t i = 0; i < m; i++) {                                         \
            int64_t r = (int64_t)ix[i];                                           \
            w |= ((src[r >> 6] >> (r & 63)) & 1u) << i;                           \
        }                                                                         \
        dst[k] = w;                                                               \
    }                                                                             \
    ray_bits_finish(o);                                                           \
    return o;

ray_t* ray_bits_gather(ray_t* v, const int64_t* idx, int64_t n) { BITS_GATHER_BODY(int64_t) }

/* n rows of b (any encoding) from row `from` into o's words at bit `at`. */
static void bits_append(ray_t* o, int64_t at, ray_t* b, int64_t from, int64_t n) {
    uint64_t* w = ray_bits_words(o);
    if (ray_is_bits(b)) {
        const uint64_t* sw = ray_bits_words(b);
        for (int64_t i = 0; i < n; ) {
            int64_t r = from + i, d = at + i;
            /* take up to the next word boundary of either side */
            int64_t m = 64 - (r & 63);
            if (64 - (d & 63) < m) m = 64 - (d & 63);
            if (n - i < m) m = n - i;
            uint64_t x = sw[r >> 6] >> (r & 63);
            if (m < 64) x &= (1ULL << m) - 1;
            w[d >> 6] |= x << (d & 63);
            i += m;
        }
        return;
    }
    const uint8_t* p = (const uint8_t*)ray_data(b);   /* plain bytes: no decode */
    for (int64_t i = 0; i < n; i++)
        if (p[from + i]) w[(at + i) >> 6] |= 1ULL << ((at + i) & 63);
}

ray_t* ray_bits_concat(ray_t* a, ray_t* b) {
    int64_t na = a->len, nb = b->len;
    ray_t* o = ray_bits_new(na + nb);
    if (!o || RAY_IS_ERR(o)) return o;
    bits_append(o, 0, a, 0, na);
    bits_append(o, na, b, 0, nb);
    ray_bits_finish(o);
    return o;
}

static inline uint64_t bitrev64(uint64_t x) {
#if defined(__has_builtin) && __has_builtin(__builtin_bitreverse64)
    return __builtin_bitreverse64(x);
#else
    x = ((x >> 1) & 0x5555555555555555ULL) | ((x & 0x5555555555555555ULL) << 1);
    x = ((x >> 2) & 0x3333333333333333ULL) | ((x & 0x3333333333333333ULL) << 2);
    x = ((x >> 4) & 0x0F0F0F0F0F0F0F0FULL) | ((x & 0x0F0F0F0F0F0F0F0FULL) << 4);
    return __builtin_bswap64(x);
#endif
}

ray_t* ray_bits_reverse(ray_t* v) {
    int64_t n = v->len;
    ray_t* o = ray_bits_new(n);
    if (!o || RAY_IS_ERR(o) || n == 0) return o;
    const uint64_t* src = ray_bits_words(v);
    uint64_t* dst = ray_bits_words(o);
    int64_t nw = ray_bits_nwords(n), pad = nw * 64 - n;   /* reversed words put row n-1 at bit pad */
    for (int64_t k = 0; k < nw; k++) dst[nw - 1 - k] = bitrev64(src[k]);
    if (pad) {                                             /* shift the whole run down by pad bits */
        for (int64_t k = 0; k < nw; k++) {
            uint64_t hi = k + 1 < nw ? dst[k + 1] << (64 - pad) : 0;
            dst[k] = (dst[k] >> pad) | hi;
        }
    }
    ray_bits_finish(o);
    return o;
}

void ray_bits_widen(ray_t* v, int64_t start, int64_t n, int8_t type, void* out) {
    const uint64_t* w = ray_bits_words(v);
#define BITS_WIDEN(T) do { T* o = (T*)out;                                      \
        for (int64_t i = 0; i < n; i++) { int64_t r = start + i;                \
            o[i] = (T)((w[r >> 6] >> (r & 63)) & 1u); } } while (0)
    switch (type) {
    case RAY_BOOL: case RAY_U8:            ray_bits_decode_range(v, start, n, (uint8_t*)out); break;
    case RAY_I16:                          BITS_WIDEN(int16_t); break;
    case RAY_I32: case RAY_DATE: case RAY_TIME: BITS_WIDEN(int32_t); break;
    case RAY_F32:                          BITS_WIDEN(float); break;
    case RAY_F64:                          BITS_WIDEN(double); break;
    default:                               BITS_WIDEN(int64_t); break;   /* I64, TIMESTAMP */
    }
#undef BITS_WIDEN
}

/* Rows [lo, hi) of the words set: partial edge words, whole words between. */
static void bits_set_run(uint64_t* w, int64_t lo, int64_t hi) {
    if (lo >= hi) return;
    int64_t wl = lo >> 6, wh = (hi - 1) >> 6;
    uint64_t ml = ~0ULL << (lo & 63), mh = ~0ULL >> (63 - ((hi - 1) & 63));
    if (wl == wh) { w[wl] |= ml & mh; return; }
    w[wl] |= ml;
    if (wh > wl + 1) memset(w + wl + 1, 0xFF, (size_t)(wh - wl - 1) * 8);
    w[wh] |= mh;
}

ray_t* ray_bits_run(int64_t n, int64_t lo, int64_t hi, bool outside) {
    ray_t* o = ray_bits_new(n);
    if (!o || RAY_IS_ERR(o) || n == 0) return o;
    uint64_t* w = ray_bits_words(o);
    if (outside) { bits_set_run(w, 0, lo); bits_set_run(w, hi, n); }
    else bits_set_run(w, lo, hi);
    ray_bits_finish(o);
    return o;
}

ray_t* ray_bits_sorted(int64_t n, int64_t c, bool desc) {
    ray_t* o = ray_bits_new(n);
    if (!o || RAY_IS_ERR(o) || n == 0 || c == 0) return o;
    uint64_t* w = ray_bits_words(o);
    int64_t lo = desc ? 0 : n - c, hi = desc ? c : n;   /* the true rows [lo, hi) */
    for (int64_t i = lo; i < hi; ) {
        if ((i & 63) == 0 && hi - i >= 64) { w[i >> 6] = ~0ULL; i += 64; continue; }
        w[i >> 6] |= 1ULL << (i & 63);
        i++;
    }
    ray_bits_finish(o);
    return o;
}

/* The rows whose bit equals `val`, ascending, from row 0, into out. */
static int64_t bits_rows_eq(ray_t* v, bool val, int64_t* out) {
    const uint64_t* w = ray_bits_words(v);
    int64_t n = v->len, j = 0, nw = ray_bits_nwords(n);
    for (int64_t k = 0; k < nw; k++) {
        uint64_t x = val ? w[k] : ~w[k];
        if (k == nw - 1 && (n & 63)) x &= (1ULL << (n & 63)) - 1;
        while (x) { out[j++] = 64 * k + __builtin_ctzll(x); x &= x - 1; }
    }
    return j;
}

ray_t* ray_bits_sort_idx(ray_t* v, bool desc) {
    int64_t n = v->len, c = ray_bits_count(v);
    ray_t* r = ray_vec_new(RAY_I64, n);
    if (!r || RAY_IS_ERR(r)) return r ? r : ray_error("oom", NULL);
    int64_t* out = (int64_t*)ray_data(r);
    int64_t j = bits_rows_eq(v, desc, out);
    bits_rows_eq(v, !desc, out + j);
    (void)c;
    r->len = n;
    return r;
}

/* a (op b) packed word by word into a fresh Bits vector, summaries per
 * segment in the same pass.  op < 0: a alone, negated when op == -2. */
static ray_t* bits_pack_bytes(int op, const uint8_t* a, const uint8_t* b, int64_t n) {
    ray_t* o = ray_bits_new(n);
    if (!o || RAY_IS_ERR(o) || n == 0) return o;
    uint64_t* w = ray_bits_words(o);
    uint8_t*  fl = ray_bits_flags(o);
    uint16_t* pc = ray_bits_popcnt(o);
    int64_t total = 0, ns = ray_bits_nsegs(n);
    for (int64_t s = 0; s < ns; s++) {
        int64_t rows = ray_bits_seg_rows(n, s), base = s * RAY_BITS_SEG_ROWS, c = 0;
        for (int64_t k = 0; 64 * k < rows; k++) {
            int64_t r = base + 64 * k, take = rows - 64 * k < 64 ? rows - 64 * k : 64;
            uint64_t x = pack_word(a + r, take);
            switch (op) {
            case RAY_BITS_AND:  x &= pack_word(b + r, take); break;
            case RAY_BITS_OR:   x |= pack_word(b + r, take); break;
            case RAY_BITS_XOR:  x ^= pack_word(b + r, take); break;
            case RAY_BITS_XNOR: x = ~(x ^ pack_word(b + r, take)); break;
            case -2:            x = ~x; break;
            default:            break;
            }
            if (take < 64) x &= (1ULL << take) - 1;
            w[r >> 6] = x;
            c += __builtin_popcountll(x);
        }
        pc[s] = (uint16_t)c;
        fl[s] = c == 0 ? RAY_BITS_NONE : c == rows ? RAY_BITS_ALL : RAY_BITS_MIX;
        total += c;
    }
    o->stat_lo = total;
    o->stat_hi = 0;
    return o;
}

ray_t* ray_bits_of_bytes(const uint8_t* a, int64_t n, bool neg) {
    return bits_pack_bytes(neg ? -2 : -1, a, NULL, n);
}

ray_t* ray_bits_of_bytes2(ray_bits_op_t op, const uint8_t* a, const uint8_t* b, int64_t n) {
    return bits_pack_bytes((int)op, a, b, n);
}

void ray_bits_check_pin(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (!d || RAY_IS_ERR(d) || d->len != v->len) return;
    const uint8_t* p = (const uint8_t*)d->data;
    for (int64_t i = 0; i < v->len; i++) {
        if ((p[i] != 0) != ray_bits_get(v, i)) {
            fprintf(stderr, "bits: row %lld of a Bits vector's pinned decode was written in place "
                            "(a writer must ray_cow first)\n", (long long)i);
            abort();
        }
    }
}
