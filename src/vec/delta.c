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

/* Delta: an integer vector as a frame of reference per 128-row block — the
 * builder, the rows readers ask for, the decode ray_data pins, and the
 * in-place consumers.  Layout: vec/delta.h. */

#include "vec/delta.h"
#include "vec/esum.h"
#include "vec/fill.h"
#include "vec/bits.h"
#include "vec/vec.h"
#include "core/types.h"
#include "core/pool.h"
#include "mem/heap.h"
#include "ops/ops.h"
#include "ops/idxop.h"     /* ray_i128_to_f64: the integer mean every path uses */
#include "lang/format.h"   /* ray_type_name */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef __int128 i128;


#define DL_B   RAY_DELTA_BLOCK
#define DL_SH  RAY_DELTA_SHIFT
#define DL_EMPTY RAY_DELTA_EMPTY

bool ray_delta_type_ok(int8_t t) {
    return t == RAY_I32 || t == RAY_I64 || t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP;
}

static inline int64_t dl_brows(int64_t n, int64_t b) {
    int64_t r = n - (b << DL_SH);
    return r < DL_B ? r : DL_B;
}

/* The least lane width whose all-ones lane exceeds span (0: one value, no null). */
static inline uint8_t dl_width(uint64_t span, bool nulls) {
    if (!nulls && span == 0) return 0;
    uint8_t w = 1;
    while (w < 8 && span >= ray_delta_mask(w)) w++;
    return w;
}

/* ---- Builder ---- */

typedef struct {
    i128    sum;                 /* the non-null rows' total */
    int64_t base, mx, first, last;
    uint64_t step;               /* the common step of the offsets from base (1: none) */
    uint8_t w, nul, asc, any;
} dl_binfo_t;

static inline uint64_t dl_gcd(uint64_t a, uint64_t b) {
    while (b) { uint64_t t = a % b; a = b; b = t; }
    return a;
}
/* A step the directory holds (16 bits) dividing g: g itself, else the
 * largest power of ten or of two that divides it. */
static inline uint64_t dl_step_fit(uint64_t g) {
    if (g <= 0xFFFFu) return g ? g : 1;
    /* the largest divisor that fits: g / k for the least k that brings it
     * under 2^16 (searched a little way), else a power of ten or two */
    for (uint64_t k = g / 0xFFFFu + (g % 0xFFFFu != 0), e = k + 4096; k < e; k++) if (g % k == 0) return g / k;
    uint64_t t = 1, p = 1;
    for (uint64_t d = 10; d <= 10000 && g % d == 0; d *= 10) t = d;
    while (p < 0x8000u && g % (p * 2) == 0) p *= 2;
    return t > p ? t : p;
}

/* One block's rows rb[0..m) scanned into f: bounds, order, nulls, the
 * lane width and the total. */
static inline __attribute__((always_inline)) void dl_scan_block(const int64_t* rb, int64_t m, dl_binfo_t* f, bool steps) {
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    bool nul = false, asc = true;
    i128 sum = 0;
    for (int64_t j = 0; j < m; j++) {
        int64_t r = rb[j];
        if (j && r < rb[j - 1]) asc = false;
        if (r == INT64_MIN) { nul = true; continue; }
        lo = r < lo ? r : lo;
        hi = r > hi ? r : hi;
        if (steps) sum += r;                         /* the writer's builds record the sum stat */
    }
    f->any = lo <= hi;
    if (!f->any) lo = hi = 0;
    f->base = lo; f->mx = hi;
    f->first = rb[0]; f->last = rb[m - 1];
    f->nul = nul; f->asc = asc;
    f->sum = sum;
    uint64_t span = (uint64_t)hi - (uint64_t)lo, g = 0;
    f->step = 1;
    if (steps && span > 1) {                         /* the common step, when it narrows the lanes */
        for (int64_t j = 0; j < m && g != 1; j++)
            if (rb[j] != INT64_MIN) {
                uint64_t off = (uint64_t)rb[j] - (uint64_t)lo;
                if (!g) g = off;
                else if (off % g) g = dl_gcd(off, g);   /* one division a row while the step holds */
            }
        if (g > 1) {
            uint64_t st = dl_step_fit(g);
            if (st > 1 && dl_width(span / st, nul) < dl_width(span, nul)) f->step = st;
        }
    }
    f->w = dl_width(span / f->step, nul);
}

typedef struct {
    ray_delta_rows_fn rows;
    void*             ctx;
    int64_t           n;
    dl_binfo_t*       info;
    uint8_t*          lanes;
    ray_delta_blk_t*  dir;
    bool              steps;      /* look for a block step (the writer's builds) */
} dl_build_ctx_t;

static void dl_scan_task(void* vc, uint32_t wid, int64_t bs, int64_t be) {
    (void)wid;
    dl_build_ctx_t* c = (dl_build_ctx_t*)vc;
    int64_t buf[DL_B];
    for (int64_t b = bs; b < be; b++) {
        int64_t m = dl_brows(c->n, b);
        c->rows(c->ctx, b << DL_SH, m, buf);
        if (c->steps) dl_scan_block(buf, m, &c->info[b], true);   /* two inlined copies: the plain */
        else          dl_scan_block(buf, m, &c->info[b], false);  /* one stays the old loop */
    }
}

#define DL_PUT(W) do {                                                          \
        for (int64_t j = 0; j < m; j++) {                                       \
            uint64_t x = buf[j] == INT64_MIN ? nl : ((uint64_t)buf[j] - base) / st; \
            memcpy(p + (size_t)j * (W), &x, (W));                               \
        }                                                                       \
    } while (0)

static void dl_write_task(void* vc, uint32_t wid, int64_t bs, int64_t be) {
    (void)wid;
    dl_build_ctx_t* c = (dl_build_ctx_t*)vc;
    int64_t buf[DL_B];
    for (int64_t b = bs; b < be; b++) {
        uint8_t w = ray_delta_bw(c->dir[b].meta);
        if (!w) continue;
        int64_t m = dl_brows(c->n, b);
        c->rows(c->ctx, b << DL_SH, m, buf);
        uint8_t* p = c->lanes + ray_delta_boff(c->dir[b].meta);
        uint64_t base = (uint64_t)c->dir[b].base, nl = ray_delta_mask(w), st = ray_delta_bstep(c->dir[b].meta);
        switch (w) {
        case 1: DL_PUT(1); break;
        case 2: DL_PUT(2); break;
        case 3: DL_PUT(3); break;
        case 4: DL_PUT(4); break;
        case 5: DL_PUT(5); break;
        case 6: DL_PUT(6); break;
        case 7: DL_PUT(7); break;
        default: DL_PUT(8); break;
        }
    }
}
#undef DL_PUT

/* A pass over n_items units (blocks, runs of blocks) across the pool,
 * about four tasks a worker (a 1024-unit grain would leave a short
 * vector's blocks to a few tasks), inline when not `par`. */
typedef struct { ray_pool_fn fn; void* ctx; int64_t n, per; } dl_split_t;
static void dl_split_task(void* vc, uint32_t wid, int64_t ts, int64_t te) {
    dl_split_t* sp = (dl_split_t*)vc;
    int64_t a = ts * sp->per, z = te * sp->per;
    if (z > sp->n) z = sp->n;
    if (a < z) sp->fn(sp->ctx, wid, a, z);
}
static void dl_split(ray_pool_fn fn, void* ctx, int64_t n_items, bool par) {
    if (n_items <= 0) return;
    ray_pool_t* pool = ray_pool_get();
    if (!par || !pool) { fn(ctx, 0, 0, n_items); return; }
    int64_t nt = (int64_t)ray_pool_total_workers(pool) * 4;
    if (nt > (int64_t)RAY_POOL_INIT_TASKS) nt = RAY_POOL_INIT_TASKS;
    dl_split_t sp = { fn, ctx, n_items, (n_items + nt - 1) / nt };
    ray_pool_dispatch_n(pool, dl_split_task, &sp, (uint32_t)((n_items + sp.per - 1) / sp.per));
}

/* Per-block passes across the pool for a long vector, inline otherwise. */
static void dl_run(ray_pool_fn fn, dl_build_ctx_t* c, int64_t nb) {
    dl_split(fn, c, nb, ray_pool_par_dispatch_ok(ray_pool_get(), c->n, RAY_PARALLEL_THRESHOLD));
}

