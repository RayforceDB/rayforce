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

#include <float.h>
#include "ops/internal.h"
#include "lang/internal.h"
#include "mem/sys.h"
#include "store/embmodel.h"
#include "core/pool.h"
#include <stdatomic.h>
#include "core/errpath.h"
/* a path as messages show it: a long one by its tail (#1886) */
#define EPATH(p) ray_err_path((p), (char[RAY_ERR_PATH_MAX + 1]){0})

/* ==========================================================================
 *  Rayfall builtins — direct metrics, exact KNN, HNSW lifecycle/query
 *
 *  Column shape for all builtins accepting a "column" argument:
 *    RAY_LIST whose entries are numeric vectors (RAY_F32 preferred,
 *    RAY_F64/RAY_I32/RAY_I64 coerced to double).  All entries must have
 *    the same length == D.
 *
 *  Output of knn / ann:  table {_rowid: I64, _dist: F64} sorted ascending.
 * ========================================================================== */

static bool rayvec_is_numeric(ray_t* v) {
    if (!v || !ray_is_vec(v)) return false;
    return v->type == RAY_F32 || v->type == RAY_F64
        || v->type == RAY_I32 || v->type == RAY_I64;
}

/* A coordinate as a double.  An integer null (0Ni, 0Nl) is missing, as a
 * float null is: NaN, not its sentinel's value near -9.2e18 (#3346). */
static double rayvec_at_f64(ray_t* v, int64_t i) {
    void* d = ray_data(v);
    switch (v->type) {
        case RAY_F32: return (double)((float*)d)[i];
        case RAY_F64: return ((double*)d)[i];
        case RAY_I32: { int32_t x = ((int32_t*)d)[i]; return x == NULL_I32 ? NULL_F64 : (double)x; }
        case RAY_I64: { int64_t x = ((int64_t*)d)[i]; return x == NULL_I64 ? NULL_F64 : (double)x; }
        default:      return 0.0;
    }
}

/* Copy a numeric vector into a float buffer, for the HNSW index and its
 * search.  Assumes v->len == dim. */
static void rayvec_to_floats(ray_t* v, float* dst, int32_t dim) {
    void* d = ray_data(v);
    switch (v->type) {
        case RAY_F32: memcpy(dst, d, (size_t)dim * sizeof(float)); return;
        case RAY_F64: for (int32_t i = 0; i < dim; i++) dst[i] = (float)((double*)d)[i]; return;
        /* through double, as before: a direct I64 -> float cast rounds once,
         * through double twice, and the index keeps the old values */
        case RAY_I32:
        case RAY_I64:
            for (int32_t i = 0; i < dim; i++) dst[i] = (float)rayvec_at_f64(v, i);
            return;
        default:      for (int32_t i = 0; i < dim; i++) dst[i] = 0.0f; return;
    }
}

/* Validate list of numeric vectors, set *out_dim to the common length.
 * Returns 0 on success, non-zero on error. */
static int list_vec_validate(ray_t* list, int32_t* out_dim) {
    if (!list || list->type != RAY_LIST) return 1;
    if (list->len <= 0) { *out_dim = 0; return 0; }
    ray_t* first = ray_list_get(list, 0);
    if (!rayvec_is_numeric(first) || first->len <= 0) return 2;
    int32_t dim = (int32_t)first->len;
    for (int64_t i = 1; i < list->len; i++) {
        ray_t* e = ray_list_get(list, i);
        if (!rayvec_is_numeric(e) || e->len != dim) return 3;
    }
    *out_dim = dim;
    return 0;
}

/* Flatten LIST of numeric vectors into a new float[] buffer.
 * Caller frees with ray_free_raw. */
static float* list_flatten_floats(ray_t* list, int32_t dim, int64_t* out_n) {
    int64_t n = list->len;
    *out_n = n;
    if (n == 0) return NULL;
    float* buf = (float*)ray_calloc_raw((size_t)n * (size_t)dim * sizeof(float));
    if (!buf) return NULL;
    for (int64_t i = 0; i < n; i++) {
        ray_t* e = ray_list_get(list, i);
        rayvec_to_floats(e, buf + i * dim, dim);
    }
    return buf;
}

/* Metric kinds:
 *   COS_DIST    → 1 - cos(a, b)        (lower = closer, range [0, 2])
 *   INNER_PROD  → raw dot(a, b)         (sign varies — not a distance)
 *   L2_DIST     → sqrt(Σ (a - b)^2)     (lower = closer)
 * These are the values returned by .emb.cos-dist / .emb.inner-prod / .emb.l2-dist builtins. */
typedef enum { MET_COS_DIST, MET_INNER_PROD, MET_L2_DIST } metric_kind_t;

/* A row as emb_redo reads it: the numbers of an F32 or F64 row, or, for an
 * integer one, the row itself (a ray_t*), element by element.  Two words, so
 * that it goes in registers. */
typedef struct { const void* p; int8_t type; } emb_row_t;

static inline double emb_at(emb_row_t r, int64_t j) {
    return r.type == RAY_F32 ? (double)((const float*)r.p)[j]
         : r.type == RAY_F64 ? ((const double*)r.p)[j] : rayvec_at_f64((ray_t*)(uintptr_t)r.p, j);
}

/* Whether a sum of squares is out of the range in which it is kept: below
 * MIN/EPSILON of the width (2^-970, 2^-103), past MAX, or NaN.  On the bits,
 * as a sum of squares is not negative: one compare, not two. */
static inline bool emb_out_f64(double x) {
    uint64_t b; memcpy(&b, &x, sizeof b);
    return b - ((uint64_t)53 << 52) > UINT64_C(0x7FEFFFFFFFFFFFFF) - ((uint64_t)53 << 52);
}
static inline bool emb_out_f32(float x) {
    uint32_t b; memcpy(&b, &x, sizeof b);
    return b - ((uint32_t)24 << 23) > UINT32_C(0x7F7FFFFF) - ((uint32_t)24 << 23);
}

static __attribute__((noinline, cold)) double emb_redo(metric_kind_t k, emb_row_t r, const emb_query_t* q);

/* The cosine distance from the sums of a row: its dot with the query, its
 * squared norm, and the query's norm.  A null coordinate on either side makes
 * a sum NaN, and the distance is then missing, even when the other vector is
 * all zeros; a zero vector with every coordinate present is orthogonal to
 * everything, at 1.0.  Squares of numbers are never NaN, so a NaN norm comes
 * from a null coordinate only, never from overflow. */
static inline double cos_dist_of(double acc, double nn, double q_norm, double denom) {
    if (nn != nn || q_norm != q_norm) return NULL_F64;
    return 1.0 - (denom > 0.0 ? acc / denom : 0.0);
}

/* The distance kernels, one for each float width, in the width of the rows:
 * plain loops over two arrays, which is the shape that turns into SIMD.  Out
 * of line, so that the row loop around them is not what gets vectorized.
 *
 * A sum of squares of finite numbers can overflow to infinity or lose every
 * digit to underflow (#3345); the kernel then hands the row to emb_redo, out
 * of line, so that row_score stays a jump to the kernel and the kernel's own
 * path a leaf.  A sum at least MIN/EPSILON of the width, and finite, holds
 * every term rounded to a subnormal or to zero to within a rounding of the
 * whole, so it is kept: one compare after the loop (emb_out_*), which is all
 * an ordinary row pays (an l2 of 0, a row equal to the query, is one pass
 * more).  A cosine query is IN with a sum of squares at most a quarter of MAX
 * (an eighth for floats) and at least MIN/EPSILON, scaled there once by
 * emb_query_sums when it is not, so that a row's dot product with it can
 * neither overflow nor lose the row's digits, and only the row's own sum
 * sends it back.  A missing coordinate (NaN) gives null, as cos_dist_of
 * does.  `q_mode` is the query's EMB_Q_* for the width; emb_cos_redo passes
 * KEEP for the kernel's own answer.  No more than six integer arguments, so
 * that on SysV x86-64 none is on the stack and row_score's call stays a
 * jump (elsewhere, Win64, it only costs a little speed). */
