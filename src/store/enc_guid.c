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

/* GUID_DICT codec body (spec "GUID_DICT"; docs/docs/storage/index.md).  A
 * 1024-row GUID vector as a table of its distinct 16-byte values and a code
 * per row into it:
 *
 *   u32 n_entries (1 .. n), u32 0,
 *   n_entries x 16 bytes, the distinct values in first-occurrence order
 *     (the null GUID, 16 zero bytes, is an entry like any other),
 *   child `codes` (U32: RAW, FOR_BP or RLE), each code below n_entries.
 *
 * Every part is 8-aligned, so the body is too.  The reader checks the body
 * against the vector's payload bytes before it reads a value: the format
 * is new, and a reader that took a damaged body as written would read past
 * the payload or index past the table. */

#include "store/enc.h"
#include "ops/hash.h"     /* ray_hash_bytes */
#include <rayforce.h>
#include <string.h>

static const ray_enc_kind_t K_U32 = { 32, false, false };
static const ray_enc_kind_t K_U16 = { 16, false, false };

#define GD_SLOTS (2 * RAY_ENC_VEC)   /* open addressing over code + 1, 0 empty */

int ray_enc_guiddict_build(const uint8_t* g, int n, uint32_t max_entries,
                           uint8_t* entries, uint64_t* codes) {
    if (n <= 0 || n > RAY_ENC_VEC) return -1;
    uint16_t slot[GD_SLOTS];
    memset(slot, 0, sizeof slot);
    uint32_t ne = 0;
    for (int i = 0; i < n; i++) {
        const uint8_t* x = g + (size_t)i * 16;
        uint64_t h = ray_hash_bytes(x, 16) & (GD_SLOTS - 1);
        for (;;) {
            uint16_t c1 = slot[h];
            if (!c1) break;
            if (memcmp(entries + (size_t)(c1 - 1) * 16, x, 16) == 0) break;
            h = (h + 1) & (GD_SLOTS - 1);
        }
        if (!slot[h]) {
            if (ne == max_entries) return -1;
            memcpy(entries + (size_t)ne * 16, x, 16);
            slot[h] = (uint16_t)++ne;
        }
        codes[i] = (uint64_t)(slot[h] - 1);
    }
    return (int)ne;
}

int64_t ray_enc_guiddict_size(uint32_t n_entries, const uint64_t* codes, int n) {
    return 8 + 16 * (int64_t)n_entries +
           ray_enc_choose(codes, n, K_U32, RAY_ENC_SLOT_CODES, 1, NULL).bytes;
}

bool ray_enc_guiddict_write(const uint8_t* entries, uint32_t n_entries, const uint64_t* codes, int n,
                            ray_enc_buf_t* out) {
    if (n <= 0 || n > RAY_ENC_VEC || n_entries == 0 || n_entries > (uint32_t)n) return false;
    for (int i = 0; i < n; i++) if (codes[i] >= n_entries) return false;
    size_t at = out->len;
    uint32_t hdr[2] = { n_entries, 0 };
    ray_enc_choice_t c;
    if (ray_enc_buf_put(out, hdr, 8) && ray_enc_buf_put(out, entries, (size_t)n_entries * 16) &&
        ray_enc_write(codes, n, K_U32, RAY_ENC_SLOT_CODES, 1, NULL, out, &c))
        return true;
    out->len = at;
    return false;
}

/* The bytes of a well-formed child of n values of `T` bits in `slot` at
 * `depth` (its 8-byte header first) within avail, or -1.  An RLE child's
 * ends must also rise strictly to n, so that decoding it writes n values
 * and no more. */
static int64_t gd_child(const uint8_t* p, uint64_t avail, int n, int T, ray_enc_slot_t slot, int depth) {
    if (avail < 8 || depth > RAY_ENC_DEPTH_MAX) return -1;
    const uint8_t enc = p[0], w = p[1];
    uint32_t bb; memcpy(&bb, p + 4, 4);
    if (bb > avail - 8 || (bb & 7)) return -1;
    bool legal = enc == RAY_ENC_RAW || enc == RAY_ENC_FOR_BP ||
                 (enc == RAY_ENC_RLE && slot == RAY_ENC_SLOT_CODES) ||
                 (enc == RAY_ENC_DELTA_BP && slot == RAY_ENC_SLOT_RLE_ENDS);
    if (!legal) return -1;
    const uint8_t* b = p + 8;
    switch (enc) {
    case RAY_ENC_RAW:      if (bb != ray_enc_size_raw(n, T)) return -1; break;
    case RAY_ENC_FOR_BP:   if (w > T || bb != ray_enc_size_for(w)) return -1; break;
    case RAY_ENC_DELTA_BP: if (w > T || bb != ray_enc_size_delta(T, w)) return -1; break;
    default: {             /* RLE of codes: u32 runs, u32 0, values (U32), ends (U16) */
        if (bb < 8) return -1;
        uint32_t nr; memcpy(&nr, b, 4);
        if (nr < 1 || nr > (uint32_t)n) return -1;
        int64_t a = gd_child(b + 8, bb - 8, (int)nr, T, RAY_ENC_SLOT_RLE_VALUES, depth + 1);
        if (a < 0) return -1;
        int64_t e = gd_child(b + 8 + a, bb - 8 - (uint64_t)a, (int)nr, 16, RAY_ENC_SLOT_RLE_ENDS, depth + 1);
        if (e < 0 || 8 + (uint64_t)a + (uint64_t)e != bb) return -1;
        uint64_t ends[RAY_ENC_VEC];
        (void)ray_enc_read(b + 8 + a, (size_t)e, 0, 0, (int)nr, K_U16, RAY_ENC_SLOT_RLE_ENDS, depth + 1, NULL, ends);
        for (uint32_t i = 0; i < nr; i++)
            if (ends[i] <= (i ? ends[i - 1] : 0) || ends[i] > (uint64_t)n) return -1;
        if (ends[nr - 1] != (uint64_t)n) return -1;
        break;
    }
    }
    return 8 + (int64_t)bb;
}

bool ray_enc_guiddict_read(const uint8_t* p, uint64_t avail, int n, uint8_t* out) {
    if (n <= 0 || n > RAY_ENC_VEC || avail < 8) return false;
    uint32_t ne; memcpy(&ne, p, 4);
    if (ne == 0 || ne > (uint32_t)n) return false;
    const uint64_t tab = 8 + 16 * (uint64_t)ne;
    if (tab > avail) return false;
    int64_t cb = gd_child(p + tab, avail - tab, n, 32, RAY_ENC_SLOT_CODES, 1);
    if (cb < 0 || tab + (uint64_t)cb != avail) return false;
    uint64_t codes[RAY_ENC_VEC];
    (void)ray_enc_read(p + tab, (size_t)cb, 0, 0, n, K_U32, RAY_ENC_SLOT_CODES, 1, NULL, codes);
    for (int i = 0; i < n; i++) if (codes[i] >= ne) return false;
    for (int i = 0; i < n; i++) memcpy(out + (size_t)i * 16, p + 8 + codes[i] * 16, 16);
    return true;
}
