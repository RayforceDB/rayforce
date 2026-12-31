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
#include "store/enc.h"
#include <rayforce.h>
#include <string.h>

static inline uint64_t tmask(int T) { return T == 64 ? ~0ull : ((1ull << T) - 1); }
static inline int64_t pad8(int64_t x) { return (x + 7) & ~(int64_t)7; }

/* ---- buffer ---- */
void ray_enc_buf_free(ray_enc_buf_t* b) {
    if (b->p) ray_free_raw(b->p);
    b->p = NULL; b->len = b->cap = 0; b->oom = false;
}

bool ray_enc_buf_put(ray_enc_buf_t* b, const void* src, size_t n) {
    if (b->oom) return false;
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->len + n) cap *= 2;
        void* p = ray_realloc_raw(b->p, cap);
        if (!p) { b->oom = true; return false; }
        b->p = p; b->cap = cap;
    }
    if (src) memcpy(b->p + b->len, src, n); else memset(b->p + b->len, 0, n);
    b->len += n;
    return true;
}

bool ray_enc_buf_pad8(ray_enc_buf_t* b) {
    size_t want = (size_t)pad8((int64_t)b->len);
    return ray_enc_buf_put(b, NULL, want - b->len);
}

/* ---- sizes ---- */
int64_t ray_enc_size_raw(int n, int T) { return pad8((int64_t)n * T / 8); }
int64_t ray_enc_size_const(void)       { return 8; }
int64_t ray_enc_size_for(int w)        { return 8 + (int64_t)ray_enc_packed_bytes(w); }
int64_t ray_enc_size_delta(int T, int w) {
    return 8 + 8 * (int64_t)(RAY_ENC_VEC / T) + (int64_t)ray_enc_packed_bytes(w);
}

int ray_enc_for_width(const uint64_t* v, int n, ray_enc_kind_t k, uint64_t* base) {
    ray_enc_stats_t s;
    ray_enc_stats(v, n, k, &s);
    *base = s.min & tmask(k.T);          /* canonical: a T-bit pattern */
    uint64_t range = (s.max - s.min) & tmask(k.T);
    return ray_enc_bitlen(range);
}

/* d[i] = (bits(v[i]) - bits(v[i-L])) mod 2^T for i >= L over the vector
 * padded to 1024 with its last value; dbase = unsigned min of d[L..1023];
 * width = bit length of the unsigned max of (d - dbase) mod 2^T. */
static void delta_fill(const uint64_t* v, int n, int T, uint64_t* d) {
    const int L = RAY_ENC_VEC / T;
    const uint64_t m = tmask(T);
    uint64_t last = n ? v[n - 1] & m : 0;
    for (int i = L; i < RAY_ENC_VEC; i++) {
        uint64_t a = i < n ? v[i] & m : last, b = (i - L) < n ? v[i - L] & m : last;
        d[i] = (a - b) & m;
    }
}

/* delta_fill's d, read in place: rows [L, a) take v on both sides, rows
 * [a, e) the padding on the left; past e = n + L both sides are padding,
 * so those deltas are 0 (then the minimum is 0). */
int ray_enc_delta_width(const uint64_t* v, int n, ray_enc_kind_t k, uint64_t* dbase) {
    const int T = k.T, L = RAY_ENC_VEC / T;
    const uint64_t m = tmask(T);
    const uint64_t last = n ? v[n - 1] & m : 0;
    const int a = n > L ? n : L, e = n + L < RAY_ENC_VEC ? n + L : RAY_ENC_VEC;
    uint64_t mn = 0, mx = 0;
    if (e == RAY_ENC_VEC) {
        mn = ~0ull;
        for (int i = L; i < a; i++) { uint64_t d = (v[i] - v[i - L]) & m; mn = d < mn ? d : mn; }
        for (int i = a; i < e; i++) { uint64_t d = (last - v[i - L]) & m; mn = d < mn ? d : mn; }
    }
    for (int i = L; i < a; i++) { uint64_t r = (((v[i] - v[i - L]) & m) - mn) & m; mx = r > mx ? r : mx; }
    for (int i = a; i < e; i++) { uint64_t r = (((last - v[i - L]) & m) - mn) & m; mx = r > mx ? r : mx; }
    *dbase = mn;
    return ray_enc_bitlen(mx);
}