#define DEF_SCORE(SUF, T, TY)                                                 \
static __attribute__((noinline)) double score_##SUF(metric_kind_t k, const T* a, const T* q, \
                                                    double q_norm, int32_t dim, int q_mode, \
                                                    const emb_query_t* qq) { \
    if (k == MET_L2_DIST) {                                                   \
        T acc = 0;                                                            \
        for (int32_t j = 0; j < dim; j++) { T d = a[j] - q[j]; acc += d * d; } \
        if (RAY_UNLIKELY(emb_out_##SUF(acc)) && !isnan(acc))                  \
            return emb_redo(k, (emb_row_t){ a, TY }, qq);                     \
        return sqrt((double)acc);                                             \
    }                                                                         \
    if (k == MET_INNER_PROD) {                                                \
        T acc = 0;                                                            \
        for (int32_t j = 0; j < dim; j++) acc += a[j] * q[j];                 \
        return (double)acc;                                                   \
    }                                                                         \
    T acc = 0, nn = 0;                                                        \
    for (int32_t j = 0; j < dim; j++) { acc += a[j] * q[j]; nn += a[j] * a[j]; } \
    if (RAY_UNLIKELY(emb_out_##SUF(nn)) && q_mode != EMB_Q_KEEP && !isnan(nn)) \
        return emb_redo(k, (emb_row_t){ a, TY }, qq);                         \
    double denom = q_norm * sqrt((double)nn);                                 \
    return cos_dist_of((double)acc, (double)nn, q_norm, denom);               \
}
DEF_SCORE(f64, double, RAY_F64)
DEF_SCORE(f32, float,  RAY_F32)

/* hi + lo += x, the rounding of hi + x kept in lo.  Every step through a
 * volatile, so that -fassociative-math (the release flags) cannot fold the
 * error to 0. */
static void emb_acc2(double* hi, double* lo, double x) {
    volatile double s = *hi + x;
    volatile double xb = s - *hi;
    volatile double hb = s - xb;
    volatile double ex = x - xb, eh = *hi - hb;
    *lo += ex + eh;
    *hi = s;
}

/* l2 of a row whose sum fell out of range, in one pass in doubles:
 * each difference is squared in one of three bands, scaled into range by a
 * power of two, which is exact (Blue's algorithm, as LAPACK's dnrm2), so that
 * no square overflows or underflows.  The band of the largest is summed with
 * its roundings kept, those of each difference too, as an l2 within a
 * rounding of DBL_MAX is null or not on their account: past DBL_MAX it is
 * infinite, and so null.  A difference that is not finite gives what the
 * kernel's sum did: infinity, or NaN. */
static double emb_l2_redo(emb_row_t r, const emb_query_t* q) {
    /* The roundings kept here are exact only in the order written: clang's
     * -fassociative-math (the release flags) regroups the sums of them past
     * the volatiles, and an answer within a rounding of DBL_MAX came out the
     * other side of it (#3554).  Off for this function only, so the kernels
     * keep the release flags; GCC keeps the order as written. */
#if defined(__clang__)
#  pragma clang fp reassociate(off)
#endif
    const double TSML = 0x1p-511, TBIG = 0x1p486, SSML = 0x1p600, SBIG = 0x1p-538;
    bool f32 = r.type == RAY_F32;
    double sml = 0.0, med = 0.0, hi = 0.0, lo = 0.0, bad = 0.0;
    for (int32_t j = 0; j < q->dim; j++) {
        double a = emb_at(r, j), b = f32 ? (double)q->f[j] : q->d[j];
        double d = fabs(a - b), y;
        if (d < TSML) { y = d * SSML; sml += y * y; continue; }
        if (d <= TBIG) { med += d * d; continue; }
        /* a difference past DBL_MAX, or not a number: so is the answer */
        if (!(d <= DBL_MAX)) { bad += d; continue; }
        /* a - b is s + e exactly: the larger first, s - x is exact and
         * cannot overflow (Fast2Sum), through volatiles as in emb_acc2 */
        double x = a, w = -b;
        if (fabs(w) > fabs(x)) { x = -b; w = a; }
        volatile double s = x + w;
        volatile double sx = s - x;
        double e = w - sx;
        y = s * SBIG;
        double ye = e * SBIG;
        volatile double p = y * y;
        double pv = p;
        emb_acc2(&hi, &lo, pv);
        lo += fma(y, y, -pv) + 2.0 * y * ye;
    }
    if (bad != 0.0) return bad;
    if (hi > 0.0) {
        /* the middle band can matter beside the largest, the smallest cannot */
        emb_acc2(&hi, &lo, scalbn(med, -1076));
        double r = sqrt(hi);
        r += (fma(-r, r, hi) + lo) / (2.0 * r);
        return r * 0x1p538;
    }
    if (med > 0.0) return sml > 0.0 ? hypot(sqrt(med), sqrt(sml) * 0x1p-600) : sqrt(med);
    return sqrt(sml) * 0x1p-600;
}

/* cosine of a row the kernel sent back: a row of zeros is at 1, which one pass
 * finds; any other is taken again in doubles, the row and the query each
 * scaled by a power of two to their largest, which the angle does not see. */
static double emb_cos_redo(emb_row_t r, const emb_query_t* q) {
    bool f32 = r.type == RAY_F32;
    int32_t dim = q->dim;
    double ma = 0.0;
    for (int32_t j = 0; j < dim; j++) {
        double a = fabs(emb_at(r, j));
        ma = a > ma ? a : ma;
    }
    if (ma == 0.0) return 1.0;
    /* infinite coordinates: the kernel's answer, as a query that is KEEP gets */
    if (!isfinite(ma)) {
        if (f32) return score_f32(MET_COS_DIST, (const float*)r.p, q->f, q->norm, dim, EMB_Q_KEEP, q);
        if (r.type == RAY_F64) return score_f64(MET_COS_DIST, (const double*)r.p, q->d, q->norm, dim, EMB_Q_KEEP, q);
    }
    int ea = ilogb(ma), eq = ilogb(f32 ? q->big32 : q->big64);
    double acc = 0.0, na = 0.0, nq = 0.0;
    for (int32_t j = 0; j < dim; j++) {
        double a = scalbn(emb_at(r, j), -ea);
        double b = scalbn(f32 ? (double)q->f[j] : q->d[j], -eq);
        acc += a * b; na += a * a; nq += b * b;
    }
    return 1.0 - acc / (sqrt(na) * sqrt(nq));
}

/* The rows the kernel sends back most often are not extreme: a row equal to
 * the query (an l2 of 0) and a row of zeros (a cosine of 1).  Their answer is
 * the kernel's, so before the passes above, a pass in the row's own width
 * looks for them: in blocks of EMB_BLK, each a plain loop with no branch and
 * a fixed count, its flags as wide as the numbers, the shape that turns into
 * SIMD, and the first block that differs ends it, so
 * that an extreme row pays little for it.  Not cold, so that they are
 * compiled for speed.  Each tests exactly, not by a sum: a row whose
 * differences are tiny but not 0 is not equal, though the sum of their
 * squares rounds to 0, and goes on to emb_l2_redo. */
#define EMB_BLK 32
#define DEF_SAME(SUF, T, M)                                                   \
static __attribute__((noinline, hot)) bool emb_same_##SUF(const T* a, const T* q, int32_t dim) { \
    int32_t j0 = 0;                                                           \
    for (; dim - j0 >= EMB_BLK; j0 += EMB_BLK) {                              \
        M ne = 0;                                                             \
        for (int32_t j = 0; j < EMB_BLK; j++) ne |= -(M)(a[j0 + j] != q[j0 + j]); \
        if (ne) return false;                                                 \
    }                                                                         \
    M ne = 0;                                                                 \
    for (int32_t j = j0; j < dim; j++) ne |= -(M)(a[j] != q[j]);              \
    return !ne;                                                               \
}                                                                             \
static __attribute__((noinline, hot)) bool emb_zero_##SUF(const T* a, int32_t dim) { \
    int32_t j0 = 0;                                                           \
    for (; dim - j0 >= EMB_BLK; j0 += EMB_BLK) {                              \
        M nz = 0;                                                             \
        for (int32_t j = 0; j < EMB_BLK; j++) nz |= -(M)(a[j0 + j] != 0);     \
        if (nz) return false;                                                 \
    }                                                                         \
    M nz = 0;                                                                 \
    for (int32_t j = j0; j < dim; j++) nz |= -(M)(a[j] != 0);                 \
    return !nz;                                                               \
}
DEF_SAME(f64, double, int64_t)
DEF_SAME(f32, float,  int32_t)

static __attribute__((noinline, cold)) double emb_redo(metric_kind_t k, emb_row_t r, const emb_query_t* q) {
    if (k == MET_L2_DIST) {
        if (r.type == RAY_F64 && emb_same_f64((const double*)r.p, q->d, q->dim)) return 0.0;
        if (r.type == RAY_F32 && emb_same_f32((const float*)r.p, q->f, q->dim)) return 0.0;
        return emb_l2_redo(r, q);
    }
    if (r.type == RAY_F64 && emb_zero_f64((const double*)r.p, q->dim)) return 1.0;
    if (r.type == RAY_F32 && emb_zero_f32((const float*)r.p, q->dim)) return 1.0;
    return emb_cos_redo(r, q);
}

/* Room for a query of `dim` numbers, doubles then floats, as before #3345;
 * emb_query_sums once they are in, with the sum of their squares, which the
 * loop filling them took on the way. */
static bool emb_query_alloc(emb_query_t* q, int32_t dim) {
    q->d = (double*)ray_calloc_raw((size_t)(dim > 0 ? dim : 1) * (sizeof(double) + sizeof(float)));
    if (!q->d) return false;
    q->f = (float*)(void*)(q->d + dim);
    q->cd = q->d;
    q->cf = q->f;
    q->cbuf = NULL;
    q->dim = dim;
    return true;
}

/* How a cosine is taken against the query, in each width (EMB_Q_*), and a
 * number whose power of two emb_cos_redo scales it by.  A sum of squares in
 * range says all: its root is near enough the largest, and the kernels take
 * the query as it is.  Only a sum out of range (a query past the width, of
 * zeros, tiny, or with a missing coordinate) takes a pass to find the
 * largest, once for the query, not for every row: a query of finite numbers
 * not all zero is then scaled by a power of two to a largest in [1, 2), into
 * a block of its own (cbuf), taken only then, which is exact but for
 * coordinates under the width's smallest beside the largest, and which the
 * angle does not see; l2 and the inner product keep d and f.  A NaN is in
 * ns, though not in a largest; a sum of doubles can be 0 for doubles that
 * are not, their largest cannot.  False, with the query dropped, when that
 * block cannot be had. */
static bool emb_query_sums(emb_query_t* q, double ns) {
    int32_t dim = q->dim;
    q->norm = sqrt(ns);
    q->big64 = q->big32 = q->norm;
    q->cd = q->d;
    q->cf = q->f;
    q->cnorm64 = q->cnorm32 = q->norm;
    q->cos64 = q->cos32 = EMB_Q_IN;
    bool missing = isnan(ns), s64 = false, s32 = false;
    if (missing) q->cos64 = EMB_Q_KEEP;
    else if (!(ns >= DBL_MIN / DBL_EPSILON && ns <= DBL_MAX / 4)) {
        double m = 0.0;
        for (int32_t j = 0; j < dim; j++) { double a = fabs(q->d[j]); m = a > m ? a : m; }
        if (m == 0.0 || isinf(m)) q->cos64 = EMB_Q_KEEP;
        else s64 = true;
        q->big64 = m;
    }
    /* the floats' sum is the doubles' to within a rounding where it is in
     * range: twice the margin, a query near the edge is looked at; past an
     * eighth of FLT_MAX (a quarter of DBL_MAX above) a dot product with a
     * row in range could overflow, so that is looked at too */
    if (missing) q->cos32 = EMB_Q_KEEP;
    else if (!(ns >= 2.0 * (FLT_MIN / FLT_EPSILON) && ns <= FLT_MAX / 8.0)) {
        float m = 0.0f;
        for (int32_t j = 0; j < dim; j++) { float a = fabsf(q->f[j]); m = a > m ? a : m; }
        if (m == 0.0f || isinf(m)) q->cos32 = EMB_Q_KEEP;
        else s32 = true;
        q->big32 = m;
    }
    if (!s64 && !s32) return true;
    /* doubles then floats, as in d */
    q->cbuf = ray_alloc_raw((size_t)dim * (sizeof(double) + sizeof(float)));
    if (!q->cbuf) { emb_query_drop(q); return false; }
    if (s64) {
        int e = ilogb(q->big64);
        double* cd = (double*)q->cbuf, s = 0.0;
        for (int32_t j = 0; j < dim; j++) { cd[j] = scalbn(q->d[j], -e); s += cd[j] * cd[j]; }
        q->cd = cd;
        q->cnorm64 = sqrt(s);
    }
    if (s32) {
        int e = ilogbf((float)q->big32);
        float* cf = (float*)(void*)((double*)q->cbuf + dim);
        double s = 0.0;
        for (int32_t j = 0; j < dim; j++) { cf[j] = scalbnf(q->f[j], -e); s += (double)cf[j] * cf[j]; }
        q->cf = cf;
        q->cnorm32 = sqrt(s);
    }
    return true;
}

bool emb_query_init(emb_query_t* q, ray_t* v, int32_t dim) {
    if (!emb_query_alloc(q, dim)) return false;
    double ns = 0.0;
    for (int32_t j = 0; j < dim; j++) {
        q->d[j] = rayvec_at_f64(v, j);
        q->f[j] = (float)q->d[j];
        ns += q->d[j] * q->d[j];
    }
    return emb_query_sums(q, ns);
}

void emb_query_drop(emb_query_t* q) {
    if (q->d) ray_free_raw(q->d);
    if (q->cbuf) ray_free_raw(q->cbuf);
    q->d = NULL;
    q->cbuf = NULL;
}

/* The distance of one row from the query.  A float row is computed in its
 * own width; an integer one element by element, as doubles.  One whose sums
 * fell out of range is worked out again (emb_redo). */
static double row_score(metric_kind_t k, ray_t* row, const emb_query_t* q) {
    int32_t dim = q->dim;
    bool c = k == MET_COS_DIST;
    if (row->type == RAY_F32)
        return score_f32(k, (const float*)ray_data(row), c ? q->cf : q->f, c ? q->cnorm32 : q->norm, dim, q->cos32, q);
    if (row->type == RAY_F64)
        return score_f64(k, (const double*)ray_data(row), c ? q->cd : q->d, c ? q->cnorm64 : q->norm, dim, q->cos64, q);
    double acc = 0.0, r_norm_sq = 0.0;
    if (k == MET_L2_DIST) {
        for (int32_t j = 0; j < dim; j++) {
            double d = rayvec_at_f64(row, j) - q->d[j];
            acc += d * d;
        }
        if (RAY_UNLIKELY(emb_out_f64(acc)) && !isnan(acc))
            return emb_redo(k, (emb_row_t){ row, row->type }, q);
        return sqrt(acc);
    }
    const double* qd = c ? q->cd : q->d;
    for (int32_t j = 0; j < dim; j++) {
        double a = rayvec_at_f64(row, j);
        acc += a * qd[j];
        if (c) r_norm_sq += a * a;
    }
    if (k == MET_INNER_PROD) return acc;
    if (RAY_UNLIKELY(emb_out_f64(r_norm_sq)) && q->cos64 != EMB_Q_KEEP && !isnan(r_norm_sq))
        return emb_redo(k, (emb_row_t){ row, row->type }, q);
    double denom = q->cnorm64 * sqrt(r_norm_sq);
    return cos_dist_of(acc, r_norm_sq, q->cnorm64, denom);
}

/* The rows of an embedding column go to the pool in runs; below this many
 * numbers in all a dispatch costs more than it saves. */
#define EMB_PAR_CELLS  (1 << 16)
#define EMB_RUN_MIN    64

/* How the rows are shared out: `per` rows a task, `tasks` of them; one task
 * and NULL when the pool is not to be used. */
static ray_pool_t* emb_rows_plan(int64_t nrows, int32_t dim, int64_t* per, int64_t* tasks) {
    ray_pool_t* pool = ray_pool_get();
    *per = nrows > 0 ? nrows : 1; *tasks = 1;
    if (!ray_pool_par_dispatch_ok(pool, nrows * (int64_t)dim, EMB_PAR_CELLS)) return NULL;
    int64_t nw = (int64_t)ray_pool_total_workers(pool);
    int64_t p = (nrows + nw * 4 - 1) / (nw * 4);
    if (p < EMB_RUN_MIN) p = EMB_RUN_MIN;
    int64_t t = (nrows + p - 1) / p;
    if (t < 2) return NULL;
    *per = p; *tasks = t;
    return pool;
}

static bool emb_cancelled(ray_pool_t* pool) {
    return ray_interrupted() || (pool && atomic_load_explicit(&pool->cancelled, memory_order_relaxed));
}

/* One distance for every row of a column. */
typedef struct {
    metric_kind_t kind;
    ray_t* list;
    const emb_query_t* q;
    double* out;
    int64_t n, per;
    _Atomic(int) bad;    /* a row that is not a numeric vector of the dimension */
} emb_dists_t;

static void emb_dists_task(void* vctx, uint32_t worker, int64_t start, int64_t end) {
    emb_dists_t* c = (emb_dists_t*)vctx;
    (void)worker; (void)end;
    int64_t lo = start * c->per, hi = lo + c->per < c->n ? lo + c->per : c->n;
    for (int64_t i = lo; i < hi; i++) {
        ray_t* row = ray_list_get(c->list, i);
        if (!rayvec_is_numeric(row) || row->len != c->q->dim) { atomic_store(&c->bad, 1); return; }
        /* Single-null float model: a metric over degenerate vectors can be
         * non-finite (NaN/Inf) → canonicalize to NULL_F64. */
        c->out[i] = ray_f64_fin(row_score(c->kind, row, c->q));
    }
}

static const char* metric_op_name(metric_kind_t kind) {
    switch (kind) {
        case MET_COS_DIST:   return ".emb.cos-dist";
        case MET_INNER_PROD: return ".emb.inner-prod";
        case MET_L2_DIST:    return ".emb.l2-dist";
        default:             return "vec-metric";
    }
}

/* Binary dispatcher for .emb.cos-dist / .emb.inner-prod / .emb.l2-dist. */
static ray_t* vec_binary_metric(metric_kind_t kind, ray_t* a, ray_t* b) {
    const char* op = metric_op_name(kind);
    /* a/b are NULL here, so no type names available. */
    if (!a || !b) return ray_error("type", "%s: missing operand", op);

    /* LIST × vec → F64 vector (one score per list entry).
     * vec × LIST → same (treat the LIST as the column). */
    ray_t* list = NULL;
    ray_t* query = NULL;
    if (a->type == RAY_LIST && rayvec_is_numeric(b))      { list = a; query = b; }
    else if (b->type == RAY_LIST && rayvec_is_numeric(a)) { list = b; query = a; }

    if (list) {
        /* The first row gives the dimension; every row is checked as it is computed. */
        int64_t n = list->len;
        ray_t* first = n > 0 ? ray_list_get(list, 0) : NULL;
        if (n > 0 && (!rayvec_is_numeric(first) || first->len <= 0 || first->len > INT32_MAX))
            return ray_error("type", "%s: list column must contain equal-length numeric vectors (f32, f64, i32 or i64)", op);
        int32_t dim = n > 0 ? (int32_t)first->len : 0;
        if (query->len != dim)
            return ray_error("length", "%s: query length must match column dim %lld, got %lld",
                             op, (long long)dim, (long long)query->len);

        emb_query_t q;
        if (!emb_query_init(&q, query, dim)) return ray_error("oom", NULL);
        ray_t* result = ray_vec_new(RAY_F64, n);
        if (!result || RAY_IS_ERR(result)) { emb_query_drop(&q); return ray_error("oom", NULL); }
        result->len = n;
        emb_dists_t c = { .kind = kind, .list = list, .q = &q, .out = (double*)ray_data(result), .n = n };
        int64_t tasks;
        ray_pool_t* pool = emb_rows_plan(n, dim, &c.per, &tasks);
        if (pool) ray_pool_dispatch_n(pool, emb_dists_task, &c, (uint32_t)tasks);
        else if (n > 0) emb_dists_task(&c, 0, 0, 1);
        emb_query_drop(&q);
        if (atomic_load(&c.bad)) {
            ray_release(result);
            return ray_error("type", "%s: list column must contain equal-length numeric vectors (f32, f64, i32 or i64)", op);
        }
        if (emb_cancelled(pool)) { ray_release(result); return ray_error("cancel", "interrupted"); }
        mark_f64_nonfinite_as_null(result, 0, n);
        return result;
    }

    /* vec × vec → scalar */
    if (!rayvec_is_numeric(a) || !rayvec_is_numeric(b))
        return ray_error("type", "%s: expects numeric vectors (f32, f64, i32 or i64), got %s and %s",
                         op, ray_type_name(a->type), ray_type_name(b->type));
    if (a->len != b->len || a->len <= 0)
        return ray_error("length", "%s: operands must be non-empty equal-length vectors, got %lld and %lld",
                         op, (long long)a->len, (long long)b->len);
    int32_t dim = (int32_t)a->len;

    /* A standalone pair has no preferred row width. Let the wider
     * operand select the double kernel in either argument order. */
    if (a->type == RAY_F32 && b->type != RAY_F32) {
        ray_t* tmp = a;
        a = b;
        b = tmp;
    }
    emb_query_t q;
    if (!emb_query_init(&q, b, dim)) return ray_error("oom", NULL);
    double v = row_score(kind, a, &q);
    emb_query_drop(&q);
    return make_f64(v);
}

ray_t* ray_cos_dist_fn   (ray_t* a, ray_t* b) { return vec_binary_metric(MET_COS_DIST,   a, b); }
ray_t* ray_inner_prod_fn (ray_t* a, ray_t* b) { return vec_binary_metric(MET_INNER_PROD, a, b); }
ray_t* ray_l2_dist_fn    (ray_t* a, ray_t* b) { return vec_binary_metric(MET_L2_DIST,    a, b); }

/* Decide whether the length of finite x rounds to DBL_MAX or overflows.
 * The last bit of the smallest square can decide the answer. Add the
 * squares exactly in fixed point, with bit 0 at 2^-2252, twice the lowest
 * exponent for a 53-bit integer. The rounding limit is the square of
 * 2^1024 - 2^970. The sum starts at 2^2048 minus that square, so reaching the
 * limit carries into bit 2252 + 2048 = 4300. */
static double norm_near_limit(const double* x, int64_t n, double length) {
    uint64_t sum[68] = { [65] = 0xFFFFFFFF00000000u, [66] = 0x7FFFFF };
    for (int64_t i = 0; i < n; i++) {
        int e;
        uint64_t m = (uint64_t)ldexp(frexp(fabs(x[i]), &e), DBL_MANT_DIG);
        if (m == 0) continue;
        unsigned __int128 sq = (unsigned __int128)m * m;
        int bit = 2 * (e - DBL_MANT_DIG + 1126);
        int k = bit / 64, shift = bit % 64;
        unsigned __int128 low = (unsigned __int128)(uint64_t)sq << shift;
        unsigned __int128 high = (sq >> 64) << shift;
        unsigned __int128 t = (unsigned __int128)sum[k] + (uint64_t)low;
        sum[k++] = (uint64_t)t;
        t = (t >> 64) + sum[k] + (low >> 64) + (uint64_t)high;
        sum[k++] = (uint64_t)t;
        for (t = (t >> 64) + (high >> 64); t != 0; t >>= 64) {
            t += sum[k];
            sum[k++] = (uint64_t)t;
        }
        if (sum[67] >> (4300 - 67 * 64)) return INFINITY;
    }

    /* The lower midpoint of DBL_MAX is 2^1024 - 3 * 2^970. Its square
     * with the same bias is 2^2048 - 2^1996 + 2^1943. A tie rounds to
     * even, so it stays below DBL_MAX, as does any smaller sum. */
    static const uint64_t lower[68] = {
        [65] = UINT64_C(1) << 35, [66] = UINT64_MAX << 24, [67] = 0xfff
    };
    for (int k = 67; k >= 0; k--) {
        if (sum[k] > lower[k]) return DBL_MAX;
        if (sum[k] < lower[k]) break;
    }
    return length < DBL_MAX ? length : nextafter(DBL_MAX, 0.0);
}

static double vector_norm(ray_t* v) {
    int64_t n = v->len;
    double sum = 0.0;
    /* Squares of F32 and integer values neither overflow nor underflow F64. */
    if (v->type == RAY_F32) {
        const float* f = (const float*)ray_data(v);
        for (int64_t i = 0; i < n; i++) sum += (double)f[i] * (double)f[i];
        return sqrt(sum);
    }
    if (v->type != RAY_F64) {
        for (int64_t i = 0; i < n; i++) {
            double e = rayvec_at_f64(v, i);
            sum += e * e;
        }
        return sqrt(sum);
    }
    const double* x = (const double*)ray_data(v);
    for (int64_t i = 0; i < n; i++) sum += x[i] * x[i];
    /* A null stays null. Below DBL_MIN / DBL_EPSILON the squares may have
     * lost low bits, so only a sum above it is used as is. */
    if (isnan(sum) || (sum >= DBL_MIN / DBL_EPSILON && sum <= DBL_MAX))
        return sqrt(sum);

    /* A square can overflow or underflow even when the norm fits. Divide by
     * the largest magnitude first. It is zero only for an all-zero vector. */
    double peak = 0.0;
    for (int64_t i = 0; i < n; i++) {
        double e = fabs(x[i]);
        peak = e > peak ? e : peak;
    }
    if (peak == 0.0 || isinf(peak)) return peak;
    sum = 0.0;
    for (int64_t i = 0; i < n; i++) {
        double e = x[i] / peak;
        sum += e * e;
    }
    double length = peak * sqrt(sum);
    /* A sum of n rounded squares is off by at most about n + 3 roundings, and
     * its root by half that. Closer to the limit, rounding may have picked the
     * wrong side. */
    if (length < DBL_MAX * (1.0 - ((double)n + 8.0) * DBL_EPSILON)) return length;
    return norm_near_limit(x, n, length);
}

/* (norm x): x is numeric vec → F64 scalar; x is LIST of numeric vecs → F64 vector. */
ray_t* ray_norm_fn(ray_t* x) {
    /* x is NULL here, so no type name available. */
    if (!x) return ray_error("type", "norm: missing operand");
    if (x->type == RAY_LIST) {
        int32_t dim;
        if (list_vec_validate(x, &dim) != 0)
            return ray_error("type", "norm: list must contain equal-length numeric vectors (f32, f64, i32 or i64)");
        int64_t n = x->len;
        ray_t* result = ray_vec_new(RAY_F64, n);
        if (!result || RAY_IS_ERR(result)) return ray_error("oom", NULL);
        result->len = n;
        double* out = (double*)ray_data(result);
        for (int64_t i = 0; i < n; i++)
            out[i] = ray_f64_fin(vector_norm(ray_list_get(x, i)));
        mark_f64_nonfinite_as_null(result, 0, n);
        return result;
    }
    if (!rayvec_is_numeric(x))
        return ray_error("type", "norm: expects a numeric vector (f32, f64, i32 or i64) or list thereof, got %s",
                         ray_type_name(x->type));
    return make_f64(vector_norm(x));
}

/* Parse a metric symbol.  Accepted: 'cosine, 'l2, 'ip.  Matches the three
 * distance flavors. */
static int parse_metric_sym(ray_t* s, ray_hnsw_metric_t* out) {
    if (!s || s->type != -RAY_SYM) return 0;
    int64_t id = s->i64;
    if (id == ray_sym_find("cosine", 6)) { *out = RAY_HNSW_COSINE; return 1; }
    if (id == ray_sym_find("l2",     2)) { *out = RAY_HNSW_L2;     return 1; }
    if (id == ray_sym_find("ip",     2)) { *out = RAY_HNSW_IP;     return 1; }
    return 0;
}

static int64_t atom_to_i64(ray_t* a) {
    if (!a) return 0;
    switch (a->type) {
        case -RAY_I64: return a->i64;
        case -RAY_I32: return (int64_t)a->i32;
        case -RAY_I16: return (int64_t)a->i16;
        default: return 0;
    }
}

static bool atom_is_int(ray_t* a) {
    return a && (a->type == -RAY_I64 || a->type == -RAY_I32 || a->type == -RAY_I16);
}

/* One of the nearest so far.  Nearer is better, and of two as near, the
 * earlier row: so the answer does not depend on how the rows were shared out.
 * A missing distance (a null coordinate, or a value out of the F64 range) is
 * kept as +Inf, which no distance there is can be: it is worse than all of
 * them, and missing ones go by row too.  It comes out as 0Nf. */
typedef struct { double d; int64_t id; } knn_ent_t;

static inline bool knn_worse(knn_ent_t a, knn_ent_t b) {
    return a.d > b.d || (a.d == b.d && a.id > b.id);
}

/* The heap's key for a distance: itself when finite, else +Inf (as
 * ray_f64_fin, a compare and a select). */
static inline double knn_key(double d) {
    return __builtin_fabs(d) <= DBL_MAX ? d : __builtin_inf();
}

static inline void knn_sift_down(knn_ent_t* heap, int64_t hsz, int64_t j) {
    for (;;) {
        int64_t l = 2 * j + 1, r = l + 1, top = j;
        if (l < hsz && knn_worse(heap[l], heap[top])) top = l;
        if (r < hsz && knn_worse(heap[r], heap[top])) top = r;
        if (top == j) break;
        knn_ent_t t = heap[j]; heap[j] = heap[top]; heap[top] = t;
        j = top;
    }
}

/* Keeps the k best: a heap whose root is the worst of those kept. */
static inline void knn_push(knn_ent_t* heap, int64_t* hsz, int64_t k, knn_ent_t e) {
    if (*hsz < k) {
        int64_t j = (*hsz)++;
        heap[j] = e;
        while (j > 0) {
            int64_t p = (j - 1) / 2;
            if (!knn_worse(heap[j], heap[p])) break;
            knn_ent_t t = heap[p]; heap[p] = heap[j]; heap[j] = t;
            j = p;
        }
    } else if (knn_worse(heap[0], e)) {
        heap[0] = e;
        knn_sift_down(heap, *hsz, 0);
    }
}

/* The exact search: each task keeps the best of its run of rows. */
typedef struct {
    ray_t* const* segs;      /* the column: one list, or a parted column's segments in order */
    const int64_t* off;      /* off[s]: the first row of segment s; off[ns]: the rows in all */
    int64_t ns;
    const int64_t* only;     /* the rows to look at, or NULL for all of them */
    const emb_query_t* q;
    ray_hnsw_metric_t metric;
    int64_t n, per, kk;      /* n: rows to look at; kk: what one task keeps, the lesser of k and a run */
    _Atomic(int64_t) bad_row;
    knn_ent_t* heaps;        /* tasks x kk */
    int64_t* sizes;          /* how many each task kept */
    _Atomic(int) bad;
} knn_ctx_t;

static void knn_task(void* vctx, uint32_t worker, int64_t start, int64_t end) {
    knn_ctx_t* c = (knn_ctx_t*)vctx;
    (void)worker; (void)end;
    int64_t lo = start * c->per, hi = lo + c->per < c->n ? lo + c->per : c->n;
    knn_ent_t* heap = c->heaps + start * c->kk;
    int64_t hsz = 0;
    /* The inner product is negated so that lower is closer, as with the others. */
    metric_kind_t kind = c->metric == RAY_HNSW_L2 ? MET_L2_DIST : c->metric == RAY_HNSW_IP ? MET_INNER_PROD : MET_COS_DIST;
    double sign = c->metric == RAY_HNSW_IP ? -1.0 : 1.0;
    int64_t nrows = c->off[c->ns];
    int64_t sg = 0;          /* the segment the last row was in: rows mostly go on from there */
    for (int64_t at = lo; at < hi; at++) {
        int64_t i = c->only ? c->only[at] : at;
        if (i < 0 || i >= nrows) continue;
        while (i >= c->off[sg + 1]) sg++;
        while (i < c->off[sg]) sg--;
        ray_t* seg = c->segs[sg];
        /* a partition without this column, or holding something else than vectors, has no row to give */
        ray_t* row = seg && seg->type == RAY_LIST ? ray_list_get(seg, i - c->off[sg]) : NULL;
        if (!rayvec_is_numeric(row) || row->len != c->q->dim) { atomic_store(&c->bad_row, i); atomic_store(&c->bad, 1); return; }
        double d = sign * row_score(kind, row, c->q);
        /* Once the heap is full, a row strictly farther than the worst kept
         * cannot get in: skip it before making its key.  A tie goes on to
         * compare rows; NaN and -Inf fail the test and get their key. */
        if (hsz == c->kk && d > heap[0].d) continue;
        knn_push(heap, &hsz, c->kk, (knn_ent_t){ knn_key(d), i });
    }
    c->sizes[start] = hsz;
}

/* The exact search, for the builtin and for the query's operator alike: the
 * k nearest of the rows of `col` (all, or the n listed in `only`) to the
 * query, into ids and dists, nearest first.  Returns how many, or one of the
 * codes below; *bad_row is then the row that is no vector of the dimension. */
int64_t ray_emb_knn_scan_prepared(ray_t* col, const int64_t* part_rows, int64_t n_parts,
                                  const int64_t* only, int64_t n, const emb_query_t* q,
                                  ray_hnsw_metric_t metric, int64_t k, int64_t* ids, double* dists, int64_t* bad_row) {
    if (k > n) k = n;
    if (k <= 0) return 0;
    /* The column as segments with the row each begins at: a list is one. */
    ray_t* one[1] = { col };
    int64_t one_off[2] = { 0, col->len };
    ray_t* const* segs = one;
    const int64_t* off = one_off;
    int64_t ns = 1;
    int64_t* made_off = NULL;
    if (RAY_IS_PARTED(col->type)) {
        ns = col->len;
        segs = (ray_t* const*)ray_data(col);
        made_off = (int64_t*)ray_alloc_raw((size_t)(ns + 1) * sizeof(int64_t));
        if (!made_off) return RAY_EMB_KNN_OOM;
        made_off[0] = 0;
        /* A partition that lacks the column still has its rows, and they are
         * numbered: counted as every reader of a parted column counts them
         * (parted_seg_rows), so that a row number means here what it means to
         * the filter before the search and to the gather after it. */
        for (int64_t s = 0; s < ns; s++)
            made_off[s + 1] = made_off[s] + parted_seg_rows((ray_t**)ray_data(col), s, part_rows, n_parts);
        off = made_off;
        if (ns == 0 || off[ns] == 0) { ray_free_raw(made_off); return 0; }
    }
    knn_ctx_t c = { .segs = segs, .off = off, .ns = ns, .only = only, .q = q, .metric = metric, .n = n };
    int64_t tasks;
    ray_pool_t* pool = emb_rows_plan(n, q->dim, &c.per, &tasks);
    c.kk = k < c.per ? k : c.per;
    c.heaps = (knn_ent_t*)ray_calloc_raw((size_t)tasks * (size_t)c.kk * sizeof(knn_ent_t));
    c.sizes = (int64_t*)ray_calloc_raw((size_t)tasks * sizeof(int64_t));
    knn_ent_t* heap = (knn_ent_t*)ray_calloc_raw((size_t)k * sizeof(knn_ent_t));
    int64_t out = RAY_EMB_KNN_OOM;
    if (c.heaps && c.sizes && heap) {
        if (pool) ray_pool_dispatch_n(pool, knn_task, &c, (uint32_t)tasks);
        else knn_task(&c, 0, 0, 1);
        if (atomic_load(&c.bad)) { out = RAY_EMB_KNN_BAD_ROW; if (bad_row) *bad_row = atomic_load(&c.bad_row); }
        else if (emb_cancelled(pool)) out = RAY_EMB_KNN_CANCELLED;
        else {
            /* the best of all the runs, then nearest first */
            int64_t hsz = 0;
            for (int64_t t = 0; t < tasks; t++)
                for (int64_t i = 0; i < c.sizes[t]; i++) knn_push(heap, &hsz, k, c.heaps[t * c.kk + i]);
            for (int64_t i = hsz - 1; i > 0; i--) {
                knn_ent_t t = heap[0]; heap[0] = heap[i]; heap[i] = t;
                knn_sift_down(heap, i, 0);
            }
            /* a missing distance is the one null, as in a column of distances */
            for (int64_t i = 0; i < hsz; i++) { ids[i] = heap[i].id; dists[i] = ray_f64_fin(heap[i].d); }
            out = hsz;
        }
    }
    if (c.heaps) ray_free_raw(c.heaps);
    if (c.sizes) ray_free_raw(c.sizes);
    if (heap) ray_free_raw(heap);
    if (made_off) ray_free_raw(made_off);
    return out;
}

int64_t ray_emb_knn_scan(ray_t* col, const int64_t* part_rows, int64_t n_parts, const int64_t* only, int64_t n,
                         const float* query, int32_t dim, int metric, int64_t k, int64_t* ids, double* dists, int64_t* bad_row) {
    emb_query_t q;
    if (!emb_query_alloc(&q, dim)) return RAY_EMB_KNN_OOM;
    double ns = 0.0;
    for (int32_t j = 0; j < dim; j++) { q.f[j] = query[j]; q.d[j] = (double)query[j]; ns += q.d[j] * q.d[j]; }
    if (!emb_query_sums(&q, ns)) return RAY_EMB_KNN_OOM;
    int64_t out = ray_emb_knn_scan_prepared(col, part_rows, n_parts, only, n, &q, (ray_hnsw_metric_t)metric, k, ids, dists, bad_row);
    emb_query_drop(&q);
    return out;
}

/* (.emb.knn col query k [metric]) → table {_rowid, _dist} */
ray_t* ray_knn_fn(ray_t** args, int64_t n) {
    if (n < 3 || n > 4) return ray_error("rank", ".emb.knn: expects 3 or 4 args (col query k [metric]), got %lld", (long long)n);
    ray_t* col   = args[0];
    ray_t* query = args[1];
    ray_t* katom = args[2];
    if (!col || col->type != RAY_LIST)
        return ray_error("type", ".emb.knn: col must be a list of numeric vectors, got %s", ray_type_name(col ? col->type : 0));
    if (!rayvec_is_numeric(query))
        return ray_error("type", ".emb.knn: query must be a numeric vector (f32, f64, i32 or i64), got %s", ray_type_name(query ? query->type : 0));
    if (!atom_is_int(katom))
        return ray_error("type", ".emb.knn: k must be an integer atom, got %s", ray_type_name(katom ? katom->type : 0));

    ray_hnsw_metric_t metric = RAY_HNSW_COSINE;
    if (n == 4 && !parse_metric_sym(args[3], &metric))
        return ray_error("domain", ".emb.knn: metric must be 'cosine, 'l2 or 'ip");

    /* The first row gives the dimension; every row is checked as it is computed. */
    int64_t nrows = col->len;
    ray_t* first = nrows > 0 ? ray_list_get(col, 0) : NULL;
    if (nrows > 0 && (!rayvec_is_numeric(first) || first->len <= 0 || first->len > INT32_MAX))
        return ray_error("type", ".emb.knn: col must contain equal-length numeric vectors (f32, f64, i32 or i64)");
    int32_t dim = nrows > 0 ? (int32_t)first->len : 0;
    if (query->len != dim)
        return ray_error("length", ".emb.knn: query length must match column dim %lld, got %lld",
                         (long long)dim, (long long)query->len);

    int64_t k = atom_to_i64(katom);
    if (k <= 0) return ray_error("domain", ".emb.knn: k must be positive, got %lld", (long long)k);
    if (k > nrows) k = nrows;
    if (nrows == 0) {
        /* Empty result table. */
        ray_t* rv = ray_vec_new(RAY_I64, 0);
        ray_t* dv = ray_vec_new(RAY_F64, 0);
        ray_t* tbl = ray_table_new(2);
        tbl = ray_table_add_col(tbl, sym_intern_safe("_rowid", 6), rv);
        tbl = ray_table_add_col(tbl, sym_intern_safe("_dist",  5), dv);
        ray_release(rv); ray_release(dv);
        return tbl;
    }

    ray_t* rv = ray_vec_new(RAY_I64, k);
    ray_t* dv = ray_vec_new(RAY_F64, k);
    emb_query_t q = {0};
    if (!rv || RAY_IS_ERR(rv) || !dv || RAY_IS_ERR(dv) || !emb_query_init(&q, query, dim)) {
        if (rv && !RAY_IS_ERR(rv)) ray_release(rv);
        if (dv && !RAY_IS_ERR(dv)) ray_release(dv);
        return ray_error("oom", NULL);
    }
    int64_t got = ray_emb_knn_scan_prepared(col, NULL, 0, NULL, nrows, &q, metric, k, (int64_t*)ray_data(rv), (double*)ray_data(dv), NULL);
    emb_query_drop(&q);
    if (got < 0) {
        ray_release(rv); ray_release(dv);
        if (got == RAY_EMB_KNN_BAD_ROW)
            return ray_error("type", ".emb.knn: col must contain equal-length numeric vectors (f32, f64, i32 or i64)");
        return got == RAY_EMB_KNN_CANCELLED ? ray_error("cancel", "interrupted") : ray_error("oom", NULL);
    }
    rv->len = got;
    dv->len = got;
    /* the missing distances are the last ones, so the last tells */
    if (got > 0 && ((double*)ray_data(dv))[got - 1] != ((double*)ray_data(dv))[got - 1])
        dv->attrs |= RAY_ATTR_HAS_NULLS;

    ray_t* tbl = ray_table_new(2);
    if (!tbl || RAY_IS_ERR(tbl)) { ray_release(rv); ray_release(dv); return ray_error("oom", NULL); }
    tbl = ray_table_add_col(tbl, sym_intern_safe("_rowid", 6), rv);
    ray_release(rv);
    tbl = ray_table_add_col(tbl, sym_intern_safe("_dist",  5), dv);
    ray_release(dv);
    return tbl;
}

/* ---------- HNSW handle plumbing ---------- */

static ray_hnsw_t* hnsw_unwrap(ray_t* h) {
    if (!h) return NULL;
    if (h->type != -RAY_I64) return NULL;
    if (!(h->attrs & RAY_ATTR_HNSW)) return NULL;
    return (ray_hnsw_t*)(uintptr_t)h->i64;
}

static ray_t* hnsw_wrap(ray_hnsw_t* idx) {
    ray_t* h = ray_alloc(0);
    if (!h || RAY_IS_ERR(h)) return h ? h : ray_error("oom", NULL);
    h->type  = -RAY_I64;
    h->attrs |= RAY_ATTR_HNSW;
    h->i64   = (int64_t)(uintptr_t)idx;
    return h;
}

/* (.emb.hnsw.build col [metric] [M] [ef_c]) → I64 handle (RAY_ATTR_HNSW) */
ray_t* ray_hnsw_build_fn(ray_t** args, int64_t n) {
    if (n < 1 || n > 4) return ray_error("rank", ".emb.hnsw.build: expects 1 to 4 args (col [metric] [M] [ef_c]), got %lld", (long long)n);
    ray_t* col = args[0];
    if (!col || col->type != RAY_LIST)
        return ray_error("type", ".emb.hnsw.build: col must be a list of numeric vectors, got %s", ray_type_name(col ? col->type : 0));

    ray_hnsw_metric_t metric = RAY_HNSW_COSINE;
    if (n >= 2 && !parse_metric_sym(args[1], &metric))
        return ray_error("domain", ".emb.hnsw.build: metric must be 'cosine, 'l2 or 'ip");

    int32_t M = HNSW_DEFAULT_M;
    if (n >= 3) {
        if (!atom_is_int(args[2]))
            return ray_error("type", ".emb.hnsw.build: M must be an integer atom, got %s", ray_type_name(args[2] ? args[2]->type : 0));
        int64_t v = atom_to_i64(args[2]);
        if (v > 0 && v <= 512) M = (int32_t)v;
    }
    int32_t ef_c = HNSW_DEFAULT_EF_C;
    if (n >= 4) {
        if (!atom_is_int(args[3]))
            return ray_error("type", ".emb.hnsw.build: ef_c must be an integer atom, got %s", ray_type_name(args[3] ? args[3]->type : 0));
        int64_t v = atom_to_i64(args[3]);
        if (v > 0 && v <= 4096) ef_c = (int32_t)v;
    }

    int32_t dim;
    if (list_vec_validate(col, &dim) != 0)
        return ray_error("type", ".emb.hnsw.build: col must contain equal-length numeric vectors (f32, f64, i32 or i64)");
    if (dim <= 0) return ray_error("length", ".emb.hnsw.build: vector dim must be positive, got %lld", (long long)dim);

    int64_t n_rows;
    float* flat = list_flatten_floats(col, dim, &n_rows);
    if (!flat && n_rows > 0) return ray_error("oom", NULL);

    ray_hnsw_t* idx = ray_hnsw_build(flat, n_rows, dim, metric, M, ef_c);
    /* ray_hnsw_build COPIES the vectors (idx->owns_data == true), so free our scratch. */
    if (flat) ray_free_raw(flat);
    if (!idx) return ray_interrupted() ? ray_error("cancel", "interrupted")
                                       : ray_error("oom", NULL);

    ray_t* h = hnsw_wrap(idx);
    if (!h || RAY_IS_ERR(h)) { ray_hnsw_free(idx); return h; }
    return h;
}

/* (.emb.ann handle query k [ef_s]) → table {_rowid, _dist} */
ray_t* ray_ann_fn(ray_t** args, int64_t n) {
    if (n < 3 || n > 4) return ray_error("rank", ".emb.ann: expects 3 or 4 args (handle query k [ef_s]), got %lld", (long long)n);
    ray_hnsw_t* idx = hnsw_unwrap(args[0]);
    if (!idx) return ray_error("type", ".emb.ann: handle must be an hnsw index handle, got %s", ray_type_name(args[0] ? args[0]->type : 0));
    if (!rayvec_is_numeric(args[1]))
        return ray_error("type", ".emb.ann: query must be a numeric vector (f32, f64, i32 or i64), got %s", ray_type_name(args[1] ? args[1]->type : 0));
    if (!atom_is_int(args[2]))
        return ray_error("type", ".emb.ann: k must be an integer atom, got %s", ray_type_name(args[2] ? args[2]->type : 0));

    int32_t dim = idx->dim;
    if (args[1]->len != dim)
        return ray_error("length", ".emb.ann: query length must match index dim %lld, got %lld",
                         (long long)dim, (long long)args[1]->len);
    int64_t k = atom_to_i64(args[2]);
    if (k <= 0) return ray_error("domain", ".emb.ann: k must be positive, got %lld", (long long)k);
    /* There cannot be more hits than indexed rows. Bound both the
     * result buffers and the search width before converting k to int32. */
    if (k > idx->n_nodes) k = idx->n_nodes;
    if (k > INT32_MAX) return ray_error("limit", ".emb.ann: result count exceeds search width");

    int32_t ef = (int32_t)k;
    if (ef < HNSW_DEFAULT_EF_S) ef = HNSW_DEFAULT_EF_S;
    if (n == 4) {
        if (!atom_is_int(args[3]))
            return ray_error("type", ".emb.ann: ef_s must be an integer atom, got %s", ray_type_name(args[3] ? args[3]->type : 0));
        int64_t v = atom_to_i64(args[3]);
        if (v > 0 && v <= 4096) ef = (int32_t)v;
    }

    /* Copy query into float[] scratch. */
    float* qbuf = (float*)ray_calloc_raw((size_t)dim * sizeof(float));
    if (!qbuf) return ray_error("oom", NULL);
    rayvec_to_floats(args[1], qbuf, dim);

    int64_t* out_ids = (int64_t*)ray_calloc_raw((size_t)k * sizeof(int64_t));
    double*  out_ds  = (double*)ray_calloc_raw((size_t)k * sizeof(double));
    if (!out_ids || !out_ds) {
        ray_free_raw(qbuf);
        if (out_ids) ray_free_raw(out_ids);
        if (out_ds)  ray_free_raw(out_ds);
        return ray_error("oom", NULL);
    }

    int64_t found = ray_hnsw_search(idx, qbuf, dim, k, ef, out_ids, out_ds);
    if (found < 0) {
        ray_free_raw(qbuf); ray_free_raw(out_ids); ray_free_raw(out_ds);
        return ray_error("oom", NULL);
    }

    ray_t* rv = ray_vec_new(RAY_I64, found);
    ray_t* dv = ray_vec_new(RAY_F64, found);
    if (!rv || RAY_IS_ERR(rv) || !dv || RAY_IS_ERR(dv)) {
        ray_free_raw(qbuf); ray_free_raw(out_ids); ray_free_raw(out_ds);
        if (rv && !RAY_IS_ERR(rv)) ray_release(rv);
        if (dv && !RAY_IS_ERR(dv)) ray_release(dv);
        return ray_error("oom", NULL);
    }
    int64_t* rd = (int64_t*)ray_data(rv);
    double*  dd = (double*)ray_data(dv);
    for (int64_t i = 0; i < found; i++) { rd[i] = out_ids[i]; dd[i] = out_ds[i]; }
    rv->len = found;
    dv->len = found;
    if (found > 0 && isnan(dd[found - 1])) dv->attrs |= RAY_ATTR_HAS_NULLS;
    ray_free_raw(qbuf); ray_free_raw(out_ids); ray_free_raw(out_ds);

    ray_t* tbl = ray_table_new(2);
    if (!tbl || RAY_IS_ERR(tbl)) { ray_release(rv); ray_release(dv); return ray_error("oom", NULL); }
    tbl = ray_table_add_col(tbl, sym_intern_safe("_rowid", 6), rv);
    ray_release(rv);
    tbl = ray_table_add_col(tbl, sym_intern_safe("_dist",  5), dv);
    ray_release(dv);
    return tbl;
}

/* (.emb.hnsw.free handle) → null.  Idempotent: clearing the ATTR on success
 * means a second call returns a type error rather than double-freeing. */
ray_t* ray_hnsw_free_fn(ray_t* h) {
    ray_hnsw_t* idx = hnsw_unwrap(h);
    if (!idx) return ray_error("type", ".emb.hnsw.free: expects an hnsw index handle, got %s", ray_type_name(h ? h->type : 0));
    ray_hnsw_free(idx);
    h->i64 = 0;
    h->attrs &= ~RAY_ATTR_HNSW;
    return RAY_NULL_OBJ;
}

/* (.emb.hnsw.set path handle) → null.  The path comes first, as in
 * (.db.splayed.set dir table). */
ray_t* ray_hnsw_save_fn(ray_t* path, ray_t* h) {
    ray_hnsw_t* idx = hnsw_unwrap(h);
    if (!idx) return ray_error("type", ".emb.hnsw.set: handle must be an hnsw index handle, got %s", ray_type_name(h ? h->type : 0));
    if (!path || path->type != -RAY_STR)
        return ray_error("type", ".emb.hnsw.set: path must be a string, got %s", ray_type_name(path ? path->type : 0));
    const char* p = ray_str_ptr(path);
    size_t len = ray_str_len(path);
    if (!p || len == 0 || len >= 1023)
        return ray_error("domain", ".emb.hnsw.set: path length must be 1 to 1022 bytes, got %lld", (long long)len);
    char buf[1024];
    memcpy(buf, p, len);
    buf[len] = '\0';
    ray_err_t err = ray_hnsw_save(idx, buf);
    if (err != RAY_OK) return ray_error("io", ".emb.hnsw.set \"%s\": saving the index failed (%s)", EPATH(buf), ray_err_code_str(err));
    return RAY_NULL_OBJ;
}

/* (.emb.hnsw.get path) → I64 handle */
ray_t* ray_hnsw_load_fn(ray_t* path) {
    if (!path || path->type != -RAY_STR)
        return ray_error("type", ".emb.hnsw.get: path must be a string, got %s", ray_type_name(path ? path->type : 0));
    const char* p = ray_str_ptr(path);
    size_t len = ray_str_len(path);
    if (!p || len == 0 || len >= 1023)
        return ray_error("domain", ".emb.hnsw.get: path length must be 1 to 1022 bytes, got %lld", (long long)len);
    char buf[1024];
    memcpy(buf, p, len);
    buf[len] = '\0';
    ray_hnsw_t* idx = ray_hnsw_load(buf);
    if (!idx)
        return ray_error("io", ".emb.hnsw.get: index '%s' is invalid or incomplete; "
                               "restore a compatible copy or rebuild it",
                         buf);
    ray_t* h = hnsw_wrap(idx);
    if (!h || RAY_IS_ERR(h)) { ray_hnsw_free(idx); return h; }
    return h;
}

/* (.emb.hnsw.info handle) → dict { nrows, dim, metric, nlayers, M, efc }.
 * Keys avoid hyphens so the 'quote-tick' syntax works: 'nrows, 'dim, etc. */
ray_t* ray_hnsw_info_fn(ray_t* h) {
    ray_hnsw_t* idx = hnsw_unwrap(h);
    if (!idx) return ray_error("type", ".emb.hnsw.info: expects an hnsw index handle, got %s", ray_type_name(h ? h->type : 0));

    const char* mname = "cosine";
    switch ((ray_hnsw_metric_t)idx->metric) {
        case RAY_HNSW_L2: mname = "l2"; break;
        case RAY_HNSW_IP: mname = "ip"; break;
        default: break;
    }

    struct { const char* name; size_t nlen; ray_t* val; } rows[] = {
        { "nrows",   5, make_i64(idx->n_nodes)               },
        { "dim",     3, make_i64((int64_t)idx->dim)          },
        { "metric",  6, ray_sym(sym_intern_safe(mname, strlen(mname))) },
        { "nlayers", 7, make_i64((int64_t)idx->n_layers)     },
        { "M",       1, make_i64((int64_t)idx->M)            },
        { "efc",     3, make_i64((int64_t)idx->ef_construction) },
    };
    const size_t nr = sizeof(rows)/sizeof(rows[0]);
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, (int64_t)nr);
    ray_t* vals = ray_list_new((int64_t)nr);
    bool ok = keys && !RAY_IS_ERR(keys) && vals && !RAY_IS_ERR(vals);
    for (size_t i = 0; i < nr; i++) if (!rows[i].val || RAY_IS_ERR(rows[i].val)) ok = false;
    for (size_t i = 0; i < nr && ok; i++) {
        int64_t s = sym_intern_safe(rows[i].name, rows[i].nlen);
        keys = ray_vec_append_take(keys, &s);
        if (RAY_IS_ERR(keys)) { ok = false; break; }
        vals = ray_list_append_take(vals, rows[i].val);
        if (RAY_IS_ERR(vals)) { ok = false; break; }
    }
    if (!ok) {   /* every error is ours: free it as one */
        for (size_t i = 0; i < nr; i++) {
            if (rows[i].val && RAY_IS_ERR(rows[i].val)) ray_error_free(rows[i].val);
            else if (rows[i].val) ray_release(rows[i].val);
        }
        if (keys && RAY_IS_ERR(keys)) ray_error_free(keys); else if (keys) ray_release(keys);
        if (vals && RAY_IS_ERR(vals)) ray_error_free(vals); else if (vals) ray_release(vals);
        return ray_error("oom", NULL);
    }
    for (size_t i = 0; i < nr; i++) ray_release(rows[i].val);
    return ray_dict_new(keys, vals);
}

/* ---------- embedding models ---------- */

static ray_embmodel_t* embmodel_unwrap(ray_t* h) {
    if (!h || h->type != -RAY_I64 || !(h->attrs & RAY_ATTR_EMBMODEL)) return NULL;
    return (ray_embmodel_t*)(uintptr_t)h->i64;
}

/* (.emb.model.get dir) → I64 handle (RAY_ATTR_EMBMODEL).  The directory is a
 * model as its publisher ships it: config.json, tokenizer.json and
 * model.safetensors. */
ray_t* ray_emb_model_get_fn(ray_t* path) {
    if (!path || path->type != -RAY_STR)
        return ray_error("type", ".emb.model.get: path must be a string, got %s", ray_type_name(path ? path->type : 0));
    const char* p = ray_str_ptr(path);
    size_t len = ray_str_len(path);
    if (!p || len == 0 || len >= 1023)
        return ray_error("domain", ".emb.model.get: path length must be 1 to 1022 bytes, got %lld", (long long)len);
    char buf[1024];
    memcpy(buf, p, len);
    buf[len] = '\0';
    ray_t* err = NULL;
    ray_embmodel_t* m = ray_embmodel_open(buf, &err);
    if (!m) return err ? err : ray_error("io", ".emb.model.get: the model could not be opened");
    ray_t* h = ray_alloc(0);
    if (!h || RAY_IS_ERR(h)) { ray_embmodel_release(m); return h ? h : ray_error("oom", NULL); }
    h->type  = -RAY_I64;
    h->attrs |= RAY_ATTR_EMBMODEL;
    h->i64   = (int64_t)(uintptr_t)m;
    return h;
}

/* (.emb.model.info handle) → dict { kind, tokenizer, vocab, dim, layers, heads, inner, tokens } */
ray_t* ray_emb_model_info_fn(ray_t* h) {
    ray_embmodel_t* m = embmodel_unwrap(h);
    if (!m) return ray_error("type", ".emb.model.info: expects a model handle, got %s", ray_type_name(h ? h->type : 0));
    ray_embmodel_info_t in;
    ray_embmodel_info(m, &in);
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 8);
    if (RAY_IS_ERR(keys)) return keys;
    ray_t* vals = ray_list_new(8);
    if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }
    struct { const char* name; ray_t* val; } rows[] = {
        { "kind",      ray_sym(sym_intern_safe(in.kind, strlen(in.kind))) },
        { "tokenizer", ray_sym(sym_intern_safe(in.tokenizer, strlen(in.tokenizer))) },
        { "vocab",     make_i64(in.vocab) },
        { "dim",       make_i64(in.dim) },
        { "layers",    make_i64(in.layers) },
        { "heads",     make_i64(in.heads) },
        { "inner",     make_i64(in.inner) },
        { "tokens",    make_i64(in.max_tokens) },
    };
    /* keys, vals and each row's value are owned here; the 8 slots hold
     * every row, so the appends do not grow.  A value that failed to
     * allocate is the failure, never a dict holding an error (#1865). */
    bool failed = false;
    for (size_t i = 0; i < sizeof(rows)/sizeof(rows[0]); i++) {
        ray_t* v = rows[i].val;
        if (failed || !v || RAY_IS_ERR(v)) {
            failed = true;
            if (v && RAY_IS_ERR(v)) ray_error_free(v); else ray_release(v);
            continue;
        }
        int64_t s = sym_intern_safe(rows[i].name, strlen(rows[i].name));
        ray_t* nk = s >= 0 ? ray_vec_append(keys, &s) : NULL;
        ray_t* nl = nk && !RAY_IS_ERR(nk) ? ray_list_append(vals, v) : NULL;
        ray_release(v);
        if (!nk || RAY_IS_ERR(nk) || !nl || RAY_IS_ERR(nl)) {
            /* a failed append leaves its input (#1857); the error is freed */
            ray_error_free(nk); ray_error_free(nl);
            if (nk && !RAY_IS_ERR(nk)) keys = nk;
            failed = true;
            continue;
        }
        keys = nk; vals = nl;
    }
    if (failed) { ray_release(keys); ray_release(vals); return ray_error("oom", NULL); }
    return ray_dict_new(keys, vals);
}

