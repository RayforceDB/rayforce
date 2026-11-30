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

/* Range and Const (RAY_VENC_RANGE / RAY_VENC_CONST): construction, the rows
 * readers ask for, the decode ray_data pins, and the closed forms.  Layout:
 * vec/gen.h. */

#include "vec/gen.h"
#include "vec/bits.h"
#include "vec/vec.h"
#include "mem/heap.h"
#include "ops/ops.h"
#include "ops/idxop.h"     /* ray_i128_to_f64: the integer mean every path uses */
#include "lang/format.h"   /* ray_type_name */
#include "table/sym.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef __int128 i128;

/* ---- Types ---- */

bool ray_range_type_ok(int8_t t) {
    return t == RAY_U8 || t == RAY_I16 || t == RAY_I32 || t == RAY_I64 ||
           t == RAY_DATE || t == RAY_TIME || t == RAY_TIMESTAMP;
}

bool ray_const_type_ok(int8_t t) {
    return t == RAY_U8 || t == RAY_I16 || t == RAY_I32 || t == RAY_I64 ||
           t == RAY_F32 || t == RAY_F64 || t == RAY_DATE || t == RAY_TIME ||
           t == RAY_TIMESTAMP || t == RAY_TIMESPAN || t == RAY_GUID || t == RAY_SYM;
}

/* The integer types' non-null values: [lo, hi]. */
static void int_bounds(int8_t t, int64_t* lo, int64_t* hi) {
    switch (ray_elem_size(t)) {
    case 1:  *lo = 0;              *hi = UINT8_MAX; break;
    case 2:  *lo = INT16_MIN + 1;  *hi = INT16_MAX; break;
    case 4:  *lo = INT32_MIN + 1;  *hi = INT32_MAX; break;
    default: *lo = INT64_MIN + 1;  *hi = INT64_MAX; break;
    }
}

static bool int_type(int8_t t) {
    return t == RAY_U8 || t == RAY_I16 || t == RAY_I32 || t == RAY_I64;
}

/* The integer value of an element of an integer-family type. */
static int64_t elem_i64(int8_t t, const void* p) {
    switch (ray_elem_size(t)) {
    case 1:  return *(const uint8_t*)p;
    case 2:  return *(const int16_t*)p;
    case 4:  return *(const int32_t*)p;
    default: return *(const int64_t*)p;
    }
}

static bool const_int(const ray_t* v) {
    int8_t t = v->type;
    return t != RAY_F32 && t != RAY_F64 && t != RAY_GUID && t != RAY_SYM;
}

/* A header-only vector of `type` and encoding `enc`, n rows. */
static ray_t* gen_header(int8_t type, uint8_t enc, int64_t n) {
    ray_t* v = ray_alloc(0);
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("oom", NULL);
    ray_hdr_clear_ext(v);
    v->type  = type;
    v->attrs = 0;
    v->enc   = enc;
    v->len   = n;
    return v;
}

/* ---- Construction ---- */

static ray_t* range_make(int8_t type, int64_t start, int64_t step, int64_t n) {
    ray_t* v = gen_header(type, RAY_VENC_RANGE, n);
    if (!v || RAY_IS_ERR(v)) return v;
    v->enc_a = start;
    v->enc_b = step;
    int64_t last = n > 0 ? (int64_t)((uint64_t)start + (uint64_t)(n - 1) * (uint64_t)step) : start;
    v->stat_lo = step > 0 ? start : last;
    v->stat_hi = step > 0 ? last : start;
    return v;
}

ray_t* ray_range_try(int8_t type, int64_t start, int64_t step, int64_t n) {
    if (n < 0) return ray_error("range", "range: length must be non-negative, got %lld", (long long)n);
    if (!ray_range_type_ok(type)) return NULL;
    int64_t lo, hi;
    int_bounds(type, &lo, &hi);
    if (start < lo || start > hi) return NULL;
    if (n == 0) return ray_vec_new(type, 0);
    if (step == 0 || n == 1) {
        uint8_t e[16] = {0};
        switch (ray_elem_size(type)) {
        case 1: { uint8_t x = (uint8_t)start; memcpy(e, &x, 1); break; }
        case 2: { int16_t x = (int16_t)start; memcpy(e, &x, 2); break; }
        case 4: { int32_t x = (int32_t)start; memcpy(e, &x, 4); break; }
        default: memcpy(e, &start, 8); break;
        }
        return ray_const_new(type, e, n);
    }
    i128 last = (i128)start + (i128)(n - 1) * (i128)step;
    if (last < lo || last > hi) return NULL;
    return range_make(type, start, step, n);
}

bool ray_atom_elem(ray_t* a, int8_t type, void* out) {
    if (!a || RAY_IS_ERR(a) || a->type != -type) return false;
    memset(out, 0, 16);
    switch (type) {
    case RAY_BOOL: case RAY_U8:                    memcpy(out, &a->u8, 1); return true;
    case RAY_I16:                                  memcpy(out, &a->i16, 2); return true;
    case RAY_I32: case RAY_DATE: case RAY_TIME:    memcpy(out, &a->i32, 4); return true;
    case RAY_F32: { float f = (float)a->f64;       memcpy(out, &f, 4); return true; }
    case RAY_F64:                                  memcpy(out, &a->f64, 8); return true;
    case RAY_I64: case RAY_TIMESTAMP: case RAY_TIMESPAN: case RAY_SYM:
                                                   memcpy(out, &a->i64, 8); return true;
    case RAY_GUID:
        if (a->obj) memcpy(out, (const char*)a->obj + sizeof(ray_t), 16);
        return true;
    default: return false;
    }
}