/* ---- slots ---- */
static const ray_enc_kind_t K_U16 = { 16, false, false };
static const ray_enc_kind_t K_U32 = { 32, false, false };
static const ray_enc_kind_t K_I64 = { 64, true,  false };
static const ray_enc_kind_t K_U8  = { 8,  false, false };

/* Kind of a child slot's values given the parent's kind. */
static ray_enc_kind_t slot_child_kind(ray_enc_slot_t child, ray_enc_kind_t parent) {
    switch (child) {
    case RAY_ENC_SLOT_RLE_ENDS: return K_U16;
    case RAY_ENC_SLOT_CODES:    return K_U32;
    case RAY_ENC_SLOT_ALP_INTS: return K_I64;      /* signed: spec erratum E-P5-1 */
    case RAY_ENC_SLOT_ALP_RD_LEFT: return K_U8;
    case RAY_ENC_SLOT_FSST_LENGTHS: return K_U32;
    default:                    return parent;   /* RLE values: enclosing kind */
    }
}

/* Is `enc` legal for (slot, depth)?  DICT also needs a dictionary. */
static bool enc_legal(uint8_t enc, ray_enc_slot_t slot, int depth, ray_enc_kind_t k,
                      const ray_enc_dict_t* dict) {
    if (depth >= RAY_ENC_DEPTH_MAX && enc != RAY_ENC_RAW && enc != RAY_ENC_FOR_BP) return false;
    switch (slot) {
    case RAY_ENC_SLOT_TOP:
        if (k.is_float)                      /* ALP / ALP_RD live in enc_alp.c */
            return enc == RAY_ENC_RAW || enc == RAY_ENC_CONST || enc == RAY_ENC_RLE ||
                   (enc == RAY_ENC_DICT && dict && dict->n > 0);
        if (enc == RAY_ENC_DELTA_BP) return k.is_signed;          /* integer and temporal only */
        if (enc == RAY_ENC_DICT) return k.is_signed && dict && dict->n > 0;
        return enc == RAY_ENC_RAW || enc == RAY_ENC_CONST || enc == RAY_ENC_FOR_BP || enc == RAY_ENC_RLE;
    case RAY_ENC_SLOT_RLE_VALUES:
        return enc == RAY_ENC_RAW || (enc == RAY_ENC_FOR_BP && !k.is_float);
    case RAY_ENC_SLOT_RLE_ENDS:
        return enc == RAY_ENC_RAW || enc == RAY_ENC_FOR_BP || enc == RAY_ENC_DELTA_BP;
    case RAY_ENC_SLOT_CODES:
        return enc == RAY_ENC_RAW || enc == RAY_ENC_FOR_BP || enc == RAY_ENC_RLE;
    case RAY_ENC_SLOT_ALP_INTS:
        return enc == RAY_ENC_RAW || enc == RAY_ENC_FOR_BP || enc == RAY_ENC_DELTA_BP || enc == RAY_ENC_RLE;
    case RAY_ENC_SLOT_ALP_RD_LEFT:
        return enc == RAY_ENC_RAW || enc == RAY_ENC_FOR_BP || enc == RAY_ENC_RLE;
    case RAY_ENC_SLOT_FSST_LENGTHS:
        return enc == RAY_ENC_RAW || enc == RAY_ENC_FOR_BP;
    }
    return false;
}

/* ---- RLE and DICT helpers ---- */
static int rle_split(const uint64_t* v, int n, uint64_t* vals, uint64_t* ends) {
    int r = 0;
    for (int i = 0; i < n; i++) {
        if (i == 0 || v[i] != v[i - 1]) vals[r++] = v[i];
        ends[r - 1] = (uint64_t)(i + 1);
    }
    return r;
}

/* The product's top bits, which every bit of x reaches (patterns that differ
 * only in their high bits, as integral doubles do, spread too); mask + 1 is
 * a power of two of at least 16. */
static inline uint64_t dict_slot(uint64_t x, uint64_t mask) {
    return (x * 0x9E3779B97F4A7C15ull) >> __builtin_clzll(mask);
}

uint32_t* ray_enc_dict_index(const uint64_t* v, uint32_t n, uint64_t* mask) {
    uint64_t cap = 16;
    while (cap < 2 * (uint64_t)n) cap *= 2;
    uint32_t* ix = ray_calloc_raw((size_t)cap * sizeof *ix);
    if (!ix) return NULL;
    *mask = cap - 1;
    for (uint32_t c = 0; c < n; c++) {
        uint64_t s = dict_slot(v[c], *mask);
        while (ix[s]) s = (s + 1) & *mask;
        ix[s] = c + 1;
    }
    return ix;
}