static ray_t* emb_ids_vec(const int32_t* ids, int64_t n) {
    ray_t* v = ray_vec_new(RAY_I32, n);
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
    v->len = n;
    if (n > 0) memcpy(ray_data(v), ids, (size_t)n * sizeof(int32_t));
    return v;
}

/* (.emb.tokens handle text) → the ids the model's tokenizer cuts the text
 * into, an I32 vector; a vector of strings gives a list of them. */
ray_t* ray_emb_tokens_fn(ray_t* h, ray_t* x) {
    ray_embmodel_t* m = embmodel_unwrap(h);
    if (!m) return ray_error("type", ".emb.tokens: expects a model handle, got %s", ray_type_name(h ? h->type : 0));
    if (!x || (x->type != -RAY_STR && x->type != RAY_STR))
        return ray_error("type", ".emb.tokens: expects a string or a vector of strings, got %s", ray_type_name(x ? x->type : 0));
    ray_embwork_t* w = ray_embwork_new(m);
    if (!w) return ray_error("oom", NULL);
    ray_t* out;
    const int32_t* ids;
    if (x->type == -RAY_STR) {
        int64_t n = ray_embmodel_tokens(m, w, ray_str_ptr(x), ray_str_len(x), &ids);
        out = n < 0 ? ray_error("oom", NULL) : emb_ids_vec(ids, n);
    } else {
        out = ray_list_new(x->len);
        for (int64_t i = 0; i < x->len && out && !RAY_IS_ERR(out); i++) {
            size_t len = 0;
            const char* s = ray_str_vec_get(x, i, &len);
            int64_t n = ray_embmodel_tokens(m, w, s ? s : "", s ? len : 0, &ids);
            ray_t* row = n < 0 ? ray_error("oom", NULL) : emb_ids_vec(ids, n);
            if (RAY_IS_ERR(row)) { ray_release(out); out = row; break; }
            out = ray_list_append_take(out, row);
            ray_release(row);
        }
        if (!out) out = ray_error("oom", NULL);
    }
    ray_embwork_free(w);
    return out;
}