/* A Const header, any length (ray_const_new and .sys.encode). */
/* A SYM cell of v's domain as a runtime id (a loaded Const holds its
 * symfile position; one made in memory a runtime id). */
static int64_t gen_sym_id(ray_t* v, int64_t cell) {
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(v);
    if (dom == ray_sym_runtime_domain() || cell == 0) return cell;
    ray_t* s = ray_sym_domain_str(dom, cell);
    return s ? ray_sym_intern(ray_str_ptr(s), ray_str_len(s)) : 0;
}

/* r, a Const made from v's element, over v's domain (a SYM's cell means
 * what it meant in v). */
static ray_t* gen_dom(ray_t* r, ray_t* v) {
    if (r && !RAY_IS_ERR(r)) ray_sym_vec_adopt_domain(r, v);
    return r;
}

static ray_t* const_make(int8_t type, const void* elem, int64_t n) {
    ray_t* v = gen_header(type, RAY_VENC_CONST, n);
    if (!v || RAY_IS_ERR(v)) return v;
    memcpy(&v->enc_a, elem, ray_elem_size(type));
    if (type == RAY_SYM) v->sym_domain = ray_sym_runtime_domain();
    if (ray_raw_is_null(type, RAY_SYM_W64, elem, 0)) v->attrs |= RAY_ATTR_HAS_NULLS;
    if (const_int(v)) v->stat_lo = v->stat_hi = elem_i64(type, elem);
    return v;
}

ray_t* ray_const_new(int8_t type, const void* elem, int64_t n) {
    if (n < 0) return ray_error("range", "const: length must be non-negative, got %lld", (long long)n);
    if (type == RAY_BOOL) return ray_bits_const(n, *(const uint8_t*)elem != 0);
    if (!ray_const_type_ok(type)) return NULL;
    if (n == 0) return type == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, 0) : ray_vec_new(type, 0);
    return const_make(type, elem, n);
}

/* Row i of a vector of any encoding as element bytes (a SYM cell as its
 * runtime symbol id). */
static void elem_bytes(ray_t* x, int64_t i, uint8_t* out) {
    memset(out, 0, 16);
    if (ray_is_gen(x)) {
        ray_gen_fill(x, i, 1, out);
        if (x->type == RAY_SYM) {                    /* a cell of a file's domain: its runtime id */
            int64_t id; memcpy(&id, out, 8);
            id = gen_sym_id(x, id);
            memcpy(out, &id, 8);
        }
        return;
    }
    const void* d = ray_data(x);
    if (x->type == RAY_SYM) {
        int64_t id = ray_read_sym(d, i, RAY_SYM, ray_sym_w(x));
        struct ray_sym_domain_s* dom = ray_sym_vec_domain(x);
        if (dom != ray_sym_runtime_domain()) {
            const int64_t* lut = ray_sym_domain_runtime_lut(dom);
            id = (lut && id >= 0 && id < ray_sym_domain_count(dom)) ? lut[id] : 0;
        }
        memcpy(out, &id, 8);
        return;
    }
    uint8_t esz = ray_elem_size(x->type);
    memcpy(out, (const char*)d + i * esz, esz);
}

ray_t* ray_gen_encode(ray_t* x, bool range) {
    int64_t n = x->len;
    int8_t t = x->type;
    if (range ? !ray_range_type_ok(t) : !ray_const_type_ok(t)) return NULL;
    if (range && ray_is_range(x)) return range_make(t, ray_range_start(x), ray_range_step(x), n);
    if (!range && ray_is_const(x)) return const_make(t, ray_const_elem(x), n);
    if (range && ray_vec_may_have_nulls(x) && ray_vec_has_nulls(x)) return NULL;
    uint8_t esz = ray_elem_size(t);
    uint8_t e0[16] = {0}, e[16];
    if (n > 0) elem_bytes(x, 0, e0);
    if (!range) {
        for (int64_t i = 1; i < n; i++) {
            elem_bytes(x, i, e);
            if (memcmp(e, e0, esz) != 0) return NULL;
        }
        ray_t* c = const_make(t, e0, n);
        if (c && !RAY_IS_ERR(c) && n == 0)            /* no rows: x's own null hint */
            c->attrs = (uint8_t)((c->attrs & ~RAY_ATTR_HAS_NULLS) | (x->attrs & RAY_ATTR_HAS_NULLS));
        return c;
    }
    int64_t a = n > 0 ? elem_i64(t, e0) : 0, s = 1;
    if (n > 1) {
        uint8_t e1[16];
        elem_bytes(x, 1, e1);
        i128 d = (i128)elem_i64(t, e1) - a;
        if (d == 0 || d < INT64_MIN || d > INT64_MAX) return NULL;
        s = (int64_t)d;
    }
    for (int64_t i = 2; i < n; i++) {
        elem_bytes(x, i, e);
        if ((i128)elem_i64(t, e) != (i128)a + (i128)i * s) return NULL;
    }
    return range_make(t, a, s, n);
}