static bool dict_codes(const uint64_t* v, int n, ray_enc_kind_t k,
                       const ray_enc_dict_t* d, uint64_t* codes) {
    if (d->ix) {                                        /* the patterns are distinct: equal pattern, same code */
        for (int i = 0; i < n; i++) {
            uint64_t s = dict_slot(v[i], d->mask);
            uint32_t c;
            while ((c = d->ix[s]) && d->v[c - 1] != v[i]) s = (s + 1) & d->mask;
            if (!c) return false;                       /* not in dictionary */
            codes[i] = c - 1;
        }
        return true;
    }
    for (int i = 0; i < n; i++) {                       /* lower bound on the order keys */
        const uint64_t x = ray_enc_okey(v[i], k);
        uint32_t lo = 0, len = d->n;
        while (len > 1) {
            uint32_t half = len / 2;
            lo = ray_enc_okey(d->v[lo + half - 1], k) < x ? lo + half : lo;
            len -= half;
        }
        if (len == 1 && ray_enc_okey(d->v[lo], k) < x) lo++;
        if (lo >= d->n || d->v[lo] != v[i]) return false;   /* not in dictionary */
        codes[i] = lo;
    }
    return true;
}

/* A vector's dictionary codes, extrema and delta width, each worked out
 * once for the size model and the writer.  Codes: state 0 not yet, 1
 * found, -1 a value outside the dictionary. */
typedef struct {
    uint64_t codes[RAY_ENC_VEC]; int state;
    bool st_have, dw_have;
    ray_enc_stats_t st;
    int dw; uint64_t dbase;
} vec_memo_t;

static void memo_init(vec_memo_t* m) { m->state = 0; m->st_have = m->dw_have = false; }

static const uint64_t* dict_codes_memo(const uint64_t* v, int n, ray_enc_kind_t k,
                                       const ray_enc_dict_t* d, vec_memo_t* memo) {
    if (!memo->state) memo->state = dict_codes(v, n, k, d, memo->codes) ? 1 : -1;
    return memo->state > 0 ? memo->codes : NULL;
}

static const ray_enc_stats_t* stats_memo(const uint64_t* v, int n, ray_enc_kind_t k, vec_memo_t* m) {
    if (!m->st_have) { ray_enc_stats(v, n, k, &m->st); m->st_have = true; }
    return &m->st;
}

/* ray_enc_for_width and ray_enc_delta_width, through the memo */
static int for_width_memo(const uint64_t* v, int n, ray_enc_kind_t k, vec_memo_t* m, uint64_t* base) {
    const ray_enc_stats_t* s = stats_memo(v, n, k, m);
    *base = s->min & tmask(k.T);
    return ray_enc_bitlen((s->max - s->min) & tmask(k.T));
}
static int delta_width_memo(const uint64_t* v, int n, ray_enc_kind_t k, vec_memo_t* m, uint64_t* dbase) {
    if (!m->dw_have) { m->dw = ray_enc_delta_width(v, n, k, &m->dbase); m->dw_have = true; }
    *dbase = m->dbase;
    return m->dw;
}

static int64_t hdr(int depth) { return depth > 0 ? 8 : 0; }

