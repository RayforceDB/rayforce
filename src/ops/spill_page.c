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
#include "ops/spill_page.h"
#include <rayforce.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static _Atomic(int) g_codec = -1;            /* -1: not read yet */
static _Atomic(int) g_test_codec = -1;
static _Atomic(int64_t) g_raw_bytes, g_put_bytes;

ray_spill_codec_t ray_spill_codec(void) {
    int t = atomic_load_explicit(&g_test_codec, memory_order_relaxed);
    if (t >= 0) return (ray_spill_codec_t)t;
    int c = atomic_load_explicit(&g_codec, memory_order_relaxed);
    if (c < 0) {
        const char* e = getenv("RAY_SPILL_CODEC");
        c = e && !strcmp(e, "raw") ? RAY_SPILL_RAW : RAY_SPILL_ENC;
        atomic_store_explicit(&g_codec, c, memory_order_relaxed);
    }
    return (ray_spill_codec_t)c;
}

void ray_spill_test_codec(int codec) { atomic_store_explicit(&g_test_codec, codec, memory_order_relaxed); }

void ray_spill_test_bytes(int64_t out[2]) {
    out[0] = atomic_load_explicit(&g_raw_bytes, memory_order_relaxed);
    out[1] = atomic_load_explicit(&g_put_bytes, memory_order_relaxed);
}

size_t ray_spill_page_bound(const ray_spill_col_t* cols, int ncols, uint32_t n) {
    size_t b = 8;
    for (int c = 0; c < ncols; c++) b += ((size_t)n * cols[c].w + 7) & ~(size_t)7;
    return b;
}

static uint64_t col_get(const ray_spill_col_t* c, uint32_t i) {
    const uint8_t* p = (const uint8_t*)c->p + (size_t)i * c->stride;
    switch (c->w) {
        case 1: return *p;
        case 2: { uint16_t v; memcpy(&v, p, 2); return v; }
        case 4: { uint32_t v; memcpy(&v, p, 4); return v; }
        default: { uint64_t v; memcpy(&v, p, 8); return v; }
    }
}

static void col_set(const ray_spill_col_t* c, uint32_t i, uint64_t v) {
    uint8_t* p = (uint8_t*)c->p + (size_t)i * c->stride;
    switch (c->w) {
        case 1: *p = (uint8_t)v; break;
        case 2: { uint16_t x = (uint16_t)v; memcpy(p, &x, 2); break; }
        case 4: { uint32_t x = (uint32_t)v; memcpy(p, &x, 4); break; }
        default: memcpy(p, &v, 8); break;
    }
}

static bool cols_ok(const ray_spill_col_t* cols, int ncols) {
    if (ncols < 0 || ncols > RAY_SPILL_MAX_COLS) return false;
    for (int c = 0; c < ncols; c++)
        if (cols[c].w != 1 && cols[c].w != 2 && cols[c].w != 4 && cols[c].w != 8) return false;
    return true;
}

/* The raw body: each column's n values packed, padded to 8 bytes. */
static bool put_raw(const ray_spill_col_t* cols, int ncols, uint32_t n, ray_enc_buf_t* out) {
    for (int c = 0; c < ncols; c++) {
        size_t at = out->len, w = cols[c].w, b = ((size_t)n * w + 7) & ~(size_t)7;
        if (!ray_enc_buf_put(out, NULL, b)) return false;
        uint8_t* d = out->p + at;
        if (cols[c].stride == w) memcpy(d, cols[c].p, (size_t)n * w);
        else
            for (uint32_t i = 0; i < n; i++)
                memcpy(d + (size_t)i * w, (const uint8_t*)cols[c].p + (size_t)i * cols[c].stride, w);
    }
    return true;
}

static bool get_raw(const uint8_t* in, size_t len, const ray_spill_col_t* cols, int ncols, uint32_t n) {
    size_t at = 0;
    for (int c = 0; c < ncols; c++) {
        size_t w = cols[c].w, b = ((size_t)n * w + 7) & ~(size_t)7;
        if (at + b > len) return false;
        if (cols[c].stride == w) memcpy(cols[c].p, in + at, (size_t)n * w);
        else
            for (uint32_t i = 0; i < n; i++)
                memcpy((uint8_t*)cols[c].p + (size_t)i * cols[c].stride, in + at + (size_t)i * w, w);
        at += b;
    }
    return at == len;
}

/* The encoded body: per column, per vector of RAY_ENC_VEC values, an
 * 8-byte head (encoding, width, the body's bytes) and the body. */