ray_t* ray_const_of_atom(ray_t* a, int64_t n) {
    if (!a || RAY_IS_ERR(a) || a->type >= 0) return NULL;
    int8_t t = (int8_t)-a->type;
    if (t == RAY_BOOL) return ray_bits_const(n, !RAY_ATOM_IS_NULL(a) && a->b8);
    if (!ray_const_type_ok(t)) return NULL;
    uint8_t e[16];
    if (!ray_atom_elem(a, t, e)) return NULL;
    return ray_const_new(t, e, n);
}

/* ---- Rows ---- */

/* Element stores through possibly unaligned pointers (a wire buffer, a
 * column file block): the compiler still vectorizes them. */
typedef int16_t ui16_t __attribute__((aligned(1), may_alias));
typedef int32_t ui32_t __attribute__((aligned(1), may_alias));
typedef int64_t ui64_t __attribute__((aligned(1), may_alias));

void ray_gen_fill(ray_t* v, int64_t start, int64_t n, void* out) {
    uint8_t esz = ray_elem_size(v->type);
    if (n <= 0) return;
    if (ray_is_const(v)) {
        const void* e = ray_const_elem(v);
        switch (esz) {
        case 1: memset(out, *(const uint8_t*)e, (size_t)n); return;
        case 2: { int16_t x; memcpy(&x, e, 2); ui16_t* o = out; for (int64_t i = 0; i < n; i++) o[i] = x; return; }
        case 4: { int32_t x; memcpy(&x, e, 4); ui32_t* o = out; for (int64_t i = 0; i < n; i++) o[i] = x; return; }
        case 8: { int64_t x; memcpy(&x, e, 8); ui64_t* o = out; for (int64_t i = 0; i < n; i++) o[i] = x; return; }
        default: for (int64_t i = 0; i < n; i++) memcpy((char*)out + i * esz, e, esz); return;
        }
    }
    uint64_t b = (uint64_t)ray_range_at(v, start), s = (uint64_t)ray_range_step(v);
    switch (esz) {
    case 1: { uint8_t* o = out; for (int64_t i = 0; i < n; i++) o[i] = (uint8_t)(b + (uint64_t)i * s); return; }
    case 2: { ui16_t* o = out; for (int64_t i = 0; i < n; i++) o[i] = (int16_t)(b + (uint64_t)i * s); return; }
    case 4: { ui32_t* o = out; for (int64_t i = 0; i < n; i++) o[i] = (int32_t)(b + (uint64_t)i * s); return; }
    default: { ui64_t* o = out; for (int64_t i = 0; i < n; i++) o[i] = (int64_t)(b + (uint64_t)i * s); return; }
    }
}

/* An atom of `type` from element bytes. */
static ray_t* atom_of(int8_t type, const void* p) {
    switch (type) {
    case RAY_U8:        return ray_u8(*(const uint8_t*)p);
    case RAY_I16:       { int16_t x; memcpy(&x, p, 2); return ray_i16(x); }
    case RAY_I32:       { int32_t x; memcpy(&x, p, 4); return ray_i32(x); }
    case RAY_DATE:      { int32_t x; memcpy(&x, p, 4); return ray_date(x); }
    case RAY_TIME:      { int32_t x; memcpy(&x, p, 4); return ray_time(x); }
    case RAY_F32:       { float x;   memcpy(&x, p, 4); return ray_f32(x); }
    case RAY_F64:       { double x;  memcpy(&x, p, 8); return ray_f64(x); }
    case RAY_I64:       { int64_t x; memcpy(&x, p, 8); return ray_i64(x); }
    case RAY_TIMESTAMP: { int64_t x; memcpy(&x, p, 8); return ray_timestamp(x); }
    case RAY_TIMESPAN:  { int64_t x; memcpy(&x, p, 8); return ray_timespan(x); }
    case RAY_SYM:       { int64_t x; memcpy(&x, p, 8); return ray_sym(x); }
    case RAY_GUID:      return ray_guid((const uint8_t*)p);
    default:            return ray_error("type", NULL);
    }
}

ray_t* ray_gen_atom(ray_t* v, int64_t i) {
    if (ray_gen_is_null(v, i)) return ray_typed_null(-v->type);
    uint8_t e[16];
    ray_gen_fill(v, i, 1, e);
    if (v->type == RAY_SYM) { int64_t id; memcpy(&id, e, 8); return ray_sym(gen_sym_id(v, id)); }
    return atom_of(v->type, e);
}

ray_t* ray_gen_decode(ray_t* v) {
    int64_t n = v->len;
    ray_t* d = v->type == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, n) : ray_vec_new(v->type, n);
    if (!d || RAY_IS_ERR(d)) return d ? d : ray_error("oom", NULL);
    d->len = n;
    ray_sym_vec_adopt_domain(d, v);                  /* a SYM's cells are of its domain */
    ray_gen_fill(v, 0, n, d->data);
    d->attrs |= v->attrs & (RAY_ATTR_HAS_NULLS | RAY_ATTR_SORTED);
    return d;
}