/* Size of encoding `enc` for v, or -1 if not applicable. */
static int64_t enc_size(uint8_t enc, const uint64_t* v, int n, ray_enc_kind_t k,
                        ray_enc_slot_t slot, int depth, const ray_enc_dict_t* dict,
                        vec_memo_t* memo, uint8_t* width) {
    uint64_t base;
    *width = 0;
    switch (enc) {
    case RAY_ENC_RAW:   return ray_enc_size_raw(n, k.T);
    case RAY_ENC_CONST: return stats_memo(v, n, k, memo)->all_equal ? ray_enc_size_const() : -1;
    case RAY_ENC_FOR_BP: { int w = for_width_memo(v, n, k, memo, &base); *width = (uint8_t)w; return ray_enc_size_for(w); }
    case RAY_ENC_DELTA_BP: { int w = delta_width_memo(v, n, k, memo, &base); *width = (uint8_t)w; return ray_enc_size_delta(k.T, w); }
    case RAY_ENC_RLE: {
        if (depth + 1 > RAY_ENC_DEPTH_MAX) return -1;
        uint64_t vals[RAY_ENC_VEC], ends[RAY_ENC_VEC];   /* locals: children recurse */
        int r = rle_split(v, n, vals, ends);
        ray_enc_kind_t vk = slot_child_kind(RAY_ENC_SLOT_RLE_VALUES, k);
        ray_enc_choice_t cv = ray_enc_choose(vals, r, vk, RAY_ENC_SLOT_RLE_VALUES, depth + 1, NULL);
        ray_enc_choice_t ce = ray_enc_choose(ends, r, K_U16, RAY_ENC_SLOT_RLE_ENDS, depth + 1, NULL);
        return 8 + cv.bytes + ce.bytes;
    }
    case RAY_ENC_DICT: {
        if (!dict) return -1;                                         /* never dereference a missing dictionary */
        const uint64_t* codes = dict_codes_memo(v, n, k, dict, memo);
        if (!codes) return -1;
        ray_enc_choice_t cc = ray_enc_choose(codes, n, K_U32, RAY_ENC_SLOT_CODES, depth + 1, NULL);
        return cc.bytes;
    }
    }
    return -1;
}

static ray_enc_choice_t choose_memo(const uint64_t* v, int n, ray_enc_kind_t k,
                                    ray_enc_slot_t slot, int depth,
                                    const ray_enc_dict_t* dict, vec_memo_t* memo) {
    static const uint8_t order[] = { RAY_ENC_RAW, RAY_ENC_CONST, RAY_ENC_FOR_BP,
                                     RAY_ENC_DELTA_BP, RAY_ENC_RLE, RAY_ENC_DICT };
    uint8_t w;
    int64_t raw = ray_enc_size_raw(n, k.T);
    ray_enc_choice_t best = { RAY_ENC_RAW, 0, raw };
    for (size_t i = 1; i < sizeof order; i++) {
        uint8_t e = order[i];
        if (!enc_legal(e, slot, depth, k, dict)) continue;
        int64_t sz = enc_size(e, v, n, k, slot, depth, dict, memo, &w);
        if (sz >= 0 && sz < best.bytes) { best.enc = e; best.width = w; best.bytes = sz; }
    }
    if (best.enc != RAY_ENC_RAW && best.bytes * 8 > raw * 7) {   /* need >= 1/8 gain */
        best.enc = RAY_ENC_RAW; best.width = 0; best.bytes = raw;
    }
    best.bytes += hdr(depth);
    return best;
}

ray_enc_choice_t ray_enc_choose(const uint64_t* v, int n, ray_enc_kind_t k,
                                ray_enc_slot_t slot, int depth,
                                const ray_enc_dict_t* dict) {
    vec_memo_t memo; memo_init(&memo);
    return choose_memo(v, n, k, slot, depth, dict, &memo);
}

/* ---- writers ---- */
static bool put_u64(ray_enc_buf_t* b, uint64_t x) { return ray_enc_buf_put(b, &x, 8); }

static bool write_raw(const uint64_t* v, int n, int T, ray_enc_buf_t* b) {
    for (int i = 0; i < n; i++) if (!ray_enc_buf_put(b, &v[i], (size_t)T / 8)) return false;
    return ray_enc_buf_pad8(b);
}

static bool write_packed(const uint64_t* u, int T, int w, ray_enc_buf_t* b) {
    size_t at = b->len;
    if (!ray_enc_buf_put(b, NULL, ray_enc_packed_bytes(w))) return false;
    ray_enc_pack(u, T, w, b->p + at);
    return true;
}