/* Fold the per-block scan: directory offsets, lane bytes, stats, order. */
static uint64_t dl_fold(const dl_binfo_t* info, int64_t nb, int64_t n, int64_t* lo, int64_t* hi,
                        bool* nulls, bool* asc, bool* any) {
    uint64_t off = 0;
    *lo = INT64_MAX; *hi = INT64_MIN; *nulls = false; *asc = true; *any = false;
    for (int64_t b = 0; b < nb; b++) {
        const dl_binfo_t* f = &info[b];
        off += (uint64_t)dl_brows(n, b) * f->w;
        *nulls |= f->nul;
        *asc = *asc && f->asc && (b == 0 || info[b - 1].last <= f->first);
        if (f->any) {
            *any = true;
            if (f->base < *lo) *lo = f->base;
            if (f->mx > *hi) *hi = f->mx;
        }
    }
    if (!*any) *lo = *hi = 0;
    return off;
}

/* The blocks' total: recorded in the tail pad (RAY_DELTA_HSUM) when it
 * fits an int64 and the vector has a non-null row (vec/esum.h). */
static void dl_set_sum(ray_t* v, const dl_binfo_t* info, int64_t nb, uint8_t* pad) {
    i128 t = 0;
    for (int64_t b = 0; b < nb; b++) t += info[b].sum;
    if (t < INT64_MIN || t > INT64_MAX || (v->enc_a & DL_EMPTY)) return;
    int64_t s = (int64_t)t;
    memcpy(pad, &s, 8);
    v->enc_a |= RAY_DELTA_HSUM;
}

/* The directory from the per-block scan (lane offsets in block order). */
static ray_delta_blk_t* dl_fill_dir(ray_t* v, const dl_binfo_t* info, int64_t nb, int64_t n) {
    ray_delta_blk_t* dir = (ray_delta_blk_t*)(void*)v->data;
    uint64_t off = 0;
    for (int64_t b = 0; b < nb; b++) {
        dir[b].base = info[b].base;
        bool link = b == 0 || info[b - 1].last <= info[b].first;
        dir[b].meta = (uint64_t)info[b].w | (info[b].nul ? RAY_DELTA_BNULL : 0) |
                      (info[b].asc ? RAY_DELTA_BASC : 0) | (link ? RAY_DELTA_BLINK : 0) | (off << 8) |
                      (info[b].step > 1 ? info[b].step << RAY_DELTA_STEP_SHIFT : 0);
        off += (uint64_t)dl_brows(n, b) * info[b].w;
    }
    return dir;
}

static ray_t* dl_build(int8_t type, int64_t n, ray_delta_rows_fn rows, void* ctx, size_t max_bytes, bool steps);
ray_t* ray_delta_build(int8_t type, int64_t n, ray_delta_rows_fn rows, void* ctx, size_t max_bytes) {
    return dl_build(type, n, rows, ctx, max_bytes, false);
}

/* steps: search each block for a common step of its offsets (a division a
 * row) and record the sum stat: the column writer's and .sys.encode's
 * builds, which keep the result; a kernel's transient output (a sort key,
 * xbar buckets, a gather) skips both. */
static ray_t* dl_build(int8_t type, int64_t n, ray_delta_rows_fn rows, void* ctx, size_t max_bytes, bool steps) {
    if (!ray_delta_type_ok(type) || n <= 0) return NULL;
    int64_t nb = ray_delta_nblocks(n);
    dl_binfo_t* info = (dl_binfo_t*)ray_alloc_raw((size_t)nb * sizeof(dl_binfo_t));
    if (!info) return ray_error("oom", NULL);
    dl_build_ctx_t c = { .rows = rows, .ctx = ctx, .n = n, .info = info, .steps = steps };
    dl_run(dl_scan_task, &c, nb);
    int64_t lo, hi;
    bool nulls, asc, any;
    uint64_t lane_bytes = dl_fold(info, nb, n, &lo, &hi, &nulls, &asc, &any);
    size_t pay = ray_delta_payload_bytes(n, lane_bytes);
    if (pay > max_bytes) { ray_free_raw(info); return NULL; }
    ray_t* v = ray_alloc(pay);
    if (!v || RAY_IS_ERR(v)) { ray_free_raw(info); return v ? v : ray_error("oom", NULL); }
    ray_hdr_clear_ext(v);
    v->type = type;
    v->attrs = nulls ? RAY_ATTR_HAS_NULLS : 0;   /* RAY_ATTR_SORTED stays the producers' (a sort's) */
    v->enc = RAY_VENC_DELTA;
    v->len = n;
    v->enc_a = (asc ? RAY_DELTA_ASC : 0) | (any ? 0 : DL_EMPTY);
    v->enc_b = (int64_t)lane_bytes;
    v->stat_lo = lo;
    v->stat_hi = hi;
    ray_delta_blk_t* dir = dl_fill_dir(v, info, nb, n);
    uint8_t* lanes = v->data + (size_t)nb * sizeof(ray_delta_blk_t);
    memset(lanes + lane_bytes, 0, 8);                /* the tail pad */
    if (steps) dl_set_sum(v, info, nb, lanes + lane_bytes);
    ray_free_raw(info);
    c.lanes = lanes;
    c.dir = dir;
    if (lane_bytes) dl_run(dl_write_task, &c, nb);
    return v;
}

/* ray_delta_build for rows that cost a random read each (a gather): the
 * rows are read once.  Each run of DL_SUB blocks is read into a buffer,
 * its widths found and its lanes written to a scratch of their exact
 * size; the fold then places the runs' lanes after one another (copied
 * across the pool).  The scratch holds the lanes once more until the
 * copy: a gather's two passes cost more than that. */
#define DL_SUB 16
typedef struct {
    dl_build_ctx_t* c;
    uint8_t**       sub;        /* each run's lanes (NULL: none, or oom) */
    uint64_t*       subb;       /* their bytes */
    volatile int*   oom;
    uint8_t*        lanes;      /* the copy: the result's lanes (a plain payload), */
    const uint64_t* suboff;     /* each run's offset in them */
    uint8_t         esz;
    int64_t         ns;         /* runs */
} dl_once_ctx_t;

static void dl_once_task(void* vc, uint32_t wid, int64_t ss, int64_t se) {
    (void)wid;
    dl_once_ctx_t* o = (dl_once_ctx_t*)vc;
    dl_build_ctx_t* c = o->c;
    int64_t nb = ray_delta_nblocks(c->n);
    int64_t buf[DL_SUB * DL_B];
    for (int64_t sc = ss; sc < se; sc++) {
        int64_t b0 = sc * DL_SUB, b1 = b0 + DL_SUB < nb ? b0 + DL_SUB : nb;
        uint64_t bytes = 0;
        for (int64_t b = b0; b < b1; b++) {          /* the rows, then the block's widths */
            int64_t m = dl_brows(c->n, b);
            int64_t* rb = buf + (b - b0) * DL_B;
            c->rows(c->ctx, b << DL_SH, m, rb);
            dl_binfo_t* f = &c->info[b];
            dl_scan_block(rb, m, f, false);   /* a gather's build: no steps, no sum */
            bytes += (uint64_t)m * f->w;
        }
        o->subb[sc] = bytes;
        o->sub[sc] = NULL;
        if (!bytes) continue;
        uint8_t* p = (uint8_t*)ray_alloc_raw((size_t)bytes + 8);
        if (!p) { *o->oom = 1; continue; }
        o->sub[sc] = p;
        for (int64_t b = b0; b < b1; b++) {          /* the lanes, from the buffer */
            uint8_t w = c->info[b].w;
            if (!w) continue;
            int64_t m = dl_brows(c->n, b);
            const int64_t* rb = buf + (b - b0) * DL_B;
            uint64_t base = (uint64_t)c->info[b].base, nl = ray_delta_mask(w), st = c->info[b].step;
            for (int64_t j = 0; j < m; j++) {
                uint64_t x = rb[j] == INT64_MIN ? nl : ((uint64_t)rb[j] - base) / st;
                memcpy(p + (size_t)j * w, &x, 8);    /* the next lane overwrites the excess */
            }
            p += (size_t)m * w;
        }
    }
}