ray_t* ray_gen_pin(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (d) return d;
    ray_t* m = ray_gen_decode(v);
    if (!m || RAY_IS_ERR(m)) return m ? m : ray_error("oom", NULL);
    return ray_side_pin(v, m);                       /* takes m's reference */
}

void* ray_gen_data(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (RAY_LIKELY(d != NULL)) return (void*)d->data;
    if (v->len == 0) return (void*)v->data;          /* nothing to decode */
    d = ray_gen_pin(v);
    if (RAY_IS_ERR(d)) { ray_error_free(d); return NULL; }   /* the message stays in ray_error_msg */
    return (void*)d->data;
}

ray_t* ray_gen_cow(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    ray_t* c;
    if (d) c = ray_alloc_copy(d);
    else {
        ray_enc_decode_note(v->enc);                 /* a write decodes too */
        c = ray_gen_decode(v);
    }
    if (!c || RAY_IS_ERR(c)) return c ? c : ray_error("oom", NULL);
    ray_release(v);
    return c;
}

void ray_gen_check_pin(ray_t* v) {
    ray_t* d = ray_side_decoded(v);
    if (!d || RAY_IS_ERR(d)) return;
    uint8_t esz = ray_elem_size(v->type);
    uint8_t buf[RAY_MORSEL_ELEMS * 16];
    for (int64_t s = 0; s < v->len; s += RAY_MORSEL_ELEMS) {
        int64_t m = v->len - s < RAY_MORSEL_ELEMS ? v->len - s : RAY_MORSEL_ELEMS;
        ray_gen_fill(v, s, m, buf);
        if (d->len != v->len || memcmp(buf, (const char*)d->data + s * esz, (size_t)m * esz) != 0) {
            fprintf(stderr, "ray_gen_check_pin: a %s %s vector's pinned decode was written "
                            "(a writer skipped ray_cow)\n",
                    ray_is_range(v) ? "range" : "const", ray_type_name(v->type));
            abort();
        }
    }
}

/* ---- Shape ops ---- */

ray_t* ray_gen_slice(ray_t* v, int64_t off, int64_t len) {
    if (ray_is_const(v)) {
        ray_t* c = gen_dom(ray_const_new(v->type, ray_const_elem(v), len), v);
        if (c && !RAY_IS_ERR(c) && len == 0) c->attrs |= v->attrs & RAY_ATTR_HAS_NULLS;   /* as a plain window keeps the hint */
        return c;
    }
    ray_t* r = ray_range_try(v->type, ray_range_at(v, off), ray_range_step(v), len);
    return r ? r : ray_error("domain", "range slice");   /* a window always fits */
}

ray_t* ray_gen_reverse(ray_t* v) {
    if (ray_is_const(v) || v->len <= 1) { ray_retain(v); return v; }
    ray_t* r = ray_range_try(v->type, ray_range_at(v, v->len - 1), -ray_range_step(v), v->len);
    return r ? r : ray_error("domain", "range reverse");
}

ray_t* ray_gen_take(ray_t* v, int64_t n) {
    int64_t len = v->len, abs_n = n < 0 ? -n : n;
    if (abs_n <= len) return ray_gen_slice(v, n >= 0 ? 0 : len - abs_n, abs_n);
    if (ray_is_const(v)) return gen_dom(ray_const_new(v->type, ray_const_elem(v), abs_n), v);
    if (len == 1) return ray_range_try(v->type, ray_range_start(v), 0, abs_n);
    if (len == 0) return NULL;                         /* nothing to tile: the caller's rule */
    /* a Range tiled: rows generated a period at a time */
    ray_t* o = ray_vec_new(v->type, abs_n);
    if (!o || RAY_IS_ERR(o)) return o ? o : ray_error("oom", NULL);
    o->len = abs_n;
    uint8_t esz = ray_elem_size(v->type);
    int64_t first = n >= 0 ? 0 : (len - abs_n % len) % len;   /* the source row of output row 0 */
    for (int64_t i = 0; i < abs_n; ) {
        int64_t si = (first + i) % len, m = len - si;
        if (m > abs_n - i) m = abs_n - i;
        ray_gen_fill(v, si, m, (char*)o->data + i * esz);
        i += m;
    }
    return o;
}

ray_t* ray_gen_gather(ray_t* v, const int64_t* idx, int64_t n) {
    if (ray_is_const(v)) return gen_dom(ray_const_new(v->type, ray_const_elem(v), n), v);
    ray_t* o = ray_vec_new(v->type, n);
    if (!o || RAY_IS_ERR(o)) return o ? o : ray_error("oom", NULL);
    o->len = n;
    uint64_t b = (uint64_t)ray_range_start(v), s = (uint64_t)ray_range_step(v);
    switch (ray_elem_size(v->type)) {
    case 1: { uint8_t* d = (uint8_t*)o->data; for (int64_t i = 0; i < n; i++) d[i] = (uint8_t)(b + (uint64_t)idx[i] * s); break; }
    case 2: { int16_t* d = (int16_t*)o->data; for (int64_t i = 0; i < n; i++) d[i] = (int16_t)(b + (uint64_t)idx[i] * s); break; }
    case 4: { int32_t* d = (int32_t*)o->data; for (int64_t i = 0; i < n; i++) d[i] = (int32_t)(b + (uint64_t)idx[i] * s); break; }
    default: { int64_t* d = (int64_t*)o->data; for (int64_t i = 0; i < n; i++) d[i] = (int64_t)(b + (uint64_t)idx[i] * s); break; }
    }
    return o;
}