static bool write_body(uint8_t enc, uint8_t w, const uint64_t* v, int n, ray_enc_kind_t k,
                       ray_enc_slot_t slot, int depth, const ray_enc_dict_t* dict,
                       vec_memo_t* memo, ray_enc_buf_t* b) {
    const uint64_t m = tmask(k.T);
    switch (enc) {
    case RAY_ENC_RAW:   return write_raw(v, n, k.T, b);
    case RAY_ENC_CONST: return write_raw(v, 1, k.T, b);
    case RAY_ENC_FOR_BP: {
        uint64_t base; (void)for_width_memo(v, n, k, memo, &base);
        base &= m;
        uint64_t u[RAY_ENC_VEC];
        for (int i = 0; i < RAY_ENC_VEC; i++) u[i] = i < n ? (((v[i] & m) - base) & m) : 0;  /* pad: base */
        return put_u64(b, base) && write_packed(u, k.T, w, b);
    }
    case RAY_ENC_DELTA_BP: {
        const int L = RAY_ENC_VEC / k.T;
        uint64_t dbase; (void)delta_width_memo(v, n, k, memo, &dbase);
        uint64_t d[RAY_ENC_VEC], r[RAY_ENC_VEC];
        delta_fill(v, n, k.T, d);
        uint64_t last = n ? v[n - 1] & m : 0;
        dbase &= m;
        if (!put_u64(b, dbase)) return false;
        for (int l = 0; l < L; l++) if (!put_u64(b, (l < n ? v[l] & m : last))) return false;
        for (int i = 0; i < RAY_ENC_VEC; i++) r[i] = i < L ? 0 : ((d[i] - dbase) & m);
        return write_packed(r, k.T, w, b);
    }
    case RAY_ENC_RLE: {
        uint64_t vals[RAY_ENC_VEC], ends[RAY_ENC_VEC];
        int nr = rle_split(v, n, vals, ends);
        uint32_t hdrw[2] = { (uint32_t)nr, 0 };
        ray_enc_choice_t c;
        ray_enc_kind_t vk = slot_child_kind(RAY_ENC_SLOT_RLE_VALUES, k);
        return ray_enc_buf_put(b, hdrw, 8)
            && ray_enc_write(vals, nr, vk, RAY_ENC_SLOT_RLE_VALUES, depth + 1, NULL, b, &c)
            && ray_enc_write(ends, nr, K_U16, RAY_ENC_SLOT_RLE_ENDS, depth + 1, NULL, b, &c);
    }
    case RAY_ENC_DICT: {
        if (!dict) return false;                                      /* never dereference a missing dictionary */
        const uint64_t* codes = dict_codes_memo(v, n, k, dict, memo);
        if (!codes) return false;
        ray_enc_choice_t c;
        return ray_enc_write(codes, n, K_U32, RAY_ENC_SLOT_CODES, depth + 1, NULL, b, &c);
    }
    }
    return false;
}

bool ray_enc_write(const uint64_t* v, int n, ray_enc_kind_t k,
                   ray_enc_slot_t slot, int depth, const ray_enc_dict_t* dict,
                   ray_enc_buf_t* out, ray_enc_choice_t* chosen) {
    if (n < 0 || n > RAY_ENC_VEC) return false;
    vec_memo_t memo; memo_init(&memo);
    ray_enc_choice_t c = choose_memo(v, n, k, slot, depth, dict, &memo);
    size_t at = out->len;
    if (depth > 0) {
        uint8_t h[8] = { c.enc, c.width, 0, 0, 0, 0, 0, 0 };
        if (!ray_enc_buf_put(out, h, 8)) { out->len = at; return false; }
    }
    size_t body_at = out->len;
    if (!write_body(c.enc, c.width, v, n, k, slot, depth, dict, &memo, out)) { out->len = at; return false; }
    if (depth > 0) {
        uint32_t bb = (uint32_t)(out->len - body_at);
        memcpy(out->p + at + 4, &bb, 4);
    }
    if ((int64_t)(out->len - at) != c.bytes) { out->len = at; return false; }   /* size model and writer agree */
    if (chosen) *chosen = c;
    return true;
}

bool ray_enc_write_as(uint8_t enc, const uint64_t* v, int n, ray_enc_kind_t k,
                      const ray_enc_dict_t* dict, ray_enc_buf_t* out, ray_enc_choice_t* chosen) {
    if (n < 0 || n > RAY_ENC_VEC) return false;
    if (enc > RAY_ENC_DICT || !enc_legal(enc, RAY_ENC_SLOT_TOP, 0, k, dict)) return false;
    uint8_t w;
    vec_memo_t memo; memo_init(&memo);
    int64_t sz = enc_size(enc, v, n, k, RAY_ENC_SLOT_TOP, 0, dict, &memo, &w);
    if (sz < 0) return false;
    size_t at = out->len;
    if (!write_body(enc, w, v, n, k, RAY_ENC_SLOT_TOP, 0, dict, &memo, out)) { out->len = at; return false; }
    if ((int64_t)(out->len - at) != sz) { out->len = at; return false; }     /* size model and writer agree */
    if (chosen) { chosen->enc = enc; chosen->width = w; chosen->bytes = sz; }
    return true;
}