static void dl_once_copy(void* vc, uint32_t wid, int64_t ss, int64_t se) {
    (void)wid;
    dl_once_ctx_t* o = (dl_once_ctx_t*)vc;
    for (int64_t sc = ss; sc < se; sc++)
        if (o->sub[sc]) memcpy(o->lanes + o->suboff[sc], o->sub[sc], (size_t)o->subb[sc]);
}

/* The runs' lanes decoded into a plain payload (esz 8 or 4) instead, when
 * the Delta would not pay: the rows are not read again. */
static void dl_once_plain(void* vc, uint32_t wid, int64_t ss, int64_t se) {
    (void)wid;
    dl_once_ctx_t* o = (dl_once_ctx_t*)vc;
    dl_build_ctx_t* c = o->c;
    int64_t nb = ray_delta_nblocks(c->n);
    bool w8 = o->esz == 8;
    for (int64_t sc = ss; sc < se; sc++) {
        int64_t b0 = sc * DL_SUB, b1 = b0 + DL_SUB < nb ? b0 + DL_SUB : nb;
        const uint8_t* p = o->sub[sc];
        for (int64_t b = b0; b < b1; b++) {
            int64_t m = dl_brows(c->n, b), r0 = b << DL_SH;
            uint8_t w = c->info[b].w;
            uint64_t base = (uint64_t)c->info[b].base, nl = ray_delta_mask(w), st = c->info[b].step;
            for (int64_t j = 0; j < m; j++) {
                int64_t x = (int64_t)base;
                if (w) {
                    uint64_t l = ray_delta_lane_at(p, w, j);
                    x = l == nl ? INT64_MIN : (int64_t)(base + l * st);
                }
                if (w8) ((int64_t*)(void*)o->lanes)[r0 + j] = x;
                else ((int32_t*)(void*)o->lanes)[r0 + j] = x == INT64_MIN ? NULL_I32 : (int32_t)x;
            }
            p += (size_t)m * w;
        }
    }
}

static void dl_once_pass(dl_once_ctx_t* o, ray_pool_fn fn, bool par) { dl_split(fn, o, o->ns, par); }

static ray_t* dl_build_once(int8_t type, int64_t n, ray_delta_rows_fn rows, void* ctx, size_t max_bytes) {
    /* (the result: the Delta, or past max_bytes the rows plain) */
    if (!ray_delta_type_ok(type) || n <= 0) return NULL;
    int64_t nb = ray_delta_nblocks(n), ns = (nb + DL_SUB - 1) / DL_SUB;
    size_t scratch = (size_t)nb * sizeof(dl_binfo_t) + (size_t)ns * (2 * sizeof(uint64_t) + sizeof(uint8_t*));
    uint8_t* sp = (uint8_t*)ray_alloc_raw(scratch);
    if (!sp) return ray_error("oom", NULL);
    dl_binfo_t* info = (dl_binfo_t*)(void*)sp;
    uint8_t** sub = (uint8_t**)(void*)(sp + (size_t)nb * sizeof(dl_binfo_t));
    uint64_t* subb = (uint64_t*)(void*)(sub + ns);
    uint64_t* suboff = subb + ns;
    volatile int oom = 0;
    dl_build_ctx_t c = { .rows = rows, .ctx = ctx, .n = n, .info = info };
    dl_once_ctx_t o = { .c = &c, .sub = sub, .subb = subb, .oom = &oom, .ns = ns };
    bool par = ray_pool_par_dispatch_ok(ray_pool_get(), n, RAY_PARALLEL_THRESHOLD);
    dl_once_pass(&o, dl_once_task, par);
    ray_t* v = NULL;
    bool built = false;
    int64_t lo, hi;
    bool nulls, asc, any;
    uint64_t lane_bytes = dl_fold(info, nb, n, &lo, &hi, &nulls, &asc, &any);
    size_t pay = ray_delta_payload_bytes(n, lane_bytes);
    if (oom) v = ray_error("oom", NULL);
    else if (pay > max_bytes) {                      /* plain rows from the lanes */
        v = ray_vec_new(type, n);
        if (v && !RAY_IS_ERR(v)) {
            v->len = n;
            if (nulls) v->attrs |= RAY_ATTR_HAS_NULLS;
            o.lanes = v->data;
            o.esz = ray_elem_size(type);
            dl_once_pass(&o, dl_once_plain, par);
        } else if (!v) v = ray_error("oom", NULL);
    } else {
        v = ray_alloc(pay);
        if (!v) v = ray_error("oom", NULL);
        else if (!RAY_IS_ERR(v)) built = true;
    }
    if (built) {
        ray_hdr_clear_ext(v);
        v->type = type;
        v->attrs = nulls ? RAY_ATTR_HAS_NULLS : 0;
        v->enc = RAY_VENC_DELTA;
        v->len = n;
        v->enc_a = (asc ? RAY_DELTA_ASC : 0) | (any ? 0 : DL_EMPTY);
        v->enc_b = (int64_t)lane_bytes;
        v->stat_lo = lo;
        v->stat_hi = hi;
        dl_fill_dir(v, info, nb, n);
        uint8_t* lanes = v->data + (size_t)nb * sizeof(ray_delta_blk_t);
        memset(lanes + lane_bytes, 0, 8);
        uint64_t off = 0;
        for (int64_t sc = 0; sc < ns; sc++) { suboff[sc] = off; off += subb[sc]; }
        o.lanes = lanes;
        o.suboff = suboff;
        dl_once_pass(&o, dl_once_copy, par);
    }
    for (int64_t sc = 0; sc < ns; sc++) if (sub[sc]) ray_free_raw(sub[sc]);
    ray_free_raw(sp);
    return v;
}

/* A plain payload's rows as int64, a null as INT64_MIN. */
typedef struct { const void* data; uint8_t esz; } dl_plain_ctx_t;
static void dl_plain_rows(void* vc, int64_t start, int64_t m, int64_t* out) {
    dl_plain_ctx_t* c = (dl_plain_ctx_t*)vc;
    if (c->esz == 8) { memcpy(out, (const int64_t*)c->data + start, (size_t)m * 8); return; }
    const int32_t* s = (const int32_t*)c->data + start;
    for (int64_t j = 0; j < m; j++) out[j] = s[j] == NULL_I32 ? INT64_MIN : (int64_t)s[j];
}

ray_t* ray_delta_from_plain(int8_t type, const void* data, int64_t n, size_t max_bytes) {
    dl_plain_ctx_t c = { data, ray_elem_size(type) };
    return dl_build(type, n, dl_plain_rows, &c, max_bytes, true);
}

size_t ray_delta_measure(int8_t type, const void* data, int64_t n, bool* asc) {
    *asc = false;
    if (!ray_delta_type_ok(type) || n <= 0) return SIZE_MAX;
    int64_t nb = ray_delta_nblocks(n);
    dl_binfo_t* info = (dl_binfo_t*)ray_alloc_raw((size_t)nb * sizeof(dl_binfo_t));
    if (!info) return SIZE_MAX;
    dl_plain_ctx_t pc = { data, ray_elem_size(type) };
    dl_build_ctx_t c = { .rows = dl_plain_rows, .ctx = &pc, .n = n, .info = info };
    dl_run(dl_scan_task, &c, nb);
    int64_t lo, hi;
    bool nulls, any;
    uint64_t lb = dl_fold(info, nb, n, &lo, &hi, &nulls, asc, &any);
    ray_free_raw(info);
    return ray_delta_payload_bytes(n, lb);
}

/* Any fill vector's rows (vec/fill.h), for the generic builds. */
typedef struct { ray_t* v; uint8_t esz; } dl_fill_ctx_t;
static void dl_fill_rows(void* vc, int64_t start, int64_t m, int64_t* out) {
    dl_fill_ctx_t* c = (dl_fill_ctx_t*)vc;
    if (c->esz == 8) { ray_fill_rows(c->v, start, m, out); return; }
    int32_t tmp[DL_B];
    ray_fill_rows(c->v, start, m, tmp);
    for (int64_t j = 0; j < m; j++) out[j] = tmp[j] == NULL_I32 ? INT64_MIN : (int64_t)tmp[j];
}

/* An empty Delta: no blocks, the pad. */
static ray_t* dl_empty(int8_t type) {
    ray_t* v = ray_alloc(8);
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
    ray_hdr_clear_ext(v);
    v->type = type; v->attrs = 0; v->enc = RAY_VENC_DELTA; v->len = 0;
    v->enc_a = RAY_DELTA_ASC | DL_EMPTY;
    memset(v->data, 0, 8);
    return v;
}