/* One task of .emb.encode: a run of texts, each into the vector made for it. */
typedef struct {
    const ray_embmodel_t* m;
    ray_t* texts;            /* RAY_STR vector */
    ray_t** rows;            /* the F32 vectors, made before the dispatch */
    ray_embwork_t** work;    /* one per worker, made by the worker that first needs it */
    ray_pool_t* inner;       /* set when the texts go one after another, each over all the workers */
    int64_t n, per, max_tokens;
    _Atomic(int) failed;     /* 1 out of memory */
} emb_encode_ctx_t;

static void emb_encode_task(void* vctx, uint32_t worker, int64_t start, int64_t end) {
    emb_encode_ctx_t* c = (emb_encode_ctx_t*)vctx;
    (void)end;
    if (atomic_load_explicit(&c->failed, memory_order_relaxed)) return;
    ray_embwork_t* w = c->work[worker];
    if (!w) { w = c->work[worker] = ray_embwork_new(c->m); if (!w) { atomic_store(&c->failed, 1); return; } }
    int64_t lo = start * c->per, hi = lo + c->per < c->n ? lo + c->per : c->n;
    for (int64_t i = lo; i < hi; i++) {
        if (ray_interrupted()) return;   /* the caller sees it after the dispatch */
        size_t len = 0;
        const char* s = ray_str_vec_get(c->texts, i, &len);
        if (ray_embmodel_encode(c->m, w, c->inner, s ? s : "", s ? len : 0, c->max_tokens, (float*)ray_data(c->rows[i])) < 0) {
            atomic_store(&c->failed, 1);
            return;
        }
    }
}