int64_t ray_enc_body_size(uint8_t enc, const uint64_t* v, int n, ray_enc_kind_t k,
                          const ray_enc_dict_t* dict) {
    if (n < 0 || n > RAY_ENC_VEC || enc > RAY_ENC_DICT || !enc_legal(enc, RAY_ENC_SLOT_TOP, 0, k, dict)) return -1;
    uint8_t w;
    vec_memo_t memo; memo_init(&memo);
    return enc_size(enc, v, n, k, RAY_ENC_SLOT_TOP, 0, dict, &memo, &w);
}

/* ---- readers ----
 * The bodies are ours (written by ray_enc_write): they are read as
 * written, every count and offset taken from the body. */
static void get_raw(const uint8_t* p, int n, int T, uint64_t* out) {
    for (int i = 0; i < n; i++) {
        uint64_t x = 0; memcpy(&x, p + (size_t)i * (size_t)T / 8, (size_t)T / 8); out[i] = x;
    }
}

static int64_t read_body(const uint8_t* p, size_t avail, uint8_t enc, uint8_t w, int n,
                         ray_enc_kind_t k, ray_enc_slot_t slot, int depth,
                         const ray_enc_dict_t* dict, uint64_t* out) {
    const uint64_t m = tmask(k.T);
    (void)slot;
    switch (enc) {
    case RAY_ENC_RAW:
        get_raw(p, n, k.T, out);
        return ray_enc_size_raw(n, k.T);
    case RAY_ENC_CONST: {
        uint64_t x;
        get_raw(p, 1, k.T, &x);
        for (int i = 0; i < n; i++) out[i] = x;
        return ray_enc_size_raw(1, k.T);
    }
    case RAY_ENC_FOR_BP: {
        uint64_t base; memcpy(&base, p, 8);
        uint64_t u[RAY_ENC_VEC];
        ray_enc_unpack(p + 8, k.T, w, u);
        for (int i = 0; i < n; i++) out[i] = (base + u[i]) & m;
        return ray_enc_size_for(w);
    }
    case RAY_ENC_DELTA_BP: {
        const int L = RAY_ENC_VEC / k.T;
        uint64_t dbase; memcpy(&dbase, p, 8);
        uint64_t full[RAY_ENC_VEC], r[RAY_ENC_VEC];
        for (int l = 0; l < L; l++) memcpy(&full[l], p + 8 + 8 * (size_t)l, 8);
        ray_enc_unpack(p + 8 + 8 * (size_t)L, k.T, w, r);
        for (int i = L; i < RAY_ENC_VEC; i++) full[i] = (full[i - L] + dbase + r[i]) & m;
        memcpy(out, full, sizeof(uint64_t) * (size_t)n);
        return ray_enc_size_delta(k.T, w);
    }
    case RAY_ENC_RLE: {
        uint32_t nr; memcpy(&nr, p, 4);
        uint64_t vals[RAY_ENC_VEC], ends[RAY_ENC_VEC];
        ray_enc_kind_t vk = slot_child_kind(RAY_ENC_SLOT_RLE_VALUES, k);
        int64_t a = ray_enc_read(p + 8, avail - 8, 0, 0, (int)nr, vk, RAY_ENC_SLOT_RLE_VALUES, depth + 1,
                                 NULL, vals);
        int64_t e = ray_enc_read(p + 8 + a, avail - 8 - (size_t)a, 0, 0, (int)nr, K_U16, RAY_ENC_SLOT_RLE_ENDS, depth + 1, NULL, ends);
        uint64_t prev = 0;
        for (uint32_t i = 0; i < nr; i++) {
            for (uint64_t j = prev; j < ends[i]; j++) out[j] = vals[i];
            prev = ends[i];
        }
        return 8 + a + e;
    }
    case RAY_ENC_DICT: {
        uint64_t codes[RAY_ENC_VEC];
        int64_t c = ray_enc_read(p, avail, 0, 0, n, K_U32, RAY_ENC_SLOT_CODES, depth + 1, NULL, codes);
        for (int i = 0; i < n; i++) out[i] = dict->v[codes[i]];
        return c;
    }
    }
    return 0;
}

int64_t ray_enc_read(const uint8_t* p, size_t avail, uint8_t enc, uint8_t width,
                     int n, ray_enc_kind_t k, ray_enc_slot_t slot, int depth,
                     const ray_enc_dict_t* dict, uint64_t* out) {
    if (depth == 0) return read_body(p, avail, enc, width, n, k, slot, depth, dict, out);
    uint32_t bb; memcpy(&bb, p + 4, 4);
    (void)read_body(p + 8, bb, p[0], p[1], n, k, slot, depth, dict, out);
    return 8 + (int64_t)bb;
}