ray_t* ray_delta_encode(ray_t* x) {
    if (!ray_delta_type_ok(x->type)) return NULL;
    int64_t n = x->len;
    if (n == 0) return dl_empty(x->type);
    if (ray_is_fill(x)) {
        dl_fill_ctx_t c = { x, ray_elem_size(x->type) };
        return dl_build(x->type, n, dl_fill_rows, &c, SIZE_MAX, true);
    }
    const void* d = ray_data(x);
    if (!d) return ray_error("oom", NULL);
    return ray_delta_from_plain(x->type, d, n, SIZE_MAX);
}

/* ---- Rows ---- */

/* One block's rows [j0, j0 + m) into o (T elements, restrict: a
 * vectorized loop), null as NV.  1 / 2 / 4 / 8-byte lanes load as their
 * type; 3 / 5 / 6 / 7-byte ones as an 8-byte word masked. */
#define DL_FILL_W(W, L, T, NV) do {                                             \
        const uint8_t* restrict p = lanes + ray_delta_boff(meta) + (size_t)j0 * (W); \
        const uint64_t nl = ray_delta_mask(W);                                  \
        for (int64_t j = 0; j < m; j++) {                                       \
            uint64_t x;                                                         \
            if ((W) == 1 || (W) == 2 || (W) == 4 || (W) == 8) {                 \
                L y; memcpy(&y, p + (size_t)j * (W), sizeof(L)); x = (uint64_t)y; \
            } else { memcpy(&x, p + (size_t)j * (W), 8); x &= nl; }             \
            o[j] = x == nl ? (T)(NV) : (T)(base + x);                           \
        }                                                                       \
    } while (0)

#define DL_FILL_BODY(T, NV) do {                                                \
        while (n > 0) {                                                         \
            int64_t b = start >> DL_SH, j0 = start & (DL_B - 1);                \
            int64_t m = DL_B - j0 < n ? DL_B - j0 : n;                          \
            uint64_t meta = dir[b].meta, base = (uint64_t)dir[b].base, st = ray_delta_bstep(meta); \
            if (RAY_UNLIKELY(st != 1)) {                /* a stepped block: lanes times the step */ \
                for (int64_t j = 0; j < m; j++) {                               \
                    int64_t x = ray_delta_row(dir, lanes, start + j);           \
                    o[j] = x == INT64_MIN ? (T)(NV) : (T)x;                     \
                }                                                               \
                o += m; start += m; n -= m;                                     \
                continue;                                                       \
            }                                                                   \
            switch (ray_delta_bw(meta)) {                                       \
            case 0: for (int64_t j = 0; j < m; j++) o[j] = (T)base; break;      \
            case 1: DL_FILL_W(1, uint8_t, T, NV); break;                        \
            case 2: DL_FILL_W(2, uint16_t, T, NV); break;                       \
            case 3: DL_FILL_W(3, uint64_t, T, NV); break;                       \
            case 4: DL_FILL_W(4, uint32_t, T, NV); break;                       \
            case 5: DL_FILL_W(5, uint64_t, T, NV); break;                       \
            case 6: DL_FILL_W(6, uint64_t, T, NV); break;                       \
            case 7: DL_FILL_W(7, uint64_t, T, NV); break;                       \
            default: DL_FILL_W(8, uint64_t, T, NV); break;                      \
            }                                                                   \
            o += m; start += m; n -= m;                                         \
        }                                                                       \
    } while (0)

static void dl_fill64(const ray_delta_blk_t* dir, const uint8_t* lanes, int64_t start, int64_t n,
                      int64_t* restrict o) {
    DL_FILL_BODY(int64_t, NULL_I64);
}
static void dl_fill32(const ray_delta_blk_t* dir, const uint8_t* lanes, int64_t start, int64_t n,
                      int32_t* restrict o) {
    DL_FILL_BODY(int32_t, NULL_I32);
}
#undef DL_FILL_BODY
#undef DL_FILL_W

void ray_delta_fill(ray_t* v, int64_t start, int64_t n, void* out) {
    if (n <= 0) return;
    start += ray_delta_skip(v);                      /* a window's rows sit after its skip */
    const ray_delta_blk_t* dir = ray_delta_dir(v);
    const uint8_t* lanes = ray_delta_lanes(v);
    bool w8 = ray_elem_size(v->type) == 8;
    uint8_t esz = w8 ? 8 : 4;
    if (RAY_LIKELY(((uintptr_t)out & (esz - 1)) == 0)) {
        if (w8) dl_fill64(dir, lanes, start, n, (int64_t*)out);
        else    dl_fill32(dir, lanes, start, n, (int32_t*)out);
        return;
    }
    /* an unaligned destination (a wire buffer): a block at a time through
     * an aligned one */
    int64_t buf[DL_B];
    for (int64_t s0 = 0; s0 < n; s0 += DL_B) {
        int64_t m = n - s0 < DL_B ? n - s0 : DL_B;
        if (w8) dl_fill64(dir, lanes, start + s0, m, buf);
        else    dl_fill32(dir, lanes, start + s0, m, (int32_t*)(void*)buf);
        memcpy((char*)out + (size_t)s0 * esz, buf, (size_t)m * esz);
    }
}

/* An atom of `type` holding the integer x. */
static ray_t* dl_int_atom(int8_t t, int64_t x) {
    switch (t) {
    case RAY_I32:       return ray_i32((int32_t)x);
    case RAY_DATE:      return ray_date((int32_t)x);
    case RAY_TIME:      return ray_time(x);
    case RAY_TIMESTAMP: return ray_timestamp(x);
    default:            return ray_i64(x);
    }
}

ray_t* ray_delta_atom(ray_t* v, int64_t i) {
    if (ray_delta_is_null(v, i)) return ray_typed_null(-v->type);
    return dl_int_atom(v->type, ray_delta_at(v, i));
}

ray_t* ray_delta_decode(ray_t* v) {
    int64_t n = v->len;
    ray_t* d = ray_vec_new(v->type, n);
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
    d->len = n;
    ray_delta_fill(v, 0, n, d->data);
    d->attrs |= v->attrs & (RAY_ATTR_HAS_NULLS | RAY_ATTR_SORTED);
    return d;
}

const uint64_t ray_delta_mask_tab[9] = {
    0, 0xffull, 0xffffull, 0xffffffull, 0xffffffffull, 0xffffffffffull,
    0xffffffffffffull, 0xffffffffffffffull, ~0ull };

/* Row r of v as int64, a null as INT64_MIN (dir / lanes hoisted). */
static inline int64_t dl_row64(const ray_delta_blk_t* dir, const uint8_t* lanes, int64_t r) {
    return ray_delta_row(dir, lanes, r);
}

/* Rows ix[0..m) (+ sk) of a Delta's blocks into out, a null as INT64_MIN:
 * a random gather, so each row's directory entry is fetched ahead and,
 * once it is in, the lane it points at. */
#define DL_PF_DIR  16
#define DL_PF_LANE 8
static void dl_rows_at(const ray_delta_blk_t* dir, const uint8_t* lanes, const int64_t* ix,
                       int64_t m, int64_t sk, int64_t* out) {
    for (int64_t j = 0; j < m; j++) {
        if (j + DL_PF_DIR < m) __builtin_prefetch(&dir[(ix[j + DL_PF_DIR] + sk) >> DL_SH]);
        if (j + DL_PF_LANE < m) {
            int64_t r = ix[j + DL_PF_LANE] + sk;
            uint64_t mt = dir[r >> DL_SH].meta;
            __builtin_prefetch(lanes + ray_delta_boff(mt) + (size_t)(r & (DL_B - 1)) * ray_delta_bw(mt));
        }
        out[j] = ray_delta_row(dir, lanes, ix[j] + sk);
    }
}