/* (.emb.encode handle text [max-tokens]) → the text's vector, F32, of length
 * one; a vector of strings gives a list of them, computed on the pool. */
ray_t* ray_emb_encode_fn(ray_t** args, int64_t n) {
    if (n < 2 || n > 3) return ray_error("rank", ".emb.encode: expects 2 or 3 args (model text [max-tokens]), got %lld", (long long)n);
    ray_embmodel_t* m = embmodel_unwrap(args[0]);
    if (!m) return ray_error("type", ".emb.encode: expects a model handle, got %s", ray_type_name(args[0] ? args[0]->type : 0));
    ray_t* x = args[1];
    if (!x || (x->type != -RAY_STR && x->type != RAY_STR))
        return ray_error("type", ".emb.encode: expects a string or a vector of strings, got %s", ray_type_name(x ? x->type : 0));
    int64_t max_tokens = 0;
    if (n == 3) {
        if (!args[2] || args[2]->type != -RAY_I64 || args[2]->attrs != 0 || args[2]->i64 < 2)
            return ray_error("domain", ".emb.encode: max-tokens must be an integer of 2 or more");
        max_tokens = args[2]->i64;
    }
    ray_embmodel_info_t in;
    ray_embmodel_info(m, &in);
    if (x->type == -RAY_STR) {
        ray_embwork_t* w = ray_embwork_new(m);
        if (!w) return ray_error("oom", NULL);
        ray_t* v = ray_vec_new(RAY_F32, in.dim);
        if (v && !RAY_IS_ERR(v)) {
            v->len = in.dim;
            /* One text has the whole pool: the rows of its products and its heads go to the workers. */
            ray_pool_t* pool = ray_pool_get();
            if (!ray_pool_par_dispatch_ok(pool, 1, 1)) pool = NULL;
            if (ray_embmodel_encode(m, w, pool, ray_str_ptr(x), ray_str_len(x), max_tokens, (float*)ray_data(v)) < 0) {
                ray_release(v);
                v = ray_error("oom", NULL);
            } else if (ray_interrupted() || (pool && atomic_load_explicit(&pool->cancelled, memory_order_relaxed))) {
                ray_release(v);
                v = ray_error("cancel", "interrupted");
            }
        }
        ray_embwork_free(w);
        return v ? v : ray_error("oom", NULL);
    }
    int64_t cnt = x->len;
    ray_t* out = ray_list_new(cnt);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    for (int64_t i = 0; i < cnt; i++) {
        ray_t* v = ray_vec_new(RAY_F32, in.dim);
        if (!v || RAY_IS_ERR(v)) { ray_release(out); return v ? v : ray_error("oom", NULL); }
        v->len = in.dim;
        out = ray_list_append_take(out, v);
        ray_release(v);
        if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    }
    if (cnt == 0) return out;
    ray_pool_t* pool = ray_pool_get();
    if (!ray_pool_par_dispatch_ok(pool, 1, 1)) pool = NULL;
    uint32_t workers = pool ? ray_pool_total_workers(pool) : 1;
    emb_encode_ctx_t c = { .m = m, .texts = x, .rows = (ray_t**)ray_data(out), .n = cnt, .max_tokens = max_tokens };
    c.work = (ray_embwork_t**)ray_sys_alloc((size_t)workers * sizeof(ray_embwork_t*));
    if (!c.work) { ray_release(out); return ray_error("oom", NULL); }
    /* Texts differ in length, so the runs are short: a worker that drew long ones does not hold the rest up. */
    c.per = cnt / ((int64_t)workers * 16) + 1;
    int64_t tasks = (cnt + c.per - 1) / c.per;
    /* Texts enough to keep every worker busy go to the workers whole.  Fewer
     * go one after another, each over all the workers, so that a handful of
     * long texts does not leave most of the pool idle. */
    if (pool && cnt >= (int64_t)workers) ray_pool_dispatch_n(pool, emb_encode_task, &c, (uint32_t)tasks);
    else {
        c.inner = pool;
        for (int64_t t = 0; t < tasks; t++) emb_encode_task(&c, 0, t, t + 1);
    }
    for (uint32_t i = 0; i < workers; i++) ray_embwork_free(c.work[i]);
    ray_sys_free(c.work);
    if (atomic_load(&c.failed)) { ray_release(out); return ray_error("oom", NULL); }
    /* A cancelled dispatch skips the tasks it had not started: the vectors
     * of those texts were never computed. */
    if (ray_interrupted() || (pool && atomic_load_explicit(&pool->cancelled, memory_order_relaxed))) {
        ray_release(out);
        return ray_error("cancel", "interrupted");
    }
    return out;
}