ray_t* ray_gen_sort(ray_t* v, bool desc) {
    if (ray_is_const(v) || (ray_range_step(v) > 0) == !desc) { ray_retain(v); return v; }
    return ray_gen_reverse(v);
}

ray_t* ray_gen_sort_idx(ray_t* v, bool desc) {
    int64_t n = v->len;
    /* a Const's rows are equal: the stable permutation is the identity */
    bool fwd = ray_is_const(v) || (ray_range_step(v) > 0) == !desc;
    ray_t* r = fwd ? ray_range_try(RAY_I64, 0, 1, n) : ray_range_try(RAY_I64, n - 1, -1, n);
    return r ? r : ray_error("domain", "sort permutation");
}

ray_t* ray_gen_distinct(ray_t* v) {
    if (ray_is_range(v)) return ray_gen_sort(v, false);   /* distinct answers ascending */
    return ray_gen_slice(v, 0, v->len > 0 ? 1 : 0);
}

ray_t* ray_gen_concat(ray_t* a, ray_t* b) {
    if (a->type != b->type || !ray_is_gen(a) || !ray_is_gen(b) || a->len == 0 || b->len == 0) return NULL;
    int64_t n = a->len + b->len;
    if (n < a->len) return NULL;
    if (ray_is_const(a) && ray_is_const(b)) {
        if (memcmp(ray_const_elem(a), ray_const_elem(b), ray_elem_size(a->type)) != 0) return NULL;
        if (a->type == RAY_SYM && ray_sym_vec_domain(a) != ray_sym_vec_domain(b)) return NULL;
        return gen_dom(ray_const_new(a->type, ray_const_elem(a), n), a);
    }
    if (!ray_range_type_ok(a->type)) return NULL;
    /* a's rows, then b's, as one sequence: the step from the shape */
    int64_t a0 = ray_is_range(a) ? ray_range_start(a) : elem_i64(a->type, ray_const_elem(a));
    int64_t b0 = ray_is_range(b) ? ray_range_start(b) : elem_i64(b->type, ray_const_elem(b));
    if ((ray_is_const(a) && a->len > 1) || (ray_is_const(b) && b->len > 1)) return NULL;
    int64_t step = ray_is_range(a) ? ray_range_step(a) : ray_range_step(b);
    if (ray_is_range(b) && ray_range_step(b) != step) return NULL;
    if ((i128)a0 + (i128)a->len * step != (i128)b0) return NULL;
    return ray_range_try(a->type, a0, step, n);
}

ray_t* ray_gen_cast(ray_t* v, int8_t type) {
    if (!ray_is_range(v)) return NULL;
    if (!int_type(v->type) || !int_type(type)) return NULL;
    return ray_range_try(type, ray_range_start(v), ray_range_step(v), v->len);
}

/* ---- Closed forms ---- */

/* An atom of v's type holding the integer x (the reductions keep the
 * storage width, as the zone path does). */
static ray_t* int_atom(int8_t t, int64_t x) {
    switch (t) {
    case RAY_U8:        return ray_u8((uint8_t)x);
    case RAY_I16:       return ray_i16((int16_t)x);
    case RAY_I32:       return ray_i32((int32_t)x);
    case RAY_DATE:      return ray_date((int32_t)x);
    case RAY_TIME:      return ray_time(x);
    case RAY_TIMESTAMP: return ray_timestamp(x);
    case RAY_TIMESPAN:  return ray_timespan(x);
    default:            return ray_i64(x);
    }
}

/* The exact sum of v's rows as a 128-bit value; false when it does not fit. */
static bool exact_sum(ray_t* v, i128* out) {
    i128 n = v->len, a, b = 0;
    if (ray_is_const(v)) a = elem_i64(v->type, ray_const_elem(v));
    else { a = ray_range_start(v); b = ray_range_step(v); }
    i128 t1, t2, tri = n * (n - 1) / 2;                /* n < 2^63: fits */
    if (__builtin_mul_overflow(n, a, &t1)) return false;
    if (__builtin_mul_overflow(tri, b, &t2)) return false;
    if (__builtin_add_overflow(t1, t2, out)) return false;
    return true;
}

ray_t* ray_gen_reduce(uint16_t op, ray_t* v) {
    int64_t n = v->len;
    int8_t t = v->type;
    if (op == OP_FIRST || op == OP_LAST) {
        if (n == 0) return NULL;
        return ray_gen_atom(v, op == OP_FIRST ? 0 : n - 1);
    }
    if (n == 0 || (v->attrs & RAY_ATTR_HAS_NULLS)) return NULL;   /* the reductions' own null / empty rules */
    if (op == OP_MIN || op == OP_MAX) {
        if (ray_is_range(v)) return int_atom(t, op == OP_MIN ? v->stat_lo : v->stat_hi);
        if (t == RAY_SYM || t == RAY_GUID) return NULL;
        return ray_gen_atom(v, 0);
    }
    if (!(ray_is_range(v) || const_int(v)) || t == RAY_TIMESPAN) return NULL;
    if (op == OP_SUM) {
        if (t == RAY_DATE || t == RAY_TIMESTAMP) return NULL;   /* sum's type error */
        i128 s;
        if (!exact_sum(v, &s)) return NULL;
        int64_t w = (int64_t)(uint64_t)(unsigned __int128)s;     /* the wrapped total */
        return t == RAY_TIME ? ray_time(w) : ray_i64(w);
    }
    if (op == OP_AVG) {
        i128 s;
        if (!exact_sum(v, &s)) return NULL;
        unsigned __int128 u = (unsigned __int128)s;
        return ray_f64(ray_i128_to_f64((int64_t)(uint64_t)(u >> 64), (uint64_t)u) / (double)n);
    }
    return NULL;
}