/* ---- structure: a body held to what ray_enc_write writes ----
 * The readers above take a body as written.  A file can be damaged after
 * it was written: ray_enc_check is run once per vector, before any reader
 * (enccol.c, vec_check), and accepts only a structure the readers can
 * expand inside the body: an encoding the slot takes, a width at most T,
 * each size its encoding's, a run count of 1..n, run ends that rise to n,
 * and every code below its cap. */
static int64_t check_child(const uint8_t* p, uint64_t avail, int n, ray_enc_kind_t k,
                           ray_enc_slot_t slot, int depth, uint64_t vcap);

/* The largest of n RAW T-bit values at p (typed loops: get_raw copies
 * each through a variable-size memcpy). */
static uint64_t raw_max(const uint8_t* p, int n, int T) {
    uint64_t mx = 0;
#define RAW_MAX(UT) for (int i = 0; i < n; i++) { UT x; memcpy(&x, p + sizeof(UT) * (size_t)i, sizeof x); mx = x > mx ? x : mx; }
    switch (T) {
    case 8:  RAW_MAX(uint8_t); break;
    case 16: RAW_MAX(uint16_t); break;
    case 32: RAW_MAX(uint32_t); break;
    default: RAW_MAX(uint64_t); break;
    }
#undef RAW_MAX
    return mx;
}

/* The RLE ends child at p (its header, then a body check_child held):
 * nr ends, each above the one before, the last n.  A RAW child (the
 * writer's for a few hundred runs) is read as u16 in place: read_body's
 * get_raw copies each end through a variable-size memcpy. */
static bool ends_rise(const uint8_t* p, size_t avail, int nr, int n, int depth) {
    uint32_t prev = 0;
    if (p[0] == RAY_ENC_RAW) {
        const uint8_t* b = p + 8;
        for (int i = 0; i < nr; i++) {
            uint16_t x; memcpy(&x, b + 2 * (size_t)i, 2);
            if (x <= prev) return false;
            prev = x;
        }
        return prev == (uint32_t)n;
    }
    uint64_t ends[RAY_ENC_VEC];
    (void)ray_enc_read(p, avail, 0, 0, nr, K_U16, RAY_ENC_SLOT_RLE_ENDS, depth, NULL, ends);
    for (int i = 0; i < nr; i++) {
        if (ends[i] <= prev) return false;
        prev = (uint32_t)ends[i];
    }
    return prev == (uint32_t)n;
}

static int64_t check_body(const uint8_t* p, uint64_t avail, uint8_t enc, uint8_t w, int n,
                          ray_enc_kind_t k, ray_enc_slot_t slot, int depth,
                          const ray_enc_dict_t* dict, uint64_t vcap) {
    if (n < 1 || n > RAY_ENC_VEC || enc > RAY_ENC_DICT || !enc_legal(enc, slot, depth, k, dict)) return -1;
    switch (enc) {
    case RAY_ENC_RAW: {
        const int64_t sz = ray_enc_size_raw(n, k.T);
        if ((uint64_t)sz > avail) return -1;
        if (vcap && raw_max(p, n, k.T) >= vcap) return -1;   /* RAW codes: every one read */
        return sz;
    }
    case RAY_ENC_CONST:
        if (avail < 8) return -1;
        if (vcap) { uint64_t x; get_raw(p, 1, k.T, &x); if (x >= vcap) return -1; }
        return 8;
    case RAY_ENC_FOR_BP: {
        if (w > k.T || (uint64_t)ray_enc_size_for(w) > avail) return -1;
        if (vcap) {                                           /* every code base + u, u < 2^w */
            uint64_t base; memcpy(&base, p, 8);
            if (w >= 64 || (base & tmask(k.T)) + ((1ull << w) - 1) >= vcap) return -1;
        }
        return ray_enc_size_for(w);
    }
    case RAY_ENC_DELTA_BP:
        if (vcap || w > k.T || (uint64_t)ray_enc_size_delta(k.T, w) > avail) return -1;
        return ray_enc_size_delta(k.T, w);
    case RAY_ENC_RLE: {
        if (avail < 8) return -1;
        uint32_t nr; memcpy(&nr, p, 4);
        if (nr < 1 || nr > (uint32_t)n) return -1;
        ray_enc_kind_t vk = slot_child_kind(RAY_ENC_SLOT_RLE_VALUES, k);
        int64_t a = check_child(p + 8, avail - 8, (int)nr, vk, RAY_ENC_SLOT_RLE_VALUES, depth + 1, vcap);
        if (a < 0) return -1;
        int64_t e = check_child(p + 8 + a, avail - 8 - (uint64_t)a, (int)nr, K_U16, RAY_ENC_SLOT_RLE_ENDS, depth + 1, 0);
        if (e < 0) return -1;
        /* the ends, read now that their child holds: each above the one
         * before, the last at n (every row written once, none past n) */
        return ends_rise(p + 8 + a, (size_t)e, (int)nr, n, depth + 1) ? 8 + a + e : -1;
    }
    case RAY_ENC_DICT:
        return check_child(p, avail, n, K_U32, RAY_ENC_SLOT_CODES, depth + 1, vcap ? vcap : 2 * (uint64_t)dict->n);
    }
    return -1;
}