typedef struct { ray_t* v; const int64_t* idx; ray_t* d; } dl_gat_ctx_t;
static void dl_gat_task(void* vc, uint32_t wid, int64_t start, int64_t end) {
    (void)wid;
    dl_gat_ctx_t* c = (dl_gat_ctx_t*)vc;
    const ray_delta_blk_t* dir = ray_delta_dir(c->v);
    const uint8_t* lanes = ray_delta_lanes(c->v);
    int64_t sk = ray_delta_skip(c->v);
    if (ray_elem_size(c->v->type) == 8) {
        int64_t* o = (int64_t*)(void*)c->d->data;
        dl_rows_at(dir, lanes, c->idx + start, end - start, sk, o + start);   /* INT64_MIN is NULL_I64 */
    } else {
        int32_t* o = (int32_t*)(void*)c->d->data;
        for (int64_t i = start; i < end; i++) {
            int64_t x = dl_row64(dir, lanes, c->idx[i] + sk);
            o[i] = x == INT64_MIN ? NULL_I32 : (int32_t)x;
        }
    }
}

ray_t* ray_delta_gather(ray_t* v, const int64_t* idx, int64_t n) {
    ray_t* d = ray_vec_new(v->type, n);
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
    d->len = n;
    dl_gat_ctx_t c = { v, idx, d };
    ray_pool_t* pool = ray_pool_get();
    if (ray_pool_par_dispatch_ok(pool, n, RAY_PARALLEL_THRESHOLD)) ray_pool_dispatch(pool, dl_gat_task, &c, n);
    else dl_gat_task(&c, 0, 0, n);
    d->attrs |= v->attrs & RAY_ATTR_HAS_NULLS;
    return d;
}

/* The rows of a source (plain resident, or Delta) at positions, for a
 * Delta built straight from a gather. */
typedef struct { ray_t* src; const void* data; const int64_t* idx; uint8_t esz; } dl_gsrc_ctx_t;
static void dl_gsrc_rows(void* vc, int64_t start, int64_t m, int64_t* out) {
    dl_gsrc_ctx_t* c = (dl_gsrc_ctx_t*)vc;
    const int64_t* ix = c->idx + start;
    if (!c->data) {
        dl_rows_at(ray_delta_dir(c->src), ray_delta_lanes(c->src), ix, m, ray_delta_skip(c->src), out);
    } else if (c->esz == 8) {
        const int64_t* d = (const int64_t*)c->data;
        for (int64_t j = 0; j < m; j++) out[j] = d[ix[j]];
    } else {
        const int32_t* d = (const int32_t*)c->data;
        for (int64_t j = 0; j < m; j++) { int32_t x = d[ix[j]]; out[j] = x == NULL_I32 ? INT64_MIN : (int64_t)x; }
    }
}

/* A window of a Delta's rows, for its rebuild. */
typedef struct { ray_t* v; int64_t off; } dl_win_ctx_t;
static void dl_win_rows(void* vc, int64_t start, int64_t m, int64_t* out) {
    dl_win_ctx_t* c = (dl_win_ctx_t*)vc;
    if (ray_elem_size(c->v->type) == 8) { ray_delta_fill(c->v, c->off + start, m, out); return; }
    int32_t tmp[DL_B];
    ray_delta_fill(c->v, c->off + start, m, tmp);
    for (int64_t j = 0; j < m; j++) out[j] = tmp[j] == NULL_I32 ? INT64_MIN : (int64_t)tmp[j];
}

ray_t* ray_delta_gather_enc(ray_t* src, const int64_t* idx, int64_t n) {
    if (!ray_delta_type_ok(src->type) || n < RAY_DELTA_MIN_ROWS) return NULL;
    if (!ray_is_delta(src) && (src->enc & RAY_VENC_NONRESIDENT)) return NULL;
    dl_gsrc_ctx_t c = { src, ray_is_delta(src) ? NULL : (const void*)src->data, idx, ray_elem_size(src->type) };
    ray_t* r = dl_build_once(src->type, n, dl_gsrc_rows, &c, ray_delta_want_bytes(src->type, n));
    if (r && RAY_IS_ERR(r)) { ray_error_free(r); r = NULL; }
    return r;
}


static int64_t dl_search(ray_t* v, i128 x, bool strict);

/* A window's order from the block flags: every spanned block ascends and
 * links to the one before; an edge block cut by the window that does not
 * ascend whole is checked over the window's rows of it. */
static bool dl_win_asc(ray_t* w) {
    const ray_delta_blk_t* dir = ray_delta_dir(w);
    int64_t sk = ray_delta_skip(w), n = w->len, nb = ray_delta_nblocks(sk + n);
    for (int64_t k = 0; k < nb; k++) {
        uint64_t m = dir[k].meta;
        if (k > 0 && !(m & RAY_DELTA_BLINK)) return false;
        if (m & RAY_DELTA_BASC) continue;
        int64_t r0 = (k << DL_SH) - sk, r1 = ((k + 1) << DL_SH) - sk;
        bool cut = r0 < 0 || r1 > n;
        if (!cut) return false;
        if (r0 < 0) r0 = 0;
        if (r1 > n) r1 = n;
        for (int64_t r = r0 + 1; r < r1; r++)
            if (ray_delta_get(w, r) < ray_delta_get(w, r - 1)) return false;
    }
    return true;
}

ray_t* ray_delta_slice(ray_t* v, int64_t off, int64_t len) {
    if (len == 0) return dl_empty(v->type);
    if (off == 0 && len == v->len) { ray_retain(v); return v; }
    ray_t* par = (ray_t*)ray_delta_store(v);
    int64_t at = (ray_delta_is_win(v) ? v->enc_b << DL_SH : 0) + ray_delta_skip(v) + off;   /* the parent's row */
    ray_t* w = ray_alloc(0);
    if (!w || RAY_IS_ERR(w)) return w ? w : ray_error("oom", NULL);
    ray_hdr_clear_ext(w);
    w->type = v->type;
    w->attrs = 0;
    w->enc = RAY_VENC_DELTA;
    w->len = len;
    ray_retain(par);
    w->ctx = par;
    w->enc_b = at >> DL_SH;
    w->enc_a = RAY_DELTA_WIN | ((at & (DL_B - 1)) << 8);
    /* order, nulls and bounds: closed form when ascending (nulls first,
     * the last row the max), one read of the rows otherwise */
    bool asc = ray_delta_asc(par) || dl_win_asc(w);
    bool nulls = false, any;
    int64_t lo = 0, hi = 0;
    if (asc) {
        int64_t nn = 0;
        if (par->attrs & RAY_ATTR_HAS_NULLS) nn = dl_search(w, -((i128)1 << 99), false);
        nulls = nn > 0;
        any = nn < len;
        if (any) { lo = ray_delta_get(w, nn); hi = ray_delta_get(w, len - 1); }
    } else {
        int64_t buf[DL_B];
        dl_win_ctx_t c = { w, 0 };
        lo = INT64_MAX; hi = INT64_MIN;
        for (int64_t s0 = 0; s0 < len; s0 += DL_B) {
            int64_t m = len - s0 < DL_B ? len - s0 : DL_B;
            dl_win_rows(&c, s0, m, buf);
            for (int64_t j = 0; j < m; j++) {
                int64_t r = buf[j];
                if (r == INT64_MIN) { nulls = true; continue; }
                lo = r < lo ? r : lo;
                hi = r > hi ? r : hi;
            }
        }
        any = lo <= hi;
        if (!any) lo = hi = 0;
    }
    w->enc_a |= (asc ? RAY_DELTA_ASC : 0) | (any ? 0 : DL_EMPTY);
    w->stat_lo = lo;
    w->stat_hi = hi;
    /* a window of a verified-sorted vector is sorted */
    w->attrs = nulls ? RAY_ATTR_HAS_NULLS : (par->attrs & RAY_ATTR_SORTED) ? RAY_ATTR_SORTED : 0;
    return w;
}

/* A Delta's rows last to first, for its reverse. */
static void dl_rev_rows(void* vc, int64_t start, int64_t m, int64_t* out) {
    dl_win_ctx_t* c = (dl_win_ctx_t*)vc;
    int64_t tmp[DL_B];
    dl_win_rows(c, c->v->len - start - m, m, tmp);
    for (int64_t j = 0; j < m; j++) out[j] = tmp[m - 1 - j];
}

ray_t* ray_delta_reverse(ray_t* v) {
    if (v->len == 0) return dl_empty(v->type);
    dl_win_ctx_t c = { v, 0 };
    return ray_delta_build(v->type, v->len, dl_rev_rows, &c, SIZE_MAX);   /* the same blocks' spans */
}