ray_t* ray_gen_find(ray_t* v, ray_t* x) {
    if (!x || RAY_IS_ERR(x) || x->type >= 0 || RAY_ATOM_IS_NULL(x)) return NULL;
    int8_t t = v->type;
    if (ray_is_const(v)) {
        uint8_t e[16];
        if (t == RAY_F32 || t == RAY_F64) return NULL;   /* equality is not bytes (-0.0, NaN) */
        if (!ray_atom_elem(x, t, e) || (v->attrs & RAY_ATTR_HAS_NULLS)) return NULL;
        uint8_t ce[16] = { 0 };
        memcpy(ce, ray_const_elem(v), ray_elem_size(t));
        if (t == RAY_SYM) { int64_t id; memcpy(&id, ce, 8); id = gen_sym_id(v, id); memcpy(ce, &id, 8); }
        if (v->len > 0 && memcmp(e, ce, ray_elem_size(t)) == 0) return ray_i64(0);
        return ray_typed_null(-RAY_I64);
    }
    /* a Range: an integer atom against an integer Range, else the same type */
    int64_t c;
    int8_t at = (int8_t)-x->type;
    if (int_type(t) && int_type(at)) {
        uint8_t e[16];
        if (!ray_atom_elem(x, at, e)) return NULL;
        c = elem_i64(at, e);
    } else if (at == t) {
        uint8_t e[16];
        if (!ray_atom_elem(x, t, e)) return NULL;
        c = elem_i64(t, e);
    } else return NULL;
    i128 d = (i128)c - ray_range_start(v), s = ray_range_step(v);
    if (d % s != 0) return ray_typed_null(-RAY_I64);
    i128 k = d / s;
    if (k < 0 || k >= v->len) return ray_typed_null(-RAY_I64);
    return ray_i64((int64_t)k);
}

bool ray_gen_window_i64(ray_t* v, int64_t s, int64_t e, int64_t* mn, int64_t* mx,
                        int64_t* sum_hi, uint64_t* sum_lo) {
    if (e <= s || (v->attrs & RAY_ATTR_HAS_NULLS)) return false;
    if (!ray_is_range(v) && !(ray_is_const(v) && const_int(v) && v->type != RAY_TIMESPAN)) return false;
    i128 a, b = 0, n = e - s;
    if (ray_is_range(v)) { a = ray_range_at(v, s); b = ray_range_step(v); }
    else a = elem_i64(v->type, ray_const_elem(v));
    i128 last = a + (n - 1) * b;
    *mn = (int64_t)(a < last ? a : last);
    *mx = (int64_t)(a < last ? last : a);
    i128 sum = n * a + b * (n * (n - 1) / 2);         /* |terms| < 2^126 for a window */
    unsigned __int128 u = (unsigned __int128)sum;
    *sum_hi = (int64_t)(uint64_t)(u >> 64);
    *sum_lo = (uint64_t)u;
    return true;
}

/* ---- Element-wise ops ---- */

/* x as (a + b*i) over rows i, from a Range, an integer Const or an integer
 * atom; false when x is none of these (or null). */
static bool affine_of(ray_t* x, i128* a, i128* b) {
    if (ray_is_atom(x)) {
        int8_t t = (int8_t)-x->type;
        if (RAY_ATOM_IS_NULL(x) || !ray_range_type_ok(t)) return false;
        uint8_t e[16];
        if (!ray_atom_elem(x, t, e)) return false;
        *a = elem_i64(t, e);
        *b = 0;
        return true;
    }
    if (ray_is_range(x)) { *a = ray_range_start(x); *b = ray_range_step(x); return true; }
    if (ray_is_const(x) && ray_range_type_ok(x->type) && !(x->attrs & RAY_ATTR_HAS_NULLS)) {
        *a = elem_i64(x->type, ray_const_elem(x));
        *b = 0;
        return true;
    }
    return false;
}

/* Rows {0, n-1} (one row when n is 1) of a Range / Const operand as a plain
 * vector; an atom operand is itself, retained. */
static ray_t* sample_of(ray_t* x, int64_t n) {
    if (ray_is_atom(x)) { ray_retain(x); return x; }
    int64_t k = n > 1 ? 2 : 1;
    ray_t* s = x->type == RAY_SYM ? ray_sym_vec_new(RAY_SYM_W64, k) : ray_vec_new(x->type, k);
    if (!s || RAY_IS_ERR(s)) return s ? s : ray_error("oom", NULL);
    s->len = k;
    ray_sym_vec_adopt_domain(s, x);
    uint8_t esz = ray_elem_size(x->type);
    ray_gen_fill(x, 0, 1, s->data);
    if (k == 2) ray_gen_fill(x, n - 1, 1, s->data + esz);
    s->attrs |= x->attrs & RAY_ATTR_HAS_NULLS;
    return s;
}