/* A child: its header (encoding, width, 2 zero bytes, u32 body bytes)
 * inside avail, its body exactly the bytes the header gives. */
static int64_t check_child(const uint8_t* p, uint64_t avail, int n, ray_enc_kind_t k,
                           ray_enc_slot_t slot, int depth, uint64_t vcap) {
    if (avail < 8) return -1;
    uint32_t bb; memcpy(&bb, p + 4, 4);
    if (bb > avail - 8) return -1;
    int64_t b = check_body(p + 8, bb, p[0], p[1], n, k, slot, depth, NULL, vcap);
    return b == (int64_t)bb ? 8 + (int64_t)bb : -1;
}

int64_t ray_enc_check(const uint8_t* p, uint64_t avail, uint8_t enc, uint8_t width,
                      int n, ray_enc_kind_t k, ray_enc_slot_t slot, int depth,
                      const ray_enc_dict_t* dict, uint64_t vcap) {
    if (depth == 0) return check_body(p, avail, enc, width, n, k, slot, 0, dict, vcap);
    return check_child(p, avail, n, k, slot, depth, vcap);
}


/* ---- VALUE_DICT training: distinct sorted values, at most 1<<16 ---- */
/* Bottom-up merge sort in the logical order of `k`; reentrant (no shared state). */
static void sort_kind(uint64_t* a, uint64_t* tmp, int64_t n, ray_enc_kind_t k) {
    for (int64_t w = 1; w < n; w *= 2) {
        for (int64_t lo = 0; lo < n; lo += 2 * w) {
            int64_t mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n;
            int64_t i = lo, j = mid, o = lo;
            while (i < mid && j < hi) tmp[o++] = ray_enc_lt(a[j], a[i], k) ? a[j++] : a[i++];
            while (i < mid) tmp[o++] = a[i++];
            while (j < hi) tmp[o++] = a[j++];
        }
        memcpy(a, tmp, sizeof(uint64_t) * (size_t)n);
    }
}

/* Returns 1 trained (*out owned by the caller, ray_free_raw), 0 no
 * dictionary (n <= 0 or more than 1<<16 distinct values), -1 out of memory. */
int ray_enc_train_dict(const uint64_t* v, int64_t n, ray_enc_kind_t k,
                       uint64_t** out, uint32_t* out_n) {
    if (n <= 0) return 0;
    uint64_t* tmp = ray_alloc_raw(sizeof(uint64_t) * 2 * (size_t)n);
    if (!tmp) return -1;
    memcpy(tmp, v, sizeof(uint64_t) * (size_t)n);
    sort_kind(tmp, tmp + n, n, k);
    int64_t d = 0;
    for (int64_t i = 0; i < n; i++) if (i == 0 || tmp[i] != tmp[d - 1]) tmp[d++] = tmp[i];
    if (d > (1 << 16)) { ray_free_raw(tmp); return 0; }
    /* ray_realloc_raw never shrinks: copy into a block sized to the distinct count. */
    uint64_t* fit = ray_alloc_raw(sizeof(uint64_t) * (size_t)d);
    if (!fit) { ray_free_raw(tmp); return -1; }
    memcpy(fit, tmp, sizeof(uint64_t) * (size_t)d);
    ray_free_raw(tmp);
    *out = fit; *out_n = (uint32_t)d;
    return 1;
}