ray_t* ray_delta_compact(ray_t* v) {
    if (!ray_delta_is_win(v)) { ray_retain(v); return v; }
    dl_win_ctx_t c = { v, 0 };
    return ray_delta_build(v->type, v->len, dl_win_rows, &c, SIZE_MAX);
}

/* ---- ray_data / ray_cow ---- */

ray_t* ray_delta_pin(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (d) return d;
    ray_t* m = ray_delta_decode(v);
    if (!m || RAY_IS_ERR(m)) return m ? m : ray_error("oom", NULL);
    return ray_side_pin(v, m);                       /* takes m's reference */
}

void* ray_delta_data(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (RAY_LIKELY(d != NULL)) return (void*)d->data;
    if (v->len == 0) return (void*)v->data;          /* nothing to decode */
    d = ray_delta_pin(v);
    if (RAY_IS_ERR(d)) { ray_error_free(d); return NULL; }   /* the message stays in ray_error_msg */
    return (void*)d->data;
}

ray_t* ray_delta_cow(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    ray_t* c;
    if (d) c = ray_alloc_copy(d);
    else {
        ray_enc_decode_note(v->enc);                 /* a write decodes too */
        c = ray_delta_decode(v);
    }
    if (!c || RAY_IS_ERR(c)) return c ? c : ray_error("oom", NULL);
    ray_release(v);
    return c;
}

void ray_delta_check_pin(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (!d || RAY_IS_ERR(d)) return;
    uint8_t esz = ray_elem_size(v->type);
    uint8_t buf[RAY_MORSEL_ELEMS * 8];
    for (int64_t s = 0; s < v->len; s += RAY_MORSEL_ELEMS) {
        int64_t m = v->len - s < RAY_MORSEL_ELEMS ? v->len - s : RAY_MORSEL_ELEMS;
        ray_delta_fill(v, s, m, buf);
        if (d->len != v->len || memcmp(buf, (const char*)d->data + s * esz, (size_t)m * esz) != 0) {
            fprintf(stderr, "ray_delta_check_pin: a delta %s vector's pinned decode was written "
                            "(a writer skipped ray_cow)\n", ray_type_name(v->type));
            abort();
        }
    }
}

/* ---- Reductions ---- */

/* Sum of the non-null rows (128-bit) and their count, block by block. */
static void dl_sum(ray_t* v, i128* sum, int64_t* cnt) {
    int64_t sk = ray_delta_skip(v), p1 = sk + v->len, nb = ray_delta_nblocks(p1), nn = 0;
    const ray_delta_blk_t* dir = ray_delta_dir(v);
    const uint8_t* lanes = ray_delta_lanes(v);
    i128 tot = 0;
    for (int64_t b = 0; b < nb; b++) {
        int64_t j0 = b == 0 ? sk : 0, j1 = p1 - (b << DL_SH) < DL_B ? p1 - (b << DL_SH) : DL_B;
        uint8_t w = ray_delta_bw(dir[b].meta);
        if (!w) { tot += (i128)dir[b].base * (j1 - j0); nn += j1 - j0; continue; }
        const uint8_t* p = lanes + ray_delta_boff(dir[b].meta);
        uint64_t nl = ray_delta_mask(w);
        unsigned __int128 s = 0;
        int64_t k = 0;
        for (int64_t j = j0; j < j1; j++) {
            uint64_t l = ray_delta_lane_at(p, w, j);
            bool ok = l != nl;
            s += ok ? l : 0;
            k += ok;
        }
        tot += (i128)s * (i128)ray_delta_bstep(dir[b].meta) + (i128)dir[b].base * k;
        nn += k;
    }
    *sum = tot;
    *cnt = nn;
}

ray_t* ray_delta_first_last(ray_t* v, bool last, bool skip_nulls) {
    int64_t n = v->len;
    if (!skip_nulls || !(v->attrs & RAY_ATTR_HAS_NULLS)) return ray_delta_atom(v, last ? n - 1 : 0);
    if (last) { for (int64_t i = n - 1; i >= 0; i--) if (!ray_delta_is_null(v, i)) return ray_delta_atom(v, i); }
    else      { for (int64_t i = 0; i < n; i++) if (!ray_delta_is_null(v, i)) return ray_delta_atom(v, i); }
    return ray_typed_null(-v->type);
}

ray_t* ray_delta_reduce(uint16_t op, ray_t* v) {
    int64_t n = v->len;
    int8_t t = v->type;
    if (n == 0) return NULL;                         /* the reductions' own empty rules */
    if (op == OP_FIRST || op == OP_LAST) return ray_delta_atom(v, op == OP_FIRST ? 0 : n - 1);
    if (op == OP_MIN || op == OP_MAX) {
        if (v->enc_a & DL_EMPTY) return ray_typed_null(-t);
        return dl_int_atom(t, op == OP_MIN ? v->stat_lo : v->stat_hi);
    }
    if (op != OP_SUM && op != OP_AVG) return NULL;
    if (op == OP_SUM && (t == RAY_DATE || t == RAY_TIMESTAMP)) return NULL;   /* sum's type error */
    { int64_t es; if (ray_enc_sum(v, &es)) { ray_t* r = ray_enc_sum_reduce(op, v, es); if (r) return r; } }   /* the header's sum */
    i128 s;
    int64_t cnt;
    dl_sum(v, &s, &cnt);
    if (op == OP_SUM) {
        int64_t w = (int64_t)(uint64_t)(unsigned __int128)s;   /* the wrapped total */
        return t == RAY_TIME ? ray_time(w) : ray_i64(w);
    }
    if (cnt == 0) return ray_typed_null(-RAY_F64);
    unsigned __int128 u = (unsigned __int128)s;
    return ray_f64(ray_i128_to_f64((int64_t)(uint64_t)(u >> 64), (uint64_t)u) / (double)cnt);
}

/* ---- Searches and comparisons ---- */

/* Row i's value, a null as a value below every bound. */
static inline i128 dl_val(ray_t* v, int64_t i) {
    return ray_delta_is_null(v, i) ? -((i128)1 << 100) : (i128)ray_delta_at(v, i);
}

/* dl_search for an ascending v that owns its blocks and holds no null:
 * every block's base is its first row, so the block is found from the
 * directory alone (one 16-byte load a step) and the row from its lanes. */
static int64_t dl_search_bases(ray_t* v, i128 x, bool strict) {
    int64_t n = v->len, nb = ray_delta_nblocks(n);
    const ray_delta_blk_t* dir = (const ray_delta_blk_t*)(const void*)v->data;
    #define DL_BOK(y) (strict ? (i128)(y) > x : (i128)(y) >= x)
    int64_t lo = 0, hi = nb;                         /* the first block whose first row passes */
    while (lo < hi) {
        int64_t mid = (lo + hi) >> 1;
        if (DL_BOK(dir[mid].base)) hi = mid; else lo = mid + 1;
    }
    if (lo == 0) return 0;
    const ray_delta_blk_t* b = &dir[lo - 1];         /* the answer is in this block or starts the next */
    uint8_t w = ray_delta_bw(b->meta);
    int64_t r0 = (lo - 1) << DL_SH, a = 1, e = dl_brows(n, lo - 1);
    if (!w) return r0 + e;                           /* one value, it does not pass */
    const uint8_t* p = ray_delta_lanes(v) + ray_delta_boff(b->meta);
    while (a < e) {                                  /* lane 0 is the base: it does not pass */
        int64_t mid = (a + e) >> 1;
        if (DL_BOK((i128)b->base + (i128)ray_delta_lane_at(p, w, mid) * (i128)ray_delta_bstep(b->meta))) e = mid; else a = mid + 1;
    }
    #undef DL_BOK
    return r0 + a;
}