/* A Const of n rows holding row 0 of the sampled answer (Bits for B8);
 * NULL when its type holds no Const. */
static ray_t* const_of_sample(ray_t* res, int64_t n) {
    if (!ray_is_vec(res) || res->len < 1) return NULL;
    if (res->type == RAY_BOOL) {
        bool b = ray_is_bits(res) ? ray_bits_get(res, 0) : ((const uint8_t*)ray_data(res))[0] != 0;
        return ray_bits_const(n, b);
    }
    if (!ray_const_type_ok(res->type) || ray_is_gen(res)) return NULL;
    uint8_t e[16];
    elem_bytes(res, 0, e);
    return ray_const_new(res->type, e, n);
}

/* Rows of an n-row affine sequence a + s*i compared with c (op one of
 * OP_EQ..OP_GE), as Bits: the matching rows form one run (or all rows but
 * one run; all or none when s is 0). */
static ray_t* range_cmp(int64_t n, i128 a, i128 s, uint16_t op, i128 c) {
    if (s == 0) {                                      /* one value: all rows or none */
        bool t = op == OP_EQ ? a == c : op == OP_NE ? a != c : op == OP_LT ? a < c :
                 op == OP_LE ? a <= c : op == OP_GT ? a > c : a >= c;
        return ray_bits_const(n, t);
    }
    #define FLOOR_DIV(x, y) ((x) / (y) - (((x) % (y) != 0) && (((x) < 0) != ((y) < 0))))
    i128 lo_lt, hi_lt;                                 /* rows [lo, hi) are < c */
    i128 lo_le, hi_le;                                 /* rows [lo, hi) are <= c */
    if (s > 0) {
        /* a + i*s < c  <=>  i < ceil((c - a) / s);  <= c  <=>  i <= floor((c - a) / s) */
        lo_lt = 0; hi_lt = -FLOOR_DIV(-(c - a), s);
        lo_le = 0; hi_le = FLOOR_DIV(c - a, s) + 1;
    } else {
        /* a - i*m < c  <=>  i > (a - c) / m;  <= c  <=>  i >= ceil((a - c) / m) */
        i128 m = -s;
        lo_lt = FLOOR_DIV(a - c, m) + 1; hi_lt = n;
        lo_le = -FLOOR_DIV(-(a - c), m); hi_le = n;
    }
    #undef FLOOR_DIV
    #define CLAMP(x) ((x) < 0 ? 0 : (x) > n ? n : (int64_t)(x))
    int64_t llt = CLAMP(lo_lt), hlt = CLAMP(hi_lt), lle = CLAMP(lo_le), hle = CLAMP(hi_le);
    #undef CLAMP
    if (hlt < llt) hlt = llt;
    if (hle < lle) hle = lle;
    switch (op) {
    case OP_LT: return ray_bits_run(n, llt, hlt, false);
    case OP_LE: return ray_bits_run(n, lle, hle, false);
    case OP_GE: return ray_bits_run(n, llt, hlt, true);
    case OP_GT: return ray_bits_run(n, lle, hle, true);
    default: {
        /* the row equal to c: the one in <= and not in < */
        int64_t lo = s > 0 ? hlt : lle, hi = s > 0 ? hle : llt;
        if (hi < lo) hi = lo;
        return ray_bits_run(n, lo, hi, op == OP_NE);
    }
    }
}

/* Whether a comparison of operands of types rt and at is a plain integer
 * comparison: both integer, or one temporal type. */
static bool cmp_compatible(int8_t rt, int8_t at) {
    if (int_type(rt) && int_type(at)) return true;
    return rt == at;
}

/* The result type of `l op r` (+ - *) as the element-wise kernels give it,
 * for operand types lt / rt (vector or atom alike): two integers give the
 * wider; a temporal with an integer keeps the temporal (+ either side, - with
 * the temporal on the left, a TIME on either side of - and *); 0 when the
 * kernels reject the pair or leave the integer family (two temporals). */
static int8_t linear_type(uint16_t op, int8_t lt, int8_t rt) {
    bool li = int_type(lt), ri = int_type(rt);
    if (li && ri) return ray_elem_size(lt) > ray_elem_size(rt) ? lt :
                         ray_elem_size(rt) > ray_elem_size(lt) ? rt : (lt > rt ? lt : rt);
    if (li == ri) return 0;                            /* two temporals */
    int8_t t = li ? rt : lt;                           /* the temporal */
    if (!ray_range_type_ok(t)) return 0;
    switch (op) {
    case OP_ADD: return t;
    case OP_SUB: return (!li || t == RAY_TIME) ? t : 0;
    default:     return t == RAY_TIME ? t : 0;     /* OP_MUL */
    }
}

/* The vector-or-atom type of an operand. */
static int8_t operand_type(ray_t* x) { return ray_is_atom(x) ? (int8_t)-x->type : x->type; }

/* Element-wise ops whose closed forms are not written out sample the op on
 * two plain rows; below this many rows the plain kernels win, so none. */
#define GEN_SAMPLE_MIN_ROWS 4096