static bool put_enc(const ray_spill_col_t* cols, int ncols, uint32_t n, ray_enc_buf_t* out, size_t limit) {
    uint64_t v[RAY_ENC_VEC];
    for (int c = 0; c < ncols; c++) {
        ray_enc_kind_t k = { (uint8_t)(cols[c].w * 8), cols[c].sgn, false };
        for (uint32_t i0 = 0; i0 < n; i0 += RAY_ENC_VEC) {
            int m = n - i0 < RAY_ENC_VEC ? (int)(n - i0) : RAY_ENC_VEC;
            for (int i = 0; i < m; i++) v[i] = col_get(&cols[c], i0 + (uint32_t)i);
            size_t head = out->len;
            if (!ray_enc_buf_put(out, NULL, 8)) return false;
            ray_enc_choice_t ch = ray_enc_choose(v, m, k, RAY_ENC_SLOT_TOP, 0, NULL);
            size_t body = out->len;
            if (ch.enc == RAY_ENC_RAW) {
                size_t b = ((size_t)m * cols[c].w + 7) & ~(size_t)7;
                if (!ray_enc_buf_put(out, NULL, b)) return false;
                for (int i = 0; i < m; i++) memcpy(out->p + body + (size_t)i * cols[c].w, &v[i], cols[c].w);
            } else {
                ray_enc_choice_t got;
                if (!ray_enc_write_as(ch.enc, v, m, k, NULL, out, &got)) return false;
                ch = got;
            }
            uint8_t* h = out->p + head;
            uint32_t bytes = (uint32_t)(out->len - body);
            h[0] = ch.enc; h[1] = ch.width; h[2] = h[3] = 0;
            memcpy(h + 4, &bytes, 4);
            if (out->len > limit) return true;   /* no gain: the caller stores it raw */
        }
    }
    return true;
}

static bool get_enc(const uint8_t* in, size_t len, const ray_spill_col_t* cols, int ncols, uint32_t n) {
    uint64_t v[RAY_ENC_VEC];
    size_t at = 0;
    for (int c = 0; c < ncols; c++) {
        ray_enc_kind_t k = { (uint8_t)(cols[c].w * 8), cols[c].sgn, false };
        for (uint32_t i0 = 0; i0 < n; i0 += RAY_ENC_VEC) {
            int m = n - i0 < RAY_ENC_VEC ? (int)(n - i0) : RAY_ENC_VEC;
            if (at + 8 > len) return false;
            uint32_t bytes;
            memcpy(&bytes, in + at + 4, 4);
            uint8_t enc = in[at], width = in[at + 1];
            at += 8;
            if (bytes > len - at) return false;
            if (enc == RAY_ENC_RAW) {
                for (int i = 0; i < m; i++) {
                    uint64_t x = 0;
                    memcpy(&x, in + at + (size_t)i * cols[c].w, cols[c].w);
                    col_set(&cols[c], i0 + (uint32_t)i, x);
                }
            } else {
                int64_t used = ray_enc_read(in + at, bytes, enc, width, m, k, RAY_ENC_SLOT_TOP, 0, NULL, v);
                if (used < 0 || (size_t)used != bytes) return false;
                for (int i = 0; i < m; i++) col_set(&cols[c], i0 + (uint32_t)i, v[i]);
            }
            at += bytes;
        }
    }
    return at == len;
}

bool ray_spill_page_put(ray_spill_codec_t codec, const ray_spill_col_t* cols, int ncols,
                        uint32_t n, ray_enc_buf_t* out) {
    if (!cols_ok(cols, ncols)) return false;
    size_t start = out->len;
    uint8_t head[8] = { (uint8_t)codec, 0, 0, 0, 0, 0, 0, 0 };
    if (!ray_enc_buf_put(out, head, 8)) return false;
    bool ok;
    if (codec == RAY_SPILL_ENC) {
        ok = put_enc(cols, ncols, n, out, start + ray_spill_page_bound(cols, ncols, n));
        /* no gain: the page goes raw */
        if (ok && out->len - start > ray_spill_page_bound(cols, ncols, n)) {
            out->len = start + 8;
            out->p[start] = RAY_SPILL_RAW;
            ok = put_raw(cols, ncols, n, out);
        }
    } else {
        out->p[start] = RAY_SPILL_RAW;
        ok = put_raw(cols, ncols, n, out);
    }
    if (!ok) { out->len = start; return false; }
    atomic_fetch_add_explicit(&g_raw_bytes, (int64_t)ray_spill_page_bound(cols, ncols, n), memory_order_relaxed);
    atomic_fetch_add_explicit(&g_put_bytes, (int64_t)(out->len - start), memory_order_relaxed);
    return true;
}

bool ray_spill_page_get(const uint8_t* in, size_t len, const ray_spill_col_t* cols, int ncols,
                        uint32_t n) {
    if (len < 8 || !cols_ok(cols, ncols)) return false;
    switch (in[0]) {
        case RAY_SPILL_RAW: return get_raw(in + 8, len - 8, cols, ncols, n);
        case RAY_SPILL_ENC: return get_enc(in + 8, len - 8, cols, ncols, n);
        default: return false;
    }
}