/* An ascending v's first row whose value is >= x (strict: > x). */
static int64_t dl_search(ray_t* v, i128 x, bool strict) {
    int64_t n = v->len;
    if (n == 0) return 0;
    if (!ray_delta_is_win(v) && !(v->attrs & RAY_ATTR_HAS_NULLS) && !(v->enc_a & DL_EMPTY))
        return dl_search_bases(v, x, strict);
    #define DL_OK(i) (strict ? dl_val(v, i) > x : dl_val(v, i) >= x)
    /* the first block whose last row passes (rows in window coordinates:
     * block k holds [k * B - skip, (k + 1) * B - skip) cut to [0, n)) */
    int64_t sk = ray_delta_skip(v), nb = ray_delta_nblocks(sk + n);
    #define DL_LAST(k) ((((k) + 1) << DL_SH) - sk < n ? (((k) + 1) << DL_SH) - sk - 1 : n - 1)
    int64_t lo = 0, hi = nb;
    while (lo < hi) {
        int64_t mid = (lo + hi) >> 1;
        if (DL_OK(DL_LAST(mid))) hi = mid; else lo = mid + 1;
    }
    if (lo == nb) return n;
    int64_t a = (lo << DL_SH) - sk, b = DL_LAST(lo);   /* row b passes */
    if (a < 0) a = 0;
    #undef DL_LAST
    while (a < b) {
        int64_t mid = (a + b) >> 1;
        if (DL_OK(mid)) b = mid; else a = mid + 1;
    }
    #undef DL_OK
    return a;
}

int64_t ray_delta_search(ray_t* v, int64_t x, bool strict) {
    return dl_search(v, x, strict);
}

typedef struct {
    ray_t* v;
    i128   lo, hi;          /* the value interval */
    bool   neg, nullres;
    bool   runs;            /* ascending: [nn) null, [a, b) inside */
    int64_t nn, a, b;
} dl_test_ctx_t;

static bool dl_test_fill(void* vc, int64_t start, int64_t rows, uint8_t* out) {
    dl_test_ctx_t* c = (dl_test_ctx_t*)vc;
    uint8_t in = (uint8_t)!c->neg, outv = (uint8_t)c->neg, nr = (uint8_t)c->nullres;
    if (c->runs) {
        for (int64_t i = 0; i < rows; i++) {
            int64_t r = start + i;
            out[i] = r < c->nn ? nr : (r >= c->a && r < c->b) ? in : outv;
        }
        return true;
    }
    ray_t* v = c->v;
    const ray_delta_blk_t* dir = ray_delta_dir(v);
    const uint8_t* lanes = ray_delta_lanes(v);
    int64_t end = start + rows, sk = ray_delta_skip(v);
    for (int64_t r = start; r < end; ) {
        int64_t b = (r + sk) >> DL_SH, j0 = (r + sk) & (DL_B - 1);
        int64_t m = DL_B - j0;
        if (m > end - r) m = end - r;
        uint8_t* o = out + (r - start);
        uint64_t meta = dir[b].meta;
        uint8_t w = ray_delta_bw(meta);
        i128 base = dir[b].base;
        i128 top = w ? base + ((i128)ray_delta_mask(w) - 1) * (i128)ray_delta_bstep(meta) : base;   /* the block's bound */
        bool bnull = ray_delta_bnull(meta);
        if (!bnull && c->lo <= base && top <= c->hi) memset(o, in, (size_t)m);
        else if (!bnull && (top < c->lo || base > c->hi)) memset(o, outv, (size_t)m);
        else {
            const uint8_t* p = lanes + ray_delta_boff(meta);
            uint64_t nl = ray_delta_mask(w);
            i128 a = c->lo - base, z = c->hi - base;
            uint64_t st = ray_delta_bstep(meta);
            if (st != 1) {                           /* a stepped block: the bounds over the step */
                a = a <= 0 ? a / (i128)st : (a + (i128)st - 1) / (i128)st;   /* lane >= ceil(a / st) */
                z = z >= 0 ? z / (i128)st : -((-z + (i128)st - 1) / (i128)st);   /* lane <= floor(z / st) */
            }
            for (int64_t j = 0; j < m; j++) {
                uint64_t l = ray_delta_lane_at(p, w, j0 + j);
                o[j] = l == nl ? nr : ((i128)l >= a && (i128)l <= z) ? in : outv;
            }
        }
        r += m;
    }
    return true;
}

ray_t* ray_delta_range_test(ray_t* v, i128 lo, i128 hi, bool neg, bool nullres) {
    int64_t n = v->len;
    bool may_null = (v->attrs & RAY_ATTR_HAS_NULLS) != 0;
    bool empty = (v->enc_a & DL_EMPTY) != 0;
    if (empty || lo > hi || hi < v->stat_lo || lo > v->stat_hi) {       /* no non-null row inside */
        if (!may_null || nullres == neg) return ray_bits_const(n, neg);
    } else if (lo <= v->stat_lo && hi >= v->stat_hi) {                 /* every non-null row inside */
        if (!may_null || nullres == !neg) return ray_bits_const(n, !neg);
    }
    dl_test_ctx_t c = { .v = v, .lo = lo, .hi = hi, .neg = neg, .nullres = nullres };
    if (ray_delta_asc(v)) {
        c.runs = true;
        c.nn = may_null ? dl_search(v, -((i128)1 << 99), false) : 0;
        c.a = dl_search(v, lo, false);
        c.b = dl_search(v, hi, true);
        if (c.a < c.nn) c.a = c.nn;
        if (c.b < c.a) c.b = c.a;
    }
    return ray_bits_build(n, dl_test_fill, &c, true);
}

static bool dl_int_type(int8_t t) {
    return t == RAY_U8 || t == RAY_I16 || t == RAY_I32 || t == RAY_I64;
}

/* An integer atom's value (integers, or v's own temporal type). */
static bool dl_atom_i64(ray_t* x, int8_t vt, int64_t* out, bool* isnull) {
    if (!x || RAY_IS_ERR(x) || x->type >= 0) return false;
    int8_t at = (int8_t)-x->type;
    if (!(dl_int_type(at) && dl_int_type(vt)) && at != vt) return false;
    *isnull = at != RAY_U8 && RAY_ATOM_IS_NULL(x);
    switch (ray_elem_size(at)) {
    case 1:  *out = x->u8;  break;
    case 2:  *out = x->i16; break;
    case 4:  *out = x->i32; break;
    default: *out = x->i64; break;
    }
    return true;
}

ray_t* ray_delta_cmp(ray_t* v, uint16_t op, ray_t* atom, bool flip) {
    int64_t c;
    bool cnull = false;
    if (!dl_atom_i64(atom, v->type, &c, &cnull)) return NULL;
    if (flip) op = op == OP_LT ? OP_GT : op == OP_LE ? OP_GE : op == OP_GT ? OP_LT : op == OP_GE ? OP_LE : op;
    i128 lo, hi;
    bool neg = false, nullres;
    const i128 NEG = -((i128)1 << 100), POS = (i128)1 << 100;
    if (cnull) {                                     /* non-null rows are above c; null rows equal it */
        switch (op) {
        case OP_EQ: lo = 1; hi = 0; nullres = true; break;
        case OP_NE: lo = 1; hi = 0; neg = true; nullres = false; break;
        case OP_LT: lo = 1; hi = 0; nullres = false; break;
        case OP_LE: lo = 1; hi = 0; nullres = true; break;
        case OP_GT: lo = NEG; hi = POS; nullres = false; break;
        case OP_GE: lo = NEG; hi = POS; nullres = true; break;
        default: return NULL;
        }
    } else {
        switch (op) {
        case OP_EQ: lo = c; hi = c; nullres = false; break;
        case OP_NE: lo = c; hi = c; neg = true; nullres = true; break;
        case OP_LT: lo = NEG; hi = (i128)c - 1; nullres = true; break;
        case OP_LE: lo = NEG; hi = c; nullres = true; break;
        case OP_GT: lo = (i128)c + 1; hi = POS; nullres = false; break;
        case OP_GE: lo = c; hi = POS; nullres = false; break;
        default: return NULL;
        }
    }
    ray_t* r = ray_delta_range_test(v, lo, hi, neg, nullres);
    if (r && RAY_IS_ERR(r)) { ray_error_free(r); r = NULL; }
    return r;
}

ray_t* ray_delta_within(ray_t* v, ray_t* lo, ray_t* hi) {
    int64_t a, b;
    bool an = false, bn = false;
    if (!dl_atom_i64(lo, v->type, &a, &an) || !dl_atom_i64(hi, v->type, &b, &bn) || an || bn) return NULL;
    ray_t* r = ray_delta_range_test(v, a, b, false, false);   /* a null row is in no range */
    if (r && RAY_IS_ERR(r)) { ray_error_free(r); r = NULL; }
    return r;
}