ray_t* ray_gen_binop(uint16_t opcode, ray_gen_apply2_fn apply, void* ctx, ray_t* left, ray_t* right) {
    bool lv = !ray_is_atom(left), rv = !ray_is_atom(right);
    if (lv && (!ray_is_vec(left) || !ray_is_gen(left))) return NULL;
    if (rv && (!ray_is_vec(right) || !ray_is_gen(right))) return NULL;
    if (!lv && !rv) return NULL;
    if (lv && rv && left->len != right->len) return NULL;
    int64_t n = lv ? left->len : right->len;
    if (n == 0) return NULL;
    bool is_cmp = opcode >= OP_EQ && opcode <= OP_GE;
    bool linear = opcode == OP_ADD || opcode == OP_SUB || opcode == OP_MUL;
    int8_t lt = operand_type(left), rt = operand_type(right);
    i128 la, lb, ra, rb;
    bool affine = affine_of(left, &la, &lb) && affine_of(right, &ra, &rb);

    /* Comparisons of Ranges, integer Consts and integer / same-temporal
     * atoms: l - r is affine in the row, so the matching rows are one run
     * (or all, or none). */
    if (is_cmp && affine && cmp_compatible(lt, rt)) {
        ray_t* out = range_cmp(n, la - ra, lb - rb, opcode, 0);
        if (out && RAY_IS_ERR(out)) { ray_error_free(out); out = NULL; }
        return out;
    }

    /* + - * : the result type from the kernels' table, the rows a Range
     * (or a Const) when both ends fit it (the rows between lie between). */
    if (linear && affine) {
        int8_t t = linear_type(opcode, lt, rt);
        if (!t) return NULL;
        i128 a, b;
        if (opcode == OP_ADD)      { a = la + ra; b = lb + rb; }
        else if (opcode == OP_SUB) { a = la - ra; b = lb - rb; }
        else if (lb != 0 && rb != 0) return NULL;      /* a product of two Ranges is not linear */
        else { a = la * ra; b = lb * ra + rb * la; }   /* |each| < 2^127: no overflow */
        i128 last = a + (i128)(n - 1) * b;
        int64_t lo, hi;
        int_bounds(t, &lo, &hi);
        if (a < lo || a > hi || last < lo || last > hi) return NULL;
        ray_t* out = ray_range_try(t, (int64_t)a, (int64_t)b, n);
        if (out && RAY_IS_ERR(out)) { ray_error_free(out); out = NULL; }
        return out;
    }

    /* Any other op on Consts and atoms: the element-wise op itself on a
     * one-row plain sample gives the one answer (large vectors only). */
    bool all_const = (!lv || ray_is_const(left)) && (!rv || ray_is_const(right));
    if (!all_const || n < GEN_SAMPLE_MIN_ROWS) return NULL;
    if (opcode != 0 && !is_cmp && !linear) return NULL;   /* a DAG kernel answers as fn does only for these */
    ray_t* ls = sample_of(left, 1);
    ray_t* rs = (ls && !RAY_IS_ERR(ls)) ? sample_of(right, 1) : NULL;
    ray_t* res = (rs && !RAY_IS_ERR(rs)) ? apply(ctx, ls, rs) : NULL;
    if (ls) { if (RAY_IS_ERR(ls)) ray_error_free(ls); else ray_release(ls); }
    if (rs) { if (RAY_IS_ERR(rs)) ray_error_free(rs); else ray_release(rs); }
    if (!res) return NULL;
    if (RAY_IS_ERR(res)) { ray_error_free(res); ray_error_clear(); return NULL; }
    ray_t* out = const_of_sample(res, n);
    ray_release(res);
    if (out && RAY_IS_ERR(out)) { ray_error_free(out); out = NULL; }
    return out;
}

ray_t* ray_gen_unop(ray_gen_apply1_fn apply, void* ctx, bool is_neg, ray_t* x) {
    if (!ray_is_vec(x) || !ray_is_gen(x) || x->len == 0) return NULL;
    int64_t n = x->len;
    /* neg of a Range or an integer Const: the same type, negated (a U8 has
     * no neg; -x of a non-null value never meets the null sentinel) */
    if (is_neg && (x->type == RAY_I16 || x->type == RAY_I32 || x->type == RAY_I64)) {
        i128 a, b;
        if (!affine_of(x, &a, &b)) return NULL;
        ray_t* out = ray_range_try(x->type, (int64_t)-a, (int64_t)-b, n);
        if (out && RAY_IS_ERR(out)) { ray_error_free(out); out = NULL; }
        return out;
    }
    if (!ray_is_const(x) || n < GEN_SAMPLE_MIN_ROWS) return NULL;
    ray_t* s1 = sample_of(x, 1);
    ray_t* res = (s1 && !RAY_IS_ERR(s1)) ? apply(ctx, s1) : s1;
    if (s1 && !RAY_IS_ERR(s1)) ray_release(s1);
    if (!res) return NULL;
    if (RAY_IS_ERR(res)) { ray_error_free(res); ray_error_clear(); return NULL; }
    ray_t* out = const_of_sample(res, n);
    ray_release(res);
    if (out && RAY_IS_ERR(out)) { ray_error_free(out); out = NULL; }
    return out;
}