ray_t* ray_delta_shift(ray_t* v, int64_t c, int8_t out_type) {
    if (!ray_delta_type_ok(out_type) || ray_elem_size(out_type) != ray_elem_size(v->type)) return NULL;
    i128 tlo = ray_elem_size(out_type) == 8 ? (i128)INT64_MIN + 1 : (i128)INT32_MIN + 1;
    i128 thi = ray_elem_size(out_type) == 8 ? (i128)INT64_MAX : (i128)INT32_MAX;
    bool empty = (v->enc_a & DL_EMPTY) != 0;
    if (!empty && ((i128)v->stat_lo + c < tlo || (i128)v->stat_hi + c > thi)) return NULL;
    if (ray_delta_is_win(v)) {                       /* a window: its own blocks first */
        ray_t* cp = ray_delta_compact(v);
        if (!cp || RAY_IS_ERR(cp)) return cp;
        ray_t* r = ray_delta_shift(cp, c, out_type);
        ray_release(cp);
        return r;
    }
    int64_t n = v->len, nb = ray_delta_nblocks(n);
    size_t pay = ray_delta_payload_bytes(n, (uint64_t)v->enc_b);
    ray_t* o = ray_alloc(pay);
    if (!o || RAY_IS_ERR(o)) return o ? o : ray_error("oom", NULL);
    ray_hdr_clear_ext(o);
    o->type = out_type;
    o->attrs = v->attrs & (RAY_ATTR_HAS_NULLS | RAY_ATTR_SORTED);   /* a shift keeps the order */
    o->enc = RAY_VENC_DELTA;
    o->len = n;
    o->enc_a = v->enc_a & ~(int64_t)RAY_DELTA_HSUM;   /* the rows moved: no recorded sum */
    o->enc_b = v->enc_b;
    o->stat_lo = empty ? 0 : (int64_t)((uint64_t)v->stat_lo + (uint64_t)c);
    o->stat_hi = empty ? 0 : (int64_t)((uint64_t)v->stat_hi + (uint64_t)c);
    memcpy(o->data, v->data, pay);
    ray_delta_blk_t* dir = (ray_delta_blk_t*)(void*)o->data;
    for (int64_t b = 0; b < nb; b++) dir[b].base = (int64_t)((uint64_t)dir[b].base + (uint64_t)c);
    return o;
}

/* ---- Element-wise ops ---- */

/* A plain vector of v's type holding rows lo, hi (and a null when v may
 * hold one): the sample `apply` answers. */
static ray_t* dl_sample(ray_t* v, bool with_null) {
    int64_t k = with_null ? 3 : 2;
    ray_t* s = ray_vec_new(v->type, k);
    if (!s || RAY_IS_ERR(s)) return s ? s : ray_error("oom", NULL);
    s->len = k;
    bool w8 = ray_elem_size(v->type) == 8;
    int64_t r[3] = { v->stat_lo, v->stat_hi, w8 ? NULL_I64 : NULL_I32 };
    for (int64_t i = 0; i < k; i++) {
        if (w8) ((int64_t*)(void*)s->data)[i] = r[i];
        else    ((int32_t*)(void*)s->data)[i] = (int32_t)r[i];
    }
    if (with_null) s->attrs |= RAY_ATTR_HAS_NULLS;
    return s;
}

/* Row i of a plain sample answer as int64; *isnull when null. */
static int64_t dl_srow(ray_t* r, int64_t i, bool* isnull) {
    const void* d = r->data;
    int64_t x;
    switch (ray_elem_size(r->type)) {
    case 2:  x = ((const int16_t*)d)[i]; *isnull = x == NULL_I16; break;
    case 4:  x = ((const int32_t*)d)[i]; *isnull = x == NULL_I32; break;
    default: x = ((const int64_t*)d)[i]; *isnull = x == NULL_I64; break;
    }
    return x;
}

static inline i128 dl_floordiv(i128 x, i128 k) { i128 q = x / k; return (x % k != 0 && (x < 0) != (k < 0)) ? q - 1 : q; }

/* A monotone map of a Delta's rows (div or xbar by c > 0), a block at a
 * time into the builder. */
typedef struct { ray_t* v; int64_t c; bool xbar; } dl_map_ctx_t;
static void dl_map_rows(void* vc, int64_t start, int64_t m, int64_t* out) {
    dl_map_ctx_t* c = (dl_map_ctx_t*)vc;
    dl_win_ctx_t w = { c->v, 0 };
    dl_win_rows(&w, start, m, out);
    for (int64_t j = 0; j < m; j++) {
        if (out[j] == INT64_MIN) continue;
        i128 q = dl_floordiv(out[j], c->c);
        out[j] = (int64_t)(c->xbar ? q * c->c : q);
    }
}

ray_t* ray_delta_binop(uint16_t opcode, int kind, ray_delta_apply2_fn apply, void* ctx,
                       ray_t* left, ray_t* right) {
    bool ld = !ray_is_atom(left) && ray_is_vec(left) && ray_is_delta(left);
    bool rd = !ray_is_atom(right) && ray_is_vec(right) && ray_is_delta(right);
    if (ld == rd) return NULL;
    ray_t* v = ld ? left : right;
    ray_t* a = ld ? right : left;
    if (!ray_is_atom(a)) return NULL;
    if (opcode >= OP_EQ && opcode <= OP_GE) return ray_delta_cmp(v, opcode, a, !ld);
    int64_t n = v->len;
    int64_t c;
    bool cnull = false;
    if (n < RAY_DELTA_MIN_ROWS || !apply || !dl_atom_i64(a, v->type, &c, &cnull) || cnull) return NULL;
    if (v->enc_a & DL_EMPTY) return NULL;
    bool shift = opcode == OP_ADD || (opcode == OP_SUB && ld);
    bool unop = ld && kind != RAY_DELTA_OP_NONE && c > 0;
    if (!shift && !unop) return NULL;
    /* the element-wise op on the sample fixes the type and the values */
    bool may_null = (v->attrs & RAY_ATTR_HAS_NULLS) != 0;
    ray_t* s = dl_sample(v, may_null);
    if (!s || RAY_IS_ERR(s)) { if (s) ray_error_free(s); return NULL; }
    ray_t* res = apply(ctx, ld ? s : a, ld ? a : s);
    ray_release(s);
    if (!res) return NULL;
    if (RAY_IS_ERR(res)) { ray_error_free(res); ray_error_clear(); return NULL; }
    ray_t* out = NULL;
    int8_t t = res->type;
    if (!ray_is_vec(res) || (res->enc & RAY_VENC_NONRESIDENT) || res->len != (may_null ? 3 : 2) ||
        !ray_delta_type_ok(t))
        goto done;
    bool n0, n1, n2 = true;
    i128 r0 = dl_srow(res, 0, &n0), r1 = dl_srow(res, 1, &n1);
    if (may_null) (void)dl_srow(res, 2, &n2);
    if (n0 || n1 || !n2) goto done;                  /* a null must stay null, a value a value */
    if (shift) {
        i128 sg = opcode == OP_SUB ? -(i128)c : (i128)c;
        if (r0 != (i128)v->stat_lo + sg || r1 != (i128)v->stat_hi + sg) goto done;
        out = ray_delta_shift(v, (int64_t)sg, t);
        goto done;
    }
    {
        bool xbar = kind == RAY_DELTA_OP_XBAR;
        i128 f0 = dl_floordiv(v->stat_lo, c), f1 = dl_floordiv(v->stat_hi, c);
        if (xbar) { f0 *= c; f1 *= c; }
        if (r0 != f0 || r1 != f1) goto done;
        i128 tlo = ray_elem_size(t) == 8 ? (i128)INT64_MIN + 1 : (i128)INT32_MIN + 1;
        i128 thi = ray_elem_size(t) == 8 ? (i128)INT64_MAX : (i128)INT32_MAX;
        if (f0 < tlo || f1 > thi) goto done;
        dl_map_ctx_t mc = { v, c, xbar };
        out = ray_delta_build(t, n, dl_map_rows, &mc, ray_delta_want_bytes(t, n));
        if (out && !RAY_IS_ERR(out) && (v->attrs & RAY_ATTR_SORTED) && !(out->attrs & RAY_ATTR_HAS_NULLS))
            out->attrs |= RAY_ATTR_SORTED;           /* a monotone map keeps the order */
    }
done:
    ray_release(res);
    if (out && RAY_IS_ERR(out)) { ray_error_free(out); out = NULL; }
    return out;
}
